#ifndef __FDBSYNC__
#define __FDBSYNC__

#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <arpa/inet.h>
#include "dbconnector.h"
#include "producerstatetable.h"
#include "subscriberstatetable.h"
#include "table.h"
#include "netmsg.h"
#include "warmRestartAssist.h"
#include "lib/fdb_defs.h"

#ifndef CFG_FDB_SYNC_TABLE_NAME
// TODO: drop once sonic-net/sonic-buildimage#30365 is merged.
#define CFG_FDB_SYNC_TABLE_NAME "FDB_SYNC"
#endif

/* The mode fpmsyncd runs, which fdbsyncd follows. */
#ifndef STATE_FDB_SYNC_TABLE_NAME
#define STATE_FDB_SYNC_TABLE_NAME "FDB_SYNC"
#endif

/*
 * Default timer interval for fdbsyncd reconcillation
 */
#define DEFAULT_FDBSYNC_WARMSTART_TIMER 120

/*
 * This is the MAX time in seconds, fdbsyncd will wait after warm-reboot
 * for the interface entries to be recreated in kernel before attempting to
 * write the FDB data to kernel
 */
#define INTF_RESTORE_MAX_WAIT_TIME 180

struct nl_addr;

namespace swss {

enum FDB_OP_TYPE {
    FDB_OPER_ADD =1,
    FDB_OPER_DEL = 2,
};

enum FDB_TYPE {
    FDB_TYPE_STATIC = 1,
    FDB_TYPE_DYNAMIC = 2,
};

struct m_fdb_info
{
    std::string  mac;
    std::string  vid;           /*Store as Vlan<ID> */
    std::string  port_name;
    short type;                 /*dynamic or static*/
    short op_type;              /*add or del*/
};

class FdbSync : public NetMsg
{
public:
    enum { MAX_ADDR_SIZE = 64 };

    FdbSync(RedisPipeline *pipelineAppDB, DBConnector *stateDb, DBConnector *config_db);
    virtual ~FdbSync();

    virtual void onMsg(int nlmsg_type, struct nl_object *obj) override;
    virtual void onMsgRaw(struct nlmsghdr *) override;

    bool isIntfRestoreDone();

    void dumpBridgeFdb();

    void dumpL2Nhg();

    AppRestartAssist *getRestartAssist()
    {
        return m_AppRestartAssist;
    }

    SubscriberStateTable *getFdbStateTable()
    {
        return &m_fdbStateTable;
    }

    SubscriberStateTable *getMclagRemoteFdbStateTable()
    {
        return &m_mclagRemoteFdbStateTable;
    }

    SubscriberStateTable *getCfgEvpnNvoTable()
    {
        return &m_cfgEvpnNvoTable;
    }

    SubscriberStateTable *getStateFdbSyncTable()
    {
        return &m_stateFdbSyncTable;
    }

    SubscriberStateTable *getCfgVxlanMapTable() { return &m_cfgVxlanMapTable; }
    void processCfgVxlanMap();

    void processStateFdb();

    void processStateMclagRemoteFdb();

    bool processCfgEvpnNvo();

    void processStateFdbSync();

    /* True when fpmsyncd owns MAC synchronization over the FPM channel. */
    bool isFpmMacSync() const
    {
        return m_fpmMacSync;
    }

    /* Apply a mac_sync_mode change held during warm-restart reconciliation. */
    void applyPendingMacSyncMode();

    bool m_reconcileDone = false;

    bool m_isEvpnNvoExist = false;

private:
    void dumpBridgeFdb(struct nl_sock *sock);
    void dumpL2Nhg(struct nl_sock *sock);
    void trackKeptEntry(const std::string &tableName, const std::string &key,
                        const std::vector<FieldValueTuple> &fvVector);

    static bool parseFdbStateKey(
        const std::string &key,
        std::string &vlanName,
        std::string &macAddress
    );
    void processStateFdbEntry(
        const KeyOpFieldsValuesTuple &entry,
        bool remote
    );
    void readMacSyncMode();
    void processStateFdbSyncEntry(const KeyOpFieldsValuesTuple& entry);
    void setMacSyncMode(const std::string& mode);
    void adoptRemoteMacs();

    bool m_fpmMacSync = false;
    /* An L3EvpnMH device always syncs MACs over FPM, whatever FDB_SYNC says. */
    bool m_l3EvpnMh = false;
    bool m_macSyncModePending = false;
    std::string m_pendingMacSyncMode;

    RedisPipeline *m_appPipeline;
    ProducerStateTable m_fdbTable;
    Table m_fdbTableRead;
    Table m_fdbPendingRead;
    ProducerStateTable m_imetTable;
    ProducerStateTable m_l2NhgTable;
    SubscriberStateTable m_fdbStateTable;
    SubscriberStateTable m_mclagRemoteFdbStateTable;
    AppRestartAssist  *m_AppRestartAssist = nullptr;
    SubscriberStateTable m_cfgEvpnNvoTable;
    SubscriberStateTable m_stateFdbSyncTable;
    Table m_stateFdbSyncTableRead;
    Table m_cfgFdbSyncTableRead;
    Table m_cfgPortChannelRead, m_cfgVlanRead, m_cfgVlanMemberRead;
    Table m_fdbStateTableRead, m_mclagStateRead, m_cfgVxlanMapRead;
    SubscriberStateTable m_cfgVxlanMapTable;
    std::unordered_map<std::string, std::string> m_l2VniMaps;
    std::unordered_map<std::string, size_t> m_l2VniVlans;
    void processCfgVxlanMapEntry(const KeyOpFieldsValuesTuple &entry);

    struct KernelL3Link { std::string name, kind; int master; };
    enum class KernelL3Stage { Peer, Local };
    struct KernelL3Pin
    {
        int ifindex;
        int master;
        std::string port;
        KernelL3Stage stage;
    };
    std::unordered_map<int, KernelL3Link> m_kernelL3Links;
    std::unordered_map<std::string, KernelL3Pin> m_kernelL3Pins;
    // Current APP snapshot before our first queued warm SET for this key.
    std::unordered_map<std::string, std::vector<FieldValueTuple>> m_kernelL3WarmBaseline;
    bool validKernelL3Port(int ifindex, int master, const std::string &vlan);
    bool handleKernelL3Pin(struct nlmsghdr *h, struct rtattr **tb);
    bool restoreKernelL3Owner(const std::string &key, const KernelL3Pin &pin);
    void publishKernelL3Pin(const std::string &key, const KernelL3Pin &pin);
    void releaseKernelL3Pin(const std::string &key);

    Table m_stateVlanMemberTable;
    Table m_cfgVlanMemberTable;

    struct m_local_fdb_info
    {
        std::string port_name;
        short type;/*dynamic or static*/
    };
    std::unordered_map<std::string, m_local_fdb_info> m_fdb_mac;

    std::unordered_map<std::string, m_local_fdb_info> m_mclag_remote_fdb_mac;

    /* "port|vlan|type" flushed after the port left the VLAN, until a MAC is added there again or it rejoins */
    std::unordered_set<std::string> m_leftVlanFlushed;

    void macDelVxlanEntry(struct m_fdb_info *info);

    void macUpdateCache(struct m_fdb_info *info);

    bool macCheckSrcDB(struct m_fdb_info *info);
    bool macCheckMclagRemoteSrcDB(struct m_fdb_info *info);

    void updateLocalMac(struct m_fdb_info *info);
    bool flushLeftVlanMacs(const std::string &port_name, const std::string &vlan, short fdb_type);
    bool isKernelVlanMember(const std::string &port_name, const std::string &vlan);
    bool isLeftVlan(const std::string &port_name, const std::string &vlan_name);

    void updateAllLocalMac();

    void macRefreshStateDB(int vlan, std::string kmac);

    void updateMclagRemoteMac(struct m_fdb_info *info);

    void updateMclagRemoteMacPort(int ifindex, int vlan, std::string mac);

    void macUpdateMclagRemoteCache(struct m_fdb_info *info);

    bool checkImetExist(std::string key, uint32_t vni);

    bool checkDelImet(std::string key, uint32_t vni);

    struct m_mac_info
    {
        FdbDest nhtype;
        std::string type;
        unsigned int vni;
        std::string ifname;

        // Nexthop destination value - interpretation depends on nhtype:
        // - nhtype == VTEP: contains remote VTEP IP address
        // - nhtype == NEXTHOPGROUP: contains nexthop group ID
        // - nhtype == IFNAME: contains interface name
        std::string nexthop_value;
    };
    std::unordered_map<std::string, m_mac_info> m_mac;

    struct m_imet_info
    {
        unsigned int vni;
    };
    std::unordered_map<std::string, m_imet_info> m_imet_route;

    struct intf
    {
        std::string ifname;
        unsigned int vni;
    };
    std::unordered_map<int, intf> m_intf_info;

    void addLocalMac(std::string key, std::string op);
    void macAddVxlan(std::string key, struct nl_addr *vtep, std::string type, uint32_t vni, std::string intf_name, std::string nexthop_group, FdbDest dest_type);
    void macDelVxlan(std::string auxkey);
    void macDelVxlanDB(std::string key);
    void imetAddRoute(struct nl_addr *vtep, std::string ifname, uint32_t vni);
    void imetDelRoute(struct nl_addr *vtep, std::string ifname, uint32_t vni);
    void onMsgNbr(int nlmsg_type, struct nl_object *obj, struct nlmsghdr *h);
    void onMsgLink(int nlmsg_type, struct nl_object *obj);
    void onMsgNhg(struct nlmsghdr *msg);
    void clearL2Nhg();

    enum L2NhgType {
        L2_NHG_TYPE_VTEP,
        L2_NHG_TYPE_GROUP,
    };

    struct l2_nhg_info
    {
        L2NhgType type;
        std::string vtep_ip;                /* For VTEP type */
        std::vector<uint32_t> member_ids;   /* For GROUP type */
    };
    std::unordered_map<uint32_t, l2_nhg_info> m_l2NhgMap;
};

}

#endif

