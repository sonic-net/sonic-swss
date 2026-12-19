#define private public // make Directory::m_values available to clean it.
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
/* Reach NhgOrch's cached capability flags so the truncation fallback (protection
 * indicated but unsupported) can be exercised; the probe reads SAI metadata,
 * which this fixture does not mock. */
#define private public
#include "nhgorch.h"
#undef private
#include "ut_helper.h"
#include "mock_orchagent_main.h"
#include "swssnet.h"
#include "mock_table.h"
#include "mock_response_publisher.h"
#include "mock_sai_api.h"
#include "bulker.h"
#include "json.h"
#include "notifier.h"
#include "swssnet.h"

extern string gMySwitchType;
extern redisReply *mockReply;
extern bool gEnableFibSuppress;

extern std::unique_ptr<MockResponsePublisher> gMockResponsePublisher;

using ::testing::_;

EXTERN_MOCK_FNS

namespace routeorch_test
{
    using namespace std;
    using ::testing::SetArrayArgument;
    using ::testing::Return;
    using ::testing::DoAll;

    static bool stateRouteStateFieldExists(swss::DBConnector* state_db,
                                       const std::string& prefix)
    {
        Table stateRoute(state_db, "ROUTE_TABLE");
        std::vector<FieldValueTuple> fvs;
        stateRoute.get(prefix, fvs);
        for (const auto &fv : fvs)
            if (fvField(fv) == "state")
                return true;
        return false;
    }

    static bool waitStateRouteState(swss::DBConnector* state_db,
                                const std::string& prefix,
                                const std::string& want,
                                int attempts = 30)
    {
        Table stateRoute(state_db, "ROUTE_TABLE");
        for (int i = 0; i < attempts; ++i)
        {
            std::vector<FieldValueTuple> fvs;
            stateRoute.get(prefix, fvs);
            for (const auto &fv : fvs)
                if (fvField(fv) == "state" && fvValue(fv) == want)
                    return true;

            // Let orch process any pending work again
            static_cast<Orch *>(gRouteOrch)->doTask();
        }
        return false;
    }

    DEFINE_SAI_API_MOCK_SPECIFY_ENTRY_WITH_SET(route, route);
    // Mock next hop group generic API to control NHG creation behavior
    DEFINE_SAI_GENERIC_API_MOCK(next_hop_group, next_hop_group);

    shared_ptr<swss::DBConnector> m_app_db;
    shared_ptr<swss::DBConnector> m_config_db;
    shared_ptr<swss::DBConnector> m_state_db;
    shared_ptr<swss::DBConnector> m_chassis_app_db;

    int create_route_count = 0;
    /* Called for each route entry the bulk create or remove is handed, when set */
    std::function<void(const sai_route_entry_t &)> create_route_probe;
    std::function<void(const sai_route_entry_t &)> remove_route_probe;
    int set_route_count = 0;
    int remove_route_count = 0;
    int sai_fail_count = 0;
    int drop_set_count = 0;

    // Count single and bulk next hop group member calls
    int single_nhgm_create_count = 0;
    int single_nhgm_remove_count = 0;
    int bulk_nhgm_create_count = 0;
    int bulk_nhgm_remove_count = 0;
    sai_create_next_hop_group_member_fn old_create_next_hop_group_member = nullptr;
    sai_remove_next_hop_group_member_fn old_remove_next_hop_group_member = nullptr;
    sai_bulk_object_create_fn old_create_next_hop_group_members = nullptr;
    sai_bulk_object_remove_fn old_remove_next_hop_group_members = nullptr;

    // Partial bulk failure: entry 0 runs, entry 1 returns this status, the rest are not executed
    sai_status_t bulk_nhgm_fail_status = SAI_STATUS_SUCCESS;
    // Returned by single member creates retrying the entry that failed in the last bulk create
    sai_status_t single_nhgm_create_fail_status = SAI_STATUS_SUCCESS;
    // Next hop of each entry in the last bulk create, and members of the last bulk remove
    std::vector<sai_object_id_t> bulk_nhgm_create_nh_ids;
    std::vector<sai_object_id_t> bulk_nhgm_remove_ids;

    sai_status_t _ut_stub_create_next_hop_group_members(
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t object_count,
        _In_ const uint32_t *attr_count,
        _In_ const sai_attribute_t **attr_list,
        _In_ sai_bulk_op_error_mode_t mode,
        _Out_ sai_object_id_t *object_id,
        _Out_ sai_status_t *object_statuses)
    {
        bulk_nhgm_create_count++;
        bulk_nhgm_create_nh_ids.clear();
        for (uint32_t i = 0; i < object_count; i++)
        {
            for (uint32_t j = 0; j < attr_count[i]; j++)
            {
                if (attr_list[i][j].id == SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID)
                {
                    bulk_nhgm_create_nh_ids.push_back(attr_list[i][j].value.oid);
                }
            }
        }
        if (bulk_nhgm_fail_status == SAI_STATUS_SUCCESS || object_count < 2)
        {
            return old_create_next_hop_group_members(switch_id, object_count, attr_count, attr_list, mode,
                                                     object_id, object_statuses);
        }
        old_create_next_hop_group_members(switch_id, 1, attr_count, attr_list, mode, object_id, object_statuses);
        for (uint32_t i = 1; i < object_count; i++)
        {
            object_id[i] = SAI_NULL_OBJECT_ID;
            object_statuses[i] = (i == 1) ? bulk_nhgm_fail_status : SAI_STATUS_NOT_EXECUTED;
        }
        return bulk_nhgm_fail_status;
    }

    sai_status_t _ut_stub_remove_next_hop_group_members(
        _In_ uint32_t object_count,
        _In_ const sai_object_id_t *object_id,
        _In_ sai_bulk_op_error_mode_t mode,
        _Out_ sai_status_t *object_statuses)
    {
        bulk_nhgm_remove_count++;
        bulk_nhgm_remove_ids.assign(object_id, object_id + object_count);
        if (bulk_nhgm_fail_status == SAI_STATUS_SUCCESS || object_count < 2)
        {
            return old_remove_next_hop_group_members(object_count, object_id, mode, object_statuses);
        }
        old_remove_next_hop_group_members(1, object_id, mode, object_statuses);
        for (uint32_t i = 1; i < object_count; i++)
        {
            object_statuses[i] = (i == 1) ? bulk_nhgm_fail_status : SAI_STATUS_NOT_EXECUTED;
        }
        return bulk_nhgm_fail_status;
    }

    sai_status_t _ut_stub_create_next_hop_group_member(
        _Out_ sai_object_id_t *next_hop_group_member_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
    {
        single_nhgm_create_count++;
        if (single_nhgm_create_fail_status != SAI_STATUS_SUCCESS)
        {
            for (uint32_t i = 0; i < attr_count; i++)
            {
                if (attr_list[i].id == SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID &&
                    bulk_nhgm_create_nh_ids.size() > 1 &&
                    attr_list[i].value.oid == bulk_nhgm_create_nh_ids[1])
                {
                    return single_nhgm_create_fail_status;
                }
            }
        }
        return old_create_next_hop_group_member(next_hop_group_member_id, switch_id, attr_count, attr_list);
    }

    sai_status_t _ut_stub_remove_next_hop_group_member(
        _In_ sai_object_id_t next_hop_group_member_id)
    {
        single_nhgm_remove_count++;
        return old_remove_next_hop_group_member(next_hop_group_member_id);
    }

    void hookSingleNhgMemberApis()
    {
        single_nhgm_create_count = 0;
        single_nhgm_remove_count = 0;
        bulk_nhgm_create_count = 0;
        bulk_nhgm_remove_count = 0;
        bulk_nhgm_fail_status = SAI_STATUS_SUCCESS;
        single_nhgm_create_fail_status = SAI_STATUS_SUCCESS;
        old_create_next_hop_group_member = sai_next_hop_group_api->create_next_hop_group_member;
        old_remove_next_hop_group_member = sai_next_hop_group_api->remove_next_hop_group_member;
        // The member bulker copied the bulk API pointers at construction, so hook its copies
        old_create_next_hop_group_members = gRouteOrch->gNextHopGroupMemberBulker.create_entries;
        old_remove_next_hop_group_members = gRouteOrch->gNextHopGroupMemberBulker.remove_entries;
        sai_next_hop_group_api->create_next_hop_group_member = _ut_stub_create_next_hop_group_member;
        sai_next_hop_group_api->remove_next_hop_group_member = _ut_stub_remove_next_hop_group_member;
        gRouteOrch->gNextHopGroupMemberBulker.create_entries = _ut_stub_create_next_hop_group_members;
        gRouteOrch->gNextHopGroupMemberBulker.remove_entries = _ut_stub_remove_next_hop_group_members;
    }

    void unhookSingleNhgMemberApis()
    {
        sai_next_hop_group_api->create_next_hop_group_member = old_create_next_hop_group_member;
        sai_next_hop_group_api->remove_next_hop_group_member = old_remove_next_hop_group_member;
        gRouteOrch->gNextHopGroupMemberBulker.create_entries = old_create_next_hop_group_members;
        gRouteOrch->gNextHopGroupMemberBulker.remove_entries = old_remove_next_hop_group_members;
        bulk_nhgm_fail_status = SAI_STATUS_SUCCESS;
        single_nhgm_create_fail_status = SAI_STATUS_SUCCESS;
    }

    // FdbOrch observes port oper state changes and needs MlagOrch
    struct MlagOrchScope
    {
        MlagOrchScope()
        {
            vector<string> mlag_tables = { CFG_MCLAG_TABLE_NAME, CFG_MCLAG_INTF_TABLE_NAME };
            gMlagOrch = new MlagOrch(m_config_db.get(), mlag_tables);
        }
        ~MlagOrchScope()
        {
            delete gMlagOrch;
            gMlagOrch = nullptr;
        }
    };

    // Route 9.9.9.0/24 over 10.0.0.3@Ethernet0 and 12.0.0.2@Ethernet12 (one next hop per port)
    NextHopGroupKey addTwoPortEcmpRoute()
    {
        Table intfTable = Table(m_app_db.get(), APP_INTF_TABLE_NAME);
        intfTable.set("Ethernet12", { {"NULL", "NULL" },
                                      {"mac_addr", "00:00:00:00:00:00" }});
        intfTable.set("Ethernet12:12.0.0.1/24", { { "scope", "global" },
                                                  { "family", "IPv4" }});
        gIntfsOrch->addExistingData(&intfTable);
        static_cast<Orch *>(gIntfsOrch)->doTask();
        // APPL_DB outlives the test; later fixtures reload whole tables with addExistingData()
        intfTable.del("Ethernet12:12.0.0.1/24");
        intfTable.del("Ethernet12");

        Table neighborTable = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        neighborTable.set("Ethernet12:12.0.0.2", { {"neigh", "00:00:0c:00:00:02"},
                                                   {"family", "IPv4" }});
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();
        neighborTable.del("Ethernet12:12.0.0.2");

        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"9.9.9.0/24", "SET",
                           {{"ifname", "Ethernet0,Ethernet12"},
                            {"nexthop", "10.0.0.3,12.0.0.2"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        return NextHopGroupKey("10.0.0.3@Ethernet0,12.0.0.2@Ethernet12");
    }

    // Deliver one port_state_change notification carrying all given ports to PortsOrch
    void sendPortStateNotification(const vector<pair<sai_object_id_t, sai_port_oper_status_t>> &states)
    {
        vector<sai_port_oper_status_notification_t> ntf(states.size());
        for (size_t i = 0; i < states.size(); i++)
        {
            memset(&ntf[i], 0, sizeof(ntf[i]));
            ntf[i].port_id = states[i].first;
            ntf[i].port_state = states[i].second;
        }
        std::string data = sai_serialize_port_oper_status_ntf((uint32_t)ntf.size(), ntf.data());
        std::vector<FieldValueTuple> notifyValues = { FieldValueTuple("port_state_change", data) };
        std::string msg = swss::JSon::buildJson(notifyValues);

        mockReply = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->type = REDIS_REPLY_ARRAY;
        mockReply->elements = 3; // REDIS_PUBLISH_MESSAGE_ELEMNTS
        mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
        mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[2]->type = REDIS_REPLY_STRING;
        mockReply->element[2]->str = (char *)calloc(1, msg.length() + 1);
        memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());

        auto exec = static_cast<Notifier *>(gPortsOrch->getExecutor("PORT_STATUS_NOTIFICATIONS"));
        auto consumer = exec->getNotificationConsumer();
        consumer->readData();
        gPortsOrch->doTask(*consumer);
        mockReply = nullptr;
    }
    sai_status_t set_route_fail_status = SAI_STATUS_SUCCESS;
    // When set, route creates for this prefix fail with create_route_fail_status.
    std::string create_route_fail_prefix;
    sai_status_t create_route_fail_status = SAI_STATUS_SUCCESS;

    // sai_route_api_t ut_sai_route_api;
    sai_route_api_t *pold_sai_route_api;

    sai_bulk_create_route_entry_fn              old_create_route_entries;
    sai_bulk_remove_route_entry_fn              old_remove_route_entries;
    sai_bulk_set_route_entry_attribute_fn       old_set_route_entries_attribute;

    sai_status_t _ut_stub_sai_bulk_create_route_entry(
        _In_ uint32_t object_count,
        _In_ const sai_route_entry_t *route_entry,
        _In_ const uint32_t *attr_count,
        _In_ const sai_attribute_t **attr_list,
        _In_ sai_bulk_op_error_mode_t mode,
        _Out_ sai_status_t *object_statuses)
    {
        create_route_count++;
        for (uint32_t i = 0; create_route_probe && i < object_count; i++)
        {
            create_route_probe(route_entry[i]);
        }
        if (create_route_fail_prefix.empty())
        {
            return old_create_route_entries(object_count, route_entry, attr_count, attr_list, mode, object_statuses);
        }

        std::vector<sai_route_entry_t> entries;
        std::vector<uint32_t> counts;
        std::vector<const sai_attribute_t *> attrs;
        std::vector<uint32_t> index;
        for (uint32_t i = 0; i < object_count; i++)
        {
            IpPrefix prefix(sai_serialize_ip_prefix(route_entry[i].destination));
            if (prefix.to_string() == create_route_fail_prefix)
            {
                object_statuses[i] = create_route_fail_status;
                continue;
            }
            entries.push_back(route_entry[i]);
            counts.push_back(attr_count[i]);
            attrs.push_back(attr_list[i]);
            index.push_back(i);
        }
        if (!entries.empty())
        {
            std::vector<sai_status_t> statuses(entries.size());
            old_create_route_entries((uint32_t)entries.size(), entries.data(), counts.data(),
                                     attrs.data(), mode, statuses.data());
            for (size_t j = 0; j < index.size(); j++)
            {
                object_statuses[index[j]] = statuses[j];
            }
        }
        return create_route_fail_status;
    }

    sai_status_t _ut_stub_sai_bulk_remove_route_entry(
        _In_ uint32_t object_count,
        _In_ const sai_route_entry_t *route_entry,
        _In_ sai_bulk_op_error_mode_t mode,
        _Out_ sai_status_t *object_statuses)
    {
        remove_route_count++;
        for (uint32_t i = 0; remove_route_probe && i < object_count; i++)
        {
            remove_route_probe(route_entry[i]);
        }
        return old_remove_route_entries(object_count, route_entry, mode, object_statuses);
    }

    sai_status_t _ut_stub_sai_bulk_set_route_entry_attribute(
        _In_ uint32_t object_count,
        _In_ const sai_route_entry_t *route_entry,
        _In_ const sai_attribute_t *attr_list,
        _In_ sai_bulk_op_error_mode_t mode,
        _Out_ sai_status_t *object_statuses)
    {
        set_route_count++;

        if (set_route_fail_status != SAI_STATUS_SUCCESS)
        {
            for (uint32_t i = 0; i < object_count; i++)
            {
                object_statuses[i] = set_route_fail_status;
            }
            return set_route_fail_status;
        }

        // Make sure there is not conflict settings
        bool drop = false;
        bool valid_nexthop = false;
        for (uint32_t i = 0; i < object_count; i++)
        {
            if (route_entry[i].destination.mask.ip4 == 0)
            {
                if (attr_list[i].id == SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION)
                {
                    drop = (attr_list[i].value.s32 == SAI_PACKET_ACTION_DROP);
                }
                else if (attr_list[i].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                {
                    valid_nexthop = (attr_list[i].value.oid != SAI_NULL_OBJECT_ID);
                }
            }
        }

        if(drop) {
            drop_set_count++;
        }

        // Drop and a valid nexthop can not be provided for the same prefix
        if (drop && valid_nexthop)
            sai_fail_count++;

        return old_set_route_entries_attribute(object_count, route_entry, attr_list, mode, object_statuses);
    }

    struct RouteOrchTest : public ::testing::Test
    {
        FlexCounterOrch *m_flexCounterOrch = nullptr;
        EvpnNvoOrch *m_evpnNvoOrch = nullptr;
        MuxOrch *m_muxOrch = nullptr;

        RouteOrchTest()
        {
        }

        void SetUp() override
        {
            ASSERT_EQ(sai_route_api, nullptr);
            map<string, string> profile = {
                { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
            };

            ut_helper::initSaiApi(profile);

            INIT_SAI_API_MOCK(route);
            INIT_SAI_API_MOCK(next_hop_group);
            MockSaiApis();

            // Hack the route create function
            old_create_route_entries = sai_route_api->create_route_entries;
            old_remove_route_entries = sai_route_api->remove_route_entries;
            old_set_route_entries_attribute = sai_route_api->set_route_entries_attribute;

            pold_sai_route_api = sai_route_api;
            sai_route_api = &ut_sai_route_api;

            sai_route_api->create_route_entries = _ut_stub_sai_bulk_create_route_entry;
            sai_route_api->remove_route_entries = _ut_stub_sai_bulk_remove_route_entry;
            sai_route_api->set_route_entries_attribute = _ut_stub_sai_bulk_set_route_entry_attribute;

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
            gDirectory.set(gPortsOrch);

            TableConnector appDbDfTable(m_app_db.get(), "EVPN_DF_TABLE");
            TableConnector confDbEvpnEsTable(m_config_db.get(), "EVPN_ETHERNET_SEGMENT");

            vector<TableConnector> evpn_df_es_table_connectors = {
                appDbDfTable,
                confDbEvpnEsTable,
            };

            gEvpnMhOrch = new EvpnMhOrch(evpn_df_es_table_connectors);
            gDirectory.set(gEvpnMhOrch);

            vector<string> flex_counter_tables = {
                CFG_FLEX_COUNTER_TABLE_NAME
            };
            m_flexCounterOrch = new FlexCounterOrch(m_config_db.get(), flex_counter_tables);
            gDirectory.set(m_flexCounterOrch);

            static const  vector<string> route_pattern_tables = {
                CFG_FLOW_COUNTER_ROUTE_PATTERN_TABLE_NAME,
            };
            gFlowCounterRouteOrch = new FlowCounterRouteOrch(m_config_db.get(), route_pattern_tables);
            gDirectory.set(gFlowCounterRouteOrch);

            ASSERT_EQ(gVrfOrch, nullptr);
            gVrfOrch = new VRFOrch(m_app_db.get(), APP_VRF_TABLE_NAME, m_state_db.get(), STATE_VRF_OBJECT_TABLE_NAME);
            gDirectory.set(gVrfOrch);

            m_evpnNvoOrch = new EvpnNvoOrch(m_app_db.get(), APP_VXLAN_EVPN_NVO_TABLE_NAME);
            gDirectory.set(m_evpnNvoOrch);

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
            m_muxOrch = new MuxOrch(m_config_db.get(), mux_tables, gTunneldecapOrch, gNeighOrch, gFdbOrch);
            gDirectory.set(m_muxOrch);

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

            Table intfTable = Table(m_app_db.get(), APP_INTF_TABLE_NAME);
            intfTable.set("Loopback0", { {"NULL", "NULL" },
                                         {"mac_addr", "00:00:00:00:00:00" }});
            intfTable.set("Loopback0:10.1.0.32/32", { { "scope", "global" },
                                                      { "family", "IPv4" }});
            intfTable.set("Ethernet0", { {"NULL", "NULL" },
                                         {"mac_addr", "00:00:00:00:00:00" }});
            intfTable.set("Ethernet0:10.0.0.1/24", { { "scope", "global" },
                                                     { "family", "IPv4" }});
            intfTable.set("Ethernet4", { {"NULL", "NULL" },
                                         {"mac_addr", "00:00:00:00:00:00" }});
            intfTable.set("Ethernet4:11.0.0.1/32", { { "scope", "global" },
                                                     { "family", "IPv4" }});
            intfTable.set("Ethernet8", { {"NULL", "NULL" },
                                         {"vrf_name", "Vrf1"},
                                         {"mac_addr", "00:00:00:00:00:00" }});
            intfTable.set("Ethernet8:20.0.0.1/24", { { "scope", "global" },
                                                     { "family", "IPv4" }});
            gIntfsOrch->addExistingData(&intfTable);
            static_cast<Orch *>(gIntfsOrch)->doTask();

            Table neighborTable = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);

            map<string, string> neighborIp2Mac = {{"10.0.0.2", "00:00:0a:00:00:02" },
                                                  {"10.0.0.3", "00:00:0a:00:00:03" } };
            neighborTable.set("Ethernet0:10.0.0.2", { {"neigh", neighborIp2Mac["10.0.0.2"]},
                                                      {"family", "IPv4" }});
            neighborTable.set("Ethernet0:10.0.0.3", { {"neigh", neighborIp2Mac["10.0.0.3"]},
                                                      {"family", "IPv4" }});
            gNeighOrch->addExistingData(&neighborTable);
            static_cast<Orch *>(gNeighOrch)->doTask();

            Table routeTable = Table(m_app_db.get(), APP_ROUTE_TABLE_NAME);
            routeTable.set("1.1.1.0/24", { {"ifname", "Ethernet0" },
                                           {"nexthop", "10.0.0.2" }});
            routeTable.set("0.0.0.0/0", { {"ifname", "Ethernet0" },
                                           {"nexthop", "10.0.0.2" }});
            gRouteOrch->addExistingData(&routeTable);
            static_cast<Orch *>(gRouteOrch)->doTask();
        }

        void TearDown() override
        {
            gEnableFibSuppress = false;

            RestoreSaiApis();
            DEINIT_SAI_API_MOCK(route);
            DEINIT_SAI_API_MOCK(next_hop_group);

            gDirectory.m_values.clear();

            delete gSwitchOrch;
            gSwitchOrch = nullptr;

            delete gVrfOrch;
            gVrfOrch = nullptr;

            delete gIntfsOrch;
            gIntfsOrch = nullptr;

            delete gSrv6Orch;
            gSrv6Orch = nullptr;

            delete gNeighOrch;
            gNeighOrch = nullptr;

            delete gTunneldecapOrch;
            gTunneldecapOrch = nullptr;

            delete gFdbOrch;
            gFdbOrch = nullptr;

            delete gFgNhgOrch;
            gFgNhgOrch = nullptr;

            delete gNhgOrch;
            gNhgOrch = nullptr;

            delete gFlowCounterRouteOrch;
            gFlowCounterRouteOrch = nullptr;

            delete gRouteOrch;
            gRouteOrch = nullptr;

            delete gPortsOrch;
            gPortsOrch = nullptr;

            delete gBufferOrch;
            gBufferOrch = nullptr;

            delete gEvpnMhOrch;
            gEvpnMhOrch = nullptr;

            delete m_muxOrch;
            m_muxOrch = nullptr;

            delete m_evpnNvoOrch;
            m_evpnNvoOrch = nullptr;

            delete m_flexCounterOrch;
            m_flexCounterOrch = nullptr;

            /* Last: orch destructors decrement CRM counters, so gCrmOrch must
             * outlive every one of them. */
            delete gCrmOrch;
            gCrmOrch = nullptr;

            sai_route_api = pold_sai_route_api;
            ut_helper::uninitSaiApi();
        }
    };

    TEST_F(RouteOrchTest, RouteOrchTempRouteUniformSelection)
    {
        // --- Step 1: Setup resolved neighbors ---
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);

        std::map<std::string, std::string> neighborIp2Mac = {
            {"10.0.0.4", "00:00:0a:00:00:04"},
            {"10.0.0.5", "00:00:0a:00:00:05"},
            {"10.0.0.6", "00:00:0a:00:00:06"}
        };

        // Use Ethernet0 which is already configured with 10.0.0.1/24
        neighborTable.set("Ethernet0:10.0.0.4", {{"neigh", neighborIp2Mac["10.0.0.4"]}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.5", {{"neigh", neighborIp2Mac["10.0.0.5"]}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.6", {{"neigh", neighborIp2Mac["10.0.0.6"]}, {"family", "IPv4"}});

        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 2: Prepare NextHopGroupKey ---
        NextHopGroupKey nhg_key("10.0.0.4,10.0.0.5,10.0.0.6");

        // --- Step 3: Capture programmed nexthop IDs ---
        std::set<sai_object_id_t> programmed_nh_oids;

        EXPECT_CALL(*mock_sai_route_api,
                    create_route_entries(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillRepeatedly(::testing::Invoke(
                [&](uint32_t object_count,
                    const sai_route_entry_t * /*route_entries*/,
                    const uint32_t *attr_count,
                    const sai_attribute_t **attr_list,
                    sai_bulk_op_error_mode_t /*mode*/,
                    sai_status_t *object_statuses) -> sai_status_t
                {
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        for (uint32_t j = 0; j < attr_count[i]; ++j)
                        {
                            if (attr_list[i][j].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                            {
                                // Mark the NEXT_HOP_ID as programmed
                                programmed_nh_oids.insert(attr_list[i][j].value.oid);
                            }
                        }
                        // **Simulate success** so addTempRoute thinks the route was installed
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        // --- Step 4: Run 100 iterations ---
        constexpr int kIterations = 100;
        for (int i = 0; i < kIterations; ++i)
        {
            RouteBulkContext ctx("3.3.3.0/24", true);
            ctx.vrf_id = gVirtualRouterId;
            ctx.ip_prefix = IpPrefix("3.3.3.0/24");
            gRouteOrch->addTempRoute(ctx, nhg_key);

            // Flush the bulker to trigger SAI API calls
            gRouteOrch->gRouteBulker.flush();
        }

        // --- Step 5: Verify at least 3 distinct next hops were picked ---
        ASSERT_GE(programmed_nh_oids.size(), 3u);

    }

    TEST_F(RouteOrchTest, NhgOrchTempNhgUniformSelection)
    {
        // Test NhgOrch::createTempNhg() randomization
        // This covers the MT19937 randomization code in nhgorch.cpp

        // --- Step 1: Setup resolved neighbors ---
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);

        std::map<std::string, std::string> neighborIp2Mac = {
            {"10.0.0.7", "00:00:0a:00:00:07"},
            {"10.0.0.8", "00:00:0a:00:00:08"},
            {"10.0.0.9", "00:00:0a:00:00:09"}
        };

        neighborTable.set("Ethernet0:10.0.0.7", {{"neigh", neighborIp2Mac["10.0.0.7"]}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.8", {{"neigh", neighborIp2Mac["10.0.0.8"]}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.9", {{"neigh", neighborIp2Mac["10.0.0.9"]}, {"family", "IPv4"}});

        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 2: Create NextHopGroupKey with 3 next hops ---
        NextHopGroupKey nhg_key("10.0.0.7,10.0.0.8,10.0.0.9");

        // --- Step 3: Call createTempNhg() 100 times and collect selected NHs ---
        std::set<std::string> selected_nhs;
        constexpr int kIterations = 100;
        
        for (int i = 0; i < kIterations; ++i)
        {
            NextHopGroup temp_nhg = gNhgOrch->createTempNhg(nhg_key);
            
            // Get the single NH that was selected
            const auto nhs = temp_nhg.getNhgKey().getNextHops();
            ASSERT_EQ(nhs.size(), 1u); // Temp NHG should have exactly one NH
            
            // Record which NH was selected
            selected_nhs.insert(nhs.begin()->to_string());
        }

        // --- Step 4: Verify at least 3 distinct next hops were selected ---
        ASSERT_GE(selected_nhs.size(), 3u) 
            << "Expected all 3 next hops to be selected at least once across " 
            << kIterations << " iterations, but only " << selected_nhs.size() 
            << " were selected";
    }

    TEST_F(RouteOrchTest, RouteOrch_AddDeleteIPv6)
    {
        // Add IPv6 interface IPs (like the pytest does) and an IPv6 neighbor.
        {
            Table intfTable(m_app_db.get(), APP_INTF_TABLE_NAME);
            intfTable.set("Ethernet0:2000::1/64", { {"scope","global"}, {"family","IPv6"} });
            intfTable.set("Ethernet4:2001::1/64", { {"scope","global"}, {"family","IPv6"} });
            gIntfsOrch->addExistingData(&intfTable);
            static_cast<Orch *>(gIntfsOrch)->doTask();

            Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
            neighborTable.set("Ethernet0:2000::2", { {"neigh","00:00:00:00:00:22"}, {"family","IPv6"} });
            gNeighOrch->addExistingData(&neighborTable);
            static_cast<Orch *>(gNeighOrch)->doTask();
        }

        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        // PART A: Add/Remove IPv6 prefix 3000::/64 via 2000::2 on Ethernet0
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({ "3000::/64", "SET",
                            { {"ifname","Ethernet0"}, {"nexthop","2000::2"} }});
            routeConsumer->addToSync(entries);

            auto base_create = create_route_count;
            auto base_set    = set_route_count;
            auto base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // Expect CREATE +1 for new route, no SET/REMOVE yet
            ASSERT_EQ(base_create + 1, create_route_count);
            ASSERT_EQ(base_set,        set_route_count);
            ASSERT_EQ(base_remove,     remove_route_count);

            // Remove the route
            entries.clear();
            entries.push_back({ "3000::/64", "DEL", {} });
            routeConsumer->addToSync(entries);

            base_create = create_route_count;
            base_set    = set_route_count;
            base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // Expect REMOVE +1, create/set unchanged
            ASSERT_EQ(base_create,         create_route_count);
            ASSERT_EQ(base_set,            set_route_count);
            ASSERT_EQ(base_remove + 1,     remove_route_count);
        }

        // PART B: IPv6 default route (::/0): SET to add (state -> ok), DEL to remove (state -> na) 
        {
            const std::string def6 = "::/0";
            const bool hasStateField = stateRouteStateFieldExists(m_state_db.get(), def6);

            // Add default v6 route (::/0) via SET path
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({ def6, "SET", { {"ifname","Ethernet0"}, {"nexthop","2000::2"} }});
            routeConsumer->addToSync(entries);

            auto base_create = create_route_count;
            auto base_set    = set_route_count;
            auto base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // Default route typically programs via attribute SET (no create/remove)
            ASSERT_EQ(base_create,         create_route_count);
            ASSERT_EQ(base_remove,         remove_route_count);
            ASSERT_EQ(base_set + 1,        set_route_count);
            ASSERT_EQ(sai_fail_count, 0);

            if (hasStateField)
            {
                ASSERT_TRUE(waitStateRouteState(m_state_db.get(), def6, "ok"))
                    << "Expected IPv6 default-route state to become 'ok' after SET.";
            }

            // Now delete the default v6 route
            entries.clear();
            entries.push_back({ def6, "DEL", {} });
            routeConsumer->addToSync(entries);

            base_create = create_route_count;
            base_set    = set_route_count;
            base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // Expect another SET (no create/remove), and no invalid SAI programming
            ASSERT_EQ(base_create,         create_route_count);
            ASSERT_EQ(base_remove,         remove_route_count);
            ASSERT_EQ(base_set + 1,        set_route_count);
            ASSERT_EQ(sai_fail_count, 0);

            if (hasStateField)
            {
                ASSERT_TRUE(waitStateRouteState(m_state_db.get(), def6, "na"))
                    << "Expected IPv6 default-route state to become 'na' after DEL.";
            }
        }
    }

    TEST_F(RouteOrchTest, RouteOrch_AddDeleteIPv4)
    {
        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        // PART A: Regular prefix add/remove (2.2.2.0/24)
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({ "2.2.2.0/24", "SET",
                            { {"ifname","Ethernet0"}, {"nexthop","10.0.0.2"} }});
            routeConsumer->addToSync(entries);

            auto base_create = create_route_count;
            auto base_set    = set_route_count;
            auto base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // Expect create +1, set unchanged, remove unchanged
            ASSERT_EQ(base_create + 1, create_route_count);
            ASSERT_EQ(base_set,        set_route_count);
            ASSERT_EQ(base_remove,     remove_route_count);

            // Now remove the route
            entries.clear();
            entries.push_back({ "2.2.2.0/24", "DEL", {} });
            routeConsumer->addToSync(entries);

            base_create = create_route_count;
            base_set    = set_route_count;
            base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // Expect remove +1, create/set unchanged
            ASSERT_EQ(base_create,         create_route_count);
            ASSERT_EQ(base_set,            set_route_count);
            ASSERT_EQ(base_remove + 1,     remove_route_count);
        }

        // PART B: Default route DEL -> state 'na' -> SET -> state 'ok'
        {
            const std::string def = "0.0.0.0/0";
            ASSERT_TRUE(stateRouteStateFieldExists(m_state_db.get(), def))
        << "Expected STATE_DB:ROUTE_TABLE to expose 'state' for the default route.";

            // SetUp() seeds a default route; if state is exposed, it should become 'ok'
        
            ASSERT_TRUE(waitStateRouteState(m_state_db.get(), def, "ok"))
                << "Expected initial default-route state to become 'ok'.";
        

            // DEL default route
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({ def, "DEL", {} });
            routeConsumer->addToSync(entries);

            auto base_create = create_route_count;
            auto base_set    = set_route_count;
            auto base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // For default route, expect attribute SET path (no create/remove), set +1
            ASSERT_EQ(base_create,         create_route_count);
            ASSERT_EQ(base_remove,         remove_route_count);
            ASSERT_EQ(base_set + 1,        set_route_count);
            ASSERT_EQ(sai_fail_count, 0);

            ASSERT_TRUE(waitStateRouteState(m_state_db.get(), def, "na"))
                    << "Expected default-route state to become 'na' after DEL.";
            

            // Re-SET default route
            entries.clear();
            entries.push_back({ def, "SET", { {"ifname","Ethernet0"}, {"nexthop","10.0.0.2"} }});
            routeConsumer->addToSync(entries);

            base_create = create_route_count;
            base_set    = set_route_count;
            base_remove = remove_route_count;

            static_cast<Orch *>(gRouteOrch)->doTask();

            // Expect another SET (no create/remove)
            ASSERT_EQ(base_create,         create_route_count);
            ASSERT_EQ(base_remove,         remove_route_count);
            ASSERT_EQ(base_set + 1,        set_route_count);
            ASSERT_EQ(sai_fail_count, 0);

            ASSERT_TRUE(waitStateRouteState(m_state_db.get(), def, "ok"))
                    << "Expected default-route state to return to 'ok' after re-SET.";
        
        }
    }

    TEST_F(RouteOrchTest, RouteOrchTestDelSetSameNexthop)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;

        // Setting route with same next hop but after a DEL in the same bulk
        entries.push_back({"1.1.1.0/24", "DEL", { {} }});
        entries.push_back({"1.1.1.0/24", "SET", { {"ifname", "Ethernet0"},
                                                  {"nexthop", "10.0.0.2"}}});
        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);
        auto current_create_count = create_route_count;
        auto current_remove_count = remove_route_count;
        auto current_set_count = set_route_count;

        static_cast<Orch *>(gRouteOrch)->doTask();
        // Make sure both create and set has been called
        ASSERT_EQ(current_create_count + 1, create_route_count);
        ASSERT_EQ(current_remove_count + 1, remove_route_count);
        ASSERT_EQ(current_set_count, set_route_count);

        entries.clear();

        // Make sure SAI API won't be called if setting it for second time with the same next hop
        entries.push_back({"1.1.1.0/24", "SET", { {"ifname", "Ethernet0"},
                                                  {"nexthop", "10.0.0.2"}}});
        consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);
        current_create_count = create_route_count;
        current_remove_count = remove_route_count;
        current_set_count = set_route_count;

        static_cast<Orch *>(gRouteOrch)->doTask();
        // Make sure both create and set has been called
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_remove_count, remove_route_count);
        ASSERT_EQ(current_set_count, set_route_count);
    }

    TEST_F(RouteOrchTest, RouteOrchTestDelSetDiffNexthop)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"1.1.1.0/24", "DEL", { {} }});
        entries.push_back({"1.1.1.0/24", "SET", { {"ifname", "Ethernet0"},
                                                  {"nexthop", "10.0.0.3"}}});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);
        auto current_create_count = create_route_count;
        auto current_remove_count = remove_route_count;
        auto current_set_count = set_route_count;

        static_cast<Orch *>(gRouteOrch)->doTask();
        // Make sure both create and remove has been called
        ASSERT_EQ(current_create_count + 1, create_route_count);
        ASSERT_EQ(current_remove_count + 1, remove_route_count);
        ASSERT_EQ(current_set_count, set_route_count);
    }

    TEST_F(RouteOrchTest, RouteOrchTestDelSetDefaultRoute)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"0.0.0.0/0", "DEL", { {} }});
        entries.push_back({"0.0.0.0/0", "SET", { {"ifname", "Ethernet0"},
                                                  {"nexthop", "10.0.0.3"}}});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);
        auto current_create_count = create_route_count;
        auto current_remove_count = remove_route_count;
        auto current_set_count = set_route_count;

        static_cast<Orch *>(gRouteOrch)->doTask();
        // Make sure both create and set has been called
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_remove_count, remove_route_count);
        ASSERT_EQ(current_set_count + 1, set_route_count);
        ASSERT_EQ(sai_fail_count, 0);
    }

    TEST_F(RouteOrchTest, RouteOrchTestSetDelResponse)
    {
        gEnableFibSuppress = true;
        gMockResponsePublisher = std::make_unique<MockResponsePublisher>();

        std::deque<KeyOpFieldsValuesTuple> entries;
        std::string key = "2.2.2.0/24";
        std::vector<FieldValueTuple> fvs{{"ifname", "Ethernet0,Ethernet0"}, {"nexthop", "10.0.0.2,10.0.0.3"}, {"protocol", "bgp"}};
        entries.push_back({key, "SET", fvs});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        EXPECT_CALL(*gMockResponsePublisher, publish(APP_ROUTE_TABLE_NAME, key, std::vector<FieldValueTuple>{{"protocol", "bgp"}}, ReturnCode(SAI_STATUS_SUCCESS), false)).Times(1);
        static_cast<Orch *>(gRouteOrch)->doTask();

        // add entries again to the consumer queue (in case of rapid DEL/SET operations from fpmsyncd, routeorch just gets the last SET update)
        consumer->addToSync(entries);

        EXPECT_CALL(*gMockResponsePublisher, publish(APP_ROUTE_TABLE_NAME, key, std::vector<FieldValueTuple>{{"protocol", "bgp"}}, ReturnCode(SAI_STATUS_SUCCESS), false)).Times(1);
        static_cast<Orch *>(gRouteOrch)->doTask();

        entries.clear();

        // Route deletion

        entries.clear();
        entries.push_back({key, "DEL", {}});

        consumer->addToSync(entries);

        EXPECT_CALL(*gMockResponsePublisher, publish(APP_ROUTE_TABLE_NAME, key, std::vector<FieldValueTuple>{}, ReturnCode(SAI_STATUS_SUCCESS), false)).Times(1);
        static_cast<Orch *>(gRouteOrch)->doTask();

        gMockResponsePublisher.reset();
    }

    TEST_F(RouteOrchTest, RouteOrchSetFullMaskSubnetPrefix)
    {
        gEnableFibSuppress = true;
        gMockResponsePublisher = std::make_unique<MockResponsePublisher>();

        std::deque<KeyOpFieldsValuesTuple> entries;
        std::string key = "11.0.0.1/32";
        std::vector<FieldValueTuple> fvs{{"ifname", "Ethernet4"}, {"nexthop", "0.0.0.0"}, {"protocol", "bgp"}};
        entries.push_back({key, "SET", fvs});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        EXPECT_CALL(*gMockResponsePublisher, publish(APP_ROUTE_TABLE_NAME, key, std::vector<FieldValueTuple>{{"protocol", "bgp"}}, ReturnCode(SAI_STATUS_SUCCESS), false)).Times(1);
        static_cast<Orch *>(gRouteOrch)->doTask();

        gMockResponsePublisher.reset();
    }

    TEST_F(RouteOrchTest, RouteOrchNhgSingleIntfNexthop)
    {
        const string group = "nhg_intf";
        const string alias = "Ethernet4";
        const string prefix = "10.4.0.0/24";
        const string linkLocalPrefix = "169.254.0.0/16";
        const string ip2mePrefix = "11.0.0.1/32";
        auto *groupConsumer = dynamic_cast<Consumer *>(gNhgOrch->getExecutor(APP_NEXTHOP_GROUP_TABLE_NAME));
        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(groupConsumer, nullptr);
        ASSERT_NE(routeConsumer, nullptr);

        std::deque<KeyOpFieldsValuesTuple> groups{{group, "SET", {{"nexthop", "0.0.0.0"}, {"ifname", alias}}}};
        groupConsumer->addToSync(groups);
        static_cast<Orch *>(gNhgOrch)->doTask();
        EXPECT_TRUE(gNhgOrch->hasNhg(group));

        std::deque<KeyOpFieldsValuesTuple> routes{{prefix, "SET", {{"nexthop_group", group}}}};
        routeConsumer->addToSync(routes);
        static_cast<Orch *>(gRouteOrch)->doTask();

        sai_route_entry_t route{};
        route.switch_id = gSwitchId;
        route.vr_id = gVirtualRouterId;
        copy(route.destination, IpPrefix(prefix));
        sai_attribute_t attr{};
        attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        EXPECT_EQ(old_sai_route_api->get_route_entry_attribute(&route, 1, &attr), SAI_STATUS_SUCCESS);
        const auto rifId = gIntfsOrch->getRouterIntfsId(alias);
        EXPECT_NE(rifId, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(attr.value.oid, rifId);

        // Keep the interface's IP-to-me route and skip programming the link-local route.
        gEnableFibSuppress = true;
        gMockResponsePublisher = std::make_unique<MockResponsePublisher>();
        EXPECT_CALL(*gMockResponsePublisher, publish(APP_ROUTE_TABLE_NAME, ip2mePrefix,
                    std::vector<FieldValueTuple>{{"protocol", "bgp"}}, ReturnCode(SAI_STATUS_SUCCESS), false)).Times(1);
        routes = {
            {ip2mePrefix, "SET", {{"nexthop_group", group}, {"protocol", "bgp"}}},
            {linkLocalPrefix, "SET", {{"nexthop_group", group}}},
        };
        routeConsumer->addToSync(routes);
        const auto previousCreateCount = create_route_count;
        const auto previousSetCount = set_route_count;
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(create_route_count, previousCreateCount);
        EXPECT_EQ(set_route_count, previousSetCount);
        gMockResponsePublisher.reset();
        gEnableFibSuppress = false;

        routes = {{prefix, "DEL", {}}, {ip2mePrefix, "DEL", {}}, {linkLocalPrefix, "DEL", {}}};
        routeConsumer->addToSync(routes);
        static_cast<Orch *>(gRouteOrch)->doTask();
        groups = {{group, "DEL", {}}};
        groupConsumer->addToSync(groups);
        static_cast<Orch *>(gNhgOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasNhg(group));
    }

    TEST_F(RouteOrchTest, RouteOrchLoopbackRoute)
    {
        gEnableFibSuppress = true;
        gMockResponsePublisher = std::make_unique<MockResponsePublisher>();

        std::deque<KeyOpFieldsValuesTuple> entries;
        std::string key = "fc00:1::/64";
        std::vector<FieldValueTuple> fvs{{"ifname", "Loopback"}, {"nexthop", "::"}, {"protocol", "static"}};
        entries.push_back({key, "SET", fvs});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        EXPECT_CALL(*gMockResponsePublisher, publish(APP_ROUTE_TABLE_NAME, key, std::vector<FieldValueTuple>{{"protocol", "static"}}, ReturnCode(SAI_STATUS_SUCCESS), false)).Times(1);
        static_cast<Orch *>(gRouteOrch)->doTask();

        gMockResponsePublisher.reset();
    }

    TEST_F(RouteOrchTest, RouteOrchTestInvalidEvpnRoute)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vrf1", "SET", { {"vni", "500100"}, {"v4", "true"}}});
        auto consumer = dynamic_cast<Consumer *>(gVrfOrch->getExecutor(APP_VRF_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gVrfOrch)->doTask();

        entries.clear();
        entries.push_back({"Vrf1:1.1.1.0/24", "SET", { {"ifname", "Ethernet0,Ethernet0"},
                                                  {"nexthop", "10.0.0.2,10.0.0.3"},
                                                  {"vni_label", "500100"},
                                                  {"router_mac", "7e:f0:c0:e4:b2:5a,7e:f0:c0:e4:b2:5b"}}});
        entries.push_back({"Vrf1:2.1.1.0/24", "SET", { {"ifname", "Ethernet0,Ethernet0"},
                                                  {"nexthop", "10.0.0.2,10.0.0.3"},
                                                  {"vni_label", "500100,500100"},
                                                  {"router_mac", "7e:f0:c0:e4:b2:5b"}}});
        consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        auto current_create_count = create_route_count;
        auto current_set_count = set_route_count;

        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_set_count, set_route_count);
    }

    TEST_F(RouteOrchTest, RouteOrchDropDelForUnknownVrf)
    {
        ASSERT_FALSE(gVrfOrch->isVRFexists("Vrf_unknown"));

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vrf_unknown:2.0.0.0/30", "DEL", {}});
        entries.push_back({"Vrf_unknown:3.0.0.0/30", "SET", { {"protocol", "kernel"},
                                                               {"nexthop", "0.0.0.0"},
                                                               {"ifname", "Ethernet0"}}});
        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        auto current_create_count = create_route_count;
        auto current_remove_count = remove_route_count;

        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_EQ(consumer->m_toSync.count("Vrf_unknown:2.0.0.0/30"), 0u);
        ASSERT_EQ(consumer->m_toSync.count("Vrf_unknown:3.0.0.0/30"), 1u);
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_remove_count, remove_route_count);
    }

    TEST_F(RouteOrchTest, RouteOrchTestVrfRoute)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vrf2", "SET", { {"vni", "500200"}}});
        auto vrfConsumer = dynamic_cast<Consumer *>(gVrfOrch->getExecutor(APP_VRF_TABLE_NAME));
        vrfConsumer->addToSync(entries);
        static_cast<Orch *>(gVrfOrch)->doTask();
        entries.clear();
        entries.push_back({"Ethernet8", "SET", { {"vrf_name", "Vrf2"}}});
        auto intfConsumer = dynamic_cast<Consumer *>(gIntfsOrch->getExecutor(APP_INTF_TABLE_NAME));
        intfConsumer->addToSync(entries);
        static_cast<Orch *>(gIntfsOrch)->doTask();
        auto routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        entries.clear();
        entries.push_back({"Vrf2:fe80::/64", "DEL", {}});
        entries.push_back({"Vrf2:20.0.0.0/24", "DEL", {}});
        entries.push_back({"Vrf2:fe80::/64", "SET", { {"protocol", "kernel"},
                                                      {"nexthop", "::"},
                                                      {"ifname", "Ethernet8"}}});
        entries.push_back({"Vrf2:20.0.0.0/24", "SET", { {"protocol", "kernel"},
                                                        {"nexthop", "0.0.0.0"},
                                                        {"ifname", "Ethernet8"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
    }

    /* A bulk that removes the last route of a VRF and adds another route to the
     * same VRF must record the new route, so that a later DEL removes it. */
    TEST_F(RouteOrchTest, RouteOrchVrfLastRouteDelAndSetSameBulk)
    {
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vrf2", "SET", { {"vni", "500200"}}});
        auto vrfConsumer = dynamic_cast<Consumer *>(gVrfOrch->getExecutor(APP_VRF_TABLE_NAME));
        vrfConsumer->addToSync(entries);
        static_cast<Orch *>(gVrfOrch)->doTask();
        entries.clear();
        entries.push_back({"Ethernet8", "SET", { {"vrf_name", "Vrf2"}}});
        auto intfConsumer = dynamic_cast<Consumer *>(gIntfsOrch->getExecutor(APP_INTF_TABLE_NAME));
        intfConsumer->addToSync(entries);
        static_cast<Orch *>(gIntfsOrch)->doTask();

        sai_object_id_t vrf_id = gVrfOrch->getVRFid("Vrf2");
        IpPrefix v4_prefix("20.0.0.0/24");
        IpPrefix v6_prefix("fc00:1::/64");

        auto routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        entries.clear();
        entries.push_back({"Vrf2:20.0.0.0/24", "SET", { {"protocol", "kernel"},
                                                        {"nexthop", "0.0.0.0"},
                                                        {"ifname", "Ethernet8"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_EQ(gRouteOrch->m_syncdRoutes.count(vrf_id), 1u);
        ASSERT_EQ(gRouteOrch->m_syncdRoutes.at(vrf_id).size(), 1u);
        ASSERT_EQ(gRouteOrch->m_syncdRoutes.at(vrf_id).count(v4_prefix), 1u);
        int vrf_ref_count = gVrfOrch->getVrfRefCount("Vrf2");

        /* The DEL sorts before the SET, so its post processing runs first. */
        auto create_count = create_route_count;
        auto remove_count = remove_route_count;
        entries.clear();
        entries.push_back({"Vrf2:20.0.0.0/24", "DEL", {}});
        entries.push_back({"Vrf2:fc00:1::/64", "SET", { {"protocol", "kernel"},
                                                        {"nexthop", "::"},
                                                        {"ifname", "Ethernet8"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_TRUE(routeConsumer->m_toSync.empty());
        ASSERT_EQ(create_route_count, create_count + 1);
        ASSERT_EQ(remove_route_count, remove_count + 1);
        ASSERT_EQ(gRouteOrch->m_syncdRoutes.count(vrf_id), 1u);
        ASSERT_EQ(gRouteOrch->m_syncdRoutes.at(vrf_id).size(), 1u);
        ASSERT_EQ(gRouteOrch->m_syncdRoutes.at(vrf_id).count(v6_prefix), 1u);
        ASSERT_EQ(gVrfOrch->getVrfRefCount("Vrf2"), vrf_ref_count);

        entries.clear();
        entries.push_back({"Vrf2:fc00:1::/64", "DEL", {}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_TRUE(routeConsumer->m_toSync.empty());
        ASSERT_EQ(remove_route_count, remove_count + 2);
        ASSERT_EQ(gRouteOrch->m_syncdRoutes.count(vrf_id), 0u);
        ASSERT_EQ(gVrfOrch->getVrfRefCount("Vrf2"), vrf_ref_count - 1);
    }

    /* Tests SAI_STATUS_ITEM_NOT_FOUND error handling for setting route */
    TEST_F(RouteOrchTest, RouteOrchSetItemNotFound)
    {
        IpPrefix prefix("1.1.1.0/32");
        NextHopGroupKey nhg_key("10.0.0.2");
        RouteNhg route_nhg(nhg_key, "");

        gRouteOrch->m_syncdRoutes[gVirtualRouterId][prefix] = route_nhg;

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"1.1.1.0/32", "SET", { {"ifname", "Ethernet0"},
                                                  {"nexthop", "10.0.0.3"}}});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        std::vector<sai_status_t> exp_status{SAI_STATUS_ITEM_NOT_FOUND};
        EXPECT_CALL(*mock_sai_route_api, set_route_entries_attribute)
            .WillOnce(DoAll(SetArrayArgument<4>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_ITEM_NOT_FOUND)));
        static_cast<Orch *>(gRouteOrch)->doTask();

        exp_status = {SAI_STATUS_SUCCESS};
        EXPECT_CALL(*mock_sai_route_api, create_route_entries)
            .WillOnce(DoAll(SetArrayArgument<5>(exp_status.begin(), exp_status.end()), Return(SAI_STATUS_SUCCESS)));
        static_cast<Orch *>(gRouteOrch)->doTask();
    }

    /* Test default route DEL followed by SET scenario to verify bulker state handling */
    TEST_F(RouteOrchTest, RouteOrchTestDefaultRouteDelSetBulkerState)
    {
        // This test verifies the fix for the default route race condition where:
        // 1. A DEL event occurs and automatically adds a DROP action (creating a setting_entry in bulker)
        // 2. A subsequent SET operation needs to check for both pending removals AND pending sets
        // 3. The bulk_entry_pending_removal_or_set() method should detect the pending operation

        std::deque<KeyOpFieldsValuesTuple> entries;

        // First, delete the default route (0.0.0.0/0) that was set up in SetUp()
        // This simulates a scenario where the default route is being removed
        entries.push_back({"0.0.0.0/0", "DEL", {}});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        auto current_create_count = create_route_count;
        auto current_remove_count = remove_route_count;
        auto current_set_count = set_route_count;
        auto current_drop_set_count = drop_set_count;

        // Process the DEL operation
        static_cast<Orch *>(gRouteOrch)->doTask();

        // Verify that remove translated to a set
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_remove_count, remove_route_count);
        ASSERT_EQ(current_set_count + 1, set_route_count);

        // Verify that we set a DROP action
        ASSERT_EQ(current_drop_set_count + 1, drop_set_count);

        // Now immediately SET the default route with a new nexthop
        // This simulates a rapid DEL/SET sequence that can happen in production
        entries.clear();
        entries.push_back({"0.0.0.0/0", "SET", { {"ifname", "Ethernet0"},
                                                  {"nexthop", "10.0.0.3"}}});

        consumer->addToSync(entries);
        current_create_count = create_route_count;
        current_remove_count = remove_route_count;
        current_set_count = set_route_count;
        current_drop_set_count = drop_set_count;

        // Process the SET operation
        static_cast<Orch *>(gRouteOrch)->doTask();

        // Verify that create was not called for the new route, instead orchagent
        // would only set the pre-existing route
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_remove_count, remove_route_count);
        ASSERT_EQ(current_set_count + 1, set_route_count);
        // Verify that we do not set a DROP action
        ASSERT_EQ(current_drop_set_count, drop_set_count);

        // Verify the bulker state is clean after processing
        // The bulker should have flushed all pending operations
        ASSERT_EQ(gRouteOrch->gRouteBulker.creating_entries_count(), 0);
        ASSERT_EQ(gRouteOrch->gRouteBulker.setting_entries_count(), 0);
        ASSERT_EQ(gRouteOrch->gRouteBulker.removing_entries_count(), 0);
    }

    /* Test default route DEL and SET in same bulk operation */
    TEST_F(RouteOrchTest, RouteOrchTestDefaultRouteDelSetSameBulk)
    {
        // This test verifies that when DEL and SET for default route come in the same bulk,
        // the bulker correctly handles the pending operations using bulk_entry_pending_removal_or_set()

        std::deque<KeyOpFieldsValuesTuple> entries;

        // Add both DEL and SET for default route in the same bulk
        entries.push_back({"0.0.0.0/0", "DEL", {}});
        entries.push_back({"0.0.0.0/0", "SET", { {"ifname", "Ethernet0"},
                                                  {"nexthop", "10.0.0.3"}}});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        auto current_create_count = create_route_count;
        auto current_remove_count = remove_route_count;
        auto current_set_count = set_route_count;
        auto current_drop_set_count = drop_set_count;

        // Process both operations in one doTask() call
        static_cast<Orch *>(gRouteOrch)->doTask();

        // Verify that set was called
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_remove_count, remove_route_count);
        ASSERT_EQ(current_set_count + 1, set_route_count);
        // Verify that we do not set a DROP action
        ASSERT_EQ(current_drop_set_count, drop_set_count);

        // Verify the bulker state is clean after processing
        ASSERT_EQ(gRouteOrch->gRouteBulker.creating_entries_count(), 0);
        ASSERT_EQ(gRouteOrch->gRouteBulker.setting_entries_count(), 0);
        ASSERT_EQ(gRouteOrch->gRouteBulker.removing_entries_count(), 0);
    }

    /* Test IPv6 default route DEL followed by SET */
    TEST_F(RouteOrchTest, RouteOrchTestIPv6DefaultRouteDelSet)
    {
        // Test the same scenario with IPv6 default route (::/0)
        // to ensure the fix works for both address families

        std::deque<KeyOpFieldsValuesTuple> entries;

        // First, create an IPv6 default route
        entries.push_back({"::/0", "SET", { {"ifname", "Ethernet0"},
                                            {"nexthop", "fc00::2"}}});

        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        consumer->addToSync(entries);

        auto current_create_count = create_route_count;
        auto current_remove_count = remove_route_count;
        auto current_set_count = set_route_count;
        auto current_drop_set_count = drop_set_count;

        // Process the initial SET
        static_cast<Orch *>(gRouteOrch)->doTask();

        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_remove_count, remove_route_count);
        ASSERT_EQ(current_set_count, set_route_count);
        // Verify that we do not set a DROP action
        ASSERT_EQ(current_drop_set_count, drop_set_count);

        // Now test DEL followed by SET
        entries.clear();
        entries.push_back({"::/0", "DEL", {}});
        entries.push_back({"::/0", "SET", { {"ifname", "Ethernet0"},
                                            {"nexthop", "fc00::3"}}});

        consumer->addToSync(entries);
        current_create_count = create_route_count;
        current_remove_count = remove_route_count;
        current_set_count = set_route_count;
        current_drop_set_count = drop_set_count;

        // Process both operations
        static_cast<Orch *>(gRouteOrch)->doTask();

        // Verify that both remove and create were called
        ASSERT_EQ(current_remove_count, remove_route_count);
        ASSERT_EQ(current_create_count, create_route_count);
        ASSERT_EQ(current_set_count + 1, set_route_count);
        // Verify that DROP action happens. This is because the nexthop used
        // ("fc00::3") is not known to m_neighOrch.
        ASSERT_EQ(current_drop_set_count + 1, drop_set_count);

        // Verify the bulker state is clean
        ASSERT_EQ(gRouteOrch->gRouteBulker.creating_entries_count(), 0);
        ASSERT_EQ(gRouteOrch->gRouteBulker.setting_entries_count(), 0);
        ASSERT_EQ(gRouteOrch->gRouteBulker.removing_entries_count(), 0);
    }

    TEST_F(RouteOrchTest, RouteOrchReachMaxNhgLimit)
    {
        // Test that covers the SWSS_LOG_INFO when NHG limit is reached (line 1488)
        
        // --- Step 1: Setup neighbors for ECMP route ---
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        neighborTable.set("Ethernet0:10.0.0.20", {{"neigh", "00:00:0a:00:00:14"}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.21", {{"neigh", "00:00:0a:00:00:15"}, {"family", "IPv4"}});
        
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();
        
        // --- Step 2: Artificially lower the max NHG count to current count ---
        // This will force the next ECMP route creation to hit the limit
        auto current_count = gRouteOrch->m_nextHopGroupCount + NhgOrch::getSyncedNhgCount();
        auto saved_max = gRouteOrch->m_maxNextHopGroupCount;
        gRouteOrch->m_maxNextHopGroupCount = current_count;
        
        // --- Step 3: Try to create an ECMP route (should fail and log) ---
        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"5.5.5.0/24", "SET", {
            {"ifname", "Ethernet0,Ethernet0"},
            {"nexthop", "10.0.0.20,10.0.0.21"}
        }});
        consumer->addToSync(entries);
        
        // This should trigger the log at line 1488
        static_cast<Orch *>(gRouteOrch)->doTask();
        
        // --- Step 4: Restore the original max count ---
        gRouteOrch->m_maxNextHopGroupCount = saved_max;
    }

    TEST_F(RouteOrchTest, RouteOrchTestTempRouteDesiredNhgKeyAssignment)
    {
        // Test that desired_nhg_key is properly assigned when a temp route is created
        
        // --- Step 1: Setup resolved neighbors ---
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);

        neighborTable.set("Ethernet0:10.0.0.10", {{"neigh", "00:00:0a:00:00:0a"}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.11", {{"neigh", "00:00:0a:00:00:0b"}, {"family", "IPv4"}});

        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 2: Create a temp route with multiple nexthops ---
        NextHopGroupKey desired_nhg("10.0.0.10,10.0.0.11");
        
        RouteBulkContext ctx("5.5.5.0/24", true);
        ctx.vrf_id = gVirtualRouterId;
        ctx.ip_prefix = IpPrefix("5.5.5.0/24");
        ctx.nhg = desired_nhg;

        // Mock SAI to always succeed
        EXPECT_CALL(*mock_sai_route_api,
                    create_route_entries(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillOnce(::testing::Invoke(
                [](uint32_t object_count,
                   const sai_route_entry_t * /*route_entries*/,
                   const uint32_t * /*attr_count*/,
                   const sai_attribute_t ** /*attr_list*/,
                   sai_bulk_op_error_mode_t /*mode*/,
                   sai_status_t *object_statuses) -> sai_status_t
                {
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        // Create temp route
        gRouteOrch->addTempRoute(ctx, desired_nhg);
        gRouteOrch->gRouteBulker.flush();
        // Use the original desired NHG key (matches production doTask pattern);
        // addRoutePost will recurse into the tmp_next_hop path internally when NHG doesn't exist.
        gRouteOrch->addRoutePost(ctx, desired_nhg);

        // --- Step 3: Verify desired_nhg_key was recorded ---
        auto it = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(IpPrefix("5.5.5.0/24"));
        ASSERT_NE(it, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        
        const RouteNhg& route_nhg = it->second;
        
        // The actual programmed nexthop should be a single nexthop (temp route)
        ASSERT_EQ(route_nhg.nhg_key.getSize(), 1);
        
        // The desired_nhg_key should contain the full original NHG
        ASSERT_EQ(route_nhg.desired_nhg_key.getSize(), 2);
        ASSERT_TRUE(route_nhg.desired_nhg_key == desired_nhg);
    }

    TEST_F(RouteOrchTest, RouteOrchTestTempRouteNoReRandomizeWhenUnchanged)
    {
        // Test that re-randomization doesn't occur when:
        // 1. Current temp nexthop is still valid
        // 2. Desired NHG membership hasn't changed
        
        // --- Step 1: Setup resolved neighbors ---
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);

        neighborTable.set("Ethernet0:10.0.0.20", {{"neigh", "00:00:0a:00:00:14"}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.21", {{"neigh", "00:00:0a:00:00:15"}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.22", {{"neigh", "00:00:0a:00:00:16"}, {"family", "IPv4"}});

        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 2: Create initial temp route ---
        NextHopGroupKey desired_nhg("10.0.0.20,10.0.0.21,10.0.0.22");
        IpPrefix prefix("6.6.6.0/24");
        
        RouteBulkContext ctx(prefix.to_string(), true);
        ctx.vrf_id = gVirtualRouterId;
        ctx.ip_prefix = prefix;
        ctx.nhg = desired_nhg;

        sai_object_id_t first_nh_oid = 0;

        EXPECT_CALL(*mock_sai_route_api,
                    create_route_entries(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillOnce(::testing::Invoke(
                [&first_nh_oid](uint32_t object_count,
                                const sai_route_entry_t * /*route_entries*/,
                                const uint32_t *attr_count,
                                const sai_attribute_t **attr_list,
                                sai_bulk_op_error_mode_t /*mode*/,
                                sai_status_t *object_statuses) -> sai_status_t
                {
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        // Capture the first nexthop OID
                        for (uint32_t j = 0; j < attr_count[i]; ++j)
                        {
                            if (attr_list[i][j].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                            {
                                first_nh_oid = attr_list[i][j].value.oid;
                            }
                        }
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        gRouteOrch->addTempRoute(ctx, desired_nhg);
        gRouteOrch->gRouteBulker.flush();
        gRouteOrch->addRoutePost(ctx, desired_nhg);

        ASSERT_NE(first_nh_oid, 0u);

        // Verify initial state of the temp route
        auto it_before = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(prefix);
        ASSERT_NE(it_before, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        
        // Capture the state before retry
        NextHopGroupKey nhg_before = it_before->second.nhg_key;
        NextHopGroupKey desired_nhg_before = it_before->second.desired_nhg_key;
        
        ASSERT_EQ(nhg_before.getSize(), 1);  // Should be single nexthop (temp route)
        ASSERT_EQ(desired_nhg_before.getSize(), 3);  // Desired should be all 3

        // --- Step 3: Retry with same NHG (simulating NHG creation still failing) ---
        RouteBulkContext ctx2(prefix.to_string(), true);
        ctx2.vrf_id = gVirtualRouterId;
        ctx2.ip_prefix = prefix;
        ctx2.nhg = desired_nhg;

        // If re-randomization occurred, addRoute would be called and SAI mock would fire
        // We expect NO new SAI call because the guard should prevent re-randomization
        // Force NHG creation to fail so the guard-check code path is actually reached
        // (otherwise addNextHopGroup would succeed via vslib, bypassing the guard entirely)
        EXPECT_CALL(*mock_sai_next_hop_group_api, create_next_hop_group(_, _, _, _))
            .WillRepeatedly(Return(SAI_STATUS_TABLE_FULL));
        EXPECT_CALL(*mock_sai_route_api,
                    create_route_entries(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .Times(0);
        EXPECT_CALL(*mock_sai_route_api,
                    set_route_entries_attribute(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .Times(0);

        bool result = gRouteOrch->addRoute(ctx2, desired_nhg);
        gRouteOrch->gRouteBulker.flush();

        // Should return false (route not added) without changing the temp route
        ASSERT_FALSE(result);

        // --- Step 4: Verify that addTempRoute was NOT called again ---
        // The route state should remain completely unchanged
        auto it_after = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(prefix);
        ASSERT_NE(it_after, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        
        // nhg_key (actual programmed route) should be identical
        ASSERT_TRUE(it_after->second.nhg_key == nhg_before);
        ASSERT_EQ(it_after->second.nhg_key.getSize(), 1);
        
        // desired_nhg_key should be identical
        ASSERT_TRUE(it_after->second.desired_nhg_key == desired_nhg_before);
        ASSERT_EQ(it_after->second.desired_nhg_key.getSize(), 3);
        
        // Verify the route is still pointing to the same single nexthop
        // (if addTempRoute was called again, it might have picked a different one)
        NextHopKey nh_after = *it_after->second.nhg_key.getNextHops().begin();
        NextHopKey nh_before = *nhg_before.getNextHops().begin();
        ASSERT_TRUE(nh_after == nh_before);
    }

    TEST_F(RouteOrchTest, RouteOrchTestTempRouteReRandomizeWhenMembershipChanges)
    {
        // Test that re-randomization DOES occur when NHG membership changes
        // (e.g., new nexthop becomes available)
        
        // --- Step 1: Setup initial resolved neighbors ---
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);

        neighborTable.set("Ethernet0:10.0.0.30", {{"neigh", "00:00:0a:00:00:1e"}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.31", {{"neigh", "00:00:0a:00:00:1f"}, {"family", "IPv4"}});

        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 2: Create initial temp route with 2 nexthops ---
        NextHopGroupKey initial_nhg("10.0.0.30,10.0.0.31");
        IpPrefix prefix("7.7.7.0/24");
        
        RouteBulkContext ctx(prefix.to_string(), true);
        ctx.vrf_id = gVirtualRouterId;
        ctx.ip_prefix = prefix;
        ctx.nhg = initial_nhg;

        sai_object_id_t first_nh_oid = 0;

        EXPECT_CALL(*mock_sai_route_api,
                    create_route_entries(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillOnce(::testing::Invoke(
                [&first_nh_oid](uint32_t object_count,
                                const sai_route_entry_t * /*route_entries*/,
                                const uint32_t *attr_count,
                                const sai_attribute_t **attr_list,
                                sai_bulk_op_error_mode_t /*mode*/,
                                sai_status_t *object_statuses) -> sai_status_t
                {
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        for (uint32_t j = 0; j < attr_count[i]; ++j)
                        {
                            if (attr_list[i][j].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                            {
                                first_nh_oid = attr_list[i][j].value.oid;
                            }
                        }
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        gRouteOrch->addTempRoute(ctx, initial_nhg);
        gRouteOrch->gRouteBulker.flush();
        gRouteOrch->addRoutePost(ctx, initial_nhg);

        ASSERT_NE(first_nh_oid, 0u);

        // Verify initial state
        auto it = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(prefix);
        ASSERT_NE(it, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        ASSERT_EQ(it->second.desired_nhg_key.getSize(), 2);

        // --- Step 3: Add a new neighbor (simulating new nexthop coming up) ---
        neighborTable.set("Ethernet0:10.0.0.32", {{"neigh", "00:00:0a:00:00:20"}, {"family", "IPv4"}});
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 4: Retry with EXPANDED NHG (membership changed) ---
        NextHopGroupKey expanded_nhg("10.0.0.30,10.0.0.31,10.0.0.32");
        
        RouteBulkContext ctx2(prefix.to_string(), true);
        ctx2.vrf_id = gVirtualRouterId;
        ctx2.ip_prefix = prefix;
        ctx2.nhg = expanded_nhg;

        sai_object_id_t second_nh_oid = 0;
        bool sai_called = false;

        // Force NHG creation to fail so re-randomization via addTempRoute is triggered
        // (otherwise addNextHopGroup would succeed via vslib, bypassing addTempRoute)
        EXPECT_CALL(*mock_sai_next_hop_group_api, create_next_hop_group(_, _, _, _))
            .WillRepeatedly(Return(SAI_STATUS_TABLE_FULL));

        // This time, SAI should be called because membership changed
        EXPECT_CALL(*mock_sai_route_api,
                    set_route_entries_attribute(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillOnce(::testing::Invoke(
                [&second_nh_oid, &sai_called](uint32_t object_count,
                                               const sai_route_entry_t * /*route_entries*/,
                                               const sai_attribute_t *attr_list,
                                               sai_bulk_op_error_mode_t /*mode*/,
                                               sai_status_t *object_statuses) -> sai_status_t
                {
                    sai_called = true;
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        if (attr_list[i].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                        {
                            second_nh_oid = attr_list[i].value.oid;
                        }
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        bool result = gRouteOrch->addRoute(ctx2, expanded_nhg);
        gRouteOrch->gRouteBulker.flush();
        gRouteOrch->addRoutePost(ctx2, expanded_nhg);

        // Verify that SAI was called (re-randomization occurred)
        ASSERT_TRUE(sai_called);
        // addRoute should return false since NHG creation still fails
        ASSERT_FALSE(result);
        
        // Verify that the desired_nhg_key was updated to reflect the new membership
        it = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(prefix);
        ASSERT_NE(it, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        ASSERT_EQ(it->second.desired_nhg_key.getSize(), 3);
        ASSERT_TRUE(it->second.desired_nhg_key == expanded_nhg);
    }

    TEST_F(RouteOrchTest, RouteOrchTestTempRouteToFullNhgLifecycle)
    {
        // Test the complete lifecycle:
        // 1. Initial temp route with 3 nexthops (NHG creation fails)
        // 2. Previously selected nexthop goes down - membership changes, re-randomization occurs
        // 3. NHG creation succeeds - route ends up pointing to full 2-member NHG (remaining NHs)
        
        // --- Step 1: Setup initial 3 resolved neighbors ---
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);

        neighborTable.set("Ethernet0:10.0.0.40", {{"neigh", "00:00:0a:00:00:28"}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.41", {{"neigh", "00:00:0a:00:00:29"}, {"family", "IPv4"}});
        neighborTable.set("Ethernet0:10.0.0.42", {{"neigh", "00:00:0a:00:00:2a"}, {"family", "IPv4"}});

        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 2: Create initial temp route with 3 nexthops ---
        NextHopGroupKey initial_nhg("10.0.0.40,10.0.0.41,10.0.0.42");
        IpPrefix prefix("8.8.8.0/24");
        
        RouteBulkContext ctx(prefix.to_string(), true);
        ctx.vrf_id = gVirtualRouterId;
        ctx.ip_prefix = prefix;
        ctx.nhg = initial_nhg;

        sai_object_id_t initial_nh_oid = 0;

        EXPECT_CALL(*mock_sai_route_api,
                    create_route_entries(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillOnce(::testing::Invoke(
                [&initial_nh_oid](uint32_t object_count,
                                  const sai_route_entry_t * /*route_entries*/,
                                  const uint32_t *attr_count,
                                  const sai_attribute_t **attr_list,
                                  sai_bulk_op_error_mode_t /*mode*/,
                                  sai_status_t *object_statuses) -> sai_status_t
                {
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        // Capture which nexthop was selected
                        for (uint32_t j = 0; j < attr_count[i]; ++j)
                        {
                            if (attr_list[i][j].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                            {
                                initial_nh_oid = attr_list[i][j].value.oid;
                            }
                        }
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        gRouteOrch->addTempRoute(ctx, initial_nhg);
        gRouteOrch->gRouteBulker.flush();
        gRouteOrch->addRoutePost(ctx, initial_nhg);

        // Verify temp route was created
        auto it = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(prefix);
        ASSERT_NE(it, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        ASSERT_EQ(it->second.nhg_key.getSize(), 1);  // Single nexthop (temp)
        ASSERT_EQ(it->second.desired_nhg_key.getSize(), 3);  // Desired has 3

        // Capture which nexthop was initially selected. Keep a copy because route state
        // is updated later and references into nhg_key can become stale.
        NextHopKey selected_nh = *it->second.nhg_key.getNextHops().begin();
        
        // --- Step 3: Simulate the selected nexthop going down ---
        // Delete the neighbor that was selected for the temp route
        neighborTable.del("Ethernet0:" + selected_nh.ip_address.to_string());
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        // --- Step 4: Retry with reduced NHG (selected NH removed - triggers re-randomization) ---
        // Build the reduced NHG by removing the selected nexthop
        std::vector<std::string> remaining_nhs;
        for (const auto& nh : initial_nhg.getNextHops())
        {
            if (nh.ip_address.to_string() != selected_nh.ip_address.to_string())
            {
                remaining_nhs.push_back(nh.ip_address.to_string());
            }
        }
        
        NextHopGroupKey reduced_nhg(remaining_nhs[0] + "," + remaining_nhs[1]);
        
        RouteBulkContext ctx2(prefix.to_string(), true);
        ctx2.vrf_id = gVirtualRouterId;
        ctx2.ip_prefix = prefix;
        ctx2.nhg = reduced_nhg;

        // Force NHG creation to fail so re-randomization via addTempRoute is triggered
        // (otherwise addNextHopGroup would succeed via vslib, bypassing addTempRoute)
        EXPECT_CALL(*mock_sai_next_hop_group_api, create_next_hop_group(_, _, _, _))
            .WillRepeatedly(Return(SAI_STATUS_TABLE_FULL));

        // Re-randomization should occur because the currently selected NH is no longer valid
        EXPECT_CALL(*mock_sai_route_api,
                    set_route_entries_attribute(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillOnce(::testing::Invoke(
                [initial_nh_oid](uint32_t object_count,
                                 const sai_route_entry_t * /*route_entries*/,
                                 const sai_attribute_t *attr_list,
                                 sai_bulk_op_error_mode_t /*mode*/,
                                 sai_status_t *object_statuses) -> sai_status_t
                {
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        // Verify a different nexthop was selected (not the one that went down)
                        if (attr_list[i].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                        {
                            EXPECT_NE(attr_list[i].value.oid, initial_nh_oid);
                        }
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        gRouteOrch->addRoute(ctx2, reduced_nhg);
        gRouteOrch->gRouteBulker.flush();
        gRouteOrch->addRoutePost(ctx2, reduced_nhg);

        // Verify re-randomization occurred and desired_nhg_key was updated
        it = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(prefix);
        ASSERT_NE(it, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        ASSERT_EQ(it->second.nhg_key.getSize(), 1);  // Still temp route (single NH)
        ASSERT_EQ(it->second.desired_nhg_key.getSize(), 2);  // Desired now has 2 (reduced)
        ASSERT_TRUE(it->second.desired_nhg_key == reduced_nhg);
        
        // Verify that the nexthop that went down is NOT in the new desired_nhg_key
        bool found_removed_nh = false;
        for (const auto& nh : it->second.desired_nhg_key.getNextHops())
        {
            if (nh.ip_address.to_string() == selected_nh.ip_address.to_string())
            {
                found_removed_nh = true;
                break;
            }
        }
        ASSERT_FALSE(found_removed_nh) << "Nexthop that went down should not be in desired_nhg_key";

        // --- Step 5: Simulate successful NHG creation ---
        // Manually add the NHG to m_syncdNextHopGroups to simulate successful creation
        sai_object_id_t mock_nhg_id = 0x999999;  // Mock NHG SAI object ID
        NextHopGroupEntry nhg_entry;
        nhg_entry.next_hop_group_id = mock_nhg_id;
        
        // Add nexthop members to the group (only the remaining 2)
        uint32_t seq_id = 0;
        for (const auto& nh : reduced_nhg.getNextHops())
        {
            sai_object_id_t nh_id = gNeighOrch->getNextHopId(nh);
            NextHopGroupMemberEntry member_entry;
            member_entry.next_hop_id = nh_id;
            member_entry.seq_id = seq_id++;
            nhg_entry.nhopgroup_members[nh] = member_entry;
        }
        
        gRouteOrch->m_syncdNextHopGroups[reduced_nhg] = nhg_entry;

        // --- Step 6: Call addRoute again - this time it should succeed with full NHG ---
        RouteBulkContext ctx3(prefix.to_string(), true);
        ctx3.vrf_id = gVirtualRouterId;
        ctx3.ip_prefix = prefix;

        // Should update route to point to the NHG (not a temp single nexthop)
        EXPECT_CALL(*mock_sai_route_api,
                    set_route_entries_attribute(::testing::_, ::testing::_, ::testing::_, ::testing::_, ::testing::_))
            .WillOnce(::testing::Invoke(
                [mock_nhg_id](uint32_t object_count,
                              const sai_route_entry_t * /*route_entries*/,
                              const sai_attribute_t *attr_list,
                              sai_bulk_op_error_mode_t /*mode*/,
                              sai_status_t *object_statuses) -> sai_status_t
                {
                    for (uint32_t i = 0; i < object_count; ++i)
                    {
                        // Verify it's setting the NHG ID, not a single nexthop
                        if (attr_list[i].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID)
                        {
                            EXPECT_EQ(attr_list[i].value.oid, mock_nhg_id);
                        }
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }));

        bool result = gRouteOrch->addRoute(ctx3, reduced_nhg);
        gRouteOrch->gRouteBulker.flush();
        gRouteOrch->addRoutePost(ctx3, reduced_nhg);

        // addRoute returns false even on success (it's an internal method that queues operations)
        // Success is verified by checking m_syncdRoutes instead
        ASSERT_FALSE(result);

        // --- Step 7: Verify final state - route points to full 2-member NHG ---
        it = gRouteOrch->m_syncdRoutes[gVirtualRouterId].find(prefix);
        ASSERT_NE(it, gRouteOrch->m_syncdRoutes[gVirtualRouterId].end());
        
        // Route should now point to the full 2-member NHG, not a temp single nexthop
        ASSERT_EQ(it->second.nhg_key.getSize(), 2);
        ASSERT_TRUE(it->second.nhg_key == reduced_nhg);
        
        // desired_nhg_key is empty: route now directly points to NHG (no longer a temp route)
        ASSERT_EQ(it->second.desired_nhg_key.getSize(), 0);
    }

    TEST_F(RouteOrchTest, RouteOrch_RemoveRoutePrefixRunsAsyncPublisherFlush)
    {
        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"7.7.7.0/24", "SET",
                           {{"ifname", "Ethernet0"}, {"nexthop", "10.0.0.2"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        (void)gRouteOrch->removeRoutePrefix(IpPrefix("7.7.7.0/24"));
        ASSERT_TRUE(gRouteOrch->removeRoutePrefix(IpPrefix("7.7.7.0/24")));
    }

    TEST_F(RouteOrchTest, RemoveNhgAfterAllMembersInvalidatedWithoutReplacement)
    {
        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        // Add ECMP route with 2 nexthops (both already resolved in SetUp)
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"9.9.9.0/24", "SET",
                           {{"ifname", "Ethernet0,Ethernet0"},
                            {"nexthop", "10.0.0.2,10.0.0.3"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        // Verify the NHG was created
        NextHopGroupKey nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        ASSERT_NE(gRouteOrch->m_syncdNextHopGroups.find(nhg_key),
                  gRouteOrch->m_syncdNextHopGroups.end())
            << "NHG not found after adding ECMP route";

        // Invalidate both nexthops without calling validnexthop afterward.
        // This is the exact sequence MuxPrefixBasedNbrHandler::disable() performs:
        // it removes NHG members from SAI but does not add tunnel replacements.
        NextHopKey nh1(IpAddress("10.0.0.2"), "Ethernet0");
        NextHopKey nh2(IpAddress("10.0.0.3"), "Ethernet0");
        uint32_t count = 0;

        // Capture nexthop refcounts before invalidation
        auto refcount1_before = gNeighOrch->getNextHopRefCount(nh1);
        auto refcount2_before = gNeighOrch->getNextHopRefCount(nh2);
        ASSERT_GT(refcount1_before, 0);
        ASSERT_GT(refcount2_before, 0);

        ASSERT_TRUE(gRouteOrch->invalidnexthopinNextHopGroup(nh1, count));
        ASSERT_EQ(count, 1u);
        ASSERT_TRUE(gRouteOrch->invalidnexthopinNextHopGroup(nh2, count));
        ASSERT_EQ(count, 1u);

        // invalidnexthopinNextHopGroup only removes SAI members;
        // NeighOrch refcounts must remain unchanged until the NHG is destroyed.
        ASSERT_EQ(gNeighOrch->getNextHopRefCount(nh1), refcount1_before);
        ASSERT_EQ(gNeighOrch->getNextHopRefCount(nh2), refcount2_before);

        // Delete the route — triggers removeNextHopGroup which decrements refcounts
        auto fail_before = sai_fail_count;

        entries.clear();
        entries.push_back({"9.9.9.0/24", "DEL", {}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        ASSERT_EQ(sai_fail_count, fail_before)
            << "Route deletion should not trigger any SAI failures";

        ASSERT_EQ(gRouteOrch->m_syncdNextHopGroups.find(nhg_key),
                  gRouteOrch->m_syncdNextHopGroups.end())
            << "NHG should be removed after route deletion";

        // After NHG destruction, refcounts must be decremented
        ASSERT_EQ(gNeighOrch->getNextHopRefCount(nh1), refcount1_before - 1);
        ASSERT_EQ(gNeighOrch->getNextHopRefCount(nh2), refcount2_before - 1);
    }

    // An explicit primary_nh_count=0 is invalid -- a well-behaved producer omits
    // the field for non-protection routes. Orchagent must warn and drop the row;
    // no route is programmed.
    TEST_F(RouteOrchTest, RouteOrchProtNhgZeroPrimaryCountSkipped)
    {
        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "4.4.4.4/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3"},
              {"primary_nh_count", "0"} }});
        routeConsumer->addToSync(entries);

        auto base_create = create_route_count;
        auto base_set    = set_route_count;

        static_cast<Orch *>(gRouteOrch)->doTask();

        // Row dropped: no route create or set, and the entry is not retried.
        EXPECT_EQ(create_route_count, base_create);
        EXPECT_EQ(set_route_count, base_set);
        EXPECT_EQ(sai_fail_count, 0);
    }

    // Happy path: a plain IPv4 route with 0 < primary_nh_count <
    // total nexthops, on a platform where SW protection is supported, creates a
    // two-level protection NHG (outer PROTECTION group over per-role inner ECMPs)
    // and programs exactly one SAI route. This is the positive counterpart to the
    // truncation/zero-count error paths above.
    //
    // NHG creation is left to forward to the real VS (the fixture's default
    // ON_CALL), so the outer PROTECTION group + inner ECMPs get real, meta-tracked
    // OIDs -- fake OIDs would fail the route-create reference check and get the
    // just-created PNHG cleaned back out. The VS advertises PROTECTION as a
    // supported NHG type, so isProtectionSupported() is true without forcing.
    TEST_F(RouteOrchTest, RouteOrchProtNhgHappyPath)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());

        // Two standby underlays alongside the fixture's 10.0.0.2 / 10.0.0.3, so
        // both roles have >= 2 members (a recursive inner ECMP on each side).
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        neighborTable.set("Ethernet0:10.0.0.4",
                          { {"neigh", "00:00:0a:00:00:04"}, {"family", "IPv4"} });
        neighborTable.set("Ethernet0:10.0.0.5",
                          { {"neigh", "00:00:0a:00:00:05"}, {"family", "IPv4"} });
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);

        auto base_create = create_route_count;
        static_cast<Orch *>(gRouteOrch)->doTask();

        // The outer SW-driven protection NHG was created for the
        // primary/standby partition...
        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);
        EXPECT_TRUE(gNhgOrch->hasProtNhg(prot_key));

        // RouteOrch elects NeighOrch liveness as the group's observation
        // source, so NhgOrch drives its switchover.
        EXPECT_EQ(gNhgOrch->getProtNhg(prot_key).getObservationSource(),
                  ProtNhgObservationSource::NEIGH_LIVENESS);

        // ...and exactly one SAI route was programmed for the prefix.
        EXPECT_EQ(create_route_count, base_create + 1);
        EXPECT_EQ(sai_fail_count, 0);

        // Tear the route down: covers route-delete -> refcount 0 -> removeProtNhg.
        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));

        // Remove the neighbors this test added, as the rest of the file does.
        neighborTable.del("Ethernet0:10.0.0.4");
        neighborTable.del("Ethernet0:10.0.0.5");
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();
    }

    // Two prefixes sharing one protection NHG, then removing one of them.
    //
    // This is the regression test for the two refcount bugs in addRoutePost():
    // releasing the group before re-claiming it on a same-key reprogram, and
    // the create-failure cleanup falling through into the increment. Both only
    // surface when the group's refcount is shared, because a protection NHG
    // frees itself at zero -- unlike a plain NHG, whose decrement frees nothing.
    TEST_F(RouteOrchTest, RouteOrchProtNhgSharedByTwoPrefixes)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());

        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        neighborTable.set("Ethernet0:10.0.0.4",
                          { {"neigh", "00:00:0a:00:00:04"}, {"family", "IPv4"} });
        neighborTable.set("Ethernet0:10.0.0.5",
                          { {"neigh", "00:00:0a:00:00:05"}, {"family", "IPv4"} });
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        const std::vector<FieldValueTuple> prot_fvs = {
            {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
            {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
            {"primary_nh_count", "2"} };

        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);

        // Both prefixes resolve to the same partition, so they share one group.
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET", prot_fvs });
        entries.push_back({ "6.6.6.6/32", "SET", prot_fvs });
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        ASSERT_TRUE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNhgOrch->getProtNhgRefCount(prot_key), 2u);
        sai_object_id_t prot_oid = gNhgOrch->getProtNhgId(prot_key);
        EXPECT_NE(prot_oid, SAI_NULL_OBJECT_ID);

        // Re-program one prefix with the identical key. The group must survive
        // with its refcount intact: releasing before the re-claim would destroy
        // it at refcount 1 and then throw out of the increment.
        std::deque<KeyOpFieldsValuesTuple> reprogram;
        reprogram.push_back({ "5.5.5.5/32", "SET", prot_fvs });
        routeConsumer->addToSync(reprogram);
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_TRUE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNhgOrch->getProtNhgRefCount(prot_key), 2u);
        EXPECT_EQ(gNhgOrch->getProtNhgId(prot_key), prot_oid);

        // Removing one prefix drops the refcount but must not free the group,
        // since the other prefix still points at it.
        std::deque<KeyOpFieldsValuesTuple> del_one;
        del_one.push_back({ "6.6.6.6/32", "DEL", {} });
        routeConsumer->addToSync(del_one);
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_TRUE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNhgOrch->getProtNhgRefCount(prot_key), 1u);
        EXPECT_EQ(gNhgOrch->getProtNhgId(prot_key), prot_oid);

        // The last prefix goes: now the group is released.
        std::deque<KeyOpFieldsValuesTuple> del_last;
        del_last.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del_last);
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(sai_fail_count, 0);

        neighborTable.del("Ethernet0:10.0.0.4");
        neighborTable.del("Ethernet0:10.0.0.5");
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();
    }

    // Truncation fallback: the producer asks for protection via primary_nh_count,
    // but SAI does not advertise SW PROTECTION. We must program plain ECMP over
    // the primaries only -- never spreading BGP traffic onto the standbys -- and
    // create no protection NHG.
    TEST_F(RouteOrchTest, RouteOrchProtNhgUnsupportedTruncatesToPrimaries)
    {
        // Pin the cached probe result to "unsupported" for this test.
        bool saved_checked = gNhgOrch->m_protCapChecked;
        bool saved_sw = gNhgOrch->m_protectionSupported;
        gNhgOrch->m_protCapChecked = true;
        gNhgOrch->m_protectionSupported = false;
        ASSERT_FALSE(gNhgOrch->isProtectionSupported());

        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        neighborTable.set("Ethernet0:10.0.0.4",
                          { {"neigh", "00:00:0a:00:00:04"}, {"family", "IPv4"} });
        neighborTable.set("Ethernet0:10.0.0.5",
                          { {"neigh", "00:00:0a:00:00:05"}, {"family", "IPv4"} });
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "7.7.7.7/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        NextHopGroupKey full_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0,"
                                     "10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);

        // No protection group, and the route's ECMP spans the primaries only.
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_TRUE(gRouteOrch->hasNextHopGroup(primary_nhg_key));
        EXPECT_FALSE(gRouteOrch->hasNextHopGroup(full_nhg_key));
        EXPECT_EQ(sai_fail_count, 0);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "7.7.7.7/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();

        neighborTable.del("Ethernet0:10.0.0.4");
        neighborTable.del("Ethernet0:10.0.0.5");
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        gNhgOrch->m_protCapChecked = saved_checked;
        gNhgOrch->m_protectionSupported = saved_sw;
    }

    // Helpers for the protection temp-route tests below.
    static void setNeighbors(Table &neighborTable, const std::vector<std::string> &ips)
    {
        for (const auto &ip : ips)
        {
            char mac[18];
            snprintf(mac, sizeof(mac), "00:00:0a:00:00:%02x",
                     std::stoi(ip.substr(ip.rfind('.') + 1)));
            neighborTable.set("Ethernet0:" + ip, { {"neigh", mac}, {"family", "IPv4"} });
        }
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();
    }

    static void delNeighbors(Table &neighborTable, const std::vector<std::string> &ips)
    {
        for (const auto &ip : ips)
        {
            neighborTable.del("Ethernet0:" + ip);
        }
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();
    }

    static bool hasNh(const std::string &ip)
    {
        return gNeighOrch->hasNextHop(NextHopKey(ip + "@Ethernet0"));
    }

    /* What the SAI route for prefix forwards to. */
    static sai_object_id_t routeNextHop(const string &prefix)
    {
        sai_route_entry_t entry = {};
        entry.vr_id = gVirtualRouterId;
        entry.switch_id = gSwitchId;
        swss::copy(entry.destination, IpPrefix(prefix));
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        if (sai_route_api->get_route_entry_attribute(&entry, 1, &attr) != SAI_STATUS_SUCCESS)
        {
            return SAI_NULL_OBJECT_ID;
        }
        return attr.value.oid;
    }

    static const RouteNhg &syncdRoute(const std::string &prefix)
    {
        return gRouteOrch->m_syncdRoutes.at(gVirtualRouterId).at(IpPrefix(prefix));
    }

    // Primaries resolved, standbys not: the route forwards through one primary
    // as a temporary next hop and stays pending. It keeps that next hop while
    // the standbys resolve one by one, then moves to the protection NHG.
    TEST_F(RouteOrchTest, RouteOrchProtNhgTempPrimaryUntilAllResolved)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        ASSERT_FALSE(hasNh("10.0.0.4") || hasNh("10.0.0.5"));

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        NextHopGroupKey full_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0,"
                                     "10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);
        NextHopKey p1("10.0.0.2@Ethernet0"), p2("10.0.0.3@Ethernet0");
        int p1_ref = gNeighOrch->getNextHopRefCount(p1);
        int p2_ref = gNeighOrch->getNextHopRefCount(p2);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);

        auto base_create = create_route_count;
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_EQ(create_route_count, base_create + 1);
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        RouteNhg temp = syncdRoute("5.5.5.5/32");
        EXPECT_TRUE(temp.prot_nhg_key.empty());
        ASSERT_EQ(temp.nhg_key.getSize(), 1u);
        NextHopKey temp_nh = *temp.nhg_key.getNextHops().begin();
        EXPECT_TRUE(primary_nhg_key.contains(temp_nh));
        EXPECT_EQ(temp.desired_nhg_key, full_nhg_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(temp_nh));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        // One standby resolves: still incomplete, keep the same next hop.
        setNeighbors(neighborTable, { "10.0.0.4" });
        auto base_set = set_route_count;
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(set_route_count, base_set);
        EXPECT_EQ(syncdRoute("5.5.5.5/32").nhg_key, NextHopGroupKey(temp_nh.to_string()));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(temp_nh));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        // Last member resolves: the route moves to the protection NHG.
        setNeighbors(neighborTable, { "10.0.0.5" });
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_TRUE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNhgOrch->getProtNhgRefCount(prot_key), 1u);
        EXPECT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, prot_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNhgOrch->getProtNhgId(prot_key));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p1), p1_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p2), p2_ref);
        EXPECT_EQ(sai_fail_count, 0);

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    // Only standbys resolved: forward through a standby, move to a primary as
    // soon as one is usable even though the other primary is still missing.
    TEST_F(RouteOrchTest, RouteOrchProtNhgTempStandbyMovesToPrimary)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        ASSERT_FALSE(hasNh("10.0.0.4") || hasNh("10.0.0.5"));

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        NextHopGroupKey primary_nhg_key("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);
        NextHopKey s1("10.0.0.2@Ethernet0"), s2("10.0.0.3@Ethernet0");
        NextHopKey p1("10.0.0.4@Ethernet0"), p2("10.0.0.5@Ethernet0");
        int s1_ref = gNeighOrch->getNextHopRefCount(s1);
        int s2_ref = gNeighOrch->getNextHopRefCount(s2);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.4,10.0.0.5,10.0.0.2,10.0.0.3"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        ASSERT_EQ(syncdRoute("5.5.5.5/32").nhg_key.getSize(), 1u);
        NextHopKey temp_nh = *syncdRoute("5.5.5.5/32").nhg_key.getNextHops().begin();
        EXPECT_TRUE(standby_nhg_key.contains(temp_nh));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(temp_nh));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(temp_nh),
                  (temp_nh == s1 ? s1_ref : s2_ref) + 1);

        // The standby's reference moves to the primary.
        setNeighbors(neighborTable, { "10.0.0.4" });
        int p1_ref = gNeighOrch->getNextHopRefCount(p1);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").nhg_key, NextHopGroupKey("10.0.0.4@Ethernet0"));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(p1));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p1), p1_ref + 1);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(s1), s1_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(s2), s2_ref);
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        setNeighbors(neighborTable, { "10.0.0.5" });
        int p2_ref = gNeighOrch->getNextHopRefCount(p2);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, prot_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNhgOrch->getProtNhgId(prot_key));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(s1), s1_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(s2), s2_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p1), p1_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p2), p2_ref);
        EXPECT_EQ(sai_fail_count, 0);

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    // No member resolved: nothing is programmed; a DEL while pending leaves
    // nothing behind.
    TEST_F(RouteOrchTest, RouteOrchProtNhgNoMemberResolvedNotProgrammed)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        for (const auto &ip : { "10.0.0.90", "10.0.0.91", "10.0.0.92", "10.0.0.93" })
        {
            ASSERT_FALSE(hasNh(ip));
        }

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.90,10.0.0.91,10.0.0.92,10.0.0.93"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);

        auto base_create = create_route_count;
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(create_route_count, base_create);
        EXPECT_EQ(gRouteOrch->m_syncdRoutes.at(gVirtualRouterId).count(IpPrefix("5.5.5.5/32")), 0u);
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(create_route_count, base_create);
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);
        EXPECT_EQ(sai_fail_count, 0);
    }

    // The move from the temporary next hop to the protection NHG fails in SAI:
    // the route keeps its temporary next hop, the unclaimed protection NHG is
    // released, and the next retry completes the move.
    TEST_F(RouteOrchTest, RouteOrchProtNhgTempKeptWhenProtSetFails)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        ASSERT_FALSE(hasNh("10.0.0.4") || hasNh("10.0.0.5"));

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        NextHopGroupKey temp_key = syncdRoute("5.5.5.5/32").nhg_key;
        ASSERT_EQ(temp_key.getSize(), 1u);
        NextHopKey temp_nh = *temp_key.getNextHops().begin();
        int temp_ref = gNeighOrch->getNextHopRefCount(temp_nh);

        setNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
        set_route_fail_status = SAI_STATUS_INSUFFICIENT_RESOURCES;
        static_cast<Orch *>(gRouteOrch)->doTask();
        set_route_fail_status = SAI_STATUS_SUCCESS;

        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(syncdRoute("5.5.5.5/32").nhg_key, temp_key);
        EXPECT_TRUE(syncdRoute("5.5.5.5/32").prot_nhg_key.empty());
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(temp_nh));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(temp_nh), temp_ref);
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, prot_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNhgOrch->getProtNhgId(prot_key));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    // A route already on a protection NHG is updated with a member that is
    // not resolved yet: it drops to a temporary primary next hop, releases the
    // old protection NHG, and moves to the new one once the member resolves.
    TEST_F(RouteOrchTest, RouteOrchProtNhgUpdateWithUnresolvedMemberUsesTemp)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        ASSERT_FALSE(hasNh("10.0.0.4") || hasNh("10.0.0.5"));
        setNeighbors(neighborTable, { "10.0.0.4" });

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        string old_key = NhgOrch::buildProtNhgKey(primary_nhg_key,
                                                  NextHopGroupKey("10.0.0.4@Ethernet0"));
        string new_key = NhgOrch::buildProtNhgKey(primary_nhg_key,
                             NextHopGroupKey("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0"));

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, old_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNhgOrch->getProtNhgId(old_key));

        entries.clear();
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_FALSE(gNhgOrch->hasProtNhg(old_key));
        EXPECT_FALSE(gNhgOrch->hasProtNhg(new_key));
        EXPECT_TRUE(syncdRoute("5.5.5.5/32").prot_nhg_key.empty());
        ASSERT_EQ(syncdRoute("5.5.5.5/32").nhg_key.getSize(), 1u);
        NextHopKey temp_nh = *syncdRoute("5.5.5.5/32").nhg_key.getNextHops().begin();
        EXPECT_TRUE(primary_nhg_key.contains(temp_nh));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(temp_nh));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        setNeighbors(neighborTable, { "10.0.0.5" });
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, new_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNhgOrch->getProtNhgId(new_key));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(new_key));
        EXPECT_EQ(sai_fail_count, 0);

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    // Every member is resolved but there is no room for the protection NHG:
    // the route forwards through a temporary primary and moves to the
    // protection NHG once there is room.
    TEST_F(RouteOrchTest, RouteOrchProtNhgTempWhenProtCreateFails)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        setNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);
        NextHopKey p1("10.0.0.2@Ethernet0"), p2("10.0.0.3@Ethernet0");
        int p1_ref = gNeighOrch->getNextHopRefCount(p1);
        int p2_ref = gNeighOrch->getNextHopRefCount(p2);

        auto saved_max = gRouteOrch->m_maxNextHopGroupCount;
        gRouteOrch->m_maxNextHopGroupCount =
            gRouteOrch->getNhgCount() + NhgBase::getSyncedCount();
        ASSERT_FALSE(gNhgOrch->hasNhgCapacity(3));

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        ASSERT_EQ(syncdRoute("5.5.5.5/32").nhg_key.getSize(), 1u);
        NextHopKey temp_nh = *syncdRoute("5.5.5.5/32").nhg_key.getNextHops().begin();
        EXPECT_TRUE(primary_nhg_key.contains(temp_nh));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(temp_nh));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(temp_nh),
                  (temp_nh == p1 ? p1_ref : p2_ref) + 1);
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        // Still no room: the route keeps the same temporary next hop.
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").nhg_key, NextHopGroupKey(temp_nh.to_string()));

        gRouteOrch->m_maxNextHopGroupCount = saved_max;
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, prot_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNhgOrch->getProtNhgId(prot_key));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p1), p1_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p2), p2_ref);
        EXPECT_EQ(sai_fail_count, 0);

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    // The selected temporary next hop goes down while the route is pending:
    // the route moves to a standby, and back to the primary when it recovers.
    TEST_F(RouteOrchTest, RouteOrchProtNhgTempMovesWhenTempGoesDown)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        ASSERT_FALSE(hasNh("10.0.0.4") || hasNh("10.0.0.5"));

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        // Primaries .2 and .5, standbys .3 and .4: only .2 and .3 resolved.
        NextHopGroupKey primary_nhg_key("10.0.0.2@Ethernet0,10.0.0.5@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.3@Ethernet0,10.0.0.4@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key);
        NextHopKey p("10.0.0.2@Ethernet0"), s("10.0.0.3@Ethernet0");
        int p_ref = gNeighOrch->getNextHopRefCount(p);
        int s_ref = gNeighOrch->getNextHopRefCount(s);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.5,10.0.0.3,10.0.0.4"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").nhg_key, NextHopGroupKey(p.to_string()));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(p));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p), p_ref + 1);

        ASSERT_TRUE(gNeighOrch->setNextHopFlag(p, NHFLAGS_IFDOWN));
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").nhg_key, NextHopGroupKey(s.to_string()));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(s));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p), p_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(s), s_ref + 1);
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        ASSERT_TRUE(gNeighOrch->clearNextHopFlag(p, NHFLAGS_IFDOWN));
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").nhg_key, NextHopGroupKey(p.to_string()));
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNeighOrch->getNextHopId(p));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p), p_ref + 1);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(s), s_ref);

        setNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, prot_key);
        EXPECT_EQ(routeNextHop("5.5.5.5/32"), gNhgOrch->getProtNhgId(prot_key));
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(p), p_ref);
        EXPECT_EQ(gNeighOrch->getNextHopRefCount(s), s_ref);
        EXPECT_EQ(sai_fail_count, 0);

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    // Two prefixes take a new protection NHG in the same bulk and the first
    // create fails. The group must survive for the second prefix, which
    // already points at it: cleanup waits until every post has run.
    TEST_F(RouteOrchTest, RouteOrchProtNhgSharedBulkCreateFailureKeepsGroup)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        ASSERT_FALSE(hasNh("10.0.0.4") || hasNh("10.0.0.5"));
        setNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        const std::vector<FieldValueTuple> prot_fvs = {
            {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
            {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
            {"primary_nh_count", "2"} };
        string prot_key = NhgOrch::buildProtNhgKey(
            NextHopGroupKey("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0"),
            NextHopGroupKey("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0"));

        // m_toSync is ordered by key, so 5.5.5.5 is posted before 6.6.6.6.
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET", prot_fvs });
        entries.push_back({ "6.6.6.6/32", "SET", prot_fvs });
        routeConsumer->addToSync(entries);

        // The VS SAI refuses to remove an in-use group, which would hide an
        // early removal; assert that no removal is even attempted.
        EXPECT_CALL(*mock_sai_next_hop_group_api, remove_next_hop_group(_)).Times(0);
        create_route_fail_prefix = "5.5.5.5/32";
        create_route_fail_status = SAI_STATUS_INSUFFICIENT_RESOURCES;
        static_cast<Orch *>(gRouteOrch)->doTask();
        create_route_fail_prefix.clear();
        create_route_fail_status = SAI_STATUS_SUCCESS;
        ::testing::Mock::VerifyAndClearExpectations(mock_sai_next_hop_group_api);

        ASSERT_TRUE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gNhgOrch->getProtNhgRefCount(prot_key), 1u);
        EXPECT_EQ(syncdRoute("6.6.6.6/32").prot_nhg_key, prot_key);
        EXPECT_EQ(routeConsumer->m_toSync.count("6.6.6.6/32"), 0u);
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 1u);

        // The retry succeeds and shares the same group.
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(gNhgOrch->getProtNhgRefCount(prot_key), 2u);
        EXPECT_EQ(syncdRoute("5.5.5.5/32").prot_nhg_key, prot_key);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        del.push_back({ "6.6.6.6/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    // Route create returns ITEM_ALREADY_EXISTS for a protected route (another
    // orch owns the prefix). The unclaimed protection NHG is released, and no
    // RouteOrch ECMP group is touched for the full next-hop set.
    TEST_F(RouteOrchTest, RouteOrchProtNhgCreateAlreadyExistsReleasesGroup)
    {
        ASSERT_TRUE(gNhgOrch->isProtectionSupported());
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        ASSERT_TRUE(hasNh("10.0.0.2") && hasNh("10.0.0.3"));
        ASSERT_FALSE(hasNh("10.0.0.4") || hasNh("10.0.0.5"));
        setNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });

        auto *routeConsumer =
            dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        NextHopGroupKey full_nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0,"
                                     "10.0.0.4@Ethernet0,10.0.0.5@Ethernet0");
        string prot_key = NhgOrch::buildProtNhgKey(
            NextHopGroupKey("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0"),
            NextHopGroupKey("10.0.0.4@Ethernet0,10.0.0.5@Ethernet0"));

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ "5.5.5.5/32", "SET",
            { {"ifname",           "Ethernet0,Ethernet0,Ethernet0,Ethernet0"},
              {"nexthop",          "10.0.0.2,10.0.0.3,10.0.0.4,10.0.0.5"},
              {"primary_nh_count", "2"} }});
        routeConsumer->addToSync(entries);

        create_route_fail_prefix = "5.5.5.5/32";
        create_route_fail_status = SAI_STATUS_ITEM_ALREADY_EXISTS;
        static_cast<Orch *>(gRouteOrch)->doTask();
        create_route_fail_prefix.clear();
        create_route_fail_status = SAI_STATUS_SUCCESS;

        EXPECT_FALSE(gNhgOrch->hasProtNhg(prot_key));
        EXPECT_EQ(gRouteOrch->m_syncdNextHopGroups.count(full_nhg_key), 0u);
        EXPECT_EQ(gRouteOrch->m_syncdRoutes.at(gVirtualRouterId).count(IpPrefix("5.5.5.5/32")), 0u);

        std::deque<KeyOpFieldsValuesTuple> del;
        del.push_back({ "5.5.5.5/32", "DEL", {} });
        routeConsumer->addToSync(del);
        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_EQ(routeConsumer->m_toSync.count("5.5.5.5/32"), 0u);

        delNeighbors(neighborTable, { "10.0.0.4", "10.0.0.5" });
    }

    /*
     * A NEXTHOP_GROUP_TABLE SET that grows a single next hop into a group
     * changes its SAI ID, and the route on its index follows. Later SETs that
     * shrink the group to one next hop and grow it again keep the ID.
     */
    TEST_F(RouteOrchTest, NhgSetBetweenOneAndSeveralNextHopsMovesItsRoute)
    {
        const string index = "nhg_replace";
        const IpPrefix prefix("2.2.3.0/24");

        auto nhg_consumer = dynamic_cast<Consumer *>(gNhgOrch->getExecutor(APP_NEXTHOP_GROUP_TABLE_NAME));
        auto route_consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(nhg_consumer, nullptr);
        ASSERT_NE(route_consumer, nullptr);

        auto feed = [](Consumer *consumer, Orch *orch, const KeyOpFieldsValuesTuple &entry) {
            deque<KeyOpFieldsValuesTuple> entries{entry};
            consumer->addToSync(entries);
            orch->doTask();
        };
        auto routeNextHopId = [&prefix]() {
            sai_route_entry_t route_entry;
            route_entry.vr_id = gVirtualRouterId;
            route_entry.switch_id = gSwitchId;
            swss::copy(route_entry.destination, prefix);
            sai_attribute_t attr;
            attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
            attr.value.oid = SAI_NULL_OBJECT_ID;
            EXPECT_EQ(sai_route_api->get_route_entry_attribute(&route_entry, 1, &attr), SAI_STATUS_SUCCESS);
            return attr.value.oid;
        };

        feed(nhg_consumer, gNhgOrch, {index, "SET", {{"nexthop", "10.0.0.2"}, {"ifname", "Ethernet0"}}});
        ASSERT_TRUE(gNhgOrch->hasNhg(index));
        const sai_object_id_t nh2_id = gNeighOrch->getNextHopId(NextHopKey("10.0.0.2@Ethernet0"));
        ASSERT_EQ(gNhgOrch->getNhg(index).getId(), nh2_id);

        feed(route_consumer, gRouteOrch, {prefix.to_string(), "SET", {{"nexthop_group", index}}});
        ASSERT_EQ(routeNextHopId(), nh2_id);

        feed(nhg_consumer, gNhgOrch, {index, "SET", {{"nexthop", "10.0.0.2,10.0.0.3"}, {"ifname", "Ethernet0,Ethernet0"}}});
        EXPECT_TRUE(nhg_consumer->m_toSync.empty());
        const sai_object_id_t group_id = gNhgOrch->getNhg(index).getId();
        EXPECT_NE(group_id, nh2_id);
        EXPECT_EQ(routeNextHopId(), group_id);

        /* Back to one next hop, and to two again: the SAI group stays, so the
         * route is not touched. */
        feed(nhg_consumer, gNhgOrch, {index, "SET", {{"nexthop", "10.0.0.3"}, {"ifname", "Ethernet0"}}});
        EXPECT_TRUE(nhg_consumer->m_toSync.empty());
        EXPECT_EQ(gNhgOrch->getNhg(index).getId(), group_id);
        EXPECT_EQ(routeNextHopId(), group_id);

        feed(nhg_consumer, gNhgOrch, {index, "SET", {{"nexthop", "10.0.0.2,10.0.0.3"}, {"ifname", "Ethernet0,Ethernet0"}}});
        EXPECT_TRUE(nhg_consumer->m_toSync.empty());
        EXPECT_EQ(gNhgOrch->getNhg(index).getId(), group_id);
        EXPECT_EQ(routeNextHopId(), group_id);

        feed(route_consumer, gRouteOrch, {prefix.to_string(), "DEL", {}});
        feed(nhg_consumer, gNhgOrch, {index, "DEL", {}});
        ASSERT_FALSE(gNhgOrch->hasNhg(index));
    }

    /*
     * A router interface cannot be a group member, so a SAI group that shrinks
     * to a router interface next hop is replaced: the route moves to the
     * router interface and the SAI group is removed.
     */
    TEST_F(RouteOrchTest, NhgSetFromSeveralNextHopsToARouterInterfaceMovesItsRoute)
    {
        const string index = "nhg_to_rif";
        const IpPrefix prefix("2.2.4.0/24");

        auto nhg_consumer = dynamic_cast<Consumer *>(gNhgOrch->getExecutor(APP_NEXTHOP_GROUP_TABLE_NAME));
        auto route_consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(nhg_consumer, nullptr);
        ASSERT_NE(route_consumer, nullptr);

        auto feed = [](Consumer *consumer, Orch *orch, const KeyOpFieldsValuesTuple &entry) {
            deque<KeyOpFieldsValuesTuple> entries{entry};
            consumer->addToSync(entries);
            orch->doTask();
        };
        auto routeNextHopId = [&prefix]() {
            sai_route_entry_t route_entry;
            route_entry.vr_id = gVirtualRouterId;
            route_entry.switch_id = gSwitchId;
            swss::copy(route_entry.destination, prefix);
            sai_attribute_t attr;
            attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
            attr.value.oid = SAI_NULL_OBJECT_ID;
            EXPECT_EQ(sai_route_api->get_route_entry_attribute(&route_entry, 1, &attr), SAI_STATUS_SUCCESS);
            return attr.value.oid;
        };
        auto groupExists = [](sai_object_id_t group_id) {
            sai_attribute_t attr;
            attr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
            return sai_next_hop_group_api->get_next_hop_group_attribute(group_id, 1, &attr) == SAI_STATUS_SUCCESS;
        };

        feed(nhg_consumer, gNhgOrch, {index, "SET", {{"nexthop", "10.0.0.2,10.0.0.3"}, {"ifname", "Ethernet0,Ethernet0"}}});
        ASSERT_TRUE(gNhgOrch->hasNhg(index));
        const sai_object_id_t group_id = gNhgOrch->getNhg(index).getId();
        ASSERT_TRUE(groupExists(group_id));

        feed(route_consumer, gRouteOrch, {prefix.to_string(), "SET", {{"nexthop_group", index}}});
        ASSERT_EQ(routeNextHopId(), group_id);

        feed(nhg_consumer, gNhgOrch, {index, "SET", {{"nexthop", "0.0.0.0"}, {"ifname", "Ethernet0"}}});
        EXPECT_TRUE(nhg_consumer->m_toSync.empty());
        const sai_object_id_t rif_id = gIntfsOrch->getRouterIntfsId("Ethernet0");
        ASSERT_NE(rif_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(gNhgOrch->getNhg(index).getId(), rif_id);
        EXPECT_EQ(routeNextHopId(), rif_id);
        EXPECT_FALSE(groupExists(group_id));

        feed(route_consumer, gRouteOrch, {prefix.to_string(), "DEL", {}});
        feed(nhg_consumer, gNhgOrch, {index, "DEL", {}});
        ASSERT_FALSE(gNhgOrch->hasNhg(index));
    }

    /*
     * Routes through neighbors on the SVI of a VNI VLAN (default VRF, no L3 VNI)
     * whose MAC is behind a remote VTEP.
     */
    static const string TN_IP = "192.168.0.10";
    static const string TN_IP2 = "192.168.0.11";
    static const string TN_MAC = "62:f9:65:10:2f:01";
    static const string TN_MAC2 = "62:f9:65:10:2f:03";
    static const NeighborEntry TN_NEIGH = NeighborEntry(TN_IP, string("Vlan1000"));
    static const NeighborEntry TN_NEIGH2 = NeighborEntry(TN_IP2, string("Vlan1000"));

    class RouteOrchTunnelMacTest : public RouteOrchTest
    {
    protected:
        VxlanTunnelOrch *m_vxlanTunnelOrch = nullptr;

        void TearDown() override
        {
            RouteOrchTest::TearDown();
            delete m_vxlanTunnelOrch;
            m_vxlanTunnelOrch = nullptr;
        }

        void SetUp() override
        {
            RouteOrchTest::SetUp();

            /* FdbOrch resolves a remote VTEP to its tunnel port through this orch */
            m_vxlanTunnelOrch = new VxlanTunnelOrch(m_state_db.get(), m_app_db.get(), APP_VXLAN_TUNNEL_TABLE_NAME);
            m_vxlanTunnelOrch->is_dip_tunnel_supported = true;
            gDirectory.set(m_vxlanTunnelOrch);

            Table vlanTable(m_app_db.get(), APP_VLAN_TABLE_NAME);
            Table vlanMemberTable(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);
            vlanTable.set("Vlan1000", { { "admin_status", "up" }, { "mtu", "9100" } });
            vlanMemberTable.set("Vlan1000:Ethernet12", { { "tagging_mode", "untagged" } });
            vlanMemberTable.set("Vlan1000:Ethernet16", { { "tagging_mode", "untagged" } });
            vlanMemberTable.set("Vlan1000:Ethernet20", { { "tagging_mode", "untagged" } });
            gPortsOrch->addExistingData(&vlanTable);
            gPortsOrch->addExistingData(&vlanMemberTable);
            static_cast<Orch *>(gPortsOrch)->doTask();

            Table intfTable(m_app_db.get(), APP_INTF_TABLE_NAME);
            intfTable.set("Vlan1000", { { "NULL", "NULL" }, { "mac_addr", "00:00:00:00:00:00" } });
            intfTable.set("Vlan1000:192.168.0.1/24", { { "scope", "global" }, { "family", "IPv4" } });
            gIntfsOrch->addExistingData(&intfTable);
            static_cast<Orch *>(gIntfsOrch)->doTask();

            /*
             * The FDB API is the virtual switch here and wants a real bridge port:
             * each tunnel port borrows the one of a spare VLAN member.
             */
            const map<string, string> tunnels = { { "1.1.1.1", "Ethernet16" }, { "2.2.2.2", "Ethernet20" } };
            for (const auto &t : tunnels)
            {
                string alias = "Port_EVPN_" + t.first;
                sai_object_id_t bp = gPortsOrch->m_portList[t.second].m_bridge_port_id;
                ASSERT_NE(bp, SAI_NULL_OBJECT_ID);
                Port port(alias, Port::TUNNEL);
                port.m_bridge_port_id = bp;
                gPortsOrch->m_portList[alias] = port;
                gPortsOrch->saiOidToAlias[bp] = alias;
                gPortsOrch->m_portList["Vlan1000"].m_members.insert(alias);
            }
        }

        FdbEntry TnFdbEntry(const string &mac)
        {
            Port vlan_port;
            gPortsOrch->getPort("Vlan1000", vlan_port);

            FdbEntry fdb_entry;
            fdb_entry.mac = MacAddress(mac);
            fdb_entry.bv_id = vlan_port.m_vlan_info.vlan_oid;
            return fdb_entry;
        }

        void LearnNeighbor(const string &ip, const string &mac)
        {
            Table neigh_table = Table(m_app_db.get(), APP_NEIGH_TABLE_NAME);
            string key = string("Vlan1000") + neigh_table.getTableNameSeparator() + ip;
            neigh_table.set(key, { { "neigh", mac }, { "family", "IPv4" } });
            gNeighOrch->addExistingData(&neigh_table);
            static_cast<Orch *>(gNeighOrch)->doTask();
            neigh_table.del(key);
        }

        void RemoteMac(const string &mac, const string &vtep, bool add = true)
        {
            auto consumer = dynamic_cast<Consumer *>(gFdbOrch->getExecutor(APP_VXLAN_FDB_TABLE_NAME));
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({ string("Vlan1000:") + mac, add ? SET_COMMAND : DEL_COMMAND, {
                { "vni", "1000" }, { "type", "dynamic" }, { "remote_vtep", vtep } } });
            consumer->addToSync(entries);
            static_cast<Orch *>(gFdbOrch)->doTask();
        }

        string MacPort(const string &mac)
        {
            auto it = gFdbOrch->m_entries.find(TnFdbEntry(mac));
            Port port;
            if (it == gFdbOrch->m_entries.end() ||
                !gPortsOrch->getPortByBridgePortId(it->second.bridge_port_id, port))
            {
                return "";
            }
            return port.m_alias;
        }

        void LocalMacMove(const string &mac, sai_fdb_event_t event = SAI_FDB_EVENT_MOVE)
        {
            Port eth, vlan;
            gPortsOrch->getPort("Ethernet12", eth);
            gPortsOrch->getPort("Vlan1000", vlan);
            sai_fdb_entry_t entry;
            memcpy(entry.mac_address, MacAddress(mac).getMac(), 6);
            entry.switch_id = gSwitchId;
            entry.bv_id = vlan.m_vlan_info.vlan_oid;
            gFdbOrch->update(event, &entry, eth.m_bridge_port_id, SAI_FDB_ENTRY_TYPE_DYNAMIC);
        }

        void Route(const string &prefix, const string &nexthops, const string &ifnames)
        {
            auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({ prefix, SET_COMMAND, { { "ifname", ifnames }, { "nexthop", nexthops } } });
            consumer->addToSync(entries);
            static_cast<Orch *>(gRouteOrch)->doTask();
        }

        int NhRefs(const string &ip)
        {
            auto it = gNeighOrch->m_syncdNextHops.find(NextHopKey(IpAddress(ip), string("Vlan1000")));
            return (it == gNeighOrch->m_syncdNextHops.end()) ? -1 : it->second.ref_count;
        }

        bool RouteInstalled(const string &prefix)
        {
            auto &table = gRouteOrch->m_syncdRoutes[gVirtualRouterId];
            return table.find(IpPrefix(prefix)) != table.end();
        }
    };

    /*
     * A route through a neighbor on a VNI VLAN keeps its next hop while the
     * neighbor's MAC moves local -> VTEP -> other VTEP -> withdrawn -> local.
     */
    TEST_F(RouteOrchTunnelMacTest, RouteFollowsMacMoves)
    {
        LocalMacMove(TN_MAC, SAI_FDB_EVENT_LEARNED);
        ASSERT_EQ(MacPort(TN_MAC), "Ethernet12");
        LearnNeighbor(TN_IP, TN_MAC);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));

        Route("20.20.20.0/24", TN_IP, string("Vlan1000"));
        ASSERT_TRUE(RouteInstalled("20.20.20.0/24"));
        ASSERT_EQ(NhRefs(TN_IP), 1);
        sai_object_id_t nh_id = gNeighOrch->m_syncdNextHops[NextHopKey(IpAddress(TN_IP), string("Vlan1000"))].next_hop_id;

        RemoteMac(TN_MAC, "1.1.1.1");
        ASSERT_EQ(MacPort(TN_MAC), "Port_EVPN_1.1.1.1");
        EXPECT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));
        EXPECT_EQ(NhRefs(TN_IP), 1);

        RemoteMac(TN_MAC, "2.2.2.2");
        ASSERT_EQ(MacPort(TN_MAC), "Port_EVPN_2.2.2.2");
        EXPECT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));

        RemoteMac(TN_MAC, "2.2.2.2", false);
        ASSERT_EQ(MacPort(TN_MAC), "");
        EXPECT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));
        EXPECT_EQ(gNeighOrch->m_neighborToRefresh.count(TN_NEIGH), 1);

        RemoteMac(TN_MAC, "1.1.1.1");
        LocalMacMove(TN_MAC);
        ASSERT_EQ(MacPort(TN_MAC), "Ethernet12");
        EXPECT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));
        EXPECT_EQ(NhRefs(TN_IP), 1);
        EXPECT_EQ(gNeighOrch->m_syncdNextHops[NextHopKey(IpAddress(TN_IP), string("Vlan1000"))].next_hop_id, nh_id);
        EXPECT_TRUE(RouteInstalled("20.20.20.0/24"));
        EXPECT_TRUE(gNeighOrch->m_tunnelMacNeighbors.empty());
    }

    /* The route is known first; then one host in each arrival order. */
    TEST_F(RouteOrchTunnelMacTest, RouteBeforeNeighborAndMac)
    {
        Route("20.20.20.0/24", TN_IP, string("Vlan1000"));
        Route("30.30.30.0/24", TN_IP2, string("Vlan1000"));
        EXPECT_FALSE(RouteInstalled("20.20.20.0/24"));
        EXPECT_FALSE(RouteInstalled("30.30.30.0/24"));
        /* host 1: remote MAC, then neighbor */
        RemoteMac(TN_MAC, "1.1.1.1");
        LearnNeighbor(TN_IP, TN_MAC);
        /* host 2: neighbor, then remote MAC */
        LearnNeighbor(TN_IP2, TN_MAC2);
        RemoteMac(TN_MAC2, "2.2.2.2");
        ASSERT_EQ(MacPort(TN_MAC), "Port_EVPN_1.1.1.1");
        ASSERT_EQ(MacPort(TN_MAC2), "Port_EVPN_2.2.2.2");

        static_cast<Orch *>(gRouteOrch)->doTask();
        EXPECT_TRUE(RouteInstalled("20.20.20.0/24"));
        EXPECT_TRUE(RouteInstalled("30.30.30.0/24"));
        EXPECT_EQ(NhRefs(TN_IP), 1);
        EXPECT_EQ(NhRefs(TN_IP2), 1);
    }

    /* ECMP over two hosts behind different VTEPs; one MAC moves, the other is withdrawn. */
    TEST_F(RouteOrchTunnelMacTest, EcmpOverTwoVteps)
    {
        RemoteMac(TN_MAC, "1.1.1.1");
        RemoteMac(TN_MAC2, "2.2.2.2");
        LearnNeighbor(TN_IP, TN_MAC);
        LearnNeighbor(TN_IP2, TN_MAC2);
        ASSERT_EQ(MacPort(TN_MAC), "Port_EVPN_1.1.1.1");
        ASSERT_EQ(MacPort(TN_MAC2), "Port_EVPN_2.2.2.2");

        Route("20.20.20.0/24", TN_IP + "," + TN_IP2, string("Vlan1000") + "," + string("Vlan1000"));
        NextHopGroupKey nhg(TN_IP + "@" + string("Vlan1000") + "," + TN_IP2 + "@" + string("Vlan1000"));
        ASSERT_TRUE(RouteInstalled("20.20.20.0/24"));
        ASSERT_TRUE(gRouteOrch->hasNextHopGroup(nhg));
        EXPECT_EQ(NhRefs(TN_IP), 1);
        EXPECT_EQ(NhRefs(TN_IP2), 1);

        RemoteMac(TN_MAC, "2.2.2.2");
        RemoteMac(TN_MAC2, "2.2.2.2", false);
        ASSERT_EQ(MacPort(TN_MAC), "Port_EVPN_2.2.2.2");
        ASSERT_EQ(MacPort(TN_MAC2), "");
        EXPECT_TRUE(gRouteOrch->hasNextHopGroup(nhg));
        EXPECT_EQ(NhRefs(TN_IP), 1);
        EXPECT_EQ(NhRefs(TN_IP2), 1);
        EXPECT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));
        EXPECT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH2));
    }

    /*
     * A host route over a tunnel (symmetric IRB) for a host behind a remote VTEP:
     * its neighbor leaves the SAI before the route is created, stays out while
     * the MAC moves between VTEPs and while the route is removed and created
     * again in one batch, and is programmed again after the route is removed.
     */
    TEST_F(RouteOrchTunnelMacTest, TunnelHostRouteStepsNeighborAside)
    {
        RemoteMac(TN_MAC, "1.1.1.1");
        LearnNeighbor(TN_IP, TN_MAC);
        ASSERT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));

        /* The tunnel next hop addRoute() would build, here over a real next hop object */
        NextHopKey tunnel_nh("10.0.0.2@vniEthernet0@5000@00:00:0a:00:00:99", true);
        NextHopEntry nh_entry;
        nh_entry.next_hop_id = gNeighOrch->getNextHopId(NextHopKey(IpAddress("10.0.0.2"), string("Ethernet0")));
        ASSERT_NE(nh_entry.next_hop_id, SAI_NULL_OBJECT_ID);
        nh_entry.ref_count = 0;
        nh_entry.nh_flags = 0;
        gNeighOrch->m_syncdNextHops[tunnel_nh] = nh_entry;
        gVrfOrch->l3vni_table_[5000].l3_vni = true;

        int host_creates = 0;
        bool neigh_programmed_at_create = true;
        create_route_probe = [&](const sai_route_entry_t &e) {
            if (e.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4 && e.destination.mask.ip4 == 0xffffffff)
            {
                host_creates++;
                neigh_programmed_at_create = gNeighOrch->isHwConfigured(TN_NEIGH);
            }
        };
        auto consumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ TN_IP + "/32", SET_COMMAND, { { "ifname", "Ethernet0" }, { "nexthop", "10.0.0.2" },
                            { "vni_label", "5000" }, { "router_mac", "00:00:0a:00:00:99" } } });
        consumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        create_route_probe = nullptr;

        ASSERT_TRUE(RouteInstalled(TN_IP + "/32"));
        EXPECT_EQ(host_creates, 1);
        EXPECT_FALSE(neigh_programmed_at_create);
        EXPECT_FALSE(gNeighOrch->isHwConfigured(TN_NEIGH));
        EXPECT_EQ(NhRefs(TN_IP), -1);
        EXPECT_EQ(gNeighOrch->m_tunnelMacNeighbors.count(TN_NEIGH), 1);

        RemoteMac(TN_MAC, "2.2.2.2");
        ASSERT_EQ(MacPort(TN_MAC), "Port_EVPN_2.2.2.2");
        EXPECT_FALSE(gNeighOrch->isHwConfigured(TN_NEIGH));

        entries.clear();
        entries.push_back({ TN_IP + "/32", DEL_COMMAND, {} });
        entries.push_back({ TN_IP + "/32", SET_COMMAND, { { "ifname", "Ethernet0" }, { "nexthop", "10.0.0.2" },
                            { "vni_label", "5000" }, { "router_mac", "00:00:0a:00:00:99" } } });
        consumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        ASSERT_TRUE(RouteInstalled(TN_IP + "/32"));
        EXPECT_FALSE(gNeighOrch->isHwConfigured(TN_NEIGH));
        EXPECT_EQ(gNeighOrch->m_tunnelHostRoutes.size(), 1u);

        int host_removes = 0;
        bool neigh_programmed_at_remove = true;
        remove_route_probe = [&](const sai_route_entry_t &e) {
            if (e.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4 && e.destination.mask.ip4 == 0xffffffff)
            {
                host_removes++;
                neigh_programmed_at_remove = gNeighOrch->isHwConfigured(TN_NEIGH);
            }
        };
        entries.clear();
        entries.push_back({ TN_IP + "/32", DEL_COMMAND, {} });
        consumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();
        remove_route_probe = nullptr;
        EXPECT_EQ(host_removes, 1);
        EXPECT_FALSE(neigh_programmed_at_remove);

        EXPECT_FALSE(RouteInstalled(TN_IP + "/32"));
        EXPECT_TRUE(gNeighOrch->isHwConfigured(TN_NEIGH));
        EXPECT_EQ(NhRefs(TN_IP), 0);
        EXPECT_TRUE(gNeighOrch->m_tunnelMacNeighbors.empty());
        EXPECT_TRUE(gNeighOrch->m_tunnelHostRoutes.empty());
        gNeighOrch->m_syncdNextHops.erase(tunnel_nh);
    }

    TEST_F(RouteOrchTest, BulkInvalidateValidateNexthopsInNextHopGroup)
    {
        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"9.9.9.0/24", "SET",
                           {{"ifname", "Ethernet0,Ethernet0"},
                            {"nexthop", "10.0.0.2,10.0.0.3"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        NextHopGroupKey nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0");
        auto nhg = gRouteOrch->m_syncdNextHopGroups.find(nhg_key);
        ASSERT_NE(nhg, gRouteOrch->m_syncdNextHopGroups.end());
        ASSERT_EQ(nhg->second.nh_member_install_count, 2u);

        NextHopKey nh1(IpAddress("10.0.0.2"), "Ethernet0");
        NextHopKey nh2(IpAddress("10.0.0.3"), "Ethernet0");
        auto fail_before = sai_fail_count;
        uint32_t count = 0;

        hookSingleNhgMemberApis();

        // Both members are removed through the bulker, not one SAI call each
        ASSERT_TRUE(gRouteOrch->invalidnexthopsinNextHopGroups({nh1, nh2}, count));
        EXPECT_EQ(count, 2u);
        EXPECT_EQ(single_nhgm_remove_count, 0);
        EXPECT_EQ(bulk_nhgm_remove_count, 1);
        EXPECT_EQ(nhg->second.nhopgroup_members[nh1].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg->second.nhopgroup_members[nh2].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg->second.nh_member_install_count, 0u);

        // A member that is already removed from SAI is skipped
        ASSERT_TRUE(gRouteOrch->invalidnexthopsinNextHopGroups({nh1}, count));
        EXPECT_EQ(count, 0u);
        EXPECT_EQ(single_nhgm_remove_count, 0);
        EXPECT_EQ(bulk_nhgm_remove_count, 1);

        // Both members are re-added through the bulker
        ASSERT_TRUE(gRouteOrch->validnexthopsinNextHopGroups({nh1, nh2}, count));
        EXPECT_EQ(count, 2u);
        EXPECT_EQ(single_nhgm_create_count, 0);
        EXPECT_EQ(bulk_nhgm_create_count, 1);
        EXPECT_NE(nhg->second.nhopgroup_members[nh1].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_NE(nhg->second.nhopgroup_members[nh2].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg->second.nh_member_install_count, 2u);

        unhookSingleNhgMemberApis();

        entries.clear();
        entries.push_back({"9.9.9.0/24", "DEL", {}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_EQ(sai_fail_count, fail_before);
        EXPECT_EQ(gRouteOrch->m_syncdNextHopGroups.find(nhg_key), gRouteOrch->m_syncdNextHopGroups.end());
    }

    TEST_F(RouteOrchTest, BulkNhgMemberPartialFailureRetriesOnlyUnfinishedMembers)
    {
        Table neighborTable(m_app_db.get(), APP_NEIGH_TABLE_NAME);
        neighborTable.set("Ethernet0:10.0.0.4", {{"neigh", "00:00:0a:00:00:04"}, {"family", "IPv4"}});
        gNeighOrch->addExistingData(&neighborTable);
        static_cast<Orch *>(gNeighOrch)->doTask();

        auto *routeConsumer = dynamic_cast<Consumer *>(gRouteOrch->getExecutor(APP_ROUTE_TABLE_NAME));
        ASSERT_NE(routeConsumer, nullptr);
        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"9.9.9.0/24", "SET",
                           {{"ifname", "Ethernet0,Ethernet0,Ethernet0"},
                            {"nexthop", "10.0.0.2,10.0.0.3,10.0.0.4"}}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        NextHopGroupKey nhg_key("10.0.0.2@Ethernet0,10.0.0.3@Ethernet0,10.0.0.4@Ethernet0");
        auto nhg = gRouteOrch->m_syncdNextHopGroups.find(nhg_key);
        ASSERT_NE(nhg, gRouteOrch->m_syncdNextHopGroups.end());
        ASSERT_EQ(nhg->second.nh_member_install_count, 3u);
        auto &members = nhg->second.nhopgroup_members;

        const std::vector<NextHopKey> nhs = {NextHopKey(IpAddress("10.0.0.2"), "Ethernet0"),
                                             NextHopKey(IpAddress("10.0.0.3"), "Ethernet0"),
                                             NextHopKey(IpAddress("10.0.0.4"), "Ethernet0")};
        auto crmUsed = []() {
            return gCrmOrch->m_resourcesMap.at(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER).countersMap["STATS"].usedCounter;
        };
        const uint32_t crm_before = crmUsed();
        auto fail_before = sai_fail_count;
        uint32_t count = 0;

        std::map<sai_object_id_t, NextHopKey> nh_of_member;
        for (const auto &m : members)
        {
            nh_of_member[m.second.next_hop_id] = m.first;
        }

        hookSingleNhgMemberApis();

        // Bulk remove: entry 0 is removed, entry 1 is in use, entry 2 is not executed
        bulk_nhgm_fail_status = SAI_STATUS_OBJECT_IN_USE;
        EXPECT_FALSE(gRouteOrch->invalidnexthopsinNextHopGroups(nhs, count));
        ASSERT_EQ(bulk_nhgm_remove_ids.size(), 3u);
        const NextHopKey removed = nh_of_member.at(bulk_nhgm_remove_ids[0]);
        const NextHopKey in_use = nh_of_member.at(bulk_nhgm_remove_ids[1]);
        const NextHopKey not_executed = nh_of_member.at(bulk_nhgm_remove_ids[2]);

        // Only the not executed member is retried on its own
        EXPECT_EQ(bulk_nhgm_remove_count, 1);
        EXPECT_EQ(single_nhgm_remove_count, 1);
        EXPECT_EQ(count, 2u);
        EXPECT_EQ(members[removed].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(members[not_executed].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(members[in_use].next_hop_id, bulk_nhgm_remove_ids[1]);
        EXPECT_EQ(nhg->second.nh_member_install_count, 1u);
        EXPECT_EQ(crmUsed(), crm_before - 2);

        // The member left installed can still be removed later
        bulk_nhgm_fail_status = SAI_STATUS_SUCCESS;
        EXPECT_TRUE(gRouteOrch->invalidnexthopsinNextHopGroups({in_use}, count));
        EXPECT_EQ(count, 1u);
        EXPECT_EQ(members[in_use].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg->second.nh_member_install_count, 0u);
        EXPECT_EQ(crmUsed(), crm_before - 3);

        // Bulk create: entry 0 is added, entry 1 fails, entry 2 is not executed.
        // Entry 1 fails again on its own retry; entry 2 succeeds on its retry.
        bulk_nhgm_fail_status = SAI_STATUS_FAILURE;
        single_nhgm_create_fail_status = SAI_STATUS_TABLE_FULL;
        EXPECT_FALSE(gRouteOrch->validnexthopsinNextHopGroups(nhs, count));
        ASSERT_EQ(bulk_nhgm_create_nh_ids.size(), 3u);
        std::map<sai_object_id_t, NextHopKey> nh_of_nh_id;
        for (const auto &nh : nhs)
        {
            nh_of_nh_id[gNeighOrch->getNextHopId(nh)] = nh;
        }
        const NextHopKey added = nh_of_nh_id.at(bulk_nhgm_create_nh_ids[0]);
        const NextHopKey failed = nh_of_nh_id.at(bulk_nhgm_create_nh_ids[1]);
        const NextHopKey retried = nh_of_nh_id.at(bulk_nhgm_create_nh_ids[2]);

        // The member added by the bulk call is not created again
        EXPECT_EQ(bulk_nhgm_create_count, 1);
        EXPECT_EQ(single_nhgm_create_count, 2);
        EXPECT_EQ(count, 2u);
        EXPECT_NE(members[added].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_NE(members[retried].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(members[failed].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg->second.nh_member_install_count, 2u);
        EXPECT_EQ(crmUsed(), crm_before - 1);

        unhookSingleNhgMemberApis();

        // Removing the route frees only the installed members
        entries.clear();
        entries.push_back({"9.9.9.0/24", "DEL", {}});
        routeConsumer->addToSync(entries);
        static_cast<Orch *>(gRouteOrch)->doTask();

        EXPECT_EQ(sai_fail_count, fail_before);
        EXPECT_EQ(gRouteOrch->m_syncdNextHopGroups.find(nhg_key), gRouteOrch->m_syncdNextHopGroups.end());
        EXPECT_EQ(crmUsed(), crm_before - 3);
    }

    TEST_F(RouteOrchTest, PortStateBatchUpdatesNhgMembersInBulk)
    {
        MlagOrchScope mlag_orch_scope;
        NextHopGroupKey nhg_key = addTwoPortEcmpRoute();
        ASSERT_NE(gRouteOrch->m_syncdNextHopGroups.find(nhg_key), gRouteOrch->m_syncdNextHopGroups.end());
        ASSERT_EQ(gRouteOrch->m_syncdNextHopGroups[nhg_key].nh_member_install_count, 2u);

        NextHopKey nh1(IpAddress("10.0.0.3"), "Ethernet0");
        NextHopKey nh2(IpAddress("12.0.0.2"), "Ethernet12");

        Port port0, port12;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port0));
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet12", port12));
        gPortsOrch->m_portList["Ethernet0"].m_oper_status = SAI_PORT_OPER_STATUS_UP;
        gPortsOrch->m_portList["Ethernet12"].m_oper_status = SAI_PORT_OPER_STATUS_UP;

        hookSingleNhgMemberApis();

        // Both ports go down in one notification batch
        sendPortStateNotification({{port0.m_port_id, SAI_PORT_OPER_STATUS_DOWN},
                                   {port12.m_port_id, SAI_PORT_OPER_STATUS_DOWN}});

        auto &nhg_down = gRouteOrch->m_syncdNextHopGroups[nhg_key];
        EXPECT_EQ(single_nhgm_remove_count, 0);
        EXPECT_EQ(bulk_nhgm_remove_count, 1);
        EXPECT_EQ(nhg_down.nhopgroup_members[nh1].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg_down.nhopgroup_members[nh2].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg_down.nh_member_install_count, 0u);
        EXPECT_TRUE(gNeighOrch->isNextHopFlagSet(nh1, NHFLAGS_IFDOWN));
        EXPECT_TRUE(gNeighOrch->isNextHopFlagSet(nh2, NHFLAGS_IFDOWN));
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port0));
        EXPECT_EQ(port0.m_oper_status, SAI_PORT_OPER_STATUS_DOWN);

        // Both ports come back up in one notification batch
        sendPortStateNotification({{port0.m_port_id, SAI_PORT_OPER_STATUS_UP},
                                   {port12.m_port_id, SAI_PORT_OPER_STATUS_UP}});

        auto &nhg_up = gRouteOrch->m_syncdNextHopGroups[nhg_key];
        EXPECT_EQ(single_nhgm_create_count, 0);
        EXPECT_EQ(bulk_nhgm_create_count, 1);
        EXPECT_NE(nhg_up.nhopgroup_members[nh1].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_NE(nhg_up.nhopgroup_members[nh2].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg_up.nh_member_install_count, 2u);
        EXPECT_FALSE(gNeighOrch->isNextHopFlagSet(nh1, NHFLAGS_IFDOWN));
        EXPECT_FALSE(gNeighOrch->isNextHopFlagSet(nh2, NHFLAGS_IFDOWN));

        unhookSingleNhgMemberApis();
    }

    TEST_F(RouteOrchTest, PortStateRepeatedTransitionsInOneBatchDoNotReaddDownMember)
    {
        MlagOrchScope mlag_orch_scope;
        NextHopGroupKey nhg_key = addTwoPortEcmpRoute();
        ASSERT_NE(gRouteOrch->m_syncdNextHopGroups.find(nhg_key), gRouteOrch->m_syncdNextHopGroups.end());

        NextHopKey nh1(IpAddress("10.0.0.3"), "Ethernet0");
        NextHopKey nh2(IpAddress("12.0.0.2"), "Ethernet12");

        Port port0;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port0));
        gPortsOrch->m_portList["Ethernet0"].m_oper_status = SAI_PORT_OPER_STATUS_UP;
        gPortsOrch->m_portList["Ethernet12"].m_oper_status = SAI_PORT_OPER_STATUS_UP;

        hookSingleNhgMemberApis();

        // Ethernet0 flaps DOWN -> UP -> DOWN within one batch: its member must never come back
        sendPortStateNotification({{port0.m_port_id, SAI_PORT_OPER_STATUS_DOWN},
                                   {port0.m_port_id, SAI_PORT_OPER_STATUS_UP},
                                   {port0.m_port_id, SAI_PORT_OPER_STATUS_DOWN}});

        auto &nhg_down = gRouteOrch->m_syncdNextHopGroups[nhg_key];
        EXPECT_EQ(single_nhgm_create_count, 0);
        EXPECT_EQ(bulk_nhgm_create_count, 0);
        EXPECT_EQ(single_nhgm_remove_count, 0);
        EXPECT_EQ(bulk_nhgm_remove_count, 1);
        EXPECT_EQ(nhg_down.nhopgroup_members[nh1].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_NE(nhg_down.nhopgroup_members[nh2].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg_down.nh_member_install_count, 1u);
        EXPECT_TRUE(gNeighOrch->isNextHopFlagSet(nh1, NHFLAGS_IFDOWN));
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port0));
        EXPECT_EQ(port0.m_oper_status, SAI_PORT_OPER_STATUS_DOWN);

        // UP -> DOWN -> UP within one batch: the member comes back once and is never removed
        bulk_nhgm_remove_count = 0;
        bulk_nhgm_create_count = 0;
        sendPortStateNotification({{port0.m_port_id, SAI_PORT_OPER_STATUS_UP},
                                   {port0.m_port_id, SAI_PORT_OPER_STATUS_DOWN},
                                   {port0.m_port_id, SAI_PORT_OPER_STATUS_UP}});

        auto &nhg_up = gRouteOrch->m_syncdNextHopGroups[nhg_key];
        EXPECT_EQ(single_nhgm_remove_count, 0);
        EXPECT_EQ(bulk_nhgm_remove_count, 0);
        EXPECT_EQ(single_nhgm_create_count, 0);
        EXPECT_EQ(bulk_nhgm_create_count, 1);
        EXPECT_NE(nhg_up.nhopgroup_members[nh1].next_hop_id, SAI_NULL_OBJECT_ID);
        EXPECT_EQ(nhg_up.nh_member_install_count, 2u);
        EXPECT_FALSE(gNeighOrch->isNextHopFlagSet(nh1, NHFLAGS_IFDOWN));
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port0));
        EXPECT_EQ(port0.m_oper_status, SAI_PORT_OPER_STATUS_UP);

        unhookSingleNhgMemberApis();
    }

    TEST_F(RouteOrchTest, NextHopBatchDefersDefaultRouteFallbackToBatchEnd)
    {
        NextHopGroupKey nhg_key = addTwoPortEcmpRoute();
        ASSERT_NE(gRouteOrch->m_syncdNextHopGroups.find(nhg_key), gRouteOrch->m_syncdNextHopGroups.end());
        ASSERT_FALSE(gRouteOrch->v4_active_default_route_nhops.empty());

        auto &nhg = gRouteOrch->m_syncdNextHopGroups[nhg_key];
        nhg.eligible_for_default_route_nh_swap = true;

        NextHopKey nh_a(IpAddress("10.0.0.3"), "Ethernet0");
        NextHopKey nh_b(IpAddress("12.0.0.2"), "Ethernet12");
        uint32_t count = 0;

        // Only A is installed
        ASSERT_TRUE(gRouteOrch->invalidnexthopsinNextHopGroups({nh_b}, count));
        ASSERT_EQ(nhg.nh_member_install_count, 1u);
        ASSERT_FALSE(nhg.is_default_route_nh_swap);

        // One batch: A goes down, B comes up. The group must not fall back to the default route
        gRouteOrch->beginNextHopBatch();
        ASSERT_TRUE(gRouteOrch->invalidnexthopsinNextHopGroups({nh_a}, count));
        EXPECT_EQ(nhg.nh_member_install_count, 0u);
        EXPECT_FALSE(nhg.is_default_route_nh_swap);
        ASSERT_TRUE(gRouteOrch->validnexthopsinNextHopGroups({nh_b}, count));
        gRouteOrch->endNextHopBatch();

        EXPECT_FALSE(nhg.is_default_route_nh_swap);
        EXPECT_EQ(nhg.nh_member_install_count, 1u);
        EXPECT_NE(nhg.nhopgroup_members[nh_b].next_hop_id, SAI_NULL_OBJECT_ID);

        // One batch where the group stays empty: fallback is applied at the end of the batch
        gRouteOrch->beginNextHopBatch();
        ASSERT_TRUE(gRouteOrch->invalidnexthopsinNextHopGroups({nh_b}, count));
        EXPECT_FALSE(nhg.is_default_route_nh_swap);
        gRouteOrch->endNextHopBatch();

        EXPECT_TRUE(nhg.is_default_route_nh_swap);
    }
}
