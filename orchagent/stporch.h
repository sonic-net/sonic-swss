#ifndef SWSS_STPORCH_H
#define SWSS_STPORCH_H

#include <map>
#include <set>
#include "orch.h"

#define STP_INVALID_INSTANCE 0xFFFF
#define APP_STP_INST_PORT_FLUSH_TABLE_NAME "STP_INST_PORT_FLUSH_TABLE"
/*
 * CONFIG_DB STP_EXTERNAL|GLOBAL hold=enabled: a spanning tree outside
 * orchagent (not the stpd container) maps VLANs into instances through
 * STP_VLAN_INSTANCE_TABLE. Until it does, each VLAN is held in an STP
 * instance with no STP port, where no port forwards, instead of the
 * switch's default instance, where every port forwards.
 */
#define CFG_STP_EXTERNAL_TABLE_NAME "STP_EXTERNAL"
#define STP_EXTERNAL_GLOBAL_KEY "GLOBAL"
#define STP_EXTERNAL_HOLD_FIELD "hold"
#define STATE_STP_HOLD_INSTANCE_FIELD "hold_instance"

typedef enum _stp_state
{
    STP_STATE_DISABLED				= 0,
	STP_STATE_BLOCKING				= 1,
	STP_STATE_LISTENING				= 2,
	STP_STATE_LEARNING				= 3,
	STP_STATE_FORWARDING			= 4,
	STP_STATE_INVALID               = 5
}stp_state;

typedef struct StpInstEntry
{
    sai_object_id_t stp_inst_oid;
    std::set<std::string> stp_inst_vlan_list;
} StpInstEntry;


class StpOrch : public Orch
{
public:
    StpOrch(DBConnector *db, DBConnector *stateDb, vector<string> &tableNames, DBConnector *cfgDb = nullptr);
    bool stpVlanFdbFlush(string vlan_alias);
    bool updateMaxStpInstance(uint32_t max_stp_instance);
    bool removeStpPorts(Port &port);
    bool removeVlanFromStpInstance(string vlan, sai_uint16_t stp_instance);

    /* The holding instance a new VLAN is placed in, or SAI_NULL_OBJECT_ID
     * when no hold is configured (the VLAN stays in the default instance). */
    sai_object_id_t getHoldStpInstance() const { return m_holdStpId; }
    /* PortsOrch: a VLAN it placed in the holding instance, and a VLAN it removed. */
    void addHeldVlan(const string &vlan_alias);
    void removeHeldVlan(const string &vlan_alias);

private:
    unique_ptr<Table> m_stpTable;
    std::map<sai_uint16_t, sai_object_id_t> m_stpInstToOid;//Mapping from STP instance id to corresponding object id
    sai_object_id_t m_defaultStpId;
    std::map<sai_uint16_t, StpInstEntry> m_vlanAliasToStpInstanceMap;

    sai_uint16_t m_maxStpInstance;

    sai_object_id_t m_holdStpId = SAI_NULL_OBJECT_ID;
    std::set<std::string> m_heldVlans;

    bool readHoldConfig(DBConnector *cfgDb);
    bool startHold();
    bool stopHold();
    void doStpExternalTask(Consumer &consumer);
    
    void doStpTask(Consumer &consumer);
    void doStpPortStateTask(Consumer &consumer);
    void doStpFastageTask(Consumer &consumer);
    void doStpVlanIntfFlushTask(Consumer &consumer);
    void doMstInstPortFlushTask(Consumer &consumer);
    
    sai_object_id_t addStpInstance(sai_uint16_t stp_instance);
    bool removeStpInstance(sai_uint16_t stp_instance);
    bool addVlanToStpInstance(string vlan, sai_uint16_t stp_instance);
    sai_object_id_t getStpInstanceOid(sai_uint16_t stp_instance);
    
    sai_object_id_t addStpPort(Port &port, sai_uint16_t stp_instance);
    bool removeStpPort(Port &port, sai_uint16_t stp_instance);
    sai_stp_port_state_t getStpSaiState(sai_uint8_t stp_state);
    bool updateStpPortState(Port &port, sai_uint16_t stp_instance, sai_uint8_t stp_state);

    void doTask(Consumer& consumer);
};
#endif /* SWSS_STPORCH_H */