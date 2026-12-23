#ifndef __INTFMGR__
#define __INTFMGR__

#include "dbconnector.h"
#include "producerstatetable.h"
#include "orch.h"

#include <chrono>
#include <map>
#include <string>
#include <set>

struct SubIntfInfo
{
    std::string mtu;
    std::string adminStatus;
    std::string currAdminStatus;
    bool created = false;
};

typedef std::map<std::string, bool>                    SagIntfMap;

namespace swss {

class IntfMgr : public Orch
{
public:
    IntfMgr(DBConnector *cfgDb, DBConnector *appDb, DBConnector *stateDb, const std::vector<std::string> &tableNames);
    using Orch::doTask;
    void runMtuRetries(std::chrono::steady_clock::time_point now);

private:
    // Each prefix retains its CONFIG_DB table so replay can check the current row.
    using Ipv6Prefixes = std::set<std::pair<std::string, std::string>>;
    struct MtuInterface
    {
        SubIntfInfo subIntf;
        Ipv6Prefixes prefixes;
        bool pending = false;
    };

    ProducerStateTable m_appIntfTableProducer, m_appSagTableProducer;
    Table m_cfgIntfTable, m_cfgVlanIntfTable, m_cfgLagIntfTable, m_cfgLoopbackIntfTable, m_cfgSagTable;
    Table m_cfgVlanSubIntfTable, m_cfgVoqInbandIntfTable;
    Table m_statePortTable, m_stateLagTable, m_stateVlanTable, m_stateVrfTable, m_stateIntfTable, m_appLagTable;

    Table m_neighTable;

    std::map<std::string, Table *> m_mtuConfigTables;
    std::map<std::string, std::map<std::string, MtuInterface>> m_mtuInterfaces;
    std::set<std::string> m_pendingMtuParents;
    std::chrono::steady_clock::time_point m_nextMtuRetry{};
    SagIntfMap m_sagIntfList;
    std::set<std::string> m_loopbackIntfList;
    std::set<std::string> m_pendingReplayIntfList;
    std::set<std::string> m_ipv6LinkLocalModeList;
    std::map<std::string, std::set<std::string>> m_intfLLAddresses;
    std::string mySwitchType;

    bool setIntfIp(const std::string &alias, const std::string &opCmd, const IpPrefix &ipPrefix);
    void setIntfVrf(const std::string &alias, const std::string &vrfName);
    void setIntfMac(const std::string &alias, const std::string &macAddr);
    bool setIntfMpls(const std::string &alias, const std::string &mpls);
    void setIntfState(const std::string &alias, bool isUp);
    void setSagFdbEntry(const std::string &op, const std::string &alias, const std::string &mac_str);

    bool doIntfGeneralTask(const std::vector<std::string>& keys, std::vector<FieldValueTuple> data, const std::string& op);
    bool doIntfAddrTask(const std::string &alias, const std::string &prefix, const std::string &op,
                       bool mtuRecovery = false);
    void doSagTask(const std::vector<std::string>& keys, const std::vector<FieldValueTuple>& data, const std::string& op);
    void doTask(Consumer &consumer) override;
    void doPortTableTask(const std::string& key, const std::vector<FieldValueTuple>& data, const std::string& op);
    void indexIpv6Prefix(const std::string &tableName, const std::vector<std::string> &keys, const std::string &op);
    void removeEmptyMtuInterface(const std::string &parent, const std::string &alias);
    bool processMtuTasks(const std::string &parent, int mtu, bool retryOnly);
    bool replayIpv6Addresses(const std::string &alias, const Ipv6Prefixes &prefixes);

    bool isIntfStateOk(const std::string &alias);
    bool isIntfCreated(const std::string &alias);
    bool isIntfChangeVrf(const std::string &alias, const std::string &vrfName);
    int getIntfIpCount(const std::string &alias);
    void buildIntfReplayList(void);
    void setWarmReplayDoneState();

    void addLoopbackIntf(const std::string &alias);
    void delLoopbackIntf(const std::string &alias);
    void flushLoopbackIntfs(void);

    bool getParentState(const std::string &alias, const std::string &field, std::string &value);
    void addHostSubIntf(const std::string&intf, const std::string &subIntf, const std::string &vlan);
    std::string setHostSubIntfMtu(const std::string &alias, const std::string &mtu, const std::string &parent_mtu,
                                 bool requireSuccess = false);
    bool setIntfAdminStatus(const std::string &alias, const std::string &admin_status);
    std::string setHostSubIntfAdminStatus(const std::string &alias, const std::string &admin_status, const std::string &parent_admin_status);
    void removeHostSubIntf(const std::string &subIntf);
    void setSubIntfStateOk(const std::string &alias);
    void removeSubIntfState(const std::string &alias);
    void delIpv6LinkLocalNeigh(const std::string &alias);

    bool setIntfProxyArp(const std::string &alias, const std::string &proxy_arp);
    bool setIntfGratArp(const std::string &alias, const std::string &grat_arp);

    void updateSubIntfAdminStatus(const std::string &alias, const std::string &admin);
    void updateSagMac(const std::string &macAddr);
    bool enableIpv6Flag(const std::string&);
    void replayLLIntfAddresses(const std::string &alias);

    bool m_replayDone {false};
};

}

#endif
