#ifndef __STPMGR__
#define __STPMGR__

#include <set>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <bitset>
#include <vector>
#include <string>
#include <unordered_set>

#include "dbconnector.h"
#include "netmsg.h"
#include "orch.h"
#include "producerstatetable.h"
#include <stddef.h>
#include <algorithm>

// We remove PACKED definitions, only keep ALIGNED
#if defined(__GNUC__)
#define ALIGNED(x) __attribute__((aligned(x)))
#else
#define ALIGNED(x)
#endif

#ifndef STPMGRD_SOCK_NAME
#define STPMGRD_SOCK_NAME "/var/run/stpmgrd.sock"
#endif

#define TAGGED_MODE    1
#define UNTAGGED_MODE  0
#define INVALID_MODE  -1

#define MAX_VLANS 4096
#define MIN_VLAN_ID 1
#define MAX_VLAN_ID 4095

// Maximum number of instances supported
#define L2_INSTANCE_MAX             MAX_VLANS
#define STP_DEFAULT_MAX_INSTANCES   255
#define INVALID_INSTANCE            -1

#define GET_FIRST_FREE_INST_ID(_idx) \
    while (_idx < (int)l2InstPool.size() && l2InstPool.test(_idx)) ++_idx; \
    l2InstPool.set(_idx)

#define FREE_INST_ID(_idx) l2InstPool.reset(_idx)
#define FREE_ALL_INST_ID() l2InstPool.reset()
#define IS_INST_ID_AVAILABLE() (l2InstPool.count() < max_stp_instances)

#ifndef STPD_SOCK_NAME
#define STPD_SOCK_NAME "/var/run/stpipc.sock"
#endif

// Enumerations must match stp_ipc.h
typedef enum L2_PROTO_MODE {
    L2_NONE,
    L2_PVSTP,
    L2_MSTP
}L2_PROTO_MODE;


typedef enum LinkType {
    AUTO =              0,      // Auto
    POINT_TO_POINT =    1,      // Point-to-point
    SHARED =            2       // Shared
} LinkType;

typedef enum STP_MSG_TYPE {
    STP_INVALID_MSG,
    STP_INIT_READY,
    STP_BRIDGE_CONFIG,
    STP_VLAN_CONFIG,
    STP_VLAN_PORT_CONFIG,
    STP_PORT_CONFIG,
    STP_VLAN_MEM_CONFIG,
    STP_STPCTL_MSG,
    STP_MST_GLOBAL_CONFIG,
    STP_MST_INST_CONFIG,
    STP_MST_VLAN_PORT_LIST_CONFIG,
    STP_MST_INST_PORT_CONFIG,
    STP_MAX_MSG
} STP_MSG_TYPE;

typedef enum STP_CTL_TYPE {
    STP_CTL_HELP,
    STP_CTL_DUMP_ALL,
    STP_CTL_DUMP_GLOBAL,
    STP_CTL_DUMP_VLAN_ALL,
    STP_CTL_DUMP_VLAN,
    STP_CTL_DUMP_INTF,
    STP_CTL_SET_LOG_LVL,
    STP_CTL_DUMP_NL_DB,
    STP_CTL_DUMP_NL_DB_INTF,
    STP_CTL_DUMP_LIBEV_STATS,
    STP_CTL_SET_DBG,
    STP_CTL_CLEAR_ALL,
    STP_CTL_CLEAR_VLAN,
    STP_CTL_CLEAR_INTF,
    STP_CTL_CLEAR_VLAN_INTF,
    STP_CTL_MAX
} STP_CTL_TYPE;

// Remove PACKED, add ALIGNED(4)
typedef struct STP_IPC_MSG {
    int          msg_type;
    unsigned int msg_len;
    L2_PROTO_MODE proto_mode;
    char         data[0];
} ALIGNED(4) STP_IPC_MSG;

#define STP_SET_COMMAND 1
#define STP_DEL_COMMAND 0

// Add padding for alignment if needed (compare to stp_ipc.h)
typedef struct STP_INIT_READY_MSG {
    uint8_t  opcode; // enable/disable
    uint16_t max_stp_instances;
    // Example: potential extra padding if alignment warnings arise
    // uint8_t  padding[1];
} __attribute__((packed)) STP_INIT_READY_MSG;

// Add padding for alignment if needed
typedef struct STP_BRIDGE_CONFIG_MSG {
    uint8_t opcode;       // enable/disable
    uint8_t stp_mode;
    int     rootguard_timeout;
    uint8_t base_mac_addr[6];
    // Potential padding for alignment:
    // uint8_t padding[2];
} __attribute__((packed)) STP_BRIDGE_CONFIG_MSG;

// Must match the version in stp_ipc.h exactly
typedef struct PORT_ATTR {
    char   intf_name[IFNAMSIZ]; // 16 bytes typically
    int8_t mode;
    uint8_t enabled;
} PORT_ATTR;

// Must match the version in stp_ipc.h exactly
typedef struct STP_VLAN_CONFIG_MSG {
    uint8_t   opcode;      // enable/disable
    uint8_t   newInstance;
    int       vlan_id;
    int       inst_id;
    int       forward_delay;
    int       hello_time;
    int       max_age;
    int       priority;
    int       count;
    PORT_ATTR port_list[0];
} __attribute__((packed))  STP_VLAN_CONFIG_MSG;

typedef struct STP_VLAN_PORT_CONFIG_MSG {
    uint8_t opcode;  // enable/disable
    int     vlan_id;
    char    intf_name[IFNAMSIZ];
    int     inst_id;
    int     path_cost;
    int     priority;
} __attribute__((packed))  STP_VLAN_PORT_CONFIG_MSG;

typedef struct VLAN_ATTR {
    int8_t mode;
    uint8_t padding[3];  // Explicit padding for alignment
    int   inst_id;
    int   vlan_id;
} VLAN_ATTR;

typedef struct VLAN_LIST{
    uint16_t    vlan_id;
}VLAN_LIST;


typedef struct STP_PORT_CONFIG_MSG {
    uint8_t     opcode;             // enable/disable
    char        intf_name[IFNAMSIZ];
    uint8_t     enabled;
    uint8_t     root_guard;
    uint8_t     bpdu_guard;
    uint8_t     bpdu_guard_do_disable;
    uint8_t     portfast;           // PVST only
    uint8_t     uplink_fast;        // PVST only
    uint8_t     edge_port;          // MSTP only
    LinkType    link_type;          // MSTP only
    int         path_cost;
    int         priority;
    int         count;
    VLAN_ATTR   vlan_list[0];
} STP_PORT_CONFIG_MSG;

typedef struct STP_VLAN_MEM_CONFIG_MSG {
    uint8_t opcode;   // enable/disable
    uint8_t enabled;
    int8_t  mode;
    uint8_t padding;  // Explicit padding for alignment
    int     vlan_id;
    int     inst_id;
    char    intf_name[IFNAMSIZ];
    int     path_cost;
    int     priority;
} STP_VLAN_MEM_CONFIG_MSG;

typedef struct STP_MST_GLOBAL_CONFIG_MSG {
    uint8_t     opcode; // enable/disable
    uint32_t    revision_number;
    char        name[32];
    uint8_t     forward_delay;
    uint8_t     hello_time;
    uint8_t     max_age;
    uint8_t     max_hops;
}__attribute__ ((packed))STP_MST_GLOBAL_CONFIG_MSG;

typedef struct MST_INST_CONFIG_MSG {
    uint8_t         opcode;     // enable/disable
    uint16_t        mst_id;     // MST instance ID
    int             priority;   // Bridge priority
    uint16_t        vlan_count; // Number of VLANs in this instance
    VLAN_LIST       vlan_list[0]; // Flexible array for VLAN IDs
} __attribute__((packed)) MST_INST_CONFIG_MSG;

typedef struct STP_MST_INSTANCE_CONFIG_MSG {
    uint8_t             mst_count;
    MST_INST_CONFIG_MSG mst_list[0];
} STP_MST_INSTANCE_CONFIG_MSG;

typedef struct STP_MST_INST_PORT_CONFIG_MSG {
    uint8_t     opcode;         // enable/disable
    char        intf_name[IFNAMSIZ];  // Interface name
    uint16_t    mst_id;         // MST instance ID
    int         path_cost;      // Path cost
    int         priority;       // Port priority
} __attribute__((packed)) STP_MST_INST_PORT_CONFIG_MSG;

typedef struct PORT_LIST {
    char        intf_name[IFNAMSIZ];
    int8_t      tagging_mode;
} PORT_LIST;

typedef struct STP_MST_VLAN_PORT_MAP {
    uint16_t    vlan_id;
    uint16_t    port_count;
    int8_t      stp_mode;
    uint8_t     add;
    PORT_LIST   port_list[0];
} STP_MST_VLAN_PORT_MAP;

namespace swss {

class StpMgr : public Orch
{
public:
    StpMgr(DBConnector *cfgDb, DBConnector *appDb, DBConnector *stateDb,
           const std::vector<TableConnector> &tables);

    using Orch::doTask;
    void ipcInitStpd();
    int  sendMsgStpd(STP_MSG_TYPE msgType, uint32_t msgLen, void *data, L2_PROTO_MODE protocol);
    MacAddress macAddress;
    bool isPortInitDone(DBConnector *app_db);
    uint16_t getStpMaxInstances(void);    

private:
    Table m_cfgStpGlobalTable;
    Table m_cfgStpVlanTable;
    Table m_cfgStpVlanPortTable;
    Table m_cfgStpPortTable;
    Table m_cfgLagMemberTable;
    Table m_cfgVlanTable;
    Table m_cfgVlanMemberTable;
    Table m_stateVlanTable;
    Table m_stateVlanMemberTable;
    Table m_stateLagTable;
    Table m_stateStpTable;
    Table m_cfgMstGlobalTable;
    Table m_cfgMstInstTable;
    Table m_cfgMstInstPortTable;

    std::bitset<L2_INSTANCE_MAX> l2InstPool;
    int stpd_fd;
    enum L2_PROTO_MODE l2ProtoEnabled;
    int m_vlanInstMap[MAX_VLANS];
    bool portCfgDone;
    uint16_t max_stp_instances;
    std::map<std::string, int> m_lagMap;

    bool stpGlobalTask;
    bool stpVlanTask;
    bool stpVlanPortTask;
    bool stpPortTask;
    bool stpMstInstTask;

    void doTask(Consumer &consumer);
    void doStpGlobalTask(Consumer &consumer);
    void doStpVlanTask(Consumer &consumer);
    void doStpVlanPortTask(Consumer &consumer);
    void doStpPortTask(Consumer &consumer);
    void doVlanMemUpdateTask(Consumer &consumer);
    void doCfgVlanMemUpdateTask(Consumer &consumer);
    void doLagMemUpdateTask(Consumer &consumer);
    void doStpMstGlobalTask(Consumer &consumer);
    void doStpMstInstTask(Consumer &consumer);
    void doStpMstInstPortTask(Consumer &consumer);

    bool isVlanStateOk(const std::string &alias);
    bool isLagStateOk(const std::string &alias);
    bool isStpPortEmpty();
    bool isStpEnabled(const std::string &intf_name);
    int getAllVlanMem(const std::string &vlanKey, std::vector<PORT_ATTR>& port_list);
    int collectVlanMembersFromTable(Table &tbl, const std::string &vlanKey,
                                    std::vector<PORT_ATTR>& port_list);
    void collectMstReplayVlanIds(std::vector<uint16_t> &vlan_ids);
    int getAllPortVlan(const std::string &intfKey, std::vector<VLAN_ATTR>& vlan_list);
    int8_t getVlanMemMode(const std::string &key);
    int allocL2Instance(uint32_t vlan_id);
    void deallocL2Instance(uint32_t vlan_id);
    bool isLagEmpty(const std::string &key);
    bool populateStpPortConfigFromFvs(STP_PORT_CONFIG_MSG *msg,
                                      const std::vector<FieldValueTuple> &fvs);
    void processStpPortAttr(const std::string op, std::vector<FieldValueTuple>&tupEntry, const std::string intfName);
    void processStpVlanPortAttr(const std::string op, uint32_t vlan_id, const std::string intfName,
                    std::vector<FieldValueTuple>&tupEntry);
    void processStpMstInstPortAttr(const std::string op, uint16_t mst_id, const std::string intfName,
                                       std::vector<FieldValueTuple>&tupEntry);
    void processStpMstInstVlanPortList(const std::vector<uint16_t>& vlan_ids, bool add);
    void sendMstVlanPortList(uint16_t vlan_id, const std::string &intfName,
                             int8_t tagging_mode, bool add);
    void sendMstVlanMembershipForPort(const std::string &intfName);
    bool parseVlanList(const std::string &vlanStr, std::vector<uint16_t> &vlanList);
    void updateVlanInstanceMap(int instance, const std::vector<uint16_t>&newVlanList, bool operation);
    bool isInstanceMapped(uint16_t instance);
    std::vector<std::string> getVlanAliasesForInstance(uint16_t instance);
    
    
};

}
#endif
