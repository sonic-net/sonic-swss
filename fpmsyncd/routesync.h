#ifndef __ROUTESYNC__
#define __ROUTESYNC__

#include "dbconnector.h"
#include "producerstatetable.h"
#include "zmqclient.h"
#include "zmqproducerstatetable.h"
#include "netmsg.h"
#include "linkcache.h"
#include "fpminterface.h"
#include "warmRestartHelper.h"
#include "fpmsyncd/routesendcoalescer.h"
#include <string.h>
#include <bits/stdc++.h>
#include <linux/version.h>
#include <linux/seg6.h>

#include <netlink/route/route.h>

// Add RTM_F_OFFLOAD define if it is not there.
// Debian buster does not provide one but it is neccessary for compilation.
#ifndef RTM_F_OFFLOAD
#define RTM_F_OFFLOAD 0x4000 /* route is offloaded */
#endif

using namespace std;

/* Parse the Raw netlink msg */
extern void netlink_parse_rtattr(struct rtattr **tb, int max, struct rtattr *rta,
                                                int len);
extern void netlink_parse_rtattr_nested(struct rtattr **tb, int max, const struct rtattr *rta);

namespace swss {

struct NextHopGroup {
    uint32_t id;
    vector<pair<uint32_t,uint8_t>> group;
    string nexthop;
    string intf;
    bool installed;
    string vni_label;
    string vpn_sid;
    string seg_src;
    NextHopGroup(uint32_t id, const string& nexthop, const string& interface) : installed(false), id(id), nexthop(nexthop), intf(interface) {};
    NextHopGroup(uint32_t id, const vector<pair<uint32_t,uint8_t>>& group) : installed(false), id(id), group(group) {};
    NextHopGroup(uint32_t id, const string& nexthop, const string& interface,
        const string& vpnsid, const string& segsrc) : installed(false), id(id), nexthop(nexthop), intf(interface), vpn_sid(vpnsid), seg_src(segsrc) {};
};


struct seg6_iptunnel_encap_pri {
    int mode;
    char segment_name[64];
    struct in6_addr src;
    struct ipv6_sr_hdr srh[0];
};

/* Path to protocol name database provided by iproute2 */
constexpr auto DefaultRtProtoPath = "/usr/share/iproute2/rt_protos";

constexpr auto OverrideRtProtoPath = "/etc/iproute2/rt_protos";

class FieldValueTupleWrapperBase {
    public:
    FieldValueTupleWrapperBase(const string & _key, bool _nbZmqEnabled)
        : key(_key), nbZmqEnabled(_nbZmqEnabled) {}
    FieldValueTupleWrapperBase(const string && _key, bool _nbZmqEnabled)
        : key(std::move(_key)), nbZmqEnabled(_nbZmqEnabled) {}
    virtual ~FieldValueTupleWrapperBase() = default;

    virtual vector<FieldValueTuple> fieldValueTupleVector() = 0;

    vector<KeyOpFieldsValuesTuple> KeyOpFieldsValuesTupleVector() {
        // The non-ZMQ version of the code calls the batched version of set() for the table.
        // The reason for the DEL followed by a SET is that redis only overwrites
        // hashset fields that are explicitly set against a given key. It does leaves
        // previously set fields as is. If a route changes in such a way that earlier
        // fields are not valid any more (Ex: from using nexthop to nexthop-group),
        // then we would like to atomically cleanup earlier fields and set the new
        // fields in the hash-set in redis.
        vector<KeyOpFieldsValuesTuple> kfvVector;
        if(!nbZmqEnabled) {
            kfvVector.push_back(KeyOpFieldsValuesTuple {key.c_str(), "DEL", {}});
        }
        auto fvVector = fieldValueTupleVector();
        kfvVector.push_back(KeyOpFieldsValuesTuple {key.c_str(), "SET", fvVector});
        return kfvVector;
    }

    // For DEL-only operations with warm restart support
    KeyOpFieldsValuesTuple KeyOpFieldsValuesTupleVectorForDel() {
        return KeyOpFieldsValuesTuple {key.c_str(), "DEL", {}};
    }

    string key = string();

    protected:
    bool nbZmqEnabled = false;

};

class RouteTableFieldValueTupleWrapper : public FieldValueTupleWrapperBase {
    public:
    RouteTableFieldValueTupleWrapper(const string & _key, string && _protocol, bool _nbZmqEnabled, bool _includeEmptyFields = false) :
          FieldValueTupleWrapperBase(_key, _nbZmqEnabled), protocol(std::move(_protocol)), includeEmptyFields(_includeEmptyFields) {}
    RouteTableFieldValueTupleWrapper(const string && _key, string && _protocol, bool _nbZmqEnabled, bool _includeEmptyFields = false) :
          FieldValueTupleWrapperBase(std::move(_key), _nbZmqEnabled), protocol(std::move(_protocol)), includeEmptyFields(_includeEmptyFields) {}

    vector<FieldValueTuple> fieldValueTupleVector() override;

    string protocol = string();
    string blackhole = string("false");
    string nexthop = string();
    string ifname = string();
    string nexthop_group = string();
    string mpls_nh = string();
    string weight = string();
    string vni_label = string();
    string router_mac = string();
    string segment = string();
    string seg_src = string();
    string fallback_to_default_route = string("false");
    string primary_nh_count = string();
    bool includeEmptyFields = false;
};

class LabelRouteTableFieldValueTupleWrapper : public FieldValueTupleWrapperBase {
    public:
    LabelRouteTableFieldValueTupleWrapper(const string & _key, string && _protocol, bool _nbZmqEnabled, bool _includeEmptyFields = false) :
        FieldValueTupleWrapperBase(_key, _nbZmqEnabled),
        protocol(std::move(_protocol)),
        includeEmptyFields(_includeEmptyFields) {}
    LabelRouteTableFieldValueTupleWrapper(const string && _key, string && _protocol, bool _nbZmqEnabled, bool _includeEmptyFields = false) :
        FieldValueTupleWrapperBase(std::move(_key), _nbZmqEnabled),
        protocol(std::move(_protocol)),
        includeEmptyFields(_includeEmptyFields) {}

    vector<FieldValueTuple> fieldValueTupleVector() override;

    string protocol = string();
    string blackhole = string("false");
    string nexthop = string();
    string ifname = string();
    string mpls_nh = string();
    string mpls_pop = string();
    bool includeEmptyFields = false;
};

class VnetRouteTableFieldValueTupleWrapper : public FieldValueTupleWrapperBase {
    public:
    VnetRouteTableFieldValueTupleWrapper(const string & _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(_key, _nbZmqEnabled) {}
    VnetRouteTableFieldValueTupleWrapper(const string && _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(std::move(_key), _nbZmqEnabled) {}

    vector<FieldValueTuple> fieldValueTupleVector() override;

    string nexthop = string();
    string ifname = string();
};

class VnetTunnelTableFieldValueTupleWrapper : public FieldValueTupleWrapperBase {
    public:
    VnetTunnelTableFieldValueTupleWrapper(const string & _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(_key, _nbZmqEnabled) {}
    VnetTunnelTableFieldValueTupleWrapper(const string && _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(std::move(_key), _nbZmqEnabled) {}

    vector<FieldValueTuple> fieldValueTupleVector() override;

    string endpoint = string();
};

class NextHopGroupTableFieldValueTupleWrapper : public FieldValueTupleWrapperBase {
    public:
    NextHopGroupTableFieldValueTupleWrapper(const string & _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(_key, _nbZmqEnabled) {}
    NextHopGroupTableFieldValueTupleWrapper(const string && _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(std::move(_key), _nbZmqEnabled) {}

    vector<FieldValueTuple> fieldValueTupleVector() override;

    string nexthop = string();
    string ifname = string();
    string weight = string();
};

class Srv6MySidTableFieldValueTupleWrapper : public FieldValueTupleWrapperBase {
    public:
    Srv6MySidTableFieldValueTupleWrapper(const string & _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(_key, _nbZmqEnabled) {}
    Srv6MySidTableFieldValueTupleWrapper(const string && _key, bool _nbZmqEnabled)
       : FieldValueTupleWrapperBase(std::move(_key), _nbZmqEnabled) {}

    vector<FieldValueTuple> fieldValueTupleVector() override;

    string action = string();
    string vrf = string();
    string adj = string();
};

class Srv6SidListTableFieldValueTupleWrapper : public FieldValueTupleWrapperBase {
    public:
    Srv6SidListTableFieldValueTupleWrapper(const string & _key, bool _nbZmqEnabled)
        : FieldValueTupleWrapperBase(_key, _nbZmqEnabled) {}
    Srv6SidListTableFieldValueTupleWrapper(const string && _key, bool _nbZmqEnabled)
       : FieldValueTupleWrapperBase(std::move(_key), _nbZmqEnabled) {}

    vector<FieldValueTuple> fieldValueTupleVector() override;

    string path = string();
};

class MacSync;

class RouteSync : public NetMsg
{
public:
    enum { MAX_ADDR_SIZE = 64 };

    virtual ~RouteSync();

    RouteSync(RedisPipeline *pipeline);

    virtual void onMsg(int nlmsg_type, struct nl_object *obj);

    virtual void onMsgRaw(struct nlmsghdr *obj);

    void setMacSync(MacSync *macsync)
    {
        m_macsync = macsync;
    }

    void setSuppressionEnabled(bool enabled);

    /*
     * BGP PIC backup nexthops travel as the SONiC-private FPM_RTA_BACKUP_NH
     * top-level attribute. libnl's rtnl_route parser doesn't know the
     * attribute number (it's above RTA_MAX), so FpmLink hands the raw
     * nlmsghdr to setPendingBackupNexthopsFromRawMsg() before dispatching
     * the libnl-converted message; getNextHopList()/getNextHopWt() then
     * append the parsed backups onto the same comma-separated lists they
     * already build for primaries, with primary_nh_count marking the
     * boundary. The pending state is overwritten on each call, so it always
     * scopes to the in-flight message.
     *
     * Each backup carries gateway, ifindex and weight. An SRv6 backup also
     * carries its SID and encap source, in the same encap block an SRv6
     * steer route uses; MPLS labels aren't carried by the encoder.
     */
    struct BackupNexthop
    {
        std::string gw;     // formatted gateway (e.g. "10.0.0.99" or "::")
        int if_index{0};
        uint8_t weight{1};
        std::string vpn_sid;    // SRv6 SID; empty for a plain IP backup
        std::string seg_src;    // SRv6 encap source; empty if not sent
    };
    void setPendingBackupNexthopsFromRawMsg(struct nlmsghdr *h);

    bool isSuppressionEnabled() const
    {
        return m_isSuppressionEnabled;
    }

    /* Helper method to set route table with warm restart support */
    void setRouteWithWarmRestart(
        FieldValueTupleWrapperBase & fvw,
        ProducerStateTable & table);

    void setTableWithWarmRestart(
        FieldValueTupleWrapperBase &fvw,
        ProducerStateTable &table,
        const std::string &tableName);

    void setTable(
        FieldValueTupleWrapperBase & fvw,
        ProducerStateTable & table);

    // Generic method for DEL operations with warm restart support
    void delWithWarmRestart(
        FieldValueTupleWrapperBase && fvw,
        ProducerStateTable & table);

    void delTableWithWarmRestart(
        FieldValueTupleWrapperBase &&fvw,
        ProducerStateTable &table,
        const std::string &tableName);

    void onRouteResponse(const std::string& key, const std::vector<FieldValueTuple>& fieldValues);

    void onWarmStartEnd(swss::DBConnector& applStateDb);

    /* Mark all routes from DB with offloaded flag */
    void markRoutesOffloaded(swss::DBConnector& db);

    void onFpmConnected(FpmInterface& fpm)
    {
        if (!m_fpmInterface) {
            m_fpmInterface = &fpm;
        }
    }

    void onFpmDisconnected()
    {
        m_fpmInterface = nullptr;
    }

    WarmStartHelper& getWarmStartHelper()
    {
        return m_warmStartHelper;
    }

    /* Launch the coalescing send thread. Idempotent; no-op without ZMQ. */
    void startRouteCoalescer();

    /* Drain and retire the coalescing send thread, handing the route tables to
     * warm-restart reconcile for the rest of the process. */
    void retireRouteCoalescer();

private:
    /* ZMQ client */
    shared_ptr<ZmqClient> m_zmqClient;
    /* regular route table */
    shared_ptr<ProducerStateTable> m_routeTable;
    /* label route table */
    shared_ptr<ProducerStateTable> m_label_routeTable;
    /* STATE_DB handle for route-send telemetry (owned; only used when ZMQ enabled) */
    shared_ptr<DBConnector> m_stateDb;
    /* Coalescing map + dedicated send thread for the ZMQ route path.
     * Non-null only when ZMQ is enabled. Declared after the tables, the ZMQ
     * client and the STATE_DB handle it borrows raw pointers to, so it is
     * destroyed first and its send thread joined while those are still alive. */
    shared_ptr<RouteSendCoalescer> m_routeCoalescer;
    /* vnet route table */
    ProducerStateTable  m_vnet_routeTable;
    /* vnet vxlan tunnel table */  
    ProducerStateTable  m_vnet_tunnelTable;
    /* EVPN Split Horizon Table */
    ProducerStateTable  m_evpn_shlTable;
    /* EVPN DF Table (Designated Forwarder) */
    ProducerStateTable  m_evpn_dfTable;
    /* EVPN ES Backup NextHopGroup Table */
    ProducerStateTable  m_evpn_esBackupNhgTable;
    /* srv6 mySid table */
    ProducerStateTable m_srv6MySidTable; 
    /* srv6 sid list table */
    ProducerStateTable m_srv6SidListTable; 
    struct nl_cache    *m_link_cache;
    struct nl_sock     *m_nl_sock;
    /* nexthop group table */
    ProducerStateTable  m_nexthop_groupTable;
    ProducerStateTable  m_pic_context_groupTable;
    map<uint32_t,NextHopGroup> m_nh_groups;
    uint32_t route_tag_not_to_appdb;
    uint32_t route_tag_fallback_to_default_route;

    /* SID list to refcount */
    map<string, uint32_t> m_srv6_sidlist_refcnt;
    /* Route key to the SRV6_SID_LIST_TABLE keys its SRv6 backups hold */
    map<string, vector<string>> m_routeBackupSidLists;

    WarmStartHelper  m_warmStartHelper;

    bool                m_isSuppressionEnabled{false};

    /* Backup nexthops parsed from the in-flight message's FPM_RTA_BACKUP_NH;
     * see setPendingBackupNexthopsFromRawMsg(). Written by FpmLink and read
     * by getNextHopList()/getNextHopWt() in the same dispatch path on
     * fpmsyncd's single thread, so no synchronization is needed. */
    std::vector<BackupNexthop> m_pendingBackupNexthops;
    FpmInterface*       m_fpmInterface {nullptr};

    MacSync*            m_macsync {nullptr};

    /* Handle regular route (include VRF route) */
    void onRouteMsg(int nlmsg_type, struct nl_object *obj, char *vrf);

    /* Handle label route */
    void onLabelRouteMsg(int nlmsg_type, struct nl_object *obj);

    void parseEncap(struct rtattr *tb, uint32_t &encap_value, string &rmac);

    void parseEncapSrv6SteerRoute(struct rtattr *tb, string &vpn_sid, string &src_addr);
    /* Take or drop a reference on an SRV6_SID_LIST_TABLE entry; the entry
     * is written on the first reference and removed with the last one. */
    void addSrv6SidListRef(const string &sidListKey);
    void delSrv6SidListRef(const string &sidListKey);
    /* Record the SID lists a route's SRv6 backups hold, dropping the ones
     * it held before; an empty list releases them all. */
    void setRouteBackupSidLists(const string &routeKey, vector<string> sidListKeys);
    /* Build segment/seg_src for a route whose backups include SRv6 ones */
    void getBackupSegmentLists(int primary_count, string &segment,
                               string &seg_src, vector<string> &sidLists);
    bool parseEncapSrv6VpnRoute(struct rtattr *tb, uint32_t &pic_id, uint32_t &nhg_id);

    bool parseSrv6MySid(struct rtattr *tb[], string &block_len,
                           string &node_len, string &func_len,
                           string &arg_len, string &action, string &vrf,
                           string &adj, string &intf);

    bool parseSrv6MySidFormat(struct rtattr *tb, string &block_len,
                                 string &node_len, string &func_len,
                                 string &arg_len);

    void parseRtAttrNested(struct rtattr **tb, int max,
                 struct rtattr *rta);

    char *prefixMac2Str(char *mac, char *buf, int size);


    /* Handle prefix route */
    void onEvpnRouteMsg(struct nlmsghdr *h, int len);
    void onEvpnShlMsg(struct nlmsghdr *h, int len);
    void onEvpnDfMsg(struct nlmsghdr *h, int len);
    void onEvpnEsBackupNhgMsg(struct nlmsghdr *h, int len);
    void onTcFilterMsg(struct nlmsghdr *h, int len);

    /* Handle routes containing an SRv6 nexthop */
    void onSrv6SteerRouteMsg(struct nlmsghdr *h, int len);

    /* Handle SRv6 MySID */
    void onSrv6MySidMsg(struct nlmsghdr *h, int len);

    /* Handle vpn route */
    void onSrv6VpnRouteMsg(struct nlmsghdr *h, int len);

    /* Handle vnet route */
    void onVnetRouteMsg(int nlmsg_type, struct nl_object *obj, string vnet);

    /* Get interface name based on interface index */
    virtual bool getIfName(int if_index, char *if_name, size_t name_len);

    /* Get interface if_index based on interface name */
    rtnl_link* getLinkByName(const char *name);

    void getEvpnNextHopSep(string& nexthops, string& vni_list,  
                       string& mac_list, string& intf_list);

    void getEvpnNextHopGwIf(char *gwaddr, int vni_value,
                          string& nexthops, string& vni_list,
                          string& mac_list, string& intf_list,
                          string rmac, string vlan_id);

    virtual bool getEvpnNextHop(struct nlmsghdr *h, int received_bytes, struct rtattr *tb[],
                        string& nexthops, string& vni_list, string& mac_list,
                        string& intf_list);

    bool getSrv6SteerRouteNextHop(struct nlmsghdr *h, int received_bytes,
                        struct rtattr *tb[], string &vpn_sid, string &src_addr);
    bool getSrv6VpnRouteNextHop(struct nlmsghdr *h, int received_bytes,
                               struct rtattr *tb[], uint32_t &pic_id,uint32_t &nhg_id);

    /* Get next hop list, returns the number of primary nexthops */
    int getNextHopList(struct rtnl_route *route_obj, string& gw_list,
                       string& mpls_list, string& intf_list);

    /* Get next hop gateway IP addresses */
    string getNextHopGw(struct rtnl_route *route_obj);

    /* Get next hop interfaces */
    string getNextHopIf(struct rtnl_route *route_obj);

    /* Get next hop weights*/
    string getNextHopWt(struct rtnl_route *route_obj);

    /* Sends FPM message with RTM_F_OFFLOAD flag set to zebra */
    bool sendOffloadReply(struct nlmsghdr* hdr);

    /* Sends FPM message with RTM_F_OFFLOAD flag set to zebra */
    bool sendOffloadReply(struct rtnl_route* route_obj);

    /* Sends FPM message with RTM_F_OFFLOAD flag set for all routes in the table */
    void sendOffloadReply(swss::DBConnector& db, const std::string& table);

    /* Get encap type */
    uint16_t getEncapType(struct nlmsghdr *h);

    const char *mySidAction2Str(uint32_t action);

    /* Handle Nexthop message */
    void onNextHopMsg(struct nlmsghdr *h, int len);
    void onPicContextMsg(struct nlmsghdr *h, int len);
    int parse_encap_seg6(const struct rtattr *tb, struct in6_addr *segs, struct in6_addr *src);
    /* Get next hop group key */
    const string getNextHopGroupKeyAsString(uint32_t id) const;
    void installNextHopGroup(uint32_t nh_id);
    void deleteNextHopGroup(uint32_t nh_id);
    void deletePicContextGroup(uint32_t nh_id);
    void updateNextHopGroupDb(const NextHopGroup& nhg);
    void updatePicContextGroupDb(const NextHopGroup& nhg);
    void getNextHopGroupFields(const NextHopGroup& nhg, string& nexthops, string& ifnames, string& weights, uint8_t af = AF_INET);
    void getPicContextGroupFields(const NextHopGroup& nhg, struct NextHopField& nhField, uint8_t af = AF_INET);
    bool isNbZmqEnabled() const
    {
        return m_zmqClient != nullptr;
    }

    /* Map a ZMQ route table reference to the coalescer TableId. Returns false if
     * the table is not one of the two ZMQ-backed route tables. */
    bool zmqTableId(const ProducerStateTable & table, RouteSendCoalescer::TableId & id) const;

    /* True when the steady-state write should funnel through the coalescing
     * send thread. */
    bool coalescerActive() const;

};
struct NextHopField {
    string nexthops;
    string ifnames;
    string vni_label;
    string vpn_sid;
    string mpls_nh;
    string weights;
    string seg_srcs;
};

}

#endif
