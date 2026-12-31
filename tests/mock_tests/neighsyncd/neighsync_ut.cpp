#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <linux/netlink.h>
#include <linux/neighbour.h>
#include <memory>
#include <net/if.h>
#include <netlink/addr.h>
#include <netlink/attr.h>
#include <netlink/errno.h>
#include <netlink/handlers.h>
#include <netlink/msg.h>
#include <netlink/route/link.h>
#include <netlink/route/neighbour.h>
#include <poll.h>
#include <string>
#include <vector>

#include "../mock_table.h"
#include "linkcache.h"
#include "dbconnector.h"
#include "producerstatetable.h"
#include "subscriberstatetable.h"
#include "netmsg.h"
#include "warmRestartAssist.h"

// Limit private-member access to NeighSync rather than its dependencies.
#define private public
#include "neighsyncd/neighsync.h"
#undef private
#include "neighsyncd/linklocalresyncstate.h"
#include "redisutility.h"

using namespace swss;

static std::string mockInterfaceName = "Vlan1000";

namespace swss
{

std::string LinkCache::ifindexToName(int)
{
    return mockInterfaceName;
}

}

namespace
{

enum class DumpResponse
{
    Done,
    Interrupted,
    KernelError,
};

struct CapturedDumpRequest
{
    int type = 0;
    int flags = 0;
    int family = 0;
    int headerIfindex = 0;
    bool hasIfindexAttribute = false;
    uint32_t ifindexAttribute = 0;
};

bool mockInterfaceLookup = false;
bool mockDumpNeighbor = false;
unsigned int mockIfindex = 42;
int mockSendResult = 1;
int mockPollResult = 1;
int mockReceiveResult = 0;
uint32_t mockSequence = 1234;
DumpResponse mockDumpResponse = DumpResponse::Done;
CapturedDumpRequest capturedDumpRequest;
int dumpRequestCount = 0;
nl_recvmsg_msg_cb_t validCallback = nullptr;
void *validCallbackArg = nullptr;
nl_recvmsg_msg_cb_t finishCallback = nullptr;
void *finishCallbackArg = nullptr;
nl_recvmsg_err_cb_t errorCallback = nullptr;
void *errorCallbackArg = nullptr;

void resetDumpMocks()
{
    mockInterfaceLookup = false;
    mockDumpNeighbor = false;
    mockIfindex = 42;
    mockSendResult = 1;
    mockPollResult = 1;
    mockReceiveResult = 0;
    mockSequence = 1234;
    mockDumpResponse = DumpResponse::Done;
    capturedDumpRequest = {};
    dumpRequestCount = 0;
    validCallback = nullptr;
    validCallbackArg = nullptr;
    finishCallback = nullptr;
    finishCallbackArg = nullptr;
    errorCallback = nullptr;
    errorCallbackArg = nullptr;
}

}

extern "C"
{

unsigned int __real_if_nametoindex(const char *ifname);
int __real_nl_cb_set(
    struct nl_cb *cb,
    enum nl_cb_type type,
    enum nl_cb_kind kind,
    nl_recvmsg_msg_cb_t func,
    void *arg);
int __real_nl_cb_err(
    struct nl_cb *cb,
    enum nl_cb_kind kind,
    nl_recvmsg_err_cb_t func,
    void *arg);

unsigned int __wrap_if_nametoindex(const char *ifname)
{
    return mockInterfaceLookup ? mockIfindex : __real_if_nametoindex(ifname);
}

int __wrap_nl_send_auto(struct nl_sock *, struct nl_msg *message)
{
    ++dumpRequestCount;
    auto *header = nlmsg_hdr(message);
    auto *neighbor = static_cast<struct ndmsg *>(NLMSG_DATA(header));
    auto *ifindex = nlmsg_find_attr(header, sizeof(*neighbor), NDA_IFINDEX);
    capturedDumpRequest.type = header->nlmsg_type;
    capturedDumpRequest.flags = header->nlmsg_flags;
    capturedDumpRequest.family = neighbor->ndm_family;
    capturedDumpRequest.headerIfindex = neighbor->ndm_ifindex;
    capturedDumpRequest.hasIfindexAttribute = ifindex != nullptr;
    if (ifindex)
    {
        capturedDumpRequest.ifindexAttribute = nla_get_u32(ifindex);
    }
    header->nlmsg_seq = mockSequence;
    return mockSendResult;
}

int __wrap_nl_cb_set(
    struct nl_cb *cb,
    enum nl_cb_type type,
    enum nl_cb_kind kind,
    nl_recvmsg_msg_cb_t func,
    void *arg)
{
    if (type == NL_CB_VALID)
    {
        validCallback = func;
        validCallbackArg = arg;
    }
    else if (type == NL_CB_FINISH)
    {
        finishCallback = func;
        finishCallbackArg = arg;
    }
    return __real_nl_cb_set(cb, type, kind, func, arg);
}

int __wrap_nl_cb_err(
    struct nl_cb *cb,
    enum nl_cb_kind kind,
    nl_recvmsg_err_cb_t func,
    void *arg)
{
    errorCallback = func;
    errorCallbackArg = arg;
    return __real_nl_cb_err(cb, kind, func, arg);
}

int __wrap_poll(struct pollfd *, nfds_t, int)
{
    return mockPollResult;
}

int __wrap_nl_recvmsgs(struct nl_sock *, struct nl_cb *)
{
    if (mockReceiveResult < 0)
    {
        return mockReceiveResult;
    }

    if (mockDumpResponse == DumpResponse::KernelError)
    {
        struct sockaddr_nl address = {};
        struct nlmsgerr error = {};
        error.error = -EINVAL;
        return errorCallback(&address, &error, errorCallbackArg);
    }

    if (mockDumpNeighbor)
    {
        std::unique_ptr<struct nl_msg, decltype(&nlmsg_free)> neighbor(nlmsg_alloc(), nlmsg_free);
        if (!neighbor)
        {
            return -NLE_NOMEM;
        }
        auto *header = nlmsg_put(neighbor.get(), NL_AUTO_PORT, mockSequence,
                                 RTM_NEWNEIGH, sizeof(struct ndmsg), NLM_F_MULTI);
        if (!header)
        {
            return -NLE_NOMEM;
        }
        auto *message = static_cast<struct ndmsg *>(NLMSG_DATA(header));
        memset(message, 0, sizeof(*message));
        message->ndm_family = AF_INET6;
        message->ndm_ifindex = static_cast<int>(mockIfindex);
        message->ndm_state = NUD_PERMANENT;
        message->ndm_type = RTN_UNICAST;
        struct in6_addr address = {};
        inet_pton(AF_INET6, "fe80::2", &address);
        const unsigned char mac[] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        if (nla_put(neighbor.get(), NDA_DST, sizeof(address), &address) < 0 ||
            nla_put(neighbor.get(), NDA_LLADDR, sizeof(mac), mac) < 0)
        {
            return -NLE_NOMEM;
        }
        validCallback(neighbor.get(), validCallbackArg);
    }

    std::unique_ptr<struct nl_msg, decltype(&nlmsg_free)> message(nlmsg_alloc(), nlmsg_free);
    int flags = NLM_F_MULTI;
    if (mockDumpResponse == DumpResponse::Interrupted)
    {
        flags |= NLM_F_DUMP_INTR;
    }
    auto *header = nlmsg_put(
        message.get(), NL_AUTO_PORT, mockSequence, NLMSG_DONE, 0, flags);
    if (!header)
    {
        return -NLE_NOMEM;
    }
    return finishCallback(message.get(), finishCallbackArg);
}

}

namespace
{

struct RtnlNeighDeleter
{
    void operator()(struct rtnl_neigh *neigh) const
    {
        rtnl_neigh_put(neigh);
    }
};

using RtnlNeighPtr = std::unique_ptr<struct rtnl_neigh, RtnlNeighDeleter>;

struct NlMsgDeleter
{
    void operator()(struct nl_msg *msg) const
    {
        nlmsg_free(msg);
    }
};

using NlMsgPtr = std::unique_ptr<struct nl_msg, NlMsgDeleter>;

RtnlNeighPtr createNeighbor(int family, const std::string& ip, int state)
{
    NlMsgPtr msg(nlmsg_alloc());
    if (!msg)
    {
        return nullptr;
    }

    struct nlmsghdr *hdr = nlmsg_put(
        msg.get(), NL_AUTO_PORT, NL_AUTO_SEQ, RTM_NEWNEIGH, sizeof(struct ndmsg), NLM_F_REQUEST);
    if (!hdr)
    {
        return nullptr;
    }

    struct ndmsg *nd = static_cast<struct ndmsg *>(NLMSG_DATA(hdr));
    memset(nd, 0, sizeof(*nd));
    nd->ndm_family = static_cast<unsigned char>(family);
    nd->ndm_ifindex = static_cast<int>(if_nametoindex("lo"));
    nd->ndm_state = static_cast<unsigned short>(state);
    nd->ndm_type = RTN_UNICAST;

    size_t addressLength = family == AF_INET ? sizeof(struct in_addr) : sizeof(struct in6_addr);
    struct rtattr *dst = static_cast<struct rtattr *>(
        nlmsg_reserve(msg.get(), RTA_LENGTH(addressLength), NLMSG_ALIGNTO));
    if (!dst)
    {
        return nullptr;
    }

    dst->rta_type = NDA_DST;
    dst->rta_len = static_cast<unsigned short>(RTA_LENGTH(addressLength));
    if (inet_pton(family, ip.c_str(), RTA_DATA(dst)) != 1)
    {
        return nullptr;
    }

    const unsigned char mac[] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    struct rtattr *lladdr = static_cast<struct rtattr *>(
        nlmsg_reserve(msg.get(), RTA_LENGTH(sizeof(mac)), NLMSG_ALIGNTO));
    if (!lladdr)
    {
        return nullptr;
    }

    lladdr->rta_type = NDA_LLADDR;
    lladdr->rta_len = static_cast<unsigned short>(RTA_LENGTH(sizeof(mac)));
    memcpy(RTA_DATA(lladdr), mac, sizeof(mac));

    struct rtnl_neigh *neigh = nullptr;
    if (rtnl_neigh_parse(nlmsg_hdr(msg.get()), &neigh) < 0)
    {
        return nullptr;
    }

    return RtnlNeighPtr(neigh);
}

class NeighSyncTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        resetDumpMocks();
        testing_db::reset();
        mockInterfaceName = "Vlan1000";
        m_appDb = std::make_shared<DBConnector>("APPL_DB", 0);
        m_stateDb = std::make_shared<DBConnector>("STATE_DB", 0);
        m_configDb = std::make_shared<DBConnector>("CONFIG_DB", 0);
        m_pipeline = std::make_shared<RedisPipeline>(m_appDb.get());
        m_sync = std::make_unique<NeighSync>(
            m_pipeline.get(), m_stateDb.get(), m_configDb.get(), m_appDb.get());
    }

    void enableDualTor()
    {
        m_sync.reset();
        Table peerSwitchTable(m_configDb.get(), CFG_PEER_SWITCH_TABLE_NAME);
        peerSwitchTable.set("peer_switch_hostname", {{"address_ipv4", "10.0.0.1"}});
        // PEER_SWITCH is read once during NeighSync startup.
        m_sync = std::make_unique<NeighSync>(
            m_pipeline.get(), m_stateDb.get(), m_configDb.get(), m_appDb.get());
    }

    bool failedNeighborExists(const std::string& ip, std::vector<FieldValueTuple>* fields = nullptr)
    {
        Table failedNeighborTable(m_appDb.get(), APP_NEIGH_FAILED_TABLE_NAME);
        std::vector<std::string> keys;
        failedNeighborTable.getKeys(keys);
        const std::string suffix = ":" + ip;

        for (const auto& key : keys)
        {
            std::vector<FieldValueTuple> values;
            if (key.size() >= suffix.size() &&
                key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0 &&
                failedNeighborTable.get(key, values))
            {
                if (fields)
                {
                    *fields = values;
                }
                return true;
            }
        }

        return false;
    }

    // the neighbor's interface (lo, see createNeighbor) becomes a VLAN bound to the given VRF
    void bindNeighborInterfaceToVrf(const std::string& vrf)
    {
        const int vrfIndex = 4242;
        struct nl_cache *cache = nullptr;
        ASSERT_EQ(nl_cache_alloc_name("route/link", &cache), 0);

        struct rtnl_link *vlan = rtnl_link_alloc();
        rtnl_link_set_ifindex(vlan, static_cast<int>(if_nametoindex("lo")));
        rtnl_link_set_name(vlan, mockInterfaceName.c_str());
        rtnl_link_set_master(vlan, vrfIndex);
        ASSERT_EQ(nl_cache_add(cache, OBJ_CAST(vlan)), 0);
        rtnl_link_put(vlan);

        struct rtnl_link *master = rtnl_link_alloc();
        rtnl_link_set_ifindex(master, vrfIndex);
        rtnl_link_set_name(master, vrf.c_str());
        ASSERT_EQ(nl_cache_add(cache, OBJ_CAST(master)), 0);
        rtnl_link_put(master);

        if (m_sync->m_link_cache)
        {
            nl_cache_free(m_sync->m_link_cache);
        }
        m_sync->m_link_cache = cache;
        m_sync->m_isEvpnNvoExist = true;
    }

    std::shared_ptr<DBConnector> m_appDb;
    std::shared_ptr<DBConnector> m_stateDb;
    std::shared_ptr<DBConnector> m_configDb;
    std::shared_ptr<RedisPipeline> m_pipeline;
    std::unique_ptr<NeighSync> m_sync;
};

TEST_F(NeighSyncTest, SubPortLinkLocalUsesOwnConfigurationTable)
{
    Table subInterfaces(m_configDb.get(), CFG_VLAN_SUB_INTF_TABLE_NAME);
    Table interfaces(m_configDb.get(), CFG_INTF_TABLE_NAME);
    Table lags(m_configDb.get(), CFG_LAG_INTF_TABLE_NAME);
    Table neighbors(m_appDb.get(), APP_NEIGH_TABLE_NAME);
    interfaces.set("Ethernet0", {{"ipv6_use_link_local_only", "enable"}});
    lags.set("PortChannel1", {{"ipv6_use_link_local_only", "enable"}});

    for (const std::string name : {"Ethernet0.100", "PortChannel1.100", "Eth0.100", "Po1.100"})
    {
        mockInterfaceName = name;
        const std::string key = name + ":fe80::2";
        auto neigh = createNeighbor(AF_INET6, "fe80::2", NUD_PERMANENT);
        ASSERT_TRUE(neigh.get() != nullptr);
        auto *object = reinterpret_cast<struct nl_object *>(neigh.get());
        std::vector<FieldValueTuple> fields;

        // Neither parent mode nor a duplicate legacy row enables a sub-port.
        interfaces.set(name, {{"ipv6_use_link_local_only", "enable"}});
        lags.set(name, {{"ipv6_use_link_local_only", "enable"}});
        m_sync->onMsg(RTM_NEWNEIGH, object);
        EXPECT_FALSE(neighbors.get(key, fields));

        subInterfaces.set(name, {{"ipv6_use_link_local_only", "disable"}});
        m_sync->onMsg(RTM_NEWNEIGH, object);
        EXPECT_FALSE(neighbors.get(key, fields));
        subInterfaces.set(name, {{"ipv6_use_link_local_only", "enable"}});
        m_sync->onMsg(RTM_NEWNEIGH, object);
        EXPECT_TRUE(neighbors.get(key, fields));
        m_sync->onMsg(RTM_DELNEIGH, object);
        EXPECT_FALSE(neighbors.get(key, fields));
        subInterfaces.del(name);
        interfaces.del(name);
        lags.del(name);
    }
}

TEST_F(NeighSyncTest, ReplaysSubPortNeighborAfterWrongTableEnable)
{
    mockInterfaceLookup = true;
    mockDumpNeighbor = true;
    mockInterfaceName = "Ethernet0.100";
    LinkLocalResyncState state;
    Table subInterfaces(m_configDb.get(), CFG_VLAN_SUB_INTF_TABLE_NAME);
    Table interfaces(m_configDb.get(), CFG_INTF_TABLE_NAME);
    Table neighbors(m_appDb.get(), APP_NEIGH_TABLE_NAME);
    const std::string key = mockInterfaceName + ":fe80::2";
    const std::deque<KeyOpFieldsValuesTuple> enable = {{
        mockInterfaceName, SET_COMMAND, {{"ipv6_use_link_local_only", "enable"}},
    }};
    const auto replayPending = [&]() {
        const auto pending = state.getPendingInterfaces();
        for (const auto &interface : pending)
        {
            if (m_sync->resyncLinkLocalNeighbors(interface))
            {
                state.markResyncComplete(interface);
            }
        }
    };

    subInterfaces.set(mockInterfaceName, {{"ipv6_use_link_local_only", "disable"}});
    interfaces.set(mockInterfaceName, {{"ipv6_use_link_local_only", "enable"}});
    state.process(CFG_INTF_TABLE_NAME, enable);
    replayPending();
    EXPECT_EQ(dumpRequestCount, 0);
    std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(neighbors.get(key, fields));

    subInterfaces.set(mockInterfaceName, {{"ipv6_use_link_local_only", "enable"}});
    state.process(CFG_VLAN_SUB_INTF_TABLE_NAME, enable);
    replayPending();
    EXPECT_EQ(dumpRequestCount, 1);
    EXPECT_TRUE(neighbors.get(key, fields));
}

TEST_F(NeighSyncTest, LinkLocalModeUsesOnlyAuthoritativeTableForEachInterfaceFamily)
{
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"Ethernet0", CFG_INTF_TABLE_NAME}, {"PortChannel1", CFG_LAG_INTF_TABLE_NAME},
        {"Vlan100", CFG_VLAN_INTF_TABLE_NAME}, {"Ethernet0.100", CFG_VLAN_SUB_INTF_TABLE_NAME},
        {"PortChannel1.100", CFG_VLAN_SUB_INTF_TABLE_NAME},
        {"Eth0.100", CFG_VLAN_SUB_INTF_TABLE_NAME}, {"Po1.100", CFG_VLAN_SUB_INTF_TABLE_NAME},
        {"lo", ""},
    };
    Table neighbors(m_appDb.get(), APP_NEIGH_TABLE_NAME);
    for (const auto &param : cases)
    {
        SCOPED_TRACE(param.first);
        mockInterfaceName = param.first;
        auto neighbor = createNeighbor(AF_INET6, "fe80::2", NUD_PERMANENT);
        ASSERT_TRUE(neighbor.get() != nullptr);
        const auto key = param.first + ":fe80::2";
        for (const bool enabled : {true, false})
        {
            for (const std::string name : {CFG_INTF_TABLE_NAME, CFG_LAG_INTF_TABLE_NAME,
                                          CFG_VLAN_INTF_TABLE_NAME, CFG_VLAN_SUB_INTF_TABLE_NAME})
            {
                Table table(m_configDb.get(), name);
                table.set(param.first, {{"ipv6_use_link_local_only",
                    (name == param.second) == enabled ? "enable" : "disable"}});
            }
            m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neighbor.get()));
            std::vector<FieldValueTuple> fields;
            EXPECT_EQ(neighbors.get(key, fields), enabled && !param.second.empty());
            neighbors.del(key);
        }
        for (const std::string name : {CFG_INTF_TABLE_NAME, CFG_LAG_INTF_TABLE_NAME,
                                      CFG_VLAN_INTF_TABLE_NAME, CFG_VLAN_SUB_INTF_TABLE_NAME})
        {
            Table table(m_configDb.get(), name);
            table.del(param.first);
        }
    }
}

TEST_F(NeighSyncTest, PublishesDualTorFailedIpv6Neighbor)
{
    enableDualTor();
    auto neigh = createNeighbor(AF_INET6, "2001:db8::1", NUD_FAILED);
    ASSERT_TRUE(neigh.get() != nullptr);
    EXPECT_EQ(rtnl_neigh_get_family(neigh.get()), AF_INET6);
    EXPECT_EQ(rtnl_neigh_get_state(neigh.get()), NUD_FAILED);

    Table peerSwitchTable(m_configDb.get(), CFG_PEER_SWITCH_TABLE_NAME);
    std::vector<std::string> peerSwitchKeys;
    peerSwitchTable.getKeys(peerSwitchKeys);
    ASSERT_EQ(peerSwitchKeys.size(), 1u);

    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neigh.get()));

    std::vector<FieldValueTuple> fields;
    ASSERT_TRUE(failedNeighborExists("2001:db8::1", &fields));
    ASSERT_EQ(fields.size(), 1u);
    EXPECT_EQ(fvField(fields[0]), "NULL");
    EXPECT_EQ(fvValue(fields[0]), "NULL");
}

TEST_F(NeighSyncTest, FiltersUnsupportedFailedNeighborEvents)
{
    enableDualTor();

    auto ipv4 = createNeighbor(AF_INET, "192.0.2.1", NUD_FAILED);
    ASSERT_TRUE(ipv4.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(ipv4.get()));

    auto incomplete = createNeighbor(AF_INET6, "2001:db8::2", NUD_INCOMPLETE);
    ASSERT_TRUE(incomplete.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(incomplete.get()));

    EXPECT_FALSE(failedNeighborExists("192.0.2.1"));
    EXPECT_FALSE(failedNeighborExists("2001:db8::2"));
}

TEST_F(NeighSyncTest, KeepsFailedNeighborEntryWhileIncomplete)
{
    enableDualTor();
    auto failed = createNeighbor(AF_INET6, "2001:db8::3", NUD_FAILED);
    ASSERT_TRUE(failed.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(failed.get()));
    ASSERT_TRUE(failedNeighborExists("2001:db8::3"));

    auto incomplete = createNeighbor(AF_INET6, "2001:db8::3", NUD_INCOMPLETE);
    ASSERT_TRUE(incomplete.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(incomplete.get()));

    EXPECT_TRUE(failedNeighborExists("2001:db8::3"));
}

TEST_F(NeighSyncTest, RemovesFailedNeighborEntryWhenResolved)
{
    enableDualTor();
    auto failed = createNeighbor(AF_INET6, "2001:db8::4", NUD_FAILED);
    ASSERT_TRUE(failed.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(failed.get()));
    ASSERT_TRUE(failedNeighborExists("2001:db8::4"));

    auto reachable = createNeighbor(AF_INET6, "2001:db8::4", NUD_REACHABLE);
    ASSERT_TRUE(reachable.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(reachable.get()));

    EXPECT_FALSE(failedNeighborExists("2001:db8::4"));
}

TEST_F(NeighSyncTest, RemovesFailedNeighborEntryWhenDeleted)
{
    enableDualTor();
    auto failed = createNeighbor(AF_INET6, "2001:db8::5", NUD_FAILED);
    ASSERT_TRUE(failed.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(failed.get()));
    ASSERT_TRUE(failedNeighborExists("2001:db8::5"));

    auto deleted = createNeighbor(AF_INET6, "2001:db8::5", NUD_FAILED);
    ASSERT_TRUE(deleted.get() != nullptr);
    m_sync->onMsg(RTM_DELNEIGH, reinterpret_cast<struct nl_object *>(deleted.get()));

    EXPECT_FALSE(failedNeighborExists("2001:db8::5"));
}

TEST_F(NeighSyncTest, RemovesFailedNeighborEntryWhenDeletedBeforeConsumed)
{
    enableDualTor();
    auto failed = createNeighbor(AF_INET6, "2001:db8::8", NUD_FAILED);
    ASSERT_TRUE(failed.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(failed.get()));

    // Deleting a resolved neighbor reports NUD_FAILED immediately followed by
    // RTM_DELNEIGH, before nbrmgrd consumes the published entry. The mock
    // producer writes straight to the table, so hide the entry to model that.
    Table failedNeighborTable(m_appDb.get(), APP_NEIGH_FAILED_TABLE_NAME);
    failedNeighborTable.del("Vlan1000:2001:db8::8");
    ASSERT_FALSE(failedNeighborExists("2001:db8::8"));
    testing_db::resetOperationCounters();

    auto deleted = createNeighbor(AF_INET6, "2001:db8::8", NUD_FAILED);
    ASSERT_TRUE(deleted.get() != nullptr);
    m_sync->onMsg(RTM_DELNEIGH, reinterpret_cast<struct nl_object *>(deleted.get()));

    EXPECT_EQ(testing_db::getProducerDelCount(APP_NEIGH_FAILED_TABLE_NAME), 1u);
}

TEST_F(NeighSyncTest, DoesNotRemoveMissingFailedNeighborEntryWhenResolved)
{
    enableDualTor();
    testing_db::resetOperationCounters();

    auto reachable = createNeighbor(AF_INET6, "2001:db8::9", NUD_REACHABLE);
    ASSERT_TRUE(reachable.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(reachable.get()));

    EXPECT_EQ(testing_db::getProducerDelCount(APP_NEIGH_FAILED_TABLE_NAME), 0u);
}

TEST_F(NeighSyncTest, DoesNotRemoveMissingFailedNeighborEntryOnNonVlanDelete)
{
    enableDualTor();
    mockInterfaceName = "PortChannel101";
    testing_db::resetOperationCounters();

    auto deleted = createNeighbor(AF_INET6, "2001:db8:3::2", NUD_FAILED);
    ASSERT_TRUE(deleted.get() != nullptr);
    m_sync->onMsg(RTM_DELNEIGH, reinterpret_cast<struct nl_object *>(deleted.get()));

    EXPECT_EQ(testing_db::getProducerDelCount(APP_NEIGH_FAILED_TABLE_NAME), 0u);
}

TEST_F(NeighSyncTest, DoesNotPublishFailedIpv6NeighborWithoutDualTor)
{
    auto neigh = createNeighbor(AF_INET6, "2001:db8::6", NUD_FAILED);
    ASSERT_TRUE(neigh.get() != nullptr);

    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neigh.get()));

    EXPECT_FALSE(failedNeighborExists("2001:db8::6"));
}

TEST_F(NeighSyncTest, DoesNotEnableDualTorForPeerSwitchAddedAfterStartup)
{
    Table peerSwitchTable(m_configDb.get(), CFG_PEER_SWITCH_TABLE_NAME);
    peerSwitchTable.set("peer_switch_hostname", {{"address_ipv4", "10.0.0.1"}});
    auto neigh = createNeighbor(AF_INET6, "2001:db8::8", NUD_FAILED);
    ASSERT_TRUE(neigh.get() != nullptr);

    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neigh.get()));

    EXPECT_FALSE(failedNeighborExists("2001:db8::8"));
}

TEST_F(NeighSyncTest, KeepsDualTorModeWhenPeerSwitchRemovedAfterStartup)
{
    enableDualTor();
    Table peerSwitchTable(m_configDb.get(), CFG_PEER_SWITCH_TABLE_NAME);
    peerSwitchTable.del("peer_switch_hostname");
    auto neigh = createNeighbor(AF_INET6, "2001:db8::9", NUD_FAILED);
    ASSERT_TRUE(neigh.get() != nullptr);

    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neigh.get()));

    EXPECT_TRUE(failedNeighborExists("2001:db8::9"));
}

TEST_F(NeighSyncTest, DoesNotPublishFailedIpv6NeighborOnNonVlanInterface)
{
    enableDualTor();
    mockInterfaceName = "PortChannel101";
    auto neigh = createNeighbor(AF_INET6, "2001:db8::7", NUD_FAILED);
    ASSERT_TRUE(neigh.get() != nullptr);

    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neigh.get()));

    EXPECT_FALSE(failedNeighborExists("2001:db8::7"));
}

TEST_F(NeighSyncTest, RemovesStaleFailedNeighborOnNonVlanInterface)
{
    enableDualTor();
    mockInterfaceName = "PortChannel101";
    Table failedNeighborTable(m_appDb.get(), APP_NEIGH_FAILED_TABLE_NAME);
    failedNeighborTable.set("PortChannel101:2001:db8:3::1", {{"NULL", "NULL"}});
    ASSERT_TRUE(failedNeighborExists("2001:db8:3::1"));

    auto neigh = createNeighbor(AF_INET6, "2001:db8:3::1", NUD_FAILED);
    ASSERT_TRUE(neigh.get() != nullptr);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neigh.get()));

    EXPECT_FALSE(failedNeighborExists("2001:db8:3::1"));
}

TEST_F(NeighSyncTest, SendsInterfaceFilteredIpv6NeighborDump)
{
    mockInterfaceLookup = true;

    EXPECT_TRUE(m_sync->resyncLinkLocalNeighbors("Ethernet0"));

    EXPECT_EQ(dumpRequestCount, 1);
    EXPECT_EQ(capturedDumpRequest.type, RTM_GETNEIGH);
    EXPECT_EQ(capturedDumpRequest.flags & (NLM_F_REQUEST | NLM_F_DUMP),
              NLM_F_REQUEST | NLM_F_DUMP);
    EXPECT_EQ(capturedDumpRequest.family, AF_INET6);
    EXPECT_EQ(capturedDumpRequest.headerIfindex, 0);
    EXPECT_TRUE(capturedDumpRequest.hasIfindexAttribute);
    EXPECT_EQ(capturedDumpRequest.ifindexAttribute, mockIfindex);
}

TEST_F(NeighSyncTest, DoesNotSendDumpForUnknownInterface)
{
    mockInterfaceLookup = true;
    mockIfindex = 0;

    EXPECT_FALSE(m_sync->resyncLinkLocalNeighbors("Ethernet0"));
    EXPECT_EQ(dumpRequestCount, 0);
}

TEST_F(NeighSyncTest, FailsWhenDumpSendFails)
{
    mockInterfaceLookup = true;
    mockSendResult = -NLE_FAILURE;

    EXPECT_FALSE(m_sync->resyncLinkLocalNeighbors("Ethernet0"));
}

TEST_F(NeighSyncTest, FailsWhenDumpReceiveFails)
{
    mockInterfaceLookup = true;
    mockReceiveResult = -NLE_AGAIN;

    EXPECT_FALSE(m_sync->resyncLinkLocalNeighbors("Ethernet0"));
}

TEST_F(NeighSyncTest, FailsWhenDumpReceiveTimesOut)
{
    mockInterfaceLookup = true;
    mockPollResult = 0;

    EXPECT_FALSE(m_sync->resyncLinkLocalNeighbors("Ethernet0"));
}

TEST_F(NeighSyncTest, FailsWhenDumpIsInterrupted)
{
    mockInterfaceLookup = true;
    mockDumpResponse = DumpResponse::Interrupted;

    EXPECT_FALSE(m_sync->resyncLinkLocalNeighbors("Ethernet0"));
}

TEST_F(NeighSyncTest, FailsWhenKernelRejectsDump)
{
    mockInterfaceLookup = true;
    mockDumpResponse = DumpResponse::KernelError;

    EXPECT_FALSE(m_sync->resyncLinkLocalNeighbors("Ethernet0"));
}

} // namespace

TEST_F(NeighSyncTest, KeepsEvpnRemoteHostRouteForRemoteNeighbor)
{
    ASSERT_NO_FATAL_FAILURE(bindNeighborInterfaceToVrf("Vrf1"));

    ProducerStateTable routeTable(m_pipeline.get(), APP_ROUTE_TABLE_NAME);
    routeTable.set("Vrf1:10.1.0.5", {{"nexthop", "2.2.2.2"}, {"vni_label", "1000"}});

    // zebra installs a remote host's neighbor as NOARP and externally learned
    auto neigh = createNeighbor(AF_INET, "10.1.0.5", NUD_NOARP);
    ASSERT_TRUE(neigh.get() != nullptr);
    rtnl_neigh_set_flags(neigh.get(), NTF_EXT_LEARNED);

    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(neigh.get()));

    std::vector<FieldValueTuple> values;
    Table appRouteTable(m_appDb.get(), APP_ROUTE_TABLE_NAME);
    EXPECT_TRUE(appRouteTable.get("Vrf1:10.1.0.5", values));

    Table appNeighTable(m_appDb.get(), APP_NEIGH_TABLE_NAME);
    EXPECT_TRUE(appNeighTable.get("Vlan1000:10.1.0.5", values));
}

TEST_F(NeighSyncTest, DeletesEvpnHostRouteForLocalNeighbor)
{
    ASSERT_NO_FATAL_FAILURE(bindNeighborInterfaceToVrf("Vrf1"));

    ProducerStateTable routeTable(m_pipeline.get(), APP_ROUTE_TABLE_NAME);
    routeTable.set("Vrf1:10.1.0.6", {{"nexthop", "2.2.2.2"}, {"vni_label", "1000"}});

    // a host that turned local
    auto local = createNeighbor(AF_INET, "10.1.0.6", NUD_REACHABLE);
    ASSERT_TRUE(local.get() != nullptr);
    rtnl_neigh_set_flags(local.get(), NTF_EXT_LEARNED);
    m_sync->onMsg(RTM_NEWNEIGH, reinterpret_cast<struct nl_object *>(local.get()));

    std::vector<FieldValueTuple> values;
    Table appRouteTable(m_appDb.get(), APP_ROUTE_TABLE_NAME);
    EXPECT_FALSE(appRouteTable.get("Vrf1:10.1.0.6", values));

    Table appNeighTable(m_appDb.get(), APP_NEIGH_TABLE_NAME);
    EXPECT_TRUE(appNeighTable.get("Vlan1000:10.1.0.6", values));
}
