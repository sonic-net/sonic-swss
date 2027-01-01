#ifndef __NBRMGR__
#define __NBRMGR__

#include <string>
#include <map>
#include <set>

#include "dbconnector.h"
#include "producerstatetable.h"
#include "orch.h"
#include "netmsg.h"

using namespace std;

namespace swss {

class NbrMgr : public Orch
{
public:
    NbrMgr(DBConnector *cfgDb, DBConnector *appDb, DBConnector *stateDb, const std::vector<std::string> &tableNames);
    using Orch::doTask;

    bool isNeighRestoreDone();

private:
    void reconcileNeighResolveTable(DBConnector *appDb);
    void loadStaticNeighbors();
    bool isStaticNeighbor(const std::string &alias, const IpAddress &ip) const;
    bool isIntfStateOk(const std::string &alias);
    bool setNeighbor(const std::string& alias, const IpAddress& ip, const MacAddress& mac);
    bool setFailedNeighborIncomplete(const std::string& alias, const IpAddress& ip);
    bool sendNeighborSolicitation(const std::string& alias, const IpAddress& ip);
    void processKernelFailedNeighbor(const std::string& key, const std::string& tableSeparator);

    vector<string> parseAliasIp(const string &app_db_nbr_tbl_key, const char *delimiter);

    void doResolveNeighTask(Consumer &consumer);
    void doKernelFailedNeighTask(Consumer &consumer);
    void doSetNeighTask(Consumer &consumer);
    void doTask(Consumer &consumer);
    void doStateSystemNeighTask(Consumer &consumer);
    bool getVoqInbandInterfaceName(string &nbr_odev, string &ibiftype);
    bool addKernelRoute(string odev, IpAddress ip_addr);
    bool delKernelRoute(IpAddress ip_addr);
    bool addKernelNeigh(string odev, IpAddress ip_addr, MacAddress mac_addr);
    bool delKernelNeigh(string odev, IpAddress ip_addr);
    bool isIntfOperUp(const std::string &alias);
    unique_ptr<Table> m_cfgVoqInbandInterfaceTable;

    Table m_statePortTable, m_stateLagTable, m_stateVlanTable, m_stateIntfTable, m_stateNeighRestoreTable;
    Table m_cfgNeighTable;
    /* "<alias>|<ip>" of the CONFIG_DB NEIGH entries with a MAC, installed as NUD_PERMANENT */
    std::set<std::string> m_staticNeighbors;
    struct nl_sock *m_nl_sock;
};

}

#endif // __NBRMGR__
