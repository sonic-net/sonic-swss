#include "bpprotorch.h"
#include "portsorch.h"

extern sai_bridge_api_t *sai_bridge_api;

namespace
{
// A SAI read/callback may synchronously withdraw its group. Do not invalidate
// the in-flight attachment or its references; a failed commit retries later.
struct ReconcileGuard
{
    std::set<std::string> &running;
    std::string name;
    ~ReconcileGuard() { running.erase(name); }
};
bool samePort(const Port &left, const Port &right)
{
    return left.m_alias == right.m_alias && left.m_bridge_port_id == right.m_bridge_port_id;
}
} // namespace

BpProtOrch::~BpProtOrch() { detachObservers(); }

void BpProtOrch::ensureObservers()
{
    if (!m_bindingTable || m_observersAttached)
    {
        return;
    }
    m_ports->attach(this);
    m_groups->attach(this);
    m_observersAttached = true;
}

void BpProtOrch::detachObservers()
{
    // OrchDaemon calls this before destroying any subject; standalone fixtures
    // may call it explicitly. Do not deprogram hardware during process exit.
    if (!m_observersAttached)
    {
        return;
    }
    m_fsmTimer->stop();
    m_ports->detach(this);
    m_groups->detach(this);
    m_observersAttached = false;
}

void BpProtOrch::syncPort(const std::string &ifname, const sai_port_oper_status_t *operStatus)
{
    if (m_entries.count(ifname))
    {
        ensureObservers();
    }
    if (!m_reconciling.insert(ifname).second)
    {
        return;
    }
    ReconcileGuard guard{m_reconciling, ifname};
    syncAttachment(ifname, operStatus);
    updateFdbProtectionIntent(ifname);
    scheduleFsmTimer();
}

void BpProtOrch::onGroupChange(const L2NhgUpdate &event)
{
    sai_object_id_t current = SAI_NULL_OBJECT_ID;
    const bool ready = m_groups->getNhgOid(event.nhg_id, current);
    if (event.change == L2NhgChange::READY && (!ready || current != event.oid))
    {
        return;
    }
    std::vector<std::string> affected;
    for (const auto &entry : m_attachments)
    {
        auto binding = m_bindings.find(entry.first);
        bool desired = binding != m_bindings.end() && binding->second == event.nhg_id;
        bool held = false;
        for (const auto &reference : {entry.second.reference, entry.second.replacement, entry.second.next})
        {
            if (reference.valid() && reference.nhg_id == event.nhg_id && reference.oid == event.oid)
            {
                held = true;
            }
        }
        // An old physical-removal event cannot disturb a recreated ID/OID.
        if (ready && current != event.oid)
        {
            desired = false;
        }
        if (desired || held)
        {
            affected.push_back(entry.first);
        }
    }
    for (const auto &name : affected)
    {
        syncPort(name);
    }
}

// React to bridge-port and NHG lifecycle notifications, then sync affected attachments.
// Removal events may clear SAI and hold references until physical removal is confirmed.
void BpProtOrch::update(SubjectType type, void *context)
{
    if (!m_observersAttached || !context)
    {
        return;
    }
    if (type == SUBJECT_TYPE_L2_NHG_CHANGE)
    {
        onGroupChange(*static_cast<L2NhgUpdate *>(context));
        return;
    }
    if (type == SUBJECT_TYPE_BRIDGE_PORT_PRE_REMOVE)
    {
        auto &event = *static_cast<PortUpdate *>(context);
        auto found = m_attachments.find(event.port.m_alias);
        Port current;
        if (found == m_attachments.end() || event.port.m_type != Port::LAG ||
            !m_ports->getPort(event.port.m_alias, current) || !samePort(current, event.port))
        {
            return;
        }
        if (found->second.port && found->second.port != event.port.m_bridge_port_id)
        {
            // This removal cannot prove that the older bridge port is gone.
            // Keep its references for the old incarnation's cleanup path.
            syncPort(event.port.m_alias);
            return;
        }
        auto &attachment = found->second;
        event.protectionActive = true;
        attachment.removing = true;
        // Remember the removal identity even if the binding has not attached.
        if (!attachment.port)
        {
            attachment.port = event.port.m_bridge_port_id;
        }
        if (attachment.reference.valid() || attachment.replacement.valid() || attachment.active || attachment.partialFailure)
        {
            sai_attribute_t clear{};
            clear.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
            clear.value.oid = SAI_NULL_OBJECT_ID;
            const auto status = sai_bridge_api->set_bridge_port_attribute(attachment.port, &clear);
            if (status != SAI_STATUS_SUCCESS && status != SAI_STATUS_ITEM_NOT_FOUND)
            {
                SWSS_LOG_WARN("Best-effort protection clear before bridge-port removal failed for %s: %d",
                              event.port.m_alias.c_str(), status);
            }
        }
        // The attribute belongs to the bridge port, and its group references
        // retire only after the physical-removal notification.
        publishState(event.port.m_alias, "INCONSISTENT", "bridge_port_removing");
        return;
    }
    if (type == SUBJECT_TYPE_BRIDGE_PORT_REMOVE_FAILED)
    {
        const auto &event = *static_cast<PortUpdate *>(context);
        auto found = m_attachments.find(event.port.m_alias);
        Port current;
        if (found == m_attachments.end() || event.port.m_type != Port::LAG ||
            !m_ports->getPort(event.port.m_alias, current) || !samePort(current, event.port) ||
            found->second.port != event.port.m_bridge_port_id || !found->second.removing)
        {
            return;
        }
        auto &attachment = found->second;
        attachment.removing = false;
        attachment.dirty = true;
        attachment.resetBackoffOnEvent = true;
        syncPort(event.port.m_alias);
        return;
    }
    if (type == SUBJECT_TYPE_BRIDGE_PORT_CHANGE || type == SUBJECT_TYPE_PORT_CHANGE)
    {
        const auto &event = *static_cast<PortUpdate *>(context);
        if (event.port.m_type != Port::LAG)
        {
            return;
        }
        auto found = m_attachments.find(event.port.m_alias);
        if (found == m_attachments.end())
        {
            return;
        }
        auto &attachment = found->second;
        if (type == SUBJECT_TYPE_BRIDGE_PORT_CHANGE && !event.add)
        {
            if (attachment.port != event.removedBridgePortId)
            {
                return;
            }
            // PortsOrch has confirmed physical removal. No SAI write may now
            // target this OID. A recreated bridge port receives a different VID.
            m_groups->unrefNhg(attachment.reference);
            m_groups->unrefNhg(attachment.replacement);
            m_groups->unrefNhg(attachment.next);
            // Physical-removal proof releases old pins, not a platform capability failure.
            const bool blocked = attachment.blocked;
            const auto operation = attachment.terminalOperation;
            const auto attributes = attachment.terminalAttributes;
            const auto status = attachment.terminalStatus;
            attachment = {};
            attachment.blocked = blocked;
            attachment.terminalOperation = operation;
            attachment.terminalAttributes = attributes;
            attachment.terminalStatus = status;
        }
        else if (event.add)
        {
            Port current;
            if (!m_ports->getPort(event.port.m_alias, current) || !samePort(current, event.port))
            {
                return;
            }
            attachment.removing = false; // Includes an explicit removal cancellation.
        }
        syncPort(event.port.m_alias);
        return;
    }
    if (type == SUBJECT_TYPE_PORT_OPER_STATE_CHANGE)
    {
        const auto &event = *static_cast<PortOperStateUpdate *>(context);
        Port current;
        if (event.port.m_type != Port::LAG || event.port.m_oper_status != event.operStatus ||
            !m_ports->getPort(event.port.m_alias, current) || !samePort(current, event.port))
        {
            return;
        }
        // Aggregate state is authoritative; duplicate events cannot restart WTR.
        auto found = m_attachments.find(event.port.m_alias);
        if (found != m_attachments.end() && found->second.linkUp != (event.operStatus == SAI_PORT_OPER_STATUS_UP))
        {
            found->second.resetBackoffOnEvent = true;
            found->second.cleanupRetryAt = 0;
            found->second.cleanupRetryAttempts = 0;
        }
        syncPort(event.port.m_alias, &event.operStatus);
    }
}

std::string BpProtOrch::pendingDependencies(const std::string &ifname) const
{
    std::vector<std::string> pending;
    auto binding = m_bindings.find(ifname);
    sai_object_id_t group;
    if (binding == m_bindings.end())
    {
        pending.push_back("BINDING");
    }
    else if (!m_groups->getNhgOid(binding->second, group))
    {
        pending.push_back("NHG");
    }
    auto attachment = m_attachments.find(ifname);
    Port port;
    if (attachment != m_attachments.end() && attachment->second.removing)
    {
        pending.push_back("BRIDGE_PORT_REMOVAL");
    }
    else if (!m_ports->getPort(ifname, port) || port.m_type != Port::LAG || !port.m_bridge_port_id)
    {
        pending.push_back("BRIDGE_PORT");
    }
    std::string result;
    for (const auto &dependency : pending)
    {
        if (!result.empty())
        {
            result += ',';
        }
        result += dependency;
    }
    return result;
}
