#pragma once

#include <map>
#include <unordered_map>
#include <set>
#include <memory>

#include "request_parser.h"
#include "portsorch.h"
#include "tunneldecaporch.h"
#include "aclorch.h"
#include "neighorch.h"
#include "bulker.h"

enum MuxState
{
    MUX_STATE_INIT,
    MUX_STATE_ACTIVE,
    MUX_STATE_STANDBY,
    MUX_STATE_PENDING,
    MUX_STATE_FAILED,
};

enum MuxStateChange
{
    MUX_STATE_INIT_ACTIVE,
    MUX_STATE_INIT_STANDBY,
    MUX_STATE_ACTIVE_STANDBY,
    MUX_STATE_STANDBY_ACTIVE,
    MUX_STATE_UNKNOWN_STATE
};

enum MuxCableType
{
    ACTIVE_STANDBY,
    ACTIVE_ACTIVE
};

enum MuxNbrHandlerType
{
    NBR_HANDLER_HOST_ROUTE,
    NBR_HANDLER_PREFIX_BASED
};

struct MuxRouteBulkContext
{
    std::deque<sai_status_t>            object_statuses;            // Bulk statuses
    IpPrefix                            pfx;                        // Route prefix
    sai_object_id_t                     nh;                         // nexthop id

    MuxRouteBulkContext(IpPrefix pfx)
        : pfx(pfx)
    {
    }

    MuxRouteBulkContext(IpPrefix pfx, sai_object_id_t nh)
        : pfx(pfx), nh(nh)
    {
    }
};

extern size_t gMaxBulkSize;
extern sai_route_api_t* sai_route_api;

// Forward Declarations
class MuxOrch;
class MuxCableOrch;
class MuxStateOrch;

// Mux ACL Handler for adding/removing ACLs
class MuxAclHandler
{
public:
    MuxAclHandler(sai_object_id_t port, string alias);
    ~MuxAclHandler(void);

private:
    void createMuxAclTable(sai_object_id_t port, string strTable);
    void createMuxAclRule(shared_ptr<AclRulePacket> rule, string strTable);
    void bindAllPorts(AclTable &acl_table);

    sai_object_id_t port_ = SAI_NULL_OBJECT_ID;
    bool is_ingress_acl_ = true;
    string alias_;
};

// IP to nexthop index mapping
typedef std::map<IpAddress, sai_object_id_t> MuxNeighbor;

// Mux Neighbor Handler for adding/removing neighbors
class MuxNbrHandler
{
public:
    MuxNbrHandler() : gRouteBulker(sai_route_api, gMaxBulkSize) {};
    virtual ~MuxNbrHandler() = default;

    virtual bool enable(bool update_rt);
    virtual bool disable(sai_object_id_t);
    virtual void update(NextHopKey nh, sai_object_id_t, bool = true, MuxState = MuxState::MUX_STATE_INIT);

    virtual sai_object_id_t getNextHopId(const NextHopKey);
    MuxNeighbor getNeighbors() const { return neighbors_; };
    bool hasNeighbor(const IpAddress &ip) const
    {
        return neighbors_.count(ip) > 0;
    }
    string getAlias() const { return alias_; };
    void clearBulkers() { gRouteBulker.clear(); };
    virtual bool removeTunnelRouteEntry(const IpPrefix &pfx);
    virtual bool restoreTunnelRouteEntry(const IpPrefix &pfx, sai_object_id_t tunnel_nh_id, bool &restored);
    // True if a standby neighbor is reached through a tunnel route entry owned by this handler
    virtual bool usesTunnelRouteEntry() const { return true; }

protected:
    bool removeRoutes(std::list<MuxRouteBulkContext>& bulk_ctx_list);
    bool addRoutes(std::list<MuxRouteBulkContext>& bulk_ctx_list);
    bool setBulkRouteNH(std::list<MuxRouteBulkContext>& bulk_ctx_list);

    inline void updateTunnelRoute(NextHopKey, bool = true);

protected:
    MuxNeighbor neighbors_;
    std::set<IpPrefix> tunnel_routes_;
    string alias_;
    EntityBulker<sai_route_api_t> gRouteBulker;
};

// Mux Prefix-Based Neighbor Handler for adding/removing neighbors with prefix-based routing
class MuxPrefixBasedNbrHandler : public MuxNbrHandler
{
public:
    MuxPrefixBasedNbrHandler() = default;
    ~MuxPrefixBasedNbrHandler() override = default;

    bool enable(bool update_rt) override;
    bool disable(sai_object_id_t) override;
    void update(NextHopKey nh, sai_object_id_t, bool = true, MuxState = MuxState::MUX_STATE_INIT) override;
    bool removeTunnelRouteEntry(const IpPrefix &) override { return true; }
    bool restoreTunnelRouteEntry(const IpPrefix &pfx, sai_object_id_t, bool &restored) override
    {
        restored = true;
        return hasNeighbor(pfx.getIp());
    }
    bool usesTunnelRouteEntry() const override { return false; }
};

// Mux Cable object
class MuxCable
{
public:
    MuxCable(string name, IpPrefix& srv_ip4, IpPrefix& srv_ip6, IpAddress peer_ip, MuxCableType cable_type, MuxNbrHandlerType nbr_handler_type, IpPrefix slice_ip6 = IpPrefix("::/0"));

    bool isActive() const
    {
        return (state_ == MuxState::MUX_STATE_ACTIVE);
    }

    bool isStandby() const
    {
        return (state_ == MuxState::MUX_STATE_STANDBY);
    }

    bool removeTunnelRouteEntry(const IpPrefix &pfx)
    {
        return nbr_handler_->removeTunnelRouteEntry(pfx);
    }

    bool restoreTunnelRouteEntry(const IpPrefix &pfx, sai_object_id_t tunnel_nh_id, bool &restored)
    {
        if (isStandby())
        {
            return nbr_handler_->restoreTunnelRouteEntry(pfx, tunnel_nh_id, restored);
        }
        restored = true;
        return nbr_handler_->hasNeighbor(pfx.getIp());
    }

    bool hasNeighbor(const IpAddress &ip) const { return nbr_handler_->hasNeighbor(ip); }
    bool usesTunnelRouteEntry() const { return isStandby() && nbr_handler_->usesTunnelRouteEntry(); }

    using handler_pair = pair<MuxStateChange, bool (MuxCable::*)()>;
    using state_machine_handlers = map<MuxStateChange, bool (MuxCable::*)()>;

    void setState(string state);
    void rollbackStateChange();
    string getState();
    bool isStateChangeInProgress() { return st_chg_in_progress_; }
    bool isStateChangeFailed() { return st_chg_failed_; }

    bool isIpInSubnet(IpAddress ip);

    // Per-cable IPv6 slice prefix. "::/0" means no slice configured.
    bool hasSlicePrefix() const { return !slice_ip6_.getIp().isZero(); }
    const IpPrefix& getSlicePrefix() const { return slice_ip6_; }
    const IpPrefix& getServerIp6() const { return srv_ip6_; }
    const std::string& getMuxName() const { return mux_name_; }
    bool isIpInSlice(const IpAddress& ip) const
    {
        return (hasSlicePrefix() && !ip.isV4() && slice_ip6_.isAddressInSubnet(ip));
    }
    void updateNeighbor(NextHopKey nh, bool add);
    void updateRoutes();
    void updateRoutesForNextHop(NextHopKey nh);

    // Slice supernet route tracking (see refreshSliceRoute in muxorch.cpp).
    void refreshSliceRoute();
    sai_object_id_t getNextHopId(const NextHopKey nh)
    {
        return nbr_handler_->getNextHopId(nh);
    }

    MuxNbrHandlerType getNbrHandlerType() const
    {
        return nbr_handler_type_;
    }

private:
    bool stateActive();
    bool stateInitActive();
    bool stateStandby();

    bool aclHandler(sai_object_id_t port, string alias, bool add = true);
    bool nbrHandler(bool enable, bool update_routes = true);

    string mux_name_;
    MuxCableType cable_type_;
    MuxNbrHandlerType nbr_handler_type_;

    MuxState state_ = MuxState::MUX_STATE_INIT;
    MuxState prev_state_;
    bool st_chg_in_progress_ = false;
    bool st_chg_failed_ = false;

    IpPrefix srv_ip4_, srv_ip6_;
    IpAddress peer_ip4_;

    // "::/0" sentinel = no slice configured.
    IpPrefix slice_ip6_;

    // Nexthop OID the slice route points at; NULL when not installed.
    sai_object_id_t slice_route_nh_oid_ = SAI_NULL_OBJECT_ID;

    MuxOrch *mux_orch_;
    MuxCableOrch *mux_cb_orch_;
    MuxStateOrch *mux_state_orch_;

    shared_ptr<MuxAclHandler> acl_handler_ = { nullptr };
    unique_ptr<MuxNbrHandler> nbr_handler_;
    state_machine_handlers state_machine_handlers_;
};

const request_description_t mux_cfg_request_description = {
            { REQ_T_STRING },
            {
                { "state", REQ_T_STRING },
                { "server_ipv4", REQ_T_IP_PREFIX },
                { "server_ipv6", REQ_T_IP_PREFIX },
                { "address_ipv4", REQ_T_IP },
                { "soc_ipv4", REQ_T_IP_PREFIX },
                { "soc_ipv6", REQ_T_IP_PREFIX },
                { "cable_type", REQ_T_STRING },
                { "prober_type", REQ_T_STRING },
                { "neighbor_mode", REQ_T_STRING },
                { "server_ipv6_subnet", REQ_T_IP_PREFIX },
            },
            { }
};

typedef std::unique_ptr<MuxCable> MuxCable_T;
typedef std::map<std::string, MuxCable_T> MuxCableTb;
/* IPinIP tunnel next hops created/owned by MuxOrch, keyed by peer IP and
 * caching the SAI next-hop OID. Consumer reference counting (and the decision
 * of when teardown is safe) lives in NeighOrch's tunnel next-hop tracking. */
typedef std::map<IpAddress, sai_object_id_t> MuxTunnelNHs;
typedef std::map<NextHopKey, std::string> NextHopTb;
typedef std::map<IpPrefix, NextHopKey> MuxRouteTb;

class MuxCfgRequest : public Request
{
public:
    MuxCfgRequest() : Request(mux_cfg_request_description, '|') { }
};


class MuxOrch : public Orch2, public Observer, public Subject
{
public:
    MuxOrch(DBConnector *db, const std::vector<std::string> &tables, TunnelDecapOrch*, NeighOrch*, FdbOrch*);
    ~MuxOrch() override;
    void detachObservers() override;

    using handler_pair = pair<string, bool (MuxOrch::*) (const Request& )>;
    using handler_map = map<string, bool (MuxOrch::*) (const Request& )>;

    bool isMuxExists(const std::string& portName) const
    {
        return mux_cable_tb_.find(portName) != std::end(mux_cable_tb_);
    }

    MuxCable* getMuxCable(const std::string& portName)
    {
        return mux_cable_tb_.at(portName).get();
    }

    bool isSkipNeighbor(const IpAddress& nbr) const
    {
        return (skip_neighbors_.find(nbr) != skip_neighbors_.end());
    }

    // Get the port name for a skip neighbor, returns empty string if not found
    std::string getSkipNeighborPort(const IpAddress& nbr) const
    {
        auto it = skip_neighbors_.find(nbr);
        if (it != skip_neighbors_.end())
        {
            return it->second;
        }
        return "";
    }

    bool isMuxCablePrefixBased(const std::string& portName) const
    {
        if (!isMuxExists(portName))
        {
            return false;
        }
        return mux_cable_tb_.at(portName)->getNbrHandlerType() == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED;
    }

    MuxCable* findMuxCableInSubnet(IpAddress);

    MuxCable* findMuxCableBySlice(IpAddress);
    bool isSuppressedNeighbor(const IpAddress& ip, const std::string& port_name, MuxCable** out_cable = nullptr);
    bool isSliceConfigured() const { return sliced_cable_count_ > 0; }
    bool isMuxPortPrefixNbr(const IpAddress&, const MacAddress&, string&);
    bool isNeighborActive(const IpAddress&, const MacAddress&, string&);
    void update(SubjectType, void *);

    void addNexthop(NextHopKey, string = "");
    void removeNexthop(NextHopKey);
    bool containsNextHop(const NextHopKey&);
    bool isMuxNexthops(const NextHopGroupKey&);
    bool hasPrefixBasedMuxNexthop(const std::set<NextHopKey>&);
    string getNexthopMuxName(NextHopKey);
    sai_object_id_t getNextHopId(const NextHopKey&);

    sai_object_id_t createNextHopTunnel(std::string tunnelKey, IpAddress& ipAddr);
    bool removeNextHopTunnel(std::string tunnelKey, IpAddress& ipAddr);
    sai_object_id_t getNextHopTunnelId(std::string tunnelKey, IpAddress& ipAddr);
    sai_object_id_t getTunnelNextHopId();

    using Orch::doTask;
    void doTask(swss::SelectableTimer &timer) override;

    void updateRoute(const IpPrefix &pfx);
    bool updateMuxTunnelRoute(const IpPrefix &pfx, bool route_added);
    bool isMuxTunnelRouteNeeded(const IpPrefix &pfx) const;
    bool isStandaloneTunnelRouteInstalled(const IpAddress& neighborIp);
    bool isStandaloneTunnelNeighborTracked(const IpAddress& neighborIp) const;

    void enableCachingNeighborUpdate()
    {
        enable_cache_neigh_updates_ = true;
    }
    void disableCachingNeighborUpdate()
    {
        enable_cache_neigh_updates_ = false;
    }
    void updateCachedNeighbors();
    bool getMuxPort(const MacAddress&, const string&, string&);

private:
    using Orch2::doTask;
    virtual bool addOperation(const Request& request);
    virtual bool delOperation(const Request& request);

    bool handleMuxCfg(const Request&);
    bool handlePeerSwitch(const Request&);

    void updateNeighbor(const NeighborUpdate&);
    void updateFdb(const FdbUpdate&);

    // Helper function to convert neighbor to MUX neighbor
    bool convertNeighborToMux(const NeighborEntry& neighbor_entry, const string& port_name, const string& context);

    /***
     * Methods for managing tunnel routes for neighbor IPs not associated
     * with a specific mux cable
    ***/
    bool createStandaloneTunnelRoute(IpAddress neighborIp);
    void removeStandaloneTunnelRoute(IpAddress neighborIp);
    bool tryRestoreMuxTunnelRoute(const IpPrefix &pfx);
    void retryPendingTunnelRouteRestores();
    void updateRestoreTimer();

    void addSkipNeighbors(const std::set<IpAddress> &neighbors, const std::string& port_name)
    {
        for (const auto& nbr : neighbors)
        {
            skip_neighbors_[nbr] = port_name;
        }
    }

    void removeSkipNeighbors(const std::set<IpAddress> &neighbors)
    {
        for (const IpAddress &neighbor : neighbors)
        {
            skip_neighbors_.erase(neighbor);
        }
    }

    IpAddress mux_peer_switch_ = 0x0;
    sai_object_id_t mux_tunnel_id_ = SAI_NULL_OBJECT_ID;

    MuxCableTb mux_cable_tb_;
    MuxTunnelNHs mux_tunnel_nh_;
    NextHopTb mux_nexthop_tb_;

    handler_map handler_map_;

    TunnelDecapOrch *decap_orch_;
    NeighOrch *neigh_orch_;
    FdbOrch *fdb_orch_;

    MuxCfgRequest request_;
    std::set<IpAddress> standalone_tunnel_neighbors_;
    std::set<IpAddress> standalone_zero_mac_neighbors_;
    std::set<IpPrefix> pending_tunnel_route_restores_;
    swss::SelectableTimer *restore_timer_ = nullptr;
    bool restore_timer_armed_ = false;
    std::map<IpAddress, std::string> skip_neighbors_;
    // NHs disabled in SAI due to slice port-affinity; MAC kept for FDB-move lookup.
    std::map<NeighborEntry, MacAddress> suppressed_neighbors_;
    size_t sliced_cable_count_ = 0;

    bool enable_cache_neigh_updates_ = false;
    std::vector<NeighborUpdate> cached_neigh_updates_;

    bool prefix_nbrs_supported_ = true;

    std::unique_ptr<Table> state_mux_cable_table_;
};

const request_description_t mux_cable_request_description = {
            { REQ_T_STRING },
            {
                { "state",  REQ_T_STRING },
            },
            { "state" }
};

class MuxCableRequest : public Request
{
public:
    MuxCableRequest() : Request(mux_cable_request_description, ':') { }
};

class MuxCableOrch : public Orch2
{
public:
    MuxCableOrch(DBConnector *db, DBConnector *sdb, const std::string& tableName);

    void updateMuxState(string portName, string muxState);
    void updateMuxMetricState(string portName, string muxState, bool start);
    void addTunnelRoute(const NextHopKey &nhKey);
    void removeTunnelRoute(const NextHopKey &nhKey);

private:
    virtual bool addOperation(const Request& request);
    virtual bool delOperation(const Request& request);

    unique_ptr<Table> mux_table_;
    MuxCableRequest request_;
    swss::Table mux_metric_table_;
    ProducerStateTable app_tunnel_route_table_;
};

const request_description_t mux_state_request_description = {
            { REQ_T_STRING },
            {
                { "state",  REQ_T_STRING },
                { "read_side", REQ_T_STRING },
                { "active_side", REQ_T_STRING },
            },
            { "state" }
};

class MuxStateRequest : public Request
{
public:
    MuxStateRequest() : Request(mux_state_request_description, '|') { }
};

class MuxStateOrch : public Orch2
{
public:
    MuxStateOrch(DBConnector *db, const std::string& tableName);

    void updateMuxState(string portName, string muxState);

private:
    virtual bool addOperation(const Request& request);
    virtual bool delOperation(const Request& request);

    swss::Table mux_state_table_;
    MuxStateRequest request_;
};
