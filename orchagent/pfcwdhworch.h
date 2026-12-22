#ifndef PFC_WATCHDOG_HW_H
#define PFC_WATCHDOG_HW_H

#include "pfcwdorch.h"
#include "observer.h"
#include "timer.h"
#include "dbconnector.h"
#include <memory>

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

class PfcWdHwOrch: public PfcWdBaseOrch, public Observer
{
public:
    PfcWdHwOrch(DBConnector *db, vector<string> &tableNames,
                const vector<sai_port_stat_t> &portStatIds);
    static std::unique_ptr<PfcWdHwOrch> createGlobal(DBConnector *db, vector<string> &tableNames,
                                                     const vector<sai_port_stat_t> &portStatIds);
    virtual ~PfcWdHwOrch(void);
    static bool supportsGlobalRecovery();
    void detachObservers() override;
    void update(SubjectType type, void *context) override;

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
    void onQueuePfcDeadlock(uint32_t count, sai_queue_deadlock_notification_data_t *data);

private:
    struct DeadlockSubscription;
    PfcWdHwOrch(DBConnector *db, vector<string> &tableNames, const vector<sai_port_stat_t> &portStatIds,
                std::unique_ptr<DeadlockSubscription> subscription);

    bool m_globalRemovalPending = false;
    DBConnector *m_configDb = nullptr;
    struct GlobalConfig
    {
        bool enabled = false;
        uint32_t detection = 0;
        uint32_t restoration = 0;
        PfcWdAction action = PfcWdAction::PFC_WD_ACTION_DROP;
    };
    GlobalConfig m_globalConfig;
    set<string> m_globalPorts;
    task_process_status applyGlobal(const vector<FieldValueTuple>& data);
    task_process_status addGlobalPort(const string& name);
    task_process_status removeGlobalPort(const string& name);
    bool programGlobal(const GlobalConfig& config);
    bool reconcileGlobalPorts();
    bool disableGlobalPorts();
    bool disableGlobalPort(const string& name);
    void cleanupSoftwareState();

    Subject *m_pfcRxSubject = nullptr;
    // Replay RX changes and SAI notifications with the time and TX sample from
    // each transition, even when recovery precedes a successful map read.
    enum class PfcEventType : uint8_t { Detection, RxChange, Recovery };
    struct PendingPfcEvent
    {
        PfcEventType type;
        uint8_t oldMask;
        uint8_t newMask;
        uint64_t timeUs;
        PfcWdHwStats counters{};
        bool sampled = false;
    };
    std::map<sai_object_id_t, std::vector<PendingPfcEvent>> m_pendingPfcChanges;
    bool hasGlobalStorm() const;
    uint8_t pendingRxMask(sai_object_id_t queueId) const;
    void deferPfcEvent(sai_object_id_t queueId, PendingPfcEvent event);
    void detectStorm(sai_object_id_t queueId);
    void startStorm(sai_object_id_t queueId, uint64_t timeUs, const PendingPfcEvent *pending = nullptr);
    void finishStorm(sai_object_id_t queueId, bool interrupted, uint64_t timeUs,
                     const PendingPfcEvent *pending = nullptr);
    void retryPfcChecks();
    void resolvePfcEvents(sai_object_id_t queueId, uint8_t priorities);
    void closePendingStorm(sai_object_id_t queueId, bool interrupted, uint64_t timeUs);

    // The counter types and the COUNTERS_DB access are shared with the software
    // watchdog.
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
    void initQueueCounters(const string& queueIdStr, sai_object_id_t queueId,
                           const PendingPfcEvent *pending = nullptr);

    // Commit the counters periodically and on recovery
    void updateQueueCounters(const string& queueIdStr, sai_object_id_t queueId, bool periodic,
                             const PendingPfcEvent *pending = nullptr);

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

    // PFC deadlock notifications, forwarded from the SAI callback thread
    shared_ptr<DBConnector> m_notificationsDb;
    swss::NotificationConsumer *m_deadlockNotificationConsumer = nullptr;

    // Write failure status to STATE_DB
    void writeFailureStatus(const Port& port);

    // Check if port has any queue in stormed state
    bool isPortInStormedState(const Port& port);

    // Read back and verify timer value from hardware
    bool readBackTimerValue(const Port& port, sai_port_attr_t attrId,
                           const set<uint8_t>& losslessTc, uint32_t expected,
                           uint32_t& actual, const string& timerName);

    // Initialization functions
    void initializeTimerRanges();
    void setupNotifications(std::unique_ptr<DeadlockSubscription> subscription);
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
};

#endif
