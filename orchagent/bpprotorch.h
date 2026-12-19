#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include "orch.h"
#include "l2nhgorch.h"
#include "schema.h"

class PortsOrch;

constexpr uint32_t DEFAULT_BP_PROTECTION_BINDING_HOLD_MS = 5000;

enum class BpProtAdminMode
{
    AUTO,
    PRIMARY,
    PROTECTION
};

// Internal FDB lifecycle predicate, separate from public reconciliation state.
enum class BpProtectionStatus { NONE, PENDING, PROTECTED };

// Operator policy only. Runtime binding and observed SAI state are separate
// concerns, added when the protection data path is implemented.
struct BpProtEntry
{
    std::string protectionMode = "SOFTWARE";
    BpProtAdminMode adminMode = BpProtAdminMode::AUTO;
    bool revertive = true;
    uint32_t waitToRestoreTimeMs = 0;
    uint32_t bindingHoldTimeMs = DEFAULT_BP_PROTECTION_BINDING_HOLD_MS;
};

class BpProtOrch : public Orch, public Observer
{
public:
    BpProtOrch(swss::DBConnector *configDb, swss::DBConnector *stateDb);
    BpProtOrch(swss::DBConnector *configDb, swss::DBConnector *stateDb,
        swss::DBConnector *appDb, PortsOrch *ports, L2NhgOrch *groups);
    ~BpProtOrch() override;
    void detachObservers() override;
    void update(SubjectType type, void *context) override;
    void doTask() override;
    void doTask(swss::SelectableTimer &timer) override;
    const BpProtEntry *getEntry(const std::string &ifname) const;
    // Includes pending policy and attachments still draining after withdrawal.
    bool hasPortProtectionState(const std::string &ifname) const;
    BpProtectionStatus fdbProtectionStatus(const std::string &ifname);
    void onFdbFlushDispatch(const std::string &ifname);

private:
    struct Attachment
    {
        // One bridge-port SAI incarnation. reference pins the group accepted
        // by SAI; replacement is held only while a failed group SET cannot be
        // disambiguated by readback. A successful group SET transfers the pin
        // immediately, independently of path reconciliation.
        sai_object_id_t port = SAI_NULL_OBJECT_ID;
        bool removing = false;
        L2NhgReference reference;
        L2NhgReference replacement;
        bool active = false;
        bool dirty = true; // Current attachment needs a policy/binding/port evaluation.
        bool blocked = false; // Terminal path-programming failure; validated CONFIG SET re-arms.
        bool partialFailure = false; // An initial/replacement write may be partly installed.
        // An unsupported clear stops automatic retries. Keep both possible
        // group pins until an explicit config event re-arms cleanup and SAI
        // confirms the clear, or PortsOrch confirms removal of this incarnation.
        bool cleanupBlocked = false;
        // cleanupPending holds all possibly written group pins until SAI
        // confirms that the bridge port no longer refers to them.
        bool cleanupPending = false;
        unsigned cleanupRetryAttempts = 0;
        uint64_t cleanupRetryAt = 0;
        std::string terminalOperation, terminalAttributes;
        sai_status_t terminalStatus = SAI_STATUS_SUCCESS;
        int32_t selected = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY;
        bool inputsKnown = false;
        bool linkUp = false;
        bool operDownOverride = false;
        bool committedPrimary = false; // Confirmed on this bridge-port incarnation while oper-up.
        bool initialAutoDown = false; // AUTO began down before a primary commit.
        BpProtEntry policy;
        // WTR follows aggregate link and CONFIG intent, independent of SAI
        // readback. Eligible marks the current UP period, Running owns a timer,
        // and Completed prevents restarting the window during that UP period.
        bool wtrRunning = false;
        bool wtrEligible = false;
        bool wtrCompleted = false; // One window per continuous eligible UP period.
        uint64_t wtrDeadline = 0;
        bool pathPending = false; // Selected path has not passed SAI readback yet.
        // Track the target and first attach write sequence across retries.
        // These do not certify the selected path: a successful SET can precede
        // the SAI state transition, so committedPrimary requires matching GET.
        sai_object_id_t verificationGroup = SAI_NULL_OBJECT_ID;
        unsigned pendingAttachWrite = 3; // Next unwritten attribute; 3 means none.
        bool resetBackoffOnEvent = false; // A new config/port/binding event may retry immediately.
        unsigned retryAttempts = 0;
        uint64_t retryAt = 0;
        std::string observed = "UNKNOWN";
        std::string lastConfirmedPath = "UNKNOWN";
        std::string programmed = "UNKNOWN";
        std::string lastReason;
        std::string lastDiagnostic;
        std::map<std::string, std::string> publishedFields;
        bool statePublished = false;
        std::string lastProgramFailure;
        std::string lastResync;
    };
    void initializeFsmTimer();
    void ensureObservers();
    void scheduleFsmTimer();
    static uint64_t monotonicMs();
    std::function<uint64_t()> m_now = monotonicMs;
    swss::SelectableTimer *m_fsmTimer = nullptr; // Owned by ExecutableTimer/Orch.
    void resetFsm(Attachment &attachment);
    // Choose PRIMARY/PROTECTION from policy and aggregate oper state; update
    // WTR deadlines without a SAI call. A changed choice marks pathPending.
    void selectPath(Attachment &attachment, const BpProtEntry &policy, bool up);
    // For an already attached Group, verify/program the selected path and
    // publish the observed state. An unready replacement remains INCONSISTENT
    // while the old confirmed Group continues forwarding. SAI failures retain
    // pathPending for the bounded retry timer.
    void applySelectedPath(const std::string &ifname, Attachment &attachment, sai_object_id_t group,
        bool pendingReplacement = false);
    bool groupToKeepDuringReplacement(const std::string &ifname, const Attachment &attachment, sai_object_id_t &group) const;
    // Read SAI before a corrective write, then read back the resulting path.
    // False leaves the attachment INCONSISTENT with bounded retry state;
    // true means the requested SAI attributes were confirmed by readback.
    bool programProtectionAttrs(const std::string &ifname, Attachment &attachment, sai_object_id_t group, bool attaching);
    PortsOrch *m_ports;
    L2NhgOrch *m_groups;
    bool m_observersAttached = false;
    std::set<std::string> m_reconciling;
    std::unique_ptr<swss::Table> m_bindingTable;
    std::map<std::string, uint32_t> m_bindings;
    std::map<std::string, Attachment> m_attachments;
    std::set<std::string> m_fdbProtectionIntent;
    std::map<std::string, uint64_t> m_fdbPendingSince;
    BpProtectionStatus pendingFdbProtectionStatus(const std::string &ifname);
    bool hasFdbProtectionIntent(const std::string &ifname);
    void updateFdbProtectionIntent(const std::string &ifname);
    void consumeBinding(Consumer &consumer);
    void syncPort(const std::string &ifname, const sai_port_oper_status_t *operStatus = nullptr);
    // Reconcile one CONFIG policy, APP binding and bridge-port incarnation.
    // This may reserve Group holds, GET/SET the bridge-port SAI attributes,
    // publish STATE_DB, and schedule bounded retries. A confirmed old group
    // remains attached during an unready replacement SET. Withdrawal or a
    // changed bridge OID first clears SAI and confirms it by readback, then
    // releases holds; false SAI results leave ownership and retry state intact.
    void syncAttachment(const std::string &ifname, const sai_port_oper_status_t *operStatus = nullptr);
    void onGroupChange(const L2NhgUpdate &event);
    std::string pendingDependencies(const std::string &ifname) const;
    // Clear and read back the old SAI association before releasing any group
    // hold. False retains ownership for retry or explicit reapplication.
    bool detachProtectionGroup(const std::string &ifname, Attachment &attachment);
    void scheduleCleanupRetry(Attachment &attachment);
    // Classify a cleanup SAI result. False schedules bounded retry or blocks
    // terminal failures while preserving all possibly written group holds.
    bool handleCleanupStatus(const std::string &ifname, Attachment &attachment, sai_status_t status,
        const char *operation, const sai_attribute_t *attrs, unsigned count);
    // Latch unsupported SAI statuses and publish an INCONSISTENT diagnostic;
    // return true only when status is terminal. A valid CONFIG SET re-arms.
    bool handleUnsupportedStatus(const std::string &ifname, Attachment &attachment, sai_status_t status,
        const char *operation, const sai_attribute_t *attrs, unsigned count, bool cleanup, bool partial = false);
    void publishState(const std::string &ifname, const std::string &state, const std::string &reason,
        const std::string &observed = "UNKNOWN", const std::string &programmed = "UNKNOWN");
    void writeState(const std::string &ifname, const std::vector<swss::FieldValueTuple> &fields,
                    const std::map<std::string, std::string> *previous);
    void recordObservation(const std::string &ifname, Attachment &attachment, const std::string &observed);
    swss::Table m_configTable;
    swss::Table m_stateTable;
    std::map<std::string, BpProtEntry> m_entries;
    void publishConfig(const std::string &ifname, const BpProtEntry &entry);
    static bool validPortChannelName(const std::string &ifname);
    void doTask(Consumer &consumer) override;
};
