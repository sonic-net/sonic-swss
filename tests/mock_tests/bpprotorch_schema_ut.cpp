#include "schema.h"
#include "bpprotorch.h"
#include "fpm_protection_ids.h"
#include <gtest/gtest.h>

TEST(BpProtectionSchemaTest, GeneratedTableNameMatchesRuntime)
{
    EXPECT_STREQ(CFG_BRIDGE_PORT_PROTECTION_TABLE_NAME, "BRIDGE_PORT_PROTECTION");
}

TEST(BpProtectionSchemaTest, KernelL2AndFpmProtectionTypeTagsAreDisjoint)
{
    // The companion FRR producer assigns kernel L2 NH/Group tags 1/2 and
    // FPM protection Member/Group tags 4/8 in bits 28..31.
    EXPECT_FALSE(swss::isFpmProtectionGroupId(0x10000001));
    EXPECT_FALSE(swss::isFpmProtectionGroupId(0x20000001));
    EXPECT_FALSE(swss::isFpmProtectionGroupId(0x40000001));
    EXPECT_TRUE(swss::isFpmProtectionMemberId(0x40000001));
    EXPECT_TRUE(swss::isFpmProtectionMemberId(0x4fffffff));
    EXPECT_FALSE(swss::isFpmProtectionMemberId(0x20000001));
    EXPECT_FALSE(swss::isFpmProtectionMemberId(0x80000001));
    EXPECT_TRUE(swss::isFpmProtectionGroupId(0x80000001));
    EXPECT_TRUE(swss::isFpmProtectionGroupId(0x8fffffff));
}
