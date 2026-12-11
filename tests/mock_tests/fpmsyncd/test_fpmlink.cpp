#include "fpmsyncd/fpmlink.h"

#include <swss/netdispatcher.h>

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <fcntl.h>

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace swss;

using ::testing::_;

class FpmLinkLifecycleTest : public ::testing::Test
{
public:
    void TearDown() override
    {
        if (m_client >= 0)
        {
            close(m_client);
        }
    }

    int connectClient()
    {
        m_client = socket(AF_INET, SOCK_STREAM, 0);
        if (m_client < 0)
        {
            return -1;
        }

        // Bound peer reads so a missing close fails instead of hanging the test.
        timeval timeout{1, 0};
        if (setsockopt(m_client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
        {
            return -1;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(FPM_DEFAULT_PORT);
        return connect(m_client, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    }

    DBConnector m_db{"APPL_DB", 0};
    RedisPipeline m_pipeline{&m_db, 1};
    RouteSync m_routeSync{&m_pipeline};
    int m_client = -1;
};

TEST_F(FpmLinkLifecycleTest, TeardownClosesAcceptedSocketAcrossReconnects)
{
    for (int attempt = 0; attempt < 5; ++attempt)
    {
        int accepted;
        {
            FpmLink fpm(&m_routeSync);
            ASSERT_EQ(connectClient(), 0);
            fpm.accept();
            accepted = fpm.getFd();
            ASSERT_GE(fcntl(accepted, F_GETFD), 0);
        }

        errno = 0;
        EXPECT_EQ(fcntl(accepted, F_GETFD), -1);
        EXPECT_EQ(errno, EBADF);
        char byte;
        EXPECT_EQ(recv(m_client, &byte, sizeof(byte), 0), 0);
        EXPECT_EQ(close(m_client), 0);
        m_client = -1;
    }
}

TEST_F(FpmLinkLifecycleTest, PeerEofTeardownClosesAcceptedSocket)
{
    int accepted;
    {
        FpmLink fpm(&m_routeSync);
        ASSERT_EQ(connectClient(), 0);
        fpm.accept();
        accepted = fpm.getFd();
        ASSERT_EQ(shutdown(m_client, SHUT_WR), 0);
        EXPECT_THROW(fpm.readData(), FpmLink::FpmConnectionClosedException);
    }

    errno = 0;
    EXPECT_EQ(fcntl(accepted, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    char byte;
    EXPECT_EQ(recv(m_client, &byte, sizeof(byte), 0), 0);
}

TEST_F(FpmLinkLifecycleTest, RejectedReplayClosesSessionAndNextConnectionCanReplay)
{
    {
        FpmLink fpm(&m_routeSync);
        ASSERT_EQ(connectClient(), 0);
        fpm.accept();
        struct { fpm_msg_hdr_t fpm; nlmsghdr header; evpn_backup_nhg_msg binding; } bad{};
        bad.fpm = {FPM_PROTO_VERSION, FPM_MSG_TYPE_NETLINK, htons(sizeof(bad))};
        bad.header.nlmsg_type = RTM_FPM_ADD_EVPN_ES_BACKUP_NHG;
        bad.header.nlmsg_len = NLMSG_LENGTH(sizeof(bad.binding));
        bad.binding = {0, 0x80000001u}; // Invalid interface rejects the snapshot.
        ASSERT_EQ(::send(m_client, &bad, sizeof(bad), 0), static_cast<ssize_t>(sizeof(bad)));
        EXPECT_NO_THROW(fpm.readData());
        struct { fpm_msg_hdr_t fpm; nlmsghdr header; } marker{};
        marker.fpm = {FPM_PROTO_VERSION, FPM_MSG_TYPE_NETLINK, htons(sizeof(marker))};
        marker.header.nlmsg_type = RTM_FPM_EVPN_MH_REPLAY_DONE;
        marker.header.nlmsg_len = NLMSG_LENGTH(0);
        ASSERT_EQ(::send(m_client, &marker, sizeof(marker), 0), static_cast<ssize_t>(sizeof(marker)));
        EXPECT_THROW(fpm.readData(), FpmLink::FpmConnectionClosedException);
    }
    char byte;
    EXPECT_EQ(recv(m_client, &byte, sizeof(byte), 0), 0);
    close(m_client); m_client = -1;
    FpmLink next(&m_routeSync);
    ASSERT_EQ(connectClient(), 0);
    next.accept();
    struct { fpm_msg_hdr_t fpm; nlmsghdr header; } marker{};
    marker.fpm = {FPM_PROTO_VERSION, FPM_MSG_TYPE_NETLINK, htons(sizeof(marker))};
    marker.header.nlmsg_type = RTM_FPM_EVPN_MH_REPLAY_DONE;
    marker.header.nlmsg_len = NLMSG_LENGTH(0);
    ASSERT_EQ(::send(m_client, &marker, sizeof(marker), 0), static_cast<ssize_t>(sizeof(marker)));
    EXPECT_NO_THROW(next.readData());
}

class MockMsgHandler : public NetMsg
{
public:
    MOCK_METHOD2(onMsg, void(int, nl_object*));
};

class FpmLinkTest : public ::testing::Test
{
public:
    void SetUp() override
    {
        NetDispatcher::getInstance().registerMessageHandler(RTM_NEWROUTE, &m_mock);
        NetDispatcher::getInstance().registerMessageHandler(RTM_DELROUTE, &m_mock);
    }

    void TearDown() override
    {
        NetDispatcher::getInstance().unregisterMessageHandler(RTM_NEWROUTE);
        NetDispatcher::getInstance().unregisterMessageHandler(RTM_DELROUTE);
    }

    DBConnector m_db{"APPL_DB", 0};
    RedisPipeline m_pipeline{&m_db, 1};
    RouteSync m_routeSync{&m_pipeline};
    FpmLink m_fpm{&m_routeSync};
    MockMsgHandler m_mock;
};

TEST_F(FpmLinkTest, SingleNlMessageInFpmMessage)
{
    // Single FPM message containing single RTM_NEWROUTE
    alignas(fpm_msg_hdr_t) unsigned char fpmMsgBuffer[] = {
        0x01, 0x01, 0x00, 0x40, 0x3C, 0x00, 0x00, 0x00, 0x18, 0x00, 0x01, 0x05, 0x00, 0x00, 0x00, 0x00, 0xE0,
        0x12, 0x6F, 0xC4, 0x02, 0x18, 0x00, 0x00, 0xFE, 0x02, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00,
        0x01, 0x00, 0x01, 0x01, 0x01, 0x00, 0x08, 0x00, 0x06, 0x00, 0x14, 0x00, 0x00, 0x00, 0x08, 0x00, 0x05,
        0x00, 0xAC, 0x1E, 0x38, 0xA6, 0x08, 0x00, 0x04, 0x00, 0x06, 0x00, 0x00, 0x00
    };

    EXPECT_CALL(m_mock, onMsg(_, _)).Times(1);

    m_fpm.processFpmMessage(reinterpret_cast<fpm_msg_hdr_t*>(static_cast<void*>(fpmMsgBuffer)));
}

TEST_F(FpmLinkTest, TwoNlMessagesInFpmMessage)
{
    // Single FPM message containing RTM_DELROUTE and RTM_NEWROUTE
    alignas(fpm_msg_hdr_t) unsigned char fpmMsgBuffer[] = {
        0x01, 0x01, 0x00, 0x6C, 0x2C, 0x00, 0x00, 0x00, 0x19, 0x00, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0xE0, 0x12,
        0x6F, 0xC4, 0x02, 0x18, 0x00, 0x00, 0xFE, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x01, 0x00,
        0x01, 0x01, 0x01, 0x00, 0x08, 0x00, 0x06, 0x00, 0x14, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x00, 0x00, 0x18, 0x00,
        0x01, 0x05, 0x00, 0x00, 0x00, 0x00, 0xE0, 0x12, 0x6F, 0xC4, 0x02, 0x18, 0x00, 0x00, 0xFE, 0x02, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x01, 0x00, 0x01, 0x01, 0x01, 0x00, 0x08, 0x00, 0x06, 0x00, 0x14, 0x00,
        0x00, 0x00, 0x08, 0x00, 0x05, 0x00, 0xAC, 0x1E, 0x38, 0xA7, 0x08, 0x00, 0x04, 0x00, 0x06, 0x00, 0x00, 0x00
    };

    EXPECT_CALL(m_mock, onMsg(_, _)).Times(2);

    m_fpm.processFpmMessage(reinterpret_cast<fpm_msg_hdr_t*>(static_cast<void*>(fpmMsgBuffer)));
}


static volatile sig_atomic_t gSigpipeRaised = 0;

static void onSigpipe(int)
{
    gSigpipeRaised = 1;
}

/*
 * A zebra that disconnects leaves fpmsyncd writing to a closed connection. That has to
 * be a failed send, not a SIGPIPE that stops the daemon.
 */
TEST_F(FpmLinkTest, SendToClosedPeerFailsWithoutSigpipe)
{
    struct sigaction catcher{}, saved{};
    catcher.sa_handler = onSigpipe;
    ASSERT_EQ(sigaction(SIGPIPE, &catcher, &saved), 0);
    gSigpipeRaised = 0;

    int client = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(client, 0);
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(FPM_DEFAULT_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(connect(client, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)), 0);
    m_fpm.accept();
    close(client);

    struct nlmsghdr nl_hdr{};
    nl_hdr.nlmsg_len = NLMSG_LENGTH(0);

    /* The first send can still be queued, and the first one after the peer's reset fails
     * with ECONNRESET; the sends after that are the ones that meet EPIPE. */
    int failures = 0;
    for (int i = 0; i < 100 && failures < 3; i++)
    {
        if (!m_fpm.send(&nl_hdr))
        {
            failures++;
        }
        else
        {
            usleep(10000);
        }
    }

    sigaction(SIGPIPE, &saved, nullptr);
    EXPECT_EQ(failures, 3);
    EXPECT_EQ(gSigpipeRaised, 0);
}
