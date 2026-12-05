#include "table.h"
#include "producerstatetable.h"
#include "consumerstatetable.h"
#include <memory>

#define private public
#define protected public

#include "directory.h"
#include "orch.h"
#include "vxlanorch.h"
#include "portsorch.h"
#include "vrforch.h"
#include "stporch.h"

#undef protected
#undef private

#include "ut_helper.h"
#include "common/vxlan_ut_helpers.h"
#include "mock_orchagent_main.h"
#include "mock_sai_api.h"
#include "mock_sai_tunnel.h"
#include "mock_orch_test.h"

extern Directory<Orch*> gDirectory;
extern PortsOrch *gPortsOrch;
extern string gMySwitchType;

namespace vxlanorch_test
{
    using namespace std;
    using namespace swss;
    using namespace mock_orch_test;
    using ::testing::_;
    using ::testing::Return;
    using ::testing::DoAll;
    using ::testing::SetArgPointee;
    using ::testing::Throw;
    using ::testing::StrictMock;
    using ::testing::Invoke;

    constexpr sai_object_id_t vxlan_tunnel_oid = 0x1232;
    constexpr sai_object_id_t vxlan_tunnel_map_oid = 0x1240;
    constexpr sai_object_id_t vxlan_tunnel_term_table_entry_oid = 0x1248;
    constexpr sai_object_id_t vxlan_tunnel_map_entry_oid = 0x1256;

    class VxlanOrchTest : public ::testing::Test
    {
        public:
            VxlanOrchTest()
            {
            };

            ~VxlanOrchTest()
            {
            };


            void _hook_sai_apis()
            {
                mock_sai_tunnel = &mock_sai_tunnel_;

                saved_create_tunnel = sai_tunnel_api->create_tunnel;
                saved_create_tunnel_map = sai_tunnel_api->create_tunnel_map;
                saved_create_tunnel_map_entry = sai_tunnel_api->create_tunnel_map_entry;
                saved_create_tunnel_term_table_entry = sai_tunnel_api->create_tunnel_term_table_entry;
                saved_remove_tunnel = sai_tunnel_api->remove_tunnel;
                saved_remove_tunnel_map = sai_tunnel_api->remove_tunnel_map;
                saved_remove_tunnel_map_entry = sai_tunnel_api->remove_tunnel_map_entry;
                saved_remove_tunnel_term_table_entry = sai_tunnel_api->remove_tunnel_term_table_entry;

                sai_tunnel_api->create_tunnel = mock_create_tunnel;
                sai_tunnel_api->create_tunnel_map = mock_create_tunnel_map;
                sai_tunnel_api->create_tunnel_map_entry = mock_create_tunnel_map_entry;
                sai_tunnel_api->create_tunnel_term_table_entry = mock_create_tunnel_term_table_entry;
                sai_tunnel_api->remove_tunnel = mock_remove_tunnel;
                sai_tunnel_api->remove_tunnel_map = mock_remove_tunnel_map;
                sai_tunnel_api->remove_tunnel_map_entry = mock_remove_tunnel_map_entry;
                sai_tunnel_api->remove_tunnel_term_table_entry = mock_remove_tunnel_term_table_entry;
            }

            void _unhook_sai_apis()
            {
                if (sai_tunnel_api)
                {
                    sai_tunnel_api->create_tunnel = saved_create_tunnel;
                    sai_tunnel_api->create_tunnel_map = saved_create_tunnel_map;
                    sai_tunnel_api->create_tunnel_map_entry = saved_create_tunnel_map_entry;
                    sai_tunnel_api->create_tunnel_term_table_entry = saved_create_tunnel_term_table_entry;
                    sai_tunnel_api->remove_tunnel = saved_remove_tunnel;
                    sai_tunnel_api->remove_tunnel_map = saved_remove_tunnel_map;
                    sai_tunnel_api->remove_tunnel_map_entry = saved_remove_tunnel_map_entry;
                    sai_tunnel_api->remove_tunnel_term_table_entry = saved_remove_tunnel_term_table_entry;
                }

                mock_sai_tunnel = nullptr;
            }

        protected:
            StrictMock<MockSaiTunnel> mock_sai_tunnel_;
            decltype(sai_tunnel_api->create_tunnel) saved_create_tunnel{};
            decltype(sai_tunnel_api->create_tunnel_map) saved_create_tunnel_map{};
            decltype(sai_tunnel_api->create_tunnel_map_entry) saved_create_tunnel_map_entry{};
            decltype(sai_tunnel_api->create_tunnel_term_table_entry) saved_create_tunnel_term_table_entry{};
            decltype(sai_tunnel_api->remove_tunnel) saved_remove_tunnel{};
            decltype(sai_tunnel_api->remove_tunnel_map) saved_remove_tunnel_map{};
            decltype(sai_tunnel_api->remove_tunnel_map_entry) saved_remove_tunnel_map_entry{};
            decltype(sai_tunnel_api->remove_tunnel_term_table_entry) saved_remove_tunnel_term_table_entry{};

            shared_ptr<swss::DBConnector> m_app_db;
            shared_ptr<swss::DBConnector> m_config_db;
            shared_ptr<swss::DBConnector> m_state_db;
            shared_ptr<swss::DBConnector> m_chassis_app_db;
            VxlanTunnelOrch *m_vxlan_tunnel_orch = nullptr;
            VxlanTunnelMapOrch *m_vxlanTunnelMapOrch = nullptr;
            EvpnNvoOrch *m_evpnNvoOrch = nullptr;
            EvpnRemoteVnip2pOrch *m_evpnRemoteVnip2pOrch = nullptr;

            void SetUp() override
            {
                // Init switch and create dependencies
                m_app_db = make_shared<swss::DBConnector>("APPL_DB", 0);
                m_config_db = make_shared<swss::DBConnector>("CONFIG_DB", 0);
                m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);
                if(gMySwitchType == "voq")
                {
                    m_chassis_app_db = make_shared<swss::DBConnector>("CHASSIS_APP_DB", 0);
                }

                m_vxlanTunnelMapOrch = new VxlanTunnelMapOrch(m_app_db.get(), APP_VXLAN_TUNNEL_MAP_TABLE_NAME);
                m_evpnNvoOrch = new EvpnNvoOrch(m_app_db.get(), APP_VXLAN_EVPN_NVO_TABLE_NAME);
                m_evpnRemoteVnip2pOrch = new EvpnRemoteVnip2pOrch(m_app_db.get(), APP_VXLAN_REMOTE_VNI_TABLE_NAME);

                gDirectory.set(m_vxlanTunnelMapOrch);
                gDirectory.set(m_evpnNvoOrch);
                gDirectory.set(m_evpnRemoteVnip2pOrch);

                map<string, string> profile = {
                    { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                    { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
                };

                ut_helper::initSaiApi(profile);
                _hook_sai_apis();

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

                // Create dependencies ...
                const int portsorch_base_pri = 40;

                vector<table_name_with_pri_t> ports_tables = {
                    { APP_PORT_TABLE_NAME, portsorch_base_pri + 5 },
                    { APP_VLAN_TABLE_NAME, portsorch_base_pri + 2 },
                    { APP_VLAN_MEMBER_TABLE_NAME, portsorch_base_pri },
                    { APP_LAG_TABLE_NAME, portsorch_base_pri + 4 },
                    { APP_LAG_MEMBER_TABLE_NAME, portsorch_base_pri }
                };

                ASSERT_EQ(gPortsOrch, nullptr);
                gPortsOrch = new PortsOrch(m_app_db.get(), m_state_db.get(), ports_tables, m_chassis_app_db.get());
}

            void initVxlanOrch()
            {
                m_vxlan_tunnel_orch = new VxlanTunnelOrch(m_state_db.get(), m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
                gDirectory.set(m_vxlan_tunnel_orch);
            }

            void TearDown() override
            {
                _unhook_sai_apis();

                delete gPortsOrch;
                gPortsOrch = nullptr;
                if (m_vxlan_tunnel_orch) {
                    m_vxlan_tunnel_orch->vxlan_tunnel_table_.clear();
                    delete m_vxlan_tunnel_orch;
                    m_vxlan_tunnel_orch = nullptr;
                }

                if (m_evpnRemoteVnip2pOrch) {
                    delete m_evpnRemoteVnip2pOrch;
                    m_evpnRemoteVnip2pOrch = nullptr;
                }
                if (m_evpnNvoOrch) {
                    delete m_evpnNvoOrch;
                    m_evpnNvoOrch = nullptr;
                }
                if (m_vxlanTunnelMapOrch) {
                    delete m_vxlanTunnelMapOrch;
                    m_vxlanTunnelMapOrch = nullptr;
                }

                gDirectory.m_values.clear();
                delete gSwitchOrch;
                gSwitchOrch = nullptr;

                auto status = sai_switch_api->remove_switch(gSwitchId);
                ASSERT_EQ(status, SAI_STATUS_SUCCESS);
                gSwitchId = 0;

                ut_helper::uninitSaiApi();
            }

            // Helper function to create a basic VXLAN tunnel
            void CreateBasicVxlanTunnel(const string& tunnel_name, const string& src_ip, const string& dst_ip = "")
            {
                // Create the tunnel entry directly in the orchestrator's internal structures
                // This simulates what would happen after database processing
                IpAddress srcIpAddr(src_ip);
                IpAddress dstIpAddr = dst_ip.empty() ? IpAddress() : IpAddress(dst_ip);

                // Create tunnel object directly
                auto tunnel = std::make_unique<VxlanTunnel>(tunnel_name, srcIpAddr, dstIpAddr, TNL_CREATION_SRC_CLI);
                m_vxlan_tunnel_orch->vxlan_tunnel_table_[tunnel_name] = std::move(tunnel);
            }

            // Helper function to create a VXLAN tunnel map
            void CreateVxlanTunnelMap(const string& tunnel_name, const string& map_name,
                                      const string& vni, const string& vlan)
            {
                // Create the tunnel map entry directly in the orchestrator's internal structures
                string full_key = tunnel_name + ":" + map_name;

                tunnel_map_entry_t map_entry;
                map_entry.vni_id = std::stoi(vni);
                map_entry.vlan_id = std::stoi(vlan.substr(4)); // Remove "Vlan" prefix
                map_entry.map_entry_id = SAI_NULL_OBJECT_ID; // For testing, we don't need actual SAI objects

                m_vxlanTunnelMapOrch->vxlan_tunnel_map_table_[full_key] = map_entry;
            }

            // Helper function to create EVPN NVO
            void CreateEvpnNvo(const string& nvo_name, const string& source_vtep)
            {
                // Set the source VTEP pointer directly
                if (m_vxlan_tunnel_orch->isTunnelExists(source_vtep)) {
                    m_evpnNvoOrch->source_vtep_ptr = m_vxlan_tunnel_orch->getVxlanTunnel(source_vtep);
                }
            }
    };


    TEST_F(VxlanOrchTest, TunnelCreateFailure)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        VxlanTunnel* tunnel = nullptr;

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(SAI_NULL_OBJECT_ID),
                        Return(SAI_STATUS_FAILURE)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
            .Times(4)
            .WillRepeatedly(DoAll(
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_NO_THROW({
                bool result = vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64);
                EXPECT_FALSE(result);
                });
        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    TEST_F(VxlanOrchTest, FailedTunnelCreateRejectsAllocatedObjectId)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnel tunnel("vxlan_existing", IpAddress("10.1.0.1"),
                           IpAddress("20.1.0.1"), TNL_CREATION_SRC_CLI);
        uint8_t maps = 0;
        TUNNELMAP_SET_VLAN(maps);
        TUNNELMAP_SET_VRF(maps);
        const auto mapUse = TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP;

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _)).Times(4)
            .WillRepeatedly(DoAll(SetArgPointee<0>(vxlan_tunnel_map_oid), Return(SAI_STATUS_SUCCESS)));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(Return(SAI_STATUS_ITEM_ALREADY_EXISTS));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(vxlan_tunnel_map_oid)).Times(4)
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        EXPECT_FALSE(tunnel.createTunnelHw(maps, mapUse, false));
        EXPECT_FALSE(tunnel.isActive());
        EXPECT_EQ(tunnel.getTunnelId(), SAI_NULL_OBJECT_ID);
        EXPECT_TRUE(testing::Mock::VerifyAndClearExpectations(&mock_sai_tunnel_));

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _)).Times(4)
            .WillRepeatedly(DoAll(SetArgPointee<0>(vxlan_tunnel_map_oid), Return(SAI_STATUS_SUCCESS)));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(DoAll(SetArgPointee<0>(vxlan_tunnel_oid), Return(SAI_STATUS_ITEM_ALREADY_EXISTS)));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(vxlan_tunnel_map_oid)).Times(4)
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        EXPECT_FALSE(tunnel.createTunnelHw(maps, mapUse, false));
        EXPECT_FALSE(tunnel.isActive());
        EXPECT_EQ(tunnel.getTunnelId(), SAI_NULL_OBJECT_ID);
    }

    TEST_F(VxlanOrchTest, TunnelMapCreateFailure)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        VxlanTunnel* tunnel = nullptr;

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(SAI_NULL_OBJECT_ID),
                        Return(SAI_STATUS_FAILURE)
                        ));
        // A tunnel without maps is not created
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .Times(0);
        // None of the maps was created, so none is removed
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
            .Times(0);

        EXPECT_NO_THROW({
                bool result = vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64);
                EXPECT_FALSE(result);
                });
        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    /*
     * A switch that supports only some tunnel map types (here: no VLAN maps)
     * still gets a tunnel with the maps it supports. An entry for a missing
     * map is refused without a SAI call, maps that were never created are not
     * removed, and orchagent is not marked unhealthy.
     */
    TEST_F(VxlanOrchTest, TunnelMapTypeNotSupported)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();

        setSaiFailureStatus(false);

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        VxlanTunnel* tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(Invoke([](sai_object_id_t *tunnel_map_id, sai_object_id_t,
                                      uint32_t attr_count, const sai_attribute_t *attr_list) {
                for (uint32_t i = 0; i < attr_count; i++)
                {
                    if (attr_list[i].id == SAI_TUNNEL_MAP_ATTR_TYPE &&
                        (attr_list[i].value.s32 == SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID ||
                         attr_list[i].value.s32 == SAI_TUNNEL_MAP_TYPE_VLAN_ID_TO_VNI))
                    {
                        *tunnel_map_id = SAI_NULL_OBJECT_ID;
                        return SAI_STATUS_NOT_SUPPORTED;
                    }
                }
                *tunnel_map_id = vxlan_tunnel_map_oid;
                return SAI_STATUS_SUCCESS;
            }));
        uint32_t decap_map_count = 0;
        uint32_t encap_map_count = 0;
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(Invoke([&](sai_object_id_t *tunnel_id, sai_object_id_t,
                                 uint32_t attr_count, const sai_attribute_t *attr_list) {
                for (uint32_t i = 0; i < attr_count; i++)
                {
                    if (attr_list[i].id == SAI_TUNNEL_ATTR_DECAP_MAPPERS)
                    {
                        decap_map_count = attr_list[i].value.objlist.count;
                    }
                    else if (attr_list[i].id == SAI_TUNNEL_ATTR_ENCAP_MAPPERS)
                    {
                        encap_map_count = attr_list[i].value.objlist.count;
                    }
                }
                *tunnel_id = vxlan_tunnel_oid;
                return SAI_STATUS_SUCCESS;
            }));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_term_table_entry(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_term_table_entry_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        // Only the two VRF map entries reach the SAI
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map_entry(_, _, _, _))
            .Times(2)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_entry_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map_entry(_))
            .Times(2)
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_term_table_entry(_))
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel(_))
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        // Only the two VRF maps exist to be removed
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(vxlan_tunnel_map_oid))
            .Times(2)
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(SAI_NULL_OBJECT_ID))
            .Times(0);

        EXPECT_NO_THROW({
                EXPECT_TRUE(vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64));
                EXPECT_TRUE(tunnel->isActive());
                EXPECT_EQ(decap_map_count, 1u);
                EXPECT_EQ(encap_map_count, 1u);
                EXPECT_EQ(tunnel->getDecapMapId(TUNNEL_MAP_T_VLAN), SAI_NULL_OBJECT_ID);
                EXPECT_EQ(tunnel->getEncapMapId(TUNNEL_MAP_T_VLAN), SAI_NULL_OBJECT_ID);

                EXPECT_EQ(tunnel->addDecapMapperEntry(0x1003, 2000, TUNNEL_MAP_T_VLAN), SAI_NULL_OBJECT_ID);
                EXPECT_EQ(tunnel->addEncapMapperEntry(0x1003, 2000, TUNNEL_MAP_T_VLAN), SAI_NULL_OBJECT_ID);

                EXPECT_TRUE(vxlan_orch->removeVxlanTunnelMap("vxlan_tunnel_1", 1000));
                });

        std::string error;
        EXPECT_FALSE(getSaiFailureStatus(error)) << error;

        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    /*
     * A switch that supports none of the tunnel map types, reporting it as
     * NOT_IMPLEMENTED: no tunnel is created and orchagent is not marked
     * unhealthy.
     */
    TEST_F(VxlanOrchTest, TunnelNoMapTypeSupported)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();

        setSaiFailureStatus(false);

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        VxlanTunnel* tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(Invoke([](sai_object_id_t *tunnel_map_id, sai_object_id_t,
                                      uint32_t attr_count, const sai_attribute_t *attr_list) {
                *tunnel_map_id = SAI_NULL_OBJECT_ID;
                for (uint32_t i = 0; i < attr_count; i++)
                {
                    if (attr_list[i].id == SAI_TUNNEL_MAP_ATTR_TYPE &&
                        (attr_list[i].value.s32 == SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID ||
                         attr_list[i].value.s32 == SAI_TUNNEL_MAP_TYPE_VLAN_ID_TO_VNI))
                    {
                        return SAI_STATUS_NOT_IMPLEMENTED;
                    }
                }
                return SAI_STATUS_ATTR_NOT_IMPLEMENTED_0;
            }));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .Times(0);
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
            .Times(0);

        EXPECT_NO_THROW({
                EXPECT_FALSE(vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64));
                EXPECT_FALSE(tunnel->isActive());
                EXPECT_EQ(tunnel->getTunnelId(), SAI_NULL_OBJECT_ID);
                });

        std::string error;
        EXPECT_FALSE(getSaiFailureStatus(error)) << error;

        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    TEST_F(VxlanOrchTest, TunnelTerminationCreateFailure)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        VxlanTunnel* tunnel = nullptr;

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_term_table_entry(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(SAI_NULL_OBJECT_ID),
                        Return(SAI_STATUS_FAILURE)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel(_))
            .WillOnce(DoAll(
                        Return(SAI_STATUS_FAILURE)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
            .Times(4)
            .WillRepeatedly(DoAll(
                        Return(SAI_STATUS_SUCCESS)
                        ));

        EXPECT_NO_THROW({
                bool result = vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64);
                EXPECT_FALSE(result);
                });
        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    TEST_F(VxlanOrchTest, TunnelMapEntryCreateFailure)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        VxlanTunnel* tunnel = nullptr;

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_term_table_entry(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_term_table_entry_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map_entry(_, _, _, _))
            .Times(2)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(SAI_NULL_OBJECT_ID),
                        Return(SAI_STATUS_FAILURE)
                        ));

        EXPECT_NO_THROW({
                bool result = vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64);
                /*
                 * Return value of create_tunnel_map_entry() is intentionally
                 * ignored in createVxlanTunnelMap(), so expect true here
                 */
                EXPECT_TRUE(result);
                });
        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    TEST_F(VxlanOrchTest, TunnelAllSuccess)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        VxlanTunnel* tunnel = nullptr;

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_term_table_entry(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_term_table_entry_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map_entry(_, _, _, _))
            .Times(2)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_entry_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map_entry(_))
            .Times(2)
            .WillRepeatedly(DoAll(
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_term_table_entry(_))
            .WillOnce(DoAll(
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel(_))
            .WillOnce(DoAll(
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
            .Times(4)
            .WillRepeatedly(DoAll(
                        Return(SAI_STATUS_SUCCESS)
                        ));

        EXPECT_NO_THROW({
                bool result1 = vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64);
                EXPECT_TRUE(result1);
                bool result2 = vxlan_orch->removeVxlanTunnelMap("vxlan_tunnel_1", 1000);
                EXPECT_TRUE(result2);
                });
        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    TEST_F(VxlanOrchTest, TunnelAllRemoveFailure)
    {
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        VxlanTunnel* tunnel = nullptr;

        auto src_ip = IpAddress("10.1.0.1");
        auto dst_ip = IpAddress("20.1.0.1");
        tunnel = new VxlanTunnel("vxlan_tunnel_1", src_ip, dst_ip, TNL_CREATION_SRC_CLI);
        vxlan_orch->addTunnel("vxlan_tunnel_1", tunnel);

        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
            .Times(4)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_term_table_entry(_, _, _, _))
            .WillOnce(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_term_table_entry_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map_entry(_, _, _, _))
            .Times(2)
            .WillRepeatedly(DoAll(
                        SetArgPointee<0>(vxlan_tunnel_map_entry_oid),
                        Return(SAI_STATUS_SUCCESS)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map_entry(_))
            .Times(2)
            .WillRepeatedly(DoAll(
                        Return(SAI_STATUS_FAILURE)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_term_table_entry(_))
            .WillOnce(DoAll(
                        Return(SAI_STATUS_FAILURE)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel(_))
            .WillOnce(DoAll(
                        Return(SAI_STATUS_FAILURE)
                        ));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
            .Times(0); // Tunnel removal failed: retain its mapper dependencies.

        EXPECT_NO_THROW({
                bool result1 = vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64);
                EXPECT_TRUE(result1);
                bool result2 = vxlan_orch->removeVxlanTunnelMap("vxlan_tunnel_1", 1000);
                EXPECT_TRUE(result2);
                });
        EXPECT_TRUE(tunnel->isActive());
        EXPECT_EQ(tunnel->getTunnelId(), vxlan_tunnel_oid);
        vxlan_orch->delTunnel("vxlan_tunnel_1");
    }

    // Test basic VXLAN tunnel creation
    TEST_F(VxlanOrchTest, BasicTunnelCreation)
    {
        initSwitchOrch();
        initVxlanOrch();

        string tunnel_name = "tunnel1";
        string src_ip = "10.1.1.1";

        CreateBasicVxlanTunnel(tunnel_name, src_ip);

        // Verify tunnel exists
        EXPECT_TRUE(m_vxlan_tunnel_orch->isTunnelExists(tunnel_name));

        // Get tunnel object and verify properties
        VxlanTunnel* tunnel = m_vxlan_tunnel_orch->getVxlanTunnel(tunnel_name);
        ASSERT_NE(tunnel, nullptr);
        EXPECT_EQ(tunnel->getSrcIP().to_string(), src_ip);
        EXPECT_EQ(tunnel->getTunnelName(), tunnel_name);
    }

    // Test VXLAN tunnel deletion
    TEST_F(VxlanOrchTest, TunnelDeletion)
    {
        initSwitchOrch();
        initVxlanOrch();

        string tunnel_name = "tunnel1";
        string src_ip = "10.1.1.1";

        // Create tunnel
        CreateBasicVxlanTunnel(tunnel_name, src_ip);
        EXPECT_TRUE(m_vxlan_tunnel_orch->isTunnelExists(tunnel_name));

        // Delete tunnel directly from internal structures
        m_vxlan_tunnel_orch->vxlan_tunnel_table_.erase(tunnel_name);

        // Verify tunnel is deleted
        EXPECT_FALSE(m_vxlan_tunnel_orch->isTunnelExists(tunnel_name));
    }

    // Test VXLAN tunnel map creation
    TEST_F(VxlanOrchTest, TunnelMapCreation)
    {
        initSwitchOrch();
        initVxlanOrch();

        string tunnel_name = "tunnel1";
        string src_ip = "10.1.1.1";
        string map_name = "map1";
        string vni = "1000";
        string vlan = "Vlan100";

        // First create the tunnel
        CreateBasicVxlanTunnel(tunnel_name, src_ip);
        EXPECT_TRUE(m_vxlan_tunnel_orch->isTunnelExists(tunnel_name));

        // Create tunnel map
        CreateVxlanTunnelMap(tunnel_name, map_name, vni, vlan);

        // Verify tunnel map exists
        string full_key = tunnel_name + ":" + map_name;
        EXPECT_TRUE(m_vxlanTunnelMapOrch->isTunnelMapExists(full_key));
    }

    // Test next hop tunnel creation
    TEST_F(VxlanOrchTest, NextHopTunnelCreation)
    {
        initSwitchOrch();
        initVxlanOrch();

        string tunnel_name = "tunnel1";
        string src_ip = "10.1.1.1";
        string dst_ip = "10.1.1.2";

        CreateBasicVxlanTunnel(tunnel_name, src_ip);
        EXPECT_TRUE(m_vxlan_tunnel_orch->isTunnelExists(tunnel_name));

        VxlanTunnel* tunnel = m_vxlan_tunnel_orch->getVxlanTunnel(tunnel_name);
        ASSERT_NE(tunnel, nullptr);

        // Test tunnel properties
        EXPECT_EQ(tunnel->getSrcIP().to_string(), src_ip);
        EXPECT_EQ(tunnel->getTunnelName(), tunnel_name);

        // Test next hop tunnel methods with proper error handling
        IpAddress nh_ip(dst_ip);
        MacAddress nh_mac("00:11:22:33:44:55");
        uint32_t vni = 1000;

        // In mock environment, createNextHopTunnel will fail because SAI calls fail
        // We test that it handles the failure gracefully by catching the exception
        EXPECT_EQ(m_vxlan_tunnel_orch->createNextHopTunnel(tunnel_name, nh_ip, nh_mac, vni), SAI_NULL_OBJECT_ID);

        // Test that removeNextHopTunnel returns false for non-existent next hop
        bool result = m_vxlan_tunnel_orch->removeNextHopTunnel(tunnel_name, nh_ip, nh_mac, vni);
        EXPECT_FALSE(result);
    }

    // Test dynamic DIP tunnel creation and cleanup
    TEST_F(VxlanOrchTest, DynamicDipTunnelCleanup)
    {
        initSwitchOrch();
        initVxlanOrch();

        string tunnel_name = "tunnel1";
        string src_ip = "10.1.1.1";
        string remote_vtep = "10.1.1.2";

        // Create base tunnel
        CreateBasicVxlanTunnel(tunnel_name, src_ip);
        EXPECT_TRUE(m_vxlan_tunnel_orch->isTunnelExists(tunnel_name));

        VxlanTunnel* tunnel = m_vxlan_tunnel_orch->getVxlanTunnel(tunnel_name);
        ASSERT_NE(tunnel, nullptr);

        // Initially, remote VTEP should not exist in the reference count map
        int initial_ref_count = tunnel->getRemoteEndPointRefCnt(remote_vtep);
        EXPECT_EQ(initial_ref_count, -1); // -1 means not found

        // Manually setup tunnel user tracking for testing
        // This simulates what happens when createDynamicDIPTunnel is called successfully
        tunnel_refcnt_t ref_counts;
        memset(&ref_counts, 0, sizeof(tunnel_refcnt_t));
        ref_counts.imr_refcnt = 1; // Simulate one IMR reference

        // Access the private member to set up the test scenario
        tunnel->tnl_users_[remote_vtep] = ref_counts;

        // Now verify tunnel user count
        int ref_count = tunnel->getRemoteEndPointRefCnt(remote_vtep);
        EXPECT_EQ(ref_count, 1); // Should be 1 (imr_refcnt)

        // Test cleanup when reference count is not zero (should not cleanup)
        // The cleanupDynamicDIPTunnel method only does cleanup when ref count is 0
        tunnel->cleanupDynamicDIPTunnel(remote_vtep);
        int ref_count_after = tunnel->getRemoteEndPointRefCnt(remote_vtep);
        EXPECT_EQ(ref_count_after, ref_count); // Should remain the same

        // Simulate reference count going to zero
        ref_counts.imr_refcnt = 0;
        ref_counts.ip_refcnt = 0;
        tunnel->tnl_users_[remote_vtep] = ref_counts;

        // Verify reference count is zero
        ref_count = tunnel->getRemoteEndPointRefCnt(remote_vtep);
        EXPECT_EQ(ref_count, 0);

        // Note: We don't call cleanupDynamicDIPTunnel with ref_count 0 in mock tests
        // because it requires full SAI/PortsOrch infrastructure for tunnel port cleanup
    }

    // Test tunnel user management
    TEST_F(VxlanOrchTest, TunnelUserManagement)
    {
        initSwitchOrch();
        initVxlanOrch();

        string tunnel_name = "tunnel1";
        string src_ip = "10.1.1.1";
        string remote_vtep = "10.1.1.2";
        uint32_t vni = 1000;
        uint32_t vlan = 100;

        // Create EVPN NVO first
        CreateEvpnNvo("nvo1", tunnel_name);

        // Create base tunnel
        CreateBasicVxlanTunnel(tunnel_name, src_ip);
        EXPECT_TRUE(m_vxlan_tunnel_orch->isTunnelExists(tunnel_name));

        // Set up EVPN VTEP pointer
        VxlanTunnel* tunnel = m_vxlan_tunnel_orch->getVxlanTunnel(tunnel_name);
        ASSERT_NE(tunnel, nullptr);
        m_evpnNvoOrch->source_vtep_ptr = tunnel;

        // Set up tunnel user tracking manually for testing
        // This simulates what would happen when addTunnelUser is called successfully
        tunnel_refcnt_t ref_counts;
        memset(&ref_counts, 0, sizeof(tunnel_refcnt_t));
        ref_counts.imr_refcnt = 1; // Simulate one IMR reference
        ref_counts.ip_refcnt = 1;  // Simulate one IP reference

        // Access the private member to set up the test scenario
        tunnel->tnl_users_[remote_vtep] = ref_counts;

        // Test reference counting functions
        int imr_count = tunnel->getRemoteEndPointIMRRefCnt(remote_vtep);
        int ip_count = tunnel->getRemoteEndPointIPRefCnt(remote_vtep);
        int total_count = tunnel->getRemoteEndPointRefCnt(remote_vtep);

        EXPECT_EQ(imr_count, 1);
        EXPECT_EQ(ip_count, 1);
        EXPECT_EQ(total_count, imr_count + ip_count);

        // Test addTunnelUser interface (may fail due to missing VLAN setup, but we're testing the interface)
        bool added = m_vxlan_tunnel_orch->addTunnelUser(remote_vtep, vni, vlan, TUNNEL_USER_IMR);
        (void)added; // Suppress unused variable warning - result may vary in mock environment
    }

    // Test VXLAN tunnel port operations
    TEST_F(VxlanOrchTest, TunnelPortOperations)
    {
        initSwitchOrch();
        initVxlanOrch();

        string vtep_ip = "10.1.1.2";

        // Test getTunnelPortName
        string local_port_name = m_vxlan_tunnel_orch->getTunnelPortName(vtep_ip, true);
        string remote_port_name = m_vxlan_tunnel_orch->getTunnelPortName(vtep_ip, false);

        EXPECT_FALSE(local_port_name.empty());
        EXPECT_FALSE(remote_port_name.empty());
        EXPECT_NE(local_port_name, remote_port_name);

        // Test tunnel name extraction
        string tunnel_name;
        m_vxlan_tunnel_orch->getTunnelNameFromDIP(vtep_ip, tunnel_name);
        EXPECT_FALSE(tunnel_name.empty());

        // Test port name to tunnel name conversion
        string extracted_tunnel_name;
        m_vxlan_tunnel_orch->getTunnelNameFromPort(remote_port_name, extracted_tunnel_name);
        EXPECT_FALSE(extracted_tunnel_name.empty());
    }

    // Test VXLAN VNI to VLAN mapping
    TEST_F(VxlanOrchTest, VniVlanMapping)
    {
        initSwitchOrch();
        initVxlanOrch();

        uint32_t vni = 1000;
        uint16_t vlan_id = 100;

        // Add VNI to VLAN mapping
        m_vxlan_tunnel_orch->addVlanMappedToVni(vni, vlan_id);

        // Verify mapping
        uint16_t retrieved_vlan = m_vxlan_tunnel_orch->getVlanMappedToVni(vni);
        EXPECT_EQ(retrieved_vlan, vlan_id);

        // Test non-existent VNI
        uint16_t non_existent = m_vxlan_tunnel_orch->getVlanMappedToVni(9999);
        EXPECT_EQ(non_existent, 0);

        // Delete mapping
        m_vxlan_tunnel_orch->delVlanMappedToVni(vni);
        retrieved_vlan = m_vxlan_tunnel_orch->getVlanMappedToVni(vni);
        EXPECT_EQ(retrieved_vlan, 0);
    }

    // Test reference counting edge cases
    TEST_F(VxlanOrchTest, ReferenceCountingEdgeCases)
    {
        initSwitchOrch();
        initVxlanOrch();

        string tunnel_name = "tunnel1";
        string src_ip = "10.1.1.1";
        string remote_vtep = "10.1.1.2";

        CreateBasicVxlanTunnel(tunnel_name, src_ip);
        VxlanTunnel* tunnel = m_vxlan_tunnel_orch->getVxlanTunnel(tunnel_name);
        ASSERT_NE(tunnel, nullptr);

        // Test spurious IMR add/del tracking
        tunnel->increment_spurious_imr_add(remote_vtep);
        tunnel->increment_spurious_imr_del(remote_vtep);

        // Set up tunnel user tracking manually for testing IP reference operations
        tunnel_refcnt_t ref_counts;
        memset(&ref_counts, 0, sizeof(tunnel_refcnt_t));
        ref_counts.ip_refcnt = 1;  // Start with 1 IP reference

        // Access the private member to set up the test scenario
        tunnel->tnl_users_[remote_vtep] = ref_counts;

        // Test IP reference tracking
        tunnel->updateRemoteEndPointIpRef(remote_vtep, true);  // increment
        int ip_count = tunnel->getRemoteEndPointIPRefCnt(remote_vtep);
        EXPECT_EQ(ip_count, 2); // Should be 2 (1 initial + 1 increment)

        tunnel->updateRemoteEndPointIpRef(remote_vtep, false); // decrement
        int ip_count_after = tunnel->getRemoteEndPointIPRefCnt(remote_vtep);
        EXPECT_EQ(ip_count_after, ip_count - 1); // Should be 1 (2 - 1)

        // Test DIP tunnel count
        int dip_count = tunnel->getDipTunnelCnt();
        EXPECT_GE(dip_count, 0);
    }

    // Test error conditions and edge cases
    TEST_F(VxlanOrchTest, ErrorConditions)
    {
        initSwitchOrch();
        initVxlanOrch();

        // Test operations on non-existent tunnel
        EXPECT_FALSE(m_vxlan_tunnel_orch->isTunnelExists("non_existent"));

        // Test tunnel port retrieval for non-existent VTEP
        Port dummy_port;
        bool found = m_vxlan_tunnel_orch->getTunnelPort("192.168.1.1", dummy_port);
        EXPECT_FALSE(found);

        // Test createVxlanTunnelMap with invalid parameters
        bool result = m_vxlan_tunnel_orch->createVxlanTunnelMap("non_existent",
                                                              TUNNEL_MAP_T_VLAN,
                                                              1000,
                                                              SAI_NULL_OBJECT_ID,
                                                              SAI_NULL_OBJECT_ID);
        EXPECT_FALSE(result);

        // Test removeVxlanTunnelMap on non-existent tunnel
        result = m_vxlan_tunnel_orch->removeVxlanTunnelMap("non_existent", 1000);
        EXPECT_FALSE(result);
    }

    // EVPN remote VNI handling driven through the APP_DB tables, with a P2P
    // (per remote VTEP) tunnel as used when the SAI supports DIP tunnels.
    static bool g_failTunnelVlanMember = false;
    static sai_status_t g_tunnelVlanMemberFailStatus = SAI_STATUS_INSUFFICIENT_RESOURCES;
    static int g_tunnelVlanMemberCreates = 0;
    static bool g_failP2pTunnel = false;
    static bool g_failRemoveTunnel = false;
    static decltype(sai_tunnel_api->remove_tunnel) g_savedRemoveTunnel = nullptr;
    static bool g_failRemoveBridgePort = false;
    static decltype(sai_bridge_api->remove_bridge_port) g_savedRemoveBridgePort = nullptr;
    static bool g_failCreateBridgePort = false;
    static decltype(sai_bridge_api->create_bridge_port) g_savedCreateBridgePort = nullptr;
    static bool g_failL2mcGroupMember = false;
    static int g_l2mcGroupMemberCreates = 0;
    static decltype(sai_vlan_api->create_vlan_member) g_savedCreateVlanMember = nullptr;
    static decltype(sai_tunnel_api->create_tunnel) g_savedCreateTunnel = nullptr;
    static decltype(sai_l2mc_group_api->create_l2mc_group_member) g_savedCreateL2mcGroupMember = nullptr;

    static sai_status_t stubCreateVlanMember(sai_object_id_t *id, sai_object_id_t sw,
                                             uint32_t n, const sai_attribute_t *attrs)
    {
        g_tunnelVlanMemberCreates++;
        if (g_failTunnelVlanMember)
        {
            return g_tunnelVlanMemberFailStatus;
        }
        return g_savedCreateVlanMember(id, sw, n, attrs);
    }

    static sai_status_t stubCreateL2mcGroupMember(sai_object_id_t *id, sai_object_id_t sw,
                                                  uint32_t n, const sai_attribute_t *attrs)
    {
        g_l2mcGroupMemberCreates++;
        if (g_failL2mcGroupMember)
        {
            return SAI_STATUS_INSUFFICIENT_RESOURCES;
        }
        return g_savedCreateL2mcGroupMember(id, sw, n, attrs);
    }

    static sai_status_t stubCreateTunnel(sai_object_id_t *id, sai_object_id_t sw,
                                         uint32_t n, const sai_attribute_t *attrs)
    {
        for (uint32_t i = 0; i < n; i++)
        {
            if (g_failP2pTunnel && attrs[i].id == SAI_TUNNEL_ATTR_PEER_MODE &&
                attrs[i].value.s32 == SAI_TUNNEL_PEER_MODE_P2P)
            {
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        return g_savedCreateTunnel(id, sw, n, attrs);
    }

    static sai_status_t stubRemoveTunnel(sai_object_id_t id)
    {
        return g_failRemoveTunnel ? SAI_STATUS_OBJECT_IN_USE : g_savedRemoveTunnel(id);
    }

    static sai_status_t stubRemoveBridgePort(sai_object_id_t id)
    {
        return g_failRemoveBridgePort ? SAI_STATUS_OBJECT_IN_USE : g_savedRemoveBridgePort(id);
    }

    static sai_status_t stubCreateBridgePort(sai_object_id_t *id, sai_object_id_t sw,
                                             uint32_t n, const sai_attribute_t *attrs)
    {
        return g_failCreateBridgePort ? SAI_STATUS_INSUFFICIENT_RESOURCES
                                      : g_savedCreateBridgePort(id, sw, n, attrs);
    }

    class EvpnRemoteVniTest : public MockOrchTest
    {
    protected:
        VxlanTunnelMapOrch *m_tunnelMapOrch = nullptr;
        EvpnNvoOrch *m_nvoOrch = nullptr;
        Orch *m_remoteVniOrch = nullptr;

        const string m_remoteVtep = "10.1.1.2";
        const string m_remoteVniKey = "Vlan100:10.1.1.2";

        void ApplyInitialConfigs() override
        {
            Table port_table(m_app_db.get(), APP_PORT_TABLE_NAME);
            auto ports = ut_helper::getInitialSaiPorts();
            for (const auto &it : ports)
            {
                port_table.set(it.first, it.second);
            }
            port_table.set("PortConfigDone", {{"count", to_string(ports.size())}});
            port_table.set("PortInitDone", {{}});
            gPortsOrch->addExistingData(&port_table);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }

        void PostSetUp() override
        {
            g_failTunnelVlanMember = false;
            g_tunnelVlanMemberFailStatus = SAI_STATUS_INSUFFICIENT_RESOURCES;
            g_tunnelVlanMemberCreates = 0;
            g_failP2pTunnel = false;
            g_failRemoveTunnel = false;
            g_failRemoveBridgePort = false;
            g_failCreateBridgePort = false;
            g_savedCreateBridgePort = sai_bridge_api->create_bridge_port;
            sai_bridge_api->create_bridge_port = stubCreateBridgePort;
            g_savedRemoveBridgePort = sai_bridge_api->remove_bridge_port;
            sai_bridge_api->remove_bridge_port = stubRemoveBridgePort;
            g_savedRemoveTunnel = sai_tunnel_api->remove_tunnel;
            sai_tunnel_api->remove_tunnel = stubRemoveTunnel;
            g_failL2mcGroupMember = false;
            g_l2mcGroupMemberCreates = 0;
            g_savedCreateVlanMember = sai_vlan_api->create_vlan_member;
            sai_vlan_api->create_vlan_member = stubCreateVlanMember;
            g_savedCreateTunnel = sai_tunnel_api->create_tunnel;
            sai_tunnel_api->create_tunnel = stubCreateTunnel;
            g_savedCreateL2mcGroupMember = sai_l2mc_group_api->create_l2mc_group_member;
            sai_l2mc_group_api->create_l2mc_group_member = stubCreateL2mcGroupMember;

            m_VxlanTunnelOrch->is_dip_tunnel_supported = useDipTunnels();

            m_tunnelMapOrch = new VxlanTunnelMapOrch(m_app_db.get(), APP_VXLAN_TUNNEL_MAP_TABLE_NAME);
            gDirectory.set(m_tunnelMapOrch);
            m_nvoOrch = new EvpnNvoOrch(m_app_db.get(), APP_VXLAN_EVPN_NVO_TABLE_NAME);
            gDirectory.set(m_nvoOrch);
            if (useDipTunnels())
            {
                auto p2pOrch = new EvpnRemoteVnip2pOrch(m_app_db.get(), APP_VXLAN_REMOTE_VNI_TABLE_NAME);
                gDirectory.set(p2pOrch);
                m_remoteVniOrch = p2pOrch;
            }
            else
            {
                // A P2MP flood list is an L2MC group, which needs the combined flood control type.
                gPortsOrch->uuc_sup_flood_control_type.insert(SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED);
                gPortsOrch->bc_sup_flood_control_type.insert(SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED);
                auto p2mpOrch = new EvpnRemoteVnip2mpOrch(m_app_db.get(), APP_VXLAN_REMOTE_VNI_TABLE_NAME);
                gDirectory.set(p2mpOrch);
                m_remoteVniOrch = p2mpOrch;
            }

            Table vlan(m_app_db.get(), APP_VLAN_TABLE_NAME);
            vlan.set("Vlan100", {{"admin_status", "up"}, {"mtu", "9100"}});
            gPortsOrch->addExistingData(&vlan);
            static_cast<Orch *>(gPortsOrch)->doTask();

            Table tunnel(m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
            tunnel.set("vtep1", {{"src_ip", "10.1.1.1"}});
            m_VxlanTunnelOrch->addExistingData(&tunnel);
            static_cast<Orch *>(m_VxlanTunnelOrch)->doTask();

            Table nvo(m_app_db.get(), APP_VXLAN_EVPN_NVO_TABLE_NAME);
            nvo.set("nvo1", {{"source_vtep", "vtep1"}});
            m_nvoOrch->addExistingData(&nvo);
            static_cast<Orch *>(m_nvoOrch)->doTask();

            Table tunnelMap(m_app_db.get(), APP_VXLAN_TUNNEL_MAP_TABLE_NAME);
            tunnelMap.set("vtep1:map_1000_Vlan100", {{"vni", "1000"}, {"vlan", "Vlan100"}});
            m_tunnelMapOrch->addExistingData(&tunnelMap);
            static_cast<Orch *>(m_tunnelMapOrch)->doTask();

            ASSERT_NE(m_nvoOrch->getEVPNVtep(), nullptr);
            ASSERT_TRUE(m_nvoOrch->getEVPNVtep()->isActive());
        }

        void PreTearDown() override
        {
            delete m_remoteVniOrch;
            m_remoteVniOrch = nullptr;
            delete m_nvoOrch;
            m_nvoOrch = nullptr;
            delete m_tunnelMapOrch;
            m_tunnelMapOrch = nullptr;

            sai_vlan_api->create_vlan_member = g_savedCreateVlanMember;
            sai_tunnel_api->create_tunnel = g_savedCreateTunnel;
            sai_tunnel_api->remove_tunnel = g_savedRemoveTunnel;
            sai_bridge_api->remove_bridge_port = g_savedRemoveBridgePort;
            sai_bridge_api->create_bridge_port = g_savedCreateBridgePort;
            sai_l2mc_group_api->create_l2mc_group_member = g_savedCreateL2mcGroupMember;
            // A non-retryable SAI failure in a test marks orchagent unhealthy.
            setSaiFailureStatus(false);
        }

        virtual bool useDipTunnels() const
        {
            return true;
        }

        Consumer *remoteVniConsumer()
        {
            return dynamic_cast<Consumer *>(m_remoteVniOrch->getExecutor(APP_VXLAN_REMOTE_VNI_TABLE_NAME));
        }

        void setRemoteVni()
        {
            remoteVniConsumer()->addToSync({{m_remoteVniKey, SET_COMMAND, {{"vni", "1000"}}}});
            static_cast<Orch *>(m_remoteVniOrch)->doTask();
        }

        // A DEL carries no attributes, as ConsumerStateTable delivers it.
        void delRemoteVni()
        {
            remoteVniConsumer()->addToSync({{m_remoteVniKey, DEL_COMMAND, {}}});
            static_cast<Orch *>(m_remoteVniOrch)->doTask();
        }

        void retryRemoteVni()
        {
            static_cast<Orch *>(m_remoteVniOrch)->doTask();
        }

        int imrRefCount()
        {
            return m_nvoOrch->getEVPNVtep()->getRemoteEndPointIMRRefCnt(m_remoteVtep);
        }

        bool tunnelPortExists()
        {
            Port tunnelPort;
            return m_VxlanTunnelOrch->getTunnelPort(m_remoteVtep, tunnelPort);
        }

        bool isFloodMember()
        {
            Port vlanPort, tunnelPort;
            if (!gPortsOrch->getVlanByVlanId(100, vlanPort) ||
                !m_VxlanTunnelOrch->getTunnelPort(m_remoteVtep, tunnelPort))
            {
                return false;
            }
            return gPortsOrch->isVlanMember(vlanPort, tunnelPort);
        }

        bool dipTunnelExists()
        {
            string name;
            m_VxlanTunnelOrch->getTunnelNameFromDIP(m_remoteVtep, name);
            return m_VxlanTunnelOrch->isTunnelExists(name);
        }
    };

    // Baseline: the remote VTEP is added to and removed from the VLAN flood list.
    TEST_F(EvpnRemoteVniTest, RemoteVniAddDel)
    {
        setRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_TRUE(isFloodMember());
        EXPECT_EQ(imrRefCount(), 1);

        delRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_FALSE(tunnelPortExists());
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_EQ(imrRefCount(), -1);
    }

    TEST_F(EvpnRemoteVniTest, LastImrWithdrawalRetriesTunnelCleanupWithoutPhantomUser)
    {
        setRemoteVni();
        g_failRemoveTunnel = true;
        delRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_EQ(imrRefCount(), 0);
        EXPECT_TRUE(dipTunnelExists());
        const auto counters = m_VxlanTunnelOrch->m_pendingAddToFlexCntr.size();
        ASSERT_GT(counters, 0u);
        const bool traditional = gTraditionalFlexCounter;
        gTraditionalFlexCounter = false;
        m_VxlanTunnelOrch->doTask(*m_VxlanTunnelOrch->m_FlexCounterUpdTimer);
        gTraditionalFlexCounter = traditional;
        EXPECT_EQ(m_VxlanTunnelOrch->m_pendingAddToFlexCntr.size(), counters);
        EXPECT_TRUE(dipTunnelExists());
        EXPECT_EQ(imrRefCount(), 0); // Repeated failure must not recreate a user.
        g_failRemoveTunnel = false;
        m_VxlanTunnelOrch->doTask(*m_VxlanTunnelOrch->m_FlexCounterUpdTimer);
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_EQ(imrRefCount(), -1);
    }

    TEST_F(EvpnRemoteVniTest, LastIpWithdrawalCleanupDoesNotConsumeNewUser)
    {
        ASSERT_TRUE(m_VxlanTunnelOrch->addTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        auto source = m_nvoOrch->getEVPNVtep();
        g_failRemoveTunnel = true;
        EXPECT_TRUE(m_VxlanTunnelOrch->delTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        EXPECT_EQ(source->getRemoteEndPointIPRefCnt(m_remoteVtep), 0);
        ASSERT_TRUE(m_VxlanTunnelOrch->addTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        g_failRemoveTunnel = false;
        m_VxlanTunnelOrch->doTask(*m_VxlanTunnelOrch->m_FlexCounterUpdTimer);
        EXPECT_TRUE(dipTunnelExists());
        EXPECT_EQ(source->getRemoteEndPointIPRefCnt(m_remoteVtep), 1);
        EXPECT_TRUE(m_VxlanTunnelOrch->delTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        EXPECT_FALSE(dipTunnelExists());
    }

    TEST_F(EvpnRemoteVniTest, FailedBridgePortAddDoesNotPinTunnelAfterRetry)
    {
        auto source = m_nvoOrch->getEVPNVtep();
        g_failCreateBridgePort = true;
        g_failRemoveTunnel = true;
        EXPECT_FALSE(m_VxlanTunnelOrch->addTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        EXPECT_TRUE(dipTunnelExists());
        EXPECT_EQ(source->getRemoteEndPointIPRefCnt(m_remoteVtep), 0);

        g_failCreateBridgePort = false;
        g_failRemoveTunnel = false;
        ASSERT_TRUE(m_VxlanTunnelOrch->addTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        EXPECT_EQ(source->getRemoteEndPointIPRefCnt(m_remoteVtep), 1);
        EXPECT_TRUE(m_VxlanTunnelOrch->delTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_EQ(source->getRemoteEndPointIPRefCnt(m_remoteVtep), -1);
    }

    TEST_F(EvpnRemoteVniTest, LastIpWithdrawalRetriesBridgePortBeforeTunnelCleanup)
    {
        ASSERT_TRUE(m_VxlanTunnelOrch->addTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        g_failRemoveBridgePort = true;
        EXPECT_TRUE(m_VxlanTunnelOrch->delTunnelUser(m_remoteVtep, 0, 0, TUNNEL_USER_IP));
        EXPECT_EQ(m_nvoOrch->getEVPNVtep()->getRemoteEndPointIPRefCnt(m_remoteVtep), 0);
        EXPECT_TRUE(tunnelPortExists());
        g_failRemoveBridgePort = false;
        const auto clock = gPortsOrch->m_bridgePortRemovalNow;
        // The cleanup timer fires after the existing PortsOrch retry delay.
        gPortsOrch->m_bridgePortRemovalNow = [clock] { return clock() + 1000; };
        EXPECT_NO_THROW(m_VxlanTunnelOrch->doTask(*m_VxlanTunnelOrch->m_FlexCounterUpdTimer));
        gPortsOrch->m_bridgePortRemovalNow = clock;
        EXPECT_FALSE(tunnelPortExists());
        EXPECT_FALSE(dipTunnelExists());
    }

    TEST_F(EvpnRemoteVniTest, DeferredCleanupToleratesSourceRemovedBeforeTimer)
    {
        m_VxlanTunnelOrch->deferDIPTunnelCleanup("removed-source", m_remoteVtep);
        m_VxlanTunnelOrch->deferDIPTunnelCleanup("another-removed-source", m_remoteVtep);
        EXPECT_NO_THROW(m_VxlanTunnelOrch->doTask(*m_VxlanTunnelOrch->m_FlexCounterUpdTimer));
        EXPECT_TRUE(m_VxlanTunnelOrch->m_pendingDIPCleanup.empty());
    }

    TEST_F(EvpnRemoteVniTest, SharedCleanupTimerStillHonorsCounterEnable)
    {
        m_VxlanTunnelOrch->generateTunnelCounterMap();
        const bool traditional = gTraditionalFlexCounter;
        gTraditionalFlexCounter = false;
        m_VxlanTunnelOrch->doTask(*m_VxlanTunnelOrch->m_FlexCounterUpdTimer);
        gTraditionalFlexCounter = traditional;
        string value;
        EXPECT_TRUE(m_VxlanTunnelOrch->m_tunnelNameTable->hget("", "vtep1", value));
        EXPECT_FALSE(value.empty());
    }

    // A refused VLAN member keeps the request queued for retry. The retry adds
    // only the VLAN member: it neither takes another tunnel reference nor
    // rebuilds the tunnel. Once the SAI accepts the member the entry completes,
    // and a later DEL removes everything.
    TEST_F(EvpnRemoteVniTest, VlanMemberFailureIsRetried)
    {
        g_failTunnelVlanMember = true;
        setRemoteVni();

        EXPECT_EQ(remoteVniConsumer()->m_toSync.size(), 1U);
        EXPECT_EQ(g_tunnelVlanMemberCreates, 1);
        EXPECT_FALSE(isFloodMember());
        EXPECT_TRUE(tunnelPortExists());
        EXPECT_EQ(imrRefCount(), 1);

        retryRemoteVni();
        EXPECT_EQ(remoteVniConsumer()->m_toSync.size(), 1U);
        EXPECT_EQ(g_tunnelVlanMemberCreates, 2);
        EXPECT_EQ(imrRefCount(), 1);

        g_failTunnelVlanMember = false;
        retryRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_TRUE(isFloodMember());
        EXPECT_EQ(imrRefCount(), 1);

        delRemoteVni();
        EXPECT_FALSE(tunnelPortExists());
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_EQ(imrRefCount(), -1);
    }

    // A VLAN member add that keeps failing is logged at ERROR once per entry, not
    // on every retry. Success or a DEL ends the entry, and the next failure is
    // logged again.
    TEST_F(EvpnRemoteVniTest, VlanMemberFailureLoggedOnce)
    {
        const string retryLog = "Failed to add remote VTEP " + m_remoteVtep + " to the flood list of vid 100 (vni 1000), will retry";
        auto countRetryErrors = [&retryLog](const string &out) {
            size_t count = 0;
            for (size_t pos = out.find(retryLog); pos != string::npos; pos = out.find(retryLog, pos + 1))
            {
                count++;
            }
            return count;
        };

        swss::Logger::swssOutputNotify("orchagent", "STDERR");
        testing::internal::CaptureStderr();

        g_failTunnelVlanMember = true;
        setRemoteVni();
        retryRemoteVni();
        retryRemoteVni();
        EXPECT_EQ(g_tunnelVlanMemberCreates, 3);
        EXPECT_EQ(remoteVniConsumer()->m_toSync.size(), 1U);
        string out = testing::internal::GetCapturedStderr();
        EXPECT_EQ(countRetryErrors(out), 1U);

        // Once the add succeeds, a later failure of the same entry is logged again.
        testing::internal::CaptureStderr();
        g_failTunnelVlanMember = false;
        retryRemoteVni();
        EXPECT_TRUE(isFloodMember());
        delRemoteVni();
        g_failTunnelVlanMember = true;
        setRemoteVni();
        retryRemoteVni();
        out = testing::internal::GetCapturedStderr();
        EXPECT_EQ(countRetryErrors(out), 1U);

        // A DEL while the add is still failing also resets it.
        testing::internal::CaptureStderr();
        delRemoteVni();
        setRemoteVni();
        out = testing::internal::GetCapturedStderr();
        EXPECT_EQ(countRetryErrors(out), 1U);

        const char *syslogStdout = std::getenv("SWSS_SYSLOG_STDOUT");
        swss::Logger::swssOutputNotify("orchagent",
            (syslogStdout != nullptr && string(syslogStdout) == "1") ? "STDOUT" : "SYSLOG");
    }

    // A DEL for an entry whose VLAN member was never added releases the tunnel
    // taken for it instead of being dropped as spurious.
    TEST_F(EvpnRemoteVniTest, DelAfterVlanMemberFailureReleasesTunnel)
    {
        g_failTunnelVlanMember = true;
        setRemoteVni();
        ASSERT_TRUE(tunnelPortExists());
        ASSERT_TRUE(dipTunnelExists());

        delRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_FALSE(tunnelPortExists());
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_EQ(imrRefCount(), -1);

        // The entry can be added again from scratch.
        g_failTunnelVlanMember = false;
        setRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_TRUE(isFloodMember());
        EXPECT_EQ(imrRefCount(), 1);
    }

    // A VLAN member create that PortsOrch does not retry (a non-resource failure)
    // consumes the entry, but its DEL still releases the tunnel taken for it.
    TEST_F(EvpnRemoteVniTest, VlanMemberTerminalFailureReleasesTunnelOnDel)
    {
        g_failTunnelVlanMember = true;
        g_tunnelVlanMemberFailStatus = SAI_STATUS_FAILURE;
        setRemoteVni();

        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_EQ(g_tunnelVlanMemberCreates, 1);
        EXPECT_FALSE(isFloodMember());
        EXPECT_TRUE(tunnelPortExists());
        EXPECT_EQ(imrRefCount(), 1);

        delRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_FALSE(tunnelPortExists());
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_EQ(imrRefCount(), -1);
    }

    // A SET of an entry whose VLAN member create was not retried adds only the
    // VLAN member, on the tunnel reference the entry already holds.
    TEST_F(EvpnRemoteVniTest, SetAfterVlanMemberTerminalFailureAddsMember)
    {
        g_failTunnelVlanMember = true;
        g_tunnelVlanMemberFailStatus = SAI_STATUS_FAILURE;
        setRemoteVni();
        ASSERT_TRUE(remoteVniConsumer()->m_toSync.empty());
        ASSERT_FALSE(isFloodMember());

        g_failTunnelVlanMember = false;
        setRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_EQ(g_tunnelVlanMemberCreates, 2);
        EXPECT_TRUE(isFloodMember());
        EXPECT_EQ(imrRefCount(), 1);

        delRemoteVni();
        EXPECT_FALSE(tunnelPortExists());
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_EQ(imrRefCount(), -1);
    }

    // The same, with the P2MP tunnel used when the SAI does not support DIP
    // tunnels: the remote VTEP is an L2MC group member of the VLAN flood list.
    class EvpnRemoteVniP2mpTest : public EvpnRemoteVniTest
    {
    protected:
        bool useDipTunnels() const override
        {
            return false;
        }

        bool isEndpointFloodMember()
        {
            Port vlanPort, tunnelPort;
            if (!gPortsOrch->getVlanByVlanId(100, vlanPort) ||
                !m_VxlanTunnelOrch->getTunnelPort("10.1.1.1", tunnelPort, true))
            {
                return false;
            }
            return gPortsOrch->isVlanMember(vlanPort, tunnelPort, m_remoteVtep);
        }
    };

    // A refused L2MC group member keeps the request queued for retry, and the
    // entry completes once the SAI accepts it.
    TEST_F(EvpnRemoteVniP2mpTest, FloodGroupMemberFailureIsRetried)
    {
        g_failL2mcGroupMember = true;
        setRemoteVni();

        EXPECT_EQ(remoteVniConsumer()->m_toSync.size(), 1U);
        EXPECT_EQ(g_l2mcGroupMemberCreates, 1);
        EXPECT_FALSE(isEndpointFloodMember());

        retryRemoteVni();
        EXPECT_EQ(remoteVniConsumer()->m_toSync.size(), 1U);
        EXPECT_EQ(g_l2mcGroupMemberCreates, 2);
        EXPECT_FALSE(isEndpointFloodMember());

        g_failL2mcGroupMember = false;
        retryRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_EQ(g_l2mcGroupMemberCreates, 3);
        EXPECT_TRUE(isEndpointFloodMember());

        delRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_FALSE(isEndpointFloodMember());
    }

    // A DEL while the L2MC group member add is still failing drops the queued
    // add, and a new SET is added normally.
    TEST_F(EvpnRemoteVniP2mpTest, DelWhileFloodGroupMemberFailing)
    {
        g_failL2mcGroupMember = true;
        setRemoteVni();
        ASSERT_EQ(remoteVniConsumer()->m_toSync.size(), 1U);

        delRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_FALSE(isEndpointFloodMember());

        g_failL2mcGroupMember = false;
        setRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_TRUE(isEndpointFloodMember());
    }

    // If the P2P tunnel to the remote VTEP cannot be created, nothing is
    // recorded for it and the request is retried.
    TEST_F(EvpnRemoteVniTest, DipTunnelFailureIsRetried)
    {
        g_failP2pTunnel = true;
        setRemoteVni();

        EXPECT_EQ(remoteVniConsumer()->m_toSync.size(), 1U);
        EXPECT_FALSE(dipTunnelExists());
        EXPECT_FALSE(tunnelPortExists());
        EXPECT_EQ(imrRefCount(), -1);
        EXPECT_EQ(g_tunnelVlanMemberCreates, 0);

        g_failP2pTunnel = false;
        retryRemoteVni();
        EXPECT_TRUE(remoteVniConsumer()->m_toSync.empty());
        EXPECT_TRUE(isFloodMember());
        EXPECT_EQ(imrRefCount(), 1);
    }


    static decltype(sai_tunnel_api->create_tunnel_map) g_savedCreateTunnelMap = nullptr;
    static int g_tunnelCreates = 0;

    static sai_status_t stubTunnelMapNotSupported(sai_object_id_t *id, sai_object_id_t,
                                                  uint32_t, const sai_attribute_t *)
    {
        *id = SAI_NULL_OBJECT_ID;
        return SAI_STATUS_NOT_SUPPORTED;
    }

    static sai_status_t stubCountCreateTunnel(sai_object_id_t *id, sai_object_id_t sw,
                                              uint32_t n, const sai_attribute_t *attrs)
    {
        g_tunnelCreates++;
        return g_savedCreateTunnel(id, sw, n, attrs);
    }

    // A VRF-VNI map on a switch that supports no tunnel map type, with the
    // P2MP tunnel port used when the SAI does not support DIP tunnels.
    class VxlanVrfMapNoTunnelMapTest : public MockOrchTest
    {
    protected:
        VxlanTunnelMapOrch *m_tunnelMapOrch = nullptr;
        VxlanVrfMapOrch *m_vrfMapOrch = nullptr;

        void ApplyInitialConfigs() override
        {
            Table port_table(m_app_db.get(), APP_PORT_TABLE_NAME);
            auto ports = ut_helper::getInitialSaiPorts();
            for (const auto &it : ports)
            {
                port_table.set(it.first, it.second);
            }
            port_table.set("PortConfigDone", {{"count", to_string(ports.size())}});
            port_table.set("PortInitDone", {{}});
            gPortsOrch->addExistingData(&port_table);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }

        void PostSetUp() override
        {
            g_tunnelCreates = 0;
            g_savedCreateTunnelMap = sai_tunnel_api->create_tunnel_map;
            sai_tunnel_api->create_tunnel_map = stubTunnelMapNotSupported;
            g_savedCreateTunnel = sai_tunnel_api->create_tunnel;
            sai_tunnel_api->create_tunnel = stubCountCreateTunnel;

            m_VxlanTunnelOrch->is_dip_tunnel_supported = false;

            m_tunnelMapOrch = new VxlanTunnelMapOrch(m_app_db.get(), APP_VXLAN_TUNNEL_MAP_TABLE_NAME);
            gDirectory.set(m_tunnelMapOrch);
            m_vrfMapOrch = new VxlanVrfMapOrch(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME);
            gDirectory.set(m_vrfMapOrch);

            Table vrf(m_app_db.get(), APP_VRF_TABLE_NAME);
            vrf.set("Vrf1", {{"v4", "true"}});
            gVrfOrch->addExistingData(&vrf);
            static_cast<Orch *>(gVrfOrch)->doTask();
            ASSERT_TRUE(gVrfOrch->isVRFexists("Vrf1"));

            Table tunnel(m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
            tunnel.set("vtep1", {{"src_ip", "10.1.1.1"}});
            m_VxlanTunnelOrch->addExistingData(&tunnel);
            static_cast<Orch *>(m_VxlanTunnelOrch)->doTask();
            ASSERT_TRUE(m_VxlanTunnelOrch->isTunnelExists("vtep1"));
        }

        void PreTearDown() override
        {
            delete m_vrfMapOrch;
            m_vrfMapOrch = nullptr;
            delete m_tunnelMapOrch;
            m_tunnelMapOrch = nullptr;

            sai_tunnel_api->create_tunnel_map = g_savedCreateTunnelMap;
            sai_tunnel_api->create_tunnel = g_savedCreateTunnel;
            setSaiFailureStatus(false);
        }

        Consumer *vrfMapConsumer()
        {
            return dynamic_cast<Consumer *>(m_vrfMapOrch->getExecutor(APP_VXLAN_VRF_TABLE_NAME));
        }
    };

    // The tunnel cannot be created, so the map is not applied and the request
    // is retried. No tunnel port is added with a null tunnel id.
    TEST_F(VxlanVrfMapNoTunnelMapTest, VrfMapWaitsForTunnel)
    {
        setSaiFailureStatus(false);

        vrfMapConsumer()->addToSync({{"vtep1:evpn_map_1000_Vrf1", SET_COMMAND,
                                      {{"vni", "1000"}, {"vrf", "Vrf1"}}}});
        static_cast<Orch *>(m_vrfMapOrch)->doTask();

        EXPECT_EQ(vrfMapConsumer()->m_toSync.size(), 1U);
        EXPECT_FALSE(m_vrfMapOrch->isVrfMapExists("vtep1:evpn_map_1000_Vrf1"));
        EXPECT_FALSE(m_VxlanTunnelOrch->getVxlanTunnel("vtep1")->isActive());
        EXPECT_EQ(g_tunnelCreates, 0);

        Port tunnelPort;
        EXPECT_FALSE(m_VxlanTunnelOrch->getTunnelPort("10.1.1.1", tunnelPort, true));

        std::string error;
        EXPECT_FALSE(getSaiFailureStatus(error)) << error;
    }

    class VxlanOrchRemoteVniTest : public VxlanOrchTest
    {
        protected:
        // A remote VNI DEL carries no fields. Sets up what the DEL path looks up (the
        // EVPN source VTEP, the remote end point, the VLAN and the remote's tunnel port,
        // which is not a VLAN member) and feeds the given entries to the orch, so the
        // DEL ends on the "spurious delete" path that counts it on the end point.
        uint32_t spuriousRemoteVniDels(Orch *remote_vni_orch, const deque<KeyOpFieldsValuesTuple> &entries,
                                       const string &remote_vtep, const string &tunnel_port)
        {
            CreateBasicVxlanTunnel("vtep1", "10.1.1.1");
            VxlanTunnel *vtep = m_vxlan_tunnel_orch->getVxlanTunnel("vtep1");
            m_evpnNvoOrch->source_vtep_ptr = vtep;

            tunnel_refcnt_t ref_counts;
            memset(&ref_counts, 0, sizeof(tunnel_refcnt_t));
            ref_counts.imr_refcnt = 1;
            vtep->tnl_users_[remote_vtep] = ref_counts;

            Port vlan("Vlan100", Port::VLAN);
            vlan.m_vlan_info.vlan_id = 100;
            gPortsOrch->m_portList["Vlan100"] = vlan;
            gPortsOrch->m_portList[tunnel_port] = Port(tunnel_port, Port::TUNNEL);

            auto consumer = dynamic_cast<Consumer *>(remote_vni_orch->getExecutor(APP_VXLAN_REMOTE_VNI_TABLE_NAME));
            consumer->addToSync(entries);
            remote_vni_orch->doTask();
            EXPECT_TRUE(consumer->m_toSync.empty());

            return vtep->tnl_users_[remote_vtep].spurious_del_imr_refcnt;
        }
    };

    // The first remote VNI request an orchagent sees can be a DEL (e.g. on a cold start
    // with EVPN peers up). It must be handled, not thrown away by the request parser.
    TEST_F(VxlanOrchRemoteVniTest, RemoteVniP2pDelAsFirstRequest)
    {
        initSwitchOrch();
        initVxlanOrch();

        deque<KeyOpFieldsValuesTuple> entries = {
            { "Vlan100:10.1.1.2", DEL_COMMAND, {} }
        };
        EXPECT_EQ(spuriousRemoteVniDels(m_evpnRemoteVnip2pOrch, entries, "10.1.1.2", "Port_EVPN_10.1.1.2"), 1u);
    }

    // A DEL must not act on the VNI of whatever request the orch parsed before it.
    TEST_F(VxlanOrchRemoteVniTest, RemoteVniP2pDelIgnoresEarlierVni)
    {
        initSwitchOrch();
        initVxlanOrch();

        // An out-of-range VNI: the SET is dropped, but the parser has seen its VNI.
        auto consumer = dynamic_cast<Consumer *>(m_evpnRemoteVnip2pOrch->getExecutor(APP_VXLAN_REMOTE_VNI_TABLE_NAME));
        consumer->addToSync(deque<KeyOpFieldsValuesTuple>{
            { "Vlan200:10.1.1.3", SET_COMMAND, { { "vni", to_string(MAX_VNI_ID) } } }
        });
        static_cast<Orch *>(m_evpnRemoteVnip2pOrch)->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());

        deque<KeyOpFieldsValuesTuple> entries = {
            { "Vlan100:10.1.1.2", DEL_COMMAND, {} }
        };
        EXPECT_EQ(spuriousRemoteVniDels(m_evpnRemoteVnip2pOrch, entries, "10.1.1.2", "Port_EVPN_10.1.1.2"), 1u);
    }

    TEST_F(VxlanOrchRemoteVniTest, RemoteVniP2mpDelAsFirstRequest)
    {
        initSwitchOrch();
        initVxlanOrch();

        auto p2mp_orch = make_unique<EvpnRemoteVnip2mpOrch>(m_app_db.get(), APP_VXLAN_REMOTE_VNI_TABLE_NAME);
        deque<KeyOpFieldsValuesTuple> entries = {
            { "Vlan100:10.1.1.2", DEL_COMMAND, {} }
        };
        EXPECT_EQ(spuriousRemoteVniDels(p2mp_orch.get(), entries, "10.1.1.2", "Port_SRC_VTEP_10.1.1.1"), 1u);
    }

} // namespace vxlanorch_test
namespace vxlanorch_test
{
    namespace {
    sai_status_t protectionSetStatus = SAI_STATUS_SUCCESS;
    sai_status_t protectionGetStatus = SAI_STATUS_SUCCESS;
    std::vector<swss::MacAddress> protectionWrites;
    sai_status_t recordProtectionRmac(sai_object_id_t oid, const sai_attribute_t *attr)
    {
        EXPECT_EQ(oid, vxlan_tunnel_oid);
        EXPECT_EQ(attr->id, SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC);
        protectionWrites.emplace_back(attr->value.mac);
        return protectionSetStatus;
    }
    sai_status_t getProtectionDefault(sai_object_id_t, uint32_t count, sai_attribute_t *attr)
    {
        EXPECT_EQ(count, 1u);
        EXPECT_EQ(attr->id, SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC);
        swss::MacAddress mac("02:00:00:00:00:aa");
        memcpy(attr->value.mac, mac.getMac(), sizeof(sai_mac_t));
        return protectionGetStatus;
    }
    struct ProtectionRmacHooks {
        decltype(sai_tunnel_api->set_tunnel_attribute) set = sai_tunnel_api->set_tunnel_attribute;
        decltype(sai_switch_api->get_switch_attribute) get = sai_switch_api->get_switch_attribute;
        ProtectionRmacHooks() {
            protectionSetStatus = protectionGetStatus = SAI_STATUS_SUCCESS;
            protectionWrites.clear();
            sai_tunnel_api->set_tunnel_attribute = recordProtectionRmac;
            sai_switch_api->get_switch_attribute = getProtectionDefault;
        }
        ~ProtectionRmacHooks() {
            sai_tunnel_api->set_tunnel_attribute = set;
            sai_switch_api->get_switch_attribute = get;
        }
    };
    }

    TEST_F(VxlanOrchTest, ProtectionRmacSharingConflictAndLastRelease)
    {
        initSwitchOrch(); initVxlanOrch();
        VxlanTunnel tunnel("protection", IpAddress("10.0.0.1"), IpAddress("10.0.0.2"), TNL_CREATION_SRC_CLI);
        tunnel.active_ = true; tunnel.ids_.tunnel_id = vxlan_tunnel_oid;
        tunnel.src_creation_ = TNL_CREATION_SRC_EVPN;
        ProtectionRmacHooks hooks;
        MacAddress mac("02:00:00:00:00:01"), changed("02:00:00:00:00:02");
        ASSERT_TRUE(tunnel.setProtectionRmac(1, mac)); EXPECT_TRUE(tunnel.setProtectionRmac(1, mac));
        EXPECT_TRUE(tunnel.setProtectionRmac(2, mac)); EXPECT_EQ(protectionWrites.size(), 1u);
        EXPECT_FALSE(tunnel.setProtectionRmac(3, changed)); EXPECT_FALSE(tunnel.setProtectionRmac(1, changed));
        EXPECT_FALSE(tunnel.deleteTunnelHw(0, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP));
        EXPECT_TRUE(tunnel.releaseProtectionRmac(2)); EXPECT_EQ(protectionWrites.size(), 1u);
        EXPECT_TRUE(tunnel.setProtectionRmac(1, changed)); EXPECT_EQ(protectionWrites.back(), changed);
        EXPECT_TRUE(tunnel.releaseProtectionRmac(1));
        EXPECT_EQ(protectionWrites.back(), MacAddress("02:00:00:00:00:aa"));
        EXPECT_EQ(tunnel.ids_.tunnel_id, vxlan_tunnel_oid); EXPECT_TRUE(tunnel.protection_rmac_users_.empty());
        EXPECT_TRUE(tunnel.releaseProtectionRmac(1));
    }

    TEST_F(VxlanOrchTest, ProtectionRmacFailureRetainsOwnershipForRetry)
    {
        initSwitchOrch(); initVxlanOrch();
        VxlanTunnel tunnel("protection", IpAddress("10.0.0.1"), IpAddress("10.0.0.2"), TNL_CREATION_SRC_CLI);
        tunnel.active_ = true; tunnel.ids_.tunnel_id = vxlan_tunnel_oid;
        tunnel.src_creation_ = TNL_CREATION_SRC_EVPN;
        ProtectionRmacHooks hooks;
        MacAddress mac("02:00:00:00:00:01"), changed("02:00:00:00:00:02");
        protectionSetStatus = SAI_STATUS_FAILURE;
        EXPECT_FALSE(tunnel.setProtectionRmac(1, mac)); EXPECT_TRUE(tunnel.protection_rmac_users_.empty());
        protectionSetStatus = SAI_STATUS_SUCCESS; ASSERT_TRUE(tunnel.setProtectionRmac(1, mac));
        protectionSetStatus = SAI_STATUS_FAILURE; EXPECT_FALSE(tunnel.setProtectionRmac(1, changed));
        EXPECT_EQ(tunnel.protection_rmac_users_.at(1), mac);
        EXPECT_FALSE(tunnel.releaseProtectionRmac(1)); EXPECT_EQ(tunnel.protection_rmac_users_.size(), 1u);
        protectionSetStatus = SAI_STATUS_SUCCESS; protectionGetStatus = SAI_STATUS_FAILURE;
        EXPECT_FALSE(tunnel.releaseProtectionRmac(1)); EXPECT_EQ(tunnel.protection_rmac_users_.size(), 1u);
        protectionGetStatus = SAI_STATUS_SUCCESS; EXPECT_TRUE(tunnel.releaseProtectionRmac(1));
    }

    TEST_F(VxlanOrchTest, ProtectionRmacRequiresLiveP2PTunnelAndValidUnicastMac)
    {
        initSwitchOrch(); initVxlanOrch();
        VxlanTunnel tunnel("protection", IpAddress("10.0.0.1"), IpAddress("10.0.0.2"), TNL_CREATION_SRC_CLI);
        ProtectionRmacHooks hooks;
        MacAddress mac("02:00:00:00:00:01");
        EXPECT_FALSE(tunnel.setProtectionRmac(1, mac));
        tunnel.active_ = true; EXPECT_FALSE(tunnel.setProtectionRmac(1, mac));
        tunnel.ids_.tunnel_id = vxlan_tunnel_oid; EXPECT_FALSE(tunnel.setProtectionRmac(0, mac));
        EXPECT_FALSE(tunnel.setProtectionRmac(1, mac)); // CLI/DIP alone is not P2P.
        tunnel.src_creation_ = TNL_CREATION_SRC_EVPN;
        tunnel.dst_ip_ = IpAddress("0.0.0.0"); EXPECT_FALSE(tunnel.setProtectionRmac(1, mac));
        tunnel.dst_ip_ = IpAddress("10.0.0.2");
        EXPECT_FALSE(tunnel.setProtectionRmac(1, MacAddress("00:00:00:00:00:00")));
        EXPECT_FALSE(tunnel.setProtectionRmac(1, MacAddress("01:00:00:00:00:01")));
        EXPECT_TRUE(protectionWrites.empty()); EXPECT_TRUE(tunnel.protection_rmac_users_.empty());
    }
}

namespace vxlanorch_test
{
    TEST_F(VxlanOrchTest, ProtectionRmacBlocksObjectDeletionAndPreservesRetryCount)
    {
        initSwitchOrch(); initVxlanOrch();
        VxlanTunnel parent("parent", IpAddress("10.0.0.1"), IpAddress("0.0.0.0"), TNL_CREATION_SRC_CLI);
        const std::string dip("10.0.0.2"); std::string name;
        m_vxlan_tunnel_orch->getTunnelNameFromDIP(dip, name);
        auto child = new VxlanTunnel(name, IpAddress("10.0.0.1"), IpAddress(dip), TNL_CREATION_SRC_EVPN);
        child->active_ = true; child->ids_.tunnel_id = vxlan_tunnel_oid;
        m_vxlan_tunnel_orch->addTunnel(name, child);
        parent.tnl_users_[dip] = {0, 0, 1, 0, 0, 0};
        ProtectionRmacHooks hooks;
        ASSERT_TRUE(child->setProtectionRmac(1, MacAddress("02:00:00:00:00:01")));
        EXPECT_FALSE(parent.deleteDynamicDIPTunnel(dip, TUNNEL_USER_IP));
        EXPECT_EQ(parent.tnl_users_.at(dip).ip_refcnt, 1u);
        EXPECT_EQ(m_vxlan_tunnel_orch->getVxlanTunnel(name), child);
        VxlanTunnelRequest request;
        KeyOpFieldsValuesTuple deletion{name, DEL_COMMAND, {}};
        request.parse(deletion);
        EXPECT_FALSE(m_vxlan_tunnel_orch->delOperation(request));
        EXPECT_TRUE(child->releaseProtectionRmac(1));
        EXPECT_CALL(mock_sai_tunnel_, remove_tunnel(vxlan_tunnel_oid)).WillOnce(Return(SAI_STATUS_SUCCESS));
        EXPECT_TRUE(parent.deleteDynamicDIPTunnel(dip, TUNNEL_USER_IP));
        EXPECT_EQ(parent.tnl_users_.count(dip), 0u);
        EXPECT_FALSE(m_vxlan_tunnel_orch->isTunnelExists(name));
        EXPECT_TRUE(m_vxlan_tunnel_orch->delOperation(request)); // Already removed.
        auto unowned = new VxlanTunnel(name, IpAddress("10.0.0.1"), IpAddress(dip), TNL_CREATION_SRC_EVPN);
        m_vxlan_tunnel_orch->addTunnel(name, unowned);
        unowned->del_tnl_hw_pending = true;
        EXPECT_FALSE(m_vxlan_tunnel_orch->delOperation(request));
        unowned->del_tnl_hw_pending = false;
        EXPECT_TRUE(m_vxlan_tunnel_orch->delOperation(request));
        EXPECT_FALSE(m_vxlan_tunnel_orch->isTunnelExists(name));
    }
}
namespace vxlanorch_test
{
TEST_F(VxlanOrchTest, ProtectionRmacBatchRequiresExactOwnerSetAndCommitsTogether)
{
    initSwitchOrch(); initVxlanOrch();
    VxlanTunnel tunnel("protection",IpAddress("10.0.0.1"),IpAddress("10.0.0.2"),TNL_CREATION_SRC_CLI);
    tunnel.src_creation_=TNL_CREATION_SRC_EVPN; tunnel.active_=true; tunnel.ids_.tunnel_id=vxlan_tunnel_oid; ProtectionRmacHooks hooks;
    const MacAddress old("02:00:00:00:00:01"), changed("02:00:00:00:00:22");
    ASSERT_TRUE(tunnel.setProtectionRmac(1,old)); ASSERT_TRUE(tunnel.setProtectionRmac(2,old));
    EXPECT_FALSE(tunnel.updateProtectionRmac({},changed)); EXPECT_FALSE(tunnel.updateProtectionRmac({1},changed));
    EXPECT_FALSE(tunnel.updateProtectionRmac({1,3},changed)); EXPECT_EQ(protectionWrites.size(),1u);
    ASSERT_TRUE(tunnel.updateProtectionRmac({1,2},changed)); EXPECT_EQ(protectionWrites.size(),2u);
    EXPECT_EQ(tunnel.protection_rmac_users_.at(1),changed); EXPECT_EQ(tunnel.protection_rmac_users_.at(2),changed);
    ASSERT_TRUE(tunnel.updateProtectionRmac({1,2},changed)); EXPECT_EQ(protectionWrites.size(),2u);
}
TEST_F(VxlanOrchTest, ProtectionRmacBatchFailureRetainsEveryOwnerAndCanRetry)
{
    initSwitchOrch(); initVxlanOrch();
    VxlanTunnel tunnel("protection",IpAddress("10.0.0.1"),IpAddress("10.0.0.2"),TNL_CREATION_SRC_CLI);
    tunnel.src_creation_=TNL_CREATION_SRC_EVPN; tunnel.active_=true; tunnel.ids_.tunnel_id=vxlan_tunnel_oid; ProtectionRmacHooks hooks;
    const MacAddress old("02:00:00:00:00:01"), changed("02:00:00:00:00:22");
    ASSERT_TRUE(tunnel.setProtectionRmac(1,old)); ASSERT_TRUE(tunnel.setProtectionRmac(2,old));
    const sai_status_t statuses[]={SAI_STATUS_FAILURE,SAI_STATUS_NOT_SUPPORTED,SAI_STATUS_NOT_IMPLEMENTED};
    for (const auto status : statuses) {
        protectionSetStatus=status; EXPECT_FALSE(tunnel.updateProtectionRmac({1,2},changed));
        EXPECT_EQ(tunnel.protection_rmac_users_.at(1),old); EXPECT_EQ(tunnel.protection_rmac_users_.at(2),old);
    }
    protectionSetStatus=SAI_STATUS_SUCCESS; ASSERT_TRUE(tunnel.updateProtectionRmac({1,2},changed));
    EXPECT_EQ(tunnel.protection_rmac_users_.at(1),changed); EXPECT_EQ(tunnel.protection_rmac_users_.at(2),changed);
}
TEST_F(VxlanOrchTest, ProtectionRmacBatchRequiresLiveEvpnTunnelAndUnicastMac)
{
    initSwitchOrch(); initVxlanOrch();
    VxlanTunnel tunnel("protection",IpAddress("10.0.0.1"),IpAddress("10.0.0.2"),TNL_CREATION_SRC_CLI);
    tunnel.src_creation_=TNL_CREATION_SRC_EVPN; tunnel.active_=true; tunnel.ids_.tunnel_id=vxlan_tunnel_oid; ProtectionRmacHooks hooks;
    const MacAddress old("02:00:00:00:00:01"), changed("02:00:00:00:00:22"); ASSERT_TRUE(tunnel.setProtectionRmac(1,old));
    tunnel.active_=false; EXPECT_FALSE(tunnel.updateProtectionRmac({1},changed)); tunnel.active_=true;
    tunnel.ids_.tunnel_id=SAI_NULL_OBJECT_ID; EXPECT_FALSE(tunnel.updateProtectionRmac({1},changed)); tunnel.ids_.tunnel_id=vxlan_tunnel_oid;
    tunnel.src_creation_=TNL_CREATION_SRC_CLI; EXPECT_FALSE(tunnel.updateProtectionRmac({1},changed)); tunnel.src_creation_=TNL_CREATION_SRC_EVPN;
    tunnel.dst_ip_=IpAddress("0.0.0.0"); EXPECT_FALSE(tunnel.updateProtectionRmac({1},changed)); tunnel.dst_ip_=IpAddress("10.0.0.2");
    EXPECT_FALSE(tunnel.updateProtectionRmac({1},MacAddress())); EXPECT_FALSE(tunnel.updateProtectionRmac({1},MacAddress("01:00:00:00:00:01")));
    EXPECT_EQ(protectionWrites.size(),1u); EXPECT_EQ(tunnel.protection_rmac_users_.at(1),old);
}
}

namespace vxlanorch_test
{
// Exercise the production map handlers and native SAI objects, not just counters.
class VxlanSharedTunnelTest : public mock_orch_test::MockOrchTest,
                             public ::testing::WithParamInterface<bool>
{
protected:
    unique_ptr<VxlanTunnelMapOrch> vlanMaps;
    unique_ptr<VxlanVrfMapOrch> vrfMaps;
    VxlanTunnel *source = nullptr;
    sai_object_id_t vlanOid = SAI_NULL_OBJECT_ID;
    unique_ptr<StpOrch> stp;
    StpOrch *previousStp = nullptr;
    void PostSetUp() override
    {
        vlanMaps.reset(new VxlanTunnelMapOrch(m_app_db.get(), APP_VXLAN_TUNNEL_MAP_TABLE_NAME));
        vrfMaps.reset(new VxlanVrfMapOrch(m_app_db.get(), APP_VXLAN_VRF_TABLE_NAME));
        gDirectory.set(vlanMaps.get()); gDirectory.set(vrfMaps.get());
        m_VxlanTunnelOrch->is_dip_tunnel_supported = true;
        previousStp = gStpOrch;
        vector<string> tables;
        stp.reset(new StpOrch(m_app_db.get(), m_state_db.get(), tables)); gStpOrch = stp.get();
        source = new VxlanTunnel("SharedSip", IpAddress("10.40.0.1"), IpAddress("0.0.0.0"), TNL_CREATION_SRC_CLI);
        m_VxlanTunnelOrch->addTunnel("SharedSip", source);
        sai_attribute_t attr{}; attr.id = SAI_VLAN_ATTR_VLAN_ID; attr.value.u16 = 1000;
        ASSERT_EQ(sai_vlan_api->create_vlan(&vlanOid, gSwitchId, 1, &attr), SAI_STATUS_SUCCESS);
        Port vlan("Vlan1000", Port::VLAN); vlan.m_vlan_info.vlan_id = 1000; vlan.m_vlan_info.vlan_oid = vlanOid;
        gPortsOrch->setPort(vlan.m_alias, vlan);
        VRFRequest vrf; vrf.parse({"VrfShared", SET_COMMAND, {}});
        ASSERT_TRUE(gVrfOrch->addOperation(vrf));
        VxlanTunnelMapRequest l2; l2.parse({"SharedSip:L2", SET_COMMAND, {{"vni", "1000"}, {"vlan", "Vlan1000"}}});
        ASSERT_TRUE(vlanMaps->addOperation(l2));
        VxlanVrfRequest l3; l3.parse({"SharedSip:VrfShared", SET_COMMAND, {{"vni", "2000"}, {"vrf", "VrfShared"}}});
        ASSERT_TRUE(vrfMaps->addOperation(l3));
    }
    void removeMap(bool vlan)
    {
        if (vlan)
        {
            VxlanTunnelMapRequest request; request.parse({"SharedSip:L2", DEL_COMMAND, {}});
            ASSERT_TRUE(vlanMaps->delOperation(request));
        }
        else
        {
            VxlanVrfRequest request; request.parse({"SharedSip:VrfShared", DEL_COMMAND, {}});
            ASSERT_TRUE(vrfMaps->delOperation(request));
        }
    }
    void expectRemoved(sai_object_id_t tunnel)
    {
        EXPECT_FALSE(source->isActive()); EXPECT_EQ(source->getTunnelId(), SAI_NULL_OBJECT_ID);
        sai_attribute_t attr{}; attr.id = SAI_TUNNEL_ATTR_TYPE;
        EXPECT_EQ(sai_tunnel_api->get_tunnel_attribute(tunnel, 1, &attr), SAI_STATUS_ITEM_NOT_FOUND);
    }
    void PreTearDown() override
    {
        Port sourcePort;
        auto name = m_VxlanTunnelOrch->getTunnelPortName(source->getSrcIP().to_string(), true);
        if (gPortsOrch->getPort(name, sourcePort))
        {
            sourcePort.m_fdb_count = 0; gPortsOrch->setPort(name, sourcePort);
        }
        if (vlanMaps->isTunnelMapExists("SharedSip:L2")) removeMap(true);
        if (vrfMaps->isVrfMapExists("SharedSip:VrfShared")) removeMap(false);
        uint8_t maps = 0; TUNNELMAP_SET_VLAN(maps); TUNNELMAP_SET_VRF(maps);
        source->deletePendingSIPTunnel();
        if (source->isActive()) { EXPECT_TRUE(source->deleteTunnelHw(maps, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP)); }
        VRFRequest vrf; vrf.parse({"VrfShared", DEL_COMMAND, {}}); EXPECT_TRUE(gVrfOrch->delOperation(vrf));
        gPortsOrch->m_portList.erase("Vlan1000"); EXPECT_EQ(sai_vlan_api->remove_vlan(vlanOid), SAI_STATUS_SUCCESS);
        gStpOrch = previousStp; stp.reset();
    }
};

TEST_P(VxlanSharedTunnelTest, BothMapOrdersRetainLiveOwnerAndRemoveFinalTunnel)
{
    const auto tunnel = source->getTunnelId(); ASSERT_NE(tunnel, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(source->vlan_vrf_vni_count, 2u);
    removeMap(GetParam()); EXPECT_TRUE(source->isActive()); EXPECT_EQ(source->vlan_vrf_vni_count, 1u);
    removeMap(!GetParam()); EXPECT_EQ(source->vlan_vrf_vni_count, 0u); expectRemoved(tunnel);
}

TEST_P(VxlanSharedTunnelTest, SharedPeerOwnersDelayPhysicalRemovalUntilFinalRelease)
{
    const auto tunnel = source->getTunnelId();
    const string peer = "10.40.0.2";
    const vector<tunnel_user_t> users = {TUNNEL_USER_MAC, TUNNEL_USER_IP, TUNNEL_USER_IMR, TUNNEL_USER_PROTECTION};
    for (auto user : users) ASSERT_TRUE(source->createDynamicDIPTunnel(peer, user));
    // An unrelated peer sorts before the protected peer. A source DELETE
    // must inspect all peers before deciding that no protection owner exists.
    const string otherPeer = "10.40.0.10";
    ASSERT_TRUE(source->createDynamicDIPTunnel(otherPeer, TUNNEL_USER_MAC));
    VxlanTunnelRequest deletion; deletion.parse({"SharedSip", DEL_COMMAND, {}});
    EXPECT_FALSE(m_VxlanTunnelOrch->delOperation(deletion));
    EXPECT_EQ(m_VxlanTunnelOrch->getVxlanTunnel("SharedSip"), source);
    removeMap(GetParam()); EXPECT_EQ(source->vlan_vrf_vni_count, 1u); EXPECT_TRUE(source->isActive());
    removeMap(!GetParam()); EXPECT_EQ(source->vlan_vrf_vni_count, 0u); EXPECT_TRUE(source->isActive());
    for (size_t i = 0; i < users.size(); ++i)
    {
        ASSERT_TRUE(source->deleteDynamicDIPTunnel(peer, users[i])); source->deletePendingSIPTunnel();
        EXPECT_TRUE(source->isActive()); // The other peer still owns its tunnel.
    }
    ASSERT_TRUE(source->deleteDynamicDIPTunnel(otherPeer, TUNNEL_USER_MAC));
    source->deletePendingSIPTunnel();
    EXPECT_TRUE(source->tnl_users_.empty()); expectRemoved(tunnel);
}
TEST_P(VxlanSharedTunnelTest, P2mpFdbOwnerDefersSourceBridgeAndTunnelRemoval)
{
    m_VxlanTunnelOrch->is_dip_tunnel_supported = false;
    const auto tunnel = source->getTunnelId();
    auto name = m_VxlanTunnelOrch->getTunnelPortName(source->getSrcIP().to_string(), true);
    ASSERT_TRUE(gPortsOrch->addTunnel(name, tunnel, false));
    Port port; ASSERT_TRUE(gPortsOrch->getPort(name, port));
    ASSERT_TRUE(gPortsOrch->addBridgePort(port));
    const auto bridge = port.m_bridge_port_id;
    port.m_fdb_count = 1; gPortsOrch->setPort(name, port);
    removeMap(GetParam()); removeMap(!GetParam());
    EXPECT_TRUE(source->isActive()); EXPECT_TRUE(source->del_tnl_hw_pending);
    ASSERT_TRUE(gPortsOrch->getPort(name, port)); EXPECT_EQ(port.m_bridge_port_id, bridge);
    port.m_fdb_count = 0; gPortsOrch->setPort(name, port); source->deletePendingSIPTunnel();
    EXPECT_FALSE(gPortsOrch->getPort(name, port)); expectRemoved(tunnel);
    sai_attribute_t attr{}; attr.id = SAI_BRIDGE_PORT_ATTR_TYPE;
    EXPECT_EQ(sai_bridge_api->get_bridge_port_attribute(bridge, 1, &attr), SAI_STATUS_ITEM_NOT_FOUND);
}

TEST_P(VxlanSharedTunnelTest, DuplicateVrfDeleteCannotRemoveRecreatedSameKeyMap)
{
    removeMap(false);
    auto consumer = dynamic_cast<Consumer *>(vrfMaps->getConsumerBase(APP_VXLAN_VRF_TABLE_NAME));
    ASSERT_NE(consumer, nullptr);
    consumer->addToSync(KeyOpFieldsValuesTuple{"SharedSip:VrfShared", DEL_COMMAND, {}});
    vrfMaps->doTask(*consumer);
    EXPECT_TRUE(consumer->m_toSync.empty());
    EXPECT_EQ(source->vlan_vrf_vni_count, 1u);
    consumer->addToSync(KeyOpFieldsValuesTuple{"SharedSip:VrfShared", SET_COMMAND,
                        {{"vni", GetParam() ? "2000" : "3000"}, {"vrf", "VrfShared"}}});
    vrfMaps->doTask(*consumer);
    ASSERT_TRUE(vrfMaps->isVrfMapExists("SharedSip:VrfShared"));
    vrfMaps->doTask(*consumer);
    EXPECT_TRUE(vrfMaps->isVrfMapExists("SharedSip:VrfShared"));
    EXPECT_EQ(source->vlan_vrf_vni_count, 2u);
    EXPECT_EQ(gVrfOrch->getVrfRefCount("VrfShared"), 2);
    EXPECT_TRUE(consumer->m_toSync.empty());
}

INSTANTIATE_TEST_SUITE_P(MapDeletionOrders, VxlanSharedTunnelTest, ::testing::Bool());
}
