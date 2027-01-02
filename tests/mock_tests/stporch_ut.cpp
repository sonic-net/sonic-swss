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

    /* What remove_bridge_port answers instead of being called, if not SUCCESS. */
    static sai_status_t remove_bridge_port_failure = SAI_STATUS_SUCCESS;
    static sai_bridge_api_t *real_sai_bridge_api = nullptr;

    sai_status_t _ut_stub_sai_remove_bridge_port(_In_ sai_object_id_t bridge_port_id)
    {
        if (remove_bridge_port_failure != SAI_STATUS_SUCCESS)
        {
            return remove_bridge_port_failure;
        }
        return real_sai_bridge_api->remove_bridge_port(bridge_port_id);
    }

    /*
     * The bridge port StpOrch makes for a port that is in no VLAN. The STP and
     * bridge calls go to the virtual SAI, which refuses to remove an object
     * that another one still refers to.
     */
    class StpOrchBridgePortTest : public StpOrchTest {
    protected:
        void PostSetUp() override
        {
            StpOrchTest::PostSetUp();
            _hook_sai_fdb_api();

            real_sai_bridge_api = sai_bridge_api;
            ut_sai_bridge_api = *sai_bridge_api;
            ut_sai_bridge_api.remove_bridge_port = _ut_stub_sai_remove_bridge_port;
            sai_bridge_api = &ut_sai_bridge_api;
            remove_bridge_port_failure = SAI_STATUS_SUCCESS;
        }

        void PreTearDown() override
        {
            sai_bridge_api = real_sai_bridge_api;
            _unhook_sai_fdb_api();
            StpOrchTest::PreTearDown();
        }

        void send(Orch *orch, const string &table, const string &key, const string &op,
                  const vector<FieldValueTuple> &fvs = {})
        {
            std::deque<KeyOpFieldsValuesTuple> entries = { { key, op, fvs } };
            auto consumer = dynamic_cast<Consumer *>(orch->getExecutor(table));
            consumer->addToSync(entries);
            orch->doTask();
        }

        void sendState(const string &alias, int instance, const string &state)
        {
            send(gStpOrch, APP_STP_PORT_STATE_TABLE_NAME, alias + ":" + to_string(instance), SET_COMMAND,
                 { { "state", state } });
        }

        void delState(const string &alias, int instance)
        {
            send(gStpOrch, APP_STP_PORT_STATE_TABLE_NAME, alias + ":" + to_string(instance), DEL_COMMAND);
        }

        void sendVlanMember(const string &alias, const string &op)
        {
            send(gPortsOrch, APP_VLAN_MEMBER_TABLE_NAME, VLAN_1000 + ":" + alias, op,
                 { { "tagging_mode", "untagged" } });
        }

        void delPort(const string &alias)
        {
            send(gPortsOrch, APP_PORT_TABLE_NAME, alias, DEL_COMMAND);
        }

        size_t pending(Orch *orch, const string &table)
        {
            vector<string> ts;
            dynamic_cast<Consumer *>(orch->getExecutor(table))->dumpPendingTasks(ts);
            return ts.size();
        }

        Port portOf(const string &alias)
        {
            Port port;
            EXPECT_TRUE(gPortsOrch->getPort(alias, port));
            return port;
        }

        bool inSai(sai_object_id_t bridge_port_id)
        {
            sai_attribute_t attr;
            attr.id = SAI_BRIDGE_PORT_ATTR_TYPE;
            return sai_bridge_api->get_bridge_port_attribute(bridge_port_id, 1, &attr) == SAI_STATUS_SUCCESS;
        }

        bool adminUp(sai_object_id_t bridge_port_id)
        {
            sai_attribute_t attr;
            attr.id = SAI_BRIDGE_PORT_ATTR_ADMIN_STATE;
            attr.value.booldata = false;
            EXPECT_EQ(sai_bridge_api->get_bridge_port_attribute(bridge_port_id, 1, &attr), SAI_STATUS_SUCCESS);
            return attr.value.booldata;
        }

        sai_bridge_api_t ut_sai_bridge_api;
    };

    /*
     * A port leaves its last VLAN and is removed, as for a breakout. The state
     * the spanning tree wrote as the port went down arrives in between.
     */
    TEST_F(StpOrchBridgePortTest, StateAfterLastVlanDoesNotBlockPortRemoval)
    {
        ASSERT_NE(portOf(ETHERNET0).m_bridge_port_id, SAI_NULL_OBJECT_ID);

        sendVlanMember(ETHERNET0, DEL_COMMAND);
        ASSERT_EQ(portOf(ETHERNET0).m_bridge_port_id, SAI_NULL_OBJECT_ID);

        sendState(ETHERNET0, 1, "0");
        sendState(ETHERNET0, 2, "0");
        auto bridge_port_id = portOf(ETHERNET0).m_bridge_port_id;
        ASSERT_NE(bridge_port_id, SAI_NULL_OBJECT_ID);
        ASSERT_EQ(portOf(ETHERNET0).m_stp_port_ids.size(), 2u);

        delPort(ETHERNET0);

        Port port;
        ASSERT_FALSE(gPortsOrch->getPort(ETHERNET0, port));
        ASSERT_EQ(pending(gPortsOrch, APP_PORT_TABLE_NAME), 0u);
        ASSERT_FALSE(inSai(bridge_port_id));
    }

    /* The port is kept, and its removal retried, for as long as the SAI keeps the bridge port. */
    TEST_F(StpOrchBridgePortTest, PortRemovalWaitsForBridgePortRemoval)
    {
        sendState(ETHERNET4, 1, "0");
        auto bridge_port_id = portOf(ETHERNET4).m_bridge_port_id;
        ASSERT_NE(bridge_port_id, SAI_NULL_OBJECT_ID);

        /* removeBridgePort() returns false for the first status and true for the second */
        for (sai_status_t status : vector<sai_status_t>{ SAI_STATUS_OBJECT_IN_USE, SAI_STATUS_FAILURE })
        {
            remove_bridge_port_failure = status;
            delPort(ETHERNET4);

            ASSERT_EQ(portOf(ETHERNET4).m_bridge_port_id, bridge_port_id);
            ASSERT_TRUE(portOf(ETHERNET4).m_init);
            ASSERT_EQ(pending(gPortsOrch, APP_PORT_TABLE_NAME), 1u);
        }

        remove_bridge_port_failure = SAI_STATUS_SUCCESS;
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        ASSERT_FALSE(gPortsOrch->getPort(ETHERNET4, port));
        ASSERT_EQ(pending(gPortsOrch, APP_PORT_TABLE_NAME), 0u);
        ASSERT_FALSE(inSai(bridge_port_id));
    }

    /* The same for a LAG that is in no VLAN. */
    TEST_F(StpOrchBridgePortTest, LagRemovalWaitsForBridgePortRemoval)
    {
        const string lag = "PortChannel1";
        send(gPortsOrch, APP_LAG_TABLE_NAME, lag, SET_COMMAND, { { "admin_status", "up" }, { "mtu", "9100" } });
        sendState(lag, 1, "0");
        sendState(lag, 2, "0");
        auto bridge_port_id = portOf(lag).m_bridge_port_id;
        ASSERT_NE(bridge_port_id, SAI_NULL_OBJECT_ID);
        ASSERT_EQ(portOf(lag).m_stp_port_ids.size(), 2u);

        for (sai_status_t status : vector<sai_status_t>{ SAI_STATUS_OBJECT_IN_USE, SAI_STATUS_FAILURE })
        {
            remove_bridge_port_failure = status;
            send(gPortsOrch, APP_LAG_TABLE_NAME, lag, DEL_COMMAND);

            ASSERT_EQ(portOf(lag).m_bridge_port_id, bridge_port_id);
            ASSERT_EQ(pending(gPortsOrch, APP_LAG_TABLE_NAME), 1u);
        }

        remove_bridge_port_failure = SAI_STATUS_SUCCESS;
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        ASSERT_FALSE(gPortsOrch->getPort(lag, port));
        ASSERT_EQ(pending(gPortsOrch, APP_LAG_TABLE_NAME), 0u);
        ASSERT_FALSE(inSai(bridge_port_id));
    }

    /* The bridge port of a port in no VLAN goes with the port's last STP port. */
    TEST_F(StpOrchBridgePortTest, LastStateRemovalRemovesUnusedBridgePort)
    {
        sendState(ETHERNET4, 1, "0");
        sendState(ETHERNET4, 2, "0");
        auto bridge_port_id = portOf(ETHERNET4).m_bridge_port_id;
        ASSERT_NE(bridge_port_id, SAI_NULL_OBJECT_ID);

        delState(ETHERNET4, 1);
        ASSERT_EQ(portOf(ETHERNET4).m_bridge_port_id, bridge_port_id);
        ASSERT_EQ(portOf(ETHERNET4).m_stp_port_ids.size(), 1u);

        delState(ETHERNET4, 2);
        ASSERT_EQ(portOf(ETHERNET4).m_bridge_port_id, SAI_NULL_OBJECT_ID);
        ASSERT_TRUE(portOf(ETHERNET4).m_stp_port_ids.empty());
        ASSERT_FALSE(inSai(bridge_port_id));

        /* The port can still join a VLAN */
        sendVlanMember(ETHERNET4, SET_COMMAND);
        ASSERT_NE(portOf(ETHERNET4).m_bridge_port_id, SAI_NULL_OBJECT_ID);
        ASSERT_EQ(pending(gPortsOrch, APP_VLAN_MEMBER_TABLE_NAME), 0u);
    }

    /*
     * A state may come before the VLAN membership, so that the port is blocked
     * when it joins. The membership then holds the bridge port: neither the
     * state's removal nor the port's touches it. removeBridgePort() sets it
     * admin down before the SAI can refuse to remove it.
     */
    TEST_F(StpOrchBridgePortTest, VlanMemberKeepsItsBridgePort)
    {
        sendState(ETHERNET4, 1, "1");
        auto bridge_port_id = portOf(ETHERNET4).m_bridge_port_id;
        ASSERT_NE(bridge_port_id, SAI_NULL_OBJECT_ID);

        sendVlanMember(ETHERNET4, SET_COMMAND);
        ASSERT_EQ(portOf(ETHERNET4).m_bridge_port_id, bridge_port_id);
        ASSERT_EQ(portOf(ETHERNET4).m_stp_port_ids.size(), 1u);

        delState(ETHERNET4, 1);
        ASSERT_TRUE(portOf(ETHERNET4).m_stp_port_ids.empty());
        ASSERT_EQ(portOf(ETHERNET4).m_bridge_port_id, bridge_port_id);
        ASSERT_TRUE(inSai(bridge_port_id));
        ASSERT_TRUE(adminUp(bridge_port_id));

        delPort(ETHERNET4);
        ASSERT_EQ(portOf(ETHERNET4).m_bridge_port_id, bridge_port_id);
        ASSERT_EQ(pending(gPortsOrch, APP_PORT_TABLE_NAME), 1u);
        ASSERT_TRUE(inSai(bridge_port_id));
        ASSERT_TRUE(adminUp(bridge_port_id));
    }
}
