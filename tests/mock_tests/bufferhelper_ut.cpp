#include <gtest/gtest.h>

#include "buffer/bufferhelper.h"

template <typename Config>
class BufferHelperProfileListTest : public testing::Test
{
};

using ProfileListConfigs = testing::Types<IngressBufferProfileListConfig, EgressBufferProfileListConfig>;
TYPED_TEST_SUITE(BufferHelperProfileListTest, ProfileListConfigs);

TYPED_TEST(BufferHelperProfileListTest, ReplacingPortProfileListReleasesRemovedProfile)
{
    BufferHelper helper;
    helper.setBufferConfig("removed", BufferProfileConfig{});
    helper.setBufferConfig("retained", BufferProfileConfig{});
    helper.setBufferConfig("added", BufferProfileConfig{});

    const std::string port = "Ethernet0";
    TypeParam list;
    list.fieldValueMap["profile_list"] = "removed,retained";
    helper.parseBufferConfig(list);
    helper.setBufferConfig(port, list);

    BufferProfileConfig removed;
    ASSERT_TRUE(helper.getBufferConfig(removed, "removed"));
    ASSERT_TRUE(removed.isTrimmingProhibited());

    TypeParam updatedList;
    ASSERT_TRUE(helper.getBufferConfig(updatedList, port));
    updatedList.fieldValueMap["profile_list"] = "retained,added";
    helper.parseBufferConfig(updatedList);
    helper.setBufferConfig(port, updatedList);

    TypeParam cachedList;
    ASSERT_TRUE(helper.getBufferConfig(cachedList, port));
    const std::unordered_set<std::string> expectedProfiles{"retained", "added"};
    EXPECT_EQ(cachedList.profile_list.value, expectedProfiles);

    ASSERT_TRUE(helper.getBufferConfig(removed, "removed"));
    EXPECT_FALSE(removed.isTrimmingProhibited());
}
