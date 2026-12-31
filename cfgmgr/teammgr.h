#pragma once

#include <map>
#include <set>
#include <string>

#include "dbconnector.h"
#include "netmsg.h"
#include "orch.h"
#include "producerstatetable.h"
#include <sys/types.h>

/* Failed macsec_gate teamdctl calls retried from the one-second sweep.
 * Change this to widen or narrow the budget. A teamd without the state
 * item stops here instead of being forked forever. */
#define MACSEC_GATE_MAX_PUSH_ATTEMPTS 5

/* Failed "teamdctl port remove" calls while the member is still enslaved.
 * The delete is reprocessed on each pass; past this many the delete is
 * dropped instead of retrying for as long as teamd keeps rejecting it. */
#define MACSEC_MEMBER_REMOVE_MAX_ATTEMPTS 5

namespace swss {

class TeamMgr : public Orch
{
public:
    TeamMgr(DBConnector *cfgDb, DBConnector *appDb, DBConnector *staDb,
            const std::vector<TableConnector> &tables);

    void doTask() override;
    void cleanTeamProcesses();
    bool setLagSysmac(const std::string &alias, std::string &sys_mac);

private:
    Table m_cfgMetadataTable;   // To retrieve MAC address
    Table m_cfgPortTable;
    Table m_cfgLagTable;
    Table m_cfgLagMemberTable;
    Table m_statePortTable;
    Table m_stateLagTable;
    Table m_stateMACsecIngressSATable;
    DBConnector *m_stateDb;

    ProducerStateTable m_appPortTable;
    ProducerStateTable m_appLagTable;

    struct LagRunnerAttrs
    {
        int min_links = 0;
        bool fallback = false;
        uint16_t fallback_timeout = 90;
        bool fast_rate = false;
        bool active = true;
    };

    std::set<std::string> m_lagList;
    std::map<std::string, LagRunnerAttrs> m_lagRunnerAttrs;
    // LAGs whose recreate did not complete; members are re-added once teamd is back.
    std::set<std::string> m_lagRecreatePending;

    /* Desired per-member macsec_gate, derived from CONFIG_DB + STATE_DB.
     * Closed (false) while MACsec is attached and the member has no ingress SA.
     * m_macsecGatePushed is the last value teamd accepted. It is recorded as
     * open only after this process successfully adds the member. A missing
     * entry on an already-enslaved MACsec member is unknown (warm start), not
     * open. A member with no MACsec and no pushed entry is left alone.
     * m_macsecGatePushAttempts counts failed pushes; the sweep stops at
     * MACSEC_GATE_MAX_PUSH_ATTEMPTS until a new MACsec event. */
    std::map<std::string, std::map<std::string, bool>> m_macsecMemberGate;
    std::map<std::string, std::map<std::string, bool>> m_macsecGatePushed;
    std::map<std::string, std::map<std::string, int>> m_macsecGatePushAttempts;
    /* Failed port-remove attempts per member. Cleared once the member has
     * actually left teamd. */
    std::map<std::string, std::map<std::string, int>> m_macsecMemberRemoveAttempts;

    MacAddress m_mac;

    void doTask(Consumer &consumer) override;
    void doLagTask(Consumer &consumer);
    void doLagMemberTask(Consumer &consumer);
    void doPortUpdateTask(Consumer &consumer);
    void doMacsecIngressSaTask(Consumer &consumer);
    void doMacsecPortTask(Consumer &consumer);

    /* MACsec member pull: drive teamd's per-member runner.macsec_gate from
     * STATE_DB MACsec SA presence, so a member whose MACsec session is down is
     * taken out of the LACP distributor by teamd itself, on both ends, without
     * touching the link. */
    bool hasMACsecIngressSA(const std::string &port);
    bool setLagMemberMacsecGate(const std::string &lag, const std::string &member, bool gate);
    void applyMacsecMemberGate(const std::string &lag, const std::string &member, bool gate);
    void evaluateMacsecMemberGate(const std::string &port);
    void evaluateMacsecMembersOfLag(const std::string &lag);
    void retryMacsecMemberGates();
    void forgetMacsecMemberGate(const std::string &lag, const std::string &member);
    void forgetMacsecPortGates(const std::string &port);
    void forgetMacsecLagGates(const std::string &lag);
    void resetMacsecGatePushAttempts(const std::string &lag, const std::string &member);
    void resetMacsecMemberRemoveAttempts(const std::string &lag, const std::string &member);

    task_process_status addLag(const std::string &alias, int min_links, bool fall_back, bool fast_rate, int fallback_timeout = 0, bool active = true);
    bool removeLag(const std::string &alias);
    task_process_status addLagMember(const std::string &lag, const std::string &member);
    bool removeLagMember(const std::string &lag, const std::string &member);

    bool setLagAdminStatus(const std::string &alias, const std::string &admin_status);
    bool setLagMtu(const std::string &alias, const std::string &mtu);
    bool setLagLearnMode(const std::string &alias, const std::string &learn_mode);
    bool setLagTpid(const std::string &alias, const std::string &tpid);
    int update_kernel(const std::string &alias, const std::string &system_mac);
    bool setLagRunnerAttrs(const std::string &alias, const LagRunnerAttrs &attrs);
    bool setLagRunnerAttr(const std::string &alias, const std::string &item_path,
                          const std::string &value);
    void resyncLagMembers(const std::string &alias);

    bool isPortEnslaved(const std::string &);
    bool isLagMemberInTeamd(const std::string &lag, const std::string &member);
    bool isTeamdRunning(const std::string &alias);
    bool findPortMaster(std::string &, const std::string &);
    bool checkPortIffUp(const std::string &);
    bool isPortStateOk(const std::string&);
    bool isLagStateOk(const std::string&);
    bool isMACsecAttached(const std::string &);
    bool isMACsecIngressSAOk(const std::string &);
    uint16_t generateLacpKey(const std::string&);
};

}
