#include "directory.h"
#include "fpm_protection_ids.h"
#include "l2nhgorch.h"
#include "portsorch.h"
#include "swssnet.h"
#include "timer.h"
#include "vxlanorch.h"
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <limits>

extern Directory<Orch *> gDirectory;
extern PortsOrch *gPortsOrch;
extern sai_object_id_t gSwitchId;
extern sai_next_hop_api_t *sai_next_hop_api;
extern sai_next_hop_group_api_t *sai_next_hop_group_api;

namespace
{
const string fieldType = "type";
const string fieldVtep = "remote_vtep";
const string fieldRmac = "router_mac";
const string fieldGroup = "nexthop_group";
bool protectionId(const string &text, uint32_t &id)
{
    if (text.empty() || text.front() == '0')
    {
        return false;
    }
    uint64_t value = 0;
    for (const auto digit : text)
    {
        if (digit < '0' || digit > '9')
        {
            return false;
        }
        value = value * 10 + static_cast<unsigned>(digit - '0');
        if (value > UINT32_MAX)
        {
            return false;
        }
    }
    id = static_cast<uint32_t>(value);
    return true;
}
} // namespace

sai_object_id_t L2NhgOrch::createSaiBridgeNextHop(sai_object_id_t tunnel, const string &ip,
                                                  bool skipStatusHandling, sai_status_t *createStatus)
{
    sai_attribute_t attrs[3]{};
    attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
    attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_BRIDGE_PORT;
    attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
    swss::copy(attrs[1].value.ipaddr, swss::IpAddress(ip));
    attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
    attrs[2].value.oid = tunnel;
    sai_object_id_t oid = SAI_NULL_OBJECT_ID;
    const auto status = sai_next_hop_api->create_next_hop(&oid, gSwitchId, 3, attrs);
    if (createStatus)
    {
        *createStatus = status;
    }
    if (status != SAI_STATUS_SUCCESS)
    {
        if (!skipStatusHandling)
        {
            parseHandleSaiStatusFailure(handleSaiCreateStatus(SAI_API_NEXT_HOP, status));
        }
        return SAI_NULL_OBJECT_ID;
    }
    return oid;
}

// Validate an APP_DB member/group row and update desired objects for the next reconciliation.
bool L2NhgOrch::updateProtectionRow(const KeyOpFieldsValuesTuple &row)
{
    const auto &key = kfvKey(row);
    uint32_t id = 0;
    map<string, string> fields;
    for (const auto &fv : kfvFieldsValues(row))
    {
        fields[fvField(fv)] = fvValue(fv);
    }
    try
    {
        if (!protectionId(key, id) || m_nhg_vtep.count(key) || m_nhg_nh.count(key))
        {
            throw std::invalid_argument("invalid or occupied protection id");
        }
        if (fields.count(fieldType))
        {
            if (!swss::isFpmProtectionMemberId(id) || m_protectionGroups.count(key) || fields.count(fieldGroup) ||
                (fields[fieldType] != "l3" && fields[fieldType] != "l2"))
            {
                throw std::invalid_argument("invalid protection Member type");
            }
            swss::IpAddress ip(fields[fieldVtep]);
            if (ip.isZero())
            {
                throw std::invalid_argument("zero protection VTEP");
            }
            swss::MacAddress mac;
            if (!fields[fieldRmac].empty())
            {
                mac = swss::MacAddress(fields[fieldRmac]);
                if (!mac || (mac.getMac()[0] & 1))
                {
                    throw std::invalid_argument("invalid protection RMAC");
                }
            }
            // A replay must not cancel an observed withdrawal while old
            // group/attachment references still own this Member incarnation.
            auto retiring = m_protectionMembers.find(key);
            if (retiring != m_protectionMembers.end() && retiring->second.deleted)
            {
                return false;
            }
            auto &member = m_protectionMembers[key];
            if (member.ip != ip.to_string() || member.mac != mac || member.l3 != (fields[fieldType] == "l3"))
            {
                member.retryAttempts = 0;
                member.retryAt = 0;
                member.lastInstallFailureStage.clear();
            }
            member.owner = id;
            member.ip = ip.to_string();
            member.mac = mac;
            member.l3 = fields[fieldType] == "l3";
            member.deleted = false;
        }
        else
        {
            if (!swss::isFpmProtectionGroupId(id) || m_protectionMembers.count(key) ||
                !fields.count(fieldGroup) || fields.count(fieldVtep) ||
                fields.count(fieldRmac))
            {
                throw std::invalid_argument("invalid protection Group row");
            }
            std::set<string> desired;
            const auto &list = fields[fieldGroup];
            if (!list.empty())
            {
                if (list.front() == ',' || list.back() == ',' || list.find(",,") != string::npos)
                {
                    throw std::invalid_argument("empty protection Group member");
                }
                for (const auto &item : tokenize(list, ','))
                {
                    uint32_t memberId = 0;
                    if (!protectionId(item, memberId) || !swss::isFpmProtectionMemberId(memberId) ||
                        !desired.insert(item).second || desired.size() > 4096)
                    {
                        throw std::invalid_argument("invalid protection Group membership");
                    }
                }
            }
            // Keep a valid replacement queued until the old SAI group has
            // actually been removed. In particular, an FPM replay cannot turn
            // a consumed DEL back into retention of the previous incarnation.
            auto retiring = m_protectionGroups.find(key);
            if (retiring != m_protectionGroups.end() && retiring->second.deleted)
            {
                return false;
            }
            auto &group = m_protectionGroups[key];
            group.id = id;
            group.desired = std::move(desired);
            group.deleted = false;
            group.ready = false;
        }
    }
    catch (const std::exception &error)
    {
        SWSS_LOG_ERROR("Reject protection row %s: %s", key.c_str(), error.what());
    }
    // Invalid rows are consumed without replacing a previously accepted object.
    return true;
}

bool L2NhgOrch::deleteProtectionRow(const string &key)
{
    auto member = m_protectionMembers.find(key);
    if (member != m_protectionMembers.end())
    {
        member->second.deleted = true;
    }
    auto group = m_protectionGroups.find(key);
    if (group != m_protectionGroups.end())
    {
        group->second.deleted = true;
    }
    return true;
}

bool L2NhgOrch::isProtectionMemberReady(const string &key) const
{
    auto member = m_protectionMembers.find(key);
    if (member == m_protectionMembers.end())
    {
        return false;
    }
    const auto &m = member->second;
    auto peer = m_protectionPeers.find(m.peer);
    if (m.deleted || !m.l3 || m.retryAt || m.peer != m.ip || peer == m_protectionPeers.end() ||
        peer->second.nh == SAI_NULL_OBJECT_ID)
    {
        return false;
    }
    if (peer->second.mac != m.mac)
    {
        // An agreed RMAC-only update keeps the last installed forwarding path
        // during SET retries. This does not certify the requested MAC installed.
        swss::MacAddress target;
        if (!agreedPeerRmac(m.peer, target) || target != m.mac)
        {
            return false;
        }
    }
    auto nvo = gDirectory.get<EvpnNvoOrch *>();
    auto source = nvo ? nvo->getEVPNVtep() : nullptr;
    return source && source->isActive() && !source->del_tnl_hw_pending &&
           source->getTunnelName() == peer->second.source;
}

bool L2NhgOrch::agreedPeerRmac(const string &ip, swss::MacAddress &mac) const
{
    const auto &peer = m_protectionPeers.at(ip);
    if (peer.owners.empty())
    {
        return false;
    }
    bool first = true;
    for (const auto owner : peer.owners)
    {
        const auto found = m_protectionMembers.find(std::to_string(owner));
        if (found == m_protectionMembers.end())
        {
            return false;
        }
        const auto &member = found->second;
        if (member.deleted || !member.l3 || !member.mac || member.peer != ip || member.ip != ip)
        {
            return false;
        }
        if (!first && mac != member.mac)
        {
            return false;
        }
        mac = member.mac;
        first = false;
    }
    return true;
}

void L2NhgOrch::applyAgreedRmacUpdates()
{
    auto tunnels = gDirectory.get<VxlanTunnelOrch *>();
    auto nvo = gDirectory.get<EvpnNvoOrch *>();
    auto source = nvo ? nvo->getEVPNVtep() : nullptr;
    if (!source || !source->isActive() || source->del_tnl_hw_pending)
    {
        return;
    }
    for (auto &entry : m_protectionPeers)
    {
        auto &peer = entry.second;
        swss::MacAddress target;
        if (peer.nh == SAI_NULL_OBJECT_ID || peer.source != source->getTunnelName() ||
            !agreedPeerRmac(entry.first, target) || target == peer.mac ||
            !tunnels->isTunnelExists(peer.tunnel))
        {
            continue;
        }
        if (tunnels->getVxlanTunnel(peer.tunnel)->updateProtectionRmac(peer.owners, target))
        {
            peer.mac = target; // Actual successful SET; newer intent is checked again below/later.
        }
    }
}

// Retire an ownerless physical peer's protection tunnel pin. The caller erases
// the peer only on true; false preserves its source/DIP for a later SAI retry.
bool L2NhgOrch::releaseProtectionPeer(const string &ip, ProtectionPeer &peer)
{
    auto tunnels = gDirectory.get<VxlanTunnelOrch *>();
    if (!tunnels->isTunnelExists(peer.source))
    {
        return false;
    }
    auto source = tunnels->getVxlanTunnel(peer.source);
    if (!source->deleteDynamicDIPTunnel(ip, TUNNEL_USER_PROTECTION))
    {
        return false;
    }
    source->cleanupDynamicDIPTunnel(ip);
    // A zero-user DIP can still have a bridge port when SAI removal failed.
    // Keep the existing VXLAN cleanup timer responsible after this peer owner
    // is retired; otherwise no later protection event will retry the port.
    if (source->getRemoteEndPointRefCnt(ip) == 0 && tunnels->isTunnelExists(peer.tunnel))
    {
        tunnels->deferDIPTunnelCleanup(peer.source, ip);
    }
    source->deletePendingSIPTunnel();
    return true;
}

// Release one FRR Member ID after every group-member SAI object referring to
// it is gone. The final peer owner removes the next hop and restores RMAC in
// SAI before its owner record is dropped; failure leaves the Member retryable.
bool L2NhgOrch::releaseProtectionMember(ProtectionMember &member)
{
    if (member.peer.empty())
    {
        return true;
    }
    const auto id = std::to_string(member.owner);
    for (const auto &group : m_protectionGroups)
    {
        if (group.second.members.count(id))
        {
            return false;
        }
    }
    auto &peer = m_protectionPeers.at(member.peer);
    auto tunnels = gDirectory.get<VxlanTunnelOrch *>();
    if (!tunnels->isTunnelExists(peer.tunnel))
    {
        return false;
    }
    if (peer.owners.size() == 1 && peer.nh != SAI_NULL_OBJECT_ID)
    {
        if (sai_next_hop_api->remove_next_hop(peer.nh) != SAI_STATUS_SUCCESS)
        {
            return false;
        }
        peer.nh = SAI_NULL_OBJECT_ID;
    }
    if (!tunnels->getVxlanTunnel(peer.tunnel)->releaseProtectionRmac(member.owner))
    {
        return false;
    }
    peer.owners.erase(member.owner);
    member.peer.clear();
    // Empty peers retain their pin until the next reconciliation can remove it.
    return true;
}

// Ensure a peer tunnel, RMAC owner and SAI next hop exist for this FRR Member
// ID. A physical peer may be shared by several compatible Members. False
// retains the logical Member and any successfully installed resources for the
// next reconciliation pass; it never publishes a usable group prematurely.
bool L2NhgOrch::installProtectionMember(ProtectionMember &member)
{
    if (member.deleted || !member.l3 || !member.mac)
    {
        return false;
    }
    auto tunnels = gDirectory.get<VxlanTunnelOrch *>();
    auto nvo = gDirectory.get<EvpnNvoOrch *>();
    auto source = nvo ? nvo->getEVPNVtep() : nullptr;
    if (!source || !source->isActive() || source->del_tnl_hw_pending || !tunnels->isDipTunnelsSupported())
    {
        return false;
    }
    if (IpAddress(member.ip).isV4() != source->getSrcIP().isV4())
    {
        return false;
    }
    const auto now = m_protectionNow();
    if (member.retryAt > now)
    {
        return false;
    }
    auto retry = [&](const char *stage, const string &status)
    {
        const bool newFailureStage = member.lastInstallFailureStage != stage;
        member.lastInstallFailureStage = stage;
        if (member.retryAttempts < std::numeric_limits<unsigned>::max())
        {
            ++member.retryAttempts;
        }
        const auto delay = std::min<uint64_t>(100ULL << std::min(member.retryAttempts - 1, 6u), 5000);
        member.retryAt = delay > std::numeric_limits<uint64_t>::max() - now ?
                         std::numeric_limits<uint64_t>::max() : now + delay;
        if (newFailureStage)
        {
            SWSS_LOG_ERROR("event=protection_member_install_failed member_id=%u peer=%s stage=%s "
                           "status=%s attempt=%u action=retain_and_retry",
                           member.owner, member.ip.c_str(), stage, status.c_str(), member.retryAttempts);
        }
        else
        {
            SWSS_LOG_DEBUG("event=protection_member_install_failed member_id=%u peer=%s stage=%s "
                           "status=%s attempt=%u action=retain_and_retry",
                           member.owner, member.ip.c_str(), stage, status.c_str(), member.retryAttempts);
        }
        return false;
    };
    auto existing = m_protectionPeers.find(member.ip);
    if (existing != m_protectionPeers.end())
    {
        if (existing->second.mac != member.mac || existing->second.owners.empty() ||
            existing->second.source != source->getTunnelName())
        {
            return false;
        }
    }
    else
    {
        if (!source->createDynamicDIPTunnel(member.ip, TUNNEL_USER_PROTECTION))
        {
            return false;
        }
        ProtectionPeer peer;
        peer.source = source->getTunnelName();
        tunnels->getTunnelNameFromDIP(member.ip, peer.tunnel);
        peer.mac = member.mac;
        existing = m_protectionPeers.emplace(member.ip, std::move(peer)).first;
    }
    auto &peer = existing->second;
    peer.owners.insert(member.owner);
    member.peer = member.ip;
    auto tunnel = tunnels->getVxlanTunnel(peer.tunnel);
    if (!tunnel->setProtectionRmac(member.owner, member.mac))
    {
        return retry("rmac_set", "unavailable");
    }
    if (peer.nh == SAI_NULL_OBJECT_ID)
    {
        sai_status_t createStatus = SAI_STATUS_SUCCESS;
        peer.nh = createSaiBridgeNextHop(tunnel->getTunnelId(), member.ip, true, &createStatus);
        if (peer.nh == SAI_NULL_OBJECT_ID)
        {
            return retry("next_hop_create", to_string(createStatus));
        }
    }
    member.retryAttempts = 0;
    member.retryAt = 0;
    member.lastInstallFailureStage.clear();
    return true;
}

// Remove unusable SAI group members independently; failed members remain owned for retry.
bool L2NhgOrch::withdrawGroupMembers(ProtectionGroup &group)
{
    bool complete = true;
    std::set<sai_object_id_t> failedRemovals;
    for (auto it = group.members.begin(); it != group.members.end();)
    {
        if (group.deleted || !group.desired.count(it->first) || !isProtectionMemberReady(it->first))
        {
            // Multiple context IDs may describe the same physical peer. Keep
            // its group member while any other desired context still uses it.
            bool retained = false;
            for (const auto &other : group.members)
            {
                if (!group.deleted && other.first != it->first && other.second == it->second &&
                    group.desired.count(other.first) && isProtectionMemberReady(other.first))
                {
                    retained = true;
                }
            }
            if (!retained)
            {
                // Successful later removals restart iteration to handle aliases.
                // Do not retry the same failed physical object within this pass.
                if (failedRemovals.count(it->second))
                {
                    complete = false;
                    ++it;
                    continue;
                }
                const auto status = sai_next_hop_group_api->remove_next_hop_group_member(it->second);
                if (status != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("event=protection_member_remove_failed nhg_id=%u nhg_oid=0x%" PRIx64
                                   " member_id=%s member_oid=0x%" PRIx64 " status=%d action=retain_and_continue",
                                   group.id, group.oid, it->first.c_str(), it->second, status);
                    failedRemovals.insert(it->second);
                    complete = false;
                    ++it;
                    continue;
                }
            }
            const auto oid = it->second;
            it = group.members.erase(it);
            if (!retained)
            {
                for (auto other = group.members.begin(); other != group.members.end();)
                {
                    if (other->second == oid)
                    {
                        other = group.members.erase(other);
                    }
                    else
                    {
                        ++other;
                    }
                }
                it = group.members.begin();
            }
        }
        else
        {
            ++it;
        }
    }
    // Other groups' READY callbacks can resolve an unchanged group before
    // its full pass; do not transiently hide an already usable path.
    group.ready = !group.withdrawing && hasUsableProtectionMember(group);
    return complete;
}

// Create the SAI group and add every ready desired member; partial success remains usable.
bool L2NhgOrch::buildGroup(ProtectionGroup &group)
{
    bool complete = true;
    group.ready = false;
    if (group.deleted)
    {
        // A failed member still owns its group and all downstream resources.
        if (!group.members.empty())
        {
            return false;
        }
        if (group.oid != SAI_NULL_OBJECT_ID)
        {
            if (!removeSaiNextHopGroup(group.oid, true))
            {
                return false;
            }
            // Physical removal is distinct from the earlier detach request.
            notifyProtectionGroup(group, L2NhgChange::REMOVED);
            group.oid = SAI_NULL_OBJECT_ID;
        }
        return true;
    }
    if (group.oid == SAI_NULL_OBJECT_ID)
    {
        if (!isBridgePortNhgSupported())
        {
            return false;
        }
        group.oid = createSaiNextHopGroup(true);
        if (group.oid == SAI_NULL_OBJECT_ID)
        {
            return false;
        }
    }
    for (const auto &key : group.desired)
    {
        if (group.members.count(key) || !isProtectionMemberReady(key))
        {
            continue;
        }
        const auto &member = m_protectionMembers.at(key);
        const auto &peer = m_protectionPeers.at(member.peer);
        sai_object_id_t shared = SAI_NULL_OBJECT_ID;
        for (const auto &installed : group.members)
        {
            if (m_protectionMembers.at(installed.first).peer == member.peer)
            {
                shared = installed.second;
            }
        }
        if (shared != SAI_NULL_OBJECT_ID)
        {
            group.members[key] = shared;
            continue;
        }
        sai_attribute_t attrs[2]{};
        attrs[0].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
        attrs[0].value.oid = group.oid;
        attrs[1].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
        attrs[1].value.oid = peer.nh;
        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        const auto status = sai_next_hop_group_api->create_next_hop_group_member(&oid, gSwitchId, 2, attrs);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("event=protection_member_create_failed nhg_id=%u nhg_oid=0x%" PRIx64
                           " member_id=%s next_hop_oid=0x%" PRIx64 " status=%d action=retain_and_continue",
                           group.id, group.oid, key.c_str(), peer.nh, status);
            complete = false;
            continue;
        }
        group.members[key] = oid;
    }
    group.ready = hasUsableProtectionMember(group);
    return complete;
}

// Reconcile peer tunnels, next hops and groups after APP_DB tasks are consumed.
// First finish ownerless tunnel cleanup and RMAC updates. Then announce Group
// withdrawal and remove stale group-member SAI objects before releasing their
// Member/peer owners. Finally install ready Members and rebuild Groups, allowing
// one ready member to make a partial group usable. Failed SAI operations retain
// their owners for a later task pass; callbacks never delete an in-use group.
void L2NhgOrch::reconcileProtection()
{
    // Finish failed last-user tunnel cleanup before accepting another pin.
    for (auto it = m_protectionPeers.begin(); it != m_protectionPeers.end();)
    {
        if (it->second.owners.empty() && releaseProtectionPeer(it->first, it->second))
        {
            it = m_protectionPeers.erase(it);
        }
        else
        {
            ++it;
        }
    }
    // Mutate agreed tunnel attributes before any readiness/withdrawal decision.
    // Each shared peer is attempted once; failed SET retains its installed path.
    applyAgreedRmacUpdates();
    // A desired replacement Member may already have a live next hop through
    // another Group. Add it before retiring the last old Member, so a Group
    // that remains usable does not emit a transient WITHDRAWING edge.
    for (auto &entry : m_protectionGroups)
    {
        auto &group = entry.second;
        if (group.deleted || group.withdrawing || !group.announcedReady || hasUsableProtectionMember(group))
        {
            continue;
        }
        for (const auto &key : group.desired)
        {
            if (!group.members.count(key) && isProtectionMemberReady(key))
            {
                buildGroup(group);
                break;
            }
        }
    }
    // Withdraw group references before mutating/releasing any Member resource.
    std::set<string> blockedWithdrawals, failedRemovals;
    for (auto &group : m_protectionGroups)
    {
        if (!beginWithdrawalIfUnusable(group.second))
        {
            blockedWithdrawals.insert(group.first);
        }
        else if (!withdrawGroupMembers(group.second))
        {
            failedRemovals.insert(group.first);
        }
    }
    for (auto it = m_protectionMembers.begin(); it != m_protectionMembers.end();)
    {
        auto &m = it->second;
        if (!m.peer.empty() && !isProtectionMemberReady(it->first))
        {
            const auto peer = m_protectionPeers.find(m.peer);
            const auto nvo = gDirectory.get<EvpnNvoOrch *>();
            const auto source = nvo ? nvo->getEVPNVtep() : nullptr;
            const auto tunnels = gDirectory.get<VxlanTunnelOrch *>();
            const bool partialInstall = !m.deleted && m.l3 && m.mac && m.peer == m.ip &&
                peer != m_protectionPeers.end() &&
                (peer->second.nh == SAI_NULL_OBJECT_ID || m.retryAt) &&
                peer->second.mac == m.mac && peer->second.owners.count(m.owner) && source &&
                source->isActive() && !source->del_tnl_hw_pending &&
                peer->second.source == source->getTunnelName() &&
                tunnels && tunnels->isTunnelExists(peer->second.tunnel);
            if (!partialInstall && !releaseProtectionMember(m))
            {
                ++it;
                continue;
            }
        }
        if (m.deleted)
        {
            it = m_protectionMembers.erase(it);
        }
        else
        {
            installProtectionMember(m);
            ++it;
        }
    }
    for (auto it = m_protectionGroups.begin(); it != m_protectionGroups.end();)
    {
        // Partial deletion failure must not starve unrelated ready additions.
        // The first pass already attempted every removable physical member.
        if (!blockedWithdrawals.count(it->first))
        {
            if (!failedRemovals.count(it->first))
            {
                withdrawGroupMembers(it->second);
            }
            buildGroup(it->second);
        }
        announceGroupState(it->second);
        if (it->second.deleted && it->second.oid == SAI_NULL_OBJECT_ID)
        {
            it = m_protectionGroups.erase(it);
        }
        else
        {
            ++it;
        }
    }
    scheduleProtectionRetryTimer();
}

uint64_t L2NhgOrch::monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void L2NhgOrch::scheduleProtectionRetryTimer()
{
    if (!m_protectionRetryTimer)
    {
        return;
    }
    m_protectionRetryTimer->stop();
    uint64_t next = std::numeric_limits<uint64_t>::max();
    for (const auto &entry : m_protectionMembers)
    {
        if (!entry.second.deleted && entry.second.retryAt)
        {
            next = std::min(next, entry.second.retryAt);
        }
    }
    if (next == std::numeric_limits<uint64_t>::max())
    {
        return;
    }
    const auto now = m_protectionNow();
    // An expired retry can remain dependency-blocked (for example, source
    // tunnel loss). Poll that condition at a bounded rate, never every loop.
    const auto delay = std::min<uint64_t>(next > now ? next - now : 1000,
                                           std::numeric_limits<uint32_t>::max());
    m_protectionRetryTimer->setInterval(timespec{static_cast<time_t>(delay / 1000),
                                                 static_cast<long>((delay % 1000) * 1000000)});
    m_protectionRetryTimer->start();
}

void L2NhgOrch::doTask(swss::SelectableTimer &timer)
{
    if (&timer != m_protectionRetryTimer)
    {
        return;
    }
    m_protectionRetryTimer->stop();
    if (!gPortsOrch->allPortsReady())
    {
        m_protectionRetryTimer->setInterval(timespec{1, 0});
        m_protectionRetryTimer->start();
        return;
    }
    reconcileProtection();
}

void L2NhgOrch::doTask()
{
    Orch::doTask();
    if (gPortsOrch->allPortsReady())
    {
        reconcileProtection();
    }
}
