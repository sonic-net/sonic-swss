extern "C" {
#include <saiobject.h>
#include <saistatus.h>
#include <saiswitch.h>
}

#include "sai.h"
#include "copporch.h"
#include "portsorch.h"
#include "switchorch.h"
#include "flexcounterorch.h"
#include "tokenize.h"
#include "logger.h"
#include "sai_serialize.h"
#include "schema.h"
#include "directory.h"
#include "flow_counter_handler.h"
#include "timer.h"
#include "p4orch/p4orch.h"

#include <inttypes.h>
#include <sstream>
#include <iostream>
#include <algorithm>

using namespace swss;
using namespace std;

extern sai_hostif_api_t*           sai_hostif_api;
extern sai_policer_api_t*          sai_policer_api;
extern sai_switch_api_t*           sai_switch_api;
extern sai_port_api_t*             sai_port_api;
extern sai_scheduler_api_t*        sai_scheduler_api;
extern sai_scheduler_group_api_t*  sai_scheduler_group_api;
extern sai_queue_api_t*            sai_queue_api;

extern sai_object_id_t      gSwitchId;
extern PortsOrch*           gPortsOrch;
extern SwitchOrch*          gSwitchOrch;
extern Directory<Orch*>     gDirectory;
extern bool                 gIsNatSupported;
extern bool                 gTraditionalFlexCounter;

extern P4Orch *gP4Orch;

#define FLEX_COUNTER_UPD_INTERVAL 1

static map<string, sai_meter_type_t> policer_meter_map = {
    {"packets", SAI_METER_TYPE_PACKETS},
    {"bytes", SAI_METER_TYPE_BYTES}
};

static map<string, sai_policer_mode_t> policer_mode_map = {
    {"sr_tcm", SAI_POLICER_MODE_SR_TCM},
    {"tr_tcm", SAI_POLICER_MODE_TR_TCM},
    {"storm",  SAI_POLICER_MODE_STORM_CONTROL}
};

static map<string, sai_policer_color_source_t> policer_color_aware_map = {
    {"aware", SAI_POLICER_COLOR_SOURCE_AWARE},
    {"blind", SAI_POLICER_COLOR_SOURCE_BLIND}
};

static map<string, sai_hostif_trap_type_t> trap_id_map = {
    {"stp", SAI_HOSTIF_TRAP_TYPE_STP},
    {"lacp", SAI_HOSTIF_TRAP_TYPE_LACP},
    {"eapol", SAI_HOSTIF_TRAP_TYPE_EAPOL},
    {"lldp", SAI_HOSTIF_TRAP_TYPE_LLDP},
    {"pvrst", SAI_HOSTIF_TRAP_TYPE_PVRST},
    {"igmp_query", SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_QUERY},
    {"igmp_leave", SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_LEAVE},
    {"igmp_v1_report", SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_V1_REPORT},
    {"igmp_v2_report", SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_V2_REPORT},
    {"igmp_v3_report", SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_V3_REPORT},
    {"sample_packet", SAI_HOSTIF_TRAP_TYPE_SAMPLEPACKET},
    {"switch_cust_range", SAI_HOSTIF_TRAP_TYPE_SWITCH_CUSTOM_RANGE_BASE},
    {"arp_req", SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST},
    {"arp_resp", SAI_HOSTIF_TRAP_TYPE_ARP_RESPONSE},
    {"dhcp", SAI_HOSTIF_TRAP_TYPE_DHCP},
    {"ospf", SAI_HOSTIF_TRAP_TYPE_OSPF},
    {"pim", SAI_HOSTIF_TRAP_TYPE_PIM},
    {"vrrp", SAI_HOSTIF_TRAP_TYPE_VRRP},
    {"bgp", SAI_HOSTIF_TRAP_TYPE_BGP},
    {"dhcpv6", SAI_HOSTIF_TRAP_TYPE_DHCPV6},
    {"ospfv6", SAI_HOSTIF_TRAP_TYPE_OSPFV6},
    {"isis", SAI_HOSTIF_TRAP_TYPE_ISIS},
    {"vrrpv6", SAI_HOSTIF_TRAP_TYPE_VRRPV6},
    {"bgpv6", SAI_HOSTIF_TRAP_TYPE_BGPV6},
    {"neigh_discovery", SAI_HOSTIF_TRAP_TYPE_IPV6_NEIGHBOR_DISCOVERY},
    {"mld_v1_v2", SAI_HOSTIF_TRAP_TYPE_IPV6_MLD_V1_V2},
    {"mld_v1_report", SAI_HOSTIF_TRAP_TYPE_IPV6_MLD_V1_REPORT},
    {"mld_v1_done", SAI_HOSTIF_TRAP_TYPE_IPV6_MLD_V1_DONE},
    {"mld_v2_report", SAI_HOSTIF_TRAP_TYPE_MLD_V2_REPORT},
    {"ip2me", SAI_HOSTIF_TRAP_TYPE_IP2ME},
    {"ssh", SAI_HOSTIF_TRAP_TYPE_SSH},
    {"snmp", SAI_HOSTIF_TRAP_TYPE_SNMP},
    {"router_custom_range", SAI_HOSTIF_TRAP_TYPE_ROUTER_CUSTOM_RANGE_BASE},
    {"l3_mtu_error", SAI_HOSTIF_TRAP_TYPE_L3_MTU_ERROR},
    {"ttl_error", SAI_HOSTIF_TRAP_TYPE_TTL_ERROR},
    {"udld", SAI_HOSTIF_TRAP_TYPE_UDLD},
    {"bfd", SAI_HOSTIF_TRAP_TYPE_BFD},
    {"bfdv6", SAI_HOSTIF_TRAP_TYPE_BFDV6},
    {"src_nat_miss", SAI_HOSTIF_TRAP_TYPE_SNAT_MISS},
    {"dest_nat_miss", SAI_HOSTIF_TRAP_TYPE_DNAT_MISS},
    {"ldp", SAI_HOSTIF_TRAP_TYPE_LDP},
    {"bfd_micro", SAI_HOSTIF_TRAP_TYPE_BFD_MICRO},
    {"bfdv6_micro", SAI_HOSTIF_TRAP_TYPE_BFDV6_MICRO},
    {"neighbor_miss", SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS}
};

/*
 * List of default supported traps used as a fallback when the vendor SAI
 * does not support capability query for the HOSTIF object.
 */
const vector<sai_hostif_trap_type_t> default_supported_trap_ids = {
    SAI_HOSTIF_TRAP_TYPE_STP,
    SAI_HOSTIF_TRAP_TYPE_LACP,
    SAI_HOSTIF_TRAP_TYPE_EAPOL,
    SAI_HOSTIF_TRAP_TYPE_LLDP,
    SAI_HOSTIF_TRAP_TYPE_PVRST,
    SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_QUERY,
    SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_LEAVE,
    SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_V1_REPORT,
    SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_V2_REPORT,
    SAI_HOSTIF_TRAP_TYPE_IGMP_TYPE_V3_REPORT,
    SAI_HOSTIF_TRAP_TYPE_SAMPLEPACKET,
    SAI_HOSTIF_TRAP_TYPE_SWITCH_CUSTOM_RANGE_BASE,
    SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST,
    SAI_HOSTIF_TRAP_TYPE_ARP_RESPONSE,
    SAI_HOSTIF_TRAP_TYPE_DHCP,
    SAI_HOSTIF_TRAP_TYPE_OSPF,
    SAI_HOSTIF_TRAP_TYPE_PIM,
    SAI_HOSTIF_TRAP_TYPE_VRRP,
    SAI_HOSTIF_TRAP_TYPE_BGP,
    SAI_HOSTIF_TRAP_TYPE_DHCPV6,
    SAI_HOSTIF_TRAP_TYPE_OSPFV6,
    SAI_HOSTIF_TRAP_TYPE_ISIS,
    SAI_HOSTIF_TRAP_TYPE_VRRPV6,
    SAI_HOSTIF_TRAP_TYPE_BGPV6,
    SAI_HOSTIF_TRAP_TYPE_IPV6_NEIGHBOR_DISCOVERY,
    SAI_HOSTIF_TRAP_TYPE_IPV6_MLD_V1_V2,
    SAI_HOSTIF_TRAP_TYPE_IPV6_MLD_V1_REPORT,
    SAI_HOSTIF_TRAP_TYPE_IPV6_MLD_V1_DONE,
    SAI_HOSTIF_TRAP_TYPE_MLD_V2_REPORT,
    SAI_HOSTIF_TRAP_TYPE_IP2ME,
    SAI_HOSTIF_TRAP_TYPE_SSH,
    SAI_HOSTIF_TRAP_TYPE_SNMP,
    SAI_HOSTIF_TRAP_TYPE_ROUTER_CUSTOM_RANGE_BASE,
    SAI_HOSTIF_TRAP_TYPE_L3_MTU_ERROR,
    SAI_HOSTIF_TRAP_TYPE_TTL_ERROR,
    SAI_HOSTIF_TRAP_TYPE_UDLD,
    SAI_HOSTIF_TRAP_TYPE_BFD,
    SAI_HOSTIF_TRAP_TYPE_BFDV6,
    SAI_HOSTIF_TRAP_TYPE_SNAT_MISS,
    SAI_HOSTIF_TRAP_TYPE_DNAT_MISS,
    SAI_HOSTIF_TRAP_TYPE_LDP,
    SAI_HOSTIF_TRAP_TYPE_BFD_MICRO,
    SAI_HOSTIF_TRAP_TYPE_BFDV6_MICRO
    /* This list is intended to remain static and should not be updated with new traps. */
};

std::string get_trap_name_by_type(sai_hostif_trap_type_t trap_type)
{
    static map<sai_hostif_trap_type_t, string> trap_name_to_id_map;
    if (trap_name_to_id_map.empty())
    {
        for (const auto &kv : trap_id_map)
        {
            trap_name_to_id_map.emplace(kv.second, kv.first);
        }
    }

    auto it = trap_name_to_id_map.find(trap_type);
    if (it == trap_name_to_id_map.end())
    {
        return "";
    }

    return it->second;
}

static map<string, sai_packet_action_t> packet_action_map = {
    {"drop", SAI_PACKET_ACTION_DROP},
    {"forward", SAI_PACKET_ACTION_FORWARD},
    {"copy", SAI_PACKET_ACTION_COPY},
    {"copy_cancel", SAI_PACKET_ACTION_COPY_CANCEL},
    {"trap", SAI_PACKET_ACTION_TRAP},
    {"log", SAI_PACKET_ACTION_LOG},
    {"deny", SAI_PACKET_ACTION_DENY},
    {"transit", SAI_PACKET_ACTION_TRANSIT}
};

const string default_trap_group = "default";
const vector<sai_hostif_trap_type_t> default_trap_ids = {
    SAI_HOSTIF_TRAP_TYPE_TTL_ERROR
};

const uint HOSTIF_TRAP_COUNTER_POLLING_INTERVAL_MS = 10000;
const uint POLICER_COUNTER_POLLING_INTERVAL_MS = 10000;

static const std::vector<std::pair<sai_policer_stat_t, const char*>> policer_stat_wishlist = {
    {SAI_POLICER_STAT_PACKETS,        "SAI_POLICER_STAT_PACKETS"},
    {SAI_POLICER_STAT_ATTR_BYTES,     "SAI_POLICER_STAT_ATTR_BYTES"},
    {SAI_POLICER_STAT_GREEN_PACKETS,  "SAI_POLICER_STAT_GREEN_PACKETS"},
    {SAI_POLICER_STAT_GREEN_BYTES,    "SAI_POLICER_STAT_GREEN_BYTES"},
    {SAI_POLICER_STAT_YELLOW_PACKETS, "SAI_POLICER_STAT_YELLOW_PACKETS"},
    {SAI_POLICER_STAT_YELLOW_BYTES,   "SAI_POLICER_STAT_YELLOW_BYTES"},
    {SAI_POLICER_STAT_RED_PACKETS,    "SAI_POLICER_STAT_RED_PACKETS"},
    {SAI_POLICER_STAT_RED_BYTES,      "SAI_POLICER_STAT_RED_BYTES"},
};

CoppOrch::CoppOrch(DBConnector* db, string tableName) :
    Orch(db, tableName),
    m_counter_db(std::shared_ptr<DBConnector>(new DBConnector("COUNTERS_DB", 0, false, "", true))),
    m_asic_db(std::shared_ptr<DBConnector>(new DBConnector("ASIC_DB", 0))),
    m_state_db(std::shared_ptr<DBConnector>(new DBConnector("STATE_DB", 0, false, "", true))),
    m_counter_table(std::unique_ptr<Table>(new Table(m_counter_db.get(), COUNTERS_TRAP_NAME_MAP))),
    m_vidToRidTable(std::unique_ptr<Table>(new Table(m_asic_db.get(), "VIDTORID"))),
    m_trap_counter_manager(HOSTIF_TRAP_COUNTER_FLEX_COUNTER_GROUP, StatsMode::READ, HOSTIF_TRAP_COUNTER_POLLING_INTERVAL_MS, false),
    m_policerCounterTable(std::unique_ptr<Table>(new Table(m_counter_db.get(), COUNTERS_POLICER_NAME_MAP))),
    m_policer_counter_manager(COPP_STATS_COUNTER_FLEX_COUNTER_GROUP, StatsMode::READ, POLICER_COUNTER_POLLING_INTERVAL_MS, false),
    m_trapCapabilityTable(std::unique_ptr<Table>(new Table(m_state_db.get(), STATE_COPP_TRAP_CAPABILITY_TABLE_NAME))),
    m_trapTable(std::unique_ptr<Table>(new Table(m_state_db.get(), STATE_COPP_TRAP_TABLE_NAME)))
{
    SWSS_LOG_ENTER();
    auto intervT = timespec { .tv_sec = FLEX_COUNTER_UPD_INTERVAL , .tv_nsec = 0 };
    m_FlexCounterUpdTimer = new SelectableTimer(intervT);
    auto executorT = new ExecutableTimer(m_FlexCounterUpdTimer, this, "FLEX_COUNTER_UPD_TIMER");
    Orch::addExecutor(executorT);

    /* Query SAI for supported trap IDs and publish to STATE_DB */
    publishTrapIdsCapability();

    /* Query SAI for policer stats support and publish to STATE_DB */
    publishPolicerStatsCapability();

    initDefaultHostIntfTable();
    initDefaultTrapGroup();
    initDefaultTrapIds();
    applyCpuQueueShaper();

};

void CoppOrch::applyCpuQueueShaper()
{
    SWSS_LOG_ENTER();

    sai_status_t status;

    // Get CPU port
    Port cpu;
    gPortsOrch->getCpuPort(cpu);
    if (cpu.m_port_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_NOTICE("CPU port not initialized, skipping CPU queue shaper");
        return;
    }

    // Get CPU queue count and list
    sai_attribute_t attr;
    attr.id = SAI_PORT_ATTR_QOS_NUMBER_OF_QUEUES;
    status = sai_port_api->get_port_attribute(cpu.m_port_id, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to get CPU port queue count, rv:%d", status);
        return;
    }

    uint32_t queue_count = attr.value.u32;
    vector<sai_object_id_t> queue_list(queue_count);

    attr.id = SAI_PORT_ATTR_QOS_QUEUE_LIST;
    attr.value.objlist.count = queue_count;
    attr.value.objlist.list = queue_list.data();
    status = sai_port_api->get_port_attribute(cpu.m_port_id, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to get CPU port queue list, rv:%d", status);
        return;
    }

    // Create scheduler: 600 pps max shaper
    sai_object_id_t scheduler_id;
    vector<sai_attribute_t> sched_attrs;
    sai_attribute_t sa;

    sa.id = SAI_SCHEDULER_ATTR_METER_TYPE;
    sa.value.s32 = SAI_METER_TYPE_PACKETS;
    sched_attrs.push_back(sa);

    sa.id = SAI_SCHEDULER_ATTR_MAX_BANDWIDTH_RATE;
    sa.value.u64 = 1234;
    sched_attrs.push_back(sa);

    status = sai_scheduler_api->create_scheduler(&scheduler_id, gSwitchId,
                (uint32_t)sched_attrs.size(), sched_attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create CPU queue shaper scheduler, rv:%d", status);
        return;
    }

    // Determine apply method: scheduler groups (default) or queue-direct (fallback)
    bool use_scheduler_groups = false;
    vector<sai_object_id_t> sched_group_list;

    attr.id = SAI_PORT_ATTR_QOS_NUMBER_OF_SCHEDULER_GROUPS;
    status = sai_port_api->get_port_attribute(cpu.m_port_id, 1, &attr);
    if (status == SAI_STATUS_SUCCESS && attr.value.u32 > 0)
    {
        uint32_t group_count = attr.value.u32;
        sched_group_list.resize(group_count);

        attr.id = SAI_PORT_ATTR_QOS_SCHEDULER_GROUP_LIST;
        attr.value.objlist.count = group_count;
        attr.value.objlist.list = sched_group_list.data();
        status = sai_port_api->get_port_attribute(cpu.m_port_id, 1, &attr);
        if (status == SAI_STATUS_SUCCESS)
        {
            use_scheduler_groups = true;
            SWSS_LOG_NOTICE("CPU port has %u scheduler groups, using scheduler group path",
                            group_count);
        }
    }

    if (!use_scheduler_groups)
    {
        SWSS_LOG_NOTICE("No scheduler groups on CPU port, falling back to queue-direct path");
    }

    // Apply to CPU queue 0 and queue 7 by direct index
    const uint32_t target_queues[] = {0, 7};
    for (auto qindex : target_queues)
    {
        if (qindex >= queue_count)
        {
            SWSS_LOG_WARN("CPU port has only %u queues, skipping queue %u",
                          queue_count, qindex);
            continue;
        }

        if (use_scheduler_groups)
        {
            // Find the scheduler group whose child list contains this queue
            sai_object_id_t target_group = SAI_NULL_OBJECT_ID;
            for (auto group_id : sched_group_list)
            {
                sai_attribute_t grp_attr;
                grp_attr.id = SAI_SCHEDULER_GROUP_ATTR_CHILD_COUNT;
                status = sai_scheduler_group_api->get_scheduler_group_attribute(
                            group_id, 1, &grp_attr);
                if (status != SAI_STATUS_SUCCESS || grp_attr.value.u32 == 0)
                {
                    continue;
                }

                uint32_t child_count = grp_attr.value.u32;
                vector<sai_object_id_t> children(child_count);
                grp_attr.id = SAI_SCHEDULER_GROUP_ATTR_CHILD_LIST;
                grp_attr.value.objlist.count = child_count;
                grp_attr.value.objlist.list = children.data();
                status = sai_scheduler_group_api->get_scheduler_group_attribute(
                            group_id, 1, &grp_attr);
                if (status != SAI_STATUS_SUCCESS)
                {
                    continue;
                }

                for (uint32_t c = 0; c < grp_attr.value.objlist.count; c++)
                {
                    if (children[c] == queue_list[qindex])
                    {
                        target_group = group_id;
                        break;
                    }
                }
                if (target_group != SAI_NULL_OBJECT_ID)
                {
                    break;
                }
            }

            if (target_group == SAI_NULL_OBJECT_ID)
            {
                SWSS_LOG_WARN("No scheduler group found for CPU queue %u, skipping", qindex);
                continue;
            }

            sai_attribute_t set_attr;
            set_attr.id = SAI_SCHEDULER_GROUP_ATTR_SCHEDULER_PROFILE_ID;
            set_attr.value.oid = scheduler_id;
            status = sai_scheduler_group_api->set_scheduler_group_attribute(
                        target_group, &set_attr);
            SWSS_LOG_NOTICE("Applied 1234 pps shaper to CPU queue %u via scheduler group, "
                            "status:%d", qindex, status);
        }
        else
        {
            sai_attribute_t set_attr;
            set_attr.id = SAI_QUEUE_ATTR_SCHEDULER_PROFILE_ID;
            set_attr.value.oid = scheduler_id;
            status = sai_queue_api->set_queue_attribute(queue_list[qindex], &set_attr);
            SWSS_LOG_NOTICE("Applied 1234 pps shaper to CPU queue %u via queue-direct, "
                            "status:%d", qindex, status);
        }
    }
}

bool CoppOrch::isTrapIdSupported(sai_hostif_trap_type_t trap_id) const
{
    return supported_trap_ids.find(trap_id) != supported_trap_ids.end();
}

void CoppOrch::updateTrapOperStatus(sai_hostif_trap_type_t trap_type, const string& hw_status)
{
    SWSS_LOG_ENTER();

    string trap_name = get_trap_name_by_type(trap_type);
    if (trap_name.empty())
    {
        SWSS_LOG_ERROR("Failed to get trap name for type %d", trap_type);
        return;
    }

    // Update or add the hw_status field in the table
    vector<FieldValueTuple> hwStatusFvs;
    hwStatusFvs.emplace_back("hw_status", hw_status);
    m_trapTable->set(trap_name, hwStatusFvs);
}

// Query SAI for trap IDs capability and publish to the COPP_TRAP_CAPABILITY_TABLE
void CoppOrch::publishTrapIdsCapability()
{
    SWSS_LOG_ENTER();

    sai_s32_list_t enum_values_capability;

    supported_trap_ids.clear();

    const auto* meta = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_HOSTIF_TRAP, SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE);
    if (!meta || !meta->isenum) 
    {
        SWSS_LOG_WARN("sai_metadata_get_attr_metadata for SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE Failed");
        return;    
    }

    vector<int32_t> values_list(meta->enummetadata->valuescount);    
    enum_values_capability.count = static_cast<uint32_t>(values_list.size());
    enum_values_capability.list = values_list.data();

    sai_status_t status = sai_query_attribute_enum_values_capability(gSwitchId,
                                                                     SAI_OBJECT_TYPE_HOSTIF_TRAP,
                                                                     SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE,
                                                                     &enum_values_capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_NOTICE("SAI capability query for SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE is failed,"
                        " falling back to default supported trap IDs");
        // Populate enum_values_capability with default_supported_trap_ids
        enum_values_capability.count = static_cast<uint32_t>(default_supported_trap_ids.size());
        values_list.assign(default_supported_trap_ids.begin(), default_supported_trap_ids.end());
        enum_values_capability.list = values_list.data();
    }

    SWSS_LOG_NOTICE("Number of supported trap IDs: %u", enum_values_capability.count);

    string trap_id_list_str;

    for (uint32_t i = 0; i < enum_values_capability.count; i++)
    {

        auto trap_str = get_trap_name_by_type(static_cast<sai_hostif_trap_type_t>(enum_values_capability.list[i]));
        if (trap_str.empty())
        {
            SWSS_LOG_NOTICE("Unknown trap id enum value: %d", enum_values_capability.list[i]);
            continue;
        }

        supported_trap_ids.insert(static_cast<sai_hostif_trap_type_t>(enum_values_capability.list[i]));

        if (!trap_id_list_str.empty())
        {          
            trap_id_list_str += ",";
        }
        trap_id_list_str += trap_str;
    }

    SWSS_LOG_NOTICE("Publishing supported trap IDs to STATE_DB");
    vector<FieldValueTuple> trapCapabilityFvs;
    trapCapabilityFvs.push_back(FieldValueTuple("trap_ids", trap_id_list_str));
    m_trapCapabilityTable->set("traps", trapCapabilityFvs);
}

void CoppOrch::initDefaultHostIntfTable()
{
    SWSS_LOG_ENTER();

    sai_object_id_t default_hostif_table_id;
    vector<sai_attribute_t> attrs;

    sai_attribute_t attr;
    attr.id = SAI_HOSTIF_TABLE_ENTRY_ATTR_TYPE;
    attr.value.s32 = SAI_HOSTIF_TABLE_ENTRY_TYPE_WILDCARD;
    attrs.push_back(attr);

    attr.id = SAI_HOSTIF_TABLE_ENTRY_ATTR_CHANNEL_TYPE;
    attr.value.s32 = SAI_HOSTIF_TABLE_ENTRY_CHANNEL_TYPE_NETDEV_PHYSICAL_PORT;
    attrs.push_back(attr);

    sai_status_t status = sai_hostif_api->create_hostif_table_entry(
        &default_hostif_table_id, gSwitchId, (uint32_t)attrs.size(), attrs.data());
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create default host interface table, rv:%d", status);
        if (handleSaiCreateStatus(SAI_API_HOSTIF, status) != task_success)
        {
            throw "CoppOrch initialization failure";
        }
    }

    SWSS_LOG_NOTICE("Create default host interface table");
}

void CoppOrch::initDefaultTrapIds()
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    vector<sai_attribute_t> trap_id_attrs;

    attr.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_TRAP;
    trap_id_attrs.push_back(attr);

    attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP;
    attr.value.oid = m_trap_group_map[default_trap_group];
    trap_id_attrs.push_back(attr);

    /*
     * Use a default trap priority > 0 to avoid undesirable packet trapping
     * behavior on some platforms that use 0 as default SAI-internal priority.
     * Note: Mellanox and Marvell platforms don't support trap priority setting.
     */

    char *platform = getenv("platform");
    if (!platform || (!strstr(platform, MLNX_PLATFORM_SUBSTRING) && (!strstr(platform, MRVL_PRST_PLATFORM_SUBSTRING))))
    {
        attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_PRIORITY;
        attr.value.u32 = 1;
        trap_id_attrs.push_back(attr);
    }

    if (!applyAttributesToTrapIds(m_trap_group_map[default_trap_group], default_trap_ids, trap_id_attrs))
    {
        SWSS_LOG_ERROR("Failed to set attributes to default trap IDs");
        throw "CoppOrch initialization failure";
    }

    SWSS_LOG_INFO("Set attributes to default trap IDs");
}

void CoppOrch::initDefaultTrapGroup()
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_DEFAULT_TRAP_GROUP;

    sai_status_t status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to get default trap group, rv:%d", status);
        task_process_status handle_status = handleSaiGetStatus(SAI_API_SWITCH, status);
        if (handle_status != task_process_status::task_success)
        {
            throw "CoppOrch initialization failure";
        }
    }

    SWSS_LOG_INFO("Get default trap group");
    m_trap_group_map[default_trap_group] = attr.value.oid;
}

void CoppOrch::getTrapIdList(vector<string> &trap_id_name_list, vector<sai_hostif_trap_type_t> &trap_id_list) const
{
    SWSS_LOG_ENTER();
    for (auto trap_id_str : trap_id_name_list)
    {
        sai_hostif_trap_type_t trap_id;
        SWSS_LOG_DEBUG("processing trap_id:%s", trap_id_str.c_str());
        trap_id = trap_id_map.at(trap_id_str);
        SWSS_LOG_DEBUG("Pushing trap_id:%d", trap_id);
        if (((trap_id == SAI_HOSTIF_TRAP_TYPE_SNAT_MISS) or (trap_id == SAI_HOSTIF_TRAP_TYPE_DNAT_MISS)) and
            (gIsNatSupported == false))
        {
            SWSS_LOG_NOTICE("Ignoring the trap_id: %s, as NAT is not supported", trap_id_str.c_str());
            continue;
        }

        if (!isTrapIdSupported(trap_id))
        {
            /* If the trap_id is not in supported_trap_ids, ignore it */
            SWSS_LOG_NOTICE("Ignoring the trap_id: %s, since not supported by vendor SAI", trap_id_str.c_str());
            continue;
        }

        trap_id_list.push_back(trap_id);
    }
}

bool CoppOrch::createGenetlinkHostIfTable(vector<sai_hostif_trap_type_t> &trap_id_list)
{
    SWSS_LOG_ENTER();

    for (auto trap_id : trap_id_list)
    {
        auto host_tbl_entry = m_trapid_hostif_table_map.find(trap_id);

        if (host_tbl_entry == m_trapid_hostif_table_map.end())
        {
            sai_object_id_t trap_group_id = m_syncdTrapIds[trap_id].trap_group_obj;
            auto hostif_map = m_trap_group_hostif_map.find(trap_group_id);
            if (hostif_map != m_trap_group_hostif_map.end())
            {
                sai_object_id_t hostif_table_entry = SAI_NULL_OBJECT_ID;
                sai_attribute_t attr;
                vector<sai_attribute_t> sai_host_table_attr;

                attr.id = SAI_HOSTIF_TABLE_ENTRY_ATTR_TYPE;
                attr.value.s32 = SAI_HOSTIF_TABLE_ENTRY_TYPE_TRAP_ID;
                sai_host_table_attr.push_back(attr);

                attr.id = SAI_HOSTIF_TABLE_ENTRY_ATTR_TRAP_ID;
                attr.value.oid = m_syncdTrapIds[trap_id].trap_obj;
                sai_host_table_attr.push_back(attr);

                attr.id = SAI_HOSTIF_TABLE_ENTRY_ATTR_CHANNEL_TYPE;
                attr.value.s32 =  SAI_HOSTIF_TABLE_ENTRY_CHANNEL_TYPE_GENETLINK;
                sai_host_table_attr.push_back(attr);

                attr.id = SAI_HOSTIF_TABLE_ENTRY_ATTR_HOST_IF;
                attr.value.oid = hostif_map->second;
                sai_host_table_attr.push_back(attr);

                sai_status_t status = sai_hostif_api->create_hostif_table_entry(&hostif_table_entry,
                                                                                gSwitchId,
                                                                                (uint32_t)sai_host_table_attr.size(),
                                                                                sai_host_table_attr.data());
                if (status != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to create hostif table entry failed, rv %d", status);
                    task_process_status handle_status = handleSaiCreateStatus(SAI_API_HOSTIF, status);
                    if (handle_status != task_success)
                    {
                        return parseHandleSaiStatusFailure(handle_status);
                    }
                }
                m_trapid_hostif_table_map[trap_id] = hostif_table_entry;
            }
        }
    }
    return true;
}

bool CoppOrch::removeGenetlinkHostIfTable(vector<sai_hostif_trap_type_t> &trap_id_list)
{
    sai_status_t sai_status;

    for (auto trap_id : trap_id_list)
    {
        if ( m_trapid_hostif_table_map.find(trap_id) != m_trapid_hostif_table_map.end())
        {
            sai_status = sai_hostif_api->remove_hostif_table_entry(
                                                           m_trapid_hostif_table_map[trap_id]);
            if(sai_status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to delete hostif table entry %" PRId64 " \
                               rc=%d", m_trapid_hostif_table_map[trap_id], sai_status);
                task_process_status handle_status = handleSaiRemoveStatus(SAI_API_HOSTIF, sai_status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
            m_trapid_hostif_table_map.erase(trap_id);
        }
    }
    return true;

}
bool CoppOrch::applyAttributesToTrapIds(sai_object_id_t trap_group_id,
                                        const vector<sai_hostif_trap_type_t> &trap_id_list,
                                        vector<sai_attribute_t> &trap_id_attribs)
{
    for (auto trap_id : trap_id_list)
    {
        sai_attribute_t attr;
        vector<sai_attribute_t> attrs;

        attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE;
        attr.value.s32 = trap_id;
        attrs.push_back(attr);

        attrs.insert(attrs.end(), trap_id_attribs.begin(), trap_id_attribs.end());

        sai_object_id_t hostif_trap_id;
        sai_status_t status = sai_hostif_api->create_hostif_trap(&hostif_trap_id, gSwitchId, (uint32_t)attrs.size(), attrs.data());
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to create trap %d, rv:%d", trap_id, status);
            task_process_status handle_status = handleSaiCreateStatus(SAI_API_HOSTIF, status);
            if (handle_status != task_success)
            {
                return parseHandleSaiStatusFailure(handle_status);
            }
        }

        updateTrapOperStatus(trap_id, "installed");
        m_syncdTrapIds[trap_id].trap_group_obj = trap_group_id;
        m_syncdTrapIds[trap_id].trap_obj = hostif_trap_id;
        m_syncdTrapIds[trap_id].trap_type = trap_id;
        bindTrapCounter(hostif_trap_id, trap_id);
    }
    return true;
}

bool CoppOrch::removePolicer(string trap_group_name)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    sai_status_t sai_status;
    sai_object_id_t policer_id = getPolicer(trap_group_name).policer_id;

    if (SAI_NULL_OBJECT_ID == policer_id)
    {
        SWSS_LOG_INFO("No policer is attached to trap group %s", trap_group_name.c_str());
        return true;
    }

    unbindPolicerCounter(policer_id);

    attr.id = SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER;
    attr.value.oid = SAI_NULL_OBJECT_ID;

    sai_status = sai_hostif_api->set_hostif_trap_group_attribute(m_trap_group_map[trap_group_name], &attr);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set policer to NULL for trap group %s, rc=%d", trap_group_name.c_str(), sai_status);
        task_process_status handle_status = handleSaiSetStatus(SAI_API_HOSTIF, sai_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    sai_status = sai_policer_api->remove_policer(policer_id);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove policer for trap group %s, rc=%d", trap_group_name.c_str(), sai_status);
        task_process_status handle_status = handleSaiRemoveStatus(SAI_API_POLICER, sai_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    SWSS_LOG_NOTICE("Remove policer for trap group %s", trap_group_name.c_str());
    m_trap_group_policer_map.erase(m_trap_group_map[trap_group_name]);
    return true;
}

policer_object CoppOrch::getPolicer(string trap_group_name)
{
    SWSS_LOG_ENTER();

    SWSS_LOG_DEBUG("trap group name:%s:", trap_group_name.c_str());
    if (m_trap_group_map.find(trap_group_name) == m_trap_group_map.end())
    {
        return policer_object();
    }
    SWSS_LOG_DEBUG("trap group id:%" PRIx64, m_trap_group_map[trap_group_name]);
    if (m_trap_group_policer_map.find(m_trap_group_map[trap_group_name]) == m_trap_group_policer_map.end())
    {
        return policer_object();
    }
    SWSS_LOG_DEBUG("trap group policer id:%" PRIx64, m_trap_group_policer_map[m_trap_group_map[trap_group_name]].policer_id);
    return m_trap_group_policer_map[m_trap_group_map[trap_group_name]];
}

bool CoppOrch::createPolicer(string trap_group_name, vector<sai_attribute_t> &policer_attribs)
{
    SWSS_LOG_ENTER();

    sai_object_id_t policer_id;
    sai_status_t sai_status;

    sai_status = sai_policer_api->create_policer(&policer_id, gSwitchId, (uint32_t)policer_attribs.size(), policer_attribs.data());
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create policer trap group %s, rc=%d", trap_group_name.c_str(), sai_status);
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_POLICER, sai_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    SWSS_LOG_NOTICE("Create policer for trap group %s", trap_group_name.c_str());

    sai_attribute_t attr;
    attr.id = SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER;
    attr.value.oid = policer_id;

    sai_status = sai_hostif_api->set_hostif_trap_group_attribute(m_trap_group_map[trap_group_name], &attr);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to bind policer to trap group %s, rc=%d", trap_group_name.c_str(), sai_status);
        task_process_status handle_status = handleSaiSetStatus(SAI_API_HOSTIF, sai_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    policer_object obj;
    obj.policer_id = policer_id;
    /* Save the CREATE_ONLY attributes for future use */
    for (sai_uint32_t ind = 0; ind < policer_attribs.size(); ind++)
    {
        auto attr = policer_attribs[ind];
        if(attr.id == SAI_POLICER_ATTR_METER_TYPE)
        {
            obj.meter = (sai_meter_type_t)attr.value.s32;
        }
        else if(attr.id == SAI_POLICER_ATTR_MODE)
        {
            obj.mode = (sai_policer_mode_t)attr.value.s32;
        }
        else if(attr.id == SAI_POLICER_ATTR_COLOR_SOURCE)
        {
            obj.color = (sai_policer_color_source_t)attr.value.s32;
        }
    }

    SWSS_LOG_NOTICE("Bind policer to trap group %s:", trap_group_name.c_str());
    m_trap_group_policer_map[m_trap_group_map[trap_group_name]] = obj;

    bindPolicerCounter(policer_id, trap_group_name);

    return true;
}

bool CoppOrch::createGenetlinkHostIf(string trap_group_name, vector<sai_attribute_t> &genetlink_attribs)
{
    SWSS_LOG_ENTER();

    sai_object_id_t hostif_id;
    sai_status_t sai_status;

    sai_status = sai_hostif_api->create_hostif(&hostif_id, gSwitchId,
                                               (uint32_t)genetlink_attribs.size(),
                                               genetlink_attribs.data());
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to create genetlink hostif for trap group %s, rc=%d",
                       trap_group_name.c_str(), sai_status);
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_HOSTIF, sai_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    m_trap_group_hostif_map[m_trap_group_map[trap_group_name]] = hostif_id;
    return true;
}

bool CoppOrch::removeGenetlinkHostIf(string trap_group_name)
{
    SWSS_LOG_ENTER();

    sai_status_t sai_status;
    vector<sai_hostif_trap_type_t> group_trap_ids;

    getTrapIdsFromTrapGroup (m_trap_group_map[trap_group_name], group_trap_ids);
    if (!removeGenetlinkHostIfTable(group_trap_ids))
    {
        return false;
    }

    auto hostInfo = m_trap_group_hostif_map.find(m_trap_group_map[trap_group_name]);
    if(hostInfo != m_trap_group_hostif_map.end())
    {
        sai_status = sai_hostif_api->remove_hostif(hostInfo->second);
        if(sai_status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to delete host info %" PRId64 " on trap group %s. rc=%d",
                           hostInfo->second, trap_group_name.c_str(), sai_status);
            task_process_status handle_status = handleSaiRemoveStatus(SAI_API_HOSTIF, sai_status);
            if (handle_status != task_success)
            {
                return parseHandleSaiStatusFailure(handle_status);
            }
        }
        m_trap_group_hostif_map.erase(m_trap_group_map[trap_group_name]);
    }

    return true;
}

task_process_status CoppOrch::processCoppRule(Consumer& consumer)
{
    SWSS_LOG_ENTER();

    sai_status_t sai_status;
    vector<string> trap_id_list;
    string queue_ind;
    auto it = consumer.m_toSync.begin();
    KeyOpFieldsValuesTuple tuple = it->second;
    string trap_group_name = kfvKey(tuple);
    string op = kfvOp(tuple);

    vector<sai_attribute_t> trap_gr_attribs;
    vector<sai_attribute_t> trap_id_attribs;
    vector<sai_attribute_t> policer_attribs;
    vector<sai_attribute_t> genetlink_attribs;

    vector<sai_hostif_trap_type_t> trap_ids;
    vector<sai_hostif_trap_type_t> add_trap_ids;
    vector<sai_hostif_trap_type_t> rem_trap_ids;
    std::vector<FieldValueTuple> fv_tuple = kfvFieldsValues(tuple);

    if (op == SET_COMMAND)
    {
        for (auto i = fv_tuple.begin(); i != fv_tuple.end(); i++)
        {
            if (fvField(*i) == copp_trap_id_list)
            {
                trap_id_list = tokenize(fvValue(*i), list_item_delimiter);
                getTrapIdList(trap_id_list, trap_ids);
                getTrapAddandRemoveList(trap_group_name, trap_ids, add_trap_ids, rem_trap_ids);
            }
        }

        if (!getAttribsFromTrapGroup(fv_tuple, trap_gr_attribs, trap_id_attribs,
                                    policer_attribs, genetlink_attribs))
        {
            return task_process_status::task_invalid_entry;
        }

        /* Set host interface trap group */
        if (m_trap_group_map.find(trap_group_name) != m_trap_group_map.end())
        {
            for (sai_uint32_t ind = 0; ind < trap_gr_attribs.size(); ind++)
            {
                auto trap_gr_attr = trap_gr_attribs[ind];

                sai_status = sai_hostif_api->set_hostif_trap_group_attribute(m_trap_group_map[trap_group_name], &trap_gr_attr);
                if (sai_status != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to apply attribute:%d to trap group:%" PRIx64 ", name:%s, error:%d\n", trap_gr_attr.id, m_trap_group_map[trap_group_name], trap_group_name.c_str(), sai_status);
                    task_process_status handle_status = handleSaiSetStatus(SAI_API_HOSTIF, sai_status);
                    if (handle_status != task_process_status::task_success)
                    {
                        return handle_status;
                    }
                }
                SWSS_LOG_NOTICE("Set trap group %s to host interface", trap_group_name.c_str());
            }
        }
        /* Create host interface trap group */
        else
        {
            sai_object_id_t new_trap;

            sai_status = sai_hostif_api->create_hostif_trap_group(&new_trap, gSwitchId, (uint32_t)trap_gr_attribs.size(), trap_gr_attribs.data());
            if (sai_status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to create host interface trap group %s, rc=%d", trap_group_name.c_str(), sai_status);
                task_process_status handle_status = handleSaiCreateStatus(SAI_API_HOSTIF, sai_status);
                if (handle_status != task_process_status::task_success)
                {
                    return handle_status;
                }
            }

            SWSS_LOG_NOTICE("Create host interface trap group %s", trap_group_name.c_str());
            m_trap_group_map[trap_group_name] = new_trap;
        }

        if (!policer_attribs.empty())
        {
            if (!trapGroupUpdatePolicer(trap_group_name, policer_attribs))
            {
                return task_process_status::task_failed;
            }
        }
        if (!trap_id_attribs.empty())
        {
            vector<sai_hostif_trap_type_t> group_trap_ids;
            TrapIdAttribs trap_attr = m_trap_group_trap_id_attrs[trap_group_name];
            getTrapIdsFromTrapGroup(m_trap_group_map[trap_group_name],
                                    group_trap_ids);
            for (auto trap_id : group_trap_ids)
            {
                for (auto i: trap_id_attribs)
                {
                    sai_status = sai_hostif_api->set_hostif_trap_attribute(
                                                   m_syncdTrapIds[trap_id].trap_obj, &i);
                    if (sai_status != SAI_STATUS_SUCCESS)
                    {
                        SWSS_LOG_ERROR("Failed to set attribute %d on trap %" PRIx64 ""
                                " on group %s", i.id, m_syncdTrapIds[trap_id].trap_obj,
                                trap_group_name.c_str());
                        task_process_status handle_status = handleSaiSetStatus(SAI_API_HOSTIF, sai_status);
                        if (handle_status != task_process_status::task_success)
                        {
                            return handle_status;
                        }
                    }
                }
            }
            for (auto i: trap_id_attribs)
            {
                trap_attr[i.id] = i.value;
            }
            m_trap_group_trap_id_attrs[trap_group_name] = trap_attr;
        }
        if (!genetlink_attribs.empty())
        {
            if (m_trap_group_hostif_map.find(m_trap_group_map[trap_group_name]) !=
                    m_trap_group_hostif_map.end())
            {
                SWSS_LOG_ERROR("Genetlink hostif exists for the trap group %s",
                               trap_group_name.c_str());
                return task_process_status::task_failed;
            }
            vector<sai_hostif_trap_type_t> genetlink_trap_ids;
            getTrapIdsFromTrapGroup(m_trap_group_map[trap_group_name], genetlink_trap_ids);
            if (!createGenetlinkHostIf(trap_group_name, genetlink_attribs))
            {
                return task_process_status::task_failed;
            }
            if (!createGenetlinkHostIfTable(genetlink_trap_ids))
            {
                return task_process_status::task_failed;
            }
            if (gP4Orch &&
                !gP4Orch->getAclRuleManager()->updateUserDefinedTrap(trap_group_name, /*is_delete=*/false).ok())
            {
                return task_process_status::task_failed;
            }
        }
        if (!trapGroupProcessTrapIdChange(trap_group_name, add_trap_ids, rem_trap_ids))
        {
            return task_process_status::task_failed;
        }
    }
    else if (op == DEL_COMMAND)
    {
        /* Do not remove default trap group */
        if (trap_group_name == default_trap_group)
        {
            SWSS_LOG_WARN("Cannot remove default trap group");
            return task_process_status::task_ignore;
        }

        if (gP4Orch &&
            !gP4Orch->getAclRuleManager()->updateUserDefinedTrap(trap_group_name, /*is_delete=*/true).ok())
        {
            return task_process_status::task_failed;
        }
        if (!processTrapGroupDel(trap_group_name))
        {
            return task_process_status::task_failed;
        }
    }
    else
    {
        SWSS_LOG_ERROR("Unknown copp operation type %s\n", op.c_str());
        return task_process_status::task_invalid_entry;
    }
    return task_process_status::task_success;
}

void CoppOrch::doTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();
    string table_name = consumer.getTableName();

    if (!gPortsOrch->allPortsReady())
    {
        return;
    }

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple tuple = it->second;
        task_process_status task_status;

        try
        {
            task_status = processCoppRule(consumer);
        }
        catch(const out_of_range& e)
        {
            SWSS_LOG_ERROR("processing copp rule threw out_of_range exception:%s", e.what());
            task_status = task_process_status::task_invalid_entry;
        }
        catch(exception& e)
        {
            SWSS_LOG_ERROR("processing copp rule threw exception:%s", e.what());
            task_status = task_process_status::task_invalid_entry;
        }
        switch(task_status)
        {
            case task_process_status::task_success :
            case task_process_status::task_ignore  :
                it = consumer.m_toSync.erase(it);
                break;
            case task_process_status::task_invalid_entry:
                SWSS_LOG_ERROR("Invalid copp task item was encountered, removing from queue.");
                it = consumer.m_toSync.erase(it);
                break;
            case task_process_status::task_failed:
                it = consumer.m_toSync.erase(it);
                SWSS_LOG_ERROR("Processing copp task item failed, exiting. ");
                return;
            case task_process_status::task_need_retry:
                SWSS_LOG_ERROR("Processing copp task item failed, will retry.");
                it++;
                break;
            default:
                it = consumer.m_toSync.erase(it);
                SWSS_LOG_ERROR("Invalid task status:%d", task_status);
                return;
        }
    }
}

void CoppOrch::doTask(SelectableTimer &timer)
{
    SWSS_LOG_ENTER();

    string value;
    for (auto it = m_pendingAddToFlexCntr.begin(); it != m_pendingAddToFlexCntr.end(); )
    {
        const auto id = sai_serialize_object_id(it->first);
        if (!gTraditionalFlexCounter || m_vidToRidTable->hget("", id, value))
        {
            SWSS_LOG_INFO("Registering %s, id %s", it->second.c_str(), id.c_str());

            std::unordered_set<std::string> counter_stats;
            FlowCounterHandler::getGenericCounterStatIdList(counter_stats);
            m_trap_counter_manager.setCounterIdList(it->first, CounterType::HOSTIF_TRAP, counter_stats);
            it = m_pendingAddToFlexCntr.erase(it);
        }
        else
        {
            ++it;
        }
    }

    for (auto it = m_pendingPolicerAddToFlexCntr.begin(); it != m_pendingPolicerAddToFlexCntr.end(); )
    {
        const auto id = sai_serialize_object_id(it->first);
        if (!gTraditionalFlexCounter || m_vidToRidTable->hget("", id, value))
        {
            SWSS_LOG_INFO("Registering policer counter for trap group %s, id %s", it->second.c_str(), id.c_str());

            m_policer_counter_manager.setCounterIdList(it->first, CounterType::POLICER, getSupportedPolicerStatIds());
            it = m_pendingPolicerAddToFlexCntr.erase(it);
        }
        else
        {
            ++it;
        }
    }

    if (m_pendingAddToFlexCntr.empty() && m_pendingPolicerAddToFlexCntr.empty())
    {
        m_FlexCounterUpdTimer->stop();
    }
}

void CoppOrch::getTrapAddandRemoveList(string trap_group_name,
                                       vector<sai_hostif_trap_type_t> &trap_ids,
                                       vector<sai_hostif_trap_type_t> &add_trap_ids,
                                       vector<sai_hostif_trap_type_t> &rem_trap_ids)
{

    vector<sai_hostif_trap_type_t> tmp_trap_ids = trap_ids;
   
    if(m_trap_group_map.find(trap_group_name) == m_trap_group_map.end())
    {
        add_trap_ids = trap_ids;
        rem_trap_ids.clear();
        return;
    }


    for (auto it : m_syncdTrapIds)
    {
        if (it.second.trap_group_obj == m_trap_group_map[trap_group_name])
        {
            /* If new trap list contains already mapped ID remove it */
            auto i = std::find(std::begin(tmp_trap_ids), std::end(tmp_trap_ids), it.first);

            if (i != std::end(tmp_trap_ids))
            {
                tmp_trap_ids.erase(i);
            }
            /* The mapped Trap ID is not found on newly set list and to be removed*/
            else
            {
                if ((trap_group_name != default_trap_group) ||
                        ((trap_group_name == default_trap_group) &&
                         (it.first != SAI_HOSTIF_TRAP_TYPE_TTL_ERROR)))
                {
                    rem_trap_ids.push_back(it.first);
                }
            }
        }
    }

    add_trap_ids = tmp_trap_ids;
}

void CoppOrch::getTrapIdsFromTrapGroup (sai_object_id_t trap_group_obj,
                                        vector<sai_hostif_trap_type_t> &trap_ids)
{
    for(auto it: m_syncdTrapIds)
    {
        if (it.second.trap_group_obj == trap_group_obj)
        {
            trap_ids.push_back(it.first);
        }
    }
}

bool CoppOrch::trapGroupProcessTrapIdChange (string trap_group_name,
                                          vector<sai_hostif_trap_type_t> &add_trap_ids,
                                          vector<sai_hostif_trap_type_t> &rem_trap_ids)
{
    if (!add_trap_ids.empty())
    {
        sai_attribute_t attr;
        vector<sai_attribute_t> add_trap_attr;
        attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP;
        attr.value.oid = m_trap_group_map[trap_group_name];

        add_trap_attr.push_back(attr);

        for(auto i: add_trap_ids)
        {
            if (m_syncdTrapIds.find(i)!= m_syncdTrapIds.end())
            {
                if (!removeTrap(m_syncdTrapIds[i].trap_obj, i))
                {
                    return false;
                }
            }
        }

        for (auto it: m_trap_group_trap_id_attrs[trap_group_name])
        {
            attr.id = it.first;
            attr.value = it.second;
            add_trap_attr.push_back(attr);
        }
        if (!applyAttributesToTrapIds(m_trap_group_map[trap_group_name], add_trap_ids,
                                      add_trap_attr))
        {
            SWSS_LOG_ERROR("Failed to set traps to trap group %s", trap_group_name.c_str());
            return false;
        }
        if (m_trap_group_hostif_map.find(m_trap_group_map[trap_group_name]) !=
                                         m_trap_group_hostif_map.end())
        {
            if (!createGenetlinkHostIfTable(add_trap_ids))
            {
                return false;
            }
        }
    }
    if (!rem_trap_ids.empty())
    {
        for (auto i: rem_trap_ids)
        {
            if (m_syncdTrapIds.find(i)!= m_syncdTrapIds.end())
            {
                /*
                 * A trap ID will be present in rem_trap_id in two scenarios
                 * 1) When trap group for a trap ID is changed
                 * 2) When trap ID is completely removed
                 * In case 1 the first call would be to add the trap ids to a different
                 * group. This would result in changing the mapping of trap id to trap group
                 * In case 2 the mapping will remain the same. In this case the trap
                 * object needs to be deleted
                 */
                if (m_syncdTrapIds[i].trap_group_obj ==  m_trap_group_map[trap_group_name])
                {
                    if (!removeTrap(m_syncdTrapIds[i].trap_obj, i))
                    {
                        return false;
                    }
                    m_syncdTrapIds.erase(i);
                }
            }
        }
        if (!removeGenetlinkHostIfTable(rem_trap_ids))
        {
            return false;
        }
    }
    return true;
}

bool CoppOrch::processTrapGroupDel (string trap_group_name)
{
    auto it_del = m_trap_group_map.find(trap_group_name);

    if (it_del == m_trap_group_map.end())
    {
        return true;
    }
    /* Remove policer if any */
    if (!removePolicer(trap_group_name))
    {
        SWSS_LOG_ERROR("Failed to remove policer from trap group %s", trap_group_name.c_str());
        return false;
    }

    if (!removeGenetlinkHostIf(trap_group_name))
    {
        SWSS_LOG_ERROR("Failed to remove hostif from trap group %s", trap_group_name.c_str());
        return false;
    }

    /* Reset the trap IDs to default trap group with default attributes */
    vector<sai_hostif_trap_type_t> trap_ids_to_reset;
    for (auto it : m_syncdTrapIds)
    {
        if (it.second.trap_group_obj == m_trap_group_map[trap_group_name])
        {
            trap_ids_to_reset.push_back(it.first);
            if (!removeTrap(it.second.trap_obj, it.first))
            {
                return false;
            }
        }
    }

    vector<sai_hostif_trap_type_t> default_trap_ids_to_restore;
    for (auto it: trap_ids_to_reset)
    {
        m_syncdTrapIds.erase(it);
        if (std::find(default_trap_ids.begin(), default_trap_ids.end(), it) != default_trap_ids.end())
        {
            default_trap_ids_to_restore.push_back(it);
        }
    }

    sai_status_t sai_status = sai_hostif_api->remove_hostif_trap_group(
                                                  m_trap_group_map[trap_group_name]);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove trap group %s", trap_group_name.c_str());
        task_process_status handle_status = handleSaiRemoveStatus(SAI_API_HOSTIF, sai_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }

    m_trap_group_map.erase(it_del);

    /* Default traps (e.g. ttl_error) are always trapped: put them back in the default group */
    if (!default_trap_ids_to_restore.empty())
    {
        sai_attribute_t attr;
        vector<sai_attribute_t> trap_id_attrs;

        attr.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
        attr.value.s32 = SAI_PACKET_ACTION_TRAP;
        trap_id_attrs.push_back(attr);

        attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP;
        attr.value.oid = m_trap_group_map[default_trap_group];
        trap_id_attrs.push_back(attr);

        char *platform = getenv("platform");
        if (!platform || (!strstr(platform, MLNX_PLATFORM_SUBSTRING) && (!strstr(platform, MRVL_PRST_PLATFORM_SUBSTRING))))
        {
            attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_PRIORITY;
            attr.value.u32 = 1;
            trap_id_attrs.push_back(attr);
        }

        if (!applyAttributesToTrapIds(m_trap_group_map[default_trap_group], default_trap_ids_to_restore, trap_id_attrs))
        {
            SWSS_LOG_ERROR("Failed to restore default trap IDs to trap group %s", default_trap_group.c_str());
            return false;
        }
    }
    return true;
}

bool CoppOrch::getAttribsFromTrapGroup (vector<FieldValueTuple> &fv_tuple,
                                        vector<sai_attribute_t> &trap_gr_attribs,
                                        vector<sai_attribute_t> &trap_id_attribs,
                                        vector<sai_attribute_t> &policer_attribs,
                                        vector<sai_attribute_t> &genetlink_attribs)
{
    sai_attribute_t attr;

    for (auto i = fv_tuple.begin(); i != fv_tuple.end(); i++)
    {
        if (fvField(*i) == copp_trap_id_list)
        {
            continue;
        }
        else if (fvField(*i) == copp_queue_field)
        {
            attr.id = SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE;
            attr.value.u32 = (uint32_t)stoul(fvValue(*i));
            trap_gr_attribs.push_back(attr);
        }
        //
        // Trap related attributes
        //
        else if (fvField(*i) == copp_trap_action_field)
        {
            sai_packet_action_t trap_action = packet_action_map.at(fvValue(*i));
            attr.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
            attr.value.s32 = trap_action;
            trap_id_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_trap_priority_field)
        {
            /* Mellanox platform doesn't support trap priority setting */
            /* Marvell platform doesn't support trap priority. */
	    char *platform = getenv("platform");
	    if (!platform || (!strstr(platform, MLNX_PLATFORM_SUBSTRING) && (!strstr(platform, MRVL_PRST_PLATFORM_SUBSTRING))))
            {
                attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_PRIORITY,
                    attr.value.u32 = (uint32_t)stoul(fvValue(*i));
                trap_id_attribs.push_back(attr);
            }
        }
        //
        // process policer attributes
        //
        else if (fvField(*i) == copp_policer_meter_type_field)
        {
            sai_meter_type_t meter_value = policer_meter_map.at(fvValue(*i));
            attr.id = SAI_POLICER_ATTR_METER_TYPE;
            attr.value.s32 = meter_value;
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_mode_field)
        {
            sai_policer_mode_t mode = policer_mode_map.at(fvValue(*i));
            attr.id = SAI_POLICER_ATTR_MODE;
            attr.value.s32 = mode;
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_color_field)
        {
            sai_policer_color_source_t color = policer_color_aware_map.at(fvValue(*i));
            attr.id = SAI_POLICER_ATTR_COLOR_SOURCE;
            attr.value.s32 = color;
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_cbs_field)
        {
            attr.id = SAI_POLICER_ATTR_CBS;
            attr.value.u64 = stoul(fvValue(*i));
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_cir_field)
        {
            attr.id = SAI_POLICER_ATTR_CIR;
            attr.value.u64 = stoul(fvValue(*i));
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_pbs_field)
        {
            attr.id = SAI_POLICER_ATTR_PBS;
            attr.value.u64 = stoul(fvValue(*i));
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_pir_field)
        {
            attr.id = SAI_POLICER_ATTR_PIR;
            attr.value.u64 = stoul(fvValue(*i));
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_action_green_field)
        {
            sai_packet_action_t policer_action = packet_action_map.at(fvValue(*i));
            attr.id = SAI_POLICER_ATTR_GREEN_PACKET_ACTION;
            attr.value.s32 = policer_action;
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_action_red_field)
        {
            sai_packet_action_t policer_action = packet_action_map.at(fvValue(*i));
            attr.id = SAI_POLICER_ATTR_RED_PACKET_ACTION;
            attr.value.s32 = policer_action;
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_policer_action_yellow_field)
        {
            sai_packet_action_t policer_action = packet_action_map.at(fvValue(*i));
            attr.id = SAI_POLICER_ATTR_YELLOW_PACKET_ACTION;
            attr.value.s32 = policer_action;
            policer_attribs.push_back(attr);
        }
        else if (fvField(*i) == copp_genetlink_name)
        {
            attr.id = SAI_HOSTIF_ATTR_TYPE;
            attr.value.s32 = SAI_HOSTIF_TYPE_GENETLINK;
            genetlink_attribs.push_back(attr);

            attr.id = SAI_HOSTIF_ATTR_NAME;
            auto size = sizeof(attr.value.chardata);
            strncpy(attr.value.chardata, fvValue(*i).c_str(),
                    size - 1);
            attr.value.chardata[size - 1] = '\0';
            genetlink_attribs.push_back(attr);

        }
        else if (fvField(*i) == copp_genetlink_mcgrp_name)
        {
            attr.id = SAI_HOSTIF_ATTR_GENETLINK_MCGRP_NAME;
            auto size = sizeof(attr.value.chardata);
            strncpy(attr.value.chardata, fvValue(*i).c_str(),
                    size - 1);
            attr.value.chardata[size - 1] = '\0';
            genetlink_attribs.push_back(attr);
        }
        else
        {
            SWSS_LOG_ERROR("Unknown copp field specified:%s\n", fvField(*i).c_str());
            return false;
        }
    }
    return true;
}

bool CoppOrch::trapGroupUpdatePolicer (string trap_group_name,
                                       vector<sai_attribute_t> &policer_attribs)
{
    if (m_trap_group_map.find(trap_group_name) == m_trap_group_map.end())
    {
        return false;
    }

    auto policer_object = getPolicer(trap_group_name);
    auto policer_id = policer_object.policer_id;

    if (SAI_NULL_OBJECT_ID == policer_id)
    {
        SWSS_LOG_WARN("Creating policer for existing Trap group: %" PRIx64 " (name:%s).",
                      m_trap_group_map[trap_group_name], trap_group_name.c_str());
        if (!createPolicer(trap_group_name, policer_attribs))
        {
            return false;
        }
        SWSS_LOG_DEBUG("Created policer:%" PRIx64 " for existing trap group", policer_id);
    }
    else
    {
        for (sai_uint32_t ind = 0; ind < policer_attribs.size(); ind++)
        {
            auto policer_attr = policer_attribs[ind];
            /*
                Updating the CREATE_ONLY attributes of the policer will cause a crash
                If modified, throw an error log and proceed with changeable attributes
            */
            if(policer_attr.id == SAI_POLICER_ATTR_METER_TYPE)
            {
                if (policer_object.meter != (sai_meter_type_t)policer_attr.value.s32)
                {
                    SWSS_LOG_ERROR("Trying to modify policer attribute: (meter), trap group: (%s)", trap_group_name.c_str());
                }
                continue;
            }
            else if(policer_attr.id == SAI_POLICER_ATTR_MODE)
            {
                if (policer_object.mode != (sai_policer_mode_t)policer_attr.value.s32)
                {
                    SWSS_LOG_ERROR("Trying to modify policer attribute: (mode), trap group: (%s)", trap_group_name.c_str());
                }
                continue;
            }
            else if(policer_attr.id == SAI_POLICER_ATTR_COLOR_SOURCE)
            {
                if (policer_object.color != (sai_policer_color_source_t)policer_attr.value.s32)
                {
                    SWSS_LOG_ERROR("Trying to modify policer attribute: (color), trap group: (%s)", trap_group_name.c_str());
                }
                continue;
            }

            sai_status_t sai_status = sai_policer_api->set_policer_attribute(policer_id,
                                                                             &policer_attr);
            if (sai_status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to apply attribute[%d].id=%d to policer for trap group:"
                               "%s, error:%d\n",ind, policer_attr.id, trap_group_name.c_str(),
                               sai_status);
                task_process_status handle_status = handleSaiSetStatus(SAI_API_POLICER, sai_status);
                if (handle_status != task_success)
                {
                    return parseHandleSaiStatusFailure(handle_status);
                }
            }
        }
    }
    return true;
}

void CoppOrch::initTrapRatePlugin()
{
    if (m_trap_rate_plugin_loaded)
    {
        return;
    }

    std::string trapRatePluginName = "trap_rates.lua";
    std::string trapSha;
    try
    {
        std::string trapLuaScript = swss::loadLuaScript(trapRatePluginName);
        trapSha = swss::loadRedisScript(m_counter_db.get(), trapLuaScript);
    }
    catch (const runtime_error &e)
    {
        SWSS_LOG_ERROR("Trap flex counter groups were not set successfully: %s", e.what());
    }

    setFlexCounterGroupParameter(HOSTIF_TRAP_COUNTER_FLEX_COUNTER_GROUP,
                                 "", // Do not touch poll interval
                                 STATS_MODE_READ,
                                 FLOW_COUNTER_PLUGIN_FIELD,
                                 trapSha);
    m_trap_rate_plugin_loaded = true;
}

bool CoppOrch::removeTrap(sai_object_id_t hostif_trap_id, sai_hostif_trap_type_t trap_type)
{
    unbindTrapCounter(hostif_trap_id);

    sai_status_t sai_status = sai_hostif_api->remove_hostif_trap(hostif_trap_id);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove trap object %" PRId64 "",
                hostif_trap_id);
        task_process_status handle_status = handleSaiRemoveStatus(SAI_API_HOSTIF, sai_status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }
    
    updateTrapOperStatus(trap_type, "not-installed");

    return true;
}

bool CoppOrch::bindTrapCounter(sai_object_id_t hostif_trap_id, sai_hostif_trap_type_t trap_type)
{
    auto flex_counters_orch = gDirectory.get<FlexCounterOrch*>();

    if (!flex_counters_orch || !flex_counters_orch->getHostIfTrapCounterState())
    {
        return false;
    }

    if (m_trap_obj_name_map.count(hostif_trap_id) > 0)
    {
        return true;
    }

    initTrapRatePlugin();

    // Create generic counter
    sai_object_id_t counter_id;
    if (!FlowCounterHandler::createGenericCounter(counter_id))
    {
        return false;
    }

    // Bind generic counter to trap
    sai_attribute_t trap_attr;
    trap_attr.id = SAI_HOSTIF_TRAP_ATTR_COUNTER_ID;
    trap_attr.value.oid = counter_id;
    sai_status_t sai_status = sai_hostif_api->set_hostif_trap_attribute(hostif_trap_id, &trap_attr);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Failed to bind trap %" PRId64 " to counter %" PRId64 "", hostif_trap_id, counter_id);
        return false;
    }

    // Update COUNTERS_TRAP_NAME_MAP
    auto trap_name = get_trap_name_by_type(trap_type);
    vector<FieldValueTuple> nameMapFvs;
    nameMapFvs.emplace_back(trap_name, sai_serialize_object_id(counter_id));
    m_counter_table->set("", nameMapFvs);

    auto was_empty = m_pendingAddToFlexCntr.empty();
    m_pendingAddToFlexCntr[counter_id] = trap_name;

    if (was_empty)
    {
        m_FlexCounterUpdTimer->start();
    }

    m_trap_obj_name_map.emplace(hostif_trap_id, trap_name);
    return true;
}

void CoppOrch::unbindTrapCounter(sai_object_id_t hostif_trap_id)
{
    auto iter = m_trap_obj_name_map.find(hostif_trap_id);
    if (iter == m_trap_obj_name_map.end())
    {
        return;
    }

    std::string counter_oid_str;
    m_counter_table->hget("", iter->second, counter_oid_str);

    // Clear FLEX_COUNTER table
    sai_object_id_t counter_id;
    sai_deserialize_object_id(counter_oid_str, counter_id);
    auto update_iter = m_pendingAddToFlexCntr.find(counter_id);
    if (update_iter == m_pendingAddToFlexCntr.end())
    {
        m_trap_counter_manager.clearCounterIdList(counter_id);
    }
    else
    {
        m_pendingAddToFlexCntr.erase(update_iter);
    }

    // Remove trap from COUNTERS_TRAP_NAME_MAP
    m_counter_table->hdel("", iter->second);

    // Unbind generic counter to trap
    sai_attribute_t trap_attr;
    trap_attr.id = SAI_HOSTIF_TRAP_ATTR_COUNTER_ID;
    trap_attr.value.oid = SAI_NULL_OBJECT_ID;
    sai_status_t sai_status = sai_hostif_api->set_hostif_trap_attribute(hostif_trap_id, &trap_attr);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to unbind trap %" PRId64 " to counter %" PRId64 "", hostif_trap_id, counter_id);
    }

    // Remove generic counter
    FlowCounterHandler::removeGenericCounter(counter_id);

    m_trap_obj_name_map.erase(iter);
}

void CoppOrch::generateHostIfTrapCounterIdList()
{
    for (const auto &kv : m_syncdTrapIds)
    {
        bindTrapCounter(kv.second.trap_obj, kv.second.trap_type);
    }
}

void CoppOrch::clearHostIfTrapCounterIdList()
{
    for (const auto &kv : m_syncdTrapIds)
    {
        unbindTrapCounter(kv.second.trap_obj);
    }
}

void CoppOrch::generatePolicerCounterIdList()
{
    SWSS_LOG_ENTER();

    if (!isPolicerStatsCapable())
    {
        SWSS_LOG_INFO("COPP_STATS enabled but SAI does not advertise policer stats; skipping counter generation");
        return;
    }

    for (const auto& kv : m_trap_group_policer_map)
    {
        sai_object_id_t trap_group_id = kv.first;
        const policer_object& policer = kv.second;

        if (policer.policer_id == SAI_NULL_OBJECT_ID)
        {
            continue;
        }

        std::string trap_group_name;
        for (const auto& tg : m_trap_group_map)
        {
            if (tg.second == trap_group_id)
            {
                trap_group_name = tg.first;
                break;
            }
        }

        if (trap_group_name.empty())
        {
            SWSS_LOG_WARN("Could not find trap group name for trap group OID %" PRIx64, trap_group_id);
            continue;
        }

        bindPolicerCounter(policer.policer_id, trap_group_name);
    }
}

void CoppOrch::clearPolicerCounterIdList()
{
    SWSS_LOG_ENTER();

    for (const auto& kv : m_trap_group_policer_map)
    {
        const policer_object& policer = kv.second;

        if (policer.policer_id != SAI_NULL_OBJECT_ID)
        {
            unbindPolicerCounter(kv.second.policer_id);
        }
    }
}

bool CoppOrch::bindPolicerCounter(sai_object_id_t policer_id, const std::string &trap_group_name)
{
    SWSS_LOG_ENTER();

    auto flex_counters_orch = gDirectory.get<FlexCounterOrch*>();

    if (!flex_counters_orch || !flex_counters_orch->getCoppPolicerCounterState())
    {
        return false;
    }

    if (policer_id == SAI_NULL_OBJECT_ID)
    {
        return false;
    }

    // No-op when the SAI advertises none of the wishlisted stats; this also
    // covers the bind from createPolicer(), which runs before COPP_STATS is enabled.
    auto supported_stats = getSupportedPolicerStatIds();
    if (supported_stats.empty())
    {
        SWSS_LOG_INFO("Policer stats not supported by SAI; skipping bind for trap group %s",
                      trap_group_name.c_str());
        return false;
    }

    if (m_policer_obj_name_map.count(policer_id) > 0)
    {
        SWSS_LOG_DEBUG("Policer counter already bound for trap group %s", trap_group_name.c_str());
        return true;
    }

    // Warm reboot re-creates the policer under a new VID, and installed_counters
    // doesn't know the old one, so its FLEX_COUNTER entry has to be dropped here.
    std::string policer_oid = sai_serialize_object_id(policer_id);
    std::string old_oid;
    if (m_policerCounterTable->hget("", trap_group_name, old_oid) && old_oid != policer_oid)
    {
        stopFlexCounterPolling(gSwitchId, std::string(COPP_STATS_COUNTER_FLEX_COUNTER_GROUP) + ":" + old_oid);
        m_counter_db->del("COUNTERS:" + old_oid);
    }

    vector<FieldValueTuple> nameMapFvs;
    nameMapFvs.emplace_back(trap_group_name, policer_oid);
    m_policerCounterTable->set("", nameMapFvs);

    // Defer FlexCounter registration until the policer's VID->RID mapping exists
    auto was_empty = m_pendingPolicerAddToFlexCntr.empty();
    m_pendingPolicerAddToFlexCntr[policer_id] = trap_group_name;

    if (was_empty)
    {
        m_FlexCounterUpdTimer->start();
    }

    m_policer_obj_name_map.emplace(policer_id, trap_group_name);

    SWSS_LOG_INFO("Bound policer counter for trap group %s, policer OID %" PRIx64 " (%zu stats)",
                  trap_group_name.c_str(), policer_id, supported_stats.size());

    return true;
}

void CoppOrch::unbindPolicerCounter(sai_object_id_t policer_id)
{
    SWSS_LOG_ENTER();

    if (policer_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_WARN("Policer id provided is null, unable to unbind policer counter");
        return;
    }

    auto iter = m_policer_obj_name_map.find(policer_id);
    if (iter == m_policer_obj_name_map.end())
    {
        return;
    }

    // Clear FLEX_COUNTER table, or drop the not-yet-registered pending entry
    auto pending_iter = m_pendingPolicerAddToFlexCntr.find(policer_id);
    if (pending_iter == m_pendingPolicerAddToFlexCntr.end())
    {
        m_policer_counter_manager.clearCounterIdList(policer_id);
    }
    else
    {
        m_pendingPolicerAddToFlexCntr.erase(pending_iter);
    }

    m_policerCounterTable->hdel("", iter->second);
    SWSS_LOG_INFO("Unbound policer counter for trap group %s", iter->second.c_str());

    m_policer_obj_name_map.erase(iter);
}

// Queried once and cached for orchagent's lifetime.
bool CoppOrch::isPolicerStatSupported(sai_policer_stat_t stat)
{
    if (!m_policer_stats_caps_queried)
    {
        sai_stat_capability_list_t cap_list = { .count = 0, .list = nullptr };

        auto status = sai_query_stats_capability(gSwitchId, SAI_OBJECT_TYPE_POLICER, &cap_list);
        if (status != SAI_STATUS_SUCCESS && status != SAI_STATUS_BUFFER_OVERFLOW)
        {
            SWSS_LOG_NOTICE("sai_query_stats_capability(POLICER) returned %d; treating policer stats as unsupported",
                            status);
            m_policer_stats_caps_queried = true;
            return false;
        }

        m_policer_stats_caps.resize(cap_list.count);
        cap_list.list = m_policer_stats_caps.data();

        status = sai_query_stats_capability(gSwitchId, SAI_OBJECT_TYPE_POLICER, &cap_list);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_NOTICE("sai_query_stats_capability(POLICER) second call returned %d; treating policer stats as unsupported",
                            status);
            m_policer_stats_caps.clear();
            m_policer_stats_caps_queried = true;
            return false;
        }
        m_policer_stats_caps_queried = true;
    }

    return std::any_of(m_policer_stats_caps.cbegin(), m_policer_stats_caps.cend(),
        [stat](const sai_stat_capability_t& c) {
            // Counter group polls in READ mode; ignore READ_AND_CLEAR-only stats
            return static_cast<sai_policer_stat_t>(c.stat_enum) == stat &&
                   (c.stat_modes & SAI_STATS_MODE_READ);
        });
}

std::unordered_set<std::string> CoppOrch::getSupportedPolicerStatIds()
{
    std::unordered_set<std::string> out;
    for (const auto& entry : policer_stat_wishlist)
    {
        if (isPolicerStatSupported(entry.first))
        {
            out.emplace(entry.second);
        }
    }
    return out;
}

bool CoppOrch::isPolicerStatsCapable()
{
    return !getSupportedPolicerStatIds().empty();
}

void CoppOrch::publishPolicerStatsCapability()
{
    SWSS_LOG_ENTER();

    // Wishlist order keeps the string stable; the names double as COUNTERS_DB
    // field names, so the CLI needs no mapping table.
    auto supported = getSupportedPolicerStatIds();
    std::string supported_csv;
    for (const auto& entry : policer_stat_wishlist)
    {
        if (supported.find(entry.second) == supported.end())
        {
            continue;
        }
        if (!supported_csv.empty())
        {
            supported_csv += ",";
        }
        supported_csv += entry.second;
    }

    std::vector<FieldValueTuple> fv;
    fv.emplace_back(SWITCH_CAPABILITY_TABLE_COPP_POLICER_STATS_CAPABLE,
                    supported.empty() ? "false" : "true");
    // Omitted when empty: an empty HSET value makes hiredis throw bad_alloc.
    if (!supported_csv.empty())
    {
        fv.emplace_back(SWITCH_CAPABILITY_TABLE_COPP_POLICER_STATS_SUPPORTED,
                        supported_csv);
    }

    if (gSwitchOrch)
    {
        gSwitchOrch->set_switch_capability(fv);
        SWSS_LOG_NOTICE("Published %s = %s",
                        SWITCH_CAPABILITY_TABLE_COPP_POLICER_STATS_CAPABLE,
                        fv.front().second.c_str());
    }
    else
    {
        SWSS_LOG_WARN("gSwitchOrch unavailable; cannot publish %s",
                      SWITCH_CAPABILITY_TABLE_COPP_POLICER_STATS_CAPABLE);
    }
}
