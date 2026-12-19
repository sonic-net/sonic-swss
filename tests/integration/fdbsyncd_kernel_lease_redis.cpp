// Real ProducerStateTable/SST semantics against a private Redis instance.
#include <gtest/gtest.h>
#include <algorithm>
#include <deque>
#include "select.h"
#include "consumerstatetable.h"
#define private public
#include "fdbsyncd/fdbsync.h"
#undef private

using namespace swss;

class KernelLeaseRedisTest : public ::testing::Test
{
protected:
    DBConnector app{"APPL_DB", 0}, state{"STATE_DB", 0}, config{"CONFIG_DB", 0};
    RedisPipeline pipeline{&app};
    std::unique_ptr<FdbSync> sync;
    const std::string key = "Vlan3101:02:31:00:00:00:01";
    const std::vector<FieldValueTuple> replacement{{"remote_vtep", "192.0.2.99"},
        {"vni", "103101"}, {"type", "dynamic"}};
    void SetUp() override
    {
        ASSERT_TRUE(app.flushdb()); ASSERT_TRUE(state.flushdb()); ASSERT_TRUE(config.flushdb());
        sync.reset(new FdbSync(&pipeline, &state, &config));
    }
    void pin()
    {
        FdbSync::KernelL3Pin pin{301, 229, "PortChannel31", FdbSync::KernelL3Stage::Peer};
        sync->m_kernelL3Pins[key] = pin;
        sync->publishKernelL3Pin(key, pin);
        pipeline.flush();
    }
    KeyOpFieldsValuesTuple consume()
    {
        ConsumerStateTable consumer(&app, APP_VXLAN_FDB_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;
        consumer.pops(entries);
        EXPECT_EQ(entries.size(), 1u);
        return entries.empty() ? KeyOpFieldsValuesTuple{} : entries.front();
    }
    void expectReplacement()
    {
        std::vector<FieldValueTuple> fields;
        ASSERT_TRUE(sync->m_fdbTableRead.get(key, fields));
        std::sort(fields.begin(), fields.end());
        auto expected = replacement;
        std::sort(expected.begin(), expected.end());
        EXPECT_EQ(fields, expected);
    }
};

TEST_F(KernelLeaseRedisTest, WithdrawalBeforeConsumerPopCancelsSet)
{
    pin();
    std::vector<FieldValueTuple> fields;
    ASSERT_FALSE(sync->m_fdbTableRead.get(key, fields));
    ASSERT_TRUE(sync->m_fdbPendingRead.get(key, fields));
    sync->releaseKernelL3Pin(key); pipeline.flush();
    EXPECT_EQ(kfvOp(consume()), DEL_COMMAND);
    EXPECT_FALSE(sync->m_fdbPendingRead.get(key, fields));
    EXPECT_FALSE(sync->m_fdbTableRead.get(key, fields));
}

TEST_F(KernelLeaseRedisTest, CancelPendingPinPreservesCommittedReplacement)
{
    pin();
    sync->m_fdbTableRead.set(key, replacement);
    sync->releaseKernelL3Pin(key); pipeline.flush();
    EXPECT_EQ(kfvOp(consume()), SET_COMMAND);
    expectReplacement();
}

TEST_F(KernelLeaseRedisTest, NewPendingProducerWinsOverCommittedPin)
{
    pin(); consume();
    ProducerStateTable producer(&pipeline, APP_VXLAN_FDB_TABLE_NAME);
    producer.del(key); producer.set(key, replacement); pipeline.flush();
    sync->releaseKernelL3Pin(key); pipeline.flush();
    EXPECT_EQ(kfvOp(consume()), SET_COMMAND);
    expectReplacement();
}

TEST_F(KernelLeaseRedisTest, ModeHandoffCancelsPinWithoutFpmReplacement)
{
    pin();
    sync->setMacSyncMode("fpm"); pipeline.flush();
    EXPECT_EQ(kfvOp(consume()), DEL_COMMAND);
    std::vector<FieldValueTuple> fields;
    EXPECT_FALSE(sync->m_fdbTableRead.get(key, fields));
}

TEST_F(KernelLeaseRedisTest, ConfigSubscriberInvalidatesCachedEligibility)
{
    Table pc(&config, "PORTCHANNEL"), vlan(&config, "VLAN"), member(&config, "VLAN_MEMBER");
    pc.set("PortChannel31", {{"admin_status", "up"}});
    vlan.set("Vlan3101", {{"vlanid", "3101"}});
    member.set("Vlan3101|PortChannel31", {{"tagging_mode", "tagged"}});
    sync->m_kernelL3Links[301] = {"PortChannel31", "team", 229};
    sync->m_kernelL3Links[229] = {"Bridge", "bridge", 0};
    ASSERT_TRUE(sync->validKernelL3Port(301, 229, "Vlan3101"));
    pin();
    Select select;
    select.addSelectable(sync->getCfgVxlanMapTable());
    Table maps(&config, "VXLAN_TUNNEL_MAP");
    auto process = [&] {
        Selectable *ready = nullptr;
        ASSERT_EQ(select.select(&ready, 2000), Select::OBJECT);
        ASSERT_EQ(ready, sync->getCfgVxlanMapTable());
        sync->processCfgVxlanMap();
    };
    maps.set("vtep|Vlan3101", {{"vlan", "Vlan3101"}, {"vni", "103101"}});
    process();
    EXPECT_FALSE(sync->validKernelL3Port(301, 229, "Vlan3101"));
    EXPECT_TRUE(sync->m_kernelL3Pins.empty());
    pipeline.flush();
    EXPECT_EQ(kfvOp(consume()), DEL_COMMAND);
    maps.del("vtep|Vlan3101"); process();
    EXPECT_TRUE(sync->validKernelL3Port(301, 229, "Vlan3101"));
}

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        return 2;
    }
    SonicDBConfig::initialize(argv[1]);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
