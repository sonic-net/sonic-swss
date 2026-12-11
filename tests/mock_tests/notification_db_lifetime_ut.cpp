#include "mock_orch_test.h"
#include "bfdorch.h"
#include "twamporch.h"
#include "icmporch.h"
#include "dash/dashhaorch.h"
#include "dash/dashhafloworch.h"

#include <dirent.h>
#include <memory>
#include <string>

namespace
{
    using namespace swss;

    int countOpenFds()
    {
        std::unique_ptr<DIR, int (*)(DIR *)> directory(
            opendir("/proc/self/fd"), closedir);
        if (!directory)
        {
            return -1;
        }

        int count = 0;
        while (const auto *entry = readdir(directory.get()))
        {
            const std::string name(entry->d_name);
            if (name != "." && name != "..")
            {
                ++count;
            }
        }
        return count;
    }

    template<typename Factory>
    void expectNotificationDatabaseReleased(Factory create, const std::string &executorName)
    {
        // Initialize any process-wide caches before measuring repeated lifetimes.
        {
            auto orch = create();
            ASSERT_NE(orch->getExecutor(executorName), nullptr);
        }

        const int before = countOpenFds();
        ASSERT_GE(before, 0);
        for (int iteration = 0; iteration < 5; ++iteration)
        {
            auto orch = create();
            ASSERT_NE(orch->getExecutor(executorName), nullptr);
        }
        EXPECT_EQ(countOpenFds(), before);
    }

    class ScopedSwitchGetAttribute
    {
    public:
        explicit ScopedSwitchGetAttribute(sai_get_switch_attribute_fn getAttribute)
            : m_original(sai_switch_api), m_api(*sai_switch_api)
        {
            m_api.get_switch_attribute = getAttribute;
            sai_switch_api = &m_api;
        }

        ~ScopedSwitchGetAttribute()
        {
            sai_switch_api = m_original;
        }

    private:
        sai_switch_api_t *m_original;
        sai_switch_api_t m_api;
    };

    class NotificationDatabaseLifetimeTest : public mock_orch_test::MockOrchTest
    {
    };

    TEST_F(NotificationDatabaseLifetimeTest, BfdReleasesNotificationDatabase)
    {
        expectNotificationDatabaseReleased([&] {
            return std::make_unique<BfdOrch>(
                m_app_db.get(), APP_BFD_SESSION_TABLE_NAME,
                TableConnector(m_state_db.get(), STATE_BFD_SESSION_TABLE_NAME));
        }, "BFD_STATE_NOTIFICATIONS");
    }

    TEST_F(NotificationDatabaseLifetimeTest, TwampReleasesNotificationDatabase)
    {
        ScopedSwitchGetAttribute override([](sai_object_id_t, uint32_t count,
                                            sai_attribute_t *attributes) -> sai_status_t {
            if (count == 1 && attributes[0].id == SAI_SWITCH_ATTR_MAX_TWAMP_SESSION)
            {
                attributes[0].value.u32 = 128;
                return SAI_STATUS_SUCCESS;
            }
            return SAI_STATUS_NOT_SUPPORTED;
        });

        expectNotificationDatabaseReleased([&] {
            return std::make_unique<TwampOrch>(
                TableConnector(m_config_db.get(), CFG_TWAMP_SESSION_TABLE_NAME),
                TableConnector(m_state_db.get(), STATE_TWAMP_SESSION_TABLE_NAME),
                gSwitchOrch, gPortsOrch, gVrfOrch);
        }, "TWAMP_NOTIFICATIONS");
    }

    TEST_F(NotificationDatabaseLifetimeTest, IcmpReleasesNotificationDatabase)
    {
        gSwitchOrch->set_switch_capability({{"ICMP_OFFLOAD_CAPABLE", "true"}});
        expectNotificationDatabaseReleased([&] {
            return std::make_unique<IcmpOrch>(
                m_app_db.get(), APP_ICMP_ECHO_SESSION_TABLE_NAME,
                TableConnector(m_state_db.get(), STATE_ICMP_ECHO_SESSION_TABLE_NAME));
        }, "ICMP_STATE_NOTIFICATIONS");
    }

    TEST_F(NotificationDatabaseLifetimeTest, DashHaReleasesNotificationDatabase)
    {
        const std::vector<std::string> tables = {
            APP_DASH_HA_SET_TABLE_NAME, APP_DASH_HA_SCOPE_TABLE_NAME};
        expectNotificationDatabaseReleased([&] {
            return std::make_unique<DashHaOrch>(
                m_dpu_app_db.get(), tables, m_DashOrch, nullptr,
                m_dpu_app_state_db.get(), nullptr);
        }, "HA_SET_NOTIFICATIONS");
        m_DashOrch->setDashHaOrch(nullptr);
    }

    TEST_F(NotificationDatabaseLifetimeTest, DashHaFlowReleasesNotificationDatabase)
    {
        const std::vector<std::string> tables = {
            APP_DASH_FLOW_SYNC_SESSION_TABLE_NAME, APP_DASH_FLOW_DUMP_FILTER_TABLE_NAME};
        expectNotificationDatabaseReleased([&] {
            return std::make_unique<DashHaFlowOrch>(
                m_dpu_app_db.get(), tables, m_dpu_app_state_db.get(), nullptr);
        }, SAI_SWITCH_NOTIFICATION_NAME_FLOW_BULK_GET_SESSION_EVENT);
    }

    TEST_F(NotificationDatabaseLifetimeTest, UnsupportedIcmpOffloadReleasesResources)
    {
        gSwitchOrch->set_switch_capability({{"ICMP_OFFLOAD_CAPABLE", "false"}});
        const int before = countOpenFds();
        ASSERT_GE(before, 0);
        for (int iteration = 0; iteration < 5; ++iteration)
        {
            IcmpOrch orch(m_app_db.get(), APP_ICMP_ECHO_SESSION_TABLE_NAME,
                TableConnector(m_state_db.get(), STATE_ICMP_ECHO_SESSION_TABLE_NAME));
            EXPECT_EQ(orch.getExecutor("ICMP_STATE_NOTIFICATIONS"), nullptr);
        }
        EXPECT_EQ(countOpenFds(), before);
    }

    TEST_F(NotificationDatabaseLifetimeTest, UnsupportedTwampReleasesResources)
    {
        ScopedSwitchGetAttribute override([](sai_object_id_t, uint32_t,
                                            sai_attribute_t *) -> sai_status_t {
            return SAI_STATUS_NOT_SUPPORTED;
        });
        const int before = countOpenFds();
        ASSERT_GE(before, 0);
        for (int iteration = 0; iteration < 5; ++iteration)
        {
            TwampOrch orch(
                TableConnector(m_config_db.get(), CFG_TWAMP_SESSION_TABLE_NAME),
                TableConnector(m_state_db.get(), STATE_TWAMP_SESSION_TABLE_NAME),
                gSwitchOrch, gPortsOrch, gVrfOrch);
            EXPECT_EQ(orch.getExecutor("TWAMP_NOTIFICATIONS"), nullptr);
        }
        EXPECT_EQ(countOpenFds(), before);
    }
}
