#include <cassert>
#include <string>
#include <vector>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <stdexcept>
#include <inttypes.h>
#include <math.h>
#include <chrono>
#include <time.h>

#include "sai.h"
#include "ipaddress.h"
#include "ipaddresses.h"
#include "orch.h"
#include "request_parser.h"
#include "muxorch.h"
#include "directory.h"
#include "swssnet.h"
#include "crmorch.h"
#include "neighorch.h"
#include "portsorch.h"
#include "aclorch.h"
#include "routeorch.h"
#include "fdborch.h"
#include "qosorch.h"
#include "timer.h"
#include "warm_restart.h"

/* Global variables */
extern Directory<Orch*> gDirectory;
extern CrmOrch *gCrmOrch;
extern NeighOrch *gNeighOrch;
extern RouteOrch *gRouteOrch;
extern AclOrch *gAclOrch;
extern PortsOrch *gPortsOrch;
extern FdbOrch *gFdbOrch;
extern QosOrch *gQosOrch;
extern MuxOrch *gMuxOrch;

extern sai_object_id_t gVirtualRouterId;
extern sai_object_id_t  gUnderlayIfId;
extern sai_object_id_t gSwitchId;
extern sai_route_api_t* sai_route_api;
extern sai_tunnel_api_t* sai_tunnel_api;
extern sai_next_hop_api_t* sai_next_hop_api;
extern sai_router_interface_api_t* sai_router_intfs_api;

/* Constants */
#define MUX_ACL_TABLE_NAME INGRESS_TABLE_DROP
#define MUX_ACL_RULE_NAME "mux_acl_rule"
#define MUX_HW_STATE_UNKNOWN "unknown"
#define MUX_HW_STATE_ERROR "error"

const map<std::pair<MuxState, MuxState>, MuxStateChange> muxStateTransition =
{
    { { MuxState::MUX_STATE_INIT, MuxState::MUX_STATE_ACTIVE}, MuxStateChange::MUX_STATE_INIT_ACTIVE
    },

    { { MuxState::MUX_STATE_INIT, MuxState::MUX_STATE_STANDBY}, MuxStateChange::MUX_STATE_INIT_STANDBY
    },

    { { MuxState::MUX_STATE_ACTIVE, MuxState::MUX_STATE_STANDBY}, MuxStateChange::MUX_STATE_ACTIVE_STANDBY
    },

    { { MuxState::MUX_STATE_STANDBY, MuxState::MUX_STATE_ACTIVE}, MuxStateChange::MUX_STATE_STANDBY_ACTIVE
    },
};

const map <MuxState, string> muxStateValToString =
{
    { MuxState::MUX_STATE_ACTIVE, "active" },
    { MuxState::MUX_STATE_STANDBY, "standby" },
    { MuxState::MUX_STATE_INIT, "init" },
    { MuxState::MUX_STATE_FAILED, "failed" },
    { MuxState::MUX_STATE_PENDING, "pending" },
};

const map <string, MuxState> muxStateStringToVal =
{
    { "active", MuxState::MUX_STATE_ACTIVE },
    { "standby", MuxState::MUX_STATE_STANDBY },
    { "unknown", MuxState::MUX_STATE_STANDBY },
    { "init", MuxState::MUX_STATE_INIT },
    { "failed", MuxState::MUX_STATE_FAILED },
    { "pending", MuxState::MUX_STATE_PENDING },
};

static inline MuxStateChange mux_state_change (MuxState prev, MuxState curr)
{
    auto key = std::make_pair(prev, curr);
    if (muxStateTransition.find(key) != muxStateTransition.end())
    {
        return muxStateTransition.at(key);
    }

    return MuxStateChange::MUX_STATE_UNKNOWN_STATE;
}

static sai_status_t create_route(IpPrefix &pfx, sai_object_id_t nh)
{
    sai_route_entry_t route_entry;
    route_entry.switch_id = gSwitchId;
    route_entry.vr_id = gVirtualRouterId;
    copy(route_entry.destination, pfx);
    subnet(route_entry.destination, route_entry.destination);

    sai_attribute_t attr;
    vector<sai_attribute_t> attrs;

    attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
    attrs.push_back(attr);

    attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    attr.value.oid = nh;
    attrs.push_back(attr);

    sai_status_t status = sai_route_api->create_route_entry(&route_entry, (uint32_t)attrs.size(), attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        if (status == SAI_STATUS_ITEM_ALREADY_EXISTS) {
            SWSS_LOG_NOTICE("Tunnel route to %s already exists", pfx.to_string().c_str());
            return status;
        }
        SWSS_LOG_ERROR("Failed to create tunnel route %s,nh %" PRIx64 " rv:%d",
                pfx.getIp().to_string().c_str(), nh, status);
        return status;
    }

    if (route_entry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_ROUTE);
    }
    else
    {
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_ROUTE);
    }

    SWSS_LOG_NOTICE("Created tunnel route to %s ", pfx.to_string().c_str());
    return status;
}

static sai_status_t remove_route(IpPrefix &pfx)
{
    sai_route_entry_t route_entry;
    route_entry.switch_id = gSwitchId;
    route_entry.vr_id = gVirtualRouterId;
    copy(route_entry.destination, pfx);
    subnet(route_entry.destination, route_entry.destination);

    sai_status_t status = sai_route_api->remove_route_entry(&route_entry);
    if (status != SAI_STATUS_SUCCESS)
    {
        if (status == SAI_STATUS_ITEM_NOT_FOUND) {
            SWSS_LOG_NOTICE("Tunnel route to %s already removed", pfx.to_string().c_str());
            return SAI_STATUS_SUCCESS;
        }
        SWSS_LOG_ERROR("Failed to remove tunnel route %s, rv:%d",
                        pfx.getIp().to_string().c_str(), status);
        return status;
    }

    if (route_entry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_ROUTE);
    }
    else
    {
        gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_ROUTE);
    }

    SWSS_LOG_NOTICE("Removed tunnel route to %s ", pfx.to_string().c_str());
    return status;
}

/**
 * @brief sets the given route to point to the given nexthop
 * @param pfx IpPrefix of the route
 * @param nexthop NextHopKey of the nexthop
 * @return SAI_STATUS_SUCCESS on success
 */
static sai_status_t set_route(const IpPrefix& pfx, sai_object_id_t next_hop_id, bool mux_prefix_route=false)
{
    /* set route entry to point to nh */
    sai_route_entry_t route_entry;
    sai_attribute_t route_attr;

    route_entry.vr_id = gVirtualRouterId;
    route_entry.switch_id = gSwitchId;
    copy(route_entry.destination, pfx);

    route_attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    route_attr.value.oid = next_hop_id;

    sai_status_t status = sai_route_api->set_route_entry_attribute(&route_entry, &route_attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set route entry %s nh %" PRIx64 " rv:%d",
                pfx.to_string().c_str(), next_hop_id, status);
    }

    if (mux_prefix_route)
    {
        route_attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        route_attr.value.s32 = SAI_PACKET_ACTION_FORWARD;

        // set the PACKET_ACTION_FORWARD attrib
        status = sai_route_api->set_route_entry_attribute(&route_entry, &route_attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to set route entry action forward %s rv:%d",
                    pfx.to_string().c_str(), status);
        }
    }
    return status;
}

static sai_object_id_t create_tunnel(
    const IpAddress* p_dst_ip,
    const IpAddress* p_src_ip,
    sai_object_id_t tc_to_dscp_map_id,
    sai_object_id_t tc_to_queue_map_id,
    string dscp_mode_name,
    const string& ecn_mode_name,
    const string& encap_ecn_mode_name)
{
    sai_status_t status;

    sai_attribute_t attr;
    sai_object_id_t overlay_if;
    vector<sai_attribute_t> tunnel_attrs;
    vector<sai_attribute_t> overlay_intf_attrs;

    sai_attribute_t overlay_intf_attr;
    overlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
    overlay_intf_attr.value.oid = gVirtualRouterId;
    overlay_intf_attrs.push_back(overlay_intf_attr);

    overlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    overlay_intf_attr.value.s32 = SAI_ROUTER_INTERFACE_TYPE_LOOPBACK;
    overlay_intf_attrs.push_back(overlay_intf_attr);

    status = sai_router_intfs_api->create_router_interface(&overlay_if, gSwitchId, (uint32_t)overlay_intf_attrs.size(), overlay_intf_attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        throw std::runtime_error("Can't create overlay interface");
    }

    attr.id = SAI_TUNNEL_ATTR_TYPE;
    attr.value.s32 = SAI_TUNNEL_TYPE_IPINIP;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_ATTR_OVERLAY_INTERFACE;
    attr.value.oid = overlay_if;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_ATTR_UNDERLAY_INTERFACE;
    attr.value.oid = gUnderlayIfId;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_ATTR_PEER_MODE;
    attr.value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_MODE;
    attr.value.s32 = SAI_TUNNEL_TTL_MODE_PIPE_MODEL;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_ATTR_DECAP_TTL_MODE;
    attr.value.s32 = SAI_TUNNEL_TTL_MODE_PIPE_MODEL;
    tunnel_attrs.push_back(attr);

    if (dscp_mode_name == "uniform" || dscp_mode_name == "pipe")
    {
        sai_tunnel_dscp_mode_t dscp_mode;
        if (dscp_mode_name == "uniform")
        {
            dscp_mode = SAI_TUNNEL_DSCP_MODE_UNIFORM_MODEL;
        }
        else
        {
            dscp_mode = SAI_TUNNEL_DSCP_MODE_PIPE_MODEL;
        }
        attr.id = SAI_TUNNEL_ATTR_ENCAP_DSCP_MODE;
        attr.value.s32 = dscp_mode;
        tunnel_attrs.push_back(attr);

        attr.id = SAI_TUNNEL_ATTR_DECAP_DSCP_MODE;
        attr.value.s32 = dscp_mode;
        tunnel_attrs.push_back(attr);
    }

    /* ECN: same semantics as TunnelDecapOrch::addDecapTunnel (CONFIG TUNNEL / APP TUNNEL_DECAP_TABLE) */
    if (ecn_mode_name == "copy_from_outer")
    {
        attr.id = SAI_TUNNEL_ATTR_DECAP_ECN_MODE;
        attr.value.s32 = SAI_TUNNEL_DECAP_ECN_MODE_COPY_FROM_OUTER;
        tunnel_attrs.push_back(attr);
    }
    else if (ecn_mode_name == "standard")
    {
        attr.id = SAI_TUNNEL_ATTR_DECAP_ECN_MODE;
        attr.value.s32 = SAI_TUNNEL_DECAP_ECN_MODE_STANDARD;
        tunnel_attrs.push_back(attr);
    }
    else if (!ecn_mode_name.empty())
    {
        SWSS_LOG_ERROR("Invalid mux tunnel ecn_mode '%s'", ecn_mode_name.c_str());
    }

    if (encap_ecn_mode_name == "standard")
    {
        attr.id = SAI_TUNNEL_ATTR_ENCAP_ECN_MODE;
        attr.value.s32 = SAI_TUNNEL_ENCAP_ECN_MODE_STANDARD;
        tunnel_attrs.push_back(attr);
    }
    else if (!encap_ecn_mode_name.empty())
    {
        SWSS_LOG_ERROR("Unsupported mux tunnel encap_ecn_mode '%s'", encap_ecn_mode_name.c_str());
    }

    attr.id = SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_DROP;
    tunnel_attrs.push_back(attr);

    if (p_src_ip != nullptr)
    {
        attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
        copy(attr.value.ipaddr, p_src_ip->to_string());
        tunnel_attrs.push_back(attr);
    }

    if (p_dst_ip != nullptr)
    {
        attr.id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
        copy(attr.value.ipaddr, p_dst_ip->to_string());
        tunnel_attrs.push_back(attr);
    }

    // DSCP rewriting
    if (tc_to_dscp_map_id != SAI_NULL_OBJECT_ID)
    {
        attr.id = SAI_TUNNEL_ATTR_ENCAP_QOS_TC_AND_COLOR_TO_DSCP_MAP;
        attr.value.oid = tc_to_dscp_map_id;
        tunnel_attrs.push_back(attr);
    }

    // TC remapping
    if (tc_to_queue_map_id != SAI_NULL_OBJECT_ID)
    {
        attr.id = SAI_TUNNEL_ATTR_ENCAP_QOS_TC_TO_QUEUE_MAP;
        attr.value.oid = tc_to_queue_map_id;
        tunnel_attrs.push_back(attr);
    }

    sai_object_id_t tunnel_id;
    status = sai_tunnel_api->create_tunnel(&tunnel_id, gSwitchId, (uint32_t)tunnel_attrs.size(), tunnel_attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        throw std::runtime_error("Can't create a tunnel object");
    }

    return tunnel_id;
}

MuxCable::MuxCable(string name, IpPrefix& srv_ip4, IpPrefix& srv_ip6, IpAddress peer_ip, MuxCableType cable_type, MuxNbrHandlerType nbr_handler_type, IpPrefix slice_ip6)
         :mux_name_(name), srv_ip4_(srv_ip4), srv_ip6_(srv_ip6), peer_ip4_(peer_ip), slice_ip6_(slice_ip6), cable_type_(cable_type), nbr_handler_type_(nbr_handler_type)
{
    mux_orch_ = gDirectory.get<MuxOrch*>();
    mux_cb_orch_ = gDirectory.get<MuxCableOrch*>();
    mux_state_orch_ = gDirectory.get<MuxStateOrch*>();

    // Create handler based on nbr_handler_type
    if (nbr_handler_type_ == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED)
    {
        SWSS_LOG_NOTICE("Creating MuxPrefixBasedNbrHandler for %s", name.c_str());
        nbr_handler_ = std::make_unique<MuxPrefixBasedNbrHandler>();
    }
    else
    {
        SWSS_LOG_NOTICE("Creating MuxNbrHandler for %s", name.c_str());
        nbr_handler_ = std::make_unique<MuxNbrHandler>();
    }

    state_machine_handlers_.insert(handler_pair(MUX_STATE_INIT_ACTIVE, &MuxCable::stateInitActive));
    state_machine_handlers_.insert(handler_pair(MUX_STATE_STANDBY_ACTIVE, &MuxCable::stateActive));
    state_machine_handlers_.insert(handler_pair(MUX_STATE_INIT_STANDBY, &MuxCable::stateStandby));
    state_machine_handlers_.insert(handler_pair(MUX_STATE_ACTIVE_STANDBY, &MuxCable::stateStandby));

    if (WarmStart::isWarmStart()) {
        /* Warmboot case, Set initial state to "init" 
         * State will be updated to previous value upon APP DB sync
         */
        state_ = MuxState::MUX_STATE_INIT;
    }
    else
    {
        /* Set initial state to "standby" */
        stateStandby();
        state_ = MuxState::MUX_STATE_STANDBY;
    }
}

bool MuxCable::stateInitActive()
{
    SWSS_LOG_INFO("Set state to Active from %s", muxStateValToString.at(state_).c_str());

    if (!nbrHandler(true, false))
    {
        return false;
    }

    refreshSliceRoute();
    return true;
}

bool MuxCable::stateActive()
{
    SWSS_LOG_INFO("Set state to Active for %s", mux_name_.c_str());

    Port port;
    if (!gPortsOrch->getPort(mux_name_, port))
    {
        SWSS_LOG_NOTICE("Port %s not found in port table", mux_name_.c_str());
        return false;
    }

    if (!aclHandler(port.m_port_id, mux_name_, false))
    {
        SWSS_LOG_INFO("Remove ACL drop rule failed for %s", mux_name_.c_str());
        return false;
    }

    if (!nbrHandler(true))
    {
        return false;
    }

    refreshSliceRoute();
    return true;
}

bool MuxCable::stateStandby()
{
    SWSS_LOG_INFO("Set state to Standby for %s", mux_name_.c_str());

    Port port;
    if (!gPortsOrch->getPort(mux_name_, port))
    {
        SWSS_LOG_NOTICE("Port %s not found in port table", mux_name_.c_str());
        return false;
    }

    if (!nbrHandler(false))
    {
        return false;
    }

    refreshSliceRoute();

    if (!aclHandler(port.m_port_id, mux_name_))
    {
        SWSS_LOG_INFO("Add ACL drop rule failed for %s", mux_name_.c_str());
        return false;
    }

    return true;
}

void MuxCable::setState(string new_state)
{
    SWSS_LOG_NOTICE("[%s] Set MUX state from %s to %s", mux_name_.c_str(),
                     muxStateValToString.at(state_).c_str(), new_state.c_str());

    MuxState ns = muxStateStringToVal.at(new_state);

    /* Update new_state to handle unknown state */
    new_state = muxStateValToString.at(ns);

    auto it = muxStateTransition.find(make_pair(state_, ns));
    if (it ==  muxStateTransition.end())
    {
        // Update HW Mux cable state anyways
        mux_cb_orch_->updateMuxState(mux_name_, new_state);
        if (strcmp(new_state.c_str(), muxStateValToString.at(state_).c_str()) == 0)
        {
            SWSS_LOG_NOTICE("[%s] Maintaining current MUX state", mux_name_.c_str());
        }
        else
        {
            SWSS_LOG_ERROR("State transition from %s to %s is not-handled ",
                            muxStateValToString.at(state_).c_str(), new_state.c_str());
        }
        return;
    }

    mux_cb_orch_->updateMuxMetricState(mux_name_, new_state, true);

    prev_state_ = state_;
    state_ = ns;

    st_chg_in_progress_ = true;

    if (!(this->*(state_machine_handlers_[it->second]))())
    {
        //Reset back to original state
        state_ = prev_state_;
        st_chg_in_progress_ = false;
        st_chg_failed_ = true;
        throw std::runtime_error("Failed to handle state transition");
    }

    mux_cb_orch_->updateMuxMetricState(mux_name_, new_state, false);

    st_chg_in_progress_ = false;
    st_chg_failed_ = false;
    SWSS_LOG_INFO("Changed state to %s", new_state.c_str());

    mux_cb_orch_->updateMuxState(mux_name_, new_state);
    return;
}

void MuxCable::rollbackStateChange()
{
    if (prev_state_ == MuxState::MUX_STATE_FAILED || prev_state_ == MuxState::MUX_STATE_PENDING)
    {
        SWSS_LOG_ERROR("[%s] Rollback to %s not supported", mux_name_.c_str(),
                            muxStateValToString.at(prev_state_).c_str());
        return;
    }
    SWSS_LOG_WARN("[%s] Rolling back state change to %s", mux_name_.c_str(),
                     muxStateValToString.at(prev_state_).c_str());
    mux_cb_orch_->updateMuxMetricState(mux_name_, muxStateValToString.at(prev_state_), true);
    st_chg_in_progress_ = true;
    state_ = prev_state_;
    bool success = false;

    nbr_handler_->clearBulkers();
    gNeighOrch->clearBulkers();

    switch (prev_state_)
    {
        case MuxState::MUX_STATE_ACTIVE:
            success = stateActive();
            break;
        case MuxState::MUX_STATE_INIT:
        case MuxState::MUX_STATE_STANDBY:
            success = stateStandby();
            break;
        case MuxState::MUX_STATE_FAILED:
        case MuxState::MUX_STATE_PENDING:
            // Check at the start of the function means we will never reach here
            SWSS_LOG_ERROR("[%s] Rollback to %s not supported", mux_name_.c_str(),
                                muxStateValToString.at(prev_state_).c_str());
            return;
    }
    st_chg_in_progress_ = false;
    if (success)
    {
        st_chg_failed_ = false;
    }
    else
    {
        st_chg_failed_ = true;
        SWSS_LOG_ERROR("[%s] Rollback to %s failed",
                        mux_name_.c_str(), muxStateValToString.at(prev_state_).c_str());
    }
    mux_cb_orch_->updateMuxMetricState(mux_name_, muxStateValToString.at(state_), false);
    mux_cb_orch_->updateMuxState(mux_name_, muxStateValToString.at(state_));
}

string MuxCable::getState()
{
    SWSS_LOG_INFO("Get state request for %s, state %s",
                   mux_name_.c_str(), muxStateValToString.at(state_).c_str());

    return (muxStateValToString.at(state_));
}

bool MuxCable::aclHandler(sai_object_id_t port, string alias, bool add)
{
    if (cable_type_ == MuxCableType::ACTIVE_ACTIVE)
    {
        SWSS_LOG_INFO("Skip programming ACL for mux port %s, cable type %d, add %d", alias.c_str(), cable_type_, add);
        return true;
    }
    if (add)
    {
        acl_handler_ = make_shared<MuxAclHandler>(port, alias);
    }
    else
    {
        acl_handler_.reset();
    }

    return true;
}

bool MuxCable::isIpInSubnet(IpAddress ip)
{
    if (ip.isV4())
    {
        return (srv_ip4_.isAddressInSubnet(ip));
    }
    else
    {
        return (srv_ip6_.isAddressInSubnet(ip));
    }
}

bool MuxCable::nbrHandler(bool enable, bool update_rt)
{
    bool ret;
    SWSS_LOG_NOTICE("Processing neighbors for mux %s, enable %d, state %d",
                     mux_name_.c_str(), enable, state_);
    if (enable)
    {
        ret = nbr_handler_->enable(update_rt);
        // Loop through all routes with nexthops through this mux cable when changing state
        updateRoutes();
    }
    else
    {
        sai_object_id_t tnh = mux_orch_->createNextHopTunnel(MUX_TUNNEL, peer_ip4_);
        if (tnh == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_INFO("Null NH object id, retry for %s", peer_ip4_.to_string().c_str());
            return false;
        }
        // Loop through all routes with nexthops through this mux cable when changing state
        updateRoutes();
        ret = nbr_handler_->disable(tnh);
    }
    return ret;
}

void MuxCable::updateNeighbor(NextHopKey nh, bool add)
{
    SWSS_LOG_NOTICE("Processing update on neighbor %s for mux %s, add %d, state %d",
                     nh.ip_address.to_string().c_str(), mux_name_.c_str(), add, state_);

    sai_object_id_t tnh = mux_orch_->getNextHopTunnelId(MUX_TUNNEL, peer_ip4_);
    nbr_handler_->update(nh, tnh, add, state_);
    if (add)
    {
        mux_orch_->addNexthop(nh, mux_name_);
    }
    else if (mux_name_ == mux_orch_->getNexthopMuxName(nh))
    {
        mux_orch_->removeNexthop(nh);
    }
    updateRoutesForNextHop(nh);

    // Anchor neighbor changed: refresh the slice route to track its nexthop.
    if (hasSlicePrefix() && nh.ip_address == srv_ip6_.getIp())
    {
        refreshSliceRoute();
    }
}

/**
 * @brief updates all routes pointing to the cables neighbor list
 */
void MuxCable::updateRoutes()
{
    MuxNeighbor neighbors = nbr_handler_->getNeighbors();
    string alias = nbr_handler_->getAlias();
    for (auto nh = neighbors.begin(); nh != neighbors.end(); nh ++)
    {
        std::set<RouteKey> routes;
        NextHopKey nhkey(nh->first, alias);
        if (gRouteOrch->getRoutesForNexthop(routes, nhkey))
        {
            for (auto rt = routes.begin(); rt != routes.end(); rt++)
            {
                SWSS_LOG_NOTICE("Checking route %s for multi-mux nexthops",
                              rt->prefix.to_string().c_str());
                mux_orch_->updateRoute(rt->prefix);
            }
        }
    }
}

/**
 * @brief updates routes for given nexthop if part of multi-mux route
 * @param nh NextHopKey to search routes
 */
void MuxCable::updateRoutesForNextHop(NextHopKey nh)
{
    std::set<RouteKey> routes;
    if (gRouteOrch->getRoutesForNexthop(routes, nh))
    {
        SWSS_LOG_NOTICE("Updating multi-mux routes with nexthop: %s",
                        nh.ip_address.to_string().c_str());
        for (auto rt = routes.begin(); rt != routes.end(); rt++)
        {
            mux_orch_->updateRoute(rt->prefix);
        }
    }
}

void MuxCable::refreshSliceRoute()
{
    if (!hasSlicePrefix())
    {
        return;
    }

    IpPrefix slice_pfx = slice_ip6_;
    IpAddress anchor_ip = srv_ip6_.getIp();
    NextHopKey anchor_nh(anchor_ip, mux_name_);
    sai_object_id_t desired = nbr_handler_->getNextHopId(anchor_nh);

    // Anchor not resolved yet: keep any existing route; a later neighbor update re-drives this.
    if (desired == SAI_NULL_OBJECT_ID)
    {
        return;
    }

    if (slice_route_nh_oid_ == SAI_NULL_OBJECT_ID)
    {
        sai_status_t status = create_route(slice_pfx, desired);
        if (status != SAI_STATUS_SUCCESS && status != SAI_STATUS_ITEM_ALREADY_EXISTS)
        {
            SWSS_LOG_ERROR("Mux %s: failed to install slice route %s nh 0x%" PRIx64 " rv %d",
                           mux_name_.c_str(), slice_pfx.to_string().c_str(),
                           desired, status);
            return;
        }
        slice_route_nh_oid_ = desired;
        SWSS_LOG_NOTICE("Mux %s: installed slice route %s -> anchor nh 0x%" PRIx64,
                        mux_name_.c_str(), slice_pfx.to_string().c_str(), desired);
    }
    else if (slice_route_nh_oid_ != desired)
    {
        sai_status_t status = set_route(slice_pfx, desired);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Mux %s: failed to update slice route %s nh 0x%" PRIx64 " rv %d",
                           mux_name_.c_str(), slice_pfx.to_string().c_str(),
                           desired, status);
            return;
        }
        SWSS_LOG_NOTICE("Mux %s: slice route %s nh 0x%" PRIx64 " -> 0x%" PRIx64,
                        mux_name_.c_str(), slice_pfx.to_string().c_str(),
                        slice_route_nh_oid_, desired);
        slice_route_nh_oid_ = desired;
    }
}

void MuxNbrHandler::update(NextHopKey nh, sai_object_id_t tunnelId, bool add, MuxState state)
{
    uint32_t num_routes = 0;

    SWSS_LOG_INFO("Neigh %s on %s, add %d, state %d",
                   nh.ip_address.to_string().c_str(), nh.alias.c_str(), add, state);

    IpPrefix pfx = nh.ip_address.to_string();

    if (add)
    {
        if (!nh.alias.empty() && nh.alias != alias_)
        {
            alias_ = nh.alias;
        }

        if (neighbors_.find(nh.ip_address) != neighbors_.end())
        {
            return;
        }

        switch (state)
        {
        case MuxState::MUX_STATE_INIT:
            neighbors_[nh.ip_address] = SAI_NULL_OBJECT_ID;
            break;
        case MuxState::MUX_STATE_ACTIVE:
            neighbors_[nh.ip_address] = gNeighOrch->getLocalNextHopId(nh);
            gNeighOrch->enableNeighbor(nh);
            gRouteOrch->updateNextHopRoutes(nh, num_routes);
            gNeighOrch->increaseNextHopRefCount(nh, num_routes);
            break;
        case MuxState::MUX_STATE_STANDBY:
            neighbors_[nh.ip_address] = tunnelId;
            gRouteOrch->updateNextHopRoutes(nh, num_routes);
            gNeighOrch->decreaseNextHopRefCount(nh, num_routes);
            gNeighOrch->disableNeighbor(nh);
            updateTunnelRoute(nh, true);
            if (tunnel_routes_.count(pfx) == 0 &&
                (!gRouteOrch || !gRouteOrch->isRouteExists(gVirtualRouterId, pfx)))
            {
                sai_status_t status = create_route(pfx, tunnelId);
                if (status == SAI_STATUS_SUCCESS ||
                    (status == SAI_STATUS_ITEM_ALREADY_EXISTS && WarmStart::isWarmStart()))
                {
                    tunnel_routes_.insert(pfx);
                }
            }
            break;
        default:
            SWSS_LOG_NOTICE("State '%s' not handled for nbr %s update",
                             muxStateValToString.at(state).c_str(), nh.ip_address.to_string().c_str());
            break;
        }
    }
    else
    {
        /* if current state is standby, remove the tunnel route */
        if (state == MuxState::MUX_STATE_STANDBY)
        {
            if (tunnel_routes_.count(pfx) > 0)
            {
                if (!gRouteOrch || !gRouteOrch->isRouteExists(gVirtualRouterId, pfx))
                {
                    sai_status_t status = remove_route(pfx);
                    if (status == SAI_STATUS_SUCCESS || status == SAI_STATUS_ITEM_NOT_FOUND)
                    {
                        tunnel_routes_.erase(pfx);
                    }
                }
                else
                {
                    tunnel_routes_.erase(pfx);
                }
            }
            updateTunnelRoute(nh, false);
        }
        neighbors_.erase(nh.ip_address);
    }
}

bool MuxNbrHandler::enable(bool update_rt)
{
    NeighborEntry neigh;
    std::list<NeighborContext> neigh_ctx_list;
    std::list<MuxRouteBulkContext> route_ctx_list;

    auto it = neighbors_.begin();
    while (it != neighbors_.end())
    {
        SWSS_LOG_INFO("Enabling neigh %s on %s", it->first.to_string().c_str(), alias_.c_str());

        neigh = NeighborEntry(it->first, alias_);
        // Create neighbor context with bulk_op enabled
        neigh_ctx_list.push_back(NeighborContext(neigh, true));
        it++;
    }

    if (!gNeighOrch->enableNeighbors(neigh_ctx_list))
    {
        return false;
    }

    it = neighbors_.begin();
    while (it != neighbors_.end())
    {
        /* Update NH to point to learned neighbor */
        neigh = NeighborEntry(it->first, alias_);
        it->second = gNeighOrch->getLocalNextHopId(neigh);

        /* Reprogram route */
        NextHopKey nh_key = NextHopKey(it->first, alias_);
        uint32_t num_routes = 0;
        if (!gRouteOrch->updateNextHopRoutes(nh_key, num_routes))
        {
            SWSS_LOG_INFO("Update route failed for NH %s", nh_key.ip_address.to_string().c_str());
            return false;
        }

        /* Increment ref count for new NHs */
        gNeighOrch->increaseNextHopRefCount(nh_key, num_routes);

        /*
         * Invalidate current nexthop group and update with new NH
         * Ref count update is not required for tunnel NH IDs (nh_removed)
         */
        uint32_t nh_removed, nh_added;
        if (!gRouteOrch->invalidnexthopinNextHopGroup(nh_key, nh_removed))
        {
            SWSS_LOG_ERROR("Removing existing NH failed for %s", nh_key.ip_address.to_string().c_str());
            return false;
        }

        if (!gRouteOrch->validnexthopinNextHopGroup(nh_key, nh_added))
        {
            SWSS_LOG_ERROR("Adding NH failed for %s", nh_key.ip_address.to_string().c_str());
            return false;
        }

        /* Increment ref count for ECMP NH members */
        gNeighOrch->increaseNextHopRefCount(nh_key, nh_added);

        IpPrefix pfx = it->first.to_string();
        if (update_rt)
        {
            if (tunnel_routes_.count(pfx) > 0 &&
                (!gRouteOrch || !gRouteOrch->isRouteExists(gVirtualRouterId, pfx)))
            {
                route_ctx_list.push_back(MuxRouteBulkContext(pfx));
            }
            else
            {
                tunnel_routes_.erase(pfx);
            }
            updateTunnelRoute(nh_key, false);
        }

        it++;
    }

    if (update_rt && !removeRoutes(route_ctx_list))
    {
        return false;
    }

    return true;
}

bool MuxNbrHandler::disable(sai_object_id_t tnh)
{
    NeighborEntry neigh;
    std::list<NeighborContext> neigh_ctx_list;
    std::list<MuxRouteBulkContext> route_ctx_list;

    auto it = neighbors_.begin();
    while (it != neighbors_.end())
    {
        SWSS_LOG_INFO("Disabling neigh %s on %s", it->first.to_string().c_str(), alias_.c_str());

        /* Update NH to point to Tunnel nexhtop */
        it->second = tnh;

        /* Reprogram route */
        NextHopKey nh_key = NextHopKey(it->first, alias_);
        uint32_t num_routes = 0;
        if (!gRouteOrch->updateNextHopRoutes(nh_key, num_routes))
        {
            SWSS_LOG_INFO("Update route failed for NH %s", nh_key.ip_address.to_string().c_str());
            return false;
        }

        /* Decrement ref count for old NHs */
        gNeighOrch->decreaseNextHopRefCount(nh_key, num_routes);

        /* Invalidate current nexthop group and update with new NH */
        uint32_t nh_removed, nh_added;
        if (!gRouteOrch->invalidnexthopinNextHopGroup(nh_key, nh_removed))
        {
            SWSS_LOG_ERROR("Removing existing NH failed for %s", nh_key.ip_address.to_string().c_str());
            return false;
        }

        /* Decrement ref count for ECMP NH members */
        gNeighOrch->decreaseNextHopRefCount(nh_key, nh_removed);

        if (!gRouteOrch->validnexthopinNextHopGroup(nh_key, nh_added))
        {
            SWSS_LOG_ERROR("Adding NH failed for %s", nh_key.ip_address.to_string().c_str());
            return false;
        }

        updateTunnelRoute(nh_key, true);

        IpPrefix pfx = it->first.to_string();
        if (tunnel_routes_.count(pfx) == 0 &&
            (!gRouteOrch || !gRouteOrch->isRouteExists(gVirtualRouterId, pfx)))
        {
            route_ctx_list.push_back(MuxRouteBulkContext(pfx, it->second));
        }

        neigh = NeighborEntry(it->first, alias_);
        // Create neighbor context with bulk_op enabled
        neigh_ctx_list.push_back(NeighborContext(neigh, true));

        it++;
    }

    if (!addRoutes(route_ctx_list))
    {
        return false;
    }

    if (!gNeighOrch->disableNeighbors(neigh_ctx_list))
    {
        return false;
    }

    return true;
}

sai_object_id_t MuxNbrHandler::getNextHopId(const NextHopKey nhKey)
{
    auto it = neighbors_.find(nhKey.ip_address);
    if (it != neighbors_.end())
    {
        return it->second;
    }

    return SAI_NULL_OBJECT_ID;
}

bool MuxNbrHandler::addRoutes(std::list<MuxRouteBulkContext>& bulk_ctx_list)
{
    bool ret = true;
    std::list<MuxRouteBulkContext*> pending;
    for (auto &ctx : bulk_ctx_list)
    {
        pending.push_back(&ctx);
    }

    while (!pending.empty())
    {
        for (auto *ctx : pending)
        {
            ctx->object_statuses.clear();
            sai_route_entry_t route_entry;
            route_entry.switch_id = gSwitchId;
            route_entry.vr_id = gVirtualRouterId;
            copy(route_entry.destination, ctx->pfx);
            subnet(route_entry.destination, route_entry.destination);

            SWSS_LOG_INFO("Adding route entry %s, nh %" PRIx64 " to bulker",
                          ctx->pfx.getIp().to_string().c_str(), ctx->nh);

            ctx->object_statuses.emplace_back();
            sai_attribute_t attr;
            vector<sai_attribute_t> attrs;

            attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
            attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
            attrs.push_back(attr);

            attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
            attr.value.oid = ctx->nh;
            attrs.push_back(attr);

            gRouteBulker.create_entry(&ctx->object_statuses.back(), &route_entry,
                                      (uint32_t)attrs.size(), attrs.data());
        }

        auto recordCreatedRoute = [&](const MuxRouteBulkContext *ctx)
        {
            if (ctx->pfx.getIp().isV4())
            {
                gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV4_ROUTE);
            }
            else
            {
                gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_IPV6_ROUTE);
            }

            tunnel_routes_.insert(ctx->pfx);
            SWSS_LOG_NOTICE("Created tunnel route to %s ", ctx->pfx.to_string().c_str());
        };

        try
        {
            gRouteBulker.flush();
        }
        catch (...)
        {
            for (auto *ctx : pending)
            {
                if (ctx->object_statuses.empty())
                {
                    continue;
                }

                sai_status_t entry_status = ctx->object_statuses.front();
                if (entry_status == SAI_STATUS_SUCCESS)
                {
                    recordCreatedRoute(ctx);
                }
                else if (entry_status == SAI_STATUS_ITEM_ALREADY_EXISTS)
                {
                    SWSS_LOG_INFO("Tunnel route to %s already exists", ctx->pfx.to_string().c_str());
                    if (WarmStart::isWarmStart())
                    {
                        tunnel_routes_.insert(ctx->pfx);
                    }
                }
            }
            throw;
        }

        bool batch_aborted_on_existing = false;
        for (auto *ctx : pending)
        {
            if (!ctx->object_statuses.empty() &&
                ctx->object_statuses.front() == SAI_STATUS_ITEM_ALREADY_EXISTS)
            {
                batch_aborted_on_existing = true;
                break;
            }
        }

        std::list<MuxRouteBulkContext*> retry_pending;
        for (auto *ctx : pending)
        {
            sai_status_t status = ctx->object_statuses.front();

            if (status != SAI_STATUS_SUCCESS)
            {
                if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
                {
                    SWSS_LOG_INFO("Tunnel route to %s already exists", ctx->pfx.to_string().c_str());
                    if (WarmStart::isWarmStart())
                    {
                        tunnel_routes_.insert(ctx->pfx);
                    }
                    continue;
                }
                if (status == SAI_STATUS_NOT_EXECUTED && batch_aborted_on_existing)
                {
                    retry_pending.push_back(ctx);
                    continue;
                }
                SWSS_LOG_ERROR("Failed to create tunnel route %s,nh %" PRIx64 " rv:%d",
                               ctx->pfx.getIp().to_string().c_str(), ctx->nh, status);
                ret = false;
                continue;
            }

            recordCreatedRoute(ctx);
        }

        pending.swap(retry_pending);
    }

    gRouteBulker.clear();
    return ret;
}

bool MuxNbrHandler::removeRoutes(std::list<MuxRouteBulkContext>& bulk_ctx_list)
{
    sai_status_t status;
    bool ret = true;

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        auto& object_statuses = ctx->object_statuses;
        object_statuses.clear();
        sai_route_entry_t route_entry;
        route_entry.switch_id = gSwitchId;
        route_entry.vr_id = gVirtualRouterId;
        copy(route_entry.destination, ctx->pfx);
        subnet(route_entry.destination, route_entry.destination);

        SWSS_LOG_INFO("Removing route entry %s, nh %" PRIx64 "", ctx->pfx.getIp().to_string().c_str(), ctx->nh);

        object_statuses.emplace_back();
        status = gRouteBulker.remove_entry(&object_statuses.back(), &route_entry);
    }

    auto recordRemovedRoute = [&](const MuxRouteBulkContext &ctx)
    {
        if (ctx.pfx.getIp().isV4())
        {
            gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV4_ROUTE);
        }
        else
        {
            gCrmOrch->decCrmResUsedCounter(CrmResourceType::CRM_IPV6_ROUTE);
        }

        tunnel_routes_.erase(ctx.pfx);
        SWSS_LOG_NOTICE("Removed tunnel route to %s ", ctx.pfx.to_string().c_str());
    };

    try
    {
        gRouteBulker.flush();
    }
    catch (...)
    {
        for (const auto &ctx : bulk_ctx_list)
        {
            if (ctx.object_statuses.empty())
            {
                continue;
            }

            sai_status_t entry_status = ctx.object_statuses.front();
            if (entry_status == SAI_STATUS_SUCCESS)
            {
                recordRemovedRoute(ctx);
            }
            else if (entry_status == SAI_STATUS_ITEM_NOT_FOUND)
            {
                SWSS_LOG_INFO("Tunnel route to %s already removed", ctx.pfx.to_string().c_str());
                tunnel_routes_.erase(ctx.pfx);
            }
        }
        throw;
    }

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        auto& object_statuses = ctx->object_statuses;
        auto it_status = object_statuses.begin();
        status = *it_status++;

        if (status != SAI_STATUS_SUCCESS)
        {
            if (status == SAI_STATUS_ITEM_NOT_FOUND) {
                SWSS_LOG_INFO("Tunnel route to %s already removed", ctx->pfx.to_string().c_str());
                tunnel_routes_.erase(ctx->pfx);
                continue;
            }
            SWSS_LOG_ERROR("Failed to remove tunnel route %s, rv:%d",
                            ctx->pfx.getIp().to_string().c_str(), status);
            ret = false;
            continue;
        }

        recordRemovedRoute(*ctx);
    }

    gRouteBulker.clear();
    return ret;
}

bool MuxNbrHandler::removeTunnelRouteEntry(const IpPrefix &pfx)
{
    if (tunnel_routes_.count(pfx) == 0)
    {
        return true;
    }

    IpPrefix route_pfx = pfx;
    sai_status_t status = remove_route(route_pfx);
    if (status == SAI_STATUS_SUCCESS || status == SAI_STATUS_ITEM_NOT_FOUND)
    {
        tunnel_routes_.erase(pfx);
        return true;
    }
    return false;
}

bool MuxNbrHandler::restoreTunnelRouteEntry(const IpPrefix &pfx, sai_object_id_t tunnel_nh_id, bool &restored)
{
    if (!pfx.isFullMask() || !hasNeighbor(pfx.getIp()))
    {
        restored = true;
        return false;
    }

    if (tunnel_routes_.count(pfx) > 0)
    {
        restored = true;
        return true;
    }

    if (tunnel_nh_id == SAI_NULL_OBJECT_ID)
    {
        restored = false;
        return true;
    }

    IpPrefix route_pfx = pfx;
    sai_status_t status = create_route(route_pfx, tunnel_nh_id);
    if (status == SAI_STATUS_SUCCESS || status == SAI_STATUS_ITEM_ALREADY_EXISTS)
    {
        if (status == SAI_STATUS_SUCCESS || WarmStart::isWarmStart())
        {
            tunnel_routes_.insert(pfx);
        }
        restored = true;
    }
    else
    {
        restored = false;
    }

    return true;
}

void MuxNbrHandler::updateTunnelRoute(NextHopKey nh, bool add)
{
    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    MuxCableOrch* mux_cb_orch = gDirectory.get<MuxCableOrch*>();

    // avoid kernel route re-programming to allow xcvrd(gRPC)
    // traffic to flow locally to the NIC(SoC) when in standby
    if (mux_orch->isSkipNeighbor(nh.ip_address))
    {
        SWSS_LOG_INFO("Skip updating neighbor %s, add %d", nh.ip_address.to_string().c_str(), add);
        return;
    }

    if (add)
    {
        mux_cb_orch->addTunnelRoute(nh);
    }
    else
    {
        mux_cb_orch->removeTunnelRoute(nh);
    }
}

/**
 * @brief Bulk set/updates nexthop id in the list of routes in bulk_ctx_list
 * @param bulk_ctx_list A list of route contexts for bulk operation
 * @return true on success, false on failure
 */
bool MuxNbrHandler::setBulkRouteNH(std::list<MuxRouteBulkContext>& bulk_ctx_list)
{
    sai_status_t status;
    bool ret = true;

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        auto& object_statuses = ctx->object_statuses;
        sai_route_entry_t route_entry;
        route_entry.switch_id = gSwitchId;
        route_entry.vr_id = gVirtualRouterId;
        copy(route_entry.destination, ctx->pfx);
        subnet(route_entry.destination, route_entry.destination);

        SWSS_LOG_INFO("Setting route entry %s, nh %" PRIx64 " to bulker", ctx->pfx.getIp().to_string().c_str(), ctx->nh);

        object_statuses.emplace_back();
        sai_attribute_t route_attr;

        route_attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        route_attr.value.oid = ctx->nh;

        gRouteBulker.set_entry_attribute(&object_statuses.back(), &route_entry, &route_attr);
    }

    gRouteBulker.flush();

    for (auto ctx = bulk_ctx_list.begin(); ctx != bulk_ctx_list.end(); ctx++)
    {
        auto& object_statuses = ctx->object_statuses;
        auto it_status = object_statuses.begin();
        status = *it_status++;

        if (status != SAI_STATUS_SUCCESS)
        {
            if (status == SAI_STATUS_ITEM_ALREADY_EXISTS) {
                SWSS_LOG_INFO("Route %s with NH %" PRIx64 " already exists",
                        ctx->pfx.to_string().c_str(), ctx->nh);
                continue;
            }
            SWSS_LOG_ERROR("Failed to set route %s,nh %" PRIx64 " rv:%d",
                    ctx->pfx.getIp().to_string().c_str(), ctx->nh, status);
            ret = false;
            continue;
        }

        SWSS_LOG_INFO("Set route to %s, nh %" PRIx64, ctx->pfx.to_string().c_str(),
                ctx->nh);
    }

    gRouteBulker.clear();
    return ret;
}

//
// MuxPrefixBasedNbrHandler implementation - uses prefix-based routing with NO_HOST_ROUTE
//

void MuxPrefixBasedNbrHandler::update(NextHopKey nh, sai_object_id_t tunnelId, bool add, MuxState state)
{
    uint32_t num_routes = 0;
    sai_status_t status;
    sai_object_id_t local_nhid = gNeighOrch->getLocalNextHopId(nh);

    SWSS_LOG_INFO("PrefixBased Neigh %s on %s, add %d, state %d",
                   nh.ip_address.to_string().c_str(), nh.alias.c_str(), add, state);

    IpPrefix pfx = nh.ip_address.to_string();

    if (add)
    {
        if (!nh.alias.empty() && nh.alias != alias_)
        {
            alias_ = nh.alias;
        }

        if (neighbors_.find(nh.ip_address) != neighbors_.end())
        {
            return;
        }

        switch (state)
        {
        case MuxState::MUX_STATE_INIT:
            neighbors_[nh.ip_address] = SAI_NULL_OBJECT_ID;
            break;
        case MuxState::MUX_STATE_ACTIVE:
            // A neighbor learned before this mux object was ready is created
            // without NO_HOST_ROUTE, so its explicit /32 route is missing and
            // set_route below would fail with ITEM_NOT_FOUND. Convert it to a
            // prefix based neighbor first, which installs the /32 route. Record
            // the neighbor only after the conversion succeeds; otherwise the
            // find() guard above skips the next retry.
            if (!gNeighOrch->isPrefixNeighbor(nh) &&
                !gNeighOrch->convertToPrefixBasedNbr(nh, local_nhid))
            {
                SWSS_LOG_ERROR("Failed to convert neighbor %s on %s to prefix based nbr, will retry",
                               nh.ip_address.to_string().c_str(), nh.alias.c_str());
                return;
            }

            neighbors_[nh.ip_address] = local_nhid;

            // Update the prefix route with local nexthop
            status = set_route(pfx, local_nhid, true);
            if (status != SAI_STATUS_SUCCESS) {
                SWSS_LOG_ERROR("Update Failed to set route entry %s to localnh",
                        pfx.to_string().c_str());
            }

            gRouteOrch->updateNextHopRoutes(nh, num_routes);
            gNeighOrch->increaseNextHopRefCount(nh, num_routes);
            break;
        case MuxState::MUX_STATE_STANDBY:
            // See MUX_STATE_ACTIVE: ensure the explicit /32 route exists before
            // pointing it at the tunnel nexthop. Converting with the tunnel
            // nexthop installs the /32 route when it is missing. Record the
            // neighbor only after the conversion succeeds so a failed attempt
            // can be retried.
            if (!gNeighOrch->isPrefixNeighbor(nh) &&
                !gNeighOrch->convertToPrefixBasedNbr(nh, tunnelId))
            {
                SWSS_LOG_ERROR("Failed to convert neighbor %s on %s to prefix based nbr, will retry",
                               nh.ip_address.to_string().c_str(), nh.alias.c_str());
                return;
            }

            neighbors_[nh.ip_address] = tunnelId;

            // Update the prefix route with tunnel nexthop
            status = set_route(pfx, tunnelId, true);
            if (status != SAI_STATUS_SUCCESS) {
                SWSS_LOG_ERROR("Update Failed to set route entry %s to tnh",
                        pfx.to_string().c_str());
            }

            updateTunnelRoute(nh, true);
            gRouteOrch->updateNextHopRoutes(nh, num_routes);
            gNeighOrch->decreaseNextHopRefCount(nh, num_routes);
            break;
        default:
            SWSS_LOG_NOTICE("State '%s' not handled for nbr %s update",
                             muxStateValToString.at(state).c_str(), nh.ip_address.to_string().c_str());
            break;
        }
    }
    else
    {
        /* if current state is standby, remove the tunnel route */
        if (state == MuxState::MUX_STATE_STANDBY)
        {
            updateTunnelRoute(nh, false);
        }
        neighbors_.erase(nh.ip_address);
    }
}

bool MuxPrefixBasedNbrHandler::enable(bool update_rt)
{
    NeighborEntry neigh;
    std::list<MuxRouteBulkContext> route_ctx_list;

    auto it = neighbors_.begin();
    while (it != neighbors_.end())
    {
        neigh = NeighborEntry(it->first, alias_);
        it->second = gNeighOrch->getLocalNextHopId(neigh);
        /* Reprogram route */
        NextHopKey nh_key = NextHopKey(it->first, alias_);

        // Update the prefix route with local nexthop
        IpPrefix pfx = nh_key.ip_address.to_string();

        SWSS_LOG_INFO("Setting neigh route prefix %s on %s to local nh",
                it->first.to_string().c_str(), alias_.c_str());
        // Create bulk context for setting route to local NH
        route_ctx_list.push_back(MuxRouteBulkContext(pfx, it->second));
        it++;
    }

    if (!setBulkRouteNH(route_ctx_list)) {
        return false;
    }

    it = neighbors_.begin();
    while (it != neighbors_.end())
    {
        neigh = NeighborEntry(it->first, alias_);
        /* Update NH to point to learned neighbor */
        it->second = gNeighOrch->getLocalNextHopId(neigh);

        /* Reprogram route */
        NextHopKey nh_key = NextHopKey(it->first, alias_);

        uint32_t num_routes = 0;
        if (!gRouteOrch->updateNextHopRoutes(nh_key, num_routes))
        {
            SWSS_LOG_INFO("Update route failed for NH %s", nh_key.ip_address.to_string().c_str());
            return false;
        }
        SWSS_LOG_INFO("Update route for NH %s num_route: %u", nh_key.ip_address.to_string().c_str(), num_routes);

        /* Increment ref count for new NHs */
        gNeighOrch->increaseNextHopRefCount(nh_key, num_routes);

        uint32_t nh_added;
        // We do not need to remove tunnel nh as it was not added in the ECMP group.
        // Just add the active nbr nh.

        if (!gRouteOrch->validnexthopinNextHopGroup(nh_key, nh_added))
        {
            SWSS_LOG_ERROR("Adding NH failed for %s", nh_key.ip_address.to_string().c_str());
            return false;
        }
        SWSS_LOG_INFO("Adding NH for %s, nh_added: %u", nh_key.ip_address.to_string().c_str(), nh_added);

        /* Increment ref count for ECMP NH members */
        gNeighOrch->increaseNextHopRefCount(nh_key, nh_added);

        if (update_rt)
        {
            updateTunnelRoute(nh_key, false);
        }

        it++;
    }

    return true;
}

bool MuxPrefixBasedNbrHandler::disable(sai_object_id_t tnh)
{
    NeighborEntry neigh;
    std::list<MuxRouteBulkContext> route_ctx_list;

    auto it = neighbors_.begin();
    while (it != neighbors_.end())
    {
        /* Update NH to point to Tunnel nexthop */
        it->second = tnh;

        /* Set the neighbor prefix route to tunnel nexthop */
        NextHopKey nh_key = NextHopKey(it->first, alias_);
        IpPrefix pfx = nh_key.ip_address.to_string();

        SWSS_LOG_INFO("Setting neigh route prefix %s on %s to tunnel nh",
                it->first.to_string().c_str(), alias_.c_str());
        // Create bulk context for setting route to tunnel NH
        route_ctx_list.push_back(MuxRouteBulkContext(pfx, it->second));
        it++;
    }

    if (!setBulkRouteNH(route_ctx_list)) {
        return false;
    }

    it = neighbors_.begin();
    while (it != neighbors_.end())
    {
        NextHopKey nh_key = NextHopKey(it->first, alias_);
        uint32_t num_routes = 0;

        if (!gRouteOrch->updateNextHopRoutes(nh_key, num_routes))
        {
            SWSS_LOG_INFO("Update route failed for NH %s", nh_key.ip_address.to_string().c_str());
            return false;
        }
        SWSS_LOG_INFO("Update route for NH %s, num_routes: %u", nh_key.ip_address.to_string().c_str(), num_routes);

        /* Decrement ref count for old NHs */
        gNeighOrch->decreaseNextHopRefCount(nh_key, num_routes);

        /* Invalidate current nexthop group by removing the neighbor NH */
        uint32_t nh_removed;
        if (!gRouteOrch->invalidnexthopinNextHopGroup(nh_key, nh_removed))
        {
            SWSS_LOG_ERROR("Removing existing NH failed for %s", nh_key.ip_address.to_string().c_str());
            return false;
        }
        SWSS_LOG_INFO("Removing existing NH for %s, nh_removed: %u", nh_key.ip_address.to_string().c_str(), nh_removed);

        /* Decrement ref count for ECMP NH members */
        gNeighOrch->decreaseNextHopRefCount(nh_key, nh_removed);

        updateTunnelRoute(nh_key, true);

        it++;
    }

    return true;
}

MuxAclHandler::MuxAclHandler(sai_object_id_t port, string alias)
{
    SWSS_LOG_ENTER();

    string value;
    shared_ptr<DBConnector> m_config_db = shared_ptr<DBConnector>(new DBConnector("CONFIG_DB", 0));
    unique_ptr<Table> m_systemDefaultsTable = unique_ptr<Table>(new Table(m_config_db.get(), "SYSTEM_DEFAULTS"));
    m_systemDefaultsTable->hget("mux_tunnel_egress_acl", "status", value);
    is_ingress_acl_ = value != "enabled";

    // There is one handler instance per MUX port
    string table_name = is_ingress_acl_ ? MUX_ACL_TABLE_NAME : EGRESS_TABLE_DROP;
    string rule_name = MUX_ACL_RULE_NAME;

    port_ = port;
    alias_ = alias;

    // Always try to create the table first. If it already exists, function will return early.
    createMuxAclTable(port, table_name);

    SWSS_LOG_NOTICE("Binding port %" PRIx64 "", port);

    AclRule* rule = gAclOrch->getAclRule(table_name, rule_name);
    if (rule == nullptr)
    {
        shared_ptr<AclRulePacket> newRule =
                make_shared<AclRulePacket>(gAclOrch, rule_name, table_name, false /*no counters*/);
        createMuxAclRule(newRule, table_name);
    }
    else
    {
        gAclOrch->updateAclRule(table_name, rule_name, MATCH_IN_PORTS, &port, RULE_OPER_ADD);
    }
}

MuxAclHandler::~MuxAclHandler(void)
{
    SWSS_LOG_ENTER();

    if (gAclOrch == nullptr)
    {
        SWSS_LOG_NOTICE("AclOrch already destroyed, skipping ACL cleanup for port %s", alias_.c_str());
        return;
    }

    string table_name = is_ingress_acl_ ? MUX_ACL_TABLE_NAME : EGRESS_TABLE_DROP;
    string rule_name = MUX_ACL_RULE_NAME;

    SWSS_LOG_NOTICE("Un-Binding port %" PRIx64 "", port_);

    AclRule* rule = gAclOrch->getAclRule(table_name, rule_name);
    if (rule == nullptr)
    {
        SWSS_LOG_THROW("ACL Rule does not exist for port %s, rule %s", alias_.c_str(), rule_name.c_str());
    }

    vector<sai_object_id_t> port_set = rule->getInPorts();
    if ((port_set.size() == 1) && (port_set[0] == port_))
    {
        gAclOrch->removeAclRule(table_name, rule_name);
    }
    else
    {
        gAclOrch->updateAclRule(table_name, rule_name, MATCH_IN_PORTS, &port_, RULE_OPER_DELETE);
    }
}

void MuxAclHandler::createMuxAclTable(sai_object_id_t port, string strTable)
{
    SWSS_LOG_ENTER();

    sai_object_id_t table_oid = gAclOrch->getTableById(strTable);
    if (table_oid != SAI_NULL_OBJECT_ID)
    {
        // DROP ACL table is already created
        SWSS_LOG_INFO("ACL table %s exists, reuse the same", strTable.c_str());
        return;
    }

    SWSS_LOG_NOTICE("First time create for port %" PRIx64 "", port);
    AclTable acl_table(gAclOrch, strTable);
    auto dropType = gAclOrch->getAclTableType(TABLE_TYPE_DROP);
    assert(dropType);
    acl_table.validateAddType(*dropType);
    acl_table.stage = is_ingress_acl_ ? ACL_STAGE_INGRESS : ACL_STAGE_EGRESS;
    gAclOrch->addAclTable(acl_table);
    bindAllPorts(acl_table);
}

void MuxAclHandler::createMuxAclRule(shared_ptr<AclRulePacket> rule, string strTable)
{
    SWSS_LOG_ENTER();

    string attr_name, attr_value;

    attr_name = RULE_PRIORITY;
    attr_value = "999";
    rule->validateAddPriority(attr_name, attr_value);

    // Add MATCH_IN_PORTS as match criteria for ingress table
    attr_name = MATCH_IN_PORTS;
    attr_value = alias_;
    rule->validateAddMatch(attr_name, attr_value);

    attr_name = ACTION_PACKET_ACTION;
    attr_value = PACKET_ACTION_DROP;
    rule->validateAddAction(attr_name, attr_value);

    gAclOrch->addAclRule(rule, strTable);
}

void MuxAclHandler::bindAllPorts(AclTable &acl_table)
{
    SWSS_LOG_ENTER();

    auto allPorts = gPortsOrch->getAllPorts();
    for (auto &it: allPorts)
    {
        Port port = it.second;
        if (port.m_type == Port::PHY)
        {
            SWSS_LOG_INFO("Binding port %" PRIx64 " to ACL table %s", port.m_port_id, acl_table.id.c_str());

            acl_table.link(port.m_port_id);
            acl_table.bind(port.m_port_id);
        }
        else if (port.m_type == Port::LAG && !is_ingress_acl_)
        {
            SWSS_LOG_INFO("Binding LAG %" PRIx64 " to ACL table %s", port.m_lag_id, acl_table.id.c_str());

            acl_table.link(port.m_lag_id);
            acl_table.bind(port.m_lag_id);
        }
    }
}

sai_object_id_t MuxOrch::createNextHopTunnel(std::string tunnelKey, swss::IpAddress& ipAddr)
{
    auto it = mux_tunnel_nh_.find(ipAddr);
    if (it != mux_tunnel_nh_.end())
    {
        return it->second;
    }

    NextHopKey nhKey(ipAddr, tunnelKey, true /*tunnel_nh*/, 0 /*tag*/);

    sai_object_id_t nh_id;
    if (!gNeighOrch)
    {
        return SAI_NULL_OBJECT_ID;
    }

    switch (gNeighOrch->addIpinipTunnelNextHop(nhKey, mux_tunnel_id_, nh_id))
    {
        case TunnelNhOpStatus::CREATED:
        case TunnelNhOpStatus::REUSED:
            mux_tunnel_nh_[ipAddr] = nh_id;
            return nh_id;
        default:
            SWSS_LOG_ERROR("Failed to create/register IPinIP tunnel NH %s ip %s",
                           tunnelKey.c_str(), ipAddr.to_string().c_str());
            return SAI_NULL_OBJECT_ID;
    }
}

bool MuxOrch::removeNextHopTunnel(std::string tunnelKey, swss::IpAddress& ipAddr)
{
    auto it = mux_tunnel_nh_.find(ipAddr);
    if (it == mux_tunnel_nh_.end())
    {
        SWSS_LOG_NOTICE("NH doesn't exist %s, ip %s", tunnelKey.c_str(), ipAddr.to_string().c_str());
        return true;
    }

    NextHopKey nhKey(ipAddr, tunnelKey, true /*tunnel_nh*/, 0 /*tag*/);

    if (!gNeighOrch)
    {
        return false;
    }

    switch (gNeighOrch->removeIpinipTunnelNextHop(nhKey))
    {
        case TunnelNhOpStatus::STILL_REFERENCED:
            SWSS_LOG_NOTICE("NH tunnel %s ip %s still referenced, deferring removal",
                            tunnelKey.c_str(), ipAddr.to_string().c_str());
            return false;

        case TunnelNhOpStatus::OTHER_REGISTRANTS_REMAIN:
        case TunnelNhOpStatus::REMOVED:
            mux_tunnel_nh_.erase(ipAddr);
            SWSS_LOG_INFO("NH tunnel removed %s, ip %s", tunnelKey.c_str(), ipAddr.to_string().c_str());
            return true;

        default:
            SWSS_LOG_ERROR("NH tunnel remove failed %s, ip %s, deferring removal",
                           tunnelKey.c_str(), ipAddr.to_string().c_str());
            return false;
    }
}

sai_object_id_t MuxOrch::getNextHopTunnelId(std::string tunnelKey, IpAddress& ipAddr)
{
    auto it = mux_tunnel_nh_.find(ipAddr);
    if (it == mux_tunnel_nh_.end())
    {
        SWSS_LOG_INFO("NH doesn't exist %s, ip %s", tunnelKey.c_str(), ipAddr.to_string().c_str());
        return SAI_NULL_OBJECT_ID;
    }

    return it->second;
}

sai_object_id_t MuxOrch::getTunnelNextHopId()
{
    if (!mux_peer_switch_.isZero())
    {
        auto it = mux_tunnel_nh_.find(mux_peer_switch_);
        if (it != mux_tunnel_nh_.end())
        {
            return it->second;
        }
    }

    return SAI_NULL_OBJECT_ID;
}

/**
 * @brief updates the given route to point to a single active NH or tunnel
 * @param pfx IpPrefix of route to update
 */
void MuxOrch::updateRoute(const IpPrefix &pfx)
{
    NextHopGroupKey nhg_key;
    NextHopGroupEntry nhg_entry;

    /* get nexthop group key from syncd */
    nhg_key = gRouteOrch->getSyncdRouteNhgKey(gVirtualRouterId, pfx);

    /* check for multi-nh neighbors.
     * if none are present, ignore
     */
    if (nhg_key.getSize() <= 1)
    {
        SWSS_LOG_INFO("Route points to single nexthop, ignoring");
        return;
    }

    std::set<NextHopKey> nextHops;
    sai_object_id_t next_hop_id;
    sai_status_t status;
    bool active_found = false;

    /* get nexthops from nexthop group */
    nextHops = nhg_key.getNextHops();

    SWSS_LOG_NOTICE("Updating route %s pointing to Mux nexthops %s",
                pfx.to_string().c_str(), nhg_key.to_string().c_str());

    for (auto it = nextHops.begin(); it != nextHops.end(); it++)
    {
        NextHopKey nexthop = *it;
        NeighborEntry neighbor;
        MacAddress mac;

        if (!gNeighOrch->getNeighborEntry(nexthop, neighbor, mac))
        {
            // Not able to get neighbor entry, so skip.
            SWSS_LOG_NOTICE("Neighbor entry for nexthop %s not found.",
                            nexthop.to_string().c_str());
            continue;
        }

        if (isNeighborActive(neighbor.ip_address, mac, neighbor.alias))
        {
            /* Here we pull from local nexthop ID because neighbor update occurs during state change
             * before nexthopID is updated in neighorch. This ensures that if a neighbor is Active
             * only that neighbor's nexthop ID is added, and not the tunnel nexthop
             */
            next_hop_id = gNeighOrch->getLocalNextHopId(nexthop);
            /* set route entry to point to nh */
            status = set_route(pfx, next_hop_id);
            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to set route entry %s to nexthop %s",
                        pfx.to_string().c_str(), neighbor.to_string().c_str());
                continue;
            }
            SWSS_LOG_NOTICE("setting route %s with nexthop %s %" PRIx64 "",
                pfx.to_string().c_str(), neighbor.to_string().c_str(), next_hop_id);
            active_found = true;
            break;
        }
    }

    if (!active_found)
    {
        next_hop_id = getNextHopTunnelId(MUX_TUNNEL, mux_peer_switch_);
        /* no active nexthop found, point to first */
        SWSS_LOG_INFO("No Active neighbors found, setting route %s to point to tun",
                    pfx.getIp().to_string().c_str());
        status = set_route(pfx, next_hop_id);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to set route entry %s to tunnel",
                    pfx.getIp().to_string().c_str());
        }
    }
}

MuxCable* MuxOrch::findMuxCableInSubnet(IpAddress ip)
{
    for (auto it = mux_cable_tb_.begin(); it != mux_cable_tb_.end(); it++)
    {
       MuxCable* ptr = it->second.get();
       if (ptr->isIpInSubnet(ip))
       {
           return ptr;
       }
    }

    return nullptr;
}

MuxCable* MuxOrch::findMuxCableBySlice(IpAddress ip)
{
    for (auto it = mux_cable_tb_.begin(); it != mux_cable_tb_.end(); it++)
    {
        MuxCable* ptr = it->second.get();
        if (ptr->isIpInSlice(ip))
        {
            return ptr;
        }
    }
    return nullptr;
}

bool MuxOrch::isSuppressedNeighbor(const IpAddress& ip, const std::string& port_name, MuxCable** out_cable)
{
    if (out_cable) *out_cable = nullptr;

    if (!isSliceConfigured() || port_name.empty())
    {
        return false;
    }

    MuxCable* cable = findMuxCableBySlice(ip);
    if (!cable)
    {
        return false;
    }

    // Only suppress on the slice cable's own port.
    if (port_name != cable->getMuxName())
    {
        return false;
    }

    // server_ipv6 and skip neighbors (soc_ipv4/soc_ipv6) do not get suppressed.
    if (ip == cable->getServerIp6().getIp())
    {
        return false;
    }

    if (skip_neighbors_.find(ip) != skip_neighbors_.end())
    {
        return false;
    }

    if (out_cable) *out_cable = cable;
    return true;
}

bool MuxOrch::isMuxPortPrefixNbr(const IpAddress& nbr, const MacAddress& mac, string& alias)
{
    // If prefix nbrs are not supported, return false
    if (!prefix_nbrs_supported_)
    {
        return false;
    }

    // Check if this is a skip neighbor and get its associated port
    if (isSkipNeighbor(nbr))
    {
        std::string skip_port = getSkipNeighborPort(nbr);
        if (!skip_port.empty())
        {
            // Use the neighbor_mode of the associated mux port
            if (isMuxCablePrefixBased(skip_port))
            {
                SWSS_LOG_INFO("Skip neighbor %s treated as prefix neighbor for port %s",
                              nbr.to_string().c_str(), skip_port.c_str());
                return true;
            }
            else
            {
                SWSS_LOG_INFO("Skip neighbor %s uses host-route handling for port %s",
                              nbr.to_string().c_str(), skip_port.c_str());
                return false;
            }
        }
    }

    if (mux_cable_tb_.empty())
    {
        return false;
    }

    MuxCable* ptr = findMuxCableInSubnet(nbr);

    if (ptr && ptr->getNbrHandlerType() == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED)
    {
        return true;
    }

    string port;
    if (!getMuxPort(mac, alias, port))
    {
        return false;
    }

    if (!port.empty() && isMuxCablePrefixBased(port))
    {
        return true;
    }

    NextHopKey nh_key = NextHopKey(nbr, alias);
    string curr_port = getNexthopMuxName(nh_key);
    if (port.empty() && !curr_port.empty() && isMuxCablePrefixBased(curr_port))
    {
        return true;
    }

    return false;
}

bool MuxOrch::isNeighborActive(const IpAddress& nbr, const MacAddress& mac, string& alias)
{
    if (mux_cable_tb_.empty())
    {
        return true;
    }

    MuxCable* ptr = findMuxCableInSubnet(nbr);

    if (ptr)
    {
        return ptr->isActive();
    }

    string port;
    if (!getMuxPort(mac, alias, port))
    {
        SWSS_LOG_INFO("Mux get port from FDB failed for '%s' mac '%s'",
                       nbr.to_string().c_str(), mac.to_string().c_str());
        return true;
    }

    if (!port.empty() && isMuxExists(port))
    {
        MuxCable* ptr = getMuxCable(port);
        return ptr->isActive();
    }

    NextHopKey nh_key = NextHopKey(nbr, alias);
    string curr_port = getNexthopMuxName(nh_key);
    if (port.empty() && !curr_port.empty() && isMuxExists(curr_port))
    {
        MuxCable* ptr = getMuxCable(curr_port);
        return ptr->isActive();
    }

    return true;
}

bool MuxOrch::getMuxPort(const MacAddress& mac, const string& alias, string& portName)
{
    portName = std::string();
    Port rif, port;

    if (!gPortsOrch->getPort(alias, rif))
    {
        SWSS_LOG_ERROR("Interface '%s' not found in port table", alias.c_str());
        return false;
    }

    if (rif.m_type != Port::VLAN)
    {
        SWSS_LOG_DEBUG("Interface type for '%s' is not Vlan, type %d", alias.c_str(), rif.m_type);
        return false;
    }

    if (!gFdbOrch->getPort(mac, rif.m_vlan_info.vlan_id, port))
    {
        SWSS_LOG_INFO("FDB entry not found: Vlan %s, mac %s", alias.c_str(), mac.to_string().c_str());
        return true;
    }

    portName = port.m_alias;
    return true;
}

void MuxOrch::updateFdb(const FdbUpdate& update)
{
    if (!update.add)
    {
        /*
         * For Mac aging, flush events, skip updating mux neighbors.
         * Instead, wait for neighbor update events
         */
        return;
    }

    // Slice port-affinity reconcile on FDB move.
    if (isSliceConfigured())
    {
        // (a) MAC moved off the slice cable's port: un-suppress.
        if (!suppressed_neighbors_.empty())
        {
            for (auto it = suppressed_neighbors_.begin(); it != suppressed_neighbors_.end(); )
            {
                if (it->second != update.entry.mac)
                {
                    ++it;
                    continue;
                }

                MuxCable* slice_cable = findMuxCableBySlice(it->first.ip_address);
                if (!slice_cable || update.entry.port_name == slice_cable->getMuxName())
                {
                    ++it;
                    continue;
                }

                NeighborEntry nbr = it->first;
                MacAddress saved_mac = it->second;
                it = suppressed_neighbors_.erase(it);
                if (!neigh_orch_->enableNeighbor(nbr))
                {
                    SWSS_LOG_WARN("Slice unsuppress (FDB move): enableNeighbor failed for %s",
                                  nbr.ip_address.to_string().c_str());
                    suppressed_neighbors_[nbr] = saved_mac;
                    continue;
                }
                SWSS_LOG_NOTICE("Slice-unsuppressed neighbor %s due to FDB move to %s",
                                nbr.ip_address.to_string().c_str(),
                                update.entry.port_name.c_str());
            }
        }

        // (b) MAC landed on the slice cable's port: suppress any in-slice
        //     neighbor pointing at it. Erase from mux_nexthop_tb_ first so
        //     the port-move loop below does not re-assert SAI state.
        MuxCable* slice_cable = nullptr;
        auto cable_it = mux_cable_tb_.find(update.entry.port_name);
        if (cable_it != mux_cable_tb_.end() && cable_it->second->hasSlicePrefix())
        {
            slice_cable = cable_it->second.get();
        }

        if (slice_cable)
        {
            for (auto nh_it = mux_nexthop_tb_.begin(); nh_it != mux_nexthop_tb_.end(); )
            {
                NeighborEntry nbr;
                MacAddress nbr_mac;
                if (!neigh_orch_->getNeighborEntry(nh_it->first, nbr, nbr_mac))
                {
                    ++nh_it;
                    continue;
                }
                if (nbr_mac != update.entry.mac ||
                    !slice_cable->isIpInSlice(nbr.ip_address) ||
                    suppressed_neighbors_.find(nbr) != suppressed_neighbors_.end())
                {
                    ++nh_it;
                    continue;
                }

                NextHopKey nh_key = nh_it->first;
                std::string old_port = nh_it->second;
                nh_it = mux_nexthop_tb_.erase(nh_it);

                if (!old_port.empty() && isMuxExists(old_port))
                {
                    getMuxCable(old_port)->updateNeighbor(nh_key, false);
                }

                if (!neigh_orch_->disableNeighbor(nbr))
                {
                    SWSS_LOG_WARN("Slice suppress (FDB move): disableNeighbor failed for %s",
                                  nbr.ip_address.to_string().c_str());
                    continue;
                }
                suppressed_neighbors_[nbr] = nbr_mac;
                SWSS_LOG_NOTICE("Slice-suppressed neighbor %s due to FDB move to slice port %s",
                                nbr.ip_address.to_string().c_str(),
                                update.entry.port_name.c_str());
            }
        }
    }

    NeighborEntry neigh;
    MacAddress mac;
    MuxCable* ptr;
    std::set<NeighborEntry> handled;

    // Handle existing MUX neighbors that might be moving between ports
    for (auto nh = mux_nexthop_tb_.begin(); nh != mux_nexthop_tb_.end(); ++nh)
    {
        auto res = neigh_orch_->getNeighborEntry(nh->first, neigh, mac);
        if (!res || update.entry.mac != mac)
        {
            continue;
        }

        handled.insert(nh->first);

        if (nh->second != update.entry.port_name)
        {
            if (!nh->second.empty() && isMuxExists(nh->second))
            {
                ptr = getMuxCable(nh->second);
                if (ptr->isIpInSubnet(nh->first.ip_address))
                {
                    continue;
                }
                nh->second = update.entry.port_name;
                ptr->updateNeighbor(nh->first, false);
            }

            if (isMuxExists(update.entry.port_name))
            {
                ptr = getMuxCable(update.entry.port_name);
                ptr->updateNeighbor(nh->first, true);
            }
        }
    }

    // Fallback: convert any NeighOrch entry that shares this MAC on the FDB's
    // mux port but is not yet in mux_nexthop_tb_. Always runs when the FDB
    // port is a mux; the `handled` set prevents re-processing neighbors that
    // the loop above already re-bound.
    if (isMuxExists(update.entry.port_name))
    {
        SWSS_LOG_INFO("FDB update on mux port %s, mac %s — scanning for stranded neighbors",
                update.entry.port_name.c_str(), update.entry.mac.to_string().c_str());

        const auto& neighbors = neigh_orch_->getNeighborTable();
        for (const auto& neighbor_pair : neighbors)
        {
            const NeighborEntry& neighbor_entry = neighbor_pair.first;
            const auto& neighbor_data = neighbor_pair.second;

            // Already re-bound by the loop above — skip.
            if (handled.count(neighbor_entry))
            {
                continue;
            }

            // MAC must match the FDB update.
            if (neighbor_data.mac != update.entry.mac)
            {
                continue;
            }

            // Skip prefix_route neighbors that are not skip neighbors
            // soc neighbors will get added with prefix_route but
            // they may not be yet qualified as mux neighbor
            if (neighbor_data.prefix_route && !isSkipNeighbor(neighbor_entry.ip_address))
            {
                continue;
            }

            // Skip slice-suppressed neighbors; converting them here would
            // re-enable the SAI entry we just dropped.
            if (suppressed_neighbors_.find(neighbor_entry) != suppressed_neighbors_.end())
            {
                continue;
            }

            // Check if this neighbor should be a MUX neighbor on the FDB's port.
            string port_name;
            if (getMuxPort(update.entry.mac, neighbor_entry.alias, port_name) &&
                !port_name.empty() && port_name == update.entry.port_name)
            {
                SWSS_LOG_INFO("Converting existing neighbor %s on %s to MUX neighbor due to FDB update",
                              neighbor_entry.ip_address.to_string().c_str(), neighbor_entry.alias.c_str());

                convertNeighborToMux(neighbor_entry, port_name, "due to FDB update");
            }
        }
    }
}

bool MuxOrch::convertNeighborToMux(const NeighborEntry& neighbor_entry, const string& port_name, const string& context)
{
    // Verify MUX cable exists and is properly configured before conversion
    MuxCable* ptr = getMuxCable(port_name);
    if (!ptr)
    {
        SWSS_LOG_WARN("MUX cable for port %s not found, skipping neighbor conversion", port_name.c_str());
        return false;
    }

    // Get tunnel nexthop if needed (for standby state)
    sai_object_id_t tunnel_nh_id = SAI_NULL_OBJECT_ID;
    if (!ptr->isActive())
    {
        tunnel_nh_id = getTunnelNextHopId();
    }

    // Convert to MUX neighbor for prefix based nbr handler before adding the nbr entry to mux port
    // If the mux port uses the host-route nbr handler, convertToPrefixBasedNbr will not be called (short-circuit)
    if (ptr->getNbrHandlerType() == MuxNbrHandlerType::NBR_HANDLER_HOST_ROUTE ||
            neigh_orch_->convertToPrefixBasedNbr(neighbor_entry, tunnel_nh_id))
    {
        // Add to MUX nexthop table
        NextHopKey nh_key = { neighbor_entry.ip_address, neighbor_entry.alias };
        mux_nexthop_tb_[nh_key] = port_name;

        // Update MUX cable with the new neighbor
        ptr->updateNeighbor(nh_key, true);

        SWSS_LOG_NOTICE("Successfully converted neighbor %s on %s to MUX neighbor %s",
                       neighbor_entry.ip_address.to_string().c_str(), 
                       neighbor_entry.alias.c_str(), context.c_str());
        return true;
    }
    else
    {
        SWSS_LOG_ERROR("Failed to convert neighbor %s on %s to MUX neighbor %s",
                     neighbor_entry.ip_address.to_string().c_str(), 
                     neighbor_entry.alias.c_str(), context.c_str());
        return false;
    }
}

void MuxOrch::updateNeighbor(const NeighborUpdate& update)
{
    if (mux_cable_tb_.empty())
    {
        return;
    }

    string alias = update.entry.alias;
    string port, old_port;

    bool is_tunnel_route_installed = isStandaloneTunnelRouteInstalled(update.entry.ip_address);
    // Handling zero MAC neighbor updates
    if (!update.mac)
    {
        /* For neighbors that were previously resolvable but are now unresolvable,
         * we expect such neighbor entries to be deleted prior to a zero MAC update
         * arriving for that same neighbor.
         */

        if (update.add)
        {
            if (is_tunnel_route_installed || createStandaloneTunnelRoute(update.entry.ip_address))
            {
                standalone_zero_mac_neighbors_.insert(update.entry.ip_address);
            }
            /* If the MAC address in the neighbor entry is zero but the neighbor IP
             * is already present in standalone_tunnel_neighbors_, assume we have already
             * added a tunnel route for it and exit early
             */
            return;
        }
    }

    bool had_zero_mac_neighbor = standalone_zero_mac_neighbors_.erase(update.entry.ip_address) > 0;
    /* If the update operation for a neighbor contains a non-zero MAC,
     * remove any existing tunnel routes only if it is unused by mux neighbors.
     * Neighbor deletion code will eventually cleanup this route.
     */
    if (is_tunnel_route_installed)
    {
        removeStandaloneTunnelRoute(update.entry.ip_address);
    }
    if ((is_tunnel_route_installed || had_zero_mac_neighbor) && !update.add)
    {
        IpPrefix pfx(update.entry.ip_address.to_string());
        if (pending_tunnel_route_restores_.erase(pfx) > 0)
        {
            updateRestoreTimer();
        }
        // For deletions, standalone cleanup is complete. The neighbor was never
        // registered with MuxNbrHandler, so skip the downstream isIpInSubnet path
        // to avoid a double remove_route() on the already-removed SAI entry.
        return;
    }

    // Suppress in-slice IPs whose FDB resolves to the slice cable's own port
    if (isSliceConfigured())
    {
        if (update.add)
        {
            std::string fdb_port;
            getMuxPort(update.mac, update.entry.alias, fdb_port);

            MuxCable* slice_cable = nullptr;
            bool suppress = isSuppressedNeighbor(update.entry.ip_address, fdb_port, &slice_cable);

            auto it = suppressed_neighbors_.find(update.entry);

            if (suppress)
            {
                if (it == suppressed_neighbors_.end())
                {
                    // New suppressed neighbor, disable it and add to the suppressed neighbors map
                    if (!neigh_orch_->disableNeighbor(update.entry))
                    {
                        SWSS_LOG_WARN("Slice suppress: disableNeighbor failed for %s on %s",
                                      update.entry.ip_address.to_string().c_str(),
                                      update.entry.alias.c_str());
                        return;
                    }
                    suppressed_neighbors_[update.entry] = update.mac;
                    SWSS_LOG_NOTICE("Slice-suppressed neighbor %s on %s (slice port %s)",
                                    update.entry.ip_address.to_string().c_str(),
                                    update.entry.alias.c_str(),
                                    slice_cable->getMuxName().c_str());
                }
                else
                {
                    // Existing suppressed neighbor, update its MAC.
                    it->second = update.mac;
                }
                return;
            }
            else if (it != suppressed_neighbors_.end())
            {
                // Neighbor is no longer suppressed, re-enable it.
                NeighborEntry nbr = it->first;
                MacAddress saved_mac = it->second;
                suppressed_neighbors_.erase(it);
                if (!neigh_orch_->enableNeighbor(nbr))
                {
                    SWSS_LOG_WARN("Slice unsuppress: enableNeighbor failed for %s on %s",
                                  update.entry.ip_address.to_string().c_str(),
                                  update.entry.alias.c_str());
                    suppressed_neighbors_[nbr] = saved_mac;
                    return;
                }
                SWSS_LOG_NOTICE("Slice-unsuppressed neighbor %s on %s",
                                update.entry.ip_address.to_string().c_str(),
                                update.entry.alias.c_str());
                // Fall through to the mux subnet loop so the now-enabled
                // neighbor gets associated with its mux cable.
            }
        }
        else
        {
            // Neighbor is being deleted, remove it from the suppressed neighbors map.
            suppressed_neighbors_.erase(update.entry);
        }
    }

    // Check if neighbor is in MUX subnet
    for (auto it = mux_cable_tb_.begin(); it != mux_cable_tb_.end(); it++)
    {
        MuxCable* ptr = it->second.get();
        if (ptr->isIpInSubnet(update.entry.ip_address))
        {
            ptr->updateNeighbor(update.entry, update.add);
            return;
        }
    }

    // Handle MUX port-based neighbors
    if (update.add && !getMuxPort(update.mac, update.entry.alias, port))
    {
        return;
    }
    else if (update.add)
    {
        /* Check if the neighbor already exists */
        old_port = getNexthopMuxName(update.entry);

        /* if new port from FDB is empty or same as existing port, return and
         * no further handling is required
         */
        if (port.empty() || old_port == port)
        {
            return;
        }

        addNexthop(update.entry);
    }
    else
    {
        auto it = mux_nexthop_tb_.find(update.entry);
        if (it != mux_nexthop_tb_.end())
        {
            SWSS_LOG_INFO("port %s, nexthop %s", port.c_str(), it->second.c_str());
            port = it->second;
            removeNexthop(update.entry);
        }
    }

    MuxCable* ptr;
    if (!old_port.empty() && old_port != port && isMuxExists(old_port))
    {
        ptr = getMuxCable(old_port);
        ptr->updateNeighbor(update.entry, false);
        addNexthop(update.entry);
    }

    if (!port.empty() && isMuxExists(port))
    {
        ptr = getMuxCable(port);
        ptr->updateNeighbor(update.entry, update.add);
    }
}

void MuxOrch::addNexthop(NextHopKey nh, string muxName)
{
    mux_nexthop_tb_[nh] = muxName;
}

void MuxOrch::removeNexthop(NextHopKey nh)
{
    mux_nexthop_tb_.erase(nh);
}

/**
 * @brief checks if mux nexthop tb contains nexthop
 * @param nexthop NextHopKey
 * @return true if a mux contains the nexthop
 */
bool MuxOrch::containsNextHop(const NextHopKey& nexthop)
{
    return mux_nexthop_tb_.find(nexthop) != mux_nexthop_tb_.end();
}

/**
 * @brief checks if a given nexthop group belongs to a mux
 * @param nextHops NextHopGroupKey
 * @return true if a mux contains any of the nexthops in the group
 *         false if none of the nexthops belong to a mux
 */
bool MuxOrch::isMuxNexthops(const NextHopGroupKey& nextHops)
{
    const std::set<NextHopKey> s_nexthops = nextHops.getNextHops();
    for (auto it = s_nexthops.begin(); it != s_nexthops.end(); it ++)
    {
        if (this->containsNextHop(*it))
        {
            SWSS_LOG_INFO("Found mux nexthop %s", it->to_string().c_str());
            return true;
        }
    }
    SWSS_LOG_INFO("No mux nexthop found");
    return false;
}

bool MuxOrch::hasPrefixBasedMuxNexthop(const std::set<NextHopKey>& nextHops)
{
    for (const auto& nexthop : nextHops)
    {
        auto it = mux_nexthop_tb_.find(nexthop);
        if (it == mux_nexthop_tb_.end())
        {
            continue;
        }

        if (isMuxCablePrefixBased(it->second))
        {
            return true;
        }
    }

    return false;
}

string MuxOrch::getNexthopMuxName(NextHopKey nh)
{
    if (mux_nexthop_tb_.find(nh) == mux_nexthop_tb_.end())
    {
        return std::string();
    }

    return mux_nexthop_tb_[nh];
}

sai_object_id_t MuxOrch::getNextHopId(const NextHopKey &nh)
{
    if (mux_nexthop_tb_.find(nh) == mux_nexthop_tb_.end())
    {
        return SAI_NULL_OBJECT_ID;
    }

    auto mux_name = mux_nexthop_tb_[nh];
    if (!isMuxExists(mux_name))
    {
        SWSS_LOG_INFO("Mux entry for nh '%s' port '%s' doesn't exist",
                       nh.ip_address.to_string().c_str(), mux_name.c_str());
        return SAI_NULL_OBJECT_ID;
    }

    auto ptr = getMuxCable(mux_name);

    return ptr->getNextHopId(nh);
}

void MuxOrch::update(SubjectType type, void *cntx)
{
    SWSS_LOG_ENTER();

    assert(cntx);

    switch(type)
    {
        case SUBJECT_TYPE_NEIGH_CHANGE:
        {
            NeighborUpdate *update = static_cast<NeighborUpdate *>(cntx);
            if (enable_cache_neigh_updates_)
            {
                cached_neigh_updates_.push_back(*update);
            }
            else
            {
                try
                {
                    updateNeighbor(*update);
                }
                catch (const std::exception& e)
                {
                    SWSS_LOG_ERROR("Exception caught while updating neighbor. Error: %s", e.what());
                }
            }
            break;
        }
        case SUBJECT_TYPE_FDB_CHANGE:
        {
            FdbUpdate *update = static_cast<FdbUpdate *>(cntx);
            try
            {
                updateFdb(*update);
            }
            catch (const std::exception& e)
            {
                SWSS_LOG_ERROR("Exception caught while updating FDB. Error: %s", e.what());
            }
            break;
        }
        default:
            /* Received update in which we are not interested
             * Ignore it
             */
            return;
    }
}

MuxOrch::MuxOrch(DBConnector *db, const std::vector<std::string> &tables,
         TunnelDecapOrch* decapOrch, NeighOrch* neighOrch, FdbOrch* fdbOrch) :
         Orch2(db, tables, request_),
         decap_orch_(decapOrch),
         neigh_orch_(neighOrch),
         fdb_orch_(fdbOrch)
{
    handler_map_.insert(handler_pair(CFG_MUX_CABLE_TABLE_NAME, &MuxOrch::handleMuxCfg));
    handler_map_.insert(handler_pair(CFG_PEER_SWITCH_TABLE_NAME, &MuxOrch::handlePeerSwitch));

    prefix_nbrs_supported_ = neighOrch->isNoHostRouteSupported();
    SWSS_LOG_NOTICE("MuxOrch: prefix_nbrs_supported_ = %s", prefix_nbrs_supported_ ? "true" : "false");

    neigh_orch_->attach(this);
    fdb_orch_->attach(this);

    std::unique_ptr<DBConnector> state_db = std::make_unique<DBConnector>("STATE_DB", 0, false, "", true);
    state_mux_cable_table_ = std::make_unique<Table>(state_db.get(), STATE_MUX_CABLE_TABLE_NAME);

    auto interv = timespec { .tv_sec = 1, .tv_nsec = 0 };
    // Owned by Orch::m_consumerMap via ExecutableTimer, whose destructor deletes restore_timer_.
    restore_timer_ = new swss::SelectableTimer(interv);
    auto executor = new ExecutableTimer(restore_timer_, this, "MUX_TUNNEL_ROUTE_RESTORE_TIMER");
    Orch::addExecutor(executor);
}

MuxOrch::~MuxOrch()
{
    gMuxOrch = nullptr;
}

void MuxOrch::detachObservers()
{
    if (neigh_orch_)
    {
        neigh_orch_->detach(this);
        neigh_orch_ = nullptr;
    }
    if (fdb_orch_)
    {
        fdb_orch_->detach(this);
        fdb_orch_ = nullptr;
    }
}

bool MuxOrch::handleMuxCfg(const Request& request)
{
    SWSS_LOG_ENTER();

    auto srv_ip = request.getAttrIpPrefix("server_ipv4");
    auto srv_ip6 = request.getAttrIpPrefix("server_ipv6");

    MuxCableType cable_type = MuxCableType::ACTIVE_STANDBY;
    auto nbr_handler_type = MuxNbrHandlerType::NBR_HANDLER_HOST_ROUTE;
    std::set<IpAddress> skip_neighbors;
    IpPrefix slice_ip6("::/0");
    bool slice_ip6_present = false;

    const auto& port_name = request.getKeyString(0);
    auto op = request.getOperation();

    for (const auto &name : request.getAttrFieldNames())
    {
        if (name == "soc_ipv4")
        {
            auto soc_ip = request.getAttrIpPrefix("soc_ipv4");
            SWSS_LOG_NOTICE("%s: %s was added to ignored neighbor list", port_name.c_str(), soc_ip.getIp().to_string().c_str());
            skip_neighbors.insert(soc_ip.getIp());
        }
        else if (name == "soc_ipv6")
        {
            auto soc_ip6 = request.getAttrIpPrefix("soc_ipv6");
            SWSS_LOG_NOTICE("%s: %s was added to ignored neighbor list", port_name.c_str(), soc_ip6.getIp().to_string().c_str());
            skip_neighbors.insert(soc_ip6.getIp());
        }
        else if (name == "cable_type")
        {
            auto cable_type_str = request.getAttrString("cable_type");
            if (cable_type_str == "active-active")
            {
                cable_type = MuxCableType::ACTIVE_ACTIVE;
            }
        }
        else if (name == "neighbor_mode")
        {
            if (prefix_nbrs_supported_)
            {
                auto use_prefix_nbrs_str = request.getAttrString("neighbor_mode");
                if (use_prefix_nbrs_str == "prefix-route") {
                    nbr_handler_type = MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED;
                }
            }
        }
        else if (name == "server_ipv6_subnet")
        {
            auto pfx = request.getAttrIpPrefix("server_ipv6_subnet");
            if (pfx.getIp().isV4())
            {
                SWSS_LOG_ERROR("Mux port '%s': server_ipv6_subnet must be IPv6, rejecting '%s'",
                               port_name.c_str(), pfx.to_string().c_str());
                return false;
            }
            if (pfx.getIp().isZero())
            {
                SWSS_LOG_ERROR("Mux port '%s': server_ipv6_subnet must not be a zero-base prefix, rejecting '%s'",
                               port_name.c_str(), pfx.to_string().c_str());
                return false;
            }
            slice_ip6 = pfx;
            slice_ip6_present = true;
        }
    }

    if (op == SET_COMMAND)
    {
        if(isMuxExists(port_name))
        {
            SWSS_LOG_INFO("Mux for port '%s' already exists", port_name.c_str());

            // Check if neighbor_mode has changed - dynamic changes are not allowed
            auto mux_cable = getMuxCable(port_name);
            if (mux_cable && mux_cable->getNbrHandlerType() != nbr_handler_type)
            {
                SWSS_LOG_ERROR("Neighbor mode change is not allowed for existing mux port '%s'. "
                              "Current: %s, Requested: %s. Please delete and recreate the mux port.",
                              port_name.c_str(),
                              mux_cable->getNbrHandlerType() == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED ? "prefix-route" : "host-route",
                              nbr_handler_type == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED ? "prefix-route" : "host-route");
                return false;
            }

            // Slice prefix is immutable once set; only check when SET carries it.
            if (mux_cable && slice_ip6_present && !(mux_cable->getSlicePrefix() == slice_ip6))
            {
                SWSS_LOG_ERROR("server_ipv6_subnet change is not allowed for existing mux port '%s'. "
                              "Please delete and recreate the mux port.", port_name.c_str());
                return false;
            }

            return true;
        }

        if (mux_peer_switch_.isZero())
        {
            SWSS_LOG_INFO("Mux Peer switch addr not yet configured, port '%s'", port_name.c_str());
            return false;
        }
        SWSS_LOG_NOTICE("Mux nbr_type set to %s for port %s", nbr_handler_type == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED ?
                "prefix-route" : "host-route", port_name.c_str());

        mux_cable_tb_[port_name] = std::make_unique<MuxCable>
                                   (MuxCable(port_name, srv_ip, srv_ip6, mux_peer_switch_, cable_type, nbr_handler_type, slice_ip6));
        addSkipNeighbors(skip_neighbors, port_name);

        if (slice_ip6_present)
        {
            ++sliced_cable_count_;
            SWSS_LOG_NOTICE("Mux port '%s' configured with server_ipv6_subnet %s (sliced cable count=%zu)",
                            port_name.c_str(), slice_ip6.to_string().c_str(), sliced_cable_count_);
            state_mux_cable_table_->hset(port_name, "server_ipv6_subnet",
                                         slice_ip6.to_string());
        }

        // Set neighbor_mode in state DB MUX_CABLE_TABLE
        std::string neighbor_mode_str = (nbr_handler_type == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED) ? "prefix-route" : "host-route";
        state_mux_cable_table_->hset(port_name, "neighbor_mode", neighbor_mode_str);
        SWSS_LOG_INFO("Set neighbor_mode '%s' for port '%s' in state DB", neighbor_mode_str.c_str(), port_name.c_str());

        // Add neighbors that were learned before this mux port was configured.
        NeighborTable m_neighbors;
        gNeighOrch->getMuxNeighborsForPort(port_name, m_neighbors);
        for (const auto &entry : m_neighbors)
        {
            bool nexthop_found = containsNextHop(entry.first);
            bool is_skip_neighbor = isSkipNeighbor(entry.first.ip_address);
            if (!nexthop_found && !is_skip_neighbor)
            {
                SWSS_LOG_NOTICE("Neighbor %s on %s learned before mux port %s configured. updating...",
                    entry.first.ip_address.to_string().c_str(),
                    entry.second.mac.to_string().c_str(),
                    port_name.c_str()
                );

                // Convert neighbors to MUX neighbors for no-host-route prefix based handling
                if (!entry.second.prefix_route && nbr_handler_type == MuxNbrHandlerType::NBR_HANDLER_PREFIX_BASED)
                {
                    convertNeighborToMux(entry.first, port_name, "during mux config");
                }
                else
                {
                    // Use existing updateNeighbor flow for regular neighbors or already converted MUX neighbors
                    NeighborUpdate neighbor_update = {entry.first, entry.second.mac, 1};
                    updateNeighbor(neighbor_update);
                }
            }
        }

        SWSS_LOG_NOTICE("Mux entry for port '%s' was added, cable type %d", port_name.c_str(), cable_type);
    }
    else
    {
        if(!isMuxExists(port_name))
        {
            SWSS_LOG_ERROR("Mux for port '%s' does not exists", port_name.c_str());
            return true;
        }

        removeSkipNeighbors(skip_neighbors);

        auto it = mux_cable_tb_.find(port_name);
        if (it != mux_cable_tb_.end() && it->second->hasSlicePrefix())
        {
            if (sliced_cable_count_ > 0)
            {
                --sliced_cable_count_;
            }
            SWSS_LOG_NOTICE("Mux port '%s' removed had slice prefix (sliced cable count=%zu)",
                            port_name.c_str(), sliced_cable_count_);
        }
        state_mux_cable_table_->hdel(port_name, "server_ipv6_subnet");
        mux_cable_tb_.erase(port_name);

        SWSS_LOG_NOTICE("Mux cable for port '%s' was removed", port_name.c_str());
    }

    return true;
}

bool MuxOrch::handlePeerSwitch(const Request& request)
{
    SWSS_LOG_ENTER();

    auto peer_ip = request.getAttrIP("address_ipv4");

    const auto& peer_name = request.getKeyString(0);
    auto op = request.getOperation();

    if (op == SET_COMMAND)
    {
        // Create P2P tunnel when peer_ip is available.
        IpAddresses dst_ips = decap_orch_->getDstIpAddresses(MUX_TUNNEL);
        if (!dst_ips.getSize())
        {
            SWSS_LOG_INFO("Mux tunnel not yet created for '%s' peer ip '%s'",
                           MUX_TUNNEL, peer_ip.to_string().c_str());
            return false;
        }
        auto it =  dst_ips.getIpAddresses().begin();
        const IpAddress& dst_ip = *it;

        // Read dscp_mode of MuxTunnel0 from decap_orch
        string dscp_mode_name = decap_orch_->getDscpMode(MUX_TUNNEL);
        if (dscp_mode_name == "")
        {
            SWSS_LOG_NOTICE("dscp_mode for tunnel %s is not available. Will not be applied", MUX_TUNNEL);
        }

        string ecn_mode_name = decap_orch_->getEcnMode(MUX_TUNNEL);
        if (ecn_mode_name == "")
        {
            SWSS_LOG_NOTICE("ecn_mode for tunnel %s is not available. ECN SAI attrs will not be set", MUX_TUNNEL);
        }

        string encap_ecn_mode_name = decap_orch_->getEncapEcnMode(MUX_TUNNEL);
        if (encap_ecn_mode_name == "")
        {
            SWSS_LOG_NOTICE("encap_ecn_mode for tunnel %s is not available. Encap ECN will not be set", MUX_TUNNEL);
        }

        // Read tc_to_dscp_map_id of MuxTunnel0 from decap_orch
        sai_object_id_t tc_to_dscp_map_id = SAI_NULL_OBJECT_ID;
        decap_orch_->getQosMapId(MUX_TUNNEL, encap_tc_to_dscp_field_name, tc_to_dscp_map_id);
        if (tc_to_dscp_map_id == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_NOTICE("tc_to_dscp_map_id for tunnel %s is not available. Will not be applied", MUX_TUNNEL);
        }
        // Read tc_to_queue_map_id of MuxTunnel0 from decap_orch
        sai_object_id_t tc_to_queue_map_id = SAI_NULL_OBJECT_ID;
        decap_orch_->getQosMapId(MUX_TUNNEL, encap_tc_to_queue_field_name, tc_to_queue_map_id);
        if (tc_to_queue_map_id == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_NOTICE("tc_to_queue_map_id for tunnel %s is not available. Will not be applied", MUX_TUNNEL);
        }

        mux_tunnel_id_ = create_tunnel(&peer_ip, &dst_ip, tc_to_dscp_map_id, tc_to_queue_map_id, dscp_mode_name,
                                       ecn_mode_name, encap_ecn_mode_name);
        mux_peer_switch_ = peer_ip;
        SWSS_LOG_NOTICE("Mux peer ip '%s' was added, peer name '%s'",
                         peer_ip.to_string().c_str(), peer_name.c_str());
    }
    else
    {
        SWSS_LOG_NOTICE("Mux peer ip '%s' delete (Not Implemented), peer name '%s'",
                         peer_ip.to_string().c_str(), peer_name.c_str());
    }

    return true;
}

bool MuxOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    try
    {
        auto& tn = request.getTableName();
        if (handler_map_.find(tn) == handler_map_.end())
        {
            SWSS_LOG_ERROR("Mux %s handler is not initialized", tn.c_str());
            return true;
        }

        return ((this->*(handler_map_[tn]))(request));
    }
    catch(std::runtime_error& _)
    {
        SWSS_LOG_ERROR("Mux add operation error %s ", _.what());
        return true;
    }

    return true;
}

bool MuxOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    try
    {
        auto& tn = request.getTableName();
        if (handler_map_.find(tn) == handler_map_.end())
        {
            SWSS_LOG_ERROR("Mux %s handler is not initialized", tn.c_str());
            return true;
        }

        return ((this->*(handler_map_[tn]))(request));
    }
    catch(std::runtime_error& _)
    {
        SWSS_LOG_ERROR("Mux del operation error %s ", _.what());
        return true;
    }

    return true;
}

bool MuxOrch::createStandaloneTunnelRoute(IpAddress neighborIp)
{
    SWSS_LOG_INFO("Creating standalone tunnel route for neighbor %s", neighborIp.to_string().c_str());
    sai_object_id_t tunnel_nexthop = getNextHopTunnelId(MUX_TUNNEL, mux_peer_switch_);
    if (tunnel_nexthop == SAI_NULL_OBJECT_ID) {
        SWSS_LOG_NOTICE("%s nexthop not created yet, ignoring tunnel route creation for %s", MUX_TUNNEL, neighborIp.to_string().c_str());
        return false;
    }
    IpPrefix pfx = neighborIp.to_string();
    if (gRouteOrch && gRouteOrch->isRouteExists(gVirtualRouterId, pfx))
    {
        SWSS_LOG_INFO("Route %s already exists in RouteOrch, skipping standalone tunnel route creation",
                      pfx.to_string().c_str());
        return true;
    }
    sai_status_t status = create_route(pfx, tunnel_nexthop);
    if (status == SAI_STATUS_SUCCESS || status == SAI_STATUS_ITEM_ALREADY_EXISTS)
    {
        if (status == SAI_STATUS_SUCCESS || WarmStart::isWarmStart())
        {
            standalone_tunnel_neighbors_.insert(neighborIp);
        }
        return true;
    }
    return false;
}

void MuxOrch::removeStandaloneTunnelRoute(IpAddress neighborIp)
{
    NeighborEntry neighbor;
    MacAddress mac;

    SWSS_LOG_NOTICE("Removing standalone tunnel route for neighbor %s", neighborIp.to_string().c_str());
    // remove the route prefix if its not a mux neighbor
    if (!gNeighOrch->getNeighborEntry(neighborIp, neighbor, mac) ||
        !isMuxPortPrefixNbr(neighborIp, mac, neighbor.alias))
    {
        IpPrefix pfx = neighborIp.to_string();
        if (!gRouteOrch || !gRouteOrch->isRouteExists(gVirtualRouterId, pfx))
        {
            sai_status_t status = remove_route(pfx);
            if (status != SAI_STATUS_SUCCESS && status != SAI_STATUS_ITEM_NOT_FOUND)
            {
                return;
            }
        }
    }
    standalone_tunnel_neighbors_.erase(neighborIp);
}

bool MuxOrch::tryRestoreMuxTunnelRoute(const IpPrefix &pfx)
{
    if (!pfx.isFullMask() || mux_cable_tb_.empty())
    {
        return true;
    }

    if (gRouteOrch && gRouteOrch->isRouteExists(gVirtualRouterId, pfx))
    {
        return true;
    }

    sai_object_id_t tunnel_nh_id = getTunnelNextHopId();
    bool handled_by_cable = false;
    bool all_restored = true;
    for (auto &it : mux_cable_tb_)
    {
        bool restored = true;
        if (it.second->restoreTunnelRouteEntry(pfx, tunnel_nh_id, restored))
        {
            handled_by_cable = true;
            if (!restored)
            {
                all_restored = false;
            }
        }
    }

    IpAddress ip = pfx.getIp();
    if (!handled_by_cable &&
        standalone_zero_mac_neighbors_.count(ip) > 0 &&
        standalone_tunnel_neighbors_.count(ip) == 0)
    {
        if (!createStandaloneTunnelRoute(ip))
        {
            all_restored = false;
        }
    }

    return all_restored;
}

void MuxOrch::updateRestoreTimer()
{
    if (!restore_timer_)
    {
        return;
    }

    if (pending_tunnel_route_restores_.empty())
    {
        if (restore_timer_armed_)
        {
            restore_timer_->stop();
            restore_timer_armed_ = false;
        }
    }
    else if (!restore_timer_armed_)
    {
        restore_timer_->start();
        restore_timer_armed_ = true;
    }
}

void MuxOrch::retryPendingTunnelRouteRestores()
{
    for (auto it = pending_tunnel_route_restores_.begin();
         it != pending_tunnel_route_restores_.end(); )
    {
        if (tryRestoreMuxTunnelRoute(*it))
        {
            it = pending_tunnel_route_restores_.erase(it);
        }
        else
        {
            ++it;
        }
    }

    updateRestoreTimer();
}

void MuxOrch::doTask(swss::SelectableTimer &timer)
{
    SWSS_LOG_ENTER();
    if (&timer == restore_timer_)
    {
        retryPendingTunnelRouteRestores();
    }
}

bool MuxOrch::updateMuxTunnelRoute(const IpPrefix &pfx, bool route_added)
{
    if (!pfx.isFullMask() || mux_cable_tb_.empty())
    {
        return true;
    }

    IpAddress ip = pfx.getIp();
    if (route_added)
    {
        pending_tunnel_route_restores_.erase(pfx);
        updateRestoreTimer();

        bool ok = true;
        if (standalone_tunnel_neighbors_.count(ip) > 0)
        {
            IpPrefix route_pfx = pfx;
            sai_status_t status = remove_route(route_pfx);
            if (status == SAI_STATUS_SUCCESS || status == SAI_STATUS_ITEM_NOT_FOUND)
            {
                standalone_tunnel_neighbors_.erase(ip);
            }
            else
            {
                ok = false;
            }
        }

        for (auto &it : mux_cable_tb_)
        {
            if (!it.second->removeTunnelRouteEntry(pfx))
            {
                ok = false;
            }
        }

        return ok;
    }

    if (!tryRestoreMuxTunnelRoute(pfx))
    {
        pending_tunnel_route_restores_.insert(pfx);
    }
    else
    {
        pending_tunnel_route_restores_.erase(pfx);
    }
    updateRestoreTimer();
    return true;
}

bool MuxOrch::isMuxTunnelRouteNeeded(const IpPrefix &pfx) const
{
    if (!pfx.isFullMask())
    {
        return false;
    }

    IpAddress ip = pfx.getIp();
    for (const auto &it : mux_cable_tb_)
    {
        if (it.second->hasNeighbor(ip))
        {
            return it.second->usesTunnelRouteEntry();
        }
    }

    return false;
}

bool MuxOrch::isStandaloneTunnelRouteInstalled(const IpAddress& neighborIp)
{
    return standalone_tunnel_neighbors_.find(neighborIp) != standalone_tunnel_neighbors_.end();
}

bool MuxOrch::isStandaloneTunnelNeighborTracked(const IpAddress& neighborIp) const
{
    return standalone_tunnel_neighbors_.count(neighborIp) > 0 ||
           standalone_zero_mac_neighbors_.count(neighborIp) > 0;
}

void MuxOrch::updateCachedNeighbors()
{
    if (!enable_cache_neigh_updates_)
    {
        SWSS_LOG_NOTICE("Skip process cached neighbor updates");
        return;
    }
    if (mux_peer_switch_.isZero())
    {
        SWSS_LOG_NOTICE("Skip process cached neighbor updates, no peer switch addr is configured");
        return;
    }

    while (!cached_neigh_updates_.empty())
    {
        const NeighborUpdate &update = cached_neigh_updates_.back();
        SWSS_LOG_NOTICE("Update cached neighbor %s, add %d",
                        update.entry.ip_address.to_string().c_str(),
                        update.add);
        updateNeighbor(update);
        cached_neigh_updates_.pop_back();
    }
}

MuxCableOrch::MuxCableOrch(DBConnector *db, DBConnector *sdb, const std::string& tableName):
              Orch2(db, tableName, request_),
              app_tunnel_route_table_(db, APP_TUNNEL_ROUTE_TABLE_NAME),
              mux_metric_table_(sdb, STATE_MUX_METRICS_TABLE_NAME)
{
    mux_table_ = unique_ptr<Table>(new Table(db, APP_HW_MUX_CABLE_TABLE_NAME));
}

void MuxCableOrch::updateMuxState(string portName, string muxState)
{
    vector<FieldValueTuple> tuples;
    FieldValueTuple tuple("state", muxState);
    tuples.push_back(tuple);
    mux_table_->set(portName, tuples);
}

void MuxCableOrch::updateMuxMetricState(string portName, string muxState, bool start)
{
    string msg = "orch_switch_" + muxState;
    msg += start? "_start": "_end";

    auto now  = std::chrono::system_clock::now();
    auto now_t = std::chrono::system_clock::to_time_t(now);
    auto dur = now - std::chrono::system_clock::from_time_t(now_t);
    auto micros = std::chrono::duration_cast<std::chrono::microseconds>(dur).count();

    std::tm now_tm;
    gmtime_r(&now_t, &now_tm);

    char buf[256];
    std::strftime(buf, 256, "%Y-%b-%d %H:%M:%S.", &now_tm);

    /*
     * Prepend '0's for 6 point precision
     */
    const int precision = 6;
    auto ms = to_string(micros);
    if (ms.length() < precision)
    {
        ms.insert(ms.begin(), precision - ms.length(), '0');
    }

    string time = string(buf) + ms;

    mux_metric_table_.hset(portName, msg, time);
}

void MuxCableOrch::addTunnelRoute(const NextHopKey &nhKey)
{
    vector<FieldValueTuple> data;
    string key, alias = nhKey.alias;

    IpPrefix pfx = nhKey.ip_address.to_string();
    key = pfx.to_string();

    FieldValueTuple fvTuple("alias", alias);
    data.push_back(fvTuple);

    SWSS_LOG_INFO("Add tunnel route DB '%s:%s'", alias.c_str(), key.c_str());
    app_tunnel_route_table_.set(key, data);
}

void MuxCableOrch::removeTunnelRoute(const NextHopKey &nhKey)
{
    string key, alias = nhKey.alias;

    IpPrefix pfx = nhKey.ip_address.to_string();
    key = pfx.to_string();

    SWSS_LOG_INFO("Remove tunnel route DB '%s:%s'", alias.c_str(), key.c_str());
    app_tunnel_route_table_.del(key);
}

bool MuxCableOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    auto port_name = request.getKeyString(0);

    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    if (!mux_orch->isMuxExists(port_name))
    {
        SWSS_LOG_INFO("Mux entry for port '%s' doesn't exist", port_name.c_str());
        return false;
    }

    auto state = request.getAttrString("state");
    auto mux_obj = mux_orch->getMuxCable(port_name);

    try
    {
        mux_obj->setState(state);
    }
    catch(const std::runtime_error& e)
    {
        SWSS_LOG_ERROR("Mux Error setting state %s for port %s. Error: %s",
                        state.c_str(), port_name.c_str(), e.what());
        mux_obj->rollbackStateChange();
        return true;
    }
    catch (const std::logic_error& e)
    {
        SWSS_LOG_ERROR("Logic error while setting state %s for port %s. Error: %s",
                        state.c_str(), port_name.c_str(), e.what());
        mux_obj->rollbackStateChange();
        return true;
    }
    catch (const std::exception& e)
    {
        SWSS_LOG_ERROR("Exception caught while setting state %s for port %s. Error: %s",
                        state.c_str(), port_name.c_str(), e.what());
        mux_obj->rollbackStateChange();
        return true;
    }

    SWSS_LOG_NOTICE("Mux State set to %s for port %s", state.c_str(), port_name.c_str());

    return true;
}

bool MuxCableOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    auto port_name = request.getKeyString(0);

    SWSS_LOG_NOTICE("Deleting Mux state entry for port %s not implemented", port_name.c_str());

    return true;
}

MuxStateOrch::MuxStateOrch(DBConnector *db, const std::string& tableName) :
              Orch2(db, tableName, request_),
              mux_state_table_(db, STATE_MUX_CABLE_TABLE_NAME)
{
    SWSS_LOG_ENTER();
}

void MuxStateOrch::updateMuxState(string portName, string muxState)
{
    mux_state_table_.hset(portName, "state", muxState);
}

bool MuxStateOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    auto port_name = request.getKeyString(0);

    MuxOrch* mux_orch = gDirectory.get<MuxOrch*>();
    if (!mux_orch->isMuxExists(port_name))
    {
        SWSS_LOG_WARN("Mux entry for port '%s' doesn't exist", port_name.c_str());
        return false;
    }

    auto hw_state = request.getAttrString("state");
    auto mux_obj = mux_orch->getMuxCable(port_name);
    string mux_state;

    try
    {
        mux_state = mux_obj->getState();
    }
    catch(const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Mux error getting state for port %s Error: %s", port_name.c_str(), error.what());
        return false;
    }

    if (mux_obj->isStateChangeInProgress())
    {
        SWSS_LOG_INFO("Mux state change for port '%s' is in-progress", port_name.c_str());
        return false;
    }

    if (mux_state != hw_state)
    {
        if (mux_obj->isStateChangeFailed())
        {
            mux_state = MUX_HW_STATE_ERROR;
        }
        else
        {
            mux_state = MUX_HW_STATE_UNKNOWN;
        }
    }

    SWSS_LOG_NOTICE("Mux setting State DB entry (hw state %s, mux state %s) for port %s",
                     hw_state.c_str(), mux_state.c_str(), port_name.c_str());

    updateMuxState(port_name, mux_state);

    return true;
}

bool MuxStateOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    auto port_name = request.getKeyString(0);

    SWSS_LOG_NOTICE("Deleting state table entry for Mux %s not implemented", port_name.c_str());

    return true;
}
