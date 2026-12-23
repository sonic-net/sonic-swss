#include <assert.h>
#include "neighorch.h"
#include "logger.h"
#include "swssnet.h"
#include "crmorch.h"
#include "routeorch.h"
#include "directory.h"
#include "muxorch.h"
#include "subscriberstatetable.h"
#include "nhgorch.h"

#include <boost/algorithm/string.hpp>

extern sai_neighbor_api_t*         sai_neighbor_api;
extern sai_next_hop_api_t*         sai_next_hop_api;

extern PortsOrch *gPortsOrch;
extern sai_object_id_t gSwitchId;
extern CrmOrch *gCrmOrch;
extern RouteOrch *gRouteOrch;
extern NhgOrch *gNhgOrch;
extern FgNhgOrch *gFgNhgOrch;
extern Directory<Orch*> gDirectory;
extern string gMySwitchType;
extern int32_t gVoqMySwitchId;
extern BfdOrch *gBfdOrch;
extern size_t gMaxBulkSize;
extern string gMyHostName;
extern NeighOrch *gNeighOrch;
extern string gMyAsicName;
extern bool gNeighborNexthopOnDemand;

extern bool isVoqChassisDbInUse();

const int neighorch_pri = 30;

NeighOrch::NeighOrch(DBConnector *appDb, string tableName, IntfsOrch *intfsOrch, FdbOrch *fdbOrch, PortsOrch *portsOrch, DBConnector *chassisAppDb) :
        gNeighBulker(sai_neighbor_api, gMaxBulkSize),
        gNextHopBulker(sai_next_hop_api, gSwitchId, gMaxBulkSize),
        Orch(appDb, tableName, neighorch_pri),
        m_intfsOrch(intfsOrch),
        m_fdbOrch(fdbOrch),
        m_portsOrch(portsOrch),
        m_appNeighResolveProducer(appDb, APP_NEIGH_RESOLVE_TABLE_NAME)
{
    SWSS_LOG_ENTER();

    // Gate is read once at boot; a swss restart is needed to change it.
    m_delayedNextHopCreation = gNeighborNexthopOnDemand;

    m_fdbOrch->attach(this);

    // Some UTs instantiate NeighOrch but gBfdOrch is null, it is not null in orchagent
    if (gBfdOrch)
    {
        gBfdOrch->attach(this);
    }

    if(isVoqChassisDbInUse())
    {
        //Add subscriber to process VOQ system neigh
        tableName = CHASSIS_APP_SYSTEM_NEIGH_TABLE_NAME;
        Orch::addExecutor(new Consumer(new SubscriberStateTable(chassisAppDb, tableName, TableConsumable::DEFAULT_POP_BATCH_SIZE, 0), this, tableName));
        m_tableVoqSystemNeighTable = unique_ptr<Table>(new Table(chassisAppDb, CHASSIS_APP_SYSTEM_NEIGH_TABLE_NAME));

        //STATE DB connection for setting state of the remote neighbor SAI programming
        unique_ptr<DBConnector> stateDb;
        stateDb = make_unique<DBConnector>("STATE_DB", 0, false, "", true);
        m_stateSystemNeighTable = unique_ptr<Table>(new Table(stateDb.get(), STATE_SYSTEM_NEIGH_TABLE_NAME));
    }
}

NeighOrch::~NeighOrch()
{
    gNeighOrch = nullptr;
}

void NeighOrch::detachObservers()
{
    if (m_fdbOrch)
    {
        m_fdbOrch->detach(this);
        m_fdbOrch = nullptr;
    }
}

bool NeighOrch::isDelayedNextHopCreation() const
{
    return m_delayedNextHopCreation;
}

/**
 * @brief Checks SAI layer's capability to support NO_HOST_ROUTE neighbor attribute.
 *        Used for programming mux neighbors in prefix-route mode.
 * @return true when attribute is supported else returns false
 */
bool NeighOrch::isNoHostRouteSupported()
{
    static bool capability_checked = false;
    static bool capability_supported = false;

    if (!capability_checked)
    {
        sai_attr_capability_t capability;
        sai_status_t status = sai_query_attribute_capability(gSwitchId,
                                                               SAI_OBJECT_TYPE_NEIGHBOR_ENTRY,
                                                               SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE,
                                                               &capability);

        if (status == SAI_STATUS_SUCCESS && capability.create_implemented)
        {
            SWSS_LOG_NOTICE("SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE is supported");
            capability_supported = true;
        }
        else
        {
            SWSS_LOG_NOTICE("SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE is not supported");
            capability_supported = false;
        }
        capability_checked = true;
    }

    return capability_supported;
}

bool NeighOrch::resolveNeighborEntry(const NeighborEntry &entry, const MacAddress &mac)
{
    vector<FieldValueTuple>    data;
    IpAddress                  ip = entry.ip_address;
    string                     key, alias = entry.alias;

    key = alias + ":" + entry.ip_address.to_string();
    // We do NOT need to populate mac field as its NOT
    // even used in nbrmgr during ARP resolve. But just keeping here.
    FieldValueTuple fvTuple("mac", mac.to_string().c_str());
    data.push_back(fvTuple);

    SWSS_LOG_INFO("Flushing ARP entry '%s:%s --> %s'",
                  alias.c_str(), ip.to_string().c_str(), mac.to_string().c_str());
    m_appNeighResolveProducer.set(key, data);
    return true;
}

void NeighOrch::resolveNeighbor(const NeighborEntry &entry)
{
    if (m_neighborToResolve.find(entry) == m_neighborToResolve.end()) // TODO: Allow retry for unresolved neighbors
    {
        resolveNeighborEntry(entry, MacAddress());
        m_neighborToResolve.insert(entry);
    }

    return;
}

void NeighOrch::clearResolvedNeighborEntry(const NeighborEntry &entry)
{
    string key, alias = entry.alias;
    key = alias + ":" + entry.ip_address.to_string();
    m_appNeighResolveProducer.del(key);
    return;
}

/*
 * Called when the kernel reports the neighbor again (SET with a MAC) or it is
 * removed: either way the refresh requested by processFDBResolve() is done.
 */
void NeighOrch::clearNeighborRefresh(const NeighborEntry &entry)
{
    if (m_neighborToRefresh.erase(entry) == 0)
    {
        return;
    }

    // A next hop resolve shares the key; addNextHop() clears it.
    if (m_neighborToResolve.find(entry) != m_neighborToResolve.end())
    {
        return;
    }

    clearResolvedNeighborEntry(entry);
    SWSS_LOG_INFO("Refreshed neighbor %s on %s",
                  entry.ip_address.to_string().c_str(), entry.alias.c_str());
}

/**
 * @brief Process FDB add notification to re-enable neighbor entries
 *
 * This function handles FDB add notifications, typically triggered when a MAC
 * address moves or is learned on a new port. It searches for existing neighbor
 * entries that match the FDB entry's MAC address and VLAN, and re-enables
 * those neighbor entries if found.
 *
 * @param entry The FDB entry containing MAC address, VLAN ID, and port information
 */
void NeighOrch::processFDBAdd(const FdbEntry &entry)
{
    // Get Vlan object
    Port vlan;
    if (!m_portsOrch->getPort(entry.bv_id, vlan))
    {
         SWSS_LOG_NOTICE("FdbOrch add notification: Failed to locate vlan port \
                          from bv_id 0x%" PRIx64 ".", entry.bv_id);
         return;
    }

    SWSS_LOG_INFO("Get fdb move notification for mac :%s , VLAN: %s",
                   entry.mac.to_string().c_str(), vlan.m_alias.c_str());

    // If the FDB entry MAC matches with neighbor/ARP entry MAC,
    // and ARP entry incoming interface matches with VLAN name,
    // re-enable neighbor/arp entry.
    for (const auto &neighborEntry : getNeighborsByMac(vlan.m_alias, entry.mac))
    {
        enableNeighbor(neighborEntry);
    }
}

/*
 * A host with a host route over a VxLAN tunnel in the VLAN's VRF (symmetric
 * IRB) is reached by that route, so its neighbor stays out of the SAI: a SAI
 * either shadows the route with the neighbor's host entry or keeps both in one
 * hardware entry, which removing either one deletes. Without such a route the
 * neighbor is programmed; if its MAC is behind a tunnel, the SAI resolves it
 * through the FDB entry on the tunnel.
 */
bool NeighOrch::hasTunnelHostRoute(const Port &vlan, const IpAddress &ip) const
{
    if (m_tunnelHostRoutes.empty() || vlan.m_type != Port::VLAN)
    {
        return false;
    }

    sai_object_id_t vrf_id = vlan.m_vr_id == SAI_NULL_OBJECT_ID ? gVirtualRouterId : vlan.m_vr_id;
    return m_tunnelHostRoutes.count(make_pair(vrf_id, ip)) != 0;
}

bool NeighOrch::isMacBehindTunnel(const string &alias, const MacAddress &mac)
{
    Port vlan;
    if (!m_portsOrch->getPort(alias, vlan) || vlan.m_type != Port::VLAN)
    {
        return false;
    }

    FdbEntry entry;
    entry.mac = mac;
    entry.bv_id = vlan.m_vlan_info.vlan_oid;
    return m_fdbOrch->is_fdb_programmed_to_vxlan_tunnel(entry);
}

void NeighOrch::setNeighbor(const NeighborEntry &neighborEntry, const NeighborData &data)
{
    auto it = m_syncdNeighbors.find(neighborEntry);
    if (it == m_syncdNeighbors.end())
    {
        it = m_syncdNeighbors.emplace(neighborEntry, data).first;
    }
    else
    {
        if (it->second.mac != data.mac)
        {
            unindexNeighbor(it);
        }
        it->second = data;
    }

    /* The index points at the table's own key, which stays in place until the entry is erased */
    m_neighborsByMac[make_pair(it->first.alias, data.mac)].insert(&it->first);
}

void NeighOrch::eraseNeighbor(const NeighborEntry &neighborEntry)
{
    auto it = m_syncdNeighbors.find(neighborEntry);
    if (it == m_syncdNeighbors.end())
    {
        return;
    }

    unindexNeighbor(it);
    m_syncdNeighbors.erase(it);
}

void NeighOrch::unindexNeighbor(NeighborTable::const_iterator it)
{
    auto idx = m_neighborsByMac.find(make_pair(it->first.alias, it->second.mac));
    if (idx != m_neighborsByMac.end())
    {
        idx->second.erase(&it->first);
        if (idx->second.empty())
        {
            m_neighborsByMac.erase(idx);
        }
    }
}

/* Returned by value and in table order, so the caller may change the neighbors while it walks them */
vector<NeighborEntry> NeighOrch::getNeighborsByMac(const string &alias, const MacAddress &mac) const
{
    vector<NeighborEntry> neighbors;
    auto it = m_neighborsByMac.find(make_pair(alias, mac));
    if (it != m_neighborsByMac.end())
    {
        neighbors.reserve(it->second.size());
        for (const auto *neighborEntry : it->second)
        {
            neighbors.push_back(*neighborEntry);
        }
    }

    return neighbors;
}

/*
 * The FDB entry of a MAC changed (programmed, moved, learned or removed): retry
 * the neighbors on that MAC that were kept out of the SAI while it sat behind a
 * tunnel. addNeighbor() keeps them out again if that still holds.
 */
void NeighOrch::processFDBRemoteUpdate(const FdbEntry &entry)
{
    if (m_tunnelMacNeighbors.empty())
    {
        return;
    }

    Port vlan;
    if (!m_portsOrch->getPort(entry.bv_id, vlan))
    {
        return;
    }

    for (const auto &neighborEntry : getNeighborsByMac(vlan.m_alias, entry.mac))
    {
        if (m_tunnelMacNeighbors.count(neighborEntry) && !hasTunnelHostRoute(vlan, neighborEntry.ip_address))
        {
            enableNeighbor(neighborEntry);
        }
    }
}

/*
 * A MAC behind a VxLAN tunnel was withdrawn. The neighbors programmed on it have
 * no path left: ask the kernel to resolve them again, as for a local MAC that
 * aged out. Those kept in software are no longer behind a tunnel: retry them.
 */
void NeighOrch::processFDBRemoteDelete(const FdbEntry &entry)
{
    Port vlan;
    if (!m_portsOrch->getPort(entry.bv_id, vlan))
    {
        return;
    }

    for (const auto &neighborEntry : getNeighborsByMac(vlan.m_alias, entry.mac))
    {
        auto it = m_syncdNeighbors.find(neighborEntry);
        if (it != m_syncdNeighbors.end() && it->second.hw_configured)
        {
            resolveNeighborEntry(neighborEntry, entry.mac);
            m_neighborToRefresh.insert(neighborEntry);
        }
    }

    processFDBRemoteUpdate(entry);
}

/*
 * RouteOrch reports whether vrf_id holds a host route for ip over VxLAN tunnel
 * next hops: before it programs such a route, and after it removes the route or
 * moves it off tunnel next hops. The VLAN neighbors of that address leave the
 * SAI before the route is programmed and are programmed again once it is gone,
 * so the two never share a hardware entry.
 */
void NeighOrch::updateTunnelHostRoute(sai_object_id_t vrf_id, const IpAddress &ip, bool present)
{
    auto key = make_pair(vrf_id, ip);
    if (present == (m_tunnelHostRoutes.count(key) != 0))
    {
        return;
    }

    if (present)
    {
        m_tunnelHostRoutes.insert(key);
    }
    else
    {
        m_tunnelHostRoutes.erase(key);
    }

    /* The table is ordered by address first */
    vector<NeighborEntry> candidates;
    for (auto it = m_syncdNeighbors.lower_bound(NeighborEntry(ip, string())); it != m_syncdNeighbors.end() &&
         it->first.ip_address == ip; it++)
    {
        candidates.push_back(it->first);
    }

    for (const auto &neighborEntry : candidates)
    {
        Port vlan;
        if (!m_portsOrch->getPort(neighborEntry.alias, vlan) || vlan.m_type != Port::VLAN ||
            (vlan.m_vr_id == SAI_NULL_OBJECT_ID ? gVirtualRouterId : vlan.m_vr_id) != vrf_id)
        {
            continue;
        }

        if (!present)
        {
            if (m_tunnelMacNeighbors.count(neighborEntry))
            {
                enableNeighbor(neighborEntry);
            }
        }
        else if (isHwConfigured(neighborEntry))
        {
            if (disableNeighbor(neighborEntry) && !isHwConfigured(neighborEntry))
            {
                m_tunnelMacNeighbors.insert(neighborEntry);
            }
            else
            {
                SWSS_LOG_WARN("Neighbor %s on %s stays programmed next to its host route over a vxlan tunnel",
                              ip.to_string().c_str(), neighborEntry.alias.c_str());
            }
        }
    }
}

/**
 * @brief Process FDB resolve notification to flush/resolve neighbor entries
 *
 * This function handles FDB resolve notifications when a MAC address needs to
 * be resolved or refreshed in the neighbor table. It searches for neighbor entries
 * that match the FDB entry's MAC address and VLAN, and triggers ARP resolution
 * for those neighbors to ensure the neighbor entries are up-to-date and valid.
 *
 * @param entry The FDB entry containing MAC address, VLAN ID, and port information
 */
void NeighOrch::processFDBResolve(const FdbEntry &entry)
{
    // Get Vlan object
    Port vlan;
    if (!m_portsOrch->getPort(entry.bv_id, vlan))
    {
        SWSS_LOG_ERROR("FdbOrch notification: Failed to locate vlan port \
                            from bv_id 0x%" PRIx64 ".", entry.bv_id);
        return;
    }
    SWSS_LOG_NOTICE("processFDBResolve: Resolving ARP for mac: %s, port: %s, VLAN: %s",
                    entry.mac.to_string().c_str(), entry.port_name.c_str(), vlan.m_alias.c_str());

    // If the FDB entry MAC matches with neighbor/ARP entry MAC,
    // and ARP entry incoming interface matches with VLAN name,
    // flush neighbor/arp entry.
    for (const auto &neighborEntry : getNeighborsByMac(vlan.m_alias, entry.mac))
    {
        resolveNeighborEntry(neighborEntry, entry.mac);
        m_neighborToRefresh.insert(neighborEntry);
    }
    return;
}

/*
 * Function Name: processFDBFlushUpdate
 * Description:
 *     Goal of this function is to delete neighbor/ARP entries
 * when a port belonging to a VLAN gets removed.
 * This function is called whenever neighbor orchagent receives
 * SUBJECT_TYPE_FDB_FLUSH_CHANGE notification. Currently we only care for
 * deleted FDB entries. We flush neighbor entry that matches its
 * in-coming interface and MAC with FDB entry's VLAN name and MAC
 * respectively.
 */
void NeighOrch::processFDBFlushUpdate(const FdbFlushUpdate& update)
{
    SWSS_LOG_INFO("processFDBFlushUpdate port: %s",
                    update.port.m_alias.c_str());

    for (auto entry : update.entries)
    {
        // Get Vlan object
        Port vlan;
        if (!m_portsOrch->getPort(entry.bv_id, vlan))
        {
            SWSS_LOG_NOTICE("FdbOrch notification: Failed to locate vlan port \
                             from bv_id 0x%" PRIx64 ".", entry.bv_id);
            continue;
        }
        SWSS_LOG_INFO("Flushing ARP for port: %s, VLAN: %s",
                      vlan.m_alias.c_str(), update.port.m_alias.c_str());

        // If the FDB entry MAC matches with neighbor/ARP entry MAC,
        // and ARP entry incoming interface matches with VLAN name,
        // flush neighbor/arp entry.
        for (const auto &neighborEntry : getNeighborsByMac(vlan.m_alias, entry.mac))
        {
            resolveNeighborEntry(neighborEntry, entry.mac);
        }
    }
    return;
}

void NeighOrch::update(SubjectType type, void *cntx)
{
    SWSS_LOG_ENTER();

    assert(cntx);

    switch(type) {
        case SUBJECT_TYPE_FDB_FLUSH_CHANGE:
        {
            FdbFlushUpdate *update = reinterpret_cast<FdbFlushUpdate *>(cntx);
            processFDBFlushUpdate(*update);
            break;
        }
        case SUBJECT_TYPE_BFD_SESSION_STATE_CHANGE:
        {
            BfdUpdate *update = static_cast<BfdUpdate *>(cntx);
            updateNextHop (*update);
            break;
        }
        default:
            break;
    }

    return;
}

bool NeighOrch::hasNextHop(const NextHopKey &nexthop)
{
    // First check if mux has NH
    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    sai_object_id_t nhid = mux_orch->getNextHopId(nexthop);
    if (nhid != SAI_NULL_OBJECT_ID)
    {
        return true;
    }

    return m_syncdNextHops.find(nexthop) != m_syncdNextHops.end();
}

// Read-only: does this neighbor's own SAI next hop already exist? Unlike
// ensureNextHop(), this ignores any MuxOrch tunnel override and never creates.
// Use on teardown paths and anywhere creating a next hop would be wrong.
bool NeighOrch::hasSyncdNextHop(const NextHopKey &nexthop)
{
    return m_syncdNextHops.find(nexthop) != m_syncdNextHops.end();
}

// Check-before-use: the caller is about to use the next hop and needs it to
// exist. Returns whether a usable next hop is available for the key (including
// a MuxOrch tunnel override). When on-demand creation is enabled and the
// neighbor's own next hop is missing, create it now. With the gate off this is
// a read-only check, identical to the legacy hasNextHop() behavior.
bool NeighOrch::ensureNextHop(const NextHopKey &nexthop)
{
    // First check if mux has NH
    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    sai_object_id_t nhid = mux_orch->getNextHopId(nexthop);
    if (nhid != SAI_NULL_OBJECT_ID)
    {
        return true;
    }

    if (m_syncdNextHops.find(nexthop) != m_syncdNextHops.end())
    {
        return true;
    }

    // Gate off: returns false without creating (read-only).
    return createDelayedNextHop(nexthop);
}

// Like ensureNextHop(), but concerns only the neighbor's own next hop and
// ignores any MuxOrch tunnel override. Used by call sites that then read the
// local next-hop id (getLocalNextHopId()). When on-demand creation is enabled
// and the neighbor's own next hop is missing, create it now; read-only with the
// gate off.
bool NeighOrch::ensureLocalNextHop(const NextHopKey &nexthop)
{
    if (m_syncdNextHops.find(nexthop) != m_syncdNextHops.end())
    {
        return true;
    }

    return createDelayedNextHop(nexthop);
}

// Create a resolved neighbor's own next hop on first use. On-demand creation is
// opt-in (boot-time gate): with the gate off this does nothing and returns
// false, so the enclosing ensure*NextHop() stays a read-only check. Only a
// neighbor already resolved in hardware is eligible; the next hop itself is
// built by the shared addNextHop() path (CRM, router-interface ref count,
// pending-resolution cleanup, port-down flag replay).
bool NeighOrch::createDelayedNextHop(const NextHopKey &nexthop)
{
    if (!m_delayedNextHopCreation)
    {
        return false;
    }

    // The neighbor table is keyed by IP and interface; any MPLS label on the
    // next hop key is not part of the neighbor lookup.
    NeighborEntry entry = { nexthop.ip_address, nexthop.alias };
    if (!isHwConfigured(entry))
    {
        return false;
    }

    NeighborContext ctx(nexthop);
    if (!addNextHop(ctx))
    {
        SWSS_LOG_WARN("On-demand next hop creation failed for %s",
                      nexthop.to_string().c_str());
        return false;
    }

    SWSS_LOG_INFO("Created next hop %s on demand", nexthop.to_string().c_str());
    return true;
}

// Check if the underlying neighbor is resolved for a given next hop key.
bool NeighOrch::isNeighborResolved(const NextHopKey &nexthop)
{
    // Extract the IP address and interface from the next hop key, and check if the next hop
    // for just that pair exists.
    NextHopKey base_nexthop = NextHopKey(nexthop.ip_address, nexthop.alias);

    return hasNextHop(base_nexthop);
}

bool NeighOrch::addNextHop(NeighborContext& ctx)
{
    SWSS_LOG_ENTER();
    const NextHopKey nh = ctx.neighborEntry;

    Port p;
    if (!gPortsOrch->getPort(nh.alias, p))
    {
        SWSS_LOG_ERROR("Neighbor %s seen on port %s which doesn't exist",
                        nh.ip_address.to_string().c_str(), nh.alias.c_str());
        return false;
    }
    if (p.m_type == Port::SUBPORT)
    {
        if (!gPortsOrch->getPort(p.m_parent_port_id, p))
        {
            SWSS_LOG_ERROR("Neighbor %s seen on sub interface %s whose parent port doesn't exist",
                            nh.ip_address.to_string().c_str(), nh.alias.c_str());
            return false;
        }
    }

    NextHopKey nexthop(nh);
    if (m_intfsOrch->isRemoteSystemPortIntf(nh.alias))
    {
        //For remote system ports kernel nexthops are always on inband. Change the key
        Port inbp;
        gPortsOrch->getInbandPort(inbp);
        assert(inbp.m_alias.length());

        nexthop.alias = inbp.m_alias;
    }

    assert(!hasNextHop(nexthop));
    sai_object_id_t rif_id = m_intfsOrch->getRouterIntfsId(nh.alias);

    vector<sai_attribute_t> next_hop_attrs;

    vector<Label> label_stack;
    sai_attribute_t next_hop_attr;
    if (nexthop.isMplsNextHop())
    {
        next_hop_attr.id = SAI_NEXT_HOP_ATTR_TYPE;
        next_hop_attr.value.s32 = SAI_NEXT_HOP_TYPE_MPLS;
        next_hop_attrs.push_back(next_hop_attr);

        next_hop_attr.id = SAI_NEXT_HOP_ATTR_OUTSEG_TYPE;
        next_hop_attr.value.s32 = nexthop.label_stack.m_outseg_type;
        next_hop_attrs.push_back(next_hop_attr);

        next_hop_attr.id = SAI_NEXT_HOP_ATTR_LABELSTACK;
        label_stack = nexthop.label_stack.getLabelStack();
        next_hop_attr.value.u32list.list = label_stack.data();
        next_hop_attr.value.u32list.count = static_cast<uint32_t>(nexthop.label_stack.getSize());
        next_hop_attrs.push_back(next_hop_attr);
    }
    else
    {
        next_hop_attr.id = SAI_NEXT_HOP_ATTR_TYPE;
        next_hop_attr.value.s32 = SAI_NEXT_HOP_TYPE_IP;
        next_hop_attrs.push_back(next_hop_attr);
    }

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_IP;
    copy(next_hop_attr.value.ipaddr, nexthop.ip_address);
    next_hop_attrs.push_back(next_hop_attr);

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
    next_hop_attr.value.oid = rif_id;
    next_hop_attrs.push_back(next_hop_attr);

    sai_object_id_t next_hop_id;

    if (ctx.bulk_op)
    {
        gNextHopBulker.create_entry(&ctx.next_hop_id , (uint32_t)next_hop_attrs.size(), next_hop_attrs.data());
        return true;
    }

    sai_status_t status = sai_next_hop_api->create_next_hop(&next_hop_id, gSwitchId, (uint32_t)next_hop_attrs.size(), next_hop_attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
        {
            SWSS_LOG_NOTICE("Next hop %s on %s already exists",
                        nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
            return true;
        }
        SWSS_LOG_ERROR("Failed to create next hop %s on %s, rv:%d",
                       nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str(), status);
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_NEXT_HOP, status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    SWSS_LOG_NOTICE("Created next hop %s on %s",
                    nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
    if (m_neighborToResolve.find(nexthop) != m_neighborToResolve.end())
    {
        clearResolvedNeighborEntry(nexthop);
        m_neighborToResolve.erase(nexthop);
        SWSS_LOG_INFO("Resolved neighbor for %s", nexthop.to_string().c_str());
    }

    NextHopEntry next_hop_entry;
    next_hop_entry.next_hop_id = next_hop_id;
    next_hop_entry.ref_count = 0;
    next_hop_entry.nh_flags = 0;
    m_syncdNextHops[nexthop] = next_hop_entry;

    m_intfsOrch->increaseRouterIntfsRefCount(nh.alias);

    if (nexthop.isMplsNextHop())
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_MPLS_NEXTHOP);
    }
    else
    {
        if (nexthop.ip_address.isV4())
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEXTHOP);
        }
        else
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEXTHOP);
        }
    }

    gFgNhgOrch->validNextHopInNextHopGroup(nexthop);

    /* Sync skipped group member(s); gNhgOrch may be null in unit tests. */
    if (gNhgOrch && !gNhgOrch->validateNextHop(nexthop))
    {
        SWSS_LOG_WARN("Failed to validate next hop %s in next hop group(s)",
                      nexthop.to_string().c_str());
    }

    // For nexthop with incoming port which has down oper status, NHFLAGS_IFDOWN
    // flag should be set on it.
    // This scenario may happen under race condition where buffered neighbor event
    // is processed after incoming port is down.
    if (p.m_oper_status == SAI_PORT_OPER_STATUS_DOWN)
    {
        if (setNextHopFlag(nexthop, NHFLAGS_IFDOWN) == false)
        {
            SWSS_LOG_WARN("Failed to set NHFLAGS_IFDOWN on nexthop %s for interface %s",
                nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
        }
    }
    return true;
}

bool NeighOrch::processBulkAddNextHop(NeighborContext& ctx)
{
    SWSS_LOG_ENTER();

    const NextHopKey nh = ctx.neighborEntry;

    Port p;
    if (!gPortsOrch->getPort(nh.alias, p))
    {
        SWSS_LOG_ERROR("Neighbor %s seen on port %s which doesn't exist",
                        nh.ip_address.to_string().c_str(), nh.alias.c_str());
        return false;
    }
    if (p.m_type == Port::SUBPORT)
    {
        if (!gPortsOrch->getPort(p.m_parent_port_id, p))
        {
            SWSS_LOG_ERROR("Neighbor %s seen on sub interface %s whose parent port doesn't exist",
                            nh.ip_address.to_string().c_str(), nh.alias.c_str());
            return false;
        }
    }

    NextHopKey nexthop(nh);
    if (ctx.next_hop_id == SAI_NULL_OBJECT_ID)
    {
        sai_status_t bulker_status = gNextHopBulker.create_status(ctx.next_hop_id);
        if (bulker_status == SAI_STATUS_ITEM_ALREADY_EXISTS)
        {
            SWSS_LOG_NOTICE("Next hop %s on %s already exists",
                        nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
            return true;
        }
        SWSS_LOG_ERROR("Failed to create next hop %s on %s, rv:%d",
                       nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str(), bulker_status);
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_NEXT_HOP, bulker_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    SWSS_LOG_NOTICE("Created next hop %s on %s",
                    nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
    if (m_neighborToResolve.find(nexthop) != m_neighborToResolve.end())
    {
        clearResolvedNeighborEntry(nexthop);
        m_neighborToResolve.erase(nexthop);
        SWSS_LOG_INFO("Resolved neighbor for %s", nexthop.to_string().c_str());
    }

    NextHopEntry next_hop_entry;
    next_hop_entry.next_hop_id = ctx.next_hop_id;
    next_hop_entry.ref_count = 0;
    next_hop_entry.nh_flags = 0;
    m_syncdNextHops[nexthop] = next_hop_entry;

    m_intfsOrch->increaseRouterIntfsRefCount(nh.alias);

    if (nexthop.isMplsNextHop())
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_MPLS_NEXTHOP);
    }
    else
    {
        if (nexthop.ip_address.isV4())
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEXTHOP);
        }
        else
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEXTHOP);
        }
    }

    gFgNhgOrch->validNextHopInNextHopGroup(nexthop);

    /* Sync skipped group member(s); gNhgOrch may be null in unit tests. */
    if (gNhgOrch && !gNhgOrch->validateNextHop(nexthop))
    {
        SWSS_LOG_WARN("Failed to validate next hop %s in next hop group(s)",
                      nexthop.to_string().c_str());
    }

    // For nexthop with incoming port which has down oper status, NHFLAGS_IFDOWN
    // flag should be set on it.
    // This scenario may happen under race condition where buffered neighbor event
    // is processed after incoming port is down.
    if (p.m_oper_status == SAI_PORT_OPER_STATUS_DOWN)
    {
        if (setNextHopFlag(nexthop, NHFLAGS_IFDOWN) == false)
        {
            SWSS_LOG_WARN("Failed to set NHFLAGS_IFDOWN on nexthop %s for interface %s",
                nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
        }
    }
    return true;
}

bool NeighOrch::setNextHopFlag(const NextHopKey &nexthop, const uint32_t nh_flag)
{
    SWSS_LOG_ENTER();

    auto nhop = m_syncdNextHops.find(nexthop);
    bool rc = false;

    SWSS_LOG_INFO("setNextHopFlag on %s seen on port %s ",
                    nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
    assert(nhop != m_syncdNextHops.end());

    if (nhop->second.nh_flags & nh_flag)
    {
        return true;
    }

    nhop->second.nh_flags |= nh_flag;
    uint32_t count;
    switch (nh_flag)
    {
        case NHFLAGS_IFDOWN:
            rc = gRouteOrch->invalidnexthopinNextHopGroup(nexthop, count);
            rc &= gNhgOrch->invalidateNextHop(nexthop);
            break;
        default:
            assert(0);
            break;
    }

    return rc;
}

bool NeighOrch::clearNextHopFlag(const NextHopKey &nexthop, const uint32_t nh_flag)
{
    SWSS_LOG_ENTER();

    auto nhop = m_syncdNextHops.find(nexthop);
    bool rc = false;

    assert(nhop != m_syncdNextHops.end());

    if (!(nhop->second.nh_flags & nh_flag))
    {
        return true;
    }

    nhop->second.nh_flags &= ~nh_flag;
    uint32_t count;
    SWSS_LOG_INFO("clearnexthop on %s seen on port %s ",
                        nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
    switch (nh_flag)
    {
        case NHFLAGS_IFDOWN:
            rc = gRouteOrch->validnexthopinNextHopGroup(nexthop, count);
            rc &= gNhgOrch->validateNextHop(nexthop);
            break;
        default:
            assert(0);
            break;
    }

    return rc;
}

bool NeighOrch::isNextHopFlagSet(const NextHopKey &nexthop, const uint32_t nh_flag)
{
    SWSS_LOG_ENTER();

    auto nhop = m_syncdNextHops.find(nexthop);

    if (nhop == m_syncdNextHops.end())
    {
        return false;
    }

    if (nhop->second.nh_flags & nh_flag)
    {
        return true;
    }

    return false;
}

bool NeighOrch::ifChangeInformNextHop(const string &alias, bool if_up)
{
    SWSS_LOG_ENTER();
    bool rc = true;

    for (auto nhop = m_syncdNextHops.begin(); nhop != m_syncdNextHops.end(); ++nhop)
    {
        if (nhop->first.alias != alias)
        {
            continue;
        }

        if (if_up)
        {
            rc = clearNextHopFlag(nhop->first, NHFLAGS_IFDOWN);
        }
        else
        {
            rc = setNextHopFlag(nhop->first, NHFLAGS_IFDOWN);
        }

        if (rc == true)
        {
            continue;
        }
        else
        {
            break;
        }
    }

    return rc;
}

void NeighOrch::updateNextHop(const BfdUpdate& update)
{
    SWSS_LOG_ENTER();
    bool rc = true;

    auto key = update.peer;
    sai_bfd_session_state_t state = update.state;

    size_t found_vrf = key.find(state_db_key_delimiter);
    if (found_vrf == string::npos)
    {
        SWSS_LOG_INFO("Failed to parse key %s, no vrf is given", key.c_str());
        return;
    }

    size_t found_ifname = key.find(state_db_key_delimiter, found_vrf + 1);
    if (found_ifname == string::npos)
    {
        SWSS_LOG_INFO("Failed to parse key %s, no ifname is given", key.c_str());
        return;
    }

    string vrf_name = key.substr(0, found_vrf);
    string alias = key.substr(found_vrf + 1, found_ifname - found_vrf - 1);
    IpAddress peer_address(key.substr(found_ifname + 1));

    if (alias != "default" || vrf_name != "default")
    {
        return;
    }

    for (auto nhop = m_syncdNextHops.begin(); nhop != m_syncdNextHops.end(); ++nhop)
    {
        if (nhop->first.ip_address != peer_address)
        {
            continue;
        }

        if (state == SAI_BFD_SESSION_STATE_UP)
        {
            SWSS_LOG_INFO("updateNextHop get BFD session UP event, key %s", key.c_str());
            rc = clearNextHopFlag(nhop->first, NHFLAGS_IFDOWN);
        }
        else
        {
            SWSS_LOG_INFO("updateNextHop get BFD session DOWN event, key %s", key.c_str());
            rc = setNextHopFlag(nhop->first, NHFLAGS_IFDOWN);
        }

        if (!rc)
        {
            break;
        }
    }
}

bool NeighOrch::removeNextHop(const IpAddress &ipAddress, const string &alias)
{
    SWSS_LOG_ENTER();

    NextHopKey nexthop = { ipAddress, alias };
    if(m_intfsOrch->isRemoteSystemPortIntf(alias))
    {
        //For remote system ports kernel nexthops are always on inband. Change the key
        Port inbp;
        gPortsOrch->getInbandPort(inbp);
        assert(inbp.m_alias.length());

        nexthop.alias = inbp.m_alias;
    }

    assert(hasNextHop(nexthop));

    gFgNhgOrch->invalidNextHopInNextHopGroup(nexthop);

    if (m_syncdNextHops[nexthop].ref_count > 0)
    {
        SWSS_LOG_ERROR("Failed to remove still referenced next hop %s on %s",
                       ipAddress.to_string().c_str(), alias.c_str());
        return false;
    }

    m_syncdNextHops.erase(nexthop);
    m_intfsOrch->decreaseRouterIntfsRefCount(alias);
    return true;
}

bool NeighOrch::removeMplsNextHop(const NextHopKey& nh)
{
    SWSS_LOG_ENTER();

    NextHopKey nexthop(nh);
    if (m_intfsOrch->isRemoteSystemPortIntf(nexthop.alias))
    {
        //For remote system ports kernel nexthops are always on inband. Change the key
        Port inbp;
        gPortsOrch->getInbandPort(inbp);
        assert(inbp.m_alias.length());

        nexthop.alias = inbp.m_alias;
    }

    assert(hasNextHop(nexthop));

    SWSS_LOG_INFO("Removing next hop %s", nexthop.to_string().c_str());

    gFgNhgOrch->invalidNextHopInNextHopGroup(nexthop);

    if (m_syncdNextHops[nexthop].ref_count > 0)
    {
        SWSS_LOG_ERROR("Failed to remove still referenced next hop %s",
                       nexthop.to_string().c_str());
        return false;
    }

    sai_object_id_t next_hop_id = m_syncdNextHops[nexthop].next_hop_id;
    sai_status_t status = sai_next_hop_api->remove_next_hop(next_hop_id);

    /*
     * If the next hop removal fails and not because the next hop doesn't
     * exist, return false.
     */
    if (status != SAI_STATUS_SUCCESS)
    {
        /* When next hop is not found, we continue to remove neighbor entry. */
        if (status == SAI_STATUS_ITEM_NOT_FOUND)
        {
            SWSS_LOG_ERROR("Failed to locate next hop %s, rv:%d",
                           nexthop.to_string().c_str(), status);
        }
        else
        {
            SWSS_LOG_ERROR("Failed to remove next hop %s, rv:%d",
                           nexthop.to_string().c_str(), status);
            task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEXT_HOP, status);
            if (handle_status != task_success)
            {
                return parseHandleSaiStatusFailure(handle_status);
            }
        }
    }
    /* If we successfully removed the next hop, decrement the ref counters. */
    else if (status == SAI_STATUS_SUCCESS)
    {
        if (nexthop.isMplsNextHop())
        {
            gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_MPLS_NEXTHOP);
        }
    }

    m_syncdNextHops.erase(nexthop);
    m_intfsOrch->decreaseRouterIntfsRefCount(nexthop.alias);
    return true;
}

bool NeighOrch::removeOverlayNextHop(const NextHopKey &nexthop)
{
    SWSS_LOG_ENTER();

    assert(hasNextHop(nexthop));

    if (m_syncdNextHops[nexthop].ref_count > 0)
    {
        SWSS_LOG_ERROR("Failed to remove still referenced next hop %s on %s",
                   nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
        return false;
    }

    m_syncdNextHops.erase(nexthop);
    return true;
}

sai_object_id_t NeighOrch::getLocalNextHopId(const NextHopKey& nexthop)
{
    if (m_syncdNextHops.find(nexthop) == m_syncdNextHops.end())
    {
        return SAI_NULL_OBJECT_ID;
    }

    return m_syncdNextHops[nexthop].next_hop_id;
}

sai_object_id_t NeighOrch::getNextHopId(const NextHopKey &nexthop)
{
    assert(hasNextHop(nexthop));

    /*
     * The nexthop id could be varying depending on the use-case
     * For e.g, a route could have a direct neighbor but may require
     * to be tx via tunnel nexthop
     */
    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    sai_object_id_t nhid = mux_orch->getNextHopId(nexthop);
    if (nhid != SAI_NULL_OBJECT_ID)
    {
        return nhid;
    }
    return m_syncdNextHops[nexthop].next_hop_id;
}

int NeighOrch::getNextHopRefCount(const NextHopKey &nexthop)
{
    assert(hasNextHop(nexthop));
    return m_syncdNextHops[nexthop].ref_count;
}

void NeighOrch::increaseNextHopRefCount(const NextHopKey &nexthop, uint32_t count)
{
    assert(hasNextHop(nexthop));
    if (m_syncdNextHops.find(nexthop) != m_syncdNextHops.end())
    {
        m_syncdNextHops[nexthop].ref_count += count;
    }
}

void NeighOrch::decreaseNextHopRefCount(const NextHopKey &nexthop, uint32_t count)
{
    assert(hasNextHop(nexthop));
    if (m_syncdNextHops.find(nexthop) != m_syncdNextHops.end())
    {
        if ((m_syncdNextHops[nexthop].ref_count - (int)count) < 0)
        {
            SWSS_LOG_ERROR("Ref count cannot be negative for next_hop_id: 0x%" PRIx64 " with ip: %s and alias: %s",
                   m_syncdNextHops[nexthop].next_hop_id, nexthop.ip_address.to_string().c_str(), nexthop.alias.c_str());
            // Reset refcount to 0 to match expected value
            m_syncdNextHops[nexthop].ref_count = 0;
            return;
        }
        m_syncdNextHops[nexthop].ref_count -= count;
    }
}

bool NeighOrch::getNeighborEntry(const NextHopKey &nexthop, NeighborEntry &neighborEntry, MacAddress &macAddress)
{
    Port inbp;
    string nbr_alias;
    if (!hasNextHop(nexthop))
    {
        return false;
    }
    if ((m_intfsOrch->isRemoteSystemPortIntf(nexthop.alias)) ||
        (gPortsOrch->isInbandPort(nexthop.alias)))
    {
        gPortsOrch->getInbandPort(inbp);
        assert(inbp.m_alias.length());
    }

    for (const auto &entry : m_syncdNeighbors)
    {
        if (entry.first.ip_address == nexthop.ip_address)
        {
           if (m_intfsOrch->isRemoteSystemPortIntf(entry.first.alias))
           {
               //For remote system ports, nexthops are always on inband.
               nbr_alias = inbp.m_alias;
           }
           else
           {
               nbr_alias = entry.first.alias;
           }
           if (nbr_alias == nexthop.alias)
           {
              neighborEntry = entry.first;
              macAddress = entry.second.mac;
              return true;
           }
        }
    }

    return false;
}

bool NeighOrch::getNeighborEntry(const IpAddress &ipAddress, NeighborEntry &neighborEntry, MacAddress &macAddress)
{
    string alias = m_intfsOrch->getRouterIntfsAlias(ipAddress);
    if (alias.empty())
    {
        return false;
    }

    NextHopKey nexthop(ipAddress, alias);
    return getNeighborEntry(nexthop, neighborEntry, macAddress);
}

bool NeighOrch::getNeighborEntry(const IpAddress &ipAddress, string vrf_name, NeighborEntry &neighborEntry, MacAddress &macAddress)
{
    string alias = m_intfsOrch->getRouterIntfsAlias(ipAddress, vrf_name);
    if (alias.empty())
    {
        return false;
    }

    NextHopKey nexthop(ipAddress, alias);
    return getNeighborEntry(nexthop, neighborEntry, macAddress);
}

void NeighOrch::doTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    if (!gPortsOrch->allPortsReady())
    {
        return;
    }

    string table_name = consumer.getTableName();
    if(table_name == CHASSIS_APP_SYSTEM_NEIGH_TABLE_NAME)
    {
        doVoqSystemNeighTask(consumer);
        return;
    }

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple t = it->second;

        string key = kfvKey(t);
        string op = kfvOp(t);

        size_t found = key.find(':');
        if (found == string::npos)
        {
            SWSS_LOG_ERROR("Failed to parse key %s", key.c_str());
            it = consumer.m_toSync.erase(it);
            continue;
        }

        string alias = key.substr(0, found);

        if (alias == "eth0" || alias == "lo" || alias == "docker0" || alias == "usb0"
            || ((op == SET_COMMAND) && m_intfsOrch->isInbandIntfInMgmtVrf(alias)))
        {
            it = consumer.m_toSync.erase(it);
            continue;
        }

        if(gPortsOrch->isInbandPort(alias))
        {
            Port ibport;
            gPortsOrch->getInbandPort(ibport);
            if(ibport.m_type != Port::VLAN)
            {
                //For "port" type Inband, the neighbors are only remote neighbors.
                //Hence, this is the neigh learned due to the kernel entry added on
                //Inband interface for the remote system port neighbors. Skip
                it = consumer.m_toSync.erase(it);
                continue;
            }
            //For "vlan" type inband, may identify the remote neighbors and skip
        }

        IpAddress ip_address(key.substr(found+1));

        NeighborEntry neighbor_entry = { ip_address, alias };

        NeighborContext ctx = NeighborContext(neighbor_entry);

        if (op == SET_COMMAND)
        {
            Port p;
            if (!gPortsOrch->getPort(alias, p))
            {
                SWSS_LOG_INFO("Port %s doesn't exist", alias.c_str());
                it++;
                continue;
            }

            if (!p.m_rif_id)
            {
                SWSS_LOG_INFO("Router interface doesn't exist on %s", alias.c_str());
                it++;
                continue;
            }

            MacAddress mac_address;
            for (auto i = kfvFieldsValues(t).begin();
                 i  != kfvFieldsValues(t).end(); i++)
            {
                if (fvField(*i) == "neigh")
                    mac_address = MacAddress(fvValue(*i));
            }

            ctx.mac = mac_address;

            bool nbr_not_found = (m_syncdNeighbors.find(neighbor_entry) == m_syncdNeighbors.end());
            if (nbr_not_found || m_syncdNeighbors[neighbor_entry].mac != mac_address)
            {
                if (!mac_address)
                {
                    if (nbr_not_found)
                    {
                        // only for unresolvable neighbors that are new
                        if (addZeroMacTunnelRoute(neighbor_entry, mac_address))
                        {
                            it = consumer.m_toSync.erase(it);
                        }
                        else
                        {
                            it++;
                            continue;
                        }
                    }
                    else
                    {
                        /*
                         * For neighbors that were previously resolvable but are now unresolvable,
                         * we expect such neighbor entries to be deleted prior to a zero MAC update
                         * arriving for that same neighbor.
                         */
                        it = consumer.m_toSync.erase(it);
                    }
                }
                else if (addNeighbor(ctx))
                {
                    clearNeighborRefresh(neighbor_entry);
                    it = consumer.m_toSync.erase(it);
                }
                else
                {
                    it++;
                    continue;
                }
            }
            else
            {
                /* Duplicate entry */
                if (m_tunnelMacNeighbors.count(neighbor_entry) &&
                    !isMacBehindTunnel(neighbor_entry.alias, mac_address))
                {
                    /* Kept out of the SAI while its MAC was behind a tunnel */
                    if (!addNeighbor(ctx))
                    {
                        it++;
                        continue;
                    }
                }
                clearNeighborRefresh(neighbor_entry);
                it = consumer.m_toSync.erase(it);
            }

            /* Remove remaining DEL operation in m_toSync for the same neighbor.
             * Since DEL operation is supposed to be executed before SET for the same neighbor
             * A remaining DEL after the SET operation means the DEL operation failed previously and should not be executed anymore
             */
            auto rit = make_reverse_iterator(it);
            while (rit != consumer.m_toSync.rend() && rit->first == key && kfvOp(rit->second) == DEL_COMMAND)
            {
                consumer.m_toSync.erase(next(rit).base());
                SWSS_LOG_NOTICE("Removed pending neighbor DEL operation for %s after SET operation", key.c_str());
            }
        }
        else if (op == DEL_COMMAND)
        {
            if (m_syncdNeighbors.find(neighbor_entry) != m_syncdNeighbors.end())
            {
                if (removeNeighbor(ctx))
                {
                    it = consumer.m_toSync.erase(it);
                }
                else
                {
                    it++;
                }
            }
            else
                /* Cannot locate the neighbor */
                it = consumer.m_toSync.erase(it);
        }
        else
        {
            SWSS_LOG_ERROR("Unknown operation type %s", op.c_str());
            it = consumer.m_toSync.erase(it);
        }
    }
}

/* Gets all neighbor entries tied to a given mux port */
void NeighOrch::getMuxNeighborsForPort(string port_name, NeighborTable& m_neighbors)
{
    SWSS_LOG_INFO("Getting mux neighbors on %s", port_name.c_str());

    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    string mux_port_name;
    for (const auto &entry : m_syncdNeighbors)
    {
        // Check if mux port exists for given neighbor entry
        mux_port_name = "";
        if (!mux_orch->getMuxPort(entry.second.mac, entry.first.alias, mux_port_name) || mux_port_name.empty())
        {
            continue;
        }

        // Add to m_neighbors if entry found
        if (mux_port_name == port_name)
        {
            m_neighbors.insert(entry);
        }
    }
}

bool NeighOrch::addPrefixRouteForNeighbor(const IpAddress& ip_address, string& alias,
                                           sai_object_id_t next_hop_id, bool is_active)
{
    SWSS_LOG_ENTER();

    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    sai_status_t status;
    sai_object_id_t port_vrf_id = gVirtualRouterId;

    Port port;
    if (gPortsOrch->getPort(alias, port))
    {
        port_vrf_id = port.m_vr_id;
    }
    else
    {
        SWSS_LOG_ERROR("Port does not exist for %s!", alias.c_str());
        return false;
    }

    sai_route_entry_t route_entry;
    route_entry.vr_id = port_vrf_id;
    route_entry.switch_id = gSwitchId;
    IpPrefix ipNeighPfx = ip_address.to_string();
    copy(route_entry.destination, ipNeighPfx);
    subnet(route_entry.destination, route_entry.destination);

    sai_attribute_t rt_attr;
    vector<sai_attribute_t> rt_attrs;

    // neighbors in mux standby state has DROP action
    rt_attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    if (is_active)
    {
        rt_attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
    }
    else
    {
        rt_attr.value.s32 = SAI_PACKET_ACTION_DROP;
    }

    rt_attrs.push_back(rt_attr);

    rt_attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    rt_attr.value.oid = next_hop_id;
    rt_attrs.push_back(rt_attr);

    // if standalone mux route for this neighbor is created, then
    // set the new attributes
    if (mux_orch->isStandaloneTunnelRouteInstalled(ip_address))
    {
        for (auto& route_attr : rt_attrs)
        {
            status = sai_route_api->set_route_entry_attribute(&route_entry, &route_attr);
            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to set mux neigh route for %s with next_hop_id as 0x%" PRIx64 " rv:%d",
                        ip_address.to_string().c_str(), next_hop_id, status);
                return false;
            }
        }
    }
    else
    {
        status = sai_route_api->create_route_entry(&route_entry, (uint32_t)rt_attrs.size(), rt_attrs.data());
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to add mux neigh route for %s with next_hop_id as 0x%" PRIx64 ".",
                    ip_address.to_string().c_str(), next_hop_id);
            return false;
        }
        else
        {
            SWSS_LOG_INFO("Successfully added mux neigh route for %s with next_hop_id as 0x%" PRIx64 ".",
                    ip_address.to_string().c_str(), next_hop_id);
        }
        if (ipNeighPfx.isV4())
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_ROUTE);
        }
        else
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_ROUTE);
        }
    }

    return true;
}

bool NeighOrch::removePrefixRouteForNeighbor(const IpAddress& ip_address, sai_object_id_t vrf_id)
{
    SWSS_LOG_ENTER();

    IpPrefix ipNeighPfx = ip_address.to_string();
    sai_route_entry_t route_entry;
    route_entry.vr_id = vrf_id;
    route_entry.switch_id = gSwitchId;
    copy(route_entry.destination, ipNeighPfx);
    subnet(route_entry.destination, route_entry.destination);

    sai_status_t status = sai_route_api->remove_route_entry(&route_entry);
    if (status == SAI_STATUS_ITEM_NOT_FOUND)
    {
        SWSS_LOG_NOTICE("Mux neigh route for %s already removed.", ip_address.to_string().c_str());
        return true;
    }
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to delete mux neigh route for %s, rv:%d",
                       ip_address.to_string().c_str(), status);
        return false;
    }

    SWSS_LOG_INFO("Successfully deleted mux neigh route for %s.", ip_address.to_string().c_str());

    if (ipNeighPfx.isV4())
    {
        gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_ROUTE);
    }
    else
    {
        gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_ROUTE);
    }

    return true;
}

bool NeighOrch::addNeighbor(NeighborContext& ctx)
{
    SWSS_LOG_ENTER();

    sai_status_t status;
    auto& object_statuses = ctx.object_statuses;

    const MacAddress &macAddress = ctx.mac;
    const NeighborEntry neighborEntry = ctx.neighborEntry;
    IpAddress ip_address = neighborEntry.ip_address;
    string alias = neighborEntry.alias;
    bool bulk_op = ctx.bulk_op;

    sai_object_id_t rif_id = m_intfsOrch->getRouterIntfsId(alias);
    if (rif_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_INFO("Failed to get rif_id for %s", alias.c_str());
        return false;
    }

    sai_neighbor_entry_t neighbor_entry;
    neighbor_entry.rif_id = rif_id;
    neighbor_entry.switch_id = gSwitchId;
    copy(neighbor_entry.ip_address, ip_address);

    vector<sai_attribute_t> neighbor_attrs;
    sai_attribute_t neighbor_attr;

    neighbor_attr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
    memcpy(neighbor_attr.value.mac, macAddress.getMac(), 6);
    neighbor_attrs.push_back(neighbor_attr);

    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    bool no_host_route = false;
    bool prefix_route = false;
    bool is_nbr_active = true;

    if ((ip_address.getAddrScope() == IpAddress::LINK_SCOPE) && (ip_address.isV4()))
    {
        /* Check if this prefix is a configured ip, if not allow */
        IpPrefix ipll_prefix(ip_address.getV4Addr(), 16);
        if (!m_intfsOrch->isPrefixSubnet (ipll_prefix, alias))
        {
            no_host_route = true;
        }
    }

    // Only set no_host_route if the capability is supported
    if (isNoHostRouteSupported())
    {
        // muxport neighbors are programmed with no-host-route and
        // a full prefix route entry pointing to the neighbor nh is added
        if (mux_orch && mux_orch->isMuxPortPrefixNbr(ip_address, macAddress, alias))
        {
            no_host_route = true;
            prefix_route = true;
        }
    }

    // Check if neighbor is active (only relevant for MUX neighbors)
    if (mux_orch)
    {
        is_nbr_active = mux_orch->isNeighborActive(ip_address, macAddress, alias);
    }

    if (no_host_route)
    {
        neighbor_attr.id = SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE;
        neighbor_attr.value.booldata = 1;
        neighbor_attrs.push_back(neighbor_attr);
    }

    PortsOrch* ports_orch = gDirectory.get<PortsOrch*>();
    auto vlan_ports = ports_orch->getAllVlans();

    bool is_alias_vlan = false;
    bool mac_on_tunnel = false;

    for (auto vlan_port: vlan_ports)
    {
        if (vlan_port == alias)
        {
            is_alias_vlan = true;
            continue;
        }
        NeighborEntry temp_entry = { ip_address, vlan_port };
        if (m_syncdNeighbors.find(temp_entry) != m_syncdNeighbors.end())
        {
            // Neighbor already exists on another VLAN. If they belong to the same VRF, delete the old neighbor
            Port existing_vlan, new_vlan;
            if (!gPortsOrch->getPort(vlan_port, new_vlan))
            {
                SWSS_LOG_ERROR("Failed to get port for %s", vlan_port.c_str());
                return false;
            }
            if (!gPortsOrch->getPort(alias, existing_vlan))
            {
                SWSS_LOG_ERROR("Failed to get port for %s", alias.c_str());
                return false;
            }
            if (existing_vlan.m_vr_id == new_vlan.m_vr_id)
            {
                std::string vrf_name = gDirectory.get<VRFOrch*>()->getVRFname(existing_vlan.m_vr_id);
                if (vrf_name.empty())
                {
                    SWSS_LOG_NOTICE("Neighbor %s already learned on %s, removing before adding new neighbor", ip_address.to_string().c_str(), vlan_port.c_str());
                }
                else
                {
                    SWSS_LOG_NOTICE("Neighbor %s already learned on %s in VRF %s, removing before adding new neighbor", ip_address.to_string().c_str(), vlan_port.c_str(), vrf_name.c_str());
                }

                NeighborContext removeContext = NeighborContext(temp_entry);
                if (!removeNeighbor(removeContext))
                {
                    SWSS_LOG_ERROR("Failed to remove neighbor %s on %s", ip_address.to_string().c_str(), vlan_port.c_str());
                    return false;
                }
            }
        }
    }

    bool hw_config = isHwConfigured(neighborEntry);
    bool was_prefix_route = isPrefixNeighbor(neighborEntry);
    /*
     * Prefix-route mode programs neighbors with NO_HOST_ROUTE and controls
     * active/standby forwarding through the explicit host prefix route.  Keep
     * the neighbor programmed in both states so state transitions can update
     * the prefix route between local and tunnel nexthops.
     */
    bool nbr_add_ready = (prefix_route || is_nbr_active);

    if (gMySwitchType == "voq")
    {
        if (!addVoqEncapIndex(alias, ip_address, neighbor_attrs))
        {
            return false;
        }
    }

    if (is_alias_vlan)
    {
        Port vlanPort;
        if (!m_portsOrch->getPort(alias, vlanPort))
        {
            SWSS_LOG_ERROR("Get Port from port alias(%s) failed!", alias.c_str());
            return false;
        }
        if (vlanPort.m_vlan_info.vlan_oid == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ERROR("Get vlan oid from port alias(%s) failed!", alias.c_str());
            return false;
        }

        FdbEntry entry;

        entry.mac = macAddress;
        entry.bv_id = vlanPort.m_vlan_info.vlan_oid;

        mac_on_tunnel = m_fdbOrch->is_fdb_programmed_to_vxlan_tunnel(entry);
        if (!hw_config && hasTunnelHostRoute(vlanPort, ip_address))
        {
            /* A host route over a vxlan tunnel carries the host, just save neighbor info */
            SWSS_LOG_NOTICE("Neighbor %s has a host route over a vxlan tunnel, skip hw programming!",
                            ip_address.to_string().c_str());
            setNeighbor(neighborEntry, { macAddress, hw_config, 0, prefix_route });
            if (!hw_config)
            {
                m_tunnelMacNeighbors.insert(neighborEntry);
            }
            return true;
        }
    }

    if (!hw_config && nbr_add_ready)
    {
        // prefix-route neighbors do not use bulk_op
        if (bulk_op)
        {
            SWSS_LOG_INFO("Adding neighbor entry %s on %s to bulker.", ip_address.to_string().c_str(), alias.c_str());
            object_statuses.emplace_back();
            gNeighBulker.create_entry(&object_statuses.back(), &neighbor_entry, (uint32_t)neighbor_attrs.size(), neighbor_attrs.data());
            addNextHop(ctx);
            return true;
        }

        status = sai_neighbor_api->create_neighbor_entry(&neighbor_entry,
                                   (uint32_t)neighbor_attrs.size(), neighbor_attrs.data());
        if (status != SAI_STATUS_SUCCESS)
        {
            if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
            {
                SWSS_LOG_ERROR("Entry exists: neighbor %s on %s, rv:%d",
                           macAddress.to_string().c_str(), alias.c_str(), status);
                /* Returning True so as to skip retry */
                return true;
            }
            else if (mac_on_tunnel && !isSaiStatusResourceFull(status))
            {
                /*
                 * This SAI has no next hop to a MAC behind a tunnel. Keep the
                 * neighbor in software, as for an L3 VNI VLAN; the next FDB
                 * update of its MAC retries it.
                 */
                SWSS_LOG_WARN("Neighbor %s on %s not programmed, mac %s is behind a vxlan tunnel, rv:%d",
                              ip_address.to_string().c_str(), alias.c_str(),
                              macAddress.to_string().c_str(), status);
                setNeighbor(neighborEntry, { macAddress, false, 0, prefix_route });
                m_tunnelMacNeighbors.insert(neighborEntry);
                return true;
            }
            else
            {
                SWSS_LOG_ERROR("Failed to create neighbor %s on %s, rv:%d",
                           macAddress.to_string().c_str(), alias.c_str(), status);
                task_process_status handle_status = handleSaiCreateStatus(SAI_API_NEIGHBOR, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }
        SWSS_LOG_NOTICE("Created neighbor ip %s, %s on %s", ip_address.to_string().c_str(),
                macAddress.to_string().c_str(), alias.c_str());
        m_intfsOrch->increaseRouterIntfsRefCount(alias);

        if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
        }
        else
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
        }

        auto nhKey = NextHopKey(ip_address, alias);

        // On-demand creation (gate on): a resolved non-prefix neighbor does not
        // get its own next hop here. The next hop is built the first time a
        // route or group references it (ensureNextHop/ensureLocalNextHop). Still
        // clear the pending ARP-resolution request that addNextHop() would have
        // cleared. prefix_route neighbors always create eagerly (the prefix
        // route below needs the next-hop id). FgNhgOrch notification and the
        // BFD down-flag replay happen when the next hop is actually created.
        if (m_delayedNextHopCreation && !prefix_route)
        {
            if (m_neighborToResolve.find(nhKey) != m_neighborToResolve.end())
            {
                clearResolvedNeighborEntry(nhKey);
                m_neighborToResolve.erase(nhKey);
                SWSS_LOG_INFO("Resolved neighbor %s; next hop deferred (on-demand)",
                              nhKey.to_string().c_str());
            }
        }
        else if (!addNextHop(ctx))
        {
            status = sai_neighbor_api->remove_neighbor_entry(&neighbor_entry);
            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to remove neighbor %s on %s, rv:%d",
                               macAddress.to_string().c_str(), alias.c_str(), status);
                task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEIGHBOR, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
            m_intfsOrch->decreaseRouterIntfsRefCount(alias);

            if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
            }
            else
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
            }

            return false;
        }

        // full prefix route pointing to neighbor nh
        if (prefix_route)
        {
            sai_object_id_t next_hop_id = m_syncdNextHops[nhKey].next_hop_id;
            if (!addPrefixRouteForNeighbor(ip_address, alias, next_hop_id, is_nbr_active))
            {
                return false;
            }
        }

        hw_config = true;
    }
    else if (isHwConfigured(neighborEntry))
    {
        for (auto itr : neighbor_attrs)
        {
            status = sai_neighbor_api->set_neighbor_entry_attribute(&neighbor_entry, &itr);
            if (status != SAI_STATUS_SUCCESS && mac_on_tunnel &&
                itr.id == SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS && !isSaiStatusResourceFull(status))
            {
                /*
                 * This SAI has no next hop to a MAC behind a tunnel: take the
                 * neighbor out and keep it in software, as a refused create does.
                 */
                SWSS_LOG_WARN("Neighbor %s on %s not moved to mac %s behind a vxlan tunnel, rv:%d",
                              ip_address.to_string().c_str(), alias.c_str(),
                              macAddress.to_string().c_str(), status);
                if (!disableNeighbor(neighborEntry) || isHwConfigured(neighborEntry))
                {
                    /*
                     * Still referenced by a route. The old MAC stays cached, so the
                     * next update from the kernel is not a duplicate and tries again.
                     */
                    SWSS_LOG_ERROR("Neighbor %s on %s keeps its old mac, it is still referenced",
                                   ip_address.to_string().c_str(), alias.c_str());
                    return true;
                }
                setNeighbor(neighborEntry, { macAddress, false, 0, prefix_route });
                m_tunnelMacNeighbors.insert(neighborEntry);
                return true;
            }
            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to update neighbor %s on %s, attr.id=0x%x, rv:%d",
                               macAddress.to_string().c_str(), alias.c_str(), itr.id, status);
                task_process_status handle_status = handleSaiSetStatus(SAI_API_NEIGHBOR, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }
        SWSS_LOG_NOTICE("Updated neighbor %s on %s", macAddress.to_string().c_str(), alias.c_str());

        /*
         * NO_HOST_ROUTE and the explicit prefix route are a single state: the
         * suppressed host route must always be replaced by a real route object.
         * An already programmed neighbor that becomes a prefix-route neighbor
         * has to get its prefix route created here as well, otherwise the
         * neighbor is recorded as a prefix neighbor while no route exists in
         * hardware and every later mux state transition fails on it.
         */
        if (prefix_route && !was_prefix_route)
        {
            auto nhKey = NextHopKey(ip_address, alias);
            auto nh_it = m_syncdNextHops.find(nhKey);

            if (nh_it == m_syncdNextHops.end())
            {
                SWSS_LOG_ERROR("Next hop for neighbor %s on %s does not exist",
                               ip_address.to_string().c_str(), alias.c_str());
                return false;
            }
            else if(!addPrefixRouteForNeighbor(ip_address, alias, nh_it->second.next_hop_id, is_nbr_active))
            {
                SWSS_LOG_ERROR("Failed to add prefix route for neighbor %s on %s",
                               ip_address.to_string().c_str(), alias.c_str());
                return false;
            }
        }
        else if (!prefix_route && was_prefix_route)
        {
            sai_object_id_t port_vrf_id = gVirtualRouterId;
            Port port;

            if (m_portsOrch->getPort(alias, port))
            {
                port_vrf_id = port.m_vr_id;
            }

            /* Remove the prefix route before unsuppressing the host route, so the
             * prefix never owns both and a failed delete leaves hardware matching
             * the prefix_route still recorded in the cache. */
            if (!removePrefixRouteForNeighbor(ip_address, port_vrf_id))
            {
                SWSS_LOG_ERROR("Failed to remove prefix route for neighbor %s on %s",
                               ip_address.to_string().c_str(), alias.c_str());
                return false;
            }

            /* neighbor_attrs only ever carries NO_HOST_ROUTE=1, so the set loop above
             * cannot undo the suppression and the address would be left unreachable. */
            if (!no_host_route)
            {
                neighbor_attr.id = SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE;
                neighbor_attr.value.booldata = 0;
                status = sai_neighbor_api->set_neighbor_entry_attribute(&neighbor_entry, &neighbor_attr);
                if (status != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to clear NO_HOST_ROUTE for neighbor %s on %s, rv:%d",
                                   ip_address.to_string().c_str(), alias.c_str(), status);
                    task_process_status handle_status = handleSaiSetStatus(SAI_API_NEIGHBOR, status);
                    if (handle_status != task_success)
                    {
                        return parseHandleSaiStatusFailure(handle_status);
                    }
                }
            }
        }
    }

    setNeighbor(neighborEntry, { macAddress, hw_config, 0, prefix_route });
    if (hw_config)
    {
        m_tunnelMacNeighbors.erase(neighborEntry);
    }

    NeighborUpdate update = { neighborEntry, macAddress, true };
    notify(SUBJECT_TYPE_NEIGH_CHANGE, static_cast<void *>(&update));

    if(isVoqChassisDbInUse())
    {
        //Sync the neighbor to add to the CHASSIS_APP_DB
        voqSyncAddNeigh(alias, ip_address, macAddress, neighbor_entry);
    }

    return true;
}

bool NeighOrch::removeNeighbor(NeighborContext& ctx, bool disable)
{
    SWSS_LOG_ENTER();

    sai_status_t status;
    auto& object_statuses = ctx.object_statuses;

    const NeighborEntry neighborEntry = ctx.neighborEntry;
    string alias = neighborEntry.alias;
    IpAddress ip_address = neighborEntry.ip_address;
    bool bulk_op = ctx.bulk_op;

    NextHopKey nexthop = { ip_address, alias };
    sai_object_id_t port_vrf_id;
    port_vrf_id = gVirtualRouterId;

    if(m_intfsOrch->isRemoteSystemPortIntf(alias))
    {
        //For remote system ports kernel nexthops are always on inband. Change the key
        Port inbp;
        gPortsOrch->getInbandPort(inbp);
        assert(inbp.m_alias.length());

        nexthop.alias = inbp.m_alias;
    }

    Port port;
    if(gPortsOrch->getPort(alias, port))
    {
        port_vrf_id = port.m_vr_id;
    }
    else
    {
        SWSS_LOG_ERROR("Port does not exist for %s!", alias.c_str());
    }

    auto neighborIt = m_syncdNeighbors.find(neighborEntry);
    if (neighborIt == m_syncdNeighbors.end())
    {
        return true;
    }

    SWSS_LOG_INFO("Try to remove neighbor %s on %s",
                   ip_address.to_string().c_str(), alias.c_str());

    if (m_syncdNextHops.find(nexthop) != m_syncdNextHops.end() && m_syncdNextHops[nexthop].ref_count > 0)
    {
        SWSS_LOG_INFO("Failed to remove still referenced neighbor %s on %s",
                      m_syncdNeighbors[neighborEntry].mac.to_string().c_str(), alias.c_str());
        return false;
    }

    if (isHwConfigured(neighborEntry) && !disable)
    {
        NeighborUpdate update = { neighborEntry, MacAddress(), false };
        notify(SUBJECT_TYPE_NEIGH_CHANGE, static_cast<void *>(&update));
    }

    if (isHwConfigured(neighborEntry))
    {
        sai_object_id_t rif_id = m_intfsOrch->getRouterIntfsId(alias);

        // remove the full prefix route
        if (m_syncdNeighbors[neighborEntry].prefix_route)
        {
            removePrefixRouteForNeighbor(ip_address, port_vrf_id);
        }

        sai_neighbor_entry_t neighbor_entry;
        neighbor_entry.rif_id = rif_id;
        neighbor_entry.switch_id = gSwitchId;
        copy(neighbor_entry.ip_address, ip_address);

        sai_object_id_t next_hop_id = m_syncdNextHops[nexthop].next_hop_id;

        // prefix-route mux neighbors do not use bulk_op
        if (bulk_op)
        {
            object_statuses.emplace_back();
            gNextHopBulker.remove_entry(&ctx.nexthop_status, next_hop_id);
            gNeighBulker.remove_entry(&object_statuses.back(), &neighbor_entry);
            return true;
        }

        status = sai_next_hop_api->remove_next_hop(next_hop_id);
        if (status != SAI_STATUS_SUCCESS)
        {
            /* When next hop is not found, we continue to remove neighbor entry. */
            if (status == SAI_STATUS_ITEM_NOT_FOUND)
            {
                SWSS_LOG_NOTICE("Next hop %s on %s doesn't exist, rv:%d",
                               ip_address.to_string().c_str(), alias.c_str(), status);
            }
            else
            {
                SWSS_LOG_ERROR("Failed to remove next hop %s on %s, rv:%d",
                               ip_address.to_string().c_str(), alias.c_str(), status);
                task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEXT_HOP, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }

        if (status != SAI_STATUS_ITEM_NOT_FOUND)
        {
            if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEXTHOP);
            }
            else
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEXTHOP);
            }
        }

        SWSS_LOG_NOTICE("Removed next hop %s on %s",
                        ip_address.to_string().c_str(), alias.c_str());

        status = sai_neighbor_api->remove_neighbor_entry(&neighbor_entry);
        if (status != SAI_STATUS_SUCCESS)
        {
            if (status == SAI_STATUS_ITEM_NOT_FOUND)
            {
                SWSS_LOG_NOTICE("Neighbor %s on %s already removed, rv:%d",
                        m_syncdNeighbors[neighborEntry].mac.to_string().c_str(), alias.c_str(), status);
            }
            else
            {
                SWSS_LOG_ERROR("Failed to remove neighbor %s on %s, rv:%d",
                        m_syncdNeighbors[neighborEntry].mac.to_string().c_str(), alias.c_str(), status);
                task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEIGHBOR, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }
        else
        {
            if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
            }
            else
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
            }

            removeNextHop(ip_address, alias);
            m_intfsOrch->decreaseRouterIntfsRefCount(alias);
            SWSS_LOG_NOTICE("Removed neighbor %s on %s",
                    m_syncdNeighbors[neighborEntry].mac.to_string().c_str(), alias.c_str());
        }

    }

    /* Do not delete entry from cache if its disable request */
    if (disable)
    {
        m_syncdNeighbors[neighborEntry].hw_configured = false;
        return true;
    }

    eraseNeighbor(neighborEntry);
    m_tunnelMacNeighbors.erase(neighborEntry);
    clearNeighborRefresh(neighborEntry);

    NeighborUpdate update = { neighborEntry, MacAddress(), false };
    notify(SUBJECT_TYPE_NEIGH_CHANGE, static_cast<void *>(&update));

    if(isVoqChassisDbInUse())
    {
        //Sync the neighbor to delete from the CHASSIS_APP_DB
        voqSyncDelNeigh(alias, ip_address);
    }

    return true;
}

/* Process bulk ctx entry and enable the neigbor */
bool NeighOrch::processBulkEnableNeighbor(NeighborContext& ctx)
{
    SWSS_LOG_ENTER();

    const auto& object_statuses = ctx.object_statuses;
    auto it_status = object_statuses.begin();
    sai_status_t status;

    const MacAddress &macAddress = ctx.mac;
    const NeighborEntry neighborEntry = ctx.neighborEntry;
    string alias = neighborEntry.alias;
    IpAddress ip_address = neighborEntry.ip_address;

    if (!ctx.bulk_op)
    {
        SWSS_LOG_INFO("Not a bulk entry for %s on %s", ip_address.to_string().c_str(), alias.c_str());
        return true;
    }

    SWSS_LOG_INFO("Checking neighbor create entry status %s on %s.", ip_address.to_string().c_str(), alias.c_str());

    sai_object_id_t rif_id = m_intfsOrch->getRouterIntfsId(alias);
    if (rif_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_INFO("Failed to get rif_id for %s", alias.c_str());
        return false;
    }

    sai_neighbor_entry_t neighbor_entry;
    neighbor_entry.rif_id = rif_id;
    neighbor_entry.switch_id = gSwitchId;
    copy(neighbor_entry.ip_address, ip_address);

    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    if (mux_orch->isNeighborActive(ip_address, macAddress, alias))
    {
        status = *it_status++;
        if (status != SAI_STATUS_SUCCESS)
        {
            if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
            {
                SWSS_LOG_INFO("Neighbor exists: neighbor %s on %s, skipping: status:%s",
                           macAddress.to_string().c_str(), alias.c_str(), sai_serialize_status(status).c_str());
                return true;
            }
            else
            {
                SWSS_LOG_ERROR("Failed to create neighbor %s on %s, status:%s",
                           macAddress.to_string().c_str(), alias.c_str(), sai_serialize_status(status).c_str());
                task_process_status handle_status = handleSaiCreateStatus(SAI_API_NEIGHBOR, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }

        SWSS_LOG_NOTICE("Created neighbor ip %s, %s on %s", ip_address.to_string().c_str(),
                macAddress.to_string().c_str(), alias.c_str());

        m_intfsOrch->increaseRouterIntfsRefCount(alias);

        if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
        }
        else
        {
            gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
        }

        if (!processBulkAddNextHop(ctx))
        {
            status = sai_neighbor_api->remove_neighbor_entry(&neighbor_entry);
            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to remove neighbor %s on %s, rv:%d",
                               macAddress.to_string().c_str(), alias.c_str(), status);
                task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEIGHBOR, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
            m_intfsOrch->decreaseRouterIntfsRefCount(alias);

            if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
            }
            else
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
            }

            return false;
        }
    }

    setNeighbor(neighborEntry, { macAddress, true });
    m_tunnelMacNeighbors.erase(neighborEntry);

    NeighborUpdate update = { neighborEntry, macAddress, true };
    notify(SUBJECT_TYPE_NEIGH_CHANGE, static_cast<void *>(&update));

    return true;
}

/* Process bulk ctx entry and disable the neigbor */
bool NeighOrch::processBulkDisableNeighbor(NeighborContext& ctx)
{
    SWSS_LOG_ENTER();

    const auto& object_statuses = ctx.object_statuses;
    auto it_status = object_statuses.begin();
    sai_status_t status;

    const NeighborEntry neighborEntry = ctx.neighborEntry;
    string alias = neighborEntry.alias;
    IpAddress ip_address = neighborEntry.ip_address;

    if (m_syncdNeighbors.find(neighborEntry) == m_syncdNeighbors.end())
    {
        return true;
    }

    SWSS_LOG_INFO("Checking neighbor remove entry status %s on %s.", ip_address.to_string().c_str(), m_syncdNeighbors[neighborEntry].mac.to_string().c_str());

    if (isHwConfigured(neighborEntry))
    {
        sai_object_id_t rif_id = m_intfsOrch->getRouterIntfsId(alias);

        sai_neighbor_entry_t neighbor_entry;
        neighbor_entry.rif_id = rif_id;
        neighbor_entry.switch_id = gSwitchId;
        copy(neighbor_entry.ip_address, ip_address);

        if (ctx.nexthop_status != SAI_STATUS_SUCCESS)
        {
            /* When next hop is not found, we continue to remove neighbor entry. */
            if (ctx.nexthop_status == SAI_STATUS_ITEM_NOT_FOUND)
            {
                SWSS_LOG_NOTICE("Next hop %s on %s doesn't exist, rv:%d",
                               ip_address.to_string().c_str(), alias.c_str(), ctx.nexthop_status);
            }
            else
            {
                SWSS_LOG_ERROR("Failed to remove next hop %s on %s, rv:%d",
                               ip_address.to_string().c_str(), alias.c_str(), ctx.nexthop_status);
                task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEXT_HOP, ctx.nexthop_status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }

        if (ctx.nexthop_status != SAI_STATUS_ITEM_NOT_FOUND)
        {
            if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEXTHOP);
            }
            else
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEXTHOP);
            }
        }

        SWSS_LOG_NOTICE("Bulk removed next hop %s on %s", ip_address.to_string().c_str(), alias.c_str());

        status = *it_status++;
        if (status != SAI_STATUS_SUCCESS)
        {
            if (status == SAI_STATUS_ITEM_NOT_FOUND)
            {
                SWSS_LOG_NOTICE("Bulk remove entry skipped, neighbor %s on %s already removed, rv:%d",
                        m_syncdNeighbors[neighborEntry].mac.to_string().c_str(), alias.c_str(), status);
            }
            else
            {
                SWSS_LOG_ERROR("Failed to remove neighbor %s on %s, rv:%d",
                        m_syncdNeighbors[neighborEntry].mac.to_string().c_str(), alias.c_str(), status);
                task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEIGHBOR, status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }
        else
        {
            if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
            }
            else
            {
                gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
            }

            removeNextHop(ip_address, alias);
            m_intfsOrch->decreaseRouterIntfsRefCount(alias);
            SWSS_LOG_NOTICE("Removed neighbor %s on %s",
                    m_syncdNeighbors[neighborEntry].mac.to_string().c_str(), alias.c_str());
        }
    }

    /* Do not delete entry from cache for disable request */
    m_syncdNeighbors[neighborEntry].hw_configured = false;
    return true;
}

bool NeighOrch::isHwConfigured(const NeighborEntry& neighborEntry)
{
    if (m_syncdNeighbors.find(neighborEntry) == m_syncdNeighbors.end())
    {
        return false;
    }

    return (m_syncdNeighbors[neighborEntry].hw_configured);
}

bool NeighOrch::enableNeighbor(const NeighborEntry& neighborEntry)
{
    SWSS_LOG_NOTICE("Neighbor enable request for %s ", neighborEntry.ip_address.to_string().c_str());

    if (m_syncdNeighbors.find(neighborEntry) == m_syncdNeighbors.end())
    {
        SWSS_LOG_INFO("Neighbor %s not found", neighborEntry.ip_address.to_string().c_str());
        return true;
    }

    if (isHwConfigured(neighborEntry))
    {
        SWSS_LOG_INFO("Neighbor %s is already programmed to HW", neighborEntry.ip_address.to_string().c_str());
        return true;
    }

    NeighborEntry neigh = neighborEntry;
    NeighborContext ctx = NeighborContext(neigh);
    ctx.mac = m_syncdNeighbors[neighborEntry].mac;

    return addNeighbor(ctx);
}

bool NeighOrch::disableNeighbor(const NeighborEntry& neighborEntry)
{
    SWSS_LOG_NOTICE("Neighbor disable request for %s ", neighborEntry.ip_address.to_string().c_str());

    if (m_syncdNeighbors.find(neighborEntry) == m_syncdNeighbors.end())
    {
        SWSS_LOG_INFO("Neighbor %s not found", neighborEntry.ip_address.to_string().c_str());
        return true;
    }

    if (!isHwConfigured(neighborEntry))
    {
        SWSS_LOG_INFO("Neighbor %s is not programmed to HW", neighborEntry.ip_address.to_string().c_str());
        return true;
    }

    NeighborContext ctx = NeighborContext(neighborEntry);

    return removeNeighbor(ctx, true);
}

/* enable neighbors using bulker */
bool NeighOrch::enableNeighbors(std::list<NeighborContext>& bulk_ctx_list)
{
    bool ret = true;

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        const NeighborEntry& neighborEntry = ctx->neighborEntry;
        auto nbr = m_syncdNeighbors.find(neighborEntry);
        if (nbr == m_syncdNeighbors.end())
        {
            SWSS_LOG_INFO("Neighbor %s not found", neighborEntry.ip_address.to_string().c_str());
            continue;
        }

        ctx->mac = nbr->second.mac;

        if (nbr->second.hw_configured)
        {
            SWSS_LOG_INFO("Neighbor %s is already programmed to HW", neighborEntry.ip_address.to_string().c_str());
            continue;
        }

        SWSS_LOG_NOTICE("Neighbor enable request for %s ", neighborEntry.ip_address.to_string().c_str());

        if(!addNeighbor(*ctx))
        {
            SWSS_LOG_ERROR("Neighbor %s create entry failed.", neighborEntry.ip_address.to_string().c_str());
            continue;
        }
    }

    gNeighBulker.flush();
    gNextHopBulker.flush();

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        if (ctx->object_statuses.empty())
        {
            continue;
        }

        const NeighborEntry& neighborEntry = ctx->neighborEntry;
        if (!processBulkEnableNeighbor(*ctx))
        {
            SWSS_LOG_INFO("Enable neighbor failed for %s", neighborEntry.ip_address.to_string().c_str());
            /* finish processing bulk entries */
            ret = false;
        }
    }

    gNeighBulker.clear();
    return ret;
}

/* disable neighbors using bulker */
bool NeighOrch::disableNeighbors(std::list<NeighborContext>& bulk_ctx_list)
{
    bool ret = true;

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        const NeighborEntry& neighborEntry = ctx->neighborEntry;
        auto nbr = m_syncdNeighbors.find(neighborEntry);
        if (nbr == m_syncdNeighbors.end())
        {
            SWSS_LOG_INFO("Neighbor %s not found", neighborEntry.ip_address.to_string().c_str());
            continue;
        }

        ctx->mac = nbr->second.mac;

        SWSS_LOG_NOTICE("Neighbor disable request for %s ", neighborEntry.ip_address.to_string().c_str());

        if(!removeNeighbor(*ctx, true))
        {
            SWSS_LOG_ERROR("Neighbor %s remove entry failed.", neighborEntry.ip_address.to_string().c_str());
        }
    }

    gNextHopBulker.flush();
    gNeighBulker.flush();

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        if (ctx->object_statuses.empty())
        {
            continue;
        }

        const NeighborEntry& neighborEntry = ctx->neighborEntry;
        if (!processBulkDisableNeighbor(*ctx))
        {
            SWSS_LOG_INFO("Disable neighbor failed for %s", neighborEntry.ip_address.to_string().c_str());
            /* finish processing bulk entries but return false */
            ret = false;
        }
    }

    gNeighBulker.clear();
    return ret;
}

sai_object_id_t NeighOrch::addTunnelNextHop(const NextHopKey& nh)
{
    SWSS_LOG_ENTER();
    sai_object_id_t nh_id = SAI_NULL_OBJECT_ID;

    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    auto vtep_ptr = evpn_orch->getEVPNVtep();

    if(!vtep_ptr)
    {
        SWSS_LOG_ERROR("Add Tunnel next hop unable to find EVPN VTEP");
        return nh_id;
    }

    auto tun_name = vtep_ptr->getTunnelName();

    VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
    IpAddress tnl_dip = nh.ip_address;
    nh_id = vxlan_orch->createNextHopTunnel(tun_name, tnl_dip, nh.mac_address, nh.vni);

    if (nh_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_ERROR("Failed to create Tunnel next hop %s, %s@%d@%s", tun_name.c_str(), nh.ip_address.to_string().c_str(),
            nh.vni, nh.mac_address.to_string().c_str());
        return nh_id;
    }

    SWSS_LOG_NOTICE("Created Tunnel next hop %s, %s@%d@%s", tun_name.c_str(), nh.ip_address.to_string().c_str(),
            nh.vni, nh.mac_address.to_string().c_str());

    NextHopEntry next_hop_entry;
    next_hop_entry.next_hop_id = nh_id;
    next_hop_entry.ref_count = 0;
    next_hop_entry.nh_flags = 0;
    m_syncdNextHops[nh] = next_hop_entry;

    return nh_id;
}

bool NeighOrch::removeTunnelNextHop(const NextHopKey& nh)
{
    SWSS_LOG_ENTER();

    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    auto vtep_ptr = evpn_orch->getEVPNVtep();

    if(!vtep_ptr)
    {
        SWSS_LOG_ERROR("Remove Tunnel next hop unable to find EVPN VTEP");
        return false;
    }

    auto tun_name = vtep_ptr->getTunnelName();

    VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();

    IpAddress tnl_dip = nh.ip_address;
    if (!vxlan_orch->removeNextHopTunnel(tun_name, tnl_dip, nh.mac_address, nh.vni))
    {
        SWSS_LOG_ERROR("Failed to remove Tunnel next hop %s, %s@%d@%s", tun_name.c_str(), nh.ip_address.to_string().c_str(),
            nh.vni, nh.mac_address.to_string().c_str());
        return false;
    }

    SWSS_LOG_NOTICE("Removed Tunnel next hop %s, %s@%d@%s", tun_name.c_str(), nh.ip_address.to_string().c_str(),
            nh.vni, nh.mac_address.to_string().c_str());
    return true;
}

TunnelNhOpStatus NeighOrch::addIpinipTunnelNextHop(const NextHopKey& nh, sai_object_id_t tunnel_id,
                                                    sai_object_id_t& next_hop_id)
{
    SWSS_LOG_ENTER();

    if (!nh.isTunnelNextHop())
    {
        SWSS_LOG_ERROR("NextHopKey is not a tunnel NH: %s", nh.to_string().c_str());
        return TunnelNhOpStatus::SAI_FAILED;
    }

    /* Already registered: reuse it, no SAI call needed. */
    auto it = m_syncdNextHops.find(nh);
    if (it != m_syncdNextHops.end())
    {
        next_hop_id = it->second.next_hop_id;
        uint32_t reg_refs = ++m_ipinipTunnelNextHopRegRefs[nh];
        SWSS_LOG_INFO("IPinIP tunnel NH reused: %s (registrants=%u)",
                      nh.to_string().c_str(), reg_refs);
        return TunnelNhOpStatus::REUSED;
    }

    /* First registrant: create the SAI object. */
    vector<sai_attribute_t> next_hop_attrs;
    sai_attribute_t next_hop_attr;

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_TYPE;
    next_hop_attr.value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
    next_hop_attrs.push_back(next_hop_attr);

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_IP;
    copy(next_hop_attr.value.ipaddr, nh.ip_address);
    next_hop_attrs.push_back(next_hop_attr);

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
    next_hop_attr.value.oid = tunnel_id;
    next_hop_attrs.push_back(next_hop_attr);

    sai_object_id_t nh_id = SAI_NULL_OBJECT_ID;
    sai_status_t status = sai_next_hop_api->create_next_hop(&nh_id, gSwitchId,
                                                             (uint32_t)next_hop_attrs.size(),
                                                             next_hop_attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create IPinIP tunnel NH %s, rv:%d", nh.to_string().c_str(), status);
        handleSaiCreateStatus(SAI_API_NEXT_HOP, status);
        return TunnelNhOpStatus::SAI_FAILED;
    }

    if (nh.ip_address.isV4())
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEXTHOP);
    }
    else
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEXTHOP);
    }

    NextHopEntry next_hop_entry;
    next_hop_entry.next_hop_id = nh_id;
    next_hop_entry.ref_count = 0;
    next_hop_entry.nh_flags = 0;
    m_syncdNextHops[nh] = next_hop_entry;
    m_ipinipTunnelNextHopRegRefs[nh] = 1;

    next_hop_id = nh_id;
    SWSS_LOG_NOTICE("Created IPinIP tunnel NH %s (OID 0x%" PRIx64 ")", nh.to_string().c_str(), nh_id);
    return TunnelNhOpStatus::CREATED;
}

TunnelNhOpStatus NeighOrch::removeIpinipTunnelNextHop(const NextHopKey& nh)
{
    SWSS_LOG_ENTER();

    auto it = m_syncdNextHops.find(nh);
    if (it == m_syncdNextHops.end())
    {
        SWSS_LOG_NOTICE("IPinIP tunnel NH not found, treating as already removed: %s",
                        nh.to_string().c_str());
        return TunnelNhOpStatus::REMOVED;
    }

    if (it->second.ref_count > 0)
    {
        SWSS_LOG_INFO("IPinIP tunnel NH %s still referenced (ref_count=%d), deferring removal",
                      nh.to_string().c_str(), it->second.ref_count);
        return TunnelNhOpStatus::STILL_REFERENCED;
    }

    /* Other registrants remain: keep the SAI object. */
    auto reg_it = m_ipinipTunnelNextHopRegRefs.find(nh);
    if (reg_it != m_ipinipTunnelNextHopRegRefs.end() && reg_it->second > 1)
    {
        uint32_t reg_refs = --reg_it->second;
        SWSS_LOG_INFO("IPinIP tunnel NH %s still has %u registrant(s), deferring SAI removal",
                      nh.to_string().c_str(), reg_refs);
        return TunnelNhOpStatus::OTHER_REGISTRANTS_REMAIN;
    }

    /* Last registrant: delete the SAI object. */
    sai_status_t status = sai_next_hop_api->remove_next_hop(it->second.next_hop_id);
    bool item_not_found = false;
    if (status != SAI_STATUS_SUCCESS)
    {
        if (status == SAI_STATUS_ITEM_NOT_FOUND)
        {
            /* SAI object is already gone; tolerate and treat as removed,
             * same as the pre-registration muxorch/tunneldecaporch logic. */
            SWSS_LOG_NOTICE("IPinIP tunnel NH %s already removed (rv:%d)",
                            nh.to_string().c_str(), status);
            item_not_found = true;
        }
        else if (status == SAI_STATUS_OBJECT_IN_USE)
        {
            /* Not a hard failure; leave bookkeeping intact and defer. */
            SWSS_LOG_NOTICE("IPinIP tunnel NH %s remove returned rv:%d, deferring",
                            nh.to_string().c_str(), status);
            return TunnelNhOpStatus::SAI_FAILED;
        }
        else
        {
            SWSS_LOG_ERROR("Failed to remove IPinIP tunnel NH %s, rv:%d", nh.to_string().c_str(), status);
            handleSaiRemoveStatus(SAI_API_NEXT_HOP, status);
            return TunnelNhOpStatus::SAI_FAILED;
        }
    }

    /* Only decrement the CRM counter when we actually deleted the SAI
     * object; skip it when SAI reported it was already gone (ITEM_NOT_FOUND). */
    if (!item_not_found)
    {
        if (nh.ip_address.isV4())
        {
            gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEXTHOP);
        }
        else
        {
            gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEXTHOP);
        }
    }

    m_ipinipTunnelNextHopRegRefs.erase(nh);
    m_syncdNextHops.erase(it);

    SWSS_LOG_NOTICE("Removed IPinIP tunnel NH %s", nh.to_string().c_str());
    return TunnelNhOpStatus::REMOVED;
}

void NeighOrch::doVoqSystemNeighTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    //Local inband port as the outgoing interface of the static neighbor and static route
    Port ibif;
    if(!gPortsOrch->getInbandPort(ibif))
    {
        //Inband port is not ready yet.
        return;
    }

    // For "port" type inband interface, wait till the Inband interface is both admin up and oper up
    if (ibif.m_type != Port::VLAN)
    {
        if (ibif.m_admin_state_up != true || ibif.m_oper_status != SAI_PORT_OPER_STATUS_UP)
        {
            // Inband port is not operational yet
            return;
        }
    }

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple t = it->second;
        string key = kfvKey(t);
        string op = kfvOp(t);

        size_t found = key.find_last_of(consumer.getConsumerTable()->getTableNameSeparator().c_str());
        if (found == string::npos)
        {
            SWSS_LOG_ERROR("Failed to parse key %s", key.c_str());
            it = consumer.m_toSync.erase(it);
            continue;
        }

        string alias = key.substr(0, found);

        // VoQ aliases can include <hostname>|<asic>|<local-alias> even without chassis DB.
        const auto alias_tokens = tokenize(alias, '|');
        std::string port_hostname = alias_tokens.empty() ? alias : alias_tokens[0];
        bool is_local_by_host_asic = false;
        if (isVoqChassisDbInUse() && gMyHostName == port_hostname)
        {
            std::string port_asic = alias_tokens.size() > 1 ? alias_tokens[1] : "";
            std::string lower_port_asic = port_asic;
            std::string lower_my_asic = gMyAsicName;
            boost::algorithm::to_lower(lower_port_asic);
            boost::algorithm::to_lower(lower_my_asic);
            SWSS_LOG_DEBUG("doVoqSystemNeighTask: alias=%s hostname=%s asic=%s local_asic=%s",
                           alias.c_str(), port_hostname.c_str(), port_asic.c_str(), gMyAsicName.c_str());
            is_local_by_host_asic = (lower_port_asic == lower_my_asic);
        }
        bool is_local_intf = gIntfsOrch->isLocalSystemPortIntf(alias);
        if(is_local_intf || is_local_by_host_asic)
        {
            SWSS_LOG_DEBUG("doVoqSystemNeighTask: skipping local neighbor %s (isLocalIntf=%d isLocalByHostAsic=%d)",
                           alias.c_str(), is_local_intf, is_local_by_host_asic);
            it = consumer.m_toSync.erase(it);
            continue;
        }

        IpAddress ip_address(key.substr(found+1));

        NeighborEntry neighbor_entry = { ip_address, alias };

        string state_key = alias + state_db_key_delimiter + ip_address.to_string();

        if (op == SET_COMMAND)
        {
            Port p;
            if (!gPortsOrch->getPort(alias, p))
            {
                SWSS_LOG_INFO("Port %s doesn't exist", alias.c_str());
                it++;
                continue;
            }

            if (!p.m_rif_id)
            {
                SWSS_LOG_INFO("Router interface doesn't exist on %s", alias.c_str());
                it++;
                continue;
            }

            MacAddress mac_address, original_mac_address;
            uint32_t encap_index = 0;
            for (auto i = kfvFieldsValues(t).begin();
                 i  != kfvFieldsValues(t).end(); i++)
            {
                if (fvField(*i) == "neigh")
                    mac_address = MacAddress(fvValue(*i));

                if(fvField(*i) == "encap_index")
                {
                    encap_index = (uint32_t)stoul(fvValue(*i));
                }
            }

            if(!encap_index)
            {
                //Encap index is not available yet. Since this is remote neighbor, we need to wait till
                //Encap index is made available either by dynamic syncing or by static config
                it++;
                continue;
            }
            if (m_syncdNeighbors.find(neighbor_entry) == m_syncdNeighbors.end())
            {
                NextHopKey nexthop = { ip_address, ibif.m_alias};
                if (hasNextHop(nexthop))
                {
                    it++;
                    continue;
                }
            }

            if (m_syncdNeighbors.find(neighbor_entry) == m_syncdNeighbors.end() ||
                    m_syncdNeighbors[neighbor_entry].mac != mac_address ||
                    m_syncdNeighbors[neighbor_entry].voq_encap_index != encap_index)
            {

                if (m_syncdNeighbors.find(neighbor_entry) != m_syncdNeighbors.end() &&
                    m_syncdNeighbors[neighbor_entry].voq_encap_index != encap_index)
                {

                    // Encap index changed. Set encap index attribute with new encap index
                    if (!updateVoqNeighborEncapIndex(neighbor_entry, encap_index))
                    {
                        // Setting encap index failed. SAI does not support change of encap index for
                        // existing neighbors. Remove the neighbor but do not errase from consumer sync
                        // buffer. The next iteration will add the neighbor back with new encap index

                        SWSS_LOG_NOTICE("VOQ encap index set failed for neighbor %s. Removing and re-adding", kfvKey(t).c_str());

                        //Remove neigh from SAI
                        NeighborContext ctx = NeighborContext(neighbor_entry);
                        if (removeNeighbor(ctx))
                        {
                            //neigh successfully deleted from SAI. Set STATE DB to signal to remove entries from kernel
                            m_stateSystemNeighTable->del(state_key);
                        }
                        else
                        {
                            SWSS_LOG_ERROR("Failed to remove voq neighbor %s from SAI during encap index update", kfvKey(t).c_str());
                        }
                        it++;
                    }
                    else
                    {
                        SWSS_LOG_NOTICE("VOQ encap index updated for neighbor %s", kfvKey(t).c_str());
                        it = consumer.m_toSync.erase(it);

                       /* Remove remaining DEL operation in m_toSync for the same neighbor.
                        * Since DEL operation is supposed to be executed before SET for the same neighbor
                        * A remaining DEL after the SET operation means the DEL operation failed previously and should not be executed anymore
                        */
                       auto rit = make_reverse_iterator(it);
                       while (rit != consumer.m_toSync.rend() && rit->first == key && kfvOp(rit->second) == DEL_COMMAND)
                       {
                           consumer.m_toSync.erase(next(rit).base());
                           SWSS_LOG_NOTICE("Removed pending system neighbor DEL operation for %s after SET operation", key.c_str());
                       }
                    }
                    continue;
                }

                //Add neigh to SAI
                NeighborContext ctx = NeighborContext(neighbor_entry);
                ctx.mac = mac_address;
                if (addNeighbor(ctx))
                {
                    //neigh successfully added to SAI. Set STATE DB to signal kernel programming by neighbor manager

                    //If the inband interface type is not VLAN, same MAC can be used for the inband interface for
                    //kernel programming.
                    if(ibif.m_type != Port::VLAN)
                    {
                        original_mac_address = mac_address;
                        mac_address = gMacAddress;
                        string platform = getenv("ASIC_VENDOR") ? getenv("ASIC_VENDOR") : "";
                        // For VS platform, use the original MAC address
                        if (platform == VS_PLATFORM_SUBSTRING)
                        {
                            mac_address = original_mac_address;
                        }
                    }
                    vector<FieldValueTuple> fvVector;
                    FieldValueTuple mac("neigh", mac_address.to_string());
                    fvVector.push_back(mac);
                    m_stateSystemNeighTable->set(state_key, fvVector);

                    it = consumer.m_toSync.erase(it);
                }
                else
                {
                    it++;
                    continue;
                }
            }
            else
            {
                /* Duplicate entry */
                SWSS_LOG_INFO("System neighbor %s already exists", kfvKey(t).c_str());
                it = consumer.m_toSync.erase(it);
            }

            /* Remove remaining DEL operation in m_toSync for the same neighbor.
             * Since DEL operation is supposed to be executed before SET for the same neighbor
             * A remaining DEL after the SET operation means the DEL operation failed previously and should not be executed anymore
             */
            auto rit = make_reverse_iterator(it);
            while (rit != consumer.m_toSync.rend() && rit->first == key && kfvOp(rit->second) == DEL_COMMAND)
            {
                consumer.m_toSync.erase(next(rit).base());
                SWSS_LOG_NOTICE("Removed pending system neighbor DEL operation for %s after SET operation", key.c_str());
            }
        }
        else if (op == DEL_COMMAND)
        {
            if (m_syncdNeighbors.find(neighbor_entry) != m_syncdNeighbors.end())
            {
                //Remove neigh from SAI
                NeighborContext ctx = NeighborContext(neighbor_entry);
                if (removeNeighbor(ctx))
                {
                    //neigh successfully deleted from SAI. Set STATE DB to signal to remove entries from kernel
                    m_stateSystemNeighTable->del(state_key);

                    it = consumer.m_toSync.erase(it);
                }
                else
                {
                    it++;
                }
            }
            else
                /* Cannot locate the neighbor */
                it = consumer.m_toSync.erase(it);
        }
        else
        {
            SWSS_LOG_ERROR("Unknown operation type %s", op.c_str());
            it = consumer.m_toSync.erase(it);
        }
    }
}

bool NeighOrch::addInbandNeighbor(string alias, IpAddress ip_address)
{
    //Add neighbor record in SAI without adding host route for local inband to avoid route
    //looping for packets destined to the Inband interface if the Inband is port type

    if(gIntfsOrch->isRemoteSystemPortIntf(alias))
    {
        //Remote Inband interface. Skip
        return true;
    }

    sai_status_t status;
    MacAddress inband_mac = gMacAddress;

    sai_object_id_t rif_id = gIntfsOrch->getRouterIntfsId(alias);
    if (rif_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_INFO("Failed to get rif_id for %s", alias.c_str());
        return false;
    }

    //Make the object key
    sai_neighbor_entry_t neighbor_entry;
    neighbor_entry.rif_id = rif_id;
    neighbor_entry.switch_id = gSwitchId;
    copy(neighbor_entry.ip_address, ip_address);

    vector<sai_attribute_t> neighbor_attrs;
    sai_attribute_t attr;
    attr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
    memcpy(attr.value.mac, inband_mac.getMac(), 6);
    neighbor_attrs.push_back(attr);

    //No host route for neighbor of the Inband IP address
    attr.id = SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE;
    attr.value.booldata = true;
    neighbor_attrs.push_back(attr);

    status = sai_neighbor_api->create_neighbor_entry(&neighbor_entry, static_cast<uint32_t>(neighbor_attrs.size()), neighbor_attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
        {
            SWSS_LOG_ERROR("Entry exists: neighbor %s on %s, rv:%d", inband_mac.to_string().c_str(), alias.c_str(), status);
            return true;
        }
        else
        {
            SWSS_LOG_ERROR("Failed to create neighbor %s on %s, rv:%d", inband_mac.to_string().c_str(), alias.c_str(), status);
            return false;
        }
    }

    SWSS_LOG_NOTICE("Created inband neighbor %s on %s", inband_mac.to_string().c_str(), alias.c_str());

    gIntfsOrch->increaseRouterIntfsRefCount(alias);

    if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
    }
    else
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
    }

    //Sync the neighbor to add to the CHASSIS_APP_DB
    voqSyncAddNeigh(alias, ip_address, inband_mac, neighbor_entry);

    return true;
}

bool NeighOrch::delInbandNeighbor(string alias, IpAddress ip_address)
{
    // Remove local inband neighbor from SAI

    if(gIntfsOrch->isRemoteSystemPortIntf(alias))
    {
        //Remote Inband interface. Skip
        return true;
    }

    MacAddress inband_mac = gMacAddress;

    sai_object_id_t rif_id = gIntfsOrch->getRouterIntfsId(alias);

    sai_neighbor_entry_t neighbor_entry;
    neighbor_entry.rif_id = rif_id;
    neighbor_entry.switch_id = gSwitchId;
    copy(neighbor_entry.ip_address, ip_address);

    sai_status_t status;
    status = sai_neighbor_api->remove_neighbor_entry(&neighbor_entry);
    if (status != SAI_STATUS_SUCCESS)
    {
        if (status == SAI_STATUS_ITEM_NOT_FOUND)
        {
            SWSS_LOG_ERROR("Failed to locate neigbor %s on %s, rv:%d", inband_mac.to_string().c_str(), alias.c_str(), status);
            return true;
        }
        else
        {
            SWSS_LOG_ERROR("Failed to remove neighbor %s on %s, rv:%d", inband_mac.to_string().c_str(), alias.c_str(), status);
            return false;
        }
    }

    if (neighbor_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_NEIGHBOR);
    }
    else
    {
        gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_NEIGHBOR);
    }

    SWSS_LOG_NOTICE("Removed neighbor %s on %s", inband_mac.to_string().c_str(), alias.c_str());

    gIntfsOrch->decreaseRouterIntfsRefCount(alias);

    //Sync the neighbor to delete from the CHASSIS_APP_DB
    voqSyncDelNeigh(alias, ip_address);

    return true;
}

bool NeighOrch::convertToPrefixBasedNbr(const NeighborEntry &neighborEntry, sai_object_id_t tunnel_nexthop_id)
{
    SWSS_LOG_ENTER();

    // Check if neighbor exists and is properly configured
    auto neighbor_it = m_syncdNeighbors.find(neighborEntry);
    if (neighbor_it == m_syncdNeighbors.end())
    {
        SWSS_LOG_ERROR("Neighbor %s on %s not found, cannot convert to MUX neighbor",
                       neighborEntry.ip_address.to_string().c_str(), neighborEntry.alias.c_str());
        return false;
    }

    // Check if neighbor is hardware configured before conversion
    if (!neighbor_it->second.hw_configured)
    {
        SWSS_LOG_WARN("Neighbor %s on %s not yet hardware configured, deferring MUX conversion",
                      neighborEntry.ip_address.to_string().c_str(), neighborEntry.alias.c_str());
        return false;
    }

    // Check if already a MUX neighbor (prefix_route = true)
    if (neighbor_it->second.prefix_route)
    {
        SWSS_LOG_INFO("Neighbor %s on %s is already a MUX neighbor",
                      neighborEntry.ip_address.to_string().c_str(), neighborEntry.alias.c_str());
        return true;
    }

    IpAddress ip_address = neighborEntry.ip_address;
    string alias = neighborEntry.alias;

    sai_object_id_t rif_id = m_intfsOrch->getRouterIntfsId(alias);
    if (rif_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_ERROR("Failed to get rif_id for %s", alias.c_str());
        return false;
    }

    // Get the next hop for this neighbor
    NextHopKey nhKey = { ip_address, alias };
    auto nexthop_it = m_syncdNextHops.find(nhKey);
    if (nexthop_it == m_syncdNextHops.end())
    {
        SWSS_LOG_ERROR("Next hop for neighbor %s on %s not found",
                       ip_address.to_string().c_str(), alias.c_str());
        return false;
    }

    // Update neighbor entry to set NO_HOST_ROUTE flag
    sai_neighbor_entry_t neighbor_entry;
    neighbor_entry.rif_id = rif_id;
    neighbor_entry.switch_id = gSwitchId;
    copy(neighbor_entry.ip_address, ip_address);

    sai_attribute_t neighbor_attr;
    neighbor_attr.id = SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE;
    neighbor_attr.value.booldata = 1;

    sai_status_t status = sai_neighbor_api->set_neighbor_entry_attribute(&neighbor_entry, &neighbor_attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set NO_HOST_ROUTE flag for neighbor %s on %s, rv:%d",
                       ip_address.to_string().c_str(), alias.c_str(), status);
        return false;
    }

    // Create prefix route entry pointing to neighbor nexthop or tunnel nexthop
    sai_object_id_t port_vrf_id = gVirtualRouterId;
    Port port;
    if (gPortsOrch->getPort(alias, port))
    {
        port_vrf_id = port.m_vr_id;
    }

    sai_route_entry_t route_entry;
    route_entry.vr_id = port_vrf_id;
    route_entry.switch_id = gSwitchId;
    IpPrefix ipNeighPfx = ip_address.to_string();
    copy(route_entry.destination, ipNeighPfx);
    subnet(route_entry.destination, route_entry.destination);

    vector<sai_attribute_t> rt_attrs;
    sai_attribute_t rt_attr;

    // Set packet action (FORWARD by default, can be changed by MUX state)
    rt_attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    rt_attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
    rt_attrs.push_back(rt_attr);

    // Set next hop (use tunnel nexthop if provided, otherwise use neighbor nexthop)
    rt_attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    rt_attr.value.oid = (tunnel_nexthop_id != SAI_NULL_OBJECT_ID) ? tunnel_nexthop_id : nexthop_it->second.next_hop_id;
    rt_attrs.push_back(rt_attr);

    // Create the prefix route
    status = sai_route_api->create_route_entry(&route_entry, (uint32_t)rt_attrs.size(), rt_attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create prefix route for neighbor %s on %s, rv:%d",
                       ip_address.to_string().c_str(), alias.c_str(), status);

        // NO_HOST_ROUTE removed the kernel /32 host route, and the prefix route
        // failed to install. Put the host route back so the neighbor still has a
        // route and the next update can retry the conversion.
        neighbor_attr.value.booldata = 0;
        sai_status_t revert = sai_neighbor_api->set_neighbor_entry_attribute(&neighbor_entry, &neighbor_attr);
        if (revert != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to restore host route for neighbor %s on %s, rv:%d",
                           ip_address.to_string().c_str(), alias.c_str(), revert);
        }
        return false;
    }

    if (ipNeighPfx.isV4())
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_ROUTE);
    }
    else
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_ROUTE);
    }

    // Update the neighbor data to mark it as prefix_route
    m_syncdNeighbors[neighborEntry].prefix_route = true;

    SWSS_LOG_NOTICE("Successfully converted neighbor %s on %s to MUX neighbor with prefix route",
                     ip_address.to_string().c_str(), alias.c_str());

    return true;
}

bool NeighOrch::isPrefixNeighbor(const NeighborEntry &neighborEntry) const
{
    auto neighbor_it = m_syncdNeighbors.find(neighborEntry);
    if (neighbor_it == m_syncdNeighbors.end())
    {
        return false;
    }

    return neighbor_it->second.prefix_route;
}

bool NeighOrch::isPrefixNeighborNh(const NextHopKey &nextHopKey) const
{
    // NextHopKey and NeighborEntry are typedef'd to the same type
    return isPrefixNeighbor(static_cast<const NeighborEntry &>(nextHopKey));
}

bool NeighOrch::getSystemPortNeighEncapIndex(string &alias, IpAddress &ip, uint32_t &encap_index)
{
    string value;
    string key = alias + m_tableVoqSystemNeighTable->getTableNameSeparator().c_str() + ip.to_string();

    if(m_tableVoqSystemNeighTable->hget(key, "encap_index", value))
    {
        encap_index = (uint32_t) stoul(value);
        return true;
    }
    return false;
}

bool NeighOrch::addVoqEncapIndex(string &alias, IpAddress &ip, vector<sai_attribute_t> &neighbor_attrs)
{
    sai_attribute_t attr;
    uint32_t encap_index = 0;

    if(gIntfsOrch->isRemoteSystemPortIntf(alias))
    {
        if(getSystemPortNeighEncapIndex(alias, ip, encap_index))
        {
            attr.id = SAI_NEIGHBOR_ENTRY_ATTR_ENCAP_INDEX;
            attr.value.u32 = encap_index;
            neighbor_attrs.push_back(attr);

            attr.id = SAI_NEIGHBOR_ENTRY_ATTR_IS_LOCAL;
            attr.value.booldata = false;
            neighbor_attrs.push_back(attr);
        }
        else
        {
            //Encap index not available and the interface is remote. Return false to re-try
            SWSS_LOG_NOTICE("System port neigh encap index not available for %s|%s!", alias.c_str(), ip.to_string().c_str());
            return false;
        }
    }

    return true;
}

void NeighOrch::voqSyncAddNeigh(string &alias, IpAddress &ip_address, const MacAddress &mac, sai_neighbor_entry_t &neighbor_entry)
{
    sai_attribute_t attr;
    sai_status_t status;

    // Get the encap index and store it for handling change of
    // encap index for remote neighbors synced via CHASSIS_APP_DB

    attr.id = SAI_NEIGHBOR_ENTRY_ATTR_ENCAP_INDEX;

    status = sai_neighbor_api->get_neighbor_entry_attribute(&neighbor_entry, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to get neighbor attribute for %s on %s, rv:%d", ip_address.to_string().c_str(), alias.c_str(), status);
        task_process_status handle_status = handleSaiGetStatus(SAI_API_NEIGHBOR, status);
        if (handle_status != task_process_status::task_success)
        {
            return;
        }
    }

    if (!attr.value.u32)
    {
        SWSS_LOG_ERROR("Invalid neighbor encap_index for %s on %s", ip_address.to_string().c_str(), alias.c_str());
        return;
    }

    /* The inband neighbor has no entry in the table: do not create one here */
    auto nbr = m_syncdNeighbors.find(NeighborEntry(ip_address, alias));
    if (nbr != m_syncdNeighbors.end())
    {
        nbr->second.voq_encap_index = attr.value.u32;
    }

    //Sync only local neigh. Confirm for the local neigh and
    //get the system port alias for key for syncing to CHASSIS_APP_DB
    Port port;
    if(gPortsOrch->getPort(alias, port))
    {
        if (port.m_type == Port::LAG)
        {
            if (port.m_system_lag_info.switch_id != gVoqMySwitchId)
            {
                return;
            }
            alias = port.m_system_lag_info.alias;
        }
        else
        {
            if(port.m_system_port_info.type == SAI_SYSTEM_PORT_TYPE_REMOTE)
            {
                return;
            }
            alias = port.m_system_port_info.alias;
        }
    }
    else
    {
        SWSS_LOG_ERROR("Port does not exist for %s!", alias.c_str());
        return;
    }

    vector<FieldValueTuple> attrs;

    FieldValueTuple eiFv ("encap_index", to_string(attr.value.u32));
    attrs.push_back(eiFv);

    FieldValueTuple macFv ("neigh", mac.to_string());
    attrs.push_back(macFv);

    string key = alias + m_tableVoqSystemNeighTable->getTableNameSeparator().c_str() + ip_address.to_string();
    m_tableVoqSystemNeighTable->set(key, attrs);
}

void NeighOrch::voqSyncDelNeigh(string &alias, IpAddress &ip_address)
{
    //Sync only local neigh. Confirm for the local neigh and
    //get the system port alias for key for syncing to CHASSIS_APP_DB
    Port port;
    if(gPortsOrch->getPort(alias, port))
    {
        if (port.m_type == Port::LAG)
        {
            if (port.m_system_lag_info.switch_id != gVoqMySwitchId)
            {
                return;
            }
            alias = port.m_system_lag_info.alias;
        }
        else
        {
            if(port.m_system_port_info.type == SAI_SYSTEM_PORT_TYPE_REMOTE)
            {
                return;
            }
            alias = port.m_system_port_info.alias;
        }
    }
    else
    {
        SWSS_LOG_ERROR("Port does not exist for %s!", alias.c_str());
        return;
    }

    string key = alias + m_tableVoqSystemNeighTable->getTableNameSeparator().c_str() + ip_address.to_string();
    m_tableVoqSystemNeighTable->del(key);
}

bool NeighOrch::updateVoqNeighborEncapIndex(const NeighborEntry &neighborEntry, uint32_t encap_index)
{
    SWSS_LOG_ENTER();

    sai_status_t status;
    IpAddress ip_address = neighborEntry.ip_address;
    string alias = neighborEntry.alias;

    sai_object_id_t rif_id = m_intfsOrch->getRouterIntfsId(alias);
    if (rif_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_INFO("Failed to get rif_id for %s", alias.c_str());
        return false;
    }

    sai_neighbor_entry_t neighbor_entry;
    neighbor_entry.rif_id = rif_id;
    neighbor_entry.switch_id = gSwitchId;
    copy(neighbor_entry.ip_address, ip_address);

    sai_attribute_t neighbor_attr;
    neighbor_attr.id = SAI_NEIGHBOR_ENTRY_ATTR_ENCAP_INDEX;
    neighbor_attr.value.u32 = encap_index;

    status = sai_neighbor_api->set_neighbor_entry_attribute(&neighbor_entry, &neighbor_attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to update voq encap index for neighbor %s on %s, rv:%d",
                       ip_address.to_string().c_str(), alias.c_str(), status);
        return false;
    }

    SWSS_LOG_NOTICE("Updated voq encap index for neighbor %s on %s", ip_address.to_string().c_str(), alias.c_str());

    m_syncdNeighbors[neighborEntry].voq_encap_index = encap_index;

    return true;
}

void NeighOrch::updateSrv6Nexthop(const NextHopKey &nh, const sai_object_id_t &nh_id)
{
    if (nh_id != SAI_NULL_OBJECT_ID)
    {
        NextHopEntry next_hop_entry;
        next_hop_entry.next_hop_id = nh_id;
        next_hop_entry.ref_count = 0;
        next_hop_entry.nh_flags = 0;
        m_syncdNextHops[nh] = next_hop_entry;
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_SRV6_NEXTHOP);
    }
    else
    {
        assert(m_syncdNextHops[nh].ref_count == 0);
        gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_SRV6_NEXTHOP);
        m_syncdNextHops.erase(nh);
    }
}

bool NeighOrch::addZeroMacTunnelRoute(const NeighborEntry& entry, const MacAddress& mac)
{
    SWSS_LOG_INFO("Creating tunnel route for neighbor %s", entry.ip_address.to_string().c_str());
    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    NeighborUpdate update = {entry, mac, true};
    mux_orch->update(SUBJECT_TYPE_NEIGH_CHANGE, static_cast<void *>(&update));
    if (mux_orch->isStandaloneTunnelRouteInstalled(entry.ip_address))
    {
        setNeighbor(entry, { mac, false });
        return true;
    }

    return false;
}

bool NeighOrch::ifChangeInformRemoteNextHop(const string &alias, bool if_up)
{
    SWSS_LOG_ENTER();
    bool rc = true;
    Port inbp;
    gPortsOrch->getInbandPort(inbp);
    for (auto nbr = m_syncdNeighbors.begin(); nbr != m_syncdNeighbors.end(); ++nbr)
    {
        if (nbr->first.alias != alias)
        {
            continue;
        }
        SWSS_LOG_INFO("Found remote Neighbor %s on %s", nbr->first.ip_address.to_string().c_str(), alias.c_str());
        NextHopKey nhop = { nbr->first.ip_address, inbp.m_alias };

        if (if_up)
        {
            rc = clearNextHopFlag(nhop, NHFLAGS_IFDOWN);
        }
        else
        {
            rc = setNextHopFlag(nhop, NHFLAGS_IFDOWN);
        }
    }
    return rc;
}

void NeighOrch::clearBulkers()
{
    gNeighBulker.clear();
    gNextHopBulker.clear();
}
