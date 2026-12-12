#include <tuple>
#include <sstream>
#include "portsorch.h"
#include "logger.h"
#include "fdborch.h"
#include "stporch.h"

constexpr const char *StpOrch::BPDU_GUARD_STATE_KEY;
constexpr const char *StpOrch::BPDU_GUARD_PORTS_FIELD;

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
    bool ret;

    m_stpTable = unique_ptr<Table>(new Table(stateDb, STATE_STP_TABLE_NAME));

    // Read one at a time: a SAI that cannot report the instance limit still
    // has a default instance, and VLANs leaving STP go back to it.
    ret = readDefaultStpId();

    attr.id = SAI_SWITCH_ATTR_MAX_STP_INSTANCE;
    status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status == SAI_STATUS_SUCCESS)
    {
        updateMaxStpInstance(attr.value.u32);
    }
    else
    {
        SWSS_LOG_WARN("Failed to get the maximum number of STP instances, status %d; using %d",
                      status, STP_FALLBACK_MAX_INSTANCES);
        m_maxStpInstance = STP_FALLBACK_MAX_INSTANCES;
        publishMaxStpInstance();
    }

    SWSS_LOG_NOTICE("StpOrch initialization %s", (ret == true)?"success":"failure");
};

bool StpOrch::readDefaultStpId()
{
    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_DEFAULT_STP_INST_ID;
    sai_status_t status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to get the default STP instance, status %d", status);
        return false;
    }
    m_defaultStpId = attr.value.oid;
    return true;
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
    if (status == SAI_STATUS_TABLE_FULL || status == SAI_STATUS_INSUFFICIENT_RESOURCES)
    {
        SWSS_LOG_ERROR("Failed to create STP instance %u status %u, holding it until an instance is removed",
                       stp_instance, status);
        m_stpInstancesRefused.insert(stp_instance);
        return SAI_NULL_OBJECT_ID;
    }
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create STP instance %u status %u", stp_instance, status);
        return SAI_NULL_OBJECT_ID;
    }

    m_stpInstancesRefused.erase(stp_instance);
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

    if (!m_stpInstancesRefused.empty())
    {
        SWSS_LOG_NOTICE("STP instance removed, retrying the %zu the hardware refused",
                        m_stpInstancesRefused.size());
        m_stpInstancesRefused.clear();
    }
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

    /* A VLAN moved here straight from another instance leaves that one. */
    if (vlan.m_stp_id >= 0 && vlan.m_stp_id != (sai_int16_t)stp_instance)
    {
        sai_uint16_t old_instance = (sai_uint16_t)vlan.m_stp_id;
        if (dropVlanFromStpInstanceMap(vlan_alias, old_instance))
        {
            removeStpInstance(old_instance);
        }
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

/* Takes the VLAN off the instance's VLAN list. True when no VLAN is left
 * in the instance, which is when the instance can go. */
bool StpOrch::dropVlanFromStpInstanceMap(const string &vlan_alias, sai_uint16_t stp_instance)
{
    auto it = m_vlanAliasToStpInstanceMap.find(stp_instance);
    if (it == m_vlanAliasToStpInstanceMap.end())
    {
        return true;
    }

    it->second.stp_inst_vlan_list.erase(vlan_alias);
    if (!it->second.stp_inst_vlan_list.empty())
    {
        return false;
    }

    m_vlanAliasToStpInstanceMap.erase(it);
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

    // Without the default instance the VLAN cannot leave its instance, and
    // retrying would fail the same way, so the request is dropped. The VLAN's
    // STP instance and its STP ports are left in place: the instance cannot be
    // removed while the VLAN still uses it.
    if (m_defaultStpId == SAI_NULL_OBJECT_ID && !readDefaultStpId())
    {
        SWSS_LOG_ERROR("No default STP instance, VLAN %s stays in STP instance:%d",
                       vlan_alias.c_str(), vlan.m_stp_id);
        return true;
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

    /* An instance is shared by every VLAN mapped to it, and so are its STP
     * ports. It goes only when its last VLAN has left. A VLAN in no
     * instance has nothing to leave. */
    if (vlan.m_stp_id >= 0 &&
        dropVlanFromStpInstanceMap(vlan_alias, (sai_uint16_t)vlan.m_stp_id))
    {
        removeStpInstance((sai_uint16_t)vlan.m_stp_id);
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
                if(m_stpInstancesRefused.count(instance))
                {
                    it++;
                    continue;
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
            if(!removeVlanFromStpInstance(vlan_alias, 0))
            {
                it++;
                continue;
            }
        }
        it = consumer.m_toSync.erase(it);
    }
}

/*
 * STP_PORT_TABLE carries per-port STP status published by stpd. The field
 * acted on is bpdu_guard_shutdown:
 *
 *   "yes" - BPDU guard tripped with do_disable configured; err-disable the port.
 *   "no"  - stpd considers the port recovered (bpdu_guard turned off, or the
 *           port came oper-up again); release the hold on it.
 *
 * The port is held down through SAI, the way MacMoveGuard does it, so
 * CONFIG_DB keeps the configured admin state.
 */
void StpOrch::doStpPortTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        auto &t = it->second;
        string port_alias = kfvKey(t);
        string op = kfvOp(t);

        if (op == SET_COMMAND)
        {
            /* stpd publishes only the fields it changed, so an update without
             * bpdu_guard_shutdown carries no opinion about err-disable. */
            bool have_shutdown = false;
            bool err_disable = false;

            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == "bpdu_guard_shutdown")
                {
                    have_shutdown = true;
                    err_disable = (fvValue(i) == "yes");
                }
            }

            if (have_shutdown && !setBpduGuardErrDisable(port_alias, err_disable))
            {
                /* Port not ready yet, or SAI rejected it - retry on the next pass. */
                it++;
                continue;
            }
        }
        else if (op == DEL_COMMAND)
        {
            /* STP config removed while we were holding the port down. Nobody
             * owns the err-disable any more, so hand the port back rather than
             * stranding it with CONFIG_DB claiming it is up. */
            if (!setBpduGuardErrDisable(port_alias, false))
            {
                it++;
                continue;
            }
        }

        it = consumer.m_toSync.erase(it);
    }
}

/*
 * Idempotent: the tracking set is the single source of truth for "did we
 * disable this port". Without it the re-enable -> port oper-up -> stpd
 * republishes bpdu_guard_shutdown="no" sequence would keep re-triggering.
 */
bool StpOrch::setBpduGuardErrDisable(const string &port_alias, bool err_disable)
{
    SWSS_LOG_ENTER();

    bool tracked = (m_bpduGuardErrDisabledPorts.count(port_alias) != 0);
    if (tracked == err_disable)
    {
        /* The record only stands for a port PortsOrch still holds down for
         * us. A port that came back up without the hold (recreated after a
         * VLAN move, or its hold dropped when the port went away) has to be
         * shut again, or every later trip is skipped as already done. */
        if (!err_disable ||
            gPortsOrch->isAdminDownHeldBy(port_alias, PortsOrch::ADMIN_DOWN_HOLDER_STP_BPDU_GUARD))
        {
            return true;
        }
    }

    Port port;
    if (!gPortsOrch->getPort(port_alias, port))
    {
        SWSS_LOG_ERROR("STP BPDU guard: unknown port %s", port_alias.c_str());
        return false;
    }

    if (!gPortsOrch->setPortAdminStatusByAlias(
            port_alias, !err_disable, PortsOrch::ADMIN_DOWN_HOLDER_STP_BPDU_GUARD))
    {
        SWSS_LOG_ERROR("STP BPDU guard: failed to admin-%s port %s",
                       err_disable ? "down" : "up", port_alias.c_str());
        return false;
    }

    if (err_disable)
    {
        m_bpduGuardErrDisabledPorts.insert(port_alias);
        SWSS_LOG_NOTICE("STP BPDU guard: port %s err-disabled (admin-down via SAI)",
                        port_alias.c_str());
    }
    else
    {
        m_bpduGuardErrDisabledPorts.erase(port_alias);
        SWSS_LOG_NOTICE("STP BPDU guard: port %s released (admin-up via SAI)",
                        port_alias.c_str());
    }

    persistBpduGuardErrDisabledPorts();
    return true;
}

void StpOrch::persistBpduGuardErrDisabledPorts()
{
    if (m_bpduGuardErrDisabledPorts.empty())
    {
        m_stpTable->del(BPDU_GUARD_STATE_KEY);
        return;
    }

    string joined;
    for (const auto &alias : m_bpduGuardErrDisabledPorts)
    {
        if (!joined.empty())
        {
            joined += ",";
        }
        joined += alias;
    }

    vector<FieldValueTuple> fvs = { FieldValueTuple(BPDU_GUARD_PORTS_FIELD, joined) };
    m_stpTable->set(BPDU_GUARD_STATE_KEY, fvs);
}

/*
 * The hold is gone without stpd lifting it: an admin-up from APP_DB (config
 * interface startup) went through over it, or the port was removed. The
 * record must go too: with it in place the next bpdu_guard_shutdown="yes"
 * from stpd would be skipped as already applied and the port would keep
 * forwarding, and a port recreated admin-up would be shut again by the
 * restore after an orchagent restart. The guard itself stays armed in stpd
 * and trips again on the next BPDU.
 */
void StpOrch::releaseBpduGuardErrDisableRecord(const string &port_alias, const string &why)
{
    SWSS_LOG_ENTER();

    if (m_bpduGuardErrDisabledPorts.erase(port_alias) == 0)
    {
        return;
    }

    SWSS_LOG_NOTICE("STP BPDU guard: port %s %s; err-disable record dropped",
                    port_alias.c_str(), why.c_str());
    persistBpduGuardErrDisabledPorts();
}

/*
 * Re-assert err-disables recorded before an orchagent restart. The port is
 * still guarded and stpd still holds it in protect_disabled_mask, but CONFIG_DB
 * has no record of the shut, so nothing else would bring it back down. Runs
 * once, after ports are ready.
 */
void StpOrch::restoreBpduGuardErrDisabledPorts()
{
    SWSS_LOG_ENTER();

    vector<FieldValueTuple> fvs;
    if (!m_stpTable->get(BPDU_GUARD_STATE_KEY, fvs))
    {
        return;
    }

    for (const auto &fv : fvs)
    {
        if (fvField(fv) != BPDU_GUARD_PORTS_FIELD)
        {
            continue;
        }

        stringstream ss(fvValue(fv));
        string alias;
        while (getline(ss, alias, ','))
        {
            if (alias.empty())
            {
                continue;
            }

            if (!gPortsOrch->setPortAdminStatusByAlias(
                    alias, false, PortsOrch::ADMIN_DOWN_HOLDER_STP_BPDU_GUARD))
            {
                SWSS_LOG_ERROR("STP BPDU guard: failed to re-assert err-disable on port %s "
                               "after restart", alias.c_str());
                continue;
            }

            m_bpduGuardErrDisabledPorts.insert(alias);
            SWSS_LOG_NOTICE("STP BPDU guard: re-asserted err-disable on port %s after restart",
                            alias.c_str());
        }
    }

    persistBpduGuardErrDisabledPorts();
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
                if(m_stpInstancesRefused.count(instance))
                {
                    it++;
                    continue;
                }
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

    if (!gPortsOrch->allPortsReady())
    {
        return;
    }

    if (!m_bpduGuardStateRestored)
    {
        m_bpduGuardStateRestored = true;
        restoreBpduGuardErrDisabledPorts();
    }

    string table_name = consumer.getTableName();
    if (table_name == APP_STP_VLAN_INSTANCE_TABLE_NAME)
    {
        doStpTask(consumer);
    }
    else if (table_name == APP_STP_PORT_TABLE_NAME)
    {
        doStpPortTask(consumer);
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

void StpOrch::publishMaxStpInstance()
{
    vector<FieldValueTuple> tuples;
    FieldValueTuple tuple("max_stp_inst", to_string(m_maxStpInstance));
    tuples.push_back(tuple);
    m_stpTable->set("GLOBAL", tuples);
}

bool StpOrch::updateMaxStpInstance(uint32_t max_stp_instances)
{
    m_maxStpInstance = (sai_uint16_t)max_stp_instances - 1;

    SWSS_LOG_NOTICE("StpOrch Max STP instances %d", m_maxStpInstance);
    publishMaxStpInstance();

    return true;
  
}