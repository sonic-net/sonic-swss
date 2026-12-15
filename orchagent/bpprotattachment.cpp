#include "bpprotorch.h"
#include "portsorch.h"
#include "fpm_protection_ids.h"
#include <algorithm>
#include <cinttypes>
#include <ctime>
#include <limits>
#include <sai_serialize.h>
#include <saimetadatautils.h>
#include <sstream>

extern sai_bridge_api_t *sai_bridge_api;
using namespace swss;
namespace
{
constexpr auto groupAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
constexpr auto modeAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE;
constexpr auto adminAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
constexpr auto stateAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE;
const char *adminName(int32_t mode)
{
    if (mode == SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY)
    {
        return "PRIMARY";
    }
    if (mode == SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION)
    {
        return "PROTECTION";
    }
    return "UNKNOWN";
}
const char *stateName(int32_t state)
{
    if (state == SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY)
    {
        return "PRIMARY";
    }
    if (state == SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION)
    {
        return "PROTECTION";
    }
    return "UNKNOWN";
}
bool parseGroup(const std::vector<FieldValueTuple> &fields, uint32_t &id)
{
    if (fields.size() != 1 || fvField(fields.front()) != "nexthop_group")
    {
        return false;
    }
    const auto &value = fvValue(fields.front());
    if (value.empty() || (value.size() > 1 && value.front() == '0'))
    {
        return false;
    }
    id = 0;
    for (char ch : value)
    {
        if (ch < '0' || ch > '9')
        {
            return false;
        }
        uint32_t digit = ch - '0';
        if (id > (std::numeric_limits<uint32_t>::max() - digit) / 10)
        {
            return false;
        }
        id = id * 10 + digit;
    }
    return id != 0;
}
bool unsupported(sai_status_t status)
{
    return status == SAI_STATUS_NOT_SUPPORTED || status == SAI_STATUS_NOT_IMPLEMENTED ||
           (status <= SAI_STATUS_ATTR_NOT_SUPPORTED_0 && status >= SAI_STATUS_ATTR_NOT_SUPPORTED_MAX) ||
           (status <= SAI_STATUS_ATTR_NOT_IMPLEMENTED_0 && status >= SAI_STATUS_ATTR_NOT_IMPLEMENTED_MAX) ||
           (status <= SAI_STATUS_UNKNOWN_ATTRIBUTE_0 && status >= SAI_STATUS_UNKNOWN_ATTRIBUTE_MAX);
}
} // namespace

void BpProtOrch::writeState(const std::string &ifname, const std::vector<FieldValueTuple> &fields,
                            const std::map<std::string, std::string> *previous)
{
    std::set<std::string> names;
    for (const auto &field : fields)
    {
        names.insert(fvField(field));
    }
    std::map<std::string, std::string> oldFields;
    if (previous)
    {
        oldFields = *previous;
    }
    else
    {
        std::vector<FieldValueTuple> stored;
        m_stateTable.get(ifname, stored);
        oldFields.insert(stored.begin(), stored.end());
    }
    // Remove fields left by an older writer, including an unavailable path.
    // Table SET merges hashes, so omission alone would preserve stale fields.
    for (const auto &field : oldFields)
    {
        if (!names.count(field.first))
        {
            m_stateTable.hdel(ifname, field.first);
        }
    }
    m_stateTable.set(ifname, fields);
}

void BpProtOrch::recordObservation(const std::string &ifname, Attachment &attachment, const std::string &observed)
{
    Port current;
    if (!m_ports->getPort(ifname, current))
    {
        return;
    }
    if (current.m_bridge_port_id != attachment.port)
    {
        return;
    }
    attachment.observed = observed;
    if (observed == "PRIMARY" || observed == "PROTECTION")
    {
        attachment.lastConfirmedPath = observed;
    }
    // User-approved software interpretation: latest successful SAI path
    // readback, including a read that reveals a programming mismatch.
    char timestamp[32];
    std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
    attachment.lastResync = timestamp;
}

// Publish operator intent and confirmed readback to STATE_DB; this does not write SAI.
void BpProtOrch::publishState(const std::string &ifname, const std::string &state, const std::string &reason,
                                const std::string &observed, const std::string &programmed)
{
    auto found = m_attachments.find(ifname);
    Attachment *attachment = found == m_attachments.end() ? nullptr : &found->second;
    std::string cached = attachment ? attachment->lastConfirmedPath : "UNKNOWN";
    const bool pendingRmac = state == "STEADY" && attachment && attachment->reference.valid() && m_groups &&
                             m_groups->hasPendingRmacUpdate(attachment->reference.nhg_id);
    const std::string health = state == "STEADY" && !pendingRmac ? "STEADY" : "INCONSISTENT";
    const std::string reportedReason = pendingRmac ? "rmac_update_pending" : reason;
    auto policy = m_entries.find(ifname);
    const char *admin = "AUTO";
    if (policy != m_entries.end())
    {
        switch (policy->second.adminMode)
        {
        case BpProtAdminMode::AUTO:
            break;
        case BpProtAdminMode::PRIMARY:
            admin = "PRIMARY";
            break;
        case BpProtAdminMode::PROTECTION:
            admin = "PROTECTION";
            break;
        }
    }
    std::vector<FieldValueTuple> fields = {
        {"protection_type", "sw_protection"}, {"admin_mode", admin},
        {"reconciliation_state", health},     {"reconciliation_reason", reportedReason},
        {"convergence_mode", "n/a"},
        {"t_reconcile_armed_at", ""},         {"last_arbitration_outcome", "n/a"},
        {"last_arbitration_source", "n/a"},   {"last_arbitration_ts", ""},
        {"last_cache_update_ts", ""},         {"last_resync_ts", attachment ? attachment->lastResync : ""}};
    if (cached == "PRIMARY" || cached == "PROTECTION")
    {
        fields.emplace_back("protection_state", cached);
    }
    // BpProtOrch owns this row. Cache the last publication so a retry that
    // only refreshes readback time does not fetch the hash on every pass.
    std::map<std::string, std::string> previous;
    if (attachment && attachment->statePublished)
    {
        previous = attachment->publishedFields;
    }
    else if (!attachment)
    {
        std::vector<FieldValueTuple> previousFields;
        m_stateTable.get(ifname, previousFields);
        previous.insert(previousFields.begin(), previousFields.end());
    }
    const bool reasonChanged = attachment && attachment->lastReason != reportedReason;
    const std::string dependencies = m_bindingTable ? pendingDependencies(ifname) : "";
    std::ostringstream diagnosticStream;
    diagnosticStream << reportedReason << '|' << observed << '|' << programmed << '|' << dependencies;
    if (attachment)
    {
        diagnosticStream << '|' << attachment->wtrDeadline << '|' << attachment->selected;
    }
    const std::string diagnostic = diagnosticStream.str();
    const bool diagnosticChanged = attachment && attachment->lastDiagnostic != diagnostic;
    bool changed = (attachment && !attachment->statePublished) || previous.size() != fields.size();
    bool noticeChanged = changed;
    for (const auto &field : fields)
    {
        const auto old = previous.find(fvField(field));
        if (old == previous.end() || old->second != fvValue(field))
        {
            changed = true;
            if (fvField(field) != "last_resync_ts")
            {
                noticeChanged = true;
            }
        }
    }
    if (attachment)
    {
        attachment->lastReason = reportedReason;
        attachment->lastDiagnostic = diagnostic;
    }
    if (changed)
    {
        writeState(ifname, fields, !attachment || attachment->statePublished ? &previous : nullptr);
        if (attachment)
        {
            attachment->publishedFields.clear();
            attachment->publishedFields.insert(fields.begin(), fields.end());
            attachment->statePublished = true;
        }
    }
    if (noticeChanged || reasonChanged || diagnosticChanged)
    {
        SWSS_LOG_NOTICE(
            "event=%s ifname=%s reconciliation_state=%s protection_state=%s read_back=%s programmed_admin=%s "
            "dependencies=%s desired_admin=%s wtr_state=%s wtr_deadline_monotonic_ms=%llu retry_attempts=%u "
            "retry_at_monotonic_ms=%llu retry_backoff_capped=%s",
            reportedReason.c_str(), ifname.c_str(), health.c_str(), cached.c_str(), observed.c_str(),
            programmed.c_str(), dependencies.c_str(),
            attachment && attachment->inputsKnown ? adminName(attachment->selected) : "UNKNOWN",
            attachment && attachment->wtrRunning ? "WAIT_TO_RESTORE" : "IDLE",
            static_cast<unsigned long long>(attachment ? attachment->wtrDeadline : 0),
            attachment ? attachment->retryAttempts : 0,
            static_cast<unsigned long long>(attachment ? attachment->retryAt : 0),
            attachment && attachment->retryAttempts >= 7 ? "true" : "false");
    }
}

bool BpProtOrch::handleUnsupportedStatus(const std::string &ifname, Attachment &attachment, sai_status_t status,
                                const char *operation, const sai_attribute_t *attrs, unsigned count, bool cleanup,
                                bool partial)
{
    if (!unsupported(status))
    {
        return false;
    }
    attachment.blocked = true;
    attachment.partialFailure = attachment.partialFailure || partial;
    if (cleanup)
    {
        attachment.cleanupBlocked = true;
    }
    attachment.wtrRunning = false;
    attachment.wtrDeadline = 0;
    attachment.retryAt = 0;
    attachment.resetBackoffOnEvent = false;
    attachment.observed = attachment.programmed = "UNKNOWN";
    attachment.terminalOperation = operation;
    attachment.terminalStatus = status;
    std::ostringstream requested;
    for (unsigned i = 0; i < count; ++i)
    {
        if (i)
        {
            requested << ',';
        }
        const auto *metadata = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_BRIDGE_PORT, attrs[i].id);
        if (metadata)
        {
            requested << sai_serialize_attr_id(*metadata);
        }
        else
        {
            requested << attrs[i].id;
        }
    }
    attachment.terminalAttributes = requested.str();
    const char *statusClass = "UNKNOWN_ATTRIBUTE";
    if (status == SAI_STATUS_NOT_SUPPORTED)
    {
        statusClass = "NOT_SUPPORTED";
    }
    else if (status == SAI_STATUS_NOT_IMPLEMENTED)
    {
        statusClass = "NOT_IMPLEMENTED";
    }
    else if (status <= SAI_STATUS_ATTR_NOT_SUPPORTED_0 && status >= SAI_STATUS_ATTR_NOT_SUPPORTED_MAX)
    {
        statusClass = "ATTR_NOT_SUPPORTED";
    }
    else if (status <= SAI_STATUS_ATTR_NOT_IMPLEMENTED_0 && status >= SAI_STATUS_ATTR_NOT_IMPLEMENTED_MAX)
    {
        statusClass = "ATTR_NOT_IMPLEMENTED";
    }
    const std::string statusName = sai_serialize_status(status);
    publishState(ifname, "INCONSISTENT", "sai_unsupported");
    SWSS_LOG_ERROR("event=sai_terminal_failure ifname=%s operation=%s stage=%s attributes=%s status=%d "
                   "status_name=%s status_class=%s "
                   "reapply_required=true",
                   ifname.c_str(), operation, cleanup ? "cleanup" : "programming",
                   attachment.terminalAttributes.c_str(), status, statusName.c_str(), statusClass);
    return true;
}

void BpProtOrch::scheduleCleanupRetry(Attachment &attachment)
{
    // Cleanup has its own clock: lifecycle reconciliation resets the path FSM.
    if (attachment.cleanupRetryAttempts < std::numeric_limits<unsigned>::max())
    {
        ++attachment.cleanupRetryAttempts;
    }
    const auto delay = std::min<uint64_t>(100ULL << std::min(attachment.cleanupRetryAttempts - 1, 6u), 5000);
    const auto now = m_now();
    attachment.cleanupRetryAt =
        delay > std::numeric_limits<uint64_t>::max() - now ? std::numeric_limits<uint64_t>::max() : now + delay;
}

bool BpProtOrch::handleCleanupStatus(const std::string &ifname, Attachment &attachment, sai_status_t status, const char *operation,
                        const sai_attribute_t *attrs, unsigned count)
{
    if (status == SAI_STATUS_SUCCESS)
    {
        return true;
    }
    if (handleUnsupportedStatus(ifname, attachment, status, operation, attrs, count, true))
    {
        return false;
    }
    scheduleCleanupRetry(attachment);
    publishState(ifname, "INCONSISTENT", "sai_retry");
    SWSS_LOG_ERROR("event=sai_failure ifname=%s operation=%s status=%d attempt=%u", ifname.c_str(), operation, status,
                   attachment.cleanupRetryAttempts);
    return false;
}

// Clear bridge-port protection before releasing NHG references; false keeps cleanup pending.
bool BpProtOrch::detachProtectionGroup(const std::string &ifname, Attachment &attachment)
{
    if (attachment.reference.valid() || attachment.replacement.valid())
    {
        attachment.cleanupPending = true;
        if (attachment.cleanupBlocked || m_now() < attachment.cleanupRetryAt)
        {
            return false;
        }
        // A changed PortsOrch OID is not proof that the old object was removed.
        // Always clear the stored object; never write a recreated port by alias.
        Port current;
        bool located = m_ports->getPort(attachment.port, current);
        if (!located)
        {
            located = m_ports->getPort(ifname, current);
        }
        if (located && current.m_bridge_port_id == attachment.port && current.m_alias != ifname)
        {
            // Never clear another interface's OID if the alias map is corrupt.
            publishState(ifname, "INCONSISTENT", "bridge_port_incarnation_conflict");
            return false;
        }
        sai_attribute_t clear{};
        clear.id = groupAttr;
        clear.value.oid = SAI_NULL_OBJECT_ID;
        auto status = sai_bridge_api->set_bridge_port_attribute(attachment.port, &clear);
        if (status != SAI_STATUS_ITEM_NOT_FOUND && !handleCleanupStatus(ifname, attachment, status, "set", &clear, 1))
        {
            return false;
        }
        sai_attribute_t observed[2]{};
        observed[0].id = groupAttr;
        observed[1].id = stateAttr;
        status = sai_bridge_api->get_bridge_port_attribute(attachment.port, 2, observed);
        const bool readbackUnsupported = unsupported(status);
        if (status != SAI_STATUS_ITEM_NOT_FOUND && !readbackUnsupported &&
            !handleCleanupStatus(ifname, attachment, status, "get", observed, 2))
        {
            return false;
        }
        if (readbackUnsupported)
        {
            // The successful NULL SET is authoritative when this adapter
            // cannot GET the cleared attributes. Keep the failure visible,
            // but do not pin an already detached Group indefinitely.
            SWSS_LOG_WARN("event=protection_clear_readback_unsupported ifname=%s port_oid=0x%" PRIx64
                          " status=%d action=release_after_successful_clear",
                          ifname.c_str(), attachment.port, status);
        }
        if (status == SAI_STATUS_SUCCESS)
        {
            recordObservation(ifname, attachment, stateName(observed[1].value.s32));
        }
        if (status == SAI_STATUS_SUCCESS &&
            (observed[0].value.oid != SAI_NULL_OBJECT_ID ||
             observed[1].value.s32 != SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE))
        {
            scheduleCleanupRetry(attachment);
            publishState(ifname, "INCONSISTENT", "clear_mismatch");
            return false;
        }
        attachment.observed = attachment.programmed = attachment.lastConfirmedPath = "UNKNOWN";
        m_groups->unrefNhg(attachment.reference);
        m_groups->unrefNhg(attachment.replacement);
        attachment.reference = {};
        attachment.replacement = {};
    }
    attachment.partialFailure = false;
    attachment.cleanupPending = false;
    attachment.cleanupBlocked = false;
    attachment.cleanupRetryAttempts = 0;
    attachment.cleanupRetryAt = 0;
    if (!attachment.removing)
    {
        attachment.port = SAI_NULL_OBJECT_ID;
    }
    return true;
}

// Consume FRR binding rows, preserving the current attachment until a replacement is ready.
void BpProtOrch::consumeBinding(Consumer &consumer)
{
    for (auto it = consumer.m_toSync.begin(); it != consumer.m_toSync.end();)
    {
        const auto &ifname = kfvKey(it->second);
        const auto &op = kfvOp(it->second);
        const auto previous = m_bindings.find(ifname);
        const bool hadBinding = previous != m_bindings.end();
        const uint32_t previousId = hadBinding ? previous->second : 0;
        bool accepted = false;
        if (op == DEL_COMMAND)
        {
            m_bindings.erase(ifname);
            accepted = true;
        }
        else if (op == SET_COMMAND)
        {
            // Use the current row, not the potentially coalesced notification.
            std::vector<FieldValueTuple> fields;
            uint32_t id;
            if (!m_bindingTable->get(ifname, fields))
            {
                m_bindings.erase(ifname);
                accepted = true;
            }
            else if (parseGroup(fields, id) && !isFpmProtectionGroupId(id))
            {
                // The shared table also carries the legacy L2 ES backup.
                m_bindings.erase(ifname);
                accepted = true;
            }
            else if (validPortChannelName(ifname) && parseGroup(fields, id))
            {
                m_bindings[ifname] = id;
                accepted = true;
            }
        }
        if (accepted)
        {
            const auto current = m_bindings.find(ifname);
            const bool hasBinding = current != m_bindings.end();
            // A new Binding transition owns a new bounded dependency wait.
            // Duplicate notifications and periodic retries cannot renew it.
            if (hadBinding != hasBinding || (hasBinding && previousId != current->second))
            {
                m_fdbPendingSince.erase(ifname);
            }
            auto attachment = m_attachments.find(ifname);
            if (attachment != m_attachments.end())
            {
                attachment->second.dirty = attachment->second.dirty || m_bindings.find(ifname) == m_bindings.end() ||
                                           attachment->second.reference.nhg_id != m_bindings.at(ifname);
                attachment->second.resetBackoffOnEvent = true;
            }
            syncPort(ifname);
            updateFdbProtectionIntent(ifname);
        }
        else
        {
            SWSS_LOG_ERROR("event=binding_reject ifname=%s", ifname.c_str());
        }
        it = consumer.m_toSync.erase(it);
    }
}

void BpProtOrch::doTask()
{
    Orch::doTask();
    if (!m_bindingTable)
    {
        return;
    }
    // Lifecycle callbacks can leave an attachment waiting for an ordinary
    // task pass. Steady attachments have no work and must not be re-read.
    std::vector<std::string> work;
    for (const auto &entry : m_attachments)
    {
        const auto &attachment = entry.second;
        if (attachment.active && !attachment.dirty && !attachment.pathPending && !attachment.cleanupPending &&
            !attachment.removing)
        {
            // RMAC SETs belong to L2NhgOrch and do not change group readiness.
            // Re-publish health only when that pending state changes.
            const bool rmacPending =
                attachment.reference.valid() && m_groups->hasPendingRmacUpdate(attachment.reference.nhg_id);
            if (rmacPending == (attachment.lastReason == "rmac_update_pending"))
            {
                continue;
            }
        }
        work.push_back(entry.first);
    }
    for (const auto &name : work)
    {
        syncPort(name);
    }
}

// Return the confirmed old Group OID only for an unready replacement SET.
// No SAI call or ownership change occurs; deletion and partial writes cannot
// use this path because they need explicit detach/readback first.
bool BpProtOrch::groupToKeepDuringReplacement(const std::string &ifname, const Attachment &attachment, sai_object_id_t &group) const
{
    const auto binding = m_bindings.find(ifname);
    // Only a replacement SET may keep a confirmed working attachment. A DEL,
    // group withdrawal, partial programming or teardown must still drain it.
    const bool confirmedOldPath = attachment.active && attachment.reference.valid() && !attachment.blocked &&
                                  !attachment.removing && !attachment.cleanupPending;
    const bool noPartialReplacement = !attachment.replacement.valid() && !attachment.next.valid();
    if (binding == m_bindings.end() || !confirmedOldPath || !noPartialReplacement)
    {
        return false;
    }
    const bool sameGroup = binding->second == attachment.reference.nhg_id;
    if (sameGroup)
    {
        return false;
    }
    sai_object_id_t desired = SAI_NULL_OBJECT_ID;
    if (m_groups->getNhgOid(binding->second, desired))
    {
        return false;
    }
    return m_groups->getNhgOid(attachment.reference.nhg_id, group) && group == attachment.reference.oid;
}

// Reconcile one bridge-port incarnation against CONFIG policy and FRR Binding.
// An unready replacement may keep the confirmed old path. Other dependency
// loss clears and reads back SAI before dropping any possibly written NHG hold.
// Failed SAI work remains owned and is resumed by the bounded retry timer.
void BpProtOrch::syncAttachment(const std::string &ifname, const sai_port_oper_status_t *operStatus)
{
    auto policy = m_entries.find(ifname);
    auto found = m_attachments.find(ifname);
    if (found == m_attachments.end())
    {
        return; // Binding can precede CONFIG.
    }
    auto &attachment = found->second;
    if (attachment.removing)
    {
        // The bridge port owns the protection attribute. Keep every possible
        // Group pin and FSM state until PortsOrch confirms removal of this
        // exact port OID. A failed removal must resume the prior path policy.
        publishState(ifname, "INCONSISTENT", "bridge_port_removing");
        return;
    }
    const auto binding = m_bindings.find(ifname);
    Port port;
    sai_object_id_t group = SAI_NULL_OBJECT_ID;
    const bool portKnown = m_ports->getPort(ifname, port) && port.m_type == Port::LAG;
    if (portKnown && operStatus)
    {
        // PortsOrch publishes the new aggregate status before updating its cache.
        port.m_oper_status = *operStatus;
    }
    const bool portReady = !attachment.removing && portKnown && port.m_bridge_port_id;
    const bool groupReady = binding != m_bindings.end() && m_groups->getNhgOid(binding->second, group);
    // Policy timing starts with known aggregate state, even before objects/SAI resolve.
    if (policy != m_entries.end() && portKnown && !attachment.removing && !attachment.blocked)
    {
        selectPath(attachment, policy->second, port.m_oper_status == SAI_PORT_OPER_STATUS_UP);
    }
    const bool portChanged = portReady && attachment.port && attachment.port != port.m_bridge_port_id;
    sai_object_id_t retainedGroup = SAI_NULL_OBJECT_ID;
    if (policy != m_entries.end() && portReady && !portChanged && !groupReady &&
        groupToKeepDuringReplacement(ifname, attachment, retainedGroup))
    {
        // Keep honoring current link/policy on the old usable group while the
        // requested replacement resolves. The requested association is not steady.
        applySelectedPath(ifname, attachment, retainedGroup, true);
        return;
    }
    bool heldUnready = false;
    if (attachment.blocked && attachment.active)
    {
        for (const auto &reference : {attachment.reference, attachment.replacement})
        {
            sai_object_id_t live;
            if (reference.valid() && (!m_groups->getNhgOid(reference.nhg_id, live) || live != reference.oid))
            {
                heldUnready = true;
            }
        }
    }
    const bool policyWithdrawn = policy == m_entries.end();
    const bool groupUnavailable = !groupReady || heldUnready;
    const bool bridgePortUnavailable = !portReady || portChanged;
    const bool missingDependency = policyWithdrawn || groupUnavailable || bridgePortUnavailable;
    const bool mustFinishCleanup = attachment.cleanupPending && !attachment.next.valid();
    const bool blockedPartialAttachment = attachment.blocked && attachment.partialFailure;
    if (missingDependency || mustFinishCleanup || blockedPartialAttachment)
    {
        bool blocked = attachment.blocked;
        const bool cleanup = attachment.cleanupPending;
        // WTR follows link stability through temporary Group withdrawal and
        // attachment retries. Only policy or bridge-port lifecycle resets it.
        if (policyWithdrawn || !portKnown || attachment.removing || portChanged)
        {
            resetFsm(attachment);
        }
        if (!detachProtectionGroup(ifname, attachment))
        {
            return;
        }
        if (attachment.next.valid())
        {
            m_groups->unrefNhg(attachment.next);
            attachment.next = {};
        }
        attachment.active = false;
        attachment.dirty = true;
        attachment.pathPending = false;
        attachment.retryAttempts = 0;
        attachment.retryAt = 0;
        if (policy == m_entries.end())
        {
            m_stateTable.del(ifname);
            m_attachments.erase(found);
        }
        else
        {
            const char *reason = "nhg_pending";
            if (blocked)
            {
                reason = "sai_unsupported";
            }
            else if (attachment.removing)
            {
                reason = "bridge_port_removing";
            }
            else if (binding == m_bindings.end())
            {
                reason = "binding_pending";
            }
            else if (!portReady)
            {
                reason = "bridge_port_pending";
            }
            else if (portChanged)
            {
                reason = "bridge_port_replaced";
            }
            else if (cleanup)
            {
                reason = "cleanup_pending";
            }
            publishState(ifname, "INCONSISTENT", reason);
        }
        return;
    }
    if (attachment.blocked)
    {
        // Track aggregate state, but do not retry an unavailable feature on ordinary events.
        attachment.linkUp = port.m_oper_status == SAI_PORT_OPER_STATUS_UP;
        attachment.wtrRunning = false;
        attachment.wtrDeadline = 0;
        attachment.resetBackoffOnEvent = false;
        publishState(ifname, "INCONSISTENT", "sai_unsupported");
        return;
    }
    // Oper DOWN is a path-selection input, not an attachment dependency.
    // Initial configuration and cold replay can restore the backup while
    // the local link remains down, once the bridge port and NHG exist.
    if (attachment.next.valid() && attachment.next.oid != group)
    {
        // next has never been written; replacing this reservation is safe.
        m_groups->unrefNhg(attachment.next);
        attachment.next = {};
    }
    if (attachment.replacement.valid() && attachment.replacement.oid != group)
    {
        // The previous replacement may already be in hardware. Reserve the
        // latest target before clearing, and retain every possibly written pin
        // until NULL/NOT_APPLICABLE is confirmed. Only next is unwritten.
        if (!attachment.next.valid() && !m_groups->reserveNhg(binding->second, attachment.next))
        {
            publishState(ifname, "INCONSISTENT", "nhg_reservation_pending");
            return;
        }
        if (!detachProtectionGroup(ifname, attachment))
        {
            return;
        }
        attachment.reference = attachment.next;
        attachment.next = {};
        attachment.dirty = true;
    }
    if (attachment.reference.valid() && attachment.reference.oid != group)
    {
        if (!attachment.replacement.valid() && !m_groups->reserveNhg(binding->second, attachment.replacement))
        {
            publishState(ifname, "INCONSISTENT", "nhg_reservation_pending");
            return;
        }
        attachment.dirty = true;
    }
    if (!attachment.reference.valid() && !m_groups->reserveNhg(binding->second, attachment.reference))
    {
        publishState(ifname, "INCONSISTENT", "nhg_reservation_pending");
        return;
    }
    attachment.port = port.m_bridge_port_id;
    if (!attachment.dirty && attachment.active)
    {
        applySelectedPath(ifname, attachment, group);
        return;
    }
    if (!programProtectionAttrs(ifname, attachment, group, true))
    {
        return;
    }
    const auto &target = attachment.replacement.valid() ? attachment.replacement : attachment.reference;
    if (!m_groups->commitNhgRef(target))
    {
        publishState(ifname, "INCONSISTENT", "nhg_commit_pending");
        return;
    }
    if (attachment.replacement.valid())
    {
        // Readback confirms the old group is no longer associated and the new
        // path is committed. Release the old pin only after that confirmation.
        m_groups->unrefNhg(attachment.reference);
        attachment.reference = attachment.replacement;
        attachment.replacement = {};
    }
    attachment.active = true;
    attachment.dirty = false;
    attachment.pathPending = false;
    attachment.retryAttempts = 0;
    attachment.retryAt = 0;
    publishState(ifname, "STEADY", "path_confirmed", attachment.observed, attachment.programmed);
}
