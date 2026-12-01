#include <unistd.h>
#include <unordered_map>
#include <chrono>
#include <limits.h>
#include <errno.h>
#include <signal.h>
#include "orchdaemon.h"
#include "logger.h"
#include <sairedis.h>
#include "namelabelmapper.h"
#include "warm_restart.h"
#include <iostream>
#include "orch_zmq_config.h"
#include "saihelper.h"

#define SAI_SWITCH_ATTR_CUSTOM_RANGE_BASE SAI_SWITCH_ATTR_CUSTOM_RANGE_START
#include "sairedis.h"
#include "chassisorch.h"
#include "notificationconsumerstatsorch.h"
#include "stporch.h"

using namespace std;
using namespace swss;

/* select() function timeout retry time */
#define SELECT_TIMEOUT 1000

#define APP_FABRIC_MONITOR_PORT_TABLE_NAME      "FABRIC_PORT_TABLE"
#define APP_FABRIC_MONITOR_DATA_TABLE_NAME      "FABRIC_MONITOR_TABLE"

extern sai_switch_api_t*           sai_switch_api;
extern sai_object_id_t             gSwitchId;
extern string                      gMySwitchType;
extern string                      gMySwitchSubType;
volatile sig_atomic_t              gOrchShutdownRequested = 0;

extern void syncd_apply_view();
/*
 * Global orch daemon variables
 */
PortsOrch *gPortsOrch;
FabricPortsOrch *gFabricPortsOrch;
FdbOrch *gFdbOrch;
IntfsOrch *gIntfsOrch;
NeighOrch *gNeighOrch;
RouteOrch *gRouteOrch;
NhgOrch *gNhgOrch;
NhgMapOrch *gNhgMapOrch;
CbfNhgOrch *gCbfNhgOrch;
FgNhgOrch *gFgNhgOrch;
AclOrch *gAclOrch;
PbhOrch *gPbhOrch;
MirrorOrch *gMirrorOrch;
CrmOrch *gCrmOrch;
BufferOrch *gBufferOrch;
QosOrch *gQosOrch;
SwitchOrch *gSwitchOrch;
Directory<Orch*> gDirectory;
NatOrch *gNatOrch;
PolicerOrch *gPolicerOrch;
MlagOrch *gMlagOrch;
IsoGrpOrch *gIsoGrpOrch;
MACsecOrch *gMacsecOrch;
CoppOrch *gCoppOrch;
P4Orch *gP4Orch;
BfdOrch *gBfdOrch;
Srv6Orch *gSrv6Orch;
FlowCounterRouteOrch *gFlowCounterRouteOrch;
DebugCounterOrch *gDebugCounterOrch;
MonitorOrch *gMonitorOrch;
BfdMonitorOrch *gBfdMonitorOrch;
TunnelDecapOrch *gTunneldecapOrch;
StpOrch *gStpOrch;
MuxOrch *gMuxOrch;
IcmpOrch *gIcmpOrch;
HFTelOrch *gHFTOrch;
ShlOrch *gShlOrch;
EvpnMhOrch *gEvpnMhOrch;
L2NhgOrch *gL2NhgOrch;

NameLabelMapper *gLabelMapper;
bool gIsNatSupported = false;
event_handle_t g_events_handle;

#define DEFAULT_MAX_BULK_SIZE 1000
size_t gMaxBulkSize = DEFAULT_MAX_BULK_SIZE;

OrchDaemon::OrchDaemon(DBConnector *applDb, DBConnector *configDb, DBConnector *stateDb, DBConnector *chassisAppDb, ZmqServer *zmqServer) :
        m_applDb(applDb),
        m_configDb(configDb),
        m_stateDb(stateDb),
        m_chassisAppDb(chassisAppDb),
        m_zmqServer(zmqServer)
{
    SWSS_LOG_ENTER();
    m_select = new Select();
    m_lastHeartBeat = std::chrono::high_resolution_clock::now();
}

OrchDaemon::~OrchDaemon()
{
    SWSS_LOG_ENTER();

    /*
     * Stop the ring thread before deleting orch pointers.
     *
     * OrchDaemon::start() always launches ring_thread, but popRingBuffer()
     * returns immediately when gRingBuffer is null (ring mode disabled).
     * In that case ring_thread is still "joinable" after its entry function
     * returns, so this teardown path would otherwise dereference a null
     * gRingBuffer. Before PR #4400 this was unreachable: SIGTERM was not
     * handled, so ~OrchDaemon() never ran on signal-driven shutdown. The
     * new graceful shutdown path reaches this destructor on clean exit and
     * exposes the latent null dereference. Guard the ring buffer accesses
     * so teardown is safe whether ring mode is enabled or not.
     */
    if (ring_thread.joinable()) {
        if (gRingBuffer) {
            // notify the ring_thread to exit
            gRingBuffer->thread_exited = true;
            gRingBuffer->notify();
        }
        // wait for the ring_thread to exit
        ring_thread.join();
        if (gRingBuffer) {
            disableRingBuffer();
        }
    }

    /*
     * Detach observers while all orchs are still alive.
     * m_orchList reverse deletion can destroy a Subject before its
     * Observers (e.g. FdbOrch before MuxOrch/NeighOrch). Calling
     * detachObservers() here avoids the ordering dependency entirely.
     */
    for (auto* orch : m_orchList)
    {
        orch->detachObservers();
    }

    /*
     * Some orchagents call other agents in their destructor.
     * To avoid accessing deleted agent, do deletion in reverse order.
     * NOTE: This is still not a robust solution, as order in this list
     *       does not strictly match the order of construction of agents.
     * For a robust solution, first some cleaning/house-keeping in
     * orchagents management is in order.
     * For now it fixes, possible crash during process exit.
     */
    auto it = m_orchList.rbegin();
    for(; it != m_orchList.rend(); ++it) {
        delete(*it);
    }
    delete m_select;

    events_deinit_publisher(g_events_handle);
}

void OrchDaemon::popRingBuffer()
{
    SWSS_LOG_ENTER();

    // make sure there is only one thread created to run popRingBuffer()
    if (!gRingBuffer || gRingBuffer->thread_created)
        return;

    gRingBuffer->thread_created = true;
    SWSS_LOG_NOTICE("OrchDaemon starts the popRingBuffer thread!");

    while (!gRingBuffer->thread_exited)
    {
        gRingBuffer->pauseThread();

        gRingBuffer->setIdle(false);

        AnyTask func;
        while (gRingBuffer->pop(func)) {
            func();
        }

        gRingBuffer->setIdle(true);
    }
}

/**
 * This function initializes gRingBuffer, otherwise it's nullptr.
 */
void OrchDaemon::enableRingBuffer() {
    gRingBuffer = std::make_shared<RingBuffer>();
    Executor::gRingBuffer = gRingBuffer;
    Orch::gRingBuffer = gRingBuffer;
    SWSS_LOG_NOTICE("RingBuffer created at %p!", (void *)gRingBuffer.get());
}

void OrchDaemon::disableRingBuffer() {
    gRingBuffer = nullptr;
    Executor::gRingBuffer = nullptr;
    Orch::gRingBuffer = nullptr;
}

bool OrchDaemon::init()
{
    SWSS_LOG_ENTER();
    gLabelMapper = new NameLabelMapper();

    string platform = getenv("platform") ? getenv("platform") : "";

    g_events_handle = events_init_publisher("sonic-events-swss");

    gCrmOrch = new CrmOrch(m_configDb, CFG_CRM_TABLE_NAME);

    // Construct the NotificationConsumer stats publisher before any
    // orch that owns a NotificationConsumer it cares to publish, so
    // each of those orchs can call
    // gNotifConsumerStatsOrch->registerConsumer(...) from its
    // constructor.  A null gNotifConsumerStatsOrch means publish is
    // disabled; the registerConsumer call sites all null-check.
    gNotifConsumerStatsOrch = new NotificationConsumerStatsOrch();

    TableConnector stateDbSwitchTable(m_stateDb, STATE_SWITCH_CAPABILITY_TABLE_NAME);
    TableConnector app_switch_table(m_applDb, APP_SWITCH_TABLE_NAME);
    TableConnector conf_asic_sensors(m_configDb, CFG_ASIC_SENSORS_TABLE_NAME);
    TableConnector conf_switch_hash(m_configDb, CFG_SWITCH_HASH_TABLE_NAME);
    TableConnector conf_switch_trim(m_configDb, CFG_SWITCH_TRIMMING_TABLE_NAME);
    TableConnector conf_switch_fast_linkup(m_configDb, CFG_SWITCH_FAST_LINKUP_TABLE_NAME);
    TableConnector conf_suppress_asic_sdk_health_categories(m_configDb, CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME);

    vector<TableConnector> switch_tables = {
        conf_switch_hash,
        conf_switch_trim,
        conf_switch_fast_linkup,
        conf_asic_sensors,
        conf_suppress_asic_sdk_health_categories,
        app_switch_table
    };

    gSwitchOrch = new SwitchOrch(m_applDb, switch_tables, stateDbSwitchTable);

    const int portsorch_base_pri = 40;

    vector<table_name_with_pri_t> ports_tables = {
        { APP_PORT_TABLE_NAME,        portsorch_base_pri + 5 },
        { APP_SEND_TO_INGRESS_PORT_TABLE_NAME,        portsorch_base_pri + 5 },
        { APP_VLAN_TABLE_NAME,        portsorch_base_pri + 2 },
        { APP_VLAN_MEMBER_TABLE_NAME, portsorch_base_pri     },
        { APP_LAG_TABLE_NAME,         portsorch_base_pri + 4 },
        { APP_LAG_MEMBER_TABLE_NAME,  portsorch_base_pri     }
    };

    vector<table_name_with_pri_t> app_fdb_tables = {
        { APP_FDB_TABLE_NAME,        FdbOrch::fdborch_pri},
        { APP_VXLAN_FDB_TABLE_NAME,  FdbOrch::fdborch_pri},
        { APP_MCLAG_FDB_TABLE_NAME,  FdbOrch::fdborch_pri}
    };

    gPortsOrch = new PortsOrch(m_applDb, m_stateDb, ports_tables, m_chassisAppDb);

    // Create EvpnMhOrch early so its ES/DF state is available when PortsOrch
    // processes bridge ports and VLAN members (fixes warm boot ordering)
    TableConnector appDbDfTable(m_applDb, "EVPN_DF_TABLE");
    TableConnector confDbEvpnEsTable(m_configDb, "EVPN_ETHERNET_SEGMENT");

    vector<TableConnector> evpn_df_es_table_connectors = {
        appDbDfTable,
        confDbEvpnEsTable,
    };

    gEvpnMhOrch = new EvpnMhOrch(evpn_df_es_table_connectors);

    TableConnector stateDbFdb(m_stateDb, STATE_FDB_TABLE_NAME);
    TableConnector stateMclagDbFdb(m_stateDb, STATE_MCLAG_REMOTE_FDB_TABLE_NAME);
    gFdbOrch = new FdbOrch(m_applDb, app_fdb_tables, stateDbFdb, stateMclagDbFdb, gPortsOrch,
                           m_configDb);

    TableConnector stateDbBfdSessionTable(m_stateDb, STATE_BFD_SESSION_TABLE_NAME);

    BgpGlobalStateOrch* bgp_global_state_orch;
    bgp_global_state_orch = new BgpGlobalStateOrch(m_configDb, CFG_BGP_DEVICE_GLOBAL_TABLE_NAME);
    gDirectory.set(bgp_global_state_orch);

    gBfdOrch = new BfdOrch(m_applDb, APP_BFD_SESSION_TABLE_NAME, stateDbBfdSessionTable);
    gDirectory.set(gBfdOrch);

    TableConnector stateDbIcmpSessionTable(m_stateDb, STATE_ICMP_ECHO_SESSION_TABLE_NAME);
    gIcmpOrch = new IcmpOrch(m_applDb, APP_ICMP_ECHO_SESSION_TABLE_NAME, stateDbIcmpSessionTable);
    gDirectory.set(gIcmpOrch);

    static const  vector<string> route_pattern_tables = {
        CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME,
    };
    gFlowCounterRouteOrch = new FlowCounterRouteOrch(m_configDb, route_pattern_tables);
    gDirectory.set(gFlowCounterRouteOrch);

    vector<string> stp_tables = {
        APP_STP_VLAN_INSTANCE_TABLE_NAME,
        APP_STP_PORT_STATE_TABLE_NAME,
        APP_STP_FASTAGEING_FLUSH_TABLE_NAME,
        APP_STP_INST_PORT_FLUSH_TABLE_NAME
    };
    gStpOrch = new StpOrch(m_applDb, m_stateDb, stp_tables);
    gDirectory.set(gStpOrch);

    vector<string> vnet_tables = {
            APP_VNET_RT_TABLE_NAME,
            APP_VNET_RT_TUNNEL_TABLE_NAME
    };

    vector<string> cfg_vnet_tables = {
            CFG_VNET_RT_TABLE_NAME,
            CFG_VNET_RT_TUNNEL_TABLE_NAME
    };

    VNetOrch *vnet_orch;
    vnet_orch = new VNetOrch(m_applDb, APP_VNET_TABLE_NAME);

    gDirectory.set(vnet_orch);
    VNetCfgRouteOrch *cfg_vnet_rt_orch = new VNetCfgRouteOrch(m_configDb, m_applDb, cfg_vnet_tables);
    gDirectory.set(cfg_vnet_rt_orch);
    VNetRouteOrch *vnet_rt_orch = new VNetRouteOrch(m_applDb, vnet_tables, vnet_orch);
    gDirectory.set(vnet_rt_orch);
    VRFOrch *vrf_orch = new VRFOrch(m_applDb, APP_VRF_TABLE_NAME, m_stateDb, STATE_VRF_OBJECT_TABLE_NAME);
    gDirectory.set(vrf_orch);
    gMonitorOrch = new MonitorOrch(m_stateDb, STATE_VNET_MONITOR_TABLE_NAME);
    gDirectory.set(gMonitorOrch);
    gBfdMonitorOrch = new BfdMonitorOrch(m_stateDb, STATE_BFD_SESSION_TABLE_NAME);
    gDirectory.set(gBfdMonitorOrch);

    const vector<string> chassis_frontend_tables = {
        CFG_PASS_THROUGH_ROUTE_TABLE_NAME,
    };
    ChassisOrch* chassis_frontend_orch = new ChassisOrch(m_configDb, m_applDb, chassis_frontend_tables, vnet_rt_orch);
    gDirectory.set(chassis_frontend_orch);

    vector<table_name_with_pri_t> intf_tables = {
        { APP_INTF_TABLE_NAME,  IntfsOrch::intfsorch_pri},
        { APP_SAG_TABLE_NAME,   IntfsOrch::intfsorch_pri}
    };

    gIntfsOrch = new IntfsOrch(m_applDb, intf_tables, vrf_orch, m_chassisAppDb);
    gDirectory.set(gIntfsOrch);

    gNeighOrch = new NeighOrch(m_applDb, APP_NEIGH_TABLE_NAME, gIntfsOrch, gFdbOrch, gPortsOrch, m_chassisAppDb);
    gDirectory.set(gNeighOrch);
    gNeighOrch->attach(gBfdOrch);

    const int fgnhgorch_pri = 15;

    vector<table_name_with_pri_t> fgnhg_tables = {
        { CFG_FG_NHG,                 fgnhgorch_pri },
        { CFG_FG_NHG_PREFIX,          fgnhgorch_pri },
        { CFG_FG_NHG_MEMBER,          fgnhgorch_pri }
    };

    gFgNhgOrch = new FgNhgOrch(m_configDb, m_applDb, m_stateDb, fgnhg_tables, gNeighOrch, gIntfsOrch, vrf_orch);
    gDirectory.set(gFgNhgOrch);

    TableConnector srv6_sid_list_table(m_applDb, APP_SRV6_SID_LIST_TABLE_NAME);
    TableConnector srv6_my_sid_table(m_applDb, APP_SRV6_MY_SID_TABLE_NAME);
    TableConnector pic_context_table(m_applDb, APP_PIC_CONTEXT_TABLE_NAME);
    TableConnector srv6_my_sid_cfg_table(m_configDb, CFG_SRV6_MY_SID_TABLE_NAME);

    vector<TableConnector> srv6_tables = {
        srv6_sid_list_table,
        srv6_my_sid_table,
        pic_context_table,
        srv6_my_sid_cfg_table
    };

    gSrv6Orch = new Srv6Orch(m_configDb, m_applDb, srv6_tables, gSwitchOrch, vrf_orch, gNeighOrch);
    gDirectory.set(gSrv6Orch);

    const int routeorch_pri = 5;
    vector<table_name_with_pri_t> route_tables = {
        { APP_ROUTE_TABLE_NAME,        routeorch_pri },
        { APP_LABEL_ROUTE_TABLE_NAME,  routeorch_pri }
    };

    // Enable the fpmsyncd service to send Route events to orchagent via the ZMQ channel.
    auto enable_route_zmq = get_route_perf_zmq_enabled();
    auto route_zmq_server = enable_route_zmq ? dynamic_cast<ZmqRouteServer *>(m_zmqServer) : nullptr;

    gRouteOrch = new RouteOrch(m_applDb, route_tables, gSwitchOrch, gNeighOrch, gIntfsOrch, vrf_orch, gFgNhgOrch, gSrv6Orch, route_zmq_server);
    gNhgOrch = new NhgOrch(m_applDb, APP_NEXTHOP_GROUP_TABLE_NAME);
    gCbfNhgOrch = new CbfNhgOrch(m_applDb, APP_CLASS_BASED_NEXT_HOP_GROUP_TABLE_NAME);

    /*
     * Force the protection-NHG capability probe during init. The accessors
     * self-probe on first call and the probe publishes the NHG_PROTECTION_*
     * fields to STATE_DB|SWITCH_CAPABILITY; without this they would not appear
     * until the first protected route arrived. There is no global enable -- the
     * real gate is the per-call-site isProtectionSupported() check.
     */
    SWSS_LOG_NOTICE("Protection NHG capability: protection=%d, hw_switchover=%d",
                    gNhgOrch->isProtectionSupported() ? 1 : 0,
                    gNhgOrch->isHwSwitchoverSupported() ? 1 : 0);

    gCoppOrch = new CoppOrch(m_applDb, APP_COPP_TABLE_NAME);

    vector<string> tunnel_tables = {
        APP_TUNNEL_DECAP_TABLE_NAME,
        APP_TUNNEL_DECAP_TERM_TABLE_NAME
    };
    gTunneldecapOrch = new TunnelDecapOrch(m_applDb, m_stateDb, m_configDb, tunnel_tables);
    gDirectory.set(gTunneldecapOrch);

    VxlanTunnelOrch *vxlan_tunnel_orch = new VxlanTunnelOrch(m_stateDb, m_applDb, APP_VXLAN_TUNNEL_TABLE_NAME);
    gDirectory.set(vxlan_tunnel_orch);
    VxlanTunnelMapOrch *vxlan_tunnel_map_orch = new VxlanTunnelMapOrch(m_applDb, APP_VXLAN_TUNNEL_MAP_TABLE_NAME);
    gDirectory.set(vxlan_tunnel_map_orch);
    VxlanVrfMapOrch *vxlan_vrf_orch = new VxlanVrfMapOrch(m_applDb, APP_VXLAN_VRF_TABLE_NAME);
    gDirectory.set(vxlan_vrf_orch);


    EvpnNvoOrch* evpn_nvo_orch = new EvpnNvoOrch(m_applDb, APP_VXLAN_EVPN_NVO_TABLE_NAME);
    gDirectory.set(evpn_nvo_orch);

    NvgreTunnelOrch *nvgre_tunnel_orch = new NvgreTunnelOrch(m_configDb, CFG_NVGRE_TUNNEL_TABLE_NAME);
    gDirectory.set(nvgre_tunnel_orch);
    NvgreTunnelMapOrch *nvgre_tunnel_map_orch = new NvgreTunnelMapOrch(m_configDb, CFG_NVGRE_TUNNEL_MAP_TABLE_NAME);
    gDirectory.set(nvgre_tunnel_map_orch);


    vector<string> qos_tables = {
        CFG_TC_TO_QUEUE_MAP_TABLE_NAME,
        CFG_SCHEDULER_TABLE_NAME,
        CFG_DSCP_TO_TC_MAP_TABLE_NAME,
        CFG_MPLS_TC_TO_TC_MAP_TABLE_NAME,
        CFG_DOT1P_TO_TC_MAP_TABLE_NAME,
        CFG_QUEUE_TABLE_NAME,
        CFG_PORT_QOS_MAP_TABLE_NAME,
        CFG_WRED_PROFILE_TABLE_NAME,
        CFG_TC_TO_PRIORITY_GROUP_MAP_TABLE_NAME,
        CFG_PFC_PRIORITY_TO_PRIORITY_GROUP_MAP_TABLE_NAME,
        CFG_PFC_PRIORITY_TO_QUEUE_MAP_TABLE_NAME,
        CFG_DSCP_TO_FC_MAP_TABLE_NAME,
        CFG_EXP_TO_FC_MAP_TABLE_NAME,
        CFG_TC_TO_DOT1P_MAP_TABLE_NAME,
        CFG_TC_TO_DSCP_MAP_TABLE_NAME
    };
    gQosOrch = new QosOrch(m_configDb, qos_tables);

    vector<string> buffer_tables = {
        APP_BUFFER_POOL_TABLE_NAME,
        APP_BUFFER_PROFILE_TABLE_NAME,
        APP_BUFFER_QUEUE_TABLE_NAME,
        APP_BUFFER_PG_TABLE_NAME,
        APP_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME,
        APP_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME
    };
    gBufferOrch = new BufferOrch(m_applDb, m_configDb, m_stateDb, buffer_tables);

    vector<TableConnector> policer_tables = {
        TableConnector(m_configDb, CFG_POLICER_TABLE_NAME),
        TableConnector(m_configDb, CFG_PORT_STORM_CONTROL_TABLE_NAME)
    };

    TableConnector stateDbStorm(m_stateDb, "BUM_STORM_CAPABILITY");
    gPolicerOrch = new PolicerOrch(policer_tables, gPortsOrch);

    TableConnector stateDbMirrorSession(m_stateDb, STATE_MIRROR_SESSION_TABLE_NAME);
    TableConnector confDbMirrorSession(m_configDb, CFG_MIRROR_SESSION_TABLE_NAME);
    gMirrorOrch = new MirrorOrch(stateDbMirrorSession, confDbMirrorSession, gPortsOrch, gRouteOrch, gNeighOrch, gFdbOrch, gPolicerOrch, gSwitchOrch);

    TableConnector confDbAclTable(m_configDb, CFG_ACL_TABLE_TABLE_NAME);
    TableConnector confDbAclTableType(m_configDb, CFG_ACL_TABLE_TYPE_TABLE_NAME);
    TableConnector confDbAclRuleTable(m_configDb, CFG_ACL_RULE_TABLE_NAME);
    TableConnector appDbAclTable(m_applDb, APP_ACL_TABLE_TABLE_NAME);
    TableConnector appDbAclTableType(m_applDb, APP_ACL_TABLE_TYPE_TABLE_NAME);
    TableConnector appDbAclRuleTable(m_applDb, APP_ACL_RULE_TABLE_NAME);

    vector<TableConnector> acl_table_connectors = {
        confDbAclTableType,
        confDbAclTable,
        confDbAclRuleTable,
        appDbAclTable,
        appDbAclRuleTable,
        appDbAclTableType,
    };

    vector<string> dtel_tables = {
        CFG_DTEL_TABLE_NAME,
        CFG_DTEL_REPORT_SESSION_TABLE_NAME,
        CFG_DTEL_INT_SESSION_TABLE_NAME,
        CFG_DTEL_QUEUE_REPORT_TABLE_NAME,
        CFG_DTEL_EVENT_TABLE_NAME
    };

    vector<string> wm_tables = {
        CFG_WATERMARK_TABLE_NAME,
        CFG_FLEX_COUNTER_TABLE_NAME
    };

    WatermarkOrch *wm_orch = new WatermarkOrch(m_configDb, wm_tables);

    vector<string> sflow_tables = {
            APP_SFLOW_TABLE_NAME,
            APP_SFLOW_SESSION_TABLE_NAME,
            APP_SFLOW_SAMPLE_RATE_TABLE_NAME
    };
    SflowOrch *sflow_orch = new SflowOrch(m_applDb,  sflow_tables);

    vector<string> debug_counter_tables = {
        CFG_DEBUG_COUNTER_TABLE_NAME,
        CFG_DEBUG_COUNTER_DROP_REASON_TABLE_NAME,
        CFG_DEBUG_DROP_MONITOR_TABLE_NAME
    };

    gDebugCounterOrch = new DebugCounterOrch(m_configDb, debug_counter_tables, 1000);

    const int natorch_base_pri = 50;

    vector<table_name_with_pri_t> nat_tables = {
        { APP_NAT_DNAT_POOL_TABLE_NAME,  natorch_base_pri + 5 },
        { APP_NAT_TABLE_NAME,            natorch_base_pri + 4 },
        { APP_NAPT_TABLE_NAME,           natorch_base_pri + 3 },
        { APP_NAT_TWICE_TABLE_NAME,      natorch_base_pri + 2 },
        { APP_NAPT_TWICE_TABLE_NAME,     natorch_base_pri + 1 },
        { APP_NAT_GLOBAL_TABLE_NAME,     natorch_base_pri     }
    };

    gNatOrch = new NatOrch(m_applDb, m_stateDb, nat_tables, gRouteOrch, gNeighOrch);

    vector<string> mux_tables = {
        CFG_MUX_CABLE_TABLE_NAME,
        CFG_PEER_SWITCH_TABLE_NAME
    };
    gMuxOrch = new MuxOrch(m_configDb, mux_tables, gTunneldecapOrch, gNeighOrch, gFdbOrch);
    gDirectory.set(gMuxOrch);

    MuxCableOrch *mux_cb_orch = new MuxCableOrch(m_applDb, m_stateDb, APP_MUX_CABLE_TABLE_NAME);
    gDirectory.set(mux_cb_orch);

    MuxStateOrch *mux_st_orch = new MuxStateOrch(m_stateDb, STATE_HW_MUX_CABLE_TABLE_NAME);
    gDirectory.set(mux_st_orch);

    vector<string> macsec_app_tables = {
        APP_MACSEC_PORT_TABLE_NAME,
        APP_MACSEC_EGRESS_SC_TABLE_NAME,
        APP_MACSEC_INGRESS_SC_TABLE_NAME,
        APP_MACSEC_EGRESS_SA_TABLE_NAME,
        APP_MACSEC_INGRESS_SA_TABLE_NAME,
    };

    gMacsecOrch = new MACsecOrch(m_applDb, m_stateDb, macsec_app_tables, gPortsOrch);

    gNhgMapOrch = new NhgMapOrch(m_applDb, APP_FC_TO_NHG_INDEX_MAP_TABLE_NAME);

    gL2NhgOrch = new L2NhgOrch(m_applDb, APP_L2_NEXTHOP_GROUP_TABLE_NAME);

    /*
     * The order of the orch list is important for state restore of warm start and
     * the queued processing in m_toSync map after gPortsOrch->allPortsReady() is set.
     *
     * For the multiple consumers in Orchs, tasks in a table which name is smaller in lexicographic order are processed first
     * when iterating ConsumerMap. This is ensured implicitly by the order of keys in ordered map.
     * For cases when Orch has to process tables in specific order, like PortsOrch during warm start, it has to override Orch::doTask()
     */
    m_orchList = { gSwitchOrch, gCrmOrch, gPortsOrch, gEvpnMhOrch, gBufferOrch, gFlowCounterRouteOrch, gIntfsOrch, gNeighOrch, gNhgMapOrch, gNhgOrch, gCbfNhgOrch, gFgNhgOrch, gRouteOrch, gCoppOrch, gQosOrch, wm_orch, gPolicerOrch, gTunneldecapOrch, sflow_orch, gDebugCounterOrch, gMacsecOrch, bgp_global_state_orch, gBfdOrch, gIcmpOrch, gSrv6Orch, gMuxOrch, mux_cb_orch, gMonitorOrch, gBfdMonitorOrch, gStpOrch, gL2NhgOrch, gNotifConsumerStatsOrch};
    bool initialize_dtel = false;
    if (platform == BFN_PLATFORM_SUBSTRING || platform == VS_PLATFORM_SUBSTRING)
    {
        sai_attr_capability_t capability;
        capability.create_implemented = true;

    /* Will uncomment this when saiobject.h support is added to SONiC */
    /*
    sai_status_t status;

        status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_DTEL, SAI_DTEL_ATTR_SWITCH_ID, &capability);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Could not query Dataplane telemetry capability %d", status);
            exit(EXIT_FAILURE);
        }
    */

        if (capability.create_implemented)
        {
            initialize_dtel = true;
        }
    }

    DTelOrch *dtel_orch = NULL;
    if (initialize_dtel)
    {
        dtel_orch = new DTelOrch(m_configDb, dtel_tables, gPortsOrch);
        m_orchList.push_back(dtel_orch);
    }

    gAclOrch = new AclOrch(acl_table_connectors, m_stateDb,
        gSwitchOrch, gPortsOrch, gMirrorOrch, gNeighOrch, gRouteOrch, dtel_orch);

    vector<string> mlag_tables = {
        { CFG_MCLAG_TABLE_NAME },
        { CFG_MCLAG_INTF_TABLE_NAME }
    };
    gMlagOrch = new MlagOrch(m_configDb, mlag_tables);

    TableConnector appDbIsoGrpTbl(m_applDb, APP_ISOLATION_GROUP_TABLE_NAME);
    vector<TableConnector> iso_grp_tbl_ctrs = {
        appDbIsoGrpTbl
    };

    gIsoGrpOrch = new IsoGrpOrch(iso_grp_tbl_ctrs);

    TableConnector appDbShlTbl(m_applDb, APP_EVPN_SPLIT_HORIZON_TABLE_NAME);
    vector<TableConnector> shl_tbl_ctrs = {
        appDbShlTbl
    };

    gShlOrch = new ShlOrch(shl_tbl_ctrs);

    //
    // Policy Based Hashing (PBH) orchestrator
    //

    TableConnector cfgDbPbhTable(m_configDb, CFG_PBH_TABLE_TABLE_NAME);
    TableConnector cfgDbPbhRuleTable(m_configDb, CFG_PBH_RULE_TABLE_NAME);
    TableConnector cfgDbPbhHashTable(m_configDb, CFG_PBH_HASH_TABLE_NAME);
    TableConnector cfgDbPbhHashFieldTable(m_configDb, CFG_PBH_HASH_FIELD_TABLE_NAME);

    vector<TableConnector> pbhTableConnectorList = {
        cfgDbPbhTable,
        cfgDbPbhRuleTable,
        cfgDbPbhHashTable,
        cfgDbPbhHashFieldTable
    };

    gPbhOrch = new PbhOrch(pbhTableConnectorList, gAclOrch, gPortsOrch);

    m_orchList.push_back(gFdbOrch);
    m_orchList.push_back(gMirrorOrch);
    m_orchList.push_back(gAclOrch);
    m_orchList.push_back(gPbhOrch);
    m_orchList.push_back(chassis_frontend_orch);
    m_orchList.push_back(vrf_orch);
    m_orchList.push_back(vxlan_tunnel_orch);
    m_orchList.push_back(evpn_nvo_orch);
    m_orchList.push_back(vxlan_tunnel_map_orch);
    m_orchList.push_back(gShlOrch);

    if (vxlan_tunnel_orch->isDipTunnelsSupported())
    {
        EvpnRemoteVnip2pOrch* evpn_remote_vni_orch = new EvpnRemoteVnip2pOrch(m_applDb, APP_VXLAN_REMOTE_VNI_TABLE_NAME);
        gDirectory.set(evpn_remote_vni_orch);
        m_orchList.push_back(evpn_remote_vni_orch);
    }
    else
    {
        EvpnRemoteVnip2mpOrch* evpn_remote_vni_orch = new EvpnRemoteVnip2mpOrch(m_applDb, APP_VXLAN_REMOTE_VNI_TABLE_NAME);
        gDirectory.set(evpn_remote_vni_orch);
        m_orchList.push_back(evpn_remote_vni_orch);
    }

    m_orchList.push_back(vxlan_vrf_orch);
    m_orchList.push_back(cfg_vnet_rt_orch);
    m_orchList.push_back(vnet_orch);
    m_orchList.push_back(vnet_rt_orch);
    m_orchList.push_back(gNatOrch);
    m_orchList.push_back(gMlagOrch);
    m_orchList.push_back(gIsoGrpOrch);
    m_orchList.push_back(mux_st_orch);
    m_orchList.push_back(nvgre_tunnel_orch);
    m_orchList.push_back(nvgre_tunnel_map_orch);

    if (m_fabricEnabled)
    {
        // register APP_FABRIC_MONITOR_PORT_TABLE_NAME table
        const int fabric_portsorch_base_pri = 30;
        vector<table_name_with_pri_t> fabric_port_tables = {
           { APP_FABRIC_MONITOR_PORT_TABLE_NAME, fabric_portsorch_base_pri },
           { APP_FABRIC_MONITOR_DATA_TABLE_NAME, fabric_portsorch_base_pri }
        };
        gFabricPortsOrch = new FabricPortsOrch(m_applDb, fabric_port_tables, m_fabricPortStatEnabled, m_fabricQueueStatEnabled);
        m_orchList.push_back(gFabricPortsOrch);
    }

    if (gMySwitchSubType == "SmartSwitch")
    {
        DashEniFwdOrch *dash_eni_fwd_orch = new DashEniFwdOrch(m_configDb, m_applDb, APP_DASH_ENI_FORWARD_TABLE, gNeighOrch);
        gDirectory.set(dash_eni_fwd_orch);
        m_orchList.push_back(dash_eni_fwd_orch);
    }

    vector<string> flex_counter_tables = {
        CFG_FLEX_COUNTER_TABLE_NAME,
        CFG_DEVICE_METADATA_TABLE_NAME
    };

    auto* flexCounterOrch = new FlexCounterOrch(m_configDb, flex_counter_tables);
    m_orchList.push_back(flexCounterOrch);

    gDirectory.set(flexCounterOrch);
    gDirectory.set(gPortsOrch);

    vector<string> pfc_wd_tables = {
        CFG_PFC_WD_TABLE_NAME
    };

    if ((platform == MLNX_PLATFORM_SUBSTRING)  || (platform == VS_PLATFORM_SUBSTRING))
    {

        static const vector<sai_port_stat_t> portStatIds =
        {
            SAI_PORT_STAT_PFC_0_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_1_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_2_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_3_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_4_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_5_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_6_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_7_RX_PAUSE_DURATION_US,
            SAI_PORT_STAT_PFC_0_RX_PKTS,
            SAI_PORT_STAT_PFC_1_RX_PKTS,
            SAI_PORT_STAT_PFC_2_RX_PKTS,
            SAI_PORT_STAT_PFC_3_RX_PKTS,
            SAI_PORT_STAT_PFC_4_RX_PKTS,
            SAI_PORT_STAT_PFC_5_RX_PKTS,
            SAI_PORT_STAT_PFC_6_RX_PKTS,
            SAI_PORT_STAT_PFC_7_RX_PKTS,
        };

        static const vector<sai_queue_stat_t> queueStatIds =
        {
            SAI_QUEUE_STAT_PACKETS,
            SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES,
        };

        static const vector<sai_queue_attr_t> queueAttrIds;

        m_orchList.push_back(new PfcWdSwOrch<PfcWdZeroBufferHandler, PfcWdLossyHandler>(
                    m_configDb,
                    pfc_wd_tables,
                    portStatIds,
                    queueStatIds,
                    queueAttrIds,
                    PFC_WD_POLL_MSECS));
    }
    else if ((platform == MRVL_TL_PLATFORM_SUBSTRING)
	     || (platform == MRVL_PRST_PLATFORM_SUBSTRING)
             || (platform == CLX_PLATFORM_SUBSTRING)
             || (platform == BFN_PLATFORM_SUBSTRING)
             || (platform == NPS_PLATFORM_SUBSTRING))
    {

        static const vector<sai_port_stat_t> portStatIds =
        {
            SAI_PORT_STAT_PFC_0_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_1_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_2_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_3_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_4_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_5_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_6_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_7_RX_PAUSE_DURATION,
            SAI_PORT_STAT_PFC_0_RX_PKTS,
            SAI_PORT_STAT_PFC_1_RX_PKTS,
            SAI_PORT_STAT_PFC_2_RX_PKTS,
            SAI_PORT_STAT_PFC_3_RX_PKTS,
            SAI_PORT_STAT_PFC_4_RX_PKTS,
            SAI_PORT_STAT_PFC_5_RX_PKTS,
            SAI_PORT_STAT_PFC_6_RX_PKTS,
            SAI_PORT_STAT_PFC_7_RX_PKTS,
        };

        static const vector<sai_queue_stat_t> queueStatIds =
        {
            SAI_QUEUE_STAT_PACKETS,
            SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES,
        };

        static const vector<sai_queue_attr_t> queueAttrIds;

        if ((platform == MRVL_PRST_PLATFORM_SUBSTRING) ||
	    (platform == MRVL_TL_PLATFORM_SUBSTRING) ||
	    (platform == CLX_PLATFORM_SUBSTRING) ||
	    (platform == NPS_PLATFORM_SUBSTRING))
        {
            m_orchList.push_back(new PfcWdSwOrch<PfcWdZeroBufferHandler, PfcWdLossyHandler>(
                        m_configDb,
                        pfc_wd_tables,
                        portStatIds,
                        queueStatIds,
                        queueAttrIds,
                        PFC_WD_POLL_MSECS));
        }
        else if (platform == BFN_PLATFORM_SUBSTRING)
        {
            m_orchList.push_back(new PfcWdSwOrch<PfcWdAclHandler, PfcWdLossyHandler>(
                        m_configDb,
                        pfc_wd_tables,
                        portStatIds,
                        queueStatIds,
                        queueAttrIds,
                        PFC_WD_POLL_MSECS));
        }
    }
    else if (platform == BRCM_PLATFORM_SUBSTRING)
    {
        static const vector<sai_port_stat_t> portStatIds =
        {
            SAI_PORT_STAT_PFC_0_RX_PKTS,
            SAI_PORT_STAT_PFC_1_RX_PKTS,
            SAI_PORT_STAT_PFC_2_RX_PKTS,
            SAI_PORT_STAT_PFC_3_RX_PKTS,
            SAI_PORT_STAT_PFC_4_RX_PKTS,
            SAI_PORT_STAT_PFC_5_RX_PKTS,
            SAI_PORT_STAT_PFC_6_RX_PKTS,
            SAI_PORT_STAT_PFC_7_RX_PKTS,
            SAI_PORT_STAT_PFC_0_ON2OFF_RX_PKTS,
            SAI_PORT_STAT_PFC_1_ON2OFF_RX_PKTS,
            SAI_PORT_STAT_PFC_2_ON2OFF_RX_PKTS,
            SAI_PORT_STAT_PFC_3_ON2OFF_RX_PKTS,
            SAI_PORT_STAT_PFC_4_ON2OFF_RX_PKTS,
            SAI_PORT_STAT_PFC_5_ON2OFF_RX_PKTS,
            SAI_PORT_STAT_PFC_6_ON2OFF_RX_PKTS,
            SAI_PORT_STAT_PFC_7_ON2OFF_RX_PKTS,
        };

        static const vector<sai_queue_stat_t> queueStatIds =
        {
            SAI_QUEUE_STAT_PACKETS,
            SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES,
        };

        static const vector<sai_queue_attr_t> queueAttrIds =
        {
            SAI_QUEUE_ATTR_PAUSE_STATUS,
        };

        bool pfcDlrInit = gSwitchOrch->checkPfcDlrInitEnable();
        bool pfcDldrEnable = gSwitchOrch->checkPfcDldrEnable();

        // Override pfcDlrInit if needed, and this change is only for PFC tests.
        if(getenv("PFC_DLR_INIT_ENABLE"))
        {
            string envPfcDlrInit = getenv("PFC_DLR_INIT_ENABLE");
            if(envPfcDlrInit == "1")
            {
                pfcDlrInit = true;
                SWSS_LOG_NOTICE("Override PfcDlrInitEnable to true");
            }
            else if(envPfcDlrInit == "0")
            {
                pfcDlrInit = false;
                // Asking for a software handler also rules out the hardware
                // watchdog, which would otherwise take precedence below. The
                // virtual switch advertises every queue attribute, DLDR
                // included, so without this the software handlers are
                // unreachable there and the tests that set this variable cannot
                // exercise them.
                pfcDldrEnable = false;
                SWSS_LOG_NOTICE("Override PfcDlrInitEnable to false");
            }
        }

        // Both DLDR and DLR_INIT select hardware; DLR_INIT alone selects hybrid.
        const PfcWdRecoveryMode pfcWdMode = selectPfcWdRecoveryMode(pfcDldrEnable, pfcDlrInit);

        if (pfcWdMode == PfcWdRecoveryMode::Hardware)
        {
            SWSS_LOG_NOTICE("Starting hardware-based pfc watchdog");
            // The hardware watchdog reads a queue from SAI while that queue is
            // in storm, so it registers no counters for polling.
            m_orchList.push_back(new PfcWdHwOrch(
                        m_configDb,
                        pfc_wd_tables,
                        portStatIds));
        }
        else if (pfcWdMode == PfcWdRecoveryMode::HybridDlr)
        {
            SWSS_LOG_NOTICE("Starting dlr init handler for pfc watchdog");
            m_orchList.push_back(new PfcWdSwOrch<PfcWdDlrHandler, PfcWdDlrHandler>(
                        m_configDb,
                        pfc_wd_tables,
                        portStatIds,
                        queueStatIds,
                        queueAttrIds,
                        PFC_WD_POLL_MSECS));
        }
        else
        {
            SWSS_LOG_NOTICE("Starting acl handler for pfc watchdog");
            m_orchList.push_back(new PfcWdSwOrch<PfcWdAclHandler, PfcWdLossyHandler>(
                        m_configDb,
                        pfc_wd_tables,
                        portStatIds,
                        queueStatIds,
                        queueAttrIds,
                        PFC_WD_POLL_MSECS));
        }
    } else if (isCiscoPlatform(platform))
    {
        static const vector<sai_port_stat_t> portStatIds =
        {
            SAI_PORT_STAT_PFC_0_RX_PKTS,
            SAI_PORT_STAT_PFC_1_RX_PKTS,
            SAI_PORT_STAT_PFC_2_RX_PKTS,
            SAI_PORT_STAT_PFC_3_RX_PKTS,
            SAI_PORT_STAT_PFC_4_RX_PKTS,
            SAI_PORT_STAT_PFC_5_RX_PKTS,
            SAI_PORT_STAT_PFC_6_RX_PKTS,
            SAI_PORT_STAT_PFC_7_RX_PKTS,
            SAI_PORT_STAT_PFC_0_TX_PKTS,
            SAI_PORT_STAT_PFC_1_TX_PKTS,
            SAI_PORT_STAT_PFC_2_TX_PKTS,
            SAI_PORT_STAT_PFC_3_TX_PKTS,
            SAI_PORT_STAT_PFC_4_TX_PKTS,
            SAI_PORT_STAT_PFC_5_TX_PKTS,
            SAI_PORT_STAT_PFC_6_TX_PKTS,
            SAI_PORT_STAT_PFC_7_TX_PKTS,
        };

        static const vector<sai_queue_stat_t> queueStatIds =
        {
            SAI_QUEUE_STAT_PACKETS,
        };

        static const vector<sai_queue_attr_t> queueAttrIds =
        {
            SAI_QUEUE_ATTR_PAUSE_STATUS,
        };

        // LCOV_EXCL_START: cisco-8000 platform branch is not exercised by the VS test environment
        m_orchList.push_back(new PfcWdSwOrch<PfcWdDlrHandler, PfcWdActionHandler>(
                    m_configDb,
                    pfc_wd_tables,
                    portStatIds,
                    queueStatIds,
                    queueAttrIds,
                    PFC_WD_POLL_MSECS));
        // LCOV_EXCL_STOP
    }

    m_orchList.push_back(&CounterCheckOrch::getInstance(m_configDb));

    vector<string> p4rt_tables = {APP_P4RT_TABLE_NAME};
    m_p4OrchZmqServer = new swss::ZmqServer(m_p4OrchZmqServerEp, "", false, true);
    gP4Orch = new P4Orch(m_applDb, p4rt_tables, m_p4OrchZmqServer, vrf_orch);
    m_orchList.push_back(gP4Orch);

    TableConnector confDbTwampTable(m_configDb, CFG_TWAMP_SESSION_TABLE_NAME);
    TableConnector stateDbTwampTable(m_stateDb, STATE_TWAMP_SESSION_TABLE_NAME);
    TwampOrch *twamp_orch = new TwampOrch(confDbTwampTable, stateDbTwampTable, gSwitchOrch, gPortsOrch, vrf_orch);
    m_orchList.push_back(twamp_orch);

    if (HFTelOrch::isSupportedHFTel(gSwitchId))
    {
        const vector<string> stel_tables = {
            CFG_HIGH_FREQUENCY_TELEMETRY_PROFILE_TABLE_NAME,
            CFG_HIGH_FREQUENCY_TELEMETRY_GROUP_TABLE_NAME
        };
        gHFTOrch = new HFTelOrch(m_configDb, m_stateDb, stel_tables);
        m_orchList.push_back(gHFTOrch);
        SWSS_LOG_NOTICE("High Frequency Telemetry is supported on this platform");
    }
    else
    {
        SWSS_LOG_NOTICE("High Frequency Telemetry is not supported on this platform");
    }

    if (WarmStart::isWarmStart())
    {
        bool suc = warmRestoreAndSyncUp();
        if (!suc)
        {
            return false;
        }
    }

    return true;
}

/* Flush redis through sairedis interface */
void OrchDaemon::flush()
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_FLUSH;
    sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to flush redis pipeline %d", status);
        handleSaiFailure(SAI_API_SWITCH, "set", status, true);
    }

    /*
     * Don't flush if ringbuffer is enable and it is not empty or Idle. Ring buffer thread
     * could trigger notification update.
     *
     * Flush would be triggered later after SELECT_TIMEOUT in main thread again
     * for avoiding race condition.
     */
    if (gRingBuffer &&(!gRingBuffer->IsEmpty() || !gRingBuffer->IsIdle()))
    {
        gRingBuffer->notify();
        SWSS_LOG_WARN("Skip Flush waiting for RingBuffer empty");
    }
    else
    {
        for (auto* orch: m_orchList)
        {
            orch->flushResponses();
        }
    }
}

/* Release the file handle so the log can be rotated */
void OrchDaemon::logRotate() {
    SWSS_LOG_ENTER();
    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_PERFORM_LOG_ROTATE;
    attr.value.booldata = true;
    sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to release the file handle on sairedis log %d", status);
    }
}


void OrchDaemon::initTaskStatsChannel()
{
    SWSS_LOG_ENTER();

    m_taskStatsDb = std::make_unique<swss::DBConnector>("APPL_DB", 0);
    m_taskStatsQuery = std::make_unique<swss::NotificationConsumer>(
            m_taskStatsDb.get(), "ORCH_TASK_STATS_QUERY");
    m_taskStatsReply = std::make_unique<swss::NotificationProducer>(
            m_taskStatsDb.get(), "ORCH_TASK_STATS_REPLY");

    m_select->addSelectable(m_taskStatsQuery.get());
}

void OrchDaemon::handleTaskStatsQuery()
{
    SWSS_LOG_ENTER();

    std::string op;
    std::string data;
    std::vector<swss::FieldValueTuple> req_values;
    m_taskStatsQuery->pop(op, data, req_values);

    std::vector<swss::FieldValueTuple> reply_values;

    if (op == "show")
    {
        reply_values.reserve(m_taskStats.size());
        // Helper: round a P^2 double estimate to a non-negative uint64.
        auto round_p2 = [](double v) -> uint64_t
        {
            return static_cast<uint64_t>(v < 0.0 ? 0.0 : v + 0.5);
        };

        for (auto &kv : m_taskStats)
        {
            auto &s = kv.second;
            // Pipe-separated, 14 fields:
            //   count | total_run_ns
            //   | median_run_ns | q1_run_ns | q3_run_ns | max_run_ns
            //   | high_outliers | low_outliers
            //   | sched_count | total_sched_ns
            //   | median_sched_ns | q1_sched_ns | q3_sched_ns | max_sched_ns
            // Empty slots emit zeros so the CLI can format them as "-".
            uint64_t med_run = (s.count == 0) ? 0 : round_p2(s.median.value());
            uint64_t q1_run  = (s.count == 0) ? 0 : round_p2(s.q1.value());
            uint64_t q3_run  = (s.count == 0) ? 0 : round_p2(s.q3.value());

            uint64_t med_sched = (s.sched_count == 0) ? 0 : round_p2(s.sched_median.value());
            uint64_t q1_sched  = (s.sched_count == 0) ? 0 : round_p2(s.sched_q1.value());
            uint64_t q3_sched  = (s.sched_count == 0) ? 0 : round_p2(s.sched_q3.value());

            std::string v = std::to_string(s.count) + "|"
                          + std::to_string(s.total_ns) + "|"
                          + std::to_string(med_run) + "|"
                          + std::to_string(q1_run) + "|"
                          + std::to_string(q3_run) + "|"
                          + std::to_string(s.max_ns) + "|"
                          + std::to_string(s.high_outliers) + "|"
                          + std::to_string(s.low_outliers) + "|"
                          + std::to_string(s.sched_count) + "|"
                          + std::to_string(s.total_sched_ns) + "|"
                          + std::to_string(med_sched) + "|"
                          + std::to_string(q1_sched) + "|"
                          + std::to_string(q3_sched) + "|"
                          + std::to_string(s.sched_max_ns);
            reply_values.emplace_back(kv.first, v);
        }
        m_taskStatsReply->send("ok", "", reply_values);
    }
    else if (op == "clear")
    {
        for (auto &kv : m_taskStats)
        {
            kv.second.reset();
        }
        m_taskStatsReply->send("ok", "", reply_values);
    }
    else
    {
        SWSS_LOG_WARN("ORCH_TASK_STATS_QUERY: unknown op '%s'", op.c_str());
        m_taskStatsReply->send("error", "unknown op", reply_values);
    }
}

void OrchDaemon::start(long heartBeatInterval)
{
    SWSS_LOG_ENTER();

    Recorder::Instance().sairedis.setRotate(false);

    ring_thread = std::thread(&OrchDaemon::popRingBuffer, this);

    for (Orch *o : m_orchList)
    {
        m_select->addSelectables(o->getSelectables());
    }

    initTaskStatsChannel();

    auto tstart = std::chrono::high_resolution_clock::now();

    while (true)
    {
        Selectable *s;
        int ret;

        if (gOrchShutdownRequested != 0)
        {
            SWSS_LOG_NOTICE("Received signal %d, shutting down orchagent gracefully", gOrchShutdownRequested);
            break;
        }

        ret = m_select->select(&s, SELECT_TIMEOUT);

        if (gOrchShutdownRequested != 0)
        {
            SWSS_LOG_NOTICE("Received signal %d, shutting down orchagent gracefully", gOrchShutdownRequested);
            break;
        }

        auto tend = std::chrono::high_resolution_clock::now();
        heartBeat(tend, heartBeatInterval);

        auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(tend - tstart);

        if (diff.count() >= SELECT_TIMEOUT)
        {
            tstart = std::chrono::high_resolution_clock::now();

            { TaskTimer t(m_taskStats["flush"]); flush(); }
            /*
             * Log an error message periodically if a previous SAI API call failed with
             * an unrecoverable error.
             */
            string orchHealthError;
            if (getSaiFailureStatus(orchHealthError))
            {
                SWSS_LOG_ERROR("%s", orchHealthError.c_str());
            }

            flush();
        }

        if (ret == Select::ERROR)
        {
            if (errno == EINTR && gOrchShutdownRequested != 0)
            {
                SWSS_LOG_NOTICE("Interrupted by signal %d, shutting down orchagent gracefully", gOrchShutdownRequested);
                break;
            }
            SWSS_LOG_NOTICE("Error: %s!\n", strerror(errno));
            continue;
        }

        if (ret == Select::TIMEOUT)
        {
            /* Let sairedis to flush all SAI function call to ASIC DB.
             * Normally the redis pipeline will flush when enough request
             * accumulated. Still it is possible that small amount of
             * requests live in it. When the daemon has nothing to do, it
             * is a good chance to flush the pipeline  */
            { TaskTimer t(m_taskStats["flush"]); flush(); }

            if (gRingBuffer)
            {
                if (!gRingBuffer->IsEmpty() || !gRingBuffer->IsIdle())
                {
                    gRingBuffer->notify();
                }
                else
                {
                    for (Orch *o : m_orchList)
                        o->doTask();
                }
            }

            continue;
        }

        // check if logroate is requested
        if (Recorder::Instance().sairedis.isRotate())
        {
            SWSS_LOG_NOTICE("Performing %s log rotate", Recorder::Instance().sairedis.getName().c_str());
            Recorder::Instance().sairedis.setRotate(false);
            { TaskTimer t(m_taskStats["logRotate"]); logRotate(); }
        }

        if (s == m_taskStatsQuery.get())
        {
            handleTaskStatsQuery();
            continue;
        }

        auto *c = (Executor *)s;
        { TaskTimer t(m_taskStats[c->getName()]); c->execute(); }

        /* After each iteration, periodically check all m_toSync map to
         * execute all the remaining tasks that need to be retried. */

        if (!gRingBuffer || (gRingBuffer->IsEmpty() && gRingBuffer->IsIdle()))
        {
            for (Orch *o : m_orchList)
                o->doTask();
        }
        /*
         * Asked to check warm restart readiness.
         * Not doing this under Select::TIMEOUT condition because of
         * the existence of finer granularity ExecutableTimer with select
         */
        if (gSwitchOrch && gSwitchOrch->checkRestartReady())
        {
            bool ret = warmRestartCheck();
            if (ret)
            {
                // Orchagent is ready to perform warm restart, stop processing any new db data.
                // but should finish data that already in the ring
                if (gRingBuffer)
                {
                    while (!gRingBuffer->IsEmpty() || !gRingBuffer->IsIdle())
                    {
                        gRingBuffer->notify();
                        std::this_thread::sleep_for(std::chrono::milliseconds(SLEEP_MSECONDS));
                    }
                }

                // Should sleep here or continue handling timers and etc.??
                if (!gSwitchOrch->checkRestartNoFreeze())
                {
                    // Disable FDB aging
                    gSwitchOrch->setAgingFDB(0);

                    // Disable FDB learning on all bridge ports
                    if (gPortsOrch)
                    {
                        for (auto& pair: gPortsOrch->getAllPorts())
                        {
                            auto& port = pair.second;
                            gPortsOrch->setBridgePortLearningFDB(port, SAI_BRIDGE_PORT_FDB_LEARNING_MODE_DISABLE);
                        }
                    }

                    // Flush sairedis's redis pipeline
                    { TaskTimer t(m_taskStats["flush"]); flush(); }

                    SWSS_LOG_WARN("Orchagent is frozen for warm restart!");
                    freezeAndHeartBeat(UINT_MAX, heartBeatInterval);
                }
            }
        }
    }
}

#ifdef GCOV_ENABLED
extern "C" void __gcov_dump(void);
extern "C" void __gcov_reset(void);
#endif

void terminate_process_on_signal(int signo)
{
    /*
     * Restore the default disposition and unblock the signal, then deliver it
     * to ourselves. The default action for SIGTERM/SIGINT terminates the
     * process, so the exit status seen by the parent (supervisord) is
     * "killed by signal", not a normal exit(0). Only async-signal-safe calls
     * are used, and no destructors or atexit handlers run.
     */
    signal(signo, SIG_DFL);

    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, signo);
    sigprocmask(SIG_UNBLOCK, &sigset, nullptr);

    raise(signo);

    /*
     * Not reached unless the signal failed to terminate the process. Use a
     * non-zero status outside supervisord's default exitcodes (0,2) so the
     * exit is still reported as unexpected.
     */
    _exit(128 + signo);
}

void exit_if_graceful_shutdown_requested(void (*terminate_fn)(int))
{
    if (gOrchShutdownRequested == 0)
    {
        return;
    }

    const int signo = gOrchShutdownRequested;

    SWSS_LOG_NOTICE("Exiting on graceful shutdown request (signal %d) without running destructors", signo);

    /*
     * Drain the async swss recorder before exiting: setAsync(false) stops the
     * recorder worker only after any queued records have been written out.
     */
    Recorder::Instance().swss.setAsync(false);

#ifdef GCOV_ENABLED
    /*
     * Terminating via a signal skips libgcov's exit hook, so persist coverage
     * data explicitly. Reset the counters afterwards so a unit-test caller
     * passing a non-terminating terminate_fn still dumps the remainder of its
     * run at exit.
     */
    __gcov_dump();
    __gcov_reset(); // LCOV_EXCL_LINE (resets its own arc counter, so it can never self-report)
#endif

    /*
     * Do not exit with status 0: supervisord treats exit code 0 as an expected
     * exit, so supervisor-proc-exit-listener would not restart the container
     * when this critical process is killed. Die from the original signal
     * instead so the exit is reported as unexpected.
     */
    terminate_fn(signo);
}

/*
 * Try to perform orchagent state restore and dynamic states sync up if
 * warm start request is detected.
 */
bool OrchDaemon::warmRestoreAndSyncUp()
{
    SWSS_LOG_ENTER();

    WarmStart::setWarmStartState("orchagent", WarmStart::INITIALIZED);

    // Configure response publisher before warm-boot starts.
    configureResponsePublisherForWarmBoot(/*warm_boot_start=*/true);

    for (Orch *o : m_orchList)
    {
        o->bake();
    }

    // let's cache the neighbor updates in mux orch and
    // process them after everything being settled.
    gMuxOrch->enableCachingNeighborUpdate();

    /*
     * Three iterations are needed.
     *
     * First iteration: switchorch, Port init/hostif create part of portorch, buffers configuration
     *
     * Second iteration: port speed/mtu/fec_mode/pfc_asym/admin_status config,
     * other orch(s) which wait for port to become ready.
     *
     * Third iteration: Drain remaining data that are out of order.
     */

    for (auto it = 0; it < 3; it++)
    {
        SWSS_LOG_DEBUG("The current doTask iteration is %d", it);

        for (Orch *o : m_orchList)
        {
            if (o == gMirrorOrch) {
                SWSS_LOG_DEBUG("Skipping mirror processing until the end");
                continue;
            }

            o->doTask();
        }
    }

    gMuxOrch->updateCachedNeighbors();
    gMuxOrch->disableCachingNeighborUpdate();

    // MirrorOrch depends on everything else being settled before it can run,
    // and mirror ACL rules depend on MirrorOrch, so run these two at the end
    // after the rest of the data has been processed.
    gMirrorOrch->doTask();
    gAclOrch->doTask();

    // Configure response publisher after warm-boot completes.
    configureResponsePublisherForWarmBoot(/*warm_boot_start=*/false);

    /*
     * At this point, all the pre-existing data should have been processed properly, and
     * orchagent should be in exact same state of pre-shutdown.
     * Perform restore validation as needed.
     */
    bool suc = warmRestoreValidation();
    if (!suc)
    {
        SWSS_LOG_ERROR("Orchagent state restore failed");
        return false;
    }

    SWSS_LOG_NOTICE("Orchagent state restore done");

    syncd_apply_view();

    for (Orch *o : m_orchList)
    {
        o->onWarmBootEnd();
    }

    /*
     * Note. Arp sync up is handled in neighsyncd.
     * The "RECONCILED" state of orchagent doesn't mean the state related to neighbor is up to date.
     */
    WarmStart::setWarmStartState("orchagent", WarmStart::RECONCILED);
    return true;
}

/*
 * Get tasks to sync for consumers of each orch being managed by this orch daemon
 */
void OrchDaemon::getTaskToSync(vector<string> &ts)
{
    for (Orch *o : m_orchList)
    {
        o->dumpPendingTasks(ts);
    }
}


/* Perform basic validation after start restore for warm start */
bool OrchDaemon::warmRestoreValidation()
{
    /*
     * No pending task should exist for any of the consumer at this point.
     * All the prexisting data in appDB and configDb have been read and processed.
     */
    vector<string> ts;
    getTaskToSync(ts);
    if (ts.size() != 0)
    {
        // TODO: Update this section accordingly once pre-warmStart consistency validation is ready.
        SWSS_LOG_NOTICE("There are pending consumer tasks after restore: ");
        for(auto &s : ts)
        {
            SWSS_LOG_NOTICE("%s", s.c_str());
        }
    }
    WarmStart::setWarmStartState("orchagent", WarmStart::RESTORED);
    return ts.empty();
}

/*
 * Reply with "READY" notification if no pending tasks, and return true.
 * Ortherwise reply with "NOT_READY" notification and return false.
 * Further consideration is needed as to when orchagent is treated as warm restart ready.
 * For now, no pending task should exist in any orch agent.
 */
bool OrchDaemon::warmRestartCheck()
{
    std::vector<swss::FieldValueTuple> values;
    std::string op = "orchagent";
    std::string data = "READY";
    bool ret = true;

    vector<string> ts;
    getTaskToSync(ts);

    if (ts.size() != 0)
    {
        SWSS_LOG_NOTICE("WarmRestart check found pending tasks: ");
        for(auto &s : ts)
        {
            SWSS_LOG_NOTICE("    %s", s.c_str());
        }
        if (!gSwitchOrch->skipPendingTaskCheck())
        {
            data = "NOT_READY";
            ret = false;
        }
        else
        {
            SWSS_LOG_NOTICE("Orchagent objects dependency check skipped");
        }
    }

    SWSS_LOG_NOTICE("Restart check result: %s", data.c_str());
    gSwitchOrch->restartCheckReply(op,  data, values);
    return ret;
}

void OrchDaemon::addOrchList(Orch *o)
{
    m_orchList.push_back(o);
}

void OrchDaemon::configureResponsePublisherForWarmBoot(bool warm_boot_start)
{
     for (Orch *o : m_orchList)
     {
        /* During warmboot, we will enable setWarmbootStateOnFailure, so that
         * failure during warmboot will update the warmboot state to FAILED
         * indicating that the reconciliation process failed. */
        o->setWarmbootStateOnFailure("orchagent", warm_boot_start);

        /* During warmboot, we will disable setEnableNotify, so that no
         * response notification will be generated when processing warmboot
         * entries. The response notification is not needed during warmboot as
         * there is no application client receiving the response during
         * warmboot. */
        o->setEnableNotify(!warm_boot_start);
     }
}


void OrchDaemon::heartBeat(std::chrono::time_point<std::chrono::high_resolution_clock> tcurrent, long interval)
{
    if (interval == 0)
    {
        // disable heart beat feature when interval is 0
        return;
    }

    // output heart beat message to SYSLOG
    auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(tcurrent - m_lastHeartBeat);
    if (diff.count() >= interval)
    {
        m_lastHeartBeat = tcurrent;
        // output heart beat message to supervisord with 'PROCESS_COMMUNICATION_STDOUT' event: http://supervisord.org/events.html
        cout << "<!--XSUPERVISOR:BEGIN-->heartbeat<!--XSUPERVISOR:END-->" << endl;
    }
}

void OrchDaemon::freezeAndHeartBeat(unsigned int duration, long interval)
{
    while (duration > 0)
    {
        // Send heartbeat message to prevent Orchagent stuck alert.
        auto tend = std::chrono::high_resolution_clock::now();
        heartBeat(tend, interval);

        duration--;
        sleep(1);
    }
}

FabricOrchDaemon::FabricOrchDaemon(DBConnector *applDb, DBConnector *configDb, DBConnector *stateDb, DBConnector *chassisAppDb, ZmqServer *zmqServer) :
    OrchDaemon(applDb, configDb, stateDb, chassisAppDb, zmqServer),
    m_applDb(applDb),
    m_configDb(configDb)
{
    SWSS_LOG_ENTER();
    SWSS_LOG_NOTICE("FabricOrchDaemon starting...");
}

bool FabricOrchDaemon::init()
{
    SWSS_LOG_ENTER();
    SWSS_LOG_NOTICE("FabricOrchDaemon init");

    const int fabric_portsorch_base_pri = 30;
    vector<table_name_with_pri_t> fabric_port_tables = {
        { APP_FABRIC_MONITOR_PORT_TABLE_NAME, fabric_portsorch_base_pri },
        { APP_FABRIC_MONITOR_DATA_TABLE_NAME, fabric_portsorch_base_pri }
    };
    gFabricPortsOrch = new FabricPortsOrch(m_applDb, fabric_port_tables);
    addOrchList(gFabricPortsOrch);

    vector<string> flex_counter_tables = {
        CFG_FLEX_COUNTER_TABLE_NAME
    };
    addOrchList(new FlexCounterOrch(m_configDb, flex_counter_tables));

    return true;
}

DpuOrchDaemon::DpuOrchDaemon(DBConnector *applDb, DBConnector *configDb, DBConnector *stateDb, DBConnector *chassisAppDb, DBConnector *dpuAppDb, DBConnector *dpuAppstateDb, ZmqServer *zmqServer) :
    OrchDaemon(applDb, configDb, stateDb, chassisAppDb, zmqServer),
    m_dpu_appDb(dpuAppDb),
    m_dpu_appstateDb(dpuAppstateDb)
{
    SWSS_LOG_ENTER();
    SWSS_LOG_NOTICE("DpuOrchDaemon starting...");
}

bool DpuOrchDaemon::init()
{
    SWSS_LOG_NOTICE("DpuOrchDaemon init...");
    OrchDaemon::init();

    // Enable the gNMI service to send DASH events to orchagent via the ZMQ channel.
    ZmqServer *dash_zmq_server = nullptr;
    if (get_feature_status(ORCH_NORTHBOND_DASH_ZMQ_ENABLED, true))
    {
        SWSS_LOG_NOTICE("Enable the gNMI service to send DASH events to orchagent via the ZMQ channel.");
        dash_zmq_server = m_zmqServer;
    }

    vector<string> dash_vnet_tables = {
        APP_DASH_VNET_TABLE_NAME,
        APP_DASH_VNET_MAPPING_TABLE_NAME
    };
    DashVnetOrch *dash_vnet_orch = new DashVnetOrch(m_dpu_appDb, dash_vnet_tables, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_vnet_orch);

    vector<string> dash_tables = {
        APP_DASH_APPLIANCE_TABLE_NAME,
        APP_DASH_ROUTING_TYPE_TABLE_NAME,
        APP_DASH_ENI_TABLE_NAME,
        APP_DASH_ENI_ROUTE_TABLE_NAME,
        APP_DASH_QOS_TABLE_NAME
    };

    DashOrch *dash_orch = new DashOrch(m_dpu_appDb, dash_tables, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_orch);

    vector<string> dash_ha_tables = {
        APP_DASH_HA_SET_TABLE_NAME,
        APP_DASH_HA_SCOPE_TABLE_NAME,
        APP_BFD_SESSION_TABLE_NAME
    };

    DashHaOrch *dash_ha_orch = new DashHaOrch(m_dpu_appDb, dash_ha_tables, dash_orch, gBfdOrch, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_ha_orch);

    vector<string> dash_route_tables = {
        APP_DASH_ROUTE_TABLE_NAME,
        APP_DASH_ROUTE_RULE_TABLE_NAME,
        APP_DASH_ROUTE_GROUP_TABLE_NAME
    };

    DashRouteOrch *dash_route_orch = new DashRouteOrch(m_dpu_appDb, dash_route_tables, dash_orch, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_route_orch);

    vector<string> dash_acl_tables = {
        APP_DASH_PREFIX_TAG_TABLE_NAME,
        APP_DASH_ACL_IN_TABLE_NAME,
        APP_DASH_ACL_OUT_TABLE_NAME,
        APP_DASH_ACL_GROUP_TABLE_NAME,
        APP_DASH_ACL_RULE_TABLE_NAME
    };
    DashAclOrch *dash_acl_orch = new DashAclOrch(m_dpu_appDb, dash_acl_tables, dash_orch, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_acl_orch);

    vector<string> dash_tunnel_tables = {
        APP_DASH_TUNNEL_TABLE_NAME
    };
    DashTunnelOrch *dash_tunnel_orch = new DashTunnelOrch(m_dpu_appDb, dash_tunnel_tables, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_tunnel_orch);

    vector<string> dash_meter_tables = {
        APP_DASH_METER_POLICY_TABLE_NAME,
        APP_DASH_METER_RULE_TABLE_NAME
    };

    DashMeterOrch *dash_meter_orch = new DashMeterOrch(m_dpu_appDb, dash_meter_tables, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_meter_orch);

    vector<string> dash_port_map_tables = {
        APP_DASH_OUTBOUND_PORT_MAP_TABLE_NAME,
        APP_DASH_OUTBOUND_PORT_MAP_RANGE_TABLE_NAME
    };
    DashPortMapOrch *dash_port_map_orch = new DashPortMapOrch(m_dpu_appDb, dash_port_map_tables, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_port_map_orch);

    vector<string> dash_ha_flow_tables = {
        APP_DASH_FLOW_SYNC_SESSION_TABLE_NAME,
        APP_DASH_FLOW_DUMP_FILTER_TABLE_NAME
    };
    DashHaFlowOrch *dash_ha_flow_orch = new DashHaFlowOrch(m_dpu_appDb, dash_ha_flow_tables, m_dpu_appstateDb, dash_zmq_server);
    gDirectory.set(dash_ha_flow_orch);

    addOrchList(dash_acl_orch);
    addOrchList(dash_vnet_orch);
    addOrchList(dash_route_orch);
    addOrchList(dash_orch);
    addOrchList(dash_tunnel_orch);
    addOrchList(dash_meter_orch);
    addOrchList(dash_ha_orch);
    addOrchList(dash_port_map_orch);
    addOrchList(dash_ha_flow_orch);

    return true;
}
