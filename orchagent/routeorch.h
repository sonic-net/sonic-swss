#ifndef SWSS_ROUTEORCH_H
#define SWSS_ROUTEORCH_H

#include "orch.h"
#include "observer.h"
#include "switchorch.h"
#include "intfsorch.h"
#include "neighorch.h"
#include "vxlanorch.h"
#include "srv6orch.h"

#include "ipaddress.h"
#include "ipaddresses.h"
#include "ipprefix.h"
#include "nexthopgroupkey.h"
#include "bulker.h"
#include "fgnhgorch.h"
#include <map>
#include "zmqrouteorch.h"
#include "zmqrouteserver.h"
#include <unordered_map>

extern bool gRouteStateAsyncPublish;

/* Maximum next hop group number */
#define NHGRP_MAX_SIZE 128
/* Length of the Interface Id value in EUI64 format */
#define EUI64_INTF_ID_LEN 8

#define LOOPBACK_PREFIX     "Loopback"
#define VLAN_PREFIX         "Vlan"

struct NextHopGroupMemberEntry
{
    sai_object_id_t  next_hop_id; // next hop sai oid
    uint32_t         seq_id; // Sequence Id of nexthop in the group
};

typedef std::map<NextHopKey, NextHopGroupMemberEntry> NextHopGroupMembers;

struct NhgBase;

struct NextHopGroupEntry
{
    NextHopGroupEntry() :
        next_hop_group_id(SAI_NULL_OBJECT_ID),
        ref_count(0),
        nh_member_install_count(0),
        eligible_for_default_route_nh_swap(false),
        is_default_route_nh_swap(false)
    {
    }

    sai_object_id_t         next_hop_group_id;      // next hop group id
    int                     ref_count;              // reference count
    NextHopGroupMembers     nhopgroup_members;      // ids of members indexed by <ip_address, if_alias>
    NextHopGroupMembers     default_route_nhopgroup_members;      // ids of members indexed by <ip_address, if_alias>
    uint32_t                nh_member_install_count;
    bool                    eligible_for_default_route_nh_swap;
    bool                    is_default_route_nh_swap;
};

struct NextHopUpdate
{
    sai_object_id_t vrf_id;
    IpAddress destination;
    IpPrefix prefix;
    NextHopGroupKey nexthopGroup;
};

/*
 * Structure describing the next hop group used by a route.  As the next hop
 * groups can either be owned by RouteOrch or by NhgOrch, we have to keep track
 * of the next hop group index, as it is the one telling us which one owns it.
 */
struct RouteNhg
{
    NextHopGroupKey nhg_key;

    /*
     * Index of the next hop group used.  Filled only if referencing a
     * NhgOrch's owned next hop group.
     */
    std::string nhg_index;

    std::string context_index;

    /*
     * When a route is using a temporary single next hop (because the desired
     * NHG could not be created), this records the original desired NHG key.
     * Used to detect NHG membership changes and allow re-randomization.
     */
    NextHopGroupKey desired_nhg_key;

    /*
     * Key into NhgOrch::m_protNhgs for routes using a software-driven,
     * two-level protection NHG (primary_nh_count partitioning). Empty for
     * ECMP/non-protection routes.
     *
     * This does NOT replace nhg_key -- both are populated for a protected
     * route. nhg_key holds the route's full next-hop set across both roles,
     * unordered, so it cannot express the primary/standby split (a 2:2, a 1:3
     * and a plain ECMP route over the same next hops all yield the same
     * nhg_key). prot_nhg_key is the owning handle, the sharing identity for
     * refcounting, and part of operator== so a re-partition is seen as a change.
     *
     *   route kind        nhg_key            nhg_index  prot_nhg_key  group owned by
     *   single next hop   1 NH               -          -             n/a
     *   RouteOrch ECMP    >1 NH              -          -             m_syncdNextHopGroups
     *   NhgOrch-owned     >1 NH              set        -             NhgOrch::m_syncdNextHopGroups
     *   protection        full set, 2 roles  -          set           NhgOrch::m_protNhgs
     *
     * Consequently nhg_key.getSize() > 1 no longer implies an entry in
     * RouteOrch::m_syncdNextHopGroups. Dispatch on ownership (prot_nhg_key,
     * then nhg_index, then RouteOrch) before looking nhg_key up in that map --
     * see removeRoutePost() and the fine-grained transition in addRoutePost().
     *
     * Not currently supported: a protected route whose next hops are mux next
     * hops. The mux paths iterate the full nhg_key, which spans both roles.
     */
    std::string prot_nhg_key;

    RouteNhg() = default;
    RouteNhg(const NextHopGroupKey& key, const std::string& index,
             const std::string &context_index = "",
             const std::string &prot_key = "") :
        nhg_key(key), nhg_index(index), context_index(context_index),
        prot_nhg_key(prot_key) {}

    bool operator==(const RouteNhg& rnhg)
       { return ((nhg_key == rnhg.nhg_key) && (nhg_index == rnhg.nhg_index) &&
                 (context_index == rnhg.context_index) &&
                 (prot_nhg_key == rnhg.prot_nhg_key)); }
    bool operator!=(const RouteNhg& rnhg) { return !(*this == rnhg); }
};

struct NextHopObserverEntry;

/* Route destination key for a nexthop */
struct RouteKey
{
    sai_object_id_t vrf_id;
    IpPrefix prefix;

    bool operator < (const RouteKey& rhs) const
    {
        return (vrf_id <= rhs.vrf_id && prefix < rhs.prefix);
    }
};

/* NextHopGroupTable: NextHopGroupKey, NextHopGroupEntry */
typedef std::unordered_map<NextHopGroupKey, NextHopGroupEntry> NextHopGroupTable;
/* RouteTable: destination network, NextHopGroupKey */
typedef std::map<IpPrefix, RouteNhg> RouteTable;
/* RouteTables: vrf_id, RouteTable */
typedef std::map<sai_object_id_t, RouteTable> RouteTables;
/* LabelRouteTable: destination label, next hop address(es) */
typedef std::map<Label, RouteNhg> LabelRouteTable;
/* LabelRouteTables: vrf_id, LabelRouteTable */
typedef std::map<sai_object_id_t, LabelRouteTable> LabelRouteTables;
/* Host: vrf_id, IpAddress */
typedef std::pair<sai_object_id_t, IpAddress> Host;
/* NextHopObserverTable: Host, next hop observer entry */
typedef std::map<Host, NextHopObserverEntry> NextHopObserverTable;
/* Single Nexthop to Routemap */
typedef std::map<NextHopKey, std::set<RouteKey>> NextHopRouteTable;

struct NextHopObserverEntry
{
    RouteTable routeTable;
    list<Observer *> observers;
};

struct RouteBulkContext
{
    std::deque<sai_status_t>            object_statuses;    // Bulk statuses
    NextHopGroupKey                     tmp_next_hop;       // Temporary next hop
    NextHopGroupKey                     nhg;
    std::string                         nhg_index;
    std::string                         context_index;
    sai_object_id_t                     vrf_id;
    IpPrefix                            ip_prefix;
    bool                                excp_intfs_flag;
    // using_temp_nhg will track if the NhgOrch's owned NHG is temporary or not
    bool                                using_temp_nhg;
    bool                                fallback_to_default_route;
    std::vector<string>                 ipv;
    std::vector<string>                 alsv;
    std::vector<string>                 vni_labelv;
    std::vector<string>                 rmacv;
    bool                                vrf_group_flag;

    /*
     * Two-level protection NHG plumbing. Filled when protection NHGs are
     * supported and the APPL_DB route has 0 < primary_nh_count < total
     * nexthops. primary_nhg_key / standby_nhg_key partition the nexthops
     * into roles; prot_nhg_key is the outer NhgOrch-owned PROTECTION group.
     * The inner ECMPs are privately owned by the ProtNhg.
     */
    std::string                         prot_nhg_key;
    NextHopGroupKey                     primary_nhg_key;
    NextHopGroupKey                     standby_nhg_key;

    std::string                         key;       // Key in database table
    std::string                         protocol;  // Protocol string
    bool                                is_set;    // True if set operation

    Constraint                          retry_cst;

    RouteBulkContext(const std::string& key, bool is_set)
        : key(key), excp_intfs_flag(false), using_temp_nhg(false), is_set(is_set),
          fallback_to_default_route(false), retry_cst(DUMMY_CONSTRAINT)
    {
    }

    // Disable any copy constructors
    RouteBulkContext(const RouteBulkContext&) = delete;
    RouteBulkContext(RouteBulkContext&&) = delete;

    void clear()
    {
        object_statuses.clear();
        tmp_next_hop.clear();
        nhg.clear();
        ipv.clear();
        vrf_id = SAI_NULL_OBJECT_ID;
        excp_intfs_flag = false;
        using_temp_nhg = false;
        key.clear();
        protocol.clear();
        fallback_to_default_route = false;
        retry_cst = DUMMY_CONSTRAINT;
        prot_nhg_key.clear();
        primary_nhg_key.clear();
        standby_nhg_key.clear();
    }
};

struct LabelRouteBulkContext
{
    std::deque<sai_status_t>            object_statuses;    // Bulk statuses
    NextHopGroupKey                     tmp_next_hop;       // Temporary next hop
    NextHopGroupKey                     nhg;
    std::string                         nhg_index;
    sai_object_id_t                     vrf_id;
    Label                               label;
    bool                                excp_intfs_flag;
    uint8_t                             pop_count;
    // using_temp_nhg will track if the NhgOrch's owned NHG is temporary or not
    bool                                using_temp_nhg;

    LabelRouteBulkContext()
        : excp_intfs_flag(false), using_temp_nhg(false)
    {
    }

    // Disable any copy constructors
    LabelRouteBulkContext(const LabelRouteBulkContext&) = delete;
    LabelRouteBulkContext(LabelRouteBulkContext&&) = delete;

    void clear()
    {
        object_statuses.clear();
        tmp_next_hop.clear();
        nhg.clear();
        excp_intfs_flag = false;
        vrf_id = SAI_NULL_OBJECT_ID;
    }
};

class RouteOrch : public ZmqRouteOrch, public Subject
{
public:
    RouteOrch(DBConnector *db, vector<table_name_with_pri_t> &tableNames, SwitchOrch *switchOrch, NeighOrch *neighOrch, IntfsOrch *intfsOrch, VRFOrch *vrfOrch, FgNhgOrch *fgNhgOrch, Srv6Orch *srv6Orch, swss::ZmqRouteServer *zmqServer = nullptr);

    bool hasNextHopGroup(const NextHopGroupKey&) const;
    sai_object_id_t getNextHopGroupId(const NextHopGroupKey&);

    void attach(Observer *, const IpAddress&, sai_object_id_t vrf_id = gVirtualRouterId);
    void detach(Observer *, const IpAddress&, sai_object_id_t vrf_id = gVirtualRouterId);

    void increaseNextHopRefCount(const NextHopGroupKey&);
    void decreaseNextHopRefCount(const NextHopGroupKey&);
    bool isRefCounterZero(const NextHopGroupKey&) const;

    void flushRouteBulker() { gRouteBulker.flush(); }
    int getNextHopGroupRefCount(const NextHopGroupKey& key) { return m_syncdNextHopGroups[key].ref_count; }
    std::set<std::pair<NextHopGroupKey, sai_object_id_t>> &getBulkNhgReducedRefCnt() { return m_bulkNhgReducedRefCnt; }

    bool addNextHopGroup(const NextHopGroupKey&);
    bool removeNextHopGroup(const NextHopGroupKey&, const bool is_default_route_nh_swap=false);

    bool addRoute(RouteBulkContext& ctx, const NextHopGroupKey &nextHops);
    bool removeRoute(RouteBulkContext& ctx);
    bool addRoutePost(const RouteBulkContext& ctx, const NextHopGroupKey &nextHops);
    bool removeRoutePost(const RouteBulkContext& ctx);

    void addNextHopRoute(const NextHopKey&, const RouteKey&);
    void removeNextHopRoute(const NextHopKey&, const RouteKey&);
    bool updateNextHopRoutes(const NextHopKey&, uint32_t&);
    bool getRoutesForNexthop(std::set<RouteKey>&, const NextHopKey&);
    bool swapnexthopinNextHopGroup(sai_object_id_t next_hop_group_id, sai_object_id_t default_next_hop_id);

    bool validnexthopinNextHopGroup(const NextHopKey&, uint32_t&);
    bool invalidnexthopinNextHopGroup(const NextHopKey&, uint32_t&);
    bool validnexthopsinNextHopGroups(const std::vector<NextHopKey>&, uint32_t&);
    bool invalidnexthopsinNextHopGroups(const std::vector<NextHopKey>&, uint32_t&);
    /* Between begin and end, default route fallback of emptied groups is deferred to end */
    void beginNextHopBatch();
    void endNextHopBatch();

    bool createRemoteVtep(sai_object_id_t, const NextHopKey&);
    bool deleteRemoteVtep(sai_object_id_t, const NextHopKey&);
    bool removeOverlayNextHops(sai_object_id_t, const NextHopGroupKey&);

    void notifyNextHopChangeObservers(sai_object_id_t, const IpPrefix&, const NextHopGroupKey&, bool);
    const NextHopGroupKey getSyncdRouteNhgKey(sai_object_id_t vrf_id, const IpPrefix& ipPrefix);
    bool createFineGrainedNextHopGroup(sai_object_id_t &next_hop_group_id, vector<sai_attribute_t> &nhg_attrs);
    bool removeFineGrainedNextHopGroup(sai_object_id_t &next_hop_group_id);
    bool isRouteExists(sai_object_id_t vrf_id, const IpPrefix& prefix);
    bool removeRoutePrefix(const IpPrefix& prefix);

    void addLinkLocalRouteToMe(sai_object_id_t vrf_id, IpPrefix linklocal_prefix);
    void delLinkLocalRouteToMe(sai_object_id_t vrf_id, IpPrefix linklocal_prefix);
    std::string getLinkLocalEui64Addr(void);
    std::string getLinkLocalEui64Addr(const MacAddress &mac);

    unsigned int getNhgCount() { return m_nextHopGroupCount; }
    unsigned int getMaxNhgCount() { return m_maxNextHopGroupCount; }

    void increaseNextHopGroupCount();
    void decreaseNextHopGroupCount();
    bool checkNextHopGroupCount();
    const RouteTables& getSyncdRoutes() const { return m_syncdRoutes; }
    /* Point every route and label route using NhgOrch group nhg_index at nhg_id. */
    bool moveNhgIndexRoutes(const std::string& nhg_index, sai_object_id_t nhg_id);

    void flushResponses() override;

private:
    SwitchOrch *m_switchOrch;
    NeighOrch *m_neighOrch;
    IntfsOrch *m_intfsOrch;
    VRFOrch *m_vrfOrch;
    FgNhgOrch *m_fgNhgOrch;
    Srv6Orch *m_srv6Orch;

    unsigned int m_nextHopGroupCount;
    unsigned int m_maxNextHopGroupCount;
    bool m_resync;

    std::set<NextHopKey> v4_active_default_route_nhops;
    std::set<NextHopKey> v6_active_default_route_nhops;
    bool m_nhBatchActive = false;
    /* Groups emptied during a next hop batch: group key, true for IPv4 */
    std::vector<std::pair<NextHopGroupKey, bool>> m_pendingDefaultRouteSwaps;
    shared_ptr<DBConnector> m_stateDb;
    unique_ptr<swss::Table> m_stateDefaultRouteTb;

    RouteTables m_syncdRoutes;
    /* Host routes over a tunnel removed and created again in the current batch */
    std::set<std::pair<sai_object_id_t, IpPrefix>> m_tunnelHostRouteRecreates;
    LabelRouteTables m_syncdLabelRoutes;
    NextHopGroupTable m_syncdNextHopGroups;
    NextHopRouteTable m_nextHops;

    std::set<std::pair<NextHopGroupKey, sai_object_id_t>> m_bulkNhgReducedRefCnt;
    /* m_bulkNhgReducedRefCnt: nexthop, vrf_id */
    std::set<NextHopKey> m_bulkMplsNhReducedRefCnt;
    /* Protection NHGs whose refcount may have dropped to zero; removed once all posts ran. */
    std::set<std::string> m_bulkProtNhgReducedRefCnt;

    std::set<IpPrefix> m_SubnetDecapTermsCreated;
    ProducerStateTable m_appTunnelDecapTermProducer;
    std::vector<NextHopGroupKey> m_bulkSrv6NhgReducedVec;

    NextHopObserverTable m_nextHopObservers;

    EntityBulker<sai_route_api_t>           gRouteBulker;
    EntityBulker<sai_mpls_api_t>            gLabelRouteBulker;
    ObjectBulker<sai_next_hop_group_api_t>  gNextHopGroupMemberBulker;

    // Dedicated APPL_STATE_DB publisher for route state (publishAsync path).
    // Keep this distinct from Orch::m_publisher to avoid shadowing confusion.
    ResponsePublisher m_routeStatePublisher{"APPL_STATE_DB", /*buffered=*/false, gRouteStateAsyncPublish};

    void addTempRoute(RouteBulkContext& ctx, const NextHopGroupKey&);
    void addTempProtRoute(RouteBulkContext& ctx, const NextHopGroupKey &waiting);

    void addTempLabelRoute(LabelRouteBulkContext& ctx, const NextHopGroupKey&);
    bool addLabelRoute(LabelRouteBulkContext& ctx, const NextHopGroupKey&);
    bool removeLabelRoute(LabelRouteBulkContext& ctx);
    bool addLabelRoutePost(const LabelRouteBulkContext& ctx, const NextHopGroupKey &nextHops);
    bool removeLabelRoutePost(const LabelRouteBulkContext& ctx);

    void updateDefRouteState(string ip, bool add=false);

    void doTask(ConsumerBase& consumer);
    void doLabelTask(ConsumerBase& consumer);

    const NhgBase &getNhg(const std::string& nhg_index);

    void publishRouteState(const RouteBulkContext& ctx, const ReturnCode& status = ReturnCode(SAI_STATUS_SUCCESS));

    bool isVipRoute(const IpPrefix &ipPrefix, const NextHopGroupKey &nextHops);
    void createVipRouteSubnetDecapTerm(const IpPrefix &ipPrefix);
    void removeVipRouteSubnetDecapTerm(const IpPrefix &ipPrefix);
    bool addDefaultRouteNexthopsInNextHopGroup(NextHopGroupEntry& original_next_hop_group, std::set<NextHopKey>& default_route_next_hop_set);
    void updateDefaultRouteSwapSet(const NextHopGroupKey default_nhg_key, std::set<NextHopKey>& active_default_route_nhops);
    void incNhgRefCount(const std::string& nhg_index, const std::string &context_index = "");
    void decNhgRefCount(const std::string& nhg_index, const std::string &context_index = "");
    void releaseProtNhgRef(const std::string &prot_nhg_key);
    void deferProtNhgCleanup(const std::string &prot_nhg_key);
    void removeUnusedProtNhgs();
    bool isStandbyMuxNextHop(const NextHopGroupKey &nexthops);
    void increaseRouteNextHopRefCount(const NextHopGroupKey &nexthops);
    void decreaseRouteNextHopRefCount(const NextHopGroupKey &nexthops);
};

#endif /* SWSS_ROUTEORCH_H */
