#include "gtest/gtest.h"

#include "logger.h"
#include "mock_table.h"
#include "redisutility.h"
#include "vrfmgr.h"
#include "warm_restart.h"

extern std::vector<std::string> mockCallArgs;
extern int (*callback)(const std::string &cmd, std::string &stdout);

namespace vrfmgr_ut
{
using namespace std;
using namespace swss;

class TestableVrfMgr : public VrfMgr
{
  public:
    using VrfMgr::VrfMgr;
    using Orch::getExecutor;
};

class VrfMgrTest : public ::testing::Test
{
  protected:
    shared_ptr<DBConnector> m_app_db;
    shared_ptr<DBConnector> m_config_db;
    shared_ptr<DBConnector> m_state_db;
    unique_ptr<TestableVrfMgr> m_vrf_mgr;

    void SetUp() override
    {
        testing_db::reset();
        m_app_db = make_shared<DBConnector>("APPL_DB", 0);
        m_config_db = make_shared<DBConnector>("CONFIG_DB", 0);
        m_state_db = make_shared<DBConnector>("STATE_DB", 0);
        WarmStart::initialize("vrfmgrd", "swss");

        vector<string> tables = {
            CFG_VRF_TABLE_NAME,
            CFG_VNET_TABLE_NAME,
            CFG_VXLAN_EVPN_NVO_TABLE_NAME,
        };
        m_vrf_mgr = make_unique<TestableVrfMgr>(
            m_config_db.get(), m_app_db.get(), m_state_db.get(), tables);
        testing_db::resetOperationCounters();
        mockCallArgs.clear();
    }

    void process(const string &table_name,
                 const string &key,
                 const string &op,
                 const vector<FieldValueTuple> &fields)
    {
        auto consumer = dynamic_cast<Consumer *>(m_vrf_mgr->getExecutor(table_name));
        ASSERT_NE(consumer, nullptr);
        consumer->addToSync({key, op, fields});
        m_vrf_mgr->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());
    }

    void addNvo(const string &tunnel_name)
    {
        process(CFG_VXLAN_EVPN_NVO_TABLE_NAME,
                "nvo0", SET_COMMAND, {{"source_vtep", tunnel_name}});
    }

    void removeNvo()
    {
        process(CFG_VXLAN_EVPN_NVO_TABLE_NAME, "nvo0", DEL_COMMAND, {});
    }

    void addVrf(const string &vrf_name, const string &vni)
    {
        Table table(m_config_db.get(), CFG_VRF_TABLE_NAME);
        table.set(vrf_name, {{"vni", vni}});
        process(CFG_VRF_TABLE_NAME, vrf_name, SET_COMMAND, {{"vni", vni}});
    }

    void addDefaultVrf(const string &vni)
    {
        addVrf("default", vni);
    }
};

TEST_F(VrfMgrTest, VnetNamedDefaultRetainsLinuxVrfLifecycle)
{
    const vector<FieldValueTuple> fields = {
        {"vxlan_tunnel", "tunnel0"},
        {"vni", "5000"},
    };

    process(CFG_VNET_TABLE_NAME, "default", SET_COMMAND, fields);

    ASSERT_EQ(mockCallArgs.size(), 2u);
    EXPECT_EQ(mockCallArgs[0],
              "/sbin/ip link add \"default\" type vrf table 1001");
    EXPECT_EQ(mockCallArgs[1], "/sbin/ip link set \"default\" up");

    Table app_vnet(m_app_db.get(), APP_VNET_TABLE_NAME);
    vector<FieldValueTuple> values;
    ASSERT_TRUE(app_vnet.get("default", values));
    EXPECT_EQ(fvsGetValue(values, "vxlan_tunnel", true).get(), "tunnel0");
    EXPECT_EQ(fvsGetValue(values, "vni", true).get(), "5000");

    mockCallArgs.clear();
    process(CFG_VNET_TABLE_NAME, "default", DEL_COMMAND, {});

    ASSERT_EQ(mockCallArgs.size(), 1u);
    EXPECT_EQ(mockCallArgs[0], "/sbin/ip link del \"default\"");
    EXPECT_FALSE(app_vnet.get("default", values));
}

TEST_F(VrfMgrTest, DefaultVrfSkipsLinuxVrfCreation)
{
    addDefaultVrf("5000");

    EXPECT_TRUE(mockCallArgs.empty());
}

TEST_F(VrfMgrTest, VniRemovalWithoutNvoIsSuccessfulNoOp)
{
    addDefaultVrf("5000");

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.hdel("default", "vni");
    config_vrf.hset("default", "v4", "false");

    testing_db::resetOperationCounters();
    process(CFG_VRF_TABLE_NAME, "default", SET_COMMAND, {{"v4", "false"}});

    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_VRF_TABLE_NAME), 0u);
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 0u);

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    ASSERT_TRUE(app_vrf.get("default", values));
    const auto default_vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(default_vni);
    EXPECT_EQ(default_vni.get(), "0");

    addVrf("VrfTenant", "5000");
    values.clear();
    ASSERT_TRUE(app_vrf.get("VrfTenant", values));
    const auto tenant_vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(tenant_vni);
    EXPECT_EQ(tenant_vni.get(), "5000");
}

TEST_F(VrfMgrTest, VniFieldRemovalDeletesPublishedMapping)
{
    const string map_key = "tunnel0:evpn_map_5000_default";

    addNvo("tunnel0");
    addDefaultVrf("5000");

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    ASSERT_TRUE(app_vxlan_vrf.get(map_key, values));

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.hdel("default", "vni");
    config_vrf.hset("default", "v4", "false");
    process(CFG_VRF_TABLE_NAME, "default", SET_COMMAND, {{"v4", "false"}});

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    values.clear();
    ASSERT_TRUE(app_vrf.get("default", values));
    const auto vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(vni);
    EXPECT_EQ(vni.get(), "0");

    values.clear();
    EXPECT_FALSE(app_vxlan_vrf.get(map_key, values));
}

TEST_F(VrfMgrTest, NamedVrfVniFieldRemovalDeletesPublishedMapping)
{
    const string vrf_name = "VrfTenant";
    const string map_key = "tunnel0:evpn_map_5000_" + vrf_name;

    addNvo("tunnel0");
    addVrf(vrf_name, "5000");

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    ASSERT_TRUE(app_vxlan_vrf.get(map_key, values));

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.hdel(vrf_name, "vni");
    config_vrf.hset(vrf_name, "v4", "false");
    process(CFG_VRF_TABLE_NAME, vrf_name, SET_COMMAND, {{"v4", "false"}});

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    values.clear();
    ASSERT_TRUE(app_vrf.get(vrf_name, values));
    const auto vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(vni);
    EXPECT_EQ(vni.get(), "0");

    values.clear();
    EXPECT_FALSE(app_vxlan_vrf.get(map_key, values));
}

TEST_F(VrfMgrTest, PartialVrfUpdatePreservesConfiguredVni)
{
    addNvo("tunnel0");
    addDefaultVrf("5000");

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.hset("default", "v4", "false");

    testing_db::resetOperationCounters();
    process(CFG_VRF_TABLE_NAME, "default", SET_COMMAND, {{"v4", "false"}});

    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_VRF_TABLE_NAME), 0u);
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 0u);

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    ASSERT_TRUE(app_vrf.get("default", values));
    const auto vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(vni);
    EXPECT_EQ(vni.get(), "5000");
}

TEST_F(VrfMgrTest, NvoArrivalPublishesExistingVrfMap)
{
    const string map_key = "tunnel0:evpn_map_5000_default";

    addDefaultVrf("5000");
    testing_db::resetOperationCounters();
    addNvo("tunnel0");

    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_VRF_TABLE_NAME), 1u);
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 0u);

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_TRUE(app_vxlan_vrf.get(map_key, values));
}

TEST_F(VrfMgrTest, ExistingNvoUpdateDoesNotMoveVrfMapping)
{
    const string old_key = "tunnel0:evpn_map_5000_default";
    const string new_key = "tunnel1:evpn_map_5000_default";

    addNvo("tunnel0");
    addDefaultVrf("5000");

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    ASSERT_TRUE(app_vxlan_vrf.get(old_key, values));

    testing_db::resetOperationCounters();
    addNvo("tunnel1");

    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_VRF_TABLE_NAME), 0u);
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 0u);
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(old_key, values));
    values.clear();
    EXPECT_FALSE(app_vxlan_vrf.get(new_key, values));
}

TEST_F(VrfMgrTest, NvoRemovalWithdrawsPublishedMapping)
{
    const string map_key = "tunnel0:evpn_map_5000_default";

    addNvo("tunnel0");
    addDefaultVrf("5000");

    testing_db::resetOperationCounters();
    removeNvo();

    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_VRF_TABLE_NAME), 0u);
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 1u);

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_FALSE(app_vxlan_vrf.get(map_key, values));
}

TEST_F(VrfMgrTest, NvoRemovalWaitsForAcceptedStateForAllVrfs)
{
    const string default_map_key = "tunnel0:evpn_map_5000_default";
    const string named_map_key = "tunnel0:evpn_map_6000_VrfTenant";

    /*
     * vxlanmgrd owns NVO acceptance and retains the APP_DB NVO while
     * dependent VXLAN maps still reference it.  The active CONFIG_DB delete
     * must remain pending until that accepted state disappears, and neither
     * the default nor a named VRF mapping may be withdrawn prematurely.
     */
    Table app_nvo(m_app_db.get(), APP_VXLAN_EVPN_NVO_TABLE_NAME);
    app_nvo.set("nvo0", {{"source_vtep", "tunnel0"}});

    addNvo("tunnel0");
    addDefaultVrf("5000");
    addVrf("VrfTenant", "6000");

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    ASSERT_TRUE(app_vxlan_vrf.get(default_map_key, values));
    values.clear();
    ASSERT_TRUE(app_vxlan_vrf.get(named_map_key, values));

    auto consumer = dynamic_cast<Consumer *>(
        m_vrf_mgr->getExecutor(CFG_VXLAN_EVPN_NVO_TABLE_NAME));
    ASSERT_NE(consumer, nullptr);
    const KeyOpFieldsValuesTuple delete_nvo = {
        "nvo0", DEL_COMMAND, vector<FieldValueTuple>{}};
    consumer->addToSync(delete_nvo);

    testing_db::resetOperationCounters();
    m_vrf_mgr->doTask();

    ASSERT_FALSE(consumer->m_toSync.empty());
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 0u);
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(default_map_key, values));
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(named_map_key, values));

    /* Once vxlanmgrd removes the accepted NVO, the pending delete completes. */
    app_nvo.del("nvo0");
    m_vrf_mgr->doTask();

    EXPECT_TRUE(consumer->m_toSync.empty());
    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 2u);
    values.clear();
    EXPECT_FALSE(app_vxlan_vrf.get(default_map_key, values));
    values.clear();
    EXPECT_FALSE(app_vxlan_vrf.get(named_map_key, values));
}

TEST_F(VrfMgrTest, InactiveNvoDeletionDoesNotWithdrawActiveNvoMappings)
{
    const string default_map_key = "tunnel0:evpn_map_5000_default";
    const string named_map_key = "tunnel0:evpn_map_6000_VrfTenant";

    addNvo("tunnel0");
    addDefaultVrf("5000");
    addVrf("VrfTenant", "6000");

    /*
     * vrfmgrd keeps the first NVO as the source of its VRF mappings. A later
     * DEL for another key must not tear down the active NVO's mappings.
     */
    process(CFG_VXLAN_EVPN_NVO_TABLE_NAME,
            "nvo1", SET_COMMAND, {{"source_vtep", "tunnel1"}});

    testing_db::resetOperationCounters();
    process(CFG_VXLAN_EVPN_NVO_TABLE_NAME, "nvo1", DEL_COMMAND, {});

    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 0u);
    EXPECT_EQ(m_vrf_mgr->m_evpnVxlanTunnel, "tunnel0");

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_TRUE(app_vxlan_vrf.get(default_map_key, values));
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(named_map_key, values));
}

TEST_F(VrfMgrTest, NumericVniSpellingIsCanonicalized)
{
    const string map_key = "tunnel0:evpn_map_5000_default";

    addNvo("tunnel0");
    addDefaultVrf("05000");

    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_TRUE(app_vxlan_vrf.get(map_key, values));

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    values.clear();
    ASSERT_TRUE(app_vrf.get("default", values));
    const auto app_vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(app_vni);
    EXPECT_EQ(app_vni.get(), "5000");
}

TEST_F(VrfMgrTest, VniOwnershipMoveWaitsForOldOwnerRelease)
{
    const string old_map_key = "tunnel0:evpn_map_5000_default";
    const string new_map_key = "tunnel0:evpn_map_5000_VrfANew";

    addNvo("tunnel0");
    addDefaultVrf("5000");

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.set("default", {{"vni", "0"}});
    config_vrf.set("VrfANew", {{"vni", "5000"}});

    auto consumer = dynamic_cast<Consumer *>(
        m_vrf_mgr->getExecutor(CFG_VRF_TABLE_NAME));
    ASSERT_NE(consumer, nullptr);

    // Consumer keys are ordered, so the new owner is examined before the old
    // owner's removal.  The new SET must remain pending rather than being
    // consumed as a permanent duplicate.
    consumer->addToSync({
        {"VrfANew", SET_COMMAND, {{"vni", "5000"}}},
        {"default", SET_COMMAND, {{"vni", "0"}}},
    });
    m_vrf_mgr->doTask();

    ASSERT_EQ(consumer->m_toSync.size(), 1u);
    EXPECT_NE(consumer->m_toSync.find("VrfANew"),
              consumer->m_toSync.end());

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_FALSE(app_vxlan_vrf.get(old_map_key, values));
    values.clear();
    EXPECT_FALSE(app_vxlan_vrf.get(new_map_key, values));
    values.clear();
    EXPECT_FALSE(app_vrf.get("VrfANew", values));

    m_vrf_mgr->doTask();

    EXPECT_TRUE(consumer->m_toSync.empty());
    values.clear();
    ASSERT_TRUE(app_vrf.get("VrfANew", values));
    const auto app_vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(app_vni);
    EXPECT_EQ(app_vni.get(), "5000");
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(new_map_key, values));
}

TEST_F(VrfMgrTest, VniOwnershipConflictWarningIsLoggedOncePerWaitingEpisode)
{
    const string warning =
        "VNI 5000 for VRF VrfPending is currently owned by VRF default; "
        "waiting for ownership release";
    auto countWarnings = [&warning](const string& output) {
        size_t count = 0;
        for (size_t pos = output.find(warning);
             pos != string::npos;
             pos = output.find(warning, pos + 1))
        {
            ++count;
        }
        return count;
    };

    addDefaultVrf("5000");

    auto consumer = dynamic_cast<Consumer *>(
        m_vrf_mgr->getExecutor(CFG_VRF_TABLE_NAME));
    ASSERT_NE(consumer, nullptr);

    swss::Logger::swssOutputNotify("vrfmgrd", "STDERR");
    testing::internal::CaptureStderr();

    consumer->addToSync(KeyOpFieldsValuesTuple{
        "VrfPending", SET_COMMAND, {{"vni", "5000"}}});
    m_vrf_mgr->doTask();
    m_vrf_mgr->doTask();
    m_vrf_mgr->doTask();

    const string output = testing::internal::GetCapturedStderr();
    EXPECT_EQ(countWarnings(output), 1u);
    EXPECT_EQ(consumer->m_toSync.size(), 1u);

    // Release the VNI and allow the pending request to converge. This must
    // clear the reporting state so a later, distinct wait is visible again.
    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.set("default", {{"vni", "0"}});
    consumer->addToSync({"default", SET_COMMAND, {{"vni", "0"}}});
    m_vrf_mgr->doTask();
    m_vrf_mgr->doTask();
    EXPECT_TRUE(consumer->m_toSync.empty());

    config_vrf.set("VrfPending", {{"vni", "0"}});
    process(CFG_VRF_TABLE_NAME, "VrfPending", SET_COMMAND, {{"vni", "0"}});
    addDefaultVrf("5000");

    testing::internal::CaptureStderr();
    consumer->addToSync({
        "VrfPending", SET_COMMAND, {{"vni", "5000"}}});
    m_vrf_mgr->doTask();
    const string next_output = testing::internal::GetCapturedStderr();
    EXPECT_EQ(countWarnings(next_output), 1u);
    EXPECT_EQ(consumer->m_toSync.size(), 1u);

    swss::Logger::swssOutputNotify("vrfmgrd", "SYSLOG");
}

TEST_F(VrfMgrTest, CoalescedDefaultVrfVniReplacementRemovesOldMappingBeforeAdd)
{
    const string old_map_key = "tunnel0:evpn_map_6000_default";
    const string new_map_key = "tunnel0:evpn_map_5000_default";

    addNvo("tunnel0");
    addDefaultVrf("6000");

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.set("default", {{"vni", "5000"}});

    testing_db::resetOperationCounters();
    process(CFG_VRF_TABLE_NAME, "default", SET_COMMAND, {{"vni", "5000"}});

    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 1u);
    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_VRF_TABLE_NAME), 1u);

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_FALSE(app_vxlan_vrf.get(old_map_key, values));
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(new_map_key, values));
    values.clear();
    ASSERT_TRUE(app_vrf.get("default", values));
    const auto app_vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(app_vni);
    EXPECT_EQ(app_vni.get(), "5000");
    EXPECT_EQ(m_vrf_mgr->getVRFmappedVNI("default"), 5000u);
}

TEST_F(VrfMgrTest, CoalescedNamedVrfVniReplacementRemovesOldMappingBeforeAdd)
{
    const string vrf_name = "VrfTenant";
    const string old_map_key = "tunnel0:evpn_map_6000_" + vrf_name;
    const string new_map_key = "tunnel0:evpn_map_5000_" + vrf_name;

    addNvo("tunnel0");
    addVrf(vrf_name, "6000");

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.set(vrf_name, {{"vni", "5000"}});

    testing_db::resetOperationCounters();
    process(CFG_VRF_TABLE_NAME, vrf_name, SET_COMMAND, {{"vni", "5000"}});

    EXPECT_EQ(testing_db::getProducerDelCount(APP_VXLAN_VRF_TABLE_NAME), 1u);
    EXPECT_EQ(testing_db::getProducerSetCount(APP_VXLAN_VRF_TABLE_NAME), 1u);

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_FALSE(app_vxlan_vrf.get(old_map_key, values));
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(new_map_key, values));
    values.clear();
    ASSERT_TRUE(app_vrf.get(vrf_name, values));
    const auto app_vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(app_vni);
    EXPECT_EQ(app_vni.get(), "5000");
    EXPECT_EQ(m_vrf_mgr->getVRFmappedVNI(vrf_name), 5000u);
}

TEST_F(VrfMgrTest, DefaultVrfReaddSupersedesPendingDelete)
{
    const string old_map_key = "tunnel0:evpn_map_6000_default";
    const string new_map_key = "tunnel0:evpn_map_5000_default";

    addNvo("tunnel0");
    addDefaultVrf("6000");

    Table state_vrf_object(m_state_db.get(), STATE_VRF_OBJECT_TABLE_NAME);
    state_vrf_object.set("default", {{"state", "ok"}});

    Table config_vrf(m_config_db.get(), CFG_VRF_TABLE_NAME);
    config_vrf.del("default");

    auto consumer = dynamic_cast<Consumer *>(
        m_vrf_mgr->getExecutor(CFG_VRF_TABLE_NAME));
    ASSERT_NE(consumer, nullptr);
    consumer->addToSync(KeyOpFieldsValuesTuple{"default", DEL_COMMAND, {}});
    m_vrf_mgr->doTask();

    ASSERT_EQ(consumer->m_toSync.size(), 1u);
    EXPECT_EQ(kfvOp(consumer->m_toSync.begin()->second), DEL_COMMAND);

    Table app_vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
    Table app_vxlan_vrf(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
    vector<FieldValueTuple> values;
    EXPECT_FALSE(app_vrf.get("default", values));
    values.clear();
    EXPECT_FALSE(app_vxlan_vrf.get(old_map_key, values));

    config_vrf.set("default", {{"vni", "5000"}});
    consumer->addToSync(KeyOpFieldsValuesTuple{
        "default", SET_COMMAND, {{"vni", "5000"}}});
    m_vrf_mgr->doTask();
    m_vrf_mgr->doTask();

    EXPECT_TRUE(consumer->m_toSync.empty());
    values.clear();
    ASSERT_TRUE(app_vrf.get("default", values));
    const auto app_vni = fvsGetValue(values, "vni", true);
    ASSERT_TRUE(app_vni);
    EXPECT_EQ(app_vni.get(), "5000");
    values.clear();
    EXPECT_TRUE(app_vxlan_vrf.get(new_map_key, values));
    EXPECT_EQ(m_vrf_mgr->getVRFmappedVNI("default"), 5000u);
}

/* "ip <family> rule show table local" output per family; every command is recorded. */
string g_localRules4;
string g_localRules6;
vector<string> g_ruleCommands;

int localRuleCallback(const string &cmd, string &stdout)
{
    g_ruleCommands.push_back(cmd);
    stdout.clear();
    if (cmd == "/sbin/ip -4 rule show table local")
    {
        stdout = g_localRules4;
    }
    else if (cmd == "/sbin/ip -6 rule show table local")
    {
        stdout = g_localRules6;
    }
    return 0;
}

class VrfMgrLocalRuleTest : public VrfMgrTest
{
  protected:
    vector<string> constructWithLocalRules(const string &rules4, const string &rules6)
    {
        g_localRules4 = rules4;
        g_localRules6 = rules6;
        g_ruleCommands.clear();
        callback = localRuleCallback;
        vector<string> tables = {CFG_VRF_TABLE_NAME};
        TestableVrfMgr vrf_mgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), tables);
        callback = nullptr;

        vector<string> rule_cmds;
        for (const auto &cmd : g_ruleCommands)
        {
            if (cmd.find(" rule ") != string::npos)
            {
                rule_cmds.push_back(cmd);
            }
        }
        return rule_cmds;
    }

    void TearDown() override
    {
        callback = nullptr;
    }
};

TEST_F(VrfMgrLocalRuleTest, MovesKernelDefaultLocalRule)
{
    auto cmds = constructWithLocalRules("0:\tfrom all lookup local\n", "0:\tfrom all lookup local\n");

    vector<string> expected = {
        "/sbin/ip -4 rule show table local",
        "/sbin/ip -4 rule add pref 1001 table local",
        "/sbin/ip -4 rule del pref 0 table local",
        "/sbin/ip -6 rule show table local",
        "/sbin/ip -6 rule add pref 1001 table local",
        "/sbin/ip -6 rule del pref 0 table local",
    };
    EXPECT_EQ(cmds, expected);
}

TEST_F(VrfMgrLocalRuleTest, MovesLocalRuleLeftByIfupdown2)
{
    // Booted with the mgmt VRF: ifupdown2 moved the rule to 32765, next to the mgmt source rule.
    auto cmds = constructWithLocalRules(
        "32765:\tfrom all lookup local\n",
        "32765:\tfrom all lookup local\n");

    vector<string> expected = {
        "/sbin/ip -4 rule show table local",
        "/sbin/ip -4 rule add pref 1001 table local",
        "/sbin/ip -4 rule del pref 32765 table local",
        "/sbin/ip -6 rule show table local",
        "/sbin/ip -6 rule add pref 1001 table local",
        "/sbin/ip -6 rule del pref 32765 table local",
    };
    EXPECT_EQ(cmds, expected);
}

TEST_F(VrfMgrLocalRuleTest, LeavesRuleAtLocalPref)
{
    auto cmds = constructWithLocalRules("1001:\tfrom all lookup local\n", "1001:\tfrom all lookup local\n");

    vector<string> expected = {
        "/sbin/ip -4 rule show table local",
        "/sbin/ip -6 rule show table local",
    };
    EXPECT_EQ(cmds, expected);
}

TEST_F(VrfMgrLocalRuleTest, HandlesEachFamilySeparately)
{
    auto cmds = constructWithLocalRules(
        "1001:\tfrom all lookup local\n",
        "32765:\tfrom all lookup local proto kernel\n");

    vector<string> expected = {
        "/sbin/ip -4 rule show table local",
        "/sbin/ip -6 rule show table local",
        "/sbin/ip -6 rule add pref 1001 table local",
        "/sbin/ip -6 rule del pref 32765 table local",
    };
    EXPECT_EQ(cmds, expected);
}

TEST_F(VrfMgrLocalRuleTest, RemovesDuplicateAndIgnoresOtherLocalRules)
{
    // Only "from all" rules count; a rule with another selector is not the local table rule.
    auto cmds = constructWithLocalRules(
        "1001:\tfrom all lookup local\n32765:\tfrom all lookup local\n32766:\tfrom 10.0.0.1 lookup local\n",
        "1001:\tfrom all lookup local\n");

    vector<string> expected = {
        "/sbin/ip -4 rule show table local",
        "/sbin/ip -4 rule del pref 32765 table local",
        "/sbin/ip -6 rule show table local",
    };
    EXPECT_EQ(cmds, expected);
}

TEST_F(VrfMgrLocalRuleTest, AddsMissingLocalRule)
{
    auto cmds = constructWithLocalRules("", "1001:\tfrom all lookup local\n");

    vector<string> expected = {
        "/sbin/ip -4 rule show table local",
        "/sbin/ip -4 rule add pref 1001 table local",
        "/sbin/ip -6 rule show table local",
    };
    EXPECT_EQ(cmds, expected);
}

} // namespace vrfmgr_ut
