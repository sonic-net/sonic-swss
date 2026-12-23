#include "pfcwdhworch.h"
#include "converter.h"
#include "portsorch.h"
#include "schema.h"
#include <array>

extern sai_object_id_t gSwitchId;
extern sai_switch_api_t *sai_switch_api;
extern sai_queue_api_t *sai_queue_api;
extern PortsOrch *gPortsOrch;
extern sai_port_api_t *sai_port_api;
extern sai_qos_map_api_t *sai_qos_map_api;

namespace
{
// A priority is not necessarily the queue index. Only use explicit entries
// for enabled priorities. A missing binding or a failed GET is not a zero mask.
struct PfcQueueMap
{
    std::array<sai_qos_map_t, PFC_WD_TC_MAX> entries{};
    uint32_t count = 0;

    uint8_t priorities(uint8_t queueIndex) const
    {
        uint8_t mask = 0;
        for (uint32_t i = 0; i < count; ++i)
            if (entries[i].value.queue_index == queueIndex)
                mask |= static_cast<uint8_t>(1u << entries[i].key.prio);
        return mask;
    }

    bool read(sai_object_id_t portId, uint8_t required);
};

bool PfcQueueMap::read(sai_object_id_t portId, uint8_t required)
{
    sai_attribute_t binding{};
    binding.id = SAI_PORT_ATTR_QOS_PFC_PRIORITY_TO_QUEUE_MAP;
    if (sai_port_api->get_port_attribute(portId, 1, &binding) != SAI_STATUS_SUCCESS ||
        binding.value.oid == SAI_NULL_OBJECT_ID)
        return false;

    sai_attribute_t mapping{};
    mapping.id = SAI_QOS_MAP_ATTR_MAP_TO_VALUE_LIST;
    mapping.value.qosmap = {static_cast<uint32_t>(entries.size()), entries.data()};
    if (sai_qos_map_api->get_qos_map_attribute(binding.value.oid, 1, &mapping) != SAI_STATUS_SUCCESS ||
        mapping.value.qosmap.count > entries.size())
        return false;

    uint8_t seen = 0;
    count = mapping.value.qosmap.count;
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto priority = entries[i].key.prio;
        if (priority >= PFC_WD_TC_MAX || (seen & (1u << priority)))
            return false;
        seen |= 1u << priority;
    }
    return (seen & required) == required;
}
}

void PfcWdHwOrch::update(SubjectType type, void *context)
{
    if (!m_globalMode || type != SUBJECT_TYPE_PORT_PFC_RX_CHANGE)
        return;

    const auto& change = *static_cast<const PortPfcRxUpdate *>(context);
    const bool removed = (change.oldMask & ~change.newMask) != 0;

    // A DETECTED notification can still be in transit. Include queues that
    // have no recorded storm. On additions, only disabled queues need a check.
    vector<sai_object_id_t> affected;
    for (const auto& queue : m_queueToPortMap)
    {
        const auto& info = queue.second;
        if (info.port_id == change.portId && (removed || info.rx_pfc_disabled))
            affected.push_back(queue.first);
    }
    if (affected.empty())
        return;

    // PORT_QOS_MAP deletion can unbind the map before disabling all RX PFC.
    PfcQueueMap mapping;
    if (change.newMask && !mapping.read(change.portId, change.oldMask | change.newMask))
    {
        SWSS_LOG_ERROR("Cannot read PFC priority-to-queue map for port 0x%" PRIx64
                       " (RX PFC 0x%02x to 0x%02x). Keeping PFC watchdog queue state",
                       change.portId, change.oldMask, change.newMask);
        return;
    }

    for (auto queueId : affected)
    {
        auto& info = m_queueToPortMap.at(queueId);
        const auto priorities = mapping.priorities(info.queue_index);
        if (change.newMask & priorities)
            info.rx_pfc_disabled = false;
        else if (!change.newMask || (change.oldMask & priorities))
        {
            info.rx_pfc_disabled = true;
            finishStorm(queueId, true);
        }
    }
}

bool PfcWdHwOrch::supportsGlobalRecovery()
{
    static const std::pair<sai_object_type_t, sai_attr_id_t> required[] = {
        {SAI_OBJECT_TYPE_QUEUE, SAI_QUEUE_ATTR_ENABLE_PFC_DLDR},
        {SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL},
        {SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL},
        {SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION},
        {SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_QUEUE_PFC_DEADLOCK_NOTIFY},
    };
    for (const auto& item : required)
    {
        sai_attr_capability_t capability{};
        const auto status = sai_query_attribute_capability(gSwitchId, item.first, item.second, &capability);
        if (status != SAI_STATUS_SUCCESS || !capability.set_implemented)
        {
            SWSS_LOG_ERROR("GLOBAL PFC watchdog requires SET for object %d attribute %d (status %d, SET %d)",
                           item.first, item.second, status, capability.set_implemented);
            return false;
        }
    }
    return true;
}

void PfcWdHwOrch::cleanupSoftwareState()
{
    // Delete only watchdog-owned fields. Other counter consumers share these hashes.
    vector<string> keys;
    getCountersTable()->getKeys(keys);
    for (const auto& key : keys)
    {
        vector<FieldValueTuple> values;
        getCountersTable()->get(key, values);
        for (const auto& value : values)
        {
            const auto& field = fvField(value);
            bool lua = field == "SAI_QUEUE_STAT_PACKETS_last" ||
                       field == "SAI_QUEUE_ATTR_PAUSE_STATUS_last" ||
                       (field.find("SAI_PORT_STAT_PFC_") == 0 &&
                        field.size() >= 5 && field.compare(field.size() - 5, 5, "_last") == 0);
            if (field.find("PFC_WD_") == 0 || field == "BIG_RED_SWITCH_MODE" ||
                field == "PFC_STAT_HISTORY" || lua)
                getCountersTable()->hdel(key, field);
        }
    }
    DBConnector appl("APPL_DB", 0, false, "", true);
    Table instorm(&appl, "PFC_WD_TABLE_INSTORM");
    Table swstate(getStateDb().get(), "PFC_WD_SW_STATE_TABLE");
    for (auto table : {&instorm, &swstate})
    {
        table->getKeys(keys);
        for (const auto& key : keys) table->del(key);
    }
    DBConnector flexDb("FLEX_COUNTER_DB", 0, false, "", true);
    Table flexTable(&flexDb, FLEX_COUNTER_TABLE);
    const string pfcWdPrefix = string(PFC_WD_FLEX_COUNTER_GROUP) + ":";
    flexTable.getKeys(keys);
    for (const auto& key : keys)
    {
        if (key.find(pfcWdPrefix) == 0) flexTable.del(key);
    }
    Table flexGroup(&flexDb, FLEX_COUNTER_GROUP_TABLE);
    flexGroup.del(PFC_WD_FLEX_COUNTER_GROUP);
}

static bool setGlobalTimer(sai_switch_attr_t id, uint32_t interval)
{
    std::array<sai_map_t, PFC_WD_TC_MAX> map{};
    for (uint32_t tc = 0; tc < map.size(); ++tc)
    {
        map[tc].key = static_cast<int32_t>(tc);
        map[tc].value = interval;
    }

    sai_attribute_t attr{};
    attr.id = id;
    attr.value.maplist.count = static_cast<uint32_t>(map.size());
    attr.value.maplist.list = map.data();
    const auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set GLOBAL PFC watchdog timer %d: %d", id, status);
        return false;
    }
    SWSS_LOG_NOTICE("GLOBAL PFC watchdog timer %d configured %u ms", id, interval);
    return true;
}

bool PfcWdHwOrch::programGlobal(const GlobalConfig& config)
{
    // The first failure leaves the previous policy in effect.
    if (!setGlobalTimer(SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL, config.detection))
        return false;

    const bool restorationSet = setGlobalTimer(SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL, config.restoration);
    if (restorationSet)
    {
        sai_attribute_t action{};
        action.id = SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION;
        action.value.s32 = config.action == PfcWdAction::PFC_WD_ACTION_DROP ?
                           SAI_PACKET_ACTION_DROP : SAI_PACKET_ACTION_FORWARD;
        const auto status = sai_switch_api->set_switch_attribute(gSwitchId, &action);
        if (status == SAI_STATUS_SUCCESS)
            return true;
        SWSS_LOG_ERROR("Failed to set GLOBAL PFC watchdog action: %d", status);
    }

    // No queues are armed until the first complete policy is installed.
    if (!m_globalConfig.enabled)
        return false;

    // Restore only timers that changed before the failed SET.
    bool restored = true;
    if (config.detection != m_globalConfig.detection)
        restored = setGlobalTimer(SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL, m_globalConfig.detection);
    if (restorationSet && config.restoration != m_globalConfig.restoration &&
        !setGlobalTimer(SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL, m_globalConfig.restoration))
        restored = false;

    if (!restored)
    {
        // Keep failed queue mappings for the next cleanup attempt.
        m_globalConfig.enabled = false;
        m_pfcwd_ports.clear();
        if (!disableGlobalPorts())
            SWSS_LOG_ERROR("Failed to disable all PFC watchdog queues after GLOBAL rollback failure");
    }
    return false;
}

task_process_status PfcWdHwOrch::applyGlobal(const vector<FieldValueTuple>& data)
{
    // A newer SET can replace a pending removal, even with the same timer values.
    // Finish disabling the old queues before processing the latest configuration.
    if (m_globalRemovalPending)
    {
        if (!m_stormedQueues.empty() || !disableGlobalPorts())
            return task_process_status::task_need_retry;
        m_globalRemovalPending = false;
    }

    // CONFIG_DB is authoritative: HDEL and partial SET must not reuse a deleted timer.
    Table cfg(m_configDb, CFG_PFC_WD_TABLE_NAME);
    vector<FieldValueTuple> values;
    if (!cfg.get(PFC_WD_GLOBAL, values)) values = data;
    GlobalConfig next;
    bool haveDetection = false, haveRestoration = false;
    bool valid = true;
    for (const auto& value : values)
    {
        const auto& field = fvField(value);
        try
        {
            if (field == PFC_WD_DETECTION_TIME)
            {
                haveDetection = true;
                next.detection = to_uint<uint32_t>(fvValue(value));
            }
            else if (field == PFC_WD_RESTORATION_TIME)
            {
                haveRestoration = true;
                next.restoration = to_uint<uint32_t>(fvValue(value));
            }
            else if (field == PFC_WD_ACTION) next.action = deserializeAction(fvValue(value));
        }
        catch (const std::exception&)
        {
            valid = false;
        }
    }
    valid = valid && haveDetection == haveRestoration &&
            (next.action == PfcWdAction::PFC_WD_ACTION_DROP ||
             next.action == PfcWdAction::PFC_WD_ACTION_FORWARD);
    next.enabled = haveDetection && haveRestoration;
    if (next.enabled)
    {
        valid = valid && next.detection >= 20 && next.detection <= 7500 &&
                next.restoration >= 20 && next.restoration <= 60000;
        if (m_timerRangesValid)
            valid = valid && next.detection >= m_detectionTimeMin && next.detection <= m_detectionTimeMax &&
                            next.restoration >= m_restorationTimeMin && next.restoration <= m_restorationTimeMax;
    }
    if (!valid)
    {
        SWSS_LOG_ERROR("Invalid GLOBAL PFC watchdog timers or action; keeping the values in effect");
        return task_process_status::task_invalid_entry;
    }
    bool changed = next.enabled != m_globalConfig.enabled || next.detection != m_globalConfig.detection ||
                   next.restoration != m_globalConfig.restoration || next.action != m_globalConfig.action;
    if (changed && !m_stormedQueues.empty()) return task_process_status::task_need_retry;
    if (!next.enabled)
    {
        if (!disableGlobalPorts())
        {
            m_globalRemovalPending = true;
            return task_process_status::task_need_retry;
        }
        m_loggedDldrFailures.clear();
        m_globalConfig = next;
        return task_process_status::task_success;
    }
    // Finish any pending teardown before programming timers after a failed rollback.
    if (!m_globalConfig.enabled && !disableGlobalPorts())
        return task_process_status::task_need_retry;
    if (changed)
    {
        if (!programGlobal(next))
            return task_process_status::task_need_retry;
        m_globalConfig = next;
        setPfcDlrPacketAction(next.action);
        updateDlrPacketActionInStateTable();
    }
    return reconcileGlobalPorts() ? task_process_status::task_success : task_process_status::task_need_retry;
}

task_process_status PfcWdHwOrch::addGlobalPort(const string& name)
{
    Port port;
    if (!gPortsOrch->getPort(name, port) || port.m_type != Port::PHY)
        return task_process_status::task_invalid_entry;
    m_globalPorts.insert(name);
    // Per-port timers/action intentionally do not participate in HW configuration.
    return reconcileGlobalPorts() ? task_process_status::task_success : task_process_status::task_need_retry;
}

bool PfcWdHwOrch::setGlobalDldr(sai_object_id_t queueId, bool enable)
{
    sai_attribute_t attr{};
    attr.id = SAI_QUEUE_ATTR_ENABLE_PFC_DLDR;
    attr.value.booldata = enable;
    const auto status = sai_queue_api->set_queue_attribute(queueId, &attr);
    const auto& info = m_queueToPortMap.at(queueId);
    if (status != SAI_STATUS_SUCCESS)
    {
        if (m_loggedDldrFailures[info.port_alias].emplace(queueId, enable).second)
        {
            SWSS_LOG_ERROR("Failed to %s PFC DLDR on port %s queue %u (0x%" PRIx64 "): %d",
                           enable ? "enable" : "disable", info.port_alias.c_str(),
                           static_cast<unsigned int>(info.queue_index), queueId, status);
        }
        return false;
    }

    auto failures = m_loggedDldrFailures.find(info.port_alias);
    if (failures != m_loggedDldrFailures.end())
    {
        failures->second.erase({queueId, enable});
        if (failures->second.empty())
            m_loggedDldrFailures.erase(failures);
    }
    return true;
}

bool PfcWdHwOrch::reconcileGlobalPorts()
{
    // Only the GLOBAL task can decide whether the operator restored the timers.
    if (m_globalRemovalPending) return false;
    if (!m_globalConfig.enabled)
    {
        // A failed rollback can leave queues armed even if no new SET arrives.
        return m_queueToPortMap.empty() || (m_stormedQueues.empty() && disableGlobalPorts());
    }
    bool complete = true;
    for (const auto& name : m_globalPorts)
    {
        if (m_pfcwd_ports.count(name)) continue;
        Port port;
        set<uint8_t> tcs;
        if (!gPortsOrch->getPort(name, port) || !getLosslessTcsForPort(port, tcs, !m_pfcwdPendingPorts.count(name)))
        {
            m_pfcwdPendingPorts.insert(name);
            complete = false;
            continue;
        }
        m_pfcwdPendingPorts.erase(name);
        // A previous failed arm may have left a queue mapped. Finish its teardown
        // before attempting another complete arm of this port.
        if (!disableGlobalPort(name))
        {
            complete = false;
            continue;
        }
        mapQueuesToPort(port, tcs);
        initializeQueueStats(port, tcs);
        bool armed = true;
        for (auto tc : tcs)
        {
            if (tc >= port.m_queue_ids.size() || !setGlobalDldr(port.m_queue_ids[tc], true))
                armed = false;
        }
        if (!armed)
        {
            disableGlobalPort(name);
            complete = false;
            continue;
        }
        m_pfcwd_ports.insert(name);
        SWSS_LOG_NOTICE("Started PFC Watchdog on port %s", name.c_str());
    }
    return complete;
}

bool PfcWdHwOrch::disableGlobalPorts()
{
    // A partial arm can leave mappings for a port outside m_pfcwd_ports.
    auto ports = m_pfcwd_ports;
    for (const auto& queue : m_queueToPortMap)
        ports.insert(queue.second.port_alias);

    bool complete = true;
    for (const auto& port : ports)
    {
        if (!disableGlobalPort(port))
            complete = false;
    }
    return complete;
}

bool PfcWdHwOrch::disableGlobalPort(const string& name)
{
    // The PFC mask can change between DETECTED and RECOVERED. Check the
    // tracked queues before disabling any queue on this port.
    for (auto queueId : m_stormedQueues)
    {
        const auto queue = m_queueToPortMap.find(queueId);
        if (queue != m_queueToPortMap.end() && queue->second.port_alias == name)
            return false;
    }

    bool complete = true;
    for (auto it = m_queueToPortMap.begin(); it != m_queueToPortMap.end();)
    {
        if (it->second.port_alias != name) { ++it; continue; }
        if (!setGlobalDldr(it->first, false))
        {
            complete = false;
            ++it;
            continue;
        }
        clearQueueCounterState(it->first);
        it = m_queueToPortMap.erase(it);
    }
    if (complete) m_pfcwd_ports.erase(name);
    return complete;
}

task_process_status PfcWdHwOrch::removeGlobalPort(const string& name)
{
    if (!disableGlobalPort(name)) return task_process_status::task_need_retry;
    m_pfcwdPendingPorts.erase(name);
    m_loggedDldrFailures.erase(name);
    m_globalPorts.erase(name);
    return task_process_status::task_success;
}
