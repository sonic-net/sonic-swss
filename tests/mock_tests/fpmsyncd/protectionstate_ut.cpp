#include <gtest/gtest.h>
#include "fpmsyncd/protectionstate.h"
#include "mock_table.h"
#include <memory>

using namespace swss;
namespace
{
constexpr uint32_t memberId = 0x40000001, groupId = 0x80000001;
const std::string esi = "00:00:00:00:00:00:00:00:00:01";
using Fields = FpmProtectionState::Fields;

Fields peer(const std::string &ip = "10.0.0.2")
{
    return {{"type", "l3"}, {"family", ip.find(':') == std::string::npos ? "AF_INET" : "AF_INET6"},
            {"remote_vtep", ip}, {"router_mac", "02:00:00:00:00:02"}};
}

class ProtectionStateTest : public ::testing::Test
{
protected:
    DBConnector db{"APPL_DB", 0};
    RedisPipeline pipeline{&db};
    ProducerStateTable bindings{&pipeline, "EVPN_ES_BACKUP_NHG_TABLE", true};
    Table rows{&db, "L2_NEXTHOP_GROUP_TABLE"};
    Table bound{&db, "EVPN_ES_BACKUP_NHG_TABLE"};
    std::unique_ptr<FpmProtectionState> state;
    void SetUp() override { testing_db::reset(); restart(); }
    void TearDown() override { state.reset(); testing_db::reset(); }
    void restart() { state.reset(new FpmProtectionState(&pipeline, bindings)); }
    std::map<std::string, std::string> get(Table &table, const std::string &key)
    {
        Fields fields; table.get(key, fields); return {fields.begin(), fields.end()};
    }
    void snapshot(uint32_t group = groupId, uint32_t member = memberId,
                  const Fields &fields = peer())
    {
        ASSERT_TRUE(state->group(group, esi, {{member, fields}}, false));
        ASSERT_TRUE(state->binding("PortChannel0", group, false));
    }
};
}

TEST_F(ProtectionStateTest, PublishesFpmObjectIdsWithoutTranslation)
{
    snapshot();
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.2");
    EXPECT_EQ(get(rows, std::to_string(groupId)).at("nexthop_group"), std::to_string(memberId));
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
}

TEST_F(ProtectionStateTest, ReplayStagesNewIdsUntilMarkerAndSweepsOldOnCommit)
{
    snapshot();
    state->beginReplay();
    snapshot(groupId + 1, memberId + 1, peer("10.0.0.3"));
    EXPECT_FALSE(get(rows, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(rows, std::to_string(memberId + 1)).empty());
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
    EXPECT_EQ(get(rows, std::to_string(memberId + 1)).at("remote_vtep"), "10.0.0.3");
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId + 1));
}

TEST_F(ProtectionStateTest, InterruptedReplayPreservesCommittedRows)
{
    snapshot();
    state->beginReplay();
    snapshot(groupId + 1, memberId + 1, peer("10.0.0.3"));
    state->discardReplay();
    EXPECT_FALSE(get(rows, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(rows, std::to_string(memberId + 1)).empty());
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
}

TEST_F(ProtectionStateTest, RejectedReplayRequiresAnotherSession)
{
    snapshot();
    state->beginReplay();
    state->rejectReplay();
    EXPECT_FALSE(state->completeReplay());
    EXPECT_FALSE(state->member(memberId + 1, peer("10.0.0.3"), false));
    EXPECT_FALSE(get(rows, std::to_string(memberId)).empty());
    state->beginReplay();
    snapshot();
    EXPECT_TRUE(state->completeReplay());
}

TEST_F(ProtectionStateTest, BindingBeforeGroupWaitsForObjectIncludingEmptyGroup)
{
    state->beginReplay();
    EXPECT_TRUE(state->binding("PortChannel0", groupId, false));
    ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(bound, "PortChannel0").empty());
    EXPECT_TRUE(state->group(groupId, esi, {}, false));
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
}

TEST_F(ProtectionStateTest, LegacyL2BindingPassesThroughSharedTable)
{
    state->beginReplay();
    ASSERT_TRUE(state->binding("PortChannel1", 0x20000001u, false));
    snapshot();
    ASSERT_TRUE(state->completeReplay());
    EXPECT_EQ(get(bound, "PortChannel1").at("nexthop_group"), "536870913");
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    ASSERT_TRUE(state->binding("PortChannel0", 0x20000002u, false));
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), "536870914");
}

TEST_F(ProtectionStateTest, ReplaySweepLeavesKernelRowsUntouched)
{
    snapshot();
    rows.set("536870913", {{"nexthop_group", "536870914"}});
    state->beginReplay();
    ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
    EXPECT_EQ(get(rows, "536870913").at("nexthop_group"), "536870914");
}

TEST_F(ProtectionStateTest, ReusedIdWithDifferentIdentityRejectsReplay)
{
    snapshot();
    state->beginReplay();
    snapshot(groupId, memberId, peer("10.0.0.3"));
    EXPECT_FALSE(state->completeReplay());
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.2");
}

TEST_F(ProtectionStateTest, DeleteUsesTheFpmId)
{
    snapshot();
    ASSERT_TRUE(state->binding("PortChannel0", 0, true));
    ASSERT_TRUE(state->group(groupId, {}, {}, true));
    ASSERT_TRUE(state->member(memberId, {}, true));
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
    EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(bound, "PortChannel0").empty());
}

TEST_F(ProtectionStateTest, InvalidIdOrFieldsCannotPublish)
{
    EXPECT_FALSE(state->member(7, peer(), false));
    EXPECT_FALSE(state->member(memberId, peer("0.0.0.0"), false));
    EXPECT_FALSE(state->group(7, esi, {{memberId, peer()}}, false));
    EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
}
