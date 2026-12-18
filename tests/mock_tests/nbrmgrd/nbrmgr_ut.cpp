#include "gtest/gtest.h"
#include <iostream>
#include <netlink/netlink.h>
#include <netlink/msg.h>
#include <linux/neighbour.h>
#include <net/if.h>
#include <arpa/inet.h>
#include "../mock_table.h"
#include "warm_restart.h"
#define private public
#include "nbrmgr.h"
#undef private

extern int (*callback)(const std::string &cmd, std::string &stdout);
extern std::vector<std::string> mockCallArgs;

struct CapturedNeighborRequest
{
    int state;
    unsigned int neighborFlags;
    int family;
    int messageFlags;
    int ifindex;
    std::string dst;
};

static std::vector<CapturedNeighborRequest> capturedNeighborRequests;
static std::vector<std::string> operationOrder;
static int mockNlSendResult;
static int mockExecResult;

/*
 * Wrap netlink and interface functions to avoid real kernel interaction.
 * setNeighbor() calls nl_socket_alloc, nl_connect, if_nametoindex, and
 * nl_send_auto. We intercept nl_send_auto to record the call and
 * if_nametoindex to return a dummy index.
 */
extern "C" {

struct nl_sock *__wrap_nl_socket_alloc(void)
{
    /* Return a non-null fake pointer; nl_sock is opaque so cast from raw memory */
    static char fake_sock_mem[256];
    return reinterpret_cast<struct nl_sock *>(fake_sock_mem);
}

int __wrap_nl_connect(struct nl_sock *sk, int protocol)
{
    return 0;
}

int __wrap_nl_send_auto(struct nl_sock *sk, struct nl_msg *msg)
{
    struct nlmsghdr *hdr = nlmsg_hdr(msg);
    struct ndmsg *nd = static_cast<struct ndmsg *>(NLMSG_DATA(hdr));
    char dst[INET6_ADDRSTRLEN] = "";
    struct nlattr *dstAttr = nlmsg_find_attr(hdr, sizeof(struct ndmsg), NDA_DST);
    if (dstAttr)
    {
        inet_ntop(nd->ndm_family, nla_data(dstAttr), dst, sizeof(dst));
    }
    capturedNeighborRequests.push_back(
        {nd->ndm_state, nd->ndm_flags, nd->ndm_family, hdr->nlmsg_flags, nd->ndm_ifindex, dst});
    operationOrder.push_back("netlink");
    return mockNlSendResult;
}

/* Control whether nlmsg_alloc returns NULL to simulate setNeighbor failure */
static bool mock_nlmsg_alloc_fail = false;
/* When positive, only the allocation with this 1-based index fails */
static int mockNlmsgAllocFailAt = 0;
static int mockNlmsgAllocCount = 0;

struct nl_msg *__real_nlmsg_alloc(void);

struct nl_msg *__wrap_nlmsg_alloc(void)
{
    ++mockNlmsgAllocCount;
    if (mock_nlmsg_alloc_fail || mockNlmsgAllocCount == mockNlmsgAllocFailAt)
    {
        return nullptr;
    }
    return __real_nlmsg_alloc();
}

unsigned int __wrap_if_nametoindex(const char *ifname)
{
    /* Return a dummy interface index */
    return 1;
}

}

int noop_cb(const std::string &cmd, std::string &out){
    mockCallArgs.push_back(cmd);
    operationOrder.push_back("ndisc6");
    return mockExecResult;
}

namespace nbrmgr_ut
{
    class TestableNbrMgr : public swss::NbrMgr
    {
    public:
        using swss::NbrMgr::NbrMgr;
        using Orch::getExecutor;
    };

    struct NbrMgrTest : public ::testing::Test
    {
        std::shared_ptr<swss::DBConnector> m_config_db;
        std::shared_ptr<swss::DBConnector> m_app_db;
        std::shared_ptr<swss::DBConnector> m_state_db;

        virtual void SetUp() override
        {
            testing_db::reset();
            m_config_db = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
            m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);

            swss::WarmStart::initialize("nbrmgrd", "swss");

            mockCallArgs.clear();
            capturedNeighborRequests.clear();
            operationOrder.clear();
            mock_nlmsg_alloc_fail = false;
            mockNlmsgAllocFailAt = 0;
            mockNlmsgAllocCount = 0;
            mockNlSendResult = 0;
            mockExecResult = 0;
            callback = noop_cb;
        }

        void processFailedNeighborRequest(TestableNbrMgr& nbrmgr, const std::string& key)
        {
            swss::Table failedNeighTable(m_app_db.get(), APP_NEIGH_FAILED_TABLE_NAME);
            failedNeighTable.set(key, {{"NULL", "NULL"}});
            std::vector<swss::FieldValueTuple> values;
            ASSERT_TRUE(failedNeighTable.get(key, values));

            auto executor = nbrmgr.getExecutor(APP_NEIGH_FAILED_TABLE_NAME);
            ASSERT_NE(executor, nullptr);
            executor->execute();
        }

        void enableDualTor()
        {
            swss::Table peerSwitchTable(m_config_db.get(), CFG_PEER_SWITCH_TABLE_NAME);
            peerSwitchTable.set("peer_switch_hostname", {{"address_ipv4", "10.0.0.1"}});
        }

        bool hasPendingFailedNeighborTask(TestableNbrMgr& nbrmgr)
        {
            auto consumer = dynamic_cast<Consumer *>(nbrmgr.getExecutor(APP_NEIGH_FAILED_TABLE_NAME));
            EXPECT_NE(consumer, nullptr);
            return consumer && !consumer->m_toSync.empty();
        }
    };

    /*
     * Test that when NEIGH_RESOLVE_TABLE is empty at startup,
     * NbrMgr constructs successfully without errors.
     */
    TEST_F(NbrMgrTest, ReconcileEmptyTable)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};

        /* No entries in NEIGH_RESOLVE_TABLE - should construct without issue */
        swss::NbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);

        /* Verify the table is indeed empty */
        swss::Table neighResolveTable(m_app_db.get(), APP_NEIGH_RESOLVE_TABLE_NAME);
        std::vector<std::string> keys;
        neighResolveTable.getKeys(keys);
        ASSERT_TRUE(keys.empty());
    }

    /*
     * Test that pre-existing entries in NEIGH_RESOLVE_TABLE are
     * picked up and processed during NbrMgr construction.
     */
    TEST_F(NbrMgrTest, ReconcilePendingEntries)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};

        /* Pre-populate NEIGH_RESOLVE_TABLE with entries (simulating entries
         * left over from before a restart) */
        swss::Table neighResolveTable(m_app_db.get(), APP_NEIGH_RESOLVE_TABLE_NAME);
        std::vector<swss::FieldValueTuple> fvs;
        fvs.emplace_back("family", "IPv4");
        neighResolveTable.set("Ethernet0:10.0.0.1", fvs);
        neighResolveTable.set("Ethernet4:10.0.0.3", fvs);

        /* Verify entries exist before construction */
        std::vector<std::string> keys;
        neighResolveTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 2u);

        /* Construct NbrMgr - reconciliation should process these entries */
        swss::NbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);

        /* NbrMgr constructor calls setNeighbor for each entry via
         * reconcileNeighResolveTable. Since setNeighbor uses netlink
         * (wrapped here), we verify construction succeeds without error.
         * The entries are resolved via netlink, not removed from the table
         * (orchagent removes them after neighbor is learned). */
    }

    /*
     * Test reconciliation with IPv6 entries.
     */
    TEST_F(NbrMgrTest, ReconcileIPv6Entries)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};

        swss::Table neighResolveTable(m_app_db.get(), APP_NEIGH_RESOLVE_TABLE_NAME);
        std::vector<swss::FieldValueTuple> fvs;
        fvs.emplace_back("family", "IPv6");
        neighResolveTable.set("Ethernet0:2000::2", fvs);
        neighResolveTable.set("Ethernet4:2001::2", fvs);

        swss::NbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);

        /* Verify construction completes - IPv6 entries are reconciled */
    }

    /*
     * Test that entries with invalid key format (no ':' separator)
     * are skipped during reconciliation.
     */
    TEST_F(NbrMgrTest, ReconcileInvalidKeyFormat)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};

        swss::Table neighResolveTable(m_app_db.get(), APP_NEIGH_RESOLVE_TABLE_NAME);
        std::vector<swss::FieldValueTuple> fvs;
        /* Valid entry */
        neighResolveTable.set("Ethernet0:10.0.0.1", fvs);
        /* Invalid entry - no ':' separator */
        neighResolveTable.set("InvalidKeyNoSeparator", fvs);

        std::vector<std::string> keys;
        neighResolveTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 2u);

        /* Should not crash; invalid key is skipped, valid key is processed */
        swss::NbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
    }

    /*
     * Test that setNeighbor failure during reconciliation is handled
     * gracefully (logs warning, continues with remaining entries).
     */
    TEST_F(NbrMgrTest, ReconcileSetNeighborFailure)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};

        swss::Table neighResolveTable(m_app_db.get(), APP_NEIGH_RESOLVE_TABLE_NAME);
        std::vector<swss::FieldValueTuple> fvs;
        neighResolveTable.set("Ethernet0:10.0.0.1", fvs);
        neighResolveTable.set("Ethernet4:10.0.0.3", fvs);

        /* Force nlmsg_alloc to fail, causing setNeighbor to return false */
        mock_nlmsg_alloc_fail = true;

        /* Should not crash; failures are logged as warnings */
        swss::NbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
    }

    TEST_F(NbrMgrTest, ProcessFailedIpv6Neighbor)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        enableDualTor();
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        processFailedNeighborRequest(nbrmgr, "Vlan1000:2001:db8::1");

        ASSERT_EQ(capturedNeighborRequests.size(), 1u);
        EXPECT_EQ(capturedNeighborRequests[0].state, NUD_INCOMPLETE);
        EXPECT_EQ(capturedNeighborRequests[0].neighborFlags, 0u);
        EXPECT_EQ(capturedNeighborRequests[0].family, AF_INET6);
        EXPECT_EQ(capturedNeighborRequests[0].messageFlags & NLM_F_CREATE, 0);
        EXPECT_NE(capturedNeighborRequests[0].messageFlags & NLM_F_REPLACE, 0);
        EXPECT_NE(capturedNeighborRequests[0].messageFlags & NLM_F_ACK, 0);

        ASSERT_EQ(mockCallArgs.size(), 1u);
        EXPECT_EQ(mockCallArgs[0], "/usr/bin/ndisc6 -q -r 1 -w 0 \"2001:db8::1\" \"Vlan1000\"");
        EXPECT_EQ(operationOrder, (std::vector<std::string>{"netlink", "ndisc6"}));
        EXPECT_FALSE(hasPendingFailedNeighborTask(nbrmgr));
    }

    TEST_F(NbrMgrTest, NetlinkSendFailureIsBestEffort)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        enableDualTor();
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        mockNlSendResult = -NLE_FAILURE;
        processFailedNeighborRequest(nbrmgr, "Vlan1000:2001:db8::2");

        ASSERT_EQ(capturedNeighborRequests.size(), 1u);
        EXPECT_TRUE(mockCallArgs.empty());
        EXPECT_EQ(operationOrder, (std::vector<std::string>{"netlink"}));
        EXPECT_FALSE(hasPendingFailedNeighborTask(nbrmgr));
    }

    TEST_F(NbrMgrTest, NoSolicitationResponseIsSuccess)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        enableDualTor();
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        mockExecResult = 2;
        processFailedNeighborRequest(nbrmgr, "Vlan1000:2001:db8::4");

        EXPECT_EQ(capturedNeighborRequests.size(), 1u);
        EXPECT_EQ(mockCallArgs.size(), 1u);
        EXPECT_FALSE(hasPendingFailedNeighborTask(nbrmgr));
    }

    TEST_F(NbrMgrTest, SolicitationExecutionFailureIsBestEffort)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        enableDualTor();
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        mockExecResult = 1;
        processFailedNeighborRequest(nbrmgr, "Vlan1000:2001:db8::5");

        EXPECT_EQ(capturedNeighborRequests.size(), 1u);
        EXPECT_EQ(mockCallArgs.size(), 1u);
        EXPECT_FALSE(hasPendingFailedNeighborTask(nbrmgr));
    }

    TEST_F(NbrMgrTest, RejectsIpv4FailedNeighborRequest)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        enableDualTor();
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        processFailedNeighborRequest(nbrmgr, "Vlan1000:192.0.2.1");

        EXPECT_TRUE(capturedNeighborRequests.empty());
        EXPECT_TRUE(mockCallArgs.empty());
    }

    TEST_F(NbrMgrTest, RejectsMalformedFailedNeighborRequest)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        enableDualTor();
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        processFailedNeighborRequest(nbrmgr, "invalid-key");

        EXPECT_TRUE(capturedNeighborRequests.empty());
        EXPECT_TRUE(mockCallArgs.empty());
    }

    TEST_F(NbrMgrTest, RejectsEmptyInterfaceFailedNeighborRequest)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        enableDualTor();
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        processFailedNeighborRequest(nbrmgr, ":2001:db8::6");

        EXPECT_TRUE(capturedNeighborRequests.empty());
        EXPECT_TRUE(mockCallArgs.empty());
        EXPECT_FALSE(hasPendingFailedNeighborTask(nbrmgr));
    }

    TEST_F(NbrMgrTest, DoesNotSubscribeToFailedNeighborTableOnNonDualTor)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);

        EXPECT_EQ(nbrmgr.getExecutor(APP_NEIGH_FAILED_TABLE_NAME), nullptr);
    }
}

namespace nbrmgr_ut
{
    static void resolveRequest(TestableNbrMgr& nbrmgr, const std::string& key, const std::string& op)
    {
        auto consumer = dynamic_cast<Consumer *>(nbrmgr.getExecutor(APP_NEIGH_RESOLVE_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        consumer->addToSync(std::deque<swss::KeyOpFieldsValuesTuple>{{key, op, {{"mac", "00:11:22:33:44:55"}}}});
        consumer->drain();
        EXPECT_TRUE(consumer->m_toSync.empty());
    }

    /*
     * A resolve request also probes the neighbor: NTF_USE alone solicits nothing for a
     * REACHABLE neighbor, so the second message is NUD_PROBE without NTF_USE, and without
     * NLM_F_CREATE so it cannot create an entry.
     */
    TEST_F(NbrMgrTest, ResolveRequestProbesNeighbor)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        capturedNeighborRequests.clear();

        resolveRequest(nbrmgr, "Vlan1000:10.0.0.5", SET_COMMAND);

        ASSERT_EQ(capturedNeighborRequests.size(), 2u);
        EXPECT_EQ(capturedNeighborRequests[0].state, NUD_DELAY);
        EXPECT_EQ(capturedNeighborRequests[0].neighborFlags, static_cast<unsigned int>(NTF_USE));
        EXPECT_NE(capturedNeighborRequests[0].messageFlags & NLM_F_CREATE, 0);

        EXPECT_EQ(capturedNeighborRequests[1].state, NUD_PROBE);
        EXPECT_EQ(capturedNeighborRequests[1].neighborFlags, 0u);
        EXPECT_EQ(capturedNeighborRequests[1].family, AF_INET);
        EXPECT_EQ(capturedNeighborRequests[1].messageFlags & NLM_F_CREATE, 0);
        EXPECT_NE(capturedNeighborRequests[1].messageFlags & NLM_F_REPLACE, 0);
        EXPECT_NE(capturedNeighborRequests[1].messageFlags & NLM_F_ACK, 0);
        EXPECT_EQ(capturedNeighborRequests[1].ifindex, 1);
        EXPECT_EQ(capturedNeighborRequests[1].dst, "10.0.0.5");
    }

    TEST_F(NbrMgrTest, ResolveRequestProbesIpv6Neighbor)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        capturedNeighborRequests.clear();

        resolveRequest(nbrmgr, "Vlan1000:2001:db8::5", SET_COMMAND);

        ASSERT_EQ(capturedNeighborRequests.size(), 2u);
        EXPECT_EQ(capturedNeighborRequests[1].state, NUD_PROBE);
        EXPECT_EQ(capturedNeighborRequests[1].neighborFlags, 0u);
        EXPECT_EQ(capturedNeighborRequests[1].family, AF_INET6);
        EXPECT_EQ(capturedNeighborRequests[1].messageFlags & NLM_F_CREATE, 0);
        EXPECT_EQ(capturedNeighborRequests[1].dst, "2001:db8::5");
    }

    TEST_F(NbrMgrTest, ResolveRequestDeleteSendsNothing)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        capturedNeighborRequests.clear();

        resolveRequest(nbrmgr, "Vlan1000:10.0.0.6", DEL_COMMAND);

        EXPECT_TRUE(capturedNeighborRequests.empty());
    }

    /* The probe is independent of the resolve message: it is still sent when that one fails. */
    TEST_F(NbrMgrTest, ResolveSendFailureStillProbes)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        capturedNeighborRequests.clear();
        mockNlSendResult = -NLE_FAILURE;

        resolveRequest(nbrmgr, "Vlan1000:10.0.0.7", SET_COMMAND);

        ASSERT_EQ(capturedNeighborRequests.size(), 2u);
        EXPECT_EQ(capturedNeighborRequests[0].state, NUD_DELAY);
        EXPECT_EQ(capturedNeighborRequests[1].state, NUD_PROBE);
        EXPECT_EQ(capturedNeighborRequests[1].dst, "10.0.0.7");
    }

    /* A probe that cannot be built sends nothing more; the resolve message still goes out. */
    TEST_F(NbrMgrTest, ProbeAllocFailureStillResolves)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        capturedNeighborRequests.clear();
        int allocsBefore = mockNlmsgAllocCount;
        mockNlmsgAllocFailAt = allocsBefore + 2;

        resolveRequest(nbrmgr, "Vlan1000:10.0.0.8", SET_COMMAND);

        EXPECT_EQ(mockNlmsgAllocCount, allocsBefore + 2);

        ASSERT_EQ(capturedNeighborRequests.size(), 1u);
        EXPECT_EQ(capturedNeighborRequests[0].state, NUD_DELAY);
        EXPECT_EQ(capturedNeighborRequests[0].neighborFlags, static_cast<unsigned int>(NTF_USE));
        EXPECT_EQ(capturedNeighborRequests[0].dst, "10.0.0.8");
    }

    // The return value covers building and sending the message only; the kernel's reply is not read.
    TEST_F(NbrMgrTest, ProbeNeighborReturnValue)
    {
        std::vector<std::string> cfg_nbr_tables = {CFG_NEIGH_TABLE_NAME};
        TestableNbrMgr nbrmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_nbr_tables);
        capturedNeighborRequests.clear();

        EXPECT_TRUE(nbrmgr.probeNeighbor("Vlan1000", swss::IpAddress("2001:db8::9")));
        ASSERT_EQ(capturedNeighborRequests.size(), 1u);
        EXPECT_EQ(capturedNeighborRequests[0].state, NUD_PROBE);
        EXPECT_EQ(capturedNeighborRequests[0].dst, "2001:db8::9");

        mockNlSendResult = -NLE_FAILURE;
        EXPECT_FALSE(nbrmgr.probeNeighbor("Vlan1000", swss::IpAddress("2001:db8::9")));
        EXPECT_EQ(capturedNeighborRequests.size(), 2u);

        mockNlSendResult = 0;
        mock_nlmsg_alloc_fail = true;
        EXPECT_FALSE(nbrmgr.probeNeighbor("Vlan1000", swss::IpAddress("2001:db8::9")));
        EXPECT_EQ(capturedNeighborRequests.size(), 2u);
    }
}
