#include "gtest/gtest.h"

#include "mock_table.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#define private public
#include "stpmgr.h"
#undef private

using namespace std;
using namespace swss;

namespace
{

struct IpcMsg
{
    int msg_type;
    unsigned int msg_len;
    L2_PROTO_MODE proto_mode;
    vector<uint8_t> data;
};

int bindDgram(const char *path)
{
    unlink(path);

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0)
    {
        return -1;
    }

    sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
    {
        close(fd);
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
    {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return fd;
}

} // namespace

class StpMgrTest : public ::testing::Test
{
protected:
    shared_ptr<DBConnector> m_cfgDb;
    shared_ptr<DBConnector> m_appDb;
    shared_ptr<DBConnector> m_stateDb;
    unique_ptr<StpMgr> m_mgr;
    int m_stpdFd;

    StpMgrTest()
        : m_stpdFd(-1)
    {
    }

    void SetUp() override
    {
        ::testing_db::reset();

        m_cfgDb = make_shared<DBConnector>("CONFIG_DB", 0);
        m_appDb = make_shared<DBConnector>("APPL_DB", 0);
        m_stateDb = make_shared<DBConnector>("STATE_DB", 0);

        vector<TableConnector> tables = {
            {m_cfgDb.get(), CFG_STP_GLOBAL_TABLE_NAME},
            {m_cfgDb.get(), CFG_STP_VLAN_TABLE_NAME},
            {m_cfgDb.get(), CFG_STP_VLAN_PORT_TABLE_NAME},
            {m_cfgDb.get(), CFG_STP_PORT_TABLE_NAME},
            {m_cfgDb.get(), CFG_LAG_MEMBER_TABLE_NAME},
            {m_cfgDb.get(), CFG_VLAN_TABLE_NAME},
            {m_cfgDb.get(), CFG_VLAN_MEMBER_TABLE_NAME},
            {m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME},
            {m_cfgDb.get(), "STP_MST"},
            {m_cfgDb.get(), "STP_MST_INST"},
            {m_cfgDb.get(), "STP_MST_PORT"},
        };

        m_mgr.reset(new StpMgr(m_cfgDb.get(), m_appDb.get(), m_stateDb.get(), tables));
        m_mgr->macAddress = MacAddress("00:11:22:33:44:55");

        m_stpdFd = bindDgram(STPD_SOCK_NAME);
        ASSERT_GE(m_stpdFd, 0) << "bind " << STPD_SOCK_NAME << ": " << strerror(errno);

        m_mgr->ipcInitStpd();
        ASSERT_GE(m_mgr->stpd_fd, 0) << "stpmgrd socket was not created";
    }

    void TearDown() override
    {
        if (m_mgr && m_mgr->stpd_fd >= 0)
        {
            close(m_mgr->stpd_fd);
            m_mgr->stpd_fd = -1;
        }
        m_mgr.reset();

        if (m_stpdFd >= 0)
        {
            close(m_stpdFd);
            m_stpdFd = -1;
        }
        unlink(STPD_SOCK_NAME);
        unlink(STPMGRD_SOCK_NAME);
    }

    vector<IpcMsg> recvAll()
    {
        vector<IpcMsg> msgs;
        uint8_t buf[8192];

        while (true)
        {
            ssize_t n = recv(m_stpdFd, buf, sizeof(buf), 0);
            if (n < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    break;
                }
                ADD_FAILURE() << "recv: " << strerror(errno);
                break;
            }
            if (n == 0)
            {
                break;
            }

            const size_t hdr = offsetof(STP_IPC_MSG, data);
            EXPECT_GE(static_cast<size_t>(n), hdr);
            EXPECT_LT(static_cast<size_t>(n), sizeof(buf));
            if (static_cast<size_t>(n) < hdr)
            {
                continue;
            }

            STP_IPC_MSG ipc{};
            memcpy(&ipc, buf, hdr);
            IpcMsg msg;
            msg.msg_type = ipc.msg_type;
            msg.msg_len = ipc.msg_len;
            msg.proto_mode = ipc.proto_mode;
            msg.data.assign(buf + hdr, buf + n);
            EXPECT_EQ(msg.data.size(), msg.msg_len);
            msgs.push_back(std::move(msg));
        }
        return msgs;
    }

    void publishOp(const string &tableName, const string &key, const string &op,
                   const vector<FieldValueTuple> &fvs)
    {
        ConsumerBase *consumer = m_mgr->getConsumerBase(tableName);
        ASSERT_NE(consumer, nullptr) << tableName;
        consumer->addToSync(KeyOpFieldsValuesTuple{key, op, fvs});
        m_mgr->doTask();
    }

    void publish(const string &tableName, const string &key, const vector<FieldValueTuple> &fvs)
    {
        publishOp(tableName, key, SET_COMMAND, fvs);
    }

    struct VlanSnap
    {
        uint16_t vlan_id;
        uint8_t add;
        int8_t stp_mode;
        L2_PROTO_MODE proto_mode;
        vector<pair<string, int8_t>> ports;
    };

    vector<VlanSnap> vlanSnaps(const vector<IpcMsg> &msgs)
    {
        vector<VlanSnap> out;
        for (const auto &msg : msgs)
        {
            if (msg.msg_type != STP_MST_VLAN_PORT_LIST_CONFIG)
                continue;

            VlanSnap one;
            one.proto_mode = msg.proto_mode;
            STP_MST_VLAN_PORT_MAP hdr;
            if (msg.data.size() < sizeof(hdr))
            {
                ADD_FAILURE() << "short STP_MST_VLAN_PORT_MAP";
                continue;
            }
            memcpy(&hdr, msg.data.data(), sizeof(hdr));

            size_t need = sizeof(hdr) + static_cast<size_t>(hdr.port_count) * sizeof(PORT_LIST);
            if (msg.data.size() < need)
            {
                ADD_FAILURE() << "short VLAN port list for vlan " << hdr.vlan_id;
                continue;
            }

            one.vlan_id = hdr.vlan_id;
            one.add = hdr.add;
            one.stp_mode = hdr.stp_mode;
            for (uint16_t i = 0; i < hdr.port_count; i++)
            {
                PORT_LIST port;
                size_t off = sizeof(hdr) + static_cast<size_t>(i) * sizeof(PORT_LIST);
                memcpy(&port, msg.data.data() + off, sizeof(port));
                one.ports.emplace_back(
                    string(port.intf_name, strnlen(port.intf_name, IFNAMSIZ)),
                    port.tagging_mode);
            }
            out.push_back(std::move(one));
        }
        return out;
    }

    const VlanSnap *findVlan(const vector<VlanSnap> &all, uint16_t vlan_id)
    {
        const VlanSnap *found = nullptr;
        size_t count = 0;
        for (const auto &one : all)
        {
            if (one.vlan_id == vlan_id)
            {
                found = &one;
                count++;
            }
        }
        EXPECT_EQ(count, 1u) << "vlan " << vlan_id;
        return found;
    }

    void expectPorts(const VlanSnap &snap, const vector<pair<string, int8_t>> &ports)
    {
        EXPECT_EQ(snap.ports.size(), ports.size());
        if (snap.ports.size() != ports.size())
            return;
        for (const auto &want : ports)
        {
            bool found = false;
            for (const auto &got : snap.ports)
            {
                if (got.first == want.first && got.second == want.second)
                    found = true;
            }
            EXPECT_TRUE(found) << want.first << " mode " << static_cast<int>(want.second);
        }
    }

    Consumer *consumer(const string &tableName)
    {
        auto *found = dynamic_cast<Consumer *>(m_mgr->getConsumerBase(tableName));
        EXPECT_NE(found, nullptr) << tableName;
        return found;
    }

    void enableMode(const string &mode)
    {
        Table table(m_cfgDb.get(), CFG_STP_GLOBAL_TABLE_NAME);
        table.set("GLOBAL", {{"mode", mode}});
        ASSERT_EQ(m_mgr->addExistingData(&table), 1u);
        m_mgr->doTask();
    }

    void seedVlan100()
    {
        Table vlan(m_cfgDb.get(), CFG_VLAN_TABLE_NAME);
        vlan.set("Vlan100", {{"vlanid", "100"}});

        Table member(m_cfgDb.get(), CFG_VLAN_MEMBER_TABLE_NAME);
        member.set("Vlan100|Ethernet0", {{"tagging_mode", "tagged"}});

        Table stateVlan(m_stateDb.get(), STATE_VLAN_TABLE_NAME);
        stateVlan.set("Vlan100", {{"state", "ok"}});

        Table stateMember(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME);
        stateMember.set("Vlan100|Ethernet0", {{"tagging_mode", "tagged"}});
    }

    IpcMsg *findOne(vector<IpcMsg> &msgs, int type)
    {
        IpcMsg *found = nullptr;
        size_t count = 0;
        for (auto &msg : msgs)
        {
            if (msg.msg_type == type)
            {
                found = &msg;
                count++;
            }
        }
        EXPECT_EQ(count, 1u) << "msg type " << type;
        return found;
    }

    vector<FieldValueTuple> portRow(const string &linkType, const string &edge)
    {
        return {
            {"enabled", "true"},
            {"link_type", linkType},
            {"edge_port", edge},
            {"priority", "128"},
            {"path_cost", "200"},
        };
    }

    vector<IpcMsg> applyPort(const vector<FieldValueTuple> &stored,
                             const vector<FieldValueTuple> &notification)
    {
        Table table(m_cfgDb.get(), CFG_STP_PORT_TABLE_NAME);
        table.set("Ethernet0", stored);
        publish(CFG_STP_PORT_TABLE_NAME, "Ethernet0", notification);
        return recvAll();
    }

    bool asPort(const IpcMsg &msg, STP_PORT_CONFIG_MSG &cfg)
    {
        EXPECT_EQ(msg.proto_mode, L2_MSTP);
        if (msg.data.size() < sizeof(cfg))
        {
            return false;
        }
        memcpy(&cfg, msg.data.data(), sizeof(cfg));
        return true;
    }
};

TEST_F(StpMgrTest, MstpEnableSendsProtoModeAndExistingVlanMembers)
{
    seedVlan100();
    enableMode("mst");

    vector<IpcMsg> msgs = recvAll();
    const IpcMsg *bridge = findOne(msgs, STP_BRIDGE_CONFIG);
    const IpcMsg *vlan = findOne(msgs, STP_MST_VLAN_PORT_LIST_CONFIG);
    ASSERT_NE(bridge, nullptr);
    ASSERT_NE(vlan, nullptr);

    EXPECT_EQ(bridge->proto_mode, L2_MSTP);
    ASSERT_GE(bridge->data.size(), sizeof(STP_BRIDGE_CONFIG_MSG));
    auto *bridgeMsg = reinterpret_cast<const STP_BRIDGE_CONFIG_MSG *>(bridge->data.data());
    EXPECT_EQ(bridgeMsg->opcode, STP_SET_COMMAND);
    EXPECT_EQ(bridgeMsg->stp_mode, L2_MSTP);

    EXPECT_EQ(vlan->proto_mode, L2_MSTP);
    STP_MST_VLAN_PORT_MAP vlanMsg;
    PORT_LIST vlanPort;
    ASSERT_GE(vlan->data.size(), sizeof(vlanMsg) + sizeof(vlanPort));
    memcpy(&vlanMsg, vlan->data.data(), sizeof(vlanMsg));
    memcpy(&vlanPort, vlan->data.data() + sizeof(vlanMsg), sizeof(vlanPort));
    EXPECT_EQ(vlanMsg.vlan_id, 100);
    EXPECT_EQ(vlanMsg.port_count, 1);
    EXPECT_EQ(vlanMsg.add, 1);
    EXPECT_EQ(vlanMsg.stp_mode, L2_MSTP);
    EXPECT_STREQ(vlanPort.intf_name, "Ethernet0");
    EXPECT_EQ(vlanPort.tagging_mode, TAGGED_MODE);
}

TEST_F(StpMgrTest, MstBridgePriorityUsesInstanceMessage)
{
    enableMode("mst");
    recvAll();

    Table inst(m_cfgDb.get(), "STP_MST_INST");
    inst.set("0", {{"bridge_priority", "4096"}, {"vlan_list", "100"}});
    ASSERT_EQ(m_mgr->addExistingData(&inst), 1u);
    m_mgr->doTask();

    vector<IpcMsg> msgs = recvAll();
    const IpcMsg *found = findOne(msgs, STP_MST_INST_CONFIG);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->proto_mode, L2_MSTP);
    ASSERT_GE(found->data.size(), sizeof(STP_MST_INSTANCE_CONFIG_MSG) + sizeof(MST_INST_CONFIG_MSG));

    auto *cfg = reinterpret_cast<const STP_MST_INSTANCE_CONFIG_MSG *>(found->data.data());
    EXPECT_EQ(cfg->mst_count, 1);
    EXPECT_EQ(cfg->mst_list[0].opcode, STP_SET_COMMAND);
    EXPECT_EQ(cfg->mst_list[0].mst_id, 0);
    EXPECT_EQ(cfg->mst_list[0].priority, 4096);
    EXPECT_EQ(cfg->mst_list[0].vlan_count, 1);
    EXPECT_EQ(cfg->mst_list[0].vlan_list[0].vlan_id, 100);
}

TEST_F(StpMgrTest, LinkTypeAndEdgePortMapping)
{
    enableMode("mst");
    recvAll();

    struct Case
    {
        const char *linkType;
        LinkType expected;
    };
    const Case cases[] = {
        {"point-to-point", POINT_TO_POINT},
        {"point_to_point", POINT_TO_POINT},
        {"p2p", POINT_TO_POINT},
        {"shared", SHARED},
        {"auto", AUTO},
    };

    for (const auto &one : cases)
    {
        vector<IpcMsg> msgs = applyPort(portRow(one.linkType, "true"), portRow(one.linkType, "true"));
        IpcMsg *port = findOne(msgs, STP_PORT_CONFIG);
        ASSERT_NE(port, nullptr) << one.linkType;
        STP_PORT_CONFIG_MSG cfg;
        ASSERT_TRUE(asPort(*port, cfg));
        EXPECT_EQ(cfg.opcode, STP_SET_COMMAND);
        EXPECT_STREQ(cfg.intf_name, "Ethernet0");
        EXPECT_EQ(cfg.enabled, 1);
        EXPECT_EQ(cfg.edge_port, 1);
        EXPECT_EQ(cfg.link_type, one.expected) << one.linkType;
        EXPECT_EQ(cfg.priority, 128);
        EXPECT_EQ(cfg.path_cost, 200);
    }

    vector<FieldValueTuple> bogus = portRow("bogus", "false");
    vector<IpcMsg> rejected = applyPort(bogus, bogus);
    EXPECT_TRUE(rejected.empty());
}

TEST_F(StpMgrTest, PartialStpPortUpdateKeepsStoredFields)
{
    enableMode("mst");
    recvAll();

    vector<FieldValueTuple> stored = portRow("shared", "true");
    vector<IpcMsg> msgs = applyPort(stored, {{"edge_port", "false"}});
    IpcMsg *port = findOne(msgs, STP_PORT_CONFIG);
    ASSERT_NE(port, nullptr);
    STP_PORT_CONFIG_MSG cfg;
    ASSERT_TRUE(asPort(*port, cfg));
    EXPECT_EQ(cfg.enabled, 1);
    EXPECT_EQ(cfg.link_type, SHARED);
    EXPECT_EQ(cfg.edge_port, 1);
    EXPECT_EQ(cfg.priority, 128);
    EXPECT_EQ(cfg.path_cost, 200);

    stored = portRow("shared", "false");
    msgs = applyPort(stored, {{"edge_port", "false"}});
    port = findOne(msgs, STP_PORT_CONFIG);
    ASSERT_NE(port, nullptr);
    ASSERT_TRUE(asPort(*port, cfg));
    EXPECT_EQ(cfg.enabled, 1);
    EXPECT_EQ(cfg.link_type, SHARED);
    EXPECT_EQ(cfg.edge_port, 0);
    EXPECT_EQ(cfg.priority, 128);
    EXPECT_EQ(cfg.path_cost, 200);
}

TEST_F(StpMgrTest, PvstEnableDoesNotSendMstVlanList)
{
    seedVlan100();
    enableMode("pvst");

    vector<IpcMsg> msgs = recvAll();
    const IpcMsg *bridge = findOne(msgs, STP_BRIDGE_CONFIG);
    ASSERT_NE(bridge, nullptr);
    EXPECT_EQ(bridge->proto_mode, L2_PVSTP);
    ASSERT_GE(bridge->data.size(), sizeof(STP_BRIDGE_CONFIG_MSG));
    auto *bridgeMsg = reinterpret_cast<const STP_BRIDGE_CONFIG_MSG *>(bridge->data.data());
    EXPECT_EQ(bridgeMsg->opcode, STP_SET_COMMAND);
    EXPECT_EQ(bridgeMsg->stp_mode, L2_PVSTP);

    for (const auto &msg : msgs)
    {
        EXPECT_NE(msg.msg_type, STP_MST_VLAN_PORT_LIST_CONFIG);
    }
}

TEST_F(StpMgrTest, MstpEnablePrefersConfigMembersOverState)
{
    Table vlan(m_cfgDb.get(), CFG_VLAN_TABLE_NAME);
    vlan.set("Vlan100", {{"vlanid", "100"}});
    vlan.set("Vlan200", {{"vlanid", "200"}});

    Table member(m_cfgDb.get(), CFG_VLAN_MEMBER_TABLE_NAME);
    member.set("Vlan100|Ethernet0", {{"tagging_mode", "tagged"}});
    member.set("Vlan200|Ethernet4", {{"tagging_mode", "untagged"}});

    Table stateVlan(m_stateDb.get(), STATE_VLAN_TABLE_NAME);
    stateVlan.set("Vlan100", {{"state", "ok"}});
    stateVlan.set("Vlan400", {{"state", "ok"}});

    Table stateMember(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME);
    stateMember.set("Vlan100|Ethernet0", {{"tagging_mode", "tagged"}});
    stateMember.set("Vlan100|Ethernet4", {{"tagging_mode", "tagged"}});
    stateMember.set("Vlan400|Ethernet8", {{"tagging_mode", "tagged"}});

    enableMode("mst");

    vector<VlanSnap> snaps = vlanSnaps(recvAll());
    ASSERT_EQ(snaps.size(), 2u);

    const VlanSnap *vlan100 = findVlan(snaps, 100);
    const VlanSnap *vlan200 = findVlan(snaps, 200);
    ASSERT_NE(vlan100, nullptr);
    ASSERT_NE(vlan200, nullptr);
    EXPECT_EQ(vlan100->add, 1);
    EXPECT_EQ(vlan100->stp_mode, L2_MSTP);
    EXPECT_EQ(vlan100->proto_mode, L2_MSTP);
    expectPorts(*vlan100, {{"Ethernet0", TAGGED_MODE}});
    EXPECT_EQ(vlan200->add, 1);
    expectPorts(*vlan200, {{"Ethernet4", UNTAGGED_MODE}});
    for (const auto &one : snaps)
        EXPECT_NE(one.vlan_id, 400);
}

TEST_F(StpMgrTest, MstpEnableUsesStateWhenConfigHasNoMembers)
{
    Table stateVlan(m_stateDb.get(), STATE_VLAN_TABLE_NAME);
    stateVlan.set("Vlan100", {{"state", "ok"}});

    Table stateMember(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME);
    stateMember.set("Vlan100|Ethernet8", {{"tagging_mode", "tagged"}});

    enableMode("mst");

    vector<VlanSnap> snaps = vlanSnaps(recvAll());
    ASSERT_EQ(snaps.size(), 1u);
    const VlanSnap *vlan100 = findVlan(snaps, 100);
    ASSERT_NE(vlan100, nullptr);
    EXPECT_EQ(vlan100->add, 1);
    EXPECT_EQ(vlan100->proto_mode, L2_MSTP);
    expectPorts(*vlan100, {{"Ethernet8", TAGGED_MODE}});
}

TEST_F(StpMgrTest, MstpEnableUsesStateMembersForVlanWithNoConfigMembers)
{
    Table vlan(m_cfgDb.get(), CFG_VLAN_TABLE_NAME);
    vlan.set("Vlan200", {{"vlanid", "200"}});

    Table stateMember(m_stateDb.get(), STATE_VLAN_MEMBER_TABLE_NAME);
    stateMember.set("Vlan200|Ethernet8", {{"tagging_mode", "untagged"}});

    enableMode("mst");

    vector<VlanSnap> snaps = vlanSnaps(recvAll());
    ASSERT_EQ(snaps.size(), 1u);
    const VlanSnap *vlan200 = findVlan(snaps, 200);
    ASSERT_NE(vlan200, nullptr);
    EXPECT_EQ(vlan200->add, 1);
    expectPorts(*vlan200, {{"Ethernet8", UNTAGGED_MODE}});
}

TEST_F(StpMgrTest, CfgVlanMemberAddAndDeleteWhileMstpEnabled)
{
    enableMode("mst");
    recvAll();

    Table member(m_cfgDb.get(), CFG_VLAN_MEMBER_TABLE_NAME);
    member.set("Vlan300|Ethernet12", {{"tagging_mode", "tagged"}});
    publish(CFG_VLAN_MEMBER_TABLE_NAME, "Vlan300|Ethernet12", {{"tagging_mode", "tagged"}});

    vector<VlanSnap> added = vlanSnaps(recvAll());
    ASSERT_EQ(added.size(), 1u);
    ASSERT_NE(findVlan(added, 300), nullptr);
    EXPECT_EQ(added[0].add, 1);
    EXPECT_EQ(added[0].proto_mode, L2_MSTP);
    expectPorts(added[0], {{"Ethernet12", TAGGED_MODE}});

    publishOp(CFG_VLAN_MEMBER_TABLE_NAME, "Vlan300|Ethernet12", DEL_COMMAND, {});
    vector<VlanSnap> removed = vlanSnaps(recvAll());
    ASSERT_EQ(removed.size(), 1u);
    EXPECT_EQ(removed[0].vlan_id, 300);
    EXPECT_EQ(removed[0].add, 0);
    expectPorts(removed[0], {{"Ethernet12", TAGGED_MODE}});
}

TEST_F(StpMgrTest, CfgVlanMemberIgnoredWhenNotMstp)
{
    enableMode("pvst");
    recvAll();

    publish(CFG_VLAN_MEMBER_TABLE_NAME, "Vlan100|Ethernet0", {{"tagging_mode", "tagged"}});

    vector<IpcMsg> msgs = recvAll();
    EXPECT_TRUE(vlanSnaps(msgs).empty());
    Consumer *cfg = consumer(CFG_VLAN_MEMBER_TABLE_NAME);
    ASSERT_NE(cfg, nullptr);
    EXPECT_TRUE(cfg->m_toSync.empty());
}

TEST_F(StpMgrTest, CfgVlanMemberRetriesUntilTaggingModeIsKnown)
{
    enableMode("mst");
    recvAll();

    Consumer *cfg = consumer(CFG_VLAN_MEMBER_TABLE_NAME);
    ASSERT_NE(cfg, nullptr);
    cfg->addToSync(KeyOpFieldsValuesTuple{"Vlan300|Ethernet12", SET_COMMAND, {}});
    m_mgr->doTask();

    EXPECT_TRUE(vlanSnaps(recvAll()).empty());
    EXPECT_FALSE(cfg->m_toSync.empty());

    Table member(m_cfgDb.get(), CFG_VLAN_MEMBER_TABLE_NAME);
    member.set("Vlan300|Ethernet12", {{"tagging_mode", "untagged"}});
    m_mgr->doTask();

    vector<VlanSnap> snaps = vlanSnaps(recvAll());
    ASSERT_EQ(snaps.size(), 1u);
    EXPECT_EQ(snaps[0].vlan_id, 300);
    EXPECT_EQ(snaps[0].add, 1);
    expectPorts(snaps[0], {{"Ethernet12", UNTAGGED_MODE}});
    EXPECT_TRUE(cfg->m_toSync.empty());
}

TEST_F(StpMgrTest, StateVlanMemberRetriesUntilConfigModeIsKnown)
{
    enableMode("mst");
    recvAll();

    Consumer *state = consumer(STATE_VLAN_MEMBER_TABLE_NAME);
    ASSERT_NE(state, nullptr);
    state->addToSync(KeyOpFieldsValuesTuple{"Vlan100|Ethernet0", SET_COMMAND, {}});
    m_mgr->doTask();

    EXPECT_TRUE(vlanSnaps(recvAll()).empty());
    EXPECT_FALSE(state->m_toSync.empty());

    Table member(m_cfgDb.get(), CFG_VLAN_MEMBER_TABLE_NAME);
    member.set("Vlan100|Ethernet0", {{"tagging_mode", "untagged"}});
    m_mgr->doTask();

    vector<VlanSnap> snaps = vlanSnaps(recvAll());
    ASSERT_EQ(snaps.size(), 1u);
    EXPECT_EQ(snaps[0].vlan_id, 100);
    EXPECT_EQ(snaps[0].add, 1);
    EXPECT_EQ(snaps[0].proto_mode, L2_MSTP);
    expectPorts(snaps[0], {{"Ethernet0", UNTAGGED_MODE}});
    EXPECT_TRUE(state->m_toSync.empty());
}

TEST_F(StpMgrTest, PortEnableSendsConfigMembershipFirst)
{
    enableMode("mst");
    recvAll();

    Table member(m_cfgDb.get(), CFG_VLAN_MEMBER_TABLE_NAME);
    member.set("Vlan100|Ethernet0", {{"tagging_mode", "tagged"}});
    member.set("Vlan200|Ethernet0", {{"tagging_mode", "untagged"}});

    vector<IpcMsg> msgs = applyPort(portRow("shared", "true"), portRow("shared", "true"));

    int portIdx = -1;
    vector<int> vlanIdx;
    for (size_t i = 0; i < msgs.size(); i++)
    {
        if (msgs[i].msg_type == STP_PORT_CONFIG)
            portIdx = static_cast<int>(i);
        if (msgs[i].msg_type == STP_MST_VLAN_PORT_LIST_CONFIG)
            vlanIdx.push_back(static_cast<int>(i));
    }

    ASSERT_EQ(vlanIdx.size(), 2u);
    ASSERT_GE(portIdx, 0);
    for (int idx : vlanIdx)
        EXPECT_LT(idx, portIdx);

    vector<VlanSnap> snaps = vlanSnaps(msgs);
    const VlanSnap *vlan100 = findVlan(snaps, 100);
    const VlanSnap *vlan200 = findVlan(snaps, 200);
    ASSERT_NE(vlan100, nullptr);
    ASSERT_NE(vlan200, nullptr);
    EXPECT_EQ(vlan100->add, 1);
    EXPECT_EQ(vlan200->add, 1);
    expectPorts(*vlan100, {{"Ethernet0", TAGGED_MODE}});
    expectPorts(*vlan200, {{"Ethernet0", UNTAGGED_MODE}});

    IpcMsg *port = findOne(msgs, STP_PORT_CONFIG);
    ASSERT_NE(port, nullptr);
    STP_PORT_CONFIG_MSG cfg;
    ASSERT_TRUE(asPort(*port, cfg));
    EXPECT_EQ(cfg.enabled, 1);
    EXPECT_EQ(cfg.link_type, SHARED);
}

TEST_F(StpMgrTest, CfgVlanMemberSkipsEmptyPortChannel)
{
    enableMode("mst");
    recvAll();

    publish(CFG_VLAN_MEMBER_TABLE_NAME, "Vlan100|PortChannel0001", {{"tagging_mode", "tagged"}});

    EXPECT_TRUE(vlanSnaps(recvAll()).empty());
    Consumer *cfg = consumer(CFG_VLAN_MEMBER_TABLE_NAME);
    ASSERT_NE(cfg, nullptr);
    EXPECT_TRUE(cfg->m_toSync.empty());
}
