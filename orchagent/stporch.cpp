#include <tuple>
#include "portsorch.h"
#include "logger.h"
#include "fdborch.h"
#include "stporch.h"
#include "sai_serialize.h"
#include "subscriberstatetable.h"

extern sai_stp_api_t *sai_stp_api;
extern sai_vlan_api_t *sai_vlan_api;
extern sai_switch_api_t *sai_switch_api;

extern FdbOrch   *gFdbOrch;
extern PortsOrch *gPortsOrch;


extern sai_object_id_t gSwitchId;

StpOrch::StpOrch(DBConnector * db, DBConnector * stateDb, vector<string> &tableNames, DBConnector *cfgDb) :
    Orch(db, tableNames)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    sai_status_t status;
    bool ret = false;

    m_stpTable = unique_ptr<Table>(new Table(stateDb, STATE_STP_TABLE_NAME));

    vector<sai_attribute_t> attrs;
    attr.id = SAI_SWITCH_ATTR_DEFAULT_STP_INST_ID;
    attrs.push_back(attr);

    attr.id = SAI_SWITCH_ATTR_MAX_STP_INSTANCE;
    attrs.push_back(attr);
    status = sai_switch_api->get_switch_attribute(gSwitchId, (uint32_t)attrs.size(), attrs.data());
    if (status == SAI_STATUS_SUCCESS)
    {
	    m_defaultStpId = attrs[0].value.oid;
        updateMaxStpInstance(attrs[1].value.u32);
        ret = true;
    }

    SWSS_LOG_NOTICE("StpOrch initialization %s", (ret == true)?"success":"failure");

    /* The holding instance an earlier orchagent published is gone with it. */
    m_stpTable->hdel("GLOBAL", STATE_STP_HOLD_INSTANCE_FIELD);

    if (cfgDb != nullptr)
    {
        /*
         * Read here, before PortsOrch creates the first VLAN: a VLAN created
         * before the hold would sit in the default instance, where every
         * port forwards, until the external spanning tree maps it.
         */
        if (readHoldConfig(cfgDb))
        {
            startHold();
        }
        Orch::addExecutor(new Consumer(new SubscriberStateTable(cfgDb, CFG_STP_EXTERNAL_TABLE_NAME,
                    TableConsumable::DEFAULT_POP_BATCH_SIZE, 0), this, CFG_STP_EXTERNAL_TABLE_NAME));
    }
};

bool StpOrch::readHoldConfig(DBConnector *cfgDb)
{
    Table table(cfgDb, CFG_STP_EXTERNAL_TABLE_NAME);
    string hold;

    return table.hget(STP_EXTERNAL_GLOBAL_KEY, STP_EXTERNAL_HOLD_FIELD, hold) && hold == "enabled";
}

/*
 * The holding instance: an STP instance with no STP port, so no port forwards
 * in it. New VLANs, and VLANs taken out of their own instance, go into it
 * until the external spanning tree maps them. VLANs that exist already stay
 * where they are.
 */
bool StpOrch::startHold()
{
    SWSS_LOG_ENTER();

    if (m_holdStpId != SAI_NULL_OBJECT_ID)
    {
        return true;
    }

    sai_object_id_t stp_oid;
    sai_attribute_t attr;

    attr.id  = 0;
    attr.value.u32 = 0;

    sai_status_t status = sai_stp_api->create_stp(&stp_oid, gSwitchId, 0, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create the holding STP instance status %u: new VLANs go into the default instance", status);
        return false;
    }

    m_holdStpId = stp_oid;
    m_stpTable->hset("GLOBAL", STATE_STP_HOLD_INSTANCE_FIELD, sai_serialize_object_id(stp_oid));
    SWSS_LOG_NOTICE("Holding STP instance oid:%" PRIx64 ": new VLANs are held until an external spanning tree maps them", stp_oid);
    return true;
}

/*
 * Every held VLAN back to the default instance, then the holding instance
 * removed: what a switch without the hold has.
 */
bool StpOrch::stopHold()
{
    SWSS_LOG_ENTER();

    if (m_holdStpId == SAI_NULL_OBJECT_ID)
    {
        return true;
    }

    for (auto it = m_heldVlans.begin(); it != m_heldVlans.end(); )
    {
        Port vlan;
        if (!gPortsOrch->getPort(*it, vlan))
        {
            it = m_heldVlans.erase(it);
            continue;
        }

        sai_attribute_t attr;
        attr.id = SAI_VLAN_ATTR_STP_INSTANCE;
        attr.value.oid = m_defaultStpId;

        sai_status_t status = sai_vlan_api->set_vlan_attribute(vlan.m_vlan_info.vlan_oid, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to move held VLAN %s to the default STP instance status %u", it->c_str(), status);
            return false;
        }
        SWSS_LOG_NOTICE("Released held VLAN %s to the default STP instance", it->c_str());
        it = m_heldVlans.erase(it);
    }

    sai_status_t status = sai_stp_api->remove_stp(m_holdStpId);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove the holding STP instance oid:%" PRIx64 " status %u", m_holdStpId, status);
        return false;
    }

    SWSS_LOG_NOTICE("Removed the holding STP instance oid:%" PRIx64, m_holdStpId);
    m_holdStpId = SAI_NULL_OBJECT_ID;
    m_stpTable->hdel("GLOBAL", STATE_STP_HOLD_INSTANCE_FIELD);
    return true;
}

void StpOrch::addHeldVlan(const string &vlan_alias)
{
    m_heldVlans.insert(vlan_alias);
}

void StpOrch::removeHeldVlan(const string &vlan_alias)
{
    m_heldVlans.erase(vlan_alias);
}

void StpOrch::doStpExternalTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        auto &t = it->second;

        if (kfvKey(t) != STP_EXTERNAL_GLOBAL_KEY)
        {
            it = consumer.m_toSync.erase(it);
            continue;
        }

        bool hold = false;
        if (kfvOp(t) == SET_COMMAND)
        {
            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == STP_EXTERNAL_HOLD_FIELD)
                {
                    hold = (fvValue(i) == "enabled");
                }
            }
        }

        if (!(hold ? startHold() : stopHold()))
        {
            it++;
            continue;
        }
        it = consumer.m_toSync.erase(it);
    }
}

sai_object_id_t StpOrch::getStpInstanceOid(sai_uint16_t stp_instance)
{
    std::map<sai_uint16_t, sai_object_id_t>::iterator it;

    it = m_stpInstToOid.find(stp_instance);
    if (it == m_stpInstToOid.end())
    {
        return SAI_NULL_OBJECT_ID;
    }

    return it->second;
}

sai_object_id_t StpOrch::addStpInstance(sai_uint16_t stp_instance)
{
    sai_object_id_t stp_oid;
    sai_attribute_t attr;

    attr.id  = 0;
    attr.value.u32 = 0;

    sai_status_t status = sai_stp_api->create_stp(&stp_oid, gSwitchId, 0, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create STP instance %u status %u", stp_instance, status);
        return SAI_NULL_OBJECT_ID;
    }

    m_stpInstToOid[stp_instance] = stp_oid;
    SWSS_LOG_INFO("Added STP instance:%hu oid:%" PRIx64 "", stp_instance, stp_oid);
    return stp_oid;
}

bool StpOrch::removeStpInstance(sai_uint16_t stp_instance)
{
    sai_object_id_t stp_oid;

    stp_oid = getStpInstanceOid(stp_instance);
    if (stp_oid == SAI_NULL_OBJECT_ID)
    {
        return false;
    }

    /* Remove all STP ports before deleting the STP instance */
    auto portList = gPortsOrch->getAllPorts();
    for (auto &it: portList)
    {
        auto &port = it.second;
        if (port.m_type == Port::PHY || port.m_type == Port::LAG)
        {
            if(port.m_stp_port_ids.find(stp_instance) == port.m_stp_port_ids.end())
                continue;

            removeStpPort(port, stp_instance);
        }
    }

    sai_status_t status = sai_stp_api->remove_stp(stp_oid);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove STP instance %u oid %" PRIx64 "status %u", stp_instance, stp_oid, status);
        return false;
    }

    m_stpInstToOid.erase(stp_instance);
    SWSS_LOG_INFO("Removed STP instance:%hu oid:%" PRIx64 "", stp_instance, stp_oid);
    return true;
}

bool StpOrch::addVlanToStpInstance(string vlan_alias, sai_uint16_t stp_instance)
{
    SWSS_LOG_ENTER();

    Port vlan;
    sai_object_id_t stp_oid;
    sai_attribute_t attr;

    if (!gPortsOrch->getPort(vlan_alias, vlan))
    {
        return false;
    }

    stp_oid = getStpInstanceOid(stp_instance);
    if (stp_oid == SAI_NULL_OBJECT_ID)
    {
        stp_oid = addStpInstance(stp_instance);
        if(stp_oid == SAI_NULL_OBJECT_ID)
            return false;
    }

    attr.id = SAI_VLAN_ATTR_STP_INSTANCE;
    attr.value.oid = stp_oid;

    sai_status_t status = sai_vlan_api->set_vlan_attribute(vlan.m_vlan_info.vlan_oid, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to add VLAN %s to STP instance:%hu status %u", vlan_alias.c_str(), stp_instance, status);
        return false;
    }

    vlan.m_stp_id = stp_instance;
    gPortsOrch->setPort(vlan_alias, vlan);
    m_heldVlans.erase(vlan_alias);

    // Update the new map structure
    auto it = m_vlanAliasToStpInstanceMap.find(stp_instance);
    if (it == m_vlanAliasToStpInstanceMap.end())
    {
        StpInstEntry entry = {stp_oid, {vlan_alias}};
        m_vlanAliasToStpInstanceMap[stp_instance] = entry;
    }
    else
    {
        it->second.stp_inst_vlan_list.insert(vlan_alias);
    }

    SWSS_LOG_INFO("Add VLAN %s to STP instance:%hu m_stp_id:%d", vlan_alias.c_str(), stp_instance, vlan.m_stp_id);
    return true;
}

bool StpOrch::removeVlanFromStpInstance(string vlan_alias, sai_uint16_t stp_instance)
{
    SWSS_LOG_ENTER();

    Port vlan;
    sai_attribute_t attr;

    if (!gPortsOrch->getPort(vlan_alias, vlan))
    {
        return false;
    }

    /* With the hold on, a VLAN leaving its instance is held again, not forwarded on every port. */
    sai_object_id_t to = (m_holdStpId != SAI_NULL_OBJECT_ID) ? m_holdStpId : m_defaultStpId;

    attr.id = SAI_VLAN_ATTR_STP_INSTANCE;
    attr.value.oid = to;

    sai_status_t status = sai_vlan_api->set_vlan_attribute(vlan.m_vlan_info.vlan_oid, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove VLAN %s from STP instance:%d status %u", vlan_alias.c_str(), vlan.m_stp_id, status);
        return false;
    }

    SWSS_LOG_INFO("Remove %s from instance:%d add instance:%" PRIx64 "", vlan_alias.c_str(), vlan.m_stp_id, to);
    if (m_holdStpId != SAI_NULL_OBJECT_ID)
    {
        m_heldVlans.insert(vlan_alias);
    }

    // Update the new map structure
    auto it = m_vlanAliasToStpInstanceMap.find(stp_instance);
    if (it != m_vlanAliasToStpInstanceMap.end())
    {
        it->second.stp_inst_vlan_list.erase(vlan_alias);
        if (it->second.stp_inst_vlan_list.empty())
        {
            //removeStpInstance(stp_instance);
            m_vlanAliasToStpInstanceMap.erase(it);
        }
    }
    removeStpInstance(vlan.m_stp_id);
    vlan.m_stp_id = -1;
    gPortsOrch->setPort(vlan_alias, vlan);
    return true;
}

/* If STP Port exists return else create a new STP Port */
sai_object_id_t StpOrch::addStpPort(Port &port, sai_uint16_t stp_instance)
{
    sai_object_id_t stp_port_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t stp_id = SAI_NULL_OBJECT_ID;
    sai_attribute_t attr[3];

    if(port.m_stp_port_ids.find(stp_instance) != port.m_stp_port_ids.end())
    {
        return port.m_stp_port_ids[stp_instance];
    }

    if(port.m_bridge_port_id == SAI_NULL_OBJECT_ID)
    {
        gPortsOrch->addBridgePort(port);

        if(port.m_bridge_port_id == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ERROR("Failed to add STP port %s invalid bridge port id STP instance %d", port.m_alias.c_str(), stp_instance);
            return SAI_NULL_OBJECT_ID;
        }
    }
    attr[0].id = SAI_STP_PORT_ATTR_BRIDGE_PORT;
    attr[0].value.oid = port.m_bridge_port_id;

    stp_id = getStpInstanceOid(stp_instance);
    if(stp_id == SAI_NULL_OBJECT_ID)
    {
        stp_id = addStpInstance(stp_instance);
        if(stp_id == SAI_NULL_OBJECT_ID)
        {
            return SAI_NULL_OBJECT_ID;
        }
    }

    attr[1].id = SAI_STP_PORT_ATTR_STP;
    attr[1].value.oid = stp_id;

    attr[2].id = SAI_STP_PORT_ATTR_STATE;
    attr[2].value.s32 = SAI_STP_PORT_STATE_BLOCKING;

    sai_status_t status = sai_stp_api->create_stp_port(&stp_port_id, gSwitchId, 3, attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to add STP port %s instance %d status %u", port.m_alias.c_str(), stp_instance, status);
        return SAI_NULL_OBJECT_ID;
    }

    SWSS_LOG_INFO("Add STP port %s instance %d oid %" PRIx64 " size %zu", port.m_alias.c_str(), stp_instance, stp_port_id, port.m_stp_port_ids.size());
    port.m_stp_port_ids[stp_instance] = stp_port_id;
    gPortsOrch->setPort(port.m_alias, port);
    return stp_port_id;
}

bool StpOrch::removeStpPort(Port &port, sai_uint16_t stp_instance)
{
    if(port.m_stp_port_ids.find(stp_instance) == port.m_stp_port_ids.end())
    {
        /* Deletion could have already happened as part of other flows, so ignore this msg*/
        return true;
    }

    sai_status_t status = sai_stp_api->remove_stp_port(port.m_stp_port_ids[stp_instance]);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove STP port %s instance %d oid %" PRIx64 " status %x", port.m_alias.c_str(), stp_instance,
                port.m_stp_port_ids[stp_instance], status);
        return false;
    }

    SWSS_LOG_INFO("Remove STP port %s instance %d oid %" PRIx64 " size %zu", port.m_alias.c_str(), stp_instance,
            port.m_stp_port_ids[stp_instance], port.m_stp_port_ids.size());
    port.m_stp_port_ids.erase(stp_instance);
    gPortsOrch->setPort(port.m_alias, port);
    return true;
}

bool StpOrch::removeStpPorts(Port &port)
{
    if(port.m_stp_port_ids.empty())
        return true;

    for(auto stp_port_id: port.m_stp_port_ids)
    {
        uint16_t stp_instance = stp_port_id.first;
        sai_object_id_t stp_port_oid = stp_port_id.second;

        if(stp_port_oid == SAI_NULL_OBJECT_ID)
        {
            continue;
        }

        sai_status_t status = sai_stp_api->remove_stp_port(stp_port_oid);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to remove STP port %s instance %d oid %" PRIx64 " status %x", port.m_alias.c_str(), stp_instance, stp_port_oid, status);
        }
        else
        {
            SWSS_LOG_INFO("Remove STP port %s instance %d oid %" PRIx64 "", port.m_alias.c_str(), stp_instance, stp_port_oid);
        }
    }

    port.m_stp_port_ids.clear();
    gPortsOrch->setPort(port.m_alias, port);
    return true;
}

sai_stp_port_state_t StpOrch::getStpSaiState(sai_uint8_t stp_state)
{
    sai_stp_port_state_t state = SAI_STP_PORT_STATE_BLOCKING;

    switch(stp_state)
    {
        case STP_STATE_DISABLED:
        case STP_STATE_BLOCKING:
        case STP_STATE_LISTENING:
            state = SAI_STP_PORT_STATE_BLOCKING;
            break;

        case STP_STATE_LEARNING:
            state = SAI_STP_PORT_STATE_LEARNING;
            break;

        case STP_STATE_FORWARDING:
            state = SAI_STP_PORT_STATE_FORWARDING;
            break;
    }
    return state;
}

bool StpOrch::updateStpPortState(Port &port, sai_uint16_t stp_instance, sai_uint8_t stp_state)
{
    sai_attribute_t attr[1];
    sai_object_id_t stp_port_oid;

    stp_port_oid = addStpPort(port, stp_instance);
    if (stp_port_oid == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_ERROR("Failed to get STP port oid port %s instance %d state %d ", port.m_alias.c_str(), stp_instance, stp_state);
        return true;
    }
    attr[0].id = SAI_STP_PORT_ATTR_STATE;
    attr[0].value.u32 = getStpSaiState(stp_state);

    sai_status_t status = sai_stp_api->set_stp_port_attribute(stp_port_oid, attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set STP port state %s instance %d state %d status %x", port.m_alias.c_str(), stp_instance, stp_state, status);
        return false;
    }

    SWSS_LOG_INFO("Set STP port state %s instance %d state %d ", port.m_alias.c_str(), stp_instance, stp_state);

    return true;
}

bool StpOrch::stpVlanFdbFlush(string vlan_alias)
{
    SWSS_LOG_ENTER();

    Port vlan;

    if (!gPortsOrch->getPort(vlan_alias, vlan))
    {
        return false;
    }

    gFdbOrch->flushFdbByVlan(vlan_alias);

    SWSS_LOG_INFO("Set STP FDB flush vlan %s ", vlan_alias.c_str());
    return true;
}

void StpOrch::doStpTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        auto &t = it->second;

        string vlan_alias = kfvKey(t);
        string op = kfvOp(t);

        if (op == SET_COMMAND)
        {
            uint16_t instance = STP_INVALID_INSTANCE;

            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == "stp_instance")
                {
                    instance = (uint16_t)std::stoi(fvValue(i));
                }
            }

            if(instance == STP_INVALID_INSTANCE)
            {
                SWSS_LOG_ERROR("No instance found for VLAN %s", vlan_alias.c_str());
            }
            else
            {
                if(!addVlanToStpInstance(vlan_alias, instance))
                {
                    it++;
                    continue;
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            if(!removeVlanFromStpInstance(vlan_alias, 0))
            {
                it++;
                continue;
            }
        }
        it = consumer.m_toSync.erase(it);
    }
}

void StpOrch::doStpPortStateTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        auto &t = it->second;
        string key = kfvKey(t);
        size_t found = key.find(':');
        /* Return if the format of key is wrong */
        if (found == string::npos)
        {
            return;
        }
        string port_alias = key.substr(0, found);
        string stp_instance = key.substr(found+1);
        uint16_t instance = (uint16_t)std::stoi(stp_instance);
        Port port;

        if (!gPortsOrch->getPort(port_alias, port))
        {
            return;
        }

        string op = kfvOp(t);

        if (op == SET_COMMAND)
        {
            uint8_t state = STP_STATE_INVALID;

            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == "state")
                {
                    state = (uint8_t)std::stoi(fvValue(i));
                }
            }
            if(state != STP_STATE_INVALID)
            {
                if(!updateStpPortState(port, instance, state))
                {
                    it++;
                    continue;
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            if(!removeStpPort(port, instance))
            {
                it++;
                continue;
            }
        }
        it = consumer.m_toSync.erase(it);
    }
}

void StpOrch::doStpFastageTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    for (auto it = consumer.m_toSync.begin(); it != consumer.m_toSync.end(); )
    {
        auto &t = it->second;
        string op = kfvOp(t);
        string vlan_alias = kfvKey(t);

        if (op == SET_COMMAND)
        {
            string state;
            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == "state")
                    state = fvValue(i);
            }

            if(state.compare("true") == 0)
            {
                stpVlanFdbFlush(vlan_alias);
            }
        }
        else if (op == DEL_COMMAND)
        {
            // no operation
        }

        it = consumer.m_toSync.erase(it);
    }
}

void StpOrch::doMstInstPortFlushTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    for (auto it = consumer.m_toSync.begin(); it != consumer.m_toSync.end(); )
    {
        auto &t = it->second;
        string op = kfvOp(t);
        string key = kfvKey(t);
        size_t found = key.find(':');
        /* Return if the format of key is wrong */
        if (found == string::npos)
        {
            return;
        }

        if (op == SET_COMMAND)
        {
            string state;

            string instance_alias = key.substr(0, found);
            string port_alias = key.substr(found+1);
            uint16_t instance = static_cast<uint16_t>(stoi(instance_alias));

            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == "state")
                    state = fvValue(i);
            }

            if (state.compare("true") == 0)
            {
                // Get all VLAN aliases for the given STP instance
                auto it_map = m_vlanAliasToStpInstanceMap.find(instance);
                if (it_map != m_vlanAliasToStpInstanceMap.end())
                {
                    for (const auto& vlan_alias : it_map->second.stp_inst_vlan_list)
                    {
                        stpVlanFdbFlush(vlan_alias);
                    }
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            // Handle delete command if necessary
        }

        it = consumer.m_toSync.erase(it);
    }
}


void StpOrch::doTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    string table_name = consumer.getTableName();
    if (table_name == CFG_STP_EXTERNAL_TABLE_NAME)
    {
        /* Not behind allPortsReady: the hold must be in place before the first VLAN. */
        doStpExternalTask(consumer);
        return;
    }

    if (!gPortsOrch->allPortsReady())
    {
        return;
    }

    if (table_name == APP_STP_VLAN_INSTANCE_TABLE_NAME)
    {
        doStpTask(consumer);
    }
    else if (table_name == APP_STP_PORT_STATE_TABLE_NAME)
    {
        doStpPortStateTask(consumer);
    }
    else if (table_name == APP_STP_FASTAGEING_FLUSH_TABLE_NAME)
    {
        doStpFastageTask(consumer);
    }

    else if (table_name == APP_STP_INST_PORT_FLUSH_TABLE_NAME)
    {
        doMstInstPortFlushTask(consumer);
    }
}

bool StpOrch::updateMaxStpInstance(uint32_t max_stp_instances)
{
    m_maxStpInstance = (sai_uint16_t)max_stp_instances - 1;

    SWSS_LOG_NOTICE("StpOrch Max STP instances %d", m_maxStpInstance);

    vector<FieldValueTuple> tuples;
    FieldValueTuple tuple("max_stp_inst", to_string(m_maxStpInstance));
    tuples.push_back(tuple);
    m_stpTable->set("GLOBAL", tuples);

    return true;
  
}