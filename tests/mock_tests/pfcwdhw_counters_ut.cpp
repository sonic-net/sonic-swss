#include <array>
#include <chrono>
#include <sstream>
#include <thread>
#include "pfcwdprofile.h"
#include "ut_helper.h"
#include "mock_orchagent_main.h"
#include "mock_orch_test.h"
#include "mock_table.h"
#include "mock_sai_capability_wrap.h"

#define private public
#define protected public
#include "pfcwdhworch.h"
#undef protected
#undef private

#include <gtest/gtest.h>

namespace pfcwdhworch_test
{
    using namespace std;
    using namespace mock_orch_test;

    // What the hooked SAI queue stat get returns; a queue with no entry fails
    map<sai_object_id_t, pair<uint64_t, uint64_t>> _ut_sai_queue_stats;
    uint32_t _ut_sai_queue_stat_reads = 0;

    sai_queue_api_t ut_sai_queue_api;
    sai_queue_api_t *pold_sai_queue_api;

    sai_status_t _ut_stub_sai_get_queue_stats(
        sai_object_id_t queue_id,
        uint32_t number_of_counters,
        const sai_stat_id_t *counter_ids,
        uint64_t *counters)
    {
        _ut_sai_queue_stat_reads++;
        auto it = _ut_sai_queue_stats.find(queue_id);
        if (it == _ut_sai_queue_stats.end())
        {
            return SAI_STATUS_FAILURE;
        }

        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = counter_ids[i] == SAI_QUEUE_STAT_PACKETS ? it->second.first :
                          counter_ids[i] == SAI_QUEUE_STAT_DROPPED_PACKETS ? it->second.second : 0;
        }
        return SAI_STATUS_SUCCESS;
    }

    void _hook_sai_queue_stats()
    {
        ut_sai_queue_api = *sai_queue_api;
        pold_sai_queue_api = sai_queue_api;
        ut_sai_queue_api.get_queue_stats = _ut_stub_sai_get_queue_stats;
        sai_queue_api = &ut_sai_queue_api;
    }

    void _unhook_sai_queue_stats()
    {
        sai_queue_api = pold_sai_queue_api;
        _ut_sai_queue_stats.clear();
        _ut_sai_queue_stat_reads = 0;
    }

        class PfcWdHwCountersTest : public MockOrchTest
        {
        protected:
            shared_ptr<swss::DBConnector> m_counters_db;
            shared_ptr<swss::Table> m_counters_table;
            PfcWdHwOrch *m_pfcwd_hw_orch;

            void SetUp() override
            {
                MockOrchTest::SetUp();
                Table(m_config_db.get(), CFG_PFC_WD_TABLE_NAME).del("GLOBAL");
                _hook_sai_queue_stats();

                // Bring up ports so gPortsOrch can resolve Ethernet0 and its queues/PGs.
                bringUpPorts();

                // Initialize COUNTERS_DB and table
                m_counters_db = make_shared<swss::DBConnector>("COUNTERS_DB", 0);
                m_counters_table = make_shared<swss::Table>(m_counters_db.get(), COUNTERS_TABLE);

                vector<string> pfc_wd_tables = { CFG_PFC_WD_TABLE_NAME };

                static const vector<sai_port_stat_t> portStatIds = {};

                m_pfcwd_hw_orch = new PfcWdHwOrch(
                    m_config_db.get(),
                    pfc_wd_tables,
                    portStatIds);
            }

            void TearDown() override
            {
                delete m_pfcwd_hw_orch;
                Table(m_config_db.get(), CFG_PFC_WD_TABLE_NAME).del("GLOBAL");
                _unhook_sai_queue_stats();
                MockOrchTest::TearDown();
            }

            // Populate APP_PORT_TABLE and run PortsOrch so ports are ready.
            void bringUpPorts()
            {
                swss::Table portTable(m_app_db.get(), APP_PORT_TABLE_NAME);
                auto ports = ut_helper::getInitialSaiPorts();

                for (const auto &it : ports)
                {
                    portTable.set(it.first, it.second);
                }

                portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
                portTable.set("PortInitDone",   { { "lanes", "0" } });

                gPortsOrch->addExistingData(&portTable);
                static_cast<Orch *>(gPortsOrch)->doTask();
                static_cast<Orch *>(gPortsOrch)->doTask();
                ASSERT_TRUE(gPortsOrch->allPortsReady());
            }

            // Helper: Set the hardware counter values SAI returns for a queue
            void setQueueHwCounters(sai_object_id_t queueId, uint64_t txPkt, uint64_t txDropPkt)
            {
                _ut_sai_queue_stats[queueId] = { txPkt, txDropPkt };
            }

            // Helper: Set hardware counter values in COUNTERS_DB for a priority group
            void setPgHwCounters(sai_object_id_t pgId, uint64_t rxPkt, uint64_t rxDropPkt)
            {
                string pgIdStr = sai_serialize_object_id(pgId);
                vector<FieldValueTuple> fvs = {
                    {"SAI_INGRESS_PRIORITY_GROUP_STAT_PACKETS", to_string(rxPkt)},
                    {"SAI_INGRESS_PRIORITY_GROUP_STAT_DROPPED_PACKETS", to_string(rxDropPkt)}
                };
                m_counters_table->set(pgIdStr, fvs);
            }

            // Helper: Get queue statistics from COUNTERS_DB via the orch method
            PfcWdQueueStats getQueueStats(sai_object_id_t queueId)
            {
                string queueIdStr = sai_serialize_object_id(queueId);
                return m_pfcwd_hw_orch->getQueueStats(queueIdStr);
            }

            // Helper: Verify counter values match expectations
            void verifyQueueStats(sai_object_id_t queueId,
                                 uint64_t expectedDetect,
                                 uint64_t expectedRestore,
                                 uint64_t expectedTxPkt,
                                 uint64_t expectedTxDropPkt,
                                 bool expectedOperational)
            {
                auto stats = getQueueStats(queueId);
                EXPECT_EQ(stats.detectCount, expectedDetect) << "detectCount mismatch";
                EXPECT_EQ(stats.restoreCount, expectedRestore) << "restoreCount mismatch";
                EXPECT_EQ(stats.txPkt, expectedTxPkt) << "txPkt mismatch";
                EXPECT_EQ(stats.txDropPkt, expectedTxDropPkt) << "txDropPkt mismatch";
                EXPECT_EQ(stats.operational, expectedOperational) << "operational status mismatch";
            }

            void resetQueueStats(sai_object_id_t queueId)
            {
                string queueIdStr = sai_serialize_object_id(queueId);

                // Delete the stats entry from COUNTERS_DB
                m_counters_table->del(queueIdStr);
                _ut_sai_queue_stats.erase(queueId);

                // Clear baseline so next initQueueCounters starts fresh
                m_pfcwd_hw_orch->m_queueBaselineStats.erase(queueId);
            }

            void setupQueuePortMapping(sai_object_id_t queueId, const Port& port, uint8_t queueIndex)
            {
                PfcWdHwOrch::PortQueueInfo info;
                info.port_id = port.m_port_id;
                info.port_alias = port.m_alias;
                info.queue_index = queueIndex;
                m_pfcwd_hw_orch->m_queueToPortMap[queueId] = info;
            }

            // Helper: Verify baseline counters are stored correctly
            void verifyBaseline(sai_object_id_t queueId,
                               uint64_t expectedTxPkt,
                               uint64_t expectedTxDropPkt)
            {
                ASSERT_NE(m_pfcwd_hw_orch->m_queueBaselineStats.find(queueId),
                         m_pfcwd_hw_orch->m_queueBaselineStats.end())
                    << "Baseline not found for queue";

                auto& baseline = m_pfcwd_hw_orch->m_queueBaselineStats[queueId];
                EXPECT_EQ(baseline.txPkt, expectedTxPkt) << "Baseline txPkt mismatch";
                EXPECT_EQ(baseline.txDropPkt, expectedTxDropPkt) << "Baseline txDropPkt mismatch";
            }
        };

    // ========================================================================
    // Test Cases: initQueueCounters()
    // ========================================================================

    TEST_F(PfcWdHwCountersTest, InitQueueCounters_NewStorm)
    {
        // Get port from existing PortsOrch setup
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        // Other suites leave storm counters on this queue
        resetQueueStats(queueId);

        // Provide the TX counter samples returned by SAI.
        setQueueHwCounters(queueId, 1000, 50);

        // Setup: Add queue to port mapping
        setupQueuePortMapping(queueId, port, queueIndex);

        // Test: Call initQueueCounters (simulates storm detection)
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // Verify: detectCount = 1, restoreCount = 0
        // Verify: operational = false (storm state)
        // Verify: *_LAST counters = 0 (reset on detection)
        // Verify: cumulative counters = 0 (new storm)
        verifyQueueStats(queueId,
                        1,      // detectCount
                        0,      // restoreCount
                        0,      // txPkt
                        0,      // txDropPkt
                        false); // operational

        // Verify: Baseline stored with current HW values
        verifyBaseline(queueId, 1000, 50);
    }

    TEST_F(PfcWdHwCountersTest, InitQueueCounters_SubsequentStorm)
    {
        // Setup: Simulate previous storm that was restored
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        setupQueuePortMapping(queueId, port, queueIndex);

        // Pre-populate COUNTERS_DB with previous storm history
        PfcWdQueueStats prevStats;
        memset(&prevStats, 0, sizeof(prevStats));
        prevStats.detectCount = 1;
        prevStats.restoreCount = 1;
        prevStats.txPkt = 500;
        prevStats.txDropPkt = 25;
        prevStats.rxPkt = 1000;
        prevStats.rxDropPkt = 50;
        prevStats.operational = true;
        m_pfcwd_hw_orch->updateQueueStats(queueIdStr, prevStats);

        // Setup: New HW counter values for second storm
        setQueueHwCounters(queueId, 5000, 200);

        // Test: Call initQueueCounters for second storm
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.detectCount, 2);
        EXPECT_EQ(stats.restoreCount, 1);
        EXPECT_EQ(stats.operational, false);

        // Verify: *_LAST counters reset to 0 for new storm
        EXPECT_EQ(stats.txPktLast, 0);
        EXPECT_EQ(stats.txDropPktLast, 0);
        EXPECT_EQ(stats.rxPktLast, 0);
        EXPECT_EQ(stats.rxDropPktLast, 0);

        // Verify: Cumulative counters from previous storm preserved
        EXPECT_EQ(stats.txPkt, 500);
        EXPECT_EQ(stats.txDropPkt, 25);

        // Verify: New baseline set
        verifyBaseline(queueId, 5000, 200);
    }

    TEST_F(PfcWdHwCountersTest, InitQueueCounters_WarmRebootOngoingStorm)
    {
        // Test scenario: Storm was ongoing during warm reboot
        // detectCount > restoreCount, so we don't increment detectCount again
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        setupQueuePortMapping(queueId, port, queueIndex);

        // Pre-populate: Storm detected before warm reboot
        PfcWdQueueStats prevStats;
        memset(&prevStats, 0, sizeof(prevStats));
        prevStats.detectCount = 1;
        prevStats.restoreCount = 0;  // Storm still ongoing
        prevStats.operational = false;
        m_pfcwd_hw_orch->updateQueueStats(queueIdStr, prevStats);

        // Setup: HW counters
        setQueueHwCounters(queueId, 3000, 100);

        // Test: Call initQueueCounters (warm reboot recovery)
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // Verify: detectCount NOT incremented (still 1)
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.detectCount, 1) << "detectCount should not increment on warm reboot recovery";
        EXPECT_EQ(stats.restoreCount, 0);
        EXPECT_EQ(stats.operational, false);

        // Verify: Baseline re-established for continued monitoring
        verifyBaseline(queueId, 3000, 100);
    }

    // ========================================================================
    // Test Cases: updateQueueCounters() - Periodic Updates
    // ========================================================================

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_PeriodicFirstUpdate)
    {
        // Test first periodic update during an ongoing storm
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Setup: Initialize counters (storm detected)
        setQueueHwCounters(queueId, 1000, 50);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // Setup: Update HW counters (traffic during storm)
        setQueueHwCounters(queueId, 1500, 75);

        // Test: Call updateQueueCounters with periodic=true
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Verify: Deltas accumulated
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.txPkt, 500) << "txPkt should be delta: 1500 - 1000";
        EXPECT_EQ(stats.txDropPkt, 25) << "txDropPkt should be delta: 75 - 50";

        // Verify: *_LAST counters also updated
        EXPECT_EQ(stats.txPktLast, 500);
        EXPECT_EQ(stats.txDropPktLast, 25);

        // Verify: Still in storm state
        EXPECT_EQ(stats.operational, false);
        EXPECT_EQ(stats.detectCount, 1);
        EXPECT_EQ(stats.restoreCount, 0) << "restoreCount should not change on periodic update";

        // Verify: Baseline updated to current HW values
        verifyBaseline(queueId, 1500, 75);
    }

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_PeriodicMultipleUpdates)
    {
        // Test multiple periodic updates accumulate correctly
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Setup: Initialize counters
        setQueueHwCounters(queueId, 1000, 50);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // First periodic update
        setQueueHwCounters(queueId, 1500, 75);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Second periodic update
        setQueueHwCounters(queueId, 2200, 110);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Third periodic update
        setQueueHwCounters(queueId, 3000, 150);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Verify: Cumulative counters = sum of all deltas
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.txPkt, 2000) << "Should be total: (1500-1000) + (2200-1500) + (3000-2200)";
        EXPECT_EQ(stats.txDropPkt, 100) << "Should be total: (75-50) + (110-75) + (150-110)";

        // Verify: *_LAST counters also accumulate
        EXPECT_EQ(stats.txPktLast, 2000);
        EXPECT_EQ(stats.txDropPktLast, 100);

        // Verify: Final baseline is latest HW value
        verifyBaseline(queueId, 3000, 150);
    }

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_PeriodicNoTraffic)
    {
        // Test periodic update when no new traffic (HW counters unchanged)
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Setup: Initialize counters
        setQueueHwCounters(queueId, 1000, 50);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Verify: All delta counters remain 0
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.txPkt, 0);
        EXPECT_EQ(stats.txDropPkt, 0);
        EXPECT_EQ(stats.rxPkt, 0);
        EXPECT_EQ(stats.rxDropPkt, 0);
        EXPECT_EQ(stats.operational, false);
    }

    // ========================================================================
    // Test Cases: updateQueueCounters() - Restoration
    // ========================================================================

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_Restoration)
    {
        // Test storm restoration (periodic=false)
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Setup: Storm detected and some traffic during storm
        setQueueHwCounters(queueId, 1000, 50);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // Periodic update during storm
        setQueueHwCounters(queueId, 2000, 100);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Test: Restoration (periodic=false)
        setQueueHwCounters(queueId, 3000, 150);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, false);

        // Verify: restoreCount incremented
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.restoreCount, 1);
        EXPECT_EQ(stats.detectCount, 1);

        // Verify: operational = true (restored)
        EXPECT_EQ(stats.operational, true);

        // Verify: Deltas still calculated and accumulated
        EXPECT_EQ(stats.txPkt, 2000) << "Total: (2000-1000) + (3000-2000)";
        EXPECT_EQ(stats.txDropPkt, 100) << "Total: (100-50) + (150-100)";
    }

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_RestorationAfterMultiplePeriodic)
    {
        // Test restoration after multiple periodic updates
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Init
        setQueueHwCounters(queueId, 1000, 50);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // Multiple periodic updates
        for (int i = 1; i <= 5; i++)
        {
            setQueueHwCounters(queueId, 1000 + (i * 500), 50 + (i * 25));
            m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);
        }

        // Final restoration
        setQueueHwCounters(queueId, 5000, 250);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, false);

        // Verify restoration
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.restoreCount, 1);
        EXPECT_EQ(stats.operational, true);
        EXPECT_EQ(stats.txPkt, 4000) << "Total accumulated: 5000 - 1000";
        EXPECT_EQ(stats.txDropPkt, 200) << "Total accumulated: 250 - 50";
    }

    // ========================================================================
    // Test Cases: updateQueueCounters() - No Baseline (Pre-Storm Poll)
    // ========================================================================

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_NoBaselineSeedsWithoutDeltas)
    {
        // Test a queue polled before its first storm: no baseline exists yet.
        // updateQueueCounters must still apply restoreCount/operational and seed
        // the baseline, but must not apply any deltas.
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Deliberately do NOT call initQueueCounters(): no baseline must exist.
        // resetQueueStats() already erased any leftover baseline, but make the
        // precondition explicit since it is the whole point of this test.
        m_pfcwd_hw_orch->m_queueBaselineStats.erase(queueId);

        // Setup: Non-zero HW counters
        setQueueHwCounters(queueId, 1000, 50);

        // Test: Call updateQueueCounters with no baseline present (periodic=false)
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, false);

        // Verify: restoreCount incremented and operational restored, but no
        // deltas applied since there was no baseline to diff against.
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.restoreCount, 1);
        EXPECT_EQ(stats.detectCount, 0);
        EXPECT_EQ(stats.operational, true);
        EXPECT_EQ(stats.txPkt, 0);
        EXPECT_EQ(stats.txDropPkt, 0);
        EXPECT_EQ(stats.rxPkt, 0);
        EXPECT_EQ(stats.rxDropPkt, 0);
        EXPECT_EQ(stats.txPktLast, 0);
        EXPECT_EQ(stats.txDropPktLast, 0);
        EXPECT_EQ(stats.rxPktLast, 0);
        EXPECT_EQ(stats.rxDropPktLast, 0);

        // Verify: the baseline holds the current HW sample
        verifyBaseline(queueId, 1000, 50);
    }

    // ========================================================================
    // Test Cases: Counter Underflow Protection
    // ========================================================================

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_CounterResetTxPkt)
    {
        // Test underflow protection when txPkt counter resets/wraps
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Setup: Initialize with high counter values
        setQueueHwCounters(queueId, 5000, 250);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // Test: HW counter reset/wrapped (txPkt < baseline)
        setQueueHwCounters(queueId, 100, 260);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Verify: txPkt counts from the reset rather than wrapping
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.txPkt, 100) << "txPkt should count from the reset";

        // Verify: Other counters that didn't wrap still update
        EXPECT_EQ(stats.txDropPkt, 10) << "txDropPkt should still update: 260 - 250";
    }

    TEST_F(PfcWdHwCountersTest, UpdateQueueCounters_AllCountersReset)
    {
        // Test when all HW counters reset (complete reset scenario)
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);

        // Setup: Initialize with high values
        setQueueHwCounters(queueId, 5000, 250);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // Test: All counters reset to 0
        setQueueHwCounters(queueId, 0, 0);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        // Verify: a reset to zero leaves nothing to count
        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.txPkt, 0);
        EXPECT_EQ(stats.txDropPkt, 0);
        EXPECT_EQ(stats.rxPkt, 0);
        EXPECT_EQ(stats.rxDropPkt, 0);
    }

    // ========================================================================
    // Test Cases: readHwCounters()
    // ========================================================================

    TEST_F(PfcWdHwCountersTest, ReadHwCounters_Success)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];

        setQueueHwCounters(queueId, 1000, 50);

        PfcWdHwStats hwStats;
        EXPECT_TRUE(m_pfcwd_hw_orch->readHwCounters(queueId, hwStats));

        EXPECT_EQ(hwStats.txPkt, 1000);
        EXPECT_EQ(hwStats.txDropPkt, 50);
    }

    // The hardware watchdog acts only on the egress queue, so RX is never read
    // and a missing priority group entry does not affect the sample.
    TEST_F(PfcWdHwCountersTest, ReadHwCounters_LeavesRxZero)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];

        setQueueHwCounters(queueId, 1000, 50);
        setPgHwCounters(port.m_priority_group_ids[queueIndex], 2000, 100);

        PfcWdHwStats hwStats;
        EXPECT_TRUE(m_pfcwd_hw_orch->readHwCounters(queueId, hwStats));

        EXPECT_EQ(hwStats.rxPkt, 0);
        EXPECT_EQ(hwStats.rxDropPkt, 0);
    }

    TEST_F(PfcWdHwCountersTest, ReadHwCounters_SaiReadFailureIsUnreadable)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];

        _ut_sai_queue_stats.erase(queueId);

        PfcWdHwStats hwStats;
        EXPECT_FALSE(m_pfcwd_hw_orch->readHwCounters(queueId, hwStats));

        EXPECT_EQ(hwStats.txPkt, 0);
        EXPECT_EQ(hwStats.txDropPkt, 0);
    }

    // The queue is read from SAI, so a stale copy another counter group left in
    // COUNTERS_DB is not a source.
    TEST_F(PfcWdHwCountersTest, ReadHwCounters_IgnoresCountersDbCopy)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];

        setQueueHwCounters(queueId, 1000, 50);
        m_counters_table->set(sai_serialize_object_id(queueId), {
            { "SAI_QUEUE_STAT_PACKETS", "7" },
            { "SAI_QUEUE_STAT_DROPPED_PACKETS", "3" } });

        PfcWdHwStats hwStats;
        ASSERT_TRUE(m_pfcwd_hw_orch->readHwCounters(queueId, hwStats));

        EXPECT_EQ(hwStats.txPkt, 1000);
        EXPECT_EQ(hwStats.txDropPkt, 50);
    }

    // Only the queues in storm are read; nothing else touches SAI.
    TEST_F(PfcWdHwCountersTest, PeriodicTimer_ReadsOnlyStormedQueues)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t stormed = port.m_queue_ids[3];
        sai_object_id_t idle = port.m_queue_ids[4];

        resetQueueStats(stormed);
        resetQueueStats(idle);
        setupQueuePortMapping(stormed, port, 3);
        setupQueuePortMapping(idle, port, 4);
        setQueueHwCounters(stormed, 1000, 50);
        setQueueHwCounters(idle, 2000, 0);
        m_pfcwd_hw_orch->m_stormedQueues.insert(stormed);

        _ut_sai_queue_stat_reads = 0;
        swss::SelectableTimer timer(timespec { .tv_sec = 1, .tv_nsec = 0 });
        m_pfcwd_hw_orch->doTask(timer);

        EXPECT_EQ(_ut_sai_queue_stat_reads, 1u);

        m_pfcwd_hw_orch->m_stormedQueues.erase(stormed);
    }

    // ========================================================================
    // Test Cases: getQueueStats() and updateQueueStats()
    // ========================================================================

    TEST_F(PfcWdHwCountersTest, GetQueueStats_NonExistent)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t queueId = port.m_queue_ids[7];

        resetQueueStats(queueId);
        auto stats = getQueueStats(queueId);

        // Verify: All fields are zero, but operational defaults to true (implementation behavior)
        EXPECT_EQ(stats.detectCount, 0);
        EXPECT_EQ(stats.restoreCount, 0);
        EXPECT_EQ(stats.txPkt, 0);
        EXPECT_EQ(stats.txDropPkt, 0);
        EXPECT_EQ(stats.rxPkt, 0);
        EXPECT_EQ(stats.rxDropPkt, 0);
        EXPECT_EQ(stats.txPktLast, 0);
        EXPECT_EQ(stats.txDropPktLast, 0);
        EXPECT_EQ(stats.rxPktLast, 0);
        EXPECT_EQ(stats.rxDropPktLast, 0);
        EXPECT_EQ(stats.operational, true);  // getQueueStats() defaults to true when entry missing
    }

    TEST_F(PfcWdHwCountersTest, UpdateAndGetQueueStats)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t queueId = port.m_queue_ids[3];
        string queueIdStr = sai_serialize_object_id(queueId);

        // Create and populate stats
        PfcWdQueueStats expectedStats;
        memset(&expectedStats, 0, sizeof(expectedStats));
        expectedStats.detectCount = 5;
        expectedStats.restoreCount = 3;
        expectedStats.txPkt = 12345;
        expectedStats.txDropPkt = 678;
        expectedStats.rxPkt = 98765;
        expectedStats.rxDropPkt = 432;
        expectedStats.txPktLast = 1000;
        expectedStats.txDropPktLast = 50;
        expectedStats.rxPktLast = 2000;
        expectedStats.rxDropPktLast = 100;
        expectedStats.operational = true;

        // Test: Update stats
        m_pfcwd_hw_orch->updateQueueStats(queueIdStr, expectedStats);

        // Test: Read stats back
        auto actualStats = getQueueStats(queueId);

        // Verify: All fields match
        EXPECT_EQ(actualStats.detectCount, expectedStats.detectCount);
        EXPECT_EQ(actualStats.restoreCount, expectedStats.restoreCount);
        EXPECT_EQ(actualStats.txPkt, expectedStats.txPkt);
        EXPECT_EQ(actualStats.txDropPkt, expectedStats.txDropPkt);
        EXPECT_EQ(actualStats.rxPkt, expectedStats.rxPkt);
        EXPECT_EQ(actualStats.rxDropPkt, expectedStats.rxDropPkt);
        EXPECT_EQ(actualStats.txPktLast, expectedStats.txPktLast);
        EXPECT_EQ(actualStats.txDropPktLast, expectedStats.txDropPktLast);
        EXPECT_EQ(actualStats.rxPktLast, expectedStats.rxPktLast);
        EXPECT_EQ(actualStats.rxDropPktLast, expectedStats.rxDropPktLast);
        EXPECT_EQ(actualStats.operational, expectedStats.operational);
    }

    // Reconfiguring the watchdog must not erase accumulated packet counters. It
    // is a stop-then-start, and zeroing here would look like a counter wrap to a
    // delta-based collector. sonic-clear pfcwd counters is how they are cleared.
    TEST_F(PfcWdHwCountersTest, InitializeQueueStats_PreservesPacketCounters)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        const uint8_t tc = 3;
        sai_object_id_t queueId = port.m_queue_ids[tc];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);

        PfcWdQueueStats seeded;
        memset(&seeded, 0, sizeof(seeded));
        seeded.detectCount = 2;
        seeded.restoreCount = 2;
        seeded.txPkt = 1234;
        seeded.txDropPkt = 111;
        seeded.rxPkt = 5678;
        seeded.rxDropPkt = 222;
        seeded.txPktLast = 333;
        seeded.txDropPktLast = 444;
        seeded.rxPktLast = 555;
        seeded.rxDropPktLast = 666;
        seeded.operational = false;
        m_pfcwd_hw_orch->updateQueueStats(queueIdStr, seeded);

        set<uint8_t> losslessTc = { tc };
        m_pfcwd_hw_orch->initializeQueueStats(port, losslessTc);

        auto stats = m_pfcwd_hw_orch->getQueueStats(queueIdStr);
        EXPECT_EQ(stats.detectCount, 2u);
        EXPECT_EQ(stats.restoreCount, 2u);
        EXPECT_EQ(stats.txPkt, 1234u);         // preserved
        EXPECT_EQ(stats.txDropPkt, 111u);      // preserved
        EXPECT_EQ(stats.rxPkt, 5678u);         // preserved
        EXPECT_EQ(stats.rxDropPkt, 222u);      // preserved
        EXPECT_EQ(stats.txPktLast, 333u);      // preserved
        EXPECT_EQ(stats.txDropPktLast, 444u);  // preserved
        EXPECT_EQ(stats.rxPktLast, 555u);      // preserved
        EXPECT_EQ(stats.rxDropPktLast, 666u);  // preserved
        EXPECT_TRUE(stats.operational);        // reset to operational
    }

    // A storm that was open when the watchdog went down has lost its RECOVERED,
    // so initialization closes it. Left open, the next storm's detect would be
    // swallowed by the resume guard in beginStormCounters.
    TEST_F(PfcWdHwCountersTest, InitializeQueueStats_ClosesStormLeftOpenAcrossRestart)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        const uint8_t tc = 3;
        sai_object_id_t queueId = port.m_queue_ids[tc];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, tc);

        PfcWdQueueStats persisted;
        memset(&persisted, 0, sizeof(persisted));
        persisted.detectCount = 3;
        persisted.restoreCount = 2;   // last storm never restored
        persisted.txPkt = 1234;
        persisted.operational = false;
        m_pfcwd_hw_orch->updateQueueStats(queueIdStr, persisted);

        m_pfcwd_hw_orch->initializeQueueStats(port, { tc });

        auto stats = m_pfcwd_hw_orch->getQueueStats(queueIdStr);
        EXPECT_EQ(stats.detectCount, 3u);
        EXPECT_EQ(stats.restoreCount, 3u);     // closed
        EXPECT_EQ(stats.txPkt, 1234u);         // accumulation preserved
        EXPECT_TRUE(stats.operational);

        // The next storm is a distinct one again: it bumps the detect count
        // and starts a fresh _LAST window.
        setQueueHwCounters(queueId, 5000, 250);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        stats = m_pfcwd_hw_orch->getQueueStats(queueIdStr);
        EXPECT_EQ(stats.detectCount, 4u);
        EXPECT_EQ(stats.restoreCount, 3u);
        EXPECT_FALSE(stats.operational);
    }

    // ========================================================================
    // Test Cases: queue counter state teardown
    // ========================================================================

    // A queue the watchdog no longer watches must stop reporting a status, while
    // the counters it accumulated stay for show pfcwd stats.
    TEST_F(PfcWdHwCountersTest, ClearQueueCounterState_RemovesStatusKeepsCounters)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);
        setQueueHwCounters(queueId, 1000, 50);

        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, false);

        string status;
        ASSERT_TRUE(m_counters_table->hget(queueIdStr, PFC_WD_QUEUE_STATUS, status));

        m_pfcwd_hw_orch->clearQueueCounterState(queueId);

        EXPECT_FALSE(m_counters_table->hget(queueIdStr, PFC_WD_QUEUE_STATUS, status));

        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.detectCount, 1u);
        EXPECT_EQ(stats.restoreCount, 1u);
    }

    // A queue torn down while stormed is restored by the teardown. Otherwise the
    // storm stays open and the next one is counted as a continuation of it.
    TEST_F(PfcWdHwCountersTest, ClearQueueCounterState_ClosesStormInProgress)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);
        setQueueHwCounters(queueId, 1000, 50);

        m_pfcwd_hw_orch->m_stormedQueues.insert(queueId);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);
        ASSERT_EQ(getQueueStats(queueId).detectCount, 1u);
        ASSERT_EQ(getQueueStats(queueId).restoreCount, 0u);

        m_pfcwd_hw_orch->clearQueueCounterState(queueId);
        EXPECT_EQ(getQueueStats(queueId).restoreCount, 1u);

        // The next storm is its own, not a continuation of the one torn down.
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);
        EXPECT_EQ(getQueueStats(queueId).detectCount, 2u);
    }

    // A failed SAI read at detection leaves the queue without a baseline.
    // The next sample must not charge the queue's lifetime traffic to this storm.
    TEST_F(PfcWdHwCountersTest, InitQueueCounters_FirstSaiReadFails)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);
        sai_object_id_t pgId = port.m_priority_group_ids[queueIndex];

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);
        m_counters_table->del(queueIdStr);
        m_counters_table->del(sai_serialize_object_id(pgId));

        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);

        // The storm is recorded, but nothing readable became a baseline.
        EXPECT_EQ(getQueueStats(queueId).detectCount, 1u);
        EXPECT_FALSE(getQueueStats(queueId).operational);
        EXPECT_EQ(m_pfcwd_hw_orch->m_queueBaselineStats.count(queueId), 0u);

        // The counters become readable. They seed the baseline instead of
        // being charged to the storm.
        setQueueHwCounters(queueId, 5000, 250);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        auto seeded = getQueueStats(queueId);
        EXPECT_EQ(seeded.txPkt, 0u);
        EXPECT_EQ(seeded.txDropPkt, 0u);
        EXPECT_EQ(seeded.rxPkt, 0u);
        EXPECT_EQ(seeded.rxDropPkt, 0u);

        // From there the storm counts normally.
        setQueueHwCounters(queueId, 5100, 255);
        m_pfcwd_hw_orch->updateQueueCounters(queueIdStr, queueId, true);

        auto counted = getQueueStats(queueId);
        EXPECT_EQ(counted.txPkt, 100u);
        EXPECT_EQ(counted.txDropPkt, 5u);
    }

    // Poll every stormed queue, including a queue whose initial SAI read failed.
    TEST_F(PfcWdHwCountersTest, PeriodicPass_ReachesAStormWithNoBaseline)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        uint8_t queueIndex = 3;
        sai_object_id_t queueId = port.m_queue_ids[queueIndex];
        string queueIdStr = sai_serialize_object_id(queueId);
        sai_object_id_t pgId = port.m_priority_group_ids[queueIndex];

        resetQueueStats(queueId);
        setupQueuePortMapping(queueId, port, queueIndex);
        m_counters_table->del(queueIdStr);
        m_counters_table->del(sai_serialize_object_id(pgId));

        m_pfcwd_hw_orch->m_stormedQueues.insert(queueId);
        m_pfcwd_hw_orch->initQueueCounters(queueIdStr, queueId);
        ASSERT_EQ(m_pfcwd_hw_orch->m_queueBaselineStats.count(queueId), 0u);

        // The counters become readable. The timer must still visit this queue.
        setQueueHwCounters(queueId, 5000, 250);

        swss::SelectableTimer countersTimer(timespec { .tv_sec = 1, .tv_nsec = 0 });
        m_pfcwd_hw_orch->doTask(countersTimer);

        EXPECT_EQ(m_pfcwd_hw_orch->m_queueBaselineStats.count(queueId), 1u);
        EXPECT_EQ(getQueueStats(queueId).txPkt, 0u);

        // From there the storm accumulates normally.
        setQueueHwCounters(queueId, 5100, 255);
        m_pfcwd_hw_orch->doTask(countersTimer);

        auto stats = getQueueStats(queueId);
        EXPECT_EQ(stats.txPkt, 100u);
        EXPECT_EQ(stats.txDropPkt, 5u);
    }

    // Optional restoration time

    // Timer the stubbed SAI reports when none was written
    const uint32_t PLATFORM_DLR_MS = 100;

    sai_port_api_t restoration_sai_port_api;
    sai_port_api_t *restoration_old_sai_port_api;
    sai_queue_api_t restoration_sai_queue_api;
    sai_queue_api_t *restoration_old_sai_queue_api;
    sai_switch_api_t restoration_sai_switch_api;
    sai_switch_api_t *restoration_old_sai_switch_api;

    bool dlr_written;
    uint32_t programmed_dlr_ms;

    sai_status_t _restoration_set_port_attribute(sai_object_id_t port_id, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL || attr->id == SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL)
        {
            // Teardown clears the intervals with an empty list; only count programming
            if (attr->id == SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL && attr->value.maplist.count > 0)
            {
                dlr_written = true;
                programmed_dlr_ms = attr->value.maplist.list[0].value;
            }
            return SAI_STATUS_SUCCESS;
        }
        return restoration_old_sai_port_api->set_port_attribute(port_id, attr);
    }

    sai_status_t _restoration_get_port_attribute(sai_object_id_t port_id, uint32_t attr_count, sai_attribute_t *attr_list)
    {
        if (attr_count == 1 &&
            (attr_list[0].id == SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL || attr_list[0].id == SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL))
        {
            uint32_t value = attr_list[0].id == SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL ? programmed_dlr_ms : 400;
            for (uint32_t i = 0; i < attr_list[0].value.maplist.count; i++)
            {
                attr_list[0].value.maplist.list[i].value = value;
            }
            return SAI_STATUS_SUCCESS;
        }
        return restoration_old_sai_port_api->get_port_attribute(port_id, attr_count, attr_list);
    }

    sai_status_t _restoration_set_queue_attribute(sai_object_id_t queue_id, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_QUEUE_ATTR_ENABLE_PFC_DLDR)
        {
            return SAI_STATUS_SUCCESS;
        }
        return restoration_old_sai_queue_api->set_queue_attribute(queue_id, attr);
    }

    sai_status_t _restoration_set_switch_attribute(sai_object_id_t switch_id, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION)
        {
            return SAI_STATUS_SUCCESS;
        }
        return restoration_old_sai_switch_api->set_switch_attribute(switch_id, attr);
    }

    class PfcWdHwRestorationTest : public PfcWdHwCountersTest
    {
    protected:
        shared_ptr<swss::DBConnector> m_state_db;

        void SetUp() override
        {
            PfcWdHwCountersTest::SetUp();

            // PFC watchdog on TC3 and TC4 of Ethernet0
            Port port;
            ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
            ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, (1 << 3) | (1 << 4)));

            restoration_sai_port_api = *sai_port_api;
            restoration_old_sai_port_api = sai_port_api;
            restoration_sai_port_api.set_port_attribute = _restoration_set_port_attribute;
            restoration_sai_port_api.get_port_attribute = _restoration_get_port_attribute;
            sai_port_api = &restoration_sai_port_api;

            restoration_sai_queue_api = *sai_queue_api;
            restoration_old_sai_queue_api = sai_queue_api;
            restoration_sai_queue_api.set_queue_attribute = _restoration_set_queue_attribute;
            sai_queue_api = &restoration_sai_queue_api;

            restoration_sai_switch_api = *sai_switch_api;
            restoration_old_sai_switch_api = sai_switch_api;
            restoration_sai_switch_api.set_switch_attribute = _restoration_set_switch_attribute;
            sai_switch_api = &restoration_sai_switch_api;

            m_state_db = make_shared<swss::DBConnector>("STATE_DB", 0);
            dlr_written = false;
            programmed_dlr_ms = PLATFORM_DLR_MS;
        }

        void TearDown() override
        {
            sai_port_api = restoration_old_sai_port_api;
            sai_queue_api = restoration_old_sai_queue_api;
            sai_switch_api = restoration_old_sai_switch_api;
            PfcWdHwCountersTest::TearDown();
        }

        bool hwState(const string &field, string *value)
        {
            swss::Table hwState(m_state_db.get(), STATE_PFC_WD_HW_STATE_TABLE_NAME);
            return hwState.hget("Ethernet0", field, *value);
        }
    };

    TEST_F(PfcWdHwRestorationTest, StartsWithoutRestorationTime)
    {
        auto status = m_pfcwd_hw_orch->createEntry("Ethernet0", {
            { PFC_WD_ACTION, "drop" },
            { PFC_WD_DETECTION_TIME, "400" },
        });

        ASSERT_EQ(status, task_process_status::task_success);
        EXPECT_FALSE(dlr_written);

        string value;
        ASSERT_TRUE(hwState("status", &value));
        EXPECT_EQ(value, "configured");
        ASSERT_TRUE(hwState("hw_restoration_time", &value));
        EXPECT_EQ(value, to_string(PLATFORM_DLR_MS));
        EXPECT_FALSE(hwState("configured_restoration_time", &value));
    }

    TEST_F(PfcWdHwRestorationTest, ProgramsConfiguredRestorationTime)
    {
        auto status = m_pfcwd_hw_orch->createEntry("Ethernet0", {
            { PFC_WD_ACTION, "drop" },
            { PFC_WD_DETECTION_TIME, "400" },
            { PFC_WD_RESTORATION_TIME, "600" },
        });

        ASSERT_EQ(status, task_process_status::task_success);
        EXPECT_TRUE(dlr_written);
        EXPECT_EQ(programmed_dlr_ms, 600u);

        string value;
        ASSERT_TRUE(hwState("configured_restoration_time", &value));
        EXPECT_EQ(value, "600");
        ASSERT_TRUE(hwState("hw_restoration_time", &value));
        EXPECT_EQ(value, "600");
    }

    TEST_F(PfcWdHwRestorationTest, RangeCheckSkipsMissingRestorationTime)
    {
        m_pfcwd_hw_orch->m_timerRangesValid = true;
        m_pfcwd_hw_orch->m_detectionTimeMin = 100;
        m_pfcwd_hw_orch->m_detectionTimeMax = 1500;
        m_pfcwd_hw_orch->m_restorationTimeMin = 100;
        m_pfcwd_hw_orch->m_restorationTimeMax = 1000;

        EXPECT_EQ(m_pfcwd_hw_orch->createEntry("Ethernet0", {
            { PFC_WD_ACTION, "drop" },
            { PFC_WD_DETECTION_TIME, "400" },
            { PFC_WD_RESTORATION_TIME, "1200" },
        }), task_process_status::task_invalid_entry);

        EXPECT_EQ(m_pfcwd_hw_orch->createEntry("Ethernet0", {
            { PFC_WD_ACTION, "drop" },
            { PFC_WD_DETECTION_TIME, "400" },
        }), task_process_status::task_success);
        EXPECT_FALSE(dlr_written);
    }
    TEST(PfcWdProfileTest, GlobalCapabilityRequiresEachSetAttribute)
    {
        int queries = 0;
        int failAt = -1;
        sai_status_t result = SAI_STATUS_SUCCESS;
        sai_cap_ut::AttrCapabilityOverrideGuard guard([&](sai_object_type_t, sai_attr_id_t,
                                                         sai_attr_capability_t* cap, sai_status_t* status) {
            const bool supported = queries++ != failAt;
            cap->set_implemented = supported;
            *status = supported ? SAI_STATUS_SUCCESS : result;
            return true;
        });
        ASSERT_TRUE(PfcWdHwOrch::supportsGlobalRecovery());
        ASSERT_EQ(5, queries);
        for (failAt = 0; failAt < 5; ++failAt)
        {
            for (auto outcome : std::initializer_list<sai_status_t>{SAI_STATUS_SUCCESS, SAI_STATUS_FAILURE})
            {
                queries = 0;
                result = outcome;
                EXPECT_FALSE(PfcWdHwOrch::supportsGlobalRecovery());
                EXPECT_EQ(failAt + 1, queries);
            }
        }
    }

    TEST(PfcWdProfileTest, KeyIsExplicitAndIndependentOfModelName)
    {
        std::istringstream enabled("# ignored\n SONIC_PFC_WD_FW_OFFLOAD = 1 \r\n");
        EXPECT_TRUE(pfcWdGlobalProfile(enabled));
        for (const auto& text : {"", "SONIC_PFC_WD_FW_OFFLOAD=0", "SONIC_PFC_WD_FW_OFFLOAD=yes",
                                 "SAI_INIT_CONFIG_FILE=sai_sn6600.xml"})
        {
            std::istringstream disabled(text);
            EXPECT_FALSE(pfcWdGlobalProfile(disabled));
        }
        EXPECT_FALSE(pfcWdGlobalProfileFile("/nonexistent/pfcwd-profile"));
    }

    TEST_F(PfcWdHwCountersTest, GlobalUnconfiguredPortDoesNotArmQueues)
    {
        m_pfcwd_hw_orch->m_globalMode = true;
        EXPECT_EQ(m_pfcwd_hw_orch->createEntry("Ethernet0", {{"action", "alert"}}),
                  task_process_status::task_success);
        EXPECT_EQ(m_pfcwd_hw_orch->m_globalPorts.count("Ethernet0"), 1u);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_queueToPortMap.empty());
        EXPECT_TRUE(m_pfcwd_hw_orch->m_pfcwd_ports.empty());
        EXPECT_EQ(m_pfcwd_hw_orch->deleteEntry("Ethernet0"), task_process_status::task_success);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_globalPorts.empty());
    }

    TEST_F(PfcWdHwCountersTest, InvalidGlobalRetainsLastValues)
    {
        m_pfcwd_hw_orch->m_globalMode = true;
        m_pfcwd_hw_orch->m_globalConfig.enabled = true;
        m_pfcwd_hw_orch->m_globalConfig.detection = 200;
        m_pfcwd_hw_orch->m_globalConfig.restoration = 400;
        for (const vector<FieldValueTuple>& values : {
                vector<FieldValueTuple>{{"detection_time", "20"}},
                vector<FieldValueTuple>{{"detection_time", "0"}, {"restoration_time", "20"}},
                vector<FieldValueTuple>{{"detection_time", "20"}, {"restoration_time", "20"}, {"action", "alert"}}})
        {
            EXPECT_EQ(m_pfcwd_hw_orch->createEntry("GLOBAL", values), task_process_status::task_invalid_entry);
            EXPECT_TRUE(m_pfcwd_hw_orch->m_globalConfig.enabled);
            EXPECT_EQ(m_pfcwd_hw_orch->m_globalConfig.detection, 200u);
            EXPECT_EQ(m_pfcwd_hw_orch->m_globalConfig.restoration, 400u);
        }
    }

    TEST_F(PfcWdHwCountersTest, GlobalTimerRemovalWaitsForRecovery)
    {
        m_pfcwd_hw_orch->m_globalMode = true;
        m_pfcwd_hw_orch->m_globalConfig.enabled = true;
        m_pfcwd_hw_orch->m_stormedQueues.insert(123);
        EXPECT_EQ(m_pfcwd_hw_orch->createEntry("GLOBAL", {{"POLL_INTERVAL", "1000"}}),
                  task_process_status::task_need_retry);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_globalConfig.enabled);
        m_pfcwd_hw_orch->m_stormedQueues.clear();
        EXPECT_EQ(m_pfcwd_hw_orch->createEntry("GLOBAL", {{"POLL_INTERVAL", "1000"}}),
                  task_process_status::task_success);
        EXPECT_FALSE(m_pfcwd_hw_orch->m_globalConfig.enabled);
    }

    TEST_F(PfcWdHwCountersTest, SoftwareCleanupPreservesOtherCounters)
    {
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        string key = sai_serialize_object_id(port.m_queue_ids[3]);
        m_counters_table->set(key, {{"PFC_WD_STATUS", "stormed"}, {"SAI_QUEUE_STAT_PACKETS_last", "90"},
                                   {"SAI_QUEUE_STAT_PACKETS", "100"}});
        m_pfcwd_hw_orch->cleanupSoftwareState();
        string value;
        EXPECT_FALSE(m_counters_table->hget(key, "PFC_WD_STATUS", value));
        EXPECT_FALSE(m_counters_table->hget(key, "SAI_QUEUE_STAT_PACKETS_last", value));
        ASSERT_TRUE(m_counters_table->hget(key, "SAI_QUEUE_STAT_PACKETS", value));
        EXPECT_EQ(value, "100");
    }

    namespace
    {
        vector<pair<int32_t, uint32_t>> switchTimerWrites;
        map<sai_object_id_t, bool> globalDldr;
        bool failGlobalRestoration = false;
        sai_attr_id_t failGlobalAttribute = static_cast<sai_attr_id_t>(-1);
        int failGlobalCount = 0;
        bool globalReadback = false;
        sai_packet_action_t globalPacketAction = SAI_PACKET_ACTION_DROP;
        sai_object_id_t failGlobalQueue = SAI_NULL_OBJECT_ID;
        bool failQueueEnable = true;
        int failQueueCount = 0;
        sai_switch_api_t globalSwitchApi;
        sai_queue_api_t globalQueueApi;
        sai_switch_api_t* savedSwitch;
        sai_queue_api_t* savedQueue;

        sai_status_t setGlobalSwitch(sai_object_id_t, const sai_attribute_t* attr)
        {
            if (attr->id == failGlobalAttribute && failGlobalCount-- > 0) return SAI_STATUS_FAILURE;
            if (attr->id == SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION)
                globalPacketAction = static_cast<sai_packet_action_t>(attr->value.s32);
            if (attr->id == SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL ||
                attr->id == SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL)
            {
                if (attr->id == SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL && failGlobalRestoration)
                {
                    failGlobalRestoration = false;
                    return SAI_STATUS_FAILURE;
                }
                EXPECT_EQ(attr->value.maplist.count, 8u);
                for (uint32_t tc = 0; tc < attr->value.maplist.count; ++tc)
                {
                    EXPECT_EQ(attr->value.maplist.list[tc].key, static_cast<int32_t>(tc));
                    EXPECT_EQ(attr->value.maplist.list[tc].value, attr->value.maplist.list[0].value);
                }
                switchTimerWrites.emplace_back(attr->id, attr->value.maplist.list[0].value);
            }
            return SAI_STATUS_SUCCESS;
        }

        sai_status_t getGlobalSwitch(sai_object_id_t, uint32_t, sai_attribute_t* attr)
        {
            if (!globalReadback) return SAI_STATUS_FAILURE;
            for (uint32_t i = 0; i < attr->value.maplist.count; ++i)
                attr->value.maplist.list[i].value += 10; // SDK granularity is diagnostic only.
            return SAI_STATUS_SUCCESS;
        }

        sai_status_t setGlobalQueue(sai_object_id_t queue, const sai_attribute_t* attr)
        {
            if (attr->id != SAI_QUEUE_ATTR_ENABLE_PFC_DLDR)
                return savedQueue->set_queue_attribute(queue, attr);
            if (queue == failGlobalQueue && attr->value.booldata == failQueueEnable && failQueueCount-- > 0)
                return SAI_STATUS_FAILURE;
            globalDldr[queue] = attr->value.booldata;
            return SAI_STATUS_SUCCESS;
        }

        sai_port_api_t globalPortApi;
        sai_port_api_t *savedPort;
        sai_qos_map_api_t globalQosApi;
        sai_qos_map_api_t *savedQos;
        bool failPfcSet, failPfcMap, noPfcMap;
        std::array<uint8_t, 8> priorityToQueue;

        sai_status_t getGlobalPort(sai_object_id_t id, uint32_t count, sai_attribute_t *attr)
        {
            if (attr->id != SAI_PORT_ATTR_QOS_PFC_PRIORITY_TO_QUEUE_MAP)
                return savedPort->get_port_attribute(id, count, attr);
            attr->value.oid = noPfcMap ? SAI_NULL_OBJECT_ID : 42;
            return SAI_STATUS_SUCCESS;
        }

        sai_status_t setGlobalPort(sai_object_id_t id, const sai_attribute_t *attr)
        {
            if (attr->id == SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL ||
                attr->id == SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL_MODE ||
                attr->id == SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL_TX ||
                attr->id == SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL_RX)
                return failPfcSet ? SAI_STATUS_INSUFFICIENT_RESOURCES : SAI_STATUS_SUCCESS;
            return savedPort->set_port_attribute(id, attr);
        }

        sai_status_t getGlobalQos(sai_object_id_t id, uint32_t count, sai_attribute_t *attr)
        {
            if (id != 42 || attr->id != SAI_QOS_MAP_ATTR_MAP_TO_VALUE_LIST)
                return savedQos->get_qos_map_attribute(id, count, attr);
            auto& list = attr->value.qosmap;
            if (failPfcMap || list.count < priorityToQueue.size())
                return SAI_STATUS_FAILURE;
            list.count = priorityToQueue.size();
            for (uint8_t i = 0; i < list.count; ++i)
            {
                list.list[i].key.prio = i;
                list.list[i].value.queue_index = priorityToQueue[i];
            }
            return SAI_STATUS_SUCCESS;
        }

        struct GlobalSaiGuard
        {
            GlobalSaiGuard()
            {
                savedPort = sai_port_api;
                savedQos = sai_qos_map_api;
                globalPortApi = *savedPort;
                globalQosApi = *savedQos;
                globalPortApi.get_port_attribute = getGlobalPort;
                globalPortApi.set_port_attribute = setGlobalPort;
                globalQosApi.get_qos_map_attribute = getGlobalQos;
                sai_port_api = &globalPortApi;
                sai_qos_map_api = &globalQosApi;
                failPfcSet = failPfcMap = noPfcMap = false;
                priorityToQueue = {{0, 1, 2, 3, 4, 5, 6, 7}};
                savedSwitch = sai_switch_api;
                savedQueue = sai_queue_api;
                globalSwitchApi = *sai_switch_api;
                globalQueueApi = *sai_queue_api;
                globalSwitchApi.set_switch_attribute = setGlobalSwitch;
                globalSwitchApi.get_switch_attribute = getGlobalSwitch;
                globalQueueApi.set_queue_attribute = setGlobalQueue;
                sai_switch_api = &globalSwitchApi;
                sai_queue_api = &globalQueueApi;
                switchTimerWrites.clear(); globalDldr.clear(); failGlobalRestoration = false;
                failGlobalAttribute = static_cast<sai_attr_id_t>(-1); failGlobalCount = 0; globalReadback = false;
                globalPacketAction = SAI_PACKET_ACTION_DROP;
                failGlobalQueue = SAI_NULL_OBJECT_ID; failQueueEnable = true; failQueueCount = 0;
            }
            ~GlobalSaiGuard()
            {
                sai_port_api = savedPort;
                sai_qos_map_api = savedQos;
                sai_switch_api = savedSwitch;
                sai_queue_api = savedQueue;
            }
        };
    }

    TEST_F(PfcWdHwCountersTest, GlobalProgramsSwitchTimersAndArmsOnlyConfiguredPort)
    {
        GlobalSaiGuard guard;
        auto orch = m_pfcwd_hw_orch;
        orch->m_globalMode = true;
        orch->m_timerRangesValid = false;
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, (1 << 3) | (1 << 4)));
        ASSERT_EQ(orch->createEntry("Ethernet0", {{"action", "alert"}}), task_process_status::task_success);
        EXPECT_TRUE(globalDldr.empty());
        ASSERT_EQ(orch->createEntry("GLOBAL", {{"detection_time", "20"}, {"restoration_time", "400"}}),
                  task_process_status::task_success);
        ASSERT_EQ(switchTimerWrites.size(), 2u);
        EXPECT_EQ(switchTimerWrites[0].first, SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL);
        EXPECT_EQ(switchTimerWrites[0].second, 20u);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[3]]);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[4]]);
        EXPECT_EQ(globalDldr.size(), 2u);
        EXPECT_EQ(orch->deleteEntry("Ethernet0"), task_process_status::task_success);
        EXPECT_FALSE(globalDldr[port.m_queue_ids[3]]);
        EXPECT_FALSE(globalDldr[port.m_queue_ids[4]]);
        EXPECT_EQ(switchTimerWrites.size(), 2u); // Port removal never clears switch timers.
    }

    TEST_F(PfcWdHwCountersTest, GlobalPartialSaiFailureRollsBackAndRetries)
    {
        GlobalSaiGuard guard;
        auto orch = m_pfcwd_hw_orch;
        orch->m_globalMode = true;
        orch->m_timerRangesValid = false;
        ASSERT_EQ(orch->createEntry("GLOBAL", {{"detection_time", "200"}, {"restoration_time", "400"}}),
                  task_process_status::task_success);
        failGlobalRestoration = true;
        EXPECT_EQ(orch->createEntry("GLOBAL", {{"detection_time", "300"}, {"restoration_time", "600"}}),
                  task_process_status::task_need_retry);
        EXPECT_EQ(orch->m_globalConfig.detection, 200u);
        EXPECT_EQ(orch->m_globalConfig.restoration, 400u);
        EXPECT_EQ(switchTimerWrites.back().second, 400u);
    }

    TEST_F(PfcWdHwCountersTest, GlobalConstructorPublishesModeAndCleansSoftwareCounters)
    {
        m_pfcwd_hw_orch->getStateTable()->hset(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, "SOFTWARE");
        m_counters_table->set("old-queue", {{"PFC_WD_STATUS", "operational"}, {"SAI_QUEUE_STAT_PACKETS", "100"}});
        vector<string> tables{CFG_PFC_WD_TABLE_NAME};
        vector<sai_port_stat_t> stats;
        auto global = PfcWdHwOrch::createGlobal(m_config_db.get(), tables, stats);
        ASSERT_NE(nullptr, global);
        string value;
        ASSERT_TRUE(global->getStateTable()->hget(PFC_WD_STATE_KEY, "HW_CAPABLE", value));
        EXPECT_EQ(value, "GLOBAL");
        ASSERT_TRUE(global->getStateTable()->hget(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, value));
        EXPECT_EQ(value, "HARDWARE");
        EXPECT_FALSE(m_counters_table->hget("old-queue", "PFC_WD_STATUS", value));
        EXPECT_TRUE(m_counters_table->hget("old-queue", "SAI_QUEUE_STAT_PACKETS", value));
    }

    TEST_F(PfcWdHwCountersTest, GlobalConstructorPreservesHardwareWarmBootCounters)
    {
        m_pfcwd_hw_orch->getStateTable()->hset(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, "HARDWARE");
        m_counters_table->set("old-queue", {{"PFC_WD_QUEUE_STATS_DEADLOCK_DETECTED", "3"}});
        vector<string> tables{CFG_PFC_WD_TABLE_NAME};
        vector<sai_port_stat_t> stats;
        auto global = PfcWdHwOrch::createGlobal(m_config_db.get(), tables, stats);
        ASSERT_NE(nullptr, global);
        string value;
        ASSERT_TRUE(m_counters_table->hget("old-queue", "PFC_WD_QUEUE_STATS_DEADLOCK_DETECTED", value));
        EXPECT_EQ(value, "3");
    }


    class PfcWdGlobalTest : public PfcWdHwCountersTest
    {
    protected:
        unique_ptr<GlobalSaiGuard> guard;
        Port port;
        void SetUp() override
        {
            PfcWdHwCountersTest::SetUp();
            guard = make_unique<GlobalSaiGuard>();
            vector<string> tables{CFG_PFC_WD_TABLE_NAME};
            delete m_pfcwd_hw_orch;
            m_pfcwd_hw_orch = PfcWdHwOrch::createGlobal(m_config_db.get(), tables, {}).release();
            ASSERT_NE(m_pfcwd_hw_orch, nullptr);
            m_pfcwd_hw_orch->m_timerRangesValid = false;
            ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
            // The mock COUNTERS_DB survives across test cases.
            resetQueueStats(port.m_queue_ids[3]);
            resetQueueStats(port.m_queue_ids[4]);
            ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
            ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, (1 << 3) | (1 << 4)));
        }
        void notifyQueue(sai_object_id_t queue, sai_queue_pfc_deadlock_event_type_t type)
        {
            sai_queue_deadlock_notification_data_t event{};
            event.queue_id = queue;
            event.event = type;
            m_pfcwd_hw_orch->onQueuePfcDeadlock(1, &event);
        }
        void TearDown() override
        {
            guard.reset();
            PfcWdHwCountersTest::TearDown();
        }
        task_process_status configure(uint32_t detection = 200, uint32_t restoration = 400,
                                      const string& action = "drop")
        {
            return m_pfcwd_hw_orch->createEntry("GLOBAL", {{"detection_time", to_string(detection)},
                {"restoration_time", to_string(restoration)}, {"action", action}});
        }
        void arm()
        {
            ASSERT_EQ(configure(), task_process_status::task_success);
            ASSERT_EQ(m_pfcwd_hw_orch->createEntry("Ethernet0", {}), task_process_status::task_success);
            ASSERT_TRUE(globalDldr[port.m_queue_ids[3]]);
        }
    };

    TEST_F(PfcWdGlobalTest, FailedRangeReadClearsStaleLimitsAndKeepsGlobalRecovery)
    {
        auto orch = m_pfcwd_hw_orch;
        const char* fields[] = {PFC_WD_HW_DETECTION_TIME_MIN, PFC_WD_HW_DETECTION_TIME_MAX,
                                PFC_WD_HW_RESTORATION_TIME_MIN, PFC_WD_HW_RESTORATION_TIME_MAX};
        for (const auto* field : fields)
        {
            orch->getStateTable()->hset(PFC_WD_STATE_KEY, field, "500");
        }
        orch->m_timerRangesValid = true;
        orch->initializeTimerRanges();
        EXPECT_FALSE(orch->m_timerRangesValid);
        std::string value;
        for (const auto* field : fields)
        {
            EXPECT_FALSE(orch->getStateTable()->hget(PFC_WD_STATE_KEY, field, value));
        }
        EXPECT_EQ(configure(20, 60000), task_process_status::task_success);
        EXPECT_EQ(configure(19, 60000), task_process_status::task_invalid_entry);
    }

    TEST_F(PfcWdGlobalTest, ConfigDbSnapshotOverridesPartialNotificationAndHonorsHdel)
    {
        auto orch = m_pfcwd_hw_orch;
        Table cfg(m_config_db.get(), CFG_PFC_WD_TABLE_NAME);
        cfg.set("GLOBAL", {{"detection_time", "250"}, {"restoration_time", "500"}, {"action", "forward"}});
        ASSERT_EQ(orch->createEntry("GLOBAL", {{"action", "drop"}}), task_process_status::task_success);
        EXPECT_EQ(orch->m_globalConfig.detection, 250u);
        EXPECT_EQ(globalPacketAction, SAI_PACKET_ACTION_FORWARD);
        cfg.hdel("GLOBAL", "restoration_time");
        EXPECT_EQ(orch->createEntry("GLOBAL", {{"POLL_INTERVAL", "1000"}}), task_process_status::task_invalid_entry);
        EXPECT_EQ(orch->m_globalConfig.restoration, 500u);
        cfg.hdel("GLOBAL", "detection_time");
        EXPECT_EQ(orch->createEntry("GLOBAL", {}), task_process_status::task_success);
        EXPECT_FALSE(orch->m_globalConfig.enabled);
    }

    TEST_F(PfcWdGlobalTest, RangeAndSyntaxErrorsPreserveEffectivePair)
    {
        auto orch = m_pfcwd_hw_orch;
        ASSERT_EQ(configure(), task_process_status::task_success);
        orch->m_timerRangesValid = true;
        orch->m_detectionTimeMin = 20; orch->m_detectionTimeMax = 7500;
        orch->m_restorationTimeMin = 20; orch->m_restorationTimeMax = 60000;
        for (auto times : {make_pair(19u, 400u), make_pair(7501u, 400u),
                           make_pair(200u, 19u), make_pair(200u, 60001u)})
            EXPECT_EQ(configure(times.first, times.second), task_process_status::task_invalid_entry);
        EXPECT_EQ(orch->createEntry("GLOBAL", {{"detection_time", "bad"}, {"restoration_time", "400"}}),
                  task_process_status::task_invalid_entry);
        EXPECT_EQ(orch->m_globalConfig.detection, 200u);
        EXPECT_EQ(switchTimerWrites.size(), 2u);
        globalReadback = true;
        ASSERT_EQ(configure(20, 60000, "forward"), task_process_status::task_success);
        EXPECT_EQ(orch->m_globalConfig.detection, 20u);
        EXPECT_EQ(orch->m_globalConfig.restoration, 60000u);
        EXPECT_EQ(globalPacketAction, SAI_PACKET_ACTION_FORWARD);
    }

    TEST_F(PfcWdGlobalTest, PacketActionFailureRollsBackAndRetryCommits)
    {
        ASSERT_EQ(configure(), task_process_status::task_success);
        failGlobalAttribute = SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION; failGlobalCount = 1;
        EXPECT_EQ(configure(300, 600, "forward"), task_process_status::task_need_retry);
        EXPECT_EQ(m_pfcwd_hw_orch->m_globalConfig.detection, 200u);
        EXPECT_EQ(globalPacketAction, SAI_PACKET_ACTION_DROP);
        EXPECT_EQ(configure(300, 600, "forward"), task_process_status::task_success);
        EXPECT_EQ(globalPacketAction, SAI_PACKET_ACTION_FORWARD);
    }

    TEST_F(PfcWdGlobalTest, FailedUpdateAndRollbackDisarmBeforeRetry)
    {
        arm();
        failGlobalAttribute = SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL; failGlobalCount = 2;
        EXPECT_EQ(configure(300, 600), task_process_status::task_need_retry);
        EXPECT_FALSE(m_pfcwd_hw_orch->m_globalConfig.enabled);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_pfcwd_ports.empty());
        EXPECT_FALSE(globalDldr[port.m_queue_ids[3]]);
        EXPECT_FALSE(globalDldr[port.m_queue_ids[4]]);
        EXPECT_EQ(configure(300, 600), task_process_status::task_success);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[3]]);
    }

    TEST_F(PfcWdGlobalTest, FailedRollbackRetriesPartialDisableBeforeRearmingAllQueues)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        const auto q3 = port.m_queue_ids[3];
        const auto q4 = port.m_queue_ids[4];
        failGlobalAttribute = SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL;
        failGlobalCount = 2;
        failGlobalQueue = q4;
        failQueueEnable = false;
        failQueueCount = 2;

        ASSERT_EQ(configure(300, 600), task_process_status::task_need_retry);
        EXPECT_FALSE(orch->m_globalConfig.enabled);
        EXPECT_EQ(orch->m_pfcwd_ports.count(port.m_alias), 0u);
        EXPECT_FALSE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);
        EXPECT_EQ(orch->m_queueToPortMap.count(q3), 0u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q4), 1u);

        // Do not program the new timers while a queue still uses the old settings.
        const auto writes = switchTimerWrites.size();
        EXPECT_EQ(configure(300, 600), task_process_status::task_need_retry);
        EXPECT_EQ(switchTimerWrites.size(), writes);
        EXPECT_TRUE(globalDldr[q4]);

        ASSERT_EQ(configure(300, 600), task_process_status::task_success);
        EXPECT_EQ(orch->m_pfcwd_ports.count(port.m_alias), 1u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q3), 1u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q4), 1u);
        EXPECT_TRUE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);
    }

    TEST_F(PfcWdGlobalTest, PeriodicCleanupDisarmsResidualQueueAfterFailedRollback)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        failGlobalAttribute = SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL;
        failGlobalCount = 2;
        failGlobalQueue = port.m_queue_ids[4];
        failQueueEnable = false;
        failQueueCount = 1;
        ASSERT_EQ(configure(300, 600), task_process_status::task_need_retry);
        ASSERT_TRUE(globalDldr[failGlobalQueue]);

        SelectableTimer timer(timespec{1, 0});
        orch->doTask(timer);
        EXPECT_FALSE(globalDldr[failGlobalQueue]);
        EXPECT_TRUE(orch->m_queueToPortMap.empty());
        EXPECT_FALSE(orch->m_globalConfig.enabled);
        EXPECT_EQ(orch->m_globalPorts.count(port.m_alias), 1u);
    }

    TEST_F(PfcWdGlobalTest, FailedQueueArmIsCleanedAndPeriodicRetrySucceeds)
    {
        ASSERT_EQ(configure(), task_process_status::task_success);
        failGlobalQueue = port.m_queue_ids[4]; failQueueEnable = true; failQueueCount = 1;
        EXPECT_EQ(m_pfcwd_hw_orch->createEntry("Ethernet0", {}), task_process_status::task_need_retry);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_pfcwd_ports.empty());
        EXPECT_TRUE(m_pfcwd_hw_orch->m_queueToPortMap.empty());
        SelectableTimer timer(timespec{1, 0});
        m_pfcwd_hw_orch->doTask(timer);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[3]]);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[4]]);
    }

    TEST_F(PfcWdGlobalTest, FailedQueueDisableRetainsMappingAndRemovalRetries)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        failGlobalQueue = port.m_queue_ids[3]; failQueueEnable = false; failQueueCount = 1;
        EXPECT_EQ(orch->deleteEntry("Ethernet0"), task_process_status::task_need_retry);
        EXPECT_EQ(orch->m_queueToPortMap.count(port.m_queue_ids[3]), 1u);
        EXPECT_EQ(orch->m_globalPorts.count("Ethernet0"), 1u);
        EXPECT_EQ(orch->deleteEntry("Ethernet0"), task_process_status::task_success);
        EXPECT_TRUE(orch->m_queueToPortMap.empty());
        EXPECT_EQ(orch->m_globalPorts.count("Ethernet0"), 0u);
    }

    TEST_F(PfcWdGlobalTest, GlobalRemovalRetriesFailedDisableThenStopsEveryPort)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        Port other;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", other));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(other.m_port_id, 1 << 3));
        ASSERT_EQ(orch->createEntry("Ethernet4", {}), task_process_status::task_success);
        failGlobalQueue = port.m_queue_ids[3]; failQueueEnable = false; failQueueCount = 1;
        EXPECT_EQ(orch->deleteEntry("GLOBAL"), task_process_status::task_need_retry);
        EXPECT_TRUE(orch->m_globalConfig.enabled);
        EXPECT_EQ(orch->deleteEntry("GLOBAL"), task_process_status::task_success);
        EXPECT_TRUE(orch->m_queueToPortMap.empty());
        EXPECT_FALSE(orch->m_globalConfig.enabled);
        EXPECT_FALSE(globalDldr[other.m_queue_ids[3]]);
    }

    TEST_F(PfcWdGlobalTest, RestoreGlobalTimersBeforeRemovalRetryRearmsEveryQueue)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        const auto q3 = port.m_queue_ids[3];
        const auto q4 = port.m_queue_ids[4];
        failGlobalQueue = q4;
        failQueueEnable = false;
        failQueueCount = 2;

        ASSERT_EQ(orch->deleteEntry("GLOBAL"), task_process_status::task_need_retry);
        ASSERT_FALSE(globalDldr[q3]);
        ASSERT_TRUE(globalDldr[q4]);
        EXPECT_EQ(orch->m_queueToPortMap.count(q3), 0u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q4), 1u);

        // The pending DEL reads the restored timer pair from CONFIG_DB.
        Table cfg(m_config_db.get(), CFG_PFC_WD_TABLE_NAME);
        cfg.set("GLOBAL", {{"detection_time", "200"}, {"restoration_time", "400"}, {"action", "drop"}});
        EXPECT_EQ(orch->deleteEntry("GLOBAL"), task_process_status::task_need_retry);
        EXPECT_FALSE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);
        ASSERT_EQ(orch->deleteEntry("GLOBAL"), task_process_status::task_success);
        EXPECT_TRUE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);
        EXPECT_EQ(orch->m_queueToPortMap.count(q3), 1u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q4), 1u);
        EXPECT_EQ(orch->m_pfcwd_ports.count(port.m_alias), 1u);
    }

    TEST_F(PfcWdGlobalTest, PartialGlobalRemovalDoesNotRearmPortsOnTimer)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        Port other;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", other));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(other.m_port_id, 1 << 3));
        ASSERT_EQ(orch->createEntry(other.m_alias, {}), task_process_status::task_success);
        failGlobalQueue = port.m_queue_ids[4];
        failQueueEnable = false;
        failQueueCount = 1;
        ASSERT_EQ(orch->deleteEntry("GLOBAL"), task_process_status::task_need_retry);
        ASSERT_FALSE(globalDldr[other.m_queue_ids[3]]);

        SelectableTimer timer(timespec{1, 0});
        orch->doTask(timer);
        EXPECT_FALSE(globalDldr[other.m_queue_ids[3]]);
        EXPECT_FALSE(globalDldr[port.m_queue_ids[3]]);
        ASSERT_EQ(configure(300, 600), task_process_status::task_success);
        EXPECT_EQ(orch->m_globalConfig.detection, 300u);
        EXPECT_EQ(orch->m_globalConfig.restoration, 600u);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[3]]);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[4]]);
        EXPECT_TRUE(globalDldr[other.m_queue_ids[3]]);
        EXPECT_EQ(orch->m_queueToPortMap.size(), 3u);
    }

    TEST_F(PfcWdGlobalTest, InvalidPortAndUnavailableLosslessQueuesDoNotArm)
    {
        auto orch = m_pfcwd_hw_orch;
        ASSERT_EQ(configure(), task_process_status::task_success);
        EXPECT_EQ(orch->createEntry("not-a-port", {}), task_process_status::task_invalid_entry);
        Port nonphy("test-vlan", Port::VLAN);
        gPortsOrch->setPort(nonphy.m_alias, nonphy);
        EXPECT_EQ(orch->createEntry(nonphy.m_alias, {}), task_process_status::task_invalid_entry);
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, 0));
        EXPECT_EQ(orch->createEntry("Ethernet0", {}), task_process_status::task_need_retry);
        EXPECT_TRUE(globalDldr.empty());
        orch->m_globalPorts.insert("disappeared-port");
        EXPECT_FALSE(orch->reconcileGlobalPorts());
        orch->m_globalPorts.erase("disappeared-port");
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, 1 << 3));
        EXPECT_TRUE(orch->reconcileGlobalPorts());
        EXPECT_TRUE(globalDldr[port.m_queue_ids[3]]);
    }

    TEST_F(PfcWdGlobalTest, DisablePfcClosesStormOnceAndKeepsMonitoring)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 130, 7);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        verifyBaseline(q, 100, 2);
        ASSERT_EQ(configure(300, 600), task_process_status::task_need_retry);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        verifyQueueStats(q, 1, 1, 30, 5, true);
        EXPECT_TRUE(orch->m_stormedQueues.empty());
        EXPECT_EQ(orch->m_queueBaselineStats.count(q), 0u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q), 1u);
        EXPECT_TRUE(globalDldr[q]);
        EXPECT_EQ(configure(300, 600), task_process_status::task_success);

        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        verifyQueueStats(q, 1, 1, 30, 5, true);

        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 140, 9);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        verifyQueueStats(q, 2, 2, 40, 7, true);
        EXPECT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_success);
    }

    TEST_F(PfcWdGlobalTest, InterruptedAndNaturalRecoveryHaveDistinctHistory)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        const string key = port.m_alias + "|3";
        Table state(m_state_db.get(), PFC_WD_QUEUE_STATE_TABLE);
        Table history(m_state_db.get(), PFC_WD_STORM_HISTORY_TABLE);
        state.del(key);
        history.del(key);
        string field;
        setQueueHwCounters(q, 100, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_STATUS, field));
        EXPECT_EQ(field, PFC_WD_QUEUE_STATE_STATUS_DETECTED);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_STATUS, field));
        EXPECT_EQ(field, PFC_WD_QUEUE_STATE_STATUS_RESTORED);
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_LAST_RESTORATION_TIME, field));
        EXPECT_FALSE(field.empty());
        ASSERT_TRUE(history.hget(key, "storm_1_interrupted", field));
        EXPECT_FALSE(field.empty());
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        EXPECT_FALSE(history.hget(key, "storm_1_restored", field));
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_RESTORATION_COUNT, field));
        EXPECT_EQ(field, "1");
        verifyQueueStats(q, 1, 1, 0, 0, true);

        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 120, 5);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        ASSERT_TRUE(history.hget(key, "storm_2_restored", field));
        EXPECT_FALSE(history.hget(key, "storm_2_interrupted", field));
        ASSERT_TRUE(history.hget(key, "storm_2_tx_dropped", field));
        EXPECT_EQ(field, "3");
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_DETECTION_COUNT, field));
        EXPECT_EQ(field, "2");
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_RESTORATION_COUNT, field));
        EXPECT_EQ(field, "2");
        verifyQueueStats(q, 2, 2, 20, 3, true);
    }

    TEST_F(PfcWdGlobalTest, DisableOnlyAffectsTheMatchingPortAndQueue)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        Port other;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", other));
        resetQueueStats(other.m_queue_ids[3]);
        ASSERT_TRUE(gPortsOrch->setPortPfc(other.m_port_id, 8));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(other.m_port_id, 8));
        ASSERT_EQ(orch->createEntry(other.m_alias, {}), task_process_status::task_success);
        for (auto q : {port.m_queue_ids[3], port.m_queue_ids[4], other.m_queue_ids[3]})
        {
            setQueueHwCounters(q, 100, 1);
            notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        }
        vector<string> tables{CFG_PORT_QOS_MAP_TABLE_NAME, CFG_QUEUE_TABLE_NAME};
        QosOrch qos(m_config_db.get(), tables);
        auto consumer = dynamic_cast<Consumer *>(qos.getExecutor(CFG_PORT_QOS_MAP_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, SET_COMMAND,
            {{"pfc_enable", "4"}, {"pfcwd_sw_enable", "3,4"}}});
        static_cast<Orch *>(&qos)->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());
        uint8_t watchdogMask = 0;
        ASSERT_TRUE(gPortsOrch->getPortPfcWatchdogStatus(port.m_port_id, &watchdogMask));
        EXPECT_EQ(watchdogMask, 0x18);
        verifyQueueStats(port.m_queue_ids[3], 1, 1, 0, 0, true);
        verifyQueueStats(port.m_queue_ids[4], 1, 0, 0, 0, false);
        verifyQueueStats(other.m_queue_ids[3], 1, 0, 0, 0, false);
        EXPECT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_need_retry);
        noPfcMap = true; // PORT_QOS_MAP DEL removes the binding first.
        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, DEL_COMMAND, {}});
        static_cast<Orch *>(&qos)->doTask();
        ASSERT_TRUE(consumer->m_toSync.empty());
        verifyQueueStats(port.m_queue_ids[4], 1, 1, 0, 0, true);
        EXPECT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_success);
        EXPECT_EQ(configure(300, 600), task_process_status::task_need_retry);
        notifyQueue(other.m_queue_ids[3], SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        EXPECT_EQ(configure(300, 600), task_process_status::task_success);
    }

    TEST_F(PfcWdGlobalTest, OnlyLastMappedPriorityEndsStorm)
    {
        arm();
        priorityToQueue[3] = 4;
        const auto q = port.m_queue_ids[4];
        setQueueHwCounters(q, 30, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x08));
        verifyQueueStats(q, 1, 0, 0, 0, false);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x20));
        verifyQueueStats(q, 1, 1, 0, 0, true);
    }

    TEST_F(PfcWdGlobalTest, UnverifiedDetectionGuardsGlobalChangesAndOnlyItsOwnPort)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        Port other;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", other));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(other.m_port_id, 8));
        ASSERT_EQ(orch->createEntry(other.m_alias, {}), task_process_status::task_success);
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 2);
        failPfcMap = true;
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);

        EXPECT_FALSE(getQueueStats(q).operational);
        EXPECT_EQ(configure(300, 600), task_process_status::task_need_retry);
        EXPECT_EQ(orch->deleteEntry("GLOBAL"), task_process_status::task_need_retry);
        EXPECT_EQ(orch->deleteEntry(other.m_alias), task_process_status::task_success);
        EXPECT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_need_retry);
        EXPECT_TRUE(globalDldr[q]);
        EXPECT_EQ(switchTimerWrites.size(), 2u);

        failPfcMap = false;
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        EXPECT_EQ(configure(300, 600), task_process_status::task_success);
        EXPECT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_success);
    }

    TEST_F(PfcWdGlobalTest, RecoveryBeforeMappingRetryCountsOneStorm)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        noPfcMap = true;
        setQueueHwCounters(q, 100, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 107, 3);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 110, 5);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        noPfcMap = false;
        SelectableTimer timer(timespec{1, 0});
        m_pfcwd_hw_orch->doTask(timer);
        verifyQueueStats(q, 1, 1, 10, 3, true);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_queueBaselineStats.empty());
    }

    TEST_F(PfcWdGlobalTest, RedetectionBeforeOffRetryStartsANewStorm)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 115, 5);
        failPfcMap = true;
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        failPfcMap = false;
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        SelectableTimer timer(timespec{1, 0});
        m_pfcwd_hw_orch->doTask(timer);
        verifyQueueStats(q, 2, 1, 15, 3, false);
        EXPECT_EQ(configure(300, 600), task_process_status::task_need_retry);
        setQueueHwCounters(q, 123, 8);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        verifyQueueStats(q, 2, 2, 23, 6, true);
        EXPECT_EQ(getQueueStats(q).txPktLast, 8u);
    }

    TEST_F(PfcWdGlobalTest, MappingOutageAcrossTwoStormsPreservesTxBoundaries)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        SelectableTimer timer(timespec{1, 0});
        setQueueHwCounters(q, 100, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        failPfcMap = true;
        setQueueHwCounters(q, 115, 5);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        // These five forwarded packets were outside both storms.
        setQueueHwCounters(q, 120, 5);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 124, 7);
        m_pfcwd_hw_orch->doTask(timer);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        EXPECT_EQ(m_pfcwd_hw_orch->deleteEntry(port.m_alias), task_process_status::task_need_retry);
        failPfcMap = false;
        setQueueHwCounters(q, 128, 8);
        m_pfcwd_hw_orch->doTask(timer);
        verifyQueueStats(q, 2, 1, 23, 6, false);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        verifyQueueStats(q, 2, 2, 23, 6, true);
        EXPECT_EQ(getQueueStats(q).txPktLast, 8u);
    }

    TEST_F(PfcWdGlobalTest, RecoveryResolvesPendingOffAndRedetectionInOrder)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        failPfcMap = true;
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        failPfcMap = false;
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        verifyQueueStats(q, 2, 2, 0, 0, true);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_pendingPfcChanges.empty());
    }

    TEST_F(PfcWdGlobalTest, RecoveryDuringMapOutagePreservesBothStorms)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 1);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        failPfcMap = true;
        setQueueHwCounters(q, 105, 3);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        setQueueHwCounters(q, 120, 3);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 127, 6);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        failPfcMap = false;
        setQueueHwCounters(q, 150, 6);
        SelectableTimer timer(timespec{1, 0});
        m_pfcwd_hw_orch->doTask(timer);
        verifyQueueStats(q, 2, 2, 12, 5, true);
        EXPECT_EQ(getQueueStats(q).txPktLast, 7u);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_pendingPfcChanges.empty());
        EXPECT_EQ(configure(300, 600), task_process_status::task_success);
    }

    TEST_F(PfcWdGlobalTest, RecoveryBeforeMappingRetryUsesDetectionTime)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        const string key = port.m_alias + "|3";
        Table state(m_state_db.get(), PFC_WD_QUEUE_STATE_TABLE);
        Table history(m_state_db.get(), PFC_WD_STORM_HISTORY_TABLE);
        state.del(key);
        history.del(key);
        setQueueHwCounters(q, 100, 1);
        failPfcMap = true;
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);

        string duration, detected, restored, value;
        ASSERT_TRUE(history.hget(key, "storm_1_detected", detected));
        ASSERT_TRUE(history.hget(key, "storm_1_restored", restored));
        ASSERT_TRUE(history.hget(key, "storm_1_duration_ms", duration));
        EXPECT_GE(stoull(duration), 10u);
        EXPECT_EQ(stoull(duration), (stoull(restored) - stoull(detected)) / 1000);
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_STORM_DURATION_MS, value));
        EXPECT_EQ(value, duration);
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_LAST_DETECTION_TIME, value));
        EXPECT_EQ(value, detected);
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_LAST_RESTORATION_TIME, value));
        EXPECT_EQ(value, restored);
    }

    TEST_F(PfcWdGlobalTest, ReplayPreservesOffDetectionAndRecoveryTimes)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        const string key = port.m_alias + "|3";
        Table state(m_state_db.get(), PFC_WD_QUEUE_STATE_TABLE);
        Table history(m_state_db.get(), PFC_WD_STORM_HISTORY_TABLE);
        state.del(key);
        history.del(key);
        setQueueHwCounters(q, 100, 1);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        failPfcMap = true;
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        const auto beforeRetry = std::chrono::system_clock::now().time_since_epoch();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        failPfcMap = false;
        SelectableTimer timer(timespec{1, 0});
        m_pfcwd_hw_orch->doTask(timer);

        string interrupted, detected, restored, duration, value;
        ASSERT_TRUE(history.hget(key, "storm_1_interrupted", interrupted));
        EXPECT_FALSE(history.hget(key, "storm_1_restored", value));
        ASSERT_TRUE(history.hget(key, "storm_2_detected", detected));
        ASSERT_TRUE(history.hget(key, "storm_2_restored", restored));
        ASSERT_TRUE(history.hget(key, "storm_2_duration_ms", duration));
        EXPECT_GE(stoull(detected), stoull(interrupted) + 5000);
        EXPECT_LE(stoll(restored), std::chrono::duration_cast<std::chrono::microseconds>(beforeRetry).count());
        EXPECT_GE(stoull(duration), 10u);
        EXPECT_EQ(stoull(duration), (stoull(restored) - stoull(detected)) / 1000);
        ASSERT_TRUE(state.hget(key, PFC_WD_QUEUE_STATE_STORM_DURATION_MS, value));
        EXPECT_EQ(value, duration);
        verifyQueueStats(q, 2, 2, 0, 0, true);
    }

    TEST_F(PfcWdGlobalTest, SharedQueueRetryDoesNotSplitOneStorm)
    {
        arm();
        priorityToQueue[4] = 3;
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 1);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        failPfcMap = true;
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        setQueueHwCounters(q, 110, 3);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        failPfcMap = false;
        SelectableTimer timer(timespec{1, 0});
        m_pfcwd_hw_orch->doTask(timer);
        verifyQueueStats(q, 1, 1, 10, 2, true);
    }

    TEST_F(PfcWdGlobalTest, MissingPortDoesNotLookLikeDisabledRx)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 2);
        orch->m_queueToPortMap.at(q).port_id = SAI_NULL_OBJECT_ID;
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        SelectableTimer timer(timespec{1, 0});
        orch->doTask(timer);
        EXPECT_FALSE(getQueueStats(q).operational);
        EXPECT_EQ(configure(300, 600), task_process_status::task_need_retry);
        orch->m_queueToPortMap.at(q).port_id = port.m_port_id;
        orch->doTask(timer);
        verifyQueueStats(q, 1, 0, 0, 0, false);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        verifyQueueStats(q, 1, 1, 0, 0, true);
    }

    TEST_F(PfcWdGlobalTest, FailedReadRetriesWithoutLosingOffOnTransition)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        SelectableTimer timer(timespec{1, 0});
        setQueueHwCounters(q, 100, 1);
        failPfcMap = true;
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_stormedQueues.empty());
        failPfcMap = false;
        m_pfcwd_hw_orch->doTask(timer);
        verifyQueueStats(q, 1, 0, 0, 0, false);
        failPfcSet = true;
        EXPECT_FALSE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        verifyQueueStats(q, 1, 0, 0, 0, false);
        failPfcSet = false;
        failPfcMap = true;
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        verifyQueueStats(q, 1, 0, 0, 0, false);
        failPfcMap = false;
        _ut_sai_queue_stats.erase(q);
        m_pfcwd_hw_orch->doTask(timer);
        verifyQueueStats(q, 1, 1, 0, 0, true);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_pendingPfcChanges.empty());
    }

    TEST_F(PfcWdGlobalTest, DelayedDetectionAfterDisableCannotStartAStorm)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        verifyQueueStats(q, 0, 0, 0, 0, true);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_queueBaselineStats.empty());
        EXPECT_EQ(m_pfcwd_hw_orch->deleteEntry(port.m_alias), task_process_status::task_success);
    }

    TEST_F(PfcWdGlobalTest, RecoveryCancelsPendingCheckAndTeardownDropsLateEvents)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 100, 0);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        failPfcMap = true;
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        ASSERT_EQ(orch->m_pendingPfcChanges.count(q), 1u);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        EXPECT_TRUE(orch->m_pendingPfcChanges.empty());
        verifyQueueStats(q, 1, 1, 0, 0, true);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        ASSERT_EQ(orch->m_pendingPfcChanges.count(q), 1u);
        ASSERT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_need_retry);
        failPfcMap = false;
        SelectableTimer timer(timespec{1, 0});
        orch->doTask(timer);
        EXPECT_TRUE(orch->m_pendingPfcChanges.empty());
        verifyQueueStats(q, 1, 1, 0, 0, true);
        ASSERT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_success);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED);
        EXPECT_TRUE(orch->m_stormedQueues.empty());
        EXPECT_TRUE(orch->m_queueBaselineStats.empty());
    }

    TEST_F(PfcWdGlobalTest, SeparateTxChangeDoesNotCloseRxStorm)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 30, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        ASSERT_TRUE(gPortsOrch->setPortPfcAsym(port, SAI_PORT_PRIORITY_FLOW_CONTROL_MODE_SEPARATE));
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x10));
        verifyQueueStats(q, 1, 0, 0, 0, false);
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        ASSERT_TRUE(gPortsOrch->setPortPfcAsym(port, SAI_PORT_PRIORITY_FLOW_CONTROL_MODE_COMBINED));
        verifyQueueStats(q, 1, 1, 0, 0, true);
    }

    TEST_F(PfcWdGlobalTest, DetachStopsRxNotifications)
    {
        arm();
        const auto q = port.m_queue_ids[3];
        setQueueHwCounters(q, 30, 2);
        notifyQueue(q, SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED);
        m_pfcwd_hw_orch->detachObservers();
        m_pfcwd_hw_orch->detachObservers();
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0));
        verifyQueueStats(q, 1, 0, 0, 0, false);
    }

    TEST_F(PfcWdHwCountersTest, PortModeKeepsOriginalSetHandlingDuringDeleteRetry)
    {
        auto orch = m_pfcwd_hw_orch;
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, 1 << 3));
        orch->m_pfcwd_ports.insert(port.m_alias);
        orch->m_stormedQueues.insert(port.m_queue_ids[3]);
        auto consumer = dynamic_cast<Consumer*>(orch->getConsumerBase(CFG_PFC_WD_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, DEL_COMMAND, {}});
        // PORT mode still validates the next SET in this pass. It rejects alert.
        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, SET_COMMAND,
            {{"detection_time", "200"}, {"action", "alert"}}});
        ASSERT_EQ(consumer->m_toSync.count(port.m_alias), 2u);
        orch->PfcWdBaseOrch::doTask(*consumer);
        ASSERT_EQ(consumer->m_toSync.count(port.m_alias), 1u);
        EXPECT_EQ(kfvOp(consumer->m_toSync.find(port.m_alias)->second), DEL_COMMAND);
    }

    TEST_F(PfcWdHwCountersTest, PortModeDoesNotSubscribeToRxChanges)
    {
        GlobalSaiGuard guard;
        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0x18));
        const auto q = port.m_queue_ids[3];
        setupQueuePortMapping(q, port, 3);
        EXPECT_FALSE(gPortsOrch->pfcRxChanges.hasSubscribers());
        setQueueHwCounters(q, 10, 0);
        failPfcMap = true;
        sai_queue_deadlock_notification_data_t event{};
        event.queue_id = q;
        event.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
        m_pfcwd_hw_orch->onQueuePfcDeadlock(1, &event);
        EXPECT_TRUE(m_pfcwd_hw_orch->m_pendingPfcChanges.empty());
        EXPECT_EQ(m_pfcwd_hw_orch->m_stormedQueues.count(q), 1u);
        ASSERT_TRUE(gPortsOrch->setPortPfc(port.m_port_id, 0));
        EXPECT_EQ(m_pfcwd_hw_orch->m_stormedQueues.count(q), 1u);
    }

    TEST_F(PfcWdGlobalTest, StormDefersTimerChangeAndPortDeleteWithoutTouchingSai)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        auto q = port.m_queue_ids[3];
        sai_queue_deadlock_notification_data_t event{};
        event.queue_id = q; event.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
        setQueueHwCounters(q, 100, 2);
        orch->onQueuePfcDeadlock(1, &event);
        EXPECT_EQ(configure(300, 600), task_process_status::task_need_retry);
        EXPECT_EQ(orch->deleteEntry("Ethernet0"), task_process_status::task_need_retry);
        EXPECT_EQ(switchTimerWrites.size(), 2u);

        // Changing the watchdog mask alone does not disable RX PFC.
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, 1 << 4));
        EXPECT_EQ(orch->deleteEntry("Ethernet0"), task_process_status::task_need_retry);
        EXPECT_EQ(orch->m_stormedQueues.count(q), 1u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q), 1u);
        EXPECT_TRUE(globalDldr[q]);
        EXPECT_TRUE(globalDldr[port.m_queue_ids[4]]);

        event.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
        orch->onQueuePfcDeadlock(1, &event);
        EXPECT_TRUE(orch->m_stormedQueues.empty());
        EXPECT_EQ(configure(300, 600), task_process_status::task_success);
        EXPECT_EQ(orch->deleteEntry("Ethernet0"), task_process_status::task_success);
        EXPECT_FALSE(globalDldr[q]);
        EXPECT_FALSE(globalDldr[port.m_queue_ids[4]]);
        EXPECT_TRUE(orch->m_queueToPortMap.empty());
        // A delayed SAI notification after teardown cannot restore the queue entry.
        event.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
        orch->onQueuePfcDeadlock(1, &event);
        EXPECT_TRUE(orch->m_stormedQueues.empty());
    }

    TEST_F(PfcWdGlobalTest, PortDeleteWaitsOnlyForItsOwnLastMappedStorm)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        Port other;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", other));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(other.m_port_id, 1 << 3));
        ASSERT_EQ(orch->createEntry(other.m_alias, {}), task_process_status::task_success);

        sai_queue_deadlock_notification_data_t events[2]{};
        for (size_t i = 0; i < 2; ++i)
        {
            events[i].queue_id = port.m_queue_ids[3 + i];
            events[i].event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
            setQueueHwCounters(events[i].queue_id, 100, 2);
        }
        orch->onQueuePfcDeadlock(2, events);
        ASSERT_EQ(orch->m_stormedQueues.size(), 2u);
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, 0));

        EXPECT_EQ(orch->deleteEntry(other.m_alias), task_process_status::task_success);
        EXPECT_FALSE(globalDldr[other.m_queue_ids[3]]);
        events[0].event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
        orch->onQueuePfcDeadlock(1, &events[0]);
        EXPECT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_need_retry);
        EXPECT_TRUE(globalDldr[events[0].queue_id]);
        EXPECT_TRUE(globalDldr[events[1].queue_id]);
        EXPECT_EQ(orch->m_stormedQueues.count(events[1].queue_id), 1u);

        events[1].event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
        orch->onQueuePfcDeadlock(1, &events[1]);
        EXPECT_EQ(orch->deleteEntry(port.m_alias), task_process_status::task_success);
        EXPECT_TRUE(orch->m_queueToPortMap.empty());
        EXPECT_FALSE(globalDldr[events[0].queue_id]);
        EXPECT_FALSE(globalDldr[events[1].queue_id]);
    }

    TEST_F(PfcWdGlobalTest, PortSetWaitsForStormDeferredDeleteWithoutBlockingOtherPorts)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        auto consumer = dynamic_cast<Consumer*>(orch->getConsumerBase(CFG_PFC_WD_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        const auto q3 = port.m_queue_ids[3];
        const auto q4 = port.m_queue_ids[4];
        Port other;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", other));
        ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(other.m_port_id, 1 << 3));

        sai_queue_deadlock_notification_data_t event{};
        event.queue_id = q3;
        event.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
        setQueueHwCounters(q3, 100, 2);
        orch->onQueuePfcDeadlock(1, &event);
        ASSERT_EQ(orch->m_stormedQueues.count(q3), 1u);

        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, DEL_COMMAND, {}});
        orch->PfcWdBaseOrch::doTask(*consumer);
        ASSERT_EQ(consumer->m_toSync.count(port.m_alias), 1u);

        // Restore this port before recovery and enable another port in the same batch.
        const vector<FieldValueTuple> fields{{"detection_time", "200"}, {"action", "drop"}};
        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, SET_COMMAND, fields});
        consumer->addToSync(KeyOpFieldsValuesTuple{other.m_alias, SET_COMMAND, fields});
        orch->PfcWdBaseOrch::doTask(*consumer);
        EXPECT_EQ(consumer->m_toSync.count(port.m_alias), 2u);
        EXPECT_EQ(consumer->m_toSync.count(other.m_alias), 0u);
        EXPECT_TRUE(globalDldr[other.m_queue_ids[3]]);
        EXPECT_TRUE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);

        event.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
        orch->onQueuePfcDeadlock(1, &event);
        orch->PfcWdBaseOrch::doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
        EXPECT_EQ(orch->m_globalPorts.count(port.m_alias), 1u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q3), 1u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q4), 1u);
        EXPECT_TRUE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);
    }

    TEST_F(PfcWdGlobalTest, PortSetWaitsForFailedQueueDisable)
    {
        arm();
        auto orch = m_pfcwd_hw_orch;
        auto consumer = dynamic_cast<Consumer*>(orch->getConsumerBase(CFG_PFC_WD_TABLE_NAME));
        ASSERT_NE(consumer, nullptr);
        const auto q3 = port.m_queue_ids[3];
        const auto q4 = port.m_queue_ids[4];
        failGlobalQueue = q4;
        failQueueEnable = false;
        failQueueCount = 1;

        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, DEL_COMMAND, {}});
        consumer->addToSync(KeyOpFieldsValuesTuple{port.m_alias, SET_COMMAND, {{"action", "drop"}}});
        orch->PfcWdBaseOrch::doTask(*consumer);
        EXPECT_EQ(consumer->m_toSync.count(port.m_alias), 2u);
        EXPECT_FALSE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);

        orch->PfcWdBaseOrch::doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
        EXPECT_EQ(orch->m_queueToPortMap.count(q3), 1u);
        EXPECT_EQ(orch->m_queueToPortMap.count(q4), 1u);
        EXPECT_TRUE(globalDldr[q3]);
        EXPECT_TRUE(globalDldr[q4]);
    }

    TEST_F(PfcWdGlobalTest, GlobalPortIgnoresBigRedSwitch)
    {
        arm();
        const auto queue = port.m_queue_ids[3];
        Table config(m_config_db.get(), CFG_PFC_WD_TABLE_NAME);
        config.set("GLOBAL", {{"detection_time", "200"}, {"restoration_time", "400"}, {"BIG_RED_SWITCH", "enable"}});
        EXPECT_EQ(m_pfcwd_hw_orch->createEntry("GLOBAL", {{"BIG_RED_SWITCH", "enable"}}),
                  task_process_status::task_success);
        EXPECT_TRUE(globalDldr[queue]);
    }

    TEST_F(PfcWdGlobalTest, SoftwareCleanupRemovesStormTablesAndPortLuaFields)
    {
        Table instorm(m_app_db.get(), "PFC_WD_TABLE_INSTORM");
        Table swstate(m_state_db.get(), "PFC_WD_SW_STATE_TABLE");
        instorm.set("Ethernet0", {{"state", "stormed"}});
        swstate.set("Ethernet0|3", {{"state", "stormed"}});
        m_counters_table->set("old-port", {{"SAI_PORT_STAT_PFC_3_RX_PKTS_last", "1"},
            {"SAI_PORT_STAT_PFC_3_RX_PKTS", "2"}, {"SAI_QUEUE_ATTR_PAUSE_STATUS_last", "true"},
            {"PFC_STAT_HISTORY", "disable"}});
        DBConnector flexDb("FLEX_COUNTER_DB", 0);
        Table flexTable(&flexDb, FLEX_COUNTER_TABLE);
        Table flexGroup(&flexDb, FLEX_COUNTER_GROUP_TABLE);
        flexTable.set("PFC_WD:oid:0x100000000001a", {{"PORT_COUNTER_ID_LIST", "SAI_PORT_STAT_PFC_3_RX_PKTS"}});
        flexTable.set("PFC_WD:oid:0x150000000016ae", {{"QUEUE_COUNTER_ID_LIST", "SAI_QUEUE_STAT_PACKETS"}});
        flexTable.set("PORT_STAT_COUNTER:oid:0x100000000001a", {{"PORT_COUNTER_ID_LIST", "SAI_PORT_STAT_IF_IN_OCTETS"}});
        flexGroup.set("PFC_WD", {{"POLL_INTERVAL", "200"}, {"FLEX_COUNTER_STATUS", "enable"}});
        flexGroup.set("PORT_STAT_COUNTER", {{"POLL_INTERVAL", "1000"}, {"FLEX_COUNTER_STATUS", "enable"}});
        m_pfcwd_hw_orch->cleanupSoftwareState();
        vector<FieldValueTuple> values;
        EXPECT_FALSE(instorm.get("Ethernet0", values));
        EXPECT_FALSE(swstate.get("Ethernet0|3", values));
        EXPECT_FALSE(flexTable.get("PFC_WD:oid:0x100000000001a", values));
        EXPECT_FALSE(flexTable.get("PFC_WD:oid:0x150000000016ae", values));
        EXPECT_TRUE(flexTable.get("PORT_STAT_COUNTER:oid:0x100000000001a", values));
        EXPECT_FALSE(flexGroup.get("PFC_WD", values));
        EXPECT_TRUE(flexGroup.get("PORT_STAT_COUNTER", values));
        string value;
        EXPECT_FALSE(m_counters_table->hget("old-port", "SAI_PORT_STAT_PFC_3_RX_PKTS_last", value));
        EXPECT_FALSE(m_counters_table->hget("old-port", "SAI_QUEUE_ATTR_PAUSE_STATUS_last", value));
        EXPECT_FALSE(m_counters_table->hget("old-port", "PFC_STAT_HISTORY", value));
        EXPECT_TRUE(m_counters_table->hget("old-port", "SAI_PORT_STAT_PFC_3_RX_PKTS", value));
    }

}
