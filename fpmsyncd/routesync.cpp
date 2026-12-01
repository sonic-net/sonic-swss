#include <netlink/route/link.h>
#include <netlink/route/route.h>
#include <netlink/route/nexthop.h>
#include "logger.h"
#include "select.h"
#include "netmsg.h"
#include "ipprefix.h"
#include "dbconnector.h"
#include "lib/orch_zmq_config.h"
#include "lib/fpm_protection_ids.h"
#include "producerstatetable.h"
#include "fpmsyncd/fpmlink.h"
#include "fpmsyncd/routesync.h"
#include "fpmsyncd/macsync.h"
#include "fpmsyncd/fpm/fpm.h"
#include "macaddress.h"
#include "converter.h"
#include <string.h>
#include <arpa/inet.h>
#include <linux/pkt_cls.h>
#include <linux/nexthop.h>
#include <linux/lwtunnel.h>
#include <linux/rtnetlink.h>
#include <linux/seg6_iptunnel.h>

using namespace std;
using namespace swss;

namespace {
const string fpmGroupField = "nexthop_group";
const string fpmTypeField = "type";
const vector<FieldValueTuple> fpmIdRecord{{"NULL", "NULL"}};
bool protectionIdType(uint32_t id, fpm_nhg_type type)
{
    return NHG_ID_TYPE(id) == static_cast<uint32_t>(type);
}

bool protectionMemberFields(const l2_nhg_member_msg &msg, vector<FieldValueTuple> &fields)
{
    // Dedicated protection IDs stay disjoint from kernel L2 objects. A valid
    // L2 protection Member is accepted but remains inert in L2NhgOrch.
    if (!protectionIdType(msg.l2nm_nh_id, FPM_NHG_TYPE_L3_BPP_NH) ||
        (msg.l2nm_type != L2_NHG_MEMBER_TYPE_L2 && msg.l2nm_type != L2_NHG_MEMBER_TYPE_L3) ||
        (msg.l2nm_family != AF_INET && msg.l2nm_family != AF_INET6)) return false;
    const auto *vtep = reinterpret_cast<const uint8_t *>(&msg.l2nm_remote_vtep);
    const auto addressSize = msg.l2nm_family == AF_INET ? sizeof(in_addr) : sizeof(in6_addr);
    if (all_of(vtep, vtep + addressSize, [](uint8_t byte) { return byte == 0; })) return false;
    const bool missingMac = all_of(begin(msg.l2nm_router_mac), end(msg.l2nm_router_mac),
                                  [](uint8_t b) { return b == 0; });
    const bool routed = msg.l2nm_type == L2_NHG_MEMBER_TYPE_L3;
    if (routed && (missingMac || (msg.l2nm_router_mac[0] & 1))) return false;
    char address[INET6_ADDRSTRLEN];
    if (!inet_ntop(msg.l2nm_family, &msg.l2nm_remote_vtep, address, sizeof(address))) return false;
    // Explicitly clear a preceding routed Member's RMAC on replacement.
    fields = {{"remote_vtep", address}, {"type", routed ? "l3" : "l2"},
              {"router_mac", routed ? MacAddress(msg.l2nm_router_mac).to_string() : ""}};
    return true;
}
enum class FpmRowKind { Invalid, Member, Group };
FpmRowKind fpmRowKind(const vector<FieldValueTuple> &row)
{
    bool group = false, typed = false, member = false;
    for (const auto &field : row)
    {
        if (fvField(field) == fpmGroupField) group = true;
        if (fvField(field) == fpmTypeField)
        {
            typed = true; member = fvValue(field) == "l3" || fvValue(field) == "l2";
        }
    }
    if (group) return typed ? FpmRowKind::Invalid : FpmRowKind::Group;
    return member ? FpmRowKind::Member : FpmRowKind::Invalid;
}
}

#if BYTE_ORDER == LITTLE_ENDIAN
#define ntohll(x) (((uint64_t)ntohl((x)&0xFFFFFFFF) << 32) | ntohl((uint32_t)(((x)>>32) & 0xFFFFFFFFU)))
#define htonll(x) (((uint64_t)htonl((x)&0xFFFFFFFF) << 32) | htonl((uint32_t)(((x)>>32) & 0xFFFFFFFFU)))
#else
#define htonll(x) (x)
#define ntohll(x) (x)
#endif

#define VXLAN_IF_NAME_PREFIX    "Brvxlan"
#define VNET_PREFIX             "Vnet"
#define VRF_PREFIX              "Vrf"
#define MGMT_VRF_PREFIX         "mgmt"

#define NHG_DELIMITER ','
#define MY_SID_KEY_DELIMITER ':'

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif

#ifndef NDA_RTA
#define NDA_RTA(r)                                                             \
    ((struct rtattr *)(((char *)(r)) + NLMSG_ALIGN(sizeof(struct ndmsg))))
#endif

#ifndef NHA__RTA
#define NHA_RTA(r)                                                             \
    ((struct rtattr *)(((char *)(r)) + NLMSG_ALIGN(sizeof(struct nhmsg))))
#endif

#define VXLAN_VNI             0
#define VXLAN_RMAC            3
#define NH_ENCAP_VXLAN      100
#define LWTUNNEL_ENCAP_IP 2
#define LWTUNNEL_ENCAP_IP6 4
#define LWTUNNEL_IP_ID    1

#define NH_ENCAP_SRV6_ROUTE         101

#define IPV4_MAX_BYTE       4
#define IPV6_MAX_BYTE      16
#define IPV4_MAX_BITLEN    32
#define IPV6_MAX_BITLEN    128

#define ETHER_ADDR_STRLEN (3*ETH_ALEN)

#define DEFAULT_SRV6_MY_SID_BLOCK_LEN "32"
#define DEFAULT_SRV6_MY_SID_NODE_LEN "16"
#define DEFAULT_SRV6_MY_SID_FUNC_LEN "16"
#define DEFAULT_SRV6_MY_SID_ARG_LEN "0"

enum srv6_localsid_action {
	SRV6_LOCALSID_ACTION_UNSPEC				= 0,
	SRV6_LOCALSID_ACTION_END				= 1,
	SRV6_LOCALSID_ACTION_END_X				= 2,
	SRV6_LOCALSID_ACTION_END_T				= 3,
	SRV6_LOCALSID_ACTION_END_DX2			= 4,
	SRV6_LOCALSID_ACTION_END_DX6			= 5,
	SRV6_LOCALSID_ACTION_END_DX4			= 6,
	SRV6_LOCALSID_ACTION_END_DT6			= 7,
	SRV6_LOCALSID_ACTION_END_DT4			= 8,
	SRV6_LOCALSID_ACTION_END_DT46			= 9,
	SRV6_LOCALSID_ACTION_B6_ENCAPS			= 10,
	SRV6_LOCALSID_ACTION_B6_ENCAPS_RED		= 11,
	SRV6_LOCALSID_ACTION_B6_INSERT			= 12,
	SRV6_LOCALSID_ACTION_B6_INSERT_RED		= 13,
	SRV6_LOCALSID_ACTION_UN					= 14,
	SRV6_LOCALSID_ACTION_UA					= 15,
	SRV6_LOCALSID_ACTION_UDX2				= 16,
	SRV6_LOCALSID_ACTION_UDX6				= 17,
	SRV6_LOCALSID_ACTION_UDX4				= 18,
	SRV6_LOCALSID_ACTION_UDT6				= 19,
	SRV6_LOCALSID_ACTION_UDT4				= 20,
	SRV6_LOCALSID_ACTION_UDT46				= 21,
};

enum {
	SRV6_LOCALSID_UNSPEC			= 0,
	SRV6_LOCALSID_SID_VALUE			= 1,
	SRV6_LOCALSID_FORMAT			= 2,
	SRV6_LOCALSID_ACTION			= 3,
	SRV6_LOCALSID_VRFNAME			= 4,
	SRV6_LOCALSID_NH6				= 5,
	SRV6_LOCALSID_NH4				= 6,
	SRV6_LOCALSID_IIF				= 7,
	SRV6_LOCALSID_OIF				= 8,
	SRV6_LOCALSID_BPF				= 9,
	SRV6_LOCALSID_SIDLIST			= 10,
	SRV6_LOCALSID_ENCAP_SRC_ADDR	= 11,
	SRV6_LOCALSID_IFNAME			= 12,
};

enum {
	SRV6_LOCALSID_FORMAT_UNSPEC			= 0,
	SRV6_LOCALSID_FORMAT_BLOCK_LEN		= 1,
	SRV6_LOCALSID_FORMAT_NODE_LEN		= 2,
	SRV6_LOCALSID_FORMAT_FUNC_LEN		= 3,
	SRV6_LOCALSID_FORMAT_ARG_LEN		= 4,
};

enum {
    ROUTE_ENCAP_SRV6_UNSPEC            = 0,
    ROUTE_ENCAP_SRV6_VPN_SID           = 1,
    ROUTE_ENCAP_SRV6_ENCAP_SRC_ADDR    = 2,
    ROUTE_ENCAP_SRV6_PIC_ID            = 3,
    ROUTE_ENCAP_SRV6_NH_ID             = 4,
};

#define MAX_MULTIPATH_NUM 514

char ifname_unknown[IFNAMSIZ] = "unknown";

/* Returns name of the protocol passed number represents */
static string getProtocolString(int proto)
{
    static constexpr size_t protocolNameBufferSize = 128;
    char buffer[protocolNameBufferSize] = {};

    if (!rtnl_route_proto2str(proto, buffer, sizeof(buffer)))
    {
        return std::to_string(proto);
    }

    return buffer;
}

/* Helper to create unique pointer with custom destructor */
template<typename T, typename F>
static decltype(auto) makeUniqueWithDestructor(T* ptr, F func)
{
    return std::unique_ptr<T, F>(ptr, func);
}

template<typename T>
static decltype(auto) makeNlAddr(const T& ip)
{
    nl_addr* addr;
    nl_addr_parse(ip.to_string().c_str(), AF_UNSPEC, &addr);
    return makeUniqueWithDestructor(addr, nl_addr_put);
}


RouteSync::RouteSync(RedisPipeline *pipeline) :
    // When route_performance zmq is enabled, route events must be sent to orchagent via the ZMQ channel.
    m_zmqClient(create_route_perf_zmq_client()),
    m_routeTable(createProducerStateTable(pipeline, APP_ROUTE_TABLE_NAME, true, m_zmqClient)),
    m_nexthop_groupTable(pipeline, APP_NEXTHOP_GROUP_TABLE_NAME, true),
    m_label_routeTable(createProducerStateTable(pipeline, APP_LABEL_ROUTE_TABLE_NAME, true, m_zmqClient)),
    m_pic_context_groupTable(pipeline, APP_PIC_CONTEXT_TABLE_NAME, true),
    m_vnet_routeTable(pipeline, APP_VNET_RT_TABLE_NAME, true),
    m_vnet_tunnelTable(pipeline, APP_VNET_RT_TUNNEL_TABLE_NAME, true),
    m_evpn_shlTable(pipeline, "EVPN_SPLIT_HORIZON_TABLE", true),
    m_evpn_dfTable(pipeline, "EVPN_DF_TABLE", true),
    m_evpn_esBackupNhgTable(pipeline, "EVPN_ES_BACKUP_NHG_TABLE", true),
    m_fpmProtectionPipeline(pipeline),
    m_fpmL2Rows(pipeline->getDBConnector(), APP_L2_NEXTHOP_GROUP_TABLE_NAME),
    m_fpmL2Ids(pipeline->getDBConnector(), FPM_PROTECTION_ID_TABLE),
    m_fpmL2Table(pipeline, APP_L2_NEXTHOP_GROUP_TABLE_NAME, true),
    m_fpmL2Pending(pipeline->getDBConnector(), m_fpmL2Table.getStateHashPrefix() + APP_L2_NEXTHOP_GROUP_TABLE_NAME),
    m_warmStartHelper(pipeline, m_routeTable.get(), APP_ROUTE_TABLE_NAME, "bgp", "bgp"),
    m_srv6MySidTable(pipeline, APP_SRV6_MY_SID_TABLE_NAME, true),
    m_srv6SidListTable(pipeline, APP_SRV6_SID_LIST_TABLE_NAME, true),
    m_nl_sock(NULL), m_link_cache(NULL)
{
    m_warmStartHelper.registerTable(pipeline, &m_srv6MySidTable, APP_SRV6_MY_SID_TABLE_NAME);
    /* EVPN MH entries must be reconciled into their own tables, not into ROUTE_TABLE */
    m_warmStartHelper.registerTable(pipeline, &m_evpn_shlTable, m_evpn_shlTable.getTableName());
    m_warmStartHelper.registerTable(pipeline, &m_evpn_dfTable, m_evpn_dfTable.getTableName());
    // Protection bindings are flushed/replayed with FPM, not retained by route warm reconciliation.
    m_nl_sock = nl_socket_alloc();
    nl_connect(m_nl_sock, NETLINK_ROUTE);
    rtnl_link_alloc_cache(m_nl_sock, AF_UNSPEC, &m_link_cache);

    // On the ZMQ route path, steady-state route/label-route writes are coalesced
    // and drained in batches by a dedicated send thread, so ingest never blocks
    // on a full ZMQ socket.
    if (isNbZmqEnabled())
    {
        try
        {
            m_stateDb = std::make_shared<DBConnector>("STATE_DB", 0);
        }
        catch (const std::exception &e)
        {
            // Telemetry is best-effort: start the coalescer without a STATE_DB
            // handle rather than fail route delivery.
            m_stateDb.reset();
            SWSS_LOG_WARN("route-send telemetry disabled, STATE_DB connect failed: %s",
                          e.what());
        }
        m_routeCoalescer = std::make_shared<RouteSendCoalescer>(
            m_routeTable.get(), m_label_routeTable.get(), m_zmqClient.get(), m_stateDb.get());
    }
}

void RouteSync::startRouteCoalescer()
{
    if (m_routeCoalescer)
    {
        m_routeCoalescer->start();
    }
}

void RouteSync::retireRouteCoalescer()
{
    if (m_routeCoalescer)
    {
        // stop() joins the send thread, so no coalesced write can land after
        // reconcile has decided the delta. Entries it cannot deliver are
        // counted in routes_lost_total.
        if (m_routeCoalescer->stop())
        {
            SWSS_LOG_NOTICE("route send coalescer retired for warm restart");
        }
        m_routeCoalescer.reset();
    }
}

bool RouteSync::zmqTableId(const ProducerStateTable & table, RouteSendCoalescer::TableId & id) const
{
    if (&table == m_routeTable.get())
    {
        id = RouteSendCoalescer::TableId::Route;
        return true;
    }
    if (&table == m_label_routeTable.get())
    {
        id = RouteSendCoalescer::TableId::LabelRoute;
        return true;
    }
    return false;
}

bool RouteSync::coalescerActive() const
{
    // Null once warm restart starts (retireRouteCoalescer), so reconcile owns
    // the route tables for the rest of the process.
    return m_routeCoalescer != nullptr;
}

void RouteSync::setRouteWithWarmRestart(FieldValueTupleWrapperBase & fvw,
                                        ProducerStateTable & table )
{
    setTableWithWarmRestart(fvw, table, APP_ROUTE_TABLE_NAME);
}

void RouteSync::setTableWithWarmRestart(FieldValueTupleWrapperBase &fvw,
                                        ProducerStateTable &table,
                                        const std::string &tableName)
{
    bool warmRestartInProgress = m_warmStartHelper.inProgress();

    if (!warmRestartInProgress)
    {
        RouteSendCoalescer::TableId tblId;
        if (coalescerActive() && zmqTableId(table, tblId))
        {
            // Steady-state ZMQ route write: upsert into the coalescing map and
            // let the send thread own the ZMQ post. The ZMQ wrapper emits a
            // single SET, so [0] is that SET; the non-ZMQ wrapper prefixes a DEL.
            // Const ref to lifetime-extend the returned vector.
            const auto &kcoVec = fvw.KeyOpFieldsValuesTupleVector();
            if (kcoVec.size() != 1)
            {
                SWSS_LOG_ERROR("Dropping route: coalescer expects the single-SET ZMQ "
                               "KCO layout, got %zu tuples", kcoVec.size());
                return;
            }
            m_routeCoalescer->upsertKco(tblId, kcoVec[0]);
        }
        else
        {
            table.set(fvw.KeyOpFieldsValuesTupleVector());
        }
    }
    else
    {
        if(isNbZmqEnabled()) {
            m_warmStartHelper.insertRefreshMap(tableName, fvw.KeyOpFieldsValuesTupleVector()[0]);
        } else {
            m_warmStartHelper.insertRefreshMap(tableName, fvw.KeyOpFieldsValuesTupleVector()[1]);
        }
    }
}

void RouteSync::setTable(FieldValueTupleWrapperBase & fvw,
                         ProducerStateTable & table )
{
    // Note: VNET tables don't use warm restart helper, so we directly set
    table.set(fvw.KeyOpFieldsValuesTupleVector());
}

void RouteSync::delWithWarmRestart(FieldValueTupleWrapperBase && fvw,
                                   ProducerStateTable & table)
{
    delTableWithWarmRestart(std::move(fvw), table, APP_ROUTE_TABLE_NAME);
}

void RouteSync::delTableWithWarmRestart(FieldValueTupleWrapperBase &&fvw,
                                        ProducerStateTable &table,
                                        const std::string &tableName)
{
    bool warmRestartInProgress = m_warmStartHelper.inProgress();
    if (!warmRestartInProgress) {
        RouteSendCoalescer::TableId tblId;
        if (coalescerActive() && zmqTableId(table, tblId))
        {
            m_routeCoalescer->upsertDel(tblId, fvw.key);
        }
        else
        {
            table.del(fvw.key);
        }
    } else {
        m_warmStartHelper.insertRefreshMap(tableName, fvw.KeyOpFieldsValuesTupleVectorForDel());
    }
}

RouteSync::~RouteSync()
{
    // Stop the send thread first so it stops touching the ZMQ tables before they
    // are torn down (best-effort final drain happens inside stop()).
    if (m_routeCoalescer)
    {
        m_routeCoalescer->stop();
    }
    if (m_link_cache)
    {
        nl_cache_free(m_link_cache);
        m_link_cache = nullptr;
    }
    if (m_nl_sock)
    {
        nl_close(m_nl_sock);
        nl_socket_free(m_nl_sock);
        m_nl_sock = nullptr;
    }
}

char *RouteSync::prefixMac2Str(char *mac, char *buf, int size)
{
    char *ptr = buf;

    if (!mac)
    {
        return NULL;
    }
    if (!buf)
    {
        return NULL;
    }

    snprintf(ptr, (ETHER_ADDR_STRLEN), "%02x:%02x:%02x:%02x:%02x:%02x",
            (uint8_t)mac[0], (uint8_t)mac[1],
            (uint8_t)mac[2], (uint8_t)mac[3],
            (uint8_t)mac[4], (uint8_t)mac[5]);
    return ptr;
}

/**
 * parseRtAttrNested() - Parses a nested route attribute
 * @tb:         Pointer to array for storing rtattr in.
 * @max:        Max number to store.
 * @rta:        Pointer to rtattr to look for nested items in.
 */
void RouteSync::parseRtAttrNested(struct rtattr **tb, int max,
                                                            struct rtattr *rta)
{
	netlink_parse_rtattr(tb, max, (struct rtattr *)RTA_DATA(rta), (int)RTA_PAYLOAD(rta));
}

/**
 * @parseEncap() - Parses encapsulated attributes
 * @tb:         Pointer to rtattr to look for nested items in.
 * @labels:     Pointer to store vni in.
 *
 * Return:      void.
 */
void RouteSync::parseEncap(struct rtattr *tb, uint32_t &encap_value, string &rmac)
{
    struct rtattr *tb_encap[VXLAN_RMAC + 1] = {0};
    char mac_buf[MAX_ADDR_SIZE+1] = {0};
    char mac_val[MAX_ADDR_SIZE+1] = {0};
    int rmac_idx;

    parseRtAttrNested(tb_encap, VXLAN_RMAC, tb);

    /*
     * NH_ENCAP_VXLAN (100) path (evpn_mh FRR): VNI at index 0 as uint32,
     *   RMAC at index 1.
     * LWTUNNEL_ENCAP_IP{6} path: VNI at LWTUNNEL_IP_ID (1) as uint64,
     *   RMAC at VXLAN_RMAC (3).
     */
    if (tb_encap[VXLAN_VNI])
    {
        encap_value = *(uint32_t *)RTA_DATA(tb_encap[VXLAN_VNI]);
        rmac_idx = 1;
    }
    else if (tb_encap[LWTUNNEL_IP_ID])
    {
        encap_value = ntohll((*(uint64_t *)RTA_DATA(tb_encap[LWTUNNEL_IP_ID]))) & 0xFFFFFFFF;
        rmac_idx = VXLAN_RMAC;
    }
    else
    {
        SWSS_LOG_NOTICE("parseEncap: Missing VNI in encap attributes");
        return;
    }

    if (!tb_encap[rmac_idx])
    {
        SWSS_LOG_NOTICE("parseEncap: Missing VXLAN_RMAC in encap attributes");
        return;
    }

    memcpy(mac_buf, RTA_DATA(tb_encap[rmac_idx]), ETH_ALEN);
    SWSS_LOG_INFO("Rx MAC %s VNI %u",
        prefixMac2Str(mac_buf, mac_val, ETHER_ADDR_STRLEN), encap_value);
    rmac = mac_val;

    return;
}

/**
 * @parseEncapSrv6SteerRoute() - Parses encapsulated SRv6 attributes
 * @tb:         Pointer to rtattr to look for nested items in.
 * @vpn_sid:    (output) VPN SID.
 * @src_addr:   (output) source address for SRv6 encapsulation
 *
 * Return:      void.
 */
void RouteSync::parseEncapSrv6SteerRoute(struct rtattr *tb, string &vpn_sid,
                               string &src_addr)
{
    struct rtattr *tb_encap[256] = {};
    char vpn_sid_buf[MAX_ADDR_SIZE + 1] = {0};
    char src_addr_buf[MAX_ADDR_SIZE + 1] = {0};

    parseRtAttrNested(tb_encap, 256, tb);

    if (tb_encap[ROUTE_ENCAP_SRV6_VPN_SID])
    {
        vpn_sid += inet_ntop(AF_INET6, RTA_DATA(tb_encap[ROUTE_ENCAP_SRV6_VPN_SID]),
                             vpn_sid_buf, MAX_ADDR_SIZE);
    }

    if (tb_encap[ROUTE_ENCAP_SRV6_ENCAP_SRC_ADDR])
    {
        src_addr +=
            inet_ntop(AF_INET6, RTA_DATA(tb_encap[ROUTE_ENCAP_SRV6_ENCAP_SRC_ADDR]),
                      src_addr_buf, MAX_ADDR_SIZE);
    }

    SWSS_LOG_INFO("Rx vpn_sid:%s src_addr:%s ", vpn_sid.c_str(),
                  src_addr.c_str());

    return;
}

const char *RouteSync::mySidAction2Str(uint32_t action)
{
    switch (action)
    {
        case SRV6_LOCALSID_ACTION_UNSPEC:
            return "unspec";
        case SRV6_LOCALSID_ACTION_END:
            return "end";
        case SRV6_LOCALSID_ACTION_END_X:
            return "end.x";
        case SRV6_LOCALSID_ACTION_END_T:
            return "end.t";
        case SRV6_LOCALSID_ACTION_END_DX6:
            return "end.dx6";
        case SRV6_LOCALSID_ACTION_END_DX4:
            return "end.dx4";
        case SRV6_LOCALSID_ACTION_END_DT6:
            return "end.dt6";
        case SRV6_LOCALSID_ACTION_END_DT4:
            return "end.dt4";
        case SRV6_LOCALSID_ACTION_END_DT46:
            return "end.dt46";
        case SRV6_LOCALSID_ACTION_UN:
            return "un";
        case SRV6_LOCALSID_ACTION_UA:
            return "ua";
        case SRV6_LOCALSID_ACTION_UDX6:
            return "udx6";
        case SRV6_LOCALSID_ACTION_UDX4:
            return "udx4";
        case SRV6_LOCALSID_ACTION_UDT6:
            return "udt6";
        case SRV6_LOCALSID_ACTION_UDT4:
            return "udt4";
        case SRV6_LOCALSID_ACTION_UDT46:
            return "udt46";
        default:
            return "unknown";
    }
}

bool RouteSync::parseEncapSrv6VpnRoute(struct rtattr *tb, uint32_t &pic_id,
                               uint32_t &nhg_id)
{
    struct rtattr *tb_encap[256] = {};

    parseRtAttrNested(tb_encap, 256, tb);

    if (tb_encap[ROUTE_ENCAP_SRV6_PIC_ID])
        pic_id = *((uint32_t *)RTA_DATA(tb_encap[ROUTE_ENCAP_SRV6_PIC_ID]));
    else {
        SWSS_LOG_ERROR("Failed to find rtattr ROUTE_ENCAP_SRV6_PIC_ID");
        return false;
    }

    if (tb_encap[ROUTE_ENCAP_SRV6_NH_ID])
        nhg_id = *((uint32_t *)RTA_DATA(tb_encap[ROUTE_ENCAP_SRV6_NH_ID]));
    else {
        SWSS_LOG_ERROR("Failed to find rtattr ROUTE_ENCAP_SRV6_NH_ID");
        return false;
    }

    SWSS_LOG_INFO("pic_id:%d nhg_id:%d ", pic_id, nhg_id);

    return true;
}

/**
 * @parseSrv6MySidFormat() - Parses srv6 MySid format
 * @tb:         Pointer to rtattr to look for nested items in.
 * @block_len:  (output) locator block length
 * @node_len:   (output) locator node length
 * @func_len:   (output) function length
 * @arg_len:    (output) argument length
 *
 * Return:      true on success, false otherwise.
 */
bool RouteSync::parseSrv6MySidFormat(struct rtattr *tb,
                                        string &block_len,
                                        string &node_len, string &func_len,
                                        string &arg_len)
{
    struct rtattr *tb_my_sid_format[256] = {};
    uint8_t block_len_buf, node_len_buf, func_len_buf, arg_len_buf;

    parseRtAttrNested(tb_my_sid_format, 4, tb);

    if (tb_my_sid_format[SRV6_LOCALSID_FORMAT_BLOCK_LEN])
    {
        block_len_buf = *(uint8_t *)RTA_DATA(
            tb_my_sid_format[SRV6_LOCALSID_FORMAT_BLOCK_LEN]);
        block_len += to_string(block_len_buf);
    }
    else
    {
        block_len += DEFAULT_SRV6_MY_SID_BLOCK_LEN;
    }

    if (tb_my_sid_format[SRV6_LOCALSID_FORMAT_NODE_LEN])
    {
        node_len_buf = *(uint8_t *)RTA_DATA(
            tb_my_sid_format[SRV6_LOCALSID_FORMAT_NODE_LEN]);
        node_len += to_string(node_len_buf);
    }
    else
    {
        node_len += DEFAULT_SRV6_MY_SID_NODE_LEN;
    }

    if (tb_my_sid_format[SRV6_LOCALSID_FORMAT_FUNC_LEN])
    {
        func_len_buf = *(uint8_t *)RTA_DATA(
            tb_my_sid_format[SRV6_LOCALSID_FORMAT_FUNC_LEN]);
        func_len += to_string(func_len_buf);
    }
    else
    {
        func_len += DEFAULT_SRV6_MY_SID_FUNC_LEN;
    }

    if (tb_my_sid_format[SRV6_LOCALSID_FORMAT_ARG_LEN])
    {
        arg_len_buf = *(uint8_t *)RTA_DATA(
            tb_my_sid_format[SRV6_LOCALSID_FORMAT_ARG_LEN]);
        arg_len += to_string(arg_len_buf);
    }
    else
    {
        /* arg_len is optional, by default arg_len is 0 */
        arg_len += DEFAULT_SRV6_MY_SID_ARG_LEN;
    }

    SWSS_LOG_INFO("Rx Srv6 MySid block_len:%s node_len:%s func_len:%s arg_len:%s",
                  block_len.c_str(), node_len.c_str(), func_len.c_str(),
                  arg_len.c_str());

    return true;
}

/**
 * @parseSrv6MySid() - Parses sRv6 MySid attributes
 * @tb:         Pointer to rtattr to look for nested items in.
 * @block_len:  (output) locator block length
 * @node_len:   (output) locator node length
 * @func_len:   (output) function length
 * @arg_len:    (output) argument length
 * @action:     (output) behavior defined for the MySID.
 * @vrf:        (output) VRF name.
 * @adj:        (output) adjacency.
 *
 * Return:      true on success, false otherwise.
 */
bool RouteSync::parseSrv6MySid(struct rtattr *tb[], string &block_len,
                                  string &node_len, string &func_len,
                                  string &arg_len, string &action,
                                  string &vrf, string &adj, string &intf)
{
    uint32_t action_buf = SRV6_LOCALSID_ACTION_UNSPEC;
    char vrf_buf[IFNAMSIZ + 1] = {0};
    char adj_buf[MAX_ADDR_SIZE + 1] = {0};
    char intf_buf[IFNAMSIZ + 1] = {0};

    if (tb[SRV6_LOCALSID_FORMAT])
    {
        if (!parseSrv6MySidFormat(tb[SRV6_LOCALSID_FORMAT], block_len,
                                node_len, func_len, arg_len))
        {
            SWSS_LOG_ERROR("Invalid Srv6 MySid format: block_len=%s, "
                "node_len=%s, func_len=%s, arg_len=%s",
                block_len.c_str(), node_len.c_str(), func_len.c_str(), arg_len.c_str());

            return false;
        }
    }

    if (tb[SRV6_LOCALSID_ACTION])
    {
        action_buf = *(uint32_t *)RTA_DATA(tb[SRV6_LOCALSID_ACTION]);
    }

    if (tb[SRV6_LOCALSID_NH6])
    {
        struct in6_addr *nh6 =
            (struct in6_addr *)RTA_DATA(tb[SRV6_LOCALSID_NH6]);

        inet_ntop(AF_INET6, nh6, adj_buf, MAX_ADDR_SIZE);
    }

    if (tb[SRV6_LOCALSID_NH4])
    {
        struct in_addr *nh4 =
            (struct in_addr *)RTA_DATA(tb[SRV6_LOCALSID_NH4]);

        inet_ntop(AF_INET, nh4, adj_buf, MAX_ADDR_SIZE);
    }

    if (tb[SRV6_LOCALSID_VRFNAME])
    {
        memcpy(vrf_buf, (char *)RTA_DATA(tb[SRV6_LOCALSID_VRFNAME]),
               strlen((char *)RTA_DATA(tb[SRV6_LOCALSID_VRFNAME])));
    }

    if (tb[SRV6_LOCALSID_IFNAME])
    {
        memcpy(intf_buf, (char *)RTA_DATA(tb[SRV6_LOCALSID_IFNAME]),
               strlen((char *)RTA_DATA(tb[SRV6_LOCALSID_IFNAME])));
    }

    action = mySidAction2Str(action_buf);
    vrf = vrf_buf;
    adj = adj_buf;
    intf = intf_buf;

    if (action == "unknown")
    {
        SWSS_LOG_ERROR("Invalid Srv6 MySid: action=%s", action.c_str());
        return false;
    }

    SWSS_LOG_INFO("Rx block_len:%s node_len:%s func_len:%s arg_len:%s "
                  "action:%s vrf:%s adj:%s intf:%s",
                  block_len.c_str(), node_len.c_str(), func_len.c_str(),
                  arg_len.c_str(), action.c_str(), vrf.c_str(), adj.c_str(), intf.c_str());

    return true;
}

void RouteSync::getEvpnNextHopSep(string& nexthops, string& vni_list,
                   string& mac_list, string& intf_list)
{
    nexthops  += NHG_DELIMITER;
    vni_list  += NHG_DELIMITER;
    mac_list  += NHG_DELIMITER;
    intf_list += NHG_DELIMITER;

    return;
}

void RouteSync::getEvpnNextHopGwIf(char *gwaddr, int vni_value, 
                               string& nexthops, string& vni_list,  
                               string& mac_list, string& intf_list,
                               string rmac, string vlan_id)
{
    nexthops+= gwaddr;
    vni_list+= to_string(vni_value);
    mac_list+=rmac;
    intf_list+=vlan_id;
}

bool RouteSync::getEvpnNextHop(struct nlmsghdr *h, int received_bytes, 
                               struct rtattr *tb[], string& nexthops, 
                               string& vni_list, string& mac_list, 
                               string& intf_list)
{
    void *gate = NULL;
    struct rtvia *via = NULL;
    char nexthopaddr[MAX_ADDR_SIZE] = {0};
    char gateaddr[MAX_ADDR_SIZE] = {0};
    uint32_t encap_value = 0;
    uint32_t ecmp_count = 0;
    uint16_t encap = 0;
    int gw_af = AF_UNSPEC;
    struct in6_addr ipv6_address;
    string rmac;
    string vlan;
    int index;
    char if_name[IFNAMSIZ] = "0";

    if (tb[RTA_GATEWAY])
        gate = RTA_DATA(tb[RTA_GATEWAY]);

    if (h->nlmsg_type == RTM_NEWROUTE) 
    {
        if (!tb[RTA_MULTIPATH]) 
        {
            gw_af = AF_INET; // default value
            if (gate)
            {
                if (RTA_PAYLOAD(tb[RTA_GATEWAY]) <= IPV4_MAX_BYTE)
                {
                    memcpy(gateaddr, gate, IPV4_MAX_BYTE);
                    gw_af = AF_INET;
                }
                else
                {
                    memcpy(ipv6_address.s6_addr, gate, IPV6_MAX_BYTE);
                    gw_af = AF_INET6;                    
                }
            }
            else
            {
                if (tb[RTA_VIA])
                {
                    via = (struct rtvia *)RTA_DATA(tb[RTA_VIA]);
                    switch (via->rtvia_family)
                    {
                    case AF_INET:
                        memcpy(gateaddr, via->rtvia_addr, IPV4_MAX_BYTE);
                        gw_af = AF_INET;
                        break;
                    case AF_INET6:
                        memcpy(ipv6_address.s6_addr, via->rtvia_addr, IPV6_MAX_BYTE);
                        gw_af = AF_INET6;
                        break;
                    default:
                        SWSS_LOG_NOTICE("Rx MsgType:%d Unsupported address family found", h->nlmsg_type);
                        break;
                    }
                }
                else
                {
                    SWSS_LOG_NOTICE("Rx MsgType:%d Unable to find the GW or VIA", h->nlmsg_type);
                }
            }

            if(gw_af == AF_INET6)
            {
                if (IN6_IS_ADDR_V4MAPPED(&ipv6_address))
                {
                    memcpy(gateaddr, (ipv6_address.s6_addr+12), IPV4_MAX_BYTE);
                    gw_af = AF_INET;
                }
                else
                {
                    memcpy(gateaddr, (ipv6_address.s6_addr), IPV6_MAX_BYTE);
                }
            }

            inet_ntop(gw_af, gateaddr, nexthopaddr, MAX_ADDR_SIZE);

            if (tb[RTA_OIF])
            {
                index = *(int *)RTA_DATA(tb[RTA_OIF]);

                /* If we cannot get the interface name */
                if (!getIfName(index, if_name, IFNAMSIZ))
                {
                    strcpy(if_name, ifname_unknown);
                }

                vlan = if_name;
            }

            if (tb[RTA_ENCAP_TYPE])
            {
                encap = *(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]);
            }

            if (tb[RTA_ENCAP] && tb[RTA_ENCAP_TYPE]
                && (*(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]) == LWTUNNEL_ENCAP_IP
                    || *(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]) == LWTUNNEL_ENCAP_IP6
                    || *(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]) == NH_ENCAP_VXLAN))
            {
                parseEncap(tb[RTA_ENCAP], encap_value, rmac);
            }
            SWSS_LOG_DEBUG("Rx MsgType:%d Nexthop:%s encap:%d encap_value:%d rmac:%s vlan:%s", h->nlmsg_type,
                            nexthopaddr, encap, encap_value, rmac.c_str(), vlan.c_str());

            if (encap_value == 0 || !(vlan.compare(ifname_unknown)) || rmac.empty() || MacAddress(rmac) == MacAddress("00:00:00:00:00:00"))
            {
                return false;
            }

            getEvpnNextHopGwIf(nexthopaddr, encap_value, nexthops, vni_list, mac_list, intf_list, rmac, vlan);
        }
        else
        {
            /* This is a multipath route */
            /* Need to add the code for multipath */
            int len;
            struct rtattr *subtb[RTA_MAX + 1];
            struct rtnexthop *rtnh = (struct rtnexthop *)RTA_DATA(tb[RTA_MULTIPATH]);
            len = (int)RTA_PAYLOAD(tb[RTA_MULTIPATH]);

            for (;;) 
            {
                uint16_t encap = 0;
                /* A next hop without its own VNI or router MAC must not take the previous one's */
                encap_value = 0;
                rmac.clear();
                if (len < (int)sizeof(*rtnh) || rtnh->rtnh_len > len)
                {
                    break;
                }

                gate = 0;
                if (rtnh->rtnh_len > sizeof(*rtnh)) 
                {
                    memset(subtb, 0, sizeof(subtb));

                    netlink_parse_rtattr(subtb, RTA_MAX, RTNH_DATA(rtnh),
                                          (int)(rtnh->rtnh_len - sizeof(*rtnh)));

                    if (subtb[RTA_GATEWAY])
                    {
                        gate = RTA_DATA(subtb[RTA_GATEWAY]);
                    }

                    if (gate)
                    {
                        if (RTA_PAYLOAD(subtb[RTA_GATEWAY]) <= IPV4_MAX_BYTE)
                        {
                            memcpy(gateaddr, gate, IPV4_MAX_BYTE);
                            gw_af = AF_INET;
                        }
                        else
                        {
                            memcpy(ipv6_address.s6_addr, gate, IPV6_MAX_BYTE);
                            gw_af = AF_INET6;                    
                        }
                    }
                    else
                    {
                        if (subtb[RTA_VIA])
                        {
                            via = (struct rtvia *)RTA_DATA(subtb[RTA_VIA]);
                            switch (via->rtvia_family)
                            {
                            case AF_INET:
                                memcpy(gateaddr, via->rtvia_addr, IPV4_MAX_BYTE);
                                gw_af = AF_INET;
                                break;
                            case AF_INET6:
                                memcpy(ipv6_address.s6_addr, via->rtvia_addr, IPV6_MAX_BYTE);
                                gw_af = AF_INET6;
                                break;
                            default:
                                SWSS_LOG_NOTICE("Rx MsgType:%d Unsupported address family found in subtb", h->nlmsg_type);
                                break;
                            }
                        }
                        else
                        {
                            SWSS_LOG_NOTICE("Rx MsgType:%d Unable to find the GW or VIA for subtb", h->nlmsg_type);
                        }
                    }
                    
                    if(gw_af == AF_INET6)
                    {
                        if (IN6_IS_ADDR_V4MAPPED(&ipv6_address))
                        {
                            memcpy(gateaddr, (ipv6_address.s6_addr+12), IPV4_MAX_BYTE);
                            gw_af = AF_INET;
                        }
                        else
                        {
                            memcpy(gateaddr, (ipv6_address.s6_addr), IPV6_MAX_BYTE);
                        }
                    }
                    
                    inet_ntop(gw_af, gateaddr, nexthopaddr, MAX_ADDR_SIZE);


                    if (rtnh->rtnh_ifindex)
                    {
                        index = rtnh->rtnh_ifindex;

                        /* If we cannot get the interface name */
                        if (!getIfName(index, if_name, IFNAMSIZ))
                        {
                            strcpy(if_name, ifname_unknown);
                        }

                        vlan = if_name;
                    }

                    if (subtb[RTA_ENCAP_TYPE])
                    {
                        encap = *(uint16_t *)RTA_DATA(subtb[RTA_ENCAP_TYPE]);
                    }

                    if (subtb[RTA_ENCAP] && subtb[RTA_ENCAP_TYPE]
                        && (*(uint16_t *)RTA_DATA(subtb[RTA_ENCAP_TYPE]) == LWTUNNEL_ENCAP_IP
                            || *(uint16_t *)RTA_DATA(subtb[RTA_ENCAP_TYPE]) == LWTUNNEL_ENCAP_IP6
                            || *(uint16_t *)RTA_DATA(subtb[RTA_ENCAP_TYPE]) == NH_ENCAP_VXLAN))
                    {
                        parseEncap(subtb[RTA_ENCAP], encap_value, rmac);
                    }
                    SWSS_LOG_DEBUG("Multipath Nexthop:%s encap:%d encap_value:%d rmac:%s vlan:%s",
                                    nexthopaddr, encap, encap_value, rmac.c_str(), vlan.c_str());

                    if (encap_value == 0 || !(vlan.compare(ifname_unknown)) || rmac.empty() || MacAddress(rmac) == MacAddress("00:00:00:00:00:00"))
                    {
                        return false;
                    }

                    if (gate || subtb[RTA_VIA])
                    {
                        if (ecmp_count)
                        {
                            getEvpnNextHopSep(nexthops, vni_list, mac_list, intf_list);
                        }

                        getEvpnNextHopGwIf(nexthopaddr, encap_value, nexthops, vni_list, mac_list, intf_list, rmac, vlan);
                        ecmp_count++;
                    }
                }

                if (rtnh->rtnh_len == 0)
                {
                    break;
                }

                len -= NLMSG_ALIGN(rtnh->rtnh_len);
                rtnh = RTNH_NEXT(rtnh);
            }			
        }
    }
    return true;
}

void RouteSync::onEvpnRouteMsg(struct nlmsghdr *h, int len)
{
    struct rtmsg *rtm;
    struct rtattr *tb[RTA_MAX + 1] = {0};
    void *dest = NULL;
    char anyaddr[16] = {0};
    char dstaddr[16] = {0};
    int  dst_len = 0;
    char buf[MAX_ADDR_SIZE];
    char destipprefix[IFNAMSIZ + MAX_ADDR_SIZE + 2] = {0};
    int nlmsg_type = h->nlmsg_type;
    unsigned int vrf_index;

    rtm = (struct rtmsg *)NLMSG_DATA(h);

    /* Parse attributes and extract fields of interest. */
    netlink_parse_rtattr(tb, RTA_MAX, RTM_RTA(rtm), len);

    if (tb[RTA_DST])
    {
        dest = RTA_DATA(tb[RTA_DST]);
    }
    else
    {
        dest = anyaddr;
    }

    if (rtm->rtm_family == AF_INET)
    {
        if (rtm->rtm_dst_len > IPV4_MAX_BITLEN)
        {
            return;
        }
        memcpy(dstaddr, dest, IPV4_MAX_BYTE);
        dst_len = rtm->rtm_dst_len;
    }
    else if (rtm->rtm_family == AF_INET6)
    {
        if (rtm->rtm_dst_len > IPV6_MAX_BITLEN) 
        {
            return;
        }
        memcpy(dstaddr, dest, IPV6_MAX_BYTE);
        dst_len = rtm->rtm_dst_len;
    }

    SWSS_LOG_DEBUG("Rx MsgType:%d Family:%d Prefix:%s/%d", h->nlmsg_type, rtm->rtm_family,
                    inet_ntop(rtm->rtm_family, dstaddr, buf, MAX_ADDR_SIZE), dst_len);

    /* Table corresponding to route. */
    if (tb[RTA_TABLE])
    {
        vrf_index = *(int *)RTA_DATA(tb[RTA_TABLE]);
    }
    else
    {
        vrf_index = rtm->rtm_table;
    }

    if (vrf_index)
    {
        if (!getIfName(vrf_index, destipprefix, IFNAMSIZ))
        {
            SWSS_LOG_ERROR("Fail to get the VRF name (ifindex %u)", vrf_index);
            return;
        }
        /*
         * Now vrf device name is required to start with VRF_PREFIX,
         * it is difficult to split vrf_name:ipv6_addr.
         */
        if (memcmp(destipprefix, VRF_PREFIX, strlen(VRF_PREFIX)))
        {
            SWSS_LOG_ERROR("Invalid VRF name %s (ifindex %u)", destipprefix, vrf_index);
            return;
        }
        destipprefix[strlen(destipprefix)] = ':';
    }

    if((rtm->rtm_family == AF_INET && dst_len == IPV4_MAX_BITLEN)
        || (rtm->rtm_family == AF_INET6 && dst_len == IPV6_MAX_BITLEN))
    {
        snprintf(destipprefix + strlen(destipprefix), sizeof(destipprefix) - strlen(destipprefix), "%s",
                inet_ntop(rtm->rtm_family, dstaddr, buf, MAX_ADDR_SIZE));
    }
    else
    {
        snprintf(destipprefix + strlen(destipprefix), sizeof(destipprefix) - strlen(destipprefix), "%s/%u",
                inet_ntop(rtm->rtm_family, dstaddr, buf, MAX_ADDR_SIZE), dst_len);
    }

    auto proto_str = getProtocolString(rtm->rtm_protocol);
    SWSS_LOG_INFO("Receive route message dest ip prefix: %s Op:%s", 
                    destipprefix,
                    nlmsg_type == RTM_NEWROUTE ? "add":"del");

    /*
     * Upon arrival of a delete msg we could either push the change right away,
     * or we could opt to defer it if we are going through a warm-reboot cycle.
     */
    if (nlmsg_type == RTM_DELROUTE)
    {
        SWSS_LOG_INFO("RouteTable del msg: %s", destipprefix);
        delWithWarmRestart(
            RouteTableFieldValueTupleWrapper{std::move(destipprefix), std::string(), isNbZmqEnabled()},
            *m_routeTable);
        return;
    }
    else if (nlmsg_type != RTM_NEWROUTE)
    {
        return;
    }

    sendOffloadReply(h);

    switch (rtm->rtm_type)
    {
        case RTN_BLACKHOLE:
        case RTN_UNREACHABLE:
        case RTN_PROHIBIT:
        {
            SWSS_LOG_ERROR("RTN_BLACKHOLE route not expected (%s)", destipprefix);
            return;
        }
        case RTN_UNICAST:
            break;

        case RTN_MULTICAST:
        case RTN_BROADCAST:
        case RTN_LOCAL:
            SWSS_LOG_NOTICE("BUM routes aren't supported yet (%s)", destipprefix);
            return;

        default:
            return;
    }

    /* Get nexthop lists */
    string nexthops;
    string vni_list;
    string mac_list;
    string intf_list;
    bool ret;

    ret = getEvpnNextHop(h, len, tb, nexthops, vni_list, mac_list, intf_list);
    if (ret == false)
    {
        SWSS_LOG_NOTICE("EVPN Route issue with RouteTable msg: %s vtep:%s vni:%s mac:%s intf:%s",
                       destipprefix, nexthops.c_str(), vni_list.c_str(), mac_list.c_str(), intf_list.c_str());
        return;
    }

    if (nexthops.empty() || mac_list.empty())
    {
        SWSS_LOG_NOTICE("EVPN IP Prefix: %s nexthop or rmac is empty", destipprefix);
        return;
    }

    SWSS_LOG_INFO("RouteTable set EVPN msg: %s vtep:%s vni:%s mac:%s intf:%s protocol:%s",
                  destipprefix, nexthops.c_str(), vni_list.c_str(), mac_list.c_str(), intf_list.c_str(),
                  proto_str.c_str());
    RouteTableFieldValueTupleWrapper fvw{std::move(destipprefix), std::move(proto_str), isNbZmqEnabled()};
    fvw.nexthop = std::move(nexthops);
    fvw.ifname = std::move(intf_list);
    fvw.vni_label = std::move(vni_list);
    fvw.router_mac = std::move(mac_list);

    setRouteWithWarmRestart(fvw, *m_routeTable);
    return;
}

bool RouteSync::getSrv6SteerRouteNextHop(struct nlmsghdr *h, int received_bytes,
                               struct rtattr *tb[], string &vpn_sid,
                               string &src_addr)
{
    uint16_t encap = 0;

    if (!tb[RTA_MULTIPATH])
    {
        if (tb[RTA_ENCAP_TYPE])
        {
            encap = *(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]);
        }

        if (tb[RTA_ENCAP] && tb[RTA_ENCAP_TYPE] &&
            *(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]) ==
                NH_ENCAP_SRV6_ROUTE)
        {
            parseEncapSrv6SteerRoute(tb[RTA_ENCAP], vpn_sid, src_addr);
        }
        SWSS_LOG_DEBUG("Rx MsgType:%d encap:%d vpn_sid:%s src_addr:%s",
                        h->nlmsg_type, encap, vpn_sid.c_str(),
                        src_addr.c_str());

        if (vpn_sid.empty())
        {
            SWSS_LOG_ERROR("Received an invalid SRv6 route: vpn_sid is empty");
            return false;
        }
    }
    else
    {
        /* This is a multipath route */
        SWSS_LOG_NOTICE("Multipath SRv6 routes aren't supported");
        return false;
    }

    return true;
}
bool RouteSync::getSrv6VpnRouteNextHop(struct nlmsghdr *h, int received_bytes,
                               struct rtattr *tb[], uint32_t &pic_id,
                               uint32_t &nhg_id)
{
    uint16_t encap = 0;

    if (!tb[RTA_MULTIPATH])
    {
        if (tb[RTA_ENCAP_TYPE])
        {
            encap = *(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]);
        }

        if (tb[RTA_ENCAP] && tb[RTA_ENCAP_TYPE] &&
            *(uint16_t *)RTA_DATA(tb[RTA_ENCAP_TYPE]) ==
                NH_ENCAP_SRV6_ROUTE)
        {
            return parseEncapSrv6VpnRoute(tb[RTA_ENCAP], pic_id, nhg_id);
        }

        SWSS_LOG_DEBUG("Rx MsgType:%d encap:%d pic_id:%d nhg_id:%d",
                        h->nlmsg_type, encap, pic_id,
                        nhg_id);
    }
    else
    {
        /* This is a multipath route */
        SWSS_LOG_NOTICE("Multipath SRv6 routes aren't supported");
        return false;
    }

    return false;
}

vector<FieldValueTuple>
RouteTableFieldValueTupleWrapper::fieldValueTupleVector() {
    vector<FieldValueTuple> fvVector;
    if (nbZmqEnabled || includeEmptyFields || protocol != string()) {
        fvVector.push_back(FieldValueTuple("protocol", protocol.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || blackhole != string("false")) {
        fvVector.push_back(FieldValueTuple("blackhole", blackhole.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || nexthop != string()) {
        fvVector.push_back(FieldValueTuple("nexthop", nexthop.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || ifname != string()) {
        fvVector.push_back(FieldValueTuple("ifname", ifname.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || nexthop_group != string()) {
        fvVector.push_back(FieldValueTuple("nexthop_group", nexthop_group.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || mpls_nh != string()) {
        fvVector.push_back(FieldValueTuple("mpls_nh", mpls_nh.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || weight != string()) {
        fvVector.push_back(FieldValueTuple("weight", weight.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || vni_label != string()) {
        fvVector.push_back(FieldValueTuple("vni_label", vni_label.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || router_mac != string()) {
        fvVector.push_back(FieldValueTuple("router_mac", router_mac.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || segment != string()) {
        fvVector.push_back(FieldValueTuple("segment", segment.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || seg_src != string()) {
        fvVector.push_back(FieldValueTuple("seg_src", seg_src.c_str()));
    }
    // Return value optimization will avoid copy of the following vector
    return fvVector;
}



vector<FieldValueTuple>
LabelRouteTableFieldValueTupleWrapper::fieldValueTupleVector() {
    vector<FieldValueTuple> fvVector;
    if (nbZmqEnabled || includeEmptyFields || protocol != string()) {
        fvVector.push_back(FieldValueTuple("protocol", protocol.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || blackhole != string("false")) {
        fvVector.push_back(FieldValueTuple("blackhole", blackhole.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || nexthop != string()) {
        fvVector.push_back(FieldValueTuple("nexthop", nexthop.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || ifname != string()) {
        fvVector.push_back(FieldValueTuple("ifname", ifname.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || mpls_nh != string()) {
        fvVector.push_back(FieldValueTuple("mpls_nh", mpls_nh.c_str()));
    }
    if (nbZmqEnabled || includeEmptyFields || mpls_pop != string()) {
        fvVector.push_back(FieldValueTuple("mpls_pop", mpls_pop.c_str()));
    }
    return fvVector;
}


vector<FieldValueTuple>
VnetRouteTableFieldValueTupleWrapper::fieldValueTupleVector() {
    vector<FieldValueTuple> fvVector;
    // If Northbound ZMQ is enabled, simply send all the fields even if the value is
    // empty. The duplication of code between ZMQ and non-ZMQ is deliberate. This way
    // for the ZMQ case we can avoid an if check for every field attribute.
    if(nbZmqEnabled) {
        fvVector.push_back(FieldValueTuple("nexthop", nexthop.c_str()));
        fvVector.push_back(FieldValueTuple("ifname", ifname.c_str()));
    } else {
        if (nexthop != string()) {
            fvVector.push_back(FieldValueTuple("nexthop", nexthop.c_str()));
        }
        if (ifname != string()) {
            fvVector.push_back(FieldValueTuple("ifname", ifname.c_str()));
        }
    }
    return fvVector;
}



vector<FieldValueTuple>
VnetTunnelTableFieldValueTupleWrapper::fieldValueTupleVector() {
    vector<FieldValueTuple> fvVector;
    // If Northbound ZMQ is enabled, simply send all the fields even if the value is
    // empty. The duplication of code between ZMQ and non-ZMQ is deliberate. This way
    // for the ZMQ case we can avoid an if check for every field attribute.
    if(nbZmqEnabled) {
        fvVector.push_back(FieldValueTuple("endpoint", endpoint.c_str()));
    } else {
        if (endpoint != string()) {
            fvVector.push_back(FieldValueTuple("endpoint", endpoint.c_str()));
        }
    }
    return fvVector;
}



vector<FieldValueTuple>
NextHopGroupTableFieldValueTupleWrapper::fieldValueTupleVector() {
    vector<FieldValueTuple> fvVector;
    // If Northbound ZMQ is enabled, simply send all the fields even if the value is
    // empty. The duplication of code between ZMQ and non-ZMQ is deliberate. This way
    // for the ZMQ case we can avoid an if check for every field attribute.
    if(nbZmqEnabled) {
        fvVector.push_back(FieldValueTuple("nexthop", nexthop.c_str()));
        fvVector.push_back(FieldValueTuple("ifname", ifname.c_str()));
        fvVector.push_back(FieldValueTuple("weight", weight.c_str()));
    } else {
        if (nexthop != string()) {
            fvVector.push_back(FieldValueTuple("nexthop", nexthop.c_str()));
        }
        if (ifname != string()) {
            fvVector.push_back(FieldValueTuple("ifname", ifname.c_str()));
        }
        if (weight != string()) {
            fvVector.push_back(FieldValueTuple("weight", weight.c_str()));
        }
    }
    return fvVector;
}



vector<FieldValueTuple>
Srv6MySidTableFieldValueTupleWrapper::fieldValueTupleVector() {
    vector<FieldValueTuple> fvVector;
    // If Northbound ZMQ is enabled, simply send all the fields even if the value is
    // empty. The duplication of code between ZMQ and non-ZMQ is deliberate. This way
    // for the ZMQ case we can avoid an if check for every field attribute.
    if(nbZmqEnabled) {
        fvVector.push_back(FieldValueTuple("action", action.c_str()));
        fvVector.push_back(FieldValueTuple("vrf", vrf.c_str()));
        fvVector.push_back(FieldValueTuple("adj", adj.c_str()));
    } else {
        if (action != string()) {
            fvVector.push_back(FieldValueTuple("action", action.c_str()));
        }
        if (vrf != string()) {
            fvVector.push_back(FieldValueTuple("vrf", vrf.c_str()));
        }
        if (adj != string()) {
            fvVector.push_back(FieldValueTuple("adj", adj.c_str()));
        }
    }
    return fvVector;
}



vector<FieldValueTuple>
Srv6SidListTableFieldValueTupleWrapper::fieldValueTupleVector() {
    vector<FieldValueTuple> fvVector;
    // If Northbound ZMQ is enabled, simply send all the fields even if the value is
    // empty. The duplication of code between ZMQ and non-ZMQ is deliberate. This way
    // for the ZMQ case we can avoid an if check for every field attribute.
    if(nbZmqEnabled) {
        fvVector.push_back(FieldValueTuple("path", path.c_str()));
    } else {
        if (path != string()) {
            fvVector.push_back(FieldValueTuple("path", path.c_str()));
        }
    }
    return fvVector;
}



void RouteSync::onSrv6SteerRouteMsg(struct nlmsghdr *h, int len)
{
    struct rtmsg *rtm;
    struct rtattr *tb[RTA_MAX + 1];
    void *dest = NULL;
    char dstaddr[IPV6_MAX_BYTE] = {0};
    int dst_len = 0;
    char destipprefix[MAX_ADDR_SIZE + 1] = {0};
    char routeTableKey[IFNAMSIZ + MAX_ADDR_SIZE + 2] = {0};
    int nlmsg_type = h->nlmsg_type;
    unsigned int vrf_index;

    rtm = (struct rtmsg *)NLMSG_DATA(h);

    /* Parse attributes and extract fields of interest. */
    memset(tb, 0, sizeof(tb));
    netlink_parse_rtattr(tb, RTA_MAX, RTM_RTA(rtm), len);

    if (!tb[RTA_DST])
    {
        SWSS_LOG_ERROR(
            "Received an invalid SRv6 route: missing RTA_DST attribute");
        return;
    }

    dest = RTA_DATA(tb[RTA_DST]);

    if (rtm->rtm_family == AF_INET)
    {
        if (rtm->rtm_dst_len > IPV4_MAX_BITLEN)
        {
            SWSS_LOG_ERROR(
                "Received an invalid SRv6 route: prefix len %d is out of range",
                rtm->rtm_dst_len);
            return;
        }
        memcpy(dstaddr, dest, IPV4_MAX_BYTE);
        dst_len = rtm->rtm_dst_len;
    }
    else if (rtm->rtm_family == AF_INET6)
    {
        if (rtm->rtm_dst_len > IPV6_MAX_BITLEN)
        {
            SWSS_LOG_ERROR(
                "Received an invalid SRv6 route: prefix len %d is out of range",
                rtm->rtm_dst_len);
            return;
        }
        memcpy(dstaddr, dest, IPV6_MAX_BYTE);
        dst_len = rtm->rtm_dst_len;
    }
    else
    {
        SWSS_LOG_ERROR(
            "Received an invalid SRv6 route: invalid address family %d",
            rtm->rtm_family);
        return;
    }

    inet_ntop(rtm->rtm_family, dstaddr, destipprefix, MAX_ADDR_SIZE);

    SWSS_LOG_DEBUG("Rx MsgType:%d Family:%d Prefix:%s/%d", nlmsg_type,
                   rtm->rtm_family, destipprefix, dst_len);

    /* Table corresponding to route. */
    if (tb[RTA_TABLE])
    {
        vrf_index = *(int *)RTA_DATA(tb[RTA_TABLE]);
    }
    else
    {
        vrf_index = rtm->rtm_table;
    }

    if (vrf_index)
    {
        if (!getIfName(vrf_index, routeTableKey, IFNAMSIZ))
        {
            SWSS_LOG_ERROR("Fail to get the VRF name (ifindex %u)", vrf_index);
            return;
        }
        /*
         * Now vrf device name is required to start with VRF_PREFIX
         */
        if (memcmp(routeTableKey, VRF_PREFIX, strlen(VRF_PREFIX)))
        {
            SWSS_LOG_ERROR("Invalid VRF name %s (ifindex %u)", routeTableKey,
                           vrf_index);
            return;
        }
        routeTableKey[strlen(routeTableKey)] = ':';
    }

    if ((rtm->rtm_family == AF_INET && dst_len == IPV4_MAX_BITLEN) ||
        (rtm->rtm_family == AF_INET6 && dst_len == IPV6_MAX_BITLEN))
    {
        snprintf(routeTableKey + strlen(routeTableKey),
                 sizeof(routeTableKey) - strlen(routeTableKey), "%s",
                 destipprefix);
    }
    else
    {
        snprintf(routeTableKey + strlen(routeTableKey),
                 sizeof(routeTableKey) - strlen(routeTableKey), "%s/%u",
                 destipprefix, dst_len);
    }

    SWSS_LOG_INFO("Received route message dest ip prefix: %s Op:%s",
                  destipprefix, nlmsg_type == RTM_NEWROUTE ? "add" : "del");

    if (nlmsg_type != RTM_NEWROUTE && nlmsg_type != RTM_DELROUTE)
    {
        SWSS_LOG_ERROR("Unknown message-type: %d for %s", nlmsg_type,
                       destipprefix);
        return;
    }

    switch (rtm->rtm_type)
    {
        case RTN_BLACKHOLE:
        case RTN_UNREACHABLE:
        case RTN_PROHIBIT:
            SWSS_LOG_ERROR(
                "RTN_BLACKHOLE route not expected (%s)", destipprefix);
            return;
        case RTN_UNICAST:
            break;

        case RTN_MULTICAST:
        case RTN_BROADCAST:
        case RTN_LOCAL:
            SWSS_LOG_NOTICE(
                "BUM routes aren't supported yet (%s)", destipprefix);
            return;

        default:
            return;
    }

    /* Get nexthop lists */
    string vpn_sid_str;
    string src_addr_str;
    bool ret;

    ret = getSrv6SteerRouteNextHop(h, len, tb, vpn_sid_str, src_addr_str);
    if (ret == false)
    {
        SWSS_LOG_NOTICE(
            "SRv6 Route issue with RouteTable msg: %s vpn_sid:%s src_addr:%s",
            destipprefix, vpn_sid_str.c_str(), src_addr_str.c_str());
        return;
    }

    if (vpn_sid_str.empty())
    {
        SWSS_LOG_NOTICE("SRv6 IP Prefix: %s vpn_sid is empty", destipprefix);
        return;
    }

    if (nlmsg_type == RTM_DELROUTE)
    {
        string routeTableKeyStr = string(routeTableKey);
        string srv6SidListTableKey = vpn_sid_str;

        SWSS_LOG_INFO("SRV6 RouteTable del msg: %s", routeTableKeyStr.c_str());
        delWithWarmRestart(
            RouteTableFieldValueTupleWrapper{std::move(routeTableKeyStr), std::string(), isNbZmqEnabled()},
            *m_routeTable);

        auto it = m_srv6_sidlist_refcnt.find(srv6SidListTableKey);
        if (it != m_srv6_sidlist_refcnt.end())
        {
            assert (it->second > 0);

            /* Decrement the refcount for this SID list */
            (it->second)--;
            SWSS_LOG_INFO("Refcount for SID list '%s' decreased to %u",
                          srv6SidListTableKey.c_str(), it->second);

            /* If the refcount drops to zero, remove the SID list from ApplDB */
            if (it->second == 0)
            {
                m_srv6SidListTable.del(srv6SidListTableKey);
                SWSS_LOG_INFO("Refcount for SID list '%s' is zero. SID list removed from ApplDB",
                              srv6SidListTableKey.c_str());

                m_srv6_sidlist_refcnt.erase(srv6SidListTableKey);
            }
        }
        else
        {
            SWSS_LOG_WARN("SID list '%s' not found in the map.", srv6SidListTableKey.c_str());
        }

        return;
    }
    else if (nlmsg_type == RTM_NEWROUTE)
    {
        string routeTableKeyStr = string(routeTableKey);
        /* Write SID list to SRV6_SID_LIST_TABLE */

        string srv6SidListTableKey = vpn_sid_str;

        auto it = m_srv6_sidlist_refcnt.find(srv6SidListTableKey);
        if (it != m_srv6_sidlist_refcnt.end())
        {
            /* SID list already exists: just bump the refcount */
            (it->second)++;
            SWSS_LOG_INFO("Refcount for SID list'%s' increased to %u",
                          srv6SidListTableKey.c_str(), it->second);
        }
        else
        {
            /* First time we see this SID list: program it into ApplDB and initialize the refcount to 1 */
            Srv6SidListTableFieldValueTupleWrapper fvw{srv6SidListTableKey, isNbZmqEnabled()};
            fvw.path = vpn_sid_str;

            setTable(fvw, m_srv6SidListTable);
            SWSS_LOG_DEBUG("Srv6SidListTable set msg: %s path: %s",
                           srv6SidListTableKey.c_str(), vpn_sid_str.c_str());

            m_srv6_sidlist_refcnt[srv6SidListTableKey] = 1;
            SWSS_LOG_INFO("SID list '%s' created and refcount initialized to 1",
                          srv6SidListTableKey.c_str());
        }

        /* Write route to ROUTE_TABLE */

        SWSS_LOG_INFO("SRV6 RouteTable set msg: %s vpn_sid:%s src_addr:%s",
                      routeTableKeyStr.c_str(), vpn_sid_str.c_str(),
                      src_addr_str.empty() ? "NONE" : src_addr_str.c_str());
        RouteTableFieldValueTupleWrapper rfvw{std::move(routeTableKeyStr), "", isNbZmqEnabled()};
        rfvw.segment = std::move(srv6SidListTableKey);

        if (!src_addr_str.empty())
        {
            rfvw.seg_src = std::move(src_addr_str);
        }
        setRouteWithWarmRestart(rfvw, *m_routeTable);
    }

    return;
}

void RouteSync::onSrv6MySidMsg(struct nlmsghdr *h, int len)
{
    struct rtmsg *rtm;
    struct rtattr *tb[RTA_MAX + 1];
    void *sid_value_tmp = NULL;
    char sid_value[IPV6_MAX_BYTE] = {0};
    char sid_value_str[MAX_ADDR_SIZE];
    int nlmsg_type = h->nlmsg_type;

    rtm = (struct rtmsg *)NLMSG_DATA(h);

    /* Parse attributes and extract fields of interest. */
    memset(tb, 0, sizeof(tb));
    netlink_parse_rtattr(tb, RTA_MAX, RTM_RTA(rtm), len);

    if (!tb[SRV6_LOCALSID_SID_VALUE])
    {
        SWSS_LOG_ERROR(
            "Received an invalid MySid route: missing SRV6_MY_SID_SID_VALUE attribute");
        return;
    }

    sid_value_tmp = RTA_DATA(tb[SRV6_LOCALSID_SID_VALUE]);

    /*
     * Only AF_INET6 is allowed for MySid routes
     */
    if (rtm->rtm_family == AF_INET)
    {
        SWSS_LOG_ERROR(
            "AF_INET address family is not allowed for MySid");
        return;
    }
    else if (rtm->rtm_family == AF_INET6)
    {
        if (rtm->rtm_dst_len > IPV6_MAX_BITLEN)
        {
            SWSS_LOG_ERROR("Received an invalid MySid: prefix len %d "
                           "is out of range",
                           rtm->rtm_dst_len);
            return;
        }
        memcpy(sid_value, sid_value_tmp, IPV6_MAX_BYTE);
    }
    else
    {
        SWSS_LOG_ERROR(
            "Received an invalid MySid route: invalid address family %d",
            rtm->rtm_family);
        return;
    }

    inet_ntop(AF_INET6, sid_value, sid_value_str, MAX_ADDR_SIZE);

    SWSS_LOG_INFO("Rx MsgType:%d SidValue:%s", nlmsg_type,
                   sid_value_str);

    if (nlmsg_type != RTM_NEWSRV6LOCALSID && nlmsg_type != RTM_DELSRV6LOCALSID)
    {
        SWSS_LOG_ERROR("Unknown message-type: %d for %s", nlmsg_type,
                       sid_value_str);
        return;
    }

    /* Get nexthop lists */
    string block_len_str;
    string node_len_str;
    string func_len_str;
    string arg_len_str;
    string action_str;
    string vrf_str;
    string adj_str;
    string intf_str;
    string my_sid_table_key;

    if (!parseSrv6MySid(tb, block_len_str, node_len_str,
                      func_len_str, arg_len_str, action_str, vrf_str,
                      adj_str, intf_str))
    {
        SWSS_LOG_ERROR("Invalid Srv6 MySid");
        return;
    }

    if (block_len_str.empty())
    {
        block_len_str = DEFAULT_SRV6_MY_SID_BLOCK_LEN;
    }

    if (node_len_str.empty())
    {
        node_len_str = DEFAULT_SRV6_MY_SID_NODE_LEN;
    }

    if (func_len_str.empty())
    {
        func_len_str = DEFAULT_SRV6_MY_SID_FUNC_LEN;
    }

    if (arg_len_str.empty())
    {
        arg_len_str = DEFAULT_SRV6_MY_SID_ARG_LEN;
    }

    my_sid_table_key += block_len_str + MY_SID_KEY_DELIMITER;
    my_sid_table_key += node_len_str + MY_SID_KEY_DELIMITER;
    my_sid_table_key += func_len_str + MY_SID_KEY_DELIMITER;
    my_sid_table_key += arg_len_str + MY_SID_KEY_DELIMITER;
    my_sid_table_key += sid_value_str;

    if (nlmsg_type == RTM_DELSRV6LOCALSID)
    {
        delTableWithWarmRestart(
            Srv6MySidTableFieldValueTupleWrapper{my_sid_table_key, isNbZmqEnabled()},
            m_srv6MySidTable,
            APP_SRV6_MY_SID_TABLE_NAME);
        return;
    }

    if (action_str.empty() || !(action_str.compare("unspec")) ||
        !(action_str.compare("unknown")))
    {
        SWSS_LOG_NOTICE("Mysid IP Prefix: %s act is empty or invalid",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("end.dt6")) && vrf_str.empty())
    {
        SWSS_LOG_NOTICE("Mysid End.DT6 IP Prefix: %s vrf is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("end.dt4")) && vrf_str.empty())
    {
        SWSS_LOG_NOTICE("Mysid End.DT4 IP Prefix: %s vrf is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("end.dt46")) && vrf_str.empty())
    {
        SWSS_LOG_NOTICE("Mysid End.DT46 IP Prefix: %s vrf is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("udt6")) && vrf_str.empty())
    {
        SWSS_LOG_NOTICE("Mysid uDT6 IP Prefix: %s vrf is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("udt4")) && vrf_str.empty())
    {
        SWSS_LOG_NOTICE("Mysid uDT4 IP Prefix: %s vrf is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("udt46")) && vrf_str.empty())
    {
        SWSS_LOG_NOTICE("Mysid uDT46 IP Prefix: %s vrf is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("end.t")) && vrf_str.empty())
    {
        SWSS_LOG_NOTICE("Mysid End.T IP Prefix: %s vrf is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("end.x")) && adj_str.empty())
    {
        SWSS_LOG_NOTICE("MySid End.X IP Prefix: %s adj is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("ua")) && adj_str.empty())
    {
        SWSS_LOG_NOTICE("MySid uA IP Prefix: %s adj is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("end.dx6")) && adj_str.empty())
    {
        SWSS_LOG_NOTICE("MySid End.DX6 IP Prefix: %s adj is empty",
                        sid_value_str);
        return;
    }

    if (!(action_str.compare("end.dx4")) && adj_str.empty())
    {
        SWSS_LOG_NOTICE("MySid End.DX4 IP Prefix: %s adj is empty",
                        sid_value_str);
        return;
    }

    Srv6MySidTableFieldValueTupleWrapper fvw{my_sid_table_key, isNbZmqEnabled()};
    fvw.action = std::move(action_str);
    if (!vrf_str.empty())
    {
        fvw.vrf = std::move(vrf_str);
    }
    if (!adj_str.empty())
    {
        fvw.adj = std::move(adj_str);
        // Append the interface name to the adjacency if one is provided
        if (!intf_str.empty())
        {
            fvw.adj += "@" + intf_str;
        }
    }

    setTableWithWarmRestart(fvw, m_srv6MySidTable, APP_SRV6_MY_SID_TABLE_NAME);

    return;
}



void RouteSync::onSrv6VpnRouteMsg(struct nlmsghdr *h, int len)
{
    struct rtmsg *rtm;
    struct rtattr *tb[RTA_MAX + 1];
    void *dest = NULL;
    char dstaddr[IPV6_MAX_BYTE] = {0};
    int dst_len = 0;
    char destipprefix[MAX_ADDR_SIZE + 1] = {0};
    char routeTableKey[IFNAMSIZ + MAX_ADDR_SIZE + 2] = {0};
    int nlmsg_type = h->nlmsg_type;
    unsigned int vrf_index;

    rtm = (struct rtmsg *)NLMSG_DATA(h);

    /* Parse attributes and extract fields of interest. */
    memset(tb, 0, sizeof(tb));
    netlink_parse_rtattr(tb, RTA_MAX, RTM_RTA(rtm), len);

    if (!tb[RTA_DST])
    {
        SWSS_LOG_ERROR(
            "Received an invalid SRv6 route: missing RTA_DST attribute");
        return;
    }

    dest = RTA_DATA(tb[RTA_DST]);

    if (rtm->rtm_family == AF_INET)
    {
        if (rtm->rtm_dst_len > IPV4_MAX_BITLEN)
        {
            SWSS_LOG_ERROR(
                "Received an invalid SRv6 route: prefix len %d is out of range",
                rtm->rtm_dst_len);
            return;
        }
        memcpy(dstaddr, dest, IPV4_MAX_BYTE);
        dst_len = rtm->rtm_dst_len;
    }
    else if (rtm->rtm_family == AF_INET6)
    {
        if (rtm->rtm_dst_len > IPV6_MAX_BITLEN)
        {
            SWSS_LOG_ERROR(
                "Received an invalid SRv6 route: prefix len %d is out of range",
                rtm->rtm_dst_len);
            return;
        }
        memcpy(dstaddr, dest, IPV6_MAX_BYTE);
        dst_len = rtm->rtm_dst_len;
    }
    else
    {
        SWSS_LOG_ERROR(
            "Received an invalid SRv6 route: invalid address family %d",
            rtm->rtm_family);
        return;
    }

    inet_ntop(rtm->rtm_family, dstaddr, destipprefix, MAX_ADDR_SIZE);

    SWSS_LOG_DEBUG("Rx MsgType:%d Family:%d Prefix:%s/%d", nlmsg_type,
                   rtm->rtm_family, destipprefix, dst_len);

    /* Table corresponding to route. */
    if (tb[RTA_TABLE])
    {
        vrf_index = *(int *)RTA_DATA(tb[RTA_TABLE]);
    }
    else
    {
        vrf_index = rtm->rtm_table;
    }

    if (vrf_index)
    {
        if (!getIfName(vrf_index, routeTableKey, IFNAMSIZ))
        {
            SWSS_LOG_ERROR("Fail to get the VRF name (ifindex %u)", vrf_index);
            return;
        }
        /*
         * Now vrf device name is required to start with VRF_PREFIX
         */
        if (memcmp(routeTableKey, VRF_PREFIX, strlen(VRF_PREFIX)))
        {
            SWSS_LOG_ERROR("Invalid VRF name %s (ifindex %u)", routeTableKey,
                           vrf_index);
            return;
        }
        routeTableKey[strlen(routeTableKey)] = ':';
    }

    if ((rtm->rtm_family == AF_INET && dst_len == IPV4_MAX_BITLEN) ||
        (rtm->rtm_family == AF_INET6 && dst_len == IPV6_MAX_BITLEN))
    {
        snprintf(routeTableKey + strlen(routeTableKey),
                 sizeof(routeTableKey) - strlen(routeTableKey), "%s",
                 destipprefix);
    }
    else
    {
        snprintf(routeTableKey + strlen(routeTableKey),
                 sizeof(routeTableKey) - strlen(routeTableKey), "%s/%u",
                 destipprefix, dst_len);
    }

    SWSS_LOG_INFO("Received route message dest ip prefix: %s Op:%s",
                  destipprefix, nlmsg_type == RTM_NEWSRV6VPNROUTE ? "add" : "del");

    if (nlmsg_type != RTM_NEWSRV6VPNROUTE && nlmsg_type != RTM_DELSRV6VPNROUTE)
    {
        SWSS_LOG_ERROR("Unknown message-type: %d for %s", nlmsg_type,
                       destipprefix);
        return;
    }

    switch (rtm->rtm_type)
    {
        case RTN_BLACKHOLE:
        case RTN_UNREACHABLE:
        case RTN_PROHIBIT:
            SWSS_LOG_ERROR(
                "RTN_BLACKHOLE route not expected (%s)", destipprefix);
            return;
        case RTN_UNICAST:
            break;

        case RTN_MULTICAST:
        case RTN_BROADCAST:
        case RTN_LOCAL:
            SWSS_LOG_NOTICE(
                "BUM routes aren't supported yet (%s)", destipprefix);
            return;

        default:
            return;
    }

    uint32_t pic_id;
    uint32_t nhg_id;
    bool ret;

    ret = getSrv6VpnRouteNextHop(h, len, tb, pic_id, nhg_id);
    if(!ret){
        return ;
    }

    if (nlmsg_type == RTM_DELSRV6VPNROUTE)
    {
        SWSS_LOG_INFO("RouteTable del msg: %s", routeTableKey);
        delWithWarmRestart(
            RouteTableFieldValueTupleWrapper{std::move(routeTableKey), std::string(), isNbZmqEnabled()},
            *m_routeTable);
        return;
    }
    else if (nlmsg_type == RTM_NEWSRV6VPNROUTE)
    {
        auto nhg_it = m_nh_groups.find(nhg_id);
        auto pic_it = m_nh_groups.find(pic_id);
        if(nhg_it == m_nh_groups.end() || pic_it == m_nh_groups.end())
        {
             SWSS_LOG_ERROR("Can not find pic or nexthop for vpn route :%s", routeTableKey);
            return ;
        }

        NextHopGroup &nhg = nhg_it->second;
        NextHopGroup &pic = pic_it->second;
        if(nhg.group.size() == 0)
        {
            vector<FieldValueTuple> fvVector;
            struct NextHopField nhField;
            getPicContextGroupFields(pic, nhField);
            FieldValueTuple nh("nexthop", nhField.nexthops.c_str());
            FieldValueTuple vpn_sid("vpn_sid", nhField.vpn_sid.c_str());
            FieldValueTuple seg_srcs("seg_src", nhField.seg_srcs.c_str());
            FieldValueTuple pic_context_id("pic_context_id", "");
            FieldValueTuple nexthop_group("nexthop_group", "");
            fvVector.push_back(nh);
            fvVector.push_back(vpn_sid);
            fvVector.push_back(seg_srcs);
            fvVector.push_back(pic_context_id);
            fvVector.push_back(nexthop_group);
            //Using route-table only for single next-hop
            string nexthops, ifnames, weights;
            getNextHopGroupFields(nhg, nexthops, ifnames, weights);
            FieldValueTuple intf("ifname", ifnames.c_str());
            fvVector.push_back(intf);
            if(!weights.empty())
            {
                FieldValueTuple wg("weight", weights.c_str());
                fvVector.push_back(wg);
            }
            if (coalescerActive())
            {
                m_routeCoalescer->upsertSet(RouteSendCoalescer::TableId::Route, routeTableKey, fvVector);
            }
            else
            {
                m_routeTable->set(routeTableKey, fvVector);
            }

            SWSS_LOG_DEBUG("NextHop group id %d is a single nexthop address. Filling the route table %s with nexthop and ifname", nhg_id, destipprefix);
        }
        else{
            vector<FieldValueTuple> fvVectorVpnRoute;
            FieldValueTuple pic_context_id("pic_context_id", getNextHopGroupKeyAsString(pic_id));
            fvVectorVpnRoute.push_back(pic_context_id);

            vector<FieldValueTuple> fvVector;
            struct NextHopField nhField;
            string key = getNextHopGroupKeyAsString(nhg_id);
            getPicContextGroupFields(pic, nhField);
            FieldValueTuple seg_srcs("seg_src", nhField.seg_srcs.c_str());
            fvVector.push_back(seg_srcs);
            m_nexthop_groupTable.set(key.c_str(), fvVector);

            FieldValueTuple nexthop_group("nexthop_group", getNextHopGroupKeyAsString(nhg_id));
            fvVectorVpnRoute.push_back(nexthop_group);

            FieldValueTuple nh("nexthop", "");
            FieldValueTuple vpn_sid("vpn_sid", "");
            FieldValueTuple seg_srcs_route("seg_src", "");
            FieldValueTuple intf("ifname", "");
            fvVectorVpnRoute.push_back(nh);
            fvVectorVpnRoute.push_back(vpn_sid);
            fvVectorVpnRoute.push_back(seg_srcs_route);
            fvVectorVpnRoute.push_back(intf);
            if (coalescerActive())
            {
                m_routeCoalescer->upsertSet(RouteSendCoalescer::TableId::Route, routeTableKey, fvVectorVpnRoute);
            }
            else
            {
                m_routeTable->set(routeTableKey, fvVectorVpnRoute);
            }
        }
    }

    return;
}
uint16_t RouteSync::getEncapType(struct nlmsghdr *h)
{
    int len;
    uint16_t encap_type = 0;
    struct rtmsg *rtm;
    struct rtattr *tb[RTA_MAX + 1];

    rtm = (struct rtmsg *)NLMSG_DATA(h);

    if (h->nlmsg_type != RTM_NEWROUTE && h->nlmsg_type != RTM_DELROUTE)
    {
        return 0;
    }

    len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(struct rtmsg)));
    if (len < 0)
    {
        return 0;
    }

    memset(tb, 0, sizeof(tb));
    netlink_parse_rtattr(tb, RTA_MAX, RTM_RTA(rtm), len);

    if (!tb[RTA_MULTIPATH])
    {
        if (tb[RTA_ENCAP_TYPE])
        {
            encap_type = *(short *)RTA_DATA(tb[RTA_ENCAP_TYPE]);
        }
    }
    else
    {
        /* This is a multipath route */
        int len;
        struct rtnexthop *rtnh =
            (struct rtnexthop *)RTA_DATA(tb[RTA_MULTIPATH]);
        len = (int)RTA_PAYLOAD(tb[RTA_MULTIPATH]);
        struct rtattr *subtb[RTA_MAX + 1];

        for (;;)
        {
            if (len < (int)sizeof(*rtnh) || rtnh->rtnh_len > len)
            {
                break;
            }

            if (rtnh->rtnh_len > sizeof(*rtnh))
            {
                memset(subtb, 0, sizeof(subtb));
                netlink_parse_rtattr(subtb, RTA_MAX, RTNH_DATA(rtnh),
                                     (int)(rtnh->rtnh_len - sizeof(*rtnh)));
                if (subtb[RTA_ENCAP_TYPE])
                {
                    encap_type = *(uint16_t *)RTA_DATA(subtb[RTA_ENCAP_TYPE]);
                    break;
                }
            }

            if (rtnh->rtnh_len == 0)
            {
                break;
            }

            len -= NLMSG_ALIGN(rtnh->rtnh_len);
            rtnh = RTNH_NEXT(rtnh);
        }
    }

    SWSS_LOG_INFO("Rx MsgType:%d Encap:%d", h->nlmsg_type, encap_type);

    return encap_type;
}


void RouteSync::onTcFilterMsg(struct nlmsghdr *h, int len)
{
    struct tcmsg *tcm;
    struct rtattr *tb[__TCA_MAX] = {0};
    bool warmRestartInProgress = m_warmStartHelper.inProgress();

    tcm = (struct tcmsg *)NLMSG_DATA(h);

    netlink_parse_rtattr(tb, TCA_MAX, TCA_RTA(tcm), len);

    if (tb[TCA_KIND]) {
        if (strncmp((char *)RTA_DATA(tb[TCA_KIND]), "shl", sizeof("shl")) == 0) {
            char if_name[IFNAMSIZ] = "0";
            char shl_entry_key[sizeof("Vlan") + sizeof("0000") + IFNAMSIZ];
            string shl_entries;
            int msg_type = h->nlmsg_type;
            struct rtattr *tca_options = tb[TCA_OPTIONS];

            if (!tca_options)
            {
                SWSS_LOG_WARN("tc filter message missing TCA_OPTIONS attribute");
                return;
            }

            if (!getIfName(tcm->tcm_ifindex, if_name, IFNAMSIZ))
            {
                strcpy(if_name, ifname_unknown);
            }

            snprintf(shl_entry_key, sizeof(shl_entry_key),
                     "Vlan%04u:%s",
                     0u /* No vlans sent yet */,
                     if_name);

            if (msg_type == RTM_DELTFILTER)
            {
                if (!warmRestartInProgress)
                {
                    m_evpn_shlTable.del(shl_entry_key);
                }
                else
                {
                    SWSS_LOG_INFO("Warm-Restart mode: Receiving delete msg: %s",
                                  shl_entry_key);

                    vector<FieldValueTuple> fvVector;
                    const KeyOpFieldsValuesTuple kfv = std::make_tuple(shl_entry_key,
                                                                       DEL_COMMAND,
                                                                       fvVector);
                    m_warmStartHelper.insertRefreshMap(m_evpn_shlTable.getTableName(), kfv);
                }
            }
            else if (msg_type == RTM_NEWTFILTER)
            {
                vector<FieldValueTuple> fvVector;
                int tca_len = tca_options->rta_len;
                struct rtattr *tca = (struct rtattr *)RTA_DATA(tca_options);
                char ip_addr_str[MAX_ADDR_SIZE];

                while (RTA_OK(tca, tca_len)) {
                    switch (tca->rta_type) {
                    default:
                        break;
                    case TCA_FLOWER_KEY_IPV4_SRC:
                        inet_ntop(AF_INET, RTA_DATA(tca), ip_addr_str, sizeof(ip_addr_str));
                        shl_entries += ip_addr_str;
                        shl_entries += NHG_DELIMITER;
                        break;
                    case TCA_FLOWER_KEY_IPV6_SRC:
                        inet_ntop(AF_INET6, RTA_DATA(tca), ip_addr_str, sizeof(ip_addr_str));
                        shl_entries += ip_addr_str;
                        shl_entries += NHG_DELIMITER;
                        break;
                    }

                    tca = RTA_NEXT(tca, tca_len);
                }

                /* Trim off the last deliminter in the list */
                if (!shl_entries.empty())
                {
                    shl_entries = shl_entries.substr(0, shl_entries.length()-1);
                }
                FieldValueTuple vteps("vteps", shl_entries);

                fvVector.push_back(vteps);

                if (!warmRestartInProgress)
                {
                    m_evpn_shlTable.set(shl_entry_key, fvVector);
                    SWSS_LOG_DEBUG("EVPN_SPLIT_HORIZON_TABLE Set Msg: %s, vteps:%s",
                                   shl_entry_key, shl_entries.c_str());
                }
                else
                {
                    SWSS_LOG_INFO("Warm-Restart mode: EVPN_SPLIT_HORIZON_TABLE set msg: %s, vteps:%s",
                                  shl_entry_key, shl_entries.c_str());
                    const KeyOpFieldsValuesTuple kfv = std::make_tuple(shl_entry_key,
                                                                       SET_COMMAND,
                                                                       fvVector);
                    m_warmStartHelper.insertRefreshMap(m_evpn_shlTable.getTableName(), kfv);
                }
            }
        }
    }
}

void RouteSync::onEvpnShlMsg(struct nlmsghdr *h, int len)
{
    char if_name[IFNAMSIZ] = "0";
    /*
     * SHL keys are: "Vlan"vlan_id:"ifname"if_id
     */
    char shl_entry_key[sizeof("Vlan") + sizeof("0000") + IFNAMSIZ];
    string shl_entries;
    bool warmRestartInProgress = m_warmStartHelper.inProgress();
    struct evpn_shl_msg *shl_msg = (struct evpn_shl_msg *)NLMSG_DATA(h);

    assert(h->nlmsg_type == RTM_FPM_ADD_EVPN_SHL || h->nlmsg_type == RTM_FPM_DEL_EVPN_SHL);

    /*
     * Port-specific information is sent using VLAN 0xFFF (4095) and
     * is explicitly ignored at the moment.
     */
    if (shl_msg->esm_vid == 0xFFF)
        return;

    if (!getIfName(shl_msg->esm_ifindex, if_name, IFNAMSIZ))
    {
        strcpy(if_name, ifname_unknown);
    }

    snprintf(shl_entry_key, sizeof(shl_entry_key),
             "Vlan%u:%s",
             shl_msg->esm_vid,
             if_name);

    if (h->nlmsg_type == RTM_FPM_DEL_EVPN_SHL)
    {
        if (!warmRestartInProgress)
        {
            m_evpn_shlTable.del(shl_entry_key);
        }
        else
        {
            SWSS_LOG_INFO("Warm-Restart mode: Receiving delete msg: %s",
                          shl_entry_key);

            vector<FieldValueTuple> fvVector;
            const KeyOpFieldsValuesTuple kfv = std::make_tuple(shl_entry_key,
                                                               DEL_COMMAND,
                                                               fvVector);
            m_warmStartHelper.insertRefreshMap(m_evpn_shlTable.getTableName(), kfv);
        }
    }
    else if (h->nlmsg_type == RTM_FPM_ADD_EVPN_SHL)
    {
        vector<FieldValueTuple> fvVector;
        struct rtattr *rta = FPM_EVPN_SHL_RTA(shl_msg);
        int rta_len = len;
        char ip_addr_str[MAX_ADDR_SIZE];

        while (RTA_OK(rta, rta_len)) {
            switch (rta->rta_type) {
            default:
                break;
            case FPM_SHL_IPV4_ADDR:
                inet_ntop(AF_INET, RTA_DATA(rta), ip_addr_str, sizeof(ip_addr_str));
                shl_entries += ip_addr_str;
                shl_entries += NHG_DELIMITER;
                break;
            case FPM_SHL_IPV6_ADDR:
                inet_ntop(AF_INET6, RTA_DATA(rta), ip_addr_str, sizeof(ip_addr_str));
                shl_entries += ip_addr_str;
                shl_entries += NHG_DELIMITER;
                break;
            }

            rta = RTA_NEXT(rta, rta_len);
        }

        /* Trim off the last deliminter in the list */
        if (!shl_entries.empty())
            shl_entries = shl_entries.substr(0, shl_entries.length()-1);
        FieldValueTuple vteps("vteps", shl_entries);

        fvVector.push_back(vteps);

        if (!warmRestartInProgress)
        {
            m_evpn_shlTable.set(shl_entry_key, fvVector);
            SWSS_LOG_DEBUG("EVPN_SPLIT_HORIZON_TABLE Set Msg: %s, vteps:%s",
                           shl_entry_key, shl_entries.c_str());
        }
        else
        {
            SWSS_LOG_INFO("Warm-Restart mode: EVPN_SPLIT_HORIZON_TABLE set msg: %s, vteps:%s",
                          shl_entry_key, shl_entries.c_str());
            const KeyOpFieldsValuesTuple kfv = std::make_tuple(shl_entry_key,
                                                               SET_COMMAND,
                                                               fvVector);
            m_warmStartHelper.insertRefreshMap(m_evpn_shlTable.getTableName(), kfv);
        }
    }
}

void RouteSync::onEvpnDfMsg(struct nlmsghdr *h, int len)
{
    char if_name[IFNAMSIZ] = "0";
    /*
     * DF keys are: "Vlan"vlan_id:"ifname"if_id
     */
    char df_entry_key[sizeof("Vlan") + sizeof("0000") + IFNAMSIZ];
    bool warmRestartInProgress = m_warmStartHelper.inProgress();
    struct evpn_df_msg *df_msg = (struct evpn_df_msg *)NLMSG_DATA(h);

    assert(h->nlmsg_type == RTM_FPM_ADD_EVPN_DF || h->nlmsg_type == RTM_FPM_DEL_EVPN_DF);

    /*
     * Port-specific information is sent using VLAN 0xFFF (4095) and
     * is explicitly ignored at the moment.
     */
    if (df_msg->edm_vid == 0xFFF)
        return;

    if (!getIfName(df_msg->edm_ifindex, if_name, IFNAMSIZ))
    {
        strcpy(if_name, ifname_unknown);
    }

    snprintf(df_entry_key, sizeof(df_entry_key),
             "Vlan%u:%s",
             df_msg->edm_vid,
             if_name);

    if (h->nlmsg_type == RTM_FPM_DEL_EVPN_DF)
    {
        if (!warmRestartInProgress)
        {
            m_evpn_dfTable.del(df_entry_key);
        }
        else
        {
            SWSS_LOG_INFO("Warm-Restart mode: Receiving delete msg: %s",
                          df_entry_key);

            vector<FieldValueTuple> fvVector;
            const KeyOpFieldsValuesTuple kfv = std::make_tuple(df_entry_key,
                                                               DEL_COMMAND,
                                                               fvVector);
            m_warmStartHelper.insertRefreshMap(m_evpn_dfTable.getTableName(), kfv);
        }
    }
    else if (h->nlmsg_type == RTM_FPM_ADD_EVPN_DF)
    {
        vector<FieldValueTuple> fvVector;
        string is_df = (df_msg->edm_non_df ? "false" : "true");
        FieldValueTuple df("df", is_df);

        fvVector.push_back(df);

        if (!warmRestartInProgress)
        {
            m_evpn_dfTable.set(df_entry_key, fvVector);
            SWSS_LOG_DEBUG("EVPN_DF_TABLE Set Msg: %s, is_df:%s",
                           df_entry_key, is_df.c_str());
        }
        else
        {
            SWSS_LOG_INFO("Warm-Restart mode: EVPN_DF_TABLE set msg: %s, is_df:%s",
                          df_entry_key, is_df.c_str());
            const KeyOpFieldsValuesTuple kfv = std::make_tuple(df_entry_key,
                                                               SET_COMMAND,
                                                               fvVector);
            m_warmStartHelper.insertRefreshMap(m_evpn_dfTable.getTableName(), kfv);
        }
    }
}

void RouteSync::resetFpmProtectionState(DBConnector& db)
{
    m_fpmProtectionPipeline->flush();
    // This table is exclusively FPM-owned. Read persisted keys as well as the
    // process cache so restart after a crash cannot retain recycled NHG IDs.
    Table bindings(&db, "EVPN_ES_BACKUP_NHG_TABLE");
    Table pendingBindings(&db, m_evpn_esBackupNhgTable.getStateHashPrefix() + "EVPN_ES_BACKUP_NHG_TABLE");
    vector<string> keys;
    bindings.getKeys(keys);
    set<string> stale(keys.begin(), keys.end());
    pendingBindings.getKeys(keys); stale.insert(keys.begin(), keys.end());
    for (const auto &binding : m_evpnBackupNhgIndexes)
        stale.insert(binding.first);
    for (const auto &key : stale)
        m_evpn_esBackupNhgTable.del(key);
    m_fpmProtectionPipeline->flush();
    for (const auto &key : stale)
    {
        bindings.del(key); pendingBindings.del(key);
    }
    m_evpnBackupNhgInterfaces.clear();
    m_evpnBackupNhgIndexes.clear();
    vector<string> objects;
    // Enumerate only keys this producer accepted. Row shape determines kind;
    // neither Member type nor an unconfirmed FRR mask identifies every orphan
    // Group after a crash. Kernel/fdbsyncd keys never enter this private index.
    m_fpmL2Ids.getKeys(objects);
    const bool kinds[] = {true, false}; // Groups before Members.
    for (bool groupKind : kinds)
    {
        vector<string> withdrawn;
        for (const auto &key : objects)
        {
            if (!hasFpmProtectionId(m_fpmL2Ids, key)) continue;
            vector<FieldValueTuple> row;
            if (!readFpmL2Row(key, row))
            {
                // Cancel any queued publication before forgetting a record
                // left by a crash between recording the ID and SET.
                m_fpmL2Table.del(key); withdrawn.push_back(key); continue;
            }
            const auto kind = fpmRowKind(row);
            if (kind == FpmRowKind::Invalid)
            {
                SWSS_LOG_ERROR("Preserve inconsistent FPM object id=%s during reset", key.c_str());
                continue;
            }
            if ((kind == FpmRowKind::Group) == groupKind)
            {
                m_fpmL2Table.del(key); withdrawn.push_back(key);
            }
        }
        // Make withdrawal durable before dropping the accepted-key record.
        // A crash at any point leaves either a retryable key or no object.
        m_fpmProtectionPipeline->flush();
        for (const auto &key : withdrawn)
        {
            // ProducerStateTable DEL is staged until consumer POP. Remove the
            // exact owned hash too: replay must not see an old committed row.
            // The queued DEL still notifies SWSS to retire cached SAI objects.
            m_fpmL2Rows.del(key);
            m_fpmL2Pending.del(key);
            m_fpmL2Ids.del(key);
        }
    }
    SWSS_LOG_NOTICE("Reset FPM protection bindings before session: %zu rows", stale.size());
}

void RouteSync::onEvpnEsBackupNhgMsg(struct nlmsghdr *h, int len)
{
    SWSS_LOG_ENTER();
    if (h->nlmsg_type != RTM_FPM_ADD_EVPN_ES_BACKUP_NHG &&
        h->nlmsg_type != RTM_FPM_DEL_EVPN_ES_BACKUP_NHG)
    {
        SWSS_LOG_ERROR("Unexpected FPM backup binding type %u", h->nlmsg_type);
        return;
    }
    if (h->nlmsg_len != NLMSG_LENGTH(sizeof(evpn_backup_nhg_msg)) || len != 0)
    {
        SWSS_LOG_ERROR("Malformed FPM backup binding length %u (extra %d)", h->nlmsg_len, len);
        return;
    }
    evpn_backup_nhg_msg binding;
    memcpy(&binding, NLMSG_DATA(h), sizeof(binding));
    const bool deleting = h->nlmsg_type == RTM_FPM_DEL_EVPN_ES_BACKUP_NHG;
    if (binding.ebnm_ifindex <= 0 || (!deleting && binding.ebnm_backup_nhg_id == 0))
    {
        SWSS_LOG_ERROR("Invalid FPM backup binding ifindex=%d nhg=%u", binding.ebnm_ifindex,
                       binding.ebnm_backup_nhg_id);
        return;
    }
    // Zero remains the unbind sentinel. Never retag or truncate an FRR ID.
    if (binding.ebnm_backup_nhg_id != 0 &&
        !protectionIdType(binding.ebnm_backup_nhg_id, FPM_NHG_TYPE_L3_BPP))
    {
        SWSS_LOG_WARN("Reject FPM binding with non-protection Group id=%u", binding.ebnm_backup_nhg_id);
        return;
    }

    // DEL must target the name used by the accepted ADD, even after removal
    // or reuse of its ifindex. New ADDs must resolve a current interface.
    const auto previous = m_evpnBackupNhgInterfaces.find(binding.ebnm_ifindex);
    char ifName[IFNAMSIZ] = {};
    string key;
    if (deleting && previous != m_evpnBackupNhgInterfaces.end())
    {
        key = previous->second;
    }
    else if (getIfName(binding.ebnm_ifindex, ifName, sizeof(ifName)))
    {
        key = ifName;
    }
    else
    {
        SWSS_LOG_WARN("Rejecting unresolved FPM backup binding ifindex=%d type=%u; replay required",
                      binding.ebnm_ifindex, h->nlmsg_type);
        return;
    }
    const auto owner = m_evpnBackupNhgIndexes.find(key);
    if (deleting && owner != m_evpnBackupNhgIndexes.end() && owner->second != binding.ebnm_ifindex)
    {
        SWSS_LOG_WARN("Rejecting stale FPM backup withdrawal for %s: ifindex=%d owner=%d",
                      key.c_str(), binding.ebnm_ifindex, owner->second);
        return;
    }

    auto erase = [&](const string &name) {
        m_evpn_esBackupNhgTable.del(name);
        SWSS_LOG_NOTICE("FPM backup binding DEL interface=%s", name.c_str());
    };
    if (deleting)
    {
        erase(key);
        m_evpnBackupNhgInterfaces.erase(binding.ebnm_ifindex);
        m_evpnBackupNhgIndexes.erase(key);
        return;
    }
    if (previous != m_evpnBackupNhgInterfaces.end() && previous->second != key)
    {
        SWSS_LOG_NOTICE("FPM backup binding ifindex=%d reused: %s -> %s", binding.ebnm_ifindex,
                        previous->second.c_str(), key.c_str());
        erase(previous->second);
        m_evpnBackupNhgIndexes.erase(previous->second);
    }
    // A recreated interface may keep its name while receiving a new ifindex.
    // Forget the previous index so its later DEL cannot erase the new row.
    if (owner != m_evpnBackupNhgIndexes.end() && owner->second != binding.ebnm_ifindex)
    {
        m_evpnBackupNhgInterfaces.erase(owner->second);
    }
    vector<FieldValueTuple> fields{{"nexthop_group", to_string(binding.ebnm_backup_nhg_id)}};
    m_evpn_esBackupNhgTable.set(key, fields);
    m_evpnBackupNhgInterfaces[binding.ebnm_ifindex] = key;
    m_evpnBackupNhgIndexes[key] = binding.ebnm_ifindex;
    SWSS_LOG_NOTICE("FPM backup binding SET interface=%s nhg=%u", key.c_str(),
                    binding.ebnm_backup_nhg_id);
}

bool RouteSync::readFpmL2Row(const string &key, vector<FieldValueTuple> &fields)
{
    // A producer SET is stored under the state prefix until consumer POP.
    // Prefer the latest staged complete object; retain the committed fallback.
    return m_fpmL2Pending.get(key, fields) || m_fpmL2Rows.get(key, fields);
}

bool RouteSync::canWriteFpmL2Object(uint32_t id, bool group)
{
    const string key = to_string(id);
    vector<FieldValueTuple> existing;
    if (readFpmL2Row(key, existing))
    {
        const auto kind = fpmRowKind(existing);
        if (!hasFpmProtectionId(m_fpmL2Ids, key) || kind == FpmRowKind::Invalid ||
            (kind == FpmRowKind::Group) != group)
        {
            SWSS_LOG_WARN("Reject FPM L2 %s id=%u: key belongs to another object/producer", group ? "group" : "member", id);
            return false;
        }
    }
    return true;
}

bool RouteSync::writeFpmL2Object(uint32_t id, bool group, bool deleting,
                                 const vector<FieldValueTuple> &fields)
{
    const string key = to_string(id);
    m_fpmProtectionPipeline->flush();
    if (!canWriteFpmL2Object(id, group)) return false;
    vector<FieldValueTuple> existing;
    if (deleting && !readFpmL2Row(key, existing))
    {
        m_fpmL2Ids.del(key);
        return true;
    }
    if (deleting)
    {
        m_fpmL2Table.del(key);
        m_fpmProtectionPipeline->flush();
        m_fpmL2Rows.del(key); m_fpmL2Pending.del(key); m_fpmL2Ids.del(key);
    }
    else
    {
        // Record before publishing: a crash can leave an empty index entry,
        // never an untracked successfully published Group. HLD row fields only.
        m_fpmL2Ids.set(key, fpmIdRecord);
        m_fpmL2Table.set(key, fields);
    }
    return true;
}

void RouteSync::onL2ProtectionMsg(struct nlmsghdr *h)
{
    if (h->nlmsg_type < RTM_FPM_ADD_L2_NEXTHOP || h->nlmsg_type > RTM_FPM_DEL_L2_NEXTHOP_GROUP)
    { SWSS_LOG_WARN("Invalid FPM L2 object operation"); return; }
    const bool member = h->nlmsg_type == RTM_FPM_ADD_L2_NEXTHOP || h->nlmsg_type == RTM_FPM_DEL_L2_NEXTHOP;
    const bool deleting = h->nlmsg_type == RTM_FPM_DEL_L2_NEXTHOP || h->nlmsg_type == RTM_FPM_DEL_L2_NEXTHOP_GROUP;
    const size_t payload = member ? sizeof(l2_nhg_member_msg) : sizeof(l2_nhg_group_msg);
    if (h->nlmsg_len < NLMSG_LENGTH(payload) ||
        h->nlmsg_len > FPM_MAX_MSG_LEN - FPM_MSG_HDR_LEN)
    {
        SWSS_LOG_ERROR("Truncated FPM L2 protection object");
        return;
    }
    if (member)
    {
        l2_nhg_member_msg msg;
        memcpy(&msg, NLMSG_DATA(h), sizeof(msg));
        if (h->nlmsg_len != NLMSG_LENGTH(sizeof(msg)))
        {
            SWSS_LOG_ERROR("Invalid FPM member length");
            return;
        }
        if (!protectionIdType(msg.l2nm_nh_id, FPM_NHG_TYPE_L3_BPP_NH))
        {
            SWSS_LOG_WARN("Reject FPM Member with wrong ID type id=%u", msg.l2nm_nh_id);
            return;
        }
        // Withdrawals need only the valid Member ID, even after a rejected ADD.
        if (deleting) { writeFpmL2Object(msg.l2nm_nh_id, false, true, {}); return; }
        vector<FieldValueTuple> fields;
        if (!protectionMemberFields(msg, fields))
        {
            SWSS_LOG_WARN("Invalid FPM L3 Member id=%u", msg.l2nm_nh_id);
            return;
        }
        writeFpmL2Object(msg.l2nm_nh_id, false, false, fields);
        return;
    }
    l2_nhg_group_msg header;
    memcpy(&header, NLMSG_DATA(h), sizeof(header));
    if (header.l2ng_count > L2_NHG_MAX_MEMBERS ||
        h->nlmsg_len != NLMSG_LENGTH(L2_NHG_GROUP_MSG_LEN(header.l2ng_count)))
    {
        SWSS_LOG_ERROR("Invalid FPM group count/length");
        return;
    }
    if (!protectionIdType(header.l2ng_nhg_id, FPM_NHG_TYPE_L3_BPP))
    { SWSS_LOG_WARN("Reject FPM Group with wrong ID type id=%u", header.l2ng_nhg_id); return; }
    if (deleting) { writeFpmL2Object(header.l2ng_nhg_id, true, true, {}); return; }
    vector<pair<uint32_t, vector<FieldValueTuple>>> staged;
    string list;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < header.l2ng_count; ++i)
    {
        l2_nhg_member_msg entry;
        memcpy(&entry, static_cast<const char*>(NLMSG_DATA(h)) + sizeof(header) + i * sizeof(entry), sizeof(entry));
        vector<FieldValueTuple> fields;
        if (entry.l2nm_nh_id <= previous || !protectionMemberFields(entry, fields))
        { SWSS_LOG_WARN("Invalid FPM Group Member id=%u", entry.l2nm_nh_id); return; }
        if (i) list += ",";
        list += to_string(entry.l2nm_nh_id);
        previous = entry.l2nm_nh_id;
        staged.emplace_back(static_cast<uint32_t>(entry.l2nm_nh_id), std::move(fields));
    }
    // Validate the entire snapshot before publishing any Member or Group row.
    // ESI is opaque wire context; APPL_DB still joins solely on the supplied ID.
    m_fpmProtectionPipeline->flush();
    if (!canWriteFpmL2Object(header.l2ng_nhg_id, true)) return;
    for (const auto &entry : staged)
        if (!canWriteFpmL2Object(entry.first, false)) return;
    for (const auto &entry : staged)
        if (!writeFpmL2Object(entry.first, false, false, entry.second)) return;
    writeFpmL2Object(header.l2ng_nhg_id, true, false, {{"nexthop_group", list}});
}

void RouteSync::onMsgRaw(struct nlmsghdr *h)
{
    int len, hdr_len = 0;

    if ((h->nlmsg_type != RTM_NEWROUTE)
        && (h->nlmsg_type != RTM_DELROUTE)
        && (h->nlmsg_type != RTM_NEWNEXTHOP)
        && (h->nlmsg_type != RTM_DELNEXTHOP)
        && (h->nlmsg_type != RTM_NEWPICCONTEXT)
        && (h->nlmsg_type != RTM_DELPICCONTEXT)
        && (h->nlmsg_type != RTM_NEWSRV6VPNROUTE)
        && (h->nlmsg_type != RTM_DELSRV6VPNROUTE)
        && (h->nlmsg_type != RTM_NEWSRV6LOCALSID)
        && (h->nlmsg_type != RTM_DELSRV6LOCALSID)
        && (h->nlmsg_type != RTM_NEWTFILTER)
        && (h->nlmsg_type != RTM_DELTFILTER)
        && (h->nlmsg_type != RTM_NEWNEIGH)
        && (h->nlmsg_type != RTM_DELNEIGH)
        && !(h->nlmsg_type >= RTM_FPM_FIRST && h->nlmsg_type <= RTM_FPM_LAST))
    {
        return;
    }

    if (h->nlmsg_type == RTM_FPM_EVPN_MH_REPLAY_DONE)
    {
        if (h->nlmsg_len != NLMSG_LENGTH(0))
            SWSS_LOG_ERROR("Invalid FPM protection replay-done length %u", h->nlmsg_len);
        else
        {
            m_fpmProtectionPipeline->flush();
            SWSS_LOG_NOTICE("Received FPM protection replay-done; SAI readiness remains independent");
        }
        return;
    }
    if (h->nlmsg_type >= RTM_FPM_ADD_L2_NEXTHOP && h->nlmsg_type <= RTM_FPM_DEL_L2_NEXTHOP_GROUP)
    {
        onL2ProtectionMsg(h);
        return;
    }

    /* Length validity. */
    switch (h->nlmsg_type)
    {
    case RTM_NEWNEXTHOP:
    case RTM_DELNEXTHOP:
    case RTM_NEWPICCONTEXT:
    case RTM_DELPICCONTEXT:
        hdr_len = sizeof(struct nhmsg);
        break;
    case RTM_NEWTFILTER:
    case RTM_DELTFILTER:
        hdr_len = sizeof(struct tcmsg);
        break;
    case RTM_FPM_ADD_EVPN_SHL:
    case RTM_FPM_DEL_EVPN_SHL:
        hdr_len = sizeof(struct evpn_shl_msg);
        break;
    case RTM_FPM_ADD_EVPN_DF:
    case RTM_FPM_DEL_EVPN_DF:
        hdr_len = sizeof(struct evpn_df_msg);
        break;
    case RTM_FPM_ADD_EVPN_ES_BACKUP_NHG:
    case RTM_FPM_DEL_EVPN_ES_BACKUP_NHG:
        hdr_len = sizeof(struct evpn_backup_nhg_msg);
        break;
    default:
        hdr_len = sizeof(struct ndmsg);
        break;
    }

    len = (int)(h->nlmsg_len - NLMSG_LENGTH(hdr_len));
    if (len < 0) 
    {
        SWSS_LOG_ERROR("%s: Message received from netlink is of a broken size %d %zu",
            __PRETTY_FUNCTION__, h->nlmsg_len,
            (size_t)NLMSG_LENGTH(hdr_len));
        return;
    }

    switch (h->nlmsg_type)
    {
    case RTM_NEWNEXTHOP:
    case RTM_DELNEXTHOP:
        onNextHopMsg(h, len);
        return;
    case RTM_NEWPICCONTEXT:
    case RTM_DELPICCONTEXT:
        onPicContextMsg(h, len);
        return;
    case RTM_NEWSRV6VPNROUTE:
    case RTM_DELSRV6VPNROUTE:
        onSrv6VpnRouteMsg(h, len);
        return;
    case RTM_NEWSRV6LOCALSID:
    case RTM_DELSRV6LOCALSID:
        onSrv6MySidMsg(h, len);
        return;
    case RTM_NEWTFILTER:
    case RTM_DELTFILTER:
        onTcFilterMsg(h, len);
        return;
    case RTM_FPM_ADD_EVPN_SHL:
    case RTM_FPM_DEL_EVPN_SHL:
        onEvpnShlMsg(h, len);
        return;
    case RTM_FPM_ADD_EVPN_DF:
    case RTM_FPM_DEL_EVPN_DF:
        onEvpnDfMsg(h, len);
        return;
    case RTM_FPM_ADD_EVPN_ES_BACKUP_NHG:
    case RTM_FPM_DEL_EVPN_ES_BACKUP_NHG:
        onEvpnEsBackupNhgMsg(h, len);
        return;
    case RTM_NEWNEIGH:
    case RTM_DELNEIGH:
        if (m_macsync)
        {
            m_macsync->onMacMsg(h, len);
        }
        return;
    default:
        break;
    }

    switch (getEncapType(h))
    {
        case NH_ENCAP_SRV6_ROUTE:
            onSrv6SteerRouteMsg(h, len);
            break;
        default:
            /*
             * Currently only SRv6 route, SRv6 My SID, and EVPN
             * encapsulation types are supported. If the encapsulation
             * type is not SRv6 route or SRv6 My SID, we fall back
             * to EVPN. The onEvpnRouteMsg() handler will verify that the
             * route is actually an EVPN route. If it is not, this handler
             * will reject the route.
             */
            onEvpnRouteMsg(h, len);
            break;
    }
}

void RouteSync::onMsg(int nlmsg_type, struct nl_object *obj)
{
    if (nlmsg_type == RTM_NEWLINK || nlmsg_type == RTM_DELLINK)
    {
        nl_cache_refill(m_nl_sock, m_link_cache);
        return;
    }

    struct rtnl_route *route_obj = (struct rtnl_route *)obj;

    /* Supports IPv4 or IPv6 address, otherwise return immediately */
    auto family = rtnl_route_get_family(route_obj);
    /* Check for Label route. */
    if (family == AF_MPLS)
    {
        onLabelRouteMsg(nlmsg_type, obj);
        return;
    }
    if (family != AF_INET && family != AF_INET6)
    {
        SWSS_LOG_INFO("Unknown route family support (object: %s)", nl_object_get_type(obj));
        return;
    }

    /* Get the index of the master device */
    unsigned int master_index = rtnl_route_get_table(route_obj);
    char master_name[IFNAMSIZ] = {0};

    /* if the table_id is not set in the route obj then route is for default vrf. */
    if (master_index)
    {
        /* Get the name of the master device */
        getIfName(master_index, master_name, IFNAMSIZ);
    
        /* If the master device name starts with VNET_PREFIX, it is a VNET route.
           The VNET name is exactly the name of the associated master device. */
        if (string(master_name).find(VNET_PREFIX) == 0)
        {
            onVnetRouteMsg(nlmsg_type, obj, string(master_name));
        }
        /* Otherwise, it is a regular route (include VRF route). */
        else
        {
            onRouteMsg(nlmsg_type, obj, master_name);
        }
    }
    else
    {
        onRouteMsg(nlmsg_type, obj, NULL);
    }
}

/* 
 * Handle regular route (include VRF route) 
 * @arg nlmsg_type      Netlink message type
 * @arg obj             Netlink object
 * @arg vrf             Vrf name
 */
void RouteSync::onRouteMsg(int nlmsg_type, struct nl_object *obj, char *vrf)
{
    struct rtnl_route *route_obj = (struct rtnl_route *)obj;
    struct nl_addr *dip;
    char destipprefix[IFNAMSIZ + MAX_ADDR_SIZE + 2] = {0};

    if (vrf)
    {
        /*
         * Now vrf device name is required to start with VRF_PREFIX,
         * it is difficult to split vrf_name:ipv6_addr.
         */
        if (memcmp(vrf, VRF_PREFIX, strlen(VRF_PREFIX)))
        {
            if(memcmp(vrf, MGMT_VRF_PREFIX, strlen(MGMT_VRF_PREFIX)))
            {
                SWSS_LOG_ERROR("Invalid VRF name %s (ifindex %u)", vrf, rtnl_route_get_table(route_obj));
            }
            else
            {
                dip = rtnl_route_get_dst(route_obj);
                nl_addr2str(dip, destipprefix, MAX_ADDR_SIZE);
                SWSS_LOG_INFO("Skip routes for Mgmt VRF name %s (ifindex %u) prefix: %s", vrf,
                        rtnl_route_get_table(route_obj), destipprefix);
            }
            return;
        }
        memcpy(destipprefix, vrf, strlen(vrf));
        destipprefix[strlen(vrf)] = ':';
    }

    dip = rtnl_route_get_dst(route_obj);
    nl_addr2str(dip, destipprefix + strlen(destipprefix), MAX_ADDR_SIZE);

    /*
     * Upon arrival of a delete msg we could either push the change right away,
     * or we could opt to defer it if we are going through a warm-reboot cycle.
     */
    if (nlmsg_type == RTM_DELROUTE)
    {
        SWSS_LOG_INFO("RouteTable del msg: %s", destipprefix);
        delWithWarmRestart(RouteTableFieldValueTupleWrapper{std::move(destipprefix), "", isNbZmqEnabled()},
                           *m_routeTable);
        return;

    }
    else if (nlmsg_type != RTM_NEWROUTE)
    {
        SWSS_LOG_INFO("Unknown message-type: %d for %s", nlmsg_type, destipprefix);
        return;
    }

    if (!isSuppressionEnabled())
    {
        sendOffloadReply(route_obj);
    }
    auto proto_num = rtnl_route_get_protocol(route_obj);
    auto proto_str = getProtocolString(proto_num);
    FieldValueTuple proto("protocol", proto_str);

    switch (rtnl_route_get_type(route_obj))
    {
        case RTN_BLACKHOLE:
        {
            SWSS_LOG_INFO("RouteTable set blackhole msg: %s", destipprefix);
            RouteTableFieldValueTupleWrapper fvw {std::move(destipprefix), std::move(proto_str), isNbZmqEnabled()};
            fvw.blackhole = "true";
            setRouteWithWarmRestart(fvw, *m_routeTable);
            return;
        }
        case RTN_UNICAST:
            break;

        case RTN_MULTICAST:
        case RTN_BROADCAST:
        case RTN_LOCAL:
            SWSS_LOG_INFO("BUM routes aren't supported yet (%s)", destipprefix);
            return;

        default:
            return;
    }

    RouteTableFieldValueTupleWrapper fvw {destipprefix, std::move(proto_str), isNbZmqEnabled()};
    string gw_list;
    string intf_list;
    string mpls_list;
    string weights;

    string nhg_id_key;
    uint32_t nhg_id = rtnl_route_get_nh_id(route_obj);
    if(nhg_id)
    {
        const auto itg = m_nh_groups.find(nhg_id);
        if(itg == m_nh_groups.end())
        {
            SWSS_LOG_ERROR("NextHop group id %d not found. Dropping the route %s", nhg_id, destipprefix);
            return;
        }
        NextHopGroup& nhg = itg->second;
        if(nhg.group.size() == 0)
        {
            // Using route-table only for single next-hop
            string nexthops = nhg.nexthop.empty() ? (rtnl_route_get_family(route_obj) == AF_INET ? "0.0.0.0" : "::") : nhg.nexthop;
            string ifnames, weights;

            getNextHopGroupFields(nhg, nexthops, ifnames, weights, rtnl_route_get_family(route_obj));
            fvw.nexthop = std::move(nexthops);
            fvw.ifname = std::move(ifnames);
            if (!weights.empty())
                fvw.weight = std::move(weights);

            SWSS_LOG_DEBUG("NextHop group id %d is a single nexthop address. Filling the route table %s with nexthop and ifname", nhg_id, destipprefix);
        }
        else
        {
            nhg_id_key = getNextHopGroupKeyAsString(nhg_id);
            fvw.nexthop_group = std::move(nhg_id_key);
            installNextHopGroup(nhg_id);
        }
    }
    else
    {
        struct nl_list_head *nhs = rtnl_route_get_nexthops(route_obj);
        if (!nhs)
        {
            SWSS_LOG_INFO("Nexthop list is empty for %s", destipprefix);
            return;
        }

        /* Get nexthop lists */

        getNextHopList(route_obj, gw_list, mpls_list, intf_list);
        weights = getNextHopWt(route_obj);

        vector<string> alsv = tokenize(intf_list, NHG_DELIMITER);

        if (alsv.size() == 1)
        {
            if (alsv[0] == "eth0" || alsv[0] == "docker0" || alsv[0] == "eth1-midplane")
            {
                SWSS_LOG_DEBUG("Skip routes to eth0 or docker0 or eth1-midplane: %s %s %s",
                            destipprefix, gw_list.c_str(), intf_list.c_str());
                SWSS_LOG_INFO("RouteTable del msg for eth0/docker0/eth1-midplane route: %s", destipprefix);
                delWithWarmRestart(RouteTableFieldValueTupleWrapper{std::move(destipprefix), "", isNbZmqEnabled()},
                                   *m_routeTable);
                return;
            }
        }
        else
        {
            for (auto alias : alsv)
            {
                /*
                * A change in FRR behavior from version 7.2 to 7.5 causes the default route to be updated to eth0
                * during interface up/down events. This skips routes to eth0 or docker0 to avoid such behavior.
                */
                if (alias == "eth0" || alias == "docker0" || alias == "eth1-midplane")
                {
                    SWSS_LOG_DEBUG("Skip routes to eth0 or docker0 or eth1-midplane: %s %s %s",
                                destipprefix, gw_list.c_str(), intf_list.c_str());
                    continue;
                }
            }
        }


        fvw.nexthop = std::move(gw_list);
        fvw.ifname = std::move(intf_list);

        if (!mpls_list.empty())
        {
            fvw.mpls_nh = std::move(mpls_list);
        }
        if (!weights.empty())
        {
            fvw.weight = std::move(weights);
            SWSS_LOG_DEBUG("msgtype: %d, DestIP: %s, weights: %s", nlmsg_type, destipprefix, weights.c_str());

        }
    }

    setRouteWithWarmRestart(fvw, *m_routeTable);
    if (nhg_id)
    {
        SWSS_LOG_INFO("RouteTable set msg with NHG: %s nhg_id:%d", destipprefix, nhg_id);
    }
    else
    {
        SWSS_LOG_INFO("RouteTable set msg: %s nexthop:%s ifname:%s mpls:%s weight:%s",
                      destipprefix, gw_list.c_str(), intf_list.c_str(),
                      mpls_list.empty() ? "na" : mpls_list.c_str(),
                      weights.empty() ? "na" : weights.c_str());
    }
}

/*
 * Handle Nexthop msg
 * @arg nlmsghdr      Netlink messaged
 */
void RouteSync::onNextHopMsg(struct nlmsghdr *h, int len)
{
    int nlmsg_type = h->nlmsg_type;
    uint32_t id = 0;
    unsigned char addr_family;
    int32_t ifindex = -1, grp_count = 0;
    string ifname;
    struct nhmsg *nhm = NULL;
    struct rtattr *tb[NHA_MAX + 1] = {};
    struct in_addr ipv4 = {0};
    struct in6_addr ipv6 = {0};
    char gateway[INET6_ADDRSTRLEN] = {0};
    char ifname_unknown[IFNAMSIZ] = "unknown";

    nhm = (struct nhmsg *)NLMSG_DATA(h);

    #pragma GCC diagnostic push
    #pragma GCC diagnostic ignored "-Wcast-align"
    struct rtattr* rta = NHA_RTA(nhm);
    #pragma GCC diagnostic pop

    netlink_parse_rtattr(tb, NHA_MAX, rta, len);

    if (!tb[NHA_ID]) {
        SWSS_LOG_ERROR(
            "Nexthop group without an ID received from the zebra");
        return;
    }

    /* We use the ID key'd nhg table for kernel updates */
    id = *((uint32_t *)RTA_DATA(tb[NHA_ID]));

    addr_family = nhm->nh_family;

    if (nlmsg_type == RTM_NEWNEXTHOP)
    {
        if (tb[NHA_GROUP])
        {
            SWSS_LOG_INFO("New nexthop group message!");

            struct nexthop_grp *nha_grp = (struct nexthop_grp *)RTA_DATA(tb[NHA_GROUP]);
            grp_count = (int)(RTA_PAYLOAD(tb[NHA_GROUP]) / sizeof(*nha_grp));

            if (grp_count > MAX_MULTIPATH_NUM)
            {
                SWSS_LOG_ERROR("Nexthop group count (%d) exceeds the maximum allowed (%d). Clamping to maximum.", grp_count, MAX_MULTIPATH_NUM);
                grp_count = MAX_MULTIPATH_NUM;
            }

            vector<pair<uint32_t, uint8_t>> group(grp_count);
            for (int i = 0; i < grp_count; i++)
            {
                group[i] = std::make_pair(nha_grp[i].id, nha_grp[i].weight + 1);
            }

            auto it = m_nh_groups.find(id);
            if (it != m_nh_groups.end())
            {
                NextHopGroup &nhg = it->second;
                nhg.group = group;
                updateNextHopGroupDb(nhg);
            }
            else
            {
                NextHopGroup nhg = NextHopGroup(id, group);
                m_nh_groups.insert({id, NextHopGroup(id, group)});
                updateNextHopGroupDb(nhg);
            }
        }
        else
        {
            if (tb[NHA_GATEWAY])
            {
                if (addr_family == AF_INET)
                {
                    memcpy(&ipv4, (void *)RTA_DATA(tb[NHA_GATEWAY]), 4);
                    inet_ntop(AF_INET, &ipv4, gateway, INET_ADDRSTRLEN);
                }
                else if (addr_family == AF_INET6)
                {
                    memcpy(&ipv6, (void *)RTA_DATA(tb[NHA_GATEWAY]), 16);
                    inet_ntop(AF_INET6, &ipv6, gateway, INET6_ADDRSTRLEN);
                }
                else
                {
                    SWSS_LOG_ERROR("Unexpected nexthop address family");
                    return;
                }
            }

            if (tb[NHA_OIF])
            {
                ifindex = *((int32_t *)RTA_DATA(tb[NHA_OIF]));
                char if_name[IFNAMSIZ] = {0};
                if (!getIfName(ifindex, if_name, IFNAMSIZ))
                {
                    strcpy(if_name, ifname_unknown);
                }
                ifname = string(if_name);
                if (ifname == "eth0" || ifname == "docker0" || ifname =="eth1-midplane")
                {
                    SWSS_LOG_DEBUG("Skip routes to interface: %s id[%d]", ifname.c_str(), id);
                    return;
                }
            }

            SWSS_LOG_DEBUG("Received: id[%d], if[%d/%s] address[%s]", id, ifindex, ifname.c_str(), gateway);
            m_nh_groups.insert({id, NextHopGroup(id, string(gateway), ifname)});
        }
    }
    else if (nlmsg_type == RTM_DELNEXTHOP)
    {
        SWSS_LOG_DEBUG("NextHopGroup del event: %d", id);
        deleteNextHopGroup(id);
    }

    return;
}

void netlink_parse_rtattr_nested(struct rtattr **tb, int max,
				 const struct rtattr *rta)
{
	netlink_parse_rtattr(tb, max, (struct rtattr *)RTA_DATA(rta), (int)RTA_PAYLOAD(rta));
}

int RouteSync::parse_encap_seg6(const struct rtattr *tb, struct in6_addr *segs,
    struct in6_addr *src)
{
    struct rtattr *tb_encap[256] = {};
    struct seg6_iptunnel_encap_pri *ipt = NULL;
    struct in6_addr *segments = NULL;

    netlink_parse_rtattr_nested(tb_encap, 256, tb);

    if (tb_encap[SEG6_IPTUNNEL_SRH]) {
        ipt = (struct seg6_iptunnel_encap_pri *)
            RTA_DATA(tb_encap[SEG6_IPTUNNEL_SRH]);
        segments = ipt->srh[0].segments;
        *segs = segments[0];
        *src = ipt->src;
        return 1;
    }

    return 0;
}

void RouteSync::onPicContextMsg(struct nlmsghdr *h, int len)
{
    int nlmsg_type = h->nlmsg_type;
    uint32_t id = 0;
    unsigned char addr_family;
    int32_t ifindex = -1, grp_count = 0;
    string ifname;
    struct nhmsg *nhm = NULL;
    struct rtattr *tb[NHA_MAX + 1] = {};
    struct nexthop_grp grp[MAX_MULTIPATH_NUM];
    struct in_addr ipv4 = {0};
    struct in6_addr ipv6 = {0};
    char gateway[INET6_ADDRSTRLEN] = {0};
    char seg6[INET6_ADDRSTRLEN] = {0};
    char seg6_srcs[INET6_ADDRSTRLEN] = {0};
    char ifname_unknown[IFNAMSIZ] = "unknown";
    uint16_t encap_type;
    vector<FieldValueTuple> fvVector;

    SWSS_LOG_INFO("type %d len %d", nlmsg_type, len);
    if ((nlmsg_type != RTM_NEWPICCONTEXT)
        && (nlmsg_type != RTM_DELPICCONTEXT))
    {
        return;
    }

    nhm = (struct nhmsg *)NLMSG_DATA(h);

    #pragma GCC diagnostic push
    #pragma GCC diagnostic ignored "-Wcast-align"
    struct rtattr* rta = NHA_RTA(nhm);
    #pragma GCC diagnostic pop

    netlink_parse_rtattr(tb, NHA_MAX, rta, len);

    if (!tb[NHA_ID]) {
        SWSS_LOG_ERROR(
            "Nexthop group without an ID received from the zebra");
        return;
    }

    /* We use the ID key'd nhg table for kernel updates */
    id = *((uint32_t *)RTA_DATA(tb[NHA_ID]));

    addr_family = nhm->nh_family;

    if (nlmsg_type == RTM_NEWPICCONTEXT)
    {
        if(tb[NHA_GROUP])
        {
            SWSS_LOG_INFO("New nexthop group message!");
            fvVector.emplace_back("nexthop_type", "pic_context_group");
            struct nexthop_grp *nha_grp = (struct nexthop_grp *)RTA_DATA(tb[NHA_GROUP]);
            grp_count = (int)(RTA_PAYLOAD(tb[NHA_GROUP]) / sizeof(*nha_grp));

            if(grp_count > MAX_MULTIPATH_NUM)
                grp_count = MAX_MULTIPATH_NUM;

            fvVector.emplace_back("nexthop_count", to_string(grp_count));
            string nhid_list;
            string weight_list;
            for (int i = 0; i < grp_count; i++) {
                nhid_list += to_string(nha_grp[i].id);
                grp[i].id = nha_grp[i].id;
                    /*
                        The minimum weight value is 1, but kernel store it as zero (https://git.kernel.org/pub/scm/network/iproute2/iproute2.git/tree/ip/iproute.c?h=v5.19.0#n1028).
                        Adding one to weight to write the right value to the database.
                    */
                weight_list += to_string(nha_grp[i].weight + 1);
                grp[i].weight = nha_grp[i].weight + 1;
                if (i + 1 < grp_count)
                {
                    nhid_list += NHG_DELIMITER;
                    weight_list += NHG_DELIMITER;
                }
            }
            fvVector.emplace_back("nh_id", nhid_list);
            fvVector.emplace_back("weight", weight_list);
        }
        else
        {
            if (tb[NHA_GATEWAY])
            {
                if (addr_family == AF_INET)
                {
                    memcpy(&ipv4, (void *)RTA_DATA(tb[NHA_GATEWAY]), 4);
                    inet_ntop(AF_INET, &ipv4, gateway, INET_ADDRSTRLEN);
                }
                else if (addr_family == AF_INET6)
                {
                    memcpy(&ipv6, (void *)RTA_DATA(tb[NHA_GATEWAY]), 16);
                    inet_ntop(AF_INET6, &ipv6, gateway, INET6_ADDRSTRLEN);
                }
                else
                {
                    SWSS_LOG_ERROR(
                        "Unexpected nexthop address family");
                    return;
                }
                fvVector.emplace_back("nexthop", string(gateway));
            }

            if(tb[NHA_OIF])
            {
                ifindex = *((int32_t *)RTA_DATA(tb[NHA_OIF]));
                char if_name[IFNAMSIZ] = {0};
                if (!getIfName(ifindex, if_name, IFNAMSIZ))
                {
                    strcpy(if_name, ifname_unknown);
                }
                ifname = string(if_name);
                if (ifname == "eth0" || ifname == "docker0")
                {
                    SWSS_LOG_DEBUG("Skip routes to inteface: %s id[%d]", ifname.c_str(), id);
                    return;
                }
                fvVector.emplace_back("ifname", ifname);
            }
            if(tb[NHA_ENCAP] && tb[NHA_ENCAP_TYPE])
            {
                struct in6_addr seg6_segs = {0};
                struct in6_addr seg6_src = {0};
                encap_type = *((uint16_t *)RTA_DATA(tb[NHA_ENCAP_TYPE]));
                switch (encap_type)
                {
                    case LWTUNNEL_ENCAP_SEG6:
                        fvVector.emplace_back("nexthop_type", "srv6");
                        parse_encap_seg6(tb[NHA_ENCAP], &seg6_segs, &seg6_src);
                        inet_ntop(AF_INET6, &seg6_segs, seg6, INET6_ADDRSTRLEN);
                        inet_ntop(AF_INET6, &seg6_src, seg6_srcs, INET6_ADDRSTRLEN);
                        fvVector.emplace_back("vpn_sid", seg6);
                        fvVector.emplace_back("seg_src", seg6_srcs);

                        break;
                    default:
                        SWSS_LOG_ERROR("unknown encap type: %d id[%d]", encap_type, id);
                }

                SWSS_LOG_INFO("seg6:%s seg6_srcs:%s", seg6, seg6_srcs);
            }
            else
            {
                fvVector.emplace_back("nexthop_type", "nh");
                fvVector.emplace_back("vpn_sid", "");
                fvVector.emplace_back("seg_src", "");
            }

        }

        if(grp_count)
        {
            vector<pair<uint32_t,uint8_t>> group;
            for(int i = 0; i < grp_count; i++)
            {
                group.push_back(std::make_pair(grp[i].id, grp[i].weight));
            }
            auto it = m_nh_groups.find(id);
            if(it != m_nh_groups.end())
            {
                NextHopGroup &nhg = it->second;
                nhg.group = group;
                updatePicContextGroupDb(nhg);
            }
            else
            {
                NextHopGroup nhg = NextHopGroup(id, group);
                m_nh_groups.insert({id, nhg});
                updatePicContextGroupDb(nhg);
            }
        }
        else
        {
            SWSS_LOG_DEBUG("Received: id[%d], if[%d/%s] address[%s]", id, ifindex, ifname.c_str(), gateway);
            NextHopGroup nhg =  NextHopGroup(id, string(gateway), ifname, seg6, seg6_srcs);
            m_nh_groups.insert({id, nhg});
        }
    }
    else if (nlmsg_type == RTM_DELPICCONTEXT)
    {
        SWSS_LOG_DEBUG("NextHopGroup del event: %d", id);
        deletePicContextGroup(id);
    }

    return;
}

/*
 * Handle label route
 * @arg nlmsg_type      Netlink message type
 * @arg obj             Netlink object
 */
void RouteSync::onLabelRouteMsg(int nlmsg_type, struct nl_object *obj)
{
    struct rtnl_route *route_obj = (struct rtnl_route *)obj;
    struct nl_addr *daddr;
    char destaddr[MAX_ADDR_SIZE + 1] = {0};

    daddr = rtnl_route_get_dst(route_obj);
    nl_addr2str(daddr, destaddr, MAX_ADDR_SIZE);
    SWSS_LOG_INFO("Receive new LabelRoute message dest addr: %s", destaddr);
    if (nl_addr_iszero(daddr)) return;

    if (nlmsg_type == RTM_DELROUTE)
    {
        SWSS_LOG_INFO("LabelRouteTable del msg: %s", destaddr);
        delWithWarmRestart(
            LabelRouteTableFieldValueTupleWrapper{std::move(destaddr), std::string(), isNbZmqEnabled()},
            *m_label_routeTable);
        return;
    }
    else if (nlmsg_type != RTM_NEWROUTE)
    {
        SWSS_LOG_INFO("Unknown message-type: %d for LabelRoute %s", nlmsg_type, destaddr);
        return;
    }

    sendOffloadReply(route_obj);

    /* Get the index of the master device */
    uint32_t master_index = rtnl_route_get_table(route_obj);
    /* if the table_id is not set in the route obj then route is for default vrf. */
    if (master_index)
    {
        SWSS_LOG_INFO("Unsupported Non-default VRF: %d for LabelRoute %s",
                      master_index, destaddr);
        return;
    }

    auto proto_num = rtnl_route_get_protocol(route_obj);
    auto proto_str = getProtocolString(proto_num);
    FieldValueTuple proto("protocol", proto_str);

    switch (rtnl_route_get_type(route_obj))
    {
        case RTN_BLACKHOLE:
        {
            SWSS_LOG_INFO("LabelRouteTable set blackhole msg: %s", destaddr);
            LabelRouteTableFieldValueTupleWrapper fvw{std::move(destaddr), std::move(proto_str), isNbZmqEnabled()};
            fvw.blackhole = "true";
            setRouteWithWarmRestart(fvw, *m_label_routeTable);
            return;
        }
        case RTN_UNICAST:
            break;

        case RTN_MULTICAST:
        case RTN_BROADCAST:
        case RTN_LOCAL:
            SWSS_LOG_INFO("BUM routes aren't supported yet (%s)", destaddr);
            return;

        default:
            return;
    }

    struct nl_list_head *nhs = rtnl_route_get_nexthops(route_obj);
    if (!nhs)
    {
        SWSS_LOG_INFO("Nexthop list is empty for LabelRoute %s", destaddr);
        return;
    }

    /* Get nexthop lists */
    string gw_list;
    string intf_list;
    string mpls_list;
    getNextHopList(route_obj, gw_list, mpls_list, intf_list);

    SWSS_LOG_INFO("LabelRouteTable set msg: %s %s %s %s", destaddr,
                  gw_list.c_str(), intf_list.c_str(), mpls_list.c_str());
    LabelRouteTableFieldValueTupleWrapper fvw{std::move(destaddr), std::move(proto_str), isNbZmqEnabled()};
    fvw.nexthop = std::move(gw_list);
    fvw.ifname = std::move(intf_list);
    fvw.mpls_pop = "1";
    if (!mpls_list.empty())
    {
        fvw.mpls_nh = std::move(mpls_list);
    }

    setRouteWithWarmRestart(fvw, *m_label_routeTable);
}

/*
 * Handle vnet route 
 * @arg nlmsg_type      Netlink message type
 * @arg obj             Netlink object
 * @arg vnet            Vnet name
 */     
void RouteSync::onVnetRouteMsg(int nlmsg_type, struct nl_object *obj, string vnet)
{
    struct rtnl_route *route_obj = (struct rtnl_route *)obj;

    /* Get the destination IP prefix */
    struct nl_addr *dip = rtnl_route_get_dst(route_obj);
    char destipprefix[MAX_ADDR_SIZE + 1] = {0};
    nl_addr2str(dip, destipprefix, MAX_ADDR_SIZE);

    string vnet_dip =  vnet + string(":") + destipprefix;
    SWSS_LOG_DEBUG("Receive new vnet route message %s", vnet_dip.c_str());

    /* Ignore IPv6 link-local and mc addresses as Vnet routes */
    auto family = rtnl_route_get_family(route_obj);
    if (family == AF_INET6 &&
       (IN6_IS_ADDR_LINKLOCAL(nl_addr_get_binary_addr(dip)) || IN6_IS_ADDR_MULTICAST(nl_addr_get_binary_addr(dip))))
    {
        SWSS_LOG_INFO("Ignore linklocal vnet routes %d for %s", nlmsg_type, vnet_dip.c_str());
        return;
    }

    if (nlmsg_type == RTM_DELROUTE)
    {
        /* Duplicated delete as we do not know if it is a VXLAN tunnel route*/
        m_vnet_routeTable.del(vnet_dip);
        m_vnet_tunnelTable.del(vnet_dip);

        return;
    }
    else if (nlmsg_type != RTM_NEWROUTE)
    {
        SWSS_LOG_INFO("Unknown message-type: %d for %s", nlmsg_type, vnet_dip.c_str());
        return;
    }

    sendOffloadReply(route_obj);

    switch (rtnl_route_get_type(route_obj))
    {
        case RTN_UNICAST:
            break;

        /* We may support blackhole in the future */
        case RTN_BLACKHOLE:
            SWSS_LOG_INFO("Blackhole route is supported yet (%s)", vnet_dip.c_str());
            return;

        case RTN_MULTICAST:
        case RTN_BROADCAST:
        case RTN_LOCAL:
            SWSS_LOG_INFO("BUM routes aren't supported yet (%s)", vnet_dip.c_str());
            return;

        default:
            return;
    }

    struct nl_list_head *nhs = rtnl_route_get_nexthops(route_obj);
    if (!nhs)
    {
        SWSS_LOG_INFO("Nexthop list is empty for %s", vnet_dip.c_str());
        return;
    }

    /* Get nexthop lists */
    string nexthops = getNextHopGw(route_obj);
    string ifnames = getNextHopIf(route_obj);

    /* If the the first interface name starts with VXLAN_IF_NAME_PREFIX,
       the route is a VXLAN tunnel route. */
    if (ifnames.find(VXLAN_IF_NAME_PREFIX) == 0)
    {
        SWSS_LOG_DEBUG("%s set msg: %s %s",
                       APP_VNET_RT_TUNNEL_TABLE_NAME, vnet_dip.c_str(), nexthops.c_str());
        VnetTunnelTableFieldValueTupleWrapper fvw{std::move(vnet_dip), isNbZmqEnabled()};
        fvw.endpoint = std::move(nexthops);
        setTable(fvw, m_vnet_tunnelTable);
        return;
    }
    /* Regular VNET route */
    else
    {
        VnetRouteTableFieldValueTupleWrapper fvw{vnet_dip, isNbZmqEnabled()};
        fvw.ifname = ifnames;

        /* If the route has at least one next hop gateway, e.g., nexthops does not only have ',' */
        if (nexthops.length() + 1 > (unsigned int)rtnl_route_get_nnexthops(route_obj))
        {
            SWSS_LOG_DEBUG("%s set msg: %s %s %s",
                           APP_VNET_RT_TABLE_NAME, vnet_dip.c_str(), ifnames.c_str(), nexthops.c_str());
            fvw.nexthop = std::move(nexthops);
        }
        else
        {
            SWSS_LOG_DEBUG("%s set msg: %s %s",
                           APP_VNET_RT_TABLE_NAME, vnet_dip.c_str(), ifnames.c_str());
        }

        setTable(fvw, m_vnet_routeTable);
    }
}

/*
 * Get interface/VRF name based on interface/VRF index
 * @arg if_index          Interface/VRF index
 * @arg if_name           String to store interface name
 * @arg name_len          Length of destination string, including terminating zero byte
 *
 * Return true if we successfully gets the interface/VRF name.
 */
bool RouteSync::getIfName(int if_index, char *if_name, size_t name_len)
{
    if (!if_name || name_len == 0)
    {
        return false;
    }

    memset(if_name, 0, name_len);

    /* Cannot get interface name. Possibly the interface gets re-created. */
    if (!rtnl_link_i2name(m_link_cache, if_index, if_name, name_len))
    {
        /* Trying to refill cache */
        nl_cache_refill(m_nl_sock, m_link_cache);
        if (!rtnl_link_i2name(m_link_cache, if_index, if_name, name_len))
        {
            return false;
        }
    }

    return true;
}

rtnl_link* RouteSync::getLinkByName(const char *name)
{
    auto link = rtnl_link_get_by_name(m_link_cache, name);
    if (link == nullptr)
    {
        /* Trying to refill cache */
        nl_cache_refill(m_nl_sock ,m_link_cache);
        link = rtnl_link_get_by_name(m_link_cache, name);
    }
    return link;
}

/*
 * getNextHopList() - parses next hop list attached to route_obj
 * @arg route_obj     (input) Netlink route object
 * @arg gw_list       (output) comma-separated list of NH IP gateways
 * @arg mpls_list     (output) comma-separated list of NH MPLS info
 * @arg intf_list     (output) comma-separated list of NH interfaces
 *
 * Return void
 */
void RouteSync::getNextHopList(struct rtnl_route *route_obj, string& gw_list,
                               string& mpls_list, string& intf_list)
{
    bool mpls_found = false;

    for (int i = 0; i < rtnl_route_get_nnexthops(route_obj); i++)
    {
        struct rtnl_nexthop *nexthop = rtnl_route_nexthop_n(route_obj, i);
        struct nl_addr *addr = NULL;

        /* RTA_GATEWAY is NH gateway info for IP routes only */
        if ((addr = rtnl_route_nh_get_gateway(nexthop)))
        {
            char gw_ip[MAX_ADDR_SIZE + 1] = {0};
            nl_addr2str(addr, gw_ip, MAX_ADDR_SIZE);
            gw_list += gw_ip;

            /* LWTUNNEL_ENCAP_MPLS RTA_DST is MPLS NH label stack for IP routes only */
            if ((addr = rtnl_route_nh_get_encap_mpls_dst(nexthop)))
            {
                char labelstack[MAX_ADDR_SIZE + 1] = {0};
                nl_addr2str(addr, labelstack, MAX_ADDR_SIZE);
                mpls_list += string("push");
                mpls_list += labelstack;
                mpls_found = true;
            }
            /* Filler for proper parsing in routeorch */
            else
            {
                mpls_list += string("na");
            }
        }
        /* RTA_VIA is NH gateway info for MPLS routes only */
        else if ((addr = rtnl_route_nh_get_via(nexthop)))
        {
            char gw_ip[MAX_ADDR_SIZE + 1] = {0};
            nl_addr2str(addr, gw_ip, MAX_ADDR_SIZE);
            gw_list += gw_ip;

            /* RTA_NEWDST is MPLS NH label stack for MPLS routes only */
            if ((addr = rtnl_route_nh_get_newdst(nexthop)))
            {
                char labelstack[MAX_ADDR_SIZE + 1] = {0};
                nl_addr2str(addr, labelstack, MAX_ADDR_SIZE);
                mpls_list += string("swap");
                mpls_list += labelstack;
                mpls_found = true;
            }
            /* Filler for proper parsing in routeorch */
            else
            {
                mpls_list += string("na");
            }
        }
        else
        {
            if (rtnl_route_get_family(route_obj) == AF_INET6)
            {
                gw_list += "::";
            }
            /* for MPLS route, use IPv4 as default gateway. */
            else
            {
                gw_list += "0.0.0.0";
            }
            mpls_list += string("na");
        }

        /* Get the ID of next hop interface */
        unsigned if_index = rtnl_route_nh_get_ifindex(nexthop);
        char if_name[IFNAMSIZ] = "0";
        if (getIfName(if_index, if_name, IFNAMSIZ))
        {
            intf_list += if_name;
        }
        /* If we cannot get the interface name */
        else
        {
            intf_list += "unknown";
        }

        if (i + 1 < rtnl_route_get_nnexthops(route_obj))
        {
            gw_list += NHG_DELIMITER;
            mpls_list += NHG_DELIMITER;
            intf_list += NHG_DELIMITER;
        }
    }

    if (!mpls_found)
    {
        mpls_list.clear();
    }
}

/*
 * Get next hop gateway IP addresses
 * @arg route_obj     route object
 *
 * Return concatenation of IP addresses: gw0 + "," + gw1 + .... + "," + gwN
 */
string RouteSync::getNextHopGw(struct rtnl_route *route_obj)
{
    string result = "";

    for (int i = 0; i < rtnl_route_get_nnexthops(route_obj); i++)
    {
        struct rtnl_nexthop *nexthop = rtnl_route_nexthop_n(route_obj, i);
        struct nl_addr *addr = rtnl_route_nh_get_gateway(nexthop);

        /* Next hop gateway is not empty */
        if (addr)
        {
            char gw_ip[MAX_ADDR_SIZE + 1] = {0};
            nl_addr2str(addr, gw_ip, MAX_ADDR_SIZE);
            result += gw_ip;
        }
        else
        {
            if (rtnl_route_get_family(route_obj) == AF_INET)
            {
                result += "0.0.0.0";
            }
            else
            {
                result += "::";
            }
        }

        if (i + 1 < rtnl_route_get_nnexthops(route_obj))
        {
            result += NHG_DELIMITER;
        }
    }

    return result;
}

/*
 * Get next hop interface names
 * @arg route_obj     route object
 *
 * Return concatenation of interface names: if0 + "," + if1 + .... + "," + ifN
 */
string RouteSync::getNextHopIf(struct rtnl_route *route_obj)
{
    string result = "";

    for (int i = 0; i < rtnl_route_get_nnexthops(route_obj); i++)
    {
        struct rtnl_nexthop *nexthop = rtnl_route_nexthop_n(route_obj, i);
        /* Get the ID of next hop interface */
        unsigned if_index = rtnl_route_nh_get_ifindex(nexthop);
        char if_name[IFNAMSIZ] = "0";

        /* If we cannot get the interface name */
        if (!getIfName(if_index, if_name, IFNAMSIZ))
        {
            strcpy(if_name, "unknown");
        }

        result += if_name;

        if (i + 1 < rtnl_route_get_nnexthops(route_obj))
        {
            result += NHG_DELIMITER;
        }
    }

    return result;
}

/*
 * Get next hop weights
 * @arg route_obj     route object
 *
 * Return concatenation of interface names: wt0 + "," + wt1 + .... + "," + wtN
 */
string RouteSync::getNextHopWt(struct rtnl_route *route_obj)
{
    string result = "";

    for (int i = 0; i < rtnl_route_get_nnexthops(route_obj); i++)
    {
        struct rtnl_nexthop *nexthop = rtnl_route_nexthop_n(route_obj, i);
        /* Get the weight of next hop */
        uint8_t weight = rtnl_route_nh_get_weight(nexthop);
        if (weight == 0)
        {
            SWSS_LOG_INFO("Using default weight of 1 for nexthop");
            weight = 1; // default weight is 1
        }
        result += to_string(weight);

        if (i + 1 < rtnl_route_get_nnexthops(route_obj))
        {
            result += string(",");
        }
    }

    return result;
}

bool RouteSync::sendOffloadReply(struct nlmsghdr* hdr)
{
    SWSS_LOG_ENTER();

    if (hdr->nlmsg_type != RTM_NEWROUTE)
    {
        return false;
    }

    // Add request flag (required by zebra)
    hdr->nlmsg_flags |= NLM_F_REQUEST;

    rtmsg *rtm = static_cast<rtmsg*>(NLMSG_DATA(hdr));

    // Add offload flag
    rtm->rtm_flags |= RTM_F_OFFLOAD;

    if (!m_fpmInterface)
    {
        SWSS_LOG_ERROR("Cannot send offload reply to zebra: FPM is disconnected");
        return false;
    }

    // Send to zebra
    if (!m_fpmInterface->send(hdr))
    {
        SWSS_LOG_ERROR("Failed to send reply to zebra");
        return false;
    }

    return true;
}

bool RouteSync::sendOffloadReply(struct rtnl_route* route_obj)
{
    SWSS_LOG_ENTER();
    int ret = 0;

    nl_msg* msg{};
    ret = rtnl_route_build_add_request(route_obj, NLM_F_CREATE, &msg);

    if (ret !=0)
    {
        SWSS_LOG_ERROR("Route build add returned %d", ret);
        return false;
    }
    auto nlMsg = makeUniqueWithDestructor(msg, nlmsg_free);

    if (nlMsg.get() == NULL)
    {
        SWSS_LOG_ERROR("Error in allocation for sending offload reply");
        return false;
    }
    return sendOffloadReply(nlmsg_hdr(nlMsg.get()));
}

void RouteSync::setSuppressionEnabled(bool enabled)
{
    SWSS_LOG_ENTER();

    m_isSuppressionEnabled = enabled;

    SWSS_LOG_NOTICE("Pending routes suppression is %s", (m_isSuppressionEnabled ? "enabled": "disabled"));
}

void RouteSync::onRouteResponse(const std::string& key, const std::vector<FieldValueTuple>& fieldValues)
{
    IpPrefix prefix;
    std::string vrfName;
    std::string protocol;

    bool isSetOperation{false};
    bool isSuccessReply{false};

    if (!isSuppressionEnabled())
    {
        return;
    }

    auto colon = key.find(':');
    if (colon != std::string::npos && key.substr(0, colon).find(VRF_PREFIX) != std::string::npos)
    {
        vrfName = key.substr(0, colon);
        prefix = IpPrefix{key.substr(colon + 1)};
    }
    else
    {
        prefix = IpPrefix{key};
    }

    for (const auto& fieldValue: fieldValues)
    {
        std::string field = fvField(fieldValue);
        std::string value = fvValue(fieldValue);

        if (field == "err_str")
        {
            isSuccessReply = (value == "SWSS_RC_SUCCESS");
        }
        else if (field == "protocol")
        {
            // If field "protocol" is present in the field values then
            // it is a SET operation. This field is absent only if we are
            // processing DEL operation.
            isSetOperation = true;
            protocol = value;
        }
    }

    if (!isSetOperation)
    {
        SWSS_LOG_DEBUG("Received response for prefix %s(%s) deletion, ignoring ",
            prefix.to_string().c_str(), vrfName.c_str());
        return;
    }

    if (!isSuccessReply)
    {
        SWSS_LOG_INFO("Received failure response for prefix %s(%s)",
            prefix.to_string().c_str(), vrfName.c_str());
        return;
    }

    // When a route is programmed without FRR knowledge protocol will be empty.
    if (protocol.empty())
    {
        SWSS_LOG_NOTICE("Received response for prefix %s(%s) without protol, ignoring ",
            prefix.to_string().c_str(), vrfName.c_str());
        return;
    }

    auto routeObject = makeUniqueWithDestructor(rtnl_route_alloc(), rtnl_route_put);
    auto dstAddr = makeNlAddr(prefix);

    rtnl_route_set_dst(routeObject.get(), dstAddr.get());

    auto proto = rtnl_route_str2proto(protocol.c_str());
    if (proto < 0)
    {
        proto = swss::to_uint<uint8_t>(protocol);
    }

    rtnl_route_set_protocol(routeObject.get(), static_cast<uint8_t>(proto));
    rtnl_route_set_family(routeObject.get(), prefix.isV4() ? AF_INET : AF_INET6);

    unsigned int vrfIfIndex = 0;
    if (!vrfName.empty())
    {
        auto* link = getLinkByName(vrfName.c_str());
        if (!link)
        {
            SWSS_LOG_DEBUG("Failed to find VRF when constructing response message for prefix %s(%s). "
                "This message is probably outdated", prefix.to_string().c_str(),
                vrfName.c_str());
            return;
        }
        vrfIfIndex = rtnl_link_get_ifindex(link);
    }

    rtnl_route_set_table(routeObject.get(), vrfIfIndex);

    if (!sendOffloadReply(routeObject.get()))
    {
        SWSS_LOG_ERROR("Failed to send RTM_NEWROUTE message to zebra on prefix %s(%s)",
            prefix.to_string().c_str(), vrfName.c_str());
        return;
    }

    SWSS_LOG_INFO("Sent response to zebra for prefix %s(%s)",
        prefix.to_string().c_str(), vrfName.c_str());
}

void RouteSync::sendOffloadReply(DBConnector& db, const std::string& tableName)
{
    SWSS_LOG_ENTER();

    Table routeTable{&db, tableName};

    std::vector<std::string> keys;
    routeTable.getKeys(keys);

    for (const auto& key: keys)
    {
        std::vector<FieldValueTuple> fieldValues;
        routeTable.get(key, fieldValues);
        fieldValues.emplace_back("err_str", "SWSS_RC_SUCCESS");

        onRouteResponse(key, fieldValues);
    }
}

void RouteSync::markRoutesOffloaded(swss::DBConnector& db)
{
    SWSS_LOG_ENTER();

    sendOffloadReply(db, APP_ROUTE_TABLE_NAME);
}

void RouteSync::onWarmStartEnd(DBConnector& applStateDb)
{
    SWSS_LOG_ENTER();

    if (isSuppressionEnabled())
    {
        markRoutesOffloaded(applStateDb);
    }

    if (m_warmStartHelper.inProgress())
    {
        // Reconcile writes the route tables directly on this thread; the
        // coalescer was retired when the warm-restart window opened.
        m_warmStartHelper.reconcile();
        SWSS_LOG_NOTICE("Warm-Restart reconciliation processed.");
    }
}

/*
 * Get nexthop group key as string
 * @arg id     next hop group id
 *
 * Return nexthop group key
 */
const string RouteSync::getNextHopGroupKeyAsString(uint32_t id) const
{
    return to_string(id);
}

/*
 * update the nexthop group entry
 * @arg nh_id     nexthop group id
 *
 */
void RouteSync::installNextHopGroup(uint32_t nh_id)
{
    auto git = m_nh_groups.find(nh_id);
    if(git == m_nh_groups.end())
    {
        SWSS_LOG_ERROR("Nexthop not found: %d", nh_id);
        return;
    }

    NextHopGroup& nhg = git->second;

    if(nhg.installed)
    {
        //Nexthop group already installed
        return;
    }
    nhg.installed = true;
    updateNextHopGroupDb(nhg);
}

/*
 * delete the nexthop group entry
 * @arg nh_id     nexthop group id
 *
 */
void RouteSync::deleteNextHopGroup(uint32_t nh_id)
{
    auto git = m_nh_groups.find(nh_id);
    if(git == m_nh_groups.end())
    {
        SWSS_LOG_ERROR("Nexthop not found: %d", nh_id);
        return;
    }

    NextHopGroup& nhg = git->second;

    if(nhg.installed)
    {
        string key = getNextHopGroupKeyAsString(nh_id);
        SWSS_LOG_DEBUG("NextHopGroup table del: key [%s]", key.c_str());
        m_nexthop_groupTable.del(key);
    }
    m_nh_groups.erase(git);
}

void RouteSync::deletePicContextGroup(uint32_t nh_id)
{
    auto git = m_nh_groups.find(nh_id);
    if(git == m_nh_groups.end())
    {
        SWSS_LOG_INFO("Nexthop not found: %d", nh_id);
        return;
    }

    NextHopGroup& nhg = git->second;

    if(nhg.installed)
    {
        string key = getNextHopGroupKeyAsString(nh_id);
        m_pic_context_groupTable.del(key.c_str());
        SWSS_LOG_DEBUG("NextHopGroup table del: key [%s]", key.c_str());
    }
    m_nh_groups.erase(git);
}

/*
 * update the nexthop group table in database
 * @arg nhg     the nexthop group
 *
 */
void RouteSync::updateNextHopGroupDb(const NextHopGroup& nhg)
{
    string nexthops;
    string ifnames;
    string weights;
    string key = getNextHopGroupKeyAsString(nhg.id);
    getNextHopGroupFields(nhg, nexthops, ifnames, weights);

    SWSS_LOG_INFO("NextHopGroup table set: key [%s] nexthop[%s] ifname[%s] weight[%s]",
                  key.c_str(), nexthops.c_str(), ifnames.c_str(),
                  weights.empty() ? "NONE": weights.c_str());

    NextHopGroupTableFieldValueTupleWrapper fvw{std::move(key), isNbZmqEnabled()};
    fvw.nexthop = std::move(nexthops);
    fvw.ifname = std::move(ifnames);
    if(!weights.empty())
    {
        fvw.weight = std::move(weights);
    }
    setTable(fvw, m_nexthop_groupTable);
}

void RouteSync::updatePicContextGroupDb(const NextHopGroup& nhg)
{
    vector<FieldValueTuple> fvVector;
    struct NextHopField nhField;
    string key = getNextHopGroupKeyAsString(nhg.id);
    getPicContextGroupFields(nhg, nhField);

    FieldValueTuple nh("nexthop", nhField.nexthops.c_str());
    FieldValueTuple ifname("ifname", nhField.ifnames.c_str());
    FieldValueTuple vpn_sid("vpn_sid", nhField.vpn_sid.c_str());
    FieldValueTuple seg_srcs("seg_src", nhField.seg_srcs.c_str());
    FieldValueTuple wg("weight", nhField.weights.c_str());
    fvVector.push_back(nh);
    fvVector.push_back(ifname);
    fvVector.push_back(vpn_sid);
    fvVector.push_back(seg_srcs);
    fvVector.push_back(wg);

    //TODO: Take care of warm reboot
    m_pic_context_groupTable.set(key.c_str(), fvVector);
}


/*
 * generate the database fields.
 * @arg nhg     the nexthop group
 *
 */
void RouteSync::getNextHopGroupFields(const NextHopGroup& nhg, string& nexthops, string& ifnames, string& weights, uint8_t af /*= AF_INET*/)
{
    if(nhg.group.size() == 0)
    {
        if(!nhg.nexthop.empty())
        {
            nexthops = nhg.nexthop;
        }
        else
        {
            nexthops = af == AF_INET ? "0.0.0.0" : "::";
        }
        ifnames = nhg.intf;
    }
    else
    {
        int i = 0;
        for(const auto& nh : nhg.group)
        {
            uint32_t id = nh.first;
            auto itr = m_nh_groups.find(id);
            if(itr == m_nh_groups.end())
            {
                SWSS_LOG_ERROR("NextHop group is incomplete: %d", nhg.id);
                return;
            }

            NextHopGroup& nhgr = itr->second;
            string weight = to_string(nh.second);
            if(i)
            {
                nexthops += NHG_DELIMITER;
                ifnames += NHG_DELIMITER;
                weights += NHG_DELIMITER;
            }
            nexthops += nhgr.nexthop.empty() ? (af == AF_INET ? "0.0.0.0" : "::") : nhgr.nexthop;
            ifnames += nhgr.intf;
            weights += weight;
            ++i;
        }
    }
}


/*
 * generate the database fields.
 * @arg pic context
 *
 */
void RouteSync::getPicContextGroupFields(const NextHopGroup& nhg, struct NextHopField& nhField, uint8_t af /*= AF_INET*/)
{
    if(nhg.group.size() == 0)
    {
        if(!nhg.nexthop.empty())
        {
            nhField.nexthops = nhg.nexthop;
        }
        else
        {
            nhField.nexthops = af == AF_INET ? "0.0.0.0" : "::";
        }
        nhField.ifnames = nhg.intf;
        nhField.vni_label += nhg.vni_label.empty() ? ("") : nhg.vni_label;
        nhField.vpn_sid += nhg.vpn_sid.empty() ? ("") : nhg.vpn_sid;
        nhField.seg_srcs += nhg.seg_src.empty() ? ("") : nhg.seg_src;
    }
    else
    {
        int i = 0;
        for(const auto &nh : nhg.group)
        {
            uint32_t id = nh.first;
            auto itr = m_nh_groups.find(id);
            if(itr == m_nh_groups.end())
            {
                SWSS_LOG_INFO("NextHop group is incomplete: %d", nhg.id);
                return;
            }

            NextHopGroup& nhgr = itr->second;
            string weight = to_string(nh.second);
            if(i)
            {
                nhField.nexthops += NHG_DELIMITER;
                nhField.ifnames += NHG_DELIMITER;
                nhField.vni_label += NHG_DELIMITER;
                nhField.vpn_sid += NHG_DELIMITER;
                nhField.weights += NHG_DELIMITER;
                nhField.seg_srcs += NHG_DELIMITER;
            }
            nhField.nexthops += nhgr.nexthop.empty() ? (af == AF_INET ? "0.0.0.0" : "::") : nhgr.nexthop;
            nhField.ifnames += nhgr.intf.empty() ? ("") : nhgr.intf;
            nhField.vni_label += nhgr.vni_label.empty() ? ("") : nhgr.vni_label;
            nhField.vpn_sid += nhgr.vpn_sid.empty() ? ("") : nhgr.vpn_sid;
            nhField.weights += weight;
            nhField.seg_srcs += nhgr.seg_src.empty() ? ("") : nhgr.seg_src;
            ++i;
        }
    }
}
