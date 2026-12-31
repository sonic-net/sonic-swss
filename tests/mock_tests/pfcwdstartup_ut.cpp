#include "mock_orch_test.h"
#include "mock_sai_capability_wrap.h"

#define protected public
#include "orchdaemon.h"
#undef protected

#include <cstdlib>
#include <fstream>
#include <unistd.h>

namespace pfcwd_startup_test
{
    class PfcWdStartupTest : public mock_orch_test::MockOrchTest
    {
    protected:
        using SoftwareOrch = PfcWdSwOrch<PfcWdZeroBufferHandler, PfcWdLossyHandler>;

        char profilePath[32] = "/tmp/pfcwd-startup-XXXXXX";
        unique_ptr<OrchDaemon> daemon;
        unique_ptr<Table> state;
        vector<string> tables{CFG_PFC_WD_TABLE_NAME};
        unsigned int capabilityQueries = 0;

        void SetUp() override
        {
            MockOrchTest::SetUp();
            state = std::make_unique<Table>(m_state_db.get(), PFC_WD_STATE_TABLE);
            state->del(PFC_WD_STATE_KEY);
            daemon = std::make_unique<OrchDaemon>(m_app_db.get(), m_config_db.get(),
                    m_state_db.get(), m_chassis_app_db.get(), nullptr);
            const int fd = mkstemp(profilePath);
            ASSERT_NE(-1, fd);
            ASSERT_EQ(0, close(fd));
        }

        void TearDown() override
        {
            daemon.reset();
            state->del(PFC_WD_STATE_KEY);
            unlink(profilePath);
            MockOrchTest::TearDown();
        }

        void startMellanox(const string& profile, bool setSupported = true,
                   sai_status_t queryStatus = SAI_STATUS_SUCCESS)
        {
            ofstream file(profilePath);
            file << profile;
            file.close();
            ASSERT_TRUE(file.good());

            sai_cap_ut::AttrCapabilityOverrideGuard guard([&](sai_object_type_t type, sai_attr_id_t attr,
                    sai_attr_capability_t* capability, sai_status_t* status) {
                const bool queueDldr = type == SAI_OBJECT_TYPE_QUEUE && attr == SAI_QUEUE_ATTR_ENABLE_PFC_DLDR;
                const bool switchRecovery = type == SAI_OBJECT_TYPE_SWITCH &&
                        (attr == SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL || attr == SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL ||
                         attr == SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION || attr == SAI_SWITCH_ATTR_QUEUE_PFC_DEADLOCK_NOTIFY);
                if (!queueDldr && !switchRecovery)
                {
                    return false;
                }
                ++capabilityQueries;
                capability->set_implemented = setSupported;
                *status = queryStatus;
                return true;
            });
            daemon->initMellanoxPfcWd(tables, profilePath);
        }

        void expectState(const string& field, const string& expected)
        {
            string value;
            ASSERT_TRUE(state->hget(PFC_WD_STATE_KEY, field, value)) << field;
            EXPECT_EQ(expected, value) << field;
        }
    };

    TEST_F(PfcWdStartupTest, NoOffloadKeyStartsSoftwareWithoutQueryingDldr)
    {
        state->hset(PFC_WD_STATE_KEY, "HW_CAPABLE", "GLOBAL");
        state->hset(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, "HARDWARE");
        startMellanox("SAI_KEY_IS_SIMX=1\n");
        EXPECT_EQ(0u, capabilityQueries);
        ASSERT_EQ(1u, daemon->m_orchList.size());
        EXPECT_NE(nullptr, dynamic_cast<SoftwareOrch*>(daemon->m_orchList.front()));
        EXPECT_FALSE(gPortsOrch->pfcRxChanges.hasSubscribers());
        expectState("HW_CAPABLE", "NONE");
        expectState(PFC_WD_RECOVERY_MECHANISM, "SOFTWARE");
    }

    TEST_F(PfcWdStartupTest, OffloadKeyAndGlobalSupportStartHardware)
    {
        startMellanox("SONIC_PFC_WD_FW_OFFLOAD=1\n");
        EXPECT_EQ(5u, capabilityQueries);
        ASSERT_EQ(1u, daemon->m_orchList.size());
        EXPECT_NE(nullptr, dynamic_cast<PfcWdHwOrch*>(daemon->m_orchList.front()));
        expectState("HW_CAPABLE", "GLOBAL");
        expectState(PFC_WD_RECOVERY_MECHANISM, "HARDWARE");
    }

    TEST_F(PfcWdStartupTest, UnsupportedGlobalCapabilityLeavesWatchdogUnavailable)
    {
        startMellanox("SONIC_PFC_WD_FW_OFFLOAD=1\n", false);
        EXPECT_EQ(1u, capabilityQueries);
        EXPECT_TRUE(daemon->m_orchList.empty());
        expectState("HW_CAPABLE", "UNAVAILABLE");
        string value;
        EXPECT_FALSE(state->hget(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, value));
    }

    TEST_F(PfcWdStartupTest, FailedGlobalQueryPreservesPreviousRecoveryMechanism)
    {
        state->hset(PFC_WD_STATE_KEY, "HW_CAPABLE", "GLOBAL");
        state->hset(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, "HARDWARE");
        startMellanox("SONIC_PFC_WD_FW_OFFLOAD=1\n", true, SAI_STATUS_FAILURE);
        EXPECT_EQ(1u, capabilityQueries);
        EXPECT_TRUE(daemon->m_orchList.empty());
        expectState("HW_CAPABLE", "UNAVAILABLE");
        expectState(PFC_WD_RECOVERY_MECHANISM, "HARDWARE");
    }

    TEST_F(PfcWdStartupTest, FailedNotificationRegistrationSkipsReplayUntilNextStartup)
    {
        Table cfg(m_config_db.get(), CFG_PFC_WD_TABLE_NAME);
        cfg.set("GLOBAL", {{"detection_time", "200"}, {"restoration_time", "400"}});
        cfg.set("Ethernet0", {{"action", "drop"}});
        state->hset(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, PFC_WD_RECOVERY_HARDWARE);
        state->hset(PFC_WD_STATE_KEY, "HW_CAPABLE", "GLOBAL");
        DBConnector countersDb("COUNTERS_DB", 0);
        Table counters(&countersDb, COUNTERS_TABLE);
        const string field = "PFC_WD_QUEUE_STATS_DEADLOCK_DETECTED";
        counters.hset("retained-queue", field, "3");

        static unsigned int registrations;
        static unsigned int queueEnables;
        registrations = queueEnables = 0;
        auto savedSwitch = sai_switch_api;
        auto savedQueue = sai_queue_api;
        auto switchApi = *savedSwitch;
        auto queueApi = *savedQueue;
        switchApi.set_switch_attribute = [](sai_object_id_t, const sai_attribute_t* attr) -> sai_status_t {
            EXPECT_EQ(SAI_SWITCH_ATTR_QUEUE_PFC_DEADLOCK_NOTIFY, attr->id);
            EXPECT_NE(nullptr, attr->value.ptr);
            return ++registrations == 1 ? SAI_STATUS_FAILURE : SAI_STATUS_SUCCESS;
        };
        queueApi.set_queue_attribute = [](sai_object_id_t, const sai_attribute_t* attr) -> sai_status_t {
            if (attr->id == SAI_QUEUE_ATTR_ENABLE_PFC_DLDR && attr->value.booldata)
                ++queueEnables;
            return SAI_STATUS_SUCCESS;
        };
        sai_switch_api = &switchApi;
        sai_queue_api = &queueApi;
        startMellanox("SONIC_PFC_WD_FW_OFFLOAD=1\n");
        EXPECT_EQ(5u, capabilityQueries);
        EXPECT_EQ(1u, registrations);
        EXPECT_TRUE(daemon->m_orchList.empty());
        EXPECT_EQ(0u, queueEnables);
        expectState("HW_CAPABLE", "UNAVAILABLE");
        expectState(PFC_WD_RECOVERY_MECHANISM, PFC_WD_RECOVERY_HARDWARE);
        string value;
        EXPECT_TRUE(counters.hget("retained-queue", field, value));
        EXPECT_EQ("3", value);

        startMellanox("SONIC_PFC_WD_FW_OFFLOAD=1\n");
        sai_switch_api = savedSwitch;
        sai_queue_api = savedQueue;
        cfg.del("GLOBAL");
        cfg.del("Ethernet0");
        counters.del("retained-queue");
        EXPECT_EQ(2u, registrations);
        expectState("HW_CAPABLE", "GLOBAL");
        ASSERT_EQ(1u, daemon->m_orchList.size());
        auto orch = dynamic_cast<PfcWdHwOrch*>(daemon->m_orchList.front());
        ASSERT_NE(nullptr, orch);
        auto consumer = orch->getConsumerBase(CFG_PFC_WD_TABLE_NAME);
        ASSERT_NE(nullptr, consumer);
        EXPECT_EQ(1u, consumer->m_toSync.count("GLOBAL"));
        EXPECT_EQ(1u, consumer->m_toSync.count("Ethernet0"));
    }

    TEST_F(PfcWdStartupTest, VsSoftwareStartupDoesNotPublishHwCapability)
    {
        sai_cap_ut::AttrCapabilityOverrideGuard guard([](sai_object_type_t type, sai_attr_id_t attr,
                sai_attr_capability_t*, sai_status_t*) {
            EXPECT_FALSE(type == SAI_OBJECT_TYPE_QUEUE && attr == SAI_QUEUE_ATTR_ENABLE_PFC_DLDR);
            return false;
        });
        daemon->initSwPfcWd(tables);
        EXPECT_FALSE(gPortsOrch->pfcRxChanges.hasSubscribers());
        ASSERT_EQ(1u, daemon->m_orchList.size());
        EXPECT_NE(nullptr, dynamic_cast<SoftwareOrch*>(daemon->m_orchList.front()));
        string value;
        EXPECT_FALSE(state->hget(PFC_WD_STATE_KEY, "HW_CAPABLE", value));
        expectState(PFC_WD_RECOVERY_MECHANISM, PFC_WD_RECOVERY_SOFTWARE);
    }
}
