#ifndef SWSS_NEIGHORCH_H
#define SWSS_NEIGHORCH_H

#include "orch.h"
#include "observer.h"
#include "portsorch.h"
#include "intfsorch.h"
#include "fdborch.h"

#include "ipaddress.h"
#include "nexthopkey.h"
#include "producerstatetable.h"
#include "schema.h"
#include "bfdorch.h"
#include "bulker.h"

#define NHFLAGS_IFDOWN                  0x1 // nexthop's outbound i/f is down

typedef NextHopKey NeighborEntry;

struct NextHopEntry
{
    sai_object_id_t     next_hop_id;    // next hop id
    int                 ref_count;      // reference count
    uint32_t            nh_flags;       // flags
};

struct NeighborData
{
    MacAddress    mac;
    bool          hw_configured = false; // False means, entry is not written to HW
    uint32_t      voq_encap_index = 0;
    bool          prefix_route = false; // True means full prefix route is created for this neighbor
};

/* NeighborTable: NeighborEntry, neighbor MAC address */
typedef map<NeighborEntry, NeighborData> NeighborTable;
/* Orders pointers to NeighborTable keys as the table orders the keys */
struct NeighborEntryPtrLess
{
    bool operator()(const NeighborEntry *a, const NeighborEntry *b) const { return *a < *b; }
};
/* (interface alias, MAC) -> the NeighborTable keys of that interface's neighbors with that MAC */
typedef map<pair<string, MacAddress>, set<const NeighborEntry *, NeighborEntryPtrLess>> NeighborMacIndex;
/* NextHopTable: NextHopKey, NextHopEntry */
typedef map<NextHopKey, NextHopEntry> NextHopTable;

struct NeighborUpdate
{
    NeighborEntry entry;
    MacAddress mac;
    bool add;
};

/* IPinIP tunnel next hop add/remove result */
enum class TunnelNhOpStatus
{
    CREATED,                  // SAI object newly created
    REUSED,                   // existing SAI object reused
    REMOVED,                  // SAI object removed
    STILL_REFERENCED,         // still in use, retry later
    OTHER_REGISTRANTS_REMAIN, // deregistered, SAI object kept
    SAI_FAILED                // SAI call failed, safe to retry
};

/*
 * Keeps track of neighbor entry information primarily for bulk operations
 */
struct NeighborContext
{
    NeighborEntry                       neighborEntry;              // neighbor entry to process
    std::deque<sai_status_t>            object_statuses;            // entity bulk statuses for neighbors
    MacAddress                          mac;                        // neighbor mac
    bool                                bulk_op = false;            // use bulker (only for mux use for now)
    sai_object_id_t                     next_hop_id;                // next hop id
    sai_status_t                        nexthop_status;             // next hop status

    NeighborContext(NeighborEntry neighborEntry)
        : neighborEntry(neighborEntry)
    {
    }

    NeighborContext(NeighborEntry neighborEntry, bool bulk_op)
        : neighborEntry(neighborEntry), bulk_op(bulk_op)
    {
    }
};

class NeighOrch : public Orch, public Subject, public Observer
{
public:
    NeighOrch(DBConnector *db, string tableName, IntfsOrch *intfsOrch, FdbOrch *fdbOrch, PortsOrch *portsOrch, DBConnector *chassisAppDb);
    ~NeighOrch();
    void detachObservers() override;

    bool hasSyncdNextHop(const NextHopKey&);
    bool ensureNextHop(const NextHopKey&);
    bool ensureLocalNextHop(const NextHopKey&);
    bool isNeighborResolved(const NextHopKey&);
    bool isDelayedNextHopCreation() const;
    bool addNextHop(NeighborContext& ctx);
    bool removeMplsNextHop(const NextHopKey&);

    sai_object_id_t getNextHopId(const NextHopKey&);
    sai_object_id_t getLocalNextHopId(const NextHopKey&);
    int getNextHopRefCount(const NextHopKey&);

    void increaseNextHopRefCount(const NextHopKey&, uint32_t count = 1);
    void decreaseNextHopRefCount(const NextHopKey&, uint32_t count = 1);

    bool getNeighborEntry(const NextHopKey&, NeighborEntry&, MacAddress&);
    bool getNeighborEntry(const IpAddress&, NeighborEntry&, MacAddress&);
    bool getNeighborEntry(const IpAddress&, string vrf_name, NeighborEntry&, MacAddress&);

    const NeighborTable& getNeighborTable() const { return m_syncdNeighbors; }

    bool enableNeighbor(const NeighborEntry&);
    bool disableNeighbor(const NeighborEntry&);
    bool enableNeighbors(std::list<NeighborContext>&);
    bool disableNeighbors(std::list<NeighborContext>&);
    bool isHwConfigured(const NeighborEntry&);
    void processFDBAdd(const FdbEntry &entry);
    void processFDBResolve(const FdbEntry &entry);
    void processFDBRemoteUpdate(const FdbEntry &entry);
    void processFDBRemoteDelete(const FdbEntry &entry);
    void updateTunnelHostRoute(sai_object_id_t vrf_id, const IpAddress &ip, bool present);

    sai_object_id_t addTunnelNextHop(const NextHopKey&);
    bool removeTunnelNextHop(const NextHopKey&);

    TunnelNhOpStatus addIpinipTunnelNextHop(const NextHopKey& nh, sai_object_id_t tunnel_id,
                                             sai_object_id_t& next_hop_id);
    TunnelNhOpStatus removeIpinipTunnelNextHop(const NextHopKey& nh);

    bool ifChangeInformNextHop(const string &, bool);
    
    bool isNextHopFlagSet(const NextHopKey &, const uint32_t);
    bool removeOverlayNextHop(const NextHopKey &);
    void update(SubjectType, void *);

    bool addInbandNeighbor(string alias, IpAddress ip_address);
    bool delInbandNeighbor(string alias, IpAddress ip_address);

    bool convertToPrefixBasedNbr(const NeighborEntry &neighborEntry, sai_object_id_t tunnel_nexthop_id = SAI_NULL_OBJECT_ID);
    bool isPrefixNeighbor(const NeighborEntry &neighborEntry) const;
    bool isPrefixNeighborNh(const NextHopKey &nextHopKey) const;

    void resolveNeighbor(const NeighborEntry &);
    void updateSrv6Nexthop(const NextHopKey &, const sai_object_id_t &);
    bool ifChangeInformRemoteNextHop(const string &, bool);
    void getMuxNeighborsForPort(string port_name, NeighborTable &m_neighbors);

    void clearBulkers();
    
    bool isNoHostRouteSupported();

private:
    PortsOrch *m_portsOrch;
    IntfsOrch *m_intfsOrch;
    FdbOrch *m_fdbOrch;
    ProducerStateTable m_appNeighResolveProducer;

    /* Add and erase entries, and change an entry's MAC, only through setNeighbor() and eraseNeighbor(): they keep m_neighborsByMac in step */
    NeighborTable m_syncdNeighbors;
    /* Lets an FDB event find the neighbors on its MAC without walking m_syncdNeighbors */
    NeighborMacIndex m_neighborsByMac;
    NextHopTable m_syncdNextHops;

    /* Registrant count per IPinIP tunnel NextHopKey (e.g. MuxOrch, TunnelDecapOrch) */
    std::map<NextHopKey, uint32_t> m_ipinipTunnelNextHopRegRefs;

    // Boot-time gate: defer a resolved neighbor's next-hop creation until a
    // route or group references it. Default false, read once at construction.
    bool m_delayedNextHopCreation = false;

    std::set<NextHopKey> m_neighborToResolve;
    /* Existing neighbors re-resolved by processFDBResolve(), awaiting a kernel update */
    std::set<NeighborEntry> m_neighborToRefresh;
    /* VLAN neighbors kept out of the SAI while their MAC is behind a VxLAN tunnel */
    std::set<NeighborEntry> m_tunnelMacNeighbors;
    /* Host routes (VRF, address) whose next hops are VxLAN tunnel next hops */
    std::set<std::pair<sai_object_id_t, IpAddress>> m_tunnelHostRoutes;

    void setNeighbor(const NeighborEntry &neighborEntry, const NeighborData &data);
    void eraseNeighbor(const NeighborEntry &neighborEntry);
    void unindexNeighbor(NeighborTable::const_iterator it);
    vector<NeighborEntry> getNeighborsByMac(const string &alias, const MacAddress &mac) const;

    bool hasTunnelHostRoute(const Port &vlan, const IpAddress &ip) const;
    bool isMacBehindTunnel(const string &alias, const MacAddress &mac);

    EntityBulker<sai_neighbor_api_t> gNeighBulker;
    ObjectBulker<sai_next_hop_api_t> gNextHopBulker;

    // Internal mux-aware read-only existence check (tunnel override OR own
    // syncd next hop). External callers must instead pick one of the intent
    // APIs: ensureNextHop/ensureLocalNextHop (check-before-use),
    // hasSyncdNextHop (read-only teardown), or isNeighborResolved.
    bool hasNextHop(const NextHopKey&);

    // On-demand creation (gate on): create a resolved neighbor's own next hop
    // the first time a route or group references it. Returns false (and does
    // nothing) when the gate is off or the neighbor is not yet resolved in
    // hardware.
    bool createDelayedNextHop(const NextHopKey&);

    bool removeNextHop(const IpAddress&, const string&);
    bool processBulkAddNextHop(NeighborContext&);

    bool addNeighbor(NeighborContext& ctx);
    bool removeNeighbor(NeighborContext& ctx, bool disable = false);
    bool processBulkEnableNeighbor(NeighborContext& ctx);
    bool processBulkDisableNeighbor(NeighborContext& ctx);

    bool setNextHopFlag(const NextHopKey &, const uint32_t);
    bool clearNextHopFlag(const NextHopKey &, const uint32_t);

    bool addPrefixRouteForNeighbor(const IpAddress& ip_address, string& alias,
                                    sai_object_id_t next_hop_id, bool is_active);
    bool removePrefixRouteForNeighbor(const IpAddress& ip_address, sai_object_id_t vrf_id);
    void processFDBFlushUpdate(const FdbFlushUpdate &);

    void doTask(Consumer &consumer);
    void doVoqSystemNeighTask(Consumer &consumer);

    unique_ptr<Table> m_tableVoqSystemNeighTable;
    unique_ptr<Table> m_stateSystemNeighTable;
    bool getSystemPortNeighEncapIndex(string &alias, IpAddress &ip, uint32_t &encap_index);
    bool addVoqEncapIndex(string &alias, IpAddress &ip, vector<sai_attribute_t> &neighbor_attrs);
    void voqSyncAddNeigh(string &alias, IpAddress &ip_address, const MacAddress &mac, sai_neighbor_entry_t &neighbor_entry);
    void voqSyncDelNeigh(string &alias, IpAddress &ip_address);
    bool updateVoqNeighborEncapIndex(const NeighborEntry &neighborEntry, uint32_t encap_index);
    void updateNextHop(const BfdUpdate&);

    bool resolveNeighborEntry(const NeighborEntry &, const MacAddress &);
    void clearResolvedNeighborEntry(const NeighborEntry &);
    void clearNeighborRefresh(const NeighborEntry &);

    bool addZeroMacTunnelRoute(const NeighborEntry &, const MacAddress &);
};

#endif /* SWSS_NEIGHORCH_H */
