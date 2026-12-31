#define private public // make Directory::m_values available to clean it.
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#include "ut_helper.h"
#include "mock_orchagent_main.h"
#include "mock_table.h"
#include "mock_response_publisher.h"
#include "switchorch.h"

#include <algorithm>
#include <tuple>
#include <sys/timerfd.h>

extern void on_switch_asic_sdk_health_event(sai_object_id_t switch_id,
                                            sai_switch_asic_sdk_health_severity_t severity,
                                            sai_timespec_t timestamp,
                                            sai_switch_asic_sdk_health_category_t category,
                                            sai_switch_health_data_t data,
                                            const sai_u8_list_t description);

namespace switchorch_test
{
    using namespace std;

    sai_switch_api_t ut_sai_switch_api;
    sai_switch_api_t *pold_sai_switch_api;

    shared_ptr<swss::DBConnector> m_app_db;
    shared_ptr<swss::DBConnector> m_config_db;
    shared_ptr<swss::DBConnector> m_state_db;

    sai_switch_attr_t _ut_stub_asic_sdk_health_event_attribute_to_check;
    bool _ut_stub_asic_sdk_health_event_check_all;
    uint32_t _ut_stub_asic_sdk_health_event_call_count;
    map<sai_switch_attr_t, set<sai_switch_asic_sdk_health_category_t>> _ut_stub_asic_sdk_health_event_category_sets;
    set<sai_switch_asic_sdk_health_category_t> _ut_stub_asic_sdk_health_event_passed_categories;

    bool _ut_reg_event_unsupported;

    bool _ut_create_switch_tunnel_called;
    bool _ut_create_switch_tunnel_has_security_attr;

    sai_status_t _ut_stub_create_switch_tunnel(
        _Out_ sai_object_id_t *switch_tunnel_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
    {
        *switch_tunnel_id = 0x5678;
        _ut_create_switch_tunnel_called = true;
        _ut_create_switch_tunnel_has_security_attr = false;
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT_SECURITY)
            {
                _ut_create_switch_tunnel_has_security_attr = true;
            }
        }
        return SAI_STATUS_SUCCESS;
    }

    // Last value set for each VxLAN switch attribute, and the vendor default the
    // get stub reports for SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC.
    map<sai_attr_id_t, sai_attribute_t> _ut_vxlan_switch_attrs_set;
    // Number of sets of each VxLAN switch attribute, and an attribute whose next
    // set fails once with a retryable status (-1 for none).
    map<sai_attr_id_t, int> _ut_vxlan_switch_attr_set_count;
    int _ut_vxlan_switch_attr_fail_once;
    bool _ut_vxlan_router_mac_get_fails;
    const swss::MacAddress _ut_vxlan_router_mac_default("00:aa:bb:cc:dd:ee");
    sai_object_id_t _ut_removed_switch_tunnel;
    int _ut_remove_switch_tunnel_count;

    struct TemperatureSensorReadings
    {
        vector<int32_t> temperatures;
        int32_t maximum = 0;
        int32_t average = 0;
        map<sai_attr_id_t, sai_status_t> statuses;
        map<sai_attr_id_t, size_t> calls;
        vector<uint32_t> listBufferSizes;
    };

    map<sai_object_id_t, TemperatureSensorReadings> _ut_temperature_sensors;

    sai_status_t _ut_stub_remove_switch_tunnel(_In_ sai_object_id_t switch_tunnel_id)
    {
        _ut_removed_switch_tunnel = switch_tunnel_id;
        _ut_remove_switch_tunnel_count++;
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_stub_set_switch_tunnel_attribute(
        _In_ sai_object_id_t switch_tunnel_id,
        _In_ const sai_attribute_t *attr)
    {
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_stub_sai_set_switch_attribute(
        _In_ sai_object_id_t switch_id,
        _In_ const sai_attribute_t *attr)
    {
        switch (attr[0].id)
        {
        case SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT:
        case SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC:
            _ut_vxlan_switch_attr_set_count[attr[0].id]++;
            if (_ut_vxlan_switch_attr_fail_once == static_cast<int>(attr[0].id))
            {
                _ut_vxlan_switch_attr_fail_once = -1;
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }
            _ut_vxlan_switch_attrs_set[attr[0].id] = attr[0];
            return SAI_STATUS_SUCCESS;
        case SAI_SWITCH_ATTR_SWITCH_ASIC_SDK_HEALTH_EVENT_NOTIFY:
            if (_ut_reg_event_unsupported)
            {
                return SAI_STATUS_NOT_IMPLEMENTED;
            }
            break;
        case SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY:
        case SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY:
        case SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY:
            if (_ut_stub_asic_sdk_health_event_check_all)
            {
                _ut_stub_asic_sdk_health_event_call_count++;
                auto *passed_category_list = reinterpret_cast<sai_switch_asic_sdk_health_category_t*>(attr[0].value.s32list.list);
                _ut_stub_asic_sdk_health_event_category_sets[(sai_switch_attr_t)attr[0].id] = set<sai_switch_asic_sdk_health_category_t>(passed_category_list, passed_category_list + attr[0].value.s32list.count);
            }
            return SAI_STATUS_SUCCESS;
        default:
            break;
        }
        return pold_sai_switch_api->set_switch_attribute(switch_id, attr);
    }

    sai_status_t _ut_stub_sai_get_switch_attribute(
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _Inout_ sai_attribute_t *attr_list)
    {
        if (attr_count == 1 && !_ut_temperature_sensors.empty())
        {
            auto &attr = attr_list[0];
            if (attr.id == SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS ||
                attr.id == SAI_SWITCH_ATTR_TEMP_LIST ||
                attr.id == SAI_SWITCH_ATTR_MAX_TEMP ||
                attr.id == SAI_SWITCH_ATTR_AVERAGE_TEMP)
            {
                auto it = _ut_temperature_sensors.find(switch_id);
                if (it == _ut_temperature_sensors.end())
                {
                    ADD_FAILURE() << "Temperature query for unexpected switch " << switch_id;
                    return SAI_STATUS_INVALID_OBJECT_ID;
                }

                auto &readings = it->second;
                readings.calls[attr.id]++;
                auto status = readings.statuses.find(attr.id);
                if (status != readings.statuses.end() && status->second != SAI_STATUS_SUCCESS)
                {
                    return status->second;
                }

                switch (attr.id)
                {
                case SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS:
                    attr.value.u8 = static_cast<uint8_t>(readings.temperatures.size());
                    break;
                case SAI_SWITCH_ATTR_TEMP_LIST:
                    readings.listBufferSizes.push_back(attr.value.s32list.count);
                    if (attr.value.s32list.count < readings.temperatures.size())
                    {
                        attr.value.s32list.count = static_cast<uint32_t>(readings.temperatures.size());
                        return SAI_STATUS_BUFFER_OVERFLOW;
                    }
                    copy(readings.temperatures.begin(), readings.temperatures.end(), attr.value.s32list.list);
                    attr.value.s32list.count = static_cast<uint32_t>(readings.temperatures.size());
                    break;
                case SAI_SWITCH_ATTR_MAX_TEMP:
                    attr.value.s32 = readings.maximum;
                    break;
                case SAI_SWITCH_ATTR_AVERAGE_TEMP:
                    attr.value.s32 = readings.average;
                    break;
                }
                return SAI_STATUS_SUCCESS;
            }
        }

        if (attr_count == 1 && attr_list[0].id == SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC)
        {
            if (_ut_vxlan_router_mac_get_fails)
            {
                return SAI_STATUS_NOT_SUPPORTED;
            }
            memcpy(attr_list[0].value.mac, _ut_vxlan_router_mac_default.getMac(), sizeof(sai_mac_t));
            return SAI_STATUS_SUCCESS;
        }
        return pold_sai_switch_api->get_switch_attribute(switch_id, attr_count, attr_list);
    }

    void _hook_sai_apis()
    {
        ut_sai_switch_api = *sai_switch_api;
        pold_sai_switch_api = sai_switch_api;
        ut_sai_switch_api.set_switch_attribute = _ut_stub_sai_set_switch_attribute;
        ut_sai_switch_api.create_switch_tunnel = _ut_stub_create_switch_tunnel;
        ut_sai_switch_api.set_switch_tunnel_attribute = _ut_stub_set_switch_tunnel_attribute;
        ut_sai_switch_api.remove_switch_tunnel = _ut_stub_remove_switch_tunnel;
        ut_sai_switch_api.get_switch_attribute = _ut_stub_sai_get_switch_attribute;
        sai_switch_api = &ut_sai_switch_api;
    }

    void _unhook_sai_apis()
    {
        sai_switch_api = pold_sai_switch_api;
    }

    struct SwitchOrchTest : public ::testing::Test
    {
        SwitchOrchTest()
        {
        }

        void SetUp() override
        {
            // Init switch and create dependencies
            m_app_db = make_shared<swss::DBConnector>("APPL_DB", 0);
            m_config_db = make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);

            _ut_reg_event_unsupported = false;
            _ut_create_switch_tunnel_called = false;
            _ut_create_switch_tunnel_has_security_attr = false;
            _ut_vxlan_switch_attrs_set.clear();
            _ut_vxlan_switch_attr_set_count.clear();
            _ut_vxlan_switch_attr_fail_once = -1;
            _ut_vxlan_router_mac_get_fails = false;
            _ut_removed_switch_tunnel = SAI_NULL_OBJECT_ID;
            _ut_remove_switch_tunnel_count = 0;

            map<string, string> profile = {
                { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
            };

            ut_helper::initSaiApi(profile);

            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            auto status = sai_switch_api->create_switch(&gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);
        }

        void initSwitchOrch()
        {
            TableConnector stateDbSwitchTable(m_state_db.get(), "SWITCH_CAPABILITY");
            TableConnector conf_asic_sensors(m_config_db.get(), CFG_ASIC_SENSORS_TABLE_NAME);
            TableConnector conf_gearbox_sensors(m_config_db.get(), CFG_GEARBOX_SENSORS_TABLE_NAME);
            TableConnector app_switch_table(m_app_db.get(),  APP_SWITCH_TABLE_NAME);
            TableConnector conf_suppress_asic_sdk_health_categories(m_config_db.get(), CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME);

            vector<TableConnector> switch_tables = {
                conf_asic_sensors,
                conf_gearbox_sensors,
                conf_suppress_asic_sdk_health_categories,
                app_switch_table
            };

            ASSERT_EQ(gSwitchOrch, nullptr);
            gSwitchOrch = new SwitchOrch(m_app_db.get(), switch_tables, stateDbSwitchTable);
        }

        void checkAsicSdkHealthEvent(const sai_timespec_t &timestamp, const string &expected_key="")
        {
            initSwitchOrch();

            sai_switch_health_data_t data;
            memset(&data, 0, sizeof(data));
            data.data_type = SAI_HEALTH_DATA_TYPE_GENERAL;
            vector<uint8_t> data_from_sai({100, 101, 115, 99, 114, 105, 112, 116, 105, 245, 111, 110, 245, 10, 123, 125, 100, 100});
            sai_u8_list_t description;
            description.list = data_from_sai.data();
            description.count = (uint32_t)(data_from_sai.size() - 2);
            on_switch_asic_sdk_health_event(gSwitchId,
                                            SAI_SWITCH_ASIC_SDK_HEALTH_SEVERITY_FATAL,
                                            timestamp,
                                            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
                                            data,
                                            description);

            string key;
            if (expected_key.empty())
            {
                vector<string> keys;
                gSwitchOrch->m_asicSdkHealthEventTable->getKeys(keys);
                key = keys[0];
            }
            else
            {
                key = expected_key;
            }
            string value;
            gSwitchOrch->m_asicSdkHealthEventTable->hget(key, "category", value);
            ASSERT_EQ(value, "firmware");
            gSwitchOrch->m_asicSdkHealthEventTable->hget(key, "severity", value);
            ASSERT_EQ(value, "fatal");
            gSwitchOrch->m_asicSdkHealthEventTable->hget(key, "description", value);
            ASSERT_EQ(value, "description\n{}");
        }

        void TearDown() override
        {
            ::testing_db::reset();

            _ut_stub_asic_sdk_health_event_category_sets.clear();

            gDirectory.m_values.clear();

            delete gSwitchOrch;
            gSwitchOrch = nullptr;

            ut_helper::uninitSaiApi();
        }
    };

    constexpr sai_object_id_t phy1SwitchId = 0x2100000000000001;
    constexpr sai_object_id_t phy2SwitchId = 0x2100000000000002;
    const string asicSensorsTimer = "ASIC_SENSORS_POLL_TIMER";
    const string gearboxSensorsTimer = "GEARBOX_SENSORS_POLL_TIMER";

    struct SwitchOrchSensorsTest : public SwitchOrchTest
    {
        void setReadings(sai_object_id_t oid, const vector<int32_t> &temperatures,
                         int32_t maximum, int32_t average)
        {
            auto &readings = _ut_temperature_sensors[oid];
            readings.temperatures = temperatures;
            readings.maximum = maximum;
            readings.average = average;
        }

        void SetUp() override
        {
            SwitchOrchTest::SetUp();
            _ut_temperature_sensors.clear();
            setReadings(gSwitchId, {41, 43, 45}, 45, 43);
            setReadings(phy1SwitchId, {51, 53}, 53, 52);
            setReadings(phy2SwitchId, {61, 63, 65, 67}, 67, 64);
            _ut_temperature_sensors[phy1SwitchId].statuses[SAI_SWITCH_ATTR_MAX_TEMP] = SAI_STATUS_NOT_SUPPORTED;
            _ut_temperature_sensors[phy2SwitchId].statuses[SAI_SWITCH_ATTR_AVERAGE_TEMP] = SAI_STATUS_NOT_IMPLEMENTED;
            _hook_sai_apis();

            Table gearbox(m_app_db.get(), "_GEARBOX_TABLE");
            gearbox.set("phy:1", {{"phy_oid", sai_serialize_object_id(phy1SwitchId)}});
            gearbox.set("phy:2", {{"phy_oid", sai_serialize_object_id(phy2SwitchId)}});

            // Only top-level PHY rows with an OID are discoverable. These OIDs
            // deliberately do not exist in the SAI stub, so querying one fails.
            const vector<FieldValueTuple> ignoredOid = {{"phy_oid", "oid:0xdead"}};
            gearbox.set("phy:1:lanes:0", ignoredOid);
            gearbox.set("phy:2:ports:0", ignoredOid);
            gearbox.set("interface:Ethernet0", ignoredOid);
            gearbox.set("GearboxConfigDone", ignoredOid);
            gearbox.set("phy:3", {{"name", "not-initialized"}});
            gearbox.set("phy:4", {{"phy_oid", ""}});
        }

        void TearDown() override
        {
            _unhook_sai_apis();
            _ut_temperature_sensors.clear();
            SwitchOrchTest::TearDown();
        }

        void configurePoller(const string &table, const string &key,
                             const string &field, const string &value)
        {
            auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(table));
            ASSERT_NE(consumer, nullptr);
            consumer->addToSync({{key, SET_COMMAND, {{field, value}}}});
            static_cast<Orch *>(gSwitchOrch)->doTask();
            EXPECT_TRUE(consumer->m_toSync.empty());
        }

        void poll(const string &timerName)
        {
            auto executor = dynamic_cast<ExecutableTimer *>(gSwitchOrch->getExecutor(timerName));
            ASSERT_NE(executor, nullptr);
            executor->execute();
        }

        void expectTimerInterval(const string &timerName, time_t seconds)
        {
            auto executor = dynamic_cast<ExecutableTimer *>(gSwitchOrch->getExecutor(timerName));
            ASSERT_NE(executor, nullptr);
            itimerspec interval{};
            ASSERT_EQ(timerfd_gettime(executor->getSelectableTimer()->getFd(), &interval), 0);
            EXPECT_EQ(interval.it_interval.tv_sec, seconds);
            EXPECT_EQ(interval.it_interval.tv_nsec, 0);
            if (seconds == 0)
            {
                EXPECT_EQ(interval.it_value.tv_sec, 0);
                EXPECT_EQ(interval.it_value.tv_nsec, 0);
            }
            else
            {
                EXPECT_TRUE(interval.it_value.tv_sec != 0 || interval.it_value.tv_nsec != 0);
            }
        }

        void expectRow(const string &tableName, const string &key,
                       const map<string, string> &expected)
        {
            Table table(m_state_db.get(), tableName);
            vector<FieldValueTuple> fields;
            ASSERT_TRUE(table.get(key, fields)) << tableName << ":" << key;
            map<string, string> actual(fields.begin(), fields.end());
            EXPECT_EQ(actual, expected) << tableName << ":" << key;
        }

        void enablePollers()
        {
            configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_STATUS, "admin_status", "enable");
            configurePoller(CFG_GEARBOX_SENSORS_TABLE_NAME, GEARBOX_SENSORS_POLLER_STATUS, "admin_status", "enable");
        }
    };

    TEST_F(SwitchOrchSensorsTest, DiscoversPhysAndPreservesAsicTemperatureOutput)
    {
        initSwitchOrch();

        Table asic(m_state_db.get(), ASIC_TEMPERATURE_INFO_TABLE_NAME);
        Table gearbox(m_state_db.get(), STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME);
        vector<string> keys;
        asic.getKeys(keys);
        EXPECT_EQ(keys, vector<string>({""}));
        gearbox.getKeys(keys);
        sort(keys.begin(), keys.end());
        EXPECT_EQ(keys, vector<string>({"phy:1", "phy:2"}));
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "0"}, {"temperature_1", "0"}, {"temperature_2", "0"},
                   {"maximum_temperature", "0"}, {"average_temperature", "0"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "0"}, {"temperature_1", "0"},
                   {"maximum_temperature", "0"}, {"average_temperature", "0"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "0"}, {"temperature_1", "0"}, {"temperature_2", "0"}, {"temperature_3", "0"},
                   {"maximum_temperature", "0"}, {"average_temperature", "0"}});

        enablePollers();
        poll(gearboxSensorsTimer);
        poll(asicSensorsTimer);
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "41"}, {"temperature_1", "43"}, {"temperature_2", "45"},
                   {"maximum_temperature", "45"}, {"average_temperature", "43"}});
        // Unsupported summaries retain their initialized value without affecting
        // the other summary, the other PHY, or the ASIC's legacy row and fields.
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "51"}, {"temperature_1", "53"},
                   {"maximum_temperature", "0"}, {"average_temperature", "52"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "61"}, {"temperature_1", "63"}, {"temperature_2", "65"}, {"temperature_3", "67"},
                   {"maximum_temperature", "67"}, {"average_temperature", "0"}});

        setReadings(gSwitchId, {42, 44, 46}, 46, 44);
        setReadings(phy1SwitchId, {54, 56}, 56, 55);
        setReadings(phy2SwitchId, {62, 64, 66, 68}, 68, 65);
        poll(gearboxSensorsTimer);
        poll(asicSensorsTimer);
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "42"}, {"temperature_1", "44"}, {"temperature_2", "46"},
                   {"maximum_temperature", "46"}, {"average_temperature", "44"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "54"}, {"temperature_1", "56"},
                   {"maximum_temperature", "0"}, {"average_temperature", "55"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "62"}, {"temperature_1", "64"}, {"temperature_2", "66"}, {"temperature_3", "68"},
                   {"maximum_temperature", "68"}, {"average_temperature", "0"}});

        for (auto oid : {gSwitchId, phy1SwitchId, phy2SwitchId})
        {
            auto &readings = _ut_temperature_sensors[oid];
            EXPECT_EQ(readings.calls[SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS], 1U);
            EXPECT_EQ(readings.listBufferSizes, vector<uint32_t>(3, static_cast<uint32_t>(readings.temperatures.size())));
            EXPECT_EQ(readings.calls[SAI_SWITCH_ATTR_MAX_TEMP], oid == phy1SwitchId ? 1U : 3U);
            EXPECT_EQ(readings.calls[SAI_SWITCH_ATTR_AVERAGE_TEMP], oid == phy2SwitchId ? 1U : 3U);
        }
    }

    struct SwitchOrchInvalidPhyOidTest : public SwitchOrchSensorsTest,
                                         public ::testing::WithParamInterface<const char *>
    {
    };

    TEST_P(SwitchOrchInvalidPhyOidTest, SkipsInvalidPhyAndPollsValidPhys)
    {
        Table gearbox(m_app_db.get(), "_GEARBOX_TABLE");
        gearbox.set("phy:0", {{"phy_oid", GetParam()}});

        ASSERT_NO_THROW(initSwitchOrch());
        ASSERT_NE(gSwitchOrch, nullptr);

        Table temperatures(m_state_db.get(), STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME);
        vector<string> keys;
        temperatures.getKeys(keys);
        sort(keys.begin(), keys.end());
        EXPECT_EQ(keys, vector<string>({"phy:1", "phy:2"}));

        enablePollers();
        poll(gearboxSensorsTimer);
        for (auto oid : {phy1SwitchId, phy2SwitchId})
        {
            EXPECT_EQ(_ut_temperature_sensors[oid].calls[SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS], 1U);
            EXPECT_EQ(_ut_temperature_sensors[oid].calls[SAI_SWITCH_ATTR_TEMP_LIST], 2U);
        }
    }

    INSTANTIATE_TEST_SUITE_P(InvalidPhyOids, SwitchOrchInvalidPhyOidTest,
                            ::testing::Values("not-an-oid", "oid:0xnot-hex", "oid:0x0"));

    TEST_F(SwitchOrchSensorsTest, PollerEnableDisableAndIntervalsAreIndependent)
    {
        initSwitchOrch();
        auto asicCalls = _ut_temperature_sensors[gSwitchId].calls;
        auto phy1Calls = _ut_temperature_sensors[phy1SwitchId].calls;
        auto phy2Calls = _ut_temperature_sensors[phy2SwitchId].calls;
        poll(asicSensorsTimer);
        poll(gearboxSensorsTimer);
        EXPECT_EQ(_ut_temperature_sensors[gSwitchId].calls, asicCalls);
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls, phy1Calls);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls, phy2Calls);
        expectTimerInterval(asicSensorsTimer, 0);
        expectTimerInterval(gearboxSensorsTimer, 0);

        // An ASIC setting in the gearbox table (and vice versa) is ignored.
        configurePoller(CFG_GEARBOX_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_STATUS, "admin_status", "enable");
        configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, GEARBOX_SENSORS_POLLER_INTERVAL, "interval", "1");
        expectTimerInterval(asicSensorsTimer, 0);
        expectTimerInterval(gearboxSensorsTimer, 0);

        configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_INTERVAL, "interval", "13");
        configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_STATUS, "admin_status", "enable");
        poll(asicSensorsTimer);
        poll(gearboxSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 13);
        expectTimerInterval(gearboxSensorsTimer, 0);
        EXPECT_EQ(_ut_temperature_sensors[gSwitchId].calls[SAI_SWITCH_ATTR_TEMP_LIST], 2U);
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls, phy1Calls);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls, phy2Calls);

        configurePoller(CFG_GEARBOX_SENSORS_TABLE_NAME, GEARBOX_SENSORS_POLLER_INTERVAL, "interval", "7");
        configurePoller(CFG_GEARBOX_SENSORS_TABLE_NAME, GEARBOX_SENSORS_POLLER_STATUS, "admin_status", "enable");
        poll(gearboxSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 13);
        expectTimerInterval(gearboxSensorsTimer, 7);

        // Interval changes are applied by that poller's next callback only.
        configurePoller(CFG_GEARBOX_SENSORS_TABLE_NAME, GEARBOX_SENSORS_POLLER_INTERVAL, "interval", "19");
        phy1Calls = _ut_temperature_sensors[phy1SwitchId].calls;
        phy2Calls = _ut_temperature_sensors[phy2SwitchId].calls;
        poll(asicSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 13);
        expectTimerInterval(gearboxSensorsTimer, 7);
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls, phy1Calls);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls, phy2Calls);
        poll(gearboxSensorsTimer);
        expectTimerInterval(gearboxSensorsTimer, 19);

        configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_INTERVAL, "interval", "23");
        asicCalls = _ut_temperature_sensors[gSwitchId].calls;
        poll(gearboxSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 13);
        expectTimerInterval(gearboxSensorsTimer, 19);
        EXPECT_EQ(_ut_temperature_sensors[gSwitchId].calls, asicCalls);
        poll(asicSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 23);

        // Disabling ASIC polling must leave both PHYs polling at their interval.
        configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_STATUS, "admin_status", "disable");
        asicCalls = _ut_temperature_sensors[gSwitchId].calls;
        setReadings(gSwitchId, {42, 44, 46}, 46, 44);
        setReadings(phy1SwitchId, {54, 56}, 56, 55);
        setReadings(phy2SwitchId, {62, 64, 66, 68}, 68, 65);
        poll(asicSensorsTimer);
        poll(gearboxSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 0);
        expectTimerInterval(gearboxSensorsTimer, 19);
        EXPECT_EQ(_ut_temperature_sensors[gSwitchId].calls, asicCalls);
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "41"}, {"temperature_1", "43"}, {"temperature_2", "45"},
                   {"maximum_temperature", "45"}, {"average_temperature", "43"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "54"}, {"temperature_1", "56"},
                   {"maximum_temperature", "0"}, {"average_temperature", "55"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "62"}, {"temperature_1", "64"}, {"temperature_2", "66"}, {"temperature_3", "68"},
                   {"maximum_temperature", "68"}, {"average_temperature", "0"}});

        // Re-enable ASIC polling, disable gearbox polling, and retain intervals.
        configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_STATUS, "admin_status", "enable");
        configurePoller(CFG_GEARBOX_SENSORS_TABLE_NAME, GEARBOX_SENSORS_POLLER_STATUS, "admin_status", "disable");
        phy1Calls = _ut_temperature_sensors[phy1SwitchId].calls;
        phy2Calls = _ut_temperature_sensors[phy2SwitchId].calls;
        setReadings(phy1SwitchId, {71, 73}, 73, 72);
        setReadings(phy2SwitchId, {81, 83, 85, 87}, 87, 84);
        poll(gearboxSensorsTimer);
        poll(asicSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 23);
        expectTimerInterval(gearboxSensorsTimer, 0);
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls, phy1Calls);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls, phy2Calls);
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "42"}, {"temperature_1", "44"}, {"temperature_2", "46"},
                   {"maximum_temperature", "46"}, {"average_temperature", "44"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "54"}, {"temperature_1", "56"},
                   {"maximum_temperature", "0"}, {"average_temperature", "55"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "62"}, {"temperature_1", "64"}, {"temperature_2", "66"}, {"temperature_3", "68"},
                   {"maximum_temperature", "68"}, {"average_temperature", "0"}});

        configurePoller(CFG_GEARBOX_SENSORS_TABLE_NAME, GEARBOX_SENSORS_POLLER_STATUS, "admin_status", "enable");
        poll(gearboxSensorsTimer);
        expectTimerInterval(asicSensorsTimer, 23);
        expectTimerInterval(gearboxSensorsTimer, 19);
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "71"}, {"temperature_1", "73"},
                   {"maximum_temperature", "0"}, {"average_temperature", "72"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "81"}, {"temperature_1", "83"}, {"temperature_2", "85"}, {"temperature_3", "87"},
                   {"maximum_temperature", "87"}, {"average_temperature", "0"}});
    }

    TEST_F(SwitchOrchSensorsTest, UnsupportedAsicSummariesDoNotDisablePhyReadings)
    {
        _ut_temperature_sensors[gSwitchId].statuses[SAI_SWITCH_ATTR_MAX_TEMP] = SAI_STATUS_NOT_SUPPORTED;
        _ut_temperature_sensors[gSwitchId].statuses[SAI_SWITCH_ATTR_AVERAGE_TEMP] = SAI_STATUS_NOT_IMPLEMENTED;
        _ut_temperature_sensors[phy1SwitchId].statuses.clear();
        _ut_temperature_sensors[phy2SwitchId].statuses.clear();
        initSwitchOrch();
        enablePollers();
        for (int i = 0; i < 2; i++)
        {
            poll(asicSensorsTimer);
            poll(gearboxSensorsTimer);
        }
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "41"}, {"temperature_1", "43"}, {"temperature_2", "45"},
                   {"maximum_temperature", "0"}, {"average_temperature", "0"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "51"}, {"temperature_1", "53"},
                   {"maximum_temperature", "53"}, {"average_temperature", "52"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "61"}, {"temperature_1", "63"}, {"temperature_2", "65"}, {"temperature_3", "67"},
                   {"maximum_temperature", "67"}, {"average_temperature", "64"}});
        for (auto attr : {SAI_SWITCH_ATTR_MAX_TEMP, SAI_SWITCH_ATTR_AVERAGE_TEMP})
        {
            EXPECT_EQ(_ut_temperature_sensors[gSwitchId].calls[attr], 1U);
            EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls[attr], 3U);
            EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls[attr], 3U);
        }
    }

    struct SwitchOrchUnsupportedSensorsTest : public SwitchOrchSensorsTest,
                                            public ::testing::WithParamInterface<sai_status_t>
    {
    };

    TEST_P(SwitchOrchUnsupportedSensorsTest, UnsupportedCountDoesNotAffectOtherDevices)
    {
        _ut_temperature_sensors[phy1SwitchId].statuses[SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS] = GetParam();
        initSwitchOrch();
        enablePollers();
        for (int i = 0; i < 2; i++)
        {
            poll(gearboxSensorsTimer);
            poll(asicSensorsTimer);
        }
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"maximum_temperature", "0"}, {"average_temperature", "52"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "61"}, {"temperature_1", "63"}, {"temperature_2", "65"}, {"temperature_3", "67"},
                   {"maximum_temperature", "67"}, {"average_temperature", "0"}});
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "41"}, {"temperature_1", "43"}, {"temperature_2", "45"},
                   {"maximum_temperature", "45"}, {"average_temperature", "43"}});
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls[SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS], 1U);
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls[SAI_SWITCH_ATTR_TEMP_LIST], 0U);
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls[SAI_SWITCH_ATTR_AVERAGE_TEMP], 3U);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls[SAI_SWITCH_ATTR_TEMP_LIST], 3U);
        EXPECT_EQ(_ut_temperature_sensors[gSwitchId].calls[SAI_SWITCH_ATTR_TEMP_LIST], 3U);
    }

    TEST_P(SwitchOrchUnsupportedSensorsTest, UnsupportedSummariesAreProbedOnlyDuringInitialization)
    {
        _ut_temperature_sensors[phy1SwitchId].statuses[SAI_SWITCH_ATTR_MAX_TEMP] = GetParam();
        _ut_temperature_sensors[phy2SwitchId].statuses[SAI_SWITCH_ATTR_AVERAGE_TEMP] = GetParam();
        initSwitchOrch();
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls[SAI_SWITCH_ATTR_MAX_TEMP], 1U);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls[SAI_SWITCH_ATTR_AVERAGE_TEMP], 1U);

        // Changing the response after startup must not change cached support.
        _ut_temperature_sensors[phy1SwitchId].statuses.clear();
        _ut_temperature_sensors[phy2SwitchId].statuses.clear();
        enablePollers();
        for (int i = 0; i < 2; i++)
        {
            poll(gearboxSensorsTimer);
            poll(asicSensorsTimer);
        }
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls[SAI_SWITCH_ATTR_MAX_TEMP], 1U);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls[SAI_SWITCH_ATTR_AVERAGE_TEMP], 1U);
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls[SAI_SWITCH_ATTR_AVERAGE_TEMP], 3U);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls[SAI_SWITCH_ATTR_MAX_TEMP], 3U);
    }

    INSTANTIATE_TEST_SUITE_P(UnsupportedSensorCount, SwitchOrchUnsupportedSensorsTest,
                            ::testing::Values(SAI_STATUS_NOT_SUPPORTED, SAI_STATUS_NOT_IMPLEMENTED,
                                              SAI_STATUS_ATTR_NOT_SUPPORTED_0, SAI_STATUS_ATTR_NOT_IMPLEMENTED_0));

    struct SwitchOrchSensorPollingFailureTest : public SwitchOrchSensorsTest,
                                               public ::testing::WithParamInterface<tuple<sai_attr_id_t, sai_status_t>>
    {
    };

    TEST_P(SwitchOrchSensorPollingFailureTest, PreservesFailedReadingsAndPollsOtherAttributesAndPhys)
    {
        const auto failedAttribute = get<0>(GetParam());
        const auto failureStatus = get<1>(GetParam());
        _ut_temperature_sensors[phy1SwitchId].statuses.clear();
        _ut_temperature_sensors[phy2SwitchId].statuses.clear();
        initSwitchOrch();
        enablePollers();
        poll(gearboxSensorsTimer);
        poll(asicSensorsTimer);

        // Fail one attribute after its initial readings have been published.
        auto &readings = _ut_temperature_sensors[phy1SwitchId];
        readings.statuses[failedAttribute] = failureStatus;
        setReadings(gSwitchId, {42, 44, 46}, 46, 44);
        setReadings(phy1SwitchId, {54, 56}, 56, 55);
        setReadings(phy2SwitchId, {62, 64, 66, 68}, 68, 65);
        poll(gearboxSensorsTimer);
        poll(asicSensorsTimer);
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", failedAttribute == SAI_SWITCH_ATTR_TEMP_LIST ? "51" : "54"},
                   {"temperature_1", failedAttribute == SAI_SWITCH_ATTR_TEMP_LIST ? "53" : "56"},
                   {"maximum_temperature", failedAttribute == SAI_SWITCH_ATTR_MAX_TEMP ? "53" : "56"},
                   {"average_temperature", failedAttribute == SAI_SWITCH_ATTR_AVERAGE_TEMP ? "52" : "55"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "62"}, {"temperature_1", "64"}, {"temperature_2", "66"}, {"temperature_3", "68"},
                   {"maximum_temperature", "68"}, {"average_temperature", "65"}});
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "42"}, {"temperature_1", "44"}, {"temperature_2", "46"},
                   {"maximum_temperature", "46"}, {"average_temperature", "44"}});
        EXPECT_EQ(readings.calls[failedAttribute], 3U);

        // Cached support survives a polling failure, including indexed statuses.
        readings.statuses.erase(failedAttribute);
        setReadings(phy1SwitchId, {58, 60}, 60, 59);
        poll(gearboxSensorsTimer);
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "58"}, {"temperature_1", "60"},
                   {"maximum_temperature", "60"}, {"average_temperature", "59"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "62"}, {"temperature_1", "64"}, {"temperature_2", "66"}, {"temperature_3", "68"},
                   {"maximum_temperature", "68"}, {"average_temperature", "65"}});
        EXPECT_EQ(readings.calls[failedAttribute], 4U);
    }

    INSTANTIATE_TEST_SUITE_P(PollingFailures, SwitchOrchSensorPollingFailureTest,
                            ::testing::Combine(
                                ::testing::Values(SAI_SWITCH_ATTR_MAX_TEMP, SAI_SWITCH_ATTR_AVERAGE_TEMP,
                                                  SAI_SWITCH_ATTR_TEMP_LIST),
                                ::testing::Values(SAI_STATUS_FAILURE, SAI_STATUS_ATTR_NOT_SUPPORTED_0,
                                                  SAI_STATUS_ATTR_NOT_IMPLEMENTED_0)));

    TEST_F(SwitchOrchSensorsTest, UnconfiguredGearboxPollerInitializesRowsWithoutPolling)
    {
        initSwitchOrch();
        const auto phy1Calls = _ut_temperature_sensors[phy1SwitchId].calls;
        const auto phy2Calls = _ut_temperature_sensors[phy2SwitchId].calls;
        expectTimerInterval(gearboxSensorsTimer, 0);

        // Configure ASIC polling only; GEARBOX_SENSORS is never configured.
        configurePoller(CFG_ASIC_SENSORS_TABLE_NAME, ASIC_SENSORS_POLLER_STATUS, "admin_status", "enable");
        for (int i = 0; i < 2; i++)
        {
            poll(asicSensorsTimer);
            poll(gearboxSensorsTimer);
        }

        Table temperatures(m_state_db.get(), STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME);
        vector<string> keys;
        temperatures.getKeys(keys);
        sort(keys.begin(), keys.end());
        EXPECT_EQ(keys, vector<string>({"phy:1", "phy:2"}));
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:1",
                  {{"temperature_0", "0"}, {"temperature_1", "0"},
                   {"maximum_temperature", "0"}, {"average_temperature", "0"}});
        expectRow(STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME, "phy:2",
                  {{"temperature_0", "0"}, {"temperature_1", "0"}, {"temperature_2", "0"}, {"temperature_3", "0"},
                   {"maximum_temperature", "0"}, {"average_temperature", "0"}});
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "41"}, {"temperature_1", "43"}, {"temperature_2", "45"},
                   {"maximum_temperature", "45"}, {"average_temperature", "43"}});
        EXPECT_EQ(_ut_temperature_sensors[phy1SwitchId].calls, phy1Calls);
        EXPECT_EQ(_ut_temperature_sensors[phy2SwitchId].calls, phy2Calls);
        expectTimerInterval(gearboxSensorsTimer, 0);
    }

    TEST_F(SwitchOrchSensorsTest, NoPhysLeavesAsicPollingUnchanged)
    {
        Table gearbox(m_app_db.get(), "_GEARBOX_TABLE");
        gearbox.del("phy:1");
        gearbox.del("phy:2");
        initSwitchOrch();
        enablePollers();
        poll(gearboxSensorsTimer);
        poll(asicSensorsTimer);

        Table temperatures(m_state_db.get(), STATE_GEARBOX_TEMPERATURE_INFO_TABLE_NAME);
        vector<string> keys;
        temperatures.getKeys(keys);
        EXPECT_TRUE(keys.empty());
        EXPECT_TRUE(_ut_temperature_sensors[phy1SwitchId].calls.empty());
        EXPECT_TRUE(_ut_temperature_sensors[phy2SwitchId].calls.empty());
        expectRow(ASIC_TEMPERATURE_INFO_TABLE_NAME, "",
                  {{"temperature_0", "41"}, {"temperature_1", "43"}, {"temperature_2", "45"},
                   {"maximum_temperature", "45"}, {"average_temperature", "43"}});
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestSuppressCategories)
    {
        Table suppressAsicSdkHealthEventTable = Table(m_config_db.get(), CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME);

        suppressAsicSdkHealthEventTable.set("fatal",
                                {
                                    {"max_events", "1000"}
                                });
        suppressAsicSdkHealthEventTable.set("warning",
                                {
                                    {"categories", "software,firmware,cpu_hw,asic_hw"}
                                });

        _ut_stub_asic_sdk_health_event_check_all = true;
        auto call_count = _ut_stub_asic_sdk_health_event_call_count;

        _hook_sai_apis();
        initSwitchOrch();

        vector<string> ts;
        std::deque<KeyOpFieldsValuesTuple> entries;
        set<sai_switch_asic_sdk_health_category_t> all_categories({
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW});
        set<sai_switch_asic_sdk_health_category_t> empty_category;

        call_count += 2;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY], all_categories);
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY], empty_category);
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY], all_categories);

        // case: severity: fatal, operation: suppress all categories
        entries.push_back({"fatal", "SET",
                           {
                               {"categories", "software,firmware,cpu_hw,asic_hw"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME));
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY], empty_category);
        call_count++;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);

        // case: severity: warning, operation: suppress partial categories
        entries.push_back({"warning", "SET",
                           {
                               {"categories", "software,cpu_hw,invalid_category"}
                           }});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY],
                  set<sai_switch_asic_sdk_health_category_t>({
                          SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
                          SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}));
        call_count++;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);

        // case: invalid severity, nothing changed (to satisfy coverate)
        entries.push_back({"warninga", "SET",
                           {
                               {"categories", "software,cpu_hw,asic_hw"}
                           }});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        // No SAI API called
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);

        // case: severity: warning, operation: set max_events only, which means to remove suppress list
        entries.push_back({"warning", "SET",
                           {
                               {"max_events", "10"}
                           }});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        call_count++;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY], all_categories);

        // case: severity: notice, operation: suppress no category
        entries.push_back({"notice", "DEL", {}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY], all_categories);
        call_count++;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestCheckCapability)
    {
        initSwitchOrch();

        string value;
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_ASIC_SDK_HEALTH_EVENT_CAPABLE, value);
        ASSERT_EQ(value, "true");
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_REG_FATAL_ASIC_SDK_HEALTH_CATEGORY, value);
        ASSERT_EQ(value, "true");
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_REG_WARNING_ASIC_SDK_HEALTH_CATEGORY, value);
        ASSERT_EQ(value, "true");
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_REG_NOTICE_ASIC_SDK_HEALTH_CATEGORY, value);
        ASSERT_EQ(value, "true");

        // Test that mirror capabilities are also queried and stored
        // The actual values depend on the SAI implementation, but we can verify the entries exist
        bool ingress_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_INGRESS_MIRROR_CAPABLE, value);
        ASSERT_TRUE(ingress_exists);
        bool egress_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_EGRESS_MIRROR_CAPABLE, value);
        ASSERT_TRUE(egress_exists);

        // Test that sampled mirror capabilities are queried and stored
        bool ingress_sample_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_INGRESS_SAMPLE_MIRROR_CAPABLE, value);
        ASSERT_TRUE(ingress_sample_exists);
        bool egress_sample_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_MIRROR_CAPABLE, value);
        ASSERT_TRUE(egress_sample_exists);
        bool truncation_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_SAMPLEPACKET_TRUNCATION_CAPABLE, value);
        ASSERT_TRUE(truncation_exists);
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestCheckCapabilityUnsupported)
    {
        _ut_reg_event_unsupported = true;
        _ut_stub_asic_sdk_health_event_check_all = true;

        _hook_sai_apis();
        initSwitchOrch();

        string value;
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_ASIC_SDK_HEALTH_EVENT_CAPABLE, value);
        ASSERT_EQ(value, "false");
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_REG_FATAL_ASIC_SDK_HEALTH_CATEGORY, value);
        ASSERT_EQ(value, "false");
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_REG_WARNING_ASIC_SDK_HEALTH_CATEGORY, value);
        ASSERT_EQ(value, "false");
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_REG_NOTICE_ASIC_SDK_HEALTH_CATEGORY, value);
        ASSERT_EQ(value, "false");

        // Test that mirror capabilities are also queried and stored
        // The actual values depend on the SAI implementation, but we can verify the entries exist
        bool ingress_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_INGRESS_MIRROR_CAPABLE, value);
        ASSERT_TRUE(ingress_exists);
        bool egress_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_EGRESS_MIRROR_CAPABLE, value);
        ASSERT_TRUE(egress_exists);

        // Test that sampled mirror capabilities are queried and stored
        bool ingress_sample_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_INGRESS_SAMPLE_MIRROR_CAPABLE, value);
        ASSERT_TRUE(ingress_sample_exists);
        bool egress_sample_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_MIRROR_CAPABLE, value);
        ASSERT_TRUE(egress_sample_exists);
        bool truncation_exists = gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_SAMPLEPACKET_TRUNCATION_CAPABLE, value);
        ASSERT_TRUE(truncation_exists);

        // case: unsupported severity. To satisfy coverage.
        vector<string> ts;
        std::deque<KeyOpFieldsValuesTuple> entries;
        Table suppressAsicSdkHealthEventTable = Table(m_config_db.get(), CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME);
        entries.push_back({"fatal", "SET",
                           {
                               {"categories", "software,firmware,cpu_hw,asic_hw"}
                           }});
        set<sai_switch_asic_sdk_health_category_t> empty_category;
        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME));
        consumer->addToSync(entries);
        entries.clear();
        auto call_count = _ut_stub_asic_sdk_health_event_call_count;
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_category_sets[SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY], empty_category);
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestHandleEvent)
    {
        sai_timespec_t timestamp = {.tv_sec = 1701160447, .tv_nsec = 538710245};
        checkAsicSdkHealthEvent(timestamp, "2023-11-28 08:34:07");
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestHandleEventInvalidTimeStamp)
    {
        sai_timespec_t timestamp = {.tv_sec = 172479515853275099, .tv_nsec = 538710245};
        checkAsicSdkHealthEvent(timestamp);
    }

    TEST_F(SwitchOrchTest, VxlanSportSecurityCapabilityCheck)
    {
        _hook_sai_apis();
        initSwitchOrch();

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"switch", "SET",
                           {
                               {"vxlan_sport", "1024"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(APP_SWITCH_TABLE_NAME));
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();

        ASSERT_TRUE(_ut_create_switch_tunnel_called);
        ASSERT_TRUE(consumer->m_toSync.empty());

        _unhook_sai_apis();
    }
    // A SWITCH_TABLE DEL returns the VxLAN switch attributes the table set to
    // their defaults: the SAI default UDP port, the router MAC the SAI reported
    // before it was first changed, and the default UDP source port mode (by
    // removing the switch tunnel object).
    TEST_F(SwitchOrchTest, SwitchTableDelRestoresVxlanDefaults)
    {
        _hook_sai_apis();
        initSwitchOrch();

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(APP_SWITCH_TABLE_NAME));
        consumer->addToSync({{"switch", SET_COMMAND,
                              {
                                  {"vxlan_port", "13330"},
                                  {"vxlan_router_mac", "00:12:34:56:78:9a"},
                                  {"vxlan_sport", "1024"}
                              }}});
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());
        ASSERT_TRUE(_ut_create_switch_tunnel_called);
        ASSERT_EQ(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT].value.u16, 13330);
        ASSERT_EQ(swss::MacAddress(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC].value.mac),
                  swss::MacAddress("00:12:34:56:78:9a"));

        // A second SET must not overwrite the saved defaults with configured values.
        consumer->addToSync({{"switch", SET_COMMAND,
                              {
                                  {"vxlan_port", "4790"},
                                  {"vxlan_router_mac", "00:12:34:56:78:9b"}
                              }}});
        static_cast<Orch *>(gSwitchOrch)->doTask();

        _ut_vxlan_switch_attrs_set.clear();
        consumer->addToSync({{"switch", DEL_COMMAND, {}}});
        static_cast<Orch *>(gSwitchOrch)->doTask();

        ASSERT_TRUE(consumer->m_toSync.empty());
        ASSERT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT), 1U);
        EXPECT_EQ(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT].value.u16, VXLAN_DEFAULT_UDP_PORT);
        ASSERT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC), 1U);
        EXPECT_EQ(swss::MacAddress(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC].value.mac),
                  _ut_vxlan_router_mac_default);
        EXPECT_EQ(_ut_removed_switch_tunnel, 0x5678U);

        // Nothing is left to restore: another DEL makes no SAI calls.
        _ut_vxlan_switch_attrs_set.clear();
        _ut_removed_switch_tunnel = SAI_NULL_OBJECT_ID;
        consumer->addToSync({{"switch", DEL_COMMAND, {}}});
        static_cast<Orch *>(gSwitchOrch)->doTask();
        EXPECT_TRUE(consumer->m_toSync.empty());
        EXPECT_TRUE(_ut_vxlan_switch_attrs_set.empty());
        EXPECT_EQ(_ut_removed_switch_tunnel, SAI_NULL_OBJECT_ID);

        // After a DEL the switch tunnel is created again on the next vxlan_sport SET.
        _ut_create_switch_tunnel_called = false;
        consumer->addToSync({{"switch", SET_COMMAND, {{"vxlan_sport", "2048"}}}});
        static_cast<Orch *>(gSwitchOrch)->doTask();
        EXPECT_TRUE(_ut_create_switch_tunnel_called);

        _unhook_sai_apis();
    }

    // A retryable failure restoring one attribute keeps the DEL queued. The retry
    // restores only what is still outstanding: attributes already restored, and
    // the switch tunnel already removed, are not written again.
    TEST_F(SwitchOrchTest, SwitchTableDelRetriesOnlyOutstandingRestores)
    {
        _hook_sai_apis();
        initSwitchOrch();

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(APP_SWITCH_TABLE_NAME));
        consumer->addToSync({{"switch", SET_COMMAND,
                              {
                                  {"vxlan_port", "13330"},
                                  {"vxlan_router_mac", "00:12:34:56:78:9a"},
                                  {"vxlan_sport", "1024"}
                              }}});
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());

        _ut_vxlan_switch_attrs_set.clear();
        _ut_vxlan_switch_attr_set_count.clear();
        _ut_vxlan_switch_attr_fail_once = SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC;
        consumer->addToSync({{"switch", DEL_COMMAND, {}}});
        static_cast<Orch *>(gSwitchOrch)->doTask();

        EXPECT_EQ(consumer->m_toSync.size(), 1U);
        EXPECT_EQ(_ut_vxlan_switch_attr_set_count[SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT], 1);
        EXPECT_EQ(_ut_vxlan_switch_attr_set_count[SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC], 1);
        ASSERT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT), 1U);
        EXPECT_EQ(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT].value.u16, VXLAN_DEFAULT_UDP_PORT);
        EXPECT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC), 0U);
        EXPECT_EQ(_ut_remove_switch_tunnel_count, 1);

        static_cast<Orch *>(gSwitchOrch)->doTask();

        EXPECT_TRUE(consumer->m_toSync.empty());
        EXPECT_EQ(_ut_vxlan_switch_attr_set_count[SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT], 1);
        EXPECT_EQ(_ut_vxlan_switch_attr_set_count[SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC], 2);
        ASSERT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC), 1U);
        EXPECT_EQ(swss::MacAddress(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC].value.mac),
                  _ut_vxlan_router_mac_default);
        EXPECT_EQ(_ut_remove_switch_tunnel_count, 1);

        _unhook_sai_apis();
    }

    // If the SAI cannot report the vendor default router MAC, a DEL restores
    // the router MAC to the switch MAC, along with the UDP port.
    TEST_F(SwitchOrchTest, SwitchTableDelRouterMacFallsBackToSwitchMac)
    {
        const swss::MacAddress savedSwitchMac = gMacAddress;
        const swss::MacAddress switchMac("00:11:22:33:44:55");
        gMacAddress = switchMac;
        _ut_vxlan_router_mac_get_fails = true;
        _hook_sai_apis();
        initSwitchOrch();

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(APP_SWITCH_TABLE_NAME));
        consumer->addToSync({{"switch", SET_COMMAND,
                              {
                                  {"vxlan_port", "13330"},
                                  {"vxlan_router_mac", "00:12:34:56:78:9a"}
                              }}});
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());

        _ut_vxlan_switch_attrs_set.clear();
        consumer->addToSync({{"switch", DEL_COMMAND, {}}});
        static_cast<Orch *>(gSwitchOrch)->doTask();

        EXPECT_TRUE(consumer->m_toSync.empty());
        ASSERT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT), 1U);
        EXPECT_EQ(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT].value.u16, VXLAN_DEFAULT_UDP_PORT);
        ASSERT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC), 1U);
        EXPECT_EQ(swss::MacAddress(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC].value.mac),
                  switchMac);

        gMacAddress = savedSwitchMac;
        _unhook_sai_apis();
    }

    // If neither the SAI default nor the switch MAC is known, a DEL still
    // restores the UDP port and leaves the router MAC as configured.
    TEST_F(SwitchOrchTest, SwitchTableDelWithoutRouterMacDefault)
    {
        const swss::MacAddress savedSwitchMac = gMacAddress;
        gMacAddress = swss::MacAddress();
        _ut_vxlan_router_mac_get_fails = true;
        _hook_sai_apis();
        initSwitchOrch();

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(APP_SWITCH_TABLE_NAME));
        consumer->addToSync({{"switch", SET_COMMAND,
                              {
                                  {"vxlan_port", "13330"},
                                  {"vxlan_router_mac", "00:12:34:56:78:9a"}
                              }}});
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());

        _ut_vxlan_switch_attrs_set.clear();
        consumer->addToSync({{"switch", DEL_COMMAND, {}}});
        static_cast<Orch *>(gSwitchOrch)->doTask();

        EXPECT_TRUE(consumer->m_toSync.empty());
        ASSERT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT), 1U);
        EXPECT_EQ(_ut_vxlan_switch_attrs_set[SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT].value.u16, VXLAN_DEFAULT_UDP_PORT);
        EXPECT_EQ(_ut_vxlan_switch_attrs_set.count(SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC), 0U);
        EXPECT_EQ(_ut_removed_switch_tunnel, SAI_NULL_OBJECT_ID);

        gMacAddress = savedSwitchMac;
        _unhook_sai_apis();
    }
}
