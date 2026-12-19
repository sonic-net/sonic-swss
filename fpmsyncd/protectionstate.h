#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "producerstatetable.h"
#include "table.h"

namespace swss
{
// Stages FPM protection updates until REPLAY_DONE. Protection object keys use
// the IDs supplied by FRR for this session.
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
    RedisPipeline *m_pipeline;
    ProducerStateTable &m_bindingWriter;
    Table m_rows;
    ProducerStateTable m_writer;
    Table m_pending;
    Table m_bindings;
    Table m_pendingBindings;
    Model m_committed, m_work;
    std::unordered_map<std::string, uint32_t> m_unresolvedBindings;
    std::set<uint32_t> m_dirtyRows;
    std::set<std::string> m_dirtyBindings;
    bool m_replaying = false;
    bool m_invalidReplay = false;
    bool m_healthy = true;

    void load();
    bool readRow(const std::string &key, Fields &fields);
    bool add(uint32_t wireGroup, const std::string &esi, const Members &members, bool hasGroup);
    void resolveBindings();
    bool publish(bool completeSnapshot);
    void eraseRows(const std::vector<uint32_t> &ids);
    bool sameIdentity(uint32_t id, const Fields &a, const Fields &b);
};
}
