#include "table.h"
#include "producerstatetable.h"
#include "producertable.h"
#include "mock_table.h"
#include <set>
#include <memory>
#include <tuple>
#include <vector>

using TableDataT = std::map<std::string, std::vector<swss::FieldValueTuple>>;
using TablesT = std::map<std::string, TableDataT>;

namespace testing_db
{

    TableDataT gTableData;
    TablesT gTables;
    std::map<int, TablesT> gDB;
    std::map<std::string, std::size_t> gProducerSetCounts;
    std::map<std::string, std::size_t> gProducerDelCounts;
    std::map<std::tuple<int, std::string, std::string>, std::size_t> gWriteCounts;
    std::map<std::string, std::size_t> gTableGetCounts;
    std::map<std::string, std::size_t> gTableGetKeysCounts;

    void reset()
    {
        gDB.clear();
        resetOperationCounters();
        gWriteCounts.clear();
    }

    std::size_t writeCount(int dbId, const std::string &table, const std::string &key)
    {
        return gWriteCounts[std::make_tuple(dbId, table, key)];
    }

    void resetOperationCounters()
    {
        gProducerSetCounts.clear();
        gProducerDelCounts.clear();
        gTableGetCounts.clear();
        gTableGetKeysCounts.clear();
    }

    std::size_t getProducerSetCount(const std::string &tableName)
    {
        return gProducerSetCounts[tableName];
    }

    std::size_t getProducerDelCount(const std::string &tableName)
    {
        return gProducerDelCounts[tableName];
    }

    static bool redisGlobMatch(const std::string &pattern, const std::string &text)
    {
        std::size_t pi = 0;
        std::size_t ti = 0;
        std::size_t star = std::string::npos;
        std::size_t mark = 0;
        while (ti < text.size())
        {
            if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti]))
            {
                ++pi;
                ++ti;
            }
            else if (pi < pattern.size() && pattern[pi] == '*')
            {
                star = pi++;
                mark = ti;
            }
            else if (star != std::string::npos)
            {
                pi = star + 1;
                ti = ++mark;
            }
            else
            {
                return false;
            }
        }
        while (pi < pattern.size() && pattern[pi] == '*')
        {
            ++pi;
        }
        return pi == pattern.size();
    }

    std::vector<std::string> matchingRedisKeys(int dbId, const std::string &pattern)
    {
        std::vector<std::string> list;
        auto db = gDB.find(dbId);
        if (db == gDB.end())
        {
            return list;
        }
        for (const auto &table : db->second)
        {
            const std::string bar = table.first + "|";
            const std::string colon = table.first + ":";
            std::string sep;
            if (pattern.compare(0, bar.size(), bar) == 0)
            {
                sep = "|";
            }
            else if (pattern.compare(0, colon.size(), colon) == 0)
            {
                sep = ":";
            }
            else
            {
                continue;
            }
            for (const auto &row : table.second)
            {
                const std::string full = table.first + sep + row.first;
                if (redisGlobMatch(pattern, full))
                {
                    list.push_back(full);
                }
            }
        }
        return list;
    }

    std::size_t getTableGetCount(const std::string &tableName)
    {
        return gTableGetCounts[tableName];
    }

    std::size_t getTableGetKeysCount(const std::string &tableName)
    {
        return gTableGetKeysCounts[tableName];
    }
}

namespace swss
{

    using namespace testing_db;

    void merge_values(std::vector<FieldValueTuple> &existing_values, const std::vector<FieldValueTuple> &values)
    {
        std::vector<FieldValueTuple> new_values(values);
        std::set<std::string> field_set;
        for (auto &value : values)
        {
            field_set.insert(fvField(value));
        }
        for (auto &value : existing_values)
        {
            auto &field = fvField(value);
            if (field_set.find(field) != field_set.end())
            {
                continue;
            }
            new_values.push_back(value);
        }
        existing_values.swap(new_values);
    }

    bool _hget(int dbId, const std::string &tableName, const std::string &key, const std::string &field, std::string &value)
    {
        auto table = gDB[dbId][tableName];
        if (table.find(key) == table.end())
        {
            return false;
        }

        for (const auto &it : table[key])
        {
            if (it.first == field)
            {
                value = it.second;
                return true;
            }
        }

        return false;
    }

    bool Table::get(const std::string &key, std::vector<FieldValueTuple> &ovalues)
    {
        ++testing_db::gTableGetCounts[getTableName()];
        auto table = gDB[m_pipe->getDbId()][getTableName()];
        if (table.find(key) == table.end())
        {
            return false;
        }

        ovalues = table[key];
        return true;
    }

    bool Table::hget(const std::string &key, const std::string &field, std::string &value)
    {
        return _hget(m_pipe->getDbId(), getTableName(), key, field, value);
    }

    void Table::set(const std::string &key,
                    const std::vector<FieldValueTuple> &values,
                    const std::string &op,
                    const std::string &prefix)
    {
        ++gWriteCounts[std::make_tuple(m_pipe->getDbId(), getTableName(), key)];
        auto &table = gDB[m_pipe->getDbId()][getTableName()];
        auto iter = table.find(key);
        if (iter == table.end())
        {
            table[key] = values;
        }
        else
        {
            merge_values(iter->second, values);
        }
    }

    void Table::hset(const std::string &key, const std::string &field, const std::string &value,
                const std::string& op, const std::string& prefix)
    {
        FieldValueTuple fvp(field, value);
        std::vector<FieldValueTuple> attrs = { fvp };

        Table::set(key, attrs, op, prefix);
    }

    void Table::getKeys(std::vector<std::string> &keys)
    {
        ++testing_db::gTableGetKeysCounts[getTableName()];
        keys.clear();
        auto table = gDB[m_pipe->getDbId()][getTableName()];
        for (const auto &it : table)
        {
            keys.push_back(it.first);
        }
    }

    void Table::del(const std::string &key, const std::string& /* op */, const std::string& /*prefix*/)
    {
        ++gWriteCounts[std::make_tuple(m_pipe->getDbId(), getTableName(), key)];
        auto table = gDB[m_pipe->getDbId()].find(getTableName());
        if (table != gDB[m_pipe->getDbId()].end()){
            table->second.erase(key);
        }
    }

    void Table::hdel(const std::string &key, const std::string &field, const std::string &op, const std::string &prefix)
    {
        ++gWriteCounts[std::make_tuple(m_pipe->getDbId(), getTableName(), key)];
        auto &table = gDB[m_pipe->getDbId()][getTableName()];
        auto key_iter = table.find(key);
        if (key_iter == table.end())
        {
            return;
        }

        auto &attrs = key_iter->second;
        std::vector<FieldValueTuple> new_attrs;
        for (const auto &attr : attrs)
        {
            if (attr.first != field)
            {
                new_attrs.push_back(attr);
            }
        }

        if (new_attrs.empty())
        {
            table.erase(key);
        }
        else
        {
            table[key] = new_attrs;
        }
    }
    
    void ProducerStateTable::set(const std::string &key,
                                 const std::vector<FieldValueTuple> &values,
                                 const std::string &op,
                                 const std::string &prefix)
    {
        ++gProducerSetCounts[getTableName()];
        auto &table = gDB[m_pipe->getDbId()][getTableName()];
        auto iter = table.find(key);
        if (iter == table.end())
        {
            table[key] = values;
        }
        else
        {
            merge_values(iter->second, values);
        }
    }

    void ProducerStateTable::del(const std::string &key,
                                 const std::string &op,
                                 const std::string &prefix)
    {
        ++gProducerDelCounts[getTableName()];
        auto &table = gDB[m_pipe->getDbId()][getTableName()];
        table.erase(key);
        // The real del() also drops the staged entry ("_" + table); model that.
        gDB[m_pipe->getDbId()]["_" + getTableName()].erase(key);
    }

    void ProducerStateTable::set(const std::vector<KeyOpFieldsValuesTuple>& values)
    {
        for (const auto& kfv : values)
        {
            set(kfvKey(kfv), kfvFieldsValues(kfv));
        }
    }

    void ProducerStateTable::del(const std::vector<std::string>& keys)
    {
        for (const auto& key : keys)
        {
            del(key);
        }
    }

    std::shared_ptr<std::string> DBConnector::hget(const std::string &key, const std::string &field)
    {
        std::string value;

        if (field == HGET_THROW_EXCEPTION_FIELD_NAME)
        {
            throw std::runtime_error("HGET failed, unexpected reply type, memory exception");
        }

        if (_hget(getDbId(), key, "", field, value))
        {
            std::shared_ptr<std::string> ptr(new std::string(value));
            return ptr;
        }
        else
        {
            return std::shared_ptr<std::string>(NULL);
        }
    }

    int64_t DBConnector::hdel(const std::string &key, const std::string &field)
    {
        // DBConnector uses a complete Redis key; Table splits it into table/key.
        // Both APIs must address the same hash, as they do in Redis.
        auto &db = gDB[getDbId()];
        std::vector<FieldValueTuple> *attrs = nullptr;
        auto direct = db.find(key);
        if (direct != db.end() && direct->second.count(""))
            attrs = &direct->second.at("");
        if (!attrs)
        {
            for (auto &table : db)
            {
                auto prefix = table.first.size();
                if (key.size() <= prefix || key.compare(0, prefix, table.first) != 0 ||
                    (key[prefix] != ':' && key[prefix] != '|')) continue;
                auto entry = table.second.find(key.substr(prefix + 1));
                if (entry != table.second.end()) { attrs = &entry->second; break; }
            }
        }
        if (!attrs) return 0;
        int64_t removed = 0;
        for (auto it = attrs->begin(); it != attrs->end();)
        {
            if (it->first == field) { it = attrs->erase(it); ++removed; }
            else ++it;
        }
        return removed;
    }

    void DBConnector::hset(const std::string &key, const std::string &field, const std::string &value)
    {
        FieldValueTuple fvp(field, value);
        std::vector<FieldValueTuple> attrs = { fvp };

        auto &table = gDB[getDbId()][key];
        auto iter = table.find("");
        if (iter == table.end())
        {
            table[""] = attrs;
        }
        else
        {
            merge_values(iter->second, attrs);
        }
    }

    void ProducerTable::set(const std::string &key,
                            const std::vector<FieldValueTuple> &values,
                            const std::string &op,
                            const std::string &prefix)
    {
        auto &table = gDB[m_pipe->getDbId()][getTableName()];
        auto iter = table.find(key);
        if (iter == table.end())
        {
            table[key] = values;
        }
        else
        {
            merge_values(iter->second, values);
        }
    }

    void ProducerTable::del(const std::string &key,
                            const std::string &op,
                            const std::string &prefix)
    {
        auto &table = gDB[m_pipe->getDbId()][getTableName()];
        table.erase(key);
    }
}
