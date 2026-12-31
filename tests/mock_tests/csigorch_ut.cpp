#define private public // make Directory::m_values available to clean it.
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#include "ut_helper.h"
#include "mock_orchagent_main.h"
#include "mock_table.h"
#include "mock_sai_capability_wrap.h"
#define private public
#include "csigorch.h"
#undef private

#if SAI_API_VERSION >= SAI_VERSION(1, 18, 0)

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace csigorch_test
{
    using namespace std;

    struct PortIntState
    {
        uint16_t metadata = 0;
        bool intDelete = false;
    };

    struct SaiState
    {
        sai_object_id_t nextOid = 0x6c00000000000001ULL;
        vector<string> tamIntOps;
        map<sai_object_id_t, vector<sai_attribute_t>> tamIntAttrs;
        sai_status_t createTamIntStatus = SAI_STATUS_SUCCESS;

        set<sai_object_id_t> tams;
        map<sai_object_id_t, vector<sai_object_id_t>> tamIntLists;
        sai_status_t createTamStatus = SAI_STATUS_SUCCESS;

        vector<sai_object_id_t> switchTamList;
        sai_status_t switchTamListStatus = SAI_STATUS_SUCCESS;

        uint8_t maxTimers = 1;
        vector<uint32_t> intervals = {128, 256};

        map<sai_object_id_t, PortIntState> ports;
        sai_status_t intDeleteSetStatus = SAI_STATUS_SUCCESS;
    };

    SaiState g_sai;

    sai_tam_api_t ut_sai_tam_api;
    sai_tam_api_t *pold_sai_tam_api;
    sai_switch_api_t ut_sai_switch_api;
    sai_switch_api_t *pold_sai_switch_api;
    sai_port_api_t ut_sai_port_api;
    sai_port_api_t *pold_sai_port_api;

    sai_status_t _ut_create_tam_int(
        sai_object_id_t *oid, sai_object_id_t, uint32_t count, const sai_attribute_t *attrs)
    {
        if (g_sai.createTamIntStatus != SAI_STATUS_SUCCESS)
        {
            return g_sai.createTamIntStatus;
        }
        *oid = g_sai.nextOid++;
        g_sai.tamIntAttrs[*oid] = vector<sai_attribute_t>(attrs, attrs + count);
        g_sai.tamIntOps.push_back("create:" + to_string(*oid));
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_remove_tam_int(sai_object_id_t oid)
    {
        g_sai.tamIntAttrs.erase(oid);
        g_sai.tamIntOps.push_back("remove:" + to_string(oid));
        return SAI_STATUS_SUCCESS;
    }

    vector<sai_object_id_t> objectList(const sai_attribute_t &attr)
    {
        return vector<sai_object_id_t>(attr.value.objlist.list,
                                       attr.value.objlist.list + attr.value.objlist.count);
    }

    sai_status_t _ut_create_tam(
        sai_object_id_t *oid, sai_object_id_t, uint32_t count, const sai_attribute_t *attrs)
    {
        if (g_sai.createTamStatus != SAI_STATUS_SUCCESS)
        {
            return g_sai.createTamStatus;
        }
        *oid = g_sai.nextOid++;
        g_sai.tams.insert(*oid);
        for (uint32_t i = 0; i < count; ++i)
        {
            if (attrs[i].id == SAI_TAM_ATTR_INT_OBJECTS_LIST)
            {
                g_sai.tamIntLists[*oid] = objectList(attrs[i]);
            }
        }
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_set_tam_attribute(sai_object_id_t oid, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_TAM_ATTR_INT_OBJECTS_LIST)
        {
            g_sai.tamIntLists[oid] = objectList(*attr);
        }
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_remove_tam(sai_object_id_t oid)
    {
        g_sai.tams.erase(oid);
        g_sai.tamIntLists.erase(oid);
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_get_switch_attribute(sai_object_id_t switch_id, uint32_t count, sai_attribute_t *attrs)
    {
        if (count == 1 && attrs[0].id == SAI_SWITCH_ATTR_MAX_CSIG_TIMERS)
        {
            attrs[0].value.u8 = g_sai.maxTimers;
            return SAI_STATUS_SUCCESS;
        }
        if (count == 1 && attrs[0].id == SAI_SWITCH_ATTR_CSIG_BW_TIME_INTERVAL_IN_USEC)
        {
            auto &list = attrs[0].value.u32list;
            const auto needed = static_cast<uint32_t>(g_sai.intervals.size());
            if (list.count < needed)
            {
                list.count = needed;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            copy(g_sai.intervals.begin(), g_sai.intervals.end(), list.list);
            list.count = needed;
            return SAI_STATUS_SUCCESS;
        }
        return pold_sai_switch_api->get_switch_attribute(switch_id, count, attrs);
    }

    sai_status_t _ut_set_switch_attribute(sai_object_id_t switch_id, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_SWITCH_ATTR_TAM_OBJECT_ID)
        {
            if (g_sai.switchTamListStatus != SAI_STATUS_SUCCESS)
            {
                return g_sai.switchTamListStatus;
            }
            g_sai.switchTamList = objectList(*attr);
            return SAI_STATUS_SUCCESS;
        }
        return pold_sai_switch_api->set_switch_attribute(switch_id, attr);
    }

    sai_status_t _ut_get_port_attribute(sai_object_id_t port_id, uint32_t count, sai_attribute_t *attrs)
    {
        if (count == 2 && attrs[0].id == SAI_PORT_ATTR_INT_METADATA &&
            attrs[1].id == SAI_PORT_ATTR_INT_DELETE)
        {
            const auto &state = g_sai.ports[port_id];
            attrs[0].value.u16 = state.metadata;
            attrs[1].value.booldata = state.intDelete;
            return SAI_STATUS_SUCCESS;
        }
        return pold_sai_port_api->get_port_attribute(port_id, count, attrs);
    }

    sai_status_t _ut_set_port_attribute(sai_object_id_t port_id, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_PORT_ATTR_INT_METADATA)
        {
            g_sai.ports[port_id].metadata = attr->value.u16;
            return SAI_STATUS_SUCCESS;
        }
        if (attr->id == SAI_PORT_ATTR_INT_DELETE)
        {
            if (g_sai.intDeleteSetStatus != SAI_STATUS_SUCCESS)
            {
                return g_sai.intDeleteSetStatus;
            }
            g_sai.ports[port_id].intDelete = attr->value.booldata;
            return SAI_STATUS_SUCCESS;
        }
        return pold_sai_port_api->set_port_attribute(port_id, attr);
    }

    void _hook_sai_apis()
    {
        ut_sai_tam_api = *sai_tam_api;
        pold_sai_tam_api = sai_tam_api;
        ut_sai_tam_api.create_tam_int = _ut_create_tam_int;
        ut_sai_tam_api.remove_tam_int = _ut_remove_tam_int;
        ut_sai_tam_api.create_tam = _ut_create_tam;
        ut_sai_tam_api.set_tam_attribute = _ut_set_tam_attribute;
        ut_sai_tam_api.remove_tam = _ut_remove_tam;
        sai_tam_api = &ut_sai_tam_api;

        ut_sai_switch_api = *sai_switch_api;
        pold_sai_switch_api = sai_switch_api;
        ut_sai_switch_api.get_switch_attribute = _ut_get_switch_attribute;
        ut_sai_switch_api.set_switch_attribute = _ut_set_switch_attribute;
        sai_switch_api = &ut_sai_switch_api;

        ut_sai_port_api = *sai_port_api;
        pold_sai_port_api = sai_port_api;
        ut_sai_port_api.get_port_attribute = _ut_get_port_attribute;
        ut_sai_port_api.set_port_attribute = _ut_set_port_attribute;
        sai_port_api = &ut_sai_port_api;
    }

    void _unhook_sai_apis()
    {
        sai_tam_api = pold_sai_tam_api;
        sai_switch_api = pold_sai_switch_api;
        sai_port_api = pold_sai_port_api;
    }

    // Compact tags and the ABW/ABWC signals are supported; wide tags and the
    // delay/NQD signals are not.
    sai_status_t csigEnumValues(
        sai_object_id_t, sai_object_type_t objectType, sai_attr_id_t attrId, sai_s32_list_t *values)
    {
        vector<int32_t> supported;
        if (objectType == SAI_OBJECT_TYPE_TAM_INT && attrId == SAI_TAM_INT_ATTR_TYPE)
        {
            supported = {SAI_TAM_INT_TYPE_CSIG_COMPACT};
        }
        else if (objectType == SAI_OBJECT_TYPE_TAM_INT && attrId == SAI_TAM_INT_ATTR_CSIG_SIGNAL_TYPE)
        {
            supported = {SAI_CSIG_SIGNAL_TYPE_ABW, SAI_CSIG_SIGNAL_TYPE_ABWC};
        }
        else
        {
            return SAI_STATUS_NOT_SUPPORTED;
        }
        if (values->count < supported.size())
        {
            values->count = static_cast<uint32_t>(supported.size());
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        copy(supported.begin(), supported.end(), values->list);
        values->count = static_cast<uint32_t>(supported.size());
        return SAI_STATUS_SUCCESS;
    }

    bool allAttributesImplemented(sai_object_type_t, sai_attr_id_t, sai_attr_capability_t *cap, sai_status_t *status)
    {
        cap->create_implemented = true;
        cap->get_implemented = true;
        cap->set_implemented = true;
        *status = SAI_STATUS_SUCCESS;
        return true;
    }

    bool noAttributesImplemented(sai_object_type_t, sai_attr_id_t, sai_attr_capability_t *cap, sai_status_t *status)
    {
        cap->create_implemented = false;
        cap->get_implemented = false;
        cap->set_implemented = false;
        *status = SAI_STATUS_SUCCESS;
        return true;
    }

    bool allButDBitImplemented(sai_object_type_t objectType, sai_attr_id_t attrId,
                               sai_attr_capability_t *cap, sai_status_t *status)
    {
        allAttributesImplemented(objectType, attrId, cap, status);
        if (objectType == SAI_OBJECT_TYPE_TAM_INT && attrId == SAI_TAM_INT_ATTR_CSIG_D_BIT)
        {
            cap->create_implemented = false;
        }
        return true;
    }

    const vector<FieldValueTuple> ABWC_COMPACT = {
        {"tag_type", "compact"},
        {"signal_type", "abwc"},
        {"quant_bands", "4"},
        {"quant_band_ids@", "0,1,2,3"},
        {"quant_band_ranges@", "0-24,25-49,50-74,75-100"},
    };

    const vector<FieldValueTuple> ABW_COMPACT = {
        {"tag_type", "compact"},
        {"signal_type", "abw"},
        {"bw_time_interval", "128"},
        {"quant_bands", "2"},
        {"quant_band_ids@", "0,1"},
        {"quant_band_ranges@", "0-24999999999,25000000000-18446744073709551615"},
    };

    vector<FieldValueTuple> withField(vector<FieldValueTuple> values, const string &field, const string &value)
    {
        for (auto &fv : values)
        {
            if (fvField(fv) == field)
            {
                fvValue(fv) = value;
                return values;
            }
        }
        values.emplace_back(field, value);
        return values;
    }

    class CsigOrchTest : public ::testing::Test
    {
    public:
        CsigOrchTest()
        {
            appDb = make_shared<swss::DBConnector>("APPL_DB", 0);
            configDb = make_shared<swss::DBConnector>("CONFIG_DB", 0);
            stateDb = make_shared<swss::DBConnector>("STATE_DB", 0);
            chassisAppDb = make_shared<swss::DBConnector>("CHASSIS_APP_DB", 0);
        }

        void SetUp() override
        {
            g_sai = SaiState();

            map<string, string> profile = {
                {"SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850"},
                {"KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00"},
            };
            ASSERT_EQ(ut_helper::initSaiApi(profile), SAI_STATUS_SUCCESS);

            sai_attribute_t attr;
            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;
            ASSERT_EQ(sai_switch_api->create_switch(&gSwitchId, 1, &attr), SAI_STATUS_SUCCESS);

            initOrchs();
            initPorts();
            _hook_sai_apis();
        }

        void TearDown() override
        {
            m_csig.reset();
            _unhook_sai_apis();

            reverse(m_resources.begin(), m_resources.end());
            for (auto *orch : m_resources)
            {
                delete orch;
            }
            m_resources.clear();
            gSwitchOrch = nullptr;
            gPortsOrch = nullptr;
            gBufferOrch = nullptr;
            gCrmOrch = nullptr;
            Portal::DirectoryInternal::clear(gDirectory);

            ASSERT_EQ(sai_switch_api->remove_switch(gSwitchId), SAI_STATUS_SUCCESS);
            gSwitchId = SAI_NULL_OBJECT_ID;
            ASSERT_EQ(ut_helper::uninitSaiApi(), SAI_STATUS_SUCCESS);
            ::testing_db::reset();
        }

        void createCsigOrch(sai_cap_ut::AttrCapabilityOverride capability = allAttributesImplemented)
        {
            sai_cap_ut::AttrCapabilityOverrideGuard capabilityGuard(capability);
            sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard enumGuard(csigEnumValues);
            const vector<string> tables = {
                CFG_CSIG_PROFILE_TABLE_NAME,
                CFG_CSIG_GLOBAL_TABLE_NAME,
                CFG_CSIG_PORT_TABLE_NAME,
            };
            m_csig = make_unique<CsigOrch>(configDb.get(), stateDb.get(), tables, gSwitchOrch, gPortsOrch);
        }

        Consumer *consumer(const string &table)
        {
            return dynamic_cast<Consumer *>(m_csig->getExecutor(table));
        }

        void apply(const string &table, const string &key, const string &op,
                   const vector<FieldValueTuple> &values = {})
        {
            consumer(table)->addToSync(KeyOpFieldsValuesTuple(key, op, values));
            static_cast<Orch *>(m_csig.get())->doTask();
        }

        void retry()
        {
            static_cast<Orch *>(m_csig.get())->doTask();
        }

        size_t pending(const string &table)
        {
            return consumer(table)->m_toSync.size();
        }

        string stateField(const string &table, const string &key, const string &field)
        {
            string value;
            Table(stateDb.get(), table).hget(key, field, value);
            return value;
        }

        sai_object_id_t profileOid(const string &name)
        {
            sai_object_id_t oid = SAI_NULL_OBJECT_ID;
            m_csig->getProfileOid(name, oid);
            return oid;
        }

        sai_object_id_t portOid(const string &alias)
        {
            Port port;
            EXPECT_TRUE(gPortsOrch->getPort(alias, port));
            return port.m_port_id;
        }

        shared_ptr<swss::DBConnector> appDb;
        shared_ptr<swss::DBConnector> configDb;
        shared_ptr<swss::DBConnector> stateDb;
        shared_ptr<swss::DBConnector> chassisAppDb;
        unique_ptr<CsigOrch> m_csig;

    private:
        void initOrchs()
        {
            TableConnector stateSwitchTable(stateDb.get(), "SWITCH_CAPABILITY");
            TableConnector appSwitchTable(appDb.get(), APP_SWITCH_TABLE_NAME);
            TableConnector confAsicSensors(configDb.get(), CFG_ASIC_SENSORS_TABLE_NAME);
            vector<TableConnector> switchTables = {confAsicSensors, appSwitchTable};
            ASSERT_EQ(gSwitchOrch, nullptr);
            gSwitchOrch = new SwitchOrch(appDb.get(), switchTables, stateSwitchTable);
            gDirectory.set(gSwitchOrch);
            m_resources.push_back(gSwitchOrch);

            const int portsorchBasePri = 40;
            vector<table_name_with_pri_t> portTables = {
                {APP_PORT_TABLE_NAME, portsorchBasePri + 5},
                {APP_VLAN_TABLE_NAME, portsorchBasePri + 2},
                {APP_VLAN_MEMBER_TABLE_NAME, portsorchBasePri},
                {APP_LAG_TABLE_NAME, portsorchBasePri + 4},
                {APP_LAG_MEMBER_TABLE_NAME, portsorchBasePri},
            };
            ASSERT_EQ(gPortsOrch, nullptr);
            gPortsOrch = new PortsOrch(appDb.get(), stateDb.get(), portTables, chassisAppDb.get());
            gDirectory.set(gPortsOrch);
            m_resources.push_back(gPortsOrch);

            vector<string> bufferTables = {
                APP_BUFFER_POOL_TABLE_NAME,
                APP_BUFFER_PROFILE_TABLE_NAME,
                APP_BUFFER_QUEUE_TABLE_NAME,
                APP_BUFFER_PG_TABLE_NAME,
                APP_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME,
                APP_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME,
            };
            gBufferOrch = new BufferOrch(appDb.get(), configDb.get(), stateDb.get(), bufferTables);
            gDirectory.set(gBufferOrch);
            m_resources.push_back(gBufferOrch);

            vector<string> flexCounterTables = {CFG_FLEX_COUNTER_TABLE_NAME};
            auto *flexCounterOrch = new FlexCounterOrch(configDb.get(), flexCounterTables);
            gDirectory.set(flexCounterOrch);
            m_resources.push_back(flexCounterOrch);

            ASSERT_EQ(gCrmOrch, nullptr);
            gCrmOrch = new CrmOrch(configDb.get(), CFG_CRM_TABLE_NAME);
            gDirectory.set(gCrmOrch);
            m_resources.push_back(gCrmOrch);
        }

        void initPorts()
        {
            auto portTable = Table(appDb.get(), APP_PORT_TABLE_NAME);
            auto ports = ut_helper::getInitialSaiPorts();
            for (const auto &port : ports)
            {
                portTable.set(port.first, port.second);
            }
            portTable.set("PortConfigDone", {{"count", to_string(ports.size())}});
            gPortsOrch->addExistingData(&portTable);
            static_cast<Orch *>(gPortsOrch)->doTask();
            portTable.set("PortInitDone", {{"lanes", "0"}});
            gPortsOrch->addExistingData(&portTable);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }

        vector<Orch *> m_resources;
    };

    TEST_F(CsigOrchTest, PublishesCapabilities)
    {
        createCsigOrch();

        Table capability(stateDb.get(), STATE_SWITCH_CAPABILITY_TABLE_NAME);
        auto field = [&](const string &name) {
            string value;
            capability.hget("switch", name, value);
            return value;
        };
        EXPECT_EQ(field("CSIG_TAM_INT_CAPABLE"), "true");
        EXPECT_EQ(field("CSIG_SWITCH_BIND_CAPABLE"), "true");
        EXPECT_EQ(field("CSIG_COMPACT_CAPABLE"), "true");
        EXPECT_EQ(field("CSIG_WIDE_CAPABLE"), "false");
        EXPECT_EQ(field("CSIG_SIGNAL_TYPES"), "ABW,ABWC");
        EXPECT_EQ(field("CSIG_D_BIT_CAPABLE"), "true");
        EXPECT_EQ(field("PORT_INT_DELETE_CAPABLE"), "true");
        EXPECT_EQ(field("PORT_INT_METADATA_CAPABLE"), "true");
        EXPECT_EQ(field("MAX_CSIG_TIMERS"), "1");
        EXPECT_EQ(field("CSIG_BW_TIME_INTERVAL_IN_USEC"), "128,256");
    }

    TEST_F(CsigOrchTest, UnsupportedPlatformCreatesNoObjects)
    {
        createCsigOrch(noAttributesImplemented);

        string value;
        Table(stateDb.get(), STATE_SWITCH_CAPABILITY_TABLE_NAME).hget("switch", "CSIG_TAM_INT_CAPABLE", value);
        EXPECT_EQ(value, "false");

        apply(CFG_CSIG_PROFILE_TABLE_NAME, "P", SET_COMMAND, ABWC_COMPACT);
        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "P"}});
        apply(CFG_CSIG_PORT_TABLE_NAME, "Ethernet0", SET_COMMAND, {{"int_metadata", "1"}});

        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "P", "status"), "unsupported");
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "unsupported");
        EXPECT_EQ(stateField(STATE_CSIG_PORT_TABLE_NAME, "Ethernet0", "status"), "unsupported");
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 0U);
        EXPECT_TRUE(g_sai.tamIntOps.empty());
        EXPECT_TRUE(g_sai.tams.empty());
        EXPECT_TRUE(g_sai.switchTamList.empty());
        EXPECT_TRUE(g_sai.ports.empty());
    }

    TEST_F(CsigOrchTest, ProfileCreateSuppliesBaseAndCsigAttributes)
    {
        createCsigOrch();
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND, ABWC_COMPACT);

        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "ready");
        const auto oid = profileOid("ABWC");
        ASSERT_EQ(g_sai.tamIntAttrs.count(oid), 1U);

        map<sai_attr_id_t, sai_attribute_t> attrs;
        for (const auto &attr : g_sai.tamIntAttrs[oid])
        {
            attrs[attr.id] = attr;
        }
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_TYPE).value.s32, static_cast<int32_t>(SAI_TAM_INT_TYPE_CSIG_COMPACT));
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_DEVICE_ID).value.u32, 0U);
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_INT_PRESENCE_TYPE).value.s32, static_cast<int32_t>(SAI_TAM_INT_PRESENCE_TYPE_ETH_TYPE));
        EXPECT_TRUE(attrs.at(SAI_TAM_INT_ATTR_INLINE).value.booldata);
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_ETH_TYPE_CODE_POINT).value.u16, 0x9900);
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_CSIG_SIGNAL_TYPE).value.s32, static_cast<int32_t>(SAI_CSIG_SIGNAL_TYPE_ABWC));
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_BW_TIME_INTERVAL).value.u32, 128U);
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_QUANT_BANDS).value.u32, 4U);
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_QUANT_BAND_ID).value.u16list.count, 4U);
        EXPECT_EQ(attrs.at(SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST).value.u64rangelist.count, 4U);
        EXPECT_EQ(attrs.count(SAI_TAM_INT_ATTR_CSIG_D_BIT), 1U);
        EXPECT_EQ(attrs.count(SAI_TAM_INT_ATTR_WIDE_QUANT_BASE_VALUE), 0U);
    }

    TEST_F(CsigOrchTest, ProfileOutsideCapabilitiesIsUnsupported)
    {
        createCsigOrch(allButDBitImplemented);
        const vector<vector<FieldValueTuple>> unsupported = {
            withField(ABWC_COMPACT, "tag_type", "wide"),
            withField(ABWC_COMPACT, "signal_type", "delay"),
            withField(ABWC_COMPACT, "bw_time_interval", "512"),
            withField(ABWC_COMPACT, "csig_d_bit", "true"),
        };
        for (size_t i = 0; i < unsupported.size(); ++i)
        {
            const auto name = "UNSUPPORTED" + to_string(i);
            apply(CFG_CSIG_PROFILE_TABLE_NAME, name, SET_COMMAND, unsupported[i]);
            EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, name, "status"), "unsupported") << name;
            EXPECT_FALSE(stateField(STATE_CSIG_PROFILE_TABLE_NAME, name, "reason").empty()) << name;
        }
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 0U);
        EXPECT_TRUE(g_sai.tamIntOps.empty());
    }

    TEST_F(CsigOrchTest, ProfileValidationRejectsInvalidValues)
    {
        createCsigOrch();
        const vector<vector<FieldValueTuple>> invalid = {
            withField(ABWC_COMPACT, "quant_bands", "3"),
            withField(ABWC_COMPACT, "quant_band_ranges@", "0-24,26-49,50-74,75-100"),
            withField(ABWC_COMPACT, "quant_band_ranges@", "0-24,25-49,50-74,75-99"),
            withField(ABWC_COMPACT, "unknown_field", "1"),
        };
        for (size_t i = 0; i < invalid.size(); ++i)
        {
            const auto name = "BAD" + to_string(i);
            apply(CFG_CSIG_PROFILE_TABLE_NAME, name, SET_COMMAND, invalid[i]);
            EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, name, "status"), "error") << name;
            EXPECT_FALSE(stateField(STATE_CSIG_PROFILE_TABLE_NAME, name, "reason").empty()) << name;
        }
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 0U);
        EXPECT_TRUE(g_sai.tamIntOps.empty());
    }

    TEST_F(CsigOrchTest, ProfileReplaceCreatesBeforeRemoving)
    {
        createCsigOrch();
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND, ABWC_COMPACT);
        const auto oldOid = profileOid("ABWC");

        // An unchanged profile is not reprogrammed.
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND, ABWC_COMPACT);
        EXPECT_EQ(g_sai.tamIntOps.size(), 1U);

        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND,
              withField(ABWC_COMPACT, "ether_type", "0x9901"));
        const auto newOid = profileOid("ABWC");
        EXPECT_NE(newOid, oldOid);
        EXPECT_EQ(g_sai.tamIntOps, vector<string>({
            "create:" + to_string(oldOid),
            "create:" + to_string(newOid),
            "remove:" + to_string(oldOid),
        }));
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "ready");

        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", DEL_COMMAND);
        EXPECT_EQ(profileOid("ABWC"), SAI_NULL_OBJECT_ID);
        EXPECT_TRUE(g_sai.tamIntAttrs.empty());
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "");
    }

    TEST_F(CsigOrchTest, ProfileWaitsForFreeBandwidthTimer)
    {
        createCsigOrch();
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABW128", SET_COMMAND, ABW_COMPACT);
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC256", SET_COMMAND,
              withField(ABWC_COMPACT, "bw_time_interval", "256"));

        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC256", "status"), "pending");
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 1U);
        EXPECT_EQ(profileOid("ABWC256"), SAI_NULL_OBJECT_ID);

        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABW128", DEL_COMMAND);
        retry();
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC256", "status"), "ready");
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 0U);
    }

    TEST_F(CsigOrchTest, ActiveProfileIsProtected)
    {
        createCsigOrch();
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND, ABWC_COMPACT);
        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "ABWC"}});
        const auto oid = profileOid("ABWC");

        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND,
              withField(ABWC_COMPACT, "ether_type", "0x9901"));
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "in-use");
        EXPECT_EQ(profileOid("ABWC"), oid);

        consumer(CFG_CSIG_PROFILE_TABLE_NAME)->m_toSync.clear();
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", DEL_COMMAND);
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "in-use");
        EXPECT_EQ(profileOid("ABWC"), oid);
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 1U);

        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "disabled"}, {"profiles@", "ABWC"}});
        retry();
        EXPECT_EQ(profileOid("ABWC"), SAI_NULL_OBJECT_ID);
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 0U);
    }

    TEST_F(CsigOrchTest, GlobalEnableAndDisable)
    {
        createCsigOrch();
        ASSERT_TRUE(gSwitchOrch->registerTamObject("HFTelOrch", 0x10));
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND, ABWC_COMPACT);
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABW", SET_COMMAND, ABW_COMPACT);

        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "ABWC"}});
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "active");
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "in-use");
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABW", "status"), "ready");
        const auto tam = m_csig->m_tamOid;
        ASSERT_EQ(g_sai.tams.count(tam), 1U);
        EXPECT_EQ(g_sai.tamIntLists[tam], vector<sai_object_id_t>({profileOid("ABWC")}));
        EXPECT_EQ(set<sai_object_id_t>(g_sai.switchTamList.begin(), g_sai.switchTamList.end()),
                  set<sai_object_id_t>({0x10, tam}));

        // Updating the selection reuses the registered CSIG TAM object
        // without rewriting the switch TAM object list.
        g_sai.switchTamListStatus = SAI_STATUS_INSUFFICIENT_RESOURCES;
        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "ABWC,ABW"}});
        g_sai.switchTamListStatus = SAI_STATUS_SUCCESS;
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "active");
        EXPECT_EQ(m_csig->m_tamOid, tam);
        EXPECT_EQ(g_sai.tamIntLists[tam], vector<sai_object_id_t>({profileOid("ABWC"), profileOid("ABW")}));
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "in-use");
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABW", "status"), "in-use");

        // Deselecting a profile returns it to ready.
        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "ABW"}});
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "ready");
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABW", "status"), "in-use");

        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "disabled"}, {"profiles@", "ABW"}});
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "disabled");
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABWC", "status"), "ready");
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "ABW", "status"), "ready");
        EXPECT_TRUE(g_sai.tams.empty());
        EXPECT_EQ(g_sai.switchTamList, vector<sai_object_id_t>({0x10}));
        EXPECT_NE(profileOid("ABWC"), SAI_NULL_OBJECT_ID);
        EXPECT_NE(profileOid("ABW"), SAI_NULL_OBJECT_ID);
    }

    TEST_F(CsigOrchTest, GlobalAllowsOneProfilePerTagAndSignal)
    {
        createCsigOrch();
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "A", SET_COMMAND, ABWC_COMPACT);
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "B", SET_COMMAND,
              withField(ABWC_COMPACT, "ether_type", "0x9901"));

        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "A,B"}});
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "error");
        EXPECT_EQ(pending(CFG_CSIG_GLOBAL_TABLE_NAME), 0U);
        EXPECT_TRUE(g_sai.tams.empty());
    }

    TEST_F(CsigOrchTest, GlobalRollsBackWhenSwitchBindFails)
    {
        createCsigOrch();
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND, ABWC_COMPACT);

        g_sai.switchTamListStatus = SAI_STATUS_INSUFFICIENT_RESOURCES;
        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "ABWC"}});
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "pending");
        EXPECT_EQ(m_csig->m_tamOid, SAI_NULL_OBJECT_ID);
        EXPECT_TRUE(g_sai.tams.empty());
        EXPECT_EQ(pending(CFG_CSIG_GLOBAL_TABLE_NAME), 1U);

        g_sai.switchTamListStatus = SAI_STATUS_SUCCESS;
        retry();
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "active");
        EXPECT_EQ(g_sai.switchTamList, vector<sai_object_id_t>({m_csig->m_tamOid}));
    }

    TEST_F(CsigOrchTest, FailureClassification)
    {
        createCsigOrch();

        g_sai.createTamIntStatus = SAI_STATUS_INSUFFICIENT_RESOURCES;
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "RETRY", SET_COMMAND, ABWC_COMPACT);
        EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, "RETRY", "status"), "pending");
        EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 1U);
        consumer(CFG_CSIG_PROFILE_TABLE_NAME)->m_toSync.clear();

        const vector<sai_status_t> permanent = {
            SAI_STATUS_NOT_SUPPORTED,
            SAI_STATUS_NOT_IMPLEMENTED,
            SAI_STATUS_INVALID_ATTRIBUTE_0 - 3,
            SAI_STATUS_INVALID_ATTR_VALUE_0 - 2,
            SAI_STATUS_ATTR_NOT_SUPPORTED_0 - 1,
            SAI_STATUS_ATTR_NOT_IMPLEMENTED_0,
        };
        for (size_t i = 0; i < permanent.size(); ++i)
        {
            const auto name = "REJECTED" + to_string(i);
            g_sai.createTamIntStatus = permanent[i];
            apply(CFG_CSIG_PROFILE_TABLE_NAME, name, SET_COMMAND, ABWC_COMPACT);
            EXPECT_EQ(stateField(STATE_CSIG_PROFILE_TABLE_NAME, name, "status"), "error") << name;
            EXPECT_EQ(pending(CFG_CSIG_PROFILE_TABLE_NAME), 0U) << name;
        }

        g_sai.createTamIntStatus = SAI_STATUS_SUCCESS;
        g_sai.createTamStatus = SAI_STATUS_ATTR_NOT_SUPPORTED_0;
        apply(CFG_CSIG_PROFILE_TABLE_NAME, "ABWC", SET_COMMAND, ABWC_COMPACT);
        apply(CFG_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", SET_COMMAND,
              {{"admin_status", "enabled"}, {"profiles@", "ABWC"}});
        EXPECT_EQ(stateField(STATE_CSIG_GLOBAL_TABLE_NAME, "GLOBAL", "status"), "error");
        EXPECT_EQ(pending(CFG_CSIG_GLOBAL_TABLE_NAME), 0U);
    }

    TEST_F(CsigOrchTest, PortWriteRollsBackMetadata)
    {
        createCsigOrch();
        const auto oid = portOid("Ethernet0");
        g_sai.ports[oid] = {7, false};

        g_sai.intDeleteSetStatus = SAI_STATUS_INSUFFICIENT_RESOURCES;
        apply(CFG_CSIG_PORT_TABLE_NAME, "Ethernet0", SET_COMMAND,
              {{"int_metadata", "5"}, {"int_delete", "true"}});
        EXPECT_EQ(g_sai.ports[oid].metadata, 7);
        EXPECT_FALSE(g_sai.ports[oid].intDelete);
        EXPECT_EQ(stateField(STATE_CSIG_PORT_TABLE_NAME, "Ethernet0", "status"), "pending");
        EXPECT_EQ(pending(CFG_CSIG_PORT_TABLE_NAME), 1U);

        g_sai.intDeleteSetStatus = SAI_STATUS_SUCCESS;
        retry();
        EXPECT_EQ(g_sai.ports[oid].metadata, 5);
        EXPECT_TRUE(g_sai.ports[oid].intDelete);
        EXPECT_EQ(stateField(STATE_CSIG_PORT_TABLE_NAME, "Ethernet0", "status"), "active");

        g_sai.intDeleteSetStatus = SAI_STATUS_ATTR_NOT_SUPPORTED_0;
        apply(CFG_CSIG_PORT_TABLE_NAME, "Ethernet4", SET_COMMAND, {{"int_delete", "true"}});
        EXPECT_EQ(stateField(STATE_CSIG_PORT_TABLE_NAME, "Ethernet4", "status"), "error");
        EXPECT_EQ(pending(CFG_CSIG_PORT_TABLE_NAME), 0U);
    }

    TEST_F(CsigOrchTest, PortDeleteRestoresDefaults)
    {
        createCsigOrch();
        const auto oid = portOid("Ethernet0");
        apply(CFG_CSIG_PORT_TABLE_NAME, "Ethernet0", SET_COMMAND,
              {{"int_metadata", "9"}, {"int_delete", "true"}});
        ASSERT_EQ(g_sai.ports[oid].metadata, 9);

        apply(CFG_CSIG_PORT_TABLE_NAME, "Ethernet0", DEL_COMMAND);
        EXPECT_EQ(g_sai.ports[oid].metadata, 0);
        EXPECT_FALSE(g_sai.ports[oid].intDelete);
        EXPECT_EQ(stateField(STATE_CSIG_PORT_TABLE_NAME, "Ethernet0", "status"), "");
        EXPECT_EQ(m_csig->m_portConfigs.count("Ethernet0"), 0U);

        // A port that no longer exists has nothing to restore.
        apply(CFG_CSIG_PORT_TABLE_NAME, "Ethernet999", DEL_COMMAND);
        EXPECT_EQ(pending(CFG_CSIG_PORT_TABLE_NAME), 0U);
    }

    TEST_F(CsigOrchTest, PortConfigReappliedAfterRecreation)
    {
        createCsigOrch();
        apply(CFG_CSIG_PORT_TABLE_NAME, "Ethernet0", SET_COMMAND,
              {{"int_metadata", "3"}, {"int_delete", "true"}});

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        g_sai.ports.erase(port.m_port_id);

        PortUpdate update = {port, true};
        m_csig->update(SUBJECT_TYPE_PORT_CHANGE, &update);
        EXPECT_EQ(g_sai.ports[port.m_port_id].metadata, 3);
        EXPECT_TRUE(g_sai.ports[port.m_port_id].intDelete);
        EXPECT_EQ(stateField(STATE_CSIG_PORT_TABLE_NAME, "Ethernet0", "status"), "active");

        // A transient failure during reapply is queued for retry.
        g_sai.ports.erase(port.m_port_id);
        g_sai.intDeleteSetStatus = SAI_STATUS_INSUFFICIENT_RESOURCES;
        m_csig->update(SUBJECT_TYPE_PORT_CHANGE, &update);
        EXPECT_EQ(stateField(STATE_CSIG_PORT_TABLE_NAME, "Ethernet0", "status"), "pending");
        EXPECT_EQ(pending(CFG_CSIG_PORT_TABLE_NAME), 1U);

        g_sai.intDeleteSetStatus = SAI_STATUS_SUCCESS;
        retry();
        EXPECT_TRUE(g_sai.ports[port.m_port_id].intDelete);
        EXPECT_EQ(pending(CFG_CSIG_PORT_TABLE_NAME), 0U);
    }
}

#endif
