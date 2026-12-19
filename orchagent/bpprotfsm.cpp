#include "bpprotorch.h"
#include "portsorch.h"
#include "timer.h"
#include <algorithm>
#include <chrono>
#include <limits>

extern sai_bridge_api_t *sai_bridge_api;
namespace
{
constexpr auto groupAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
constexpr auto modeAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE;
constexpr auto adminAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
constexpr auto stateAttr = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE;
// Select registers the Executor wrapper, whose default priority is zero;
// setting only the underlying SelectableTimer priority would not order events.
class ProtectionTimer final : public swss::ExecutableTimer
{
  public:
    using swss::ExecutableTimer::ExecutableTimer;
    int getPri() const override
    {
        return -1;
    }
};
uint64_t deadline(uint64_t now, uint64_t delay)
{
    if (delay > std::numeric_limits<uint64_t>::max() - now)
    {
        return std::numeric_limits<uint64_t>::max();
    }
    return now + delay;
}
const char *pathName(int32_t mode)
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

} // namespace

void BpProtOrch::initializeFsmTimer()
{
    // Keep the timer owned if construction of its executor fails. Once added,
    // the normal Orch executor lifecycle owns and destroys the selectable.
    auto timer = std::make_unique<swss::SelectableTimer>(timespec{0, 1000000}, -1);
    auto executor = new ProtectionTimer(timer.get(), this, "BP_PROTECTION_FSM");
    m_fsmTimer = timer.release();
    addExecutor(executor);
}

void BpProtOrch::scheduleFsmTimer()
{
    if (!m_fsmTimer || !m_observersAttached)
    {
        return;
    }
    const auto now = m_now();
    uint64_t next = std::numeric_limits<uint64_t>::max();
    for (const auto &entry : m_attachments)
    {
        const auto &attachment = entry.second;
        if (attachment.removing)
        {
            continue;
        }
        if (attachment.wtrRunning)
        {
            next = std::min(next, attachment.wtrDeadline);
        }
        if (attachment.pathPending && !attachment.blocked)
        {
            next = std::min(next, attachment.retryAt);
        }
        if (attachment.cleanupPending && !attachment.cleanupBlocked)
        {
            next = std::min(next, attachment.cleanupRetryAt);
        }
    }
    for (const auto &entry : m_fdbPendingSince)
    {
        if (!m_fdbProtectionIntent.count(entry.first))
        {
            continue;
        }
        const auto policy = getEntry(entry.first);
        const uint64_t hold = policy ? policy->bindingHoldTimeMs : DEFAULT_BP_PROTECTION_BINDING_HOLD_MS;
        next = std::min(next, deadline(entry.second, hold));
    }

    m_fsmTimer->stop();
    if (next == std::numeric_limits<uint64_t>::max())
    {
        return;
    }
    const uint64_t delayMs = std::min<uint64_t>(next > now ? next - now : 1, std::numeric_limits<uint32_t>::max());
    const timespec interval{static_cast<time_t>(delayMs / 1000), static_cast<long>((delayMs % 1000) * 1000000)};
    m_fsmTimer->setInterval(interval);
    m_fsmTimer->start();
}

uint64_t BpProtOrch::monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void BpProtOrch::doTask(swss::SelectableTimer &timer)
{
    if (&timer != m_fsmTimer || !m_observersAttached)
    {
        return;
    }
    m_fsmTimer->stop();
    // Untimed dependency waits retain the existing periodic task. This clock
    // wakes only countdown/retry work and never rescans all steady DB rows.
    std::vector<std::string> work;
    const auto now = m_now();
    for (const auto &entry : m_attachments)
    {
        const auto &attachment = entry.second;
        if ((attachment.wtrRunning && now >= attachment.wtrDeadline) ||
            (attachment.pathPending && !attachment.blocked && now >= attachment.retryAt) ||
            (attachment.cleanupPending && !attachment.cleanupBlocked && now >= attachment.cleanupRetryAt))
        {
            work.push_back(entry.first);
        }
    }
    for (const auto &name : work)
    {
        syncPort(name);
    }
    // Pending FDB retention also has a deadline when no programming retry or
    // WTR is active. Expired holds stay recorded until attachment/withdrawal,
    // so duplicate config/binding events cannot renew suppression forever.
    work.clear();
    const auto holdNow = m_now();
    for (const auto &entry : m_fdbPendingSince)
    {
        const auto policy = getEntry(entry.first);
        const uint64_t hold = policy ? policy->bindingHoldTimeMs : DEFAULT_BP_PROTECTION_BINDING_HOLD_MS;
        if (m_fdbProtectionIntent.count(entry.first) && holdNow - entry.second >= hold)
        {
            work.push_back(entry.first);
        }
    }
    for (const auto &name : work)
    {
        updateFdbProtectionIntent(name);
    }
    scheduleFsmTimer();
}

void BpProtOrch::resetFsm(Attachment &attachment)
{
    attachment.wtrRunning = false;
    attachment.wtrDeadline = 0;
    attachment.wtrEligible = false;
    attachment.wtrCompleted = false;
    attachment.inputsKnown = false;
    attachment.pathPending = false;
    attachment.operDownOverride = false;
    attachment.committedPrimary = false;
    attachment.initialAutoDown = false;
    attachment.verificationGroup = SAI_NULL_OBJECT_ID;
    attachment.pendingAttachWrite = 3;
    attachment.resetBackoffOnEvent = false;
    attachment.retryAttempts = 0;
    attachment.retryAt = 0;
    attachment.selected = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY;
    attachment.observed = attachment.programmed = "UNKNOWN";
}

// Select PRIMARY or PROTECTION from policy, port state, and WTR; update timers only.
void BpProtOrch::selectPath(Attachment &attachment, const BpProtEntry &policy, bool up)
{
    const auto now = m_now();
    const bool inputChanged = !attachment.inputsKnown || attachment.linkUp != up ||
                              attachment.policy.adminMode != policy.adminMode ||
                              attachment.policy.revertive != policy.revertive ||
                              attachment.policy.waitToRestoreTimeMs != policy.waitToRestoreTimeMs;
    const bool durationChanged =
        attachment.inputsKnown && attachment.policy.waitToRestoreTimeMs != policy.waitToRestoreTimeMs;
    const bool first = !attachment.inputsKnown;
    const bool wasUp = attachment.inputsKnown && attachment.linkUp;
    const bool adminChanged = attachment.inputsKnown && attachment.policy.adminMode != policy.adminMode;
    attachment.inputsKnown = true;
    attachment.linkUp = up;
    attachment.policy = policy;
    if (policy.adminMode != BpProtAdminMode::AUTO)
    {
        attachment.initialAutoDown = false;
    }
    auto target = attachment.selected;
    if (!up)
    {
        if (policy.adminMode == BpProtAdminMode::AUTO && !attachment.committedPrimary &&
            (first || !adminChanged))
        {
            attachment.initialAutoDown = true;
        }
        // Aggregate oper-down overrides every configured admin intent.
        attachment.operDownOverride = true;
        target = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;
    }
    else
    {
        const bool firstAutoUp = policy.adminMode == BpProtAdminMode::AUTO && !policy.revertive &&
                                 attachment.initialAutoDown && !attachment.committedPrimary;
        attachment.initialAutoDown = false;
        // AUTO has its own revertive policy. A manual PRIMARY selection on an
        // already-UP port remains immediate; a PRIMARY intent held through
        // DOWN must first complete the recovery stability window.
        if (policy.adminMode != BpProtAdminMode::PRIMARY || (adminChanged && wasUp))
        {
            attachment.operDownOverride = false;
        }
        if (policy.adminMode == BpProtAdminMode::PROTECTION)
        {
            target = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;
        }
        else if (first || firstAutoUp ||
                 (policy.adminMode == BpProtAdminMode::PRIMARY && !attachment.operDownOverride))
        {
            target = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY;
        }
    }
    // WTR measures aggregate link stability; SAI path/health is not an input.
    const bool canRestore = up && ((policy.adminMode == BpProtAdminMode::AUTO && policy.revertive) ||
                                   (policy.adminMode == BpProtAdminMode::PRIMARY && attachment.operDownOverride));
    if (!canRestore)
    {
        attachment.wtrRunning = false;
        attachment.wtrDeadline = 0;
        attachment.wtrCompleted = false;
    }
    else
    {
        if (!attachment.wtrEligible || durationChanged || (!attachment.wtrRunning && !attachment.wtrCompleted))
        {
            attachment.wtrRunning = true;
            attachment.wtrCompleted = false;
            attachment.wtrDeadline = deadline(now, uint64_t(policy.waitToRestoreTimeMs));
        }
        if (attachment.wtrRunning && now >= attachment.wtrDeadline)
        {
            target = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY;
            attachment.wtrRunning = false;
            attachment.wtrDeadline = 0;
            attachment.wtrCompleted = true;
            attachment.operDownOverride = false;
        }
    }
    attachment.wtrEligible = canRestore;
    if (target != attachment.selected)
    {
        attachment.selected = target;
        attachment.pathPending = true;
        attachment.retryAttempts = 0;
        attachment.retryAt = 0;
    }
    if (inputChanged || attachment.resetBackoffOnEvent)
    {
        attachment.retryAttempts = 0;
        attachment.retryAt = 0;
        attachment.resetBackoffOnEvent = false;
    }
}

// Read SAI first, write only mismatched attributes, and verify readback.
// Return true only when the selected path is confirmed; failures stay eligible for backoff.
bool BpProtOrch::programProtectionAttrs(const std::string &ifname, Attachment &attachment, sai_object_id_t group,
                                      bool attaching)
{
    // The first attempt to attach a new group writes the association. Every
    // later attempt reads first and writes only attributes that differ.
    const bool firstAttach = attaching && attachment.verificationGroup != group;
    if (attachment.verificationGroup != group)
    {
        attachment.verificationGroup = group;
        attachment.pendingAttachWrite = 3;
        attachment.retryAttempts = 0;
        attachment.retryAt = 0;
    }
    attachment.pathPending = true;
    if (attachment.blocked || m_now() < attachment.retryAt)
    {
        return false;
    }

    const auto port = attachment.port;
    const auto selected = attachment.selected;
    sai_attribute_t expected[3]{};
    expected[0].id = groupAttr;
    expected[0].value.oid = group;
    expected[1].id = modeAttr;
    expected[1].value.s32 = SAI_BRIDGE_PORT_PROTECTION_MODE_SOFTWARE;
    expected[2].id = adminAttr;
    expected[2].value.s32 = selected;
    sai_attribute_t attrs[4]{};
    auto adoptGroup = [&]()
    {
        if (attaching && attachment.replacement.valid() && attachment.replacement.oid == group)
        {
            m_groups->unrefNhg(attachment.reference);
            attachment.reference = attachment.replacement;
            attachment.replacement = {};
        }
    };
    auto readState = [&]()
    {
        attrs[0].id = groupAttr;
        attrs[1].id = modeAttr;
        attrs[2].id = adminAttr;
        attrs[3].id = stateAttr;
        const auto status = sai_bridge_api->get_bridge_port_attribute(port, 4, attrs);
        attachment.observed = attachment.programmed = "UNKNOWN";
        if (status == SAI_STATUS_SUCCESS)
        {
            // Readback can resolve a failed SET that actually took effect.
            if (attrs[0].value.oid == group)
            {
                adoptGroup();
            }
            const char *path = "UNKNOWN";
            if (attrs[3].value.s32 == SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY)
            {
                path = "PRIMARY";
            }
            else if (attrs[3].value.s32 == SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION)
            {
                path = "PROTECTION";
            }
            attachment.programmed = pathName(attrs[2].value.s32);
            // Observation is independent of intent and validates bridge identity.
            recordObservation(ifname, attachment, path);
        }
        return status;
    };
    bool needed[3] = {firstAttach, firstAttach, firstAttach};
    sai_status_t written = SAI_STATUS_SUCCESS;
    sai_status_t read = SAI_STATUS_SUCCESS;
    bool write = firstAttach;
    if (!firstAttach)
    {
        read = readState();
        if (handleUnsupportedStatus(ifname, attachment, read, "get", attrs, 4, false, attaching))
        {
            return false;
        }
        if (read == SAI_STATUS_SUCCESS)
        {
            needed[0] = attrs[0].value.oid != group;
            needed[1] = attrs[1].value.s32 != SAI_BRIDGE_PORT_PROTECTION_MODE_SOFTWARE;
            needed[2] = attrs[2].value.s32 != selected;
            write = needed[0] || needed[1] || needed[2];
            attachment.pendingAttachWrite = 3;
        }
        else if (attaching && attachment.pendingAttachWrite < 3)
        {
            // Some SAI implementations cannot GET an incomplete association.
            // The failed SET is known, so finish only the unwritten suffix.
            for (unsigned i = attachment.pendingAttachWrite; i < 3; ++i)
            {
                needed[i] = true;
            }
            write = true;
        }
        // Without a known failed initial SET, a failed GET alone does not
        // justify another write.
    }
    if (write)
    {
        for (unsigned i = 0; i < 3; ++i)
        {
            if (!needed[i])
            {
                continue;
            }
            written = sai_bridge_api->set_bridge_port_attribute(port, &expected[i]);
            if (handleUnsupportedStatus(ifname, attachment, written, "set", &expected[i], 1, false, attaching))
            {
                return false;
            }
            if (written != SAI_STATUS_SUCCESS)
            {
                if (attaching)
                {
                    attachment.pendingAttachWrite = i;
                }
                break;
            }
            if (i == 0)
            {
                // The group SET is the ownership transition. Later mode,
                // admin, or path readback failures affect reconciliation,
                // not which NHG the bridge port references.
                adoptGroup();
            }
            if (attaching && attachment.pendingAttachWrite == i)
            {
                attachment.pendingAttachWrite = i + 1;
            }
        }
        // Read even after a retryable rejected write so the public path stays observed.
        read = readState();
        if (handleUnsupportedStatus(ifname, attachment, read, "get", attrs, 4, false, attaching))
        {
            return false;
        }
    }
    if (attaching && written != SAI_STATUS_SUCCESS && read == SAI_STATUS_SUCCESS &&
        attachment.replacement.valid() && attachment.reference.valid() &&
        attrs[0].value.oid == attachment.reference.oid)
    {
        // The rejected group SET left the old association in place. Release
        // the unwritten candidate; the next retry will reserve it again.
        m_groups->unrefNhg(attachment.replacement);
    }
    const bool matched = read == SAI_STATUS_SUCCESS && attrs[0].value.oid == group &&
                         attrs[1].value.s32 == SAI_BRIDGE_PORT_PROTECTION_MODE_SOFTWARE &&
                         attrs[2].value.s32 == selected && attachment.observed == pathName(selected);
    if (written == SAI_STATUS_SUCCESS && matched)
    {
        // A valid path observation alone does not confirm the association or
        // selected admin mode. Latch PRIMARY only after the full readback agrees.
        if (selected == SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY && attachment.linkUp)
        {
            attachment.committedPrimary = true;
        }
        attachment.retryAttempts = 0;
        attachment.retryAt = 0;
        attachment.lastProgramFailure.clear();
        return true;
    }
    // One attempt per eligible task pass: retain work and yield, never sleep/spin.
    if (attachment.retryAttempts < std::numeric_limits<unsigned>::max())
    {
        ++attachment.retryAttempts;
    }
    attachment.retryAt =
        deadline(m_now(), std::min<uint64_t>(100ULL << std::min(attachment.retryAttempts - 1, 6u), 5000));
    const char *reason = "path_mismatch";
    if (attaching)
    {
        if (written == SAI_STATUS_SUCCESS && read == SAI_STATUS_SUCCESS)
        {
            reason = "attach_mismatch";
        }
        else
        {
            reason = "sai_retry";
        }
    }
    else if (written != SAI_STATUS_SUCCESS)
    {
        reason = "path_write_failed";
    }
    else if (read != SAI_STATUS_SUCCESS)
    {
        reason = "path_read_failed";
    }
    publishState(ifname, "INCONSISTENT", reason, attachment.observed, attachment.programmed);
    const std::string failure = std::string(reason) + '|' + std::to_string(written) + '|' + std::to_string(read);
    if (attachment.lastProgramFailure != failure)
    {
        SWSS_LOG_ERROR("event=program_retry ifname=%s write=%d read=%d attempt=%u", ifname.c_str(), written, read,
                       attachment.retryAttempts);
        attachment.lastProgramFailure = failure;
    }
    else
    {
        SWSS_LOG_DEBUG("event=program_retry ifname=%s write=%d read=%d attempt=%u", ifname.c_str(), written, read,
                       attachment.retryAttempts);
    }
    return false;
}

void BpProtOrch::applySelectedPath(const std::string &ifname, Attachment &attachment, sai_object_id_t group,
                               bool pendingReplacement)
{
    const char *state = pendingReplacement ? "INCONSISTENT" : "STEADY";
    if (!attachment.pathPending)
    {
        const char *reason = "path_confirmed";
        if (pendingReplacement)
        {
            reason = "replacement_nhg_pending";
        }
        else if (attachment.wtrRunning)
        {
            reason = "wtr_started";
        }
        publishState(ifname, state, reason, attachment.observed, attachment.programmed);
        return;
    }
    if (!programProtectionAttrs(ifname, attachment, group, false))
    {
        return;
    }
    attachment.pathPending = false;
    const char *reason = pendingReplacement ? "replacement_nhg_pending" : "path_confirmed";
    publishState(ifname, state, reason, attachment.observed, attachment.programmed);
}
