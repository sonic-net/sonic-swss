#define private public
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#include "ut_helper.h"
#define private public
#define protected public
#include "neighorch.h"
#include "muxorch.h"
#include "fdborch.h"
#undef protected
#undef private
#include "mock_orchagent_main.h"
#include "mock_sai_api.h"
#include "mock_orch_test.h"
#include "saihelper.h"
#include "nexthopkey.h"
#include "ipaddress.h"
#include "swssnet.h"
#include "gtest/gtest.h"
#include <string>

EXTERN_MOCK_FNS

namespace mux_rollback_test
{
    DEFINE_SAI_API_MOCK(neighbor);
    DEFINE_SAI_API_MOCK_SPECIFY_ENTRY_WITH_SET(route, route);
    DEFINE_SAI_GENERIC_API_MOCK(acl, acl_entry);
    DEFINE_SAI_GENERIC_API_OBJECT_BULK_MOCK(next_hop, next_hop);
    using ::testing::_;
    using namespace std;
    using namespace mock_orch_test;
    using ::testing::Return;
    using ::testing::Throw;
    using ::testing::DoAll;
    using ::testing::SetArgPointee;
    using ::testing::SetArrayArgument;
    using ::testing::AtLeast;

    static const string TEST_INTERFACE = "Ethernet4";

    sai_bulk_create_neighbor_entry_fn old_create_neighbor_entries;
    sai_bulk_remove_neighbor_entry_fn old_remove_neighbor_entries;
    sai_bulk_create_route_entry_fn old_create_route_entries;
    sai_bulk_remove_route_entry_fn old_remove_route_entries;
    sai_bulk_set_route_entry_attribute_fn old_set_route_entries_attribute;
    sai_bulk_object_create_fn old_object_create;
    sai_bulk_object_remove_fn old_object_remove;

    class MuxRollbackTest : public MockOrchTest
    {
    protected:
        std::string m_neighbor_mode = "host-route";

        void SetMuxStateFromAppDb(std::string state)
        {
            Table mux_cable_table = Table(m_app_db.get(), APP_MUX_CABLE_TABLE_NAME);
            mux_cable_table.set(TEST_INTERFACE, { { STATE, state } });
            m_MuxCableOrch->addExistingData(&mux_cable_table);
            static_cast<Orch *>(m_MuxCableOrch)->doTask();
        }

        void SetAndAssertMuxState(std::string state)
        {
            m_MuxCable->setState(state);
            EXPECT_EQ(state, m_MuxCable->getState());
        }

        bool IsPrefixBasedMuxNeighbor()
        {
            NextHopKey nhKey = NextHopKey(IpAddress(SERVER_IP1), VLAN_1000);
            return gNeighOrch->isPrefixNeighborNh(nhKey);
        }

        // Add a plain (non-mux) neighbor through NeighOrch: hw_configured,
        // prefix_route=false, and no explicit /32 route. This is what a
        // neighbor looks like when it was programmed before its mux object
        // was ready.
        void AddPlainNeighbor(const string& ip, const string& mac)
        {
            Table neigh_table = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
            string key = VLAN_1000 + neigh_table.getTableNameSeparator() + ip;
            neigh_table.set(key, { { "neigh", mac }, { "family", "IPv4" } });
            gNeighOrch->addExistingData(&neigh_table);
            static_cast<Orch *>(gNeighOrch)->doTask();
            neigh_table.del(key);
        }

        void ApplyInitialConfigs()
        {
            Table peer_switch_table = Table(m_config_db.get(), CFG_PEER_SWITCH_TABLE_NAME);
            Table decap_tunnel_table = Table(m_app_db.get(), APP_TUNNEL_DECAP_TABLE_NAME);
            Table decap_term_table = Table(m_app_db.get(), APP_TUNNEL_DECAP_TERM_TABLE_NAME);
            Table mux_cable_table = Table(m_config_db.get(), CFG_MUX_CABLE_TABLE_NAME);
            Table port_table = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
            Table vlan_table = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
            Table vlan_member_table = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);
            Table neigh_table = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
            Table intf_table = Table(m_app_db.get(), APP_INTF_TABLE_NAME);

            auto ports = ut_helper::getInitialSaiPorts();
            port_table.set(TEST_INTERFACE, ports[TEST_INTERFACE]);
            port_table.set("PortConfigDone", { { "count", to_string(1) } });
            port_table.set("PortInitDone", { {} });

            neigh_table.set(
                VLAN_1000 + neigh_table.getTableNameSeparator() + SERVER_IP1, { { "neigh", "62:f9:65:10:2f:04" },
                                                                               { "family", "IPv4" } });

            vlan_table.set(VLAN_1000, { { "admin_status", "up" },
                                        { "mtu", "9100" },
                                        { "mac", "00:aa:bb:cc:dd:ee" } });
            vlan_member_table.set(
                VLAN_1000 + vlan_member_table.getTableNameSeparator() + TEST_INTERFACE,
                { { "tagging_mode", "untagged" } });

            intf_table.set(VLAN_1000, { { "grat_arp", "enabled" },
                                        { "proxy_arp", "enabled" },
                                        { "mac_addr", "00:00:00:00:00:00" } });
            intf_table.set(
                VLAN_1000 + neigh_table.getTableNameSeparator() + "192.168.0.1/21", {
                                                                                        { "scope", "global" },
                                                                                        { "family", "IPv4" },
                                                                                    });

            decap_term_table.set(
                MUX_TUNNEL + neigh_table.getTableNameSeparator() + "2.2.2.2", { { "src_ip", "1.1.1.1" },
                                                                                { "term_type", "P2P" } });

            decap_tunnel_table.set(MUX_TUNNEL, { { "dscp_mode", "uniform" },
                                                 { "src_ip", "1.1.1.1" },
                                                 { "ecn_mode", "copy_from_outer" },
                                                 { "encap_ecn_mode", "standard" },
                                                 { "ttl_mode", "pipe" },
                                                 { "tunnel_type", "IPINIP" } });

            peer_switch_table.set(PEER_SWITCH_HOSTNAME, { { "address_ipv4", PEER_IPV4_ADDRESS } });

            mux_cable_table.set(TEST_INTERFACE, { { "server_ipv4", SERVER_IP1 + "/32" },
                                                  { "server_ipv6", "a::a/128" },
                                                  { "neighbor_mode", m_neighbor_mode },
                                                  { "state", "auto" } });

            gPortsOrch->addExistingData(&port_table);
            gPortsOrch->addExistingData(&vlan_table);
            gPortsOrch->addExistingData(&vlan_member_table);
            static_cast<Orch *>(gPortsOrch)->doTask();

            gIntfsOrch->addExistingData(&intf_table);
            static_cast<Orch *>(gIntfsOrch)->doTask();

            m_TunnelDecapOrch->addExistingData(&decap_tunnel_table);
            m_TunnelDecapOrch->addExistingData(&decap_term_table);
            static_cast<Orch *>(m_TunnelDecapOrch)->doTask();

            m_MuxOrch->addExistingData(&peer_switch_table);
            static_cast<Orch *>(m_MuxOrch)->doTask();

            m_MuxOrch->addExistingData(&mux_cable_table);
            static_cast<Orch *>(m_MuxOrch)->doTask();

            gNeighOrch->addExistingData(&neigh_table);
            static_cast<Orch *>(gNeighOrch)->doTask();

            m_MuxCable = m_MuxOrch->getMuxCable(TEST_INTERFACE);

            // We always expect the mux to be initialized to standby
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }

        void PostSetUp() override
        {
            INIT_SAI_API_MOCK(neighbor);
            INIT_SAI_API_MOCK(route);
            INIT_SAI_API_MOCK(acl);
            INIT_SAI_API_MOCK(next_hop);
            MockSaiApis();
            old_create_neighbor_entries = gNeighOrch->gNeighBulker.create_entries;
            old_remove_neighbor_entries = gNeighOrch->gNeighBulker.remove_entries;
            old_object_create = gNeighOrch->gNextHopBulker.create_entries;
            old_object_remove = gNeighOrch->gNextHopBulker.remove_entries;
            old_create_route_entries = m_MuxCable->nbr_handler_->gRouteBulker.create_entries;
            old_remove_route_entries = m_MuxCable->nbr_handler_->gRouteBulker.remove_entries;
            old_set_route_entries_attribute = m_MuxCable->nbr_handler_->gRouteBulker.set_entries_attribute;
            gNeighOrch->gNeighBulker.create_entries = mock_create_neighbor_entries;
            gNeighOrch->gNeighBulker.remove_entries = mock_remove_neighbor_entries;
            gNeighOrch->gNextHopBulker.create_entries = mock_create_next_hops;
            gNeighOrch->gNextHopBulker.remove_entries = mock_remove_next_hops;
            m_MuxCable->nbr_handler_->gRouteBulker.create_entries = mock_create_route_entries;
            m_MuxCable->nbr_handler_->gRouteBulker.remove_entries = mock_remove_route_entries;
            m_MuxCable->nbr_handler_->gRouteBulker.set_entries_attribute = mock_set_route_entries_attribute;
        }

        void PreTearDown() override
        {
            RestoreSaiApis();
            DEINIT_SAI_API_MOCK(next_hop);
            DEINIT_SAI_API_MOCK(acl);
            DEINIT_SAI_API_MOCK(route);
            DEINIT_SAI_API_MOCK(neighbor);
            gNeighOrch->gNeighBulker.create_entries = old_create_neighbor_entries;
            gNeighOrch->gNeighBulker.remove_entries = old_remove_neighbor_entries;
            gNeighOrch->gNextHopBulker.create_entries = old_object_create;
            gNeighOrch->gNextHopBulker.remove_entries = old_object_remove;
            m_MuxCable->nbr_handler_->gRouteBulker.create_entries = old_create_route_entries;
            m_MuxCable->nbr_handler_->gRouteBulker.remove_entries = old_remove_route_entries;
            m_MuxCable->nbr_handler_->gRouteBulker.set_entries_attribute = old_set_route_entries_attribute;
        }
    };

    class MuxRollbackPrefixRouteTest : public MuxRollbackTest
    {
    public:
        MuxRollbackPrefixRouteTest()
        {
            m_neighbor_mode = "prefix-route";
        }

    protected:
        void SetRouteViaServer(const string &prefix, bool add)
        {
            auto *consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
            ASSERT_NE(consumer, nullptr);

            std::deque<KeyOpFieldsValuesTuple> entries;
            if (add)
            {
                entries.push_back({ prefix, SET_COMMAND, { { "nexthop", SERVER_IP1 }, { "ifname", VLAN_1000 } } });
            }
            else
            {
                entries.push_back({ prefix, DEL_COMMAND, {} });
            }
            consumer->addToSync(entries);

            // RouteOrch reads the global TunnelDecapOrch, which MockOrchTest does not set.
            auto *saved_tunnel_decap_orch = gTunneldecapOrch;
            gTunneldecapOrch = m_TunnelDecapOrch;
            static_cast<Orch *>(gRouteOrch)->doTask();
            gTunneldecapOrch = saved_tunnel_decap_orch;
        }
    };

    TEST_F(MuxRollbackTest, StandbyToActiveNeighborAlreadyExists)
    {
        if (!IsPrefixBasedMuxNeighbor())
        {
            std::vector<sai_status_t> exp_status{SAI_STATUS_ITEM_ALREADY_EXISTS};
            EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entries)
                .WillOnce(DoAll(SetArrayArgument<5>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_ITEM_ALREADY_EXISTS)));
        }
        SetAndAssertMuxState(ACTIVE_STATE);
    }

    TEST_F(MuxRollbackTest, ActiveToStandbyNeighborNotFound)
    {
        SetAndAssertMuxState(ACTIVE_STATE);
        std::vector<sai_status_t> exp_status{SAI_STATUS_ITEM_NOT_FOUND};
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entries)
                .WillOnce(DoAll(SetArrayArgument<3>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_ITEM_NOT_FOUND)));
        }
        SetAndAssertMuxState(STANDBY_STATE);
    }

    TEST_F(MuxRollbackTest, StandbyToActiveRouteNotFound)
    {
        std::vector<sai_status_t> exp_status{SAI_STATUS_ITEM_NOT_FOUND};
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_route_api, remove_route_entries)
                .WillOnce(DoAll(SetArrayArgument<3>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_ITEM_NOT_FOUND)));
        }
        SetAndAssertMuxState(ACTIVE_STATE);
    }

    TEST_F(MuxRollbackPrefixRouteTest, StandbyToActiveSetRouteAttrNotFoundRollbackToStandby)
    {
        std::vector<sai_status_t> exp_status_not_found{SAI_STATUS_ITEM_NOT_FOUND};
        std::vector<sai_status_t> exp_status_success{SAI_STATUS_SUCCESS};
        EXPECT_CALL(*mock_sai_route_api, set_route_entries_attribute)
            .WillOnce(DoAll(SetArrayArgument<4>(exp_status_not_found.begin(), exp_status_not_found.end()),
                            Return(SAI_STATUS_ITEM_NOT_FOUND)))
            .WillOnce(DoAll(SetArrayArgument<4>(exp_status_success.begin(), exp_status_success.end()),
                            Return(SAI_STATUS_SUCCESS)));
        SetMuxStateFromAppDb(ACTIVE_STATE);
        EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
    }

    TEST_F(MuxRollbackTest, ActiveToStandbyRouteAlreadyExists)
    {
        SetAndAssertMuxState(ACTIVE_STATE);
        std::vector<sai_status_t> exp_status{SAI_STATUS_ITEM_ALREADY_EXISTS};

        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_route_api, create_route_entries)
                .WillOnce(DoAll(SetArrayArgument<5>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_ITEM_ALREADY_EXISTS)));
        }
        SetAndAssertMuxState(STANDBY_STATE);
    }

    TEST_F(MuxRollbackTest, StandbyToActiveAclNotFound)
    {
        EXPECT_CALL(*mock_sai_acl_api, remove_acl_entry)
            .WillOnce(Return(SAI_STATUS_ITEM_NOT_FOUND));
        SetAndAssertMuxState(ACTIVE_STATE);
    }

    TEST_F(MuxRollbackTest, ActiveToStandbyAclAlreadyExists)
    {
        SetAndAssertMuxState(ACTIVE_STATE);
        EXPECT_CALL(*mock_sai_acl_api, create_acl_entry)
            .WillOnce(Return(SAI_STATUS_ITEM_ALREADY_EXISTS));
        SetAndAssertMuxState(STANDBY_STATE);
    }

    TEST_F(MuxRollbackTest, StandbyToActiveNextHopAlreadyExists)
    {
        if (!IsPrefixBasedMuxNeighbor())
        {
            std::vector<sai_status_t> exp_status{SAI_STATUS_ITEM_ALREADY_EXISTS};
            EXPECT_CALL(*mock_sai_next_hop_api, create_next_hops)
                .WillOnce(DoAll(SetArrayArgument<6>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_ITEM_ALREADY_EXISTS)));
        }
        SetAndAssertMuxState(ACTIVE_STATE);
    }

    TEST_F(MuxRollbackTest, ActiveToStandbyNextHopNotFound)
    {
        SetAndAssertMuxState(ACTIVE_STATE);
        if (!IsPrefixBasedMuxNeighbor())
        {
            std::vector<sai_status_t> exp_status{SAI_STATUS_ITEM_NOT_FOUND};
            EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hops)
                .WillOnce(DoAll(SetArrayArgument<3>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_ITEM_NOT_FOUND)));
        }
        SetAndAssertMuxState(STANDBY_STATE);
    }

    TEST_F(MuxRollbackTest, StandbyToActiveRuntimeErrorRollbackToStandby)
    {
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_route_api, remove_route_entries)
                .WillOnce(Throw(runtime_error("Mock runtime error")));
        }
        SetMuxStateFromAppDb(ACTIVE_STATE);
        if (IsPrefixBasedMuxNeighbor())
        {
            // With prefix-based neighbors, state transition should succeed
            EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        }
        else
        {
            // Without prefix-based neighbors, expect rollback to standby
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }
    }

    TEST_F(MuxRollbackTest, ActiveToStandbyRuntimeErrorRollbackToActive)
    {
        SetAndAssertMuxState(ACTIVE_STATE);
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_route_api, create_route_entries)
                .WillOnce(Throw(runtime_error("Mock runtime error")));
        }
        SetMuxStateFromAppDb(STANDBY_STATE);
        if (IsPrefixBasedMuxNeighbor())
        {
            // With prefix-based neighbors, state transition should succeed
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }
        else
        {
            // Without prefix-based neighbors, expect rollback to active
            EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        }
    }

    TEST_F(MuxRollbackTest, StandbyToActiveLogicErrorRollbackToStandby)
    {
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_neighbor_api, create_neighbor_entries)
                .WillOnce(Throw(logic_error("Mock logic error")));
        }
        SetMuxStateFromAppDb(ACTIVE_STATE);
        if (IsPrefixBasedMuxNeighbor())
        {
            // With prefix-based neighbors, state transition should succeed
            EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        }
        else
        {
            // Without prefix-based neighbors, expect rollback to standby
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }
    }

    TEST_F(MuxRollbackTest, ActiveToStandbyLogicErrorRollbackToActive)
    {
        SetAndAssertMuxState(ACTIVE_STATE);
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_neighbor_api, remove_neighbor_entries)
                .WillOnce(Throw(logic_error("Mock logic error")));
        }
        SetMuxStateFromAppDb(STANDBY_STATE);
        if (IsPrefixBasedMuxNeighbor())
        {
            // With prefix-based neighbors, state transition should succeed
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }
        else
        {
            // Without prefix-based neighbors, expect rollback to active
            EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        }
    }

    TEST_F(MuxRollbackTest, StandbyToActiveExceptionRollbackToStandby)
    {
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_next_hop_api, create_next_hops)
                .WillOnce(Throw(exception()));
        }
        SetMuxStateFromAppDb(ACTIVE_STATE);
        if (IsPrefixBasedMuxNeighbor())
        {
            // With prefix-based neighbors, state transition should succeed
            EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        }
        else
        {
            // Without prefix-based neighbors, expect rollback to standby
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }
    }

    TEST_F(MuxRollbackTest, ActiveToStandbyExceptionRollbackToActive)
    {
        SetAndAssertMuxState(ACTIVE_STATE);
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hops)
                .WillOnce(Throw(exception()));
        }
        SetMuxStateFromAppDb(STANDBY_STATE);
        if (IsPrefixBasedMuxNeighbor())
        {
            // With prefix-based neighbors, state transition should succeed
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }
        else
        {
            // Without prefix-based neighbors, expect rollback to active
            EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        }
    }

    TEST_F(MuxRollbackTest, StandbyToActiveNextHopTableFullRollbackToActive)
    {
        std::vector<sai_status_t> exp_status{SAI_STATUS_TABLE_FULL};
        if (!IsPrefixBasedMuxNeighbor())
        {
            EXPECT_CALL(*mock_sai_next_hop_api, create_next_hops)
                .WillOnce(DoAll(SetArrayArgument<6>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_TABLE_FULL)));
        }
        SetMuxStateFromAppDb(ACTIVE_STATE);
        if (IsPrefixBasedMuxNeighbor())
        {
            // With prefix-based neighbors, state transition should succeed
            EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        }
        else
        {
            // Without prefix-based neighbors, expect rollback to standby
            EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        }
    }

    // Covers MuxOrch::updateFdb shared-MAC fallback: when an FDB add on a
    // mux port matches the MAC of a neighbor that bypassed mux registration
    // (e.g. learned while the FDB was aged out), the fallback loop converts
    // it. The negative-filter neighbors (different MAC, prefix_route) must
    // be skipped so unrelated NeighOrch entries are not touched.
    TEST_F(MuxRollbackTest, UpdateFdbConvertsStrandedSharedMacNeighbor)
    {
        if (IsPrefixBasedMuxNeighbor())
        {
            GTEST_SKIP() << "Fallback path is for host-route mux neighbors";
        }

        // Use a MAC distinct from the fixture's SERVER_IP1 (MAC4) so the
        // first loop's port-move branch finds no match and leaves
        // found_existing_mux_neighbor false, letting the fallback fire.
        const MacAddress shared_mac("62:f9:65:10:2f:05");
        const MacAddress other_mac("aa:bb:cc:dd:ee:ff");

        // Stranded same-MAC neighbor that the fallback should convert.
        IpAddress ip_stranded("192.168.0.3");
        NeighborEntry stranded_entry(ip_stranded, VLAN_1000);
        NextHopKey stranded_nh(ip_stranded, VLAN_1000);
        gNeighOrch->setNeighbor(stranded_entry, { shared_mac, /*hw_configured*/ false, 0, /*prefix_route*/ false });

        // Different-MAC neighbor — must hit the mac-mismatch continue.
        IpAddress ip_other_mac("192.168.0.4");
        NeighborEntry other_mac_entry(ip_other_mac, VLAN_1000);
        NextHopKey other_mac_nh(ip_other_mac, VLAN_1000);
        gNeighOrch->setNeighbor(other_mac_entry, { other_mac, false, 0, false });

        // Prefix-route same-MAC neighbor — must hit the prefix_route continue.
        IpAddress ip_prefix("192.168.0.5");
        NeighborEntry prefix_entry(ip_prefix, VLAN_1000);
        NextHopKey prefix_nh(ip_prefix, VLAN_1000);
        gNeighOrch->setNeighbor(prefix_entry, { shared_mac, false, 0, /*prefix_route*/ true });

        // Pre-populate the FDB cache so getMuxPort() resolves shared_mac to
        // TEST_INTERFACE without going through SAI notifications.
        Port vlan_port, eth_port;
        ASSERT_TRUE(gPortsOrch->getVlanByVlanId(1000, vlan_port));
        ASSERT_TRUE(gPortsOrch->getPort(TEST_INTERFACE, eth_port));
        FdbEntry fdb_entry;
        fdb_entry.mac = shared_mac;
        fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
        fdb_entry.port_name = TEST_INTERFACE;
        FdbData fdb_data{};
        fdb_data.bridge_port_id = eth_port.m_bridge_port_id;
        fdb_data.type = "dynamic";
        fdb_data.origin = FDB_ORIGIN_LEARN;
        gFdbOrch->m_entries[fdb_entry] = fdb_data;

        ASSERT_EQ(m_MuxOrch->mux_nexthop_tb_.find(stranded_nh),
                  m_MuxOrch->mux_nexthop_tb_.end());

        FdbUpdate update;
        update.entry = fdb_entry;
        update.add = true;
        update.type = "dynamic";
        m_MuxOrch->updateFdb(update);

        // The stranded neighbor must now be a mux nexthop on TEST_INTERFACE.
        auto it = m_MuxOrch->mux_nexthop_tb_.find(stranded_nh);
        ASSERT_NE(it, m_MuxOrch->mux_nexthop_tb_.end());
        EXPECT_EQ(TEST_INTERFACE, it->second);

        // Mac-mismatch and prefix-route neighbors must remain untouched.
        EXPECT_EQ(m_MuxOrch->mux_nexthop_tb_.find(other_mac_nh),
                  m_MuxOrch->mux_nexthop_tb_.end());
        EXPECT_EQ(m_MuxOrch->mux_nexthop_tb_.find(prefix_nh),
                  m_MuxOrch->mux_nexthop_tb_.end());

        // Clean up the entries we injected so we don't bleed into other tests.
        gNeighOrch->eraseNeighbor(stranded_entry);
        gNeighOrch->eraseNeighbor(other_mac_entry);
        gNeighOrch->eraseNeighbor(prefix_entry);
        m_MuxOrch->mux_nexthop_tb_.erase(stranded_nh);
        gFdbOrch->m_entries.erase(fdb_entry);
    }

    // Delete FDB events must be a no-op for updateFdb so that mac aging does
    // not tear down mux neighbor state out from under the cable.
    TEST_F(MuxRollbackTest, UpdateFdbDeleteIsNoOp)
    {
        FdbUpdate update;
        update.entry.mac = MacAddress("62:f9:65:10:2f:04");
        update.entry.port_name = TEST_INTERFACE;
        update.add = false;

        size_t before = m_MuxOrch->mux_nexthop_tb_.size();
        m_MuxOrch->updateFdb(update);
        EXPECT_EQ(before, m_MuxOrch->mux_nexthop_tb_.size());
    }

    // Deleting a zero-MAC (FAILED) neighbor that has a standalone tunnel route
    // must call remove_route_entry exactly once, not twice.
    // Regression test for sonic-net/sonic-swss#2579.
    TEST_F(MuxRollbackTest, StandaloneTunnelRouteDeleteNoDoubleRemove)
    {
        NeighborEntry entry(IpAddress(SERVER_IP1), VLAN_1000);

        // SERVER_IP1 was added with valid MAC during ApplyInitialConfigs,
        // so it is in MuxNbrHandler::neighbors_. In the real system,
        // NeighOrch::doTask drops zero-MAC updates for neighbors already in
        // m_syncdNeighbors, so a standalone route is only created after the
        // neighbor is first deleted. Simulate that sequence here.
        NeighborUpdate remove_valid;
        remove_valid.entry = entry;
        remove_valid.mac = MacAddress();
        remove_valid.add = false;
        m_MuxOrch->updateNeighbor(remove_valid);

        EXPECT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(SERVER_IP1)), 0);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(SERVER_IP1)));

        // Step 1: Zero-MAC add creates standalone tunnel route
        NeighborUpdate add_update;
        add_update.entry = entry;
        add_update.mac = MacAddress();
        add_update.add = true;
        m_MuxOrch->updateNeighbor(add_update);

        EXPECT_TRUE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(SERVER_IP1)));
        EXPECT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(SERVER_IP1)), 0);

        // Step 2: Delete the zero-MAC neighbor — must remove route exactly once
        EXPECT_CALL(*mock_sai_route_api, remove_route_entry(_))
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));

        NeighborUpdate del_update;
        del_update.entry = entry;
        del_update.mac = MacAddress();
        del_update.add = false;
        m_MuxOrch->updateNeighbor(del_update);

        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(SERVER_IP1)));
    }

    // Verify that NeighOrch::doTask silently drops a zero-MAC update when the
    // neighbor already exists in m_syncdNeighbors with a valid MAC, preventing
    // a standalone tunnel route from being created alongside the per-mux route.
    TEST_F(MuxRollbackTest, ZeroMacUpdateDroppedForExistingNeighbor)
    {
        // SERVER_IP1 was added with valid MAC during ApplyInitialConfigs,
        // so it should be in m_syncdNeighbors and MuxNbrHandler::neighbors_.
        NeighborEntry entry(IpAddress(SERVER_IP1), VLAN_1000);

        EXPECT_NE(gNeighOrch->m_syncdNeighbors.find(entry),
                  gNeighOrch->m_syncdNeighbors.end());
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(SERVER_IP1)));

        // Push a zero-MAC update through NeighOrch::doTask (not MuxOrch directly)
        Table neigh_table = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        string key = VLAN_1000 + neigh_table.getTableNameSeparator() + SERVER_IP1;
        neigh_table.set(key, { { "neigh", "00:00:00:00:00:00" }, { "family", "IPv4" } });
        gNeighOrch->addExistingData(&neigh_table);
        static_cast<Orch *>(gNeighOrch)->doTask();
        neigh_table.del(key);

        // Standalone tunnel route must NOT be created — NeighOrch should have
        // silently dropped the zero-MAC update for an already-known neighbor.
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(SERVER_IP1)));

        // The original neighbor should still be in m_syncdNeighbors with its valid MAC
        auto it = gNeighOrch->m_syncdNeighbors.find(entry);
        EXPECT_NE(it, gNeighOrch->m_syncdNeighbors.end());
        EXPECT_NE(it->second.mac, MacAddress());
    }
    // removeNextHopTunnel must defer while NeighOrch still references the NH.
    TEST_F(MuxRollbackTest, RemoveNextHopTunnelDeferredWhileReferenced)
    {
        IpAddress tunnel_dst("3.3.3.3");
        const sai_object_id_t fake_nh_id = 0x6000000000001ULL;

        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(fake_nh_id), Return(SAI_STATUS_SUCCESS)));
        ASSERT_EQ(m_MuxOrch->createNextHopTunnel(MUX_TUNNEL, tunnel_dst), fake_nh_id);

        NextHopKey nhKey(tunnel_dst, MUX_TUNNEL, true /*tunnel_nh*/, 0 /*tag*/);

        // Simulate a consumer (route/NHG) still referencing the tunnel NH.
        gNeighOrch->m_syncdNextHops[nhKey].ref_count = 1;

        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop).Times(0);

        EXPECT_FALSE(m_MuxOrch->removeNextHopTunnel(MUX_TUNNEL, tunnel_dst));

        EXPECT_NE(m_MuxOrch->mux_tunnel_nh_.find(tunnel_dst), m_MuxOrch->mux_tunnel_nh_.end());
        EXPECT_TRUE(gNeighOrch->hasNextHop(nhKey));

        // Cleanup injected state.
        gNeighOrch->m_syncdNextHops[nhKey].ref_count = 0;
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        EXPECT_TRUE(m_MuxOrch->removeNextHopTunnel(MUX_TUNNEL, tunnel_dst));
    }

    // Unreferenced: removeNextHopTunnel deletes the SAI object and local state.
    TEST_F(MuxRollbackTest, RemoveNextHopTunnelSucceedsWhenUnreferenced)
    {
        IpAddress tunnel_dst("3.3.3.4");
        const sai_object_id_t fake_nh_id = 0x6000000000002ULL;

        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(fake_nh_id), Return(SAI_STATUS_SUCCESS)));
        ASSERT_EQ(m_MuxOrch->createNextHopTunnel(MUX_TUNNEL, tunnel_dst), fake_nh_id);

        NextHopKey nhKey(tunnel_dst, MUX_TUNNEL, true /*tunnel_nh*/, 0 /*tag*/);
        ASSERT_EQ(0, gNeighOrch->getNextHopRefCount(nhKey));

        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));

        EXPECT_TRUE(m_MuxOrch->removeNextHopTunnel(MUX_TUNNEL, tunnel_dst));

        EXPECT_EQ(m_MuxOrch->mux_tunnel_nh_.find(tunnel_dst), m_MuxOrch->mux_tunnel_nh_.end());
        EXPECT_FALSE(gNeighOrch->hasNextHop(nhKey));
    }

    // ITEM_NOT_FOUND on delete is tolerated as already-removed.
    TEST_F(MuxRollbackTest, RemoveNextHopTunnelToleratesItemNotFound)
    {
        IpAddress tunnel_dst("3.3.3.9");
        const sai_object_id_t fake_nh_id = 0x6000000000004ULL;

        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(fake_nh_id), Return(SAI_STATUS_SUCCESS)));
        ASSERT_EQ(m_MuxOrch->createNextHopTunnel(MUX_TUNNEL, tunnel_dst), fake_nh_id);

        NextHopKey nhKey(tunnel_dst, MUX_TUNNEL, true /*tunnel_nh*/, 0 /*tag*/);
        ASSERT_EQ(0, gNeighOrch->getNextHopRefCount(nhKey));

        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_ITEM_NOT_FOUND));

        EXPECT_TRUE(m_MuxOrch->removeNextHopTunnel(MUX_TUNNEL, tunnel_dst));

        EXPECT_EQ(m_MuxOrch->mux_tunnel_nh_.find(tunnel_dst), m_MuxOrch->mux_tunnel_nh_.end());
        EXPECT_FALSE(gNeighOrch->hasNextHop(nhKey));
    }

    // On SAI delete failure the removal is deferred so it can be retried.
    TEST_F(MuxRollbackTest, RemoveNextHopTunnelKeepsStateOnSaiFailure)
    {
        IpAddress tunnel_dst("3.3.3.5");
        const sai_object_id_t fake_nh_id = 0x6000000000003ULL;

        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(fake_nh_id), Return(SAI_STATUS_SUCCESS)));
        ASSERT_EQ(m_MuxOrch->createNextHopTunnel(MUX_TUNNEL, tunnel_dst), fake_nh_id);

        NextHopKey nhKey(tunnel_dst, MUX_TUNNEL, true /*tunnel_nh*/, 0 /*tag*/);

        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_FAILURE));

        EXPECT_FALSE(m_MuxOrch->removeNextHopTunnel(MUX_TUNNEL, tunnel_dst));

        EXPECT_NE(m_MuxOrch->mux_tunnel_nh_.find(tunnel_dst), m_MuxOrch->mux_tunnel_nh_.end());
        EXPECT_TRUE(gNeighOrch->hasNextHop(nhKey));

        // Cleanup injected state.
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        EXPECT_TRUE(m_MuxOrch->removeNextHopTunnel(MUX_TUNNEL, tunnel_dst));
    }

    // A shared tunnel NH key can have another registrant (e.g. TunnelDecapOrch);
    // removeNextHopTunnel() must not delete the SAI object while it remains.
    TEST_F(MuxRollbackTest, RemoveNextHopTunnelDeferredWhileOtherRegistrantExists)
    {
        IpAddress tunnel_dst("3.3.3.6");
        const sai_object_id_t fake_nh_id = 0x6000000000005ULL;
        const sai_object_id_t other_tunnel_id = 0x7000;

        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(fake_nh_id), Return(SAI_STATUS_SUCCESS)));
        ASSERT_EQ(m_MuxOrch->createNextHopTunnel(MUX_TUNNEL, tunnel_dst), fake_nh_id);

        NextHopKey nhKey(tunnel_dst, MUX_TUNNEL, true /*tunnel_nh*/, 0 /*tag*/);

        // Simulate a second registrant reusing the existing SAI object.
        sai_object_id_t reused_nh_id;
        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop).Times(0);
        ASSERT_EQ(gNeighOrch->addIpinipTunnelNextHop(nhKey, other_tunnel_id, reused_nh_id),
                  TunnelNhOpStatus::REUSED);
        ASSERT_EQ(2u, gNeighOrch->m_ipinipTunnelNextHopRegRefs[nhKey]);
        ASSERT_EQ(0, gNeighOrch->getNextHopRefCount(nhKey));

        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop).Times(0);

        EXPECT_TRUE(m_MuxOrch->removeNextHopTunnel(MUX_TUNNEL, tunnel_dst));

        // NeighOrch entry survives for the other registrant.
        EXPECT_EQ(m_MuxOrch->mux_tunnel_nh_.find(tunnel_dst), m_MuxOrch->mux_tunnel_nh_.end());
        EXPECT_TRUE(gNeighOrch->hasNextHop(nhKey));
        EXPECT_EQ(1u, gNeighOrch->m_ipinipTunnelNextHopRegRefs[nhKey]);

        // Cleanup: drop the remaining registrant.
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        gNeighOrch->removeIpinipTunnelNextHop(nhKey);
    }

    // createNextHopTunnel() must reuse an existing NeighOrch registration
    // instead of creating a second SAI object for the same key.
    TEST_F(MuxRollbackTest, CreateNextHopTunnelReusesExistingNeighOrchRegistration)
    {
        IpAddress tunnel_dst("3.3.3.7");
        const sai_object_id_t existing_nh_id = 0x6000000000006ULL;
        const sai_object_id_t other_tunnel_id = 0x7000;

        NextHopKey nhKey(tunnel_dst, MUX_TUNNEL, true /*tunnel_nh*/, 0 /*tag*/);

        // Simulate a prior registration by another producer.
        sai_object_id_t created_nh_id;
        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop)
            .Times(1)
            .WillOnce(DoAll(SetArgPointee<0>(existing_nh_id), Return(SAI_STATUS_SUCCESS)));
        ASSERT_EQ(gNeighOrch->addIpinipTunnelNextHop(nhKey, other_tunnel_id, created_nh_id),
                  TunnelNhOpStatus::CREATED);

        EXPECT_CALL(*mock_sai_next_hop_api, create_next_hop).Times(0);

        EXPECT_EQ(m_MuxOrch->createNextHopTunnel(MUX_TUNNEL, tunnel_dst), existing_nh_id);

        EXPECT_EQ(m_MuxOrch->mux_tunnel_nh_[tunnel_dst], existing_nh_id);
        EXPECT_EQ(2u, gNeighOrch->m_ipinipTunnelNextHopRegRefs[nhKey]);

        // Cleanup injected state.
        gNeighOrch->removeIpinipTunnelNextHop(nhKey);
        EXPECT_CALL(*mock_sai_next_hop_api, remove_next_hop)
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));
        gNeighOrch->removeIpinipTunnelNextHop(nhKey);
        m_MuxOrch->mux_tunnel_nh_.erase(tunnel_dst);
    }

    // NeighOrch::addNeighbor update path: NO_HOST_ROUTE and the explicit /32
    // are one state. A neighbor that is already programmed and only later
    // qualifies as a prefix neighbor must get its prefix route created here,
    // otherwise it is recorded as prefix_route with nothing in hardware and
    // every later mux transition fails on it.
    TEST_F(MuxRollbackPrefixRouteTest, AddNeighborUpdateCreatesMissingPrefixRoute)
    {
        NeighborEntry entry(IpAddress(SERVER_IP1), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_TRUE(IsPrefixBasedMuxNeighbor());

        // Neighbor was programmed before it was classified as a prefix neighbor.
        gNeighOrch->m_syncdNeighbors[entry].prefix_route = false;

        EXPECT_CALL(*mock_sai_route_api, create_route_entry)
            .Times(AtLeast(1))
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        NeighborContext ctx(entry);
        ctx.mac = MacAddress("62:f9:65:10:2f:06");

        EXPECT_TRUE(gNeighOrch->addNeighbor(ctx));
        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));
    }

    // A failed prefix route must not be recorded as prefix_route, so the task
    // retries instead of latching a state that does not exist in hardware.
    TEST_F(MuxRollbackPrefixRouteTest, AddNeighborUpdatePrefixRouteFailureIsNotRecorded)
    {
        NeighborEntry entry(IpAddress(SERVER_IP1), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_TRUE(IsPrefixBasedMuxNeighbor());

        gNeighOrch->m_syncdNeighbors[entry].prefix_route = false;

        EXPECT_CALL(*mock_sai_route_api, create_route_entry)
            .WillRepeatedly(Return(SAI_STATUS_TABLE_FULL));

        NeighborContext ctx(entry);
        ctx.mac = MacAddress("62:f9:65:10:2f:06");

        EXPECT_FALSE(gNeighOrch->addNeighbor(ctx));
        EXPECT_FALSE(gNeighOrch->isPrefixNeighbor(entry));
    }

    // Inverse transition: a neighbor that stops qualifying as a prefix neighbor
    // must have its /32 removed here, because removeNeighbor() only deletes the
    // route when prefix_route is still set.
    TEST_F(MuxRollbackPrefixRouteTest, AddNeighborUpdateRemovesStalePrefixRoute)
    {
        NeighborEntry entry(IpAddress(SERVER_IP1), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_TRUE(IsPrefixBasedMuxNeighbor());

        m_MuxOrch->prefix_nbrs_supported_ = false;

        EXPECT_CALL(*mock_sai_route_api, remove_route_entry)
            .Times(AtLeast(1))
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        NeighborContext ctx(entry);
        ctx.mac = MacAddress("62:f9:65:10:2f:06");

        EXPECT_TRUE(gNeighOrch->addNeighbor(ctx));
        EXPECT_FALSE(gNeighOrch->isPrefixNeighbor(entry));

        m_MuxOrch->prefix_nbrs_supported_ = true;
    }

    // A failed prefix route deletion must keep prefix_route set so the delete is
    // retried, instead of recording success and leaking the route.
    TEST_F(MuxRollbackPrefixRouteTest, AddNeighborUpdateStalePrefixRouteRemovalFailureRetries)
    {
        NeighborEntry entry(IpAddress(SERVER_IP1), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_TRUE(IsPrefixBasedMuxNeighbor());

        m_MuxOrch->prefix_nbrs_supported_ = false;

        EXPECT_CALL(*mock_sai_route_api, remove_route_entry)
            .WillRepeatedly(Return(SAI_STATUS_FAILURE));

        NeighborContext ctx(entry);
        ctx.mac = MacAddress("62:f9:65:10:2f:06");

        EXPECT_FALSE(gNeighOrch->addNeighbor(ctx));
        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));

        m_MuxOrch->prefix_nbrs_supported_ = true;
    }

    // The prefix route points at the neighbor next hop, so without it nothing can
    // be programmed and the neighbor must not be recorded as a prefix neighbor.
    TEST_F(MuxRollbackPrefixRouteTest, AddNeighborUpdateMissingNextHopIsNotRecorded)
    {
        NeighborEntry entry(IpAddress(SERVER_IP1), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_TRUE(IsPrefixBasedMuxNeighbor());

        gNeighOrch->m_syncdNeighbors[entry].prefix_route = false;

        NextHopKey nh_key(IpAddress(SERVER_IP1), VLAN_1000);
        auto saved_next_hop = gNeighOrch->m_syncdNextHops[nh_key];
        gNeighOrch->m_syncdNextHops.erase(nh_key);

        EXPECT_CALL(*mock_sai_route_api, create_route_entry).Times(0);

        NeighborContext ctx(entry);
        ctx.mac = MacAddress("62:f9:65:10:2f:06");

        EXPECT_FALSE(gNeighOrch->addNeighbor(ctx));
        EXPECT_FALSE(gNeighOrch->isPrefixNeighbor(entry));

        gNeighOrch->m_syncdNextHops[nh_key] = saved_next_hop;
    }
  
    // Warm recovery replays cached neighbors straight into update(), skipping
    // addNeighbor. If such a neighbor has no /32 route yet, update() has to
    // convert it to a prefix neighbor first, else set_route fails with
    // ITEM_NOT_FOUND. On standby the route points at the tunnel next hop.
    TEST_F(MuxRollbackPrefixRouteTest, UpdateNeighborStandbyConvertsMissingPrefixRoute)
    {
        const string ip = "192.168.0.60";
        AddPlainNeighbor(ip, "62:f9:65:10:2f:07");

        NeighborEntry entry(IpAddress(ip), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_FALSE(gNeighOrch->isPrefixNeighbor(entry));
        ASSERT_EQ(STANDBY_STATE, m_MuxCable->getState());

        // The conversion installs the /32 route; stub the create so the test
        // does not lean on vs route modeling. The old code never got here.
        m_MuxCable->updateNeighbor(NextHopKey(IpAddress(ip), VLAN_1000), true);

        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));

        m_MuxCable->nbr_handler_->neighbors_.erase(IpAddress(ip));
        gNeighOrch->m_syncdNeighbors.erase(entry);
    }

    // Same case with the mux active: the /32 route points at the local
    // next hop instead of the tunnel.
    TEST_F(MuxRollbackPrefixRouteTest, UpdateNeighborActiveConvertsMissingPrefixRoute)
    {
        SetAndAssertMuxState(ACTIVE_STATE);

        const string ip = "192.168.0.61";
        AddPlainNeighbor(ip, "62:f9:65:10:2f:08");

        NeighborEntry entry(IpAddress(ip), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_FALSE(gNeighOrch->isPrefixNeighbor(entry));

        EXPECT_CALL(*mock_sai_route_api, create_route_entry)
            .Times(AtLeast(1))
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        m_MuxCable->updateNeighbor(NextHopKey(IpAddress(ip), VLAN_1000), true);

        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));

        m_MuxCable->nbr_handler_->neighbors_.erase(IpAddress(ip));
        gNeighOrch->m_syncdNeighbors.erase(entry);
    }

    // A neighbor that is already prefix-based keeps its /32 route, so update()
    // skips the conversion and creates no new route.
    TEST_F(MuxRollbackPrefixRouteTest, UpdateNeighborSkipsConversionForExistingPrefixNeighbor)
    {
        const string ip = "192.168.0.62";
        AddPlainNeighbor(ip, "62:f9:65:10:2f:09");

        NeighborEntry entry(IpAddress(ip), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        gNeighOrch->m_syncdNeighbors[entry].prefix_route = true;
        ASSERT_TRUE(gNeighOrch->isPrefixNeighbor(entry));

        EXPECT_CALL(*mock_sai_route_api, create_route_entry).Times(0);

        m_MuxCable->updateNeighbor(NextHopKey(IpAddress(ip), VLAN_1000), true);

        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));

        m_MuxCable->nbr_handler_->neighbors_.erase(IpAddress(ip));
        gNeighOrch->m_syncdNeighbors.erase(entry);
    }

    // convertToPrefixBasedNbr sets NO_HOST_ROUTE before it installs the prefix
    // route. If the route install fails, it must not record prefix_route, so the
    // neighbor stays convertible and a later attempt can succeed.
    TEST_F(MuxRollbackPrefixRouteTest, ConvertToPrefixBasedNbrRouteFailureIsRetryable)
    {
        const string ip = "192.168.0.65";
        AddPlainNeighbor(ip, "62:f9:65:10:2f:0c");

        NeighborEntry entry(IpAddress(ip), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_FALSE(gNeighOrch->isPrefixNeighbor(entry));

        // First route install fails; the retry succeeds.
        EXPECT_CALL(*mock_sai_route_api, create_route_entry)
            .WillOnce(Return(SAI_STATUS_TABLE_FULL))
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        EXPECT_FALSE(gNeighOrch->convertToPrefixBasedNbr(entry));
        EXPECT_FALSE(gNeighOrch->isPrefixNeighbor(entry));

        EXPECT_TRUE(gNeighOrch->convertToPrefixBasedNbr(entry));
        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));

        gNeighOrch->m_syncdNeighbors.erase(entry);
    }

    // Active path: a failed conversion must leave the neighbor out of neighbors_
    // so the find() guard at the top of update() does not swallow the retry. A
    // later update converts it once the route can be installed.
    TEST_F(MuxRollbackPrefixRouteTest, UpdateNeighborActiveConversionFailureRetries)
    {
        SetAndAssertMuxState(ACTIVE_STATE);

        const string ip = "192.168.0.63";
        AddPlainNeighbor(ip, "62:f9:65:10:2f:0a");

        NeighborEntry entry(IpAddress(ip), VLAN_1000);
        NextHopKey nh_key(IpAddress(ip), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_FALSE(gNeighOrch->isPrefixNeighbor(entry));

        EXPECT_CALL(*mock_sai_route_api, create_route_entry)
            .WillOnce(Return(SAI_STATUS_TABLE_FULL))
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        m_MuxCable->updateNeighbor(nh_key, true);

        // Not converted and not recorded, so a retry is still possible.
        EXPECT_FALSE(gNeighOrch->isPrefixNeighbor(entry));
        EXPECT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(ip)), 0);

        // Retry: the guard lets it through and the conversion now succeeds.
        m_MuxCable->updateNeighbor(nh_key, true);

        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));
        EXPECT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(ip)), 1);

        m_MuxCable->nbr_handler_->neighbors_.erase(IpAddress(ip));
        gNeighOrch->m_syncdNeighbors.erase(entry);
    }

    // Standby path: same failure/retry contract, where the prefix route points
    // at the tunnel next hop instead of the local one.
    TEST_F(MuxRollbackPrefixRouteTest, UpdateNeighborStandbyConversionFailureRetries)
    {
        ASSERT_EQ(STANDBY_STATE, m_MuxCable->getState());

        const string ip = "192.168.0.64";
        AddPlainNeighbor(ip, "62:f9:65:10:2f:0b");

        NeighborEntry entry(IpAddress(ip), VLAN_1000);
        NextHopKey nh_key(IpAddress(ip), VLAN_1000);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(entry));
        ASSERT_FALSE(gNeighOrch->isPrefixNeighbor(entry));

        EXPECT_CALL(*mock_sai_route_api, create_route_entry)
            .WillOnce(Return(SAI_STATUS_TABLE_FULL))
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        m_MuxCable->updateNeighbor(nh_key, true);

        EXPECT_FALSE(gNeighOrch->isPrefixNeighbor(entry));
        EXPECT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(ip)), 0);

        m_MuxCable->updateNeighbor(nh_key, true);

        EXPECT_TRUE(gNeighOrch->isPrefixNeighbor(entry));
        EXPECT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(ip)), 1);

        m_MuxCable->nbr_handler_->neighbors_.erase(IpAddress(ip));
        gNeighOrch->m_syncdNeighbors.erase(entry);
    }

    static const string SLB_ROUTE = "10.10.100.0/27";

    // A route learned while the mux is active is released by the standby
    // transition, so deleting it while standby must not release it again.
    TEST_F(MuxRollbackPrefixRouteTest, RouteAddedActiveRemovedStandbyKeepsNextHopRefCount)
    {
        NextHopKey nh(IpAddress(SERVER_IP1), VLAN_1000);
        ASSERT_TRUE(IsPrefixBasedMuxNeighbor());
        SetAndAssertMuxState(ACTIVE_STATE);

        // Hold an extra reference so an over-release is not hidden by the clamp at 0.
        gNeighOrch->increaseNextHopRefCount(nh);
        int base = gNeighOrch->getNextHopRefCount(nh);

        SetRouteViaServer(SLB_ROUTE, true);
        EXPECT_EQ(base + 1, gNeighOrch->getNextHopRefCount(nh));

        SetAndAssertMuxState(STANDBY_STATE);
        EXPECT_EQ(base, gNeighOrch->getNextHopRefCount(nh));

        SetRouteViaServer(SLB_ROUTE, false);
        EXPECT_EQ(base, gNeighOrch->getNextHopRefCount(nh));

        gNeighOrch->decreaseNextHopRefCount(nh);
    }

    // A route learned while the mux is standby gets its reference from the
    // active transition, so it must not also take one when it is added.
    TEST_F(MuxRollbackPrefixRouteTest, RouteAddedStandbyRemovedActiveKeepsNextHopRefCount)
    {
        NextHopKey nh(IpAddress(SERVER_IP1), VLAN_1000);
        ASSERT_TRUE(IsPrefixBasedMuxNeighbor());
        ASSERT_EQ(STANDBY_STATE, m_MuxCable->getState());
        int base = gNeighOrch->getNextHopRefCount(nh);

        SetRouteViaServer(SLB_ROUTE, true);
        EXPECT_EQ(base, gNeighOrch->getNextHopRefCount(nh));

        SetAndAssertMuxState(ACTIVE_STATE);
        EXPECT_EQ(base + 1, gNeighOrch->getNextHopRefCount(nh));

        SetRouteViaServer(SLB_ROUTE, false);
        EXPECT_EQ(base, gNeighOrch->getNextHopRefCount(nh));
    }

    class MuxVipRouteCoexistenceTest : public MuxRollbackTest
    {
    protected:
        static constexpr const char *BACKUP_NH_IP = "192.168.0.99";
        static constexpr const char *BACKUP_NH_MAC = "aa:bb:cc:dd:ee:99";

        void InjectMuxPortFdb(const MacAddress &mac)
        {
            Port vlan_port, eth_port;
            ASSERT_TRUE(gPortsOrch->getVlanByVlanId(1000, vlan_port));
            ASSERT_TRUE(gPortsOrch->getPort(TEST_INTERFACE, eth_port));
            FdbEntry fdb_entry;
            fdb_entry.mac = mac;
            fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
            fdb_entry.port_name = TEST_INTERFACE;
            FdbData fdb_data{};
            fdb_data.bridge_port_id = eth_port.m_bridge_port_id;
            fdb_data.type = "dynamic";
            fdb_data.origin = FDB_ORIGIN_LEARN;
            gFdbOrch->m_entries[fdb_entry] = fdb_data;
        }

        void AddVlanNeighbor(const string &ip, const string &mac)
        {
            Table neigh_table = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
            string key = VLAN_1000 + neigh_table.getTableNameSeparator() + ip;
            neigh_table.set(key, { { "neigh", mac }, { "family", "IPv4" } });
            gNeighOrch->addExistingData(&neigh_table);
            static_cast<Orch *>(gNeighOrch)->doTask();
        }

        void ProgramVlanNeighbor(const string &ip, const string &mac, bool add)
        {
            auto *consumer = dynamic_cast<Consumer *>(gNeighOrch->getExecutor(APP_NEIGH_TABLE_NAME));
            ASSERT_NE(consumer, nullptr);

            string key = string(VLAN_1000) + ":" + ip;
            std::deque<KeyOpFieldsValuesTuple> entries;
            if (add)
            {
                entries.push_back({ key, SET_COMMAND, { { "neigh", mac }, { "family", "IPv4" } } });
            }
            else
            {
                entries.push_back({ key, DEL_COMMAND, {} });
            }
            consumer->addToSync(entries);
            static_cast<Orch *>(gNeighOrch)->doTask();
        }

        bool IsSaiRoutePresent(const string &prefix)
        {
            sai_route_entry_t route_entry{};
            route_entry.switch_id = gSwitchId;
            route_entry.vr_id = gVirtualRouterId;
            copy(route_entry.destination, IpPrefix(prefix));
            subnet(route_entry.destination, route_entry.destination);

            sai_attribute_t attr{};
            attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
            return sai_route_api->get_route_entry_attribute(&route_entry, 1, &attr) == SAI_STATUS_SUCCESS;
        }

        uint32_t GetCrmIpv4RouteUsed()
        {
            const auto &counters =
                Portal::CrmOrchInternal::getResourceMap(gCrmOrch).at(CrmResourceType::CRM_IPV4_ROUTE).countersMap;
            auto it = counters.find("STATS");
            return it == counters.end() ? 0u : it->second.usedCounter;
        }

        void ProgramRoutes(const std::deque<KeyOpFieldsValuesTuple> &entries)
        {
            auto *consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
            ASSERT_NE(consumer, nullptr);

            consumer->addToSync(entries);

            auto *saved_tunnel_decap_orch = gTunneldecapOrch;
            gTunneldecapOrch = m_TunnelDecapOrch;
            static_cast<Orch *>(gRouteOrch)->doTask();
            gTunneldecapOrch = saved_tunnel_decap_orch;
        }

        void ProgramRoute(const string &prefix, const string &nexthop, bool add)
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            if (add)
            {
                entries.push_back({ prefix, SET_COMMAND, { { "nexthop", nexthop }, { "ifname", VLAN_1000 } } });
            }
            else
            {
                entries.push_back({ prefix, DEL_COMMAND, {} });
            }
            ProgramRoutes(entries);
        }

        // The SET that fpmsyncd sends when the kernel tunnel route becomes the best route.
        void SelectKernelTunnelRoute(const string &prefix)
        {
            ProgramRoutes({ { prefix, SET_COMMAND,
                              { { "protocol", "kernel" }, { "nexthop", "0.0.0.0" }, { "ifname", "tun0" } } } });
        }
    };

    class MuxVipRoutePrefixModeTest : public MuxVipRouteCoexistenceTest
    {
    public:
        MuxVipRoutePrefixModeTest()
        {
            m_neighbor_mode = "prefix-route";
        }
    };

    // When a /32 BGP VIP route owned by RouteOrch is also learned as an ARP
    // neighbor on a host-route MUX port, transitioning Standby -> Active must
    // not remove RouteOrch's SAI_OBJECT_TYPE_ROUTE_ENTRY; otherwise a later
    // RouteOrch nexthop SET fails Meta validation with SAI_STATUS_NOT_EXECUTED.
    TEST_F(MuxVipRouteCoexistenceTest, StandbyToActivePreservesRouteOrchVipRouteForSubsequentSet)
    {
        if (IsPrefixBasedMuxNeighbor())
        {
            GTEST_SKIP() << "Host-route mux neighbor test";
        }

        const string vip_ip = "10.100.0.10";
        const string vip_prefix = "10.100.0.10/32";
        setSaiFailureStatus(false);

        InjectMuxPortFdb(MacAddress(MAC4));
        AddVlanNeighbor(BACKUP_NH_IP, BACKUP_NH_MAC);

        ProgramRoute(vip_prefix, SERVER_IP1, true);
        ASSERT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));

        AddVlanNeighbor(vip_ip, MAC4);
        ASSERT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(vip_ip)), 1u);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);

        SetAndAssertMuxState(ACTIVE_STATE);

        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        string sai_err;
        EXPECT_FALSE(getSaiFailureStatus(sai_err)) << sai_err;
        EXPECT_EQ(gRouteOrch->getSyncdRouteNhgKey(gVirtualRouterId, IpPrefix(vip_prefix)),
                  NextHopGroupKey(string(BACKUP_NH_IP) + "@" + VLAN_1000));

        SetAndAssertMuxState(STANDBY_STATE);
        EXPECT_FALSE(getSaiFailureStatus(sai_err)) << sai_err;
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);

        ProgramRoute(vip_prefix, "", false);
    }

    // If a standby MUX neighbor already owns a tunnel route when RouteOrch adds
    // the /32 route, MuxOrch must step aside cleanly, and restore the standby
    // tunnel route if RouteOrch withdraws the route while still standby.
    TEST_F(MuxVipRouteCoexistenceTest, RouteOrchAddAndWithdrawOnStandbyHandsOffMuxTunnelRoute)
    {
        if (IsPrefixBasedMuxNeighbor())
        {
            GTEST_SKIP() << "Host-route mux neighbor test";
        }

        const string vip_ip = "10.100.0.11";
        const string vip_prefix = "10.100.0.11/32";
        setSaiFailureStatus(false);

        InjectMuxPortFdb(MacAddress(MAC4));
        AddVlanNeighbor(BACKUP_NH_IP, BACKUP_NH_MAC);

        AddVlanNeighbor(vip_ip, MAC4);
        ASSERT_EQ(m_MuxCable->nbr_handler_->neighbors_.count(IpAddress(vip_ip)), 1u);
        ASSERT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 1u);

        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        string sai_err;
        EXPECT_FALSE(getSaiFailureStatus(sai_err)) << sai_err;
        EXPECT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);

        ProgramRoute(vip_prefix, "", false);
        EXPECT_FALSE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 1u);

        SetAndAssertMuxState(ACTIVE_STATE);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);
    }

    // FRR prefers the kernel route to tun0 over the BGP route while the port is
    // standby, so RouteOrch never gets a DEL if BGP withdraws the prefix. The
    // SET for tun0 must release the BGP route and restore the tunnel route.
    TEST_F(MuxVipRouteCoexistenceTest, KernelTunnelRouteReplacesRouteOrchRouteOnStandby)
    {
        const string vip_ip = "10.100.0.19";
        const string vip_prefix = "10.100.0.19/32";
        const IpPrefix vip(vip_prefix);
        setSaiFailureStatus(false);

        InjectMuxPortFdb(MacAddress(MAC4));
        AddVlanNeighbor(BACKUP_NH_IP, BACKUP_NH_MAC);
        SetAndAssertMuxState(ACTIVE_STATE);
        AddVlanNeighbor(vip_ip, MAC4);
        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);

        // An outdated SET for tun0 that arrives while the port is active is ignored.
        SelectKernelTunnelRoute(vip_prefix);
        EXPECT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, vip));

        SetAndAssertMuxState(STANDBY_STATE);
        ASSERT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, vip));
        ASSERT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(vip), 0u);
        uint32_t crm_routes = GetCrmIpv4RouteUsed();

        SelectKernelTunnelRoute(vip_prefix);
        EXPECT_FALSE(gRouteOrch->isRouteExists(gVirtualRouterId, vip));
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(vip), 1u);
        EXPECT_TRUE(IsSaiRoutePresent(vip_prefix));
        EXPECT_EQ(GetCrmIpv4RouteUsed(), crm_routes);

        // A DEL and the SET for tun0 handled in one batch must not remove the route twice.
        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        ASSERT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(vip), 0u);
        ProgramRoutes({ { vip_prefix, DEL_COMMAND, {} },
                        { vip_prefix, SET_COMMAND, { { "nexthop", "0.0.0.0" }, { "ifname", "tun0" } } } });
        EXPECT_FALSE(gRouteOrch->isRouteExists(gVirtualRouterId, vip));
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(vip), 1u);

        // Back to active, FRR selects the BGP route again.
        SetAndAssertMuxState(ACTIVE_STATE);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(vip), 0u);
        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        EXPECT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, vip));

        string sai_err;
        EXPECT_FALSE(getSaiFailureStatus(sai_err)) << sai_err;

        ProgramRoute(vip_prefix, "", false);
    }

    // In prefix-route mode MuxOrch has no separate tunnel route to restore, so
    // the SET for tun0 must leave the programmed route in place.
    TEST_F(MuxVipRoutePrefixModeTest, KernelTunnelRouteKeepsRouteOrchRoute)
    {
        const string vip_ip = "10.100.0.20";
        const string vip_prefix = "10.100.0.20/32";
        ProgramRoute(vip_prefix, SERVER_IP1, true);
        ASSERT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));
        ASSERT_TRUE(m_MuxCable->isStandby());
        m_MuxCable->nbr_handler_->neighbors_[IpAddress(vip_ip)] = SAI_NULL_OBJECT_ID;

        SelectKernelTunnelRoute(vip_prefix);
        EXPECT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));

        m_MuxCable->nbr_handler_->neighbors_.erase(IpAddress(vip_ip));
        ProgramRoute(vip_prefix, "", false);
    }

    // Zero-MAC standalone neighbor updates driven through NEIGH_TABLE must not
    // create or delete a SAI route entry owned by RouteOrch, must restore
    // standalone tunnel forwarding if RouteOrch withdraws while the neighbor
    // remains unresolved, and must leave no route behind if the neighbor is
    // deleted from NEIGH_TABLE while RouteOrch still owns the prefix.
    TEST_F(MuxVipRouteCoexistenceTest, StandaloneTunnelRouteSkipsAndRestoresAroundRouteOrchPrefix)
    {
        const string vip_ip = "10.100.0.12";
        const string vip_prefix = "10.100.0.12/32";
        const string deleted_while_owned_ip = "10.100.0.18";
        const string deleted_while_owned_prefix = "10.100.0.18/32";
        const string zero_mac = "00:00:00:00:00:00";
        setSaiFailureStatus(false);

        AddVlanNeighbor(BACKUP_NH_IP, BACKUP_NH_MAC);

        // Case 1: BGP announces VIP -> zero-MAC SET in NEIGH_TABLE -> DEL in
        // NEIGH_TABLE while BGP still owns /32 -> BGP withdraws VIP -> no route remains.
        ProgramRoute(deleted_while_owned_prefix, SERVER_IP1, true);
        ASSERT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(deleted_while_owned_prefix)));

        ProgramVlanNeighbor(deleted_while_owned_ip, zero_mac, true);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(deleted_while_owned_ip)));
        EXPECT_TRUE(m_MuxOrch->isStandaloneTunnelNeighborTracked(IpAddress(deleted_while_owned_ip)));

        ProgramVlanNeighbor(deleted_while_owned_ip, zero_mac, false);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelNeighborTracked(IpAddress(deleted_while_owned_ip)));

        ProgramRoute(deleted_while_owned_prefix, "", false);
        EXPECT_FALSE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(deleted_while_owned_prefix)));
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(deleted_while_owned_ip)));
        EXPECT_FALSE(IsSaiRoutePresent(deleted_while_owned_prefix));

        // Case 2: Withdraw RouteOrch prefix while zero-MAC neighbor is still active
        // in NEIGH_TABLE: standalone tunnel route is installed, steps aside when
        // RouteOrch re-adds the prefix, and leaves no route after DEL + withdraw.
        ProgramRoute(vip_prefix, SERVER_IP1, true);
        ASSERT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));

        ProgramVlanNeighbor(vip_ip, zero_mac, true);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(vip_ip)));

        ProgramRoute(vip_prefix, "", false);
        EXPECT_TRUE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(vip_ip)));
        EXPECT_TRUE(IsSaiRoutePresent(vip_prefix));

        ProgramRoute(vip_prefix, SERVER_IP1, true);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(vip_ip)));

        ProgramVlanNeighbor(vip_ip, zero_mac, false);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelNeighborTracked(IpAddress(vip_ip)));

        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        string sai_err;
        EXPECT_FALSE(getSaiFailureStatus(sai_err)) << sai_err;
        EXPECT_EQ(gRouteOrch->getSyncdRouteNhgKey(gVirtualRouterId, IpPrefix(vip_prefix)),
                  NextHopGroupKey(string(BACKUP_NH_IP) + "@" + VLAN_1000));

        ProgramRoute(vip_prefix, "", false);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(vip_ip)));
        EXPECT_FALSE(IsSaiRoutePresent(vip_prefix));
    }

    template <typename Fn>
    class ScopedSaiFnOverride
    {
    public:
        ScopedSaiFnOverride(Fn &target, Fn &saved_real, Fn replacement, int &fail_counter, int count)
            : m_target(target), m_orig(target), m_fail_counter(fail_counter)
        {
            saved_real = m_orig;
            m_fail_counter = count;
            m_target = replacement;
        }

        ~ScopedSaiFnOverride()
        {
            m_target = m_orig;
            m_fail_counter = 0;
        }

        ScopedSaiFnOverride(const ScopedSaiFnOverride &) = delete;
        ScopedSaiFnOverride &operator=(const ScopedSaiFnOverride &) = delete;

    private:
        Fn &m_target;
        Fn m_orig;
        int &m_fail_counter;
    };

    static sai_remove_route_entry_fn g_real_remove_route_entry = nullptr;
    static int g_fail_next_remove_route_count = 0;
    static sai_status_t FailOnceRemoveRouteEntry(const sai_route_entry_t *route_entry)
    {
        if (g_fail_next_remove_route_count > 0)
        {
            --g_fail_next_remove_route_count;
            return SAI_STATUS_FAILURE;
        }
        return g_real_remove_route_entry(route_entry);
    }

    static sai_create_route_entry_fn g_real_create_route_entry = nullptr;
    static int g_fail_next_create_route_count = 0;
    static sai_status_t FailOnceCreateRouteEntry(
        const sai_route_entry_t *route_entry,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
    {
        if (g_fail_next_create_route_count > 0)
        {
            --g_fail_next_create_route_count;
            return SAI_STATUS_INSUFFICIENT_RESOURCES;
        }
        return g_real_create_route_entry(route_entry, attr_count, attr_list);
    }

    template <typename T>
    class ScopedValueOverride
    {
    public:
        ScopedValueOverride(T &target, T value)
            : m_target(target), m_orig(target)
        {
            m_target = value;
        }

        ~ScopedValueOverride()
        {
            m_target = m_orig;
        }

        ScopedValueOverride(const ScopedValueOverride &) = delete;
        ScopedValueOverride &operator=(const ScopedValueOverride &) = delete;

    private:
        T &m_target;
        T m_orig;
    };

    static sai_bulk_create_route_entry_fn g_real_bulk_create_route_entries = nullptr;
    static int g_throw_on_bulk_create_call = 0;
    static sai_status_t ThrowOnNthBulkCreateRouteEntries(
        uint32_t object_count,
        const sai_route_entry_t *route_entry,
        const uint32_t *attr_count,
        const sai_attribute_t **attr_list,
        sai_bulk_op_error_mode_t mode,
        sai_status_t *object_statuses)
    {
        if (g_throw_on_bulk_create_call > 0 && --g_throw_on_bulk_create_call == 0)
        {
            throw runtime_error("Simulated bulk create route chunk error");
        }
        return g_real_bulk_create_route_entries(
            object_count, route_entry, attr_count, attr_list, mode, object_statuses);
    }

    static sai_bulk_remove_route_entry_fn g_real_bulk_remove_route_entries = nullptr;
    static int g_throw_on_bulk_remove_call = 0;
    static sai_status_t ThrowOnNthBulkRemoveRouteEntries(
        uint32_t object_count,
        const sai_route_entry_t *route_entry,
        sai_bulk_op_error_mode_t mode,
        sai_status_t *object_statuses)
    {
        if (g_throw_on_bulk_remove_call > 0 && --g_throw_on_bulk_remove_call == 0)
        {
            throw runtime_error("Simulated bulk remove route chunk error");
        }
        return g_real_bulk_remove_route_entries(
            object_count, route_entry, mode, object_statuses);
    }

    // If single-entry remove_route() fails transiently during RouteOrch handoff,
    // MuxNbrHandler must keep its tunnel_routes_ marker and RouteOrch must NOT
    // queue a duplicate create into gRouteBulker (which would abort sibling
    // routes in Meta::bulkCreate with SAI_STATUS_NOT_EXECUTED), then recover
    // cleanly on the next doTask() retry.
    TEST_F(MuxVipRouteCoexistenceTest, RetainMuxTunnelRouteMarkerWhenRemoveFailsAndRecoverOnRetry)
    {
        if (IsPrefixBasedMuxNeighbor())
        {
            GTEST_SKIP() << "Host-route mux neighbor test";
        }

        const string vip_ip = "10.100.0.13";
        const string vip_prefix = "10.100.0.13/32";
        const string sibling_prefix = "10.100.0.14/32";
        setSaiFailureStatus(false);

        InjectMuxPortFdb(MacAddress(MAC4));
        AddVlanNeighbor(BACKUP_NH_IP, BACKUP_NH_MAC);
        AddVlanNeighbor(vip_ip, MAC4);
        ASSERT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 1u);

        {
            ScopedSaiFnOverride<sai_remove_route_entry_fn> guard(
                sai_route_api->remove_route_entry,
                g_real_remove_route_entry,
                FailOnceRemoveRouteEntry,
                g_fail_next_remove_route_count,
                1);

            std::deque<KeyOpFieldsValuesTuple> batch = {
                { vip_prefix, SET_COMMAND, { { "nexthop", string(BACKUP_NH_IP) }, { "ifname", string(VLAN_1000) } } },
                { sibling_prefix, SET_COMMAND, { { "nexthop", string(BACKUP_NH_IP) }, { "ifname", string(VLAN_1000) } } },
            };
            ProgramRoutes(batch);
        }

        // First attempt failed remove_route(): vip_prefix deferred without
        // aborting sibling_prefix or triggering SAI_STATUS_NOT_EXECUTED failure.
        string sai_err;
        EXPECT_FALSE(getSaiFailureStatus(sai_err)) << sai_err;
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 1u);
        EXPECT_FALSE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));
        EXPECT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(sibling_prefix)));

        // Next RouteOrch doTask() retries the pending m_toSync entry and succeeds
        auto *saved_tunnel_decap_orch = gTunneldecapOrch;
        gTunneldecapOrch = m_TunnelDecapOrch;
        static_cast<Orch *>(gRouteOrch)->doTask();
        gTunneldecapOrch = saved_tunnel_decap_orch;

        EXPECT_FALSE(getSaiFailureStatus(sai_err)) << sai_err;
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);
        EXPECT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));

        ProgramRoute(vip_prefix, "", false);
        ProgramRoute(sibling_prefix, "", false);
    }

    // If restoring the replacement mux tunnel route fails transiently during
    // RouteOrch DEL withdrawal, RouteOrch deletion still completes while MuxOrch
    // queues the restoration on restore_timer_ and retries only while tunnel
    // forwarding is still required and RouteOrch does not own the prefix.
    TEST_F(MuxVipRouteCoexistenceTest, RetryFailedMuxTunnelRouteRestorationAfterRouteOrchWithdrawal)
    {
        if (IsPrefixBasedMuxNeighbor())
        {
            GTEST_SKIP() << "Host-route mux neighbor test";
        }

        const string vip_ip = "10.100.0.15";
        const string vip_prefix = "10.100.0.15/32";
        const string standalone_ip = "10.100.0.16";
        const string standalone_prefix = "10.100.0.16/32";
        const string zero_mac = "00:00:00:00:00:00";
        setSaiFailureStatus(false);

        InjectMuxPortFdb(MacAddress(MAC4));
        AddVlanNeighbor(BACKUP_NH_IP, BACKUP_NH_MAC);
        AddVlanNeighbor(vip_ip, MAC4);
        ASSERT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 1u);

        // 1. Standby cable neighbor: fail create_route_entry once during withdrawal, then recover on timer tick.
        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        ASSERT_TRUE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));
        ASSERT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);

        {
            ScopedSaiFnOverride<sai_create_route_entry_fn> guard(
                sai_route_api->create_route_entry,
                g_real_create_route_entry,
                FailOnceCreateRouteEntry,
                g_fail_next_create_route_count,
                1);
            ProgramRoute(vip_prefix, "", false);
        }

        EXPECT_FALSE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(vip_prefix)));
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);
        EXPECT_EQ(m_MuxOrch->pending_tunnel_route_restores_.count(IpPrefix(vip_prefix)), 1u);
        EXPECT_TRUE(m_MuxOrch->restore_timer_armed_);

        m_MuxOrch->doTask(*m_MuxOrch->restore_timer_);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 1u);
        EXPECT_TRUE(m_MuxOrch->pending_tunnel_route_restores_.empty());
        EXPECT_FALSE(m_MuxOrch->restore_timer_armed_);

        // 2. Guard: if RouteOrch re-adds the prefix (or mux switches Active) before timer fires, do not restore.
        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        {
            ScopedSaiFnOverride<sai_create_route_entry_fn> guard(
                sai_route_api->create_route_entry,
                g_real_create_route_entry,
                FailOnceCreateRouteEntry,
                g_fail_next_create_route_count,
                1);
            ProgramRoute(vip_prefix, "", false);
        }
        ASSERT_EQ(m_MuxOrch->pending_tunnel_route_restores_.count(IpPrefix(vip_prefix)), 1u);

        ProgramRoute(vip_prefix, BACKUP_NH_IP, true);
        EXPECT_TRUE(m_MuxOrch->pending_tunnel_route_restores_.empty());
        m_MuxOrch->doTask(*m_MuxOrch->restore_timer_);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);

        {
            ScopedSaiFnOverride<sai_create_route_entry_fn> guard(
                sai_route_api->create_route_entry,
                g_real_create_route_entry,
                FailOnceCreateRouteEntry,
                g_fail_next_create_route_count,
                1);
            ProgramRoute(vip_prefix, "", false);
        }
        ASSERT_EQ(m_MuxOrch->pending_tunnel_route_restores_.count(IpPrefix(vip_prefix)), 1u);

        SetAndAssertMuxState(ACTIVE_STATE);
        m_MuxOrch->doTask(*m_MuxOrch->restore_timer_);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(vip_prefix)), 0u);
        EXPECT_TRUE(m_MuxOrch->pending_tunnel_route_restores_.empty());
        SetAndAssertMuxState(STANDBY_STATE);

        // 3. Standalone zero-MAC neighbor: fail create_route_entry once during withdrawal, then recover on timer tick.
        ProgramRoute(standalone_prefix, BACKUP_NH_IP, true);
        ProgramVlanNeighbor(standalone_ip, zero_mac, true);
        ASSERT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(standalone_ip)));

        {
            ScopedSaiFnOverride<sai_create_route_entry_fn> guard(
                sai_route_api->create_route_entry,
                g_real_create_route_entry,
                FailOnceCreateRouteEntry,
                g_fail_next_create_route_count,
                1);
            ProgramRoute(standalone_prefix, "", false);
        }

        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(standalone_ip)));
        EXPECT_EQ(m_MuxOrch->pending_tunnel_route_restores_.count(IpPrefix(standalone_prefix)), 1u);

        m_MuxOrch->doTask(*m_MuxOrch->restore_timer_);
        EXPECT_TRUE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(standalone_ip)));
        EXPECT_TRUE(m_MuxOrch->pending_tunnel_route_restores_.empty());

        ProgramVlanNeighbor(standalone_ip, zero_mac, false);
        EXPECT_FALSE(m_MuxOrch->isStandaloneTunnelRouteInstalled(IpAddress(standalone_ip)));
        EXPECT_FALSE(IsSaiRoutePresent(standalone_prefix));
    }

    // In non-WarmStart runtime, if another orchestrator (e.g. IntfsOrch IP2ME or
    // VNetRouteOrch) already owns a /32 SAI route outside RouteOrch::m_syncdRoutes,
    // MuxOrch must not claim ownership on SAI_STATUS_ITEM_ALREADY_EXISTS or
    // delete that route on Standby -> Active transitions.
    TEST_F(MuxVipRouteCoexistenceTest, DoNotClaimPreExistingRouteOwnedByAnotherOrch)
    {
        if (IsPrefixBasedMuxNeighbor())
        {
            GTEST_SKIP() << "Host-route mux neighbor test";
        }

        const string ext_ip = "10.100.0.17";
        const string ext_prefix = "10.100.0.17/32";
        setSaiFailureStatus(false);

        sai_route_entry_t ext_route{};
        ext_route.switch_id = gSwitchId;
        ext_route.vr_id = gVirtualRouterId;
        copy(ext_route.destination, IpPrefix(ext_prefix));
        subnet(ext_route.destination, ext_route.destination);

        sai_attribute_t route_attr{};
        route_attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        route_attr.value.s32 = SAI_PACKET_ACTION_TRAP;
        ASSERT_EQ(sai_route_api->create_route_entry(&ext_route, 1, &route_attr), SAI_STATUS_SUCCESS);
        ASSERT_FALSE(gRouteOrch->isRouteExists(gVirtualRouterId, IpPrefix(ext_prefix)));

        InjectMuxPortFdb(MacAddress(MAC4));
        AddVlanNeighbor(ext_ip, MAC4);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(ext_prefix)), 0u);

        SetAndAssertMuxState(ACTIVE_STATE);
        SetAndAssertMuxState(STANDBY_STATE);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(ext_prefix)), 0u);
        SetAndAssertMuxState(ACTIVE_STATE);

        sai_attribute_t query_attr{};
        query_attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        EXPECT_EQ(sai_route_api->get_route_entry_attribute(&ext_route, 1, &query_attr), SAI_STATUS_SUCCESS);
        EXPECT_EQ(query_attr.value.s32, SAI_PACKET_ACTION_TRAP);

        EXPECT_EQ(sai_route_api->remove_route_entry(&ext_route), SAI_STATUS_SUCCESS);
    }

    // When EntityBulker::flush() splits mux tunnel route creates or removes
    // across multiple max_bulk_size chunks and throws on a later chunk,
    // completed earlier chunks must be reconciled into tunnel_routes_ and CRM
    // counters before rethrowing so rollbackStateChange() cleans up or restores
    // the partially flushed SAI routes cleanly.
    TEST_F(MuxVipRouteCoexistenceTest, ReconcilePartialBulkFlushOnExceptionDuringRollback)
    {
        if (IsPrefixBasedMuxNeighbor())
        {
            GTEST_SKIP() << "Host-route mux neighbor test";
        }

        const string neigh1_ip = "10.100.0.21";
        const string neigh1_prefix = "10.100.0.21/32";
        const string neigh2_ip = "10.100.0.22";
        const string neigh2_prefix = "10.100.0.22/32";
        setSaiFailureStatus(false);

        InjectMuxPortFdb(MacAddress(MAC4));
        AddVlanNeighbor(neigh1_ip, MAC4);
        AddVlanNeighbor(neigh2_ip, MAC4);
        ASSERT_GE(m_MuxCable->nbr_handler_->neighbors_.size(), 2u);

        // 1. Active -> Standby: chunk 1 bulk create succeeds, chunk 2 throws -> rollback to Active removes chunk 1 route.
        SetAndAssertMuxState(ACTIVE_STATE);
        ASSERT_TRUE(m_MuxCable->nbr_handler_->tunnel_routes_.empty());
        ASSERT_FALSE(IsSaiRoutePresent(neigh1_prefix));
        ASSERT_FALSE(IsSaiRoutePresent(neigh2_prefix));
        const uint32_t crm_active_baseline = GetCrmIpv4RouteUsed();

        {
            ScopedValueOverride<size_t> bulk_size_guard(
                m_MuxCable->nbr_handler_->gRouteBulker.max_bulk_size, 1);
            ScopedSaiFnOverride<sai_bulk_create_route_entry_fn> create_guard(
                m_MuxCable->nbr_handler_->gRouteBulker.create_entries,
                g_real_bulk_create_route_entries,
                ThrowOnNthBulkCreateRouteEntries,
                g_throw_on_bulk_create_call,
                2);
            SetMuxStateFromAppDb(STANDBY_STATE);
        }

        EXPECT_EQ(ACTIVE_STATE, m_MuxCable->getState());
        EXPECT_TRUE(m_MuxCable->nbr_handler_->tunnel_routes_.empty());
        EXPECT_FALSE(IsSaiRoutePresent(neigh1_prefix));
        EXPECT_FALSE(IsSaiRoutePresent(neigh2_prefix));
        EXPECT_EQ(GetCrmIpv4RouteUsed(), crm_active_baseline);

        // 2. Standby -> Active: chunk 1 bulk remove succeeds, chunk 2 throws -> rollback to Standby restores chunk 1 route.
        SetAndAssertMuxState(STANDBY_STATE);
        const size_t expected_standby_routes = m_MuxCable->nbr_handler_->tunnel_routes_.size();
        ASSERT_GE(expected_standby_routes, 2u);
        ASSERT_TRUE(IsSaiRoutePresent(neigh1_prefix));
        ASSERT_TRUE(IsSaiRoutePresent(neigh2_prefix));
        const uint32_t crm_standby_baseline = GetCrmIpv4RouteUsed();

        {
            ScopedValueOverride<size_t> bulk_size_guard(
                m_MuxCable->nbr_handler_->gRouteBulker.max_bulk_size, 1);
            ScopedSaiFnOverride<sai_bulk_remove_route_entry_fn> remove_guard(
                m_MuxCable->nbr_handler_->gRouteBulker.remove_entries,
                g_real_bulk_remove_route_entries,
                ThrowOnNthBulkRemoveRouteEntries,
                g_throw_on_bulk_remove_call,
                2);
            SetMuxStateFromAppDb(ACTIVE_STATE);
        }

        EXPECT_EQ(STANDBY_STATE, m_MuxCable->getState());
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.size(), expected_standby_routes);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(neigh1_prefix)), 1u);
        EXPECT_EQ(m_MuxCable->nbr_handler_->tunnel_routes_.count(IpPrefix(neigh2_prefix)), 1u);
        EXPECT_TRUE(IsSaiRoutePresent(neigh1_prefix));
        EXPECT_TRUE(IsSaiRoutePresent(neigh2_prefix));
        EXPECT_EQ(GetCrmIpv4RouteUsed(), crm_standby_baseline);
    }
}
