#include "pfcwdhworch.h"
#include "notifications.h"
#include "notifier.h"
#include "schema.h"
#include "switchorch.h"
#include "portsorch.h"
#include "sai_serialize.h"
#include "converter.h"

#include <algorithm>
#include <set>

#define PFC_WD_COUNTER_POLL_TIMEOUT_SEC  1

extern sai_object_id_t gSwitchId;
extern sai_switch_api_t* sai_switch_api;
extern sai_port_api_t* sai_port_api;
extern sai_queue_api_t* sai_queue_api;
extern SwitchOrch *gSwitchOrch;
extern PortsOrch *gPortsOrch;

PfcWdHwOrch::PfcWdHwOrch(DBConnector *db, vector<string> &tableNames,
                         const vector<sai_port_stat_t> &portStatIds):
    PfcWdBaseOrch(db, tableNames),
    c_portStatIds(portStatIds),
    m_detectionTimeMin(0),
    m_detectionTimeMax(0),
    m_restorationTimeMin(0),
    m_restorationTimeMax(0),
    m_pfcWdHwStateTable(make_shared<Table>(getStateDb().get(), STATE_PFC_WD_HW_STATE_TABLE_NAME)),
    m_cfgPfcWdTable(make_shared<Table>(db, CFG_PFC_WD_TABLE_NAME))
{
    SWSS_LOG_ENTER();

    // Mark hardware watchdog recovery in STATE_DB
    this->updateStateTable(PFC_WD_RECOVERY_MECHANISM, PFC_WD_RECOVERY_HARDWARE);
    this->updateDlrPacketActionInStateTable();

    SWSS_LOG_NOTICE("Initializing hardware-based PFC watchdog");

    initializeTimerRanges();
    registerCallbacks();
    recoverWarmReboot(db);

    SWSS_LOG_NOTICE("Hardware-based PFC watchdog initialization complete");
}

PfcWdRecoveryMode selectPfcWdRecoveryMode(bool dldrCapable, bool dlrInitCapable)
{
    if (dldrCapable && dlrInitCapable)
    {
        return PfcWdRecoveryMode::Hardware;
    }

    if (dlrInitCapable)
    {
        return PfcWdRecoveryMode::HybridDlr;
    }

    return PfcWdRecoveryMode::Software;
}

PfcWdHwOrch::~PfcWdHwOrch(void)
{
    SWSS_LOG_ENTER();

}

void PfcWdHwOrch::initializeTimerRanges()
{
    SWSS_LOG_ENTER();

    // Query hardware timer range capabilities
    sai_attribute_t attr_dld, attr_dlr;
    attr_dld.id = SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL_RANGE;
    attr_dlr.id = SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL_RANGE;

    sai_status_t status_dld = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr_dld);
    sai_status_t status_dlr = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr_dlr);

    if (status_dld == SAI_STATUS_SUCCESS && status_dlr == SAI_STATUS_SUCCESS)
    {
        m_detectionTimeMin = attr_dld.value.u32range.min;
        m_detectionTimeMax = attr_dld.value.u32range.max;
        m_restorationTimeMin = attr_dlr.value.u32range.min;
        m_restorationTimeMax = attr_dlr.value.u32range.max;

        SWSS_LOG_NOTICE("Hardware timer ranges - Detection: %u-%u ms, Restoration: %u-%u ms",
                       m_detectionTimeMin, m_detectionTimeMax,
                       m_restorationTimeMin, m_restorationTimeMax);

        // Store ranges in STATE_DB
        vector<FieldValueTuple> fvs = {
            { PFC_WD_HW_DETECTION_TIME_MIN,   to_string(m_detectionTimeMin)   },
            { PFC_WD_HW_DETECTION_TIME_MAX,   to_string(m_detectionTimeMax)   },
            { PFC_WD_HW_RESTORATION_TIME_MIN, to_string(m_restorationTimeMin) },
            { PFC_WD_HW_RESTORATION_TIME_MAX, to_string(m_restorationTimeMax) },
        };
        this->updateStateTable(fvs);

        m_timerRangesValid = true;
    }
    else
    {
        // Without the ranges the configured times cannot be checked against
        // the hardware, so they are accepted as given and SAI reports any
        // value it will not take.
        SWSS_LOG_WARN("Failed to query PFC watchdog hardware timer ranges (detection: %d, restoration: %d), "
                      "configured times will not be range checked",
                     status_dld, status_dlr);
    }
}

void PfcWdHwOrch::registerCallbacks()
{
    SWSS_LOG_ENTER();

    bool supported = gSwitchOrch->querySwitchCapability(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_QUEUE_PFC_DEADLOCK_NOTIFY);
    if (supported)
    {
        /* The SAI notification runs on a libsairedis thread, so it is forwarded to
         * the ASIC_DB NOTIFICATIONS channel and consumed here on the orchagent
         * thread instead, keeping the watchdog state single-threaded. */
        m_notificationsDb = make_shared<DBConnector>("ASIC_DB", 0);
        m_deadlockNotificationConsumer = new swss::NotificationConsumer(
            m_notificationsDb.get(), "NOTIFICATIONS");
        m_deadlockNotificationConsumer->setOpAllowList({SAI_SWITCH_NOTIFICATION_NAME_QUEUE_PFC_DEADLOCK});
        m_deadlockNotificationConsumer->setStatsLabel("PfcWdHwOrch:" SAI_SWITCH_NOTIFICATION_NAME_QUEUE_PFC_DEADLOCK);
        auto deadlockNotifier = new Notifier(m_deadlockNotificationConsumer, this,
                                             "PFC_WD_HW_DEADLOCK_NOTIFICATIONS");
        Orch::addExecutor(deadlockNotifier);

        auto interv = timespec { .tv_sec = PFC_WD_COUNTER_POLL_TIMEOUT_SEC, .tv_nsec = 0 };
        auto timer = new SelectableTimer(interv);
        Orch::addExecutor(new ExecutableTimer(timer, this, "PFC_WD_HW_COUNTERS_POLL"));
        timer->start();

        sai_attribute_t attr;
        attr.id = SAI_SWITCH_ATTR_QUEUE_PFC_DEADLOCK_NOTIFY;
        attr.value.ptr = (void *)on_queue_pfc_deadlock;   // forwards to ASIC_DB NOTIFICATIONS

        sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to register PFC deadlock notification callback (status: %d)", status);
        }
        else
        {
            SWSS_LOG_NOTICE("Registered PFC deadlock notification callback");
        }
    }
    else
    {
        SWSS_LOG_NOTICE("PFC deadlock notification not supported by hardware");
    }
}

void PfcWdHwOrch::recoverWarmReboot(DBConnector *db)
{
    SWSS_LOG_ENTER();

    // Re-apply existing CONFIG_DB entries after warm reboot
    Table cfgPfcWdTable(db, CFG_PFC_WD_TABLE_NAME);
    vector<string> keys;
    cfgPfcWdTable.getKeys(keys);

    if (!keys.empty())
    {
        SWSS_LOG_NOTICE("Found %zu existing PFC watchdog configuration(s), will re-apply after ports are ready",
                       keys.size());
        addExistingData(&cfgPfcWdTable);
    }
    else
    {
        SWSS_LOG_INFO("No existing PFC watchdog configuration found");
    }
}

void PfcWdHwOrch::doTask(NotificationConsumer &consumer)
{
    SWSS_LOG_ENTER();

    if (&consumer != m_deadlockNotificationConsumer)
    {
        return;
    }

    std::deque<KeyOpFieldsValuesTuple> entries;
    consumer.pops(entries);

    for (auto &entry : entries)
    {
        string op   = kfvOp(entry);
        string data = kfvKey(entry);

        if (op != SAI_SWITCH_NOTIFICATION_NAME_QUEUE_PFC_DEADLOCK)
        {
            continue;
        }

        uint32_t count = 0;
        sai_queue_deadlock_notification_data_t *deadlockData = nullptr;

        sai_deserialize_queue_deadlock_ntf(data, count, &deadlockData);

        onQueuePfcDeadlock(count, deadlockData);

        sai_deserialize_free_queue_deadlock_ntf(count, deadlockData);
    }
}

void PfcWdHwOrch::onQueuePfcDeadlock(uint32_t count, sai_queue_deadlock_notification_data_t *data)
{
    SWSS_LOG_ENTER();

    for (uint32_t i = 0; i < count; i++)
    {
        auto& notification = data[i];

        // Look up port information for this queue
        sai_object_id_t port_id = 0;
        string port_alias;
        uint8_t queue_index = 0;
        bool port_found = false;

        auto it = m_queueToPortMap.find(notification.queue_id);
        if (it != m_queueToPortMap.end())
        {
            port_id = it->second.port_id;
            port_alias = it->second.port_alias;
            queue_index = it->second.queue_index;
            port_found = true;
        }

        if (notification.event == SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED)
        {
            if (port_found)
            {
                // Report the storm only on the transition into it. The hardware
                // repeats DETECTED while the queue stays deadlocked, and each
                // report publishes a pfc-storm event, which would otherwise
                // inflate anything counting storms downstream.
                if (m_stormedQueues.insert(notification.queue_id).second)
                {
                    SWSS_LOG_DEBUG("PfcWdHwOrch: Queue 0x%" PRIx64 " entered storm", notification.queue_id);

                    initQueueCounters(sai_serialize_object_id(notification.queue_id),
                                      notification.queue_id);

                    this->report_pfc_storm(notification.queue_id, port_id,
                                          queue_index, port_alias, "");
                }
            }
            else
            {
                SWSS_LOG_WARN("PFC Watchdog detected PFC storm on queue id 0x%" PRIx64 ", port unknown", notification.queue_id);
            }

            // Recovery mode is not selectable from here. This notification reached us over
            // the ASIC_DB NOTIFICATIONS channel, so `notification` is a local copy that
            // sai_deserialize_free_queue_deadlock_ntf releases once this handler returns;
            // writing app_managed_recovery would set a field nothing reads and could not
            // travel back to SAI. Hardware-managed recovery is what the ASIC already does
            // for a port configured through configureHwWatchdog.
        }
        else if (notification.event == SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED)
        {
            if (port_found)
            {
                // Same as the detection side: report only the transition, so a
                // repeated RECOVERED does not publish a restore for a queue that
                // is not in storm.
                if (m_stormedQueues.erase(notification.queue_id) != 0)
                {
                    SWSS_LOG_DEBUG("PfcWdHwOrch: Queue 0x%" PRIx64 " left storm", notification.queue_id);

                    updateQueueCounters(sai_serialize_object_id(notification.queue_id),
                                        notification.queue_id, false);
                    m_queueBaselineStats.erase(notification.queue_id);

                    this->report_pfc_restored(notification.queue_id, port_id,
                                             queue_index, port_alias);
                }
            }
            else
            {
                SWSS_LOG_WARN("PFC Watchdog storm restored on queue id 0x%" PRIx64 ", port unknown", notification.queue_id);
            }
        }
        else
        {
            SWSS_LOG_ERROR("Unknown PFC deadlock event type %d on queue 0x%" PRIx64,
                          notification.event, notification.queue_id);
        }
    }
}

task_process_status PfcWdHwOrch::createEntry(const string& key, const vector<FieldValueTuple>& data)
{
    SWSS_LOG_ENTER();

    // GLOBAL configuration not supported for hardware watchdog
    if (key == PFC_WD_GLOBAL)
    {
        SWSS_LOG_INFO("Ignoring %s entry: the hardware watchdog takes its configuration per port",
                      key.c_str());

        return task_process_status::task_invalid_entry;
    }

    Port port;

    if (!gPortsOrch->getPort(key, port))
    {
        SWSS_LOG_ERROR("Invalid port interface %s", key.c_str());
        return task_process_status::task_invalid_entry;
    }

    if (port.m_type != Port::PHY)
    {
        SWSS_LOG_ERROR("Interface %s is not physical port", key.c_str());
        return task_process_status::task_invalid_entry;
    }

    // A SET behind its own deferred DEL waits for it, or the DEL would undo it
    auto *consumer = dynamic_cast<Consumer *>(getExecutor(CFG_PFC_WD_TABLE_NAME));
    if (consumer != nullptr)
    {
        auto range = consumer->m_toSync.equal_range(key);
        if (std::any_of(range.first, range.second,
                        [](const auto& t) { return kfvOp(t.second) == DEL_COMMAND; }))
        {
            if (m_pfcwd_ports.count(port.m_alias))
            {
                logWaitPending(port, "PFC watchdog on port " + port.m_alias +
                               " keeps its previous entry until its queued delete can run");
            }
            return task_process_status::task_need_retry;
        }
    }

    // A change writes the SET soon after the DEL; one long after it starts afresh
    auto deleted = m_stoppedByDeleteAt.find(port.m_alias);
    if (deleted != m_stoppedByDeleteAt.end())
    {
        if (std::chrono::steady_clock::now() - deleted->second > m_changeAfterDelete)
        {
            m_stoppedForChange.erase(port.m_alias);
        }
        m_stoppedByDeleteAt.erase(deleted);
    }

    HwWdEntry entry;
    string error;
    string badField;
    string badValue;
    switch (parseEntry(key, data, entry, error, badField, badValue))
    {
        case EntryCheck::Valid:
            break;
        case EntryCheck::TimerOutOfRange:
            if (timerSuperseded(key, badField, badValue))
            {
                m_waitingPorts.erase(port.m_alias);
                unpark(port.m_alias);
                return task_process_status::task_ignore;
            }
            /* fall through */
        case EntryCheck::Invalid:
            SWSS_LOG_ERROR("%s", error.c_str());
            m_waitingPorts.erase(port.m_alias);
            unpark(port.m_alias);
            // A refused entry leaves a port stopped for a change on its previous entry, unless no port
            // runs: the old action is then gone, and restoring it from one refused row could spread to all
            rearmStopped(port);
            m_stoppedForChange.erase(port.m_alias);
            m_rearmedAt.erase(port.m_alias);
            if (m_pfcwd_ports.count(port.m_alias))
            {
                // Nothing waits for the port any more
                m_pfcWdHwStateTable->hset(port.m_alias, "status", "configured");
            }
            return task_process_status::task_invalid_entry;
    }

    const uint32_t detectionTime = entry.detectionTime;
    const uint32_t restorationTime = entry.restorationTime;
    const PfcWdAction action = entry.action;
    const string& pfcStatHistory = entry.pfcStatHistory;

    if (pfcStatHistory == "enable")
    {
        // The field is only consumed by the software detection plugin, which reads it from
        // the queue's COUNTERS_DB entry. Hardware mode detects in the ASIC and runs no such
        // plugin, so there is nothing to honour the request. Accept the key so an existing
        // configuration that sets it stays valid, but say plainly that it does nothing here.
        SWSS_LOG_WARN("%s is not supported in hardware PFC watchdog mode and is ignored on %s",
                      PFC_STAT_HISTORY, key.c_str());
    }

    // All ports must use the same switch-level PFC DLR packet action.
    switch (actionFit(port, action))
    {
        case ActionFit::Applies:
            break;
        case ActionFit::Changing:
        {
            // A port that cannot stop yet would leave the ports stopped before it
            // with no watchdog, so they keep theirs until it can
            bool othersCanStop = !otherPortCannotStop(port.m_alias);
            // A re-armed port stops again only after a hold-off, so a storm that
            // comes and goes does not stop and start every port on each pass
            auto rearmed = m_rearmedAt.find(port.m_alias);
            bool holding = rearmed != m_rearmedAt.end() &&
                           std::chrono::steady_clock::now() - rearmed->second < m_rearmHoldOff;
            bool rearmedNow = false;
            if (othersCanStop && !holding && m_pfcwd_ports.count(port.m_alias))
            {
                if (portStormed(port.m_alias))
                {
                    logWaitPending(port, "PFC watchdog on port " + port.m_alias +
                                   " changes its action once its storm ends");
                    return task_process_status::task_need_retry;
                }
                rememberStopForChange(port.m_alias);
                if (!stopWdOnPort(port))
                {
                    m_stoppedForChange.erase(port.m_alias);
                    m_stopFailed.insert(port.m_alias);
                    logWaitPending(port, stopFailedWait(port));
                    return task_process_status::task_need_retry;
                }
            }
            else if (!othersCanStop && rearmStopped(port))
            {
                // It runs its previous entry, not the one CONFIG_DB asks for, until the others can stop
                m_rearmedAt[port.m_alias] = std::chrono::steady_clock::now();
                rearmedNow = true;
            }

            // A re-arm has just rewritten the row as configured
            logWaitPending(port, "PFC watchdog on port " + port.m_alias + " with action " +
                           serializeAction(action) + " waits for the ports using action " +
                           serializeAction(this->getPfcDlrPacketAction()) + " to change", rearmedNow);
            return task_process_status::task_need_retry;
        }
        case ActionFit::Conflict:
        {
            // Kept out of m_toSync, so the wait holds up no warm restart
            m_actionParked[port.m_alias] = action;

            // A port stopped for a change that cannot complete yet runs its previous entry again
            rearmStopped(port);
            logParked(port, action);
            writeParkedStatus(port);
            return task_process_status::task_ignore;
        }
    }

    // Check if port is already configured and has any queue in stormed state
    if (m_pfcwd_ports.find(port.m_alias) != m_pfcwd_ports.end())
    {
        if (isPortInStormedState(port))
        {
            logWaitPending(port, "PFC watchdog on port " + port.m_alias +
                           " applies its new entry once its storm ends");
            return task_process_status::task_need_retry;
        }
    }

    // A port without lossless TCs stays pending until it becomes PFC-ready. Its
    // first attempt already reported it failed, so retries return here without
    // rewriting STATE_DB or logging on every doTask pass. The mask is read
    // directly because getLosslessTcsForPort() logs whenever it finds none.
    uint8_t pfcMask = 0;
    if (m_pfcwdPendingPorts.count(port.m_alias) &&
        gPortsOrch->getPortPfcWatchdogStatus(port.m_port_id, &pfcMask) && pfcMask == 0)
    {
        return task_process_status::task_need_retry;
    }

    // The hardware watchdog has no in-place update, so an existing
    // configuration is torn down first. A port that was never configured has
    // nothing to stop, and issuing the disable anyway would clear intervals
    // and DLDR on queues that were never programmed.
    if (m_pfcwd_ports.find(port.m_alias) != m_pfcwd_ports.end())
    {
        SWSS_LOG_INFO("Disabling the existing hardware PFC watchdog on port %s before reconfiguring",
                      port.m_alias.c_str());
        if (!stopWdOnPort(port))
        {
            m_stopFailed.insert(port.m_alias);
            logWaitPending(port, stopFailedWait(port));
            return task_process_status::task_need_retry;
        }
    }

    if (!startWdOnPort(port, detectionTime, restorationTime, action, pfcStatHistory))
    {
        return handleStartWdOnPortFailure(port);
    }

    clearPfcWdPending(port);
    m_runningEntry[port.m_alias] = data;
    m_stopFailed.erase(port.m_alias);
    m_stoppedForChange.erase(port.m_alias);
    m_rearmedAt.erase(port.m_alias);
    m_waitingPorts.erase(port.m_alias);
    unpark(port.m_alias);
    SWSS_LOG_NOTICE("Started PFC Watchdog on port %s", port.m_alias.c_str());
    // Port is tracked in m_pfcwd_ports by configureHwWatchdog
    return task_process_status::task_success;
}

task_process_status PfcWdHwOrch::deleteEntry(const string& key)
{
    SWSS_LOG_ENTER();

    // GLOBAL is a config key, not a port, and createEntry already special-cases it.
    // Short-circuit before the port lookup so a routine DEL of PFC_WD|GLOBAL does not
    // log "Invalid port interface GLOBAL". The base class guards the same way.
    if (key == PFC_WD_GLOBAL)
    {
        return task_process_status::task_success;
    }

    // A removed row asks for no action
    unpark(key);
    m_stoppedForChange.erase(key);
    m_stoppedByDeleteAt.erase(key);
    m_rearmedAt.erase(key);

    Port port;
    if (!gPortsOrch->getPort(key, port))
    {
        SWSS_LOG_ERROR("Invalid port interface %s", key.c_str());
        m_waitingPorts.erase(key);
        return task_process_status::task_invalid_entry;
    }

    // If hardware watchdog is configured on this port, disallow deletion
    // while any lossless queue is still in stormed state.
    if (m_pfcwd_ports.find(port.m_alias) != m_pfcwd_ports.end())
    {
        if (isPortInStormedState(port))
        {
            SWSS_LOG_INFO(
                "Port %s is stormed, deferring the delete",
                port.m_alias.c_str());
            return task_process_status::task_need_retry;
        }
    }

    // A change may rewrite a row as a DEL and a SET (the CLI, a direct CONFIG_DB write), read together
    // or apart: the port can run its entry again if that SET's change cannot complete
    bool running = m_pfcwd_ports.count(key) != 0;
    if (running)
    {
        rememberStopForChange(key);
        m_stoppedByDeleteAt[key] = std::chrono::steady_clock::now();
    }

    // Delegate to base implementation to stop watchdog on the port and
    // update common bookkeeping. A failed teardown is retried rather than
    // dropped, so a queue is never left armed without a pending delete.
    task_process_status status = PfcWdBaseOrch::deleteEntry(key);
    if (status != task_process_status::task_success)
    {
        m_stoppedForChange.erase(key);
        m_stoppedByDeleteAt.erase(key);
        if (running && m_pfcwd_ports.count(key))
        {
            m_stopFailed.insert(key);
        }
    }
    if (status == task_process_status::task_failed)
    {
        return task_process_status::task_need_retry;
    }
    // Kept while the DEL waits, so a SET behind it logs and writes its wait once
    m_waitingPorts.erase(key);

    // A port deferred for a missing lossless TC is only removed from the pending
    // set when it starts, so a port deleted while still deferred would stay there
    // for the lifetime of the process.
    if (status == task_process_status::task_success)
    {
        clearPfcWdPending(port);
    }

    return status;
}

bool PfcWdHwOrch::startWdOnPort(const Port& port,
        uint32_t detectionTime, uint32_t restorationTime, PfcWdAction action, string pfcStatHistory)
{
    SWSS_LOG_ENTER();

    // For hardware-based watchdog, all hardware programming and flex counter
    // registration are handled in configureHwWatchdog().
    // Any existing configuration is cleaned up via stopWdOnPort() before this
    // function is invoked from createEntry().
    return configureHwWatchdog(port, detectionTime, restorationTime, action);
}

bool PfcWdHwOrch::stopWdOnPort(const Port& port)
{
    SWSS_LOG_ENTER();

    return disableHwWatchdog(port);
}

bool PfcWdHwOrch::startWdActionOnQueue(const string &event, sai_object_id_t queueId, const string &info)
{
    SWSS_LOG_ENTER();

    // Not used - hardware watchdog reports storms via SAI notifications

    SWSS_LOG_ERROR("startWdActionOnQueue is not supported for hardware-based PFC watchdog. "
                  "Queue 0x%" PRIx64 ", event: %s. Hardware handles actions automatically.",
                  queueId, event.c_str());

    return false;
}

bool PfcWdHwOrch::readBackTimerValue(const Port& port, sai_port_attr_t attrId,
                                     const set<uint8_t>& losslessTc, uint32_t expected,
                                     uint32_t& actual, const string& timerName)
{
    vector<sai_map_t> readBack(PFC_WD_TC_MAX);
    for (uint32_t i = 0; i < PFC_WD_TC_MAX; i++)
    {
        readBack[i].key = i;
        readBack[i].value = 0;
    }

    sai_attribute_t attr;
    attr.id = attrId;
    attr.value.maplist.count = PFC_WD_TC_MAX;
    attr.value.maplist.list = readBack.data();

    sai_status_t status = sai_port_api->get_port_attribute(port.m_port_id, 1, &attr);
    if (status == SAI_STATUS_SUCCESS && attr.value.maplist.count > 0)
    {
        for (uint32_t i = 0; i < attr.value.maplist.count; i++)
        {
            uint8_t tcKey = static_cast<uint8_t>(attr.value.maplist.list[i].key);
            if (losslessTc.find(tcKey) != losslessTc.end())
            {
                actual = attr.value.maplist.list[i].value;
                break;
            }
        }

        // 0: none configured, the hardware keeps its timer
        if (expected != 0 && actual != expected)
        {
            SWSS_LOG_WARN("%s time mismatch on port %s: sent %u, hardware has %u",
                          timerName.c_str(), port.m_alias.c_str(), expected, actual);
        }
        return true;
    }
    else
    {
        SWSS_LOG_WARN("Failed to read back %s time on port %s (status: %d)",
                      timerName.c_str(), port.m_alias.c_str(), status);
        return false;
    }
}

void PfcWdHwOrch::mapQueuesToPort(const Port& port, const set<uint8_t>& losslessTc)
{
    SWSS_LOG_ENTER();

    // The deadlock notification carries only a queue id, so keep the port and
    // TC each watched queue belongs to for the lookup in onQueuePfcDeadlock().
    for (auto tc : losslessTc)
    {
        if (tc >= port.m_queue_ids.size())
        {
            continue;
        }

        sai_object_id_t queueId = port.m_queue_ids[tc];

        PortQueueInfo info;
        info.port_id = port.m_port_id;
        info.port_alias = port.m_alias;
        info.queue_index = tc;
        m_queueToPortMap[queueId] = info;

        SWSS_LOG_NOTICE("Watching queue 0x%" PRIx64 " on port %s TC %d",
                        queueId, port.m_alias.c_str(), tc);
    }
}

bool PfcWdHwOrch::configureHwWatchdog(const Port& port, uint32_t detectionTime,
                                      uint32_t restorationTime, PfcWdAction action)
{
    SWSS_LOG_ENTER();

    // Validate port has lossless TCs before configuring hardware
    set<uint8_t> losslessTc;
    if (!getLosslessTcsForPort(port, losslessTc))
    {
        writeFailureStatus(port);
        return false;
    }

    SWSS_LOG_NOTICE("Configuring hardware watchdog on port %s: detection=%ums, restoration=%s, action=%s",
                    port.m_alias.c_str(), detectionTime,
                    restorationTime ? (to_string(restorationTime) + "ms").c_str() : "unchanged",
                    serializeAction(action).c_str());

    // Cleanup handler called on configuration failure
    auto handleFailure = [this, &port](const string& errorMsg) -> bool {
        SWSS_LOG_ERROR("%s", errorMsg.c_str());
        disableHwWatchdog(port, /*bestEffort=*/true);
        writeFailureStatus(port);
        return false;
    };

    // Configure switch-level action if needed
    if (!configureSwitchAction(port, action, handleFailure))
    {
        return false;
    }

    // Configure detection and restoration intervals
    if (!configureTimerIntervals(port, losslessTc, detectionTime, restorationTime, handleFailure))
    {
        return false;
    }

    // Enable deadlock detection/recovery on queues
    if (!enableDldrOnLosslessQueues(port, losslessTc, detectionTime, restorationTime, handleFailure))
    {
        return false;
    }

    // Keep the queue to port mapping the deadlock notification needs
    mapQueuesToPort(port, losslessTc);

    initializeQueueStats(port, losslessTc);

    // Track this port
    m_pfcwd_ports.insert(port.m_alias);
    // A port starting with the action in force can make a change wait again,
    // unless it is itself changing (a port running its previous entry again)
    if (m_changingTo != PfcWdAction::PFC_WD_ACTION_UNKNOWN && !changeQueuedTo(port.m_alias, m_changingTo))
    {
        m_changingTo = PfcWdAction::PFC_WD_ACTION_UNKNOWN;
    }

    SWSS_LOG_NOTICE("Successfully configured hardware PFC watchdog on port %s with %zu lossless TCs",
                   port.m_alias.c_str(), losslessTc.size());

    // Read back and verify timer values from hardware
    uint32_t actualHwDetectionTime = detectionTime;
    uint32_t actualHwRestorationTime = restorationTime;

    readBackTimerValue(port, SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL, losslessTc,
                      detectionTime, actualHwDetectionTime, "Detection");
    readBackTimerValue(port, SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL, losslessTc,
                      restorationTime, actualHwRestorationTime, "Restoration");

    // Write success to STATE_DB
    vector<FieldValueTuple> fvs;
    fvs.emplace_back("recovery_type", "hardware");
    fvs.emplace_back("status", "configured");
    fvs.emplace_back("hw_detection_time", to_string(actualHwDetectionTime));
    fvs.emplace_back("hw_restoration_time", to_string(actualHwRestorationTime));
    fvs.emplace_back("configured_detection_time", to_string(detectionTime));
    if (restorationTime != 0)
    {
        fvs.emplace_back("configured_restoration_time", to_string(restorationTime));
    }

    fvs.emplace_back("action", serializeAction(action));
    m_pfcWdHwStateTable->set(port.m_alias, fvs);

    return true;
}

bool PfcWdHwOrch::configureSwitchAction(const Port& port, PfcWdAction action,
                                        const function<bool(const string&)>& handleFailure)
{
    SWSS_LOG_ENTER();

    // Only set action if not already configured
    if (this->getPfcDlrPacketAction() != PfcWdAction::PFC_WD_ACTION_UNKNOWN)
    {
        return true;
    }

    sai_packet_action_t sai_action;
    if (action == PfcWdAction::PFC_WD_ACTION_DROP)
    {
        sai_action = SAI_PACKET_ACTION_DROP;
    }
    else if (action == PfcWdAction::PFC_WD_ACTION_FORWARD)
    {
        sai_action = SAI_PACKET_ACTION_FORWARD;
    }
    else
    {
        return handleFailure("Unsupported PFC DLR packet action: " + serializeAction(action));
    }

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION;
    attr.value.u32 = sai_action;

    sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        return handleFailure("Failed to set switch level PFC DLR packet action to " +
                           serializeAction(action) + " on port " + port.m_alias +
                           ": " + to_string(status));
    }

    SWSS_LOG_NOTICE("Set PFC DLR packet action to %s at switch level (SAI action: %d)",
                   serializeAction(action).c_str(), sai_action);

    this->setPfcDlrPacketAction(action);
    this->updateDlrPacketActionInStateTable();

    return true;
}

bool PfcWdHwOrch::configureTimerIntervals(const Port& port, const set<uint8_t>& losslessTc,
                                          uint32_t detectionTime, uint32_t restorationTime,
                                          const function<bool(const string&)>& handleFailure)
{
    SWSS_LOG_ENTER();

    // Build map lists for detection and restoration intervals
    std::vector<sai_map_t> dld_map_list;
    std::vector<sai_map_t> dlr_map_list;

    for (auto tc : losslessTc)
    {
        sai_map_t dld_map;
        dld_map.key = tc;
        dld_map.value = detectionTime;
        dld_map_list.push_back(dld_map);

        sai_map_t dlr_map;
        dlr_map.key = tc;
        dlr_map.value = restorationTime;
        dlr_map_list.push_back(dlr_map);
    }

    // Set detection interval on port
    sai_attribute_t attr_dld;
    attr_dld.id = SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL;
    attr_dld.value.maplist.count = static_cast<uint32_t>(dld_map_list.size());
    attr_dld.value.maplist.list = dld_map_list.data();

    sai_status_t status = sai_port_api->set_port_attribute(port.m_port_id, &attr_dld);
    if (status != SAI_STATUS_SUCCESS)
    {
        return handleFailure("Failed to set PFC DLD interval on port " + port.m_alias +
                           ": " + to_string(status));
    }

    SWSS_LOG_NOTICE("Set PFC DLD (detection) interval on port %s to %u ms for %zu TCs",
                   port.m_alias.c_str(), detectionTime, losslessTc.size());

    // Optional: DLDR arms on detection alone; without one the port keeps the timer the hardware holds
    if (restorationTime == 0)
    {
        SWSS_LOG_NOTICE("No restoration time on port %s, keeping the recovery timer the hardware holds",
                        port.m_alias.c_str());
        return true;
    }

    // Set restoration interval on port
    sai_attribute_t attr_dlr;
    attr_dlr.id = SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL;
    attr_dlr.value.maplist.count = static_cast<uint32_t>(dlr_map_list.size());
    attr_dlr.value.maplist.list = dlr_map_list.data();

    status = sai_port_api->set_port_attribute(port.m_port_id, &attr_dlr);
    if (status != SAI_STATUS_SUCCESS)
    {
        return handleFailure("Failed to set PFC DLR interval on port " + port.m_alias +
                           ": " + to_string(status));
    }

    SWSS_LOG_NOTICE("Set PFC DLR (restoration) interval on port %s to %u ms for %zu TCs",
                   port.m_alias.c_str(), restorationTime, losslessTc.size());

    return true;
}

bool PfcWdHwOrch::enableDldrOnLosslessQueues(const Port& port, const set<uint8_t>& losslessTc,
                                             uint32_t detectionTime, uint32_t restorationTime,
                                             const function<bool(const string&)>& handleFailure)
{
    SWSS_LOG_ENTER();

    // Enable PFC DLDR on each lossless queue
    for (auto tc : losslessTc)
    {
        if (tc >= port.m_queue_ids.size())
        {
            SWSS_LOG_ERROR("TC %d exceeds queue count %zu on port %s",
                          tc, port.m_queue_ids.size(), port.m_alias.c_str());
            continue;
        }

        sai_object_id_t queueId = port.m_queue_ids[tc];

        sai_attribute_t attr_enable;
        attr_enable.id = SAI_QUEUE_ATTR_ENABLE_PFC_DLDR;
        attr_enable.value.booldata = true;

        sai_status_t status = sai_queue_api->set_queue_attribute(queueId, &attr_enable);
        if (status != SAI_STATUS_SUCCESS)
        {
            return handleFailure("Failed to enable PFC DLDR on port " + port.m_alias +
                               " queue " + to_string(tc) + " (0x" +
                               sai_serialize_object_id(queueId) + "): " + to_string(status));
        }

        SWSS_LOG_NOTICE("Enabled PFC DLDR on port %s TC %d queue 0x%" PRIx64 " (detection: %u ms, restoration: %s)",
                       port.m_alias.c_str(), tc, queueId, detectionTime,
                       restorationTime ? (to_string(restorationTime) + " ms").c_str() : "unchanged");
    }

    return true;
}

bool PfcWdHwOrch::disableQueueDldr(const Port& port, uint8_t tc, sai_object_id_t queueId)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr_enable;
    attr_enable.id = SAI_QUEUE_ATTR_ENABLE_PFC_DLDR;
    attr_enable.value.booldata = false;

    sai_status_t status = sai_queue_api->set_queue_attribute(queueId, &attr_enable);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to disable PFC DLDR on port %s queue %d (0x%" PRIx64 "): %d",
                      port.m_alias.c_str(), tc, queueId, status);
        return false;
    }

    SWSS_LOG_INFO("Disabled PFC DLDR on port %s TC %d queue 0x%" PRIx64,
                 port.m_alias.c_str(), tc, queueId);
    return true;
}

void PfcWdHwOrch::clearQueueCounterState(sai_object_id_t queueId)
{
    SWSS_LOG_ENTER();

    const string queueIdStr = sai_serialize_object_id(queueId);

    // A queue torn down mid storm is restored by the teardown, not by the
    // hardware.
    if (m_stormedQueues.count(queueId) != 0)
    {
        updateQueueCounters(queueIdStr, queueId, false);
    }

    m_queueBaselineStats.erase(queueId);

    // Only the status is removed; the accumulated counters stay for
    // `show pfcwd stats`.
    getCountersTable()->hdel(queueIdStr, PFC_WD_QUEUE_STATUS);
}

bool PfcWdHwOrch::disableHwWatchdog(const Port& port, bool bestEffort)
{
    SWSS_LOG_ENTER();

    // A PORT_QOS_MAP update can clear the PFC mask while the watchdog is running,
    // so an empty lossless TC set only means there is no queue left to reprogram.
    // The port level teardown and the bookkeeping below still have to run, or the
    // port keeps its intervals and the tracked action stays set with no port
    // configured, which then rejects every later action change.
    std::set<uint8_t> losslessTc;
    if (!getLosslessTcsForPort(port, losslessTc))
    {
        SWSS_LOG_INFO("No lossless TC on port %s, clearing the port level watchdog state only",
                      port.m_alias.c_str());
    }

    SWSS_LOG_NOTICE("Disabling hardware watchdog on port %s", port.m_alias.c_str());

    bool cleanupOk = true;

    // Disable PFC DLDR on each lossless queue and remove from queue→port mapping
    for (auto tc : losslessTc)
    {
        if (tc >= port.m_queue_ids.size())
        {
            SWSS_LOG_ERROR("TC %d exceeds queue count %zu on port %s",
                          tc, port.m_queue_ids.size(), port.m_alias.c_str());
            continue;
        }

        sai_object_id_t queueId = port.m_queue_ids[tc];

        // Tracking is kept for a queue that could not be disabled, so the
        // caller can retry instead of orphaning an armed queue.
        if (!disableQueueDldr(port, tc, queueId))
        {
            cleanupOk = false;
            continue;
        }

        clearQueueCounterState(queueId);
        // The hardware stops watching the queue, so a storm still open in the
        // history ends here instead of waiting for a RECOVERED that cannot come.
        interruptStorm(port.m_alias, tc);
        m_queueToPortMap.erase(queueId);
        m_stormedQueues.erase(queueId);
    }

    // The lossless TC set may have shrunk since the port was configured, so drop
    // anything still mapped to this port instead of only the TCs seen above.
    for (auto it = m_queueToPortMap.begin(); it != m_queueToPortMap.end(); )
    {
        if (it->second.port_alias == port.m_alias)
        {
            if (!disableQueueDldr(port, it->second.queue_index, it->first))
            {
                cleanupOk = false;
                ++it;
                continue;
            }

            clearQueueCounterState(it->first);
            interruptStorm(it->second.port_alias, it->second.queue_index);
            m_stormedQueues.erase(it->first);
            it = m_queueToPortMap.erase(it);
        }
        else
        {
            ++it;
        }
    }

    // A queue that could not be disabled is still armed, so the port keeps its
    // intervals, its tracking and its STATE_DB entry, and the caller retries.
    if (!cleanupOk && !bestEffort)
    {
        return false;
    }

    // Clear detection and restoration intervals on port level
    std::vector<sai_map_t> empty_map_list;

    // Clear detection interval
    sai_attribute_t attr_dld;
    attr_dld.id = SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL;
    attr_dld.value.maplist.count = 0;
    attr_dld.value.maplist.list = nullptr;

    sai_status_t status = sai_port_api->set_port_attribute(port.m_port_id, &attr_dld);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Failed to clear PFC DLD interval on port %s: %d", port.m_alias.c_str(), status);
    }

    // Clear restoration interval
    sai_attribute_t attr_dlr;
    attr_dlr.id = SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL;
    attr_dlr.value.maplist.count = 0;
    attr_dlr.value.maplist.list = nullptr;

    status = sai_port_api->set_port_attribute(port.m_port_id, &attr_dlr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Failed to clear PFC DLR interval on port %s: %d", port.m_alias.c_str(), status);
    }

    // Remove port from tracking set
    m_pfcwd_ports.erase(port.m_alias);
    m_runningEntry.erase(port.m_alias);
    m_stopFailed.erase(port.m_alias);

    // Remove entry from STATE_DB
    m_pfcWdHwStateTable->del(port.m_alias);

    // If no ports have hardware watchdog configured, reset action to unknown.
    // Only the tracked action is cleared: the switch level attribute is left as
    // programmed so that reconfiguring the last port does not flap the action
    // through FORWARD, and it is rewritten by configureSwitchAction() as soon as
    // a port is configured again.
    if (m_pfcwd_ports.empty())
    {
        this->setPfcDlrPacketAction(PfcWdAction::PFC_WD_ACTION_UNKNOWN);
        this->updateDlrPacketActionInStateTable();
        SWSS_LOG_NOTICE("All hardware PFC watchdog ports disabled, reset action to UNKNOWN");
    }

    if (cleanupOk)
    {
        SWSS_LOG_NOTICE("Successfully disabled hardware PFC watchdog on port %s",
                       port.m_alias.c_str());
    }

    return cleanupOk;
}

bool PfcWdHwOrch::readHwCounters(sai_object_id_t queueId, PfcWdHwStats& counters)
{
    SWSS_LOG_ENTER();

    // The shared SAI read, as the software watchdog uses. It runs only on
    // DETECTED, on RECOVERED and once a second while the queue is in storm, and
    // an ASIC-fresh sample cannot be reordered against another counter group's
    // publish the way a COUNTERS_DB read can. RX stays 0: the hardware watchdog
    // acts only on the egress queue and has no ingress action to count.
    return PfcWdBaseOrch::readQueueSaiStats(queueId, counters);
}

void PfcWdHwOrch::initQueueCounters(const string& queueIdStr, sai_object_id_t queueId)
{
    SWSS_LOG_ENTER();

    // An unusable sample is not a baseline. The storm is still recorded, and
    // the first sampled pass of the timer seeds the baseline.
    PfcWdHwStats hwStats = {};
    const bool sampled = readHwCounters(queueId, hwStats);

    PfcWdHwStats discarded = {};
    PfcWdHwStats& baseline = sampled ? m_queueBaselineStats[queueId] : discarded;
    if (!sampled)
    {
        SWSS_LOG_WARN("No hardware counters yet for queue 0x%" PRIx64 ", recording the storm without a baseline",
                      queueId);
    }

    PfcWdBaseOrch::beginStormCounters(getCountersTable(), queueIdStr, hwStats, baseline);
}

void PfcWdHwOrch::updateQueueCounters(const string& queueIdStr, sai_object_id_t queueId,
                                      bool periodic)
{
    SWSS_LOG_ENTER();

    PfcWdHwStats hwStats = {};
    const bool sampled = readHwCounters(queueId, hwStats);

    // A periodic pass with nothing to read adds nothing. A recovery closes the
    // storm with or without a sample.
    if (!sampled && periodic)
    {
        return;
    }

    auto it = m_queueBaselineStats.find(queueId);
    const bool baselineValid = sampled && it != m_queueBaselineStats.end();

    // A sample with no baseline becomes the baseline instead of being charged.
    PfcWdHwStats discarded = {};
    PfcWdHwStats& baseline = sampled ? m_queueBaselineStats[queueId] : discarded;

    PfcWdBaseOrch::accumulateStormCounters(getCountersTable(), queueIdStr, hwStats,
                                           baseline, periodic, baselineValid);
}

void PfcWdHwOrch::initializeQueueStats(const Port& port, const set<uint8_t>& losslessTc)
{
    SWSS_LOG_ENTER();

    // The counters are read from SAI while a queue is in storm, so no queue is
    // registered for polling here. mapQueuesToPort() owns the mapping.
    for (auto tc : losslessTc)
    {
        if (tc >= port.m_queue_ids.size())
        {
            continue;
        }

        string queueIdStr = sai_serialize_object_id(port.m_queue_ids[tc]);

        // Mark the queue operational without clearing its accumulated counters,
        // as PfcWdActionHandler::initWdCounters does. A storm the stats show as
        // still open was interrupted by a restart: its RECOVERED cannot arrive
        // any more, and left open it would swallow the next storm's detect
        // count. Close it; a storm that is in fact still running is re-detected
        // by the hardware and counted as a new one.
        auto stats = getQueueStats(queueIdStr);
        if (stats.detectCount > stats.restoreCount)
        {
            SWSS_LOG_NOTICE("Closing PFC storm left open across a restart on queue %s",
                            queueIdStr.c_str());
            stats.restoreCount = stats.detectCount;
        }
        stats.operational = true;
        updateQueueStats(queueIdStr, stats);

        // Close its history entry too
        interruptStorm(port.m_alias, tc);
    }
}

void PfcWdHwOrch::doTask(SelectableTimer &timer)
{
    SWSS_LOG_ENTER();

    // A parked entry is logged at WARN once it has waited m_waitWarnAfter; a port
    // with a task queued is logged by that task instead
    auto *consumer = dynamic_cast<Consumer *>(getExecutor(CFG_PFC_WD_TABLE_NAME));
    for (const auto& parked : m_actionParked)
    {
        Port port;
        if ((consumer == nullptr || consumer->m_toSync.count(parked.first) == 0) &&
            gPortsOrch->getPort(parked.first, port))
        {
            logParked(port, parked.second);
        }
    }

    for (auto queueId : m_stormedQueues)
    {
        updateQueueCounters(sai_serialize_object_id(queueId), queueId, true);
    }
}

// A timer outside the hardware range can be a value CONFIG_DB has stopped holding:
// tasks loaded at startup wait for the ports, and are processed before a change
// written meanwhile is read. The change is applied when it is read, so the old
// value is not an error. Only a different value for the same timer counts: that
// is certain to arrive as a later task, while a timer CONFIG_DB lacks may be a
// field merged in from an older task, with no change behind it.
// The caller ends the task with task_ignore: the entry was neither applied nor
// refused.
bool PfcWdHwOrch::timerSuperseded(const string& key, const string& field, const string& value)
{
    vector<FieldValueTuple> current;
    m_cfgPfcWdTable->get(key, current);

    for (const auto& fv : current)
    {
        if (fvField(fv) == field && fvValue(fv) != value)
        {
            SWSS_LOG_NOTICE("PFC watchdog %s %s ms on port %s not applied: outside the hardware "
                            "range, and CONFIG_DB now holds %s ms",
                            field.c_str(), value.c_str(), key.c_str(), fvValue(fv).c_str());
            return true;
        }
    }

    return false;
}

void PfcWdHwOrch::writeFailureStatus(const Port& port)
{
    vector<FieldValueTuple> fvs;
    fvs.emplace_back("recovery_type", "hardware");
    fvs.emplace_back("status", "failed");
    m_pfcWdHwStateTable->set(port.m_alias, fvs);
}

bool PfcWdHwOrch::isPortInStormedState(const Port& port)
{
    SWSS_LOG_ENTER();

    // Get PFC mask to identify lossless queues
    uint8_t pfcMask = 0;
    if (!gPortsOrch->getPortPfcWatchdogStatus(port.m_port_id, &pfcMask))
    {
        // The mask is unreadable, so no lossless queue can be inspected. The port
        // is reported as not stormed: treating it as stormed instead would make
        // the configuration undeletable for as long as the read keeps failing.
        SWSS_LOG_WARN("Failed to get PFC mask on port %s", port.m_alias.c_str());
        return false;
    }

    // Check each lossless queue to see if any is in stormed state
    for (uint8_t i = 0; i < PFC_WD_TC_MAX; i++)
    {
        if ((pfcMask & (1 << i)) == 0)
        {
            continue;  // Skip non-lossless queues
        }

        if (i >= port.m_queue_ids.size())
        {
            continue;
        }

        sai_object_id_t queueId = port.m_queue_ids[i];

        if (m_stormedQueues.count(queueId) != 0)
        {
            SWSS_LOG_WARN("Port %s has queue %d (0x%" PRIx64 ") in stormed state",
                         port.m_alias.c_str(), i, queueId);
            return true;
        }
    }

    return false;
}


PfcWdHwOrch::EntryCheck PfcWdHwOrch::parseEntry(const string& key, const vector<FieldValueTuple>& data,
                                              HwWdEntry& entry, string& error,
                                              string& badField, string& badValue) const
{
    // A timer outside the hardware range is told apart from other errors, as the
    // value may be one CONFIG_DB has already replaced.
    auto outOfRange = [&](const string& field, const string& value, const string& reason) {
        badField = field;
        badValue = value;
        error = reason;
        return EntryCheck::TimerOutOfRange;
    };
    auto invalid = [&](const string& reason) {
        error = reason;
        return EntryCheck::Invalid;
    };

    // The timers as configured, to compare with what CONFIG_DB holds now
    string detectionTimeValue;
    string restorationTimeValue;

    for (const auto& i : data)
    {
        const auto &field = fvField(i);
        const auto &value = fvValue(i);

        try
        {
            if (field == PFC_WD_DETECTION_TIME)
            {
                entry.detectionTime = to_uint<uint32_t>(value);
                detectionTimeValue = value;
            }
            else if (field == PFC_WD_RESTORATION_TIME)
            {
                entry.restorationTime = to_uint<uint32_t>(value);
                restorationTimeValue = value;
            }
            else if (field == PFC_WD_ACTION)
            {
                entry.action = deserializeAction(value);
                if (entry.action == PfcWdAction::PFC_WD_ACTION_UNKNOWN)
                {
                    return invalid("Invalid PFC Watchdog action " + value);
                }
            }
            else if (field == PFC_STAT_HISTORY)
            {
                entry.pfcStatHistory = value;
            }
            else
            {
                return invalid("Unknown PFC Watchdog configuration field " + field);
            }
        }
        catch (const invalid_argument& e)
        {
            return invalid("Failed to parse PFC Watchdog " + key + " attribute " + field +
                           " invalid argument error");
        }
        catch (const out_of_range& e)
        {
            return invalid("Failed to parse PFC Watchdog " + key + " attribute " + field +
                           " out of range error");
        }
        catch (...)
        {
            return invalid("Failed to parse PFC Watchdog " + key + " attribute " + field +
                           ". Unknown error has been occurred");
        }
    }

    if (entry.detectionTime == 0)
    {
        return invalid(string(PFC_WD_DETECTION_TIME) + " missing");
    }

    // Hardware detection and recovery are one SAI attribute, so a queue cannot
    // be watched without also being recovered. Only drop and forward are
    // supported here.
    if (entry.action == PfcWdAction::PFC_WD_ACTION_ALERT)
    {
        return invalid(serializeAction(entry.action) + " is not supported in hardware PFC watchdog mode on " +
                       key + ", use drop or forward");
    }

    // Checked after parsing so a missing detection time is caught; restoration time is optional
    if (m_timerRangesValid)
    {
        if (entry.detectionTime < m_detectionTimeMin || entry.detectionTime > m_detectionTimeMax)
        {
            return outOfRange(PFC_WD_DETECTION_TIME, detectionTimeValue,
                              "Detection time " + to_string(entry.detectionTime) +
                              " ms is outside the supported range [" + to_string(m_detectionTimeMin) + "-" +
                              to_string(m_detectionTimeMax) + "] ms on port " + key);
        }

        if (entry.restorationTime != 0 &&
            (entry.restorationTime < m_restorationTimeMin || entry.restorationTime > m_restorationTimeMax))
        {
            return outOfRange(PFC_WD_RESTORATION_TIME, restorationTimeValue,
                              "Restoration time " + to_string(entry.restorationTime) +
                              " ms is outside the supported range [" + to_string(m_restorationTimeMin) + "-" +
                              to_string(m_restorationTimeMax) + "] ms on port " + key);
        }
    }

    if (entry.pfcStatHistory != "enable" && entry.pfcStatHistory != "disable")
    {
        return invalid(entry.pfcStatHistory + " is invalid value for " + PFC_STAT_HISTORY);
    }

    return EntryCheck::Valid;
}

PfcWdHwOrch::ActionFit PfcWdHwOrch::actionFit(const Port& port, PfcWdAction action)
{
    // The action can change when no port is configured, or only this one is. After a restart
    // the first row in key order sets it, and rows asking for another are parked unwatched.
    PfcWdAction currentAction = this->getPfcDlrPacketAction();
    bool isSinglePortReconfiguration = (m_pfcwd_ports.size() == 1 &&
                                        m_pfcwd_ports.find(port.m_alias) != m_pfcwd_ports.end());
    if (currentAction == PfcWdAction::PFC_WD_ACTION_UNKNOWN || currentAction == action ||
        isSinglePortReconfiguration)
    {
        return ActionFit::Applies;
    }

    // Otherwise every other running port must be removed or set to this action; each
    // stops as its entry is processed. Changing holds in a pass until m_changingTo is reset.
    if (action == m_changingTo)
    {
        return ActionFit::Changing;
    }

    auto changing = [&](const string& alias) { return alias == port.m_alias || changeQueuedTo(alias, action); };
    // A conflict usually goes on for the port that blocked the last check, so that
    // port is tried first rather than every running port each time.
    if (m_pfcwd_ports.count(m_actionBlocker) && !changing(m_actionBlocker))
    {
        return ActionFit::Conflict;
    }
    auto blocker = std::find_if_not(m_pfcwd_ports.begin(), m_pfcwd_ports.end(), changing);
    if (blocker != m_pfcwd_ports.end())
    {
        m_actionBlocker = *blocker;
        return ActionFit::Conflict;
    }
    m_changingTo = action;
    return ActionFit::Changing;
}

bool PfcWdHwOrch::changeQueuedTo(const string& alias, PfcWdAction action)
{
    // The queue as it is now: m_toSync is ordered by key, not arrival, so the
    // port's task may still be queued behind the entry being processed.
    auto *consumer = dynamic_cast<Consumer *>(getExecutor(CFG_PFC_WD_TABLE_NAME));
    if (consumer == nullptr || consumer->m_toSync.count(alias) == 0)
    {
        // A parked entry passed parseEntry before it was parked
        auto parked = m_actionParked.find(alias);
        return parked != m_actionParked.end() && parked->second == action;
    }
    // A key holds at most a DEL followed by a SET, so the last task is what applies
    auto range = consumer->m_toSync.equal_range(alias);
    const auto& last = std::prev(range.second)->second;
    if (kfvOp(last) == DEL_COMMAND)
    {
        return true;
    }

    // Only a SET that will be applied changes the port; one refused for its
    // timers or fields leaves it on the action in force.
    HwWdEntry entry;
    string error;
    string badField;
    string badValue;
    return parseEntry(alias, kfvFieldsValues(last), entry, error, badField, badValue) == EntryCheck::Valid &&
           entry.action == action;
}

bool PfcWdHwOrch::portStormed(const string& alias) const
{
    // As isPortInStormedState, without its log, as a waiting change asks on every pass
    for (auto queueId : m_stormedQueues)
    {
        auto it = m_queueToPortMap.find(queueId);
        if (it != m_queueToPortMap.end() && it->second.port_alias == alias)
        {
            return true;
        }
    }

    return false;
}

bool PfcWdHwOrch::otherPortCannotStop(const string& alias) const
{
    // A port in storm cannot be reprogrammed, a failed stop leaves the port running,
    // and a re-armed port holds off before stopping again
    auto blocks = [&](const string& other) { return other != alias && m_pfcwd_ports.count(other); };
    if (std::any_of(m_stopFailed.begin(), m_stopFailed.end(), blocks))
    {
        return true;
    }
    auto now = std::chrono::steady_clock::now();
    if (std::any_of(m_rearmedAt.begin(), m_rearmedAt.end(),
                    [&](const auto& r) { return blocks(r.first) && now - r.second < m_rearmHoldOff; }))
    {
        return true;
    }
    for (auto queueId : m_stormedQueues)
    {
        auto it = m_queueToPortMap.find(queueId);
        if (it != m_queueToPortMap.end() && blocks(it->second.port_alias))
        {
            return true;
        }
    }

    return false;
}

void PfcWdHwOrch::logParked(const Port& port, PfcWdAction action)
{
    bool running = m_pfcwd_ports.count(port.m_alias) != 0;
    logWaitOnce(port.m_alias, "PFC watchdog on port " + port.m_alias + " with action " +
                serializeAction(action) + " is not applied: other ports use action " +
                serializeAction(this->getPfcDlrPacketAction()) +
                ", and the hardware has one action for all ports" +
                (running ? "; the port keeps its previous watchdog" : "; the port has no watchdog"),
                !running);
}

bool PfcWdHwOrch::writePendingStatus(const Port& port)
{
    // The row's action and hw_* still describe the watchdog that runs
    if (!m_pfcwd_ports.count(port.m_alias))
    {
        return false;
    }
    m_pfcWdHwStateTable->hset(port.m_alias, "status", "pending");
    return true;
}

void PfcWdHwOrch::logWaitPending(const Port& port, const string& wait, bool rewrite)
{
    if (logWaitOnce(port.m_alias, wait) || rewrite)
    {
        writePendingStatus(port);
    }
}

string PfcWdHwOrch::stopFailedWait(const Port& port) const
{
    return "PFC watchdog on port " + port.m_alias + " keeps its previous entry: it could not be stopped";
}

void PfcWdHwOrch::writeParkedStatus(const Port& port)
{
    if (!writePendingStatus(port))
    {
        writeFailureStatus(port);
    }
}

void PfcWdHwOrch::unpark(const string& alias)
{
    if (m_actionParked.erase(alias))
    {
        // The port no longer counts as changing to the action it was parked for
        m_changingTo = PfcWdAction::PFC_WD_ACTION_UNKNOWN;
    }
}

void PfcWdHwOrch::rememberStopForChange(const string& alias)
{
    auto running = m_runningEntry.find(alias);
    if (running != m_runningEntry.end())
    {
        m_stoppedForChange[alias] = running->second;
    }
}

bool PfcWdHwOrch::rearmStopped(const Port& port)
{
    auto stopped = m_stoppedForChange.find(port.m_alias);
    if (stopped == m_stoppedForChange.end() || m_pfcwd_ports.count(port.m_alias))
    {
        return false;
    }

    // Only while the action it ran is still the one in force
    HwWdEntry entry;
    string error;
    string badField;
    string badValue;
    if (parseEntry(port.m_alias, stopped->second, entry, error, badField, badValue) != EntryCheck::Valid ||
        entry.action != this->getPfcDlrPacketAction())
    {
        return false;
    }

    // Kept until the start succeeds, so a failed re-arm is tried again
    if (!startWdOnPort(port, entry.detectionTime, entry.restorationTime, entry.action, entry.pfcStatHistory))
    {
        SWSS_LOG_WARN("PFC watchdog on port %s could not run its previous entry again", port.m_alias.c_str());
        return false;
    }

    clearPfcWdPending(port);
    m_runningEntry[port.m_alias] = stopped->second;
    m_stoppedForChange.erase(stopped);
    SWSS_LOG_NOTICE("PFC watchdog on port %s runs its previous entry (action %s) again until its change can complete",
                    port.m_alias.c_str(), serializeAction(entry.action).c_str());
    return true;
}

void PfcWdHwOrch::doTask(Consumer& consumer)
{
    SWSS_LOG_ENTER();

    // What is queued may have changed since the last pass
    m_changingTo = PfcWdAction::PFC_WD_ACTION_UNKNOWN;
    PfcWdAction before = this->getPfcDlrPacketAction();
    PfcWdBaseOrch::doTask(consumer);

    if ((consumer.getDbName() == "CONFIG_DB") && (consumer.getTableName() == CFG_PFC_WD_TABLE_NAME))
    {
        // Entries that waited earlier in the pass for the action to change apply now, not a pass later
        if (this->getPfcDlrPacketAction() != before && !consumer.m_toSync.empty())
        {
            m_changingTo = PfcWdAction::PFC_WD_ACTION_UNKNOWN;
            PfcWdBaseOrch::doTask(consumer);
        }
        retryParked(consumer);
    }
}

void PfcWdHwOrch::retryParked(Consumer& consumer)
{
    // Every entry is judged before any leaves m_actionParked, as a parked port
    // counts as changing for the others
    vector<string> fit;
    for (auto it = m_actionParked.begin(); it != m_actionParked.end();)
    {
        const string& alias = it->first;

        Port port;
        if (!gPortsOrch->getPort(alias, port))
        {
            m_waitingPorts.erase(alias);
            it = m_actionParked.erase(it);
            m_changingTo = PfcWdAction::PFC_WD_ACTION_UNKNOWN;
            continue;
        }

        // A task queued for the port decides for it
        if (!consumer.m_toSync.count(alias) && actionFit(port, it->second) != ActionFit::Conflict)
        {
            fit.push_back(alias);
        }
        ++it;
    }

    deque<KeyOpFieldsValuesTuple> retries;
    for (const auto& alias : fit)
    {
        // Without a row the port's DEL is on the way
        vector<FieldValueTuple> fvs;
        if (m_cfgPfcWdTable->get(alias, fvs))
        {
            SWSS_LOG_INFO("PFC watchdog on port %s with action %s can now be applied",
                          alias.c_str(), serializeAction(m_actionParked[alias]).c_str());
            retries.emplace_back(alias, SET_COMMAND, fvs);
        }
        unpark(alias);
    }

    if (!retries.empty())
    {
        consumer.addToSync(retries);
    }
}

bool PfcWdHwOrch::logWaitOnce(const string& alias, const string& wait, bool warnFirst)
{
    auto now = std::chrono::steady_clock::now();
    auto& state = m_waitingPorts[alias];
    if (state.wait != wait)
    {
        state = { wait, now, warnFirst };
        if (warnFirst)
        {
            SWSS_LOG_WARN("%s", wait.c_str());
        }
        else
        {
            SWSS_LOG_NOTICE("%s", wait.c_str());
        }
        return true;
    }

    if (!state.warned && now - state.since >= m_waitWarnAfter)
    {
        state.warned = true;
        SWSS_LOG_WARN("%s: still waiting after %lld s", wait.c_str(),
                      static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - state.since).count()));
    }
    return false;
}
