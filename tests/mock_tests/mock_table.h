#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "table.h"

// Use this field in the mock test to simulate an exception during hget.
#define HGET_THROW_EXCEPTION_FIELD_NAME "hget_throw_exception"

namespace testing_db
{
    void reset();
    void resetOperationCounters();
    std::size_t getProducerSetCount(const std::string &tableName);
    std::size_t getProducerDelCount(const std::string &tableName);
    std::size_t writeCount(int dbId, const std::string &table, const std::string &key);
    /* Redis KEYS against the mock DB. Keys are table + separator + row. */
    std::vector<std::string> matchingRedisKeys(int dbId, const std::string &pattern);
    std::size_t getTableGetKeysCount(const std::string &tableName);
    std::vector<std::string> getProducerSetKeys(const std::string &tableName);
    std::vector<std::string> getProducerDelKeys(const std::string &tableName);
    std::size_t getTableGetCount(const std::string &tableName);
}
