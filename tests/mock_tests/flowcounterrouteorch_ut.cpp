#define private public
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#include "ut_helper.h"
#include "mock_orchagent_main.h"
#include "mock_table.h"

extern string gMySwitchType;

namespace flowcounterrouteorch_test
{
    using namespace std;
    shared_ptr<swss::DBConnector> m_app_db;
    shared_ptr<swss::DBConnector> m_config_db;
    shared_ptr<swss::DBConnector> m_state_db;
    shared_ptr<swss::DBConnector> m_chassis_app_db;

    int num_created_counter;
    sai_counter_api_t ut_sai_counter_api;
    sai_counter_api_t *pold_sai_counter_api;
    sai_create_counter_fn old_create_counter;
    sai_remove_counter_fn old_remove_counter;

    sai_status_t _ut_stub_create_counter(
        _Out_ sai_object_id_t *counter_id,
	    _In_ sai_object_id_t switch_id,
	    _In_ uint32_t attr_count,
	    _In_ const sai_attribute_t *attr_list)
    {
        num_created_counter ++;
        return old_create_counter(counter_id, switch_id, attr_count, attr_list);
    }

    sai_status_t _ut_stub_remove_counter(_In_ sai_object_id_t counter_id)
    {
        num_created_counter --;
        return old_remove_counter(counter_id);
    }

    struct FlowcounterRouteOrchTest : public ::testing::Test
    {
        VxlanTunnelOrch *m_vxlan_tunnel_orch = nullptr;
        VNetOrch *m_vnet_orch = nullptr;
        VNetCfgRouteOrch *m_cfg_vnet_rt_orch = nullptr;
        VNetRouteOrch *m_vnet_rt_orch = nullptr;

        FlowcounterRouteOrchTest()
        {
            return;
        }

        void SetUp() override
        {
            testing_db::reset();
            ASSERT_EQ(sai_route_api, nullptr);
            map<string, string> profile = {
                { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
            };

            ut_helper::initSaiApi(profile);

            old_create_counter = sai_counter_api->create_counter;
            old_remove_counter = sai_counter_api->remove_counter;

            pold_sai_counter_api = sai_counter_api;
            ut_sai_counter_api = *sai_counter_api;
            sai_counter_api = &ut_sai_counter_api;

            // Mock sai API
            sai_counter_api->create_counter = _ut_stub_create_counter;
            sai_counter_api->remove_counter = _ut_stub_remove_counter;

            // Init switch and create dependencies
            m_app_db = make_shared<swss::DBConnector>("APPL_DB", 0);
            m_config_db = make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);
            if(gMySwitchType == "voq")
                m_chassis_app_db = make_shared<swss::DBConnector>("CHASSIS_APP_DB", 0);

            sai_attribute_t attr;
            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            auto status = sai_switch_api->create_switch(&gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            // Get switch source MAC address
            attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);

            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            gMacAddress = attr.value.mac;

            // Get the default virtual router ID
            attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;
            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);

            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            gVirtualRouterId = attr.value.oid;

            vector<sai_attribute_t> underlay_intf_attrs;
            sai_attribute_t underlay_intf_attr;
            underlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            underlay_intf_attr.value.oid = gVirtualRouterId;
            underlay_intf_attrs.push_back(underlay_intf_attr);
            underlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            underlay_intf_attr.value.s32 = SAI_ROUTER_INTERFACE_TYPE_LOOPBACK;
            underlay_intf_attrs.push_back(underlay_intf_attr);
            underlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_MTU;
            underlay_intf_attr.value.u32 = 9100;
            underlay_intf_attrs.push_back(underlay_intf_attr);
            status = sai_router_intfs_api->create_router_interface(&gUnderlayIfId, gSwitchId,
                                                                   static_cast<uint32_t>(underlay_intf_attrs.size()),
                                                                   underlay_intf_attrs.data());
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);


            ASSERT_EQ(gCrmOrch, nullptr);
            gCrmOrch = new CrmOrch(m_config_db.get(), CFG_CRM_TABLE_NAME);

            TableConnector stateDbSwitchTable(m_state_db.get(), "SWITCH_CAPABILITY");
            TableConnector conf_asic_sensors(m_config_db.get(), CFG_ASIC_SENSORS_TABLE_NAME);
            TableConnector app_switch_table(m_app_db.get(),  APP_SWITCH_TABLE_NAME);

            vector<TableConnector> switch_tables = {
                conf_asic_sensors,
                app_switch_table
            };

            ASSERT_EQ(gSwitchOrch, nullptr);
            gSwitchOrch = new SwitchOrch(m_app_db.get(), switch_tables, stateDbSwitchTable);

            // Create dependencies ...
            TableConnector stateDbBfdSessionTable(m_state_db.get(), STATE_BFD_SESSION_TABLE_NAME);
            gBfdOrch = new BfdOrch(m_app_db.get(), APP_BFD_SESSION_TABLE_NAME, stateDbBfdSessionTable);

            const int portsorch_base_pri = 40;
            vector<table_name_with_pri_t> ports_tables = {
                { APP_PORT_TABLE_NAME, portsorch_base_pri + 5 },
                { APP_VLAN_TABLE_NAME, portsorch_base_pri + 2 },
                { APP_VLAN_MEMBER_TABLE_NAME, portsorch_base_pri },
                { APP_LAG_TABLE_NAME, portsorch_base_pri + 4 },
                { APP_LAG_MEMBER_TABLE_NAME, portsorch_base_pri }
            };

            vector<string> flex_counter_tables = {
                CFG_FLEX_COUNTER_TABLE_NAME
            };
            auto* flexCounterOrch = new FlexCounterOrch(m_config_db.get(), flex_counter_tables);
            gDirectory.set(flexCounterOrch);

            ASSERT_EQ(gPortsOrch, nullptr);
            gPortsOrch = new PortsOrch(m_app_db.get(), m_state_db.get(), ports_tables, m_chassis_app_db.get());
            gDirectory.set(gPortsOrch);

            vector<string> vnet_tables = {
                APP_VNET_RT_TABLE_NAME,
                APP_VNET_RT_TUNNEL_TABLE_NAME
            };

            vector<string> cfg_vnet_tables = {
                CFG_VNET_RT_TABLE_NAME,
                CFG_VNET_RT_TUNNEL_TABLE_NAME
            };

            m_vxlan_tunnel_orch = new VxlanTunnelOrch(m_state_db.get(), m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
            gDirectory.set(m_vxlan_tunnel_orch);

            m_vnet_orch = new VNetOrch(m_app_db.get(), APP_VNET_TABLE_NAME);
            gDirectory.set(m_vnet_orch);
            m_cfg_vnet_rt_orch = new VNetCfgRouteOrch(m_config_db.get(), m_app_db.get(), cfg_vnet_tables);
            gDirectory.set(m_cfg_vnet_rt_orch);
            m_vnet_rt_orch = new VNetRouteOrch(m_app_db.get(), vnet_tables, m_vnet_orch);
            gDirectory.set(m_vnet_rt_orch);
            ASSERT_EQ(gVrfOrch, nullptr);
            gVrfOrch = new VRFOrch(m_app_db.get(), APP_VRF_TABLE_NAME, m_state_db.get(), STATE_VRF_OBJECT_TABLE_NAME);
            gDirectory.set(gVrfOrch);

            vector<table_name_with_pri_t> intf_tables = {
                { APP_INTF_TABLE_NAME,  IntfsOrch::intfsorch_pri},
                { APP_SAG_TABLE_NAME,   IntfsOrch::intfsorch_pri}
            };

            ASSERT_EQ(gIntfsOrch, nullptr);
            gIntfsOrch = new IntfsOrch(m_app_db.get(), intf_tables, gVrfOrch, m_chassis_app_db.get());

            const int fdborch_pri = 20;

            vector<table_name_with_pri_t> app_fdb_tables = {
                { APP_FDB_TABLE_NAME,        FdbOrch::fdborch_pri},
                { APP_VXLAN_FDB_TABLE_NAME,  FdbOrch::fdborch_pri},
                { APP_MCLAG_FDB_TABLE_NAME,  fdborch_pri}
            };

            TableConnector stateDbFdb(m_state_db.get(), STATE_FDB_TABLE_NAME);
            TableConnector stateMclagDbFdb(m_state_db.get(), STATE_MCLAG_REMOTE_FDB_TABLE_NAME);
            ASSERT_EQ(gFdbOrch, nullptr);
            gFdbOrch = new FdbOrch(m_app_db.get(), app_fdb_tables, stateDbFdb, stateMclagDbFdb, gPortsOrch,
                                   m_config_db.get());

            ASSERT_EQ(gNeighOrch, nullptr);
            gNeighOrch = new NeighOrch(m_app_db.get(), APP_NEIGH_TABLE_NAME, gIntfsOrch, gFdbOrch, gPortsOrch, m_chassis_app_db.get());

            ASSERT_EQ(gTunneldecapOrch, nullptr);
            vector<string> tunnel_tables = {
                APP_TUNNEL_DECAP_TABLE_NAME,
                APP_TUNNEL_DECAP_TERM_TABLE_NAME
            };
            gTunneldecapOrch = new TunnelDecapOrch(m_app_db.get(), m_state_db.get(), m_config_db.get(), tunnel_tables);

            vector<string> mux_tables = {
                CFG_MUX_CABLE_TABLE_NAME,
                CFG_PEER_SWITCH_TABLE_NAME
            };
            auto* mux_orch = new MuxOrch(m_config_db.get(), mux_tables, gTunneldecapOrch, gNeighOrch, gFdbOrch);
            gDirectory.set(mux_orch);

            ASSERT_EQ(gFgNhgOrch, nullptr);
            const int fgnhgorch_pri = 15;

            vector<table_name_with_pri_t> fgnhg_tables = {
                { CFG_FG_NHG,                 fgnhgorch_pri },
                { CFG_FG_NHG_PREFIX,          fgnhgorch_pri },
                { CFG_FG_NHG_MEMBER,          fgnhgorch_pri }
            };
            gFgNhgOrch = new FgNhgOrch(m_config_db.get(), m_app_db.get(), m_state_db.get(), fgnhg_tables, gNeighOrch, gIntfsOrch, gVrfOrch);

            ASSERT_EQ(gSrv6Orch, nullptr);
            TableConnector srv6_sid_list_table(m_app_db.get(), APP_SRV6_SID_LIST_TABLE_NAME);
            TableConnector srv6_my_sid_table(m_app_db.get(), APP_SRV6_MY_SID_TABLE_NAME);
            TableConnector srv6_my_sid_cfg_table(m_config_db.get(), CFG_SRV6_MY_SID_TABLE_NAME);

            vector<TableConnector> srv6_tables = {
                srv6_sid_list_table,
                srv6_my_sid_table,
                srv6_my_sid_cfg_table
            };
            gSrv6Orch = new Srv6Orch(m_config_db.get(), m_app_db.get(), srv6_tables, gSwitchOrch, gVrfOrch, gNeighOrch);

            // Start FlowCounterRouteOrch
            static const  vector<string> route_pattern_tables = {
                CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME,
            };
            gFlowCounterRouteOrch = new FlowCounterRouteOrch(m_config_db.get(), route_pattern_tables);

            ASSERT_EQ(gRouteOrch, nullptr);
            const int routeorch_pri = 5;
            vector<table_name_with_pri_t> route_tables = {
                { APP_ROUTE_TABLE_NAME,        routeorch_pri },
                { APP_LABEL_ROUTE_TABLE_NAME,  routeorch_pri }
            };
            gRouteOrch = new RouteOrch(m_app_db.get(), route_tables, gSwitchOrch, gNeighOrch, gIntfsOrch, gVrfOrch, gFgNhgOrch, gSrv6Orch);
            gNhgOrch = new NhgOrch(m_app_db.get(), APP_NEXTHOP_GROUP_TABLE_NAME);

            // Recreate buffer orch to read populated data
            vector<string> buffer_tables = { APP_BUFFER_POOL_TABLE_NAME,
                                             APP_BUFFER_PROFILE_TABLE_NAME,
                                             APP_BUFFER_QUEUE_TABLE_NAME,
                                             APP_BUFFER_PG_TABLE_NAME,
                                             APP_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME,
                                             APP_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME };

            gBufferOrch = new BufferOrch(m_app_db.get(), m_config_db.get(), m_state_db.get(), buffer_tables);

            Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

            // Get SAI default ports to populate DB
            auto ports = ut_helper::getInitialSaiPorts();

            // Populate pot table with SAI ports
            for (const auto &it : ports)
            {
                portTable.set(it.first, it.second);
                portTable.set(it.first, {{ "oper_status", "up" }});
            }

            // Set PortConfigDone
            portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
            gPortsOrch->addExistingData(&portTable);
            static_cast<Orch *>(gPortsOrch)->doTask();

            portTable.set("PortInitDone", { { "lanes", "0" } });
            gPortsOrch->addExistingData(&portTable);
            static_cast<Orch *>(gPortsOrch)->doTask();

            // Prepare interface table
            Table intfTable = Table(m_app_db.get(), APP_INTF_TABLE_NAME);
            intfTable.set("Ethernet0", { {"NULL", "NULL" },
                                         {"mac_addr", "00:00:00:00:00:00" }});
            intfTable.set("Ethernet0:10.0.0.1/24", { { "scope", "global" },
                                                     { "family", "IPv4" }});
            gIntfsOrch->addExistingData(&intfTable);
            static_cast<Orch *>(gIntfsOrch)->doTask();

            // Prepare neighbor table
            Table neighborTable = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);

            map<string, string> neighborIp2Mac = {{"10.0.0.2", "00:00:0a:00:00:02" },
                                                  {"10.0.0.3", "00:00:0a:00:00:03" } };
            neighborTable.set("Ethernet0:10.0.0.2", { {"neigh", neighborIp2Mac["10.0.0.2"]},
                                                      {"family", "IPv4" }});
            neighborTable.set("Ethernet0:10.0.0.3", { {"neigh", neighborIp2Mac["10.0.0.3"]},
                                                      {"family", "IPv4" }});
            gNeighOrch->addExistingData(&neighborTable);
            static_cast<Orch *>(gNeighOrch)->doTask();

            //Prepare route table
            Table routeTable = Table(m_app_db.get(), APP_ROUTE_TABLE_NAME);
            routeTable.set("1.1.1.1/32", { {"ifname", "Ethernet0" },
                                           {"nexthop", "10.0.0.2" }});
            routeTable.set("0.0.0.0/0", { {"ifname", "Ethernet0" },
                                           {"nexthop", "10.0.0.2" }});
            gRouteOrch->addExistingData(&routeTable);
            static_cast<Orch *>(gRouteOrch)->doTask();

            // Enable flow counter
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({"FLOW_CNT_ROUTE", "SET", { {"FLEX_COUNTER_STATUS", "enable"}, {"POLL_INTERVAL", "10000"}}});
            auto consumer = dynamic_cast<Consumer *>(flexCounterOrch->getExecutor(CFG_FLEX_COUNTER_TABLE_NAME));
            consumer->addToSync(entries);
            static_cast<Orch *>(flexCounterOrch)->doTask();

            static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
            return;
        }

        void TearDown() override
        {
            delete m_vnet_rt_orch;
            m_vnet_rt_orch = nullptr;

            delete m_cfg_vnet_rt_orch;
            m_cfg_vnet_rt_orch = nullptr;

            delete m_vnet_orch;
            m_vnet_orch = nullptr;

            delete m_vxlan_tunnel_orch;
            m_vxlan_tunnel_orch = nullptr;

            gDirectory.m_values.clear();

            delete gCrmOrch;
            gCrmOrch = nullptr;

            delete gSwitchOrch;
            gSwitchOrch = nullptr;

            delete gBfdOrch;
            gBfdOrch = nullptr;

            delete gSrv6Orch;
            gSrv6Orch = nullptr;

            delete gNeighOrch;
            gNeighOrch = nullptr;

            delete gTunneldecapOrch;
            gTunneldecapOrch = nullptr;

            delete gFdbOrch;
            gFdbOrch = nullptr;

            delete gPortsOrch;
            gPortsOrch = nullptr;

            delete gIntfsOrch;
            gIntfsOrch = nullptr;

            delete gFgNhgOrch;
            gFgNhgOrch = nullptr;

            delete gRouteOrch;
            gRouteOrch = nullptr;

            delete gNhgOrch;
            gNhgOrch = nullptr;

            delete gBufferOrch;
            gBufferOrch = nullptr;

            delete gVrfOrch;
            gVrfOrch = nullptr;

            delete gFlowCounterRouteOrch;
            gFlowCounterRouteOrch = nullptr;

            sai_counter_api = pold_sai_counter_api;
            ut_helper::uninitSaiApi();
            testing_db::reset();
            return;
        }
    };

    TEST_F(FlowcounterRouteOrchTest, FlowcounterRouteOrchTestPatternAddDel)
    {
         std::deque<KeyOpFieldsValuesTuple> entries;
        // Setting route pattern
        auto current_counter_num = num_created_counter;
        entries.push_back({"1.1.1.0/24", "SET", { {"max_match_count", "10"}}});
        auto consumer = dynamic_cast<Consumer *>(gFlowCounterRouteOrch->getExecutor(CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_TRUE(num_created_counter - current_counter_num == 1);

        // Deleting route pattern
        current_counter_num = num_created_counter;
        entries.push_back({"1.1.1.0/24", "DEL", { {"max_match_count", "10"}}});
        consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_TRUE(current_counter_num - num_created_counter == 1);

    }

    TEST_F(FlowcounterRouteOrchTest, DelayAddVRF)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        // Setting route pattern with VRF does not exist
        auto current_counter_num = num_created_counter;
        entries.push_back({"Vrf1|1.1.1.0/24", "SET", { {"max_match_count", "10"}}});
        auto consumer = dynamic_cast<Consumer *>(gFlowCounterRouteOrch->getExecutor(CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_TRUE(num_created_counter - current_counter_num == 0);

        // Create VRF
        entries.push_back({"Vrf1", "SET", { {"v4", "true"} }});
        auto vrf_consumer = dynamic_cast<Consumer *>(gVrfOrch->getExecutor(APP_VRF_TABLE_NAME));
        vrf_consumer->addToSync(entries);
        static_cast<Orch *>(gVrfOrch)->doTask();
        ASSERT_TRUE(num_created_counter - current_counter_num == 0);

        // Add route to VRF
        Table routeTable = Table(m_app_db.get(), APP_ROUTE_TABLE_NAME);
        routeTable.set("Vrf1:1.1.1.1/32", { {"ifname", "Ethernet0" },
                                            {"nexthop", "10.0.0.2" }});
        gRouteOrch->addExistingData(&routeTable);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_TRUE(num_created_counter - current_counter_num == 1);

        // Deleting route pattern
        current_counter_num = num_created_counter;
        entries.clear();
        entries.push_back({"Vrf1|1.1.1.0/24", "DEL", { {"max_match_count", "10"}}});
        consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_TRUE(current_counter_num - num_created_counter == 1);

        // Deleting VRF
        entries.push_back({"Vrf1", "DEL", { {"v4", "true"} }});
        vrf_consumer->addToSync(entries);
        static_cast<Orch *>(gVrfOrch)->doTask();
    }

    TEST_F(FlowcounterRouteOrchTest, DelayAddVRFMultiplePatterns)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        // Setting two route patterns with VRF does not exist
        auto current_counter_num = num_created_counter;
        entries.push_back({"Vrf1|1.1.1.0/24", "SET", { {"max_match_count", "10"}}});
        entries.push_back({"Vrf1|2.2.2.0/24", "SET", { {"max_match_count", "10"}}});
        auto consumer = dynamic_cast<Consumer *>(gFlowCounterRouteOrch->getExecutor(CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_TRUE(num_created_counter - current_counter_num == 0);

        // Create VRF
        entries.clear();
        entries.push_back({"Vrf1", "SET", { {"v4", "true"} }});
        auto vrf_consumer = dynamic_cast<Consumer *>(gVrfOrch->getExecutor(APP_VRF_TABLE_NAME));
        vrf_consumer->addToSync(entries);
        static_cast<Orch *>(gVrfOrch)->doTask();
        ASSERT_TRUE(num_created_counter - current_counter_num == 0);

        // Add one route for each pattern
        Table routeTable = Table(m_app_db.get(), APP_ROUTE_TABLE_NAME);
        routeTable.set("Vrf1:1.1.1.1/32", { {"ifname", "Ethernet0" },
                                            {"nexthop", "10.0.0.2" }});
        routeTable.set("Vrf1:2.2.2.1/32", { {"ifname", "Ethernet0" },
                                            {"nexthop", "10.0.0.2" }});
        gRouteOrch->addExistingData(&routeTable);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_TRUE(num_created_counter - current_counter_num == 2);

        // Deleting route patterns
        current_counter_num = num_created_counter;
        entries.clear();
        entries.push_back({"Vrf1|1.1.1.0/24", "DEL", { {"max_match_count", "10"}}});
        entries.push_back({"Vrf1|2.2.2.0/24", "DEL", { {"max_match_count", "10"}}});
        consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_TRUE(current_counter_num - num_created_counter == 2);

        // Deleting VRF
        entries.clear();
        entries.push_back({"Vrf1", "DEL", { {"v4", "true"} }});
        vrf_consumer->addToSync(entries);
        static_cast<Orch *>(gVrfOrch)->doTask();
    }

    TEST_F(FlowcounterRouteOrchTest, DelayAddVnet)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        auto pattern_consumer = dynamic_cast<Consumer *>(gFlowCounterRouteOrch->getExecutor(CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME));

        // Add default-VRF pattern (matches pre-existing 1.1.1.1/32) and VNET pattern before Vnet1 exists
        auto current_counter_num = num_created_counter;
        entries.push_back({"1.1.1.0/24", "SET", { {"max_match_count", "10"} }});
        entries.push_back({"Vnet1|2.2.2.0/24", "SET", { {"max_match_count", "10"} }});
        pattern_consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_EQ(num_created_counter - current_counter_num, 1);

        // Create VXLAN tunnel and non-default-scope VNET
        Table tunnelTable(m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
        tunnelTable.set("tunnel1", { {"src_ip", "10.0.0.1"} });
        m_vxlan_tunnel_orch->addExistingData(&tunnelTable);
        static_cast<Orch *>(m_vxlan_tunnel_orch)->doTask();

        Table vnetTable(m_app_db.get(), APP_VNET_TABLE_NAME);
        vnetTable.set("Vnet1", { {"vxlan_tunnel", "tunnel1"}, {"vni", "10001"} });
        m_vnet_orch->addExistingData(&vnetTable);
        static_cast<Orch *>(m_vnet_orch)->doTask();
        ASSERT_TRUE(m_vnet_orch->isVnetExists("Vnet1"));
        sai_object_id_t vnet_vr_id = SAI_NULL_OBJECT_ID;
        ASSERT_TRUE(m_vnet_orch->getVrfIdByVnetName("Vnet1", vnet_vr_id));
        ASSERT_NE(vnet_vr_id, gVirtualRouterId);

        // Default-VRF pattern still counts new default-VRF routes
        current_counter_num = num_created_counter;
        Table routeTable(m_app_db.get(), APP_ROUTE_TABLE_NAME);
        routeTable.set("1.1.1.2/32", { {"ifname", "Ethernet0"}, {"nexthop", "10.0.0.2"} });
        gRouteOrch->addExistingData(&routeTable);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_EQ(num_created_counter - current_counter_num, 1);

        // Vnet1 pattern was bound on VNET creation and counts routes added to Vnet1
        current_counter_num = num_created_counter;
        Table vnetCfgRouteTable(m_config_db.get(), CFG_VNET_RT_TUNNEL_TABLE_NAME);
        vnetCfgRouteTable.set("Vnet1|2.2.2.1/32", { {"endpoint", "10.0.0.2"} });
        m_cfg_vnet_rt_orch->addExistingData(&vnetCfgRouteTable);
        static_cast<Orch *>(m_cfg_vnet_rt_orch)->doTask();
        Table vnetAppRouteTable(m_app_db.get(), APP_VNET_RT_TUNNEL_TABLE_NAME);
        m_vnet_rt_orch->addExistingData(&vnetAppRouteTable);
        static_cast<Orch *>(m_vnet_rt_orch)->doTask();
        ASSERT_EQ(num_created_counter - current_counter_num, 1);

        // Remove VNET route and delete Vnet1; default-VRF pattern remains active
        current_counter_num = num_created_counter;
        auto vnet_rt_consumer = dynamic_cast<Consumer *>(m_vnet_rt_orch->getExecutor(APP_VNET_RT_TUNNEL_TABLE_NAME));
        vnet_rt_consumer->addToSync({{"Vnet1:2.2.2.1/32", DEL_COMMAND, {}}});
        static_cast<Orch *>(m_vnet_rt_orch)->doTask(*vnet_rt_consumer);
        ASSERT_EQ(current_counter_num - num_created_counter, 1);

        auto vnet_consumer = dynamic_cast<Consumer *>(m_vnet_orch->getExecutor(APP_VNET_TABLE_NAME));
        vnet_consumer->addToSync({{"Vnet1", DEL_COMMAND, {}}});
        static_cast<Orch *>(m_vnet_orch)->doTask(*vnet_consumer);
        ASSERT_FALSE(m_vnet_orch->isVnetExists("Vnet1"));

        current_counter_num = num_created_counter;
        routeTable.set("1.1.1.3/32", { {"ifname", "Ethernet0"}, {"nexthop", "10.0.0.2"} });
        gRouteOrch->addExistingData(&routeTable);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_EQ(num_created_counter - current_counter_num, 1);

        // Cleanup patterns and tunnel
        current_counter_num = num_created_counter;
        entries.clear();
        entries.push_back({"1.1.1.0/24", "DEL", { {"max_match_count", "10"} }});
        entries.push_back({"Vnet1|2.2.2.0/24", "DEL", { {"max_match_count", "10"} }});
        pattern_consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_EQ(current_counter_num - num_created_counter, 3);

        auto tunnel_consumer = dynamic_cast<Consumer *>(m_vxlan_tunnel_orch->getExecutor(APP_VXLAN_TUNNEL_TABLE_NAME));
        tunnel_consumer->addToSync({{"tunnel1", DEL_COMMAND, {}}});
        static_cast<Orch *>(m_vxlan_tunnel_orch)->doTask(*tunnel_consumer);
    }

    TEST_F(FlowcounterRouteOrchTest, DeleteDefaultScopeVnetKeepsDefaultVrfCounters)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        auto pattern_consumer = dynamic_cast<Consumer *>(gFlowCounterRouteOrch->getExecutor(CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME));

        // Add default-VRF pattern (matches pre-existing 1.1.1.1/32)
        auto current_counter_num = num_created_counter;
        entries.push_back({"1.1.1.0/24", "SET", { {"max_match_count", "10"} }});
        pattern_consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_EQ(num_created_counter - current_counter_num, 1);

        // Create VXLAN tunnel and scope=default VNET, then delete the VNET
        Table tunnelTable(m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
        tunnelTable.set("tunnel1", { {"src_ip", "10.0.0.1"} });
        m_vxlan_tunnel_orch->addExistingData(&tunnelTable);
        static_cast<Orch *>(m_vxlan_tunnel_orch)->doTask();

        Table vnetTable(m_app_db.get(), APP_VNET_TABLE_NAME);
        vnetTable.set("VnetDefault", { {"vxlan_tunnel", "tunnel1"}, {"vni", "10002"}, {"scope", "default"} });
        m_vnet_orch->addExistingData(&vnetTable);
        static_cast<Orch *>(m_vnet_orch)->doTask();
        ASSERT_TRUE(m_vnet_orch->isVnetExists("VnetDefault"));

        current_counter_num = num_created_counter;
        auto vnet_consumer = dynamic_cast<Consumer *>(m_vnet_orch->getExecutor(APP_VNET_TABLE_NAME));
        vnet_consumer->addToSync({{"VnetDefault", DEL_COMMAND, {}}});
        static_cast<Orch *>(m_vnet_orch)->doTask(*vnet_consumer);
        ASSERT_FALSE(m_vnet_orch->isVnetExists("VnetDefault"));
        ASSERT_EQ(num_created_counter, current_counter_num);

        // Default-VRF pattern still binds counters to newly added matching routes
        Table routeTable(m_app_db.get(), APP_ROUTE_TABLE_NAME);
        routeTable.set("1.1.1.2/32", { {"ifname", "Ethernet0"}, {"nexthop", "10.0.0.2"} });
        gRouteOrch->addExistingData(&routeTable);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_EQ(num_created_counter - current_counter_num, 1);

        // Cleanup pattern and tunnel (both 1.1.1.1/32 and 1.1.1.2/32 counters are released)
        current_counter_num = num_created_counter;
        entries.clear();
        entries.push_back({"1.1.1.0/24", "DEL", { {"max_match_count", "10"} }});
        pattern_consumer->addToSync(entries);
        static_cast<Orch *>(gFlowCounterRouteOrch)->doTask();
        ASSERT_EQ(current_counter_num - num_created_counter, 2);

        auto tunnel_consumer = dynamic_cast<Consumer *>(m_vxlan_tunnel_orch->getExecutor(APP_VXLAN_TUNNEL_TABLE_NAME));
        tunnel_consumer->addToSync({{"tunnel1", DEL_COMMAND, {}}});
        static_cast<Orch *>(m_vxlan_tunnel_orch)->doTask(*tunnel_consumer);
    }
}
