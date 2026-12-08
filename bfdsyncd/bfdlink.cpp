#include <string.h>
#include <errno.h>
#include <system_error>
#include "logger.h"
#include "converter.h"
#include "netmsg.h"
#include "netdispatcher.h"
#include "bfdsyncd/bfdlink.h"
#include <unistd.h>

#include <cstdio>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <array>

#include <arpa/inet.h>

using namespace std;
using namespace swss;

namespace {

struct PipeDeleter
{
    void operator()(FILE *file) const
    {
        if (file != nullptr)
        {
            pclose(file);
        }
    }
};

static bool parseUint32Field(const std::string &field, const std::string &value, uint32_t &out)
{
    try
    {
        out = to_uint<uint32_t>(value);
        return true;
    }
    catch (const std::exception &e)
    {
        SWSS_LOG_ERROR("Invalid %s value '%s': %s", field.c_str(), value.c_str(), e.what());
        return false;
    }
}

static bool parseStateDbKey(const std::string &k, std::string &vrf, std::string &intf, std::string &ip)
{
    size_t pos1 = k.find('|');
    if (pos1 == std::string::npos)
    {
        return false;
    }

    vrf = k.substr(0, pos1);
    std::string rest = k.substr(pos1 + 1);
    size_t pos2 = rest.find('|');
    if (pos2 == std::string::npos)
    {
        return false;
    }

    intf = rest.substr(0, pos2);
    ip = rest.substr(pos2 + 1);
    return !vrf.empty() && !intf.empty() && !ip.empty();
}

} // namespace
static const char *bfd_dplane_messagetype2str(enum bfddp_message_type bmt)
{
	switch (bmt) {
	case ECHO_REQUEST:
		return "ECHO_REQUEST";
	case ECHO_REPLY:
		return "ECHO_REPLY";
	case DP_ADD_SESSION:
		return "DP_ADD_SESSION";
	case DP_DELETE_SESSION:
		return "DP_DELETE_SESSION";
	case BFD_STATE_CHANGE:
		return "BFD_STATE_CHANGE";
	case DP_REQUEST_SESSION_COUNTERS:
		return "DP_REQUEST_SESSION_COUNTERS";
	case BFD_SESSION_COUNTERS:
		return "BFD_SESSION_COUNTERS";
	default:
		return "UNKNOWN";
	}
}

BfdLink::BfdLink(DBConnector *db, DBConnector *stateDb, unsigned short port, int debug) :
    m_debug(debug),
    m_bufSize(BFD_MAX_MSG_LEN * 10),
    m_messageBuffer(NULL),
    m_pos(0),
    m_connected(false),
    m_server_up(false),
    m_bfdTable(db, APP_BFD_SESSION_TABLE_NAME),
    m_bfdStateTable(stateDb, STATE_BFD_SESSION_TABLE_NAME)
{
    struct sockaddr_in addr;
    int true_val = 1;

    m_server_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_server_socket < 0)
        throw system_error(errno, system_category()); // LCOV_EXCL_LINE: socket() failure not reproducible deterministically in vstest

    if (setsockopt(m_server_socket, SOL_SOCKET, SO_REUSEADDR, &true_val,
                   sizeof(true_val)) < 0)
    {
        // LCOV_EXCL_START: setsockopt() failure on a freshly created socket is not
        // reproducible deterministically in the test environment.
        close(m_server_socket);
        throw system_error(errno, system_category());
        // LCOV_EXCL_STOP
    }

    if (setsockopt(m_server_socket, SOL_SOCKET, SO_KEEPALIVE, &true_val,
                   sizeof(true_val)) < 0)
    {
        // LCOV_EXCL_START: setsockopt() failure on a freshly created socket is not
        // reproducible deterministically in the test environment.
        close(m_server_socket);
        throw system_error(errno, system_category());
        // LCOV_EXCL_STOP
    }

    memset (&addr, 0, sizeof (addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(m_server_socket, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        // LCOV_EXCL_START: bind() failure on a fresh socket is not reproducible
        // deterministically in the test environment.
        close(m_server_socket);
        throw system_error(errno, system_category());
        // LCOV_EXCL_STOP
    }

    if (listen(m_server_socket, 2) != 0)
    {
        // LCOV_EXCL_START: listen() failure right after a successful bind() is not
        // reproducible deterministically in the test environment.
        close(m_server_socket);
        throw system_error(errno, system_category());
        // LCOV_EXCL_STOP
    }

    m_server_up = true;
    m_messageBuffer = new char[m_bufSize];
    m_sendBuffer = new char[m_bufSize];
}

BfdLink::~BfdLink()
{
    delete[] m_messageBuffer;
    delete[] m_sendBuffer;
    if (m_connected)
        close(m_connection_socket);
    if (m_server_up)
        close(m_server_socket);
}

std::string BfdLink::exec(const char* cmd) {
    std::array<char, 128> buffer;
    std::string result;
    std::unique_ptr<FILE, PipeDeleter> pipe(popen(cmd, "r"));
    if (!pipe) {
        throw std::runtime_error("popen() failed!"); // LCOV_EXCL_LINE: popen() failure not reproducible deterministically
    }
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe.get()) != nullptr) {
        result += buffer.data();
    }
    return result;
}


bool BfdLink::sendmsg(uint16_t msglen) {
    size_t sent = 0;
    while (sent != msglen)
    {
        auto rc = ::send(m_connection_socket, m_sendBuffer + sent, msglen - sent, 0);
        if (rc == -1)
        {
            // LCOV_EXCL_START: send() failure on a healthy connected loopback socket is
            // not reproducible deterministically in the test environment.
            SWSS_LOG_ERROR("Failed to send BFD state or counter message: %s", strerror(errno));
            return false;
            // LCOV_EXCL_STOP
        }
        sent += rc;
    }
    return true;
}

void BfdLink::accept()
{
    struct sockaddr_in client_addr;

    /* Ref: man 3 accept */
    /* address_len argument, on input, specifies the length of the supplied sockaddr structure */
    socklen_t client_len = sizeof(struct sockaddr_in);

    m_connection_socket = ::accept(m_server_socket, (struct sockaddr *)&client_addr,
                                   &client_len);
    if (m_connection_socket < 0)
        throw system_error(errno, system_category()); // LCOV_EXCL_LINE: accept() failure not reproducible deterministically

    m_connected = true;
    SWSS_LOG_WARN("New connection accepted from: %s\n", inet_ntoa(client_addr.sin_addr));
}

int BfdLink::getFd()
{
    return m_connection_socket;
}

unsigned short BfdLink::getServerPort() const
{
    struct sockaddr_in addr = {};
    socklen_t len = sizeof(addr);
    if (getsockname(m_server_socket, (struct sockaddr *)&addr, &len) < 0)
        return 0; // LCOV_EXCL_LINE: getsockname() failure on a live listening socket is not reproducible
    return ntohs(addr.sin_port);
}

static size_t hexdump_append(char *dst, size_t cap, size_t off, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static size_t hexdump_append(char *dst, size_t cap, size_t off, const char *fmt, ...)
{
    if (off >= cap)
    {
        return cap - 1; // LCOV_EXCL_LINE: a hexdump row always fits in the line buffer
    }

    va_list args;
    va_start(args, fmt);
    int wrote = vsnprintf(dst + off, cap - off, fmt, args);
    va_end(args);
    if (wrote < 0 || static_cast<size_t>(wrote) >= cap - off)
    {
        return cap - 1; // LCOV_EXCL_LINE: formatted hexdump fields always fit the line buffer
    }
    return off + static_cast<size_t>(wrote);
}

void BfdLink::hexdump(void *ptr, int buflen)
{
    unsigned char *buf = static_cast<unsigned char *>(ptr);
    /* Each row holds an offset, sixteen hex bytes, and sixteen characters. */
    char line[128];

    for (int i = 0; i < buflen; i += 16)
    {
        size_t off = 0;
        off = hexdump_append(line, sizeof(line), off, "%06x: ", i);
        for (int j = 0; j < 16; j++)
        {
            if (i + j < buflen)
                off = hexdump_append(line, sizeof(line), off, "%02x ", buf[i + j]);
            else
                off = hexdump_append(line, sizeof(line), off, "   ");
        }
        off = hexdump_append(line, sizeof(line), off, " ");
        for (int j = 0; j < 16; j++)
        {
            if (i + j < buflen)
            {
                unsigned char ch = buf[i + j];
                off = hexdump_append(line, sizeof(line), off, "%c", isprint(ch) ? ch : '.');
            }
        }
        hexdump_append(line, sizeof(line), off, "\n");
        SWSS_LOG_INFO("%s", line);
    }
}

uint64_t BfdLink::readData()
{
    bfd_msg_hdr_t *hdr;
    size_t msg_len;
    size_t start = 0, left;
    ssize_t read;

    SWSS_LOG_INFO("Received BFD DP message. m_bufSize %d, pos %d", m_bufSize, m_pos);
    read = ::read(m_connection_socket, m_messageBuffer + m_pos, m_bufSize - m_pos);
    if (read == 0)
    {
        SWSS_LOG_ERROR("read BFD DP message, read=0");
        throw BfdConnectionClosedException();
    }
    if (read < 0)
    {
        // LCOV_EXCL_START: read() failure on a healthy connected loopback socket is
        // not reproducible deterministically in the test environment.
        SWSS_LOG_ERROR("read BFD DP message, read<0");
        throw system_error(errno, system_category());
        // LCOV_EXCL_STOP
    }

    if (m_debug) 
    {
        this->hexdump(m_messageBuffer, (int)read);
    }

    m_pos+= (uint32_t)read;
    SWSS_LOG_INFO("updated pos %d", m_pos);

    /* Check for complete messages */
    while (true)
    {
        hdr = reinterpret_cast<bfd_msg_hdr_t *>(static_cast<void *>(m_messageBuffer + start));
        left = m_pos - start;
        if (left < BFD_MSG_HDR_LEN)
            break;

        msg_len = bfd_msg_len(hdr);
        if (left < msg_len)
        {
            break;
        }

        if (!bfd_msg_ok(hdr))
        {
            SWSS_LOG_ERROR("Invalid BFD DP message header, dropping %zu buffered bytes", m_pos - start);
            start = m_pos;
            break;
        }

        this->handleBfdDpMessage(start);
 
        start += msg_len;
    }

    memmove(m_messageBuffer, m_messageBuffer + start, m_pos - start);
    if (m_pos > start)
    {
        m_pos = m_pos - (uint32_t)start;
    } 
    else
    {
        m_pos = 0;
    }
    return 0;
}

void BfdLink::handleBfdDpMessage(size_t start)
{
    bfddp_message *bmp;
    bfddp_message bm ={};
    size_t msg_len;
    uint32_t flags;
    uint32_t lid;
    uint32_t rx_int;
    uint32_t tx_int;
    string  bfdkey = "";
    string  bfdkey_map = "";
    bool add = true;
    bool multihop = true;
    char dst_addr[INET6_ADDRSTRLEN];
    char src_addr[INET6_ADDRSTRLEN];

    bmp = reinterpret_cast<bfddp_message *>(static_cast<void *>(m_messageBuffer+start));

    auto type = ntohs(bmp->header.type);
    msg_len = bfd_msg_len(&bmp->header);

    if (!bfd_msg_ok(&bmp->header))
    {
        SWSS_LOG_ERROR("received an invalid BFD DP message, ver %d, type %s, msg_len %zu", bmp->header.version, bfd_dplane_messagetype2str((bfddp_message_type)type), msg_len);
        return;
    }

    SWSS_LOG_INFO("bfd dp message, ver %d, type %s, msg_len %zu", bmp->header.version, bfd_dplane_messagetype2str((bfddp_message_type)type), msg_len);

    if ((type != DP_ADD_SESSION) && (type != DP_DELETE_SESSION) && (type != DP_REQUEST_SESSION_COUNTERS))
    {
        // LCOV_EXCL_START: unreachable - bfd_msg_ok() above already rejects any type other
        // than these three, so this redundant defensive check can never be true.
        SWSS_LOG_ERROR("BFD_DP supports DP_ADD_SESSION/DP_DELETE_SESSION/DP_REQUEST_SESSION_COUNTERS type only, received message type %s", bfd_dplane_messagetype2str((bfddp_message_type)type));
        return;
        // LCOV_EXCL_STOP
    }

    /* bm is zero-initialized; copy only the validated bytes for this message
     * type so a short message (e.g. a 12-byte counter request) never reads
     * past the end of the receive buffer. */
    memcpy(&bm, bmp, msg_len);

    /* HW offload does not support counters, return 0 for counters here */
    if (type == DP_REQUEST_SESSION_COUNTERS)
    {
        struct bfddp_message msg = {};
        uint16_t msglen = sizeof(msg.header) + sizeof(msg.data.session_counters);

        /* Message header. don't need to do hton for the data from bm. for the counters, need htobe64*/
        msg.header.version = BFD_DP_VERSION;
        msg.header.length = htons(msglen);
        msg.header.type = htons(BFD_SESSION_COUNTERS);
        msg.header.id = bm.header.id;
        msg.data.session_counters.lid = bm.data.counters_req.lid;
        msg.data.session_counters.control_input_packets = htobe64(0);
        msg.data.session_counters.control_output_packets = htobe64(0);
        msg.data.session_counters.echo_input_packets = htobe64(0);
        msg.data.session_counters.echo_output_packets = htobe64(0);

        memcpy(m_sendBuffer, &msg, msglen);

        SWSS_LOG_INFO("BFD_SESSION_COUNTERS send counters to bfdd, id %d, lid %u",  ntohs(msg.header.id), ntohl(msg.data.session_counters.lid));

        sendmsg(msglen);
        return;
    }

    bm.header.type = type;
    bm.header.length = (uint16_t)msg_len;

    flags=ntohl(bmp->data.session.flags);
    bm.data.session.flags = flags;

    multihop = flags & SESSION_MULTIHOP;
    if (flags & SESSION_IPV6) 
    {
        struct in6_addr v6;
        v6 = bm.data.session.src;
        if (inet_ntop(AF_INET6, &v6, src_addr, sizeof(src_addr)) == NULL) {
            // LCOV_EXCL_START: unreachable - src was just copied from a valid in6_addr, so
            // inet_ntop() formatting it back to a string cannot fail.
            SWSS_LOG_ERROR("Invalid src ip6 address");
            return;
            // LCOV_EXCL_STOP
        }
        v6 = bm.data.session.dst;
        if (inet_ntop(AF_INET6, &v6, dst_addr, sizeof(dst_addr)) == NULL) {
            // LCOV_EXCL_START: unreachable - dst was just copied from a valid in6_addr, so
            // inet_ntop() formatting it back to a string cannot fail.
            SWSS_LOG_ERROR("Invalid dst ip6 address");
            return;
            // LCOV_EXCL_STOP
        }
    }
    else
    {
        sprintf(src_addr, "%s", inet_ntoa(*(struct in_addr *)&bmp->data.session.src));
        sprintf(dst_addr, "%s", inet_ntoa(*(struct in_addr *)&bmp->data.session.dst));
    }

    bfdkey = string("default:default:")+string(dst_addr);
    bfdkey_map = string("default|default|")+string(dst_addr);

    if (bm.header.type == DP_ADD_SESSION) {
        std::map<std::string, bfddp_message>::iterator it;
        SWSS_LOG_INFO("bfd session lookup key %s ", bfdkey_map.c_str());
        it = m_key2bfd.find(bfdkey_map);
        if (it != m_key2bfd.end())
        {
            /* FRR signals administrative shutdown via DP_ADD_SESSION with
             * SESSION_SHUTDOWN set, not via DP_DELETE_SESSION. Handle this
             * explicitly before the generic duplicate check below: otherwise
             * this would be treated as an unchanged duplicate and
             * bfdStateUpdate() would echo back the (possibly stale) "Up"
             * state cached in STATE_DB, undoing the peer's administrative
             * shutdown. */
            if (flags & SESSION_SHUTDOWN)
            {
                SWSS_LOG_NOTICE("bfd session key %s administratively shutdown by peer, reporting down to bfdd", bfdkey_map.c_str());
                /* Keep the cached entry's timing fields in the same
                 * host-byte-order convention used everywhere else (see the
                 * ntohl() conversion below this block), so later duplicate
                 * detection on this cached entry stays correct. */
                it->second.data.session = bm.data.session;
                it->second.data.session.min_rx = ntohl(bmp->data.session.min_rx);
                it->second.data.session.min_tx = ntohl(bmp->data.session.min_tx);
                sendBfdSessionState(it->second.data.session, STATE_ADMINDOWN);
                return;
            }

            /* check if there is any timing parameter change. return if not */
            bool changed = false;
            if (it->second.data.session.min_rx != ntohl(bmp->data.session.min_rx))
            {
                changed = true;
            }
            if (it->second.data.session.min_tx != ntohl(bmp->data.session.min_tx))
            {
                changed = true;
            };
            if (it->second.data.session.detect_mult != bmp->data.session.detect_mult)
            {
                changed = true;
            };
            if (changed) {
                SWSS_LOG_WARN("bfd session key %s is already created, parameter changed, delete and recreate it.", bfdkey_map.c_str());
                m_bfdTable.del(bfdkey);
                m_key2bfd.erase(bfdkey_map);
                /* the symptom observed that redis eliminates consecutive del and add transaction sometime, get wrong result. need to wait to make sure deletion done */
                usleep(100000);
            }
            else
            {
                SWSS_LOG_WARN("bfd session key %s is already created, ignore duplicated creation.", bfdkey_map.c_str());
                /* in the case of duplicated creation, update lid here and update bfd state from redis state db to bfdd */
                it->second.data.session.lid = bm.data.session.lid;
                bfdStateUpdate(bfdkey_map);
                return;
            }
        }
    }

    lid = bm.data.session.lid;
    SWSS_LOG_INFO("add key %s local discriminator 0x%08x to lookup table", bfdkey.c_str(), lid);

    bm.data.session.min_rx = ntohl(bmp->data.session.min_rx);
    bm.data.session.min_tx = ntohl(bmp->data.session.min_tx);

    rx_int = ntohl(bmp->data.session.min_rx)/1000;
    tx_int = ntohl(bmp->data.session.min_tx)/1000;

    vector<FieldValueTuple> fvVector;
    FieldValueTuple mh("multihop", multihop?"true":"false");
    fvVector.push_back(mh);

    FieldValueTuple la("local_addr", src_addr);
    fvVector.push_back(la);

    /* let bfdorch use default value if the following parameters are not provided */
    if (rx_int != 0) 
    {
        FieldValueTuple rx("rx_interval", to_string(rx_int));
        fvVector.push_back(rx);
    }
    if (tx_int != 0) 
    {
        FieldValueTuple tx("tx_interval", to_string(tx_int));
        fvVector.push_back(tx);
    }
    if (bm.data.session.detect_mult != 0)
    {
        FieldValueTuple detect_mult("multiplier", to_string(bm.data.session.detect_mult));
        fvVector.push_back(detect_mult);
    }


    if (bm.header.type == DP_ADD_SESSION) 
    {
        m_key2bfd[bfdkey_map] = bm;

        /* in the case of bgp container restart, 
         * bgp creates bfd session again but bfdorch does not create bfd session again, 
         * update bfd state from redis state db to bfdd here
         */
        bfdStateUpdate(bfdkey_map);

        m_bfdTable.set(bfdkey, fvVector);
        SWSS_LOG_INFO("add key %s  to appl DB", bfdkey.c_str());
    }
    else if (bm.header.type == DP_DELETE_SESSION)
    {
        m_bfdTable.del(bfdkey);
        m_key2bfd.erase(bfdkey_map);
        add = false;
        SWSS_LOG_INFO("delete key %s from appl DB", bfdkey.c_str());
    }

    SWSS_LOG_NOTICE("BfdTable op %s key: %s local_addr:%s multihop:%s rx_interval:%d tx_interval:%d",
                   add?"add":"del", bfdkey.c_str(), src_addr, multihop?"true":"false", rx_int, tx_int);
    if (m_debug) 
    {
        this->bfdDebugMessage(&bm);
    }

}

void BfdLink::bfdDebugMessage(struct bfddp_message *bm)
{
    uint32_t flags;

    SWSS_LOG_INFO("ver %d", bm->header.version);
    SWSS_LOG_INFO("type %s", bfd_dplane_messagetype2str((bfddp_message_type)bm->header.type));

    flags=bm->data.session.flags;
    SWSS_LOG_INFO("flag 0x%08x", flags);
    SWSS_LOG_INFO("local discriminator 0x%08x", bm->data.session.lid);
    SWSS_LOG_INFO("ttl %d", bm->data.session.ttl);
    SWSS_LOG_INFO("detect_mult %d", bm->data.session.detect_mult);
    SWSS_LOG_INFO("rx_interval %d", bm->data.session.min_rx);
    SWSS_LOG_INFO("tx_interval %d", bm->data.session.min_tx);
    SWSS_LOG_INFO("multihop %d", flags & SESSION_MULTIHOP);

    if (flags & SESSION_IPV6) 
    {
        struct in6_addr v6;
        char str[INET6_ADDRSTRLEN];

        v6 = bm->data.session.src;
        if (inet_ntop(AF_INET6, &v6, str, sizeof(str)) != NULL) {
            SWSS_LOG_INFO("src %s", str);
        }
        else
        {
            /* unreachable - src is a valid in6_addr, so formatting it back to a string cannot fail */
            SWSS_LOG_ERROR("Invalid src ip6 address"); // LCOV_EXCL_LINE
        }
        v6 = bm->data.session.dst;
        if (inet_ntop(AF_INET6, &v6, str, sizeof(str)) != NULL) {
            SWSS_LOG_INFO("dst %s", str);
        }
        else
        {
            /* unreachable - dst is a valid in6_addr, so formatting it back to a string cannot fail */
            SWSS_LOG_ERROR("Invalid dst ip6 address"); // LCOV_EXCL_LINE
        }
    }
    else
    {
        SWSS_LOG_INFO("src %s", inet_ntoa(*(struct in_addr *)&bm->data.session.src));
        SWSS_LOG_INFO("dst %s", inet_ntoa(*(struct in_addr *)&bm->data.session.dst));
    }

}

void BfdLink::sendBfdSessionState(const struct bfddp_session &session, uint8_t state)
{
    struct bfddp_message msg = {};
    uint16_t msglen = sizeof(msg.header) + sizeof(msg.data.state);

    /* Message header. */
    msg.header.version = BFD_DP_VERSION;
    msg.header.length = htons(msglen);
    msg.header.type = htons(BFD_STATE_CHANGE);

    /* Message payload. */
    msg.data.state.lid = session.lid;
    msg.data.state.state = state;

    if (msglen > m_bufSize)
    {
        /* should not be reached here */
        SWSS_LOG_THROW("Message length %d is greater than the send buffer size %d", msglen, m_bufSize); // LCOV_EXCL_LINE
    }

    memcpy(m_sendBuffer, &msg, msglen);
    sendmsg(msglen);
}

void BfdLink::bfdStateUpdate(std::string key)
{
    std::vector<swss::FieldValueTuple> fvs;
    m_bfdStateTable.get(key, fvs);
    for (auto fv: fvs)
    {
        if (fvField(fv) == "state")
        {
            SWSS_LOG_INFO("key %s found in state db, update state %s to bfdd", key.c_str(), string(fvValue(fv)).c_str());
            handleBfdStateUpdate(key, fvs);
            break;
        }
    }
}

bool BfdLink::handleBfdStateUpdate(std::string k, const std::vector<swss::FieldValueTuple> &fvs)
{
    struct in_addr inaddr;
    struct in6_addr in6addr;
    char buf6[INET6_ADDRSTRLEN];

    std::string key;
    std::string vrf;
    std::string intf;
    std::string ip;
    if (!parseStateDbKey(k, vrf, intf, ip))
    {
        SWSS_LOG_ERROR("invalid state db key format: %s", k.c_str());
        return false;
    }

    if (inet_pton(AF_INET6, ip.c_str(), &in6addr) == 1) /* success! */
    {
        if (inet_ntop(AF_INET6, &in6addr, buf6, sizeof(buf6)) != NULL)
        {
            key = vrf + string("|") + intf + string("|") + string(buf6);
        }
        else
        {
            /* unreachable - in6addr was just successfully produced by inet_pton() above,
             * so formatting it back to a string cannot fail. */
            SWSS_LOG_ERROR("inet_ntop error, ipv6 address %s ", ip.c_str()); // LCOV_EXCL_LINE
            return false; // LCOV_EXCL_LINE
        }
    }
    else if (inet_pton(AF_INET, ip.c_str(), &inaddr) == 1) /* success! */
    {
        key = k;
    }
    else
    {
        SWSS_LOG_ERROR("invalid ip address:  %s ", ip.c_str());
        return false;
    }
    std::map<std::string, bfddp_message>::iterator it;
    SWSS_LOG_INFO("lookup key %s ", key.c_str());
    it = m_key2bfd.find(key);
    if (it == m_key2bfd.end())
    {
        SWSS_LOG_INFO("key %s not found", key.c_str());
        return false;
    }
    auto session = it->second.data.session;

    struct bfddp_message msg = {};
    uint16_t msglen = sizeof(msg.header) + sizeof(msg.data.state);
    uint8_t state = STATE_DOWN;

    /* Message header. */
    msg.header.version = BFD_DP_VERSION;
    msg.header.length = htons(msglen);
    msg.header.type = htons(BFD_STATE_CHANGE);
    
    /* Message payload. */

    /* HW local_discriminator is different from frr/bfd local discriminator, do not use local discriminator from state db */
    msg.data.state.lid = session.lid;

    for (const auto& fv: fvs)
    {
        const auto& field = fvField(fv);
        const auto& value = fvValue(fv);
        if (field == "state")
        {
            if (value == "Up")
            {
                state = STATE_UP;
            }
            else if (value == "Down")
            {
                state = STATE_DOWN;
            }
        }
        /* Remote discriminator. */
        if (field == "remote_discriminator")
        {
            uint32_t rid = 0;
            if (!parseUint32Field(field, value, rid))
            {
                return false;
            }
            msg.data.state.rid = htonl(rid);
            SWSS_LOG_INFO("remote_discriminator %u ", rid);
        }
        /* Remote minimum receive interval. */
        if (field == "remote_min_rx")
        {
            uint32_t rx = 0;
            if (!parseUint32Field(field, value, rx))
            {
                return false;
            }
            msg.data.state.required_rx = htonl(rx);
            SWSS_LOG_INFO("remote_min_rx %u ", rx);
        }
        /* Remote minimum desired transmission interval. */
        if (field == "remote_min_tx")
        {
            uint32_t tx = 0;
            if (!parseUint32Field(field, value, tx))
            {
                return false;
            }
            msg.data.state.desired_tx = htonl(tx);
            SWSS_LOG_INFO("remote_min_tx %u ", tx);
        }
        /* Remote detection multiplier. */
        if (field == "remote_multiplier")
        {
            uint32_t multiplier = 0;
            if (!parseUint32Field(field, value, multiplier))
            {
                return false;
            }
            if (multiplier > UINT8_MAX)
            {
                SWSS_LOG_ERROR("remote_multiplier value %u exceeds uint8_t range", multiplier);
                return false;
            }
            msg.data.state.detection_multiplier = static_cast<uint8_t>(multiplier);
            SWSS_LOG_INFO("remote_multiplier %u", msg.data.state.detection_multiplier );
        }

    }
    msg.data.state.state = state;
    SWSS_LOG_INFO("lookup key %s, state %d ", key.c_str(), state);

    if (msglen > m_bufSize)
    {
        /* should no be reached here */
        SWSS_LOG_THROW("Message length %d is greater than the send buffer size %d", msglen, m_bufSize); // LCOV_EXCL_LINE
    }

    memcpy(m_sendBuffer, &msg, msglen);

    return sendmsg(msglen);

}
