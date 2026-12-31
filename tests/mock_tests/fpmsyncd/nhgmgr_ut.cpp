#include "ut_helpers_fpmsyncd.h"
#include "gtest/gtest.h"
#include <gmock/gmock.h>
#include "mock_table.h"
#include <net/if.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include "ipaddress.h"
#include "tokenize.h"
#include "fpmsyncd/nhgmgr.h"
#include <iostream>
#include <cstring>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <initializer_list>

#define private public // Need to modify internal cache
#include "fpmlink.h"
#include "routesync.h"
#include "nhgmgr.h"
#undef private

using namespace swss;
using namespace testing;

#define MY_NEXTHOP_GROUP_KEY_DELIMITER ':'

/*
Test Fixture
*/
namespace ut_fpmsyncd
{
    struct FpmSyncdNhgMgr : public ::testing::Test
    {
        std::shared_ptr<swss::DBConnector> m_app_db;
        std::shared_ptr<swss::RedisPipeline> pipeline;
        std::shared_ptr<NHGMgr> m_nhgmgr;
        std::shared_ptr<swss::Table> m_nextHopTable;
        std::shared_ptr<swss::Table> m_picContextTable;

        virtual void SetUp() override
        {
            testing_db::reset();

            m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);

            /* Construct dependencies */

            /*  1) RouteSync */
            pipeline = std::make_shared<swss::RedisPipeline>(m_app_db.get());
            m_nhgmgr = std::make_shared<NHGMgr>(pipeline.get(), APP_NEXTHOP_GROUP_TABLE_NAME, APP_PIC_CONTEXT_TABLE_NAME, true);

            /* 2) NEXTHOP_GROUP_TABLE in APP_DB */
            m_nextHopTable = std::make_shared<swss::Table>(m_app_db.get(), APP_NEXTHOP_GROUP_TABLE_NAME);

            /* 3) PIC_CONTEXT_TABLE in APP_DB */
            m_picContextTable = std::make_shared<swss::Table>(m_app_db.get(), APP_PIC_CONTEXT_TABLE_NAME);
        }

        virtual void TearDown() override
        {
        }

        /* Accessors - friend is not inherited by TEST_F derived classes,
         * so we expose private members via fixture methods. */
        swss::RIBNHGTable* getRibNhgTable()
        {
            return m_nhgmgr->m_rib_nhg_table;
        }

        swss::SonicPICContentTable* getSonicPICTable()
        {
            return m_nhgmgr->m_sonic_pic_table;
        }

        swss::SonicIDMgr& getSonicIdManager()
        {
            return m_nhgmgr->m_sonic_id_manager;
        }

        void setAllocatorNextID(swss::SonicIDAllocator &allocator, uint32_t id)
        {
            allocator.g_id = id;
        }

        std::map<swss::SonicNHGObjectKey, swss::SonicNHGObjectInfo>& getCreatedSharedNhgMap()
        {
            return m_nhgmgr->m_rib_nhg_table->m_created_shared_nhg_map;
        }

        std::vector<swss::FieldValueTuple>& getRibEntryFvVector(swss::RIBNHGEntry *entry)
        {
            return entry->m_fvVector;
        }

        std::vector<swss::FieldValueTuple>& getPicEntryFvVector(swss::SonicPICContentEntry *entry)
        {
            return entry->m_fvVector;
        }

        void callDumpNHGGroupFull(swss::NextHopGroupFull nhg)
        {
            m_nhgmgr->dumpNHGGroupFull(nhg);
        }
    };
}

namespace ut_fpmsyncd
{
TEST_F(FpmSyncdNhgMgr, NHGHelpersUseFixedMetadata)
{
const auto ipv4 = createSingleIPv4NextHopNHGFull("192.0.2.1", "192.0.2.100", 501);
const auto ipv6 = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", 502);
const auto srv6 = createSingleSRv6VPNNextHopNHGFull("fc00::200", "fc00::100", "fc00::2", 503);
EXPECT_EQ(ipv4.id, 501u);
EXPECT_EQ(ipv6.id, 502u);
EXPECT_EQ(srv6.id, 503u);

const fib::g_addr zeroAddress = {};
for (const auto &nhg : { ipv4, ipv6, srv6 })
{
EXPECT_EQ(nhg.key, nhg.id);
EXPECT_EQ(nhg.vrf_id, 1u);
EXPECT_EQ(nhg.ifindex, 1);
EXPECT_EQ(nhg.ifname, "Ethernet1");
EXPECT_EQ(std::memcmp(&nhg.rmap_src, &zeroAddress, sizeof(zeroAddress)), 0);
}

const auto group = createMultiNextHopNHGFull(
    { { ipv4.id, ipv4 }, { ipv6.id, ipv6 } },
    { { ipv4.id, 10 }, { ipv6.id, 20 } },
    { { ipv4.id, 0 }, { ipv6.id, 0 } },
    { ipv4.id, ipv6.id }, {}, 504);
EXPECT_EQ(group.id, 504u);
EXPECT_EQ(group.key, 504u);

const auto defaultIPv6 = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100");
const auto zeroIDIPv6 = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", 0);
EXPECT_EQ(defaultIPv6.id, 1u);
EXPECT_EQ(defaultIPv6.key, 1u);
EXPECT_EQ(nlohmann::ordered_json(defaultIPv6), nlohmann::ordered_json(zeroIDIPv6));
}

TEST_F(FpmSyncdNhgMgr, NHGHelpersAreIndependentOfCallOrder)
{
const auto ipv4 = createSingleIPv4NextHopNHGFull("192.0.2.1", "192.0.2.100", 501);
const auto ipv6 = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", 502);
const auto srv6 = createSingleSRv6VPNNextHopNHGFull("fc00::200", "fc00::100", "fc00::2", 503);
const auto group = createMultiNextHopNHGFull(
    { { ipv4.id, ipv4 }, { ipv6.id, ipv6 } },
    { { ipv4.id, 10 }, { ipv6.id, 20 } },
    { { ipv4.id, 0 }, { ipv6.id, 0 } },
    { ipv4.id, ipv6.id }, {}, 504);

for (int iteration = 0; iteration < 3; ++iteration)
{
SCOPED_TRACE(iteration);
const auto repeatedGroup = createMultiNextHopNHGFull(
    { { ipv4.id, ipv4 }, { ipv6.id, ipv6 } },
    { { ipv4.id, 10 }, { ipv6.id, 20 } },
    { { ipv4.id, 0 }, { ipv6.id, 0 } },
    { ipv4.id, ipv6.id }, {}, 504);
const auto repeatedSrv6 = createSingleSRv6VPNNextHopNHGFull("fc00::200", "fc00::100", "fc00::2", 503);
const auto repeatedIPv6 = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", 502);
const auto repeatedIPv4 = createSingleIPv4NextHopNHGFull("192.0.2.1", "192.0.2.100", 501);
EXPECT_EQ(nlohmann::ordered_json(repeatedIPv4), nlohmann::ordered_json(ipv4));
EXPECT_EQ(nlohmann::ordered_json(repeatedIPv6), nlohmann::ordered_json(ipv6));
EXPECT_EQ(nlohmann::ordered_json(repeatedSrv6), nlohmann::ordered_json(srv6));
EXPECT_EQ(nlohmann::ordered_json(repeatedGroup), nlohmann::ordered_json(group));
}
}

TEST_F(FpmSyncdNhgMgr, NHGHelpersRejectInvalidAddresses)
{
    EXPECT_THROW(createSingleIPv4NextHopNHGFull("not-an-ipv4", "192.0.2.100", 505), std::invalid_argument);
    EXPECT_THROW(createSingleIPv4NextHopNHGFull("192.0.2.1", "fc00::1", 505), std::invalid_argument);
    EXPECT_THROW(createSingleIPv6NextHopNHGFull("192.0.2.1", "fc00::100", 506), std::invalid_argument);
    EXPECT_THROW(createSingleIPv6NextHopNHGFull("fc00::1", "not-an-ipv6", 506), std::invalid_argument);
    EXPECT_THROW(createSingleSRv6VPNNextHopNHGFull("not-a-sid", "fc00::100", "fc00::200", 507), std::invalid_argument);
    EXPECT_THROW(createSingleSRv6VPNNextHopNHGFull("fc00::1", "not-an-ipv6", "fc00::200", 507), std::invalid_argument);
    EXPECT_THROW(createSingleSRv6VPNNextHopNHGFull("fc00::1", "fc00::100", "not-an-ipv6", 507), std::invalid_argument);
}

    /* Test add and remove a single ipv4 nexthop */
    TEST_F(FpmSyncdNhgMgr, ReceivingSingleNexthop)
{
    /* Create a NextHopGroupFull object containing single ipv4 nexthop*/
    NextHopGroupFull nhg_obj = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", 123);
    /* Send the object to the NhgMgr Add function */
    ASSERT_EQ(m_nhgmgr->addNHGFull(nhg_obj, AF_INET), 0);

    /* Get entry and Check that fpmsyncd created the correct entries in APP_DB */
    RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id);
    ASSERT_NE(entry, nullptr);
    std::string nexthop, ifname;

    /* Delete entry and check the APP_DB */
    ASSERT_EQ(m_nhgmgr->delNHGFull(nhg_obj.id), 0);
    entry = m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id);
    ASSERT_EQ(entry, nullptr);
    std::vector<FieldValueTuple> fvs;
}

/* Test add and remove a single ipv6 nexthop */
TEST_F(FpmSyncdNhgMgr, ReceivingSingleIPv6Nexthop)
{
/* Create a NextHopGroupFull object containing single ipv6 nexthop*/
NextHopGroupFull nhg_obj = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100");
/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg_obj, AF_INET6), 0);

/* Get entry and Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id);
ASSERT_NE(entry, nullptr);
std::string nexthop, ifname;

/* Delete entry and check the APP_DB */
ASSERT_EQ(m_nhgmgr->delNHGFull(nhg_obj.id), 0);
entry = m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id);
ASSERT_EQ(entry, nullptr);
std::vector<FieldValueTuple> fvs;

}

/* Test add and remove a multi ipv4 nexthop */
TEST_F(FpmSyncdNhgMgr, ReceivingMultiNexthop)
{
/* Create a NextHopGroupFull object list containing single ipv4 nexthop*/
std::map<uint32_t, NextHopGroupFull> dependsList;
uint32_t ribIDA = 4;
uint32_t ribIDB = 5;
uint32_t ribIDC = 1;
uint32_t ribIDB1 = 2;
uint32_t ribIDB2 = 3;

NextHopGroupFull nhgObjC = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", ribIDC);
NextHopGroupFull nhgObjB1 = createSingleIPv4NextHopNHGFull("192.100.2.1", "120.0.2.1", ribIDB1);
NextHopGroupFull nhgObjB2 = createSingleIPv4NextHopNHGFull("192.100.2.2", "120.0.2.2", ribIDB2);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB1, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB2, AF_INET), 0);

RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjC.id);
RIBNHGEntry *entryB1 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB1.id);
RIBNHGEntry *entryB2 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB2.id);
ASSERT_NE(entryC, nullptr);
ASSERT_NE(entryB1, nullptr);
ASSERT_NE(entryB2, nullptr);

vector<uint32_t> dependsB = { ribIDB1, ribIDB2 };
vector<uint32_t> dependentsB = { ribIDA };
vector<uint32_t> dependsA = { ribIDB, ribIDC };
map<uint32_t, NextHopGroupFull> nhgFullB = {
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
NextHopGroupFull nhgObjB = createMultiNextHopNHGFull(nhgFullB,
                                                     { { ribIDB1, 131 }, { ribIDB2, 212 } },
                                                     { { ribIDB1, 0 }, { ribIDB2, 0 } },
                                                     dependsB, dependentsB, ribIDB);
map<string, string> expectedNexthopofB = { { "192.100.2.1", "131" }, { "192.100.2.2", "212" } };
map<uint32_t, NextHopGroupFull> nhgFullA = { { ribIDB, nhgObjB },
                                             { ribIDB1, nhgObjB1 },
                                             { ribIDB2, nhgObjB2 },
                                             { ribIDC, nhgObjC } };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(nhgFullA,
                                                     { { ribIDB, 11 },
                                                       { ribIDB1, 11 },
                                                       { ribIDB2, 11 },
                                                       { ribIDC, 12 } },
                                                     { { ribIDB, 2 },
                                                       { ribIDB1, 0 },
                                                       { ribIDB2, 0 },
                                                       { ribIDC, 0 } },
                                                     dependsA, {}, ribIDA);
map<string, string> expectedNexthopofA = {
        { "192.100.2.1", "11" },
        { "192.100.2.2", "11" },
        { "192.100.1.1", "12" },
};

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
ASSERT_NE(entryB, nullptr);
uint32_t sonicObjIDB = entryB->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
std::string nexthops, weights;
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "weight", weights), true);
vector<string> nexthopResults, weightResults;
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofB.find(nexthopResults[i]), expectedNexthopofB.end());
ASSERT_EQ(weightResults[i], expectedNexthopofB.find(nexthopResults[i])->second);
}

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
uint32_t sonicObjIDA = entryA->getSonicObjID().id;
nexthops = "";
weights = "";
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "weight", weights), true);
nexthopResults.clear();
weightResults.clear();
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofA.find(nexthopResults[i]), expectedNexthopofA.end());
ASSERT_EQ(weightResults[i], expectedNexthopofA.find(nexthopResults[i])->second);
}

testing_db::resetOperationCounters();
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDA), 0);
std::vector<FieldValueTuple> fvs;
ASSERT_EQ(m_nextHopTable->get(to_string(sonicObjIDA), fvs), false);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), nullptr);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), false);
EXPECT_EQ(testing_db::getProducerDelCount(APP_NEXTHOP_GROUP_TABLE_NAME), 1u);
}

/* Test add and remove a multi ipv6 nexthop */
TEST_F(FpmSyncdNhgMgr, ReceivingMultiIPv6Nexthop)
{
/* Create a NextHopGroupFull object list containing single ipv6 nexthop*/
std::map<uint32_t, NextHopGroupFull> dependsList;
uint32_t ribIDA = 4;
uint32_t ribIDB = 5;
uint32_t ribIDC = 1;
uint32_t ribIDB1 = 2;
uint32_t ribIDB2 = 3;

NextHopGroupFull nhgObjC = createSingleIPv6NextHopNHGFull("fc00:1::1", "fc00:100::1", ribIDC);
NextHopGroupFull nhgObjB1 = createSingleIPv6NextHopNHGFull("fc00:2::1", "fc00:200::1", ribIDB1);
NextHopGroupFull nhgObjB2 = createSingleIPv6NextHopNHGFull("fc00:2::2", "fc00:200::2", ribIDB2);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB1, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB2, AF_INET6), 0);

RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjC.id);
RIBNHGEntry *entryB1 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB1.id);
RIBNHGEntry *entryB2 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB2.id);
ASSERT_NE(entryC, nullptr);
ASSERT_NE(entryB1, nullptr);
ASSERT_NE(entryB2, nullptr);

vector<uint32_t> dependsB = { ribIDB1, ribIDB2 };
vector<uint32_t> dependentsB = { ribIDA };
vector<uint32_t> dependsA = { ribIDB, ribIDC };
map<uint32_t, NextHopGroupFull> nhgFullB = {
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
NextHopGroupFull nhgObjB = createMultiNextHopNHGFull(nhgFullB,
                                                     { { ribIDB1, 131 }, { ribIDB2, 212 } },
                                                     { { ribIDB1, 0 }, { ribIDB2, 0 } },
                                                     dependsB, dependentsB, ribIDB);
map<string, string> expectedNexthopofB = { { "fc00:2::1", "131" }, { "fc00:2::2", "212" } };
map<uint32_t, NextHopGroupFull> nhgFullA = { { ribIDB, nhgObjB },
                                             { ribIDB1, nhgObjB1 },
                                             { ribIDB2, nhgObjB2 },
                                             { ribIDC, nhgObjC } };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(nhgFullA,
                                                     { { ribIDB, 11 },
                                                       { ribIDB1, 11 },
                                                       { ribIDB2, 11 },
                                                       { ribIDC, 12 } },
                                                     { { ribIDB, 2 },
                                                       { ribIDB1, 0 },
                                                       { ribIDB2, 0 },
                                                       { ribIDC, 0 } },
                                                     dependsA, {}, ribIDA);
map<string, string> expectedNexthopofA = {
        { "fc00:2::1", "11" },
        { "fc00:2::2", "11" },
        { "fc00:1::1", "12" },
};

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
ASSERT_NE(entryB, nullptr);
uint32_t sonicObjIDB = entryB->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
std::string nexthops, weights;
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "weight", weights), true);
vector<string> nexthopResults, weightResults;
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofB.find(nexthopResults[i]), expectedNexthopofB.end());
ASSERT_EQ(weightResults[i], expectedNexthopofB.find(nexthopResults[i])->second);
}

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
uint32_t sonicObjIDA = entryA->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
nexthops = "";
weights = "";
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "weight", weights), true);
nexthopResults.clear();
weightResults.clear();
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofA.find(nexthopResults[i]), expectedNexthopofA.end());
ASSERT_EQ(weightResults[i], expectedNexthopofA.find(nexthopResults[i])->second);
}

testing_db::resetOperationCounters();
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDA), 0);
std::vector<FieldValueTuple> fvs;
ASSERT_EQ(m_nextHopTable->get(to_string(sonicObjIDA), fvs), false);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), nullptr);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), false);
EXPECT_EQ(testing_db::getProducerDelCount(APP_NEXTHOP_GROUP_TABLE_NAME), 1u);
}

/* Test duplicate add of a single ipv4 nexthop is ignored */
TEST_F(FpmSyncdNhgMgr, DuplicateAddSingleNexthopIgnored)
{
/* Create a NextHopGroupFull object containing single ipv4 nexthop*/
NextHopGroupFull nhg_obj = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", 1);
/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg_obj, AF_INET), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id);
ASSERT_NE(entry, nullptr);
ASSERT_EQ(entry->getNextHopStr(), "192.100.1.1");

/* Same id with a different gateway is ignored */
NextHopGroupFull nhg_obj_dup = createSingleIPv4NextHopNHGFull("192.100.1.2", "120.0.0.1", 1);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg_obj_dup, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id), entry);
ASSERT_EQ(entry->getNextHopStr(), "192.100.1.1");
}

/* Test duplicate add of a single ipv6 nexthop is ignored */
TEST_F(FpmSyncdNhgMgr, DuplicateAddSingleIPv6NexthopIgnored)
{
/* Create a NextHopGroupFull object containing single ipv6 nexthop*/
NextHopGroupFull nhg_obj = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", 1);
/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg_obj, AF_INET6), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id);
ASSERT_NE(entry, nullptr);
ASSERT_EQ(entry->getNextHopStr(), "fc00::1");
ASSERT_EQ(entry->getInterfaceNameStr(), nhg_obj.ifname);

/* Same id with a different gateway is ignored */
NextHopGroupFull nhg_obj_dup = createSingleIPv6NextHopNHGFull("fc00::2", "fc00::100", 1);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg_obj_dup, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(nhg_obj.id), entry);
ASSERT_EQ(entry->getNextHopStr(), "fc00::1");
}

TEST_F(FpmSyncdNhgMgr, DuplicateAddSRv6NexthopIgnored)
{
const uint32_t ribId = 200;
NextHopGroupFull nhg = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribId);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, AF_INET6), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribId);
ASSERT_NE(entry, nullptr);
const uint32_t sonicId = entry->getSonicObjIDNum();
const uint32_t picId = entry->getSonicPICObjIDNum();
const auto key = entry->getSonicNHGObjectKey();
std::vector<FieldValueTuple> nhgFields, picFields;
ASSERT_TRUE(m_nextHopTable->get(to_string(sonicId), nhgFields));
ASSERT_TRUE(m_picContextTable->get(to_string(picId), picFields));
ASSERT_EQ(getCreatedSharedNhgMap().at(key).refCount, 1u);
const auto sharedObjectCount = getCreatedSharedNhgMap().size();

ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, AF_INET6), 0);
NextHopGroupFull duplicate = createSingleSRv6VPNNextHopNHGFull("2::2", "c::c", "d::d", ribId);
ASSERT_EQ(m_nhgmgr->addNHGFull(duplicate, AF_INET6), 0);

ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribId), entry);
ASSERT_EQ(entry->getNextHopStr(), "b::b");
ASSERT_EQ(entry->getVPNSIDStr(), "1::1");
ASSERT_EQ(entry->getSegSrcStr(), "a::a");
ASSERT_EQ(entry->getSonicObjIDNum(), sonicId);
ASSERT_EQ(entry->getSonicPICObjIDNum(), picId);
ASSERT_EQ(getCreatedSharedNhgMap().size(), sharedObjectCount);
ASSERT_EQ(getCreatedSharedNhgMap().at(key).refCount, 1u);
std::vector<FieldValueTuple> actual;
ASSERT_TRUE(m_nextHopTable->get(to_string(sonicId), actual));
ASSERT_EQ(actual, nhgFields);
ASSERT_TRUE(m_picContextTable->get(to_string(picId), actual));
ASSERT_EQ(actual, picFields);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribId), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribId), nullptr);
ASSERT_FALSE(m_nhgmgr->isSonicNHGIDInUsed(sonicId));
ASSERT_FALSE(m_nhgmgr->isSonicPICIDInUsed(SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, picId));
ASSERT_FALSE(m_nextHopTable->get(to_string(sonicId), actual));
ASSERT_FALSE(m_picContextTable->get(to_string(picId), actual));
ASSERT_EQ(getCreatedSharedNhgMap().count(key), 0u);
}

TEST_F(FpmSyncdNhgMgr, DuplicateAddWithInvalidPayloadIgnored)
{
const uint32_t ribId = 202;
NextHopGroupFull nhg = createSingleIPv4NextHopNHGFull("10.0.0.1", "10.0.0.100", ribId);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, AF_INET), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribId);
ASSERT_NE(entry, nullptr);
const auto originalFields = entry->getFvVector();

const uint32_t missingId = 999;
NextHopGroupFull missing = createSingleIPv4NextHopNHGFull("10.0.0.2", "10.0.0.100", missingId);
NextHopGroupFull duplicate = createMultiNextHopNHGFull(
        {{missingId, missing}}, {{missingId, 1}}, {{missingId, 0}}, {missingId}, {998}, ribId);
ASSERT_EQ(m_nhgmgr->addNHGFull(duplicate, AF_UNSPEC), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribId), entry);
ASSERT_EQ(entry->getFvVector(), originalFields);
ASSERT_TRUE(entry->getGroup().empty());
ASSERT_TRUE(entry->getDependsID().empty());
ASSERT_TRUE(entry->getDependentsID().empty());
ASSERT_EQ(m_nhgmgr->delNHGFull(ribId), 0);
}

TEST_F(FpmSyncdNhgMgr, AddNHGAfterDelete)
{
const uint32_t ribId = 201;
NextHopGroupFull nhg = createSingleIPv4NextHopNHGFull("10.0.0.1", "10.0.0.100", ribId);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribId), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribId), nullptr);

NextHopGroupFull replacement = createSingleIPv4NextHopNHGFull("10.0.0.2", "10.0.0.100", ribId);
ASSERT_EQ(m_nhgmgr->addNHGFull(replacement, AF_INET), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribId);
ASSERT_NE(entry, nullptr);
ASSERT_EQ(entry->getNextHopStr(), "10.0.0.2");
ASSERT_EQ(m_nhgmgr->delNHGFull(ribId), 0);
}

/* Test duplicate add of a multi ipv4 nexthop is ignored */
TEST_F(FpmSyncdNhgMgr, DuplicateAddMultiNexthopIgnored)
{
/* Create a NextHopGroupFull object list containing single ipv4 nexthop*/
std::map<uint32_t, NextHopGroupFull> dependsList;
map<uint32_t, uint32_t> nexthopList;
uint32_t ribIDA = 4;
uint32_t ribIDB = 5;
uint32_t ribIDC = 1;
uint32_t ribIDB1 = 2;
uint32_t ribIDB2 = 3;

NextHopGroupFull nhgObjC = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", ribIDC);
NextHopGroupFull nhgObjB1 = createSingleIPv4NextHopNHGFull("192.100.2.1", "120.0.2.1", ribIDB1);
NextHopGroupFull nhgObjB2 = createSingleIPv4NextHopNHGFull("192.100.2.2", "120.0.2.2", ribIDB2);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB1, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB2, AF_INET), 0);

RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjC.id);
RIBNHGEntry *entryB1 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB1.id);
RIBNHGEntry *entryB2 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB2.id);
ASSERT_NE(entryC, nullptr);
ASSERT_NE(entryB1, nullptr);
ASSERT_NE(entryB2, nullptr);

vector<uint32_t> dependsB = { ribIDB1, ribIDB2 };
vector<uint32_t> dependentsB = { ribIDA };
vector<uint32_t> dependsA = { ribIDB, ribIDC };
map<uint32_t, NextHopGroupFull> nhgFullB = {
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
NextHopGroupFull nhgObjB = createMultiNextHopNHGFull(nhgFullB, { { ribIDB1, 131 }, { ribIDB2, 212 } },
                                                     { { ribIDB1, 0 }, { ribIDB2, 0 } }, dependsB, dependentsB, ribIDB);
map<string, string> expectedNexthopofB = { { "192.100.2.1", "131" }, { "192.100.2.2", "212" } };
map<uint32_t, NextHopGroupFull> nhgFullA = { { ribIDB, nhgObjB },
                                             { ribIDB1, nhgObjB1 },
                                             { ribIDB2, nhgObjB2 },
                                             { ribIDC, nhgObjC } };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(nhgFullA,
                                                     { { ribIDB, 11 },
                                                       { ribIDB1, 11 },
                                                       { ribIDB2, 11 },
                                                       { ribIDC, 12 } },
                                                     { { ribIDB, 2 },
                                                       { ribIDB1, 0 },
                                                       { ribIDB2, 0 },
                                                       { ribIDC, 0 } },
                                                     dependsA, {}, ribIDA);
map<string, string> expectedNexthopofA = {
        { "192.100.2.1", "11" },
        { "192.100.2.2", "11" },
        { "192.100.1.1", "12" },
};

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
ASSERT_NE(entryB, nullptr);
uint32_t sonicObjIDB = entryB->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
std::string nexthops, weights;
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "weight", weights), true);
vector<string> nexthopResults, weightResults;
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofB.find(nexthopResults[i]), expectedNexthopofB.end());
ASSERT_EQ(weightResults[i], expectedNexthopofB.find(nexthopResults[i])->second);
}

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
uint32_t sonicObjIDA = entryA->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
nexthops = "";
weights = "";
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "weight", weights), true);
nexthopResults.clear();
weightResults.clear();
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofA.find(nexthopResults[i]), expectedNexthopofA.end());
ASSERT_EQ(weightResults[i], expectedNexthopofA.find(nexthopResults[i])->second);
}

/* Duplicate add of NHG A with members B, B1, B2 is ignored */

dependsA = { ribIDB };
nhgFullA = {
        { ribIDB, nhgObjB },
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
NextHopGroupFull nhgObjANew = createMultiNextHopNHGFull(nhgFullA, { { ribIDB, 12 }, { ribIDB1, 12 }, { ribIDB2, 12 } },
                                                        { { ribIDB, 2 }, { ribIDB1, 0 }, { ribIDB2, 0 } }, dependsA, {}, ribIDA);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjANew, AF_INET), 0);
RIBNHGEntry *entryANew = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_EQ(entryANew, entryA);
ASSERT_EQ(entryANew->getSonicObjID().id, sonicObjIDA);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
nexthops = "";
weights = "";
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "weight", weights), true);
nexthopResults.clear();
weightResults.clear();
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), expectedNexthopofA.size());
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofA.find(nexthopResults[i]), expectedNexthopofA.end());
ASSERT_EQ(weightResults[i], expectedNexthopofA.find(nexthopResults[i])->second);
}
}

/* Test duplicate add of a multi ipv6 nexthop is ignored */
TEST_F(FpmSyncdNhgMgr, DuplicateAddMultiIPv6NexthopIgnored)
{
/* Create a NextHopGroupFull object list containing single ipv6 nexthop*/
std::map<uint32_t, NextHopGroupFull> dependsList;
map<uint32_t, uint32_t> nexthopList;
uint32_t ribIDA = 4;
uint32_t ribIDB = 5;
uint32_t ribIDC = 1;
uint32_t ribIDB1 = 2;
uint32_t ribIDB2 = 3;

NextHopGroupFull nhgObjC = createSingleIPv6NextHopNHGFull("fc00:1::1", "fc00:100::1", ribIDC);
NextHopGroupFull nhgObjB1 = createSingleIPv6NextHopNHGFull("fc00:2::1", "fc00:200::1", ribIDB1);
NextHopGroupFull nhgObjB2 = createSingleIPv6NextHopNHGFull("fc00:2::2", "fc00:200::2", ribIDB2);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB1, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB2, AF_INET6), 0);

RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjC.id);
RIBNHGEntry *entryB1 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB1.id);
RIBNHGEntry *entryB2 = m_nhgmgr->getRIBNHGEntryByRIBID(nhgObjB2.id);
ASSERT_NE(entryC, nullptr);
ASSERT_NE(entryB1, nullptr);
ASSERT_NE(entryB2, nullptr);

vector<uint32_t> dependsB = { ribIDB1, ribIDB2 };
vector<uint32_t> dependentsB = { ribIDA };
vector<uint32_t> dependsA = { ribIDB, ribIDC };
map<uint32_t, NextHopGroupFull> nhgFullB = {
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
NextHopGroupFull nhgObjB = createMultiNextHopNHGFull(nhgFullB, { { ribIDB1, 131 }, { ribIDB2, 212 } },
                                                     { { ribIDB1, 0 }, { ribIDB2, 0 } }, dependsB, dependentsB, ribIDB);
map<string, string> expectedNexthopofB = { { "fc00:2::1", "131" }, { "fc00:2::2", "212" } };
map<uint32_t, NextHopGroupFull> nhgFullA = { { ribIDB, nhgObjB },
                                             { ribIDB1, nhgObjB1 },
                                             { ribIDB2, nhgObjB2 },
                                             { ribIDC, nhgObjC } };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(nhgFullA,
                                                     { { ribIDB, 11 },
                                                       { ribIDB1, 11 },
                                                       { ribIDB2, 11 },
                                                       { ribIDC, 12 } },
                                                     { { ribIDB, 2 },
                                                       { ribIDB1, 0 },
                                                       { ribIDB2, 0 },
                                                       { ribIDC, 0 } },
                                                     dependsA, {}, ribIDA);
map<string, string> expectedNexthopofA = {
        { "fc00:2::1", "11" },
        { "fc00:2::2", "11" },
        { "fc00:1::1", "12" },
};

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
ASSERT_NE(entryB, nullptr);
uint32_t sonicObjIDB = entryB->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
std::string nexthops, weights;
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "weight", weights), true);
vector<string> nexthopResults, weightResults;
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofB.find(nexthopResults[i]), expectedNexthopofB.end());
ASSERT_EQ(weightResults[i], expectedNexthopofB.find(nexthopResults[i])->second);
}

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);
/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
uint32_t sonicObjIDA = entryA->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
nexthops = "";
weights = "";
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "weight", weights), true);
nexthopResults.clear();
weightResults.clear();
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofA.find(nexthopResults[i]), expectedNexthopofA.end());
ASSERT_EQ(weightResults[i], expectedNexthopofA.find(nexthopResults[i])->second);
}

/* Duplicate add of NHG A with members B, B1, B2 is ignored */

dependsA = { ribIDB };
nhgFullA = {
        { ribIDB, nhgObjB },
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
NextHopGroupFull nhgObjANew = createMultiNextHopNHGFull(nhgFullA, { { ribIDB, 12 }, { ribIDB1, 12 }, { ribIDB2, 12 } },
                                                        { { ribIDB, 2 }, { ribIDB1, 0 }, { ribIDB2, 0 } }, dependsA, {}, ribIDA);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjANew, AF_INET6), 0);
RIBNHGEntry *entryANew = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_EQ(entryANew, entryA);
ASSERT_EQ(entryANew->getSonicObjID().id, sonicObjIDA);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
nexthops = "";
weights = "";
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "weight", weights), true);
nexthopResults.clear();
weightResults.clear();
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), expectedNexthopofA.size());
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofA.find(nexthopResults[i]), expectedNexthopofA.end());
ASSERT_EQ(weightResults[i], expectedNexthopofA.find(nexthopResults[i])->second);
}
}

/* Test add and remove a single unresolved SRv6 VPN nexthop */
TEST_F(FpmSyncdNhgMgr, ReceivingSingleSRv6VPNNexthop)
{
/* Create two non-recursive nexthops which will be used as dependency */
std::map<uint32_t, NextHopGroupFull> dependsList;
map<uint32_t, uint32_t> nexthopList;
uint32_t ribIDA = 4;

/* Create a recursive SRv6 VPN NHG A -> B1, B2 */
vector<uint32_t> dependsA = { };
std::vector<fib::nh_grp_full> nhgFullA(0);
string nexthopA = "b::b";
string vpnSid = "1::1";
NextHopGroupFull nhgObjA = createSingleSRv6VPNNextHopNHGFull(vpnSid.c_str(), "a::a", nexthopA.c_str(), ribIDA);
nhgObjA.depends.resize(0);
nhgObjA.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);

/* Check that fpmsyncd created the correct entries in APP_DB */
RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
ASSERT_NE(entryA, nullptr);

string nexthops = "";
string vpnsids = "";
string weights = "";

ASSERT_EQ(nexthopA, entryA->getNextHopStr());

/* Check the SRv6 NHG Object */
SonicPICContentEntry *sonicNHGEntry = m_nhgmgr->getSonicPICByRIBID(ribIDA);
ASSERT_NE(sonicNHGEntry, nullptr);
ASSERT_EQ(sonicNHGEntry->getType(), swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT);
uint32_t sonicPICobjIDA = sonicNHGEntry->getSonicPicContentObjId().id;
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjIDA), "vpn_sid", vpnsids), true);
ASSERT_EQ(m_nhgmgr->isSonicPICIDInUsed(swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, sonicPICobjIDA), true);
ASSERT_EQ(nexthops, nexthopA);
ASSERT_EQ(vpnsids, vpnSid);

/* Remove the SRv6 NHG A */
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDA), 0);
ASSERT_EQ(m_nhgmgr->isSonicPICIDInUsed(swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, sonicPICobjIDA), false);
std::vector<FieldValueTuple> fvs;
ASSERT_EQ(m_picContextTable->get(to_string(sonicPICobjIDA), fvs), false);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), nullptr);
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribIDA), nullptr);
}

/* Test add and remove a multi unresolved SRv6 VPN nexthop */
TEST_F(FpmSyncdNhgMgr, ReceivingMultiSRv6VPNNexthop)
{
/* Create a NextHopGroupFull object list containing single ipv6 nexthop*/
std::map<uint32_t, NextHopGroupFull> dependsList;
vector<string> nexthopResults, weightResults, vpnSidsResults;
string nexthops = "", vpnsids = "", weights = "";
map<uint32_t, uint32_t> nexthopList;
uint32_t ribIDA = 17;
uint32_t ribIDB = 15;
uint32_t ribIDC = 16;

NextHopGroupFull nhgObjB = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribIDB);
NextHopGroupFull nhgObjC = createSingleSRv6VPNNextHopNHGFull("2::2", "c::c", "e::e", ribIDC);
nhgObjB.depends.resize(0);
nhgObjC.depends.resize(0);
nhgObjB.nh_grp_full_list.resize(0);
nhgObjC.nh_grp_full_list.resize(0);

/* Send the object to the NhgMgr Add function */
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);

/* Check that fpmsyncd created the correct entries in APP_DB for B */
RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
ASSERT_NE(entryB, nullptr);
uint32_t sonicObjIDB = entryB->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
nexthops = "";
vpnsids = "";
nexthopResults.clear();
weightResults.clear();
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(nexthops, "b::b");
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(nexthops, "b::b");

/* Check the SRv6 VPN nexthop of B */
SonicPICContentEntry *sonicNHGEntryB = m_nhgmgr->getSonicPICByRIBID(ribIDB);
ASSERT_NE(sonicNHGEntryB, nullptr);
ASSERT_EQ(sonicNHGEntryB->getType(), swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT);
uint32_t sonicPICobjIDB = sonicNHGEntryB->getSonicPicContentObjId().id;
ASSERT_EQ(m_nhgmgr->isSonicPICIDInUsed(swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, sonicPICobjIDB), true);
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjIDB), "vpn_sid", vpnsids), true);
ASSERT_EQ(vpnsids, "1::1");
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjIDB), "nexthop", nexthops), true);
ASSERT_EQ(nexthops, "b::b");

/* Check that fpmsyncd created the correct entries in APP_DB for C */
RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC);
ASSERT_NE(entryC, nullptr);
uint32_t sonicObjIDC = entryC->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDC), true);
nexthops = "";
nexthopResults.clear();
weightResults.clear();
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDC), "nexthop", nexthops), true);
ASSERT_EQ(nexthops, "e::e");

/* Check the SRv6 VPN nexthop of C */
SonicPICContentEntry *sonicNHGEntryC = m_nhgmgr->getSonicPICByRIBID(ribIDC);
ASSERT_NE(sonicNHGEntryC, nullptr);
ASSERT_EQ(sonicNHGEntryC->getType(), swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT);
uint32_t sonicPICobjIDC = sonicNHGEntryC->getSonicPicContentObjId().id;
ASSERT_EQ(m_nhgmgr->isSonicPICIDInUsed(swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, sonicPICobjIDC), true);
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjIDC), "vpn_sid", vpnsids), true);
ASSERT_EQ(vpnsids, "2::2");
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjIDC), "nexthop", nexthops), true);
ASSERT_EQ(nexthops, "e::e");

/* Create the NHG A, which depends on B and C */
map<uint32_t, NextHopGroupFull> nhgFullA = { { ribIDB, nhgObjB },
                                             { ribIDC, nhgObjC }};

vector<uint32_t> dependsA = { ribIDB, ribIDC };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(nhgFullA,
                                                     { { ribIDB, 12 },{ ribIDC, 10 }},
                                                     { { ribIDB, 0 }, { ribIDC, 0 } },
                                                     dependsA, {}, ribIDA);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);

/* Check that fpmsyncd created the correct entries in APP_DB for NHG A */
RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
uint32_t sonicObjIDA = entryA->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
nexthops = "";
weights = "";
vpnsids = "";
map<string, string> expectedNexthopofA = {
        { "b::b", "12" },
        { "e::e", "10" },
};
nexthopResults.clear();
weightResults.clear();
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "weight", weights), true);
nexthopResults.clear();
weightResults.clear();
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), weightResults.size());

for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopofA.find(nexthopResults[i]), expectedNexthopofA.end());
ASSERT_EQ(weightResults[i], expectedNexthopofA.find(nexthopResults[i])->second);
}

/* Check the SRv6 NHG Object for NHG A */
map<string, string> expectedVpnSidofA = {
        { "b::b", "1::1" },
        { "e::e", "2::2" },
};
SonicPICContentEntry *sonicNHGEntry = m_nhgmgr->getSonicPICByRIBID(ribIDA);
ASSERT_NE(sonicNHGEntry, nullptr);
uint32_t sonicPICobjID = sonicNHGEntry->getSonicPicContentObjId().id;
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjID), "nexthop", nexthops), true);
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICobjID), "vpn_sid", vpnsids), true);
ASSERT_NE(nexthops, "");
nexthopResults = splitResults(nexthops, ",");
vpnSidsResults = splitResults(vpnsids, ",");
for (size_t i = 0; i < vpnSidsResults.size(); i++)
{
ASSERT_NE(expectedVpnSidofA.find(nexthopResults[i]), expectedVpnSidofA.end());
ASSERT_EQ(vpnSidsResults[i], expectedVpnSidofA.find(nexthopResults[i])->second);
}

/* Remove the SRv6 NHG Object */
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDA), 0);
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribIDA), nullptr);
std::vector<FieldValueTuple> fvs;
ASSERT_EQ(m_picContextTable->get(to_string(sonicPICobjID), fvs), false);
ASSERT_EQ(m_nhgmgr->isSonicPICIDInUsed(swss::SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, sonicPICobjID), false);
}

/*
 * Test: a nested SRv6 PIC group (A -> B -> {C, D}) must skip the
 * intermediate group B (num_direct != 0) and only collect the resolved
 * leaves C and D into A's PIC object.
 */
TEST_F(FpmSyncdNhgMgr, SkipNestedSRv6PICGroupMember)
{
uint32_t ribIDLeafC = 401;
uint32_t ribIDLeafD = 402;
uint32_t ribIDGroupB = 403;
uint32_t ribIDParentA = 404;

/* Leaves C and D carry the SRv6 VPN info */
NextHopGroupFull nhgObjC = createSingleSRv6VPNNextHopNHGFull("3::3", "c::c", "fc00:c::1", ribIDLeafC);
NextHopGroupFull nhgObjD = createSingleSRv6VPNNextHopNHGFull("4::4", "d::d", "fc00:d::1", ribIDLeafD);
nhgObjC.depends.resize(0);
nhgObjC.nh_grp_full_list.resize(0);
nhgObjD.depends.resize(0);
nhgObjD.nh_grp_full_list.resize(0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjD, AF_INET6), 0);
SonicPICContentEntry *picC = m_nhgmgr->getSonicPICByRIBID(ribIDLeafC);
SonicPICContentEntry *picD = m_nhgmgr->getSonicPICByRIBID(ribIDLeafD);
ASSERT_NE(picC, nullptr);
ASSERT_NE(picD, nullptr);

/* B is a group over the leaves, so B itself gets a PIC object */
map<uint32_t, NextHopGroupFull> nhgFullB = {
        { ribIDLeafC, nhgObjC },
        { ribIDLeafD, nhgObjD }
};
NextHopGroupFull nhgObjB = createMultiNextHopNHGFull(nhgFullB,
                                                     { { ribIDLeafC, 10 }, { ribIDLeafD, 20 } },
                                                     { { ribIDLeafC, 0 }, { ribIDLeafD, 0 } },
                                                     { ribIDLeafC, ribIDLeafD }, { ribIDParentA }, ribIDGroupB);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);
SonicPICContentEntry *picB = m_nhgmgr->getSonicPICByRIBID(ribIDGroupB);
ASSERT_NE(picB, nullptr);

/* A references B as a group member (num_direct != 0) and C/D as leaves */
map<uint32_t, NextHopGroupFull> nhgFullA = {
        { ribIDGroupB, nhgObjB },
        { ribIDLeafC, nhgObjC },
        { ribIDLeafD, nhgObjD }
};
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(nhgFullA,
                                                     { { ribIDGroupB, 11 }, { ribIDLeafC, 11 }, { ribIDLeafD, 11 } },
                                                     { { ribIDGroupB, 2 }, { ribIDLeafC, 0 }, { ribIDLeafD, 0 } },
                                                     { ribIDGroupB, ribIDLeafC, ribIDLeafD }, {}, ribIDParentA);
nhgObjA.type = fib::NEXTHOP_TYPE_INVALID;
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_UNSPEC), 0);

RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDParentA);
ASSERT_NE(entryA, nullptr);
ASSERT_EQ(entryA->hasSonicPICObj(), true);

/* A's PIC object must contain only the leaf members, never the group B */
SonicPICContentEntry *picA = m_nhgmgr->getSonicPICByRIBID(ribIDParentA);
ASSERT_NE(picA, nullptr);
SonicPICContentObject objA = picA->getObj();
ASSERT_EQ(objA.groupMember.size(), 2u);
ASSERT_NE(objA.groupMember.find(idWeightPair(sonicObjectID(picC->getSonicPicContentObjIdNum()), nhgWeight(11))),
          objA.groupMember.end());
ASSERT_NE(objA.groupMember.find(idWeightPair(sonicObjectID(picD->getSonicPicContentObjIdNum()), nhgWeight(11))),
          objA.groupMember.end());
ASSERT_EQ(objA.groupMember.find(idWeightPair(sonicObjectID(picB->getSonicPicContentObjIdNum()), nhgWeight(11))),
          objA.groupMember.end());

std::string nexthops, vpnsids;
ASSERT_EQ(m_picContextTable->hget(to_string(picA->getSonicPicContentObjIdNum()), "nexthop", nexthops), true);
ASSERT_EQ(m_picContextTable->hget(to_string(picA->getSonicPicContentObjIdNum()), "vpn_sid", vpnsids), true);
ASSERT_EQ(nexthops, "fc00:c::1,fc00:d::1");
ASSERT_EQ(vpnsids, "3::3,4::4");

/* Cleanup */
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDParentA), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDGroupB), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDLeafC), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDLeafD), 0);
}

/*
 * Test: single SRv6 VPN NHG without NEXTHOP_GROUP_RECEIVED_FROM_EXTERNAL.
 * Expect: entry is created in RIB table and marked as SRv6,
 *         but NO PIC object and NO sonic NHG object are created.
 */
TEST_F(FpmSyncdNhgMgr, SingleSRv6VPNWithoutReceivedFlag)
{
uint32_t ribID = 10;

NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribID);
nhgObj.nhg_flags = 0;
nhgObj.depends.resize(0);
nhgObj.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET6), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_EQ(entry->isSRv6Nhg(), true);
ASSERT_EQ(entry->hasSonicPICObj(), false);
ASSERT_EQ(entry->needCreateSonicObject(), false);

ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);

uint32_t sonicObjID = entry->getSonicObjID().id;
std::string nexthops;
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjID), "nexthop", nexthops), false);

std::vector<FieldValueTuple> fvs;
ASSERT_EQ(m_picContextTable->get(to_string(sonicObjID), fvs), false);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
}

/*
 * Test: multi NHG whose SRv6 members lack the received flag.
 * The parent multi NHG inherits m_is_srv6_nhg=true from members,
 * but since members have no PIC objects, the parent should also
 * skip creating PIC and sonic NHG objects.
 */
TEST_F(FpmSyncdNhgMgr, MultiNHGWithSRv6MembersWithoutReceivedFlag)
{
uint32_t ribIDA = 20;
uint32_t ribIDB = 18;
uint32_t ribIDC = 19;

NextHopGroupFull nhgObjB = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribIDB);
NextHopGroupFull nhgObjC = createSingleSRv6VPNNextHopNHGFull("2::2", "c::c", "e::e", ribIDC);
nhgObjB.nhg_flags = 0;
nhgObjC.nhg_flags = 0;
nhgObjB.depends.resize(0);
nhgObjC.depends.resize(0);
nhgObjB.nh_grp_full_list.resize(0);
nhgObjC.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);

RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC);
ASSERT_NE(entryB, nullptr);
ASSERT_NE(entryC, nullptr);
ASSERT_EQ(entryB->isSRv6Nhg(), true);
ASSERT_EQ(entryC->isSRv6Nhg(), true);
ASSERT_EQ(entryB->hasSonicPICObj(), false);
ASSERT_EQ(entryC->hasSonicPICObj(), false);

map<uint32_t, NextHopGroupFull> nhgFullA = {
        { ribIDB, nhgObjB },
        { ribIDC, nhgObjC }
};
vector<uint32_t> dependsA = { ribIDB, ribIDC };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(
        nhgFullA,
        { { ribIDB, 12 }, { ribIDC, 10 } },
        { { ribIDB, 0 }, { ribIDC, 0 } },
        dependsA, {}, ribIDA);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);

RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
ASSERT_EQ(entryA->isSRv6Nhg(), true);
ASSERT_EQ(entryA->hasSonicPICObj(), false);
ASSERT_EQ(entryA->needCreateSonicObject(), false);

ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribIDA), nullptr);

uint32_t sonicObjIDA = entryA->getSonicObjID().id;
std::string nexthops;
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), false);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDA), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), nullptr);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDB), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDC), 0);
}

/*
 * Test: mixed scenario where one SRv6 member has the received flag
 * and another does not. Only the received member carries a PIC object,
 * so programming the group would silently drop the other member; the
 * add must be rejected instead.
 */
TEST_F(FpmSyncdNhgMgr, MultiNHGWithMixedSRv6ReceivedFlagRejected)
{
uint32_t ribIDA = 30;
uint32_t ribIDB = 28;
uint32_t ribIDC = 29;

NextHopGroupFull nhgObjB = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribIDB);
nhgObjB.depends.resize(0);
nhgObjB.nh_grp_full_list.resize(0);

NextHopGroupFull nhgObjC = createSingleSRv6VPNNextHopNHGFull("2::2", "c::c", "e::e", ribIDC);
nhgObjC.nhg_flags = 0;
nhgObjC.depends.resize(0);
nhgObjC.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);

RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC);
ASSERT_NE(entryB, nullptr);
ASSERT_NE(entryC, nullptr);
ASSERT_EQ(entryB->hasSonicPICObj(), true);
ASSERT_EQ(entryC->hasSonicPICObj(), false);

map<uint32_t, NextHopGroupFull> nhgFullA = {
        { ribIDB, nhgObjB },
        { ribIDC, nhgObjC }
};
vector<uint32_t> dependsA = { ribIDB, ribIDC };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(
        nhgFullA,
        { { ribIDB, 12 }, { ribIDC, 10 } },
        { { ribIDB, 0 }, { ribIDC, 0 } },
        dependsA, {}, ribIDA);

/* The group cannot be represented; it must fail instead of dropping C. */
ASSERT_NE(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);

ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), nullptr);
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribIDA), nullptr);

/* Members are untouched by the rejected parent. */
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB), entryB);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC), entryC);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDB), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDC), 0);
}

/*
 * Test: SRv6 VPN member mixed with a plain IP member. Only the SRv6
 * member has a PIC object, so a PIC group would silently lose the plain
 * member; the add must be rejected.
 */
TEST_F(FpmSyncdNhgMgr, SRv6GroupWithPlainIPMemberRejected)
{
uint32_t ribIDA = 33;
uint32_t ribIDSrv6 = 31;
uint32_t ribIDPlain = 32;

NextHopGroupFull nhgObjSrv6 = createSingleSRv6VPNNextHopNHGFull("3::3", "a::a", "fc00:a::1", ribIDSrv6);
nhgObjSrv6.depends.resize(0);
nhgObjSrv6.nh_grp_full_list.resize(0);

NextHopGroupFull nhgObjPlain = createSingleIPv6NextHopNHGFull("fc00:9::1", "fc00:99::1", ribIDPlain);
nhgObjPlain.depends.resize(0);
nhgObjPlain.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjSrv6, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjPlain, AF_INET6), 0);

ASSERT_NE(m_nhgmgr->getSonicPICByRIBID(ribIDSrv6), nullptr);
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribIDPlain), nullptr);

map<uint32_t, NextHopGroupFull> nhgFullA = {
        { ribIDSrv6, nhgObjSrv6 },
        { ribIDPlain, nhgObjPlain }
};
vector<uint32_t> dependsA = { ribIDSrv6, ribIDPlain };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(
        nhgFullA,
        { { ribIDSrv6, 10 }, { ribIDPlain, 20 } },
        { { ribIDSrv6, 0 }, { ribIDPlain, 0 } },
        dependsA, {}, ribIDA);
nhgObjA.type = fib::NEXTHOP_TYPE_INVALID;

ASSERT_NE(m_nhgmgr->addNHGFull(nhgObjA, AF_UNSPEC), 0);

ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), nullptr);
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribIDA), nullptr);

/* Members are untouched by the rejected parent. */
ASSERT_NE(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDSrv6), nullptr);
ASSERT_NE(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDPlain), nullptr);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDSrv6), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDPlain), 0);
}

/*
 * Test: Two SRv6 VPN entries with different VPN SIDs but same gateway/segSrc
 * share one sonic NHG (since NHG key comparison skips vpnSid for NORMAL type),
 * while each has its own PIC object. Deleting one reduces refCount; deleting
 * all removes the shared NHG DB record.
 */
TEST_F(FpmSyncdNhgMgr, SharedSonicNHGReuse)
{
uint32_t ribIDA = 40;
uint32_t ribIDB = 41;

NextHopGroupFull nhgObjA = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribIDA);
nhgObjA.depends.resize(0);
nhgObjA.nh_grp_full_list.resize(0);

NextHopGroupFull nhgObjB = createSingleSRv6VPNNextHopNHGFull("2::2", "a::a", "b::b", ribIDB);
nhgObjB.depends.resize(0);
nhgObjB.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);

RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
ASSERT_NE(entryA, nullptr);
ASSERT_NE(entryB, nullptr);

uint32_t sonicObjIDA = entryA->getSonicObjID().id;
uint32_t sonicObjIDB = entryB->getSonicObjID().id;
ASSERT_EQ(sonicObjIDA, sonicObjIDB);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);

ASSERT_EQ(entryA->hasSonicPICObj(), true);
ASSERT_EQ(entryB->hasSonicPICObj(), true);
SonicPICContentEntry *picA = m_nhgmgr->getSonicPICByRIBID(ribIDA);
SonicPICContentEntry *picB = m_nhgmgr->getSonicPICByRIBID(ribIDB);
ASSERT_NE(picA, nullptr);
ASSERT_NE(picB, nullptr);
uint32_t picObjIDA = picA->getSonicPicContentObjId().id;
uint32_t picObjIDB = picB->getSonicPicContentObjId().id;
ASSERT_NE(picObjIDA, picObjIDB);

std::string picNexhopsA, picVpnSidA, picNexhopsB, picVpnSidB;
ASSERT_EQ(m_picContextTable->hget(to_string(picObjIDA), "nexthop", picNexhopsA), true);
ASSERT_EQ(m_picContextTable->hget(to_string(picObjIDA), "vpn_sid", picVpnSidA), true);
ASSERT_EQ(picNexhopsA, "b::b");
ASSERT_EQ(picVpnSidA, "1::1");
ASSERT_EQ(m_picContextTable->hget(to_string(picObjIDB), "nexthop", picNexhopsB), true);
ASSERT_EQ(m_picContextTable->hget(to_string(picObjIDB), "vpn_sid", picVpnSidB), true);
ASSERT_EQ(picNexhopsB, "b::b");
ASSERT_EQ(picVpnSidB, "2::2");

std::string nexthops;
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);
ASSERT_EQ(nexthops, "b::b");

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDA), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), nullptr);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDA), "nexthop", nexthops), true);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDB), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB), nullptr);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDA), false);
std::vector<FieldValueTuple> fvs;
ASSERT_EQ(m_nextHopTable->get(to_string(sonicObjIDA), fvs), false);
}


TEST_F(FpmSyncdNhgMgr, DuplicateAddWithKeyChangeIgnored)
{
uint32_t ribIDB = 61;
uint32_t ribIDC = 62;
uint32_t ribIDD = 63;
uint32_t ribIDA = 64;

NextHopGroupFull nhgObjB = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribIDB);
nhgObjB.depends.resize(0);
nhgObjB.nh_grp_full_list.resize(0);
NextHopGroupFull nhgObjC = createSingleSRv6VPNNextHopNHGFull("2::2", "c::c", "d::d", ribIDC);
nhgObjC.depends.resize(0);
nhgObjC.nh_grp_full_list.resize(0);
NextHopGroupFull nhgObjD = createSingleSRv6VPNNextHopNHGFull("3::3", "e::e", "f::f", ribIDD);
nhgObjD.depends.resize(0);
nhgObjD.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjD, AF_INET6), 0);

RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC);
RIBNHGEntry *entryD = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDD);
ASSERT_NE(entryB, nullptr);
ASSERT_NE(entryC, nullptr);
ASSERT_NE(entryD, nullptr);
ASSERT_EQ(entryB->hasSonicPICObj(), true);
ASSERT_EQ(entryC->hasSonicPICObj(), true);
ASSERT_EQ(entryD->hasSonicPICObj(), true);

map<uint32_t, NextHopGroupFull> nhgFullA = {
        { ribIDB, nhgObjB },
        { ribIDC, nhgObjC }
};
vector<uint32_t> dependsA = { ribIDB, ribIDC };
NextHopGroupFull nhgObjA = createMultiNextHopNHGFull(
        nhgFullA,
        { { ribIDB, 10 }, { ribIDC, 20 } },
        { { ribIDB, 0 }, { ribIDC, 0 } },
        dependsA, {}, ribIDA);
nhgObjA.nhg_flags = NEXTHOP_GROUP_RECEIVED_FROM_EXTERNAL;

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjA, AF_INET6), 0);

RIBNHGEntry *entryA = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA);
ASSERT_NE(entryA, nullptr);
ASSERT_EQ(entryA->needCreateSonicObject(), true);
uint32_t sonicObjIDOld = entryA->getSonicObjID().id;
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDOld), true);
std::vector<FieldValueTuple> nhgFields, picFields;
const uint32_t picId = entryA->getSonicPICObjIDNum();
ASSERT_TRUE(m_nextHopTable->get(to_string(sonicObjIDOld), nhgFields));
ASSERT_TRUE(m_picContextTable->get(to_string(picId), picFields));
const auto group = entryA->getGroup();
const auto depends = entryA->getDependsID();

map<uint32_t, NextHopGroupFull> nhgFullANew = {
        { ribIDC, nhgObjC },
        { ribIDD, nhgObjD }
};
vector<uint32_t> dependsANew = { ribIDC, ribIDD };
NextHopGroupFull nhgObjANew = createMultiNextHopNHGFull(
        nhgFullANew,
        { { ribIDC, 20 }, { ribIDD, 30 } },
        { { ribIDC, 0 }, { ribIDD, 0 } },
        dependsANew, {}, ribIDA);
nhgObjANew.nhg_flags = NEXTHOP_GROUP_RECEIVED_FROM_EXTERNAL;

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjANew, AF_INET6), 0);

ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDA), entryA);
ASSERT_EQ(entryA->getSonicObjID().id, sonicObjIDOld);
ASSERT_EQ(entryA->getSonicPICObjIDNum(), picId);
ASSERT_EQ(entryA->getGroup(), group);
ASSERT_EQ(entryA->getDependsID(), depends);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDOld), true);
std::vector<FieldValueTuple> actual;
ASSERT_TRUE(m_nextHopTable->get(to_string(sonicObjIDOld), actual));
ASSERT_EQ(actual, nhgFields);
ASSERT_TRUE(m_picContextTable->get(to_string(picId), actual));
ASSERT_EQ(actual, picFields);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDA), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDB), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDC), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDD), 0);
}

TEST_F(FpmSyncdNhgMgr, SharedNHGRefCountWithDuplicateAdd)
{
uint32_t ribIDB1 = 70;
uint32_t ribIDB2 = 71;
uint32_t ribIDC1 = 72;
uint32_t ribIDC2 = 73;
uint32_t ribIDB = 74;
uint32_t ribIDC = 75;
uint32_t ribIDD = 76;

/* Step 1: Create 4 received SRv6 NHGs */
NextHopGroupFull nhgObjB1 = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b1::b1", ribIDB1);
nhgObjB1.depends.resize(0);
nhgObjB1.nh_grp_full_list.resize(0);
NextHopGroupFull nhgObjB2 = createSingleSRv6VPNNextHopNHGFull("2::2", "a::a", "b2::b2", ribIDB2);
nhgObjB2.depends.resize(0);
nhgObjB2.nh_grp_full_list.resize(0);
NextHopGroupFull nhgObjC1 = createSingleSRv6VPNNextHopNHGFull("3::3", "a::a", "c1::c1", ribIDC1);
nhgObjC1.depends.resize(0);
nhgObjC1.nh_grp_full_list.resize(0);
NextHopGroupFull nhgObjC2 = createSingleSRv6VPNNextHopNHGFull("4::4", "a::a", "c2::c2", ribIDC2);
nhgObjC2.depends.resize(0);
nhgObjC2.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB1, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB2, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC1, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC2, AF_INET6), 0);

RIBNHGEntry *entryB1 = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB1);
RIBNHGEntry *entryB2 = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB2);
RIBNHGEntry *entryC1 = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC1);
RIBNHGEntry *entryC2 = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC2);
ASSERT_NE(entryB1, nullptr);
ASSERT_NE(entryB2, nullptr);
ASSERT_NE(entryC1, nullptr);
ASSERT_NE(entryC2, nullptr);
ASSERT_EQ(entryB1->hasSonicPICObj(), true);
ASSERT_EQ(entryB2->hasSonicPICObj(), true);
ASSERT_EQ(entryC1->hasSonicPICObj(), true);
ASSERT_EQ(entryC2->hasSonicPICObj(), true);

/* Step 2: Create non-received multi NHG B (members B1,B2) and C (members C1,C2) */
map<uint32_t, NextHopGroupFull> nhgFullB = {
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
vector<uint32_t> dependsB = { ribIDB1, ribIDB2 };
NextHopGroupFull nhgObjB = createMultiNextHopNHGFull(
        nhgFullB,
        { { ribIDB1, 1 }, { ribIDB2, 1 } },
        { { ribIDB1, 0 }, { ribIDB2, 0 } },
        dependsB, {}, ribIDB);

map<uint32_t, NextHopGroupFull> nhgFullC = {
        { ribIDC1, nhgObjC1 },
        { ribIDC2, nhgObjC2 }
};
vector<uint32_t> dependsC = { ribIDC1, ribIDC2 };
NextHopGroupFull nhgObjC = createMultiNextHopNHGFull(
        nhgFullC,
        { { ribIDC1, 1 }, { ribIDC2, 1 } },
        { { ribIDC1, 0 }, { ribIDC2, 0 } },
        dependsC, {}, ribIDC);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjB, AF_INET6), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjC, AF_INET6), 0);

RIBNHGEntry *entryB = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB);
RIBNHGEntry *entryC = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDC);
ASSERT_NE(entryB, nullptr);
ASSERT_NE(entryC, nullptr);
ASSERT_EQ(entryB->needCreateSonicObject(), true);
ASSERT_EQ(entryC->needCreateSonicObject(), true);
uint32_t sonicObjIDB = entryB->getSonicObjID().id;
uint32_t sonicObjIDC = entryC->getSonicObjID().id;
ASSERT_NE(sonicObjIDB, sonicObjIDC);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDC), true);

std::string nexthops, weights;
vector<string> nexthopResults, weightResults;
map<string, string> expectedNexthopB = { { "b1::b1", "1" }, { "b2::b2", "1" } };
map<string, string> expectedNexthopC = { { "c1::c1", "1" }, { "c2::c2", "1" } };

ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "weight", weights), true);
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), 2);
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopB.find(nexthopResults[i]), expectedNexthopB.end());
ASSERT_EQ(weightResults[i], expectedNexthopB.find(nexthopResults[i])->second);
}

ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDC), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDC), "weight", weights), true);
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), 2);
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopC.find(nexthopResults[i]), expectedNexthopC.end());
ASSERT_EQ(weightResults[i], expectedNexthopC.find(nexthopResults[i])->second);
}

/* Step 3: Create non-received multi NHG D (members B1,B2) - shares B's sonic NHG */
map<uint32_t, NextHopGroupFull> nhgFullD = {
        { ribIDB1, nhgObjB1 },
        { ribIDB2, nhgObjB2 }
};
vector<uint32_t> dependsD = { ribIDB1, ribIDB2 };
NextHopGroupFull nhgObjD = createMultiNextHopNHGFull(
        nhgFullD,
        { { ribIDB1, 1 }, { ribIDB2, 1 } },
        { { ribIDB1, 0 }, { ribIDB2, 0 } },
        dependsD, {}, ribIDD);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjD, AF_INET6), 0);

RIBNHGEntry *entryD = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDD);
ASSERT_NE(entryD, nullptr);
ASSERT_EQ(entryD->needCreateSonicObject(), false);
uint32_t sonicObjIDD = entryD->getSonicObjID().id;
ASSERT_EQ(sonicObjIDD, sonicObjIDB);
ASSERT_EQ(entryD->hasSonicPICObj(), true);
SonicPICContentEntry *picEntryB = m_nhgmgr->getSonicPICByRIBID(ribIDB);
SonicPICContentEntry *picEntryD = m_nhgmgr->getSonicPICByRIBID(ribIDD);
ASSERT_NE(picEntryB, nullptr);
ASSERT_NE(picEntryD, nullptr);
uint32_t picObjIDB = picEntryB->getSonicPicContentObjId().id;
uint32_t picObjIDD = picEntryD->getSonicPicContentObjId().id;
ASSERT_NE(picObjIDB, picObjIDD);

/* Step 4: Re-add B with members {C1,C2} - ignored */
map<uint32_t, NextHopGroupFull> nhgFullBNew = {
        { ribIDC1, nhgObjC1 },
        { ribIDC2, nhgObjC2 }
};
vector<uint32_t> dependsBNew = { ribIDC1, ribIDC2 };
NextHopGroupFull nhgObjBNew = createMultiNextHopNHGFull(
        nhgFullBNew,
        { { ribIDC1, 1 }, { ribIDC2, 1 } },
        { { ribIDC1, 0 }, { ribIDC2, 0 } },
        dependsBNew, {}, ribIDB);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjBNew, AF_INET6), 0);

ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB), entryB);
ASSERT_EQ(entryB->getSonicObjID().id, sonicObjIDB);
ASSERT_EQ(getCreatedSharedNhgMap().at(entryB->getSonicNHGObjectKey()).refCount, 2u);
ASSERT_EQ(getCreatedSharedNhgMap().at(entryC->getSonicNHGObjectKey()).refCount, 1u);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDC), true);

ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "weight", weights), true);
nexthopResults = splitResults(nexthops, ",");
weightResults = splitResults(weights, ",");
ASSERT_EQ(nexthopResults.size(), 2);
ASSERT_EQ(nexthopResults.size(), weightResults.size());
for (size_t i = 0; i < nexthopResults.size(); i++)
{
ASSERT_NE(expectedNexthopB.find(nexthopResults[i]), expectedNexthopB.end());
ASSERT_EQ(weightResults[i], expectedNexthopB.find(nexthopResults[i])->second);
}

/* Step 5: Delete B - {B1,B2} shared NHG still alive (D uses it) */
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDB), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDB), nullptr);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), true);
ASSERT_EQ(m_nextHopTable->hget(to_string(sonicObjIDB), "nexthop", nexthops), true);

/* Step 6: Delete D - {B1,B2} shared NHG deleted */
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDD), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDD), nullptr);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDB), false);
std::vector<FieldValueTuple> fvs;
ASSERT_EQ(m_nextHopTable->get(to_string(sonicObjIDB), fvs), false);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDC), true);
ASSERT_TRUE(m_nextHopTable->get(to_string(sonicObjIDC), fvs));

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDC), 0);
ASSERT_EQ(m_nhgmgr->isSonicNHGIDInUsed(sonicObjIDC), false);
ASSERT_FALSE(m_nextHopTable->get(to_string(sonicObjIDC), fvs));
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDB1), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDB2), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDC1), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDC2), 0);
}

/*
 * Test: Deleting a non-existent NHG returns 0 (not an error).
 */
TEST_F(FpmSyncdNhgMgr, DeleteNonExistentNHG)
{
ASSERT_EQ(m_nhgmgr->delNHGFull(99999), 0);
}

/*
 * Test: seg_src field is correctly stored in PIC_CONTEXT_TABLE.
 */
TEST_F(FpmSyncdNhgMgr, SegSrcInPICContextTable)
{
uint32_t ribID = 70;

NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull("1::1", "a::a", "b::b", ribID);
nhgObj.depends.resize(0);
nhgObj.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET6), 0);

SonicPICContentEntry *picEntry = m_nhgmgr->getSonicPICByRIBID(ribID);
ASSERT_NE(picEntry, nullptr);
uint32_t sonicPICObjID = picEntry->getSonicPicContentObjId().id;

std::string segSrc;
ASSERT_EQ(m_picContextTable->hget(to_string(sonicPICObjID), "seg_src", segSrc), true);
ASSERT_EQ(segSrc, "a::a");

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: enableNHG/disableNHG toggle the enable status of RIBNHGEntry.
 */
TEST_F(FpmSyncdNhgMgr, EnableDisableNHG)
{
uint32_t ribID = 71;

NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_EQ(entry->getNhgEnableStatus(), true);

entry->disableNHG();
ASSERT_EQ(entry->getNhgEnableStatus(), false);

entry->enableNHG();
ASSERT_EQ(entry->getNhgEnableStatus(), true);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: Adding a multi NHG that references a non-existent group member should fail.
 */
TEST_F(FpmSyncdNhgMgr, AddWithInvalidGroupMember)
{
uint32_t ribIDMember = 80;
uint32_t ribIDParent = 81;
uint32_t ribIDGhost = 82; // never added to the RIB table

NextHopGroupFull nhgObjMember = createSingleIPv4NextHopNHGFull("10.0.0.1", "10.0.0.100", ribIDMember);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjMember, AF_INET), 0);

// Create a multi NHG that depends on ribIDMember (exists) and ribIDGhost (does not exist)
map<uint32_t, NextHopGroupFull> nhgFullParent = {
        { ribIDMember, nhgObjMember },
        { ribIDGhost, nhgObjMember } // reuse struct but with ghost ID
};
// Fix the id in the second entry to match the ghost
NextHopGroupFull nhgObjGhost = createSingleIPv4NextHopNHGFull("10.0.0.2", "10.0.0.200", ribIDGhost);
nhgFullParent[ribIDGhost] = nhgObjGhost;

vector<uint32_t> dependsParent = { ribIDMember, ribIDGhost };
NextHopGroupFull nhgObjParent = createMultiNextHopNHGFull(
        nhgFullParent,
        { { ribIDMember, 10 }, { ribIDGhost, 20 } },
        { { ribIDMember, 0 }, { ribIDGhost, 0 } },
        dependsParent, {}, ribIDParent);

// addNHGFull should fail because ribIDGhost is not in the RIB table
ASSERT_NE(m_nhgmgr->addNHGFull(nhgObjParent, AF_INET), 0);

// Parent should not exist in the table
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDParent), nullptr);

// Cleanup
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDMember), 0);
}

/*
 * Test: Multi NHG with only one resolved member sets m_is_single=true
 * and does NOT create a sonic NHG object.
 */
TEST_F(FpmSyncdNhgMgr, SingleMemberMultiNHG)
{
uint32_t ribIDMember1 = 85;
uint32_t ribIDMember2 = 86;
uint32_t ribIDParent = 87;

// Add two singleton members
NextHopGroupFull nhgObjMember1 = createSingleIPv4NextHopNHGFull("10.1.0.1", "10.1.0.100", ribIDMember1);
NextHopGroupFull nhgObjMember2 = createSingleIPv4NextHopNHGFull("10.1.0.2", "10.1.0.200", ribIDMember2);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjMember1, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjMember2, AF_INET), 0);

// Create parent multi NHG where member1 has num_direct=0 (resolved)
// and member2 has num_direct=1 (not resolved)
// So only one member resolves -> m_is_single=true
map<uint32_t, NextHopGroupFull> nhgFullParent = {
        { ribIDMember1, nhgObjMember1 },
        { ribIDMember2, nhgObjMember2 }
};
vector<uint32_t> dependsParent = { ribIDMember1, ribIDMember2 };
NextHopGroupFull nhgObjParent = createMultiNextHopNHGFull(
        nhgFullParent,
        { { ribIDMember1, 10 }, { ribIDMember2, 20 } },
        { { ribIDMember1, 0 }, { ribIDMember2, 1 } }, // member2 num_direct=1 -> not resolved
        dependsParent, {}, ribIDParent);
nhgObjParent.type = fib::NEXTHOP_TYPE_INVALID;

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjParent, AF_UNSPEC), 0);

RIBNHGEntry *entryParent = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDParent);
ASSERT_NE(entryParent, nullptr);
EXPECT_THAT(getRibEntryFvVector(entryParent), UnorderedElementsAre(
    FieldValueTuple("nexthop", "10.1.0.1"), FieldValueTuple("ifname", nhgObjMember1.ifname),
    FieldValueTuple("weight", "10")));
// m_is_single should be true since only one member resolved
ASSERT_EQ(entryParent->needCreateSonicObject(), false);
// No sonic NHG ID allocated
ASSERT_EQ(entryParent->getSonicObjID().id, 0u);

// Cleanup
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDParent), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDMember1), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDMember2), 0);
}

/*
 * Test: non-SRv6 NHG with received flag should not create sonic NHG or PIC objects.
 * Covers add, duplicate add, and delete.
 */
TEST_F(FpmSyncdNhgMgr, NonSRv6ReceivedFlagNHG)
{
uint32_t ribID = 50;

NextHopGroupFull nhgObj = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhgObj.nhg_flags = NEXTHOP_GROUP_RECEIVED_FROM_EXTERNAL;
nhgObj.depends.resize(0);
nhgObj.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET6), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_EQ(entry->isSRv6Nhg(), false);
ASSERT_EQ(entry->hasSonicPICObj(), false);
ASSERT_EQ(entry->needCreateSonicObject(), false);
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);

// Duplicate add with different gateway is ignored
NextHopGroupFull nhgObjDup = createSingleIPv6NextHopNHGFull("fc00::2", "fc00::200", ribID);
nhgObjDup.nhg_flags = NEXTHOP_GROUP_RECEIVED_FROM_EXTERNAL;
nhgObjDup.depends.resize(0);
nhgObjDup.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObjDup, AF_INET6), 0);

ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), entry);
ASSERT_EQ(entry->getNextHopStr(), "fc00::1");
ASSERT_EQ(entry->isSRv6Nhg(), false);
ASSERT_EQ(entry->hasSonicPICObj(), false);
ASSERT_EQ(entry->needCreateSonicObject(), false);
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);

// Delete
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
}

/*
 * Test: RIBNHGTable::addEntry returns error when NHG ID already exists.
 */
TEST_F(FpmSyncdNhgMgr, DuplicateAddEntry)
{
NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", 100);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

// NHGMgr::addNHGFull ignores an existing ID before reaching the table,
// so exercise RIBNHGTable::addEntry directly
ASSERT_EQ(getRibNhgTable()->addEntry(nhgObj, AF_INET), -1);

ASSERT_EQ(m_nhgmgr->delNHGFull(100), 0);
}

TEST_F(FpmSyncdNhgMgr, DeleteEntryWithNoSonicNHGID)
{
uint32_t ribID = 60;
NextHopGroupFull nhgObj = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhgObj.nhg_flags = NEXTHOP_GROUP_RECEIVED_FROM_EXTERNAL;
nhgObj.depends.resize(0);
nhgObj.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET6), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_EQ(entry->getSonicObjID().id, 0u);
ASSERT_FALSE(entry->isSharedSonicNHG());

testing_db::resetOperationCounters();
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
EXPECT_EQ(testing_db::getProducerDelCount(APP_NEXTHOP_GROUP_TABLE_NAME), 0u);
}

/*
 * Test: delNHGFull for a non-existent NHG ID returns 0 (not an error).
 */
TEST_F(FpmSyncdNhgMgr, DeleteNonExistentNHGReturnsZero)
{
ASSERT_EQ(m_nhgmgr->delNHGFull(99999), 0);
}

/*
 * Test: SonicPICContentTable::addEntry returns error for duplicate entry.
 */
TEST_F(FpmSyncdNhgMgr, SonicPICContentTableDuplicateAdd)
{
// First, add a valid SRv6 VPN NHG to create a PIC content entry
uint32_t ribID = 70;
NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull(
        "fc00::1", "fc00::100", "fc00::200", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_TRUE(entry->hasSonicPICObj());

uint32_t picID = entry->getSonicPICObjID().id;
ASSERT_NE(picID, 0u);
SonicPICContentEntry *picEntry = getSonicPICTable()->getEntry(
        SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, picID);
ASSERT_NE(picEntry, nullptr);
const auto originalFields = picEntry->getFvVector();
std::vector<FieldValueTuple> fvs;
ASSERT_TRUE(m_picContextTable->get(to_string(picID), fvs));
EXPECT_THAT(fvs, UnorderedElementsAreArray(originalFields));

// Try to add a duplicate SonicPICContentObject with the same type and id
SonicPICContentObject dupObj;
dupObj.type = SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT;
dupObj.sonicID = sonicObjectID(picID);
dupObj.nexthop = "10.0.0.2";
dupObj.vpnSid = "fc00::2";
dupObj.segSrc = "fc00::200";
ASSERT_EQ(getSonicPICTable()->addEntry(dupObj), -1);
EXPECT_EQ(getSonicPICTable()->getEntry(dupObj.type, dupObj.sonicID), picEntry);
EXPECT_THAT(picEntry->getFvVector(), UnorderedElementsAreArray(originalFields));
fvs.clear();
ASSERT_TRUE(m_picContextTable->get(to_string(picID), fvs));
EXPECT_THAT(fvs, UnorderedElementsAreArray(originalFields));
EXPECT_EQ(entry->getSonicPICObjID().id, picID);
EXPECT_TRUE(m_nhgmgr->isSonicPICIDInUsed(dupObj.type, picID));

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: addEntry fails when a group member PIC object is missing, and no
 * PIC_CONTEXT_TABLE row is created for the incomplete group.
 */
TEST_F(FpmSyncdNhgMgr, SonicPICContentAddEntryFailsWhenGroupMemberMissing)
{
SonicPICContentObject obj;
obj.type = SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT;
obj.sonicID = sonicObjectID(700);
obj.groupMember.insert(std::make_pair(701u, 1u));

ASSERT_EQ(getSonicPICTable()->addEntry(obj), -1);
ASSERT_EQ(getSonicPICTable()->getEntry(SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, sonicObjectID(700)), nullptr);
std::vector<FieldValueTuple> fvs;
ASSERT_FALSE(m_picContextTable->get("700", fvs));
}


/*
 * Test: SonicPICContentTable::delEntry with default (unsupported) type.
 */
TEST_F(FpmSyncdNhgMgr, SonicPICContentTableDeleteUnsupportedType)
{
getSonicPICTable()->delEntry(static_cast<sonicNhgObjType>(99), 1);
}

/*
 * Test: SonicPICContentTable::getEntry with default (unsupported) type returns nullptr.
 */
TEST_F(FpmSyncdNhgMgr, SonicPICContentTableGetEntryUnsupportedType)
{
SonicPICContentEntry *entry = getSonicPICTable()->getEntry(
        static_cast<sonicNhgObjType>(99), 1);
ASSERT_EQ(entry, nullptr);
}

/*
 * Test: SonicIDMgr::allocateID and freeID with unsupported type.
 * getAllocator returns nullptr for unknown types.
 */
TEST_F(FpmSyncdNhgMgr, SonicIDMgrUnsupportedType)
{
sonicObjectID id = getSonicIdManager().allocateID(static_cast<sonicNhgObjType>(99));
ASSERT_EQ(id.id, 0u);

// freeID with unsupported type should not crash
getSonicIdManager().freeID(static_cast<sonicNhgObjType>(99), sonicObjectID(1));
}

/*
 * Test: SonicIDMgr::init with unsupported type returns error.
 */
TEST_F(FpmSyncdNhgMgr, SonicIDMgrInitUnsupportedType)
{
SonicIDMgr idMgr;
int ret = idMgr.init({static_cast<sonicNhgObjType>(99)});
ASSERT_EQ(ret, -1);
}

/*
 * Test: SonicNHGObjectKey comparison operators.
 */
TEST_F(FpmSyncdNhgMgr, SonicNHGObjectKeyComparison)
{
SonicNHGObjectKey key1;
key1.type = SONIC_NHG_OBJ_TYPE_NHG_NORMAL;
key1.nexthop = "10.0.0.1";
key1.ifName = "eth0";
key1.segSrc = "";
key1.vpnSid = "";

SonicNHGObjectKey key2 = key1;
ASSERT_TRUE(key1 == key2);
ASSERT_FALSE(key1 != key2);

// Different type
key2.type = SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT;
ASSERT_TRUE(key1 != key2);
ASSERT_TRUE(key1 < key2);

// Same type, different nexthop
key2 = key1;
key2.nexthop = "10.0.0.2";
ASSERT_TRUE(key1 != key2);

// SRv6 PIC type, compare vpnSid
key1.type = SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT;
key1.vpnSid = "fc00::1";
key2 = key1;
key2.vpnSid = "fc00::2";
ASSERT_TRUE(key1 != key2);

// Different ifName
key2 = key1;
key2.ifName = "eth1";
ASSERT_TRUE(key1 != key2);

// Different segSrc
key2 = key1;
key2.segSrc = "fc00::100";
ASSERT_TRUE(key1 != key2);

// Different groupMember size
key2 = key1;
key2.groupMember.insert(std::make_pair(1u, 10u));
ASSERT_TRUE(key1 != key2);

// Same groupMember content but different order (should be equal after sorting)
key1.groupMember.clear();
key1.groupMember.insert(std::make_pair(2u, 20u));
key1.groupMember.insert(std::make_pair(1u, 10u));
key2.groupMember.clear();
key2.groupMember.insert(std::make_pair(1u, 10u));
key2.groupMember.insert(std::make_pair(2u, 20u));
ASSERT_TRUE(key1 == key2);
}

/*
 * Test: RIBNHGTable::subSonicNHGObjectRef with non-existent key (early return).
 */
TEST_F(FpmSyncdNhgMgr, SubSonicNHGObjectRefNonExistentKey)
{
SonicNHGObjectKey key;
key.type = SONIC_NHG_OBJ_TYPE_NHG_NORMAL;
key.nexthop = "10.0.0.99";
// Should not crash, just return
getRibNhgTable()->subSonicNHGObjectRef(key);
}

/*
 * Test: RIBNHGTable::subSonicNHGObjectRef with refCount already at 0 (underflow protection).
 * Underflow indicates a reference accounting bug: the entry and the sonic
 * object are kept as-is (only an error is logged) so the bug is not masked.
 */
TEST_F(FpmSyncdNhgMgr, SubSonicNHGObjectRefUnderflow)
{
SonicNHGObjectKey key;
key.type = SONIC_NHG_OBJ_TYPE_NHG_NORMAL;
key.nexthop = "10.0.0.1";
key.ifName = "eth0";

// Manually insert with refCount = 0
getCreatedSharedNhgMap().insert(
        std::make_pair(key, SonicNHGObjectInfo(1, 0)));

// Should log error and keep the entry untouched
getRibNhgTable()->subSonicNHGObjectRef(key);

// Entry should still exist with refCount unchanged after underflow
auto it = getCreatedSharedNhgMap().find(key);
ASSERT_NE(it, getCreatedSharedNhgMap().end());
ASSERT_EQ(it->second.refCount, 0u);
}

/*
 * Test: RIBNHGTable::getCreatedSharedNHGObjectID returns 0 for non-existent key.
 */
TEST_F(FpmSyncdNhgMgr, GetCreatedSharedNHGObjectIDNotFound)
{
SonicNHGObjectKey key;
key.type = SONIC_NHG_OBJ_TYPE_NHG_NORMAL;
key.nexthop = "nonexistent";
ASSERT_EQ(getRibNhgTable()->getCreatedSharedNHGObjectID(key), 0);
}

/*
 * Test: RIBNHGTable::writeToDB returns error when fvVector is empty.
 * We create a received-flag NHG (no sonic obj created), then manipulate
 * the entry to have empty fvVector.
 */
TEST_F(FpmSyncdNhgMgr, WriteToDBEmptyFvVector)
{
uint32_t ribID = 80;
NextHopGroupFull nhgObj = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhgObj.nhg_flags = NEXTHOP_GROUP_RECEIVED_FROM_EXTERNAL;
nhgObj.depends.resize(0);
nhgObj.nh_grp_full_list.resize(0);

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET6), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);

// Clear fvVector to trigger the empty check
getRibEntryFvVector(entry).clear();
ASSERT_EQ(getRibNhgTable()->writeToDB(entry), -1);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: SonicPICContentTable::writeToDB returns error when fvVector is empty.
 */
TEST_F(FpmSyncdNhgMgr, SonicPICContentWriteToDBEmptyFvVector)
{
uint32_t ribID = 91;
NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull(
        "fc00::1", "fc00::100", "fc00::200", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
uint32_t picID = entry->getSonicPICObjID().id;
ASSERT_NE(picID, 0u);

SonicPICContentEntry *picEntry = getSonicPICTable()->getEntry(
        SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, picID);
ASSERT_NE(picEntry, nullptr);

// Clear fvVector to trigger empty check
getPicEntryFvVector(picEntry).clear();
ASSERT_EQ(getSonicPICTable()->writeToDB(picEntry), -1);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: SonicPICContentEntry::setEntry with unsupported type returns error.
 */
TEST_F(FpmSyncdNhgMgr, SonicPICContentEntrySetEntryUnsupportedType)
{
const auto picType = SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT;
SonicPICContentObject obj;
obj.sonicID = sonicObjectID(1);
obj.nexthop = "fc00::200";
obj.ifName = "Ethernet4";
obj.segSrc = "fc00::100";
obj.vpnSid = "fc00::1";
const std::vector<FieldValueTuple> expectedFields = {
        {"nexthop", obj.nexthop}, {"ifname", obj.ifName},
        {"seg_src", obj.segSrc}, {"vpn_sid", obj.vpnSid}};

for (auto type : {SONIC_NHG_OBJ_TYPE_NHG_NORMAL,
                  SONIC_NHG_OBJ_TYPE_MAX, static_cast<sonicNhgObjType>(99)})
{
    SCOPED_TRACE(static_cast<int>(type));
    obj.type = type;
    ASSERT_EQ(getSonicPICTable()->addEntry(obj), -1);
    EXPECT_EQ(getSonicPICTable()->getEntry(picType, obj.sonicID), nullptr);
    std::vector<FieldValueTuple> fvs;
    EXPECT_FALSE(m_picContextTable->get("1", fvs));

    obj.type = picType;
    ASSERT_EQ(getSonicPICTable()->addEntry(obj), 0);
    SonicPICContentEntry *picEntry = getSonicPICTable()->getEntry(picType, obj.sonicID);
    ASSERT_NE(picEntry, nullptr);
    EXPECT_EQ(picEntry->getType(), picType);
    EXPECT_EQ(picEntry->getSonicPicContentObjId(), obj.sonicID);
    EXPECT_THAT(picEntry->getFvVector(), UnorderedElementsAreArray(expectedFields));
    EXPECT_FALSE(m_picContextTable->get("1", fvs));
    ASSERT_EQ(getSonicPICTable()->writeToDB(picEntry), 0);
    fvs.clear();
    ASSERT_TRUE(m_picContextTable->get("1", fvs));
    EXPECT_THAT(fvs, UnorderedElementsAreArray(expectedFields));

    getSonicPICTable()->delEntry(picType, obj.sonicID);
    EXPECT_EQ(getSonicPICTable()->getEntry(picType, obj.sonicID), nullptr);
    fvs.clear();
    EXPECT_FALSE(m_picContextTable->get("1", fvs));
}
}

/*
 * Test: RIBNHGEntry::setEntry fails when group member does not exist in table.
 * Covers the "NextHop id in group not found" error path.
 */
TEST_F(FpmSyncdNhgMgr, SetEntryWithNonExistentGroupMember)
{
uint32_t ribIDMember = 200;
uint32_t ribIDParent = 201;

// Build a fake member NHG object to populate nh_grp_full_list,
// but do NOT add it to the manager — so isNHGExist(ribIDMember) returns false.
NextHopGroupFull fakeMember = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", ribIDMember);
std::map<uint32_t, NextHopGroupFull> nhgFullParent;
nhgFullParent[ribIDMember] = fakeMember;

NextHopGroupFull nhgObjParent = createMultiNextHopNHGFull(
        nhgFullParent,
        { { ribIDMember, 10 } },
        { { ribIDMember, 0 } },
        { ribIDMember }, {}, ribIDParent);

// This should fail because member ribIDMember doesn't exist in the table
ASSERT_NE(m_nhgmgr->addNHGFull(nhgObjParent, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribIDParent), nullptr);
}

/*
 * Test: SonicIDAllocator allocateID and freeID basic operations.
 */
TEST_F(FpmSyncdNhgMgr, SonicIDAllocatorBasicOps)
{
SonicIDAllocator allocator(APP_NEXTHOP_GROUP_TABLE_NAME);
sonicObjectID id1 = allocator.allocateID();
ASSERT_EQ(id1.id, 1u);
EXPECT_TRUE(allocator.isInUsed(id1));

sonicObjectID id2 = allocator.allocateID();
ASSERT_NE(id2.id, 0u);
ASSERT_NE(id1.id, id2.id);
EXPECT_TRUE(allocator.isInUsed(id2));

allocator.freeID(id1);
EXPECT_FALSE(allocator.isInUsed(id1));
EXPECT_TRUE(allocator.isInUsed(id2));

sonicObjectID id3 = allocator.allocateID();
ASSERT_NE(id3.id, 0u);
ASSERT_NE(id3.id, id2.id);
EXPECT_TRUE(allocator.isInUsed(id3));

allocator.freeID(id2);
allocator.freeID(id3);
EXPECT_FALSE(allocator.isInUsed(id2));
EXPECT_FALSE(allocator.isInUsed(id3));
}

/*
 * Test: allocateID skips the reserved id 0 when the counter wraps.
 */
TEST_F(FpmSyncdNhgMgr, SonicIDAllocatorSkipsZeroOnWrap)
{
SonicIDAllocator allocator(APP_NEXTHOP_GROUP_TABLE_NAME);
setAllocatorNextID(allocator, UINT32_MAX);
ASSERT_EQ(allocator.allocateID().id, UINT32_MAX);
setAllocatorNextID(allocator, UINT32_MAX);

sonicObjectID id = allocator.allocateID();
ASSERT_EQ(id.id, 1u);
EXPECT_TRUE(allocator.isInUsed(id));
EXPECT_FALSE(allocator.isInUsed(sonicObjectID(0)));
EXPECT_TRUE(allocator.isInUsed(sonicObjectID(UINT32_MAX)));

sonicObjectID next = allocator.allocateID();
ASSERT_EQ(next.id, 2u);
EXPECT_TRUE(allocator.isInUsed(next));
}

TEST_F(FpmSyncdNhgMgr, SonicIDMgrKeepsNHGAndPICAllocatorsIndependent)
{
auto &manager = getSonicIdManager();
const auto nhgType = SONIC_NHG_OBJ_TYPE_NHG_NORMAL;
const auto picType = SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT;
sonicObjectID nhgID = manager.allocateID(nhgType);
sonicObjectID picID = manager.allocateID(picType);
ASSERT_EQ(nhgID.id, 1u);
ASSERT_EQ(picID.id, 1u);
EXPECT_TRUE(manager.isSonicObjIDUsed(nhgType, nhgID));
EXPECT_TRUE(manager.isSonicObjIDUsed(picType, picID));

manager.freeID(nhgType, nhgID);
EXPECT_FALSE(manager.isSonicObjIDUsed(nhgType, nhgID));
EXPECT_TRUE(manager.isSonicObjIDUsed(picType, picID));

sonicObjectID nextNHGID = manager.allocateID(nhgType);
sonicObjectID nextPICID = manager.allocateID(picType);
ASSERT_EQ(nextNHGID.id, 2u);
ASSERT_EQ(nextPICID.id, 2u);
EXPECT_TRUE(manager.isSonicObjIDUsed(nhgType, nextNHGID));
EXPECT_TRUE(manager.isSonicObjIDUsed(picType, nextPICID));

manager.freeID(picType, picID);
manager.freeID(picType, nextPICID);
EXPECT_FALSE(manager.isSonicObjIDUsed(picType, picID));
EXPECT_FALSE(manager.isSonicObjIDUsed(picType, nextPICID));
EXPECT_TRUE(manager.isSonicObjIDUsed(nhgType, nextNHGID));

manager.freeID(nhgType, nextNHGID);
EXPECT_FALSE(manager.isSonicObjIDUsed(nhgType, nextNHGID));
}

/*
 * Test: RIBNHGTable::cleanUp properly clears all maps.
 */
TEST_F(FpmSyncdNhgMgr, RIBNHGTableCleanUp)
{
NextHopGroupFull nhgObj1 = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", 300);
NextHopGroupFull nhgObj2 = createSingleIPv4NextHopNHGFull("192.100.1.2", "120.0.0.2", 301);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj1, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj2, AF_INET), 0);

getRibNhgTable()->cleanUp();

ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(300), nullptr);
ASSERT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(301), nullptr);
}

/*
 * Test: SonicPICContentTable::cleanUp properly clears all entries.
 */
TEST_F(FpmSyncdNhgMgr, SonicPICContentTableCleanUp)
{
uint32_t ribID = 92;
NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull(
        "fc00::1", "fc00::100", "fc00::200", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
uint32_t picID = entry->getSonicPICObjID().id;
ASSERT_NE(picID, 0u);

getSonicPICTable()->cleanUp();

ASSERT_EQ(getSonicPICTable()->getEntry(
        SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, picID), nullptr);

// Clean up RIB side too
getRibNhgTable()->cleanUp();
}

/*
 * Test: isSonicNHGIDInUsed and isSonicPICIDInUsed checks.
 */
TEST_F(FpmSyncdNhgMgr, SonicIDInUsedChecks)
{
// Initially no IDs in use (beyond what NHGMgr ctor set up)
ASSERT_FALSE(m_nhgmgr->isSonicNHGIDInUsed(99999));
ASSERT_FALSE(m_nhgmgr->isSonicPICIDInUsed(SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, 99999));

// Add an entry and check its sonic IDs are tracked
uint32_t ribID = 94;
NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull(
        "fc00::1", "fc00::100", "fc00::200", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);

uint32_t sonicID = entry->getSonicObjID().id;
if (sonicID != 0) {
ASSERT_TRUE(m_nhgmgr->isSonicNHGIDInUsed(sonicID));
}

uint32_t picID = entry->getSonicPICObjID().id;
if (picID != 0) {
ASSERT_TRUE(m_nhgmgr->isSonicPICIDInUsed(SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT, picID));
}

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: SonicNHGObjectKey::createSonicPICContentObjectKey from SonicPICContentObject
 * covers the static creation function.
 */
TEST_F(FpmSyncdNhgMgr, CreateSonicPICContentObjectKey)
{
SonicPICContentObject obj;
obj.type = SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT;
obj.nexthop = "10.0.0.1";
obj.vpnSid = "fc00::1";
obj.segSrc = "fc00::100";
obj.ifName = "eth0";
obj.groupMember.insert(std::make_pair(1u, 10u));

SonicNHGObjectKey key = SonicNHGObjectKey::createSonicPICContentObjectKey(obj);
ASSERT_EQ(key.type, SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT);
ASSERT_EQ(key.nexthop, "10.0.0.1");
ASSERT_EQ(key.vpnSid, "fc00::1");
ASSERT_EQ(key.segSrc, "fc00::100");
ASSERT_EQ(key.ifName, "eth0");
ASSERT_EQ(key.groupMember.size(), 1u);

// Non-SRv6 type should not copy vpnSid
SonicPICContentObject obj2;
obj2.type = SONIC_NHG_OBJ_TYPE_NHG_NORMAL;
obj2.nexthop = "10.0.0.1";
obj2.vpnSid = "fc00::1";
SonicNHGObjectKey key2 = SonicNHGObjectKey::createSonicPICContentObjectKey(obj2);
ASSERT_EQ(key2.type, SONIC_NHG_OBJ_TYPE_NHG_NORMAL);
ASSERT_TRUE(key2.vpnSid.empty());
}

/*
 * Test: RIBNHGEntry enable/disable NHG operations.
 */
TEST_F(FpmSyncdNhgMgr, EnableDisableNHGEntry)
{
uint32_t ribID = 95;
NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_TRUE(entry->getNhgEnableStatus());

entry->disableNHG();
ASSERT_FALSE(entry->getNhgEnableStatus());

entry->enableNHG();
ASSERT_TRUE(entry->getNhgEnableStatus());

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: RIBNHGEntry getter functions for SRv6 fields.
 */
TEST_F(FpmSyncdNhgMgr, RIBNHGEntrySRv6FieldGetters)
{
uint32_t ribID = 96;
NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull(
        "fc00::1", "fc00::100", "fc00::200", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_TRUE(entry->isSRv6Nhg());
ASSERT_EQ(entry->getSonicObjType(), SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT);
ASSERT_FALSE(entry->getVPNSIDStr().empty());
ASSERT_FALSE(entry->getSegSrcStr().empty());
ASSERT_FALSE(entry->getNextHopStr().empty());

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: getSonicPICByRIBID returns nullptr for non-SRv6 entry.
 */
TEST_F(FpmSyncdNhgMgr, GetSonicPICByRIBIDNonSRv6)
{
uint32_t ribID = 97;
NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("192.100.1.1", "120.0.0.1", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: getSonicPICByRIBID returns nullptr for non-existent RIB ID.
 */
TEST_F(FpmSyncdNhgMgr, GetSonicPICByRIBIDNonExistent)
{
ASSERT_EQ(m_nhgmgr->getSonicPICByRIBID(88888), nullptr);
}

/*
 * Test: createSonicNormalNHGObjectKey for single nexthop entry.
 */
TEST_F(FpmSyncdNhgMgr, CreateSonicNormalNHGObjectKeySingleNexthop)
{
uint32_t ribID = 240;
NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("10.7.1.1", "10.7.1.100", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
ASSERT_TRUE(entry->isSingleNexthop());

SonicNHGObjectKey key;
SonicNHGObjectKey::createSonicNormalNHGObjectKey(entry, key);
ASSERT_EQ(key.type, SONIC_NHG_OBJ_TYPE_NHG_NORMAL);
ASSERT_FALSE(key.nexthop.empty());
ASSERT_FALSE(key.ifName.empty());
ASSERT_TRUE(key.groupMember.empty());

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: createSonicNormalNHGObjectKey for multi nexthop entry.
 */
TEST_F(FpmSyncdNhgMgr, CreateSonicNormalNHGObjectKeyMultiNexthop)
{
uint32_t memberID1 = 250;
uint32_t memberID2 = 251;
uint32_t parentID = 252;

NextHopGroupFull mem1 = createSingleIPv4NextHopNHGFull("10.8.1.1", "10.8.1.100", memberID1);
NextHopGroupFull mem2 = createSingleIPv4NextHopNHGFull("10.8.1.2", "10.8.1.101", memberID2);
ASSERT_EQ(m_nhgmgr->addNHGFull(mem1, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(mem2, AF_INET), 0);

map<uint32_t, NextHopGroupFull> members = {{memberID1, mem1}, {memberID2, mem2}};
map<uint32_t, uint32_t> weights = {{memberID1, 1}, {memberID2, 1}};
map<uint32_t, uint32_t> numDirects = {{memberID1, 0}, {memberID2, 0}};
vector<uint32_t> depends = {memberID1, memberID2};
vector<uint32_t> dependents;

NextHopGroupFull parentNhg = createMultiNextHopNHGFull(members, weights, numDirects, depends, dependents, parentID);
ASSERT_EQ(m_nhgmgr->addNHGFull(parentNhg, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(parentID);
ASSERT_NE(entry, nullptr);
ASSERT_FALSE(entry->isSingleNexthop());

SonicNHGObjectKey key;
SonicNHGObjectKey::createSonicNormalNHGObjectKey(entry, key);
ASSERT_EQ(key.type, SONIC_NHG_OBJ_TYPE_NHG_NORMAL);
ASSERT_TRUE(key.nexthop.empty());
ASSERT_FALSE(key.groupMember.empty());

ASSERT_EQ(m_nhgmgr->delNHGFull(parentID), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(memberID1), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(memberID2), 0);
}

/*
 * Test: createSonicPICContentObjectKey from RIBNHGEntry overload.
 */
TEST_F(FpmSyncdNhgMgr, CreateSonicPICContentObjectKeyFromEntry)
{
uint32_t ribID = 260;
NextHopGroupFull nhgObj = createSingleSRv6VPNNextHopNHGFull(
        "fc00::1", "fc00::100", "fc00::200", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);

SonicNHGObjectKey key;
int ret = SonicNHGObjectKey::createSonicPICContentObjectKey(entry, key);
ASSERT_EQ(ret, 0);
ASSERT_EQ(key.type, SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT);
ASSERT_FALSE(key.vpnSid.empty());
ASSERT_FALSE(key.segSrc.empty());

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

/*
 * Test: dumpNHGGroupFull does not crash on various NHG types.
 */
TEST_F(FpmSyncdNhgMgr, DumpNHGGroupFullDoesNotCrash)
{
// IPv4 nexthop
NextHopGroupFull nhgIPv4 = createSingleIPv4NextHopNHGFull("10.10.1.1", "10.10.1.100", 280);
ASSERT_NO_FATAL_FAILURE(callDumpNHGGroupFull(nhgIPv4));

// IPv6 nexthop
NextHopGroupFull nhgIPv6 = createSingleIPv6NextHopNHGFull("fc00::10", "fc00::200", 281);
ASSERT_NO_FATAL_FAILURE(callDumpNHGGroupFull(nhgIPv6));

// SRv6 nexthop
NextHopGroupFull nhgSRv6 = createSingleSRv6VPNNextHopNHGFull(
        "fc00::1", "fc00::100", "fc00::200", 282);
ASSERT_NO_FATAL_FAILURE(callDumpNHGGroupFull(nhgSRv6));

// Multi nexthop
NextHopGroupFull mem1 = createSingleIPv4NextHopNHGFull("10.10.2.1", "10.10.2.100", 283);
NextHopGroupFull mem2 = createSingleIPv4NextHopNHGFull("10.10.2.2", "10.10.2.101", 284);
ASSERT_EQ(m_nhgmgr->addNHGFull(mem1, AF_INET), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(mem2, AF_INET), 0);
map<uint32_t, NextHopGroupFull> members = {{283, mem1}, {284, mem2}};
map<uint32_t, uint32_t> weights = {{283, 1}, {284, 1}};
map<uint32_t, uint32_t> numDirects = {{283, 1}, {284, 1}};
vector<uint32_t> depends = {283, 284};
vector<uint32_t> dependents;
NextHopGroupFull nhgMulti = createMultiNextHopNHGFull(members, weights, numDirects, depends, dependents, 285);
ASSERT_NO_FATAL_FAILURE(callDumpNHGGroupFull(nhgMulti));

ASSERT_EQ(m_nhgmgr->delNHGFull(283), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(284), 0);
}

TEST_F(FpmSyncdNhgMgr, NextHopGroupFieldsKeepAlignmentWithEmptyIfName)
{
const uint32_t ribIDGroup = 300;
const vector<uint32_t> memberIDs = { 301, 302, 303 };
const vector<uint32_t> memberWeights = { 11, 22, 33 };

struct FamilyCase
{
    uint8_t af;
    vector<string> gateways;
    const char *srcAddr;
    const char *expectedNexthops;
};
const vector<FamilyCase> familyCases = {
    { AF_INET, { "10.10.3.1", "10.10.3.2", "10.10.3.3" }, "10.10.3.100",
      "10.10.3.1,10.10.3.2,10.10.3.3" },
    { AF_INET6, { "fc00:3::1", "fc00:3::2", "fc00:3::3" }, "fc00:3::100",
      "fc00:3::1,fc00:3::2,fc00:3::3" }
};
struct IfNameCase
{
    const char *name;
    vector<string> ifnames;
    const char *expectedIfnames;
};
const vector<IfNameCase> ifnameCases = {
    { "first empty", { "", "Ethernet8", "Ethernet12" }, "unknown,Ethernet8,Ethernet12" },
    { "middle empty", { "Ethernet4", "", "Ethernet12" }, "Ethernet4,unknown,Ethernet12" },
    { "last empty", { "Ethernet4", "Ethernet8", "" }, "Ethernet4,Ethernet8,unknown" },
    { "all empty", { "", "", "" }, "unknown,unknown,unknown" },
    { "all named", { "Ethernet4", "Ethernet8", "Ethernet12" }, "Ethernet4,Ethernet8,Ethernet12" }
};

for (const auto &familyCase : familyCases)
{
SCOPED_TRACE(familyCase.af == AF_INET ? "IPv4" : "IPv6");
for (const auto &ifnameCase : ifnameCases)
{
SCOPED_TRACE(ifnameCase.name);
map<uint32_t, NextHopGroupFull> members;
map<uint32_t, uint32_t> weightsByID;
map<uint32_t, uint32_t> numDirects;
for (size_t i = 0; i < memberIDs.size(); i++)
{
NextHopGroupFull member = familyCase.af == AF_INET
    ? createSingleIPv4NextHopNHGFull(familyCase.gateways[i].c_str(), familyCase.srcAddr, memberIDs[i])
    : createSingleIPv6NextHopNHGFull(familyCase.gateways[i].c_str(), familyCase.srcAddr, memberIDs[i]);
member.ifindex = 0;
member.ifname = ifnameCase.ifnames[i];
ASSERT_EQ(m_nhgmgr->addNHGFull(member, familyCase.af), 0);
members.emplace(memberIDs[i], member);
weightsByID.emplace(memberIDs[i], memberWeights[i]);
numDirects.emplace(memberIDs[i], 0);
}

NextHopGroupFull nhgGroup = createMultiNextHopNHGFull(members, weightsByID, numDirects,
                                                      memberIDs, {}, ribIDGroup);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhgGroup, familyCase.af), 0);

RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribIDGroup);
ASSERT_NE(entry, nullptr);
uint32_t sonicObjID = entry->getSonicObjID().id;
ASSERT_NE(sonicObjID, 0u);

std::string nexthops, ifnames, weights;
ASSERT_TRUE(m_nextHopTable->hget(to_string(sonicObjID), "nexthop", nexthops));
ASSERT_TRUE(m_nextHopTable->hget(to_string(sonicObjID), "ifname", ifnames));
ASSERT_TRUE(m_nextHopTable->hget(to_string(sonicObjID), "weight", weights));

EXPECT_EQ(nexthops, familyCase.expectedNexthops);
EXPECT_EQ(ifnames, ifnameCase.expectedIfnames);
EXPECT_EQ(weights, "11,22,33");

vector<string> nexthopResults = swss::tokenize(nexthops, ',');
vector<string> ifnameResults = swss::tokenize(ifnames, ',');
vector<string> weightResults = swss::tokenize(weights, ',');
ASSERT_EQ(nexthopResults.size(), 3u);
ASSERT_EQ(ifnameResults.size(), 3u);
ASSERT_EQ(weightResults.size(), 3u);
for (size_t i = 0; i < memberIDs.size(); i++)
{
SCOPED_TRACE(memberIDs[i]);
EXPECT_EQ(nexthopResults[i], familyCase.gateways[i]);
EXPECT_EQ(ifnameResults[i], ifnameCase.ifnames[i].empty() ? "unknown" : ifnameCase.ifnames[i]);
EXPECT_EQ(weightResults[i], to_string(memberWeights[i]));
}

ASSERT_EQ(m_nhgmgr->delNHGFull(ribIDGroup), 0);
for (auto memberID : memberIDs)
{
ASSERT_EQ(m_nhgmgr->delNHGFull(memberID), 0);
}
}
}
}

TEST_F(FpmSyncdNhgMgr, ResolveIfNameFromIfIndex)
{
unsigned int loIndex = if_nametoindex("lo");
if (loIndex == 0)
{
GTEST_SKIP() << "loopback interface not available";
}

uint32_t ribID = 310;
NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("10.10.4.1", "10.10.4.100", ribID);
nhgObj.ifindex = static_cast<fib::ifindex_t>(loIndex);
nhgObj.ifname = "";

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_EQ(entry->getInterfaceNameStr(), "lo");

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

TEST_F(FpmSyncdNhgMgr, UnresolvableIfIndexUsesUnknownIfName)
{
uint32_t ribID = 311;
NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("10.10.5.1", "10.10.5.100", ribID);
nhgObj.ifindex = static_cast<fib::ifindex_t>(0x7FFFFFFF);
nhgObj.ifname = "";

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_EQ(entry->getInterfaceNameStr(), "unknown");
EXPECT_THAT(getRibEntryFvVector(entry), Contains(FieldValueTuple("ifname", "unknown")));

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

TEST_F(FpmSyncdNhgMgr, ExplicitIfNameTakesPrecedenceOverIfIndex)
{
unsigned int loIndex = if_nametoindex("lo");
if (loIndex == 0)
{
GTEST_SKIP() << "loopback interface not available";
}

const uint32_t ribID = 312;
for (const auto &ifname : vector<string>{ "Ethernet12", "unknown" })
{
SCOPED_TRACE(ifname);
NextHopGroupFull nhgObj = createSingleIPv4NextHopNHGFull("10.10.6.1", "10.10.6.100", ribID);
nhgObj.ifindex = static_cast<fib::ifindex_t>(loIndex);
nhgObj.ifname = ifname;

ASSERT_EQ(m_nhgmgr->addNHGFull(nhgObj, AF_INET), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_EQ(entry->getInterfaceNameStr(), ifname);
EXPECT_THAT(getRibEntryFvVector(entry), Contains(FieldValueTuple("ifname", ifname)));

ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}
}

TEST_F(FpmSyncdNhgMgr, IfIndexIgnoresGatewayAndPreservesIfNameFallback)
{
const uint32_t ribID = 320;
const fib::ifindex_t unresolvedIfIndex = 0x7FFFFFFF;
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6 })
{
SCOPED_TRACE(af);
for (int fill : { 0, 0xa5 })
{
SCOPED_TRACE(fill);
for (fib::ifindex_t ifindex : { 0, unresolvedIfIndex })
{
SCOPED_TRACE(ifindex);
for (const auto &ifname : vector<string>{ "Ethernet12", "unknown", "" })
{
SCOPED_TRACE(ifname);
NextHopGroupFull nhg = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhg.type = fib::NEXTHOP_TYPE_IFINDEX;
memset(&nhg.gate, fill, sizeof(nhg.gate));
nhg.ifindex = ifindex;
nhg.ifname = ifname;
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", af == AF_INET ? "0.0.0.0" : "::"),
    FieldValueTuple("ifname", ifname.empty() ? "unknown" : ifname)));
EXPECT_TRUE(entry->isSingleNexthop());
EXPECT_EQ(entry->getSonicObjID().id, 0u);
EXPECT_FALSE(entry->hasSonicPICObj());
EXPECT_FALSE(entry->isSharedSonicNHG());
EXPECT_TRUE(getCreatedSharedNhgMap().empty());
for (const auto &table : { m_nextHopTable, m_picContextTable })
{
vector<string> keys;
table->getKeys(keys);
EXPECT_TRUE(keys.empty());
}
testing_db::resetOperationCounters();
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
EXPECT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
EXPECT_EQ(testing_db::getProducerDelCount(APP_NEXTHOP_GROUP_TABLE_NAME), 0u);
}
}
}
}
}

TEST_F(FpmSyncdNhgMgr, IfIndexResolvesLoopbackUnlessIfNameIsExplicit)
{
unsigned int loIndex = if_nametoindex("lo");
if (loIndex == 0)
{
GTEST_SKIP() << "loopback interface not available";
}
const uint32_t ribID = 321;
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6 })
{
SCOPED_TRACE(af);
for (const auto &ifname : vector<string>{ "", "Ethernet12", "unknown" })
{
SCOPED_TRACE(ifname);
NextHopGroupFull nhg = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhg.type = fib::NEXTHOP_TYPE_IFINDEX;
memset(&nhg.gate, 0xa5, sizeof(nhg.gate));
nhg.ifindex = static_cast<fib::ifindex_t>(loIndex);
nhg.ifname = ifname;
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", af == AF_INET ? "0.0.0.0" : "::"),
    FieldValueTuple("ifname", ifname.empty() ? "lo" : ifname)));
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}
}
}

TEST_F(FpmSyncdNhgMgr, IfIndexRejectsUnspecAndRetriesUsingAddressFamily)
{
const uint32_t ribID = 322;
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6 })
{
SCOPED_TRACE(af);
NextHopGroupFull nhg = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhg.type = fib::NEXTHOP_TYPE_IFINDEX;
nhg.ifindex = 0;
nhg.ifname = "Ethernet12";
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, AF_UNSPEC), -1);
EXPECT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
EXPECT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);
EXPECT_TRUE(getCreatedSharedNhgMap().empty());
for (const auto &table : { m_nextHopTable, m_picContextTable })
{
vector<string> keys;
table->getKeys(keys);
EXPECT_TRUE(keys.empty());
}
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", af == AF_INET ? "0.0.0.0" : "::"),
    FieldValueTuple("ifname", "Ethernet12")));
EXPECT_EQ(entry->getSonicObjID().id, 0u);
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
EXPECT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
}
for (auto type : { SONIC_NHG_OBJ_TYPE_NHG_NORMAL, SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT })
{
sonicObjectID firstID = getSonicIdManager().allocateID(type);
EXPECT_EQ(firstID.id, 1u);
getSonicIdManager().freeID(type, firstID);
}
}

TEST_F(FpmSyncdNhgMgr, IpNextHopUsesTypeInsteadOfAddressFamily)
{
const uint32_t ribID = 328;
for (auto type : { fib::NEXTHOP_TYPE_IPV4, fib::NEXTHOP_TYPE_IPV4_IFINDEX,
                   fib::NEXTHOP_TYPE_IPV6, fib::NEXTHOP_TYPE_IPV6_IFINDEX })
{
SCOPED_TRACE(type);
bool ipv4 = type == fib::NEXTHOP_TYPE_IPV4 || type == fib::NEXTHOP_TYPE_IPV4_IFINDEX;
const char *gateway = ipv4 ? "192.0.2.1" : "fc00::1";
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6, AF_UNSPEC })
{
SCOPED_TRACE(af);
NextHopGroupFull nhg = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhg.type = type;
nhg.ifindex = 0;
nhg.ifname = "Ethernet12";
memset(&nhg.gate, 0, sizeof(nhg.gate));
ASSERT_EQ(inet_pton(ipv4 ? AF_INET : AF_INET6, gateway, &nhg.gate), 1);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", gateway), FieldValueTuple("ifname", "Ethernet12")));
EXPECT_EQ(entry->getSonicObjID().id, 0u);
EXPECT_FALSE(entry->hasSonicPICObj());
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}
}
}

TEST_F(FpmSyncdNhgMgr, InvalidLeafTypesRejectWithoutResidualState)
{
const uint32_t ribID = 329;
for (auto type : { fib::NEXTHOP_TYPE_INVALID, static_cast<fib::nexthop_types_t>(7) })
{
SCOPED_TRACE(type);
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6, AF_UNSPEC })
{
SCOPED_TRACE(af);
NextHopGroupFull nhg = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhg.type = type;
nhg.ifindex = 0;
nhg.ifname = "Ethernet12";
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), -1);
EXPECT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
EXPECT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);
EXPECT_TRUE(getCreatedSharedNhgMap().empty());
for (const auto &table : { m_nextHopTable, m_picContextTable })
{
vector<string> keys;
table->getKeys(keys);
EXPECT_TRUE(keys.empty());
}
nhg.type = fib::NEXTHOP_TYPE_IPV6;
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", "fc00::1"), FieldValueTuple("ifname", "Ethernet12")));
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}
}
for (auto type : { SONIC_NHG_OBJ_TYPE_NHG_NORMAL, SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT })
{
sonicObjectID firstID = getSonicIdManager().allocateID(type);
EXPECT_EQ(firstID.id, 1u);
getSonicIdManager().freeID(type, firstID);
}
}

TEST_F(FpmSyncdNhgMgr, BlackholeSubtypesRejectWithoutResidualState)
{
const uint32_t ribID = 323;
for (auto bhType : { fib::BLACKHOLE_UNSPEC, fib::BLACKHOLE_NULL,
                     fib::BLACKHOLE_REJECT, fib::BLACKHOLE_ADMINPROHIB })
{
SCOPED_TRACE(bhType);
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6, AF_UNSPEC })
{
SCOPED_TRACE(af);
NextHopGroupFull nhg = createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ribID);
nhg.type = fib::NEXTHOP_TYPE_BLACKHOLE;
memset(&nhg.gate, 0xa5, sizeof(nhg.gate));
nhg.bh_type = bhType;
nhg.ifindex = 0;
nhg.ifname = "Ethernet12";
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), -1);
EXPECT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
EXPECT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);
EXPECT_TRUE(getCreatedSharedNhgMap().empty());
for (const auto &table : { m_nextHopTable, m_picContextTable })
{
vector<string> keys;
table->getKeys(keys);
EXPECT_TRUE(keys.empty());
}
nhg.type = fib::NEXTHOP_TYPE_IPV6_IFINDEX;
ASSERT_EQ(inet_pton(AF_INET6, "fc00::1", &nhg.gate.ipv6), 1);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, AF_INET6), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", "fc00::1"), FieldValueTuple("ifname", "Ethernet12")));
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
EXPECT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
}
}
for (auto type : { SONIC_NHG_OBJ_TYPE_NHG_NORMAL, SONIC_NHG_OBJ_TYPE_NHG_WITH_SRV6_PIC_CONTEXT })
{
sonicObjectID firstID = getSonicIdManager().allocateID(type);
EXPECT_EQ(firstID.id, 1u);
getSonicIdManager().freeID(type, firstID);
}
}

TEST_F(FpmSyncdNhgMgr, SRv6GatewayUsesTypeAndPreservesExactVpnFields)
{
const uint32_t ribID = 324;
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6, AF_UNSPEC })
{
SCOPED_TRACE(af);
NextHopGroupFull nhg = createSingleSRv6VPNNextHopNHGFull("fc00:1::1", "fc00:2::1", "fc00:3::1", ribID);
ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, af), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
ASSERT_NE(entry, nullptr);
EXPECT_EQ(entry->getNextHopStr(), "fc00:3::1");
EXPECT_EQ(entry->getVPNSIDStr(), "fc00:1::1");
EXPECT_EQ(entry->getSegSrcStr(), "fc00:2::1");
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", "fc00:3::1"), FieldValueTuple("ifname", "Ethernet1"),
    FieldValueTuple("seg_src", "fc00:2::1")));
SonicPICContentEntry *pic = m_nhgmgr->getSonicPICByRIBID(ribID);
ASSERT_NE(pic, nullptr);
const uint32_t sonicID = entry->getSonicObjID().id;
const uint32_t picID = entry->getSonicPICObjID().id;
ASSERT_NE(sonicID, 0u);
ASSERT_NE(picID, 0u);
vector<FieldValueTuple> fields;
ASSERT_TRUE(m_nextHopTable->get(to_string(sonicID), fields));
EXPECT_THAT(fields, UnorderedElementsAreArray(getRibEntryFvVector(entry)));
ASSERT_TRUE(m_picContextTable->get(to_string(picID), fields));
EXPECT_THAT(fields, UnorderedElementsAre(
    FieldValueTuple("nexthop", "fc00:3::1"), FieldValueTuple("ifname", "Ethernet1"),
    FieldValueTuple("seg_src", "fc00:2::1"), FieldValueTuple("vpn_sid", "fc00:1::1")));
ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
EXPECT_FALSE(m_nextHopTable->get(to_string(sonicID), fields));
EXPECT_FALSE(m_picContextTable->get(to_string(picID), fields));
EXPECT_TRUE(getCreatedSharedNhgMap().empty());
}
}

TEST_F(FpmSyncdNhgMgr, SRv6EmptySegmentStackRejectedWithoutResidualState)
{
    const uint32_t ribID = 328;
    NextHopGroupFull emptySegs = createSingleSRv6VPNNextHopNHGFull(
        "fc00:1::1", "fc00:2::1", "fc00:3::1", ribID);
    emptySegs.nh_srv6->seg6_segs->num_segs = 0;
    ASSERT_EQ(m_nhgmgr->addNHGFull(emptySegs, AF_INET6), -1);
    EXPECT_EQ(m_nhgmgr->getRIBNHGEntryByRIBID(ribID), nullptr);
    EXPECT_EQ(m_nhgmgr->getSonicPICByRIBID(ribID), nullptr);
    EXPECT_TRUE(getCreatedSharedNhgMap().empty());
    for (const auto &table : { m_nextHopTable, m_picContextTable })
    {
        vector<string> keys;
        table->getKeys(keys);
        EXPECT_TRUE(keys.empty());
    }

    NextHopGroupFull nhg = createSingleSRv6VPNNextHopNHGFull(
        "fc00:1::1", "fc00:2::1", "fc00:3::1", ribID);
    ASSERT_EQ(m_nhgmgr->addNHGFull(nhg, AF_INET6), 0);
    RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(ribID);
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->getSonicObjID().id, 1u);
    EXPECT_EQ(entry->getSonicPICObjID().id, 1u);
    EXPECT_EQ(entry->getVPNSIDStr(), "fc00:1::1");
    ASSERT_EQ(m_nhgmgr->delNHGFull(ribID), 0);
}

TEST_F(FpmSyncdNhgMgr, DumpNHGGroupFullWithEmptySRv6SegmentStackDoesNotCrash)
{
    NextHopGroupFull nhg = createSingleSRv6VPNNextHopNHGFull(
        "fc00:1::1", "fc00:2::1", "fc00:3::1", 328);
    nhg.nh_srv6->seg6_segs->num_segs = 0;
    ASSERT_NO_FATAL_FAILURE(callDumpNHGGroupFull(nhg));
}

TEST_F(FpmSyncdNhgMgr, MixedIpAndIfIndexGroupPreservesFieldsAndOffload)
{
const uint32_t ipID = 325, ifIndexID = 326, groupID = 327;
for (uint8_t af : std::initializer_list<uint8_t>{ AF_INET, AF_INET6 })
{
SCOPED_TRACE(af);
NextHopGroupFull ip = af == AF_INET
    ? createSingleIPv4NextHopNHGFull("192.0.2.1", "192.0.2.100", ipID)
    : createSingleIPv6NextHopNHGFull("fc00::1", "fc00::100", ipID);
NextHopGroupFull ifIndex = createSingleIPv6NextHopNHGFull("fc00::2", "fc00::100", ifIndexID);
ip.ifname = "Ethernet4";
ip.ifindex = 0;
ifIndex.type = fib::NEXTHOP_TYPE_IFINDEX;
memset(&ifIndex.gate, 0xa5, sizeof(ifIndex.gate));
ifIndex.ifname = "Ethernet8";
ifIndex.ifindex = 0;
ASSERT_EQ(m_nhgmgr->addNHGFull(ip, af), 0);
ASSERT_EQ(m_nhgmgr->addNHGFull(ifIndex, af), 0);
NextHopGroupFull group = createMultiNextHopNHGFull(
    { { ipID, ip }, { ifIndexID, ifIndex } }, { { ipID, 11 }, { ifIndexID, 22 } },
    { { ipID, 0 }, { ifIndexID, 0 } }, { ipID, ifIndexID }, {}, groupID);
group.type = fib::NEXTHOP_TYPE_INVALID;
ASSERT_EQ(m_nhgmgr->addNHGFull(group, AF_UNSPEC), 0);
RIBNHGEntry *entry = m_nhgmgr->getRIBNHGEntryByRIBID(groupID);
ASSERT_NE(entry, nullptr);
EXPECT_FALSE(entry->isSingleNexthop());
const uint32_t sonicID = entry->getSonicObjID().id;
ASSERT_NE(sonicID, 0u);
EXPECT_TRUE(m_nhgmgr->isSonicNHGIDInUsed(sonicID));
EXPECT_THAT(getRibEntryFvVector(entry), UnorderedElementsAre(
    FieldValueTuple("nexthop", af == AF_INET ? "192.0.2.1,0.0.0.0" : "fc00::1,::"),
    FieldValueTuple("ifname", "Ethernet4,Ethernet8"), FieldValueTuple("weight", "11,22")));
vector<FieldValueTuple> fields;
ASSERT_TRUE(m_nextHopTable->get(to_string(sonicID), fields));
EXPECT_THAT(fields, UnorderedElementsAreArray(getRibEntryFvVector(entry)));
ASSERT_EQ(m_nhgmgr->delNHGFull(groupID), 0);
EXPECT_FALSE(m_nextHopTable->get(to_string(sonicID), fields));
EXPECT_FALSE(m_nhgmgr->isSonicNHGIDInUsed(sonicID));
ASSERT_EQ(m_nhgmgr->delNHGFull(ipID), 0);
ASSERT_EQ(m_nhgmgr->delNHGFull(ifIndexID), 0);
}
}

}
