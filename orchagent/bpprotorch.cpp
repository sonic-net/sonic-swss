#include "bpprotorch.h"
#include "portsorch.h"
#include <stdexcept>

#include <algorithm>
#include <ctime>
#include <limits>
#include <set>

#include "logger.h"

using namespace swss;

namespace
{
std::vector<TableConnector> protectionTables(DBConnector *config, DBConnector *app)
{
    std::vector<TableConnector> tables;
    tables.emplace_back(config, CFG_BRIDGE_PORT_PROTECTION_TABLE_NAME);
    if (app)
    {
        tables.emplace_back(app, APP_BP_PROTECTION_BINDING_TABLE_NAME);
    }
    return tables;
}

bool parseTimer(const std::string &value, uint32_t &timer)
{
    if (value.empty())
    {
        return false;
    }

    uint32_t parsed = 0;
    for (char ch : value)
    {
        if (ch < '0' || ch > '9')
        {
            return false;
        }
        const uint32_t digit = ch - '0';
        if (parsed > (std::numeric_limits<uint32_t>::max() - digit) / 10)
        {
            return false;
        }
        parsed = parsed * 10 + digit;
    }
    timer = parsed;
    return true;
}

bool parsePolicy(const std::vector<FieldValueTuple> &fields, BpProtEntry &entry)
{
    std::set<std::string> seen;
    for (const auto &field : fields)
    {
        const auto &name = fvField(field);
        const auto &value = fvValue(field);
        if (!seen.insert(name).second)
        {
            return false;
        }

        // ConfigDBConnector encodes an empty JSON object as NULL=NULL.
        // It may remain alongside explicit fields after an incremental SET.
        if (name == "NULL")
        {
            if (value != "NULL")
            {
                return false;
            }
            continue;
        }
        if (name == "protection_mode")
        {
            if (value != "SOFTWARE")
            {
                return false;
            }
        }
        else if (name == "admin_mode")
        {
            if (value == "AUTO")
            {
                entry.adminMode = BpProtAdminMode::AUTO;
            }
            else if (value == "PRIMARY")
            {
                entry.adminMode = BpProtAdminMode::PRIMARY;
            }
            else if (value == "PROTECTION")
            {
                entry.adminMode = BpProtAdminMode::PROTECTION;
            }
            else
            {
                return false;
            }
        }
        else if (name == "revertive")
        {
            if (value != "true" && value != "false")
            {
                return false;
            }
            entry.revertive = value == "true";
        }
        else if (name == "wait_to_restore_time_ms")
        {
            if (!parseTimer(value, entry.waitToRestoreTimeMs))
            {
                return false;
            }
        }
        else if (name == "t_binding_hold_ms")
        {
            if (!parseTimer(value, entry.bindingHoldTimeMs))
            {
                return false;
            }
        }
        else
        {
            return false;
        }
    }
    return true;
}
} // namespace

bool BpProtOrch::validPortChannelName(const std::string &name)
{
    const std::string prefix = "PortChannel";
    return name.compare(0, prefix.size(), prefix) == 0 && name.size() > prefix.size() &&
           name.size() <= prefix.size() + 4 &&
           std::all_of(name.begin() + prefix.size(), name.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
}

BpProtOrch::BpProtOrch(DBConnector *configDb, DBConnector *stateDb)
    : BpProtOrch(configDb, stateDb, nullptr, nullptr, nullptr)
{
}

BpProtOrch::BpProtOrch(DBConnector *configDb, DBConnector *stateDb, DBConnector *appDb, PortsOrch *ports,
                       L2NhgOrch *groups)
    : Orch(protectionTables(configDb, appDb)), m_ports(ports), m_groups(groups),
      m_configTable(configDb, CFG_BRIDGE_PORT_PROTECTION_TABLE_NAME),
      m_stateTable(stateDb, STATE_BRIDGE_PORT_PROTECTION_TABLE_NAME)
{
    SWSS_LOG_ENTER();
    if (appDb)
    {
        if (!m_ports || !m_groups)
        {
            throw std::invalid_argument("BpProtOrch runtime requires PortsOrch and L2NhgOrch");
        }
        m_bindingTable = std::make_unique<Table>(appDb, APP_BP_PROTECTION_BINDING_TABLE_NAME);
        initializeFsmTimer();
    }
}

const BpProtEntry *BpProtOrch::getEntry(const std::string &ifname) const
{
    const auto entry = m_entries.find(ifname);
    return entry == m_entries.end() ? nullptr : &entry->second;
}

bool BpProtOrch::hasPortProtectionState(const std::string &ifname) const
{
    return m_entries.count(ifname) || m_attachments.count(ifname);
}

void BpProtOrch::publishConfig(const std::string &ifname, const BpProtEntry &entry)
{
    SWSS_LOG_ENTER();
    const char *adminMode = "UNKNOWN";
    switch (entry.adminMode)
    {
    case BpProtAdminMode::AUTO:
        adminMode = "AUTO";
        break;
    case BpProtAdminMode::PRIMARY:
        adminMode = "PRIMARY";
        break;
    case BpProtAdminMode::PROTECTION:
        adminMode = "PROTECTION";
        break;
    }
    // CONFIG acceptance alone cannot certify a SAI path or STEADY state.
    const std::vector<FieldValueTuple> fields = {{"protection_type", "sw_protection"}, {"admin_mode", adminMode}};
    // Runtime publication writes the complete HLD row and preserves only a
    // valid observation of the current bridge-port attachment.
    m_stateTable.set(ifname, fields);
    publishState(ifname, "INCONSISTENT", "config_set");
    SWSS_LOG_NOTICE("event=config_set ifname=%s config_admin_mode=%s reconciliation_state=INCONSISTENT", ifname.c_str(),
                    adminMode);
    std::vector<FieldValueTuple> published;
    m_stateTable.get(ifname, published);
    for (const auto &field : published)
    {
        SWSS_LOG_INFO("event=state_publish ifname=%s field=%s value=%s", ifname.c_str(), fvField(field).c_str(),
                      fvValue(field).c_str());
    }
}

// Consume the current CONFIG_DB row, publish accepted policy, then sync SAI and FDB retention.
// Each task is retired after its authoritative row has been checked.
void BpProtOrch::doTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();
    if (consumer.getTableName() == APP_BP_PROTECTION_BINDING_TABLE_NAME)
    {
        consumeBinding(consumer);
        return;
    }
    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        const auto task = it->second;
        it = consumer.m_toSync.erase(it);
        const auto ifname = kfvKey(task);
        const auto op = kfvOp(task);
        if (op == DEL_COMMAND || op == SET_COMMAND)
        {
            // A queued DEL may be stale if the row was recreated before this
            // task ran. Read the authoritative row here, outside the FDB path.
            std::vector<FieldValueTuple> fields;
            if (!m_configTable.get(ifname, fields))
            {
                auto attachment = m_attachments.find(ifname);
                if (attachment != m_attachments.end())
                {
                    attachment->second.cleanupBlocked = false;
                    attachment->second.cleanupRetryAttempts = 0;
                    attachment->second.cleanupRetryAt = 0;
                }
                m_entries.erase(ifname);
                m_stateTable.del(ifname);
                if (attachment != m_attachments.end())
                {
                    attachment->second.publishedFields.clear();
                    attachment->second.statePublished = false;
                }
                SWSS_LOG_NOTICE("event=%s ifname=%s state_deleted=true",
                                op == SET_COMMAND ? "stale_set" : "config_del", ifname.c_str());
            }
            else
            {
                // Consumer coalescing can retain fields removed from Redis.
                // Start from defaults and parse the current row instead.
                BpProtEntry candidate;
                if (validPortChannelName(ifname) && parsePolicy(fields, candidate))
                {
                    m_entries[ifname] = candidate;
                    publishConfig(ifname, candidate);
                    if (m_bindingTable)
                    {
                        auto &attachment = m_attachments[ifname];
                        if (attachment.blocked)
                        {
                            attachment.wtrEligible = false;
                            attachment.wtrCompleted = false;
                        }
                        attachment.blocked = false;
                        attachment.cleanupBlocked = false;
                        attachment.cleanupRetryAttempts = 0;
                        attachment.cleanupRetryAt = 0;
                        attachment.partialFailure = false;
                        attachment.terminalOperation.clear();
                        attachment.terminalAttributes.clear();
                        attachment.terminalStatus = SAI_STATUS_SUCCESS;
                        attachment.resetBackoffOnEvent = true;
                    }
                }
                else
                {
                    SWSS_LOG_ERROR("event=config_reject ifname=%s reason=invalid_policy_or_interface", ifname.c_str());
                }
            }
        }
        else
        {
            SWSS_LOG_ERROR("event=config_reject ifname=%s reason=unsupported_operation op=%s", ifname.c_str(),
                           op.c_str());
        }
        if (m_bindingTable)
        {
            syncPort(ifname);
        }
        updateFdbProtectionIntent(ifname);
    }
}
