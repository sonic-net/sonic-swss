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

    // Last SAI_SWITCH_ATTR_TAM_OBJECT_ID list written, the number of writes,
    // and whether the next write fails.
    vector<sai_object_id_t> _ut_tam_list;
    int _ut_tam_list_writes;
    bool _ut_tam_list_fail_next;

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
        case SAI_SWITCH_ATTR_TAM_OBJECT_ID:
            _ut_tam_list_writes++;
            if (_ut_tam_list_fail_next)
            {
                _ut_tam_list_fail_next = false;
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }
            _ut_tam_list.assign(attr[0].value.objlist.list,
                                attr[0].value.objlist.list + attr[0].value.objlist.count);
            return SAI_STATUS_SUCCESS;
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
            _ut_create_switch_tunnel_called = false;
            _ut_create_switch_tunnel_has_security_attr = false;
            _ut_vxlan_switch_attrs_set.clear();
            _ut_vxlan_switch_attr_set_count.clear();
            _ut_vxlan_switch_attr_fail_once = -1;
            _ut_vxlan_router_mac_get_fails = false;
            _ut_removed_switch_tunnel = SAI_NULL_OBJECT_ID;
            _ut_remove_switch_tunnel_count = 0;
            _ut_tam_list.clear();
            _ut_tam_list_writes = 0;
            _ut_tam_list_fail_next = false;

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

    // Every owner's TAM object is written as one sorted union, so registering
    // or unregistering one owner keeps the others bound.
    TEST_F(SwitchOrchTest, TamRegistryWritesUnionOfOwners)
    {
        _hook_sai_apis();
        initSwitchOrch();

        const sai_object_id_t csig = 0x30, hftel = 0x10, sflow = 0x20;
        ASSERT_TRUE(gSwitchOrch->registerTamObject("CsigOrch", csig));
        EXPECT_EQ(_ut_tam_list, vector<sai_object_id_t>({csig}));
        ASSERT_TRUE(gSwitchOrch->registerTamObject("HFTelOrch", hftel));
        ASSERT_TRUE(gSwitchOrch->registerTamObject("SflowDropMonitor", sflow));
        EXPECT_EQ(_ut_tam_list, vector<sai_object_id_t>({hftel, sflow, csig}));

        ASSERT_TRUE(gSwitchOrch->unregisterTamObject("SflowDropMonitor"));
        EXPECT_EQ(_ut_tam_list, vector<sai_object_id_t>({hftel, csig}));

        // Re-registering an owner replaces its object.
        ASSERT_TRUE(gSwitchOrch->registerTamObject("CsigOrch", 0x40));
        EXPECT_EQ(_ut_tam_list, vector<sai_object_id_t>({hftel, 0x40}));

        ASSERT_TRUE(gSwitchOrch->unregisterTamObject("CsigOrch"));
        ASSERT_TRUE(gSwitchOrch->unregisterTamObject("HFTelOrch"));
        EXPECT_TRUE(_ut_tam_list.empty());

        _unhook_sai_apis();
    }

    // A failed SAI write leaves the registry as it was, so the next write
    // neither includes the rejected owner nor drops the retained one.
    TEST_F(SwitchOrchTest, TamRegistryRollsBackOnSaiFailure)
    {
        _hook_sai_apis();
        initSwitchOrch();

        ASSERT_TRUE(gSwitchOrch->registerTamObject("HFTelOrch", 0x10));

        _ut_tam_list_fail_next = true;
        EXPECT_FALSE(gSwitchOrch->registerTamObject("CsigOrch", 0x30));
        EXPECT_EQ(_ut_tam_list, vector<sai_object_id_t>({0x10}));

        _ut_tam_list_fail_next = true;
        EXPECT_FALSE(gSwitchOrch->unregisterTamObject("HFTelOrch"));

        ASSERT_TRUE(gSwitchOrch->registerTamObject("SflowDropMonitor", 0x20));
        EXPECT_EQ(_ut_tam_list, vector<sai_object_id_t>({0x10, 0x20}));

        _unhook_sai_apis();
    }

    TEST_F(SwitchOrchTest, TamRegistryIgnoresNullObjectAndUnknownOwner)
    {
        _hook_sai_apis();
        initSwitchOrch();

        EXPECT_FALSE(gSwitchOrch->registerTamObject("CsigOrch", SAI_NULL_OBJECT_ID));
        EXPECT_TRUE(gSwitchOrch->unregisterTamObject("CsigOrch"));
        EXPECT_EQ(_ut_tam_list_writes, 0);

        _unhook_sai_apis();
    }
}
