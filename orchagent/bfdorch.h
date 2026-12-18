#ifndef SWSS_BFDORCH_H
#define SWSS_BFDORCH_H

#include "orch.h"
#include "observer.h"

struct BfdUpdate
{
    std::string peer;
    sai_bfd_session_state_t state;
};

struct BfdInjectNextHop
{
    sai_object_id_t bfd_session_id;
    std::string peer;
    std::string alias;
    sai_object_id_t next_hop_id;
};

class BfdOrch: public Orch, public Subject, public Observer
{
public:
    void doTask(Consumer &consumer);
    void doTask(swss::NotificationConsumer &consumer);
    BfdOrch(swss::DBConnector *db, std::string tableName, TableConnector stateDbBfdSessionTable);
    virtual ~BfdOrch(void);
    void handleTsaStateChange(bool tsaState);
    void update(SubjectType type, void *cntx) override;

    /* APIs for HaOrch to create passive BFD sessions on DPU.*/
    virtual void createSoftwareBfdSession(
        const std::string& key,
        const std::vector<swss::FieldValueTuple>& data);
    virtual void removeSoftwareBfdSession(
        const std::string& key);
    virtual void removeAllSoftwareBfdSessions();

private:
    bool create_bfd_session(const std::string& key, const std::vector<swss::FieldValueTuple>& data);
    bool remove_bfd_session(const std::string& key);
    std::string get_state_db_key(const std::string& vrf_name, const std::string& alias, const swss::IpAddress& peer_address);
    std::string get_app_db_key(const std::string& vrf_name, const std::string& alias, const swss::IpAddress& peer_address);
    void updateNextHopId(const std::string& alias, const swss::IpAddress& peer_address, sai_object_id_t next_hop_id);

    uint32_t bfd_gen_id(void);
    uint32_t bfd_src_port(void);

    void notify_session_state_down(const std::string& key);
    void record_up_to_down_flap(sai_object_id_t id, const std::string &state_db_key);
    bool up_to_down_stat_supported(void);
    bool register_bfd_state_change_notification(void);
    void update_port_number(std::vector<sai_attribute_t> &attrs);
    sai_status_t retry_create_bfd_session(sai_object_id_t &bfd_session_id, vector<sai_attribute_t> attrs);
    std::string createStateDBKey(const std::string &input);

    std::map<std::string, sai_object_id_t> bfd_session_map;
    std::map<sai_object_id_t, BfdUpdate> bfd_session_lookup;
    std::map<sai_object_id_t, uint64_t> m_bfd_flap_count;
    bool m_up2down_stat_queried;
    bool m_up2down_stat_supported;
    std::map<std::string, BfdInjectNextHop> bfd_inject_next_hop_lookup;

    swss::Table m_stateBfdSessionTable;

    std::unique_ptr<swss::DBConnector> m_stateDbConnector;
    std::unique_ptr<swss::Table> m_stateSoftBfdSessionTable;

    swss::NotificationConsumer* m_bfdStateNotificationConsumer;
    bool register_state_change_notif;
    std::map<std::string, vector<FieldValueTuple>> bfd_session_cache;

};

class BgpGlobalStateOrch : public Orch
{
public:
    void doTask(Consumer &consumer);
    BgpGlobalStateOrch(swss::DBConnector *db, std::string tableName);
    virtual ~BgpGlobalStateOrch(void);
    bool getTsaState();
    bool getSoftwareBfd();

private:
    bool tsa_enabled;
    bool bfd_offload;
    bool offload_supported(bool get_ipv6);

};
#endif /* SWSS_BFDORCH_H */
