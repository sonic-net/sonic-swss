#include "exec.h"
#include "teammgr.h"
#include "logger.h"
#include "shellcmd.h"
#include "tokenize.h"
#include "warm_restart.h"
#include "portmgr.h"
#include <swss/redisutility.h>

#include <algorithm>
#include <iostream>
#include <iterator>
#include <fstream>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <cerrno>
#include <signal.h>
#include <unistd.h>
#include <netlink/route/link.h>


using namespace std;
using namespace swss;

#define DEFAULT_LACP_FALLBACK_TIMEOUT 90


TeamMgr::TeamMgr(DBConnector *confDb, DBConnector *applDb, DBConnector *statDb,
        const vector<TableConnector> &tables) :
    Orch(tables),
    m_cfgMetadataTable(confDb, CFG_DEVICE_METADATA_TABLE_NAME),
    m_cfgPortTable(confDb, CFG_PORT_TABLE_NAME),
    m_cfgLagTable(confDb, CFG_LAG_TABLE_NAME),
    m_cfgLagMemberTable(confDb, CFG_LAG_MEMBER_TABLE_NAME),
    m_appPortTable(applDb, APP_PORT_TABLE_NAME),
    m_appLagTable(applDb, APP_LAG_TABLE_NAME),
    m_statePortTable(statDb, STATE_PORT_TABLE_NAME),
    m_stateLagTable(statDb, STATE_LAG_TABLE_NAME),
    m_stateMACsecIngressSATable(statDb, STATE_MACSEC_INGRESS_SA_TABLE_NAME),
    m_stateDb(statDb)
{
    SWSS_LOG_ENTER();

    // Clean up state database LAG entries
    vector<string> keys;
    m_stateLagTable.getKeys(keys);

    for (auto alias : keys)
    {
        m_stateLagTable.del(alias);
    }

    // Get the MAC address from configuration database
    vector<FieldValueTuple> fvs;
    m_cfgMetadataTable.get("localhost", fvs);
    auto it = find_if(fvs.begin(), fvs.end(), [](const FieldValueTuple &fv) {
            return fv.first == "mac";
            });

    if (it == fvs.end())
    {
        throw runtime_error("Failed to get MAC address from configuration database");
    }

    m_mac = MacAddress(it->second);
}

bool TeamMgr::isPortStateOk(const string &alias)
{
    SWSS_LOG_ENTER();

    vector<FieldValueTuple> temp;

    if (!m_statePortTable.get(alias, temp))
    {
        SWSS_LOG_INFO("Port %s is not ready", alias.c_str());
        return false;
    }

    auto state_opt = swss::fvsGetValue(temp, "state", true);
    if (!state_opt)
    {
        SWSS_LOG_INFO("Port %s is not ready", alias.c_str());
        return false;
    }

    return true;
}

bool TeamMgr::isLagStateOk(const string &alias)
{
    SWSS_LOG_ENTER();

    vector<FieldValueTuple> temp;

    if (!m_stateLagTable.get(alias, temp))
    {
        SWSS_LOG_INFO("Lag %s is not ready", alias.c_str());
        return false;
    }

    return true;
}

bool TeamMgr::isMACsecAttached(const std::string &port)
{
    SWSS_LOG_ENTER();

    vector<FieldValueTuple> temp;

    if (!m_cfgPortTable.get(port, temp))
    {
        SWSS_LOG_INFO("Port %s is not ready", port.c_str());
        return false;
    }

    auto macsec_opt = swss::fvsGetValue(temp, "macsec", true);
    if (!macsec_opt || macsec_opt->empty())
    {
        SWSS_LOG_INFO("MACsec isn't setted on the port %s", port.c_str());
        return false;
    }

    return true;
}

/* True if STATE_DB holds at least one MACSEC_INGRESS_SA_TABLE|<port>|<sci>|<an>
 * row, i.e. an ingress SA is programmed for the port and it can decrypt what
 * the partner sends. A rekey installs the new AN before the old one is removed,
 * so this never drops to false during a healthy rekey. The lookup is this
 * port's keys only: Ethernet4 must not count an Ethernet40 SA. */
bool TeamMgr::hasMACsecIngressSA(const std::string &port)
{
    const string pattern = m_stateMACsecIngressSATable.getKeyName(
        port + state_db_key_delimiter + "*");
    return !m_stateDb->keys(pattern).empty();
}

bool TeamMgr::isMACsecIngressSAOk(const std::string &port)
{
    SWSS_LOG_ENTER();

    if (hasMACsecIngressSA(port))
    {
        SWSS_LOG_NOTICE(" MACsec is ready on the port %s", port.c_str());
        return true;
    }

    SWSS_LOG_INFO("MACsec is NOT ready on the port %s", port.c_str());
    return false;
}

void TeamMgr::doTask()
{
    SWSS_LOG_ENTER();

    /* Failed teamdctl pushes stay in the desired map with no matching
     * pushed entry. Retry them on the existing one-second select timeout
     * rather than waiting for another MACsec notification. */
    retryMacsecMemberGates();
    Orch::doTask();
}

void TeamMgr::doTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto table = consumer.getTableName();

    SWSS_LOG_INFO("Get task from table %s", table.c_str());

    if (table == CFG_LAG_TABLE_NAME)
    {
        doLagTask(consumer);
    }
    else if (table == CFG_LAG_MEMBER_TABLE_NAME)
    {
        doLagMemberTask(consumer);
    }
    else if (table == STATE_PORT_TABLE_NAME)
    {
        doPortUpdateTask(consumer);
    }
    else if (table == STATE_MACSEC_INGRESS_SA_TABLE_NAME)
    {
        doMacsecIngressSaTask(consumer);
    }
    else if (table == STATE_MACSEC_PORT_TABLE_NAME)
    {
        doMacsecPortTask(consumer);
    }
}

void TeamMgr::cleanTeamProcesses()
{
    SWSS_LOG_ENTER();
    SWSS_LOG_NOTICE("Cleaning up LAGs during shutdown...");

    std::unordered_map<std::string, int> aliasPidMap;

    for (const auto& alias: m_lagList)
    {
        pid_t pid;
        // Sleep for 10 milliseconds so as to not overwhelm the netlink
        // socket buffers with events about interfaces going down
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        try
        {
            ifstream pidFile("/var/run/teamd/" + alias + ".pid");
            if (pidFile.is_open())
            {
                pidFile >> pid;
                aliasPidMap[alias] = pid;
                SWSS_LOG_INFO("Read port channel %s pid %d", alias.c_str(), pid);
            }
            else
            {
                SWSS_LOG_NOTICE("Unable to read pid file for %s, skipping...", alias.c_str());
                continue;
            }
        }
        catch (const std::exception &e)
        {
            // Handle Warm/Fast reboot scenario
            SWSS_LOG_NOTICE("Skipping non-existent port channel %s pid...", alias.c_str());
            continue;
        }

        if (kill(pid, SIGTERM))
        {
            SWSS_LOG_ERROR("Failed to send SIGTERM to port channel %s pid %d: %s", alias.c_str(), pid, strerror(errno));
            aliasPidMap.erase(alias);
        }
        else
        {
            SWSS_LOG_NOTICE("Sent SIGTERM to port channel %s pid %d", alias.c_str(), pid);
        }
    }

    for (const auto& cit: aliasPidMap)
    {
        const auto &alias = cit.first;
        const auto &pid = cit.second;

        SWSS_LOG_NOTICE("Waiting for port channel %s pid %d to stop...", alias.c_str(), pid);

        while (!kill(pid, 0))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    SWSS_LOG_NOTICE("LAGs cleanup is done");
}

void TeamMgr::doLagTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();
    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple t = it->second;

        string alias = kfvKey(t);
        string op = kfvOp(t);

        if (op == SET_COMMAND)
        {
            int min_links = 0;
            bool fallback = false;
            int fallback_timeout = 0;
            bool fast_rate = false;
            bool active = true;
            string admin_status = DEFAULT_ADMIN_STATUS_STR;
            string mtu = DEFAULT_MTU_STR;
            string learn_mode;
            string tpid;
            string sys_mac;

            // Use the current CONFIG_DB entry so that a field removed while
            // this task was queued falls back to its default.
            vector<FieldValueTuple> fvs;
            if (!m_cfgLagTable.get(alias, fvs))
            {
                fvs = kfvFieldsValues(t);
            }

            for (auto i : fvs)
            {
                if (fvField(i) == "min_links")
                {
                    min_links = stoi(fvValue(i));
                    SWSS_LOG_INFO("Get min_links value %d", min_links);
                }
                else if (fvField(i) == "fallback")
                {
                    fallback = fvValue(i) == "true";
                    SWSS_LOG_INFO("Get fallback option %s",
                            fallback ? "true" : "false");
                }
                else if (fvField(i) == "fallback_timeout")
                {
                    fallback_timeout = stoi(fvValue(i));
                    SWSS_LOG_INFO("Get fallback_timeout value %d", fallback_timeout);
                }
                else if (fvField(i) == "admin_status")
                {
                    admin_status = fvValue(i);;
                    SWSS_LOG_INFO("Get admin_status %s",
                            admin_status.c_str());
                }
                else if (fvField(i) == "mtu")
                {
                    mtu = fvValue(i);
                    SWSS_LOG_INFO("Get MTU %s", mtu.c_str());
                }
                else if (fvField(i) == "learn_mode")
                {
                    learn_mode = fvValue(i);
                    SWSS_LOG_INFO("Get learn_mode %s",
                            learn_mode.c_str());
                }
                else if (fvField(i) == "tpid")
                {
                    tpid = fvValue(i);
                    SWSS_LOG_INFO("Get TPID %s", tpid.c_str());
                }
                else if (fvField(i) == "fast_rate")
                {
                    fast_rate = fvValue(i) == "true";
                    SWSS_LOG_INFO("Get fast_rate `%s`",
                                  fast_rate ? "true" : "false");
                }
                else if (fvField(i) == "active")
                {
                    active = fvValue(i) == "true";
                    SWSS_LOG_INFO("Get active `%s`",
                                  active ? "true" : "false");
                }
                else if (fvField(i) == "system_mac")
                {
                    sys_mac = fvValue(i);
                    SWSS_LOG_INFO("Get sys_mac %s.", sys_mac.c_str());
                }
            }

            LagRunnerAttrs runner_attrs;
            runner_attrs.min_links = min_links;
            runner_attrs.fallback = fallback;
            runner_attrs.fallback_timeout = static_cast<uint16_t>(fallback_timeout != 0 ?
                fallback_timeout : DEFAULT_LACP_FALLBACK_TIMEOUT);
            runner_attrs.fast_rate = fast_rate;
            runner_attrs.active = active;
            bool need_recreate = false;

            if (m_lagList.find(alias) == m_lagList.end())
            {
                if (addLag(alias, min_links, fallback, fast_rate, runner_attrs.fallback_timeout, active) == task_need_retry)
                {
                    // If LAG creation fails, we need to clean up any potentially orphaned teamd processes
                    removeLag(alias);
                    it++;
                    continue;
                }

                m_lagList.insert(alias);
                m_lagRunnerAttrs[alias] = runner_attrs;

                if (m_lagRecreatePending.erase(alias))
                {
                    resyncLagMembers(alias);
                }

                /* A MACsec or member event can arrive before the LAG is in
                 * m_lagList; evaluate then no-ops and the task is dropped.
                 * Re-evaluate now that teamd exists. */
                evaluateMacsecMembersOfLag(alias);
            }
            else
            {
                // Force recreate only when teamd is gone and the netdev is gone.
                // A missing pid with a live device is treated as still present.
                if (!isTeamdRunning(alias))
                {
                    stringstream show_cmd;
                    string show_res;
                    show_cmd << IP_CMD << " link show " << shellquote(alias);
                    if (exec(show_cmd.str(), show_res) != 0)
                    {
                        SWSS_LOG_WARN("teamd for %s is not running, recreating LAG",
                                alias.c_str());
                        need_recreate = true;
                    }
                }

                const LagRunnerAttrs &cur = m_lagRunnerAttrs[alias];
                bool runner_changed =
                    cur.min_links != runner_attrs.min_links ||
                    cur.fallback != runner_attrs.fallback ||
                    cur.fallback_timeout != runner_attrs.fallback_timeout ||
                    cur.fast_rate != runner_attrs.fast_rate ||
                    cur.active != runner_attrs.active;

                if (!need_recreate && runner_changed)
                {
                    // A failed update is retried. The LAG is only recreated
                    // when teamd is gone (checked above); a recreate starts
                    // teamd with the new values, and teamdctl cannot reach a
                    // teamd that is gone.
                    if (!setLagRunnerAttrs(alias, runner_attrs))
                    {
                        SWSS_LOG_ERROR("Failed to hot-update runner attrs on %s, will retry",
                                alias.c_str());
                        it++;
                        continue;
                    }
                }

                if (need_recreate)
                {
                    removeLag(alias);
                    m_lagList.erase(alias);
                    m_lagRunnerAttrs.erase(alias);
                    if (addLag(alias, min_links, fallback, fast_rate, runner_attrs.fallback_timeout, active) == task_need_retry)
                    {
                        // The next SET goes through the create path, which
                        // re-adds the members.
                        removeLag(alias);
                        m_lagRecreatePending.insert(alias);
                        it++;
                        continue;
                    }
                    m_lagList.insert(alias);
                    m_lagRunnerAttrs[alias] = runner_attrs;
                    resyncLagMembers(alias);
                    evaluateMacsecMembersOfLag(alias);
                }
            }

            // Do not throw on transient "device does not exist" after recreate;
            // retry the SET until the team netdev is ready.
            if (!setLagAdminStatus(alias, admin_status))
            {
                it++;
                continue;
            }
            if (!setLagMtu(alias, mtu))
            {
                it++;
                continue;
            }
            if (!learn_mode.empty())
            {
                setLagLearnMode(alias, learn_mode);
                SWSS_LOG_NOTICE("Configure %s MAC learn mode to %s", alias.c_str(), learn_mode.c_str());
            }
            if (!tpid.empty())
            {
                setLagTpid(alias, tpid);
                SWSS_LOG_NOTICE("Configure %s TPID to %s", alias.c_str(), tpid.c_str());
            }
            if (!sys_mac.empty())
            {
                if (setLagSysmac(alias, sys_mac))
                {
                    SWSS_LOG_NOTICE("Successfully configured %s sys_mac to %s", alias.c_str(), sys_mac.c_str());
                }
                else
                {
                    SWSS_LOG_ERROR("Failed to configure %s sys_mac to %s", alias.c_str(), sys_mac.c_str());
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            if (m_lagList.find(alias) != m_lagList.end())
            {
                /* Keep the LAG, its gate maps, and this task when teamd is
                 * still running. A missing pid file, or a stale one (kill
                 * returns ESRCH), means teamd is already gone; removeLag
                 * clears the maps and returns true. */
                if (!removeLag(alias))
                {
                    it++;
                    continue;
                }
                m_lagList.erase(alias);
                m_lagRunnerAttrs.erase(alias);
            }
            m_lagRecreatePending.erase(alias);
        }

        it = consumer.m_toSync.erase(it);
    }
}

void TeamMgr::doLagMemberTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple t = it->second;

        auto tokens = tokenize(kfvKey(t), config_db_key_delimiter);
        auto lag = tokens[0];
        auto member = tokens[1];

        auto op = kfvOp(t);

        if (op == SET_COMMAND)
        {
            if (!isPortStateOk(member) || !isLagStateOk(lag))
            {
                it++;
                continue;
            }
            if (isMACsecAttached(member) && !isMACsecIngressSAOk(member))
            {
                if (isPortEnslaved(member))
                {
                    /* Already a teamd port (teammgrd came back while the
                     * member's MACsec session was down): no SA is going to
                     * release a deferred add, so hold the member out of the
                     * distributor through the gate instead. */
                    evaluateMacsecMemberGate(member);
                    it = consumer.m_toSync.erase(it);
                    continue;
                }
                it++;
                continue;
            }
            task_process_status status = addLagMember(lag, member);
            if (status == task_need_retry)
            {
                it++;
                continue;
            }
            /* Already in teamd (warm start). addLagMember did not record
             * fail-open, so the gate teamd holds is unknown. */
            if (status == task_ignore && isPortEnslaved(member))
            {
                evaluateMacsecMemberGate(member);
            }
        }
        else if (op == DEL_COMMAND)
        {
            if (!removeLagMember(lag, member))
            {
                it++;
                continue;
            }
        }

        it = consumer.m_toSync.erase(it);
    }
}

bool TeamMgr::checkPortIffUp(const string &port)
{
    SWSS_LOG_ENTER();

    struct ifreq ifr;
    memcpy(ifr.ifr_name, port.c_str(), strlen(port.c_str()));
    ifr.ifr_name[strlen(port.c_str())] = 0;

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd == -1 || ioctl(fd, SIOCGIFFLAGS, &ifr) == -1)
    {
        SWSS_LOG_ERROR("Failed to get port %s flags", port.c_str());
        if (fd != -1)
        {
            close(fd);
        }
        return false;
    }

    SWSS_LOG_INFO("Get port %s flags %i", port.c_str(), ifr.ifr_flags);
    close(fd);
    return ifr.ifr_flags & IFF_UP;
}

bool TeamMgr::isPortEnslaved(const string &port)
{
    SWSS_LOG_ENTER();

    struct stat buf;
    string path = "/sys/class/net/" + port + "/master";

    return lstat(path.c_str(), &buf) == 0;
}

bool TeamMgr::isLagMemberInTeamd(const string &lag, const string &member)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    cmd << TEAMDCTL_CMD << " " << shellquote(lag) << " state dump";
    if (exec(cmd.str(), res) != 0)
    {
        SWSS_LOG_INFO("Failed to get teamd state for %s: %s", lag.c_str(), res.c_str());
        return false;
    }

    const string needle = "\"" + member + "\"";
    return res.find(needle) != string::npos;
}

bool TeamMgr::findPortMaster(string &master, const string &port)
{
    SWSS_LOG_ENTER();

    vector<string> keys;
    m_cfgLagMemberTable.getKeys(keys);

    for (auto key: keys)
    {
        auto tokens = tokenize(key, config_db_key_delimiter);
        auto lag = tokens[0];
        auto member = tokens[1];

        if (port == member)
        {
            master = lag;
            return true;
        }
    }

    return false;
}

// When a port gets removed and created again, notification is triggered
// when state dabatabase gets updated. In this situation, the port needs
// to be enslaved into the LAG again.
void TeamMgr::doPortUpdateTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple t = it->second;

        auto alias = kfvKey(t);
        auto op = kfvOp(t);

        if (op == SET_COMMAND)
        {
            SWSS_LOG_INFO("Received port %s state update", alias.c_str());

            string lag;
            if (findPortMaster(lag, alias))
            {
                if (isMACsecAttached(alias) && !isMACsecIngressSAOk(alias))
                {
                    if (isPortEnslaved(alias))
                    {
                        evaluateMacsecMemberGate(alias);
                        it = consumer.m_toSync.erase(it);
                        continue;
                    }
                    it++;
                    SWSS_LOG_INFO("MACsec is NOT ready on the port %s", alias.c_str());
                    continue;
                }

                task_process_status status = addLagMember(lag, alias);
                if (status == task_need_retry)
                {
                    it++;
                    continue;
                }
                if (status == task_ignore && isPortEnslaved(alias))
                {
                    evaluateMacsecMemberGate(alias);
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            SWSS_LOG_INFO("Received port %s state removal", alias.c_str());
        }

        it = consumer.m_toSync.erase(it);
    }
}

bool TeamMgr::setLagAdminStatus(const string &alias, const string &admin_status)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    // ip link set dev <port_channel_name> [up|down]
    cmd << IP_CMD << " link set dev " << shellquote(alias) << " " << shellquote(admin_status);
    if (exec(cmd.str(), res) != 0)
    {
        SWSS_LOG_INFO("Failed to set port channel %s admin status to %s: %s",
                alias.c_str(), admin_status.c_str(), res.c_str());
        return false;
    }

    SWSS_LOG_NOTICE("Set port channel %s admin status to %s",
            alias.c_str(), admin_status.c_str());

    return true;
}

bool TeamMgr::setLagMtu(const string &alias, const string &mtu)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    // ip link set dev <port_channel_name> mtu <mtu_value>
    cmd << IP_CMD << " link set dev " << shellquote(alias) << " mtu " << shellquote(mtu);
    if (exec(cmd.str(), res) != 0)
    {
        SWSS_LOG_INFO("Failed to set port channel %s mtu to %s: %s",
                alias.c_str(), mtu.c_str(), res.c_str());
        return false;
    }

    vector<FieldValueTuple> fvs;
    FieldValueTuple fv("mtu", mtu);
    fvs.push_back(fv);
    m_appLagTable.set(alias, fvs);

    vector<string> keys;
    m_cfgLagMemberTable.getKeys(keys);

    for (auto key : keys)
    {
        auto tokens = tokenize(key, config_db_key_delimiter);
        auto lag = tokens[0];
        auto member = tokens[1];

        if (alias == lag)
        {
            m_appPortTable.set(member, fvs);
        }
    }

    SWSS_LOG_NOTICE("Set port channel %s MTU to %s",
            alias.c_str(), mtu.c_str());

    return true;
}

bool TeamMgr::setLagTpid(const string &alias, const string &tpid)
{
    SWSS_LOG_ENTER();

    vector<FieldValueTuple> fvs;
    FieldValueTuple fv("tpid", tpid);
    fvs.push_back(fv);
    m_appLagTable.set(alias, fvs);

    SWSS_LOG_NOTICE("Set port channel %s TPID to %s", alias.c_str(), tpid.c_str());

    return true;
}

bool TeamMgr::setLagRunnerAttr(const string &alias, const string &item_path,
                               const string &value)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    // teamdctl <lag> state item set <path> <value>
    cmd << TEAMDCTL_CMD << " " << shellquote(alias)
        << " state item set " << shellquote(item_path) << " " << shellquote(value);

    if (exec(cmd.str(), res) != 0)
    {
        SWSS_LOG_ERROR("Failed to set %s=%s on port channel %s: %s",
                item_path.c_str(), value.c_str(), alias.c_str(), res.c_str());
        return false;
    }

    SWSS_LOG_NOTICE("Set %s=%s on port channel %s",
            item_path.c_str(), value.c_str(), alias.c_str());
    return true;
}

bool TeamMgr::setLagRunnerAttrs(const string &alias, const LagRunnerAttrs &attrs)
{
    SWSS_LOG_ENTER();

    // Update the cache after each option, so that a retry after a failure
    // only sends the options that were not applied yet.
    LagRunnerAttrs &cur = m_lagRunnerAttrs[alias];

    if (attrs.active != cur.active)
    {
        if (!setLagRunnerAttr(alias, "runner.active", attrs.active ? "true" : "false"))
        {
            return false;
        }
        cur.active = attrs.active;
    }

    if (attrs.min_links != cur.min_links)
    {
        // teamd defaults min_ports to 1 when unset (0) at create time.
        int min_ports = attrs.min_links != 0 ? attrs.min_links : 1;
        if (!setLagRunnerAttr(alias, "runner.min_ports", to_string(min_ports)))
        {
            return false;
        }
        cur.min_links = attrs.min_links;
    }

    if (attrs.fallback != cur.fallback)
    {
        if (!setLagRunnerAttr(alias, "runner.fallback", attrs.fallback ? "true" : "false"))
        {
            return false;
        }
    }

    /* Re-enabling fallback must (re)apply the timeout even when the cached value
     * already matches CONFIG, because teamd clears its timeout when fallback is
     * disabled and restores the default when it is enabled again. The cached
     * fallback value is only updated once the timeout is applied, so a retry
     * after a failure here sends the timeout again. */
    if (attrs.fallback && (!cur.fallback || attrs.fallback_timeout != cur.fallback_timeout))
    {
        if (!setLagRunnerAttr(alias, "runner.fallback_timeout",
                              to_string(attrs.fallback_timeout)))
        {
            return false;
        }
    }
    cur.fallback = attrs.fallback;
    cur.fallback_timeout = attrs.fallback_timeout;

    if (attrs.fast_rate != cur.fast_rate)
    {
        if (!setLagRunnerAttr(alias, "runner.fast_rate", attrs.fast_rate ? "true" : "false"))
        {
            return false;
        }
        cur.fast_rate = attrs.fast_rate;
    }

    return true;
}


bool TeamMgr::setLagLearnMode(const string &alias, const string &learn_mode)
{
    // Set the port MAC learn mode in application database
    vector<FieldValueTuple> fvs;
    FieldValueTuple fv("learn_mode", learn_mode);
    fvs.push_back(fv);
    m_appLagTable.set(alias, fvs);

    return true;
}

int TeamMgr::update_kernel(const string &alias, const string &system_mac)
{
    struct rtnl_link *link;
    struct rtnl_link *orig_link;
    int err = 0;
    struct nl_addr *nl_addr;
    MacAddress sys_mac;
    try
    {
        sys_mac = MacAddress(system_mac);
    }
    catch (const std::exception &e)
    {
        SWSS_LOG_ERROR("Invalid system_mac '%s' for %s: %s",
                       system_mac.c_str(), alias.c_str(), e.what());
        return -EINVAL;
    }
    struct nl_sock * sockk = nl_socket_alloc();
    uint32_t ifindex = if_nametoindex(alias.c_str());
    uint8_t *addr = const_cast<uint8_t *>(sys_mac.getMac());

    if (sockk == NULL) {
        SWSS_LOG_ERROR("Failed to allocate netlink socket.\n");
        return -1;
    }
    if (nl_connect(sockk, NETLINK_ROUTE) < 0) {
        SWSS_LOG_ERROR("Failed to connect to netlink.\n");
        nl_socket_free(sockk);
        return -1;
    }

    link = rtnl_link_alloc();
    if (!link) {
        SWSS_LOG_ERROR("Unable to create link");
        nl_close(sockk);
        nl_socket_free(sockk);
        return -ENOMEM;
    }
    SWSS_LOG_NOTICE("ifindex %d, mac %02x:%02x:%02x:%02x:%02x:%02x, err %d",
                ifindex, addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], err);
    void *mac = (void *)addr;
    nl_addr = nl_addr_build(AF_UNSPEC, mac, ETHER_ADDR_LEN);
    if (!nl_addr)
    {
        SWSS_LOG_ERROR("Error in update_kernel");
        err = -ENOMEM;
        rtnl_link_put(link);
        nl_close(sockk);
        nl_socket_free(sockk);
        return err;
    }

    rtnl_link_set_addr(link, nl_addr);
    nl_addr_put(nl_addr); // Release our reference; link now owns the addr

    if (rtnl_link_get_kernel(sockk, 0, alias.c_str(), &orig_link) < 0) {
        SWSS_LOG_ERROR("Failed to get link for interface %d.\n", ifindex);
        rtnl_link_put(link);
        nl_close(sockk);
        nl_socket_free(sockk);
        return -1;
    }
    /* The 4th arg of rtnl_link_change() is a netlink flags bitmask, not the
     * interface index. The target interface is already identified by
     * orig_link, so pass 0 here. */
    if (rtnl_link_change(sockk, orig_link, link, 0) < 0) {
        SWSS_LOG_ERROR("Failed to change the MAC address.\n");
        rtnl_link_put(orig_link);
        rtnl_link_put(link);
        nl_close(sockk);
        nl_socket_free(sockk);
        return -1;
    }

    SWSS_LOG_NOTICE("Successfully changed the MAC address of the interface %d.\n", ifindex);

    rtnl_link_put(orig_link);
    rtnl_link_put(link);
    nl_close(sockk);
    nl_socket_free(sockk);
    return err;
}

bool TeamMgr::setLagSysmac(const string &alias, string &sys_mac)
{
    if (sys_mac == "None") {
        sys_mac = m_mac.to_string();
    }

    vector<FieldValueTuple> fvs;
    FieldValueTuple fv("system_mac", sys_mac);
    fvs.push_back(fv);

    //update in kernel first
    int err = this->update_kernel(alias, sys_mac);
    if (err != 0)
    {
        SWSS_LOG_ERROR("Failed to update kernel for %s with system_mac %s, error %d",
                       alias.c_str(), sys_mac.c_str(), err);
        return false;
    }

    SWSS_LOG_NOTICE("Successfully updated kernel for %s with system_mac %s",
                    alias.c_str(), sys_mac.c_str());

    //Update in APP_DB only after successful kernel update
    m_appLagTable.set(alias, fvs);
    //Update in State_DB only after successful kernel update
    m_stateLagTable.set(alias, fvs);
    return true;
}

task_process_status TeamMgr::addLag(const string &alias, int min_links, bool fallback, bool fast_rate, int fallback_timeout, bool active)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    stringstream conf;

    const string dump_path = "/var/warmboot/teamd/";
    MacAddress mac_boot = m_mac;

    // set portchannel mac same with mac before warmStart, when warmStart and there
    // is a file written by teamd.
    ifstream aliasfile(dump_path + alias);
    if (WarmStart::isWarmStart() && aliasfile.is_open())
    {
        const int partner_system_id_offset = 40;
        string line;

        while (getline(aliasfile, line))
        {
            ifstream memberfile(dump_path + line, ios::binary);
            uint8_t mac_temp[ETHER_ADDR_LEN] = {0};
            uint8_t null_mac[ETHER_ADDR_LEN] = {0};

            if (!memberfile.is_open())
                continue;

            memberfile.seekg(partner_system_id_offset, std::ios::beg);
            memberfile.read(reinterpret_cast<char*>(mac_temp), ETHER_ADDR_LEN);

            /* During negotiation stage partner info of pdu is empty , skip it */
            if (memcmp(mac_temp, null_mac, ETHER_ADDR_LEN) == 0)
                continue;

            mac_boot = MacAddress(mac_temp);
            break;
        }
    }

    conf << "'{\"device\":\"" << alias << "\","
         << "\"hwaddr\":\"" << mac_boot.to_string() << "\","
         << "\"runner\":{"
         << "\"active\":" << (active ? "true" : "false") << ","
         << "\"name\":\"lacp\"";

    if (min_links != 0)
    {
        conf << ",\"min_ports\":" << min_links;
    }

    if (fallback)
    {
        conf << ",\"fallback\":true";

        if (fallback_timeout != 0)
        {
            conf << ",\"fallback_timeout\":" << fallback_timeout;
        }
    }

    if (fast_rate)
    {
        conf << ",\"fast_rate\":true";
    }

    conf << "}}'";

    SWSS_LOG_INFO("Port channel %s teamd configuration: %s",
            alias.c_str(), conf.str().c_str());

    string warmstart_flag = WarmStart::isWarmStart() ? " -w -o" : " -r";

    cmd << TEAMD_CMD
        << warmstart_flag
        << " -t " << alias
        << " -c " << conf.str()
        << " -L " << dump_path
        << " -g -d";

    if (exec(cmd.str(), res) != 0)
    {
        SWSS_LOG_INFO("Failed to start port channel %s with teamd, retry...",
                alias.c_str());
        return task_need_retry;
    }

    // teamd -d returns as soon as the daemon forks; wait until the netdev
    // exists so setLagAdminStatus/setLagMtu do not race with device creation.
    for (int attempt = 0; attempt < 100; attempt++)
    {
        stringstream show_cmd;
        string show_res;
        show_cmd << IP_CMD << " link show " << shellquote(alias);
        if (exec(show_cmd.str(), show_res) == 0)
        {
            SWSS_LOG_NOTICE("Start port channel %s with teamd", alias.c_str());
            return task_success;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    SWSS_LOG_INFO("Port channel %s teamd started but device not ready, retry...",
            alias.c_str());
    return task_need_retry;
}

bool TeamMgr::isTeamdRunning(const string &alias)
{
    SWSS_LOG_ENTER();

    pid_t pid;
    ifstream pidfile("/var/run/teamd/" + alias + ".pid");
    if (!pidfile.is_open())
    {
        return false;
    }

    pidfile >> pid;
    if (pid <= 0)
    {
        return false;
    }

    return kill(pid, 0) == 0;
}

bool TeamMgr::removeLag(const string &alias)
{
    SWSS_LOG_ENTER();

    pid_t pid = 0;
    bool have_pid = false;

    {
        ifstream pidfile("/var/run/teamd/" + alias + ".pid");
        if (pidfile.is_open())
        {
            pidfile >> pid;
            have_pid = (pid > 0);
            SWSS_LOG_INFO("Read port channel %s pid %d", alias.c_str(), pid);
        }
        else
        {
            /* No teamd left to hold a macsec_gate. Drop the bookkeeping. */
            SWSS_LOG_NOTICE("Port channel %s has no teamd pid; treating it as stopped", alias.c_str());
        }
    }

    if (have_pid)
    {
        if (kill(pid, SIGTERM))
        {
            /* ESRCH: the pid file outlived teamd. Same as a missing pid file.
             * Any other errno means the process is still there and still holds
             * macsec_gate, so the caller keeps the delete. */
            if (errno != ESRCH)
            {
                SWSS_LOG_ERROR("Failed to send SIGTERM to port channel %s pid %d: %s",
                        alias.c_str(), pid, strerror(errno));
                return false;
            }
            SWSS_LOG_NOTICE("Port channel %s pid %d is not running; treating it as stopped",
                    alias.c_str(), pid);
            have_pid = false;
        }

        if (have_pid)
        {
            // Wait for teamd to exit; escalate to SIGKILL on timeout so teammgrd
            // cannot block forever with STATE already cleared by RTM_DELLINK.
            const int max_wait_ms = 2000;
            int waited_ms = 0;
            while (kill(pid, 0) == 0)
            {
                if (waited_ms >= max_wait_ms)
                {
                    SWSS_LOG_WARN("Port channel %s pid %d did not exit after SIGTERM, sending SIGKILL",
                            alias.c_str(), pid);
                    kill(pid, SIGKILL);
                    waited_ms = 0;
                    while (kill(pid, 0) == 0 && waited_ms < max_wait_ms)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        waited_ms += 10;
                    }
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                waited_ms += 10;
            }
        }
    }

    forgetMacsecLagGates(alias);

    const string pid_path = "/var/run/teamd/" + alias + ".pid";
    if (unlink(pid_path.c_str()) && errno != ENOENT)
    {
        SWSS_LOG_WARN("Failed to remove pid file %s: %s",
                pid_path.c_str(), strerror(errno));
    }

    // Detach any members still enslaved to this LAG before deleting the device.
    vector<string> keys;
    m_cfgLagMemberTable.getKeys(keys);
    for (const auto &key : keys)
    {
        auto tokens = tokenize(key, config_db_key_delimiter);
        if (tokens.size() < 2 || tokens[0] != alias)
        {
            continue;
        }
        stringstream detach_cmd;
        string detach_res;
        detach_cmd << IP_CMD << " link set dev " << shellquote(tokens[1]) << " nomaster";
        exec(detach_cmd.str(), detach_res);
    }

    // Ensure leftover team netdev cannot block the next "teamd -r".
    stringstream cmd;
    string res;
    cmd << IP_CMD << " link delete " << shellquote(alias);
    exec(cmd.str(), res);

    SWSS_LOG_NOTICE("Stop port channel %s", alias.c_str());

    return true;
}

// Port-channel names are in the pattern of "PortChannel####"
//
// The LACP key could be generated in 3 ways based on the value in config DB:
//      1. "auto" - LACP key is extracted from the port-channel name and is set to be the number at the end of the port-channel name
//                  We are adding 1 at the beginning to avoid LACP key collisions between similar LACP keys e.g. PortChannel10 and PortChannel010.
//      2. n -      LACP key will be n.
//      3. "" -     LACP key will be 0 - exists for backward compatibility.
void TeamMgr::resyncLagMembers(const string &alias)
{
    SWSS_LOG_ENTER();

    vector<string> keys;
    m_cfgLagMemberTable.getKeys(keys);

    for (const auto &key : keys)
    {
        auto tokens = tokenize(key, config_db_key_delimiter);
        if (tokens.size() < 2 || tokens[0] != alias)
        {
            continue;
        }

        const string &member = tokens[1];
        for (int attempt = 0; attempt < 100; attempt++)
        {
            task_process_status rc = addLagMember(alias, member);
            if (rc != task_need_retry)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

uint16_t TeamMgr::generateLacpKey(const string& lag)
{
    vector <FieldValueTuple> fvs;
    m_cfgLagTable.get(lag, fvs);

    auto it = find_if(fvs.begin(), fvs.end(), [](const FieldValueTuple& fv)
    {
        return fv.first == "lacp_key";
    });
    string lacp_key;
    if (it != fvs.end())
    {
        lacp_key = it->second;
        if (!lacp_key.empty())
        {
            try
            {
                if (lacp_key == "auto")
                {
                    return static_cast<uint16_t>(std::stoul("1" + lag.substr(lag.find_first_of("0123456789"))));
                }
                else
                {
                    return static_cast<uint16_t>(std::stoul(lacp_key));
                }
            }
            catch (const std::exception& e)
            {
                SWSS_LOG_THROW("Failed to parse LACP key %s for port channel %s", lacp_key.c_str(), lag.c_str());
            }
        }
        else
        {
            return 0;
        }
    }
    return 0;
}

// Once a port is enslaved into a port channel, the port's MTU will
// be inherited from the master's MTU while the port's admin status
// will still be controlled separately.
task_process_status TeamMgr::addLagMember(const string &lag, const string &member)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    // If port was already deleted, ignore this operation
    cmd << IP_CMD << " link show " << shellquote(member);
    if (exec(cmd.str(), res) != 0)
    {
	SWSS_LOG_WARN("Unable to find port %s", member.c_str());
	return task_ignore;
    }

    // If port is already enslaved and teamd knows about it, ignore this operation
    // TODO: check the current master if it is the same as to be configured
    if (isPortEnslaved(member) && isLagMemberInTeamd(lag, member))
    {
        return task_ignore;
    }

    if (isPortEnslaved(member))
    {
        SWSS_LOG_NOTICE("Port %s is kernel-enslaved to %s but missing from teamd, detaching before re-add",
                member.c_str(), lag.c_str());
        stringstream detach_cmd;
        string detach_res;
        detach_cmd << IP_CMD << " link set dev " << shellquote(member) << " nomaster";
        if (exec(detach_cmd.str(), detach_res) != 0)
        {
            SWSS_LOG_INFO("Failed to detach %s from master, retry... (%s)",
                    member.c_str(), detach_res.c_str());
            return task_need_retry;
        }
    }

    uint16_t keyId = generateLacpKey(lag);
    cmd.str("");
    cmd.clear();

    // Set admin down LAG member (required by teamd) and enslave it
    // ip link set dev <member> down;
    // teamdctl <port_channel_name> port config update <member> { "lacp_key": <lacp_key>, "link_watch": { "name": "ethtool" } };
    // teamdctl <port_channel_name> port add <member>;
    cmd << IP_CMD << " link set dev " << shellquote(member) << " down; ";
    cmd << TEAMDCTL_CMD << " " << shellquote(lag) << " port config update " << shellquote(member)
        << " '{\"lacp_key\":"
        << keyId
        << ",\"link_watch\": {\"name\": \"ethtool\"} }'; ";
    cmd << TEAMDCTL_CMD << " " << shellquote(lag) << " port add " << shellquote(member);

    if (exec(cmd.str(), res) != 0)
    {
        // teamdctl port add command will fail when the member port is not
        // set to admin status down; it is possible that some other processes
        // or users (e.g. portmgrd) are executing the command to bring up the
        // member port while adding this port into the port channel. This piece
        // of code will check if the port is set to admin status up. If yes,
        // it will retry to add the port into the port channel.
        const bool lag_not_ready = (res.find("does not exist") != string::npos);
        if (lag_not_ready || checkPortIffUp(member))
        {
            SWSS_LOG_INFO("Failed to add %s to port channel %s, retry... (%s)",
                    member.c_str(), lag.c_str(), res.c_str());
            return task_need_retry;
        }
        else
        {
            SWSS_LOG_ERROR("Failed to add %s to port channel %s: %s",
                    member.c_str(), lag.c_str(), res.c_str());
            return task_failed;
        }
    }

    vector<FieldValueTuple> fvs;
    m_cfgPortTable.get(member, fvs);

    // Get the member admin status
    auto it = find_if(fvs.begin(), fvs.end(), [](const FieldValueTuple &fv) {
            return fv.first == "admin_status";
            });

    string admin_status = DEFAULT_ADMIN_STATUS_STR;
    if (it != fvs.end())
    {
        admin_status = it->second;
    }

    // Get the LAG MTU (by default 9100)
    // Member port will inherit master's MTU attribute
    m_cfgLagTable.get(lag, fvs);
    it = find_if(fvs.begin(), fvs.end(), [](const FieldValueTuple &fv) {
            return fv.first == "mtu";
            });

    string mtu = DEFAULT_MTU_STR;
    if (it != fvs.end())
    {
        mtu = it->second;
    }

    // ip link set dev <member> [up|down]
    cmd.str(string());
    cmd << IP_CMD << " link set dev " << shellquote(member) << " " << shellquote(admin_status);
    EXEC_WITH_ERROR_THROW(cmd.str(), res);

    fvs.clear();
    FieldValueTuple fv("mtu", mtu);
    fvs.push_back(fv);
    m_appPortTable.set(member, fvs);

    SWSS_LOG_NOTICE("Add %s to port channel %s", member.c_str(), lag.c_str());

    /* This process just created the teamd port. It starts fail-open, so
     * record that instead of treating a later missing entry as unknown. */
    m_macsecGatePushed[lag][member] = true;
    resetMacsecGatePushAttempts(lag, member);

    return task_success;
}

// Once a port is removed from from the master, both the admin status and the
// MTU will be re-set to its original value.
bool TeamMgr::removeLagMember(const string &lag, const string &member)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    // teamdctl <port_channel_name> port remove <member>
    cmd << TEAMDCTL_CMD << " " << shellquote(lag) << " port remove " << shellquote(member);
    if (exec(cmd.str(), res) != 0)
    {
        /* A failed remove is a real failure only while teamd is still
         * running and the member is still enslaved. Retry the delete up to
         * the budget, then drop it: teamd is rejecting the remove and
         * retrying on every pass would not stop. The gate maps stay,
         * because the member is still in teamd, and admin status / MTU are
         * left alone while it is still a member.
         *
         * Otherwise the member is already out of teamd (the remove succeeded
         * on an earlier pass and the admin/MTU restore threw, or teamd is
         * gone). Carry on and restore the port settings. */
        if (m_lagList.find(lag) != m_lagList.end() && isPortEnslaved(member))
        {
            int attempts = ++m_macsecMemberRemoveAttempts[lag][member];
            if (attempts < MACSEC_MEMBER_REMOVE_MAX_ATTEMPTS)
            {
                SWSS_LOG_WARN("Failed to remove %s from port channel %s (%d/%d): %s",
                              member.c_str(), lag.c_str(), attempts,
                              MACSEC_MEMBER_REMOVE_MAX_ATTEMPTS, res.c_str());
                return false;
            }

            resetMacsecMemberRemoveAttempts(lag, member);
            SWSS_LOG_ERROR("Stopped retrying removal of %s from port channel %s after %d failures; member is still in teamd: %s",
                           member.c_str(), lag.c_str(), attempts, res.c_str());
            return true;
        }
        SWSS_LOG_NOTICE("%s already removed from port channel %s, restoring port settings",
                        member.c_str(), lag.c_str());
    }

    // The port has left the team and its macsec_gate went with it.
    forgetMacsecMemberGate(lag, member);

    cmd.str("");
    cmd.clear();

    vector<FieldValueTuple> fvs;
    m_cfgPortTable.get(member, fvs);

    // Re-configure port MTU and admin status (by default 9100 and up)
    string admin_status = DEFAULT_ADMIN_STATUS_STR;
    string mtu = DEFAULT_MTU_STR;
    for (auto i : fvs)
    {
        if (fvField(i) == "admin_status")
        {
            admin_status = fvValue(i);
        }
        else if (fvField(i) == "mtu")
        {
            mtu = fvValue(i);
        }
    }

    // ip link set dev <port_name> [up|down];
    // ip link set dev <port_name> mtu
    cmd << IP_CMD << " link set dev " << shellquote(member) << " " << shellquote(admin_status) << "; ";
    cmd << IP_CMD << " link set dev " << shellquote(member) << " mtu " << shellquote(mtu);

    EXEC_WITH_ERROR_THROW(cmd.str(), res);
    fvs.clear();
    FieldValueTuple fv("admin_status", admin_status);
    fvs.push_back(fv);
    fv = FieldValueTuple("mtu", mtu);
    fvs.push_back(fv);
    m_appPortTable.set(member, fvs);

    SWSS_LOG_NOTICE("Remove %s from port channel %s", member.c_str(), lag.c_str());

    return true;
}

// Push a member's MACsec gate into the running teamd through its writable
// ports.<member>.runner.macsec_gate state item. No teamd restart, no netdev
// change, no link flap: teamd itself clears or sets the member's kernel enabled
// bit and stops or resumes advertising IN_SYNC to the partner.
bool TeamMgr::setLagMemberMacsecGate(const string &lag, const string &member, bool gate)
{
    SWSS_LOG_ENTER();

    stringstream cmd;
    string res;

    // teamdctl <port_channel_name> state item set ports.<member>.runner.macsec_gate [true|false]
    cmd << TEAMDCTL_CMD << " " << shellquote(lag) << " state item set "
        << shellquote("ports." + member + ".runner.macsec_gate") << " "
        << (gate ? "true" : "false");

    if (exec(cmd.str(), res) != 0)
    {
        SWSS_LOG_WARN("Failed to set macsec_gate=%s on %s member %s: %s",
                      gate ? "true" : "false", lag.c_str(), member.c_str(), res.c_str());
        return false;
    }

    SWSS_LOG_NOTICE("MACsec: member %s %s the %s distributor (macsec_gate %s)",
                    member.c_str(), gate ? "returned to" : "pulled from",
                    lag.c_str(), gate ? "true" : "false");
    return true;
}

// Record the desired gate, then push it when it differs from what teamd last
// accepted. A missing pushed entry is unknown: teamd may have survived a warm
// restart with the gate closed, so already-enslaved members get one write.
// Fail-open is recorded only in addLagMember(), after this process creates
// the port. A failed push is retried from the one-second sweep until
// MACSEC_GATE_MAX_PUSH_ATTEMPTS; a new evaluate resets that budget.
void TeamMgr::applyMacsecMemberGate(const string &lag, const string &member, bool gate)
{
    m_macsecMemberGate[lag][member] = gate;

    if (m_lagList.find(lag) == m_lagList.end())
    {
        return;
    }

    auto lagIt = m_macsecGatePushed.find(lag);
    if (lagIt != m_macsecGatePushed.end())
    {
        auto memIt = lagIt->second.find(member);
        if (memIt != lagIt->second.end() && memIt->second == gate)
        {
            resetMacsecGatePushAttempts(lag, member);
            return;
        }
    }

    int attempts = 0;
    auto failLag = m_macsecGatePushAttempts.find(lag);
    if (failLag != m_macsecGatePushAttempts.end())
    {
        auto failMem = failLag->second.find(member);
        if (failMem != failLag->second.end())
        {
            attempts = failMem->second;
        }
    }
    if (attempts >= MACSEC_GATE_MAX_PUSH_ATTEMPTS)
    {
        return;
    }

    if (!setLagMemberMacsecGate(lag, member, gate))
    {
        attempts++;
        m_macsecGatePushAttempts[lag][member] = attempts;
        if (attempts == MACSEC_GATE_MAX_PUSH_ATTEMPTS)
        {
            SWSS_LOG_ERROR("MACsec: stopped retrying macsec_gate=%s on %s member %s after %d failed pushes",
                           gate ? "true" : "false", lag.c_str(), member.c_str(), attempts);
        }
        return;
    }

    m_macsecGatePushed[lag][member] = gate;
    resetMacsecGatePushAttempts(lag, member);
}

/* Recompute one port's MACsec gate from CONFIG_DB and STATE_DB and push it.
 * Closed iff MACsec is attached to the port and it has no ingress SA: MKA never
 * came up, or it timed out and macsecorch tore the SAs down. Open otherwise,
 * including once the MACsec profile has been removed from the port, so a
 * member never stays pulled after MACsec is unconfigured. */
void TeamMgr::evaluateMacsecMemberGate(const string &port)
{
    SWSS_LOG_ENTER();

    string lag;
    if (!findPortMaster(lag, port) || m_lagList.find(lag) == m_lagList.end() ||
        !isPortEnslaved(port))
    {
        /* Not an enslaved member of a running PortChannel: nothing to gate.
         * A member added later starts fail-open in teamd and, with MACsec
         * attached, is only added once it has an ingress SA. Drop any stale
         * bookkeeping so that add starts from a clean slate. */
        forgetMacsecPortGates(port);
        return;
    }

    /* No MACsec, and this process has never written a gate. teamd's default
     * is open, including a member that survived warm start, so the write
     * would only be an extra teamdctl (and five failures on a teamd without
     * macsec_gate). A member we previously closed still has a pushed entry,
     * and removing its profile falls through to open the gate. */
    const bool attached = isMACsecAttached(port);
    if (!attached)
    {
        auto pushedLag = m_macsecGatePushed.find(lag);
        if (pushedLag == m_macsecGatePushed.end() ||
            pushedLag->second.find(port) == pushedLag->second.end())
        {
            return;
        }
    }

    /* A real evaluation is new information. The sweep calls apply directly
     * and must not clear this, or a teamd without macsec_gate never stops. */
    resetMacsecGatePushAttempts(lag, port);

    const bool gate = !attached || hasMACsecIngressSA(port);
    if (!gate)
    {
        SWSS_LOG_INFO("MACsec: %s member %s has MACsec attached but no ingress SA, closing macsec_gate",
                      lag.c_str(), port.c_str());
    }
    applyMacsecMemberGate(lag, port, gate);
}

// Drop the bookkeeping for a member that left the team, without touching teamd.
void TeamMgr::forgetMacsecMemberGate(const string &lag, const string &member)
{
    auto eraseMember = [&](map<string, map<string, bool>> &cache) {
        auto lagIt = cache.find(lag);
        if (lagIt == cache.end())
        {
            return;
        }
        lagIt->second.erase(member);
        if (lagIt->second.empty())
        {
            cache.erase(lagIt);
        }
    };
    eraseMember(m_macsecMemberGate);
    eraseMember(m_macsecGatePushed);
    resetMacsecGatePushAttempts(lag, member);
    resetMacsecMemberRemoveAttempts(lag, member);
}

void TeamMgr::forgetMacsecLagGates(const string &lag)
{
    m_macsecMemberGate.erase(lag);
    m_macsecGatePushed.erase(lag);
    m_macsecGatePushAttempts.erase(lag);
    m_macsecMemberRemoveAttempts.erase(lag);
}

void TeamMgr::resetMacsecMemberRemoveAttempts(const string &lag, const string &member)
{
    auto lagIt = m_macsecMemberRemoveAttempts.find(lag);
    if (lagIt == m_macsecMemberRemoveAttempts.end())
    {
        return;
    }
    lagIt->second.erase(member);
    if (lagIt->second.empty())
    {
        m_macsecMemberRemoveAttempts.erase(lagIt);
    }
}

void TeamMgr::resetMacsecGatePushAttempts(const string &lag, const string &member)
{
    auto lagIt = m_macsecGatePushAttempts.find(lag);
    if (lagIt == m_macsecGatePushAttempts.end())
    {
        return;
    }
    lagIt->second.erase(member);
    if (lagIt->second.empty())
    {
        m_macsecGatePushAttempts.erase(lagIt);
    }
}

void TeamMgr::forgetMacsecPortGates(const string &port)
{
    auto erasePort = [&](map<string, map<string, bool>> &cache) {
        for (auto it = cache.begin(); it != cache.end();)
        {
            it->second.erase(port);
            it = it->second.empty() ? cache.erase(it) : std::next(it);
        }
    };
    erasePort(m_macsecMemberGate);
    erasePort(m_macsecGatePushed);
    for (auto it = m_macsecGatePushAttempts.begin(); it != m_macsecGatePushAttempts.end();)
    {
        it->second.erase(port);
        it = it->second.empty() ? m_macsecGatePushAttempts.erase(it) : std::next(it);
    }
    for (auto it = m_macsecMemberRemoveAttempts.begin(); it != m_macsecMemberRemoveAttempts.end();)
    {
        it->second.erase(port);
        it = it->second.empty() ? m_macsecMemberRemoveAttempts.erase(it) : std::next(it);
    }
}

void TeamMgr::evaluateMacsecMembersOfLag(const string &lag)
{
    SWSS_LOG_ENTER();

    vector<string> keys;
    m_cfgLagMemberTable.getKeys(keys);
    for (const auto &key : keys)
    {
        auto tokens = tokenize(key, config_db_key_delimiter);
        if (tokens.size() >= 2 && tokens[0] == lag)
        {
            evaluateMacsecMemberGate(tokens[1]);
        }
    }
}

void TeamMgr::retryMacsecMemberGates()
{
    vector<pair<string, string>> outstanding;
    for (const auto &lagIt : m_macsecMemberGate)
    {
        for (const auto &memIt : lagIt.second)
        {
            outstanding.emplace_back(lagIt.first, memIt.first);
        }
    }
    for (const auto &entry : outstanding)
    {
        applyMacsecMemberGate(entry.first, entry.second,
                              m_macsecMemberGate[entry.first][entry.second]);
    }
}

/* STATE_DB MACSEC_INGRESS_SA_TABLE consumer. macsecorch writes one row per
 * ingress SA (key <port>|<sci>|<an>) when it creates the SA and deletes it when
 * the SA goes, including through the SC and port teardown cascades, so the
 * table is the live picture of whether the port can decrypt what the partner
 * sends. Any SET or DEL for a port re-evaluates that port's gate from the table
 * as it stands now; the row that changed is not itself the answer. */
void TeamMgr::doMacsecIngressSaTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    // Many SA rows per port: evaluate each port once per batch.
    set<string> ports;
    for (const auto &entry : consumer.m_toSync)
    {
        const string &key = kfvKey(entry.second);
        auto tokens = tokenize(key, state_db_key_delimiter);
        if (tokens.empty() || tokens[0].empty())
        {
            SWSS_LOG_ERROR("Ignoring malformed MACSEC_INGRESS_SA key '%s'", key.c_str());
            continue;
        }
        ports.insert(tokens[0]);
    }
    consumer.m_toSync.clear();

    for (const auto &port : ports)
    {
        evaluateMacsecMemberGate(port);
    }
}

/* STATE_DB MACSEC_PORT_TABLE consumer (key <port>). SET: MACsec was just
 * enabled on the port; the hardware drops cleartext until SAs exist, so an
 * already-enslaved member is pulled until its first SA lands. DEL: MACsec was
 * unconfigured; the SA deletes that preceded it may have closed the gate, and
 * with no SA ever coming back only this event can release it. */
void TeamMgr::doMacsecPortTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    set<string> ports;
    for (const auto &entry : consumer.m_toSync)
    {
        const string &port = kfvKey(entry.second);
        if (!port.empty())
        {
            ports.insert(port);
        }
    }
    consumer.m_toSync.clear();

    for (const auto &port : ports)
    {
        evaluateMacsecMemberGate(port);
    }
}
