#define private public
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#define private public
#include "routeorch.h"
#undef private
#include "ut_helper.h"
#include "mock_orchagent_main.h"
#include "mock_sai_api.h"
#include "mock_orch_test.h"
#include "mock_table.h"
#include "subscriberstatetable.h"

EXTERN_MOCK_FNS

extern std::string gMySwitchType;
extern std::string gMyHostName;
extern std::string gMyAsicName;
extern bool gMultiAsicVoq;

namespace neighorch_test
{
    DEFINE_SAI_API_MOCK(neighbor);
    DEFINE_SAI_GENERIC_API_OBJECT_BULK_MOCK(next_hop, next_hop);
    using namespace std;
    using namespace mock_orch_test;
    using ::testing::DoAll;
    using ::testing::Return;
    using ::testing::SetArgPointee;
    using ::testing::Throw;

    static const string TEST_IP = "10.10.10.10";
    static const string VRF_3000 = "Vrf3000";
    static const NeighborEntry VLAN1000_NEIGH = NeighborEntry(TEST_IP, VLAN_1000);
    static const NeighborEntry VLAN2000_NEIGH = NeighborEntry(TEST_IP, VLAN_2000);
    static const NeighborEntry VLAN3000_NEIGH = NeighborEntry(TEST_IP, VLAN_3000);
    static const NeighborEntry VLAN4000_NEIGH = NeighborEntry(TEST_IP, VLAN_4000);

    struct VoqGlobalsGuard
    {
        string switch_type = gMySwitchType;
        string host_name = gMyHostName;
        string asic_name = gMyAsicName;
        bool multi_asic_voq = gMultiAsicVoq;

        ~VoqGlobalsGuard()
        {
            gMySwitchType = switch_type;
            gMyHostName = host_name;
            gMyAsicName = asic_name;
            gMultiAsicVoq = multi_asic_voq;
        }
    };

    struct PortListGuard
    {
        string alias;
        bool port_exists;
        Port port;

        explicit PortListGuard(const string &alias) : alias(alias)
        {
            auto port_it = gPortsOrch->m_portList.find(alias);
            port_exists = (port_it != gPortsOrch->m_portList.end());
            if (port_exists)
            {
                port = port_it->second;
            }
        }

        ~PortListGuard()
        {
            if (port_exists)
            {
                gPortsOrch->m_portList[alias] = port;
            }
            else
            {
                gPortsOrch->m_portList.erase(alias);
            }
        }
    };

    class NeighOrchTest : public MockOrchTest
    {
    protected:
        void SetAndAssertMuxState(std::string interface, std::string state)
        {
            MuxCable *muxCable = m_MuxOrch->getMuxCable(interface);
            muxCable->setState(state);
            EXPECT_EQ(state, muxCable->getState());
        }

        void LearnNeighbor(std::string vlan, std::string ip, std::string mac)
        {
            Table neigh_table = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
            string key = vlan + neigh_table.getTableNameSeparator() + ip;
            neigh_table.set(key, { { "neigh", mac }, { "family", "IPv4" } });
            gNeighOrch->addExistingData(&neigh_table);
            static_cast<Orch *>(gNeighOrch)->doTask();
            neigh_table.del(key);
        }

        void DeleteNeighbor(std::string vlan, std::string ip)
        {
            auto consumer = dynamic_cast<Consumer *>(gNeighOrch->getExecutor(APP_NEIGH_TABLE_NAME));
            ASSERT_NE(consumer, nullptr);
            string key = vlan + consumer->getConsumerTable()->getTableNameSeparator() + ip;
            consumer->addToSync({ key, DEL_COMMAND, {} });
            static_cast<Orch *>(gNeighOrch)->doTask(*consumer);
        }

        bool HasNeighResolveKey(std::string vlan, std::string ip)
        {
            Table resolve_table = Table(m_app_db.get(), APP_NEIGH_RESOLVE_TABLE_NAME);
            std::vector<FieldValueTuple> fvs;
            return resolve_table.get(vlan + resolve_table.getTableNameSeparator() + ip, fvs);
        }

        /*
         * Give the VRF of VLAN_3000 and VLAN_4000 an L3 VNI and add or remove a host
         * route over a tunnel for ip there, as RouteOrch reports it.
         */
        void SetVrf3000HostRoute(const string &ip, bool present = true)
        {
            VRFOrch *vrf_orch = gDirectory.get<VRFOrch*>();
            vrf_orch->vrf_vni_map_table_[VRF_3000] = 5000;
            gNeighOrch->updateTunnelHostRoute(vrf_orch->getVRFid(VRF_3000), IpAddress(ip), present);
        }

        FdbEntry VlanFdbEntry(const string &vlan, const string &mac)
        {
            Port vlan_port;
            gPortsOrch->getPort(vlan, vlan_port);

            FdbEntry fdb_entry;
            fdb_entry.mac = MacAddress(mac);
            fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
            fdb_entry.port_name = ETHERNET0;
            return fdb_entry;
        }

        FdbEntry Vlan1000FdbEntry(const string &mac)
        {
            Port vlan_port;
            gPortsOrch->getPort(VLAN_1000, vlan_port);

            FdbEntry fdb_entry;
            fdb_entry.mac = MacAddress(mac);
            fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
            fdb_entry.port_name = ETHERNET0;
            return fdb_entry;
        }

        void SendFdbEvent(sai_fdb_event_t type, const string &mac, const string &port_alias)
        {
            Port vlan_port;
            ASSERT_TRUE(gPortsOrch->getPort(VLAN_1000, vlan_port));
            Port port;
            ASSERT_TRUE(gPortsOrch->getPort(port_alias, port));
            ASSERT_NE(port.m_bridge_port_id, SAI_NULL_OBJECT_ID);

            sai_fdb_entry_t entry = {};
            entry.switch_id = gSwitchId;
            memcpy(entry.mac_address, MacAddress(mac).getMac(), sizeof(sai_mac_t));
            entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
            gFdbOrch->update(type, &entry, port.m_bridge_port_id, SAI_FDB_ENTRY_TYPE_DYNAMIC);
        }

        std::unique_ptr<Consumer> CreateVoqSystemNeighConsumer()
        {
            return std::unique_ptr<Consumer>(new Consumer(
                new swss::SubscriberStateTable(
                    m_chassis_app_db.get(),
                    CHASSIS_APP_SYSTEM_NEIGH_TABLE_NAME,
                    swss::TableConsumable::DEFAULT_POP_BATCH_SIZE,
                    0),
                gNeighOrch,
                CHASSIS_APP_SYSTEM_NEIGH_TABLE_NAME));
        }

        void AddVoqSystemNeighTask(Consumer &consumer, const string &alias)
        {
            string key = alias + consumer.getConsumerTable()->getTableNameSeparator() + TEST_IP;
            consumer.addToSync({ key, SET_COMMAND, { { "encap_index", "1" }, { "neigh", MAC1 } } });
        }

        void SetVoqInbandPortReady()
        {
            string inband_alias = "Vlan4094";
            Port inband_port;
            inband_port.m_alias = inband_alias;
            inband_port.m_type = Port::VLAN;
            gPortsOrch->m_portList[inband_alias] = inband_port;
            gPortsOrch->m_inbandPortName = inband_alias;
        }

        void AddRemoteSystemPort(const string &alias)
        {
            Port remote_system_port;
            remote_system_port.m_alias = alias;
            remote_system_port.m_type = Port::SYSTEM;
            remote_system_port.m_rif_id = SAI_NULL_OBJECT_ID;
            remote_system_port.m_system_port_info.alias = alias;
            remote_system_port.m_system_port_info.type = SAI_SYSTEM_PORT_TYPE_REMOTE;
            gPortsOrch->m_portList[alias] = remote_system_port;
        }

        void ApplyInitialConfigs()
        {
            Table port_table = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
            Table vlan_table = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
            Table vlan_member_table = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);
            Table neigh_table = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
            Table intf_table = Table(m_app_db.get(), APP_INTF_TABLE_NAME);
            Table fdb_table = Table(m_app_db.get(), APP_FDB_TABLE_NAME);
            Table vrf_table = Table(m_app_db.get(), APP_VRF_TABLE_NAME);

            auto ports = ut_helper::getInitialSaiPorts();
            port_table.set(ETHERNET0, ports[ETHERNET0]);
            port_table.set(ETHERNET4, ports[ETHERNET4]);
            port_table.set(ETHERNET8, ports[ETHERNET8]);
            port_table.set("PortConfigDone", { { "count", to_string(1) } });
            port_table.set("PortInitDone", { {} });

            vrf_table.set(VRF_3000, { {"NULL", "NULL"} });

            vlan_table.set(VLAN_1000, { { "admin_status", "up" },
                                        { "mtu", "9100" },
                                        { "mac", "00:aa:bb:cc:dd:ee" } });
            vlan_table.set(VLAN_2000, { { "admin_status", "up" },
                                        { "mtu", "9100" },
                                        { "mac", "aa:11:bb:22:cc:33" } });
            vlan_table.set(VLAN_3000, { { "admin_status", "up" },
                                        { "mtu", "9100" },
                                        { "mac", "99:ff:88:ee:77:dd" } });
            vlan_table.set(VLAN_4000, { { "admin_status", "up" },
                                        { "mtu", "9100" },
                                        { "mac", "99:ff:88:ee:77:dd" } });
            vlan_member_table.set(
                VLAN_1000 + vlan_member_table.getTableNameSeparator() + ETHERNET0,
                { { "tagging_mode", "untagged" } });

            vlan_member_table.set(
                VLAN_2000 + vlan_member_table.getTableNameSeparator() + ETHERNET4,
                { { "tagging_mode", "untagged" } });

            vlan_member_table.set(
                VLAN_3000 + vlan_member_table.getTableNameSeparator() + ETHERNET8,
                { { "tagging_mode", "untagged" } });

            vlan_member_table.set(
                VLAN_4000 + vlan_member_table.getTableNameSeparator() + ETHERNET12,
                { { "tagging_mode", "untagged" } });

            intf_table.set(VLAN_1000, { { "grat_arp", "enabled" },
                                        { "proxy_arp", "enabled" },
                                        { "mac_addr", "00:00:00:00:00:00" } });

            intf_table.set(VLAN_2000, { { "grat_arp", "enabled" },
                                        { "proxy_arp", "enabled" },
                                        { "mac_addr", "00:00:00:00:00:00" } });

            intf_table.set(VLAN_3000, { { "grat_arp", "enabled" },
                                        { "proxy_arp", "enabled" },
                                        { "vrf_name", VRF_3000 },
                                        { "mac_addr", "00:00:00:00:00:00" } });

            intf_table.set(VLAN_4000, { { "grat_arp", "enabled" },
                                        { "proxy_arp", "enabled" },
                                        { "vrf_name", VRF_3000 },
                                        { "mac_addr", "00:00:00:00:00:00" } });

            intf_table.set(
                VLAN_1000 + neigh_table.getTableNameSeparator() + "192.168.0.1/24", {
                                                                                        { "scope", "global" },
                                                                                        { "family", "IPv4" },
                                                                                    });

            intf_table.set(
                VLAN_2000 + neigh_table.getTableNameSeparator() + "192.168.2.1/24", {
                                                                                        { "scope", "global" },
                                                                                        { "family", "IPv4" },
                                                                                    });
            intf_table.set(
                VLAN_3000 + neigh_table.getTableNameSeparator() + "192.168.3.1/24", {
                                                                                        { "scope", "global" },
                                                                                        { "family", "IPv4" },
                                                                                    });

            intf_table.set(
                VLAN_4000 + neigh_table.getTableNameSeparator() + "192.168.3.1/24", {
                                                                                        { "scope", "global" },
                                                                                        { "family", "IPv4" },
                                                                                    });

            gPortsOrch->addExistingData(&port_table);
            gPortsOrch->addExistingData(&vlan_table);
            gPortsOrch->addExistingData(&vlan_member_table);
            static_cast<Orch *>(gPortsOrch)->doTask();

            gVrfOrch->addExistingData(&vrf_table);
            static_cast<Orch *>(gVrfOrch)->doTask();

            gIntfsOrch->addExistingData(&intf_table);
            static_cast<Orch *>(gIntfsOrch)->doTask();

            fdb_table.set(
                VLAN_1000 + fdb_table.getTableNameSeparator() + MAC1,
                { { "type", "dynamic" },
                  { "port", ETHERNET0 } });

            fdb_table.set(
                VLAN_2000 + fdb_table.getTableNameSeparator() + MAC2,
                { { "type", "dynamic" },
                  { "port", ETHERNET4 } });

            fdb_table.set(
                VLAN_1000 + fdb_table.getTableNameSeparator() + MAC3,
                { { "type", "dynamic" },
                  { "port", ETHERNET0 } });

            fdb_table.set(
                VLAN_3000 + fdb_table.getTableNameSeparator() + MAC4,
                { { "type", "dynamic" },
                  { "port", ETHERNET8 } });

            fdb_table.set(
                VLAN_4000 + fdb_table.getTableNameSeparator() + MAC5,
                { { "type", "dynamic" },
                  { "port", ETHERNET12 } });

            gFdbOrch->addExistingData(&fdb_table);
            static_cast<Orch *>(gFdbOrch)->doTask();
        }

        void PostSetUp() override
        {
            INIT_SAI_API_MOCK(neighbor);
            INIT_SAI_API_MOCK(next_hop);
            MockSaiApis();
        }

        void PreTearDown() override
        {
            RestoreSaiApis();
            DEINIT_SAI_API_MOCK(next_hop);
        }
    };

    TEST_F(NeighOrchTest, SystemNeighFromDifferentAsicOnSameHost)
    {
        VoqGlobalsGuard guard;
        gMySwitchType = "voq";
        gMyHostName = "Linecard1";
        gMyAsicName = "Asic0";
        gMultiAsicVoq = true;
        SetVoqInbandPortReady();

        auto consumer = CreateVoqSystemNeighConsumer();
        string remote_asic_alias = gMyHostName + "|Asic1|Ethernet999";
        PortListGuard port_guard(remote_asic_alias);
        AddRemoteSystemPort(remote_asic_alias);
        AddVoqSystemNeighTask(*consumer, remote_asic_alias);

        gNeighOrch->doVoqSystemNeighTask(*consumer);

        ASSERT_EQ(consumer->m_toSync.size(), 1u);
        EXPECT_EQ(kfvKey(consumer->m_toSync.begin()->second),
                  remote_asic_alias + consumer->getConsumerTable()->getTableNameSeparator() + TEST_IP);
    }

    TEST_F(NeighOrchTest, SystemNeighFromSameAsicOnSameHost)
    {
        VoqGlobalsGuard guard;
        gMySwitchType = "voq";
        gMyHostName = "Linecard1";
        gMyAsicName = "Asic0";
        gMultiAsicVoq = true;
        SetVoqInbandPortReady();

        auto consumer = CreateVoqSystemNeighConsumer();
        string local_asic_alias = gMyHostName + "|asic0|Ethernet999";
        AddVoqSystemNeighTask(*consumer, local_asic_alias);

        gNeighOrch->doVoqSystemNeighTask(*consumer);

        ASSERT_TRUE(consumer->m_toSync.empty());
    }

    TEST_F(NeighOrchTest, MultiVlanDuplicateNeighbor)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);

        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry);
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_2000, TEST_IP, MAC2);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 0);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN2000_NEIGH), 1);

        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry);
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC3);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN2000_NEIGH), 0);
    }

    TEST_F(NeighOrchTest, MultiVlanUnableToRemoveNeighbor)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);
        NextHopKey nexthop = { TEST_IP, VLAN_1000 };
        gNeighOrch->m_syncdNextHops[nexthop].ref_count = 1;

        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry).Times(0);
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(0);
        LearnNeighbor(VLAN_2000, TEST_IP, MAC2);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN2000_NEIGH), 0);
    }

    TEST_F(NeighOrchTest, MultiVlanDifferentVrfDuplicateNeighbor)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);

        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry).Times(0);
        LearnNeighbor(VLAN_3000, TEST_IP, MAC4);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN3000_NEIGH), 1);
    }

    TEST_F(NeighOrchTest, MultiVlanSameVrfDuplicateNeighbor)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_3000, TEST_IP, MAC4);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN3000_NEIGH), 1);

        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry);
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_4000, TEST_IP, MAC5);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN3000_NEIGH), 0);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN4000_NEIGH), 1);
    }

    TEST_F(NeighOrchTest, MultiVlanDuplicateNeighborMissingExistingVlanPort)
    {
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(0);
        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry).Times(0);
        gPortsOrch->m_portList.erase(VLAN_1000);
        LearnNeighbor(VLAN_2000, TEST_IP, MAC2);
    }

    TEST_F(NeighOrchTest, MultiVlanDuplicateNeighborMissingNewVlanPort)
    {
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(0);
        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry).Times(0);
        gPortsOrch->m_portList.erase(VLAN_2000);
        LearnNeighbor(VLAN_2000, TEST_IP, MAC2);
    }

    TEST_F(NeighOrchTest, SkipHostInterfaceUsb0)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(0);
        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry).Times(0);
        LearnNeighbor("usb0", TEST_IP, MAC1);
        /* Literal "usb0" can overload-resolve to NextHopKey(str, bool overlay) vs (str, str). */
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(NeighborEntry(TEST_IP, std::string("usb0"))), 0);
    }

    /* --- IPinIP tunnel NextHopKey tests --- */

    TEST(NextHopKeyTunnelTest, TunnelNextHopKeyConstructor)
    {
        IpAddress ip("10.1.0.32");
        NextHopKey nh(ip, string("MuxTunnel0"), true /*tunnel_nh*/, 0 /*tag*/);

        EXPECT_TRUE(nh.isTunnelNextHop());
        EXPECT_EQ(nh.ip_address, ip);
        EXPECT_EQ(nh.tunnel_name, "MuxTunnel0");
        EXPECT_EQ(nh.alias, "");
        EXPECT_EQ(nh.vni, 0u);
        EXPECT_FALSE(nh.isSrv6NextHop());
        EXPECT_FALSE(nh.isMplsNextHop());
    }

    TEST(NextHopKeyTunnelTest, TunnelNextHopKeyToStringRoundtrip)
    {
        IpAddress ip("192.168.1.1");
        NextHopKey original(ip, string("IPINIP_TUNNEL"), true /*tunnel_nh*/, 0 /*tag*/);

        string str = original.to_string();
        EXPECT_EQ(str, "tunnel:IPINIP_TUNNEL@192.168.1.1");

        NextHopKey parsed(str);
        EXPECT_TRUE(parsed.isTunnelNextHop());
        EXPECT_EQ(parsed.tunnel_name, "IPINIP_TUNNEL");
        EXPECT_EQ(parsed.ip_address, ip);
        EXPECT_EQ(original, parsed);
    }

    TEST(NextHopKeyTunnelTest, TunnelNextHopKeyComparison)
    {
        NextHopKey nh_a(IpAddress("10.0.0.1"), string("TunA"), true, 0);
        NextHopKey nh_b(IpAddress("10.0.0.1"), string("TunB"), true, 0);
        NextHopKey nh_same(IpAddress("10.0.0.1"), string("TunA"), true, 0);

        EXPECT_EQ(nh_a, nh_same);
        EXPECT_NE(nh_a, nh_b);

        NextHopKey regular_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        EXPECT_NE(nh_a, regular_nh);
    }

    TEST(NextHopKeyTunnelTest, TunnelNextHopKeyInvalidParseFails)
    {
        EXPECT_THROW(NextHopKey("tunnel:@10.0.0.1@extra"), std::invalid_argument);
        EXPECT_THROW(NextHopKey("tunnel:OnlyName"), std::invalid_argument);
    }

    // Multiple producers can register the same tunnel NH key; the entry
    // must survive until the last registrant unregisters.
    TEST_F(NeighOrchTest, IpinipTunnelNextHopMultiProducerRegistration)
    {
        IpAddress ip("10.2.0.1");
        NextHopKey nh(ip, string("MuxTunnel0"), true /*tunnel_nh*/, 0 /*tag*/);
        const sai_object_id_t tunnel_id = 0x5000;
        const sai_object_id_t oid = 0x1001;
        sai_object_id_t nh_id;

        // First producer registers the key: SAI object created.
        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(oid), Return(SAI_STATUS_SUCCESS)));
        EXPECT_EQ(gNeighOrch->addIpinipTunnelNextHop(nh, tunnel_id, nh_id), TunnelNhOpStatus::CREATED);
        EXPECT_EQ(nh_id, oid);
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 1);
        EXPECT_EQ(gNeighOrch->m_syncdNextHops[nh].next_hop_id, oid);
        EXPECT_EQ(gNeighOrch->m_ipinipTunnelNextHopRegRefs[nh], 1u);

        // Second producer registers the same key: reused, no SAI call.
        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop).Times(0);
        EXPECT_EQ(gNeighOrch->addIpinipTunnelNextHop(nh, tunnel_id, nh_id), TunnelNhOpStatus::REUSED);
        EXPECT_EQ(nh_id, oid);
        EXPECT_EQ(gNeighOrch->m_ipinipTunnelNextHopRegRefs[nh], 2u);

        // First producer tears down: entry must survive, no SAI call.
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop).Times(0);
        EXPECT_EQ(gNeighOrch->removeIpinipTunnelNextHop(nh), TunnelNhOpStatus::OTHER_REGISTRANTS_REMAIN);
        EXPECT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 1);
        EXPECT_EQ(gNeighOrch->m_ipinipTunnelNextHopRegRefs[nh], 1u);

        // Last producer tears down: SAI object deleted, entry erased.
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        EXPECT_EQ(gNeighOrch->removeIpinipTunnelNextHop(nh), TunnelNhOpStatus::REMOVED);
        EXPECT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 0);
        EXPECT_EQ(gNeighOrch->m_ipinipTunnelNextHopRegRefs.count(nh), 0);

        // Removing an already-gone key is idempotent and touches no SAI object.
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop).Times(0);
        EXPECT_EQ(gNeighOrch->removeIpinipTunnelNextHop(nh), TunnelNhOpStatus::REMOVED);
    }

    // create_next_hop() failing on first registration must leave nothing
    // registered, so the caller's normal retry path can safely call again.
    TEST_F(NeighOrchTest, IpinipTunnelNextHopCreateFailureIsRetryable)
    {
        IpAddress ip("10.2.0.2");
        NextHopKey nh(ip, string("MuxTunnel0"), true /*tunnel_nh*/, 0 /*tag*/);
        const sai_object_id_t tunnel_id = 0x5000;
        const sai_object_id_t oid = 0x1002;
        sai_object_id_t nh_id;

        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_FAILURE));
        EXPECT_EQ(gNeighOrch->addIpinipTunnelNextHop(nh, tunnel_id, nh_id), TunnelNhOpStatus::SAI_FAILED);
        EXPECT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 0);
        EXPECT_EQ(gNeighOrch->m_ipinipTunnelNextHopRegRefs.count(nh), 0);

        // Retry succeeds.
        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(oid), Return(SAI_STATUS_SUCCESS)));
        EXPECT_EQ(gNeighOrch->addIpinipTunnelNextHop(nh, tunnel_id, nh_id), TunnelNhOpStatus::CREATED);
        EXPECT_EQ(nh_id, oid);

        // Cleanup.
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        EXPECT_EQ(gNeighOrch->removeIpinipTunnelNextHop(nh), TunnelNhOpStatus::REMOVED);
    }

    TEST_F(NeighOrchTest, ProcessFDBAdd_EnableNeighbor)
    {
        // Setup: Learn a neighbor first
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);

        // Disable the neighbor to simulate it being disabled
        EXPECT_TRUE(gNeighOrch->disableNeighbor(VLAN1000_NEIGH));
        EXPECT_FALSE(gNeighOrch->isHwConfigured(VLAN1000_NEIGH));

        // Create FDB entry to trigger processFDBAdd
        Port vlan_port;
        ASSERT_TRUE(gPortsOrch->getPort(VLAN_1000, vlan_port));

        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress(MAC1);
        fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
        fdb_entry.port_name = ETHERNET0;

        // Test processFDBAdd - should re-enable the neighbor
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        gNeighOrch->processFDBAdd(fdb_entry);

        // Verify neighbor is enabled
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN1000_NEIGH));
    }

    TEST_F(NeighOrchTest, ProcessFDBAdd_InvalidVlanId)
    {
        // Setup: Learn a neighbor first
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);

        // Create FDB entry with invalid VLAN ID
        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress(MAC1);
        fdb_entry.bv_id = 0x999999; // Invalid VLAN ID
        fdb_entry.port_name = ETHERNET0;

        // Test processFDBAdd with invalid VLAN - should not crash or affect neighbors
        gNeighOrch->processFDBAdd(fdb_entry);

        // Verify neighbor state unchanged
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN1000_NEIGH));
    }

    /* A host route over a tunnel takes the neighbor out of the SAI; its removal puts it back. */
    TEST_F(NeighOrchTest, TunnelHostRoute_DisablesAndRestoresNeighbor)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_3000, TEST_IP, MAC4);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH));
        testing::Mock::VerifyAndClearExpectations(mock_sai_neighbor_api);

        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry);
        SetVrf3000HostRoute(TEST_IP);
        EXPECT_FALSE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH));
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN3000_NEIGH), 1);
        EXPECT_EQ(gNeighOrch->m_tunnelMacNeighbors.count(VLAN3000_NEIGH), 1);
        testing::Mock::VerifyAndClearExpectations(mock_sai_neighbor_api);

        /* a repeated report changes nothing */
        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry).Times(0);
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(0);
        SetVrf3000HostRoute(TEST_IP);
        testing::Mock::VerifyAndClearExpectations(mock_sai_neighbor_api);

        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        SetVrf3000HostRoute(TEST_IP, false);
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH));
        EXPECT_TRUE(gNeighOrch->m_tunnelMacNeighbors.empty());
    }

    /* A withdrawn remote MAC re-resolves only the neighbors programmed on it. */
    TEST_F(NeighOrchTest, ProcessFDBRemoteDelete_ResolvesProgrammedNeighbor)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        auto before = testing_db::getProducerSetCount(APP_NEIGH_RESOLVE_TABLE_NAME);

        gNeighOrch->processFDBRemoteDelete(Vlan1000FdbEntry(MAC3));
        EXPECT_EQ(testing_db::getProducerSetCount(APP_NEIGH_RESOLVE_TABLE_NAME), before);

        gNeighOrch->processFDBRemoteDelete(Vlan1000FdbEntry(MAC1));
        EXPECT_EQ(testing_db::getProducerSetCount(APP_NEIGH_RESOLVE_TABLE_NAME), before + 1);
        EXPECT_EQ(gNeighOrch->m_neighborToRefresh.count(VLAN1000_NEIGH), 1);
    }

    TEST_F(NeighOrchTest, ProcessFDBResolve_TriggerArpResolution)
    {
        // Setup: Learn a neighbor first
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);

        // Create FDB entry to trigger processFDBResolve
        Port vlan_port;
        ASSERT_TRUE(gPortsOrch->getPort(VLAN_1000, vlan_port));

        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress(MAC1);
        fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
        fdb_entry.port_name = ETHERNET0;

        // Test processFDBResolve - should trigger ARP resolution
        gNeighOrch->processFDBResolve(fdb_entry);

        // Verify neighbor entry is still present (ARP resolve doesn't remove it)
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);
    }

    TEST_F(NeighOrchTest, ProcessFDBResolve_ClearedWhenNeighborReported)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        testing_db::resetOperationCounters();

        gNeighOrch->processFDBResolve(Vlan1000FdbEntry(MAC1));
        EXPECT_TRUE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_EQ(testing_db::getProducerSetCount(APP_NEIGH_RESOLVE_TABLE_NAME), 1u);

        // The kernel reports the neighbor with the same MAC once it is refreshed
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(0);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        EXPECT_FALSE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_EQ(testing_db::getProducerDelCount(APP_NEIGH_RESOLVE_TABLE_NAME), 1u);
        EXPECT_TRUE(gNeighOrch->m_neighborToRefresh.empty());
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN1000_NEIGH));

        // Later updates for the neighbor do not touch the resolve table
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        EXPECT_EQ(testing_db::getProducerDelCount(APP_NEIGH_RESOLVE_TABLE_NAME), 1u);
    }

    TEST_F(NeighOrchTest, ProcessFDBResolve_ClearedWhenNeighborMacChanges)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        gNeighOrch->processFDBResolve(Vlan1000FdbEntry(MAC1));
        EXPECT_TRUE(HasNeighResolveKey(VLAN_1000, TEST_IP));

        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(::testing::AnyNumber());
        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry).Times(::testing::AnyNumber());
        LearnNeighbor(VLAN_1000, TEST_IP, MAC3);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors[VLAN1000_NEIGH].mac, MacAddress(MAC3));

        EXPECT_FALSE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_TRUE(gNeighOrch->m_neighborToRefresh.empty());
    }

    TEST_F(NeighOrchTest, ProcessFDBResolve_ClearedWhenNeighborRemoved)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        gNeighOrch->processFDBResolve(Vlan1000FdbEntry(MAC1));
        EXPECT_TRUE(HasNeighResolveKey(VLAN_1000, TEST_IP));

        // The refresh failed and the kernel deleted the neighbor
        EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entry);
        DeleteNeighbor(VLAN_1000, TEST_IP);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 0);

        EXPECT_FALSE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_TRUE(gNeighOrch->m_neighborToRefresh.empty());
    }

    TEST_F(NeighOrchTest, ProcessFDBResolve_DisableKeepsRefreshPending)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        gNeighOrch->processFDBResolve(Vlan1000FdbEntry(MAC1));
        EXPECT_TRUE(gNeighOrch->disableNeighbor(VLAN1000_NEIGH));

        EXPECT_TRUE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_EQ(gNeighOrch->m_neighborToRefresh.count(VLAN1000_NEIGH), 1u);
    }

    TEST_F(NeighOrchTest, ProcessFDBResolve_KeepsPendingNextHopResolve)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        // A route asked for the same neighbor; that request owns the shared key
        gNeighOrch->m_neighborToResolve.insert(VLAN1000_NEIGH);
        gNeighOrch->processFDBResolve(Vlan1000FdbEntry(MAC1));
        testing_db::resetOperationCounters();

        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);

        EXPECT_TRUE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_EQ(testing_db::getProducerDelCount(APP_NEIGH_RESOLVE_TABLE_NAME), 0u);
        EXPECT_TRUE(gNeighOrch->m_neighborToRefresh.empty());
        gNeighOrch->m_neighborToResolve.erase(VLAN1000_NEIGH);
    }

    TEST_F(NeighOrchTest, FdbAgeOutThenRelearnResolvesOnceAndClears)
    {
        const string HOST_MAC = "62:f9:65:10:2f:0a";

        // FdbOrch drops a learn on a port that is oper down
        Port eth0;
        ASSERT_TRUE(gPortsOrch->getPort(ETHERNET0, eth0));
        eth0.m_oper_status = SAI_PORT_OPER_STATUS_UP;
        gPortsOrch->setPort(ETHERNET0, eth0);

        SendFdbEvent(SAI_FDB_EVENT_LEARNED, HOST_MAC, ETHERNET0);
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, HOST_MAC);
        testing_db::resetOperationCounters();

        // A station move reported as an age-out of the old entry plus a new learn
        SendFdbEvent(SAI_FDB_EVENT_AGED, HOST_MAC, ETHERNET0);
        SendFdbEvent(SAI_FDB_EVENT_LEARNED, HOST_MAC, ETHERNET0);

        EXPECT_EQ(testing_db::getProducerSetCount(APP_NEIGH_RESOLVE_TABLE_NAME), 1u);
        EXPECT_TRUE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN1000_NEIGH));

        LearnNeighbor(VLAN_1000, TEST_IP, HOST_MAC);

        EXPECT_FALSE(HasNeighResolveKey(VLAN_1000, TEST_IP));
        EXPECT_EQ(testing_db::getProducerSetCount(APP_NEIGH_RESOLVE_TABLE_NAME), 1u);
        EXPECT_TRUE(gNeighOrch->m_neighborToRefresh.empty());
    }

    TEST_F(NeighOrchTest, ProcessFDBResolve_InvalidVlanId)
    {
        // Setup: Learn a neighbor first
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);

        // Create FDB entry with invalid VLAN ID
        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress(MAC1);
        fdb_entry.bv_id = 0x888888; // Invalid VLAN ID
        fdb_entry.port_name = ETHERNET0;

        // Test processFDBResolve with invalid VLAN - should not crash
        gNeighOrch->processFDBResolve(fdb_entry);

        // Verify neighbor state unchanged
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN1000_NEIGH));
    }

    TEST_F(NeighOrchTest, ProcessFDBFunctions_MultipleNeighborsOnSameVlan)
    {
        const string TEST_IP2 = "10.10.10.11";
        const NeighborEntry VLAN3000_NEIGH2 = NeighborEntry(TEST_IP2, VLAN_3000);

        // Setup: Learn two neighbors on the same VLAN
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry).Times(2);
        LearnNeighbor(VLAN_3000, TEST_IP, MAC1);
        LearnNeighbor(VLAN_3000, TEST_IP2, MAC3);

        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN3000_NEIGH), 1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN3000_NEIGH2), 1);

        // Create FDB entry for first neighbor's MAC
        Port vlan_port;
        ASSERT_TRUE(gPortsOrch->getPort(VLAN_3000, vlan_port));

        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress(MAC1);
        fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
        fdb_entry.port_name = ETHERNET0;

        // A host route over a tunnel for TEST_IP takes only the first out
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH));
        SetVrf3000HostRoute(TEST_IP);

        // Verify only first neighbor is disabled, second remains enabled
        EXPECT_FALSE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH));
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH2));
    }

    TEST_F(NeighOrchTest, ProcessFDBFunctions_DifferentVlansSameMac)
    {
        // Setup: Learn neighbors on different VLANs with different MACs
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_3000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN3000_NEIGH), 1);

        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_2000, TEST_IP, MAC2); // Different MAC, different VLAN
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN2000_NEIGH), 1);

        // Create FDB entry for VLAN_3000
        Port vlan_port;
        ASSERT_TRUE(gPortsOrch->getPort(VLAN_3000, vlan_port));

        FdbEntry fdb_entry;
        fdb_entry.mac = MacAddress(MAC1);
        fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
        fdb_entry.port_name = ETHERNET0;

        // A host route over a tunnel for TEST_IP in VLAN_3000's VRF takes only that neighbor out
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH));
        SetVrf3000HostRoute(TEST_IP);

        // Verify only VLAN_3000 neighbor is disabled, VLAN_2000 remains enabled
        EXPECT_FALSE(gNeighOrch->isHwConfigured(VLAN3000_NEIGH));
        EXPECT_TRUE(gNeighOrch->isHwConfigured(VLAN2000_NEIGH));
    }

    // On-demand next-hop gate (HLD section 6.1). isDelayedNextHopCreation() returns the
    // boot-time flag stored at construction. The flag is read once from CONFIG_DB
    // in orchagent main; here we set the stored copy directly to check the accessor.
    TEST_F(NeighOrchTest, NexthopOnDemandGateAccessor)
    {
        gNeighOrch->m_delayedNextHopCreation = false;
        ASSERT_FALSE(gNeighOrch->isDelayedNextHopCreation());

        gNeighOrch->m_delayedNextHopCreation = true;
        ASSERT_TRUE(gNeighOrch->isDelayedNextHopCreation());

        // Leave the gate off for the other tests in this suite.
        gNeighOrch->m_delayedNextHopCreation = false;
    }

    // The four read APIs that replaced hasNextHop() (HLD section 6.5). For a resolved
    // neighbor whose own next hop exists, all four report it is present; for an
    // unknown key, all four report it is absent.
    TEST_F(NeighOrchTest, NextHopClassApisForResolvedNeighbor)
    {
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);

        NextHopKey nh = { TEST_IP, VLAN_1000 };
        // Gate off: the neighbor's own next hop was created eagerly.
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 1);

        EXPECT_TRUE(gNeighOrch->hasSyncdNextHop(nh));
        EXPECT_TRUE(gNeighOrch->ensureNextHop(nh));
        EXPECT_TRUE(gNeighOrch->ensureLocalNextHop(nh));
        EXPECT_TRUE(gNeighOrch->isNeighborResolved(nh));

        NextHopKey absent = { "10.10.10.99", VLAN_1000 };
        EXPECT_FALSE(gNeighOrch->hasSyncdNextHop(absent));
        EXPECT_FALSE(gNeighOrch->ensureNextHop(absent));
        EXPECT_FALSE(gNeighOrch->ensureLocalNextHop(absent));
        EXPECT_FALSE(gNeighOrch->isNeighborResolved(absent));
    }

    // Gate-off contract: ensureNextHop()/ensureLocalNextHop() are pure existence
    // checks and must never create a next hop. This guards Stage 2 (which adds
    // creation) from changing the legacy gate-off behavior.
    TEST_F(NeighOrchTest, EnsureNextHopGateOffDoesNotCreate)
    {
        gNeighOrch->m_delayedNextHopCreation = false;

        NextHopKey absent = { "10.10.10.98", VLAN_1000 };
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(absent), 0);

        EXPECT_FALSE(gNeighOrch->ensureNextHop(absent));
        EXPECT_FALSE(gNeighOrch->ensureLocalNextHop(absent));

        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(absent), 0);
    }

    // Stage 2 core (HLD section 6.3). Gate on: a resolved non-prefix neighbor's own
    // next hop is deferred at resolution time and created the first time a
    // caller references it; a second reference does not create another.
    TEST_F(NeighOrchTest, OnDemandNextHopDeferredThenCreatedOnFirstUse)
    {
        gNeighOrch->m_delayedNextHopCreation = true;

        // The neighbor hardware entry is still created eagerly.
        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(VLAN1000_NEIGH), 1);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(VLAN1000_NEIGH));

        NextHopKey nh = { TEST_IP, VLAN_1000 };
        // Deferred: no next hop at neighbor-resolution time.
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 0);

        // First reference creates exactly one next hop.
        EXPECT_TRUE(gNeighOrch->ensureNextHop(nh));
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 1);

        // Second reference reuses it; no re-creation.
        EXPECT_TRUE(gNeighOrch->ensureNextHop(nh));
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 1);

        gNeighOrch->m_delayedNextHopCreation = false;
    }

    // Gate on: ensureLocalNextHop() also creates the deferred next hop on first
    // use (the mux-unaware entry point used before getLocalNextHopId()).
    TEST_F(NeighOrchTest, OnDemandEnsureLocalNextHopCreates)
    {
        gNeighOrch->m_delayedNextHopCreation = true;

        EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entry);
        LearnNeighbor(VLAN_1000, TEST_IP, MAC1);
        NextHopKey nh = { TEST_IP, VLAN_1000 };
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 0);

        EXPECT_TRUE(gNeighOrch->ensureLocalNextHop(nh));
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(nh), 1);

        gNeighOrch->m_delayedNextHopCreation = false;
    }

    // Gate on: a key whose neighbor is not resolved in hardware gets no next
    // hop; on-demand creation only applies to resolved neighbors.
    TEST_F(NeighOrchTest, OnDemandCreateSkipsUnresolvedNeighbor)
    {
        gNeighOrch->m_delayedNextHopCreation = true;

        NextHopKey unknown = { "10.10.10.77", VLAN_1000 };
        ASSERT_EQ(gNeighOrch->m_syncdNeighbors.count(NeighborEntry("10.10.10.77", VLAN_1000)), 0);

        EXPECT_FALSE(gNeighOrch->ensureNextHop(unknown));
        EXPECT_FALSE(gNeighOrch->ensureLocalNextHop(unknown));
        ASSERT_EQ(gNeighOrch->m_syncdNextHops.count(unknown), 0);

        gNeighOrch->m_delayedNextHopCreation = false;
    }
}
