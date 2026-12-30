#include <gtest/gtest.h>
#include <gmock/gmock.h>

#define private public // make Directory::m_values available to clean it.
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#include "ut_helper.h"
#include "dbconnector.h"
#include "mock_orchagent_main.h"
#include "mock_sai_api.h"
#include "mock_orch_test.h"
#include "mock_table.h"
#define private public
#include "stporch.h"
#undef private
#include "mock_sai_stp.h"
#include "sai_serialize.h"


namespace stporch_test
{
    using namespace std;
    using namespace swss;
    using namespace mock_orch_test;
    using ::testing::StrictMock;

    using ::testing::_;
    using ::testing::Return;
    using ::gStpOrch;

    sai_status_t _ut_stub_sai_set_vlan_attribute(_In_ sai_object_id_t vlan_oid,
                    _In_ const sai_attribute_t *attr)
    {
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_stub_sai_flush_fdb_entries(_In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count, _In_ const sai_attribute_t *attr_list)
    {
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_stub_sai_get_switch_attribute(
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _Inout_ sai_attribute_t *attr_list)
    {
        return SAI_STATUS_SUCCESS;
        if (attr_count == 2)
        {
            if (attr_list[0].id == SAI_SWITCH_ATTR_DEFAULT_STP_INST_ID)
            {
                attr_list[0].value.oid = 0;
            }
            if (attr_list[1].id == SAI_SWITCH_ATTR_MAX_STP_INSTANCE)
            {
                attr_list[1].value.u32 = 510;
            }
        }
        return SAI_STATUS_SUCCESS;
    }
    

    class StpOrchTest : public MockOrchTest {
    protected:
        void ApplyInitialConfigs()
        {
            Table port_table = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
            Table vlan_table = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
            Table vlan_member_table = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);

            auto ports = ut_helper::getInitialSaiPorts();
            port_table.set(ETHERNET0, ports[ETHERNET0]);
            port_table.set(ETHERNET4, ports[ETHERNET4]);
            port_table.set(ETHERNET8, ports[ETHERNET8]);
            port_table.set("PortConfigDone", { { "count", to_string(1) } });
            port_table.set("PortInitDone", { {} });

            vlan_table.set(VLAN_1000, { { "admin_status", "up" },
                                        { "mtu", "9100" },
                                        { "mac", "00:aa:bb:cc:dd:ee" } });
            vlan_member_table.set(
                VLAN_1000 + vlan_member_table.getTableNameSeparator() + ETHERNET0,
                { { "tagging_mode", "untagged" } });

            gPortsOrch->addExistingData(&port_table);
            gPortsOrch->addExistingData(&vlan_table);
            gPortsOrch->addExistingData(&vlan_member_table);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }
        void PostSetUp() override
        {
            vector<string> tableNames =
                {"STP_TABLE",
                "STP_VLAN_INSTANCE_TABLE",
                "STP_PORT_STATE_TABLE",
                "STP_FASTAGEING_FLUSH_TABLE",
                "STP_INST_PORT_FLUSH_TABLE"};
            _hook_sai_switch_api();
            gStpOrch = new StpOrch(m_app_db.get(), m_state_db.get(), tableNames);
        }
        void PreTearDown() override
        {
            delete gStpOrch;
            gStpOrch = nullptr;
            _unhook_sai_switch_api();
        }

        sai_stp_api_t ut_sai_stp_api;
        sai_stp_api_t *org_sai_stp_api;

        void _hook_sai_stp_api()
        {
            ut_sai_stp_api = *sai_stp_api;
            org_sai_stp_api = sai_stp_api;
            sai_stp_api = &ut_sai_stp_api;
        }

        void _unhook_sai_stp_api()
        {
            sai_stp_api = org_sai_stp_api;
        }

        sai_vlan_api_t ut_sai_vlan_api;
        sai_vlan_api_t *org_sai_vlan_api;

        void _hook_sai_vlan_api()
        {
            ut_sai_vlan_api = *sai_vlan_api;
            org_sai_vlan_api = sai_vlan_api;
            ut_sai_vlan_api.set_vlan_attribute = _ut_stub_sai_set_vlan_attribute;
            sai_vlan_api = &ut_sai_vlan_api;
        }

        void _unhook_sai_vlan_api()
        {
            sai_vlan_api = org_sai_vlan_api;
        }

        sai_fdb_api_t ut_sai_fdb_api;
        sai_fdb_api_t *org_sai_fdb_api;
        void _hook_sai_fdb_api()
        {
            ut_sai_fdb_api = *sai_fdb_api;
            org_sai_fdb_api = sai_fdb_api;
            ut_sai_fdb_api.flush_fdb_entries = _ut_stub_sai_flush_fdb_entries;
            sai_fdb_api = &ut_sai_fdb_api;
        }

        void _unhook_sai_fdb_api()
        {
            sai_fdb_api = org_sai_fdb_api;
        }

        sai_switch_api_t ut_sai_switch_api;
        sai_switch_api_t *pold_sai_switch_api;
        void _hook_sai_switch_api()
        {
            ut_sai_switch_api = *sai_switch_api;
            pold_sai_switch_api = sai_switch_api;
            ut_sai_switch_api.get_switch_attribute = _ut_stub_sai_get_switch_attribute;
            sai_switch_api = &ut_sai_switch_api;
        }
        void _unhook_sai_switch_api()
        {
            sai_switch_api = pold_sai_switch_api;
        }
    };

    TEST_F(StpOrchTest, TestAddRemoveStpPort) {
        _hook_sai_stp_api();
        _hook_sai_vlan_api();
        _hook_sai_fdb_api();

        StrictMock<MockSaiStp> mock_sai_stp_;
        mock_sai_stp = &mock_sai_stp_;
        sai_stp_api->create_stp = mock_create_stp;
        sai_stp_api->remove_stp = mock_remove_stp;
        sai_stp_api->create_stp_port = mock_create_stp_port;
        sai_stp_api->remove_stp_port = mock_remove_stp_port;
        sai_stp_api->set_stp_port_attribute = mock_set_stp_port_attribute;

        Port port;
        Port port1;
        sai_uint16_t stp_instance = 1;
        sai_object_id_t stp_port_oid = 67890;
        sai_object_id_t stp_oid = 98765;
        bool result;

        ASSERT_TRUE(gPortsOrch->getPort(ETHERNET0, port));
        ASSERT_TRUE(gPortsOrch->getPort(ETHERNET4, port1));

        EXPECT_CALL(mock_sai_stp_,
            create_stp(_, _, _, _)).WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(stp_oid),
                                        ::testing::Return(SAI_STATUS_SUCCESS)));
        result = gStpOrch->addVlanToStpInstance(VLAN_1000, stp_instance);
        ASSERT_TRUE(result);

        EXPECT_CALL(mock_sai_stp_,
            create_stp_port(_, _, 3, _)).WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(stp_port_oid),
                                        ::testing::Return(SAI_STATUS_SUCCESS)));
        EXPECT_CALL(mock_sai_stp_,
            set_stp_port_attribute(_,_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        port.m_bridge_port_id = 1234;
        result = gStpOrch->updateStpPortState(port, stp_instance, STP_STATE_FORWARDING);
        ASSERT_TRUE(result);

        result = gStpOrch->stpVlanFdbFlush(VLAN_1000);
        ASSERT_TRUE(result);

        EXPECT_CALL(mock_sai_stp_,
            remove_stp_port(_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        result = gStpOrch->removeStpPort(port, stp_instance);
        ASSERT_TRUE(result);

        EXPECT_CALL(mock_sai_stp_,
            create_stp_port(_, _, 3, _)).WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(stp_port_oid),
                                        ::testing::Return(SAI_STATUS_SUCCESS)));
        EXPECT_CALL(mock_sai_stp_,
            set_stp_port_attribute(_,_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        port1.m_bridge_port_id = 1111;
        result = gStpOrch->updateStpPortState(port1, stp_instance, STP_STATE_BLOCKING);
        ASSERT_TRUE(result);

        EXPECT_CALL(mock_sai_stp_,
            remove_stp_port(_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        result = gStpOrch->removeStpPorts(port1);
        ASSERT_TRUE(result);

        EXPECT_CALL(mock_sai_stp_,
            remove_stp(_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        result = gStpOrch->removeVlanFromStpInstance(VLAN_1000, stp_instance);
        ASSERT_TRUE(result);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vlan1000", "SET", { {"stp_instance", "1"}}});
        EXPECT_CALL(mock_sai_stp_,
            create_stp(_, _, _, _)).WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(stp_oid),
                                        ::testing::Return(SAI_STATUS_SUCCESS)));

        auto consumer = dynamic_cast<Consumer *>(gStpOrch->getExecutor("STP_VLAN_INSTANCE_TABLE"));
        consumer->addToSync(entries);
        static_cast<Orch *>(gStpOrch)->doTask();

        entries.clear();
        EXPECT_CALL(mock_sai_stp_,
            create_stp_port(_, _, 3, _)).WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(stp_port_oid),
                                        ::testing::Return(SAI_STATUS_SUCCESS)));
        EXPECT_CALL(mock_sai_stp_,
            set_stp_port_attribute(_,_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        entries.push_back({"Ethernet0:1", "SET", { {"state", "4"}}});
        consumer = dynamic_cast<Consumer *>(gStpOrch->getExecutor("STP_PORT_STATE_TABLE"));
        consumer->addToSync(entries);
        static_cast<Orch *>(gStpOrch)->doTask();

        entries.clear();
        entries.push_back({"Ethernet0:1", "SET", { {"state", "true"}}});
        consumer = dynamic_cast<Consumer *>(gStpOrch->getExecutor("STP_FASTAGEING_FLUSH_TABLE"));
        consumer->addToSync(entries);
        static_cast<Orch *>(gStpOrch)->doTask();

        entries.clear();
        entries.push_back({"Ethernet0:1", "DEL", { {} }});
        EXPECT_CALL(mock_sai_stp_,
            remove_stp_port(_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        consumer = dynamic_cast<Consumer *>(gStpOrch->getExecutor("STP_PORT_STATE_TABLE"));
        consumer->addToSync(entries);
        static_cast<Orch *>(gStpOrch)->doTask();

        entries.clear();
        entries.push_back({"Vlan1000", "DEL", { {} }});
        EXPECT_CALL(mock_sai_stp_,
            remove_stp(_)).WillOnce(::testing::Return(SAI_STATUS_SUCCESS));
        consumer = dynamic_cast<Consumer *>(gStpOrch->getExecutor("STP_VLAN_INSTANCE_TABLE"));
        consumer->addToSync(entries);
        static_cast<Orch *>(gStpOrch)->doTask();

        entries.clear();
        entries.push_back({"1:Ethernet0", "SET", { {"state", "true"} }});
        consumer = dynamic_cast<Consumer*>(gStpOrch->getExecutor(APP_STP_INST_PORT_FLUSH_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gStpOrch)->doTask();

        _unhook_sai_stp_api();
        _unhook_sai_vlan_api();
        _unhook_sai_fdb_api();
    }

    /*
     * The holding instance (CONFIG_DB STP_EXTERNAL|GLOBAL hold=enabled): a VLAN
     * an external spanning tree has not mapped yet is held in an STP instance
     * with no STP port instead of the default instance.
     */
    static const sai_object_id_t kDefaultStp = 0x1111;
    static const sai_object_id_t kHoldStp = 0x2222;
    static const sai_object_id_t kOwnStp = 0x3333;

    /* every SAI_VLAN_ATTR_STP_INSTANCE set: (VLAN oid, STP oid) */
    static vector<pair<sai_object_id_t, sai_object_id_t>> g_stpSets;
    static bool g_failStpSet = false;
    static sai_vlan_api_t *g_vsVlanApi = nullptr;

    sai_status_t _ut_record_set_vlan_attribute(_In_ sai_object_id_t vlan_oid, _In_ const sai_attribute_t *attr)
    {
        if (attr->id == SAI_VLAN_ATTR_STP_INSTANCE)
        {
            if (g_failStpSet)
            {
                return SAI_STATUS_FAILURE;
            }
            g_stpSets.emplace_back(vlan_oid, attr->value.oid);
            return SAI_STATUS_SUCCESS;
        }
        return g_vsVlanApi->set_vlan_attribute(vlan_oid, attr);
    }

    sai_status_t _ut_switch_attribute_default_stp(_In_ sai_object_id_t switch_id, _In_ uint32_t attr_count,
                                                  _Inout_ sai_attribute_t *attr_list)
    {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_SWITCH_ATTR_DEFAULT_STP_INST_ID)
            {
                attr_list[i].value.oid = kDefaultStp;
            }
            else if (attr_list[i].id == SAI_SWITCH_ATTR_MAX_STP_INSTANCE)
            {
                attr_list[i].value.u32 = 510;
            }
        }
        return SAI_STATUS_SUCCESS;
    }

    class StpHoldTest : public StpOrchTest
    {
    protected:
        StrictMock<MockSaiStp> mock_stp;

        void PostSetUp() override
        {
            StpOrchTest::PostSetUp();
            _hook_sai_stp_api();
            mock_sai_stp = &mock_stp;
            sai_stp_api->create_stp = mock_create_stp;
            sai_stp_api->remove_stp = mock_remove_stp;
            sai_stp_api->create_stp_port = mock_create_stp_port;
            sai_stp_api->remove_stp_port = mock_remove_stp_port;
            sai_stp_api->set_stp_port_attribute = mock_set_stp_port_attribute;
            ut_sai_vlan_api = *sai_vlan_api;
            org_sai_vlan_api = sai_vlan_api;
            g_vsVlanApi = org_sai_vlan_api;
            ut_sai_vlan_api.set_vlan_attribute = _ut_record_set_vlan_attribute;
            sai_vlan_api = &ut_sai_vlan_api;
            ut_sai_switch_api.get_switch_attribute = _ut_switch_attribute_default_stp;
            g_stpSets.clear();
            g_failStpSet = false;
            /* the mock databases outlive a test: no row unless the test writes one */
            Table(m_config_db.get(), CFG_STP_EXTERNAL_TABLE_NAME).del("GLOBAL");
        }

        void PreTearDown() override
        {
            sai_vlan_api = org_sai_vlan_api;
            _unhook_sai_stp_api();
            StpOrchTest::PreTearDown();
        }

        /* A new StpOrch, as orchagent makes it at start, reading CONFIG_DB. */
        void restartStpOrch()
        {
            vector<string> tableNames = {"STP_VLAN_INSTANCE_TABLE", "STP_PORT_STATE_TABLE",
                                         "STP_FASTAGEING_FLUSH_TABLE", "STP_INST_PORT_FLUSH_TABLE"};
            delete gStpOrch;
            gStpOrch = new StpOrch(m_app_db.get(), m_state_db.get(), tableNames, m_config_db.get());
        }

        void setHoldRow(const string &value)
        {
            Table(m_config_db.get(), CFG_STP_EXTERNAL_TABLE_NAME).set("GLOBAL", {{"hold", value}});
        }

        void holdTask(const string &op, const string &value = "")
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            if (op == SET_COMMAND)
            {
                entries.push_back({"GLOBAL", op, {{"hold", value}}});
            }
            else
            {
                entries.push_back({"GLOBAL", op, {}});
            }
            auto consumer = dynamic_cast<Consumer *>(gStpOrch->getExecutor(CFG_STP_EXTERNAL_TABLE_NAME));
            ASSERT_NE(consumer, nullptr);
            consumer->addToSync(entries);
            static_cast<Orch *>(gStpOrch)->doTask();
        }

        void vlanTask(const string &vlan, const string &op)
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            if (op == SET_COMMAND)
            {
                entries.push_back({vlan, op, {{"admin_status", "up"}}});
            }
            else
            {
                entries.push_back({vlan, op, {}});
            }
            auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME));
            consumer->addToSync(entries);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }

        sai_object_id_t vlanOid(const string &vlan)
        {
            Port p;
            return gPortsOrch->getPort(vlan, p) ? p.m_vlan_info.vlan_oid : SAI_NULL_OBJECT_ID;
        }

        string publishedHold()
        {
            string v;
            Table(m_state_db.get(), "STP_TABLE").hget("GLOBAL", "hold_instance", v);
            return v;
        }
    };

    /* No row: nothing changes -- no holding instance, a new VLAN gets no STP
     * attribute, a VLAN leaving its instance goes to the default one. */
    TEST_F(StpHoldTest, HoldOffLeavesStockBehaviour)
    {
        restartStpOrch();
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(publishedHold(), "");

        vlanTask("Vlan2000", SET_COMMAND);
        ASSERT_NE(vlanOid("Vlan2000"), SAI_NULL_OBJECT_ID);
        ASSERT_TRUE(g_stpSets.empty());

        EXPECT_CALL(mock_stp, create_stp(_, _, _, _))
            .WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(kOwnStp), Return(SAI_STATUS_SUCCESS)));
        ASSERT_TRUE(gStpOrch->addVlanToStpInstance("Vlan2000", 2000));
        EXPECT_CALL(mock_stp, remove_stp(kOwnStp)).WillOnce(Return(SAI_STATUS_SUCCESS));
        ASSERT_TRUE(gStpOrch->removeVlanFromStpInstance("Vlan2000", 0));
        ASSERT_EQ(g_stpSets.size(), 2u);
        ASSERT_EQ(g_stpSets[0].second, kOwnStp);
        ASSERT_EQ(g_stpSets[1].second, kDefaultStp);

        /* a row with the hold off is no row */
        setHoldRow("disabled");
        restartStpOrch();
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), SAI_NULL_OBJECT_ID);
    }

    /* The row at start: the holding instance exists before the first VLAN,
     * is published in STATE_DB, every new VLAN goes into it, and a VLAN
     * leaving its own instance goes back into it. */
    TEST_F(StpHoldTest, HoldAtStartHoldsNewVlans)
    {
        setHoldRow("enabled");
        EXPECT_CALL(mock_stp, create_stp(_, _, _, _))
            .WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(kHoldStp), Return(SAI_STATUS_SUCCESS)));
        restartStpOrch();
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), kHoldStp);
        ASSERT_EQ(publishedHold(), sai_serialize_object_id(kHoldStp));

        /* the subscriber's first read of the row repeats it: no second instance */
        holdTask(SET_COMMAND, "enabled");
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), kHoldStp);

        vlanTask("Vlan2000", SET_COMMAND);
        sai_object_id_t vlan = vlanOid("Vlan2000");
        ASSERT_NE(vlan, SAI_NULL_OBJECT_ID);
        ASSERT_EQ(g_stpSets.size(), 1u);
        ASSERT_EQ(g_stpSets[0], make_pair(vlan, kHoldStp));
        ASSERT_EQ(gStpOrch->m_heldVlans.count("Vlan2000"), 1u);

        /* mapped by the external spanning tree, then released again */
        EXPECT_CALL(mock_stp, create_stp(_, _, _, _))
            .WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(kOwnStp), Return(SAI_STATUS_SUCCESS)));
        ASSERT_TRUE(gStpOrch->addVlanToStpInstance("Vlan2000", 2000));
        ASSERT_EQ(g_stpSets.back(), make_pair(vlan, kOwnStp));
        ASSERT_EQ(gStpOrch->m_heldVlans.count("Vlan2000"), 0u);

        EXPECT_CALL(mock_stp, remove_stp(kOwnStp)).WillOnce(Return(SAI_STATUS_SUCCESS));
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vlan2000", DEL_COMMAND, {}});
        auto consumer = dynamic_cast<Consumer *>(gStpOrch->getExecutor(APP_STP_VLAN_INSTANCE_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gStpOrch)->doTask();
        ASSERT_EQ(g_stpSets.back(), make_pair(vlan, kHoldStp));
        ASSERT_EQ(gStpOrch->m_heldVlans.count("Vlan2000"), 1u);
        for (auto &s : g_stpSets)
        {
            ASSERT_NE(s.second, kDefaultStp);
        }
    }

    /* SET at run time: VLANs that exist stay where they are, new ones are
     * held; DEL: every held VLAN to the default instance, then the holding
     * instance removed and unpublished. */
    TEST_F(StpHoldTest, HoldSetAndDelAtRunTime)
    {
        restartStpOrch();
        sai_object_id_t vlan1000 = vlanOid(VLAN_1000);

        EXPECT_CALL(mock_stp, create_stp(_, _, _, _))
            .WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(kHoldStp), Return(SAI_STATUS_SUCCESS)));
        holdTask(SET_COMMAND, "enabled");
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), kHoldStp);
        ASSERT_EQ(publishedHold(), sai_serialize_object_id(kHoldStp));
        ASSERT_TRUE(g_stpSets.empty()); /* Vlan1000 stays in the default instance */

        vlanTask("Vlan2000", SET_COMMAND);
        vlanTask("Vlan3000", SET_COMMAND);
        sai_object_id_t vlan2000 = vlanOid("Vlan2000"), vlan3000 = vlanOid("Vlan3000");
        ASSERT_EQ(g_stpSets.size(), 2u);
        ASSERT_EQ(gStpOrch->m_heldVlans.size(), 2u);

        g_stpSets.clear();
        EXPECT_CALL(mock_stp, remove_stp(kHoldStp)).WillOnce(Return(SAI_STATUS_SUCCESS));
        holdTask(DEL_COMMAND);
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(publishedHold(), "");
        ASSERT_TRUE(gStpOrch->m_heldVlans.empty());
        ASSERT_EQ(g_stpSets.size(), 2u);
        for (auto &s : g_stpSets)
        {
            ASSERT_EQ(s.second, kDefaultStp);
            ASSERT_NE(s.first, vlan1000);
            ASSERT_TRUE(s.first == vlan2000 || s.first == vlan3000);
        }

        /* hold off again: a new VLAN is stock */
        g_stpSets.clear();
        vlanTask("Vlan4000", SET_COMMAND);
        ASSERT_TRUE(g_stpSets.empty());
    }

    /* A held VLAN can be removed; it is no longer released or counted. */
    TEST_F(StpHoldTest, RemoveHeldVlan)
    {
        setHoldRow("enabled");
        EXPECT_CALL(mock_stp, create_stp(_, _, _, _))
            .WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(kHoldStp), Return(SAI_STATUS_SUCCESS)));
        restartStpOrch();
        vlanTask("Vlan2000", SET_COMMAND);
        ASSERT_NE(vlanOid("Vlan2000"), SAI_NULL_OBJECT_ID);
        vlanTask("Vlan2000", DEL_COMMAND);
        ASSERT_EQ(vlanOid("Vlan2000"), SAI_NULL_OBJECT_ID);
        ASSERT_TRUE(gStpOrch->m_heldVlans.empty());

        g_stpSets.clear();
        EXPECT_CALL(mock_stp, remove_stp(kHoldStp)).WillOnce(Return(SAI_STATUS_SUCCESS));
        holdTask(SET_COMMAND, "disabled");
        ASSERT_TRUE(g_stpSets.empty());
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), SAI_NULL_OBJECT_ID);
    }

    /* The chip refusing a move: the DEL stays queued and the VLAN stays held
     * (nothing is left with no instance to return it); the next pass completes. */
    TEST_F(StpHoldTest, HoldDelRetriesUntilReleased)
    {
        setHoldRow("enabled");
        EXPECT_CALL(mock_stp, create_stp(_, _, _, _))
            .WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(kHoldStp), Return(SAI_STATUS_SUCCESS)));
        restartStpOrch();
        vlanTask("Vlan2000", SET_COMMAND);

        g_failStpSet = true;
        holdTask(DEL_COMMAND);
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), kHoldStp);
        ASSERT_EQ(gStpOrch->m_heldVlans.count("Vlan2000"), 1u);
        ASSERT_EQ(publishedHold(), sai_serialize_object_id(kHoldStp));

        g_failStpSet = false;
        EXPECT_CALL(mock_stp, remove_stp(kHoldStp)).WillOnce(Return(SAI_STATUS_SUCCESS));
        static_cast<Orch *>(gStpOrch)->doTask();
        ASSERT_EQ(gStpOrch->getHoldStpInstance(), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(g_stpSets.back().second, kDefaultStp);
    }

    /* A VLAN the chip will not hold is not left in the default instance: it
     * is removed and made again on the next pass. */
    TEST_F(StpHoldTest, VlanNotHeldIsNotCreated)
    {
        setHoldRow("enabled");
        EXPECT_CALL(mock_stp, create_stp(_, _, _, _))
            .WillOnce(::testing::DoAll(::testing::SetArgPointee<0>(kHoldStp), Return(SAI_STATUS_SUCCESS)));
        restartStpOrch();

        g_failStpSet = true;
        vlanTask("Vlan2000", SET_COMMAND);
        ASSERT_EQ(vlanOid("Vlan2000"), SAI_NULL_OBJECT_ID);

        g_failStpSet = false;
        static_cast<Orch *>(gPortsOrch)->doTask();
        sai_object_id_t vlan = vlanOid("Vlan2000");
        ASSERT_NE(vlan, SAI_NULL_OBJECT_ID);
        ASSERT_EQ(g_stpSets.back(), make_pair(vlan, kHoldStp));
    }
}
