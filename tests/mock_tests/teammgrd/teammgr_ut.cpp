#include "gtest/gtest.h"
#include "../mock_table.h"
#include "teammgr.h"
#include "subscriberstatetable.h"
#include <dlfcn.h>
#include <memory>
#include <set>
#include <cerrno>
#include <sys/stat.h>
#include <map>
#include <net/if.h>
#include <netlink/addr.h>
#include <netlink/netlink.h>
#include <netlink/route/link.h>
#include <netlink/socket.h>
#include <set>
#include <unistd.h>

extern int (*callback)(const std::string &cmd, std::string &stdout);
extern std::vector<std::string> mockCallArgs;
static std::vector< std::pair<pid_t, int> > mockKillCommands;
// Force the teamdctl macsec_gate push to fail, to exercise the retry path in
// applyMacsecMemberGate.
static bool failMacsecGatePush = false;
static bool failPortRemove = false;
static bool failTeamdSigterm = false;
// errno returned with a failed SIGTERM. 0 means EPERM, the "still running" case.
static int teamdSigtermErrno = 0;
// Ports isPortEnslaved() should report as enslaved (see the lstat override).
static std::set<std::string> mockEnslavedPorts;
/* In-memory pid file contents. Each fopen gets a fresh tmpfile copy so
 * ifstream fclose cannot invalidate later opens (unlike a cached FILE*). */
static std::map<std::string, std::string> pidFileContents;
static std::set<std::string> missingPidFiles;
static std::set<pid_t> mockAlivePids;
static std::set<std::string> mockMissingLinks;

static void writeMockPidFile(const std::string &alias, pid_t pid)
{
    const std::string path = "/var/run/teamd/" + alias + ".pid";
    missingPidFiles.erase(path);
    pidFileContents[path] = std::to_string(pid);
    mockAlivePids.insert(pid);
}

static void markMockPidMissing(const std::string &alias)
{
    const std::string path = "/var/run/teamd/" + alias + ".pid";
    pidFileContents.erase(path);
    missingPidFiles.insert(path);
}

static int (*callback_kill)(pid_t pid, int sig) = NULL;
static std::pair<bool, FILE*> (*callback_fopen)(const char *pathname, const char *mode) = NULL;
static bool mock_nl_socket_alloc_fail = false;
static int mock_nl_connect_result = 0;
static bool mock_rtnl_link_alloc_fail = false;
static bool mock_nl_addr_build_fail = false;
static int mock_rtnl_link_get_kernel_result = 0;
static int mock_rtnl_link_change_result = 0;
static std::string mock_if_nametoindex_name;
static std::vector<std::string> mock_kernel_mac_updates;
static bool mock_teamdctl_state_set_fail = false;
static bool mock_teamd_start_fail = false;
static std::string mock_teamdctl_fail_item;

extern "C" {

struct nl_sock *__wrap_nl_socket_alloc(void)
{
    if (mock_nl_socket_alloc_fail)
    {
        return nullptr;
    }
    static char fake_sock_mem[256];
    return reinterpret_cast<struct nl_sock *>(fake_sock_mem);
}

void __wrap_nl_socket_free(struct nl_sock *)
{
}

int __wrap_nl_connect(struct nl_sock *, int)
{
    return mock_nl_connect_result;
}

void __wrap_nl_close(struct nl_sock *)
{
}

unsigned int __wrap_if_nametoindex(const char *ifname)
{
    mock_if_nametoindex_name = ifname;
    return 17;
}

struct rtnl_link *__wrap_rtnl_link_alloc(void)
{
    if (mock_rtnl_link_alloc_fail)
    {
        return nullptr;
    }
    static char fake_link_mem[256];
    return reinterpret_cast<struct rtnl_link *>(fake_link_mem);
}

void __wrap_rtnl_link_put(struct rtnl_link *)
{
}

struct nl_addr *__wrap_nl_addr_build(int, const void *buf, size_t size)
{
    const auto *mac = reinterpret_cast<const uint8_t *>(buf);
    char text[18];
    snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    mock_kernel_mac_updates.emplace_back(text);

    if (mock_nl_addr_build_fail)
    {
        return nullptr;
    }

    static char fake_addr_mem[256];
    return reinterpret_cast<struct nl_addr *>(fake_addr_mem);
}

void __wrap_nl_addr_put(struct nl_addr *)
{
}

void __wrap_rtnl_link_set_addr(struct rtnl_link *, struct nl_addr *)
{
}

int __wrap_rtnl_link_get_kernel(struct nl_sock *, int, const char *, struct rtnl_link **result)
{
    static char fake_orig_link_mem[256];
    *result = reinterpret_cast<struct rtnl_link *>(fake_orig_link_mem);
    return mock_rtnl_link_get_kernel_result;
}

int __wrap_rtnl_link_change(struct nl_sock *, struct rtnl_link *, struct rtnl_link *, int flags)
{
    EXPECT_EQ(flags, 0);
    return mock_rtnl_link_change_result;
}

}

extern "C" {
// Interposes libc's lstat for the whole test binary (same technique as the
// kill/fopen overrides below). isPortEnslaved() probes
// /sys/class/net/<member>/master; there is no sysfs in the mock, so answer
// from mockEnslavedPorts: present => enslaved (0), absent => not enslaved
// (-1). Any other path falls through to the real lstat.
int lstat(const char *pathname, struct stat *statbuf)
{
    const std::string p(pathname);
    static const std::string prefix = "/sys/class/net/";
    static const std::string suffix = "/master";
    if (p.size() > prefix.size() + suffix.size() &&
        p.compare(0, prefix.size(), prefix) == 0 &&
        p.compare(p.size() - suffix.size(), suffix.size(), suffix) == 0)
    {
        std::string member = p.substr(prefix.size(),
                                      p.size() - prefix.size() - suffix.size());
        if (mockEnslavedPorts.count(member))
        {
            return 0;
        }
        errno = ENOENT;
        return -1;
    }
    int (*realfunc)(const char *, struct stat *) =
        (int (*)(const char *, struct stat *))(dlsym(RTLD_NEXT, "lstat"));
    return realfunc(pathname, statbuf);
}
} // extern "C"

static int cb_kill(pid_t pid, int sig)
{
    mockKillCommands.push_back(std::make_pair(pid, sig));
    if (failTeamdSigterm && sig == SIGTERM)
    {
        errno = teamdSigtermErrno != 0 ? teamdSigtermErrno : EPERM;
        return -1;
    }
    if (!sig)
    {
        if (mockAlivePids.find(pid) != mockAlivePids.end())
        {
            return 0;
        }
        errno = ESRCH;
        return -1;
    }
    if (sig == SIGTERM || sig == SIGKILL)
    {
        mockAlivePids.erase(pid);
    }
    return 0;
}

int kill(pid_t pid, int sig)
{
    if (callback_kill)
    {
        return callback_kill(pid, sig);
    }
    int (*realfunc)(pid_t, int) =
        (int(*)(pid_t, int))(dlsym (RTLD_NEXT, "kill"));
    return realfunc(pid, sig);
}

static std::pair<bool, FILE*> cb_fopen(const char *pathname, const char *mode)
{
    if (missingPidFiles.find(pathname) != missingPidFiles.end())
    {
        errno = ENOENT;
        return std::make_pair(true, (FILE*)NULL);
    }
    auto it = pidFileContents.find(pathname);
    if (it != pidFileContents.end())
    {
        FILE *pidFile = std::tmpfile();
        if (!pidFile)
        {
            errno = ENOENT;
            return std::make_pair(true, (FILE*)NULL);
        }
        std::fputs(it->second.c_str(), pidFile);
        std::rewind(pidFile);
        return std::make_pair(true, pidFile);
    }
    return std::make_pair(false, (FILE*)NULL);
}

int unlink(const char *pathname)
{
    if (missingPidFiles.find(pathname) != missingPidFiles.end() ||
        pidFileContents.find(pathname) != pidFileContents.end())
    {
        pidFileContents.erase(pathname);
        return 0;
    }
    int (*realfunc)(const char *) =
        (int (*)(const char *))(dlsym(RTLD_NEXT, "unlink"));
    return realfunc(pathname);
}

// On 32-bit architectures, if 64-bit file offsets/support for large files is
// enabled, then fopen is a macro that maps to fopen64. Don't redefine fopen
// in that case.
#if not(defined _FILE_OFFSET_BITS && _FILE_OFFSET_BITS == 64)
FILE* fopen(const char *pathname, const char *mode)
{
    if (callback_fopen)
    {
        std::pair<bool, FILE*> callback_fd = callback_fopen(pathname, mode);
        if (callback_fd.first)
        {
            return callback_fd.second;
        }
    }
    FILE* (*realfunc)(const char *, const char *) =
        (FILE*  (*)(const char *, const char *))(dlsym (RTLD_NEXT, "fopen"));
    return realfunc(pathname, mode);
}
#endif

FILE* fopen64(const char *pathname, const char *mode)
{
    if (callback_fopen)
    {
        std::pair<bool, FILE*> callback_fd = callback_fopen(pathname, mode);
        if (callback_fd.first)
        {
            return callback_fd.second;
        }
    }
    FILE* (*realfunc)(const char *, const char *) =
        (FILE*  (*)(const char *, const char *))(dlsym (RTLD_NEXT, "fopen64"));
    return realfunc(pathname, mode);
}

int cb(const std::string &cmd, std::string &stdout)
{
    mockCallArgs.push_back(cmd);
    if (failMacsecGatePush && cmd.find("runner.macsec_gate") != std::string::npos)
    {
        return 1;
    }
    if (failPortRemove && cmd.find("port remove") != std::string::npos)
    {
        return 1;
    }
    if (mock_teamdctl_state_set_fail && cmd.find(" state item set ") != std::string::npos)
    {
        return 1;
    }
    if (!mock_teamdctl_fail_item.empty() &&
        cmd.find(" state item set ") != std::string::npos &&
        cmd.find(mock_teamdctl_fail_item) != std::string::npos)
    {
        return 1;
    }
    if (mock_teamd_start_fail && cmd.find("/usr/bin/teamd -r -t ") != std::string::npos)
    {
        return 1;
    }
    if (cmd.find("state item set") != std::string::npos &&
        cmd.find("PortChannel705") != std::string::npos)
    {
        return 1;
    }
    for (const auto &link : mockMissingLinks)
    {
        if (cmd.find(link) != std::string::npos &&
            (cmd.find("link show") != std::string::npos ||
             cmd.find("state item set") != std::string::npos))
        {
            return 1;
        }
    }
    if (cmd.find("/usr/bin/teamd -r -t PortChannel808") != std::string::npos)
    {
        mockMissingLinks.erase("PortChannel808");
        writeMockPidFile("PortChannel808", 7781);
        return 0;
    }
    if (cmd.find("/usr/bin/teamd -r -t PortChannel382") != std::string::npos)
    {
        writeMockPidFile("PortChannel382", 1234);
        return 1;
    }
    else if (cmd.find("/usr/bin/teamd -r -t PortChannel812") != std::string::npos)
    {
        markMockPidMissing("PortChannel812");
        return 1;
    }
    else if (cmd.find("/usr/bin/teamd -r -t PortChannel495") != std::string::npos)
    {
        writeMockPidFile("PortChannel495", 5678);
        return 0;
    }
    else if (cmd.find("/usr/bin/teamd -r -t PortChannel198") != std::string::npos)
    {
        markMockPidMissing("PortChannel198");
    }
    else if (cmd.find("/usr/bin/teamd -r -t PortChannel704") != std::string::npos ||
             cmd.find("/usr/bin/teamd -r -t PortChannel705") != std::string::npos ||
             cmd.find("/usr/bin/teamd -r -t PortChannel806") != std::string::npos ||
             cmd.find("/usr/bin/teamd -r -t PortChannel807") != std::string::npos)
    {
        std::string alias = "PortChannel704";
        pid_t pid = 7777;
        if (cmd.find("PortChannel705") != std::string::npos)
        {
            alias = "PortChannel705";
            pid = 7778;
        }
        else if (cmd.find("PortChannel806") != std::string::npos)
        {
            alias = "PortChannel806";
            pid = 7779;
        }
        else if (cmd.find("PortChannel807") != std::string::npos)
        {
            alias = "PortChannel807";
            pid = 7780;
        }
        writeMockPidFile(alias, pid);
        return 0;
    }
    else
    {
        for (int i = 600; i < 620; i++)
        {
            if (cmd.find(std::string("/usr/bin/teamd -r -t PortChannel") + std::to_string(i)) != std::string::npos)
            {
                markMockPidMissing(std::string("PortChannel") + std::to_string(i));
            }
        }
    }
    return 0;
}

namespace swss
{
std::vector<std::string> DBConnector::keys(const std::string &pattern)
{
    return testing_db::matchingRedisKeys(getDbId(), pattern);
}
}

namespace teammgr_ut
{
    struct TeamMgrTest : public ::testing::Test
    {
        std::shared_ptr<swss::DBConnector> m_config_db;
        std::shared_ptr<swss::DBConnector> m_app_db;
        std::shared_ptr<swss::DBConnector> m_state_db;
        std::vector<TableConnector> cfg_lag_tables;

        virtual void SetUp() override
        {
            testing_db::reset();
            m_config_db = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
            m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);

            swss::Table metadata_table = swss::Table(m_config_db.get(), CFG_DEVICE_METADATA_TABLE_NAME);
            std::vector<swss::FieldValueTuple> vec;
            vec.emplace_back("mac", "01:23:45:67:89:ab");
            metadata_table.set("localhost", vec);

            TableConnector conf_lag_table(m_config_db.get(), CFG_LAG_TABLE_NAME);
            TableConnector conf_lag_member_table(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
            TableConnector state_port_table(m_state_db.get(), STATE_PORT_TABLE_NAME);

            std::vector<TableConnector> tables = {
                conf_lag_table,
                conf_lag_member_table,
                state_port_table
            };

            cfg_lag_tables = tables;
            mockCallArgs.clear();
            mockKillCommands.clear();
            mockAlivePids.clear();
            mockMissingLinks.clear();
            missingPidFiles.clear();
            pidFileContents.clear();
            mock_nl_socket_alloc_fail = false;
            mock_nl_connect_result = 0;
            mock_rtnl_link_alloc_fail = false;
            mock_nl_addr_build_fail = false;
            mock_rtnl_link_get_kernel_result = 0;
            mock_rtnl_link_change_result = 0;
            mock_if_nametoindex_name.clear();
            mock_kernel_mac_updates.clear();
            failMacsecGatePush = false;
            failPortRemove = false;
            failTeamdSigterm = false;
            teamdSigtermErrno = 0;
            mockEnslavedPorts.clear();
            mock_teamdctl_state_set_fail = false;
            mock_teamd_start_fail = false;
            mock_teamdctl_fail_item.clear();
            callback = cb;
            callback_kill = cb_kill;
            callback_fopen = cb_fopen;
        }

        virtual void TearDown() override
        {
            callback = NULL;
            callback_kill = NULL;
            callback_fopen = NULL;
        }
    };

    TEST_F(TeamMgrTest, testProcessKilledAfterAddLagFailure)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel382", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "2" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel382"), std::string::npos);
        EXPECT_EQ(mockCallArgs.size(), 2);
        EXPECT_NE(mockCallArgs.back().find("link delete"), std::string::npos);
        EXPECT_EQ(mockKillCommands.size(), 2);
        EXPECT_EQ(mockKillCommands.front().first, 1234);
        EXPECT_EQ(mockKillCommands.front().second, SIGTERM);
        EXPECT_EQ(mockKillCommands.back().first, 1234);
        EXPECT_EQ(mockKillCommands.back().second, 0);
    }

    TEST_F(TeamMgrTest, testProcessPidFileMissingAfterAddLagFailure)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel812", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "fallback", "true" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel812"), std::string::npos);
        EXPECT_EQ(mockCallArgs.size(), 2);
        EXPECT_NE(mockCallArgs.back().find("link delete"), std::string::npos);
        EXPECT_EQ(mockKillCommands.size(), 0);
    }

    TEST_F(TeamMgrTest, testProcessCleanupAfterAddLag)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel495", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "2" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        // teamd + ip link show (ready wait) + admin + mtu
        ASSERT_EQ(mockCallArgs.size(), 4);
        ASSERT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel495"), std::string::npos);
        teammgr.cleanTeamProcesses();
        EXPECT_EQ(mockKillCommands.size(), 2);
        EXPECT_EQ(mockKillCommands.front().first, 5678);
        EXPECT_EQ(mockKillCommands.front().second, SIGTERM);
    }

    TEST_F(TeamMgrTest, testProcessPidFileMissingDuringCleanup)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel198", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "fallback", "true" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel198"), std::string::npos);
        // teamd + ip link show (ready wait) + admin + mtu
        EXPECT_EQ(mockCallArgs.size(), 4);
        teammgr.cleanTeamProcesses();
        EXPECT_EQ(mockKillCommands.size(), 0);
    }

    TEST_F(TeamMgrTest, testAddLagWithFallbackTimeout)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel601", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "fallback", "true" },
                                            { "fallback_timeout", "120" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel601"), std::string::npos);
        EXPECT_NE(mockCallArgs.front().find("\"fallback\":true"), std::string::npos);
        EXPECT_NE(mockCallArgs.front().find("\"fallback_timeout\":120"), std::string::npos);
    }

    TEST_F(TeamMgrTest, testAddLagFallbackUsesDefaultTimeout)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel602", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "fallback", "true" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel602"), std::string::npos);
        EXPECT_NE(mockCallArgs.front().find("\"fallback\":true"), std::string::npos);
        EXPECT_NE(mockCallArgs.front().find("\"fallback_timeout\":90"), std::string::npos);
    }

    TEST_F(TeamMgrTest, testAddLagFallbackTimeoutIgnoredWithoutFallback)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel603", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "fallback_timeout", "120" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel603"), std::string::npos);
        EXPECT_EQ(mockCallArgs.front().find("\"fallback\""), std::string::npos);
        EXPECT_EQ(mockCallArgs.front().find("\"fallback_timeout\""), std::string::npos);
    }

    TEST_F(TeamMgrTest, testRuntimeRunnerAttrHotUpdate)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel704", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "fallback", "false" },
                                            { "fast_rate", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel704"), std::string::npos);

        size_t calls_after_create = mockCallArgs.size();
        mockKillCommands.clear();

        cfg_lag_table.set("PortChannel704", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "2" },
                                            { "fallback", "true" },
                                            { "fallback_timeout", "120" },
                                            { "fast_rate", "true" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        bool saw_min_ports = false;
        bool saw_fallback = false;
        bool saw_timeout = false;
        bool saw_fast_rate = false;
        bool saw_recreate = false;
        for (size_t i = calls_after_create; i < mockCallArgs.size(); i++)
        {
            const auto &cmd = mockCallArgs[i];
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("\"runner.min_ports\"") != std::string::npos &&
                cmd.find("\"2\"") != std::string::npos)
            {
                saw_min_ports = true;
            }
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("\"runner.fallback\"") != std::string::npos &&
                cmd.find("\"true\"") != std::string::npos)
            {
                saw_fallback = true;
            }
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("\"runner.fallback_timeout\"") != std::string::npos &&
                cmd.find("\"120\"") != std::string::npos)
            {
                saw_timeout = true;
            }
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("\"runner.fast_rate\"") != std::string::npos &&
                cmd.find("\"true\"") != std::string::npos)
            {
                saw_fast_rate = true;
            }
            if (cmd.find("/usr/bin/teamd -r -t PortChannel704") != std::string::npos)
            {
                saw_recreate = true;
            }
        }

        EXPECT_TRUE(saw_min_ports);
        EXPECT_TRUE(saw_fallback);
        EXPECT_TRUE(saw_timeout);
        EXPECT_TRUE(saw_fast_rate);
        EXPECT_FALSE(saw_recreate);
        // isTeamdRunning() probes with kill(pid, 0); no SIGTERM on hot-update success
        ASSERT_EQ(mockKillCommands.size(), 1);
        EXPECT_EQ(mockKillCommands.front().second, 0);
    }

    TEST_F(TeamMgrTest, testFallbackTogglePreservesTimeoutForHotUpdate)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel806", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "fallback", "false" },
                                            { "fast_rate", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel806"), std::string::npos);

        size_t calls_after_create = mockCallArgs.size();
        mockKillCommands.clear();

        cfg_lag_table.set("PortChannel806", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "fallback", "true" },
                                            { "fallback_timeout", "30" },
                                            { "fast_rate", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        bool saw_timeout_30 = false;
        for (size_t i = calls_after_create; i < mockCallArgs.size(); i++)
        {
            const auto &cmd = mockCallArgs[i];
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("\"runner.fallback_timeout\"") != std::string::npos &&
                cmd.find("\"30\"") != std::string::npos)
            {
                saw_timeout_30 = true;
            }
        }
        EXPECT_TRUE(saw_timeout_30);

        calls_after_create = mockCallArgs.size();
        mockKillCommands.clear();

        cfg_lag_table.set("PortChannel806", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "fallback", "false" },
                                            { "fast_rate", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        calls_after_create = mockCallArgs.size();
        mockKillCommands.clear();

        cfg_lag_table.set("PortChannel806", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "fallback", "true" },
                                            { "fallback_timeout", "90" },
                                            { "fast_rate", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        bool saw_timeout_90 = false;
        for (size_t i = calls_after_create; i < mockCallArgs.size(); i++)
        {
            const auto &cmd = mockCallArgs[i];
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("\"runner.fallback_timeout\"") != std::string::npos &&
                cmd.find("\"90\"") != std::string::npos)
            {
                saw_timeout_90 = true;
            }
        }
        EXPECT_TRUE(saw_timeout_90);
        // isTeamdRunning() probes only; fallback toggle must not recreate
        for (const auto &k : mockKillCommands)
        {
            EXPECT_EQ(k.second, 0);
        }
    }

    TEST_F(TeamMgrTest, testRuntimeRunnerAttrHotUpdateFailureIsRetried)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel705", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel705"), std::string::npos);

        size_t calls_after_create = mockCallArgs.size();
        mockKillCommands.clear();

        // "state item set" always fails for PortChannel705 (see cb()), but teamd
        // is still running, so the update is retried and the LAG is not recreated.
        cfg_lag_table.set("PortChannel705", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "3" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        teammgr.doTask();

        int hot_updates = 0;
        bool saw_recreate = false;
        for (size_t i = calls_after_create; i < mockCallArgs.size(); i++)
        {
            const auto &cmd = mockCallArgs[i];
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("runner.min_ports") != std::string::npos)
            {
                hot_updates++;
            }
            if (cmd.find("/usr/bin/teamd -r -t PortChannel705") != std::string::npos)
            {
                saw_recreate = true;
            }
        }

        // One attempt per doTask(): the task is kept and retried.
        EXPECT_EQ(hot_updates, 2);
        EXPECT_FALSE(saw_recreate);
        // isTeamdRunning() probes only; no SIGTERM / SIGKILL
        for (const auto &k : mockKillCommands)
        {
            EXPECT_EQ(k.second, 0);
        }
    }

    TEST_F(TeamMgrTest, testActiveModeHotUpdateDoesNotRecreate)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel807", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "active", "true" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel807"), std::string::npos);

        size_t calls_after_create = mockCallArgs.size();
        mockKillCommands.clear();

        cfg_lag_table.set("PortChannel807", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "active", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        bool saw_active_set = false;
        bool saw_recreate = false;
        for (size_t i = calls_after_create; i < mockCallArgs.size(); i++)
        {
            const auto &cmd = mockCallArgs[i];
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("\"runner.active\"") != std::string::npos &&
                cmd.find("\"false\"") != std::string::npos)
            {
                saw_active_set = true;
            }
            if (cmd.find("/usr/bin/teamd -r -t PortChannel807") != std::string::npos)
            {
                saw_recreate = true;
            }
        }

        EXPECT_TRUE(saw_active_set);
        EXPECT_FALSE(saw_recreate);
        for (const auto &k : mockKillCommands)
        {
            EXPECT_EQ(k.second, 0);
        }
    }

    TEST_F(TeamMgrTest, testActiveModeChangeWhileTeamdGoneRecreatesWithNewMode)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel808", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "active", "true" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        ASSERT_NE(mockCallArgs.size(), 0);
        EXPECT_NE(mockCallArgs.front().find("/usr/bin/teamd -r -t PortChannel808"), std::string::npos);

        // teamd has exited and the LAG netdevice is gone
        mockAlivePids.erase(7781);
        mockMissingLinks.insert("PortChannel808");
        size_t calls_after_create = mockCallArgs.size();

        cfg_lag_table.set("PortChannel808", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "min_links", "1" },
                                            { "active", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        bool saw_active_set = false;
        bool saw_recreate_passive = false;
        for (size_t i = calls_after_create; i < mockCallArgs.size(); i++)
        {
            const auto &cmd = mockCallArgs[i];
            if (cmd.find("state item set") != std::string::npos &&
                cmd.find("runner.active") != std::string::npos)
            {
                saw_active_set = true;
            }
            if (cmd.find("/usr/bin/teamd -r -t PortChannel808") != std::string::npos &&
                cmd.find("\"active\":false") != std::string::npos)
            {
                saw_recreate_passive = true;
            }
        }

        EXPECT_FALSE(saw_active_set);
        EXPECT_TRUE(saw_recreate_passive);
    }

    TEST_F(TeamMgrTest, testSleepDuringCleanup)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table = swss::Table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        for (int i = 600; i < 620; i++)
        {
            cfg_lag_table.set(std::string("PortChannel") + std::to_string(i), { { "admin_status", "up" },
                    { "mtu", "9100" },
                    { "lacp_key", "auto" } });
        }
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();
        // 20 lags * (teamd + ip link show + admin + mtu)
        ASSERT_EQ(mockCallArgs.size(), 80);
        std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
        teammgr.cleanTeamProcesses();
        std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
        EXPECT_EQ(mockKillCommands.size(), 0);
        EXPECT_GE(std::chrono::duration_cast<std::chrono::milliseconds>(end - begin).count(), 200);
    }

    TEST_F(TeamMgrTest, testSetLagSysmacUpdatesKernelAppAndState)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);

        std::string sys_mac = "02:03:04:05:06:07";
        EXPECT_TRUE(teammgr.setLagSysmac("PortChannel100", sys_mac));

        EXPECT_EQ(mock_if_nametoindex_name, "PortChannel100");
        ASSERT_EQ(mock_kernel_mac_updates.size(), 1u);
        EXPECT_EQ(mock_kernel_mac_updates[0], "02:03:04:05:06:07");

        swss::Table appLagTable(m_app_db.get(), APP_LAG_TABLE_NAME);
        swss::Table stateLagTable(m_state_db.get(), STATE_LAG_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        ASSERT_TRUE(appLagTable.get("PortChannel100", values));
        ASSERT_EQ(values.size(), 1u);
        EXPECT_EQ(fvField(values[0]), "system_mac");
        EXPECT_EQ(fvValue(values[0]), "02:03:04:05:06:07");

        values.clear();
        ASSERT_TRUE(stateLagTable.get("PortChannel100", values));
        ASSERT_EQ(values.size(), 1u);
        EXPECT_EQ(fvField(values[0]), "system_mac");
        EXPECT_EQ(fvValue(values[0]), "02:03:04:05:06:07");
    }

    TEST_F(TeamMgrTest, testSetLagSysmacNoneUsesDeviceMac)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);

        std::string sys_mac = "None";
        EXPECT_TRUE(teammgr.setLagSysmac("PortChannel101", sys_mac));
        EXPECT_EQ(sys_mac, "01:23:45:67:89:ab");

        ASSERT_EQ(mock_kernel_mac_updates.size(), 1u);
        EXPECT_EQ(mock_kernel_mac_updates[0], "01:23:45:67:89:ab");
    }

    TEST_F(TeamMgrTest, testSetLagSysmacRejectsInvalidInput)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);

        std::string sys_mac = "not-a-mac";
        EXPECT_FALSE(teammgr.setLagSysmac("PortChannel104", sys_mac));
        EXPECT_TRUE(mock_if_nametoindex_name.empty());
        EXPECT_TRUE(mock_kernel_mac_updates.empty());

        swss::Table appLagTable(m_app_db.get(), APP_LAG_TABLE_NAME);
        swss::Table stateLagTable(m_state_db.get(), STATE_LAG_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        EXPECT_FALSE(appLagTable.get("PortChannel104", values));
        EXPECT_FALSE(stateLagTable.get("PortChannel104", values));
    }

    TEST_F(TeamMgrTest, testSetLagSysmacKernelFailureDoesNotPublish)
    {
        mock_rtnl_link_change_result = -1;
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);

        std::string sys_mac = "02:03:04:05:06:07";
        EXPECT_FALSE(teammgr.setLagSysmac("PortChannel102", sys_mac));

        swss::Table appLagTable(m_app_db.get(), APP_LAG_TABLE_NAME);
        swss::Table stateLagTable(m_state_db.get(), STATE_LAG_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        EXPECT_FALSE(appLagTable.get("PortChannel102", values));
        EXPECT_FALSE(stateLagTable.get("PortChannel102", values));
    }

    TEST_F(TeamMgrTest, testSetLagSysmacKernelFailureModes)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table appLagTable(m_app_db.get(), APP_LAG_TABLE_NAME);
        swss::Table stateLagTable(m_state_db.get(), STATE_LAG_TABLE_NAME);

        auto expectFailure = [&](const std::string &alias) {
            std::vector<swss::FieldValueTuple> values;
            std::string sys_mac = "02:03:04:05:06:07";
            EXPECT_FALSE(teammgr.setLagSysmac(alias, sys_mac));
            EXPECT_FALSE(appLagTable.get(alias, values));
            values.clear();
            EXPECT_FALSE(stateLagTable.get(alias, values));
        };

        mock_nl_socket_alloc_fail = true;
        expectFailure("PortChannel110");
        mock_nl_socket_alloc_fail = false;

        mock_nl_connect_result = -1;
        expectFailure("PortChannel111");
        mock_nl_connect_result = 0;

        mock_rtnl_link_alloc_fail = true;
        expectFailure("PortChannel112");
        mock_rtnl_link_alloc_fail = false;

        mock_nl_addr_build_fail = true;
        expectFailure("PortChannel113");
        mock_nl_addr_build_fail = false;

        mock_rtnl_link_get_kernel_result = -1;
        expectFailure("PortChannel114");
        mock_rtnl_link_get_kernel_result = 0;
    }

    TEST_F(TeamMgrTest, testDoLagTaskHandlesSystemMacFailure)
    {
        mock_rtnl_link_get_kernel_result = -1;
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel115", {
            {"admin_status", "up"},
            {"mtu", "9100"},
            {"system_mac", "02:03:04:05:06:07"}
        });

        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        swss::Table stateLagTable(m_state_db.get(), STATE_LAG_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        EXPECT_FALSE(stateLagTable.get("PortChannel115", values));
    }

    TEST_F(TeamMgrTest, testDoLagTaskProgramsSystemMac)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel103", {
            {"admin_status", "up"},
            {"mtu", "9100"},
            {"learn_mode", "drop"},
            {"tpid", "0x8100"},
            {"fast_rate", "true"},
            {"system_mac", "02:03:04:05:06:07"}
        });

        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        ASSERT_EQ(mock_kernel_mac_updates.size(), 1u);
        EXPECT_EQ(mock_kernel_mac_updates[0], "02:03:04:05:06:07");

        swss::Table appLagTable(m_app_db.get(), APP_LAG_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        ASSERT_TRUE(appLagTable.get("PortChannel103", values));
        EXPECT_TRUE(std::any_of(values.begin(), values.end(), [](const auto &fv) {
            return fvField(fv) == "system_mac" && fvValue(fv) == "02:03:04:05:06:07";
        }));
    }

    // ------------------------------------------------------------------------
    // MACsec member gate (teamd runner.macsec_gate)
    // ------------------------------------------------------------------------

    // True if some executed command contains every pattern.
    static bool findCommandWith(const std::vector<std::string> &patterns)
    {
        for (const auto &cmd : mockCallArgs)
        {
            bool all = true;
            for (const auto &p : patterns)
            {
                if (cmd.find(p) == std::string::npos) { all = false; break; }
            }
            if (all) return true;
        }
        return false;
    }

    static int countCommandsWith(const std::vector<std::string> &patterns)
    {
        int n = 0;
        for (const auto &cmd : mockCallArgs)
        {
            bool all = true;
            for (const auto &p : patterns)
            {
                if (cmd.find(p) == std::string::npos) { all = false; break; }
            }
            if (all) n++;
        }
        return n;
    }

    static int countTeamdStarts(const std::string &alias)
    {
        return countCommandsWith({ "/usr/bin/teamd -r -t " + alias });
    }

    // Feed one notification straight into the manager. The DB row is updated
    // first, as in the real flow: by the time the consumer sees the
    // notification the table already reflects the change and the manager
    // re-reads it rather than trusting the row itself.
    static void pushRow(swss::TeamMgr &teammgr, swss::DBConnector *db,
                        const std::string &table, const std::string &key,
                        const std::string &op,
                        const std::vector<swss::FieldValueTuple> &fvs)
    {
        swss::Table t(db, table);
        if (op == SET_COMMAND)
        {
            t.set(key, fvs);
        }
        else
        {
            t.del(key);
        }
        auto consumer = std::unique_ptr<Consumer>(new Consumer(
            new swss::SubscriberStateTable(db, table, 1, 1), &teammgr, table));
        consumer->addToSync({ { key, op, fvs } });
        static_cast<Orch *>(&teammgr)->doTask(*consumer.get());
    }

    static const char *kSci = "5254001122330001";

    static std::string saKey(const std::string &member, int an)
    {
        return member + "|" + kSci + "|" + std::to_string(an);
    }

    // A PortChannel with teamd started and one configured member that is
    // already a teamd port (enslaved). `macsec` attaches a profile to the
    // member in CONFIG_DB; `sa_present` seeds one ingress SA and the MACsec
    // port row in STATE_DB so the member starts with its session up.
    static void setUpMacsecLag(swss::DBConnector *config_db, swss::DBConnector *state_db,
                               swss::TeamMgr &teammgr, const std::string &pc,
                               const std::string &member, bool macsec, bool sa_present,
                               bool enslaved = true)
    {
        swss::Table cfg_port(config_db, CFG_PORT_TABLE_NAME);
        std::vector<swss::FieldValueTuple> pfvs = { { "admin_status", "up" }, { "mtu", "9100" } };
        if (macsec)
        {
            pfvs.emplace_back("macsec", "macsec-profile-1");
        }
        cfg_port.set(member, pfvs);

        swss::Table cfg_lag_member(config_db, CFG_LAG_MEMBER_TABLE_NAME);
        cfg_lag_member.set(pc + "|" + member, { { "NULL", "NULL" } });

        if (sa_present)
        {
            swss::Table sa(state_db, STATE_MACSEC_INGRESS_SA_TABLE_NAME);
            sa.set(saKey(member, 0), { { "state", "ok" } });
            swss::Table mp(state_db, STATE_MACSEC_PORT_TABLE_NAME);
            mp.set(member, { { "state", "ok" } });
        }

        if (enslaved)
        {
            mockEnslavedPorts.insert(member);
        }

        swss::Table cfg_lag(config_db, CFG_LAG_TABLE_NAME);
        cfg_lag.set(pc, { { "admin_status", "up" },
                          { "mtu", "9100" },
                          { "lacp_key", "auto" },
                          { "min_links", "1" } });
        teammgr.addExistingData(&cfg_lag);
        teammgr.doTask();
    }

    TEST_F(TeamMgrTest, testMacsecGate_LastIngressSaDeleteClosesGate)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel116", "Ethernet1", true, true);
        mockCallArgs.clear();
        mockKillCommands.clear();

        // MKA timed out: macsecorch deleted the member's last ingress SA.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});

        EXPECT_TRUE(findCommandWith({"teamdctl", "PortChannel116", "state item set",
                                     "ports.Ethernet1.runner.macsec_gate", "false"}));
        // The pull must never restart teamd, recreate the netdev or flap a link.
        EXPECT_EQ(mockKillCommands.size(), 0);
        EXPECT_EQ(countTeamdStarts("PortChannel116"), 0);
        EXPECT_FALSE(findCommandWith({"ip link set", "Ethernet1", "down"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_SaReturnOpensGate)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel117", "Ethernet1", true, true);

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_TRUE(findCommandWith({"PortChannel117", "ports.Ethernet1.runner.macsec_gate", "false"}));
        mockCallArgs.clear();

        // MKA re-established: the first ingress SA is back.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), SET_COMMAND, { { "state", "ok" } });

        EXPECT_TRUE(findCommandWith({"teamdctl", "PortChannel117", "state item set",
                                     "ports.Ethernet1.runner.macsec_gate", "true"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_RekeyOverlapKeepsGateOpen)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel118", "Ethernet1", true, true);

        // Rekey: the new AN is installed before the old one is removed.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), SET_COMMAND, { { "state", "ok" } });
        mockCallArgs.clear();

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        // One SA still present: the port can still decrypt, no pull.
        EXPECT_FALSE(findCommandWith({"PortChannel118", "ports.Ethernet1.runner.macsec_gate"}));

        // Only when the last one goes does the gate close.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), DEL_COMMAND, {});
        EXPECT_TRUE(findCommandWith({"PortChannel118", "ports.Ethernet1.runner.macsec_gate", "false"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_NoDuplicatePush)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel119", "Ethernet1", true, true);
        mockCallArgs.clear();

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        // A second DEL for an AN that is already gone (SC teardown cascade)
        // re-evaluates to the same answer and must not fork teamdctl again.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 3), DEL_COMMAND, {});

        EXPECT_EQ(countCommandsWith({"PortChannel119", "ports.Ethernet1.runner.macsec_gate", "false"}), 1);
    }

    TEST_F(TeamMgrTest, testMacsecGate_ProfileRemovalReleases)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel116", "Ethernet1", true, true);

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_TRUE(findCommandWith({"PortChannel116", "ports.Ethernet1.runner.macsec_gate", "false"}));
        mockCallArgs.clear();

        /* The operator removes the MACsec profile while the session is down.
         * CONFIG_DB loses the macsec field first; the SA rows are already gone
         * so no SA event will ever come -- the MACSEC_PORT_TABLE DEL that ends
         * the teardown is the only trigger that can hand the member back. */
        swss::Table cfg_port(m_config_db.get(), CFG_PORT_TABLE_NAME);
        cfg_port.hdel("Ethernet1", "macsec");
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_PORT_TABLE_NAME,
                "Ethernet1", DEL_COMMAND, {});

        EXPECT_TRUE(findCommandWith({"teamdctl", "PortChannel116", "state item set",
                                     "ports.Ethernet1.runner.macsec_gate", "true"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_NotAttachedNeverGated)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel117", "Ethernet1", false, false);
        mockCallArgs.clear();

        // A stray SA DEL for a member without MACsec configured: not our concern.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});

        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_MacsecEnabledOnEnslavedMemberCloses)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel118", "Ethernet1", false, false);
        mockCallArgs.clear();

        /* MACsec attached to a member that is already in the LAG: the hardware
         * drops cleartext until SAs exist, so the member is pulled as soon as
         * macsecorch creates the MACsec port, and returned on its first SA. */
        swss::Table cfg_port(m_config_db.get(), CFG_PORT_TABLE_NAME);
        cfg_port.set("Ethernet1", { { "admin_status", "up" }, { "mtu", "9100" },
                                    { "macsec", "macsec-profile-1" } });
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_PORT_TABLE_NAME,
                "Ethernet1", SET_COMMAND, { { "state", "ok" } });
        EXPECT_TRUE(findCommandWith({"PortChannel118", "ports.Ethernet1.runner.macsec_gate", "false"}));

        mockCallArgs.clear();
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), SET_COMMAND, { { "state", "ok" } });
        EXPECT_TRUE(findCommandWith({"PortChannel118", "ports.Ethernet1.runner.macsec_gate", "true"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_FreshAddWithoutSaPushesNoGate)
    {
        /* Fresh add with MACsec attached and no SA: the add stays deferred until
         * an SA appears, and no gate is pushed because the member is not a
         * teamd port yet. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel119", "Ethernet1", true, false, false);

        swss::Table state_port(m_state_db.get(), STATE_PORT_TABLE_NAME);
        state_port.set("Ethernet1", { { "state", "ok" } });
        swss::Table state_lag(m_state_db.get(), STATE_LAG_TABLE_NAME);
        state_lag.set("PortChannel119", { { "state", "ok" } });
        swss::Table cfg_lag_member(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
        mockCallArgs.clear();

        teammgr.addExistingData(&cfg_lag_member);
        teammgr.doTask();

        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
        EXPECT_FALSE(findCommandWith({"PortChannel119", "port add", "Ethernet1"}));

        // A stray SA DEL for the not-yet-added member pushes nothing either.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_EnslavedMemberWithoutSaIsHeld)
    {
        /* teammgrd comes back with the member already enslaved and MACsec down:
         * no SA event is coming to release a deferred add, so creating the LAG
         * has to hold the member through the gate. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel120", "Ethernet1", true, false);

        EXPECT_TRUE(findCommandWith({"teamdctl", "PortChannel120", "state item set",
                                     "ports.Ethernet1.runner.macsec_gate", "false"}));

        swss::Table state_port(m_state_db.get(), STATE_PORT_TABLE_NAME);
        state_port.set("Ethernet1", { { "state", "ok" } });
        swss::Table state_lag(m_state_db.get(), STATE_LAG_TABLE_NAME);
        state_lag.set("PortChannel120", { { "state", "ok" } });
        swss::Table cfg_lag_member(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
        mockCallArgs.clear();

        teammgr.addExistingData(&cfg_lag_member);
        teammgr.doTask();

        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
        EXPECT_FALSE(findCommandWith({"PortChannel120", "port add", "Ethernet1"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_EventAfterFailedPushRetries)
    {
        /* A failed teamdctl push must not be recorded as done: the next event
         * for the port has to try again. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel121", "Ethernet1", true, true);

        failMacsecGatePush = true;
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_EQ(countCommandsWith({"PortChannel121", "ports.Ethernet1.runner.macsec_gate", "false"}), 1);
        mockCallArgs.clear();

        failMacsecGatePush = false;
        // Another event for the same port (an SC-teardown cascade DEL).
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), DEL_COMMAND, {});
        EXPECT_TRUE(findCommandWith({"PortChannel121", "ports.Ethernet1.runner.macsec_gate", "false"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_SweepRetriesFailedPush)
    {
        /* A failed teamdctl on the last SA delete must be retried from the
         * one-second doTask() sweep, with no further STATE_DB event. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel131", "Ethernet1", true, true);

        failMacsecGatePush = true;
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_EQ(countCommandsWith({"PortChannel131", "ports.Ethernet1.runner.macsec_gate", "false"}), 1);
        mockCallArgs.clear();

        failMacsecGatePush = false;
        teammgr.doTask();
        EXPECT_TRUE(findCommandWith({"PortChannel131", "ports.Ethernet1.runner.macsec_gate", "false"}));

        mockCallArgs.clear();
        teammgr.doTask();
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_SaEventBeforeLagCreateIsAppliedAfter)
    {
        /* An SA DEL for an already-enslaved member can be processed before the
         * LAG is in m_lagList. Creating the LAG must still close the gate. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);

        swss::Table cfg_port(m_config_db.get(), CFG_PORT_TABLE_NAME);
        cfg_port.set("Ethernet1", { { "admin_status", "up" }, { "mtu", "9100" },
                                    { "macsec", "macsec-profile-1" } });
        swss::Table cfg_lag_member(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
        cfg_lag_member.set("PortChannel132|Ethernet1", { { "NULL", "NULL" } });
        mockEnslavedPorts.insert("Ethernet1");

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));

        mockCallArgs.clear();
        swss::Table cfg_lag(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag.set("PortChannel132", { { "admin_status", "up" }, { "mtu", "9100" },
                                        { "lacp_key", "auto" }, { "min_links", "1" } });
        teammgr.addExistingData(&cfg_lag);
        teammgr.doTask();
        EXPECT_TRUE(findCommandWith({"PortChannel132", "ports.Ethernet1.runner.macsec_gate", "false"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_LagDeleteForgetsState)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel117", "Ethernet1", true, true);

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_TRUE(findCommandWith({"PortChannel117", "ports.Ethernet1.runner.macsec_gate", "false"}));

        // Delete the PortChannel outright: no teamd left to un-gate. The DEL
        // has to be fed as a notification; addExistingData() only replays SETs.
        pushRow(teammgr, m_config_db.get(), CFG_LAG_TABLE_NAME, "PortChannel117", DEL_COMMAND, {});
        mockCallArgs.clear();

        // A late SA event for the orphaned member must not push anything.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), SET_COMMAND, { { "state", "ok" } });
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_LagDeleteThenRecreateStartsFresh)
    {
        /* The LAG delete must actually drop the bookkeeping: after a delete and
         * recreate, a fresh close has to be pushed rather than suppressed by a
         * stale "already false" from the previous life. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel124", "Ethernet1", true, true);

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_TRUE(findCommandWith({"PortChannel124", "ports.Ethernet1.runner.macsec_gate", "false"}));

        pushRow(teammgr, m_config_db.get(), CFG_LAG_TABLE_NAME, "PortChannel124", DEL_COMMAND, {});

        // Recreate the same LAG; the member is still enslaved with no SA, so
        // the post-create re-evaluation must close the gate rather than
        // inherit a stale "already false" from the previous life.
        swss::Table cfg_lag(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag.set("PortChannel124", { { "admin_status", "up" }, { "mtu", "9100" },
                                        { "lacp_key", "auto" }, { "min_links", "1" } });
        mockCallArgs.clear();
        teammgr.addExistingData(&cfg_lag);
        teammgr.doTask();
        EXPECT_TRUE(findCommandWith({"PortChannel124", "ports.Ethernet1.runner.macsec_gate", "false"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_EventPathRunsWithMixedMembers)
    {
        /* Two members, one with MACsec and one without: the MACsec member with a
         * downed SA is gated while the plain member is untouched. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel125", "Ethernet1", true, true);
        swss::Table cfg_port(m_config_db.get(), CFG_PORT_TABLE_NAME);
        cfg_port.set("Ethernet2", { { "admin_status", "up" }, { "mtu", "9100" } });
        swss::Table cfg_lag_member(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
        cfg_lag_member.set("PortChannel125|Ethernet2", { { "NULL", "NULL" } });
        mockEnslavedPorts.insert("Ethernet2");
        mockCallArgs.clear();

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        EXPECT_TRUE(findCommandWith({"PortChannel125", "ports.Ethernet1.runner.macsec_gate", "false"}));
        EXPECT_FALSE(findCommandWith({"ports.Ethernet2.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_PerMemberKeying)
    {
        /* Gate state is kept per member: one member's events must not move
         * another's gate. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel126", "Ethernet1", true, true);
        swss::Table cfg_port(m_config_db.get(), CFG_PORT_TABLE_NAME);
        cfg_port.set("Ethernet2", { { "admin_status", "up" }, { "mtu", "9100" },
                                    { "macsec", "macsec-profile-1" } });
        swss::Table cfg_lag_member(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
        cfg_lag_member.set("PortChannel126|Ethernet2", { { "NULL", "NULL" } });
        swss::Table sa(m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME);
        sa.set(saKey("Ethernet2", 0), { { "state", "ok" } });
        swss::Table mp(m_state_db.get(), STATE_MACSEC_PORT_TABLE_NAME);
        mp.set("Ethernet2", { { "state", "ok" } });
        mockEnslavedPorts.insert("Ethernet2");
        // Ethernet2 was enslaved without an event, so its gate is unknown.
        // Take its one-time push now.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet2", 0), SET_COMMAND, { { "state", "ok" } });
        ASSERT_TRUE(findCommandWith({"PortChannel126", "ports.Ethernet2.runner.macsec_gate", "true"}));
        mockCallArgs.clear();

        // Close Ethernet1's gate.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        EXPECT_TRUE(findCommandWith({"PortChannel126", "ports.Ethernet1.runner.macsec_gate", "false"}));
        EXPECT_FALSE(findCommandWith({"ports.Ethernet2.runner.macsec_gate"}));
        mockCallArgs.clear();

        // An SA event on Ethernet2 must not reopen Ethernet1.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet2", 1), SET_COMMAND, { { "state", "ok" } });
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
        EXPECT_FALSE(findCommandWith({"ports.Ethernet2.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_NonLagMemberSaEventIgnored)
    {
        /* An SA event for a port that is not a PortChannel member at all must
         * push nothing. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel127", "Ethernet1", true, true);
        swss::Table cfg_port(m_config_db.get(), CFG_PORT_TABLE_NAME);
        cfg_port.set("Ethernet9", { { "admin_status", "up" }, { "mtu", "9100" },
                                    { "macsec", "macsec-profile-1" } });
        mockEnslavedPorts.insert("Ethernet9");
        mockCallArgs.clear();

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet9", 0), DEL_COMMAND, {});
        EXPECT_FALSE(findCommandWith({"ports.Ethernet9.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_PortUpdateTaskGatesEnslavedMember)
    {
        /* doPortUpdateTask (STATE_PORT_TABLE, the port-recreate path) must gate
         * an enslaved MACsec member whose SA is down instead of retaining the
         * update forever. The SA is removed from STATE_DB without a
         * notification so this path, not the SA consumer, is what closes. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel129", "Ethernet1", true, true);
        swss::Table sa(m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME);
        sa.del(saKey("Ethernet1", 0));
        mockCallArgs.clear();

        pushRow(teammgr, m_state_db.get(), STATE_PORT_TABLE_NAME,
                "Ethernet1", SET_COMMAND, { { "state", "ok" } });
        EXPECT_TRUE(findCommandWith({"PortChannel129", "ports.Ethernet1.runner.macsec_gate", "false"}));
        EXPECT_FALSE(findCommandWith({"PortChannel129", "port add", "Ethernet1"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_MemberRemovalForgets)
    {
        /* removeLagMember must forget the member's gate: after removal a late SA
         * event for the (now non-member) port pushes nothing. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel130", "Ethernet1", true, true);

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_TRUE(findCommandWith({"PortChannel130", "ports.Ethernet1.runner.macsec_gate", "false"}));

        // Remove the member config (DEL notification) -> removeLagMember -> forget.
        pushRow(teammgr, m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME, "PortChannel130|Ethernet1", DEL_COMMAND, {});
        mockEnslavedPorts.erase("Ethernet1");
        mockCallArgs.clear();

        // A late SA event for the removed member must push nothing.
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), SET_COMMAND, { { "state", "ok" } });
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_WarmStartEnslavedMemberIsPushedOnce)
    {
        /* teamd outlived teammgrd, so there is no pushed entry. The member is
         * already enslaved and its SA is up: one macsec_gate true, then stop. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel133", "Ethernet1", true, true);

        EXPECT_EQ(countCommandsWith({"PortChannel133", "ports.Ethernet1.runner.macsec_gate", "true"}), 1);

        mockCallArgs.clear();
        teammgr.doTask();
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_PushBudgetStopsSweep)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel134", "Ethernet1", true, true);
        mockCallArgs.clear();

        failMacsecGatePush = true;
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        for (int i = 0; i < MACSEC_GATE_MAX_PUSH_ATTEMPTS - 1; ++i)
        {
            teammgr.doTask();
        }
        EXPECT_EQ(countCommandsWith({"PortChannel134", "ports.Ethernet1.runner.macsec_gate", "false"}),
                  MACSEC_GATE_MAX_PUSH_ATTEMPTS);

        mockCallArgs.clear();
        teammgr.doTask();
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));

        // A new MACsec event resets the budget. The SA is still absent, so the
        // gate is still closed and the false push goes through this time.
        failMacsecGatePush = false;
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), DEL_COMMAND, {});
        EXPECT_TRUE(findCommandWith({"PortChannel134", "ports.Ethernet1.runner.macsec_gate", "false"}));

        mockCallArgs.clear();
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), SET_COMMAND, { { "state", "ok" } });
        EXPECT_TRUE(findCommandWith({"PortChannel134", "ports.Ethernet1.runner.macsec_gate", "true"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_SigtermFailureKeepsGate)
    {
        /* SIGTERM failed, so teamd is still running. The delete stays, and a
         * later SA event can still write the gate. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel140", "Ethernet1", true, true);
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_TRUE(findCommandWith({"PortChannel140", "ports.Ethernet1.runner.macsec_gate", "false"}));

        writeMockPidFile("PortChannel140", 4321);
        failTeamdSigterm = true;
        mockCallArgs.clear();

        pushRow(teammgr, m_config_db.get(), CFG_LAG_TABLE_NAME, "PortChannel140", DEL_COMMAND, {});

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), SET_COMMAND, { { "state", "ok" } });
        EXPECT_TRUE(findCommandWith({"PortChannel140", "ports.Ethernet1.runner.macsec_gate", "true"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_PortRemoveFailureIsRetried)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel141", "Ethernet1", true, true);
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});

        swss::DBConnector *db = m_config_db.get();
        const std::string table = CFG_LAG_MEMBER_TABLE_NAME;
        const std::string key = "PortChannel141|Ethernet1";
        swss::Table t(db, table);
        t.del(key);

        auto consumer = std::unique_ptr<Consumer>(new Consumer(
            new swss::SubscriberStateTable(db, table, 1, 1), &teammgr, table));
        consumer->addToSync({ { key, DEL_COMMAND, {} } });

        failPortRemove = true;
        mockCallArgs.clear();
        static_cast<Orch *>(&teammgr)->doTask(*consumer.get());
        EXPECT_EQ(countCommandsWith({"PortChannel141", "port remove", "Ethernet1"}), 1);

        failPortRemove = false;
        mockCallArgs.clear();
        static_cast<Orch *>(&teammgr)->doTask(*consumer.get());
        EXPECT_TRUE(findCommandWith({"PortChannel141", "port remove", "Ethernet1"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_PortRemoveOfAlreadyRemovedMemberRestoresPort)
    {
        /* teamdctl port remove fails because the member is already out of
         * teamd (retried DEL, or DEL after the LAG went away). The delete must
         * not be retained: admin status / MTU are restored and the task is
         * consumed. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel142", "Ethernet1", true, true);

        swss::DBConnector *db = m_config_db.get();
        const std::string table = CFG_LAG_MEMBER_TABLE_NAME;
        const std::string key = "PortChannel142|Ethernet1";
        swss::Table t(db, table);
        t.del(key);

        auto consumer = std::unique_ptr<Consumer>(new Consumer(
            new swss::SubscriberStateTable(db, table, 1, 1), &teammgr, table));
        consumer->addToSync({ { key, DEL_COMMAND, {} } });

        failPortRemove = true;
        mockEnslavedPorts.erase("Ethernet1");   // already out of teamd
        mockCallArgs.clear();
        static_cast<Orch *>(&teammgr)->doTask(*consumer.get());

        EXPECT_EQ(countCommandsWith({"PortChannel142", "port remove", "Ethernet1"}), 1);
        EXPECT_TRUE(findCommandWith({"ip link set dev", "Ethernet1", "mtu"}));

        // The delete was consumed: nothing is retried.
        mockCallArgs.clear();
        static_cast<Orch *>(&teammgr)->doTask(*consumer.get());
        EXPECT_FALSE(findCommandWith({"PortChannel142", "port remove", "Ethernet1"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_PortRemoveFailureStopsAfterBudget)
    {
        /* teamd keeps rejecting the remove and the member stays enslaved.
         * Retry up to the budget, then drop the delete. Do not rewrite admin
         * status or MTU while the port is still a member, and do not keep
         * calling teamdctl. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel143", "Ethernet1", true, true);

        swss::DBConnector *db = m_config_db.get();
        const std::string table = CFG_LAG_MEMBER_TABLE_NAME;
        const std::string key = "PortChannel143|Ethernet1";
        swss::Table t(db, table);
        t.del(key);

        auto consumer = std::unique_ptr<Consumer>(new Consumer(
            new swss::SubscriberStateTable(db, table, 1, 1), &teammgr, table));
        consumer->addToSync({ { key, DEL_COMMAND, {} } });

        failPortRemove = true;
        mockCallArgs.clear();
        for (int i = 0; i < MACSEC_MEMBER_REMOVE_MAX_ATTEMPTS; ++i)
        {
            static_cast<Orch *>(&teammgr)->doTask(*consumer.get());
        }

        EXPECT_EQ(countCommandsWith({"PortChannel143", "port remove", "Ethernet1"}),
                  MACSEC_MEMBER_REMOVE_MAX_ATTEMPTS);
        EXPECT_FALSE(findCommandWith({"ip link set dev", "Ethernet1"}));

        // Budget spent: the delete is gone, so nothing further is attempted.
        mockCallArgs.clear();
        static_cast<Orch *>(&teammgr)->doTask(*consumer.get());
        EXPECT_FALSE(findCommandWith({"PortChannel143", "port remove", "Ethernet1"}));
        EXPECT_FALSE(findCommandWith({"ip link set dev", "Ethernet1"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_StalePidCompletesLagDelete)
    {
        /* teamd crashed and left its pid file. kill() returns ESRCH, so the
         * delete must finish and drop the name from m_lagList. A later create
         * has to start teamd again. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel144", "Ethernet1", true, true);
        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        ASSERT_TRUE(findCommandWith({"PortChannel144", "ports.Ethernet1.runner.macsec_gate", "false"}));

        writeMockPidFile("PortChannel144", 4321);
        failTeamdSigterm = true;
        teamdSigtermErrno = ESRCH;
        mockKillCommands.clear();
        mockCallArgs.clear();

        pushRow(teammgr, m_config_db.get(), CFG_LAG_TABLE_NAME, "PortChannel144", DEL_COMMAND, {});
        ASSERT_EQ(mockKillCommands.size(), 1);
        EXPECT_EQ(mockKillCommands[0].second, SIGTERM);

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 1), SET_COMMAND, { { "state", "ok" } });
        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));

        failTeamdSigterm = false;
        swss::Table cfg_lag(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag.set("PortChannel144", { { "admin_status", "up" }, { "mtu", "9100" },
                                        { "lacp_key", "auto" }, { "min_links", "1" } });
        mockCallArgs.clear();
        teammgr.addExistingData(&cfg_lag);
        teammgr.doTask();
        EXPECT_EQ(countTeamdStarts("PortChannel144"), 1);
    }

    TEST_F(TeamMgrTest, testMacsecGate_WarmStartPlainMemberIsNotPushed)
    {
        /* Warm start leaves the pushed cache empty. A member with no MACsec
         * is already at teamd's open default, so it must not get a
         * macsec_gate write. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel145", "Ethernet1", false, false);

        EXPECT_FALSE(findCommandWith({"ports.Ethernet1.runner.macsec_gate"}));
    }

    TEST_F(TeamMgrTest, testMacsecGate_IngressSaLookupDoesNotMatchPortPrefix)
    {
        /* Ethernet1's SA lookup must not treat Ethernet10's row as its own.
         * After Ethernet1's only SA is deleted, its gate closes. */
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        setUpMacsecLag(m_config_db.get(), m_state_db.get(), teammgr, "PortChannel146", "Ethernet1", true, true);

        swss::Table cfg_port(m_config_db.get(), CFG_PORT_TABLE_NAME);
        cfg_port.set("Ethernet10", { { "admin_status", "up" }, { "mtu", "9100" },
                                     { "macsec", "macsec-profile-1" } });
        swss::Table cfg_lag_member(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
        cfg_lag_member.set("PortChannel146|Ethernet10", { { "NULL", "NULL" } });
        swss::Table sa(m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME);
        sa.set(saKey("Ethernet10", 0), { { "state", "ok" } });
        mockEnslavedPorts.insert("Ethernet10");
        mockCallArgs.clear();

        pushRow(teammgr, m_state_db.get(), STATE_MACSEC_INGRESS_SA_TABLE_NAME,
                saKey("Ethernet1", 0), DEL_COMMAND, {});
        EXPECT_TRUE(findCommandWith({"PortChannel146", "ports.Ethernet1.runner.macsec_gate", "false"}));
    }

    static std::string findTeamdStartCmd(const std::string &alias)
    {
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find("/usr/bin/teamd -r -t " + alias) != std::string::npos)
            {
                return cmd;
            }
        }
        return "";
    }

    TEST_F(TeamMgrTest, testAddLagLacpModePassive)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel701", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "active", "false" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        std::string cmd = findTeamdStartCmd("PortChannel701");
        ASSERT_FALSE(cmd.empty());
        EXPECT_NE(cmd.find("\"active\":false"), std::string::npos);
        EXPECT_EQ(cmd.find("\"active\":true"), std::string::npos);
    }

    TEST_F(TeamMgrTest, testAddLagLacpModeActive)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel702", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" },
                                            { "active", "true" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        std::string cmd = findTeamdStartCmd("PortChannel702");
        ASSERT_FALSE(cmd.empty());
        EXPECT_NE(cmd.find("\"active\":true"), std::string::npos);
    }

    TEST_F(TeamMgrTest, testAddLagLacpModeDefaultsToActive)
    {
        swss::TeamMgr teammgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
        swss::Table cfg_lag_table(m_config_db.get(), CFG_LAG_TABLE_NAME);
        cfg_lag_table.set("PortChannel703", { { "admin_status", "up" },
                                            { "mtu", "9100" },
                                            { "lacp_key", "auto" } });
        teammgr.addExistingData(&cfg_lag_table);
        teammgr.doTask();

        std::string cmd = findTeamdStartCmd("PortChannel703");
        ASSERT_FALSE(cmd.empty());
        EXPECT_NE(cmd.find("\"active\":true"), std::string::npos);
    }

    static std::vector<std::string> findRunnerSetCmds(const std::string &alias)
    {
        std::vector<std::string> cmds;
        const std::string prefix = "/usr/bin/teamdctl \"" + alias + "\" state item set ";
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find(prefix) == 0)
            {
                cmds.push_back(cmd.substr(prefix.size()));
            }
        }
        return cmds;
    }

    struct TeamMgrRunnerUpdateTest : public TeamMgrTest
    {
        std::shared_ptr<swss::TeamMgr> m_teammgr;
        std::shared_ptr<swss::Table> m_cfgLagTable;

        void createLag(const std::string &alias, const std::vector<swss::FieldValueTuple> &fvs)
        {
            m_teammgr = std::make_shared<swss::TeamMgr>(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_lag_tables);
            m_cfgLagTable = std::make_shared<swss::Table>(m_config_db.get(), CFG_LAG_TABLE_NAME);
            updateLag(alias, fvs);
            ASSERT_FALSE(findTeamdStartCmd(alias).empty());
            mockCallArgs.clear();
        }

        void updateLag(const std::string &alias, const std::vector<swss::FieldValueTuple> &fvs)
        {
            m_cfgLagTable->del(alias);
            m_cfgLagTable->set(alias, fvs);
            m_teammgr->addExistingData(m_cfgLagTable.get());
            m_teammgr->doTask();
        }
    };

    TEST_F(TeamMgrRunnerUpdateTest, testUpdateAllRunnerAttrsWithoutRecreate)
    {
        createLag("PortChannel710", { { "admin_status", "up" },
                                      { "mtu", "9100" } });

        updateLag("PortChannel710", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "min_links", "2" },
                                      { "fallback", "true" },
                                      { "fallback_timeout", "60" },
                                      { "fast_rate", "true" },
                                      { "active", "false" } });

        EXPECT_TRUE(findTeamdStartCmd("PortChannel710").empty());
        std::vector<std::string> expected = {
            "\"runner.active\" \"false\"",
            "\"runner.min_ports\" \"2\"",
            "\"runner.fallback\" \"true\"",
            "\"runner.fallback_timeout\" \"60\"",
            "\"runner.fast_rate\" \"true\"",
        };
        EXPECT_EQ(findRunnerSetCmds("PortChannel710"), expected);
    }

    TEST_F(TeamMgrRunnerUpdateTest, testUnchangedRunnerAttrsAreNotReapplied)
    {
        std::vector<swss::FieldValueTuple> fvs = { { "admin_status", "up" },
                                                   { "mtu", "9100" },
                                                   { "min_links", "2" },
                                                   { "fallback", "true" },
                                                   { "fast_rate", "true" },
                                                   { "active", "false" } };
        createLag("PortChannel711", fvs);

        fvs[1] = { "mtu", "1500" };
        updateLag("PortChannel711", fvs);

        EXPECT_TRUE(findTeamdStartCmd("PortChannel711").empty());
        EXPECT_TRUE(findRunnerSetCmds("PortChannel711").empty());
    }

    TEST_F(TeamMgrRunnerUpdateTest, testRemovedRunnerAttrsRestoreDefaults)
    {
        createLag("PortChannel712", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "min_links", "2" },
                                      { "fallback", "true" },
                                      { "fallback_timeout", "60" },
                                      { "fast_rate", "true" },
                                      { "active", "false" } });

        updateLag("PortChannel712", { { "admin_status", "up" },
                                      { "mtu", "9100" } });

        std::vector<std::string> expected = {
            "\"runner.active\" \"true\"",
            "\"runner.min_ports\" \"1\"",
            "\"runner.fallback\" \"false\"",
            "\"runner.fast_rate\" \"false\"",
        };
        EXPECT_EQ(findRunnerSetCmds("PortChannel712"), expected);
    }

    TEST_F(TeamMgrRunnerUpdateTest, testFallbackTimeoutUpdates)
    {
        createLag("PortChannel713", { { "admin_status", "up" },
                                      { "mtu", "9100" } });

        // Enabling fallback without a timeout applies the default timeout.
        updateLag("PortChannel713", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "true" } });
        std::vector<std::string> expected = {
            "\"runner.fallback\" \"true\"",
            "\"runner.fallback_timeout\" \"90\"",
        };
        EXPECT_EQ(findRunnerSetCmds("PortChannel713"), expected);

        // Changing only the timeout leaves fallback untouched.
        mockCallArgs.clear();
        updateLag("PortChannel713", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "true" },
                                      { "fallback_timeout", "30" } });
        expected = { "\"runner.fallback_timeout\" \"30\"" };
        EXPECT_EQ(findRunnerSetCmds("PortChannel713"), expected);

        // Removing the timeout restores the default.
        mockCallArgs.clear();
        updateLag("PortChannel713", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "true" } });
        expected = { "\"runner.fallback_timeout\" \"90\"" };
        EXPECT_EQ(findRunnerSetCmds("PortChannel713"), expected);

        // Setting the default explicitly is not a change.
        mockCallArgs.clear();
        updateLag("PortChannel713", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "true" },
                                      { "fallback_timeout", "90" } });
        EXPECT_TRUE(findRunnerSetCmds("PortChannel713").empty());
    }

    TEST_F(TeamMgrRunnerUpdateTest, testFallbackTimeoutRetainedWhileFallbackDisabled)
    {
        createLag("PortChannel716", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "true" },
                                      { "fallback_timeout", "30" } });

        updateLag("PortChannel716", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "false" },
                                      { "fallback_timeout", "30" } });
        std::vector<std::string> expected = { "\"runner.fallback\" \"false\"" };
        EXPECT_EQ(findRunnerSetCmds("PortChannel716"), expected);

        // Changing the timeout while fallback is off only takes effect later.
        mockCallArgs.clear();
        updateLag("PortChannel716", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "false" },
                                      { "fallback_timeout", "45" } });
        EXPECT_TRUE(findRunnerSetCmds("PortChannel716").empty());

        mockCallArgs.clear();
        updateLag("PortChannel716", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "fallback", "true" },
                                      { "fallback_timeout", "45" } });
        expected = {
            "\"runner.fallback\" \"true\"",
            "\"runner.fallback_timeout\" \"45\"",
        };
        EXPECT_EQ(findRunnerSetCmds("PortChannel716"), expected);
        EXPECT_TRUE(findTeamdStartCmd("PortChannel716").empty());
    }

    TEST_F(TeamMgrRunnerUpdateTest, testFailedActiveUpdateIsRetried)
    {
        createLag("PortChannel714", { { "admin_status", "up" },
                                      { "mtu", "9100" } });

        mock_teamdctl_state_set_fail = true;
        updateLag("PortChannel714", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "active", "false" } });
        std::vector<std::string> expected = { "\"runner.active\" \"false\"" };
        EXPECT_EQ(findRunnerSetCmds("PortChannel714"), expected);
        EXPECT_TRUE(findTeamdStartCmd("PortChannel714").empty());

        mock_teamdctl_state_set_fail = false;
        mockCallArgs.clear();
        m_teammgr->doTask();
        EXPECT_EQ(findRunnerSetCmds("PortChannel714"), expected);
        EXPECT_TRUE(findTeamdStartCmd("PortChannel714").empty());

        mockCallArgs.clear();
        m_teammgr->doTask();
        EXPECT_TRUE(findRunnerSetCmds("PortChannel714").empty());
    }

    TEST_F(TeamMgrRunnerUpdateTest, testRetryOnlySendsOptionsNotYetApplied)
    {
        createLag("PortChannel717", { { "admin_status", "up" },
                                      { "mtu", "9100" } });

        mock_teamdctl_fail_item = "runner.fallback\"";
        updateLag("PortChannel717", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "min_links", "2" },
                                      { "fallback", "true" },
                                      { "fallback_timeout", "60" },
                                      { "fast_rate", "true" } });
        // min_ports was applied, runner.fallback failed, nothing after it was sent
        std::vector<std::string> expected = {
            "\"runner.min_ports\" \"2\"",
            "\"runner.fallback\" \"true\"",
        };
        EXPECT_EQ(findRunnerSetCmds("PortChannel717"), expected);
        EXPECT_TRUE(findTeamdStartCmd("PortChannel717").empty());

        mock_teamdctl_fail_item.clear();
        mockCallArgs.clear();
        m_teammgr->doTask();
        expected = {
            "\"runner.fallback\" \"true\"",
            "\"runner.fallback_timeout\" \"60\"",
            "\"runner.fast_rate\" \"true\"",
        };
        EXPECT_EQ(findRunnerSetCmds("PortChannel717"), expected);
        EXPECT_TRUE(findTeamdStartCmd("PortChannel717").empty());

        mockCallArgs.clear();
        m_teammgr->doTask();
        EXPECT_TRUE(findRunnerSetCmds("PortChannel717").empty());
    }

    TEST_F(TeamMgrRunnerUpdateTest, testFailedRecreateReaddsMembersOnRetry)
    {
        swss::Table cfg_lag_member_table(m_config_db.get(), CFG_LAG_MEMBER_TABLE_NAME);
        cfg_lag_member_table.set("PortChannel715|Ethernet0", { { "NULL", "NULL" } });
        createLag("PortChannel715", { { "admin_status", "up" },
                                      { "mtu", "9100" } });

        // teamd and the netdev are gone, and teamd fails to start again.
        mockMissingLinks.insert("PortChannel715");
        mock_teamd_start_fail = true;
        updateLag("PortChannel715", { { "admin_status", "up" },
                                      { "mtu", "9100" },
                                      { "min_links", "2" } });
        EXPECT_FALSE(findTeamdStartCmd("PortChannel715").empty());

        mockMissingLinks.clear();
        mock_teamd_start_fail = false;
        mockCallArgs.clear();
        m_teammgr->doTask();

        std::string start = findTeamdStartCmd("PortChannel715");
        ASSERT_FALSE(start.empty());
        EXPECT_NE(start.find("\"min_ports\":2"), std::string::npos);
        bool saw_member_add = false;
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find("port add \"Ethernet0\"") != std::string::npos)
            {
                saw_member_add = true;
            }
        }
        EXPECT_TRUE(saw_member_add);
    }
}
