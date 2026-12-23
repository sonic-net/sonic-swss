#include "json.h"
#include "../ut_helper.h"
#include "../mock_orchagent_main.h"
#include "../mock_table.h"
#include "notifier.h"
#include "port.h"
#define private public // Need to modify internal cache
#include "portsorch.h"
#include "fdborch.h"
#include "crmorch.h"
#undef private
#include "json.h"
#include "sai_serialize.h"
#include "../notifications_orch_test_helper.h"

#define ETH0 "Ethernet0"
#define VLAN40 "Vlan40"
#define VXLAN_REMOTE "Vxlan_1.1.1.1"

extern redisReply *mockReply;
extern CrmOrch*  gCrmOrch;

/*
Test Fixture 
*/
namespace fdb_syncd_flush_test
{

    sai_fdb_api_t ut_sai_fdb_api;
    sai_fdb_api_t *pold_sai_fdb_api;
    static int g_sai_flush_call_count = 0;

    sai_status_t _ut_stub_sai_create_fdb_entry (
        _In_ const sai_fdb_entry_t *fdb_entry,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
    {
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_stub_sai_flush_fdb_entries(
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
    {
        g_sai_flush_call_count++;
        return SAI_STATUS_SUCCESS;
    }

    void _hook_sai_fdb_api()
    {
        ut_sai_fdb_api = *sai_fdb_api;
        pold_sai_fdb_api = sai_fdb_api;
        ut_sai_fdb_api.create_fdb_entry = _ut_stub_sai_create_fdb_entry;
        ut_sai_fdb_api.flush_fdb_entries = _ut_stub_sai_flush_fdb_entries;
        sai_fdb_api = &ut_sai_fdb_api;
    }
    void _unhook_sai_fdb_api()
    {
        sai_fdb_api = pold_sai_fdb_api;
    }
    struct FdbOrchTest : public ::testing::Test
    {   
        std::shared_ptr<swss::DBConnector> m_config_db;
        std::shared_ptr<swss::DBConnector> m_app_db;
        std::shared_ptr<swss::DBConnector> m_state_db;
        std::shared_ptr<swss::DBConnector> m_asic_db;
        std::shared_ptr<swss::DBConnector> m_chassis_app_db;
        std::shared_ptr<PortsOrch> m_portsOrch;
        std::shared_ptr<FdbOrch> m_fdborch;
        VxlanTunnelOrch *m_vxlanTunnelOrch = nullptr;

        virtual void SetUp() override
        {   

            testing_db::reset();

            map<string, string> profile = {
                { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
            };

            ut_helper::initSaiApi(profile);

            /* Create Switch */
            sai_attribute_t attr;
            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;
            auto status = sai_switch_api->create_switch(&gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            m_config_db = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
            m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);
            m_asic_db = std::make_shared<swss::DBConnector>("ASIC_DB", 0);

            // Construct dependencies
            // 1) SwitchOrch
            TableConnector stateDbSwitchTable(m_state_db.get(), "SWITCH_CAPABILITY");
            TableConnector app_switch_table(m_app_db.get(), APP_SWITCH_TABLE_NAME);
            TableConnector conf_asic_sensors(m_config_db.get(), CFG_ASIC_SENSORS_TABLE_NAME);

            vector<TableConnector> switch_tables = {
                conf_asic_sensors,
                app_switch_table
            };

            ASSERT_EQ(gSwitchOrch, nullptr);
            gSwitchOrch = new SwitchOrch(m_app_db.get(), switch_tables, stateDbSwitchTable);

            // 2) Portsorch
            const int portsorch_base_pri = 40;

            vector<table_name_with_pri_t> ports_tables = {
                { APP_PORT_TABLE_NAME, portsorch_base_pri + 5 },
                { APP_VLAN_TABLE_NAME, portsorch_base_pri + 2 },
                { APP_VLAN_MEMBER_TABLE_NAME, portsorch_base_pri },
                { APP_LAG_TABLE_NAME, portsorch_base_pri + 4 },
                { APP_LAG_MEMBER_TABLE_NAME, portsorch_base_pri }
            };

            m_portsOrch = std::make_shared<PortsOrch>(m_app_db.get(), m_state_db.get(), ports_tables, m_chassis_app_db.get());

            // 3) Crmorch
            ASSERT_EQ(gCrmOrch, nullptr);
            gCrmOrch = new CrmOrch(m_config_db.get(), CFG_CRM_TABLE_NAME);
            m_vxlanTunnelOrch = new VxlanTunnelOrch(m_state_db.get(), m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
            gDirectory.set(m_vxlanTunnelOrch);

            // Construct fdborch
            vector<table_name_with_pri_t> app_fdb_tables = {
                { APP_FDB_TABLE_NAME,        FdbOrch::fdborch_pri},
                { APP_VXLAN_FDB_TABLE_NAME,  FdbOrch::fdborch_pri},
                { APP_MCLAG_FDB_TABLE_NAME,  FdbOrch::fdborch_pri}
            };

            TableConnector stateDbFdb(m_state_db.get(), STATE_FDB_TABLE_NAME);
            TableConnector stateMclagDbFdb(m_state_db.get(), STATE_MCLAG_REMOTE_FDB_TABLE_NAME);

            m_fdborch = std::make_shared<FdbOrch>(m_app_db.get(),
                                                  app_fdb_tables,
                                                  stateDbFdb,
                                                  stateMclagDbFdb,
                                                  m_portsOrch.get(),
                                                  m_config_db.get());

            ASSERT_EQ(gVrfOrch, nullptr);
            gVrfOrch = new VRFOrch(m_app_db.get(), APP_VRF_TABLE_NAME, m_state_db.get(), STATE_VRF_OBJECT_TABLE_NAME);

            ASSERT_EQ(gIntfsOrch, nullptr);
            vector<table_name_with_pri_t> intf_tables = {
                { APP_INTF_TABLE_NAME, IntfsOrch::intfsorch_pri }
            };
            gIntfsOrch = new IntfsOrch(m_app_db.get(), intf_tables, gVrfOrch, m_chassis_app_db.get());

            ASSERT_EQ(gNeighOrch, nullptr);
            gNeighOrch = new NeighOrch(m_app_db.get(), APP_NEIGH_TABLE_NAME, gIntfsOrch, m_fdborch.get(), m_portsOrch.get(), m_chassis_app_db.get());
        }

        virtual void TearDown() override {
            delete gSwitchOrch;
            gSwitchOrch = nullptr;
            delete gCrmOrch;
            gCrmOrch = nullptr;

            delete m_vxlanTunnelOrch;
            m_vxlanTunnelOrch = nullptr;

            gDirectory.m_values.clear();

            delete gVrfOrch;
            gVrfOrch = nullptr;

            delete gIntfsOrch;
            gIntfsOrch = nullptr;

            delete gNeighOrch;
            gNeighOrch = nullptr;

            ut_helper::uninitSaiApi();
        }
    };

    /* Helper Methods */
    void setUpVlan(PortsOrch* m_portsOrch){
        /* Updates portsOrch internal cache for Vlan40 */
        std::string alias = VLAN40;
        sai_object_id_t oid = 0x26000000000796;

        Port vlan(alias, Port::VLAN);
        vlan.m_vlan_info.vlan_oid = oid;
        vlan.m_vlan_info.vlan_id = 40;
        vlan.m_members = set<string>();

        m_portsOrch->m_portList[alias] = vlan;
        m_portsOrch->m_port_ref_count[alias] = 0;
        m_portsOrch->saiOidToAlias[oid] = alias;
    }

    void setUpPort(PortsOrch* m_portsOrch){
        /* Updates portsOrch internal cache for Ethernet0 */
        std::string alias = ETH0;
        sai_object_id_t oid = 0x10000000004a4;

        Port port(alias, Port::PHY);
        port.m_index = 1;
        port.m_port_id = oid;
        port.m_hif_id = 0xd00000000056e;

        m_portsOrch->m_portList[alias] = port;
        m_portsOrch->saiOidToAlias[oid] =  alias;
    }

    void setUpVxlanPort(PortsOrch* m_portsOrch){
        /* Updates portsOrch internal cache for Ethernet0 */
        std::string alias = VXLAN_REMOTE;
        sai_object_id_t oid = 0x10000000004a5;

        Port port(alias, Port::PHY);
        m_portsOrch->m_portList[alias] = port;
        m_portsOrch->saiOidToAlias[oid] =  alias;
    }


    void setUpVlanMember(PortsOrch* m_portsOrch){
        /* Updates portsOrch internal cache for adding Ethernet0 into Vlan40 */
        sai_object_id_t bridge_port_id = 0x3a000000002c33;
        
        /* Add Bridge Port */
        m_portsOrch->m_portList[ETH0].m_bridge_port_id = bridge_port_id;
        m_portsOrch->saiOidToAlias[bridge_port_id] = ETH0;
        m_portsOrch->m_portList[VLAN40].m_members.insert(ETH0);
    }

    void setUpVxlanMember(PortsOrch* m_portsOrch){
        /* Updates portsOrch internal cache for adding Ethernet0 into Vlan40 */
        sai_object_id_t bridge_port_id = 0x3a000000002c34;

        /* Add Bridge Port */
        m_portsOrch->m_portList[VXLAN_REMOTE].m_bridge_port_id = bridge_port_id;
        m_portsOrch->saiOidToAlias[bridge_port_id] = VXLAN_REMOTE;
        m_portsOrch->m_portList[VLAN40].m_members.insert(VXLAN_REMOTE);
    }

    void triggerUpdate(FdbOrch* m_fdborch,
                       sai_fdb_event_t type,
                       vector<uint8_t> mac_addr,
                       sai_object_id_t bridge_port_id,
                       sai_object_id_t bv_id){
        sai_fdb_entry_t entry;
        for (int i = 0; i < (int)mac_addr.size(); i++){
            *(entry.mac_address+i) = mac_addr[i];
        }
        entry.bv_id = bv_id;
        m_fdborch->update(type, &entry, bridge_port_id, SAI_FDB_ENTRY_TYPE_DYNAMIC);
    }
}

namespace fdb_syncd_flush_test
{
    /* Test Vlan Flush Request from Top to Bottom */
    TEST_F(FdbOrchTest, FlushVlanFdbRequest)
    {   
        _hook_sai_fdb_api();

        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        portTable.set("PortInitDone", { { "lanes", "0" } });
        m_portsOrch->addExistingData(&portTable);

        /* Set all ports to ready */
        static_cast<Orch *>(m_portsOrch.get())->doTask();

        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());
        g_sai_flush_call_count = 0;

        /* Generate a FDB Flush request for VLAN */
        auto exec = static_cast<Notifier *>(m_fdborch->getExecutor("FLUSHFDBREQUEST"));
        auto consumer = exec->getNotificationConsumer();
    
        /* Construct JSON payload in format: [["VLAN", "40"]] */
        std::vector<FieldValueTuple> notifyValues;
        FieldValueTuple opdata("VLAN", "40");
        notifyValues.push_back(opdata); 
        std::string msg = swss::JSon::buildJson(notifyValues);
        
        mockReply = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->type = REDIS_REPLY_ARRAY;
        mockReply->elements = 3;
        mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
        
        mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[2]->type = REDIS_REPLY_STRING;
        mockReply->element[2]->str = (char *)calloc(1, msg.length() + 1);
        memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());
        mockReply->element[2]->len = (int)msg.length();

        /* Trigger data reading and execute the task */
        consumer->readData(); 
        m_fdborch->doTask(*consumer);
        mockReply = nullptr;

        /* Final verification */
        ASSERT_EQ(g_sai_flush_call_count, 1);
        _unhook_sai_fdb_api();
    }

    /* Test Port Vlan Flush Request from Top to Bottom */
    TEST_F(FdbOrchTest, FlushPortVlanFdbRequest)
    {
        _hook_sai_fdb_api();
        
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        portTable.set("PortInitDone", { { "lanes", "0" } });
        m_portsOrch->addExistingData(&portTable);

        /* Set all ports to ready */
        static_cast<Orch *>(m_portsOrch.get())->doTask();

        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());
        g_sai_flush_call_count = 0;

        /* Generate a FDB Flush request for PORT + VLAN */
        auto exec = static_cast<Notifier *>(m_fdborch->getExecutor("FLUSHFDBREQUEST"));
        auto consumer = exec->getNotificationConsumer();

        /* Input format: port_alias|vlanId */
        std::vector<FieldValueTuple> notifyValues;
        FieldValueTuple opdata("PORTVLAN", "Ethernet0|40");
        notifyValues.push_back(opdata); 
        std::string msg = swss::JSon::buildJson(notifyValues);

        mockReply = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->type = REDIS_REPLY_ARRAY;
        mockReply->elements = 3; 
        mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
    
        mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[2]->type = REDIS_REPLY_STRING;
        mockReply->element[2]->str = (char *)calloc(1, msg.length() + 1);
        memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());
        mockReply->element[2]->len = (int)msg.length();

        /* Trigger processing */
        consumer->readData(); 
        m_fdborch->doTask(*consumer);
        mockReply = nullptr;

        /* Final verification */
        ASSERT_EQ(g_sai_flush_call_count, 1);
        _unhook_sai_fdb_api();
    }

    /* Test Consolidated Flush Per Vlan and Per Port */
    TEST_F(FdbOrchTest, ConsolidatedFlushVlanandPort)
    {   
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());

        /* Event 1: Learn a dynamic FDB Entry */
        // 7c:fe:90:12:22:ec
        vector<uint8_t> mac_addr = {124, 254, 144, 18, 34, 236};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);

        string port;
        string entry_type;

        /* Make sure fdb_count is incremented as expected */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);

        /* Make sure state db is updated as expected */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), true);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), true);
        
        ASSERT_EQ(port, "Ethernet0");
        ASSERT_EQ(entry_type, "dynamic");

        /* Event 2: Generate a FDB Flush per port and per vlan */
        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        for (map<FdbEntry, FdbData>::iterator it = m_fdborch->m_entries.begin(); it != m_fdborch->m_entries.end(); it++)
        {
            it->second.is_flush_pending = true;
        }
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);

        /* make sure fdb_counters are decremented */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 0);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 0);

        /* Make sure state db is cleared */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), false);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), false);
    }

    /* Test Consolidated Flush All */
    TEST_F(FdbOrchTest, ConsolidatedFlushAll)
    {   
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());

        /* Event 1: Learn a dynamic FDB Entry */
        // 7c:fe:90:12:22:ec
        vector<uint8_t> mac_addr = {124, 254, 144, 18, 34, 236};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);
        
        string port;
        string entry_type;

        /* Make sure fdb_count is incremented as expected */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);

        /* Make sure state db is updated as expected */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), true);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), true);
        
        ASSERT_EQ(port, "Ethernet0");
        ASSERT_EQ(entry_type, "dynamic");

        /* Event2: Send a Consolidated Flush response from syncd */
        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        for (map<FdbEntry, FdbData>::iterator it = m_fdborch->m_entries.begin(); it != m_fdborch->m_entries.end(); it++)
        {
            it->second.is_flush_pending = true;
        }
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, SAI_NULL_OBJECT_ID,
                      SAI_NULL_OBJECT_ID);

        /* make sure fdb_counters are decremented */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 0);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 0);

        /* Make sure state db is cleared */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), false);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), false);
    }

    /* Test Consolidated Flush per VLAN BV_ID */
    TEST_F(FdbOrchTest, ConsolidatedFlushVlan)
    {   
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());

        /* Event 1: Learn a dynamic FDB Entry */
        // 7c:fe:90:12:22:ec
        vector<uint8_t> mac_addr = {124, 254, 144, 18, 34, 236};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);
        
        string port;
        string entry_type;

        /* Make sure fdb_count is incremented as expected */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);

        /* Make sure state db is updated as expected */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), true);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), true);
        
        ASSERT_EQ(port, "Ethernet0");
        ASSERT_EQ(entry_type, "dynamic");

        /* Event2: Send a Consolidated Flush response from syncd for vlan */
        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        for (map<FdbEntry, FdbData>::iterator it = m_fdborch->m_entries.begin(); it != m_fdborch->m_entries.end(); it++)
        {
            it->second.is_flush_pending = true;
        }
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, SAI_NULL_OBJECT_ID,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);

        /* make sure fdb_counters are decremented */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 0);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 0);

        /* Make sure state db is cleared */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), false);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), false);
    }

    /* Test Consolidated Flush per bridge port id */
    TEST_F(FdbOrchTest, ConsolidatedFlushPort)
    {   
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());

        /* Event 1: Learn a dynamic FDB Entry */
        // 7c:fe:90:12:22:ec
        vector<uint8_t> mac_addr = {124, 254, 144, 18, 34, 236};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);
        
        string port;
        string entry_type;

        /* Make sure fdb_count is incremented as expected */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);

        /* Make sure state db is updated as expected */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), true);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), true);
        
        ASSERT_EQ(port, "Ethernet0");
        ASSERT_EQ(entry_type, "dynamic");

        /* Event2: Send a Consolidated Flush response from syncd for a port */
        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        for (map<FdbEntry, FdbData>::iterator it = m_fdborch->m_entries.begin(); it != m_fdborch->m_entries.end(); it++)
        {
            it->second.is_flush_pending = true;
        }
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      SAI_NULL_OBJECT_ID);

        /* make sure fdb_counters are decremented */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 0);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 0);

        /* Make sure state db is cleared */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), false);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), false);
    }

    //* Test Consolidated Flush Per Vlan and Per Port, but the bridge_port_id from the internal cache is already deleted */
    TEST_F(FdbOrchTest, ConsolidatedFlushVlanandPortBridgeportDeleted)
    {
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());

        /* Event 1: Learn a dynamic FDB Entry */
        // 7c:fe:90:12:22:ec
        vector<uint8_t> mac_addr = {124, 254, 144, 18, 34, 236};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);

        string port;
        string entry_type;

        /* Make sure fdb_count is incremented as expected */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);

        /* Make sure state db is updated as expected */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), true);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), true);

        ASSERT_EQ(port, "Ethernet0");
        ASSERT_EQ(entry_type, "dynamic");

        auto bridge_port_oid = m_portsOrch->m_portList[ETH0].m_bridge_port_id;

        /* Delete the bridge_port_oid in the internal OA cache */
        m_portsOrch->m_portList[ETH0].m_bridge_port_id = SAI_NULL_OBJECT_ID;
        m_portsOrch->saiOidToAlias.erase(bridge_port_oid);

        /* Event 2: Generate a FDB Flush per port and per vlan */
        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        for (map<FdbEntry, FdbData>::iterator it = m_fdborch->m_entries.begin(); it != m_fdborch->m_entries.end(); it++)
        {
            it->second.is_flush_pending = true;
        }
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, bridge_port_oid,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);

        /* make sure fdb_counter for Vlan is decremented */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 0);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 0);

        /* Make sure state db is cleared */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), false);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), false);
    }

    /* Test Flush Per Vlan and Per Port */
    TEST_F(FdbOrchTest, NonConsolidatedFlushVlanandPort)
    {   
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(ETH0), m_portsOrch->m_portList.end());
        setUpVlanMember(m_portsOrch.get());

        /* Event 1: Learn a dynamic FDB Entry */
        // 7c:fe:90:12:22:ec
        vector<uint8_t> mac_addr = {124, 254, 144, 18, 34, 236};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);

        string port;
        string entry_type;

        /* Make sure fdb_count is incremented as expected */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);

        /* Make sure state db is updated as expected */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), true);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), true);
        
        ASSERT_EQ(port, "Ethernet0");
        ASSERT_EQ(entry_type, "dynamic");

        /* Event 2: Generate a non-consilidated FDB Flush per port and per vlan */
        vector<uint8_t> flush_mac_addr = {124, 254, 144, 18, 34, 236};
        for (map<FdbEntry, FdbData>::iterator it = m_fdborch->m_entries.begin(); it != m_fdborch->m_entries.end(); it++)
        {
            it->second.is_flush_pending = true;
        }
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, m_portsOrch->m_portList[ETH0].m_bridge_port_id,
                      m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);

        /* make sure fdb_counters are decremented */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 0);
        ASSERT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 0);

        /* Make sure state db is cleared */
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", port), false);
        ASSERT_EQ(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "type", entry_type), false);
    }

    /* Test Consolidated Flush with origin VXLAN */
    TEST_F(FdbOrchTest, ConsolidatedFlushAllVxLAN)
    {
        _hook_sai_fdb_api();
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpVxlanPort(m_portsOrch.get());
        ASSERT_NE(m_portsOrch->m_portList.find(VLAN40), m_portsOrch->m_portList.end());
        ASSERT_NE(m_portsOrch->m_portList.find(VXLAN_REMOTE), m_portsOrch->m_portList.end());
        setUpVxlanMember(m_portsOrch.get());

        FdbData fdbData;
        fdbData.bridge_port_id = SAI_NULL_OBJECT_ID;
        fdbData.type = "dynamic";
        fdbData.origin = FDB_ORIGIN_VXLAN_ADVERTIZED;
        fdbData.dest_type = FdbDest::VTEP;
        fdbData.dest_value = "1.1.1.1";
        fdbData.esi = "";
        fdbData.vni = 100;
        FdbEntry entry;

        MacAddress mac1 = MacAddress("52:54:00:ac:3a:99");
        entry.mac = mac1;
        entry.port_name = VXLAN_REMOTE;

        entry.bv_id = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        m_fdborch->addFdbEntry(entry, VXLAN_REMOTE, fdbData);

        /* Make sure fdb_count is incremented as expected */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[VXLAN_REMOTE].m_fdb_count, 1);

        /* Event2: Send a Consolidated Flush response from syncd */
        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, SAI_NULL_OBJECT_ID,
                      SAI_NULL_OBJECT_ID);

        /* make sure fdb_counters are decremented */
        ASSERT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        ASSERT_EQ(m_portsOrch->m_portList[VXLAN_REMOTE].m_fdb_count, 1);
        _unhook_sai_fdb_api();
    }

    /*
     * Regression test: sai_fdb_type must not bleed across events in a batch.
     *
     * Before the fix, sai_fdb_type was declared outside the per-event loop in
     * FdbOrch::doTask(NotificationConsumer&). If event[0] carried
     * SAI_FDB_ENTRY_ATTR_TYPE=STATIC and event[1] lacked the attribute, event[1]
     * would incorrectly inherit STATIC type from event[0].
     *
     * We test the fix at two levels:
     *
     * Part A: Direct handleSyncdFlushNotif call.
     *   Verify that a STATIC flush does NOT clear a DYNAMIC entry, and that a
     *   DYNAMIC flush does. This confirms the sai_fdb_type filter works.
     *
     * Part B: Full doTask batch path.
     *   Inject a two-event FLUSHED batch via the NotificationConsumer queue:
     *     event[0]: type=STATIC (consolidated flush, clears nothing)
     *     event[1]: no type attribute (should default to DYNAMIC, clears DYNAMIC entry)
     *   On fixed code event[1] defaults to DYNAMIC -> entry flushed (test passes).
     *   On buggy code event[1] inherits STATIC from event[0] -> entry survives (test fails).
     */
    TEST_F(FdbOrchTest, FdbTypeDoesNotBleedAcrossBatchEvents)
    {
        ASSERT_NE(m_portsOrch, nullptr);
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        setUpVlanMember(m_portsOrch.get());

        m_portsOrch->m_initDone = true;

        sai_object_id_t bv_id      = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        sai_object_id_t bp_id_eth0 = m_portsOrch->m_portList[ETH0].m_bridge_port_id;
        vector<uint8_t> mac_addr = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};

        /* ---- Part A: test the type filter directly ---- */

        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, bp_id_eth0, bv_id);

        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress("aa:bb:cc:dd:ee:01");
        fdb_entry.bv_id = bv_id;

        ASSERT_NE(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "Entry not inserted by LEARN";
        ASSERT_EQ(m_fdborch->m_entries[fdb_entry].sai_fdb_type, SAI_FDB_ENTRY_TYPE_DYNAMIC)
            << "Entry should be DYNAMIC after LEARN";

        m_fdborch->m_entries[fdb_entry].is_flush_pending = true;

        /* STATIC flush must NOT clear a DYNAMIC entry. */
        m_fdborch->handleSyncdFlushNotif(SAI_NULL_OBJECT_ID, SAI_NULL_OBJECT_ID,
                                         MacAddress("00:00:00:00:00:00"),
                                         SAI_FDB_ENTRY_TYPE_STATIC);
        EXPECT_NE(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "DYNAMIC entry incorrectly removed by STATIC flush";

        /* DYNAMIC flush must clear the DYNAMIC entry. */
        m_fdborch->handleSyncdFlushNotif(SAI_NULL_OBJECT_ID, SAI_NULL_OBJECT_ID,
                                         MacAddress("00:00:00:00:00:00"),
                                         SAI_FDB_ENTRY_TYPE_DYNAMIC);
        EXPECT_EQ(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "DYNAMIC entry survived DYNAMIC flush";

        /* ---- Part B: test the full doTask batch deserialization path ---- */

        /* Re-learn the entry. */
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, bp_id_eth0, bv_id);
        ASSERT_NE(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "Entry not re-learned";
        m_fdborch->m_entries[fdb_entry].is_flush_pending = true;

        /* Build two-event FLUSHED batch:
         *   event[0]: type=STATIC consolidated flush
         *   event[1]: no type attr, consolidated flush (should default to DYNAMIC)
         */
        sai_fdb_event_notification_data_t events[2];
        memset(events, 0, sizeof(events));

        events[0].event_type = SAI_FDB_EVENT_FLUSHED;
        sai_attribute_t attrs0[1];
        attrs0[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
        attrs0[0].value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;
        events[0].attr_count = 1;
        events[0].attr = attrs0;

        events[1].event_type = SAI_FDB_EVENT_FLUSHED;
        events[1].attr_count = 0;
        events[1].attr = nullptr;

        std::string ntf_data = sai_serialize_fdb_event_ntf(2, events);
        std::vector<swss::FieldValueTuple> notifyValues;
        notifyValues.emplace_back("fdb_event", ntf_data);
        std::string msg = swss::JSon::buildJson(notifyValues);

        mockReply = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->type = REDIS_REPLY_ARRAY;
        mockReply->elements = 3;
        mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
        mockReply->element[0] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[1] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[2]->type = REDIS_REPLY_STRING;
        mockReply->element[2]->str = (char *)calloc(1, msg.length() + 1);
        memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());

        m_fdborch->m_fdbNotificationConsumer->readData();
        mockReply = nullptr;

        m_fdborch->doTask(*m_fdborch->m_fdbNotificationConsumer);

        /* Fixed: event[1] defaults to DYNAMIC -> entry flushed -> not in m_entries.
         * Buggy: event[1] inherits STATIC -> entry survives -> still in m_entries. */
        EXPECT_EQ(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "DYNAMIC entry survived: event[1] inherited STATIC type (type bleed regression)";
    }
}

namespace fdb_syncd_flush_test
{
    /* Runs fn with swss ERROR logs sent to stdout and returns what it logged.
       FdbOrchTest logs to syslog, so that is the output restored afterwards. */
    template <typename Fn>
    static string errorLogsOf(Fn fn)
    {
        auto prio = swss::Logger::getMinPrio();
        swss::Logger::swssOutputNotify("orchagent", "STDOUT");
        swss::Logger::setMinPrio(swss::Logger::SWSS_ERROR);
        testing::internal::CaptureStdout();
        fn();
        string out = testing::internal::GetCapturedStdout();
        swss::Logger::setMinPrio(prio);
        swss::Logger::swssOutputNotify("orchagent", "SYSLOG");
        return out;
    }

    /* Vlan40 with member Ethernet0 and one MAC learned on it; returns the MAC */
    static vector<uint8_t> learnOnEth0(PortsOrch* portsOrch, FdbOrch* fdbOrch)
    {
        setUpVlan(portsOrch);
        setUpPort(portsOrch);
        setUpVlanMember(portsOrch);

        // 7c:fe:90:12:22:ec
        vector<uint8_t> mac_addr = {124, 254, 144, 18, 34, 236};
        triggerUpdate(fdbOrch, SAI_FDB_EVENT_LEARNED, mac_addr, portsOrch->m_portList[ETH0].m_bridge_port_id,
                      portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid);
        return mac_addr;
    }

    /* What removeVlanMember and removeBridgePort leave behind: flush pending, bridge port gone */
    static sai_object_id_t removeEth0BridgePort(PortsOrch* portsOrch, FdbOrch* fdbOrch, bool flushed)
    {
        auto bridge_port_oid = portsOrch->m_portList[ETH0].m_bridge_port_id;
        if (flushed)
        {
            for (auto &it : fdbOrch->m_entries)
            {
                it.second.is_flush_pending = true;
            }
        }
        portsOrch->m_portList[ETH0].m_bridge_port_id = SAI_NULL_OBJECT_ID;
        portsOrch->saiOidToAlias.erase(bridge_port_oid);
        portsOrch->m_portList[VLAN40].m_members.erase(ETH0);
        return bridge_port_oid;
    }

    static void expectNoFdbState(PortsOrch* portsOrch, FdbOrch* fdbOrch)
    {
        string value;
        EXPECT_TRUE(fdbOrch->m_entries.empty());
        EXPECT_EQ(portsOrch->m_portList[VLAN40].m_fdb_count, 0);
        EXPECT_EQ(portsOrch->m_portList[ETH0].m_fdb_count, 0);
        EXPECT_FALSE(fdbOrch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", value));
    }

    /* The flush clears the entry, then the SAI reports the same entry as aged */
    TEST_F(FdbOrchTest, AgeAfterFlushOnRemovedBridgePort)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        auto bridge_port_oid = removeEth0BridgePort(m_portsOrch.get(), m_fdborch.get(), true);

        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, bridge_port_oid, vlan_oid);
        expectNoFdbState(m_portsOrch.get(), m_fdborch.get());

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac_addr, bridge_port_oid, vlan_oid);
        });
        EXPECT_EQ(errors, "");
        expectNoFdbState(m_portsOrch.get(), m_fdborch.get());
    }

    /* The aged event comes before the flush: it clears the entry, the flush then finds nothing */
    TEST_F(FdbOrchTest, AgeBeforeFlushOnRemovedBridgePort)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        auto bridge_port_oid = removeEth0BridgePort(m_portsOrch.get(), m_fdborch.get(), true);

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac_addr, bridge_port_oid, vlan_oid);
        });
        EXPECT_EQ(errors, "");
        expectNoFdbState(m_portsOrch.get(), m_fdborch.get());

        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, bridge_port_oid, vlan_oid);
        expectNoFdbState(m_portsOrch.get(), m_fdborch.get());
    }

    /* An entry orchagent did not flush is not cleared by an aged event on a removed bridge port */
    TEST_F(FdbOrchTest, AgeOnRemovedBridgePortKeepsUnflushedEntry)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        auto bridge_port_oid = removeEth0BridgePort(m_portsOrch.get(), m_fdborch.get(), false);

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac_addr, bridge_port_oid, vlan_oid);
        });
        EXPECT_NE(errors.find("Failed to get port by bridge port ID"), string::npos);
        EXPECT_EQ(m_fdborch->m_entries.size(), 1u);
        EXPECT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
    }

    /* A remote entry on a removed bridge port is not cleared by an aged event, even after a flush */
    TEST_F(FdbOrchTest, AgeOnRemovedBridgePortKeepsRemoteEntry)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        ASSERT_EQ(m_fdborch->m_entries.size(), 1u);
        m_fdborch->m_entries.begin()->second.origin = FDB_ORIGIN_VXLAN_ADVERTIZED;
        auto bridge_port_oid = removeEth0BridgePort(m_portsOrch.get(), m_fdborch.get(), true);

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac_addr, bridge_port_oid, vlan_oid);
        });
        EXPECT_NE(errors.find("Failed to get port by bridge port ID"), string::npos);
        EXPECT_EQ(m_fdborch->m_entries.size(), 1u);
        EXPECT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
    }

    /* An aged event on an unknown bridge port is stale for an entry stored on another, existing bridge port */
    TEST_F(FdbOrchTest, AgeOnUnknownBridgePortKeepsEntryOnOtherPort)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        sai_object_id_t unknown_bridge_port_oid = 0x3a00000000dead;

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac_addr, unknown_bridge_port_oid, vlan_oid);
        });
        EXPECT_EQ(errors, "");
        ASSERT_EQ(m_fdborch->m_entries.size(), 1u);
        EXPECT_EQ(m_fdborch->m_entries.begin()->second.bridge_port_id, m_portsOrch->m_portList[ETH0].m_bridge_port_id);
        EXPECT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        EXPECT_EQ(m_portsOrch->m_portList[ETH0].m_fdb_count, 1);
    }

    /* The MAC moved to Ethernet4 before Ethernet0 left the VLAN: an aged event for the old bridge port is stale */
    TEST_F(FdbOrchTest, AgeOnRemovedBridgePortAfterMoveIsStale)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;

        const string eth4 = "Ethernet4";
        sai_object_id_t eth4_oid = 0x10000000004a6;
        sai_object_id_t eth4_bridge_port_oid = 0x3a000000002c35;
        Port port(eth4, Port::PHY);
        port.m_index = 2;
        port.m_port_id = eth4_oid;
        port.m_bridge_port_id = eth4_bridge_port_oid;
        m_portsOrch->m_portList[eth4] = port;
        m_portsOrch->saiOidToAlias[eth4_oid] = eth4;
        m_portsOrch->saiOidToAlias[eth4_bridge_port_oid] = eth4;
        m_portsOrch->m_portList[VLAN40].m_members.insert(eth4);

        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_MOVE, mac_addr, eth4_bridge_port_oid, vlan_oid);
        ASSERT_EQ(m_fdborch->m_entries.size(), 1u);
        ASSERT_EQ(m_fdborch->m_entries.begin()->second.bridge_port_id, eth4_bridge_port_oid);
        auto bridge_port_oid = removeEth0BridgePort(m_portsOrch.get(), m_fdborch.get(), false);

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac_addr, bridge_port_oid, vlan_oid);
        });
        EXPECT_EQ(errors, "");
        ASSERT_EQ(m_fdborch->m_entries.size(), 1u);
        EXPECT_EQ(m_fdborch->m_entries.begin()->second.bridge_port_id, eth4_bridge_port_oid);
        EXPECT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
        EXPECT_EQ(m_portsOrch->m_portList[eth4].m_fdb_count, 1);
        string value;
        EXPECT_TRUE(m_fdborch->m_fdbStateTable.hget("Vlan40:7c:fe:90:12:22:ec", "port", value));
        EXPECT_EQ(value, eth4);
    }

    /* An aged event on an unknown bridge port is an error when the entry's own bridge port is gone too */
    TEST_F(FdbOrchTest, AgeOnUnknownBridgePortWithEntryOnRemovedPortIsAnError)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        removeEth0BridgePort(m_portsOrch.get(), m_fdborch.get(), true);
        sai_object_id_t unknown_bridge_port_oid = 0x3a00000000dead;

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_AGED, mac_addr, unknown_bridge_port_oid, vlan_oid);
        });
        EXPECT_NE(errors.find("Failed to get port by bridge port ID"), string::npos);
        EXPECT_EQ(m_fdborch->m_entries.size(), 1u);
        EXPECT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);
    }

    /* A learn event on a removed bridge port is still an error and creates nothing */
    TEST_F(FdbOrchTest, LearnOnRemovedBridgePortIsAnError)
    {
        auto mac_addr = learnOnEth0(m_portsOrch.get(), m_fdborch.get());
        auto vlan_oid = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        auto bridge_port_oid = removeEth0BridgePort(m_portsOrch.get(), m_fdborch.get(), true);
        vector<uint8_t> flush_mac_addr = {0, 0, 0, 0, 0, 0};
        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_FLUSHED, flush_mac_addr, bridge_port_oid, vlan_oid);

        auto errors = errorLogsOf([&]() {
            triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, bridge_port_oid, vlan_oid);
        });
        EXPECT_NE(errors.find("Failed to get port by bridge port ID"), string::npos);
        expectNoFdbState(m_portsOrch.get(), m_fdborch.get());
    }
}

namespace fdb_syncd_flush_test
{
    /*
     * FdbOrch in ZMQ mode: fdb_event notifications reach FdbOrch through its
     * in-process consumer, fed by on_fdb_event(), instead of the ASIC_DB
     * NOTIFICATIONS channel.  The mode has to be set before FdbOrch is
     * constructed, because that is when the consumer type is chosen.
     */
    struct FdbOrchZmqTest : public FdbOrchTest
    {
        std::unique_ptr<notifications_orch_test::ScopedZmqMode> m_zmq;

        void SetUp() override
        {
            m_zmq.reset(new notifications_orch_test::ScopedZmqMode());
            FdbOrchTest::SetUp();
        }

        void TearDown() override
        {
            FdbOrchTest::TearDown();
            m_zmq.reset();
        }
    };

    /* A learned and then an aged fdb_event, each delivered through on_fdb_event(). */
    TEST_F(FdbOrchZmqTest, LearnedAndAgedEventsDeliveredInProcess)
    {
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        setUpVlanMember(m_portsOrch.get());
        m_portsOrch->m_initDone = true;

        auto *consumer = m_fdborch->m_fdbNotificationConsumer;
        ASSERT_NE(consumer, nullptr);
        ASSERT_TRUE(consumer->isInProcessDelivery());

        sai_object_id_t bv_id      = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        sai_object_id_t bp_id_eth0 = m_portsOrch->m_portList[ETH0].m_bridge_port_id;

        sai_attribute_t attr;
        attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
        attr.value.oid = bp_id_eth0;

        sai_fdb_event_notification_data_t event;
        memset(&event, 0, sizeof(event));
        event.event_type = SAI_FDB_EVENT_LEARNED;
        event.fdb_entry.switch_id = gSwitchId;
        event.fdb_entry.bv_id = bv_id;
        const uint8_t mac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x02};
        memcpy(event.fdb_entry.mac_address, mac, sizeof(mac));
        event.attr_count = 1;
        event.attr = &attr;

        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress("aa:bb:cc:dd:ee:02");
        fdb_entry.bv_id = bv_id;

        on_fdb_event(1, &event);
        ASSERT_TRUE(consumer->hasData());
        ASSERT_TRUE(notifications_orch_test::runNotifier(m_fdborch.get(), "FDB_NOTIFICATIONS"));
        EXPECT_FALSE(consumer->hasData());
        ASSERT_NE(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "learned entry was not created";
        EXPECT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 1);

        event.event_type = SAI_FDB_EVENT_AGED;
        on_fdb_event(1, &event);
        ASSERT_TRUE(notifications_orch_test::runNotifier(m_fdborch.get(), "FDB_NOTIFICATIONS"));
        EXPECT_EQ(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "aged entry was not removed";
        EXPECT_EQ(m_portsOrch->m_portList[VLAN40].m_fdb_count, 0);
    }

    /*
     * The same two-event FLUSHED batch as FdbTypeDoesNotBleedAcrossBatchEvents,
     * delivered through on_fdb_event(): the second event has no type
     * attribute, so it must default to DYNAMIC and flush the entry.
     */
    TEST_F(FdbOrchZmqTest, FlushedBatchDeliveredInProcess)
    {
        setUpVlan(m_portsOrch.get());
        setUpPort(m_portsOrch.get());
        setUpVlanMember(m_portsOrch.get());
        m_portsOrch->m_initDone = true;

        sai_object_id_t bv_id      = m_portsOrch->m_portList[VLAN40].m_vlan_info.vlan_oid;
        sai_object_id_t bp_id_eth0 = m_portsOrch->m_portList[ETH0].m_bridge_port_id;
        vector<uint8_t> mac_addr = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};

        triggerUpdate(m_fdborch.get(), SAI_FDB_EVENT_LEARNED, mac_addr, bp_id_eth0, bv_id);

        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress("aa:bb:cc:dd:ee:01");
        fdb_entry.bv_id = bv_id;
        ASSERT_NE(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end());
        m_fdborch->m_entries[fdb_entry].is_flush_pending = true;

        sai_fdb_event_notification_data_t events[2];
        memset(events, 0, sizeof(events));

        sai_attribute_t attrs0[1];
        attrs0[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
        attrs0[0].value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;
        events[0].event_type = SAI_FDB_EVENT_FLUSHED;
        events[0].attr_count = 1;
        events[0].attr = attrs0;

        events[1].event_type = SAI_FDB_EVENT_FLUSHED;

        on_fdb_event(2, events);

        auto *consumer = m_fdborch->m_fdbNotificationConsumer;
        ASSERT_TRUE(consumer->hasData());
        ASSERT_TRUE(notifications_orch_test::runNotifier(m_fdborch.get(), "FDB_NOTIFICATIONS"));
        EXPECT_FALSE(consumer->hasData());

        EXPECT_EQ(m_fdborch->m_entries.find(fdb_entry), m_fdborch->m_entries.end())
            << "DYNAMIC entry survived the flush batch";
    }
}
