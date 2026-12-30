#define private public
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#define private public
#include "switchorch.h"
#include "mirrororch.h"
#include "sfloworch.h"
#undef private

#include "saispy.h"
#include "mock_orch_test.h"
#include "aclorch.h"
#include "mirrororch_sample_port_sai_wrap.h"
#include "mock_sai_capability_wrap.h"

#include <arpa/inet.h>
#include <cstring>
#include <algorithm>

extern std::string gMySwitchType;

extern sai_samplepacket_api_t *sai_samplepacket_api;
extern sai_port_api_t *sai_port_api;
extern sai_mirror_api_t *sai_mirror_api;
extern sai_acl_api_t *sai_acl_api;
extern sai_lag_api_t *sai_lag_api;

namespace mirrororch_test
{
using namespace mock_orch_test;
using namespace mirror_sample_port_wrap_ut;

class MirrorOrchTest : public MockOrchTest
{
protected:
    // createEntry publishes to STATE_DB, which outlives the fixture because
    // all tests share the same Redis instance. Drop both the cache entry
    // and the STATE_DB key the way deleteEntry would.
    void eraseCreatedSession(const string& key)
    {
        gMirrorOrch->m_syncdMirrors.erase(key);
        swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME).del(key);
    }
};

TEST_F(MirrorOrchTest, RejectsIngressWhenUnsupported)
{
    gSwitchOrch->m_portIngressMirrorSupported = false;
    Port port;
    EXPECT_FALSE(gMirrorOrch->setUnsetPortMirror(port, true, true, SAI_NULL_OBJECT_ID));
}

TEST_F(MirrorOrchTest, RejectsEgressWhenUnsupported)
{
    gSwitchOrch->m_portEgressMirrorSupported = false;
    Port port;
    EXPECT_FALSE(gMirrorOrch->setUnsetPortMirror(port, false, true, SAI_NULL_OBJECT_ID));
}

TEST_F(MirrorOrchTest, MirrorEntryDefaultsToNoLabel)
{
    MirrorEntry entry("");
    EXPECT_TRUE(entry.label.empty());
}

TEST_F(MirrorOrchTest, CreateEntryRetriesWhenPolicerMissing)
{
    // policer field is accepted at parse time regardless of existence.
    // The missing-policer check runs after validation and before cache
    // insert so a retry does not leave a session in m_syncdMirrors.
    vector<FieldValueTuple> data;
    data.emplace_back("type", "ERSPAN");
    data.emplace_back("src_ip", "10.0.0.1");
    data.emplace_back("dst_ip", "10.0.0.2");
    data.emplace_back("policer", "nonexistent_policer");

    ASSERT_EQ(gMirrorOrch->createEntry("missing_policer_session", data),
              task_process_status::task_need_retry);
    ASSERT_FALSE(gMirrorOrch->sessionExists("missing_policer_session"));
}

class SampleBindingTest : public MockOrchTest
{
protected:
    std::unique_ptr<PortSampleSaiGuard> guard;
    Consumer* bindings = nullptr;
    void ApplyInitialConfigs() override
    {
        Table ports(m_app_db.get(), APP_PORT_TABLE_NAME);
        auto initial = ut_helper::getInitialSaiPorts();
        for (const auto& port : initial) ports.set(port.first, port.second);
        ports.set("PortConfigDone", {{"count", to_string(initial.size())}});
        ports.set("PortInitDone", {{}});
        gPortsOrch->addExistingData(&ports);
        static_cast<Orch*>(gPortsOrch)->doTask();
    }
    void PostSetUp() override
    {
        guard.reset(new PortSampleSaiGuard());
        bindings = dynamic_cast<Consumer*>(gMirrorOrch->getExecutor("PORT_MIRROR_SAMPLE"));
        ASSERT_NE(bindings, nullptr);
        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;
        gSwitchOrch->m_samplepacketTruncationSupported = true;
        MirrorEntry entry("");
        entry.type = "ERSPAN";
        entry.status = true;
        entry.sessionId = 0x1234;
        gMirrorOrch->m_syncdMirrors.emplace("export1", entry);
    }
    void PreTearDown() override
    {
        g_fail_mirror_session_set = false;
        g_fail_samplepacket_enable_set = false;
        g_fail_egress_samplepacket_enable_set = false;
        g_fail_samplepacket_remove = false;
        g_fail_samplepacket_create = false;
        for (auto& item : gMirrorOrch->m_sampleBindings) item.second.deleting = true;
        gMirrorOrch->syncSampleBindings();
        EXPECT_TRUE(gMirrorOrch->m_sampleBindings.empty());
        gMirrorOrch->m_syncdMirrors.clear();
        guard.reset();
    }
    vector<FieldValueTuple> fields(string rate = "5000", string admin = "up", string truncate = "")
    {
        vector<FieldValueTuple> values{{"mirror_session", "export1"}, {"sample_rate", rate}};
        if (!admin.empty())
        {
            values.emplace_back("admin_state", admin);
        }
        if (!truncate.empty())
        {
            values.emplace_back("truncate_size", truncate);
        }
        return values;
    }
    sai_object_id_t portOid(const string& name)
    {
        Port port;
        EXPECT_TRUE(gPortsOrch->getPort(name, port));
        return port.m_port_id;
    }
    sai_object_id_t sampleOn(const string& port, bool ingress = true)
    {
        sai_attribute_t attr{};
        attr.id = ingress ? SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE : SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE;
        EXPECT_EQ(sai_port_api->get_port_attribute(portOid(port), 1, &attr), SAI_STATUS_SUCCESS);
        return attr.value.oid;
    }
    void verifyIngressSampleMirror(const string& port, sai_object_id_t expected)
    {
        sai_object_id_t mirror = SAI_NULL_OBJECT_ID;
        sai_attribute_t attr{};
        attr.id = SAI_PORT_ATTR_INGRESS_SAMPLE_MIRROR_SESSION;
        attr.value.objlist = {1, &mirror};
        ASSERT_EQ(sai_port_api->get_port_attribute(portOid(port), 1, &attr), SAI_STATUS_SUCCESS);
        EXPECT_EQ(attr.value.objlist.count, expected == SAI_NULL_OBJECT_ID ? 0u : 1u);
        if (expected != SAI_NULL_OBJECT_ID)
        {
            EXPECT_EQ(mirror, expected);
        }
    }
    void remove(const string& key)
    {
        Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").del(key);
        bindings->addToSync(KeyOpFieldsValuesTuple(key, DEL_COMMAND, {}));
        bindings->drain();
    }
    void queueBindingRow(const string& key)
    {
        vector<FieldValueTuple> row;
        ASSERT_TRUE(Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").get(key, row));
        bindings->addToSync(KeyOpFieldsValuesTuple(key, SET_COMMAND, row));
    }
    void writeBinding(const string& key, const vector<FieldValueTuple>& values)
    {
        Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").set(key, values);
        queueBindingRow(key);
        bindings->drain();
    }
    void setAdmin(const string& key, const string& state)
    {
        writeBinding(key, {{"admin_state", state}});
        EXPECT_TRUE(bindings->m_toSync.empty());
    }
    void sflowTask(SflowOrch& sflow, const string& table, const string& key, const string& op,
                   const vector<FieldValueTuple>& values = {})
    {
        auto consumer = dynamic_cast<Consumer*>(sflow.getExecutor(table));
        ASSERT_NE(consumer, nullptr);
        consumer->addToSync(KeyOpFieldsValuesTuple(key, op, values));
        sflow.doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
    }
};

TEST_F(SampleBindingTest, IndependentDirectionsAndPoliciesShareExport)
{
    writeBinding("Ethernet0|rx", fields("2", "up", "64"));
    ASSERT_TRUE(bindings->m_toSync.empty());
    const auto ingress = sampleOn("Ethernet0");
    ASSERT_NE(ingress, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
    verifyIngressSampleMirror("Ethernet0", gMirrorOrch->m_syncdMirrors.at("export1").sessionId);
    writeBinding("Ethernet0|tx", fields("4294967295", "up", "9216"));
    const auto egress = sampleOn("Ethernet0", false);
    ASSERT_NE(egress, SAI_NULL_OBJECT_ID);
    EXPECT_NE(ingress, egress);
    sai_attribute_t attr{};
    attr.id = SAI_SAMPLEPACKET_ATTR_SAMPLE_RATE;
    ASSERT_EQ(sai_samplepacket_api->get_samplepacket_attribute(ingress, 1, &attr), SAI_STATUS_SUCCESS);
    EXPECT_EQ(attr.value.u32, 2u);
    ASSERT_EQ(sai_samplepacket_api->get_samplepacket_attribute(egress, 1, &attr), SAI_STATUS_SUCCESS);
    EXPECT_EQ(attr.value.u32, 0xffffffffu);
    remove("Ethernet0|rx");
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet0", false), egress);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").refCount, 1);
    remove("Ethernet0|tx");
    EXPECT_EQ(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.empty());
    ASSERT_TRUE(gMirrorOrch->sessionExists("export1"));
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").refCount, 0);
}

TEST_F(SampleBindingTest, DisabledBindingsAllocateNothingAndKeepMirrorModeAfterDeletion)
{
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields("5000", "down")), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|tx", fields("5000", "")), task_success);
    for (const auto& item : gMirrorOrch->m_sampleBindings)
    {
        EXPECT_FALSE(item.second.enabled);
        EXPECT_EQ(item.second.samplepacketId, SAI_NULL_OBJECT_ID);
        EXPECT_TRUE(item.second.attachments.empty());
    }
    EXPECT_EQ(gMirrorOrch->deleteEntry("export1"), task_need_retry);
    remove("Ethernet0|rx");
    remove("Ethernet4|tx");
    ASSERT_TRUE(gMirrorOrch->m_sampleBindings.empty());
    vector<string> tables{APP_SFLOW_TABLE_NAME};
    SflowOrch sflow(m_app_db.get(), tables);
    sflowTask(sflow, APP_SFLOW_TABLE_NAME, "global", SET_COMMAND, {{"admin_state", "up"}});
    EXPECT_FALSE(sflow.m_sflowStatus);
}

TEST_F(SampleBindingTest, AdminStateUpdatesPreservePolicyAndSharedExport)
{
    Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").set("Ethernet0|rx", fields("5000", "down", "128"));
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields("5000", "down", "128")), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|tx", fields()), task_success);
    auto otherOid = sampleOn("Ethernet4", false);
    auto exportOid = gMirrorOrch->m_syncdMirrors.at("export1").sessionId;
    setAdmin("Ethernet0|rx", "up");
    auto oid = sampleOn("Ethernet0");
    EXPECT_NE(oid, SAI_NULL_OBJECT_ID);
    setAdmin("Ethernet0|rx", "up");
    EXPECT_EQ(sampleOn("Ethernet0"), oid);
    setAdmin("Ethernet0|rx", "down");
    setAdmin("Ethernet0|rx", "down");
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    const auto& binding = gMirrorOrch->m_sampleBindings.at("Ethernet0|rx");
    EXPECT_FALSE(binding.enabled);
    EXPECT_FALSE(binding.deleting);
    EXPECT_EQ(binding.rate, 5000u);
    EXPECT_EQ(binding.truncate, 128u);
    EXPECT_EQ(binding.session, "export1");
    EXPECT_EQ(binding.samplepacketId, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet4", false), otherOid);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").sessionId, exportOid);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").refCount, 1);
}

TEST_F(SampleBindingTest, PolicyUpdatesRejectedWithoutChangingAdminState)
{
    const string key = "Ethernet0|rx";
    ASSERT_EQ(gMirrorOrch->setSampleBinding(key, fields("5000", "up", "128")), task_success);
    const auto oid = sampleOn("Ethernet0");
    ASSERT_NE(oid, SAI_NULL_OBJECT_ID);
    for (const auto& row : {fields("1000", "down", "128"), fields("5000", "down"),
                            fields("5000", "down", "256"), fields("5000", "invalid", "128"),
                            vector<FieldValueTuple>{{"mirror_session", "export2"}, {"sample_rate", "5000"},
                                                    {"truncate_size", "128"}, {"admin_state", "down"}},
                            vector<FieldValueTuple>{{"mirror_session", "export1"}, {"truncate_size", "128"},
                                                    {"admin_state", "down"}}})
        EXPECT_EQ(gMirrorOrch->setSampleBinding(key, row), task_invalid_entry);
    EXPECT_EQ(gMirrorOrch->setSampleBinding(key, fields("5000", "up", "128")), task_duplicated);
    EXPECT_EQ(sampleOn("Ethernet0"), oid);
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.at(key).enabled);
    EXPECT_EQ(gMirrorOrch->setSampleBinding(key, fields("5000", "down", "128")), task_success);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
}

TEST_F(SampleBindingTest, CoalescedSetsUseCurrentConfigRow)
{
    const string key = "Ethernet0|rx";
    Table cfg(m_config_db.get(), "PORT_MIRROR_SAMPLE");

    cfg.set(key, fields("5000", "up", "128"));
    queueBindingRow(key);
    cfg.hdel(key, "truncate_size");
    queueBindingRow(key);
    bindings->drain();
    ASSERT_TRUE(bindings->m_toSync.empty());
    ASSERT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_sampleBindings.at(key).truncate, 0u);

    queueBindingRow(key);
    cfg.hdel(key, "admin_state");
    queueBindingRow(key);
    bindings->drain();
    EXPECT_TRUE(bindings->m_toSync.empty());
    EXPECT_FALSE(gMirrorOrch->m_sampleBindings.at(key).enabled);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    remove(key);

    cfg.set(key, fields());
    queueBindingRow(key);
    cfg.del(key);
    bindings->drain();
    EXPECT_TRUE(bindings->m_toSync.empty());
    EXPECT_FALSE(gMirrorOrch->m_sampleBindings.count(key));
}

TEST_F(SampleBindingTest, InvalidConfigurationAllocatesNothing)
{
    for (const auto& key : {"Ethernet0", "Ethernet0|both", "Ethernet0|RX", "|rx", "Ethernet0|rx|extra"})
        EXPECT_EQ(gMirrorOrch->setSampleBinding(key, fields()), task_invalid_entry);

    // These negative values can wrap into range on 32-bit or 64-bit platforms.
    for (const auto& rate : {"0", "1", "-1", " -1", "-18446744073709551614", "4294967296", "bad"})
        EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields(rate)), task_invalid_entry)
            << "sample_rate='" << rate << "'";
    for (const auto& truncate : {"-1", "-4294967232", "-18446744073709551552",
                                 "0", "63", "9217", "4294967296", "bad"})
        EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|tx", fields("5000", "up", truncate)), task_invalid_entry)
            << "truncate_size='" << truncate << "'";
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields("5000", "invalid")), task_invalid_entry);
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", {{"mirror_session", "export1"}}), task_invalid_entry);
    for (const auto& rate : {"0", "1"})
        EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields(rate, "up", "128")), task_invalid_entry);
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", {{"sample_rate", "5000"}}), task_invalid_entry);
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.empty());
}

TEST_F(SampleBindingTest, RejectsSpanAndExportsWithSource)
{
    auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
    session.type = "SPAN";
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_invalid_entry);
    session.type = "ERSPAN";
    session.src_port = "Ethernet4";
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_invalid_entry);
}

TEST_F(SampleBindingTest, RejectedExportReleasesPolicerReference)
{
    gPolicerOrch->m_syncdPolicers["policer1"] = 0x1;
    gPolicerOrch->m_policerRefCounts["policer1"] = 0;
    vector<FieldValueTuple> span{{"type", "SPAN"}, {"dst_port", "Ethernet4"}, {"policer", "policer1"}};

    Table sample(m_config_db.get(), "PORT_MIRROR_SAMPLE");
    sample.set("Ethernet0|rx", {{"mirror_session", "export2"}, {"sample_rate", "5000"}});
    EXPECT_EQ(gMirrorOrch->createEntry("export2", span), task_invalid_entry);
    EXPECT_EQ(gPolicerOrch->m_policerRefCounts["policer1"], 0);
    sample.del("Ethernet0|rx");

    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx",
                                               {{"mirror_session", "export2"}, {"sample_rate", "5000"}}),
              task_success);
    EXPECT_EQ(gMirrorOrch->createEntry("export2", span), task_invalid_entry);
    EXPECT_EQ(gPolicerOrch->m_policerRefCounts["policer1"], 0);
}

TEST_F(SampleBindingTest, WaitsForExportAndDestination)
{
    auto exportEntry = gMirrorOrch->m_syncdMirrors.at("export1");
    gMirrorOrch->m_syncdMirrors.erase("export1");
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
    const auto& binding = gMirrorOrch->m_sampleBindings.at("Ethernet0|rx");
    auto expectUnprogrammed = [&] {
        EXPECT_EQ(binding.samplepacketId, SAI_NULL_OBJECT_ID);
        EXPECT_TRUE(binding.attachments.empty());
        EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    };
    expectUnprogrammed();
    exportEntry.status = false;
    exportEntry.sessionId = SAI_NULL_OBJECT_ID;
    auto& session = gMirrorOrch->m_syncdMirrors.emplace("export1", exportEntry).first->second;
    gMirrorOrch->doTask();
    expectUnprogrammed();
    session.status = true;
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|tx", fields()), task_success);
    expectUnprogrammed();
    EXPECT_EQ(gMirrorOrch->m_sampleBindings.at("Ethernet4|tx").samplepacketId, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(session.refCount, 0);

    session.status = false;
    session.srcIp = IpAddress("10.0.0.1");
    session.dstIp = IpAddress("10.0.0.2");
    const NextHopKey nextHop(session.dstIp, "Ethernet8");
    session.nexthopInfo.nexthop = nextHop;
    const MacAddress mac("00:11:22:33:44:55");
    gNeighOrch->m_syncdNeighbors[nextHop].mac = mac;
    gNeighOrch->m_syncdNextHops[nextHop] = {SAI_NULL_OBJECT_ID, 0, 0};
    gMirrorOrch->updateNeighbor({nextHop, mac, true});
    ASSERT_TRUE(session.status);
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_NE(sampleOn("Ethernet4", false), SAI_NULL_OBJECT_ID);
    ASSERT_TRUE(gMirrorOrch->deactivateSession("export1", session));
}

TEST_F(SampleBindingTest, RecreatesExportAfterBindingCleanupAndDeletion)
{
    const string name = "collector", key = "Ethernet0|rx";
    auto* exports = dynamic_cast<Consumer*>(gMirrorOrch->getExecutor(CFG_MIRROR_SESSION_TABLE_NAME));
    ASSERT_NE(exports, nullptr);
    const NextHopKey nextHop{"10.0.0.1@Ethernet8"};
    gNeighOrch->m_syncdNeighbors[nextHop].mac = MacAddress("00:11:22:33:44:55");
    gNeighOrch->m_syncdNextHops[nextHop] = {SAI_NULL_OBJECT_ID, 0, 0};
    gRouteOrch->m_syncdRoutes[gVirtualRouterId][IpPrefix("10.0.0.0/24")].nhg_key = NextHopGroupKey(nextHop.to_string());

    Table config(m_config_db.get(), CFG_MIRROR_SESSION_TABLE_NAME);
    Table state(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME);
    const vector<FieldValueTuple> binding{{"mirror_session", name}, {"sample_rate", "5000"}, {"admin_state", "up"}};

    for (const auto* dst : {"10.0.0.2", "10.0.0.3"})
    {
        SCOPED_TRACE(dst);
        const vector<FieldValueTuple> row{{"src_ip", "192.0.2.1"}, {"dst_ip", dst}};
        config.set(name, row);
        exports->addToSync(KeyOpFieldsValuesTuple(name, SET_COMMAND, row));
        exports->drain();
        ASSERT_TRUE(gMirrorOrch->sessionExists(name));
        const auto& session = gMirrorOrch->m_syncdMirrors.at(name);
        ASSERT_TRUE(session.isActiveSampleExport());
        sai_attribute_t attr{};
        attr.id = SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS;
        ASSERT_EQ(sai_mirror_api->get_mirror_session_attribute(session.sessionId, 1, &attr), SAI_STATUS_SUCCESS);
        EXPECT_EQ(attr.value.ipaddr.addr.ip4, IpAddress(dst).getV4Addr());

        ASSERT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
        writeBinding(key, binding);
        ASSERT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
        verifyIngressSampleMirror("Ethernet0", session.sessionId);

        g_fail_samplepacket_remove = true;
        remove(key);
        ASSERT_EQ(bindings->m_toSync.count(key), 1u);
        g_fail_samplepacket_remove = false;
        bindings->drain();
        ASSERT_TRUE(bindings->m_toSync.empty());
        ASSERT_EQ(session.refCount, 0);

        config.del(name);
        exports->addToSync(KeyOpFieldsValuesTuple(name, DEL_COMMAND, {}));
        exports->drain();
        ASSERT_FALSE(gMirrorOrch->sessionExists(name));
        vector<FieldValueTuple> stateRow;
        ASSERT_FALSE(state.get(name, stateRow));
    }
}

TEST_F(SampleBindingTest, UnsupportedCapabilitiesLeaveBindingUnattached)
{
    gSwitchOrch->m_portIngressSampleMirrorSupported = false;
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    gSwitchOrch->m_samplepacketTruncationSupported = false;
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|tx", fields("5000", "up", "128")), task_success);
    EXPECT_EQ(sampleOn("Ethernet4", false), SAI_NULL_OBJECT_ID);
}

TEST_F(SampleBindingTest, ExplicitSflowDownSelectsModeBeforeAppDbReplay)
{
    Table sflow(m_config_db.get(), "SFLOW");
    sflow.set("global", {{"admin_state", "down"}});
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields("5000", "down")), task_invalid_entry);
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.empty());
    sflow.del("global");
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_invalid_entry);
}

class ConflictingSamplingConfigTest : public SampleBindingTest
{
protected:
    void ApplySaiMock() override
    {
        Table(m_config_db.get(), "SFLOW").set("global", {{"admin_state", "down"}});
        Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").set("Ethernet0|rx", fields("5000", "down"));
    }

};

TEST_F(ConflictingSamplingConfigTest, CorrectingConfigDoesNotChangeModeUntilRestart)
{
    Table(m_config_db.get(), "SFLOW").del("global");
    EXPECT_FALSE(gMirrorOrch->claimSflowMode());
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_invalid_entry);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").del("Ethernet0|rx");
}

TEST_F(SampleBindingTest, SflowGlobalDoesNotTakeOverAttachedBinding)
{
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
    auto oid = sampleOn("Ethernet0");
    ASSERT_NE(oid, SAI_NULL_OBJECT_ID);
    Table sflow(m_config_db.get(), "SFLOW");
    sflow.set("global", {{"admin_state", "up"}});
    gMirrorOrch->doTask();
    EXPECT_EQ(sampleOn("Ethernet0"), oid);
    sflow.del("global");
}

TEST_F(SampleBindingTest, ExistingSamplePacketNotOverwritten)
{
    sai_attribute_t attr{};
    attr.id = SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE;
    attr.value.oid = 0x9876;
    ASSERT_EQ(sai_port_api->set_port_attribute(portOid("Ethernet0"), &attr), SAI_STATUS_SUCCESS);
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
    EXPECT_EQ(sampleOn("Ethernet0"), 0x9876u);
    EXPECT_TRUE(gMirrorOrch->m_sampleOwners.empty());
    attr.value.oid = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(sai_port_api->set_port_attribute(portOid("Ethernet0"), &attr), SAI_STATUS_SUCCESS);
    gMirrorOrch->doTask();
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
}

TEST_F(SampleBindingTest, PreRebootSamplePacketIsReplacedOnlyDuringWarmRestore)
{
    sai_attribute_t attr{};
    attr.id = SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE;
    attr.value.oid = 0x9876;
    ASSERT_EQ(sai_port_api->set_port_attribute(portOid("Ethernet0"), &attr), SAI_STATUS_SUCCESS);
    gMirrorOrch->m_isWarmRestoreStage = true;
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
    auto restored = sampleOn("Ethernet0");
    EXPECT_NE(restored, SAI_NULL_OBJECT_ID);
    EXPECT_NE(restored, 0x9876u);

    gMirrorOrch->onWarmBootEnd();
    ASSERT_EQ(sai_port_api->set_port_attribute(portOid("Ethernet4"), &attr), SAI_STATUS_SUCCESS);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|rx", fields()), task_success);
    EXPECT_EQ(sampleOn("Ethernet4"), 0x9876u);
}

TEST_F(SampleBindingTest, RetriesResourceFailureButNotRejectedAttachment)
{
    const string key = "Ethernet0|rx";
    g_fail_samplepacket_create = true;
    writeBinding(key, fields());
    EXPECT_EQ(gMirrorOrch->m_sampleBindings.at(key).samplepacketId, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_sampleRetries.count(key), 1u);
    g_fail_samplepacket_create = false;
    g_fail_mirror_session_set = true;
    gMirrorOrch->doTask();
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->m_sampleOwners.empty());
    EXPECT_EQ(gMirrorOrch->m_sampleRetries.count(key), 0u);
    g_fail_mirror_session_set = false;
    gMirrorOrch->doTask();
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    setAdmin(key, "down");
    setAdmin(key, "up");
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    remove(key);
}

TEST_F(SampleBindingTest, FailedDetachRetainsOwnershipAndExportReference)
{
    Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").set("Ethernet0|rx", fields());
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
    auto oid = sampleOn("Ethernet0");
    g_fail_mirror_session_set = true;
    setAdmin("Ethernet0|rx", "down");
    EXPECT_EQ(sampleOn("Ethernet0"), oid);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").refCount, 1);
    EXPECT_FALSE(gMirrorOrch->m_sampleOwners.empty());
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").cleanupPending);
    gMirrorOrch->doTask();
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").cleanupPending);
    g_fail_mirror_session_set = false;
    gMirrorOrch->doTask();
    EXPECT_FALSE(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").cleanupPending);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").refCount, 0);
    setAdmin("Ethernet0|rx", "up");
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    remove("Ethernet0|rx");
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.empty());
}

TEST_F(SampleBindingTest, FailedSamplePacketDetachAndRemovalRetried)
{
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
    auto oid = sampleOn("Ethernet0");

    g_fail_samplepacket_enable_set = true;
    remove("Ethernet0|rx");
    EXPECT_FALSE(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").attachments.at(portOid("Ethernet0")).mirrorSet);
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").attachments.at(portOid("Ethernet0")).sampleSet);
    verifyIngressSampleMirror("Ethernet0", SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet0"), oid);
    EXPECT_EQ(gMirrorOrch->deleteEntry("export1"), task_need_retry);
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields("1000")), task_need_retry);

    g_fail_samplepacket_enable_set = false;
    g_fail_samplepacket_remove = true;
    static_cast<Orch*>(gMirrorOrch)->doTask();
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").attachments.empty());
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_NE(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").samplepacketId, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").refCount, 1);

    g_fail_samplepacket_remove = false;
    static_cast<Orch*>(gMirrorOrch)->doTask();
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.empty());
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("export1").refCount, 0);
}

TEST_F(SampleBindingTest, PortChannelMembershipAndDirectMemberConflict)
{
    Port lag;
    lag.m_alias = "PortChannel10";
    lag.m_type = Port::LAG;
    lag.m_members.insert("Ethernet0");
    gPortsOrch->setPort(lag.m_alias, lag);
    EXPECT_EQ(gMirrorOrch->setSampleBinding("PortChannel10|rx", fields()), task_success);
    auto oid = sampleOn("Ethernet0");
    EXPECT_NE(oid, SAI_NULL_OBJECT_ID);
    lag.m_members.insert("Ethernet4");
    gPortsOrch->setPort(lag.m_alias, lag);
    Port member;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", member));
    gMirrorOrch->updateLagMember({lag, member, true});
    EXPECT_EQ(sampleOn("Ethernet4"), oid);
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|rx", fields("1000")), task_success);
    EXPECT_EQ(sampleOn("Ethernet4"), oid);
    lag.m_members.erase("Ethernet4");
    gPortsOrch->setPort(lag.m_alias, lag);
    gMirrorOrch->updateLagMember({lag, member, false});
    gMirrorOrch->doTask();
    EXPECT_NE(sampleOn("Ethernet4"), SAI_NULL_OBJECT_ID);
    EXPECT_NE(sampleOn("Ethernet4"), oid);
    remove("PortChannel10|rx");
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_NE(sampleOn("Ethernet4"), SAI_NULL_OBJECT_ID);
}

TEST_F(SampleBindingTest, TruncationRequiresExplicitSampleRate)
{
    const string key = "Ethernet0|rx";
    writeBinding(key, {{"mirror_session", "export1"}, {"truncate_size", "128"}});
    EXPECT_FALSE(gMirrorOrch->m_sampleBindings.count(key));
    setAdmin(key, "up");
    EXPECT_FALSE(gMirrorOrch->m_sampleBindings.count(key));
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);

    writeBinding(key, {{"sample_rate", "2"}});
    const auto oid = sampleOn("Ethernet0");
    ASSERT_NE(oid, SAI_NULL_OBJECT_ID);
    sai_attribute_t attr{};
    attr.id = SAI_SAMPLEPACKET_ATTR_SAMPLE_RATE;
    ASSERT_EQ(sai_samplepacket_api->get_samplepacket_attribute(oid, 1, &attr), SAI_STATUS_SUCCESS);
    EXPECT_EQ(attr.value.u32, 2u);
    attr.id = SAI_SAMPLEPACKET_ATTR_TRUNCATE_ENABLE;
    ASSERT_EQ(sai_samplepacket_api->get_samplepacket_attribute(oid, 1, &attr), SAI_STATUS_SUCCESS);
    EXPECT_TRUE(attr.value.booldata);
    attr.id = SAI_SAMPLEPACKET_ATTR_TRUNCATE_SIZE;
    ASSERT_EQ(sai_samplepacket_api->get_samplepacket_attribute(oid, 1, &attr), SAI_STATUS_SUCCESS);
    EXPECT_EQ(attr.value.u32, 128u);
    remove(key);
}

TEST_F(SampleBindingTest, EmptyLagWaitsThenFollowsMembers)
{
    Port lag;
    lag.m_alias = "PortChannel20";
    lag.m_type = Port::LAG;
    gPortsOrch->setPort(lag.m_alias, lag);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel20|rx", fields()), task_success);
    EXPECT_EQ(gMirrorOrch->m_sampleBindings.at("PortChannel20|rx").samplepacketId, SAI_NULL_OBJECT_ID);
    lag.m_members.insert("Ethernet0");
    gPortsOrch->setPort(lag.m_alias, lag);
    Port member;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", member));
    gMirrorOrch->doTask();
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    gMirrorOrch->updateLagMember({lag, member, true});
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    lag.m_members.clear();
    gPortsOrch->setPort(lag.m_alias, lag);
    gMirrorOrch->updateLagMember({lag, member, false});
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_sampleBindings.at("PortChannel20|rx").samplepacketId, SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->sessionExists("export1"));
}

TEST_F(SampleBindingTest, MissingSourceWaitsForPhysicalPortAdd)
{
    Port port;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", port));
    port.m_alias = "Ethernet200";
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet200|rx", fields()), task_success);
    gPortsOrch->setPort(port.m_alias, port);
    gPortsOrch->m_port_ref_count[port.m_alias] = 0;
    gMirrorOrch->doTask();
    EXPECT_EQ(sampleOn(port.m_alias), SAI_NULL_OBJECT_ID);
    PortUpdate added{port, true};
    gMirrorOrch->update(SUBJECT_TYPE_PORT_CHANGE, &added);
    EXPECT_NE(sampleOn(port.m_alias), SAI_NULL_OBJECT_ID);
}

TEST_F(SampleBindingTest, PartialLagMemberDetachIsCompletedOnRejoin)
{
    Port lag;
    lag.m_alias = "PortChannel10";
    lag.m_type = Port::LAG;
    lag.m_members.insert("Ethernet0");
    lag.m_members.insert("Ethernet4");
    gPortsOrch->setPort(lag.m_alias, lag);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel10|rx", fields()), task_success);
    Port member;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", member));

    lag.m_members.erase("Ethernet4");
    gPortsOrch->setPort(lag.m_alias, lag);
    g_fail_samplepacket_enable_set = true;
    gMirrorOrch->updateLagMember({lag, member, false});
    EXPECT_FALSE(gMirrorOrch->m_sampleBindings.at("PortChannel10|rx").attachments.at(member.m_port_id).mirrorSet);

    g_fail_samplepacket_enable_set = false;
    lag.m_members.insert("Ethernet4");
    gPortsOrch->setPort(lag.m_alias, lag);
    gMirrorOrch->updateLagMember({lag, member, true});
    EXPECT_NE(sampleOn("Ethernet4"), SAI_NULL_OBJECT_ID);
    verifyIngressSampleMirror(member.m_alias, gMirrorOrch->m_syncdMirrors.at("export1").sessionId);
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
}

TEST_F(SampleBindingTest, RemovingSflowGlobalAndRetryingPortCleanupDoesNotReleaseMode)
{
    vector<string> tables{APP_SFLOW_TABLE_NAME, APP_SFLOW_SESSION_TABLE_NAME};
    SflowOrch sflow(m_app_db.get(), tables);
    sflowTask(sflow, APP_SFLOW_TABLE_NAME, "global", SET_COMMAND, {{"admin_state", "up"}});
    sflowTask(sflow, APP_SFLOW_SESSION_TABLE_NAME, "Ethernet0", SET_COMMAND,
              {{"sample_rate", "5000"}, {"sample_direction", "both"}});
    auto oid = sampleOn("Ethernet0");
    ASSERT_NE(oid, SAI_NULL_OBJECT_ID);
    sflowTask(sflow, APP_SFLOW_TABLE_NAME, "global", DEL_COMMAND);
    auto consumer = dynamic_cast<Consumer*>(sflow.getExecutor(APP_SFLOW_SESSION_TABLE_NAME));
    ASSERT_NE(consumer, nullptr);
    consumer->addToSync(KeyOpFieldsValuesTuple("Ethernet0", DEL_COMMAND, {}));

    g_fail_egress_samplepacket_enable_set = true;
    sflow.doTask(*consumer);
    EXPECT_FALSE(consumer->m_toSync.empty());
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet0", false), oid);

    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_invalid_entry);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);

    g_fail_egress_samplepacket_enable_set = false;
    sflow.doTask(*consumer);
    EXPECT_TRUE(consumer->m_toSync.empty());
    EXPECT_EQ(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_invalid_entry);
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.empty());
}

TEST_F(SampleBindingTest, RetriedExportWithdrawalBlocksBindingsUntilNeighborRecovery)
{
    auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
    session.status = false;
    session.sessionId = SAI_NULL_OBJECT_ID;
    session.srcIp = IpAddress("10.0.0.1");
    session.dstIp = IpAddress("10.0.0.2");
    const NextHopKey nextHop(session.dstIp, "Ethernet4");
    session.nexthopInfo.nexthop = nextHop;
    session.neighborInfo.portId = portOid("Ethernet4");
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", session.neighborInfo.port));
    session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");
    session.greType = 0x8949;
    ASSERT_TRUE(gMirrorOrch->activateSession("export1", session));
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|tx", fields()), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|rx", fields()), task_success);
    g_fail_egress_samplepacket_enable_set = true;
    gMirrorOrch->updateNeighbor({nextHop, session.neighborInfo.mac, false});
    EXPECT_TRUE(session.status);
    EXPECT_EQ(session.refCount, 1);
    EXPECT_EQ(sampleOn("Ethernet4"), SAI_NULL_OBJECT_ID);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet8|rx", fields()), task_success);
    EXPECT_EQ(sampleOn("Ethernet8"), SAI_NULL_OBJECT_ID);

    g_fail_egress_samplepacket_enable_set = false;
    gMirrorOrch->doTask();
    EXPECT_FALSE(session.status);
    EXPECT_EQ(session.sessionId, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(session.refCount, 0);
    EXPECT_EQ(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet8"), SAI_NULL_OBJECT_ID);

    gNeighOrch->m_syncdNeighbors[nextHop].mac = session.neighborInfo.mac;
    gNeighOrch->m_syncdNextHops[nextHop] = {SAI_NULL_OBJECT_ID, 0, 0};
    gMirrorOrch->updateNeighbor({nextHop, session.neighborInfo.mac, true});
    ASSERT_TRUE(session.status);
    EXPECT_NE(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
    EXPECT_NE(sampleOn("Ethernet4"), SAI_NULL_OBJECT_ID);
    EXPECT_NE(sampleOn("Ethernet8"), SAI_NULL_OBJECT_ID);
    ASSERT_TRUE(gMirrorOrch->deactivateSession("export1", session));
}

TEST_F(SampleBindingTest, LagMemberRemovalSkipsInactiveExport)
{
    Port lag;
    lag.m_alias = "PortChannel10";
    lag.m_type = Port::LAG;
    lag.m_members.insert("Ethernet4");
    lag.m_members.insert("Ethernet8");
    gPortsOrch->setPort(lag.m_alias, lag);
    auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
    session.status = false;
    session.sessionId = SAI_NULL_OBJECT_ID;
    session.srcIp = IpAddress("10.0.0.1");
    session.dstIp = IpAddress("10.0.0.2");
    session.neighborInfo.port = lag;
    session.neighborInfo.portId = portOid("Ethernet4");
    session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");
    session.greType = 0x8949;
    ASSERT_TRUE(gMirrorOrch->activateSession("export1", session));

    gMirrorOrch->updateNeighbor({NextHopKey(string("10.0.0.2"), lag.m_alias), session.neighborInfo.mac, false});
    ASSERT_FALSE(session.status);

    Port member;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", member));
    lag.m_members.erase("Ethernet4");
    gPortsOrch->setPort(lag.m_alias, lag);
    setSaiFailureStatus(false);
    gMirrorOrch->updateLagMember({lag, member, false});
    EXPECT_FALSE(session.status);
    EXPECT_EQ(session.neighborInfo.portId, portOid("Ethernet8"));
    string error;
    EXPECT_FALSE(getSaiFailureStatus(error)) << error;
}

struct MirrorSessionCreate
{
    sai_object_id_t oid;
    vector<sai_attribute_t> attrs;
    const sai_attribute_t* find(sai_attr_id_t id) const
    {
        for (const auto& attr : attrs)
            if (attr.id == id) return &attr;
        return nullptr;
    }
};
static vector<MirrorSessionCreate> g_mirror_creates;
static vector<pair<sai_object_id_t, sai_attribute_t>> g_lag_sets;
static sai_status_t g_mirror_create_status;

static sai_status_t recordCreateMirrorSession(sai_object_id_t *oid, sai_object_id_t, uint32_t count,
                                              const sai_attribute_t *attrs)
{
    if (g_mirror_create_status != SAI_STATUS_SUCCESS) return g_mirror_create_status;
    *oid = 0x9000 + g_mirror_creates.size();
    g_mirror_creates.push_back({*oid, vector<sai_attribute_t>(attrs, attrs + count)});
    return SAI_STATUS_SUCCESS;
}

static sai_status_t recordSetLagAttribute(sai_object_id_t lag, const sai_attribute_t *attr)
{
    g_lag_sets.emplace_back(lag, *attr);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nullGetLagAttribute(sai_object_id_t, uint32_t count, sai_attribute_t *attrs)
{
    for (uint32_t i = 0; i < count; i++) attrs[i].value.oid = SAI_NULL_OBJECT_ID;
    return SAI_STATUS_SUCCESS;
}

class HwsflowSessionTest : public SampleBindingTest
{
protected:
    const sai_object_id_t lagOid = 0x2000000000abcdULL;
    sai_mirror_api_t savedMirrorApi;
    sai_lag_api_t savedLagApi;
    void PostSetUp() override
    {
        SampleBindingTest::PostSetUp();
        savedMirrorApi = *sai_mirror_api;
        savedLagApi = *sai_lag_api;
        sai_mirror_api->create_mirror_session = recordCreateMirrorSession;
        sai_lag_api->set_lag_attribute = recordSetLagAttribute;
        sai_lag_api->get_lag_attribute = nullGetLagAttribute;
        g_mirror_creates.clear();
        g_lag_sets.clear();
        g_mirror_create_status = SAI_STATUS_SUCCESS;
        gSwitchOrch->m_mirrorSessionHwsflowSupported = true;
        gSwitchOrch->m_mirrorSessionSampleRateSupported = true;
        gSwitchOrch->m_mirrorSessionTruncationSupported = true;
        gSwitchOrch->m_lagIngressSampleMirrorSupported = true;
        gSwitchOrch->m_lagEgressSampleMirrorSupported = true;
    }
    void PreTearDown() override
    {
        SampleBindingTest::PreTearDown();
        *sai_mirror_api = savedMirrorApi;
        *sai_lag_api = savedLagApi;
    }
    // An inactive HWSFLOW session with a resolved next hop.
    MirrorEntry& addSession()
    {
        MirrorEntry entry("");
        entry.type = MIRROR_SESSION_HWSFLOW;
        entry.srcIp = IpAddress("10.0.0.1");
        entry.dstIp = IpAddress("10.0.0.2");
        entry.udpSrcPort = 6400;
        entry.udpDstPort = 6344;
        entry.sampleRate = 1024;
        entry.truncateSize = 128;
        entry.neighborInfo.portId = portOid("Ethernet8");
        entry.neighborInfo.port.m_type = Port::PHY;
        entry.sessionId = SAI_NULL_OBJECT_ID;
        return gMirrorOrch->m_syncdMirrors.emplace("hws1", entry).first->second;
    }
    vector<FieldValueTuple> hwsflowFields()
    {
        return {{"mirror_session", "hws1"}, {"admin_state", "up"}};
    }
    uint32_t samplepacketRate(const string& port)
    {
        sai_attribute_t attr{};
        attr.id = SAI_SAMPLEPACKET_ATTR_SAMPLE_RATE;
        EXPECT_EQ(sai_samplepacket_api->get_samplepacket_attribute(sampleOn(port), 1, &attr), SAI_STATUS_SUCCESS);
        return attr.value.u32;
    }
    // Returns 0 for a samplepacket created without truncation: libsaivs has no value to return.
    uint32_t samplepacketTruncate(const string& port)
    {
        sai_attribute_t attr{};
        attr.id = SAI_SAMPLEPACKET_ATTR_TRUNCATE_SIZE;
        return sai_samplepacket_api->get_samplepacket_attribute(sampleOn(port), 1, &attr) == SAI_STATUS_SUCCESS ?
               attr.value.u32 : 0;
    }
};

TEST_F(HwsflowSessionTest, SessionSamplesAndTruncatesAndSamplePacketsCarryOnlyTheSessionRate)
{
    auto& session = addSession();
    ASSERT_TRUE(gMirrorOrch->activateSession("hws1", session));
    ASSERT_EQ(g_mirror_creates.size(), 1u);
    const auto& created = g_mirror_creates[0];
    ASSERT_NE(created.find(SAI_MIRROR_SESSION_ATTR_TYPE), nullptr);
    ASSERT_NE(created.find(SAI_MIRROR_SESSION_ATTR_UDP_SRC_PORT), nullptr);
    ASSERT_NE(created.find(SAI_MIRROR_SESSION_ATTR_UDP_DST_PORT), nullptr);
    EXPECT_EQ(created.find(SAI_MIRROR_SESSION_ATTR_TYPE)->value.s32, SAI_MIRROR_SESSION_TYPE_SFLOW);
    EXPECT_EQ(created.find(SAI_MIRROR_SESSION_ATTR_UDP_SRC_PORT)->value.u16, 6400);
    EXPECT_EQ(created.find(SAI_MIRROR_SESSION_ATTR_UDP_DST_PORT)->value.u16, 6344);
    EXPECT_EQ(created.find(SAI_MIRROR_SESSION_ATTR_GRE_PROTOCOL_TYPE), nullptr);
    ASSERT_NE(created.find(SAI_MIRROR_SESSION_ATTR_SAMPLE_RATE), nullptr);
    ASSERT_NE(created.find(SAI_MIRROR_SESSION_ATTR_TRUNCATE_SIZE), nullptr);
    EXPECT_EQ(created.find(SAI_MIRROR_SESSION_ATTR_SAMPLE_RATE)->value.u32, 1024u);
    EXPECT_EQ(created.find(SAI_MIRROR_SESSION_ATTR_TRUNCATE_SIZE)->value.u16, 128);

    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", hwsflowFields()), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|rx", hwsflowFields()), task_success);
    EXPECT_EQ(g_mirror_creates.size(), 1u);
    EXPECT_EQ(sampleOn("Ethernet0"), sampleOn("Ethernet4"));
    for (const string port : {"Ethernet0", "Ethernet4"})
    {
        EXPECT_EQ(samplepacketRate(port), 1024u);
        EXPECT_EQ(samplepacketTruncate(port), 0u);
    }
}

TEST_F(HwsflowSessionTest, BindingsShareOneSamplePacketUntilTheLastIsRemoved)
{
    auto& session = addSession();
    ASSERT_TRUE(gMirrorOrch->activateSession("hws1", session));
    const vector<string> ports{"Ethernet0", "Ethernet4", "Ethernet12", "Ethernet16", "Ethernet20"};
    for (const auto& port : ports)
    {
        writeBinding(port + "|rx", hwsflowFields());
    }
    const auto shared = sampleOn(ports[0]);
    ASSERT_NE(shared, SAI_NULL_OBJECT_ID);
    for (const auto& port : ports)
    {
        EXPECT_EQ(sampleOn(port), shared);
    }

    sai_attribute_t attr{};
    attr.id = SAI_SAMPLEPACKET_ATTR_SAMPLE_RATE;
    for (size_t i = 0; i + 1 < ports.size(); i++)
    {
        remove(ports[i] + "|rx");
        EXPECT_EQ(sampleOn(ports[i]), SAI_NULL_OBJECT_ID);
        EXPECT_EQ(sai_samplepacket_api->get_samplepacket_attribute(shared, 1, &attr), SAI_STATUS_SUCCESS);
    }
    remove(ports.back() + "|rx");
    EXPECT_NE(sai_samplepacket_api->get_samplepacket_attribute(shared, 1, &attr), SAI_STATUS_SUCCESS);
}

TEST_F(HwsflowSessionTest, SessionWithoutTruncateSizeSendsNoTruncateSize)
{
    auto& session = addSession();
    session.truncateSize = 0;
    ASSERT_TRUE(gMirrorOrch->activateSession("hws1", session));
    ASSERT_EQ(g_mirror_creates.size(), 1u);
    EXPECT_EQ(g_mirror_creates[0].find(SAI_MIRROR_SESSION_ATTR_TRUNCATE_SIZE), nullptr);
    EXPECT_NE(g_mirror_creates[0].find(SAI_MIRROR_SESSION_ATTR_SAMPLE_RATE), nullptr);
}

// activateSession returns false to ask for a retry and true when a retry will not help.
TEST_F(HwsflowSessionTest, SessionCreateRetriesOnlyWhenTheSaiIsOutOfResources)
{
    const sai_status_t retried[] = {SAI_STATUS_INSUFFICIENT_RESOURCES, SAI_STATUS_TABLE_FULL, SAI_STATUS_NO_MEMORY};
    const sai_status_t failed[] = {SAI_STATUS_NOT_SUPPORTED, SAI_STATUS_INVALID_PARAMETER, SAI_STATUS_INVALID_ATTR_VALUE_0};
    auto& session = addSession();
    for (sai_status_t status : retried)
    {
        g_mirror_create_status = status;
        EXPECT_FALSE(gMirrorOrch->activateSession("hws1", session)) << status;
        EXPECT_FALSE(session.status);
    }
    for (sai_status_t status : failed)
    {
        g_mirror_create_status = status;
        EXPECT_TRUE(gMirrorOrch->activateSession("hws1", session)) << status;
        EXPECT_FALSE(session.status);
    }
    EXPECT_TRUE(g_mirror_creates.empty());

    g_mirror_create_status = SAI_STATUS_SUCCESS;
    ASSERT_TRUE(gMirrorOrch->activateSession("hws1", session));
    EXPECT_TRUE(session.status);
    EXPECT_EQ(g_mirror_creates.size(), 1u);
}

TEST_F(HwsflowSessionTest, LagBindsTheLagObjectOnlyWhenCapable)
{
    auto& session = addSession();
    session.status = true;
    session.sessionId = 0x9000;
    Port lag("PortChannel9", Port::LAG);
    lag.m_lag_id = lagOid;
    lag.m_members.insert("Ethernet0");
    gPortsOrch->setPort(lag.m_alias, lag);
    auto lagSet = [&](sai_attr_id_t id) {
        for (const auto& set : g_lag_sets)
            if (set.first == lagOid && set.second.id == id) return true;
        return false;
    };

    // Port sampling capability is not needed when the LAG object is bound.
    gSwitchOrch->m_portIngressSampleMirrorSupported = false;
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|rx", hwsflowFields()), task_success);
    EXPECT_TRUE(lagSet(SAI_LAG_ATTR_INGRESS_SAMPLEPACKET_ENABLE));
    EXPECT_TRUE(lagSet(SAI_LAG_ATTR_INGRESS_SAMPLE_MIRROR_SESSION_LIST));
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_sampleBindings.at("PortChannel9|rx").attachments.count(lagOid), 1u);

    g_lag_sets.clear();
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|tx", hwsflowFields()), task_success);
    EXPECT_TRUE(lagSet(SAI_LAG_ATTR_EGRESS_SAMPLEPACKET_ENABLE));
    EXPECT_TRUE(lagSet(SAI_LAG_ATTR_EGRESS_SAMPLE_MIRROR_SESSION_LIST));
    EXPECT_EQ(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);

    // LAG sampling in one direction blocks member port sampling in both, so a LAG
    // that can sample in only one direction leaves the other direction unbound.
    gSwitchOrch->m_portIngressSampleMirrorSupported = true;
    gSwitchOrch->m_lagEgressSampleMirrorSupported = false;
    remove("PortChannel9|rx");
    remove("PortChannel9|tx");
    g_lag_sets.clear();
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|rx", hwsflowFields()), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|tx", hwsflowFields()), task_success);
    EXPECT_TRUE(lagSet(SAI_LAG_ATTR_INGRESS_SAMPLE_MIRROR_SESSION_LIST));
    EXPECT_FALSE(lagSet(SAI_LAG_ATTR_EGRESS_SAMPLE_MIRROR_SESSION_LIST));
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->m_sampleBindings.at("PortChannel9|tx").attachments.empty());
    EXPECT_TRUE(gMirrorOrch->m_sampleRetries.empty());

    // Without LAG sampling in either direction, the member ports are bound.
    gSwitchOrch->m_lagIngressSampleMirrorSupported = false;
    remove("PortChannel9|rx");
    remove("PortChannel9|tx");
    g_lag_sets.clear();
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|rx", hwsflowFields()), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|tx", hwsflowFields()), task_success);
    EXPECT_TRUE(g_lag_sets.empty());
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_NE(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);

    // An ERSPAN session binds the member ports.
    gSwitchOrch->m_lagIngressSampleMirrorSupported = true;
    gSwitchOrch->m_lagEgressSampleMirrorSupported = true;
    remove("PortChannel9|rx");
    remove("PortChannel9|tx");
    g_lag_sets.clear();
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|rx", fields()), task_success);
    EXPECT_TRUE(g_lag_sets.empty());
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
}

TEST_F(HwsflowSessionTest, LagMemberStaysUnboundWhereTheLagIsSampled)
{
    auto& session = addSession();
    session.status = true;
    session.sessionId = 0x9000;
    Port member;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", member));
    member.m_lag_member_id = 0x1b00;
    gPortsOrch->setPort(member.m_alias, member);
    // LAG sampling in one direction is enough to block both directions on a member.
    gSwitchOrch->m_lagEgressSampleMirrorSupported = false;

    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", hwsflowFields()), task_success);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->m_sampleRetries.empty());

    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|tx", hwsflowFields()), task_success);
    EXPECT_EQ(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->m_sampleRetries.empty());

    member.m_lag_member_id = SAI_NULL_OBJECT_ID;
    gPortsOrch->setPort(member.m_alias, member);
    gMirrorOrch->syncSampleBindings();
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_NE(sampleOn("Ethernet0", false), SAI_NULL_OBJECT_ID);
}

// A SAI can instead reject the LAG member create while the port samples; PortsOrch owns that path.
TEST_F(HwsflowSessionTest, SampledPortJoiningASampledLagIsUnbound)
{
    auto& session = addSession();
    session.status = true;
    session.sessionId = 0x9000;
    Port lag("PortChannel9", Port::LAG);
    lag.m_lag_id = lagOid;
    lag.m_members.insert("Ethernet0");
    gPortsOrch->setPort(lag.m_alias, lag);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("PortChannel9|rx", hwsflowFields()), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|rx", hwsflowFields()), task_success);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|tx", hwsflowFields()), task_success);
    ASSERT_NE(sampleOn("Ethernet4"), SAI_NULL_OBJECT_ID);
    ASSERT_NE(sampleOn("Ethernet4", false), SAI_NULL_OBJECT_ID);

    Port member;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", member));
    member.m_lag_member_id = 0x1b04;
    gPortsOrch->setPort(member.m_alias, member);
    lag.m_members.insert("Ethernet4");
    gPortsOrch->setPort(lag.m_alias, lag);
    gMirrorOrch->updateLagMember({lag, member, true});

    EXPECT_EQ(sampleOn("Ethernet4"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(sampleOn("Ethernet4", false), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->m_sampleRetries.empty());
    const auto& lagBinding = gMirrorOrch->m_sampleBindings.at("PortChannel9|rx");
    EXPECT_EQ(lagBinding.attachments.size(), 1u);
    EXPECT_EQ(lagBinding.attachments.count(lagOid), 1u);
}

TEST_F(HwsflowSessionTest, SessionRejectedWithoutSaiCapabilityOrWithErspanFields)
{
    const vector<FieldValueTuple> valid{{"type", "HWSFLOW"}, {"src_ip", "1.1.1.1"}, {"dst_ip", "2.2.2.2"},
                                        {"sample_rate", "1024"}, {"truncate_size", "128"},
                                        {"udp_src_port", "6400"}, {"udp_dst_port", "6344"}};
    gSwitchOrch->m_mirrorSessionHwsflowSupported = false;
    EXPECT_EQ(gMirrorOrch->createEntry("hws2", valid), task_invalid_entry);
    gSwitchOrch->m_mirrorSessionHwsflowSupported = true;
    gSwitchOrch->m_mirrorSessionSampleRateSupported = false;
    EXPECT_EQ(gMirrorOrch->createEntry("hws2", valid), task_invalid_entry);
    gSwitchOrch->m_mirrorSessionSampleRateSupported = true;
    gSwitchOrch->m_mirrorSessionTruncationSupported = false;
    EXPECT_EQ(gMirrorOrch->createEntry("hws2", valid), task_invalid_entry);
    gSwitchOrch->m_mirrorSessionTruncationSupported = true;

    gPolicerOrch->m_syncdPolicers["policer1"] = 0x1;
    gPolicerOrch->m_policerRefCounts["policer1"] = 0;
    for (const FieldValueTuple& field : vector<FieldValueTuple>{{"gre_type", "0x88be"}, {"policer", "policer1"},
                                                               {"queue", "0"}, {"direction", "RX"},
                                                               {"direction", "TX"}, {"src_port", "Ethernet0"}})
    {
        auto fields = valid;
        fields.push_back(field);
        EXPECT_EQ(gMirrorOrch->createEntry("hws2", fields), task_invalid_entry) << fvField(field);
    }
    EXPECT_EQ(gPolicerOrch->m_policerRefCounts["policer1"], 0);

    auto withoutRate = valid;
    withoutRate.erase(withoutRate.begin() + 3);
    EXPECT_EQ(gMirrorOrch->createEntry("hws2", withoutRate), task_invalid_entry);
    auto negativeRate = valid;
    fvValue(negativeRate[3]) = "-1";
    EXPECT_EQ(gMirrorOrch->createEntry("hws2", negativeRate), task_invalid_entry);
    EXPECT_EQ(gMirrorOrch->createEntry("erspan2", {{"type", "ERSPAN"}, {"src_ip", "1.1.1.1"}, {"dst_ip", "2.2.2.2"},
                                                   {"sample_rate", "1024"}}), task_invalid_entry);
    EXPECT_FALSE(gMirrorOrch->sessionExists("hws2"));

    ASSERT_EQ(gMirrorOrch->createEntry("hws2", valid), task_success);
    const auto& session = gMirrorOrch->m_syncdMirrors.at("hws2");
    EXPECT_EQ(session.sampleRate, 1024u);
    EXPECT_EQ(session.truncateSize, 128u);
    EXPECT_EQ(session.udpSrcPort, 6400);
    EXPECT_EQ(session.udpDstPort, 6344);
    EXPECT_EQ(gMirrorOrch->deleteEntry("hws2"), task_success);

    auto withoutTruncate = valid;
    withoutTruncate.erase(withoutTruncate.begin() + 4);
    ASSERT_EQ(gMirrorOrch->createEntry("hws2", withoutTruncate), task_success);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("hws2").truncateSize, 128u);
    EXPECT_EQ(gMirrorOrch->deleteEntry("hws2"), task_success);

    // Without SAI truncation support, only an explicit truncate_size is rejected.
    gSwitchOrch->m_mirrorSessionTruncationSupported = false;
    ASSERT_EQ(gMirrorOrch->createEntry("hws2", withoutTruncate), task_success);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("hws2").truncateSize, 0u);
    EXPECT_EQ(gMirrorOrch->deleteEntry("hws2"), task_success);
    gSwitchOrch->m_mirrorSessionTruncationSupported = true;

    // YANG defaults direction to BOTH. An HWSFLOW session accepts it and ignores it.
    auto withBoth = valid;
    withBoth.emplace_back("direction", "BOTH");
    ASSERT_EQ(gMirrorOrch->createEntry("hws2", withBoth), task_success);
    EXPECT_EQ(gMirrorOrch->deleteEntry("hws2"), task_success);
}

TEST_F(HwsflowSessionTest, BindingTakesItsRateFromTheSession)
{
    auto& session = addSession();
    session.status = true;
    session.sessionId = 0x9000;

    // Only an HWSFLOW session allows a binding without a rate.
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", {{"mirror_session", "export1"}, {"admin_state", "up"}}),
              task_invalid_entry);

    // A binding with its own rate or truncation is rejected on an HWSFLOW session.
    auto withRate = hwsflowFields();
    withRate.emplace_back("sample_rate", "512");
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", withRate), task_invalid_entry);
    auto withTruncate = hwsflowFields();
    withTruncate.emplace_back("truncate_size", "128");
    EXPECT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", withTruncate), task_invalid_entry);

    Table(m_config_db.get(), "PORT_MIRROR_SAMPLE").set("Ethernet0|rx", hwsflowFields());
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", hwsflowFields()), task_success);
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    const auto sessionOid = gMirrorOrch->m_syncdMirrors.at("hws1").sessionId;
    setAdmin("Ethernet0|rx", "down");
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_sampleBindings.at("Ethernet0|rx").samplepacketId, SAI_NULL_OBJECT_ID);
    setAdmin("Ethernet0|rx", "up");
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(gMirrorOrch->m_syncdMirrors.at("hws1").sessionId, sessionOid);
}

// The bindings rejected above when their session is known are also rejected when it arrives later.
TEST_F(HwsflowSessionTest, LateSessionRejectsAMismatchedBinding)
{
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet4|rx", {{"mirror_session", "late"}, {"admin_state", "up"}}),
              task_success);
    MirrorEntry erspan("");
    erspan.type = MIRROR_SESSION_ERSPAN;
    erspan.status = true;
    erspan.sessionId = 0x9001;
    gMirrorOrch->m_syncdMirrors.emplace("late", erspan);

    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx",
                                            {{"mirror_session", "hws1"}, {"sample_rate", "512"}, {"admin_state", "up"}}),
              task_success);
    auto& session = addSession();
    session.status = true;
    session.sessionId = 0x9000;

    gMirrorOrch->syncSampleBindings();
    for (const string port : {"Ethernet4", "Ethernet0"})
    {
        EXPECT_EQ(sampleOn(port), SAI_NULL_OBJECT_ID);
        EXPECT_TRUE(gMirrorOrch->m_sampleBindings.at(port + "|rx").programmingRejected);
        EXPECT_EQ(gMirrorOrch->m_sampleRetries.count(port + "|rx"), 0u);
    }
}

static vector<sai_attribute_t> g_mirror_sets;

static sai_status_t recordSetMirrorSession(sai_object_id_t, const sai_attribute_t *attr)
{
    g_mirror_sets.push_back(*attr);
    return SAI_STATUS_SUCCESS;
}

TEST_F(HwsflowSessionTest, VoqSessionExportsThroughTheRecircPortWithTheRouterMac)
{
    struct SwitchTypeGuard
    {
        string saved = gMySwitchType;
        ~SwitchTypeGuard() { gMySwitchType = saved; gPortsOrch->m_recircPortRole.erase("Ethernet12"); }
    } guard;
    gMySwitchType = "voq";
    gPortsOrch->m_recircPortRole["Ethernet12"] = Port::Role::Rec;
    const auto recirc = portOid("Ethernet12");
    sai_mirror_api->set_mirror_session_attribute = recordSetMirrorSession;
    Table state(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME);

    auto& hwsflow = addSession();
    hwsflow.neighborInfo.mac = MacAddress("00:11:22:33:44:55");
    MirrorEntry erspan = hwsflow;
    erspan.type = MIRROR_SESSION_ERSPAN;
    erspan.greType = 0x8949;
    erspan.sampleRate = 0;
    erspan.truncateSize = 0;
    gMirrorOrch->m_syncdMirrors.emplace("ers1", erspan);

    for (const string name : {"hws1", "ers1"})
    {
        SCOPED_TRACE(name);
        auto& session = gMirrorOrch->m_syncdMirrors.at(name);
        g_mirror_creates.clear();
        g_mirror_sets.clear();
        ASSERT_TRUE(gMirrorOrch->activateSession(name, session));
        ASSERT_EQ(g_mirror_creates.size(), 1u);
        ASSERT_NE(g_mirror_creates[0].find(SAI_MIRROR_SESSION_ATTR_MONITOR_PORT), nullptr);
        ASSERT_NE(g_mirror_creates[0].find(SAI_MIRROR_SESSION_ATTR_DST_MAC_ADDRESS), nullptr);
        EXPECT_EQ(g_mirror_creates[0].find(SAI_MIRROR_SESSION_ATTR_MONITOR_PORT)->value.oid, recirc);
        EXPECT_EQ(MacAddress(g_mirror_creates[0].find(SAI_MIRROR_SESSION_ATTR_DST_MAC_ADDRESS)->value.mac), gMacAddress);
        string value;
        ASSERT_TRUE(state.hget(name, "monitor_port", value));
        EXPECT_EQ(value, "Ethernet12");
        ASSERT_TRUE(state.hget(name, "dst_mac", value));
        EXPECT_EQ(value, gMacAddress.to_string());

        // A new next hop keeps the recirc port and the router MAC. An HWSFLOW session sends no set.
        session.neighborInfo.portId = portOid("Ethernet4");
        session.neighborInfo.mac = MacAddress("00:11:22:33:44:66");
        ASSERT_TRUE(gMirrorOrch->updateSessionDstPort(name, session));
        ASSERT_TRUE(gMirrorOrch->updateSessionDstMac(name, session));
        ASSERT_EQ(g_mirror_sets.size(), session.type == MIRROR_SESSION_HWSFLOW ? 0u : 2u);
        ASSERT_TRUE(state.hget(name, "monitor_port", value));
        EXPECT_EQ(value, "Ethernet12");
        ASSERT_TRUE(state.hget(name, "dst_mac", value));
        EXPECT_EQ(value, gMacAddress.to_string());
        for (const auto& attr : g_mirror_sets)
        {
            if (attr.id == SAI_MIRROR_SESSION_ATTR_MONITOR_PORT)
                EXPECT_EQ(attr.value.oid, recirc);
            else
                EXPECT_EQ(MacAddress(attr.value.mac), gMacAddress);
        }
    }
}

class VlanFdbRecoveryTest : public SampleBindingTest
{
protected:
    Port vlan;
    Port oldMonitor;
    Port newMonitor;
    FdbEntry fdbEntry;
    const NextHopKey nextHop{string("10.0.0.2"), string("Vlan1000")};

    void setUpVlanExport()
    {
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", oldMonitor));
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet8", newMonitor));

        vlan = Port("Vlan1000", Port::VLAN);
        vlan.m_vlan_info.vlan_id = 1000;
        vlan.m_vlan_info.vlan_oid = 0x260000000001ULL;
        vlan.m_members.insert(oldMonitor.m_alias);
        vlan.m_members.insert(newMonitor.m_alias);
        gPortsOrch->setPort(vlan.m_alias, vlan);
        gPortsOrch->saiOidToAlias[vlan.m_vlan_info.vlan_oid] = vlan.m_alias;

        oldMonitor.m_bridge_port_id = 0x260000000002ULL;
        newMonitor.m_bridge_port_id = 0x260000000003ULL;
        gPortsOrch->setPort(oldMonitor.m_alias, oldMonitor);
        gPortsOrch->setPort(newMonitor.m_alias, newMonitor);
        gPortsOrch->saiOidToAlias[oldMonitor.m_bridge_port_id] = oldMonitor.m_alias;
        gPortsOrch->saiOidToAlias[newMonitor.m_bridge_port_id] = newMonitor.m_alias;

        fdbEntry.mac = MacAddress("00:11:22:33:44:55");
        fdbEntry.bv_id = vlan.m_vlan_info.vlan_oid;
        fdbEntry.port_name = oldMonitor.m_alias;
        FdbData data;
        data.bridge_port_id = oldMonitor.m_bridge_port_id;
        data.is_flush_pending = false;
        gFdbOrch->m_entries[fdbEntry] = data;

        gNeighOrch->m_syncdNeighbors[nextHop].mac = fdbEntry.mac;
        gNeighOrch->m_syncdNextHops[nextHop] = {SAI_NULL_OBJECT_ID, 0, 0};

        auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
        session.status = false;
        session.sessionId = SAI_NULL_OBJECT_ID;
        session.srcIp = IpAddress("10.0.0.1");
        session.dstIp = IpAddress("10.0.0.2");
        session.greType = 0x8949;
        session.nexthopInfo.nexthop = nextHop;
        session.neighborInfo.neighbor = nextHop;
        session.neighborInfo.mac = fdbEntry.mac;
        session.neighborInfo.port = vlan;
        session.neighborInfo.portId = oldMonitor.m_port_id;
        ASSERT_TRUE(gMirrorOrch->activateSession("export1", session));
        ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", fields()), task_success);
        ASSERT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);

        Port resolved;
        ASSERT_TRUE(gFdbOrch->getPort(fdbEntry.mac, vlan.m_vlan_info.vlan_id, resolved));
        ASSERT_EQ(resolved.m_port_id, oldMonitor.m_port_id);
    }

    void removeOldMemberWithFailedDetach()
    {
        vlan.m_members.erase(oldMonitor.m_alias);
        gPortsOrch->setPort(vlan.m_alias, vlan);
        gFdbOrch->m_entries[fdbEntry].is_flush_pending = true;
        g_fail_mirror_session_set = true;
        gMirrorOrch->updateVlanMember({vlan, oldMonitor, false});
        EXPECT_TRUE(gMirrorOrch->m_syncdMirrors.at("export1").status);
    }

    void addFreshFdb()
    {
        FdbData data;
        data.bridge_port_id = newMonitor.m_bridge_port_id;
        data.is_flush_pending = false;
        gFdbOrch->m_entries[fdbEntry] = data;
        FdbUpdate update{};
        update.entry = fdbEntry;
        update.entry.port_name = newMonitor.m_alias;
        update.port = newMonitor;
        update.add = true;
        gMirrorOrch->updateFdb(update);
    }

    void verifyMonitorPort(sai_object_id_t expected)
    {
        const auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
        sai_attribute_t attr{};
        attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
        ASSERT_EQ(sai_mirror_api->get_mirror_session_attribute(session.sessionId, 1, &attr), SAI_STATUS_SUCCESS);
        EXPECT_EQ(attr.value.oid, expected);
    }
};

TEST_F(VlanFdbRecoveryTest, RetryWaitsForFreshFdbAfterMonitorMemberRemoval)
{
    setUpVlanExport();
    removeOldMemberWithFailedDetach();
    g_fail_mirror_session_set = false;

    gMirrorOrch->doTask();
    auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
    EXPECT_FALSE(session.status);

    gMirrorOrch->updateNeighbor({nextHop, fdbEntry.mac, true});
    EXPECT_FALSE(session.status);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);

    FdbUpdate removed{};
    removed.entry = fdbEntry;
    removed.add = false;
    gMirrorOrch->updateFdb(removed);
    EXPECT_FALSE(session.status);

    addFreshFdb();
    ASSERT_TRUE(session.status);
    EXPECT_EQ(session.neighborInfo.portId, newMonitor.m_port_id);
    verifyMonitorPort(newMonitor.m_port_id);
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->deactivateSession("export1", session));
}

struct MirrorApiOverride
{
    sai_mirror_api_t* original = sai_mirror_api;
    sai_mirror_api_t api = *original;
    MirrorApiOverride() { sai_mirror_api = &api; }
    ~MirrorApiOverride() { sai_mirror_api = original; }
};

TEST_F(VlanFdbRecoveryTest, FreshFdbBeforeCleanupCompletesIsNotLost)
{
    setUpVlanExport();
    auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
    const auto mirror = session.sessionId;
    removeOldMemberWithFailedDetach();
    gMirrorOrch->updateNeighbor({nextHop, fdbEntry.mac, true});
    EXPECT_EQ(session.neighborInfo.portId, SAI_NULL_OBJECT_ID);
    addFreshFdb();
    EXPECT_TRUE(session.status);
    EXPECT_EQ(session.neighborInfo.portId, newMonitor.m_port_id);

    g_fail_mirror_session_set = false;
    {
        MirrorApiOverride probe;
        probe.api.set_mirror_session_attribute = [](sai_object_id_t, const sai_attribute_t* attr) -> sai_status_t {
            ADD_FAILURE() << "Fresh FDB already programmed the destination; unexpected write to " << attr->id;
            return SAI_STATUS_OBJECT_IN_USE;
        };
        gMirrorOrch->doTask();
    }
    ASSERT_TRUE(session.status);
    EXPECT_EQ(session.sessionId, mirror);
    EXPECT_EQ(session.neighborInfo.portId, newMonitor.m_port_id);
    verifyMonitorPort(newMonitor.m_port_id);
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    EXPECT_TRUE(gMirrorOrch->deactivateSession("export1", session));
}

TEST_F(VlanFdbRecoveryTest, FailedMonitorUpdateCannotResumeSamplingFromCachedPort)
{
    setUpVlanExport();
    auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
    const auto mirror = session.sessionId;
    removeOldMemberWithFailedDetach();
    g_fail_mirror_session_set = false;

    {
        MirrorApiOverride blocked;
        static bool monitorWriteAttempted;
        blocked.api.set_mirror_session_attribute = [](sai_object_id_t, const sai_attribute_t* attr) -> sai_status_t {
            EXPECT_EQ(attr->id, SAI_MIRROR_SESSION_ATTR_MONITOR_PORT);
            monitorWriteAttempted = true;
            return SAI_STATUS_OBJECT_IN_USE;
        };
        addFreshFdb();
        monitorWriteAttempted = false;
        gMirrorOrch->doTask();
        EXPECT_TRUE(monitorWriteAttempted);
    }

    ASSERT_EQ(session.sessionId, mirror);
    verifyMonitorPort(oldMonitor.m_port_id);
    EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    gMirrorOrch->doTask();
    ASSERT_EQ(session.sessionId, mirror);
    verifyMonitorPort(newMonitor.m_port_id);
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    ASSERT_TRUE(gMirrorOrch->deactivateSession("export1", session));
}

class SharedExportRecoveryTest : public VlanFdbRecoveryTest, public ::testing::WithParamInterface<bool> {};

TEST_P(SharedExportRecoveryTest, WithdrawalSuspendsExistingAndNewMirrorRules)
{
    setUpVlanExport();
    auto& session = gMirrorOrch->m_syncdMirrors.at("export1");
    const auto oldExport = session.sessionId;
    const bool removalStarted = GetParam();
    const string table = "SHARED_MIRROR";
    auto addAclConfig = [&](const string& name, const string& key, const vector<FieldValueTuple>& values) {
        auto* consumer = dynamic_cast<Consumer*>(gAclOrch->getExecutor(name));
        ASSERT_NE(consumer, nullptr);
        consumer->addToSync(KeyOpFieldsValuesTuple(key, SET_COMMAND, values));
        consumer->drain();
        ASSERT_TRUE(consumer->m_toSync.empty());
    };
    addAclConfig(CFG_ACL_TABLE_TABLE_NAME, table, {{"type", "MIRROR"}, {"ports", "Ethernet0"}});
    addAclConfig(CFG_ACL_RULE_TABLE_NAME, table + "|rule", {{"DSCP", "8"}, {"MIRROR_INGRESS_ACTION", "export1"}});
    auto* rule = gAclOrch->getAclRule(table, "rule");
    ASSERT_NE(rule, nullptr);
    auto verifyAclDestination = [](const AclRule& acl, sai_object_id_t expected) {
        ASSERT_NE(acl.getOid(), SAI_NULL_OBJECT_ID);
        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        sai_attribute_t attr{};
        attr.id = SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_INGRESS;
        attr.value.aclaction.parameter.objlist = {1, &oid};
        ASSERT_EQ(sai_acl_api->get_acl_entry_attribute(acl.getOid(), 1, &attr), SAI_STATUS_SUCCESS);
        EXPECT_TRUE(attr.value.aclaction.enable);
        EXPECT_EQ(attr.value.aclaction.parameter.objlist.count, 1u);
        EXPECT_EQ(oid, expected);
    };
    verifyAclDestination(*rule, oldExport);
    ASSERT_EQ(session.refCount, 2);

    removeOldMemberWithFailedDetach();
    bool activeForAcl = true;
    ASSERT_TRUE(gMirrorOrch->getSessionStatus("export1", activeForAcl));
    EXPECT_FALSE(activeForAcl);
    EXPECT_EQ(rule->getOid(), SAI_NULL_OBJECT_ID);
    addAclConfig(CFG_ACL_RULE_TABLE_NAME, table + "|later", {{"DSCP", "9"}, {"MIRROR_INGRESS_ACTION", "export1"}});
    auto* later = gAclOrch->getAclRule(table, "later");
    ASSERT_NE(later, nullptr);
    gMirrorOrch->doTask();
    EXPECT_EQ(later->getOid(), SAI_NULL_OBJECT_ID);
    EXPECT_EQ(session.refCount, 1);
    if (removalStarted)
    {
        g_fail_mirror_session_set = false;
        MirrorApiOverride blocked;
        blocked.api.remove_mirror_session = [](sai_object_id_t) -> sai_status_t { return SAI_STATUS_OBJECT_IN_USE; };
        gMirrorOrch->doTask();
        ASSERT_EQ(session.sessionId, oldExport);
        ASSERT_TRUE(session.status);
        ASSERT_TRUE(gMirrorOrch->getSessionStatus("export1", activeForAcl));
        EXPECT_FALSE(activeForAcl);
        ASSERT_EQ(rule->getOid(), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(session.refCount, 0);
        addFreshFdb();
        gMirrorOrch->doTask();
        EXPECT_EQ(session.sessionId, oldExport);
        EXPECT_EQ(rule->getOid(), SAI_NULL_OBJECT_ID);
        EXPECT_EQ(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
        verifyMonitorPort(oldMonitor.m_port_id);
    }
    else
    {
        addFreshFdb();
        g_fail_mirror_session_set = false;
    }

    gMirrorOrch->doTask();
    ASSERT_TRUE(session.status);
    EXPECT_EQ(session.sessionId != oldExport, removalStarted);
    verifyMonitorPort(newMonitor.m_port_id);
    verifyAclDestination(*rule, session.sessionId);
    verifyAclDestination(*later, session.sessionId);
    verifyIngressSampleMirror("Ethernet0", session.sessionId);
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
    gMirrorOrch->updateNeighbor({nextHop, fdbEntry.mac, true});
    EXPECT_EQ(session.refCount, 3);
    EXPECT_TRUE(gAclOrch->removeAclTable(table));
    EXPECT_TRUE(gMirrorOrch->deactivateSession("export1", session));
}

INSTANTIATE_TEST_SUITE_P(WithdrawalPhases, SharedExportRecoveryTest, ::testing::Bool());

TEST_F(HwsflowSessionTest, RecreatedSessionRecoveryUpdatesTheMonitorPort)
{
    auto& session = addSession();
    const NextHopKey viaB(session.dstIp, "Ethernet8");
    const NextHopKey viaC(session.dstIp, "Ethernet4");
    const MacAddress mac("00:11:22:33:44:55");
    auto routeVia = [&](const NextHopKey* nextHop) {
        for (const auto& key : {viaB, viaC})
        {
            gNeighOrch->m_syncdNeighbors.erase(key);
            gNeighOrch->m_syncdNextHops.erase(key);
        }
        if (nextHop)
        {
            session.nexthopInfo.nexthop = *nextHop;
            gNeighOrch->m_syncdNeighbors[*nextHop].mac = mac;
            gNeighOrch->m_syncdNextHops[*nextHop] = {SAI_NULL_OBJECT_ID, 0, 0};
        }
        gMirrorOrch->updateSession("hws1", session);
    };
    MirrorApiOverride api;
    static vector<sai_object_id_t> monitorPorts;
    monitorPorts.clear();
    api.api.set_mirror_session_attribute = [](sai_object_id_t, const sai_attribute_t* attr) -> sai_status_t {
        if (attr->id == SAI_MIRROR_SESSION_ATTR_MONITOR_PORT)
        {
            monitorPorts.push_back(attr->value.oid);
        }
        return SAI_STATUS_SUCCESS;
    };
    api.api.remove_mirror_session = [](sai_object_id_t) -> sai_status_t { return SAI_STATUS_SUCCESS; };

    routeVia(&viaC);
    ASSERT_TRUE(session.status);
    ASSERT_EQ(gMirrorOrch->setSampleBinding("Ethernet0|rx", hwsflowFields()), task_success);
    routeVia(&viaB);
    ASSERT_EQ(monitorPorts.back(), portOid("Ethernet8"));

    // Route lost, then the session is re-created on C.
    routeVia(nullptr);
    ASSERT_FALSE(session.status);
    routeVia(&viaC);
    ASSERT_TRUE(session.status);
    ASSERT_NE(g_mirror_creates.back().find(SAI_MIRROR_SESSION_ATTR_MONITOR_PORT), nullptr);
    ASSERT_EQ(g_mirror_creates.back().find(SAI_MIRROR_SESSION_ATTR_MONITOR_PORT)->value.oid, portOid("Ethernet4"));

    // Route lost again with a failed binding detach, then the route returns to B before the retry.
    g_fail_samplepacket_enable_set = true;
    routeVia(nullptr);
    ASSERT_TRUE(session.status);
    ASSERT_EQ(gMirrorOrch->m_pendingExportDeactivations.count("hws1"), 1u);
    g_fail_samplepacket_enable_set = false;
    monitorPorts.clear();
    routeVia(&viaB);

    ASSERT_TRUE(session.status);
    ASSERT_FALSE(monitorPorts.empty());
    EXPECT_EQ(monitorPorts.back(), portOid("Ethernet8"));
    EXPECT_NE(sampleOn("Ethernet0"), SAI_NULL_OBJECT_ID);
}

    class MirrorOrchHwResourcesTest : public MirrorOrchTest
    {
    protected:
        static bool noMirrorSessionAvailable(sai_object_type_t objectType, uint64_t *count,
                                             sai_status_t *status)
        {
            if (objectType != SAI_OBJECT_TYPE_MIRROR_SESSION)
            {
                return false;
            }

            *count = 0;
            *status = SAI_STATUS_SUCCESS;
            return true;
        }

        vector<FieldValueTuple> erspanSession() const
        {
            vector<FieldValueTuple> data;
            data.emplace_back("type", "ERSPAN");
            data.emplace_back("src_ip", "10.0.0.1");
            data.emplace_back("dst_ip", "10.0.0.2");
            return data;
        }

        void eraseCreatedSession(const string& key)
        {
            gMirrorOrch->m_syncdMirrors.erase(key);
            swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME).del(key);
        }

        void PreTearDown() override
        {
            gMirrorOrch->m_recoverySessionMap.clear();
        }
    };

    TEST_F(MirrorOrchHwResourcesTest, CreateEntryRejectsNewSessionWhenNoHwResources)
    {
        sai_availability_ut::ObjectTypeAvailabilityOverrideGuard guard(noMirrorSessionAvailable);

        // A session not in the recovery map must still be rejected when no HW resources are free
        ASSERT_EQ(gMirrorOrch->createEntry("new_session", erspanSession()),
                  task_process_status::task_failed);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.count("new_session"), 0u);
    }

    TEST_F(MirrorOrchHwResourcesTest, CreateEntryAcceptsRecoveredSessionWhenNoHwResources)
    {
        sai_availability_ut::ObjectTypeAvailabilityOverrideGuard guard(noMirrorSessionAvailable);

        // Recovered sessions are the ones bake() found active before warm reboot
        gMirrorOrch->m_recoverySessionMap.emplace("recovered_session", "Ethernet0|10.0.0.3");

        ASSERT_EQ(gMirrorOrch->createEntry("recovered_session", erspanSession()),
                  task_process_status::task_success);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.count("recovered_session"), 1u);

        eraseCreatedSession("recovered_session");
    }

    // -------------------------------------------------------------------------
    // Mirror session LABEL
    // -------------------------------------------------------------------------

    class MirrorOrchLabelTest : public MirrorOrchTest
    {
        void PostSetUp() override
        {
            // Keep label tests independent of the VS capability response.
            gMirrorOrch->m_capabilities.label.capability =
                MirrorSessionCapabilities::AttributeCapability::Supported;
        }
    };

    TEST_F(MirrorOrchLabelTest, CreateEntryAcceptsValidLabel)
    {
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", "Mirror-Session_01");

        ASSERT_EQ(gMirrorOrch->createEntry("labeled_session", data),
                  task_process_status::task_success);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.at("labeled_session").label,
                  "Mirror-Session_01");

        eraseCreatedSession("labeled_session");
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryAcceptsMaximumLengthLabel)
    {
        const string maxLengthLabel(31, 'L');
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", maxLengthLabel);

        ASSERT_EQ(gMirrorOrch->createEntry("max_label_session", data),
                  task_process_status::task_success);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.at("max_label_session").label,
                  maxLengthLabel);

        eraseCreatedSession("max_label_session");
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryRejectsInvalidLabels)
    {
        for (const auto& label : {string(), string(32, 'L'), string("invalid label"), string("invalid.label")})
        {
            vector<FieldValueTuple> data;
            data.emplace_back("type", "ERSPAN");
            data.emplace_back("src_ip", "10.0.0.1");
            data.emplace_back("dst_ip", "10.0.0.2");
            data.emplace_back("label", label);

            ASSERT_EQ(gMirrorOrch->createEntry("invalid_label_session", data),
                      task_process_status::task_invalid_entry);
            ASSERT_FALSE(gMirrorOrch->sessionExists("invalid_label_session"));
        }
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryRejectsDuplicateLabel)
    {
        vector<FieldValueTuple> first;
        first.emplace_back("type", "ERSPAN");
        first.emplace_back("src_ip", "10.0.0.1");
        first.emplace_back("dst_ip", "10.0.0.2");
        first.emplace_back("label", "shared_label");
        ASSERT_EQ(gMirrorOrch->createEntry("first_session", first),
                  task_process_status::task_success);

        vector<FieldValueTuple> second;
        second.emplace_back("type", "ERSPAN");
        second.emplace_back("src_ip", "10.0.0.3");
        second.emplace_back("dst_ip", "10.0.0.4");
        second.emplace_back("label", "shared_label");
        ASSERT_EQ(gMirrorOrch->createEntry("second_session", second),
                  task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("second_session"));

        eraseCreatedSession("first_session");
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryRejectsLabelWhenCapabilityIsUnsupported)
    {
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", "capability_label");

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Unsupported;
        ASSERT_EQ(gMirrorOrch->createEntry("unsupported_label_session", data),
                  task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("unsupported_label_session"));
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryAcceptsLabelWhenCapabilityIsUnknown)
    {
        // A failed capability query is not proof that LABEL is unsupported.
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", "capability_label");

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Unknown;
        ASSERT_EQ(gMirrorOrch->createEntry("unknown_capability_session", data),
                  task_process_status::task_success);
        eraseCreatedSession("unknown_capability_session");
    }

    TEST_F(MirrorOrchLabelTest, QueriesMirrorSessionLabelCreateCapability)
    {
        using namespace mirrororch_sai_wrap_ut;

        {
            MirrorSaiHookGuard guard(setSaiHookQueryFail);
            MirrorSessionCapabilities capabilities;
            ASSERT_TRUE(capabilities.isMirrorSessionLabelSupported());
        }

        {
            MirrorSaiHookGuard guard(setSaiHookCreateSupported);
            MirrorSessionCapabilities capabilities;
            ASSERT_TRUE(capabilities.isMirrorSessionLabelSupported());
        }

        {
            MirrorSaiHookGuard guard(setSaiHookCreateUnsupported);
            MirrorSessionCapabilities capabilities;
            ASSERT_FALSE(capabilities.isMirrorSessionLabelSupported());
        }
    }

    TEST_F(MirrorOrchLabelTest, PublishesMirrorSessionLabelCapability)
    {
        swss::Table capabilityTable(m_state_db.get(), STATE_SWITCH_CAPABILITY_TABLE_NAME);
        string value;

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Supported;
        gMirrorOrch->m_capabilities.writeCapabilitiesToDb();
        ASSERT_TRUE(capabilityTable.hget(
            "switch", "MIRROR_SESSION_LABEL_CAPABLE", value));
        ASSERT_EQ(value, "true");

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Unsupported;
        gMirrorOrch->m_capabilities.writeCapabilitiesToDb();
        ASSERT_TRUE(capabilityTable.hget(
            "switch", "MIRROR_SESSION_LABEL_CAPABLE", value));
        ASSERT_EQ(value, "false");
    }

    TEST_F(MirrorOrchLabelTest, SetSessionStatePublishesLabelOnlyWhenSet)
    {
        // Label is create-only. STATE_DB gets the field only when CONFIG
        // defined one; unlabeled/legacy sessions omit it. Session delete
        // removes the whole STATE_DB key via removeSessionState.
        const string key = "state_label_session";
        swss::Table stateTable(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME);
        MirrorEntry session("");
        session.type = MIRROR_SESSION_ERSPAN;

        gMirrorOrch->setSessionState(key, session, "label");
        string stored;
        ASSERT_FALSE(stateTable.hget(key, "label", stored));

        session.label = "state_label";
        gMirrorOrch->setSessionState(key, session, "label");
        ASSERT_TRUE(stateTable.hget(key, "label", stored));
        ASSERT_EQ(stored, session.label);
        stateTable.del(key);
    }

    TEST_F(MirrorOrchLabelTest, InvalidEntryDoesNotReferencePolicer)
    {
        const string policerName = "mirror_test_policer";
        gPolicerOrch->m_syncdPolicers[policerName] = 0x2000;
        gPolicerOrch->m_policerRefCounts[policerName] = 0;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("policer", policerName);
        data.emplace_back("label", "");

        ASSERT_EQ(gMirrorOrch->createEntry("invalid_policer_session", data),
                  task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("invalid_policer_session"));
        ASSERT_EQ(gPolicerOrch->m_policerRefCounts.at(policerName), 0);

        gPolicerOrch->m_policerRefCounts.erase(policerName);
        gPolicerOrch->m_syncdPolicers.erase(policerName);
    }

    TEST_F(MirrorOrchLabelTest, CachedEntryReferencesPolicerUntilDelete)
    {
        const string policerName = "committed_mirror_policer";
        gPolicerOrch->m_syncdPolicers[policerName] = 0x2001;
        gPolicerOrch->m_policerRefCounts[policerName] = 0;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("policer", policerName);
        data.emplace_back("label", "committed_label");

        ASSERT_EQ(gMirrorOrch->createEntry("committed_policer_session", data),
                  task_process_status::task_success);
        ASSERT_TRUE(gMirrorOrch->sessionExists("committed_policer_session"));
        ASSERT_EQ(gPolicerOrch->m_policerRefCounts.at(policerName), 1);

        ASSERT_EQ(gMirrorOrch->deleteEntry("committed_policer_session"),
                  task_process_status::task_success);
        ASSERT_EQ(gPolicerOrch->m_policerRefCounts.at(policerName), 0);

        gPolicerOrch->m_policerRefCounts.erase(policerName);
        gPolicerOrch->m_syncdPolicers.erase(policerName);
    }

    TEST_F(MirrorOrchLabelTest, ActivateSessionPassesLabelOnlyOnCreate)
    {
        vector<sai_attribute_t> capturedAttributes;
        auto createSpy =
            SpyOn<SAI_API_MIRROR, SAI_OBJECT_TYPE_MIRROR_SESSION>(
                &sai_mirror_api->create_mirror_session);
        createSpy->callFake(
            [&capturedAttributes](sai_object_id_t *oid, sai_object_id_t, uint32_t attrCount,
                const sai_attribute_t *attrList) -> sai_status_t {
                *oid = 0x1234;
                capturedAttributes.assign(attrList, attrList + attrCount);
                return SAI_STATUS_SUCCESS;
            });

        MirrorEntry session("");
        session.type = MIRROR_SESSION_ERSPAN;
        session.srcIp = IpAddress("10.0.0.1");
        session.dstIp = IpAddress("10.0.0.2");
        session.neighborInfo.portId = 0x42;
        session.neighborInfo.port.m_type = Port::PHY;
        session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");
        session.label = "warm_reboot_label";

        ASSERT_TRUE(gMirrorOrch->activateSession("sai_label_session", session));

        auto labelAttribute = std::find_if(
            capturedAttributes.begin(),
            capturedAttributes.end(),
            [](const sai_attribute_t& attribute) {
                return attribute.id == SAI_MIRROR_SESSION_ATTR_LABEL;
            });
        ASSERT_NE(labelAttribute, capturedAttributes.end());
        ASSERT_EQ(string(labelAttribute->value.chardata), session.label);

        swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME)
            .del("sai_label_session");
    }

    TEST_F(MirrorOrchLabelTest, ActivateSessionOmitsAbsentLabel)
    {
        vector<sai_attribute_t> capturedAttributes;
        auto createSpy =
            SpyOn<SAI_API_MIRROR, SAI_OBJECT_TYPE_MIRROR_SESSION>(
                &sai_mirror_api->create_mirror_session);
        createSpy->callFake(
            [&capturedAttributes](sai_object_id_t *oid, sai_object_id_t, uint32_t attrCount,
                const sai_attribute_t *attrList) -> sai_status_t {
                *oid = 0x1235;
                capturedAttributes.assign(attrList, attrList + attrCount);
                return SAI_STATUS_SUCCESS;
            });

        MirrorEntry session("");
        session.type = MIRROR_SESSION_ERSPAN;
        session.srcIp = IpAddress("10.0.0.1");
        session.dstIp = IpAddress("10.0.0.2");
        session.neighborInfo.portId = 0x43;
        session.neighborInfo.port.m_type = Port::PHY;
        session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");

        ASSERT_TRUE(gMirrorOrch->activateSession("unlabeled_session", session));
        ASSERT_EQ(
            std::count_if(
                capturedAttributes.begin(),
                capturedAttributes.end(),
                [](const sai_attribute_t& attribute) {
                    return attribute.id == SAI_MIRROR_SESSION_ATTR_LABEL;
                }),
            0);

        swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME)
            .del("unlabeled_session");
    }

    class MirrorOrchLabelPortTest : public MirrorOrchLabelTest
    {
        void ApplyInitialConfigs() override
        {
            Table portTable(m_app_db.get(), APP_PORT_TABLE_NAME);
            auto ports = ut_helper::getInitialSaiPorts();
            for (const auto& port : ports)
            {
                portTable.set(port.first, port.second);
            }
            portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
            portTable.set("PortInitDone", { {} });

            gPortsOrch->addExistingData(&portTable);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }
    };

    TEST_F(MirrorOrchLabelPortTest, CreateSpanSessionPassesLabelOnCreate)
    {
        vector<sai_attribute_t> capturedAttributes;
        auto createSpy =
            SpyOn<SAI_API_MIRROR, SAI_OBJECT_TYPE_MIRROR_SESSION>(
                &sai_mirror_api->create_mirror_session);
        createSpy->callFake(
            [&capturedAttributes](sai_object_id_t *oid, sai_object_id_t, uint32_t attrCount,
                const sai_attribute_t *attrList) -> sai_status_t {
                *oid = 0x1236;
                capturedAttributes.assign(attrList, attrList + attrCount);
                return SAI_STATUS_SUCCESS;
            });

        vector<FieldValueTuple> data;
        data.emplace_back("type", "SPAN");
        data.emplace_back("dst_port", "Ethernet0");
        data.emplace_back("label", "local_span_label");

        ASSERT_EQ(gMirrorOrch->createEntry("labeled_span_session", data),
                  task_process_status::task_success);

        auto labelAttribute = std::find_if(
            capturedAttributes.begin(),
            capturedAttributes.end(),
            [](const sai_attribute_t& attribute) {
                return attribute.id == SAI_MIRROR_SESSION_ATTR_LABEL;
            });
        ASSERT_NE(labelAttribute, capturedAttributes.end());
        ASSERT_EQ(string(labelAttribute->value.chardata), "local_span_label");

        eraseCreatedSession("labeled_span_session");
    }

    class MirrorAclRangeTest : public MirrorOrchTest
    {
        void ApplyInitialConfigs() override
        {
            Table port_table = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
            auto ports = ut_helper::getInitialSaiPorts();
            for (const auto &it : ports)
            {
                port_table.set(it.first, it.second);
            }
            port_table.set("PortConfigDone", { { "count", to_string(ports.size()) } });
            port_table.set("PortInitDone", { {} });

            gPortsOrch->addExistingData(&port_table);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }
    };

    // A mirror ACL rule with an L4 port range must not keep ACL range references
    // across mirror session down/up events once the rule is deleted.
    TEST_F(MirrorAclRangeTest, MirrorRuleSessionFlapReleasesAclRange)
    {
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gAclOrch, nullptr);
        const string session = "range_flap_session";
        const string table = "RANGE_FLAP_MIRROR";
        const string rule = "r1";

        // SPAN session to Ethernet4: MirrorOrch activates it when it is created
        auto mirrorConsumer = dynamic_cast<Consumer *>(gMirrorOrch->getExecutor(CFG_MIRROR_SESSION_TABLE_NAME));
        ASSERT_NE(mirrorConsumer, nullptr);
        mirrorConsumer->addToSync(deque<KeyOpFieldsValuesTuple>({ { session, SET_COMMAND,
            { { "type", "SPAN" }, { "dst_port", "Ethernet4" } } } }));
        static_cast<Orch *>(gMirrorOrch)->doTask(*mirrorConsumer);
        bool state = false;
        ASSERT_TRUE(gMirrorOrch->getSessionStatus(session, state));
        ASSERT_TRUE(state);

        auto tableConsumer = dynamic_cast<Consumer *>(gAclOrch->getExecutor(CFG_ACL_TABLE_TABLE_NAME));
        auto ruleConsumer = dynamic_cast<Consumer *>(gAclOrch->getExecutor(CFG_ACL_RULE_TABLE_NAME));
        ASSERT_NE(tableConsumer, nullptr);
        ASSERT_NE(ruleConsumer, nullptr);
        tableConsumer->addToSync(deque<KeyOpFieldsValuesTuple>({ { table, SET_COMMAND,
            { { ACL_TABLE_TYPE, TABLE_TYPE_MIRROR }, { ACL_TABLE_STAGE, STAGE_INGRESS },
              { ACL_TABLE_PORTS, "Ethernet0" } } } }));
        static_cast<Orch *>(gAclOrch)->doTask(*tableConsumer);
        ASSERT_NE(gAclOrch->getTableById(table), SAI_NULL_OBJECT_ID);

        ruleConsumer->addToSync(deque<KeyOpFieldsValuesTuple>({ { table + "|" + rule, SET_COMMAND,
            { { RULE_PRIORITY, "10" }, { MATCH_L4_SRC_PORT_RANGE, "100-200" }, { ACTION_MIRROR_ACTION, session } } } }));
        static_cast<Orch *>(gAclOrch)->doTask(*ruleConsumer);
        ASSERT_NE(gAclOrch->getAclRule(table, rule), nullptr);
        ASSERT_NE(gAclOrch->getAclRule(table, rule)->getOid(), SAI_NULL_OBJECT_ID);

        // Mirror session goes inactive, then active again, as MirrorOrch notifies its observers
        MirrorSessionUpdate down = { session, false };
        gAclOrch->update(SUBJECT_TYPE_MIRROR_SESSION_CHANGE, &down);
        ASSERT_EQ(gAclOrch->getAclRule(table, rule)->getOid(), SAI_NULL_OBJECT_ID);
        MirrorSessionUpdate up = { session, true };
        gAclOrch->update(SUBJECT_TYPE_MIRROR_SESSION_CHANGE, &up);
        sai_object_id_t ruleOid = gAclOrch->getAclRule(table, rule)->getOid();
        ASSERT_NE(ruleOid, SAI_NULL_OBJECT_ID);

        // The range object the re-created rule uses
        sai_object_id_t rangeList[2] = { SAI_NULL_OBJECT_ID, SAI_NULL_OBJECT_ID };
        sai_attribute_t attr;
        attr.id = SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE;
        attr.value.aclfield.data.objlist.count = 2;
        attr.value.aclfield.data.objlist.list = rangeList;
        ASSERT_EQ(sai_acl_api->get_acl_entry_attribute(ruleOid, 1, &attr), SAI_STATUS_SUCCESS);
        ASSERT_EQ(attr.value.aclfield.data.objlist.count, 1u);
        const sai_object_id_t rangeOid = rangeList[0];
        ASSERT_NE(rangeOid, SAI_NULL_OBJECT_ID);

        ruleConsumer->addToSync(deque<KeyOpFieldsValuesTuple>({ { table + "|" + rule, DEL_COMMAND, {} } }));
        static_cast<Orch *>(gAclOrch)->doTask(*ruleConsumer);
        ASSERT_EQ(gAclOrch->getAclRule(table, rule), nullptr);

        // The ACL range object is removed from SAI together with its only rule
        sai_attribute_t rattr;
        rattr.id = SAI_ACL_RANGE_ATTR_TYPE;
        EXPECT_NE(sai_acl_api->get_acl_range_attribute(rangeOid, 1, &rattr), SAI_STATUS_SUCCESS);

        // AclRange keeps a static table: drop any reference left behind so later tests start clean
        for (int i = 0; i < 8 && AclRange::remove(SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE, 100, 200); i++)
        {
        }
        tableConsumer->addToSync(deque<KeyOpFieldsValuesTuple>({ { table, DEL_COMMAND, {} } }));
        static_cast<Orch *>(gAclOrch)->doTask(*tableConsumer);
        EXPECT_EQ(gAclOrch->getTableById(table), SAI_NULL_OBJECT_ID);
        mirrorConsumer->addToSync(deque<KeyOpFieldsValuesTuple>({ { session, DEL_COMMAND, {} } }));
        static_cast<Orch *>(gMirrorOrch)->doTask(*mirrorConsumer);
        EXPECT_FALSE(gMirrorOrch->sessionExists(session));
    }

}
