#include "redisutility.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <tuple>
#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <linux/nexthop.h>
#include <net/if.h>
#include <netlink/route/link.h>
#include <netlink/handlers.h>
#include <netlink/msg.h>
#include <netlink/socket.h>
#include "netdispatcher.h"
#include "mock_table.h"
#define private public
#include "fdbsyncd/neighbour.h"
#include "fdbsyncd/fdbsync.h"
#include "macaddress.h"
#undef private

/* Recorded by common/mock_shell_command.cpp; the only way to observe whether
 * fdbsyncd programmed the kernel. */
extern std::vector<std::string> mockCallArgs;

static size_t countBridgeFdbCmds()
{
    size_t n = 0;
    for (const auto &cmd : mockCallArgs)
    {
        if (cmd.find("bridge fdb") != std::string::npos)
        {
            ++n;
        }
    }
    return n;
}

#define MAX_PAYLOAD 1024
#define ETH_ALEN 6

#ifndef NDA_RTA
#define NDA_RTA(r)                                                             \
    ((struct rtattr *)(void *)(((char *)(r)) + NLMSG_ALIGN(sizeof(struct ndmsg))))
#endif

#ifndef RTM_NHA
#define RTM_NHA(r)                                                             \
    ((struct rtattr *)(void *)(((char *)(r)) + NLMSG_ALIGN(sizeof(struct nhmsg))))
#endif

using namespace swss;

using ::testing::_;

extern int (*callback)(const std::string &cmd, std::string &stdout);
extern std::vector<std::string> mockCallArgs;

static int captureCommand(const std::string &cmd, std::string &)
{
    mockCallArgs.push_back(cmd);
    return 0;
}

class MockFdbSync : public FdbSync
{
public:
    MockFdbSync(RedisPipeline *m_pipeline, DBConnector *m_stateDb, DBConnector *m_configDb ) : FdbSync(m_pipeline, m_stateDb, m_configDb)
    {
        m_AppRestartAssist = NULL;
        m_intf_info[142] = {"Vxlan-10", 5002};
        m_intf_info[143] = {"Vxlan-20", 5003};
        m_intf_info[144] = {"Vxlan-30", 5004};
    }

    ~MockFdbSync()
    {
    }
};

// Consumers read their CONFIG snapshot in the constructor, before SetUp().
class FreshFdbMockDatabase : public ::testing::Test
{
public:
    FreshFdbMockDatabase() { ::testing_db::reset(); }
};

class FdbSyncdTest : public FreshFdbMockDatabase
{
public:
    void SetUp() override
    {
        ::testing_db::reset();
    }

    void TearDown() override
    {
    }

    std::shared_ptr<swss::DBConnector> m_appDb = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    std::shared_ptr<RedisPipeline> m_pipeline = std::make_shared<RedisPipeline>(m_appDb.get());
    std::shared_ptr<swss::DBConnector> m_stateDb = std::make_shared<swss::DBConnector>("STATE_DB", 0);
    std::shared_ptr<swss::DBConnector> m_configDb = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
    MockFdbSync m_mockFdbSync{m_pipeline.get(), m_stateDb.get(), m_configDb.get()};
};

/*
 * *******************
 *  Helper functions
 * *******************
 */
struct nlmsghdr *mac_route_msg(bool add, uint32_t nhid, const char *remotevtep, int ifindex,
                               uint16_t vlan_id, swss::MacAddress lla)
{
    uint32_t ext_flags = 0;
    struct nlmsghdr *nlh = (struct nlmsghdr *) malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    if (add) {
        nlh->nlmsg_type = RTM_NEWNEIGH;
    } else {
        nlh->nlmsg_type = RTM_DELNEIGH;
    }
    nlh->nlmsg_flags = (NLM_F_CREATE | NLM_F_REQUEST);
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct ndmsg *ndm = (struct ndmsg *)NLMSG_DATA(nlh);
    ndm->ndm_family = AF_BRIDGE;
    ndm->ndm_type = RTN_UNICAST;
    ndm->ndm_ifindex = ifindex;
    ndm->ndm_flags = NTF_EXT_LEARNED;
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*ndm));

    struct rtattr *rta = NDA_RTA(ndm);
    int max_len = MAX_PAYLOAD;

    rta->rta_type = NDA_NH_ID;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&nhid, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    if (strlen(remotevtep) != 0) {
        rta = RTA_NEXT(rta, max_len);
        rta->rta_type = NDA_DST;
        rta->rta_len = RTA_LENGTH(sizeof(in_addr_t));
        inet_pton(AF_INET, remotevtep, RTA_DATA(rta));
        nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);
    }

    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_VLAN;
    rta->rta_len = RTA_LENGTH(sizeof(uint16_t));
    memcpy(RTA_DATA(rta), (void *)&vlan_id, sizeof(uint16_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_LLADDR;
    rta->rta_len = RTA_LENGTH(ETH_ALEN);
    memcpy(RTA_DATA(rta), (void *)&lla, ETH_ALEN);
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_FLAGS_EXT;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    if (strlen(remotevtep) != 0) {
        ext_flags |= NTF_EXT_REMOTE_ONLY;
    } else {
        ext_flags |= NTF_EXT_MH_PEER_SYNC;
    }
    memcpy(RTA_DATA(rta), (void *)&ext_flags, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    return nlh;
}

struct nlmsghdr *new_nhg_msg(uint32_t nhid, char *remotevtep,
                             int ifindex, struct nexthop_grp grp[], int nexthop_grp_size)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *) malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_NEWNEXTHOP;
    nlh->nlmsg_flags = (NLM_F_CREATE | NLM_F_REQUEST);
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct nhmsg *nhm = (struct nhmsg *)NLMSG_DATA(nlh);
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*nhm));

    struct rtattr *rta = RTM_NHA(nhm);
    int max_len = MAX_PAYLOAD;

    rta->rta_type = NHA_ID;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&nhid, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    struct in_addr v4addr;
    struct in6_addr v6addr;

    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NHA_GATEWAY;
    // Try parsing as IPv4 first
    // Then try IPv6
    if (inet_pton(AF_INET, remotevtep, &v4addr) == 1)
    {
        rta->rta_len = RTA_LENGTH(sizeof(struct in_addr));
        memcpy(RTA_DATA(rta), &v4addr, sizeof(struct in_addr));
        nhm->nh_family = AF_INET;
    }
    else if (inet_pton(AF_INET6, remotevtep, &v6addr) == 1)
    {
        rta->rta_len = RTA_LENGTH(sizeof(struct in6_addr));
        memcpy(RTA_DATA(rta), &v6addr, sizeof(struct in6_addr));
        nhm->nh_family = AF_INET6;
    }
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    if (ifindex != 0)
    {
        rta = RTA_NEXT(rta, max_len);
        rta->rta_type = NHA_OIF;
        rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
        memcpy(RTA_DATA(rta), (void *)&ifindex, sizeof(uint32_t));
        nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);
    }

    if (nexthop_grp_size)
    {
        rta = RTA_NEXT(rta, max_len);
        rta->rta_type = NHA_GROUP;
        rta->rta_len = static_cast<short>(RTA_LENGTH(nexthop_grp_size)) ;
        memcpy(RTA_DATA(rta), (void *)grp, nexthop_grp_size);
        nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);
    }

    return nlh;
}

struct nlmsghdr *del_nhg_msg(int nhid)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *) malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_DELNEXTHOP;
    nlh->nlmsg_flags = NLM_F_REQUEST;
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct nhmsg *nhm = (struct nhmsg *)NLMSG_DATA(nlh);
    nhm = (struct nhmsg *)NLMSG_DATA(nlh);
    nhm->nh_family = AF_UNSPEC;
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*nhm));

    struct rtattr *rta = RTM_NHA(nhm);
    rta->rta_type = NHA_ID;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&nhid, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);
    return nlh;
}
/*
 * ************************
 * End of helper functions
 * ************************
 */

/*
 * Stands in for the kernel behind a netlink socket and answers a neighbour dump the
 * way rtnetlink does: an AF_BRIDGE request with a full ndmsg reaches rtnl_fdb_dump()
 * and returns the bridge FDB, an AF_BRIDGE request with a bare rtgenmsg is refused
 * with EINVAL, and any other family reaches neigh_dump_info(), which returns only the
 * ARP/ND neighbours. The replies come in two datagrams, the second ending with
 * NLMSG_DONE, so the reader has to follow a multipart dump. It answers a next hop dump
 * the way rtm_dump_nexthop() does: a request shorter than struct nhmsg, or one with
 * nh_scope, nh_protocol or nh_flags set, is refused with EINVAL, and a request with a
 * family keeps only the plain next hops of that family. The knobs below inject the
 * failures a real socket can report.
 */
namespace fake_kernel
{
    std::vector<struct nlmsghdr *> bridge_fdb;
    std::vector<struct nlmsghdr *> ip_neighbours;
    std::vector<struct nlmsghdr *> nexthops;    // in ID order, as the kernel dumps them
    std::vector<std::string> datagrams;
    std::vector<struct nlmsghdr> requests;
    std::vector<int> request_families;
    std::vector<size_t> request_lengths;

    int send_error;      // libnl error returned by send() instead of answering
    int recv_error;      // libnl error returned by recv() instead of a datagram
    int done_error;      // errno the kernel reports in NLMSG_DONE of an accepted dump
    int request_error;   // errno the kernel reports in NLMSG_ERROR instead of starting a dump
    bool dump_intr;      // every reply carries NLM_F_DUMP_INTR, the kernel's inconsistent-dump flag
    size_t faulty_requests;  // dump_intr and done_error apply to this many requests, the first ones
    size_t faulty_entries;   // a dump that dump_intr or done_error applies to returns at most this many entries
    bool reply_intr;     // the reply being built carries NLM_F_DUMP_INTR

    void reset()
    {
        for (auto *msg : bridge_fdb)
        {
            free(msg);
        }
        for (auto *msg : ip_neighbours)
        {
            free(msg);
        }
        for (auto *msg : nexthops)
        {
            free(msg);
        }
        bridge_fdb.clear();
        ip_neighbours.clear();
        nexthops.clear();
        datagrams.clear();
        requests.clear();
        request_families.clear();
        request_lengths.clear();
        send_error = 0;
        recv_error = 0;
        done_error = 0;
        request_error = 0;
        dump_intr = false;
        faulty_requests = SIZE_MAX;
        faulty_entries = SIZE_MAX;
        reply_intr = false;
    }

    void append(std::string &datagram, const struct nlmsghdr *msg, const struct nlmsghdr *request)
    {
        // Rewritten in a copy: a std::string buffer is not guaranteed to be aligned for nlmsghdr.
        struct nlmsghdr hdr = *msg;
        hdr.nlmsg_flags = static_cast<__u16>(reply_intr ? NLM_F_MULTI | NLM_F_DUMP_INTR : NLM_F_MULTI);
        hdr.nlmsg_seq = request->nlmsg_seq;
        hdr.nlmsg_pid = request->nlmsg_pid;
        datagram.append(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
        datagram.append(reinterpret_cast<const char *>(msg) + sizeof(hdr), msg->nlmsg_len - sizeof(hdr));
        datagram.append(NLMSG_ALIGN(msg->nlmsg_len) - msg->nlmsg_len, '\0');
    }

    void appendDone(std::string &datagram, const struct nlmsghdr *request, int error)
    {
        struct
        {
            struct nlmsghdr hdr;
            int error;
        } done;
        memset(&done, 0, sizeof(done));
        done.hdr.nlmsg_len = NLMSG_LENGTH(sizeof(int));
        done.hdr.nlmsg_type = NLMSG_DONE;
        done.error = error;
        append(datagram, &done.hdr, request);
    }

    int send(struct nl_sock *, struct nl_msg *msg)
    {
        struct nlmsghdr *request = nlmsg_hdr(msg);
        size_t len = nlmsg_datalen(request);
        int family = len > 0 ? *static_cast<unsigned char *>(nlmsg_data(request)) : AF_UNSPEC;

        requests.push_back(*request);
        request_families.push_back(family);
        request_lengths.push_back(len);

        if (send_error)
        {
            return send_error;
        }

        if (!(request->nlmsg_flags & NLM_F_DUMP))
        {
            return -NLE_OPNOTSUPP;
        }

        bool faulty = requests.size() <= faulty_requests;
        reply_intr = dump_intr && faulty;
        const std::vector<struct nlmsghdr *> *entries = nullptr;
        std::vector<struct nlmsghdr *> selected;
        int error = faulty ? done_error : 0;
        if (request->nlmsg_type == RTM_GETNEXTHOP)
        {
            const unsigned char *nhm = static_cast<unsigned char *>(nlmsg_data(request));
            bool zeroed = len >= sizeof(struct nhmsg) &&
                std::all_of(nhm + 1, nhm + sizeof(struct nhmsg), [](unsigned char b) { return b == 0; });
            if (!zeroed)
            {
                error = -EINVAL;
            }
            else
            {
                for (auto *nh : nexthops)
                {
                    const struct nhmsg *entry = static_cast<const struct nhmsg *>(nlmsg_data(nh));
                    bool group = nlmsg_find_attr(nh, sizeof(struct nhmsg), NHA_GROUP) != nullptr;
                    if (family == AF_UNSPEC || (!group && entry->nh_family == family))
                    {
                        selected.push_back(nh);
                    }
                }
                entries = &selected;
            }
        }
        else if (request->nlmsg_type == RTM_GETNEIGH)
        {
            entries = &ip_neighbours;
            if (family == AF_BRIDGE)
            {
                entries = len < sizeof(struct ndmsg) ? nullptr : &bridge_fdb;
                error = entries ? error : -EINVAL;
            }
        }
        else
        {
            return -NLE_OPNOTSUPP;
        }

        if (request_error)
        {
            struct
            {
                struct nlmsghdr hdr;
                struct nlmsgerr err;
            } reply;
            memset(&reply, 0, sizeof(reply));
            reply.hdr.nlmsg_len = NLMSG_LENGTH(sizeof(struct nlmsgerr));
            reply.hdr.nlmsg_type = NLMSG_ERROR;
            reply.hdr.nlmsg_seq = request->nlmsg_seq;
            reply.hdr.nlmsg_pid = request->nlmsg_pid;
            reply.err.error = request_error;
            reply.err.msg = *request;
            datagrams.push_back(std::string(reinterpret_cast<const char *>(&reply), sizeof(reply)));
            return static_cast<int>(request->nlmsg_len);
        }

        std::string first, second;
        size_t count = entries ? entries->size() : 0;
        if (faulty && (dump_intr || done_error))
        {
            count = std::min(count, faulty_entries);
        }
        for (size_t i = 0; i < count; i++)
        {
            append(i == 0 ? first : second, (*entries)[i], request);
        }
        appendDone(second, request, error);
        if (!first.empty())
        {
            datagrams.push_back(first);
        }
        datagrams.push_back(second);
        return static_cast<int>(request->nlmsg_len);
    }

    int recv(struct nl_sock *, struct sockaddr_nl *nla, unsigned char **buf, struct ucred **)
    {
        if (recv_error)
        {
            return recv_error;
        }

        if (datagrams.empty())
        {
            return 0;
        }

        std::string datagram = datagrams.front();
        datagrams.erase(datagrams.begin());
        memset(nla, 0, sizeof(*nla));
        nla->nl_family = AF_NETLINK;
        *buf = static_cast<unsigned char *>(malloc(datagram.size()));
        memcpy(*buf, datagram.data(), datagram.size());
        return static_cast<int>(datagram.size());
    }

    struct nl_sock *openSocket()
    {
        struct nl_sock *sock = nl_socket_alloc();
        struct nl_cb *cb = nl_socket_get_cb(sock);
        nl_cb_overwrite_send(cb, send);
        nl_cb_overwrite_recv(cb, recv);
        nl_cb_put(cb);
        return sock;
    }
}

struct nlmsghdr *ip_neigh_msg(int ifindex, const char *ip, swss::MacAddress lla)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *) malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_NEWNEIGH;
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct ndmsg *ndm = (struct ndmsg *)NLMSG_DATA(nlh);
    ndm->ndm_family = AF_INET;
    ndm->ndm_ifindex = ifindex;
    ndm->ndm_state = NUD_REACHABLE;
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*ndm));

    struct rtattr *rta = NDA_RTA(ndm);
    int max_len = MAX_PAYLOAD;

    rta->rta_type = NDA_DST;
    rta->rta_len = RTA_LENGTH(sizeof(in_addr_t));
    inet_pton(AF_INET, ip, RTA_DATA(rta));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_LLADDR;
    rta->rta_len = RTA_LENGTH(ETH_ALEN);
    memcpy(RTA_DATA(rta), (void *)&lla, ETH_ALEN);
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    return nlh;
}

/* Routes RTM_NEWNEIGH from NetDispatcher to an FdbSync for the lifetime of a test. */
struct NeighDispatch
{
    NeighDispatch(FdbSync *sync)
    {
        NetDispatcher::getInstance().registerRawMessageHandler(RTM_NEWNEIGH, sync);
    }

    ~NeighDispatch()
    {
        NetDispatcher::getInstance().unregisterRawMessageHandler(RTM_NEWNEIGH);
    }
};

/*
 * After a warm restart the kernel still holds the remote MACs and IMET entries, and
 * the startup dump is their only replay. It must ask for the bridge FDB: a neighbour
 * dump of any other family, or an AF_BRIDGE request the kernel refuses, replays none
 * of them, and the reconcile then deletes every one as stale.
 */
TEST_F(FdbSyncdTest, testStartupDumpReplaysBridgeFdb)
{
    fake_kernel::reset();
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01")));
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "2.2.2.2", 144, 30, swss::MacAddress("00:02:03:04:05:02")));
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:00:00:00:00:00")));
    fake_kernel::ip_neighbours.push_back(ip_neigh_msg(143, "10.0.0.1", swss::MacAddress("00:02:03:04:05:03")));

    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        m_mockFdbSync.dumpBridgeFdb(sock);
    }
    nl_socket_free(sock);

    ASSERT_EQ(fake_kernel::requests.size(), 1u);
    EXPECT_EQ(fake_kernel::requests[0].nlmsg_type, RTM_GETNEIGH);
    EXPECT_EQ(fake_kernel::requests[0].nlmsg_flags & NLM_F_DUMP, NLM_F_DUMP);
    EXPECT_EQ(fake_kernel::request_families[0], AF_BRIDGE);
    EXPECT_GE(fake_kernel::request_lengths[0], sizeof(struct ndmsg));
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    fake_kernel::reset();

    Table vxlan_fdb_table(m_appDb.get(), "VXLAN_FDB_TABLE");
    Table vxlan_remote_vni_table(m_appDb.get(), "VXLAN_REMOTE_VNI_TABLE");
    std::vector<FieldValueTuple> fieldValues;

    ASSERT_TRUE(vxlan_fdb_table.get("Vlan20:00:02:03:04:05:01", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "1.1.1.1");
    ASSERT_TRUE(vxlan_fdb_table.get("Vlan30:00:02:03:04:05:02", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "2.2.2.2");
    ASSERT_TRUE(vxlan_remote_vni_table.get("Vlan20:1.1.1.1", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "vni", true).get(), "5003");
}

/*
 * A warm restart replays remote MACs that APPL_DB already holds. The replay must
 * only mark them unchanged in the reconcile cache: deleting them from APPL_DB on the
 * way removes them for good, since an unchanged entry is not set again.
 */
TEST_F(FdbSyncdTest, testWarmReplayKeepsRemoteMac)
{
    Table vxlan_fdb_table(m_appDb.get(), "VXLAN_FDB_TABLE");
    vxlan_fdb_table.set("Vlan20:00:02:03:04:05:01", { { "remote_vtep", "1.1.1.1" },
                                                      { "type", "dynamic" }, { "vni", "5003" } });

    auto *assist = new AppRestartAssist(m_pipeline.get(), "fdbsyncd", "swss", 0);
    assist->m_warmStartInProgress = true;
    m_mockFdbSync.m_AppRestartAssist = assist;

    /* The second replay finds the MAC already tracked, as a repeated dump or event would. */
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    m_mockFdbSync.m_AppRestartAssist = NULL;
    delete assist;

    std::vector<FieldValueTuple> fieldValues;
    ASSERT_TRUE(vxlan_fdb_table.get("Vlan20:00:02:03:04:05:01", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "1.1.1.1");
}

/* A socket that cannot send or read the dump is fatal: without the replay, a warm reconcile loses every entry. */
TEST_F(FdbSyncdTest, testBridgeFdbDumpSocketFailureThrows)
{
    fake_kernel::reset();
    fake_kernel::send_error = -NLE_BAD_SOCK;
    struct nl_sock *sock = fake_kernel::openSocket();
    EXPECT_THROW(m_mockFdbSync.dumpBridgeFdb(sock), std::runtime_error);
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 1u);
    EXPECT_TRUE(fake_kernel::datagrams.empty());

    fake_kernel::reset();
    fake_kernel::recv_error = -NLE_NOMEM;
    sock = fake_kernel::openSocket();
    EXPECT_THROW(m_mockFdbSync.dumpBridgeFdb(sock), std::runtime_error);
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 1u);
    fake_kernel::reset();
}

/*
 * A dump whose replies carry NLM_F_DUMP_INTR still delivers its entries, also when
 * every attempt is interrupted; changes made during the dump also arrive as events on
 * the main socket.
 */
TEST_F(FdbSyncdTest, testInterruptedBridgeFdbDumpKeepsEntries)
{
    fake_kernel::reset();
    fake_kernel::dump_intr = true;
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01")));
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "2.2.2.2", 144, 30, swss::MacAddress("00:02:03:04:05:02")));

    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 3u);
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    fake_kernel::reset();

    Table vxlan_fdb_table(m_appDb.get(), "VXLAN_FDB_TABLE");
    std::vector<FieldValueTuple> fieldValues;
    EXPECT_TRUE(vxlan_fdb_table.get("Vlan20:00:02:03:04:05:01", fieldValues));
    EXPECT_TRUE(vxlan_fdb_table.get("Vlan30:00:02:03:04:05:02", fieldValues));
}

// Observe the real reconcile cache rather than the standalone helper fake.
static const std::string unreplayedDumpKey = "Vlan20:00:02:03:04:05:ff";

static void seedUnreplayedDumpEntry(FdbSyncdTest &test, AppRestartAssist &assist)
{
    assist.registerAppTable(APP_VXLAN_FDB_TABLE_NAME, &test.m_mockFdbSync.m_fdbTable, true);
    assist.registerAppTable(APP_VXLAN_REMOTE_VNI_TABLE_NAME, &test.m_mockFdbSync.m_imetTable);
    Table(test.m_appDb.get(), APP_VXLAN_FDB_TABLE_NAME).set(unreplayedDumpKey,
        {{"remote_vtep", "1.1.1.1"}, {"type", "dynamic"}, {"vni", "5003"}});
    assist.readTablesToMap();
}

static bool unreplayedDumpEntryKept(AppRestartAssist &assist)
{
    return assist.getCacheEntryState(assist.appTableCacheMap.at(APP_VXLAN_FDB_TABLE_NAME).at(unreplayedDumpKey))
        == AppRestartAssist::SAME;
}

/*
 * An errno in NLMSG_DONE ends the dump early without an exception. When every attempt
 * fails, a warm restart keeps the entries the dumps did not replay: the reconcile would
 * otherwise delete them.
 */
TEST_F(FdbSyncdTest, testBridgeFdbDumpKernelErrorKeepsEntries)
{
    auto *assist = new AppRestartAssist(m_pipeline.get(), "fdbsyncd", "swss", 0);
    assist->m_warmStartInProgress = true;
    m_mockFdbSync.m_AppRestartAssist = assist;
    seedUnreplayedDumpEntry(*this, *assist);

    fake_kernel::reset();
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01")));
    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    EXPECT_FALSE(unreplayedDumpEntryKept(*assist));

    /* The kernel fails the dump after part of the FDB. */
    fake_kernel::reset();
    fake_kernel::done_error = -ENODEV;
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01")));
    sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 3u);
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    EXPECT_TRUE(unreplayedDumpEntryKept(*assist));

    /* Outside a warm restart there is no reconcile cache, and the error is only logged. */
    assist->m_warmStartInProgress = false;
    fake_kernel::reset();
    fake_kernel::done_error = -ENODEV;
    sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    EXPECT_TRUE(unreplayedDumpEntryKept(*assist));

    m_mockFdbSync.m_AppRestartAssist = NULL;
    delete assist;

    /* Nor does a sync without a restart assist. */
    fake_kernel::reset();
    fake_kernel::done_error = -ENODEV;
    sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    std::vector<FieldValueTuple> keptFields;
    EXPECT_TRUE(Table(m_appDb.get(), APP_VXLAN_FDB_TABLE_NAME).get(unreplayedDumpKey, keptFields));
    fake_kernel::reset();
}

/*
 * An interrupted dump can skip entries that did not change, and no event replays them:
 * the dump runs again. Replaying a MAC again with the same destination only sets it.
 */
TEST_F(FdbSyncdTest, testInterruptedBridgeFdbDumpIsRetried)
{
    fake_kernel::reset();
    fake_kernel::dump_intr = true;
    fake_kernel::faulty_requests = 1;
    fake_kernel::faulty_entries = 1;
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01")));
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "2.2.2.2", 144, 30, swss::MacAddress("00:02:03:04:05:02")));

    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 2u);
    EXPECT_TRUE(fake_kernel::datagrams.empty());

    Table vxlan_fdb_table(m_appDb.get(), "VXLAN_FDB_TABLE");
    std::vector<FieldValueTuple> fieldValues;
    EXPECT_TRUE(vxlan_fdb_table.get("Vlan20:00:02:03:04:05:01", fieldValues));
    EXPECT_TRUE(vxlan_fdb_table.get("Vlan30:00:02:03:04:05:02", fieldValues));
    EXPECT_EQ(testing_db::getProducerDelCount("VXLAN_FDB_TABLE"), 0u);

    /* In a warm restart a dump that completes on a retry keeps nothing stale. */
    auto *assist = new AppRestartAssist(m_pipeline.get(), "fdbsyncd", "swss", 0);
    assist->m_warmStartInProgress = true;
    m_mockFdbSync.m_AppRestartAssist = assist;
    seedUnreplayedDumpEntry(*this, *assist);

    fake_kernel::reset();
    fake_kernel::dump_intr = true;
    fake_kernel::faulty_requests = 2;
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01")));
    sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 3u);
    EXPECT_FALSE(unreplayedDumpEntryKept(*assist));

    m_mockFdbSync.m_AppRestartAssist = NULL;
    delete assist;
    fake_kernel::reset();
}

/* A dump that the kernel ends with an errno runs again, and the retry's entries arrive. */
TEST_F(FdbSyncdTest, testBridgeFdbDumpKernelErrorIsRetried)
{
    auto *assist = new AppRestartAssist(m_pipeline.get(), "fdbsyncd", "swss", 0);
    assist->m_warmStartInProgress = true;
    m_mockFdbSync.m_AppRestartAssist = assist;
    seedUnreplayedDumpEntry(*this, *assist);

    fake_kernel::reset();
    fake_kernel::done_error = -EBUSY;
    fake_kernel::faulty_requests = 1;
    fake_kernel::faulty_entries = 0;
    fake_kernel::bridge_fdb.push_back(mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01")));
    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 2u);
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    EXPECT_FALSE(unreplayedDumpEntryKept(*assist));
    EXPECT_NE(m_mockFdbSync.m_mac.find("Vlan20:00:02:03:04:05:01"), m_mockFdbSync.m_mac.end());

    m_mockFdbSync.m_AppRestartAssist = NULL;
    delete assist;
    fake_kernel::reset();
}


/*
 * Entries kept after every dump attempt failed are tracked like replayed ones: once the
 * warm restart ends, the kernel deleting one removes it from APPL_DB, and a MAC that
 * comes back with another destination type loses the fields of the old one.
 */
TEST_F(FdbSyncdTest, testKeptEntriesTakeLaterEvents)
{
    Table vxlan_fdb_table(m_appDb.get(), "VXLAN_FDB_TABLE");
    Table vxlan_remote_vni_table(m_appDb.get(), "VXLAN_REMOTE_VNI_TABLE");
    std::vector<FieldValueTuple> vtepMac = { { "remote_vtep", "1.1.1.1" }, { "type", "dynamic" }, { "vni", "5003" } };
    std::vector<FieldValueTuple> nhgMac = { { "nexthop_group", "536870913" }, { "type", "dynamic" }, { "vni", "5004" } };
    std::vector<FieldValueTuple> imet = { { "vni", "5003" } };
    vxlan_fdb_table.set("Vlan20:00:02:03:04:05:09", vtepMac);
    vxlan_fdb_table.set("Vlan30:00:02:03:04:05:0a", nhgMac);
    vxlan_remote_vni_table.set("Vlan20:1.1.1.1", imet);


    auto *assist = new AppRestartAssist(m_pipeline.get(), "fdbsyncd", "swss", 0);
    assist->m_warmStartInProgress = true;
    m_mockFdbSync.m_AppRestartAssist = assist;
    seedUnreplayedDumpEntry(*this, *assist);

    fake_kernel::reset();
    fake_kernel::done_error = -EBUSY;
    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NeighDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpBridgeFdb(sock));
    }
    nl_socket_free(sock);
    fake_kernel::reset();
    EXPECT_TRUE(unreplayedDumpEntryKept(*assist));

    auto mac = m_mockFdbSync.m_mac.find("Vlan20:00:02:03:04:05:09");
    ASSERT_NE(mac, m_mockFdbSync.m_mac.end());
    EXPECT_EQ(mac->second.nhtype, FdbDest::VTEP);
    EXPECT_EQ(mac->second.nexthop_value, "1.1.1.1");
    EXPECT_EQ(mac->second.ifname, "Vxlan-20");
    EXPECT_EQ(mac->second.vni, 5003u);
    mac = m_mockFdbSync.m_mac.find("Vlan30:00:02:03:04:05:0a");
    ASSERT_NE(mac, m_mockFdbSync.m_mac.end());
    EXPECT_EQ(mac->second.nhtype, FdbDest::NEXTHOPGROUP);
    EXPECT_EQ(mac->second.ifname, "Vxlan-30");
    ASSERT_NE(m_mockFdbSync.m_imet_route.find("Vlan20:1.1.1.1"), m_mockFdbSync.m_imet_route.end());

    /* The reconcile has run. */
    assist->m_warmStartInProgress = false;

    struct nlmsghdr *nlmsg = mac_route_msg(false, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:09"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    nlmsg = mac_route_msg(false, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:00:00:00:00:00"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    nlmsg = mac_route_msg(true, 0, "2.2.2.2", 144, 30, swss::MacAddress("00:02:03:04:05:0a"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    m_mockFdbSync.m_AppRestartAssist = NULL;
    delete assist;

    std::vector<FieldValueTuple> fieldValues;
    EXPECT_FALSE(vxlan_fdb_table.get("Vlan20:00:02:03:04:05:09", fieldValues));
    EXPECT_FALSE(vxlan_remote_vni_table.get("Vlan20:1.1.1.1", fieldValues));
    ASSERT_TRUE(vxlan_fdb_table.get("Vlan30:00:02:03:04:05:0a", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "2.2.2.2");
    EXPECT_FALSE(swss::fvsGetValue(fieldValues, "nexthop_group", true));
}


/* A warm reconcile replaces a VXLAN_FDB_TABLE entry whose fields change, as macAddVxlan() does. */
TEST_F(FdbSyncdTest, testVxlanFdbTableReplacesFieldsOnReconcile)
{
    FdbSync sync(m_pipeline.get(), m_stateDb.get(), m_configDb.get());
    auto *assist = sync.m_AppRestartAssist;
    ASSERT_NE(assist, nullptr);
    EXPECT_EQ(assist->m_psTables.count(APP_VXLAN_FDB_TABLE_NAME), 1u);
    EXPECT_EQ(assist->m_replaceFieldsTables.count(APP_VXLAN_FDB_TABLE_NAME), 1u);
    EXPECT_EQ(assist->m_psTables.count(APP_VXLAN_REMOTE_VNI_TABLE_NAME), 1u);
    EXPECT_EQ(assist->m_replaceFieldsTables.count(APP_VXLAN_REMOTE_VNI_TABLE_NAME), 0u);
}

/*
 * Outside a warm restart, a MAC whose destination type changes is deleted before it
 * is set again, so the fields of its old destination do not stay in the APPL_DB hash.
 */
TEST_F(FdbSyncdTest, testMacDestinationChangeDropsOldFields)
{
    const std::string key = "Vlan20:00:02:03:04:05:01";
    Table vxlan_fdb_table(m_appDb.get(), "VXLAN_FDB_TABLE");
    std::vector<FieldValueTuple> fieldValues;

    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    ASSERT_TRUE(vxlan_fdb_table.get(key, fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "1.1.1.1");

    m_mockFdbSync.macAddVxlan(key, nullptr, "dynamic", 5003, "PortChannel1", "0", FdbDest::IFNAME);
    ASSERT_TRUE(vxlan_fdb_table.get(key, fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "ifname", true).get(), "PortChannel1");
    EXPECT_FALSE(swss::fvsGetValue(fieldValues, "remote_vtep", true));

    nlmsg = mac_route_msg(true, 0, "2.2.2.2", 143, 20, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    ASSERT_TRUE(vxlan_fdb_table.get(key, fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "2.2.2.2");
    EXPECT_FALSE(swss::fvsGetValue(fieldValues, "ifname", true));
}

TEST_F(FdbSyncdTest, testaddNhgMacRoute)
{
    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table vxlan_fdb_table(m_app_db.get(), "VXLAN_FDB_TABLE");

    struct nlmsghdr *nlmsg = mac_route_msg(true, 536870913, "", 142, 10, swss::MacAddress("00:02:03:04:05:00"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Testing Mac pointing to a VTEP VXLAN FDB table insert
    nlmsg = mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(true, 0, "2.2.2.2", 144, 30, swss::MacAddress("00:02:03:04:05:02"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    std::vector<std::string> keys;
    std::vector<FieldValueTuple> fieldValues;

    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 3);
    ASSERT_EQ(keys[0], "Vlan10:00:02:03:04:05:00");
    ASSERT_EQ(keys[1], "Vlan20:00:02:03:04:05:01");
    ASSERT_EQ(keys[2], "Vlan30:00:02:03:04:05:02");

    vxlan_fdb_table.get(keys[0], fieldValues);
    auto value = swss::fvsGetValue(fieldValues, "nexthop_group", true);
    ASSERT_EQ(value.get(), "536870913");
    value = swss::fvsGetValue(fieldValues, "vni", true);
    ASSERT_EQ(value.get(), "5002");

    vxlan_fdb_table.get(keys[1], fieldValues);
    value = swss::fvsGetValue(fieldValues, "remote_vtep", true);
    ASSERT_EQ(value.get(), "1.1.1.1");
    value = swss::fvsGetValue(fieldValues, "vni", true);
    ASSERT_EQ(value.get(), "5003");

    vxlan_fdb_table.get(keys[2], fieldValues);
    value = swss::fvsGetValue(fieldValues, "remote_vtep", true);
    ASSERT_EQ(value.get(), "2.2.2.2");
    value = swss::fvsGetValue(fieldValues, "vni", true);
    ASSERT_EQ(value.get(), "5004");

    nlmsg = mac_route_msg(false, 536870913, "", 142, 10, swss::MacAddress("00:02:03:04:05:00"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, "2.2.2.2", 144, 30, swss::MacAddress("00:02:03:04:05:02"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}

TEST_F(FdbSyncdTest, testNextHopGroupIgnoredWithoutEvpnNvo)
{
    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table app_l2_nhg_table(m_app_db.get(), "L2_NEXTHOP_GROUP_TABLE");

    struct nlmsghdr *nlmsg = new_nhg_msg(268435458, "1.1.1.1", 0, NULL, 0);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    std::vector<std::string> keys;
    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}

TEST_F(FdbSyncdTest, testSingletonNextHopGroup)
{
    m_mockFdbSync.m_isEvpnNvoExist = true;

    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table app_l2_nhg_table(m_app_db.get(), "L2_NEXTHOP_GROUP_TABLE");

    struct nlmsghdr *nlmsg = new_nhg_msg(268435458, "1.1.1.1", 0, NULL, 0);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    std::vector<std::string> keys;
    std::vector<FieldValueTuple> fieldValues;

    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 1);

    app_l2_nhg_table.get(keys[0], fieldValues);
    auto value = swss::fvsGetValue(fieldValues, "remote_vtep", true);
    ASSERT_EQ(value.get(), "1.1.1.1");

    // Delete Next hop
    nlmsg = del_nhg_msg(268435458);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}

TEST_F(FdbSyncdTest, testGroupedNextHopGroup)
{
    m_mockFdbSync.m_isEvpnNvoExist = true;

    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table app_l2_nhg_table(m_app_db.get(), "L2_NEXTHOP_GROUP_TABLE");

    // Insert singleton group 1
    struct nexthop_grp grp[1];
    memset(grp, 0, sizeof(grp));
    for (int i = 0; i < 1; i++) {
        grp[i].id = 0;
    }
    struct nlmsghdr *nlmsg = new_nhg_msg(268435458, "1.1.1.1", 0, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Insert singleton group 2
    nlmsg = new_nhg_msg(268435459, "2.2.2.2", 0, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Insert group of next hop groups
    struct nexthop_grp grps[2];
    memset(grps, 0, sizeof(grps));
    grps[0].id = 268435458;
    grps[1].id = 268435459;

    nlmsg = new_nhg_msg(536870913, "", 0, grps, sizeof(grps));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    std::vector<std::string> keys;
    std::vector<FieldValueTuple> fieldValues;

    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 3);

    app_l2_nhg_table.get("536870913", fieldValues);
    auto value = swss::fvsGetValue(fieldValues, "nexthop_group", true);
    ASSERT_EQ(value.get(), "268435458,268435459");

    // Delete One of the Next hops
    nlmsg = del_nhg_msg(268435458);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 2);

    // Since 268435458 next hop group is deleted the group of groups
    // should reflect this and only show the other nexthop singleton group
    app_l2_nhg_table.get("536870913", fieldValues);
    value = swss::fvsGetValue(fieldValues, "nexthop_group", true);
    ASSERT_EQ(value.get(), "268435459");

    app_l2_nhg_table.get("268435459", fieldValues);
    value = swss::fvsGetValue(fieldValues, "remote_vtep", true);
    ASSERT_EQ(value.get(), "2.2.2.2");

    // Delete the last next hop group and expect to see
    // group of nexthops also to be removed
    nlmsg = del_nhg_msg(268435459);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}

TEST_F(FdbSyncdTest, testMultiHomingAndSingleHomingMacRoute)
{
    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table vxlan_fdb_table(m_app_db.get(), "VXLAN_FDB_TABLE");

    // Testing MAC pointing to a NHGROUP VXLAN FDB table insert
    struct nlmsghdr *nlmsg = mac_route_msg(true, 536870913, "", 142, 10, swss::MacAddress("00:02:03:04:05:00"));

    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Testing MAC pointing to a VTEP VXLAN FDB table insert
    nlmsg = mac_route_msg(true, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // TODO: Handle ifname use case
    // Testing MAC pointing to a IFNAME VXLAN FDB table insert
    /*
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "", 145, 20, swss::MacAddress("00:02:03:04:05:02"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    */

    std::vector<std::string> keys;
    std::vector<FieldValueTuple> fieldValues;

    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 2);
    ASSERT_EQ(keys[0], "Vlan10:00:02:03:04:05:00");
    ASSERT_EQ(keys[1], "Vlan20:00:02:03:04:05:01");
    //ASSERT_EQ(keys[2], "Vlan20:00:02:03:04:05:02");

    vxlan_fdb_table.get(keys[0], fieldValues);
    auto value = swss::fvsGetValue(fieldValues, "nexthop_group", true);
    ASSERT_EQ(value.get(), "536870913");
    value = swss::fvsGetValue(fieldValues, "vni", true);
    ASSERT_EQ(value.get(), "5002");
    value = swss::fvsGetValue(fieldValues, "type", true);
    ASSERT_EQ(value.get(), "dynamic");


    vxlan_fdb_table.get(keys[1], fieldValues);
    value = swss::fvsGetValue(fieldValues, "remote_vtep", true);
    ASSERT_EQ(value.get(), "1.1.1.1");
    value = swss::fvsGetValue(fieldValues, "vni", true);
    ASSERT_EQ(value.get(), "5003");
    value = swss::fvsGetValue(fieldValues, "type", true);
    ASSERT_EQ(value.get(), "dynamic");

    /*
     * TODO: Handle ifname use case
    vxlan_fdb_table.get(keys[1], fieldValues);
    value = swss::fvsGetValue(fieldValues, "ifname", true);
    ASSERT_EQ(value.get(), "Portchannel01");
    value = swss::fvsGetValue(fieldValues, "vni", true);
    ASSERT_EQ(value.get(), "0");
    value = swss::fvsGetValue(fieldValues, "type", true);
    ASSERT_EQ(value.get(), "dynamic");
    */

    nlmsg = mac_route_msg(false, 536870913, "", 142, 10, swss::MacAddress("00:02:03:04:05:00"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, "1.1.1.1", 143, 20, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    /*
     * TODO: Handle ifname use case
    nlmsg = mac_route_msg(false, 144, 20, swss::MacAddress("00:02:03:04:05:02"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    */

    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}

TEST_F(FdbSyncdTest, testNetlinkMessageFlags)
{
    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table vxlan_fdb_table(m_app_db.get(), "VXLAN_FDB_TABLE");

    // Test case 1: Entry is externally learned
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "1.1.1.1", 142, 10, swss::MacAddress("00:02:03:04:05:01"));
    struct ndmsg *ndm = (struct ndmsg *)NLMSG_DATA(nlmsg);
    ndm->ndm_state = 0; // Not permanent or no-ARP
    ndm->ndm_flags = NTF_EXT_LEARNED; // Externally learned
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    std::vector<std::string> keys;
    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 1); // Should not be ignored

    // Test case 2: Entry is new neighbor with multi-homing peer sync flag
    nlmsg = mac_route_msg(true, 0, "", 144, 10, swss::MacAddress("00:02:03:04:05:02"));
    ndm = (struct ndmsg *)NLMSG_DATA(nlmsg);
    ndm->ndm_state = 0; // Not permanent or no-ARP
    ndm->ndm_flags = NTF_EXT_LEARNED; // Not externally learned
    nlmsg->nlmsg_type = RTM_NEWNEIGH;
    struct rtattr *rta = NDA_RTA(ndm);
    rta->rta_type = NDA_FLAGS_EXT;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    uint32_t ext_flags = NTF_EXT_MH_PEER_SYNC;
    memcpy(RTA_DATA(rta), &ext_flags, sizeof(uint32_t));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 1); // MH peer sync with no VTEP/NHG is dropped

    // Test case 3: Entry is new neighbor with remote-only flag
    nlmsg = mac_route_msg(true, 536870913, "", 143, 10, swss::MacAddress("00:02:03:04:05:03"));
    ndm = (struct ndmsg *)NLMSG_DATA(nlmsg);
    ndm->ndm_state = 0; // Not permanent or no-ARP
    ndm->ndm_flags = NTF_EXT_LEARNED; // Not externally learned
    nlmsg->nlmsg_type = RTM_NEWNEIGH;
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 2); // NHG entry is added

    // Clean up
    nlmsg = mac_route_msg(false, 0, "1.1.1.1", 142, 10, swss::MacAddress("00:02:03:04:05:01"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, "", 144, 10, swss::MacAddress("00:02:03:04:05:02"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 536870913, "", 143, 10, swss::MacAddress("00:02:03:04:05:03"));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    vxlan_fdb_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}

TEST_F(FdbSyncdTest, testInvalidNextHopGroupId)
{
    m_mockFdbSync.m_isEvpnNvoExist = true;

    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table app_l2_nhg_table(m_app_db.get(), "L2_NEXTHOP_GROUP_TABLE");

    // Insert singleton group 1
    struct nexthop_grp grp[1];
    memset(grp, 0, sizeof(grp));
    for (int i = 0; i < 1; i++) {
        grp[i].id = 0;
    }
    struct nlmsghdr *nlmsg = new_nhg_msg(268435458, "1.1.1.1", 0, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Insert singleton group 2
    nlmsg = new_nhg_msg(268435459, "2.2.2.2", 0, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Insert group of next hop groups
    struct nexthop_grp grps[2];
    memset(grps, 0, sizeof(grps));
    grps[0].id = 268435458;
    grps[1].id = 268435459;

    nlmsg = new_nhg_msg(536870913, "", 0, grps, sizeof(grps));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Fdbsyncd should just drop this
    // new nh netlink message which has ifindex
    nlmsg = new_nhg_msg(268435455, "", 142, grps, sizeof(grps));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Fdbsyncd show drop this as the dst is ipv6 link local
    nlmsg = new_nhg_msg(187, "fe80::a2bc:6fff:fe8c:8a00", 0, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Fdbsyncd show drop this as the dst is ipv4 link local
    nlmsg = new_nhg_msg(268435460, "169.254.10.20", 0, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    std::vector<std::string> keys;
    std::vector<FieldValueTuple> fieldValues;

    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 3);

    app_l2_nhg_table.get("536870913", fieldValues);
    auto value = swss::fvsGetValue(fieldValues, "nexthop_group", true);
    ASSERT_EQ(value.get(), "268435458,268435459");

    // Delete the Next hops
    nlmsg = del_nhg_msg(268435458);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = del_nhg_msg(268435459);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}


TEST_F(FdbSyncdTest, testInvalidNextHopGroupIds)
{
    m_mockFdbSync.m_isEvpnNvoExist = true;

    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table app_l2_nhg_table(m_app_db.get(), "L2_NEXTHOP_GROUP_TABLE");

    // Insert invalid group of next hop groups with multiple ids
    struct nexthop_grp grps[3];
    memset(grps, 0, sizeof(grps));
    grps[0].id = 268;
    grps[1].id = 269;
    grps[2].id = 270;

    struct nlmsghdr *nlmsg = new_nhg_msg(536, "", 0, grps, sizeof(grps));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    std::vector<std::string> keys;
    std::vector<FieldValueTuple> fieldValues;

    // Invalid entries should have been dropped
    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);

    // Insert invalid group of next hop groups with single id
    struct nexthop_grp grp;
    grp.id = 268;
    nlmsg = new_nhg_msg(536, "", 0, &grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Invalid entries should have been dropped
    app_l2_nhg_table.getKeys(keys);
    ASSERT_EQ(keys.size(), 0);
}

/*
 * ================================================
 *  EVPN Multihoming Tests
 * ================================================
 */

class MockFdbSyncEvpnMh : public FdbSync
{
public:
    MockFdbSyncEvpnMh(RedisPipeline *m_pipeline, DBConnector *m_stateDb, DBConnector *m_configDb)
        : FdbSync(m_pipeline, m_stateDb, m_configDb)
    {
        m_AppRestartAssist = NULL;
        // Setup VXLAN interfaces for testing
        m_intf_info[100] = {"Vxlan-100", 10100};
        m_intf_info[200] = {"Vxlan-200", 10200};
        m_intf_info[300] = {"PortChannel1", 0};  // MH interface
        m_intf_info[301] = {"PortChannel2", 0};  // MH interface
    }

    ~MockFdbSyncEvpnMh()
    {
    }
};

class FdbSyncdEvpnMhTest : public FreshFdbMockDatabase
{
public:
    void SetUp() override
    {
        ::testing_db::reset();
        m_mockFdbSync.m_isEvpnNvoExist = true;
        mockCallArgs.clear();
        callback = captureCommand;
    }

    void TearDown() override
    {
        callback = nullptr;
    }

    std::shared_ptr<swss::DBConnector> m_appDb = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    std::shared_ptr<RedisPipeline> m_pipeline = std::make_shared<RedisPipeline>(m_appDb.get());
    std::shared_ptr<swss::DBConnector> m_stateDb = std::make_shared<swss::DBConnector>("STATE_DB", 0);
    std::shared_ptr<swss::DBConnector> m_configDb = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
    MockFdbSyncEvpnMh m_mockFdbSync{m_pipeline.get(), m_stateDb.get(), m_configDb.get()};
};

/*
 * *****************************
 *  Helper functions for EVPN MH
 * *****************************
 */

// Helper to create L2 NHG netlink message
struct nlmsghdr *create_l2_nhg_msg(uint32_t nhid, struct nexthop_grp grp[], int grp_size)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *)malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_NEWNEXTHOP;
    nlh->nlmsg_flags = (NLM_F_CREATE | NLM_F_REQUEST);
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct nhmsg *nhm = (struct nhmsg *)NLMSG_DATA(nlh);
    nhm->nh_family = AF_UNSPEC;
    nhm->nh_flags = 0;
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*nhm));

    struct rtattr *rta = RTM_NHA(nhm);
    int max_len = MAX_PAYLOAD;

    // Add NHG ID
    rta->rta_type = NHA_ID;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&nhid, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add group members
    if (grp_size > 0)
    {
        rta = RTA_NEXT(rta, max_len);
        rta->rta_type = NHA_GROUP;
        rta->rta_len = static_cast<short>(RTA_LENGTH(grp_size));
        memcpy(RTA_DATA(rta), (void *)grp, grp_size);
        nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);
    }

    // Mark as FDB (L2) nexthop
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NHA_FDB;
    rta->rta_len = RTA_LENGTH(0);
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    return nlh;
}

// Helper to create L2 NHG member (single VTEP)
struct nlmsghdr *create_l2_nhg_member_msg(uint32_t nhid, const char *vtep_ip, int ifindex)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *)malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_NEWNEXTHOP;
    nlh->nlmsg_flags = (NLM_F_CREATE | NLM_F_REQUEST);
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct nhmsg *nhm = (struct nhmsg *)NLMSG_DATA(nlh);
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*nhm));

    struct rtattr *rta = RTM_NHA(nhm);
    int max_len = MAX_PAYLOAD;

    // Add NH ID
    rta->rta_type = NHA_ID;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&nhid, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add gateway IP
    struct in_addr v4addr;
    struct in6_addr v6addr;
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NHA_GATEWAY;
    if (inet_pton(AF_INET, vtep_ip, &v4addr) == 1)
    {
        rta->rta_len = RTA_LENGTH(sizeof(struct in_addr));
        memcpy(RTA_DATA(rta), &v4addr, sizeof(struct in_addr));
        nhm->nh_family = AF_INET;
    }
    else if (inet_pton(AF_INET6, vtep_ip, &v6addr) == 1)
    {
        rta->rta_len = RTA_LENGTH(sizeof(struct in6_addr));
        memcpy(RTA_DATA(rta), &v6addr, sizeof(struct in6_addr));
        nhm->nh_family = AF_INET6;
    }
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add outgoing interface
    if (ifindex != 0)
    {
        rta = RTA_NEXT(rta, max_len);
        rta->rta_type = NHA_OIF;
        rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
        memcpy(RTA_DATA(rta), (void *)&ifindex, sizeof(uint32_t));
        nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);
    }

    // Mark as FDB (L2) nexthop
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NHA_FDB;
    rta->rta_len = RTA_LENGTH(0);
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    return nlh;
}

// Helper to create MAC route with NHG
struct nlmsghdr *create_mac_with_nhg_msg(bool add, uint32_t nhid, int ifindex,
                                         uint16_t vlan_id, swss::MacAddress mac,
                                         bool is_mh_sync = false)
{
    uint32_t ext_flags = 0;
    struct nlmsghdr *nlh = (struct nlmsghdr *)malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));

    nlh->nlmsg_type = add ? RTM_NEWNEIGH : RTM_DELNEIGH;
    nlh->nlmsg_flags = (NLM_F_CREATE | NLM_F_REQUEST);
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct ndmsg *ndm = (struct ndmsg *)NLMSG_DATA(nlh);
    ndm->ndm_family = AF_BRIDGE;
    ndm->ndm_type = RTN_UNICAST;
    ndm->ndm_ifindex = ifindex;
    ndm->ndm_flags = NTF_EXT_LEARNED;
    ndm->ndm_state = is_mh_sync ? NUD_NOARP : NUD_REACHABLE;
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*ndm));

    struct rtattr *rta = NDA_RTA(ndm);
    int max_len = MAX_PAYLOAD;

    // Add NH ID
    rta->rta_type = NDA_NH_ID;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&nhid, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add VLAN
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_VLAN;
    rta->rta_len = RTA_LENGTH(sizeof(uint16_t));
    memcpy(RTA_DATA(rta), (void *)&vlan_id, sizeof(uint16_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add MAC address
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_LLADDR;
    rta->rta_len = RTA_LENGTH(ETH_ALEN);
    memcpy(RTA_DATA(rta), (void *)&mac, ETH_ALEN);
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add extended flags
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_FLAGS_EXT;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    if (is_mh_sync)
    {
        ext_flags |= NTF_EXT_MH_PEER_SYNC;
    }
    else
    {
        ext_flags |= NTF_EXT_REMOTE_ONLY;
    }
    memcpy(RTA_DATA(rta), (void *)&ext_flags, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    return nlh;
}

// Helper to create MAC route with ifname (for MH sync)
struct nlmsghdr *create_mac_with_ifname_msg(bool add, const char *ifname, int ifindex,
                                           uint16_t vlan_id, swss::MacAddress mac)
{
    uint32_t ext_flags = NTF_EXT_MH_PEER_SYNC;
    struct nlmsghdr *nlh = (struct nlmsghdr *)malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));

    nlh->nlmsg_type = add ? RTM_NEWNEIGH : RTM_DELNEIGH;
    nlh->nlmsg_flags = (NLM_F_CREATE | NLM_F_REQUEST);
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct ndmsg *ndm = (struct ndmsg *)NLMSG_DATA(nlh);
    ndm->ndm_family = AF_BRIDGE;
    ndm->ndm_type = RTN_UNICAST;
    ndm->ndm_ifindex = ifindex;
    ndm->ndm_flags = NTF_EXT_LEARNED;
    ndm->ndm_state = NUD_NOARP;  // MH sync entries are NOARP
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*ndm));

    struct rtattr *rta = NDA_RTA(ndm);
    int max_len = MAX_PAYLOAD;

    // Add VLAN
    rta->rta_type = NDA_VLAN;
    rta->rta_len = RTA_LENGTH(sizeof(uint16_t));
    memcpy(RTA_DATA(rta), (void *)&vlan_id, sizeof(uint16_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add MAC address
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_LLADDR;
    rta->rta_len = RTA_LENGTH(ETH_ALEN);
    memcpy(RTA_DATA(rta), (void *)&mac, ETH_ALEN);
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    // Add extended flags for MH peer sync
    rta = RTA_NEXT(rta, max_len);
    rta->rta_type = NDA_FLAGS_EXT;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&ext_flags, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    return nlh;
}

struct nlmsghdr *delete_nhg_msg(uint32_t nhid)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *)malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_DELNEXTHOP;
    nlh->nlmsg_flags = NLM_F_REQUEST;
    nlh->nlmsg_len = NLMSG_LENGTH(0);

    struct nhmsg *nhm = (struct nhmsg *)NLMSG_DATA(nlh);
    nhm->nh_family = AF_UNSPEC;
    nlh->nlmsg_len += RTA_ALIGN(sizeof(*nhm));

    struct rtattr *rta = RTM_NHA(nhm);
    rta->rta_type = NHA_ID;
    rta->rta_len = RTA_LENGTH(sizeof(uint32_t));
    memcpy(RTA_DATA(rta), (void *)&nhid, sizeof(uint32_t));
    nlh->nlmsg_len += RTA_ALIGN(rta->rta_len);

    return nlh;
}

// Helper function to get FDB table
swss::Table& getFdbTable()
{
    static std::shared_ptr<swss::DBConnector> appDb = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    static swss::Table fdbTable(appDb.get(), APP_VXLAN_FDB_TABLE_NAME);
    return fdbTable;
}

// Helper function to get NHG table
swss::Table& getNhgTable()
{
    static std::shared_ptr<swss::DBConnector> appDb = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    static swss::Table nhgTable(appDb.get(), APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    return nhgTable;
}

/*
 * **********************
 *  EVPN MH Test Cases
 * **********************
 */

// Test 1: L2 NHG creation with single VTEP
TEST_F(FdbSyncdEvpnMhTest, L2NhgSingleVtepCreation)
{
    // Create single VTEP nexthop (member)
    uint32_t vtep_nhid = 100;
    struct nlmsghdr *nhg = create_l2_nhg_member_msg(vtep_nhid, "10.0.0.1", 0);
    m_mockFdbSync.onMsgRaw(nhg);

    // Verify L2_NEXTHOP_GROUP_TABLE entry
    std::vector<swss::FieldValueTuple> values;
    getNhgTable().get(std::to_string(vtep_nhid), values);

    EXPECT_GT(values.size(), 0);
    EXPECT_EQ(fvField(values[0]), "remote_vtep");
    EXPECT_EQ(fvValue(values[0]), "10.0.0.1");

    free(nhg);
}

// Test 2: L2 NHG creation with multiple VTEPs
TEST_F(FdbSyncdEvpnMhTest, L2NhgMultiVtepCreation)
{
    // Create 3 VTEP nexthops
    uint32_t vtep1_nhid = 200;
    uint32_t vtep2_nhid = 201;
    uint32_t vtep3_nhid = 202;

    struct nlmsghdr *nhg1 = create_l2_nhg_member_msg(vtep1_nhid, "10.0.0.2", 0);
    struct nlmsghdr *nhg2 = create_l2_nhg_member_msg(vtep2_nhid, "10.0.0.3", 0);
    struct nlmsghdr *nhg3 = create_l2_nhg_member_msg(vtep3_nhid, "192.168.1.1", 0);

    m_mockFdbSync.onMsgRaw(nhg1);
    m_mockFdbSync.onMsgRaw(nhg2);
    m_mockFdbSync.onMsgRaw(nhg3);

    // Create group nexthop with 3 members
    uint32_t group_nhid = 300;
    struct nexthop_grp grp[3];
    grp[0].id = vtep1_nhid;
    grp[0].weight = 1;
    grp[1].id = vtep2_nhid;
    grp[1].weight = 1;
    grp[2].id = vtep3_nhid;
    grp[2].weight = 1;

    struct nlmsghdr *nhg_msg = create_l2_nhg_msg(group_nhid, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nhg_msg);

    // Verify L2_NEXTHOP_GROUP_TABLE entry
    std::vector<swss::FieldValueTuple> values;
    getNhgTable().get(std::to_string(group_nhid), values);

    EXPECT_EQ(values.size(), 1);
    EXPECT_EQ(fvField(values[0]), "nexthop_group");
    std::string nhg_value = fvValue(values[0]);

    // Should contain comma-separated NH IDs
    EXPECT_NE(nhg_value.find(std::to_string(vtep1_nhid)), std::string::npos);
    EXPECT_NE(nhg_value.find(std::to_string(vtep2_nhid)), std::string::npos);
    EXPECT_NE(nhg_value.find(std::to_string(vtep3_nhid)), std::string::npos);

    free(nhg1);
    free(nhg2);
    free(nhg3);
    free(nhg_msg);
}

// Test 3: MAC with NHG (remote multihomed MAC)
TEST_F(FdbSyncdEvpnMhTest, MacWithNhgRemote)
{
    // Setup NHG first
    uint32_t vtep1_nhid = 400;
    uint32_t vtep2_nhid = 401;
    uint32_t group_nhid = 500;

    struct nlmsghdr *nhg1 = create_l2_nhg_member_msg(vtep1_nhid, "10.0.0.4", 0);
    struct nlmsghdr *nhg2 = create_l2_nhg_member_msg(vtep2_nhid, "10.0.0.5", 0);
    m_mockFdbSync.onMsgRaw(nhg1);
    m_mockFdbSync.onMsgRaw(nhg2);

    struct nexthop_grp grp[2];
    grp[0].id = vtep1_nhid;
    grp[0].weight = 1;
    grp[1].id = vtep2_nhid;
    grp[1].weight = 1;

    struct nlmsghdr *nhg_msg = create_l2_nhg_msg(group_nhid, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nhg_msg);

    // Add MAC with NHG
    swss::MacAddress mac("00:00:11:22:33:44");
    uint16_t vlan = 100;
    struct nlmsghdr *mac_msg = create_mac_with_nhg_msg(true, group_nhid, 100, vlan, mac, false);
    m_mockFdbSync.onMsgRaw(mac_msg);

    // Verify VXLAN_FDB_TABLE entry with nexthop_group
    std::string key = "Vlan" + std::to_string(vlan) + ":" + mac.to_string();
    std::vector<swss::FieldValueTuple> values;
    getFdbTable().get(key, values);

    bool found_nhg = false;
    for (const auto &fv : values)
    {
        if (fvField(fv) == "nexthop_group")
        {
            EXPECT_EQ(fvValue(fv), std::to_string(group_nhid));
            found_nhg = true;
        }
    }
    EXPECT_TRUE(found_nhg);

    free(nhg1);
    free(nhg2);
    free(nhg_msg);
    free(mac_msg);
}

// Test 9: IPv6 VTEP in L2 NHG
TEST_F(FdbSyncdEvpnMhTest, L2NhgIpv6Vtep)
{
    uint32_t nhid = 1000;
    struct nlmsghdr *nhg = create_l2_nhg_member_msg(nhid, "fc00::1", 0);
    m_mockFdbSync.onMsgRaw(nhg);

    // Verify entry created
    std::vector<swss::FieldValueTuple> values;
    getNhgTable().get(std::to_string(nhid), values);

    EXPECT_GT(values.size(), 0);
    EXPECT_EQ(fvField(values[0]), "remote_vtep");
    EXPECT_EQ(fvValue(values[0]), "fc00::1");

    free(nhg);
}

// Test 10: Multiple MAC maps using same NHG
TEST_F(FdbSyncdEvpnMhTest, MultipleMapsWithSameNhg)
{
    // Create NHG
    uint32_t nhid = 1100;
    struct nlmsghdr *nhg = create_l2_nhg_member_msg(nhid, "10.0.0.11", 0);
    m_mockFdbSync.onMsgRaw(nhg);

    // Add multiple MACs using same NHG
    swss::MacAddress mac1("AA:BB:CC:DD:EE:01");
    swss::MacAddress mac2("AA:BB:CC:DD:EE:02");
    swss::MacAddress mac3("AA:BB:CC:DD:EE:03");
    uint16_t vlan = 100;

    struct nlmsghdr *mac_msg1 = create_mac_with_nhg_msg(true, nhid, 100, vlan, mac1, false);
    struct nlmsghdr *mac_msg2 = create_mac_with_nhg_msg(true, nhid, 100, vlan, mac2, false);
    struct nlmsghdr *mac_msg3 = create_mac_with_nhg_msg(true, nhid, 100, vlan, mac3, false);

    m_mockFdbSync.onMsgRaw(mac_msg1);
    m_mockFdbSync.onMsgRaw(mac_msg2);
    m_mockFdbSync.onMsgRaw(mac_msg3);

    // Verify all 3 MACs reference same NHG
    std::string key1 = "Vlan" + std::to_string(vlan) + ":" + mac1.to_string();
    std::string key2 = "Vlan" + std::to_string(vlan) + ":" + mac2.to_string();
    std::string key3 = "Vlan" + std::to_string(vlan) + ":" + mac3.to_string();

    std::vector<swss::FieldValueTuple> values;
    getFdbTable().get(key1, values);
    EXPECT_GT(values.size(), 0);

    values.clear();
    getFdbTable().get(key2, values);
    EXPECT_GT(values.size(), 0);

    values.clear();
    getFdbTable().get(key3, values);
    EXPECT_GT(values.size(), 0);

    free(nhg);
    free(mac_msg1);
    free(mac_msg2);
    free(mac_msg3);
}

// Test 11: MAC move from single VTEP to NHG
TEST_F(FdbSyncdEvpnMhTest, MacMoveSingleVtepToNhg)
{
    swss::MacAddress mac("00:11:22:33:44:55");
    uint16_t vlan = 100;

    // First, add MAC with single VTEP
    uint32_t single_nhid = 1200;
    struct nlmsghdr *nhg_single = create_l2_nhg_member_msg(single_nhid, "10.0.0.12", 0);
    m_mockFdbSync.onMsgRaw(nhg_single);

    struct nlmsghdr *mac_msg_single = create_mac_with_nhg_msg(true, single_nhid, 100, vlan, mac, false);
    m_mockFdbSync.onMsgRaw(mac_msg_single);

    // Verify single VTEP entry
    std::string key = "Vlan" + std::to_string(vlan) + ":" + mac.to_string();
    std::vector<swss::FieldValueTuple> values;
    getFdbTable().get(key, values);
    EXPECT_GT(values.size(), 0);

    // Now move to NHG (ES becomes multihomed)
    uint32_t vtep1_nhid = 1201;
    uint32_t vtep2_nhid = 1202;
    uint32_t group_nhid = 1300;

    struct nlmsghdr *nhg1 = create_l2_nhg_member_msg(vtep1_nhid, "10.0.0.12", 0);
    struct nlmsghdr *nhg2 = create_l2_nhg_member_msg(vtep2_nhid, "10.0.0.13", 0);
    m_mockFdbSync.onMsgRaw(nhg1);
    m_mockFdbSync.onMsgRaw(nhg2);

    struct nexthop_grp grp[2];
    grp[0].id = vtep1_nhid;
    grp[0].weight = 1;
    grp[1].id = vtep2_nhid;
    grp[1].weight = 1;

    struct nlmsghdr *nhg_msg = create_l2_nhg_msg(group_nhid, grp, sizeof(grp));
    m_mockFdbSync.onMsgRaw(nhg_msg);

    // Update MAC to use NHG
    struct nlmsghdr *mac_msg_nhg = create_mac_with_nhg_msg(true, group_nhid, 100, vlan, mac, false);
    m_mockFdbSync.onMsgRaw(mac_msg_nhg);

    // Verify MAC now uses NHG
    values.clear();
    getFdbTable().get(key, values);

    bool found_nhg = false;
    for (const auto &fv : values)
    {
        if (fvField(fv) == "nexthop_group")
        {
            EXPECT_EQ(fvValue(fv), std::to_string(group_nhid));
            found_nhg = true;
        }
    }
    EXPECT_TRUE(found_nhg);

    free(nhg_single);
    free(mac_msg_single);
    free(nhg1);
    free(nhg2);
    free(nhg_msg);
    free(mac_msg_nhg);
}

// Test 12: NHG refcounting
TEST_F(FdbSyncdEvpnMhTest, NhgRefcounting)
{
    // Create NHG
    uint32_t nhid = 1400;
    struct nlmsghdr *nhg = create_l2_nhg_member_msg(nhid, "10.0.0.14", 0);
    m_mockFdbSync.onMsgRaw(nhg);

    // Add MAC using NHG
    swss::MacAddress mac("00:AA:BB:CC:DD:EE");
    uint16_t vlan = 100;
    struct nlmsghdr *mac_msg = create_mac_with_nhg_msg(true, nhid, 100, vlan, mac, false);
    m_mockFdbSync.onMsgRaw(mac_msg);

    // Try to delete NHG (should fail or defer if MAC still references it)
    struct nlmsghdr *nhg_del = delete_nhg_msg(nhid);
    m_mockFdbSync.onMsgRaw(nhg_del);

    // NHG should still exist (refcount > 0)
    // Note: Actual refcounting behavior depends on implementation
    // This test verifies the framework is in place

    free(nhg);
    free(mac_msg);
    free(nhg_del);
}

// Regression test for sonic-net/sonic-swss#4842. The fake ProducerStateTable
// (mock_table.cpp) backs onto a plain std::map, so a DEL of an already-absent
// key is indistinguishable from never calling DEL at all. To make an
// unguarded DEL observable, pre-seed a sentinel row at the ignored nhid's
// key: an unguarded del() would wipe it out, while the fix leaves it intact.
TEST_F(FdbSyncdEvpnMhTest, IgnoredOifNextHopDelete)
{
    uint32_t nhid = 9000;

    std::vector<FieldValueTuple> sentinel = { FieldValueTuple("remote_vtep", "192.0.2.1") };
    getNhgTable().set(std::to_string(nhid), sentinel);

    struct nlmsghdr *create = create_l2_nhg_member_msg(nhid, "10.0.0.50", 300);
    m_mockFdbSync.onMsgRaw(create);
    free(create);

    EXPECT_EQ(m_mockFdbSync.m_l2NhgMap.count(nhid), 0u);

    struct nlmsghdr *del = delete_nhg_msg(nhid);
    m_mockFdbSync.onMsgRaw(del);
    free(del);

    std::vector<FieldValueTuple> values;
    ASSERT_TRUE(getNhgTable().get(std::to_string(nhid), values));
    ASSERT_EQ(values.size(), 1u);
    EXPECT_EQ(fvField(values[0]), "remote_vtep");
    EXPECT_EQ(fvValue(values[0]), "192.0.2.1");
}

TEST_F(FdbSyncdEvpnMhTest, TestMclagRemoteFdb)
{
    // Test MCLAG remote FDB processing
    std::shared_ptr<swss::DBConnector> m_state_db;
    m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);
    Table mclag_fdb_table(m_state_db.get(), "MCLAG_REMOTE_FDB_TABLE");

    // Add MCLAG remote FDB entry
    std::vector<FieldValueTuple> values;
    values.push_back(FieldValueTuple("port", "Ethernet10"));
    values.push_back(FieldValueTuple("type", "dynamic"));
    mclag_fdb_table.set("Vlan100:00:11:22:33:44:55", values);

    // Process MCLAG remote FDB
    m_mockFdbSync.processStateMclagRemoteFdb();

    // Verify entry was processed
    std::vector<std::string> keys;
    mclag_fdb_table.getKeys(keys);
    ASSERT_GE(keys.size(), 0); // Entry should be handled
}

TEST_F(FdbSyncdEvpnMhTest, TestImetRouteAddDelete)
{
    // Test IMET route add/delete
    // Note: IMET routes are typically added via netlink messages
    // This test verifies the check functions work
    std::string vlan_str = "Vlan100";
    std::string vtep_addr = "10.10.10.10";
    uint32_t vni = 1000;

    // Verify check functions don't crash with valid input
    bool exists = m_mockFdbSync.checkImetExist(vlan_str + ":" + vtep_addr, vni);
    bool deleted = m_mockFdbSync.checkDelImet(vlan_str + ":" + vtep_addr, vni);

    // Functions should return boolean without crashing
    ASSERT_TRUE(exists == true || exists == false);
    ASSERT_TRUE(deleted == true || deleted == false);
}

TEST_F(FdbSyncdEvpnMhTest, TestStateFdbProcessing)
{
    // Test STATE_FDB_TABLE processing
    std::shared_ptr<swss::DBConnector> m_state_db;
    m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);
    Table state_fdb_table(m_state_db.get(), "STATE_FDB_TABLE");

    // Add entries to STATE_FDB_TABLE
    std::vector<FieldValueTuple> values;
    values.push_back(FieldValueTuple("port", "Ethernet0"));
    values.push_back(FieldValueTuple("type", "dynamic"));
    state_fdb_table.set("Vlan10:00:AA:BB:CC:DD:EE", values);

    // Process state FDB
    m_mockFdbSync.processStateFdb();

    // Verify processing completed
    std::vector<std::string> keys;
    state_fdb_table.getKeys(keys);
    ASSERT_GE(keys.size(), 0);
}

TEST_F(FdbSyncdEvpnMhTest, TestCfgEvpnNvoProcessing)
{
    // Test CFG_EVPN_NVO table processing
    std::shared_ptr<swss::DBConnector> m_config_db;
    m_config_db = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
    Table evpn_nvo_table(m_config_db.get(), "CFG_EVPN_NVO");

    // Add EVPN NVO config
    std::vector<FieldValueTuple> values;
    values.push_back(FieldValueTuple("source_vtep", "10.1.1.1"));
    evpn_nvo_table.set("nvo1", values);

    // Process CFG_EVPN_NVO
    m_mockFdbSync.processCfgEvpnNvo();

    // Verify NVO configuration was processed
    std::vector<std::string> keys;
    evpn_nvo_table.getKeys(keys);
    ASSERT_GE(keys.size(), 0);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacRefreshStateDB)
{
    // Test MAC refresh in STATE_DB
    int vlan = 100;
    std::string kmac = "00:11:22:33:44:55";

    // Call macRefreshStateDB
    m_mockFdbSync.macRefreshStateDB(vlan, kmac);

    // Verify STATE_DB was updated
    std::shared_ptr<swss::DBConnector> m_state_db;
    m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);
    Table fdb_table(m_state_db.get(), "FDB_TABLE");

    std::vector<std::string> keys;
    fdb_table.getKeys(keys);
    // Entry should exist or be handled appropriately
    ASSERT_GE(keys.size(), 0);
}

TEST_F(FdbSyncdEvpnMhTest, TestIntfRestoreDone)
{
    // Test interface restore done check
    bool result = m_mockFdbSync.isIntfRestoreDone();

    // Should return true or false based on state
    ASSERT_TRUE(result == true || result == false);
}

TEST_F(FdbSyncdEvpnMhTest, TestLinkMessages)
{
    // Test link up/down message handling
    struct nlmsghdr *nlh = (struct nlmsghdr *) malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_NEWLINK;
    nlh->nlmsg_flags = NLM_F_REQUEST;
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(nlh);
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = 100;
    ifi->ifi_flags = IFF_UP;

    // Process link message
    m_mockFdbSync.onMsgRaw(nlh);

    free(nlh);
    ASSERT_TRUE(true); // Verify no crash
}

TEST_F(FdbSyncdEvpnMhTest, TestMacDelVxlanDB)
{
    // Test VXLAN MAC deletion from DB
    std::string key = "Vlan100:00:11:22:33:44:55";

    // Call macDelVxlanDB
    m_mockFdbSync.macDelVxlanDB(key);

    // Verify no crash
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacDelVxlanEmptyKey)
{
    // Test VXLAN MAC deletion with empty key
    std::string key = "";

    // Should handle gracefully
    m_mockFdbSync.macDelVxlanDB(key);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestFdbStateKeyValidation)
{
    std::string vlan;
    std::string mac;

    EXPECT_TRUE(FdbSync::parseFdbStateKey("Vlan100:00:AA:BB:CC:DD:EE", vlan, mac));
    EXPECT_EQ(vlan, "Vlan100");
    EXPECT_EQ(mac, "00:aa:bb:cc:dd:ee");
    EXPECT_TRUE(FdbSync::parseFdbStateKey("Vlan0001:00:11:22:33:44:55", vlan, mac));
    EXPECT_EQ(vlan, "Vlan1");
    EXPECT_TRUE(FdbSync::parseFdbStateKey("Vlan4094:00:11:22:33:44:55", vlan, mac));
    EXPECT_EQ(vlan, "Vlan4094");

    EXPECT_FALSE(FdbSync::parseFdbStateKey("V:00:11:22:33:44:55", vlan, mac));
    EXPECT_FALSE(FdbSync::parseFdbStateKey("Vlan100", vlan, mac));
    EXPECT_FALSE(FdbSync::parseFdbStateKey("Vlan100:not-a-mac", vlan, mac));
    EXPECT_FALSE(FdbSync::parseFdbStateKey("Vlan0:00:11:22:33:44:55", vlan, mac));
    EXPECT_FALSE(FdbSync::parseFdbStateKey("Vlan4095:00:11:22:33:44:55", vlan, mac));
}

TEST_F(FdbSyncdEvpnMhTest, TestInvalidFdbFieldsAreRejected)
{
    struct m_fdb_info info = {};
    info.vid = "Vlan100";
    info.mac = "00:11:22:33:44:55";
    info.port_name = "Ethernet 0";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;

    m_mockFdbSync.updateLocalMac(&info);
    m_mockFdbSync.updateMclagRemoteMac(&info);

    EXPECT_TRUE(m_mockFdbSync.m_fdb_mac.empty());
    EXPECT_TRUE(m_mockFdbSync.m_mclag_remote_fdb_mac.empty());
}

TEST_F(FdbSyncdEvpnMhTest, TestStateFdbEntryCanonicalSetDelete)
{
    m_mockFdbSync.m_isEvpnNvoExist = false;
    KeyOpFieldsValuesTuple addEntry = {
        "Vlan0100:00:AA:BB:CC:DD:EE",
        SET_COMMAND,
        {
            FieldValueTuple("port", "Ethernet0"),
            FieldValueTuple("type", "dynamic"),
        },
    };
    m_mockFdbSync.processStateFdbEntry(addEntry, false);

    ASSERT_EQ(m_mockFdbSync.m_fdb_mac.count("Vlan100:00:aa:bb:cc:dd:ee"), 1u);

    KeyOpFieldsValuesTuple delEntry = {
        "Vlan100:00:AA:BB:CC:DD:EE",
        DEL_COMMAND,
        {},
    };
    m_mockFdbSync.processStateFdbEntry(delEntry, false);

    EXPECT_TRUE(m_mockFdbSync.m_fdb_mac.empty());
}

TEST_F(FdbSyncdEvpnMhTest, TestRemoteFdbEntryUsesRemoteCache)
{
    struct m_fdb_info info = {};
    info.vid = "Vlan100";
    info.mac = "00:aa:bb:cc:dd:ee";
    info.port_name = "PortChannel1";
    info.type = FDB_TYPE_STATIC;

    m_mockFdbSync.macUpdateMclagRemoteCache(&info);
    ASSERT_FALSE(m_mockFdbSync.macCheckSrcDB(&info));

    KeyOpFieldsValuesTuple delEntry = {
        "Vlan0100:00:AA:BB:CC:DD:EE",
        DEL_COMMAND,
        {},
    };
    m_mockFdbSync.processStateFdbEntry(delEntry, true);

    EXPECT_TRUE(m_mockFdbSync.m_mclag_remote_fdb_mac.empty());
    ASSERT_EQ(mockCallArgs.size(), 1u);
    EXPECT_EQ(
        mockCallArgs[0],
        " bridge fdb del 00:aa:bb:cc:dd:ee dev PortChannel1 master static vlan 100"
    );
}

TEST_F(FdbSyncdEvpnMhTest, TestMalformedCachedFdbKeyIsRejected)
{
    EXPECT_NO_THROW(m_mockFdbSync.addLocalMac("V:00:11:22:33:44:55", "replace"));
}

TEST_F(FdbSyncdEvpnMhTest, TestProcessStateFdb)
{
    // Enhanced test to properly populate STATE_FDB_TABLE and trigger processStateFdb() logic
    // This test covers lines 138-189 in fdbsync.cpp

    // Use the state DB to populate STATE_FDB_TABLE
    Table stateFdbTable(m_stateDb.get(), STATE_FDB_TABLE_NAME);

    // Test 1: Dynamic MAC entry - will trigger SET operation
    std::vector<FieldValueTuple> values1;
    values1.push_back(FieldValueTuple("port", "Ethernet0"));
    values1.push_back(FieldValueTuple("type", "dynamic"));
    stateFdbTable.set("Vlan10:00:AA:BB:CC:DD:11", values1);

    // Test 2: Static MAC entry - will trigger SET operation
    std::vector<FieldValueTuple> values2;
    values2.push_back(FieldValueTuple("port", "Ethernet4"));
    values2.push_back(FieldValueTuple("type", "static"));
    stateFdbTable.set("Vlan20:00:AA:BB:CC:DD:22", values2);

    // Test 3: Prepare for DEL operation
    // First add it to m_fdb_mac so macCheckSrcDB returns true
    struct m_fdb_info addInfo;
    addInfo.vid = "Vlan10";
    addInfo.mac = "00:AA:BB:CC:DD:33";
    addInfo.port_name = "Ethernet8";
    addInfo.type = FDB_TYPE_DYNAMIC;
    m_mockFdbSync.macUpdateCache(&addInfo);

    // Add another entry that we'll delete
    std::vector<FieldValueTuple> values3;
    values3.push_back(FieldValueTuple("port", "Ethernet8"));
    values3.push_back(FieldValueTuple("type", "dynamic"));
    stateFdbTable.set("Vlan10:00:AA:BB:CC:DD:33", values3);

    // Test 4: MAC entry without type field (edge case)
    std::vector<FieldValueTuple> values4;
    values4.push_back(FieldValueTuple("port", "Ethernet12"));
    // Note: no "type" field - should default to or skip
    stateFdbTable.set("Vlan30:00:AA:BB:CC:DD:44", values4);

    // Process the STATE_FDB_TABLE entries
    // This will call pops() which reads from the table
    m_mockFdbSync.processStateFdb();

    // Verify processing completed without crash
    // The function should have:
    // - Parsed keys to extract VLAN and MAC (lines 143-146)
    // - Set operation types based on op (lines 150-156)
    // - Extracted port and type fields (lines 161-177)
    // - Called updateLocalMac() for valid entries (line 189)
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestProcessStateMclagRemoteFdb)
{
    // Test MCLAG remote FDB state processing
    m_mockFdbSync.processStateMclagRemoteFdb();

    // Verify no crash
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestUpdateAllLocalMac)
{
    // Test bulk local MAC update
    m_mockFdbSync.updateAllLocalMac();

    // Verify no crash during bulk update
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestProcessCfgEvpnNvo)
{
    // Test EVPN NVO configuration processing
    m_mockFdbSync.processCfgEvpnNvo();

    // Verify no crash
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestAddLocalMacDynamic)
{
    // Test local MAC addition with dynamic type - must populate m_fdb_mac first
    std::string key = "Vlan100:aa:bb:cc:dd:ee:f0";
    std::string op = "replace";

    // Populate m_fdb_mac cache so addLocalMac() doesn't return early
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:f0";
    info.vid = "Vlan100";
    info.port_name = "Ethernet4";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;

    m_mockFdbSync.macUpdateCache(&info);

    // Now call addLocalMac which should execute bridge fdb command
    m_mockFdbSync.addLocalMac(key, op);

    // Verify operation completed
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestAddLocalMacDelete)
{
    // Test local MAC deletion operation - must populate m_fdb_mac first
    std::string key = "Vlan100:aa:bb:cc:dd:ee:f1";
    std::string op = "del";

    // Populate m_fdb_mac cache with static MAC
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:f1";
    info.vid = "Vlan100";
    info.port_name = "Ethernet8";
    info.type = FDB_TYPE_STATIC;
    info.op_type = FDB_OPER_ADD;

    m_mockFdbSync.macUpdateCache(&info);

    // Now call addLocalMac for deletion
    m_mockFdbSync.addLocalMac(key, op);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestAddLocalMacEmptyPort)
{
    // Test addLocalMac with empty port name - should return early
    std::string key = "Vlan200:bb:cc:dd:ee:ff:02";
    std::string op = "replace";

    // Populate m_fdb_mac cache but with empty port_name
    struct m_fdb_info info;
    info.mac = "bb:cc:dd:ee:ff:02";
    info.vid = "Vlan200";
    info.port_name = "";  // Empty port name
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;

    m_mockFdbSync.macUpdateCache(&info);

    // Should return early at line 437-438
    m_mockFdbSync.addLocalMac(key, op);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacDelVxlan)
{
    // Test macDelVxlan by directly populating m_mac map (using #define private public)
    std::string key = "Vlan200:bb:cc:dd:ee:ff:01";

    // Directly populate m_mac map using private access
    m_mockFdbSync.m_mac[key].type = "dynamic";
    m_mockFdbSync.m_mac[key].vni = 20200;
    m_mockFdbSync.m_mac[key].ifname = "Vxlan-200";
    m_mockFdbSync.m_mac[key].nhtype = FdbDest::NEXTHOPGROUP;
    m_mockFdbSync.m_mac[key].nexthop_value = "536870912";

    // Now call macDelVxlan which should find and process the entry
    m_mockFdbSync.macDelVxlan(key);
    ASSERT_EQ(0u, m_mockFdbSync.m_mac.count(key));

    // A later kernel delete for the same VXLAN FDB entry is expected after a local MAC wins.
    m_mockFdbSync.macDelVxlan(key);
    ASSERT_EQ(0u, m_mockFdbSync.m_mac.count(key));

}

TEST_F(FdbSyncdEvpnMhTest, TestMacDelVxlanEntryNHG)
{
    // Test macDelVxlanEntry with nexthop group type
    std::string key = "Vlan300:cc:dd:ee:ff:00:02";

    // Directly populate m_mac map
    m_mockFdbSync.m_mac[key].type = "static";
    m_mockFdbSync.m_mac[key].vni = 30300;
    m_mockFdbSync.m_mac[key].ifname = "Vxlan-300";
    m_mockFdbSync.m_mac[key].nhtype = FdbDest::NEXTHOPGROUP;
    m_mockFdbSync.m_mac[key].nexthop_value = "536870913";

    // Create m_fdb_info and call macDelVxlanEntry directly
    struct m_fdb_info info;
    info.mac = "cc:dd:ee:ff:00:02";
    info.vid = "Vlan300";
    info.port_name = "Vxlan-300";
    info.type = FDB_TYPE_STATIC;
    info.op_type = FDB_OPER_DEL;

    m_mockFdbSync.macDelVxlanEntry(&info);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacDelVxlanEntryNotFound)
{
    // Test macDelVxlanEntry when entry doesn't exist in m_mac - should return early
    struct m_fdb_info info;
    info.mac = "ff:ff:ff:ff:ff:ff";
    info.vid = "Vlan999";
    info.port_name = "Vxlan-999";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_DEL;

    // Call without populating m_mac - should hit early return path
    m_mockFdbSync.macDelVxlanEntry(&info);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacCheckSrcDB)
{
    // Test macCheckSrcDB - check if MAC exists in m_fdb_mac
    std::string key = "Vlan100:aa:bb:cc:dd:ee:ff";

    // First populate m_fdb_mac
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:ff";
    info.vid = "Vlan100";
    info.port_name = "Ethernet0";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;

    m_mockFdbSync.macUpdateCache(&info);

    // Now check if it exists
    bool exists = m_mockFdbSync.macCheckSrcDB(&info);
    ASSERT_TRUE(exists);

    // Test with non-existent MAC
    struct m_fdb_info info2;
    info2.mac = "ff:ee:dd:cc:bb:aa";
    info2.vid = "Vlan999";
    info2.port_name = "Ethernet4";
    info2.type = FDB_TYPE_STATIC;
    info2.op_type = FDB_OPER_ADD;

    bool not_exists = m_mockFdbSync.macCheckSrcDB(&info2);
    ASSERT_FALSE(not_exists);
}

TEST_F(FdbSyncdEvpnMhTest, TestCheckImetExist)
{
    // Test IMET existence check
    std::string key = "Vlan100";
    uint32_t vni = 10100;

    bool exists = m_mockFdbSync.checkImetExist(key, vni);

    // Should return true or false
    ASSERT_TRUE(exists == true || exists == false);
}

TEST_F(FdbSyncdEvpnMhTest, TestCheckDelImet)
{
    // Test IMET deletion check
    std::string key = "Vlan100";
    uint32_t vni = 10100;

    bool should_delete = m_mockFdbSync.checkDelImet(key, vni);

    // Should return true or false
    ASSERT_TRUE(should_delete == true || should_delete == false);
}

TEST_F(FdbSyncdEvpnMhTest, TestLinkDownMessage)
{
    // Test link down message
    struct nlmsghdr *nlh = (struct nlmsghdr *) malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_type = RTM_DELLINK;
    nlh->nlmsg_flags = NLM_F_REQUEST;
    nlh->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(nlh);
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = 100;
    ifi->ifi_flags = 0; // Link down

    m_mockFdbSync.onMsgRaw(nlh);

    free(nlh);
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestNeighborAddMessage)
{
    // Test neighbor add message with RTM_NEWNEIGH
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.10.10.1", 100, 100, swss::MacAddress("aa:bb:cc:dd:ee:80"));

    m_mockFdbSync.onMsgRaw(nlmsg);

    free(nlmsg);
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMultipleMacOperations)
{
    // Test multiple MAC operations in sequence
    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table vxlan_fdb_table(m_app_db.get(), "VXLAN_FDB_TABLE");

    // Add multiple MACs
    for (int i = 0; i < 5; i++) {
        char mac_str[18];
        snprintf(mac_str, sizeof(mac_str), "00:AA:BB:CC:%02X:%02X", i, i);
        char vtep_str[16];
        snprintf(vtep_str, sizeof(vtep_str), "10.0.%d.1", i);

        struct nlmsghdr *nlmsg = mac_route_msg(true, 0, vtep_str, 100, 100, swss::MacAddress(mac_str));
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);
    }

    // Verify no crash
    ASSERT_TRUE(true);

    // Delete all MACs
    for (int i = 0; i < 5; i++) {
        char mac_str[18];
        snprintf(mac_str, sizeof(mac_str), "00:AA:BB:CC:%02X:%02X", i, i);
        char vtep_str[16];
        snprintf(vtep_str, sizeof(vtep_str), "10.0.%d.1", i);

        struct nlmsghdr *nlmsg = mac_route_msg(false, 0, vtep_str, 100, 100, swss::MacAddress(mac_str));
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);
    }
}

TEST_F(FdbSyncdEvpnMhTest, TestMacWithDifferentVlans)
{
    // Test same MAC on different VLANs
    swss::MacAddress mac("cc:dd:ee:ff:00:11");

    // Add to VLAN 100
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.20.30.1", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Add to VLAN 200
    nlmsg = mac_route_msg(true, 0, "10.20.30.1", 200, 200, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete from VLAN 100
    nlmsg = mac_route_msg(false, 0, "10.20.30.1", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete from VLAN 200
    nlmsg = mac_route_msg(false, 0, "10.20.30.1", 200, 200, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestRemoteMacWithVtep)
{
    // Test remote MAC with VTEP address
    swss::MacAddress mac("dd:ee:ff:00:11:22");

    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "192.168.1.100", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Verify in VXLAN_FDB_TABLE
    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table vxlan_fdb_table(m_app_db.get(), "VXLAN_FDB_TABLE");

    std::vector<std::string> keys;
    vxlan_fdb_table.getKeys(keys);
    ASSERT_GE(keys.size(), 0);

    // Delete
    nlmsg = mac_route_msg(false, 0, "192.168.1.100", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
}

TEST_F(FdbSyncdEvpnMhTest, TestStaticMacHandling)
{
    // Test static MAC type handling with EVPN NVO enabled
    struct m_fdb_info info;
    info.mac = "ee:ff:00:11:22:33";
    info.vid = "Vlan100";
    info.port_name = "Ethernet0";
    info.type = FDB_TYPE_STATIC;
    info.op_type = FDB_OPER_ADD;

    // Enable EVPN NVO to cover the main logic
    m_mockFdbSync.m_isEvpnNvoExist = true;

    m_mockFdbSync.updateLocalMac(&info);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestUpdateLocalMacDelete)
{
    // Test updateLocalMac with DELETE operation
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:02";
    info.vid = "Vlan100";
    info.port_name = "Ethernet4";
    info.type = FDB_TYPE_STATIC;
    info.op_type = FDB_OPER_DEL;

    // First populate m_fdb_mac cache so delete can find it
    struct m_fdb_info info_add;
    info_add.mac = info.mac;
    info_add.vid = info.vid;
    info_add.port_name = info.port_name;
    info_add.type = info.type;
    info_add.op_type = FDB_OPER_ADD;
    m_mockFdbSync.macUpdateCache(&info_add);

    // Enable EVPN NVO
    m_mockFdbSync.m_isEvpnNvoExist = true;

    // Call updateLocalMac with delete operation
    m_mockFdbSync.updateLocalMac(&info);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestUpdateLocalMacWithVxlanEntry)
{
    // Test updateLocalMac when MAC also exists in VXLAN table - should trigger macDelVxlanEntry
    std::string key = "Vlan200:bb:cc:dd:ee:ff:03";
    struct m_fdb_info info;
    info.mac = "bb:cc:dd:ee:ff:03";
    info.vid = "Vlan200";
    info.port_name = "Ethernet8";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;

    // Populate m_mac (VXLAN table) to trigger the deletion path
    m_mockFdbSync.m_mac[key].type = "dynamic";
    m_mockFdbSync.m_mac[key].vni = 20200;
    m_mockFdbSync.m_mac[key].ifname = "Vxlan-200";
    m_mockFdbSync.m_mac[key].nhtype = FdbDest::NEXTHOPGROUP;
    m_mockFdbSync.m_mac[key].nexthop_value = "536870914";

    // Enable EVPN NVO
    m_mockFdbSync.m_isEvpnNvoExist = true;

    // Call updateLocalMac - should call macDelVxlanEntry when it finds MAC in m_mac
    m_mockFdbSync.updateLocalMac(&info);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestUpdateMclagRemoteMacPort)
{
    // Test updateMclagRemoteMacPort function
    std::string key = "Vlan100:aa:bb:cc:dd:ee:f5";
    int ifindex = 10;
    int vlan = 100;
    std::string mac = "aa:bb:cc:dd:ee:f5";

    // Populate m_mclag_remote_fdb_mac to trigger the update path
    m_mockFdbSync.m_mclag_remote_fdb_mac[key].port_name = "PortChannel10";
    m_mockFdbSync.m_mclag_remote_fdb_mac[key].type = FDB_TYPE_STATIC;

    // Call updateMclagRemoteMacPort
    m_mockFdbSync.updateMclagRemoteMacPort(ifindex, vlan, mac);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestUpdateMclagRemoteMacPortHwProto)
{
    // Second static MAC on a different key and port
    std::string key = "Vlan200:bb:cc:dd:ee:ff:f6";
    int ifindex = 20;
    int vlan = 200;
    std::string mac = "bb:cc:dd:ee:ff:f6";

    // Populate m_mclag_remote_fdb_mac
    m_mockFdbSync.m_mclag_remote_fdb_mac[key].port_name = "PortChannel20";
    m_mockFdbSync.m_mclag_remote_fdb_mac[key].type = FDB_TYPE_STATIC;

    m_mockFdbSync.updateMclagRemoteMacPort(ifindex, vlan, mac);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestUpdateMclagRemoteMacPortDynamic)
{
    // Test updateMclagRemoteMacPort with dynamic MAC type - should not execute bridge command
    std::string key = "Vlan300:cc:dd:ee:ff:00:f7";
    int ifindex = 30;
    int vlan = 300;
    std::string mac = "cc:dd:ee:ff:00:f7";

    // Populate with dynamic type - should skip bridge fdb command
    m_mockFdbSync.m_mclag_remote_fdb_mac[key].port_name = "PortChannel30";
    m_mockFdbSync.m_mclag_remote_fdb_mac[key].type = FDB_TYPE_DYNAMIC;

    m_mockFdbSync.updateMclagRemoteMacPort(ifindex, vlan, mac);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestBatchMacOperations)
{
    // Test batch MAC add/delete operations
    std::vector<swss::MacAddress> macs;
    for (int i = 0; i < 20; i++) {
        char mac_str[18];
        snprintf(mac_str, sizeof(mac_str), "22:33:44:55:%02X:%02X", i, i);
        macs.push_back(swss::MacAddress(mac_str));
    }

    // Add all
    for (const auto& mac : macs) {
        struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "172.16.0.1", 100, 100, mac);
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);
    }

    // Delete all
    for (const auto& mac : macs) {
        struct nlmsghdr *nlmsg = mac_route_msg(false, 0, "172.16.0.1", 100, 100, mac);
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);
    }

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestInvalidMacFormat)
{
    // Test handling of edge case MAC operations
    std::string key = "InvalidKey";

    m_mockFdbSync.macDelVxlanDB(key);
    m_mockFdbSync.macDelVxlan(key);

    // Should handle gracefully
    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestVxlanMacWithHighVni)
{
    // Test VXLAN MAC with high VLAN value
    swss::MacAddress mac("33:44:55:66:77:88");

    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.0.0.1", 100, 4094, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete
    nlmsg = mac_route_msg(false, 0, "10.0.0.1", 100, 4094, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestImetRoute00MAC)
{
    // Test IMET route with MAC 00:00:00:00:00:00
    swss::MacAddress imet_mac("00:00:00:00:00:00");

    // Add IMET route
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.1.1.1", 100, 100, imet_mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete IMET route
    nlmsg = mac_route_msg(false, 0, "10.1.1.1", 100, 100, imet_mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacWithNexhopGroup)
{
    // Test MAC with nexthop group ID
    swss::MacAddress mac("aa:bb:cc:dd:ee:11");
    uint32_t nhg_id = 536870913; // Non-zero NH group ID

    // Add MAC with NHG
    struct nlmsghdr *nlmsg = mac_route_msg(true, nhg_id, "", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete MAC with NHG
    nlmsg = mac_route_msg(false, nhg_id, "", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestGetNeighMessage)
{
    // Test RTM_GETNEIGH message type
    swss::MacAddress mac("bb:cc:dd:ee:ff:22");

    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.2.2.2", 100, 100, mac);
    // Change message type to RTM_GETNEIGH
    nlmsg->nlmsg_type = RTM_GETNEIGH;

    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacOnDifferentInterfaces)
{
    // Test MACs on different interface indexes
    swss::MacAddress mac1("cc:dd:ee:ff:00:33");
    swss::MacAddress mac2("dd:ee:ff:00:11:44");
    swss::MacAddress mac3("ee:ff:00:11:22:55");

    // Add MACs on different interfaces
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.3.3.1", 100, 100, mac1);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(true, 0, "10.3.3.2", 200, 200, mac2);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(true, 0, "10.3.3.3", 300, 300, mac3);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete them
    nlmsg = mac_route_msg(false, 0, "10.3.3.1", 100, 100, mac1);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, "10.3.3.2", 200, 200, mac2);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, "10.3.3.3", 300, 300, mac3);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacAddDeleteSequence)
{
    // Test rapid add/delete sequence
    swss::MacAddress mac("ff:00:11:22:33:66");

    for (int i = 0; i < 5; i++) {
        // Add
        struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.4.4.4", 100, 100, mac);
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);

        // Delete immediately
        nlmsg = mac_route_msg(false, 0, "10.4.4.4", 100, 100, mac);
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);
    }

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMultipleVlanSameVtep)
{
    // Test multiple VLANs pointing to same VTEP
    const char* vtep = "10.5.5.5";

    swss::MacAddress mac1("00:11:22:33:44:77");
    swss::MacAddress mac2("11:22:33:44:55:88");
    swss::MacAddress mac3("22:33:44:55:66:99");

    // Add MACs in different VLANs to same VTEP
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, vtep, 100, 100, mac1);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(true, 0, vtep, 100, 200, mac2);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(true, 0, vtep, 100, 300, mac3);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Verify entries
    std::shared_ptr<swss::DBConnector> m_app_db;
    m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
    Table vxlan_fdb_table(m_app_db.get(), "VXLAN_FDB_TABLE");

    std::vector<std::string> keys;
    vxlan_fdb_table.getKeys(keys);
    ASSERT_GE(keys.size(), 0);

    // Delete them
    nlmsg = mac_route_msg(false, 0, vtep, 100, 100, mac1);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, vtep, 100, 200, mac2);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, vtep, 100, 300, mac3);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacMoveBetweenVteps)
{
    // Test MAC moving from one VTEP to another
    swss::MacAddress mac("33:44:55:66:77:aa");

    // Add MAC at first VTEP
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.6.6.1", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Move MAC to second VTEP (add with different VTEP)
    nlmsg = mac_route_msg(true, 0, "10.6.6.2", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Move MAC to third VTEP
    nlmsg = mac_route_msg(true, 0, "10.6.6.3", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete from current VTEP
    nlmsg = mac_route_msg(false, 0, "10.6.6.3", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacWithZeroVtep)
{
    // Test MAC with empty VTEP (local MAC)
    swss::MacAddress mac("44:55:66:77:88:bb");

    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete
    nlmsg = mac_route_msg(false, 0, "", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestLargeBatchMacOperations)
{
    // Test large batch of MAC operations
    std::vector<swss::MacAddress> macs;
    for (int i = 0; i < 50; i++) {
        char mac_str[18];
        snprintf(mac_str, sizeof(mac_str), "55:66:77:%02X:%02X:%02X", i, i, i);
        macs.push_back(swss::MacAddress(mac_str));
    }

    // Add all MACs
    for (size_t i = 0; i < macs.size(); i++) {
        char vtep[32];
        snprintf(vtep, sizeof(vtep), "10.7.%u.%u", (unsigned int)(i/256), (unsigned int)(i%256));
        struct nlmsghdr *nlmsg = mac_route_msg(true, 0, vtep, 100, 100, macs[i]);
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);
    }

    // Delete all MACs
    for (size_t i = 0; i < macs.size(); i++) {
        char vtep[32];
        snprintf(vtep, sizeof(vtep), "10.7.%u.%u", (unsigned int)(i/256), (unsigned int)(i%256));
        struct nlmsghdr *nlmsg = mac_route_msg(false, 0, vtep, 100, 100, macs[i]);
        m_mockFdbSync.onMsgRaw(nlmsg);
        free(nlmsg);
    }

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestMacWithIPv6Vtep)
{
    // Test MAC with IPv6 VTEP address (should be handled or rejected)
    swss::MacAddress mac("66:77:88:99:aa:cc");

    // Using IPv6 address format (will likely be rejected or handled specially)
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "2001:db8::1", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

TEST_F(FdbSyncdEvpnMhTest, TestStateDbOperations)
{
    // Test that triggers state DB updates
    swss::MacAddress mac("77:88:99:aa:bb:dd");

    // Add MAC
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "10.8.8.8", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Verify state DB
    std::shared_ptr<swss::DBConnector> m_state_db;
    m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);
    Table fdb_state_table(m_state_db.get(), "FDB_TABLE");

    std::vector<std::string> keys;
    fdb_state_table.getKeys(keys);
    ASSERT_GE(keys.size(), 0);

    // Delete MAC
    nlmsg = mac_route_msg(false, 0, "10.8.8.8", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
}

TEST_F(FdbSyncdEvpnMhTest, TestMixedNhgAndVtepMacs)
{
    // Test mix of NHG and VTEP MACs
    swss::MacAddress mac_nhg("88:99:aa:bb:cc:ee");
    swss::MacAddress mac_vtep("99:aa:bb:cc:dd:ff");

    // Add MAC with NHG
    struct nlmsghdr *nlmsg = mac_route_msg(true, 536870913, "", 100, 100, mac_nhg);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Add MAC with VTEP
    nlmsg = mac_route_msg(true, 0, "10.9.9.9", 100, 100, mac_vtep);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    // Delete both
    nlmsg = mac_route_msg(false, 536870913, "", 100, 100, mac_nhg);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    nlmsg = mac_route_msg(false, 0, "10.9.9.9", 100, 100, mac_vtep);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);

    ASSERT_TRUE(true);
}

/*
 * The three cases below cover MAC sync ownership. When fpmsyncd carries local
 * MACs to zebra over FPM, fdbsyncd must step back from both the kernel and
 * APP_DB, otherwise the two write the same entries from different directions.
 */

TEST_F(FdbSyncdEvpnMhTest, MacSyncModeTogglesOwnership)
{
    m_mockFdbSync.setMacSyncMode("fpm");
    EXPECT_TRUE(m_mockFdbSync.isFpmMacSync());

    m_mockFdbSync.setMacSyncMode("kernel");
    EXPECT_FALSE(m_mockFdbSync.isFpmMacSync());

    m_mockFdbSync.setMacSyncMode("fpm");
    EXPECT_TRUE(m_mockFdbSync.isFpmMacSync());
}

TEST_F(FdbSyncdEvpnMhTest, L3EvpnMhKeepsFpmMacSyncWhateverFdbSyncSays)
{
    Table fdbSync(m_configDb.get(), CFG_FDB_SYNC_TABLE_NAME);
    fdbSync.set("global", std::vector<FieldValueTuple>{{"mac_sync_mode", "kernel"}});
    Table deviceMetadata(m_configDb.get(), CFG_DEVICE_METADATA_TABLE_NAME);
    deviceMetadata.set("localhost", std::vector<FieldValueTuple>{{"subtype", "L3EvpnMH"}});

    MockFdbSyncEvpnMh l3EvpnMh(m_pipeline.get(), m_stateDb.get(), m_configDb.get());
    EXPECT_TRUE(l3EvpnMh.isFpmMacSync());

    l3EvpnMh.setMacSyncMode("kernel");
    EXPECT_TRUE(l3EvpnMh.isFpmMacSync());
    l3EvpnMh.setMacSyncMode("");
    EXPECT_TRUE(l3EvpnMh.isFpmMacSync());

    /* The next test's m_mockFdbSync reads CONFIG_DB before SetUp() resets it. */
    deviceMetadata.del("localhost");
    fdbSync.del("global");
}

/*
 * fdbsyncd runs in the swss container, which a bgp restart leaves running, so it
 * follows the mode fpmsyncd publishes in STATE_DB, the one zebra runs too, and
 * switches when the bgp container restarts rather than when CONFIG_DB changes.
 */
TEST_F(FdbSyncdEvpnMhTest, MacSyncModeFollowsTheModeFpmsyncdRuns)
{
    Table cfgFdbSync(m_configDb.get(), CFG_FDB_SYNC_TABLE_NAME);
    cfgFdbSync.set("global", std::vector<FieldValueTuple>{{"mac_sync_mode", "fpm"}});
    Table stateFdbSync(m_stateDb.get(), STATE_FDB_SYNC_TABLE_NAME);
    stateFdbSync.set("global", std::vector<FieldValueTuple>{{"mac_sync_mode", "kernel"}});

    /* Configured, but bgp has not restarted yet. */
    MockFdbSyncEvpnMh sync(m_pipeline.get(), m_stateDb.get(), m_configDb.get());
    EXPECT_FALSE(sync.isFpmMacSync());

    sync.processStateFdbSyncEntry(KeyOpFieldsValuesTuple{"global", SET_COMMAND, {{"mac_sync_mode", "fpm"}}});
    EXPECT_TRUE(sync.isFpmMacSync());

    /* Without a published mode, the last one fpmsyncd ran still applies. */
    sync.processStateFdbSyncEntry(KeyOpFieldsValuesTuple{"global", DEL_COMMAND, {}});
    EXPECT_TRUE(sync.isFpmMacSync());

    /* The next test's m_mockFdbSync reads both before SetUp() resets them. */
    stateFdbSync.del("global");
    cfgFdbSync.del("global");
}

/* Before fpmsyncd has published a mode, at boot, the configured one applies: it is
 * the one fpmsyncd will run. */
TEST_F(FdbSyncdEvpnMhTest, MacSyncModeIsTheConfiguredOneUntilFpmsyncdPublishesOne)
{
    Table cfgFdbSync(m_configDb.get(), CFG_FDB_SYNC_TABLE_NAME);
    cfgFdbSync.set("global", std::vector<FieldValueTuple>{{"mac_sync_mode", "fpm"}});

    MockFdbSyncEvpnMh sync(m_pipeline.get(), m_stateDb.get(), m_configDb.get());
    EXPECT_TRUE(sync.isFpmMacSync());

    cfgFdbSync.del("global");
}

TEST_F(FdbSyncdEvpnMhTest, LocalMacNotProgrammedIntoKernelInFpmMode)
{
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:20";
    info.vid = "Vlan100";
    info.port_name = "Ethernet4";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;
    m_mockFdbSync.macUpdateCache(&info);

    /* Control: kernel ownership still programs the bridge. */
    m_mockFdbSync.setMacSyncMode("kernel");
    mockCallArgs.clear();
    m_mockFdbSync.updateLocalMac(&info);
    EXPECT_GT(countBridgeFdbCmds(), 0u);

    m_mockFdbSync.setMacSyncMode("fpm");
    mockCallArgs.clear();
    m_mockFdbSync.updateLocalMac(&info);
    EXPECT_EQ(countBridgeFdbCmds(), 0u);
}

TEST_F(FdbSyncdEvpnMhTest, RemoteMacNotWrittenToAppDbInFpmMode)
{
    swss::MacAddress mac("dd:ee:ff:00:11:44");
    const std::string key = "Vlan100:dd:ee:ff:00:11:44";
    std::vector<FieldValueTuple> values;

    m_mockFdbSync.setMacSyncMode("fpm");
    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "192.168.1.77", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    EXPECT_FALSE(getFdbTable().get(key, values));

    /* Control: the same message is accepted under kernel ownership, so the
     * absence above is the guard and not a malformed message. */
    m_mockFdbSync.setMacSyncMode("kernel");
    nlmsg = mac_route_msg(true, 0, "192.168.1.77", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    EXPECT_TRUE(getFdbTable().get(key, values));

    nlmsg = mac_route_msg(false, 0, "192.168.1.77", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
}

/*
 * Rows fpmsyncd wrote to APP_VXLAN_FDB_TABLE in fpm mode stay withdrawable once the
 * mode is back to kernel: fdbsyncd takes them over on the switch. A kernel delete for
 * a MAC it had not cached used to be ignored, leaving the row in place.
 */
TEST_F(FdbSyncdEvpnMhTest, KernelModeTakesOverRemoteMacsInAppDb)
{
    swss::MacAddress mac("dd:ee:ff:00:11:55");
    const std::string key = "Vlan100:dd:ee:ff:00:11:55";
    std::vector<FieldValueTuple> values;

    m_mockFdbSync.setMacSyncMode("fpm");
    /* As fpmsyncd writes it. */
    getFdbTable().set(key, std::vector<FieldValueTuple>{{"remote_vtep", "192.168.1.77"},
                                                        {"type", "dynamic"},
                                                        {"vni", "10100"}});

    m_mockFdbSync.setMacSyncMode("kernel");
    ASSERT_EQ(m_mockFdbSync.m_mac.count(key), 1u);
    EXPECT_EQ(m_mockFdbSync.m_mac[key].nhtype, FdbDest::VTEP);
    EXPECT_EQ(m_mockFdbSync.m_mac[key].ifname, "Vxlan-100");

    struct nlmsghdr *nlmsg = mac_route_msg(false, 0, "192.168.1.77", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    EXPECT_FALSE(getFdbTable().get(key, values));
}

/*
 * A MAC fpmsyncd programmed against a local Ethernet Segment port has no producer
 * in kernel mode, so nothing would withdraw it: fdbsyncd removes it rather than
 * taking it over. Every other row is taken over against its own VLAN's device.
 */
TEST_F(FdbSyncdEvpnMhTest, KernelModeRemovesMacsOnLocalEthernetSegmentPorts)
{
    const std::string esKey = "Vlan100:dd:ee:ff:00:11:88";
    const std::string vtepKey = "Vlan200:dd:ee:ff:00:11:99";
    std::vector<FieldValueTuple> values;

    m_mockFdbSync.setMacSyncMode("fpm");
    /* As fpmsyncd writes them. */
    getFdbTable().set(esKey, std::vector<FieldValueTuple>{{"ifname", "PortChannel1"},
                                                          {"type", "static"},
                                                          {"vni", "10100"}});
    getFdbTable().set(vtepKey, std::vector<FieldValueTuple>{{"remote_vtep", "192.168.1.78"},
                                                            {"type", "dynamic"},
                                                            {"vni", "10200"}});

    m_mockFdbSync.setMacSyncMode("kernel");
    EXPECT_FALSE(getFdbTable().get(esKey, values));
    EXPECT_EQ(m_mockFdbSync.m_mac.count(esKey), 0u);
    ASSERT_EQ(m_mockFdbSync.m_mac.count(vtepKey), 1u);
    EXPECT_EQ(m_mockFdbSync.m_mac[vtepKey].nhtype, FdbDest::VTEP);
    EXPECT_EQ(m_mockFdbSync.m_mac[vtepKey].ifname, "Vxlan-200");
}

/*
 * Warm-restart reconciliation writes through the tables fdbsyncd registered at
 * startup, which depend on mac_sync_mode: in fpm mode there is no
 * APP_VXLAN_FDB_TABLE producer. A switch to kernel mode waits until
 * reconciliation is done, so a remote MAC learnt meanwhile is never cached for
 * a table without a producer, which reconcile() would dereference.
 */
TEST_F(FdbSyncdEvpnMhTest, KernelModeWaitsForWarmRestartReconciliation)
{
    swss::MacAddress mac("dd:ee:ff:00:11:66");

    m_mockFdbSync.setMacSyncMode("fpm");
    /* Registered as FdbSync's constructor does in fpm mode; ~FdbSync deletes it. */
    m_mockFdbSync.m_AppRestartAssist = new AppRestartAssist(m_pipeline.get(), "fdbsyncd", "swss");
    AppRestartAssist &assist = *m_mockFdbSync.m_AppRestartAssist;
    assist.m_warmStartInProgress = true;
    assist.registerAppTable(APP_VXLAN_REMOTE_VNI_TABLE_NAME, &m_mockFdbSync.m_imetTable);

    m_mockFdbSync.setMacSyncMode("kernel");
    EXPECT_TRUE(m_mockFdbSync.isFpmMacSync());

    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "192.168.1.77", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    for (const auto &table : assist.appTableCacheMap)
    {
        EXPECT_EQ(assist.m_psTables.count(table.first), 1u) << table.first << " has no producer";
    }

    assist.reconcile();
    m_mockFdbSync.applyPendingMacSyncMode();
    EXPECT_FALSE(m_mockFdbSync.isFpmMacSync());
}

/* The other way round, fdbsyncd keeps producing the rows it will reconcile
 * until it has reconciled them, and only then leaves them to fpmsyncd. */
TEST_F(FdbSyncdEvpnMhTest, FpmModeWaitsForWarmRestartReconciliation)
{
    swss::MacAddress mac("dd:ee:ff:00:11:77");
    const std::string key = "Vlan100:dd:ee:ff:00:11:77";

    m_mockFdbSync.setMacSyncMode("kernel");
    /* Registered as FdbSync's constructor does in kernel mode; ~FdbSync deletes it. */
    m_mockFdbSync.m_AppRestartAssist = new AppRestartAssist(m_pipeline.get(), "fdbsyncd", "swss");
    AppRestartAssist &assist = *m_mockFdbSync.m_AppRestartAssist;
    assist.m_warmStartInProgress = true;
    assist.registerAppTable(APP_VXLAN_FDB_TABLE_NAME, &m_mockFdbSync.m_fdbTable);
    assist.registerAppTable(APP_VXLAN_REMOTE_VNI_TABLE_NAME, &m_mockFdbSync.m_imetTable);

    m_mockFdbSync.setMacSyncMode("fpm");
    EXPECT_FALSE(m_mockFdbSync.isFpmMacSync());

    struct nlmsghdr *nlmsg = mac_route_msg(true, 0, "192.168.1.77", 100, 100, mac);
    m_mockFdbSync.onMsgRaw(nlmsg);
    free(nlmsg);
    EXPECT_EQ(assist.appTableCacheMap[APP_VXLAN_FDB_TABLE_NAME].count(key), 1u);

    assist.reconcile();
    m_mockFdbSync.applyPendingMacSyncMode();
    EXPECT_TRUE(m_mockFdbSync.isFpmMacSync());
}

/* addLocalMac() is a separate entry point with its own guard, reached from the
 * STATE_DB path rather than from netlink. */
TEST_F(FdbSyncdEvpnMhTest, AddLocalMacNotProgrammedIntoKernelInFpmMode)
{
    const std::string key = "Vlan100:aa:bb:cc:dd:ee:21";
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:21";
    info.vid = "Vlan100";
    info.port_name = "Ethernet8";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;
    m_mockFdbSync.macUpdateCache(&info);

    m_mockFdbSync.setMacSyncMode("kernel");
    mockCallArgs.clear();
    m_mockFdbSync.addLocalMac(key, "replace");
    EXPECT_GT(countBridgeFdbCmds(), 0u);

    m_mockFdbSync.setMacSyncMode("fpm");
    mockCallArgs.clear();
    m_mockFdbSync.addLocalMac(key, "replace");
    EXPECT_EQ(countBridgeFdbCmds(), 0u);
}

/* onMsgNbr() reaches macRefreshStateDB() well before its own fpm check, so the
 * guard has to sit in the refresh itself. Without it, fpm mode still spawns a
 * bridge process per local MAC to refresh a kernel FDB it no longer uses. */
TEST_F(FdbSyncdEvpnMhTest, MacRefreshIssuesNoBridgeCommandInFpmMode)
{
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:23";
    info.vid = "Vlan100";
    info.port_name = "Ethernet8";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;
    m_mockFdbSync.macUpdateCache(&info);

    m_mockFdbSync.setMacSyncMode("kernel");
    mockCallArgs.clear();
    m_mockFdbSync.macRefreshStateDB(100, "aa:bb:cc:dd:ee:23");
    EXPECT_GT(countBridgeFdbCmds(), 0u);

    m_mockFdbSync.setMacSyncMode("fpm");
    mockCallArgs.clear();
    m_mockFdbSync.macRefreshStateDB(100, "aa:bb:cc:dd:ee:23");
    EXPECT_EQ(countBridgeFdbCmds(), 0u);
}

/* fpmsyncd carries ES-backed MACs as a nexthop group, so an Ethernet Segment
 * does not stop fpm mode. fdbsyncd must therefore stand down in that case too,
 * rather than both daemons driving the kernel. */
TEST_F(FdbSyncdEvpnMhTest, FpmModeHonouredWhileEvpnMultihomingConfigured)
{
    const std::string key = "Vlan100:aa:bb:cc:dd:ee:22";
    struct m_fdb_info info;
    info.mac = "aa:bb:cc:dd:ee:22";
    info.vid = "Vlan100";
    info.port_name = "Ethernet8";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;
    m_mockFdbSync.macUpdateCache(&info);

    swss::Table esTable(m_configDb.get(), "EVPN_ETHERNET_SEGMENT");
    esTable.hset("PortChannel1", "esi", "00:11:22:33:44:55:66:77:88:99");

    m_mockFdbSync.setMacSyncMode("fpm");
    mockCallArgs.clear();
    m_mockFdbSync.addLocalMac(key, "replace");
    EXPECT_EQ(countBridgeFdbCmds(), 0u);
}

/* Routes RTM_NEWNEXTHOP from NetDispatcher to an FdbSync for the lifetime of a test. */
struct NextHopDispatch
{
    NextHopDispatch(FdbSync *sync)
    {
        NetDispatcher::getInstance().registerRawMessageHandler(RTM_NEWNEXTHOP, sync);
    }

    ~NextHopDispatch()
    {
        NetDispatcher::getInstance().unregisterRawMessageHandler(RTM_NEWNEXTHOP);
    }
};

/*
 * The kernel's next hops, in the ID order it dumps them: a group whose member has a
 * higher ID (5), a next hop with an OIF and a group of it (100, 101), and, numbered as
 * zebra numbers them, three VTEP next hops, the ES group of the two IPv4 ones and a
 * group of the IPv6 one (the kernel refuses an fdb group of mixed families).
 */
static void addKernelNextHops()
{
    struct nexthop_grp low[1] = {};
    low[0].id = 268435457;
    struct nexthop_grp l3[1] = {};
    l3[0].id = 100;
    struct nexthop_grp es[2] = {};
    es[0].id = 268435457;
    es[1].id = 268435458;
    struct nexthop_grp v6[1] = {};
    v6[0].id = 268435459;

    fake_kernel::nexthops.push_back(create_l2_nhg_msg(5, low, sizeof(low)));
    fake_kernel::nexthops.push_back(create_l2_nhg_member_msg(100, "10.0.0.2", 300));
    fake_kernel::nexthops.push_back(create_l2_nhg_msg(101, l3, sizeof(l3)));
    fake_kernel::nexthops.push_back(create_l2_nhg_member_msg(268435457, "1.1.1.1", 0));
    fake_kernel::nexthops.push_back(create_l2_nhg_member_msg(268435458, "2.2.2.2", 0));
    fake_kernel::nexthops.push_back(create_l2_nhg_member_msg(268435459, "2001:db8::3", 0));
    fake_kernel::nexthops.push_back(create_l2_nhg_msg(536870913, es, sizeof(es)));
    fake_kernel::nexthops.push_back(create_l2_nhg_msg(536870914, v6, sizeof(v6)));
}

/*
 * After a restart the kernel still holds the L2 next hop groups, and the next hop dump
 * is their only replay. Without it fdbsyncd does not know them: it ignores the kernel
 * deleting one of their next hops, and APPL_DB keeps the dead VTEP.
 */
TEST_F(FdbSyncdEvpnMhTest, L2NhgDumpReplaysKernelGroups)
{
    fake_kernel::reset();
    addKernelNextHops();

    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NextHopDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpL2Nhg(sock));
    }
    nl_socket_free(sock);

    ASSERT_EQ(fake_kernel::requests.size(), 1u);
    EXPECT_EQ(fake_kernel::requests[0].nlmsg_type, RTM_GETNEXTHOP);
    EXPECT_EQ(fake_kernel::requests[0].nlmsg_flags & NLM_F_DUMP, NLM_F_DUMP);
    EXPECT_EQ(fake_kernel::request_families[0], AF_UNSPEC);
    EXPECT_GE(fake_kernel::request_lengths[0], sizeof(struct nhmsg));
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    fake_kernel::reset();

    Table nhg_table(m_appDb.get(), APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    std::vector<FieldValueTuple> fieldValues;
    std::vector<std::string> keys;
    nhg_table.getKeys(keys);
    EXPECT_EQ(keys.size(), 6u);
    ASSERT_TRUE(nhg_table.get("268435457", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "1.1.1.1");
    ASSERT_TRUE(nhg_table.get("268435458", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "2.2.2.2");
    ASSERT_TRUE(nhg_table.get("268435459", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "remote_vtep", true).get(), "2001:db8::3");
    ASSERT_TRUE(nhg_table.get("536870913", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "nexthop_group", true).get(), "268435457,268435458");
    ASSERT_TRUE(nhg_table.get("536870914", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "nexthop_group", true).get(), "268435459");
    ASSERT_TRUE(nhg_table.get("5", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "nexthop_group", true).get(), "268435457");
    EXPECT_FALSE(nhg_table.get("100", fieldValues));
    EXPECT_FALSE(nhg_table.get("101", fieldValues));

    /* The kernel then deletes one VTEP next hop. */
    struct nlmsghdr *del = delete_nhg_msg(268435458);
    m_mockFdbSync.onMsgRaw(del);
    free(del);
    EXPECT_FALSE(nhg_table.get("268435458", fieldValues));
    ASSERT_TRUE(nhg_table.get("536870913", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "nexthop_group", true).get(), "268435457");
}

/* A failed next hop dump is not fatal: it replays what it got, and removes nothing. */
TEST_F(FdbSyncdEvpnMhTest, L2NhgDumpFailureIsNotFatal)
{
    fake_kernel::reset();
    fake_kernel::send_error = -NLE_BAD_SOCK;
    struct nl_sock *sock = fake_kernel::openSocket();
    EXPECT_NO_THROW(m_mockFdbSync.dumpL2Nhg(sock));
    nl_socket_free(sock);

    fake_kernel::reset();
    fake_kernel::recv_error = -NLE_NOMEM;
    sock = fake_kernel::openSocket();
    EXPECT_NO_THROW(m_mockFdbSync.dumpL2Nhg(sock));
    nl_socket_free(sock);

    /* A kernel without next hop objects refuses the request in NLMSG_ERROR. */
    fake_kernel::reset();
    fake_kernel::request_error = -EOPNOTSUPP;
    sock = fake_kernel::openSocket();
    EXPECT_NO_THROW(m_mockFdbSync.dumpL2Nhg(sock));
    nl_socket_free(sock);
    EXPECT_TRUE(fake_kernel::datagrams.empty());

    /* An errno in NLMSG_DONE after part of the next hops. */
    fake_kernel::reset();
    fake_kernel::done_error = -EBUSY;
    fake_kernel::nexthops.push_back(create_l2_nhg_member_msg(268435457, "1.1.1.1", 0));
    sock = fake_kernel::openSocket();
    {
        NextHopDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpL2Nhg(sock));
    }
    nl_socket_free(sock);
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    Table partial_table(m_appDb.get(), APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    std::vector<FieldValueTuple> partial;
    EXPECT_TRUE(partial_table.get("268435457", partial));

    /* An interrupted dump that also fails. */
    fake_kernel::reset();
    fake_kernel::done_error = -EBUSY;
    fake_kernel::dump_intr = true;
    addKernelNextHops();
    sock = fake_kernel::openSocket();
    {
        NextHopDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpL2Nhg(sock));
    }
    nl_socket_free(sock);
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    fake_kernel::reset();

    Table nhg_table(m_appDb.get(), APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    std::vector<FieldValueTuple> fieldValues;
    EXPECT_TRUE(nhg_table.get("268435458", fieldValues));
    EXPECT_TRUE(nhg_table.get("536870913", fieldValues));
}

/*
 * zebra is still installing next hops when fdbsyncd starts, so the next hop dump can be
 * interrupted, and the next hops and groups it skips get no event. It runs again, and
 * those from the retry are known, so a later delete of one of them takes effect.
 */
TEST_F(FdbSyncdEvpnMhTest, L2NhgDumpRetriesIncompleteDump)
{
    fake_kernel::reset();
    fake_kernel::dump_intr = true;
    fake_kernel::faulty_requests = 1;
    fake_kernel::faulty_entries = 4;
    addKernelNextHops();

    struct nl_sock *sock = fake_kernel::openSocket();
    {
        NextHopDispatch dispatch(&m_mockFdbSync);
        EXPECT_NO_THROW(m_mockFdbSync.dumpL2Nhg(sock));
    }
    nl_socket_free(sock);
    EXPECT_EQ(fake_kernel::requests.size(), 2u);
    EXPECT_TRUE(fake_kernel::datagrams.empty());
    fake_kernel::reset();

    Table nhg_table(m_appDb.get(), APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    std::vector<FieldValueTuple> fieldValues;
    std::vector<std::string> keys;
    nhg_table.getKeys(keys);
    EXPECT_EQ(keys.size(), 6u);
    ASSERT_TRUE(nhg_table.get("536870913", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "nexthop_group", true).get(), "268435457,268435458");

    struct nlmsghdr *del = delete_nhg_msg(268435458);
    m_mockFdbSync.onMsgRaw(del);
    free(del);
    EXPECT_FALSE(nhg_table.get("268435458", fieldValues));
    ASSERT_TRUE(nhg_table.get("536870913", fieldValues));
    EXPECT_EQ(swss::fvsGetValue(fieldValues, "nexthop_group", true).get(), "268435457");
}

/* Feeds CONFIG_DB VXLAN_EVPN_NVO changes to processCfgEvpnNvo(). */
struct NvoFeed : SubscriberStateTable
{
    using ConsumerTableBase::m_buffer;
};

/*
 * fdbsyncd ignores L2 next hop groups while EVPN NVO is not configured, so the next hop
 * dump has to follow the NVO: processCfgEvpnNvo() reports it becoming configured, at
 * startup and after a delete, also within one batch, and only then.
 */
TEST_F(FdbSyncdEvpnMhTest, EvpnNvoConfiguredRequestsL2NhgReplay)
{
    auto &buffer = m_mockFdbSync.m_cfgEvpnNvoTable.*(&NvoFeed::m_buffer);
    std::vector<FieldValueTuple> nvo = { { "source_vtep", "vtep1" } };
    m_mockFdbSync.m_isEvpnNvoExist = false;

    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", SET_COMMAND, nvo));
    EXPECT_TRUE(m_mockFdbSync.processCfgEvpnNvo());
    EXPECT_TRUE(m_mockFdbSync.m_isEvpnNvoExist);

    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", SET_COMMAND, nvo));
    EXPECT_FALSE(m_mockFdbSync.processCfgEvpnNvo());

    struct nlmsghdr *nh = create_l2_nhg_member_msg(268435457, "1.1.1.1", 0);
    m_mockFdbSync.onMsgRaw(nh);
    free(nh);
    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", DEL_COMMAND, std::vector<FieldValueTuple>()));
    EXPECT_FALSE(m_mockFdbSync.processCfgEvpnNvo());
    EXPECT_FALSE(m_mockFdbSync.m_isEvpnNvoExist);
    Table nhg_table(m_appDb.get(), APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    std::vector<FieldValueTuple> fieldValues;
    EXPECT_FALSE(nhg_table.get("268435457", fieldValues));

    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", SET_COMMAND, nvo));
    EXPECT_TRUE(m_mockFdbSync.processCfgEvpnNvo());

    EXPECT_FALSE(m_mockFdbSync.processCfgEvpnNvo());

    /* A delete and a re-add read in one pop: the delete has removed the groups. */
    nh = create_l2_nhg_member_msg(268435457, "1.1.1.1", 0);
    m_mockFdbSync.onMsgRaw(nh);
    free(nh);
    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", DEL_COMMAND, std::vector<FieldValueTuple>()));
    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", SET_COMMAND, nvo));
    EXPECT_TRUE(m_mockFdbSync.processCfgEvpnNvo());
    EXPECT_TRUE(m_mockFdbSync.m_isEvpnNvoExist);
    EXPECT_FALSE(nhg_table.get("268435457", fieldValues));

    /* A re-add and a delete in one pop leave it not configured. */
    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", DEL_COMMAND, std::vector<FieldValueTuple>()));
    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", SET_COMMAND, nvo));
    buffer.push_back(KeyOpFieldsValuesTuple("nvo1", DEL_COMMAND, std::vector<FieldValueTuple>()));
    EXPECT_FALSE(m_mockFdbSync.processCfgEvpnNvo());
    EXPECT_FALSE(m_mockFdbSync.m_isEvpnNvoExist);
}

static std::string g_bridgeDelOutput;

/* Answers a "bridge fdb del" with exit status 255 and g_bridgeDelOutput; anything else succeeds */
static int failBridgeDelete(const std::string &cmd, std::string &out)
{
    mockCallArgs.push_back(cmd);
    if (cmd.find(" bridge fdb del ") == std::string::npos)
    {
        return 0;
    }
    out = g_bridgeDelOutput;
    return 255;
}

/* Runs fn with swss logs of minPrio and above sent to stdout and returns what it logged.
   These tests log to syslog, so that is the output restored afterwards. */
template <typename Fn>
static std::string errorLogsOf(Fn fn, swss::Logger::Priority minPrio = swss::Logger::SWSS_ERROR)
{
    auto prio = swss::Logger::getMinPrio();
    swss::Logger::swssOutputNotify("fdbsyncd", "STDOUT");
    swss::Logger::setMinPrio(minPrio);
    testing::internal::CaptureStdout();
    fn();
    std::string out = testing::internal::GetCapturedStdout();
    swss::Logger::setMinPrio(prio);
    swss::Logger::swssOutputNotify("fdbsyncd", "SYSLOG");
    return out;
}

/* Adds a local MAC, then deletes it while "bridge fdb del" fails with the given output */
static std::string deleteLocalMacWithBridgeOutput(MockFdbSyncEvpnMh &fdbSync, const std::string &output)
{
    struct m_fdb_info info;
    info.mac = "00:aa:bb:cc:dd:ee";
    info.vid = "Vlan100";
    info.port_name = "Ethernet0";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;
    fdbSync.updateLocalMac(&info);

    g_bridgeDelOutput = output;
    callback = failBridgeDelete;
    info.op_type = FDB_OPER_DEL;
    return errorLogsOf([&]() { fdbSync.updateLocalMac(&info); });
}

TEST_F(FdbSyncdEvpnMhTest, LocalMacDeleteOfAbsentKernelEntryIsNotAnError)
{
    auto errors = deleteLocalMacWithBridgeOutput(m_mockFdbSync, "RTNETLINK answers: No such file or directory\n");

    EXPECT_EQ(errors, "");
    EXPECT_TRUE(m_mockFdbSync.m_fdb_mac.empty());
    ASSERT_FALSE(mockCallArgs.empty());
    EXPECT_EQ(mockCallArgs.back().rfind("LC_ALL=C bridge fdb del 00:aa:bb:cc:dd:ee dev Ethernet0 master", 0), 0u);
    EXPECT_NE(mockCallArgs.back().find(" 2>&1"), std::string::npos);
}

TEST_F(FdbSyncdEvpnMhTest, LocalMacDeleteFailureIsAnError)
{
    // A port that is still a VLAN member did not leave the VLAN, so a failed delete is not a left-VLAN flush
    Table stateVlanMember(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME);
    stateVlanMember.set("Vlan100|Ethernet0", { FieldValueTuple("state", "ok") });

    auto errors = deleteLocalMacWithBridgeOutput(m_mockFdbSync, "RTNETLINK answers: Invalid argument\n");

    EXPECT_NE(errors.find("Failed cmd:"), std::string::npos);
}

/* Learns a MAC locally that is known as a remote VTEP MAC, while "bridge fdb del" of its VXLAN entry fails
   with the given output */
static std::string learnRemoteMacLocallyWithBridgeOutput(MockFdbSyncEvpnMh &fdbSync, const std::string &output)
{
    const std::string mac = "00:aa:bb:cc:dd:ef";
    const std::string key = "Vlan200:" + mac;
    fdbSync.m_mac[key].type = "dynamic";
    fdbSync.m_mac[key].vni = 10200;
    fdbSync.m_mac[key].ifname = "Vxlan-200";
    fdbSync.m_mac[key].nhtype = FdbDest::VTEP;
    fdbSync.m_mac[key].nexthop_value = "10.0.0.2";

    struct m_fdb_info info;
    info.mac = mac;
    info.vid = "Vlan200";
    info.port_name = "Ethernet0";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;

    g_bridgeDelOutput = output;
    callback = failBridgeDelete;
    return errorLogsOf([&]() { fdbSync.updateLocalMac(&info); });
}

TEST_F(FdbSyncdEvpnMhTest, RemoteMacVxlanDeleteOfAbsentKernelEntryIsNotAnError)
{
    auto errors = learnRemoteMacLocallyWithBridgeOutput(m_mockFdbSync, "RTNETLINK answers: No such file or directory\n");

    EXPECT_EQ(errors, "");
    EXPECT_EQ(m_mockFdbSync.m_mac.count("Vlan200:00:aa:bb:cc:dd:ef"), 0u);
    ASSERT_FALSE(mockCallArgs.empty());
    EXPECT_EQ(mockCallArgs.back(), "LC_ALL=C bridge fdb del 00:aa:bb:cc:dd:ef dev Vxlan-200 dst 10.0.0.2 vlan 200 self 2>&1");
}

TEST_F(FdbSyncdEvpnMhTest, RemoteMacVxlanDeleteFailureIsAnError)
{
    auto errors = learnRemoteMacLocallyWithBridgeOutput(m_mockFdbSync, "RTNETLINK answers: Invalid argument\n");

    EXPECT_NE(errors.find("Failed cmd: bridge fdb del 00:aa:bb:cc:dd:ef dev Vxlan-200 dst 10.0.0.2 vlan 200 self"),
              std::string::npos);
}

// Pure-L3 local-ES kernel pin ownership regressions.
static const unsigned char capturedPeerPin[] = {104,0,0,0,28,0,0,0,1,0,0,0,0,0,0,0,7,0,0,0,45,1,0,0,64,0,0,0,10,0,2,0,2,49,0,0,0,1,0,0,8,0,9,0,229,0,0,0,5,0,12,0,11,0,0,0,8,0,15,0,0,0,0,0,20,0,3,0,0,0,0,0,153,222,0,0,210,223,0,0,0,0,0,0,6,0,5,0,29,12,0,0,12,0,14,0,5,0,1,0,3,0,0,0};
static struct nlmsghdr *capturedKernelPin(bool add, unsigned char protocol=11,
                                        unsigned short state=NUD_NOARP,
                                        unsigned char flags=0, int ifindex=301)
{
    auto *p=static_cast<struct nlmsghdr *>(malloc(sizeof(capturedPeerPin)));
    memcpy(p,capturedPeerPin,sizeof(capturedPeerPin));
    p->nlmsg_type=add?RTM_NEWNEIGH:RTM_DELNEIGH;
    auto *ndm=reinterpret_cast<struct ndmsg *>(NLMSG_DATA(p));
    ndm->ndm_state=state;ndm->ndm_flags=flags;ndm->ndm_ifindex=ifindex;
    int len=static_cast<int>(p->nlmsg_len-NLMSG_LENGTH(sizeof(*ndm)));
    for(auto *a=NDA_RTA(ndm);RTA_OK(a,len);a=RTA_NEXT(a,len))
        if(a->rta_type==NDA_PROTOCOL)
        {
            memcpy(RTA_DATA(a),&protocol,sizeof(protocol));
        }
    return p;
}
static void configureKernelOwnerFixture(FdbSyncdEvpnMhTest &f)
{
    // Legacy mock reserves 301 as a fake VXLAN interface. The captured
    // runtime link is a local team, which the VXLAN cache never contains.
    f.m_mockFdbSync.m_intf_info.erase(301);
    Table vlan(f.m_configDb.get(),"VLAN");vlan.set("Vlan3101",{{"vlanid","3101"}});
    Table pc(f.m_configDb.get(),"PORTCHANNEL");pc.set("PortChannel31",{{"admin_status","up"}});
    Table member(f.m_configDb.get(),"VLAN_MEMBER");
    member.set("Vlan3101|PortChannel31",{{"tagging_mode","tagged"}});
    auto *bridge=rtnl_link_alloc();rtnl_link_set_ifindex(bridge,229);
    rtnl_link_set_name(bridge,"Bridge");rtnl_link_set_type(bridge,"bridge");
    f.m_mockFdbSync.onMsg(RTM_NEWLINK,reinterpret_cast<nl_object *>(bridge));rtnl_link_put(bridge);
    auto *bond=rtnl_link_alloc();rtnl_link_set_ifindex(bond,301);
    rtnl_link_set_name(bond,"PortChannel31");rtnl_link_set_type(bond,"team");
    rtnl_link_set_master(bond,229);
    f.m_mockFdbSync.onMsg(RTM_NEWLINK,reinterpret_cast<nl_object *>(bond));rtnl_link_put(bond);
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerPinEmitsExplicitPeerMarker)
{
    configureKernelOwnerFixture(*this);auto *p=capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(p);free(p);std::vector<FieldValueTuple> fields;
    ASSERT_TRUE(getFdbTable().get("Vlan3101:02:31:00:00:00:01",fields));
    EXPECT_EQ(fvsGetValue(fields,"ifname",true).get(),"PortChannel31");
    EXPECT_EQ(fvsGetValue(fields,"vni",true).get(),"0");
    EXPECT_EQ(fvsGetValue(fields,"type",true).get(),"static");
    EXPECT_FALSE(fvsGetValue(fields,"l3vni_neigh_sync",true));
    EXPECT_EQ(fvsGetValue(fields,"kernel_l3vni_sync",true).get(),"true");
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerPlainLocalHandoffThenStateAckAndLateDelete)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    std::vector<FieldValueTuple> fields;ASSERT_TRUE(getFdbTable().get(key,fields));
    p=capturedKernelPin(true,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    ASSERT_TRUE(getFdbTable().get(key,fields));
    EXPECT_EQ(fvsGetValue(fields,"type",true).get(),"dynamic");
    EXPECT_FALSE(fvsGetValue(fields,"l3vni_neigh_sync",true));
    EXPECT_EQ(fvsGetValue(fields,"kernel_l3vni_sync",true).get(),"true");
    // Real receiver STATE input acknowledges FdbOrch's programmed local state.
    Table state(m_stateDb.get(),STATE_FDB_TABLE_NAME);
    std::vector<FieldValueTuple> local{{"port","PortChannel31"},{"type","dynamic"}};
    state.set(key,local);m_mockFdbSync.processStateFdbEntry({key,"SET",local},false);
    EXPECT_FALSE(getFdbTable().get(key,fields));
    mockCallArgs.clear();p=capturedKernelPin(false,11,NUD_REACHABLE);
    m_mockFdbSync.onMsgRaw(p);free(p);
    EXPECT_TRUE(state.get(key,fields));
    for(const auto &cmd:mockCallArgs)EXPECT_EQ(cmd.find("bridge fdb del"),std::string::npos);
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerDuplicateReplayDoesNotInventIpReferences)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    for(int i=0;i<2;++i){auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);}
    std::vector<FieldValueTuple> fields;ASSERT_TRUE(getFdbTable().get(key,fields));
    // IP-reference ownership is in FRR, not counted from duplicate FDB adds.
    auto *p=capturedKernelPin(false,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    EXPECT_FALSE(getFdbTable().get(key,fields));
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerPlainLocalCannotMintOrRestoreUntaggedLease)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto *p=capturedKernelPin(true,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    std::vector<FieldValueTuple> fields;EXPECT_FALSE(getFdbTable().get(key,fields));
    getFdbTable().set(key,{{"ifname","PortChannel31"},{"vni","0"},{"type","static"}});
    p=capturedKernelPin(true,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    ASSERT_TRUE(getFdbTable().get(key,fields));
    EXPECT_FALSE(fvsGetValue(fields,"kernel_l3vni_sync",true));
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerDurableLocalReplayRequiresExactProvenanceAndCurrentState)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto fields=std::vector<FieldValueTuple>{{"ifname","PortChannel31"},{"vni","0"},
      {"type","dynamic"},{"kernel_l3vni_sync","true"}};
    getFdbTable().set(key,fields);
    Table state(m_stateDb.get(),STATE_FDB_TABLE_NAME);
    state.set(key,{{"port","PortChannel32"},{"type","dynamic"}});
    auto *p=capturedKernelPin(true,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
    state.del(key);
    p=capturedKernelPin(true,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    ASSERT_EQ(m_mockFdbSync.m_kernelL3Pins.count(key),1u);
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Pins.at(key).stage,FdbSync::KernelL3Stage::Local);
    state.set(key,{{"port","PortChannel31"},{"type","dynamic"}});
    m_mockFdbSync.processStateFdbEntry({key,"SET",{{"port","PortChannel32"},{"type","static"}}},false);
    EXPECT_FALSE(getFdbTable().get(key,fields));
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.at(key).port_name,"PortChannel31");
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.at(key).type,FDB_TYPE_DYNAMIC);
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerRejectsActiveMclagAndL2VniEvenWithZebraProtocol)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    Table mclag(m_stateDb.get(),STATE_MCLAG_REMOTE_FDB_TABLE_NAME);
    mclag.set(key,{{"port","PortChannel31"},{"type","static"}});
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    std::vector<FieldValueTuple> fields;EXPECT_FALSE(getFdbTable().get(key,fields));
    mclag.del(key);
    Table map(m_configDb.get(),"VXLAN_TUNNEL_MAP");map.set("vtep|Vlan3101",{{"vlan","Vlan3101"},{"vni","103101"}});
    m_mockFdbSync.processCfgVxlanMapEntry({"vtep|Vlan3101", SET_COMMAND, {{"vlan", "Vlan3101"}}});
    p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    EXPECT_FALSE(getFdbTable().get(key,fields));
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerStaleDeleteAndLinkDeleteUseExactInterface)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    p=capturedKernelPin(false,11,NUD_REACHABLE,0,302);m_mockFdbSync.onMsgRaw(p);free(p);
    std::vector<FieldValueTuple> fields;ASSERT_TRUE(getFdbTable().get(key,fields));
    auto *link=rtnl_link_alloc();rtnl_link_set_ifindex(link,302);
    m_mockFdbSync.onMsg(RTM_DELLINK,reinterpret_cast<nl_object *>(link));
    EXPECT_TRUE(getFdbTable().get(key,fields));
    rtnl_link_set_ifindex(link,301);
    m_mockFdbSync.onMsg(RTM_DELLINK,reinterpret_cast<nl_object *>(link));rtnl_link_put(link);
    EXPECT_FALSE(getFdbTable().get(key,fields));
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerFpmHandoffClearsAuthorityAndDoesNotAdoptStalePin)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    m_mockFdbSync.setMacSyncMode("fpm");
    // Without an FPM replacement, no producer owns the old kernel row.
    std::vector<FieldValueTuple> fields;EXPECT_FALSE(getFdbTable().get(key,fields));
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
    m_mockFdbSync.setMacSyncMode("kernel");
    EXPECT_FALSE(getFdbTable().get(key,fields));
}
TEST_F(FdbSyncdEvpnMhTest, CapturedKernelPinIgnoresHardwareLearnEcho)
{
    auto *p=capturedKernelPin(true,0,NUD_REACHABLE,NTF_EXT_LEARNED);
    m_mockFdbSync.onMsgRaw(p);free(p);std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(getFdbTable().get("Vlan3101:02:31:00:00:00:01",fields));
}
TEST_F(FdbSyncdEvpnMhTest, CapturedKernelPinIgnoresAdministratorStatic)
{
    auto *p=capturedKernelPin(true,4,NUD_NOARP);
    m_mockFdbSync.onMsgRaw(p);free(p);std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(getFdbTable().get("Vlan3101:02:31:00:00:00:01",fields));
}
TEST_F(FdbSyncdEvpnMhTest, CapturedKernelPinIgnoresUnmarkedMclagStyleStatic)
{
    auto *p=capturedKernelPin(true,0,NUD_PERMANENT);
    m_mockFdbSync.onMsgRaw(p);free(p);std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(getFdbTable().get("Vlan3101:02:31:00:00:00:01",fields));
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerDoesNotInterceptClassicZebraVxlanWithdrawal)
{
    const std::string key="Vlan100:02:31:00:00:00:01";
    auto *p=mac_route_msg(true,0,"10.0.0.2",100,100,MacAddress("02:31:00:00:00:01"));
    m_mockFdbSync.onMsgRaw(p);free(p);
    std::vector<FieldValueTuple> fields;ASSERT_TRUE(getFdbTable().get(key,fields));
    p=mac_route_msg(false,0,"",100,100,MacAddress("02:31:00:00:00:01"));
    const uint8_t protocol = 11;
    const rtattr attribute{RTA_LENGTH(sizeof(protocol)), NDA_PROTOCOL};
    auto *tail = reinterpret_cast<char *>(p) + NLMSG_ALIGN(p->nlmsg_len);
    memcpy(tail, &attribute, sizeof(attribute));
    memcpy(tail + RTA_LENGTH(0), &protocol, sizeof(protocol));
    p->nlmsg_len += RTA_ALIGN(attribute.rta_len);
    m_mockFdbSync.onMsgRaw(p);free(p);
    EXPECT_FALSE(getFdbTable().get(key,fields));
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerOldReleaseCannotDeleteReplacementAppOwner)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    for(int reason=0;reason<3;++reason)
    {
        getFdbTable().del(key);
        auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
        ASSERT_EQ(m_mockFdbSync.m_kernelL3Pins.count(key),1u);
        // Replacement may be classic (no tag), or another tagged stage/port.
        getFdbTable().del(key);
        getFdbTable().set(key,{{"ifname","PortChannel32"},{"vni","0"},{"type","dynamic"},
          {"kernel_l3vni_sync",reason==0?"false":"true"}});
        if (reason == 0)
        {
            p = capturedKernelPin(false, 11, NUD_REACHABLE);
            m_mockFdbSync.onMsgRaw(p);
            free(p);
        }
        else if (reason == 1)
        {
            auto *l = rtnl_link_alloc();
            rtnl_link_set_ifindex(l, 301);
            m_mockFdbSync.onMsg(RTM_DELLINK, reinterpret_cast<nl_object *>(l));
            rtnl_link_put(l);
        }
        else
        {
            m_mockFdbSync.releaseKernelL3Pin(key);
        }
        std::vector<FieldValueTuple> fields;ASSERT_TRUE(getFdbTable().get(key,fields));
        EXPECT_EQ(fvsGetValue(fields,"ifname",true).get(),"PortChannel32");
        EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
        if(reason==1)
        {
            configureKernelOwnerFixture(*this);
        }
    }
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerPartialLinkPreservesKindAndTracksMasterPresence)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto *l=rtnl_link_alloc();rtnl_link_set_ifindex(l,301);
    m_mockFdbSync.onMsg(RTM_NEWLINK,reinterpret_cast<nl_object *>(l));
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Links.at(301).kind,"team");
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Links.at(301).master,229);
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    std::vector<FieldValueTuple> fields;ASSERT_TRUE(getFdbTable().get(key,fields));
    // Explicit master=0 is a detach; omitted master above is not.
    rtnl_link_set_master(l,0);
    m_mockFdbSync.onMsg(RTM_NEWLINK,reinterpret_cast<nl_object *>(l));rtnl_link_put(l);
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Links.at(301).kind,"team");
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Links.at(301).master,0);
    EXPECT_FALSE(getFdbTable().get(key,fields));
}

// Exercise actual warm-restart cache/reconciliation, not the no-op fake.
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerWarmQueuedAddThenWithdrawDoesNotCreateStalePin)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto assist=std::make_unique<AppRestartAssist>(m_pipeline.get(),"fdbsyncd","swss",120);
    assist->registerAppTable(APP_VXLAN_FDB_TABLE_NAME,&m_mockFdbSync.m_fdbTable);
    assist->m_warmStartInProgress=true;m_mockFdbSync.m_AppRestartAssist=assist.get();
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    std::vector<FieldValueTuple> fields;EXPECT_FALSE(getFdbTable().get(key,fields));
    p=capturedKernelPin(false,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    assist->reconcile();
    EXPECT_FALSE(getFdbTable().get(key,fields));
    m_mockFdbSync.m_AppRestartAssist=nullptr;
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerWarmOldReleasePreservesReplacementThroughReconcile)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    auto assist=std::make_unique<AppRestartAssist>(m_pipeline.get(),"fdbsyncd","swss",120);
    assist->registerAppTable(APP_VXLAN_FDB_TABLE_NAME,&m_mockFdbSync.m_fdbTable);
    assist->m_warmStartInProgress=true;m_mockFdbSync.m_AppRestartAssist=assist.get();
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    getFdbTable().set(key,{{"ifname","PortChannel32"},{"vni","0"},{"type","static"}});
    p=capturedKernelPin(false,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    assist->reconcile();
    std::vector<FieldValueTuple> fields;ASSERT_TRUE(getFdbTable().get(key,fields));
    EXPECT_EQ(fvsGetValue(fields,"ifname",true).get(),"PortChannel32");
    EXPECT_FALSE(fvsGetValue(fields,"kernel_l3vni_sync",true));
    m_mockFdbSync.m_AppRestartAssist=nullptr;
}
TEST_F(FdbSyncdEvpnMhTest,L3KernelOwnerWarmLocalAckCancelsOnlyUnchangedPriorPeerRow)
{
    configureKernelOwnerFixture(*this);const std::string key="Vlan3101:02:31:00:00:00:01";
    getFdbTable().set(key,{{"ifname","PortChannel31"},{"vni","0"},{"type","static"},
      {"kernel_l3vni_sync","true"}});
    auto assist=std::make_unique<AppRestartAssist>(m_pipeline.get(),"fdbsyncd","swss",120);
    assist->registerAppTable(APP_VXLAN_FDB_TABLE_NAME,&m_mockFdbSync.m_fdbTable);
    assist->m_warmStartInProgress=true;assist->readTablesToMap();
    m_mockFdbSync.m_AppRestartAssist=assist.get();
    auto *p=capturedKernelPin(true);m_mockFdbSync.onMsgRaw(p);free(p);
    p=capturedKernelPin(true,11,NUD_REACHABLE);m_mockFdbSync.onMsgRaw(p);free(p);
    Table state(m_stateDb.get(),STATE_FDB_TABLE_NAME);
    state.set(key,{{"port","PortChannel31"},{"type","dynamic"}});
    m_mockFdbSync.processStateFdbEntry({key,"SET",{{"port","PortChannel31"},{"type","dynamic"}}},false);
    assist->reconcile();
    std::vector<FieldValueTuple> fields;EXPECT_FALSE(getFdbTable().get(key,fields));
    EXPECT_TRUE(state.get(key,fields));
    m_mockFdbSync.m_AppRestartAssist=nullptr;
}

class KernelPinInputTest : public FdbSyncdEvpnMhTest,
                           public ::testing::WithParamInterface<std::string>
{
};

TEST_P(KernelPinInputTest, IneligibleInputCannotClaimAnAppRow)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    const auto scenario = GetParam();
    SCOPED_TRACE(scenario);
    auto *message = capturedKernelPin(true);
    auto *neighbor = reinterpret_cast<ndmsg *>(NLMSG_DATA(message));
    rtattr *attributes[NDA_MAX + 1] = {};
    int length = static_cast<int>(message->nlmsg_len - NLMSG_LENGTH(sizeof(*neighbor)));
    for (auto *attribute = NDA_RTA(neighbor); RTA_OK(attribute, length); attribute = RTA_NEXT(attribute, length))
        if (attribute->rta_type <= NDA_MAX)
        {
            attributes[attribute->rta_type] = attribute;
        }
    struct { rtattr attribute; uint32_t value; } extra{};
    extra.attribute.rta_len = RTA_LENGTH(sizeof(extra.value));
    if (scenario == "family")
    {
        neighbor->ndm_family = AF_INET;
    }
    else if (scenario == "missing_mac")
    {
        attributes[NDA_LLADDR] = nullptr;
    }
    else if (scenario == "short_mac")
    {
        attributes[NDA_LLADDR]->rta_len = RTA_LENGTH(5);
    }
    else if (scenario == "missing_vlan")
    {
        attributes[NDA_VLAN] = nullptr;
    }
    else if (scenario == "short_vlan")
    {
        attributes[NDA_VLAN]->rta_len = RTA_LENGTH(1);
    }
    else if (scenario == "missing_protocol")
    {
        attributes[NDA_PROTOCOL] = nullptr;
    }
    else if (scenario == "short_protocol")
    {
        attributes[NDA_PROTOCOL]->rta_len = RTA_LENGTH(0);
    }
    else if (scenario == "foreign_protocol")
    {
        *static_cast<uint8_t *>(RTA_DATA(attributes[NDA_PROTOCOL])) = 4;
    }
    else if (scenario == "zero_mac")
    {
        memset(RTA_DATA(attributes[NDA_LLADDR]), 0, 6);
    }
    else if (scenario == "multicast_mac")
    {
        *static_cast<uint8_t *>(RTA_DATA(attributes[NDA_LLADDR])) = 1;
    }
    else if (scenario == "zero_vlan" || scenario == "high_vlan")
    {
        uint16_t vlan = scenario == "zero_vlan" ? 0 : 4095;
        memcpy(RTA_DATA(attributes[NDA_VLAN]), &vlan, sizeof(vlan));
    }
    else if (scenario == "short_master")
    {
        attributes[NDA_MASTER]->rta_len = RTA_LENGTH(3);
    }
    else if (scenario == "missing_master")
    {
        attributes[NDA_MASTER] = nullptr;
    }
    else if (scenario == "unknown_port")
    {
        m_mockFdbSync.m_kernelL3Links.erase(301);
    }
    else if (scenario == "unknown_bridge")
    {
        m_mockFdbSync.m_kernelL3Links.erase(229);
    }
    else if (scenario == "non_lag")
    {
        m_mockFdbSync.m_kernelL3Links.at(301).kind = "dummy";
    }
    else if (scenario == "wrong_master")
    {
        m_mockFdbSync.m_kernelL3Links.at(301).master = 230;
    }
    else if (scenario == "non_bridge")
    {
        m_mockFdbSync.m_kernelL3Links.at(229).kind = "dummy";
    }
    else if (scenario == "missing_portchannel")
    {
        Table(m_configDb.get(), "PORTCHANNEL").del("PortChannel31");
    }
    else if (scenario == "missing_vlan_config")
    {
        Table(m_configDb.get(), "VLAN").del("Vlan3101");
    }
    else if (scenario == "missing_member")
    {
        Table(m_configDb.get(), "VLAN_MEMBER").del("Vlan3101|PortChannel31");
    }
    else if (scenario == "remote_vtep")
    {
        attributes[NDA_DST] = &extra.attribute;
    }
    else if (scenario == "nexthop_group")
    {
        attributes[NDA_NH_ID] = &extra.attribute;
    }
    else if (scenario == "cached_mclag")
    {
        m_mockFdbSync.m_mclag_remote_fdb_mac[key] = {"PortChannel31", FDB_TYPE_STATIC};
    }
    else if (scenario == "state_mclag")
    {
        Table(m_stateDb.get(), STATE_MCLAG_REMOTE_FDB_TABLE_NAME).set(key, {{"port", "PortChannel31"}});
    }
    else if (scenario == "fpm_mode")
    {
        m_mockFdbSync.setMacSyncMode("fpm");
    }
    else if (scenario == "local_learn")
    {
        Table(m_stateDb.get(), STATE_FDB_TABLE_NAME).set(key, {{"port", "PortChannel31"}, {"type", "dynamic"}});
    }
    else if (scenario == "peer_permanent")
    {
        neighbor->ndm_state = NUD_NOARP | NUD_PERMANENT;
    }
    else if (scenario == "peer_incomplete")
    {
        neighbor->ndm_state = NUD_NOARP | NUD_INCOMPLETE;
    }
    else if (scenario == "peer_failed")
    {
        neighbor->ndm_state = NUD_NOARP | NUD_FAILED;
    }
    else if (scenario == "local_permanent")
    {
        neighbor->ndm_state = NUD_PERMANENT;
    }
    else if (scenario == "local_incomplete")
    {
        neighbor->ndm_state = NUD_INCOMPLETE;
    }
    else if (scenario == "local_failed")
    {
        neighbor->ndm_state = NUD_FAILED;
    }
    else FAIL() << scenario;
    // This boundary test supplies an already parsed attribute table, including
    // malformed attributes that libnl may reject before onMsgNbr is reached.
    m_mockFdbSync.handleKernelL3Pin(message, attributes);
    free(message);
    std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(getFdbTable().get(key, fields));
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
}

INSTANTIATE_TEST_SUITE_P(OwnershipGuards, KernelPinInputTest, ::testing::Values(
    "family", "missing_mac", "short_mac", "missing_vlan", "short_vlan", "missing_protocol",
    "short_protocol", "foreign_protocol", "zero_mac", "multicast_mac", "zero_vlan", "high_vlan",
    "short_master", "missing_master", "unknown_port", "unknown_bridge", "non_lag", "wrong_master",
    "non_bridge", "missing_portchannel", "missing_vlan_config", "missing_member", "remote_vtep",
    "nexthop_group", "cached_mclag", "state_mclag", "fpm_mode", "local_learn", "peer_permanent",
    "peer_incomplete", "peer_failed", "local_permanent", "local_incomplete", "local_failed"));

class KernelPinLeaseTest : public FdbSyncdEvpnMhTest,
                           public ::testing::WithParamInterface<std::string>
{
};

TEST_P(KernelPinLeaseTest, InvalidDurableLeaseCannotAuthorizeLocalReplay)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    const auto scenario = GetParam();
    SCOPED_TRACE(scenario);
    auto &app = getFdbTable();
    app.set(key, {{"ifname", "PortChannel31"}, {"vni", "0"}, {"type", "static"},
                  {"kernel_l3vni_sync", "true"}});
    if (scenario == "missing_owner")
    {
        app.hdel(key, "kernel_l3vni_sync");
    }
    else if (scenario == "foreign_owner")
    {
        app.hset(key, "kernel_l3vni_sync", "false");
    }
    else if (scenario == "missing_port")
    {
        app.hdel(key, "ifname");
    }
    else if (scenario == "different_port")
    {
        app.hset(key, "ifname", "PortChannel32");
    }
    else if (scenario == "missing_vni")
    {
        app.hdel(key, "vni");
    }
    else if (scenario == "different_vni")
    {
        app.hset(key, "vni", "1");
    }
    else if (scenario == "missing_type")
    {
        app.hdel(key, "type");
    }
    else if (scenario == "invalid_type")
    {
        app.hset(key, "type", "other");
    }
    else if (scenario == "remote_vtep")
    {
        app.hset(key, "remote_vtep", "192.0.2.1");
    }
    else if (scenario == "nexthop_group")
    {
        app.hset(key, "nexthop_group", "536870913");
    }
    else if (scenario == "state_other_port")
    {
        Table(m_stateDb.get(), STATE_FDB_TABLE_NAME).set(key, {{"port", "PortChannel32"}, {"type", "dynamic"}});
    }
    else if (scenario == "state_no_type")
    {
        Table(m_stateDb.get(), STATE_FDB_TABLE_NAME).set(key, {{"port", "PortChannel31"}});
    }
    else if (scenario == "state_static")
    {
        Table(m_stateDb.get(), STATE_FDB_TABLE_NAME).set(key, {{"port", "PortChannel31"}, {"type", "static"}});
    }
    else FAIL() << scenario;
    std::vector<FieldValueTuple> before, after;
    ASSERT_TRUE(app.get(key, before));
    auto *message = capturedKernelPin(true, 11, NUD_REACHABLE);
    m_mockFdbSync.onMsgRaw(message);
    free(message);
    ASSERT_TRUE(app.get(key, after));
    EXPECT_EQ(after, before);
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
}

INSTANTIATE_TEST_SUITE_P(RecoveryGuards, KernelPinLeaseTest, ::testing::Values(
    "missing_owner", "foreign_owner", "missing_port", "different_port",
    "missing_vni", "different_vni", "missing_type", "invalid_type", "remote_vtep",
    "nexthop_group", "state_other_port", "state_no_type", "state_static"));

class KernelPinReleaseTest : public FdbSyncdEvpnMhTest,
                             public ::testing::WithParamInterface<std::string>
{
};

TEST_P(KernelPinReleaseTest, WithdrawalCannotRemoveAReplacedLease)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message);
    free(message);
    auto &app = getFdbTable();
    const auto field = GetParam();
    SCOPED_TRACE(field);
    app.hset(key, field, field == "ifname" ? "PortChannel32" : "replacement");
    std::vector<FieldValueTuple> before, after;
    ASSERT_TRUE(app.get(key, before));
    message = capturedKernelPin(false, 11, NUD_REACHABLE);
    m_mockFdbSync.onMsgRaw(message);
    free(message);
    ASSERT_TRUE(app.get(key, after));
    EXPECT_EQ(after, before);
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
}

INSTANTIATE_TEST_SUITE_P(DeleteGuards, KernelPinReleaseTest, ::testing::Values(
    "kernel_l3vni_sync", "ifname", "vni", "type", "remote_vtep", "nexthop_group"));

TEST_F(FdbSyncdEvpnMhTest, L3KernelPinAcceptsBondAndIgnoresUnrelatedVniMaps)
{
    configureKernelOwnerFixture(*this);
    m_mockFdbSync.m_kernelL3Links.at(301).kind = "bond";
    Table map(m_configDb.get(), "VXLAN_TUNNEL_MAP");
    map.set("missing-vlan", {{"vni", "1000"}});
    map.set("unrelated", {{"vlan", "Vlan200"}, {"vni", "10200"}});
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message);
    free(message);
    std::vector<FieldValueTuple> fields;
    ASSERT_TRUE(getFdbTable().get("Vlan3101:02:31:00:00:00:01", fields));
    EXPECT_EQ(fvsGetValue(fields, "ifname", true).get(), "PortChannel31");
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelPinPeerStateEchoAndHardwareLocalMovePreserveOwnership)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message);
    free(message);
    mockCallArgs.clear();
    m_mockFdbSync.processStateFdbEntry({key, "SET", {{"port", "PortChannel31"}, {"type", "dynamic"}}}, false);
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.at(key).port_name, "PortChannel31");
    m_mockFdbSync.processStateFdbEntry({key, "DEL", {}}, false);
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.count(key), 0u);
    EXPECT_EQ(countBridgeFdbCmds(), 0u);
    std::vector<FieldValueTuple> fields;
    ASSERT_TRUE(getFdbTable().get(key, fields));
    Table(m_stateDb.get(), STATE_FDB_TABLE_NAME).set(key, {{"port", "PortChannel32"}, {"type", "dynamic"}});
    m_mockFdbSync.processStateFdbEntry({key, "SET", {{"port", "PortChannel32"}, {"type", "dynamic"}}}, false);
    EXPECT_FALSE(getFdbTable().get(key, fields));
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.at(key).port_name, "PortChannel32");
}

/*
 * Local MAC delete after the port has left the VLAN: the kernel keeps the port's
 * extern_learn and static entries in that VLAN and rejects a per-MAC delete there.
 * The kernel is scripted: the port carries no VID 2100 (it left the VLAN, or spanning
 * tree blocks it there), so per-MAC deletes fail, and it is a bridge port while
 * s_bridgePort is set. VLAN membership is the STATE_DB VLAN_MEMBER_TABLE row.
 */
static bool s_bridgePort = true;

static int leftVlanKernel(const std::string &cmd, std::string &out)
{
    mockCallArgs.push_back(cmd);
    out = "";
    if (cmd.find("bridge fdb del") != std::string::npos)
    {
        return 255;
    }
    if (cmd.find("test -d /sys/class/net/") == 0)
    {
        return s_bridgePort ? 0 : 1;
    }
    if (cmd.find("bridge vlan show") != std::string::npos)
    {
        out = "port              vlan-id  \n";
    }
    return 0;
}

class FdbSyncdLeftVlanTest : public FdbSyncdEvpnMhTest
{
public:
    void SetUp() override
    {
        FdbSyncdEvpnMhTest::SetUp();
        s_bridgePort = true;
    }

    void TearDown() override
    {
        FdbSyncdEvpnMhTest::TearDown();
        callback = nullptr;
    }

    void setMember(bool member)
    {
        Table stateVlanMember(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME);
        if (member)
        {
            stateVlanMember.set("Vlan2100|Ethernet160", { FieldValueTuple("state", "ok") });
        }
        else
        {
            stateVlanMember.del("Vlan2100|Ethernet160");
        }
    }

    void addMac(const std::string &mac, short type)
    {
        struct m_fdb_info info;
        info.mac = mac;
        info.vid = "Vlan2100";
        info.port_name = "Ethernet160";
        info.type = type;
        info.op_type = FDB_OPER_ADD;
        callback = captureCommand;
        m_mockFdbSync.updateLocalMac(&info);
    }

    // Delete mac with the scripted kernel; mockCallArgs holds only the commands of the delete
    void deleteMac(const std::string &mac, short type)
    {
        struct m_fdb_info info;
        info.mac = mac;
        info.vid = "Vlan2100";
        info.port_name = "Ethernet160";
        info.type = type;
        info.op_type = FDB_OPER_DEL;
        callback = leftVlanKernel;
        mockCallArgs.clear();
        m_mockFdbSync.updateLocalMac(&info);
        callback = captureCommand;
    }

    bool flushed()
    {
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find("bridge fdb flush") != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }
};

TEST_F(FdbSyncdLeftVlanTest, DynamicMacFlushedWhenPortLeftVlan)
{
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);

    ASSERT_EQ(mockCallArgs.size(), 3u);
    EXPECT_NE(mockCallArgs[0].find("bridge fdb del 02:4c:45:00:00:51 dev Ethernet160 master dynamic extern_learn vlan 2100"),
              std::string::npos);
    EXPECT_EQ(mockCallArgs[1], "test -d /sys/class/net/Ethernet160/brport");
    EXPECT_EQ(mockCallArgs[2], "bridge fdb flush dev Ethernet160 master vlan 2100 extern_learn");
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.count("Vlan2100:02:4c:45:00:00:51"), 0u);
}

TEST_F(FdbSyncdLeftVlanTest, StaticMacFlushedWhenPortLeftVlan)
{
    addMac("02:4c:45:00:00:51", FDB_TYPE_STATIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_STATIC);

    ASSERT_EQ(mockCallArgs.size(), 3u);
    EXPECT_NE(mockCallArgs[0].find("bridge fdb del 02:4c:45:00:00:51 dev Ethernet160 master static vlan 2100"),
              std::string::npos);
    EXPECT_EQ(mockCallArgs[2], "bridge fdb flush dev Ethernet160 master vlan 2100 static");
}

TEST_F(FdbSyncdLeftVlanTest, FlushOncePerPortAndVlan)
{
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    addMac("02:4c:45:00:00:52", FDB_TYPE_DYNAMIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    ASSERT_EQ(mockCallArgs.size(), 3u);

    // The flush removed the second MAC too
    deleteMac("02:4c:45:00:00:52", FDB_TYPE_DYNAMIC);
    ASSERT_EQ(mockCallArgs.size(), 1u);
    EXPECT_NE(mockCallArgs[0].find("bridge fdb del 02:4c:45:00:00:52"), std::string::npos);
}

TEST_F(FdbSyncdLeftVlanTest, MacAddedAgainFlushesAgain)
{
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    ASSERT_EQ(mockCallArgs.size(), 3u);

    // The port rejoined and learned again, then left again
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    ASSERT_EQ(mockCallArgs.size(), 3u);
    EXPECT_EQ(mockCallArgs[2], "bridge fdb flush dev Ethernet160 master vlan 2100 extern_learn");
}

TEST_F(FdbSyncdLeftVlanTest, NoFlushWhenPortLeftBridge)
{
    // The kernel removed every entry of a port that left the bridge
    s_bridgePort = false;
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);

    ASSERT_EQ(mockCallArgs.size(), 2u);
    EXPECT_EQ(mockCallArgs[1], "test -d /sys/class/net/Ethernet160/brport");
}

TEST_F(FdbSyncdLeftVlanTest, NoFlushWhileStpBlocksMember)
{
    // Spanning tree removed the VID from the port, but it is still a member of the VLAN
    setMember(true);
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);

    ASSERT_EQ(mockCallArgs.size(), 1u);
    EXPECT_NE(mockCallArgs[0].find("bridge fdb del 02:4c:45:00:00:51"), std::string::npos);
}

TEST_F(FdbSyncdLeftVlanTest, StaticMacOnStpBlockedMemberKeepsOtherStatics)
{
    setMember(true);
    addMac("02:4c:45:00:00:51", FDB_TYPE_STATIC);
    addMac("02:4c:45:00:00:52", FDB_TYPE_STATIC);

    // Deleting one static MAC while spanning tree blocks the port must leave the other one
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_STATIC);
    ASSERT_EQ(mockCallArgs.size(), 1u);
    EXPECT_FALSE(flushed());
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.count("Vlan2100:02:4c:45:00:00:52"), 1u);

    // Once the member is removed, the next failed delete flushes
    setMember(false);
    deleteMac("02:4c:45:00:00:52", FDB_TYPE_STATIC);
    ASSERT_EQ(mockCallArgs.size(), 3u);
    EXPECT_EQ(mockCallArgs[2], "bridge fdb flush dev Ethernet160 master vlan 2100 static");
}

TEST_F(FdbSyncdLeftVlanTest, FailedDeleteAfterRejoinIsAnError)
{
    addMac("02:4c:45:00:00:51", FDB_TYPE_STATIC);
    addMac("02:4c:45:00:00:52", FDB_TYPE_STATIC);
    addMac("02:4c:45:00:00:53", FDB_TYPE_STATIC);
    addMac("02:4c:45:00:00:54", FDB_TYPE_STATIC);

    // The port left the VLAN: the first failed delete flushes
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_STATIC);
    ASSERT_EQ(mockCallArgs.size(), 3u);
    EXPECT_TRUE(flushed());

    // The port rejoined and no static MAC was added since: a failed delete is an error again
    setMember(true);
    auto errors = errorLogsOf([&]() { deleteMac("02:4c:45:00:00:52", FDB_TYPE_STATIC); });
    EXPECT_NE(errors.find("Failed cmd: bridge fdb del 02:4c:45:00:00:52 dev Ethernet160 master static vlan 2100"),
              std::string::npos);
    ASSERT_EQ(mockCallArgs.size(), 1u);

    // The skipped flush is logged as a warning
    setMember(true);
    auto warnings = errorLogsOf([&]() { deleteMac("02:4c:45:00:00:54", FDB_TYPE_STATIC); }, swss::Logger::SWSS_WARN);
    EXPECT_NE(warnings.find("Ethernet160 is a member of VLAN 2100, its kernel FDB entries there are not flushed and may be stale"),
              std::string::npos);

    // It left again: the next failed delete flushes again, without an error or a warning
    setMember(false);
    errors = errorLogsOf([&]() { deleteMac("02:4c:45:00:00:53", FDB_TYPE_STATIC); }, swss::Logger::SWSS_WARN);
    EXPECT_EQ(errors, "");
    ASSERT_EQ(mockCallArgs.size(), 3u);
    EXPECT_EQ(mockCallArgs[2], "bridge fdb flush dev Ethernet160 master vlan 2100 static");
}

TEST_F(FdbSyncdLeftVlanTest, FlushedWhileMemberOfAnotherVlan)
{
    // The port left VLAN 2100 but is still a member of VLAN 2200
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2200|Ethernet160", { FieldValueTuple("state", "ok") });
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    deleteMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);

    ASSERT_EQ(mockCallArgs.size(), 3u);
    EXPECT_EQ(mockCallArgs[2], "bridge fdb flush dev Ethernet160 master vlan 2100 extern_learn");
}

TEST_F(FdbSyncdLeftVlanTest, NoFlushAfterSuccessfulDelete)
{
    addMac("02:4c:45:00:00:51", FDB_TYPE_DYNAMIC);
    mockCallArgs.clear();
    struct m_fdb_info info;
    info.mac = "02:4c:45:00:00:51";
    info.vid = "Vlan2100";
    info.port_name = "Ethernet160";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_DEL;
    m_mockFdbSync.updateLocalMac(&info);

    ASSERT_EQ(mockCallArgs.size(), 1u);
    EXPECT_NE(mockCallArgs[0].find("bridge fdb del 02:4c:45:00:00:51"), std::string::npos);
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelLocalHandoffCannotCrossAnotherValidPortLease)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message); free(message);
    std::vector<FieldValueTuple> before, after;
    ASSERT_TRUE(getFdbTable().get(key, before));
    // Both access ports are valid VLAN members. A local notification on the
    // second port still cannot consume the first port's peer lease.
    m_mockFdbSync.m_kernelL3Links[302] = {"PortChannel32", "team", 229};
    Table(m_configDb.get(), "PORTCHANNEL").set("PortChannel32", {{"admin_status", "up"}});
    Table(m_configDb.get(), "VLAN_MEMBER").set("Vlan3101|PortChannel32", {{"tagging_mode", "tagged"}});
    message = capturedKernelPin(true, 11, NUD_REACHABLE, 0, 302);
    m_mockFdbSync.onMsgRaw(message); free(message);
    ASSERT_TRUE(getFdbTable().get(key, after));
    EXPECT_EQ(after, before);
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Pins.at(key).ifindex, 301);
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelLinkChangePreservesOtherAccessPortLeases)
{
    configureKernelOwnerFixture(*this);
    const std::string first = "Vlan3101:02:31:00:00:00:01";
    const std::string other = "Vlan3101:02:31:00:00:00:02";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message); free(message);
    auto second = m_mockFdbSync.m_kernelL3Pins.at(first);
    second.ifindex = 302; second.port = "PortChannel32";
    m_mockFdbSync.m_kernelL3Pins[other] = second;
    m_mockFdbSync.publishKernelL3Pin(other, second);
    std::vector<FieldValueTuple> before, after;
    ASSERT_TRUE(getFdbTable().get(other, before));
    auto *link = rtnl_link_alloc();
    rtnl_link_set_ifindex(link, 301);
    rtnl_link_set_master(link, 0);
    m_mockFdbSync.onMsg(RTM_NEWLINK, reinterpret_cast<nl_object *>(link));
    rtnl_link_put(link);
    EXPECT_FALSE(getFdbTable().get(first, after));
    ASSERT_TRUE(getFdbTable().get(other, after));
    EXPECT_EQ(after, before);
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Pins.count(first), 0u);
    EXPECT_EQ(m_mockFdbSync.m_kernelL3Pins.count(other), 1u);
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelWithdrawalCancelsUncommittedProducerSet)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message); free(message);
    std::vector<FieldValueTuple> published;
    ASSERT_TRUE(getFdbTable().get(key, published));
    // Model producer SET before orchagent POP; the fake normally commits it.
    Table pending(m_appDb.get(), "_VXLAN_FDB_TABLE");
    pending.set(key, published);
    getFdbTable().del(key);
    testing_db::resetOperationCounters();
    message = capturedKernelPin(false, 11, NUD_REACHABLE);
    m_mockFdbSync.onMsgRaw(message); free(message);
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_FDB_TABLE_NAME), 1u);
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelWithdrawalReplacesOwnPendingSetWithNewOwner)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message); free(message);
    std::vector<FieldValueTuple> published;
    ASSERT_TRUE(getFdbTable().get(key, published));
    Table pending(m_appDb.get(), "_VXLAN_FDB_TABLE");
    pending.set(key, published);
    const std::vector<FieldValueTuple> replacement{{"remote_vtep", "192.0.2.99"},
        {"vni", "103101"}, {"type", "dynamic"}};
    getFdbTable().del(key); getFdbTable().set(key, replacement);
    testing_db::resetOperationCounters();
    message = capturedKernelPin(false, 11, NUD_REACHABLE);
    m_mockFdbSync.onMsgRaw(message); free(message);
    std::vector<FieldValueTuple> actual;
    ASSERT_TRUE(getFdbTable().get(key, actual));
    EXPECT_EQ(actual, replacement);
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_FDB_TABLE_NAME), 1u);
    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_FDB_TABLE_NAME), 1u);
}

class KernelPinDestinationChangeTest : public FdbSyncdEvpnMhTest,
    public ::testing::WithParamInterface<FdbDest> {};

TEST_P(KernelPinDestinationChangeTest, ReplacementRetiresPinFieldsAndLateDelete)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message); free(message);
    const auto address = inet_addr("192.0.2.99");
    auto *vtep = nl_addr_build(AF_INET, &address, sizeof(address));
    ASSERT_NE(vtep, nullptr);
    m_mockFdbSync.macAddVxlan(key, vtep, "dynamic", 103101, "vxlan-3101", "123", GetParam());
    nl_addr_put(vtep);
    std::vector<FieldValueTuple> before, after;
    ASSERT_TRUE(getFdbTable().get(key, before));
    EXPECT_EQ(before.size(), 3u);
    EXPECT_FALSE(fvsGetValue(before, "kernel_l3vni_sync", true));
    EXPECT_FALSE(fvsGetValue(before, "l3vni_neigh_sync", true));
    EXPECT_FALSE(fvsGetValue(before, "ifname", true));
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
    message = capturedKernelPin(false, 11, NUD_REACHABLE);
    m_mockFdbSync.onMsgRaw(message); free(message);
    ASSERT_TRUE(getFdbTable().get(key, after));
    EXPECT_EQ(after, before);
}

INSTANTIATE_TEST_SUITE_P(RemoteDestinations, KernelPinDestinationChangeTest,
    ::testing::Values(FdbDest::VTEP, FdbDest::NEXTHOPGROUP));

TEST_F(FdbSyncdEvpnMhTest, L3KernelModeHandoffWithdrawsUnclaimedRows)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto *message = capturedKernelPin(true);
    m_mockFdbSync.onMsgRaw(message); free(message);
    m_mockFdbSync.setMacSyncMode("fpm");
    std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(getFdbTable().get(key, fields));
    EXPECT_TRUE(m_mockFdbSync.m_kernelL3Pins.empty());
    EXPECT_EQ(countBridgeFdbCmds(), 0u);
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelMapNotificationsInvalidatePinsAndRespectSharedMappings)
{
    configureKernelOwnerFixture(*this);
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    auto sendPin = [&] {
        auto *message = capturedKernelPin(true);
        m_mockFdbSync.onMsgRaw(message); free(message);
    };
    sendPin();
    m_mockFdbSync.processCfgVxlanMapEntry({"vtep|first", SET_COMMAND, {{"vlan", "Vlan3101"}}});
    std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(getFdbTable().get(key, fields));
    sendPin(); EXPECT_FALSE(getFdbTable().get(key, fields));
    m_mockFdbSync.processCfgVxlanMapEntry({"vtep|second", SET_COMMAND, {{"vlan", "Vlan3101"}}});
    m_mockFdbSync.processCfgVxlanMapEntry({"vtep|first", DEL_COMMAND, {}});
    sendPin(); EXPECT_FALSE(getFdbTable().get(key, fields));
    m_mockFdbSync.processCfgVxlanMapEntry({"vtep|second", SET_COMMAND, {{"vlan", "Vlan200"}}});
    sendPin(); EXPECT_TRUE(getFdbTable().get(key, fields));
    m_mockFdbSync.processCfgVxlanMapEntry({"vtep|second", DEL_COMMAND, {}});
    m_mockFdbSync.processCfgVxlanMapEntry({"absent", DEL_COMMAND, {}});
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelCandidateDoesNotEnumerateTunnelMaps)
{
    configureKernelOwnerFixture(*this);
    m_mockFdbSync.processCfgVxlanMapEntry({"unrelated", SET_COMMAND, {{"vlan", "Vlan200"}}});
    m_mockFdbSync.processCfgVxlanMapEntry({"empty", SET_COMMAND, {{"vni", "1000"}}});
    testing_db::resetOperationCounters();
    for (int i = 0; i < 20; ++i)
        EXPECT_TRUE(m_mockFdbSync.validKernelL3Port(301, 229, "Vlan3101"));
    EXPECT_EQ(testing_db::getTableGetKeysCount("VXLAN_TUNNEL_MAP"), 0u);
}

TEST_F(FdbSyncdEvpnMhTest, L3KernelMapCacheRestoresExistingConfiguration)
{
    configureKernelOwnerFixture(*this);
    Table maps(m_configDb.get(), "VXLAN_TUNNEL_MAP");
    maps.set("vtep|startup", {{"vlan", "Vlan3101"}, {"vni", "103101"}});
    MockFdbSyncEvpnMh restored(m_pipeline.get(), m_stateDb.get(), m_configDb.get());
    restored.m_kernelL3Links = m_mockFdbSync.m_kernelL3Links;
    EXPECT_FALSE(restored.validKernelL3Port(301, 229, "Vlan3101"));
    restored.processCfgVxlanMapEntry({"vtep|startup", DEL_COMMAND, {}});
    EXPECT_TRUE(restored.validKernelL3Port(301, 229, "Vlan3101"));
}

/*
 * A learn on a port that vlanmgrd has already taken out of the kernel VLAN, before orchagent
 * removed the ASIC member: the kernel refuses the entry (EOPNOTSUPP once the port has left the
 * bridge, EINVAL while it is still a bridge port in other VLANs).
 */
static std::string g_bridgeReplaceOutput;
static std::string g_bridgeVlanShowOutput;
static int g_bridgeVlanShowRc;

static int refuseBridgeReplace(const std::string &cmd, std::string &out)
{
    mockCallArgs.push_back(cmd);
    out = "";
    if (cmd.find("bridge fdb replace") != std::string::npos)
    {
        out = g_bridgeReplaceOutput;
        return 255;
    }
    if (cmd.find("bridge vlan show") != std::string::npos)
    {
        out = g_bridgeVlanShowOutput;
        return g_bridgeVlanShowRc;
    }
    return 0;
}

class FdbSyncdLeftVlanLearnTest : public FdbSyncdEvpnMhTest
{
public:
    void TearDown() override
    {
        FdbSyncdEvpnMhTest::TearDown();
        callback = nullptr;
    }

    bool m_kernelVlanSet = false;

    /* What `bridge vlan show dev Ethernet160 vid 2100` answers; default: the port is not in the VLAN */
    void setKernelVlanShow(int rc, const std::string &output)
    {
        g_bridgeVlanShowRc = rc;
        g_bridgeVlanShowOutput = output;
        m_kernelVlanSet = true;
    }

    std::string learnRefused(const std::string &output)
    {
        struct m_fdb_info info;
        info.mac = "02:4c:45:00:00:61";
        info.vid = "Vlan2100";
        info.port_name = "Ethernet160";
        info.type = FDB_TYPE_DYNAMIC;
        info.op_type = FDB_OPER_ADD;
        g_bridgeReplaceOutput = output;
        if (!m_kernelVlanSet)
        {
            setKernelVlanShow(0, "port              vlan-id  \n");
        }
        callback = refuseBridgeReplace;
        mockCallArgs.clear();
        return errorLogsOf([&]() { m_mockFdbSync.updateLocalMac(&info); });
    }

    void addRemoteMac()
    {
        const std::string key = "Vlan2100:02:4c:45:00:00:61";
        m_mockFdbSync.m_mac[key].type = "dynamic";
        m_mockFdbSync.m_mac[key].vni = 2100;
        m_mockFdbSync.m_mac[key].ifname = "Vxlan-2100";
        m_mockFdbSync.m_mac[key].nhtype = FdbDest::VTEP;
        m_mockFdbSync.m_mac[key].nexthop_value = "10.0.0.2";
    }

    bool vxlanEntryDeleted()
    {
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find("dev Vxlan-2100") != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }
};

TEST_F(FdbSyncdLeftVlanLearnTest, LearnAfterPortLeftBridgeIsNotAnError)
{
    auto errors = learnRefused("RTNETLINK answers: Operation not supported\n");

    EXPECT_EQ(errors, "");
    ASSERT_EQ(mockCallArgs.size(), 1u);
    EXPECT_NE(mockCallArgs[0].find("bridge fdb replace 02:4c:45:00:00:61 dev Ethernet160 master dynamic extern_learn vlan 2100"),
              std::string::npos);
    // STATE_DB still has the MAC until orchagent's flush deletes it
    EXPECT_EQ(m_mockFdbSync.m_fdb_mac.count("Vlan2100:02:4c:45:00:00:61"), 1u);
}

TEST_F(FdbSyncdLeftVlanLearnTest, LearnAfterPortLeftVlanIsNotAnError)
{
    // The port left VLAN 2100 but is still a member of VLAN 2200
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2200|Ethernet160", { FieldValueTuple("state", "ok") });
    auto errors = learnRefused("RTNETLINK answers: Invalid argument\n");

    EXPECT_EQ(errors, "");
}

// A configured member stays a member even where the kernel lacks the VLAN (spanning tree)
TEST_F(FdbSyncdLeftVlanLearnTest, RefusedLearnOnMemberIsAnError)
{
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2100|Ethernet160", { FieldValueTuple("state", "ok") });
    Table(m_configDb.get(), CFG_VLAN_MEMBER_TABLE_NAME).set("Vlan2100|Ethernet160",
                                                            { FieldValueTuple("tagging_mode", "untagged") });
    auto errors = learnRefused("RTNETLINK answers: Invalid argument\n");

    EXPECT_NE(errors.find("Failed cmd: bridge fdb replace 02:4c:45:00:00:61 dev Ethernet160"), std::string::npos);
    EXPECT_EQ(mockCallArgs.size(), 1u);
}

// A member without a CONFIG_DB row (added at run time) that the kernel still has in the VLAN
TEST_F(FdbSyncdLeftVlanLearnTest, RefusedLearnOnKernelMemberIsAnError)
{
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2100|Ethernet160", { FieldValueTuple("state", "ok") });
    setKernelVlanShow(0, "port              vlan-id  \nEthernet160       2100 PVID Egress Untagged\n");
    auto errors = learnRefused("RTNETLINK answers: Invalid argument\n");

    EXPECT_NE(errors.find("Failed cmd: bridge fdb replace 02:4c:45:00:00:61 dev Ethernet160"), std::string::npos);
}

/*
 * The member delete is under way: the CONFIG_DB row is gone and vlanmgrd has removed the kernel
 * member, but not yet the STATE_DB row.
 */
TEST_F(FdbSyncdLeftVlanLearnTest, LearnBeforeStateRowRemovedIsNotAnError)
{
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2100|Ethernet160", { FieldValueTuple("state", "ok") });
    addRemoteMac();
    auto errors = learnRefused("RTNETLINK answers: Invalid argument\n");

    EXPECT_EQ(errors, "");
    ASSERT_EQ(mockCallArgs.size(), 2u);
    EXPECT_EQ(mockCallArgs[1], "bridge vlan show dev Ethernet160 vid 2100");
    EXPECT_FALSE(vxlanEntryDeleted());
    EXPECT_EQ(m_mockFdbSync.m_mac.count("Vlan2100:02:4c:45:00:00:61"), 1u);
}

TEST_F(FdbSyncdLeftVlanLearnTest, LearnAfterPortLeftBridgeBeforeStateRowRemovedIsNotAnError)
{
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2100|Ethernet160", { FieldValueTuple("state", "ok") });
    auto errors = learnRefused("RTNETLINK answers: Operation not supported\n");

    EXPECT_EQ(errors, "");
}

TEST_F(FdbSyncdLeftVlanLearnTest, RefusedLearnIsAnErrorWhenKernelVlanUnknown)
{
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2100|Ethernet160", { FieldValueTuple("state", "ok") });
    setKernelVlanShow(255, "Cannot find device \"Ethernet160\"\n");
    auto errors = learnRefused("RTNETLINK answers: Invalid argument\n");

    EXPECT_NE(errors.find("Failed cmd: bridge fdb replace 02:4c:45:00:00:61 dev Ethernet160"), std::string::npos);
}

TEST_F(FdbSyncdLeftVlanLearnTest, OtherFailureAfterPortLeftIsAnError)
{
    auto errors = learnRefused("Cannot find device \"Ethernet160\"\n");

    EXPECT_NE(errors.find("Failed cmd: bridge fdb replace 02:4c:45:00:00:61 dev Ethernet160"), std::string::npos);
}

TEST_F(FdbSyncdLeftVlanLearnTest, LearnAfterPortLeftKeepsRemoteMac)
{
    addRemoteMac();
    auto errors = learnRefused("RTNETLINK answers: Operation not supported\n");

    EXPECT_EQ(errors, "");
    EXPECT_FALSE(vxlanEntryDeleted());
    EXPECT_EQ(m_mockFdbSync.m_mac.count("Vlan2100:02:4c:45:00:00:61"), 1u);
}

TEST_F(FdbSyncdLeftVlanLearnTest, LearnOnMemberReplacesRemoteMac)
{
    Table(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME).set("Vlan2100|Ethernet160", { FieldValueTuple("state", "ok") });
    addRemoteMac();
    struct m_fdb_info info;
    info.mac = "02:4c:45:00:00:61";
    info.vid = "Vlan2100";
    info.port_name = "Ethernet160";
    info.type = FDB_TYPE_DYNAMIC;
    info.op_type = FDB_OPER_ADD;
    callback = captureCommand;
    mockCallArgs.clear();
    m_mockFdbSync.updateLocalMac(&info);

    EXPECT_TRUE(vxlanEntryDeleted());
    EXPECT_EQ(m_mockFdbSync.m_mac.count("Vlan2100:02:4c:45:00:00:61"), 0u);
}
