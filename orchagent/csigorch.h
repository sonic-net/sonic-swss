#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include <saiversion.h>

#include "orch.h"
#include "portsorch.h"
#include "switchorch.h"

#if SAI_API_VERSION >= SAI_VERSION(1, 18, 0)

#ifndef CFG_CSIG_PROFILE_TABLE_NAME
#define CFG_CSIG_PROFILE_TABLE_NAME "CSIG_PROFILE"
#endif
#ifndef CFG_CSIG_GLOBAL_TABLE_NAME
#define CFG_CSIG_GLOBAL_TABLE_NAME "CSIG_GLOBAL"
#endif
#ifndef CFG_CSIG_PORT_TABLE_NAME
#define CFG_CSIG_PORT_TABLE_NAME "CSIG_PORT"
#endif
#ifndef STATE_CSIG_PROFILE_TABLE_NAME
#define STATE_CSIG_PROFILE_TABLE_NAME "CSIG_PROFILE_TABLE"
#endif
#ifndef STATE_CSIG_GLOBAL_TABLE_NAME
#define STATE_CSIG_GLOBAL_TABLE_NAME "CSIG_GLOBAL_TABLE"
#endif
#ifndef STATE_CSIG_PORT_TABLE_NAME
#define STATE_CSIG_PORT_TABLE_NAME "CSIG_PORT_TABLE"
#endif

class CsigOrch : public Orch, public Observer
{
public:
    CsigOrch(
        swss::DBConnector *configDb,
        swss::DBConnector *stateDb,
        const std::vector<std::string> &tables,
        SwitchOrch *switchOrch,
        PortsOrch *portsOrch);
    ~CsigOrch() override;

    void doTask() override;
    void doTask(Consumer &consumer) override;
    void update(SubjectType type, void *context) override;
    void detachObservers() override;

    bool getProfileOid(const std::string &name, sai_object_id_t &oid) const;
    bool acquireProfile(const std::string &name);
    void releaseProfile(const std::string &name);

private:
    struct ProfileSpec
    {
        sai_tam_int_type_t type = SAI_TAM_INT_TYPE_CSIG_COMPACT;
        sai_csig_signal_type_t signal = SAI_CSIG_SIGNAL_TYPE_ABW;
        uint32_t deviceId = 0;
        bool inlineMode = true;
        uint16_t etherType = 0x9900;
        uint32_t intervalUsec = 128;
        bool dBit = false;
        uint32_t quantBands = 0;
        std::vector<uint16_t> bandIds;
        std::vector<sai_u64_range_t> bandRanges;
        uint32_t wideQuantBase = 0;
        uint32_t wideQuantStep = 1;

        bool operator==(const ProfileSpec &other) const;
    };

    struct Profile
    {
        ProfileSpec spec;
        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        uint32_t aclReferences = 0;
    };

    struct PortConfig
    {
        uint16_t metadata = 0;
        bool intDelete = false;
    };

    bool queryCapabilities();
    bool queryBandwidthTimers();
    bool attributeSupported(
        sai_object_type_t objectType,
        sai_attr_id_t attrId,
        bool requireCreate,
        bool requireGet,
        bool requireSet) const;
    bool enumValueSupported(
        sai_object_type_t objectType,
        sai_attr_id_t attrId,
        int32_t value) const;
    void publishCapabilities();
    bool signalSupported(sai_csig_signal_type_t signal) const;
    bool intervalSupported(uint32_t intervalUsec) const;
    bool timerAvailable(const std::string &name, const ProfileSpec &spec) const;

    ProfileSpec parseProfile(
        const std::vector<swss::FieldValueTuple> &values) const;
    PortConfig parsePort(
        const std::vector<swss::FieldValueTuple> &values) const;

    task_process_status setProfile(
        const std::string &name,
        const std::vector<swss::FieldValueTuple> &values);
    task_process_status removeProfile(const std::string &name);
    task_process_status setGlobal(
        const std::string &key,
        const std::vector<swss::FieldValueTuple> &values);
    task_process_status removeGlobal(const std::string &key);
    task_process_status setPort(
        const std::string &alias,
        const std::vector<swss::FieldValueTuple> &values);
    task_process_status resetPort(const std::string &alias);
    void requeuePort(const std::string &alias, const PortConfig &config);

    sai_status_t createProfileObject(
        const ProfileSpec &spec,
        sai_object_id_t &oid) const;
    task_process_status activateProfiles(
        const std::vector<std::string> &names);
    task_process_status deactivateProfiles();
    void setActiveProfiles(const std::set<std::string> &names);
    task_process_status applyPort(
        const std::string &alias,
        const PortConfig &config);

    swss::Table &stateTable(const Consumer &consumer);
    void publishProfileState(const std::string &name);
    void setState(
        swss::Table &table,
        const std::string &key,
        const std::string &status,
        const std::string &reason = "");

    SwitchOrch *m_switchOrch;
    PortsOrch *m_portsOrch;
    swss::Table m_capabilityTable;
    swss::Table m_profileStateTable;
    swss::Table m_globalStateTable;
    swss::Table m_portStateTable;

    bool m_profileSupported = false;
    bool m_compactSupported = false;
    bool m_wideSupported = false;
    bool m_dBitSupported = false;
    bool m_aclSupported = false;
    bool m_globalSupported = false;
    bool m_portSupported = false;
    std::vector<sai_csig_signal_type_t> m_signalTypes;
    uint8_t m_maxTimers = 0;
    std::vector<uint32_t> m_intervals;
    sai_object_id_t m_tamOid = SAI_NULL_OBJECT_ID;
    bool m_tamRegistered = false;
    std::map<std::string, Profile> m_profiles;
    std::set<std::string> m_activeProfiles;
    std::map<std::string, PortConfig> m_portConfigs;
};

#endif
