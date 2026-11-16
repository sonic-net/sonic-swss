// Make selected privates visible for unit testing
#define private public
#include "directory.h"
#undef private

#define protected public
#include "orch.h"
#undef protected

#define private public
#include "switchorch.h"
#undef private

#include "portsorch.h"
#define private public
#include "mirrororch.h"
#undef private

#include "saispy.h"
#include "mock_orch_test.h"
#include "mirrororch_sample_port_sai_wrap.h"
#include "mock_sai_capability_wrap.h"

#include <arpa/inet.h>
#include <algorithm>
#include <cstring>

extern sai_mirror_api_t *sai_mirror_api;

namespace mirrororch_test
{
    using namespace mock_orch_test;

    class MirrorOrchTest : public MockOrchTest
    {
    protected:
        // createEntry publishes to STATE_DB, which outlives the fixture because
        // all tests share the same Redis instance. Drop both the cache entry
        // and the STATE_DB key the way deleteEntry would.
        void eraseCreatedSession(const string& key)
        {
            gMirrorOrch->m_syncdMirrors.erase(key);
            swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME).del(key);
        }
    };

    TEST_F(MirrorOrchTest, RejectsIngressWhenUnsupported)
    {
        // Ensure environment initialized by MockOrchTest
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        // Force ingress unsupported and egress supported
        gSwitchOrch->m_portIngressMirrorSupported = false;
        gSwitchOrch->m_portEgressMirrorSupported = true;

        Port dummyPort; // Unused due to early return
        auto ret = gMirrorOrch->setUnsetPortMirror(dummyPort, /*ingress*/ true, /*set*/ true, /*sessionId*/ SAI_NULL_OBJECT_ID);
        ASSERT_FALSE(ret);
    }

    TEST_F(MirrorOrchTest, RejectsEgressWhenUnsupported)
    {
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        // Force egress unsupported and ingress supported
        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portEgressMirrorSupported = false;

        Port dummyPort; // Unused due to early return
        auto ret = gMirrorOrch->setUnsetPortMirror(dummyPort, /*ingress*/ false, /*set*/ true, /*sessionId*/ SAI_NULL_OBJECT_ID);
        ASSERT_FALSE(ret);
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsSampledWhenUnsupported)
    {
        // Verify createEntry rejects sample_rate > 0 when platform does not
        // advertise PORT_INGRESS_SAMPLE_MIRROR capability.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portIngressSampleMirrorSupported = false;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;
        gSwitchOrch->m_samplepacketTruncationSupported = true;

        std::vector<swss::FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x88be");
        data.emplace_back("dscp", "0");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("src_port", "Ethernet0");
        data.emplace_back("direction", "RX");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("test_reject_sampled", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);

        // No session should have been registered
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.count("test_reject_sampled"), (size_t)0);
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsTruncationWhenUnsupported)
    {
        // Verify createEntry rejects truncate_size > 0 when platform does not
        // advertise SAMPLEPACKET_TRUNCATION capability.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_samplepacketTruncationSupported = false;

        std::vector<swss::FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x88be");
        data.emplace_back("dscp", "0");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("src_port", "Ethernet0");
        data.emplace_back("direction", "RX");
        data.emplace_back("sample_rate", "50000");
        data.emplace_back("truncate_size", "128");

        auto status = gMirrorOrch->createEntry("test_reject_trunc", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);

        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.count("test_reject_trunc"), (size_t)0);
    }

    TEST_F(MirrorOrchTest, RemoveSamplePacketHandlesNullOid)
    {
        // Verify removeSamplePacket handles NULL samplepacketId gracefully
        ASSERT_NE(gMirrorOrch, nullptr);

        MirrorEntry entry("");
        entry.samplepacketId = SAI_NULL_OBJECT_ID;

        bool ret = gMirrorOrch->removeSamplePacket("test_session", entry);
        ASSERT_TRUE(ret);
        ASSERT_EQ(entry.samplepacketId, SAI_NULL_OBJECT_ID);
    }

    TEST_F(MirrorOrchTest, MirrorEntryDefaultValues)
    {
        // Verify MirrorEntry initializes new fields correctly
        MirrorEntry entry("");
        ASSERT_EQ(entry.sample_rate, (uint32_t)0);
        ASSERT_EQ(entry.truncate_size, (uint32_t)0);
        ASSERT_EQ(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        ASSERT_TRUE(entry.label.empty());
    }

    TEST_F(MirrorOrchTest, CreateEntryRetriesWhenPolicerMissing)
    {
        // policer field is accepted at parse time regardless of existence.
        // The missing-policer check runs after validation and before cache
        // insert so a retry does not leave a session in m_syncdMirrors.
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("policer", "nonexistent_policer");

        ASSERT_EQ(gMirrorOrch->createEntry("missing_policer_session", data),
                  task_process_status::task_need_retry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("missing_policer_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryTruncateWithoutSampleRateDefaultsRateToOne)
    {
        // Truncation implies sampled mirroring. When truncate_size is configured
        // without an explicit sample_rate, createEntry must default the rate to 1
        // (sample every packet).
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = false;
        gSwitchOrch->m_samplepacketTruncationSupported = true;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x8949");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("direction", "RX");
        data.emplace_back("truncate_size", "128");

        auto status = gMirrorOrch->createEntry("truncate_default_session", data);
        ASSERT_EQ(status, task_process_status::task_success);

        ASSERT_TRUE(gMirrorOrch->sessionExists("truncate_default_session"));
        auto& session = gMirrorOrch->m_syncdMirrors.find("truncate_default_session")->second;
        ASSERT_EQ(session.sample_rate, (uint32_t)1);
        ASSERT_EQ(session.truncate_size, (uint32_t)128);

        // Cleanup
        gMirrorOrch->m_syncdMirrors.erase("truncate_default_session");
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsTruncateWithoutDirection)
    {
        // After defaulting the sample rate to 1, the session is sampled and must
        // still carry an explicit direction. Truncation configured without a
        // direction is therefore rejected.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;
        gSwitchOrch->m_samplepacketTruncationSupported = true;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("truncate_size", "128");

        auto status = gMirrorOrch->createEntry("truncate_nodir_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("truncate_nodir_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsTruncateDefaultedWhenTruncationUnsupported)
    {
        // Defaulting the sample rate to 1 must not bypass the truncation
        // capability gate: a truncate-only session with a valid direction and
        // sample-mirror capability is still rejected when the platform does not
        // advertise SAMPLEPACKET_TRUNCATION support.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = false;
        gSwitchOrch->m_samplepacketTruncationSupported = false;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("direction", "RX");
        data.emplace_back("truncate_size", "128");

        auto status = gMirrorOrch->createEntry("truncate_nocap_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("truncate_nocap_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsNonNumericSampleRate)
    {
        // A non-numeric sample_rate cannot be parsed by to_uint and must be
        // rejected.
        ASSERT_NE(gMirrorOrch, nullptr);

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("direction", "RX");
        data.emplace_back("sample_rate", "not_a_number");

        auto status = gMirrorOrch->createEntry("bad_rate_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("bad_rate_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsNonNumericTruncateSize)
    {
        // A non-numeric truncate_size cannot be parsed by to_uint and must be
        // rejected.
        ASSERT_NE(gMirrorOrch, nullptr);

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("direction", "RX");
        data.emplace_back("truncate_size", "not_a_number");

        auto status = gMirrorOrch->createEntry("bad_truncate_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("bad_truncate_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryWithSampleRate)
    {
        // Verify createEntry correctly parses sample_rate and truncate_size.
        // RX needs only the ingress sample-mirror capability.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = false;
        gSwitchOrch->m_samplepacketTruncationSupported = true;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x8949");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("direction", "RX");
        data.emplace_back("sample_rate", "50000");
        data.emplace_back("truncate_size", "128");

        auto status = gMirrorOrch->createEntry("sampled_session", data);
        ASSERT_EQ(status, task_process_status::task_success);

        // Verify session was created with correct values
        ASSERT_TRUE(gMirrorOrch->sessionExists("sampled_session"));
        auto& session = gMirrorOrch->m_syncdMirrors.find("sampled_session")->second;
        ASSERT_EQ(session.sample_rate, (uint32_t)50000);
        ASSERT_EQ(session.truncate_size, (uint32_t)128);
        ASSERT_EQ(session.type, "ERSPAN");

        // Cleanup
        gMirrorOrch->m_syncdMirrors.erase("sampled_session");
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsTxWhenEgressUnsupported)
    {
        // A TX sampled session needs the EGRESS sample-mirror capability;
        // reject when the platform only advertises the INGRESS capability.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = false;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("direction", "TX");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("tx_no_egress_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("tx_no_egress_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryAcceptsTxWhenEgressSupported)
    {
        // A TX sampled session is accepted when the EGRESS sample-mirror
        // capability is advertised.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = false;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;
        gSwitchOrch->m_samplepacketTruncationSupported = true;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x88be");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("direction", "TX");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("tx_egress_session", data);
        ASSERT_EQ(status, task_process_status::task_success);
        ASSERT_TRUE(gMirrorOrch->sessionExists("tx_egress_session"));
        gMirrorOrch->m_syncdMirrors.erase("tx_egress_session");
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsBothWhenIngressUnsupported)
    {
        // direction=BOTH binds both directions, so it requires BOTH the
        // ingress and egress capabilities; reject when ingress is missing.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = false;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("direction", "BOTH");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("both_no_ingress_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("both_no_ingress_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsBothWhenEgressUnsupported)
    {
        // direction=BOTH requires both capabilities; ingress passes the first
        // check, so this exercises the BOTH egress-capability branch.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = false;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("direction", "BOTH");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("both_no_egress_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("both_no_egress_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryAcceptsBothWhenBothSupported)
    {
        // direction=BOTH is accepted when both the ingress and egress
        // sample-mirror capabilities are advertised.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x88be");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("direction", "BOTH");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("both_supported_session", data);
        ASSERT_EQ(status, task_process_status::task_success);
        ASSERT_TRUE(gMirrorOrch->sessionExists("both_supported_session"));
        gMirrorOrch->m_syncdMirrors.erase("both_supported_session");
    }

    TEST_F(MirrorOrchTest, CreateEntryRejectsSampledEmptyDirection)
    {
        // A sampled session with no direction field is rejected outright.
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("empty_dir_session", data);
        ASSERT_EQ(status, task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("empty_dir_session"));
    }

    TEST_F(MirrorOrchTest, CreateEntryDuplicateRejected)
    {
        // A SET on an already-existing session is rejected as a duplicate;
        ASSERT_NE(gMirrorOrch, nullptr);

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x8949");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("direction", "RX");
        data.emplace_back("sample_rate", "50000");

        auto status = gMirrorOrch->createEntry("dup_session", data);
        ASSERT_EQ(status, task_process_status::task_success);

        // Re-applying the same key must be rejected, not updated.
        status = gMirrorOrch->createEntry("dup_session", data);
        ASSERT_EQ(status, task_process_status::task_duplicated);

        gMirrorOrch->m_syncdMirrors.erase("dup_session");
    }

    TEST_F(MirrorOrchTest, SampledPathPortBinding)
    {
        // Verify setUnsetPortMirror enters sampled path when sample_rate > 0
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portIngressSampleMirrorSupported = true;

        Port dummyPort;
        dummyPort.m_port_id = SAI_NULL_OBJECT_ID;

        auto ret = gMirrorOrch->setUnsetPortMirror(dummyPort, /*ingress*/ true, /*set*/ true,
                                        /*sessionId*/ SAI_NULL_OBJECT_ID,
                                        /*samplepacketId*/ (sai_object_id_t)0x1234,
                                        /*sample_rate*/ 50000);
        // SAI mock returns failure on null port OID - expected in mock environment
        ASSERT_FALSE(ret);
    }

    TEST_F(MirrorOrchTest, CreateSamplePacketWithTruncation)
    {
        // Verify createSamplePacket sets truncation attributes when supported
        ASSERT_NE(gSwitchOrch, nullptr);
        ASSERT_NE(gMirrorOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_samplepacketTruncationSupported = true;

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        entry.truncate_size = 128;

        gMirrorOrch->createSamplePacket("truncate_session", entry);
        // SAI mock may succeed or fail, but truncation path should be entered
        // truncate_size should remain 128 (not cleared) since truncation is supported
        ASSERT_EQ(entry.truncate_size, (uint32_t)128);
    }

    class MirrorOrchPortTest : public MirrorOrchTest
    {
        void ApplyInitialConfigs() override
        {
            Table port_table = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
            auto ports = ut_helper::getInitialSaiPorts();
            for (const auto &it : ports)
            {
                port_table.set(it.first, it.second);
            }
            port_table.set("PortConfigDone", { { "count", to_string(ports.size()) } });
            port_table.set("PortInitDone", { {} });

            gPortsOrch->addExistingData(&port_table);
            static_cast<Orch *>(gPortsOrch)->doTask();
        }
    };

    TEST_F(MirrorOrchTest, SetSessionStateHdelsClearedSampleRate)
    {
        // When sample_rate becomes 0, setSessionState must HDEL the field
        // from STATE_DB so consumers do not see a stale rate.
        ASSERT_NE(gMirrorOrch, nullptr);

        string key = "hdel_sample_rate_session";
        swss::Table stateTable(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME);
        stateTable.hset(key, "sample_rate", "50000");

        string seeded;
        ASSERT_TRUE(stateTable.hget(key, "sample_rate", seeded));
        ASSERT_EQ(seeded, "50000");

        MirrorEntry session("");
        session.type = "ERSPAN";
        session.sample_rate = 0;
        session.truncate_size = 0;

        gMirrorOrch->setSessionState(key, session, "sample_rate");

        string after;
        ASSERT_FALSE(stateTable.hget(key, "sample_rate", after));

        stateTable.del(key);
    }

    TEST_F(MirrorOrchTest, SetSessionStateHdelsClearedTruncateSize)
    {
        // When truncate_size becomes 0, setSessionState must HDEL the field
        // from STATE_DB so consumers do not see a stale size.
        ASSERT_NE(gMirrorOrch, nullptr);

        string key = "hdel_truncate_session";
        swss::Table stateTable(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME);
        stateTable.hset(key, "truncate_size", "128");

        string seeded;
        ASSERT_TRUE(stateTable.hget(key, "truncate_size", seeded));
        ASSERT_EQ(seeded, "128");

        MirrorEntry session("");
        session.type = "ERSPAN";
        session.sample_rate = 0;
        session.truncate_size = 0;

        gMirrorOrch->setSessionState(key, session, "truncate_size");

        string after;
        ASSERT_FALSE(stateTable.hget(key, "truncate_size", after));

        stateTable.del(key);
    }

    TEST_F(MirrorOrchTest, RemoveSamplePacketSuccess)
    {
        // Cover removeSamplePacket success path on a real (non-NULL) OID:
        // remove_samplepacket call, success branch, and OID reset.
        ASSERT_NE(gMirrorOrch, nullptr);

        MirrorEntry entry("");
        entry.type = "ERSPAN";
        entry.sample_rate = 50000;
        entry.truncate_size = 0;

        // createSamplePacket yields a real samplepacket OID from the VS switch.
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("rm_sp_session", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);

        // Exercise the real removal branch (non-NULL OID).
        ASSERT_TRUE(gMirrorOrch->removeSamplePacket("rm_sp_session", entry));
        ASSERT_EQ(entry.samplepacketId, SAI_NULL_OBJECT_ID);
    }

    // Build a real ERSPAN mirror-session OID (GRE protocol type 0x8949) bound to a real monitor port.
    static sai_object_id_t createErspanSessionOid(sai_object_id_t monitor_port_id)
    {
        std::vector<sai_attribute_t> attrs;
        sai_attribute_t attr;

        attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
        attr.value.oid = monitor_port_id;
        attrs.push_back(attr);

        attr.id = SAI_MIRROR_SESSION_ATTR_TYPE;
        attr.value.s32 = SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE;
        attrs.push_back(attr);

        attr.id = SAI_MIRROR_SESSION_ATTR_ERSPAN_ENCAPSULATION_TYPE;
        attr.value.s32 = SAI_ERSPAN_ENCAPSULATION_TYPE_MIRROR_L3_GRE_TUNNEL;
        attrs.push_back(attr);

        attr.id = SAI_MIRROR_SESSION_ATTR_IPHDR_VERSION;
        attr.value.u8 = 4;
        attrs.push_back(attr);

        attr.id = SAI_MIRROR_SESSION_ATTR_TOS;
        attr.value.u16 = 0;
        attrs.push_back(attr);

        attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
        attr.value.u8 = 64;
        attrs.push_back(attr);

        attr.id = SAI_MIRROR_SESSION_ATTR_SRC_IP_ADDRESS;
        attr.value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
        attr.value.ipaddr.addr.ip4 = htonl(0x0a000001); // 10.0.0.1
        attrs.push_back(attr);

        attr.id = SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS;
        attr.value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
        attr.value.ipaddr.addr.ip4 = htonl(0x0a000002); // 10.0.0.2
        attrs.push_back(attr);

        sai_mac_t src_mac = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        attr.id = SAI_MIRROR_SESSION_ATTR_SRC_MAC_ADDRESS;
        memcpy(attr.value.mac, src_mac, sizeof(sai_mac_t));
        attrs.push_back(attr);

        sai_mac_t dst_mac = {0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
        attr.id = SAI_MIRROR_SESSION_ATTR_DST_MAC_ADDRESS;
        memcpy(attr.value.mac, dst_mac, sizeof(sai_mac_t));
        attrs.push_back(attr);

        // Sampled-ERSPAN GRE protocol type per the test plan.
        attr.id = SAI_MIRROR_SESSION_ATTR_GRE_PROTOCOL_TYPE;
        attr.value.u16 = 0x8949;
        attrs.push_back(attr);

        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        EXPECT_NE(sai_mirror_api, nullptr);
        if (sai_mirror_api == nullptr) return SAI_NULL_OBJECT_ID;
        sai_status_t status = sai_mirror_api->create_mirror_session(
            &oid, gSwitchId, (uint32_t)attrs.size(), attrs.data());
        EXPECT_EQ(status, SAI_STATUS_SUCCESS);
        return oid;
    }

    // Read back the emulated SAMPLEPACKET_ENABLE attr for a port (via the SAI
    // wrap) so a test can assert which direction was actually programmed.
    static sai_object_id_t readSamplePacketEnable(sai_object_id_t port_id, sai_attr_id_t attr_id)
    {
        sai_attribute_t attr;
        attr.id = attr_id;
        attr.value.oid = SAI_NULL_OBJECT_ID;
        EXPECT_EQ(sai_port_api->get_port_attribute(port_id, 1, &attr), SAI_STATUS_SUCCESS);
        return attr.value.oid;
    }

    TEST_F(MirrorOrchPortTest, SampledMirrorPhyPortSetClear)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers setUnsetSampledMirrorOnPhyPort path for both set and clear
        // (SAMPLEPACKET_ENABLE + SAMPLE_MIRROR_SESSION bind, then reverse-order unbind).
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("phy_set_clear", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);

        // SET: SAMPLEPACKET_ENABLE first, then SAMPLE_MIRROR_SESSION.
        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Ingress, sessionOid, entry.samplepacketId));

        // CLEAR: SAMPLE_MIRROR_SESSION first, then SAMPLEPACKET_ENABLE.
        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ false, MirrorBindDirection::Ingress, sessionOid, entry.samplepacketId));

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, SampledMirrorPhyPortConflict)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers the samplepacket-conflict guard: a port already bound to a
        // different INGRESS_SAMPLEPACKET_ENABLE OID must reject the new bind.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry existing("");
        existing.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("conflict_existing", existing));
        MirrorEntry incoming("");
        incoming.sample_rate = 60000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("conflict_incoming", incoming));
        ASSERT_NE(existing.samplepacketId, incoming.samplepacketId);

        // Pre-bind a DIFFERENT samplepacket OID directly onto the port.
        sai_attribute_t pre;
        pre.id = SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE;
        pre.value.oid = existing.samplepacketId;
        ASSERT_EQ(sai_port_api->set_port_attribute(port.m_port_id, &pre), SAI_STATUS_SUCCESS);

        // Binding a different samplepacket must fail the conflict check.
        ASSERT_FALSE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Ingress, sessionOid, incoming.samplepacketId));

        // Cleanup: clear binding and remove real objects.
        pre.value.oid = SAI_NULL_OBJECT_ID;
        sai_port_api->set_port_attribute(port.m_port_id, &pre);
        sai_samplepacket_api->remove_samplepacket(existing.samplepacketId);
        sai_samplepacket_api->remove_samplepacket(incoming.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, SampledMirrorPhyPortAllowsPreRebootBindingDuringWarmRestore)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry preReboot("");
        preReboot.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("warm_pre_reboot", preReboot));
        MirrorEntry restored("");
        restored.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("warm_restored", restored));
        ASSERT_NE(preReboot.samplepacketId, restored.samplepacketId);

        // Port still bound to the pre-reboot samplepacket.
        sai_attribute_t pre;
        pre.id = SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE;
        pre.value.oid = preReboot.samplepacketId;
        ASSERT_EQ(sai_port_api->set_port_attribute(port.m_port_id, &pre), SAI_STATUS_SUCCESS);

        gMirrorOrch->m_isWarmRestoreStage = true;
        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Ingress, sessionOid, restored.samplepacketId));

        // After warm boot ends the conflict check is enforced again.
        gMirrorOrch->onWarmBootEnd();
        ASSERT_FALSE(gMirrorOrch->m_isWarmRestoreStage);
        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ false, MirrorBindDirection::Ingress, sessionOid, restored.samplepacketId));
        ASSERT_EQ(sai_port_api->set_port_attribute(port.m_port_id, &pre), SAI_STATUS_SUCCESS);
        ASSERT_FALSE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Ingress, sessionOid, restored.samplepacketId));

        pre.value.oid = SAI_NULL_OBJECT_ID;
        sai_port_api->set_port_attribute(port.m_port_id, &pre);
        sai_samplepacket_api->remove_samplepacket(preReboot.samplepacketId);
        sai_samplepacket_api->remove_samplepacket(restored.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionSampledPhy)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers configurePortMirrorSession RX dispatch into the sampled
        // PHY-direct branch of setUnsetPortMirror.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);
        ASSERT_NE(gSwitchOrch, nullptr);

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portIngressSampleMirrorSupported = true;

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("cfg_phy", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        entry.sessionId = sessionOid;
        entry.src_port = "Ethernet0";
        entry.direction = MIRROR_RX_DIRECTION;

        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("cfg_phy", entry, /*set*/ true));
        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("cfg_phy", entry, /*set*/ false));

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, SampledMirrorEgressPhyPortSetClear)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers setUnsetSampledMirrorOnPhyPort with ingress=false: it must
        // program the EGRESS_SAMPLEPACKET_ENABLE + EGRESS_SAMPLE_MIRROR_SESSION
        // attributes (bind, then reverse-order unbind).
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("egress_set_clear", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);

        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Egress, sessionOid, entry.samplepacketId));

        // The egress bind must program EGRESS_SAMPLEPACKET_ENABLE and must NOT
        // touch the ingress attr (otherwise the direction enum was misrouted).
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);

        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ false, MirrorBindDirection::Egress, sessionOid, entry.samplepacketId));

        // The clear must remove the egress binding.
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionSampledEgressPhy)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers configurePortMirrorSession TX dispatch into the sampled
        // egress PHY-direct branch of setUnsetPortMirror.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);
        ASSERT_NE(gSwitchOrch, nullptr);

        gSwitchOrch->m_portEgressMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = true;

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("cfg_egress_phy", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        entry.sessionId = sessionOid;
        entry.src_port = "Ethernet0";
        entry.direction = MIRROR_TX_DIRECTION;

        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("cfg_egress_phy", entry, /*set*/ true));

        // TX dispatch must bind only the egress attr.
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);

        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("cfg_egress_phy", entry, /*set*/ false));

        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionSampledBothPhy)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers configurePortMirrorSession BOTH dispatch: the RX and TX
        // branches are independent, so a BOTH session must program the
        // ingress AND egress sampled-mirror attrs on the same port.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);
        ASSERT_NE(gSwitchOrch, nullptr);

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portEgressMirrorSupported = true;

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("cfg_both_phy", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        entry.sessionId = sessionOid;
        entry.src_port = "Ethernet0";
        entry.direction = MIRROR_BOTH_DIRECTION;

        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("cfg_both_phy", entry, /*set*/ true));

        // BOTH must bind both directions to the same samplepacket OID.
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);

        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("cfg_both_phy", entry, /*set*/ false));

        // Clear must remove both bindings.
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, SampledMirrorSetMirrorSessionFailsRollsBack)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers the set path when SAMPLE_MIRROR_SESSION fails after
        // SAMPLEPACKET_ENABLE succeeded: the bind must report failure and roll
        // back the already-programmed SAMPLEPACKET_ENABLE to NULL.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("set_fail_rollback", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);

        mirror_sample_port_wrap_ut::g_fail_mirror_session_set = true;
        ASSERT_FALSE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Ingress, sessionOid, entry.samplepacketId));

        // Rollback must have cleared the SAMPLEPACKET_ENABLE binding.
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, SampledMirrorClearMirrorSessionFails)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers the clear path when the SAMPLE_MIRROR_SESSION fails:
        // the unbind must report failure.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("clear_mirror_fail", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);

        // Bind successfully first so the clear operates on real state.
        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Ingress, sessionOid, entry.samplepacketId));
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);

        // The clear fails at SAMPLE_MIRROR_SESSION, so it must
        // report failure before touching SAMPLEPACKET_ENABLE (still bound).
        mirror_sample_port_wrap_ut::g_fail_mirror_session_set = true;
        ASSERT_FALSE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ false, MirrorBindDirection::Ingress, sessionOid, entry.samplepacketId));
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, SampledMirrorClearSamplePacketEnableFails)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers the clear path when the SAMPLEPACKET_ENABLE fails after 
        // the SAMPLE_MIRROR_SESSION clear succeeded: the
        // unbind must report failure.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("clear_enable_fail", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);

        // Bind successfully first so the clear operates on real state.
        ASSERT_TRUE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ true, MirrorBindDirection::Ingress, sessionOid, entry.samplepacketId));
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);

        mirror_sample_port_wrap_ut::g_fail_samplepacket_enable_set = true;
        ASSERT_FALSE(gMirrorOrch->setUnsetSampledMirrorOnPhyPort(
            port.m_port_id, port.m_alias, /*set*/ false, MirrorBindDirection::Ingress, sessionOid, entry.samplepacketId));
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionBothTxBindFailRollsBackRx)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers the rollback in configurePortMirrorSession for a BOTH session
        // on activate: RX binds, then the TX bind fails. The RX binding made a
        // moment ago must be undone, so the port is left fully unbound rather
        // than half-mirrored.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);
        ASSERT_NE(gSwitchOrch, nullptr);

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portEgressMirrorSupported = true;

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("both_tx_bind_fail", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        entry.sessionId = sessionOid;
        entry.src_port = "Ethernet0";
        entry.direction = MIRROR_BOTH_DIRECTION;

        // Only the egress bind fails; the ingress bind succeeds first.
        mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_set = true;
        ASSERT_FALSE(gMirrorOrch->configurePortMirrorSession("both_tx_bind_fail", entry, /*set*/ true));

        // The RX binding must have been rolled back (it is still bound if the
        // rollback is missing). TX is clean because the sampled helper undoes
        // its own partial SAMPLEPACKET_ENABLE.
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), SAI_NULL_OBJECT_ID);

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionBothTxUnbindFailRestoresRx)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers the same rollback on deactivate: RX unbinds, then the TX
        // unbind fails. deactivateSession leaves the session alive on failure,
        // so the RX binding must be restored to match the TX binding that is
        // still in place.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);
        ASSERT_NE(gSwitchOrch, nullptr);

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portEgressMirrorSupported = true;

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        sai_object_id_t sessionOid = createErspanSessionOid(port.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        MirrorEntry entry("");
        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("both_tx_unbind_fail", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        entry.sessionId = sessionOid;
        entry.src_port = "Ethernet0";
        entry.direction = MIRROR_BOTH_DIRECTION;

        // Bind both directions first so the unbind operates on real state.
        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("both_tx_unbind_fail", entry, /*set*/ true));
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);

        // RX unbinds, then the egress unbind fails.
        mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_set = true;
        ASSERT_FALSE(gMirrorOrch->configurePortMirrorSession("both_tx_unbind_fail", entry, /*set*/ false));

        // RX is restored (it stays unbound if the rollback is missing), and TX
        // is untouched because its unbind failed before clearing anything.
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);
        ASSERT_EQ(readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE), entry.samplepacketId);

        // Cleanup: clear both bindings now that fault injection is off.
        mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_set = false;
        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("both_tx_unbind_fail", entry, /*set*/ false));

        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    // Multi-port rollback helpers: a sampled session over the first two PHY
    // ports of the fixture.
    static void setupTwoPortSampledSession(const string& name, const string& direction,
                                           Port& port1, Port& port2,
                                           sai_object_id_t& sessionOid, MirrorEntry& entry)
    {
        auto initial = ut_helper::getInitialSaiPorts();
        ASSERT_GE(initial.size(), 2u);
        auto it = initial.begin();
        ASSERT_TRUE(gPortsOrch->getPort(it->first, port1));
        ++it;
        ASSERT_TRUE(gPortsOrch->getPort(it->first, port2));

        gSwitchOrch->m_portIngressMirrorSupported = true;
        gSwitchOrch->m_portEgressMirrorSupported = true;

        sessionOid = createErspanSessionOid(port1.m_port_id);
        ASSERT_NE(sessionOid, SAI_NULL_OBJECT_ID);

        entry.sample_rate = 50000;
        ASSERT_TRUE(gMirrorOrch->createSamplePacket(name, entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        entry.sessionId = sessionOid;
        entry.src_port = port1.m_alias + "," + port2.m_alias;
        entry.direction = direction;
    }

    static void cleanupSampledSession(sai_object_id_t sessionOid, MirrorEntry& entry)
    {
        sai_samplepacket_api->remove_samplepacket(entry.samplepacketId);
        sai_mirror_api->remove_mirror_session(sessionOid);
    }

    static sai_object_id_t ingressBinding(const Port& port)
    {
        return readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE);
    }

    static sai_object_id_t egressBinding(const Port& port)
    {
        return readSamplePacketEnable(port.m_port_id, SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionMultiPortRxBindFailRollsBackEarlierPorts)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // BOTH over two ports; the RX bind of the second port fails. The first
        // port is already fully bound (RX and TX) and must be unbound in both
        // directions, not only RX.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("mp_rx_fail", MIRROR_BOTH_DIRECTION,
                                                           port1, port2, sessionOid, entry));

        mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id = port2.m_port_id;
        ASSERT_FALSE(gMirrorOrch->configurePortMirrorSession("mp_rx_fail", entry, /*set*/ true));

        ASSERT_EQ(ingressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(egressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(ingressBinding(port2), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(egressBinding(port2), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionMultiPortTxBindFailRollsBackEarlierPorts)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // BOTH over two ports; the TX bind of the second port fails after its
        // RX bind succeeded. The second port's RX and both directions of the
        // first port must be unbound.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("mp_tx_fail", MIRROR_BOTH_DIRECTION,
                                                           port1, port2, sessionOid, entry));

        mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_port_id = port2.m_port_id;
        ASSERT_FALSE(gMirrorOrch->configurePortMirrorSession("mp_tx_fail", entry, /*set*/ true));

        ASSERT_EQ(ingressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(egressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(ingressBinding(port2), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(egressBinding(port2), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionMultiPortTxOnlyBindFailRollsBackEarlierPorts)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // TX-only session: the rollback must undo TX on the earlier port and
        // must not touch RX, which this session never programmed.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("mp_tx_only_fail", MIRROR_TX_DIRECTION,
                                                           port1, port2, sessionOid, entry));

        // A binding the session did not create must survive the rollback.
        sai_attribute_t foreign;
        foreign.id = SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE;
        foreign.value.oid = entry.samplepacketId;
        ASSERT_EQ(sai_port_api->set_port_attribute(port1.m_port_id, &foreign), SAI_STATUS_SUCCESS);

        mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_port_id = port2.m_port_id;
        ASSERT_FALSE(gMirrorOrch->configurePortMirrorSession("mp_tx_only_fail", entry, /*set*/ true));

        ASSERT_EQ(egressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(egressBinding(port2), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(ingressBinding(port1), entry.samplepacketId);
        ASSERT_EQ(ingressBinding(port2), SAI_NULL_OBJECT_ID);

        foreign.value.oid = SAI_NULL_OBJECT_ID;
        sai_port_api->set_port_attribute(port1.m_port_id, &foreign);
        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionUnresolvablePortRollsBackEarlierPorts)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // The second source port cannot be resolved. The first port, already
        // bound, must be unbound before the failure is reported.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("mp_missing_port", MIRROR_BOTH_DIRECTION,
                                                           port1, port2, sessionOid, entry));
        entry.src_port = port1.m_alias + ",NoSuchPort";

        ASSERT_FALSE(gMirrorOrch->configurePortMirrorSession("mp_missing_port", entry, /*set*/ true));

        ASSERT_EQ(ingressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(egressBinding(port1), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, ConfigurePortMirrorSessionMultiPortTxUnbindFailRestoresEarlierPorts)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Deactivate: both ports are bound, the TX unbind of the second port
        // fails after its RX unbind succeeded. Everything must be bound again,
        // matching the session that stays alive when deactivation fails.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("mp_unbind_fail", MIRROR_BOTH_DIRECTION,
                                                           port1, port2, sessionOid, entry));

        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("mp_unbind_fail", entry, /*set*/ true));
        ASSERT_EQ(ingressBinding(port1), entry.samplepacketId);
        ASSERT_EQ(egressBinding(port1), entry.samplepacketId);
        ASSERT_EQ(ingressBinding(port2), entry.samplepacketId);
        ASSERT_EQ(egressBinding(port2), entry.samplepacketId);

        mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_port_id = port2.m_port_id;
        ASSERT_FALSE(gMirrorOrch->configurePortMirrorSession("mp_unbind_fail", entry, /*set*/ false));

        ASSERT_EQ(ingressBinding(port1), entry.samplepacketId);
        ASSERT_EQ(egressBinding(port1), entry.samplepacketId);
        ASSERT_EQ(ingressBinding(port2), entry.samplepacketId);
        ASSERT_EQ(egressBinding(port2), entry.samplepacketId);

        // Cleanup: with the fault off, a clean unbind must succeed.
        mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
        ASSERT_TRUE(gMirrorOrch->configurePortMirrorSession("mp_unbind_fail", entry, /*set*/ false));
        ASSERT_EQ(ingressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(egressBinding(port2), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    // LAG helpers. setUnsetPortMirror only needs the member aliases (getLagMember
    // resolves them through PortsOrch), so a LAG Port over two real PHY ports is
    // enough; no LAG has to be created in PortsOrch. Members are visited in
    // alias order, and the ports from setupTwoPortSampledSession are in that
    // order too, so port2 is always the second member.
    static Port makeTwoMemberLag(const Port& member1, const Port& member2)
    {
        Port lag("PortChannelRollback", Port::LAG);
        lag.m_members.insert(member1.m_alias);
        lag.m_members.insert(member2.m_alias);
        return lag;
    }

    // Read the emulated SAI_PORT_ATTR_{INGRESS,EGRESS}_MIRROR_SESSION of a port.
    static sai_object_id_t readPortMirrorSession(const Port& port, sai_attr_id_t attr_id)
    {
        sai_object_id_t list[1] = { SAI_NULL_OBJECT_ID };
        sai_attribute_t attr;
        attr.id = attr_id;
        attr.value.objlist.count = 1;
        attr.value.objlist.list = list;
        EXPECT_EQ(sai_port_api->get_port_attribute(port.m_port_id, 1, &attr), SAI_STATUS_SUCCESS);
        return attr.value.objlist.count == 0 ? SAI_NULL_OBJECT_ID : list[0];
    }

    TEST_F(MirrorOrchPortTest, SetUnsetPortMirrorSampledLagMemberBindFailRollsBackEarlierMembers)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Sampled path: the bind of the second LAG member fails after the first
        // succeeded. The first member must be unbound, so the LAG is not left
        // half-programmed.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("lag_sampled_bind_fail", MIRROR_RX_DIRECTION,
                                                           port1, port2, sessionOid, entry));
        Port lag = makeTwoMemberLag(port1, port2);

        mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id = port2.m_port_id;
        ASSERT_FALSE(gMirrorOrch->setUnsetPortMirror(lag, /*ingress*/ true, /*set*/ true,
                                                     sessionOid, entry.samplepacketId, entry.sample_rate));

        ASSERT_EQ(ingressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(ingressBinding(port2), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, SetUnsetPortMirrorSampledLagMemberUnbindFailRestoresEarlierMembers)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Sampled path, unbind: the second member fails to unbind after the
        // first one did. The first member is re-bound so both members still
        // match the session that stays alive when the unbind fails.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("lag_sampled_unbind_fail", MIRROR_RX_DIRECTION,
                                                           port1, port2, sessionOid, entry));
        Port lag = makeTwoMemberLag(port1, port2);

        ASSERT_TRUE(gMirrorOrch->setUnsetPortMirror(lag, true, true, sessionOid,
                                                    entry.samplepacketId, entry.sample_rate));
        ASSERT_EQ(ingressBinding(port1), entry.samplepacketId);
        ASSERT_EQ(ingressBinding(port2), entry.samplepacketId);

        mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id = port2.m_port_id;
        ASSERT_FALSE(gMirrorOrch->setUnsetPortMirror(lag, true, false, sessionOid,
                                                     entry.samplepacketId, entry.sample_rate));

        ASSERT_EQ(ingressBinding(port1), entry.samplepacketId);
        ASSERT_EQ(ingressBinding(port2), entry.samplepacketId);

        // Cleanup: with the fault off, a clean unbind must succeed.
        mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
        ASSERT_TRUE(gMirrorOrch->setUnsetPortMirror(lag, true, false, sessionOid,
                                                    entry.samplepacketId, entry.sample_rate));
        ASSERT_EQ(ingressBinding(port1), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(ingressBinding(port2), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, SetUnsetPortMirrorFullLagMemberBindFailRollsBackEarlierMembers)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Full (non-sampled) path: the second member's bind fails with a
        // retryable status, which setUnsetPortMirror reports as failure. The
        // first member must be unbound again.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("lag_full_bind_fail", MIRROR_RX_DIRECTION,
                                                           port1, port2, sessionOid, entry));
        Port lag = makeTwoMemberLag(port1, port2);

        mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id = port2.m_port_id;
        // sample_rate defaults to 0, which selects the full-mirror path.
        ASSERT_FALSE(gMirrorOrch->setUnsetPortMirror(lag, /*ingress*/ true, /*set*/ true, sessionOid));

        ASSERT_EQ(readPortMirrorSession(port1, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(readPortMirrorSession(port2, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, SetUnsetPortMirrorFullLagMemberUnbindFailRestoresEarlierMembers)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Full path, unbind: the second member fails to unbind after the first
        // one did. The first member is re-bound.
        Port port1, port2;
        sai_object_id_t sessionOid = SAI_NULL_OBJECT_ID;
        MirrorEntry entry("");
        ASSERT_NO_FATAL_FAILURE(setupTwoPortSampledSession("lag_full_unbind_fail", MIRROR_RX_DIRECTION,
                                                           port1, port2, sessionOid, entry));
        Port lag = makeTwoMemberLag(port1, port2);

        ASSERT_TRUE(gMirrorOrch->setUnsetPortMirror(lag, true, true, sessionOid));
        ASSERT_EQ(readPortMirrorSession(port1, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), sessionOid);
        ASSERT_EQ(readPortMirrorSession(port2, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), sessionOid);

        mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id = port2.m_port_id;
        ASSERT_FALSE(gMirrorOrch->setUnsetPortMirror(lag, true, false, sessionOid));

        ASSERT_EQ(readPortMirrorSession(port1, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), sessionOid);
        ASSERT_EQ(readPortMirrorSession(port2, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), sessionOid);

        // Cleanup: with the fault off, a clean unbind must succeed.
        mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
        ASSERT_TRUE(gMirrorOrch->setUnsetPortMirror(lag, true, false, sessionOid));
        ASSERT_EQ(readPortMirrorSession(port1, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), SAI_NULL_OBJECT_ID);
        ASSERT_EQ(readPortMirrorSession(port2, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION), SAI_NULL_OBJECT_ID);

        cleanupSampledSession(sessionOid, entry);
    }

    TEST_F(MirrorOrchPortTest, ActivateSessionPortBindFailRollsBack)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers activateSession's rollback when configurePortMirrorSession
        // fails: the samplepacket created during activation must be removed,
        // the mirror session torn down, and activation must report failure.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);
        ASSERT_NE(gSwitchOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = false;

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        // Build a sampled ERSPAN session bound to a PHY src port via createEntry.
        std::vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x8949");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("direction", "RX");
        data.emplace_back("sample_rate", "50000");
        data.emplace_back("src_port", "Ethernet0");
        ASSERT_EQ(gMirrorOrch->createEntry("activate_rollback", data), task_process_status::task_success);
        ASSERT_TRUE(gMirrorOrch->sessionExists("activate_rollback"));

        auto& session = gMirrorOrch->m_syncdMirrors.find("activate_rollback")->second;
        ASSERT_FALSE(session.status);

        // Resolve the destination so activateSession can build the ERSPAN attrs
        // and create the underlying mirror session.
        session.neighborInfo.portId = port.m_port_id;
        session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");
        session.neighborInfo.port.m_type = Port::PHY;

        // Fail the SAMPLE_MIRROR_SESSION bind so configurePortMirrorSession
        // fails inside activateSession and the rollback path runs.
        mirror_sample_port_wrap_ut::g_fail_mirror_session_set = true;
        ASSERT_FALSE(gMirrorOrch->activateSession("activate_rollback", session));

        // The mirror session must have been created (so the failure happened at
        // the port-bind step, not an early create_mirror_session exit), and the
        // rollback must have removed the samplepacket and left it inactive.
        ASSERT_NE(session.sessionId, SAI_NULL_OBJECT_ID);
        ASSERT_EQ(session.samplepacketId, SAI_NULL_OBJECT_ID);
        ASSERT_FALSE(session.status);

        gMirrorOrch->m_syncdMirrors.erase("activate_rollback");
    }

    TEST_F(MirrorOrchPortTest, ActivateSessionSamplePacketCreateFails)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers activateSession's samplepacket-create failure handling: after
        // create_mirror_session succeeds, createSamplePacket fails, so the
        // mirror session must be torn down and activation must report failure.
        ASSERT_NE(gMirrorOrch, nullptr);
        ASSERT_NE(gPortsOrch, nullptr);
        ASSERT_NE(gSwitchOrch, nullptr);

        gSwitchOrch->m_portIngressSampleMirrorSupported = true;
        gSwitchOrch->m_portEgressSampleMirrorSupported = false;

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        // Build a sampled ERSPAN session bound to a PHY src port via createEntry.
        std::vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("gre_type", "0x8949");
        data.emplace_back("dscp", "8");
        data.emplace_back("ttl", "64");
        data.emplace_back("queue", "0");
        data.emplace_back("direction", "RX");
        data.emplace_back("sample_rate", "50000");
        data.emplace_back("src_port", "Ethernet0");
        ASSERT_EQ(gMirrorOrch->createEntry("sp_create_fail", data), task_process_status::task_success);
        ASSERT_TRUE(gMirrorOrch->sessionExists("sp_create_fail"));

        auto& session = gMirrorOrch->m_syncdMirrors.find("sp_create_fail")->second;
        ASSERT_FALSE(session.status);

        // Resolve the destination so activateSession reaches createSamplePacket.
        session.neighborInfo.portId = port.m_port_id;
        session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");
        session.neighborInfo.port.m_type = Port::PHY;

        // Fail the samplepacket creation so activateSession aborts and removes
        // the mirror session it just created.
        mirror_sample_port_wrap_ut::g_fail_samplepacket_create = true;
        ASSERT_FALSE(gMirrorOrch->activateSession("sp_create_fail", session));

        // createSamplePacket nulls the OID on failure, and the session is left
        // inactive after the mirror session is torn down.
        ASSERT_EQ(session.samplepacketId, SAI_NULL_OBJECT_ID);
        ASSERT_FALSE(session.status);

        gMirrorOrch->m_syncdMirrors.erase("sp_create_fail");
    }

    TEST_F(MirrorOrchPortTest, RemoveSamplePacketFails)
    {
        mirror_sample_port_wrap_ut::PortSampleSaiGuard saiPortSampleGuard;
        // Covers removeSamplePacket's SAI-failure branch: remove_samplepacket
        // returns failure, so the function reports failure via
        // handleSaiRemoveStatus and retains the (non-NULL) OID.
        ASSERT_NE(gMirrorOrch, nullptr);

        MirrorEntry entry("");
        entry.type = "ERSPAN";
        entry.sample_rate = 50000;
        entry.truncate_size = 0;

        // createSamplePacket yields a real samplepacket OID from the VS switch.
        ASSERT_TRUE(gMirrorOrch->createSamplePacket("rm_sp_fail", entry));
        ASSERT_NE(entry.samplepacketId, SAI_NULL_OBJECT_ID);
        sai_object_id_t created = entry.samplepacketId;

        // Fail only the removal so the SAI-failure branch runs.
        mirror_sample_port_wrap_ut::g_fail_samplepacket_remove = true;
        ASSERT_FALSE(gMirrorOrch->removeSamplePacket("rm_sp_fail", entry));
        // The failure returns before the OID is cleared, so it is retained.
        ASSERT_EQ(entry.samplepacketId, created);

        // Clean up for real now that the fault is disabled.
        mirror_sample_port_wrap_ut::g_fail_samplepacket_remove = false;
        sai_samplepacket_api->remove_samplepacket(created);
    }

    class MirrorOrchHwResourcesTest : public MirrorOrchTest
    {
    protected:
        static bool noMirrorSessionAvailable(sai_object_type_t objectType, uint64_t *count,
                                             sai_status_t *status)
        {
            if (objectType != SAI_OBJECT_TYPE_MIRROR_SESSION)
            {
                return false;
            }

            *count = 0;
            *status = SAI_STATUS_SUCCESS;
            return true;
        }

        vector<FieldValueTuple> erspanSession() const
        {
            vector<FieldValueTuple> data;
            data.emplace_back("type", "ERSPAN");
            data.emplace_back("src_ip", "10.0.0.1");
            data.emplace_back("dst_ip", "10.0.0.2");
            return data;
        }

        void eraseCreatedSession(const string& key)
        {
            gMirrorOrch->m_syncdMirrors.erase(key);
            swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME).del(key);
        }

        void PreTearDown() override
        {
            gMirrorOrch->m_recoverySessionMap.clear();
        }
    };

    TEST_F(MirrorOrchHwResourcesTest, CreateEntryRejectsNewSessionWhenNoHwResources)
    {
        sai_availability_ut::ObjectTypeAvailabilityOverrideGuard guard(noMirrorSessionAvailable);

        // A session not in the recovery map must still be rejected when no HW resources are free
        ASSERT_EQ(gMirrorOrch->createEntry("new_session", erspanSession()),
                  task_process_status::task_failed);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.count("new_session"), 0u);
    }

    TEST_F(MirrorOrchHwResourcesTest, CreateEntryAcceptsRecoveredSessionWhenNoHwResources)
    {
        sai_availability_ut::ObjectTypeAvailabilityOverrideGuard guard(noMirrorSessionAvailable);

        // Recovered sessions are the ones bake() found active before warm reboot
        gMirrorOrch->m_recoverySessionMap.emplace("recovered_session", "Ethernet0|10.0.0.3");

        ASSERT_EQ(gMirrorOrch->createEntry("recovered_session", erspanSession()),
                  task_process_status::task_success);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.count("recovered_session"), 1u);

        eraseCreatedSession("recovered_session");
    }

    // -------------------------------------------------------------------------
    // Mirror session LABEL
    // -------------------------------------------------------------------------

    class MirrorOrchLabelTest : public MirrorOrchTest
    {
        void PostSetUp() override
        {
            // Keep label tests independent of the VS capability response.
            gMirrorOrch->m_capabilities.label.capability =
                MirrorSessionCapabilities::AttributeCapability::Supported;
        }
    };

    TEST_F(MirrorOrchLabelTest, CreateEntryAcceptsValidLabel)
    {
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", "Mirror-Session_01");

        ASSERT_EQ(gMirrorOrch->createEntry("labeled_session", data),
                  task_process_status::task_success);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.at("labeled_session").label,
                  "Mirror-Session_01");

        eraseCreatedSession("labeled_session");
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryAcceptsMaximumLengthLabel)
    {
        const string maxLengthLabel(31, 'L');
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", maxLengthLabel);

        ASSERT_EQ(gMirrorOrch->createEntry("max_label_session", data),
                  task_process_status::task_success);
        ASSERT_EQ(gMirrorOrch->m_syncdMirrors.at("max_label_session").label,
                  maxLengthLabel);

        eraseCreatedSession("max_label_session");
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryRejectsInvalidLabels)
    {
        for (const auto& label : {string(), string(32, 'L'), string("invalid label"), string("invalid.label")})
        {
            vector<FieldValueTuple> data;
            data.emplace_back("type", "ERSPAN");
            data.emplace_back("src_ip", "10.0.0.1");
            data.emplace_back("dst_ip", "10.0.0.2");
            data.emplace_back("label", label);

            ASSERT_EQ(gMirrorOrch->createEntry("invalid_label_session", data),
                      task_process_status::task_invalid_entry);
            ASSERT_FALSE(gMirrorOrch->sessionExists("invalid_label_session"));
        }
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryRejectsDuplicateLabel)
    {
        vector<FieldValueTuple> first;
        first.emplace_back("type", "ERSPAN");
        first.emplace_back("src_ip", "10.0.0.1");
        first.emplace_back("dst_ip", "10.0.0.2");
        first.emplace_back("label", "shared_label");
        ASSERT_EQ(gMirrorOrch->createEntry("first_session", first),
                  task_process_status::task_success);

        vector<FieldValueTuple> second;
        second.emplace_back("type", "ERSPAN");
        second.emplace_back("src_ip", "10.0.0.3");
        second.emplace_back("dst_ip", "10.0.0.4");
        second.emplace_back("label", "shared_label");
        ASSERT_EQ(gMirrorOrch->createEntry("second_session", second),
                  task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("second_session"));

        eraseCreatedSession("first_session");
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryRejectsLabelWhenCapabilityIsUnsupported)
    {
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", "capability_label");

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Unsupported;
        ASSERT_EQ(gMirrorOrch->createEntry("unsupported_label_session", data),
                  task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("unsupported_label_session"));
    }

    TEST_F(MirrorOrchLabelTest, CreateEntryAcceptsLabelWhenCapabilityIsUnknown)
    {
        // A failed capability query is not proof that LABEL is unsupported.
        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("label", "capability_label");

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Unknown;
        ASSERT_EQ(gMirrorOrch->createEntry("unknown_capability_session", data),
                  task_process_status::task_success);
        eraseCreatedSession("unknown_capability_session");
    }

    TEST_F(MirrorOrchLabelTest, QueriesMirrorSessionLabelCreateCapability)
    {
        using namespace mirrororch_sai_wrap_ut;

        {
            MirrorSaiHookGuard guard(setSaiHookQueryFail);
            MirrorSessionCapabilities capabilities;
            ASSERT_TRUE(capabilities.isMirrorSessionLabelSupported());
        }

        {
            MirrorSaiHookGuard guard(setSaiHookCreateSupported);
            MirrorSessionCapabilities capabilities;
            ASSERT_TRUE(capabilities.isMirrorSessionLabelSupported());
        }

        {
            MirrorSaiHookGuard guard(setSaiHookCreateUnsupported);
            MirrorSessionCapabilities capabilities;
            ASSERT_FALSE(capabilities.isMirrorSessionLabelSupported());
        }
    }

    TEST_F(MirrorOrchLabelTest, PublishesMirrorSessionLabelCapability)
    {
        swss::Table capabilityTable(m_state_db.get(), STATE_SWITCH_CAPABILITY_TABLE_NAME);
        string value;

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Supported;
        gMirrorOrch->m_capabilities.writeCapabilitiesToDb();
        ASSERT_TRUE(capabilityTable.hget(
            "switch", "MIRROR_SESSION_LABEL_CAPABLE", value));
        ASSERT_EQ(value, "true");

        gMirrorOrch->m_capabilities.label.capability =
            MirrorSessionCapabilities::AttributeCapability::Unsupported;
        gMirrorOrch->m_capabilities.writeCapabilitiesToDb();
        ASSERT_TRUE(capabilityTable.hget(
            "switch", "MIRROR_SESSION_LABEL_CAPABLE", value));
        ASSERT_EQ(value, "false");
    }

    TEST_F(MirrorOrchLabelTest, SetSessionStatePublishesLabelOnlyWhenSet)
    {
        // Label is create-only. STATE_DB gets the field only when CONFIG
        // defined one; unlabeled/legacy sessions omit it. Session delete
        // removes the whole STATE_DB key via removeSessionState.
        const string key = "state_label_session";
        swss::Table stateTable(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME);
        MirrorEntry session("");
        session.type = MIRROR_SESSION_ERSPAN;

        gMirrorOrch->setSessionState(key, session, "label");
        string stored;
        ASSERT_FALSE(stateTable.hget(key, "label", stored));

        session.label = "state_label";
        gMirrorOrch->setSessionState(key, session, "label");
        ASSERT_TRUE(stateTable.hget(key, "label", stored));
        ASSERT_EQ(stored, session.label);
        stateTable.del(key);
    }

    TEST_F(MirrorOrchLabelTest, InvalidEntryDoesNotReferencePolicer)
    {
        const string policerName = "mirror_test_policer";
        gPolicerOrch->m_syncdPolicers[policerName] = 0x2000;
        gPolicerOrch->m_policerRefCounts[policerName] = 0;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("policer", policerName);
        data.emplace_back("label", "");

        ASSERT_EQ(gMirrorOrch->createEntry("invalid_policer_session", data),
                  task_process_status::task_invalid_entry);
        ASSERT_FALSE(gMirrorOrch->sessionExists("invalid_policer_session"));
        ASSERT_EQ(gPolicerOrch->m_policerRefCounts.at(policerName), 0);

        gPolicerOrch->m_policerRefCounts.erase(policerName);
        gPolicerOrch->m_syncdPolicers.erase(policerName);
    }

    TEST_F(MirrorOrchLabelTest, CachedEntryReferencesPolicerUntilDelete)
    {
        const string policerName = "committed_mirror_policer";
        gPolicerOrch->m_syncdPolicers[policerName] = 0x2001;
        gPolicerOrch->m_policerRefCounts[policerName] = 0;

        vector<FieldValueTuple> data;
        data.emplace_back("type", "ERSPAN");
        data.emplace_back("src_ip", "10.0.0.1");
        data.emplace_back("dst_ip", "10.0.0.2");
        data.emplace_back("policer", policerName);
        data.emplace_back("label", "committed_label");

        ASSERT_EQ(gMirrorOrch->createEntry("committed_policer_session", data),
                  task_process_status::task_success);
        ASSERT_TRUE(gMirrorOrch->sessionExists("committed_policer_session"));
        ASSERT_EQ(gPolicerOrch->m_policerRefCounts.at(policerName), 1);

        ASSERT_EQ(gMirrorOrch->deleteEntry("committed_policer_session"),
                  task_process_status::task_success);
        ASSERT_EQ(gPolicerOrch->m_policerRefCounts.at(policerName), 0);

        gPolicerOrch->m_policerRefCounts.erase(policerName);
        gPolicerOrch->m_syncdPolicers.erase(policerName);
    }

    TEST_F(MirrorOrchLabelTest, ActivateSessionPassesLabelOnlyOnCreate)
    {
        vector<sai_attribute_t> capturedAttributes;
        auto createSpy =
            SpyOn<SAI_API_MIRROR, SAI_OBJECT_TYPE_MIRROR_SESSION>(
                &sai_mirror_api->create_mirror_session);
        createSpy->callFake(
            [&capturedAttributes](sai_object_id_t *oid, sai_object_id_t, uint32_t attrCount,
                const sai_attribute_t *attrList) -> sai_status_t {
                *oid = 0x1234;
                capturedAttributes.assign(attrList, attrList + attrCount);
                return SAI_STATUS_SUCCESS;
            });

        MirrorEntry session("");
        session.type = MIRROR_SESSION_ERSPAN;
        session.srcIp = IpAddress("10.0.0.1");
        session.dstIp = IpAddress("10.0.0.2");
        session.neighborInfo.portId = 0x42;
        session.neighborInfo.port.m_type = Port::PHY;
        session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");
        session.label = "warm_reboot_label";

        ASSERT_TRUE(gMirrorOrch->activateSession("sai_label_session", session));

        auto labelAttribute = std::find_if(
            capturedAttributes.begin(),
            capturedAttributes.end(),
            [](const sai_attribute_t& attribute) {
                return attribute.id == SAI_MIRROR_SESSION_ATTR_LABEL;
            });
        ASSERT_NE(labelAttribute, capturedAttributes.end());
        ASSERT_EQ(string(labelAttribute->value.chardata), session.label);

        swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME)
            .del("sai_label_session");
    }

    TEST_F(MirrorOrchLabelTest, ActivateSessionOmitsAbsentLabel)
    {
        vector<sai_attribute_t> capturedAttributes;
        auto createSpy =
            SpyOn<SAI_API_MIRROR, SAI_OBJECT_TYPE_MIRROR_SESSION>(
                &sai_mirror_api->create_mirror_session);
        createSpy->callFake(
            [&capturedAttributes](sai_object_id_t *oid, sai_object_id_t, uint32_t attrCount,
                const sai_attribute_t *attrList) -> sai_status_t {
                *oid = 0x1235;
                capturedAttributes.assign(attrList, attrList + attrCount);
                return SAI_STATUS_SUCCESS;
            });

        MirrorEntry session("");
        session.type = MIRROR_SESSION_ERSPAN;
        session.srcIp = IpAddress("10.0.0.1");
        session.dstIp = IpAddress("10.0.0.2");
        session.neighborInfo.portId = 0x43;
        session.neighborInfo.port.m_type = Port::PHY;
        session.neighborInfo.mac = MacAddress("00:11:22:33:44:55");

        ASSERT_TRUE(gMirrorOrch->activateSession("unlabeled_session", session));
        ASSERT_EQ(
            std::count_if(
                capturedAttributes.begin(),
                capturedAttributes.end(),
                [](const sai_attribute_t& attribute) {
                    return attribute.id == SAI_MIRROR_SESSION_ATTR_LABEL;
                }),
            0);

        swss::Table(m_state_db.get(), STATE_MIRROR_SESSION_TABLE_NAME)
            .del("unlabeled_session");
    }

    class MirrorOrchLabelPortTest : public MirrorOrchPortTest
    {
        void PostSetUp() override
        {
            gMirrorOrch->m_capabilities.label.capability =
                MirrorSessionCapabilities::AttributeCapability::Supported;
        }
    };

    TEST_F(MirrorOrchLabelPortTest, CreateSpanSessionPassesLabelOnCreate)
    {
        vector<sai_attribute_t> capturedAttributes;
        auto createSpy =
            SpyOn<SAI_API_MIRROR, SAI_OBJECT_TYPE_MIRROR_SESSION>(
                &sai_mirror_api->create_mirror_session);
        createSpy->callFake(
            [&capturedAttributes](sai_object_id_t *oid, sai_object_id_t, uint32_t attrCount,
                const sai_attribute_t *attrList) -> sai_status_t {
                *oid = 0x1236;
                capturedAttributes.assign(attrList, attrList + attrCount);
                return SAI_STATUS_SUCCESS;
            });

        vector<FieldValueTuple> data;
        data.emplace_back("type", "SPAN");
        data.emplace_back("dst_port", "Ethernet0");
        data.emplace_back("label", "local_span_label");

        ASSERT_EQ(gMirrorOrch->createEntry("labeled_span_session", data),
                  task_process_status::task_success);

        auto labelAttribute = std::find_if(
            capturedAttributes.begin(),
            capturedAttributes.end(),
            [](const sai_attribute_t& attribute) {
                return attribute.id == SAI_MIRROR_SESSION_ATTR_LABEL;
            });
        ASSERT_NE(labelAttribute, capturedAttributes.end());
        ASSERT_EQ(string(labelAttribute->value.chardata), "local_span_label");

        eraseCreatedSession("labeled_span_session");
    }

}
