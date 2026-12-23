#include <unistd.h>
#include <vector>
#include <mutex>
#include <fstream>
#include <iostream>
#include <chrono>

#include "select.h"
#include "netdispatcher.h"
#include "netlink.h"
#include "exec.h"
#include "schema.h"
#include "nbrmgr.h"
#include "warm_restart.h"

using namespace std;
using namespace swss;

#define RESTORE_NEIGH_WAIT_TIME_OUT 120
#define RESTORE_NEIGH_WAIT_TIME_INT 10

/* select() function timeout retry time, in millisecond */
#define SELECT_TIMEOUT 1000

int main(int argc, char **argv)
{
    Logger::linkToDbNative("nbrmgrd", "NOTICE", true);
    SWSS_LOG_ENTER();

    SWSS_LOG_NOTICE("--- Starting nbrmgrd ---");

    try
    {
        vector<string> cfg_nbr_tables = {
            CFG_NEIGH_TABLE_NAME,
        };

        DBConnector cfgDb("CONFIG_DB", 0);
        DBConnector appDb("APPL_DB", 0, false, "", true);
        DBConnector stateDb("STATE_DB", 0);

        NbrMgr nbrmgr(&cfgDb, &appDb, &stateDb, cfg_nbr_tables);

        WarmStart::initialize("nbrmgrd", "swss", 0, false, true);
        WarmStart::checkWarmStart("nbrmgrd", "swss");

        if (WarmStart::isWarmStart())
        {
            chrono::steady_clock::time_point starttime = chrono::steady_clock::now();
            while (!nbrmgr.isNeighRestoreDone())
            {
                chrono::duration<double> time_span = chrono::duration_cast<chrono::duration<double>>
                                                     (chrono::steady_clock::now() - starttime);
                int pasttime = int(time_span.count());
                SWSS_LOG_INFO("Kernel neighbor table restoration waited for %d seconds", pasttime);
                if (pasttime > RESTORE_NEIGH_WAIT_TIME_OUT)
                {
                    SWSS_LOG_WARN("Kernel neighbor table restore is not finished!");
                    break;
                }
                sleep(RESTORE_NEIGH_WAIT_TIME_INT);
            }
        }

        std::vector<Orch *> cfgOrchList = {&nbrmgr};

        swss::Select s;
        for (Orch *o : cfgOrchList)
        {
            s.addSelectables(o->getSelectables());
        }

        /* Kernel neighbour/link events: put back static neighbours the kernel flushed */
        NetLink netlink;
        netlink.registerGroup(RTNLGRP_NEIGH);
        netlink.registerGroup(RTNLGRP_LINK);
        NetDispatcher::getInstance().registerMessageHandler(RTM_DELNEIGH, &nbrmgr);
        NetDispatcher::getInstance().registerMessageHandler(RTM_NEWLINK, &nbrmgr);
        s.addSelectable(&netlink);

        SWSS_LOG_NOTICE("starting main loop");
        while (true)
        {
            Selectable *sel;
            int ret;

            ret = s.select(&sel, SELECT_TIMEOUT);
            if (ret == Select::ERROR)
            {
                SWSS_LOG_NOTICE("Error: %s!", strerror(errno));
                continue;
            }
            if (ret == Select::TIMEOUT)
            {
                nbrmgr.doTask();
                continue;
            }

            if (sel == &netlink)
            {
                /* NetLink dispatched the message to nbrmgr.onMsg() already */
                continue;
            }

            auto *c = (Executor *)sel;
            c->execute();
        }
    }
    catch(const std::exception &e)
    {
        SWSS_LOG_ERROR("Runtime error: %s", e.what());
    }
    return -1;
}
