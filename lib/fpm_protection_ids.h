#pragma once

#include "table.h"

namespace swss
{
// Auxiliary accepted-key index, separate from the HLD Member/Group schema.
// Public family/ESI metadata recovers stable identities after restart; this
// index also identifies incomplete writes with no surviving public row.
constexpr char FPM_PROTECTION_ID_TABLE[] = "_FPM_PROTECTION_OBJECT_IDS";
const std::string FPM_PROTECTION_MARKER_FIELD = "NULL";
static inline bool hasFpmProtectionId(Table &ids, const std::string &key)
{
    std::string value;
    return ids.hget(key, FPM_PROTECTION_MARKER_FIELD, value) && value == "NULL";
}
}
