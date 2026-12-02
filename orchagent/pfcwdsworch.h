#ifndef PFC_WATCHDOG_SW_H
#define PFC_WATCHDOG_SW_H

#include "pfcwdorch.h"
#include "orch.h"
#include "port.h"
#include "producertable.h"
#include "notificationconsumer.h"
#include "timer.h"

extern "C" {
#include "sai.h"
}

template <typename DropHandler, typename ForwardHandler>
class PfcWdSwOrch: public PfcWdBaseOrch
{
public:
    PfcWdSwOrch(
            DBConnector *db,
            vector<string> &tableNames,
            const vector<sai_port_stat_t> &portStatIds,
            const vector<sai_queue_stat_t> &queueStatIds,
            const vector<sai_queue_attr_t> &queueAttrIds,
            int pollInterval);
    virtual ~PfcWdSwOrch(void);

    void doTask(Consumer& consumer) override;
    virtual bool startWdOnPort(const Port& port,
            uint32_t detectionTime, uint32_t restorationTime, PfcWdAction action, string pfcStatHistory);
    virtual bool stopWdOnPort(const Port& port);

    task_process_status createEntry(const string& key, const vector<FieldValueTuple>& data) override;
    virtual void doTask(SelectableTimer &timer);
    // Add port/queue state change event handlers

    bool bake() override;
    void doTask() override;

    // A disable waits until stormed queues restore; false means the watchdog sends it later.
    // New storms are ignored while polling is off or the disable is waiting.
    bool setPollingEnabled(bool enabled) override;

protected:
    bool startWdActionOnQueue(const string &event, sai_object_id_t queueId, const string &info="") override;

private:
    struct PfcWdQueueEntry
    {
        PfcWdQueueEntry(
                PfcWdAction action,
                sai_object_id_t port,
                uint8_t idx,
                string alias);

        PfcWdAction action = PfcWdAction::PFC_WD_ACTION_UNKNOWN;
        sai_object_id_t portId = SAI_NULL_OBJECT_ID;
        uint8_t index = 0;
        string portAlias;
        // A plugin can restore it: false for drop and forward without a
        // restoration time, which stay mitigated until the watchdog stops.
        bool restorable = true;
        shared_ptr<PfcWdActionHandler> handler = { nullptr };
    };

    bool registerInWdDb(const Port& port,
            uint32_t detectionTime, uint32_t restorationTime, PfcWdAction action, string pfcStatHistory);
    void unregisterFromWdDb(const Port& port);
    void clearPluginState(const Port& port, uint8_t tc);
    void clearPluginState(sai_object_id_t queueId, sai_object_id_t portId, uint8_t tc);
    size_t restorableStormCount() const;
    void setPollingState(const char *state);
    void applyHeldPollingDisable();
    void setSwWdState(const string& portAlias, uint8_t queueIdx, const char* status);
    bool startWdActionOnQueueImpl(const string &event,
            typename map<sai_object_id_t, PfcWdQueueEntry>::iterator entry, const string &info);
    void doTask(swss::NotificationConsumer &wdNotification);

    unordered_set<string> filterPfcCounters(const unordered_set<string> &counters, set<uint8_t>& losslessTc);
    string getFlexCounterTableKey(string s);

    void disableBigRedSwitchMode();
    void enableBigRedSwitchMode();
    void setBigRedSwitchMode(string value);

    map<sai_object_id_t, PfcWdQueueEntry> m_entryMap;
    map<sai_object_id_t, PfcWdQueueEntry> m_brsEntryMap;

    const vector<sai_port_stat_t> c_portStatIds;
    const vector<sai_queue_stat_t> c_queueStatIds;
    const vector<sai_queue_attr_t> c_queueAttrIds;

    bool m_bigRedSwitchFlag = false;
    // The PFC_WD flex counter group starts enabled.
    bool m_pollingEnabled = true;
    // Disable requested while a queue was stormed, not yet sent to syncd.
    bool m_pollingDisablePending = false;
    // Queues whose storm was ignored since polling went off, logged once each.
    set<sai_object_id_t> m_ignoredStorms;
    int m_pollInterval;

    shared_ptr<DBConnector> m_applDb = nullptr;
    // Track queues in storm
    shared_ptr<Table> m_applTable = nullptr;
    shared_ptr<DBConnector> m_stateDb = nullptr;
    shared_ptr<Table> m_pfcWdSwStateTable = nullptr;
};

#endif

