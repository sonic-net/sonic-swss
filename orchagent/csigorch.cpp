#include "csigorch.h"

#if SAI_API_VERSION >= SAI_VERSION(1, 18, 0)

#include <algorithm>
#include <cctype>
#include <limits>
#include <sstream>
#include <stdexcept>

#include <swss/logger.h>
#include <swss/redisutility.h>
#include <swss/stringutility.h>

#include "sai_serialize.h"
#include "saihelper.h"

using namespace std;
using namespace swss;

extern sai_object_id_t gSwitchId;
extern sai_port_api_t *sai_port_api;
extern sai_switch_api_t *sai_switch_api;
extern sai_tam_api_t *sai_tam_api;

namespace
{

constexpr size_t MAX_COMPACT_QUANT_BANDS = 32;
constexpr uint32_t MAX_WIDE_QUANT_BANDS = 1048576;
constexpr const char *TAM_OWNER = "CsigOrch";

const pair<sai_csig_signal_type_t, const char *> SIGNAL_TYPES[] = {
    {SAI_CSIG_SIGNAL_TYPE_ABW, "ABW"},
    {SAI_CSIG_SIGNAL_TYPE_ABWC, "ABWC"},
    {SAI_CSIG_SIGNAL_TYPE_DELAY, "DELAY"},
    {SAI_CSIG_SIGNAL_TYPE_NQD, "NQD"},
};

bool isBandwidthSignal(sai_csig_signal_type_t signal)
{
    return signal == SAI_CSIG_SIGNAL_TYPE_ABW ||
           signal == SAI_CSIG_SIGNAL_TYPE_ABWC;
}

bool isPowerOfTwo(uint32_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

bool inStatusRange(sai_status_t status, sai_status_t first, sai_status_t last)
{
    // SAI status codes are negative, so a range runs from _MAX up to _0.
    return status <= first && status >= last;
}

bool isRejectedBySai(sai_status_t status)
{
    return status == SAI_STATUS_NOT_SUPPORTED ||
           status == SAI_STATUS_NOT_IMPLEMENTED ||
           status == SAI_STATUS_INVALID_PARAMETER ||
           inStatusRange(status, SAI_STATUS_INVALID_ATTRIBUTE_0, SAI_STATUS_INVALID_ATTRIBUTE_MAX) ||
           inStatusRange(status, SAI_STATUS_INVALID_ATTR_VALUE_0, SAI_STATUS_INVALID_ATTR_VALUE_MAX) ||
           inStatusRange(status, SAI_STATUS_ATTR_NOT_IMPLEMENTED_0, SAI_STATUS_ATTR_NOT_IMPLEMENTED_MAX) ||
           inStatusRange(status, SAI_STATUS_UNKNOWN_ATTRIBUTE_0, SAI_STATUS_UNKNOWN_ATTRIBUTE_MAX) ||
           inStatusRange(status, SAI_STATUS_ATTR_NOT_SUPPORTED_0, SAI_STATUS_ATTR_NOT_SUPPORTED_MAX);
}

void throwIfRejected(sai_status_t status, const string &what)
{
    if (isRejectedBySai(status))
    {
        throw invalid_argument("SAI rejected " + what + ": " + sai_serialize_status(status));
    }
}

class UnsupportedError : public invalid_argument
{
public:
    using invalid_argument::invalid_argument;
};

string normalize(string value)
{
    transform(value.begin(), value.end(), value.begin(),
              [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return value;
}

string normalizeField(string field)
{
    if (!field.empty() && field.back() == '@')
    {
        field.pop_back();
    }
    return field;
}

uint64_t parseUnsigned(const string &value, uint64_t maximum, const string &field)
{
    size_t consumed = 0;
    uint64_t parsed = 0;
    try
    {
        parsed = stoull(value, &consumed, 0);
    }
    catch (const exception &)
    {
        throw invalid_argument("Invalid " + field + " value " + value);
    }

    if (consumed != value.size() || parsed > maximum)
    {
        throw invalid_argument("Out-of-range " + field + " value " + value);
    }
    return parsed;
}

bool parseBoolean(const string &value, const string &field)
{
    const auto normalized = normalize(value);
    if (normalized == "true")
    {
        return true;
    }
    if (normalized == "false")
    {
        return false;
    }
    throw invalid_argument("Invalid " + field + " value " + value);
}

vector<string> splitList(const string &value)
{
    vector<string> result;
    for (auto token : tokenize(value, ','))
    {
        token.erase(0, token.find_first_not_of(" \t"));
        const auto last = token.find_last_not_of(" \t");
        if (last == string::npos)
        {
            throw invalid_argument("Empty list item");
        }
        token.erase(last + 1);
        result.push_back(token);
    }
    return result;
}

string joinU32(const vector<uint32_t> &values)
{
    ostringstream output;
    for (size_t index = 0; index < values.size(); ++index)
    {
        if (index != 0)
        {
            output << ',';
        }
        output << values[index];
    }
    return output.str();
}

} // namespace

bool CsigOrch::ProfileSpec::operator==(const ProfileSpec &other) const
{
    return type == other.type &&
           signal == other.signal &&
           deviceId == other.deviceId &&
           inlineMode == other.inlineMode &&
           etherType == other.etherType &&
           intervalUsec == other.intervalUsec &&
           dBit == other.dBit &&
           quantBands == other.quantBands &&
           bandIds == other.bandIds &&
           wideQuantBase == other.wideQuantBase &&
           wideQuantStep == other.wideQuantStep &&
           equal(bandRanges.begin(), bandRanges.end(),
                 other.bandRanges.begin(), other.bandRanges.end(),
                 [](const sai_u64_range_t &a, const sai_u64_range_t &b)
                 { return a.min == b.min && a.max == b.max; });
}

CsigOrch::CsigOrch(
    DBConnector *configDb,
    DBConnector *stateDb,
    const vector<string> &tables,
    SwitchOrch *switchOrch,
    PortsOrch *portsOrch) :
    Orch(configDb, tables),
    m_switchOrch(switchOrch),
    m_portsOrch(portsOrch),
    m_capabilityTable(stateDb, STATE_SWITCH_CAPABILITY_TABLE_NAME),
    m_profileStateTable(stateDb, STATE_CSIG_PROFILE_TABLE_NAME),
    m_globalStateTable(stateDb, STATE_CSIG_GLOBAL_TABLE_NAME),
    m_portStateTable(stateDb, STATE_CSIG_PORT_TABLE_NAME)
{
    queryCapabilities();
    publishCapabilities();
    m_portsOrch->attach(this);
}

CsigOrch::~CsigOrch()
{
    m_portsOrch->detach(this);
}

void CsigOrch::detachObservers()
{
    m_portsOrch->detach(this);
}

bool CsigOrch::attributeSupported(
    sai_object_type_t objectType,
    sai_attr_id_t attrId,
    bool requireCreate,
    bool requireGet,
    bool requireSet) const
{
    sai_attr_capability_t capability = {};
    const auto status = sai_query_attribute_capability(
        gSwitchId, objectType, attrId, &capability);
    return status == SAI_STATUS_SUCCESS &&
           (!requireCreate || capability.create_implemented) &&
           (!requireGet || capability.get_implemented) &&
           (!requireSet || capability.set_implemented);
}

bool CsigOrch::enumValueSupported(
    sai_object_type_t objectType,
    sai_attr_id_t attrId,
    int32_t value) const
{
    vector<int32_t> storage(16);
    sai_s32_list_t values = {
        static_cast<uint32_t>(storage.size()), storage.data()};

    auto status = sai_query_attribute_enum_values_capability(
        gSwitchId, objectType, attrId, &values);
    if (status == SAI_STATUS_BUFFER_OVERFLOW)
    {
        storage.resize(values.count);
        values.list = storage.data();
        status = sai_query_attribute_enum_values_capability(
            gSwitchId, objectType, attrId, &values);
    }
    if (status != SAI_STATUS_SUCCESS)
    {
        return false;
    }

    return find(values.list, values.list + values.count, value) !=
           values.list + values.count;
}

bool CsigOrch::queryCapabilities()
{
    struct AttributeCheck
    {
        sai_object_type_t objectType;
        sai_attr_id_t attrId;
        bool create;
        bool get;
        bool set;
    };

    const AttributeCheck profileChecks[] = {
        {SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_TYPE, true, false, false},
        {SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_DEVICE_ID, true, false, false},
        {SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_INT_PRESENCE_TYPE, true, false, false},
        {SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_INLINE, true, false, false},
        {SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_ETH_TYPE_CODE_POINT, true, false, false},
        {SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_CSIG_SIGNAL_TYPE, true, false, false},
        {SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_QUANT_BANDS, true, false, false},
    };

    bool baseSupported = true;
    for (const auto &check : profileChecks)
    {
        if (!attributeSupported(check.objectType, check.attrId,
                                check.create, check.get, check.set))
        {
            baseSupported = false;
            break;
        }
    }

    m_compactSupported = baseSupported &&
        enumValueSupported(SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_TYPE,
                           SAI_TAM_INT_TYPE_CSIG_COMPACT) &&
        attributeSupported(SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_QUANT_BAND_ID,
                           true, false, false) &&
        attributeSupported(SAI_OBJECT_TYPE_TAM_INT,
                           SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST,
                           true, false, false);

    m_wideSupported = baseSupported &&
        enumValueSupported(SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_TYPE,
                           SAI_TAM_INT_TYPE_CSIG_WIDE) &&
        attributeSupported(SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_WIDE_QUANT_BASE_VALUE,
                           true, false, false) &&
        attributeSupported(SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_WIDE_QUANT_STEP_VALUE,
                           true, false, false);

    m_dBitSupported = baseSupported &&
        attributeSupported(SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_CSIG_D_BIT,
                           true, false, false);

    m_signalTypes.clear();
    m_maxTimers = 0;
    m_intervals.clear();
    if (baseSupported)
    {
        for (const auto &signal : SIGNAL_TYPES)
        {
            if (enumValueSupported(SAI_OBJECT_TYPE_TAM_INT,
                                   SAI_TAM_INT_ATTR_CSIG_SIGNAL_TYPE, signal.first))
            {
                m_signalTypes.push_back(signal.first);
            }
        }
    }

    if (any_of(m_signalTypes.begin(), m_signalTypes.end(), isBandwidthSignal) &&
        !queryBandwidthTimers())
    {
        m_signalTypes.erase(
            remove_if(m_signalTypes.begin(), m_signalTypes.end(), isBandwidthSignal),
            m_signalTypes.end());
    }

    m_profileSupported = (m_compactSupported || m_wideSupported) &&
                         !m_signalTypes.empty();

    m_globalSupported = m_profileSupported &&
        attributeSupported(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_TAM_OBJECT_ID,
                           false, false, true) &&
        attributeSupported(SAI_OBJECT_TYPE_TAM, SAI_TAM_ATTR_TAM_BIND_POINT_TYPE_LIST,
                           true, false, false) &&
        attributeSupported(SAI_OBJECT_TYPE_TAM, SAI_TAM_ATTR_INT_OBJECTS_LIST,
                           true, false, true);

    m_portSupported =
        attributeSupported(SAI_OBJECT_TYPE_PORT, SAI_PORT_ATTR_INT_METADATA,
                           false, true, true) &&
        attributeSupported(SAI_OBJECT_TYPE_PORT, SAI_PORT_ATTR_INT_DELETE,
                           false, true, true);

    m_aclSupported = m_profileSupported &&
        attributeSupported(SAI_OBJECT_TYPE_ACL_TABLE,
                           SAI_ACL_TABLE_ATTR_FIELD_CSIG_SIGNAL_TYPE,
                           true, false, false) &&
        attributeSupported(SAI_OBJECT_TYPE_ACL_TABLE,
                           SAI_ACL_TABLE_ATTR_FIELD_CSIG_D_BIT,
                           true, false, false) &&
        ((m_compactSupported &&
          attributeSupported(SAI_OBJECT_TYPE_ACL_TABLE,
                             SAI_ACL_TABLE_ATTR_FIELD_CSIG_COMPACT_TAG_ETHER_TYPE,
                             true, false, false)) ||
         (m_wideSupported &&
          attributeSupported(SAI_OBJECT_TYPE_ACL_TABLE,
                             SAI_ACL_TABLE_ATTR_FIELD_CSIG_WIDE_TAG_ETHER_TYPE,
                             true, false, false)));

    return m_profileSupported || m_portSupported;
}

bool CsigOrch::queryBandwidthTimers()
{
    if (!attributeSupported(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_MAX_CSIG_TIMERS,
                            false, true, false) ||
        !attributeSupported(SAI_OBJECT_TYPE_SWITCH,
                            SAI_SWITCH_ATTR_CSIG_BW_TIME_INTERVAL_IN_USEC,
                            false, true, false) ||
        !attributeSupported(SAI_OBJECT_TYPE_TAM_INT, SAI_TAM_INT_ATTR_BW_TIME_INTERVAL,
                            true, false, false))
    {
        return false;
    }

    sai_attribute_t attr = {};
    attr.id = SAI_SWITCH_ATTR_MAX_CSIG_TIMERS;
    if (sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr) != SAI_STATUS_SUCCESS ||
        attr.value.u8 == 0)
    {
        return false;
    }
    m_maxTimers = attr.value.u8;

    m_intervals.resize(m_maxTimers);
    attr = {};
    attr.id = SAI_SWITCH_ATTR_CSIG_BW_TIME_INTERVAL_IN_USEC;
    attr.value.u32list.count = static_cast<uint32_t>(m_intervals.size());
    attr.value.u32list.list = m_intervals.data();

    auto status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status == SAI_STATUS_BUFFER_OVERFLOW)
    {
        m_intervals.resize(attr.value.u32list.count);
        attr.value.u32list.list = m_intervals.data();
        status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    }
    if (status != SAI_STATUS_SUCCESS || attr.value.u32list.count == 0)
    {
        m_maxTimers = 0;
        m_intervals.clear();
        return false;
    }
    m_intervals.resize(attr.value.u32list.count);
    return true;
}

void CsigOrch::publishCapabilities()
{
    string signalTypes;
    for (const auto &signal : SIGNAL_TYPES)
    {
        if (signalSupported(signal.first))
        {
            signalTypes += (signalTypes.empty() ? "" : ",") + string(signal.second);
        }
    }

    vector<FieldValueTuple> values = {
        {"CSIG_TAM_INT_CAPABLE", m_profileSupported ? "true" : "false"},
        {"CSIG_SWITCH_BIND_CAPABLE", m_globalSupported ? "true" : "false"},
        {"CSIG_COMPACT_CAPABLE", m_profileSupported && m_compactSupported ? "true" : "false"},
        {"CSIG_WIDE_CAPABLE", m_profileSupported && m_wideSupported ? "true" : "false"},
        {"CSIG_SIGNAL_TYPES", m_profileSupported ? signalTypes : ""},
        {"CSIG_D_BIT_CAPABLE", m_profileSupported && m_dBitSupported ? "true" : "false"},
        {"PORT_INT_DELETE_CAPABLE", m_portSupported ? "true" : "false"},
        {"PORT_INT_METADATA_CAPABLE", m_portSupported ? "true" : "false"},
        {"MAX_CSIG_TIMERS", to_string(m_maxTimers)},
        {"CSIG_BW_TIME_INTERVAL_IN_USEC", joinU32(m_intervals)},
        {"CSIG_ACL_CAPABLE", m_aclSupported ? "true" : "false"},
    };
    m_capabilityTable.set("switch", values);
}

bool CsigOrch::signalSupported(sai_csig_signal_type_t signal) const
{
    return find(m_signalTypes.begin(), m_signalTypes.end(), signal) !=
           m_signalTypes.end();
}

bool CsigOrch::intervalSupported(uint32_t intervalUsec) const
{
    return find(m_intervals.begin(), m_intervals.end(), intervalUsec) !=
           m_intervals.end();
}

bool CsigOrch::timerAvailable(const string &name, const ProfileSpec &spec) const
{
    if (!isBandwidthSignal(spec.signal))
    {
        return true;
    }

    set<uint32_t> intervals = {spec.intervalUsec};
    for (const auto &profile : m_profiles)
    {
        if (profile.first != name && isBandwidthSignal(profile.second.spec.signal))
        {
            intervals.insert(profile.second.spec.intervalUsec);
        }
    }
    return intervals.size() <= m_maxTimers;
}

void CsigOrch::setState(
    Table &table,
    const string &key,
    const string &status,
    const string &reason)
{
    table.del(key);
    vector<FieldValueTuple> values = {{"status", status}};
    if (!reason.empty())
    {
        values.emplace_back("reason", reason);
    }
    table.set(key, values);
}

CsigOrch::ProfileSpec CsigOrch::parseProfile(
    const vector<FieldValueTuple> &values) const
{
    ProfileSpec spec;
    uint32_t declaredBands = 0;
    bool tagTypePresent = false;
    bool signalTypePresent = false;

    for (const auto &fieldValue : values)
    {
        const auto field = normalizeField(fvField(fieldValue));
        const auto value = fvValue(fieldValue);

        if (field == "tag_type")
        {
            tagTypePresent = true;
            const auto tag = normalize(value);
            if (tag == "compact")
            {
                spec.type = SAI_TAM_INT_TYPE_CSIG_COMPACT;
            }
            else if (tag == "wide")
            {
                spec.type = SAI_TAM_INT_TYPE_CSIG_WIDE;
            }
            else
            {
                throw invalid_argument("Unknown tag_type " + value);
            }
        }
        else if (field == "signal_type")
        {
            signalTypePresent = true;
            const auto signal = normalize(value);
            if (signal == "abw")
                spec.signal = SAI_CSIG_SIGNAL_TYPE_ABW;
            else if (signal == "abwc")
                spec.signal = SAI_CSIG_SIGNAL_TYPE_ABWC;
            else if (signal == "delay")
                spec.signal = SAI_CSIG_SIGNAL_TYPE_DELAY;
            else if (signal == "nqd")
                spec.signal = SAI_CSIG_SIGNAL_TYPE_NQD;
            else
                throw invalid_argument("Unknown signal_type " + value);
        }
        else if (field == "device_id")
        {
            spec.deviceId = static_cast<uint32_t>(
                parseUnsigned(value, numeric_limits<uint32_t>::max(), field));
        }
        else if (field == "inline")
        {
            spec.inlineMode = parseBoolean(value, field);
        }
        else if (field == "ether_type")
        {
            spec.etherType = static_cast<uint16_t>(
                parseUnsigned(value, numeric_limits<uint16_t>::max(), field));
        }
        else if (field == "bw_time_interval")
        {
            spec.intervalUsec = static_cast<uint32_t>(
                parseUnsigned(value, numeric_limits<uint32_t>::max(), field));
        }
        else if (field == "quant_bands")
        {
            declaredBands = static_cast<uint32_t>(
                parseUnsigned(value, numeric_limits<uint32_t>::max(), field));
            spec.quantBands = declaredBands;
        }
        else if (field == "quant_band_ids")
        {
            for (const auto &item : splitList(value))
            {
                spec.bandIds.push_back(static_cast<uint16_t>(
                    parseUnsigned(item, numeric_limits<uint16_t>::max(), field)));
            }
        }
        else if (field == "quant_band_ranges")
        {
            for (const auto &item : splitList(value))
            {
                const auto separator = item.find('-');
                if (separator == string::npos)
                {
                    throw invalid_argument("Band range must use min-max syntax");
                }
                sai_u64_range_t range = {};
                range.min = parseUnsigned(item.substr(0, separator), UINT64_MAX, field);
                range.max = parseUnsigned(item.substr(separator + 1), UINT64_MAX, field);
                if (range.min > range.max)
                {
                    throw invalid_argument("Band range minimum exceeds maximum");
                }
                spec.bandRanges.push_back(range);
            }
        }
        else if (field == "wide_quant_base_value")
        {
            spec.wideQuantBase = static_cast<uint32_t>(
                parseUnsigned(value, numeric_limits<uint32_t>::max(), field));
        }
        else if (field == "wide_quant_step_value")
        {
            spec.wideQuantStep = static_cast<uint32_t>(
                parseUnsigned(value, numeric_limits<uint32_t>::max(), field));
        }
        else if (field == "csig_d_bit")
        {
            spec.dBit = parseBoolean(value, field);
        }
        else
        {
            throw invalid_argument("Unknown CSIG profile field " + field);
        }
    }

    if (!tagTypePresent || !signalTypePresent || declaredBands == 0)
    {
        throw invalid_argument("Missing mandatory CSIG profile field");
    }

    if ((spec.type == SAI_TAM_INT_TYPE_CSIG_COMPACT && !m_compactSupported) ||
        (spec.type == SAI_TAM_INT_TYPE_CSIG_WIDE && !m_wideSupported))
    {
        throw UnsupportedError("CSIG tag_type is not supported by this platform");
    }
    if (!signalSupported(spec.signal))
    {
        throw UnsupportedError("CSIG signal_type is not supported by this platform");
    }
    if (isBandwidthSignal(spec.signal) && !intervalSupported(spec.intervalUsec))
    {
        throw UnsupportedError("CSIG bw_time_interval is not supported by this platform");
    }
    if (spec.dBit && !m_dBitSupported)
    {
        throw UnsupportedError("CSIG D-bit update is not supported by this platform");
    }
    if (spec.type == SAI_TAM_INT_TYPE_CSIG_WIDE)
    {
        if (!spec.bandIds.empty() || !spec.bandRanges.empty() ||
            declaredBands > MAX_WIDE_QUANT_BANDS)
        {
            throw invalid_argument("Invalid CSIG wide quantization band configuration");
        }
        if ((spec.wideQuantBase != 0 && !isPowerOfTwo(spec.wideQuantBase)) ||
            !isPowerOfTwo(spec.wideQuantStep))
        {
            throw invalid_argument(
                "Wide quantization base must be zero or a power of two and step a power of two");
        }
        return spec;
    }

    if (spec.bandIds.empty() ||
        spec.bandIds.size() != spec.bandRanges.size() ||
        spec.bandIds.size() > MAX_COMPACT_QUANT_BANDS ||
        declaredBands != spec.bandIds.size())
    {
        throw invalid_argument("Invalid CSIG quantization band counts");
    }

    for (size_t index = 0; index < spec.bandRanges.size(); ++index)
    {
        if (index == 0 && spec.bandRanges[index].min != 0)
        {
            throw invalid_argument("First quantization range must start at zero");
        }
        if (index > 0 &&
            spec.bandRanges[index - 1].max != UINT64_MAX &&
            spec.bandRanges[index].min != spec.bandRanges[index - 1].max + 1)
        {
            throw invalid_argument("Quantization ranges must be contiguous");
        }
    }

    const auto expectedLast =
        spec.signal == SAI_CSIG_SIGNAL_TYPE_ABWC ? 100 : UINT64_MAX;
    if (spec.bandRanges.back().max != expectedLast)
    {
        throw invalid_argument("Quantization ranges do not cover the signal domain");
    }

    return spec;
}

sai_status_t CsigOrch::createProfileObject(
    const ProfileSpec &spec,
    sai_object_id_t &oid) const
{
    vector<sai_attribute_t> attrs;
    sai_attribute_t attr = {};

    attr.id = SAI_TAM_INT_ATTR_TYPE;
    attr.value.s32 = spec.type;
    attrs.push_back(attr);
    attr = {};
    attr.id = SAI_TAM_INT_ATTR_DEVICE_ID;
    attr.value.u32 = spec.deviceId;
    attrs.push_back(attr);
    attr = {};
    attr.id = SAI_TAM_INT_ATTR_INT_PRESENCE_TYPE;
    attr.value.s32 = SAI_TAM_INT_PRESENCE_TYPE_ETH_TYPE;
    attrs.push_back(attr);
    attr = {};
    attr.id = SAI_TAM_INT_ATTR_INLINE;
    attr.value.booldata = spec.inlineMode;
    attrs.push_back(attr);
    attr = {};
    attr.id = SAI_TAM_INT_ATTR_ETH_TYPE_CODE_POINT;
    attr.value.u16 = spec.etherType;
    attrs.push_back(attr);
    attr = {};
    attr.id = SAI_TAM_INT_ATTR_CSIG_SIGNAL_TYPE;
    attr.value.s32 = spec.signal;
    attrs.push_back(attr);
    if (isBandwidthSignal(spec.signal))
    {
        attr = {};
        attr.id = SAI_TAM_INT_ATTR_BW_TIME_INTERVAL;
        attr.value.u32 = spec.intervalUsec;
        attrs.push_back(attr);
    }
    attr = {};
    attr.id = SAI_TAM_INT_ATTR_QUANT_BANDS;
    attr.value.u32 = spec.quantBands;
    attrs.push_back(attr);
    if (spec.type == SAI_TAM_INT_TYPE_CSIG_COMPACT)
    {
        attr = {};
        attr.id = SAI_TAM_INT_ATTR_QUANT_BAND_ID;
        attr.value.u16list.count = static_cast<uint32_t>(spec.bandIds.size());
        attr.value.u16list.list = const_cast<uint16_t *>(spec.bandIds.data());
        attrs.push_back(attr);
        attr = {};
        attr.id = SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST;
        attr.value.u64rangelist.count = static_cast<uint32_t>(spec.bandRanges.size());
        attr.value.u64rangelist.list = const_cast<sai_u64_range_t *>(spec.bandRanges.data());
        attrs.push_back(attr);
    }
    else
    {
        attr = {};
        attr.id = SAI_TAM_INT_ATTR_WIDE_QUANT_BASE_VALUE;
        attr.value.u32 = spec.wideQuantBase;
        attrs.push_back(attr);
        attr = {};
        attr.id = SAI_TAM_INT_ATTR_WIDE_QUANT_STEP_VALUE;
        attr.value.u32 = spec.wideQuantStep;
        attrs.push_back(attr);
    }
    if (m_dBitSupported)
    {
        attr = {};
        attr.id = SAI_TAM_INT_ATTR_CSIG_D_BIT;
        attr.value.booldata = spec.dBit;
        attrs.push_back(attr);
    }

    return sai_tam_api->create_tam_int(
        &oid, gSwitchId, static_cast<uint32_t>(attrs.size()), attrs.data());
}

task_process_status CsigOrch::setProfile(
    const string &name,
    const vector<FieldValueTuple> &values)
{
    const auto spec = parseProfile(values);
    auto current = m_profiles.find(name);
    if (current != m_profiles.end() && current->second.spec == spec)
    {
        publishProfileState(name);
        return task_process_status::task_success;
    }
    if (current != m_profiles.end() &&
        (m_activeProfiles.count(name) != 0 || current->second.aclReferences != 0))
    {
        setState(m_profileStateTable, name, "in-use",
                 "Disable global/ACL references before replacing the profile");
        return task_process_status::task_need_retry;
    }

    if (!timerAvailable(name, spec))
    {
        setState(m_profileStateTable, name, "pending",
                 "No free CSIG bandwidth timer for bw_time_interval");
        return task_process_status::task_need_retry;
    }

    sai_object_id_t newOid = SAI_NULL_OBJECT_ID;
    const auto createStatus = createProfileObject(spec, newOid);
    if (createStatus != SAI_STATUS_SUCCESS)
    {
        throwIfRejected(createStatus, "the CSIG profile");
        setState(m_profileStateTable, name, "pending",
                 sai_serialize_status(createStatus));
        return task_process_status::task_need_retry;
    }

    if (current != m_profiles.end())
    {
        const auto removeStatus = sai_tam_api->remove_tam_int(current->second.oid);
        if (removeStatus != SAI_STATUS_SUCCESS)
        {
            sai_tam_api->remove_tam_int(newOid);
            throwIfRejected(removeStatus, "removal of the previous CSIG profile");
            setState(m_profileStateTable, name, "pending",
                     sai_serialize_status(removeStatus));
            return task_process_status::task_need_retry;
        }
    }

    m_profiles[name] = {spec, newOid, 0};
    setState(m_profileStateTable, name, "ready");
    return task_process_status::task_success;
}

task_process_status CsigOrch::removeProfile(const string &name)
{
    const auto current = m_profiles.find(name);
    if (current == m_profiles.end())
    {
        m_profileStateTable.del(name);
        return task_process_status::task_success;
    }

    if (m_activeProfiles.count(name) != 0 || current->second.aclReferences != 0)
    {
        setState(m_profileStateTable, name, "in-use");
        return task_process_status::task_need_retry;
    }

    const auto status = sai_tam_api->remove_tam_int(current->second.oid);
    if (status != SAI_STATUS_SUCCESS)
    {
        throwIfRejected(status, "removal of the CSIG profile");
        setState(m_profileStateTable, name, "pending", sai_serialize_status(status));
        return task_process_status::task_need_retry;
    }

    m_profiles.erase(current);
    m_profileStateTable.del(name);
    return task_process_status::task_success;
}

task_process_status CsigOrch::activateProfiles(const vector<string> &names)
{
    if (names.empty())
    {
        throw invalid_argument("An enabled CSIG_GLOBAL row requires profiles");
    }

    vector<sai_object_id_t> profileOids;
    set<pair<sai_tam_int_type_t, sai_csig_signal_type_t>> signals;
    for (const auto &name : names)
    {
        const auto profile = m_profiles.find(name);
        if (profile == m_profiles.end())
        {
            return task_process_status::task_need_retry;
        }
        if (!signals.insert({profile->second.spec.type, profile->second.spec.signal}).second)
        {
            throw invalid_argument("Only one active profile per tag type and signal is supported");
        }
        profileOids.push_back(profile->second.oid);
    }

    bool created = false;
    if (m_tamOid == SAI_NULL_OBJECT_ID)
    {
        vector<int32_t> bindPoints = {SAI_TAM_BIND_POINT_TYPE_SWITCH};
        sai_attribute_t attrs[2] = {};
        attrs[0].id = SAI_TAM_ATTR_TAM_BIND_POINT_TYPE_LIST;
        attrs[0].value.s32list.count = static_cast<uint32_t>(bindPoints.size());
        attrs[0].value.s32list.list = bindPoints.data();
        attrs[1].id = SAI_TAM_ATTR_INT_OBJECTS_LIST;
        attrs[1].value.objlist.count = static_cast<uint32_t>(profileOids.size());
        attrs[1].value.objlist.list = profileOids.data();

        const auto status = sai_tam_api->create_tam(&m_tamOid, gSwitchId, 2, attrs);
        if (status != SAI_STATUS_SUCCESS)
        {
            m_tamOid = SAI_NULL_OBJECT_ID;
            throwIfRejected(status, "the CSIG profile selection");
            return task_process_status::task_need_retry;
        }
        created = true;
    }
    else
    {
        sai_attribute_t attr = {};
        attr.id = SAI_TAM_ATTR_INT_OBJECTS_LIST;
        attr.value.objlist.count = static_cast<uint32_t>(profileOids.size());
        attr.value.objlist.list = profileOids.data();
        const auto status = sai_tam_api->set_tam_attribute(m_tamOid, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            throwIfRejected(status, "the CSIG profile selection");
            return task_process_status::task_need_retry;
        }
    }

    if (!m_tamRegistered)
    {
        if (!m_switchOrch->registerTamObject(TAM_OWNER, m_tamOid))
        {
            if (created)
            {
                sai_tam_api->remove_tam(m_tamOid);
                m_tamOid = SAI_NULL_OBJECT_ID;
            }
            return task_process_status::task_need_retry;
        }
        m_tamRegistered = true;
    }

    setActiveProfiles(set<string>(names.begin(), names.end()));
    return task_process_status::task_success;
}

task_process_status CsigOrch::deactivateProfiles()
{
    if (m_tamOid == SAI_NULL_OBJECT_ID)
    {
        setActiveProfiles({});
        return task_process_status::task_success;
    }

    if (!m_switchOrch->unregisterTamObject(TAM_OWNER))
    {
        return task_process_status::task_need_retry;
    }
    m_tamRegistered = false;

    const auto status = sai_tam_api->remove_tam(m_tamOid);
    if (status != SAI_STATUS_SUCCESS)
    {
        m_tamRegistered = m_switchOrch->registerTamObject(TAM_OWNER, m_tamOid);
        return task_process_status::task_need_retry;
    }

    m_tamOid = SAI_NULL_OBJECT_ID;
    setActiveProfiles({});
    return task_process_status::task_success;
}

void CsigOrch::setActiveProfiles(const set<string> &names)
{
    const auto previous = m_activeProfiles;
    m_activeProfiles = names;
    for (const auto &name : previous)
    {
        publishProfileState(name);
    }
    for (const auto &name : m_activeProfiles)
    {
        publishProfileState(name);
    }
}

void CsigOrch::publishProfileState(const string &name)
{
    const auto profile = m_profiles.find(name);
    if (profile == m_profiles.end())
    {
        return;
    }
    const bool inUse = m_activeProfiles.count(name) != 0 ||
                       profile->second.aclReferences != 0;
    setState(m_profileStateTable, name, inUse ? "in-use" : "ready");
}

task_process_status CsigOrch::setGlobal(
    const string &key,
    const vector<FieldValueTuple> &values)
{
    if (key != "GLOBAL")
    {
        throw invalid_argument("CSIG_GLOBAL key must be GLOBAL");
    }

    string adminStatus;
    vector<string> profiles;
    for (const auto &fieldValue : values)
    {
        const auto field = normalizeField(fvField(fieldValue));
        if (field == "admin_status")
        {
            adminStatus = normalize(fvValue(fieldValue));
        }
        else if (field == "profiles")
        {
            profiles = splitList(fvValue(fieldValue));
        }
        else
        {
            throw invalid_argument("Unknown CSIG_GLOBAL field " + field);
        }
    }

    task_process_status result;
    if (adminStatus == "enabled")
    {
        result = activateProfiles(profiles);
        if (result == task_process_status::task_success)
        {
            setState(m_globalStateTable, key, "active");
        }
        else
        {
            setState(m_globalStateTable, key, "pending",
                     "Waiting for profiles or SAI resources");
        }
    }
    else if (adminStatus == "disabled")
    {
        result = deactivateProfiles();
        if (result == task_process_status::task_success)
        {
            setState(m_globalStateTable, key, "disabled");
        }
        else
        {
            setState(m_globalStateTable, key, "pending",
                     "Failed to unbind the CSIG TAM object");
        }
    }
    else
    {
        throw invalid_argument("admin_status must be enabled or disabled");
    }
    return result;
}

task_process_status CsigOrch::removeGlobal(const string &key)
{
    const auto result = deactivateProfiles();
    if (result == task_process_status::task_success)
    {
        m_globalStateTable.del(key);
    }
    else
    {
        setState(m_globalStateTable, key, "pending",
                 "Failed to unbind the CSIG TAM object");
    }
    return result;
}

CsigOrch::PortConfig CsigOrch::parsePort(
    const vector<FieldValueTuple> &values) const
{
    PortConfig config;
    for (const auto &fieldValue : values)
    {
        const auto field = normalizeField(fvField(fieldValue));
        const auto value = fvValue(fieldValue);
        if (field == "int_metadata")
        {
            config.metadata = static_cast<uint16_t>(
                parseUnsigned(value, numeric_limits<uint16_t>::max(), field));
        }
        else if (field == "int_delete")
        {
            config.intDelete = parseBoolean(value, field);
        }
        else
        {
            throw invalid_argument("Unknown CSIG_PORT field " + field);
        }
    }
    return config;
}

task_process_status CsigOrch::applyPort(
    const string &alias,
    const PortConfig &config)
{
    if (!m_portsOrch->allPortsReady())
    {
        return task_process_status::task_need_retry;
    }

    Port port;
    if (!m_portsOrch->getPort(alias, port))
    {
        return task_process_status::task_need_retry;
    }
    if (port.m_type != Port::PHY)
    {
        throw invalid_argument(alias + " is not a physical port");
    }

    sai_attribute_t previous[2] = {};
    previous[0].id = SAI_PORT_ATTR_INT_METADATA;
    previous[1].id = SAI_PORT_ATTR_INT_DELETE;
    auto status = sai_port_api->get_port_attribute(port.m_port_id, 2, previous);
    if (status != SAI_STATUS_SUCCESS)
    {
        throwIfRejected(status, "reading CSIG attributes on " + alias);
        return task_process_status::task_need_retry;
    }

    sai_attribute_t attr = {};
    attr.id = SAI_PORT_ATTR_INT_METADATA;
    attr.value.u16 = config.metadata;
    status = sai_port_api->set_port_attribute(port.m_port_id, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        throwIfRejected(status, "int_metadata on " + alias);
        return task_process_status::task_need_retry;
    }

    attr = {};
    attr.id = SAI_PORT_ATTR_INT_DELETE;
    attr.value.booldata = config.intDelete;
    status = sai_port_api->set_port_attribute(port.m_port_id, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        sai_port_api->set_port_attribute(port.m_port_id, &previous[0]);
        throwIfRejected(status, "int_delete on " + alias);
        return task_process_status::task_need_retry;
    }

    return task_process_status::task_success;
}

task_process_status CsigOrch::setPort(
    const string &alias,
    const vector<FieldValueTuple> &values)
{
    const auto config = parsePort(values);
    const auto result = applyPort(alias, config);
    if (result == task_process_status::task_success)
    {
        m_portConfigs[alias] = config;
        setState(m_portStateTable, alias, "active");
    }
    else
    {
        setState(m_portStateTable, alias, "pending",
                 "Waiting for the port or SAI resources");
    }
    return result;
}

task_process_status CsigOrch::resetPort(const string &alias)
{
    Port port;
    if (m_portsOrch->allPortsReady() && !m_portsOrch->getPort(alias, port))
    {
        m_portConfigs.erase(alias);
        m_portStateTable.del(alias);
        return task_process_status::task_success;
    }

    const auto result = applyPort(alias, PortConfig{});
    if (result == task_process_status::task_success)
    {
        m_portConfigs.erase(alias);
        m_portStateTable.del(alias);
    }
    else
    {
        setState(m_portStateTable, alias, "pending",
                 "Waiting for the port or SAI resources");
    }
    return result;
}

void CsigOrch::requeuePort(const string &alias, const PortConfig &config)
{
    auto *consumer = dynamic_cast<Consumer *>(getExecutor(CFG_CSIG_PORT_TABLE_NAME));
    // A queued CONFIG_DB change for the port is newer than the cache.
    if (consumer == nullptr || consumer->m_toSync.count(alias) != 0)
    {
        return;
    }

    const vector<FieldValueTuple> values = {
        {"int_metadata", to_string(config.metadata)},
        {"int_delete", config.intDelete ? "true" : "false"},
    };
    consumer->addToSync(KeyOpFieldsValuesTuple(alias, SET_COMMAND, values));
}

void CsigOrch::update(SubjectType type, void *context)
{
    if (type != SUBJECT_TYPE_PORT_CHANGE || context == nullptr)
    {
        return;
    }

    const auto *portUpdate = static_cast<PortUpdate *>(context);
    if (!portUpdate->add || portUpdate->port.m_type != Port::PHY)
    {
        return;
    }

    const auto config = m_portConfigs.find(portUpdate->port.m_alias);
    if (config == m_portConfigs.end())
    {
        return;
    }

    try
    {
        const auto result = applyPort(config->first, config->second);
        if (result == task_process_status::task_success)
        {
            setState(m_portStateTable, config->first, "active");
        }
        else
        {
            setState(m_portStateTable, config->first, "pending",
                     "Failed to reapply configuration after port recreation");
            requeuePort(config->first, config->second);
        }
    }
    catch (const exception &error)
    {
        SWSS_LOG_ERROR("Failed to reapply CSIG configuration on %s: %s",
                       config->first.c_str(), error.what());
        setState(m_portStateTable, config->first, "error", error.what());
    }
}

void CsigOrch::doTask()
{
    // Explicit ordering is required during warm replay because CSIG_GLOBAL
    // sorts before CSIG_PROFILE in the base ConsumerMap.
    const string order[] = {
        CFG_CSIG_PROFILE_TABLE_NAME,
        CFG_CSIG_GLOBAL_TABLE_NAME,
        CFG_CSIG_PORT_TABLE_NAME,
    };
    for (const auto &table : order)
    {
        const auto consumer = m_consumerMap.find(table);
        if (consumer != m_consumerMap.end())
        {
            consumer->second->drain();
        }
    }
}

Table &CsigOrch::stateTable(const Consumer &consumer)
{
    const auto &table = consumer.getTableName();
    if (table == CFG_CSIG_PROFILE_TABLE_NAME)
    {
        return m_profileStateTable;
    }
    if (table == CFG_CSIG_GLOBAL_TABLE_NAME)
    {
        return m_globalStateTable;
    }
    return m_portStateTable;
}

void CsigOrch::doTask(Consumer &consumer)
{
    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        const auto tuple = it->second;
        const auto key = kfvKey(tuple);
        const auto operation = kfvOp(tuple);
        task_process_status result = task_process_status::task_failed;

        try
        {
            const bool supported =
                (consumer.getTableName() == CFG_CSIG_PROFILE_TABLE_NAME && m_profileSupported) ||
                (consumer.getTableName() == CFG_CSIG_GLOBAL_TABLE_NAME && m_globalSupported) ||
                (consumer.getTableName() == CFG_CSIG_PORT_TABLE_NAME && m_portSupported);

            if (!supported)
            {
                if (operation == SET_COMMAND)
                {
                    setState(stateTable(consumer), key, "unsupported",
                             "CSIG is not supported by this platform");
                    result = task_process_status::task_invalid_entry;
                }
                else
                {
                    stateTable(consumer).del(key);
                    result = task_process_status::task_success;
                }
            }
            else if (consumer.getTableName() == CFG_CSIG_PROFILE_TABLE_NAME)
            {
                result = operation == SET_COMMAND
                    ? setProfile(key, kfvFieldsValues(tuple))
                    : removeProfile(key);
            }
            else if (consumer.getTableName() == CFG_CSIG_GLOBAL_TABLE_NAME)
            {
                result = operation == SET_COMMAND
                    ? setGlobal(key, kfvFieldsValues(tuple))
                    : removeGlobal(key);
            }
            else if (consumer.getTableName() == CFG_CSIG_PORT_TABLE_NAME)
            {
                result = operation == SET_COMMAND
                    ? setPort(key, kfvFieldsValues(tuple))
                    : resetPort(key);
            }
        }
        catch (const UnsupportedError &error)
        {
            SWSS_LOG_WARN("Unsupported %s|%s: %s",
                          consumer.getTableName().c_str(), key.c_str(), error.what());
            setState(stateTable(consumer), key, "unsupported", error.what());
            result = task_process_status::task_invalid_entry;
        }
        catch (const exception &error)
        {
            SWSS_LOG_ERROR("Failed to process %s|%s: %s",
                           consumer.getTableName().c_str(), key.c_str(), error.what());
            setState(stateTable(consumer), key, "error", error.what());
            result = task_process_status::task_invalid_entry;
        }

        if (result == task_process_status::task_need_retry)
        {
            ++it;
        }
        else
        {
            it = consumer.m_toSync.erase(it);
        }
    }
}

bool CsigOrch::getProfileOid(const string &name, sai_object_id_t &oid) const
{
    const auto profile = m_profiles.find(name);
    if (profile == m_profiles.end())
    {
        return false;
    }
    oid = profile->second.oid;
    return true;
}

bool CsigOrch::acquireProfile(const string &name)
{
    const auto profile = m_profiles.find(name);
    if (profile == m_profiles.end())
    {
        return false;
    }
    ++profile->second.aclReferences;
    publishProfileState(name);
    return true;
}

void CsigOrch::releaseProfile(const string &name)
{
    const auto profile = m_profiles.find(name);
    if (profile != m_profiles.end() && profile->second.aclReferences != 0)
    {
        --profile->second.aclReferences;
        publishProfileState(name);
    }
}

#endif
