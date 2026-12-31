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

    static std::vector<sai_object_id_t> getTrapExcludePorts(CoppOrch &orch, sai_hostif_trap_type_t trapId)
    {
        std::vector<sai_object_id_t> list(32);
        sai_attribute_t attr;
        attr.id = SAI_HOSTIF_TRAP_ATTR_EXCLUDE_PORT_LIST;
        attr.value.objlist.count = static_cast<uint32_t>(list.size());
        attr.value.objlist.list = list.data();

        auto traps = Portal::CoppOrchInternal::getTrapGroupIdMap(orch);
        if (sai_hostif_api->get_hostif_trap_attribute(traps.at(trapId).trap_obj, 1, &attr) != SAI_STATUS_SUCCESS)
        {
            return {};
        }
        list.resize(attr.value.objlist.count);
        return list;
    }

    static std::vector<sai_object_id_t> getPortIds(const std::vector<std::string> &aliases)
    {
        std::vector<sai_object_id_t> ids;
        for (const auto &alias : aliases)
        {
            Port port;
            EXPECT_TRUE(gPortsOrch->getPort(alias, port));
            ids.push_back(port.m_port_id);
        }
        return ids;
    }

    TEST_F(CoppOrchTest, ExcludePorts_CapabilityPublished)
    {
        MockCoppOrch coppOrch;

        std::string value;
        DBConnector stateDb("STATE_DB", 0);
        Table capTable(&stateDb, STATE_COPP_TRAP_CAPABILITY_TABLE_NAME);
        ASSERT_TRUE(capTable.hget("traps", "exclude_ports_supported", value));
        EXPECT_EQ(value, Portal::CoppOrchInternal::excludePortsSupported(coppOrch.get()) ? "true" : "false");
    }

    TEST_F(CoppOrchTest, ExcludePorts_CreateSetClear)
    {
        const std::string group = "queue4_group1";
        MockCoppOrch coppOrch;
        Portal::CoppOrchInternal::excludePortsSupported(coppOrch.get()) = true;

        // Create with a list
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, {
            { copp_trap_action_field, "trap" }, { copp_queue_field, "4" },
            { copp_trap_id_list, "bgp" }, { copp_exclude_ports_field, "*:Ethernet0,Ethernet4" } } } });
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_BGP), getPortIds({ "Ethernet0", "Ethernet4" }));

        // A trap added later inherits the list
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, { { copp_trap_id_list, "bgp,lacp" } } } });
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_LACP), getPortIds({ "Ethernet0", "Ethernet4" }));

        // Change the list on existing traps
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, { { copp_exclude_ports_field, "*:Ethernet8" } } } });
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_BGP), getPortIds({ "Ethernet8" }));
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_LACP), getPortIds({ "Ethernet8" }));

        // Clear
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, { { copp_exclude_ports_field, "" } } } });
        EXPECT_TRUE(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_BGP).empty());
        EXPECT_TRUE(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_LACP).empty());

        // Delete
        coppOrch.doCoppTableTask({ { group, DEL_COMMAND, { } } });
        EXPECT_TRUE(coppOrch.get().getTrapGroupMap().count(group) == 0);
    }

    TEST_F(CoppOrchTest, ExcludePorts_PerTrap)
    {
        const std::string group = "queue4_group1";
        MockCoppOrch coppOrch;
        Portal::CoppOrchInternal::excludePortsSupported(coppOrch.get()) = true;

        // Traps of one group get different lists, and an unknown trap id is ignored
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, {
            { copp_trap_action_field, "trap" }, { copp_queue_field, "4" }, { copp_trap_id_list, "bgp,dhcp" },
            { copp_exclude_ports_field, "*:Ethernet0;dhcp:Ethernet0,Ethernet4;no_such_trap:Ethernet8" } } } });
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_BGP), getPortIds({ "Ethernet0" }));
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_DHCP), getPortIds({ "Ethernet0", "Ethernet4" }));

        // The list for all traps goes away, and dhcp keeps its own
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, { { copp_exclude_ports_field, "dhcp:Ethernet4;lacp:Ethernet8" } } } });
        EXPECT_TRUE(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_BGP).empty());
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_DHCP), getPortIds({ "Ethernet4" }));

        // A trap that joins the group later gets its own list
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, { { copp_trap_id_list, "bgp,dhcp,lacp" } } } });
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_LACP), getPortIds({ "Ethernet8" }));
    }

    TEST_F(CoppOrchTest, ExcludePorts_DefaultGroupTtlError)
    {
        MockCoppOrch coppOrch;
        Portal::CoppOrchInternal::excludePortsSupported(coppOrch.get()) = true;

        coppOrch.doCoppTableTask({ { "default", SET_COMMAND, {
            { copp_queue_field, "0" }, { copp_exclude_ports_field, "*:Ethernet0" } } } });
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_TTL_ERROR), getPortIds({ "Ethernet0" }));

        // Deleting the group ttl_error was moved to puts it back in the default group with its own list
        coppOrch.doCoppTableTask({ { "default", SET_COMMAND, {
            { copp_exclude_ports_field, "*:Ethernet0;ttl_error:Ethernet0,Ethernet4" } } } });
        coppOrch.doCoppTableTask({ { "queue4_group1", SET_COMMAND, {
            { copp_trap_action_field, "trap" }, { copp_queue_field, "4" }, { copp_trap_id_list, "ttl_error" } } } });
        EXPECT_TRUE(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_TTL_ERROR).empty());
        coppOrch.doCoppTableTask({ { "queue4_group1", DEL_COMMAND, { } } });
        EXPECT_EQ(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_TTL_ERROR), getPortIds({ "Ethernet0", "Ethernet4" }));
    }

    TEST_F(CoppOrchTest, ExcludePorts_Unsupported)
    {
        const std::string group = "queue4_group1";
        MockCoppOrch coppOrch;
        Portal::CoppOrchInternal::excludePortsSupported(coppOrch.get()) = false;

        // The field is ignored, even for a port that does not exist
        ASSERT_EQ(coppOrch.doProcessCoppRule({ { group, SET_COMMAND, {
            { copp_trap_action_field, "trap" }, { copp_queue_field, "4" },
            { copp_trap_id_list, "bgp" }, { copp_exclude_ports_field, "*:Ethernet0,Ethernet9999" } } } }),
            task_process_status::task_success);
        EXPECT_TRUE(getTrapExcludePorts(coppOrch.get(), SAI_HOSTIF_TRAP_TYPE_BGP).empty());
    }

    TEST_F(CoppOrchTest, ExcludePorts_PortNotCreatedRetry)
    {
        const std::string group = "queue4_group1";
        MockCoppOrch coppOrch;
        Portal::CoppOrchInternal::excludePortsSupported(coppOrch.get()) = true;

        ASSERT_EQ(coppOrch.doProcessCoppRule({ { group, SET_COMMAND, {
            { copp_trap_action_field, "trap" }, { copp_queue_field, "4" },
            { copp_trap_id_list, "bgp" }, { copp_exclude_ports_field, "*:Ethernet0,Ethernet9999" } } } }),
            task_process_status::task_need_retry);
        EXPECT_TRUE(coppOrch.get().getTrapGroupMap().count(group) == 0);
    }

    TEST_F(CoppOrchTest, ExcludePorts_PortRefCount)
    {
        const std::string group = "queue4_group1";
        MockCoppOrch coppOrch;
        Portal::CoppOrchInternal::excludePortsSupported(coppOrch.get()) = true;
        auto &refs = gPortsOrch->m_port_ref_count;
        const auto ref0 = refs["Ethernet0"];
        const auto ref4 = refs["Ethernet4"];

        // Excluded ports hold a reference so portsorch defers their removal
        coppOrch.doCoppTableTask({ { group, SET_COMMAND, {
            { copp_trap_action_field, "trap" }, { copp_queue_field, "4" },
            { copp_trap_id_list, "bgp" }, { copp_exclude_ports_field, "*:Ethernet0" } } } });
        EXPECT_EQ(refs["Ethernet0"], ref0 + 1);

        coppOrch.doCoppTableTask({ { group, SET_COMMAND, { { copp_exclude_ports_field, "*:Ethernet4" } } } });
        EXPECT_EQ(refs["Ethernet0"], ref0);
        EXPECT_EQ(refs["Ethernet4"], ref4 + 1);

        coppOrch.doCoppTableTask({ { group, DEL_COMMAND, { } } });
        EXPECT_EQ(refs["Ethernet4"], ref4);
    }
}
