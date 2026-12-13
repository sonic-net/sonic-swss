#pragma once

#include "cbf/cbfnhgorch.h"
#include "protnhg.h"
#include "vector"
#include "portsorch.h"
#include "routeorch.h"

using namespace std;

extern PortsOrch *gPortsOrch;
extern RouteOrch *gRouteOrch;

class NextHopGroupMember : public NhgMember<NextHopKey>
{
public:
    /* Constructors / Assignment operators. */
    NextHopGroupMember(const NextHopKey& nh_key) :
        NhgMember(nh_key) {}

    NextHopGroupMember(NextHopGroupMember&& nhgm) :
        NhgMember(move(nhgm)) {}

    /* Destructor. */
    ~NextHopGroupMember();

    /* Update member's weight and update the SAI attribute as well. */
    bool updateWeight(uint32_t weight);

    /* Sync / Remove. */
    void sync(sai_object_id_t gm_id) override;
    void remove() override;

    /* Getters / Setters. */
    inline uint32_t getWeight() const { return m_key.weight; }
    sai_object_id_t getNhId() const;

    /* Check if the next hop is labeled. */
    inline bool isLabeled() const { return !m_key.label_stack.empty(); }

    /* Convert member's details to string. */
    string to_string() const override
    {
        return m_key.to_string() + ", SAI ID: " + std::to_string(m_gm_id);
    }
};

/*
 * NextHopGroup class representing a next hop group object.
 */
class NextHopGroup : public NhgCommon<NextHopGroupKey, NextHopKey, NextHopGroupMember>
{
public:
    /* Constructors. */
    explicit NextHopGroup(const NextHopGroupKey& key, bool is_temp);

    NextHopGroup(NextHopGroup&& nhg) :
        NhgCommon(move(nhg)), m_is_temp(nhg.m_is_temp), m_is_recursive(nhg.m_is_recursive),
        m_keeps_group_object(nhg.m_keeps_group_object)
    { SWSS_LOG_ENTER(); }

    NextHopGroup& operator=(NextHopGroup&& nhg);

    /* Destructor. */
    virtual ~NextHopGroup() { remove(); }

    /* Sync the group, creating the group's and members SAI IDs. */
    bool sync() override;

    /* Remove the group, reseting the group's and members SAI IDs.  */
    bool remove() override;

    /*
     * Update the group based on a new next hop group key.  This will also
     * perform any sync / remove necessary.
     */
    bool update(const NextHopGroupKey& nhg_key);

    /*
     * True when update(nhg_key) would give the synced group a new SAI ID: a
     * group without a SAI group object uses its one next hop's own ID.
     */
    bool replacesIdOnUpdate(const NextHopGroupKey& nhg_key) const;

    /*
     * True when the group is a SAI group object. A non-recursive group of one
     * next hop is not, unless it shrank to that next hop from several: it then
     * keeps its object, so the routes using it keep their next hop ID.
     */
    inline bool usesGroupObject() const
    {
        return m_is_recursive || m_keeps_group_object || (m_members.size() != 1);
    }

    /* True for a synced, non-recursive group of one next hop that kept its
     * SAI group object when it shrank to that next hop. */
    inline bool keepsGroupObjectForOneNextHop() const
    {
        return isSynced() && !m_is_recursive && !m_is_temp && m_members.size() == 1 && usesGroupObject();
    }

    /* True if sync() can add at least one member: a next hop ID, interface up. */
    bool hasInstallableMember() const;

    /* True if at least one member has a SAI group member object. */
    bool hasSyncedMember() const;

    /* Validate a next hop in the group, syncing it. */
    bool validateNextHop(const NextHopKey& nh_key);

    /* Invalidate a next hop in the group, removing it. */
    bool invalidateNextHop(const NextHopKey& nh_key);

    /* Getters / Setters. */
    inline bool isTemp() const override { return m_is_temp; }

    inline bool isRecursive() const { return m_is_recursive; }

    inline void setRecursive(bool is_recursive) { m_is_recursive = is_recursive; }

    NextHopGroupKey getNhgKey() const override { return m_key; }

    /* Convert NHG's details to a string. */
    std::string to_string() const override
    {
        return m_key.to_string() + ", SAI ID: " + std::to_string(m_id);
    }

private:
    /* Whether the group is temporary or not. */
    bool m_is_temp;

    /* Whether the group is recursive i.e. having other nexthop group(s) as members */
    bool m_is_recursive;

    /* Whether the group stays a SAI group object with one next hop. */
    bool m_keeps_group_object = false;

    /* Add group's members over the SAI API for the given keys. */
    bool syncMembers(const set<NextHopKey>& nh_keys) override;

    /* Create the attributes vector for a next hop group member. */
    vector<sai_attribute_t> createNhgmAttrs(
                                const NextHopGroupMember& nhgm) const override;
};

/*
 * Next Hop Group Orchestrator class that handles NEXTHOP_GROUP_TABLE
 * updates.
 */
class NhgOrch : public NhgOrchCommon<NextHopGroup>
{
public:
    /*
     * Constructor.
     */
    NhgOrch(DBConnector *db, string tableName);

    /* Add a temporary next hop group when resources are exhausted. */
    NextHopGroup createTempNhg(const NextHopGroupKey& nhg_key);

    /* Non-recursive groups of one next hop that kept their SAI group object
     * after shrinking; each holds a group entry a temporary group may wait for. */
    size_t getKeptSingleNextHopGroupCount() const;

    /* Whether a group for nhg_key has to wait for a group entry. When it needs
     * one, a kept group of one next hop gives its group object up first. */
    bool isNhgTableFull(const NextHopGroupKey &nhg_key, bool is_recursive);

    /* Validate / Invalidate a next hop. */
    bool validateNextHop(const NextHopKey& nh_key);
    bool invalidateNextHop(const NextHopKey& nh_key);

    /* Check if the ASIC supports protection NHGs
     * (SAI_NEXT_HOP_GROUP_TYPE_PROTECTION). */
    bool isProtectionSupported();

    /* Check if the ASIC can switch over autonomously, i.e. whether it accepts
     * any object as a SAI_NEXT_HOP_GROUP_MEMBER_ATTR_MONITORED_OBJECT. */
    bool isHwSwitchoverSupported();

    /* The object types the ASIC accepts as a monitored object. This list is
     * authoritative: a type absent from it is rejected without a SAI call.
     * Empty means the ASIC cannot switch over on its own. */
    const set<sai_object_type_t>& getSupportedMonitoredObjectTypes();

    /* Check if the ASIC accepts SAI_NEXT_HOP_GROUP_TYPE_HW_PROTECTION for the
     * standby leg's recursive NHG. This is a backup-group hint only: it says
     * nothing about protection or switchover support, and no protection NHG is
     * ever created with that type. */
    bool isBackupGroupHintSupported();

    /*
     * Protection NHG APIs.
     * MuxOrch is the primary consumer of these for dual-ToR protection
     * switching. Capacity accounting is shared with ECMP NHGs.
     *
     * All createProtNhg overloads are idempotent: re-creating with an
     * existing canonical key is a no-op that returns true. Membership
     * is immutable once created -- callers wishing to change membership
     * must removeProtNhg() first.
     *
     * Return value reflects registration, not full member sync: a group
     * with an unresolved next hop still returns true and self-heals via
     * validateNextHop(); query member state directly (e.g. getProtNhg())
     * if that distinction matters to the caller.
     *
     * Every group is created as SAI_NEXT_HOP_GROUP_TYPE_PROTECTION and starts
     * out SW-driven; attachProtNhgMonitoredObject() hands switchover control
     * to the hardware later. Each overload rejects creation up front if the
     * ASIC does not support protection NHGs (see isProtectionSupported()).
     */

    /* Create a protection NHG as a strict pair: one primary and one standby
     * next hop. Individual NHs are resolved via NeighOrch at sync time.
     * For N:M, give a role a nested NHG with one of the overloads below.
     */
    bool createProtNhg(const string &key,
                       const NextHopKey &primary_nh,
                       const NextHopKey &standby_nh);

    /* Auto-keyed convenience overload -- key is derived from the members. */
    bool createProtNhg(const NextHopKey &primary_nh,
                       const NextHopKey &standby_nh);

    /* Create a protection NHG whose legs are nested NHGs that NhgOrch already
     * holds, named by their APP_DB indices. A group is identified by its
     * index, never by its membership: the two are different key spaces, and
     * several groups may share one membership. Each leg is ref counted for as
     * long as the protection group references it, and neither leg may be
     * temporary or itself recursive, since such a group can be replaced by a
     * different SAI object underneath us.
     */
    bool createProtNhgShared(const string &key,
                             const string &primary_nhg_index,
                             const string &standby_nhg_index);

    /* Auto-keyed convenience overload -- key is derived from the indices. */
    bool createProtNhgShared(const string &primary_nhg_index,
                             const string &standby_nhg_index);

    /* Create a protection NHG that builds a nested NHG for each role and owns
     * it outright. The groups are not registered with NhgOrch, so nothing else
     * can reference, update or replace them, and their SAI IDs are stable for
     * the life of the protection group. Use createProtNhgShared() instead when
     * the legs have to be shared.
     */
    bool createProtNhg(const string &key,
                       const NextHopGroupKey &primary_nhg_key,
                       const NextHopGroupKey &standby_nhg_key);

    /* Auto-keyed convenience overload -- key is derived from the group keys. */
    bool createProtNhg(const NextHopGroupKey &primary_nhg_key,
                       const NextHopGroupKey &standby_nhg_key);

    /* Build the deterministic key for a protection NHG from its members.
     * Membership alone identifies the group: the key carries no type or mode
     * discriminator, so it survives attach/detach of the monitored object. */
    static string buildProtNhgKey(const NextHopKey &primary_nh,
                                  const NextHopKey &standby_nh);
    static string buildProtNhgKey(const NextHopGroupKey &primary_nhg_key,
                                  const NextHopGroupKey &standby_nhg_key);
    static string buildProtNhgSharedKey(const string &primary_nhg_index,
                                        const string &standby_nhg_index);

    /* Remove a protection NHG by key. */
    bool removeProtNhg(const string &key);

    /* Check if a protection NHG exists. */
    bool hasProtNhg(const string &key) const;

    /* Get a const reference to a protection NHG. */
    const ProtNhg& getProtNhg(const string &key) const;

    /* Get the SAI object ID of a protection NHG. */
    sai_object_id_t getProtNhgId(const string &key) const;

    /* Override the leg the hardware picked -- HW-autonomous groups only. */
    bool setProtNhgAdminRole(const string &key,
                             sai_next_hop_group_admin_role_t admin_role);

    /* Trigger switchover from primary to standby -- SW-driven groups only. */
    bool setProtNhgSwitchover(const string &key, bool enable);

    /*
     * Elect who observes for a SW-driven group. With NEIGH_LIVENESS NhgOrch
     * derives the group's role from NeighOrch next hop liveness on every
     * validate/invalidate event and applies it; with NONE (the default) the
     * owner drives setProtNhgSwitchover() itself.
     */
    bool setProtNhgObservationSource(const string &key,
                                     ProtNhgObservationSource source);

    /*
     * Attach a monitored object to a protection NHG member, promoting the
     * group from SW-driven to HW-autonomous. Rejected if the object's type is
     * not in getSupportedMonitoredObjectTypes(); the group is left SW-driven
     * and forwarding is unaffected, since both legs are already programmed.
     */
    bool attachProtNhgMonitoredObject(const string &key,
                                      ProtNhgRole role,
                                      sai_object_id_t monitored_oid);

    /* Convenience form for a group whose legs are individual next hops; a
     * recursive leg has no next hop of its own and must be addressed by role. */
    bool attachProtNhgMonitoredObject(const string &key,
                                      const NextHopKey &nh_key,
                                      sai_object_id_t monitored_oid);

    /* Detach the monitored object, demoting the group back to SW-driven. */
    bool detachProtNhgMonitoredObject(const string &key, ProtNhgRole role);
    bool detachProtNhgMonitoredObject(const string &key,
                                      const NextHopKey &nh_key);

    /* Query the hardware-observed role (active/inactive) of a protection NHG member. */
    bool getProtNhgMemberObservedRole(const string &key,
                                      ProtNhgRole role,
                                      sai_next_hop_group_member_observed_role_t &observed_role) const;
    bool getProtNhgMemberObservedRole(const string &key,
                                      const NextHopKey &nh_key,
                                      sai_next_hop_group_member_observed_role_t &observed_role) const;

    /* Query observed roles for all synced members of a protection NHG. */
    bool getProtNhgAllObservedRoles(
        const string &key,
        map<ProtNhgRole, sai_next_hop_group_member_observed_role_t> &observed_roles) const;

    /* Ref counting for protection NHGs. */
    void incProtNhgRefCount(const string &key);
    void decProtNhgRefCount(const string &key);
    uint32_t getProtNhgRefCount(const string &key) const;

private:
    void doTask(Consumer& consumer) override;

    /* Room for count more next hop groups, ECMP and protection alike. */
    bool hasNhgCapacity(unsigned count) const;

    /* Build a nested NHG for a protection leg to own. Returned even when it
     * could not sync, so its members can resolve later. */
    unique_ptr<NextHopGroup> createOwnedNhg(const NextHopGroupKey &nhg_key,
                                            const string &prot_key,
                                            const char *role);

    /*
     * Re-point the protection members that reference the NHG at nhg_index.
     * Updating a group can replace its SAI object, and a protection member
     * programs the next hop ID it saw at creation, so it has to follow.
     */
    void updateProtNhgMembers(const string &nhg_index);

    /* Sync a freshly built protection NHG and register it under key. */
    bool finalizeProtNhg(const string &key,
                         unique_ptr<ProtNhg> nhg,
                         const string &desc);

    /* Probe the ASIC once for protection-NHG support, hardware switchover
     * support, and the backup-group hint, then publish the results to
     * STATE_DB|SWITCH_CAPABILITY. Subsequent calls are no-ops. */
    void probeProtectionCapabilities();

    /* Read the object types the ASIC accepts as a monitored object. */
    void probeMonitoredObjectTypes();

    /* Serialize m_monitoredObjectTypes for STATE_DB. */
    string monitoredObjectTypesToString() const;

    /* Cached protection-capability probe results. */
    bool m_protCapChecked = false;
    bool m_protectionSupported = false;
    bool m_backupGroupHintSupported = false;
    set<sai_object_type_t> m_monitoredObjectTypes;

    /* Storage for protection NHGs, keyed by a string identifier (e.g., port name). */
    unordered_map<string, NhgEntry<ProtNhg>> m_protNhgs;
    /* Replace a group whose update changes its SAI ID. */
    bool replaceNhg(const string &index, const NextHopGroupKey &nhg_key);
    /* Replace the group at index with nhg, which is not synced yet. */
    bool replaceNhg(const string &index, unique_ptr<NextHopGroup> nhg);

    /* Point the protection and class-based group members that are the NHG
     * at nhg_index at its current SAI ID. False if any could not follow. */
    bool updateNhgFollowers(const string &nhg_index);
};
