/*
 * Runtime emulation of the INGRESS/EGRESS sample port attributes for mirrororch_ut.
 * See mirrororch_sample_port_sai_wrap.h for the rationale.
 */
#include "mirrororch_sample_port_sai_wrap.h"

#include "saiport.h"
#include "saisamplepacket.h"
#include "saistatus.h"
#include "saitypes.h"

#include <map>

extern sai_port_api_t *sai_port_api;
extern sai_samplepacket_api_t *sai_samplepacket_api;

namespace mirror_sample_port_wrap_ut
{
    extern sai_object_id_t g_fail_ingress_mirror_session_port_id;
    extern sai_object_id_t g_fail_egress_mirror_session_port_id;
}

namespace
{
    sai_port_api_t *g_real_port_api = nullptr;
    sai_port_api_t g_wrap_port_api;

    sai_samplepacket_api_t *g_real_samplepacket_api = nullptr;
    sai_samplepacket_api_t g_wrap_samplepacket_api;

    // Per-port emulated value of SAI_PORT_ATTR_{INGRESS,EGRESS}_SAMPLEPACKET_ENABLE.
    std::map<sai_object_id_t, sai_object_id_t> g_ingress_samplepacket;
    std::map<sai_object_id_t, sai_object_id_t> g_egress_samplepacket;
    std::map<sai_object_id_t, sai_object_id_t> g_ingress_mirror;
    std::map<sai_object_id_t, sai_object_id_t> g_egress_mirror;
    std::map<sai_object_id_t, sai_object_id_t> g_ingress_port_mirror;
    std::map<sai_object_id_t, sai_object_id_t> g_egress_port_mirror;

    bool isIntercepted(sai_attr_id_t id)
    {
        return id == SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE
            || id == SAI_PORT_ATTR_INGRESS_SAMPLE_MIRROR_SESSION
            || id == SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE
            || id == SAI_PORT_ATTR_EGRESS_SAMPLE_MIRROR_SESSION
            || id == SAI_PORT_ATTR_INGRESS_MIRROR_SESSION
            || id == SAI_PORT_ATTR_EGRESS_MIRROR_SESSION;
    }

    extern "C" sai_status_t wrap_set_port_attribute(
        sai_object_id_t port_id,
        const sai_attribute_t *attr)
    {
        if (attr == nullptr)
        {
            return SAI_STATUS_INVALID_PARAMETER;
        }

        if (attr->id == SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE
            || attr->id == SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE)
        {
            if (mirror_sample_port_wrap_ut::g_fail_samplepacket_enable_set)
            {
                return SAI_STATUS_FAILURE;
            }
            if (attr->id == SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE
                && mirror_sample_port_wrap_ut::g_fail_egress_samplepacket_enable_set)
            {
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }
            auto &store = (attr->id == SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE)
                ? g_ingress_samplepacket : g_egress_samplepacket;
            if (attr->value.oid == SAI_NULL_OBJECT_ID)
            {
                store.erase(port_id);
            }
            else
            {
                store[port_id] = attr->value.oid;
            }
            return SAI_STATUS_SUCCESS;
        }

        if (attr->id == SAI_PORT_ATTR_INGRESS_SAMPLE_MIRROR_SESSION
            || attr->id == SAI_PORT_ATTR_EGRESS_SAMPLE_MIRROR_SESSION)
        {
            if (mirror_sample_port_wrap_ut::g_fail_mirror_session_set)
            {
                return SAI_STATUS_FAILURE;
            }
            // Validate the call framing the production code uses (bind: a
            // single non-null session; unbind: an empty list) so a malformed
            // attribute is still caught, without depending on libsaivs.
            auto &store = attr->id == SAI_PORT_ATTR_INGRESS_SAMPLE_MIRROR_SESSION ?
                g_ingress_mirror : g_egress_mirror;
            if (attr->value.objlist.count == 0)
            {
                store.erase(port_id);
                return SAI_STATUS_SUCCESS;
            }
            if (attr->value.objlist.count == 1
                && attr->value.objlist.list != nullptr
                && attr->value.objlist.list[0] != SAI_NULL_OBJECT_ID)
            {
                store[port_id] = attr->value.objlist.list[0];
                return SAI_STATUS_SUCCESS;
            }
            return SAI_STATUS_INVALID_PARAMETER;
        }

        if (attr->id == SAI_PORT_ATTR_INGRESS_MIRROR_SESSION
            || attr->id == SAI_PORT_ATTR_EGRESS_MIRROR_SESSION)
        {
            const bool ingress = (attr->id == SAI_PORT_ATTR_INGRESS_MIRROR_SESSION);
            const sai_object_id_t fail_port_id = ingress
                ? mirror_sample_port_wrap_ut::g_fail_ingress_mirror_session_port_id
                : mirror_sample_port_wrap_ut::g_fail_egress_mirror_session_port_id;
            if (fail_port_id != SAI_NULL_OBJECT_ID && fail_port_id == port_id)
            {
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }

            auto &store = ingress ? g_ingress_port_mirror : g_egress_port_mirror;
            if (attr->value.objlist.count == 0)
            {
                store.erase(port_id);
                return SAI_STATUS_SUCCESS;
            }
            if (attr->value.objlist.count == 1
                && attr->value.objlist.list != nullptr
                && attr->value.objlist.list[0] != SAI_NULL_OBJECT_ID)
            {
                store[port_id] = attr->value.objlist.list[0];
                return SAI_STATUS_SUCCESS;
            }
            return SAI_STATUS_INVALID_PARAMETER;
        }

        return g_real_port_api->set_port_attribute(port_id, attr);
    }

    extern "C" sai_status_t wrap_get_port_attribute(
        sai_object_id_t port_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
    {
        if (attr_list != nullptr && attr_count == 1 && isIntercepted(attr_list[0].id))
        {
            if (attr_list[0].id == SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE
                || attr_list[0].id == SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE)
            {
                auto &store =
                    (attr_list[0].id == SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE)
                    ? g_ingress_samplepacket : g_egress_samplepacket;
                auto it = store.find(port_id);
                attr_list[0].value.oid =
                    (it != store.end()) ? it->second : SAI_NULL_OBJECT_ID;
                return SAI_STATUS_SUCCESS;
            }

            if (attr_list[0].id == SAI_PORT_ATTR_INGRESS_MIRROR_SESSION
                || attr_list[0].id == SAI_PORT_ATTR_EGRESS_MIRROR_SESSION)
            {
                auto &store = (attr_list[0].id == SAI_PORT_ATTR_INGRESS_MIRROR_SESSION)
                    ? g_ingress_port_mirror : g_egress_port_mirror;
                auto it = store.find(port_id);
                if (it == store.end())
                {
                    attr_list[0].value.objlist.count = 0;
                    return SAI_STATUS_SUCCESS;
                }
                if (attr_list[0].value.objlist.count < 1 || !attr_list[0].value.objlist.list)
                {
                    attr_list[0].value.objlist.count = 1;
                    return SAI_STATUS_BUFFER_OVERFLOW;
                }
                attr_list[0].value.objlist.count = 1;
                attr_list[0].value.objlist.list[0] = it->second;
                return SAI_STATUS_SUCCESS;
            }

            auto &store = attr_list[0].id == SAI_PORT_ATTR_INGRESS_SAMPLE_MIRROR_SESSION ?
                g_ingress_mirror : g_egress_mirror;
            auto it = store.find(port_id);
            if (it == store.end())
            {
                attr_list[0].value.objlist.count = 0;
                return SAI_STATUS_SUCCESS;
            }
            if (attr_list[0].value.objlist.count < 1 || !attr_list[0].value.objlist.list)
            {
                attr_list[0].value.objlist.count = 1;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            attr_list[0].value.objlist.count = 1;
            attr_list[0].value.objlist.list[0] = it->second;
            return SAI_STATUS_SUCCESS;
        }

        return g_real_port_api->get_port_attribute(port_id, attr_count, attr_list);
    }

    extern "C" sai_status_t wrap_create_samplepacket(
        sai_object_id_t *samplepacket_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
    {
        if (mirror_sample_port_wrap_ut::g_fail_samplepacket_create)
        {
            // Use a retryable status so handleSaiCreateStatus maps it to
            // task_need_retry and createSamplePacket actually returns false
            return SAI_STATUS_INSUFFICIENT_RESOURCES;
        }
        return g_real_samplepacket_api->create_samplepacket(
            samplepacket_id, switch_id, attr_count, attr_list);
    }

    extern "C" sai_status_t wrap_remove_samplepacket(sai_object_id_t samplepacket_id)
    {
        if (mirror_sample_port_wrap_ut::g_fail_samplepacket_remove)
        {
            // SAI_STATUS_OBJECT_IN_USE is the retryable status
            // that maps to task_need_retry so removeSamplePacket returns false.
            return SAI_STATUS_OBJECT_IN_USE;
        }
        return g_real_samplepacket_api->remove_samplepacket(samplepacket_id);
    }
}

namespace mirror_sample_port_wrap_ut
{
    bool g_fail_mirror_session_set = false;
    sai_object_id_t g_fail_ingress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t g_fail_egress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
    bool g_fail_samplepacket_enable_set = false;
    bool g_fail_egress_samplepacket_enable_set = false;
    bool g_fail_samplepacket_create = false;
    bool g_fail_samplepacket_remove = false;

    void install()
    {
        g_fail_mirror_session_set = false;
        g_fail_ingress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
        g_fail_egress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
        g_fail_samplepacket_enable_set = false;
        g_fail_egress_samplepacket_enable_set = false;
        g_fail_samplepacket_create = false;
        g_fail_samplepacket_remove = false;

        if (sai_port_api == &g_wrap_port_api
            && sai_samplepacket_api == &g_wrap_samplepacket_api)
        {
            // Already wrapped (defensive against accidental nesting): keep the
            // existing emulated state instead of wiping it.
            return;
        }

        g_real_port_api = sai_port_api;
        g_wrap_port_api = *sai_port_api;
        g_wrap_port_api.set_port_attribute = wrap_set_port_attribute;
        g_wrap_port_api.get_port_attribute = wrap_get_port_attribute;

        g_real_samplepacket_api = sai_samplepacket_api;
        g_wrap_samplepacket_api = *sai_samplepacket_api;
        g_wrap_samplepacket_api.create_samplepacket = wrap_create_samplepacket;
        g_wrap_samplepacket_api.remove_samplepacket = wrap_remove_samplepacket;

        g_ingress_samplepacket.clear();
        g_egress_samplepacket.clear();
        g_ingress_mirror.clear();
        g_egress_mirror.clear();
        g_ingress_port_mirror.clear();
        g_egress_port_mirror.clear();
        sai_port_api = &g_wrap_port_api;
        sai_samplepacket_api = &g_wrap_samplepacket_api;
    }

    void uninstall()
    {
        g_fail_mirror_session_set = false;
        g_fail_ingress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
        g_fail_egress_mirror_session_port_id = SAI_NULL_OBJECT_ID;
        g_fail_samplepacket_enable_set = false;
        g_fail_egress_samplepacket_enable_set = false;
        g_fail_samplepacket_create = false;
        g_fail_samplepacket_remove = false;

        if (sai_port_api == &g_wrap_port_api && g_real_port_api != nullptr)
        {
            sai_port_api = g_real_port_api;
        }
        if (sai_samplepacket_api == &g_wrap_samplepacket_api && g_real_samplepacket_api != nullptr)
        {
            sai_samplepacket_api = g_real_samplepacket_api;
        }
        g_ingress_samplepacket.clear();
        g_egress_samplepacket.clear();
        g_ingress_mirror.clear();
        g_egress_mirror.clear();
        g_ingress_port_mirror.clear();
        g_egress_port_mirror.clear();
    }
}
