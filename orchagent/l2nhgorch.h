#ifndef SWSS_L2NHGORCH_H
#define SWSS_L2NHGORCH_H

#include <vector>
#include <set>
#include "macaddress.h"
#include <nhgorch.h>

#include "orch.h"
#include "observer.h"

// Delivered synchronously to observers. READY allows a new reservation;
// WITHDRAWING forbids one and asks consumers to clear hardware associations;
// REMOVED reports that SAI deletion completed. Observers may release holds in
// WITHDRAWING but must not assume REMOVED until the final SAI delete succeeds.
enum class L2NhgChange
{
    READY,
    WITHDRAWING,
    REMOVED
};

struct L2NhgUpdate
{
    uint32_t nhg_id;
    sai_object_id_t oid;
    L2NhgChange change;
};

// A reservation pins one concrete group incarnation. Keep this handle until
// every partial/committed hardware attachment has been cleared successfully.
struct L2NhgReference
{
    uint32_t nhg_id = 0;
    sai_object_id_t oid = SAI_NULL_OBJECT_ID;
    uint64_t token = 0;
};

class L2NhgOrch : public NhgOrchCommon<NextHopGroup>, public Subject
{
public:
    L2NhgOrch(DBConnector* appDbConnector,string appL2NhgTable);

    ~L2NhgOrch();
    void doTask() override;

    /*
     * Getters.
     */
    string getNextHopGroupPortName(const std::string& nhg_id);
    unsigned long getL2NhgCount();
    unsigned long getNumL2NhgNextHops(const std::string &nhg_id);
    unsigned long getL2NhVtepRefCount(const std::string &nhg_id);
    bool hasActiveL2Nhg(const std::string &nhg_id);
    bool isL2NextHop(const std::string &nhg_id);
    bool isBridgePortNhgSupported();

    // Return only a ready, owned L3 protection group; clear oid on a miss.
    // No SAI call is made. A withdrawing group cannot accept new users.
    bool getNhgOid(uint32_t nhg_id, sai_object_id_t &oid) const;
    // Report an installed peer whose RMAC still differs from accepted intent.
    // This does not make an otherwise usable group unavailable.
    bool hasPendingRmacUpdate(uint32_t nhg_id) const;
    // Reserve one unique hold on a ready group. On success, fill an empty
    // reference with its ID, current SAI OID and token. No SAI call is made.
    bool reserveNhg(uint32_t nhg_id, L2NhgReference &reference);
    // Validate a reserved hold immediately before its caller commits a SAI
    // association. False means the group withdrew; the caller must not write it.
    bool commitNhgRef(const L2NhgReference &reference);
    // Release exactly this hold, even if another caller holds the same group.
    // Destructive cleanup is deferred to reconciliation, not done in callbacks.
    void unrefNhg(const L2NhgReference &reference);

private:
    struct ProtectionMember
    {
        uint32_t owner = 0;
        string ip;
        swss::MacAddress mac;
        bool l3 = false;
        bool deleted = false;
        string peer; // Actual resource; desired fields above may already differ.
    };
    struct ProtectionPeer
    {
        string source;
        string tunnel;
        swss::MacAddress mac;
        sai_object_id_t nh = SAI_NULL_OBJECT_ID;
        std::set<uint32_t> owners; // Accepted Member IDs sharing this physical peer.
    };
    struct ProtectionGroup
    {
        sai_object_id_t oid = SAI_NULL_OBJECT_ID;
        std::set<string> desired;
        map<string, sai_object_id_t> members;
        bool deleted = false;
        bool ready = false; // At least one installed member is usable now.
        uint32_t id = 0;
        std::set<uint64_t> references; // Unique handles pin reserved and committed users alike.
        bool announcedReady = false; // Last READY state sent to observers.
        bool withdrawing = false; // New references are blocked during retirement.
    };
    uint64_t m_nextProtectionReference = 0;
    ProtectionGroup *groupForReference(const L2NhgReference &reference);
    bool hasProtectionGroupRefs(const ProtectionGroup &group) const;
    bool hasUsableProtectionMember(const ProtectionGroup &group) const;
    bool beginWithdrawalIfUnusable(ProtectionGroup &group);
    void announceGroupState(ProtectionGroup &group);
    void notifyProtectionGroup(const ProtectionGroup &group, L2NhgChange change);
    map<string, ProtectionMember> m_protectionMembers;
    map<string, ProtectionPeer> m_protectionPeers;
    map<string, ProtectionGroup> m_protectionGroups;
    bool updateProtectionRow(const KeyOpFieldsValuesTuple &row);
    bool deleteProtectionRow(const string &key);
    bool isProtectionMemberReady(const string &key) const;
    bool agreedPeerRmac(const string &ip, swss::MacAddress &mac) const;
    void applyAgreedRmacUpdates();
    // Install or reuse the peer tunnel, RMAC and next hop for an accepted L3
    // Member. False leaves the Member pending for a later reconciliation pass.
    bool installProtectionMember(ProtectionMember &member);
    // Remove a Member's next hop/RMAC ownership only after all group-member
    // SAI objects referring to it are gone. Failure retains ownership for retry.
    bool releaseProtectionMember(ProtectionMember &member);
    // Drop the last protection tunnel user of an ownerless physical peer.
    // Failure retains its peer record and tunnel pin for retry.
    bool releaseProtectionPeer(const string &ip, ProtectionPeer &peer);
    // Remove obsolete physical members, retaining failed removals for retry.
    bool withdrawGroupMembers(ProtectionGroup &group);
    // Install ready members, or delete an empty retired group. A partial group
    // can still be usable while other members wait.
    bool buildGroup(ProtectionGroup &group);
    // Order peer cleanup, RMAC updates, group withdrawal, Member changes and
    // group additions so observers release holds before any SAI object is freed.
    // READY permits new users; WITHDRAWING blocks them; REMOVED follows actual
    // SAI deletion. Failed work remains in cache and is retried by doTask().
    void reconcileProtection();
    sai_object_id_t createSaiBridgeNextHop(sai_object_id_t tunnel, const string &ip, bool skipStatusHandling = false);

    vector<Table*> m_appTables;
    Table m_fpmL2Ids;

    struct l2nhg_vtep_info
    {
        string ip;
        int ref_count;
        string source_vtep;
    };
    unordered_map<string, l2nhg_vtep_info> m_nhg_vtep;

    /*
     * Structure to store Next hop related SAI OIDs
     */
    struct NhIds
    {
        sai_object_id_t nhgm_oid;
        sai_object_id_t nh_oid;
    };

    struct l2nhg_nh_info
    {
        map<string, NhIds> next_hops;
        sai_object_id_t oid;
        bool is_active = false; // True only when bridge port exists
        string source_vtep;
    };
    unordered_map<string, l2nhg_nh_info> m_nhg_nh;

    /*
     * Whether SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT can be used. Taken from the NHG TYPE
     * enum capability on first use, and cleared if the SAI rejects the type anyway.
     */
    bool m_bridgePortNhgCapChecked = false;
    bool m_bridgePortNhgSupported = true;
    /* A refusal after a successful create is a real failure, not a missing feature. */
    bool m_bridgePortNhgCreated = false;

    bool deleteL2NextHop(string nhg_id);
    bool deleteL2NextHopGroup(string nhg_id);
    bool addL2NextHopGroupEntry(string nhg_id, string nh_ids, string source_vtep = "");

    bool removeSaiNextHop(NhIds nh_ids);
    pair<sai_object_id_t, sai_object_id_t> createSaiNextHop(sai_object_id_t l2_nhg_id,
                                                            sai_object_id_t tunnel_id,
                                                            const string& remote_vtep_ip);
    bool removeSaiNextHopGroup(sai_object_id_t l2_nhg_id, bool skipStatusHandling = false);
    sai_object_id_t createSaiNextHopGroup(bool skipStatusHandling = false);

    bool deleteL2Nhg(string& key, Consumer& consumer);
    bool updateL2Nhg(string& key, KeyOpFieldsValuesTuple& t, Consumer& consumer);
    bool updateL2NhgVtepIp(string nh_id, string new_vtep_ip);

    void doL2NhgTask(Consumer &consumer);
    void doTask(Consumer &consumer);
};


#endif /* SWSS_L2NHGORCH_H */
