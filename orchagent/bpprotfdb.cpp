#include "bpprotorch.h"
#include "fdborch.h"
#include "portsorch.h"

extern FdbOrch *gFdbOrch;

bool BpProtOrch::hasFdbProtectionIntent(const std::string &ifname)
{
    if (m_entries.count(ifname))
    {
        return true;
    }
    // A CONFIG SET already drained into the consumer can precede its policy
    // task while PortsOrch publishes DOWN. Do not read Redis on this path.
    const auto *consumer = getConsumerBase(CFG_BRIDGE_PORT_PROTECTION_TABLE_NAME);
    if (!consumer)
    {
        return false;
    }
    const auto pending = consumer->m_toSync.equal_range(ifname);
    return std::any_of(pending.first, pending.second, [](const auto &entry) {
        return kfvOp(entry.second) == SET_COMMAND;
    });
}

BpProtectionStatus BpProtOrch::pendingFdbProtectionStatus(const std::string &ifname)
{
    ensureObservers();
    const auto now = m_now();
    const auto pending = m_fdbPendingSince.emplace(ifname, now).first;
    const auto policy = getEntry(ifname);
    const uint64_t hold = policy ? policy->bindingHoldTimeMs : DEFAULT_BP_PROTECTION_BINDING_HOLD_MS;
    // Policy edits use elapsed time from the original unresolved transition;
    // an equal update must not restart the hold. Zero means no pending hold.
    if (now - pending->second >= hold)
    {
        return BpProtectionStatus::NONE;
    }
    m_fdbProtectionIntent.insert(ifname);
    scheduleFsmTimer();
    return BpProtectionStatus::PENDING;
}

BpProtectionStatus BpProtOrch::fdbProtectionStatus(const std::string &ifname)
{
    if (!hasFdbProtectionIntent(ifname))
    {
        // A previously observed row may have vanished before its DEL is
        // consumed. Only updateFdbProtectionIntent confirms the withdrawal edge.
        if (m_fdbProtectionIntent.count(ifname))
        {
            return pendingFdbProtectionStatus(ifname);
        }
        return BpProtectionStatus::NONE;
    }
    const auto binding = m_bindings.find(ifname);
    const auto attachment = m_attachments.find(ifname);
    const bool hasPolicy = m_entries.count(ifname) != 0;
    const bool hasBinding = binding != m_bindings.end();
    const bool hasAttachment = attachment != m_attachments.end();
    if (!hasPolicy || !hasBinding || !hasAttachment)
    {
        return pendingFdbProtectionStatus(ifname);
    }
    const auto &installed = attachment->second;
    swss::Port current;
    sai_object_id_t group = SAI_NULL_OBJECT_ID;
    const bool confirmedAttachment = installed.active && !installed.removing && installed.reference.valid();
    if (!confirmedAttachment || !m_ports->getPort(ifname, current) || current.m_bridge_port_id != installed.port)
    {
        return pendingFdbProtectionStatus(ifname);
    }
    const bool retained = groupToKeepDuringReplacement(ifname, installed, group);
    const bool sameBinding = binding->second == installed.reference.nhg_id;
    const bool readyGroup = retained || (sameBinding && m_groups->getNhgOid(binding->second, group) &&
                                         group == installed.reference.oid);
    if (!readyGroup)
    {
        return pendingFdbProtectionStatus(ifname);
    }
    m_fdbPendingSince.erase(ifname);
    m_fdbProtectionIntent.insert(ifname);
    return BpProtectionStatus::PROTECTED;
}

void BpProtOrch::onFdbFlushDispatch(const std::string &ifname)
{
    // A normal DOWN event may observe expiry before our timer runs. Its
    // port-wide flush satisfies the deferred action; do not dispatch it again.
    // Keep the expired hold so duplicate policy events cannot renew it.
    m_fdbProtectionIntent.erase(ifname);
    scheduleFsmTimer();
}

void BpProtOrch::updateFdbProtectionIntent(const std::string &ifname)
{
    if (hasFdbProtectionIntent(ifname))
    {
        if (fdbProtectionStatus(ifname) != BpProtectionStatus::NONE)
        {
            return;
        }
    }
    else
    {
        m_fdbPendingSince.erase(ifname);
    }
    // Erase before calling out: duplicates/reentry cannot repeat this edge.
    if (!m_fdbProtectionIntent.erase(ifname))
    {
        return;
    }
    scheduleFsmTimer();
    SWSS_LOG_NOTICE("event=protection_withdrawn ifname=%s fdb_predicate=NONE reason=disabled_or_binding_hold_expired",
                    ifname.c_str());
    if (m_ports && gFdbOrch)
    {
        gFdbOrch->flushProtectedPortOnWithdraw(ifname);
    }
}
