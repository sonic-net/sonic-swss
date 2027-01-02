#include <iostream>
#include <memory>
#include <inttypes.h>
#include <poll.h>
#include <sys/stat.h>
#include <jemalloc/jemalloc.h>
#include "logger.h"
#include "routesync.h"
#include "select.h"
#include "selectabletimer.h"
#include "netdispatcher.h"
#include "netlink.h"
#include "notificationconsumer.h"
#include "warmRestartHelper.h"
#include "fpmsyncd/fpmlink.h"
#include "fpmsyncd/fpmsyncd.h"
#include "fpmsyncd/routesync.h"
#include "fpmsyncd/macsync.h"

#include <netlink/route/route.h>
#include <nexthopgroup/nexthopgroupfull.h>
#include <nexthopgroup/nexthopgroupfull_json.h>
#include <nexthopgroup/c-api/nexthopgroup_capi.h>

using namespace std;
using namespace swss;

const char *malloc_conf = "background_thread:true";

// gSelectTimeout specifies the maximum wait time in milliseconds (-1 == infinite)
static int gSelectTimeout;
#define INFINITE -1
#define FLUSH_TIMEOUT 500  // 500 milliseconds
static int gFlushTimeout = FLUSH_TIMEOUT;
// consider the traffic is small if pipeline contains < 500 entries
#define SMALL_TRAFFIC 500

/**
 * @brief fpmsyncd invokes redispipeline's flush with a timer
 * 
 * redispipeline would automatically flush itself when full,
 * but fpmsyncd can invoke pipeline's flush even if it's not full yet.
 * 
 * By setting gSelectTimeout, fpmsyncd controls the flush interval.
 * 
 * @param pipeline reference to the pipeline to be flushed
 */
void flushPipeline(RedisPipeline& pipeline);

/*
 * Default warm-restart timer interval for routing-stack app. To be used only if
 * no explicit value has been defined in configuration.
 */
const uint32_t DEFAULT_ROUTING_RESTART_INTERVAL = 120;


// Wait 3 seconds after detecting EOIU reached state
// TODO: support eoiu hold interval config
const uint32_t DEFAULT_EOIU_HOLD_INTERVAL = 3;

/* Kernel nexthop messages for MacSync; zebra's FPM nexthops reach RouteSync directly. */
class KernelNexthopMsg : public NetMsg
{
public:
    explicit KernelNexthopMsg(MacSync& macsync) : m_macsync(macsync) {}
    void onMsg(int, struct nl_object *) override {}
    void onMsgRaw(struct nlmsghdr *h) override { m_macsync.onKernelNexthop(h); }

private:
    MacSync& m_macsync;
};

// Check if eoiu state reached by both ipv4 and ipv6
static bool eoiuFlagsSet(Table &bgpStateTable)
{
    string value;

    bgpStateTable.hget("IPv4|eoiu", "state", value);
    if (value != "reached")
    {
        SWSS_LOG_DEBUG("IPv4|eoiu state: %s", value.c_str());
        return false;
    }
    bgpStateTable.hget("IPv6|eoiu", "state", value);
    if (value != "reached")
    {
        SWSS_LOG_DEBUG("IPv6|eoiu state: %s", value.c_str());
        return false;
    }
    SWSS_LOG_NOTICE("Warm-Restart bgp eoiu reached for both ipv4 and ipv6");
    return true;
}

int main(int argc, char **argv)
{
    swss::Logger::linkToDbNative("fpmsyncd", "NOTICE", true);

    const auto routeResponseChannelName = std::string("APPL_DB_") + APP_ROUTE_TABLE_NAME + "_RESPONSE_CHANNEL";

    DBConnector db("APPL_DB", 0, false, "", true);
    DBConnector cfgDb("CONFIG_DB", 0);
    Table deviceMetadataTable(&cfgDb, CFG_DEVICE_METADATA_TABLE_NAME);
    DBConnector applStateDb("APPL_STATE_DB", 0);
    std::unique_ptr<NotificationConsumer> routeResponseChannel;

    RedisPipeline pipeline(&db, ROUTE_SYNC_PPL_SIZE);
    RouteSync sync(&pipeline);

    DBConnector stateDb("STATE_DB", 0, false, "", true);
    Table bgpStateTable(&stateDb, STATE_BGP_TABLE_NAME);

    MacSync macsync(&pipeline, &stateDb, &cfgDb);
    sync.setMacSync(&macsync);

    NetLink netlink;

    netlink.registerGroup(RTNLGRP_LINK);
    macsync.setLinkReader([&netlink]() {
        struct pollfd pfd = {netlink.getFd(), POLLIN, 0};
        while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
        {
            netlink.readData();
        }
    });

    /* Its own socket, so routing nexthop churn does not delay link events;
     * only fpm mode reads it. NetDispatcher runs a raw handler only for a
     * type with no parsed one. */
    std::unique_ptr<NetLink> nexthopNetlink;
    KernelNexthopMsg kernelNexthop(macsync);
    if (macsync.isFpmMode())
    {
        nexthopNetlink = std::make_unique<NetLink>();
        nexthopNetlink->registerGroup(RTNLGRP_NEXTHOP);
        NetDispatcher::getInstance().registerRawMessageHandler(RTM_NEWNEXTHOP, &kernelNexthop);
        NetDispatcher::getInstance().registerRawMessageHandler(RTM_DELNEXTHOP, &kernelNexthop);
        macsync.setKernelNexthopReader([&nexthopNetlink]() {
            struct pollfd pfd = {nexthopNetlink->getFd(), POLLIN, 0};
            while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
            {
                nexthopNetlink->readData();
            }
        });
    }

    NetDispatcher::getInstance().registerMessageHandler(RTM_NEWROUTE, &sync);
    NetDispatcher::getInstance().registerMessageHandler(RTM_DELROUTE, &sync);
    NetDispatcher::getInstance().registerMessageHandler(RTM_NEWLINK, &sync);
    NetDispatcher::getInstance().registerMessageHandler(RTM_DELLINK, &sync);
    NetDispatcher::getInstance().registerMessageHandler(RTM_NEWTFILTER, &sync);
    NetDispatcher::getInstance().registerMessageHandler(RTM_DELTFILTER, &sync);

    struct stat st;
    auto routeProtoFilePath = DefaultRtProtoPath;

    if (stat(OverrideRtProtoPath, &st) == 0) {
        routeProtoFilePath = OverrideRtProtoPath;
    }

    rtnl_route_read_protocol_names(routeProtoFilePath);
    nlmsg_set_default_size(FPM_MAX_MSG_LEN);

    std::string suppressionEnabledStr;
    deviceMetadataTable.hget("localhost", "suppress-fib-pending", suppressionEnabledStr);
    if (suppressionEnabledStr == "enabled")
    {
        routeResponseChannel = std::make_unique<NotificationConsumer>(&applStateDb, routeResponseChannelName);
        sync.setSuppressionEnabled(true);
    }
    SWSS_LOG_NOTICE("FIB suppression state: %s", suppressionEnabledStr.c_str());

    std::string nhgFibEnabledStr;
    deviceMetadataTable.hget("localhost", "nhg_fib", nhgFibEnabledStr);
    if (nhgFibEnabledStr == "enabled")
    {
        sync.setNhgFibEnabled(true);
    }

    while (true)
    {
        try
        {
            FpmLink fpm(&sync);

            Select s;
            SelectableTimer warmStartTimer(timespec{0, 0});
            // Before eoiu flags detected, check them periodically. It also stop upon detection of reconciliation done.
            SelectableTimer eoiuCheckTimer(timespec{0, 0});
            // After eoiu flags are detected, start a hold timer before starting reconciliation.
            SelectableTimer eoiuHoldTimer(timespec{0, 0});
            SelectableTimer macStaleTimer(timespec{0, 0});
            SelectableTimer esDfWarmTimer(timespec{0, 0});
            SelectableTimer esDfExpiryTimer(timespec{0, 0});
           
            /*
             * Pipeline should be flushed right away to deal with state pending
             * from previous try/catch iterations.
             */
            pipeline.flush();

            cout << "Waiting for fpm-client connection..." << endl;
            fpm.accept();
            cout << "Connected!" << endl;

            macsync.onFpmConnected(fpm);

            s.addSelectable(&fpm);
            s.addSelectable(&netlink);
            if (nexthopNetlink)
            {
                s.addSelectable(nexthopNetlink.get());
            }
            s.addSelectable(macsync.getStateFdbTable());
            s.addSelectable(macsync.getEsReAddTimer());
            s.addSelectable(macsync.getNhgFlushTimer());

            if (sync.isSuppressionEnabled())
            {
                s.addSelectable(routeResponseChannel.get());
            }

            /* If warm-restart feature is enabled, execute 'restoration' logic */
            bool warmStartEnabled = sync.getWarmStartHelper().checkAndStart();
            time_t macWarmRestartTimer = 0;
            if (warmStartEnabled)
            {
                // Reconcile writes the route tables directly on this thread.
                sync.retireRouteCoalescer();

                /* Obtain warm-restart timer defined for routing application */
                time_t warmRestartIval = sync.getWarmStartHelper().getRestartTimer();
                if (!warmRestartIval)
                {
                    warmStartTimer.setInterval(timespec{DEFAULT_ROUTING_RESTART_INTERVAL, 0});
                }
                else
                {
                    warmStartTimer.setInterval(timespec{warmRestartIval, 0});
                }
                macWarmRestartTimer = warmRestartIval ? warmRestartIval : DEFAULT_ROUTING_RESTART_INTERVAL;

                /* Execute restoration instruction and kick off warm-restart timer */
                if (sync.getWarmStartHelper().runRestoration())
                {
                    warmStartTimer.start();
                    s.addSelectable(&warmStartTimer);
                    SWSS_LOG_NOTICE("Warm-Restart timer started.");
                }
                else
                {
                    /* No routes to reconcile, but the EVPN_DF_TABLE keys read at
                     * start still wait for zebra until the timer. */
                    esDfWarmTimer.setInterval(timespec{macWarmRestartTimer, 0});
                    esDfWarmTimer.start();
                    s.addSelectable(&esDfWarmTimer);
                }

                // Also start periodic eoiu check timer, first wait 5 seconds, then check every 1 second
                eoiuCheckTimer.setInterval(timespec{5, 0});
                eoiuCheckTimer.start();
                s.addSelectable(&eoiuCheckTimer);
                SWSS_LOG_NOTICE("Warm-Restart eoiuCheckTimer timer started.");
            }
            else
            {
                sync.startRouteCoalescer();
                sync.getWarmStartHelper().setState(WarmStart::WSDISABLED);

                /* The EVPN_DF_TABLE keys read at start go once zebra's DF
                 * entries have settled, as remote MACs do; see MacSync. */
                time_t dfWait = macsync.startDfKeyExpiry();
                if (dfWait)
                {
                    esDfExpiryTimer.setInterval(timespec{dfWait, 0});
                    esDfExpiryTimer.start();
                    s.addSelectable(&esDfExpiryTimer);
                }
            }

            /* In a warm start MacSync's stale rows go at the warm restart timer,
             * not at the EOIU hold, which waits only for the unicast EORs. */
            time_t macStaleWait = macsync.markRemoteMacsStale(macWarmRestartTimer);
            if (macStaleWait)
            {
                macStaleTimer.setInterval(timespec{macStaleWait, 0});
                macStaleTimer.start();
                s.addSelectable(&macStaleTimer);
            }

            gSelectTimeout = INFINITE;

            /* A warm restart holds the shared pipeline until the reconcile;
             * MacSync's writes go through its own pipeline, which is not held. */
            auto flushWrites = [&]() {
                if (!warmStartEnabled || sync.getWarmStartHelper().isReconciled())
                {
                    flushPipeline(pipeline);
                }
                macsync.flush();
            };

            while (true)
            {
                Selectable *temps;

                /*
                 * Wait on every selectable: the FPM connection (whose "readMe" reads the
                 * FPM messages), netlink, and MacSync's STATE_DB FDB_TABLE for the local
                 * MACs to send to zebra.
                 */
                s.select(&temps, gSelectTimeout);

                if (temps == (Selectable *)&fpm)
                {
                    macsync.noteFpmMessage();
                }

                /* MacSync's handlers write VXLAN_FDB_TABLE too. */
                if (temps == (Selectable *)macsync.getStateFdbTable())
                {
                    macsync.processStateFdb();
                    flushWrites();
                    continue;
                }

                if (temps == (Selectable *)macsync.getEsReAddTimer())
                {
                    macsync.processEsReAdd();
                    flushWrites();
                    continue;
                }

                if (temps == (Selectable *)macsync.getNhgFlushTimer())
                {
                    macsync.processNhgFlush();
                    flushWrites();
                    continue;
                }

                /*
                 * Upon expiration of the warm-restart timer or eoiu Hold Timer, proceed to run the
                 * reconciliation process if not done yet and remove the timer from
                 * select() loop.
                 * Note:  route reconciliation always succeeds, it will not be done twice.
                 */
                if (temps == &warmStartTimer || temps == &eoiuHoldTimer)
                {
                    if (temps == &warmStartTimer)
                    {
                        SWSS_LOG_NOTICE("Warm-Restart timer expired.");
                    }
                    else
                    {
                        SWSS_LOG_NOTICE("Warm-Restart EOIU hold timer expired.");
                    }

                    sync.onWarmStartEnd(applStateDb);
                    /* The EOIU covers only the unicast families; zebra can still
                     * send EVPN DF entries until the warm restart timer, which
                     * stays armed when the EOIU hold fires first. */
                    if (temps == &warmStartTimer)
                    {
                        macsync.onWarmStartEnd();
                    }

                    // remove the one-shot timer.
                    s.removeSelectable(temps);
                    pipeline.flush();
                    SWSS_LOG_DEBUG("Pipeline flushed");
                }
                else if (temps == &esDfWarmTimer)
                {
                    macsync.onWarmStartEnd();
                    s.removeSelectable(&esDfWarmTimer);
                }
                else if (temps == &esDfExpiryTimer)
                {
                    time_t wait = macsync.onDfKeyExpiryTimer();

                    if (wait)
                    {
                        restartTimer(esDfExpiryTimer, timespec{wait, 0});
                    }
                    else
                    {
                        s.removeSelectable(&esDfExpiryTimer);
                    }
                }
                else if (temps == &macStaleTimer)
                {
                    time_t wait = macsync.onStaleSweepTimer();

                    if (wait)
                    {
                        restartTimer(macStaleTimer, timespec{wait, 0});
                    }
                    else
                    {
                        s.removeSelectable(&macStaleTimer);
                        macsync.flush();
                    }
                }
                else if (temps == &eoiuCheckTimer)
                {
                    if (sync.getWarmStartHelper().inProgress())
                    {
                        if (eoiuFlagsSet(bgpStateTable))
                        {
                            /* Obtain eoiu hold timer defined for bgp docker */
                            uintmax_t eoiuHoldIval = WarmStart::getWarmStartTimer("eoiu_hold", "bgp");
                            if (!eoiuHoldIval)
                            {
                                eoiuHoldTimer.setInterval(timespec{DEFAULT_EOIU_HOLD_INTERVAL, 0});
                                eoiuHoldIval = DEFAULT_EOIU_HOLD_INTERVAL;
                            }
                            else
                            {
                                eoiuHoldTimer.setInterval(timespec{(time_t)eoiuHoldIval, 0});
                            }
                            eoiuHoldTimer.start();
                            s.addSelectable(&eoiuHoldTimer);
                            SWSS_LOG_NOTICE("Warm-Restart started EOIU hold timer which is to expire in %" PRIuMAX " seconds.", eoiuHoldIval);
                            s.removeSelectable(&eoiuCheckTimer);
                            continue;
                        }
                        restartTimer(eoiuCheckTimer, timespec{1, 0});
                        SWSS_LOG_DEBUG("Warm-Restart eoiuCheckTimer restarted");
                    }
                    else
                    {
                        s.removeSelectable(&eoiuCheckTimer);
                    }
                }
                else if (routeResponseChannel && (temps == routeResponseChannel.get()))
                {
                    std::deque<KeyOpFieldsValuesTuple> notifications;
                    routeResponseChannel->pops(notifications);

                    for (const auto& notification: notifications)
                    {
                        const auto& key = kfvKey(notification);
                        const auto& fieldValues = kfvFieldsValues(notification);

                        sync.onRouteResponse(key, fieldValues);
                    }
                }
                else
                {
                    flushWrites();
                }
            }
        }
        catch (FpmLink::FpmConnectionClosedException &e)
        {
            macsync.onFpmDisconnected();
            /* the loop does not flush MacSync's pipeline again until an event after the reconnect */
            macsync.flush();
            cout << "Connection lost, reconnecting..." << endl;
        }
    }

    return 1;
}

void flushPipeline(RedisPipeline& pipeline) {

    size_t remaining = pipeline.size();

    if (remaining == 0) {
        gSelectTimeout = INFINITE;
        return;
    }

    int idle = pipeline.getIdleTime();

    // flush the pipeline if
    // 1. traffic is not scaled (only prevent fpmsyncd from flushing ppl too frequently in the scaled case)
    // 2. the idle time since last flush has exceeded gFlushTimeout
    // 3. idle <= 0, due to system clock drift, should not happen since we already use steady_clock for timing
    if (remaining < SMALL_TRAFFIC || idle >= gFlushTimeout || idle <= 0) {

        pipeline.flush();

        gSelectTimeout = INFINITE;

        SWSS_LOG_DEBUG("Pipeline flushed");
    }
    else
    {
        // skip flushing ppl and set the timeout of fpmsyncd select function to be (gFlushTimeout - idle)
        // so that fpmsyncd select function would block at most for (gFlushTimeout - idle)
        // by doing this, we make sure every entry eventually gets flushed
        gSelectTimeout = gFlushTimeout - idle;
    }
}
