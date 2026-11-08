#include <fstream>
#include <iostream>
#include <mutex>
#include <unistd.h>
#include <vector>

#include "exec.h"
#include "coppmgr.h"
#include "schema.h"
#include "select.h"
#include "warm_restart.h"

using namespace std;
using namespace swss;

/* select() function timeout retry time, in millisecond */
#define SELECT_TIMEOUT 1000

int main(int argc, char **argv)
{
    Logger::linkToDbNative("coppmgrd", "NOTICE", true);
    SWSS_LOG_ENTER();

    SWSS_LOG_NOTICE("--- Starting coppmgrd ---");

    try
    {
        vector<string> cfg_copp_tables = {
            CFG_COPP_TRAP_TABLE_NAME,
            CFG_COPP_GROUP_TABLE_NAME,
            CFG_FEATURE_TABLE_NAME,
            CFG_COPP_TRAP_EXCLUDE_PORTS_TABLE_NAME,
            CFG_PORT_TABLE_NAME,
            CFG_LAG_MEMBER_TABLE_NAME,
        };

        WarmStart::initialize("coppmgrd", "swss", 0, false, true);
        WarmStart::checkWarmStart("coppmgrd", "swss");

        DBConnector cfgDb("CONFIG_DB", 0);
        DBConnector appDb("APPL_DB", 0, false, "", true);
        DBConnector stateDb("STATE_DB", 0, false, "", true);

        CoppMgr coppmgr(&cfgDb, &appDb, &stateDb, cfg_copp_tables);

        vector<Orch *> cfgOrchList = {&coppmgr};

        swss::Select s;
        for (Orch *o : cfgOrchList)
        {
            s.addSelectables(o->getSelectables());
        }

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
                coppmgr.doTask();
                continue;
            }

            auto *c = (Executor *)sel;
            c->execute();
        }
    }
    catch (const exception &e)
    {
        SWSS_LOG_ERROR("Runtime error: %s", e.what());
    }
    return -1;
}
