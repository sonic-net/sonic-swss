#define private public
#undef private
#include "directory.h"
#define protected public
#include "orch.h"
#undef protected

#include "ut_helper.h"

#define protected public
#include "nhgbase.h"
#undef protected

#define private public
#include "neighorch.h"
#undef private

/* Must precede mock_orchagent_main.h, which includes nhgorch.h unguarded;
 * #pragma once would otherwise discard this override. */
#define private public
#include "nhgorch.h"
#undef private

#include "mock_orchagent_main.h"
#include "mock_sai_api.h"
#include "mock_orch_test.h"
#include "protnhg.h"
#include "portal.h"

#include "gtest/gtest.h"

#include <string>
#include <vector>

using namespace mock_orch_test;
using namespace std;

using ::testing::_;
using ::testing::Return;

DEFINE_SAI_GENERIC_APIS_MOCK(next_hop_group, next_hop_group, next_hop_group_member)

EXTERN_MOCK_FNS

namespace protnhg_test
{
    static uint64_t nhg_oid_counter = 0x5000000;
    static uint64_t nhgm_oid_counter = 0x6000000;
    static uint64_t nh_oid_counter = 0x8000000;

    static void registerNextHop(const NextHopKey &nh,
                                sai_object_id_t nh_id = SAI_NULL_OBJECT_ID)
    {
        if (nh_id == SAI_NULL_OBJECT_ID)
        {
            nh_id = ++nh_oid_counter;
        }
        gNeighOrch->m_syncdNextHops[nh] = { nh_id, 0, 0 };
    }

    static void unregisterNextHop(const NextHopKey &nh)
    {
        gNeighOrch->m_syncdNextHops.erase(nh);
    }

    /* Resolve every next hop of a NextHopGroupKey in NeighOrch, so an owned
     * leg built from it can sync all its members. */
    static void registerNhgKey(const NextHopGroupKey &nhg_key)
    {
        for (const auto &nh : nhg_key.getNextHops())
        {
            registerNextHop(nh);
        }
    }

    static void unregisterNhgKey(const NextHopGroupKey &nhg_key)
    {
        for (const auto &nh : nhg_key.getNextHops())
        {
            unregisterNextHop(nh);
        }
    }

    /* What RouteOrch does right after creating a group: NeighOrch liveness
     * becomes the observation source, so NhgOrch derives the role. */
    static void electLiveness(const string &key)
    {
        ASSERT_TRUE(gNhgOrch->setProtNhgObservationSource(
            key, ProtNhgObservationSource::NEIGH_LIVENESS));
    }

    /*
     * A real port OID from the mock switch. attachProtNhgMonitoredObject()
     * resolves an object's type with sai_object_type_query(), so tests must
     * use OIDs the SAI library actually issued rather than fabricated ones:
     * the type is encoded in the OID, and the encoding is library-specific.
     * SAI_OBJECT_TYPE_PORT is what PostSetUp() advertises as attachable.
     */
    static sai_object_id_t monitoredOid()
    {
        sai_attribute_t attr;
        vector<sai_object_id_t> ports(256);

        attr.id = SAI_SWITCH_ATTR_PORT_LIST;
        attr.value.objlist.count = static_cast<uint32_t>(ports.size());
        attr.value.objlist.list = ports.data();

        if (sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr) !=
                SAI_STATUS_SUCCESS ||
            attr.value.objlist.count == 0)
        {
            return SAI_NULL_OBJECT_ID;
        }

        return attr.value.objlist.list[0];
    }

    /* Sum the CRM "used" counter across all keys for a resource type. */
    static uint32_t crmUsed(CrmResourceType type)
    {
        uint32_t count = 0;
        const auto &resourceMap = Portal::CrmOrchInternal::getResourceMap(gCrmOrch);
        for (const auto &kv : resourceMap.at(type).countersMap)
        {
            count += kv.second.usedCounter;
        }
        return count;
    }

    class ProtNhgTest : public MockOrchTest
    {
    protected:
        void PostSetUp() override
        {
            INIT_SAI_API_MOCK(next_hop_group);
            MockSaiApis();

            ON_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group(_, _, _, _))
                .WillByDefault(
                    [](sai_object_id_t *id, sai_object_id_t,
                       uint32_t, const sai_attribute_t *) {
                        *id = ++nhg_oid_counter;
                        return SAI_STATUS_SUCCESS;
                    });

            ON_CALL(*mock_sai_next_hop_group_api,
                    remove_next_hop_group(_))
                .WillByDefault(Return(SAI_STATUS_SUCCESS));

            ON_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_attribute(_, _))
                .WillByDefault(Return(SAI_STATUS_SUCCESS));

            ON_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group_member(_, _, _, _))
                .WillByDefault(
                    [](sai_object_id_t *id, sai_object_id_t,
                       uint32_t, const sai_attribute_t *) {
                        *id = ++nhgm_oid_counter;
                        return SAI_STATUS_SUCCESS;
                    });

            ON_CALL(*mock_sai_next_hop_group_api,
                    remove_next_hop_group_member(_))
                .WillByDefault(Return(SAI_STATUS_SUCCESS));

            ON_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_member_attribute(_, _))
                .WillByDefault(Return(SAI_STATUS_SUCCESS));

            ON_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group_members(_, _, _, _, _, _, _))
                .WillByDefault(
                    [](sai_object_id_t, uint32_t count,
                       const uint32_t *, const sai_attribute_t **,
                       sai_bulk_op_error_mode_t,
                       sai_object_id_t *ids, sai_status_t *statuses) {
                        for (uint32_t i = 0; i < count; i++)
                        {
                            ids[i] = ++nhgm_oid_counter;
                            statuses[i] = SAI_STATUS_SUCCESS;
                        }
                        return SAI_STATUS_SUCCESS;
                    });

            ON_CALL(*mock_sai_next_hop_group_api,
                    remove_next_hop_group_members(_, _, _, _))
                .WillByDefault(
                    [](uint32_t count, const sai_object_id_t *,
                       sai_bulk_op_error_mode_t, sai_status_t *statuses) {
                        for (uint32_t i = 0; i < count; i++)
                        {
                            statuses[i] = SAI_STATUS_SUCCESS;
                        }
                        return SAI_STATUS_SUCCESS;
                    });

            /* Force protection-capability support by default so tests don't
             * depend on the real SAI capability queries, which aren't
             * meaningful against a mock switch. Tests exercising the probe
             * or an unsupported capability override this explicitly. */
            gNhgOrch->m_protCapChecked = true;
            gNhgOrch->m_protectionSupported = true;
            gNhgOrch->m_backupGroupHintSupported = true;
            gNhgOrch->m_monitoredObjectTypes = { SAI_OBJECT_TYPE_PORT };
        }

        void PreTearDown() override
        {
            RestoreSaiApis();
            DEINIT_SAI_API_MOCK(next_hop_group);
        }
    };

    TEST_F(ProtNhgTest, CreateAndRemoveProtNhg)
    {
        string key = "prot_nhg_1";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));

        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));
        EXPECT_NE(gNhgOrch->getProtNhgId(key), SAI_NULL_OBJECT_ID);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        EXPECT_FALSE(gNhgOrch->hasProtNhg(key));
        EXPECT_EQ(gNhgOrch->getProtNhgId(key), SAI_NULL_OBJECT_ID);

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, CreateDuplicateProtNhgIsIdempotent)
    {
        string key = "prot_nhg_dup";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, RemoveNonExistentProtNhgFails)
    {
        EXPECT_FALSE(gNhgOrch->removeProtNhg("does_not_exist"));
    }

    TEST_F(ProtNhgTest, RemoveReferencedProtNhgFails)
    {
        string key = "prot_nhg_ref";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        gNhgOrch->incProtNhgRefCount(key);
        EXPECT_FALSE(gNhgOrch->removeProtNhg(key));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));

        gNhgOrch->decProtNhgRefCount(key);
        EXPECT_TRUE(gNhgOrch->removeProtNhg(key));
        EXPECT_FALSE(gNhgOrch->hasProtNhg(key));

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, GetProtNhgMembers)
    {
        string key = "prot_nhg_members";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_NE(nhg.getId(), SAI_NULL_OBJECT_ID);

        const ProtNhgMember *standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        EXPECT_EQ(standby->getRole(), ProtNhgRole::STANDBY);

        const ProtNhgMember *primary = nhg.getPrimaryMember();
        ASSERT_NE(primary, nullptr);
        EXPECT_EQ(primary->getRole(), ProtNhgRole::PRIMARY);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, SetAdminRole)
    {
        string key = "prot_nhg_admin";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        /* The admin role only exists as an override of a hardware decision,
         * so the group has to be HW-autonomous first. The attach itself
         * clears any standing SET_SWITCHOVER, which is the first group write. */
        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_attribute(_, _))
            .Times(2)
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        ASSERT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, monitoredOid()));

        EXPECT_TRUE(gNhgOrch->setProtNhgAdminRole(
            key, SAI_NEXT_HOP_GROUP_ADMIN_ROLE_PRIMARY));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, SetAdminRoleNonExistentFails)
    {
        EXPECT_FALSE(gNhgOrch->setProtNhgAdminRole(
            "no_such_key", SAI_NEXT_HOP_GROUP_ADMIN_ROLE_PRIMARY));
    }

    TEST_F(ProtNhgTest, SetAdminRoleSaiFailure)
    {
        string key = "prot_nhg_admin_fail";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        ASSERT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, monitoredOid()));

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_attribute(_, _))
            .Times(1)
            .WillOnce(Return(SAI_STATUS_FAILURE));

        EXPECT_FALSE(gNhgOrch->setProtNhgAdminRole(
            key, SAI_NEXT_HOP_GROUP_ADMIN_ROLE_PRIMARY));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /* --- Monitored object attach / detach and the switchover mode --- */

    TEST_F(ProtNhgTest, AttachMonitoredObjectPromotesToHwAutonomous)
    {
        string key = "prot_nhg_monitor";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));

        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        /* A group starts SW-driven; the attach is what hands the switchover
         * decision to the hardware. */
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_FALSE(nhg.isHwAutonomous());

        EXPECT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, monitoredOid()));
        EXPECT_TRUE(nhg.isHwAutonomous());

        EXPECT_TRUE(gNhgOrch->detachProtNhgMonitoredObject(key, primary_nh));
        EXPECT_FALSE(nhg.isHwAutonomous());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, AttachMonitoredObjectOnStandbyMember)
    {
        string key = "prot_nhg_monitor_standby";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));

        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, standby_nh, monitoredOid()));

        /* Only the primary member's monitored object decides the mode. */
        EXPECT_FALSE(gNhgOrch->getProtNhg(key).isHwAutonomous());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, AttachUnsupportedMonitoredObjectTypeFails)
    {
        string key = "prot_nhg_monitor_bad_type";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        /* The advertised type list is authoritative, so a type outside it --
         * here the switch object itself -- is refused before any SAI call and
         * the group stays SW-driven. */
        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_member_attribute(_, _)).Times(0);

        EXPECT_FALSE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, gSwitchId));
        EXPECT_FALSE(gNhgOrch->getProtNhg(key).isHwAutonomous());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, AttachNullMonitoredObjectFails)
    {
        string key = "prot_nhg_monitor_null";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_FALSE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, SAI_NULL_OBJECT_ID));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, AttachMonitoredObjectNonExistentNhgFails)
    {
        NextHopKey nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        EXPECT_FALSE(gNhgOrch->attachProtNhgMonitoredObject(
            "no_such_key", nh, monitoredOid()));
        EXPECT_FALSE(gNhgOrch->detachProtNhgMonitoredObject("no_such_key", nh));
    }

    TEST_F(ProtNhgTest, AttachMonitoredObjectNonExistentMemberFails)
    {
        string key = "prot_nhg_monitor_bad_mbr";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey unknown_nh(IpAddress("10.0.0.99"), string("Ethernet0"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_FALSE(gNhgOrch->attachProtNhgMonitoredObject(
            key, unknown_nh, monitoredOid()));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, ObservedRoleNonExistentNhgFails)
    {
        NextHopKey nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        sai_next_hop_group_member_observed_role_t role;
        EXPECT_FALSE(gNhgOrch->getProtNhgMemberObservedRole("no_such_key", nh, role));
    }

    TEST_F(ProtNhgTest, AllObservedRolesNonExistentNhgFails)
    {
        map<ProtNhgRole, sai_next_hop_group_member_observed_role_t> roles;
        EXPECT_FALSE(gNhgOrch->getProtNhgAllObservedRoles("no_such_key", roles));
    }

    TEST_F(ProtNhgTest, CreateSaiFailure)
    {
        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group(_, _, _, _))
            .WillOnce(Return(SAI_STATUS_FAILURE));

        string key = "prot_nhg_sai_fail";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        EXPECT_FALSE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_FALSE(gNhgOrch->hasProtNhg(key));

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, HasAndGetIdForNonExistentKey)
    {
        EXPECT_FALSE(gNhgOrch->hasProtNhg("ghost"));
        EXPECT_EQ(gNhgOrch->getProtNhgId("ghost"), SAI_NULL_OBJECT_ID);
    }

    TEST_F(ProtNhgTest, SyncAlreadySynced)
    {
        string key = "prot_nhg_double_sync";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        auto &nhg = const_cast<ProtNhg&>(gNhgOrch->getProtNhg(key));
        EXPECT_TRUE(nhg.sync());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, SyncFailsWhenPrimaryAndStandbyAreIdentical)
    {
        NextHopKey nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        registerNextHop(nh);

        /*
         * Members are keyed by role, so both legs are present here -- but they
         * resolve to the same next hop, which is a protection group that cannot
         * protect anything. sync() must reject it.
         */
        ProtNhg nhg("prot_nhg_dup_nh", nh, nh);
        EXPECT_EQ(nhg.getSize(), 2u);
        EXPECT_FALSE(nhg.sync());
        EXPECT_FALSE(nhg.isSynced());

        unregisterNextHop(nh);
    }

    /* Members are keyed by role, so a same-role pair would collapse into a
     * single member instead of forming a protection pair. */
    TEST_F(ProtNhgTest, SameRoleMemberPairIsRejected)
    {
        NextHopKey nh1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey nh2(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(nh1);
        registerNextHop(nh2);

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group(_, _, _, _)).Times(0);

        ProtNhg nhg("prot_nhg_same_role",
                    ProtNhgMember::nextHop(ProtNhgRole::PRIMARY, nh1),
                    ProtNhgMember::nextHop(ProtNhgRole::PRIMARY, nh2));

        EXPECT_EQ(nhg.getSize(), 0u);
        EXPECT_FALSE(nhg.sync());
        EXPECT_FALSE(nhg.isSynced());

        unregisterNextHop(nh1);
        unregisterNextHop(nh2);
    }

    TEST_F(ProtNhgTest, SyncMembersFailure)
    {
        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group_members(_, _, _, _, _, _, _))
            .WillOnce(
                [](sai_object_id_t, uint32_t count,
                   const uint32_t *, const sai_attribute_t **,
                   sai_bulk_op_error_mode_t,
                   sai_object_id_t *ids, sai_status_t *statuses) {
                    for (uint32_t i = 0; i < count; i++)
                    {
                        ids[i] = SAI_NULL_OBJECT_ID;
                        statuses[i] = SAI_STATUS_FAILURE;
                    }
                    return SAI_STATUS_FAILURE;
                });

        string key = "prot_nhg_sync_mbr_fail";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        /*
         * The SAI group object was created, but a member's SAI create failed.
         * Both next hops are already resolved, so validateNextHop() will never
         * re-fire to complete the member -- the failure has no retry path.
         * createProtNhg() therefore fails and tears the group down rather than
         * registering one that is permanently short a member. (An unresolved
         * next hop, which does self-heal, is covered by
         * UnresolvedMemberSyncedLaterViaValidateNextHop.)
         */
        EXPECT_FALSE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_FALSE(gNhgOrch->hasProtNhg(key));

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, UnresolvedMemberSyncedLaterViaValidateNextHop)
    {
        string key = "prot_nhg_unresolved";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));

        /* Only the primary's next hop is resolved; the standby's next hop
         * hasn't been learned by NeighOrch yet (e.g. ARP still pending). */
        registerNextHop(primary_nh);

        EXPECT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        ASSERT_TRUE(gNhgOrch->hasProtNhg(key));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_NE(nhg.getId(), SAI_NULL_OBJECT_ID);

        /* Both members must still be tracked -- the unresolved standby must
         * not have been dropped from the group (Tamer's "zero members"
         * concern from the original review). */
        EXPECT_EQ(nhg.getSize(), 2u);

        const ProtNhgMember *primary = nhg.getPrimaryMember();
        ASSERT_NE(primary, nullptr);
        EXPECT_TRUE(primary->isSynced());

        const ProtNhgMember *standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        EXPECT_FALSE(standby->isSynced());

        /* The standby's next hop resolves; NeighOrch::addNextHop() would
         * call gNhgOrch->validateNextHop() at this point. */
        registerNextHop(standby_nh);
        EXPECT_TRUE(gNhgOrch->validateNextHop(standby_nh));

        standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        EXPECT_TRUE(standby->isSynced());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, ValidateNextHopNoOpWhenMemberNotFound)
    {
        NextHopKey unrelated_nh(IpAddress("10.0.0.200"), string("Ethernet8"));

        /* No group exists yet, so this doesn't exercise ProtNhg's own guard. */
        EXPECT_TRUE(gNhgOrch->validateNextHop(unrelated_nh));
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(unrelated_nh));

        /* Call directly, bypassing NhgOrch's guard, to test ProtNhg's own. */
        string key = "prot_nhg_unrelated_member";
        NextHopKey primary_nh(IpAddress("10.0.1.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.1.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        ProtNhg &nhg = *gNhgOrch->m_protNhgs.at(key).nhg;

        /* No member resolves to unrelated_nh, so this must be a no-op. */
        EXPECT_TRUE(nhg.validateNextHop(unrelated_nh));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /*
     * NeighOrch calls invalidateNextHop() when an interface goes down. A
     * protection NHG keeps both legs programmed and switches over instead, so
     * the call must leave its members alone.
     */
    TEST_F(ProtNhgTest, InvalidateNextHopLeavesProtectionMembersProgrammed)
    {
        string key = "prot_nhg_invalidate";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        ASSERT_NE(nhg.getPrimaryMember(), nullptr);
        ASSERT_NE(nhg.getStandbyMember(), nullptr);
        ASSERT_TRUE(nhg.getPrimaryMember()->isSynced());
        ASSERT_TRUE(nhg.getStandbyMember()->isSynced());

        sai_object_id_t primary_gm_id = nhg.getPrimaryMember()->getId();
        sai_object_id_t standby_gm_id = nhg.getStandbyMember()->getId();

        /* e.g. either interface goes down. */
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(standby_nh));
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(primary_nh));

        EXPECT_TRUE(nhg.getPrimaryMember()->isSynced());
        EXPECT_TRUE(nhg.getStandbyMember()->isSynced());

        /* The SAI members were not torn down and recreated either. */
        EXPECT_EQ(nhg.getPrimaryMember()->getId(), primary_gm_id);
        EXPECT_EQ(nhg.getStandbyMember()->getId(), standby_gm_id);

        /* Coming back up is a no-op for an already synced member. */
        EXPECT_TRUE(gNhgOrch->validateNextHop(standby_nh));
        EXPECT_TRUE(nhg.getStandbyMember()->isSynced());
        EXPECT_EQ(nhg.getStandbyMember()->getId(), standby_gm_id);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, SetAdminRoleUnsyncedNhg)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        ProtNhg nhg("unsynced_nhg", primary_nh, standby_nh);

        /* Attaching before sync only records the intent, so the group counts
         * as HW-autonomous and the write is rejected by the sync guard. */
        ASSERT_TRUE(nhg.updateMemberMonitoredObject(primary_nh, monitoredOid()));
        ASSERT_TRUE(nhg.isHwAutonomous());

        EXPECT_FALSE(nhg.setAdminRole(SAI_NEXT_HOP_GROUP_ADMIN_ROLE_PRIMARY));
    }

    TEST_F(ProtNhgTest, SetAdminRoleOnSwDrivenNhgFails)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        ProtNhg nhg("sw_driven_nhg", primary_nh, standby_nh);

        ASSERT_FALSE(nhg.isHwAutonomous());
        EXPECT_FALSE(nhg.setAdminRole(SAI_NEXT_HOP_GROUP_ADMIN_ROLE_PRIMARY));
    }

    TEST_F(ProtNhgTest, UpdateMonitoredObjectUnsynced)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        ProtNhg nhg("unsynced_mon", primary_nh, standby_nh);
        EXPECT_TRUE(nhg.updateMemberMonitoredObject(standby_nh, monitoredOid()));
    }

    TEST_F(ProtNhgTest, UpdateMonitoredObjectSaiFailure)
    {
        string key = "prot_nhg_mon_sai_fail";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_member_attribute(_, _))
            .WillOnce(Return(SAI_STATUS_FAILURE));

        EXPECT_FALSE(gNhgOrch->attachProtNhgMonitoredObject(
            key, standby_nh, monitoredOid()));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, ObservedRoleUnsyncedMember)
    {
        string key = "prot_nhg_obs_unsynced";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        sai_next_hop_group_member_observed_role_t role;
        EXPECT_FALSE(gNhgOrch->getProtNhgMemberObservedRole(
            key, primary_nh, role));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, ObservedRoleSuccess)
    {
        string key = "prot_nhg_obs_ok";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        auto old_get_fn =
            ut_sai_next_hop_group_api.get_next_hop_group_member_attribute;
        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            [](sai_object_id_t, uint32_t, sai_attribute_t *attr_list)
                -> sai_status_t {
                attr_list[0].value.s32 = 0;
                return SAI_STATUS_SUCCESS;
            };

        sai_next_hop_group_member_observed_role_t role;
        EXPECT_TRUE(gNhgOrch->getProtNhgMemberObservedRole(
            key, standby_nh, role));
        EXPECT_EQ(static_cast<int32_t>(role), 0);

        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            old_get_fn;
        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, ObservedRoleSaiFailure)
    {
        string key = "prot_nhg_obs_fail";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        auto old_get_fn =
            ut_sai_next_hop_group_api.get_next_hop_group_member_attribute;
        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            [](sai_object_id_t, uint32_t, sai_attribute_t *)
                -> sai_status_t {
                return SAI_STATUS_FAILURE;
            };

        sai_next_hop_group_member_observed_role_t role;
        EXPECT_FALSE(gNhgOrch->getProtNhgMemberObservedRole(
            key, standby_nh, role));

        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            old_get_fn;
        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, GetMemberObservedRoleNotFound)
    {
        string key = "prot_nhg_obs_notfound";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey unknown_nh(IpAddress("10.0.0.99"), string("Ethernet0"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        sai_next_hop_group_member_observed_role_t role;
        EXPECT_FALSE(gNhgOrch->getProtNhgMemberObservedRole(
            key, unknown_nh, role));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, GetAllMemberObservedRolesSuccess)
    {
        string key = "prot_nhg_all_obs";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        auto old_get_fn =
            ut_sai_next_hop_group_api.get_next_hop_group_member_attribute;
        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            [](sai_object_id_t, uint32_t, sai_attribute_t *attr_list)
                -> sai_status_t {
                attr_list[0].value.s32 = 0;
                return SAI_STATUS_SUCCESS;
            };

        map<ProtNhgRole, sai_next_hop_group_member_observed_role_t> roles;
        EXPECT_TRUE(gNhgOrch->getProtNhgAllObservedRoles(key, roles));
        EXPECT_EQ(roles.size(), 2u);

        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            old_get_fn;
        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, GetAllMemberObservedRolesSaiFailure)
    {
        string key = "prot_nhg_all_obs_fail";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        auto old_get_fn =
            ut_sai_next_hop_group_api.get_next_hop_group_member_attribute;
        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            [](sai_object_id_t, uint32_t, sai_attribute_t *)
                -> sai_status_t {
                return SAI_STATUS_FAILURE;
            };

        map<ProtNhgRole, sai_next_hop_group_member_observed_role_t> roles;
        EXPECT_FALSE(gNhgOrch->getProtNhgAllObservedRoles(key, roles));
        EXPECT_TRUE(roles.empty());

        ut_sai_next_hop_group_api.get_next_hop_group_member_attribute =
            old_get_fn;
        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, RemoveProtNhgSaiFailure)
    {
        string key = "prot_nhg_remove_fail";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    remove_next_hop_group(_))
            .WillOnce(Return(SAI_STATUS_FAILURE))
            .WillRepeatedly(Return(SAI_STATUS_SUCCESS));

        EXPECT_FALSE(gNhgOrch->removeProtNhg(key));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, ProtNhgInlineMethods)
    {
        string key = "prot_nhg_inline";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_FALSE(nhg.isTemp());
        EXPECT_EQ(nhg.getNhgKey(), NextHopGroupKey());
        EXPECT_EQ(nhg.to_string(), key);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, MemberToString)
    {
        string key = "prot_nhg_mbr_str";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        const ProtNhgMember *standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        string sstr = standby->to_string();
        EXPECT_FALSE(sstr.empty());
        EXPECT_NE(sstr.find("standby"), string::npos);

        const ProtNhgMember *primary = nhg.getPrimaryMember();
        ASSERT_NE(primary, nullptr);
        string pstr = primary->to_string();
        EXPECT_NE(pstr.find("primary"), string::npos);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, MemberRemoveUnsynced)
    {
        NextHopKey nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        ProtNhgMember member = ProtNhgMember::nextHop(ProtNhgRole::PRIMARY, nh);

        EXPECT_FALSE(member.isSynced());
        member.remove();
        EXPECT_FALSE(member.isSynced());
    }

    TEST_F(ProtNhgTest, MoveConstructor)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        ProtNhg nhg1("nhg_move", primary_nh, standby_nh);
        ProtNhg nhg2(std::move(nhg1));

        EXPECT_NE(nhg2.getStandbyMember(), nullptr);
        EXPECT_EQ(nhg2.to_string(), "nhg_move");
    }

    TEST_F(ProtNhgTest, SyncWithMonitoredObject)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        sai_object_id_t session_oid = 0xABCD;
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ProtNhg nhg("nhg_mon_sync", primary_nh, standby_nh);

        EXPECT_TRUE(nhg.updateMemberMonitoredObject(standby_nh, session_oid));
        EXPECT_TRUE(nhg.sync());
        EXPECT_TRUE(nhg.isSynced());

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    static uint64_t ecmp_nhg_oid_counter = 0x7000000;

    /* Helper: register a fake synced ECMP NHG in gNhgOrch under an index.
     * Directly assigns a SAI OID instead of calling sync(), which would
     * try to resolve individual NHs through NeighOrch.
     */
    static void addEcmpNhg(const string &index, const NextHopGroupKey &nhg_key,
                           bool is_temp = false)
    {
        auto nhg = make_unique<NextHopGroup>(nhg_key, is_temp);
        nhg->m_id = ++ecmp_nhg_oid_counter;
        gNhgOrch->m_syncdNextHopGroups.emplace(
            index, NhgEntry<NextHopGroup>(move(nhg)));
    }

    static void removeEcmpNhg(const string &index)
    {
        auto it = gNhgOrch->m_syncdNextHopGroups.find(index);
        if (it != gNhgOrch->m_syncdNextHopGroups.end())
        {
            it->second.nhg->m_id = SAI_NULL_OBJECT_ID;
            gNhgOrch->m_syncdNextHopGroups.erase(it);
        }
    }

    /* --- Owned member groups: the protection group creates its own legs --- */

    TEST_F(ProtNhgTest, CreateProtNhgWithOwnedNhgs)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey s2(IpAddress("10.0.0.101"), string("Ethernet4"));
        registerNextHop(p1);
        registerNextHop(p2);
        registerNextHop(s1);
        registerNextHop(s2);

        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4");

        uint32_t grp_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP);

        string key = "prot_nhg_owned";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));
        EXPECT_NE(gNhgOrch->getProtNhgId(key), SAI_NULL_OBJECT_ID);

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);

        const ProtNhgMember *primary = nhg.getPrimaryMember();
        ASSERT_NE(primary, nullptr);
        EXPECT_EQ(primary->getType(), ProtNhgMemberType::OWNED_NHG);
        EXPECT_TRUE(primary->isRecursive());
        EXPECT_TRUE(primary->isSynced());
        EXPECT_NE(primary->getNhId(), SAI_NULL_OBJECT_ID);

        const ProtNhgMember *standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        EXPECT_EQ(standby->getType(), ProtNhgMemberType::OWNED_NHG);
        EXPECT_NE(standby->getNhId(), primary->getNhId());

        /* Owned legs belong to the protection group alone, so they are not
         * registered with NhgOrch under any index -- least of all their own
         * membership string. */
        EXPECT_FALSE(gNhgOrch->hasNhg(primary_nhg_key.to_string()));
        EXPECT_FALSE(gNhgOrch->hasNhg(standby_nhg_key.to_string()));

        /* Two owned ECMP groups plus the protection group itself. */
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP), grp_before + 3);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));

        /* Removing the protection group takes its owned legs with it. */
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP), grp_before);

        unregisterNextHop(p1);
        unregisterNextHop(p2);
        unregisterNextHop(s1);
        unregisterNextHop(s2);
    }

    /*
     * Owned legs are independent groups, so legs that share a next hop are no
     * longer a problem. The old constructor keyed each member on
     * *nhg_key.getNextHops().begin() and collapsed in this case.
     */
    TEST_F(ProtNhgTest, OwnedNhgsMayOverlapInMembership)
    {
        NextHopKey shared_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s2(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(shared_nh);
        registerNextHop(p2);
        registerNextHop(s2);

        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.1@Ethernet0,10.0.0.100@Ethernet4");

        string key = "prot_nhg_owned_overlap";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_EQ(nhg.getSize(), 2u);
        EXPECT_NE(nhg.getPrimaryMember()->getNhId(),
                  nhg.getStandbyMember()->getNhId());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(shared_nh);
        unregisterNextHop(p2);
        unregisterNextHop(s2);
    }

    /*
     * A non-recursive group of one next hop aliases that next hop rather than
     * creating a SAI group of its own, so an owned leg built from one next hop
     * costs nothing. This is the over-reservation the capacity check accepts.
     */
    TEST_F(ProtNhgTest, SingleNextHopOwnedLegTakesNoGroup)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        sai_object_id_t p1_id = 0x8100001;
        sai_object_id_t s1_id = 0x8100002;
        registerNextHop(p1, p1_id);
        registerNextHop(s1, s1_id);

        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");

        uint32_t grp_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP);

        string key = "prot_owned_single";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));

        /* Only the protection group itself is charged. */
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP), grp_before + 1);

        /* Each member points straight at its leg's single next hop. */
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_EQ(nhg.getPrimaryMember()->getNhId(), p1_id);
        EXPECT_EQ(nhg.getStandbyMember()->getNhId(), s1_id);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP), grp_before);

        unregisterNextHop(p1);
        unregisterNextHop(s1);
    }

    /*
     * Nothing resolved at create time. The SAI protection group is still
     * created -- that is what makes it registerable and lets the legs fill in
     * later -- and each member completes independently.
     */
    TEST_F(ProtNhgTest, BothOwnedLegsUnresolvedAtCreate)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));

        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");

        string key = "prot_owned_both_deferred";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_TRUE(nhg.isSynced());
        EXPECT_FALSE(nhg.getPrimaryMember()->isSynced());
        EXPECT_FALSE(nhg.getStandbyMember()->isSynced());

        registerNextHop(p1);
        EXPECT_TRUE(gNhgOrch->validateNextHop(p1));
        EXPECT_TRUE(nhg.getPrimaryMember()->isSynced());
        EXPECT_FALSE(nhg.getStandbyMember()->isSynced());

        registerNextHop(s1);
        EXPECT_TRUE(gNhgOrch->validateNextHop(s1));
        EXPECT_TRUE(nhg.getStandbyMember()->isSynced());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(p1);
        unregisterNextHop(s1);
    }

    /*
     * Identical legs protect nothing. ProtNhg::sync() catches this by
     * comparing resolved SAI IDs, but owning the legs gives two distinct
     * groups with different IDs, so the pair has to be rejected up front.
     */
    TEST_F(ProtNhgTest, CreateProtNhgWithIdenticalOwnedLegsFails)
    {
        NextHopKey nh1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey nh2(IpAddress("10.0.0.2"), string("Ethernet0"));
        registerNextHop(nh1);
        registerNextHop(nh2);

        NextHopGroupKey nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");

        uint32_t grp_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP);

        EXPECT_FALSE(gNhgOrch->createProtNhg("prot_identical_legs",
                                              nhg_key, nhg_key));
        EXPECT_FALSE(gNhgOrch->hasProtNhg("prot_identical_legs"));

        /* Rejected before anything was built, so nothing to clean up. */
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP), grp_before);

        unregisterNextHop(nh1);
        unregisterNextHop(nh2);
    }

    TEST_F(ProtNhgTest, CreateProtNhgWithNhgKeysEmptyPrimary)
    {
        NextHopGroupKey empty_primary;
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");

        EXPECT_FALSE(gNhgOrch->createProtNhg("prot_empty_primary",
                                              empty_primary,
                                              standby_nhg_key));
    }

    TEST_F(ProtNhgTest, CreateProtNhgWithNhgKeysEmptyStandby)
    {
        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0");
        NextHopGroupKey empty_standby;

        EXPECT_FALSE(gNhgOrch->createProtNhg("prot_empty_standby",
                                              primary_nhg_key,
                                              empty_standby));
    }

    /* --- Shared member groups: referenced by their NhgOrch index --- */

    TEST_F(ProtNhgTest, CreateProtNhgWithSharedNhgs)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        string key = "prot_nhg_shared";
        ASSERT_TRUE(gNhgOrch->createProtNhgShared(key, "ID100", "ID200"));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);

        const ProtNhgMember *primary = nhg.getPrimaryMember();
        ASSERT_NE(primary, nullptr);
        EXPECT_EQ(primary->getType(), ProtNhgMemberType::SHARED_NHG);
        EXPECT_TRUE(primary->isRecursive());
        EXPECT_EQ(primary->getNhgIndex(), "ID100");
        EXPECT_EQ(primary->getNhId(), gNhgOrch->getNhg("ID100").getId());

        const ProtNhgMember *standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        EXPECT_EQ(standby->getNhgIndex(), "ID200");
        EXPECT_EQ(standby->getNhId(), gNhgOrch->getNhg("ID200").getId());

        /* Referenced legs are pinned so NhgOrch will not remove them. */
        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID100").ref_count, 1u);
        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID200").ref_count, 1u);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));

        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID100").ref_count, 0u);
        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID200").ref_count, 0u);

        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    /* The same leg may back several protection groups. */
    TEST_F(ProtNhgTest, SharedNhgMayBackSeveralProtectionGroups)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));
        addEcmpNhg("ID300", NextHopGroupKey("10.0.0.200@Ethernet8"));

        ASSERT_TRUE(gNhgOrch->createProtNhgShared("prot_a", "ID100", "ID200"));
        ASSERT_TRUE(gNhgOrch->createProtNhgShared("prot_b", "ID100", "ID300"));

        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID100").ref_count, 2u);

        ASSERT_TRUE(gNhgOrch->removeProtNhg("prot_a"));
        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID100").ref_count, 1u);

        ASSERT_TRUE(gNhgOrch->removeProtNhg("prot_b"));
        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID100").ref_count, 0u);

        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
        removeEcmpNhg("ID300");
    }

    /*
     * A group is named by its index, never by its membership. Passing the
     * membership string must not resolve to anything -- this is the key-space
     * confusion the recursive API originally had.
     */
    TEST_F(ProtNhgTest, SharedNhgMembershipStringIsNotAnIndex)
    {
        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");

        addEcmpNhg("ID100", primary_nhg_key);
        addEcmpNhg("ID200", standby_nhg_key);

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group(_, _, _, _)).Times(0);

        EXPECT_FALSE(gNhgOrch->createProtNhgShared("prot_membership_key",
                                                   primary_nhg_key.to_string(),
                                                   standby_nhg_key.to_string()));
        EXPECT_FALSE(gNhgOrch->hasProtNhg("prot_membership_key"));

        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    TEST_F(ProtNhgTest, CreateProtNhgSharedPrimaryNotFound)
    {
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        EXPECT_FALSE(gNhgOrch->createProtNhgShared("prot_no_primary",
                                                   "ID100", "ID200"));
        EXPECT_FALSE(gNhgOrch->hasProtNhg("prot_no_primary"));

        removeEcmpNhg("ID200");
    }

    TEST_F(ProtNhgTest, CreateProtNhgSharedStandbyNotFound)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0"));

        EXPECT_FALSE(gNhgOrch->createProtNhgShared("prot_no_standby",
                                                   "ID100", "ID200"));
        EXPECT_FALSE(gNhgOrch->hasProtNhg("prot_no_standby"));

        removeEcmpNhg("ID100");
    }

    TEST_F(ProtNhgTest, CreateProtNhgSharedEmptyIndexFails)
    {
        EXPECT_FALSE(gNhgOrch->createProtNhgShared("prot_empty_index", "", "ID200"));
        EXPECT_FALSE(gNhgOrch->createProtNhgShared("prot_empty_index", "ID100", ""));
    }

    /*
     * A temporary group stands for a single next hop of the set that was asked
     * for, and it is replaced by a different SAI object when promoted, so it
     * must not back a protection leg.
     */
    TEST_F(ProtNhgTest, CreateProtNhgSharedRejectsTemporaryLeg)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0"), true);
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group(_, _, _, _)).Times(0);

        EXPECT_FALSE(gNhgOrch->createProtNhgShared("prot_temp_leg",
                                                   "ID100", "ID200"));
        EXPECT_FALSE(gNhgOrch->hasProtNhg("prot_temp_leg"));

        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    TEST_F(ProtNhgTest, CreateProtNhgSharedRejectsRecursiveLeg)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));
        gNhgOrch->m_syncdNextHopGroups.at("ID200").nhg->setRecursive(true);

        EXPECT_FALSE(gNhgOrch->createProtNhgShared("prot_recursive_leg",
                                                   "ID100", "ID200"));
        EXPECT_FALSE(gNhgOrch->hasProtNhg("prot_recursive_leg"));

        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    TEST_F(ProtNhgTest, CreateProtNhgSharedAutoKey)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        string expected_key = NhgOrch::buildProtNhgSharedKey("ID100", "ID200");
        EXPECT_FALSE(expected_key.empty());

        ASSERT_TRUE(gNhgOrch->createProtNhgShared("ID100", "ID200"));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(expected_key));

        /* Idempotent, like the other create overloads. */
        EXPECT_TRUE(gNhgOrch->createProtNhgShared("ID100", "ID200"));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(expected_key));

        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    /* --- Nested legs, owned and shared alike --- */

    /*
     * The two legs need not be the same member type. There is no create API
     * for this pairing yet, so it goes through the general member-pair
     * constructor the way a future consumer would.
     */
    TEST_F(ProtNhgTest, MixedOwnedAndSharedLegs)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        registerNextHop(p1);
        registerNextHop(p2);

        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        /* The owned leg is synced by whoever builds it, as createOwnedNhg()
         * does for the NextHopGroupKey-pair API. */
        auto owned = make_unique<NextHopGroup>(
            NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"), false);
        ASSERT_TRUE(owned->sync());

        ProtNhg nhg("prot_mixed",
                    ProtNhgMember::ownedNhg(ProtNhgRole::PRIMARY, move(owned)),
                    ProtNhgMember::sharedNhg(ProtNhgRole::STANDBY, "ID200"));

        ASSERT_TRUE(nhg.sync());
        EXPECT_EQ(nhg.getSize(), 2u);

        const ProtNhgMember *primary = nhg.getPrimaryMember();
        const ProtNhgMember *standby = nhg.getStandbyMember();
        ASSERT_NE(primary, nullptr);
        ASSERT_NE(standby, nullptr);
        EXPECT_EQ(primary->getType(), ProtNhgMemberType::OWNED_NHG);
        EXPECT_EQ(standby->getType(), ProtNhgMemberType::SHARED_NHG);
        EXPECT_TRUE(primary->isSynced());
        EXPECT_TRUE(standby->isSynced());
        EXPECT_NE(primary->getNhId(), standby->getNhId());

        /* Only the shared leg is anyone else's business, so only it takes a
         * reference. */
        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID200").ref_count, 1u);

        ASSERT_TRUE(nhg.remove());
        EXPECT_EQ(gNhgOrch->m_syncdNextHopGroups.at("ID200").ref_count, 0u);

        removeEcmpNhg("ID200");
        unregisterNextHop(p1);
        unregisterNextHop(p2);
    }

    /*
     * A nested leg has no next hop identity, so role addressing is the only
     * way to put an N:M group into HW-autonomous mode.
     */
    TEST_F(ProtNhgTest, AttachMonitoredObjectToNestedLegByRole)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey s2(IpAddress("10.0.0.101"), string("Ethernet4"));
        registerNextHop(p1);
        registerNextHop(p2);
        registerNextHop(s1);
        registerNextHop(s2);

        string key = "prot_nested_monitor";
        ASSERT_TRUE(gNhgOrch->createProtNhg(
            key,
            NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"),
            NextHopGroupKey("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4")));

        EXPECT_FALSE(gNhgOrch->getProtNhg(key).isHwAutonomous());

        EXPECT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, ProtNhgRole::PRIMARY, monitoredOid()));
        EXPECT_TRUE(gNhgOrch->getProtNhg(key).isHwAutonomous());

        EXPECT_TRUE(gNhgOrch->detachProtNhgMonitoredObject(key,
                                                            ProtNhgRole::PRIMARY));
        EXPECT_FALSE(gNhgOrch->getProtNhg(key).isHwAutonomous());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(p1);
        unregisterNextHop(p2);
        unregisterNextHop(s1);
        unregisterNextHop(s2);
    }

    /*
     * The next hops inside a nested leg do not name it: next-hop addressing
     * matches only individual-next-hop members, which is why the role-addressed
     * overloads exist.
     */
    TEST_F(ProtNhgTest, NestedLegIsNotAddressableByNextHop)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey s2(IpAddress("10.0.0.101"), string("Ethernet4"));
        registerNextHop(p1);
        registerNextHop(p2);
        registerNextHop(s1);
        registerNextHop(s2);

        string key = "prot_nested_addressing";
        ASSERT_TRUE(gNhgOrch->createProtNhg(
            key,
            NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"),
            NextHopGroupKey("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4")));

        ProtNhgRole role;
        EXPECT_FALSE(gNhgOrch->getProtNhg(key).getMemberRole(p1, role));

        EXPECT_FALSE(gNhgOrch->attachProtNhgMonitoredObject(key, p1,
                                                             monitoredOid()));

        sai_next_hop_group_member_observed_role_t observed;
        EXPECT_FALSE(gNhgOrch->getProtNhgMemberObservedRole(key, p1, observed));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(p1);
        unregisterNextHop(p2);
        unregisterNextHop(s1);
        unregisterNextHop(s2);
    }

    /* to_string() names what the member forwards to, which differs per type. */
    TEST_F(ProtNhgTest, MemberToStringForNestedLegs)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey s2(IpAddress("10.0.0.101"), string("Ethernet4"));
        registerNextHop(p1);
        registerNextHop(p2);
        registerNextHop(s1);
        registerNextHop(s2);

        string owned_key = "prot_str_owned";
        ASSERT_TRUE(gNhgOrch->createProtNhg(
            owned_key,
            NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"),
            NextHopGroupKey("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4")));

        string owned_str = gNhgOrch->getProtNhg(owned_key)
                                    .getPrimaryMember()->to_string();
        EXPECT_NE(owned_str.find("owned NHG"), string::npos);
        EXPECT_NE(owned_str.find("primary"), string::npos);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(owned_key));

        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        string shared_key = "prot_str_shared";
        ASSERT_TRUE(gNhgOrch->createProtNhgShared(shared_key, "ID100", "ID200"));

        string shared_str = gNhgOrch->getProtNhg(shared_key)
                                     .getStandbyMember()->to_string();
        EXPECT_NE(shared_str.find("shared NHG ID200"), string::npos);
        EXPECT_NE(shared_str.find("standby"), string::npos);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(shared_key));
        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
        unregisterNextHop(p1);
        unregisterNextHop(p2);
        unregisterNextHop(s1);
        unregisterNextHop(s2);
    }

    /* Every protection NHG is created with the one protection type; there is
     * no separate HW-protection group type. */
    TEST_F(ProtNhgTest, CreateUsesProtectionGroupType)
    {
        string key = "prot_nhg_type";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    create_next_hop_group(_, _, _, _))
            .WillOnce(
                [](sai_object_id_t *id, sai_object_id_t,
                   uint32_t attr_count, const sai_attribute_t *attrs) {
                    for (uint32_t i = 0; i < attr_count; i++)
                    {
                        if (attrs[i].id == SAI_NEXT_HOP_GROUP_ATTR_TYPE)
                        {
                            EXPECT_EQ(attrs[i].value.s32,
                                      SAI_NEXT_HOP_GROUP_TYPE_PROTECTION);
                        }
                    }
                    *id = 0xAA00;
                    return SAI_STATUS_SUCCESS;
                });

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, SetSwitchoverSuccess)
    {
        string key = "prot_nhg_switchover";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_attribute(_, _))
            .Times(1)
            .WillOnce(Return(SAI_STATUS_SUCCESS));

        EXPECT_TRUE(gNhgOrch->setProtNhgSwitchover(key, true));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, SetSwitchoverOnHwAutonomousNhgFails)
    {
        string key = "prot_nhg_switchover_hw";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        ASSERT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, monitoredOid()));

        /* The hardware owns the decision now, so software must not trigger
         * a switchover behind its back. */
        EXPECT_FALSE(gNhgOrch->setProtNhgSwitchover(key, true));

        /* Detaching hands the trigger back. */
        ASSERT_TRUE(gNhgOrch->detachProtNhgMonitoredObject(key, primary_nh));
        EXPECT_TRUE(gNhgOrch->setProtNhgSwitchover(key, true));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, SetSwitchoverNonExistentNhgFails)
    {
        EXPECT_FALSE(gNhgOrch->setProtNhgSwitchover("no_such_key", true));
    }

    TEST_F(ProtNhgTest, CreateProtNhgAutoKey)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        string expected_key = NhgOrch::buildProtNhgKey(primary_nh, standby_nh);
        EXPECT_FALSE(expected_key.empty());

        ASSERT_TRUE(gNhgOrch->createProtNhg(primary_nh, standby_nh));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(expected_key));

        EXPECT_TRUE(gNhgOrch->createProtNhg(primary_nh, standby_nh));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(expected_key));
        EXPECT_FALSE(gNhgOrch->hasProtNhg(expected_key));

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, CreateProtNhgAutoKeyWithNhgKeys)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(p1);
        registerNextHop(s1);

        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");

        string expected_key = NhgOrch::buildProtNhgKey(primary_nhg_key,
                                                       standby_nhg_key);
        EXPECT_FALSE(expected_key.empty());

        ASSERT_TRUE(gNhgOrch->createProtNhg(primary_nhg_key, standby_nhg_key));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(expected_key));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(expected_key));

        unregisterNextHop(p1);
        unregisterNextHop(s1);
    }

    /* Owning a leg and sharing one are different key spaces, so the keys built
     * from them must not collide. */
    TEST_F(ProtNhgTest, OwnedAndSharedKeysDoNotCollide)
    {
        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");

        EXPECT_NE(NhgOrch::buildProtNhgKey(primary_nhg_key, standby_nhg_key),
                  NhgOrch::buildProtNhgSharedKey("ID100", "ID200"));
    }

    TEST_F(ProtNhgTest, BuildProtNhgKeyDiffersByPrimary)
    {
        NextHopKey nh_a(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey nh_b(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey standby(IpAddress("10.0.0.100"), string("Ethernet4"));

        string key_ab = NhgOrch::buildProtNhgKey(nh_a, standby);
        string key_ba = NhgOrch::buildProtNhgKey(nh_b, standby);

        EXPECT_NE(key_ab, key_ba);
    }

    /* --- Protection NHG key format --- */

    TEST_F(ProtNhgTest, BuildProtNhgKeyFromNextHops)
    {
        NextHopKey primary(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby(IpAddress("10.0.0.100"), string("Ethernet4"));

        string key = NhgOrch::buildProtNhgKey(primary, standby);
        EXPECT_EQ(key, "prot:10.0.0.1@Ethernet0|10.0.0.100@Ethernet4");
    }

    TEST_F(ProtNhgTest, BuildProtNhgKeyFromNhgKeys)
    {
        NextHopGroupKey primary("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby("10.0.0.100@Ethernet4");

        string key = NhgOrch::buildProtNhgKey(primary, standby);
        EXPECT_EQ(key.substr(0, 5), "prot:");
        EXPECT_NE(key.find(primary.to_string()), string::npos);
        EXPECT_NE(key.find(standby.to_string()), string::npos);
    }

    /* Membership alone identifies a group, so the key must not move when the
     * switchover mode does. */
    TEST_F(ProtNhgTest, KeyIsStableAcrossModeChanges)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        string key = NhgOrch::buildProtNhgKey(primary_nh, standby_nh);
        ASSERT_TRUE(gNhgOrch->createProtNhg(primary_nh, standby_nh));
        ASSERT_TRUE(gNhgOrch->hasProtNhg(key));

        sai_object_id_t nhg_id = gNhgOrch->getProtNhgId(key);

        ASSERT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, monitoredOid()));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));
        EXPECT_EQ(gNhgOrch->getProtNhgId(key), nhg_id);

        ASSERT_TRUE(gNhgOrch->detachProtNhgMonitoredObject(key, primary_nh));
        EXPECT_TRUE(gNhgOrch->hasProtNhg(key));
        EXPECT_EQ(gNhgOrch->getProtNhgId(key), nhg_id);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    TEST_F(ProtNhgTest, OwnedLegCompletedByValidateNextHop)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));

        /* The standby leg is unresolved at create time. It holds a single next
         * hop, so the leg takes no SAI ID of its own until that next hop turns
         * up -- which is what leaves the protection member unsynced. */
        registerNextHop(p1);
        registerNextHop(p2);

        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");

        string key = "prot_owned_deferred";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_EQ(nhg.getSize(), 2u);
        EXPECT_TRUE(nhg.getPrimaryMember()->isSynced());

        const ProtNhgMember *standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        EXPECT_FALSE(standby->isSynced());
        EXPECT_EQ(standby->getNhId(), SAI_NULL_OBJECT_ID);

        /* The standby leg's next hop turns up; NeighOrch::addNextHop() would
         * call gNhgOrch->validateNextHop() at this point. */
        registerNextHop(s1);
        EXPECT_TRUE(gNhgOrch->validateNextHop(s1));

        standby = nhg.getStandbyMember();
        ASSERT_NE(standby, nullptr);
        EXPECT_TRUE(standby->isSynced());
        EXPECT_NE(standby->getNhId(), SAI_NULL_OBJECT_ID);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(p1);
        unregisterNextHop(p2);
        unregisterNextHop(s1);
    }

    /*
     * An owned leg that synced with one of its next hops missing has to keep
     * growing afterwards, even though the protection member built on it is
     * already synced. Nobody else walks an owned group, so ProtNhg is the only
     * thing that can push the late next hop in.
     */
    TEST_F(ProtNhgTest, OwnedLegGrowsWhileProtectionMemberStaysSynced)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey s2(IpAddress("10.0.0.101"), string("Ethernet4"));

        /* p2 is deliberately left unresolved, so the primary leg takes a SAI
         * group but only one of its two members. */
        registerNextHop(p1);
        registerNextHop(s1);
        registerNextHop(s2);

        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4");

        string key = "prot_owned_grow";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        const ProtNhgMember *primary = nhg.getPrimaryMember();
        ASSERT_NE(primary, nullptr);
        EXPECT_TRUE(primary->isSynced());

        sai_object_id_t leg_id = primary->getNhId();
        uint32_t mbr_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER);

        registerNextHop(p2);
        EXPECT_TRUE(gNhgOrch->validateNextHop(p2));

        /* The late next hop became a member of the owned leg... */
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER),
                  mbr_before + 1);

        /* ...and the leg kept its SAI ID, so the protection member above it
         * never went stale. */
        EXPECT_EQ(primary->getNhId(), leg_id);
        EXPECT_TRUE(primary->isSynced());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(p1);
        unregisterNextHop(p2);
        unregisterNextHop(s1);
        unregisterNextHop(s2);
    }

    TEST_F(ProtNhgTest, SharedLegResolvesThroughItsIndex)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        string key = "prot_shared_resolve";
        ASSERT_TRUE(gNhgOrch->createProtNhgShared(key, "ID100", "ID200"));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);

        const ProtNhgMember *primary = nhg.getPrimaryMember();
        ASSERT_NE(primary, nullptr);
        EXPECT_TRUE(primary->isRecursive());
        EXPECT_TRUE(primary->isSynced());

        /* The member holds an index, not an OID, so it always reads the
         * group's current SAI ID rather than a cached one. */
        EXPECT_EQ(primary->getNhId(), gNhgOrch->getNhg("ID100").getId());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    /*
     * Updating a non-recursive group to or from a single next hop makes
     * NhgOrch replace its SAI object. The member programmed the old ID at
     * creation, so it has to be re-pointed at the new one.
     */
    TEST_F(ProtNhgTest, SharedLegOidChangeRepointsMember)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        string key = "prot_shared_repoint";
        ASSERT_TRUE(gNhgOrch->createProtNhgShared(key, "ID100", "ID200"));

        const ProtNhgMember *primary =
            gNhgOrch->getProtNhg(key).getPrimaryMember();
        ASSERT_NE(primary, nullptr);

        sai_object_id_t new_id = primary->getNhId() + 0x1000;
        gNhgOrch->m_syncdNextHopGroups.at("ID100").nhg->m_id = new_id;

        sai_object_id_t programmed = SAI_NULL_OBJECT_ID;
        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_member_attribute(_, _))
            .WillOnce([&](sai_object_id_t, const sai_attribute_t *attr) {
                if (attr->id == SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID)
                {
                    programmed = attr->value.oid;
                }
                return SAI_STATUS_SUCCESS;
            });

        gNhgOrch->updateProtNhgMembers("ID100");

        EXPECT_EQ(programmed, new_id);
        EXPECT_EQ(primary->getNhId(), new_id);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    /* An in-place membership update keeps the SAI object, so there is nothing
     * to re-point and no SAI call to make. */
    TEST_F(ProtNhgTest, SharedLegUpdateWithoutOidChangeIsNoOp)
    {
        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        string key = "prot_shared_noop";
        ASSERT_TRUE(gNhgOrch->createProtNhgShared(key, "ID100", "ID200"));

        EXPECT_CALL(*mock_sai_next_hop_group_api,
                    set_next_hop_group_member_attribute(_, _)).Times(0);

        gNhgOrch->updateProtNhgMembers("ID100");

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
    }

    /* --- Protection capabilities are published to STATE_DB --- */

    TEST_F(ProtNhgTest, ProtectionCapabilitiesPublishedToStateDb)
    {
        /* Undo PostSetUp()'s forced capability state so this test exercises
         * the real probe; it only cares about publish behavior, not the
         * specific values a mock switch reports. */
        gNhgOrch->m_protCapChecked = false;
        gNhgOrch->m_protectionSupported = false;
        gNhgOrch->m_backupGroupHintSupported = false;
        gNhgOrch->m_monitoredObjectTypes.clear();

        /* One probe must publish all four capability fields to the standard
         * switch capability row, whatever the platform reports. */
        bool protection = gNhgOrch->isProtectionSupported();
        bool hw_switchover = gNhgOrch->isHwSwitchoverSupported();
        bool hint = gNhgOrch->isBackupGroupHintSupported();

        /* get_switch_capability() leaves val untouched when the field is
         * absent, so start each read from a known sentinel. */
        auto readCapability = [](const string &field) {
            string val = "<unset>";
            gSwitchOrch->get_switch_capability(field, val);
            return val;
        };

        EXPECT_EQ(readCapability(SWITCH_CAPABILITY_TABLE_NHG_PROTECTION_CAPABLE),
                  protection ? "true" : "false");
        EXPECT_EQ(readCapability(SWITCH_CAPABILITY_TABLE_NHG_HW_SWITCHOVER_CAPABLE),
                  hw_switchover ? "true" : "false");
        EXPECT_EQ(readCapability(SWITCH_CAPABILITY_TABLE_NHG_BACKUP_GROUP_HINT_CAPABLE),
                  hint ? "true" : "false");

        /* Hardware switchover support is derived from the monitored object
         * type list, so the two must always agree. */
        EXPECT_EQ(readCapability(SWITCH_CAPABILITY_TABLE_NHG_MONITORED_OBJECT_TYPES).empty(),
                  !hw_switchover);

        /* The retired per-type fields must not be written. */
        EXPECT_EQ(readCapability("SW_NHG_PROTECTION_CAPABLE"), "<unset>");
        EXPECT_EQ(readCapability("HW_NHG_PROTECTION_CAPABLE"), "<unset>");
    }

    TEST_F(ProtNhgTest, CreateFailsWhenProtectionUnsupported)
    {
        /* Simulate an ASIC that doesn't support SAI_NEXT_HOP_GROUP_TYPE_PROTECTION. */
        gNhgOrch->m_protectionSupported = false;

        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        /* createProtNhg() must reject the request before ever touching SAI. */
        EXPECT_CALL(*mock_sai_next_hop_group_api, create_next_hop_group(_, _, _, _)).Times(0);

        string key = "prot_nhg_unsupported";
        EXPECT_FALSE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        EXPECT_FALSE(gNhgOrch->hasProtNhg(key));

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /* A platform with no monitored object support still gets working
     * protection NHGs; they just stay SW-driven. */
    TEST_F(ProtNhgTest, ProtectionWorksWithoutHwSwitchoverSupport)
    {
        gNhgOrch->m_monitoredObjectTypes.clear();
        EXPECT_FALSE(gNhgOrch->isHwSwitchoverSupported());

        string key = "prot_nhg_no_hw_switchover";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        /* No type is attachable, so every attach is refused ... */
        EXPECT_FALSE(gNhgOrch->attachProtNhgMonitoredObject(
            key, primary_nh, monitoredOid()));

        /* ... and the group keeps failing over under software control. */
        EXPECT_FALSE(gNhgOrch->getProtNhg(key).isHwAutonomous());
        EXPECT_TRUE(gNhgOrch->setProtNhgSwitchover(key, true));

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /* --- CRM resource accounting --- */

    TEST_F(ProtNhgTest, CrmAccountingOnCreateAndRemove)
    {
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));

        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        uint32_t grp_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP);
        uint32_t mbr_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER);

        string key = "prot_crm";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));

        /* One protection group with two synced members (1 primary + 1 standby). */
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP), grp_before + 1);
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), mbr_before + 2);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));

        /* Removal must release both the group and the member counters. */
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP), grp_before);
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), mbr_before);

        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /*
     * An unresolved member does not fail creation: the SAI group exists, the
     * member is tracked but unsynced, and validateNextHop() completes it when
     * the next hop resolves.
     */
    TEST_F(ProtNhgTest, UnresolvedMemberDefersCreate)
    {
        string key = "prot_nhg_unresolved_member";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(standby_nh);   /* primary deliberately unresolved */

        EXPECT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        ASSERT_TRUE(gNhgOrch->hasProtNhg(key));

        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_EQ(nhg.getSize(), 2u);
        ASSERT_NE(nhg.getPrimaryMember(), nullptr);
        EXPECT_FALSE(nhg.getPrimaryMember()->isSynced());
        ASSERT_NE(nhg.getStandbyMember(), nullptr);
        EXPECT_TRUE(nhg.getStandbyMember()->isSynced());

        /* The primary resolves; the deferred member is filled in. */
        registerNextHop(primary_nh);
        EXPECT_TRUE(gNhgOrch->validateNextHop(primary_nh));
        EXPECT_TRUE(nhg.getPrimaryMember()->isSynced());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /*
     * A shared leg is pruned by NhgOrch's ECMP loop, not by the protection
     * group, but the role is still the protection group's to derive when
     * the owner elected NEIGH_LIVENESS: losing the last live primary must
     * switch over on the down event itself, not on the next unrelated up.
     */
    TEST_F(ProtNhgTest, SharedLegLivenessSwitchesOverOnDownEvent)
    {
        NextHopKey p1(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey p2(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey s1(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(p1);
        registerNextHop(p2);
        registerNextHop(s1);

        addEcmpNhg("ID100", NextHopGroupKey("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0"));
        addEcmpNhg("ID200", NextHopGroupKey("10.0.0.100@Ethernet4"));

        string key = "prot_shared_liveness";
        ASSERT_TRUE(gNhgOrch->createProtNhgShared(key, "ID100", "ID200"));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_FALSE(nhg.isSwitchedOver());

        /* One primary of two: the leg is still live, no switchover. */
        unregisterNextHop(p1);
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(p1));
        EXPECT_FALSE(nhg.isSwitchedOver());

        /* The last primary: switch over in this same event. */
        unregisterNextHop(p2);
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(p2));
        EXPECT_TRUE(nhg.isSwitchedOver());

        /* Both outer members were left programmed throughout. */
        EXPECT_TRUE(nhg.getPrimaryMember()->isSynced());
        EXPECT_TRUE(nhg.getStandbyMember()->isSynced());

        /* A primary recovers: back to the primary. */
        registerNextHop(p1);
        EXPECT_TRUE(gNhgOrch->validateNextHop(p1));
        EXPECT_FALSE(nhg.isSwitchedOver());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        removeEcmpNhg("ID100");
        removeEcmpNhg("ID200");
        unregisterNextHop(p1);
        unregisterNextHop(p2);
        unregisterNextHop(s1);
    }

    /*
     * Attaching a monitored object clears SET_SWITCHOVER (upstream, so the
     * hardware is not fought); the cache must follow, and detach must land
     * the group on the right leg from current liveness rather than inherit
     * whatever the attribute held while the hardware was in charge.
     */
    TEST_F(ProtNhgTest, AttachDetachKeepsLivenessStateCoherent)
    {
        string key = "prot_liveness_attach_detach";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);

        /* Primary dies: switched over. */
        unregisterNextHop(primary_nh);
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(primary_nh));
        EXPECT_TRUE(nhg.isSwitchedOver());

        /* Attach clears the standing switchover; the cache says so too. */
        EXPECT_TRUE(gNhgOrch->attachProtNhgMonitoredObject(
            key, ProtNhgRole::PRIMARY, monitoredOid()));
        EXPECT_TRUE(nhg.isHwAutonomous());
        EXPECT_FALSE(nhg.isSwitchedOver());

        /* Liveness events are the hardware's business meanwhile. */
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(primary_nh));
        EXPECT_FALSE(nhg.isSwitchedOver());

        /* Detach: primary still dead, standby live -> switch over now,
         * not on some later unrelated event. */
        EXPECT_TRUE(gNhgOrch->detachProtNhgMonitoredObject(key, ProtNhgRole::PRIMARY));
        EXPECT_FALSE(nhg.isHwAutonomous());
        EXPECT_TRUE(nhg.isSwitchedOver());

        registerNextHop(primary_nh);
        EXPECT_TRUE(gNhgOrch->validateNextHop(primary_nh));
        EXPECT_FALSE(nhg.isSwitchedOver());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /* The owner's own setProtNhgSwitchover() is a write like any other: the
     * cache follows it, so a later election starts from the truth. */
    TEST_F(ProtNhgTest, OwnerSwitchoverIsSeenByLivenessCache)
    {
        string key = "prot_owner_switchover";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);

        EXPECT_TRUE(gNhgOrch->setProtNhgSwitchover(key, true));
        EXPECT_TRUE(nhg.isSwitchedOver());

        /* Electing liveness with a live primary switches back at once. */
        electLiveness(key);
        EXPECT_FALSE(nhg.isSwitchedOver());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /* Without an elected source a group follows upstream's contract: next
     * hops going down and coming back change nothing, the owner drives
     * setProtNhgSwitchover() itself. */
    TEST_F(ProtNhgTest, NoObservationSourceLeavesSwitchoverToOwner)
    {
        string key = "prot_no_observer";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_EQ(nhg.getObservationSource(), ProtNhgObservationSource::NONE);

        unregisterNextHop(primary_nh);
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(primary_nh));
        EXPECT_FALSE(nhg.isSwitchedOver());
        EXPECT_TRUE(nhg.getPrimaryMember()->isSynced());

        registerNextHop(primary_nh);
        EXPECT_TRUE(gNhgOrch->validateNextHop(primary_nh));
        EXPECT_FALSE(nhg.isSwitchedOver());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    /* 1:1 with liveness elected: the primary going down switches over and
     * leaves both outer members programmed; coming back switches back. */
    TEST_F(ProtNhgTest, SwitchoverAndSwitchbackOnPrimaryLiveness)
    {
        string key = "prot_liveness_1_1";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_EQ(nhg.getObservationSource(), ProtNhgObservationSource::NEIGH_LIVENESS);
        EXPECT_FALSE(nhg.isSwitchedOver());

        sai_object_id_t primary_gm = nhg.getPrimaryMember()->getId();
        sai_object_id_t standby_gm = nhg.getStandbyMember()->getId();

        unregisterNextHop(primary_nh);
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(primary_nh));
        EXPECT_TRUE(nhg.isSwitchedOver());
        EXPECT_EQ(nhg.getPrimaryMember()->getId(), primary_gm);
        EXPECT_EQ(nhg.getStandbyMember()->getId(), standby_gm);

        registerNextHop(primary_nh);
        EXPECT_TRUE(gNhgOrch->validateNextHop(primary_nh));
        EXPECT_FALSE(nhg.isSwitchedOver());
        EXPECT_EQ(nhg.getPrimaryMember()->getId(), primary_gm);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    // When the last primary goes down and no standby is live,
    // orchagent must NOT switch over onto the dead standby -- it stays
    // Primary_Active (black-hole) and self-heals when any path recovers.
    TEST_F(ProtNhgTest, NoSwitchoverWhenAllPathsDead)
    {
        string key = "prot_all_paths_dead";
        NextHopKey primary_nh(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));
        registerNextHop(primary_nh);
        registerNextHop(standby_nh);

        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nh, standby_nh));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        EXPECT_FALSE(nhg.isSwitchedOver());   // primary active

        // Standby goes down first: no switchover.
        unregisterNextHop(standby_nh);
        gNhgOrch->invalidateNextHop(standby_nh);
        EXPECT_FALSE(nhg.isSwitchedOver());

        // Now the primary goes down: no live standby to target, so the group
        // must NOT switch over.
        unregisterNextHop(primary_nh);
        gNhgOrch->invalidateNextHop(primary_nh);
        EXPECT_FALSE(nhg.isSwitchedOver());

        // Self-heal: standby recovers -> switchover is now permitted.
        registerNextHop(standby_nh);
        gNhgOrch->validateNextHop(standby_nh);
        EXPECT_TRUE(nhg.isSwitchedOver());

        // Primary recovers -> back to the primary.
        registerNextHop(primary_nh);
        gNhgOrch->validateNextHop(primary_nh);
        EXPECT_FALSE(nhg.isSwitchedOver());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_nh);
        unregisterNextHop(standby_nh);
    }

    // Two-level (owned legs) counterpart of NoSwitchoverWhenAllPathsDead for a
    // 2:2 group. When every primary AND every standby next hop is down,
    // orchagent must NOT switch onto the empty standby leg; it self-heals when
    // any standby next hop recovers.
    TEST_F(ProtNhgTest, TwoLevelNoSwitchoverWhenAllPathsDead)
    {
        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4");
        NextHopKey primary_a(IpAddress("10.0.0.1"), string("Ethernet0"));
        NextHopKey primary_b(IpAddress("10.0.0.2"), string("Ethernet0"));
        NextHopKey standby_a(IpAddress("10.0.0.100"), string("Ethernet4"));
        NextHopKey standby_b(IpAddress("10.0.0.101"), string("Ethernet4"));

        registerNhgKey(primary_nhg_key);
        registerNhgKey(standby_nhg_key);

        string key = "prot_two_level_all_dead";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);

        const ProtNhgMember *primaries = nhg.getPrimaryMember();
        ASSERT_NE(primaries, nullptr);
        ASSERT_EQ(primaries->getType(), ProtNhgMemberType::OWNED_NHG);
        EXPECT_FALSE(nhg.isSwitchedOver());   // primary active

        // Whole standby leg goes down first: no switchover (primary live).
        unregisterNextHop(standby_a);
        gNhgOrch->invalidateNextHop(standby_a);
        unregisterNextHop(standby_b);
        gNhgOrch->invalidateNextHop(standby_b);
        EXPECT_FALSE(nhg.isSwitchedOver());

        // Now the primary leg goes down: no live standby to target, so the
        // group must NOT switch over (black-hole until recovery).
        unregisterNextHop(primary_a);
        gNhgOrch->invalidateNextHop(primary_a);
        EXPECT_FALSE(nhg.isSwitchedOver());

        // The last live primary is different: emptying the active leg's inner
        // ECMP would leave it with no SAI members, which the adapter realizes
        // as a drop. With no live standby to switch to, keep that last member.
        uint32_t members_before_last = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER);
        unregisterNextHop(primary_b);
        gNhgOrch->invalidateNextHop(primary_b);
        EXPECT_FALSE(nhg.isSwitchedOver());
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER),
                  members_before_last);

        // Self-heal: one standby next hop recovers -> switchover now permitted.
        registerNextHop(standby_a);
        gNhgOrch->validateNextHop(standby_a);
        EXPECT_TRUE(nhg.isSwitchedOver());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNextHop(primary_a);
        unregisterNextHop(primary_b);
        unregisterNextHop(standby_a);
        unregisterNextHop(standby_b);
    }

    // Partial failure: a 2:2 group loses one primary of two. The owned inner
    // ECMP shrinks, but the outer group's two members, its SAI OID and the
    // switchover state all stay put -- then the next hop recovers. This is the
    // case the feature exists for; the all-paths-dead tests do not cover it.
    TEST_F(ProtNhgTest, TwoLevelPartialPrimaryFailure)
    {
        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4");
        NextHopKey primary_a(IpAddress("10.0.0.1"), string("Ethernet0"));

        registerNhgKey(primary_nhg_key);
        registerNhgKey(standby_nhg_key);

        string key = "prot_two_level_partial";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);

        sai_object_id_t oid_before = nhg.getId();
        ASSERT_NE(oid_before, SAI_NULL_OBJECT_ID);
        ASSERT_NE(nhg.getPrimaryMember(), nullptr);
        ASSERT_NE(nhg.getStandbyMember(), nullptr);
        uint32_t members_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER);

        // One of two primary next hops goes down.
        unregisterNextHop(primary_a);
        gNhgOrch->invalidateNextHop(primary_a);

        // The inner ECMP shrank by exactly one member...
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER),
                  members_before - 1);
        // ...while the outer group is untouched: same OID, same two members,
        // and no switchover, since the primary leg still has a live next hop.
        EXPECT_EQ(nhg.getId(), oid_before);
        EXPECT_TRUE(nhg.getPrimaryMember()->isSynced());
        EXPECT_TRUE(nhg.getStandbyMember()->isSynced());
        EXPECT_FALSE(nhg.isSwitchedOver());

        // Recovery restores the inner membership, still without touching the
        // outer group.
        registerNextHop(primary_a);
        gNhgOrch->validateNextHop(primary_a);
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), members_before);
        EXPECT_EQ(nhg.getId(), oid_before);
        EXPECT_FALSE(nhg.isSwitchedOver());

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNhgKey(primary_nhg_key);
        unregisterNhgKey(standby_nhg_key);
    }

    /*
     * Both primaries of a 2:2 group go down in one batch of port events while
     * the standby leg is already down. The group still sees the next hops go
     * down one at a time, so it keeps only the last live primary, and the
     * recovery of that primary leaves no failed member programmed.
     */
    TEST_F(ProtNhgTest, TwoLevelBatchedPrimaryFailureKeepsOnlyLastMember)
    {
        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet8");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4");

        registerNhgKey(primary_nhg_key);
        registerNhgKey(standby_nhg_key);

        string key = "prot_two_level_batched";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        ASSERT_EQ(nhg.getPrimaryMember()->getType(), ProtNhgMemberType::OWNED_NHG);
        uint32_t members_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER);

        // The standby leg goes down first; the primary leg stays active.
        ASSERT_TRUE(gNeighOrch->ifChangeInformNextHops({"Ethernet4"}, false));
        EXPECT_FALSE(nhg.isSwitchedOver());
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), members_before - 2);

        // Both primaries go down in one batch: one is pruned, the last is kept.
        gNeighOrch->ifChangeInformNextHopsBatch({"Ethernet0", "Ethernet8"}, {});
        EXPECT_FALSE(nhg.isSwitchedOver());
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), members_before - 3);

        // The kept primary recovers; the failed one must not stay programmed.
        gNeighOrch->ifChangeInformNextHopsBatch({}, {"Ethernet8"});
        EXPECT_FALSE(nhg.isSwitchedOver());
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), members_before - 3);

        // The other primary recovers and is added back.
        gNeighOrch->ifChangeInformNextHopsBatch({}, {"Ethernet0"});
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), members_before - 2);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNhgKey(primary_nhg_key);
        unregisterNhgKey(standby_nhg_key);
    }

    /* A single-next-hop leg aliases its next hop and is never pruned: on its
     * next hop going down nothing is removed and, with the primary live,
     * nothing switches. */
    TEST_F(ProtNhgTest, SingleNextHopLegIsNotPruned)
    {
        NextHopGroupKey primary_nhg_key("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4");
        NextHopKey standby_nh(IpAddress("10.0.0.100"), string("Ethernet4"));

        registerNhgKey(primary_nhg_key);
        registerNhgKey(standby_nhg_key);

        string key = "prot_single_standby";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, primary_nhg_key, standby_nhg_key));
        electLiveness(key);
        const ProtNhg &nhg = gNhgOrch->getProtNhg(key);
        uint32_t members_before = crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER);

        unregisterNextHop(standby_nh);
        EXPECT_TRUE(gNhgOrch->invalidateNextHop(standby_nh));
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), members_before);
        EXPECT_TRUE(nhg.getStandbyMember()->isSynced());
        EXPECT_FALSE(nhg.isSwitchedOver());

        registerNextHop(standby_nh);
        EXPECT_TRUE(gNhgOrch->validateNextHop(standby_nh));
        EXPECT_EQ(crmUsed(CrmResourceType::CRM_NEXTHOP_GROUP_MEMBER), members_before);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        unregisterNhgKey(primary_nhg_key);
        unregisterNhgKey(standby_nhg_key);
    }

    /* A plain-ECMP RouteOrch group and a protection NHG with the same member
     * set do not share a group -- the protection NHG's owned leg is private. */
    TEST_F(ProtNhgTest, InnerEcmpNotSharedWithPlainEcmp)
    {
        NextHopGroupKey shared_set("10.0.0.1@Ethernet0,10.0.0.2@Ethernet0");
        NextHopGroupKey standby_nhg_key("10.0.0.100@Ethernet4,10.0.0.101@Ethernet4");
        registerNhgKey(shared_set);
        registerNhgKey(standby_nhg_key);

        /* Stand in for an existing plain-ECMP RouteOrch group over the same
         * member set (seed the map directly; addNextHopGroup's full SAI path
         * is not wired in this fixture). */
        const sai_object_id_t plain_oid = 0x8000000;
        NextHopGroupEntry plain;
        plain.next_hop_group_id = plain_oid;
        plain.ref_count = 1;
        gRouteOrch->m_syncdNextHopGroups[shared_set] = plain;

        string key = "prot_private_inner";
        ASSERT_TRUE(gNhgOrch->createProtNhg(key, shared_set, standby_nhg_key));

        /* The plain-ECMP entry is untouched: same OID, same ref count -- the
         * protection NHG built its own owned leg rather than reusing (or
         * ref-counting) the RouteOrch group. */
        ASSERT_TRUE(gRouteOrch->hasNextHopGroup(shared_set));
        EXPECT_EQ(gRouteOrch->getNextHopGroupId(shared_set), plain_oid);
        EXPECT_EQ(gRouteOrch->getNextHopGroupRefCount(shared_set), 1);

        ASSERT_TRUE(gNhgOrch->removeProtNhg(key));
        gRouteOrch->m_syncdNextHopGroups.erase(shared_set);
        unregisterNhgKey(shared_set);
        unregisterNhgKey(standby_nhg_key);
    }
 }
