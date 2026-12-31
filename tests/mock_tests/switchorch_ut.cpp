#include <algorithm>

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
#include "mock_sai_capability_wrap.h"

extern void on_switch_asic_sdk_health_event(sai_object_id_t switch_id,
                                            sai_switch_asic_sdk_health_severity_t severity,
                                            sai_timespec_t timestamp,
                                            sai_switch_asic_sdk_health_category_t category,
                                            sai_switch_health_data_t data,
                                            const sai_u8_list_t description);

// Provided by the linker (--wrap), see the tests_LDFLAGS in Makefile.am
extern "C" sai_status_t __real_sai_query_attribute_enum_values_capability(
    _In_ sai_object_id_t switch_id,
    _In_ sai_object_type_t object_type,
    _In_ sai_attr_id_t attr_id,
    _Inout_ sai_s32_list_t *enum_values_capability);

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

    // Categories reported by the stubbed enum values capability query, as integers to allow unknown values
    vector<int32_t> _ut_stub_supported_asic_sdk_health_categories;
    sai_status_t _ut_stub_query_asic_sdk_health_categories_status;
    uint32_t _ut_stub_query_asic_sdk_health_categories_call_count;

    sai_status_t _ut_stub_query_attribute_enum_values_capability(
        _In_ sai_object_id_t switch_id,
        _In_ sai_object_type_t object_type,
        _In_ sai_attr_id_t attr_id,
        _Inout_ sai_s32_list_t *enum_values_capability)
    {
        if (object_type == SAI_OBJECT_TYPE_SWITCH &&
            (attr_id == SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY ||
             attr_id == SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY ||
             attr_id == SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY))
        {
            _ut_stub_query_asic_sdk_health_categories_call_count++;

            if (_ut_stub_query_asic_sdk_health_categories_status != SAI_STATUS_SUCCESS)
            {
                return _ut_stub_query_asic_sdk_health_categories_status;
            }

            const auto count = static_cast<uint32_t>(_ut_stub_supported_asic_sdk_health_categories.size());

            // Report the required count when the buffer is too small
            if (enum_values_capability->count < count)
            {
                enum_values_capability->count = count;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }

            enum_values_capability->count = count;
            copy(_ut_stub_supported_asic_sdk_health_categories.begin(),
                 _ut_stub_supported_asic_sdk_health_categories.end(),
                 enum_values_capability->list);
            return SAI_STATUS_SUCCESS;
        }

        return __real_sai_query_attribute_enum_values_capability(switch_id, object_type, attr_id, enum_values_capability);
    }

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

            // By default the ASIC supports all the ASIC/SDK health event categories
            _ut_stub_supported_asic_sdk_health_categories = {
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
                SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW};
            _ut_stub_query_asic_sdk_health_categories_status = SAI_STATUS_SUCCESS;
            _ut_stub_query_asic_sdk_health_categories_call_count = 0;
            sai_enum_cap_ut::setEnumValuesCapabilityOverride(_ut_stub_query_attribute_enum_values_capability);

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
            TableConnector app_switch_table(m_app_db.get(),  APP_SWITCH_TABLE_NAME);
            TableConnector conf_suppress_asic_sdk_health_categories(m_config_db.get(), CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME);

            vector<TableConnector> switch_tables = {
                conf_asic_sensors,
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

            sai_enum_cap_ut::clearEnumValuesCapabilityOverride();

            gDirectory.m_values.clear();

            delete gSwitchOrch;
            gSwitchOrch = nullptr;

            ut_helper::uninitSaiApi();
        }
    };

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

        // case: unsupported severity, remove the suppression. Nothing is queried or registered.
        entries.push_back({"warning", "DEL", {}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(_ut_stub_query_asic_sdk_health_categories_call_count, 0u);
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

    static set<sai_switch_asic_sdk_health_category_t> registeredCategories(sai_switch_attr_t severity_attr)
    {
        return _ut_stub_asic_sdk_health_event_category_sets[severity_attr];
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestRegisterSupportedCategoriesOnly)
    {
        // The ASIC only supports the ASIC HW category
        _ut_stub_supported_asic_sdk_health_categories = {SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW};
        _ut_stub_asic_sdk_health_event_check_all = true;

        const set<sai_switch_asic_sdk_health_category_t> asic_hw_only({SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW});
        const set<sai_switch_asic_sdk_health_category_t> empty_category;

        auto call_count = _ut_stub_asic_sdk_health_event_call_count;

        _hook_sai_apis();
        initSwitchOrch();

        // Only the supported category is registered on every severity when nothing is suppressed
        call_count += 3;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY), asic_hw_only);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY), asic_hw_only);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY), asic_hw_only);

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME));
        std::deque<KeyOpFieldsValuesTuple> entries;

        // Suppressing a category which is not supported does not change the registration
        entries.push_back({"fatal", "SET", {{"categories", "software,firmware,cpu_hw"}}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        call_count++;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY), asic_hw_only);

        // Suppressing the supported category leaves nothing to be notified
        entries.push_back({"warning", "SET", {{"categories", "asic_hw"}}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        call_count++;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY), empty_category);

        // Removing the suppression registers the supported category again
        entries.push_back({"warning", "DEL", {}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        call_count++;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY), asic_hw_only);

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestRegisterCategoriesPartiallySupported)
    {
        _ut_stub_supported_asic_sdk_health_categories = {
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW};
        _ut_stub_asic_sdk_health_event_check_all = true;

        Table suppressAsicSdkHealthEventTable = Table(m_config_db.get(), CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME);
        suppressAsicSdkHealthEventTable.set("notice", {{"categories", "firmware,software"}});

        _hook_sai_apis();
        initSwitchOrch();

        // The suppressed categories are removed from the supported ones, and only those are registered
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY),
                  set<sai_switch_asic_sdk_health_category_t>({SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
                                                              SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}));
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY),
                  set<sai_switch_asic_sdk_health_category_t>({SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}));

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestSupportedCategoriesBiggerThanDefaultBuffer)
    {
        // More values than SONiC knows: the first query overflows and the unknown values are ignored
        _ut_stub_supported_asic_sdk_health_categories = {
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW,
            98,
            99};
        _ut_stub_asic_sdk_health_event_check_all = true;

        _hook_sai_apis();
        initSwitchOrch();

        const set<sai_switch_asic_sdk_health_category_t> all_categories({
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW});
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY), all_categories);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY), all_categories);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY), all_categories);

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestRegisterNoCategoryIfSupportUnknown)
    {
        // The query fails, nothing is registered
        _ut_stub_query_asic_sdk_health_categories_status = SAI_STATUS_FAILURE;
        _ut_stub_asic_sdk_health_event_check_all = true;

        auto call_count = _ut_stub_asic_sdk_health_event_call_count;

        _hook_sai_apis();
        initSwitchOrch();

        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME));
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"fatal", "SET", {{"categories", "software"}}});
        entries.push_back({"warning", "DEL", {}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();

        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_TRUE(_ut_stub_asic_sdk_health_event_category_sets.empty());

        // The capability of the attributes is not affected: the events can still be received
        string value;
        gSwitchOrch->m_switchTable.hget("switch", SWITCH_CAPABILITY_TABLE_ASIC_SDK_HEALTH_EVENT_CAPABLE, value);
        ASSERT_EQ(value, "true");

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestRegisterNoCategoryIfNoneSupported)
    {
        // The SAI reports no supported category
        _ut_stub_supported_asic_sdk_health_categories.clear();
        _ut_stub_asic_sdk_health_event_check_all = true;

        auto call_count = _ut_stub_asic_sdk_health_event_call_count;

        _hook_sai_apis();
        initSwitchOrch();

        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_TRUE(_ut_stub_asic_sdk_health_event_category_sets.empty());

        _unhook_sai_apis();
    }

    static void checkAllCategoriesRegisteredIfQueryUnavailable(SwitchOrchTest &test, sai_status_t query_status)
    {
        _ut_stub_query_asic_sdk_health_categories_status = query_status;
        _ut_stub_asic_sdk_health_event_check_all = true;

        const set<sai_switch_asic_sdk_health_category_t> all_categories({
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW});

        auto call_count = _ut_stub_asic_sdk_health_event_call_count;

        _hook_sai_apis();
        test.initSwitchOrch();

        // The SAI cannot report the supported categories, all the categories known to SONiC are registered
        call_count += 3;
        ASSERT_EQ(_ut_stub_asic_sdk_health_event_call_count, call_count);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY), all_categories);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY), all_categories);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY), all_categories);

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestRegisterAllCategoriesIfQueryNotImplemented)
    {
        checkAllCategoriesRegisteredIfQueryUnavailable(*this, SAI_STATUS_NOT_IMPLEMENTED);
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestRegisterAllCategoriesIfQueryNotSupported)
    {
        checkAllCategoriesRegisteredIfQueryUnavailable(*this, SAI_STATUS_NOT_SUPPORTED);
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestSupportedCategoriesCachedAfterSuccess)
    {
        _ut_stub_supported_asic_sdk_health_categories = {
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
            SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW};
        _ut_stub_asic_sdk_health_event_check_all = true;

        _hook_sai_apis();
        initSwitchOrch();

        // One query per severity at init
        ASSERT_EQ(_ut_stub_query_asic_sdk_health_categories_call_count, 3u);

        // The query would fail now, but the later updates do not depend on it
        _ut_stub_query_asic_sdk_health_categories_status = SAI_STATUS_FAILURE;

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME));
        std::deque<KeyOpFieldsValuesTuple> entries;

        entries.push_back({"fatal", "SET", {{"categories", "firmware"}}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY),
                  set<sai_switch_asic_sdk_health_category_t>({SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}));

        entries.push_back({"fatal", "DEL", {}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY),
                  set<sai_switch_asic_sdk_health_category_t>({SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
                                                              SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}));

        ASSERT_EQ(_ut_stub_query_asic_sdk_health_categories_call_count, 3u);

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, SwitchOrchTestSupportedCategoriesQueriedAgainAfterFailure)
    {
        _ut_stub_query_asic_sdk_health_categories_status = SAI_STATUS_FAILURE;
        _ut_stub_asic_sdk_health_event_check_all = true;

        _hook_sai_apis();
        initSwitchOrch();

        // The query failed at init: nothing is registered
        ASSERT_EQ(_ut_stub_query_asic_sdk_health_categories_call_count, 3u);
        ASSERT_TRUE(_ut_stub_asic_sdk_health_event_category_sets.empty());

        // The query is retried on the next update, and the registration follows once it succeeds
        _ut_stub_query_asic_sdk_health_categories_status = SAI_STATUS_SUCCESS;

        auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME));
        std::deque<KeyOpFieldsValuesTuple> entries;

        entries.push_back({"fatal", "SET", {{"categories", "firmware"}}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(_ut_stub_query_asic_sdk_health_categories_call_count, 4u);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY),
                  set<sai_switch_asic_sdk_health_category_t>({SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
                                                              SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
                                                              SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}));

        // The result is cached by the successful query
        entries.push_back({"fatal", "DEL", {}});
        consumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gSwitchOrch)->doTask();
        ASSERT_EQ(_ut_stub_query_asic_sdk_health_categories_call_count, 4u);
        ASSERT_EQ(registeredCategories(SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY),
                  set<sai_switch_asic_sdk_health_category_t>({SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
                                                              SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
                                                              SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
                                                              SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}));

        _unhook_sai_apis();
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
