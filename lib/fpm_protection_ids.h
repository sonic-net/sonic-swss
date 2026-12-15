#pragma once

#include <cstdint>

namespace swss
{
// Shared with the FPM wire contract: Group type 8 in bits 28..31.
constexpr uint32_t FPM_PROTECTION_GROUP_TYPE_MASK = UINT32_C(0xf0000000);
constexpr uint32_t FPM_PROTECTION_MEMBER_TYPE_TAG = UINT32_C(0x40000000);
constexpr uint32_t FPM_PROTECTION_GROUP_TYPE_TAG = UINT32_C(0x80000000);
static inline bool isFpmProtectionMemberId(uint32_t id)
{
    return (id & FPM_PROTECTION_GROUP_TYPE_MASK) == FPM_PROTECTION_MEMBER_TYPE_TAG;
}
static inline bool isFpmProtectionGroupId(uint32_t id)
{
    return (id & FPM_PROTECTION_GROUP_TYPE_MASK) == FPM_PROTECTION_GROUP_TYPE_TAG;
}

}
