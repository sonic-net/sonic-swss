#include "protectionstate.h"
#include "fpm/fpm.h"
#include "lib/fpm_protection_ids.h"
#include "ipaddress.h"
#include "logger.h"
#include "schema.h"
#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>

using namespace swss;
using namespace std;

static_assert(FPM_PROTECTION_GROUP_TYPE_TAG == (uint32_t(FPM_NHG_TYPE_L3_BPP) << NHG_ID_TYPE_POS),
              "Protection Group type must match the FPM wire contract");

namespace
{
using Fields = FpmProtectionState::Fields;
const char *objects = APP_L2_NEXTHOP_GROUP_TABLE_NAME;
const char *bindingTable = APP_BP_PROTECTION_BINDING_TABLE_NAME;

string field(const Fields &fields, const string &name)
{
    for (const auto &item : fields)
        if (fvField(item) == name)
        {
            return fvValue(item);
        }
    return {};
}

bool number(const string &text, uint32_t &value)
{
    if (text.empty() || any_of(text.begin(), text.end(), [](char c) { return c < '0' || c > '9'; }))
    {
        return false;
    }
    try
    {
        const auto parsed = stoull(text);
        if (parsed > numeric_limits<uint32_t>::max())
        {
            return false;
        }
        value = static_cast<uint32_t>(parsed);
        return true;
    }
    catch (const exception &) { return false; }
}

bool groupId(uint32_t id) { return NHG_ID_TYPE(id) == FPM_NHG_TYPE_L3_BPP; }
bool memberId(uint32_t id) { return NHG_ID_TYPE(id) == FPM_NHG_TYPE_L3_BPP_NH; }

Fields canonical(Fields fields)
{
    sort(fields.begin(), fields.end());
    return fields;
}

string memberIdentity(const Fields &fields)
{
    for (const auto &item : fields)
        if (fvField(item) == "nexthop_group")
        {
            return {};
        }
    const auto type = field(fields, "type");
    const auto family = field(fields, "family");
    if (type != "l2" && type != "l3")
    {
        return {};
    }
    try
    {
        const IpAddress ip(field(fields, "remote_vtep"));
        const string expected = ip.isV4() ? "AF_INET" : "AF_INET6";
        if (ip.isZero() || (!family.empty() && family != expected))
        {
            return {};
        }
        return type + "|" + expected + "|" + ip.to_string();
    }
    catch (const exception &) { return {}; }
}

bool groupShape(const Fields &fields)
{
    bool members = false;
    for (const auto &item : fields)
    {
        if (fvField(item) == "type" || fvField(item) == "remote_vtep" || fvField(item) == "router_mac")
        {
            return false;
        }
        if (fvField(item) == "nexthop_group")
        {
            members = true;
        }
    }
    return members;
}

bool validEsi(const string &esi)
{
    if (esi.size() != 29)
    {
        return false;
    }
    for (size_t i = 0; i < esi.size(); ++i)
    {
        if (i % 3 == 2)
        {
            if (esi[i] != ':')
            {
                return false;
            }
        }
        else if (!((esi[i] >= '0' && esi[i] <= '9') || (esi[i] >= 'a' && esi[i] <= 'f')))
        {
            return false;
        }
    }
    return true;
}
}

FpmProtectionState::FpmProtectionState(RedisPipeline *pipeline, ProducerStateTable &bindings) :
    m_pipeline(pipeline), m_bindingWriter(bindings),
    m_rows(pipeline->getDBConnector(), objects), m_writer(pipeline, objects, true),
    m_pending(pipeline->getDBConnector(), m_writer.getStateHashPrefix() + objects),
    m_bindings(pipeline->getDBConnector(), bindingTable),
    m_pendingBindings(pipeline->getDBConnector(), bindings.getStateHashPrefix() + bindingTable)
{
    load();
}

bool FpmProtectionState::readRow(const string &key, Fields &fields)
{
    return m_pending.get(key, fields) || m_rows.get(key, fields);
}

void FpmProtectionState::load()
{
    m_pipeline->flush();
    m_healthy = true;
    m_committed = {};
    m_unresolvedBindings.clear();
    set<string> keys;
    vector<string> current;
    for (Table *table : {&m_rows, &m_pending})
    {
        table->getKeys(current);
        keys.insert(current.begin(), current.end());
        current.clear();
    }
    for (const auto &key : keys)
    {
        uint32_t id = 0;
        if (!number(key, id) || (!memberId(id) && !groupId(id)))
        {
            continue;
        }
        Fields fields;
        if (!readRow(key, fields))
        {
            continue;
        }
        if (memberId(id) && !memberIdentity(fields).empty() && !groupShape(fields))
        {
            m_committed.rows[id] = canonical(fields);
        }
        else if (groupId(id) && groupShape(fields))
        {
            if (validEsi(field(fields, "esi")))
            {
                m_committed.rows[id] = canonical(fields);
            }
        }
    }
    keys.clear();
    for (Table *table : {&m_bindings, &m_pendingBindings})
    {
        table->getKeys(current);
        keys.insert(current.begin(), current.end());
        current.clear();
    }
    for (const auto &key : keys)
    {
        Fields fields;
        uint32_t id = 0;
        if ((m_pendingBindings.get(key, fields) || m_bindings.get(key, fields)) &&
            number(field(fields, "nexthop_group"), id))
        {
            m_committed.bindings[key] = id;
        }
    }
    m_work = m_committed;
    m_dirtyRows.clear();
    m_dirtyBindings.clear();
}

void FpmProtectionState::beginReplay()
{
    load();
    m_work = {};
    m_replaying = true;
    m_invalidReplay = false;
    SWSS_LOG_NOTICE("Stage FPM protection replay; retain committed objects until REPLAY_DONE");
}

void FpmProtectionState::rejectReplay()
{
    if (m_replaying)
    {
        m_invalidReplay = true;
    }
}

void FpmProtectionState::discardReplay()
{
    if (!m_replaying)
    {
        return;
    }
    m_replaying = false;
    m_invalidReplay = false;
    load();
    SWSS_LOG_NOTICE("Discard incomplete FPM protection replay; committed objects retained");
}

bool FpmProtectionState::add(uint32_t wireGroup, const string &esi, const Members &members, bool hasGroup)
{
    if (!m_healthy || (m_replaying && m_invalidReplay))
    {
        return false;
    }
    map<uint32_t, Fields> rows;
    set<uint32_t> groupMembers;
    try
    {
        for (const auto &member : members)
        {
            if (!memberId(member.first) || memberIdentity(member.second).empty())
            {
                throw invalid_argument("invalid Member ID or fields");
            }
            const auto fields = canonical(member.second);
            auto duplicate = rows.find(member.first);
            if (duplicate != rows.end() && duplicate->second != fields)
            {
                throw invalid_argument("conflicting duplicate Member ID");
            }
            rows[member.first] = fields;
            groupMembers.insert(member.first);
        }
        if (hasGroup)
        {
            if (!groupId(wireGroup) || !validEsi(esi))
            {
                throw invalid_argument("invalid Group ID or ESI");
            }
            string list;
            for (const auto member : groupMembers)
            {
                if (!list.empty())
                {
                    list += ',';
                }
                list += to_string(member);
            }
            rows[wireGroup] = canonical({{"nexthop_group", list}, {"esi", esi}});
        }
    }
    catch (const exception &e)
    {
        SWSS_LOG_WARN("Reject FPM protection snapshot group=%u reason=%s", wireGroup, e.what());
        rejectReplay();
        return false;
    }
    for (const auto &row : rows)
    {
        m_work.rows[row.first] = row.second;
        m_dirtyRows.insert(row.first);
    }
    resolveBindings();
    return m_replaying || publish(false);
}

bool FpmProtectionState::member(uint32_t wireId, const Fields &fields, bool deleting)
{
    if (!deleting)
    {
        return add(0, {}, {{wireId, fields}}, false);
    }
    if (!memberId(wireId))
    {
        return false;
    }
    m_work.rows.erase(wireId);
    m_dirtyRows.insert(wireId);
    return m_replaying || publish(false);
}

bool FpmProtectionState::group(uint32_t wireId, const string &esi, const Members &members, bool deleting)
{
    if (!deleting)
    {
        return add(wireId, esi, members, true);
    }
    if (!groupId(wireId))
    {
        return false;
    }
    m_work.rows.erase(wireId);
    m_dirtyRows.insert(wireId);
    return m_replaying || publish(false);
}

void FpmProtectionState::resolveBindings()
{
    for (auto pending = m_unresolvedBindings.begin(); pending != m_unresolvedBindings.end(); )
    {
        // Object existence is enough to publish the Binding. Peer/SAI
        // readiness belongs to orchagent, including an empty Group.
        if (!m_work.rows.count(pending->second))
        {
            ++pending;
            continue;
        }
        m_work.bindings[pending->first] = pending->second;
        m_dirtyBindings.insert(pending->first);
        pending = m_unresolvedBindings.erase(pending);
    }
}

bool FpmProtectionState::binding(const string &name, uint32_t wireGroup, bool deleting)
{
    if (!m_healthy || (m_replaying && m_invalidReplay))
    {
        return false;
    }
    if (deleting)
    {
        m_unresolvedBindings.erase(name);
        m_work.bindings.erase(name);
        m_dirtyBindings.insert(name);
    }
    else if (NHG_ID_TYPE(wireGroup) == FPM_NHG_TYPE_KERNEL_L2)
    {
        // FRR also sends the existing L2 ES backup Binding over FPM.
        // Preserve its kernel-owned Group ID unchanged.
        m_unresolvedBindings.erase(name);
        m_work.bindings[name] = wireGroup;
        m_dirtyBindings.insert(name);
    }
    else
    {
        m_unresolvedBindings[name] = wireGroup;
        resolveBindings();
    }
    return m_replaying || publish(false);
}

bool FpmProtectionState::sameIdentity(uint32_t id, const Fields &a, const Fields &b)
{
    if (groupId(id))
    {
        return groupShape(a) && validEsi(field(a, "esi")) && field(a, "esi") == field(b, "esi");
    }
    const auto identity = memberIdentity(a);
    return !groupShape(a) && !identity.empty() && identity == memberIdentity(b);
}

void FpmProtectionState::eraseRows(const vector<uint32_t> &ids)
{
    vector<uint32_t> owned;
    for (const auto id : ids)
    {
        Fields current;
        const auto old = m_committed.rows.find(id);
        if (readRow(to_string(id), current) &&
            (old == m_committed.rows.end() || !sameIdentity(id, current, old->second)))
        {
            SWSS_LOG_WARN("Preserve replaced protection row during keyed retirement FPM id=%u", id);
            continue;
        }
        m_writer.del(to_string(id));
        owned.push_back(id);
    }
    m_pipeline->flush();
    for (const auto id : owned)
    {
        const auto key = to_string(id);
        m_rows.del(key);
        m_pending.del(key);
    }
    m_pipeline->flush();
}

bool FpmProtectionState::publish(bool completeSnapshot)
{
    if (!m_healthy)
    {
        return false;
    }
    if (completeSnapshot)
    {
        for (const auto &row : m_committed.rows) m_dirtyRows.insert(row.first);
        for (const auto &row : m_work.rows) m_dirtyRows.insert(row.first);
        for (const auto &binding : m_committed.bindings) m_dirtyBindings.insert(binding.first);
        for (const auto &binding : m_work.bindings) m_dirtyBindings.insert(binding.first);
    }
    m_pipeline->flush();
    // Ownership validation is a separate pass. No Member/Group is queued until
    // the entire desired update is known not to overwrite another identity.
    for (const auto id : m_dirtyRows)
    {
        const auto row = m_work.rows.find(id);
        if (row == m_work.rows.end())
        {
            continue;
        }
        const auto old = m_committed.rows.find(id);
        if (old != m_committed.rows.end() && old->second == row->second)
        {
            continue;
        }
        Fields current;
        if (readRow(to_string(id), current) && !sameIdentity(id, current, row->second))
        {
            SWSS_LOG_ERROR("Preserve conflicting protection row FPM id=%u", id);
            m_healthy = false;
            rejectReplay();
            return false;
        }
    }
    for (const bool group : {false, true})
        for (const auto id : m_dirtyRows)
        {
            if (groupId(id) != group)
            {
                continue;
            }
            const auto row = m_work.rows.find(id);
            if (row == m_work.rows.end())
            {
                continue;
            }
            const auto old = m_committed.rows.find(id);
            if (old != m_committed.rows.end() && old->second == row->second)
            {
                continue;
            }
            m_writer.set(to_string(id), row->second);
        }
    for (const auto &name : m_dirtyBindings)
    {
        const auto binding = m_work.bindings.find(name);
        if (binding == m_work.bindings.end())
        {
            continue;
        }
        const auto old = m_committed.bindings.find(name);
        if (old == m_committed.bindings.end() || old->second != binding->second)
        {
            m_bindingWriter.set(name, {{"nexthop_group", to_string(binding->second)}});
        }
    }
    m_pipeline->flush();
    vector<string> deletedBindings;
    for (const auto &name : m_dirtyBindings)
        if (m_committed.bindings.count(name) && !m_work.bindings.count(name))
        {
            m_bindingWriter.del(name);
            deletedBindings.push_back(name);
        }
    m_pipeline->flush();
    for (const auto &key : deletedBindings)
    {
        m_bindings.del(key);
        m_pendingBindings.del(key);
    }
    for (const bool group : {true, false})
    {
        vector<uint32_t> deleted;
        for (const auto id : m_dirtyRows)
            if (groupId(id) == group && !m_work.rows.count(id) && m_committed.rows.count(id))
            {
                deleted.push_back(id);
            }
        eraseRows(deleted);
    }
    for (const auto id : m_dirtyRows)
    {
        const auto row = m_work.rows.find(id);
        if (row != m_work.rows.end())
        {
            m_committed.rows[id] = row->second;
        }
        else m_committed.rows.erase(id);
    }
    for (const auto &name : m_dirtyBindings)
    {
        const auto binding = m_work.bindings.find(name);
        if (binding != m_work.bindings.end())
        {
            m_committed.bindings[name] = binding->second;
        }
        else m_committed.bindings.erase(name);
    }
    m_dirtyRows.clear();
    m_dirtyBindings.clear();
    return true;
}

bool FpmProtectionState::completeReplay()
{
    if (!m_replaying)
    {
        return true; // Duplicate marker is harmless.
    }
    // Unknown Group references stay parked across the marker. A later
    // incremental Group can resolve them without a new FPM connection.
    if (m_invalidReplay || !m_healthy || !publish(true))
    {
        discardReplay();
        // A bad snapshot cannot turn this same session into live publication.
        // Only the next connection starts a new complete replay attempt.
        m_replaying = true;
        m_invalidReplay = true;
        SWSS_LOG_WARN("Rejected FPM protection replay; waiting for a new FPM session");
        return false;
    }
    m_replaying = false;
    SWSS_LOG_NOTICE("Committed FPM protection replay: %zu objects, %zu bindings",
                    m_committed.rows.size(), m_committed.bindings.size());
    return true;
}
