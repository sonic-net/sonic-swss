#include <cassert>
#include <chrono>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <stdexcept>
#include <inttypes.h>
extern "C" {
#include "sai.h"
}
#include "macaddress.h"
#include "ipaddress.h"
#include "orch.h"
#include "request_parser.h"
#include "vxlanorch.h"
#include "directory.h"
#include "swssnet.h"
#include "warm_restart.h"
#include "tokenize.h"
#include "sai_serialize.h"
#include "flex_counter_manager.h"
#include "converter.h"
#include "saihelper.h"

/* Global variables */
extern sai_object_id_t gSwitchId;
extern sai_object_id_t gVirtualRouterId;
extern sai_tunnel_api_t *sai_tunnel_api;
extern sai_next_hop_api_t *sai_next_hop_api;
extern Directory<Orch*> gDirectory;
extern PortsOrch*       gPortsOrch;
extern sai_object_id_t  gUnderlayIfId;
extern FlexManagerDirectory g_FlexManagerDirectory;
extern bool gTraditionalFlexCounter;

#define FLEX_COUNTER_UPD_INTERVAL 1

const map<MAP_T, uint32_t> vxlanTunnelMap =
{
    { MAP_T::VNI_TO_VLAN_ID, SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID },
    { MAP_T::VLAN_ID_TO_VNI, SAI_TUNNEL_MAP_TYPE_VLAN_ID_TO_VNI },
    { MAP_T::VRID_TO_VNI, SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI },
    { MAP_T::VNI_TO_VRID, SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID },
    { MAP_T::BRIDGE_TO_VNI, SAI_TUNNEL_MAP_TYPE_BRIDGE_IF_TO_VNI },
    { MAP_T::VNI_TO_BRIDGE,  SAI_TUNNEL_MAP_TYPE_VNI_TO_BRIDGE_IF},
};

const map<MAP_T, std::pair<uint32_t, uint32_t>> vxlanTunnelMapKeyVal =
{
    { MAP_T::VNI_TO_VLAN_ID,
        { SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY, SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE }
    },
    { MAP_T::VLAN_ID_TO_VNI,
        { SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_KEY, SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE }
    },
    { MAP_T::VRID_TO_VNI,
        { SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY, SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE }
    },
    { MAP_T::VNI_TO_VRID,
        { SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY, SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_VALUE }
    },
    { MAP_T::BRIDGE_TO_VNI,
        { SAI_TUNNEL_MAP_ENTRY_ATTR_BRIDGE_ID_KEY, SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE }
    },
    { MAP_T::VNI_TO_BRIDGE,
        { SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY, SAI_TUNNEL_MAP_ENTRY_ATTR_BRIDGE_ID_VALUE }
    },
};

const vector<sai_tunnel_stat_t> tunnel_stat_ids =
{
    SAI_TUNNEL_STAT_IN_OCTETS,
    SAI_TUNNEL_STAT_IN_PACKETS,
    SAI_TUNNEL_STAT_OUT_OCTETS,
    SAI_TUNNEL_STAT_OUT_PACKETS
};

/*
 * Manipulators for the above Map
 */
static inline uint32_t tunnel_map_type (MAP_T map_t)
{
    return vxlanTunnelMap.at(map_t);
}

static inline uint32_t tunnel_map_key (MAP_T map_t)
{
    return vxlanTunnelMapKeyVal.at(map_t).first;
}

static inline uint32_t tunnel_map_val (MAP_T map_t)
{
    return vxlanTunnelMapKeyVal.at(map_t).second;
}

static inline MAP_T tunnel_map_type (tunnel_map_type_t type, bool isencap)
{
    if (isencap)
    {
        switch(type)
        {
            case TUNNEL_MAP_T_VLAN : return MAP_T::VLAN_ID_TO_VNI;
            case TUNNEL_MAP_T_VIRTUAL_ROUTER: return MAP_T::VRID_TO_VNI;
            case TUNNEL_MAP_T_BRIDGE: return MAP_T::BRIDGE_TO_VNI;
            default: return MAP_T::MAP_TO_INVALID;
        }
    }
    else
    {
        switch(type)
        {
            case TUNNEL_MAP_T_VLAN : return MAP_T::VNI_TO_VLAN_ID;
            case TUNNEL_MAP_T_VIRTUAL_ROUTER: return MAP_T::VNI_TO_VRID;
            case TUNNEL_MAP_T_BRIDGE: return MAP_T::VNI_TO_BRIDGE;
            default: return MAP_T::MAP_TO_INVALID;
        }
    }
}


//------------------- SAI Interface functions --------------------------//

static sai_object_id_t
create_tunnel_map(MAP_T map_t)
{
    sai_attribute_t attr;
    std::vector<sai_attribute_t> tunnel_map_attrs;

    if (map_t == MAP_T::MAP_TO_INVALID)
    {
        SWSS_LOG_ERROR("Invalid map type %d", static_cast<int>(map_t));
        return SAI_NULL_OBJECT_ID;
    }

    attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
    attr.value.s32 = tunnel_map_type(map_t);

    tunnel_map_attrs.push_back(attr);

    sai_object_id_t tunnel_map_id;
    sai_status_t status = sai_tunnel_api->create_tunnel_map(
                                &tunnel_map_id,
                                gSwitchId,
                                static_cast<uint32_t>(tunnel_map_attrs.size()),
                                tunnel_map_attrs.data()
                          );
    if (status == SAI_STATUS_NOT_SUPPORTED || status == SAI_STATUS_NOT_IMPLEMENTED ||
        SAI_STATUS_IS_ATTR_NOT_SUPPORTED(status) || SAI_STATUS_IS_ATTR_NOT_IMPLEMENTED(status))
    {
        /* A switch may lack some map types (e.g. VLAN maps on an L3 VNI only
         * device). The tunnel is created with the maps that exist, and an
         * entry for a missing map is refused in create_tunnel_map_entry(). */
        SWSS_LOG_WARN("Tunnel map type %s is not supported",
                      sai_serialize_enum(attr.value.s32, &sai_metadata_enum_sai_tunnel_map_type_t).c_str());
        return SAI_NULL_OBJECT_ID;
    }
    if (status != SAI_STATUS_SUCCESS)
    {
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_TUNNEL, status);
        if (handle_status != task_success)
        {
            SWSS_LOG_ERROR("Can't create tunnel map object");
            return SAI_NULL_OBJECT_ID;
        }
    }

    return tunnel_map_id;
}

bool
remove_tunnel_map(sai_object_id_t tunnel_map_id)
{
    if (tunnel_map_id == SAI_NULL_OBJECT_ID)
    {
        return true;
    }

    sai_status_t status = sai_tunnel_api->remove_tunnel_map(tunnel_map_id);
    if (status != SAI_STATUS_SUCCESS)
    {
        task_process_status handle_status = handleSaiRemoveStatus(SAI_API_TUNNEL, status);
        if (handle_status != task_success)
        {
            SWSS_LOG_ERROR("Can't remove a tunnel map object");
            return false;
        }
    }

    return true;
}

static sai_object_id_t create_tunnel_map_entry(
    MAP_T map_t,
    sai_object_id_t tunnel_map_id,
    sai_uint32_t vni,
    sai_uint16_t vlan_id,
    sai_object_id_t obj_id=SAI_NULL_OBJECT_ID,
    bool encap=false
    )
{
    sai_attribute_t attr;
    sai_object_id_t tunnel_map_entry_id = SAI_NULL_OBJECT_ID;
    std::vector<sai_attribute_t> tunnel_map_entry_attrs;

    if (tunnel_map_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_ERROR("Can't create a tunnel map entry for vni %u: no %s tunnel map", vni,
                       sai_serialize_enum(static_cast<int32_t>(tunnel_map_type(map_t)),
                                          &sai_metadata_enum_sai_tunnel_map_type_t).c_str());
        return SAI_NULL_OBJECT_ID;
    }

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
    attr.value.s32 = tunnel_map_type(map_t);
    tunnel_map_entry_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
    attr.value.oid = tunnel_map_id;
    tunnel_map_entry_attrs.push_back(attr);

    attr.id = (encap)? tunnel_map_key(map_t):tunnel_map_val(map_t);
    if (obj_id != SAI_NULL_OBJECT_ID)
    {
        attr.value.oid = obj_id;
    }
    else
    {
        attr.value.u16 = vlan_id;
    }

    tunnel_map_entry_attrs.push_back(attr);

    attr.id = (encap)? tunnel_map_val(map_t):tunnel_map_key(map_t);
    attr.value.u32 = vni;
    tunnel_map_entry_attrs.push_back(attr);

    sai_status_t status = sai_tunnel_api->create_tunnel_map_entry(&tunnel_map_entry_id, gSwitchId,
                                            static_cast<uint32_t> (tunnel_map_entry_attrs.size()),
                                            tunnel_map_entry_attrs.data());

    if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
    {
        // The SAI does not return the existing entry's id, so the caller does not own it and never removes it.
        SWSS_LOG_WARN("Tunnel map entry for vni %u already exists: entry not owned", vni);
        return SAI_NULL_OBJECT_ID;
    }
    if (status != SAI_STATUS_SUCCESS)
    {
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_TUNNEL, status);
        if (handle_status != task_success)
        {
            SWSS_LOG_ERROR("Can't create a tunnel map entry object");
        }
        return SAI_NULL_OBJECT_ID;
    }

    return tunnel_map_entry_id;
}

void remove_tunnel_map_entry(sai_object_id_t obj_id)
{
    sai_status_t status = SAI_STATUS_SUCCESS;

    if (obj_id != SAI_NULL_OBJECT_ID)
    {
        status = sai_tunnel_api->remove_tunnel_map_entry(obj_id);
    }

    if (status != SAI_STATUS_SUCCESS)
    {
        task_process_status handle_status = handleSaiRemoveStatus(SAI_API_TUNNEL, status);
        if (handle_status != task_success)
        {
            SWSS_LOG_ERROR("Can't delete a tunnel map entry object");
        }
    }
}

static sai_status_t create_nexthop_tunnel(
    sai_ip_address_t host_ip,
    sai_uint32_t vni, // optional vni
    sai_mac_t *mac, // inner destination mac
    sai_object_id_t tunnel_id,
    sai_object_id_t *next_hop_id)
{
    std::vector<sai_attribute_t> next_hop_attrs;
    sai_attribute_t next_hop_attr;

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_TYPE;
    next_hop_attr.value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
    next_hop_attrs.push_back(next_hop_attr);

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_IP;
    next_hop_attr.value.ipaddr = host_ip;
    next_hop_attrs.push_back(next_hop_attr);

    next_hop_attr.id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
    next_hop_attr.value.oid = tunnel_id;
    next_hop_attrs.push_back(next_hop_attr);

    if (vni != 0)
    {
        next_hop_attr.id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
        next_hop_attr.value.u32 = vni;
        next_hop_attrs.push_back(next_hop_attr);
    }

    if (mac != nullptr)
    {
        next_hop_attr.id = SAI_NEXT_HOP_ATTR_TUNNEL_MAC;
        memcpy(next_hop_attr.value.mac, mac, sizeof(sai_mac_t));
        next_hop_attrs.push_back(next_hop_attr);
    }

    sai_status_t status = sai_next_hop_api->create_next_hop(next_hop_id, gSwitchId,
                                            static_cast<uint32_t>(next_hop_attrs.size()),
                                            next_hop_attrs.data());
    return status;
}

// Create Tunnel
static sai_object_id_t
create_tunnel(
    struct tunnel_ids_t* ids,
    sai_ip_address_t *src_ip,
    sai_ip_address_t *dst_ip,
    sai_object_id_t underlay_rif,
    bool p2p,
    VxlanTunnelTTLMode decap_ttl_mode,
    sai_uint8_t encap_ttl=0)
{
    sai_attribute_t attr;
    std::vector<sai_attribute_t> tunnel_attrs;

    attr.id = SAI_TUNNEL_ATTR_TYPE;
    attr.value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_ATTR_UNDERLAY_INTERFACE;
    attr.value.oid = underlay_rif;
    tunnel_attrs.push_back(attr);

    sai_object_id_t map_list[TUNNEL_MAP_T_MAX_MAPPER+1];
    uint8_t num_map=0;

    for (int i=TUNNEL_MAP_T_VLAN;i<TUNNEL_MAP_T_MAX_MAPPER;i++)
    {
      if (ids->tunnel_decap_id[i] != SAI_NULL_OBJECT_ID)
      {
          map_list[num_map] = ids->tunnel_decap_id[i];
          SWSS_LOG_INFO("create_tunnel:maplist[%d]=0x%" PRIx64 "",num_map,map_list[num_map]);
          num_map++;
      }
    }
      
    attr.id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
    attr.value.objlist.count = num_map;
    attr.value.objlist.list = map_list;
    tunnel_attrs.push_back(attr);

    sai_object_id_t emap_list[TUNNEL_MAP_T_MAX_MAPPER+1];
    uint8_t num_emap=0;

    for (int i=TUNNEL_MAP_T_VLAN;i<TUNNEL_MAP_T_MAX_MAPPER;i++)
    {
        if (ids->tunnel_encap_id[i] != SAI_NULL_OBJECT_ID)
        {
            emap_list[num_emap] = ids->tunnel_encap_id[i];
            SWSS_LOG_NOTICE("create_tunnel:encapmaplist[%d]=0x%" PRIx64 "",num_emap,emap_list[num_emap]);
            num_emap++;
        }
    }

    /* No decap or encap map is available when the switch supports none of the
     * map types or every map create failed. Some SAIs reject such a tunnel. */
    if (num_map == 0 && num_emap == 0)
    {
        SWSS_LOG_WARN("No tunnel maps to attach; not creating the tunnel");
        return SAI_NULL_OBJECT_ID;
    }

    attr.id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
    attr.value.objlist.count = num_emap;
    attr.value.objlist.list = emap_list;
    tunnel_attrs.push_back(attr);

    // source ip
    if (src_ip != nullptr)
    {
        attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
        attr.value.ipaddr = *src_ip;
        tunnel_attrs.push_back(attr);
    }

    // dest ip
    if ((dst_ip != nullptr) && p2p)
    {
        attr.id = SAI_TUNNEL_ATTR_PEER_MODE;
        attr.value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
        tunnel_attrs.push_back(attr);
        attr.id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
        attr.value.ipaddr = *dst_ip;
        tunnel_attrs.push_back(attr);
    }
    else
    {
        attr.id = SAI_TUNNEL_ATTR_PEER_MODE;
        attr.value.s32 = SAI_TUNNEL_PEER_MODE_P2MP;
        tunnel_attrs.push_back(attr);
    }

    if (decap_ttl_mode == VxlanTunnelTTLMode::PIPE)
    {
        attr.id = SAI_TUNNEL_ATTR_DECAP_TTL_MODE;
        attr.value.s32 = SAI_TUNNEL_TTL_MODE_PIPE_MODEL;
        tunnel_attrs.push_back(attr);
    }
    else if (decap_ttl_mode == VxlanTunnelTTLMode::UNIFORM)
    {
        attr.id = SAI_TUNNEL_ATTR_DECAP_TTL_MODE;
        attr.value.s32 = SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL;
        tunnel_attrs.push_back(attr);
    }

    if (encap_ttl != 0)
    {
        attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_MODE;
        attr.value.s32 = SAI_TUNNEL_TTL_MODE_PIPE_MODEL;
        tunnel_attrs.push_back(attr);

        attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_VAL;
        attr.value.u8 = encap_ttl;
        tunnel_attrs.push_back(attr);
    }

    sai_object_id_t tunnel_id;
    sai_status_t status = sai_tunnel_api->create_tunnel(
                                &tunnel_id,
                                gSwitchId,
                                static_cast<uint32_t>(tunnel_attrs.size()),
                                tunnel_attrs.data()
                          );
    if (status != SAI_STATUS_SUCCESS)
    {
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_TUNNEL, status);
        if (handle_status != task_success)
        {
            SWSS_LOG_ERROR("Can't create a tunnel object");
            return SAI_NULL_OBJECT_ID;
        }
    }

    return tunnel_id;
}

bool
remove_tunnel(sai_object_id_t tunnel_id)
{
    if (tunnel_id != SAI_NULL_OBJECT_ID)
    {
        sai_status_t status = sai_tunnel_api->remove_tunnel(tunnel_id);
        if (status != SAI_STATUS_SUCCESS)
        {
            task_process_status handle_status = handleSaiRemoveStatus(SAI_API_TUNNEL, status);
            if (handle_status != task_success)
            {
                SWSS_LOG_ERROR("Can't remove a tunnel object");
                return false;
            }
        }
    }
    else
    {
        SWSS_LOG_DEBUG("Tunnel id is NULL.");
    }

    return true;
}

// Create tunnel termination
static sai_object_id_t
create_tunnel_termination(
    sai_object_id_t tunnel_oid,
    sai_ip_address_t srcip,
    sai_ip_address_t *dstip,
    sai_object_id_t default_vrid)
{
    sai_attribute_t attr;
    std::vector<sai_attribute_t> tunnel_attrs;

    if (dstip == nullptr) // It's P2MP tunnel
    {
        attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
        attr.value.s32 = SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP;
        tunnel_attrs.push_back(attr);
    }
    else
    {
        attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
        attr.value.s32 = SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P;
        tunnel_attrs.push_back(attr);

        attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP;
        attr.value.ipaddr = *dstip;
        tunnel_attrs.push_back(attr);
    }

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_VR_ID;
    attr.value.oid = default_vrid;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP;
    attr.value.ipaddr = srcip;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TUNNEL_TYPE;
    attr.value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    tunnel_attrs.push_back(attr);

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID;
    attr.value.oid = tunnel_oid;
    tunnel_attrs.push_back(attr);

    sai_object_id_t term_table_id;
    sai_status_t status = sai_tunnel_api->create_tunnel_term_table_entry(
                                &term_table_id,
                                gSwitchId,
                                static_cast<uint32_t>(tunnel_attrs.size()),
                                tunnel_attrs.data()
                          );
    if (status != SAI_STATUS_SUCCESS)
    {
        task_process_status handle_status = handleSaiCreateStatus(SAI_API_TUNNEL, status);
        if (handle_status != task_success)
        {
            SWSS_LOG_ERROR("Can't create a tunnel term table object");
            return SAI_NULL_OBJECT_ID;
        }
    }

    return term_table_id;
}

bool
remove_tunnel_termination(sai_object_id_t term_table_id)
{
    if (term_table_id != SAI_NULL_OBJECT_ID)
    {
        sai_status_t status = sai_tunnel_api->remove_tunnel_term_table_entry(term_table_id);
        if (status != SAI_STATUS_SUCCESS)
        {
            task_process_status handle_status = handleSaiRemoveStatus(SAI_API_TUNNEL, status);
            if (handle_status != task_success)
            {
                SWSS_LOG_ERROR("Can't remove a tunnel term table object");
                return false;
            }
        }
    }
    else
    {
        SWSS_LOG_DEBUG("Tunnel term table id is NULL.");
    }

    return true;
}

//------------------- VxlanTunnel Implementation --------------------------//

VxlanTunnel::VxlanTunnel(string name, IpAddress srcIp, IpAddress dstIp, tunnel_creation_src_t src, VxlanTunnelTTLMode decap_ttl_mode)
                :tunnel_name_(name), src_ip_(srcIp), dst_ip_(dstIp), src_creation_(src), decap_ttl_mode_(decap_ttl_mode)
{
   VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();

   if (dstIp.isZero())
   {
       tunnel_orch->addVTEP(this, srcIp);
       vtep_ptr = NULL;
   }
   else if (src_creation_ == TNL_CREATION_SRC_EVPN) 
   {
       vtep_ptr = tunnel_orch->getVTEP(srcIp);
       tunnel_orch->addRemoveStateTableEntry(name,srcIp, dstIp,
                                           src, true);
   }
}

VxlanTunnel::~VxlanTunnel()
{
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    tunnel_orch->addRemoveStateTableEntry(tunnel_name_,src_ip_, dst_ip_,
                                          src_creation_, false);
}

sai_object_id_t VxlanTunnel::addEncapMapperEntry(sai_object_id_t obj, uint32_t vni, tunnel_map_type_t type)
{
    const auto encap_id = getEncapMapId(type);
    const auto map_t = tunnel_map_type(type,true);
    return create_tunnel_map_entry(map_t, encap_id, vni, 0, obj, true);
}

sai_object_id_t VxlanTunnel::addDecapMapperEntry(sai_object_id_t obj, uint32_t vni, tunnel_map_type_t type)
{
    const auto decap_id = getDecapMapId(type);
    const auto map_t = tunnel_map_type(type,false);
    return create_tunnel_map_entry(map_t, decap_id, vni, 0, obj);
}

void VxlanTunnel::insertMapperEntry(sai_object_id_t encap, sai_object_id_t decap, uint32_t vni)
{
    tunnel_map_entries_[vni] = std::pair<sai_object_id_t, sai_object_id_t>(encap, decap);
}

std::pair<sai_object_id_t, sai_object_id_t> VxlanTunnel::getMapperEntry(uint32_t vni)
{
    if (tunnel_map_entries_.find(vni) != tunnel_map_entries_.end())
    {
        return tunnel_map_entries_[vni];
    }

    return std::make_pair(SAI_NULL_OBJECT_ID, SAI_NULL_OBJECT_ID);
}

void VxlanTunnel::updateNextHop(IpAddress& ipAddr, MacAddress macAddress, 
                                uint32_t vni, sai_object_id_t nh_id)
{
    auto key = nh_key_t(ipAddr, macAddress, vni);

    SWSS_LOG_INFO("Update NH tunnel for ip %s, mac %s, vni %d",
            ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni);

    auto it = nh_tunnels_.find(key);
    if (it == nh_tunnels_.end())
    {
        nh_tunnels_[key] = {nh_id, 1};
        return;
    } 
    else 
    {
        SWSS_LOG_INFO("Dup Update NH tunnel for ip %s, mac %s, vni %d",
            ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni);
    }

}

sai_object_id_t VxlanTunnel::getNextHop(IpAddress& ipAddr, 
                                        MacAddress macAddress, uint32_t vni) const
{
    auto key = nh_key_t(ipAddr, macAddress, vni);

    auto it = nh_tunnels_.find(key);
    if (it == nh_tunnels_.end())
    {
        return SAI_NULL_OBJECT_ID;
    }

    return nh_tunnels_.at(key).nh_id;
}

void VxlanTunnel::incNextHopRefCount(IpAddress& ipAddr, MacAddress macAddress, uint32_t vni)
{
    auto key = nh_key_t(ipAddr, macAddress, vni);
    nh_tunnels_[key].ref_count ++;
    SWSS_LOG_INFO("refcnt increment NH tunnel for ip %s, mac %s, vni %d, ref_count %d",
            ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni,
            nh_tunnels_[key].ref_count);

}

void VxlanTunnel::decNextHopRefCount(IpAddress& ipAddr, MacAddress macAddress, uint32_t vni)
{
    auto key = nh_key_t(ipAddr, macAddress, vni);
    nh_tunnels_[key].ref_count --;
    SWSS_LOG_INFO("refcnt decrement NH tunnel for ip %s, mac %s, vni %d, ref_count %d",
                    ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni,
                    nh_tunnels_[key].ref_count);

}

bool VxlanTunnel::removeNextHop(IpAddress& ipAddr, MacAddress macAddress, uint32_t vni)
{
    auto key = nh_key_t(ipAddr, macAddress, vni);

    auto it = nh_tunnels_.find(key);
    if (it == nh_tunnels_.end())
    {
        SWSS_LOG_INFO("remove NH tunnel for ip %s, mac %s, vni %d doesn't exist",
                        ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni);
        return false;
    }

    SWSS_LOG_INFO("remove NH tunnel for ip %s, mac %s, vni %d, ref_count %d",
                    ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni,
                    nh_tunnels_[key].ref_count);

    //Decrement ref count if already exists
    nh_tunnels_[key].ref_count --;

    if (!nh_tunnels_[key].ref_count)
    {
        sai_status_t status = sai_next_hop_api->remove_next_hop(nh_tunnels_[key].nh_id);
        if (status != SAI_STATUS_SUCCESS)
        {
            task_process_status handle_status = handleSaiRemoveStatus(SAI_API_NEXT_HOP, status);
            if (handle_status != task_success)
            {
                SWSS_LOG_ERROR("delete NH tunnel for ip '%s', mac '%s' vni %d failed",
                            ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni);
                return false;
            }
        }

        nh_tunnels_.erase(key);
    }

    SWSS_LOG_INFO("NH tunnel for ip '%s', mac '%s' vni %d updated/deleted",
                    ipAddr.to_string().c_str(), macAddress.to_string().c_str(), vni);

    return true;
}

bool VxlanTunnel::deleteMapperHw(uint8_t mapper_list, tunnel_map_use_t map_src)
{
    bool success = true;
    try
    {
        auto remove_mapper = [&success](sai_object_id_t& mapper_id) {
            if (remove_tunnel_map(mapper_id))
            {
                mapper_id = SAI_NULL_OBJECT_ID;
            }
            else
            {
                success = false;
            }
        };

        if (map_src == TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP)
        {
            if (IS_TUNNELMAP_SET_VLAN(mapper_list))
            {
                remove_mapper(ids_.tunnel_decap_id[TUNNEL_MAP_T_VLAN]);
                remove_mapper(ids_.tunnel_encap_id[TUNNEL_MAP_T_VLAN]);
            }
    
            if (IS_TUNNELMAP_SET_VRF(mapper_list))
            {
                remove_mapper(ids_.tunnel_decap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER]);
                remove_mapper(ids_.tunnel_encap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER]);
            }
    
            if (IS_TUNNELMAP_SET_BRIDGE(mapper_list))
            {
                remove_mapper(ids_.tunnel_decap_id[TUNNEL_MAP_T_BRIDGE]);
                remove_mapper(ids_.tunnel_encap_id[TUNNEL_MAP_T_BRIDGE]);
            }
        }
        else if (map_src == TUNNEL_MAP_USE_COMMON_DECAP_DEDICATED_ENCAP)
        {
            if (IS_TUNNELMAP_SET_VLAN(mapper_list))
            {
                remove_mapper(ids_.tunnel_encap_id[TUNNEL_MAP_T_VLAN]);
            }
    
            if (IS_TUNNELMAP_SET_VRF(mapper_list))
            {
                remove_mapper(ids_.tunnel_encap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER]);
            }
    
            if (IS_TUNNELMAP_SET_BRIDGE(mapper_list))
            {
                remove_mapper(ids_.tunnel_encap_id[TUNNEL_MAP_T_BRIDGE]);
            }
        }
        else if (map_src == TUNNEL_MAP_USE_DECAP_ONLY)
        {
            if (IS_TUNNELMAP_SET_VLAN(mapper_list))
            {
                remove_mapper(ids_.tunnel_decap_id[TUNNEL_MAP_T_VLAN]);
            }
    
            if (IS_TUNNELMAP_SET_VRF(mapper_list))
            {
                remove_mapper(ids_.tunnel_decap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER]);
            }
    
            if (IS_TUNNELMAP_SET_BRIDGE(mapper_list))
            {
                remove_mapper(ids_.tunnel_decap_id[TUNNEL_MAP_T_BRIDGE]);
            }
        }
    }

    catch (const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error deleting mapper %s: %s", tunnel_name_.c_str(), error.what());
        return false;
    }

    return success;
}

bool VxlanTunnel::createMapperHw(uint8_t mapper_list, tunnel_map_use_t map_src)
{
    try
    {
        for (int i=TUNNEL_MAP_T_VLAN; i<TUNNEL_MAP_T_MAX_MAPPER; i++)
        {
            ids_.tunnel_decap_id[i] = SAI_NULL_OBJECT_ID;
            ids_.tunnel_encap_id[i] = SAI_NULL_OBJECT_ID;
        }

        if (TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP == map_src)
        {
            if (IS_TUNNELMAP_SET_VLAN(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VLAN] = create_tunnel_map(MAP_T::VNI_TO_VLAN_ID);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_VLAN] = create_tunnel_map(MAP_T::VLAN_ID_TO_VNI);
                TUNNELMAP_SET_VLAN(encap_dedicated_mappers_);
                TUNNELMAP_SET_VLAN(decap_dedicated_mappers_);
            }

            if (IS_TUNNELMAP_SET_VRF(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER] = create_tunnel_map(MAP_T::VNI_TO_VRID);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER] = create_tunnel_map(MAP_T::VRID_TO_VNI);
                TUNNELMAP_SET_VRF(encap_dedicated_mappers_);
                TUNNELMAP_SET_VRF(decap_dedicated_mappers_);
            }

            if (IS_TUNNELMAP_SET_BRIDGE(mapper_list))
            {
               ids_.tunnel_decap_id[TUNNEL_MAP_T_BRIDGE] = create_tunnel_map(MAP_T::VNI_TO_BRIDGE);
               ids_.tunnel_encap_id[TUNNEL_MAP_T_BRIDGE] = create_tunnel_map(MAP_T::BRIDGE_TO_VNI);
               TUNNELMAP_SET_BRIDGE(encap_dedicated_mappers_);
               TUNNELMAP_SET_BRIDGE(decap_dedicated_mappers_);
            }
        }
        else if (map_src == TUNNEL_MAP_USE_COMMON_DECAP_DEDICATED_ENCAP)
        {
            if (IS_TUNNELMAP_SET_VLAN(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VLAN] = vtep_ptr->getDecapMapId(TUNNEL_MAP_T_VLAN);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_VLAN] = create_tunnel_map(MAP_T::VLAN_ID_TO_VNI);
                TUNNELMAP_SET_VLAN(encap_dedicated_mappers_);
            }

            if (IS_TUNNELMAP_SET_VRF(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER] = vtep_ptr->getDecapMapId(TUNNEL_MAP_T_VIRTUAL_ROUTER);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER] = create_tunnel_map(MAP_T::VRID_TO_VNI);
                TUNNELMAP_SET_VRF(encap_dedicated_mappers_);
            }

            if (IS_TUNNELMAP_SET_BRIDGE(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_BRIDGE] = vtep_ptr->getDecapMapId(TUNNEL_MAP_T_BRIDGE);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_BRIDGE] = create_tunnel_map(MAP_T::BRIDGE_TO_VNI);
                TUNNELMAP_SET_BRIDGE(encap_dedicated_mappers_);
            }
        }
        else if (TUNNEL_MAP_USE_COMMON_ENCAP_DECAP == map_src)
        {
            if (IS_TUNNELMAP_SET_VLAN(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VLAN] = vtep_ptr->getDecapMapId(TUNNEL_MAP_T_VLAN);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_VLAN] = vtep_ptr->getEncapMapId(TUNNEL_MAP_T_VLAN);
            }

            if (IS_TUNNELMAP_SET_VRF(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER] = vtep_ptr->getDecapMapId(TUNNEL_MAP_T_VIRTUAL_ROUTER);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER] = vtep_ptr->getEncapMapId(TUNNEL_MAP_T_VIRTUAL_ROUTER);
            }
 
            if (IS_TUNNELMAP_SET_BRIDGE(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_BRIDGE] = vtep_ptr->getDecapMapId(TUNNEL_MAP_T_BRIDGE);
                ids_.tunnel_encap_id[TUNNEL_MAP_T_BRIDGE] = vtep_ptr->getEncapMapId(TUNNEL_MAP_T_BRIDGE);
            }
        }
        else if (TUNNEL_MAP_USE_DECAP_ONLY == map_src)
        {
            if (IS_TUNNELMAP_SET_VLAN(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VLAN] = create_tunnel_map(MAP_T::VNI_TO_VLAN_ID);
                TUNNELMAP_SET_VLAN(decap_dedicated_mappers_);
            }
 
            if (IS_TUNNELMAP_SET_VRF(mapper_list))
            {
                ids_.tunnel_decap_id[TUNNEL_MAP_T_VIRTUAL_ROUTER] = create_tunnel_map(MAP_T::VNI_TO_VRID);
                TUNNELMAP_SET_VRF(decap_dedicated_mappers_);
            }
 
            if (IS_TUNNELMAP_SET_BRIDGE(mapper_list))
            {
                ids_.tunnel_encap_id[TUNNEL_MAP_T_BRIDGE] = create_tunnel_map(MAP_T::BRIDGE_TO_VNI);
                TUNNELMAP_SET_BRIDGE(decap_dedicated_mappers_);
            }
        }
    }

    catch (const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error creating tunnel %s: %s", tunnel_name_.c_str(), error.what());
        return false;
    }

    return true;
}

bool VxlanTunnel::deleteTunnelHw(uint8_t mapper_list, tunnel_map_use_t map_src, 
                                                                  bool with_term)
{
    bool success = true;
    try
    {
        VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
 
        if (with_term)
        {
            if (!remove_tunnel_termination(ids_.tunnel_term_id))
            {
                success = false;
            }
            else
            {
                ids_.tunnel_term_id = SAI_NULL_OBJECT_ID;
            }
        }

        if (ids_.tunnel_id != SAI_NULL_OBJECT_ID)
        {
            tunnel_orch->removeTunnelFromFlexCounter(ids_.tunnel_id, tunnel_name_);
            if (!remove_tunnel(ids_.tunnel_id))
            {
                success = false;
            }
            else
            {
                ids_.tunnel_id = SAI_NULL_OBJECT_ID;
            }
        }

        if (!deleteMapperHw(mapper_list, map_src))
        {
            success = false;
        }
    }

    catch (const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error deleting tunnel %s: %s", tunnel_name_.c_str(), error.what());
        return false;
    }

    if (!success)
    {
        return false;
    }

    active_ = false;
    return true;
}

//Creation of SAI Tunnel Object with multiple mapper types

bool VxlanTunnel::createTunnelHw(uint8_t mapper_list, tunnel_map_use_t map_src, 
                                                                  bool with_term, sai_uint8_t encap_ttl)
{
    bool p2p = false;

    try
    {
        VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
        sai_ip_address_t ips, ipd, *ip=nullptr;
        swss::copy(ips, src_ip_);

        createMapperHw(mapper_list, map_src);

        ip = nullptr;
        if (!dst_ip_.isZero())
        {
            swss::copy(ipd, dst_ip_);
            ip = &ipd;
            p2p = (src_creation_ == TNL_CREATION_SRC_EVPN)? true:false;
            SWSS_LOG_WARN("creation src = %d",src_creation_);
        }

        ids_.tunnel_id = create_tunnel(&ids_, &ips, ip, gUnderlayIfId, p2p, decap_ttl_mode_, encap_ttl);

        if (ids_.tunnel_id != SAI_NULL_OBJECT_ID)
        {
            tunnel_orch->addTunnelToFlexCounter(ids_.tunnel_id, tunnel_name_);
        }
        else
        {
            // Undo changes in createMapperHw if create_tunnel fails.
            deleteMapperHw(mapper_list, map_src);
            ids_.tunnel_id = SAI_NULL_OBJECT_ID;
            ids_.tunnel_term_id = SAI_NULL_OBJECT_ID;
            active_ = false;
            return false;
        }

        if (with_term)
        {
            ids_.tunnel_term_id = create_tunnel_termination(ids_.tunnel_id, ips, 
                                                            ip, gVirtualRouterId);
            if (ids_.tunnel_term_id == SAI_NULL_OBJECT_ID)
            {
                // Undo changes if create_tunnel_termination fails
                tunnel_orch->removeTunnelFromFlexCounter(ids_.tunnel_id, tunnel_name_);
                remove_tunnel(ids_.tunnel_id);
                deleteMapperHw(mapper_list, map_src);
                ids_.tunnel_id = SAI_NULL_OBJECT_ID;
                active_ = false;
                return false;
            }
        }

        active_ = true;
    }

    catch (const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error creating tunnel %s: %s", tunnel_name_.c_str(), error.what());
        return false;
    }

    SWSS_LOG_INFO("Vxlan tunnel '%s' was created", tunnel_name_.c_str());
    return true;
}

void VxlanTunnel::deletePendingSIPTunnel()
{
    if (!del_tnl_hw_pending || vlan_vrf_vni_count != 0 || isTunnelReferenced())
    {
        return;
    }

    uint8_t mapper_list = 0;
    TUNNELMAP_SET_VLAN(mapper_list);
    TUNNELMAP_SET_VRF(mapper_list);
    if (!deleteTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP))
    {
        SWSS_LOG_WARN("Failed to remove the pending SIP Tunnel HW; deletion remains pending");
        return;
    }

    del_tnl_hw_pending = false;
    bridge_port_retry_at_ = {};
    SWSS_LOG_INFO("Removed SIP Tunnel HW which was pending");
}

bool VxlanTunnel::finishPendingSIPDelete()
{
    if (!del_tnl_hw_pending || isTunnelReferenced())
    {
        return true;
    }

    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    Port tunnelPort;
    if (!tunnel_orch->isDipTunnelsSupported() &&
        tunnel_orch->getTunnelPort(getSrcIP().to_string(), tunnelPort, true))
    {
        if (!gPortsOrch->removeBridgePort(tunnelPort))
        {
            return false;
        }
        gPortsOrch->removeTunnel(tunnelPort);
    }
    deletePendingSIPTunnel();
    return true;
}

static const auto BRIDGE_PORT_RETRY_INTERVAL = std::chrono::seconds(10);

bool VxlanTunnel::retryPendingSIPDelete()
{
    if (!del_tnl_hw_pending || isTunnelReferenced())
    {
        return true;
    }

    auto now = std::chrono::steady_clock::now();
    if (now < bridge_port_retry_at_)
    {
        return false;
    }
    if (finishPendingSIPDelete())
    {
        return true;
    }
    bridge_port_retry_at_ = now + BRIDGE_PORT_RETRY_INTERVAL;
    return false;
}

int VxlanTunnel::getDipTunnelCnt()
{
    int ret;
  
    ret = (int)tnl_users_.size();
    return ret;
}

void VxlanTunnel::increment_spurious_imr_add(const std::string remote_vtep)
{
    tunnel_refcnt_t tnl_refcnts;

    auto it = tnl_users_.find(remote_vtep); 
    if (it == tnl_users_.end())
    {
        return ; 
    }
    else
    {
        tnl_refcnts = it->second;
        tnl_refcnts.spurious_add_imr_refcnt++;
        tnl_users_[remote_vtep] = tnl_refcnts;
    }
}

void VxlanTunnel::increment_spurious_imr_del(const std::string remote_vtep)
{
    tunnel_refcnt_t tnl_refcnts;

    auto it = tnl_users_.find(remote_vtep); 
    if (it == tnl_users_.end())
    {
        return ; 
    }
    else
    {
        tnl_refcnts = it->second;
        tnl_refcnts.spurious_del_imr_refcnt++;
        tnl_users_[remote_vtep] = tnl_refcnts;
    }
}

int VxlanTunnel::getRemoteEndPointRefCnt(const std::string remote_vtep)
{
    tunnel_refcnt_t tnl_refcnts;

    auto it = tnl_users_.find(remote_vtep); 
    if (it == tnl_users_.end())
    {
        return -1; 
    }
    else
    {
        tnl_refcnts = it->second;
        return (tnl_refcnts.imr_refcnt + tnl_refcnts.mac_refcnt + tnl_refcnts.ip_refcnt);
    }
}

int VxlanTunnel::getRemoteEndPointIMRRefCnt(const std::string remote_vtep)
{
    tunnel_refcnt_t tnl_refcnts;

    auto it = tnl_users_.find(remote_vtep); 
    if (it == tnl_users_.end())
    {
        return -1; 
    }
    else
    {
        tnl_refcnts = it->second;
        return (tnl_refcnts.imr_refcnt);
    }
}

int VxlanTunnel::getRemoteEndPointIPRefCnt(const std::string remote_vtep)
{
    tunnel_refcnt_t tnl_refcnts;

    auto it = tnl_users_.find(remote_vtep);
    if (it == tnl_users_.end())
    {
        return -1;
    }
    else
    {
        tnl_refcnts = it->second;
        return (tnl_refcnts.ip_refcnt);
    }
}

void VxlanTunnel::updateRemoteEndPointRefCnt(bool inc, tunnel_refcnt_t& tnl_refcnts,
                                        tunnel_user_t usr)
{
    switch(usr)
    {
        case TUNNEL_USER_IMR: 
        {
            if (inc)
            {
                tnl_refcnts.imr_refcnt++;
            }
            else
            {
                tnl_refcnts.imr_refcnt--;
            }
    
            break;
        }
        case TUNNEL_USER_MAC: 
        {
            if (inc)
            {
                tnl_refcnts.mac_refcnt++;
            }
            else
            {
                tnl_refcnts.mac_refcnt--;
            }
    
            break;
        }
        case TUNNEL_USER_IP: 
        {
            if (inc)
            {
                tnl_refcnts.ip_refcnt++;
            }
            else
            {
                tnl_refcnts.ip_refcnt--;
            }
    
            break;
        }
        default : break;
    }
}

void VxlanTunnel::updateRemoteEndPointIpRef(const std::string remote_vtep, bool inc)
{
    tunnel_refcnt_t tnl_refcnts;

    auto it = tnl_users_.find(remote_vtep);
    if (inc)
    {
        if (it == tnl_users_.end())
        {
            memset(&tnl_refcnts, 0, sizeof(tunnel_refcnt_t));
            tnl_refcnts.ip_refcnt++;
            tnl_users_[remote_vtep] = tnl_refcnts;
        }
        else
        {
            it->second.ip_refcnt++;
        }
        SWSS_LOG_DEBUG("Incrementing remote end point %s reference to %d", remote_vtep.c_str(),
                       tnl_users_[remote_vtep].ip_refcnt);
    }
    else
    {
        if (it == tnl_users_.end())
        {
            SWSS_LOG_ERROR("Cannot decrement ref. End point not referenced %s", remote_vtep.c_str());
            return;
        }
        it->second.ip_refcnt--;

        SWSS_LOG_DEBUG("Decrementing remote end point %s reference to %d", remote_vtep.c_str(),
                       it->second.ip_refcnt);
        // tnl_users_.erase should be done by the caller after checking
        // related cleanup dependencies
    }
}

void VxlanTunnel::eraseRemoteEndPoint(const std::string remote_vtep)
{
    auto it = tnl_users_.find(remote_vtep);
    if (it != tnl_users_.end())
    {
        tnl_users_.erase(it);
        SWSS_LOG_INFO("Erased remote endpoint %s from tnl_users_", remote_vtep.c_str());
    }
}

bool VxlanTunnel::createDynamicDIPTunnel(const std::string dip, tunnel_user_t usr)
{
    uint8_t mapper_list = 0;
    tunnel_refcnt_t tnl_refcnts;
    VxlanTunnel* dip_tunnel=NULL;
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    string tunnel_name;

    auto it = tnl_users_.find(dip); 
    if (it == tnl_users_.end())
    {
        tunnel_orch->getTunnelNameFromDIP(dip, tunnel_name);
        auto dipaddr = IpAddress(dip);
        dip_tunnel = (new VxlanTunnel(tunnel_name, src_ip_, dipaddr, TNL_CREATION_SRC_EVPN));
        tunnel_orch->addTunnel(tunnel_name,dip_tunnel);

        TUNNELMAP_SET_VLAN(mapper_list);
        TUNNELMAP_SET_VRF(mapper_list);
        if (!dip_tunnel->createTunnelHw(mapper_list,TUNNEL_MAP_USE_COMMON_ENCAP_DECAP, false))
        {
            SWSS_LOG_ERROR("Failed to create P2P Tunnel remote IP %s", dip.c_str());
            tunnel_orch->delTunnel(tunnel_name);
            return false;
        }

        memset(&tnl_refcnts,0,sizeof(tunnel_refcnt_t));
        updateRemoteEndPointRefCnt(true,tnl_refcnts,usr);
        tnl_users_[dip] = tnl_refcnts;
        SWSS_LOG_NOTICE("Created P2P Tunnel remote IP %s ", dip.c_str());
    }
    else 
    {
        tnl_refcnts = it->second;
        updateRemoteEndPointRefCnt(true,tnl_refcnts,usr);
        tnl_users_[dip] = tnl_refcnts;
    }

    return true;
}

bool VxlanTunnel::deleteDynamicDIPTunnel(const std::string dip, tunnel_user_t usr, 
                                                                bool update_refcnt)
{
    uint8_t mapper_list = 0;
    tunnel_refcnt_t tnl_refcnts;
    VxlanTunnel* dip_tunnel = NULL;
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    Port tunnelPort;
    std::string tunnel_name;

    auto it = tnl_users_.find(dip); 
    if (it != tnl_users_.end())
    {
        tnl_refcnts = it->second;
 
        if (update_refcnt)
        {
            updateRemoteEndPointRefCnt(false,tnl_refcnts,usr);
            tnl_users_[dip] = tnl_refcnts;
        }
 
        SWSS_LOG_INFO("diprefcnt = %d",
                      tnl_refcnts.imr_refcnt + tnl_refcnts.mac_refcnt + tnl_refcnts.ip_refcnt);
        
        if (tnl_refcnts.imr_refcnt + tnl_refcnts.mac_refcnt + tnl_refcnts.ip_refcnt)
        {
            return true;
        }
 
        if (tunnel_orch->getTunnelPort(dip, tunnelPort))
        {
            SWSS_LOG_NOTICE("DIP = %s Not deleting tunnel from HW as tunnelPort is not yet deleted. fdbcount = %d",
                           dip.c_str(),tunnelPort.m_fdb_count);
            return true;
        }
 
        tunnel_orch->getTunnelNameFromDIP(dip, tunnel_name);
        dip_tunnel = tunnel_orch->getVxlanTunnel(tunnel_name);
        if (!dip_tunnel)
        {
            SWSS_LOG_INFO("DIP Tunnel is NULL unexpected");
            return false;
        }
 
        TUNNELMAP_SET_VLAN(mapper_list);
        TUNNELMAP_SET_VRF(mapper_list);
        dip_tunnel->deleteTunnelHw(mapper_list,TUNNEL_MAP_USE_COMMON_ENCAP_DECAP, false);
 
        tnl_users_.erase(dip);
 
        tunnel_orch->delTunnel(tunnel_name);
        SWSS_LOG_NOTICE("P2P Tunnel deleted : %s", tunnel_name.c_str());
    }
    else 
    {
        SWSS_LOG_WARN("Unable to find dynamic tunnel for deletion");
    }

    return true;
}

void VxlanTunnel::cleanupDynamicDIPTunnel(const std::string remote_vtep)
{
    Port tunnelPort;
    string port_tunnel_name;
    VxlanTunnelOrch* vxlan_orch = gDirectory.get<VxlanTunnelOrch*>();
    int ref_cnt = this->getRemoteEndPointRefCnt(remote_vtep);

    SWSS_LOG_DEBUG("DIP:%s diprefcnt = %d",
                  remote_vtep.c_str(), ref_cnt);
    if (ref_cnt == 0) {
        port_tunnel_name =
            vxlan_orch->getTunnelPortName(remote_vtep);
        if (gPortsOrch->getPort(port_tunnel_name,tunnelPort) &&
            tunnelPort.m_fdb_count == 0 &&
            tunnelPort.m_type == Port::TUNNEL) {
            vxlan_orch->deleteTunnelPort(tunnelPort);
        } else {
            this->deleteDynamicDIPTunnel(remote_vtep,
                                         TUNNEL_USER_IMR, false);
        }
    }
}

//------------------- VxlanTunnelOrch Implementation --------------------------//

VxlanTunnelOrch::VxlanTunnelOrch(DBConnector *statedb, DBConnector *db, const std::string& tableName) :
                                 Orch2(db, tableName, request_),
                                 m_stateVxlanTable(statedb, STATE_VXLAN_TUNNEL_TABLE_NAME),
                                 m_appTunnelTable(db, tableName)
{
    uint32_t max_tunnel_modes = 2;
    vector<int32_t>  tunnel_peer_modes(max_tunnel_modes, 0);
    sai_s32_list_t values;
    values.count = max_tunnel_modes;
    values.list = tunnel_peer_modes.data();
    sai_status_t status;

    status = sai_query_attribute_enum_values_capability(gSwitchId, SAI_OBJECT_TYPE_TUNNEL,
                                                        SAI_TUNNEL_ATTR_PEER_MODE, &values);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Unable to get supported tunnel peer modes. Defaulting to P2P");
        is_dip_tunnel_supported = true;
    }
    else
    {
        is_dip_tunnel_supported = false;
        for (uint32_t idx = 0; idx < values.count; idx++)
        {
            if (values.list[idx] == SAI_TUNNEL_PEER_MODE_P2P)
            {
                is_dip_tunnel_supported = true;
                break;
            }
        }
    }

    FieldValueTuple fv;
    string tunnel_rate_plugin = "tunnel_rates.lua";
    m_counter_db = shared_ptr<DBConnector>(new DBConnector("COUNTERS_DB", 0, false, "", true));
    m_asic_db = shared_ptr<DBConnector>(new DBConnector("ASIC_DB", 0));
    try
    {
        string tunnel_rate_script = swss::loadLuaScript(tunnel_rate_plugin);
        string tunnel_rate_sha = swss::loadRedisScript(m_counter_db.get(), tunnel_rate_script);
        fv = FieldValueTuple(TUNNEL_PLUGIN_FIELD, tunnel_rate_sha);
    }
    catch (const runtime_error &e)
    {
        SWSS_LOG_WARN("Tunnel flex counter group plugins was not set successfully: %s", e.what());
    }

    tunnel_stat_manager = g_FlexManagerDirectory.createFlexCounterManager(TUNNEL_STAT_COUNTER_FLEX_COUNTER_GROUP,
                                        StatsMode::READ, TUNNEL_STAT_FLEX_COUNTER_POLLING_INTERVAL_MS, false, fv);

    m_tunnelNameTable = unique_ptr<Table>(new Table(m_counter_db.get(), COUNTERS_TUNNEL_NAME_MAP));
    m_tunnelTypeTable = unique_ptr<Table>(new Table(m_counter_db.get(), COUNTERS_TUNNEL_TYPE_MAP));

    if (gTraditionalFlexCounter)
    {
        m_vidToRidTable = make_unique<Table>(m_asic_db.get(), "VIDTORID");
    }

    auto intervT = timespec { .tv_sec = FLEX_COUNTER_UPD_INTERVAL , .tv_nsec = 0 };
    m_FlexCounterUpdTimer = new SelectableTimer(intervT);
    auto executorT = new ExecutableTimer(m_FlexCounterUpdTimer, this, "FLEX_COUNTER_UPD_TIMER");
    Orch::addExecutor(executorT);

}

VxlanTunnelOrch::~VxlanTunnelOrch()
{
    vxlan_tunnel_table_.clear();
    vtep_table_.clear();
}

void VxlanTunnelOrch::doTask(SelectableTimer &timer)
{
    SWSS_LOG_ENTER();

    for (auto it = m_pendingAddToFlexCntr.begin(); it != m_pendingAddToFlexCntr.end(); )
    {
        string value;
        const auto id = sai_serialize_object_id(it->first);

        if (!gTraditionalFlexCounter || m_vidToRidTable->hget("", id, value))
        {
            SWSS_LOG_INFO("Registering %s, id %s", it->second.c_str(), id.c_str());
            vector<FieldValueTuple> tunnelNameFvs;
            vector<FieldValueTuple> tunnelTypeFvs;
            string type = "SAI_TUNNEL_TYPE_VXLAN";

            tunnelNameFvs.emplace_back(it->second, id);
            tunnelTypeFvs.emplace_back(id, type);

            m_tunnelNameTable->set("", tunnelNameFvs);
            m_tunnelTypeTable->set("", tunnelTypeFvs);
            auto tunnel_stats = generateTunnelCounterStats();

            tunnel_stat_manager->setCounterIdList(it->first, CounterType::TUNNEL,
                                                  tunnel_stats);
            it = m_pendingAddToFlexCntr.erase(it);
        }
        else
        {
            ++it;
        }
    }
}
void VxlanTunnelOrch::addTunnelToFlexCounter(sai_object_id_t oid, const string &name)
{
    m_pendingAddToFlexCntr[oid] = name;
}

void VxlanTunnelOrch::removeTunnelFromFlexCounter(sai_object_id_t oid, const string &name)
{
    SWSS_LOG_ENTER();

    if (oid == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_WARN("Not removing NULL OID to flex for tunnel %s", name.c_str());
        return;
    }

    if (m_pendingAddToFlexCntr.find(oid) != m_pendingAddToFlexCntr.end())
    {
        m_pendingAddToFlexCntr.erase(oid);
        return;
    }

    string sai_oid = sai_serialize_object_id(oid);

    m_tunnelNameTable->hdel("", name);
    m_tunnelTypeTable->hdel("", sai_oid);
    tunnel_stat_manager->clearCounterIdList(oid);
    SWSS_LOG_DEBUG("Unregistered tunnel %s to Flex counter", name.c_str());
}

std::unordered_set<std::string> VxlanTunnelOrch::generateTunnelCounterStats()
{
    std::unordered_set<std::string> counter_stats;

    for (const auto& it: tunnel_stat_ids)
    {
        counter_stats.emplace(sai_serialize_tunnel_stat(it));
    }
    return counter_stats;
}

void VxlanTunnelOrch::generateTunnelCounterMap()
{
    if (m_isTunnelCounterMapGenerated)
    {
        return;
    }

    m_FlexCounterUpdTimer->start();

    m_isTunnelCounterMapGenerated = true;
}

sai_object_id_t
VxlanTunnelOrch::createNextHopTunnel(string tunnelName, IpAddress& ipAddr, 
                                     MacAddress macAddress, uint32_t vni)
{
    SWSS_LOG_ENTER();

    if (!isTunnelExists(tunnelName))
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' does not exists", tunnelName.c_str());
        return SAI_NULL_OBJECT_ID;
    }

    auto tunnel_obj = getVxlanTunnel(tunnelName);
    sai_object_id_t nh_id, tunnel_id = tunnel_obj->getTunnelId();

    if ((nh_id = tunnel_obj->getNextHop(ipAddr, macAddress, vni)) != SAI_NULL_OBJECT_ID)
    {
        tunnel_obj->incNextHopRefCount(ipAddr, macAddress, vni);
        return nh_id;
    }

    SWSS_LOG_NOTICE("NH tunnel create for %s, ip %s, mac %s, vni %d",
                    tunnelName.c_str(), ipAddr.to_string().c_str(), 
                    macAddress.to_string().c_str(), vni);

    sai_ip_address_t host_ip;
    swss::copy(host_ip, ipAddr);

    sai_mac_t mac, *macptr = nullptr;
    if (macAddress)
    {
        memcpy(mac, macAddress.getMac(), ETHER_ADDR_LEN);
        macptr = &mac;
    }

    sai_status_t status = create_nexthop_tunnel(host_ip, vni, macptr, tunnel_id, &nh_id);
    if (status != SAI_STATUS_SUCCESS)
    {
        // handleSaiCreateStatus() maps some statuses (e.g. ITEM_NOT_FOUND) to task_success,
        // but no next hop exists and sairedis has already released nh_id, so never cache it.
        handleSaiCreateStatus(SAI_API_NEXT_HOP, status);
        SWSS_LOG_ERROR("NH vxlan tunnel create failed for %s, ip %s, mac %s, vni %d, rv:%d",
                    tunnelName.c_str(), ipAddr.to_string().c_str(),
                    macAddress.to_string().c_str(), vni, status);
        return SAI_NULL_OBJECT_ID;
    }

    //Store the nh tunnel id
    tunnel_obj->updateNextHop(ipAddr, macAddress, vni, nh_id);

    SWSS_LOG_INFO("NH vxlan tunnel was created for %s, id 0x%" PRIx64, tunnelName.c_str(), nh_id);
    return nh_id;
}

bool
VxlanTunnelOrch::removeNextHopTunnel(string tunnelName, IpAddress& ipAddr, MacAddress macAddress, uint32_t vni)
{
    SWSS_LOG_ENTER();

    SWSS_LOG_NOTICE("NH tunnel remove for %s, ip %s, mac %s, vni %d",
                    tunnelName.c_str(), ipAddr.to_string().c_str(), 
                    macAddress.to_string().c_str(), vni);

    if (!isTunnelExists(tunnelName))
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' does not exists", tunnelName.c_str());
        return false;
    }

    auto tunnel_obj = getVxlanTunnel(tunnelName);

    //Delete request for the nh tunnel id
    return tunnel_obj->removeNextHop(ipAddr, macAddress, vni);
}

bool VxlanTunnelOrch::createVxlanTunnelMap(string tunnelName, tunnel_map_type_t map, uint32_t vni,
                                           sai_object_id_t encap, sai_object_id_t decap, uint8_t encap_ttl)
{
    SWSS_LOG_ENTER();

    if (!isTunnelExists(tunnelName))
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' does not exists", tunnelName.c_str());
        return false;
    }

    auto tunnel_obj = getVxlanTunnel(tunnelName);
    bool tunnel_created = false;

    if (!tunnel_obj->isActive())
    {
        if (map == TUNNEL_MAP_T_VIRTUAL_ROUTER)
        {
            uint8_t mapper_list = 0;
            TUNNELMAP_SET_VLAN(mapper_list);
            TUNNELMAP_SET_VRF(mapper_list);
            tunnel_created = tunnel_obj->createTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP , true, encap_ttl);
            if (!tunnel_created)
            {
                return false;
            }
        }
        else if (map == TUNNEL_MAP_T_BRIDGE)
        {
            uint8_t mapper_list = 0;
            TUNNELMAP_SET_BRIDGE(mapper_list);
            tunnel_created = tunnel_obj->createTunnelHw(mapper_list,  TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP, true, encap_ttl);
            if (!tunnel_created)
            {
                return false;
            }
        }
    }

    tunnel_obj->vlan_vrf_vni_count++;

    try
    {
        /*
         * Create encap and decap mapper
         */
        auto encap_id = tunnel_obj->addEncapMapperEntry(encap, vni);
        auto decap_id = tunnel_obj->addDecapMapperEntry(decap, vni);

        tunnel_obj->insertMapperEntry(encap_id, decap_id, vni);

        SWSS_LOG_DEBUG("Vxlan tunnel encap entry '%" PRIx64 "' decap entry '0x%" PRIx64 "'", encap_id, decap_id);
    }
    catch(const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error adding tunnel map entry. Tunnel: %s. Error: %s",
                       tunnelName.c_str(), error.what());
        return false;
    }

    SWSS_LOG_NOTICE("Vxlan map for tunnel '%s' and vni '%d' was created",
            tunnelName.c_str(), vni);
    return true;
}

bool VxlanTunnelOrch::removeVxlanTunnelMap(string tunnelName, uint32_t vni)
{
    SWSS_LOG_ENTER();

    if (!isTunnelExists(tunnelName))
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' does not exists", tunnelName.c_str());
        return false;
    }

    auto tunnel_obj = getVxlanTunnel(tunnelName);

    if (!tunnel_obj->isActive())
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' is not Active", tunnelName.c_str());
        return false;
    }

    try
    {
        /*
         * Delete encap and decap mapper
         */

        std::pair<sai_object_id_t, sai_object_id_t> mapper = tunnel_obj->getMapperEntry(vni);

        remove_tunnel_map_entry(mapper.first);
        remove_tunnel_map_entry(mapper.second);

        SWSS_LOG_DEBUG("Vxlan tunnel encap entry '%" PRIx64 "' decap entry '0x%" PRIx64 "'", mapper.first, mapper.second);
    }
    catch(const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error removing tunnel map entry. Tunnel: %s. Error: %s",
                       tunnelName.c_str(), error.what());
        return false;
    }

    // Update the map count and if this is the last mapping entry 
    // make SAI calls to delete the tunnel and tunnel termination objects.

    tunnel_obj->vlan_vrf_vni_count--;
    if (tunnel_obj->vlan_vrf_vni_count == 0)
    {
       uint8_t mapper_list = 0;

       TUNNELMAP_SET_VLAN(mapper_list);
       TUNNELMAP_SET_VRF(mapper_list);

       tunnel_obj->deleteTunnelHw(mapper_list, TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP);
    }

    SWSS_LOG_NOTICE("Vxlan map entry deleted for tunnel '%s' with vni '%d'", tunnelName.c_str(), vni);
    return true;
}

bool VxlanTunnelOrch::removeTunnelMapReference(const string& tunnelName)
{
    SWSS_LOG_ENTER();

    if (!isTunnelExists(tunnelName))
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' doesn't exist", tunnelName.c_str());
        return false;
    }

    auto tunnel_obj = getVxlanTunnel(tunnelName);
    if (tunnel_obj->vlan_vrf_vni_count == 0)
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' has no map reference to remove", tunnelName.c_str());
        return true;
    }

    tunnel_obj->vlan_vrf_vni_count--;
    SWSS_LOG_NOTICE("Vxlan tunnel '%s' VNI map reference count = %u",
                    tunnelName.c_str(), tunnel_obj->vlan_vrf_vni_count);

    if (tunnel_obj->vlan_vrf_vni_count != 0)
    {
        return true;
    }

    // Once the final local map is gone, retain explicit cleanup ownership until
    // every software and hardware object has been removed successfully.
    tunnel_obj->del_tnl_hw_pending = true;
    if (tunnel_obj->isTunnelReferenced())
    {
        if (isDipTunnelsSupported())
        {
            SWSS_LOG_WARN("Postponing the SIP Tunnel HW deletion DIP Tunnel count = %d",
                          tunnel_obj->getDipTunnelCnt());
        }
        else
        {
            SWSS_LOG_WARN("Postponing the SIP Tunnel HW deletion while remote references remain");
        }
        return true;
    }

    return cleanupPendingTunnel(tunnelName);
}

bool VxlanTunnelOrch::cleanupPendingTunnel(const string& tunnelName)
{
    if (!isTunnelExists(tunnelName))
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' doesn't exist", tunnelName.c_str());
        return false;
    }

    auto tunnel_obj = getVxlanTunnel(tunnelName);
    if (!tunnel_obj->del_tnl_hw_pending)
    {
        return true;
    }

    if (tunnel_obj->vlan_vrf_vni_count != 0 || tunnel_obj->isTunnelReferenced())
    {
        return false;
    }

    // Retried on every pass by a held map DEL or SET: a refused bridge port waits for the retry interval.
    tunnel_obj->retryPendingSIPDelete();
    return !tunnel_obj->del_tnl_hw_pending;
}

static IpAddress defaultTunnelDstIp(const IpAddress& src_ip)
{
    return src_ip.isV4() ? IpAddress("0.0.0.0") : IpAddress("::");
}

static bool parseTunnelTtlMode(const std::string& ttl_mode_str, VxlanTunnelTTLMode& ttl_mode)
{
    if (ttl_mode_str == "uniform")
    {
        ttl_mode = VxlanTunnelTTLMode::UNIFORM;
    }
    else if (ttl_mode_str == "pipe")
    {
        ttl_mode = VxlanTunnelTTLMode::PIPE;
    }
    else
    {
        return false;
    }
    return true;
}

bool VxlanTunnelOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    auto src_ip = request.getAttrIP("src_ip");

    IpAddress dst_ip;
    auto attr_names = request.getAttrFieldNames();
    if (attr_names.count("dst_ip") == 0)
    {
        dst_ip = defaultTunnelDstIp(src_ip);
    }
    else
    {
        dst_ip = request.getAttrIP("dst_ip");
        if ((src_ip.isV4() && !dst_ip.isV4()) ||
               (!src_ip.isV4() && dst_ip.isV4())) {
            SWSS_LOG_ERROR("Format mismatch: 'src_ip' and 'dst_ip' must be of the same family");
            return true;
	}
    }
    const auto& tunnel_name = request.getKeyString(0);
    VxlanTunnelTTLMode ttl_mode = VxlanTunnelTTLMode::NOT_SET;
    if (attr_names.find("ttl_mode") != attr_names.end())
    {
        string ttl_mode_str = request.getAttrString("ttl_mode");
        if (!parseTunnelTtlMode(ttl_mode_str, ttl_mode))
        {
            SWSS_LOG_ERROR("Invalid ttl_mode '%s' for the VxLAN tunnel '%s'", ttl_mode_str.c_str(), tunnel_name.c_str());
            return true;
        }
    }

    if (isTunnelExists(tunnel_name))
    {
        // Also the SET behind a held DEL that was just dropped as stale.
        if (getVxlanTunnel(tunnel_name)->hasConfig(src_ip, dst_ip, ttl_mode))
        {
            SWSS_LOG_INFO("Vxlan tunnel '%s' already exists", tunnel_name.c_str());
            return true;
        }
        // Behind a held DEL of the old tunnel, other attributes wait for that DEL to finish.
        if (m_heldDeletes.count(tunnel_name))
        {
            SWSS_LOG_INFO("Vxlan tunnel '%s' waits for its held delete", tunnel_name.c_str());
            return false;
        }
        SWSS_LOG_ERROR("Vxlan tunnel '%s' is already exists", tunnel_name.c_str());
        return true;
    }

    vxlan_tunnel_table_[tunnel_name] = std::unique_ptr<VxlanTunnel>(new VxlanTunnel(tunnel_name, src_ip, dst_ip, TNL_CREATION_SRC_CLI, ttl_mode));

    SWSS_LOG_NOTICE("Vxlan tunnel '%s' was added", tunnel_name.c_str());

    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    if (evpn_orch)
    {
        evpn_orch->bindCreatedTunnel(tunnel_name);
    }
    return true;
}

bool VxlanTunnelOrch::isTunnelRowReplaced(const std::string& tunnel_name)
{
    std::vector<FieldValueTuple> fvs;
    return isTunnelExists(tunnel_name) && m_appTunnelTable.get(tunnel_name, fvs) &&
           !isTunnelRowBack(tunnel_name, *getVxlanTunnel(tunnel_name));
}

bool VxlanTunnelOrch::isTunnelRowBack(const std::string& tunnel_name, const VxlanTunnel& tunnel)
{
    std::vector<FieldValueTuple> fvs;
    if (!m_appTunnelTable.get(tunnel_name, fvs))
    {
        return false;
    }

    IpAddress src_ip, dst_ip;
    bool has_src = false, has_dst = false;
    VxlanTunnelTTLMode ttl_mode = VxlanTunnelTTLMode::NOT_SET;
    try
    {
        for (const auto& fv : fvs)
        {
            if (fvField(fv) == "src_ip")
            {
                src_ip = IpAddress(fvValue(fv));
                has_src = true;
            }
            else if (fvField(fv) == "dst_ip")
            {
                dst_ip = IpAddress(fvValue(fv));
                has_dst = true;
            }
            else if (fvField(fv) == "ttl_mode" && !parseTunnelTtlMode(fvValue(fv), ttl_mode))
            {
                return false;
            }
        }
    }
    catch (const std::invalid_argument &)
    {
        return false;
    }

    if (!has_src)
    {
        return false;
    }
    return tunnel.hasConfig(src_ip, has_dst ? dst_ip : defaultTunnelDstIp(src_ip), ttl_mode);
}

bool VxlanTunnelOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    const auto& tunnel_name = request.getKeyString(0);

    if (!isTunnelExists(tunnel_name))
    {
        SWSS_LOG_ERROR("Vxlan tunnel '%s' doesn't exist", tunnel_name.c_str());
        m_heldDeletes.erase(tunnel_name);
        return true;
    }

    auto vtep_ptr = getVxlanTunnel(tunnel_name);
    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    bool nvo_uses_it = evpn_orch && evpn_orch->getEVPNVtep() == vtep_ptr;
    string held;
    // A hw delete left pending by a refused bridge port may have no other retry left than this DEL, so the DEL
    // is not dropped as stale while the bridge port is refused.
    bool bridge_port_refused = false;
    if (vtep_ptr->del_tnl_hw_pending && vtep_ptr->vlan_vrf_vni_count == 0)
    {
        bridge_port_refused = !vtep_ptr->retryPendingSIPDelete();
    }
    if (vtep_ptr->del_tnl_hw_pending)
    {
        held = "hw delete is pending";
    }
    else if (vtep_ptr->vlan_vrf_vni_count > 0)
    {
        // The last map DEL removes the tunnel hw: erasing the tunnel before it would leave the SAI tunnel behind.
        held = "VNI maps still use it";
    }
    else if (nvo_uses_it)
    {
        held = "the EVPN NVO still uses it";
    }

    // As for the NVO: a held DEL is retried ahead of a later SET of the same tunnel. A row back with the
    // tunnel's attributes means it is wanted again: the DEL is stale, and the SET finds the tunnel as it is.
    if (!bridge_port_refused && (!held.empty() || m_heldDeletes.count(tunnel_name)) &&
        isTunnelRowBack(tunnel_name, *vtep_ptr))
    {
        SWSS_LOG_NOTICE("Vxlan tunnel '%s' was re-created, stale delete dropped", tunnel_name.c_str());
        m_heldDeletes.erase(tunnel_name);
        return true;
    }

    // The NVO's users release the tunnel through it, so the NVO lets go of it only once they are gone. It stays
    // bound while maps hold the DEL: were that DEL dropped as stale later, nothing would bind the NVO again.
    if (nvo_uses_it && vtep_ptr->vlan_vrf_vni_count == 0 && evpn_orch->releaseForTunnelDelete())
    {
        held.clear();
    }

    if (!held.empty())
    {
        // Retried on every pass: log only a new reason.
        auto &last = m_heldDeletes[tunnel_name];
        if (last != held)
        {
            SWSS_LOG_WARN("VTEP %s not deleted as %s", tunnel_name.c_str(), held.c_str());
            last = held;
        }
        return false;
    }

    m_heldDeletes.erase(tunnel_name);
    vxlan_tunnel_table_.erase(tunnel_name);

    SWSS_LOG_NOTICE("Vxlan tunnel '%s' was removed", tunnel_name.c_str());

    return true;
}

bool  VxlanTunnelOrch::addTunnelUser(const std::string remote_vtep, uint32_t vni_id, 
                                    uint32_t vlan, tunnel_user_t usr,
                                    sai_object_id_t vrf_id)
{
    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    VxlanTunnel* dip_tunnel=NULL;
    Port tunport;
    string tunnel_name;

    if (TUNNEL_USER_MAC == usr) return true;

    auto vtep_ptr = evpn_orch->getEVPNVtep();

    if (!vtep_ptr)
    {
        SWSS_LOG_WARN("Unable to find EVPN VTEP. user=%d remote_vtep=%s",
                     usr,remote_vtep.c_str());
        return false;
    }

    if (!vtep_ptr->isActive())
    {
        SWSS_LOG_WARN("VTEP not yet active.user=%d remote_vtep=%s",
                      usr,remote_vtep.c_str()); 
        return false;
    }

    if (!isDipTunnelsSupported())
    {
        vtep_ptr->updateRemoteEndPointIpRef(remote_vtep, true);
        return true;
    }

    if (!vtep_ptr->createDynamicDIPTunnel(remote_vtep, usr))
    {
        return false;
    }

    getTunnelNameFromDIP(remote_vtep, tunnel_name);
    dip_tunnel = getVxlanTunnel(tunnel_name);

    SWSS_LOG_NOTICE("diprefcnt for remote %s = %d [imr:%d ip:%d]",
                     remote_vtep.c_str(),
                     vtep_ptr->getRemoteEndPointRefCnt(remote_vtep),
                     vtep_ptr->getRemoteEndPointIMRRefCnt(remote_vtep),
                     vtep_ptr->getRemoteEndPointIPRefCnt(remote_vtep));

    if (!getTunnelPort(remote_vtep, tunport))
    {
        Port tunnelPort;
        auto port_tunnel_name = getTunnelPortName(remote_vtep);
        gPortsOrch->addTunnel(port_tunnel_name,dip_tunnel->getTunnelId(), false);
        gPortsOrch->getPort(port_tunnel_name,tunnelPort);
        if (!gPortsOrch->addBridgePort(tunnelPort))
        {
            SWSS_LOG_ERROR("Failed to add bridge port for remote VTEP %s", remote_vtep.c_str());
            gPortsOrch->removeTunnel(tunnelPort);
            vtep_ptr->deleteDynamicDIPTunnel(remote_vtep, usr);
            return false;
        }
    }

    return true;
}

bool  VxlanTunnelOrch::delTunnelUser(const std::string remote_vtep, uint32_t vni_id, 
                                    uint32_t vlan, tunnel_user_t usr,
                                    sai_object_id_t vrf_id)
{
    if (TUNNEL_USER_MAC == usr) return true;

    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    auto vtep_ptr = evpn_orch->getEVPNVtep();

    if (!vtep_ptr) 
    {
        SWSS_LOG_WARN("Unable to find VTEP. remote=%s vlan=%d usr=%d",
                                         remote_vtep.c_str(), vlan, usr);
        return true;
    }

    Port tunnelPort;
    bool ret;
    string port_tunnel_name;

    if (!isDipTunnelsSupported())
    {
        port_tunnel_name = getTunnelPortName(vtep_ptr->getSrcIP().to_string(), true);
        gPortsOrch->getPort(port_tunnel_name,tunnelPort);
        vtep_ptr->updateRemoteEndPointIpRef(remote_vtep, false);
        // Clean up tnl_users_ entry if refcount reaches zero
        if (vtep_ptr->getRemoteEndPointRefCnt(remote_vtep) == 0)
        {
            vtep_ptr->eraseRemoteEndPoint(remote_vtep);
        }
        if (!vtep_ptr->finishPendingSIPDelete())
        {
            SWSS_LOG_ERROR("Remove Bridge port failed for source vtep = %s, SIP tunnel hw delete stays pending",
                           port_tunnel_name.c_str());
        }
        return true;
    }

    port_tunnel_name = getTunnelPortName(remote_vtep);
    if (gPortsOrch->getPort(port_tunnel_name,tunnelPort) &&
        (vtep_ptr->getRemoteEndPointRefCnt(remote_vtep) == 1) &&
        tunnelPort.m_fdb_count == 0)
    {
        ret = gPortsOrch->removeBridgePort(tunnelPort);
        if (!ret) 
        {
            SWSS_LOG_ERROR("Remove Bridge port failed for remote = %s fdbcount = %d", 
                        remote_vtep.c_str(), tunnelPort.m_fdb_count);
            return true;
        }
    
        gPortsOrch->removeTunnel(tunnelPort);
    }

    vtep_ptr->deleteDynamicDIPTunnel(remote_vtep, usr);
    SWSS_LOG_NOTICE("diprefcnt for remote %s = %d",
                     remote_vtep.c_str(), vtep_ptr->getRemoteEndPointRefCnt(remote_vtep));

    vtep_ptr->deletePendingSIPTunnel();

    return true;
}

void VxlanTunnelOrch::deleteTunnelPort(Port &tunnelPort)
{
    bool ret;
    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    std::string remote_vtep;
    int refcnt;

    auto vtep_ptr = evpn_orch->getEVPNVtep();

    if (!vtep_ptr) 
    {
        SWSS_LOG_WARN("Unable to find VTEP. tunnelPort=%s",tunnelPort.m_alias.c_str());
        return;
    }

    /* P2MP scenario where P2MP tunnel port is used for FDB learning */
    if (!isDipTunnelsSupported())
    {
        if (!vtep_ptr->finishPendingSIPDelete())
        {
            SWSS_LOG_ERROR("Remove Bridge port failed for source vtep = %s, SIP tunnel hw delete stays pending",
                           tunnelPort.m_alias.c_str());
        }
        return;
    }
    getTunnelDIPFromPort(tunnelPort, remote_vtep);

    //If there are IMR/IP routes to the remote VTEP then ignore this call
    refcnt = vtep_ptr->getRemoteEndPointRefCnt(remote_vtep);
    if (refcnt > 0)
    {
        SWSS_LOG_INFO("Tunnel bridge port not removed. remote = %s refcnt = %d", 
                                                    remote_vtep.c_str(), refcnt);
        return;
    }

    // Remove Bridge port and Port objects for this DIP tunnel
    ret = gPortsOrch->removeBridgePort(tunnelPort);
    if (!ret) 
    {
        SWSS_LOG_ERROR("Remove Bridge port failed for remote = %s fdbcount = %d", 
                       remote_vtep.c_str(), tunnelPort.m_fdb_count);
        return;
    }
    gPortsOrch->removeTunnel(tunnelPort);

    // Remove DIP Tunnel HW 
    vtep_ptr->deleteDynamicDIPTunnel(remote_vtep, TUNNEL_USER_IMR, false);
    SWSS_LOG_NOTICE("diprefcnt for remote %s = %d",
                    remote_vtep.c_str(), vtep_ptr->getRemoteEndPointRefCnt(remote_vtep));
    // Remove SIP Tunnel HW which might be pending on delete
    vtep_ptr->deletePendingSIPTunnel();

    return ;
}

std::string VxlanTunnelOrch::getTunnelPortName(const std::string& vtep, bool local)
{
    
    std::string tunnelPortName;
    if (local)
    {
        tunnelPortName = LOCAL_TUNNEL_PORT_PREFIX + vtep;
    }
    else
    {
        tunnelPortName = EVPN_TUNNEL_PORT_PREFIX + vtep;
    }
    return tunnelPortName;
}

void VxlanTunnelOrch::getTunnelNameFromDIP(const string& dip, string& tunnel_name)
{
    tunnel_name = EVPN_TUNNEL_NAME_PREFIX + dip;
    return;
}

void VxlanTunnelOrch::getTunnelNameFromPort(string& tunnel_portname, string& tunnel_name)
{
    tunnel_name = tunnel_portname;
    tunnel_name.erase(0, sizeof("Port_")-1);
 
    SWSS_LOG_DEBUG("tunnel name = %s",tunnel_name.c_str());
 
    return;
}

void VxlanTunnelOrch:: getTunnelDIPFromPort(Port& tunnelPort, string& remote_vtep)
{
    remote_vtep = tunnelPort.m_alias;
    remote_vtep.erase(0,sizeof(EVPN_TUNNEL_PORT_PREFIX)-1);
}


void VxlanTunnelOrch::updateDbTunnelOperStatus(string tunnel_portname, 
                                               sai_port_oper_status_t status)
{
    std::vector<FieldValueTuple> fvVector;
    std::string tunnel_name;
 
    if (status == SAI_PORT_OPER_STATUS_UP)
    {
        fvVector.emplace_back("operstatus", "up");
    }
    else
    {
        fvVector.emplace_back("operstatus", "down");
    }
 
    getTunnelNameFromPort(tunnel_portname, tunnel_name);
 
    m_stateVxlanTable.set(tunnel_name, fvVector);
}

void VxlanTunnelOrch::addRemoveStateTableEntry(string tunnel_name, 
                                           IpAddress& sip, IpAddress& dip, 
                                           tunnel_creation_src_t src, bool add)

{
    std::vector<FieldValueTuple> fvVector, tmpFvVector;
    WarmStart::WarmStartState state;

    WarmStart::getWarmStartState("orchagent",state);

    if (add)
    {
      // Add tunnel entry only for non-warmboot case or WB with new tunnel coming up
      // during WB
      if ( (state != WarmStart::INITIALIZED) || 
           !m_stateVxlanTable.get(tunnel_name, tmpFvVector))
      {
          fvVector.emplace_back("src_ip", (sip.to_string()).c_str());
          fvVector.emplace_back("dst_ip", (dip.to_string()).c_str());
  
          if (src == TNL_CREATION_SRC_CLI)
          {
              fvVector.emplace_back("tnl_src", "CLI");
          }
          else 
          {
              fvVector.emplace_back("tnl_src", "EVPN");
          }
  
          fvVector.emplace_back("operstatus", "down");
          m_stateVxlanTable.set(tunnel_name, fvVector);
          SWSS_LOG_INFO("adding tunnel %s during warmboot", tunnel_name.c_str());
      }
      else
      {
          SWSS_LOG_NOTICE("Skip adding tunnel %s during warmboot", tunnel_name.c_str());
      }
    }
    else
    {
        m_stateVxlanTable.del(tunnel_name);
    }
}

bool VxlanTunnelOrch::getTunnelPort(const std::string& vtep,Port& tunnelPort, bool local)
{
    auto port_tunnel_name = getTunnelPortName(vtep, local);

    bool ret = gPortsOrch->getPort(port_tunnel_name,tunnelPort);

    SWSS_LOG_INFO("getTunnelPort and getPort return ret=%d name=%s",
                  ret,port_tunnel_name.c_str());

    return ret;
}

bool VxlanTunnel::isTunnelReferenced()
{
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    auto src_vtep = getSrcIP().to_string();
    auto port_tunnel_name = tunnel_orch->getTunnelPortName(src_vtep, true);
    bool ret;
    Port tunnelPort;
    bool dip_tunnels_used = tunnel_orch->isDipTunnelsSupported();

    if (dip_tunnels_used)
    {
        return (getDipTunnelCnt() != 0);
    }
    else
    {
        ret = gPortsOrch->getPort(port_tunnel_name, tunnelPort);
        if (!ret)
        {
            SWSS_LOG_ERROR("Get port failed for source vtep %s", port_tunnel_name.c_str());
            return false;
        }
        if (tunnelPort.m_fdb_count != 0)
        {
	    return true;
        }
        /* Bridge port will have reference since on IMET routes reception L2MC group member
           would be created with end point IP and the P2MP tunnel bridge port */

        if (gPortsOrch->getBridgePortReferenceCount(tunnelPort) != 0)
        {
            return true;
        }
        /* If there are routes pointing to the tunnel */
        if (!tnl_users_.empty())
        {
            return true;
        }
    }
    return false;
}

//------------------- VXLAN_TUNNEL_MAP Table --------------------------//

bool VxlanTunnelMapOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    sai_vlan_id_t vlan_id = (sai_vlan_id_t)request.getAttrVlan("vlan");
    Port tempPort;
    bool isL3Vni = false;

    const auto full_tunnel_map_entry_name = request.getFullKey();
    SWSS_LOG_INFO("Full name = %s",full_tunnel_map_entry_name.c_str());

    if (isTunnelMapExists(full_tunnel_map_entry_name))
    {
        // A DEL merged with this re-add while the tunnel's DEL is held. Once APPL_DB holds the tunnel with other
        // attributes, remove the map so that DEL can finish: the map goes on the tunnel configured next. Until the
        // row is back the SET waits, and a stale DEL is dropped on its retry first.
        const auto map_tunnel_name = request.getKeyString(0);
        VxlanTunnelOrch* map_tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
        if (map_tunnel_orch->isDeleteHeld(map_tunnel_name))
        {
            // The SET stays pending either way: the held DEL finishes once the map is removed, and the map then
            // goes on the next tunnel.
            if (map_tunnel_orch->isTunnelRowReplaced(map_tunnel_name) &&
                removeMap(map_tunnel_name, request.getKeyString(1), full_tunnel_map_entry_name))
            {
                SWSS_LOG_NOTICE("Vxlan tunnel map '%s' is removed for the held delete of its tunnel and added again",
                                full_tunnel_map_entry_name.c_str());
            }
            return false;
        }
        // Also a DEL merged with this re-add before orchagent read the table: the map stays as it is.
        const auto &map = vxlan_tunnel_map_table_[full_tunnel_map_entry_name];
        if (map.vlan_id == vlan_id && map.vni_id == request.getAttrUint("vni"))
        {
            SWSS_LOG_INFO("Vxlan tunnel map '%s' already exists", full_tunnel_map_entry_name.c_str());
            return true;
        }
        SWSS_LOG_ERROR("Vxlan tunnel map '%s' already exist", 
                      full_tunnel_map_entry_name.c_str());
        return true;
    }

    if (!gPortsOrch->getVlanByVlanId(vlan_id, tempPort))
    {
        SWSS_LOG_WARN("Vxlan tunnel map vlan id doesn't exist: %d", vlan_id);
        return false;
    }

    auto vni_id  = static_cast<sai_uint32_t>(request.getAttrUint("vni"));
    if (vni_id > MAX_VNI_ID)
    {
        SWSS_LOG_ERROR("Vxlan tunnel map vni id is too big: %d", vni_id);
        return true;
    }

    auto tunnel_name = request.getKeyString(0);
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    if (!tunnel_orch->isTunnelExists(tunnel_name))
    {
        SWSS_LOG_WARN("Vxlan tunnel '%s' doesn't exist", tunnel_name.c_str());
        return false;
    }

    // A tunnel whose DEL is held is on its way out: the map goes on the tunnel configured next.
    if (tunnel_orch->isDeleteHeld(tunnel_name))
    {
        SWSS_LOG_INFO("Vxlan tunnel map '%s' waits for the held delete of its tunnel", full_tunnel_map_entry_name.c_str());
        return false;
    }

    auto tunnel_obj = tunnel_orch->getVxlanTunnel(tunnel_name);
 
    // The hw delete is pending due to an earlier incomplete operation. 
    // process this add event when the deletion is complete. 
    if (tunnel_obj->del_tnl_hw_pending)
    {
        if (!tunnel_orch->cleanupPendingTunnel(tunnel_name))
        {
            SWSS_LOG_WARN("Tunnel Mapper deletion is pending");
            return false;
        }
    }

    if (!tunnel_obj->isActive())
    {
        //@Todo, currently only decap mapper is allowed
        uint8_t mapper_list = 0;
        TUNNELMAP_SET_VLAN(mapper_list);
        TUNNELMAP_SET_VRF(mapper_list);
        bool tunnel_created = tunnel_obj->createTunnelHw(mapper_list,
                                            TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP);
        if (!tunnel_created)
        {
            return false;
        }
        if (!tunnel_orch->isDipTunnelsSupported())
        {
            Port tunPort;
            auto src_vtep = tunnel_obj->getSrcIP().to_string();
            if (!tunnel_orch->getTunnelPort(src_vtep, tunPort, true))
            {
                auto port_tunnel_name = tunnel_orch->getTunnelPortName(src_vtep, true);
                gPortsOrch->addTunnel(port_tunnel_name, tunnel_obj->getTunnelId(), false);
                gPortsOrch->getPort(port_tunnel_name,tunPort);
                gPortsOrch->addBridgePort(tunPort);
            }
        }
    }

    const auto tunnel_map_id = tunnel_obj->getDecapMapId(TUNNEL_MAP_T_VLAN);
    const auto tunnel_map_entry_name = request.getKeyString(1);

    tunnel_obj->vlan_vrf_vni_count++;
    SWSS_LOG_INFO("vni count increased to %d",tunnel_obj->vlan_vrf_vni_count);

    VRFOrch* vrf_orch = gDirectory.get<VRFOrch*>();
    isL3Vni = vrf_orch->isL3VniVlan(vni_id);

    try
    {
        if (isL3Vni == false)
        {
            auto tunnel_map_entry_id = create_tunnel_map_entry(MAP_T::VNI_TO_VLAN_ID,
                                                               tunnel_map_id, vni_id, vlan_id);
            vxlan_tunnel_map_table_[full_tunnel_map_entry_name].map_entry_id = tunnel_map_entry_id;
        }
        else
        {
            vxlan_tunnel_map_table_[full_tunnel_map_entry_name].map_entry_id = SAI_NULL_OBJECT_ID;
        }
        vxlan_tunnel_map_table_[full_tunnel_map_entry_name].vlan_id = vlan_id;
        vxlan_tunnel_map_table_[full_tunnel_map_entry_name].vni_id = vni_id;
    }
    catch(const std::runtime_error& error)
    {
        SWSS_LOG_WARN("Error adding tunnel map entry. Tunnel: %s. Entry: %s. Error: %s",
            tunnel_name.c_str(), tunnel_map_entry_name.c_str(), error.what());
        return false;
    }

    tunnel_orch->addVlanMappedToVni(vni_id, vlan_id);

    // Recorded on the VLAN in PortsOrch, so the VLAN is not removed before this map.
    Port vlanPort;
    if (gPortsOrch->getVlanByVlanId(vlan_id, vlanPort))
    {
        vlanPort.m_vnid = (uint32_t) vni_id;
        gPortsOrch->setPort(vlanPort.m_alias, vlanPort);
    }

    SWSS_LOG_NOTICE("Vxlan tunnel map entry '%s' for tunnel '%s' was created",
                   tunnel_map_entry_name.c_str(), tunnel_name.c_str());

    return true;
}

bool VxlanTunnelMapOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    return removeMap(request.getKeyString(0), request.getKeyString(1), request.getFullKey());
}

bool VxlanTunnelMapOrch::removeMap(const std::string& tunnel_name, const std::string& tunnel_map_entry_name,
                                   const std::string& full_tunnel_map_entry_name)
{
    Port vlanPort;
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();

    if (!isTunnelMapExists(full_tunnel_map_entry_name))
    {
        if (tunnel_orch->isTunnelExists(tunnel_name))
        {
            auto tunnel_obj = tunnel_orch->getVxlanTunnel(tunnel_name);
            if (tunnel_obj->del_tnl_hw_pending)
            {
                return tunnel_orch->cleanupPendingTunnel(tunnel_name);
            }
        }

        SWSS_LOG_WARN("Vxlan tunnel map '%s' doesn't exist", full_tunnel_map_entry_name.c_str());
        return true;
    }

    auto vlan_id = (sai_vlan_id_t) vxlan_tunnel_map_table_[full_tunnel_map_entry_name].vlan_id;
    if (gPortsOrch->getVlanByVlanId(vlan_id, vlanPort))
    {
        // A VNI change can leave another map of this VLAN (either one deleted first): the VLAN takes its VNI.
        uint32_t vnid = (uint32_t) VNID_NONE;
        for (const auto &map : vxlan_tunnel_map_table_)
        {
            if (map.second.vlan_id == vlan_id && map.first != full_tunnel_map_entry_name)
            {
                vnid = map.second.vni_id;
                if (vnid == vlanPort.m_vnid)
                {
                    break;
                }
            }
        }
        if (vlanPort.m_vnid != vnid)
        {
            vlanPort.m_vnid = vnid;
            gPortsOrch->setPort(vlanPort.m_alias, vlanPort);
        }
    }
    else
    {
        // The VLAN can be removed first: the map entry, the tunnel's map count and its hw still go.
        SWSS_LOG_NOTICE("Delete VLAN-VNI map: vlan id %d is already removed", vlan_id);
    }

    auto tunnel_map_entry_id = vxlan_tunnel_map_table_[full_tunnel_map_entry_name].map_entry_id;
    try
    {
        remove_tunnel_map_entry(tunnel_map_entry_id);
    }
    catch (const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error removing tunnel map %s: %s", full_tunnel_map_entry_name.c_str(), error.what());
        return false;
    }

    vxlan_tunnel_map_table_.erase(full_tunnel_map_entry_name);

    if (!tunnel_orch->isTunnelExists(tunnel_name))
    {
        SWSS_LOG_WARN("Vxlan tunnel '%s' doesn't exist", tunnel_name.c_str());
        return false;
    }

    const bool cleanup_complete = tunnel_orch->removeTunnelMapReference(tunnel_name);

    vector<string> map_entries = tokenize(tunnel_map_entry_name, '_');
    SWSS_LOG_INFO("Vxlan tunnel map '%s' size %zu", tunnel_map_entry_name.c_str(), 
                                                    map_entries.size());
    if (map_entries.size() == 3)
    {
        SWSS_LOG_INFO("Vxlan tunnel map %s, %s, %s ", map_entries[0].c_str(), 
                                                      map_entries[1].c_str(), 
                                                      map_entries[2].c_str());
        uint32_t vni_id = static_cast<uint32_t>(stoul(map_entries[1]));
        if (vni_id) 
        {
            tunnel_orch->delVlanMappedToVni(vni_id);
        }
    }
    SWSS_LOG_NOTICE("Vxlan tunnel map entry '%s' for tunnel '%s' was removed",
                   tunnel_map_entry_name.c_str(), tunnel_name.c_str());

    return cleanup_complete;
}

//------------------- VXLAN_VRF_MAP Table --------------------------//

bool VxlanVrfMapOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();
    std::string vniVlanMapName;
    uint32_t vlan_id = 0;
    sai_object_id_t tnl_map_entry_id = SAI_NULL_OBJECT_ID;

    auto tunnel_name = request.getKeyString(0);
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    VxlanTunnelMapOrch* vxlan_tun_map_orch = gDirectory.get<VxlanTunnelMapOrch*>();
    if (!tunnel_orch->isTunnelExists(tunnel_name))
    {
        SWSS_LOG_WARN("Vxlan tunnel '%s' doesn't exist", tunnel_name.c_str());
        return false;
    }

    // As for a VLAN map: the VRF map goes on the tunnel configured next.
    if (tunnel_orch->isDeleteHeld(tunnel_name))
    {
        SWSS_LOG_INFO("Vxlan vrf map '%s' waits for the held delete of its tunnel", request.getFullKey().c_str());
        return false;
    }

    auto vni_id  = static_cast<sai_uint32_t>(request.getAttrUint("vni"));
    if (vni_id > MAX_VNI_ID)
    {
        SWSS_LOG_ERROR("Vxlan vni id is too big: %d", vni_id);
        return true;
    }

    const auto full_map_entry_name = request.getFullKey();
    if (isVrfMapExists(full_map_entry_name))
    {
        SWSS_LOG_ERROR("Vxlan map '%s' is already exist", full_map_entry_name.c_str());
        return true;
    }

    auto tunnel_obj = tunnel_orch->getVxlanTunnel(tunnel_name);
    sai_object_id_t vrf_id;

    string vrf_name = request.getAttrString("vrf");
    VRFOrch* vrf_orch = gDirectory.get<VRFOrch*>();

    for (const auto& mapping : vxlan_vrf_table_)
    {
        const auto& existing = mapping.second;
        if ((existing.vni_id == vni_id) && (existing.vrf_name != vrf_name))
        {
            SWSS_LOG_INFO("Deferring VNI %u for VRF '%s'; VXLAN map '%s' currently assigns it to VRF '%s'",
                          vni_id, vrf_name.c_str(), mapping.first.c_str(), existing.vrf_name.c_str());
            return false;
        }

        if (existing.vrf_name == vrf_name)
        {
            /*
             * A supported VNI replacement is expressed as an explicit DEL of
             * the old mapping followed by a SET for a different key.  APP_DB
             * key ordering can present that SET before the old DEL.  Keep the
             * SET pending so it is retried after the old mapping is removed;
             * consuming it here would leave APP_DB intent without hardware.
             */
            SWSS_LOG_INFO("Deferring VXLAN mapping '%s' for VRF '%s' while existing map '%s' is removed",
                          full_map_entry_name.c_str(), vrf_name.c_str(), mapping.first.c_str());
            return false;
        }
    }

    bool takeover_pending_delete = false;

    SWSS_LOG_NOTICE("VRF VNI mapping '%s' update vrf %s, vni %d",
            full_map_entry_name.c_str(), vrf_name.c_str(), vni_id);
    if (vrf_orch->isVRFexists(vrf_name))
    {
        if (tunnel_obj->del_tnl_hw_pending)
        {
            if (tunnel_obj->isActive() && tunnel_obj->isTunnelReferenced())
            {
                /*
                 * Hardware deletion is only postponed by remote users. Keep
                 * the still-active tunnel and cancel deletion after the new
                 * local map has been created successfully.
                 */
                takeover_pending_delete = true;
            }
            else
            {
                /*
                 * No remote user can take over the tunnel. Drive the retained
                 * cleanup work before recreating it for this mapping.
                 */
                if (!tunnel_orch->cleanupPendingTunnel(tunnel_name))
                {
                    return false;
                }
            }
        }

        if (!tunnel_obj->isActive()) 
        {
            uint8_t mapper_list = 0;
            TUNNELMAP_SET_VLAN(mapper_list);
            TUNNELMAP_SET_VRF(mapper_list);
            bool tunnel_created = tunnel_obj->createTunnelHw(mapper_list,
                                                TUNNEL_MAP_USE_DEDICATED_ENCAP_DECAP);
            if (!tunnel_created)
            {
                return false;
            }
            if (!tunnel_orch->isDipTunnelsSupported())
            {
                Port tunPort;
                auto src_vtep = tunnel_obj->getSrcIP().to_string();
                if (!tunnel_orch->getTunnelPort(src_vtep, tunPort, true))
                {
                    auto port_tunnel_name = tunnel_orch->getTunnelPortName(src_vtep, true);
                    gPortsOrch->addTunnel(port_tunnel_name, tunnel_obj->getTunnelId(), false);
                    gPortsOrch->getPort(port_tunnel_name,tunPort);
                    gPortsOrch->addBridgePort(tunPort);
                }
            }
        }
        vrf_id = vrf_orch->getVRFid(vrf_name);
    }
    else
    {
        SWSS_LOG_WARN("Vrf '%s' hasn't been created yet", vrf_name.c_str());
        return false;
    }

    const auto tunnel_map_entry_name = request.getKeyString(1);
    vrf_map_entry_t entry;
    entry.vrf_name = vrf_name;
    try
    {
        entry.isL2Vni = vxlan_tun_map_orch->isVniVlanMapExists(vni_id, vniVlanMapName, &tnl_map_entry_id, &vlan_id);
        entry.vni_id = vni_id;
        if (entry.isL2Vni)
        {
            entry.vniVlanMapName = vniVlanMapName;
            entry.vlan_id = vlan_id;
            remove_tunnel_map_entry(tnl_map_entry_id);
            // The VLAN map remains configured, but its SAI entry is owned by
            // the L3 mapping until that mapping is removed.  Do not retain the
            // OID of the entry that was just deleted.
            vxlan_tun_map_orch->updateTnlMapId(
                entry.vniVlanMapName, SAI_NULL_OBJECT_ID);
            SWSS_LOG_DEBUG("remove_tunnel_map_entry name %s, vlan %d, vni %d\n", entry.vniVlanMapName.c_str(), entry.vlan_id, entry.vni_id);
        }
        /*
         * Create encap and decap mapper
         */
        entry.encap_id = tunnel_obj->addEncapMapperEntry(vrf_id, vni_id);
        vrf_orch->increaseVrfRefCount(vrf_name);
        entry.decap_id = tunnel_obj->addDecapMapperEntry(vrf_id, vni_id);
        vrf_orch->increaseVrfRefCount(vrf_name);

        /* Mark the VNI as L3 early so that VxlanTunnelMapOrch::addOperation
         * (which may run before VRFOrch::updateVrfVNIMap) will see this VNI
         * as L3 and skip creating the L2 SAI tunnel map entry. Having both
         * L2 and L3 decap entries for the same VNI on the ASIC is not
         * supported.
         */
        vrf_orch->markVniAsL3(vni_id);

        /*
         * A VRF-to-VNI map is a live user of the shared SIP tunnel just like
         * a VLAN-to-VNI map.  Baseline VxlanVrfMapOrch did not account for
         * this reference, so deleting the last L2 map could drive the count
         * to zero and delete/recreate the tunnel underneath live L3 mapper
         * entries.  The recreated tunnel owns different mapper OIDs, leaving
         * the surviving VRF entries attached to the deleted mapper objects.
         */
        tunnel_obj->vlan_vrf_vni_count++;
        SWSS_LOG_INFO("vni count increased to %d",
                      tunnel_obj->vlan_vrf_vni_count);

        SWSS_LOG_DEBUG("Vxlan tunnel encap entry '%" PRIx64 "' decap entry '0x%" PRIx64 "'",
                entry.encap_id, entry.decap_id);

        vxlan_vrf_table_[full_map_entry_name] = entry;
        vxlan_vrf_tunnel_[vrf_name] = tunnel_obj->getTunnelId();

        if (takeover_pending_delete)
        {
            tunnel_obj->del_tnl_hw_pending = false;
            SWSS_LOG_NOTICE("Vxlan tunnel '%s' pending deletion cancelled by VRF VNI mapping '%s'",
                            tunnel_name.c_str(), full_map_entry_name.c_str());
        }
    }
    catch(const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("Error adding tunnel map entry. Tunnel: %s. Entry: %s. Error: %s",
            tunnel_name.c_str(), tunnel_map_entry_name.c_str(), error.what());
        return false;
    }

    SWSS_LOG_NOTICE("Vxlan vrf map entry '%s' for tunnel '%s' was created",
                    tunnel_map_entry_name.c_str(), tunnel_name.c_str());
    return true;
}

bool VxlanVrfMapOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    VRFOrch* vrf_orch = gDirectory.get<VRFOrch*>();
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    VxlanTunnelMapOrch* vxlan_tun_map_orch = gDirectory.get<VxlanTunnelMapOrch*>();
    const auto full_map_entry_name = request.getFullKey();
    const auto tunnel_name = request.getKeyString(0);
    std::string vniVlanMapName;
    uint32_t vlan_id = 0;
    sai_object_id_t tnl_map_entry_id = SAI_NULL_OBJECT_ID;

    if (!isVrfMapExists(full_map_entry_name))
    {
        if (tunnel_orch->isTunnelExists(tunnel_name))
        {
            auto tunnel_obj = tunnel_orch->getVxlanTunnel(tunnel_name);
            if (tunnel_obj->del_tnl_hw_pending)
            {
                return tunnel_orch->cleanupPendingTunnel(tunnel_name);
            }
        }

        /*
         * A delete for an already-absent mapping is complete.  Retrying it
         * can leave an older DEL ahead of a newer SET for the same key and
         * remove the newly-created mapping on the next orchestration pass.
         */
        SWSS_LOG_NOTICE("VxlanVrfMapOrch Vxlan map '%s' is already absent", full_map_entry_name.c_str());
        return true;
    }

    vrf_map_entry_t entry = vxlan_vrf_table_.at(full_map_entry_name);
    const string& vrf_name = entry.vrf_name;

    if (!vrf_orch->isVRFexists(vrf_name))
    {
        SWSS_LOG_ERROR("VxlanVrfMapOrch VRF '%s' not present", vrf_name.c_str());
        return false;
    }
    SWSS_LOG_NOTICE("VxlanVrfMapOrch VRF VNI mapping '%s' remove vrf %s", full_map_entry_name.c_str(), vrf_name.c_str());
    auto tunnel_obj = tunnel_orch->getVxlanTunnel(tunnel_name);
    bool cleanup_complete = true;

    try
    {
        /*
         * Remove encap and decap mapper
         */
        SWSS_LOG_NOTICE("VxlanVrfMapOrch Vxlan tunnel VRF encap entry '%" PRIx64 "' decap entry '0x%" PRIx64 "'",
                entry.encap_id, entry.decap_id);

        // The VLAN map present when this VRF map was created may have been
        // removed or replaced while the VNI was L3.  Restore only the current
        // map, never the cached one.
        entry.isL2Vni = vxlan_tun_map_orch->isVniVlanMapExists(
            entry.vni_id, vniVlanMapName, &tnl_map_entry_id, &vlan_id);
        SWSS_LOG_NOTICE("VxlanVrfMapOrch vni %d, isL2Vni %d\n", entry.vni_id, entry.isL2Vni);

        if (entry.isL2Vni)
        {
            entry.vniVlanMapName = vniVlanMapName;
            entry.vlan_id = vlan_id;
            SWSS_LOG_DEBUG("add_tunnel_map_entry name %s, vlan %d, vni %d\n", entry.vniVlanMapName.c_str(), entry.vlan_id, entry.vni_id);
        }

        remove_tunnel_map_entry(entry.encap_id);
        vrf_orch->decreaseVrfRefCount(vrf_name);
        remove_tunnel_map_entry(entry.decap_id);
        vrf_orch->decreaseVrfRefCount(vrf_name);

        if (entry.isL2Vni && tnl_map_entry_id == SAI_NULL_OBJECT_ID)
        {
            const auto tunnel_map_id = tunnel_obj->getDecapMapId(TUNNEL_MAP_T_VLAN);
            SWSS_LOG_NOTICE("Adding tunnel map entry. Tunnel: %s %s",tunnel_name.c_str(),entry.vniVlanMapName.c_str());

            SWSS_LOG_DEBUG("create_tunnel_map_entry vni %d, vlan %d\n", entry.vni_id, entry.vlan_id);
            auto tunnel_map_entry_id = create_tunnel_map_entry(MAP_T::VNI_TO_VLAN_ID,
                    tunnel_map_id, entry.vni_id, (uint16_t)entry.vlan_id);
            SWSS_LOG_DEBUG("updateTnlMapId name %s\n", entry.vniVlanMapName.c_str());

            vxlan_tun_map_orch->updateTnlMapId(entry.vniVlanMapName, tunnel_map_entry_id);
        }

        vxlan_vrf_table_.erase(full_map_entry_name);
        vxlan_vrf_tunnel_.erase(vrf_name);

        cleanup_complete = tunnel_orch->removeTunnelMapReference(tunnel_name);
    }
    catch(const std::runtime_error& error)
    {
        SWSS_LOG_ERROR("VxlanVrfMapOrch Error removing tunnel map entry. Entry: %s. Error: %s",
            full_map_entry_name.c_str(), error.what());
        return false;
    }

    return cleanup_complete;
}

//------------------- EVPN_REMOTE_VNI Table --------------------------//

bool EvpnRemoteVnip2pOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    // Extract DIP and tunnel
    auto remote_vtep = request.getKeyString(1);

    // Extract VLAN and VNI
    auto vlan_name = request.getKeyString(0);
    sai_vlan_id_t vlan_id = (sai_vlan_id_t) stoi(vlan_name.substr(4));

    auto vni_id  = static_cast<sai_uint32_t>(request.getAttrUint("vni"));
    if (vni_id > MAX_VNI_ID)
    {
        SWSS_LOG_ERROR("Vxlan tunnel map vni id is too big: %d", vni_id);
        return true;
    }

    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    auto vtep_ptr = evpn_orch->getEVPNVtep();
    if (!vtep_ptr)
    {
        // A static tunnel's netdev has a default FDB entry to its dst_ip, which fdbsyncd sends as a remote VNI.
        // No NVO is coming for it, so waiting would keep it queued and block a warm restart.
        if (gDirectory.get<VxlanTunnelMapOrch*>()->isVlanMappedOnStaticTunnel(vlan_id))
        {
            SWSS_LOG_NOTICE("Remote VNI add ignored: vid %d is mapped on a static VXLAN tunnel. remote=%s",
                            vlan_id, remote_vtep.c_str());
            m_noSourceVtepLogged.erase(make_pair(vlan_id, remote_vtep));
            return true;
        }
        if (evpn_orch->isBindPending())
        {
            SWSS_LOG_INFO("Remote VNI add waits for the source VTEP. remote=%s vid=%d",
                          remote_vtep.c_str(), vlan_id);
            return false;
        }
        // The EVPN NVO can come after the remote VNIs, e.g. when the VTEP, its maps and the NVO
        // are re-created while BGP is up, so wait for it. Log once per entry, not per retry.
        if (m_noSourceVtepLogged.insert(make_pair(vlan_id, remote_vtep)).second)
        {
            SWSS_LOG_WARN("Remote VNI add: Source VTEP not found, waiting for the EVPN NVO. remote=%s vid=%d",
                          remote_vtep.c_str(), vlan_id);
        }
        return false;
    }
    m_noSourceVtepLogged.erase(make_pair(vlan_id, remote_vtep));

    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    Port tunnelPort, vlanPort;
    VxlanTunnelMapOrch* vxlan_tun_map_orch = gDirectory.get<VxlanTunnelMapOrch*>();
    std::string vniVlanMapName;
    uint32_t tmp_vlan_id = 0;
    sai_object_id_t tnl_map_entry_id = SAI_NULL_OBJECT_ID;

    if (!gPortsOrch->getVlanByVlanId(vlan_id, vlanPort))
    {
        SWSS_LOG_WARN("Vxlan tunnel map vlan id doesn't exist: %d", vlan_id);
        return false;
    }

    /* Remote end point can be added only after local VLAN to VNI map gets created */
    if (!vxlan_tun_map_orch->isVniVlanMapExists(vni_id, vniVlanMapName, &tnl_map_entry_id, &tmp_vlan_id))
    {
        SWSS_LOG_WARN("Vxlan tunnel map is not created for vni:%d", vni_id);
        return false;
    }

    VRFOrch* vrf_orch = gDirectory.get<VRFOrch*>();
    if (vrf_orch->isL3VniVlan(vni_id))
    {
        SWSS_LOG_INFO("Ignoring remote VNI add for L3 VNI:%d, remote:%s", vni_id, remote_vtep.c_str());
        return false;
    }

    if (tunnel_orch->getTunnelPort(remote_vtep,tunnelPort))
    {
        SWSS_LOG_INFO("Vxlan tunnelPort exists: %s", remote_vtep.c_str());

        if (gPortsOrch->isVlanMember(vlanPort, tunnelPort))
        {
            SWSS_LOG_WARN("tunnelPort %s already member of vid %d", 
                          remote_vtep.c_str(),vlan_id);
            vtep_ptr->increment_spurious_imr_add(remote_vtep);
            return true;
        }
    }

    /*
     * The tunnel user reference is taken once per entry and kept while the VLAN member
     * add is retried, so a retry does not take another reference or rebuild the tunnel.
     */
    auto pending_key = make_pair(vlan_id, remote_vtep);
    if (m_pendingVlanMembers.find(pending_key) == m_pendingVlanMembers.end())
    {
        if (!tunnel_orch->addTunnelUser(remote_vtep, vni_id, vlan_id, TUNNEL_USER_IMR))
        {
            SWSS_LOG_WARN("Remote VNI add: tunnel to remote VTEP %s not available, vni %d vid %d",
                          remote_vtep.c_str(), vni_id, vlan_id);
            return false;
        }
        m_pendingVlanMembers.insert(pending_key);
    }

    if (!tunnel_orch->getTunnelPort(remote_vtep,tunnelPort))
    {
        SWSS_LOG_WARN("Vxlan tunnelPort doesn't exist: %s", remote_vtep.c_str());
        return false;
    }

    // SAI Call to add tunnel to the VLAN flood domain
    // NOTE: does 'untagged' make the most sense here?
    string tagging_mode = "untagged";
    if (!gPortsOrch->addVlanMember(vlanPort, tunnelPort, tagging_mode))
    {
        // A refused add is retried on every pass, so only the first failure of an entry is an ERROR.
        if (m_vlanMemberFailureLogged.insert(pending_key).second)
        {
            SWSS_LOG_ERROR("Failed to add remote VTEP %s to the flood list of vid %d (vni %d), will retry",
                           remote_vtep.c_str(), vlan_id, vni_id);
        }
        else
        {
            SWSS_LOG_DEBUG("Failed to add remote VTEP %s to the flood list of vid %d (vni %d), still retrying",
                           remote_vtep.c_str(), vlan_id, vni_id);
        }
        return false;
    }
    m_vlanMemberFailureLogged.erase(pending_key);

    /*
     * PortsOrch also returns true for a failed create it does not retry. The entry is
     * consumed, but keeps its tunnel user reference so that its DEL releases it.
     */
    if (!gPortsOrch->isVlanMember(vlanPort, tunnelPort))
    {
        SWSS_LOG_ERROR("Failed to add remote VTEP %s to the flood list of vid %d (vni %d), not retried",
                       remote_vtep.c_str(), vlan_id, vni_id);
        return true;
    }
    m_pendingVlanMembers.erase(pending_key);

    SWSS_LOG_INFO("remote_vtep=%s vni=%d vlanid=%d ",
                   remote_vtep.c_str(), vni_id, vlan_id);

    return true;
}

bool EvpnRemoteVnip2pOrch::delOperation(const Request& request)
{
    bool ret;

    SWSS_LOG_ENTER();

    // Extract DIP and tunnel
    auto remote_vtep = request.getKeyString(1);

    // Extract VLAN. A DEL carries no fields, so there is no VNI to read: the
    // VLAN and the remote VTEP in the key identify the flood member.
    auto vlan_name = request.getKeyString(0);
    sai_vlan_id_t vlan_id = (sai_vlan_id_t)stoi(vlan_name.substr(4));

    // SAI Call to add tunnel to the VLAN flood domain

    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();

    m_vlanMemberFailureLogged.erase(make_pair(vlan_id, remote_vtep));
    m_noSourceVtepLogged.erase(make_pair(vlan_id, remote_vtep));

    // The add took a tunnel user reference but never added the VLAN member: release it.
    if (m_pendingVlanMembers.erase(make_pair(vlan_id, remote_vtep)))
    {
        SWSS_LOG_NOTICE("Remote VNI del: remote VTEP %s was never added to vid %d, releasing its tunnel",
                        remote_vtep.c_str(), vlan_id);
        // delTunnelUser() does not use the VNI.
        return tunnel_orch->delTunnelUser(remote_vtep, 0, vlan_id, TUNNEL_USER_IMR);
    }

    Port vlanPort, tunnelPort;
    if (!gPortsOrch->getVlanByVlanId(vlan_id, vlanPort))
    {
        SWSS_LOG_WARN("Vxlan tunnel map vlan id doesn't exist: %d", vlan_id);
        return true;
    }

    if (!tunnel_orch->getTunnelPort(remote_vtep,tunnelPort))
    {
        SWSS_LOG_WARN("RemoteVniDel getTunnelPort Fails: %s", remote_vtep.c_str());
        return true;
    }

    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    auto vtep_ptr = evpn_orch->getEVPNVtep();

    if (!vtep_ptr)
    {
        SWSS_LOG_WARN("Remote VNI del: VTEP not found. remote=%s vid=%d",
                       remote_vtep.c_str(),vlan_id);
        return true;
    }

    if (!gPortsOrch->isVlanMember(vlanPort, tunnelPort))
    {
        SWSS_LOG_WARN("marking it as spurious tunnelPort %s not a member of vid %d", 
                       remote_vtep.c_str(), vlan_id);
        vtep_ptr->increment_spurious_imr_del(remote_vtep);
        return true;
    }

    if (gPortsOrch->isVlanMember(vlanPort, tunnelPort)) 
    {
        if (!gPortsOrch->removeVlanMember(vlanPort, tunnelPort))
        {
            SWSS_LOG_WARN("RemoteVniDel remove vlan member fails: %s",remote_vtep.c_str());
            return true;
        }
    }

    SWSS_LOG_INFO("imrcount=%d fdbcount=%d ",
                   vtep_ptr->getRemoteEndPointIMRRefCnt(remote_vtep),
                   tunnelPort.m_fdb_count );

    ret = tunnel_orch->delTunnelUser(remote_vtep, 0, vlan_id, TUNNEL_USER_IMR);

    SWSS_LOG_INFO("remote_vtep=%s vlanid=%d ",
                   remote_vtep.c_str(), vlan_id);


    return ret;
}

bool EvpnRemoteVnip2mpOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();
    // Extract end point ip
    auto end_point_ip = request.getKeyString(1);

    // Extract VLAN and VNI
    auto vlan_name = request.getKeyString(0);
    sai_vlan_id_t vlan_id = to_uint<sai_vlan_id_t>(vlan_name.substr(4), MIN_VLAN_ID, MAX_VLAN_ID);

    auto vni_id  = static_cast<sai_uint32_t>(request.getAttrUint("vni"));
    if (vni_id > MAX_VNI_ID)
    {
        SWSS_LOG_ERROR("Vxlan tunnel map vni id is too big: %d", vni_id);
        return true;
    }

    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    VxlanTunnelMapOrch* vxlan_tun_map_orch = gDirectory.get<VxlanTunnelMapOrch*>();
    std::string vniVlanMapName;
    uint32_t tmp_vlan_id = 0;
    sai_object_id_t tnl_map_entry_id = SAI_NULL_OBJECT_ID;

    Port tunnelPort, vlanPort;
    auto vtep_ptr = evpn_orch->getEVPNVtep();
    if (!vtep_ptr)
    {
        // A static tunnel's default FDB entry to its dst_ip: no NVO is coming for it.
        if (vxlan_tun_map_orch->isVlanMappedOnStaticTunnel(vlan_id))
        {
            SWSS_LOG_NOTICE("Remote VNI add ignored: vid %d is mapped on a static VXLAN tunnel. remote=%s",
                            vlan_id, end_point_ip.c_str());
            m_noSourceVtepLogged.erase(make_pair(vlan_id, end_point_ip));
            return true;
        }
        if (evpn_orch->isBindPending())
        {
            SWSS_LOG_INFO("Remote VNI add waits for the source VTEP. remote=%s vid=%d",
                          end_point_ip.c_str(), vlan_id);
            return false;
        }
        // The EVPN NVO can come after the remote VNIs: wait for it, logging once per entry.
        if (m_noSourceVtepLogged.insert(make_pair(vlan_id, end_point_ip)).second)
        {
            SWSS_LOG_WARN("Remote VNI add: Source VTEP not found, waiting for the EVPN NVO. remote=%s vid=%d",
                          end_point_ip.c_str(), vlan_id);
        }
        return false;
    }
    m_noSourceVtepLogged.erase(make_pair(vlan_id, end_point_ip));

    if (!gPortsOrch->getVlanByVlanId(vlan_id, vlanPort))
    {
        SWSS_LOG_WARN("Vxlan tunnel map vlan id doesn't exist: %d", vlan_id);
        return false;
    }

    /* Remote end point can be added only after local VLAN to VNI map gets created */
    if (!vxlan_tun_map_orch->isVniVlanMapExists(vni_id, vniVlanMapName, &tnl_map_entry_id, &tmp_vlan_id))
    {
        SWSS_LOG_WARN("Vxlan tunnel map is not created for vni: %d", vni_id);
        return false;
    }

    VRFOrch* vrf_orch = gDirectory.get<VRFOrch*>();
    if (vrf_orch->isL3VniVlan(vni_id))
    {
        SWSS_LOG_INFO("Ignoring remote VNI add for L3 VNI:%d, remote:%s", vni_id, end_point_ip.c_str());
        return false;
    }

    auto src_vtep = vtep_ptr->getSrcIP().to_string();
    if (tunnel_orch->getTunnelPort(src_vtep,tunnelPort, true))
    {
        SWSS_LOG_INFO("Vxlan tunnelPort exists: %s", src_vtep.c_str());

        if (gPortsOrch->isVlanMember(vlanPort, tunnelPort, end_point_ip))
        {
            SWSS_LOG_WARN("Remote end point %s already member of vid %d",
                           end_point_ip.c_str(),vlan_id);
            vtep_ptr->increment_spurious_imr_add(end_point_ip);
            return true;
        }
    }
    else
    {
        SWSS_LOG_WARN("Vxlan tunnelPort doesn't exist: %s", src_vtep.c_str());
        return false;
    }

    // SAI Call to add tunnel to the VLAN flood domain
    // NOTE: does 'untagged' make the most sense here?
    string tagging_mode = "untagged";
    auto entry_key = make_pair(vlan_id, end_point_ip);
    if (!gPortsOrch->addVlanMember(vlanPort, tunnelPort, tagging_mode, end_point_ip))
    {
        // A refused add is retried on every pass, so only the first failure of an entry is an ERROR.
        if (m_vlanMemberFailureLogged.insert(entry_key).second)
        {
            SWSS_LOG_ERROR("Failed to add remote VTEP %s to the flood list of vid %d (vni %d), will retry",
                           end_point_ip.c_str(), vlan_id, vni_id);
        }
        else
        {
            SWSS_LOG_DEBUG("Failed to add remote VTEP %s to the flood list of vid %d (vni %d), still retrying",
                           end_point_ip.c_str(), vlan_id, vni_id);
        }
        return false;
    }
    m_vlanMemberFailureLogged.erase(entry_key);

    SWSS_LOG_INFO("end_point_ip=%s vni=%d vlanid=%d ",
                   end_point_ip.c_str(), vni_id, vlan_id);

    return true;
}

bool EvpnRemoteVnip2mpOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    // Extract end point ip
    auto end_point_ip = request.getKeyString(1);

    // Extract VLAN. A DEL carries no fields, so there is no VNI to read: the
    // VLAN and the remote VTEP in the key identify the flood member.
    auto vlan_name = request.getKeyString(0);
    sai_vlan_id_t vlan_id = to_uint<sai_vlan_id_t>(vlan_name.substr(4), MIN_VLAN_ID, MAX_VLAN_ID);

    // SAI Call to add tunnel to the VLAN flood domain

    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    Port vlanPort, tunnelPort;
    EvpnNvoOrch* evpn_orch = gDirectory.get<EvpnNvoOrch*>();

    m_vlanMemberFailureLogged.erase(make_pair(vlan_id, end_point_ip));
    m_noSourceVtepLogged.erase(make_pair(vlan_id, end_point_ip));

    auto vtep_ptr = evpn_orch->getEVPNVtep();
    if (!vtep_ptr)
    {
        SWSS_LOG_WARN("Remote VNI del: VTEP not found. remote=%s vid=%d",
                      end_point_ip.c_str(), vlan_id);
        return true;
    }

    if (!gPortsOrch->getVlanByVlanId(vlan_id, vlanPort))
    {
        SWSS_LOG_WARN("Vxlan tunnel map vlan id doesn't exist: %d", vlan_id);
        return true;
    }

    auto src_vtep = vtep_ptr->getSrcIP().to_string();
    if (!tunnel_orch->getTunnelPort(src_vtep,tunnelPort,true))
    {
        SWSS_LOG_WARN("RemoteVniDel getTunnelPort Fails: %s", src_vtep.c_str());
        return true;
    }


    if (!gPortsOrch->isVlanMember(vlanPort, tunnelPort, end_point_ip))
    {
        SWSS_LOG_WARN("marking it as spurious tunnelPort %s not a member of vid %d",
                       end_point_ip.c_str(), vlan_id);
        vtep_ptr->increment_spurious_imr_del(end_point_ip);
        return true;
    }

    if (!gPortsOrch->removeVlanMember(vlanPort, tunnelPort, end_point_ip))
    {
        SWSS_LOG_WARN("RemoteVniDel remove vlan member fails: vlan:%hu ip %s",
                      vlan_id, end_point_ip.c_str());
        return false;
    }

    if (!vtep_ptr->finishPendingSIPDelete())
    {
        SWSS_LOG_ERROR("Remove Bridge port failed for source vtep = %s, SIP tunnel hw delete stays pending",
                       src_vtep.c_str());
    }

    return true;
}

//------------------- EVPN_NVO Table --------------------------//

bool EvpnNvoOrch::addOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    auto nvo_name = request.getKeyString(0);
    auto vtep_name = request.getAttrString("source_vtep");

    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();

    // Behind a held DEL the SET waits when binding now would hand the old VTEP's users to another
    // tunnel (a new source_vtep). It also waits while the tunnel's own DEL is held, so it never binds a
    // tunnel that is being replaced, and until the tunnel exists.
    if ((m_heldDeletes.count(nvo_name) && source_vtep_ptr && source_vtep_ptr->getTunnelName() != vtep_name) ||
        tunnel_orch->isDeleteHeld(vtep_name) || !tunnel_orch->isTunnelExists(vtep_name))
    {
        // Retried on every pass, for good if the tunnel never comes: log once.
        if (m_pendingVtep != vtep_name)
        {
            SWSS_LOG_NOTICE("NVO %s waits for VTEP %s", nvo_name.c_str(), vtep_name.c_str());
            m_pendingVtep = vtep_name;
        }
        return false;
    }

    source_vtep_ptr = tunnel_orch->getVxlanTunnel(vtep_name);
    m_pendingVtep.clear();

    SWSS_LOG_INFO("evpnnvo: %s vtep : %s \n",nvo_name.c_str(), vtep_name.c_str());

    return true;
}

bool EvpnNvoOrch::delOperation(const Request& request)
{
    SWSS_LOG_ENTER();

    auto nvo_name = request.getKeyString(0);

    if (!source_vtep_ptr) 
    {
        if (m_pendingVtep.empty())
        {
            SWSS_LOG_WARN("NVO Delete failed as VTEP Ptr is NULL");
        }
        else
        {
            SWSS_LOG_INFO("NVO %s deleted while it waits for VTEP %s", nvo_name.c_str(), m_pendingVtep.c_str());
        }
        m_pendingVtep.clear();
        m_heldDeletes.erase(nvo_name);
        return true;
    }

    // Users release the source VTEP through getEVPNVtep(), so keep it until it is idle. A pending hw
    // delete is finished here first, even for an NVO configured again, since no other event may be left.
    auto pending = finishPendingHwDelete();
    if (!pending.empty())
    {
        return holdDelete(nvo_name, pending);
    }

    // Deliberate APPL_DB read: a held DEL and a later SET of the same NVO both stay queued and
    // run in order, so only the table shows that the DEL is stale. A row back on the same source
    // VTEP, whose own DEL is not held, means the SET keeps the pointer as it is.
    string row_vtep;
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    if (m_nvoTable.hget(nvo_name, "source_vtep", row_vtep) &&
        row_vtep == source_vtep_ptr->getTunnelName() &&
        !tunnel_orch->isDeleteHeld(row_vtep))
    {
        SWSS_LOG_NOTICE("NVO %s was re-created, stale delete dropped", nvo_name.c_str());
        m_heldDeletes.erase(nvo_name);
        return true;
    }

    if (source_vtep_ptr->isActive() && source_vtep_ptr->isTunnelReferenced())
    {
        return holdDelete(nvo_name, "the source VTEP is still in use");
    }

    m_heldDeletes.erase(nvo_name);
    unbind();

    SWSS_LOG_INFO("NVO: %s \n",nvo_name.c_str());

    return true;
}

bool EvpnNvoOrch::holdDelete(const std::string& nvo_name, const std::string& reason)
{
    // A held DEL is retried on every pass: log only a new reason.
    auto &last = m_heldDeletes[nvo_name];
    if (last != reason)
    {
        SWSS_LOG_WARN("NVO %s not deleted: %s", nvo_name.c_str(), reason.c_str());
        last = reason;
    }
    return false;
}

// Finishes a pending hw delete of the source VTEP once nothing references it. Returns why it is
// still pending, or empty when none is left.
std::string EvpnNvoOrch::finishPendingHwDelete()
{
    if (!source_vtep_ptr->del_tnl_hw_pending)
    {
        return "";
    }
    if (source_vtep_ptr->isTunnelReferenced())
    {
        return "hw delete is pending and the source VTEP is still in use";
    }

    // True from the retry means the bridge port was not refused, not that the hw delete is done.
    if (!source_vtep_ptr->retryPendingSIPDelete())
    {
        return "remove bridge port failed for the source VTEP, retrying";
    }
    if (source_vtep_ptr->del_tnl_hw_pending)
    {
        return "the SAI refused the hw delete of the source VTEP, retrying";
    }
    return "";
}

void EvpnNvoOrch::unbind()
{
    source_vtep_ptr = NULL;
    m_pendingVtep.clear();
}

bool EvpnNvoOrch::releaseForTunnelDelete()
{
    if (!source_vtep_ptr)
    {
        return true;
    }
    if (!finishPendingHwDelete().empty() ||
        (source_vtep_ptr->isActive() && source_vtep_ptr->isTunnelReferenced()))
    {
        return false;
    }

    auto vtep_name = source_vtep_ptr->getTunnelName();
    unbind();
    m_pendingVtep = vtep_name;
    SWSS_LOG_NOTICE("NVO releases VTEP %s for its delete and waits for it to be configured again", vtep_name.c_str());
    return true;
}

void EvpnNvoOrch::bindCreatedTunnel(const std::string& tunnel_name)
{
    if (!isBindPending() || m_pendingVtep != tunnel_name)
    {
        return;
    }

    source_vtep_ptr = gDirectory.get<VxlanTunnelOrch*>()->getVxlanTunnel(tunnel_name);
    m_pendingVtep.clear();
    SWSS_LOG_NOTICE("NVO binds VTEP %s", tunnel_name.c_str());
}

bool VxlanTunnelMapOrch::isVniVlanMapExists(uint32_t vni_id, std::string& vniVlanMapName, sai_object_id_t *tnl_map_entry_id, uint32_t *vlan_id)
{
    SWSS_LOG_ENTER();
    bool map_entry_exists = false;
    std::map<std::string, tunnel_map_entry_t>::iterator it;
    for(it = vxlan_tunnel_map_table_.begin(); it != vxlan_tunnel_map_table_.end();  it++)
    {
        auto full_tunnel_map_entry_name = it->first;
        tunnel_map_entry_t tunnel_map_entry = it->second;

        if (vni_id == tunnel_map_entry.vni_id)
        {
            vniVlanMapName = full_tunnel_map_entry_name;
            *tnl_map_entry_id = tunnel_map_entry.map_entry_id;
            *vlan_id = tunnel_map_entry.vlan_id;
            map_entry_exists = true;
            SWSS_LOG_NOTICE("vniVlanMapName %s, vlan %d\n", vniVlanMapName.c_str(), *vlan_id);
            break;
        }
    }

    return map_entry_exists;
}

bool VxlanTunnelMapOrch::isVlanMappedOnStaticTunnel(sai_vlan_id_t vlan_id) const
{
    VxlanTunnelOrch* tunnel_orch = gDirectory.get<VxlanTunnelOrch*>();
    for (const auto &map : vxlan_tunnel_map_table_)
    {
        if (map.second.vlan_id != vlan_id)
        {
            continue;
        }
        const auto tunnel_name = map.first.substr(0, map.first.find(':'));
        if (tunnel_orch->isTunnelExists(tunnel_name) &&
            !tunnel_orch->getVxlanTunnel(tunnel_name)->getDstIP().isZero())
        {
            return true;
        }
    }
    return false;
}

void VxlanTunnelMapOrch::updateTnlMapId(std::string vniVlanMapName, sai_object_id_t tunnel_map_id)
{
    SWSS_LOG_ENTER();
    SWSS_LOG_NOTICE("name %s\n", vniVlanMapName.c_str());
    auto map_entry = vxlan_tunnel_map_table_.find(vniVlanMapName);
    if (map_entry == vxlan_tunnel_map_table_.end())
    {
        SWSS_LOG_WARN("Vxlan tunnel map '%s' no longer exists; map entry id is not updated",
                      vniVlanMapName.c_str());
        return;
    }

    map_entry->second.map_entry_id = tunnel_map_id;
}
