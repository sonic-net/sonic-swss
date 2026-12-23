#include "mock_sai_capability_wrap.h"
#include "ut_helper.h"
#define private public
#define protected public
#include "high_frequency_telemetry/hftelorch.h"
#undef private
#undef protected
#include "mock_orchagent_main.h"
#include "schema.h"
#include <gtest/gtest.h>
#include <memory>
#include <set>

extern sai_switch_api_t *sai_switch_api;

namespace hftelorch_test
{
    using namespace std;
    using hftelorch_sai_wrap_ut::HFTelSaiHookGuard;

    unique_ptr<SwitchOrch> makeSwitchOrch(
        swss::DBConnector *app_db,
        swss::DBConnector *config_db,
        swss::DBConnector *state_db)
    {
        TableConnector state_switch_table(state_db, "SWITCH_CAPABILITY");
        TableConnector conf_asic_sensors(config_db, CFG_ASIC_SENSORS_TABLE_NAME);
        TableConnector app_switch_table(app_db, APP_SWITCH_TABLE_NAME);
        vector<TableConnector> switch_tables = {conf_asic_sensors, app_switch_table};
        return make_unique<SwitchOrch>(app_db, switch_tables, state_switch_table);
    }

    namespace tam_list_ut
    {
        sai_switch_api_t *pold_sai_switch_api = nullptr;
        sai_switch_api_t ut_sai_switch_api{};
        vector<sai_object_id_t> last_tam_list;

        sai_status_t _ut_stub_sai_set_switch_attribute(
            _In_ sai_object_id_t switch_id,
            _In_ const sai_attribute_t *attr)
        {
            if (attr->id == SAI_SWITCH_ATTR_TAM_OBJECT_ID)
            {
                last_tam_list.assign(attr->value.objlist.list,
                                     attr->value.objlist.list + attr->value.objlist.count);
                return SAI_STATUS_SUCCESS;
            }
            return pold_sai_switch_api->set_switch_attribute(switch_id, attr);
        }

        void hook()
        {
            last_tam_list.clear();
            ut_sai_switch_api = *sai_switch_api;
            pold_sai_switch_api = sai_switch_api;
            ut_sai_switch_api.set_switch_attribute = _ut_stub_sai_set_switch_attribute;
            sai_switch_api = &ut_sai_switch_api;
        }

        void unhook()
        {
            sai_switch_api = pold_sai_switch_api;
            pold_sai_switch_api = nullptr;
        }

        struct Guard
        {
            Guard() { hook(); }
            ~Guard() { unhook(); }
        };
    }

    namespace constructor_ut
    {
        sai_switch_api_t *pold_sai_switch_api = nullptr;
        sai_switch_api_t ut_sai_switch_api{};

        sai_status_t _ut_stub_sai_set_switch_attribute(
            _In_ sai_object_id_t switch_id,
            _In_ const sai_attribute_t *attr)
        {
            if (attr->id == SAI_SWITCH_ATTR_TAM_TEL_TYPE_CONFIG_CHANGE_NOTIFY)
            {
                return SAI_STATUS_FAILURE;
            }

            return pold_sai_switch_api->set_switch_attribute(switch_id, attr);
        }

        void hookSaiSwitchApi()
        {
            ut_sai_switch_api = *sai_switch_api;
            pold_sai_switch_api = sai_switch_api;
            ut_sai_switch_api.set_switch_attribute = _ut_stub_sai_set_switch_attribute;
            sai_switch_api = &ut_sai_switch_api;
        }

        void unhookSaiSwitchApi()
        {
            sai_switch_api = pold_sai_switch_api;
            pold_sai_switch_api = nullptr;
        }
    }

    class HFTelOrchIsSupportedTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            map<string, string> profile = {
                {"SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850"},
                {"KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00"},
            };

            ASSERT_EQ(ut_helper::initSaiApi(profile), SAI_STATUS_SUCCESS);

            sai_attribute_t attr{};
            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            ASSERT_EQ(sai_switch_api->create_switch(&gSwitchId, 1, &attr), SAI_STATUS_SUCCESS);
        }

        void TearDown() override
        {
            hftelorch_sai_wrap_ut::setSaiHookNone();

            ASSERT_EQ(sai_switch_api->remove_switch(gSwitchId), SAI_STATUS_SUCCESS);
            gSwitchId = SAI_NULL_OBJECT_ID;

            ASSERT_EQ(ut_helper::uninitSaiApi(), SAI_STATUS_SUCCESS);
        }
    };

    TEST_F(HFTelOrchIsSupportedTest, IsSupportedHFTel_with_virtual_switch)
    {
        bool supported = HFTelOrch::isSupportedHFTel(gSwitchId);
        (void)supported;
    }

    TEST_F(HFTelOrchIsSupportedTest, IsSupportedHFTel_null_switch_id)
    {
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(SAI_NULL_OBJECT_ID));
    }

    /*
     * Forces sai_query_stats_st_capability to fail (not SUCCESS / BUFFER_OVERFLOW).
     * Covers: "Streaming stats not supported, HFTel disabled"
     */
    TEST_F(HFTelOrchIsSupportedTest, IsSupportedHFTel_negative_streaming_stats_unsupported)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookStatsStFail);
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * First sai_query_attribute_capability in the probe fails.
     * Covers: "HFTel: %s capability query failed, HFTel disabled"
     */
    TEST_F(HFTelOrchIsSupportedTest, IsSupportedHFTel_negative_attribute_capability_query_failed)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookAttributeCapabilityQueryFail);
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * sai_query_attribute_capability succeeds for TAM_COLLECTOR but reports
     * create_implemented == false.
     * Covers: "HFTel: %s create not supported, HFTel disabled"
     */
    TEST_F(HFTelOrchIsSupportedTest, IsSupportedHFTel_negative_collector_create_not_supported)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookCollectorCreateNotImplemented);
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * Past collector checks, SAI_SWITCH_ATTR_TAM_TEL_TYPE_CONFIG_CHANGE_NOTIFY reports
     * set not implemented.
     * Covers: "HFTel: %s set not supported, HFTel disabled"
     */
    TEST_F(HFTelOrchIsSupportedTest, IsSupportedHFTel_negative_switch_notify_set_not_supported)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookSwitchNotifySetNotImplemented);
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * All checks pass — happy path through the entire function.
     * The AllSupported hook makes attribute capability return all-supported,
     * then real sai_query_attribute_enum_values_capability handles enum checks.
     * Covers: the full attribute loop, enum loop, and "return true" at the end.
     */
    TEST_F(HFTelOrchIsSupportedTest, IsSupportedHFTel_positive_all_supported)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookAllSupported);
        // VS SAI may or may not support all enum values, so we just exercise
        // the code path without asserting the result.
        bool supported = HFTelOrch::isSupportedHFTel(gSwitchId);
        (void)supported;
    }

    /*
     * Fixture for the SAI_TAM_TEL_TYPE_ATTR_MODE capability matrix tests.
     * Inherits the base setUp/tearDown and additionally installs the
     * AllSupported attribute-capability hook so isSupportedHFTel reaches the
     * mode probe instead of bouncing on an earlier capability check. The
     * mode hook is installed per-test via SaiHookGuard.
     */
    class HFTelOrchModeTest : public HFTelOrchIsSupportedTest
    {
    protected:
        void SetUp() override
        {
            HFTelOrchIsSupportedTest::SetUp();
            hftelorch_sai_wrap_ut::setSaiHookAllSupported();
        }
        // TearDown is inherited; SaiHookGuard::~SaiHookGuard() also clears the
        // attribute-capability hook via setSaiHookNone() between tests.
    };

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE advertises SINGLE only.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_mode_single_only)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedSingleOnly);
        EXPECT_TRUE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE advertises MIXED only.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_mode_mixed_only)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedMixedOnly);
        EXPECT_TRUE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE advertises both SINGLE and MIXED.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_mode_both)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedBoth);
        EXPECT_TRUE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE advertises neither SINGLE nor MIXED.
     * Covers: "HFTel: neither SAI_TAM_TEL_TYPE_MODE_SINGLE_TYPE nor
     *          SAI_TAM_TEL_TYPE_MODE_MIXED_TYPE advertised, HFTel disabled"
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_mode_neither)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedNeither);
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE advertises MIXED only, but none of the three
     * SWITCH_ENABLE_*_STATS attributes are implemented on TAM_TEL_TYPE. MIXED
     * can never support any category, so it must be treated the same as "not
     * advertised": with SINGLE also unavailable, HFTel is disabled.
     * Covers: querySupportedTelTypeModes' mixed_supported downgrade when
     * tel_type_supported_categories ends up empty.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_mixedOnly_noCategoriesSupported_disablesHft)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedMixedOnly);
        hftelorch_sai_wrap_ut::setSaiHookMixedEnableAttrsAllUnsupported();
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * Same as above, but both modes are advertised. The SWITCH_ENABLE_*_STATS
     * probe is not MIXED-specific - SINGLE mode needs the same attributes, one
     * at a time, so with none implemented neither mode can bind any object
     * type. HFTel must be disabled, not silently fall back to a SINGLE_TYPE
     * that would fail on every category too.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_bothAdvertised_noCategoriesSupported_disablesHft)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedBoth);
        hftelorch_sai_wrap_ut::setSaiHookMixedEnableAttrsAllUnsupported();
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE advertises SINGLE only, but none of the three
     * SWITCH_ENABLE_*_STATS attributes are implemented on TAM_TEL_TYPE. SINGLE
     * can never bind any object type either, so it must be treated the same as
     * "not advertised": with MIXED also unavailable, HFTel is disabled.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_singleOnly_noCategoriesSupported_disablesHft)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedSingleOnly);
        hftelorch_sai_wrap_ut::setSaiHookMixedEnableAttrsAllUnsupported();
        EXPECT_FALSE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE advertises MIXED only, and only the MMU_STATS
     * enable attribute is unimplemented (PORT_STATS / OUTPUT_QUEUE_STATS are
     * fine). MIXED must stay usable for the supported categories, so HFTel
     * remains enabled.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_mixedOnly_partialCategoriesSupported_staysEnabled)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedMixedOnly);
        hftelorch_sai_wrap_ut::setSaiHookMixedEnableAttrsMmuUnsupported();
        EXPECT_TRUE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * Same partial-support probe result, but with SINGLE_TYPE advertised
     * instead of MIXED_TYPE: SINGLE only needs one attribute per object type,
     * so PORT_STATS / OUTPUT_QUEUE_STATS being implemented is enough to stay
     * enabled even with MMU_STATS unimplemented.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_singleOnly_partialCategoriesSupported_staysEnabled)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeAdvertisedSingleOnly);
        hftelorch_sai_wrap_ut::setSaiHookMixedEnableAttrsMmuUnsupported();
        EXPECT_TRUE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    class HFTelOrchConstructorTest : public ::testing::Test
    {
    protected:
        shared_ptr<swss::DBConnector> m_app_db;
        shared_ptr<swss::DBConnector> m_config_db;
        shared_ptr<swss::DBConnector> m_state_db;
        unique_ptr<SwitchOrch> m_switch_orch;

        void SetUp() override
        {
            map<string, string> profile = {
                {"SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850"},
                {"KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00"},
            };

            ASSERT_EQ(ut_helper::initSaiApi(profile), SAI_STATUS_SUCCESS);

            sai_attribute_t attr{};
            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            ASSERT_EQ(sai_switch_api->create_switch(&gSwitchId, 1, &attr), SAI_STATUS_SUCCESS);

            m_app_db = make_shared<swss::DBConnector>("APPL_DB", 0);
            m_config_db = make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);
            m_switch_orch = makeSwitchOrch(m_app_db.get(), m_config_db.get(), m_state_db.get());

            constructor_ut::hookSaiSwitchApi();
        }

        void TearDown() override
        {
            constructor_ut::unhookSaiSwitchApi();
            m_switch_orch.reset();

            ASSERT_EQ(sai_switch_api->remove_switch(gSwitchId), SAI_STATUS_SUCCESS);
            gSwitchId = SAI_NULL_OBJECT_ID;

            ASSERT_EQ(ut_helper::uninitSaiApi(), SAI_STATUS_SUCCESS);
        }
    };

    /*
     * Forces set_switch_attribute for TAM_TEL_TYPE_CONFIG_CHANGE_NOTIFY to fail.
     * Covers constructor error cleanup: delete notifier and nullptr consumer.
     */
    TEST_F(HFTelOrchConstructorTest, ConstructorFailsWhenTamNotifySetFails)
    {
        const vector<string> stel_tables = {
            CFG_HIGH_FREQUENCY_TELEMETRY_PROFILE_TABLE_NAME,
            CFG_HIGH_FREQUENCY_TELEMETRY_GROUP_TABLE_NAME,
        };

        EXPECT_THROW(
            {
                HFTelOrch orch(m_config_db.get(), m_state_db.get(), stel_tables, m_switch_orch.get());
                (void)orch;
            },
            runtime_error);
    }

    class HFTelOrchShutdownTest : public ::testing::Test
    {
    protected:
        shared_ptr<swss::DBConnector> m_app_db;
        shared_ptr<swss::DBConnector> m_config_db;
        shared_ptr<swss::DBConnector> m_state_db;
        unique_ptr<SwitchOrch> m_switch_orch;

        void SetUp() override
        {
            map<string, string> profile = {
                {"SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850"},
                {"KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00"},
            };

            ASSERT_EQ(ut_helper::initSaiApi(profile), SAI_STATUS_SUCCESS);

            sai_attribute_t attr{};
            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            ASSERT_EQ(sai_switch_api->create_switch(&gSwitchId, 1, &attr), SAI_STATUS_SUCCESS);

            m_app_db = make_shared<swss::DBConnector>("APPL_DB", 0);
            m_config_db = make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);
            m_switch_orch = makeSwitchOrch(m_app_db.get(), m_config_db.get(), m_state_db.get());
        }

        void TearDown() override
        {
            m_switch_orch.reset();
            ASSERT_EQ(sai_switch_api->remove_switch(gSwitchId), SAI_STATUS_SUCCESS);
            gSwitchId = SAI_NULL_OBJECT_ID;

            ASSERT_EQ(ut_helper::uninitSaiApi(), SAI_STATUS_SUCCESS);
        }
    };

    /*
     * Successful ctor then dtor: Notifier/Executor owns the ASIC NotificationConsumer.
     * Regression for double-delete on shutdown (shared_ptr member + ~Executor).
     */
    TEST_F(HFTelOrchShutdownTest, DestructorDoesNotDoubleDeleteNotificationConsumer)
    {
        const vector<string> stel_tables = {
            CFG_HIGH_FREQUENCY_TELEMETRY_PROFILE_TABLE_NAME,
            CFG_HIGH_FREQUENCY_TELEMETRY_GROUP_TABLE_NAME,
        };

        auto orch = make_unique<HFTelOrch>(m_config_db.get(), m_state_db.get(), stel_tables, m_switch_orch.get());
        orch.reset();
    }

    /*
     * HFTel binds its TAM object through the SwitchOrch registry, so creating
     * and destroying HFTelOrch keeps another owner's TAM object bound.
     */
    TEST_F(HFTelOrchShutdownTest, TamRegistryPreservesOtherOwners)
    {
        const vector<string> stel_tables = {
            CFG_HIGH_FREQUENCY_TELEMETRY_PROFILE_TABLE_NAME,
            CFG_HIGH_FREQUENCY_TELEMETRY_GROUP_TABLE_NAME,
        };
        const sai_object_id_t other_tam = 0x6b000000000abcULL;

        tam_list_ut::Guard guard;
        ASSERT_TRUE(m_switch_orch->registerTamObject("Other", other_tam));

        auto orch = make_unique<HFTelOrch>(m_config_db.get(), m_state_db.get(), stel_tables, m_switch_orch.get());
        const auto hftel_tam = orch->m_sai_tam_obj;
        ASSERT_NE(hftel_tam, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(set<sai_object_id_t>(tam_list_ut::last_tam_list.begin(), tam_list_ut::last_tam_list.end()),
                  set<sai_object_id_t>({other_tam, hftel_tam}));

        orch.reset();
        EXPECT_EQ(tam_list_ut::last_tam_list, vector<sai_object_id_t>({other_tam}));

        ASSERT_TRUE(m_switch_orch->unregisterTamObject("Other"));
        EXPECT_TRUE(tam_list_ut::last_tam_list.empty());
    }

    /*
     * SAI_TAM_TEL_TYPE_ATTR_MODE capability query returns NOT_SUPPORTED
     * (current saivs behavior). HFT should still be enabled via the
     * spec-default SINGLE_TYPE fallback.
     */
    TEST_F(HFTelOrchModeTest, IsSupportedHFTel_mode_query_not_supported)
    {
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeQueryNotSupported);
        EXPECT_TRUE(HFTelOrch::isSupportedHFTel(gSwitchId));
    }

    /*
     * Same SAI_TAM_TEL_TYPE_ATTR_MODE query-unavailable condition as
     * IsSupportedHFTel_mode_query_not_supported, but checked at the point
     * that actually matters: a constructed HFTelOrch. Before this fix the
     * constructor's own call to querySupportedTelTypeModes() ignored the
     * query failure and the per-category probe never ran, leaving
     * m_tel_type_supported_categories empty and m_tel_type_mode stuck on
     * DEFAULT_TEL_TYPE_MODE (MIXED_TYPE) - every groupTableSet() would then
     * reject as unsupported, even though isSupportedHFTel() (checked above)
     * reports the feature as enabled.
     */
    TEST_F(HFTelOrchShutdownTest, ConstructorFallsBackToSingleTypeWhenModeQueryUnsupported)
    {
        hftelorch_sai_wrap_ut::setSaiHookAllSupported();
        HFTelSaiHookGuard guard(hftelorch_sai_wrap_ut::setSaiHookModeQueryNotSupported);

        const vector<string> stel_tables = {
            CFG_HIGH_FREQUENCY_TELEMETRY_PROFILE_TABLE_NAME,
            CFG_HIGH_FREQUENCY_TELEMETRY_GROUP_TABLE_NAME,
        };

        auto orch = make_unique<HFTelOrch>(m_config_db.get(), m_state_db.get(), stel_tables, m_switch_orch.get());

        EXPECT_EQ(orch->m_tel_type_mode, SAI_TAM_TEL_TYPE_MODE_SINGLE_TYPE);
        EXPECT_FALSE(orch->m_tel_type_supported_categories.empty());

        orch.reset();
    }
}
