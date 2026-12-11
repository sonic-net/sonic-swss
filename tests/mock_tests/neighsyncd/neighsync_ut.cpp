#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <cstring>
#include <linux/neighbour.h>
#include <memory>
#include <net/if.h>
#include <netlink/addr.h>
#include <netlink/msg.h>
#include <netlink/route/link.h>
#include <netlink/route/neighbour.h>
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
        Table peerSwitchTable(m_configDb.get(), CFG_PEER_SWITCH_TABLE_NAME);
        peerSwitchTable.set("peer_switch_hostname", {{"address_ipv4", "10.0.0.1"}});
        m_sync->m_isDualToR = true;
    }

    void enableLinkLocal(const std::string& table, const std::string& key)
    {
        Table configTable(m_configDb.get(), table);
        configTable.set(key, {{"ipv6_use_link_local_only", "enable"}});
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

TEST_F(NeighSyncTest, BareEthernetLinkLocalEnabled)
{
    enableLinkLocal(CFG_INTF_TABLE_NAME, "Ethernet0");
    EXPECT_TRUE(m_sync->isLinkLocalEnabled("Ethernet0"));
}

TEST_F(NeighSyncTest, BarePortChannelLinkLocalEnabled)
{
    enableLinkLocal(CFG_LAG_INTF_TABLE_NAME, "PortChannel10");
    EXPECT_TRUE(m_sync->isLinkLocalEnabled("PortChannel10"));
}

TEST_F(NeighSyncTest, BareVlanLinkLocalEnabled)
{
    enableLinkLocal(CFG_VLAN_INTF_TABLE_NAME, "Vlan100");
    EXPECT_TRUE(m_sync->isLinkLocalEnabled("Vlan100"));
}

TEST_F(NeighSyncTest, LongNameSubInterfacesLinkLocalEnabled)
{
    enableLinkLocal(CFG_VLAN_SUB_INTF_TABLE_NAME, "Ethernet0.10");
    enableLinkLocal(CFG_VLAN_SUB_INTF_TABLE_NAME, "PortChannel1.20");

    EXPECT_TRUE(m_sync->isLinkLocalEnabled("Ethernet0.10"));
    EXPECT_TRUE(m_sync->isLinkLocalEnabled("PortChannel1.20"));
}

TEST_F(NeighSyncTest, ShortNameSubInterfacesLinkLocalEnabled)
{
    enableLinkLocal(CFG_VLAN_SUB_INTF_TABLE_NAME, "Eth0.10");
    enableLinkLocal(CFG_VLAN_SUB_INTF_TABLE_NAME, "Po1.20");

    EXPECT_TRUE(m_sync->isLinkLocalEnabled("Eth0.10"));
    EXPECT_TRUE(m_sync->isLinkLocalEnabled("Po1.20"));
}

TEST_F(NeighSyncTest, SubInterfaceWithoutLinkLocalDisabled)
{
    Table configTable(m_configDb.get(), CFG_VLAN_SUB_INTF_TABLE_NAME);
    configTable.set("Eth0.10", {{"admin_status", "up"}, {"vlan", "10"}});

    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Eth0.10"));
}

TEST_F(NeighSyncTest, SubInterfaceWithDisableValueDisabled)
{
    Table configTable(m_configDb.get(), CFG_VLAN_SUB_INTF_TABLE_NAME);
    configTable.set("Eth0.10", {{"ipv6_use_link_local_only", "disable"}});

    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Eth0.10"));
}

TEST_F(NeighSyncTest, UnconfiguredSubInterfacesLinkLocalDisabled)
{
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Eth0.10"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Ethernet0.10"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Po1.20"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("PortChannel1.20"));
}

TEST_F(NeighSyncTest, SubInterfaceDoesNotUseParentConfiguration)
{
    enableLinkLocal(CFG_INTF_TABLE_NAME, "Ethernet0");
    enableLinkLocal(CFG_LAG_INTF_TABLE_NAME, "PortChannel1");

    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Ethernet0.10"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Eth0.10"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("PortChannel1.20"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Po1.20"));
}

TEST_F(NeighSyncTest, UnsupportedInterfacesLinkLocalDisabled)
{
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("lo"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("eth0"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Bridge"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Loopback0"));
}

TEST_F(NeighSyncTest, NonSonicDottedNamesRejected)
{
    enableLinkLocal(CFG_VLAN_SUB_INTF_TABLE_NAME, "eth0.10");
    enableLinkLocal(CFG_VLAN_SUB_INTF_TABLE_NAME, "lo.10");
    enableLinkLocal(CFG_VLAN_SUB_INTF_TABLE_NAME, "Vlan100.10");

    EXPECT_FALSE(m_sync->isLinkLocalEnabled("eth0.10"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("lo.10"));
    EXPECT_FALSE(m_sync->isLinkLocalEnabled("Vlan100.10"));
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
