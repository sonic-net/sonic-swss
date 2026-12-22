#include "pfcwdhworch.h"
#include "converter.h"
#include "portsorch.h"
#include "sai_serialize.h"
#include "schema.h"
#include <algorithm>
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
                mask |= 1u << entries[i].key.prio;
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

void PfcWdHwOrch::detectStorm(sai_object_id_t queueId)
{
    auto it = m_queueToPortMap.find(queueId);
    if (it == m_queueToPortMap.end() || m_stormedQueues.count(queueId) || m_pendingPfcChanges.count(queueId))
        return;

    const auto& info = it->second;
    if (m_globalMode)
    {
        Port port;
        PfcQueueMap mapping;
        if (!gPortsOrch->getPort(info.port_id, port) ||
            (port.m_pfc_rx_mask && !mapping.read(info.port_id, port.m_pfc_rx_mask)))
        {
            if (m_pendingDetections.insert(queueId).second)
                SWSS_LOG_WARN("Cannot verify RX PFC on %s:%u, will retry", info.port_alias.c_str(), info.queue_index);
            return;
        }
        m_pendingDetections.erase(queueId);
        // DETECTED can arrive after the user has disabled RX PFC.
        if (!(mapping.priorities(info.queue_index) & port.m_pfc_rx_mask))
            return;
    }

    if (m_stormedQueues.insert(queueId).second)
    {
        initQueueCounters(sai_serialize_object_id(queueId), queueId);
        report_pfc_storm(queueId, info.port_id, info.queue_index, info.port_alias, "");
    }
}

void PfcWdHwOrch::update(SubjectType type, void *context)
{
    if (!m_globalMode || type != SUBJECT_TYPE_PORT_PFC_RX_CHANGE)
        return;

    const auto& change = *static_cast<const PortPfcRxUpdate *>(context);
    if (!(change.oldMask & ~change.newMask))
        return;

    // Only look up the binding once for all affected queues on this port.
    vector<sai_object_id_t> affected;
    for (const auto *queues : {&m_stormedQueues, &m_pendingDetections})
    {
        for (auto queueId : *queues)
        {
            const auto it = m_queueToPortMap.find(queueId);
            if (it != m_queueToPortMap.end() && it->second.port_id == change.portId)
                affected.push_back(queueId);
        }
    }
    if (affected.empty())
        return;

    // PORT_QOS_MAP deletion can unbind the map before disabling all PFC.
    PfcQueueMap mapping;
    if (change.newMask && !mapping.read(change.portId, change.oldMask | change.newMask))
    {
        SWSS_LOG_WARN("Cannot verify RX PFC change on port 0x%" PRIx64 ", will retry", change.portId);
        for (auto queueId : affected)
            m_pendingPfcChanges[queueId].emplace(change.oldMask, change.newMask);
        return;
    }

    // SAI can end mitigation without RECOVERED when the last priority
    // for the queue is disabled. Do not change DLDR or the watchdog mask.
    for (auto queueId : affected)
    {
        const auto priorities = mapping.priorities(m_queueToPortMap.at(queueId).queue_index);
        if (!change.newMask || ((change.oldMask & priorities) && !(change.newMask & priorities)))
            finishStorm(queueId, true);
    }
}

void PfcWdHwOrch::retryPfcChecks()
{
    for (auto it = m_pendingPfcChanges.begin(); it != m_pendingPfcChanges.end();)
    {
        const auto queueId = it->first;
        const auto& info = m_queueToPortMap.at(queueId);
        uint8_t required = 0;
        for (const auto& change : it->second)
            required |= change.first | change.second;
        PfcQueueMap mapping;
        if (!mapping.read(info.port_id, required))
        {
            ++it;
            continue;
        }
        const auto priorities = mapping.priorities(info.queue_index);
        const bool interrupted = std::any_of(it->second.begin(), it->second.end(),
            [priorities](const RxTransition& change) {
                return (change.first & priorities) && !(change.second & priorities);
            });
        it = m_pendingPfcChanges.erase(it);
        if (interrupted)
            finishStorm(queueId, true);
    }

    // detectStorm can erase the current entry. A pending OFF takes precedence.
    for (auto it = m_pendingDetections.begin(); it != m_pendingDetections.end();)
    {
        detectStorm(*it++);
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
    DBConnector appl("APPL_DB", 0);
    Table instorm(&appl, "PFC_WD_TABLE_INSTORM");
    Table swstate(getStateDb().get(), "PFC_WD_SW_STATE_TABLE");
    for (auto table : {&instorm, &swstate})
    {
        table->getKeys(keys);
        for (const auto& key : keys) table->del(key);
    }
    DBConnector flexDb("FLEX_COUNTER_DB", 0);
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

bool PfcWdHwOrch::programGlobal(const GlobalConfig& config)
{
    // GLOBAL mode uses only switch-level timer attributes.
    for (auto item : {std::make_pair(SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL, config.detection),
                      std::make_pair(SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL, config.restoration)})
    {
        std::array<sai_map_t, PFC_WD_TC_MAX> map{};
        for (uint32_t tc = 0; tc < map.size(); ++tc)
        {
            map[tc].key = static_cast<int32_t>(tc);
            map[tc].value = item.second;
        }
        sai_attribute_t attr{};
        attr.id = item.first;
        attr.value.maplist.count = static_cast<uint32_t>(map.size());
        attr.value.maplist.list = map.data();
        auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to set GLOBAL PFC watchdog timer %d: %d", attr.id, status);
            return false;
        }
        // Log the configured value that SAI returns.
        std::array<sai_map_t, PFC_WD_TC_MAX> readback{};
        for (uint32_t tc = 0; tc < readback.size(); ++tc)
            readback[tc].key = static_cast<int32_t>(tc);
        sai_attribute_t getAttr{};
        getAttr.id = item.first;
        getAttr.value.maplist.count = static_cast<uint32_t>(readback.size());
        getAttr.value.maplist.list = readback.data();
        if (sai_switch_api->get_switch_attribute(gSwitchId, 1, &getAttr) == SAI_STATUS_SUCCESS &&
            getAttr.value.maplist.count > 0 && getAttr.value.maplist.list != nullptr)
            SWSS_LOG_NOTICE("GLOBAL PFC watchdog timer %d configured %u ms, SAI readback %u ms",
                            getAttr.id, item.second, getAttr.value.maplist.list[0].value);
    }
    sai_attribute_t action{};
    action.id = SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION;
    action.value.s32 = config.action == PfcWdAction::PFC_WD_ACTION_DROP ?
                       SAI_PACKET_ACTION_DROP : SAI_PACKET_ACTION_FORWARD;
    if (sai_switch_api->set_switch_attribute(gSwitchId, &action) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set GLOBAL PFC watchdog action");
        return false;
    }
    return true;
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
        m_globalConfig = next;
        return task_process_status::task_success;
    }
    // Finish any pending teardown before programming timers after a failed rollback.
    if (!m_globalConfig.enabled && !disableGlobalPorts())
        return task_process_status::task_need_retry;
    if (changed)
    {
        if (!programGlobal(next))
        {
            // Restore the previous timer pair and action after a partial SAI failure.
            if (m_globalConfig.enabled && !programGlobal(m_globalConfig))
            {
                // No port can be treated as fully armed until the timers are valid again.
                // Keep failed queue mappings for the next cleanup attempt.
                m_globalConfig.enabled = false;
                m_pfcwd_ports.clear();
                if (!disableGlobalPorts())
                    SWSS_LOG_ERROR("Failed to disable all PFC watchdog queues after GLOBAL rollback failure");
            }
            return task_process_status::task_need_retry;
        }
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
            if (tc >= port.m_queue_ids.size()) { armed = false; continue; }
            sai_attribute_t attr{};
            attr.id = SAI_QUEUE_ATTR_ENABLE_PFC_DLDR;
            attr.value.booldata = true;
            if (sai_queue_api->set_queue_attribute(port.m_queue_ids[tc], &attr) != SAI_STATUS_SUCCESS)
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
    for (const auto queueId : m_stormedQueues)
    {
        const auto queue = m_queueToPortMap.find(queueId);
        if (queue != m_queueToPortMap.end() && queue->second.port_alias == name)
            return false;
    }

    bool complete = true;
    for (auto it = m_queueToPortMap.begin(); it != m_queueToPortMap.end();)
    {
        if (it->second.port_alias != name) { ++it; continue; }
        sai_attribute_t attr{};
        attr.id = SAI_QUEUE_ATTR_ENABLE_PFC_DLDR;
        attr.value.booldata = false;
        if (sai_queue_api->set_queue_attribute(it->first, &attr) != SAI_STATUS_SUCCESS)
        {
            complete = false;
            ++it;
            continue;
        }
        m_pendingDetections.erase(it->first);
        m_pendingPfcChanges.erase(it->first);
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
    m_globalPorts.erase(name);
    return task_process_status::task_success;
}
