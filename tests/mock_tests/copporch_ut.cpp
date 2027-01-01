#include <algorithm>
#include <string>
#include <vector>
#include <map>
#include <set>

#include "ut_helper.h"
#include "mock_orchagent_main.h"

using namespace swss;

namespace copporch_test
{
    class MockCoppOrch final
    {
    public:
        MockCoppOrch()
        {
            this->appDb = std::make_shared<DBConnector>("APPL_DB", 0);
            this->coppOrch = std::make_shared<CoppOrch>(this->appDb.get(), APP_COPP_TABLE_NAME);
        }
        ~MockCoppOrch() = default;

        void doCoppTableTask(const std::deque<KeyOpFieldsValuesTuple> &entries)
        {
            // ConsumerStateTable is used for APP DB
            auto consumer = std::unique_ptr<Consumer>(new Consumer(
                new ConsumerStateTable(this->appDb.get(), APP_COPP_TABLE_NAME, 1, 1),
                this->coppOrch.get(), APP_COPP_TABLE_NAME
            ));

            consumer->addToSync(entries);
            static_cast<Orch*>(this->coppOrch.get())->doTask(*consumer);
        }

        task_process_status doProcessCoppRule(const std::deque<KeyOpFieldsValuesTuple> &entries)
        {
            // ConsumerStateTable is used for APP DB
            auto consumer = std::unique_ptr<Consumer>(new Consumer(
                new ConsumerStateTable(this->appDb.get(), APP_COPP_TABLE_NAME, 1, 1),
                this->coppOrch.get(), APP_COPP_TABLE_NAME
            ));

            consumer->addToSync(entries);
            return Portal::CoppOrchInternal::processCoppRule(*coppOrch, *consumer);
        }

        CoppOrch& get()
        {
            return *coppOrch;
        }

    private:
        std::shared_ptr<CoppOrch> coppOrch;
        std::shared_ptr<DBConnector> appDb;
    };

    class CoppOrchTest : public ::testing::Test
    {
    public:
        CoppOrchTest()
        {
            this->initDb();
        }
        virtual ~CoppOrchTest() = default;

        void SetUp() override
        {
            this->initSaiApi();
            this->initSwitch();
            this->initOrch();
            this->initPorts();
        }

        void TearDown() override
        {
            this->deinitOrch();
            this->deinitSwitch();
            this->deinitSaiApi();
        }

    private:
        void initSaiApi()
        {
            std::map<std::string, std::string> profileMap = {
                { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00"        }
            };
            auto status = ut_helper::initSaiApi(profileMap);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);
        }

        void deinitSaiApi()
        {
            auto status = ut_helper::uninitSaiApi();
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);
        }

        void initSwitch()
        {
            sai_status_t status;
            sai_attribute_t attr;

            // Create switch
            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            status = sai_switch_api->create_switch(&gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            // Get switch source MAC address
            attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;

            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            gMacAddress = attr.value.mac;

            // Get switch default virtual router ID
            attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;

            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            gVirtualRouterId = attr.value.oid;
        }

        void deinitSwitch()
        {
            // Remove switch
            auto status = sai_switch_api->remove_switch(gSwitchId);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            gSwitchId = SAI_NULL_OBJECT_ID;
            gVirtualRouterId = SAI_NULL_OBJECT_ID;
        }

        void initOrch()
        {
            //
            // SwitchOrch
            //

            TableConnector switchCapTableStateDb(this->stateDb.get(), "SWITCH_CAPABILITY");
            TableConnector asicSensorsTableCfgDb(this->configDb.get(), CFG_ASIC_SENSORS_TABLE_NAME);
            TableConnector switchTableAppDb(this->appDb.get(), APP_SWITCH_TABLE_NAME);

            std::vector<TableConnector> switchTableList = {
                asicSensorsTableCfgDb,
                switchTableAppDb
            };

            gSwitchOrch = new SwitchOrch(this->appDb.get(), switchTableList, switchCapTableStateDb);
            gDirectory.set(gSwitchOrch);
            resourcesList.push_back(gSwitchOrch);

            //
            // PortsOrch
            //

            const int portsorchBasePri = 40;

            std::vector<table_name_with_pri_t> portTableList = {
                { APP_PORT_TABLE_NAME,        portsorchBasePri + 5 },
                { APP_VLAN_TABLE_NAME,        portsorchBasePri + 2 },
                { APP_VLAN_MEMBER_TABLE_NAME, portsorchBasePri     },
                { APP_LAG_TABLE_NAME,         portsorchBasePri + 4 },
                { APP_LAG_MEMBER_TABLE_NAME,  portsorchBasePri     }
            };

            gPortsOrch = new PortsOrch(this->appDb.get(), this->stateDb.get(), portTableList, this->chassisAppDb.get());
            gDirectory.set(gPortsOrch);
            resourcesList.push_back(gPortsOrch);

            //
            // QosOrch
            //

            std::vector<std::string> qosTableList = {
                CFG_TC_TO_QUEUE_MAP_TABLE_NAME,
                CFG_SCHEDULER_TABLE_NAME,
                CFG_DSCP_TO_TC_MAP_TABLE_NAME,
                CFG_MPLS_TC_TO_TC_MAP_TABLE_NAME,
                CFG_DOT1P_TO_TC_MAP_TABLE_NAME,
                CFG_QUEUE_TABLE_NAME,
                CFG_PORT_QOS_MAP_TABLE_NAME,
                CFG_WRED_PROFILE_TABLE_NAME,
                CFG_TC_TO_PRIORITY_GROUP_MAP_TABLE_NAME,
                CFG_PFC_PRIORITY_TO_PRIORITY_GROUP_MAP_TABLE_NAME,
                CFG_PFC_PRIORITY_TO_QUEUE_MAP_TABLE_NAME,
                CFG_DSCP_TO_FC_MAP_TABLE_NAME,
                CFG_EXP_TO_FC_MAP_TABLE_NAME
            };
            gQosOrch = new QosOrch(this->configDb.get(), qosTableList);
            gDirectory.set(gQosOrch);
            resourcesList.push_back(gQosOrch);

            //
            // BufferOrch
            //

            std::vector<std::string> bufferTableList = {
                APP_BUFFER_POOL_TABLE_NAME,
                APP_BUFFER_PROFILE_TABLE_NAME,
                APP_BUFFER_QUEUE_TABLE_NAME,
                APP_BUFFER_PG_TABLE_NAME,
                APP_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME,
                APP_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME
            };
            gBufferOrch = new BufferOrch(this->appDb.get(), this->configDb.get(), this->stateDb.get(), bufferTableList);
            gDirectory.set(gBufferOrch);
            resourcesList.push_back(gBufferOrch);

            //
            // PolicerOrch
            //

            vector<TableConnector> policer_tables = {
                TableConnector(this->configDb.get(), CFG_POLICER_TABLE_NAME),
                TableConnector(this->configDb.get(), CFG_PORT_STORM_CONTROL_TABLE_NAME)
            };
            auto policerOrch = new PolicerOrch(policer_tables, gPortsOrch);
            gDirectory.set(policerOrch);
            resourcesList.push_back(policerOrch);

            //
            // FlexCounterOrch
            //

            std::vector<std::string> flexCounterTableList = {
                CFG_FLEX_COUNTER_TABLE_NAME
            };

            auto flexCounterOrch = new FlexCounterOrch(this->configDb.get(), flexCounterTableList);
            gDirectory.set(flexCounterOrch);
            resourcesList.push_back(flexCounterOrch);
        }

        void deinitOrch()
        {
            std::reverse(this->resourcesList.begin(), this->resourcesList.end());
            for (auto &it : this->resourcesList)
            {
                delete it;
            }

            gSwitchOrch = nullptr;
            gPortsOrch = nullptr;
            gQosOrch = nullptr;
            gBufferOrch = nullptr;

            Portal::DirectoryInternal::clear(gDirectory);
            EXPECT_TRUE(Portal::DirectoryInternal::empty(gDirectory));
        }

        void initPorts()
        {
            auto portTable = Table(this->appDb.get(), APP_PORT_TABLE_NAME);

            // Get SAI default ports to populate DB
            auto ports = ut_helper::getInitialSaiPorts();

            // Populate port table with SAI ports
            for (const auto &cit : ports)
            {
                portTable.set(cit.first, cit.second);
            }

            // Set PortConfigDone
            portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
            gPortsOrch->addExistingData(&portTable);
            static_cast<Orch*>(gPortsOrch)->doTask();

            // Set PortInitDone
            portTable.set("PortInitDone", { { "lanes", "0" } });
            gPortsOrch->addExistingData(&portTable);
            static_cast<Orch*>(gPortsOrch)->doTask();
        }

        void initDb()
        {
            this->appDb = std::make_shared<swss::DBConnector>("APPL_DB", 0);
            this->configDb = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
            this->stateDb = std::make_shared<swss::DBConnector>("STATE_DB", 0);
            this->chassisAppDb = std::make_shared<swss::DBConnector>("CHASSIS_APP_DB", 0);
        }

        std::shared_ptr<DBConnector> appDb;
        std::shared_ptr<DBConnector> configDb;
        std::shared_ptr<DBConnector> stateDb;
        std::shared_ptr<DBConnector> chassisAppDb;

        std::vector<Orch*> resourcesList;
    };

    TEST_F(CoppOrchTest, VerifySupportedTrapIds)
    {
        MockCoppOrch coppOrch;

        const auto &supportedTrapIds = Portal::CoppOrchInternal::getSupportedTrapIds(coppOrch.get());
        EXPECT_TRUE(supportedTrapIds.find(SAI_HOSTIF_TRAP_TYPE_IP2ME) != supportedTrapIds.end());
        EXPECT_TRUE(supportedTrapIds.find(SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS) != supportedTrapIds.end());
    }

    TEST_F(CoppOrchTest, TrapGroup_AddRemove)
    {
        const std::string trapGroupName = "queue4_group1";

        MockCoppOrch coppOrch;

        // Create CoPP Trap Group
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_trap_action_field,   "trap" },
                            { copp_trap_priority_field, "4"    },
                            { copp_queue_field,         "4"    }
                        }
                    }
                }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit != trapGroupMap.end());
        }

        // Delete CoPP Trap Group
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                { { trapGroupName, DEL_COMMAND, { } } }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit == trapGroupMap.end());
        }
    }

    TEST_F(CoppOrchTest, TrapGroupWithPolicer_AddUpdateRemove)
    {
        const std::string trapGroupName = "queue4_group2";

        MockCoppOrch coppOrch;

        // Create CoPP Trap Group
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_trap_action_field,        "copy"    },
                            { copp_trap_priority_field,      "4"       },
                            { copp_queue_field,              "4"       },
                            { copp_policer_meter_type_field, "packets" },
                            { copp_policer_mode_field,       "sr_tcm"  },
                            { copp_policer_color_field,      "aware"   },
                            { copp_policer_cir_field,        "600"     },
                            { copp_policer_cbs_field,        "600"     },
                            { copp_policer_action_red_field, "drop"    }
                        }
                    }
                }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit1 = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit1 != trapGroupMap.end());

            const auto &trapGroupPolicerMap = Portal::CoppOrchInternal::getTrapGroupPolicerMap(coppOrch.get());
            const auto &trapGroupOid = cit1->second;
            const auto &cit2 = trapGroupPolicerMap.find(trapGroupOid);
            EXPECT_TRUE(cit2 != trapGroupPolicerMap.end());
            EXPECT_TRUE(cit2->second.meter == SAI_METER_TYPE_PACKETS);
            EXPECT_TRUE(cit2->second.mode == SAI_POLICER_MODE_SR_TCM);

            /* Update the non create only attributes */
            auto tableKofvt2 = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_policer_cir_field,        "1000"    },
                            { copp_policer_cbs_field,        "1000"   },
                            { copp_policer_action_red_field, "drop"    }
                        }
                    }
                }
            );
            ASSERT_EQ(coppOrch.doProcessCoppRule(tableKofvt2), task_process_status::task_success);
        }


        // Delete CoPP Trap Group
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                { { trapGroupName, DEL_COMMAND, { } } }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit == trapGroupMap.end());

            const auto &trapGroupPolicerMap = Portal::CoppOrchInternal::getTrapGroupPolicerMap(coppOrch.get());
            EXPECT_TRUE(trapGroupPolicerMap.empty());
        }
    }

    TEST_F(CoppOrchTest, TrapGroupWithPolicer_nothrowExec)
    {
        const std::string trapGroupName = "queue4_group2";

        MockCoppOrch coppOrch;

        {
            // Create CoPP Trap Group
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_trap_action_field,        "copy"    },
                            { copp_trap_priority_field,      "4"       },
                            { copp_queue_field,              "4"       },
                            { copp_policer_meter_type_field, "packets" },
                            { copp_policer_mode_field,       "sr_tcm"  },
                            { copp_policer_cir_field,        "600"     },
                            { copp_policer_cbs_field,        "600"     },
                            { copp_policer_action_red_field, "drop"    }
                        }
                    }
                }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            // Update create-only Policer Attributes
            auto tableKofvt2 = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_policer_meter_type_field, "bytes"    },
                            { copp_policer_mode_field,       "tr_tcm"   },
                            { copp_policer_color_field,      "blind"    },
                        }
                    }
                }
            );
            EXPECT_NO_THROW(coppOrch.doProcessCoppRule(tableKofvt2));
        }
    }

    TEST_F(CoppOrchTest, Trap_AddRemove)
    {
        const std::string trapGroupName = "queue4_group1";
        const std::string trapNameList = "bgp,bgpv6,neighbor_miss";
        const std::set<sai_hostif_trap_type_t> trapIDSet = {
            SAI_HOSTIF_TRAP_TYPE_BGP,
            SAI_HOSTIF_TRAP_TYPE_BGPV6,
            SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS
        };

        MockCoppOrch coppOrch;

        // Create CoPP Trap
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_trap_action_field,   "trap"       },
                            { copp_trap_priority_field, "4"          },
                            { copp_queue_field,         "4"          },
                            { copp_trap_id_list,        trapNameList }
                        }
                    }
                }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit != trapGroupMap.end());

            const auto &tgOid = cit->second;
            const auto &tidList = Portal::CoppOrchInternal::getTrapIdsFromTrapGroup(coppOrch.get(), tgOid);
            const auto &tidSet = std::set<sai_hostif_trap_type_t>(tidList.begin(), tidList.end());

            // Verify that bgp, bgpv6 and neighbor_miss are installed
            EXPECT_TRUE(trapIDSet == tidSet);
        }

        // Delete CoPP Trap
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                { { trapGroupName, DEL_COMMAND, { } } }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit1 = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit1 == trapGroupMap.end());

            const auto &trapGroupIdMap = Portal::CoppOrchInternal::getTrapGroupIdMap(coppOrch.get());
            const auto &cit2 = trapGroupIdMap.find(SAI_HOSTIF_TRAP_TYPE_TTL_ERROR);
            EXPECT_TRUE(cit2 != trapGroupIdMap.end());
            ASSERT_EQ(trapGroupIdMap.size(), 1);
        }
    }

    TEST_F(CoppOrchTest, CpuQueueShaper_HappyPath)
    {
        MockCoppOrch coppOrch;

        // Static tracking variables for mock verification
        static bool scheduler_created;
        static int meter_type;
        static uint64_t max_rate;
        static uint32_t applied_count;

        scheduler_created = false;
        meter_type = -1;
        max_rate = 0;
        applied_count = 0;

        auto orig_create_scheduler = sai_scheduler_api->create_scheduler;
        auto orig_set_sched_group = sai_scheduler_group_api->set_scheduler_group_attribute;
        auto orig_set_queue = sai_queue_api->set_queue_attribute;

        // Mock create_scheduler to track attributes
        sai_scheduler_api->create_scheduler =
            [](sai_object_id_t *oid, sai_object_id_t switch_id,
               uint32_t attr_count, const sai_attribute_t *attrs) -> sai_status_t {
                scheduler_created = true;
                for (uint32_t i = 0; i < attr_count; i++)
                {
                    if (attrs[i].id == SAI_SCHEDULER_ATTR_METER_TYPE)
                        meter_type = attrs[i].value.s32;
                    if (attrs[i].id == SAI_SCHEDULER_ATTR_MAX_BANDWIDTH_RATE)
                        max_rate = attrs[i].value.u64;
                }
                static uint64_t next_oid = 0x5000;
                *oid = next_oid++;
                return SAI_STATUS_SUCCESS;
            };

        // Track applications via either path
        sai_scheduler_group_api->set_scheduler_group_attribute =
            [](sai_object_id_t group_id, const sai_attribute_t *attr) -> sai_status_t {
                if (attr->id == SAI_SCHEDULER_GROUP_ATTR_SCHEDULER_PROFILE_ID)
                    applied_count++;
                return SAI_STATUS_SUCCESS;
            };

        sai_queue_api->set_queue_attribute =
            [](sai_object_id_t queue_id, const sai_attribute_t *attr) -> sai_status_t {
                if (attr->id == SAI_QUEUE_ATTR_SCHEDULER_PROFILE_ID)
                    applied_count++;
                return SAI_STATUS_SUCCESS;
            };

        Portal::CoppOrchInternal::applyCpuQueueShaper(coppOrch.get());

        // Verify scheduler was created with correct attributes
        EXPECT_TRUE(scheduler_created);
        EXPECT_EQ(meter_type, (int)SAI_METER_TYPE_PACKETS);
        EXPECT_EQ(max_rate, (uint64_t)1234);
        // Verify shaper was applied to 2 queues (queue 0 and queue 7)
        EXPECT_EQ(applied_count, (uint32_t)2);

        // Restore
        sai_scheduler_api->create_scheduler = orig_create_scheduler;
        sai_scheduler_group_api->set_scheduler_group_attribute = orig_set_sched_group;
        sai_queue_api->set_queue_attribute = orig_set_queue;
    }

    TEST_F(CoppOrchTest, CpuQueueShaper_CreateSchedulerFail)
    {
        MockCoppOrch coppOrch;

        auto orig_create_scheduler = sai_scheduler_api->create_scheduler;

        sai_scheduler_api->create_scheduler =
            [](sai_object_id_t *, sai_object_id_t, uint32_t, const sai_attribute_t *) -> sai_status_t {
                return SAI_STATUS_NOT_SUPPORTED;
            };

        EXPECT_NO_THROW(Portal::CoppOrchInternal::applyCpuQueueShaper(coppOrch.get()));

        sai_scheduler_api->create_scheduler = orig_create_scheduler;
    }

    TEST_F(CoppOrchTest, CpuQueueShaper_GetQueueListFail)
    {
        MockCoppOrch coppOrch;

        auto orig_get_port_attribute = sai_port_api->get_port_attribute;

        sai_port_api->get_port_attribute =
            [](sai_object_id_t port_id, uint32_t attr_count, sai_attribute_t *attr_list) -> sai_status_t {
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_QUEUE_LIST)
                {
                    return SAI_STATUS_FAILURE;
                }
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_NUMBER_OF_QUEUES)
                {
                    attr_list[0].value.u32 = 8;
                    return SAI_STATUS_SUCCESS;
                }
                return SAI_STATUS_SUCCESS;
            };

        EXPECT_NO_THROW(Portal::CoppOrchInternal::applyCpuQueueShaper(coppOrch.get()));

        sai_port_api->get_port_attribute = orig_get_port_attribute;
    }

    TEST_F(CoppOrchTest, CpuQueueShaper_FallbackToQueueDirect)
    {
        MockCoppOrch coppOrch;

        auto orig_get_port_attribute = sai_port_api->get_port_attribute;
        auto orig_create_scheduler = sai_scheduler_api->create_scheduler;
        auto orig_set_queue_attribute = sai_queue_api->set_queue_attribute;

        static uint32_t set_queue_count;
        set_queue_count = 0;

        // Mock get_port_attribute: return real queues but 0 scheduler groups
        sai_port_api->get_port_attribute =
            [](sai_object_id_t port_id, uint32_t attr_count, sai_attribute_t *attr_list) -> sai_status_t {
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_NUMBER_OF_QUEUES)
                {
                    attr_list[0].value.u32 = 8;
                    return SAI_STATUS_SUCCESS;
                }
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_QUEUE_LIST)
                {
                    uint32_t count = attr_list[0].value.objlist.count;
                    for (uint32_t i = 0; i < count && attr_list[0].value.objlist.list; i++)
                    {
                        attr_list[0].value.objlist.list[i] = 0x100 + i;
                    }
                    return SAI_STATUS_SUCCESS;
                }
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_NUMBER_OF_SCHEDULER_GROUPS)
                {
                    attr_list[0].value.u32 = 0;
                    return SAI_STATUS_SUCCESS;
                }
                return SAI_STATUS_SUCCESS;
            };

        sai_scheduler_api->create_scheduler =
            [](sai_object_id_t *oid, sai_object_id_t, uint32_t, const sai_attribute_t *) -> sai_status_t {
                *oid = 0x6000;
                return SAI_STATUS_SUCCESS;
            };

        sai_queue_api->set_queue_attribute =
            [](sai_object_id_t, const sai_attribute_t *attr) -> sai_status_t {
                if (attr->id == SAI_QUEUE_ATTR_SCHEDULER_PROFILE_ID)
                    set_queue_count++;
                return SAI_STATUS_SUCCESS;
            };

        Portal::CoppOrchInternal::applyCpuQueueShaper(coppOrch.get());

        // Falls back to queue-direct, applies to queue 0 and queue 7
        EXPECT_EQ(set_queue_count, (uint32_t)2);

        sai_port_api->get_port_attribute = orig_get_port_attribute;
        sai_scheduler_api->create_scheduler = orig_create_scheduler;
        sai_queue_api->set_queue_attribute = orig_set_queue_attribute;
    }

    TEST_F(CoppOrchTest, CpuQueueShaper_QueueCountTooSmall)
    {
        MockCoppOrch coppOrch;

        auto orig_get_port_attribute = sai_port_api->get_port_attribute;
        auto orig_create_scheduler = sai_scheduler_api->create_scheduler;
        auto orig_set_queue_attribute = sai_queue_api->set_queue_attribute;

        static uint32_t set_queue_count;
        set_queue_count = 0;

        // Mock: 1 queue, 0 scheduler groups → queue-direct fallback, only queue 0 applied
        sai_port_api->get_port_attribute =
            [](sai_object_id_t port_id, uint32_t attr_count, sai_attribute_t *attr_list) -> sai_status_t {
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_NUMBER_OF_QUEUES)
                {
                    attr_list[0].value.u32 = 1;
                    return SAI_STATUS_SUCCESS;
                }
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_QUEUE_LIST)
                {
                    attr_list[0].value.objlist.count = 1;
                    if (attr_list[0].value.objlist.list)
                    {
                        attr_list[0].value.objlist.list[0] = 0x1234;
                    }
                    return SAI_STATUS_SUCCESS;
                }
                if (attr_list[0].id == SAI_PORT_ATTR_QOS_NUMBER_OF_SCHEDULER_GROUPS)
                {
                    attr_list[0].value.u32 = 0;
                    return SAI_STATUS_SUCCESS;
                }
                return SAI_STATUS_SUCCESS;
            };

        sai_scheduler_api->create_scheduler =
            [](sai_object_id_t *oid, sai_object_id_t, uint32_t, const sai_attribute_t *) -> sai_status_t {
                *oid = 0x6000;
                return SAI_STATUS_SUCCESS;
            };

        sai_queue_api->set_queue_attribute =
            [](sai_object_id_t, const sai_attribute_t *attr) -> sai_status_t {
                if (attr->id == SAI_QUEUE_ATTR_SCHEDULER_PROFILE_ID)
                    set_queue_count++;
                return SAI_STATUS_SUCCESS;
            };

        EXPECT_NO_THROW(Portal::CoppOrchInternal::applyCpuQueueShaper(coppOrch.get()));

        // Only queue 0 applied; queue 7 skipped (7 >= 1)
        EXPECT_EQ(set_queue_count, (uint32_t)1);

        sai_port_api->get_port_attribute = orig_get_port_attribute;
        sai_scheduler_api->create_scheduler = orig_create_scheduler;
        sai_queue_api->set_queue_attribute = orig_set_queue_attribute;
    }

    TEST_F(CoppOrchTest, TrapWithPolicer_AddRemove)
    {
        const std::string trapGroupName = "queue4_group2";
        const std::string trapNameList = "arp_req,arp_resp,neigh_discovery";
        const std::set<sai_hostif_trap_type_t> trapIDSet = {
            SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST,
            SAI_HOSTIF_TRAP_TYPE_ARP_RESPONSE,
            SAI_HOSTIF_TRAP_TYPE_IPV6_NEIGHBOR_DISCOVERY
        };

        MockCoppOrch coppOrch;

        // Create CoPP Trap
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_trap_action_field,        "copy"       },
                            { copp_trap_priority_field,      "4"          },
                            { copp_queue_field,              "4"          },
                            { copp_policer_meter_type_field, "packets"    },
                            { copp_policer_mode_field,       "sr_tcm"     },
                            { copp_policer_cir_field,        "600"        },
                            { copp_policer_cbs_field,        "600"        },
                            { copp_policer_action_red_field, "drop"       },
                            { copp_trap_id_list,             trapNameList }
                        }
                    }
                }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit1 = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit1 != trapGroupMap.end());

            const auto &trapGroupPolicerMap = Portal::CoppOrchInternal::getTrapGroupPolicerMap(coppOrch.get());
            const auto &trapGroupOid = cit1->second;
            const auto &cit2 = trapGroupPolicerMap.find(trapGroupOid);
            EXPECT_TRUE(cit2 != trapGroupPolicerMap.end());

            const auto &tidList = Portal::CoppOrchInternal::getTrapIdsFromTrapGroup(coppOrch.get(), trapGroupOid);
            const auto &tidSet = std::set<sai_hostif_trap_type_t>(tidList.begin(), tidList.end());
            EXPECT_TRUE(trapIDSet == tidSet);
        }

        // Delete CoPP Trap
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                { { trapGroupName, DEL_COMMAND, { } } }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit1 = trapGroupMap.find(trapGroupName);
            EXPECT_TRUE(cit1 == trapGroupMap.end());

            const auto &trapGroupPolicerMap = Portal::CoppOrchInternal::getTrapGroupPolicerMap(coppOrch.get());
            EXPECT_TRUE(trapGroupPolicerMap.empty());

            const auto &trapGroupIdMap = Portal::CoppOrchInternal::getTrapGroupIdMap(coppOrch.get());
            const auto &cit2 = trapGroupIdMap.find(SAI_HOSTIF_TRAP_TYPE_TTL_ERROR);
            EXPECT_TRUE(cit2 != trapGroupIdMap.end());
            ASSERT_EQ(trapGroupIdMap.size(), 1);
        }
    }

    TEST_F(CoppOrchTest, TrapGroupDel_RestoresDefaultTrapToDefaultGroup)
    {
        const std::string trapGroupName = "queue1_group1";

        MockCoppOrch coppOrch;

        const auto &defaultTrapGroupMap = coppOrch.get().getTrapGroupMap();
        const auto defaultIt = defaultTrapGroupMap.find("default");
        ASSERT_TRUE(defaultIt != defaultTrapGroupMap.end());
        const sai_object_id_t defaultGroupOid = defaultIt->second;

        // Move ttl_error into a non-default trap group
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                {
                    {
                        trapGroupName,
                        SET_COMMAND,
                        {
                            { copp_trap_action_field,   "trap"      },
                            { copp_trap_priority_field, "1"         },
                            { copp_queue_field,         "1"         },
                            { copp_trap_id_list,        "ttl_error" }
                        }
                    }
                }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            const auto &cit = trapGroupMap.find(trapGroupName);
            ASSERT_TRUE(cit != trapGroupMap.end());

            const auto &trapGroupIdMap = Portal::CoppOrchInternal::getTrapGroupIdMap(coppOrch.get());
            const auto &tit = trapGroupIdMap.find(SAI_HOSTIF_TRAP_TYPE_TTL_ERROR);
            ASSERT_TRUE(tit != trapGroupIdMap.end());
            EXPECT_EQ(tit->second.trap_group_obj, cit->second);
        }

        // Delete the group: ttl_error must go back to the default trap group
        {
            auto tableKofvt = std::deque<KeyOpFieldsValuesTuple>(
                { { trapGroupName, DEL_COMMAND, { } } }
            );
            coppOrch.doCoppTableTask(tableKofvt);

            const auto &trapGroupMap = coppOrch.get().getTrapGroupMap();
            EXPECT_TRUE(trapGroupMap.find(trapGroupName) == trapGroupMap.end());

            const auto &trapGroupIdMap = Portal::CoppOrchInternal::getTrapGroupIdMap(coppOrch.get());
            const auto &tit = trapGroupIdMap.find(SAI_HOSTIF_TRAP_TYPE_TTL_ERROR);
            ASSERT_TRUE(tit != trapGroupIdMap.end());
            EXPECT_EQ(tit->second.trap_group_obj, defaultGroupOid);
        }
    }
}
