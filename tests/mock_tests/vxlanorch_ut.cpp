#include "table.h"
#include "producerstatetable.h"
#include "consumerstatetable.h"
#include <memory>

#define private public
#define protected public

#include "directory.h"
#include "warm_restart.h"
#include "orch.h"
#include "vxlanorch.h"
#include "portsorch.h"

#undef protected
#undef private

#include "ut_helper.h"
#include "common/vxlan_ut_helpers.h"
#include "mock_orchagent_main.h"
#include "mock_sai_api.h"
#include "mock_sai_tunnel.h"
#include "mock_sai_capability_wrap.h"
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

    /*
     * TTL modes of the VxLAN tunnels orchagent creates, against the SAI's enum capability for
     * SAI_TUNNEL_ATTR_ENCAP_TTL_MODE / DECAP_TTL_MODE: the EVPN P2MP tunnel, the P2P tunnel
     * createDynamicDIPTunnel makes for a remote VTEP, and a tunnel created with an explicit encap
     * TTL (as a VNET does).
     */
    class VxlanTtlModeTest : public VxlanOrchTest
    {
        protected:
            struct Created
            {
                std::map<sai_attr_id_t, int32_t> attrs;
                bool has(sai_attr_id_t id) const { return attrs.count(id) != 0; }
                int32_t at(sai_attr_id_t id) const { return attrs.at(id); }
            };

            static sai_enum_cap_ut::EnumValuesCapabilityOverride ttlCaps(sai_status_t status,
                                                                         std::vector<int32_t> encap,
                                                                         std::vector<int32_t> decap)
            {
                return [=](sai_object_id_t, sai_object_type_t object_type, sai_attr_id_t attr_id,
                           sai_s32_list_t *caps) -> sai_status_t {
                    // Every other query fails, PEER_MODE included: the orch then treats P2P tunnels as supported.
                    if (object_type != SAI_OBJECT_TYPE_TUNNEL ||
                        (attr_id != SAI_TUNNEL_ATTR_ENCAP_TTL_MODE && attr_id != SAI_TUNNEL_ATTR_DECAP_TTL_MODE))
                    {
                        return SAI_STATUS_NOT_SUPPORTED;
                    }
                    if (status != SAI_STATUS_SUCCESS)
                    {
                        return status;
                    }
                    const auto &values = attr_id == SAI_TUNNEL_ATTR_ENCAP_TTL_MODE ? encap : decap;
                    if (caps->count < values.size())
                    {
                        caps->count = static_cast<uint32_t>(values.size());
                        return SAI_STATUS_BUFFER_OVERFLOW;
                    }
                    std::copy(values.begin(), values.end(), caps->list);
                    caps->count = static_cast<uint32_t>(values.size());
                    return SAI_STATUS_SUCCESS;
                };
            }

            // Creates the three tunnels; the P2MP tunnel (and so its P2P tunnel) has ttl_mode configured.
            std::vector<Created> createTunnels(VxlanTunnelTTLMode configured)
            {
                initSwitchOrch();
                initVxlanOrch();
                VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();

                VxlanTunnel* sip_tunnel = new VxlanTunnel("evpn_sip", IpAddress("10.1.0.1"), IpAddress("0.0.0.0"),
                                                          TNL_CREATION_SRC_EVPN, configured);
                vxlan_orch->addTunnel("evpn_sip", sip_tunnel);
                VxlanTunnel* vnet_tunnel = new VxlanTunnel("vnet_tnl", IpAddress("10.1.0.2"), IpAddress("0.0.0.0"),
                                                           TNL_CREATION_SRC_CLI);
                vxlan_orch->addTunnel("vnet_tnl", vnet_tunnel);

                std::vector<Created> created;
                EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(DoAll(SetArgPointee<0>(vxlan_tunnel_map_oid), Return(SAI_STATUS_SUCCESS)));
                EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
                    .Times(3)
                    .WillRepeatedly(Invoke([&](sai_object_id_t *tunnel_id, sai_object_id_t,
                                               uint32_t attr_count, const sai_attribute_t *attr_list) {
                        Created c;
                        for (uint32_t i = 0; i < attr_count; i++)
                        {
                            switch (attr_list[i].id)
                            {
                            case SAI_TUNNEL_ATTR_PEER_MODE:
                            case SAI_TUNNEL_ATTR_ENCAP_TTL_MODE:
                            case SAI_TUNNEL_ATTR_DECAP_TTL_MODE:
                                c.attrs[attr_list[i].id] = attr_list[i].value.s32;
                                break;
                            case SAI_TUNNEL_ATTR_ENCAP_TTL_VAL:
                                c.attrs[attr_list[i].id] = attr_list[i].value.u8;
                                break;
                            default:
                                c.attrs[attr_list[i].id] = 0;
                            }
                        }
                        created.push_back(c);
                        *tunnel_id = vxlan_tunnel_oid;
                        return SAI_STATUS_SUCCESS;
                    }));
                EXPECT_CALL(mock_sai_tunnel_, create_tunnel_term_table_entry(_, _, _, _))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(DoAll(SetArgPointee<0>(vxlan_tunnel_term_table_entry_oid), Return(SAI_STATUS_SUCCESS)));
                EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_term_table_entry(_))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(Return(SAI_STATUS_SUCCESS));
                EXPECT_CALL(mock_sai_tunnel_, remove_tunnel(_))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(Return(SAI_STATUS_SUCCESS));
                EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

                uint8_t mapper_list = 0;
                TUNNELMAP_SET_VLAN(mapper_list);
                TUNNELMAP_SET_VRF(mapper_list);
                EXPECT_TRUE(sip_tunnel->createTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP));
                EXPECT_TRUE(sip_tunnel->createDynamicDIPTunnel("20.1.0.1", TUNNEL_USER_IMR));
                EXPECT_TRUE(vnet_tunnel->createTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP, true, 128));

                EXPECT_TRUE(sip_tunnel->deleteDynamicDIPTunnel("20.1.0.1", TUNNEL_USER_IMR, true));
                vnet_tunnel->deleteTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP);
                sip_tunnel->deleteTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP);
                vxlan_orch->delTunnel("vnet_tnl");
                vxlan_orch->delTunnel("evpn_sip");

                EXPECT_EQ(created.size(), 3u);
                if (created.size() == 3u)
                {
                    EXPECT_EQ(created[0].at(SAI_TUNNEL_ATTR_PEER_MODE), SAI_TUNNEL_PEER_MODE_P2MP);
                    EXPECT_EQ(created[1].at(SAI_TUNNEL_ATTR_PEER_MODE), SAI_TUNNEL_PEER_MODE_P2P);
                    // The explicit encap TTL is always PIPE with that TTL.
                    EXPECT_EQ(created[2].at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE), SAI_TUNNEL_TTL_MODE_PIPE_MODEL);
                    EXPECT_EQ(created[2].at(SAI_TUNNEL_ATTR_ENCAP_TTL_VAL), 128);
                    // VNET decap without a configured ttl_mode stays at the SAI default.
                    EXPECT_FALSE(created[2].has(SAI_TUNNEL_ATTR_DECAP_TTL_MODE));
                }
                return created;
            }

            // STATE_DB SWITCH_CAPABILITY|switch VXLAN_ENCAP_TTL_UNIFORM_CAPABLE, "" when absent.
            std::string encapUniformCapable()
            {
                Table table(m_state_db.get(), "SWITCH_CAPABILITY");
                std::string value;
                return table.hget("switch", "VXLAN_ENCAP_TTL_UNIFORM_CAPABLE", value) ? value : "";
            }

            static void expectEncapPipe255(const std::vector<Created> &created)
            {
                for (size_t i = 0; i < 2 && i < created.size(); i++)
                {
                    ASSERT_TRUE(created[i].has(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE)) << "tunnel " << i;
                    EXPECT_EQ(created[i].at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE), SAI_TUNNEL_TTL_MODE_PIPE_MODEL) << "tunnel " << i;
                    ASSERT_TRUE(created[i].has(SAI_TUNNEL_ATTR_ENCAP_TTL_VAL)) << "tunnel " << i;
                    EXPECT_EQ(created[i].at(SAI_TUNNEL_ATTR_ENCAP_TTL_VAL), 255) << "tunnel " << i;
                }
            }

            static void expectDecap(const std::vector<Created> &created, size_t count, int32_t mode)
            {
                for (size_t i = 0; i < count && i < created.size(); i++)
                {
                    ASSERT_TRUE(created[i].has(SAI_TUNNEL_ATTR_DECAP_TTL_MODE)) << "tunnel " << i;
                    EXPECT_EQ(created[i].at(SAI_TUNNEL_ATTR_DECAP_TTL_MODE), mode) << "tunnel " << i;
                }
            }
    };

    TEST_F(VxlanTtlModeTest, EncapUniformWhenSaiListsUniform)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        auto created = createTunnels(VxlanTunnelTTLMode::NOT_SET);
        EXPECT_EQ(encapUniformCapable(), "true");
        ASSERT_EQ(created.size(), 3u);
        for (size_t i = 0; i < 2; i++)
        {
            ASSERT_TRUE(created[i].has(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE)) << "tunnel " << i;
            EXPECT_EQ(created[i].at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE), SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL) << "tunnel " << i;
            EXPECT_FALSE(created[i].has(SAI_TUNNEL_ATTR_ENCAP_TTL_VAL)) << "tunnel " << i;
        }
        expectDecap(created, 2, SAI_TUNNEL_TTL_MODE_PIPE_MODEL);
    }

    TEST_F(VxlanTtlModeTest, EncapPipe255WhenSaiListsPipeOnly)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        auto created = createTunnels(VxlanTunnelTTLMode::NOT_SET);
        EXPECT_EQ(encapUniformCapable(), "false");
        ASSERT_EQ(created.size(), 3u);
        expectEncapPipe255(created);
        expectDecap(created, 2, SAI_TUNNEL_TTL_MODE_PIPE_MODEL);
    }

    TEST_F(VxlanTtlModeTest, EncapPipe255WhenCapabilityQueryFails)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_NOT_SUPPORTED, {}, {}));
        auto created = createTunnels(VxlanTunnelTTLMode::NOT_SET);
        EXPECT_EQ(encapUniformCapable(), "false");
        ASSERT_EQ(created.size(), 3u);
        expectEncapPipe255(created);
        expectDecap(created, 2, SAI_TUNNEL_TTL_MODE_PIPE_MODEL);
    }

    TEST_F(VxlanTtlModeTest, ConfiguredUniformDecapOnP2mpAndDipTunnels)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        auto created = createTunnels(VxlanTunnelTTLMode::UNIFORM);
        ASSERT_EQ(created.size(), 3u);
        expectEncapPipe255(created);
        expectDecap(created, 2, SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL);
    }

    TEST_F(VxlanTtlModeTest, ConfiguredUniformDecapWhenCapabilityQueryFails)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_NOT_SUPPORTED, {}, {}));
        auto created = createTunnels(VxlanTunnelTTLMode::UNIFORM);
        ASSERT_EQ(created.size(), 3u);
        expectDecap(created, 2, SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL);
    }

    TEST_F(VxlanTtlModeTest, ConfiguredUniformDecapFallsBackToPipeWhenUnsupported)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        auto created = createTunnels(VxlanTunnelTTLMode::UNIFORM);
        ASSERT_EQ(created.size(), 3u);
        expectDecap(created, 2, SAI_TUNNEL_TTL_MODE_PIPE_MODEL);
    }

    TEST_F(VxlanTtlModeTest, ConfiguredPipeDecapOnP2mpAndDipTunnels)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        auto created = createTunnels(VxlanTunnelTTLMode::PIPE);
        ASSERT_EQ(created.size(), 3u);
        expectDecap(created, 2, SAI_TUNNEL_TTL_MODE_PIPE_MODEL);
    }

    /*
     * The SAI lists UNIFORM encap but rejects it on create (Spectrum-1 VxLAN). The P2MP tunnel is
     * created again with PIPE 255, and later tunnels go straight to PIPE. Only a PIPE create that
     * succeeds marks UNIFORM unsupported.
     */
    class VxlanTtlUniformRejectedTest : public VxlanTtlModeTest
    {
        protected:
            std::vector<Created> created;
            sai_status_t uniform_status = SAI_STATUS_FAILURE;
            sai_status_t pipe_status = SAI_STATUS_SUCCESS;

            void expectTunnelCreates(int times)
            {
                EXPECT_CALL(mock_sai_tunnel_, create_tunnel_map(_, _, _, _))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(DoAll(SetArgPointee<0>(vxlan_tunnel_map_oid), Return(SAI_STATUS_SUCCESS)));
                EXPECT_CALL(mock_sai_tunnel_, create_tunnel(_, _, _, _))
                    .Times(times)
                    .WillRepeatedly(Invoke([this](sai_object_id_t *tunnel_id, sai_object_id_t,
                                                  uint32_t attr_count, const sai_attribute_t *attr_list) -> sai_status_t {
                        Created c;
                        for (uint32_t i = 0; i < attr_count; i++)
                        {
                            if (attr_list[i].id == SAI_TUNNEL_ATTR_ENCAP_TTL_VAL)
                            {
                                c.attrs[attr_list[i].id] = attr_list[i].value.u8;
                            }
                            else if (attr_list[i].id == SAI_TUNNEL_ATTR_PEER_MODE ||
                                     attr_list[i].id == SAI_TUNNEL_ATTR_ENCAP_TTL_MODE ||
                                     attr_list[i].id == SAI_TUNNEL_ATTR_DECAP_TTL_MODE)
                            {
                                c.attrs[attr_list[i].id] = attr_list[i].value.s32;
                            }
                        }
                        created.push_back(c);
                        if (c.at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE) == SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL)
                        {
                            return uniform_status;
                        }
                        *tunnel_id = vxlan_tunnel_oid;
                        return pipe_status;
                    }));
                EXPECT_CALL(mock_sai_tunnel_, create_tunnel_term_table_entry(_, _, _, _))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(DoAll(SetArgPointee<0>(vxlan_tunnel_term_table_entry_oid), Return(SAI_STATUS_SUCCESS)));
                EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_term_table_entry(_))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(Return(SAI_STATUS_SUCCESS));
                EXPECT_CALL(mock_sai_tunnel_, remove_tunnel(_))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(Return(SAI_STATUS_SUCCESS));
                EXPECT_CALL(mock_sai_tunnel_, remove_tunnel_map(_))
                    .Times(::testing::AnyNumber())
                    .WillRepeatedly(Return(SAI_STATUS_SUCCESS));
            }
    };

    TEST_F(VxlanTtlUniformRejectedTest, FallsBackToPipeAndKeepsPipe)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        EXPECT_TRUE(vxlan_orch->isEncapTtlUniformSupported());
        setSaiFailureStatus(false);

        VxlanTunnel* sip_tunnel = new VxlanTunnel("evpn_sip", IpAddress("10.1.0.1"), IpAddress("0.0.0.0"),
                                                  TNL_CREATION_SRC_EVPN);
        vxlan_orch->addTunnel("evpn_sip", sip_tunnel);
        expectTunnelCreates(3);

        uint8_t mapper_list = 0;
        TUNNELMAP_SET_VLAN(mapper_list);
        TUNNELMAP_SET_VRF(mapper_list);
        EXPECT_TRUE(sip_tunnel->createTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP));
        EXPECT_TRUE(sip_tunnel->isActive());
        EXPECT_EQ(sip_tunnel->getTunnelId(), vxlan_tunnel_oid);
        EXPECT_FALSE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "false");
        std::string error;
        EXPECT_FALSE(getSaiFailureStatus(error)) << error;

        EXPECT_TRUE(sip_tunnel->createDynamicDIPTunnel("20.1.0.1", TUNNEL_USER_IMR));

        ASSERT_EQ(created.size(), 3u);
        EXPECT_EQ(created[0].at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE), SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL);
        EXPECT_EQ(created[1].at(SAI_TUNNEL_ATTR_PEER_MODE), SAI_TUNNEL_PEER_MODE_P2MP);
        EXPECT_EQ(created[2].at(SAI_TUNNEL_ATTR_PEER_MODE), SAI_TUNNEL_PEER_MODE_P2P);
        expectEncapPipe255({created[1], created[2]});
        expectDecap({created[1], created[2]}, 2, SAI_TUNNEL_TTL_MODE_PIPE_MODEL);

        EXPECT_TRUE(sip_tunnel->deleteDynamicDIPTunnel("20.1.0.1", TUNNEL_USER_IMR, true));
        sip_tunnel->deleteTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP);
        vxlan_orch->delTunnel("evpn_sip");
    }

    TEST_F(VxlanTtlUniformRejectedTest, KeepsUniformWhenPipeAlsoFails)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        setSaiFailureStatus(false);

        VxlanTunnel* sip_tunnel = new VxlanTunnel("evpn_sip", IpAddress("10.1.0.1"), IpAddress("0.0.0.0"),
                                                  TNL_CREATION_SRC_EVPN);
        vxlan_orch->addTunnel("evpn_sip", sip_tunnel);
        pipe_status = SAI_STATUS_FAILURE;
        expectTunnelCreates(2);

        uint8_t mapper_list = 0;
        TUNNELMAP_SET_VLAN(mapper_list);
        TUNNELMAP_SET_VRF(mapper_list);
        EXPECT_FALSE(sip_tunnel->createTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP));
        EXPECT_FALSE(sip_tunnel->isActive());
        EXPECT_TRUE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "true");
        ASSERT_EQ(created.size(), 2u);
        EXPECT_EQ(created[0].at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE), SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL);
        EXPECT_EQ(created[1].at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE), SAI_TUNNEL_TTL_MODE_PIPE_MODEL);

        setSaiFailureStatus(false);
        vxlan_orch->delTunnel("evpn_sip");
    }

    /*
     * A UNIFORM create that fails for lack of resources is not a rejection of the mode: no PIPE
     * retry, and UNIFORM stays supported.
     */
    TEST_F(VxlanTtlUniformRejectedTest, KeepsUniformOnResourceFailure)
    {
        sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
            {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
        initSwitchOrch();
        initVxlanOrch();
        VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
        setSaiFailureStatus(false);

        VxlanTunnel* sip_tunnel = new VxlanTunnel("evpn_sip", IpAddress("10.1.0.1"), IpAddress("0.0.0.0"),
                                                  TNL_CREATION_SRC_EVPN);
        vxlan_orch->addTunnel("evpn_sip", sip_tunnel);
        uniform_status = SAI_STATUS_INSUFFICIENT_RESOURCES;
        expectTunnelCreates(1);

        uint8_t mapper_list = 0;
        TUNNELMAP_SET_VLAN(mapper_list);
        TUNNELMAP_SET_VRF(mapper_list);
        EXPECT_FALSE(sip_tunnel->createTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP));
        EXPECT_TRUE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "true");
        ASSERT_EQ(created.size(), 1u);
        EXPECT_EQ(created[0].at(SAI_TUNNEL_ATTR_ENCAP_TTL_MODE), SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL);

        setSaiFailureStatus(false);
        vxlan_orch->delTunnel("evpn_sip");
    }

    /*
     * A warm start replays the tunnels in INIT_VIEW, where a UNIFORM create succeeds whatever the ASIC
     * holds. UNIFORM is used only when a VxLAN tunnel in ASIC_DB already has it. The STATE_DB record is
     * not consulted: warm-reboot (scripts/fast-reboot) deletes SWITCH_CAPABILITY, so it would only cover
     * a swss warm restart (WarmStartIgnoresTheRecord). A cold start trusts the query.
     */
    class VxlanTtlWarmStartTest : public VxlanTtlModeTest
    {
        protected:
            struct AsicTunnel
            {
                const char *type;
                const char *encap_ttl_mode; // nullptr: created without the attribute
            };

            VxlanTunnelOrch* start(const std::vector<AsicTunnel> &asic_tunnels, bool warm,
                                   const char *recorded = nullptr)
            {
                sai_enum_cap_ut::EnumValuesCapabilityOverrideGuard caps(ttlCaps(SAI_STATUS_SUCCESS,
                    {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL},
                    {SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL, SAI_TUNNEL_TTL_MODE_PIPE_MODEL}));
                initSwitchOrch();
                Table capability(m_state_db.get(), "SWITCH_CAPABILITY");
                if (recorded)
                {
                    capability.hset("switch", "VXLAN_ENCAP_TTL_UNIFORM_CAPABLE", recorded);
                }
                else
                {
                    capability.hdel("switch", "VXLAN_ENCAP_TTL_UNIFORM_CAPABLE");
                }
                swss::DBConnector asic_db("ASIC_DB", 0);
                Table tunnels(&asic_db, "ASIC_STATE:SAI_OBJECT_TYPE_TUNNEL");
                std::vector<std::string> keys;
                tunnels.getKeys(keys);
                for (const auto &key : keys)
                {
                    tunnels.del(key);
                }
                for (size_t i = 0; i < asic_tunnels.size(); i++)
                {
                    std::vector<FieldValueTuple> fvs = {{"SAI_TUNNEL_ATTR_TYPE", asic_tunnels[i].type},
                                                        {"SAI_TUNNEL_ATTR_PEER_MODE", "SAI_TUNNEL_PEER_MODE_P2MP"}};
                    if (asic_tunnels[i].encap_ttl_mode)
                    {
                        fvs.emplace_back("SAI_TUNNEL_ATTR_ENCAP_TTL_MODE", asic_tunnels[i].encap_ttl_mode);
                    }
                    tunnels.set("oid:0x2a00000000000" + std::to_string(i + 1), fvs);
                }
                swss::WarmStart::getInstance().m_enabled = warm;
                initVxlanOrch();
                swss::WarmStart::getInstance().m_enabled = false;
                for (size_t i = 0; i < asic_tunnels.size(); i++)
                {
                    tunnels.del("oid:0x2a00000000000" + std::to_string(i + 1));
                }
                return gDirectory.get<VxlanTunnelOrch*>();
            }

            static constexpr const char *VXLAN = "SAI_TUNNEL_TYPE_VXLAN";
            static constexpr const char *UNIFORM = "SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL";
            static constexpr const char *PIPE = "SAI_TUNNEL_TTL_MODE_PIPE_MODEL";
    };

    TEST_F(VxlanTtlWarmStartTest, WarmStartKeepsUniformTunnelInAsicDb)
    {
        VxlanTunnelOrch* vxlan_orch = start({{VXLAN, PIPE}, {VXLAN, UNIFORM}}, true);
        EXPECT_TRUE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "true");
    }

    TEST_F(VxlanTtlWarmStartTest, WarmStartTreatsTunnelWithoutEncapModeAsUniform)
    {
        VxlanTunnelOrch* vxlan_orch = start({{VXLAN, nullptr}}, true);
        EXPECT_TRUE(vxlan_orch->isEncapTtlUniformSupported());
    }

    TEST_F(VxlanTtlWarmStartTest, WarmStartKeepsPipeTunnelsInAsicDb)
    {
        VxlanTunnelOrch* vxlan_orch = start({{VXLAN, PIPE}, {"SAI_TUNNEL_TYPE_IPINIP", UNIFORM}}, true);
        EXPECT_FALSE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "false");
    }

    TEST_F(VxlanTtlWarmStartTest, WarmStartWithoutTunnelsUsesPipe)
    {
        VxlanTunnelOrch* vxlan_orch = start({}, true);
        EXPECT_FALSE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "false");
    }

    TEST_F(VxlanTtlWarmStartTest, WarmStartIgnoresTheRecord)
    {
        VxlanTunnelOrch* vxlan_orch = start({{VXLAN, PIPE}}, true, "true");
        EXPECT_FALSE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "false");
    }

    TEST_F(VxlanTtlWarmStartTest, ColdStartTrustsTheQuery)
    {
        VxlanTunnelOrch* vxlan_orch = start({{VXLAN, PIPE}}, false, "false");
        EXPECT_TRUE(vxlan_orch->isEncapTtlUniformSupported());
        EXPECT_EQ(encapUniformCapable(), "true");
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
            .Times(4)
            .WillRepeatedly(DoAll(
                        Return(SAI_STATUS_FAILURE)
                        ));

        EXPECT_NO_THROW({
                bool result1 = vxlan_orch->createVxlanTunnelMap("vxlan_tunnel_1", TUNNEL_MAP_T_VIRTUAL_ROUTER, 1000, 0x1001, 0x1002, 64);
                EXPECT_TRUE(result1);
                bool result2 = vxlan_orch->removeVxlanTunnelMap("vxlan_tunnel_1", 1000);
                EXPECT_TRUE(result2);
                });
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
