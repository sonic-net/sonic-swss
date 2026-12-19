#include <string.h>
#include <errno.h>
#include <system_error>
#include <memory>
#include "logger.h"
#include "netmsg.h"
#include "netdispatcher.h"
#include "fpmsyncd/fpmlink.h"

using namespace swss;
using namespace std;

void netlink_parse_rtattr(struct rtattr **tb, int max, struct rtattr *rta,
        int len)
{
    while (RTA_OK(rta, len)) 
    {
        if (rta->rta_type <= max)
        {
            tb[rta->rta_type] = rta;
        }
        else
        {
            /* FRR 7.5 is sending RTA_ENCAP with NLA_F_NESTED bit set*/
            if (rta->rta_type & NLA_F_NESTED)
            {
                int rta_type = rta->rta_type & ~NLA_F_NESTED;
                if (rta_type <= max)
                {
                   tb[rta_type] = rta;
                }
            }
        }
        rta = RTA_NEXT(rta, len);
    }
}

bool FpmLink::isRawProcessing(struct nlmsghdr *h)
{
    int len;
    short encap_type = 0;
    struct rtmsg *rtm;
    struct rtattr *tb[RTA_MAX + 1] = {0};

    rtm = (struct rtmsg *)NLMSG_DATA(h);

    if (h->nlmsg_type == RTM_NEWSRV6LOCALSID || h->nlmsg_type == RTM_DELSRV6LOCALSID)
    {
        return true;
    }

    if (h->nlmsg_type != RTM_NEWROUTE && h->nlmsg_type != RTM_DELROUTE)
    {
        /*
         * EVPN Split Horizon and DF role information are both sent using traffic
         * classifier filters for ease-of-use without needing a new magic number
         * type to be shared between FRR and FPM.
         */
        if (h->nlmsg_type == RTM_NEWTFILTER || h->nlmsg_type == RTM_DELTFILTER)
        {
            return true;
        }

        /* RTM_FPM_* private message types for EVPN MH (SHL, DF, backup NHG) */
        if (h->nlmsg_type >= RTM_FPM_FIRST && h->nlmsg_type <= RTM_FPM_LAST)
        {
            return true;
        }

        /*
         * RTM_NEWNEIGH/RTM_DELNEIGH carry both MACs and IP neighbours: a bridge
         * FDB entry (AF_BRIDGE) or an ARP/ND entry (AF_INET/AF_INET6). Only the
         * MACs come over FPM, so the address family selects them.
         */
        if (h->nlmsg_type == RTM_NEWNEIGH || h->nlmsg_type == RTM_DELNEIGH)
        {
            if (h->nlmsg_len < NLMSG_LENGTH(sizeof(struct ndmsg)))
            {
                return false;
            }

            struct ndmsg *ndm = (struct ndmsg *)NLMSG_DATA(h);
            return ndm->ndm_family == AF_BRIDGE;
        }

        return false;
    }

    len = (int)(h->nlmsg_len - NLMSG_LENGTH(sizeof(struct rtmsg)));
    if (len < 0) 
    {
        return false;
    }

    netlink_parse_rtattr(tb, RTA_MAX, RTM_RTA(rtm), len);

    if (!tb[RTA_MULTIPATH])
    {
        if (tb[RTA_ENCAP_TYPE])
        {
            encap_type = *(short *)RTA_DATA(tb[RTA_ENCAP_TYPE]);
        }
    }
    else
    {
        /* This is a multipath route */
        int len;            
        struct rtnexthop *rtnh = (struct rtnexthop *)RTA_DATA(tb[RTA_MULTIPATH]);
        len = (int)RTA_PAYLOAD(tb[RTA_MULTIPATH]);
        struct rtattr *subtb[RTA_MAX + 1];
        
        for (;;) 
        {
            if (len < (int)sizeof(*rtnh) || rtnh->rtnh_len > len)
            {
                break;
            }

            if (rtnh->rtnh_len > sizeof(*rtnh)) 
            {
                memset(subtb, 0, sizeof(subtb));
                netlink_parse_rtattr(subtb, RTA_MAX, RTNH_DATA(rtnh),
                                      (int)(rtnh->rtnh_len - sizeof(*rtnh)));
                if (subtb[RTA_ENCAP_TYPE])
                {
                    encap_type = *(uint16_t *)RTA_DATA(subtb[RTA_ENCAP_TYPE]);
                    break;
                }
            }

            if (rtnh->rtnh_len == 0)
            {
                break;
            }

            len -= NLMSG_ALIGN(rtnh->rtnh_len);
            rtnh = RTNH_NEXT(rtnh);                
        }
    }

    SWSS_LOG_INFO("Rx MsgType:%d Encap:%d", h->nlmsg_type, encap_type);

    if (encap_type > 0)
    {
        return true;
    }

    return false;
}

FpmLink::FpmLink(RouteSync *rsync, unsigned short port) :
    MSG_BATCH_SIZE(256),
    m_bufSize(FPM_MAX_MSG_LEN * MSG_BATCH_SIZE),
    m_messageBuffer(NULL),
    m_pos(0),
    m_connected(false),
    m_server_up(false),
    m_routesync(rsync)
{
    struct sockaddr_in addr = {};
    int true_val = 1;

    m_server_socket = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_server_socket < 0)
        throw system_error(errno, system_category());

    if (setsockopt(m_server_socket, SOL_SOCKET, SO_REUSEADDR, &true_val,
                   sizeof(true_val)) < 0)
    {
        close(m_server_socket);
        throw system_error(errno, system_category());
    }

    if (setsockopt(m_server_socket, SOL_SOCKET, SO_KEEPALIVE, &true_val,
                   sizeof(true_val)) < 0)
    {
        close(m_server_socket);
        throw system_error(errno, system_category());
    }

    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(m_server_socket, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        close(m_server_socket);
        throw system_error(errno, system_category());
    }

    if (listen(m_server_socket, 2) != 0)
    {
        close(m_server_socket);
        throw system_error(errno, system_category());
    }

    m_server_up = true;
    m_messageBuffer = new char[m_bufSize];
    m_sendBuffer = new char[m_bufSize];

    m_routesync->onFpmConnected(*this);
}

FpmLink::~FpmLink()
{
    m_routesync->onFpmDisconnected();

    delete[] m_messageBuffer;
    delete[] m_sendBuffer;
    if (m_connected)
        close(m_connection_socket);
    if (m_server_up)
        close(m_server_socket);
}

void FpmLink::accept()
{
    struct sockaddr_in client_addr;

    // Ref: man 3 accept
    // address_len argument, on input, specifies the length of the supplied sockaddr structure
    socklen_t client_len = sizeof(struct sockaddr_in);

    m_connection_socket = ::accept(m_server_socket, (struct sockaddr *)&client_addr,
                                   &client_len);
    if (m_connection_socket < 0)
        throw system_error(errno, system_category());

    // The destructor must close the accepted socket on connection teardown.
    m_connected = true;

    SWSS_LOG_NOTICE("New FPM connection accepted from: %s", inet_ntoa(client_addr.sin_addr));
}

int FpmLink::getFd()
{
    return m_connection_socket;
}

uint64_t FpmLink::readData()
{
    fpm_msg_hdr_t *hdr;
    size_t msg_len;
    size_t start = 0, left;
    ssize_t read;

    read = ::read(m_connection_socket, m_messageBuffer + m_pos, m_bufSize - m_pos);
    if (read == 0)
        throw FpmConnectionClosedException();
    if (read < 0)
        throw system_error(errno, system_category());
    m_pos+= (uint32_t)read;

    /* Check for complete messages */
    while (true)
    {
        hdr = reinterpret_cast<fpm_msg_hdr_t *>(static_cast<void *>(m_messageBuffer + start));
        left = m_pos - start;
        if (left < FPM_MSG_HDR_LEN)
        {
            break;
        }

        /* fpm_msg_len includes header size */
        msg_len = fpm_msg_len(hdr);
        if (left < msg_len)
        {
            break;
        }

        if (!fpm_msg_ok(hdr, left))
        {
            throw system_error(make_error_code(errc::bad_message), "Malformed FPM message received");
        }

        processFpmMessage(hdr);

        start += msg_len;
    }

    memmove(m_messageBuffer, m_messageBuffer + start, m_pos - start);
    m_pos = m_pos - (uint32_t)start;
    return 0;
}

void FpmLink::processFpmMessage(fpm_msg_hdr_t* hdr)
{
    if (!fpm_msg_hdr_ok(hdr))
    {
        SWSS_LOG_ERROR("Malformed FPM message header");
        return;
    }
    // NLMSG_OK must be bounded by the payload, excluding the FPM header.
    size_t msg_len = fpm_msg_data_len(hdr);

    if (hdr->msg_type != FPM_MSG_TYPE_NETLINK)
    {
        return;
    }
    nlmsghdr *nl_hdr = (nlmsghdr *)fpm_msg_data(hdr);

    // Validate the whole envelope before dispatch: a replay marker (or DEL)
    // must not take effect if a later message in this envelope is truncated.
    const unsigned char *cursor = static_cast<const unsigned char *>(fpm_msg_data(hdr));
    size_t remaining = msg_len;
    while (remaining)
    {
        nlmsghdr header;
        if (remaining < sizeof(header))
        {
            SWSS_LOG_ERROR("Incomplete netlink header in FPM message; reconnecting");
            throw FpmConnectionClosedException();
        }
        memcpy(&header, cursor, sizeof(header));
        if (header.nlmsg_len < NLMSG_HDRLEN || header.nlmsg_len > remaining ||
            NLMSG_ALIGN(header.nlmsg_len) > remaining)
        {
            SWSS_LOG_ERROR("Invalid netlink length in FPM message; reconnecting");
            throw FpmConnectionClosedException();
        }
        const size_t length = NLMSG_ALIGN(header.nlmsg_len);
        cursor += length;
        remaining -= length;
    }

    /* Read all netlink messages inside FPM message */
    for (; NLMSG_OK (nl_hdr, msg_len); nl_hdr = NLMSG_NEXT(nl_hdr, msg_len))
    {
        /*
         * EVPN Type5 Add Routes need to be process in Raw mode as they contain
         * RMAC, VLAN and L3VNI information.
         * Where as all other route will be using rtnl api to extract information
         * from the netlink msg.
         */
        bool isRaw = isRawProcessing(nl_hdr);

        unique_ptr<nl_msg, decltype(&nlmsg_free)> msg(nlmsg_convert(nl_hdr), nlmsg_free);
        if (msg == NULL)
        {
            throw system_error(make_error_code(errc::bad_message), "Unable to convert nlmsg");
        }

        nlmsg_set_proto(msg.get(), NETLINK_ROUTE);

        if (isRaw)
        {
            /* EVPN Type5 Add route processing */
            processRawMsg(nl_hdr);
        }
        else if(nl_hdr->nlmsg_type == RTM_NEWSRV6VPNROUTE || nl_hdr->nlmsg_type == RTM_DELSRV6VPNROUTE)
        {
            /* rtnl api dont support RTM_NEWSRV6VPNROUTE/RTM_DELSRV6VPNROUTE yet. Processing as raw message*/
            processRawMsg(nl_hdr);
        }
        else if(nl_hdr->nlmsg_type == RTM_NEWNEXTHOP || nl_hdr->nlmsg_type == RTM_DELNEXTHOP)
        {
            /* rtnl api dont support RTM_NEWNEXTHOP/RTM_DELNEXTHOP yet. Processing as raw message*/
            processRawMsg(nl_hdr);
        }
        else if(nl_hdr->nlmsg_type == RTM_NEWPICCONTEXT || nl_hdr->nlmsg_type == RTM_DELPICCONTEXT)
        {
            /* rtnl api dont support RTM_NEWPICCONTEXT/RTM_DELPICCONTEXT yet. Processing as raw message*/
            processRawMsg(nl_hdr);
        }
        else
        {
            NetDispatcher::getInstance().onNetlinkMessage(msg.get());
        }
    }
    if (msg_len != 0)
    {
        SWSS_LOG_WARN("Truncated netlink payload in FPM message: %zu bytes remain", msg_len);
    }
}

bool FpmLink::send(nlmsghdr* nl_hdr)
{
    fpm_msg_hdr_t hdr{};

    size_t len = fpm_msg_align(sizeof(hdr) + nl_hdr->nlmsg_len);

    if (len > m_bufSize)
    {
        SWSS_LOG_THROW("Message length %zu is greater than the send buffer size %d", len, m_bufSize);
    }

    hdr.version = FPM_PROTO_VERSION;
    hdr.msg_type = FPM_MSG_TYPE_NETLINK;
    hdr.msg_len = htons(static_cast<uint16_t>(len));

    memcpy(m_sendBuffer, &hdr, sizeof(hdr));
    memcpy(m_sendBuffer + sizeof(hdr), nl_hdr, nl_hdr->nlmsg_len);

    size_t sent = 0;
    while (sent != len)
    {
        /* MSG_NOSIGNAL: a zebra that has gone away gives EPIPE here, not a SIGPIPE that stops fpmsyncd. */
        auto rc = ::send(m_connection_socket, m_sendBuffer + sent, len - sent, MSG_NOSIGNAL);
        if (rc == -1)
        {
            SWSS_LOG_ERROR("Failed to send FPM message: %s", strerror(errno));
            return false;
        }
        sent += rc;
    }

    return true;
}
