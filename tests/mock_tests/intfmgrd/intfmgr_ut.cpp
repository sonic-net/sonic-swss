#include "gtest/gtest.h"
#include <chrono>
#include <iostream>
#include <fstream>
#include <unistd.h>
#include <sys/stat.h>
#include "../mock_table.h"
#include "warm_restart.h"
#include "macaddress.h"
#define private public
#include "intfmgr.h"
#undef private

extern int (*callback)(const std::string &cmd, std::string &stdout);
extern std::vector<std::string> mockCallArgs;
extern swss::MacAddress gMacAddress;
extern swss::MacAddress gSagMacAddress;

bool Ethernet0IPv6Set = false;
bool FailBridgeFdbCommand = false;
static bool FailIpv6Recovery = false;
static bool FailSubIntfMtu = false;
static bool SubIntfIpv6Enabled = false;

int cb(const std::string &cmd, std::string &stdout){
    mockCallArgs.push_back(cmd);
    if (cmd == "sysctl -w net/ipv6/conf/\"Ethernet0\"/disable_ipv6=0") Ethernet0IPv6Set = true;
    else if (cmd.find("/sbin/ip -6 address \"add\"") == 0) {
        return Ethernet0IPv6Set ? 0 : 2;
    }
    else if (cmd.find("/sbin/ip -6 address \"replace\"") == 0) {
        const bool disabledSubIntf = cmd.find("dev \"Po1.10\"") != std::string::npos && !SubIntfIpv6Enabled;
        return FailIpv6Recovery || disabledSubIntf ? 2 : 0;
    }
    else if (cmd == "/sbin/ip link set \"Po1.10\" mtu \"9100\""){
        return FailSubIntfMtu ? 2 : 0;
    }
    else if (cmd == "sysctl -w net/ipv6/conf/\"Po1.10\"/disable_ipv6=0"){
        SubIntfIpv6Enabled = true;
    }
    else if (cmd == "/sbin/ip link set \"Ethernet64.10\" \"up\""){
        return 1;
    }
    else if (cmd.find("/sbin/ip address show ") == 0) {
        stdout = "0\n";
        return 0;
    }
    else if (cmd.find("bridge fdb") == 0) {
        return FailBridgeFdbCommand ? 1 : 0;
    }
    else {
        return 0;
    }
    return 0;
}

// Test Fixture
namespace intfmgr_ut
{
    struct IntfMgrTest : public ::testing::Test
    {
        std::shared_ptr<swss::DBConnector> m_config_db;
        std::shared_ptr<swss::DBConnector> m_app_db;
        std::shared_ptr<swss::DBConnector> m_state_db;
        std::vector<std::string> cfg_intf_tables;

        virtual void SetUp() override
        {
            testing_db::reset();
            m_config_db = std::make_shared<swss::DBConnector>("CONFIG_DB", 0);
            m_app_db = std::make_shared<swss::DBConnector>("APPL_DB", 0);
            m_state_db = std::make_shared<swss::DBConnector>("STATE_DB", 0);

            swss::WarmStart::initialize("intfmgrd", "swss");

            std::vector<std::string> tables = {
                CFG_INTF_TABLE_NAME,
                CFG_LAG_INTF_TABLE_NAME,
                CFG_VLAN_INTF_TABLE_NAME,
                CFG_LOOPBACK_INTERFACE_TABLE_NAME,
                CFG_VLAN_SUB_INTF_TABLE_NAME,
                CFG_VOQ_INBAND_INTERFACE_TABLE_NAME,
            };
            cfg_intf_tables = tables;
            mockCallArgs.clear();
            callback = cb;
            FailBridgeFdbCommand = false;
            FailIpv6Recovery = false;
            FailSubIntfMtu = false;
            SubIntfIpv6Enabled = false;
        }

        static ::Consumer *findConsumer(swss::IntfMgr &intfmgr, const std::string &table)
        {
            return dynamic_cast<::Consumer *>(intfmgr.getConsumerBase(table));
        }
    };

    static bool commandWasIssued(const std::string &needle)
    {
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find(needle) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    static bool getFieldValue(const std::vector<swss::FieldValueTuple> &values,
                              const std::string &field,
                              std::string &value)
    {
        for (const auto &fv : values)
        {
            if (fvField(fv) == field)
            {
                value = fvValue(fv);
                return true;
            }
        }
        return false;
    }

    TEST_F(IntfMgrTest, LinkLocalModeDisableMatchesExactInterfaceAlias)
    {
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        intfmgr.m_statePortTable.set("Ethernet4", {{"state", "ok"}});
        intfmgr.m_stateIntfTable.set("Ethernet4", {{"vrf", ""}});

        EXPECT_TRUE(intfmgr.doIntfGeneralTask(
            {"Ethernet4"}, {{"ipv6_use_link_local_only", "enable"}}, SET_COMMAND));
        intfmgr.m_neighTable.set("Ethernet4:fe80::1", {{"neigh", "00:11:22:33:44:55"}});
        intfmgr.m_neighTable.set("Ethernet40:fe80::2", {{"neigh", "00:11:22:33:44:66"}});
        intfmgr.m_neighTable.set("Ethernet4:2001:db8::1", {{"neigh", "00:11:22:33:44:77"}});

        mockCallArgs.clear();
        EXPECT_TRUE(intfmgr.doIntfGeneralTask(
            {"Ethernet4"}, {{"ipv6_use_link_local_only", "disable"}}, SET_COMMAND));

        EXPECT_TRUE(commandWasIssued("neigh del dev Ethernet4 fe80::1"));
        EXPECT_FALSE(commandWasIssued("neigh del dev Ethernet40 fe80::2"));
        EXPECT_FALSE(commandWasIssued("2001:db8::1"));
    }

    TEST_F(IntfMgrTest, testSettingIpv6Flag){
        Ethernet0IPv6Set = false;
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        /* Set portStateTable */
        std::vector<swss::FieldValueTuple> values;
        values.emplace_back("state", "ok");
        intfmgr.m_statePortTable.set("Ethernet0", values, "SET", "");
        /* Set m_stateIntfTable */
        values.clear();
        values.emplace_back("vrf", "");
        intfmgr.m_stateIntfTable.set("Ethernet0", values, "SET", "");
        intfmgr.doIntfAddrTask("Ethernet0", "2001::8/64", SET_COMMAND);
        int ip_cmd_called = 0;
        for (auto cmd : mockCallArgs){
            if (cmd.find("/sbin/ip -6 address \"add\"") == 0){
                ip_cmd_called++;
            }
        }
        ASSERT_EQ(ip_cmd_called, 2);
    }

    TEST_F(IntfMgrTest, testNoSettingIpv6Flag){
        Ethernet0IPv6Set = true; // Assuming it is already set by SDK
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        /* Set portStateTable */
        std::vector<swss::FieldValueTuple> values;
        values.emplace_back("state", "ok");
        intfmgr.m_statePortTable.set("Ethernet0", values, "SET", "");
        /* Set m_stateIntfTable */
        values.clear();
        values.emplace_back("vrf", "");
        intfmgr.m_stateIntfTable.set("Ethernet0", values, "SET", "");
        intfmgr.doIntfAddrTask("Ethernet0", "2001::8/64", SET_COMMAND);
        int ip_cmd_called = 0;
        for (auto cmd : mockCallArgs){
            if (cmd.find("/sbin/ip -6 address \"add\"") == 0){
                ip_cmd_called++;
            }
        }
        ASSERT_EQ(ip_cmd_called, 1);
    }

    //This test except no runtime error when the set admin status command failed
    //and the subinterface has not ok status (for example not existing subinterface)
    TEST_F(IntfMgrTest, testSetAdminStatusFailToNotOkSubInt){
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        intfmgr.setHostSubIntfAdminStatus("Ethernet64.10", "up", "up");
    }

    //This test except runtime error when the set admin status command failed
    //and the subinterface has ok status
    TEST_F(IntfMgrTest, testSetAdminStatusFailToOkSubInt){
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        /* Set portStateTable */
        std::vector<swss::FieldValueTuple> values;
        values.emplace_back("state", "ok");
        intfmgr.m_statePortTable.set("Ethernet64.10", values, "SET", "");
        EXPECT_THROW(intfmgr.setHostSubIntfAdminStatus("Ethernet64.10", "up", "up"), std::runtime_error);
    }

    TEST_F(IntfMgrTest, testReplayLLIpv6AddressOnAdminUp){
        Ethernet0IPv6Set = true;
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);

        /* Set portStateTable and stateIntfTable so doIntfAddrTask proceeds */
        std::vector<swss::FieldValueTuple> values;
        values.emplace_back("state", "ok");
        intfmgr.m_statePortTable.set("Ethernet0", values, "SET", "");
        values.clear();
        values.emplace_back("vrf", "");
        intfmgr.m_stateIntfTable.set("Ethernet0", values, "SET", "");

        intfmgr.doIntfAddrTask("Ethernet0", "fe80::1/64", SET_COMMAND);
        intfmgr.doIntfAddrTask("Ethernet0", "2001::8/64", SET_COMMAND);
        intfmgr.doIntfAddrTask("Ethernet0", "10.0.0.1/31", SET_COMMAND);

        mockCallArgs.clear();

        /* Simulate admin up by calling doPortTableTask */
        std::vector<swss::FieldValueTuple> portData;
        portData.emplace_back("admin_status", "up");
        intfmgr.doPortTableTask("Ethernet0", portData, "SET");

        /* Verify that only IPv6 link-local address add was called */
        int ipv6_ll_add_called = 0;
        int ipv6_global_add_called = 0;
        int ipv4_add_called = 0;
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find("/sbin/ip -6 address \"add\"") != std::string::npos &&
                cmd.find("fe80::1/64") != std::string::npos)
            {
                ipv6_ll_add_called++;
            }
            if (cmd.find("/sbin/ip -6 address \"add\"") != std::string::npos &&
                cmd.find("2001::8/64") != std::string::npos)
            {
                ipv6_global_add_called++;
            }
            if (cmd.find("/sbin/ip address \"add\"") != std::string::npos &&
                cmd.find("10.0.0.1/31") != std::string::npos)
            {
                ipv4_add_called++;
            }
        }
        ASSERT_EQ(ipv6_ll_add_called, 1);
        ASSERT_EQ(ipv6_global_add_called, 0);
        ASSERT_EQ(ipv4_add_called, 0);

        /* Now delete the link-local address and verify it is no longer replayed */
        intfmgr.doIntfAddrTask("Ethernet0", "fe80::1/64", DEL_COMMAND);
        ASSERT_EQ(intfmgr.m_intfLLAddresses.count("Ethernet0"), 0u);

        mockCallArgs.clear();
        intfmgr.doPortTableTask("Ethernet0", portData, "SET");

        ipv6_ll_add_called = 0;
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find("/sbin/ip -6 address \"add\"") != std::string::npos &&
                cmd.find("fe80::1/64") != std::string::npos)
            {
                ipv6_ll_add_called++;
            }
        }
        ASSERT_EQ(ipv6_ll_add_called, 0);
    }

    TEST_F(IntfMgrTest, testNoReplayLLOnAdminDown){
        Ethernet0IPv6Set = true;
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);

        /* Set portStateTable and stateIntfTable so doIntfAddrTask proceeds */
        std::vector<swss::FieldValueTuple> values;
        values.emplace_back("state", "ok");
        intfmgr.m_statePortTable.set("Ethernet0", values, "SET", "");
        values.clear();
        values.emplace_back("vrf", "");
        intfmgr.m_stateIntfTable.set("Ethernet0", values, "SET", "");

        intfmgr.doIntfAddrTask("Ethernet0", "fe80::1/64", SET_COMMAND);

        mockCallArgs.clear();

        /* Simulate admin down — should NOT trigger replay */
        std::vector<swss::FieldValueTuple> portData;
        portData.emplace_back("admin_status", "down");
        intfmgr.doPortTableTask("Ethernet0", portData, "SET");

        int ipv6_add_called = 0;
        for (const auto &cmd : mockCallArgs)
        {
            if (cmd.find("/sbin/ip -6 address \"add\"") != std::string::npos)
            {
                ipv6_add_called++;
            }
        }
        ASSERT_EQ(ipv6_add_called, 0);
    }

    TEST_F(IntfMgrTest, RestoreIpv6AfterCoalescedPortMtuUpdates)
    {
        swss::Table cfgIntfTable(m_config_db.get(), CFG_INTF_TABLE_NAME);
        cfgIntfTable.set("Ethernet0|2001:db8::1/64", {{"NULL", "NULL"}});
        cfgIntfTable.set("Ethernet0|192.0.2.1/24", {{"NULL", "NULL"}});
        cfgIntfTable.set("Ethernet4|2001:db8::2/64", {{"NULL", "NULL"}});
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        auto *consumer = findConsumer(intfmgr, STATE_PORT_TABLE_NAME);
        ASSERT_NE(consumer, nullptr);
        intfmgr.m_statePortTable.set("Ethernet0", {{"state", "ok"}});
        intfmgr.m_stateIntfTable.set("Ethernet0", {{"vrf", ""}});
        mockCallArgs.clear();
        testing_db::resetOperationCounters();

        consumer->addToSync({"Ethernet0", SET_COMMAND, {{"mtu", "1279"}}});
        intfmgr.doTask(*consumer);
        EXPECT_TRUE(mockCallArgs.empty());

        // The consumer delivers only the final MTU after merging both SETs.
        consumer->addToSync({"Ethernet0", SET_COMMAND, {{"mtu", "1279"}}});
        consumer->addToSync({"Ethernet0", SET_COMMAND, {{"mtu", "1280"}}});
        ASSERT_EQ(consumer->m_toSync.size(), 1u);
        intfmgr.doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
        ASSERT_EQ(mockCallArgs.size(), 1u);
        EXPECT_TRUE(commandWasIssued("/sbin/ip -6 address \"replace\" \"2001:db8::1/64\""));
        EXPECT_TRUE(commandWasIssued("dev \"Ethernet0\""));
        EXPECT_EQ(testing_db::getTableGetCount(CFG_INTF_TABLE_NAME), 1u);

        // portsyncd includes the same MTU in each carrier-only notification.
        for (const auto *status : {"down", "up"})
        {
            const std::vector<swss::FieldValueTuple> fields = {
                {"state", "ok"}, {"netdev_oper_status", status}, {"admin_status", "up"}, {"mtu", "1280"}};
            intfmgr.m_statePortTable.set("Ethernet0", fields);
            consumer->addToSync({"Ethernet0", SET_COMMAND, fields});
            intfmgr.doTask(*consumer);
        }
        EXPECT_EQ(testing_db::getTableGetCount(CFG_INTF_TABLE_NAME), 3u);
        for (const auto &table : {CFG_INTF_TABLE_NAME, CFG_LAG_INTF_TABLE_NAME,
                                  CFG_VLAN_SUB_INTF_TABLE_NAME, CFG_VOQ_INBAND_INTERFACE_TABLE_NAME})
        {
            EXPECT_EQ(testing_db::getTableGetKeysCount(table), 0u);
        }
    }

    TEST_F(IntfMgrTest, TimerRetriesIpv6RecoveryForQuietLag)
    {
        swss::Table cfgLagIntfTable(m_config_db.get(), CFG_LAG_INTF_TABLE_NAME);
        cfgLagIntfTable.set("PortChannel1|2001:db8::1/64", {{"NULL", "NULL"}});
        cfgLagIntfTable.set("PortChannel2|2001:db8::2/64", {{"NULL", "NULL"}});
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        auto *lagConsumer = findConsumer(intfmgr, STATE_LAG_TABLE_NAME);
        auto *portConsumer = findConsumer(intfmgr, STATE_PORT_TABLE_NAME);
        ASSERT_NE(lagConsumer, nullptr);
        ASSERT_NE(portConsumer, nullptr);
        const auto start = std::chrono::steady_clock::now();
        intfmgr.runMtuRetries(start);
        FailIpv6Recovery = true;
        for (const auto &alias : {"PortChannel1", "PortChannel2"})
        {
            intfmgr.m_stateLagTable.set(alias, {{"state", "ok"}, {"mtu", "9100"}});
            intfmgr.m_stateIntfTable.set(alias, {{"vrf", ""}});
            lagConsumer->addToSync({alias, SET_COMMAND, {{"mtu", "9100"}}});
        }
        intfmgr.doTask(*lagConsumer);
        EXPECT_TRUE(lagConsumer->m_toSync.empty());
        std::vector<swss::FieldValueTuple> row;
        EXPECT_FALSE(intfmgr.m_stateIntfTable.get("PortChannel1|2001:db8::1/64", row));

        // PortChannel2 drops below the minimum again before its next notification.
        intfmgr.m_stateLagTable.hset("PortChannel2", "mtu", "1279");
        FailIpv6Recovery = false;
        mockCallArgs.clear();
        portConsumer->addToSync({"Ethernet0", SET_COMMAND, {{"mtu", "9100"}}});
        intfmgr.doTask(*portConsumer);
        intfmgr.runMtuRetries(start + std::chrono::milliseconds(500));
        EXPECT_FALSE(intfmgr.m_stateIntfTable.get("PortChannel1|2001:db8::1/64", row));
        intfmgr.runMtuRetries(start + std::chrono::seconds(1));

        EXPECT_TRUE(intfmgr.m_pendingMtuParents.empty());
        EXPECT_TRUE(intfmgr.m_stateIntfTable.get("PortChannel1|2001:db8::1/64", row));
        EXPECT_TRUE(commandWasIssued("/sbin/ip -6 address \"replace\" \"2001:db8::1/64\""));
        EXPECT_FALSE(commandWasIssued("dev \"PortChannel2\""));
    }

    TEST_F(IntfMgrTest, RecoverParentAndHealthySiblingWhileSubinterfaceMtuRetries)
    {
        swss::Table lagTable(m_config_db.get(), CFG_LAG_INTF_TABLE_NAME);
        swss::Table subintfTable(m_config_db.get(), CFG_VLAN_SUB_INTF_TABLE_NAME);
        lagTable.set("PortChannel1|2001:db8::1/64", {{"NULL", "NULL"}});
        subintfTable.set("Po1.10|2001:db8:10::1/64", {{"NULL", "NULL"}});
        subintfTable.set("Po1.20|2001:db8:20::1/64", {{"NULL", "NULL"}});
        subintfTable.set("Po1.30|2001:db8:30::1/64", {{"NULL", "NULL"}});
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        auto *consumer = findConsumer(intfmgr, STATE_LAG_TABLE_NAME);
        ASSERT_NE(consumer, nullptr);
        auto &interfaces = intfmgr.m_mtuInterfaces["PortChannel1"];
        interfaces["Po1.10"].subIntf = {"0", "", "", true};
        interfaces["Po1.20"].subIntf = {"1200", "", "", true};
        interfaces["Po1.30"].subIntf = {"1500", "", "", true};
        for (const auto &alias : {"PortChannel1", "Po1.10", "Po1.20", "Po1.30"})
        {
            intfmgr.m_stateLagTable.set(alias, {{"state", "ok"}});
            intfmgr.m_stateIntfTable.set(alias, {{"vrf", ""}});
        }
        intfmgr.m_stateLagTable.hset("PortChannel1", "mtu", "9100");
        mockCallArgs.clear();

        FailSubIntfMtu = true;
        consumer->addToSync({"PortChannel1", SET_COMMAND, {{"mtu", "9100"}}});
        intfmgr.doTask(*consumer);
        EXPECT_TRUE(consumer->m_toSync.empty());
        EXPECT_TRUE(commandWasIssued("/sbin/ip -6 address \"replace\" \"2001:db8::1/64\""));
        EXPECT_TRUE(commandWasIssued("/sbin/ip -6 address \"replace\" \"2001:db8:30::1/64\""));
        EXPECT_FALSE(commandWasIssued("2001:db8:10::1/64"));
        EXPECT_FALSE(commandWasIssued("2001:db8:20::1/64"));

        // A failed retry while the child is unavailable keeps its MTU unpublished.
        const auto now = std::chrono::steady_clock::now();
        intfmgr.m_stateLagTable.del("Po1.10");
        mockCallArgs.clear();
        intfmgr.runMtuRetries(now);
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set \"Po1.10\" mtu \"9100\""));
        swss::Table appIntfTable(m_app_db.get(), APP_INTF_TABLE_NAME);
        std::string mtu;
        EXPECT_FALSE(appIntfTable.hget("Po1.10", "mtu", mtu));

        mockCallArgs.clear();
        FailSubIntfMtu = false;
        intfmgr.m_stateLagTable.set("Po1.10", {{"state", "ok"}});
        intfmgr.runMtuRetries(now + std::chrono::seconds(1));
        EXPECT_TRUE(intfmgr.m_pendingMtuParents.empty());
        ASSERT_TRUE(appIntfTable.hget("Po1.10", "mtu", mtu));
        EXPECT_EQ(mtu, "9100");
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set \"Po1.10\" mtu \"9100\""));
        EXPECT_TRUE(commandWasIssued("/sbin/ip -6 address \"replace\" \"2001:db8:10::1/64\""));
        EXPECT_TRUE(SubIntfIpv6Enabled);
        // The retry touches only the failed child, including its IPv6 enable and second replace.
        EXPECT_EQ(mockCallArgs.size(), 4u);
    }

    TEST_F(IntfMgrTest, RecoverIpv6InbandAddressFromConfigUpdates)
    {
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);
        auto *configConsumer = findConsumer(intfmgr, CFG_VOQ_INBAND_INTERFACE_TABLE_NAME);
        ASSERT_NE(configConsumer, nullptr);

        intfmgr.m_statePortTable.set("Ethernet-IB0", {{"state", "ok"}});
        const std::string key = "Ethernet-IB0|2001:db8::1/64";
        const std::vector<swss::FieldValueTuple> prefixFields = {{"NULL", "NULL"}};
        configConsumer->addToSync({"Ethernet-IB0", SET_COMMAND, {{"inband_type", "port"}}});
        intfmgr.m_cfgVoqInbandIntfTable.set(key, prefixFields);
        configConsumer->addToSync({key, SET_COMMAND, prefixFields});
        intfmgr.doTask(*configConsumer);
        EXPECT_TRUE(configConsumer->m_toSync.empty());

        mockCallArgs.clear();
        intfmgr.doPortTableTask("Ethernet-IB0", {{"mtu", "1280"}}, SET_COMMAND);
        EXPECT_TRUE(commandWasIssued("/sbin/ip -6 address \"replace\" \"2001:db8::1/64\""));
        EXPECT_TRUE(commandWasIssued("dev \"Ethernet-IB0\""));

        intfmgr.m_cfgVoqInbandIntfTable.del(key);
        configConsumer->addToSync({key, DEL_COMMAND, {}});
        intfmgr.doTask(*configConsumer);
        testing_db::resetOperationCounters();
        mockCallArgs.clear();
        intfmgr.doPortTableTask("Ethernet-IB0", {{"mtu", "1280"}}, SET_COMMAND);
        EXPECT_EQ(testing_db::getTableGetCount(CFG_VOQ_INBAND_INTERFACE_TABLE_NAME), 0u);
        EXPECT_TRUE(mockCallArgs.empty());
    }

    TEST_F(IntfMgrTest, testSetSagFdbEntryValidationAndBridgeCommand){
        gMacAddress = swss::MacAddress("00:11:22:33:44:55");
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);

        mockCallArgs.clear();
        intfmgr.setSagFdbEntry("update", "Vlan100", "02:03:04:05:06:07");
        intfmgr.setSagFdbEntry("replace", "Ethernet0", "02:03:04:05:06:07");
        intfmgr.setSagFdbEntry("replace", "VlanABC", "02:03:04:05:06:07");
        intfmgr.setSagFdbEntry("replace", "Vlan100", gMacAddress.to_string());
        EXPECT_TRUE(mockCallArgs.empty());

        FailBridgeFdbCommand = true;
        intfmgr.setSagFdbEntry("replace", "Vlan100", "02:03:04:05:06:07");
        ASSERT_EQ(mockCallArgs.size(), 1u);
        EXPECT_EQ(mockCallArgs[0], "bridge fdb replace 02:03:04:05:06:07 dev Bridge vlan 100 permanent");
    }

    TEST_F(IntfMgrTest, testUpdateSagMacProgramsSagVlans){
        gMacAddress = swss::MacAddress("00:11:22:33:44:55");
        gSagMacAddress = swss::MacAddress("00:aa:bb:cc:dd:ee");
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);

        intfmgr.m_cfgVlanIntfTable.set("Vlan100", {
            {"static_anycast_gateway", "true"},
            {"proxy_arp", "enabled"}
        });
        intfmgr.m_cfgVlanIntfTable.set("Vlan200", {
            {"static_anycast_gateway", "false"}
        });
        intfmgr.m_cfgVlanIntfTable.set("Vlan300|10.0.0.1/24", {
            {"static_anycast_gateway", "true"}
        });

        mockCallArgs.clear();
        intfmgr.updateSagMac("02:03:04:05:06:07");

        EXPECT_TRUE(commandWasIssued("/sbin/ip link set \"Vlan100\" down"));
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set Vlan100 address 02:03:04:05:06:07"));
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set \"Vlan100\" up"));
        EXPECT_TRUE(commandWasIssued("bridge fdb del 00:aa:bb:cc:dd:ee dev Bridge vlan 100 permanent"));
        EXPECT_TRUE(commandWasIssued("bridge fdb replace 02:03:04:05:06:07 dev Bridge vlan 100 permanent"));
        EXPECT_FALSE(commandWasIssued("Vlan200 address"));
        EXPECT_FALSE(commandWasIssued("Vlan300"));

        swss::Table appIntfTable(m_app_db.get(), APP_INTF_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        ASSERT_TRUE(appIntfTable.get("Vlan100", values));
        std::string mac;
        ASSERT_TRUE(getFieldValue(values, "mac_addr", mac));
        EXPECT_EQ(mac, "02:03:04:05:06:07");
    }

    TEST_F(IntfMgrTest, testDoSagTaskSetAndDelete){
        gMacAddress = swss::MacAddress("00:11:22:33:44:55");
        gSagMacAddress = swss::MacAddress("00:00:00:00:00:00");
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);

        intfmgr.m_cfgVlanIntfTable.set("Vlan100", {
            {"static_anycast_gateway", "true"}
        });

        const std::vector<std::string> keys = {"GLOBAL"};
        mockCallArgs.clear();
        intfmgr.doSagTask(keys, {}, SET_COMMAND);
        EXPECT_TRUE(mockCallArgs.empty());

        intfmgr.doSagTask(keys, {{"gateway_mac", "02:03:04:05:06:07"}}, SET_COMMAND);
        EXPECT_TRUE(commandWasIssued("bridge fdb replace 02:03:04:05:06:07 dev Bridge vlan 100 permanent"));

        swss::Table appSagTable(m_app_db.get(), APP_SAG_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        ASSERT_TRUE(appSagTable.get("GLOBAL", values));
        std::string mac;
        ASSERT_TRUE(getFieldValue(values, "gateway_mac", mac));
        EXPECT_EQ(mac, "02:03:04:05:06:07");

        mockCallArgs.clear();
        intfmgr.doSagTask(keys, {}, DEL_COMMAND);
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set Vlan100 address 00:11:22:33:44:55"));
        EXPECT_TRUE(commandWasIssued("bridge fdb del 02:03:04:05:06:07 dev Bridge vlan 100 permanent"));
        EXPECT_FALSE(commandWasIssued("bridge fdb replace 00:11:22:33:44:55"));
        EXPECT_FALSE(appSagTable.get("GLOBAL", values));

        intfmgr.doSagTask(keys, {}, "UNKNOWN");
    }

    TEST_F(IntfMgrTest, testDoIntfGeneralTaskStaticAnycastGateway)
    {
        gMacAddress = swss::MacAddress("00:11:22:33:44:55");
        gSagMacAddress = swss::MacAddress("00:aa:bb:cc:dd:ee");
        swss::IntfMgr intfmgr(m_config_db.get(), m_app_db.get(), m_state_db.get(), cfg_intf_tables);

        intfmgr.m_stateVlanTable.set("Vlan100", {{"state", "ok"}}, "SET", "");
        intfmgr.m_stateVlanTable.set("Vlan200", {{"state", "ok"}}, "SET", "");
        intfmgr.m_cfgSagTable.set("GLOBAL", {{"gateway_mac", "02:03:04:05:06:07"}});

        mockCallArgs.clear();
        EXPECT_TRUE(intfmgr.doIntfGeneralTask({"Vlan100"}, {{"static_anycast_gateway", "true"}}, SET_COMMAND));
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set \"Vlan100\" down"));
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set Vlan100 address 02:03:04:05:06:07"));
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set \"Vlan100\" up"));
        EXPECT_TRUE(commandWasIssued("bridge fdb replace 02:03:04:05:06:07 dev Bridge vlan 100 permanent"));
        EXPECT_TRUE(intfmgr.m_sagIntfList.at("Vlan100"));

        swss::Table appIntfTable(m_app_db.get(), APP_INTF_TABLE_NAME);
        std::vector<swss::FieldValueTuple> values;
        ASSERT_TRUE(appIntfTable.get("Vlan100", values));
        std::string mac;
        ASSERT_TRUE(getFieldValue(values, "mac_addr", mac));
        EXPECT_EQ(mac, "02:03:04:05:06:07");

        mockCallArgs.clear();
        EXPECT_TRUE(intfmgr.doIntfGeneralTask({"Vlan100"}, {}, DEL_COMMAND));
        EXPECT_TRUE(commandWasIssued("bridge fdb del 00:aa:bb:cc:dd:ee dev Bridge vlan 100 permanent"));
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set Vlan100 address 00:11:22:33:44:55"));
        EXPECT_EQ(intfmgr.m_sagIntfList.count("Vlan100"), 0u);

        mockCallArgs.clear();
        EXPECT_TRUE(intfmgr.doIntfGeneralTask({"Vlan200"}, {{"static_anycast_gateway", "false"}}, SET_COMMAND));
        EXPECT_TRUE(commandWasIssued("bridge fdb del 00:aa:bb:cc:dd:ee dev Bridge vlan 200 permanent"));
        EXPECT_TRUE(commandWasIssued("/sbin/ip link set Vlan200 address 00:11:22:33:44:55"));
        ASSERT_TRUE(appIntfTable.get("Vlan200", values));
        ASSERT_TRUE(getFieldValue(values, "mac_addr", mac));
        EXPECT_EQ(mac, swss::MacAddress().to_string());

        mockCallArgs.clear();
        EXPECT_TRUE(intfmgr.doIntfGeneralTask({"Vlan200"}, {{"static_anycast_gateway", "invalid"}}, SET_COMMAND));
        EXPECT_FALSE(commandWasIssued("bridge fdb"));
    }

}
