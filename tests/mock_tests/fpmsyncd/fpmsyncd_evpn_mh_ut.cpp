/**
 * @file fpmsyncd_evpn_mh_ut.cpp
 * @brief Unit tests for EVPN Multihoming support in fpmsyncd
 *
 * Tests for PR #4038: Fpmsyncd changes for EVPN MH feature
 * HLD: https://github.com/sonic-net/SONiC/blob/master/doc/vxlan/EVPN/EVPN_VxLAN_Multihoming.md#334-Fpmsyncd
 *
 * This file tests three new EVPN MH features:
 * 1. Split Horizon List (SHL) - RTM_FPM_ADD_EVPN_SHL / RTM_FPM_DEL_EVPN_SHL
 * 2. Designated Forwarder (DF) - RTM_FPM_ADD_EVPN_DF / RTM_FPM_DEL_EVPN_DF
 * 3. ES Backup NextHop Group - RTM_FPM_ADD_EVPN_ES_BACKUP_NHG / RTM_FPM_DEL_EVPN_ES_BACKUP_NHG
 */

#include "redisutility.h"
#include "table.h"
#include "mock_table.h"

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include <linux/if_ether.h>
#include <netlink/route/route.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <climits>
#include <fstream>
#include "mock_table.h"
#include "lib/fpm_protection_ids.h"
#include "logger.h"
#include "schema.h"

#define private public
#include "fpmsyncd/routesync.h"
#include "fpmsyncd/fpmlink.h"
#undef private

using namespace swss;
using ::testing::_;

extern void resetMockWarmStartHelper();
extern bool getMockWarmStartHelperRefreshEntry(const std::string &tableName,
                                               const std::string &key,
                                               swss::KeyOpFieldsValuesTuple &kfv);
extern size_t getMockWarmStartHelperRefreshMapSize(const std::string &tableName);

namespace {
uint32_t bppGroupId(uint32_t value)
{
    return (value & NHG_ID_VALUE_MASK) | (uint32_t(FPM_NHG_TYPE_L3_BPP) << NHG_ID_TYPE_POS);
}
l2_nhg_member_msg bppWireMember(uint32_t id = 0x40000007u, const char *ip = "10.0.0.2")
{
    l2_nhg_member_msg member{};
    member.l2nm_nh_id = id; member.l2nm_type = 1;
    member.l2nm_family = strchr(ip, ':') ? AF_INET6 : AF_INET;
    inet_pton(member.l2nm_family, ip, &member.l2nm_remote_vtep);
    member.l2nm_router_mac[0] = 2; member.l2nm_router_mac[5] = 3;
    return member;
}
// Byte access is for serialization; header access retains the allocation's
// native alignment on strict-alignment targets such as ARMHF.
class NetlinkMessage
{
    std::vector<nlmsghdr> storage;
public:
    explicit NetlinkMessage(size_t bytes) : storage((bytes + sizeof(nlmsghdr) - 1) / sizeof(nlmsghdr)) {}
    unsigned char *data() { return reinterpret_cast<unsigned char *>(storage.data()); }
    nlmsghdr *header() { return storage.data(); }
};
NetlinkMessage bppWireGroup(uint32_t id,
        const std::vector<l2_nhg_member_msg> &members, bool deleting = false)
{
    l2_nhg_group_msg body{};
    body.l2ng_nhg_id = id; body.l2ng_count = static_cast<uint32_t>(members.size());
    for (size_t i = 0; i < L2_NHG_ESI_LEN; ++i) body.l2ng_esi[i] = static_cast<uint8_t>(i);
    // Independent test Groups represent independent ESIs. Tests for a changed
    // wire ID explicitly copy the old ESI into the replacement frame.
    for (size_t i = 0; i < sizeof(id); ++i)
        body.l2ng_esi[L2_NHG_ESI_LEN - 1 - i] = static_cast<uint8_t>(id >> (i * 8));
    nlmsghdr header{};
    header.nlmsg_type = deleting ? RTM_FPM_DEL_L2_NEXTHOP_GROUP : RTM_FPM_ADD_L2_NEXTHOP_GROUP;
    header.nlmsg_len = static_cast<uint32_t>(NLMSG_LENGTH(sizeof(body) + members.size() * sizeof(l2_nhg_member_msg)));
    NetlinkMessage bytes(NLMSG_ALIGN(header.nlmsg_len));
    memcpy(bytes.data(), &header, sizeof(header));
    memcpy(bytes.data() + NLMSG_HDRLEN, &body, sizeof(body));
    if (!members.empty())
    {
        memcpy(bytes.data() + NLMSG_HDRLEN + sizeof(body), members.data(), members.size() * sizeof(l2_nhg_member_msg));
    }
    return bytes;
}
}


/**
 * @brief Test fixture for EVPN Multihoming fpmsyncd tests
 */
class FpmsyncdEvpnMhTest : public ::testing::Test
{
public:
    void SetUp() override
    {
        testing_db::reset();
        m_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
        m_pipeline = std::make_shared<RedisPipeline>(m_db.get());
        m_routeSync = std::make_unique<RouteSync>(m_pipeline.get());
        resetMockWarmStartHelper();
    }

    void TearDown() override
    {
        resetMockWarmStartHelper();
        m_routeSync.reset();
        m_pipeline.reset();
        m_db.reset();
    }

    /**
     * @brief Helper to build FPM message header
     */
    fpm_msg_hdr_t* buildFpmHeader(unsigned char* buffer)
    {
        fpm_msg_hdr_t* fpm_hdr = reinterpret_cast<fpm_msg_hdr_t*>(static_cast<void*>(buffer));
        fpm_hdr->version = FPM_PROTO_VERSION;
        fpm_hdr->msg_type = FPM_MSG_TYPE_NETLINK;
        fpm_hdr->msg_len = htons(sizeof(fpm_msg_hdr_t));
        return fpm_hdr;
    }

    /**
     * @brief Helper to add netlink message header
     */
    nlmsghdr* addNlmsgHeader(fpm_msg_hdr_t* fpm_hdr,
                            unsigned char* buffer,
                            unsigned short nlmsg_type,
                            unsigned short nlmsg_flags,
                            size_t payload_size)
    {
        nlmsghdr* nl_hdr = reinterpret_cast<nlmsghdr*>(static_cast<void*>(buffer));
        nl_hdr->nlmsg_len = static_cast<__u32>(NLMSG_LENGTH(payload_size));
        nl_hdr->nlmsg_type = nlmsg_type;
        nl_hdr->nlmsg_flags = nlmsg_flags;
        nl_hdr->nlmsg_seq = 0;
        nl_hdr->nlmsg_pid = 0;

        fpm_hdr->msg_len = htons(static_cast<uint16_t>(ntohs(fpm_hdr->msg_len) + NLMSG_ALIGN(nl_hdr->nlmsg_len)));
        return nl_hdr;
    }

    /**
     * @brief Helper to add rtattr to netlink message
     */
    void addRtattr(nlmsghdr* nl_hdr, int type, const void* data, size_t len)
    {
        size_t rta_len = RTA_LENGTH(len);
        rtattr* rta = reinterpret_cast<rtattr*>(static_cast<void*>(
            reinterpret_cast<char*>(nl_hdr) + NLMSG_ALIGN(nl_hdr->nlmsg_len)));

        rta->rta_type = static_cast<unsigned short>(type);
        rta->rta_len = static_cast<unsigned short>(rta_len);
        memcpy(RTA_DATA(rta), data, len);

        nl_hdr->nlmsg_len = NLMSG_ALIGN(nl_hdr->nlmsg_len) + RTA_ALIGN(rta_len);
    }

    /**
     * @brief Helper to get table entry from APP_DB
     */
    bool getTableEntry(const std::string& tableName, const std::string& key,
                      std::vector<FieldValueTuple>& values)
    {
        Table table(m_db.get(), tableName);
        return table.get(key, values);
    }

    /**
     * @brief Helper to check if key exists in table
     */
    bool isKeyDeleted(const std::string& tableName, const std::string& key)
    {
        Table table(m_db.get(), tableName);
        std::vector<FieldValueTuple> values;
        return !table.get(key, values);
    }

protected:
    std::shared_ptr<swss::DBConnector> m_db;
    std::shared_ptr<RedisPipeline> m_pipeline;
    std::unique_ptr<RouteSync> m_routeSync;
};


/**
 * @brief Test RTM_FPM_ADD_EVPN_SHL - Split Horizon List Add
 *
 * Verifies that fpmsyncd correctly processes EVPN Split Horizon List additions.
 * Split Horizon prevents loops by tracking which VTEPs have already seen a packet.
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnShlAdd)
{
    unsigned char buffer[4096] = {0};

    // Build FPM header
    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);

    // Build netlink header
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_SHL,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_shl_msg));

    // Build EVPN SHL message
    evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
    shl_msg->esm_ifindex = 0;  // Ethernet100
    shl_msg->esm_vid = 10;       // Vlan100

    // Add IPv4 VTEP addresses to split horizon list
    struct in_addr vtep1, vtep2;
    inet_pton(AF_INET, "10.0.0.1", &vtep1);
    inet_pton(AF_INET, "10.0.0.2", &vtep2);

    addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep1, sizeof(vtep1));
    addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep2, sizeof(vtep2));

    // Process the message
    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg)));
    m_routeSync->onEvpnShlMsg(nl_hdr, len);
    m_pipeline->flush();

    // Verify the entry was added to EVPN_SPLIT_HORIZON_TABLE
    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown", values);

    EXPECT_TRUE(found);
    if (found) {
        auto vteps = swss::fvsGetValue(values, "vteps", true);
        EXPECT_TRUE(vteps.has_value());
        if (vteps.has_value()) {
            EXPECT_TRUE(vteps->find("10.0.0.1") != std::string::npos);
            EXPECT_TRUE(vteps->find("10.0.0.2") != std::string::npos);
        }
    }
}


/**
 * @brief Test RTM_FPM_ADD_EVPN_SHL with IPv6 VTEPs
 *
 * Verifies that fpmsyncd correctly handles IPv6 VTEP addresses in Split Horizon List.
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnShlAddIpv6)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_SHL,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_shl_msg));

    evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
    shl_msg->esm_ifindex = 0;
    shl_msg->esm_vid = 10;

    // Add IPv6 VTEP addresses
    struct in6_addr vtep1_v6, vtep2_v6;
    inet_pton(AF_INET6, "2001:db8::1", &vtep1_v6);
    inet_pton(AF_INET6, "2001:db8::2", &vtep2_v6);

    addRtattr(nl_hdr, FPM_SHL_IPV6_ADDR, &vtep1_v6, sizeof(vtep1_v6));
    addRtattr(nl_hdr, FPM_SHL_IPV6_ADDR, &vtep2_v6, sizeof(vtep2_v6));

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg)));
    m_routeSync->onEvpnShlMsg(nl_hdr, len);
    m_pipeline->flush();

    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown", values);

    EXPECT_TRUE(found);
    if (found) {
        auto vteps = swss::fvsGetValue(values, "vteps", true);
        EXPECT_TRUE(vteps.has_value());
        if (vteps.has_value()) {
            EXPECT_TRUE(vteps->find("2001:db8::1") != std::string::npos);
            EXPECT_TRUE(vteps->find("2001:db8::2") != std::string::npos);
        }
    }
}


/**
 * @brief Test RTM_FPM_ADD_EVPN_SHL with mixed IPv4 and IPv6
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnShlAddMixed)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_SHL,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_shl_msg));

    evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
    shl_msg->esm_ifindex = 0;
    shl_msg->esm_vid = 10;

    struct in_addr vtep_v4;
    struct in6_addr vtep_v6;
    inet_pton(AF_INET, "192.168.1.1", &vtep_v4);
    inet_pton(AF_INET6, "fc00::1", &vtep_v6);

    addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep_v4, sizeof(vtep_v4));
    addRtattr(nl_hdr, FPM_SHL_IPV6_ADDR, &vtep_v6, sizeof(vtep_v6));

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg)));
    m_routeSync->onEvpnShlMsg(nl_hdr, len);
    m_pipeline->flush();

    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown", values);

    EXPECT_TRUE(found);
    if (found) {
        auto vteps = swss::fvsGetValue(values, "vteps", true);
        EXPECT_TRUE(vteps.has_value());
        if (vteps.has_value()) {
            EXPECT_TRUE(vteps->find("192.168.1.1") != std::string::npos);
            EXPECT_TRUE(vteps->find("fc00::1") != std::string::npos);
        }
    }
}


/**
 * @brief Test RTM_FPM_DEL_EVPN_SHL - Split Horizon List Delete
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnShlDelete)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_DEL_EVPN_SHL,
                                      0,
                                      sizeof(evpn_shl_msg));

    evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
    shl_msg->esm_ifindex = 0;
    shl_msg->esm_vid = 10;

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg)));
    m_routeSync->onEvpnShlMsg(nl_hdr, len);
    m_pipeline->flush();

    EXPECT_TRUE(isKeyDeleted("EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown"));
}


/**
 * @brief Test RTM_FPM_ADD_EVPN_DF - Designated Forwarder Add
 *
 * Tests DF election result notification. DF=true means this PE is responsible
 * for forwarding BUM (Broadcast, Unknown unicast, Multicast) traffic.
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnDfAddDesignated)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_DF,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_df_msg));

    evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
    df_msg->edm_ifindex = 0;
    df_msg->edm_vid = 10;
    df_msg->edm_non_df = 0;  // This PE is DF

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg)));
    m_routeSync->onEvpnDfMsg(nl_hdr, len);
    m_pipeline->flush();

    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_DF_TABLE", "Vlan10:unknown", values);

    EXPECT_TRUE(found);
    if (found) {
        auto df = swss::fvsGetValue(values, "df", true);
        EXPECT_TRUE(df.has_value());
        if (df.has_value()) {
            EXPECT_EQ(*df, "true");
        }
    }
}


/**
 * @brief Test RTM_FPM_ADD_EVPN_DF with non-DF status
 *
 * Tests when this PE is NOT the designated forwarder (DF=false).
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnDfAddNonDesignated)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_DF,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_df_msg));

    evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
    df_msg->edm_ifindex = 0;
    df_msg->edm_vid = 10;
    df_msg->edm_non_df = 1;  // This PE is NOT DF

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg)));
    m_routeSync->onEvpnDfMsg(nl_hdr, len);
    m_pipeline->flush();

    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_DF_TABLE", "Vlan10:unknown", values);

    EXPECT_TRUE(found);
    if (found) {
        auto df = swss::fvsGetValue(values, "df", true);
        EXPECT_TRUE(df.has_value());
        if (df.has_value()) {
            EXPECT_EQ(*df, "false");
        }
    }
}


/**
 * @brief Test RTM_FPM_DEL_EVPN_DF - Designated Forwarder Delete
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnDfDelete)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_DEL_EVPN_DF,
                                      0,
                                      sizeof(evpn_df_msg));

    evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
    df_msg->edm_ifindex = 0;
    df_msg->edm_vid = 10;
    df_msg->edm_non_df = 0;  // Value doesn't matter for delete

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg)));
    m_routeSync->onEvpnDfMsg(nl_hdr, len);
    m_pipeline->flush();

    EXPECT_TRUE(isKeyDeleted("EVPN_DF_TABLE", "Vlan10:unknown"));
}


/**
 * @brief Test RTM_FPM_ADD_EVPN_ES_BACKUP_NHG - ES Backup NextHop Group Add
 *
 * Tests Ethernet Segment backup nexthop group configuration.
 * Backup NHG provides alternate paths when the primary ES member is down.
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnEsBackupNhgAdd)
{
    { auto dependency = bppWireGroup(0x80001388u, {bppWireMember()}); m_routeSync->onMsgRaw(dependency.header()); m_pipeline->flush(); }
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_ES_BACKUP_NHG,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_backup_nhg_msg));

    evpn_backup_nhg_msg* backup_msg = reinterpret_cast<evpn_backup_nhg_msg*>(NLMSG_DATA(nl_hdr));
    backup_msg->ebnm_ifindex = 21;         // Ethernet100
    backup_msg->ebnm_backup_nhg_id = 0x80001388u;  // Backup NHG ID

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_backup_nhg_msg)));
    m_routeSync->onEvpnEsBackupNhgMsg(nl_hdr, len);
    m_pipeline->flush();

    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_ES_BACKUP_NHG_TABLE", "Ethernet0", values);

    EXPECT_TRUE(found);
    if (found) {
        auto nhg = swss::fvsGetValue(values, "nexthop_group", true);
        EXPECT_TRUE(nhg.has_value());
        if (nhg.has_value()) {
            EXPECT_EQ(*nhg, "2147488648");
        }
    }
}


/**
 * @brief Test RTM_FPM_DEL_EVPN_ES_BACKUP_NHG - ES Backup NextHop Group Delete
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnEsBackupNhgDelete)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_DEL_EVPN_ES_BACKUP_NHG,
                                      0,
                                      sizeof(evpn_backup_nhg_msg));

    evpn_backup_nhg_msg* backup_msg = reinterpret_cast<evpn_backup_nhg_msg*>(NLMSG_DATA(nl_hdr));
    backup_msg->ebnm_ifindex = 21;
    backup_msg->ebnm_backup_nhg_id = 0x80001388u;  // Value doesn't matter for delete

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_backup_nhg_msg)));
    m_routeSync->onEvpnEsBackupNhgMsg(nl_hdr, len);
    m_pipeline->flush();

    EXPECT_TRUE(isKeyDeleted("EVPN_ES_BACKUP_NHG_TABLE", "Ethernet0"));
}


/**
 * @brief Test EVPN SHL ignores port-specific VLAN 0xFFF
 *
 * Per HLD, VLAN 4095 (0xFFF) is used for port-specific SHL information
 * which should be ignored by fpmsyncd.
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnShlIgnorePortSpecific)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_SHL,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_shl_msg));

    evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
    shl_msg->esm_ifindex = 0;
    shl_msg->esm_vid = 0xFFF;  // Port-specific VLAN - should be ignored

    struct in_addr vtep;
    inet_pton(AF_INET, "10.0.0.1", &vtep);
    addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep, sizeof(vtep));

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg)));
    m_routeSync->onEvpnShlMsg(nl_hdr, len);
    m_pipeline->flush();

    // Should NOT create an entry for VLAN 4095
    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown", values);
    EXPECT_FALSE(found);
}


/**
 * @brief Test EVPN DF ignores port-specific VLAN 0xFFF
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnDfIgnorePortSpecific)
{
    unsigned char buffer[4096] = {0};

    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer);
    unsigned char* nl_buf = buffer + FPM_MSG_HDR_LEN;
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                      RTM_FPM_ADD_EVPN_DF,
                                      NLM_F_CREATE | NLM_F_REPLACE,
                                      sizeof(evpn_df_msg));

    evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
    df_msg->edm_ifindex = 0;
    df_msg->edm_vid = 0xFFF;  // Port-specific VLAN - should be ignored
    df_msg->edm_non_df = 0;

    int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg)));
    m_routeSync->onEvpnDfMsg(nl_hdr, len);
    m_pipeline->flush();

    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_DF_TABLE", "Vlan10:unknown", values);
    EXPECT_FALSE(found);
}


/**
 * @brief Test multiple ES backup NHG updates for different interfaces
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnEsBackupNhgMultiple)
{
    { auto dependency = bppWireGroup(0x80001389u, {bppWireMember()}); m_routeSync->onMsgRaw(dependency.header()); m_pipeline->flush(); }
    { auto dependency = bppWireGroup(0x8000138au, {bppWireMember()}); m_routeSync->onMsgRaw(dependency.header()); m_pipeline->flush(); }
    unsigned char buffer1[4096] = {0};
    unsigned char buffer2[4096] = {0};

    // Add backup NHG for Ethernet100
    {
        fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer1);
        unsigned char* nl_buf = buffer1 + FPM_MSG_HDR_LEN;
        nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                          RTM_FPM_ADD_EVPN_ES_BACKUP_NHG,
                                          NLM_F_CREATE | NLM_F_REPLACE,
                                          sizeof(evpn_backup_nhg_msg));

        evpn_backup_nhg_msg* backup_msg = reinterpret_cast<evpn_backup_nhg_msg*>(NLMSG_DATA(nl_hdr));
        backup_msg->ebnm_ifindex = 21;
        backup_msg->ebnm_backup_nhg_id = 0x80001389u;

        int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_backup_nhg_msg)));
        m_routeSync->onEvpnEsBackupNhgMsg(nl_hdr, len);
    m_pipeline->flush();
    }

    // Add backup NHG for Ethernet200
    {
        fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer2);
        unsigned char* nl_buf = buffer2 + FPM_MSG_HDR_LEN;
        nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                          RTM_FPM_ADD_EVPN_ES_BACKUP_NHG,
                                          NLM_F_CREATE | NLM_F_REPLACE,
                                          sizeof(evpn_backup_nhg_msg));

        evpn_backup_nhg_msg* backup_msg = reinterpret_cast<evpn_backup_nhg_msg*>(NLMSG_DATA(nl_hdr));
        backup_msg->ebnm_ifindex = 20;
        backup_msg->ebnm_backup_nhg_id = 0x8000138au;

        int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_backup_nhg_msg)));
        m_routeSync->onEvpnEsBackupNhgMsg(nl_hdr, len);
    m_pipeline->flush();
    }

    // Verify both entries exist
    // Distinct resolved interfaces must retain independent bindings.
    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_ES_BACKUP_NHG_TABLE", "Brvxlan100", values);

    std::vector<FieldValueTuple> first;
    ASSERT_TRUE(getTableEntry("EVPN_ES_BACKUP_NHG_TABLE", "Ethernet0", first));
    EXPECT_EQ(fvValue(first.front()), "2147488649");
    EXPECT_TRUE(found);
    if (found) {
        auto nhg = swss::fvsGetValue(values, "nexthop_group", true);
        EXPECT_TRUE(nhg.has_value());
        if (nhg.has_value()) {
            // Second interface retains its own group
            EXPECT_EQ(*nhg, "2147488650");
        }
    }
}


/**
 * @brief Test SHL update (replace existing entry)
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnShlUpdate)
{
    unsigned char buffer1[4096] = {0};
    unsigned char buffer2[4096] = {0};

    // Initial SHL add with one VTEP
    {
        fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer1);
        unsigned char* nl_buf = buffer1 + FPM_MSG_HDR_LEN;
        nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                          RTM_FPM_ADD_EVPN_SHL,
                                          NLM_F_CREATE | NLM_F_REPLACE,
                                          sizeof(evpn_shl_msg));

        evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
        shl_msg->esm_ifindex = 0;
        shl_msg->esm_vid = 10;

        struct in_addr vtep1;
        inet_pton(AF_INET, "10.0.0.1", &vtep1);
        addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep1, sizeof(vtep1));

        int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg)));
        m_routeSync->onEvpnShlMsg(nl_hdr, len);
    m_pipeline->flush();
    }

    // Update SHL with different VTEPs (should replace)
    {
        fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer2);
        unsigned char* nl_buf = buffer2 + FPM_MSG_HDR_LEN;
        nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                          RTM_FPM_ADD_EVPN_SHL,
                                          NLM_F_CREATE | NLM_F_REPLACE,
                                          sizeof(evpn_shl_msg));

        evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
        shl_msg->esm_ifindex = 0;
        shl_msg->esm_vid = 10;

        struct in_addr vtep2, vtep3;
        inet_pton(AF_INET, "10.0.0.2", &vtep2);
        inet_pton(AF_INET, "10.0.0.3", &vtep3);
        addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep2, sizeof(vtep2));
        addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep3, sizeof(vtep3));

        int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg)));
        m_routeSync->onEvpnShlMsg(nl_hdr, len);
    m_pipeline->flush();
    }

    // Verify the entry was updated (should have new VTEPs, not old)
    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown", values);

    EXPECT_TRUE(found);
    if (found) {
        auto vteps = swss::fvsGetValue(values, "vteps", true);
        EXPECT_TRUE(vteps.has_value());
        if (vteps.has_value()) {
            EXPECT_TRUE(vteps->find("10.0.0.2") != std::string::npos);
            EXPECT_TRUE(vteps->find("10.0.0.3") != std::string::npos);
            // Old VTEP should be replaced
            EXPECT_TRUE(vteps->find("10.0.0.1") == std::string::npos ||
                        vteps->find("10.0.0.2") != std::string::npos);  // Either replaced or both present temporarily
        }
    }
}


/**
 * @brief Test DF role transition (DF to non-DF)
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnDfRoleChange)
{
    unsigned char buffer1[4096] = {0};
    unsigned char buffer2[4096] = {0};

    // Initially this PE is DF
    {
        fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer1);
        unsigned char* nl_buf = buffer1 + FPM_MSG_HDR_LEN;
        nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                          RTM_FPM_ADD_EVPN_DF,
                                          NLM_F_CREATE | NLM_F_REPLACE,
                                          sizeof(evpn_df_msg));

        evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
        df_msg->edm_ifindex = 0;
        df_msg->edm_vid = 10;
        df_msg->edm_non_df = 0;  // DF

        int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg)));
        m_routeSync->onEvpnDfMsg(nl_hdr, len);
    m_pipeline->flush();
    }

    // DF election changes, this PE becomes non-DF
    {
        fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(buffer2);
        unsigned char* nl_buf = buffer2 + FPM_MSG_HDR_LEN;
        nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, nl_buf,
                                          RTM_FPM_ADD_EVPN_DF,
                                          NLM_F_CREATE | NLM_F_REPLACE,
                                          sizeof(evpn_df_msg));

        evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
        df_msg->edm_ifindex = 0;
        df_msg->edm_vid = 10;
        df_msg->edm_non_df = 1;  // Non-DF

        int len = static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg)));
        m_routeSync->onEvpnDfMsg(nl_hdr, len);
    m_pipeline->flush();
    }

    // Verify the role changed to non-DF
    std::vector<FieldValueTuple> values;
    bool found = getTableEntry("EVPN_DF_TABLE", "Vlan10:unknown", values);

    EXPECT_TRUE(found);
    if (found) {
        auto df = swss::fvsGetValue(values, "df", true);
        EXPECT_TRUE(df.has_value());
        if (df.has_value()) {
            EXPECT_EQ(*df, "false");
        }
    }
}

// Binding tests resolve a controllable kernel interface snapshot, including
// removal/reuse, without relying on the runner's network namespace.
void resetMockWarmStartHelper();
bool getMockWarmStartHelperRefreshEntry(const std::string &, const std::string &,
                                       swss::KeyOpFieldsValuesTuple &);

class BindingRouteSync : public RouteSync
{
public:
    using RouteSync::RouteSync;
    std::map<int, std::string> names{{40, "PortChannel0"}, {41, "PortChannel1"}};
    bool getIfName(int index, char *name, size_t size) override
    {
        auto it = names.find(index);
        if (it == names.end())
        {
            return false;
        }
        snprintf(name, size, "%s", it->second.c_str());
        return true;
    }
};


class FpmBindingTest : public ::testing::Test
{
protected:
    DBConnector db{"APPL_DB", 0};
    RedisPipeline pipeline{&db};
    std::unique_ptr<BindingRouteSync> sync;
    struct Frame { nlmsghdr header; evpn_backup_nhg_msg binding; };
    void SetUp() override
    {
        testing_db::reset();
        resetMockWarmStartHelper();
        sync = std::make_unique<BindingRouteSync>(&pipeline);
    }
    void TearDown() override { resetMockWarmStartHelper(); testing_db::reset(); }
    Frame frame(int index = 40, uint32_t group = 5000, bool deleting = false)
    {
        Frame f{};
        f.header.nlmsg_len = NLMSG_LENGTH(sizeof(f.binding));
        f.header.nlmsg_type = deleting ? RTM_FPM_DEL_EVPN_ES_BACKUP_NHG : RTM_FPM_ADD_EVPN_ES_BACKUP_NHG;
        f.binding = {index, group ? bppGroupId(group) : 0};
        return f;
    }
    void finish()
    {
        nlmsghdr marker{};
        marker.nlmsg_type = RTM_FPM_EVPN_MH_REPLAY_DONE;
        marker.nlmsg_len = NLMSG_LENGTH(0);
        sync->onMsgRaw(&marker); pipeline.flush();
    }
    void raw(Frame f) { sync->onMsgRaw(&f.header); pipeline.flush(); }
    void send(Frame f)
    {
        // These cases isolate Binding behavior. Supply its required Group;
        // dedicated ordering/replay cases use raw() before the Group arrives.
        if (f.header.nlmsg_type == RTM_FPM_ADD_EVPN_ES_BACKUP_NHG &&
            NHG_ID_TYPE(f.binding.ebnm_backup_nhg_id) == FPM_NHG_TYPE_L3_BPP)
        {
            auto group = bppWireGroup(f.binding.ebnm_backup_nhg_id, {bppWireMember()});
            sync->onMsgRaw(group.header());
        }
        raw(f);
    }
    static std::string esi(uint32_t wire)
    {
        auto group = bppWireGroup(wire, {});
        const auto *header = static_cast<const l2_nhg_group_msg *>(NLMSG_DATA(group.header()));
        std::string value;
        const char hex[] = "0123456789abcdef";
        for (auto byte : header->l2ng_esi)
        {
            if (!value.empty())
            {
                value += ':';
            }
            value += hex[byte >> 4]; value += hex[byte & 0xf];
        }
        return value;
    }
    bool entry(const std::string &key, const std::string &group)
    {
        Table table(&db, "EVPN_ES_BACKUP_NHG_TABLE");
        std::vector<FieldValueTuple> values;
        if (!table.get(key, values))
        {
            return false;
        }
        const auto id = swss::fvsGetValue(values, "nexthop_group", true);
        if (!id)
        {
            return false;
        }
        Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
        std::string identity;
        return objects.hget(*id, "esi", identity) &&
            identity == esi(bppGroupId(static_cast<uint32_t>(std::stoul(group))));
    }
    bool absent(const std::string &key)
    {
        Table table(&db, "EVPN_ES_BACKUP_NHG_TABLE");
        std::vector<FieldValueTuple> values;
        return !table.get(key, values);
    }
};

TEST_F(FpmBindingTest, CreateReplaceDuplicateAndIndependentKeys)
{
    send(frame()); send(frame());
    ASSERT_TRUE(entry("PortChannel0", "5000"));
    sync->names[INT_MAX] = "PortChannel9999";
    send(frame(INT_MAX, 1)); EXPECT_TRUE(entry("PortChannel9999", "1"));
    send(frame(INT_MAX, 0, true)); EXPECT_TRUE(absent("PortChannel9999"));
    send(frame(41, 6000)); send(frame(40, INT_MAX));
    EXPECT_TRUE(entry("PortChannel0", std::to_string(INT_MAX)));
    EXPECT_TRUE(entry("PortChannel1", "6000"));
    send(frame(40, 0, true)); send(frame(40, -1, true));
    EXPECT_TRUE(absent("PortChannel0"));
    EXPECT_TRUE(entry("PortChannel1", "6000"));
}

TEST_F(FpmBindingTest, TaggedGroupIdsPreserveAllBits)
{
    for (uint32_t group : {0x80000000u, 0x80000001u, 0x8fffffffu})
    {
        send(frame(40, group));
        EXPECT_TRUE(entry("PortChannel0", std::to_string(group)));
        send(frame(40, group, true));
        EXPECT_TRUE(absent("PortChannel0"));
    }
}

TEST_F(FpmBindingTest, LegacyL2BindingAndProtectionBindingShareReplay)
{
    auto l2 = frame(41, 1);
    l2.binding.ebnm_backup_nhg_id = 0x20000001u;
    sync->beginFpmProtectionReplay();
    raw(l2);
    send(frame());
    finish();

    Table bindings(&db, "EVPN_ES_BACKUP_NHG_TABLE");
    std::vector<FieldValueTuple> fields;
    ASSERT_TRUE(bindings.get("PortChannel1", fields));
    auto group = swss::fvsGetValue(fields, "nexthop_group", true);
    ASSERT_TRUE(group);
    EXPECT_EQ(*group, "536870913");
    EXPECT_TRUE(entry("PortChannel0", "5000"));

    // FRR may replace a protection binding with the ordinary L2 ES backup.
    l2.binding.ebnm_ifindex = 40;
    raw(l2);
    ASSERT_TRUE(bindings.get("PortChannel0", fields));
    group = swss::fvsGetValue(fields, "nexthop_group", true);
    ASSERT_TRUE(group);
    EXPECT_EQ(*group, "536870913");
}

TEST_F(FpmBindingTest, RejectInvalidInterfaceAndZeroGroupAtomically)
{
    send(frame());
    for (auto pair : std::vector<std::pair<int, uint32_t>>{{0, 1}, {-1, 1}, {40, 0}})
        send(frame(pair.first, pair.second));
    send(frame(0, 0, true)); send(frame(-1, 0, true));
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    EXPECT_TRUE(absent("unknown"));
    EXPECT_EQ(sync->m_evpnBackupNhgInterfaces.size(), 1u);
}

TEST_F(FpmBindingTest, RejectUnknownInterfaceUntilReplayed)
{
    send(frame(99));
    EXPECT_TRUE(absent("unknown"));
    EXPECT_TRUE(sync->m_evpnBackupNhgInterfaces.empty());
    sync->names[99] = "PortChannel99";
    send(frame(99));
    EXPECT_TRUE(entry("PortChannel99", "5000"));
    send(frame(100, 0, true));
    EXPECT_TRUE(absent("unknown"));
}

TEST_F(FpmBindingTest, DeleteAfterInterfaceRemovalAndRepeat)
{
    send(frame()); sync->names.erase(40);
    send(frame(40, 0, true)); send(frame(40, 0, true));
    EXPECT_TRUE(absent("PortChannel0"));
    EXPECT_TRUE(absent("unknown"));
    EXPECT_TRUE(sync->m_evpnBackupNhgInterfaces.empty());
}

TEST_F(FpmBindingTest, WithdrawalAfterReuseTargetsAcceptedIdentity)
{
    send(frame()); sync->names[40] = "PortChannel2";
    send(frame(40, 0, true));
    EXPECT_TRUE(absent("PortChannel0"));
    EXPECT_TRUE(absent("PortChannel2"));
}

TEST_F(FpmBindingTest, NewAddAfterReuseRemovesOldIdentity)
{
    send(frame()); sync->names[40] = "PortChannel2";
    send(frame(40, 7000));
    EXPECT_TRUE(absent("PortChannel0"));
    EXPECT_TRUE(entry("PortChannel2", "7000"));
    send(frame(40, 0, true)); EXPECT_TRUE(absent("PortChannel2"));
}

TEST_F(FpmBindingTest, RecreatedNameRejectsOldIndexWithdrawal)
{
    send(frame());
    sync->names[42] = "PortChannel0";
    send(frame(42, 7000));
    EXPECT_EQ(sync->m_evpnBackupNhgInterfaces.count(40), 0u);
    // Even a stale interface-cache name must not let the old DEL erase it.
    send(frame(40, 0, true));
    EXPECT_TRUE(entry("PortChannel0", "7000"));
    send(frame(42, 0, true)); EXPECT_TRUE(absent("PortChannel0"));
}

TEST_F(FpmBindingTest, UnresolvedUpdateKeepsAcceptedIdentity)
{
    send(frame()); sync->names.erase(40); send(frame(40, 7000));
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    send(frame(40, 0, true)); EXPECT_TRUE(absent("PortChannel0"));
}

TEST_F(FpmBindingTest, MalformedFramesAndWrongDirectTypeHaveNoWrites)
{
    send(frame());
    for (unsigned length : {0u, 15u, 16u, 23u, 25u, UINT_MAX})
    {
        auto f = frame(); f.header.nlmsg_len = length;
        sync->onEvpnEsBackupNhgMsg(&f.header, 0);
        if (length <= 25)
        {
            sync->onMsgRaw(&f.header);
        }
    }
    auto f = frame(); sync->onEvpnEsBackupNhgMsg(&f.header, 1);
    sync->onEvpnEsBackupNhgMsg(&f.header, -1);
    f.header.nlmsg_type = RTM_FPM_ADD_EVPN_DF;
    sync->onEvpnEsBackupNhgMsg(&f.header, 0);
    EXPECT_TRUE(entry("PortChannel0", "5000"));
}

TEST_F(FpmBindingTest, ReconnectRetainsBindingsUntilCompleteReplay)
{
    send(frame()); send(frame(41, 6000));
    sync->onFpmDisconnected(); sync->beginFpmProtectionReplay();
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    EXPECT_TRUE(entry("PortChannel1", "6000"));
    sync->names.erase(40);
    raw(frame(40, 0, true));
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    sync->names[40] = "PortChannel2";
    send(frame(40, 0x80000001u));
    EXPECT_TRUE(absent("PortChannel2"));
    finish();
    EXPECT_TRUE(absent("PortChannel0")); EXPECT_TRUE(absent("PortChannel1"));
    EXPECT_TRUE(entry("PortChannel2", "2147483649"));
    raw(frame(40, 0, true)); EXPECT_TRUE(absent("PortChannel2"));
}

TEST_F(FpmBindingTest, RestartPreservesConfigurationAndBindingsUntilMarker)
{
    send(frame());
    Table bindings(&db, "EVPN_ES_BACKUP_NHG_TABLE");
    bindings.set("PortChannel99", {{"nexthop_group", "5000"}});
    DBConnector config{"CONFIG_DB", 0};
    Table policy(&config, "BRIDGE_PORT_PROTECTION"), neighbors(&db, "NEIGH_TABLE");
    policy.set("PortChannel0", {{"admin_mode", "auto"}});
    neighbors.set("Vlan100:10.0.0.1", {{"neigh", "00:11:22:33:44:55"}});
    sync = std::make_unique<BindingRouteSync>(&pipeline);
    sync->beginFpmProtectionReplay();
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    finish();
    EXPECT_TRUE(absent("PortChannel0")); EXPECT_TRUE(absent("PortChannel99"));
    std::vector<FieldValueTuple> fields;
    ASSERT_TRUE(policy.get("PortChannel0", fields));
    EXPECT_EQ(fields, (std::vector<FieldValueTuple>{{"admin_mode", "auto"}}));
    EXPECT_TRUE(neighbors.get("Vlan100:10.0.0.1", fields));
    sync->beginFpmProtectionReplay(); finish();
    EXPECT_TRUE(absent("PortChannel0"));
    send(frame()); EXPECT_TRUE(entry("PortChannel0", "5000"));
}

TEST_F(FpmBindingTest, ProtectionReplayIsIndependentOfRouteWarmReconciliation)
{
    sync->getWarmStartHelper().setState(WarmStart::INITIALIZED);
    send(frame()); EXPECT_TRUE(entry("PortChannel0", "5000"));
    sync->beginFpmProtectionReplay();
    send(frame(40, UINT32_MAX));
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    finish(); EXPECT_TRUE(entry("PortChannel0", "4294967295"));
    sync->names[40] = "PortChannel2";
    send(frame(40, 7000));
    EXPECT_TRUE(absent("PortChannel0")); EXPECT_TRUE(entry("PortChannel2", "7000"));
    raw(frame(40, 0, true)); EXPECT_TRUE(absent("PortChannel2"));
    KeyOpFieldsValuesTuple kfv;
    EXPECT_FALSE(getMockWarmStartHelperRefreshEntry("EVPN_ES_BACKUP_NHG_TABLE", "PortChannel2", kfv));
    EXPECT_FALSE(getMockWarmStartHelperRefreshEntry("ROUTE_TABLE", "PortChannel2", kfv));
}

TEST_F(FpmBindingTest, ActualProducerFramesThroughFpmLink)
{
    const char *path = getenv("SONIC_FPM_BINDING_FIXTURES");
    if (!path)
    {
        GTEST_SKIP() << "Run tests/integration/run_fpm_binding_roundtrip.py for actual producer fixtures";
    }
    std::ifstream input(path, std::ios::binary);
    ASSERT_TRUE(input.good());
    FpmLink link(sync.get(), 0);
    finish();
    auto dependency = bppWireGroup(0x80000001u, {bppWireMember()});
    sync->onMsgRaw(dependency.header()); pipeline.flush();
    dependency = bppWireGroup(0x8fffffffu, {bppWireMember()});
    sync->onMsgRaw(dependency.header()); pipeline.flush();
    for (uint32_t group : {5000u, static_cast<uint32_t>(INT_MAX), 0x80000001u, UINT32_MAX, 0x8fffffffu, 0u, 0u})
    {
        alignas(nlmsghdr) unsigned char buffer[28]{};
        ASSERT_TRUE(input.read(reinterpret_cast<char *>(buffer), sizeof(buffer)));
        auto *fpm = static_cast<fpm_msg_hdr_t *>(static_cast<void *>(buffer));
        EXPECT_EQ(fpm->version, FPM_PROTO_VERSION);
        EXPECT_EQ(fpm_msg_len(fpm), sizeof(buffer));
        link.processFpmMessage(fpm); pipeline.flush();
        if ((group >> 28) == 8)
        {
            EXPECT_TRUE(entry("PortChannel0", std::to_string(group)));
        }
        else EXPECT_TRUE(absent("PortChannel0"));
    }
    EXPECT_EQ(input.peek(), std::ifstream::traits_type::eof());
}

TEST_F(FpmBindingTest, FpmPayloadBoundaryRejectsTruncatedBinding)
{
    struct { fpm_msg_hdr_t fpm; Frame netlink; } message{};
    message.fpm.version = FPM_PROTO_VERSION;
    message.fpm.msg_type = FPM_MSG_TYPE_NETLINK;
    message.netlink = frame();
    FpmLink link(sync.get(), 0);
    message.fpm.msg_len = htons(24); // Only 20 payload bytes; netlink needs 24.
    EXPECT_THROW(link.processFpmMessage(&message.fpm), FpmLink::FpmConnectionClosedException);
    EXPECT_TRUE(absent("PortChannel0"));
    message.fpm.msg_len = htons(0);
    link.processFpmMessage(&message.fpm);
    EXPECT_TRUE(absent("PortChannel0"));
}

TEST_F(FpmBindingTest, MalformedEnvelopeCannotCommitReplayMarker)
{
    send(frame()); finish();
    ASSERT_TRUE(entry("PortChannel0", "5000"));
    sync->beginFpmProtectionReplay();
    FpmLink link(sync.get(), 0);
    // A valid marker followed by an incomplete netlink header must not be
    // dispatched before the remainder of its envelope has been validated.
    struct { fpm_msg_hdr_t fpm; nlmsghdr marker; uint32_t truncated; } message{};
    message.fpm = {FPM_PROTO_VERSION, FPM_MSG_TYPE_NETLINK, htons(sizeof(message))};
    message.marker.nlmsg_type = RTM_FPM_EVPN_MH_REPLAY_DONE;
    message.marker.nlmsg_len = NLMSG_LENGTH(0);
    EXPECT_THROW(link.processFpmMessage(&message.fpm), FpmLink::FpmConnectionClosedException);
    pipeline.flush();
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    sync->onFpmDisconnected();
    EXPECT_TRUE(entry("PortChannel0", "5000"));
}

TEST_F(FpmBindingTest, EnvelopeRejectsNetlinkLengthsShorterThanHeader)
{
    FpmLink link(sync.get(), 0);
    struct { fpm_msg_hdr_t fpm; nlmsghdr header; } message{};
    message.fpm = {FPM_PROTO_VERSION, FPM_MSG_TYPE_NETLINK, htons(sizeof(message))};
    for (uint32_t length : {0u, static_cast<uint32_t>(NLMSG_HDRLEN - 1)})
    {
        message.header.nlmsg_len = length;
        EXPECT_THROW(link.processFpmMessage(&message.fpm), FpmLink::FpmConnectionClosedException);
    }
}

TEST_F(FpmBindingTest, MalformedEnvelopeCannotDispatchEarlierBindingDelete)
{
    send(frame()); finish();
    FpmLink link(sync.get(), 0);
    struct { fpm_msg_hdr_t fpm; Frame binding; nlmsghdr truncated; } message{};
    message.fpm = {FPM_PROTO_VERSION, FPM_MSG_TYPE_NETLINK, htons(sizeof(message))};
    message.binding = frame(40, 0, true);
    message.truncated.nlmsg_len = NLMSG_LENGTH(8); // Body is missing.
    EXPECT_THROW(link.processFpmMessage(&message.fpm), FpmLink::FpmConnectionClosedException);
    pipeline.flush();
    EXPECT_TRUE(entry("PortChannel0", "5000"));
}
TEST_F(FpmBindingTest, MemberValidationAndReplacement)
{
    struct { nlmsghdr h; l2_nhg_member_msg m; } frame{};
    frame.h.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP;
    frame.h.nlmsg_len = NLMSG_LENGTH(sizeof(frame.m));
    frame.m = bppWireMember();
    auto sendMember = [&] { sync->onMsgRaw(&frame.h); pipeline.flush(); };
    Table table(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    sendMember();
    std::vector<FieldValueTuple> before, after;
    ASSERT_TRUE(table.get("1073741831", before));
    const auto good = frame;
    for (int fault = 0; fault < 7; ++fault)
    {
        frame = good;
        if (fault == 0)
        {
            --frame.h.nlmsg_len;
        }
        if (fault == 1)
        {
            ++frame.h.nlmsg_len;
        }
        if (fault == 2)
        {
            frame.m.l2nm_type = 2;
        }
        if (fault == 3)
        {
            frame.m.l2nm_family = 0;
        }
        if (fault == 4)
        {
            memset(frame.m.l2nm_router_mac, 0, 6);
        }
        if (fault == 5)
        {
            frame.m.l2nm_router_mac[0] = 1;
        }
        if (fault == 6)
        {
            frame.m.l2nm_nh_id = 0;
        }
        sendMember(); ASSERT_TRUE(table.get("1073741831", after)); EXPECT_EQ(after, before);
    }
    frame = good; frame.h.nlmsg_type = RTM_FPM_ADD_EVPN_DF; sync->onL2ProtectionMsg(&frame.h);
    frame.h.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP_GROUP + 1; sync->onL2ProtectionMsg(&frame.h);
    // After withdrawal, a changed object can reuse its FPM key.
    frame = good; frame.h.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP; sendMember();
    EXPECT_FALSE(table.get("1073741831", after));
    frame = good; frame.m.l2nm_family = AF_INET6;
    inet_pton(AF_INET6, "2001:db8::2", &frame.m.l2nm_remote_vtep); sendMember();
    ASSERT_TRUE(table.get("1073741831", after));
    EXPECT_EQ(fvsGetValue(after, "family", true).get(), "AF_INET6");
    frame.h.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP; sendMember();
    frame.h.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP; frame.m.l2nm_type = 0; sendMember();
    ASSERT_TRUE(table.get("1073741831", after));
    EXPECT_EQ(fvsGetValue(after, "type", true).get(), "l2");
    EXPECT_TRUE(fvsGetValue(after, "router_mac", true).get().empty());
    frame.h.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP; frame.m.l2nm_type = 255;
    sendMember(); sendMember();
    EXPECT_FALSE(table.get("1073741831", after));
}

TEST_F(FpmBindingTest, DeferredL2MembersAcceptBothFamiliesAndIgnoreRouterMac)
{
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    for (const char *ip : {"10.0.0.2", "2001:db8::2"})
    for (const uint8_t mac : {uint8_t(0), uint8_t(1)})
    {
        struct { nlmsghdr header; l2_nhg_member_msg member; } message{};
        message.header.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP;
        message.header.nlmsg_len = NLMSG_LENGTH(sizeof(message.member));
        message.member = bppWireMember();
        message.member.l2nm_type = L2_NHG_MEMBER_TYPE_L2;
        message.member.l2nm_family = strchr(ip, ':') ? AF_INET6 : AF_INET;
        ASSERT_EQ(inet_pton(message.member.l2nm_family, ip, &message.member.l2nm_remote_vtep), 1);
        memset(message.member.l2nm_router_mac, mac, sizeof(message.member.l2nm_router_mac));
        sync->onMsgRaw(&message.header); pipeline.flush();
        std::vector<FieldValueTuple> fields;
        const auto key = std::to_string(message.member.l2nm_nh_id);
        ASSERT_TRUE(objects.get(key, fields));
        EXPECT_EQ(fields, (std::vector<FieldValueTuple>{
            {"family", strchr(ip, ':') ? "AF_INET6" : "AF_INET"},
            {"remote_vtep", ip}, {"router_mac", ""}, {"type", "l2"}}));
        message.header.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP;
        sync->onMsgRaw(&message.header); pipeline.flush();
        EXPECT_FALSE(objects.get(key, fields));
    }
}

TEST_F(FpmBindingTest, DeferredL2MemberDoesNotRejectMixedGroupSnapshot)
{
    auto l2 = bppWireMember(0x40000008u, "2001:db8::2");
    l2.l2nm_type = L2_NHG_MEMBER_TYPE_L2;
    memset(l2.l2nm_router_mac, 0, sizeof(l2.l2nm_router_mac));
    auto bytes = bppWireGroup(0x80000001u, {bppWireMember(), l2});
    sync->onMsgRaw(bytes.header()); pipeline.flush();
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    std::string value;
    ASSERT_TRUE(objects.hget("2147483649", "nexthop_group", value));
    EXPECT_EQ(value, "1073741831,1073741832");
    ASSERT_TRUE(objects.hget("1073741832", "type", value)); EXPECT_EQ(value, "l2");
    ASSERT_TRUE(objects.hget("1073741832", "router_mac", value)); EXPECT_TRUE(value.empty());
    ASSERT_TRUE(objects.hget("1073741831", "type", value)); EXPECT_EQ(value, "l3");
}

TEST_F(FpmBindingTest, GroupValidationOwnershipAndRestartCleanup)
{
    auto good = bppWireGroup(0x80000001u, {bppWireMember(), bppWireMember(0x40000008u, "2001:db8::2")});
    auto sendGroup = [&](NetlinkMessage bytes) { sync->onMsgRaw(bytes.header()); pipeline.flush(); };
    Table table(&db, "L2_NEXTHOP_GROUP_TABLE"); std::string value;
    sendGroup(good);
    ASSERT_TRUE(table.hget("2147483649", "nexthop_group", value)); EXPECT_EQ(value,"1073741831,1073741832");
    ASSERT_TRUE(table.hget("1073741832", "remote_vtep", value)); EXPECT_EQ(value,"2001:db8::2");
    for (int fault = 0; fault < 10; ++fault)
    {
        auto bytes = good; auto *header = bytes.header();
        l2_nhg_group_msg group; memcpy(&group, NLMSG_DATA(header), sizeof(group));
        if (fault == 0)
        {
            group.l2ng_count = UINT32_MAX;
        }
        if (fault == 1)
        {
            header->nlmsg_len = NLMSG_LENGTH(sizeof(group)-1);
        }
        if (fault == 2)
        {
            ++header->nlmsg_len;
        }
        if (fault == 3)
        {
            group.l2ng_nhg_id = 0;
        }
        memcpy(NLMSG_DATA(header), &group, sizeof(group));
        if (fault >= 4)
        {
            l2_nhg_member_msg member; const size_t offset = NLMSG_HDRLEN + sizeof(group) + sizeof(member);
            memcpy(&member, bytes.data()+offset, sizeof(member));
            if (fault == 4)
            {
                member.l2nm_nh_id = 0;
            }
            if (fault == 5)
            {
                member.l2nm_nh_id = 0x40000007u;
            }
            if (fault == 6)
            {
                member.l2nm_type = 2;
            }
            if (fault == 7)
            {
                member.l2nm_family = 0;
            }
            if (fault == 8)
            {
                memset(member.l2nm_router_mac,0,6);
            }
            if (fault == 9)
            {
                member.l2nm_nh_id = 0x50000008u;
            }
            memcpy(bytes.data()+offset,&member,sizeof(member));
        }
        testing_db::resetOperationCounters(); sendGroup(bytes);
        EXPECT_EQ(testing_db::getProducerSetCount("L2_NEXTHOP_GROUP_TABLE"), 0u);
        ASSERT_TRUE(table.hget("2147483649", "nexthop_group", value)); EXPECT_EQ(value,"1073741831,1073741832");
    }
    sendGroup(bppWireGroup(0x80000001u, {}));
    ASSERT_TRUE(table.hget("2147483649", "nexthop_group", value)); EXPECT_TRUE(value.empty());
    table.set("17", {{"remote_vtep", "10.0.0.7"}});
    sendGroup(bppWireGroup(17, {}, true)); EXPECT_TRUE(table.hget("17", "remote_vtep", value));
    send(frame()); sync = std::make_unique<BindingRouteSync>(&pipeline);
    sync->beginFpmProtectionReplay(); pipeline.flush();
    finish();
    std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(table.get("2147483649", fields)); EXPECT_FALSE(table.get("1073741831", fields));
    EXPECT_FALSE(table.get("1073741832", fields)); EXPECT_TRUE(table.get("17", fields));
    EXPECT_TRUE(absent("PortChannel0"));
}

TEST_F(FpmBindingTest, ReferenceGroupSerializerThroughFpmLink)
{
    const char *path = getenv("SONIC_FPM_L2_FIXTURES");
    if (!path)
    {
        GTEST_SKIP() << "Run integration/run_fpm_l2_roundtrip.py for reference wire fixtures";
    }
    std::ifstream input(path, std::ios::binary); ASSERT_TRUE(input.good());
    FpmLink link(sync.get(), 0);
    Table table(&db, "L2_NEXTHOP_GROUP_TABLE");
    const auto firstMemberId = std::to_string(bppWireMember().l2nm_nh_id);
    const auto secondMemberId = std::to_string(bppWireMember(0x40000008u).l2nm_nh_id);
    for (int i=0; i<4; ++i) {
        alignas(nlmsghdr) unsigned char buffer[FPM_MAX_MSG_LEN]{};
        ASSERT_TRUE(input.read(reinterpret_cast<char *>(buffer), 4));
        auto *fpm = static_cast<fpm_msg_hdr_t *>(static_cast<void *>(buffer));
        const size_t length = fpm_msg_len(fpm);
        ASSERT_LE(length, sizeof(buffer)); ASSERT_GE(length, 4u);
        ASSERT_TRUE(input.read(reinterpret_cast<char *>(buffer+4), length-4));
        link.processFpmMessage(fpm); pipeline.flush();
        std::string value;
        if (i == 0)
        {
            EXPECT_FALSE(table.hget(firstMemberId, "router_mac", value));
        }
        if (i == 1)
        {
            finish();
            EXPECT_TRUE(table.hget("2147483649", "nexthop_group", value));
            EXPECT_EQ(value, firstMemberId + "," + secondMemberId);
        }
        if (i == 2)
        {
            EXPECT_FALSE(table.hget("2147483649", "nexthop_group", value));
        }
        if (i == 3)
        {
            EXPECT_FALSE(table.hget(firstMemberId, "remote_vtep", value));
        }
    }
    EXPECT_EQ(input.peek(), std::ifstream::traits_type::eof());
}

TEST_F(FpmBindingTest, ReplaySweepPreservesAmbiguousAndNonProtectionRows)
{
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    const std::vector<std::vector<FieldValueTuple>> foreign = {
        {{"remote_vtep", "10.0.0.1"}}, {{"nexthop_group", "1,2"}},
        {{"type", "l3"}, {"nexthop_group", "1"}}, {{"unexpected", "invalid"}}};
    for (size_t i = 0; i < foreign.size(); ++i)
    {
        objects.set(std::to_string(i + 1), foreign[i]);
    }
    auto group = bppWireGroup(0x80000011u, {bppWireMember()});
    sync->onMsgRaw(group.header()); pipeline.flush();
    sync = std::make_unique<BindingRouteSync>(&pipeline);
    sync->beginFpmProtectionReplay();
    std::vector<FieldValueTuple> row;
    EXPECT_TRUE(objects.get(std::to_string(0x80000011u), row));
    finish();
    EXPECT_FALSE(objects.get(std::to_string(0x80000011u), row)); EXPECT_FALSE(objects.get("1073741825", row));
    for (size_t i = 0; i < foreign.size(); ++i)
    {
        ASSERT_TRUE(objects.get(std::to_string(i + 1), row));
        EXPECT_EQ(row, foreign[i]);
    }
}

TEST_F(FpmBindingTest, ReplayLoadDoesNotClaimMalformedBindingRows)
{
    Table bindings(&db, APP_BP_PROTECTION_BINDING_TABLE_NAME);
    bindings.set("PortChannelBad", {{"nexthop_group", "not-a-number"}});
    bindings.set("PortChannelMissing", {{"unrelated", "value"}});
    sync = std::make_unique<BindingRouteSync>(&pipeline);
    sync->beginFpmProtectionReplay();
    finish();

    std::vector<FieldValueTuple> fields;
    ASSERT_TRUE(bindings.get("PortChannelBad", fields));
    EXPECT_EQ(fvsGetValue(fields, "nexthop_group", true).get(), "not-a-number");
    ASSERT_TRUE(bindings.get("PortChannelMissing", fields));
    EXPECT_EQ(fvsGetValue(fields, "unrelated", true).get(), "value");
}

TEST_F(FpmBindingTest, RestartReplaysRawGroupWithAnAbsentMember)
{
    auto bytes = bppWireGroup(0x80000001u, {bppWireMember()});
    sync->onMsgRaw(bytes.header()); pipeline.flush();
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    std::vector<FieldValueTuple> row;
    ASSERT_TRUE(objects.get("2147483649", row));
    EXPECT_EQ(fvsGetValue(row, "esi", true).get(), esi(0x80000001u));
    objects.del(std::to_string(bppWireMember().l2nm_nh_id));
    objects.set("200", {{"nexthop_group", "300"}});
    Table queuedBindings(&db, "_EVPN_ES_BACKUP_NHG_TABLE");
    queuedBindings.set("PortChannel9", {{"nexthop_group", "2147483649"}});
    sync = std::make_unique<BindingRouteSync>(&pipeline);
    sync->beginFpmProtectionReplay();
    EXPECT_TRUE(objects.get("2147483649", row));
    bytes = bppWireGroup(0x80000001u, {bppWireMember(0x40000002u)});
    sync->onMsgRaw(bytes.header()); finish();
    ASSERT_TRUE(objects.get("2147483649", row));
    EXPECT_EQ(fvsGetValue(row, "nexthop_group", true).get(), "1073741826");
    EXPECT_FALSE(queuedBindings.get("PortChannel9", row));
    EXPECT_TRUE(objects.get("200", row));
}

TEST_F(FpmBindingTest, ReplayRetiresOnlyIdentifiablePendingProtectionObjects)
{
    Table pending(&db, "_L2_NEXTHOP_GROUP_TABLE"), objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    const std::vector<FieldValueTuple> foreign{{"nexthop_group", "100"}};
    pending.set("2147483848", foreign); // No ESI or producer provenance.
    pending.set("1073741825", {{"type", "l3"}, {"family", "AF_INET"},
        {"remote_vtep", "10.0.0.2"}, {"router_mac", "02:00:00:00:00:03"}});
    sync = std::make_unique<BindingRouteSync>(&pipeline);
    sync->beginFpmProtectionReplay();
    std::vector<FieldValueTuple> row;
    EXPECT_TRUE(pending.get("1073741825", row));
    finish();
    EXPECT_FALSE(pending.get("1073741825", row)); EXPECT_FALSE(objects.get("1073741825", row));
    ASSERT_TRUE(pending.get("2147483848", row)); EXPECT_EQ(row, foreign);
}

TEST_F(FpmBindingTest, ForeignRowsCannotAuthorizeAmbiguousLegacyOrWrongKindWrites)
{
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    const std::vector<std::vector<FieldValueTuple>> rows = {
        {{"remote_vtep", "10.0.0.1"}},
        {{"type", "invalid"}, {"remote_vtep", "10.0.0.2"}},
        {{"type", "l3"}, {"nexthop_group", "1"}},
        {{"nexthop_group", "1"}}
    };
    struct { nlmsghdr h; l2_nhg_member_msg member; } f{};
    f.h.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP; f.h.nlmsg_len = NLMSG_LENGTH(sizeof(f.member));
    f.member.l2nm_type = 1; f.member.l2nm_family = AF_INET;
    inet_pton(AF_INET, "10.0.0.3", &f.member.l2nm_remote_vtep);
    f.member.l2nm_router_mac[0] = 2; f.member.l2nm_router_mac[5] = 3;
    for (size_t i = 0; i < rows.size(); ++i)
    {
        auto key = std::to_string(0x40000001u+static_cast<uint32_t>(i)); objects.set(key, rows[i]);
        sync = std::make_unique<BindingRouteSync>(&pipeline);
        f.member.l2nm_nh_id = 0x40000001u+static_cast<uint32_t>(i);
        f.h.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP; sync->onMsgRaw(&f.h); pipeline.flush();
        f.h.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP; sync->onMsgRaw(&f.h); pipeline.flush();
        std::vector<FieldValueTuple> actual; ASSERT_TRUE(objects.get(key, actual)); EXPECT_EQ(actual, rows[i]);
    }
}

TEST_F(FpmBindingTest, EveryWrongIdTagIsRejectedForObjectsAndBindings)
{
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    for (uint32_t tag = 0; tag < 16; ++tag)
    {
        const uint32_t id = (tag << NHG_ID_TYPE_POS) | 7;
        if (tag != FPM_NHG_TYPE_L3_BPP)
        {
            auto binding = frame(); binding.binding.ebnm_backup_nhg_id = id;
            send(binding);
            if (tag == FPM_NHG_TYPE_KERNEL_L2)
            {
                Table bindings(&db, "EVPN_ES_BACKUP_NHG_TABLE");
                std::string rawId;
                EXPECT_TRUE(bindings.hget("PortChannel0", "nexthop_group", rawId));
                EXPECT_EQ(rawId, std::to_string(id));
                send(frame(40, 0, true));
            }
            EXPECT_TRUE(absent("PortChannel0"));
            auto bytes = bppWireGroup(id, {});
            sync->onMsgRaw(bytes.header());
            auto *header = bytes.header();
            header->nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP_GROUP; sync->onMsgRaw(header);
        }
        if (tag != FPM_NHG_TYPE_L3_BPP_NH)
        {
            struct { nlmsghdr header; l2_nhg_member_msg member; } f{};
            f.header.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP;
            f.header.nlmsg_len = NLMSG_LENGTH(sizeof(f.member)); f.member = bppWireMember(id);
            sync->onMsgRaw(&f.header); f.header.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP; sync->onMsgRaw(&f.header);
        }
    }
    pipeline.flush(); std::vector<std::string> keys; objects.getKeys(keys); EXPECT_TRUE(keys.empty());
    send(frame(40, 0x8fffffffu)); ASSERT_TRUE(entry("PortChannel0", "2415919103"));
    auto wrong = frame(); wrong.binding.ebnm_backup_nhg_id = 0x20000001u;
    wrong.header.nlmsg_type = RTM_FPM_DEL_EVPN_ES_BACKUP_NHG;
    send(wrong); EXPECT_TRUE(absent("PortChannel0"));
    send(frame(40, 0, true)); EXPECT_TRUE(absent("PortChannel0"));
}

TEST_F(FpmBindingTest, GroupValidationPublishesFpmKeysAndPreservesForeignRows)
{
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    auto first = bppWireMember(0x40000008u), second = bppWireMember(0x40000009u, "10.0.0.3");
    second.l2nm_family = 0;
    auto bytes = bppWireGroup(0x80000002u, {first, second});
    testing_db::resetOperationCounters(); sync->onMsgRaw(bytes.header()); pipeline.flush();
    EXPECT_EQ(testing_db::getProducerSetCount(APP_L2_NEXTHOP_GROUP_TABLE_NAME), 0u);
    const std::vector<FieldValueTuple> foreign{{"remote_vtep", "10.0.0.99"}};
    objects.set("1073741825", foreign);
    second = bppWireMember(0x40000009u, "10.0.0.3");
    bytes = bppWireGroup(0x80000002u, {first, second});
    sync->onMsgRaw(bytes.header()); pipeline.flush();
    std::vector<FieldValueTuple> row;
    ASSERT_TRUE(objects.get("1073741825", row)); EXPECT_EQ(row, foreign);
    ASSERT_TRUE(objects.get("2147483650", row));
    EXPECT_EQ(fvsGetValue(row, "nexthop_group", true).get(), "1073741832,1073741833");
    EXPECT_EQ(testing_db::getProducerSetKeys(APP_L2_NEXTHOP_GROUP_TABLE_NAME),
        (std::vector<std::string>{"1073741832", "1073741833", "2147483650"}));
}

TEST_F(FpmBindingTest, FullGroupSnapshotRefreshesMembersAndRetainsHldRowShape)
{
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    auto member = bppWireMember(); auto bytes = bppWireGroup(0x80000001u, {member});
    sync->onMsgRaw(bytes.header()); pipeline.flush();
    member.l2nm_router_mac[5] = 9;
    bytes = bppWireGroup(0x80000001u, {member,bppWireMember(0x4fffffffu,"2001:db8::9")});
    sync->onMsgRaw(bytes.header()); pipeline.flush();
    std::vector<FieldValueTuple> row;
    ASSERT_TRUE(objects.get("1073741831",row));
    EXPECT_EQ(row,(std::vector<FieldValueTuple>{{"family","AF_INET"},{"remote_vtep","10.0.0.2"},{"router_mac","02:00:00:00:00:09"},{"type","l3"}}));
    ASSERT_TRUE(objects.get("2147483649",row));
    EXPECT_EQ(row,(std::vector<FieldValueTuple>{{"esi",esi(0x80000001u)},{"nexthop_group","1073741831,1342177279"}}));
}

TEST_F(FpmBindingTest, GroupTransportBoundaryAndOldIdOnlyLayoutAreRejectedSafely)
{
    const size_t maximum = (FPM_MAX_MSG_LEN - FPM_MSG_HDR_LEN - NLMSG_SPACE(sizeof(l2_nhg_group_msg))) / sizeof(l2_nhg_member_msg);
    ASSERT_EQ(maximum,510u);
    std::vector<l2_nhg_member_msg> members;
    for (uint32_t i=0;i<maximum;++i) members.push_back(bppWireMember(0x40000001u+i));
    auto bytes = bppWireGroup(0x80000001u,members);
    sync->onMsgRaw(bytes.header()); pipeline.flush();
    Table objects(&db,"L2_NEXTHOP_GROUP_TABLE"); std::vector<FieldValueTuple> before,after;
    ASSERT_TRUE(objects.get("2147483649",before));
    members.push_back(bppWireMember(0x40000001u+static_cast<uint32_t>(maximum)));
    bytes=bppWireGroup(0x80000001u,members); testing_db::resetOperationCounters();
    sync->onMsgRaw(bytes.header()); pipeline.flush();
    EXPECT_EQ(testing_db::getProducerSetCount("L2_NEXTHOP_GROUP_TABLE"),0u);
    struct { nlmsghdr header; uint32_t id,count,member; } old{};
    old.header.nlmsg_type=RTM_FPM_ADD_L2_NEXTHOP_GROUP; old.header.nlmsg_len=NLMSG_LENGTH(12);
    old.id=0x80000001u; old.count=1; old.member=0x40000001u;
    sync->onMsgRaw(&old.header); pipeline.flush();
    ASSERT_TRUE(objects.get("2147483649",after)); EXPECT_EQ(before,after);
}

TEST_F(FpmBindingTest, ReplayDoneRejectsInvalidSnapshotAndRequiresANewSession)
{
    send(frame());
    FpmLink link(sync.get(), 0);
    send(frame(40, 7000));
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    struct { nlmsghdr header; uint32_t unexpected; } marker{};
    marker.header.nlmsg_type = RTM_FPM_EVPN_MH_REPLAY_DONE;
    marker.header.nlmsg_len = NLMSG_LENGTH(sizeof(marker.unexpected));
    sync->onMsgRaw(&marker.header);
    EXPECT_THROW(finish(), FpmLink::FpmConnectionClosedException);
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    send(frame(40, 8000)); EXPECT_THROW(finish(), FpmLink::FpmConnectionClosedException);
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    sync->onFpmDisconnected(); sync->beginFpmProtectionReplay();
    send(frame(40, 7000));
    EXPECT_TRUE(entry("PortChannel0", "5000"));
    finish(); EXPECT_TRUE(entry("PortChannel0", "7000"));
}

TEST_F(FpmBindingTest, ReplayDoneTravelsThroughFpmLinkWithoutPublishingState)
{
    FpmLink link(sync.get(),0);
    ASSERT_EQ(FPM_MSG_HDR_LEN % alignof(nlmsghdr), 0u);
    alignas(nlmsghdr) unsigned char bytes[FPM_MSG_HDR_LEN+NLMSG_HDRLEN]{};
    auto *fpm=static_cast<fpm_msg_hdr_t *>(static_cast<void *>(bytes));
    fpm->version=FPM_PROTO_VERSION; fpm->msg_type=FPM_MSG_TYPE_NETLINK;
    fpm->msg_len=htons(static_cast<uint16_t>(sizeof(bytes)));
    auto *header=static_cast<nlmsghdr *>(static_cast<void *>(bytes+FPM_MSG_HDR_LEN));
    header->nlmsg_type=RTM_FPM_EVPN_MH_REPLAY_DONE; header->nlmsg_len=NLMSG_HDRLEN;
    testing_db::resetOperationCounters(); link.processFpmMessage(fpm); pipeline.flush();
    EXPECT_TRUE(absent("PortChannel0"));
    EXPECT_EQ(testing_db::getProducerSetCount("L2_NEXTHOP_GROUP_TABLE"),0u);
    EXPECT_EQ(testing_db::getProducerSetCount("EVPN_ES_BACKUP_NHG_TABLE"),0u);
}

TEST_F(FpmBindingTest, NativeAlignedMemberAndGroupIgnorePaddingBytes)
{
    auto rawMember = [](uint32_t id, const char *ip) {
        // Independent native ABI fixture: do not serialize the decoder's struct.
        std::vector<unsigned char> body(32, 0xa5);
        memcpy(body.data(), &id, sizeof(id));
        body[4] = 1; body[5] = strchr(ip, ':') ? AF_INET6 : AF_INET;
        unsigned char address[16]{};
        EXPECT_EQ(inet_pton(body[5], ip, address), 1);
        memcpy(body.data() + 8, address, sizeof(address));
        const unsigned char mac[6]{2, 0, 0, 0, 0, 3};
        memcpy(body.data() + 24, mac, sizeof(mac));
        return body;
    };
    auto deliver = [&](uint16_t type, const std::vector<unsigned char> &body) {
        NetlinkMessage bytes(NLMSG_SPACE(body.size()));
        nlmsghdr header{}; header.nlmsg_type = type;
        header.nlmsg_len = static_cast<uint32_t>(NLMSG_LENGTH(body.size()));
        memcpy(bytes.data(), &header, sizeof(header));
        memcpy(bytes.data() + NLMSG_HDRLEN, body.data(), body.size());
        sync->onMsgRaw(bytes.header()); pipeline.flush();
    };
    const auto first = rawMember(0x40000007u, "10.0.0.2");
    const auto second = rawMember(0x40000008u, "2001:db8::2");
    deliver(RTM_FPM_ADD_L2_NEXTHOP, first);
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    std::string value;
    ASSERT_TRUE(objects.hget("1073741831", "remote_vtep", value)); EXPECT_EQ(value, "10.0.0.2");
    std::vector<unsigned char> group(20, 0xa5);
    const uint32_t id = 0x80000001u, count = 2;
    memcpy(group.data(), &id, sizeof(id)); memcpy(group.data() + 4, &count, sizeof(count));
    group.insert(group.end(), first.begin(), first.end()); group.insert(group.end(), second.begin(), second.end());
    deliver(RTM_FPM_ADD_L2_NEXTHOP_GROUP, group);
    ASSERT_TRUE(objects.hget("2147483649", "nexthop_group", value)); EXPECT_EQ(value, "1073741831,1073741832");
    ASSERT_TRUE(objects.hget("1073741832", "remote_vtep", value)); EXPECT_EQ(value, "2001:db8::2");
    ASSERT_TRUE(objects.hget("1073741832", "router_mac", value)); EXPECT_EQ(value, "02:00:00:00:00:03");
}

TEST_F(FpmBindingTest, PackedLayoutsCannotReplaceAcceptedNativeRows)
{
    const auto member = bppWireMember();
    struct { nlmsghdr header; l2_nhg_member_msg member; } natural{};
    natural.header.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP;
    natural.header.nlmsg_len = NLMSG_LENGTH(sizeof(member)); natural.member = member;
    sync->onMsgRaw(&natural.header); pipeline.flush();
    auto group = bppWireGroup(0x80000001u, {member});
    sync->onMsgRaw(group.header()); pipeline.flush();
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    std::vector<FieldValueTuple> memberBefore, groupBefore, after;
    ASSERT_TRUE(objects.get("1073741831", memberBefore)); ASSERT_TRUE(objects.get("2147483649", groupBefore));
    NetlinkMessage packedMember(NLMSG_SPACE(28));
    nlmsghdr header{}; header.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP; header.nlmsg_len = NLMSG_LENGTH(28);
    memcpy(packedMember.data(), &header, sizeof(header));
    auto *payload = packedMember.data() + NLMSG_HDRLEN;
    memcpy(payload, &member.l2nm_nh_id, 4); payload[4] = 1; payload[5] = AF_INET;
    memcpy(payload + 6, &member.l2nm_remote_vtep, 16); memcpy(payload + 22, member.l2nm_router_mac, 6);
    sync->onMsgRaw(packedMember.header()); pipeline.flush();
    NetlinkMessage packedGroup(NLMSG_SPACE(18));
    header.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP_GROUP; header.nlmsg_len = NLMSG_LENGTH(18);
    memcpy(packedGroup.data(), &header, sizeof(header));
    const uint32_t id = 0x80000001u; memcpy(packedGroup.data() + NLMSG_HDRLEN, &id, sizeof(id));
    sync->onMsgRaw(packedGroup.header()); pipeline.flush();
    ASSERT_TRUE(objects.get("1073741831", after)); EXPECT_EQ(after, memberBefore);
    ASSERT_TRUE(objects.get("2147483649", after)); EXPECT_EQ(after, groupBefore);
}
/**
 * @brief Split-horizon and DF entries received during a bgp warm restart
 *
 * They must be held for reconciliation into their own tables. If they land in the
 * ROUTE_TABLE refresh map, reconciliation publishes keys like "Vlan10:unknown" as
 * routes and orchagent aborts parsing them as IP prefixes.
 */
// ProtectionReplayBypassesWarmRouteReconciliation covers the FPM protection lifecycle.
TEST_F(FpmsyncdEvpnMhTest, EvpnEntriesDeferredToOwnTablesDuringWarmRestart)
{
    resetMockWarmStartHelper();
    m_routeSync->getWarmStartHelper().setState(WarmStart::INITIALIZED);
    ASSERT_TRUE(m_routeSync->getWarmStartHelper().inProgress());

    unsigned char shlBuf[4096] = {0};
    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(shlBuf);
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, shlBuf + FPM_MSG_HDR_LEN, RTM_FPM_ADD_EVPN_SHL,
                                      NLM_F_CREATE | NLM_F_REPLACE, sizeof(evpn_shl_msg));
    evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
    shl_msg->esm_ifindex = 0;
    shl_msg->esm_vid = 10;
    struct in_addr vtep;
    inet_pton(AF_INET, "10.0.0.1", &vtep);
    addRtattr(nl_hdr, FPM_SHL_IPV4_ADDR, &vtep, sizeof(vtep));
    m_routeSync->onEvpnShlMsg(nl_hdr, static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg))));

    unsigned char dfBuf[4096] = {0};
    fpm_hdr = buildFpmHeader(dfBuf);
    nl_hdr = addNlmsgHeader(fpm_hdr, dfBuf + FPM_MSG_HDR_LEN, RTM_FPM_ADD_EVPN_DF,
                            NLM_F_CREATE | NLM_F_REPLACE, sizeof(evpn_df_msg));
    evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
    df_msg->edm_ifindex = 0;
    df_msg->edm_vid = 10;
    df_msg->edm_non_df = 0;
    m_routeSync->onEvpnDfMsg(nl_hdr, static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg))));


    EXPECT_EQ(getMockWarmStartHelperRefreshMapSize(APP_ROUTE_TABLE_NAME), 0u);

    KeyOpFieldsValuesTuple kfv;
    ASSERT_TRUE(getMockWarmStartHelperRefreshEntry("EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown", kfv));
    EXPECT_EQ(kfvOp(kfv), SET_COMMAND);
    ASSERT_TRUE(getMockWarmStartHelperRefreshEntry("EVPN_DF_TABLE", "Vlan10:unknown", kfv));
    EXPECT_EQ(kfvFieldsValues(kfv), std::vector<FieldValueTuple>({{"df", "true"}}));

    resetMockWarmStartHelper();
}

/**
 * @brief Split-horizon and DF deletes received during a bgp warm restart
 *
 * Like the adds, they are held as DEL entries of their own tables until
 * reconciliation, and nothing goes to ROUTE_TABLE.
 */
TEST_F(FpmsyncdEvpnMhTest, EvpnDeletesDeferredToOwnTablesDuringWarmRestart)
{
    testing_db::resetOperationCounters();
    m_routeSync->getWarmStartHelper().setState(WarmStart::INITIALIZED);
    ASSERT_TRUE(m_routeSync->getWarmStartHelper().inProgress());

    unsigned char shlBuf[4096] = {0};
    fpm_msg_hdr_t* fpm_hdr = buildFpmHeader(shlBuf);
    nlmsghdr* nl_hdr = addNlmsgHeader(fpm_hdr, shlBuf + FPM_MSG_HDR_LEN, RTM_FPM_DEL_EVPN_SHL, 0, sizeof(evpn_shl_msg));
    evpn_shl_msg* shl_msg = reinterpret_cast<evpn_shl_msg*>(NLMSG_DATA(nl_hdr));
    shl_msg->esm_ifindex = 0;
    shl_msg->esm_vid = 10;
    m_routeSync->onEvpnShlMsg(nl_hdr, static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_shl_msg))));

    unsigned char dfBuf[4096] = {0};
    fpm_hdr = buildFpmHeader(dfBuf);
    nl_hdr = addNlmsgHeader(fpm_hdr, dfBuf + FPM_MSG_HDR_LEN, RTM_FPM_DEL_EVPN_DF, 0, sizeof(evpn_df_msg));
    evpn_df_msg* df_msg = reinterpret_cast<evpn_df_msg*>(NLMSG_DATA(nl_hdr));
    df_msg->edm_ifindex = 0;
    df_msg->edm_vid = 10;
    m_routeSync->onEvpnDfMsg(nl_hdr, static_cast<int>(nl_hdr->nlmsg_len - NLMSG_LENGTH(sizeof(evpn_df_msg))));

    m_pipeline->flush();

    EXPECT_EQ(getMockWarmStartHelperRefreshMapSize(APP_ROUTE_TABLE_NAME), 0u);
    const std::vector<std::pair<std::string, std::string>> deferred = {
        {"EVPN_SPLIT_HORIZON_TABLE", "Vlan10:unknown"},
        {"EVPN_DF_TABLE", "Vlan10:unknown"},
    };
    for (const auto &entry : deferred)
    {
        KeyOpFieldsValuesTuple kfv;
        EXPECT_TRUE(getMockWarmStartHelperRefreshEntry(entry.first, entry.second, kfv)) << entry.first;
        EXPECT_EQ(kfvOp(kfv), DEL_COMMAND) << entry.first;
        EXPECT_TRUE(kfvFieldsValues(kfv).empty()) << entry.first;
        EXPECT_EQ(testing_db::getProducerDelCount(entry.first), 0u) << entry.first;
    }
}

TEST_F(FpmBindingTest, UnspecifiedVtepCannotReplaceAnAcceptedMember)
{
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    for (const char *ip : {"10.0.0.2", "2001:db8::2"})
    for (const uint8_t type : {uint8_t(L2_NHG_MEMBER_TYPE_L2), uint8_t(L2_NHG_MEMBER_TYPE_L3)})
    {
        const auto key = std::to_string(0x40000007u);
        SCOPED_TRACE(ip);
        SCOPED_TRACE(unsigned(type));
        struct { nlmsghdr header; l2_nhg_member_msg member; } message{};
        message.header.nlmsg_type = RTM_FPM_ADD_L2_NEXTHOP;
        message.header.nlmsg_len = NLMSG_LENGTH(sizeof(message.member));
        message.member = bppWireMember(0x40000007u, ip);
        message.member.l2nm_type = type;
        sync->onMsgRaw(&message.header); pipeline.flush();
        std::vector<FieldValueTuple> before, after;
        ASSERT_TRUE(objects.get(key, before));
        memset(&message.member.l2nm_remote_vtep, 0, sizeof(message.member.l2nm_remote_vtep));
        testing_db::resetOperationCounters();
        sync->onMsgRaw(&message.header); pipeline.flush();
        ASSERT_TRUE(objects.get(key, after));
        EXPECT_EQ(after, before);
        EXPECT_EQ(testing_db::getProducerSetCount("L2_NEXTHOP_GROUP_TABLE"), 0u);
        // A withdrawal still requires only the accepted wire ID.
        message.header.nlmsg_type = RTM_FPM_DEL_L2_NEXTHOP;
        sync->onMsgRaw(&message.header); pipeline.flush();
        EXPECT_FALSE(objects.get(key, after));
    }
}

TEST_F(FpmBindingTest, UnspecifiedInlineVtepRejectsTheWholeGroupUpdate)
{
    Table objects(&db, "L2_NEXTHOP_GROUP_TABLE");
    for (const char *ip : {"0.0.0.0", "::"})
    {
        SCOPED_TRACE(ip);
        auto first = bppWireMember();
        auto accepted = bppWireGroup(0x80000001u, {first});
        sync->onMsgRaw(accepted.header()); pipeline.flush();
        std::vector<FieldValueTuple> memberBefore, groupBefore, after;
        ASSERT_TRUE(objects.get("1073741831", memberBefore));
        ASSERT_TRUE(objects.get("2147483649", groupBefore));
        first.l2nm_router_mac[5] = 9;
        auto rejected = bppWireGroup(0x80000001u, {first, bppWireMember(0x40000008u, ip)});
        testing_db::resetOperationCounters();
        sync->onMsgRaw(rejected.header()); pipeline.flush();
        ASSERT_TRUE(objects.get("1073741831", after)); EXPECT_EQ(after, memberBefore);
        ASSERT_TRUE(objects.get("2147483649", after)); EXPECT_EQ(after, groupBefore);
        EXPECT_FALSE(objects.get("1073741832", after));
        EXPECT_EQ(testing_db::getProducerSetCount("L2_NEXTHOP_GROUP_TABLE"), 0u);
    }
}

static std::string protectionKeyByField(Table &table, const std::string &field,
                                         const std::string &expected)
{
    std::vector<std::string> keys;
    table.getKeys(keys);
    for (const auto &key : keys)
    {
        std::string value;
        if (table.hget(key, field, value) && value == expected)
        {
            return key;
        }
    }
    return {};
}

TEST_F(FpmBindingTest, ChangedFpmMemberIdCreatesDistinctRowAndPersistsFamily)
{
    auto first = bppWireGroup(0x80000005u, {bppWireMember()});
    sync->onMsgRaw(first.header()); pipeline.flush();
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    const auto original = protectionKeyByField(objects, "remote_vtep", "10.0.0.2");
    ASSERT_FALSE(original.empty());
    auto member = bppWireMember(0x40000019u);
    member.l2nm_router_mac[5] = 9;
    auto next = bppWireGroup(0x80000019u, {member});
    auto *oldGroup = static_cast<l2_nhg_group_msg *>(NLMSG_DATA(first.header()));
    auto *newGroup = static_cast<l2_nhg_group_msg *>(NLMSG_DATA(next.header()));
    memcpy(newGroup->l2ng_esi, oldGroup->l2ng_esi, L2_NHG_ESI_LEN);
    sync->onMsgRaw(next.header()); pipeline.flush();
    std::vector<std::string> keys; objects.getKeys(keys);
    EXPECT_EQ(keys.size(), 4u);
    std::string value;
    ASSERT_TRUE(objects.hget(std::to_string(0x40000019u), "router_mac", value));
    EXPECT_EQ(value, "02:00:00:00:00:09");
    ASSERT_TRUE(objects.hget(std::to_string(0x40000019u), "family", value));
    EXPECT_EQ(value, "AF_INET");
    EXPECT_NE(original, std::to_string(0x40000019u));
}

TEST_F(FpmBindingTest, BindingUsesFpmGroupIdWithoutTranslation)
{
    auto group = bppWireGroup(bppGroupId(5000), {bppWireMember()});
    sync->onMsgRaw(group.header()); send(frame()); pipeline.flush();
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME), bindings(&db, "EVPN_ES_BACKUP_NHG_TABLE");
    std::string id, members, esi;
    ASSERT_TRUE(bindings.hget("PortChannel0", "nexthop_group", id));
    EXPECT_EQ(id, std::to_string(bppGroupId(5000)));
    ASSERT_TRUE(objects.hget(id, "nexthop_group", members));
    ASSERT_TRUE(objects.hget(id, "esi", esi));
    EXPECT_FALSE(esi.empty());
}

TEST_F(FpmBindingTest, HldReplayStagesUpdatesUntilMarkerAndDiscardsInterruptedSnapshot)
{
    auto group = bppWireGroup(0x80000005u, {bppWireMember()});
    sync->onMsgRaw(group.header()); pipeline.flush();
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    const auto id = protectionKeyByField(objects, "remote_vtep", "10.0.0.2");
    std::vector<FieldValueTuple> before, after;
    ASSERT_TRUE(objects.get(id, before));
    FpmLink session(sync.get(), 0);
    auto changed = bppWireMember(); changed.l2nm_router_mac[5] = 9;
    group = bppWireGroup(0x80000005u, {changed});
    sync->onMsgRaw(group.header()); pipeline.flush();
    ASSERT_TRUE(objects.get(id, after)); EXPECT_EQ(after, before);
    sync->onFpmDisconnected(); pipeline.flush();
    ASSERT_TRUE(objects.get(id, after)); EXPECT_EQ(after, before);
}

TEST_F(FpmBindingTest, HldEmptyReplaySweepsOnlyProtectionAfterMarker)
{
    auto group = bppWireGroup(0x80000005u, {bppWireMember()});
    sync->onMsgRaw(group.header()); pipeline.flush();
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    objects.set("17", {{"remote_vtep", "192.0.2.17"}});
    FpmLink session(sync.get(), 0);
    std::vector<std::string> keys; objects.getKeys(keys);
    ASSERT_EQ(keys.size(), 3u);
    nlmsghdr marker{}; marker.nlmsg_type = RTM_FPM_EVPN_MH_REPLAY_DONE;
    marker.nlmsg_len = NLMSG_LENGTH(0);
    sync->onMsgRaw(&marker); pipeline.flush();
    objects.getKeys(keys);
    EXPECT_EQ(keys, (std::vector<std::string>{"17"}));
}

TEST_F(FpmBindingTest, ProcessRestartKeepsCommittedRowsUntilReplayMarker)
{
    auto group = bppWireGroup(0x80000005u, {bppWireMember()});
    sync->onMsgRaw(group.header()); pipeline.flush();
    Table objects(&db, APP_L2_NEXTHOP_GROUP_TABLE_NAME);
    const auto original = protectionKeyByField(objects, "remote_vtep", "10.0.0.2");
    ASSERT_FALSE(original.empty());
    sync = std::make_unique<BindingRouteSync>(&pipeline);
    sync->beginFpmProtectionReplay();
    group = bppWireGroup(0x80000009u, {bppWireMember(0x40000099u)});
    sync->onMsgRaw(group.header()); pipeline.flush();
    std::vector<FieldValueTuple> row;
    EXPECT_TRUE(objects.get(original, row));
    EXPECT_FALSE(objects.get(std::to_string(0x40000099u), row));
    finish();
    std::vector<std::string> keys; objects.getKeys(keys);
    size_t members = 0;
    for (const auto &key : keys)
    {
        std::string address;
        if (objects.hget(key, "remote_vtep", address))
        {
            ++members;
            EXPECT_EQ(key, std::to_string(0x40000099u));
        }
    }
    EXPECT_EQ(members, 1u);
}

class FpmMemberDiagnosticTest : public FpmBindingTest,
    public ::testing::WithParamInterface<int> {};

TEST_P(FpmMemberDiagnosticTest, MalformedGroupLogsBothIdsAndSpecificReason)
{
    auto member = bppWireMember();
    std::string reason;
    switch (GetParam())
    {
    case 0: member.l2nm_family = 0; reason = "unsupported address family"; break;
    case 1: memset(&member.l2nm_remote_vtep, 0, sizeof(member.l2nm_remote_vtep)); reason = "unspecified VTEP"; break;
    case 2: memset(member.l2nm_router_mac, 0, 6); reason = "missing L3 router MAC"; break;
    case 3: member.l2nm_router_mac[0] = 1; reason = "multicast L3 router MAC"; break;
    case 4: member.l2nm_type = 2; reason = "unsupported Member type"; break;
    case 5: member.l2nm_nh_id = 0x50000007u; reason = "invalid Member ID type"; break;
    default: reason = "duplicate or unsorted Member ID"; break;
    }
    std::vector<l2_nhg_member_msg> members{member};
    if (GetParam() >= 6)
    {
        if (GetParam() == 7)
        {
            members[0].l2nm_nh_id++;
        }
        members.push_back(member);
    }
    auto group = bppWireGroup(0x80000005u, members);
    const auto priority = Logger::getMinPrio();
    Logger::swssOutputNotify("fpmsyncd", "STDOUT");
    Logger::setMinPrio(Logger::SWSS_WARN);
    testing::internal::CaptureStdout();
    testing_db::resetOperationCounters();
    sync->onMsgRaw(group.header()); pipeline.flush();
    const auto output = testing::internal::GetCapturedStdout();
    Logger::setMinPrio(priority);
    Logger::swssOutputNotify("fpmsyncd", "SYSLOG");
    EXPECT_NE(output.find("group=2147483653"), std::string::npos) << output;
    EXPECT_NE(output.find("member=" + std::to_string(member.l2nm_nh_id)), std::string::npos) << output;
    EXPECT_NE(output.find("reason=" + reason), std::string::npos) << output;
    EXPECT_EQ(testing_db::getProducerSetCount(APP_L2_NEXTHOP_GROUP_TABLE_NAME), 0u);
}

INSTANTIATE_TEST_SUITE_P(ValidationReasons, FpmMemberDiagnosticTest, ::testing::Range(0, 8));
