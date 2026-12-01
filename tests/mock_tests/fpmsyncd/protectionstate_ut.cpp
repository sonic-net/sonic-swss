#include <gtest/gtest.h>
#include "fpmsyncd/protectionstate.h"
#include "lib/fpm_protection_ids.h"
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
    Table rows{&db, "L2_NEXTHOP_GROUP_TABLE"}, ids{&db, FPM_PROTECTION_ID_TABLE};
    Table bound{&db, "EVPN_ES_BACKUP_NHG_TABLE"};
    std::unique_ptr<FpmProtectionState> state;
    void SetUp() override { testing_db::reset(); restart(); }
    void TearDown() override { state.reset(); testing_db::reset(); }
    void restart() { state.reset(new FpmProtectionState(&pipeline, bindings)); }
    std::map<std::string, std::string> get(Table &table, const std::string &key)
    {
        Fields fields; table.get(key, fields); return {fields.begin(), fields.end()};
    }
    void snapshot(uint32_t wire = 7, const std::string &identity = esi, const Fields &fields = peer())
    {
        ASSERT_TRUE(state->group(wire, identity, {{wire, fields}}, false));
        ASSERT_TRUE(state->binding("PortChannel0", wire, false));
    }
    void seed() { snapshot(); }
};
}

TEST_F(ProtectionStateTest, ChangedWireIdsPreserveRowsAndEmitNoUpdates)
{
    seed(); const auto before = get(rows, std::to_string(groupId));
    state->beginReplay(); testing_db::resetOperationCounters();
    snapshot(999); EXPECT_TRUE(state->completeReplay());
    EXPECT_EQ(get(rows, std::to_string(groupId)), before);
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    EXPECT_TRUE(testing_db::getProducerSetKeys("L2_NEXTHOP_GROUP_TABLE").empty());
    EXPECT_TRUE(testing_db::getProducerDelKeys("L2_NEXTHOP_GROUP_TABLE").empty());
}

TEST_F(ProtectionStateTest, ReusedWireIdsDoNotAliasOldIdentityBeforeMarker)
{
    seed(); state->beginReplay();
    snapshot(7, "00:00:00:00:00:00:00:00:00:02", peer("10.0.0.3"));
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.2");
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
    EXPECT_EQ(get(rows, std::to_string(memberId+1)).at("remote_vtep"), "10.0.0.3");
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId+1));
}

TEST_F(ProtectionStateTest, InterruptedAndInvalidSnapshotsCannotPublish)
{
    seed(); state->beginReplay(); snapshot(8, esi, peer("10.0.0.3")); state->discardReplay();
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.2");
    state->beginReplay(); state->rejectReplay(); EXPECT_FALSE(state->completeReplay());
    EXPECT_FALSE(state->member(10, peer("10.0.0.4"), false));
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.2");
    state->beginReplay(); snapshot(9); EXPECT_TRUE(state->completeReplay());
}

TEST_F(ProtectionStateTest, BindingBeforeGroupAndPendingWithdrawalDoNotResurrect)
{
    state->beginReplay();
    EXPECT_TRUE(state->binding("PortChannel0", 7, false));
    EXPECT_TRUE(state->binding("PortChannel1", 8, false));
    EXPECT_TRUE(state->binding("PortChannel1", 0, true));
    EXPECT_TRUE(state->group(7, esi, {{7, peer()}}, false));
    EXPECT_TRUE(state->completeReplay());
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    EXPECT_TRUE(get(bound, "PortChannel1").empty());
}

TEST_F(ProtectionStateTest, UnknownGroupRemainsParkedAcrossMarkerAndResolvesOnArrival)
{
    seed(); state->beginReplay(); state->binding("PortChannel0", 99, false);
    ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(bound, "PortChannel0").empty());
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
    EXPECT_TRUE(state->group(99, esi, {{99, peer()}}, false));
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId+1));
}

TEST_F(ProtectionStateTest, KnownEmptyGroupPublishesBindingForOrchReadinessHandling)
{
    state->beginReplay(); state->binding("PortChannel0", 7, false);
    state->group(7, esi, {}, false); ASSERT_TRUE(state->completeReplay());
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    EXPECT_EQ(get(rows, std::to_string(groupId)).at("nexthop_group"), "");
}

TEST_F(ProtectionStateTest, TwoEsisShareMemberIdentityButKeepDistinctGroups)
{
    snapshot(); snapshot(8, "00:00:00:00:00:00:00:00:00:02");
    EXPECT_EQ(get(rows, std::to_string(groupId)).at("nexthop_group"), std::to_string(memberId));
    EXPECT_EQ(get(rows, std::to_string(groupId+1)).at("nexthop_group"), std::to_string(memberId));
    EXPECT_TRUE(get(rows, std::to_string(memberId+1)).empty());
    state->member(7, {}, true); EXPECT_FALSE(get(rows, std::to_string(memberId)).empty());
    state->member(8, {}, true); EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
}

TEST_F(ProtectionStateTest, UnknownWireDeletesNeverDeleteMatchingNumericSonicKeys)
{
    seed(); state->member(memberId, {}, true); state->group(groupId, {}, {}, true);
    EXPECT_FALSE(get(rows, std::to_string(memberId)).empty());
    EXPECT_FALSE(get(rows, std::to_string(groupId)).empty());
}

TEST_F(ProtectionStateTest, NormalizedIpv6IdentitySurvivesProcessRestartWithoutPrivateIndex)
{
    snapshot(7, esi, peer("2001:db8::2")); ids.del(std::to_string(memberId)); ids.del(std::to_string(groupId));
    restart(); state->beginReplay(); snapshot(80, esi, peer("2001:0db8:0:0:0:0:0:2"));
    EXPECT_TRUE(state->completeReplay());
    EXPECT_EQ(get(rows, std::to_string(groupId)).at("nexthop_group"), std::to_string(memberId));
    EXPECT_TRUE(get(rows, std::to_string(memberId+1)).empty());
}

TEST_F(ProtectionStateTest, FamilyAndKindRemainDistinctIdentities)
{
    state->member(1, peer(), false);
    auto l2 = peer(); l2[0].second = "l2";
    state->member(2, l2, false); state->member(3, peer("2001:db8::2"), false);
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("type"), "l3");
    EXPECT_EQ(get(rows, std::to_string(memberId+1)).at("type"), "l2");
    EXPECT_EQ(get(rows, std::to_string(memberId+2)).at("family"), "AF_INET6");
}

TEST_F(ProtectionStateTest, ConflictingInlineAliasesRejectEntireGroup)
{
    auto other = peer(); other.back().second = "02:00:00:00:00:03";
    EXPECT_FALSE(state->group(7, esi, {{1, peer()}, {2, other}}, false));
    EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
}

TEST_F(ProtectionStateTest, RetiredIdsAreNotReusedAfterEmptyReplayAndRestart)
{
    seed(); ids.del("allocator"); restart(); state->beginReplay(); EXPECT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
    restart(); snapshot();
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId+1));
    EXPECT_FALSE(get(rows, std::to_string(memberId+1)).empty());
}

TEST_F(ProtectionStateTest, ForeignTaggedSlotsAndAmbiguousIndexedGroupsArePreserved)
{
    rows.set(std::to_string(memberId), {{"remote_vtep", "10.0.0.99"}});
    rows.set(std::to_string(groupId), {{"nexthop_group", "200"}});
    ids.set(std::to_string(groupId), {{"NULL", "NULL"}});
    restart(); state->beginReplay(); snapshot(); EXPECT_TRUE(state->completeReplay());
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.99");
    EXPECT_EQ(get(rows, std::to_string(groupId)).at("nexthop_group"), "200");
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId+1));
}

TEST_F(ProtectionStateTest, ConcurrentForeignReplacementSurvivesKeyedSweep)
{
    seed(); state->beginReplay();
    rows.set(std::to_string(memberId), {{"remote_vtep", "10.0.0.99"}});
    EXPECT_TRUE(state->completeReplay());
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.99");
}

TEST_F(ProtectionStateTest, ConcurrentForeignReplacementPreventsPartialPublication)
{
    seed(); state->beginReplay(); snapshot(7, esi, peer());
    auto changed = peer(); changed.back().second = "02:00:00:00:00:03";
    state->member(7, changed, false);
    rows.set(std::to_string(memberId), {{"remote_vtep", "10.0.0.99"}});
    EXPECT_FALSE(state->completeReplay());
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.99");
}

TEST_F(ProtectionStateTest, CorruptOrExhaustedAllocatorFailsClosed)
{
    for (const auto &counter : {"invalid", "4294967296", "268435456", "268435455"})
    {
        testing_db::reset(); ids.set("allocator", {{"member", counter}}); restart();
        EXPECT_FALSE(state->member(1, peer(), false));
        EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
    }
}

TEST_F(ProtectionStateTest, DuplicatePersistedIdentityFailsClosed)
{
    rows.set(std::to_string(memberId), peer()); rows.set(std::to_string(memberId+1), peer());
    restart(); state->beginReplay(); EXPECT_FALSE(state->completeReplay());
    EXPECT_FALSE(get(rows, std::to_string(memberId)).empty());
    EXPECT_FALSE(get(rows, std::to_string(memberId+1)).empty());
}

TEST_F(ProtectionStateTest, InvalidPublicIdentityCannotAuthorizeRetirement)
{
    rows.set(std::to_string(memberId), {{"type", "l3"}, {"family", "AF_INET6"}, {"remote_vtep", "10.0.0.2"}});
    restart(); state->beginReplay(); EXPECT_TRUE(state->completeReplay());
    EXPECT_FALSE(get(rows, std::to_string(memberId)).empty());
}

TEST_F(ProtectionStateTest, GroupAliasesRetireOnlyAfterLastWireDelete)
{
    seed(); state->group(8, esi, {{8, peer()}}, false);
    EXPECT_TRUE(state->group(7, {}, {}, true));
    EXPECT_FALSE(get(rows, std::to_string(groupId)).empty());
    EXPECT_TRUE(state->group(8, {}, {}, true));
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
    state->beginReplay(); state->group(10, esi, {{10, peer()}}, false);
    state->group(10, {}, {}, true); ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(rows, std::to_string(groupId)).empty());
}

TEST_F(ProtectionStateTest, InvalidIdentityRejectsAtomicallyAndLeavesHealthyLiveState)
{
    for (const auto &identity : {"", "00:00:00:00:00:00:00:00:00:0z", "00-00-00-00-00-00-00-00-00-01"})
        EXPECT_FALSE(state->group(1, identity, {{1, peer()}}, false));
    for (const auto &fields : std::vector<Fields>{
             {{"type", "unknown"}, {"remote_vtep", "10.0.0.2"}},
             {{"type", "l3"}, {"remote_vtep", "invalid"}},
             {{"type", "l3"}, {"remote_vtep", "0.0.0.0"}},
             {{"type", "l3"}, {"remote_vtep", "10.0.0.2"}, {"nexthop_group", ""}}})
        EXPECT_FALSE(state->member(1, fields, false));
    EXPECT_TRUE(get(rows, std::to_string(memberId)).empty());
    snapshot(); EXPECT_FALSE(get(rows, std::to_string(groupId)).empty());
}

TEST_F(ProtectionStateTest, IncompleteAcceptedWritesSweepAtMarkerAndAdvanceAllocator)
{
    ids.set(std::to_string(memberId), {{"NULL", "NULL"}});
    ids.set(std::to_string(groupId), {{"NULL", "NULL"}});
    ids.set("123", {{"NULL", "NULL"}});
    restart(); state->beginReplay(); EXPECT_FALSE(get(ids, std::to_string(memberId)).empty());
    ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(ids, std::to_string(memberId)).empty());
    EXPECT_TRUE(get(ids, std::to_string(groupId)).empty());
    EXPECT_FALSE(get(ids, "123").empty());
    restart(); snapshot();
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId+1));
}

TEST_F(ProtectionStateTest, PendingRowsRecoverIdentityAndWinOverCommittedHash)
{
    Table pending(&db, "_L2_NEXTHOP_GROUP_TABLE");
    Table pendingBindings(&db, "_EVPN_ES_BACKUP_NHG_TABLE");
    pending.set(std::to_string(memberId), peer());
    pending.set(std::to_string(groupId), {{"esi", esi}, {"nexthop_group", std::to_string(memberId)}});
    pendingBindings.set("PortChannel0", {{"nexthop_group", std::to_string(groupId)}});
    rows.set(std::to_string(memberId), {{"remote_vtep", "10.0.0.99"}});
    restart(); state->beginReplay(); snapshot(80); ASSERT_TRUE(state->completeReplay());
    EXPECT_TRUE(get(rows, std::to_string(memberId+1)).empty());
    EXPECT_EQ(get(pending, std::to_string(memberId)).at("remote_vtep"), "10.0.0.2");
}

TEST_F(ProtectionStateTest, LiveBindingWaitsForIdentityAndDoesNotGatePeerReadiness)
{
    state->binding("PortChannel0", 7, false);
    EXPECT_TRUE(get(bound, "PortChannel0").empty());
    state->group(7, esi, {}, false);
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    state->group(7, esi, {{7, peer()}}, false);
    EXPECT_EQ(get(bound, "PortChannel0").at("nexthop_group"), std::to_string(groupId));
    state->binding("PortChannel0", 0, true);
    EXPECT_TRUE(get(bound, "PortChannel0").empty());
    state->discardReplay(); // A disconnect outside replay is a no-op.
    EXPECT_TRUE(state->completeReplay()); // Duplicate marker is a no-op.
}

TEST_F(ProtectionStateTest, InvalidPersistedKeysAndGroupShapesNeverAuthorizeCleanup)
{
    for (const auto &key : {"-1", "4294967296", "999999999999999999999999999999", "not-an-id"})
        rows.set(key, peer());
    rows.set(std::to_string(groupId), {{"nexthop_group", ""}, {"esi", esi}, {"router_mac", "02:00:00:00:00:02"}});
    rows.set(std::to_string(groupId+1), {{"nexthop_group", ""}, {"esi", "00:00:00:00:00:00:00:00:00:0z"}});
    restart(); state->beginReplay(); EXPECT_TRUE(state->completeReplay());
    EXPECT_FALSE(get(rows, std::to_string(groupId)).empty());
    EXPECT_FALSE(get(rows, std::to_string(groupId+1)).empty());
    EXPECT_FALSE(get(rows, "4294967296").empty());
}

TEST_F(ProtectionStateTest, LateForeignSlotIsSkippedBeforeAnyPublication)
{
    rows.set(std::to_string(memberId), {{"remote_vtep", "10.0.0.99"}});
    ids.set(std::to_string(memberId+1), {{"NULL", "NULL"}});
    snapshot();
    EXPECT_EQ(get(rows, std::to_string(memberId)).at("remote_vtep"), "10.0.0.99");
    EXPECT_EQ(get(rows, std::to_string(groupId)).at("nexthop_group"), std::to_string(memberId+2));
}
