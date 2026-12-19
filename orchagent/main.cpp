extern "C" {
#include "sai.h"
#include "saistatus.h"
}

#include <fstream>
#include <iostream>
#include <unordered_map>
#include <map>
#include <memory>
#include <thread>
#include <chrono>
#include <getopt.h>
#include <unistd.h>
#include <inttypes.h>
#include <sstream>
#include <stdexcept>
#include <stdlib.h>
#include <string.h>
#include <fstream>
#include <nlohmann/json.hpp>

#include <sys/time.h>
#include <sairedis.h>
#include <logger.h>

#include "orchdaemon.h"
#include "orch_zmq_config.h"
#include "sai_serialize.h"
#include "saihelper.h"
#include "notifications.h"
#include <signal.h>
#include "warm_restart.h"
#include "gearboxutils.h"
#include "macsecpost.h"

using namespace std;
using namespace swss;

extern sai_switch_api_t *sai_switch_api;
extern sai_router_interface_api_t *sai_router_intfs_api;

#define UNREFERENCED_PARAMETER(P)       (P)

#define UNDERLAY_RIF_DEFAULT_MTU 9100

/* Global variables */
sai_object_id_t gVirtualRouterId;
sai_object_id_t gUnderlayIfId;
sai_object_id_t gSwitchId = SAI_NULL_OBJECT_ID;
MacAddress gMacAddress;
MacAddress gVxlanMacAddress;
extern volatile sig_atomic_t gOrchShutdownRequested;

extern size_t gMaxBulkSize;

#define DEFAULT_BATCH_SIZE  128
extern int gBatchSize;

bool gRingMode = false;
bool gSyncMode = false;
bool gEnableFibSuppress = false;
sai_redis_communication_mode_t gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;
string gAsicInstance;

extern bool gIsNatSupported;

#define SAIREDIS_RECORD_ENABLE 0x1
#define SWSS_RECORD_ENABLE (0x1 << 1)
#define RESPONSE_PUBLISHER_RECORD_ENABLE (0x1 << 2)
#define RETRY_RECORD_ENABLE (0x1 << 3)

/* orchagent heart beat message interval */
#define HEART_BEAT_INTERVAL_MSECS_DEFAULT 10 * 1000

string gMySwitchType = "";
string gMySwitchSubType = "";
int32_t gVoqMySwitchId = -1;
int32_t gVoqMaxCores = 0;
uint32_t gCfgSystemPorts = 0;
string gMyHostName = "";
string gMyAsicName = "";
bool gTraditionalFlexCounter = false;
bool gRouteStateAsyncPublish = false;
uint32_t create_switch_timeout = 0;
bool gMultiAsicVoq = false;

bool isVoqChassisDbInUse()
{
    return gMultiAsicVoq;
}

void usage()
{
    cout << "usage: orchagent [-h] [-r record_type] [-A] [-d record_location] [-f swss_rec_filename] [-j sairedis_rec_filename] [-b batch_size] [-m MAC] [-i INST_ID] [-s] [-z mode] [-k bulk_size] [-q zmq_server_address] [-c mode] [-t create_switch_timeout] [-v VRF] [-I heart_beat_interval] [-R] [-M] [-F]" << endl;
    cout << "    -h: display this message" << endl;
    cout << "    -r record_type: record orchagent logs with type (default 3)" << endl;
    cout << "                    Bit 0: sairedis.rec, Bit 1: swss.rec, Bit 2: responsepublisher.rec. For example:" << endl;
    cout << "                    0: do not record logs" << endl;
    cout << "                    1: record SAI call sequence as sairedis.rec" << endl;
    cout << "                    2: record SwSS task sequence as swss.rec" << endl;
    cout << "                    3: enable both above two records" << endl;
    cout << "                    7: enable sairedis.rec, swss.rec and responsepublisher.rec" << endl;
    cout << "    -d record_location: set record logs folder location (default .)" << endl;
    cout << "    -b batch_size: set consumer table pop operation batch size (default 128)" << endl;
    cout << "    -m MAC: set switch MAC address" << endl;
    cout << "    -i INST_ID: set the ASIC instance_id in multi-asic platform" << endl;
    cout << "    -A: enable async swss.rec recording and async route state publish path" << endl;
    cout << "    -s enable synchronous mode (deprecated, use -z)" << endl;
    cout << "    -z redis communication mode (redis_async|redis_sync|zmq_sync), default: redis_async" << endl;
    cout << "    -f swss_rec_filename: swss record log filename(default 'swss.rec')" << endl;
    cout << "    -j sairedis_rec_filename: sairedis record log filename(default sairedis.rec)" << endl;
    cout << "    -k max bulk size in bulk mode (default 1000)" << endl;
    cout << "    -q zmq_server_address: ZMQ server address (default disable ZMQ)" << endl;
    cout << "    -c counter mode (traditional|asic_db), default: asic_db" << endl;
    cout << "    -t Override create switch timeout, in sec" << endl;
    cout << "    -v vrf: VRF name (default empty)" << endl;
    cout << "    -I heart_beat_interval: Heart beat interval in millisecond (default 10)" << endl;
    cout << "    -R enable the ring thread feature" << endl;
    cout << "    -M enable SAI MACSec POST" << endl;
    cout << "    -F enable BGP FIB suppression" << endl;
}

void sighup_handler(int signo)
{
    /*
     * Don't do any logging since they are using mutexes.
     */
    Recorder::Instance().retry.setRotate(true);
    Recorder::Instance().swss.setRotate(true);
    Recorder::Instance().sairedis.setRotate(true);
    Recorder::Instance().respub.setRotate(true);
}

void fatal_signal_handler(int signo)
{
    /*
     * Do not use SWSS logging here since it takes locks. Dump only the
     * async recorder counters with async-signal-safe write() and then
     * re-raise the original signal so the default fatal action can produce
     * the expected core dump.
     */
    dumpAsyncSwssRecorderSignalSafeStats(STDERR_FILENO, signo);

    /*
     * The handler is registered with SA_RESETHAND, so only the handled
     * signal remains blocked here. Unblock it and re-raise so the default
     * fatal action runs instead of short-circuiting through _exit().
     */
    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, signo);
    sigprocmask(SIG_UNBLOCK, &sigset, nullptr);
    kill(getpid(), signo);
}

void graceful_shutdown_signal_handler(int signo)
{
    gOrchShutdownRequested = signo;
}

void register_fatal_signal_handler(int signo)
{
    struct sigaction sigact = {};
    sigemptyset(&sigact.sa_mask);
    sigact.sa_handler = fatal_signal_handler;
    sigact.sa_flags = SA_RESETHAND;

    if (sigaction(signo, &sigact, nullptr))
    {
        SWSS_LOG_ERROR("failed to setup fatal signal handler for signal %d", signo);
        exit(1);
    }
}

void register_graceful_shutdown_signal_handler(int signo)
{
    struct sigaction sigact = {};
    sigemptyset(&sigact.sa_mask);
    sigact.sa_handler = graceful_shutdown_signal_handler;
    sigact.sa_flags = 0;

    if (sigaction(signo, &sigact, nullptr))
    {
        SWSS_LOG_ERROR("failed to setup graceful shutdown handler for signal %d", signo);
        exit(1);
    }
}

void syncd_apply_view()
{
    SWSS_LOG_NOTICE("Notify syncd APPLY_VIEW");

    sai_status_t status;
    sai_attribute_t attr;
    char *platform = getenv("platform");

    /* syncd runs the view comparison and the ASIC_DB rewrite inside this single
     * notification. Both scale with the number of objects and exceed the default
     * response timeout at high route scale, so allow the long timeout here. */
    if (platform && strstr(platform, MLNX_PLATFORM_SUBSTRING))
    {
        SWSS_LOG_NOTICE("Set SAI REDIS response timeout to %d for Mellanox platform, to extend the timeout for apply view", SAI_REDIS_SYNC_OPERATION_RESPONSE_TIMEOUT);
        attr.id = SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT;
        attr.value.u64 = SAI_REDIS_SYNC_OPERATION_RESPONSE_TIMEOUT;
        sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    }

    attr.id = SAI_REDIS_SWITCH_ATTR_NOTIFY_SYNCD;
    attr.value.s32 = SAI_REDIS_NOTIFY_SYNCD_APPLY_VIEW;
    status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);

    if (platform && strstr(platform, MLNX_PLATFORM_SUBSTRING))
    {
        SWSS_LOG_NOTICE("Set SAI REDIS response timeout to %d for Mellanox platform, to restore the default timeout", SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT);
        attr.id = SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT;
        attr.value.u64 = SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT;
        sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    }

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to notify syncd APPLY_VIEW %d", status);
        handleSaiFailure(SAI_API_SWITCH, "set", status, true);
    }
}

/*
 * If Gearbox is enabled...
 * Create and initialize the external Gearbox PHYs. Upon success, store the
 * new PHY OID in the database to be used later when creating the Gearbox
 * ports.
*/
void init_gearbox_phys(DBConnector *applDb)
{
    Table* tmpGearboxTable = new Table(applDb, "_GEARBOX_TABLE");
    map<int, gearbox_phy_t> gearboxPhyMap;
    GearboxUtils gearbox;

    if (gearbox.isGearboxEnabled(tmpGearboxTable))
    {
        gearboxPhyMap = gearbox.loadPhyMap(tmpGearboxTable);
        SWSS_LOG_DEBUG("BOX: gearboxPhyMap size = %d.", (int) gearboxPhyMap.size());

        for (auto it = gearboxPhyMap.begin(); it != gearboxPhyMap.end(); ++it)
        {
            SWSS_LOG_NOTICE("BOX: Initialize PHY %d.", it->first);

            if (initSaiPhyApi(&it->second) != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("BOX: Failed to initialize PHY %d.", it->first);
            }
            else
            {
                SWSS_LOG_NOTICE("BOX: Created new PHY phy_id:%d phy_oid:%s.", it->second.phy_id, it->second.phy_oid.c_str());
                tmpGearboxTable->hset("phy:"+to_string(it->second.phy_id), "phy_oid", it->second.phy_oid.c_str());
                tmpGearboxTable->hset("phy:"+to_string(it->second.phy_id), "firmware_major_version", it->second.firmware_major_version.c_str());
            }
        }
    }
    delete tmpGearboxTable;
}

void getCfgSwitchType(DBConnector *cfgDb, string &switch_type, string &switch_sub_type)
{
    Table cfgDeviceMetaDataTable(cfgDb, CFG_DEVICE_METADATA_TABLE_NAME);

    try
    {
        if (!cfgDeviceMetaDataTable.hget("localhost", "switch_type", switch_type))
        {
            //Switch type is not configured. Consider it default = "switch" (regular switch)
            switch_type = "switch";
        }
    }
    catch(const std::system_error& e)
    {
        SWSS_LOG_ERROR("System error: %s", e.what());
        switch_type = "switch";
    }

    if (switch_type != "voq" && switch_type != "fabric" && switch_type != "chassis-packet" && switch_type != "switch" && switch_type != "dpu")
    {
        SWSS_LOG_ERROR("Invalid switch type %s configured", switch_type.c_str());
    	//If configured switch type is none of the supported, assume regular switch
        switch_type = "switch";
    }

    try
    {
        cfgDeviceMetaDataTable.hget("localhost", "subtype", switch_sub_type);
    }
    catch(const std::system_error& e)
    {
        SWSS_LOG_ERROR("System error in parsing switch subtype: %s", e.what());
    }

}

bool isChassisAppDbPresent()
{
    std::ifstream file(SonicDBConfig::DEFAULT_SONIC_DB_CONFIG_FILE);
    if (!file.is_open()) return false;

    nlohmann::json db_config;
    file >> db_config;

    return db_config.contains("DATABASES") &&
           db_config["DATABASES"].contains("CHASSIS_APP_DB");
}

bool getSystemPortConfigList(DBConnector *cfgDb, DBConnector *appDb, vector<sai_system_port_config_t> &sysportcfglist)
{
    Table cfgDeviceMetaDataTable(cfgDb, CFG_DEVICE_METADATA_TABLE_NAME);
    Table cfgSystemPortTable(cfgDb, CFG_SYSTEM_PORT_TABLE_NAME);
    Table appSystemPortTable(appDb, APP_SYSTEM_PORT_TABLE_NAME);

    if (gMySwitchType != "voq")
    {
        //Non VOQ switch. Nothing to read
        return true;
    }

    try
    {
        string value;
        if (!cfgDeviceMetaDataTable.hget("localhost", "switch_id", value))
        {
            //VOQ switch id is not configured.
            SWSS_LOG_ERROR("VOQ switch id is not configured");
            return false;
        }

        if (value.size())
            gVoqMySwitchId = stoi(value);

        if (gVoqMySwitchId < 0)
        {
            SWSS_LOG_ERROR("Invalid VOQ switch id %d configured", gVoqMySwitchId);
            return false;
        }

        if (!cfgDeviceMetaDataTable.hget("localhost", "max_cores", value))
        {
            //VOQ max cores is not configured.
            SWSS_LOG_ERROR("VOQ max cores is not configured");
            return false;
        }

        if (value.size())
            gVoqMaxCores = stoi(value);

        if (gVoqMaxCores == 0)
        {
            SWSS_LOG_ERROR("Invalid VOQ max cores %d configured", gVoqMaxCores);
            return false;
        }

        if (!cfgDeviceMetaDataTable.hget("localhost", "hostname", value))
        {
            // hostname is not configured.
            SWSS_LOG_ERROR("Host name is not configured");
            return false;
        }
        gMyHostName = value;

        if (!gMyHostName.size())
        {
            SWSS_LOG_ERROR("Invalid host name %s configured", gMyHostName.c_str());
            return false;
        }

        if (!cfgDeviceMetaDataTable.hget("localhost", "asic_name", value))
        {
            // asic_name is not configured.
            SWSS_LOG_ERROR("Asic name is not configured");
            return false;
        }
        gMyAsicName = value;

        if (!gMyAsicName.size())
        {
            SWSS_LOG_ERROR("Invalid asic name %s configured", gMyAsicName.c_str());
            return false;
        }
    }
    catch(const std::system_error& e)
    {
        SWSS_LOG_ERROR("System error: %s", e.what());
        return false;
    }

    vector<string> spKeys;
    cfgSystemPortTable.getKeys(spKeys);

    //Retrieve system port configurations
    vector<FieldValueTuple> spFv;
    sai_system_port_config_t sysport;
    for (auto &k : spKeys)
    {
        cfgSystemPortTable.get(k, spFv);

        for (auto &fv : spFv)
        {
            if (fv.first == "switch_id")
            {
                sysport.attached_switch_id = stoi(fv.second);
                continue;
            }
            if (fv.first == "core_index")
            {
                sysport.attached_core_index = stoi(fv.second);
                continue;
            }
            if (fv.first == "core_port_index")
            {
                sysport.attached_core_port_index = stoi(fv.second);
                continue;
            }
            if (fv.first == "speed")
            {
                sysport.speed = stoi(fv.second);
                continue;
            }
            if (fv.first == "system_port_id")
            {
                sysport.port_id = stoi(fv.second);
                continue;
            }
            if (fv.first == "num_voq")
            {
                sysport.num_voq = stoi(fv.second);
                continue;
            }
        }
        //Add to system port config list
        sysportcfglist.push_back(sysport);

        //Also push to APP DB
        appSystemPortTable.set(k, spFv);
    }

    SWSS_LOG_NOTICE("Created System Port config list for %d system ports", (int32_t) sysportcfglist.size());

    return true;
}

int main(int argc, char **argv)
{
    swss::Logger::linkToDbNative("orchagent", "NOTICE", true);

    SWSS_LOG_ENTER();

    WarmStart::initialize("orchagent", "swss", 0, false, true);
    WarmStart::checkWarmStart("orchagent", "swss");

    /*
     * Construct the Recorder singleton before registering fatal handlers so
     * fatal_signal_handler() never triggers function-local static initialization.
     */
    (void)Recorder::Instance();

    if (signal(SIGHUP, sighup_handler) == SIG_ERR)
    {
        SWSS_LOG_ERROR("failed to setup SIGHUP action");
        exit(1);
    }

    register_fatal_signal_handler(SIGABRT);
    register_fatal_signal_handler(SIGSEGV);
    register_fatal_signal_handler(SIGBUS);
    register_fatal_signal_handler(SIGILL);
    register_fatal_signal_handler(SIGFPE);
    register_graceful_shutdown_signal_handler(SIGTERM);
    register_graceful_shutdown_signal_handler(SIGINT);

    int opt;
    sai_status_t status;

    gBatchSize = DEFAULT_BATCH_SIZE;
    string record_location = Recorder::DEFAULT_DIR;
    string swss_rec_filename = Recorder::SWSS_FNAME;
    string sairedis_rec_filename = Recorder::SAIREDIS_FNAME;
    string retry_rec_filename = Recorder::RETRY_FNAME;
    string zmq_server_address = "";
    string vrf;
    string responsepublisher_rec_filename = Recorder::RESPPUB_FNAME;
    int record_type = SAIREDIS_RECORD_ENABLE | SWSS_RECORD_ENABLE | RETRY_RECORD_ENABLE; // Only swss, retrycache and sairedis recordings enabled by default.
    long heartBeatInterval = HEART_BEAT_INTERVAL_MSECS_DEFAULT;

    // Disable SAI MACSec POST by default. Use option -M to enable it.
    bool macsec_post_enabled = false;

    while ((opt = getopt(argc, argv, "b:m:r:Af:j:d:i:hsz:k:q:c:t:v:I:RMF")) != -1)
    {
        switch (opt)
        {
        case 'b':
            gBatchSize = atoi(optarg);
            break;
        case 'i':
            {
                // Limit asic instance string max length
                size_t len = strnlen(optarg, SAI_MAX_HARDWARE_ID_LEN);
                // Check if input is longer and warn
                if (len == SAI_MAX_HARDWARE_ID_LEN && optarg[len+1] != '\0')
                {
                    SWSS_LOG_WARN("ASIC instance_id length > SAI_MAX_HARDWARE_ID_LEN, LIMITING !!");
                }
                // If longer, truncate into a string
                gAsicInstance.assign(optarg, len);
            }
            break;
        case 'm':
            gMacAddress = MacAddress(optarg);
            break;
        case 'r':
            // Disable all recordings if atoi() fails i.e. returns 0 due to
            // invalid command line argument.
            record_type = atoi(optarg);
            if (record_type < 0 || record_type > 15) 
            {
                usage();
                exit(EXIT_FAILURE);
            }
            break;
        case 'A':
            Recorder::Instance().swss.setAsync(true);
            gRouteStateAsyncPublish = true;
            SWSS_LOG_NOTICE("Async swss recorder and async route state publish enabled");
            break;
        case 'd':
            record_location = optarg;
            if (access(record_location.c_str(), W_OK))
            {
                SWSS_LOG_ERROR("Failed to access writable directory %s", record_location.c_str());
                exit(EXIT_FAILURE);
            }
            break;
        case 'h':
            usage();
            exit(EXIT_SUCCESS);
        case 's':
            gSyncMode = true;
            SWSS_LOG_NOTICE("Enabling synchronous mode");
            break;
        case 'z':
            sai_deserialize_redis_communication_mode(optarg, gRedisCommunicationMode);
            break;
        case 'c':
            if (optarg == string("traditional"))
            {
                gTraditionalFlexCounter = true;
            }
            break;
        case 'f':

            if (optarg)
            {
                swss_rec_filename = optarg;
            }
            break;
        case 'j':
            if (optarg)
            {
                sairedis_rec_filename = optarg;
            }
            break;
        case 'k':
            {
                auto limit = atoi(optarg);
                if (limit > 0)
                {
                    gMaxBulkSize = limit;
                    SWSS_LOG_NOTICE("Setting maximum bulk size in bulk mode as %zu", gMaxBulkSize);
                }
                else
                {
                    SWSS_LOG_ERROR("Invalid input for maximum bulk size in bulk mode: %d. Ignoring.", limit);
                }
            }
            break;
        case 'q':
            if (optarg)
            {
                zmq_server_address = optarg;
            }
            break;
        case 't':
            create_switch_timeout = atoi(optarg);
            break;
        case 'v':
            if (optarg)
            {
                vrf = optarg;
            }
            break;
        case 'I':
            if (optarg)
            {
                auto interval = atoi(optarg);
                if (interval >= 0)
                {
                    heartBeatInterval = interval;
                    SWSS_LOG_NOTICE("Setting heartbeat interval as %ld", heartBeatInterval);
                }
                else
                {
                    heartBeatInterval = HEART_BEAT_INTERVAL_MSECS_DEFAULT;
                    SWSS_LOG_ERROR("Invalid input for heartbeat interval: %d. use default interval: %ld", interval, heartBeatInterval);
                }
            }
            break;
        case 'R':
            gRingMode = true;
            break;
         case 'M':
            macsec_post_enabled = true;
            break;
        case 'F': // LCOV_EXCL_LINE
            gEnableFibSuppress = true; // LCOV_EXCL_LINE
            break; // LCOV_EXCL_LINE
        default: /* '?' */
            exit(EXIT_FAILURE);
        }
    }

    SWSS_LOG_NOTICE("--- Starting Orchestration Agent ---");

    /* Initialize sairedis recording parameters */
    Recorder::Instance().sairedis.setRecord(
        (record_type & SAIREDIS_RECORD_ENABLE) == SAIREDIS_RECORD_ENABLE
    );
    Recorder::Instance().sairedis.setLocation(record_location);
    Recorder::Instance().sairedis.setFileName(sairedis_rec_filename);

    /* Initialize SAI failure health table before SAI init so all
     * handleSaiFailure() paths can persist status to STATE_DB. */
    initSaiFailureTable();
    setSaiFailureStatus(false);

    /* Initialize sairedis */
    initSaiApi();
    initSaiRedis();
    initFlexCounterTables();

    /* Initialize remaining recorder parameters  */
    Recorder::Instance().swss.setRecord(
        (record_type & SWSS_RECORD_ENABLE) == SWSS_RECORD_ENABLE
    );
    Recorder::Instance().swss.setLocation(record_location);
    Recorder::Instance().swss.setFileName(swss_rec_filename);
    Recorder::Instance().swss.startRec(true);

    Recorder::Instance().respub.setRecord(
        (record_type & RESPONSE_PUBLISHER_RECORD_ENABLE) ==
        RESPONSE_PUBLISHER_RECORD_ENABLE
    );
    Recorder::Instance().respub.setLocation(record_location);
    Recorder::Instance().respub.setFileName(responsepublisher_rec_filename);
    Recorder::Instance().respub.startRec(false);

    Recorder::Instance().retry.setRecord(
        (record_type & RETRY_RECORD_ENABLE) == RETRY_RECORD_ENABLE
    );
    Recorder::Instance().retry.setLocation(record_location);
    Recorder::Instance().retry.setFileName(retry_rec_filename);
    Recorder::Instance().retry.startRec(true);

    // Instantiate database connectors
    DBConnector appl_db("APPL_DB", 0, false, "", true);
    DBConnector config_db("CONFIG_DB", 0);
    DBConnector state_db("STATE_DB", 0, false, "", true);

    // Get switch_type
    getCfgSwitchType(&config_db, gMySwitchType, gMySwitchSubType);

    // Instantiate ZMQ server
    shared_ptr<ZmqServer> zmq_server = nullptr;
    if (zmq_server_address.empty())
    {
        SWSS_LOG_NOTICE("The ZMQ channel on the northbound side of orchagent has been disabled.");
    }
    else
    {
        SWSS_LOG_NOTICE("The ZMQ channel on the northbound side of orchagent has been initialized: %s, %s", zmq_server_address.c_str(), vrf.c_str());
        if (gMySwitchType == "fabric" || gMySwitchType == "dpu")
            zmq_server = create_zmq_server(zmq_server_address);
        else
            zmq_server = create_zmq_route_server(zmq_server_address);
    }

    sai_attribute_t attr;
    vector<sai_attribute_t> attrs;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;
    attrs.push_back(attr);

    attr.id = SAI_SWITCH_ATTR_PORT_STATE_CHANGE_NOTIFY;
    attr.value.ptr = (void *)on_port_state_change;
    attrs.push_back(attr);

    attr.id = SAI_SWITCH_ATTR_SHUTDOWN_REQUEST_NOTIFY;
    attr.value.ptr = (void *)on_switch_shutdown_request;
    attrs.push_back(attr);

    if (gMySwitchType != "fabric" && gMacAddress)
    {
        attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
        memcpy(attr.value.mac, gMacAddress.getMac(), 6);
        attrs.push_back(attr);
    }

    if (!gAsicInstance.empty())
    {
        attr.id = SAI_SWITCH_ATTR_SWITCH_HARDWARE_INFO;
        attr.value.s8list.count = (uint32_t)gAsicInstance.size();
        // TODO: change SAI definition of `list` to `const char *`
        attr.value.s8list.list = (int8_t *)const_cast<char *>(gAsicInstance.c_str());
        attrs.push_back(attr);
    }

    // Get info required for VOQ system and connect to CHASSISS_APP_DB
    shared_ptr<DBConnector> chassis_app_db;
    vector<sai_system_port_config_t> sysportconfiglist;
    if ((gMySwitchType == "voq") &&
            (getSystemPortConfigList(&config_db, &appl_db, sysportconfiglist)))
    {
        attr.id = SAI_SWITCH_ATTR_TYPE;
        attr.value.u32 = SAI_SWITCH_TYPE_VOQ;
        attrs.push_back(attr);

        attr.id = SAI_SWITCH_ATTR_SWITCH_ID;
        attr.value.u32 = gVoqMySwitchId;
        attrs.push_back(attr);

        attr.id = SAI_SWITCH_ATTR_MAX_SYSTEM_CORES;
        attr.value.u32 = gVoqMaxCores;
        attrs.push_back(attr);

        gCfgSystemPorts = (uint32_t) sysportconfiglist.size();
        if (gCfgSystemPorts)
        {
            attr.id = SAI_SWITCH_ATTR_SYSTEM_PORT_CONFIG_LIST;
            attr.value.sysportconfiglist.count = gCfgSystemPorts;
            attr.value.sysportconfiglist.list = sysportconfiglist.data();
            attrs.push_back(attr);
        }
        else
        {
            SWSS_LOG_ERROR("Voq switch create with 0 system ports!");
            exit(EXIT_FAILURE);
        }

        //Connect to CHASSIS_APP_DB in redis-server in control/supervisor card as per
        //connection info in database_config.json
        if (isChassisAppDbPresent())
       	{
            gMultiAsicVoq = true;
            try
            {
                chassis_app_db = make_shared<DBConnector>("CHASSIS_APP_DB", 0, true);
            }
            catch (const std::exception& e)
            {
                SWSS_LOG_NOTICE("CHASSIS_APP_DB not available, operating in standalone VOQ mode");
            }
        }
    }
    else if (gMySwitchType == "fabric")
    {
        SWSS_LOG_NOTICE("Switch type is fabric");
        attr.id = SAI_SWITCH_ATTR_TYPE;
        attr.value.u32 = SAI_SWITCH_TYPE_FABRIC;
        attrs.push_back(attr);

        //Read switch_id from config_db.
        Table cfgDeviceMetaDataTable(&config_db, CFG_DEVICE_METADATA_TABLE_NAME);
        string value;
        if (cfgDeviceMetaDataTable.hget("localhost", "switch_id", value))
        {
            if (value.size())
            {
                gVoqMySwitchId = stoi(value);
            }

            if (gVoqMySwitchId < 0)
            {
                SWSS_LOG_ERROR("Invalid fabric switch id %d configured", gVoqMySwitchId);
                exit(EXIT_FAILURE);
            }
        }
        else
        {
            SWSS_LOG_ERROR("Fabric switch id is not configured");
            exit(EXIT_FAILURE);
        }

        attr.id = SAI_SWITCH_ATTR_SWITCH_ID;
        attr.value.u32 = gVoqMySwitchId;
        attrs.push_back(attr);
    }

    string macsec_post_state;
    if (gMySwitchType != "fabric" && macsec_post_enabled)
    {
        macsec_post_state = "switch-level-post-in-progress";

        attr.id = SAI_SWITCH_ATTR_MACSEC_ENABLE_POST;
        attr.value.booldata = true;
        attrs.push_back(attr);

        attr.id = SAI_SWITCH_ATTR_SWITCH_MACSEC_POST_STATUS_NOTIFY;
        attr.value.ptr = (void *)on_switch_macsec_post_status_notify;
        attrs.push_back(attr);

        attr.id = SAI_SWITCH_ATTR_MACSEC_POST_STATUS_NOTIFY;
        attr.value.ptr = (void *)on_macsec_post_status_notify;
        attrs.push_back(attr);
    }
    else
    {
        macsec_post_state = "disabled";
    }
    setMacsecPostState(&state_db, macsec_post_state);

    /* Must be last Attribute */
    attr.id = SAI_REDIS_SWITCH_ATTR_CONTEXT;
    attr.value.u64 = gSwitchId;
    attrs.push_back(attr);

    auto delay_factor = 1;
    bool asan_enabled = false;

    if (getenv("ASAN_OPTIONS"))
    {
        asan_enabled = true;
        delay_factor = 2;
    }

    if (gMySwitchType == "voq" || gMySwitchType == "fabric" || gMySwitchType == "chassis-packet" || gMySwitchType == "dpu" || asan_enabled || create_switch_timeout)
    {
        /* We set this long timeout in order for orchagent to wait enough time for
         * response from syncd. It is needed since switch create takes more time
         * than default time to create switch if there are lots of front panel ports
         * and systems ports to initialize
         */

        if (create_switch_timeout)
        {
            /* Convert timeout to milliseconds from seconds */
            attr.value.u64 = (create_switch_timeout * 1000);
        }
        else if (gMySwitchType == "voq" || gMySwitchType == "chassis-packet" || gMySwitchType == "dpu")
        {
            attr.value.u64 = (5 * SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT);
        }
        else if (gMySwitchType == "fabric")
        {
            attr.value.u64 = (10 * SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT);
        }
        else
        {
            attr.value.u64 = SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT;
        }

        attr.value.u64 = attr.value.u64*delay_factor;
        attr.id = SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT;
        status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Failed to set SAI REDIS response timeout");
        }
        else
        {
            SWSS_LOG_NOTICE("SAI REDIS response timeout set successfully to %" PRIu64 " ", attr.value.u64);
        }
    }

    status = sai_switch_api->create_switch(&gSwitchId, (uint32_t)attrs.size(), attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create a switch, rv:%d", status);
        handleSaiFailure(SAI_API_SWITCH, "create", status, true);
    }
    SWSS_LOG_NOTICE("Create a switch, id:%" PRIu64, gSwitchId);

    if (gMySwitchType == "voq" || gMySwitchType == "fabric" || gMySwitchType == "chassis-packet" || gMySwitchType == "dpu" || create_switch_timeout)
    {
        /* Set syncd response timeout back to the default value */
        attr.id = SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT;
        attr.value.u64 = SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT;
        status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Failed to set SAI REDIS response timeout to default");
        }
        else
        {
            SWSS_LOG_NOTICE("SAI REDIS response timeout set successfully to default: %" PRIu64 " ", attr.value.u64);
        }
    }

    if (gMySwitchType != "fabric")
    {
        /* Get switch source MAC address if not provided */
        if (!gMacAddress)
        {
            attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to get MAC address from switch, rv:%d", status);
                handleSaiFailure(SAI_API_SWITCH, "get", status, true);
            }
            else
            {
                gMacAddress = attr.value.mac;
            }
        }

        /* Get the default virtual router ID */
        attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;

        status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Fail to get switch virtual router ID %d", status);
            handleSaiFailure(SAI_API_SWITCH, "get", status, true);
        }

        gVirtualRouterId = attr.value.oid;
        SWSS_LOG_NOTICE("Get switch virtual router ID %" PRIx64, gVirtualRouterId);

        /* Query MACSec POST capability and set POST state in state DB accordingly */
        if (macsec_post_enabled)
        {
            sai_attr_capability_t post_capability;
            if (sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_SWITCH,
                                               SAI_SWITCH_ATTR_MACSEC_ENABLE_POST,
                                               &post_capability) == SAI_STATUS_SUCCESS &&
                post_capability.create_implemented)
            {
                // POST is supported in switch init, and it was already enabled in switch init.
                SWSS_LOG_NOTICE("MACSec POST enabled in switch init");
            }
            else if (sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_MACSEC,
                                                    SAI_MACSEC_ATTR_ENABLE_POST,
                                                    &post_capability) == SAI_STATUS_SUCCESS &&
                post_capability.create_implemented)
            {
                // POST is only supported in MACSec init. Set POST state to notify MACSecOrch
                // to perform POST.
                setMacsecPostState(&state_db, "macsec-level-post-in-progress");
                SWSS_LOG_NOTICE("MACSec POST will be enabled in MACSec init");
            }
            else
            {
                // POST is not supported by SAI. Don't declare that SAI POST fails.
                setMacsecPostState(&state_db, "disabled");
                SWSS_LOG_ERROR("MACSec POST is not supported by SAI");
            }
        }

        /* Get the NAT supported info */
        attr.id = SAI_SWITCH_ATTR_AVAILABLE_SNAT_ENTRY;

        status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_NOTICE("Failed to get the SNAT available entry count, rv:%d", status);
        }
        else
        {
            if (attr.value.u32 != 0)
            {
                gIsNatSupported = true;
            }
        }

        /* Create a loopback underlay router interface */
        vector<sai_attribute_t> underlay_intf_attrs;

        sai_attribute_t underlay_intf_attr;
        underlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        underlay_intf_attr.value.oid = gVirtualRouterId;
        underlay_intf_attrs.push_back(underlay_intf_attr);

        underlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
        underlay_intf_attr.value.s32 = SAI_ROUTER_INTERFACE_TYPE_LOOPBACK;
        underlay_intf_attrs.push_back(underlay_intf_attr);

        underlay_intf_attr.id = SAI_ROUTER_INTERFACE_ATTR_MTU;
        underlay_intf_attr.value.u32 = UNDERLAY_RIF_DEFAULT_MTU;
        underlay_intf_attrs.push_back(underlay_intf_attr);

        status = sai_router_intfs_api->create_router_interface(&gUnderlayIfId, gSwitchId, (uint32_t)underlay_intf_attrs.size(), underlay_intf_attrs.data());
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to create underlay router interface %d", status);
            handleSaiFailure(SAI_API_ROUTER_INTERFACE, "create", status, true);
        }

        SWSS_LOG_NOTICE("Created underlay router interface ID %" PRIx64, gUnderlayIfId);

        /* Initialize orchestration components */

        init_gearbox_phys(&appl_db);
    }

    shared_ptr<OrchDaemon> orchDaemon;
    DBConnector *chassis_db = chassis_app_db.get();
    /*
     * Declare shared pointers for dpu specific databases.
     * These dpu databases exist on the npu for smartswitch.
     */
    shared_ptr<DBConnector> dpu_app_db;
    shared_ptr<DBConnector> dpu_app_state_db;

    if (gMySwitchType == "dpu")
    {
        dpu_app_db = make_shared<DBConnector>("DPU_APPL_DB", 0, true);
        dpu_app_state_db = make_shared<DBConnector>("DPU_APPL_STATE_DB", 0, true);
        orchDaemon = make_shared<DpuOrchDaemon>(&appl_db, &config_db, &state_db, chassis_app_db.get(), dpu_app_db.get(), dpu_app_state_db.get(), zmq_server.get());
    }

    else if (gMySwitchType != "fabric")
    {
        orchDaemon = make_shared<OrchDaemon>(&appl_db, &config_db, &state_db, chassis_db, zmq_server.get());
        if (gMySwitchType == "voq")
        {
            orchDaemon->setFabricEnabled(true);
            orchDaemon->setFabricPortStatEnabled(true);
            orchDaemon->setFabricQueueStatEnabled(false);
        }
    }
    else
    {
        orchDaemon = make_shared<FabricOrchDaemon>(&appl_db, &config_db, &state_db, chassis_db, zmq_server.get());
    }

    if (gRingMode) {
        /* Initialize the ring before OrchDaemon initializing Orchs */
        orchDaemon->enableRingBuffer();
    }

    if (!orchDaemon->init())
    {
        SWSS_LOG_ERROR("Failed to initialize orchestration daemon");
        exit(EXIT_FAILURE);
    }

    /*
    * In syncd view comparison solution, apply view has been sent
    * immediately after restore is done
    */
    if (!WarmStart::isWarmStart())
    {
        syncd_apply_view();
    }

    if (zmq_server)
    {
        // To prevent message loss between ZmqServer's bind operation and the creation of ZmqProducerStateTable,
        // use lazy binding and call bind() only after the handler has been registered.
        zmq_server->bind();
        SWSS_LOG_NOTICE("ZMQ channel on the northbound side of Orchagent successfully bound: %s, %s", zmq_server_address.c_str(), vrf.c_str());
    }

    orchDaemon->start(heartBeatInterval);

    /*
     * On SIGTERM/SIGINT the signal handler sets gOrchShutdownRequested and
     * start() returns. Do not fall through to `return 0;`: running ~OrchDaemon
     * and its member destructors is unsafe here. FlexCounterManager destruction
     * issues SAI calls (stopFlexCounterPolling -> set_switch_attribute) that
     * round-trip through sairedis's ZMQ channel and park the main thread in
     * zmq_poll while libzmq I/O threads are still alive; orchs torn down earlier
     * in the reverse-order loop have already freed buffers those threads still
     * reference, corrupting the heap.
     *
     * Instead, drain the async swss recorder so pending records flush, then
     * _exit() to let the kernel reclaim the rest of the process without the
     * destructor chain.
     */
    exit_if_graceful_shutdown_requested();

    return 0;
}
