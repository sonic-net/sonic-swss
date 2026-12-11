/* Quick hack to bring the latest header into fdbsyncd compilation */
#include "neighbour.h"

#include <string>
#include <sstream>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <cstring>
#include <netinet/in.h>
#include <linux/nexthop.h>
#include <netlink/route/link.h>
#include <netlink/route/neighbour.h>
#include <netlink/route/link/vxlan.h>
#include <netlink/msg.h>
#include <netlink/socket.h>
#include <arpa/inet.h>

#include "logger.h"
#include "dbconnector.h"
#include "producerstatetable.h"
#include "ipaddress.h"
#include "netmsg.h"
#include "netdispatcher.h"
#include "macaddress.h"
#include "exec.h"
#include "fdbsync.h"
#include "interface.h"
#include "warm_restart.h"
#include "errno.h"

#include <cctype>

using namespace std;
using namespace swss;

#define VXLAN_BR_IF_NAME_PREFIX    "Brvxlan"

namespace
{

bool parseVlanName(const string &name, unsigned int &vlan)
{
    if (name.size() <= 4 || name.compare(0, 4, "Vlan") != 0)
    {
        return false;
    }

    vlan = 0;
    for (size_t index = 4; index < name.size(); ++index)
    {
        unsigned char character = static_cast<unsigned char>(name[index]);
        if (!isdigit(character))
        {
            return false;
        }

        vlan = vlan * 10 + static_cast<unsigned int>(character - '0');
        if (vlan > 4094)
        {
            return false;
        }
    }

    return vlan != 0;
}

bool isValidFdbData(const string &vlanName, const string &macAddress, const string &portName)
{
    uint8_t bytes[6];
    unsigned int vlan;
    return (
        parseVlanName(vlanName, vlan) &&
        MacAddress::parseMacString(macAddress, bytes) &&
        isInterfaceNameValid(portName)
    );
}

bool isValidFdbType(short type)
{
    return type == FDB_TYPE_STATIC || type == FDB_TYPE_DYNAMIC;
}

}

bool FdbSync::parseFdbStateKey(const string &key, string &vlanName, string &macAddress)
{
    auto delimiter = key.find(':');
    if (delimiter == string::npos)
    {
        return false;
    }

    string candidateVlan = key.substr(0, delimiter);
    string candidateMac = key.substr(delimiter + 1);
    uint8_t bytes[6];
    unsigned int vlan;
    if (!parseVlanName(candidateVlan, vlan) || !MacAddress::parseMacString(candidateMac, bytes))
    {
        return false;
    }

    vlanName = "Vlan" + to_string(vlan);
    macAddress = MacAddress(bytes).to_string();
    return true;
}

FdbSync::FdbSync(RedisPipeline *pipelineAppDB, DBConnector *stateDb, DBConnector *config_db) :
    m_appPipeline(pipelineAppDB),
    m_fdbTable(pipelineAppDB, APP_VXLAN_FDB_TABLE_NAME),
    m_fdbTableRead(pipelineAppDB, APP_VXLAN_FDB_TABLE_NAME, false),
    m_fdbPendingRead(pipelineAppDB->getDBConnector(), m_fdbTable.getStateHashPrefix() + APP_VXLAN_FDB_TABLE_NAME),
    m_imetTable(pipelineAppDB, APP_VXLAN_REMOTE_VNI_TABLE_NAME),
    m_l2NhgTable(pipelineAppDB, APP_L2_NEXTHOP_GROUP_TABLE_NAME),
    m_fdbStateTable(stateDb, STATE_FDB_TABLE_NAME),
    m_mclagRemoteFdbStateTable(stateDb, STATE_MCLAG_REMOTE_FDB_TABLE_NAME),
    m_cfgEvpnNvoTable(config_db, CFG_VXLAN_EVPN_NVO_TABLE_NAME),
    m_stateFdbSyncTable(stateDb, STATE_FDB_SYNC_TABLE_NAME),
    m_stateFdbSyncTableRead(stateDb, STATE_FDB_SYNC_TABLE_NAME),
    m_cfgFdbSyncTableRead(config_db, CFG_FDB_SYNC_TABLE_NAME),
    m_cfgPortChannelRead(config_db, "PORTCHANNEL"),
    m_cfgVlanRead(config_db, "VLAN"),
    m_cfgVlanMemberRead(config_db, "VLAN_MEMBER"),
    m_fdbStateTableRead(stateDb, STATE_FDB_TABLE_NAME),
    m_mclagStateRead(stateDb, STATE_MCLAG_REMOTE_FDB_TABLE_NAME),
    m_cfgVxlanMapRead(config_db, "VXLAN_TUNNEL_MAP"),
    m_cfgVxlanMapTable(config_db, "VXLAN_TUNNEL_MAP"),
    m_stateVlanMemberTable(stateDb, STATE_VLAN_MEMBER_TABLE_NAME),
    m_cfgVlanMemberTable(config_db, CFG_VLAN_MEMBER_TABLE_NAME)
{
    vector<string> maps;
    m_cfgVxlanMapRead.getKeys(maps);
    for (const auto &key : maps)
    {
        vector<FieldValueTuple> fields;
        if (m_cfgVxlanMapRead.get(key, fields))
        {
            processCfgVxlanMapEntry({key, SET_COMMAND, fields});
        }
    }
    string subtype;
    Table deviceMetadata(config_db, CFG_DEVICE_METADATA_TABLE_NAME);

    m_l3EvpnMh = deviceMetadata.hget("localhost", "subtype", subtype) && subtype == "L3EvpnMH";
    readMacSyncMode();

    m_AppRestartAssist = new AppRestartAssist(pipelineAppDB, "fdbsyncd", "swss", DEFAULT_FDBSYNC_WARMSTART_TIMER);
    if (m_AppRestartAssist)
    {
        /*
         * Only the producer of a table may drive its warm-restart
         * reconciliation: reconcile() deletes every entry left STALE. In FPM
         * mode fpmsyncd produces APP_VXLAN_FDB_TABLE, so registering it here
         * would delete all remote MACs across a warm reboot.
         */
        if (!m_fpmMacSync)
        {
            /* macAddVxlan() replaces a MAC whose set of fields changes; the reconcile does the same. */
            m_AppRestartAssist->registerAppTable(APP_VXLAN_FDB_TABLE_NAME, &m_fdbTable, true);
        }
        m_AppRestartAssist->registerAppTable(APP_VXLAN_REMOTE_VNI_TABLE_NAME, &m_imetTable);
    }
}

/*
 * fdbsyncd runs in the swss container, which a bgp restart leaves running, so it
 * follows the mode fpmsyncd publishes when it starts: the mode zebra and fpmsyncd
 * run, which changes when the bgp container restarts. Before fpmsyncd has published
 * one, at boot, the configured mode applies, which is the one fpmsyncd will run.
 */
void FdbSync::readMacSyncMode()
{
    string mode;

    if (!m_stateFdbSyncTableRead.hget("global", "mac_sync_mode", mode))
    {
        m_cfgFdbSyncTableRead.hget("global", "mac_sync_mode", mode);
    }
    setMacSyncMode(mode);
}

void FdbSync::setMacSyncMode(const string& mode)
{
    /*
     * The tables fdbsyncd reconciles after a warm restart were registered at
     * startup for the mode then, and reconcile() writes through those
     * registrations, so a mode change waits until reconciliation is done.
     */
    if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
    {
        m_pendingMacSyncMode = mode;
        m_macSyncModePending = true;
        SWSS_LOG_NOTICE("FdbSync: mac_sync_mode '%s' held until warm-restart reconciliation completes",
                        mode.c_str());
        return;
    }

    bool fpmMacSync = m_l3EvpnMh || (mode == "fpm");

    if (fpmMacSync == m_fpmMacSync)
    {
        return;
    }

    // Retire this producer's leases while it still has authority to withdraw
    // them. An FPM replay may never claim a particular old kernel pin.
    if (fpmMacSync)
    {
        while (!m_kernelL3Pins.empty())
            releaseKernelL3Pin(m_kernelL3Pins.begin()->first);
        m_appPipeline->flush();
    }
    m_fpmMacSync = fpmMacSync;
    SWSS_LOG_NOTICE("FdbSync: mac_sync_mode is now %s", m_fpmMacSync ? "fpm" : "kernel");

    if (!m_fpmMacSync)
    {
        adoptRemoteMacs();
        updateAllLocalMac();
    }
    else
    {
        /* A mode transition is not kernel evidence for future re-adoption.
         * A new kernel pin/dump must establish ownership again. */
        m_kernelL3Pins.clear();
        m_kernelL3WarmBaseline.clear();
        /* fpmsyncd writes APP_VXLAN_FDB_TABLE in this mode. */
        m_mac.clear();
    }
}

void FdbSync::applyPendingMacSyncMode()
{
    if (!m_AppRestartAssist || !m_AppRestartAssist->isWarmStartInProgress())
    {
        m_kernelL3WarmBaseline.clear();
    }
    if (!m_macSyncModePending)
    {
        return;
    }

    m_macSyncModePending = false;
    setMacSyncMode(m_pendingMacSyncMode);
}

/*
 * Take over the remote MACs fpmsyncd wrote to APP_VXLAN_FDB_TABLE in fpm mode,
 * so a kernel withdrawal still removes them. The VxLAN device of a MAC with a
 * VTEP or a nexthop group is the one named <tunnel>-<VLAN id>, when known. A MAC
 * fpmsyncd programmed against a local Ethernet Segment port has no producer in
 * kernel mode, so no kernel event would refresh or withdraw it: it is removed.
 */
void FdbSync::adoptRemoteMacs()
{
    std::vector<std::string> keys;
    std::unordered_map<std::string, std::string> vlanDevice;
    size_t adopted = 0;
    size_t removed = 0;

    for (const auto &intf : m_intf_info)
    {
        const std::string &name = intf.second.ifname;
        auto dash = name.rfind('-');
        if (dash != std::string::npos && dash + 1 < name.size())
        {
            vlanDevice.emplace("Vlan" + name.substr(dash + 1), name);
        }
    }

    m_mac.clear();
    m_fdbTableRead.getKeys(keys);

    for (const auto &key : keys)
    {
        std::vector<FieldValueTuple> values;
        if (!m_fdbTableRead.get(key, values))
        {
            continue;
        }

        m_mac_info info{};
        info.nhtype = FdbDest::UNKNOWN;
        for (const auto &fv : values)
        {
            const std::string &field = fvField(fv);
            const std::string &value = fvValue(fv);

            if (field == "remote_vtep")
            {
                info.nhtype = FdbDest::VTEP;
                info.nexthop_value = value;
            }
            else if (field == "nexthop_group")
            {
                info.nhtype = FdbDest::NEXTHOPGROUP;
                info.nexthop_value = value;
            }
            else if (field == "ifname")
            {
                info.ifname = value;
            }
            else if (field == "type")
            {
                info.type = value;
            }
            else if (field == "vni")
            {
                info.vni = static_cast<unsigned int>(strtoul(value.c_str(), NULL, 10));
            }
        }

        if (info.nhtype == FdbDest::UNKNOWN && !info.ifname.empty())
        {
            m_fdbTable.del(key);
            removed++;
            continue;
        }
        if (info.nhtype == FdbDest::UNKNOWN)
        {
            SWSS_LOG_WARN("FdbSync: VXLAN_FDB_TABLE entry %s has no destination, not taken over", key.c_str());
            continue;
        }

        auto device = vlanDevice.find(key.substr(0, key.find(':')));
        if (device != vlanDevice.end())
        {
            info.ifname = device->second;
        }

        m_mac[key] = info;
        adopted++;
    }

    SWSS_LOG_NOTICE("FdbSync: took over %zu remote MACs from APPL_DB, removed %zu on local Ethernet Segment ports",
                    adopted, removed);
}

void FdbSync::processStateFdbSync()
{
    std::deque<KeyOpFieldsValuesTuple> entries;

    m_stateFdbSyncTable.pops(entries);

    for (auto& entry : entries)
    {
        processStateFdbSyncEntry(entry);
    }
}

void FdbSync::processStateFdbSyncEntry(const KeyOpFieldsValuesTuple& entry)
{
    /* Without a published mode, the last one fpmsyncd ran still applies. */
    if (kfvKey(entry) != "global" || kfvOp(entry) != SET_COMMAND)
    {
        return;
    }

    for (auto& fv : kfvFieldsValues(entry))
    {
        if (fvField(fv) == "mac_sync_mode")
        {
            setMacSyncMode(fvValue(fv));
        }
    }
}

FdbSync::~FdbSync()
{
    if (m_AppRestartAssist)
    {
        delete m_AppRestartAssist;
    }
}

// Check if interface entries are restored in kernel
bool FdbSync::isIntfRestoreDone()
{
    vector<string> required_modules = {
            "vxlanmgrd",
            "intfmgrd",
            "vlanmgrd",
            "vrfmgrd"
        };

    for (string& module : required_modules)
    {
        WarmStart::WarmStartState state;
        
        WarmStart::getWarmStartState(module, state);
        if (state == WarmStart::REPLAYED || state == WarmStart::RECONCILED)
        {
            SWSS_LOG_INFO("Module %s Replayed or Reconciled %d",module.c_str(), (int) state);            
        }
        else
        {
            SWSS_LOG_INFO("Module %s NOT Replayed or Reconciled %d",module.c_str(), (int) state);            
            return false;
        }
    }
    
    return true;
}

namespace
{

const int DUMP_ATTEMPTS = 3;

using DumpSocket = std::unique_ptr<struct nl_sock, decltype(&nl_socket_free)>;
using NetlinkMsg = std::unique_ptr<struct nl_msg, decltype(&nlmsg_free)>;

int dispatchFdbDumpReply(struct nl_msg *msg, void *)
{
    NetDispatcher::getInstance().onNetlinkMessage(msg);
    return NL_OK;
}

int readDumpDone(struct nl_msg *msg, void *arg)
{
    struct nlmsghdr *hdr = nlmsg_hdr(msg);

    if (nlmsg_datalen(hdr) >= static_cast<int>(sizeof(int)))
    {
        memcpy(arg, nlmsg_data(hdr), sizeof(int));
    }
    return NL_STOP;
}

/* Opens a NETLINK_ROUTE socket for one dump; logs and returns an empty socket on failure. */
DumpSocket openDumpSocket(const char *what)
{
    DumpSocket sock(nl_socket_alloc(), nl_socket_free);
    if (!sock)
    {
        SWSS_LOG_ERROR("Unable to allocate a netlink socket for the %s dump", what);
        return sock;
    }

    int err = nl_connect(sock.get(), NETLINK_ROUTE);
    if (err < 0)
    {
        SWSS_LOG_ERROR("Unable to connect the %s dump socket: %s", what, nl_geterror(err));
        sock.reset();
    }
    return sock;
}

/*
 * Sends an NLM_F_DUMP request of type with header hdr on sock and passes every reply to
 * onReply until the kernel ends the dump. A dump that the kernel flags inconsistent or
 * ends with an errno in NLMSG_DONE can skip entries that did not change, and no event
 * replays those, so it is run again, up to DUMP_ATTEMPTS times; onReply sees the replies
 * of every attempt. Returns 0 once an attempt completes; the libnl error of a failed
 * send or read, after logging it; or, when no attempt completed, -NLE_DUMP_INTR or 0
 * with the kernel's errno in doneErr.
 */
int runDump(struct nl_sock *sock, const char *what, int type, void *hdr, size_t len,
            nl_recvmsg_msg_cb_t onReply, void *arg, int &doneErr)
{
    int err = 0;

    nl_socket_modify_cb(sock, NL_CB_VALID, NL_CB_CUSTOM, onReply, arg);
    nl_socket_modify_cb(sock, NL_CB_FINISH, NL_CB_CUSTOM, readDumpDone, &doneErr);

    for (int attempt = 1; attempt <= DUMP_ATTEMPTS; attempt++)
    {
        doneErr = 0;
        err = nl_send_simple(sock, type, NLM_F_DUMP, hdr, len);
        if (err < 0)
        {
            SWSS_LOG_ERROR("Unable to request the %s dump: %s", what, nl_geterror(err));
            break;
        }

        do
        {
            err = nl_recvmsgs_default(sock);
        }
        while (err == -NLE_INTR);

        if (err < 0 && err != -NLE_DUMP_INTR)
        {
            SWSS_LOG_ERROR("Unable to read the %s dump: %s", what, nl_geterror(err));
            break;
        }

        err = err < 0 ? err : 0;
        if (err == 0 && doneErr == 0)
        {
            break;
        }

        if (err == -NLE_DUMP_INTR)
        {
            SWSS_LOG_WARN("The %s dump %d of %d was inconsistent: it changed while the dump ran",
                          what, attempt, DUMP_ATTEMPTS);
        }
        else
        {
            SWSS_LOG_ERROR("Kernel failed the %s dump %d of %d: %s (errno %d)",
                           what, attempt, DUMP_ATTEMPTS, strerror(-doneErr), -doneErr);
        }
    }

    /* The callbacks point at the caller's stack: clear them so the socket can be reused. */
    nl_socket_modify_cb(sock, NL_CB_VALID, NL_CB_DEFAULT, nullptr, nullptr);
    nl_socket_modify_cb(sock, NL_CB_FINISH, NL_CB_DEFAULT, nullptr, nullptr);
    return err < 0 ? err : 0;
}

/*
 * The kernel dumps next hops in ID order, and a group can have a lower ID than its
 * members. Group replies are held back here, by ID, and handled after every plain next
 * hop, so that onMsgNhg() knows each group's members when it sees the group. A retried
 * dump replaces the copy of a group that an earlier attempt held.
 */
struct NhgDump
{
    std::map<uint32_t, NetlinkMsg> groups;
    size_t replies = 0;
};

int deferNhgGroupReply(struct nl_msg *msg, void *arg)
{
    auto *dump = static_cast<NhgDump *>(arg);
    struct nlmsghdr *hdr = nlmsg_hdr(msg);
    struct nlattr *id = nlmsg_find_attr(hdr, sizeof(struct nhmsg), NHA_ID);

    dump->replies++;
    if (hdr->nlmsg_type == RTM_NEWNEXTHOP && id && nlmsg_find_attr(hdr, sizeof(struct nhmsg), NHA_GROUP))
    {
        struct nl_msg *copy = nlmsg_convert(hdr);
        if (copy)
        {
            auto group = dump->groups.find(nla_get_u32(id));
            if (group != dump->groups.end())
            {
                group->second.reset(copy);
            }
            else
            {
                dump->groups.emplace(nla_get_u32(id), NetlinkMsg(copy, nlmsg_free));
            }
            return NL_OK;
        }
    }
    NetDispatcher::getInstance().onNetlinkMessage(msg);
    return NL_OK;
}

}

/*
 * Remote MACs and IMET routes exist in the kernel as bridge FDB entries, which are
 * AF_BRIDGE neighbours served by rtnl_fdb_dump(). A neighbour dump of AF_UNSPEC walks
 * only the ARP/ND tables, and the kernel rejects an AF_BRIDGE request that carries a
 * bare rtgenmsg with EINVAL, so the request carries a full ndmsg. After a warm restart
 * this dump is the only replay of those entries into the reconcile cache: the kernel
 * keeps them, so no event announces them again.
 */
void FdbSync::dumpBridgeFdb()
{
    DumpSocket sock = openDumpSocket("bridge FDB");
    if (!sock)
    {
        throw runtime_error("fdbsyncd: unable to open the bridge FDB dump socket");
    }

    dumpBridgeFdb(sock.get());
}

/*
 * Sends the dump request on sock and hands every reply to NetDispatcher, as the
 * main netlink socket does, until the kernel ends the dump.
 */
void FdbSync::dumpBridgeFdb(struct nl_sock *sock)
{
    int doneErr = 0;

    struct ndmsg ndm;
    memset(&ndm, 0, sizeof(ndm));
    ndm.ndm_family = AF_BRIDGE;

    int err = runDump(sock, "bridge FDB", RTM_GETNEIGH, &ndm, sizeof(ndm), dispatchFdbDumpReply, nullptr, doneErr);
    if (err < 0 && err != -NLE_DUMP_INTR)
    {
        throw runtime_error("fdbsyncd: unable to dump the bridge FDB");
    }

    if (err == 0 && doneErr == 0)
    {
        SWSS_LOG_NOTICE("Bridge FDB dump complete");
        return;
    }

    /*
     * Some entries may not have been replayed. In a warm restart keep them rather than
     * let the reconcile delete them, and track them so that later events for them apply.
     */
    if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
    {
        m_AppRestartAssist->keepStaleEntries(
            [this](const string &tableName, const string &key, const vector<FieldValueTuple> &fvVector)
            {
                trackKeptEntry(tableName, key, fvVector);
            });
    }
}

/*
 * Records an entry that a warm restart keeps without a replay, so that a later delete
 * of it, or a change of its destination, is handled as for a replayed entry.
 */
void FdbSync::trackKeptEntry(const string &tableName, const string &key, const vector<FieldValueTuple> &fvVector)
{
    unsigned int vni = 0;
    for (auto const &fv : fvVector)
    {
        if (fvField(fv) == "vni")
        {
            vni = static_cast<unsigned int>(strtoul(fvValue(fv).c_str(), nullptr, 10));
        }
    }

    if (tableName == APP_VXLAN_REMOTE_VNI_TABLE_NAME)
    {
        m_imet_route.emplace(key, m_imet_info{vni});
        return;
    }

    if (tableName != APP_VXLAN_FDB_TABLE_NAME || m_mac.find(key) != m_mac.end())
    {
        return;
    }

    m_mac_info info = {};
    info.nhtype = FdbDest::UNKNOWN;
    info.vni = vni;
    for (auto const &fv : fvVector)
    {
        if (fvField(fv) == "remote_vtep")
        {
            info.nhtype = FdbDest::VTEP;
            info.nexthop_value = fvValue(fv);
        }
        else if (fvField(fv) == "nexthop_group")
        {
            info.nhtype = FdbDest::NEXTHOPGROUP;
            info.nexthop_value = fvValue(fv);
        }
        else if (fvField(fv) == "ifname")
        {
            info.nhtype = FdbDest::IFNAME;
            info.nexthop_value = fvValue(fv);
            info.ifname = fvValue(fv);
        }
        else if (fvField(fv) == "type")
        {
            info.type = fvValue(fv);
        }
    }

    if (info.nhtype == FdbDest::UNKNOWN)
    {
        SWSS_LOG_WARN("Kept VXLAN_FDB_TABLE entry %s has no destination, not tracked", key.c_str());
        return;
    }

    /* APPL_DB does not hold the VXLAN device, which onMsgNbr() names <name>-<vlan id>. */
    if (info.ifname.empty())
    {
        size_t sep = key.find(':');
        string suffix = "-" + (sep == string::npos ? string() : key.substr(4, sep - 4));
        for (auto const &intf : m_intf_info)
        {
            const string &ifname = intf.second.ifname;
            if (intf.second.vni == vni && ifname.size() > suffix.size() &&
                ifname.compare(ifname.size() - suffix.size(), suffix.size(), suffix) == 0)
            {
                info.ifname = ifname;
                break;
            }
        }
    }

    m_mac[key] = info;
}

/*
 * L2 next hop groups exist in the kernel as fdb next hops and their groups, which no
 * event announces again once fdbsyncd restarts. The kernel refuses a next hop dump whose
 * request is shorter than struct nhmsg (a bare rtgenmsg) with EINVAL; a zeroed nhmsg
 * dumps every next hop, and onMsgNhg() keeps the L2 ones. NHA_FDB cannot narrow the dump:
 * the kernel accepts that filter but does not apply it.
 */
void FdbSync::dumpL2Nhg()
{
    DumpSocket sock = openDumpSocket("next hop");
    if (sock)
    {
        dumpL2Nhg(sock.get());
    }
}

/*
 * Sends the dump request on sock and hands every reply to NetDispatcher, groups last.
 * A failed dump is logged only: it replays fewer groups, and removes none.
 */
void FdbSync::dumpL2Nhg(struct nl_sock *sock)
{
    int doneErr = 0;
    NhgDump dump;

    struct nhmsg nhm;
    memset(&nhm, 0, sizeof(nhm));
    nhm.nh_family = AF_UNSPEC;

    int err = runDump(sock, "next hop", RTM_GETNEXTHOP, &nhm, sizeof(nhm), deferNhgGroupReply, &dump, doneErr);

    for (auto &group : dump.groups)
    {
        NetDispatcher::getInstance().onNetlinkMessage(group.second.get());
    }

    if (err < 0 && err != -NLE_DUMP_INTR)
    {
        return;
    }

    if (err < 0 || doneErr < 0)
    {
        SWSS_LOG_WARN("Next hop dump incomplete after %d attempts: a group it skipped stays unknown until it changes",
                      DUMP_ATTEMPTS);
        return;
    }

    SWSS_LOG_NOTICE("Next hop dump complete: %zu replies, %zu groups", dump.replies, dump.groups.size());
}

/*
 * Returns true when EVPN NVO ends up configured after being not configured at some
 * point of this batch: one pop can hold a delete and a re-add, and the delete has
 * already removed the L2 next hop groups.
 */
bool FdbSync::processCfgEvpnNvo()
{
    std::deque<KeyOpFieldsValuesTuple> entries;
    m_cfgEvpnNvoTable.pops(entries);
    bool configured = false;

    for (auto entry: entries)
    {
        std::string op = kfvOp(entry);
        bool lastNvoState = m_isEvpnNvoExist;

        if (op == SET_COMMAND)
        {
            m_isEvpnNvoExist = true;
        }
        else if (op == DEL_COMMAND)
        {
            m_isEvpnNvoExist = false;
            clearL2Nhg();
        }

        if (lastNvoState != m_isEvpnNvoExist)
        {
            updateAllLocalMac();
            configured = m_isEvpnNvoExist;
        }
    }
    return configured;
}

void FdbSync::clearL2Nhg()
{
    for (const auto &entry : m_l2NhgMap)
    {
        m_l2NhgTable.del(to_string(entry.first));
    }
    m_l2NhgMap.clear();
}

void FdbSync::updateAllLocalMac()
{
    for ( auto it = m_fdb_mac.begin(); it != m_fdb_mac.end(); ++it )
    {
        if (m_isEvpnNvoExist)
        {
            /* Add the Local FDB entry into Kernel */
            addLocalMac(it->first, "replace");
        }
        else
        {
            /* Delete the Local FDB entry from Kernel */
            addLocalMac(it->first, "del");
        }
    }
}

void FdbSync::processStateFdb()
{
    std::deque<KeyOpFieldsValuesTuple> entries;
    m_fdbStateTable.pops(entries);
    for (const auto &entry : entries)
    {
        processStateFdbEntry(entry, false);
    }
}

void FdbSync::processStateMclagRemoteFdb()
{
    std::deque<KeyOpFieldsValuesTuple> entries;
    m_mclagRemoteFdbStateTable.pops(entries);
    for (const auto &entry : entries)
    {
        processStateFdbEntry(entry, true);
    }
}

void FdbSync::processStateFdbEntry(
    const KeyOpFieldsValuesTuple &entry,
    bool remote
)
{
    struct m_fdb_info info = {};
    string op = kfvOp(entry);
    if (!parseFdbStateKey(kfvKey(entry), info.vid, info.mac))
    {
        SWSS_LOG_ERROR("Invalid FDB key, skipping entry");
        return;
    }

    if (op == SET_COMMAND)
    {
        info.op_type = FDB_OPER_ADD;
    }
    else if (op == DEL_COMMAND)
    {
        info.op_type = FDB_OPER_DEL;
    }
    else
    {
        SWSS_LOG_ERROR("Invalid FDB operation, skipping entry");
        return;
    }

    for (const auto &field : kfvFieldsValues(entry))
    {
        if (fvField(field) == "port")
        {
            info.port_name = fvValue(field);
        }
        else if (fvField(field) == "type")
        {
            if (fvValue(field) == "dynamic")
            {
                info.type = FDB_TYPE_DYNAMIC;
            }
            else if (fvValue(field) == "static")
            {
                info.type = FDB_TYPE_STATIC;
            }
        }
    }

    if (
        info.op_type == FDB_OPER_ADD &&
        (
            !isValidFdbData(info.vid, info.mac, info.port_name) ||
            !isValidFdbType(info.type)
        )
    )
    {
        SWSS_LOG_ERROR("Invalid FDB fields, skipping entry");
        return;
    }

    const string pinKey = info.vid + ":" + info.mac;
    auto pin = m_kernelL3Pins.find(pinKey);
    if (!remote && pin != m_kernelL3Pins.end() && !m_fpmMacSync)
    {
        string currentPort, currentType;
        bool currentLocal = m_fdbStateTableRead.hget(pinKey, "port", currentPort) &&
            m_fdbStateTableRead.hget(pinKey, "type", currentType) &&
            currentType == "dynamic";
        if (pin->second.stage == KernelL3Stage::Local && currentLocal &&
            currentPort == pin->second.port)
        {
            // Orch has acknowledged local dynamic ownership. A later control
            // DEL now sees LEARN ownership and cannot remove that hardware FDB.
            releaseKernelL3Pin(pinKey);
            m_fdb_mac[pinKey] = {currentPort, FDB_TYPE_DYNAMIC};
            return;
        }
        if (pin->second.stage == KernelL3Stage::Peer &&
            (!currentLocal || currentPort == pin->second.port))
        {
            if (info.op_type == FDB_OPER_ADD)
            {
                macUpdateCache(&info);
            }
            else
            {
                m_fdb_mac.erase(pinKey);
            }
            return;
        }
        if (currentLocal && currentPort != pin->second.port)
        {
            releaseKernelL3Pin(pinKey); // Genuine hardware-local move wins.
        }
    }

    bool exists = remote ?
        macCheckMclagRemoteSrcDB(&info) :
        macCheckSrcDB(&info);
    if (info.op_type == FDB_OPER_DEL && !exists)
    {
        return;
    }

    if (remote)
    {
        updateMclagRemoteMac(&info);
    }
    else
    {
        updateLocalMac(&info);
    }
}

void FdbSync::macUpdateCache(struct m_fdb_info *info)
{
    string key = info->vid + ":" + info->mac;
    m_fdb_mac[key].port_name = info->port_name;
    m_fdb_mac[key].type      = info->type;

    return;
}

void FdbSync::macUpdateMclagRemoteCache(struct m_fdb_info *info)
{
    string key = info->vid + ":" + info->mac;
    m_mclag_remote_fdb_mac[key].port_name = info->port_name;
    m_mclag_remote_fdb_mac[key].type      = info->type;

    return;
}

bool FdbSync::macCheckSrcDB(struct m_fdb_info *info)
{
    string key = info->vid + ":" + info->mac;
    if (m_fdb_mac.find(key) != m_fdb_mac.end())
    {
        SWSS_LOG_INFO("DEL_KEY %s ", key.c_str());
        return true;
    }

    return false;
}

bool FdbSync::macCheckMclagRemoteSrcDB(struct m_fdb_info *info)
{
    string key = info->vid + ":" + info->mac;
    return m_mclag_remote_fdb_mac.find(key) != m_mclag_remote_fdb_mac.end();
}

void FdbSync::macDelVxlanEntry(struct m_fdb_info *info)
{
    std::string cmds;
    auto mac = info->mac;
    auto vid =  info->vid.substr(4);
    string auxkey = info->vid + ":" + info->mac;

    auto it = m_mac.find(auxkey);
    if (it == m_mac.end())
    {
        SWSS_LOG_WARN("macDelVxlanEntry: Entry not found for key %s", auxkey.c_str());
        return;
    }

    auto ifname = it->second.ifname;
    if (it->second.nhtype == FdbDest::VTEP)
    {
        std::string vtep = it->second.nexthop_value;

        // The usage of self allow the avoidance of
        // deleting both bridge and VxLAN FDB.
        cmds = std::string("")
            + " bridge fdb del " + mac + " dev "
            + ifname + " dst " + vtep + " vlan " + vid + " self";
        //bridge fdb del 00:00:00:00:66:66 dev Ethernet1_13 vlan 10 master

    }
    else if (it->second.nhtype == FdbDest::NEXTHOPGROUP)
    {
        std::string nexthop_group = it->second.nexthop_value;

        // The usage of self allow the avoidance of
        // deleting both bridge and VxLAN FDB.
        cmds = std::string("")
            + " bridge fdb del " + mac + " dev "
            + ifname + " nhid " + nexthop_group + " vlan " + vid + " self";
        //00:00:00:22:22:22 dev VXLAN-10 nhid 536870913 self static
    }
    else
    {
        SWSS_LOG_INFO("Delete of this Vxlan entry is not supported. \
                       Mac points to neither a NHG or VTEP. \
                        nhtype: %d", static_cast<int>(it->second.nhtype));
        return;
    }

    std::string res;
    // stderr too, in the C locale: it tells an entry that is already gone apart from a real failure
    int ret = swss::exec("LC_ALL=C" + cmds + " 2>&1", res);
    if (ret == 0)
    {
        SWSS_LOG_INFO("Success cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
    else if (res.find("RTNETLINK answers: No such file or directory") != std::string::npos)
    {
        // zebra may already have removed the VXLAN entry of a remote MAC that moved to a local port
        SWSS_LOG_INFO("Already removed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
    else
    {
        SWSS_LOG_ERROR("Failed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
}

/*
 * A port that leaves a VLAN loses the entries the kernel learned there, but keeps its
 * extern_learn and static ones, and the kernel refuses a per-MAC delete in a VLAN the
 * port is no longer in. Flush the port's entries of that type in the VLAN instead, once
 * per (port, VLAN, type) until a MAC is added there again or the port rejoins the VLAN.
 * Returns false when the port is a member of the VLAN. Membership comes from STATE_DB,
 * not the kernel VID list: spanning tree removes the VID from a blocked port that is
 * still a member, and its other entries there are needed again once the port forwards.
 */
bool FdbSync::flushLeftVlanMacs(const std::string &port_name, const std::string &vlan, short fdb_type)
{
    const std::string key = port_name + "|" + vlan + "|" + std::to_string(fdb_type);
    std::vector<FieldValueTuple> member;
    if (m_stateVlanMemberTable.get("Vlan" + vlan + "|" + port_name, member))
    {
        /* A flush from an earlier leave says nothing about a port that is a member again */
        m_leftVlanFlushed.erase(key);
        SWSS_LOG_WARN("%s is a member of VLAN %s, its kernel FDB entries there are not flushed and may be stale if it left and rejoined", port_name.c_str(), vlan.c_str());
        return false;
    }

    if (m_leftVlanFlushed.find(key) != m_leftVlanFlushed.end())
    {
        SWSS_LOG_INFO("%s has left VLAN %s, its kernel FDB entries there are flushed", port_name.c_str(), vlan.c_str());
        return true;
    }

    std::string res;
    if (swss::exec("test -d /sys/class/net/" + port_name + "/brport", res) != 0)
    {
        /* The kernel removed all of the port's entries when it left the bridge */
        SWSS_LOG_INFO("%s is no longer a bridge port, nothing to delete", port_name.c_str());
        return true;
    }

    const std::string cmds = "bridge fdb flush dev " + port_name + " master vlan " + vlan
        + (fdb_type == FDB_TYPE_DYNAMIC ? " extern_learn" : " static");
    int ret = swss::exec(cmds, res);
    if (ret != 0)
    {
        SWSS_LOG_ERROR("Failed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
    else
    {
        SWSS_LOG_NOTICE("%s has left VLAN %s, flushed its kernel FDB entries there", port_name.c_str(), vlan.c_str());
        m_leftVlanFlushed.insert(key);
    }
    return true;
}

/* Whether the kernel bridge has the VLAN on the port; true when it cannot tell */
bool FdbSync::isKernelVlanMember(const std::string &port_name, const std::string &vlan)
{
    std::string res;
    if (swss::exec("bridge vlan show dev " + port_name + " vid " + vlan, res) != 0)
    {
        return true;
    }

    /* The port's name heads its line only when the VLAN passes the filter */
    std::istringstream lines(res);
    std::string line;
    while (std::getline(lines, line))
    {
        std::istringstream words(line);
        std::string first;
        if ((words >> first) && first == port_name)
        {
            return true;
        }
    }
    return false;
}

/*
 * Whether the port has left the VLAN (vlan_name: Vlan<id>): no STATE_DB member row, or the member
 * delete is under way. vlanmgrd removes the kernel member before the STATE_DB row, and the CONFIG_DB
 * row is gone by then. The kernel's VLAN list alone does not tell: spanning tree removes the VLAN
 * from a member port that is not forwarding.
 */
bool FdbSync::isLeftVlan(const std::string &port_name, const std::string &vlan_name)
{
    const std::string key = vlan_name + "|" + port_name;
    std::vector<FieldValueTuple> member;
    if (!m_stateVlanMemberTable.get(key, member))
    {
        return true;
    }
    if (m_cfgVlanMemberTable.get(key, member))
    {
        return false;
    }
    return !isKernelVlanMember(port_name, vlan_name.substr(4));
}

void FdbSync::updateLocalMac (struct m_fdb_info *info)
{
    char *op;
    char *type;
    string port_name = "";
    string key = info->vid + ":" + info->mac;
    short fdb_type;    /*dynamic or static*/

    if (
        info->op_type == FDB_OPER_ADD &&
        (
            !isValidFdbData(info->vid, info->mac, info->port_name) ||
            !isValidFdbType(info->type)
        )
    )
    {
        SWSS_LOG_ERROR("Invalid local FDB data, skipping update");
        return;
    }

    if (info->op_type == FDB_OPER_ADD)
    {
        macUpdateCache(info);
        op = "replace";
        port_name = info->port_name;
        fdb_type = info->type;
        m_leftVlanFlushed.erase(port_name + "|" + info->vid.substr(4) + "|" + std::to_string(fdb_type));
    }
    else
    {
        op = "del";
        port_name = m_fdb_mac[key].port_name;
        fdb_type = m_fdb_mac[key].type;
        m_fdb_mac.erase(key);
    }

    if (!m_isEvpnNvoExist)
    {
        SWSS_LOG_INFO("Ignore kernel update EVPN NVO is not configured MAC %s", key.c_str());
        return;
    }

    if (
        !isValidFdbData(info->vid, info->mac, port_name) ||
        !isValidFdbType(fdb_type)
    )
    {
        SWSS_LOG_ERROR("Invalid local FDB data, skipping command");
        return;
    }

    if (m_fpmMacSync)
    {
        /* fpmsyncd carries local MACs to zebra over FPM in this mode. */
        SWSS_LOG_INFO("Ignore kernel update, MAC sync runs over FPM, MAC %s", key.c_str());
        return;
    }

    if (fdb_type == FDB_TYPE_DYNAMIC)
    {
        type = "dynamic extern_learn";
    }
    else
    {
        type = "static";
    }

    const std::string cmds = std::string("")
        + " bridge fdb " + op + " " + info->mac + " dev "
        + port_name + " master " + type + " vlan " + info->vid.substr(4);

    std::string res;
    // stderr too, in the C locale: it tells an entry that is already gone apart from a real failure
    int ret = swss::exec("LC_ALL=C" + cmds + " 2>&1", res);
    bool leftVlan = false;
    if (ret == 0)
    {
        SWSS_LOG_INFO("Success cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
    else if (info->op_type != FDB_OPER_ADD &&
             res.find("RTNETLINK answers: No such file or directory") != std::string::npos)
    {
        // an FDB flush can remove the kernel entry first where the kernel bridge is the data plane (virtual switch)
        SWSS_LOG_INFO("Already removed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
    else if (info->op_type == FDB_OPER_ADD &&
             (res.find("RTNETLINK answers: Operation not supported") != std::string::npos ||
              res.find("RTNETLINK answers: Invalid argument") != std::string::npos) &&
             isLeftVlan(port_name, info->vid))
    {
        /*
         * vlanmgrd takes the port out of the kernel VLAN before orchagent removes the ASIC member,
         * and the ASIC can learn on the port in between. The kernel refuses the entry: EOPNOTSUPP
         * once the port has left the bridge, EINVAL while it is a bridge port without the VLAN.
         */
        leftVlan = true;
        SWSS_LOG_INFO("%s has left %s, not installed cmd:%s, res=%s, ret=%d", port_name.c_str(),
                      info->vid.c_str(), cmds.c_str(), res.c_str(), ret);
    }
    else if ((info->op_type != FDB_OPER_DEL) || !flushLeftVlanMacs(port_name, info->vid.substr(4), fdb_type))
    {
        SWSS_LOG_ERROR("Failed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }

    /* A learn on a port that has left the VLAN does not replace the MAC's VXLAN entry */
    if (info->op_type == FDB_OPER_ADD && !leftVlan)
    {
        /* Check if this vlan+key is also learned by vxlan neighbor then delete the dest entry */
        if (m_mac.find(key) != m_mac.end())
        {
            macDelVxlanEntry(info);
            SWSS_LOG_INFO("Local learn event deleting from VXLAN table DEL_KEY %s", key.c_str());
            macDelVxlan(key);
        }
    }

    return;
}

void FdbSync::addLocalMac(string key, string op)
{
    char *type;
    string port_name = "";
    string mac = "";
    string vlan_name = "";
    string vlan = "";

    if (m_fpmMacSync)
    {
        return;
    }

    if (!parseFdbStateKey(key, vlan_name, mac))
    {
        SWSS_LOG_ERROR("Invalid local FDB key, skipping update");
        return;
    }
    vlan = vlan_name.substr(4);

    SWSS_LOG_INFO("Local route Vlan:%s MAC:%s Key:%s Op:%s", vlan.c_str(), mac.c_str(), key.c_str(), op.c_str());

    if (m_fdb_mac.find(key)!=m_fdb_mac.end())
    {
        port_name = m_fdb_mac[key].port_name;
        if (port_name.empty())
        {
            SWSS_LOG_INFO("Port name not present MAC route Key:%s", key.c_str());
            return;
        }

        if (
            !isValidFdbData(vlan_name, mac, port_name) ||
            !isValidFdbType(m_fdb_mac[key].type)
        )
        {
            SWSS_LOG_ERROR("Invalid local FDB data, skipping command");
            return;
        }

        if (m_fdb_mac[key].type == FDB_TYPE_DYNAMIC)
        {
            type = "dynamic extern_learn";
        }
        else
        {
            type = "static";
        }

        const std::string cmds = std::string("")
                + " bridge fdb " + op + " " + mac + " dev "
                + port_name + " master " + type  + " vlan " + vlan;

        std::string res;
        int ret = swss::exec(cmds, res);
        if (ret != 0)
        {
            SWSS_LOG_INFO("Failed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
        }

        SWSS_LOG_INFO("Config triggered cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
    return;
}

void FdbSync::updateMclagRemoteMac (struct m_fdb_info *info)
{
    char *op;
    char *type;
    string port_name = "";
    string key = info->vid + ":" + info->mac;
    short fdb_type;    /*dynamic or static*/

    if (
        info->op_type == FDB_OPER_ADD &&
        (
            !isValidFdbData(info->vid, info->mac, info->port_name) ||
            !isValidFdbType(info->type)
        )
    )
    {
        SWSS_LOG_ERROR("Invalid remote FDB data, skipping update");
        return;
    }

    if (info->op_type == FDB_OPER_ADD)
    {
        macUpdateMclagRemoteCache(info);
        op = "replace";
        port_name = info->port_name;
        fdb_type = info->type;
    }
    else
    {
        op = "del";
        port_name = m_mclag_remote_fdb_mac[key].port_name;
        fdb_type = m_mclag_remote_fdb_mac[key].type;
        m_mclag_remote_fdb_mac.erase(key);
    }

    if (
        !isValidFdbData(info->vid, info->mac, port_name) ||
        !isValidFdbType(fdb_type)
    )
    {
        SWSS_LOG_ERROR("Invalid remote FDB data, skipping command");
        return;
    }

    if (fdb_type == FDB_TYPE_DYNAMIC)
    {
        type = "dynamic extern_learn";
    }
    else
    {
        type = "static";
    }

    const std::string cmds = std::string("")
        + " bridge fdb " + op + " " + info->mac + " dev "
        + port_name + " master " + type + " vlan " + info->vid.substr(4);

    std::string res;
    int ret = swss::exec(cmds, res);

    SWSS_LOG_INFO("cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);

    return;
}

void FdbSync::updateMclagRemoteMacPort(int ifindex, int vlan, std::string mac)
{
    string key = "Vlan" + to_string(vlan) + ":" + mac;
    int type = 0;
    string port_name = "";

    SWSS_LOG_INFO("Updating Intf %d, Vlan:%d MAC:%s Key %s", ifindex, vlan, mac.c_str(), key.c_str());

    if (m_mclag_remote_fdb_mac.find(key) != m_mclag_remote_fdb_mac.end())
    {
        type = m_mclag_remote_fdb_mac[key].type;
        port_name = m_mclag_remote_fdb_mac[key].port_name;
        SWSS_LOG_INFO(" port %s, type %d\n", port_name.c_str(), type);

        if (type == FDB_TYPE_STATIC)
        {
            const std::string cmds = std::string("")
                + " bridge fdb replace" + " " + mac + " dev "
                + port_name + " master static vlan " + to_string(vlan);

            std::string res;
            int ret = swss::exec(cmds, res);
            if (ret != 0)
            {
                SWSS_LOG_NOTICE("Failed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
                return;
            }

            SWSS_LOG_NOTICE("Update cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
        }
    }
    return;
}

/*
 * This is a special case handling where mac is learned in the ASIC.
 * Then MAC is learned in the Kernel, Since this mac is learned in the Kernel
 * This MAC will age out, when MAC delete is received from the Kernel.
 * If MAC is still present in the state DB cache then fdbsyncd will be 
 * re-programmed with MAC in the Kernel
 */
void FdbSync::macRefreshStateDB(int vlan, string kmac)
{
    /* Reached from onMsgNbr() ahead of its own fpm check: in fpm mode the kernel
     * bridge is not the transport, so refreshing it there is both useless and a
     * process spawn per MAC. */
    if (m_fpmMacSync)
    {
        return;
    }

    string key = "Vlan" + to_string(vlan) + ":" + kmac;
    char *type;
    string port_name = "";

    SWSS_LOG_INFO("Refreshing Vlan:%d MAC route MAC:%s Key %s", vlan, kmac.c_str(), key.c_str());

    if (m_fdb_mac.find(key)!=m_fdb_mac.end())
    {
        port_name = m_fdb_mac[key].port_name;
        if (port_name.empty())
        {
            SWSS_LOG_INFO("Port name not present MAC route Key:%s", key.c_str());
            return;
        }

        if (m_fdb_mac[key].type == FDB_TYPE_DYNAMIC)
        {
            type = "dynamic extern_learn";
        }
        else
        {
            type = "static";
        }

        const std::string cmds = std::string("")
            + " bridge fdb " + "replace" + " " + kmac + " dev "
            + port_name + " master " + type  + " vlan " + to_string(vlan);

        std::string res;
        int ret = swss::exec(cmds, res);
        if (ret != 0)
        {
            SWSS_LOG_INFO("Failed cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
        }

        SWSS_LOG_INFO("Refreshing cmd:%s, res=%s, ret=%d", cmds.c_str(), res.c_str(), ret);
    }
    return;
}

bool FdbSync::checkImetExist(string key, uint32_t vni)
{
    if (m_imet_route.find(key) != m_imet_route.end())
    {
        SWSS_LOG_INFO("IMET exist key:%s Vni:%d", key.c_str(), vni);
        return false;
    }
    m_imet_route[key].vni =  vni;
    return true;
}

bool FdbSync::checkDelImet(string key, uint32_t vni)
{
    int ret = false;

    SWSS_LOG_INFO("Del IMET key:%s Vni:%d", key.c_str(), vni);
    if (m_imet_route.find(key) != m_imet_route.end())
    {
        ret = true;
        m_imet_route.erase(key);
    }
    return ret;
}

void FdbSync::imetAddRoute(struct nl_addr *vtep, string vlan_str, uint32_t vni)
{
    char buf[MAX_ADDR_SIZE + 1] = {0};
    string vlan_id = "Vlan" + vlan_str;
    string key = vlan_id + ":" + nl_addr2str(vtep, buf, sizeof(buf));

    if (!checkImetExist(key, vni))
    {
        return;
    }

    SWSS_LOG_INFO("%sIMET Add route key:%s vtep:%s %s", 
            (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress()) ? "WARM-RESTART:" : "",
            key.c_str(), nl_addr2str(vtep, buf, sizeof(buf)), vlan_id.c_str());

    std::vector<FieldValueTuple> fvVector;
    FieldValueTuple f("vni", to_string(vni));
    fvVector.push_back(f);

    // If warmstart is in progress, we take all netlink changes into the cache map
    if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
    {
        m_AppRestartAssist->insertToMap(APP_VXLAN_REMOTE_VNI_TABLE_NAME, key, fvVector, false);
        return;
    }
    
    m_imetTable.set(key, fvVector);
    return;
}

void FdbSync::imetDelRoute(struct nl_addr *vtep, string vlan_str, uint32_t vni)
{
    char buf[MAX_ADDR_SIZE + 1] = {0};
    string vlan_id = "Vlan" + vlan_str;
    string key = vlan_id + ":" + nl_addr2str(vtep, buf, sizeof(buf));

    if (!checkDelImet(key, vni))
    {
        return;
    }

    SWSS_LOG_INFO("%sIMET Del route key:%s vtep:%s %s", 
            (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress()) ? "WARM-RESTART:" : "",
            key.c_str(), nl_addr2str(vtep, buf, sizeof(buf)), vlan_id.c_str());

    std::vector<FieldValueTuple> fvVector;
    FieldValueTuple f("vni", to_string(vni));
    fvVector.push_back(f);

    // If warmstart is in progress, we take all netlink changes into the cache map
    if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
    {
        m_AppRestartAssist->insertToMap(APP_VXLAN_REMOTE_VNI_TABLE_NAME, key, fvVector, true);
        return;
    }
    
    m_imetTable.del(key);
    return;
}

void FdbSync::macDelVxlanDB(string key)
{
    std::vector<FieldValueTuple> fvVector;
    string type = m_mac[key].type;
    string vni = to_string(m_mac[key].vni);
    string ifname = m_mac[key].ifname;

    FieldValueTuple t("type", type);
    FieldValueTuple v("vni", vni);
    FieldValueTuple f("ifname", ifname);

    if (m_mac[key].nhtype == FdbDest::VTEP)
    {
        // VTEP destination
        string vtep = m_mac[key].nexthop_value;
        FieldValueTuple nh("remote_vtep", vtep);
        fvVector.push_back(nh);
        SWSS_LOG_NOTICE("VXLAN_FDB_TABLE: DEL_KEY %s vtep:%s type:%s vni:%s",
                        key.c_str(), vtep.c_str(), type.c_str(), vni.c_str());
    }
    else if (m_mac[key].nhtype == FdbDest::NEXTHOPGROUP)
    {
        // Nexthop group destination
        string nexthop_group = m_mac[key].nexthop_value;
        FieldValueTuple nh("nexthop_group", nexthop_group);
        fvVector.push_back(nh);
        SWSS_LOG_NOTICE("VXLAN_FDB_TABLE: DEL_KEY %s nexthop_group:%s type:%s vni:%s",
                        key.c_str(), nexthop_group.c_str(), type.c_str(), vni.c_str());
    }
    else if (m_mac[key].nhtype == FdbDest::IFNAME)
    {
        // Interface name destination
        string ifname = m_mac[key].nexthop_value;
        FieldValueTuple nh("ifname", ifname);
        fvVector.push_back(nh);
        SWSS_LOG_INFO("VXLAN_FDB_TABLE: DEL_KEY %s ifname:%s type:%s vni:%s",
                        key.c_str(), ifname.c_str(), type.c_str(), vni.c_str());
    }

    fvVector.push_back(t);
    fvVector.push_back(v);
    fvVector.push_back(f);

    // If warmstart is in progress, we take all netlink changes into the cache map
    if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
    {
        m_AppRestartAssist->insertToMap(APP_VXLAN_FDB_TABLE_NAME, key, fvVector, true);
        return;
    }
    
    m_fdbTable.del(key);
    return;

}

void FdbSync::macAddVxlan(string key, struct nl_addr *vtep, string type, uint32_t vni, string intf_name,
     string nexthop_group, FdbDest dest_type)
{
    std::vector<FieldValueTuple> fvVector;
    string svni = to_string(vni);

    /*
     * A MAC whose destination type changes is deleted first, so the field of the old
     * destination does not linger; a set of the same field overwrites it. During a warm
     * restart every change goes through the reconcile cache instead: a direct delete
     * there removes an entry that the cache then finds unchanged and never sets again.
     */
    auto existing = m_mac.find(key);
    bool replace = existing != m_mac.end() &&
                   existing->second.nhtype != dest_type &&
                   !(m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress());

    // The new destination takes ownership through the normal complete-row
    // replacement below (or the warm reconciliation cache). A late peer DEL
    // must not retain authority over that replacement.
    m_kernelL3Pins.erase(key);
    m_kernelL3WarmBaseline.erase(key);

    /* Update the DB with Vxlan MAC */
    m_mac[key].type = type;
    m_mac[key].vni = vni;
    m_mac[key].ifname = intf_name;

    FieldValueTuple fv_type("type", type);
    FieldValueTuple fv_vni("vni", svni);

    if (dest_type == FdbDest::NEXTHOPGROUP)
    {
        if (replace)
            m_fdbTable.del(key);
        m_mac[key].nhtype = FdbDest::NEXTHOPGROUP;
        m_mac[key].nexthop_value = nexthop_group;
        FieldValueTuple nh("nexthop_group", nexthop_group);
        fvVector.push_back(nh);
        SWSS_LOG_INFO("VXLAN_FDB_TABLE: ADD_KEY %s nexthop_group:%s type:%s vni:%s ifname:%s",
                      key.c_str(), nexthop_group.c_str(), type.c_str(), svni.c_str(), intf_name.c_str());
    }
    else if (dest_type == FdbDest::VTEP)
    {
        if (replace)
            m_fdbTable.del(key);
        char buf[MAX_ADDR_SIZE + 1] = {0};
        m_mac[key].nhtype = FdbDest::VTEP;
        string svtep = nl_addr2str(vtep, buf, sizeof(buf));
        m_mac[key].nexthop_value = svtep;
        FieldValueTuple nh("remote_vtep", svtep);
        fvVector.push_back(nh);
        SWSS_LOG_INFO("VXLAN_FDB_TABLE: ADD_KEY %s vtep:%s type:%s vni:%s ifname:%s",
                      key.c_str(), svtep.c_str(), type.c_str(), svni.c_str(), intf_name.c_str());
    }
    else if (dest_type == FdbDest::IFNAME)
    {
        if (replace)
            m_fdbTable.del(key);
        m_mac[key].nhtype = FdbDest::IFNAME;
        m_mac[key].nexthop_value = intf_name;
        FieldValueTuple fv_ifname("ifname", intf_name);
        fvVector.push_back(fv_ifname);
        SWSS_LOG_INFO("VXLAN_FDB_TABLE: ADD_KEY %s ifname:%s type:%s vni:%s ifname:%s",
                      key.c_str(), intf_name.c_str(), type.c_str(), svni.c_str(), intf_name.c_str());
    } else {
        SWSS_LOG_ERROR("VXLAN_FDB_TABLE: dest_type:%d is invalid, ADD_KEY %s type:%s vni:%s ifname:%s",
                static_cast<int>(dest_type), key.c_str(), type.c_str(), svni.c_str(), intf_name.c_str());
        return;
    }

    fvVector.push_back(fv_type);
    fvVector.push_back(fv_vni);

    // If warmstart is in progress, we take all netlink changes into the cache map
    if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
    {
        m_AppRestartAssist->insertToMap(APP_VXLAN_FDB_TABLE_NAME, key, fvVector, false);
        return;
    }
    
    m_fdbTable.set(key, fvVector);

    return;
}

void FdbSync::macDelVxlan(string key)
{
    // A remote/VXLAN DEL is not withdrawal of a local pure-L3 peer lease.
    // That path validates its original ifindex/master before releasing it.
    if (m_kernelL3Pins.count(key))
    {
        return;
    }
    if (m_mac.find(key) != m_mac.end())
    {
        if (m_mac[key].nhtype == FdbDest::VTEP)
        {
            SWSS_LOG_INFO("DEL_KEY %s vtep:%s type:%s vni:%s ifname:%s", key.c_str(),
                           m_mac[key].nexthop_value.c_str(), m_mac[key].type.c_str(),
                           to_string(m_mac[key].vni).c_str(), m_mac[key].ifname.c_str());
        }
        else if (m_mac[key].nhtype == FdbDest::NEXTHOPGROUP)
        {
            SWSS_LOG_INFO("DEL_KEY %s nexthop:%s type:%s vni:%s ifname:%s", key.c_str(),
                           m_mac[key].nexthop_value.c_str(), m_mac[key].type.c_str(),
                           to_string(m_mac[key].vni).c_str(), m_mac[key].ifname.c_str());
        }
        else if (m_mac[key].nhtype == FdbDest::IFNAME)
        {
            SWSS_LOG_INFO("DEL_KEY %s ifname:%s type:%s vni:%s", key.c_str(),
                           m_mac[key].nexthop_value.c_str(), m_mac[key].type.c_str(),
                           to_string(m_mac[key].vni).c_str());
        }
        else {
            SWSS_LOG_ERROR("DEL_KEY %s type: %s vni:%s ifname:%s, entry nhtype is invalid, nhtype: %d", key.c_str(),
                m_mac[key].type.c_str(), to_string(m_mac[key].vni).c_str(), m_mac[key].ifname.c_str(), static_cast<int>(m_mac[key].nhtype));

        }
        macDelVxlanDB(key);
        m_mac.erase(key);
    } else {
        SWSS_LOG_DEBUG("DEL_KEY %s ignored; entry is not present in VXLAN FDB cache", key.c_str());
    }
}


void FdbSync::processCfgVxlanMapEntry(const KeyOpFieldsValuesTuple &entry)
{
    const auto &key = kfvKey(entry);
    auto old = m_l2VniMaps.find(key);
    if (old != m_l2VniMaps.end())
    {
        auto count = m_l2VniVlans.find(old->second);
        if (count != m_l2VniVlans.end() && --count->second == 0)
        {
            m_l2VniVlans.erase(count);
        }
        m_l2VniMaps.erase(old);
    }
    if (kfvOp(entry) != SET_COMMAND)
    {
        return;
    }
    for (const auto &field : kfvFieldsValues(entry))
    {
        if (fvField(field) != "vlan" || fvValue(field).empty())
        {
            continue;
        }
        const auto &vlan = fvValue(field);
        m_l2VniMaps[key] = vlan;
        ++m_l2VniVlans[vlan];
        // L2 EVPN now owns this VLAN. Do not retain pure-L3 peer authority.
        for (auto pin = m_kernelL3Pins.begin(); pin != m_kernelL3Pins.end(); )
        {
            const string pinKey = pin->first;
            ++pin;
            if (pinKey.compare(0, vlan.size() + 1, vlan + ":") == 0)
            {
                releaseKernelL3Pin(pinKey);
            }
        }
        break;
    }
}

void FdbSync::processCfgVxlanMap()
{
    deque<KeyOpFieldsValuesTuple> entries;
    m_cfgVxlanMapTable.pops(entries);
    for (const auto &entry : entries) processCfgVxlanMapEntry(entry);
}

bool FdbSync::validKernelL3Port(int ifindex, int master, const string &vlan)
{
    auto port = m_kernelL3Links.find(ifindex), bridge = m_kernelL3Links.find(master);
    if (port == m_kernelL3Links.end() || bridge == m_kernelL3Links.end() ||
        (port->second.kind != "team" && port->second.kind != "bond") ||
        port->second.master != master || bridge->second.kind != "bridge")
        return false;
    if (m_l2VniVlans.count(vlan))
    {
        return false;
    }
    vector<FieldValueTuple> fields;
    return m_cfgPortChannelRead.get(port->second.name, fields) &&
        m_cfgVlanRead.get(vlan, fields) &&
        m_cfgVlanMemberRead.get(vlan + "|" + port->second.name, fields);
}

bool FdbSync::restoreKernelL3Owner(const string &key, const KernelL3Pin &pin)
{
    // A plain local FDB event is not provenance. Cold replay additionally
    // requires this producer's durable prior-peer lease and matching topology.
    string owner, port, vni, type, remote;
    if (!m_fdbTableRead.hget(key, "kernel_l3vni_sync", owner) || owner != "true" ||
        !m_fdbTableRead.hget(key, "ifname", port) || port != pin.port ||
        !m_fdbTableRead.hget(key, "vni", vni) || vni != "0" ||
        !m_fdbTableRead.hget(key, "type", type) ||
        (type != "static" && type != "dynamic") ||
        m_fdbTableRead.hget(key, "remote_vtep", remote) ||
        m_fdbTableRead.hget(key, "nexthop_group", remote))
        return false;
    string statePort, stateType;
    if (m_fdbStateTableRead.hget(key, "port", statePort) &&
        (!m_fdbStateTableRead.hget(key, "type", stateType) ||
         statePort != pin.port || stateType != "dynamic"))
        return false;
    return true;
}

void FdbSync::publishKernelL3Pin(const string &key, const KernelL3Pin &pin)
{
    // SONiC-local ownership marker: type carries static peer versus dynamic
    // local stage, while the marker prevents FdbOrch from adopting an unrelated
    // producer's local ifname row as this kernel sync-MAC lease.
    vector<FieldValueTuple> fields{{"ifname", pin.port}, {"vni", "0"},
        {"type", pin.stage == KernelL3Stage::Peer ? "static" : "dynamic"},
        {"kernel_l3vni_sync", "true"}};
    m_mac[key] = {FdbDest::IFNAME, pin.stage == KernelL3Stage::Peer ? "static" : "dynamic",
                  0, pin.port, pin.port};
    if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
    {
        if (!m_kernelL3WarmBaseline.count(key))
        {
            m_fdbTableRead.get(key, m_kernelL3WarmBaseline[key]);
        }
        m_AppRestartAssist->insertToMap(APP_VXLAN_FDB_TABLE_NAME, key, fields, false);
    }
    else
        m_fdbTable.set(key, fields);
}

void FdbSync::releaseKernelL3Pin(const string &key)
{
    auto pin = m_kernelL3Pins.find(key);
    if (pin == m_kernelL3Pins.end())
    {
        return;
    }
    if (!m_fpmMacSync)
    {
        m_appPipeline->flush();
        // A cached lease is not authority over a row another producer or a
        // newer stage has replaced. Revalidate the current APP identity.
        string owner, port, type, vni, remote;
        auto owns = [&](Table &table) {
            return table.hget(key, "kernel_l3vni_sync", owner) && owner == "true" &&
                table.hget(key, "ifname", port) && port == pin->second.port &&
                table.hget(key, "type", type) &&
                type == (pin->second.stage == KernelL3Stage::Peer ? "static" : "dynamic") &&
                table.hget(key, "vni", vni) && vni == "0" &&
                !table.hget(key, "remote_vtep", remote) && !table.hget(key, "nexthop_group", remote);
        };
        const bool owned = owns(m_fdbTableRead);
        if (m_AppRestartAssist && m_AppRestartAssist->isWarmStartInProgress())
        {
            vector<FieldValueTuple> current;
            bool exists = m_fdbTableRead.get(key, current);
            auto baseline = m_kernelL3WarmBaseline.find(key);
            bool unchanged = false;
            if (baseline != m_kernelL3WarmBaseline.end())
            {
                auto before = baseline->second, now = current;
                sort(before.begin(), before.end());
                sort(now.begin(), now.end());
                unchanged = before == now;
            }
            if (owned || unchanged || !exists)
            {
                // Also cancel our queued SET, even when it is not in APP yet.
                m_AppRestartAssist->insertToMap(APP_VXLAN_FDB_TABLE_NAME, key, {}, true);
            }
            else
            {
                // Do not let our earlier queued SET resurrect over a replacement.
                // Preserve exactly the replacement already present in APP.
                m_AppRestartAssist->insertToMap(APP_VXLAN_FDB_TABLE_NAME, key, current, false);
            }
        }
        else
        {
            const bool queued = owns(m_fdbPendingRead);
            vector<FieldValueTuple> pending, current;
            const bool pendingExists = m_fdbPendingRead.get(key, pending);
            const bool exists = m_fdbTableRead.get(key, current);
            // A newer pending producer row takes precedence over our old APP
            // lease. Conversely, cancel our own queued SET even before POP.
            if ((!pendingExists || queued) && (owned || queued))
            {
                m_fdbTable.del(key);
                if (!owned && exists && !restoreKernelL3Owner(key, pin->second))
                {
                    m_fdbTable.set(key, current);
                }
            }
        }
    }
    auto cached = m_mac.find(key);
    if (cached != m_mac.end() && cached->second.nhtype == FdbDest::IFNAME &&
        cached->second.vni == 0 && cached->second.nexthop_value == pin->second.port)
        m_mac.erase(cached);
    m_kernelL3WarmBaseline.erase(key);
    m_kernelL3Pins.erase(pin);
}

bool FdbSync::handleKernelL3Pin(struct nlmsghdr *h, struct rtattr **tb)
{
    const auto *nm = static_cast<const struct ndmsg *>(NLMSG_DATA(h));
    // The VXLAN cache is populated only by actual VXLAN link messages.
    // Its Zebra routes (including DELs) must retain the existing dispatch.
    if (m_intf_info.count(nm->ndm_ifindex))
    {
        return false;
    }
    if (nm->ndm_family != AF_BRIDGE ||
        !tb[NDA_LLADDR] || RTA_PAYLOAD(tb[NDA_LLADDR]) != 6 ||
        !tb[NDA_VLAN] || RTA_PAYLOAD(tb[NDA_VLAN]) != 2 ||
        !tb[NDA_PROTOCOL] || RTA_PAYLOAD(tb[NDA_PROTOCOL]) != 1 ||
        *static_cast<const uint8_t *>(RTA_DATA(tb[NDA_PROTOCOL])) != RTPROT_ZEBRA)
        return false;
    const auto *mac = static_cast<const uint8_t *>(RTA_DATA(tb[NDA_LLADDR]));
    if ((mac[0] & 1) || !(mac[0]|mac[1]|mac[2]|mac[3]|mac[4]|mac[5]))
    {
        return false;
    }
    uint16_t vid;
    memcpy(&vid, RTA_DATA(tb[NDA_VLAN]), sizeof(vid));
    if (!vid || vid > 4094)
    {
        return false;
    }
    string vlan = "Vlan" + to_string(vid), key = vlan + ":" + MacAddress(mac).to_string();
    auto owner = m_kernelL3Pins.find(key);
    int master = 0;
    if (tb[NDA_MASTER])
    {
        if (RTA_PAYLOAD(tb[NDA_MASTER]) != 4)
        {
            return true;
        }
        memcpy(&master, RTA_DATA(tb[NDA_MASTER]), sizeof(master));
    }
    if (h->nlmsg_type == RTM_DELNEIGH)
    {
        // Linux DEL need not retain NUD_NOARP. Never match only on MAC/VLAN:
        // delayed old-port/old-bridge deletes must not revoke the new owner.
        if (owner != m_kernelL3Pins.end() && owner->second.ifindex == nm->ndm_ifindex &&
            (!master || master == owner->second.master)) releaseKernelL3Pin(key);
        return true;
    }
    if (!validKernelL3Port(nm->ndm_ifindex, master, vlan) ||
        tb[NDA_DST] || tb[NDA_NH_ID] || m_mclag_remote_fdb_mac.count(key))
        return true;
    vector<FieldValueTuple> mclag;
    if (m_mclagStateRead.get(key, mclag) || m_fpmMacSync)
    {
        return true;
    }
    // FRR's pure-L3 peer-sync MAC is a Zebra NOARP pin on the local bond.
    // When local learning replaces the remote neighbor, FRR unpins that MAC
    // with a plain dynamic ADD. Keep the same producer lease across this
    // transition so FdbOrch can hand ownership to local hardware learning.
    KernelL3Pin pin{nm->ndm_ifindex, master, m_kernelL3Links.at(nm->ndm_ifindex).name,
                    (nm->ndm_state & NUD_NOARP) ? KernelL3Stage::Peer : KernelL3Stage::Local};
    if (pin.stage == KernelL3Stage::Peer)
    {
        if (nm->ndm_state & (NUD_PERMANENT | NUD_INCOMPLETE | NUD_FAILED))
        {
            return true;
        }
        string statePort, stateType;
        if (m_fdbStateTableRead.hget(key, "port", statePort) &&
            m_fdbStateTableRead.hget(key, "type", stateType) && stateType == "dynamic")
            return true; // Hardware-local ownership is authoritative.
        vector<FieldValueTuple> row;
        if (owner == m_kernelL3Pins.end() && m_fdbTableRead.get(key, row) &&
            !restoreKernelL3Owner(key, pin)) return true;
    }
    else
    {
        if (nm->ndm_state & (NUD_PERMANENT | NUD_INCOMPLETE | NUD_FAILED))
        {
            return true;
        }
        if (owner != m_kernelL3Pins.end())
        {
            if (owner->second.ifindex != pin.ifindex || owner->second.master != pin.master)
            {
                return true;
            }
        }
        else if (!restoreKernelL3Owner(key, pin))
        {
            return true;
        }
    }
    m_kernelL3Pins[key] = pin;
    if (!m_fpmMacSync)
    {
        publishKernelL3Pin(key, pin);
    }
    return true;
}

void FdbSync::onMsgNbr(int nlmsg_type, struct nl_object *obj, struct nlmsghdr *h)
{
    char buf[MAX_ADDR_SIZE + 1] = {0};
    char macStr[MAX_ADDR_SIZE + 1] = {0};
    struct rtnl_neigh *neigh = (struct rtnl_neigh *)obj;
    struct rtattr *tb[NDA_MAX + 1] = {0};
    struct ndmsg *nm;
    int vlan = 0, ifindex = 0;
    uint32_t vni = 0;
    string nexthop_group = "0";
    nl_addr *vtep_addr = nullptr;
    string ifname;
    string key;
    bool delete_key = false;
    size_t str_loc = string::npos;
    string type = "";
    string vlan_id = "";
    bool isVxlanIntf = false;
    FdbDest dest_type = FdbDest::UNKNOWN;
    bool is_imet_mac = false;

    if ((nlmsg_type != RTM_NEWNEIGH) && (nlmsg_type != RTM_GETNEIGH) &&
        (nlmsg_type != RTM_DELNEIGH))
    {
        return;
    }

    /* Parse raw attributes to extract NDA_NH_ID and NDA_FLAGS_EXT */
    nm = (struct ndmsg *)NLMSG_DATA(h);
    int attr_len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(*nm)));
    struct rtattr *rta = (struct rtattr *)(void *)((char *)nm + NLMSG_ALIGN(sizeof(*nm)));
    for (; RTA_OK(rta, attr_len); rta = RTA_NEXT(rta, attr_len))
    {
        if (rta->rta_type <= NDA_MAX)
            tb[rta->rta_type] = rta;
    }

    if (handleKernelL3Pin(h, tb))
    {
        return;
    }

    int state = rtnl_neigh_get_state(neigh);
    if ((nlmsg_type == RTM_DELNEIGH) || (state == NUD_INCOMPLETE) ||
        (state == NUD_FAILED))
    {
        delete_key = true;
    }

    /* Only MAC route is to be supported */
    if (rtnl_neigh_get_family(neigh) != AF_BRIDGE)
    {
        return;
    }

    nl_addr2str(rtnl_neigh_get_lladdr(neigh), macStr, MAX_ADDR_SIZE);

    /*
     * Detect IMET routes early (MAC 00:00:00:00:00:00) so we can ensure
     * proper handling throughout the function, particularly for DEL messages
     * which need NDA_DST extracted even on RTM_DELNEIGH.
     */
    if (MacAddress(macStr) == MacAddress("00:00:00:00:00:00"))
    {
        is_imet_mac = true;
    }

    if (tb[NDA_NH_ID])
    {
        nexthop_group = std::to_string(*(uint32_t *)RTA_DATA(tb[NDA_NH_ID]));
        if (nexthop_group != "0")
        {
            dest_type = FdbDest::NEXTHOPGROUP;
        }
    }

    ifindex = rtnl_neigh_get_ifindex(neigh);
    if (m_intf_info.find(ifindex) != m_intf_info.end())
    {
        isVxlanIntf = true;
        ifname = m_intf_info[ifindex].ifname;
    }

    if (isVxlanIntf == false && !is_imet_mac)
    {
        if (nlmsg_type == RTM_NEWNEIGH)
        {
            int vid = rtnl_neigh_get_vlan(neigh);
            if (state & NUD_PERMANENT)
            {
                updateMclagRemoteMacPort(ifindex, vid, macStr);
            }
        }

        if (nlmsg_type != RTM_DELNEIGH)
        {
            return;
        }
    }
    else
    {
        /* If this is for vnet bridge vxlan interface, then return */
        if (ifname.find(VXLAN_BR_IF_NAME_PREFIX) != string::npos)
        {
            return;
        }

        /* VxLan netdevice should be in <name>-<vlan-id> format */
        str_loc = ifname.rfind("-");
        if (str_loc == string::npos)
        {
            return;
        }

        vlan_id = "Vlan" + ifname.substr(str_loc+1,  std::string::npos);
        vni = m_intf_info[ifindex].vni;
    }


    if (isVxlanIntf == false && !is_imet_mac)
    {
        vlan = rtnl_neigh_get_vlan(neigh);
        if (m_isEvpnNvoExist)
        {
            macRefreshStateDB(vlan, macStr);
        }
        return;
    }

    /*
     * dest_type is not required for delete messages. It is skipped so that the
     * bridge fdb delete goes through as it does not contain the NDA_DST attribute.
     *
     * Except for IMET routes which need the NDA_DST information to construct
     * the correct VXLAN_REMOTE_VNI_TABLE key for deletion.
     *
     * VTEP can only be applicable if dest_type is not NEXTHOPGROUP
     */
    if ((nlmsg_type != RTM_DELNEIGH && dest_type != FdbDest::NEXTHOPGROUP) ||
        is_imet_mac)
    {
        vtep_addr = rtnl_neigh_get_dst(neigh);
        if (vtep_addr == NULL)
        {
            SWSS_LOG_INFO("Remote VTEP MAC sent without NDA_DST attribute");
            return;
        }
        else
        {
            SWSS_LOG_INFO("Tunnel IP %s", nl_addr2str(vtep_addr, buf, sizeof(buf)));
            dest_type = FdbDest::VTEP;
        }
    }

    if (state & NUD_NOARP)
    {
        /* This is a static route */
        type = "static";
    }
    else
    {
        type = "dynamic";
    }

    /* Handling IMET routes */
    if (is_imet_mac)
    {
        string vlan_str = ifname.substr(str_loc+1, string::npos);

        if (!delete_key)
        {
            imetAddRoute(vtep_addr, vlan_str, vni);
        }
        else
        {
            /* For IMET deletes, vtep_addr is NULL because RTM_DELNEIGH messages
             * lack the NDA_DST attribute. We cannot construct the key without the
             * VTEP address, so skip the delete operation. IMET routes will be
             * cleaned up when the interface goes down or through other means. */
            if (vtep_addr != NULL)
            {
                imetDelRoute(vtep_addr, vlan_str, vni);
            }
            else
            {
                SWSS_LOG_INFO("Skipping IMET delete for vlan %s vni %u - VTEP address not available in delete message",
                              vlan_str.c_str(), vni);
            }
        }
        return;
    }

    key += vlan_id;
    key += ":";
    key += macStr;

    /*
     * Only unicast MACs move to the FPM channel. IMET/remote-VNI handling
     * above still comes from the kernel, so the gate cannot sit on the whole
     * neighbour path.
     */
    if (m_fpmMacSync)
    {
        SWSS_LOG_INFO("Ignore kernel remote MAC, MAC sync runs over FPM, key %s", key.c_str());
        return;
    }

    if (!delete_key)
    {
        macAddVxlan(key, vtep_addr, type, vni, ifname, nexthop_group, dest_type);
    }
    else
    {
        macDelVxlan(key);
    }
    return;
}

void FdbSync::onMsgLink(int nlmsg_type, struct nl_object *obj)
{
    struct rtnl_link *link;
    char *ifname = NULL;
    char *nil = "NULL";
    int ifindex;
    unsigned int vni;

    link = (struct rtnl_link *)obj;
    ifname = rtnl_link_get_name(link);
    ifindex = rtnl_link_get_ifindex(link);
    if (nlmsg_type == RTM_DELLINK)
    {
        for (auto it = m_kernelL3Pins.begin(); it != m_kernelL3Pins.end(); )
        {
            if (it->second.ifindex == ifindex || it->second.master == ifindex)
            {
                const string key = it->first;
                ++it;
                releaseKernelL3Pin(key);
            }
            else ++it;
        }
        m_kernelL3Links.erase(ifindex);
        return;
    }
    const char *kind = rtnl_link_get_type(link);
    auto previous = m_kernelL3Links.find(ifindex);
    if (kind || previous != m_kernelL3Links.end())
    {
        KernelL3Link current = previous == m_kernelL3Links.end() ?
            KernelL3Link{"", "", 0} : previous->second;
        if (ifname)
        {
            current.name = ifname;
        }
        if (kind)
        {
            current.kind = kind;
        }
        // get_master()==0 alone cannot distinguish an omitted attribute from
        // an explicit detach. The public libnl attribute list preserves that.
        char attributes[1024] = {};
        const string present = "," + string(nl_object_attr_list(obj, attributes, sizeof(attributes))) + ",";
        if (present.find(",master,") != string::npos)
        {
            current.master = rtnl_link_get_master(link);
        }
        if (previous != m_kernelL3Links.end() &&
            (previous->second.name != current.name || previous->second.kind != current.kind ||
             previous->second.master != current.master))
        {
            for (auto it = m_kernelL3Pins.begin(); it != m_kernelL3Pins.end(); )
            {
                if (it->second.ifindex == ifindex || it->second.master == ifindex)
                {
                    const string key = it->first;
                    ++it;
                    releaseKernelL3Pin(key);
                }
                else ++it;
            }
        }
        m_kernelL3Links[ifindex] = current;
    }
    if (rtnl_link_is_vxlan(link) == 0)
    {
        return;
    }

    if (rtnl_link_vxlan_get_id(link, &vni) != 0)
    {
        SWSS_LOG_INFO("Op:%d VxLAN dev:%s index:%d vni:%d. Not found", nlmsg_type, ifname? ifname: nil, ifindex, vni);
        return;
    }
    SWSS_LOG_INFO("Op:%d VxLAN dev %s index:%d vni:%d", nlmsg_type, ifname? ifname: nil, ifindex, vni);
    if (nlmsg_type == RTM_NEWLINK)
    {
        m_intf_info[ifindex].vni    =  vni;
        m_intf_info[ifindex].ifname =  ifname;
    }
    return;
}

void FdbSync::onMsg(int nlmsg_type, struct nl_object *obj)
{
    if (nlmsg_type != RTM_NEWLINK && nlmsg_type != RTM_DELLINK)
    {
        SWSS_LOG_DEBUG("netlink: unhandled event: %d", nlmsg_type);
        return;
    }
    onMsgLink(nlmsg_type, obj);
}

void FdbSync::onMsgNhg(struct nlmsghdr *msg)
{
    if (!m_isEvpnNvoExist)
    {
        SWSS_LOG_DEBUG("EVPN NVO is not configured, skipping L2 nexthop group message");
        return;
    }

    struct nhmsg *nhm = (struct nhmsg *)NLMSG_DATA(msg);
    int len = (int)(msg->nlmsg_len - NLMSG_LENGTH(sizeof(*nhm)));

    uint32_t nhid = 0;
    bool has_gateway = false;
    bool has_group = false;
    bool has_oif = false;
    struct in_addr v4addr;
    struct in6_addr v6addr;
    struct nexthop_grp *grp = NULL;
    int grp_count = 0;

    memset(&v4addr, 0, sizeof(v4addr));
    memset(&v6addr, 0, sizeof(v6addr));

    struct rtattr *rta = (struct rtattr *)(void *)((char *)nhm + NLMSG_ALIGN(sizeof(*nhm)));

    for (; RTA_OK(rta, len); rta = RTA_NEXT(rta, len))
    {
        switch (rta->rta_type)
        {
        case NHA_ID:
            nhid = *(uint32_t *)RTA_DATA(rta);
            break;
        case NHA_GATEWAY:
            has_gateway = true;
            if (nhm->nh_family == AF_INET)
            {
                memcpy(&v4addr, RTA_DATA(rta), sizeof(struct in_addr));
            }
            else if (nhm->nh_family == AF_INET6)
            {
                memcpy(&v6addr, RTA_DATA(rta), sizeof(struct in6_addr));
            }
            break;
        case NHA_GROUP:
            has_group = true;
            grp = (struct nexthop_grp *)RTA_DATA(rta);
            grp_count = (int)(RTA_PAYLOAD(rta) / sizeof(struct nexthop_grp));
            break;
        case NHA_OIF:
            has_oif = true;
            break;
        case NHA_FDB:
            /* Flag attribute, no data to extract */
            break;
        default:
            break;
        }
    }

    if (msg->nlmsg_type == RTM_NEWNEXTHOP)
    {
        /* Drop messages with OIF (not an L2 NHG we care about) */
        if (has_oif)
        {
            SWSS_LOG_INFO("NHG %u has OIF, dropping", nhid);
            return;
        }

        if (has_gateway)
        {
            char ip_str[INET6_ADDRSTRLEN] = {0};

            if (nhm->nh_family == AF_INET)
            {
                inet_ntop(AF_INET, &v4addr, ip_str, sizeof(ip_str));

                /* Filter out IPv4 link-local addresses (169.254.x.x) */
                if ((ntohl(v4addr.s_addr) & 0xFFFF0000) == 0xA9FE0000)
                {
                    SWSS_LOG_INFO("NHG %u has link-local IPv4 address %s, dropping", nhid, ip_str);
                    return;
                }
            }
            else if (nhm->nh_family == AF_INET6)
            {
                inet_ntop(AF_INET6, &v6addr, ip_str, sizeof(ip_str));

                /* Filter out IPv6 link-local addresses (fe80::) */
                if (v6addr.s6_addr[0] == 0xfe && (v6addr.s6_addr[1] & 0xc0) == 0x80)
                {
                    SWSS_LOG_INFO("NHG %u has link-local IPv6 address %s, dropping", nhid, ip_str);
                    return;
                }
            }
            else
            {
                SWSS_LOG_INFO("NHG %u has unsupported address family %d, dropping", nhid, nhm->nh_family);
                return;
            }

            std::string ip_string(ip_str);

            /* Write to L2_NEXTHOP_GROUP_TABLE */
            std::vector<FieldValueTuple> fvVector;
            FieldValueTuple fv("remote_vtep", ip_string);
            fvVector.push_back(fv);
            m_l2NhgTable.set(to_string(nhid), fvVector);

            /* Store in internal map */
            l2_nhg_info info;
            info.type = L2_NHG_TYPE_VTEP;
            info.vtep_ip = ip_string;
            m_l2NhgMap[nhid] = info;

            SWSS_LOG_INFO("L2_NEXTHOP_GROUP_TABLE: ADD nhid=%u remote_vtep=%s", nhid, ip_string.c_str());
        }
        else if (has_group && grp != NULL && grp_count > 0)
        {
            /* Validate all member IDs exist in the internal map */
            std::vector<uint32_t> member_ids;
            for (int i = 0; i < grp_count; i++)
            {
                if (m_l2NhgMap.find(grp[i].id) == m_l2NhgMap.end())
                {
                    SWSS_LOG_INFO("NHG %u references unknown member %u, dropping", nhid, grp[i].id);
                    return;
                }
                member_ids.push_back(grp[i].id);
            }

            /* Build comma-separated member ID string */
            std::string nhg_str;
            for (size_t i = 0; i < member_ids.size(); i++)
            {
                if (i > 0) nhg_str += ",";
                nhg_str += to_string(member_ids[i]);
            }

            /* Write to L2_NEXTHOP_GROUP_TABLE */
            std::vector<FieldValueTuple> fvVector;
            FieldValueTuple fv("nexthop_group", nhg_str);
            fvVector.push_back(fv);
            m_l2NhgTable.set(to_string(nhid), fvVector);

            /* Store in internal map */
            l2_nhg_info info;
            info.type = L2_NHG_TYPE_GROUP;
            info.member_ids = member_ids;
            m_l2NhgMap[nhid] = info;

            SWSS_LOG_INFO("L2_NEXTHOP_GROUP_TABLE: ADD nhid=%u nexthop_group=%s", nhid, nhg_str.c_str());
        }
    }
    else if (msg->nlmsg_type == RTM_DELNEXTHOP)
    {
        if (m_l2NhgMap.find(nhid) == m_l2NhgMap.end())
        {
            SWSS_LOG_DEBUG(
                "L2_NEXTHOP_GROUP_TABLE: DEL nhid=%u ignored; entry is not present in L2 NHG cache",
                nhid);
            return;
        }

        /* Delete from L2_NEXTHOP_GROUP_TABLE */
        m_l2NhgTable.del(to_string(nhid));
        m_l2NhgMap.erase(nhid);

        SWSS_LOG_INFO("L2_NEXTHOP_GROUP_TABLE: DEL nhid=%u", nhid);

        /* Update any GROUP entries that reference this deleted NHG ID */
        std::vector<uint32_t> groups_to_delete;

        for (auto &entry : m_l2NhgMap)
        {
            if (entry.second.type != L2_NHG_TYPE_GROUP)
                continue;

            auto &members = entry.second.member_ids;
            auto it = std::find(members.begin(), members.end(), nhid);
            if (it == members.end())
                continue;

            /* Remove this member from the group */
            members.erase(it);

            if (members.empty())
            {
                /* Group is now empty, mark for deletion */
                groups_to_delete.push_back(entry.first);
            }
            else
            {
                /* Update the group's table entry with remaining members */
                std::string nhg_str;
                for (size_t i = 0; i < members.size(); i++)
                {
                    if (i > 0) nhg_str += ",";
                    nhg_str += to_string(members[i]);
                }

                std::vector<FieldValueTuple> fvVector;
                FieldValueTuple fv("nexthop_group", nhg_str);
                fvVector.push_back(fv);
                m_l2NhgTable.set(to_string(entry.first), fvVector);

                SWSS_LOG_INFO("L2_NEXTHOP_GROUP_TABLE: UPDATE nhid=%u nexthop_group=%s", entry.first, nhg_str.c_str());
            }
        }

        /* Delete empty groups */
        for (auto gid : groups_to_delete)
        {
            m_l2NhgTable.del(to_string(gid));
            m_l2NhgMap.erase(gid);
            SWSS_LOG_INFO("L2_NEXTHOP_GROUP_TABLE: DEL empty group nhid=%u", gid);
        }
    }
}

void FdbSync::onMsgRaw(struct nlmsghdr *h)
{
    if (!h)
    {
        SWSS_LOG_ERROR("Received NULL message");
        return;
    }

    SWSS_LOG_INFO("onMsgRaw: Received message type: %d", h->nlmsg_type);

    if (h->nlmsg_type == RTM_NEWNEXTHOP || h->nlmsg_type == RTM_DELNEXTHOP)
    {
        int len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(struct nhmsg)));
        if (len < 0)
        {
            SWSS_LOG_ERROR("%s: Message received from netlink is of a broken size %d %zu",
                           __PRETTY_FUNCTION__, h->nlmsg_len,
                           (size_t)NLMSG_LENGTH(sizeof(struct nhmsg)));
            return;
        }
        onMsgNhg(h);
    }
    else if (h->nlmsg_type == RTM_NEWNEIGH || h->nlmsg_type == RTM_DELNEIGH)
    {
        struct rtnl_neigh *neigh;
        int ret = rtnl_neigh_parse(h, &neigh);
        if (ret != 0)
        {
            SWSS_LOG_ERROR("%s: Failed to parse neighbor netlink message, ret=%d, type=%d",
                           __PRETTY_FUNCTION__, ret, h->nlmsg_type);
            return;
        }
        onMsgNbr(h->nlmsg_type, (nl_object *)neigh, h);
        rtnl_neigh_put(neigh);
    }
}
