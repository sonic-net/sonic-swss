#include <map>
#include <set>
#include <inttypes.h>
#include <iomanip>

#include "switchorch.h"
#include "crmorch.h"
#include "converter.h"
#include "notifier.h"
#include "notificationproducer.h"
#include "macaddress.h"
#include "return_code.h"
#include "saihelper.h"
#include "sai_serialize.h"
#include "notifications.h"
#include "redisapi.h"

using namespace std;
using namespace swss;

extern sai_object_id_t gSwitchId;
extern sai_switch_api_t *sai_switch_api;
extern sai_acl_api_t *sai_acl_api;
extern sai_hash_api_t *sai_hash_api;
extern MacAddress gMacAddress;
extern MacAddress gVxlanMacAddress;
extern CrmOrch *gCrmOrch;
extern event_handle_t g_events_handle;
extern string gMyAsicName;
extern string gMySwitchType;

// defines ------------------------------------------------------------------------------------------------------------

#define SWITCH_STAT_COUNTER_POLLING_INTERVAL_MS 60000

// constants ----------------------------------------------------------------------------------------------------------

static const vector<sai_switch_stat_t> switch_stat_ids =
{
    SAI_SWITCH_STAT_DROPPED_TRIM_PACKETS,
    SAI_SWITCH_STAT_TX_TRIM_PACKETS
};

const map<string, sai_switch_attr_t> switch_attribute_map =
{
    {"fdb_unicast_miss_packet_action",      SAI_SWITCH_ATTR_FDB_UNICAST_MISS_PACKET_ACTION},
    {"fdb_broadcast_miss_packet_action",    SAI_SWITCH_ATTR_FDB_BROADCAST_MISS_PACKET_ACTION},
    {"fdb_multicast_miss_packet_action",    SAI_SWITCH_ATTR_FDB_MULTICAST_MISS_PACKET_ACTION},
    {"ecmp_hash_seed",                      SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_SEED},
    {"lag_hash_seed",                       SAI_SWITCH_ATTR_LAG_DEFAULT_HASH_SEED},
    {"fdb_aging_time",                      SAI_SWITCH_ATTR_FDB_AGING_TIME},
    {"debug_shell_enable",                  SAI_SWITCH_ATTR_SWITCH_SHELL_ENABLE},
    {"vxlan_port",                          SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT},
    {"vxlan_router_mac",                    SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC},
    {"ecmp_hash_offset",                    SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_OFFSET},
    {"lag_hash_offset",                     SAI_SWITCH_ATTR_LAG_DEFAULT_HASH_OFFSET},
    {"credit_watchdog",                     SAI_SWITCH_ATTR_CREDIT_WD},
    {"credit_watchdog_timer",               SAI_SWITCH_ATTR_CREDIT_WD_TIMER}
};

const map<string, sai_switch_tunnel_attr_t> switch_tunnel_attribute_map =
{
    {"vxlan_sport", SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT},
    {"vxlan_mask", SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT_MASK},
    {"vxlan_security",  SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT_SECURITY}
};

const map<string, sai_packet_action_t> packet_action_map =
{
    {"drop",    SAI_PACKET_ACTION_DROP},
    {"forward", SAI_PACKET_ACTION_FORWARD},
    {"trap",    SAI_PACKET_ACTION_TRAP}
};

const map<string, sai_switch_attr_t> switch_asic_sdk_health_event_severity_to_switch_attribute_map =
{
    {"fatal", SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY},
    {"warning", SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY},
    {"notice", SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY}
};

const map<sai_switch_asic_sdk_health_severity_t, string> switch_asic_sdk_health_event_severity_reverse_map =
{
    {SAI_SWITCH_ASIC_SDK_HEALTH_SEVERITY_FATAL, "fatal"},
    {SAI_SWITCH_ASIC_SDK_HEALTH_SEVERITY_WARNING, "warning"},
    {SAI_SWITCH_ASIC_SDK_HEALTH_SEVERITY_NOTICE, "notice"},
};

const map<sai_switch_asic_sdk_health_category_t, string> switch_asic_sdk_health_event_category_reverse_map =
{
    {SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW, "software"},
    {SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW, "firmware"},
    {SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW, "cpu_hw"},
    {SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW, "asic_hw"}
};

const map<string, sai_switch_asic_sdk_health_category_t> switch_asic_sdk_health_event_category_map =
{
    {"software", SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW},
    {"firmware", SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW},
    {"cpu_hw", SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW},
    {"asic_hw", SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW}
};

const std::set<sai_switch_asic_sdk_health_category_t> switch_asic_sdk_health_event_category_universal_set =
{
    SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_SW,
    SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_FW,
    SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_CPU_HW,
    SAI_SWITCH_ASIC_SDK_HEALTH_CATEGORY_ASIC_HW
};

const std::set<std::string> switch_non_sai_attribute_set = {"ordered_ecmp"};

// functions ----------------------------------------------------------------------------------------------------------

static std::unordered_set<std::string> serializeSwitchCounterStats(const std::vector<sai_switch_stat_t> statIdList)
{
    std::unordered_set<std::string> stats;

    for (const auto &cit : statIdList)
    {
        stats.emplace(sai_serialize_switch_stat(cit));
    }

    return stats;
}

// Switch OA ----------------------------------------------------------------------------------------------------------

void SwitchOrch::set_switch_pfc_dldr_capability()
{
    vector<FieldValueTuple> fvVector;

    /* Query PFC DLDR capability. SAI_QUEUE_ATTR_ENABLE_PFC_DLDR covers both
     * deadlock detection and recovery in hardware, so it distinguishes a
     * complete hardware watchdog from a hybrid one, which only supports
     * SAI_QUEUE_ATTR_PFC_DLR_INIT. */
    bool rv = querySwitchCapability(SAI_OBJECT_TYPE_QUEUE, SAI_QUEUE_ATTR_ENABLE_PFC_DLDR);
    if (rv == false)
    {
        SWSS_LOG_INFO("Queue level PFC DLDR configuration is not supported");
        m_PfcDldrEnable = false;
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PFC_DLDR_CAPABLE, "false");
    }
    else
    {
        SWSS_LOG_INFO("Queue level PFC DLDR configuration is supported");
        m_PfcDldrEnable = true;
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PFC_DLDR_CAPABLE, "true");
    }
    set_switch_capability(fvVector);
}

void SwitchOrch::set_switch_pfc_dlr_init_capability()
{
    vector<FieldValueTuple> fvVector;

    /* Query PFC DLR INIT capability */
    bool rv = querySwitchCapability(SAI_OBJECT_TYPE_QUEUE, SAI_QUEUE_ATTR_PFC_DLR_INIT);
    if (rv == false)
    {
        SWSS_LOG_INFO("Queue level PFC DLR INIT configuration is not supported");
        m_PfcDlrInitEnable = false;
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PFC_DLR_INIT_CAPABLE, "false");
    }
    else
    {
        SWSS_LOG_INFO("Queue level PFC DLR INIT configuration is supported");
        m_PfcDlrInitEnable = true;
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PFC_DLR_INIT_CAPABLE, "true");
    }
    set_switch_capability(fvVector);
}

void SwitchOrch::set_switch_bfd_next_hop_capability()
{
    vector<FieldValueTuple> fvVector;
    sai_attr_capability_t use_next_hop_cap;
    sai_attr_capability_t next_hop_id_cap;
    bool capable = false;

    sai_status_t use_nh_status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_BFD_SESSION,
                                                                SAI_BFD_SESSION_ATTR_USE_NEXT_HOP,
                                                                &use_next_hop_cap);
    sai_status_t nh_id_status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_BFD_SESSION,
                                                               SAI_BFD_SESSION_ATTR_NEXT_HOP_ID,
                                                               &next_hop_id_cap);
    if (use_nh_status == SAI_STATUS_SUCCESS && nh_id_status == SAI_STATUS_SUCCESS &&
        use_next_hop_cap.create_implemented &&
        next_hop_id_cap.create_implemented && next_hop_id_cap.set_implemented)
    {
        capable = true;
        SWSS_LOG_INFO("SAI_BFD nexthop injection (USE_NEXT_HOP and NEXT_HOP_ID) are implemented");
    }
    else
    {
        if (use_nh_status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query attribute SAI_BFD_SESSION_ATTR_USE_NEXT_HOP %x", use_nh_status);
        }
        if (nh_id_status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query attribute SAI_BFD_SESSION_ATTR_NEXT_HOP_ID %x", nh_id_status);
        }
        SWSS_LOG_INFO("SAI_BFD nexthop injection is not fully implemented");
    }

    fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_BFD_NEXT_HOP_CAPABLE, capable ? "true" : "false");
    set_switch_capability(fvVector);
}

SwitchOrch::SwitchOrch(DBConnector *db, vector<TableConnector>& connectors, TableConnector switchTable):
        Orch(connectors),
        m_switchTable(switchTable.first, switchTable.second),
        m_db(db),
        m_stateDb(new DBConnector("STATE_DB", 0, false, "", true)),
        m_asicSensorsTable(new Table(m_stateDb.get(), ASIC_TEMPERATURE_INFO_TABLE_NAME)),
        m_sensorsPollerTimer (new SelectableTimer((timespec { .tv_sec = DEFAULT_ASIC_SENSORS_POLLER_INTERVAL, .tv_nsec = 0 }))),
        m_stateDbForNotification(new DBConnector("STATE_DB", 0, false, "", true)),
        m_asicSdkHealthEventTable(new Table(m_stateDbForNotification.get(), STATE_ASIC_SDK_HEALTH_EVENT_TABLE_NAME)),
        m_counterManager(SWITCH_STAT_COUNTER_FLEX_COUNTER_GROUP, StatsMode::READ, SWITCH_STAT_COUNTER_POLLING_INTERVAL_MS, false)
{
    m_restartCheckNotificationConsumer = new NotificationConsumer(db, "RESTARTCHECK");
    auto restartCheckNotifier = new Notifier(m_restartCheckNotificationConsumer, this, "RESTARTCHECK");
    Orch::addExecutor(restartCheckNotifier);

    initAsicSdkHealthEventNotification();
    set_switch_pfc_dlr_init_capability();
    set_switch_pfc_dldr_capability();
    set_switch_bfd_next_hop_capability();
    initSensorsTable();
    querySwitchTpidCapability();
    querySwitchPortEgressSampleCapability();
    querySwitchMirrorOnDropCapability();
    querySwitchPortMirrorCapability();
    querySwitchSamplePacketCapability();
    querySwitchHashDefaults();
    setSwitchIcmpOffloadCapability();
    setFastLinkupCapability();

    auto executorT = new ExecutableTimer(m_sensorsPollerTimer, this, "ASIC_SENSORS_POLL_TIMER");
    Orch::addExecutor(executorT);
}

void SwitchOrch::generateSwitchCounterNameMap() const
{
    SWSS_LOG_ENTER();

    DBConnector db("COUNTERS_DB", 0, false, "", true);
    Table table(&db, COUNTERS_SWITCH_NAME_MAP);

    FieldValueTuple tuple("ASIC", sai_serialize_object_id(gSwitchId));
    std::vector<FieldValueTuple> fvList = { tuple };

    table.set("", fvList);

    SWSS_LOG_NOTICE("Wrote switch name mapping to Counters DB");
}

void SwitchOrch::generateSwitchCounterIdList()
{
    if (m_isSwitchCounterIdListGenerated)
    {
        return;
    }

    auto switchStats = serializeSwitchCounterStats(switch_stat_ids);
    m_counterManager.setCounterIdList(gSwitchId, CounterType::SWITCH, switchStats);

    generateSwitchCounterNameMap();

    m_isSwitchCounterIdListGenerated = true;
}

void SwitchOrch::initAsicSdkHealthEventNotification()
{
    sai_attribute_t attr;
    sai_status_t status;
    vector<FieldValueTuple> fvVector;
    vector<tuple<sai_switch_attr_t, const string, const string>> reg_severities = {
        {SAI_SWITCH_ATTR_REG_FATAL_SWITCH_ASIC_SDK_HEALTH_CATEGORY, SWITCH_CAPABILITY_TABLE_REG_FATAL_ASIC_SDK_HEALTH_CATEGORY, "fatal"},
        {SAI_SWITCH_ATTR_REG_WARNING_SWITCH_ASIC_SDK_HEALTH_CATEGORY, SWITCH_CAPABILITY_TABLE_REG_WARNING_ASIC_SDK_HEALTH_CATEGORY, "warning"},
        {SAI_SWITCH_ATTR_REG_NOTICE_SWITCH_ASIC_SDK_HEALTH_CATEGORY, SWITCH_CAPABILITY_TABLE_REG_NOTICE_ASIC_SDK_HEALTH_CATEGORY, "notice"}
    };

    bool supported = querySwitchCapability(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_SWITCH_ASIC_SDK_HEALTH_EVENT_NOTIFY);
    if (supported)
    {
        attr.id = SAI_SWITCH_ATTR_SWITCH_ASIC_SDK_HEALTH_EVENT_NOTIFY;
        attr.value.ptr = (void *)on_switch_asic_sdk_health_event;
        status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to register ASIC/SDK health event handler: %s", sai_serialize_status(status).c_str());
            supported = false;
        }
        else
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_ASIC_SDK_HEALTH_EVENT_CAPABLE, "true");
        }
    }
    else
    {
        SWSS_LOG_NOTICE("ASIC/SDK health event is not supported");
    }

    DBConnector cfgDb("CONFIG_DB", 0);
    Table cfgSuppressASHETable(&cfgDb, CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME);
    string suppressedCategories;
    bool atLeastOneSupported = false;

    if (!supported)
    {
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_ASIC_SDK_HEALTH_EVENT_CAPABLE, "false");
        for (auto c : reg_severities)
        {
            fvVector.emplace_back(get<1>(c), "false");
        }
        set_switch_capability(fvVector);

        return;
    }

    for (auto c : reg_severities)
    {
        supported = querySwitchCapability(SAI_OBJECT_TYPE_SWITCH, get<0>(c));
        if (supported)
        {
            cfgSuppressASHETable.hget(get<2>(c), "categories", suppressedCategories);
            registerAsicSdkHealthEventCategories(get<0>(c), get<2>(c), suppressedCategories, true);
            suppressedCategories.clear();

            m_supportedAsicSdkHealthEventAttributes.insert(get<0>(c));
            fvVector.emplace_back(get<1>(c), "true");
        }
        else
        {
            SWSS_LOG_NOTICE("Unsupport to register ASIC/SDK health categories for severity %s", get<2>(c).c_str());
            fvVector.emplace_back(get<1>(c), "false");
        }
        atLeastOneSupported = atLeastOneSupported || supported;
    }

    set_switch_capability(fvVector);

    if (atLeastOneSupported)
    {
        try
        {
            // Load the Lua script to eliminate oldest entries
            string eliminateEventsLuaScript = swss::loadLuaScript("eliminate_events.lua");
            m_eliminateEventsSha = swss::loadRedisScript(m_stateDb.get(), eliminateEventsLuaScript);

            // Init timer
            auto interv = timespec { .tv_sec = ASIC_SDK_HEALTH_EVENT_ELIMINATE_INTERVAL, .tv_nsec = 0 };
            m_eliminateEventsTimer = new SelectableTimer(interv);
            auto executor = new ExecutableTimer(m_eliminateEventsTimer, this, "ASIC_SDK_HEALTH_EVENT_ELIMINATE_TIMER");
            Orch::addExecutor(executor);
            m_eliminateEventsTimer->start();
        }
        catch (...)
        {
            // This can happen only on mock test. If it happens on a real switch, we should log an error message
            SWSS_LOG_ERROR("Unable to load the Lua script to eliminate events\n");
        }
    }
}

void SwitchOrch::initAclGroupsBindToSwitch()
{
    // Create an ACL group per stage, INGRESS, EGRESS and PRE_INGRESS
    for (auto stage_it : aclStageLookup)
    {
        auto status = createAclGroup(fvValue(stage_it), &m_aclGroups[fvValue(stage_it)]);
        if (!status.ok())
        {
            status.prepend("Failed to create ACL group for stage " + fvField(stage_it) + ": ");
            SWSS_LOG_THROW("%s", status.message().c_str());
        }
        SWSS_LOG_NOTICE("Created ACL group for stage %s", fvField(stage_it).c_str());
        status = bindAclGroupToSwitch(fvValue(stage_it), m_aclGroups[fvValue(stage_it)]);
        if (!status.ok())
        {
            status.prepend("Failed to bind ACL group to stage " + fvField(stage_it) + ": ");
            SWSS_LOG_THROW("%s", status.message().c_str());
        }
    }
}

std::map<sai_acl_stage_t, referenced_object> &SwitchOrch::getAclGroupsBindingToSwitch()
{
    return m_aclGroups;
}

ReturnCode SwitchOrch::createAclGroup(const sai_acl_stage_t &group_stage, referenced_object *acl_grp)
{
    SWSS_LOG_ENTER();

    std::vector<sai_attribute_t> acl_grp_attrs;
    sai_attribute_t acl_grp_attr;
    acl_grp_attr.id = SAI_ACL_TABLE_GROUP_ATTR_ACL_STAGE;
    acl_grp_attr.value.s32 = group_stage;
    acl_grp_attrs.push_back(acl_grp_attr);

    acl_grp_attr.id = SAI_ACL_TABLE_GROUP_ATTR_TYPE;
    acl_grp_attr.value.s32 = querySupportedAclTableGroupType(gSwitchId);
    acl_grp_attrs.push_back(acl_grp_attr);

    acl_grp_attr.id = SAI_ACL_TABLE_ATTR_ACL_BIND_POINT_TYPE_LIST;
    std::vector<int32_t> bpoint_list;
    bpoint_list.push_back(SAI_ACL_BIND_POINT_TYPE_SWITCH);
    acl_grp_attr.value.s32list.count = (uint32_t)bpoint_list.size();
    acl_grp_attr.value.s32list.list = bpoint_list.data();
    acl_grp_attrs.push_back(acl_grp_attr);

    CHECK_ERROR_AND_LOG_AND_RETURN(sai_acl_api->create_acl_table_group(&acl_grp->m_saiObjectId, gSwitchId,
                                                                       (uint32_t)acl_grp_attrs.size(),
                                                                       acl_grp_attrs.data()),
                                   "Failed to create ACL group for stage " << group_stage);
    if (group_stage == SAI_ACL_STAGE_INGRESS || group_stage == SAI_ACL_STAGE_PRE_INGRESS ||
        group_stage == SAI_ACL_STAGE_EGRESS)
    {
        gCrmOrch->incCrmAclUsedCounter(CrmResourceType::CRM_ACL_GROUP, (sai_acl_stage_t)group_stage,
                                       SAI_ACL_BIND_POINT_TYPE_SWITCH);
    }
    SWSS_LOG_INFO("Suceeded to create ACL group %s in stage %d ",
                  sai_serialize_object_id(acl_grp->m_saiObjectId).c_str(), group_stage);
    return ReturnCode();
}

ReturnCode SwitchOrch::bindAclGroupToSwitch(const sai_acl_stage_t &group_stage, const referenced_object &acl_grp)
{
    SWSS_LOG_ENTER();

    auto switch_attr_it = aclStageToSwitchAttrLookup.find(group_stage);
    if (switch_attr_it == aclStageToSwitchAttrLookup.end())
    {
        LOG_ERROR_AND_RETURN(ReturnCode(StatusCode::SWSS_RC_INVALID_PARAM)
                             << "Failed to set ACL group(" << acl_grp.m_saiObjectId
                             << ") to the SWITCH bind point at stage " << group_stage);
    }
    sai_attribute_t attr;
    attr.id = switch_attr_it->second;
    attr.value.oid = acl_grp.m_saiObjectId;
    auto sai_status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    if (sai_status != SAI_STATUS_SUCCESS)
    {
        LOG_ERROR_AND_RETURN(ReturnCode(sai_status) << "[SAI] Failed to set_switch_attribute with attribute.id="
                                                    << attr.id << " and acl group oid=" << acl_grp.m_saiObjectId);
    }
    return ReturnCode();
}

void SwitchOrch::doCfgSensorsTableTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple t = it->second;
        string table_attr = kfvKey(t);
        string op = kfvOp(t);

        if (op == SET_COMMAND)
        {
            FieldValueTuple fvt = kfvFieldsValues(t)[0];
            SWSS_LOG_NOTICE("ASIC sensors : set %s(%s) to %s", table_attr.c_str(), fvField(fvt).c_str(), fvValue(fvt).c_str());

            if (table_attr == ASIC_SENSORS_POLLER_STATUS)
            {
                if (fvField(fvt) == "admin_status")
                {
                    if (fvValue(fvt) == "enable" && !m_sensorsPollerEnabled)
                    {
                        m_sensorsPollerTimer->start();
                        m_sensorsPollerEnabled = true;
                    }
                    else if (fvValue(fvt) == "disable")
                    {
                        m_sensorsPollerEnabled = false;
                    }
                    else
                    {
                        SWSS_LOG_ERROR("ASIC sensors : unsupported operation for poller state %d",m_sensorsPollerEnabled);
                    }
                }
                else
                {
                    SWSS_LOG_ERROR("ASIC sensors : unsupported field in attribute %s", ASIC_SENSORS_POLLER_STATUS);
                }
            }
            else if (table_attr == ASIC_SENSORS_POLLER_INTERVAL)
            {
                auto interval=to_int<time_t>(fvValue(fvt));

                if (fvField(fvt) == "interval")
                {
                    if (interval != m_sensorsPollerInterval)
                    {
                        auto intervT = timespec { .tv_sec = interval , .tv_nsec = 0 };
                        m_sensorsPollerTimer->setInterval(intervT);
                        m_sensorsPollerInterval = interval;
                        m_sensorsPollerIntervalChanged = true;
                    }
                    else
                    {
                        SWSS_LOG_INFO("ASIC sensors : poller interval unchanged : %s seconds", to_string(m_sensorsPollerInterval).c_str());
                    }
                }
                else
                {
                    SWSS_LOG_ERROR("ASIC sensors : unsupported field in attribute %s", ASIC_SENSORS_POLLER_INTERVAL);
                }
            }
            else
            {
                SWSS_LOG_ERROR("ASIC sensors : unsupported attribute %s", table_attr.c_str());
            }
        }
        else
        {
            SWSS_LOG_ERROR("ASIC sensors : unsupported operation %s",op.c_str());
        }

        it = consumer.m_toSync.erase(it);
    }
}

void SwitchOrch::setSwitchNonSaiAttributes(swss::FieldValueTuple &val)
{
    auto attribute = fvField(val);
    auto value = fvValue(val);

    if (attribute == "ordered_ecmp")
    {
        vector<FieldValueTuple> fvVector;
        if (value == "true")
        {
            const auto* meta = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, SAI_NEXT_HOP_GROUP_ATTR_TYPE);
            if (meta && meta->isenum)
            {
                vector<int32_t> values_list(meta->enummetadata->valuescount);
                sai_s32_list_t values;
                values.count = static_cast<uint32_t>(values_list.size());
                values.list = values_list.data();

                auto status = sai_query_attribute_enum_values_capability(gSwitchId,
                                                                         SAI_OBJECT_TYPE_NEXT_HOP_GROUP,
                                                                         SAI_NEXT_HOP_GROUP_ATTR_TYPE,
                                                                         &values);
                if (status == SAI_STATUS_SUCCESS)
                {
                    for (size_t i = 0; i < values.count; i++)
                    {
                        if (values.list[i] == SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_ORDERED_ECMP)
                        {
                            m_orderedEcmpEnable = true;
                            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_ORDERED_ECMP_CAPABLE, "true");
                            set_switch_capability(fvVector);
                            SWSS_LOG_NOTICE("Ordered ECMP/Nexthop-Group is configured");
                            return;
                        }
                    }
                }
            }
        }
        m_orderedEcmpEnable = false;
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_ORDERED_ECMP_CAPABLE, "false");
        set_switch_capability(fvVector);
        SWSS_LOG_NOTICE("Ordered ECMP/Nexthop-Group is not configured");
        return;
    }
}

sai_status_t SwitchOrch::setSwitchTunnelVxlanParams(swss::FieldValueTuple &val)
{
    auto attribute = fvField(val);
    auto value = fvValue(val);
    sai_attribute_t attr;
    sai_status_t status;

    if (!m_vxlanSportUserModeEnabled)
    {
        // Enable Vxlan src port range feature
        vector<sai_attribute_t> attrs;
        attr.id = SAI_SWITCH_TUNNEL_ATTR_TUNNEL_TYPE;
        attr.value.s32 = SAI_TUNNEL_TYPE_VXLAN;
        attrs.push_back(attr);
        attr.id = SAI_SWITCH_TUNNEL_ATTR_TUNNEL_VXLAN_UDP_SPORT_MODE;
        attr.value.s32 = SAI_TUNNEL_VXLAN_UDP_SPORT_MODE_USER_DEFINED;
        attrs.push_back(attr);
        sai_attr_capability_t capability;
        status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_SWITCH_TUNNEL,
                                                SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT_SECURITY, &capability);
        if (status == SAI_STATUS_SUCCESS) {
            if (capability.create_implemented) {
                attr.id = SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT_SECURITY;
                attr.value.booldata = false;
                attrs.push_back(attr);
            }
            else
            {
                SWSS_LOG_NOTICE("VXLAN UDP sport security attribute not supported for switch tunnel creation, skipping attribute creation");
            }
        }
        else
        {
            SWSS_LOG_WARN("VXLAN UDP sport security attribute query capability failed, rv:%d", status);
        }

        status = sai_switch_api->create_switch_tunnel(&m_switchTunnelId, gSwitchId, static_cast<uint32_t>(attrs.size()), attrs.data());

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to create switch_tunnel object, rv:%d",  status);
            return status;
        }

        m_vxlanSportUserModeEnabled = true;
    }

    attr.id = switch_tunnel_attribute_map.at(attribute);
    switch (attr.id)
    {
        case SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT:
            attr.value.u16 = to_uint<uint16_t>(value);
            break;
        case SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT_MASK:
            attr.value.u8 = to_uint<uint8_t>(value);
            break;
        case SAI_SWITCH_TUNNEL_ATTR_VXLAN_UDP_SPORT_SECURITY:
            if (value == "true")
            {
                attr.value.booldata = true;
            }
            else if (value == "false")
            {
                attr.value.booldata = false;
            }
            else
            {
                SWSS_LOG_ERROR("vxlan_security invalid value '%s' (use string \"true\" or \"false\"); defaulting to false", value.c_str());
                attr.value.booldata = false;
            }
            break;
        default:
            SWSS_LOG_ERROR("Invalid switch tunnel attribute id %d", attr.id);
            return SAI_STATUS_SUCCESS;
    }

    status  = sai_switch_api->set_switch_tunnel_attribute(m_switchTunnelId, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set tunnnel switch attribute %s to %s, rv:%d", attribute.c_str(), value.c_str(), status);
        return status;
    }

    SWSS_LOG_NOTICE("Set switch attribute %s to %s", attribute.c_str(), value.c_str());
    return SAI_STATUS_SUCCESS;
}

void SwitchOrch::doAppSwitchTableTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto it = consumer.m_toSync.begin();
    while (it != consumer.m_toSync.end())
    {
        auto t = it->second;
        auto op = kfvOp(t);
        bool retry = false;

        if (op == SET_COMMAND)
        {
            for (auto i : kfvFieldsValues(t))
            {
                auto attribute = fvField(i);

                if (switch_non_sai_attribute_set.find(attribute) != switch_non_sai_attribute_set.end())
                {
                    setSwitchNonSaiAttributes(i);
                    continue;
                }
                else if (switch_attribute_map.find(attribute) == switch_attribute_map.end())
                {
                    // Check additionally 'switch_tunnel_attribute_map' for Switch Tunnel
                    if (switch_tunnel_attribute_map.find(attribute) == switch_tunnel_attribute_map.end())
                    {
                        SWSS_LOG_ERROR("Unsupported switch attribute %s", attribute.c_str());
                        break;
                    }

                    auto status = setSwitchTunnelVxlanParams(i);
                    if ((status != SAI_STATUS_SUCCESS) && (handleSaiSetStatus(SAI_API_SWITCH, status) == task_need_retry))
                    {
                        retry = true;
                        break;
                    }

                    continue;
                }

                auto value = fvValue(i);

                sai_attribute_t attr;
                attr.id = switch_attribute_map.at(attribute);

                MacAddress mac_addr;
                bool invalid_attr = false;
                bool ret = false;
                bool unsupported_attr = false;
                switch (attr.id)
                {
                    case SAI_SWITCH_ATTR_FDB_UNICAST_MISS_PACKET_ACTION:
                    case SAI_SWITCH_ATTR_FDB_BROADCAST_MISS_PACKET_ACTION:
                    case SAI_SWITCH_ATTR_FDB_MULTICAST_MISS_PACKET_ACTION:
                        if (packet_action_map.find(value) == packet_action_map.end())
                        {
                            SWSS_LOG_ERROR("Unsupported packet action %s", value.c_str());
                            invalid_attr = true;
                            break;
                        }
                        attr.value.s32 = packet_action_map.at(value);
                        break;

                    case SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_SEED:
                    case SAI_SWITCH_ATTR_LAG_DEFAULT_HASH_SEED:
                        attr.value.u32 = to_uint<uint32_t>(value);
                        break;

                    case SAI_SWITCH_ATTR_FDB_AGING_TIME:
                        attr.value.u32 = to_uint<uint32_t>(value);
                        break;

                    case SAI_SWITCH_ATTR_SWITCH_SHELL_ENABLE:
                        attr.value.booldata = to_uint<bool>(value);
                        break;

                    case SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT:
                        saveVxlanSwitchAttrDefault(SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT);
                        attr.value.u16 = to_uint<uint16_t>(value);
                        break;

                    case SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC:
                        saveVxlanSwitchAttrDefault(SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC);
                        mac_addr = value;
                        gVxlanMacAddress = mac_addr;
                        memcpy(attr.value.mac, mac_addr.getMac(), sizeof(sai_mac_t));
                        break;

                    case SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_OFFSET:
                        ret = querySwitchCapability(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_OFFSET);
                        if (ret == false)
                        {
                            unsupported_attr = true;
                        }
                        else
                        {
                            attr.value.u8 = to_uint<uint8_t>(value);
                        }
                        break;
                    case SAI_SWITCH_ATTR_LAG_DEFAULT_HASH_OFFSET:
                        ret = querySwitchCapability(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_LAG_DEFAULT_HASH_OFFSET);
                        if (ret == false)
                        {
                            unsupported_attr = true;
                        }
                        else
                        {
                            attr.value.u8 = to_uint<uint8_t>(value);
                        }
                        break;

                    case SAI_SWITCH_ATTR_CREDIT_WD:
                        // SAI gates this attribute to VOQ switches (validonly
                        // SAI_SWITCH_ATTR_TYPE == SAI_SWITCH_TYPE_VOQ). Skip on
                        // non-VOQ rather than letting SAI return NOT_SUPPORTED.
                        if (gMySwitchType != "voq")
                        {
                            SWSS_LOG_NOTICE("credit_watchdog is VOQ-only; switch type is '%s', skipping",
                                            gMySwitchType.c_str());
                            unsupported_attr = true;
                        }
                        else
                        {
                            attr.value.booldata = to_uint<bool>(value);
                        }
                        break;

                    case SAI_SWITCH_ATTR_CREDIT_WD_TIMER:
                        if (gMySwitchType != "voq")
                        {
                            SWSS_LOG_NOTICE("credit_watchdog_timer is VOQ-only; switch type is '%s', skipping",
                                            gMySwitchType.c_str());
                            unsupported_attr = true;
                        }
                        else
                        {
                            attr.value.u32 = to_uint<uint32_t>(value);
                        }
                        break;

                    default:
                        invalid_attr = true;
                        break;
                }
                if (invalid_attr)
                {
                    /* break from kfvFieldsValues for loop */
                    SWSS_LOG_ERROR("Invalid Attribute %s", attribute.c_str());
                    // Will not continue to set the rest of the attributes
                    break;
                }
                if (unsupported_attr){
                    SWSS_LOG_ERROR("Unsupported Attribute %s", attribute.c_str());
                    // Continue to set the rest of the attributes, even if current attribute is unsupported
                    continue;
                }

                sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
                if (status != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to set switch attribute %s to %s, rv:%d",
                            attribute.c_str(), value.c_str(), status);
                    retry = (handleSaiSetStatus(SAI_API_SWITCH, status) == task_need_retry);
                    break;
                }

                SWSS_LOG_NOTICE("Set switch attribute %s to %s", attribute.c_str(), value.c_str());
            }
            if (retry == true)
            {
                it++;
            }
            else
            {
                it = consumer.m_toSync.erase(it);
            }
        }
        else if (op == DEL_COMMAND)
        {
            /*
             * A DEL removes every field of the SWITCH_TABLE key. The VxLAN attributes are
             * set and removed at runtime, so return the ones this table set to their
             * defaults. The other attributes keep their values, as they have no
             * meaningful "unset" state (e.g. fdb_aging_time 0 disables aging).
             */
            if (restoreVxlanSwitchAttrs())
            {
                it = consumer.m_toSync.erase(it);
            }
            else
            {
                it++;
            }
        }
        else
        {
            SWSS_LOG_WARN("Unsupported operation");
            it = consumer.m_toSync.erase(it);
        }
    }
}

void SwitchOrch::saveVxlanSwitchAttrDefault(sai_switch_attr_t attr_id)
{
    SWSS_LOG_ENTER();

    if (m_vxlanSwitchAttrDefaults.find(attr_id) != m_vxlanSwitchAttrDefaults.end())
    {
        return;
    }

    sai_attribute_t attr;
    attr.id = attr_id;

    if (attr_id == SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT)
    {
        attr.value.u16 = VXLAN_DEFAULT_UDP_PORT;
    }
    else
    {
        // The default router MAC is vendor defined, so read it before it is first changed.
        sai_status_t status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            // Not every SAI implements GET for it; the switch MAC is the router MAC VxLAN uses by default.
            if (!gMacAddress)
            {
                SWSS_LOG_WARN("Failed to get default of switch attribute %d, rv:%d, and no switch MAC is known; "
                              "it will not be restored when SWITCH_TABLE is deleted", attr_id, status);
                return;
            }
            SWSS_LOG_NOTICE("Failed to get default of switch attribute %d, rv:%d; "
                            "the switch MAC %s will be restored when SWITCH_TABLE is deleted",
                            attr_id, status, gMacAddress.to_string().c_str());
            memcpy(attr.value.mac, gMacAddress.getMac(), sizeof(sai_mac_t));
        }
    }

    m_vxlanSwitchAttrDefaults[attr_id] = attr;
}

bool SwitchOrch::restoreVxlanSwitchAttrs()
{
    SWSS_LOG_ENTER();

    bool retry = false;

    for (auto it = m_vxlanSwitchAttrDefaults.begin(); it != m_vxlanSwitchAttrDefaults.end();)
    {
        sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &it->second);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to restore default of switch attribute %d, rv:%d", it->first, status);
            if (handleSaiSetStatus(SAI_API_SWITCH, status) == task_need_retry)
            {
                retry = true;
                it++;
                continue;
            }
        }
        else
        {
            SWSS_LOG_NOTICE("Restored default of switch attribute %d", it->first);
            if (it->first == SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC)
            {
                gVxlanMacAddress = MacAddress();
            }
        }
        it = m_vxlanSwitchAttrDefaults.erase(it);
    }

    if (m_vxlanSportUserModeEnabled)
    {
        // Removing the switch tunnel returns the VxLAN UDP source port to its default mode.
        sai_status_t status = sai_switch_api->remove_switch_tunnel(m_switchTunnelId);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to remove switch tunnel %" PRIx64 ", rv:%d", m_switchTunnelId, status);
            if (handleSaiRemoveStatus(SAI_API_SWITCH, status) == task_need_retry)
            {
                retry = true;
            }
        }
        else
        {
            SWSS_LOG_NOTICE("Removed switch tunnel %" PRIx64 ", VxLAN UDP source port mode restored",
                            m_switchTunnelId);
            m_switchTunnelId = SAI_NULL_OBJECT_ID;
            m_vxlanSportUserModeEnabled = false;
        }
    }

    return !retry;
}

bool SwitchOrch::setSwitchHashFieldListSai(const SwitchHash &hash, bool isEcmpHash) const
{
    const auto &oid = isEcmpHash ? m_switchHashDefaults.ecmpHash.oid : m_switchHashDefaults.lagHash.oid;
    const auto &hfSet = isEcmpHash ? hash.ecmp_hash.value : hash.lag_hash.value;

    std::vector<sai_int32_t> hfList;
    std::transform(
        hfSet.cbegin(), hfSet.cend(), std::back_inserter(hfList),
        [](sai_native_hash_field_t value) { return static_cast<sai_int32_t>(value); }
    );

    sai_attribute_t attr;

    attr.id = SAI_HASH_ATTR_NATIVE_HASH_FIELD_LIST;
    attr.value.s32list.list = hfList.data();
    attr.value.s32list.count = static_cast<sai_uint32_t>(hfList.size());

    auto status = sai_hash_api->set_hash_attribute(oid, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchHashAlgorithmSai(const SwitchHash &hash, bool isEcmpHash) const
{
    sai_attribute_t attr;

    attr.id = isEcmpHash ? SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_ALGORITHM : SAI_SWITCH_ATTR_LAG_DEFAULT_HASH_ALGORITHM;
    attr.value.s32 = static_cast<sai_int32_t>(isEcmpHash ? hash.ecmp_hash_algorithm.value : hash.lag_hash_algorithm.value);

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchHash(const SwitchHash &hash)
{
    SWSS_LOG_ENTER();

    auto hObj = swHlpr.getSwHash();
    auto cfgUpd = false;

    if (hash.ecmp_hash.is_set)
    {
        if (hObj.ecmp_hash.value != hash.ecmp_hash.value)
        {
            if (swCap.isSwitchEcmpHashSupported())
            {
                if (!swCap.validateSwitchHashFieldCap(hash.ecmp_hash.value))
                {
                    SWSS_LOG_ERROR("Failed to validate switch ECMP hash: capability is not supported");
                    return false;
                }

                if (!setSwitchHashFieldListSai(hash, true))
                {
                    SWSS_LOG_ERROR("Failed to set switch ECMP hash in SAI");
                    return false;
                }

                cfgUpd = true;
            }
            else
            {
                SWSS_LOG_WARN("Switch ECMP hash configuration is not supported: skipping ...");
            }
        }
    }
    else
    {
        if (hObj.ecmp_hash.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch ECMP hash configuration: operation is not supported");
            return false;
        }
    }

    if (hash.lag_hash.is_set)
    {
        if (hObj.lag_hash.value != hash.lag_hash.value)
        {
            if (swCap.isSwitchLagHashSupported())
            {
                if (!swCap.validateSwitchHashFieldCap(hash.lag_hash.value))
                {
                    SWSS_LOG_ERROR("Failed to validate switch LAG hash: capability is not supported");
                    return false;
                }

                if (!setSwitchHashFieldListSai(hash, false))
                {
                    SWSS_LOG_ERROR("Failed to set switch LAG hash in SAI");
                    return false;
                }

                cfgUpd = true;
            }
            else
            {
                SWSS_LOG_WARN("Switch LAG hash configuration is not supported: skipping ...");
            }
        }
    }
    else
    {
        if (hObj.lag_hash.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch LAG hash configuration: operation is not supported");
            return false;
        }
    }

    if (hash.ecmp_hash_algorithm.is_set)
    {
        if (!hObj.ecmp_hash_algorithm.is_set || (hObj.ecmp_hash_algorithm.value != hash.ecmp_hash_algorithm.value))
        {
            if (swCap.isSwitchEcmpHashAlgorithmSupported())
            {
                if (!swCap.validateSwitchEcmpHashAlgorithmCap(hash.ecmp_hash_algorithm.value))
                {
                    SWSS_LOG_ERROR("Failed to validate switch ECMP hash algorithm: capability is not supported");
                    return false;
                }

                if (!setSwitchHashAlgorithmSai(hash, true))
                {
                    SWSS_LOG_ERROR("Failed to set switch ECMP hash algorithm in SAI");
                    return false;
                }

                cfgUpd = true;
            }
            else
            {
                SWSS_LOG_WARN("Switch ECMP hash algorithm configuration is not supported: skipping ...");
            }
        }
    }
    else
    {
        if (hObj.ecmp_hash_algorithm.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch ECMP hash algorithm configuration: operation is not supported");
            return false;
        }
    }

    if (hash.lag_hash_algorithm.is_set)
    {
        if (!hObj.lag_hash_algorithm.is_set || (hObj.lag_hash_algorithm.value != hash.lag_hash_algorithm.value))
        {
            if (swCap.isSwitchLagHashAlgorithmSupported())
            {
                if (!swCap.validateSwitchLagHashAlgorithmCap(hash.lag_hash_algorithm.value))
                {
                    SWSS_LOG_ERROR("Failed to validate switch LAG hash algorithm: capability is not supported");
                    return false;
                }

                if (!setSwitchHashAlgorithmSai(hash, false))
                {
                    SWSS_LOG_ERROR("Failed to set switch LAG hash algorithm in SAI");
                    return false;
                }

                cfgUpd = true;
            }
            else
            {
                SWSS_LOG_WARN("Switch LAG hash algorithm configuration is not supported: skipping ...");
            }
        }
    }
    else
    {
        if (hObj.lag_hash_algorithm.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch LAG hash algorithm configuration: operation is not supported");
            return false;
        }
    }

    // Don't update internal cache when config remains unchanged
    if (!cfgUpd)
    {
        SWSS_LOG_NOTICE("Switch hash in SAI is up-to-date");
        return true;
    }

    swHlpr.setSwHash(hash);

    SWSS_LOG_NOTICE("Set switch hash in SAI");

    return true;
}

bool SwitchOrch::applySwitchPacketTypeHashConfiguration(const SwitchHash &hash)
{
    SWSS_LOG_ENTER();

    auto currentConfig = swHlpr.getSwHash();
    bool configurationChanged = false;

    // We treat the CONFIG_DB row as authoritative for packet-type hash.
    // Process ECMP/LAG packet-type hashes whenever either the new config
    // (hash.*_pkt_type) or the current cached config has entries. This
    // allows us to detect implicit deletions when a packet-type attribute
    // disappears from CONFIG_DB.

    bool hasEcmpPktTypeCfg = !hash.ecmp_hash_pkt_type.empty() ||
                              !currentConfig.ecmp_hash_pkt_type.empty();

    bool hasLagPktTypeCfg  = !hash.lag_hash_pkt_type.empty() ||
                              !currentConfig.lag_hash_pkt_type.empty();

    if (hasEcmpPktTypeCfg)
    {
        if (!swCap.isSwitchEcmpPktTypeHashSupported())
        {
            SWSS_LOG_WARN("Switch ECMP packet-type hash configuration is not supported: skipping...");
        }
        else
        {
            if (!processPacketTypeHash(hash, currentConfig, true, configurationChanged))
            {
                SWSS_LOG_ERROR("Failed to process ECMP packet-type hash configuration");
                return false;
            }
        }
    }

    if (hasLagPktTypeCfg)
    {
        if (!swCap.isSwitchLagPktTypeHashSupported())
        {
            SWSS_LOG_WARN("Switch LAG packet-type hash configuration is not supported: skipping...");
        }
        else
        {
            if (!processPacketTypeHash(hash, currentConfig, false, configurationChanged))
            {
                SWSS_LOG_ERROR("Failed to process LAG packet-type hash configuration");
                return false;
            }
        }
    }

    if (!configurationChanged)
    {
        SWSS_LOG_NOTICE("Switch packet-type hash configuration unchanged in SAI");
        return true;
    }

    // Update internal cache for packet-type hashes only
    swHlpr.setSwHashPacketType(hash);

    SWSS_LOG_NOTICE("Applied switch packet-type hash configuration successfully");
    return true;
}

bool SwitchOrch::processPacketTypeHash(const SwitchHash &hash,
                                       const SwitchHash &currentConfig,
                                       bool isEcmp,
                                       bool &configChanged)
{
    SWSS_LOG_ENTER();

    const auto &hashMap = isEcmp ? hash.ecmp_hash_pkt_type : hash.lag_hash_pkt_type;
    const auto &currentMap = isEcmp ? currentConfig.ecmp_hash_pkt_type : currentConfig.lag_hash_pkt_type;
    auto &oidMap = isEcmp ? m_switchHashEcmp : m_switchHashLag;
    const char *hashType = isEcmp ? "ECMP" : "LAG";

    // First, handle explicit operations (set/delete-all) for packet-types
    // that appear in the new configuration map.
    for (const auto &hashEntry : hashMap)
    {
        const auto &pktType = hashEntry.first;
        const auto &hashField = hashEntry.second;
        std::string pktTypeStr = hashPktTypeToString(pktType);

        // Validate packet type capability
        bool pktTypeSupported = isEcmp ?
            swCap.validateSwitchEcmpPktTypeHashCap(pktType) :
            swCap.validateSwitchLagPktTypeHashCap(pktType);

        if (!pktTypeSupported)
        {
            SWSS_LOG_WARN("%s hash for packet type %s is not supported: skipping...",
                         hashType, pktTypeStr.c_str());
            continue;  // Skip unsupported packet types
        }

        if (hashField.isDeleteAll())
        {
            SWSS_LOG_NOTICE("Removing %s hash configuration for %s packet-type",
                           hashType, pktTypeStr.c_str());

            auto oidIt = oidMap.find(pktType);
            if (oidIt != oidMap.end() && oidIt->second != SAI_NULL_OBJECT_ID)
            {
                // Step 1: Unbind hash from switch FIRST
                if (!setPacketTypeHashOnSwitch(oidIt->second, isEcmp, pktType, false))
                {
                    SWSS_LOG_ERROR("Failed to unbind %s hash from switch for %s packet-type",
                                  hashType, pktTypeStr.c_str());
                    return false;
                }

                // Step 2: Remove hash object
                if (!removePacketTypeHashOid(oidIt->second, hashType, pktTypeStr))
                {
                    SWSS_LOG_ERROR("Failed to remove %s hash OID for %s packet-type",
                                  hashType, pktTypeStr.c_str());
                    return false;
                }

                oidMap.erase(oidIt);
                SWSS_LOG_NOTICE("Successfully removed %s hash for %s packet-type",
                               hashType, pktTypeStr.c_str());
            }
            else
            {
                SWSS_LOG_INFO("%s hash OID for %s packet-type does not exist, nothing to remove",
                             hashType, pktTypeStr.c_str());
            }
            configChanged = true;
        }
        else if (hashField.isSet())
        {
            // Validate hash fields before applying
            if (!swCap.validateSwitchHashFieldCap(hashField.value))
            {
                SWSS_LOG_ERROR("Hash fields not supported for %s %s packet-type",
                              hashType, pktTypeStr.c_str());
                return false;
            }

            auto currentIt = currentMap.find(pktType);
            bool isNewHash = (oidMap.find(pktType) == oidMap.end() || oidMap[pktType] == SAI_NULL_OBJECT_ID);
            bool needsUpdate = (currentIt == currentMap.end() ||
                               !currentIt->second.isSet() ||
                               currentIt->second.value != hashField.value);

            if (needsUpdate)
            {
                SWSS_LOG_NOTICE("Configuring %s hash for %s packet-type with %zu fields",
                               hashType, pktTypeStr.c_str(), hashField.value.size());

                // Step 1: Create or update hash object
                if (!setPacketTypeHashOid(oidMap[pktType], hashField.value, isEcmp, pktTypeStr))
                {
                    SWSS_LOG_ERROR("Failed to configure %s hash for %s packet-type",
                                  hashType, pktTypeStr.c_str());
                    return false;
                }

                // Step 2: Bind to switch (only for new hash, not for updates)
                if (isNewHash)
                {
                    if (!setPacketTypeHashOnSwitch(oidMap[pktType], isEcmp, pktType, true))
                    {
                        SWSS_LOG_ERROR("Failed to bind %s hash to switch for %s packet-type",
                                      hashType, pktTypeStr.c_str());

                        // Cleanup: remove the hash object we just created
                        removePacketTypeHashOid(oidMap[pktType], hashType, pktTypeStr);
                        oidMap.erase(pktType);
                        return false;
                    }
                }

                configChanged = true;
                SWSS_LOG_NOTICE("Successfully configured %s hash for %s packet-type",
                               hashType, pktTypeStr.c_str());
            }
            else
            {
                SWSS_LOG_INFO("%s hash for %s packet-type is already up-to-date",
                             hashType, pktTypeStr.c_str());
            }
        }
        else if (hashField.isNotSet())
        {
            // This packet-type was not in the configuration update, skip it
            SWSS_LOG_DEBUG("%s hash for %s packet-type is not set in this update",
                          hashType, pktTypeStr.c_str());
        }
    }

    // Next, handle implicit deletions: packet-types that were present in the
    // cached configuration but are absent from the new configuration map.
    // This covers the case where the CLI/plugin removes the corresponding
    // field from CONFIG_DB (e.g. "lag_hash_ipnip"), and we must unbind and
    // delete the associated SAI hash object.

    for (const auto &curEntry : currentMap)
    {
        const auto &pktType = curEntry.first;
        const auto &curField = curEntry.second;

        // If this packet-type was explicitly handled above (present in
        // hashMap), skip it here.
        if (hashMap.find(pktType) != hashMap.end())
        {
            continue;
        }

        // Only consider deletion if it was actually configured before.
        if (!curField.isSet())
        {
            continue;
        }

        std::string pktTypeStr = hashPktTypeToString(pktType);

        bool pktTypeSupported = isEcmp ?
            swCap.validateSwitchEcmpPktTypeHashCap(pktType) :
            swCap.validateSwitchLagPktTypeHashCap(pktType);

        if (!pktTypeSupported)
        {
            SWSS_LOG_WARN("%s hash for packet type %s is not supported (current config), skipping implicit delete",
                          hashType, pktTypeStr.c_str());
            continue;
        }

        auto oidIt = oidMap.find(pktType);
        if (oidIt == oidMap.end() || oidIt->second == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_INFO("%s hash OID for %s packet-type does not exist, nothing to implicitly remove",
                          hashType, pktTypeStr.c_str());
            continue;
        }

        SWSS_LOG_NOTICE("Implicitly removing %s hash configuration for %s packet-type (absent from new CONFIG_DB row)",
                        hashType, pktTypeStr.c_str());

        if (!setPacketTypeHashOnSwitch(oidIt->second, isEcmp, pktType, false))
        {
            SWSS_LOG_ERROR("Failed to unbind %s hash from switch for %s packet-type during implicit delete",
                           hashType, pktTypeStr.c_str());
            return false;
        }

        if (!removePacketTypeHashOid(oidIt->second, hashType, pktTypeStr))
        {
            SWSS_LOG_ERROR("Failed to remove %s hash OID for %s packet-type during implicit delete",
                           hashType, pktTypeStr.c_str());
            return false;
        }

        oidMap.erase(oidIt);
        configChanged = true;
    }

    return true;
}

bool SwitchOrch::setPacketTypeHashOnSwitch(sai_object_id_t hashOid,
                                           bool isEcmp,
                                           HashPktType pktType,
                                           bool bind)
{
    SWSS_LOG_ENTER();

    const char *op = bind ? "bind" : "unbind";
    const char *opPast = bind ? "Bound" : "Unbound";
    const char *prep = bind ? "to" : "from";

    sai_attribute_t attr;
    attr.id = getSwitchAttrForPacketType(pktType, isEcmp);
    attr.value.oid = bind ? hashOid : SAI_NULL_OBJECT_ID;

    if (attr.id == SAI_SWITCH_ATTR_CUSTOM_RANGE_START)
    {
        SWSS_LOG_ERROR("Unsupported packet type for %sing %s switch", op, prep);
        return false;
    }

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to %s %s hash OID %" PRIx64 " for %s %s switch: SAI error %d",
                      op, isEcmp ? "ECMP" : "LAG", hashOid,
                      hashPktTypeToString(pktType).c_str(), prep, status);

        task_process_status handleStatus = handleSaiSetStatus(SAI_API_SWITCH, status);
        if (handleStatus != task_success)
        {
            SWSS_LOG_ERROR("SAI set status indicates: %d", handleStatus);
        }

        return false;
    }

    SWSS_LOG_NOTICE("%s %s hash OID %" PRIx64 " for %s %s switch",
                   opPast, isEcmp ? "ECMP" : "LAG", hashOid,
                   hashPktTypeToString(pktType).c_str(), prep);
    return true;
}

sai_switch_attr_t SwitchOrch::getSwitchAttrForPacketType(HashPktType pktType, bool isEcmp)
{
    // Map packet type to SAI switch attribute for binding
    static const std::map<std::pair<HashPktType, bool>, sai_switch_attr_t> attrMap = {
        // ECMP attributes
        {{HashPktType::IPV4, true}, SAI_SWITCH_ATTR_ECMP_HASH_IPV4},
        {{HashPktType::IPV6, true}, SAI_SWITCH_ATTR_ECMP_HASH_IPV6},
        {{HashPktType::IPNIP, true}, SAI_SWITCH_ATTR_ECMP_HASH_IPV4_IN_IPV4},
        {{HashPktType::IPV4_RDMA, true}, SAI_SWITCH_ATTR_ECMP_HASH_IPV4_RDMA},
        {{HashPktType::IPV6_RDMA, true}, SAI_SWITCH_ATTR_ECMP_HASH_IPV6_RDMA},

        // LAG attributes
        {{HashPktType::IPV4, false}, SAI_SWITCH_ATTR_LAG_HASH_IPV4},
        {{HashPktType::IPV6, false}, SAI_SWITCH_ATTR_LAG_HASH_IPV6},
        {{HashPktType::IPNIP, false}, SAI_SWITCH_ATTR_LAG_HASH_IPV4_IN_IPV4},
        {{HashPktType::IPV4_RDMA, false}, SAI_SWITCH_ATTR_LAG_HASH_IPV4_RDMA},
        {{HashPktType::IPV6_RDMA, false}, SAI_SWITCH_ATTR_LAG_HASH_IPV6_RDMA},
    };

    auto it = attrMap.find({pktType, isEcmp});
    if (it != attrMap.end())
    {
        return it->second;
    }

    SWSS_LOG_ERROR("No SAI switch attribute mapping for packet type %s %s",
                  isEcmp ? "ECMP" : "LAG", hashPktTypeToString(pktType).c_str());
    return SAI_SWITCH_ATTR_CUSTOM_RANGE_START; // Invalid attribute as error indicator
}

bool SwitchOrch::removePacketTypeHashOid(sai_object_id_t oid,
                                         const std::string &hashType,
                                         const std::string &pktType)
{
    SWSS_LOG_ENTER();

    if (oid == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_INFO("%s hash OID for %s already null, nothing to remove",
                     hashType.c_str(), pktType.c_str());
        return true;
    }

    auto status = sai_hash_api->remove_hash(oid);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to remove %s hash OID %" PRIx64 " for %s: SAI error %d",
                      hashType.c_str(), oid, pktType.c_str(), status);

        task_process_status handleStatus = handleSaiRemoveStatus(SAI_API_HASH, status);
        if (handleStatus != task_success)
        {
            SWSS_LOG_ERROR("SAI remove status indicates: %d", handleStatus);
        }

        return false;
    }

    SWSS_LOG_NOTICE("Successfully removed %s hash OID %" PRIx64 " for %s",
                   hashType.c_str(), oid, pktType.c_str());
    return true;
}

bool SwitchOrch::setPacketTypeHashOid(sai_object_id_t &oid,
                                      const std::set<sai_native_hash_field_t> &fields,
                                      bool isEcmp,
                                      const std::string &pktType)
{
    SWSS_LOG_ENTER();

    if (fields.empty())
    {
        SWSS_LOG_ERROR("Cannot set packet-type hash with empty field list for %s %s",
                      isEcmp ? "ECMP" : "LAG", pktType.c_str());
        return false;
    }

    // Convert set to vector for SAI
    std::vector<sai_int32_t> fieldList;
    fieldList.reserve(fields.size());
    std::transform(fields.cbegin(), fields.cend(), std::back_inserter(fieldList),
                   [](sai_native_hash_field_t f) { return static_cast<sai_int32_t>(f); });

    sai_attribute_t attr;
    attr.id = SAI_HASH_ATTR_NATIVE_HASH_FIELD_LIST;
    attr.value.s32list.list = fieldList.data();
    attr.value.s32list.count = static_cast<uint32_t>(fieldList.size());

    sai_status_t status;
    const char *hashType = isEcmp ? "ECMP" : "LAG";

    if (oid == SAI_NULL_OBJECT_ID)
    {
        // Create new hash object
        std::vector<sai_attribute_t> attrs = {attr};

        SWSS_LOG_INFO("Creating new %s hash object for %s packet-type with %zu fields",
                     hashType, pktType.c_str(), fields.size());

        status = sai_hash_api->create_hash(&oid, gSwitchId,
                                          static_cast<uint32_t>(attrs.size()),
                                          attrs.data());
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to create %s hash for %s packet-type: SAI error %d",
                          hashType, pktType.c_str(), status);

            task_process_status handleStatus = handleSaiCreateStatus(SAI_API_HASH, status);
            if (handleStatus != task_success)
            {
                SWSS_LOG_ERROR("SAI create status indicates: %d", handleStatus);
            }

            return false;
        }

        SWSS_LOG_NOTICE("Created %s hash OID %" PRIx64 " for %s packet-type with %zu fields",
                       hashType, oid, pktType.c_str(), fields.size());
    }
    else
    {
        // Update existing hash object (no need to rebind to switch)
        SWSS_LOG_INFO("Updating existing %s hash OID %" PRIx64 " for %s packet-type with %zu fields",
                     hashType, oid, pktType.c_str(), fields.size());

        status = sai_hash_api->set_hash_attribute(oid, &attr);
        if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
        {
            // Fields are already programmed identically in hardware; treat as success.
            SWSS_LOG_NOTICE("%s hash OID %" PRIx64 " for %s packet-type already has the same field list; no update needed",
                            hashType, oid, pktType.c_str());
            return true;
        }

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to update %s hash OID %" PRIx64 " for %s packet-type: SAI error %d",
                          hashType, oid, pktType.c_str(), status);

            task_process_status handleStatus = handleSaiSetStatus(SAI_API_HASH, status);
            if (handleStatus != task_success)
            {
                SWSS_LOG_ERROR("SAI set status indicates: %d", handleStatus);
            }

            return false;
        }

        SWSS_LOG_NOTICE("Updated %s hash OID %" PRIx64 " for %s packet-type with %zu fields",
                       hashType, oid, pktType.c_str(), fields.size());
    }

    return true;
}

void SwitchOrch::doCfgSwitchHashTableTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto &map = consumer.m_toSync;
    auto it = map.begin();

    while (it != map.end())
    {
        auto keyOpFieldsValues = it->second;
        auto key = kfvKey(keyOpFieldsValues);
        auto op = kfvOp(keyOpFieldsValues);

        SWSS_LOG_INFO("KEY: %s, OP: %s", key.c_str(), op.c_str());

        if (key.empty())
        {
            SWSS_LOG_ERROR("Failed to parse switch hash key: empty string");
            it = map.erase(it);
            continue;
        }

        SwitchHash hash;

        if (op == SET_COMMAND)
        {
            for (const auto &cit : kfvFieldsValues(keyOpFieldsValues))
            {
                auto fieldName = fvField(cit);
                auto fieldValue = fvValue(cit);

                SWSS_LOG_INFO("FIELD: %s, VALUE: %s", fieldName.c_str(), fieldValue.c_str());

                hash.fieldValueMap[fieldName] = fieldValue;
            }

            if (!swHlpr.parseSwHash(hash))
            {
                SWSS_LOG_ERROR("Configuration parsing failed for switch hash");
                it = map.erase(it);
                continue;
            }

            // Determine what types of hash configuration are present
            bool hasGlobalHash = hash.ecmp_hash.is_set ||
                                hash.lag_hash.is_set ||
                                hash.ecmp_hash_algorithm.is_set ||
                                hash.lag_hash_algorithm.is_set;

            // Apply global hash configuration only if present
            if (hasGlobalHash)
            {
                if (!setSwitchHash(hash))
                {
                    SWSS_LOG_ERROR("Failed to apply global switch hash configuration");
                    it = map.erase(it);
                    continue;
                }
            }

            // Apply packet-type hash configuration based on the new CONFIG_DB
            // row and the cached state. This will handle explicit updates as
            // well as implicit deletions when packet-type fields disappear
            // from the row.
            if (!applySwitchPacketTypeHashConfiguration(hash))
            {
                SWSS_LOG_ERROR("Failed to apply packet-type switch hash configuration");
                it = map.erase(it);
                continue;
            }
        }
        else if (op == DEL_COMMAND)
        {
            SWSS_LOG_ERROR("Failed to remove switch hash: operation is not supported: ASIC and CONFIG DB are diverged");
        }
        else
        {
            SWSS_LOG_ERROR("Unknown operation(%s)", op.c_str());
        }

        it = map.erase(it);
    }
}

bool SwitchOrch::setSwitchTrimmingSizeSai(const SwitchTrimming &trim) const
{
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_PACKET_TRIM_SIZE;
    attr.value.u32 = trim.size.value;

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchTrimmingDscpModeSai(const SwitchTrimming &trim) const
{
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_RESOLUTION_MODE;
    attr.value.s32 = trim.dscp.mode.value;

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchTrimmingDscpSai(const SwitchTrimming &trim) const
{
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_VALUE;
    attr.value.u8 = trim.dscp.value;

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchTrimmingTcSai(const SwitchTrimming &trim) const
{
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_PACKET_TRIM_TC_VALUE;
    attr.value.u8 = trim.tc.value;

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchTrimmingQueueModeSai(const SwitchTrimming &trim) const
{
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_RESOLUTION_MODE;
    attr.value.s32 = trim.queue.mode.value;

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchTrimmingQueueIndexSai(const SwitchTrimming &trim) const
{
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_INDEX;
    attr.value.u8 = trim.queue.index.value;

    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    return status == SAI_STATUS_SUCCESS;
}

bool SwitchOrch::setSwitchTrimming(const SwitchTrimming &trim)
{
    SWSS_LOG_ENTER();

    auto tObj = trimHlpr.getConfig();

    auto dscpBak = false;
    auto tcBak = false;
    auto queueBak = false;

    auto tcUpdate = false;
    auto tcSync = false;

    auto cfgUpd = false;

    if (!trimCap.isSwitchTrimmingSupported())
    {
        SWSS_LOG_WARN("Switch trimming configuration is not supported: skipping ...");
        return true;
    }

    if (trim.size.is_set)
    {
        if (!tObj.size.is_set || (tObj.size.value != trim.size.value))
        {
            if (!setSwitchTrimmingSizeSai(trim))
            {
                SWSS_LOG_ERROR("Failed to set switch trimming size in SAI");
                return false;
            }

            cfgUpd = true;
        }
    }
    else
    {
        if (tObj.size.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch trimming size configuration: operation is not supported");
            return false;
        }
    }

    if (trim.dscp.mode.is_set)
    {
        if (!tObj.dscp.mode.is_set || (tObj.dscp.mode.value != trim.dscp.mode.value))
        {
            if (!trimCap.validateTrimDscpModeCap(trim.dscp.mode.value))
            {
                SWSS_LOG_ERROR("Failed to validate switch trimming DSCP mode: capability is not supported");
                return false;
            }

            if (!setSwitchTrimmingDscpModeSai(trim))
            {
                SWSS_LOG_ERROR("Failed to set switch trimming DSCP mode in SAI");
                return false;
            }

            if (trimHlpr.isSymDscpMode(tObj))
            {
                dscpBak = true;
            }

            if (!trimHlpr.isSymDscpMode(trim))
            {
                if (!tObj.tc.cache.is_set)
                {
                    tcUpdate = true;
                }
                else
                {
                    tObj.tc.value = tObj.tc.cache.value;
                }
            }

            cfgUpd = true;
        }
    }
    else
    {
        if (tObj.dscp.mode.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch trimming DSCP configuration: operation is not supported");
            return false;
        }
    }

    if (trim.dscp.is_set)
    {
        if (!tObj.dscp.is_set || (tObj.dscp.value != trim.dscp.value))
        {
            if (!setSwitchTrimmingDscpSai(trim))
            {
                SWSS_LOG_ERROR("Failed to set switch trimming DSCP value in SAI");
                return false;
            }

            cfgUpd = true;
        }
    }

    if (trim.tc.is_set)
    {
        if (!tObj.tc.is_set || (tObj.tc.value != trim.tc.value) || tcUpdate)
        {
            if (!trimHlpr.isSymDscpMode(trim))
            {
                if (!trimCap.validateTrimTcCap(trim.tc.value))
                {
                    SWSS_LOG_ERROR("Failed to validate switch trimming TC value: capability is not supported");
                    return false;
                }

                if (!setSwitchTrimmingTcSai(trim))
                {
                    SWSS_LOG_ERROR("Failed to set switch trimming TC value in SAI");
                    return false;
                }

                tcSync = true;
            }
            else
            {
                SWSS_LOG_WARN("Skip setting switch trimming TC value for symmetric DSCP mode");
            }

            cfgUpd = true;
        }

        // Cache synchronization and backup are mutually exclusive
        if (!tcSync)
        {
            tcBak = true;
        }
    }
    else
    {
        if (tObj.tc.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch trimming TC configuration: operation is not supported");
            return false;
        }
    }

    if (trim.queue.mode.is_set)
    {
        if (!tObj.queue.mode.is_set || (tObj.queue.mode.value != trim.queue.mode.value))
        {
            if (!trimCap.validateTrimQueueModeCap(trim.queue.mode.value))
            {
                SWSS_LOG_ERROR("Failed to validate switch trimming queue mode: capability is not supported");
                return false;
            }

            if (!setSwitchTrimmingQueueModeSai(trim))
            {
                SWSS_LOG_ERROR("Failed to set switch trimming queue mode in SAI");
                return false;
            }

            if (trimHlpr.isStaticQueueMode(tObj))
            {
                queueBak = true;
            }

            cfgUpd = true;
        }
    }
    else
    {
        if (tObj.queue.mode.is_set)
        {
            SWSS_LOG_ERROR("Failed to remove switch trimming queue configuration: operation is not supported");
            return false;
        }
    }

    if (trim.queue.index.is_set)
    {
        if (!tObj.queue.index.is_set || (tObj.queue.index.value != trim.queue.index.value))
        {
            if (!trimCap.validateQueueIndexCap(trim.queue.index.value))
            {
                SWSS_LOG_ERROR("Failed to validate switch trimming queue index: capability is not supported");
                return false;
            }

            if (!setSwitchTrimmingQueueIndexSai(trim))
            {
                SWSS_LOG_ERROR("Failed to set switch trimming queue index in SAI");
                return false;
            }

            cfgUpd = true;
        }
    }

    // Don't update internal cache when config remains unchanged
    if (!cfgUpd)
    {
        SWSS_LOG_NOTICE("Switch trimming in SAI is up-to-date");
        return true;
    }

    if (dscpBak || tcBak || queueBak || tcSync) // Custom configuration update
    {
        auto cfg = trim;

        if (dscpBak) // Override dscp configuration during transition from symmetric -> asymmetric
        {
            cfg.dscp = tObj.dscp;
            cfg.dscp.mode = trim.dscp.mode;
        }

        if (tcBak) // Override tc configuration to pass synchronization cache
        {
            cfg.tc.cache = tObj.tc.cache;
        }

        if (queueBak) // override queue configuration during transition from static -> dynamic
        {
            cfg.queue.index = tObj.queue.index;
        }

        if (tcSync) // Update tc synchronization cache
        {
            cfg.tc.cache.value = trim.tc.value;
            cfg.tc.cache.is_set = true;
        }

        trimHlpr.setConfig(cfg);
    }
    else // Regular configuration update
    {
        trimHlpr.setConfig(trim);
    }

    SWSS_LOG_NOTICE("Set switch trimming in SAI");

    return true;
}

void SwitchOrch::doCfgSwitchTrimmingTableTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto &map = consumer.m_toSync;
    auto it = map.begin();

    while (it != map.end())
    {
        auto keyOpFieldsValues = it->second;
        auto key = kfvKey(keyOpFieldsValues);
        auto op = kfvOp(keyOpFieldsValues);

        SWSS_LOG_INFO("KEY: %s, OP: %s", key.c_str(), op.c_str());

        if (key.empty())
        {
            SWSS_LOG_ERROR("Failed to parse switch trimming key: empty string");
            it = map.erase(it);
            continue;
        }

        SwitchTrimming trim;

        if (op == SET_COMMAND)
        {
            for (const auto &cit : kfvFieldsValues(keyOpFieldsValues))
            {
                auto fieldName = fvField(cit);
                auto fieldValue = fvValue(cit);

                SWSS_LOG_INFO("FIELD: %s, VALUE: %s", fieldName.c_str(), fieldValue.c_str());

                trim.fieldValueMap[fieldName] = fieldValue;
            }

            if (trimHlpr.parseTrimConfig(trim))
            {
                if (!setSwitchTrimming(trim))
                {
                    SWSS_LOG_ERROR("Failed to set switch trimming: ASIC and CONFIG DB are diverged");
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            SWSS_LOG_ERROR("Failed to remove switch trimming: operation is not supported: ASIC and CONFIG DB are diverged");
        }
        else
        {
            SWSS_LOG_ERROR("Unknown operation(%s)", op.c_str());
        }

        it = map.erase(it);
    }
}

void SwitchOrch::registerAsicSdkHealthEventCategories(sai_switch_attr_t saiSeverity, const string &severityString, const string &suppressed_category_list, bool isInitializing)
{
    sai_status_t status;
    set<sai_switch_asic_sdk_health_category_t> interested_categories_set = switch_asic_sdk_health_event_category_universal_set;

    SWSS_LOG_INFO("Register ASIC/SDK health event for severity %s(%d) with categories [%s] suppressed", severityString.c_str(), saiSeverity, suppressed_category_list.c_str());

    if (!suppressed_category_list.empty())
    {
        auto &&categories = tokenize(suppressed_category_list, ',');
        for (auto category : categories)
        {
            try
            {
                interested_categories_set.erase(switch_asic_sdk_health_event_category_map.at(category));
            }
            catch (std::out_of_range &e)
            {
                SWSS_LOG_ERROR("Unknown ASIC/SDK health category %s to suppress", category.c_str());
                continue;
            }
        }
    }

    if (isInitializing && interested_categories_set.empty())
    {
        SWSS_LOG_INFO("All categories are suppressed for severity %s", severityString.c_str());
        return;
    }

    vector<int32_t> sai_categories(interested_categories_set.begin(), interested_categories_set.end());
    sai_attribute_t attr;

    attr.id = saiSeverity;
    attr.value.s32list.count = (uint32_t)sai_categories.size();
    attr.value.s32list.list = sai_categories.data();
    status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to register ASIC/SDK health event categories for severity %s, status: %s", severityString.c_str(), sai_serialize_status(status).c_str());
    }
}

void SwitchOrch::doCfgSuppressAsicSdkHealthEventTableTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto &map = consumer.m_toSync;
    auto it = map.begin();

    while (it != map.end())
    {
        auto keyOpFieldsValues = it->second;
        auto key = kfvKey(keyOpFieldsValues);
        auto op = kfvOp(keyOpFieldsValues);

        SWSS_LOG_INFO("KEY: %s, OP: %s", key.c_str(), op.c_str());

        if (key.empty())
        {
            SWSS_LOG_ERROR("Failed to parse switch hash key: empty string");
            it = map.erase(it);
            continue;
        }

        sai_switch_attr_t saiSeverity;
        try
        {
            saiSeverity = switch_asic_sdk_health_event_severity_to_switch_attribute_map.at(key);
        }
        catch (std::out_of_range &e)
        {
            SWSS_LOG_ERROR("Unknown severity %s in SUPPRESS_ASIC_SDK_HEALTH_EVENT table", key.c_str());
            it = map.erase(it);
            continue;
        }

        if (op == SET_COMMAND)
        {
            bool categoriesConfigured = false;
            bool continueMainLoop = false;
            for (const auto &cit : kfvFieldsValues(keyOpFieldsValues))
            {
                auto fieldName = fvField(cit);
                auto fieldValue = fvValue(cit);

                SWSS_LOG_INFO("FIELD: %s, VALUE: %s", fieldName.c_str(), fieldValue.c_str());

                if (m_supportedAsicSdkHealthEventAttributes.find(saiSeverity) == m_supportedAsicSdkHealthEventAttributes.end())
                {
                    SWSS_LOG_NOTICE("Unsupport to register categories on severity %d", saiSeverity);
                    it = map.erase(it);
                    continueMainLoop = true;
                    break;
                }

                if (fieldName == "categories")
                {
                    registerAsicSdkHealthEventCategories(saiSeverity, key, fieldValue);
                    categoriesConfigured = true;
                }
            }

            if (continueMainLoop)
            {
                continue;
            }

            if (!categoriesConfigured)
            {
                registerAsicSdkHealthEventCategories(saiSeverity, key);
            }
        }
        else if (op == DEL_COMMAND)
        {
            registerAsicSdkHealthEventCategories(saiSeverity, key);
        }
        else
        {
            SWSS_LOG_ERROR("Unknown operation(%s)", op.c_str());
        }

        it = map.erase(it);
    }
}

void SwitchOrch::doTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    const auto &tableName = consumer.getTableName();

    if (tableName == APP_SWITCH_TABLE_NAME)
    {
        doAppSwitchTableTask(consumer);
    }
    else if (tableName == CFG_ASIC_SENSORS_TABLE_NAME)
    {
        doCfgSensorsTableTask(consumer);
    }
    else if (tableName == CFG_SWITCH_HASH_TABLE_NAME)
    {
        doCfgSwitchHashTableTask(consumer);
    }
    else if (tableName == CFG_SWITCH_TRIMMING_TABLE_NAME)
    {
        doCfgSwitchTrimmingTableTask(consumer);
    }
    else if (tableName == CFG_SWITCH_FAST_LINKUP_TABLE_NAME)
    {
        doCfgSwitchFastLinkupTableTask(consumer);
    }
    else if (tableName == CFG_SUPPRESS_ASIC_SDK_HEALTH_EVENT_NAME)
    {
        doCfgSuppressAsicSdkHealthEventTableTask(consumer);
    }
    else
    {
        SWSS_LOG_ERROR("Unknown table : %s", tableName.c_str());
    }
}

void SwitchOrch::doTask(NotificationConsumer& consumer)
{
    SWSS_LOG_ENTER();

    std::string op;
    std::string data;
    std::vector<swss::FieldValueTuple> values;

    consumer.pop(op, data, values);

    if (&consumer != m_restartCheckNotificationConsumer)
    {
        return;
    }

    m_warmRestartCheck.checkRestartReadyState = false;
    m_warmRestartCheck.noFreeze = false;
    m_warmRestartCheck.skipPendingTaskCheck = false;

    SWSS_LOG_NOTICE("RESTARTCHECK notification for %s ", op.c_str());
    if (op == "orchagent")
    {
        string s  =  op;

        m_warmRestartCheck.checkRestartReadyState = true;
        for (auto &i : values)
        {
            s += "|" + fvField(i) + ":" + fvValue(i);

            if (fvField(i) == "NoFreeze" && fvValue(i) == "true")
            {
                m_warmRestartCheck.noFreeze = true;
            }
            if (fvField(i) == "SkipPendingTaskCheck" && fvValue(i) == "true")
            {
                m_warmRestartCheck.skipPendingTaskCheck = true;
            }
        }
        SWSS_LOG_NOTICE("%s", s.c_str());
    }
}

void SwitchOrch::restartCheckReply(const string &op, const string &data, std::vector<FieldValueTuple> &values)
{
    NotificationProducer restartRequestReply(m_db, "RESTARTCHECKREPLY");
    restartRequestReply.send(op, data, values);
    checkRestartReadyDone();
}

void SwitchOrch::onSwitchAsicSdkHealthEvent(sai_object_id_t switch_id,
                                            sai_switch_asic_sdk_health_severity_t severity,
                                            sai_timespec_t timestamp,
                                            sai_switch_asic_sdk_health_category_t category,
                                            sai_switch_health_data_t data,
                                            const sai_u8_list_t &description)
{
    std::vector<swss::FieldValueTuple> values;
    const string &severity_str = switch_asic_sdk_health_event_severity_reverse_map.at(severity);
    const string &category_str = switch_asic_sdk_health_event_category_reverse_map.at(category);
    string description_str;
    std::time_t t = (std::time_t)timestamp.tv_sec;
    const std::time_t now = std::time(0);
    const double year_in_seconds = 86400 * 365;
    stringstream time_ss;

    /*
     * In case vendor SAI passed a very large timestamp, put_time can cause segment fault which can not be caught by try/catch infra
     * We check the difference between the timestamp from SAI and the current time and force to use current time if the gap is too large
     * By doing so, we can avoid the segment fault
     */
    if (difftime(t, now) > year_in_seconds)
    {
        SWSS_LOG_ERROR("Invalid timestamp second %" PRIx64 " in received ASIC/SDK health event, reset to current time", timestamp.tv_sec);
        t = now;
    }

    time_ss << std::put_time(std::localtime(&t), "%Y-%m-%d %H:%M:%S");

    switch (data.data_type)
    {
    case SAI_HEALTH_DATA_TYPE_GENERAL:
    {
        vector<uint8_t> description_with_terminator(description.list, description.list + description.count);
        // Add the terminate character
        description_with_terminator.push_back(0);
        description_str = string(reinterpret_cast<char*>(description_with_terminator.data()));
        // Remove unprintable characters but keep CR and NL
        if (description_str.end() !=
            description_str.erase(std::remove_if(
                                  description_str.begin(),
                                  description_str.end(),
                                  [](unsigned char x) {
                                      return (x != 0x0d) && (x != 0x0a) && !std::isprint(x);
                                  }),
                                  description_str.end()))
        {
            SWSS_LOG_NOTICE("Unprintable characters in description of ASIC/SDK health event");
        }
        break;
    }
    default:
        SWSS_LOG_ERROR("Unknown data type %d when receiving ASIC/SDK health event", data.data_type);
        // Do not return. The ASIC/SDK health event will still be recorded but without the description
        break;
    }

    event_params_t params = {
        { "sai_timestamp", time_ss.str() },
        { "severity", severity_str },
        { "category", category_str },
        { "description", description_str }};

    string asic_name_str;
    if (!gMyAsicName.empty())
    {
        asic_name_str = "asic " + gMyAsicName + ",";
        params["asic_name"] = gMyAsicName;
    }

    if (severity == SAI_SWITCH_ASIC_SDK_HEALTH_SEVERITY_FATAL)
    {
        SWSS_LOG_ERROR("[%s] ASIC/SDK health event occurred at %s, %scategory %s: %s", severity_str.c_str(), time_ss.str().c_str(), asic_name_str.c_str(), category_str.c_str(), description_str.c_str());
    }
    else
    {
        SWSS_LOG_NOTICE("[%s] ASIC/SDK health event occurred at %s, %scategory %s: %s", severity_str.c_str(), time_ss.str().c_str(), asic_name_str.c_str(), category_str.c_str(), description_str.c_str());
    }

    values.emplace_back("severity", severity_str);
    values.emplace_back("category", category_str);
    values.emplace_back("description", description_str);

    m_asicSdkHealthEventTable->set(time_ss.str(),values);

    event_publish(g_events_handle, "asic-sdk-health-event", &params);

    if (severity == SAI_SWITCH_ASIC_SDK_HEALTH_SEVERITY_FATAL)
    {
        m_fatalEventCount++;
    }
}

bool SwitchOrch::setAgingFDB(uint32_t sec)
{
    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_FDB_AGING_TIME;
    attr.value.u32 = sec;
    auto status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to set switch %" PRIx64 " fdb_aging_time attribute: %d", gSwitchId, status);
        task_process_status handle_status = handleSaiSetStatus(SAI_API_SWITCH, status);
        if (handle_status != task_success)
        {
            return parseHandleSaiStatusFailure(handle_status);
        }
    }
    SWSS_LOG_NOTICE("Set switch %" PRIx64 " fdb_aging_time %u sec", gSwitchId, sec);
    return true;
}

void SwitchOrch::doTask(SelectableTimer &timer)
{
    SWSS_LOG_ENTER();

    if (&timer == m_sensorsPollerTimer)
    {
        if (m_sensorsPollerIntervalChanged)
        {
            m_sensorsPollerTimer->reset();
            m_sensorsPollerIntervalChanged = false;
        }

        if (!m_sensorsPollerEnabled)
        {
            m_sensorsPollerTimer->stop();
            return;
        }

        sai_attribute_t attr;
        sai_status_t status;
        std::vector<FieldValueTuple> values;

        if (m_numTempSensors)
        {
            std::vector<int32_t> temp_list(m_numTempSensors);

            memset(&attr, 0, sizeof(attr));
            attr.id = SAI_SWITCH_ATTR_TEMP_LIST;
            attr.value.s32list.count = m_numTempSensors;
            attr.value.s32list.list = temp_list.data();

            status = sai_switch_api->get_switch_attribute(gSwitchId , 1, &attr);
            if (status == SAI_STATUS_SUCCESS)
            {
                for (size_t i = 0; i < attr.value.s32list.count ; i++) {
                    const std::string &fieldName = "temperature_" + std::to_string(i);
                    values.emplace_back(fieldName, std::to_string(temp_list[i]));
                }
                m_asicSensorsTable->set("",values);
            }
            else
            {
                SWSS_LOG_ERROR("ASIC sensors : failed to get SAI_SWITCH_ATTR_TEMP_LIST: %d", status);
            }
        }

        if (m_sensorsMaxTempSupported)
        {
            memset(&attr, 0, sizeof(attr));
            attr.id = SAI_SWITCH_ATTR_MAX_TEMP;

            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
            if (status == SAI_STATUS_SUCCESS)
            {
                const std::string &fieldName = "maximum_temperature";
                values.emplace_back(fieldName, std::to_string(attr.value.s32));
                m_asicSensorsTable->set("",values);
            }
            else if (status ==  SAI_STATUS_NOT_SUPPORTED || status == SAI_STATUS_NOT_IMPLEMENTED)
            {
                m_sensorsMaxTempSupported = false;
                SWSS_LOG_INFO("ASIC sensors : SAI_SWITCH_ATTR_MAX_TEMP is not supported");
            }
            else
            {
                m_sensorsMaxTempSupported = false;
                SWSS_LOG_ERROR("ASIC sensors : failed to get SAI_SWITCH_ATTR_MAX_TEMP: %d", status);
            }
        }

        if (m_sensorsAvgTempSupported)
        {
            memset(&attr, 0, sizeof(attr));
            attr.id = SAI_SWITCH_ATTR_AVERAGE_TEMP;

            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
            if (status == SAI_STATUS_SUCCESS)
            {
                const std::string &fieldName = "average_temperature";
                values.emplace_back(fieldName, std::to_string(attr.value.s32));
                m_asicSensorsTable->set("",values);
            }
            else if (status ==  SAI_STATUS_NOT_SUPPORTED || status == SAI_STATUS_NOT_IMPLEMENTED)
            {
                m_sensorsAvgTempSupported = false;
                SWSS_LOG_INFO("ASIC sensors : SAI_SWITCH_ATTR_AVERAGE_TEMP is not supported");
            }
            else
            {
                m_sensorsAvgTempSupported = false;
                SWSS_LOG_ERROR("ASIC sensors : failed to get SAI_SWITCH_ATTR_AVERAGE_TEMP: %d", status);
            }
        }
    }
    else if (&timer == m_eliminateEventsTimer)
    {
        auto ret = swss::runRedisScript(*m_stateDb, m_eliminateEventsSha, {}, {});
        for (auto str: ret)
        {
            SWSS_LOG_INFO("Eliminate ASIC/SDK health %s", str.c_str());
        }
    }
}

void SwitchOrch::initSensorsTable()
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    sai_status_t status;
    std::vector<FieldValueTuple> values;

    if (!m_numTempSensorsInitialized)
    {
        memset(&attr, 0, sizeof(attr));
        attr.id = SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS;

        status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
        if (status == SAI_STATUS_SUCCESS)
        {
            m_numTempSensors = attr.value.u8;
            m_numTempSensorsInitialized = true;
        }
        else if (SAI_STATUS_IS_ATTR_NOT_SUPPORTED(status) || SAI_STATUS_IS_ATTR_NOT_IMPLEMENTED(status)
                 || status ==  SAI_STATUS_NOT_SUPPORTED || status == SAI_STATUS_NOT_IMPLEMENTED)
        {
            m_numTempSensorsInitialized = true;
            SWSS_LOG_INFO("ASIC sensors : SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS is not supported");
        }
        else
        {
            SWSS_LOG_ERROR("ASIC sensors : failed to get SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS: 0x%x", status);
        }
    }

    if (m_numTempSensors)
    {
        std::vector<int32_t> temp_list(m_numTempSensors);

        memset(&attr, 0, sizeof(attr));
        attr.id = SAI_SWITCH_ATTR_TEMP_LIST;
        attr.value.s32list.count = m_numTempSensors;
        attr.value.s32list.list = temp_list.data();

        status = sai_switch_api->get_switch_attribute(gSwitchId , 1, &attr);
        if (status == SAI_STATUS_SUCCESS)
        {
            for (size_t i = 0; i < attr.value.s32list.count ; i++) {
                const std::string &fieldName = "temperature_" + std::to_string(i);
                values.emplace_back(fieldName, std::to_string(0));
            }
            m_asicSensorsTable->set("",values);
        }
        else
        {
            SWSS_LOG_ERROR("ASIC sensors : failed to get SAI_SWITCH_ATTR_TEMP_LIST: %d", status);
        }
    }

    if (m_sensorsMaxTempSupported)
    {
        const std::string &fieldName = "maximum_temperature";
        values.emplace_back(fieldName, std::to_string(0));
        m_asicSensorsTable->set("",values);
    }

    if (m_sensorsAvgTempSupported)
    {
        const std::string &fieldName = "average_temperature";
        values.emplace_back(fieldName, std::to_string(0));
        m_asicSensorsTable->set("",values);
    }
}

void SwitchOrch::set_switch_capability(const std::vector<FieldValueTuple>& values)
{
     m_switchTable.set("switch", values);
}

void SwitchOrch::get_switch_capability(const std::string& capability, std::string& val)
{
     m_switchTable.hget("switch", capability, val);
}

void SwitchOrch::querySwitchPortEgressSampleCapability()
{
    vector<FieldValueTuple> fvVector;
    sai_status_t status = SAI_STATUS_SUCCESS;
    sai_attr_capability_t capability;

    // Check if SAI is capable of handling Port egress sample.
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_PORT,
                            SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE, &capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query port egress Sample capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_CAPABLE, "false");
    }
    else
    {
        if (capability.set_implemented)
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_CAPABLE, "true");
        }
        else
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_CAPABLE, "false");
        }
        SWSS_LOG_NOTICE("port egress Sample capability %d", capability.set_implemented);
    }
    set_switch_capability(fvVector);
}

void SwitchOrch::querySwitchMirrorOnDropCapability()
{
    vector<FieldValueTuple> fvVector;
    sai_status_t status = SAI_STATUS_SUCCESS;
    sai_attr_capability_t capability;

    // Check enum value of SAI_TAM_EVENT_ATTR_TYPE
    const auto* meta = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_TAM_EVENT,
                                                      SAI_TAM_EVENT_ATTR_TYPE);
    if (meta == nullptr || !meta->isenum || meta->enummetadata == nullptr)
    {
        SWSS_LOG_WARN("Could not get enum metadata for SAI_TAM_EVENT_ATTR_TYPE");
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    vector<int32_t> values_list(meta->enummetadata->valuescount);
    sai_s32_list_t values;
    values.count = static_cast<uint32_t>(values_list.size());
    values.list = values_list.data();

    status = sai_query_attribute_enum_values_capability(gSwitchId,
                                                        SAI_OBJECT_TYPE_TAM_EVENT,
                                                        SAI_TAM_EVENT_ATTR_TYPE,
                                                        &values);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query TAM Event type capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    // check value.list include SAI_TAM_EVENT_TYPE_PACKET_DROP
    bool tam_event_type_packet_drop_supported = false;
    for (uint32_t i = 0; i < values.count; i++)
    {
        if (values.list[i] == SAI_TAM_EVENT_TYPE_PACKET_DROP)
        {
            tam_event_type_packet_drop_supported = true;
            break;
        }
    }

    if (!tam_event_type_packet_drop_supported)
    {
        SWSS_LOG_WARN("TAM Event type SAI_TAM_EVENT_TYPE_PACKET_DROP not supported");
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    // Check enum value of SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TYPE
    meta = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_HOSTIF_USER_DEFINED_TRAP,
                                                      SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TYPE);
    if (meta == nullptr || !meta->isenum || meta->enummetadata == nullptr)
    {
        SWSS_LOG_WARN("Could not get enum metadata for SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TYPE");
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    values_list.resize(meta->enummetadata->valuescount);
    values.count = static_cast<uint32_t>(values_list.size());
    values.list = values_list.data();

    status = sai_query_attribute_enum_values_capability(gSwitchId,
                                                        SAI_OBJECT_TYPE_HOSTIF_USER_DEFINED_TRAP,
                                                        SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TYPE,
                                                        &values);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query TAM Hostif User Defined Trap type capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    // check value.list include SAI_HOSTIF_USER_DEFINED_TRAP_TYPE_TAM
    bool hostif_user_defined_trap_type_tam_supported = false;
    for (uint32_t i = 0; i < values.count; i++)
    {
        if (values.list[i] == SAI_HOSTIF_USER_DEFINED_TRAP_TYPE_TAM)
        {
            hostif_user_defined_trap_type_tam_supported = true;
            break;
        }
    }

    if (!hostif_user_defined_trap_type_tam_supported)
    {
        SWSS_LOG_WARN("TAM Hostif User Defined Trap type SAI_HOSTIF_USER_DEFINED_TRAP_TYPE_TAM not supported");
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    // Check capability for SAI_SWITCH_ATTR_TAM_OBJECT_ID
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_SWITCH,
                                            SAI_SWITCH_ATTR_TAM_OBJECT_ID, &capability);
    if (status != SAI_STATUS_SUCCESS || capability.set_implemented != true)
    {
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query switch TAM capability %d", status);
        }
        else
        {
            SWSS_LOG_WARN("Switch TAM capability not implemented");
        }
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    // Check capability for SAI_TAM_COLLECTOR_ATTR_HOSTIF_TRAP
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_TAM_COLLECTOR,
                                            SAI_TAM_COLLECTOR_ATTR_HOSTIF_TRAP, &capability);
    if (status != SAI_STATUS_SUCCESS || capability.create_implemented != true)
    {
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query TAM Collector capability %d", status);
        }
        else
        {
            SWSS_LOG_WARN("TAM Collector capability not implemented");
        }
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    // Check capability for SAI_TAM_ATTR_EVENT_OBJECTS_LIST
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_TAM,
                                            SAI_TAM_ATTR_EVENT_OBJECTS_LIST, &capability);
    if (status != SAI_STATUS_SUCCESS || capability.create_implemented != true)
    {
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query TAM event objects list capability %d", status);
        }
        else
        {
            SWSS_LOG_WARN("TAM event objects list capability not implemented");
        }
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    // Check capability for SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TRAP_GROUP
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_HOSTIF_USER_DEFINED_TRAP,
                                            SAI_HOSTIF_USER_DEFINED_TRAP_ATTR_TRAP_GROUP, &capability);
    if (status != SAI_STATUS_SUCCESS || capability.create_implemented != true)
    {
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query HOSTIF user defined trap capability %d", status);
        }
        else
        {
            SWSS_LOG_WARN("HOSTIF user defined trap capability not implemented");
        }
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }

    fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_MIRROR_ON_DROP_CAPABLE, "true");
    SWSS_LOG_NOTICE("Mirror on drop capability is supported");
    set_switch_capability(fvVector);
}

void SwitchOrch::querySwitchPortMirrorCapability()
{
    vector<FieldValueTuple> fvVector;
    sai_status_t status = SAI_STATUS_SUCCESS;
    sai_attr_capability_t capability;

    // Check if SAI is capable of handling Port ingress mirror session
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_PORT,
                            SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, &capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query port ingress mirror capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_INGRESS_MIRROR_CAPABLE, "true");
        m_portIngressMirrorSupported = true;
    }
    else
    {
        if (capability.set_implemented)
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_INGRESS_MIRROR_CAPABLE, "true");
            m_portIngressMirrorSupported = true;
        }
        else
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_INGRESS_MIRROR_CAPABLE, "false");
            m_portIngressMirrorSupported = false;
        }
        SWSS_LOG_NOTICE("port ingress mirror capability %d", capability.set_implemented);
    }

    // Check if SAI is capable of handling Port egress mirror session
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_PORT,
                            SAI_PORT_ATTR_EGRESS_MIRROR_SESSION, &capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query port egress mirror capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_MIRROR_CAPABLE, "true");
        m_portEgressMirrorSupported = true;
    }
    else
    {
        if (capability.set_implemented)
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_MIRROR_CAPABLE, "true");
            m_portEgressMirrorSupported = true;
        }
        else
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_MIRROR_CAPABLE, "false");
            m_portEgressMirrorSupported = false;
        }
        SWSS_LOG_NOTICE("port egress mirror capability %d", capability.set_implemented);
    }

    set_switch_capability(fvVector);
}

void SwitchOrch::querySwitchSamplePacketCapability()
{
    vector<FieldValueTuple> fvVector;
    sai_status_t status = SAI_STATUS_SUCCESS;
    sai_attr_capability_t capability;

    // Check if SAI is capable of handling Port ingress sample mirror session
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_PORT,
                            SAI_PORT_ATTR_INGRESS_SAMPLE_MIRROR_SESSION, &capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query port ingress sample mirror capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_INGRESS_SAMPLE_MIRROR_CAPABLE, "false");
        m_portIngressSampleMirrorSupported = false;
    }
    else
    {
        if (capability.set_implemented)
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_INGRESS_SAMPLE_MIRROR_CAPABLE, "true");
            m_portIngressSampleMirrorSupported = true;
        }
        else
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_INGRESS_SAMPLE_MIRROR_CAPABLE, "false");
            m_portIngressSampleMirrorSupported = false;
        }
        SWSS_LOG_NOTICE("port ingress sample mirror capability %d", capability.set_implemented);
    }

    // Check if SAI is capable of handling Port egress sample mirror session
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_PORT,
                            SAI_PORT_ATTR_EGRESS_SAMPLE_MIRROR_SESSION, &capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query port egress sample mirror capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_MIRROR_CAPABLE, "false");
        m_portEgressSampleMirrorSupported = false;
    }
    else
    {
        if (capability.set_implemented)
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_MIRROR_CAPABLE, "true");
            m_portEgressSampleMirrorSupported = true;
        }
        else
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_EGRESS_SAMPLE_MIRROR_CAPABLE, "false");
            m_portEgressSampleMirrorSupported = false;
        }
        SWSS_LOG_NOTICE("port egress sample mirror capability %d", capability.set_implemented);
    }

    // Check if SAI is capable of handling samplepacket truncation
    status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_SAMPLEPACKET,
                            SAI_SAMPLEPACKET_ATTR_TRUNCATE_ENABLE, &capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query samplepacket truncation capability %d", status);
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_SAMPLEPACKET_TRUNCATION_CAPABLE, "false");
        m_samplepacketTruncationSupported = false;
    }
    else
    {
        if (capability.set_implemented)
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_SAMPLEPACKET_TRUNCATION_CAPABLE, "true");
            m_samplepacketTruncationSupported = true;
        }
        else
        {
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_SAMPLEPACKET_TRUNCATION_CAPABLE, "false");
            m_samplepacketTruncationSupported = false;
        }
        SWSS_LOG_NOTICE("samplepacket truncation capability %d", capability.set_implemented);
    }

    set_switch_capability(fvVector);
}

void SwitchOrch::querySwitchTpidCapability()
{
    SWSS_LOG_ENTER();
    // Check if SAI is capable of handling TPID config and store result in StateDB switch capability table
    {
        vector<FieldValueTuple> fvVector;
        sai_status_t status = SAI_STATUS_SUCCESS;
        sai_attr_capability_t capability;

        // Check if SAI is capable of handling TPID for Port
        status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_PORT, SAI_PORT_ATTR_TPID, &capability);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query port TPID capability %d", status);
            // Since pre-req of TPID support requires querry capability failed, it means TPID not supported
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_TPID_CAPABLE, "false");
        }
        else
        {
            if (capability.set_implemented)
            {
                fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_TPID_CAPABLE, "true");
            }
            else
            {
                fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_PORT_TPID_CAPABLE, "false");
            }
            SWSS_LOG_NOTICE("port TPID capability %d", capability.set_implemented);
        }
        // Check if SAI is capable of handling TPID for LAG
        status = sai_query_attribute_capability(gSwitchId, SAI_OBJECT_TYPE_LAG, SAI_LAG_ATTR_TPID, &capability);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Could not query LAG TPID capability %d", status);
            // Since pre-req of TPID support requires querry capability failed, it means TPID not supported
            fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_LAG_TPID_CAPABLE, "false");
        }
        else
        {
            if (capability.set_implemented)
            {
                fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_LAG_TPID_CAPABLE, "true");
            }
            else
            {
                fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_LAG_TPID_CAPABLE, "false");
            }
            SWSS_LOG_NOTICE("LAG TPID capability %d", capability.set_implemented);
        }
        set_switch_capability(fvVector);
    }
}

bool SwitchOrch::getSwitchHashOidSai(sai_object_id_t &oid, bool isEcmpHash) const
{
    sai_attribute_t attr;
    attr.id = isEcmpHash ? SAI_SWITCH_ATTR_ECMP_HASH : SAI_SWITCH_ATTR_LAG_HASH;
    attr.value.oid = SAI_NULL_OBJECT_ID;

    auto status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        return false;
    }

    oid = attr.value.oid;

    return true;
}

void SwitchOrch::querySwitchHashDefaults()
{
    SWSS_LOG_ENTER();

    if (!getSwitchHashOidSai(m_switchHashDefaults.ecmpHash.oid, true))
    {
        SWSS_LOG_WARN("Failed to get switch ECMP hash OID");
    }

    if (!getSwitchHashOidSai(m_switchHashDefaults.lagHash.oid, false))
    {
        SWSS_LOG_WARN("Failed to get switch LAG hash OID");
    }
}

void SwitchOrch::setSwitchIcmpOffloadCapability()
{
    SWSS_LOG_ENTER();

    vector<FieldValueTuple> fvVector;
    // icmp echo offload does not support capability attribute,
    //  we depend on its notification capability
    bool supported = querySwitchCapability(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_ICMP_ECHO_SESSION_STATE_CHANGE_NOTIFY);
    if (supported == false)
    {
        SWSS_LOG_NOTICE("Icmp Echo Offload not supported");
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_ICMP_OFFLOAD_CAPABLE, "false");
    }
    else
    {
        SWSS_LOG_NOTICE("Icmp Echo Offload supported");
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_ICMP_OFFLOAD_CAPABLE, "true");
    }
    set_switch_capability(fvVector);
}

bool SwitchOrch::querySwitchCapability(sai_object_type_t sai_object, sai_attr_id_t attr_id)
{
    SWSS_LOG_ENTER();

    /* Check if SAI is capable of handling Switch level DSCP to TC QoS map */
    vector<FieldValueTuple> fvVector;
    sai_status_t status = SAI_STATUS_SUCCESS;
    sai_attr_capability_t capability;

    status = sai_query_attribute_capability(gSwitchId, sai_object, attr_id, &capability);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Could not query switch level DSCP to TC map %d", status);
        return false;
    }
    else 
    {
        if (capability.set_implemented)
        {
            return true;
        }
        else 
        {
            return false;
        }
    }
}

void SwitchOrch::setFastLinkupCapability()
{
    SWSS_LOG_ENTER();

    std::vector<FieldValueTuple> fvVector;

    // Determine support by checking create/set capability on polling time attribute (enabled in real SAI)
    bool supported = querySwitchCapability(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_FAST_LINKUP_POLLING_TIMEOUT);
    m_fastLinkupCap.supported = supported;

    if (!supported)
    {
        fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_FAST_LINKUP_CAPABLE, "false");
        set_switch_capability(fvVector);
        return;
    }
    fvVector.emplace_back(SWITCH_CAPABILITY_TABLE_FAST_LINKUP_CAPABLE, "true");

    // Query allowed ranges if supported by SAI
    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_FAST_LINKUP_POLLING_TIMEOUT_RANGE;
    sai_status_t status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status == SAI_STATUS_SUCCESS)
    {
        m_fastLinkupCap.has_polling_range = true;
        m_fastLinkupCap.polling_min = attr.value.u16range.min;
        m_fastLinkupCap.polling_max = attr.value.u16range.max;
        fvVector.emplace_back(
            SWITCH_CAPABILITY_TABLE_FAST_LINKUP_POLLING_TIMER_RANGE,
            to_string(m_fastLinkupCap.polling_min) + "," + to_string(m_fastLinkupCap.polling_max));
    }
    else
    {
        SWSS_LOG_WARN("Failed to get fast linkup polling range: %s", sai_serialize_status(status).c_str());
    }

    attr.id = SAI_SWITCH_ATTR_FAST_LINKUP_GUARD_TIMEOUT_RANGE;
    status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status == SAI_STATUS_SUCCESS)
    {
        m_fastLinkupCap.has_guard_range = true;
        m_fastLinkupCap.guard_min = attr.value.u16range.min;
        m_fastLinkupCap.guard_max = attr.value.u16range.max;
        fvVector.emplace_back(
            SWITCH_CAPABILITY_TABLE_FAST_LINKUP_GUARD_TIMER_RANGE,
            to_string(m_fastLinkupCap.guard_min) + "," + to_string(m_fastLinkupCap.guard_max));
    }
    else
    {
        SWSS_LOG_WARN("Failed to get fast linkup guard range: %s", sai_serialize_status(status).c_str());
    }
    set_switch_capability(fvVector);
}

bool SwitchOrch::setSwitchFastLinkup(const FastLinkupConfig &cfg)
{
    SWSS_LOG_ENTER();

    if (!m_fastLinkupCap.supported)
    {
        SWSS_LOG_NOTICE("Fast link-up is not supported on this platform");
        return false;
    }

    // Validate ranges if known
    if (cfg.has_polling && m_fastLinkupCap.has_polling_range)
    {
        if (cfg.polling_time < m_fastLinkupCap.polling_min || cfg.polling_time > m_fastLinkupCap.polling_max)
        {
            SWSS_LOG_NOTICE("Invalid polling_time %u; allowed [%u,%u]", cfg.polling_time, m_fastLinkupCap.polling_min, m_fastLinkupCap.polling_max);
            return false;
        }
    }
    if (cfg.has_guard && m_fastLinkupCap.has_guard_range)
    {
        if (cfg.guard_time < m_fastLinkupCap.guard_min || cfg.guard_time > m_fastLinkupCap.guard_max)
        {
            SWSS_LOG_NOTICE("Invalid guard_time %u; allowed [%u,%u]", cfg.guard_time, m_fastLinkupCap.guard_min, m_fastLinkupCap.guard_max);
            return false;
        }
    }

    // Apply attributes conditionally
    sai_status_t status;
    if (cfg.has_polling)
    {
        sai_attribute_t attr;
        attr.id = SAI_SWITCH_ATTR_FAST_LINKUP_POLLING_TIMEOUT;
        attr.value.u16 = cfg.polling_time;
        status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_NOTICE("Failed to set FAST_LINKUP_POLLING_TIME=%u: %s", cfg.polling_time, sai_serialize_status(status).c_str());
            return false;
        }
    }

    if (cfg.has_guard)
    {
        sai_attribute_t attr;
        attr.id = SAI_SWITCH_ATTR_FAST_LINKUP_GUARD_TIMEOUT;
        attr.value.u8 = cfg.guard_time;
        status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_NOTICE("Failed to set FAST_LINKUP_GUARD_TIME=%u: %s", cfg.guard_time, sai_serialize_status(status).c_str());
            return false;
        }
    }

    if (cfg.has_ber)
    {
        sai_attribute_t attr;
        attr.id = SAI_SWITCH_ATTR_FAST_LINKUP_BER_THRESHOLD;
        attr.value.u8 = cfg.ber_threshold;
        status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_NOTICE("Failed to set FAST_LINKUP_BER_THRESHOLD=%u: %s", cfg.ber_threshold, sai_serialize_status(status).c_str());
            return false;
        }
    }
    SWSS_LOG_INFO("Fast link-up set: polling_time=%s, guard_time=%s, ber_threshold=%s",
                    cfg.has_polling ? std::to_string(cfg.polling_time).c_str() : "N/A",
                    cfg.has_guard   ? std::to_string(cfg.guard_time).c_str()   : "N/A",
                    cfg.has_ber     ? std::to_string(cfg.ber_threshold).c_str() : "N/A");
    return true;
}

void SwitchOrch::doCfgSwitchFastLinkupTableTask(Consumer &consumer)
{
    SWSS_LOG_ENTER();

    auto &map = consumer.m_toSync;
    auto it = map.begin();

    while (it != map.end())
    {
        auto keyOpFieldsValues = it->second;
        auto key = kfvKey(keyOpFieldsValues);
        auto op = kfvOp(keyOpFieldsValues);

        if (op == SET_COMMAND)
        {
            FastLinkupConfig cfg;
            for (const auto &cit : kfvFieldsValues(keyOpFieldsValues))
            {
                auto fieldName = fvField(cit);
                auto fieldValue = fvValue(cit);
                if (fieldName == "polling_time")
                {
                    try { cfg.polling_time = to_uint<uint16_t>(fieldValue); cfg.has_polling = true; }
                    catch (...) { SWSS_LOG_ERROR("Invalid polling_time value %s", fieldValue.c_str()); }
                }
                else if (fieldName == "guard_time")
                {
                    try { cfg.guard_time = to_uint<uint8_t>(fieldValue); cfg.has_guard = true; }
                    catch (...) { SWSS_LOG_ERROR("Invalid guard_time value %s", fieldValue.c_str()); }
                }
                else if (fieldName == "ber_threshold")
                {
                    try { cfg.ber_threshold = to_uint<uint8_t>(fieldValue); cfg.has_ber = true; }
                    catch (...) { SWSS_LOG_ERROR("Invalid ber_threshold value %s", fieldValue.c_str()); }
                }
                else
                {
                    SWSS_LOG_WARN("Unknown field %s in SWITCH_FAST_LINKUP", fieldName.c_str());
                }
            }

            if (!setSwitchFastLinkup(cfg))
            {
                SWSS_LOG_ERROR("Failed to configure fast link-up from CONFIG_DB");
            }
        }
        else
        {
            SWSS_LOG_ERROR("Unsupported operation %s for SWITCH_FAST_LINKUP", op.c_str());
        }

        it = map.erase(it);
    }
}

// Bind ACL table (with bind type switch) to switch
bool SwitchOrch::bindAclTableToSwitch(acl_stage_type_t stage, sai_object_id_t table_id)
{
    sai_attribute_t attr;
    if ( stage == ACL_STAGE_INGRESS ) {
        attr.id = SAI_SWITCH_ATTR_INGRESS_ACL;
    } else {
        attr.id = SAI_SWITCH_ATTR_EGRESS_ACL;
    }
    attr.value.oid = table_id;
    sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    string stage_str = (stage == ACL_STAGE_INGRESS) ? "ingress" : "egress";
    if (status == SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_NOTICE("Bind %s acl table %" PRIx64" to switch", stage_str.c_str(), table_id);
        return true;
    }
    else
    {
        SWSS_LOG_ERROR("Failed to bind %s acl table %" PRIx64" to switch", stage_str.c_str(), table_id);
        return false;
    }
}

// Unbind ACL table from swtich
bool SwitchOrch::unbindAclTableFromSwitch(acl_stage_type_t stage,sai_object_id_t table_id)
{
    sai_attribute_t attr;
    if ( stage == ACL_STAGE_INGRESS ) {
        attr.id = SAI_SWITCH_ATTR_INGRESS_ACL;
    } else {
        attr.id = SAI_SWITCH_ATTR_EGRESS_ACL;
    }
    attr.value.oid = SAI_NULL_OBJECT_ID;
    sai_status_t status = sai_switch_api->set_switch_attribute(gSwitchId, &attr);
    string stage_str = (stage == ACL_STAGE_INGRESS) ? "ingress" : "egress";
    if (status == SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_NOTICE("Unbind %s acl table %" PRIx64" to switch", stage_str.c_str(), table_id);
        return true;
    }
    else
    {
        SWSS_LOG_ERROR("Failed to unbind %s acl table %" PRIx64" to switch", stage_str.c_str(), table_id);
        return false;
    }
}
