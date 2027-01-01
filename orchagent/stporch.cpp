#include <tuple>
#include "portsorch.h"
#include "logger.h"
#include "fdborch.h"
#include "stporch.h"

extern sai_stp_api_t *sai_stp_api;
extern sai_vlan_api_t *sai_vlan_api;
extern sai_switch_api_t *sai_switch_api;

extern FdbOrch   *gFdbOrch;
extern PortsOrch *gPortsOrch;


extern sai_object_id_t gSwitchId;

StpOrch::StpOrch(DBConnector * db, DBConnector * stateDb, vector<string> &tableNames) :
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
};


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

bool StpOrch::removeVlanFromStpInstance(string vlan_alias)
{
    SWSS_LOG_ENTER();

    Port vlan;
    sai_attribute_t attr;

    if (!gPortsOrch->getPort(vlan_alias, vlan))
    {
        return false;
    }

    attr.id = SAI_VLAN_ATTR_STP_INSTANCE;
    attr.value.oid = m_defaultStpId;

    sai_status_t status = sai_vlan_api->set_vlan_attribute(vlan.m_vlan_info.vlan_oid, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove VLAN %s from STP instance:%d status %u", vlan_alias.c_str(), vlan.m_stp_id, status);
        return false;
    }

    SWSS_LOG_INFO("Remove %s from instance:%d add instance:%" PRIx64 "", vlan_alias.c_str(), vlan.m_stp_id, m_defaultStpId);

    if (vlan.m_stp_id >= 0)
    {
        /* Use the instance the VLAN is actually bound to, not a caller guess. */
        sai_uint16_t stp_instance = (sai_uint16_t)vlan.m_stp_id;
        bool last_vlan = true;

        auto it = m_vlanAliasToStpInstanceMap.find(stp_instance);
        if (it != m_vlanAliasToStpInstanceMap.end())
        {
            it->second.stp_inst_vlan_list.erase(vlan_alias);
            last_vlan = it->second.stp_inst_vlan_list.empty();
            if (last_vlan)
            {
                m_vlanAliasToStpInstanceMap.erase(it);
            }
        }

        /* The SAI instance is shared by every VLAN on it; free it only when the last VLAN leaves. */
        if (last_vlan)
        {
            removeStpInstance(stp_instance);
        }
    }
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
        /* Leave the update queued. A later pass retries the port create. */
        SWSS_LOG_INFO("Defer STP port state %s instance %d state %d",
                      port.m_alias.c_str(), stp_instance, stp_state);
        return false;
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
                Port vlan;
                /* VLAN already bound to another instance: unbind from the old one first. */
                if (gPortsOrch->getPort(vlan_alias, vlan) &&
                    vlan.m_stp_id >= 0 && vlan.m_stp_id != (sai_int16_t)instance)
                {
                    if (!removeVlanFromStpInstance(vlan_alias))
                    {
                        it++;
                        continue;
                    }
                }
                if(!addVlanToStpInstance(vlan_alias, instance))
                {
                    it++;
                    continue;
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            if(!removeVlanFromStpInstance(vlan_alias))
            {
                it++;
                continue;
            }
        }
        it = consumer.m_toSync.erase(it);
    }
}

/* Parse a decimal STP instance id; false for anything that is not a valid instance. */
static bool parseStpInstance(const string &str, uint16_t &instance)
{
    if (str.empty() || str.find_first_not_of("0123456789") != string::npos)
    {
        return false;
    }

    try
    {
        unsigned long val = std::stoul(str);
        if (val >= STP_INVALID_INSTANCE)
        {
            return false;
        }
        instance = static_cast<uint16_t>(val);
    }
    catch (const std::exception &)
    {
        return false;
    }
    return true;
}

void StpOrch::doStpPortStateTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        auto &t = it->second;
        string key = kfvKey(t);
        string op = kfvOp(t);
        size_t found = key.find(':');
        uint16_t instance = 0;

        /* Drop a malformed key. Returning here would leave it at the front of
         * m_toSync and block every later STP_PORT_STATE_TABLE entry. */
        if (found == string::npos || !parseStpInstance(key.substr(found+1), instance))
        {
            SWSS_LOG_ERROR("Invalid STP port state key %s", key.c_str());
            it = consumer.m_toSync.erase(it);
            continue;
        }
        string port_alias = key.substr(0, found);
        Port port;

        if (!gPortsOrch->getPort(port_alias, port))
        {
            /* A DEL for an unknown port has nothing left to remove.
             * A SET waits in the queue until the port appears. */
            if (op == DEL_COMMAND)
            {
                it = consumer.m_toSync.erase(it);
            }
            else
            {
                it++;
            }
            continue;
        }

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
        uint16_t instance = 0;

        /* Drop a malformed key. Returning here would leave it at the front of
         * m_toSync and block every later flush entry. */
        if (found == string::npos || !parseStpInstance(key.substr(0, found), instance))
        {
            SWSS_LOG_ERROR("Invalid STP instance port flush key %s", key.c_str());
            it = consumer.m_toSync.erase(it);
            continue;
        }

        if (op == SET_COMMAND)
        {
            string state;
            string port_alias = key.substr(found+1);

            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == "state")
                    state = fvValue(i);
            }

            if (state.compare("true") == 0)
            {
                Port port;
                if (!gPortsOrch->getPort(port_alias, port) ||
                    port.m_bridge_port_id == SAI_NULL_OBJECT_ID)
                {
                    /* No bridge port means no FDB entries to flush on it. */
                    SWSS_LOG_INFO("Skip STP FDB flush, port %s not found or has no bridge port",
                                  port_alias.c_str());
                }
                else
                {
                    /* The TCN names one instance and one port; flush that port in
                     * each VLAN of the instance that the port belongs to. */
                    auto it_map = m_vlanAliasToStpInstanceMap.find(instance);
                    if (it_map != m_vlanAliasToStpInstanceMap.end())
                    {
                        for (const auto& vlan_alias : it_map->second.stp_inst_vlan_list)
                        {
                            Port vlan;
                            if (!gPortsOrch->getPort(vlan_alias, vlan) ||
                                vlan.m_vlan_info.vlan_oid == SAI_NULL_OBJECT_ID)
                            {
                                continue;
                            }
                            if (vlan.m_members.find(port.m_alias) == vlan.m_members.end())
                            {
                                continue;
                            }
                            gFdbOrch->flushFDBEntries(port.m_bridge_port_id, vlan.m_vlan_info.vlan_oid);
                            SWSS_LOG_INFO("Set STP FDB flush port %s vlan %s",
                                          port.m_alias.c_str(), vlan_alias.c_str());
                        }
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

    if (!gPortsOrch->allPortsReady())
    {
        return;
    }

    string table_name = consumer.getTableName();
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