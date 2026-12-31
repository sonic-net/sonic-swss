#include <chrono>
#include <random>
#include "nhgorch.h"
#include "neighorch.h"
#include "crmorch.h"
#include "routeorch.h"
#include "srv6orch.h"
#include "switchorch.h"
#include "bulker.h"
#include "logger.h"
#include "swssnet.h"
#include "sai_serialize.h"

extern sai_object_id_t gSwitchId;

extern IntfsOrch *gIntfsOrch;
extern NeighOrch *gNeighOrch;
extern RouteOrch *gRouteOrch;
extern NhgOrch *gNhgOrch;
extern CbfNhgOrch *gCbfNhgOrch;
extern Srv6Orch *gSrv6Orch;
extern SwitchOrch *gSwitchOrch;

extern size_t gMaxBulkSize;

extern sai_next_hop_group_api_t* sai_next_hop_group_api;
extern sai_next_hop_api_t*         sai_next_hop_api;
extern sai_switch_api_t*           sai_switch_api;

NhgOrch::NhgOrch(DBConnector *db, string tableName) : NhgOrchCommon(db, tableName)
{
    SWSS_LOG_ENTER();

    /*
     * Probe once at construction so the protection-NHG capability lands in
     * STATE_DB|SWITCH_CAPABILITY at startup, letting anything that polls for
     * support see it even on a switch where no protection NHG is ever
     * created. SwitchOrch (gSwitchOrch) and gSwitchId are both ready by the
     * time NhgOrch is constructed. The call is a no-op if something later
     * reaches it again (m_protCapChecked guards the probe).
     */
    probeProtectionCapabilities();
}

/*
 * Purpose:     Perform the operations requested by APPL_DB users.
 * Description: Iterate over the untreated operations list and resolve them.
 *              The operations supported are SET and DEL.  If an operation
 *              could not be resolved, it will either remain in the list, or be
 *              removed, depending on the case.
 * Params:      IN  consumer - The cosumer object.
 * Returns:     Nothing.
 */
void NhgOrch::doTask(Consumer& consumer)
{
    SWSS_LOG_ENTER();

    if (!gPortsOrch->allPortsReady())
    {
        return;
    }

    auto it = consumer.m_toSync.begin();

    while (it != consumer.m_toSync.end())
    {
        KeyOpFieldsValuesTuple t = it->second;

        string index = kfvKey(t);
        string op = kfvOp(t);

        bool success = false;
        const auto& nhg_it = m_syncdNextHopGroups.find(index);

        if (op == SET_COMMAND)
        {
            string ips;
            string aliases;
            string weights;
            string mpls_nhs;
            string nhgs;
            bool is_recursive = false;
            string srv6_source;
            bool overlay_nh = false;
            bool srv6_nh = false;

            /* Get group's next hop IPs and aliases */
            for (auto i : kfvFieldsValues(t))
            {
                if (fvField(i) == "nexthop" && fvValue(i) != "")
                    ips = fvValue(i);

                if (fvField(i) == "ifname" && fvValue(i) != "")
                    aliases = fvValue(i);

                if (fvField(i) == "weight" && fvValue(i) != "")
                    weights = fvValue(i);

                if (fvField(i) == "mpls_nh" && fvValue(i) != "")
                    mpls_nhs = fvValue(i);

                if (fvField(i) == "seg_src" && fvValue(i) != "")
                {
                    srv6_source = fvValue(i);
                    srv6_nh = true;
                }

                if (fvField(i) == "nexthop_group" && fvValue(i) != "")
                {
                    nhgs = fvValue(i);
                    is_recursive = true;
                }
            }
            /* A NHG should not have both regular(ip/alias) and recursive fields */
            if (is_recursive && (!ips.empty() || !aliases.empty()))
            {
                SWSS_LOG_ERROR("Nexthop group %s has both regular(ip/alias) and recursive fields", index.c_str());
                it = consumer.m_toSync.erase(it);
                continue;
            }
            /* Split ips and aliases strings into vectors of tokens. */
            vector<string> ipv = tokenize(ips, ',');
            vector<string> alsv = tokenize(aliases, ',');
            vector<string> mpls_nhv = tokenize(mpls_nhs, ',');
            vector<string> nhgv = tokenize(nhgs, NHG_DELIMITER);
            vector<string> srv6_srcv = tokenize(srv6_source, ',');

            /* Create the next hop group key. */
            string nhg_str;
            NextHopGroupKey nhg_key;

            /* Keeps track of any non-existing member of a recursive nexthop group */
            bool non_existent_member = false;

            if (is_recursive)
            {
                SWSS_LOG_INFO("Adding recursive nexthop group %s with %s", index.c_str(), nhgs.c_str());

                /* Reset the "nexthop_group" field and update it with only the existing members */
                nhgs = "";

                /* Check if any of the members are a recursive or temporary nexthop group */
                bool invalid_member = false;

                for (auto& nhgm : nhgv)
                {
                    const auto& nhgm_it = m_syncdNextHopGroups.find(nhgm);
                    if (nhgm_it == m_syncdNextHopGroups.end())
                    {
                        SWSS_LOG_INFO("Member nexthop group %s in parent nhg %s not ready",
                                nhgm.c_str(), index.c_str());

                        non_existent_member = true;
                        continue;
                    }
                    if ((nhgm_it->second.nhg) &&
                        (nhgm_it->second.nhg->isRecursive() || nhgm_it->second.nhg->isTemp()))
                    {
                        SWSS_LOG_ERROR("Invalid member nexthop group %s in parent nhg %s",
                                nhgm.c_str(), index.c_str());

                        invalid_member = true;
                        break;
                    }
                    /* Keep only the members which exist in the local cache */
                    if (nhgs.empty())
                        nhgs = nhgm;
                    else
                        nhgs += NHG_DELIMITER + nhgm;
                }
                if (invalid_member)
                {
                    it = consumer.m_toSync.erase(it);
                    continue;
                }
                /* If no members are present */
                if (nhgs.empty())
                {
                    it++;
                    continue;
                }

                /* Form nexthopgroup key with the nexthopgroup keys of available members */
                nhgv = tokenize(nhgs, NHG_DELIMITER);

                bool nhg_mismatch = false;
                for (uint32_t i = 0; i < nhgv.size(); i++)
                {
                    auto k = m_syncdNextHopGroups.at(nhgv[i]).nhg->getKey();
                    if (i)
                    {
                        if (k.is_srv6_nexthop() != srv6_nh || k.is_overlay_nexthop() != overlay_nh)
                        {
                            SWSS_LOG_ERROR("Inconsistent nexthop group type between %s and %s",
                                m_syncdNextHopGroups.at(nhgv[0]).nhg->getKey().to_string().c_str(),
                                k.to_string().c_str());
                            nhg_mismatch = true;
                            break;
                        }
                        nhg_str += NHG_DELIMITER;
                    }
                    else
                    {
                        srv6_nh = k.is_srv6_nexthop();
                        overlay_nh = k.is_overlay_nexthop();
                    }

                    nhg_str += m_syncdNextHopGroups.at(nhgv[i]).nhg->getKey().to_string();
                }

                if (nhg_mismatch)
                {
                    it = consumer.m_toSync.erase(it);
                    continue;
                }

                if (srv6_nh)
                    nhg_key = NextHopGroupKey(nhg_str, overlay_nh, srv6_nh);
                else
                    nhg_key = NextHopGroupKey(nhg_str, weights);
            }
            else
            {
                if (srv6_nh)
                {
                    if (ipv.size() != srv6_srcv.size())
                    {
                        SWSS_LOG_ERROR("inconsistent number of endpoints and srv6_srcs.");
                        it = consumer.m_toSync.erase(it);
                        continue;
                    }
                    for (uint32_t i = 0; i < ipv.size(); i++)
                    {
                        if (i) nhg_str += NHG_DELIMITER;
                        nhg_str += ipv[i] + NH_DELIMITER;       // ip address
                        nhg_str += NH_DELIMITER;                // srv6 segment
                        nhg_str += srv6_srcv[i] + NH_DELIMITER; // srv6 source
                        nhg_str += NH_DELIMITER;                // srv6 vpn sid
                    }
                    nhg_key = NextHopGroupKey(nhg_str, overlay_nh, srv6_nh);
                }
                else
                {
                    for (uint32_t i = 0; i < ipv.size(); i++)
                    {
                        if (i) nhg_str += NHG_DELIMITER;
                        if (!mpls_nhv.empty() && mpls_nhv[i] != "na")
                        {
                            nhg_str += mpls_nhv[i] + LABELSTACK_DELIMITER;
                        }
                        nhg_str += ipv[i] + NH_DELIMITER + alsv[i];
                    }
                    nhg_key = NextHopGroupKey(nhg_str, weights);
                }
            }

            /* If the group does not exist, create one. */
            if (nhg_it == m_syncdNextHopGroups.end())
            {
                SWSS_LOG_INFO("Create nexthop group %s with %s", index.c_str(), nhg_str.c_str());

                /*
                * If we've reached the NHG limit, we're going to create a temporary
                * group, represented by one of it's NH only until we have
                * enough resources to sync the whole group.  The item is going
                * to be kept in the sync list so we keep trying to create the
                * actual group when there are enough resources.
                */
                if (isNhgTableFull(nhg_key, is_recursive))
                {
                    SWSS_LOG_DEBUG("Next hop group count reached its limit.");

                    // don't create temp nhg for srv6
                    if (nhg_key.is_srv6_nexthop())
                    {
                        ++it;
                        continue;
                    }

                    try
                    {
                        auto nhg = std::make_unique<NextHopGroup>(createTempNhg(nhg_key));
                        if (nhg->sync())
                        {
                            m_syncdNextHopGroups.emplace(index, NhgEntry<NextHopGroup>(std::move(nhg)));

                            /* Logged once per group that has to start as a temporary one. */
                            SWSS_LOG_NOTICE("Next hop group table is full (%u): group %s is temporary, "
                                            "%zu groups of one next hop hold a group object",
                                            gRouteOrch->getMaxNhgCount(), index.c_str(),
                                            getKeptSingleNextHopGroupCount());
                        }
                        else
                        {
                            SWSS_LOG_INFO("Failed to sync temporary NHG %s with %s",
                                index.c_str(),
                                nhg_key.to_string().c_str());
                        }
                    }
                    catch (const std::exception& e)
                    {
                        SWSS_LOG_INFO("Got exception: %s while adding temp group %s",
                            e.what(),
                            nhg_key.to_string().c_str());
                    }
                }
                else
                {
                    auto nhg = std::make_unique<NextHopGroup>(nhg_key, false);

                    /* 
                    * Mark the nexthop group as recursive so as to create a
                    * nexthop group object even if it has just one available path
                    */
                    nhg->setRecursive(is_recursive);

                    success = nhg->sync();
                    if (success)
                    {
                        /* Keep the msg in loop if any member path is not available yet */
                        if (is_recursive && non_existent_member)
                        {
                            success = false;
                        }
                        m_syncdNextHopGroups.emplace(index, NhgEntry<NextHopGroup>(std::move(nhg)));
                    }
                }
            }
            /* If the group exists, update it. */
            else
            {
                SWSS_LOG_INFO("Update nexthop group %s with %s", index.c_str(), nhg_str.c_str());

                const auto& nhg_ptr = nhg_it->second.nhg;

                /*
                 * If the update would mandate promoting a temporary next hop
                 * group to a multiple next hops group and we do not have the
                 * resources yet, we have to skip it until we have enough
                 * resources.
                 */
                if (nhg_ptr->isTemp() && isNhgTableFull(nhg_key, is_recursive))
                {
                    /*
                     * If the group was updated in such way that the previously
                     * chosen next hop does not represent the new group key,
                     * update the temporary group to choose a new next hop from
                     * the new key.  Otherwise, this will be a no-op as we have
                     * to wait for resources in order to promote the group.
                     */
                    if (!nhg_key.contains(nhg_ptr->getKey()))
                    {
                        try
                        {
                            /*
                             * The temporary group takes another next hop, and
                             * with it another SAI ID: what uses the index is
                             * moved over before the old next hop is released.
                             */
                            if (!replaceNhg(index, std::make_unique<NextHopGroup>(createTempNhg(nhg_key))))
                            {
                                SWSS_LOG_INFO("Temp NHG %s not updated with %s yet",
                                  index.c_str(),
                                  nhg_key.to_string().c_str());
                            }
                        }
                        catch (const std::exception& e)
                        {
                            SWSS_LOG_INFO("Got exception: %s while adding temp group %s",
                                e.what(),
                                nhg_key.to_string().c_str());
                        }
                    }
                }
                /*
                 * If the group is temporary but can now be promoted, create and sync a new group for
                 * the desired next hops.
                 */
                else if (nhg_ptr->isTemp())
                {
                    /*
                     * The new group replaces the temporary one under the
                     * index. What uses the index is moved over before the
                     * temporary group's next hop is released.
                     */
                    success = replaceNhg(index, nhg_key);
                }
                /* Common update, when all the requirements are met. */
                else
                {
                    if (nhg_ptr->replacesIdOnUpdate(nhg_key))
                    {
                        success = replaceNhg(index, nhg_key);
                    }
                    else
                    {
                        success = nhg_ptr->update(nhg_key);
                    }

                    if (success)
                    {
                        updateProtNhgMembers(index);
                    }

                    /* Keep the msg in loop if any member path is not available yet */
                    if (is_recursive && non_existent_member)
                    {
                        success = false;
                    }
                }
            }
        }
        else if (op == DEL_COMMAND)
        {
            /*
             * If there is a pending SET after this DEL operation, skip the
             * DEL operation to perform the update instead.  Otherwise, in the
             * scenario where the DEL operation may be blocked by the ref
             * counter, we'd end up deleting the object after the SET operation
             * is performed, which would not reflect the desired state of the
             * object.
             */
            if (consumer.m_toSync.count(it->first) > 1)
            {
                success = true;
            }
            /* If the group does not exist, do nothing. */
            else if (nhg_it == m_syncdNextHopGroups.end())
            {
                SWSS_LOG_INFO("Unable to find group with key %s to remove", index.c_str());
                /* Mark the operation as successful to consume it. */
                success = true;
            }
            /* If the group does exist, but it's still referenced, skip. */
            else if (nhg_it->second.ref_count > 0)
            {
                SWSS_LOG_INFO("Unable to remove group %s which is referenced", index.c_str());
            }
            /* Else, if the group is no more referenced, remove it. */
            else
            {
                const auto& nhg = nhg_it->second.nhg;

                success = nhg->remove();

                if (success)
                {
                    m_syncdNextHopGroups.erase(nhg_it);
                }
            }
        }
        else
        {
            SWSS_LOG_ERROR("Unknown operation type %s\n", op.c_str());
            /* Mark the operation as successful to consume it. */
            success = true;
        }

        /* Depending on the operation success, consume it or skip it. */
        if (success)
        {
            it = consumer.m_toSync.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

/*
 * Purpose:     Validate a next hop for any groups that contains it.
 * Description: Iterate over all next hop groups and validate the next hop in
 *              those who contain it.
 * Params:      IN  nh_key - The next hop to validate.
 * Returns:     true, if the next hop was successfully validated in all
 *              containing groups;
 *              false, otherwise.
 */
bool NhgOrch::validateNextHop(const NextHopKey& nh_key)
{
    SWSS_LOG_ENTER();

    bool success = true;

    /*
     * Iterate through all groups and validate the next hop in those who
     * contain it.
     */
    for (auto& it : m_syncdNextHopGroups)
    {
        auto& nhg = it.second.nhg;

        if (nhg->hasMember(nh_key))
        {
            /*
             * If sync fails, stop iterating, as we expect it to be due to a
             * reason for which any other future validations will fail too.
             */
            if (!nhg->validateNextHop(nh_key))
            {
                SWSS_LOG_ERROR("Failed to validate next hop %s in group %s",
                                nh_key.to_string().c_str(),
                                it.first.c_str());
                success = false;
                break;
            }
        }
    }

    /*
     * Also validate the next hop in any protection groups containing it.  This
     * is what completes deferred member resolution: a protection NHG may be
     * created before its next hops resolve, and its members stay unsynced until
     * the next hop turns up here.
     */
    for (auto& it : m_protNhgs)
    {
        auto& nhg = it.second.nhg;

        /* Members are keyed by role, so there is no membership test to make
         * here: the group decides for itself which of its members, if any,
         * this next hop unblocks. Each group is independent, so a failure in
         * one must not skip the rest: log-and-continue. */
        if (!nhg->validateNextHop(nh_key))
        {
            SWSS_LOG_ERROR("Failed to validate next hop %s in protection group %s",
                            nh_key.to_string().c_str(),
                            it.first.c_str());
            success = false;
        }

        /* Switchback for a group that elected NeighOrch liveness as its
         * observation source; a no-op for every other group. */
        if (!nhg->updateSwitchoverState())
        {
            SWSS_LOG_WARN("Failed to update switchover state for protection NHG %s",
                          it.first.c_str());
        }
    }

    return success;
}

/*
 * Purpose:     Invalidate a next hop for any groups containing it.
 * Description: Iterate through the next hop groups and remove the next hop
 *              from those that contain it.
 * Params:      IN  nh_key - The next hop to invalidate.
 * Returns:     true, if the next hop was successfully invalidatedd from all
 *              containing groups;
 *              false, otherwise.
 */
bool NhgOrch::invalidateNextHop(const NextHopKey& nh_key)
{
    SWSS_LOG_ENTER();

    bool success = true;

    /*
     * Iterate through all groups and invalidate the next hop from those who
     * contain it.
     */
    for (auto& it : m_syncdNextHopGroups)
    {
        auto& nhg = it.second.nhg;

        if (nhg->hasMember(nh_key))
        {
            /* If the remove fails, stop iterating. */
            if (!nhg->invalidateNextHop(nh_key))
            {
                SWSS_LOG_WARN("Failed to invalidate next hop %s from group %s",
                                nh_key.to_string().c_str(),
                                it.first.c_str());
                success = false;
                break;
            }
        }
    }

    /*
     * Protection NHGs keep both legs programmed and switch over rather than
     * dropping a member, so no outer member is removed here. Switching is the
     * owner's decision: applied with SAI_NEXT_HOP_GROUP_ATTR_SET_SWITCHOVER,
     * left to the hardware via the monitored object, or -- for a group whose
     * owner elected NeighOrch liveness as its observation source -- derived
     * here from this event. Groups are independent: log-and-continue.
     */
    for (auto& it : m_protNhgs)
    {
        if (!it.second.nhg->handleNextHopDown(nh_key))
        {
            SWSS_LOG_WARN("Failed to handle next hop %s going down in protection "
                          "group %s", nh_key.to_string().c_str(), it.first.c_str());
            success = false;
        }
    }

    return success;
}

/*
 * Purpose:     Get the next hop ID of the member.
 * Description: Get the SAI ID of the next hop from NeighOrch.
 * Params:      None.
 * Returns:     The SAI ID of the next hop, or SAI_NULL_OBJECT_ID if the next
 *              hop is not valid.
 */
sai_object_id_t NextHopGroupMember::getNhId() const
{
    SWSS_LOG_ENTER();

    sai_object_id_t nh_id = SAI_NULL_OBJECT_ID;

    if (m_key.isIntfNextHop())
    {
        nh_id = gIntfsOrch->getRouterIntfsId(m_key.alias);
    }
    else if (gNeighOrch->hasNextHop(m_key))
    {
        nh_id = gNeighOrch->getNextHopId(m_key);
        if (m_key.isSrv6NextHop())
        {
            SWSS_LOG_INFO("Single NH: create srv6 nexthop %s", m_key.to_string(false, true).c_str());
            if (!gSrv6Orch->createSrv6NexthopWithoutVpn(m_key, nh_id))
            {
                SWSS_LOG_ERROR("Failed to create SRv6 nexthop %s", m_key.to_string(false, true).c_str());
            }
        }
    }
    /*
     * If the next hop is labeled and the IP next hop exists, create the
     * labeled one over NeighOrch as it doesn't know about these next hops.
     * We don't do this in the constructor as the IP next hop may be added
     * after the object is created and would never create the labeled next hop
     * afterwards.
     */
    else if (isLabeled() && gNeighOrch->isNeighborResolved(m_key))
    {
        NeighborContext ctx = NeighborContext(m_key);
        if (gNeighOrch->addNextHop(ctx))
        {
            nh_id = gNeighOrch->getNextHopId(m_key);
        }
    }
    else
    {
        if (m_key.isSrv6NextHop())
        {
            SWSS_LOG_INFO("Single NH: create srv6 nexthop %s", m_key.to_string(false, true).c_str());
            if (!gSrv6Orch->createSrv6NexthopWithoutVpn(m_key, nh_id))
            {
                SWSS_LOG_ERROR("Failed to create SRv6 nexthop %s", m_key.to_string(false, true).c_str());
            }
        }
        else
        {
            SWSS_LOG_INFO("Failed to get next hop %s, resolving neighbor",
                m_key.to_string().c_str());
            gNeighOrch->resolveNeighbor(m_key);
        }
    }

    return nh_id;
}

/*
 * Purpose:     Update the weight of a member.
 * Description: Set the new member's weight and if the member is synced, update
 *              the SAI attribute as well.
 * Params:      IN  weight - The weight of the next hop group member.
 * Returns:     true, if the operation was successful;
 *              false, otherwise.
 */
bool NextHopGroupMember::updateWeight(uint32_t weight)
{
    SWSS_LOG_ENTER();

    bool success = true;

    m_key.weight = weight;

    if (isSynced())
    {
        sai_attribute_t nhgm_attr;
        nhgm_attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_WEIGHT;
        nhgm_attr.value.s32 = m_key.weight;

        sai_status_t status = sai_next_hop_group_api->set_next_hop_group_member_attribute(m_gm_id, &nhgm_attr);
        success = status == SAI_STATUS_SUCCESS;
    }

    return success;
}

/*
 * Purpose:     Sync the group member with the given group member ID.
 * Description: Set the group member's SAI ID to the the one given and
 *              increment the appropriate ref counters.
 * Params:      IN  gm_id - The group member SAI ID to set.
 * Returns:     Nothing.
 */
void NextHopGroupMember::sync(sai_object_id_t gm_id)
{
    SWSS_LOG_ENTER();

    NhgMember::sync(gm_id);
    gNeighOrch->increaseNextHopRefCount(m_key);
}

/*
 * Purpose:     Remove the group member, resetting it's SAI ID.
 * Description: Reset the group member's SAI ID and decrement the appropriate
 *              ref counters.
 * Params:      None.
 * Returns:     Nothing.
 */
void NextHopGroupMember::remove()
{
    SWSS_LOG_ENTER();

    NhgMember::remove();
    gNeighOrch->decreaseNextHopRefCount(m_key);
}

/*
 * Purpose:     Destructor.
 * Description: Assert the group member is removed and remove the labeled
 *              next hop from NeighOrch if it is unreferenced.
 * Params:      None.
 * Returns:     Nothing.
 */
NextHopGroupMember::~NextHopGroupMember()
{
    SWSS_LOG_ENTER();

    if (m_key.isSrv6NextHop() && gNeighOrch->hasNextHop(m_key) &&
                !gNeighOrch->getNextHopRefCount(m_key))
    {
        if (!gSrv6Orch->removeSrv6NexthopWithoutVpn(m_key))
        {
            SWSS_LOG_ERROR("SRv6 Nexthop %s delete failed", m_key.to_string(false, true).c_str());
        }
    }
    /*
     * If the labeled next hop is unreferenced, remove it from NeighOrch as
     * NhgOrch and RouteOrch are the ones controlling it's lifetime.  They both
     * watch over these labeled next hops, so it doesn't matter who created
     * them as they're both doing the same checks before removing a labeled
     * next hop.
     */
    else if (isLabeled() &&
        gNeighOrch->hasNextHop(m_key) &&
        (gNeighOrch->getNextHopRefCount(m_key) == 0))
    {
        gNeighOrch->removeMplsNextHop(m_key);
    }
}

/*
 * Purpose:     Constructor.
 * Description: Initialize the group's members based on the next hop group key.
 * Params:      IN  key - The next hop group's key.
 * Returns:     Nothing.
 */
NextHopGroup::NextHopGroup(const NextHopGroupKey& key, bool is_temp) : NhgCommon(key), m_is_temp(is_temp), m_is_recursive(false)
{
    SWSS_LOG_ENTER();

    /* Parse the key and create the members. */
    for (const auto& it : m_key.getNextHops())
    {
        m_members.emplace(it, NextHopGroupMember(it));
    }
}

/*
 * Purpose:     Move assignment operator.
 * Description: Perform member-wise swap.
 * Params:      IN  nhg - The rvalue object to swap with.
 * Returns:     Referene to this object.
 */
NextHopGroup& NextHopGroup::operator=(NextHopGroup&& nhg)
{
    SWSS_LOG_ENTER();

    m_is_temp = nhg.m_is_temp;
    m_is_recursive = nhg.m_is_recursive;
    /* Swapped, as NhgCommon swaps the SAI state: nhg releases what this held. */
    std::swap(m_keeps_group_object, nhg.m_keeps_group_object);

    NhgCommon::operator=(std::move(nhg));

    return *this;
}

/*
 * Purpose:     Sync a next hop group.
 * Description: Fill in the NHG ID.  If the group contains only one NH, this ID
 *              will be the SAI ID of the next hop that NeighOrch owns.  If it
 *              has more than one NH, create a group over the SAI API and then
 *              add it's members.
 * Params:      None.
 * Returns:     true, if the operation was successful;
 *              false, otherwise.
 */
bool NextHopGroup::sync()
{
    SWSS_LOG_ENTER();

    /* If the group is already synced, exit. */
    if (isSynced())
    {
        return true;
    }

    /* Without a group object, the group ID will be the only member's NH ID */
    if (!usesGroupObject())
    {
        const NextHopGroupMember& nhgm = m_members.begin()->second;
        sai_object_id_t nhid = nhgm.getNhId();

        if (nhid == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_WARN("Next hop %s is not synced", nhgm.getKey().to_string().c_str());
            return false;
        }
        else
        {
            m_id = nhid;

            auto nh_key = nhgm.getKey();
            if (nh_key.isIntfNextHop())
                gIntfsOrch->increaseRouterIntfsRefCount(nh_key.alias);
            else
                gNeighOrch->increaseNextHopRefCount(nh_key);
        }
    }
    else
    {
        /* Assert the group is not empty. */
        assert(!m_members.empty());

        /* Create the group over SAI. */
        sai_attribute_t nhg_attr;
        vector<sai_attribute_t> nhg_attrs;

        nhg_attr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
        nhg_attr.value.s32 = SAI_NEXT_HOP_GROUP_TYPE_ECMP;
        nhg_attrs.push_back(nhg_attr);

        sai_status_t status = sai_next_hop_group_api->create_next_hop_group(
                                                    &m_id,
                                                    gSwitchId,
                                                    (uint32_t)nhg_attrs.size(),
                                                    nhg_attrs.data());

        /* If the operation fails, exit. */
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to create next hop group %s, rv:%d",
                            m_key.to_string().c_str(), status);

            task_process_status handle_status = handleSaiCreateStatus(SAI_API_NEXT_HOP_GROUP, status);
            if (handle_status != task_success)
            {
                return parseHandleSaiStatusFailure(handle_status);
            }
        }

        /* Increment the amount of programmed next hop groups. */
        gCrmOrch->incCrmResUsedCounter(CrmResourceType::CRM_NEXTHOP_GROUP);

        /* Increment the number of synced NHGs. */
        ++m_syncdCount;

        /*
        * Try creating the next hop group's members over SAI.
        */
        if (!syncMembers(m_key.getNextHops()))
        {
            SWSS_LOG_WARN("Failed to create next hop members of group %s",
                            to_string().c_str());
            return false;
        }
    }

    return true;
}

size_t NhgOrch::getKeptSingleNextHopGroupCount() const
{
    SWSS_LOG_ENTER();

    size_t count = 0;

    for (const auto &it : m_syncdNextHopGroups)
    {
        if (it.second.nhg->keepsGroupObjectForOneNextHop())
        {
            count++;
        }
    }

    return count;
}

/*
 * Purpose:     Tell whether a group for nhg_key has to wait for a group entry.
 * Description: A group that shrank to one next hop keeps its SAI group object.
 *              When the table is full and the new group needs a group object,
 *              one such group is replaced by its next hop first, which frees
 *              its entry. Groups no route uses go first: they need no route
 *              move. A group of one next hop needs no group object; the table
 *              being full is reported for it as before.
 * Params:      IN  nhg_key      - The key of the group to create or promote.
 *              IN  is_recursive - Whether that group is recursive.
 * Returns:     true, if the table is full;
 *              false, if there is room for one more group object.
 */
bool NhgOrch::isNhgTableFull(const NextHopGroupKey &nhg_key, bool is_recursive)
{
    SWSS_LOG_ENTER();

    auto full = []() {
        return gRouteOrch->getNhgCount() + NextHopGroup::getSyncedCount() >= gRouteOrch->getMaxNhgCount();
    };

    if (!full())
    {
        return false;
    }

    if (nhg_key.getSize() <= 1 && !is_recursive)
    {
        return true;
    }

    /* A group that could not be synced yet would not use the freed entry. */
    bool installable = false;
    for (const auto &nh : nhg_key.getNextHops())
    {
        NextHopKey ip_nh(nh.ip_address, nh.alias);
        if (gNeighOrch->isNeighborResolved(ip_nh) && !gNeighOrch->isNextHopFlagSet(ip_nh, NHFLAGS_IFDOWN))
        {
            installable = true;
            break;
        }
    }
    if (!installable)
    {
        return true;
    }

    vector<string> kept;
    size_t unused = 0;
    for (const auto &it : m_syncdNextHopGroups)
    {
        if (!it.second.nhg->keepsGroupObjectForOneNextHop())
        {
            continue;
        }

        kept.push_back(it.first);
        if (it.second.ref_count == 0)
        {
            std::swap(kept[unused++], kept.back());
        }
    }

    for (const auto &index : kept)
    {
        const NextHopGroupKey kept_key = m_syncdNextHopGroups.at(index).nhg->getKey();

        /* false can also mean replaced, but not complete. */
        if (!replaceNhg(index, kept_key) && m_syncdNextHopGroups.at(index).nhg->usesGroupObject())
        {
            SWSS_LOG_INFO("Next hop group %s cannot give up its group object for %s yet",
                          index.c_str(), kept_key.to_string().c_str());
            continue;
        }

        SWSS_LOG_NOTICE("Next hop group table is full (%u): group %s of one next hop %s gave up its "
                        "group object for %s",
                        gRouteOrch->getMaxNhgCount(), index.c_str(), kept_key.to_string().c_str(),
                        nhg_key.to_string().c_str());

        return full();
    }

    return true;
}

/*
 * Purpose:     Create a temporary next hop group when resources are exhausted.
 * Description: Choose one member to represent the group and create a group
 *              with only that next hop as a member.  Any object referencing
 *              the SAI ID of a temporary group should keep querying NhgOrch in
 *              case the group is updated, as it's SAI ID will change at that
 *              point.
 * Params:      IN  index   - The CP index of the next hop group.
 * Returns:     The created temporary next hop group.
 */
NextHopGroup NhgOrch::createTempNhg(const NextHopGroupKey& nhg_key)
{
    SWSS_LOG_ENTER();

    /* Get a list of all valid next hops in the group. */
    std::list<NextHopKey> valid_nhs;

    for (const auto& nh_key : nhg_key.getNextHops())
    {
        /*
         * Check if the IP next hop exists.  We check for the IP next hop as
         * the group might contain labeled NHs which we should create if their
         * IP next hop does exist.
         */
        if (gNeighOrch->isNeighborResolved(nh_key))
        {
            valid_nhs.push_back(nh_key);
        }
    }

    /* If there is no valid member, exit. */
    if (valid_nhs.empty())
    {
        SWSS_LOG_INFO("There is no valid NH to sync temporary group %s",
                        nhg_key.to_string().c_str());
        throw std::logic_error("No valid NH in the key");
    }

    /* Randomly select the valid NH to represent the group using a robust RNG. */
    static thread_local std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<size_t> dist(0, valid_nhs.size() - 1);
    auto it = valid_nhs.begin();
    std::advance(it, dist(rng));

    /* Create the temporary group. */
    NextHopGroup nhg(NextHopGroupKey(it->to_string()), true);

    return nhg;
}

/*
 * Purpose:     Update a group whose SAI ID changes with the update.
 * Description: Routes and label routes point at the group's SAI ID directly,
 *              and a group of one next hop shares its next hop's ID, holding a
 *              next hop reference in NeighOrch in its place. The new group is
 *              created, and the routes and the protection and class-based
 *              group members that use the index are moved to it before the
 *              old one is released, so nothing is left on an object that
 *              orchagent no longer counts.
 * Params:      IN  index   - The CP index of the next hop group.
 *              IN  nhg_key - The new next hop group key (or nhg, the new
 *                            group, not synced yet).
 * Returns:     true, if the group was replaced;
 *              false, otherwise (the old group stays in place).
 */
bool NhgOrch::replaceNhg(const string &index, const NextHopGroupKey &nhg_key)
{
    SWSS_LOG_ENTER();

    return replaceNhg(index, std::make_unique<NextHopGroup>(nhg_key, false));
}

bool NhgOrch::replaceNhg(const string &index, unique_ptr<NextHopGroup> nhg)
{
    SWSS_LOG_ENTER();

    const NextHopGroupKey nhg_key = nhg->getKey();
    auto &entry = m_syncdNextHopGroups.at(index);
    sai_object_id_t old_id = entry.nhg->getId();

    /*
     * sync() creates the SAI group of several next hops even when none of its
     * members can be added, and an empty group would blackhole the routes. The
     * old group stays until a retry finds a member to add. A group whose SAI
     * object and some members exist still replaces the old one; the retried
     * SET adds the missing members through update().
     */
    bool multi = nhg_key.getSize() > 1;
    if (multi && !nhg->hasInstallableMember())
    {
        SWSS_LOG_INFO("Next hop group %s: no member of %s can be added yet, replacement deferred",
                      index.c_str(), nhg_key.to_string().c_str());
        return false;
    }

    bool complete = nhg->sync();
    if (!nhg->isSynced() || (multi && !nhg->hasSyncedMember()))
    {
        SWSS_LOG_INFO("Failed to sync the replacement of next hop group %s with %s",
                      index.c_str(), nhg_key.to_string().c_str());
        return false;
    }

    sai_object_id_t new_id = nhg->getId();
    long long move_ms = 0;
    if (new_id != old_id && entry.ref_count > 0)
    {
        auto move_start = std::chrono::steady_clock::now();
        if (!gRouteOrch->moveNhgIndexRoutes(index, new_id))
        {
            /* Put the routes that did move back; the new group goes on return. */
            if (!gRouteOrch->moveNhgIndexRoutes(index, old_id))
            {
                SWSS_LOG_ERROR("Next hop group %s: rollback to 0x%" PRIx64 " incomplete, routes stay on "
                               "0x%" PRIx64 " until the retried update moves them",
                               index.c_str(), old_id, new_id);
            }
            return false;
        }
        move_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - move_start).count();
    }

    /*
     * Protection and class-based group members program the group's SAI ID
     * themselves: they follow it before the old group, which nhg holds from
     * here, is released on return.
     */
    entry.nhg.swap(nhg);
    if (new_id != old_id && !updateNhgFollowers(index))
    {
        entry.nhg.swap(nhg);
        bool restored = updateNhgFollowers(index);
        if (entry.ref_count > 0 && !gRouteOrch->moveNhgIndexRoutes(index, old_id))
        {
            restored = false;
        }
        if (!restored)
        {
            SWSS_LOG_ERROR("Next hop group %s: rollback to 0x%" PRIx64 " incomplete, routes or "
                           "group members stay on 0x%" PRIx64 " until the retried update moves them",
                           index.c_str(), old_id, new_id);
        }
        return false;
    }

    if (new_id != old_id && entry.ref_count > 0)
    {
        SWSS_LOG_NOTICE("Next hop group %s replaced: 0x%" PRIx64 " -> 0x%" PRIx64 " for %s, "
                        "routes moved in %lld ms",
                        index.c_str(), old_id, new_id, nhg_key.to_string().c_str(), move_ms);
    }
    else if (new_id != old_id)
    {
        SWSS_LOG_INFO("Next hop group %s replaced: 0x%" PRIx64 " -> 0x%" PRIx64 " for %s",
                      index.c_str(), old_id, new_id, nhg_key.to_string().c_str());
    }

    return complete;
}

bool NhgOrch::updateNhgFollowers(const string &nhg_index)
{
    SWSS_LOG_ENTER();

    bool success = true;

    for (auto &it : m_protNhgs)
    {
        if (!it.second.nhg->updateSharedMember(nhg_index))
        {
            SWSS_LOG_ERROR("Failed to update protection NHG %s after NHG %s "
                           "changed", it.first.c_str(), nhg_index.c_str());
            success = false;
        }
    }

    /* Not created in every unit test. */
    if (gCbfNhgOrch && !gCbfNhgOrch->updateNhgMembers(nhg_index))
    {
        success = false;
    }

    return success;
}

/*
 * Purpose:     Remove the next hop group.
 * Description: Reset the group's SAI ID.  If the group has more than one
 *              members, remove the members and the group.
 * Params:      None.
 * Returns:     true, if the operation was successful;
 *              false, otherwise
 */
bool NextHopGroup::remove()
{
    SWSS_LOG_ENTER();

    if (!isSynced())
    {
        return true;
    }
    //  If the group is temporary or has no group object, update the neigh or rif ref-count and reset the ID.
    if (m_is_temp || !usesGroupObject())
    {
        const NextHopGroupMember& nhgm = m_members.begin()->second;
        auto nh_key = nhgm.getKey();
        if (nh_key.isIntfNextHop())
            gIntfsOrch->decreaseRouterIntfsRefCount(nh_key.alias);
        else
            gNeighOrch->decreaseNextHopRefCount(nh_key);

        m_id = SAI_NULL_OBJECT_ID;
        return true;
    }

    return NhgCommon::remove();
}

/*
 * Purpose:     Sync the given next hop group's members over the SAI API.
 * Description: Iterate over the given members and sync them.  If the member
 *              is already synced, we skip it.  If any of the next hops isn't
 *              already synced by the neighOrch, this will fail.  Any next hop
 *              which has the neighbor interface down will be skipped.
 * Params:      IN  nh_keys - The next hop keys of the members to sync.
 * Returns:     true, if the members were added succesfully;
 *              false, otherwise.
 */
bool NextHopGroup::syncMembers(const std::set<NextHopKey>& nh_keys)
{
    SWSS_LOG_ENTER();

    /* This method should not be called for single-membered non-recursive nexthop groups */
    assert(usesGroupObject());

    ObjectBulker<sai_next_hop_group_api_t> nextHopGroupMemberBulker(sai_next_hop_group_api, gSwitchId, gMaxBulkSize);

    /*
     * Iterate over the given next hops.
     * If the group member is already synced, skip it.
     * If any next hop is not synced, thus neighOrch doesn't have it, stop
     * immediately.
     * If a next hop's interface is down, skip it from being synced.
     */
    std::map<NextHopKey, sai_object_id_t> syncingMembers;

    bool success = true;
    for (const auto& nh_key : nh_keys)
    {
        NextHopGroupMember& nhgm = m_members.at(nh_key);

        /* If the member is already synced, continue. */
        if (nhgm.isSynced())
        {
            continue;
        }

        /*
         * If the next hop doesn't exist, stop from syncing the members.
         */
        if (nhgm.getNhId() == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_WARN("Failed to get next hop %s in group %s",
                        nhgm.to_string().c_str(), to_string().c_str());
            success = false;
            continue;
        }

        /*
         * getNhId() may create the next hop over NeighOrch, whose
         * addNextHop() calls NhgOrch::validateNextHop() and reenters this
         * group, syncing this member.  Re-check, as creating a member for an
         * already-synced key would leak a duplicate SAI member that m_members
         * does not track and this group can never remove.
         */
        if (nhgm.isSynced())
        {
            continue;
        }

        /* If the neighbor's interface is down, skip from being syncd. */
        if (gNeighOrch->isNextHopFlagSet(nh_key, NHFLAGS_IFDOWN))
        {
            SWSS_LOG_WARN("Skip next hop %s in group %s, interface is down",
                        nh_key.to_string().c_str(), to_string().c_str());
            continue;
        }

        /* Create the next hop group member's attributes and fill them. */
        vector<sai_attribute_t> nhgm_attrs = createNhgmAttrs(nhgm);

        /* Add a bulker entry for this member. */
        nextHopGroupMemberBulker.create_entry(&syncingMembers[nh_key],
                                               (uint32_t)nhgm_attrs.size(),
                                               nhgm_attrs.data());
    }

    /* Flush the bulker to perform the sync. */
    nextHopGroupMemberBulker.flush();

    /*
     * Go through the synced members and increment the Crm ref count for the
     * successful ones.
     */
    for (const auto& mbr : syncingMembers)
    {
        /* Check that the returned member ID is valid. */
        if (mbr.second == SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ERROR("Failed to create next hop group %s's member %s",
                            m_key.to_string().c_str(), mbr.first.to_string().c_str());
            success = false;
        }
        else
        {
            m_members.at(mbr.first).sync(mbr.second);
        }
    }

    return success;
}

/*
 * Purpose:     Tell whether an update gives the group a new SAI ID.
 * Description: A synced group without a group object uses its one next hop's
 *              own ID, so any other key changes it. A group object stays when
 *              it shrinks to one next hop, as a group of one member, and so
 *              keeps its ID: the routes using it need not be touched. Only a
 *              router interface next hop cannot be a group member.
 * Params:      IN  nhg_key - The new next hop group key.
 * Returns:     true, if update(nhg_key) would replace the group's SAI ID;
 *              false, otherwise.
 */
bool NextHopGroup::replacesIdOnUpdate(const NextHopGroupKey& nhg_key) const
{
    SWSS_LOG_ENTER();

    if (!isSynced() || isRecursive())
    {
        return false;
    }

    if (!usesGroupObject())
    {
        return true;
    }

    return nhg_key.getSize() == 1 && nhg_key.getNextHops().begin()->isIntfNextHop();
}

/*
 * Purpose:     Tell whether sync() can add at least one member to the group.
 * Description: syncMembers() skips a member without a next hop ID and one
 *              whose interface is down.
 * Returns:     true, if some member has a next hop ID and its interface up;
 *              false, otherwise.
 */
bool NextHopGroup::hasInstallableMember() const
{
    SWSS_LOG_ENTER();

    for (const auto &mbr : m_members)
    {
        /* Check the IP next hop first: getNhId() creates a labeled next hop
         * over it, which a rejected group would then remove again. */
        if (gNeighOrch->isNextHopFlagSet(NextHopKey(mbr.first.ip_address, mbr.first.alias), NHFLAGS_IFDOWN))
        {
            continue;
        }

        if (mbr.second.getNhId() != SAI_NULL_OBJECT_ID &&
            !gNeighOrch->isNextHopFlagSet(mbr.first, NHFLAGS_IFDOWN))
        {
            return true;
        }
    }

    return false;
}

bool NextHopGroup::hasSyncedMember() const
{
    SWSS_LOG_ENTER();

    for (const auto &mbr : m_members)
    {
        if (mbr.second.isSynced())
        {
            return true;
        }
    }

    return false;
}

/*
 * Purpose:     Update the next hop group based on a new next hop group key.
 * Description: Update the group's members by removing the members that aren't
 *              in the new next hop group and adding the new members.  We first
 *              remove the missing members to avoid cases where we reached the
 *              ASIC group members limit.  This will not update the group's SAI
 *              ID in any way, unless we are promoting a temporary group.
 * Params:      IN  nhg_key - The new next hop group key to update to.
 * Returns:     true, if the operation was successful;
 *              false, otherwise.
 */
bool NextHopGroup::update(const NextHopGroupKey& nhg_key)
{
    SWSS_LOG_ENTER();

    if (!isSynced() || replacesIdOnUpdate(nhg_key))
    {
        bool was_synced = isSynced();
        bool was_temp = isTemp();
        *this = NextHopGroup(nhg_key, false);

        /*
        * For temporary nexthop group being updated, set the recursive flag
        * as it is expected to get promoted to multiple NHG
        */
        setRecursive(was_temp);

        /* Sync the group only if it was synced before. */
        return (was_synced ? sync() : true);
    }

    if (nhg_key.getSize() == 1)
    {
        /*
         * The members are removed before the new ones are added. When the one
         * next hop left is not a member yet, add it first, so the routes on
         * the group always have a member; while it has no next hop ID or its
         * member cannot be created, keep the current members and let the
         * update be retried. A next hop that is resolved but down is skipped
         * by syncMembers() and does not hold the update back.
         */
        const NextHopKey& nh_key = *nhg_key.getNextHops().begin();
        auto mbr_it = m_members.find(nh_key);
        bool added = (mbr_it == m_members.end());

        if (added)
        {
            mbr_it = m_members.emplace(nh_key, NextHopGroupMember(nh_key)).first;
        }

        if (!mbr_it->second.isSynced())
        {
            if (!syncMembers({nh_key}) ||
                (!mbr_it->second.isSynced() && mbr_it->second.getNhId() == SAI_NULL_OBJECT_ID))
            {
                SWSS_LOG_INFO("Next hop %s cannot be added, group %s keeps its members",
                              nh_key.to_string().c_str(), to_string().c_str());
                if (added)
                {
                    m_members.erase(mbr_it);
                }
                return false;
            }
        }

        /* From here the shrink goes ahead: the group object outlives it. */
        m_keeps_group_object = true;
    }

    /* Update the key. */
    m_key = nhg_key;

    std::set<NextHopKey> new_nh_keys = nhg_key.getNextHops();
    std::set<NextHopKey> removed_nh_keys;

    /* Mark the members that need to be removed. */
    for (auto& mbr_it : m_members)
    {
        const NextHopKey& nh_key = mbr_it.first;

        /* Look for the existing member inside the new ones. */
        const auto& new_nh_key_it = new_nh_keys.find(nh_key);

        /* If the member is not found, then it needs to be removed. */
        if (new_nh_key_it == new_nh_keys.end())
        {
            removed_nh_keys.insert(nh_key);
        }
        /* If the member is updated, update it's weight. */
        else
        {
            if (new_nh_key_it->weight && mbr_it.second.getWeight() != new_nh_key_it->weight && !mbr_it.second.updateWeight(new_nh_key_it->weight))
            {
                SWSS_LOG_WARN("Failed to update member %s weight", nh_key.to_string().c_str());
                return false;
            }

            /*
             * Erase the member from the new members list as it already
             * exists.
             */
            new_nh_keys.erase(new_nh_key_it);
        }
    }

    /* Remove the removed members. */
    if (!removeMembers(removed_nh_keys))
    {
        SWSS_LOG_WARN("Failed to remove members from group %s", to_string().c_str());
        return false;
    }

    /* Remove the removed members. */
    for (const auto& nh_key : removed_nh_keys)
    {
        m_members.erase(nh_key);
    }

    /* Add any new members to the group. */
    for (const auto& it : new_nh_keys)
    {
        m_members.emplace(it, NextHopGroupMember(it));
    }

    /*
     * Sync all the members of the group.  We sync all of them because
     * there may be previous members that were not successfully synced
     * before the update, so we must make sure we sync those as well.
     */
    if (!syncMembers(m_key.getNextHops()))
    {
        SWSS_LOG_WARN("Failed to sync new members for group %s", to_string().c_str());
        return false;
    }

    return true;
}

/*
 * Purpose:     Create the attributes vector for a next hop group member.
 * Description: Create the group ID and next hop ID attributes.
 * Params:      IN  nhgm - The next hop group member.
 * Returns:     The attributes vector for the given next hop.
 */
vector<sai_attribute_t> NextHopGroup::createNhgmAttrs(const NextHopGroupMember& nhgm) const
{
    SWSS_LOG_ENTER();

    vector<sai_attribute_t> nhgm_attrs;
    sai_attribute_t nhgm_attr;

    /* Fill in the group ID. */
    nhgm_attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
    nhgm_attr.value.oid = m_id;
    nhgm_attrs.push_back(nhgm_attr);

    /* Fill in the next hop ID. */
    nhgm_attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
    nhgm_attr.value.oid = nhgm.getNhId();
    nhgm_attrs.push_back(nhgm_attr);

    /* Fill in the weight if set. */
    auto weight  = nhgm.getWeight();
    if (weight != 0)
    {
        nhgm_attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_WEIGHT;
        nhgm_attr.value.s32 = weight;
        nhgm_attrs.push_back(nhgm_attr);
    }

    return nhgm_attrs;
}

/*
 * Purpose:     Validate a next hop in the group.
 * Description: Sync the validated next hop group member.
 * Params:      IN  nh_key - The next hop to validate.
 * Returns:     true, if the operation was successful;
 *              false, otherwise.
 */
bool NextHopGroup::validateNextHop(const NextHopKey& nh_key)
{
    SWSS_LOG_ENTER();

    if (usesGroupObject())
    {
        return syncMembers({nh_key});
    }

    return true;
}

/*
 * Purpose:     Invalidate a next hop in the group.
 * Description: Sync the invalidated next hop group member.
 * Params:      IN  nh_key - The next hop to invalidate.
 * Returns:     true, if the operation was successful;
 *              false, otherwise.
 */
bool NextHopGroup::invalidateNextHop(const NextHopKey& nh_key)
{
    SWSS_LOG_ENTER();

    if (usesGroupObject())
    {
        return removeMembers({nh_key});
    }

    return true;
}

/* ----------------------------------------------------------------------- */
/* Protection NHG management APIs                                          */
/* ----------------------------------------------------------------------- */

void NhgOrch::probeProtectionCapabilities()
{
    if (m_protCapChecked)
    {
        return;
    }

    m_protCapChecked = true;

    /*
     * Protection support, and separately the backup-group hint. The hint is
     * the only use of SAI_NEXT_HOP_GROUP_TYPE_HW_PROTECTION: it marks the
     * standby leg's recursive NHG as a backup group and carries no protection
     * or switchover semantics of its own.
     */
    const auto *meta = sai_metadata_get_attr_metadata(
                           SAI_OBJECT_TYPE_NEXT_HOP_GROUP,
                           SAI_NEXT_HOP_GROUP_ATTR_TYPE);
    if (!meta || !meta->isenum)
    {
        SWSS_LOG_NOTICE("Cannot query NHG type enum metadata");
    }
    else
    {
        vector<int32_t> values_list(meta->enummetadata->valuescount);
        sai_s32_list_t values;
        values.count = static_cast<uint32_t>(values_list.size());
        values.list = values_list.data();

        sai_status_t status = sai_query_attribute_enum_values_capability(
                                  gSwitchId,
                                  SAI_OBJECT_TYPE_NEXT_HOP_GROUP,
                                  SAI_NEXT_HOP_GROUP_ATTR_TYPE,
                                  &values);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_NOTICE("Failed to query NHG type capabilities, rv: %d", status);
        }
        else
        {
            for (uint32_t i = 0; i < values.count; i++)
            {
                if (values.list[i] == SAI_NEXT_HOP_GROUP_TYPE_PROTECTION)
                {
                    m_protectionSupported = true;
                }
                else if (values.list[i] == SAI_NEXT_HOP_GROUP_TYPE_HW_PROTECTION)
                {
                    m_backupGroupHintSupported = true;
                }
            }
        }
    }

    probeMonitoredObjectTypes();

    SWSS_LOG_NOTICE("Protection NHG support: protection %s, HW switchover %s "
                    "(%zu monitored object type(s)), backup-group hint %s",
                    m_protectionSupported ? "yes" : "no",
                    m_monitoredObjectTypes.empty() ? "no" : "yes",
                    m_monitoredObjectTypes.size(),
                    m_backupGroupHintSupported ? "yes" : "no");

    /* Publish to STATE_DB|SWITCH_CAPABILITY so consumers and CLI can discover
     * what is available before creating NHGs or building monitored objects. */
    if (gSwitchOrch)
    {
        gSwitchOrch->set_switch_capability(
            { swss::FieldValueTuple(SWITCH_CAPABILITY_TABLE_NHG_PROTECTION_CAPABLE,
                                    m_protectionSupported ? "true" : "false"),
              swss::FieldValueTuple(SWITCH_CAPABILITY_TABLE_NHG_HW_SWITCHOVER_CAPABLE,
                                    m_monitoredObjectTypes.empty() ? "false" : "true"),
              swss::FieldValueTuple(SWITCH_CAPABILITY_TABLE_NHG_MONITORED_OBJECT_TYPES,
                                    monitoredObjectTypesToString()),
              swss::FieldValueTuple(SWITCH_CAPABILITY_TABLE_NHG_BACKUP_GROUP_HINT_CAPABLE,
                                    m_backupGroupHintSupported ? "true" : "false") });
    }
}

/*
 * Hardware switchover support is a property of the monitored object, not of a
 * next hop group type: read the object types SAI accepts as a
 * SAI_NEXT_HOP_GROUP_MEMBER_ATTR_MONITORED_OBJECT. A non-empty list means the
 * hardware can switch over on its own, and the list is the accepted type set.
 * Empty, unimplemented, or errored all leave every protection NHG SW-driven.
 */
void NhgOrch::probeMonitoredObjectTypes()
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    vector<int32_t> types(SAI_OBJECT_TYPE_MAX);

    attr.id = SAI_SWITCH_ATTR_SUPPORTED_PROTECTED_OBJECT_TYPE;
    attr.value.s32list.count = static_cast<uint32_t>(types.size());
    attr.value.s32list.list = types.data();

    sai_status_t status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        if (SAI_STATUS_IS_ATTR_NOT_SUPPORTED(status) ||
            SAI_STATUS_IS_ATTR_NOT_IMPLEMENTED(status) ||
            status == SAI_STATUS_NOT_IMPLEMENTED)
        {
            SWSS_LOG_NOTICE("Monitored objects not supported by the platform; "
                            "protection NHGs will be software driven");
        }
        else
        {
            SWSS_LOG_WARN("Failed to query supported protected object types, "
                          "rv: %d; protection NHGs will be software driven",
                          status);
        }
        return;
    }

    for (uint32_t i = 0; i < attr.value.s32list.count; i++)
    {
        m_monitoredObjectTypes.insert(
            static_cast<sai_object_type_t>(attr.value.s32list.list[i]));
    }
}

string NhgOrch::monitoredObjectTypesToString() const
{
    string types;

    for (const auto &type : m_monitoredObjectTypes)
    {
        if (!types.empty())
        {
            types += ",";
        }
        types += sai_serialize_object_type(type);
    }

    return types;
}

bool NhgOrch::isProtectionSupported()
{
    probeProtectionCapabilities();
    return m_protectionSupported;
}

bool NhgOrch::isHwSwitchoverSupported()
{
    probeProtectionCapabilities();
    return !m_monitoredObjectTypes.empty();
}

const set<sai_object_type_t>& NhgOrch::getSupportedMonitoredObjectTypes()
{
    probeProtectionCapabilities();
    return m_monitoredObjectTypes;
}

bool NhgOrch::isBackupGroupHintSupported()
{
    probeProtectionCapabilities();
    return m_backupGroupHintSupported;
}

bool NhgOrch::createProtNhg(const string &key,
                             const NextHopKey &primary_nh,
                             const NextHopKey &standby_nh)
{
    SWSS_LOG_ENTER();

    if (m_protNhgs.find(key) != m_protNhgs.end())
    {
        SWSS_LOG_INFO("Protection NHG %s already exists", key.c_str());
        return true;
    }

    if (!isProtectionSupported())
    {
        SWSS_LOG_ERROR("Protection NHGs not supported by ASIC, cannot create "
                       "protection NHG %s", key.c_str());
        return false;
    }

    if (!hasNhgCapacity(1))
    {
        SWSS_LOG_ERROR("NHG capacity exhausted, cannot create protection NHG %s",
                       key.c_str());
        return false;
    }

    auto nhg = make_unique<ProtNhg>(key, primary_nh, standby_nh);

    return finalizeProtNhg(key, move(nhg),
                           "primary: " + primary_nh.to_string() +
                           ", standby: " + standby_nh.to_string());
}

string NhgOrch::buildProtNhgKey(const NextHopKey &primary_nh,
                                 const NextHopKey &standby_nh)
{
    return "prot:" + primary_nh.to_string() + "|" + standby_nh.to_string();
}

string NhgOrch::buildProtNhgKey(const NextHopGroupKey &primary_nhg_key,
                                 const NextHopGroupKey &standby_nhg_key)
{
    return "prot:" + primary_nhg_key.to_string() + "|" + standby_nhg_key.to_string();
}

/* Indices live in a different key space than membership, so they get their own
 * prefix: two protection groups built from the same next hops, one owning its
 * legs and one sharing them, are different objects and must not collide. */
string NhgOrch::buildProtNhgSharedKey(const string &primary_nhg_index,
                                       const string &standby_nhg_index)
{
    return "prot-shared:" + primary_nhg_index + "|" + standby_nhg_index;
}

bool NhgOrch::createProtNhg(const NextHopKey &primary_nh,
                             const NextHopKey &standby_nh)
{
    return createProtNhg(buildProtNhgKey(primary_nh, standby_nh),
                         primary_nh, standby_nh);
}

bool NhgOrch::hasNhgCapacity(unsigned count) const
{
    SWSS_LOG_ENTER();

    return gRouteOrch->getNhgCount() + NhgBase::getSyncedCount() + count <=
           gRouteOrch->getMaxNhgCount();
}

unique_ptr<NextHopGroup> NhgOrch::createOwnedNhg(const NextHopGroupKey &nhg_key,
                                                  const string &prot_key,
                                                  const char *role)
{
    SWSS_LOG_ENTER();

    auto nhg = make_unique<NextHopGroup>(nhg_key, false);

    if (!nhg->sync())
    {
        SWSS_LOG_WARN("Owned %s NHG %s of protection NHG %s is not fully "
                      "resolved yet; it will be completed as its next hops "
                      "are validated",
                      role, nhg_key.to_string().c_str(), prot_key.c_str());
    }

    return nhg;
}

void NhgOrch::updateProtNhgMembers(const string &nhg_index)
{
    SWSS_LOG_ENTER();

    for (auto &it : m_protNhgs)
    {
        if (!it.second.nhg->updateSharedMember(nhg_index))
        {
            SWSS_LOG_ERROR("Failed to update protection NHG %s after NHG %s "
                           "changed", it.first.c_str(), nhg_index.c_str());
        }
    }
}

bool NhgOrch::finalizeProtNhg(const string &key,
                               unique_ptr<ProtNhg> nhg,
                               const string &desc)
{
    SWSS_LOG_ENTER();

    bool synced = nhg->sync();

    /* The SAI group itself is what makes the NHG usable/registerable; a
     * member left unresolved doesn't fail creation, it self-heals later
     * via validateNextHop(). */
    if (!nhg->isSynced())
    {
        SWSS_LOG_ERROR("Failed to sync protection NHG %s", key.c_str());
        return false;
    }

    /*
     * A SAI member-create failure is different from an unresolved next hop:
     * validateNextHop() only re-fires when a next hop resolves, so a member
     * whose SAI create failed while its next hop was already resolved would
     * never complete. Fail the create and tear the group down rather than
     * register one that is permanently short a member.
     */
    if (nhg->hadMemberSaiFailure())
    {
        SWSS_LOG_ERROR("Failed to create member(s) of protection NHG %s in SAI; "
                       "aborting create", key.c_str());
        nhg->remove();
        return false;
    }

    if (!synced)
    {
        SWSS_LOG_WARN("Protection NHG %s created with unresolved member(s); "
                      "will complete once the next hop(s) are validated",
                      key.c_str());
    }

    m_protNhgs.emplace(key, NhgEntry<ProtNhg>(move(nhg)));

    SWSS_LOG_NOTICE("Created protection NHG %s (%s)", key.c_str(), desc.c_str());

    return true;
}

bool NhgOrch::createProtNhg(const NextHopGroupKey &primary_nhg_key,
                             const NextHopGroupKey &standby_nhg_key)
{
    return createProtNhg(buildProtNhgKey(primary_nhg_key, standby_nhg_key),
                         primary_nhg_key, standby_nhg_key);
}

bool NhgOrch::createProtNhg(const string &key,
                             const NextHopGroupKey &primary_nhg_key,
                             const NextHopGroupKey &standby_nhg_key)
{
    SWSS_LOG_ENTER();

    if (primary_nhg_key.getSize() == 0)
    {
        SWSS_LOG_ERROR("Protection NHG %s primary group key is empty", key.c_str());
        return false;
    }

    if (standby_nhg_key.getSize() == 0)
    {
        SWSS_LOG_ERROR("Protection NHG %s standby group key is empty", key.c_str());
        return false;
    }

    /*
     * Owning the legs means identical membership produces two distinct SAI
     * groups with different IDs, which ProtNhg::sync()'s same-ID check cannot
     * see. Reject it here instead: legs carrying the same next hops protect
     * nothing.
     */
    if (primary_nhg_key == standby_nhg_key)
    {
        SWSS_LOG_ERROR("Protection NHG %s primary and standby group keys are "
                       "identical", key.c_str());
        return false;
    }

    /* Idempotent re-create: short-circuit before capacity checks so a repeat
     * call still returns success, matching the individual-NH overload's
     * contract. */
    if (m_protNhgs.find(key) != m_protNhgs.end())
    {
        SWSS_LOG_INFO("Protection NHG %s already exists", key.c_str());
        return true;
    }

    if (!isProtectionSupported())
    {
        SWSS_LOG_ERROR("Protection NHGs not supported by ASIC, cannot create "
                       "protection NHG %s", key.c_str());
        return false;
    }

    /*
     * Three groups: one per owned leg, plus the protection group itself. A
     * single-next-hop leg may end up aliasing its next hop instead of taking a
     * group, so this can over-reserve, but under-reserving would fail halfway
     * through and leave the caller with nothing usable.
     */
    if (!hasNhgCapacity(3))
    {
        SWSS_LOG_ERROR("NHG capacity exhausted, cannot create protection NHG %s "
                       "with owned member groups", key.c_str());
        return false;
    }

    auto primary_nhg = createOwnedNhg(primary_nhg_key, key, "primary");
    auto standby_nhg = createOwnedNhg(standby_nhg_key, key, "standby");

    auto nhg = make_unique<ProtNhg>(
        key,
        ProtNhgMember::ownedNhg(ProtNhgRole::PRIMARY, move(primary_nhg)),
        ProtNhgMember::ownedNhg(ProtNhgRole::STANDBY, move(standby_nhg)));

    return finalizeProtNhg(key, move(nhg),
                           "owned primary NHG: " + primary_nhg_key.to_string() +
                           ", owned standby NHG: " + standby_nhg_key.to_string());
}

bool NhgOrch::createProtNhgShared(const string &key,
                                   const string &primary_nhg_index,
                                   const string &standby_nhg_index)
{
    SWSS_LOG_ENTER();

    if (primary_nhg_index.empty() || standby_nhg_index.empty())
    {
        SWSS_LOG_ERROR("Protection NHG %s: member NHG index is empty", key.c_str());
        return false;
    }

    /* Idempotent re-create: short-circuit before reference / capacity checks
     * so a repeat call after a transient member-NHG removal still returns
     * success, matching the individual-NH overload's contract. */
    if (m_protNhgs.find(key) != m_protNhgs.end())
    {
        SWSS_LOG_INFO("Protection NHG %s already exists", key.c_str());
        return true;
    }

    if (!isProtectionSupported())
    {
        SWSS_LOG_ERROR("Protection NHGs not supported by ASIC, cannot create "
                       "protection NHG %s", key.c_str());
        return false;
    }

    /*
     * Both legs must already exist, and neither may be recursive or temporary:
     * a temporary group stands for a single next hop of the set the caller
     * asked for, and it is replaced by a different SAI object when it is
     * promoted. NhgOrch applies the same rule to its own nested groups.
     */
    auto checkLeg = [&](const char *role, const string &index) -> bool
    {
        if (!hasNhg(index))
        {
            SWSS_LOG_ERROR("Protection NHG %s: %s NHG %s does not exist",
                           key.c_str(), role, index.c_str());
            return false;
        }

        const NextHopGroup &member_nhg = getNhg(index);

        if (member_nhg.isRecursive() || member_nhg.isTemp())
        {
            SWSS_LOG_ERROR("Protection NHG %s: %s NHG %s is %s and cannot back "
                           "a protection leg",
                           key.c_str(), role, index.c_str(),
                           member_nhg.isTemp() ? "temporary" : "recursive");
            return false;
        }

        return true;
    };

    if (!checkLeg("primary", primary_nhg_index) ||
        !checkLeg("standby", standby_nhg_index))
    {
        return false;
    }

    if (!hasNhgCapacity(1))
    {
        SWSS_LOG_ERROR("NHG capacity exhausted, cannot create protection NHG %s",
                       key.c_str());
        return false;
    }

    auto nhg = make_unique<ProtNhg>(
        key,
        ProtNhgMember::sharedNhg(ProtNhgRole::PRIMARY, primary_nhg_index),
        ProtNhgMember::sharedNhg(ProtNhgRole::STANDBY, standby_nhg_index));

    return finalizeProtNhg(key, move(nhg),
                           "shared primary NHG: " + primary_nhg_index +
                           ", shared standby NHG: " + standby_nhg_index);
}

bool NhgOrch::createProtNhgShared(const string &primary_nhg_index,
                                   const string &standby_nhg_index)
{
    SWSS_LOG_ENTER();

    return createProtNhgShared(
        buildProtNhgSharedKey(primary_nhg_index, standby_nhg_index),
        primary_nhg_index, standby_nhg_index);
}

bool NhgOrch::removeProtNhg(const string &key)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    if (it->second.ref_count > 0)
    {
        SWSS_LOG_ERROR("Protection NHG %s still referenced (ref_count=%u)",
                       key.c_str(), it->second.ref_count);
        return false;
    }

    if (!it->second.nhg->remove())
    {
        SWSS_LOG_ERROR("Failed to remove protection NHG %s from SAI", key.c_str());
        return false;
    }

    m_protNhgs.erase(it);

    SWSS_LOG_NOTICE("Removed protection NHG %s", key.c_str());

    return true;
}

bool NhgOrch::hasProtNhg(const string &key) const
{
    SWSS_LOG_ENTER();
    return m_protNhgs.find(key) != m_protNhgs.end();
}

const ProtNhg& NhgOrch::getProtNhg(const string &key) const
{
    SWSS_LOG_ENTER();
    return *m_protNhgs.at(key).nhg;
}

sai_object_id_t NhgOrch::getProtNhgId(const string &key) const
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        return SAI_NULL_OBJECT_ID;
    }

    return it->second.nhg->getId();
}

bool NhgOrch::setProtNhgAdminRole(const string &key,
                                   sai_next_hop_group_admin_role_t admin_role)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    return it->second.nhg->setAdminRole(admin_role);
}

bool NhgOrch::setProtNhgSwitchover(const string &key, bool enable)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    return it->second.nhg->setSwitchover(enable);
}

bool NhgOrch::setProtNhgObservationSource(const string &key,
                                          ProtNhgObservationSource source)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    return it->second.nhg->setObservationSource(source);
}

bool NhgOrch::attachProtNhgMonitoredObject(const string &key,
                                            ProtNhgRole role,
                                            sai_object_id_t monitored_oid)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    if (monitored_oid == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_ERROR("Cannot attach a null monitored object to protection "
                       "NHG %s; use detachProtNhgMonitoredObject()", key.c_str());
        return false;
    }

    /* The advertised type list is authoritative, so an unsupported object is
     * refused here rather than by a failing SAI call. */
    sai_object_type_t obj_type = sai_object_type_query(monitored_oid);

    if (getSupportedMonitoredObjectTypes().count(obj_type) == 0)
    {
        SWSS_LOG_ERROR("Object type %s is not supported as a monitored object, "
                       "cannot attach it to protection NHG %s",
                       sai_serialize_object_type(obj_type).c_str(), key.c_str());
        return false;
    }

    /*
     * Clear any standing software switchover first: once the monitored object
     * is attached the hardware owns the choice of active leg, and a leftover
     * SET_SWITCHOVER would fight it.
     */
    ProtNhg &nhg = *it->second.nhg;

    if (!nhg.isHwAutonomous() && !nhg.setSwitchover(false))
    {
        SWSS_LOG_ERROR("Failed to clear switchover on protection NHG %s before "
                       "attaching monitored object", key.c_str());
        return false;
    }

    if (!nhg.updateMemberMonitoredObject(role, monitored_oid))
    {
        return false;
    }

    SWSS_LOG_NOTICE("Attached monitored object %s to the %s member of protection "
                    "NHG %s; switchover is now HW-autonomous",
                    sai_serialize_object_id(monitored_oid).c_str(),
                    (role == ProtNhgRole::PRIMARY) ? "primary" : "standby",
                    key.c_str());

    return true;
}

bool NhgOrch::attachProtNhgMonitoredObject(const string &key,
                                            const NextHopKey &nh_key,
                                            sai_object_id_t monitored_oid)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    ProtNhgRole role;

    if (!it->second.nhg->getMemberRole(nh_key, role))
    {
        SWSS_LOG_ERROR("Next hop %s does not address a member of protection "
                       "NHG %s", nh_key.to_string().c_str(), key.c_str());
        return false;
    }

    return attachProtNhgMonitoredObject(key, role, monitored_oid);
}

bool NhgOrch::detachProtNhgMonitoredObject(const string &key, ProtNhgRole role)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    /*
     * Drop the admin-role override while it is still writable, so the group
     * does not carry a stale override into SW-driven mode.
     */
    ProtNhg &nhg = *it->second.nhg;

    if (nhg.isHwAutonomous() &&
        !nhg.setAdminRole(SAI_NEXT_HOP_GROUP_ADMIN_ROLE_AUTO))
    {
        SWSS_LOG_ERROR("Failed to clear the admin role on protection NHG %s "
                       "before detaching its monitored object", key.c_str());
        return false;
    }

    if (!nhg.updateMemberMonitoredObject(role, SAI_NULL_OBJECT_ID))
    {
        return false;
    }

    SWSS_LOG_NOTICE("Detached monitored object from the %s member of protection "
                    "NHG %s; switchover is now SW-driven",
                    (role == ProtNhgRole::PRIMARY) ? "primary" : "standby",
                    key.c_str());

    /*
     * While the hardware owned the switchover, SET_SWITCHOVER was cleared by
     * the attach and the active leg may have moved without us. A group whose
     * owner elected NEIGH_LIVENESS re-derives the leg from current liveness
     * now that software decides again; for any other group this is a no-op.
     */
    if (!nhg.updateSwitchoverState())
    {
        SWSS_LOG_WARN("Protection NHG %s: switchover re-evaluation after detach "
                      "failed; the next liveness event retries it", key.c_str());
    }

    return true;
}

bool NhgOrch::detachProtNhgMonitoredObject(const string &key,
                                            const NextHopKey &nh_key)
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    ProtNhgRole role;

    if (!it->second.nhg->getMemberRole(nh_key, role))
    {
        SWSS_LOG_ERROR("Next hop %s does not address a member of protection "
                       "NHG %s", nh_key.to_string().c_str(), key.c_str());
        return false;
    }

    return detachProtNhgMonitoredObject(key, role);
}

bool NhgOrch::getProtNhgMemberObservedRole(
    const string &key,
    ProtNhgRole role,
    sai_next_hop_group_member_observed_role_t &observed_role) const
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    return it->second.nhg->getMemberObservedRole(role, observed_role);
}

bool NhgOrch::getProtNhgMemberObservedRole(
    const string &key,
    const NextHopKey &nh_key,
    sai_next_hop_group_member_observed_role_t &observed_role) const
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    return it->second.nhg->getMemberObservedRole(nh_key, observed_role);
}

bool NhgOrch::getProtNhgAllObservedRoles(
    const string &key,
    map<ProtNhgRole, sai_next_hop_group_member_observed_role_t> &observed_roles) const
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        SWSS_LOG_ERROR("Protection NHG %s does not exist", key.c_str());
        return false;
    }

    return it->second.nhg->getAllMemberObservedRoles(observed_roles);
}

void NhgOrch::incProtNhgRefCount(const string &key)
{
    SWSS_LOG_ENTER();
    ++m_protNhgs.at(key).ref_count;
}

void NhgOrch::decProtNhgRefCount(const string &key)
{
    SWSS_LOG_ENTER();

    auto &entry = m_protNhgs.at(key);
    assert(entry.ref_count > 0);
    --entry.ref_count;
}

uint32_t NhgOrch::getProtNhgRefCount(const string &key) const
{
    SWSS_LOG_ENTER();

    auto it = m_protNhgs.find(key);
    if (it == m_protNhgs.end())
    {
        return 0;
    }
    return it->second.ref_count;
}
