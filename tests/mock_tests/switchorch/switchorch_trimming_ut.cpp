#define private public // make Directory::m_values available to clean it
#include "directory.h"
#undef private
#define protected public // access Orch::getExecutor
#include "orch.h"
#undef protected
#define private public // access SwitchOrch trimming internals
#include "switchorch.h"
#undef private
#include "../ut_helper.h"
#include "../mock_orchagent_main.h"
#include "../mock_table.h"
#include "sai_serialize.h"
#include "stringutility.h"

#include <deque>
#include <string>
#include <vector>

/*
 * SWITCH_TRIMMING|GLOBAL configuration flow (SwitchOrch::setSwitchTrimming).
 *
 * Every field maps to its own SAI switch attribute:
 *   size         -> PACKET_TRIM_SIZE
 *   dscp_value   -> DSCP_RESOLUTION_MODE (DSCP_VALUE for a number, FROM_TC for "from-tc")
 *                   and DSCP_VALUE (symmetric mode only)
 *   tc_value     -> TC_VALUE (asymmetric mode only; kept as configured in symmetric mode)
 *   queue_index  -> QUEUE_RESOLUTION_MODE (STATIC for a number, DYNAMIC for "dynamic")
 *                   and QUEUE_INDEX (static mode only)
 *
 * Rules covered by the tests below:
 *   - only changed fields are written to SAI, but the first value of a field is always written;
 *   - a field can never be removed once configured, and DEL is refused;
 *   - a refused SET keeps the fields written before the refusal, and the cache records them,
 *     so a later SET is compared with what SAI really holds.
 *
 * Each test sends SWITCH_TRIMMING SETs and checks the result (accepted or refused) and the exact
 * ordered list of SAI attribute writes. The switch reports 8 traffic classes, 8 unicast queues
 * and both modes of each resolution attribute.
 */

namespace switchorch_trimming_test
{
    // CONFIG_DB SWITCH_TRIMMING|GLOBAL fields of one SET, e.g. { { "size", "256" }, { "dscp_value", "10" } }
    using FieldValues = std::vector<swss::FieldValueTuple>;

    // SAI set_switch_attribute calls on trimming attributes, in call order
    using TrimSaiWrites = std::vector<sai_attribute_t>;

    sai_attribute_t trimAttr(sai_attr_id_t id)
    {
        sai_attribute_t attr = {};
        attr.id = id;
        return attr;
    }

    sai_attribute_t trimSize(sai_uint32_t value)
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_SIZE);
        attr.value.u32 = value;
        return attr;
    }

    sai_attribute_t dscpModeSymmetric()
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_RESOLUTION_MODE);
        attr.value.s32 = SAI_PACKET_TRIM_DSCP_RESOLUTION_MODE_DSCP_VALUE;
        return attr;
    }

    sai_attribute_t dscpModeAsymmetric()
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_RESOLUTION_MODE);
        attr.value.s32 = SAI_PACKET_TRIM_DSCP_RESOLUTION_MODE_FROM_TC;
        return attr;
    }

    sai_attribute_t dscpValue(sai_uint8_t value)
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_VALUE);
        attr.value.u8 = value;
        return attr;
    }

    sai_attribute_t tcValue(sai_uint8_t value)
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_TC_VALUE);
        attr.value.u8 = value;
        return attr;
    }

    sai_attribute_t queueModeStatic()
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_RESOLUTION_MODE);
        attr.value.s32 = SAI_PACKET_TRIM_QUEUE_RESOLUTION_MODE_STATIC;
        return attr;
    }

    sai_attribute_t queueModeDynamic()
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_RESOLUTION_MODE);
        attr.value.s32 = SAI_PACKET_TRIM_QUEUE_RESOLUTION_MODE_DYNAMIC;
        return attr;
    }

    sai_attribute_t queueIndex(sai_uint8_t value)
    {
        auto attr = trimAttr(SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_INDEX);
        attr.value.u8 = value;
        return attr;
    }

    // Serializes the writes through SAI metadata, which picks the value member by attribute id:
    // "[SAI_SWITCH_ATTR_PACKET_TRIM_SIZE=256, ...]". Two write lists are equal when their strings are equal
    std::string toString(const TrimSaiWrites &writes)
    {
        std::vector<std::string> strList;

        for (const auto &attr : writes)
        {
            auto meta = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_SWITCH, attr.id);

            strList.push_back((meta != nullptr) ?
                sai_serialize_attr_id(*meta) + "=" + sai_serialize_attr_value(*meta, attr) :
                "unknown attribute " + std::to_string(attr.id));
        }

        return swss::join(", ", '[', ']', strList.cbegin(), strList.cend());
    }

    // SAI hook: records every trimming attribute write and can fail the next write of one attribute

    sai_switch_api_t ut_sai_switch_api;
    sai_switch_api_t *pold_sai_switch_api = nullptr;

    TrimSaiWrites _ut_trim_sai_writes;
    int _ut_trim_fail_once_attr = -1;

    sai_status_t _ut_stub_sai_set_switch_attribute(
        _In_ sai_object_id_t switch_id,
        _In_ const sai_attribute_t *attr)
    {
        switch (attr->id)
        {
        case SAI_SWITCH_ATTR_PACKET_TRIM_SIZE:
        case SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_RESOLUTION_MODE:
        case SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_VALUE:
        case SAI_SWITCH_ATTR_PACKET_TRIM_TC_VALUE:
        case SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_RESOLUTION_MODE:
        case SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_INDEX:
            break;
        default:
            return pold_sai_switch_api->set_switch_attribute(switch_id, attr);
        }

        _ut_trim_sai_writes.push_back(*attr);

        if (_ut_trim_fail_once_attr == static_cast<int>(attr->id))
        {
            _ut_trim_fail_once_attr = -1;
            return SAI_STATUS_FAILURE;
        }

        return SAI_STATUS_SUCCESS;
    }

    // Base fixture for all switch trimming tests. Each group below derives its own fixture from it,
    // so every group starts from the same switch state.
    class SwitchTrimmingTest : public ::testing::Test
    {
    protected:
        // Called by gtest before each test, on a new fixture instance for every TEST_F. Creates the
        // VS switch, installs the SAI set hook, creates SwitchOrch with the SWITCH_TRIMMING table
        // and sets the trimming capabilities. Every test starts with an empty trimming cache, an
        // empty SAI write record and full capabilities
        void SetUp() override
        {
            m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
            m_config_db = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);

            std::map<std::string, std::string> profile = {
                { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
            };

            ut_helper::initSaiApi(profile);

            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            auto status = sai_switch_api->create_switch(&gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            ut_sai_switch_api = *sai_switch_api;
            pold_sai_switch_api = sai_switch_api;
            ut_sai_switch_api.set_switch_attribute = _ut_stub_sai_set_switch_attribute;
            sai_switch_api = &ut_sai_switch_api;

            TableConnector stateDbSwitchTable(m_state_db.get(), STATE_SWITCH_CAPABILITY_TABLE_NAME);
            TableConnector confSwitchTrimming(m_config_db.get(), CFG_SWITCH_TRIMMING_TABLE_NAME);

            std::vector<TableConnector> switchTables = { confSwitchTrimming };

            ASSERT_EQ(gSwitchOrch, nullptr);
            gSwitchOrch = new SwitchOrch(m_app_db.get(), switchTables, stateDbSwitchTable);

            setTrimmingCapabilities();

            _ut_trim_sai_writes.clear();
            _ut_trim_fail_once_attr = -1;
        }

        // Called by gtest after each test, also when the test or SetUp failed: deletes SwitchOrch,
        // removes the SAI set hook and the VS switch, and clears the mock databases
        void TearDown() override
        {
            ::testing_db::reset();

            gDirectory.m_values.clear();

            delete gSwitchOrch;
            gSwitchOrch = nullptr;

            if (pold_sai_switch_api != nullptr)
            {
                sai_switch_api = pold_sai_switch_api;
                pold_sai_switch_api = nullptr;
            }

            ut_helper::uninitSaiApi();
        }

        // Called from SetUp: all trimming attributes settable, both modes of each resolution
        // attribute, 8 TCs and 8 unicast queues. Overrides what SwitchOrch queried from the VS switch
        void setTrimmingCapabilities()
        {
            auto &trimCap = gSwitchOrch->trimCap.trimCap;

            trimCap.size.isAttrSupported = true;

            trimCap.dscp.mode.mSet = {
                SAI_PACKET_TRIM_DSCP_RESOLUTION_MODE_DSCP_VALUE,
                SAI_PACKET_TRIM_DSCP_RESOLUTION_MODE_FROM_TC
            };
            trimCap.dscp.mode.isDscpValueModeSupported = true;
            trimCap.dscp.mode.isFromTcModeSupported = true;
            trimCap.dscp.mode.isEnumSupported = true;
            trimCap.dscp.mode.isAttrSupported = true;
            trimCap.dscp.isAttrSupported = true;

            trimCap.tc.isAttrSupported = true;

            trimCap.queue.mode.mSet = {
                SAI_PACKET_TRIM_QUEUE_RESOLUTION_MODE_STATIC,
                SAI_PACKET_TRIM_QUEUE_RESOLUTION_MODE_DYNAMIC
            };
            trimCap.queue.mode.isStaticModeSupported = true;
            trimCap.queue.mode.isEnumSupported = true;
            trimCap.queue.mode.isAttrSupported = true;
            trimCap.queue.index.isAttrSupported = true;

            auto &genCap = gSwitchOrch->trimCap.genCap;

            genCap.tcNum.value = 8;
            genCap.tcNum.isAttrSupported = true;
            genCap.uqNum.value = 8;
            genCap.uqNum.isAttrSupported = true;
        }

        // Makes the switch support only the symmetric DSCP mode, so a dscp_value "from-tc" is refused
        void disableFromTcCapability()
        {
            auto &dscpMode = gSwitchOrch->trimCap.trimCap.dscp.mode;

            dscpMode.mSet = { SAI_PACKET_TRIM_DSCP_RESOLUTION_MODE_DSCP_VALUE };
            dscpMode.isFromTcModeSupported = false;
        }

        // Makes the next SAI write of this attribute fail; the write is still recorded.
        // Later writes of the attribute succeed again
        void failNextSaiWrite(sai_attr_id_t attrId)
        {
            _ut_trim_fail_once_attr = static_cast<int>(attrId);
        }

        // accepted() / refused(): apply a SWITCH_TRIMMING|GLOBAL SET with these fields the way
        // doCfgSwitchTrimmingTableTask does (parse, then set), and check that the SET is accepted
        // or refused and caused exactly these SAI writes, in this order. Used with EXPECT_TRUE
        ::testing::AssertionResult accepted(const FieldValues &fvs, const TrimSaiWrites &expectedWrites)
        {
            return checkSet(fvs, true, expectedWrites);
        }

        ::testing::AssertionResult refused(const FieldValues &fvs, const TrimSaiWrites &expectedWrites)
        {
            return checkSet(fvs, false, expectedWrites);
        }

        // Sends a SET or DEL through the CONFIG_DB consumer, the same path as a real configuration
        // change, and checks that the task is consumed: a refused SET or DEL is not retried.
        // The result is not visible on this path: check the SAI writes with saiWritesAre().
        // Used with ASSERT_TRUE
        ::testing::AssertionResult pushToConfigDb(const std::string &op, const FieldValues &fvs = {})
        {
            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({ "GLOBAL", op, fvs });

            auto consumer = dynamic_cast<Consumer *>(gSwitchOrch->getExecutor(CFG_SWITCH_TRIMMING_TABLE_NAME));

            if (consumer == nullptr)
            {
                return ::testing::AssertionFailure() << "no consumer for " << CFG_SWITCH_TRIMMING_TABLE_NAME;
            }

            consumer->addToSync(entries);
            static_cast<Orch *>(gSwitchOrch)->doTask();

            if (!consumer->m_toSync.empty())
            {
                return ::testing::AssertionFailure() << op << " task is not consumed";
            }

            return ::testing::AssertionSuccess();
        }

        // Checks the SAI writes made since the last check, in order. Used with EXPECT_TRUE
        ::testing::AssertionResult saiWritesAre(const TrimSaiWrites &expectedWrites)
        {
            auto writes = toString(takeSaiWrites());
            auto expected = toString(expectedWrites);

            if (writes != expected)
            {
                return ::testing::AssertionFailure()
                    << "expected SAI writes " << expected << ", got " << writes;
            }

            return ::testing::AssertionSuccess();
        }

        // Checks the TC as configured in CONFIG_DB, which SAI gets only in asymmetric DSCP mode.
        // Used with EXPECT_TRUE
        ::testing::AssertionResult configuredTcIs(sai_uint8_t value)
        {
            const auto &tc = gSwitchOrch->trimHlpr.getConfig().tc.cache;

            if (!tc.is_set)
            {
                return ::testing::AssertionFailure() << "configured TC is not set";
            }

            if (tc.value != value)
            {
                return ::testing::AssertionFailure()
                    << "configured TC is " << static_cast<unsigned>(tc.value) << ", expected " << static_cast<unsigned>(value);
            }

            return ::testing::AssertionSuccess();
        }

    private:
        // Returns the recorded SAI writes and clears the record, so each check sees only new writes
        TrimSaiWrites takeSaiWrites()
        {
            auto writes = _ut_trim_sai_writes;
            _ut_trim_sai_writes.clear();
            return writes;
        }

        // Common part of accepted() and refused()
        ::testing::AssertionResult checkSet(const FieldValues &fvs, bool expectedResult, const TrimSaiWrites &expectedWrites)
        {
            SwitchTrimming trim;

            for (const auto &fv : fvs)
            {
                trim.fieldValueMap[fvField(fv)] = fvValue(fv);
            }

            if (!gSwitchOrch->trimHlpr.parseTrimConfig(trim))
            {
                return ::testing::AssertionFailure() << "failed to parse switch trimming configuration";
            }

            auto result = gSwitchOrch->setSwitchTrimming(trim);
            auto writes = toString(takeSaiWrites());
            auto expected = toString(expectedWrites);

            if ((result != expectedResult) || (writes != expected))
            {
                return ::testing::AssertionFailure()
                    << "expected " << (expectedResult ? "accepted" : "refused")
                    << " with SAI writes " << expected
                    << ", got " << (result ? "accepted" : "refused")
                    << " with SAI writes " << writes;
            }

            return ::testing::AssertionSuccess();
        }

        std::shared_ptr<swss::DBConnector> m_app_db;
        std::shared_ptr<swss::DBConnector> m_config_db;
        std::shared_ptr<swss::DBConnector> m_state_db;
    };

    /*
     * ============================================================================================
     * Refused SET: fields written before the refusal are recorded
     * ============================================================================================
     *
     * The fields are handled in a fixed order: size, DSCP mode, DSCP value, TC, queue mode,
     * queue index. A refusal stops the SET, but the fields before it are already in SAI. The
     * cache must record each of them right after its write, otherwise a later SET that asks for
     * the previous value is skipped and SAI keeps a stale value.
     */
    class SwitchTrimmingRefusedSetTest : public SwitchTrimmingTest {};

    // Refused at the TC removal: once tc_value is configured, a SET without it is refused.
    // The size and DSCP fields come before the TC, so they are already written when the SET is
    // refused. The first refused SET changes the size from 4084 to 256, so the next SET asking
    // for 4084 must write it again. The steps go through CONFIG_DB, including a DEL.
    TEST_F(SwitchTrimmingRefusedSetTest, RefusalAtTcRemoval)
    {
        // Step 1: asymmetric configuration, all fields written
        ASSERT_TRUE(pushToConfigDb(SET_COMMAND, {
            { "size", "4084" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" }
        }));
        EXPECT_TRUE(saiWritesAre({ trimSize(4084), dscpModeAsymmetric(), tcValue(4), queueModeStatic(), queueIndex(3) }));

        // Step 2: DEL is refused, nothing written
        ASSERT_TRUE(pushToConfigDb(DEL_COMMAND));
        EXPECT_TRUE(saiWritesAre({}));

        // Step 3: symmetric without tc_value: size, DSCP mode and DSCP value written, then refused
        ASSERT_TRUE(pushToConfigDb(SET_COMMAND, {
            { "size", "256" }, { "dscp_value", "48" }, { "queue_index", "6" }
        }));
        EXPECT_TRUE(saiWritesAre({ trimSize(256), dscpModeSymmetric(), dscpValue(48) }));

        // Step 4: symmetric without tc_value again: size 4084 written back, then refused
        ASSERT_TRUE(pushToConfigDb(SET_COMMAND, {
            { "size", "4084" }, { "dscp_value", "63" }, { "queue_index", "3" }
        }));
        EXPECT_TRUE(saiWritesAre({ trimSize(4084), dscpValue(63) }));
    }

    // Refused at the queue index (out of range): size and DSCP value are already written.
    // Asking for the previous values again writes them back.
    TEST_F(SwitchTrimmingRefusedSetTest, RefusalAtQueueIndex)
    {
        // Step 1: initial symmetric configuration
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: queue index 99 is out of range: refused after size and DSCP value
        EXPECT_TRUE(refused({ { "size", "300" }, { "dscp_value", "20" }, { "queue_index", "99" } },
                            { trimSize(300), dscpValue(20) }));

        // Step 3: the previous configuration again: size and DSCP value written back
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpValue(10) }));
    }

    // Refused at the DSCP mode (FROM_TC not supported): the size is already written.
    TEST_F(SwitchTrimmingRefusedSetTest, RefusalAtDscpMode)
    {
        disableFromTcCapability();

        // Step 1: initial symmetric configuration
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: from-tc is not supported: refused after size
        EXPECT_TRUE(refused({ { "size", "300" }, { "dscp_value", "from-tc" }, { "queue_index", "3" } },
                            { trimSize(300) }));

        // Step 3: the previous configuration again: size written back
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256) }));
    }

    // Refused at the TC (out of range): size and DSCP mode are already written.
    TEST_F(SwitchTrimmingRefusedSetTest, RefusalAtTc)
    {
        // Step 1: initial symmetric configuration
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: TC 10 is out of range (8 TCs): refused after size and DSCP mode
        EXPECT_TRUE(refused({ { "size", "300" }, { "dscp_value", "from-tc" }, { "tc_value", "10" }, { "queue_index", "3" } },
                            { trimSize(300), dscpModeAsymmetric() }));

        // Step 3: asymmetric with a valid TC: size written back, DSCP mode already in SAI
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { trimSize(256), tcValue(4) }));
    }

    /*
     * ============================================================================================
     * Initial and unchanged configuration
     * ============================================================================================
     *
     * The cache starts empty, so the first value of every field reaches SAI, even when it equals
     * the SAI default. After that, a field is written only when its value changes.
     */
    class SwitchTrimmingFirstSetTest : public SwitchTrimmingTest {};

    // Symmetric configuration with values equal to the SAI defaults: every field is written.
    TEST_F(SwitchTrimmingFirstSetTest, SymmetricConfigIsFullyWritten)
    {
        EXPECT_TRUE(accepted({ { "size", "128" }, { "dscp_value", "0" }, { "queue_index", "0" } },
                             { trimSize(128), dscpModeSymmetric(), dscpValue(0), queueModeStatic(), queueIndex(0) }));
    }

    // Asymmetric configuration with TC 0 (the SAI default): every field is written, TC included.
    TEST_F(SwitchTrimmingFirstSetTest, AsymmetricConfigIsFullyWritten)
    {
        EXPECT_TRUE(accepted({ { "size", "128" }, { "dscp_value", "from-tc" }, { "tc_value", "0" }, { "queue_index", "0" } },
                             { trimSize(128), dscpModeAsymmetric(), tcValue(0), queueModeStatic(), queueIndex(0) }));
    }

    // The same configuration twice: the second SET writes nothing.
    TEST_F(SwitchTrimmingFirstSetTest, UnchangedConfigIsNotWritten)
    {
        // Step 1: initial configuration
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: the same configuration: nothing written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             {}));
    }

    /*
     * ============================================================================================
     * TC in symmetric and asymmetric DSCP mode
     * ============================================================================================
     *
     * SAI uses TC_VALUE only in asymmetric mode (dscp_value "from-tc"), and a vendor may refuse
     * it in symmetric mode. In symmetric mode the TC is therefore only kept as configured, and it
     * is written when the mode becomes asymmetric. The cache keeps two values: the TC in SAI,
     * compared like every other field, and the configured TC. The TC range is checked in both
     * modes, when the configured TC changes.
     */
    class SwitchTrimmingTcTest : public SwitchTrimmingTest {};

    // In symmetric mode the TC is kept as configured and never written.
    TEST_F(SwitchTrimmingTcTest, TcIsNotWrittenInSymmetricMode)
    {
        // Step 1: symmetric with TC 5: no TC write
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "5" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));
        EXPECT_TRUE(configuredTcIs(5));

        // Step 2: TC changed to 6: still no TC write
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "6" }, { "queue_index", "3" } },
                             {}));
        EXPECT_TRUE(configuredTcIs(6));
    }

    // A TC configured in symmetric mode is written on the switch to asymmetric mode.
    TEST_F(SwitchTrimmingTcTest, SymmetricTcIsWrittenOnSwitchToAsymmetric)
    {
        // Step 1: symmetric with TC 5: no TC write
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "5" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: asymmetric with the same TC: TC written for the first time
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "5" }, { "queue_index", "3" } },
                             { dscpModeAsymmetric(), tcValue(5) }));
    }

    // A TC already in SAI is not written again when asymmetric mode comes back.
    TEST_F(SwitchTrimmingTcTest, TcInSaiIsNotWrittenAgain)
    {
        // Step 1: asymmetric with TC 4
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeAsymmetric(), tcValue(4), queueModeStatic(), queueIndex(3) }));

        // Step 2: symmetric with the same TC
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { dscpModeSymmetric(), dscpValue(10) }));

        // Step 3: asymmetric with the same TC: only the DSCP mode written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { dscpModeAsymmetric() }));
    }

    // The configured TC follows the asymmetric configuration even when SAI already holds the TC
    // and nothing is written, so it never keeps a stale value from symmetric mode.
    TEST_F(SwitchTrimmingTcTest, ConfiguredTcFollowsAsymmetricConfig)
    {
        // Step 1: asymmetric with TC 4
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeAsymmetric(), tcValue(4), queueModeStatic(), queueIndex(3) }));

        // Step 2: symmetric with TC 5: configured TC 5, SAI keeps TC 4
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "5" }, { "queue_index", "3" } },
                             { dscpModeSymmetric(), dscpValue(10) }));
        EXPECT_TRUE(configuredTcIs(5));

        // Step 3: asymmetric with TC 4: no TC write (already in SAI), configured TC back to 4
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { dscpModeAsymmetric() }));
        EXPECT_TRUE(configuredTcIs(4));
    }

    // A new TC in asymmetric mode is written.
    TEST_F(SwitchTrimmingTcTest, NewTcIsWrittenInAsymmetricMode)
    {
        // Step 1: asymmetric with TC 4
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeAsymmetric(), tcValue(4), queueModeStatic(), queueIndex(3) }));

        // Step 2: TC changed to 6
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "6" }, { "queue_index", "3" } },
                             { tcValue(6) }));
    }

    // The TC range is checked in symmetric mode too, although the TC is not written there: an
    // out-of-range TC is refused when it is configured, not later on the switch to asymmetric mode.
    TEST_F(SwitchTrimmingTcTest, TcRangeIsCheckedInSymmetricMode)
    {
        // Step 1: symmetric with TC 10 (8 TCs): refused after size and DSCP, TC 10 not kept
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "10" }, { "queue_index", "3" } },
                            { trimSize(256), dscpModeSymmetric(), dscpValue(10) }));
        EXPECT_FALSE(configuredTcIs(10));

        // Step 2: symmetric with a valid TC: accepted, TC kept, queue fields written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "5" }, { "queue_index", "3" } },
                             { queueModeStatic(), queueIndex(3) }));
        EXPECT_TRUE(configuredTcIs(5));
    }

    // The TC range is checked in asymmetric mode before the TC write: an out-of-range TC is refused
    // and the TC in SAI is kept.
    TEST_F(SwitchTrimmingTcTest, TcRangeIsCheckedInAsymmetricMode)
    {
        // Step 1: asymmetric with TC 4
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeAsymmetric(), tcValue(4), queueModeStatic(), queueIndex(3) }));

        // Step 2: TC 10 is out of range (8 TCs): refused, nothing written, TC 4 kept
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "10" }, { "queue_index", "3" } },
                            {}));
        EXPECT_TRUE(configuredTcIs(4));
    }

    /*
     * ============================================================================================
     * Removal is not supported
     * ============================================================================================
     *
     * There is no SAI API to restore a vendor default, so a field cannot be removed once it was
     * configured, in any mode, and DEL is refused. A field that never reached SAI can be omitted:
     * the switch still has the vendor default.
     */
    class SwitchTrimmingRemovalTest : public SwitchTrimmingTest {};

    // DEL is refused and changes nothing.
    TEST_F(SwitchTrimmingRemovalTest, DelIsRefused)
    {
        // Step 1: initial configuration
        ASSERT_TRUE(pushToConfigDb(SET_COMMAND, { { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } }));
        EXPECT_TRUE(saiWritesAre({ trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: DEL: nothing written
        ASSERT_TRUE(pushToConfigDb(DEL_COMMAND));
        EXPECT_TRUE(saiWritesAre({}));

        // Step 3: the same configuration: nothing written, the cache is unchanged
        ASSERT_TRUE(pushToConfigDb(SET_COMMAND, { { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } }));
        EXPECT_TRUE(saiWritesAre({}));
    }

    // Removing the size is refused before anything is written.
    TEST_F(SwitchTrimmingRemovalTest, SizeRemovalIsRefused)
    {
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        EXPECT_TRUE(refused({ { "dscp_value", "10" }, { "queue_index", "3" } },
                            {}));
    }

    // Removing dscp_value is refused after the size.
    TEST_F(SwitchTrimmingRemovalTest, DscpRemovalIsRefused)
    {
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        EXPECT_TRUE(refused({ { "size", "300" }, { "queue_index", "3" } },
                            { trimSize(300) }));
    }

    // Removing queue_index is refused.
    TEST_F(SwitchTrimmingRemovalTest, QueueRemovalIsRefused)
    {
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "10" } },
                            {}));
    }

    // A TC configured only in symmetric mode never reached SAI, yet it cannot be removed, neither
    // by an asymmetric nor by a symmetric SET.
    TEST_F(SwitchTrimmingRemovalTest, TcConfiguredInSymmetricModeCannotBeRemoved)
    {
        // Step 1: symmetric with TC 5: TC kept as configured only
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "tc_value", "5" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: asymmetric without tc_value: refused after the DSCP mode
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "from-tc" }, { "queue_index", "3" } },
                            { dscpModeAsymmetric() }));

        // Step 3: symmetric without tc_value: refused after the DSCP mode
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                            { dscpModeSymmetric() }));
    }

    // A TC written in asymmetric mode cannot be removed by a symmetric SET.
    TEST_F(SwitchTrimmingRemovalTest, TcWrittenInAsymmetricModeCannotBeRemoved)
    {
        // Step 1: asymmetric with TC 4
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeAsymmetric(), tcValue(4), queueModeStatic(), queueIndex(3) }));

        // Step 2: symmetric without tc_value: refused after the DSCP mode and value
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                            { dscpModeSymmetric(), dscpValue(10) }));
    }

    // Asymmetric mode without any tc_value is a valid configuration: SAI uses its default TC.
    TEST_F(SwitchTrimmingRemovalTest, AsymmetricModeWithoutTcIsAccepted)
    {
        // Step 1: asymmetric without tc_value
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeAsymmetric(), queueModeStatic(), queueIndex(3) }));

        // Step 2: symmetric, then asymmetric again, still without tc_value
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { dscpModeSymmetric(), dscpValue(10) }));
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "queue_index", "3" } },
                             { dscpModeAsymmetric() }));
    }

    // A field refused before it reached SAI may be omitted later, and lands when sent again.
    TEST_F(SwitchTrimmingRemovalTest, FieldNeverWrittenCanBeOmitted)
    {
        // Step 1: TC 10 is out of range: refused after size and DSCP mode, TC never written
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "10" }, { "queue_index", "3" } },
                            { trimSize(256), dscpModeAsymmetric() }));

        // Step 2: without tc_value: accepted, the queue fields are written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "queue_index", "3" } },
                             { queueModeStatic(), queueIndex(3) }));

        // Step 3: with a valid TC: written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { tcValue(4) }));
    }

    /*
     * ============================================================================================
     * Values kept across mode switches
     * ============================================================================================
     *
     * The DSCP value is sent only in symmetric mode and the queue index only in static mode. The
     * cache keeps the last written value while the other mode is active, so it is not written
     * again when the mode comes back.
     */
    class SwitchTrimmingModeSwitchTest : public SwitchTrimmingTest {};

    // The DSCP value is kept while asymmetric mode is active.
    TEST_F(SwitchTrimmingModeSwitchTest, DscpValueIsKeptAcrossAsymmetricMode)
    {
        // Step 1: symmetric with DSCP 10
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: asymmetric
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "queue_index", "3" } },
                             { dscpModeAsymmetric() }));

        // Step 3: symmetric with the same DSCP: only the DSCP mode written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { dscpModeSymmetric() }));

        // Step 4: a new DSCP: written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "11" }, { "queue_index", "3" } },
                             { dscpValue(11) }));
    }

    // The queue index is kept while dynamic queue mode is active.
    TEST_F(SwitchTrimmingModeSwitchTest, QueueIndexIsKeptAcrossDynamicMode)
    {
        // Step 1: static with queue 3
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        // Step 2: dynamic
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "dynamic" } },
                             { queueModeDynamic() }));

        // Step 3: static with the same queue: only the queue mode written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { queueModeStatic() }));

        // Step 4: a new queue: written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "4" } },
                             { queueIndex(4) }));
    }

    /*
     * ============================================================================================
     * SAI write failures
     * ============================================================================================
     *
     * A failed SAI write is not recorded in the cache, so sending the same configuration again
     * retries it.
     */
    class SwitchTrimmingSaiFailureTest : public SwitchTrimmingTest {};

    // The size write fails: nothing else is written, and the next SET retries the size.
    TEST_F(SwitchTrimmingSaiFailureTest, FailedSizeWriteIsRetried)
    {
        failNextSaiWrite(SAI_SWITCH_ATTR_PACKET_TRIM_SIZE);

        // Step 1: the size write fails: refused
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                            { trimSize(256) }));

        // Step 2: the same configuration: size retried, all fields written
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));
    }

    // The DSCP mode write fails on the switch to asymmetric mode: the next SET retries it.
    TEST_F(SwitchTrimmingSaiFailureTest, FailedDscpModeWriteIsRetried)
    {
        // Step 1: initial symmetric configuration
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "10" }, { "queue_index", "3" } },
                             { trimSize(256), dscpModeSymmetric(), dscpValue(10), queueModeStatic(), queueIndex(3) }));

        failNextSaiWrite(SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_RESOLUTION_MODE);

        // Step 2: asymmetric: the DSCP mode write fails: refused
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                            { dscpModeAsymmetric() }));

        // Step 3: the same configuration: DSCP mode retried, then the TC
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { dscpModeAsymmetric(), tcValue(4) }));
    }

    // The TC write fails: the next SET retries the TC.
    TEST_F(SwitchTrimmingSaiFailureTest, FailedTcWriteIsRetried)
    {
        failNextSaiWrite(SAI_SWITCH_ATTR_PACKET_TRIM_TC_VALUE);

        // Step 1: the TC write fails: refused after size and DSCP mode
        EXPECT_TRUE(refused({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                            { trimSize(256), dscpModeAsymmetric(), tcValue(4) }));

        // Step 2: the same configuration: TC retried, then the queue fields
        EXPECT_TRUE(accepted({ { "size", "256" }, { "dscp_value", "from-tc" }, { "tc_value", "4" }, { "queue_index", "3" } },
                             { tcValue(4), queueModeStatic(), queueIndex(3) }));
    }
}
