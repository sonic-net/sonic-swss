#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "producerstatetable.h"
#include "table.h"

namespace swss
{
// Owns only the FPM protection namespaces. Wire IDs are session-local lookup
// keys; persisted public Member/Group identity fields recover SONiC IDs.
class FpmProtectionState
{
public:
    using Fields = std::vector<FieldValueTuple>;
    using Members = std::vector<std::pair<uint32_t, Fields>>;
    FpmProtectionState(RedisPipeline *pipeline, ProducerStateTable &bindings);
    void beginReplay();
    void discardReplay();
    bool completeReplay();
    void rejectReplay();
    bool member(uint32_t wireId, const Fields &fields, bool deleting);
    bool group(uint32_t wireId, const std::string &esi, const Members &members, bool deleting);
    bool binding(const std::string &name, uint32_t wireGroup, bool deleting);

private:
    struct Model
    {
        std::map<uint32_t, Fields> rows;
        std::map<std::string, uint32_t> bindings;
    };
    struct Allocation
    {
        uint32_t member = 0;
        uint32_t group = 0;
    };
    RedisPipeline *m_pipeline;
    ProducerStateTable &m_bindingWriter;
    Table m_rows;
    ProducerStateTable m_writer;
    Table m_pending;
    Table m_ids;
    Table m_idWriter;
    Table m_bindings;
    Table m_pendingBindings;
    Model m_committed, m_work;
    std::set<uint32_t> m_orphans;
    std::unordered_map<std::string, uint32_t> m_memberIds, m_groupIds;
    std::unordered_map<uint32_t, uint32_t> m_wireMembers, m_wireGroups;
    std::unordered_map<std::string, uint32_t> m_unresolvedBindings;
    std::unordered_set<uint32_t> m_reserved;
    std::set<uint32_t> m_dirtyRows;
    std::set<std::string> m_dirtyBindings;
    Allocation m_next, m_persisted;
    bool m_replaying = false;
    bool m_invalidReplay = false;
    bool m_healthy = true;

    void load();
    void rebuildIdentities();
    bool readRow(const std::string &key, Fields &fields);
    uint32_t allocate(bool group, Allocation &next, std::unordered_set<uint32_t> &reserved);
    bool add(uint32_t wireGroup, const std::string &esi, const Members &members, bool hasGroup);
    void resolveBindings();
    bool publish(bool completeSnapshot);
    void eraseRows(const std::vector<uint32_t> &ids);
    bool sameIdentity(uint32_t id, const Fields &a, const Fields &b);
};
}
