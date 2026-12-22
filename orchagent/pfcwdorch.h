#ifndef PFC_WATCHDOG_H
#define PFC_WATCHDOG_H

#include "orch.h"
#include "port.h"
#include "pfcactionhandler.h"
#include "pfcwdcounters.h"
#include "producertable.h"
#include "notificationconsumer.h"
#include "timer.h"
#include "events.h"
#include "table.h"

extern "C" {
#include "sai.h"
}

// ============================================================================
// Global macros used across base and derived classes (PfcWdBaseOrch,
// PfcWdSwOrch, PfcWdHwOrch)
// ============================================================================

#define PFC_WD_RECOVERY_MECHANISM       "RECOVERY_MECHANISM"
#define PFC_WD_RECOVERY_SOFTWARE        "SOFTWARE"
#define PFC_WD_RECOVERY_HARDWARE        "HARDWARE"
#define PFC_WD_TC_MAX                   8

// State and configuration table identifiers
#define PFC_WD_FLEX_COUNTER_GROUP       "PFC_WD"
#define PFC_WD_GLOBAL                   "GLOBAL"

#define PFC_WD_ACTION                   "action"
#define PFC_WD_DETECTION_TIME           "detection_time"
#define PFC_WD_RESTORATION_TIME         "restoration_time"
#define PFC_STAT_HISTORY                "pfc_stat_history"
#define PFC_WD_DLR_PACKET_ACTION        "DLR_PACKET_ACTION"
#define PFC_WD_STATE_KEY                "PFC_WD"

// Software watchdog per-queue state, in STATE_DB
#define PFC_WD_SW_STATE_TABLE           "PFC_WD_SW_STATE_TABLE"

// Default timer limits in milliseconds, overridable via getTimerRange()
#define PFC_WD_DETECTION_TIME_MAX       (5 * 1000)
#define PFC_WD_DETECTION_TIME_MIN       100
#define PFC_WD_RESTORATION_TIME_MAX     (60 * 1000)
#define PFC_WD_RESTORATION_TIME_MIN     100

inline std::string getPfcWdPluginPlatform(const std::string &platform)
{
    return isCiscoPlatform(platform) ? CISCO_8000_PLATFORM_SUBSTRING : platform;
}

enum class PfcWdAction
{
    PFC_WD_ACTION_UNKNOWN,
    PFC_WD_ACTION_FORWARD,
    PFC_WD_ACTION_DROP,
    PFC_WD_ACTION_ALERT,
};

// Detection and restoration timer limits, in milliseconds.
struct PfcWdTimerRange
{
    uint32_t detectionMin;
    uint32_t detectionMax;
    uint32_t restorationMin;
    uint32_t restorationMax;
};

class PfcWdBaseOrch: public Orch
{
public:
    PfcWdBaseOrch(DBConnector *db, vector<string> &tableNames, bool globalMode = false);
    virtual ~PfcWdBaseOrch(void);

    virtual void doTask(Consumer& consumer);
    virtual bool startWdOnPort(const Port& port,
            uint32_t detectionTime, uint32_t restorationTime, PfcWdAction action, string pfcStatHistory) = 0;
    virtual bool stopWdOnPort(const Port& port) = 0;

    shared_ptr<Table> getCountersTable(void)
    {
        return m_countersTable;
    }

    shared_ptr<DBConnector> getCountersDb(void)
    {
        return m_countersDb;
    }

    shared_ptr<Table> getStateTable(void)
    {
        return m_stateTable;
    }

    shared_ptr<DBConnector> getStateDb(void)
    {
        return m_stateDb;
    }

    static PfcWdAction deserializeAction(const string& key);
    static string serializeAction(const PfcWdAction &action);

    virtual task_process_status createEntry(const string& key, const vector<FieldValueTuple>& data);
    virtual task_process_status deleteEntry(const string& name);
    PfcWdAction getPfcDlrPacketAction() { return m_pfcDlrPacketAction; }
    void setPfcDlrPacketAction(PfcWdAction action) { m_pfcDlrPacketAction = action; }

    // Read this queue's watchdog counters from COUNTERS_DB. A missing field or
    // entry reads as zero and operational.
    static PfcWdQueueStats getQueueStats(const shared_ptr<Table>& countersTable,
                                         const string& queueIdStr);

    // Persist this queue's watchdog counters to COUNTERS_DB.
    static void updateQueueStats(const shared_ptr<Table>& countersTable,
                                 const string& queueIdStr,
                                 const PfcWdQueueStats& stats);

    // Read a queue's TX counters from SAI; RX is left at 0, the ingress side
    // being the caller's to fill. False when the read fails, in which case the
    // sample cannot be used.
    static bool readQueueSaiStats(sai_object_id_t queueId, PfcWdHwStats& counters);

    // Record the start of a storm. A storm already in progress
    // (detectCount > restoreCount) is treated as the same storm.
    static void beginStormCounters(const shared_ptr<Table>& countersTable,
                                   const string& queueIdStr,
                                   PfcWdHwStats hwStats,
                                   PfcWdHwStats& baseline);

    // Fold the traffic seen since `baseline` into this queue's counters.
    // periodic=false ends the storm; baselineValid=false skips the deltas.
    static void accumulateStormCounters(const shared_ptr<Table>& countersTable,
                                        const string& queueIdStr,
                                        PfcWdHwStats hwStats,
                                        PfcWdHwStats& baseline,
                                        bool periodic,
                                        bool baselineValid = true);

protected:
    virtual bool startWdActionOnQueue(const string &event, sai_object_id_t queueId, const string &info="") = 0;

    // Supported timer limits. False defers the entry for retry.
    virtual bool getTimerRange(PfcWdTimerRange& range) const;

    // A port with no lossless TCs is not PFC-ready yet: defer the entry and
    // retry once the port becomes ready, logging the deferral only once.
    task_process_status handleStartWdOnPortFailure(const Port& port);
    void clearPfcWdPending(const Port& port) { m_pfcwdPendingPorts.erase(port.m_alias); }

    // Ports that are admin-up but not yet PFC-ready, for which a deferral has
    // already been logged.
    std::set<std::string> m_pfcwdPendingPorts;

    // Ports the watchdog is currently running on, maintained by both the
    // software and hardware implementations.
    std::set<std::string> m_pfcwd_ports;

    // True while doTask is processing a batch that still holds a DEL for this key
    bool isDeletePending(const string& key) const { return m_pendingDeletes.count(key) != 0; }

    void updateStateTable(const string &field, const string &value)
    {
        m_stateTable->hset(PFC_WD_STATE_KEY, field, value);
    }

    // Write several fields in one round trip rather than one per field.
    void updateStateTable(const vector<FieldValueTuple> &fvs)
    {
        m_stateTable->set(PFC_WD_STATE_KEY, fvs);
    }

    void updateDlrPacketActionInStateTable()
    {
        string dlrAction = PfcWdBaseOrch::serializeAction(this->getPfcDlrPacketAction());
        this->updateStateTable(PFC_WD_DLR_PACKET_ACTION, dlrAction);
    }

    // ========================================================================
    // Helper functions used in both SW and HW watchdog implementations
    // ========================================================================

    // Get lossless TCs for a port based on PFC mask
    bool getLosslessTcsForPort(const Port& port, set<uint8_t>& losslessTc, bool logEmpty = true);

    // STATE_DB stores epoch microseconds. A zero event time keeps the
    // existing write-time behavior for software and per-port recovery.
    static uint64_t nowMicroseconds();

    // Report PFC storm event
    void report_pfc_storm(sai_object_id_t queueId, sai_object_id_t portId,
                         uint8_t queueIndex, const string& portAlias,
                         const string& info = "", uint64_t eventTimeUs = 0);

    // Report PFC storm restored event
    void report_pfc_restored(sai_object_id_t queueId, sai_object_id_t portId,
                            uint8_t queueIndex, const string& portAlias, uint64_t eventTimeUs = 0);

    // Update current state for both normal and interrupted recoveries.
    void recordStormEnd(const string& portAlias, uint8_t queueIndex, sai_object_id_t queueId,
                        bool interrupted, uint64_t eventTimeUs);

    // Mark the queue's open storm interrupted: handling ended without a restore.
    void interruptStorm(const string& portAlias, uint8_t queueIndex);

    // Recovery mechanism recorded with each storm
    virtual const char* recoveryMechanism() const { return PFC_WD_RECOVERY_SOFTWARE; }

    // Helper to convert counter IDs to string set for FlexCounter
    template <typename T>
    static unordered_set<string> counterIdsToStr(const vector<T> ids, string (*convert)(T))
    {
        unordered_set<string> counterIdSet;
        for (const auto& i: ids)
        {
            counterIdSet.emplace(convert(i));
        }
        return counterIdSet;
    }

    bool m_globalMode;
    string m_previousRecoveryMechanism;
    string m_platform = "";
    shared_ptr<FlexCounterTaggedCachedManager<sai_object_type_t>> m_pfcwdFlexCounterManager;

private:
    // Removes both watchdogs' per-port and per-queue STATE_DB rows left by a previous run
    void clearPreviousRunState();

    // PFC_WD_STATE / PFC_WD_STORM_HISTORY writers; none of them throw.
    void recordStormDetected(const string& portAlias, uint8_t queueIndex, uint64_t eventTimeUs);
    void clearStormLog(const string& portAlias);
    // Cold start: mark open storms interrupted and reset PFC_WD_STATE.
    void closeStormsOnColdStart();

    shared_ptr<DBConnector> m_countersDb = nullptr;
    shared_ptr<Table> m_countersTable = nullptr;
    shared_ptr<DBConnector> m_stateDb = nullptr;
    shared_ptr<Table> m_stateTable = nullptr;
    shared_ptr<Table> m_queueStateTable = nullptr;
    shared_ptr<Table> m_stormHistoryTable = nullptr;
    PfcWdAction m_pfcDlrPacketAction = PfcWdAction::PFC_WD_ACTION_UNKNOWN;
    std::set<std::string> m_pendingDeletes;
};

#endif
