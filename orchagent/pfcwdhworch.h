#ifndef PFC_WATCHDOG_HW_H
#define PFC_WATCHDOG_HW_H

#include "pfcwdorch.h"
#include "timer.h"
#include "dbconnector.h"

#include <chrono>

extern "C" {
#include "sai.h"
}

// Hardware watchdog STATE_DB field names
#define PFC_WD_HW_DETECTION_TIME_MIN       "DETECTION_TIME_MIN"
#define PFC_WD_HW_DETECTION_TIME_MAX       "DETECTION_TIME_MAX"
#define PFC_WD_HW_RESTORATION_TIME_MIN     "RESTORATION_TIME_MIN"
#define PFC_WD_HW_RESTORATION_TIME_MAX     "RESTORATION_TIME_MAX"

enum class PfcWdRecoveryMode
{
    Software,   // software detection and action
    HybridDlr,  // software detection, hardware-assisted recovery
    Hardware,   // hardware detection and recovery
};

// Both DLDR and DLR_INIT select hardware; DLR_INIT alone selects hybrid.
PfcWdRecoveryMode selectPfcWdRecoveryMode(bool dldrCapable, bool dlrInitCapable);

class PfcWdHwOrch: public PfcWdBaseOrch
{
public:
    PfcWdHwOrch(DBConnector *db, vector<string> &tableNames,
                const vector<sai_port_stat_t> &portStatIds);
    virtual ~PfcWdHwOrch(void);

    // Implementation-specific methods
    virtual bool startWdOnPort(const Port& port, uint32_t detectionTime,
                              uint32_t restorationTime, PfcWdAction action,
                              string pfcStatHistory) override;
    virtual bool stopWdOnPort(const Port& port) override;

    task_process_status createEntry(const string& key, const vector<FieldValueTuple>& data) override;
    task_process_status deleteEntry(const string& key) override;

protected:
    bool startWdActionOnQueue(const string &event, sai_object_id_t queueId, const string &info="") override;

    const char* recoveryMechanism() const override { return PFC_WD_RECOVERY_HARDWARE; }

public:
    // PFC deadlock notification callback
    void doTask(NotificationConsumer &consumer) override;

    // Periodic refresh of the watchdog counters for queues in storm
    void doTask(SelectableTimer &timer) override;

    // CONFIG_DB PFC_WD, followed by the parked entries that can now be applied
    void doTask(Consumer &consumer) override;

    void onQueuePfcDeadlock(uint32_t count, sai_queue_deadlock_notification_data_t *data);

private:
    // The counter types and the COUNTERS_DB access are shared with the software
    // watchdog; see pfcwdcounters.h.
    PfcWdQueueStats getQueueStats(const string &queueIdStr)
    {
        return PfcWdBaseOrch::getQueueStats(getCountersTable(), queueIdStr);
    }

    void updateQueueStats(const string &queueIdStr, const PfcWdQueueStats &stats)
    {
        PfcWdBaseOrch::updateQueueStats(getCountersTable(), queueIdStr, stats);
    }

    // Read the queue's TX counters from SAI; RX is left at 0. False when the
    // read fails, in which case the sample cannot be used as a baseline.
    bool readHwCounters(sai_object_id_t queueId, PfcWdHwStats& counters);

    // Baseline the counters when a storm is detected
    void initQueueCounters(const string& queueIdStr, sai_object_id_t queueId);

    // Commit the counters periodically and on recovery
    void updateQueueCounters(const string& queueIdStr, sai_object_id_t queueId, bool periodic);

    // Hardware-specific methods
    bool configureHwWatchdog(const Port& port, uint32_t detectionTime,
                            uint32_t restorationTime, PfcWdAction action);
    // bestEffort finishes the port level teardown even when a queue could not be
    // disabled. The configuration rollback uses it: no queue was armed there, so a
    // failed disable must not leave the port half configured.
    bool disableHwWatchdog(const Port& port, bool bestEffort = false);

    // Member variables
    const vector<sai_port_stat_t> c_portStatIds;

    // Hardware timer ranges
    uint32_t m_detectionTimeMin;
    uint32_t m_detectionTimeMax;
    uint32_t m_restorationTimeMin;
    uint32_t m_restorationTimeMax;

    // False when the hardware ranges could not be queried, in which case the
    // configured times are not range checked.
    bool m_timerRangesValid = false;

    // STATE_DB for hardware watchdog state
    shared_ptr<Table> m_pfcWdHwStateTable;

    // CONFIG_DB PFC_WD, read to tell a refused timer from one already replaced
    shared_ptr<Table> m_cfgPfcWdTable;

    // PFC deadlock notifications, forwarded from the SAI callback thread
    shared_ptr<DBConnector> m_notificationsDb;
    swss::NotificationConsumer *m_deadlockNotificationConsumer = nullptr;

    // Write failure status to STATE_DB
    void writeFailureStatus(const Port& port);

    // True, after logging it, when CONFIG_DB no longer holds the refused timer
    bool timerSuperseded(const string& key, const string& field, const string& value);

    // Check if port has any queue in stormed state
    bool isPortInStormedState(const Port& port);

    // Read back and verify timer value from hardware
    bool readBackTimerValue(const Port& port, sai_port_attr_t attrId,
                           const set<uint8_t>& losslessTc, uint32_t expected,
                           uint32_t& actual, const string& timerName);

    // Initialization functions
    void initializeTimerRanges();
    void registerCallbacks();
    void recoverWarmReboot(DBConnector *db);

    // Configuration functions
    bool configureSwitchAction(const Port& port, PfcWdAction action,
                               const function<bool(const string&)>& handleFailure);
    bool configureTimerIntervals(const Port& port, const set<uint8_t>& losslessTc,
                                 uint32_t detectionTime, uint32_t restorationTime,
                                 const function<bool(const string&)>& handleFailure);
    bool enableDldrOnLosslessQueues(const Port& port, const set<uint8_t>& losslessTc,
                                    uint32_t detectionTime, uint32_t restorationTime,
                                    const function<bool(const string&)>& handleFailure);
    void mapQueuesToPort(const Port& port, const set<uint8_t>& losslessTc);
    void initializeQueueStats(const Port& port, const set<uint8_t>& losslessTc);
    void clearQueueCounterState(sai_object_id_t queueId);
    bool disableQueueDldr(const Port& port, uint8_t tc, sai_object_id_t queueId);


    // Port and queue information
    struct PortQueueInfo
    {
        sai_object_id_t port_id;
        std::string port_alias;
        uint8_t queue_index;
    };

    // Queue ID to port/queue info mapping
    std::unordered_map<sai_object_id_t, PortQueueInfo> m_queueToPortMap;

    // Queues currently reported in storm by the hardware deadlock notification.
    std::set<sai_object_id_t> m_stormedQueues;

    // Queue ID to the hardware counters sampled when its storm began
    std::unordered_map<sai_object_id_t, PfcWdHwStats> m_queueBaselineStats;

    // A PFC_WD port entry as createEntry applies it
    struct HwWdEntry
    {
        uint32_t detectionTime = 0;
        uint32_t restorationTime = 0;
        PfcWdAction action = PfcWdAction::PFC_WD_ACTION_DROP;
        std::string pfcStatHistory = "disable";
    };
    enum class EntryCheck { Valid, Invalid, TimerOutOfRange };
    // Parse and check an entry without acting on it or logging. On failure, error
    // holds the reason, and badField/badValue a timer outside the hardware range.
    EntryCheck parseEntry(const std::string& key, const vector<FieldValueTuple>& data,
                          HwWdEntry& entry, std::string& error,
                          std::string& badField, std::string& badValue) const;
    // Whether the port's queued CONFIG_DB entry, or else its parked one, removes it
    // or applies this action
    bool changeQueuedTo(const std::string& alias, PfcWdAction action);

    // Whether an entry's action applies now, waits for the other ports to change,
    // or conflicts with a port keeping the action in force
    enum class ActionFit { Applies, Changing, Conflict };
    ActionFit actionFit(const Port& port, PfcWdAction action);
    // The running port that last made an entry conflict: a hint, checked again
    // before use, so a stale value costs a full scan, never a wrong result
    std::string m_actionBlocker;
    // The action entries were last found Changing to in this pass; reset at each
    // pass, when a port starts, and when a port leaves m_actionParked
    PfcWdAction m_changingTo = PfcWdAction::PFC_WD_ACTION_UNKNOWN;

    // Valid entries another port's action keeps from applying, by the action they
    // ask for. Kept out of m_toSync; retryParked queues their rows again once they fit.
    std::map<std::string, PfcWdAction> m_actionParked;
    // The entry each port's watchdog was started with
    std::map<std::string, vector<FieldValueTuple>> m_runningEntry;
    void retryParked(Consumer& consumer);
    void logParked(const Port& port, PfcWdAction action);
    // STATE_DB pending for a port that runs its previous watchdog while a newer entry
    // waits; false, writing nothing, when it runs none
    bool writePendingStatus(const Port& port);
    // Log a wait once and mark a running port pending once per wait (or now, if rewrite)
    void logWaitPending(const Port& port, const std::string& wait, bool rewrite = false);
    std::string stopFailedWait(const Port& port) const;
    // STATE_DB for a parked port: pending while it runs its previous watchdog, else failed
    void writeParkedStatus(const Port& port);
    void unpark(const std::string& alias);

    // The entry a port ran when it stopped for a change of action, which it runs
    // again while the change cannot complete
    std::map<std::string, vector<FieldValueTuple>> m_stoppedForChange;
    // When a DEL stopped the port: only a SET read within m_changeAfterDelete continues a change
    std::map<std::string, std::chrono::steady_clock::time_point> m_stoppedByDeleteAt;
    std::chrono::seconds m_changeAfterDelete{10};
    // When each port last ran its previous entry again because another changing
    // port could not stop; it stops for the change again only after m_rearmHoldOff
    std::map<std::string, std::chrono::steady_clock::time_point> m_rearmedAt;
    std::chrono::seconds m_rearmHoldOff{5};
    void rememberStopForChange(const std::string& alias);
    bool rearmStopped(const Port& port);
    // Running ports whose last stop failed; like a port in storm, they hold up a change
    std::set<std::string> m_stopFailed;
    bool portStormed(const std::string& alias) const;
    // Whether a running port other than this one cannot stop now
    bool otherPortCannotStop(const std::string& alias) const;

    // What each port's entry waits for: logged once per wait (WARN if warnFirst,
    // else NOTICE), and at WARN if it still waits after m_waitWarnAfter
    struct PortWait
    {
        std::string wait;
        std::chrono::steady_clock::time_point since;
        bool warned = false;
    };
    std::map<std::string, PortWait> m_waitingPorts;
    std::chrono::seconds m_waitWarnAfter{60};
    // True when the wait is new
    bool logWaitOnce(const std::string& alias, const std::string& wait, bool warnFirst = false);
};

#endif
