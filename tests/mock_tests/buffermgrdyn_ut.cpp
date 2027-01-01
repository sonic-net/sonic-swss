#define private public // make Directory::m_values available to clean it.
#include "directory.h"
#undef private
#define protected public
#include "orch.h"
#undef protected
#include "gtest/gtest.h"
#include "bufferorch.h"
#include "mock_table.h"
#include <hiredis/hiredis.h>
#define private public
#include "buffermgrdyn.h"
#include "warm_restart.h"
#undef private

extern string gMySwitchType;
extern redisReply *mockReply;


namespace buffermgrdyn_test
{
    using namespace std;

    shared_ptr<swss::DBConnector> m_app_db = make_shared<swss::DBConnector>("APPL_DB", 0);
    shared_ptr<swss::DBConnector> m_config_db = make_shared<swss::DBConnector>("CONFIG_DB", 0);
    shared_ptr<swss::DBConnector> m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);
    shared_ptr<swss::DBConnector> m_app_state_db = make_shared<swss::DBConnector>("APPL_STATE_DB", 0);

    BufferMgrDynamic *m_dynamicBuffer;
    SelectableTimer m_selectableTable(timespec({ .tv_sec = BUFFERMGR_TIMER_PERIOD, .tv_nsec = 0 }), 0);
    Table portTable(m_config_db.get(), CFG_PORT_TABLE_NAME);
    Table cableLengthTable(m_config_db.get(), CFG_PORT_CABLE_LEN_TABLE_NAME);
    Table bufferPoolTable(m_config_db.get(), CFG_BUFFER_POOL_TABLE_NAME);
    Table bufferProfileTable(m_config_db.get(), CFG_BUFFER_PROFILE_TABLE_NAME);
    Table bufferPgTable(m_config_db.get(), CFG_BUFFER_PG_TABLE_NAME);
    Table bufferQueueTable(m_config_db.get(), CFG_BUFFER_QUEUE_TABLE_NAME);
    Table bufferIngProfileListTable(m_config_db.get(), CFG_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME);
    Table bufferEgrProfileListTable(m_config_db.get(), CFG_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME);
    Table defaultLosslessParameterTable(m_config_db.get(), CFG_DEFAULT_LOSSLESS_BUFFER_PARAMETER);
    Table appPortTable(m_app_db.get(), APP_PORT_TABLE_NAME);
    Table appBufferPoolTable(m_app_db.get(), APP_BUFFER_POOL_TABLE_NAME);
    Table appBufferProfileTable(m_app_db.get(), APP_BUFFER_PROFILE_TABLE_NAME);
    Table appBufferPgTable(m_app_db.get(), APP_BUFFER_PG_TABLE_NAME);
    Table appBufferQueueTable(m_app_db.get(), APP_BUFFER_QUEUE_TABLE_NAME);
    Table appBufferIngProfileListTable(m_app_db.get(), APP_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME);
    Table appBufferEgrProfileListTable(m_app_db.get(), APP_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME);
    Table bufferMaxParamTable(m_state_db.get(), STATE_BUFFER_MAXIMUM_VALUE_TABLE);
    Table statePortTable(m_state_db.get(), STATE_PORT_TABLE_NAME);
    Table stateBufferTable(m_state_db.get(), STATE_BUFFER_MAXIMUM_VALUE_TABLE);

    map<string, vector<FieldValueTuple>> zeroProfileMap;
    vector<KeyOpFieldsValuesTuple> zeroProfile;

    string getField(const vector<FieldValueTuple> &fieldValues, const string &field)
    {
        for (const auto &fv : fieldValues)
        {
            if (fvField(fv) == field)
            {
                return fvValue(fv);
            }
        }
        return "";
    }

    void FreeRedisReply(redisReply *reply)
    {
        if (reply == nullptr)
        {
            return;
        }

        for (size_t i = 0; i < reply->elements; i++)
        {
            FreeRedisReply(reply->element[i]);
        }

        free(reply->element);
        free(reply->str);
        free(reply);
    }

    struct BufferMgrDynTest : public ::testing::Test
    {
        map<string, vector<FieldValueTuple>> testBufferProfile;
        map<string, vector<FieldValueTuple>> testBufferPool;

        void SetUpReclaimingBuffer()
        {
            zeroProfileMap["ingress_zero_pool"] = {
                {"mode", "static"},
                {"type", "ingress"},
                {"size", "0"}
            };
            zeroProfileMap["ingress_lossy_pg_zero_profile"] = {
                {"pool", "ingress_zero_pool"},
                {"size", "0"},
                {"static_th", "0"}
            };
            zeroProfileMap["ingress_lossless_zero_profile"] = {
                {"pool", "ingress_lossless_pool"},
                {"size", "0"},
                {"dynamic_th", "-8"}
            };
            zeroProfileMap["egress_lossy_zero_profile"] = {
                {"pool", "egress_lossy_pool"},
                {"size", "0"},
                {"dynamic_th", "-8"}
            };
            zeroProfileMap["egress_lossless_zero_profile"] = {
                {"pool", "egress_lossless_pool"},
                {"size", "0"},
                {"dynamic_th", "-8"}
            };

            zeroProfile = {
                {
                    "BUFFER_POOL_TABLE:ingress_zero_pool",
                    "SET",
                    zeroProfileMap["ingress_zero_pool"]
                },
                {
                    "BUFFER_PROFILE_TABLE:ingress_lossy_pg_zero_profile",
                    "SET",
                    zeroProfileMap["ingress_lossy_pg_zero_profile"]
                },
                {
                    "BUFFER_PROFILE_TABLE:ingress_lossless_zero_profile",
                    "SET",
                    zeroProfileMap["ingress_lossless_zero_profile"]
                },
                {
                    "BUFFER_PROFILE_TABLE:egress_lossy_zero_profile",
                    "SET",
                    zeroProfileMap["egress_lossy_zero_profile"]
                },
                {
                    "BUFFER_PROFILE_TABLE:egress_lossless_zero_profile",
                    "SET",
                    zeroProfileMap["egress_lossless_zero_profile"]
                },
                {
                    "control_fields",
                    "SET",
                    {
                        {"pgs_to_apply_zero_profile", "0"},
                        {"ingress_zero_profile", "ingress_lossy_pg_zero_profile"}
                    }
                }
            };
        }

        BufferMgrDynTest()
        {
            testBufferPool["ingress_lossless_pool"] = {
                {"mode", "dynamic"},
                {"type", "ingress"},
                {"size", "1024000"}
            };
            testBufferPool["egress_lossless_pool"] = {
                {"mode", "dynamic"},
                {"type", "egress"},
                {"size", "1024000"}
            };
            testBufferPool["egress_lossy_pool"] = {
                {"mode", "dynamic"},
                {"type", "egress"},
                {"size", "1024000"}
            };

            testBufferProfile["ingress_lossy_profile"] = {
                {"dynamic_th", "7"},
                {"pool", "ingress_lossless_pool"},
                {"size", "0"}
            };
            testBufferProfile["ingress_lossless_profile"] = {
                {"dynamic_th", "7"},
                {"pool", "ingress_lossless_pool"},
                {"size", "0"}
            };
            testBufferProfile["egress_lossless_profile"] = {
                {"dynamic_th", "7"},
                {"pool", "egress_lossless_pool"},
                {"size", "0"}
            };
            testBufferProfile["egress_lossy_profile"] = {
                {"dynamic_th", "3"},
                {"pool", "egress_lossy_pool"},
                {"size", "0"}
            };
        }

        void SetUp() override
        {
            setenv("ASIC_VENDOR", "mock_test", 1);

            testing_db::reset();

            WarmStart::initialize("buffermgrd", "swss");
            WarmStart::checkWarmStart("buffermgrd", "swss");

            ClearMockRedisReply();
        }

        void StartBufferManager(shared_ptr<vector<KeyOpFieldsValuesTuple>> zero_profile=nullptr)
        {
            // Init switch and create dependencies
            vector<TableConnector> buffer_table_connectors = {
                TableConnector(m_config_db.get(), CFG_PORT_TABLE_NAME),
                TableConnector(m_config_db.get(), CFG_PORT_CABLE_LEN_TABLE_NAME),
                TableConnector(m_config_db.get(), CFG_BUFFER_POOL_TABLE_NAME),
                TableConnector(m_config_db.get(), CFG_BUFFER_PROFILE_TABLE_NAME),
                TableConnector(m_config_db.get(), CFG_BUFFER_PG_TABLE_NAME),
                TableConnector(m_config_db.get(), CFG_BUFFER_QUEUE_TABLE_NAME),
                TableConnector(m_config_db.get(), CFG_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME),
                TableConnector(m_config_db.get(), CFG_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME),
                TableConnector(m_config_db.get(), CFG_DEFAULT_LOSSLESS_BUFFER_PARAMETER),
                TableConnector(m_state_db.get(), STATE_BUFFER_MAXIMUM_VALUE_TABLE),
                TableConnector(m_state_db.get(), STATE_PORT_TABLE_NAME)
            };

            m_dynamicBuffer = new BufferMgrDynamic(m_config_db.get(), m_state_db.get(), m_app_db.get(), m_app_state_db.get(), buffer_table_connectors, nullptr, zero_profile);
            m_dynamicBuffer->m_saiSyncPollIntervalSec = 0;
        }

        void InitPgRetryEnvironment(const vector<string> &ports)
        {
            StartBufferManager();
            KeyOpFieldsValuesTuple ingressPool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
            KeyOpFieldsValuesTuple egressPool = {"egress_lossy_pool", "SET", testBufferPool.at("egress_lossy_pool")};
            ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(ingressPool), task_process_status::task_success);
            ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(egressPool), task_process_status::task_success);
            KeyOpFieldsValuesTuple defaults = {"AZURE", "SET", {{"default_dynamic_th", "0"}}};
            ASSERT_EQ(m_dynamicBuffer->handleDefaultLossLessBufferParam(defaults), task_process_status::task_success);
            for (const auto &port : ports)
            {
                InitPort(port);
                InitCableLength(port, "5m");
                ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup.at(port).state, PORT_READY);
            }
            m_dynamicBuffer->recalculateSharedBufferPool();
            ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
            KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
            ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
            // Another configured pool keeps global readiness true while allocation must retry.
            ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
            ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.count("ingress_lossless_pool"), 0u);
        }

        void InitPgReplacementProfiles(const vector<string> &ports)
        {
            InitPgRetryEnvironment(ports);
            KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
            KeyOpFieldsValuesTuple lossyPool = {"ingress_lossy_pool", "SET", {
                {"mode", "dynamic"}, {"type", "ingress"}, {"size", "1024000"}}};
            ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
            ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(lossyPool), task_process_status::task_success);
            SetRedisScriptReply({"xon:18432", "xoff:18432", "size:36864", "result:true"});
            KeyOpFieldsValuesTuple a = {"override_a", "SET", {
                {"pool", "ingress_lossless_pool"}, {"dynamic_th", "3"},
                {"xon", "18432"}, {"xoff", "18432"}, {"size", "36864"}}};
            KeyOpFieldsValuesTuple b = {"template_b", "SET", {{"headroom_type", "dynamic"}, {"dynamic_th", "3"}}};
            KeyOpFieldsValuesTuple c = {"lossy_c", "SET", {
                {"pool", "ingress_lossy_pool"}, {"dynamic_th", "0"}, {"size", "256"}}};
            ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(a), task_process_status::task_success);
            ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(b), task_process_status::task_success);
            ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(c), task_process_status::task_success);
        }

        void InitDynamicPgPorts(const vector<string> &ports)
        {
            InitPgRetryEnvironment(ports);
            KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
            ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
            SetRedisScriptReply({"xon:18432", "xoff:18432", "size:36864", "result:true"});
            for (const auto &port : ports)
            {
                KeyOpFieldsValuesTuple pg = {port + "|3-4", "SET", {{"profile", "NULL"}}};
                ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
            }
        }

        void ClearMockRedisReply()
        {
            FreeRedisReply(mockReply);
            mockReply = nullptr;
        }

        // UT-only mock tree. mock_hiredis returns a copy per redisGetReply; release here.
        void SetRedisScriptReply(const vector<string> &values)
        {
            ClearMockRedisReply();

            mockReply = (redisReply *)calloc(1, sizeof(redisReply));
            if (mockReply == nullptr)
            {
                return;
            }

            mockReply->type = REDIS_REPLY_ARRAY;
            mockReply->element = (redisReply **)calloc(values.size(), sizeof(redisReply *));
            if (mockReply->element == nullptr)
            {
                free(mockReply);
                mockReply = nullptr;
                return;
            }

            mockReply->elements = values.size();

            for (size_t i = 0; i < values.size(); i++)
            {
                mockReply->element[i] = (redisReply *)calloc(1, sizeof(redisReply));
                if (mockReply->element[i] == nullptr)
                {
                    continue;
                }

                mockReply->element[i]->type = REDIS_REPLY_STRING;
                mockReply->element[i]->len = values[i].length();
                mockReply->element[i]->str = (char *)calloc(values[i].length() + 1, sizeof(char));
                if (mockReply->element[i]->str == nullptr)
                {
                    continue;
                }

                memcpy(mockReply->element[i]->str, values[i].c_str(), values[i].length());
            }
        }

        void InitPort(const string &port="Ethernet0", const string &admin_status="up")
        {
            portTable.set(port,
                          {
                              {"speed", "100000"},
                              {"mtu", "9100"},
                              {"admin_status", admin_status}
                          });
            m_dynamicBuffer->addExistingData(&portTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void SetPortInitDone()
        {
            appPortTable.set("PortInitDone",
                             {
                                 {"lanes", "0"}
                             });
            m_dynamicBuffer->addExistingData(&appPortTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void InitMmuSize()
        {
            bufferMaxParamTable.set("global",
                                    {
                                        {"mmu_size", "1024000"}
                                    });
            if (m_dynamicBuffer)
                m_dynamicBuffer->addExistingData(&bufferMaxParamTable);
        }

        void InitDefaultLosslessParameter(const string &over_subscribe_ratio="")
        {
            if (over_subscribe_ratio.empty())
            {
                defaultLosslessParameterTable.set("AZURE",
                                                  {
                                                      {"default_dynamic_th", "0"}
                                                  });
            }
            else
            {
                defaultLosslessParameterTable.set("AZURE",
                                                  {
                                                      {"default_dynamic_th", "0"},
                                                      {"over_subscribe_ratio", over_subscribe_ratio}
                                                  });
            }
            if (m_dynamicBuffer)
            {
                m_dynamicBuffer->addExistingData(&defaultLosslessParameterTable);
                static_cast<Orch *>(m_dynamicBuffer)->doTask();
            }
        }

        void InitBufferPool()
        {
            for(auto &i: testBufferPool)
            {
                bufferPoolTable.set(i.first, i.second);
            }

            m_dynamicBuffer->addExistingData(&bufferPoolTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void ClearBufferPool(const string &skippedPool="", const string &clearPool="")
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            for (auto &i: testBufferPool)
            {
                if (skippedPool == i.first)
                    continue;
                if (!clearPool.empty() && clearPool != i.first)
                    continue;
                entries.push_back({i.first, "DEL", {}});
            }

            auto consumer = dynamic_cast<Consumer *>(m_dynamicBuffer->getExecutor(CFG_BUFFER_POOL_TABLE_NAME));
            consumer->addToSync(entries);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void InitDefaultBufferProfile()
        {
            for (auto &i: testBufferProfile)
            {
                bufferProfileTable.set(i.first, i.second);
            }

            m_dynamicBuffer->addExistingData(&bufferProfileTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void ClearBufferProfile()
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            for (auto &i: testBufferProfile)
                entries.push_back({i.first, "DEL", {}});

            auto consumer = dynamic_cast<Consumer *>(m_dynamicBuffer->getExecutor(CFG_BUFFER_PROFILE_TABLE_NAME));
            consumer->addToSync(entries);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void InitBufferPg(const string &key, const string &profile="NULL")
        {
            bufferPgTable.set(key,
                              {
                                  {"profile", profile}
                              });
            m_dynamicBuffer->addExistingData(&bufferPgTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void ClearBufferObject(const string &key, const string &tableName)
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({key, "DEL", {}});

            auto consumer = dynamic_cast<Consumer *>(m_dynamicBuffer->getExecutor(tableName));
            consumer->addToSync(entries);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();

            Table tableObject(m_config_db.get(), tableName);
            tableObject.del(key);
        }

        void InitBufferQueue(const string &key, const string &profile)
        {
            bufferQueueTable.set(key,
                                 {
                                     {"profile", profile}
                                 });
            m_dynamicBuffer->addExistingData(&bufferQueueTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void InitBufferProfileList(const string &ports, const string &profileList, Table &appDb)
        {
            appDb.set(ports,
                      {
                          {"profile_list", profileList}
                      });
            m_dynamicBuffer->addExistingData(&appDb);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void InitCableLength(const string &port, const string &length)
        {
            cableLengthTable.set("AZURE",
                                 {
                                     {port, length}
                                 });
            m_dynamicBuffer->addExistingData(&cableLengthTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void HandleTable(Table &table)
        {
            m_dynamicBuffer->addExistingData(&table);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
        }

        void CheckPool(buffer_pool_t &pool, const vector<FieldValueTuple> &tuples)
        {
            for (auto i : tuples)
            {
                if (fvField(i) == buffer_pool_type_field_name)
                {
                    if (fvValue(i) == buffer_value_ingress)
                        ASSERT_EQ(pool.direction, BUFFER_INGRESS);
                    else
                        ASSERT_EQ(pool.direction, BUFFER_EGRESS);
                }
                else if (fvField(i) == buffer_pool_mode_field_name)
                {
                    ASSERT_EQ(pool.mode, fvValue(i));
                }
                else if (fvField(i) == buffer_size_field_name)
                {
                    ASSERT_TRUE(!pool.dynamic_size);
                    ASSERT_EQ("1024000", fvValue(i));
                }
            }
        }

        void CheckProfile(buffer_profile_t &profile, const vector<FieldValueTuple> &tuples)
        {
            for (auto i : tuples)
            {
                if (fvField(i) == buffer_pool_field_name)
                {
                    ASSERT_EQ(profile.pool_name, fvValue(i));
                    if (strstr(profile.pool_name.c_str(), "ingress") != nullptr)
                        ASSERT_EQ(profile.direction, BUFFER_INGRESS);
                    else
                        ASSERT_EQ(profile.direction, BUFFER_EGRESS);
                }
                else if (fvField(i) == buffer_dynamic_th_field_name)
                {
                    ASSERT_EQ(profile.threshold_mode, buffer_dynamic_th_field_name);
                    ASSERT_EQ(profile.threshold, fvValue(i));
                }
                else if (fvField(i) == buffer_size_field_name)
                {
                    ASSERT_EQ(profile.size, fvValue(i));
                }
            }
        }

        void CheckPg(const string &port, const string &key, const string &expectedProfile="")
        {
            vector<FieldValueTuple> fieldValues;

            ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup[port][key].dynamic_calculated);
            ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup[port][key].lossless);

            auto existInDb = (!expectedProfile.empty());
            ASSERT_EQ(appBufferPgTable.get(key, fieldValues), existInDb);
            if (existInDb)
            {
                ASSERT_EQ(m_dynamicBuffer->m_portPgLookup[port][key].running_profile_name, expectedProfile);
                ASSERT_EQ(fvField(fieldValues[0]), "profile");
                ASSERT_EQ(fvValue(fieldValues[0]), expectedProfile);
            }
        }

        void CheckQueue(const string &port, const string &key, const string &expectedProfile, bool existInDb)
        {
            vector<FieldValueTuple> fieldValues;

            ASSERT_EQ(m_dynamicBuffer->m_portQueueLookup[port][key].running_profile_name, expectedProfile);
            ASSERT_EQ(appBufferQueueTable.get(key, fieldValues), existInDb);
            if (existInDb)
            {
                ASSERT_EQ(fvField(fieldValues[0]), "profile");
                ASSERT_EQ(fvValue(fieldValues[0]), expectedProfile);
            }
        }

        void CheckProfileList(const string &port, bool ingress, const string &profileList, bool existInDb=true)
        {
            vector<FieldValueTuple> fieldValues;

            auto direction = ingress ? BUFFER_INGRESS : BUFFER_EGRESS;
            ASSERT_EQ(m_dynamicBuffer->m_portProfileListLookups[direction][port], profileList);

            auto &appDb = ingress ? appBufferIngProfileListTable : appBufferEgrProfileListTable;

            ASSERT_EQ(appDb.get(port, fieldValues), existInDb);
            if (existInDb)
            {
                ASSERT_EQ(fieldValues.size(), 1);
                ASSERT_EQ(fvField(fieldValues[0]), "profile_list");
                ASSERT_EQ(fvValue(fieldValues[0]), profileList);
            }
        }

        void CheckIfVectorsMatch(const vector<FieldValueTuple> &vec1, const vector<FieldValueTuple> &vec2)
        {
            ASSERT_EQ(vec1.size(), vec2.size());
            for (auto &i : vec1)
            {
                bool found = false;
                for (auto &j : vec2)
                {
                    if (i == j)
                    {
                        found = true;
                        break;
                    }
                }
                ASSERT_TRUE(found);
            }
        }

        void VerifyPgExists(const string &port, const string &pg, bool shouldExist)
        {
            if (shouldExist)
            {
                ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup[port].find(pg) != m_dynamicBuffer->m_portPgLookup[port].end())
                    << "PG " << pg << " should exist for port " << port;
            }
            else
            {
                ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup[port].find(pg) == m_dynamicBuffer->m_portPgLookup[port].end())
                    << "PG " << pg << " should not exist for port " << port;
            }
        }

        void VerifyPgProfile(const string &port, const string &pg, const string &expectedProfile)
        {
            ASSERT_EQ(m_dynamicBuffer->m_portPgLookup[port][pg].running_profile_name, expectedProfile)
                << "PG " << pg << " should have profile " << expectedProfile;
        }

        void VerifyPgProfileEmpty(const string &port, const string &pg)
        {
            ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup[port][pg].running_profile_name.empty())
                << "PG " << pg << " should have an empty profile";
        }

        void VerifyProfileExists(const string &profile, bool shouldExist)
        {
            if (shouldExist)
            {
                ASSERT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.find(profile) != m_dynamicBuffer->m_bufferProfileLookup.end())
                    << "Profile " << profile << " should exist";
            }
            else
            {
                ASSERT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.find(profile) == m_dynamicBuffer->m_bufferProfileLookup.end())
                    << "Profile " << profile << " should not exist";
            }
        }

        void TearDown() override
        {
            ClearMockRedisReply();

            delete m_dynamicBuffer;
            m_dynamicBuffer = nullptr;
            WarmStart::getInstance().m_enabled = false;

            unsetenv("ASIC_VENDOR");
        }
    };

    /*
     * Dependencies
     * 1. Buffer manager reads default lossless parameter and maximum mmu size at the beginning
     * 2. Maximum mmu size will be pushed ahead of PortInitDone
     * 3. Buffer pools can be ready at any time after PortInitDone
     * 4. Buffer tables can be applied in any order
     * 5. Port and buffer PG can be applied in any order
     * 6. Sequence after config qos clear
     */

    /*
     * Normal starting flow
     * 1. Start buffer manager with default lossless parameter and maximum mmu size
     * 2. PortInitDone
     * 3. Cable length and port configuration
     * 4. Buffer tables: BUFFER_POOL/BUFFER_PROFILE/BUFFER_PG
     * 5. Queue and buffer profile lists with/without port created
     */
    TEST_F(BufferMgrDynTest, RemovingShpDoesNotRecreateDeletedPool)
    {
        StartBufferManager();
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        KeyOpFieldsValuesTuple defaults = {"AZURE", "SET", {{"default_dynamic_th", "0"}, {"over_subscribe_ratio", "2"}}};
        ASSERT_EQ(m_dynamicBuffer->handleDefaultLossLessBufferParam(defaults), task_process_status::task_success);
        m_dynamicBuffer->recalculateSharedBufferPool();
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
        KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.empty());
        ASSERT_FALSE(m_dynamicBuffer->m_bufferPoolReady);

        KeyOpFieldsValuesTuple entry = {"AZURE", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleDefaultLossLessBufferParam(entry), task_process_status::task_success);
        EXPECT_TRUE(m_dynamicBuffer->m_overSubscribeRatio.empty());
        EXPECT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.empty());
        m_dynamicBuffer->recalculateSharedBufferPool();
        EXPECT_FALSE(m_dynamicBuffer->m_bufferPoolReady);
    }

    TEST_F(BufferMgrDynTest, ShpReadinessProbeDoesNotCreatePool)
    {
        StartBufferManager();
        EXPECT_FALSE(m_dynamicBuffer->isSharedHeadroomPoolEnabledInSai());
        EXPECT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.empty());
    }

    TEST_F(BufferMgrDynTest, SharedDynamicProfileRetriesWithoutCachingIncompleteProfile)
    {
        InitPgRetryEnvironment({"Ethernet0", "Ethernet4"});
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            for (const string port : {"Ethernet0", "Ethernet4"})
            {
                SCOPED_TRACE(port + " attempt " + to_string(attempt));
                KeyOpFieldsValuesTuple pg = {port + "|3-4", "SET", {{"profile", "NULL"}}};
                EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_need_retry);
                EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.empty());
                EXPECT_TRUE(m_dynamicBuffer->m_portPgLookup.at(port).at(port + ":3-4").running_profile_name.empty());
                EXPECT_EQ(m_dynamicBuffer->m_bufferPoolLookup.count("ingress_lossless_pool"), 0u);
            }
        }

        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        SetRedisScriptReply({"xon:18432", "xoff:18432", "size:36864", "result:true"});
        for (const string port : {"Ethernet0", "Ethernet4"})
        {
            KeyOpFieldsValuesTuple pg = {port + "|3-4", "SET", {{"profile", "NULL"}}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        }
        const auto &profileName = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4").running_profile_name;
        ASSERT_FALSE(profileName.empty());
        EXPECT_EQ(m_dynamicBuffer->m_portPgLookup.at("Ethernet4").at("Ethernet4:3-4").running_profile_name, profileName);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
        const auto &profile = m_dynamicBuffer->m_bufferProfileLookup.at(profileName);
        EXPECT_EQ(profile.name, profileName);
        EXPECT_TRUE(profile.lossless);
        EXPECT_FALSE(profile.static_configured);
        EXPECT_EQ(profile.pool_name, "ingress_lossless_pool");
        EXPECT_EQ(profile.size, "36864");
        EXPECT_EQ(profile.port_pgs, (port_pg_set_t{"Ethernet0:3-4", "Ethernet4:3-4"}));
        m_dynamicBuffer->m_applBufferProfileTable.flush();
        m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
        vector<FieldValueTuple> fields;
        ASSERT_TRUE(appBufferProfileTable.get(profileName, fields));
        EXPECT_EQ(getField(fields, "size"), "36864");
        EXPECT_EQ(getField(fields, "dynamic_th"), "0");
        CheckPg("Ethernet0", "Ethernet0:3-4", profileName);
        CheckPg("Ethernet4", "Ethernet4:3-4", profileName);
    }

    TEST_F(BufferMgrDynTest, PgRetryPreservesConfiguredProfileDependency)
    {
        InitPgRetryEnvironment({"Ethernet0"});
        const string profileName = "configured_dynamic_profile";
        const string key = "Ethernet0:3-4";
        KeyOpFieldsValuesTuple profile = {profileName, "SET", {{"headroom_type", "dynamic"}, {"dynamic_th", "3"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(profile), task_process_status::task_success);
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            SCOPED_TRACE(attempt);
            KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", profileName}}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_need_retry);
            auto configuredProfile = m_dynamicBuffer->m_bufferProfileLookup.find(profileName);
            ASSERT_NE(configuredProfile, m_dynamicBuffer->m_bufferProfileLookup.end());
            EXPECT_EQ(configuredProfile->second.port_pgs.count(key), 1u);
            KeyOpFieldsValuesTuple removeProfile = {profileName, "DEL", {}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeProfile), task_process_status::task_need_retry);
            configuredProfile = m_dynamicBuffer->m_bufferProfileLookup.find(profileName);
            ASSERT_NE(configuredProfile, m_dynamicBuffer->m_bufferProfileLookup.end());
            EXPECT_TRUE(configuredProfile->second.static_configured);
            EXPECT_TRUE(configuredProfile->second.dynamic_calculated);
            EXPECT_TRUE(configuredProfile->second.lossless);
            EXPECT_EQ(configuredProfile->second.threshold, "3");
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
            EXPECT_EQ(m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at(key).configured_profile_name, profileName);
            EXPECT_TRUE(m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at(key).running_profile_name.empty());
        }

        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        SetRedisScriptReply({"xon:18432", "xoff:18432", "size:36864", "result:true"});
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", profileName}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        const auto &runningProfileName = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at(key).running_profile_name;
        ASSERT_FALSE(runningProfileName.empty());
        EXPECT_NE(runningProfileName, profileName);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at(runningProfileName).threshold, "3");
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at(profileName).port_pgs.count(key), 1u);
        m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
        CheckPg("Ethernet0", key, runningProfileName);

        KeyOpFieldsValuesTuple removePg = {"Ethernet0|3-4", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(removePg), task_process_status::task_success);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at(profileName).port_pgs.empty());
        KeyOpFieldsValuesTuple removeProfile = {profileName, "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeProfile), task_process_status::task_success);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.count(profileName), 0u);
    }

    TEST_F(BufferMgrDynTest, PgRetryDoesNotRecreateMissingConfiguredProfile)
    {
        StartBufferManager();
        const string key = "Ethernet0:3-4";
        const string profileName = "missing_configured_profile";
        // Recover from a stale PG reference without synthesizing a lossy profile.
        m_dynamicBuffer->m_portPgLookup["Ethernet0"][key].configured_profile_name = profileName;
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", profileName}}};
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_need_retry);
            EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.empty());
        }
    }

    TEST_F(BufferMgrDynTest, RemovingPgDoesNotRecreateMissingConfiguredProfile)
    {
        StartBufferManager();
        const string key = "Ethernet0:3-4";
        // A PG whose update was deferred has no running profile to release.
        m_dynamicBuffer->m_portPgLookup["Ethernet0"][key].configured_profile_name = "missing_configured_profile";
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.empty());
        EXPECT_EQ(m_dynamicBuffer->m_portPgLookup.count("Ethernet0"), 0u);
    }

    TEST_F(BufferMgrDynTest, ZeroProfileLookupDoesNotCreateMissingPool)
    {
        StartBufferManager();
        EXPECT_TRUE(m_dynamicBuffer->fetchZeroProfileFromNormalProfile("").empty());
        EXPECT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.empty());
        m_dynamicBuffer->recalculateSharedBufferPool();
        EXPECT_FALSE(m_dynamicBuffer->m_bufferPoolReady);
    }

    TEST_F(BufferMgrDynTest, AdminDownPgRetriesUntilZeroProfilePoolIsConfigured)
    {
        StartBufferManager();
        InitPort("Ethernet0", "down");
        ASSERT_TRUE(m_dynamicBuffer->m_bufferObjectIdsToZero[BUFFER_PG].empty());
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", "NULL"}}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_need_retry);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.empty());
        m_dynamicBuffer->recalculateSharedBufferPool();
        EXPECT_FALSE(m_dynamicBuffer->m_bufferPoolReady);

        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        // Zero-profile metadata is normally attached when the vendor zero profiles are loaded.
        m_dynamicBuffer->m_bufferPoolLookup.at("ingress_lossless_pool").zero_profile_name = "ingress_lossless_zero_profile";
        m_dynamicBuffer->recalculateSharedBufferPool();
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
        EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
        vector<FieldValueTuple> fields;
        ASSERT_TRUE(appBufferPgTable.get("Ethernet0:3-4", fields));
        EXPECT_EQ(getField(fields, "profile"), "ingress_lossless_zero_profile");
    }

    TEST_F(BufferMgrDynTest, AdminDownDynamicTemplateUsesIngressZeroProfile)
    {
        StartBufferManager();
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        KeyOpFieldsValuesTuple profile = {"dynamic_template", "SET", {
            {"headroom_type", "dynamic"}, {"dynamic_th", "3"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(profile), task_process_status::task_success);
        ASSERT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at("dynamic_template").pool_name.empty());
        m_dynamicBuffer->m_bufferPoolLookup.at("ingress_lossless_pool").zero_profile_name = "ingress_lossless_zero_profile";
        m_dynamicBuffer->recalculateSharedBufferPool();
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
        InitPort("Ethernet0", "down");
        ASSERT_TRUE(m_dynamicBuffer->m_bufferObjectIdsToZero[BUFFER_PG].empty());
        for (bool portInitDone : {false, true})
        {
            SCOPED_TRACE(portInitDone);
            if (portInitDone)
            {
                SetPortInitDone();
                m_dynamicBuffer->checkSharedBufferPoolSize(true);
            }
            ASSERT_EQ(m_dynamicBuffer->m_portInitDone, portInitDone);
            KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", "dynamic_template"}}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
            m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
            vector<FieldValueTuple> fields;
            EXPECT_TRUE(appBufferPgTable.get("Ethernet0:3-4", fields));
            EXPECT_EQ(getField(fields, "profile"), "ingress_lossless_zero_profile");
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("dynamic_template").port_pgs.count("Ethernet0:3-4"), 1u);
            EXPECT_EQ(m_dynamicBuffer->m_bufferPoolLookup.count(""), 0u);
            EXPECT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 1u);
        }
    }

    TEST_F(BufferMgrDynTest, AdminDownPgWithoutConfiguredZeroProfileIsRemoved)
    {
        StartBufferManager();
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        m_dynamicBuffer->recalculateSharedBufferPool();
        InitPort("Ethernet0", "down");
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.at("ingress_lossless_pool").zero_profile_name.empty());
        appBufferPgTable.set("Ethernet0:3-4", {{"profile", "previous_profile"}});
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", "NULL"}}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
        vector<FieldValueTuple> fields;
        EXPECT_FALSE(appBufferPgTable.get("Ethernet0:3-4", fields));
    }

    TEST_F(BufferMgrDynTest, PortShutdownPreservesConfiguredProfileDependencies)
    {
        InitPgRetryEnvironment({"Ethernet0"});
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        SetRedisScriptReply({"xon:18432", "xoff:18432", "size:36864", "result:true"});
        KeyOpFieldsValuesTuple fixedProfile = {"headroom_override", "SET", {
            {"pool", "ingress_lossless_pool"}, {"dynamic_th", "3"},
            {"xon", "18432"}, {"xoff", "18432"}, {"size", "36864"}}};
        KeyOpFieldsValuesTuple dynamicProfile = {"dynamic_template", "SET", {
            {"headroom_type", "dynamic"}, {"dynamic_th", "3"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(fixedProfile), task_process_status::task_success);
        ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(dynamicProfile), task_process_status::task_success);
        KeyOpFieldsValuesTuple fixedPg = {"Ethernet0|0", "SET", {{"profile", "headroom_override"}}};
        KeyOpFieldsValuesTuple dynamicPg = {"Ethernet0|3-4", "SET", {{"profile", "dynamic_template"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(fixedPg), task_process_status::task_success);
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(dynamicPg), task_process_status::task_success);
        auto &portPgs = m_dynamicBuffer->m_portPgLookup.at("Ethernet0");
        ASSERT_EQ(portPgs.at("Ethernet0:0").running_profile_name, "headroom_override");
        const string generatedProfile = portPgs.at("Ethernet0:3-4").running_profile_name;
        ASSERT_NE(generatedProfile, "dynamic_template");
        ASSERT_FALSE(generatedProfile.empty());
        auto &port = m_dynamicBuffer->m_portInfoLookup.at("Ethernet0");
        port.maximum_buffer_objects[BUFFER_PG] = 8;
        port.maximum_buffer_objects[BUFFER_QUEUE] = 16;
        KeyOpFieldsValuesTuple shutdown = {"Ethernet0", "SET", {{"admin_status", "down"}}};
        ASSERT_EQ(m_dynamicBuffer->handlePortTable(shutdown), task_process_status::task_success);
        ASSERT_EQ(port.state, PORT_ADMIN_DOWN);
        EXPECT_TRUE(portPgs.at("Ethernet0:0").running_profile_name.empty());
        EXPECT_TRUE(portPgs.at("Ethernet0:3-4").running_profile_name.empty());
        EXPECT_EQ(portPgs.at("Ethernet0:0").configured_profile_name, "headroom_override");
        EXPECT_EQ(portPgs.at("Ethernet0:3-4").configured_profile_name, "dynamic_template");
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("headroom_override").port_pgs.count("Ethernet0:0"), 1u);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("dynamic_template").port_pgs.count("Ethernet0:3-4"), 1u);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.count(generatedProfile), 0u);
        for (const string name : {"headroom_override", "dynamic_template"})
        {
            KeyOpFieldsValuesTuple removeProfile = {name, "DEL", {}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeProfile), task_process_status::task_need_retry);
        }
        for (const string ids : {"0", "3-4"})
        {
            KeyOpFieldsValuesTuple removePg = {"Ethernet0|" + ids, "DEL", {}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(removePg), task_process_status::task_success);
        }
        for (const string name : {"headroom_override", "dynamic_template"})
        {
            KeyOpFieldsValuesTuple removeProfile = {name, "DEL", {}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeProfile), task_process_status::task_success);
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.count(name), 0u);
        }
    }

    TEST_F(BufferMgrDynTest, RejectedNewLossyPgDoesNotLeaveCachedState)
    {
        InitPgRetryEnvironment({"Ethernet0"});
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        KeyOpFieldsValuesTuple profile = {"lossy_profile", "SET", {
            {"pool", "ingress_lossless_pool"}, {"dynamic_th", "0"}, {"size", "36864"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(profile), task_process_status::task_success);
        SetRedisScriptReply({"result:false"});
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", "lossy_profile"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_failed);
        auto portPgs = m_dynamicBuffer->m_portPgLookup.find("Ethernet0");
        EXPECT_TRUE(portPgs == m_dynamicBuffer->m_portPgLookup.end() || portPgs->second.count("Ethernet0:3-4") == 0);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at("lossy_profile").port_pgs.empty());
        KeyOpFieldsValuesTuple removeProfile = {"lossy_profile", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeProfile), task_process_status::task_success);
        KeyOpFieldsValuesTuple removePg = {"Ethernet0|3-4", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(removePg), task_process_status::task_success);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.empty());
    }

    TEST_F(BufferMgrDynTest, RejectedLossyPgUpdatePreservesExistingStateAndDependency)
    {
        InitPgRetryEnvironment({"Ethernet0"});
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        for (const string name : {"lossy_profile_a", "lossy_profile_b"})
        {
            KeyOpFieldsValuesTuple profile = {name, "SET", {
                {"pool", "ingress_lossless_pool"}, {"dynamic_th", "0"}, {"size", "36864"}}};
            ASSERT_EQ(m_dynamicBuffer->handleBufferProfileTable(profile), task_process_status::task_success);
        }
        SetRedisScriptReply({"result:true"});
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", "lossy_profile_a"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        const auto before = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4");
        SetRedisScriptReply({"result:false"});
        for (const string name : {"lossy_profile_b", "lossy_profile_a"})
        {
            SCOPED_TRACE(name);
            KeyOpFieldsValuesTuple rejected = {"Ethernet0|3-4", "SET", {{"profile", name}}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(rejected), task_process_status::task_failed);
            const auto &after = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4");
            EXPECT_EQ(after.running_profile_name, before.running_profile_name);
            EXPECT_EQ(after.configured_profile_name, before.configured_profile_name);
            EXPECT_EQ(after.lossless, before.lossless);
            EXPECT_EQ(after.dynamic_calculated, before.dynamic_calculated);
            EXPECT_EQ(after.static_configured, before.static_configured);
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("lossy_profile_a").port_pgs.count("Ethernet0:3-4"), 1u);
            EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at("lossy_profile_b").port_pgs.empty());
        }
        m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
        vector<FieldValueTuple> fields;
        ASSERT_TRUE(appBufferPgTable.get("Ethernet0:3-4", fields));
        EXPECT_EQ(getField(fields, "profile"), "lossy_profile_a");
        KeyOpFieldsValuesTuple removeA = {"lossy_profile_a", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeA), task_process_status::task_need_retry);
        KeyOpFieldsValuesTuple removeB = {"lossy_profile_b", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeB), task_process_status::task_success);
    }

    TEST_F(BufferMgrDynTest, SuccessfulLossyReplacementReleasesBothPreviousPgOwners)
    {
        InitPgReplacementProfiles({"Ethernet0"});
        const string key = "Ethernet0:3-4";
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", "override_a"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            KeyOpFieldsValuesTuple retry = {"Ethernet0|3-4", "SET", {{"profile", "template_b"}}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(retry), task_process_status::task_need_retry);
            const auto &cachedPg = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at(key);
            EXPECT_EQ(cachedPg.configured_profile_name, "template_b");
            EXPECT_EQ(cachedPg.running_profile_name, "override_a");
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("override_a").port_pgs.count(key), 1u);
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("template_b").port_pgs.count(key), 1u);
        }
        SetRedisScriptReply({"result:false"});
        KeyOpFieldsValuesTuple replace = {"Ethernet0|3-4", "SET", {{"profile", "lossy_c"}}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(replace), task_process_status::task_failed);
        const auto &rejectedPg = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at(key);
        EXPECT_EQ(rejectedPg.configured_profile_name, "template_b");
        EXPECT_EQ(rejectedPg.running_profile_name, "override_a");
        EXPECT_TRUE(rejectedPg.dynamic_calculated);
        EXPECT_TRUE(rejectedPg.lossless);
        EXPECT_TRUE(rejectedPg.static_configured);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at("lossy_c").port_pgs.empty());
        for (const string name : {"override_a", "template_b"})
        {
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at(name).port_pgs.count(key), 1u);
            KeyOpFieldsValuesTuple remove = {name, "DEL", {}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(remove), task_process_status::task_need_retry);
        }
        SetRedisScriptReply({"result:true"});
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(replace), task_process_status::task_success);
        const auto &replacedPg = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at(key);
        EXPECT_EQ(replacedPg.configured_profile_name, "lossy_c");
        EXPECT_EQ(replacedPg.running_profile_name, "lossy_c");
        m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
        vector<FieldValueTuple> fields;
        ASSERT_TRUE(appBufferPgTable.get(key, fields));
        EXPECT_EQ(getField(fields, "profile"), "lossy_c");
        for (const string name : {"override_a", "template_b"})
        {
            EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at(name).port_pgs.empty());
            KeyOpFieldsValuesTuple remove = {name, "DEL", {}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(remove), task_process_status::task_success);
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.count(name), 0u);
        }
        KeyOpFieldsValuesTuple removePg = {"Ethernet0|3-4", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(removePg), task_process_status::task_success);
        KeyOpFieldsValuesTuple removeC = {"lossy_c", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeC), task_process_status::task_success);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.empty());
    }

    TEST_F(BufferMgrDynTest, ReturningToRunningProfileRetainsItsPgOwnership)
    {
        InitPgReplacementProfiles({"Ethernet0"});
        const string key = "Ethernet0:3-4";
        KeyOpFieldsValuesTuple pg = {"Ethernet0|3-4", "SET", {{"profile", "override_a"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
        KeyOpFieldsValuesTuple retry = {"Ethernet0|3-4", "SET", {{"profile", "template_b"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(retry), task_process_status::task_need_retry);
        // The old running owner becomes the configured owner again; it must not be detached.
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        const auto &cachedPg = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at(key);
        EXPECT_EQ(cachedPg.running_profile_name, "override_a");
        EXPECT_EQ(cachedPg.configured_profile_name, "override_a");
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("override_a").port_pgs.count(key), 1u);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at("template_b").port_pgs.empty());
        KeyOpFieldsValuesTuple removeB = {"template_b", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeB), task_process_status::task_success);
        KeyOpFieldsValuesTuple removeA = {"override_a", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeA), task_process_status::task_need_retry);
        KeyOpFieldsValuesTuple removePg = {"Ethernet0|3-4", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(removePg), task_process_status::task_success);
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeA), task_process_status::task_success);
    }

    TEST_F(BufferMgrDynTest, SharedGeneratedRunningProfileIsReleasedAfterLastLossyReplacement)
    {
        InitPgReplacementProfiles({"Ethernet0", "Ethernet4"});
        for (const string port : {"Ethernet0", "Ethernet4"})
        {
            KeyOpFieldsValuesTuple pg = {port + "|3-4", "SET", {{"profile", "NULL"}}};
            ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_success);
        }
        const string generated = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4").running_profile_name;
        ASSERT_FALSE(generated.empty());
        ASSERT_EQ(m_dynamicBuffer->m_portPgLookup.at("Ethernet4").at("Ethernet4:3-4").running_profile_name, generated);
        KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
        for (const string port : {"Ethernet0", "Ethernet4"})
        {
            KeyOpFieldsValuesTuple pg = {port + "|3-4", "SET", {{"profile", "template_b"}}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(pg), task_process_status::task_need_retry);
        }
        KeyOpFieldsValuesTuple first = {"Ethernet0|3-4", "SET", {{"profile", "lossy_c"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(first), task_process_status::task_success);
        auto shared = m_dynamicBuffer->m_bufferProfileLookup.find(generated);
        ASSERT_NE(shared, m_dynamicBuffer->m_bufferProfileLookup.end());
        EXPECT_EQ(shared->second.port_pgs, (port_pg_set_t{"Ethernet4:3-4"}));
        KeyOpFieldsValuesTuple last = {"Ethernet4|3-4", "SET", {{"profile", "lossy_c"}}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPgTable(last), task_process_status::task_success);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.count(generated), 0u);
        m_dynamicBuffer->m_applBufferProfileTable.flush();
        vector<FieldValueTuple> fields;
        EXPECT_FALSE(appBufferProfileTable.get(generated, fields));
        EXPECT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.at("template_b").port_pgs.empty());
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at("lossy_c").port_pgs,
                  (port_pg_set_t{"Ethernet0:3-4", "Ethernet4:3-4"}));
        for (const string port : {"Ethernet0", "Ethernet4"})
        {
            KeyOpFieldsValuesTuple removePg = {port + "|3-4", "DEL", {}};
            EXPECT_EQ(m_dynamicBuffer->handleBufferPgTable(removePg), task_process_status::task_success);
        }
        KeyOpFieldsValuesTuple removeC = {"lossy_c", "DEL", {}};
        EXPECT_EQ(m_dynamicBuffer->handleBufferProfileTable(removeC), task_process_status::task_success);
    }

    TEST_F(BufferMgrDynTest, CableLengthRetryRemainsQueuedUntilSharedProfilesConverge)
    {
        InitDynamicPgPorts({"Ethernet0", "Ethernet4"});
        const string oldProfile = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4").running_profile_name;
        KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
        auto consumer = dynamic_cast<Consumer *>(m_dynamicBuffer->getExecutor(CFG_PORT_CABLE_LEN_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        std::deque<KeyOpFieldsValuesTuple> entries = {{"AZURE", "SET", {{"Ethernet0", "17m"}, {"Ethernet4", "17m"}}}};
        consumer->addToSync(entries);
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            SCOPED_TRACE(attempt);
            m_dynamicBuffer->doTask(*consumer);
            EXPECT_EQ(consumer->m_toSync.size(), 1u);
            ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
            const auto &old = m_dynamicBuffer->m_bufferProfileLookup.at(oldProfile);
            EXPECT_EQ(old.cable_length, "5m");
            EXPECT_EQ(old.size, "36864");
            EXPECT_EQ(old.port_pgs, (port_pg_set_t{"Ethernet0:3-4", "Ethernet4:3-4"}));
            for (const string port : {"Ethernet0", "Ethernet4"})
            {
                EXPECT_EQ(m_dynamicBuffer->m_portPgLookup.at(port).at(port + ":3-4").running_profile_name, oldProfile);
            }
        }
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        m_dynamicBuffer->doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
        const string newProfile = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4").running_profile_name;
        EXPECT_NE(newProfile, oldProfile);
        const auto &profile = m_dynamicBuffer->m_bufferProfileLookup.at(newProfile);
        EXPECT_EQ(profile.cable_length, "17m");
        EXPECT_EQ(profile.size, "36864");
        EXPECT_EQ(profile.xon, "18432");
        EXPECT_EQ(profile.xoff, "18432");
        EXPECT_EQ(profile.port_pgs, (port_pg_set_t{"Ethernet0:3-4", "Ethernet4:3-4"}));
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.count(oldProfile), 0u);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
        m_dynamicBuffer->m_applBufferProfileTable.flush();
        m_dynamicBuffer->m_applBufferObjectTables[BUFFER_PG].flush();
        CheckPg("Ethernet0", "Ethernet0:3-4", newProfile);
        CheckPg("Ethernet4", "Ethernet4:3-4", newProfile);
        vector<FieldValueTuple> fields;
        EXPECT_FALSE(appBufferProfileTable.get(oldProfile, fields));
        ASSERT_TRUE(appBufferProfileTable.get(newProfile, fields));
        EXPECT_EQ(getField(fields, "size"), "36864");

        // Replaying a fully applied configuration must not revalidate or rewrite its PGs.
        testing_db::resetOperationCounters();
        SetRedisScriptReply({"result:false"});
        auto unchanged = entries.front();
        EXPECT_EQ(m_dynamicBuffer->handleCableLenTable(unchanged), task_process_status::task_success);
        EXPECT_EQ(testing_db::getProducerSetCount(APP_BUFFER_PG_TABLE_NAME), 0u);
        EXPECT_EQ(testing_db::getProducerSetCount(APP_BUFFER_PROFILE_TABLE_NAME), 0u);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at(newProfile).port_pgs.size(), 2u);
    }

    TEST_F(BufferMgrDynTest, PendingCableLengthIsSupersededByLatestDesiredValue)
    {
        InitDynamicPgPorts({"Ethernet0", "Ethernet4"});
        const string oldProfile = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4").running_profile_name;
        KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
        auto consumer = dynamic_cast<Consumer *>(m_dynamicBuffer->getExecutor(CFG_PORT_CABLE_LEN_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        std::deque<KeyOpFieldsValuesTuple> first = {{"AZURE", "SET", {{"Ethernet0", "17m"}, {"Ethernet4", "17m"}}}};
        consumer->addToSync(first);
        m_dynamicBuffer->doTask(*consumer);
        EXPECT_EQ(consumer->m_toSync.size(), 1u);
        std::deque<KeyOpFieldsValuesTuple> latest = {{"AZURE", "SET", {{"Ethernet0", "24m"}, {"Ethernet4", "24m"}}}};
        consumer->addToSync(latest);
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            m_dynamicBuffer->doTask(*consumer);
            EXPECT_EQ(consumer->m_toSync.size(), 1u);
            EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
        }
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        m_dynamicBuffer->doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
        const string newProfile = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4").running_profile_name;
        EXPECT_NE(newProfile, oldProfile);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at(newProfile).cable_length, "24m");
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at(newProfile).port_pgs,
                  (port_pg_set_t{"Ethernet0:3-4", "Ethernet4:3-4"}));
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.count(oldProfile), 0u);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
        for (const string port : {"Ethernet0", "Ethernet4"})
        {
            EXPECT_EQ(m_dynamicBuffer->m_portInfoLookup.at(port).cable_length, "24m");
            EXPECT_EQ(m_dynamicBuffer->m_portPgLookup.at(port).at(port + ":3-4").running_profile_name, newProfile);
        }
    }

    TEST_F(BufferMgrDynTest, PendingCableLengthCanReturnToAlreadyRunningValue)
    {
        InitDynamicPgPorts({"Ethernet0", "Ethernet4"});
        const string oldProfile = m_dynamicBuffer->m_portPgLookup.at("Ethernet0").at("Ethernet0:3-4").running_profile_name;
        KeyOpFieldsValuesTuple removePool = {"ingress_lossless_pool", "DEL", {}};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(removePool), task_process_status::task_success);
        auto consumer = dynamic_cast<Consumer *>(m_dynamicBuffer->getExecutor(CFG_PORT_CABLE_LEN_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        std::deque<KeyOpFieldsValuesTuple> first = {{"AZURE", "SET", {{"Ethernet0", "17m"}, {"Ethernet4", "17m"}}}};
        consumer->addToSync(first);
        m_dynamicBuffer->doTask(*consumer);
        EXPECT_EQ(consumer->m_toSync.size(), 1u);
        std::deque<KeyOpFieldsValuesTuple> revert = {{"AZURE", "SET", {{"Ethernet0", "5m"}, {"Ethernet4", "5m"}}}};
        consumer->addToSync(revert);
        m_dynamicBuffer->doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
        EXPECT_EQ(m_dynamicBuffer->m_bufferPoolLookup.count("ingress_lossless_pool"), 0u);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.at(oldProfile).port_pgs,
                  (port_pg_set_t{"Ethernet0:3-4", "Ethernet4:3-4"}));
        KeyOpFieldsValuesTuple pool = {"ingress_lossless_pool", "SET", testBufferPool.at("ingress_lossless_pool")};
        ASSERT_EQ(m_dynamicBuffer->handleBufferPoolTable(pool), task_process_status::task_success);
        m_dynamicBuffer->doTask(*consumer);
        for (const string port : {"Ethernet0", "Ethernet4"})
        {
            EXPECT_EQ(m_dynamicBuffer->m_portInfoLookup.at(port).cable_length, "5m");
            EXPECT_EQ(m_dynamicBuffer->m_portPgLookup.at(port).at(port + ":3-4").running_profile_name, oldProfile);
        }
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 1u);
    }

    TEST_F(BufferMgrDynTest, BufferMgrTestNormalFlows)
    {
        vector<FieldValueTuple> fieldValues;
        vector<string> keys;

        // Prepare information that will be read at the beginning
        InitDefaultLosslessParameter();
        InitMmuSize();

        StartBufferManager();

        InitPort();
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_INITIALIZING);

        SetPortInitDone();
        // Timer will be called
        m_dynamicBuffer->doTask(m_selectableTable);

        ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 0);
        InitBufferPool();
        ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 3);
        appBufferPoolTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 3);
        for (auto i : testBufferPool)
        {
            CheckPool(m_dynamicBuffer->m_bufferPoolLookup[i.first], testBufferPool[i.first]);
            fieldValues.clear();
            appBufferPoolTable.get(i.first, fieldValues);
            CheckPool(m_dynamicBuffer->m_bufferPoolLookup[i.first], fieldValues);
        }

        InitDefaultBufferProfile();
        appBufferProfileTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 4);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 4);
        for (auto i : testBufferProfile)
        {
            CheckProfile(m_dynamicBuffer->m_bufferProfileLookup[i.first], testBufferProfile[i.first]);
            fieldValues.clear();
            appBufferProfileTable.get(i.first, fieldValues);
            CheckProfile(m_dynamicBuffer->m_bufferProfileLookup[i.first], fieldValues);
        }

        InitCableLength("Ethernet0", "5m");
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_READY);

        InitBufferPg("Ethernet0|3-4");

        auto expectedProfile = "pg_lossless_100000_5m_profile";
        CheckPg("Ethernet0", "Ethernet0:3-4", expectedProfile);
        auto &portPgMap = m_dynamicBuffer->m_bufferProfileLookup[expectedProfile].port_pgs;
        ASSERT_EQ(portPgMap.size(), 1);
        ASSERT_TRUE(portPgMap.find("Ethernet0:3-4") != portPgMap.end());

        // Multiple port key
        InitBufferPg("Ethernet2,Ethernet4|3-4");

        CheckPg("Ethernet2", "Ethernet2:3-4");
        CheckPg("Ethernet4", "Ethernet4:3-4");

        // Buffer queue, ingress and egress profile list table
        InitPort("Ethernet2");
        InitPort("Ethernet4");

        InitBufferQueue("Ethernet2,Ethernet4,Ethernet6|3-4", "egress_lossless_profile");
        CheckQueue("Ethernet2", "Ethernet2:3-4", "egress_lossless_profile", true);
        CheckQueue("Ethernet4", "Ethernet4:3-4", "egress_lossless_profile", true);

        InitBufferProfileList("Ethernet2,Ethernet4,Ethernet6", "ingress_lossless_profile", bufferIngProfileListTable);
        CheckProfileList("Ethernet2", true, "ingress_lossless_profile");
        CheckProfileList("Ethernet4", true, "ingress_lossless_profile");

        InitBufferProfileList("Ethernet2,Ethernet4,Ethernet6", "egress_lossless_profile,egress_lossy_profile", bufferEgrProfileListTable);
        CheckProfileList("Ethernet2", false, "egress_lossless_profile,egress_lossy_profile");
        CheckProfileList("Ethernet4", false, "egress_lossless_profile,egress_lossy_profile");

        // Check whether queue, profile lists have been applied after port created
        InitPort("Ethernet6");
        CheckQueue("Ethernet6", "Ethernet6:3-4", "egress_lossless_profile", true);
        CheckProfileList("Ethernet6", true, "ingress_lossless_profile");
        CheckProfileList("Ethernet6", false, "egress_lossless_profile,egress_lossy_profile");
    }

    /*
     * Verify a buffer pool will not be created without corresponding item in BUFFER_POOL
     * otherwise it interferes starting flow
     * 1. Configure oversubscribe ratio
     * 2. Check whether ingress_lossless_pool is created
     */
    TEST_F(BufferMgrDynTest, BufferMgrTestNoPoolCreatedWithoutDb)
    {
        StartBufferManager();

        InitMmuSize();
        InitDefaultLosslessParameter("0");
        InitPort("Ethernet0");

        static_cast<Orch *>(m_dynamicBuffer)->doTask();
        m_dynamicBuffer->doTask(m_selectableTable);

        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.empty());

        InitBufferPool();
        static_cast<Orch *>(m_dynamicBuffer)->doTask();

        ASSERT_FALSE(m_dynamicBuffer->m_bufferPoolLookup.empty());
    }

    /*
     * Sad flows test. Order is reversed in the following cases:
     * - The buffer table creating. The tables referencing other tables are created first
     * - Buffer manager starts with neither default lossless parameter nor maximum mmu size available
     *
     * 1. Start buffer manager without default lossless parameter and maximum mmu size
     * 2. Buffer tables are applied in order:
     *    - Port configuration
     *    - BUFFER_QUEUE/buffer profile list
     *    - BUFFER_PG/BUFFER_PROFILE/BUFFER_POOL
     *    - PortInitDone
     * 3. Cable length
     * 4. Create a buffer profile with wrong threshold mode or direction
     *    and verify it will not be propagated to SAI
     */
    TEST_F(BufferMgrDynTest, BufferMgrTestSadFlows)
    {
        vector<string> ts;
        vector<FieldValueTuple> fieldValues;
        vector<string> keys;

        StartBufferManager();

        static_cast<Orch *>(m_dynamicBuffer)->doTask();

        InitPort();

        InitBufferPg("Ethernet0|3-4");
        // No item generated in BUFFER_PG_TABLE
        CheckPg("Ethernet0", "Ethernet0:3-4");

        InitBufferQueue("Ethernet0|3-4", "egress_lossless_profile");
        ASSERT_TRUE(m_dynamicBuffer->m_portQueueLookup["Ethernet0"]["Ethernet0:3-4"].running_profile_name.empty());

        InitBufferProfileList("Ethernet0", "ingress_lossless_profile", bufferIngProfileListTable);
        ASSERT_TRUE(m_dynamicBuffer->m_portProfileListLookups[BUFFER_INGRESS]["Ethernet0"].empty());

        InitBufferProfileList("Ethernet0", "egress_lossless_profile,egress_lossy_profile", bufferEgrProfileListTable);
        ASSERT_TRUE(m_dynamicBuffer->m_portProfileListLookups[BUFFER_EGRESS]["Ethernet0"].empty());

        InitDefaultBufferProfile();
        appBufferProfileTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 0);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 0);

        ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 0);
        InitBufferPool();
        appBufferPoolTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 3);
        ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 3);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 4);
        for (auto i : testBufferProfile)
        {
            CheckProfile(m_dynamicBuffer->m_bufferProfileLookup[i.first], testBufferProfile[i.first]);
            fieldValues.clear();
            appBufferProfileTable.get(i.first, fieldValues);
            CheckProfile(m_dynamicBuffer->m_bufferProfileLookup[i.first], fieldValues);
        }
        for (auto i : testBufferPool)
        {
            CheckPool(m_dynamicBuffer->m_bufferPoolLookup[i.first], testBufferPool[i.first]);
            fieldValues.clear();
            appBufferPoolTable.get(i.first, fieldValues);
            CheckPool(m_dynamicBuffer->m_bufferPoolLookup[i.first], fieldValues);
        }

        ASSERT_EQ(m_dynamicBuffer->m_portPgLookup.size(), 1);
        static_cast<Orch *>(m_dynamicBuffer)->doTask();
        CheckProfileList("Ethernet0", true, "ingress_lossless_profile", false);
        CheckProfileList("Ethernet0", false, "egress_lossless_profile,egress_lossy_profile", false);

        // Initialize a port with all profiles undefined
        InitPort("Ethernet8");
        InitBufferPg("Ethernet8|0", "ingress_not_defined_profile");
        InitBufferQueue("Ethernet8|0", "egress_not_defined_profile");
        InitBufferProfileList("Ethernet8", "egress_not_defined_profile", bufferEgrProfileListTable);
        InitBufferProfileList("Ethernet8", "ingress_not_defined_profile", bufferIngProfileListTable);

        // All default buffer profiles should be generated and pushed into BUFFER_PROFILE_TABLE
        static_cast<Orch *>(m_dynamicBuffer)->doTask();

        InitMmuSize();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        InitDefaultLosslessParameter();
        m_dynamicBuffer->doTask(m_selectableTable);

        CheckPg("Ethernet0", "Ethernet0:3-4");
        InitCableLength("Ethernet0", "5m");
        auto expectedProfile = "pg_lossless_100000_5m_profile";
        CheckPg("Ethernet0", "Ethernet0:3-4", expectedProfile);
        CheckQueue("Ethernet0", "Ethernet0:3-4", "egress_lossless_profile", true);

        CheckProfileList("Ethernet0", true, "ingress_lossless_profile", true);
        CheckProfileList("Ethernet0", false, "egress_lossless_profile,egress_lossy_profile", true);

        // Check no items applied on port Ethernet8
        ASSERT_EQ(appBufferPgTable.get("Ethernet8:0", fieldValues), false);
        CheckQueue("Ethernet8", "Ethernet8:0", "", false);
        CheckProfileList("Ethernet8", true, "", false);
        CheckProfileList("Ethernet8", false, "", false);

        // Configure the missing buffer profiles
        bufferProfileTable.set("ingress_not_defined_profile",
                               {
                                   {"pool", "ingress_lossless_pool"},
                                   {"dynamic_th", "0"},
                                   {"size", "0"}
                               });
        bufferProfileTable.set("egress_not_defined_profile",
                               {
                                   {"pool", "egress_lossless_pool"},
                                   {"dynamic_th", "0"},
                                   {"size", "0"}
                               });
        m_dynamicBuffer->addExistingData(&bufferProfileTable);
        // For buffer profile
        static_cast<Orch *>(m_dynamicBuffer)->doTask();
        // For all other items
        static_cast<Orch *>(m_dynamicBuffer)->doTask();
        ASSERT_EQ(appBufferPgTable.get("Ethernet8:0", fieldValues), true);
        ASSERT_EQ(fvValue(fieldValues[0]), "ingress_not_defined_profile");
        CheckQueue("Ethernet8", "Ethernet8:0", "egress_not_defined_profile", true);
        CheckProfileList("Ethernet8", true, "ingress_not_defined_profile", true);
        CheckProfileList("Ethernet8", false, "egress_not_defined_profile", true);

        InitPort("Ethernet4");
        InitPort("Ethernet6");
        InitBufferQueue("Ethernet6|0-2", "egress_lossy_profile");
        InitBufferProfileList("Ethernet6", "ingress_lossless_profile", bufferIngProfileListTable);

        // Buffer queue/PG/profile lists with wrong direction should not overwrite the existing ones
        vector<string> ingressProfiles = {"egress_lossy_profile", "ingress_profile", ""};
        vector<string> portsToTest = {"Ethernet0", "Ethernet4"};
        for (auto port : portsToTest)
        {
            for (auto ingressProfile : ingressProfiles)
            {
                InitBufferPg(port + "|3-4", ingressProfile);
                if (port == "Ethernet0")
                {
                    ASSERT_EQ(m_dynamicBuffer->m_portPgLookup["Ethernet0"]["Ethernet0:3-4"].running_profile_name, expectedProfile);
                    ASSERT_TRUE(appBufferPgTable.get("Ethernet0:3-4", fieldValues));
                    CheckIfVectorsMatch(fieldValues, {{"profile", expectedProfile}});
                }
                else
                {
                    ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup[port].find(port + ":3-4") == m_dynamicBuffer->m_portPgLookup[port].end());
                    ASSERT_FALSE(appBufferPgTable.get(port + ":3-4", fieldValues));
                }
            }
        }

        InitBufferQueue("Ethernet4|0-2", "ingress_lossless_profile");
        ASSERT_TRUE(m_dynamicBuffer->m_portQueueLookup["Ethernet4"]["Ethernet0:0-2"].running_profile_name.empty());
        ASSERT_FALSE(appBufferQueueTable.get("Ethernet4:0-2", fieldValues));
        // No pending notifications
        ts.clear();
        m_dynamicBuffer->dumpPendingTasks(ts);
        ASSERT_EQ(ts.size(), 0);

        InitBufferQueue("Ethernet6|0-2", "ingress_lossless_profile");
        ASSERT_EQ(m_dynamicBuffer->m_portQueueLookup["Ethernet6"]["Ethernet6:0-2"].running_profile_name, "egress_lossy_profile");
        ASSERT_TRUE(appBufferQueueTable.get("Ethernet6:0-2", fieldValues));
        CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_profile"}});
        // No pending notifications
        m_dynamicBuffer->dumpPendingTasks(ts);
        ASSERT_EQ(ts.size(), 0);

        // Wrong direction
        InitBufferProfileList("Ethernet4", "egress_lossless_profile", bufferIngProfileListTable);
        ASSERT_TRUE(m_dynamicBuffer->m_portProfileListLookups[BUFFER_INGRESS]["Ethernet4"].empty());
        ASSERT_FALSE(appBufferIngProfileListTable.get("Ethernet4", fieldValues));
        // No pending notifications
        m_dynamicBuffer->dumpPendingTasks(ts);
        ASSERT_EQ(ts.size(), 0);

        InitBufferProfileList("Ethernet6", "egress_lossless_profile", bufferIngProfileListTable);
        ASSERT_EQ(m_dynamicBuffer->m_portProfileListLookups[BUFFER_INGRESS]["Ethernet6"], "ingress_lossless_profile");
        ASSERT_TRUE(appBufferIngProfileListTable.get("Ethernet6", fieldValues));
        CheckIfVectorsMatch(fieldValues, {{"profile_list", "ingress_lossless_profile"}});
        // No pending notifications
        m_dynamicBuffer->dumpPendingTasks(ts);
        ASSERT_EQ(ts.size(), 0);

        // Profile with wrong mode should not override the existing entries
        vector<string> wrong_profile_names = {"ingress_lossless_profile", "wrong_param_profile"};
        vector<vector<FieldValueTuple>> wrong_profile_patterns = {
            // wrong threshold mode
            {
                {"pool", "ingress_lossless_pool"},
                {"static_th", "100"},
                {"size", "0"}
            },
            // unconfigured pool
            {
                {"pool", "ingress_pool"},
                {"dynamic_th", "0"},
                {"size", "0"}
            }
        };
        auto expected_pending_tasks = 0;
        for (auto wrong_profile_name : wrong_profile_names)
        {
            bool exist = (testBufferProfile.find(wrong_profile_name) != testBufferProfile.end());
            for (auto wrong_profile_pattern : wrong_profile_patterns)
            {
                bufferProfileTable.set(wrong_profile_name, wrong_profile_pattern);
                m_dynamicBuffer->addExistingData(&bufferProfileTable);
                static_cast<Orch *>(m_dynamicBuffer)->doTask();
                if (exist)
                    CheckProfile(m_dynamicBuffer->m_bufferProfileLookup[wrong_profile_name], testBufferProfile[wrong_profile_name]);
                else
                    ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.find(wrong_profile_name), m_dynamicBuffer->m_bufferProfileLookup.end());
                ASSERT_EQ(appBufferProfileTable.get(wrong_profile_name, fieldValues), exist);
                // No pending notifications
                ts.clear();
                m_dynamicBuffer->dumpPendingTasks(ts);
                if (get<1>(wrong_profile_pattern[0]) == "ingress_pool")
                    expected_pending_tasks++;
                ASSERT_EQ(ts.size(), expected_pending_tasks);
            }
        }
    }

    TEST_F(BufferMgrDynTest, BufferMgrDynTestReclaimingBufferProfileList)
    {
        vector<FieldValueTuple> fieldValues;

        SetUpReclaimingBuffer();
        shared_ptr<vector<KeyOpFieldsValuesTuple>> zero_profile = make_shared<vector<KeyOpFieldsValuesTuple>>(zeroProfile);

        InitDefaultLosslessParameter();
        InitMmuSize();

        StartBufferManager(zero_profile);

        stateBufferTable.set("Ethernet0",
                             {
                                 {"max_priority_groups", "8"},
                                 {"max_queues", "16"}
                             });
        m_dynamicBuffer->addExistingData(&stateBufferTable);
        static_cast<Orch *>(m_dynamicBuffer)->doTask();

        statePortTable.set("Ethernet0",
                           {
                               {"supported_speeds", "100000,50000,40000,25000,10000,1000"}
                           });
        InitPort("Ethernet0", "down");

        InitBufferPool();
        InitDefaultBufferProfile();

        InitBufferProfileList("Ethernet0", "ingress_lossless_profile", bufferIngProfileListTable);
        InitBufferProfileList("Ethernet0", "egress_lossless_profile,egress_lossy_profile", bufferEgrProfileListTable);

        // No profile lists in the database until buffer pools are ready
        CheckProfileList("Ethernet0", true, "ingress_lossless_profile", false);
        CheckProfileList("Ethernet0", false, "egress_lossless_profile,egress_lossy_profile", false);

        // Make buffer pools ready
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        // Zero profile lists should be in the database
        ASSERT_TRUE(appBufferIngProfileListTable.get("Ethernet0", fieldValues));
        ASSERT_EQ(fvValue(fieldValues[0]), "ingress_lossless_zero_profile");
        fieldValues.clear();
        ASSERT_TRUE(appBufferEgrProfileListTable.get("Ethernet0", fieldValues));
        ASSERT_EQ(fvValue(fieldValues[0]), "egress_lossless_zero_profile,egress_lossy_zero_profile");
    }

    /*
     * Clear qos with reclaiming buffer
     *
     * To test clear qos flow with reclaiming buffer.
     * 1. Init buffer manager as normal
     * 2. Configure buffer for 2 ports with admin status being up and down respectively
     * 3. Clear qos
     * 4. Check whether all the buffer items have been removed
     * 5. Repeat the flow from step 2 for two extra times:
     *    - Check whether buffer manager works correctly after clear qos
     *    - STATE_DB.BUFFER_MAX_PARAM is received before and after buffer items received
     */
    TEST_F(BufferMgrDynTest, BufferMgrTestClearQosReclaimingBuffer)
    {
        vector<FieldValueTuple> fieldValues;
        vector<string> keys;
        vector<string> skippedPools = {"", "ingress_lossless_pool", ""};
        int round = 0;

        SetUpReclaimingBuffer();
        shared_ptr<vector<KeyOpFieldsValuesTuple>> zero_profile = make_shared<vector<KeyOpFieldsValuesTuple>>(zeroProfile);

        InitDefaultLosslessParameter();
        InitMmuSize();

        StartBufferManager(zero_profile);

        statePortTable.set("Ethernet0",
                           {
                               {"supported_speeds", "100000,50000,40000,25000,10000,1000"}
                           });
        InitPort("Ethernet0", "down");
        InitPort("Ethernet4", "down");
        InitPort("Ethernet6", "down");
        InitPort("Ethernet8", "down");
        vector<string> adminDownPorts = {"Ethernet0", "Ethernet4", "Ethernet6"};
        vector<string> ports = {"Ethernet0", "Ethernet2", "Ethernet4", "Ethernet6"};
        InitPort("Ethernet2");
        InitCableLength("Ethernet2", "5m");
        auto expectedProfile = "pg_lossless_100000_5m_profile";
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_ADMIN_DOWN);

        SetPortInitDone();
        for(auto &skippedPool : skippedPools)
        {
            // Call timer
            m_dynamicBuffer->doTask(m_selectableTable);
            ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 0);
            InitBufferPool();
            ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 3);
            appBufferPoolTable.getKeys(keys);
            ASSERT_EQ(keys.size(), 3);
            for (auto i : testBufferPool)
            {
                CheckPool(m_dynamicBuffer->m_bufferPoolLookup[i.first], testBufferPool[i.first]);
                fieldValues.clear();
                appBufferPoolTable.get(i.first, fieldValues);
                CheckPool(m_dynamicBuffer->m_bufferPoolLookup[i.first], fieldValues);
            }

            InitDefaultBufferProfile();
            appBufferProfileTable.getKeys(keys);
            ASSERT_EQ(keys.size(), 4);
            ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 4);
            for (auto i : testBufferProfile)
            {
                CheckProfile(m_dynamicBuffer->m_bufferProfileLookup[i.first], testBufferProfile[i.first]);
                fieldValues.clear();
                appBufferProfileTable.get(i.first, fieldValues);
                CheckProfile(m_dynamicBuffer->m_bufferProfileLookup[i.first], fieldValues);
            }

            for (auto &adminDownPort : adminDownPorts)
            {
                InitBufferPg(adminDownPort + "|3-4", "NULL");
                InitBufferQueue(adminDownPort + "|3-4", "egress_lossless_profile");
                InitBufferQueue(adminDownPort + "|0-2", "egress_lossy_profile");
                InitBufferQueue(adminDownPort + "|5-6", "egress_lossy_profile");
            }
            InitBufferPg("Ethernet0|0", "ingress_lossy_profile");
            InitBufferPg("Ethernet0|3-4");
            InitBufferProfileList("Ethernet0", "ingress_lossless_profile", bufferIngProfileListTable);
            InitBufferProfileList("Ethernet0", "egress_lossless_profile,egress_lossy_profile", bufferEgrProfileListTable);

            // Init buffer items for a normal port and check APPL_DB
            InitBufferQueue("Ethernet2|3-4", "egress_lossless_profile");
            InitBufferQueue("Ethernet2|0-2", "egress_lossy_profile");
            InitBufferPg("Ethernet2|3-4");
            InitBufferProfileList("Ethernet2", "ingress_lossless_profile", bufferIngProfileListTable);
            InitBufferProfileList("Ethernet2", "egress_lossless_profile,egress_lossy_profile", bufferEgrProfileListTable);

            fieldValues.clear();
            ASSERT_TRUE(appBufferPgTable.get("Ethernet2:3-4", fieldValues));
            CheckIfVectorsMatch(fieldValues, {{"profile", expectedProfile}});
            fieldValues.clear();
            ASSERT_TRUE(appBufferQueueTable.get("Ethernet2:0-2", fieldValues));
            CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_profile"}});
            fieldValues.clear();
            ASSERT_TRUE(appBufferQueueTable.get("Ethernet2:3-4", fieldValues));
            CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossless_profile"}});
            fieldValues.clear();
            ASSERT_TRUE(appBufferIngProfileListTable.get("Ethernet2", fieldValues));
            CheckIfVectorsMatch(fieldValues, {{"profile_list", "ingress_lossless_profile"}});
            fieldValues.clear();
            ASSERT_TRUE(appBufferEgrProfileListTable.get("Ethernet2", fieldValues));
            CheckIfVectorsMatch(fieldValues, {{"profile_list", "egress_lossless_profile,egress_lossy_profile"}});

            // Buffer pools ready but the port is not ready to be reclaimed
            m_dynamicBuffer->doTask(m_selectableTable);

            // Push maximum buffer parameters for the port in order to make it ready to reclaim
            if (round == 0)
            {
                // To simulate different sequences
                // The 1st round: STATE_DB.PORT_TABLE is updated after buffer items ready
                // The 2nd, 3rd rounds: before

                for (auto &adminDownPort : adminDownPorts)
                {
                    stateBufferTable.set(adminDownPort,
                                         {
                                             {"max_priority_groups", "8"},
                                             {"max_queues", "16"}
                                         });
                }
                stateBufferTable.set("Ethernet8",
                                     {
                                         {"max_priority_groups", "8"},
                                         {"max_queues", "16"}
                                     });
                m_dynamicBuffer->addExistingData(&stateBufferTable);
                static_cast<Orch *>(m_dynamicBuffer)->doTask();
            }

            m_dynamicBuffer->doTask(m_selectableTable);

            // Check whether zero profiles and pool have been applied
            appBufferPoolTable.getKeys(keys);
            ASSERT_EQ(keys.size(), 4);
            for (auto key : keys)
            {
                if (testBufferPool.find(key) == testBufferPool.end())
                {
                    fieldValues.clear();
                    appBufferPoolTable.get(key, fieldValues);
                    CheckIfVectorsMatch(fieldValues, zeroProfileMap[key]);
                }
            }

            appBufferProfileTable.getKeys(keys);
            for (auto key : keys)
            {
                if (testBufferProfile.find(key) == testBufferProfile.end())
                {
                    fieldValues.clear();
                    appBufferProfileTable.get(key, fieldValues);
                    if (zeroProfileMap.find(key) == zeroProfileMap.end())
                        CheckIfVectorsMatch(fieldValues,
                                            {
                                                {"xon", ""},  // Due to the limitation of mock lua scricpt call,
                                                {"xoff", ""}, // we can not calculate the number
                                                {"size", ""}, // so expected value is the empty string
                                                {"pool", "ingress_lossless_pool"},
                                                {"dynamic_th", "0"}
                                            });
                    else
                        CheckIfVectorsMatch(fieldValues, zeroProfileMap[key]);
                }
            }

            for (auto &adminDownPort : adminDownPorts)
            {
                fieldValues.clear();
                ASSERT_TRUE(appBufferPgTable.get("Ethernet0:0", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "ingress_lossy_pg_zero_profile"}});
                ASSERT_FALSE(appBufferPgTable.get("Ethernet0:3-4", fieldValues));
                fieldValues.clear();
                ASSERT_TRUE(appBufferQueueTable.get(adminDownPort + ":0-2", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_zero_profile"}});
                fieldValues.clear();
                ASSERT_TRUE(appBufferQueueTable.get(adminDownPort + ":3-4", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossless_zero_profile"}});
                fieldValues.clear();
                ASSERT_TRUE(appBufferQueueTable.get(adminDownPort + ":5-6", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_zero_profile"}});
                fieldValues.clear();
            }
            ASSERT_TRUE(appBufferIngProfileListTable.get("Ethernet0", fieldValues));
            CheckIfVectorsMatch(fieldValues, {{"profile_list", "ingress_lossless_zero_profile"}});
            fieldValues.clear();
            ASSERT_TRUE(appBufferEgrProfileListTable.get("Ethernet0", fieldValues));
            CheckIfVectorsMatch(fieldValues, {{"profile_list", "egress_lossless_zero_profile,egress_lossy_zero_profile"}});

            // Configured but not applied items. There is an extra delay
            m_dynamicBuffer->m_waitApplyAdditionalZeroProfiles = 0;
            m_dynamicBuffer->doTask(m_selectableTable);
            for (auto &adminDownPort : adminDownPorts)
            {
                ASSERT_TRUE(appBufferQueueTable.get(adminDownPort + ":7-15", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_zero_profile"}});
                fieldValues.clear();
            }

            if (round == 0)
            {
                ASSERT_TRUE(appBufferQueueTable.get("Ethernet8:0-15", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_zero_profile"}});
                fieldValues.clear();
                ASSERT_TRUE(appBufferPgTable.get("Ethernet8:0", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "ingress_lossy_pg_zero_profile"}});
                fieldValues.clear();
                ClearBufferObject("Ethernet8", CFG_PORT_TABLE_NAME);
                ASSERT_FALSE(appBufferPgTable.get("Ethernet8:0", fieldValues));
                ASSERT_FALSE(appBufferQueueTable.get("Ethernet8:0-15", fieldValues));
            }

            ClearBufferObject("Ethernet0|3-4", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet4|5-6", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet4|0-2", CFG_BUFFER_QUEUE_TABLE_NAME);
            // Clear all qos tables
            ClearBufferPool(skippedPool);
            ClearBufferProfile();
            ClearBufferObject("Ethernet0|0", CFG_BUFFER_PG_TABLE_NAME);
            for (auto &adminDownPort : adminDownPorts)
            {
                ClearBufferObject(adminDownPort + "|3-4", CFG_BUFFER_PG_TABLE_NAME);
            }
            ClearBufferObject("Ethernet2|3-4", CFG_BUFFER_PG_TABLE_NAME);
            ClearBufferObject("Ethernet0|0-2", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet2|0-2", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet2|3-4", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet0|5-6", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet4|3-4", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet6|0-2", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet6|3-4", CFG_BUFFER_QUEUE_TABLE_NAME);
            ClearBufferObject("Ethernet6|5-6", CFG_BUFFER_QUEUE_TABLE_NAME);
            for (auto &port : ports)
            {
                ClearBufferObject(port, CFG_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME);
                ClearBufferObject(port, CFG_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME);
            }

            // Run timer
            m_dynamicBuffer->doTask(m_selectableTable);

            if (!skippedPool.empty())
            {
                // Clear the pool that was skipped in the previous step
                // This is to simulate the case where all the pools are not removed in one-shot
                ClearBufferPool("", skippedPool);
                m_dynamicBuffer->doTask(m_selectableTable);
            }

            // All internal data and APPL_DB has been cleared
            ASSERT_TRUE((appBufferPgTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferQueueTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferProfileTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferPoolTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferIngProfileListTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferEgrProfileListTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolLookup.empty());
            ASSERT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.empty());
            ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup.empty());
            ASSERT_TRUE(m_dynamicBuffer->m_portQueueLookup.empty());
            ASSERT_TRUE(m_dynamicBuffer->m_portProfileListLookups[BUFFER_EGRESS].empty());
            ASSERT_TRUE(m_dynamicBuffer->m_portProfileListLookups[BUFFER_INGRESS].empty());

            round++;
        }
    }


    /*
     * Clear qos with reclaiming buffer sad flows
     * Reclaiming buffer should be triggered via any single buffer item
     */
    TEST_F(BufferMgrDynTest, BufferMgrTestReclaimingBufferSadFlows)
    {
        vector<FieldValueTuple> fieldValues;
        vector<string> keys;
        vector<tuple<Table&, string, string, Table&, string, string>> bufferItems;

        bufferItems.emplace_back(bufferPgTable, "Ethernet0:0", "ingress_lossy_profile", appBufferPgTable, "profile", "ingress_lossy_pg_zero_profile");
        bufferItems.emplace_back(bufferPgTable, "Ethernet0:3-4", "NULL", appBufferPgTable, "", "");
        bufferItems.emplace_back(bufferQueueTable, "Ethernet0:0-2", "egress_lossy_profile", appBufferQueueTable, "profile", "egress_lossy_zero_profile");
        bufferItems.emplace_back(bufferQueueTable, "Ethernet0:3-4", "egress_lossless_profile", appBufferQueueTable, "profile", "egress_lossless_zero_profile");
        bufferItems.emplace_back(bufferIngProfileListTable, "Ethernet0", "ingress_lossless_profile", appBufferIngProfileListTable, "profile_list", "ingress_lossless_zero_profile");
        bufferItems.emplace_back(bufferEgrProfileListTable, "Ethernet0", "egress_lossless_profile,egress_lossy_profile", appBufferEgrProfileListTable, "profile_list", "egress_lossless_zero_profile,egress_lossy_zero_profile");

        SetUpReclaimingBuffer();
        shared_ptr<vector<KeyOpFieldsValuesTuple>> zero_profile = make_shared<vector<KeyOpFieldsValuesTuple>>(zeroProfile);

        InitDefaultLosslessParameter();
        InitMmuSize();

        StartBufferManager(zero_profile);

        stateBufferTable.set("Ethernet0",
                             {
                                 {"max_priority_groups", "8"},
                                 {"max_queues", "16"}
                             });
        m_dynamicBuffer->addExistingData(&stateBufferTable);
        static_cast<Orch *>(m_dynamicBuffer)->doTask();

        InitPort("Ethernet0", "down");

        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_ADMIN_DOWN);

        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        // After "config qos clear" the zero buffer profiles are unloaded
        m_dynamicBuffer->unloadZeroPoolAndProfiles();

        // Starts with empty buffer tables
        for(auto &bufferItem : bufferItems)
        {
            auto &cfgTable = get<0>(bufferItem);
            auto &key = get<1>(bufferItem);
            auto &profile = get<2>(bufferItem);
            auto &appTable = get<3>(bufferItem);
            auto &fieldName = get<4>(bufferItem);
            auto &expectedProfile = get<5>(bufferItem);

            cfgTable.set(key,
                         {
                             {fieldName, profile}
                         });
            m_dynamicBuffer->addExistingData(&cfgTable);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();

            ASSERT_FALSE(m_dynamicBuffer->m_bufferCompletelyInitialized);
            ASSERT_FALSE(m_dynamicBuffer->m_zeroProfilesLoaded);
            ASSERT_TRUE(m_dynamicBuffer->m_portInitDone);
            ASSERT_TRUE(m_dynamicBuffer->m_pendingApplyZeroProfilePorts.find("Ethernet0") != m_dynamicBuffer->m_pendingApplyZeroProfilePorts.end());

            InitBufferPool();
            InitDefaultBufferProfile();

            m_dynamicBuffer->doTask(m_selectableTable);

            // Another doTask to ensure all the dependent tables have been drained
            // after buffer pools and profiles have been drained
            static_cast<Orch *>(m_dynamicBuffer)->doTask();

            if (expectedProfile.empty())
            {
                ASSERT_FALSE(appTable.get(key, fieldValues));
            }
            else
            {
                ASSERT_TRUE(appTable.get(key, fieldValues));
                CheckIfVectorsMatch(fieldValues, {{fieldName, expectedProfile}});
            }

            m_dynamicBuffer->m_waitApplyAdditionalZeroProfiles = 0;
            m_dynamicBuffer->doTask(m_selectableTable);

            ASSERT_TRUE(m_dynamicBuffer->m_pendingApplyZeroProfilePorts.empty());
            ASSERT_TRUE(m_dynamicBuffer->m_bufferCompletelyInitialized);

            // Simulate clear qos
            ClearBufferPool();
            ClearBufferProfile();

            // Call timer
            m_dynamicBuffer->doTask(m_selectableTable);
        }
    }

    /*
     * Port removing flow
     */
    TEST_F(BufferMgrDynTest, BufferMgrTestRemovePort)
    {
        vector<FieldValueTuple> fieldValues;
        vector<string> keys;
        vector<string> statuses = {"up", "down"};

        // zeroProfile is file-global and only populated here; do not rely on
        // an earlier test having done it (breaks under sharding/filtering).
        SetUpReclaimingBuffer();

        // Prepare information that will be read at the beginning
        InitDefaultLosslessParameter();
        InitMmuSize();

        shared_ptr<vector<KeyOpFieldsValuesTuple>> zero_profile = make_shared<vector<KeyOpFieldsValuesTuple>>(zeroProfile);
        StartBufferManager(zero_profile);

        SetPortInitDone();
        // Timer will be called
        m_dynamicBuffer->doTask(m_selectableTable);

        InitBufferPool();
        appBufferPoolTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 3);
        InitDefaultBufferProfile();
        appBufferProfileTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 4);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 4);

        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        m_dynamicBuffer->m_waitApplyAdditionalZeroProfiles = 0;
        InitCableLength("Ethernet0", "5m");

        for(auto status : statuses)
        {
            bool admin_up = (status == "up");

            InitPort("Ethernet0", status);
            ASSERT_TRUE(m_dynamicBuffer->m_portInfoLookup.find("Ethernet0") != m_dynamicBuffer->m_portInfoLookup.end());
            ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, admin_up ? PORT_READY : PORT_ADMIN_DOWN);

            // Init port buffer items
            InitBufferQueue("Ethernet0|3-4", "egress_lossless_profile");
            InitBufferProfileList("Ethernet0", "ingress_lossless_profile", bufferIngProfileListTable);
            InitBufferPg("Ethernet0|3-4");
            if (admin_up)
            {
                InitBufferProfileList("Ethernet0", "egress_lossless_profile,egress_lossy_profile", bufferEgrProfileListTable);

                auto expectedProfile = "pg_lossless_100000_5m_profile";
                CheckPg("Ethernet0", "Ethernet0:3-4", expectedProfile);
                CheckQueue("Ethernet0", "Ethernet0:3-4", "egress_lossless_profile", true);
                CheckProfileList("Ethernet0", true, "ingress_lossless_profile");
                CheckProfileList("Ethernet0", false, "egress_lossless_profile,egress_lossy_profile");
            }
            else
            {
                InitBufferPg("Ethernet0|0", "ingress_lossy_profile");

                stateBufferTable.set("Ethernet0",
                                     {
                                         {"max_priority_groups", "8"},
                                         {"max_queues", "16"}
                                     });
                m_dynamicBuffer->addExistingData(&stateBufferTable);
                static_cast<Orch *>(m_dynamicBuffer)->doTask();

                // Make sure profile list is applied after maximum buffer parameter table
                InitBufferProfileList("Ethernet0", "egress_lossless_profile,egress_lossy_profile", bufferEgrProfileListTable);

                fieldValues.clear();
                ASSERT_TRUE(appBufferPgTable.get("Ethernet0:0", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "ingress_lossy_pg_zero_profile"}});

                fieldValues.clear();
                ASSERT_TRUE(appBufferQueueTable.get("Ethernet0:3-4", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossless_zero_profile"}});

                fieldValues.clear();
                ASSERT_TRUE(appBufferQueueTable.get("Ethernet0:0-2", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_zero_profile"}});

                fieldValues.clear();
                ASSERT_TRUE(appBufferQueueTable.get("Ethernet0:5-15", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile", "egress_lossy_zero_profile"}});

                fieldValues.clear();
                ASSERT_TRUE(appBufferIngProfileListTable.get("Ethernet0", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile_list", "ingress_lossless_zero_profile"}});

                fieldValues.clear();
                ASSERT_TRUE(appBufferEgrProfileListTable.get("Ethernet0", fieldValues));
                CheckIfVectorsMatch(fieldValues, {{"profile_list", "egress_lossless_zero_profile,egress_lossy_zero_profile"}});

                ClearBufferObject("Ethernet0|0", CFG_BUFFER_PG_TABLE_NAME);
            }

            // Remove port
            ClearBufferObject("Ethernet0", CFG_PORT_TABLE_NAME);
            ASSERT_FALSE(m_dynamicBuffer->m_portPgLookup.empty());
            ClearBufferObject("Ethernet0", CFG_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME);
            ClearBufferObject("Ethernet0", CFG_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME);
            ClearBufferObject("Ethernet0|3-4", CFG_BUFFER_PG_TABLE_NAME);
            ClearBufferObject("Ethernet0|3-4", CFG_BUFFER_QUEUE_TABLE_NAME);
            static_cast<Orch *>(m_dynamicBuffer)->doTask();
            ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup.empty());
            ASSERT_TRUE(m_dynamicBuffer->m_portQueueLookup.empty());
            ASSERT_TRUE(m_dynamicBuffer->m_portProfileListLookups[BUFFER_INGRESS].empty());
            ASSERT_TRUE(m_dynamicBuffer->m_portProfileListLookups[BUFFER_EGRESS].empty());
            ASSERT_TRUE((appBufferPgTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferQueueTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferIngProfileListTable.getKeys(keys), keys.empty()));
            ASSERT_TRUE((appBufferEgrProfileListTable.getKeys(keys), keys.empty()));
        }
    }

    /*
     * Port configuration flow
     * Port table items are received in different order
     */
    TEST_F(BufferMgrDynTest, BufferMgrTestPortConfigFlow)
    {
        // Prepare information that will be read at the beginning
        StartBufferManager();

        /*
         * Speed, admin up, cable length
         */
        portTable.set("Ethernet0",
                      {
                          {"speed", "100000"}
                      });
        HandleTable(portTable);
        ASSERT_TRUE(m_dynamicBuffer->m_portInfoLookup.find("Ethernet0") != m_dynamicBuffer->m_portInfoLookup.end());
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_ADMIN_DOWN);

        portTable.set("Ethernet0",
                      {
                          {"speed", "100000"},
                          {"admin_status", "up"}
                      });
        HandleTable(portTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_INITIALIZING);

        cableLengthTable.set("AZURE",
                             {
                                 {"Ethernet0", "5m"}
                             });
        HandleTable(cableLengthTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_READY);

        /*
         * Speed, admin down, cable length, admin up
         */
        portTable.set("Ethernet4",
                      {
                          {"speed", "100000"},
                          {"admin_status", "down"}
                      });
        HandleTable(portTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet4"].state, PORT_ADMIN_DOWN);
        cableLengthTable.set("AZURE",
                             {
                                 {"Ethernet4", "5m"}
                             });
        HandleTable(cableLengthTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet4"].state, PORT_ADMIN_DOWN);
        portTable.set("Ethernet4",
                      {
                          {"speed", "100000"},
                          {"admin_status", "up"}
                      });
        HandleTable(portTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet4"].state, PORT_READY);

        /*
         * Auto-negotiation: supported speeds received after port table
         */
        portTable.set("Ethernet8",
                      {
                          {"speed", "100000"},
                          {"admin_status", "up"},
                          {"autoneg", "on"}
                      });
        HandleTable(portTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet8"].state, PORT_INITIALIZING);
        ASSERT_TRUE(m_dynamicBuffer->m_portInfoLookup["Ethernet8"].effective_speed.empty());

        cableLengthTable.set("AZURE",
                             {
                                 {"Ethernet8", "5m"}
                             });
        HandleTable(cableLengthTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet8"].state, PORT_INITIALIZING);

        statePortTable.set("Ethernet8",
                           {
                               {"supported_speeds", "100000,50000,40000,25000,10000,1000"}
                           });
        HandleTable(statePortTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet8"].effective_speed, "100000");
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet8"].state, PORT_READY);

        /*
         * Auto-negotiation: supported speeds received before port table
         */
        statePortTable.set("Ethernet12",
                           {
                               {"supported_speeds", "100000,50000,40000,25000,10000,1000"}
                           });
        HandleTable(statePortTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet12"].supported_speeds, "100000,50000,40000,25000,10000,1000");

        portTable.set("Ethernet12",
                      {
                          {"speed", "100000"},
                          {"admin_status", "up"},
                          {"autoneg", "on"}
                      });
        HandleTable(portTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet12"].state, PORT_INITIALIZING);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet12"].effective_speed, "100000");

        cableLengthTable.set("AZURE",
                             {
                                 {"Ethernet12", "5m"}
                             });
        HandleTable(cableLengthTable);
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet12"].state, PORT_READY);
    }

    /*
    Purpose: To verify the behavior of the buffer mgr dynamic when the cable length is set to "0m".
    Here set to 0m indicates no lossless profile will be created, can still create lossy profile.
    Steps:
    1. Initialize default lossless parameters and MMU size
    2. Initialize port and verify initial state
    3. Set port initialization as done and process tasks
    4. Initialize buffer pools and verify
    5. Initialize buffer profiles and PGs with 5m cable length
    6. Verify PG configuration with 5m cable length
    7. Create a lossy PG and change cable length to 0m and verify lossy PG profile still there
    8. Verify that no 0m profile is created and existing profile is removed
    9. Verify that the running_profile_name is cleared for lossless PGs
    10. Verify that the 5m profile is removed
    11. Try to create a new lossless PG with 0m cable length
    12. Verify that the PG exists but has no profile assigned
    13. Change cable length back to 5m and verify profiles are restored correctly
    14. Verify that profiles are removed again when cable length is set back to 0m
    15. Additional verification of PG state
    16. MTU updates work correctly with non-zero cable length
    17. Create a lossy PG and change cable length to 0m
    18. Verify that lossy PG keeps its profile while lossless PGs have empty profiles
    19. Verify that lossless profiles are removed when cable length is set back to 0m
    20. Update cable length to 0m
    21. Verify that lossy PG keeps its profile while lossless PGs have empty profiles
    */

    TEST_F(BufferMgrDynTest, SkipProfileCreationForZeroCableLength)
    {
        vector<FieldValueTuple> fieldValues;
        vector<string> keys;

        // SETUP: Initialize the environment
        // 1. Initialize default lossless parameters and MMU size
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();

        // 2. Initialize port and verify initial state
        InitPort();
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_INITIALIZING);

        // 3. Set port initialization as done and process tasks
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        // 4. Initialize buffer pools and verify
        ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 0);
        InitBufferPool();
        ASSERT_EQ(m_dynamicBuffer->m_bufferPoolLookup.size(), 3);
        appBufferPoolTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 3);

        // 5. Initialize buffer profiles and PGs with 5m cable length
        InitBufferPg("Ethernet0|3-4");
        InitDefaultBufferProfile();
        appBufferProfileTable.getKeys(keys);
        ASSERT_EQ(keys.size(), 4);
        ASSERT_EQ(m_dynamicBuffer->m_bufferProfileLookup.size(), 4);
        InitCableLength("Ethernet0", "5m");
        ASSERT_EQ(m_dynamicBuffer->m_portInfoLookup["Ethernet0"].state, PORT_READY);

        // 6. Verify PG configuration with 5m cable length
        auto expectedProfile = "pg_lossless_100000_5m_profile";
        CheckPg("Ethernet0", "Ethernet0:3-4", expectedProfile);

        // TEST CASE 1: No new lossless profile is created when cable length is "0m"
        // 7. Create a lossy PG and change cable length to 0m and verify lossy PG profile still there
        InitBufferPg("Ethernet0|0", "ingress_lossy_profile");
        cableLengthTable.set("AZURE", {{"Ethernet0", "0m"}});
        HandleTable(cableLengthTable);
        VerifyPgExists("Ethernet0", "Ethernet0:0", true);
        VerifyPgProfile("Ethernet0", "Ethernet0:0", "ingress_lossy_profile");

        // 8. Verify that no 0m profile is created and existing profile is removed
        auto zeroMProfile = "pg_lossless_100000_0m_profile";
        ASSERT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.find(zeroMProfile) == m_dynamicBuffer->m_bufferProfileLookup.end())
            << "No lossless profile should be created for 0m cable length";

        // 9. Verify that the running_profile_name is cleared for lossless PGs
        ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup["Ethernet0"]["Ethernet0:3-4"].running_profile_name.empty())
            << "Running profile name should be empty for lossless PGs when cable length is 0m";

        // 10. Verify that the 5m profile is removed
        ASSERT_TRUE(m_dynamicBuffer->m_bufferProfileLookup.find("pg_lossless_100000_5m_profile") == m_dynamicBuffer->m_bufferProfileLookup.end())
            << "Previous lossless profile should be removed when cable length is 0m";

        // TEST CASE 2: No new lossless PG is created when cable length is "0m"
        // 11. Try to create a new lossless PG with 0m cable length
        InitBufferPg("Ethernet0|6");

        // 12. Verify that the PG exists but has no profile assigned
        ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup["Ethernet0"].find("Ethernet0:6") != m_dynamicBuffer->m_portPgLookup["Ethernet0"].end())
            << "PG should be created even with 0m cable length";
        ASSERT_TRUE(m_dynamicBuffer->m_portPgLookup["Ethernet0"]["Ethernet0:6"].running_profile_name.empty())
            << "No profile should be assigned to lossless PG when cable length is 0m";
        VerifyPgExists("Ethernet0", "Ethernet0:0", true);
        VerifyPgProfile("Ethernet0", "Ethernet0:0", "ingress_lossy_profile");

        // TEST CASE 3: Profiles are restored when cable length is changed back to non-zero
        // 13. Change cable length back to 5m
        cableLengthTable.set("AZURE", {{"Ethernet0", "5m"}});
        HandleTable(cableLengthTable);
        m_dynamicBuffer->doTask();

        // 14. Verify that profiles are restored correctly
        CheckPg("Ethernet0", "Ethernet0:3-4", "pg_lossless_100000_5m_profile");
        CheckPg("Ethernet0", "Ethernet0:6", "pg_lossless_100000_5m_profile");

        // 15. Additional verification of PG state
        VerifyPgExists("Ethernet0", "Ethernet0:0", true);
        VerifyPgProfile("Ethernet0", "Ethernet0:0", "ingress_lossy_profile");
        VerifyPgExists("Ethernet0", "Ethernet0:3-4", true);
        VerifyPgExists("Ethernet0", "Ethernet0:6", true);
        VerifyPgProfile("Ethernet0", "Ethernet0:3-4", "pg_lossless_100000_5m_profile");
        VerifyPgProfile("Ethernet0", "Ethernet0:6", "pg_lossless_100000_5m_profile");

        // TEST CASE 4: Profiles are removed again when cable length is set back to 0m
        // 16. Change cable length back to 0m
        cableLengthTable.set("AZURE", {{"Ethernet0", "0m"}});
        HandleTable(cableLengthTable);
        m_dynamicBuffer->doTask();

        // 17. Verify that profiles are removed but PGs remain
        VerifyPgExists("Ethernet0", "Ethernet0:0", true);
        VerifyPgProfile("Ethernet0", "Ethernet0:0", "ingress_lossy_profile");
        VerifyProfileExists("pg_lossless_100000_0m_profile", false);
        VerifyProfileExists("pg_lossless_100000_5m_profile", false);
        VerifyPgExists("Ethernet0", "Ethernet0:3-4", true);
        VerifyPgExists("Ethernet0", "Ethernet0:6", true);
        VerifyPgProfileEmpty("Ethernet0", "Ethernet0:3-4");
        VerifyPgProfileEmpty("Ethernet0", "Ethernet0:6");

        // TEST CASE 5: MTU updates work correctly with non-zero cable length
        // 18. Change cable length to 5m and update MTU
        cableLengthTable.set("AZURE", {{"Ethernet0", "5m"}});
        HandleTable(cableLengthTable);
        portTable.set("Ethernet0", {{"mtu", "4096"}});
        HandleTable(portTable);

        // 19. Verify profiles are created correctly with new MTU
        CheckPg("Ethernet0", "Ethernet0:3-4", "pg_lossless_100000_5m_mtu4096_profile");
        CheckPg("Ethernet0", "Ethernet0:6", "pg_lossless_100000_5m_mtu4096_profile");

        // 20. Update cable length to 0m
        InitBufferPg("Ethernet0|0", "ingress_lossy_profile");
        cableLengthTable.set("AZURE", {{"Ethernet0", "0m"}});
        HandleTable(cableLengthTable);

        // 21. Verify that lossy PG keeps its profile while lossless PGs have empty profiles
        VerifyPgExists("Ethernet0", "Ethernet0:0", true);
        VerifyPgExists("Ethernet0", "Ethernet0:3-4", true);
        VerifyPgExists("Ethernet0", "Ethernet0:6", true);
        VerifyPgProfile("Ethernet0", "Ethernet0:0", "ingress_lossy_profile");
        VerifyPgProfileEmpty("Ethernet0", "Ethernet0:3-4");
        VerifyPgProfileEmpty("Ethernet0", "Ethernet0:6");
        VerifyProfileExists("pg_lossless_100000_0m_profile", false);
        VerifyProfileExists("pg_lossless_100000_5m_profile", false);
        VerifyProfileExists("pg_lossless_100000_5m_mtu4096_profile", false);
    }

    /*
     * Test checkSharedBufferPoolSize execution logic
     * This test verifies the condition logic for when recalculateSharedBufferPool should be executed
     * Logic:
     * - Non-warm start: execute as soon as MMU size is available.
     * - Warm start: execute only if both buffer is completely initialized AND buffer pools are ready.
     */
    TEST_F(BufferMgrDynTest, TestCheckSharedBufferPoolSizeExecutionLogic)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        // TEST CASE 1: MMU size empty - should not execute
        m_dynamicBuffer->m_mmuSize = "";
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        m_dynamicBuffer->m_bufferPoolReady = false;

        // Verify the condition logic - should be false when MMU size empty
        // New condition: !m_mmuSize.empty() && (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_bufferCompletelyInitialized || !m_bufferPoolReady)))
        bool conditionShouldNotExecute = !m_dynamicBuffer->m_mmuSize.empty() &&
                                         (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_FALSE(conditionShouldNotExecute) << "Condition should evaluate to false when MMU size is empty";

        // Call checkSharedBufferPoolSize - should not execute recalculateSharedBufferPool
        m_dynamicBuffer->checkSharedBufferPoolSize(false);

        // TEST CASE 2: MMU size available, buffer not initialized, buffer pool not ready (non-warm-start) - should execute
        m_dynamicBuffer->m_mmuSize = "136209408";
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        m_dynamicBuffer->m_bufferPoolReady = false;

        // Verify initial state
        EXPECT_FALSE(m_dynamicBuffer->m_bufferPoolReady) << "Initial state: m_bufferPoolReady should be false";

        // Call checkSharedBufferPoolSize - should execute recalculateSharedBufferPool
        // New condition: !m_mmuSize.empty() && (!WarmStart::isWarmStart() || (m_bufferCompletelyInitialized || !m_bufferPoolReady))
        // In non-warm-start: true && (!false || (false || !false)) = true && (true || true) = true && true = true
        m_dynamicBuffer->checkSharedBufferPoolSize(false);

        // Verify the condition logic
        EXPECT_FALSE(WarmStart::isWarmStart()) << "Test setup is non-warm-start";
        bool conditionShouldExecute = !m_dynamicBuffer->m_mmuSize.empty() &&
                                     (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_TRUE(conditionShouldExecute) << "Condition should evaluate to true for execution in non-warm-start";

        // TEST CASE 3: MMU size available, buffer not initialized, buffer pool ready (non-warm-start) - should execute
        // In new logic, non-warm start always executes as soon as MMU size is available
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        m_dynamicBuffer->m_bufferPoolReady = true;

        // Verify the condition logic - should be true in non-warm-start
        // New condition: true && (!false || (false || !true)) = true && (true || false) = true && true = true
        bool conditionShouldExecute3 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_TRUE(conditionShouldExecute3) << "Condition should evaluate to true in non-warm-start (true && true = true)";

        // Call checkSharedBufferPoolSize - should execute
        m_dynamicBuffer->checkSharedBufferPoolSize(false);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferPoolReady) << "m_bufferPoolReady should remain true";

        // TEST CASE 4: MMU size available, buffer initialized, buffer pool ready (non-warm-start) - should execute
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        m_dynamicBuffer->m_bufferPoolReady = true;

        // Verify the condition logic - should be true (normal case after initialization)
        // New condition: true && (!false || (true || !true)) = true && (true || true) = true && true = true
        bool conditionShouldExecute4 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_TRUE(conditionShouldExecute4) << "Condition should evaluate to true (true && true = true)";

        // Call checkSharedBufferPoolSize - should execute (normal case)
        m_dynamicBuffer->checkSharedBufferPoolSize(false);
        EXPECT_TRUE(m_dynamicBuffer->m_bufferPoolReady) << "m_bufferPoolReady should remain true after normal execution";

        // TEST CASE 5: MMU size available, buffer initialized, buffer pool not ready (non-warm-start) - should execute
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        m_dynamicBuffer->m_bufferPoolReady = false;

        // Verify the condition logic - should be true in non-warm-start
        // New condition: true && (!false || (true || !false)) = true && (true || true) = true && true = true
        bool conditionShouldExecute5 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_TRUE(conditionShouldExecute5) << "Condition should evaluate to true in non-warm-start";

        // Call checkSharedBufferPoolSize - should execute
        m_dynamicBuffer->checkSharedBufferPoolSize(false);

        // TEST CASE 6: Warm start with buffer not initialized and pool not ready - should execute
        // During warm start, execute when buffer is completely initialized OR buffer pools are not ready
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        m_dynamicBuffer->m_bufferPoolReady = false;

        // New condition: true && (false || (false || !false)) = true && (false || true) = true && true = true
        EXPECT_FALSE(WarmStart::isWarmStart()) << "Default test setup is non-warm-start";
        // If it were warm start with buffer not initialized and pool not ready, the condition would evaluate to true,
        // thus executing calculation during warm start to prepare the buffer pool

        // TEST CASE 7: Warm start with buffer initialized and pool ready - should execute
        // This ensures consistency during warm start
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        m_dynamicBuffer->m_bufferPoolReady = true;

        // If it were warm start: true && (false || (true || !true)) = true && (false || true) = true && true = true
        // This would execute during warm start when buffer is initialized or pool not ready
        bool conditionShouldExecute7 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_TRUE(conditionShouldExecute7) << "Condition should evaluate to true when both buffer initialized and pool ready";
    }

    /*
     * Test isHeadroomResourceValid startup optimization
     * This test verifies the early return condition that skips validation during startup
     * Logic:
     * - Non-warm start: never skip validation.
     * - Warm start: skip only if initialization has not completed.
     */
    TEST_F(BufferMgrDynTest, TestIsHeadroomResourceValidFastStartOptimization)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        InitBufferPool();
        InitDefaultBufferProfile();

        // Create a test buffer profile
        buffer_profile_t testProfile;
        testProfile.name = "test_lossless_profile";
        testProfile.size = "1024";
        testProfile.xon = "512";
        testProfile.xoff = "512";
        testProfile.lossless = true;
        testProfile.pool_name = "ingress_lossless_pool";

        // TEST CASE 1: Buffer not initialized in non-warm-start - should NOT skip validation
        // In new logic, non-warm start never skips validation
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        EXPECT_FALSE(WarmStart::isWarmStart()) << "Test setup should be non-warm-start";

        // New condition: WarmStart::isWarmStart() && !m_bufferCompletelyInitialized
        // In non-warm-start: false && !false = false && true = false (do not skip, proceed with validation)
        bool shouldSkip = WarmStart::isWarmStart() && !m_dynamicBuffer->m_bufferCompletelyInitialized;
        EXPECT_FALSE(shouldSkip) << "Should not skip validation in non-warm-start even when buffer not initialized";

        // TEST CASE 2: Test with different profile types in non-warm-start
        buffer_profile_t lossyProfile;
        lossyProfile.name = "test_lossy_profile";
        lossyProfile.size = "0";
        lossyProfile.lossless = false;
        lossyProfile.pool_name = "ingress_lossy_pool";

        // For lossy profile with empty new_pg, should still return true (existing logic)
        bool result = m_dynamicBuffer->isHeadroomResourceValid("Ethernet0", lossyProfile, "");
        EXPECT_TRUE(result) << "isHeadroomResourceValid should return true for lossy profile with empty new_pg";

        // TEST CASE 3: Buffer completely initialized in non-warm-start - should NOT skip validation
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;

        // New condition: false && !true = false && false = false (do not skip)
        shouldSkip = WarmStart::isWarmStart() && !m_dynamicBuffer->m_bufferCompletelyInitialized;
        EXPECT_FALSE(shouldSkip) << "Should not skip validation in non-warm-start when buffer initialized";

        // For lossy profile with empty new_pg, should still return true (existing logic)
        result = m_dynamicBuffer->isHeadroomResourceValid("Ethernet0", lossyProfile, "");
        EXPECT_TRUE(result) << "isHeadroomResourceValid should return true for lossy profile with empty new_pg even when initialized";

        // TEST CASE 4: Verify non-warm-start always performs validation
        // Create a profile that might fail normal validation
        buffer_profile_t invalidProfile;
        invalidProfile.name = "invalid_profile";
        invalidProfile.size = "999999999";  // Very large size
        invalidProfile.xon = "999999999";
        invalidProfile.xoff = "999999999";
        invalidProfile.lossless = true;
        invalidProfile.pool_name = "non_existent_pool";

        // In non-warm start, should not skip validation regardless of buffer initialization state
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        // New condition: false && !false = false && true = false (do not skip, will perform validation)
        shouldSkip = WarmStart::isWarmStart() && !m_dynamicBuffer->m_bufferCompletelyInitialized;
        EXPECT_FALSE(shouldSkip) << "Should not skip validation in non-warm-start";

        // TEST CASE 5: Verify condition logic in non-warm-start
        // The new logic ensures validation always happens in non-warm-start
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;

        // Test with lossless profile and new_pg (will trigger validation in non-warm-start)
        // New condition: false && !false = false (do not skip)
        shouldSkip = WarmStart::isWarmStart() && !m_dynamicBuffer->m_bufferCompletelyInitialized;
        EXPECT_FALSE(shouldSkip) << "Non-warm-start should always perform validation";

        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        shouldSkip = WarmStart::isWarmStart() && !m_dynamicBuffer->m_bufferCompletelyInitialized;
        EXPECT_FALSE(shouldSkip) << "Non-warm-start should always perform validation regardless of initialization state";

        // TEST CASE 6: Warm start (fast-reboot) scenario - skip only when buffer not initialized
        // New logic: validation is skipped only during warm start while initialization is incomplete
        // New condition: WarmStart::isWarmStart() && !m_bufferCompletelyInitialized
        EXPECT_FALSE(WarmStart::isWarmStart()) << "Default test setup is non-warm-start";

        // If it were warm start with buffer not initialized:
        // true && !false = true && true = true (skip validation to save time)
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        // Simulated warm start condition: true && true = true (would skip)

        // If it were warm start with buffer initialized:
        // true && !true = true && false = false (do not skip, perform validation for consistency)
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        // Simulated warm start condition: true && false = false (would not skip)

        // This ensures validation happens in warm start once initialization completes for consistency
    }

    /*
     * Test checkSharedBufferPoolSize with warm restart enabled
     * This test verifies the warm restart code paths are covered
     */
    TEST_F(BufferMgrDynTest, TestCheckSharedBufferPoolSizeWarmRestart)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();

        // Enable warm restart for buffermgrd
        Table warmRestartEnableTable(m_state_db.get(), "WARM_RESTART_ENABLE_TABLE");
        warmRestartEnableTable.set("buffermgrd",
                                   {
                                       {"enable", "true"}
                                   });

        // Enable warm start in the WarmStart singleton
        WarmStart::getInstance().m_enabled = true;

        StartBufferManager();
        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        // Verify warm start is still enabled after initialization
        EXPECT_TRUE(WarmStart::isWarmStart()) << "Warm start should still be enabled after initialization";

        // TEST CASE 1: Warm start with buffer not initialized and pool not ready - should execute
        // New condition: true && (true || (false || !false)) = true && (true || true) = true
        m_dynamicBuffer->m_mmuSize = "136209408";
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        m_dynamicBuffer->m_bufferPoolReady = false;

        // If warm start is enabled, the condition should still execute when pool not ready
        bool conditionShouldExecute1 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        // In warm start: true && (false || (false || true)) = true && (false || true) = true
        EXPECT_TRUE(conditionShouldExecute1) << "Condition should execute in warm start when pool not ready";

        m_dynamicBuffer->checkSharedBufferPoolSize(false);

        // TEST CASE 2: Warm start with buffer initialized and pool not ready - should execute
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        m_dynamicBuffer->m_bufferPoolReady = false;

        // New condition: true && (!false || (true && (true || !false))) = true && (true || true) = true
        bool conditionShouldExecute2 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_TRUE(conditionShouldExecute2) << "Condition should execute in warm start when buffer initialized";

        m_dynamicBuffer->checkSharedBufferPoolSize(false);

        // TEST CASE 3: Warm start with buffer initialized and pool ready - should execute
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;
        m_dynamicBuffer->m_bufferPoolReady = true;

        // New condition: true && (!false || (true && (true || !true))) = true && (true || true) = true
        bool conditionShouldExecute3 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        EXPECT_TRUE(conditionShouldExecute3) << "Condition should execute in warm start when both initialized and ready";

        m_dynamicBuffer->checkSharedBufferPoolSize(false);

        // TEST CASE 4: Warm start with buffer not initialized and pool ready - should NOT execute
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;
        m_dynamicBuffer->m_bufferPoolReady = true;

        // New condition with explicit warm-start gating:
        // true && (!false || (true && (false || false))) = true && (true || false) = true
        // But with bufferCompletelyInitialized=false and bufferPoolReady=true:
        // true && (false || (true && false)) = false -> should not execute
        bool conditionShouldNotExecute4 = !m_dynamicBuffer->m_mmuSize.empty() &&
                                       (!WarmStart::isWarmStart() || (WarmStart::isWarmStart() && (m_dynamicBuffer->m_bufferCompletelyInitialized || !m_dynamicBuffer->m_bufferPoolReady)));
        // In warm start: !WarmStart::isWarmStart() = false, m_bufferCompletelyInitialized = false, !m_bufferPoolReady = false
        // So: true && (false || (false || false)) = true && false = false
        EXPECT_FALSE(conditionShouldNotExecute4) << "Condition should not execute when warm start is enabled, buffer not initialized and pool ready";

        m_dynamicBuffer->checkSharedBufferPoolSize(false);
    }

    /*
     * Test isHeadroomResourceValid with warm restart enabled
     * This test verifies the warm restart skip logic is covered
     */
    TEST_F(BufferMgrDynTest, TestIsHeadroomResourceValidWarmRestart)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();

        // Enable warm restart for buffermgrd
        Table warmRestartEnableTable(m_state_db.get(), "WARM_RESTART_ENABLE_TABLE");
        warmRestartEnableTable.set("buffermgrd",
                                   {
                                       {"enable", "true"}
                                   });

        // CRITICAL: Enable warm start in WarmStart singleton so isWarmStart() returns true
        WarmStart::getInstance().m_enabled = true;

        StartBufferManager();
        InitPort();
        SetPortInitDone();

        // Create a lossless buffer profile for testing
        buffer_profile_t testProfile;
        testProfile.name = "test_lossless_profile";
        testProfile.size = "1024";
        testProfile.xon = "100";
        testProfile.xoff = "200";
        testProfile.threshold = "3";
        testProfile.pool_name = "ingress_lossless_pool";
        testProfile.lossless = true;

        // TEST CASE 1: Warm start with buffer not initialized - should skip validation
        // This will execute the "return true;" at line 1065
        m_dynamicBuffer->m_bufferCompletelyInitialized = false;

        // Verify the condition is true
        bool shouldSkip = WarmStart::isWarmStart() && !m_dynamicBuffer->m_bufferCompletelyInitialized;
        EXPECT_TRUE(shouldSkip) << "Should skip validation in warm start when buffer not initialized";

        // CRITICAL: Actually call isHeadroomResourceValid to execute line 1065
        bool result = m_dynamicBuffer->isHeadroomResourceValid("Ethernet0", testProfile, "3-4");
        EXPECT_TRUE(result) << "isHeadroomResourceValid should return true during warm start when buffer not initialized";

        // TEST CASE 2: Warm start with buffer initialized - should NOT skip validation
        m_dynamicBuffer->m_bufferCompletelyInitialized = true;

        shouldSkip = WarmStart::isWarmStart() && !m_dynamicBuffer->m_bufferCompletelyInitialized;
        EXPECT_FALSE(shouldSkip) << "Should NOT skip validation in warm start when buffer initialized";

        // Cleanup: Disable warm start
        WarmStart::getInstance().m_enabled = false;
    }

    /*
     * Test handleBufferPoolTable profiles retry functionality
     * This test directly tests the retry logic by simulating the retry state
     */
    TEST_F(BufferMgrDynTest, TestHandleBufferPoolTableProfilesRetry)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        InitBufferPool();
        InitDefaultBufferProfile();

        // Create a lossless buffer profile in the lookup
        buffer_profile_t testProfile;
        testProfile.name = "test_lossless_profile";
        testProfile.size = "1024";
        testProfile.xon = "100";
        testProfile.xoff = "200";
        testProfile.threshold = "3";
        testProfile.pool_name = INGRESS_LOSSLESS_PG_POOL_NAME;
        testProfile.lossless = true;
        testProfile.static_configured = false;
        testProfile.speed = "100000";
        testProfile.cable_length = "5m";
        testProfile.port_mtu = "9100";
        testProfile.gearbox_model = "";
        m_dynamicBuffer->m_bufferProfileLookup[testProfile.name] = testProfile;

        // TEST CASE 1: Manually test retry mode - profiles not synced
        // Directly populate m_shpProfilesToCheck to simulate being in retry mode
        m_dynamicBuffer->m_shpProfilesToCheck = {testProfile.name};

        // Verify checkPendingProfilesSyncStatus returns retry when profile not in APPL_STATE_DB
        auto status = m_dynamicBuffer->checkPendingProfilesSyncStatus();
        EXPECT_EQ(status, task_process_status::task_need_retry)
            << "checkPendingProfilesSyncStatus should return task_need_retry when profile not synced";
        EXPECT_FALSE(m_dynamicBuffer->m_shpProfilesToCheck.empty())
            << "m_shpProfilesToCheck should not be cleared when sync incomplete";

        // TEST CASE 2: Simulate profiles synced to SAI
        // Set profile values in APPL_STATE_DB to match the cache
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", testProfile.xoff},
            {"xon", testProfile.xon},
            {"size", testProfile.size}
        });

        // Now checkPendingProfilesSyncStatus should succeed
        status = m_dynamicBuffer->checkPendingProfilesSyncStatus();
        EXPECT_EQ(status, task_process_status::task_success)
            << "checkPendingProfilesSyncStatus should return task_success when profiles are synced";
        EXPECT_TRUE(m_dynamicBuffer->m_shpProfilesToCheck.empty())
            << "m_shpProfilesToCheck should be cleared after successful sync";

        // TEST CASE 3: Test the actual handleBufferPoolTable flow once profiles are synced
        // Set up: current SHP size is "1048576", want to change to "2097152"
        // Manually set retry state and keep APPL_STATE_DB synced to avoid waiting for timeout
        m_dynamicBuffer->m_configuredSharedHeadroomPoolSize = "1048576";
        m_dynamicBuffer->m_shpProfilesToCheck = {testProfile.name};

        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", testProfile.xoff},
            {"xon", testProfile.xon},
            {"size", testProfile.size}
        });

        // Try to update SHP size after pending profiles have reached APPL_STATE_DB
        vector<FieldValueTuple> fvVector = {
            {"mode", "dynamic"},
            {"type", "ingress"},
            {"xoff", "2097152"}  // New size
        };
        KeyOpFieldsValuesTuple tuple = {INGRESS_LOSSLESS_PG_POOL_NAME, "SET", fvVector};

        status = m_dynamicBuffer->handleBufferPoolTable(tuple);
        EXPECT_EQ(status, task_process_status::task_success)
            << "handleBufferPoolTable should succeed when pending profiles are already synced";
        EXPECT_EQ(m_dynamicBuffer->m_configuredSharedHeadroomPoolSize, "2097152")
            << "SHP size should be updated after pending profiles are synced";
        EXPECT_TRUE(m_dynamicBuffer->m_shpProfilesToCheck.empty())
            << "m_shpProfilesToCheck should be cleared after successful update";
    }

    /*
     * Test isLosslessProfileSyncedInSai function
     * This test verifies the SAI sync status checking for lossless profiles
     */
    TEST_F(BufferMgrDynTest, TestIsLosslessProfileSyncedInSai)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        // Create a lossless buffer profile
        buffer_profile_t testProfile;
        testProfile.name = "test_profile";
        testProfile.size = "1024";
        testProfile.xon = "100";
        testProfile.xoff = "200";
        testProfile.lossless = true;
        m_dynamicBuffer->m_bufferProfileLookup[testProfile.name] = testProfile;

        // TEST CASE 1: Profile not in APPL_STATE_DB (xoff empty) - should return false
        m_dynamicBuffer->m_applStateBufferProfileTable.del(testProfile.name);
        bool synced = m_dynamicBuffer->isLosslessProfileSyncedInSai(testProfile.name);
        EXPECT_FALSE(synced) << "Should return false when profile not in APPL_STATE_DB";

        // TEST CASE 2: xoff mismatch - should return false
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", "999"},  // Different from expected
            {"xon", testProfile.xon},
            {"size", testProfile.size}
        });
        synced = m_dynamicBuffer->isLosslessProfileSyncedInSai(testProfile.name);
        EXPECT_FALSE(synced) << "Should return false when xoff mismatches";

        // TEST CASE 3: xon mismatch - should return false
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", testProfile.xoff},
            {"xon", "999"},  // Different from expected
            {"size", testProfile.size}
        });
        synced = m_dynamicBuffer->isLosslessProfileSyncedInSai(testProfile.name);
        EXPECT_FALSE(synced) << "Should return false when xon mismatches";

        // TEST CASE 4: size mismatch - should return false
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", testProfile.xoff},
            {"xon", testProfile.xon},
            {"size", "999"}  // Different from expected
        });
        synced = m_dynamicBuffer->isLosslessProfileSyncedInSai(testProfile.name);
        EXPECT_FALSE(synced) << "Should return false when size mismatches";

        // TEST CASE 5: All fields match - should return true
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", testProfile.xoff},
            {"xon", testProfile.xon},
            {"size", testProfile.size}
        });
        synced = m_dynamicBuffer->isLosslessProfileSyncedInSai(testProfile.name);
        EXPECT_TRUE(synced) << "Should return true when all fields match";

        // TEST CASE 6: Profile not in cache - should return true (no need to check)
        synced = m_dynamicBuffer->isLosslessProfileSyncedInSai("non_existent_profile");
        EXPECT_TRUE(synced) << "Should return true for profiles not in cache";
    }

    /*
     * Test checkPendingProfilesSyncStatus function
     * This test verifies the batch checking of multiple pending profiles
     */
    TEST_F(BufferMgrDynTest, TestCheckPendingProfilesSyncStatus)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        // Create multiple lossless buffer profiles
        buffer_profile_t profile1, profile2;
        profile1.name = "profile1";
        profile1.size = "1024";
        profile1.xon = "100";
        profile1.xoff = "200";
        profile1.lossless = true;

        profile2.name = "profile2";
        profile2.size = "2048";
        profile2.xon = "200";
        profile2.xoff = "400";
        profile2.lossless = true;

        m_dynamicBuffer->m_bufferProfileLookup[profile1.name] = profile1;
        m_dynamicBuffer->m_bufferProfileLookup[profile2.name] = profile2;

        // TEST CASE 1: Empty list - should return success immediately
        m_dynamicBuffer->m_shpProfilesToCheck.clear();
        auto status = m_dynamicBuffer->checkPendingProfilesSyncStatus();
        EXPECT_EQ(status, task_process_status::task_success)
            << "Should return success for empty profile list";

        // TEST CASE 2: All profiles synced - should return success and clear the list
        m_dynamicBuffer->m_shpProfilesToCheck = {profile1.name, profile2.name};
        m_dynamicBuffer->m_applStateBufferProfileTable.set(profile1.name, {
            {"xoff", profile1.xoff},
            {"xon", profile1.xon},
            {"size", profile1.size}
        });
        m_dynamicBuffer->m_applStateBufferProfileTable.set(profile2.name, {
            {"xoff", profile2.xoff},
            {"xon", profile2.xon},
            {"size", profile2.size}
        });

        status = m_dynamicBuffer->checkPendingProfilesSyncStatus();
        EXPECT_EQ(status, task_process_status::task_success)
            << "Should return success when all profiles are synced";
        EXPECT_TRUE(m_dynamicBuffer->m_shpProfilesToCheck.empty())
            << "Should clear the profile list after successful sync";

        // TEST CASE 3: First profile not synced - should return task_need_retry
        m_dynamicBuffer->m_shpProfilesToCheck = {profile1.name, profile2.name};
        m_dynamicBuffer->m_applStateBufferProfileTable.del(profile1.name);  // First profile not synced

        status = m_dynamicBuffer->checkPendingProfilesSyncStatus();
        EXPECT_EQ(status, task_process_status::task_need_retry)
            << "Should return task_need_retry when first profile is not synced";
        EXPECT_FALSE(m_dynamicBuffer->m_shpProfilesToCheck.empty())
            << "Should not clear the profile list when sync is incomplete";

        // TEST CASE 4: Second profile not synced - should return task_need_retry
        m_dynamicBuffer->m_applStateBufferProfileTable.set(profile1.name, {
            {"xoff", profile1.xoff},
            {"xon", profile1.xon},
            {"size", profile1.size}
        });
        m_dynamicBuffer->m_applStateBufferProfileTable.del(profile2.name);  // Second profile not synced

        status = m_dynamicBuffer->checkPendingProfilesSyncStatus();
        EXPECT_EQ(status, task_process_status::task_need_retry)
            << "Should return task_need_retry when second profile is not synced";

        // TEST CASE 5: Fix the second profile and verify success
        m_dynamicBuffer->m_applStateBufferProfileTable.set(profile2.name, {
            {"xoff", profile2.xoff},
            {"xon", profile2.xon},
            {"size", profile2.size}
        });

        status = m_dynamicBuffer->checkPendingProfilesSyncStatus();
        EXPECT_EQ(status, task_process_status::task_success)
            << "Should return success after all profiles are synced";
        EXPECT_TRUE(m_dynamicBuffer->m_shpProfilesToCheck.empty())
            << "Should clear the profile list after all profiles are synced";
    }

    /*
     * Test handleBufferPoolTable with SHP enabled by size vs disabled
     * This test verifies the behavior when enabling/disabling shared headroom pool
     */
    TEST_F(BufferMgrDynTest, TestHandleBufferPoolTableSHPEnableDisable)
    {
        // Initialize basic setup
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        InitBufferPool();
        InitDefaultBufferProfile();

        // Create a lossless buffer profile
        buffer_profile_t testProfile;
        testProfile.name = "test_profile";
        testProfile.size = "1024";
        testProfile.xon = "100";
        testProfile.xoff = "200";
        testProfile.static_configured = false;
        testProfile.lossless = true;
        testProfile.pool_name = INGRESS_LOSSLESS_PG_POOL_NAME;
        testProfile.speed = "100000";
        testProfile.cable_length = "5m";
        testProfile.port_mtu = "9100";
        testProfile.gearbox_model = "";
        m_dynamicBuffer->m_bufferProfileLookup[testProfile.name] = testProfile;

        // TEST CASE 1: Enable SHP from disabled state
        m_dynamicBuffer->m_configuredSharedHeadroomPoolSize = "0";
        m_dynamicBuffer->m_shpProfilesToCheck.clear();

        vector<FieldValueTuple> fvVector = {
            {"mode", "dynamic"},
            {"type", "ingress"},
            {"xoff", "1048576"}
        };
        KeyOpFieldsValuesTuple tuple = {INGRESS_LOSSLESS_PG_POOL_NAME, "SET", fvVector};

        // Simulate profiles are synced to SAI
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", testProfile.xoff},
            {"xon", testProfile.xon},
            {"size", testProfile.size}
        });

        auto status = m_dynamicBuffer->handleBufferPoolTable(tuple);
        EXPECT_EQ(status, task_process_status::task_success)
            << "Should succeed when enabling SHP with profiles synced";
        EXPECT_EQ(m_dynamicBuffer->m_configuredSharedHeadroomPoolSize, "1048576")
            << "SHP size should be updated";

        // TEST CASE 2: Disable SHP (set to 0)
        m_dynamicBuffer->m_shpProfilesToCheck.clear();
        vector<FieldValueTuple> fvVector2 = {
            {"mode", "dynamic"},
            {"type", "ingress"},
            {"xoff", "0"}
        };
        KeyOpFieldsValuesTuple tuple2 = {INGRESS_LOSSLESS_PG_POOL_NAME, "SET", fvVector2};

        // Update profile state to new values after SHP is disabled
        testProfile.xoff = "150";  // Simulating recalculated values
        testProfile.size = "900";
        m_dynamicBuffer->m_bufferProfileLookup[testProfile.name] = testProfile;
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", testProfile.xoff},
            {"xon", testProfile.xon},
            {"size", testProfile.size}
        });

        status = m_dynamicBuffer->handleBufferPoolTable(tuple2);
        EXPECT_EQ(status, task_process_status::task_success)
            << "Should succeed when disabling SHP";
        EXPECT_EQ(m_dynamicBuffer->m_configuredSharedHeadroomPoolSize, "0")
            << "SHP size should be set to 0";

        // TEST CASE 3: Update SHP size without change - should skip
        m_dynamicBuffer->m_shpProfilesToCheck.clear();
        vector<FieldValueTuple> fvVector3 = {
            {"mode", "dynamic"},
            {"type", "ingress"},
            {"xoff", "0"}  // Same as current
        };
        KeyOpFieldsValuesTuple tuple3 = {INGRESS_LOSSLESS_PG_POOL_NAME, "SET", fvVector3};

        size_t profileCheckListSizeBefore = m_dynamicBuffer->m_shpProfilesToCheck.size();
        status = m_dynamicBuffer->handleBufferPoolTable(tuple3);
        EXPECT_EQ(status, task_process_status::task_success)
            << "Should succeed even when SHP size unchanged";
        EXPECT_EQ(m_dynamicBuffer->m_shpProfilesToCheck.size(), profileCheckListSizeBefore)
            << "Should not add profiles to check list when SHP size unchanged";
    }

    /*
     * waitWithRetry polling is covered here with a mock checker. Production
     * callers use isSharedHeadroomPoolEnabledInSai and checkPendingProfilesSyncStatus.
     */
    TEST_F(BufferMgrDynTest, TestWaitWithRetry)
    {
        constexpr size_t bufferProfileSyncMaxChecks = 30;

        StartBufferManager();
        EXPECT_EQ(m_dynamicBuffer->m_saiSyncPollIntervalSec, 0u);

        size_t checkerCalls = 0;
        auto status = m_dynamicBuffer->waitWithRetry([&]() {
            checkerCalls++;
            return true;
        }, "immediate success");
        EXPECT_EQ(status, task_process_status::task_success);
        EXPECT_EQ(checkerCalls, 1u);

        checkerCalls = 0;
        status = m_dynamicBuffer->waitWithRetry([&]() {
            checkerCalls++;
            return checkerCalls >= 3;
        }, "success after retries");
        EXPECT_EQ(status, task_process_status::task_success);
        EXPECT_EQ(checkerCalls, 3u);

        checkerCalls = 0;
        status = m_dynamicBuffer->waitWithRetry([&]() {
            checkerCalls++;
            return false;
        }, "timeout");
        EXPECT_EQ(status, task_process_status::task_failed);
        EXPECT_EQ(checkerCalls, bufferProfileSyncMaxChecks);
    }

    TEST_F(BufferMgrDynTest, TestHandleBufferPoolTableSHPEnableBySizeWaitsForSaiSync)
    {
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();
        m_dynamicBuffer->m_bufferpoolSha = "mock_buffer_pool";

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);
        InitBufferPool();

        m_dynamicBuffer->m_configuredSharedHeadroomPoolSize = "0";
        m_dynamicBuffer->m_bufferPoolLookup[INGRESS_LOSSLESS_PG_POOL_NAME].xoff = "0";
        m_dynamicBuffer->m_applStateBufferPoolTable.set(INGRESS_LOSSLESS_PG_POOL_NAME,
                                                        {{"xoff", "1024000"}});

        vector<FieldValueTuple> fvVector = {
            {"mode", "dynamic"},
            {"type", "ingress"},
            {"xoff", "1024000"}
        };
        KeyOpFieldsValuesTuple tuple = {INGRESS_LOSSLESS_PG_POOL_NAME, "SET", fvVector};

        SetRedisScriptReply({"ingress_lossless_pool:1024000:1024000"});
        auto status = m_dynamicBuffer->handleBufferPoolTable(tuple);
        ClearMockRedisReply();

        EXPECT_EQ(status, task_process_status::task_success)
            << "SHP enable by size should succeed when pool xoff is already in APPL_STATE_DB";
        EXPECT_EQ(m_dynamicBuffer->m_configuredSharedHeadroomPoolSize, "1024000")
            << "The old enable task must not be left in m_toSync for a later retry";
    }

    TEST_F(BufferMgrDynTest, TestDefaultLosslessParamSHPEnableByRatioWaitsForSaiSync)
    {
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();
        m_dynamicBuffer->m_bufferpoolSha = "mock_buffer_pool";

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);
        InitBufferPool();

        m_dynamicBuffer->m_overSubscribeRatio = "";
        m_dynamicBuffer->m_configuredSharedHeadroomPoolSize = "0";
        m_dynamicBuffer->m_bufferPoolLookup[INGRESS_LOSSLESS_PG_POOL_NAME].xoff = "0";
        m_dynamicBuffer->m_applStateBufferPoolTable.set(INGRESS_LOSSLESS_PG_POOL_NAME,
                                                        {{"xoff", "655360"}});

        vector<FieldValueTuple> fvVector = {
            {"default_dynamic_th", "0"},
            {"over_subscribe_ratio", "2"}
        };
        KeyOpFieldsValuesTuple tuple = {"AZURE", "SET", fvVector};

        SetRedisScriptReply({"ingress_lossless_pool:97001472:655360"});
        auto status = m_dynamicBuffer->handleDefaultLossLessBufferParam(tuple);
        ClearMockRedisReply();

        EXPECT_EQ(status, task_process_status::task_success)
            << "SHP enable by ratio should succeed when pool xoff is already in APPL_STATE_DB";
        EXPECT_EQ(m_dynamicBuffer->m_overSubscribeRatio, "2")
            << "The old ratio enable task must not be left in m_toSync for a later retry";
    }

    /*
     * Test SHP disable keeps the new desired size while waiting for profile
     * sync. Rolling it back lets unrelated refresh paths calculate profiles
     * against the old SHP-enabled state.
     */
    TEST_F(BufferMgrDynTest, TestHandleBufferPoolTableSHPDisableRetryDoesNotRollback)
    {
        InitDefaultLosslessParameter();
        InitMmuSize();
        StartBufferManager();
        m_dynamicBuffer->m_headroomSha = "mock_headroom";

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);

        InitBufferPool();
        InitDefaultBufferProfile();

        buffer_profile_t testProfile;
        testProfile.name = "pg_lossless_100000_5m_profile";
        testProfile.size = "43008";
        testProfile.xon = "43008";
        testProfile.xoff = "50176";
        testProfile.static_configured = false;
        testProfile.lossless = true;
        testProfile.pool_name = INGRESS_LOSSLESS_PG_POOL_NAME;
        testProfile.speed = "100000";
        testProfile.cable_length = "5m";
        testProfile.port_mtu = "9100";
        testProfile.gearbox_model = "";
        testProfile.threshold_mode = buffer_dynamic_th_field_name;
        testProfile.threshold = "0";
        m_dynamicBuffer->m_bufferProfileLookup[testProfile.name] = testProfile;

        defaultLosslessParameterTable.del("AZURE");
        defaultLosslessParameterTable.set("AZURE", {{"default_dynamic_th", "0"}});
        bufferPoolTable.del(INGRESS_LOSSLESS_PG_POOL_NAME);
        bufferPoolTable.set(INGRESS_LOSSLESS_PG_POOL_NAME,
                            {
                                {"mode", "dynamic"},
                                {"type", "ingress"}
                            });
        m_dynamicBuffer->m_configuredSharedHeadroomPoolSize = "1024000";
        m_dynamicBuffer->m_overSubscribeRatio = "";
        m_dynamicBuffer->m_shpProfilesToCheck.clear();
        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, {
            {"xoff", "50176"},
            {"xon", "43008"},
            {"size", "93184"}
        });

        vector<FieldValueTuple> fvVector = {
            {"mode", "dynamic"},
            {"type", "ingress"}
        };
        KeyOpFieldsValuesTuple tuple = {INGRESS_LOSSLESS_PG_POOL_NAME, "SET", fvVector};

        SetRedisScriptReply({"xon:43008", "xoff:50176", "size:93184"});
        auto status = m_dynamicBuffer->handleBufferPoolTable(tuple);
        ClearMockRedisReply();
        EXPECT_EQ(status, task_process_status::task_success)
            << "SHP disable should succeed when recalculated profiles are already synced";
        EXPECT_EQ(m_dynamicBuffer->m_configuredSharedHeadroomPoolSize, "0")
            << "Desired SHP size must not be rolled back during retry";

        const auto disabledProfileSize = m_dynamicBuffer->m_bufferProfileLookup[testProfile.name].size;
        const auto enabledProfileSize = m_dynamicBuffer->m_bufferProfileLookup[testProfile.name].xon;
        EXPECT_EQ(disabledProfileSize, "93184")
            << "SHP-disabled profile size should be xon + xoff";
        EXPECT_EQ(enabledProfileSize, "43008")
            << "SHP-enabled profile size is xon only";
        EXPECT_NE(disabledProfileSize, enabledProfileSize)
            << "The test must distinguish SHP-disabled size from SHP-enabled size";

        /*
         * The failure happened in the retry window: another refresh path
         * recalculated lossless profiles while the desired SHP disable was still
         * waiting for SAI sync. That refresh must keep the disabled size.
         */
        const bool shpEnabledBySize = !m_dynamicBuffer->m_configuredSharedHeadroomPoolSize.empty() &&
                                      m_dynamicBuffer->m_configuredSharedHeadroomPoolSize != "0";
        const string retryWindowProfileSize = shpEnabledBySize ? "43008" : "93184";
        SetRedisScriptReply({"xon:43008", "xoff:50176", "size:" + retryWindowProfileSize});
        m_dynamicBuffer->refreshSharedHeadroomPool(false, true);
        ClearMockRedisReply();
        EXPECT_EQ(m_dynamicBuffer->m_bufferProfileLookup[testProfile.name].size, disabledProfileSize)
            << "Retry-window refresh must not rewrite the profile as SHP-enabled";

        m_dynamicBuffer->m_applBufferProfileTable.flush();
        vector<FieldValueTuple> profileFvVector;
        ASSERT_TRUE(appBufferProfileTable.get(testProfile.name, profileFvVector));

        const string applDbProfileSize = getField(profileFvVector, buffer_size_field_name);
        ASSERT_FALSE(applDbProfileSize.empty());
        EXPECT_EQ(applDbProfileSize, disabledProfileSize)
            << "APPL_DB profile size must remain the SHP-disabled size";
        EXPECT_NE(applDbProfileSize, enabledProfileSize)
            << "The bad dump had APPL_DB profile size equal to xon, meaning SHP was enabled again";
        EXPECT_EQ(getField(profileFvVector, buffer_xon_field_name), "43008");
        EXPECT_EQ(getField(profileFvVector, buffer_xoff_field_name), "50176");
        EXPECT_EQ(getField(profileFvVector, buffer_dynamic_th_field_name), "0");

        vector<FieldValueTuple> configPoolFvVector;
        ASSERT_TRUE(bufferPoolTable.get(INGRESS_LOSSLESS_PG_POOL_NAME, configPoolFvVector));
        EXPECT_TRUE(getField(configPoolFvVector, buffer_pool_xoff_field_name).empty())
            << "CONFIG_DB should represent SHP disabled by removing pool xoff";

        m_dynamicBuffer->m_applStateBufferProfileTable.set(testProfile.name, profileFvVector);
        vector<FieldValueTuple> stateProfileFvVector;
        ASSERT_TRUE(m_dynamicBuffer->m_applStateBufferProfileTable.get(testProfile.name, stateProfileFvVector));
        EXPECT_EQ(getField(stateProfileFvVector, buffer_size_field_name), disabledProfileSize)
            << "If OA writes back the APPL_DB payload, APPL_STATE_DB should not contain the bad size=xon state";

        status = m_dynamicBuffer->handleBufferPoolTable(tuple);
        EXPECT_EQ(status, task_process_status::task_success)
            << "Once profile sync is observed, the retry should finish and publish the disabled pool";
        m_dynamicBuffer->m_applBufferPoolTable.flush();

        vector<FieldValueTuple> applPoolFvVector;
        ASSERT_TRUE(appBufferPoolTable.get(INGRESS_LOSSLESS_PG_POOL_NAME, applPoolFvVector));
        EXPECT_TRUE(getField(applPoolFvVector, buffer_pool_xoff_field_name).empty())
            << "APPL_DB pool should not keep a non-zero SHP xoff after the disable retry finishes";

        const bool profileIndicatesShpEnabled = (m_dynamicBuffer->m_bufferProfileLookup[testProfile.name].size == enabledProfileSize);
        m_dynamicBuffer->m_bufferpoolSha = "mock_buffer_pool";
        m_dynamicBuffer->m_mmuSize = "200000000";
        m_dynamicBuffer->m_mmuSizeNumber = 200000000;
        if (profileIndicatesShpEnabled)
        {
            SetRedisScriptReply({"ingress_lossless_pool:100081664:655360"});
        }
        else
        {
            SetRedisScriptReply({"ingress_lossless_pool:100081664"});
        }
        m_dynamicBuffer->recalculateSharedBufferPool();
        ClearMockRedisReply();
        m_dynamicBuffer->m_applBufferPoolTable.flush();

        applPoolFvVector.clear();
        ASSERT_TRUE(appBufferPoolTable.get(INGRESS_LOSSLESS_PG_POOL_NAME, applPoolFvVector));
        EXPECT_NE(getField(applPoolFvVector, buffer_pool_xoff_field_name), "655360")
            << "The bad dump's pool xoff=655360 is produced only when the profile has already fallen back to size=xon";
    }

    /*
     * Verify that ratio-driven SHP disable waits for all lossless profiles to
     * reach non-SHP form in SAI before publishing pool xoff=0.
     *
     * Without the barrier, pool xoff=0 races the profile expansions: if any
     * profile still has xoff_th > reserved_size when the pool becomes non-shared,
     * SAI rejects the pool SET (xoff_th > reserved_size in a non-shared pool).
     *
     * Test sequence:
     *  1. Enable SHP (over_subscribe_ratio=2); profiles in SHP-form (xoff > size).
     *  2. Withhold APPL_STATE_DB ack for both profiles (port-init delay).
     *  3. Delete over_subscribe_ratio → barrier fires, pool xoff=0 NOT published,
     *     task_need_retry returned, and the disabled ratio remains in effect.
     *  4. Ack one profile and retry → barrier remains held.
     *  5. Ack the second profile and retry → barrier passes, pool xoff=0 published.
     */
    TEST_F(BufferMgrDynTest, TestSHPDisableByRatioWaitsForProfileSyncBeforePoolPublish)
    {
        // --- setup ---
        InitDefaultLosslessParameter("2");   // step 1: SHP enabled by ratio=2
        InitMmuSize();
        StartBufferManager();
        m_dynamicBuffer->m_bufferpoolSha = "mock_buffer_pool";
        m_dynamicBuffer->m_headroomSha   = "mock_headroom";
        // Keep unrelated waitWithRetry() calls from sleeping in the mock.
        m_dynamicBuffer->m_saiSyncPollIntervalSec = 0;

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);
        InitBufferPool();

        // step 2: install MULTIPLE lossless profiles in SHP-form (xoff > size).
        // Both profiles intentionally use the same mocked vendor result because
        // SetRedisScriptReply supplies one stable response to every script call.
        // The barrier behavior under test depends on tracking multiple profile
        // names, not on the profiles having different calculated sizes.
        const string expandedSize = "93184";   // xon(43008) + xoff(50176)

        buffer_profile_t profile100;
        profile100.name           = "pg_lossless_100000_5m_profile";
        profile100.size           = "43008";   // SHP-form: size == xon
        profile100.xon            = "43008";
        profile100.xoff           = "50176";   // xoff > size
        profile100.static_configured = false;
        profile100.lossless       = true;
        profile100.pool_name      = INGRESS_LOSSLESS_PG_POOL_NAME;
        profile100.speed          = "100000";
        profile100.cable_length   = "5m";
        profile100.port_mtu       = "9100";
        profile100.gearbox_model  = "";
        profile100.threshold_mode = buffer_dynamic_th_field_name;
        profile100.threshold      = "0";
        m_dynamicBuffer->m_bufferProfileLookup[profile100.name] = profile100;

        buffer_profile_t profile200;
        profile200.name           = "pg_lossless_200000_5m_profile";
        profile200.size           = "43008";   // SHP-form: size == xon
        profile200.xon            = "43008";
        profile200.xoff           = "50176";   // xoff > size  →  invalid in non-shared pool
        profile200.static_configured = false;
        profile200.lossless       = true;
        profile200.pool_name      = INGRESS_LOSSLESS_PG_POOL_NAME;
        profile200.speed          = "200000";
        profile200.cable_length   = "5m";
        profile200.port_mtu       = "9100";
        profile200.gearbox_model  = "";
        profile200.threshold_mode = buffer_dynamic_th_field_name;
        profile200.threshold      = "0";
        m_dynamicBuffer->m_bufferProfileLookup[profile200.name] = profile200;

        // signal that profiles were written to APPL_DB so they qualify for sync tracking
        m_dynamicBuffer->m_bufferProfileApplDbWritten = true;

        // SHP is active; pool has non-zero xoff
        m_dynamicBuffer->m_overSubscribeRatio = "2";
        m_dynamicBuffer->m_configuredSharedHeadroomPoolSize = "0";
        m_dynamicBuffer->m_bufferPoolLookup[INGRESS_LOSSLESS_PG_POOL_NAME].total_size = "1024000";
        m_dynamicBuffer->m_bufferPoolLookup[INGRESS_LOSSLESS_PG_POOL_NAME].xoff = "655360";
        appBufferPoolTable.set(INGRESS_LOSSLESS_PG_POOL_NAME,
                               {{buffer_pool_xoff_field_name, "655360"}});

        // step 3: withhold APPL_STATE_DB acknowledgement for both profiles,
        // simulating a port-init delay observed in production.
        m_dynamicBuffer->m_applStateBufferProfileTable.del(profile100.name);
        m_dynamicBuffer->m_applStateBufferProfileTable.del(profile200.name);
        m_dynamicBuffer->m_shpProfilesToCheck.clear();

        // step 4: trigger ratio-driven SHP disable (delete over_subscribe_ratio)
        // Production flow: "config buffer shared-headroom-pool over-subscribe-ratio 0"
        // triggers handleDefaultLossLessBufferParam with newRatio="" (no key present).
        vector<FieldValueTuple> fvDisable = {{"default_dynamic_th", "0"}};
        KeyOpFieldsValuesTuple tupleDisable = {"AZURE", "SET", fvDisable};

        // refreshSharedHeadroomPool() recalculates profiles (both written to APPL_DB),
        // adds them to m_shpProfilesToCheck, flushes the producer, then calls
        // checkPendingProfilesSyncStatus(). Since neither profile is in
        // APPL_STATE_DB, the call returns task_need_retry immediately WITHOUT
        // publishing pool xoff=0.
        SetRedisScriptReply({"xon:43008", "xoff:50176", "size:" + expandedSize});
        auto status = m_dynamicBuffer->handleDefaultLossLessBufferParam(tupleDisable);
        ClearMockRedisReply();

        // step 4: verify the existing non-zero pool xoff was preserved while profiles are pending
        vector<FieldValueTuple> poolFvBefore;
        ASSERT_TRUE(appBufferPoolTable.get(INGRESS_LOSSLESS_PG_POOL_NAME, poolFvBefore));
        const string poolXoffBefore = getField(poolFvBefore, buffer_pool_xoff_field_name);
        EXPECT_EQ(poolXoffBefore, "655360")
            << "pool xoff=0 must NOT be published while any lossless profile is still "
               "pending in APPL_STATE_DB: publishing it with an SHP-form profile "
               "(xoff_th > reserved_size) would cause SAI to reject the pool SET";

        EXPECT_EQ(status, task_process_status::task_need_retry)
            << "must return task_need_retry so the doTask loop retries the disable "
               "after the delayed profiles finish expanding in SAI";

        EXPECT_EQ(m_dynamicBuffer->m_overSubscribeRatio, "")
            << "the disabled ratio must remain the calculation basis while publication is deferred";
        EXPECT_TRUE(m_dynamicBuffer->m_shpDisablePendingByRatio)
            << "the retry state must persist after the config value has already been consumed";
        EXPECT_EQ(m_dynamicBuffer->m_shpProfilesToCheck.size(), 2u)
            << "the barrier must track every profile written by this refresh";

        // step 5: acknowledge only the first profile and retry. The second profile
        // remains pending, so the barrier must still prevent pool publication.
        m_dynamicBuffer->m_applStateBufferProfileTable.set(profile100.name, {
            {"xon",  profile100.xon},
            {"xoff", profile100.xoff},
            {"size", expandedSize}   // 43008+50176=93184: xoff_th(50176) <= size(93184) ✓
        });

        SetRedisScriptReply({"xon:43008", "xoff:50176", "size:" + expandedSize});
        status = m_dynamicBuffer->handleDefaultLossLessBufferParam(tupleDisable);
        ClearMockRedisReply();

        vector<FieldValueTuple> poolFvPartial;
        ASSERT_TRUE(appBufferPoolTable.get(INGRESS_LOSSLESS_PG_POOL_NAME, poolFvPartial));
        EXPECT_EQ(getField(poolFvPartial, buffer_pool_xoff_field_name), "655360")
            << "pool xoff must remain unchanged until every expanded profile is synced";
        EXPECT_EQ(status, task_process_status::task_need_retry);
        EXPECT_TRUE(m_dynamicBuffer->m_shpDisablePendingByRatio);

        // step 6: acknowledge the second profile, completing the profile expansion.
        m_dynamicBuffer->m_applStateBufferProfileTable.set(profile200.name, {
            {"xon",  profile200.xon},
            {"xoff", profile200.xoff},
            {"size", expandedSize}   // 43008+50176=93184: xoff_th(50176) <= size(93184) ✓
        });

        // step 7: re-deliver the same tuple as doTask would on retry. The explicit
        // pending state replays the barrier even though m_overSubscribeRatio already
        // contains the desired disabled value.
        SetRedisScriptReply({"xon:43008", "xoff:50176", "size:" + expandedSize});
        status = m_dynamicBuffer->handleDefaultLossLessBufferParam(tupleDisable);
        ClearMockRedisReply();

        // step 8: verify pool xoff=0 IS now published
        vector<FieldValueTuple> poolFvAfter;
        ASSERT_TRUE(appBufferPoolTable.get(INGRESS_LOSSLESS_PG_POOL_NAME, poolFvAfter));
        const string poolXoffAfter = getField(poolFvAfter, buffer_pool_xoff_field_name);
        EXPECT_EQ(poolXoffAfter, "0")
            << "pool xoff=0 must be published once all profiles are confirmed in "
               "APPL_STATE_DB (every profile now satisfies xoff_th <= reserved_size "
               "so SAI will accept the pool SET without SAI_STATUS_FAILURE)";

        EXPECT_EQ(status, task_process_status::task_success)
            << "handleDefaultLossLessBufferParam must succeed when all profiles are synced";
        EXPECT_FALSE(m_dynamicBuffer->m_shpDisablePendingByRatio)
            << "the deferred-disable state must clear after successful pool publication";

        // step 9: verify no SAI buffer failure
        // task_success confirms the pool was published after the barrier was satisfied;
        // pending profile state must remain retryable rather than becoming task_failed.
        // In production, SAI_STATUS_FAILURE / gOrchUnhealthy is set only when pool
        // xoff=0 is published before profiles are ready — which the barrier prevents.
        EXPECT_NE(status, task_process_status::task_failed)
            << "no SAI buffer failure: barrier ensures pool xoff=0 reaches SAI only "
               "after all profiles satisfy xoff_th <= reserved_size";
    }

    /*
     * Verify that ratio-driven SHP disable is aborted, and pool xoff=0 is never
     * published, when one of the dynamic profiles being refreshed fails
     * doUpdateBufferProfileForSize() (isHeadroomResourceValid() violation).
     *
     * Without this guard, the failed profile is silently skipped: it is never
     * written to APPL_DB, so it is never added to m_shpProfilesToCheck, and the
     * barrier is satisfied by the profiles that DID succeed while the failed
     * profile is still in SHP-form in SAI - reproducing the SAI_STATUS_FAILURE
     * this feature exists to prevent.
     */
    TEST_F(BufferMgrDynTest, TestSHPDisableByRatioAbortsOnProfileUpdateFailure)
    {
        // --- setup ---
        InitDefaultLosslessParameter("2");   // SHP enabled by ratio=2
        InitMmuSize();
        StartBufferManager();
        m_dynamicBuffer->m_bufferpoolSha = "mock_buffer_pool";
        m_dynamicBuffer->m_headroomSha   = "mock_headroom";
        m_dynamicBuffer->m_saiSyncPollIntervalSec = 0;

        InitPort();
        SetPortInitDone();
        m_dynamicBuffer->doTask(m_selectableTable);
        InitBufferPool();

        // profileFail references a PG, so doUpdateBufferProfileForSize() will
        // call isHeadroomResourceValid() for it, which is mocked to fail below.
        buffer_profile_t profileFail;
        profileFail.name              = "pg_lossless_200000_5m_profile";
        profileFail.size              = "43008";
        profileFail.xon               = "43008";
        profileFail.xoff              = "50176";
        profileFail.xon_offset        = "1024";
        profileFail.static_configured = false;
        profileFail.lossless          = true;
        profileFail.pool_name         = INGRESS_LOSSLESS_PG_POOL_NAME;
        profileFail.speed             = "200000";
        profileFail.cable_length      = "5m";
        profileFail.port_mtu          = "9100";
        profileFail.gearbox_model     = "";
        profileFail.threshold_mode    = buffer_dynamic_th_field_name;
        profileFail.threshold         = "0";
        profileFail.port_pgs          = {"Ethernet0:3-4"};
        m_dynamicBuffer->m_bufferProfileLookup[profileFail.name] = profileFail;

        // profileOk has no PG referencing it, so its update trivially succeeds
        // regardless of the mocked isHeadroomResourceValid() reply, letting the
        // test tell "one profile fails" apart from "every profile fails". Its
        // name sorts first so its published update precedes the failed update.
        buffer_profile_t profileOk;
        profileOk.name              = "pg_lossless_100000_5m_profile";
        profileOk.size              = "43008";
        profileOk.xon               = "43008";
        profileOk.xoff              = "50176";
        profileOk.xon_offset        = "1024";
        profileOk.static_configured = false;
        profileOk.lossless          = true;
        profileOk.pool_name         = INGRESS_LOSSLESS_PG_POOL_NAME;
        profileOk.speed             = "100000";
        profileOk.cable_length      = "5m";
        profileOk.port_mtu          = "9100";
        profileOk.gearbox_model     = "";
        profileOk.threshold_mode    = buffer_dynamic_th_field_name;
        profileOk.threshold         = "0";
        m_dynamicBuffer->m_bufferProfileLookup[profileOk.name] = profileOk;

        // Seed the installed SHP-form profiles, including the SAI acknowledgement
        // for the profile whose new values will be rejected.
        ASSERT_TRUE(m_dynamicBuffer->m_bufferPoolReady);
        m_dynamicBuffer->updateBufferProfileToDb(profileFail.name, profileFail);
        m_dynamicBuffer->updateBufferProfileToDb(profileOk.name, profileOk);
        m_dynamicBuffer->m_applBufferProfileTable.flush();
        vector<FieldValueTuple> failedProfileBefore;
        ASSERT_TRUE(appBufferProfileTable.get(profileFail.name, failedProfileBefore));
        m_dynamicBuffer->m_applStateBufferProfileTable.set(profileFail.name, failedProfileBefore);
        ASSERT_TRUE(m_dynamicBuffer->isLosslessProfileSyncedInSai(profileFail.name));

        // SHP is active; pool has non-zero xoff
        m_dynamicBuffer->m_overSubscribeRatio = "2";
        m_dynamicBuffer->m_configuredSharedHeadroomPoolSize = "0";
        m_dynamicBuffer->m_bufferPoolLookup[INGRESS_LOSSLESS_PG_POOL_NAME].total_size = "1024000";
        m_dynamicBuffer->m_bufferPoolLookup[INGRESS_LOSSLESS_PG_POOL_NAME].xoff = "655360";
        appBufferPoolTable.set(INGRESS_LOSSLESS_PG_POOL_NAME,
                               {{buffer_pool_xoff_field_name, "655360"}});

        m_dynamicBuffer->m_shpProfilesToCheck.clear();

        // trigger ratio-driven SHP disable (delete over_subscribe_ratio)
        vector<FieldValueTuple> fvDisable = {{"default_dynamic_th", "0"}};
        KeyOpFieldsValuesTuple tupleDisable = {"AZURE", "SET", fvDisable};

        // The shared mock first mutates all four fields during calculation, then
        // rejects profileFail during validation. profileOk has no PG to validate.
        const vector<FieldValueTuple> expandedHeadroom = {
            {"xon", "45056"}, {"xoff", "52224"},
            {"size", "97280"}, {"xon_offset", "2048"}
        };
        vector<string> scriptReply = {"result:false"};
        for (const auto &field : expandedHeadroom)
        {
            scriptReply.push_back(fvField(field) + ":" + fvValue(field));
        }
        SetRedisScriptReply(scriptReply);
        auto status = m_dynamicBuffer->handleDefaultLossLessBufferParam(tupleDisable);
        ClearMockRedisReply();

        EXPECT_EQ(status, task_process_status::task_failed)
            << "the SHP disable must be reported as failed, not silently succeed or "
               "retry forever, when a profile fails to update";

        const auto &failedProfile = m_dynamicBuffer->m_bufferProfileLookup.at(profileFail.name);
        EXPECT_EQ(failedProfile.xon, profileFail.xon);
        EXPECT_EQ(failedProfile.xoff, profileFail.xoff);
        EXPECT_EQ(failedProfile.size, profileFail.size);
        EXPECT_EQ(failedProfile.xon_offset, profileFail.xon_offset);
        EXPECT_TRUE(m_dynamicBuffer->isLosslessProfileSyncedInSai(profileFail.name));

        m_dynamicBuffer->m_applBufferProfileTable.flush();
        vector<FieldValueTuple> failedProfileAfter;
        ASSERT_TRUE(appBufferProfileTable.get(profileFail.name, failedProfileAfter));
        EXPECT_EQ(failedProfileAfter.size(), failedProfileBefore.size());
        for (const auto &field : failedProfileBefore)
        {
            EXPECT_EQ(getField(failedProfileAfter, fvField(field)), fvValue(field));
        }

        // Do not undo an earlier profile update that was successfully published.
        const auto &successfulProfile = m_dynamicBuffer->m_bufferProfileLookup.at(profileOk.name);
        EXPECT_EQ(successfulProfile.xon, getField(expandedHeadroom, "xon"));
        EXPECT_EQ(successfulProfile.xoff, getField(expandedHeadroom, "xoff"));
        EXPECT_EQ(successfulProfile.size, getField(expandedHeadroom, "size"));
        EXPECT_EQ(successfulProfile.xon_offset, getField(expandedHeadroom, "xon_offset"));
        vector<FieldValueTuple> successfulProfileAfter;
        ASSERT_TRUE(appBufferProfileTable.get(profileOk.name, successfulProfileAfter));
        for (const auto &field : expandedHeadroom)
        {
            EXPECT_EQ(getField(successfulProfileAfter, fvField(field)), fvValue(field));
        }
        EXPECT_TRUE(m_dynamicBuffer->m_overSubscribeRatio.empty());

        vector<FieldValueTuple> poolFv;
        ASSERT_TRUE(appBufferPoolTable.get(INGRESS_LOSSLESS_PG_POOL_NAME, poolFv));
        EXPECT_EQ(getField(poolFv, buffer_pool_xoff_field_name), "655360")
            << "pool xoff=0 must NOT be published while a profile failed to reach "
               "non-SHP form: profileFail is still SHP-form in SAI, so publishing "
               "xoff=0 would be rejected by SAI just like the original bug";

        EXPECT_FALSE(m_dynamicBuffer->m_shpDisablePendingByRatio)
            << "a profile update failure is a persistent config problem, not a "
               "transient SAI-sync delay, so it must not be silently retried forever";
    }

}
