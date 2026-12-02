#include "bpprotorch.h"
#include "fdborch.h"
#include "portsorch.h"

extern FdbOrch *gFdbOrch;

bool BpProtOrch::hasProtectionIntent(const std::string &ifname)
{
    if (m_entries.count(ifname)) return true;
    // PortsOrch can publish DOWN before the policy/binding Consumer runs.
    // The policy row is the single enable. An orphan Binding cannot enable
    // protection, but an unconsumed CONFIG row covers this ordering race.
    std::vector<swss::FieldValueTuple> fields;
    return m_configTable.get(ifname, fields);
}

BpProtectionStatus BpProtOrch::pendingProtectionStatus(const std::string &ifname)
{
    const auto now = m_now();
    const auto pending = m_fdbPendingSince.emplace(ifname, now).first;
    const auto policy = getEntry(ifname);
    const uint64_t hold = policy ? policy->bindingHoldTimeMs : DEFAULT_BP_PROTECTION_BINDING_HOLD_MS;
    // Policy edits use elapsed time from the original unresolved transition;
    // an equal update must not restart the hold. Zero means no pending hold.
    if (now - pending->second >= hold) return BpProtectionStatus::NONE;
    m_fdbProtectionIntent.insert(ifname);
    return BpProtectionStatus::PENDING;
}

BpProtectionStatus BpProtOrch::isProtectedBridgePort(const std::string &ifname)
{
    if (!hasProtectionIntent(ifname))
    {
        // A previously observed row may have vanished before its DEL is
        // consumed. Only updateProtectionIntent confirms the withdrawal edge.
        return m_fdbProtectionIntent.count(ifname) ? pendingProtectionStatus(ifname) : BpProtectionStatus::NONE;
    }
    const auto binding = m_bindings.find(ifname);
    const auto attachment = m_attachments.find(ifname);
    if (!m_entries.count(ifname) || binding == m_bindings.end() || attachment == m_attachments.end())
        return pendingProtectionStatus(ifname);
    const auto &installed = attachment->second;
    swss::Port current;
    sai_object_id_t group = SAI_NULL_OBJECT_ID;
    if (!installed.active || installed.removing || !installed.reference.token ||
        !m_ports->getPort(ifname, current) || current.m_bridge_port_id != installed.port ||
        current.m_bridge_port_generation != installed.generation)
        return pendingProtectionStatus(ifname);
    const bool retained = getRetainedGroup(ifname, installed, group);
    if (!retained && (binding->second != installed.reference.nhg_id ||
        !m_groups->getNhgOid(binding->second, group) || group != installed.reference.oid))
        return pendingProtectionStatus(ifname);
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
}

void BpProtOrch::updateProtectionIntent(const std::string &ifname)
{
    if (hasProtectionIntent(ifname))
    {
        if (isProtectedBridgePort(ifname) != BpProtectionStatus::NONE) return;
    }
    else m_fdbPendingSince.erase(ifname);
    // Erase before calling out: duplicates/reentry cannot repeat this edge.
    if (!m_fdbProtectionIntent.erase(ifname)) return;
    BP_PROT_LOG(SWSS_NOTICE, "event=protection_withdrawn ifname=%s fdb_predicate=NONE reason=disabled_or_binding_hold_expired", ifname.c_str());
    if (m_ports && gFdbOrch) gFdbOrch->flushProtectedPortOnWithdraw(ifname);
}
