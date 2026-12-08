#include "schema.h"
#include "bpprotorch.h"
#include <gtest/gtest.h>

TEST(BpProtectionSchemaTest, GeneratedTableNameMatchesRuntime)
{
    EXPECT_STREQ(CFG_BRIDGE_PORT_PROTECTION_TABLE_NAME, "BRIDGE_PORT_PROTECTION");
}
