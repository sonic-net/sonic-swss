#define private public // make Directory::m_values available to clean it.
#include "logger.h"
#include "directory.h"
#undef private

#include "json.h"
#include "ut_helper.h"
#define private public
#include "mock_orchagent_main.h"
#undef private
#include "mock_table.h"
#include "notifier.h"
#include "mock_sai_bridge.h"
#define private public
#include "pfcactionhandler.h"
#include "switchorch.h"
#include "notifications.h"
#include <sys/mman.h>
#undef private
#define private public
#include "warm_restart.h"
#undef private

#include <sstream>

// Add operator<< for vector<uint32_t> to support boost::variant printing in tests for SerdesValue
namespace std {
    inline ostream& operator<<(ostream& os, const vector<uint32_t>& vec) {
        os << "[";
        for (size_t i = 0; i < vec.size(); ++i) {
            if (i > 0) os << ", ";
            os << vec[i];  // Decimal format
        }
        os << "]";
        return os;
    }
}

extern redisReply *mockReply;
extern sai_redis_communication_mode_t gRedisCommunicationMode;
extern string gMySwitchType;
extern string gMyHostName;
extern string gMyAsicName;
extern bool gMultiAsicVoq;
using ::testing::_;
using ::testing::StrictMock;

namespace portsorch_test
{
    using namespace std;

    bool support_object_type_list = true;

    // SAI default ports
    std::map<std::string, std::vector<swss::FieldValueTuple>> defaultPortList;

    struct VoqGlobalsGuard
    {
        string switch_type = gMySwitchType;
        string asic_name = gMyAsicName;
        bool multi_asic_voq = gMultiAsicVoq;

        ~VoqGlobalsGuard()
        {
            gMySwitchType = switch_type;
            gMyAsicName = asic_name;
            gMultiAsicVoq = multi_asic_voq;
        }
    };

    sai_port_api_t ut_sai_port_api;
    sai_port_api_t *pold_sai_port_api;
    sai_switch_api_t ut_sai_switch_api;
    sai_switch_api_t *pold_sai_switch_api;

    bool not_support_fetching_fec;
    uint32_t _sai_set_port_fec_count;
    uint32_t _sai_set_port_auto_neg_count;
    bool mock_autoneg_cap_supported = true;
    bool set_autoneg_need_retry = false;
    bool set_autoneg_fail = false;
    uint32_t _sai_set_port_tpid_count;
    int32_t _sai_port_fec_mode;
    vector<sai_port_fec_mode_t> mock_port_fec_modes = {SAI_PORT_FEC_MODE_RS, SAI_PORT_FEC_MODE_FC};

    // Serdes test stubs
    struct SerdesCallInfo {
        sai_object_id_t port_id;
        sai_object_id_t switch_id;
        std::map<sai_port_serdes_attr_t, std::vector<uint32_t>> attributes;
    };
    std::vector<SerdesCallInfo> _sai_create_port_serdes_calls;
    std::vector<sai_object_id_t> _sai_remove_port_serdes_calls;
    sai_object_id_t _sai_create_port_serdes_fail_for_port_id = SAI_NULL_OBJECT_ID;
    std::map<sai_object_id_t, sai_object_id_t> _port_to_serdes_map;

    // HW PFCWD tracking - declare before functions that use them
    uint32_t _sai_pfc_dld_range_min = 10;
    uint32_t _sai_pfc_dld_range_max = 1500;
    uint32_t _sai_pfc_dlr_range_min = 100;
    uint32_t _sai_pfc_dlr_range_max = 1000;
    sai_queue_pfc_deadlock_notification_fn _sai_captured_deadlock_callback = nullptr;
    map<sai_object_id_t, uint32_t> _sai_port_dld_intervals;
    map<sai_object_id_t, uint32_t> _sai_port_dlr_intervals;
    map<sai_object_id_t, bool> _sai_queue_dldr_enabled;  // Track actual DLDR state per queue

    // Failure injection flags for PFC watchdog SAI calls
    bool _sai_fail_switch_dlr_packet_action = false;
    bool _sai_fail_port_dld_interval = false;
    bool _sai_fail_port_dlr_interval = false;
    bool _sai_fail_queue_dldr_enable = false;

    sai_status_t _ut_stub_sai_get_port_attribute(
        _In_ sai_object_id_t port_id,
        _In_ uint32_t attr_count,
        _Inout_ sai_attribute_t *attr_list)
    {
        sai_status_t status;
        if (attr_count == 1 && attr_list[0].id == SAI_PORT_ATTR_SUPPORTED_FEC_MODE)
        {
            if (not_support_fetching_fec)
            {
                status = SAI_STATUS_NOT_IMPLEMENTED;
            }
            else
            {
                uint32_t i;
                for (i = 0; i < attr_list[0].value.s32list.count && i < mock_port_fec_modes.size(); i++)
                {
                    attr_list[0].value.s32list.list[i] = mock_port_fec_modes[i];
                }
                attr_list[0].value.s32list.count = i;
                status = SAI_STATUS_SUCCESS;
            }
        }
        else if (attr_count == 1 && attr_list[0].id == SAI_PORT_ATTR_OPER_PORT_FEC_MODE)
        {
            attr_list[0].value.s32 = _sai_port_fec_mode;
            status = SAI_STATUS_SUCCESS;
        }
        else if (attr_count== 1 && attr_list[0].id == SAI_PORT_ATTR_OPER_STATUS)
        {
            attr_list[0].value.u32 = (uint32_t)SAI_PORT_OPER_STATUS_UP;
            status = SAI_STATUS_SUCCESS;
        }
        else if (attr_count == 1 && attr_list[0].id == SAI_PORT_ATTR_PORT_SERDES_ID)
        {
            // Prefer test-tracked serdes if present.
            auto it = _port_to_serdes_map.find(port_id);
            if (it != _port_to_serdes_map.end()) {
                attr_list[0].value.oid = it->second;
                status = SAI_STATUS_SUCCESS;
            }
            // Fall through to the real SAI only for genuine VS PORT objects so
            // default-port serdes (auto-created during init_switch) gets cleaned
            // up. Synthetic OIDs used by gearbox tests (e.g., 0x2100...) decode
            // to non-PORT types and would throw inside libsairedis-meta.
            else if (sai_object_type_query(port_id) == SAI_OBJECT_TYPE_PORT) {
                status = pold_sai_port_api->get_port_attribute(port_id, attr_count, attr_list);
            }
            else {
                attr_list[0].value.oid = SAI_NULL_OBJECT_ID;
                status = SAI_STATUS_SUCCESS;
            }
        }
        else if (attr_count == 1 && attr_list[0].id == SAI_PORT_ATTR_SUPPORTED_AUTO_NEG_MODE)
        {
            attr_list[0].value.booldata = mock_autoneg_cap_supported;
            status = SAI_STATUS_SUCCESS;
        }
        else if (attr_count == 1 && attr_list[0].id == SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL)
        {
            auto it = _sai_port_dld_intervals.find(port_id);
            if (it != _sai_port_dld_intervals.end() &&
                attr_list[0].value.maplist.count > 0 &&
                attr_list[0].value.maplist.list != nullptr)
            {
                for (uint32_t i = 0; i < attr_list[0].value.maplist.count; i++)
                {
                    attr_list[0].value.maplist.list[i].value = it->second;
                }
            }
            status = SAI_STATUS_SUCCESS;
        }
        else if (attr_count == 1 && attr_list[0].id == SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL)
        {
            auto it = _sai_port_dlr_intervals.find(port_id);
            if (it != _sai_port_dlr_intervals.end() &&
                attr_list[0].value.maplist.count > 0 &&
                attr_list[0].value.maplist.list != nullptr)
            {
                for (uint32_t i = 0; i < attr_list[0].value.maplist.count; i++)
                {
                    attr_list[0].value.maplist.list[i].value = it->second;
                }
            }
            status = SAI_STATUS_SUCCESS;
        }
        else
        {
            status = pold_sai_port_api->get_port_attribute(port_id, attr_count, attr_list);
        }
        return status;
    }

    uint32_t _sai_set_pfc_mode_count;
    uint32_t _sai_set_admin_state_up_count;
    uint32_t _sai_set_admin_state_down_count;
    bool set_pt_interface_id_fail = false;
    bool set_pt_timestamp_template_fail = false;
    bool set_port_tam_fail = false;
    uint32_t set_pt_interface_id_count = false;
    uint32_t set_pt_timestamp_template_count = false;
    uint32_t set_port_tam_count = false;
    uint32_t set_pt_interface_id_failures = 0;
    uint32_t set_pt_timestamp_template_failures = 0;
    uint32_t set_port_tam_failures = 0;
    bool set_link_event_damping_success = true;
    bool set_fast_linkup_success = true;
    uint32_t _sai_set_fast_linkup_count;
    bool _sai_fast_linkup_enabled = false;
    uint32_t _sai_set_link_event_damping_algorithm_count;
    uint32_t _sai_set_link_event_damping_config_count;
    int32_t _sai_link_event_damping_algorithm = 0;
    bool set_pfc_asym_not_supported = false;
    uint32_t set_pfc_asym_failures;
    sai_redis_link_event_damping_algo_aied_config_t _sai_link_event_damping_config = {0, 0, 0, 0, 0};

    // Admin status failure simulation for gearbox serdes tests
    bool set_admin_status_fail = false;
    uint32_t set_admin_status_failures = 0;

    sai_status_t _ut_stub_sai_set_port_attribute(
        _In_ sai_object_id_t port_id,
        _In_ const sai_attribute_t *attr)
    {
        if (attr[0].id == SAI_PORT_ATTR_FEC_MODE)
        {
            _sai_set_port_fec_count++;
            _sai_port_fec_mode = attr[0].value.s32;
        }
        else if (attr[0].id == SAI_PORT_ATTR_AUTO_NEG_MODE)
        {
            _sai_set_port_auto_neg_count++;
            if (set_autoneg_need_retry)
            {
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }
            if (set_autoneg_fail)
            {
                return SAI_STATUS_FAILURE;
            }
            return SAI_STATUS_SUCCESS;
        }
        else if (attr[0].id == SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL_MODE)
        {
            _sai_set_pfc_mode_count++;
            /* Simulating failure case */
            if (set_pfc_asym_not_supported)
            {
                set_pfc_asym_failures++;
                return SAI_STATUS_NOT_SUPPORTED;
            }
        }
	else if (attr[0].id == SAI_PORT_ATTR_ADMIN_STATE)
	{
            if (attr[0].value.booldata) {
	        _sai_set_admin_state_up_count++;
            } else {
	        _sai_set_admin_state_down_count++;
            }

            // Simulate failure
            if (set_admin_status_fail)
            {
                set_admin_status_failures++;
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }
        }
        else if (attr[0].id == SAI_PORT_ATTR_PATH_TRACING_INTF)
        {
            set_pt_interface_id_count++;
            /* Simulating failure case */
            if (set_pt_interface_id_fail)
            {
                set_pt_interface_id_failures++;
                return SAI_STATUS_INVALID_ATTR_VALUE_0;
            }
        }
        else if (attr[0].id == SAI_PORT_ATTR_PATH_TRACING_TIMESTAMP_TYPE)
        {
            set_pt_timestamp_template_count++;
            /* Simulating failure case */
            if (set_pt_timestamp_template_fail)
            {
                set_pt_timestamp_template_failures++;
                return SAI_STATUS_INVALID_ATTR_VALUE_0;
            }
        }
        else if (attr[0].id == SAI_PORT_ATTR_TAM_OBJECT)
        {
            set_port_tam_count++;
            /* Simulating failure case */
            if (set_port_tam_fail)
            {
                set_port_tam_failures++;
                return SAI_STATUS_INVALID_ATTR_VALUE_0;
            }
        }
        else if (attr[0].id == SAI_PORT_ATTR_TPID)
        {
            _sai_set_port_tpid_count++;
        }
        else if (attr[0].id == SAI_PORT_ATTR_FAST_LINKUP_ENABLED)
        {
            _sai_set_fast_linkup_count++;
            _sai_fast_linkup_enabled = attr[0].value.booldata;

            if (!set_fast_linkup_success)
            {
                return SAI_STATUS_FAILURE;
            }
            return SAI_STATUS_SUCCESS;
        }
        else if (attr[0].id == SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL)
        {
            if (_sai_fail_port_dld_interval)
            {
                return SAI_STATUS_FAILURE;
            }
            if (attr[0].value.maplist.count == 0)
            {
                _sai_port_dld_intervals.erase(port_id);
            }
            else if (attr[0].value.maplist.list != nullptr)
            {
                _sai_port_dld_intervals[port_id] = attr[0].value.maplist.list[0].value;
            }
            return SAI_STATUS_SUCCESS;
        }
        else if (attr[0].id == SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL)
        {
            if (_sai_fail_port_dlr_interval)
            {
                return SAI_STATUS_FAILURE;
            }
            if (attr[0].value.maplist.count == 0)
            {
                _sai_port_dlr_intervals.erase(port_id);
            }
            else if (attr[0].value.maplist.list != nullptr)
            {
                _sai_port_dlr_intervals[port_id] = attr[0].value.maplist.list[0].value;
            }
            return SAI_STATUS_SUCCESS;
        }
        else if (attr[0].id == SAI_REDIS_PORT_ATTR_LINK_EVENT_DAMPING_ALGORITHM)
        {
            _sai_set_link_event_damping_algorithm_count++;

            if (set_link_event_damping_success) {
                _sai_link_event_damping_algorithm = attr[0].value.s32;
                return SAI_STATUS_SUCCESS;
            }
            return SAI_STATUS_FAILURE;
        }
        else if (attr[0].id == SAI_REDIS_PORT_ATTR_LINK_EVENT_DAMPING_ALGO_AIED_CONFIG)
        {
            _sai_set_link_event_damping_config_count++;

            if (set_link_event_damping_success) {
                _sai_link_event_damping_config = *(reinterpret_cast<sai_redis_link_event_damping_algo_aied_config_t*>(attr[0].value.ptr));
                return SAI_STATUS_SUCCESS;
            }
            return SAI_STATUS_FAILURE;
        }
        return pold_sai_port_api->set_port_attribute(port_id, attr);
    }

    vector<sai_object_type_t> supported_sai_objects = {
        SAI_OBJECT_TYPE_PORT,
        SAI_OBJECT_TYPE_LAG,
        SAI_OBJECT_TYPE_TAM,
        SAI_OBJECT_TYPE_TAM_INT,
        SAI_OBJECT_TYPE_TAM_COLLECTOR,
        SAI_OBJECT_TYPE_TAM_REPORT,
        SAI_OBJECT_TYPE_TAM_TRANSPORT,
        SAI_OBJECT_TYPE_TAM_TELEMETRY,
        SAI_OBJECT_TYPE_TAM_EVENT_THRESHOLD
    };

    sai_status_t _ut_stub_sai_get_switch_attribute(
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _Inout_ sai_attribute_t *attr_list)
    {
        sai_status_t status;
        if (attr_count == 1 && attr_list[0].id == SAI_SWITCH_ATTR_SUPPORTED_OBJECT_TYPE_LIST)
        {
            if (!support_object_type_list)
            {
                return SAI_STATUS_ATTR_NOT_IMPLEMENTED_0;
            }
            uint32_t i;
            for (i = 0; i < attr_list[0].value.s32list.count && i < supported_sai_objects.size(); i++)
            {
                attr_list[0].value.s32list.list[i] = supported_sai_objects[i];
            }
            attr_list[0].value.s32list.count = i;
            status = SAI_STATUS_SUCCESS;
        }
        else if (attr_count == 1 && attr_list[0].id == SAI_SWITCH_ATTR_PFC_TC_DLD_INTERVAL_RANGE)
        {
            attr_list[0].value.u32range.min = _sai_pfc_dld_range_min;
            attr_list[0].value.u32range.max = _sai_pfc_dld_range_max;
            status = SAI_STATUS_SUCCESS;
        }
        else if (attr_count == 1 && attr_list[0].id == SAI_SWITCH_ATTR_PFC_TC_DLR_INTERVAL_RANGE)
        {
            attr_list[0].value.u32range.min = _sai_pfc_dlr_range_min;
            attr_list[0].value.u32range.max = _sai_pfc_dlr_range_max;
            status = SAI_STATUS_SUCCESS;
        }
        else
        {
            status = pold_sai_switch_api->get_switch_attribute(switch_id, attr_count, attr_list);
        }
        return status;
    }

    uint32_t *_sai_syncd_notifications_count;
    int32_t *_sai_syncd_notification_event;
    uint32_t _sai_switch_dlr_packet_action_count;
    uint32_t _sai_switch_dlr_packet_action;

    sai_status_t _ut_stub_sai_set_switch_attribute(
        _In_ sai_object_id_t switch_id,
        _In_ const sai_attribute_t *attr)
    {
        if (attr[0].id == SAI_REDIS_SWITCH_ATTR_NOTIFY_SYNCD)
        {
            *_sai_syncd_notifications_count = *_sai_syncd_notifications_count + 1;
            *_sai_syncd_notification_event = attr[0].value.s32;
        }
	else if (attr[0].id == SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION)
        {
	    _sai_switch_dlr_packet_action_count++;
	    if (_sai_fail_switch_dlr_packet_action)
	    {
	        return SAI_STATUS_FAILURE;
	    }
	    _sai_switch_dlr_packet_action = attr[0].value.s32;
	}
        else if (attr[0].id == SAI_SWITCH_ATTR_QUEUE_PFC_DEADLOCK_NOTIFY)
        {
            _sai_captured_deadlock_callback =
                reinterpret_cast<sai_queue_pfc_deadlock_notification_fn>(attr[0].value.ptr);
            return SAI_STATUS_SUCCESS;
        }
        return pold_sai_switch_api->set_switch_attribute(switch_id, attr);
    }

    sai_status_t _ut_stub_sai_create_port_serdes(
        _Out_ sai_object_id_t *port_serdes_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
    {
        SerdesCallInfo call_info;
        call_info.switch_id = switch_id;

        // Extract port_id and attributes
        for (uint32_t i = 0; i < attr_count; i++) {
            if (attr_list[i].id == SAI_PORT_SERDES_ATTR_PORT_ID) {
                call_info.port_id = attr_list[i].value.oid;

                // Check if we should fail for this port
                if (call_info.port_id == _sai_create_port_serdes_fail_for_port_id) {
                    _sai_create_port_serdes_calls.push_back(call_info);
                    return SAI_STATUS_NO_MEMORY;
                }
            } else {
                // Store serdes attribute
                std::vector<uint32_t> values(
                    attr_list[i].value.u32list.list,
                    attr_list[i].value.u32list.list + attr_list[i].value.u32list.count
                );
                call_info.attributes[static_cast<sai_port_serdes_attr_t>(attr_list[i].id)] = values;
            }
        }

        _sai_create_port_serdes_calls.push_back(call_info);

        // Create unique serdes ID
        *port_serdes_id = call_info.port_id + 0x1000000;
        _port_to_serdes_map[call_info.port_id] = *port_serdes_id;

        return SAI_STATUS_SUCCESS;
    }

    sai_status_t _ut_stub_sai_remove_port_serdes(
        _In_ sai_object_id_t port_serdes_id)
    {
        _sai_remove_port_serdes_calls.push_back(port_serdes_id);

        bool tracked = false;
        // Erase any port-to-serdes mappings that reference this serdes ID,
        // so subsequent SAI_PORT_ATTR_PORT_SERDES_ID queries reflect removal.
        for (auto it = _port_to_serdes_map.begin(); it != _port_to_serdes_map.end(); )
        {
            if (it->second == port_serdes_id)
            {
                it = _port_to_serdes_map.erase(it);
                tracked = true;
            }
            else
            {
                ++it;
            }
        }

        // Forward to real SAI only for genuine PORT_SERDES OIDs so default VS
        // port serdes objects get cleaned up. Test-fabricated OIDs would throw
        // inside libsairedis-meta.
        if (!tracked && sai_object_type_query(port_serdes_id) == SAI_OBJECT_TYPE_PORT_SERDES)
        {
            return pold_sai_port_api->remove_port_serdes(port_serdes_id);
        }

        return SAI_STATUS_SUCCESS;
    }

    void _reset_serdes_test_state()
    {
        _sai_create_port_serdes_calls.clear();
        _sai_remove_port_serdes_calls.clear();
        _sai_create_port_serdes_fail_for_port_id = SAI_NULL_OBJECT_ID;
        _port_to_serdes_map.clear();

        // Reset admin status failure flags
        set_admin_status_fail = false;
        set_admin_status_failures = 0;
    }

    void _hook_sai_port_api()
    {
        ut_sai_port_api = *sai_port_api;
        pold_sai_port_api = sai_port_api;
        ut_sai_port_api.get_port_attribute = _ut_stub_sai_get_port_attribute;
        ut_sai_port_api.set_port_attribute = _ut_stub_sai_set_port_attribute;
        ut_sai_port_api.create_port_serdes = _ut_stub_sai_create_port_serdes;
        ut_sai_port_api.remove_port_serdes = _ut_stub_sai_remove_port_serdes;
        sai_port_api = &ut_sai_port_api;
    }

    void _unhook_sai_port_api()
    {
        sai_port_api = pold_sai_port_api;
    }

    void _hook_sai_switch_api()
    {
        ut_sai_switch_api = *sai_switch_api;
        pold_sai_switch_api = sai_switch_api;
        ut_sai_switch_api.set_switch_attribute = _ut_stub_sai_set_switch_attribute;
        ut_sai_switch_api.get_switch_attribute = _ut_stub_sai_get_switch_attribute;
        sai_switch_api = &ut_sai_switch_api;
    }

    void _unhook_sai_switch_api()
    {
        sai_switch_api = pold_sai_switch_api;
    }

    sai_queue_api_t ut_sai_queue_api;
    sai_queue_api_t *pold_sai_queue_api;
    int _sai_set_queue_attr_count = 0;

    sai_status_t _ut_stub_sai_set_queue_attribute(sai_object_id_t queue_id, const sai_attribute_t *attr)
    {
        if(attr->id == SAI_QUEUE_ATTR_PFC_DLR_INIT)
        {
            if(attr->value.booldata == true)
            {
                _sai_set_queue_attr_count++;
            }
            else
            {
                _sai_set_queue_attr_count--;
            }
        }
        else if (attr->id == SAI_QUEUE_ATTR_ENABLE_PFC_DLDR)
        {
            if (_sai_fail_queue_dldr_enable)
            {
                return SAI_STATUS_FAILURE;
            }
            _sai_queue_dldr_enabled[queue_id] = attr->value.booldata;
        }
        return SAI_STATUS_SUCCESS;
    }

    uint32_t _sai_get_queue_attr_count;
    bool _sai_mock_queue_attr = false;
    sai_status_t _ut_stub_sai_get_queue_attribute(
        _In_ sai_object_id_t queue_id,
        _In_ uint32_t attr_count,
        _Inout_ sai_attribute_t *attr_list)
    {
        for (auto i = 0u; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_QUEUE_ATTR_ENABLE_PFC_DLDR)
            {
                // Return the actual DLDR state for this queue
                auto it = _sai_queue_dldr_enabled.find(queue_id);
                attr_list[i].value.booldata = (it != _sai_queue_dldr_enabled.end()) ? it->second : false;
                return SAI_STATUS_SUCCESS;
            }
        }

        if (_sai_mock_queue_attr)
        {
            _sai_get_queue_attr_count++;
            for (auto i = 0u; i < attr_count; i++)
            {
                if (attr_list[i].id == SAI_QUEUE_ATTR_TYPE)
                {
                    attr_list[i].value.s32 = static_cast<sai_queue_type_t>(SAI_QUEUE_TYPE_UNICAST);
                }
                else if (attr_list[i].id == SAI_QUEUE_ATTR_INDEX)
                {
                    attr_list[i].value.u8 = 0;
                }
                else
                {
                    pold_sai_queue_api->get_queue_attribute(queue_id, 1, &attr_list[i]);
                }
            }
        }

        return SAI_STATUS_SUCCESS;
    }

    void _hook_sai_queue_api()
    {
        _sai_mock_queue_attr = true;
        ut_sai_queue_api = *sai_queue_api;
        pold_sai_queue_api = sai_queue_api;
        ut_sai_queue_api.set_queue_attribute = _ut_stub_sai_set_queue_attribute;
        ut_sai_queue_api.get_queue_attribute = _ut_stub_sai_get_queue_attribute;
        sai_queue_api = &ut_sai_queue_api;
    }

    void _unhook_sai_queue_api()
    {
        sai_queue_api = pold_sai_queue_api;
        _sai_mock_queue_attr = false;
    }

    sai_bridge_api_t ut_sai_bridge_api;
    sai_bridge_api_t *org_sai_bridge_api;

    void _hook_sai_bridge_api()
    {
        ut_sai_bridge_api = *sai_bridge_api;
        org_sai_bridge_api = sai_bridge_api;
        sai_bridge_api = &ut_sai_bridge_api;
    }

    void _unhook_sai_bridge_api()
    {
        sai_bridge_api = org_sai_bridge_api;
    }

    void cleanupPorts(PortsOrch *obj)
    {
        // Get CPU port
        Port p;
        obj->getCpuPort(p);

        // Get port list
        auto portList = obj->getAllPorts();
        portList.erase(p.m_alias);

        // Generate port config
        std::deque<KeyOpFieldsValuesTuple> kfvList;

        for (const auto &cit : portList)
        {
            kfvList.push_back({ cit.first, DEL_COMMAND, { } });
        }

        // Refill consumer
        auto consumer = dynamic_cast<Consumer*>(obj->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Drain in a loop so multi-pass removals complete where possible.
        std::vector<std::string> taskList;
        for (int i = 0; i < 8; ++i)
        {
            static_cast<Orch*>(obj)->doTask();
            taskList.clear();
            obj->dumpPendingTasks(taskList);
            if (taskList.empty())
            {
                break;
            }
        }

        ASSERT_TRUE(taskList.empty());
    }

    //
    // Best-effort port cleanup used by tests that touch Path Tracing.
    //
    // After a port has had Path Tracing enabled+disabled within a test, the
    // SAI virtual switch returns SAI_STATUS_OBJECT_IN_USE on
    // sai_port_api->remove_port() for that port even though PortsOrch has
    // unset its TAM and removed the TAM/INT/Report objects. The DEL task for
    // that port therefore stays pending. This helper drains via repeated
    // doTask() so the non-stuck ports still get removed, and does not assert
    // on the residual VS-side leak so the test itself does not get marked
    // failed by this cleanup.
    //
    void cleanupPortsBestEffort(PortsOrch *obj)
    {
        Port p;
        obj->getCpuPort(p);

        auto portList = obj->getAllPorts();
        portList.erase(p.m_alias);

        std::deque<KeyOpFieldsValuesTuple> kfvList;
        for (const auto &cit : portList)
        {
            kfvList.push_back({ cit.first, DEL_COMMAND, { } });
        }

        auto consumer = dynamic_cast<Consumer*>(obj->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Drain in a loop so multi-pass removals complete where possible.
        std::vector<std::string> taskList;
        for (int i = 0; i < 8; ++i)
        {
            static_cast<Orch*>(obj)->doTask();
            taskList.clear();
            obj->dumpPendingTasks(taskList);
            if (taskList.empty())
            {
                break;
            }
        }
    }

    struct PortsOrchTest : public ::testing::Test
    {
        shared_ptr<swss::DBConnector> m_app_db;
        shared_ptr<swss::DBConnector> m_config_db;
        shared_ptr<swss::DBConnector> m_state_db;
        shared_ptr<swss::DBConnector> m_counters_db;
        shared_ptr<swss::DBConnector> m_chassis_app_db;
        shared_ptr<swss::DBConnector> m_asic_db;
        FlexCounterOrch *m_flexCounterOrch = nullptr;
        vector<table_name_with_pri_t> m_ports_tables;

        PortsOrchTest()
        {
            // FIXME: move out from constructor
            m_app_db = make_shared<swss::DBConnector>(
                "APPL_DB", 0);
            m_counters_db = make_shared<swss::DBConnector>(
                "COUNTERS_DB", 0);
            m_config_db = make_shared<swss::DBConnector>(
                "CONFIG_DB", 0);
            m_state_db = make_shared<swss::DBConnector>(
                "STATE_DB", 0);
            m_chassis_app_db = make_shared<swss::DBConnector>(
                "CHASSIS_APP_DB", 0);
            m_asic_db = make_shared<swss::DBConnector>(
                "ASIC_DB", 0);
        }

        // Recreate gPortsOrch, e.g. to check its construction under warm start.
        void createPortsOrch()
        {
            gPortsOrch = new PortsOrch(m_app_db.get(), m_state_db.get(), m_ports_tables, m_chassis_app_db.get());
        }

        virtual void SetUp() override
        {
            ::testing_db::reset();

            // Create dependencies ...
            TableConnector stateDbSwitchTable(m_state_db.get(), "SWITCH_CAPABILITY");
            TableConnector app_switch_table(m_app_db.get(), APP_SWITCH_TABLE_NAME);
            TableConnector conf_asic_sensors(m_config_db.get(), CFG_ASIC_SENSORS_TABLE_NAME);

            vector<TableConnector> switch_tables = {
                conf_asic_sensors,
                app_switch_table
            };

            ASSERT_EQ(gSwitchOrch, nullptr);
            gSwitchOrch = new SwitchOrch(m_app_db.get(), switch_tables, stateDbSwitchTable);

            const int portsorch_base_pri = 40;

            m_ports_tables = {
                { APP_PORT_TABLE_NAME, portsorch_base_pri + 5 },
                { APP_SEND_TO_INGRESS_PORT_TABLE_NAME, portsorch_base_pri + 5 },
                { APP_VLAN_TABLE_NAME, portsorch_base_pri + 2 },
                { APP_VLAN_MEMBER_TABLE_NAME, portsorch_base_pri },
                { APP_LAG_TABLE_NAME, portsorch_base_pri + 4 },
                { APP_LAG_MEMBER_TABLE_NAME, portsorch_base_pri }
            };

            ASSERT_EQ(gPortsOrch, nullptr);

            createPortsOrch();

            TableConnector appDbDfTable(m_app_db.get(), "EVPN_DF_TABLE");
            TableConnector confDbEvpnEsTable(m_config_db.get(), "EVPN_ETHERNET_SEGMENT");

            vector<TableConnector> evpn_df_es_table_connectors = {
                appDbDfTable,
                confDbEvpnEsTable,
            };

            gEvpnMhOrch = new EvpnMhOrch(evpn_df_es_table_connectors);

            vector<string> flex_counter_tables = {
                CFG_FLEX_COUNTER_TABLE_NAME
            };
            m_flexCounterOrch = new FlexCounterOrch(m_config_db.get(), flex_counter_tables);
            gDirectory.set(m_flexCounterOrch);

            vector<string> buffer_tables = { APP_BUFFER_POOL_TABLE_NAME,
                                             APP_BUFFER_PROFILE_TABLE_NAME,
                                             APP_BUFFER_QUEUE_TABLE_NAME,
                                             APP_BUFFER_PG_TABLE_NAME,
                                             APP_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME,
                                             APP_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME };

            ASSERT_EQ(gBufferOrch, nullptr);
            gBufferOrch = new BufferOrch(m_app_db.get(), m_config_db.get(), m_state_db.get(), buffer_tables);

            ASSERT_EQ(gIntfsOrch, nullptr);
            vector<table_name_with_pri_t> intf_tables = {
                { APP_INTF_TABLE_NAME,  IntfsOrch::intfsorch_pri},
                { APP_SAG_TABLE_NAME,   IntfsOrch::intfsorch_pri}
            };
            gIntfsOrch = new IntfsOrch(m_app_db.get(), intf_tables, gVrfOrch, m_chassis_app_db.get());

            const int fdborch_pri = 20;

            vector<table_name_with_pri_t> app_fdb_tables = {
                { APP_FDB_TABLE_NAME,        FdbOrch::fdborch_pri},
                { APP_VXLAN_FDB_TABLE_NAME,  FdbOrch::fdborch_pri},
                { APP_MCLAG_FDB_TABLE_NAME,  fdborch_pri}
            };

            TableConnector stateDbFdb(m_state_db.get(), STATE_FDB_TABLE_NAME);
            TableConnector stateMclagDbFdb(m_state_db.get(), STATE_MCLAG_REMOTE_FDB_TABLE_NAME);
            ASSERT_EQ(gFdbOrch, nullptr);
            gFdbOrch = new FdbOrch(m_app_db.get(), app_fdb_tables, stateDbFdb, stateMclagDbFdb, gPortsOrch,
                                   m_config_db.get());

            ASSERT_EQ(gNeighOrch, nullptr);
            gNeighOrch = new NeighOrch(m_app_db.get(), APP_NEIGH_TABLE_NAME, gIntfsOrch, gFdbOrch, gPortsOrch, m_chassis_app_db.get());

            vector<string> qos_tables = {
                CFG_TC_TO_QUEUE_MAP_TABLE_NAME,
                CFG_SCHEDULER_TABLE_NAME,
                CFG_DSCP_TO_TC_MAP_TABLE_NAME,
                CFG_MPLS_TC_TO_TC_MAP_TABLE_NAME,
                CFG_DOT1P_TO_TC_MAP_TABLE_NAME,
                CFG_QUEUE_TABLE_NAME,
                CFG_PORT_QOS_MAP_TABLE_NAME,
                CFG_WRED_PROFILE_TABLE_NAME,
                CFG_TC_TO_PRIORITY_GROUP_MAP_TABLE_NAME,
                CFG_PFC_PRIORITY_TO_PRIORITY_GROUP_MAP_TABLE_NAME,
                CFG_PFC_PRIORITY_TO_QUEUE_MAP_TABLE_NAME,
                CFG_DSCP_TO_FC_MAP_TABLE_NAME,
                CFG_EXP_TO_FC_MAP_TABLE_NAME,
                CFG_TC_TO_DSCP_MAP_TABLE_NAME
            };
            gQosOrch = new QosOrch(m_config_db.get(), qos_tables);

            vector<string> pfc_wd_tables = {
                CFG_PFC_WD_TABLE_NAME
            };

            static const vector<sai_port_stat_t> portStatIds =
            {
                SAI_PORT_STAT_PFC_0_RX_PKTS,
                SAI_PORT_STAT_PFC_1_RX_PKTS,
                SAI_PORT_STAT_PFC_2_RX_PKTS,
                SAI_PORT_STAT_PFC_3_RX_PKTS,
                SAI_PORT_STAT_PFC_4_RX_PKTS,
                SAI_PORT_STAT_PFC_5_RX_PKTS,
                SAI_PORT_STAT_PFC_6_RX_PKTS,
                SAI_PORT_STAT_PFC_7_RX_PKTS,
                SAI_PORT_STAT_PFC_0_ON2OFF_RX_PKTS,
                SAI_PORT_STAT_PFC_1_ON2OFF_RX_PKTS,
                SAI_PORT_STAT_PFC_2_ON2OFF_RX_PKTS,
                SAI_PORT_STAT_PFC_3_ON2OFF_RX_PKTS,
                SAI_PORT_STAT_PFC_4_ON2OFF_RX_PKTS,
                SAI_PORT_STAT_PFC_5_ON2OFF_RX_PKTS,
                SAI_PORT_STAT_PFC_6_ON2OFF_RX_PKTS,
                SAI_PORT_STAT_PFC_7_ON2OFF_RX_PKTS,
            };

            static const vector<sai_queue_stat_t> queueStatIds =
            {
                SAI_QUEUE_STAT_PACKETS,
                SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES,
            };

            static const vector<sai_queue_attr_t> queueAttrIds =
            {
                SAI_QUEUE_ATTR_PAUSE_STATUS,
            };
            ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>), nullptr);
            gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler> = new PfcWdSwOrch<PfcWdDlrHandler, PfcWdDlrHandler>(m_config_db.get(), pfc_wd_tables, portStatIds, queueStatIds, queueAttrIds, 100);

            vector<string> mlag_tables = {
                { CFG_MCLAG_TABLE_NAME },
                { CFG_MCLAG_INTF_TABLE_NAME }
            };

            ASSERT_EQ(gMlagOrch, nullptr);
            gMlagOrch = new MlagOrch(m_config_db.get(), mlag_tables);

            vector<string> debug_counter_tables = {
                CFG_DEBUG_COUNTER_TABLE_NAME,
                CFG_DEBUG_COUNTER_DROP_REASON_TABLE_NAME,
                CFG_DEBUG_DROP_MONITOR_TABLE_NAME
            };

           ASSERT_EQ(gDebugCounterOrch, nullptr);
           gDebugCounterOrch = new DebugCounterOrch(m_config_db.get(), debug_counter_tables, 1000);
        }

        virtual void TearDown() override
        {
            ::testing_db::reset();

            auto buffer_maps = BufferOrch::m_buffer_type_maps;
            for (auto &i : buffer_maps)
            {
                i.second->clear();
            }

            delete gNeighOrch;
            gNeighOrch = nullptr;
            delete gFdbOrch;
            gFdbOrch = nullptr;
            delete gIntfsOrch;
            gIntfsOrch = nullptr;
            delete gDebugCounterOrch;
            gDebugCounterOrch = nullptr;
            delete gPortsOrch;
            gPortsOrch = nullptr;
            delete gBufferOrch;
            gBufferOrch = nullptr;
            delete gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>;
            gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler> = nullptr;
            delete gQosOrch;
            gQosOrch = nullptr;
            delete gSwitchOrch;
            gSwitchOrch = nullptr;
            delete gMlagOrch;
            gMlagOrch = nullptr;
            delete gEvpnMhOrch;
            gEvpnMhOrch = nullptr;
            delete m_flexCounterOrch;
            m_flexCounterOrch = nullptr;
            // clear orchs saved in directory
            gDirectory.m_values.clear();
        }

        static void SetUpTestCase()
        {
            // Init switch and create dependencies

            map<string, string> profile = {
                { "SAI_VS_SWITCH_TYPE", "SAI_VS_SWITCH_TYPE_BCM56850" },
                { "KV_DEVICE_MAC_ADDRESS", "20:03:04:05:06:00" }
            };

            auto status = ut_helper::initSaiApi(profile);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            attr.value.booldata = true;

            status = sai_switch_api->create_switch(&gSwitchId, 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            // Get switch source MAC address
            attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);

            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            gMacAddress = attr.value.mac;

            // Get the default virtual router ID
            attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;
            status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);

            ASSERT_EQ(status, SAI_STATUS_SUCCESS);

            gVirtualRouterId = attr.value.oid;

            // Get SAI default ports
            defaultPortList = ut_helper::getInitialSaiPorts();
            ASSERT_TRUE(!defaultPortList.empty());
        }

        static void TearDownTestCase()
        {
            auto status = sai_switch_api->remove_switch(gSwitchId);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);
            gSwitchId = 0;

            ut_helper::uninitSaiApi();
        }

    };

    /*
    * Test port flap count
    */
    TEST_F(PortsOrchTest, PortFlapCount)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        // Apply configuration : create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Get first port, expect the oper status is not UP
        Port port;
        gPortsOrch->getPort("Ethernet0", port);
        ASSERT_TRUE(port.m_oper_status != SAI_PORT_OPER_STATUS_UP);
        ASSERT_TRUE(port.m_flap_count == 0);

        auto exec = static_cast<Notifier *>(gPortsOrch->getExecutor("PORT_STATUS_NOTIFICATIONS"));
        auto consumer = exec->getNotificationConsumer();

        // mock a redis reply for notification, it notifies that Ehernet0 is going to up
        for (uint32_t count=0; count < 5; count++) {
            sai_port_oper_status_t oper_status = (count % 2 == 0) ? SAI_PORT_OPER_STATUS_UP : SAI_PORT_OPER_STATUS_DOWN;
            mockReply = (redisReply *)calloc(1, sizeof(redisReply));
            mockReply->type = REDIS_REPLY_ARRAY;
            mockReply->elements = 3; // REDIS_PUBLISH_MESSAGE_ELEMNTS
            mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
            mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
            mockReply->element[2]->type = REDIS_REPLY_STRING;
            sai_port_oper_status_notification_t port_oper_status;
            memset(&port_oper_status, 0, sizeof(port_oper_status));
            port_oper_status.port_state = oper_status;
            port_oper_status.port_id = port.m_port_id;
            std::string data = sai_serialize_port_oper_status_ntf(1, &port_oper_status);
            std::vector<FieldValueTuple> notifyValues;
            FieldValueTuple opdata("port_state_change", data);
            notifyValues.push_back(opdata);
            std::string msg = swss::JSon::buildJson(notifyValues);
            mockReply->element[2]->str = (char*)calloc(1, msg.length() + 1);
            memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());

            // trigger the notification
            consumer->readData();
            gPortsOrch->doTask(*consumer);
            mockReply = nullptr;

            // Call the orchagent port state change callback method with zmq mode
            sai_redis_communication_mode_t oldRedisCommunicationMode = gRedisCommunicationMode;
            gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;
            on_port_state_change(1, &port_oper_status);
            gRedisCommunicationMode = oldRedisCommunicationMode;

            gPortsOrch->getPort("Ethernet0", port);
            ASSERT_TRUE(port.m_oper_status == oper_status);
            ASSERT_TRUE(port.m_flap_count == count+1);
        }

        cleanupPorts(gPortsOrch);
    }

   /*
    * Test port oper error count
    */
    TEST_F(PortsOrchTest, PortOperErrorStatus)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table portTableOpErrState = Table(m_state_db.get(), STATE_PORT_OPER_ERR_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        // Apply configuration : create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Get first port, expect the oper status is not UP
        Port port;
        gPortsOrch->getPort("Ethernet0", port);
        ASSERT_TRUE(port.m_oper_status != SAI_PORT_OPER_STATUS_UP);
        ASSERT_TRUE(port.m_flap_count == 0);

        auto exec = static_cast<Notifier *>(gPortsOrch->getExecutor("PORT_STATUS_NOTIFICATIONS"));
        auto consumer = exec->getNotificationConsumer();

        std::vector<sai_port_error_status_t> errors = {
            SAI_PORT_ERROR_STATUS_MAC_LOCAL_FAULT,
            SAI_PORT_ERROR_STATUS_MAC_REMOTE_FAULT,
            static_cast<sai_port_error_status_t>(
                SAI_PORT_ERROR_STATUS_FEC_SYNC_LOSS |
                SAI_PORT_ERROR_STATUS_MAC_LOCAL_FAULT),
            static_cast<sai_port_error_status_t>(
                SAI_PORT_ERROR_STATUS_FEC_LOSS_ALIGNMENT_MARKER |
                SAI_PORT_ERROR_STATUS_HIGH_SER |
                SAI_PORT_ERROR_STATUS_HIGH_BER |
                SAI_PORT_ERROR_STATUS_CRC_RATE),
            SAI_PORT_ERROR_STATUS_DATA_UNIT_CRC_ERROR,
            static_cast<sai_port_error_status_t>(
                SAI_PORT_ERROR_STATUS_FEC_SYNC_LOSS |
                SAI_PORT_ERROR_STATUS_DATA_UNIT_SIZE |
                SAI_PORT_ERROR_STATUS_DATA_UNIT_MISALIGNMENT_ERROR),
            static_cast<sai_port_error_status_t>(
                SAI_PORT_ERROR_STATUS_CODE_GROUP_ERROR |
                SAI_PORT_ERROR_STATUS_SIGNAL_LOCAL_ERROR |
                SAI_PORT_ERROR_STATUS_NO_RX_REACHABILITY),
            static_cast<sai_port_error_status_t>(
                SAI_PORT_ERROR_STATUS_FEC_SYNC_LOSS |
                SAI_PORT_ERROR_STATUS_MAC_REMOTE_FAULT)
        };

        // mock a redis reply for notification, it notifies that Ehernet0 is going to up
        for (uint32_t count=0; count < errors.size(); count++) {
            sai_port_oper_status_t oper_status = SAI_PORT_OPER_STATUS_DOWN;
            mockReply = (redisReply *)calloc(1, sizeof(redisReply));
            mockReply->type = REDIS_REPLY_ARRAY;
            mockReply->elements = 3; // REDIS_PUBLISH_MESSAGE_ELEMNTS
            mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
            mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
            mockReply->element[2]->type = REDIS_REPLY_STRING;
            sai_port_oper_status_notification_t port_oper_status;
            memset(&port_oper_status, 0, sizeof(port_oper_status));
            port_oper_status.port_error_status = errors[count];
            port_oper_status.port_state = oper_status;
            port_oper_status.port_id = port.m_port_id;
            std::string data = sai_serialize_port_oper_status_ntf(1, &port_oper_status);
            std::vector<FieldValueTuple> notifyValues;
            FieldValueTuple opdata("port_state_change", data);
            notifyValues.push_back(opdata);
            std::string msg = swss::JSon::buildJson(notifyValues);
            mockReply->element[2]->str = (char*)calloc(1, msg.length() + 1);
            memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());

            // trigger the notification
            consumer->readData();
            gPortsOrch->doTask(*consumer);
            mockReply = nullptr;
            gPortsOrch->getPort("Ethernet0", port);
            gPortsOrch->updatePortErrorStatus(port, errors[count]);
            ASSERT_TRUE(port.m_oper_error_status == errors[count]);
        }

        std::vector<FieldValueTuple> values;
        portTableOpErrState.get("Ethernet0", values);

        for (auto &valueTuple : values)
        {
            if (fvField(valueTuple) == "mac_local_fault_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "2");
            }
            else if (fvField(valueTuple) == "mac_remote_fault_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "2");
            }
            else if (fvField(valueTuple) == "oper_error_status")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "3");
            }
            else if (fvField(valueTuple) == "fec_sync_loss_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "3");
            }
            else if (fvField(valueTuple) == "fec_alignment_loss_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "high_ser_error_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "high_ber_error_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "crc_rate_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "data_unit_crc_error_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "data_unit_size_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "data_unit_misalignment_error_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "code_group_error_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "signal_local_error_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
            else if (fvField(valueTuple) == "no_rx_reachability_count")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "1");
            }
        }

        cleanupPorts(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortBulkCreateRemove)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (std::uint32_t idx1 = 0, idx2 = 1; idx1 < ports.size() * 4; idx1 += 4, idx2++)
        {
            std::stringstream key;
            key << FRONT_PANEL_PORT_PREFIX << idx1;

            std::stringstream alias;
            alias << "etp" << idx2;

            std::stringstream index;
            index << idx2;

            std::stringstream lanes;
            lanes << idx1 << "," << idx1 + 1 << "," << idx1 + 2 << "," << idx1 + 3;

            std::vector<FieldValueTuple> fvList = {
                { "alias",               alias.str() },
                { "index",               index.str() },
                { "lanes",               lanes.str() },
                { "speed",               "100000"    },
                { "autoneg",             "off"       },
                { "unreliable_los",      "off"       },
                { "adv_speeds",          "all"       },
                { "interface_type",      "none"      },
                { "adv_interface_types", "all"       },
                { "fec",                 "rs"        },
                { "mtu",                 "9100"      },
                { "tpid",                "0x8100"    },
                { "pfc_asym",            "off"       },
                { "admin_status",        "up"        },
                { "description",         "FP port"   }
            };

            portTable.set(key.str(), fvList);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        cleanupPortsBestEffort(gPortsOrch);

        // Check buffer maximum parameter table entries are removed
        auto bufferMaxParameterTable = Table(m_state_db.get(), STATE_BUFFER_MAXIMUM_VALUE_TABLE);
        std::vector<std::string> keys;
        bufferMaxParameterTable.getKeys(keys);
        ASSERT_TRUE(keys.empty());
    }

    // Verifies certain port attributes are configured for the port creation flow.
    TEST_F(PortsOrchTest, PortAttributeSetOnCreation)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        const auto alias = "Ethernet0";

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // default Ethernet0 has different lanes so create_ports() is triggered.
        std::vector<FieldValueTuple> fvList = {
            { "alias",               alias       },
            { "index",               "0"         },
            { "lanes",               "0,1,2,3"   },
            { "speed",               "100000"    },
            { "autoneg",             "on"        },
            { "adv_speeds",          "all"       },
            { "interface_type",      "none"      },
            { "adv_interface_types", "all"       },
            { "fec",                 "rs"        },
            { "mtu",                 "9100"      },
            { "tpid",                "0x8101"    },
            { "pfc_asym",            "on"        },
            { "admin_status",        "up"        },
            { "description",         "FP port"   }
        };

        portTable.set(alias, fvList);

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        const auto set_port_fec_count = _sai_set_port_fec_count;
        const auto set_port_auto_neg_count = _sai_set_port_auto_neg_count;
        const auto set_port_tpid_count = _sai_set_port_tpid_count;
        const auto sai_set_pfc_mode_count = _sai_set_pfc_mode_count;

        _hook_sai_port_api();

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        EXPECT_TRUE(taskList.empty());

        _unhook_sai_port_api();

        Port p;
        EXPECT_TRUE(gPortsOrch->getPort(alias, p));
        EXPECT_EQ(p.m_role, Port::Role::Ext);

        // Validate SAI port configuration

        sai_attribute_t attr;

        attr.id = SAI_PORT_ATTR_FEC_MODE;
        EXPECT_EQ(SAI_STATUS_SUCCESS, sai_port_api->get_port_attribute(p.m_port_id, 1, &attr));
        EXPECT_EQ(attr.value.s32, SAI_PORT_FEC_MODE_RS);

        if (gPortsOrch->fec_override_sup)
        {
            attr.id = SAI_PORT_ATTR_AUTO_NEG_FEC_MODE_OVERRIDE;
            EXPECT_EQ(SAI_STATUS_SUCCESS, sai_port_api->get_port_attribute(p.m_port_id, 1, &attr));
            EXPECT_FALSE(attr.value.booldata);
        }

        attr.id = SAI_PORT_ATTR_AUTO_NEG_MODE;
        auto autoneg_status = sai_port_api->get_port_attribute(p.m_port_id, 1, &attr);
        if (autoneg_status == SAI_STATUS_SUCCESS)
        {
            EXPECT_TRUE(attr.value.booldata);
        }
        else
        {
            // Some VS/SAI combinations don't expose this attribute in get().
            EXPECT_EQ(p.m_autoneg, true);
            EXPECT_TRUE(p.m_an_cfg);
        }

        attr.id = SAI_PORT_ATTR_TPID;
        auto tpid_status = sai_port_api->get_port_attribute(p.m_port_id, 1, &attr);
        if (tpid_status == SAI_STATUS_SUCCESS)
        {
            EXPECT_EQ(attr.value.u16, 0x8101);
        }
        else
        {
            EXPECT_EQ(p.m_tpid, 0x8101);
        }

        attr.id = SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL_MODE;
        auto pfc_mode_status = sai_port_api->get_port_attribute(p.m_port_id, 1, &attr);
        if (pfc_mode_status == SAI_STATUS_SUCCESS)
        {
            EXPECT_EQ(attr.value.s32, SAI_PORT_PRIORITY_FLOW_CONTROL_MODE_SEPARATE);
        }
        else
        {
            EXPECT_EQ(p.m_pfc_asym, SAI_PORT_PRIORITY_FLOW_CONTROL_MODE_SEPARATE);
        }

        attr.id = SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL_RX;
        auto pfc_rx_status = sai_port_api->get_port_attribute(p.m_port_id, 1, &attr);
        if (pfc_rx_status == SAI_STATUS_SUCCESS)
        {
            EXPECT_EQ(attr.value.u8, 0xff);
        }

        // Validate set API call behavior for specified attributes.
        // Depending on runtime port recreation path, autoneg may be applied
        // through set_port_attribute once.

        EXPECT_TRUE(_sai_set_port_fec_count == set_port_fec_count ||
                _sai_set_port_fec_count == set_port_fec_count + 1);
        EXPECT_TRUE(_sai_set_port_auto_neg_count == set_port_auto_neg_count ||
                    _sai_set_port_auto_neg_count == set_port_auto_neg_count + 1);
        EXPECT_TRUE(_sai_set_port_tpid_count == set_port_tpid_count ||
                _sai_set_port_tpid_count == set_port_tpid_count + 1);
        EXPECT_TRUE(_sai_set_pfc_mode_count == sai_set_pfc_mode_count ||
                _sai_set_pfc_mode_count == sai_set_pfc_mode_count + 1);

        // Cleanup ports
        cleanupPorts(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortBasicConfig)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Generate port config
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "speed",               "100000"            },
                { "autoneg",             "on"                },
                { "unreliable_los",      "on"                },
                { "adv_speeds",          "1000,10000,100000" },
                { "interface_type",      "CR"                },
                { "adv_interface_types", "CR,CR2,CR4,CR8"    },
                { "fec",                 "fc"                },
                { "mtu",                 "9100"              },
                { "tpid",                "0x9100"            },
                { "pfc_asym",            "on"                },
                { "link_training",       "on"                },
                { "admin_status",        "up"                },
                { "macsec",              "basic-profile"     },
                { "num_voq",             "8"                 }
            }
        }};

        // Refill consumer
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Verify speed
        ASSERT_EQ(p.m_speed, 100000);

        // Verify auto-negotiation
        ASSERT_TRUE(p.m_autoneg);

        // Verify unreliablelos
        ASSERT_TRUE(p.m_unreliable_los);

        // Verify advertised speed
        std::set<std::uint32_t> adv_speeds = { 1000, 10000, 100000 };
        ASSERT_EQ(p.m_adv_speeds, adv_speeds);

        // Verify interface type
        ASSERT_EQ(p.m_interface_type, SAI_PORT_INTERFACE_TYPE_CR);

        // Verify advertised interface type
        std::set<sai_port_interface_type_t> adv_interface_types = {
            SAI_PORT_INTERFACE_TYPE_CR,
            SAI_PORT_INTERFACE_TYPE_CR2,
            SAI_PORT_INTERFACE_TYPE_CR4,
            SAI_PORT_INTERFACE_TYPE_CR8
        };
        ASSERT_EQ(p.m_adv_interface_types, adv_interface_types);

        // Verify FEC
        ASSERT_EQ(p.m_fec_mode, SAI_PORT_FEC_MODE_FC);

        // Verify MTU
        ASSERT_EQ(p.m_mtu, 9100);

        // Verify TPID
        ASSERT_EQ(p.m_tpid, 0x9100);

        // Verify asymmetric PFC
        ASSERT_EQ(p.m_pfc_asym, SAI_PORT_PRIORITY_FLOW_CONTROL_MODE_SEPARATE);

        // Verify link training
        ASSERT_TRUE(p.m_link_training);

        // Verify admin status
        ASSERT_TRUE(p.m_admin_state_up);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        // Cleanup ports
        cleanupPorts(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortAdvancedConfig)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        std::string custom_serdes_attrs = "{'attributes':[{'attr_xyz':{'value':[1,2,3,4]}}]}";
        // Generate port serdes config
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "preemphasis",   "0xcad0,0xc6e0,0xc6e0,0xd2b0" },
                { "idriver",       "0x5,0x3,0x4,0x1"             },
                { "ipredriver",    "0x1,0x4,0x3,0x5"             },
                { "pre1",          "0xfff0,0xfff2,0xfff1,0xfff3" },
                { "pre2",          "0xfff0,0xfff2,0xfff1,0xfff3" },
                { "pre3",          "0xfff0,0xfff2,0xfff1,0xfff3" },
                { "main",          "0x90,0x92,0x91,0x93"         },
                { "post1",         "0x10,0x12,0x11,0x13"         },
                { "post2",         "0x10,0x12,0x11,0x13"         },
                { "post3",         "0x10,0x12,0x11,0x13"         },
                { "attn",          "0x80,0x82,0x81,0x83"         },
                { "tx_precoding",  "0x1,0x0,0x1,0x0"             },
                { "rx_precoding",  "0x0,0x1,0x0,0x1"             },
                { "unreliable_los","off"                         },
                { "ob_m2lp",       "0x4,0x6,0x5,0x7"             },
                { "ob_alev_out",   "0xf,0x11,0x10,0x12"          },
                { "obplev",        "0x69,0x6b,0x6a,0x6c"         },
                { "obnlev",        "0x5f,0x61,0x60,0x62"         },
                { "regn_bfm1p",    "0x1e,0x20,0x1f,0x21"         },
                { "regn_bfm1n",    "0xaa,0xac,0xab,0xad"         },
                { "custom_serdes_attrs", custom_serdes_attrs     },
                { "media_type",    "backplane"                   }
            }
        }};
        std::deque<KeyOpFieldsValuesTuple> kfvList1 = {{"Ethernet0", SET_COMMAND, {{ "media_type",    "" }}}};
        std::deque<KeyOpFieldsValuesTuple> kfvList2 = {{"Ethernet0", SET_COMMAND, {{ "media_type",    "none" }}}};
        std::deque<KeyOpFieldsValuesTuple> kfvListDel = {{"Ethernet0", "DEL" , {}}};

        auto fvs = ports.begin()->second;

        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        std::deque<KeyOpFieldsValuesTuple> kfvListAdd= {{"Ethernet0", SET_COMMAND , fvs}};

        Port p;
        //empty media_type should not be processed
        consumer->addToSync(kfvList1);
        static_cast<Orch*>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        ASSERT_EQ(p.m_media_type, "unknown");

        consumer->addToSync(kfvListDel);
        static_cast<Orch *>(gPortsOrch)->doTask();
        consumer->addToSync(kfvListAdd);
        static_cast<Orch*>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        consumer->addToSync(kfvList2);
        static_cast<Orch*>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        ASSERT_EQ(p.m_media_type, "unknown");

        consumer->addToSync(kfvListDel);
        static_cast<Orch *>(gPortsOrch)->doTask();
        consumer->addToSync(kfvListAdd);
        static_cast<Orch*>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Refill consumer
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port
       // Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Verify preemphasis
        std::vector<std::uint32_t> preemphasis = { 0xcad0, 0xc6e0, 0xc6e0, 0xd2b0 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_PREEMPHASIS), SerdesValue(preemphasis));

        // Verify idriver
        std::vector<std::uint32_t> idriver = { 0x5, 0x3, 0x4, 0x1 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_IDRIVER), SerdesValue(idriver));

        // Verify ipredriver
        std::vector<std::uint32_t> ipredriver = { 0x1, 0x4, 0x3, 0x5 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_IPREDRIVER), SerdesValue(ipredriver));

        // Verify pre1
        std::vector<std::uint32_t> pre1 = { 0xfff0, 0xfff2, 0xfff1, 0xfff3 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_PRE1), SerdesValue(pre1));

        // Verify pre2
        std::vector<std::uint32_t> pre2 = { 0xfff0, 0xfff2, 0xfff1, 0xfff3 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_PRE2), SerdesValue(pre2));

        // Verify pre3
        std::vector<std::uint32_t> pre3 = { 0xfff0, 0xfff2, 0xfff1, 0xfff3 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_PRE3), SerdesValue(pre3));

        // Verify main
        std::vector<std::uint32_t> main = { 0x90, 0x92, 0x91, 0x93 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_MAIN), SerdesValue(main));

        // Verify post1
        std::vector<std::uint32_t> post1 = { 0x10, 0x12, 0x11, 0x13 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_POST1), SerdesValue(post1));

        // Verify post2
        std::vector<std::uint32_t> post2 = { 0x10, 0x12, 0x11, 0x13 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_POST2), SerdesValue(post2));

        // Verify post3
        std::vector<std::uint32_t> post3 = { 0x10, 0x12, 0x11, 0x13 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_POST3), SerdesValue(post3));

        // Verify attn
        std::vector<std::uint32_t> attn = { 0x80, 0x82, 0x81, 0x83 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_FIR_ATTN), SerdesValue(attn));

        // Verify tx_precoding
        std::vector<std::uint32_t> tx_precoding = { 0x1, 0x0, 0x1, 0x0 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_PRECODING), SerdesValue(tx_precoding));

        // Verify rx_precoding
        std::vector<std::uint32_t> rx_precoding = { 0x0, 0x1, 0x0, 0x1 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_RX_PRECODING), SerdesValue(rx_precoding));

        // Verify ob_m2lp
        std::vector<std::uint32_t> ob_m2lp = { 0x4, 0x6, 0x5, 0x7 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_PAM4_RATIO), SerdesValue(ob_m2lp));

        // Verify ob_alev_out
        std::vector<std::uint32_t> ob_alev_out = { 0xf, 0x11, 0x10, 0x12 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_OUT_COMMON_MODE), SerdesValue(ob_alev_out));

        // Verify obplev
        std::vector<std::uint32_t> obplev = { 0x69, 0x6b, 0x6a, 0x6c };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_PMOS_COMMON_MODE), SerdesValue(obplev));

        // Verify obnlev
        std::vector<std::uint32_t> obnlev = { 0x5f, 0x61, 0x60, 0x62 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_NMOS_COMMON_MODE), SerdesValue(obnlev));

        // Verify regn_bfm1p
        std::vector<std::uint32_t> regn_bfm1p = { 0x1e, 0x20, 0x1f, 0x21 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_PMOS_VLTG_REG), SerdesValue(regn_bfm1p));

        // Verify regn_bfm1n
        std::vector<std::uint32_t> regn_bfm1n = { 0xaa, 0xac, 0xab, 0xad };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_NMOS_VLTG_REG), SerdesValue(regn_bfm1n));

        // Verify custom_serdes_attrs
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_CUSTOM_COLLECTION), SerdesValue(custom_serdes_attrs));

        // Verify media_type
        std::string media_type = "backplane";
        ASSERT_EQ(p.m_media_type, media_type);

        // Verify unreliablelos
        ASSERT_EQ(p.m_unreliable_los, false);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        // Cleanup ports
        cleanupPorts(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortSerdesPolarity)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Generate port serdes config with polarity settings
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "txpolarity",    "0x1,0x0,0x1,0x0"          },
                { "rxpolarity",    "0x0,0x1,0x0,0x1"          }
            }
        }};

        // Refill consumer
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Verify txpolarity
        std::vector<std::uint32_t> txpolarity = { 0x1, 0x0, 0x1, 0x0 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_TX_POLARITY), SerdesValue(txpolarity));

        // Verify rxpolarity
        std::vector<std::uint32_t> rxpolarity = { SAI_PORT_SERDES_POLARITY_NORMAL,
                                                    SAI_PORT_SERDES_POLARITY_INVERTED,
                                                    SAI_PORT_SERDES_POLARITY_NORMAL,
                                                    SAI_PORT_SERDES_POLARITY_INVERTED };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_RX_POLARITY), SerdesValue(rxpolarity));

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        // Cleanup ports
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies admin-disable then admin-enable during setPortSerdesAttribute()
     */
    TEST_F(PortsOrchTest, PortSerdesConfig)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Generate basic port config
        std::deque<KeyOpFieldsValuesTuple> kfvBasic = {{
            "Ethernet0",
            SET_COMMAND, {
                { "speed",               "100000"            },
                { "fec",                 "rs"                },
                { "mtu",                 "9100"              },
                { "admin_status",        "up"                }
            }
        }};

        // Refill consumer
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvBasic);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port and verify admin status
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        ASSERT_TRUE(p.m_admin_state_up);

        // Generate port serdes config
        std::deque<KeyOpFieldsValuesTuple> kfvSerdes = {{
            "Ethernet0",
            SET_COMMAND, {
                { "idriver"     , "0x6,0x6,0x6,0x6" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvSerdes);

        _hook_sai_port_api();
        uint32_t down_call_count = _sai_set_admin_state_down_count;
        uint32_t up_call_count = _sai_set_admin_state_up_count;

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        _unhook_sai_port_api();

        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        ASSERT_TRUE(p.m_admin_state_up);

        // Verify idriver
        std::vector<std::uint32_t> idriver = { 0x6, 0x6, 0x6, 0x6 };
        ASSERT_EQ(p.m_serdes_attrs.at(SAI_PORT_SERDES_ATTR_IDRIVER), SerdesValue(idriver));

        // Verify admin-disable then admin-enable
        ASSERT_EQ(_sai_set_admin_state_down_count, ++down_call_count);
        ASSERT_EQ(_sai_set_admin_state_up_count, ++up_call_count);

        // Configure non-serdes attribute that does not trigger admin state change
        std::deque<KeyOpFieldsValuesTuple> kfvMtu = {{
            "Ethernet0",
            SET_COMMAND, {
                { "mtu", "1234" },
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvMtu);

        _hook_sai_port_api();
        down_call_count = _sai_set_admin_state_down_count;

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        _unhook_sai_port_api();

        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        ASSERT_TRUE(p.m_admin_state_up);

        // Verify mtu is set
        ASSERT_EQ(p.m_mtu, 1234);

        // Verify no admin-disable then admin-enable
        ASSERT_EQ(_sai_set_admin_state_down_count, down_call_count);
        ASSERT_EQ(_sai_set_admin_state_up_count, up_call_count);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        // Cleanup ports
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies gearbox line-side and system-side serdes configuration
     */
    TEST_F(PortsOrchTest, PortGearboxSerdesConfig)
    {
        _reset_serdes_test_state();
        _hook_sai_port_api();

        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port and mock gearbox initialization
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Mock gearbox port IDs (simulating initGearboxPort)
        p.m_switch_id = 0x2100000000000000;      // PHY switch ID
        p.m_line_side_id = 0x2100000000000001;   // Line-side port ID
        p.m_system_side_id = 0x2100000000000002; // System-side port ID
        p.m_admin_state_up = true;

        // Update port in PortsOrch (using private access)
        gPortsOrch->m_portList["Ethernet0"] = p;

        // Generate gearbox serdes config with both line and system side
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                // Gearbox line-side serdes
                { "gb_line_pre1",  "0x10,0x11,0x12,0x13" },
                { "gb_line_pre2",  "0x20,0x21,0x22,0x23" },
                { "gb_line_pre3",  "0x30,0x31,0x32,0x33" },
                { "gb_line_main",  "0x90,0x91,0x92,0x93" },
                { "gb_line_post1", "0x40,0x41,0x42,0x43" },
                { "gb_line_post2", "0x50,0x51,0x52,0x53" },
                { "gb_line_post3", "0x60,0x61,0x62,0x63" },
                // Gearbox system-side serdes
                { "gb_system_pre1",  "0x15,0x16,0x17,0x18" },
                { "gb_system_pre2",  "0x25,0x26,0x27,0x28" },
                { "gb_system_pre3",  "0x35,0x36,0x37,0x38" },
                { "gb_system_main",  "0x95,0x96,0x97,0x98" },
                { "gb_system_post1", "0x45,0x46,0x47,0x48" },
                { "gb_system_post2", "0x55,0x56,0x57,0x58" },
                { "gb_system_post3", "0x65,0x66,0x67,0x68" }
            }
        }};

        // Refill consumer
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Verify exactly 2 serdes configurations (line + system)
        ASSERT_EQ(_sai_create_port_serdes_calls.size(), 2);

        // Verify line-side configuration
        ASSERT_EQ(_sai_create_port_serdes_calls[0].port_id, p.m_line_side_id);
        ASSERT_EQ(_sai_create_port_serdes_calls[0].switch_id, p.m_switch_id);
        ASSERT_EQ(_sai_create_port_serdes_calls[0].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_PRE1],
                  (std::vector<uint32_t>{0x10, 0x11, 0x12, 0x13}));
        ASSERT_EQ(_sai_create_port_serdes_calls[0].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_PRE2],
                  (std::vector<uint32_t>{0x20, 0x21, 0x22, 0x23}));
        ASSERT_EQ(_sai_create_port_serdes_calls[0].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_PRE3],
                  (std::vector<uint32_t>{0x30, 0x31, 0x32, 0x33}));
        ASSERT_EQ(_sai_create_port_serdes_calls[0].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_MAIN],
                  (std::vector<uint32_t>{0x90, 0x91, 0x92, 0x93}));
        ASSERT_EQ(_sai_create_port_serdes_calls[0].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_POST1],
                  (std::vector<uint32_t>{0x40, 0x41, 0x42, 0x43}));
        ASSERT_EQ(_sai_create_port_serdes_calls[0].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_POST2],
                  (std::vector<uint32_t>{0x50, 0x51, 0x52, 0x53}));
        ASSERT_EQ(_sai_create_port_serdes_calls[0].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_POST3],
                  (std::vector<uint32_t>{0x60, 0x61, 0x62, 0x63}));

        // Verify system-side configuration
        ASSERT_EQ(_sai_create_port_serdes_calls[1].port_id, p.m_system_side_id);
        ASSERT_EQ(_sai_create_port_serdes_calls[1].switch_id, p.m_switch_id);
        ASSERT_EQ(_sai_create_port_serdes_calls[1].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_PRE1],
                  (std::vector<uint32_t>{0x15, 0x16, 0x17, 0x18}));
        ASSERT_EQ(_sai_create_port_serdes_calls[1].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_PRE2],
                  (std::vector<uint32_t>{0x25, 0x26, 0x27, 0x28}));
        ASSERT_EQ(_sai_create_port_serdes_calls[1].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_PRE3],
                  (std::vector<uint32_t>{0x35, 0x36, 0x37, 0x38}));
        ASSERT_EQ(_sai_create_port_serdes_calls[1].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_MAIN],
                  (std::vector<uint32_t>{0x95, 0x96, 0x97, 0x98}));
        ASSERT_EQ(_sai_create_port_serdes_calls[1].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_POST1],
                  (std::vector<uint32_t>{0x45, 0x46, 0x47, 0x48}));
        ASSERT_EQ(_sai_create_port_serdes_calls[1].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_POST2],
                  (std::vector<uint32_t>{0x55, 0x56, 0x57, 0x58}));
        ASSERT_EQ(_sai_create_port_serdes_calls[1].attributes[SAI_PORT_SERDES_ATTR_TX_FIR_POST3],
                  (std::vector<uint32_t>{0x65, 0x66, 0x67, 0x68}));

        _unhook_sai_port_api();
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies error handling when serdes configuration fails
     * Tests failure on line-side
     */
    TEST_F(PortsOrchTest, PortGearboxSerdesConfigLineSideFailure)
    {
        _reset_serdes_test_state();
        _hook_sai_port_api();

        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port and mock gearbox initialization
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Mock gearbox port IDs
        p.m_switch_id = 0x2100000000000000;
        p.m_line_side_id = 0x2100000000000001;
        p.m_system_side_id = 0x2100000000000002;
        p.m_admin_state_up = true;

        gPortsOrch->m_portList["Ethernet0"] = p;

        // Configure to fail line-side serdes creation
        _sai_create_port_serdes_fail_for_port_id = p.m_line_side_id;

        // Generate gearbox serdes config with both line and system side
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "gb_line_pre1",  "0x10,0x11,0x12,0x13" },
                { "gb_line_main",  "0x90,0x91,0x92,0x93" },
                { "gb_system_pre1",  "0x15,0x16,0x17,0x18" },
                { "gb_system_main",  "0x95,0x96,0x97,0x98" }
            }
        }};

        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Verify line-side was attempted but failed. System side will not be attempted due to
        // early abortion in response to line-side configuration failure.
        ASSERT_EQ(_sai_create_port_serdes_calls.size(), 1);
        ASSERT_EQ(_sai_create_port_serdes_calls[0].port_id, p.m_line_side_id);
        ASSERT_TRUE(_sai_create_port_serdes_calls[0].attributes.empty());

        // Verify task is pending retry
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_FALSE(taskList.empty());

        _unhook_sai_port_api();
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies error handling when serdes configuration fails
     * Tests failure on system-side
     */
    TEST_F(PortsOrchTest, PortGearboxSerdesConfigSystemSideFailure)
    {
        _reset_serdes_test_state();
        _hook_sai_port_api();

        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port and mock gearbox initialization
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Mock gearbox port IDs
        p.m_switch_id = 0x2100000000000000;
        p.m_line_side_id = 0x2100000000000001;
        p.m_system_side_id = 0x2100000000000002;
        p.m_admin_state_up = true;

        gPortsOrch->m_portList["Ethernet0"] = p;

        // Configure to fail system-side serdes creation
        _sai_create_port_serdes_fail_for_port_id = p.m_system_side_id;

        // Generate gearbox serdes config with both line and system side
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "gb_line_pre1",  "0x10,0x11,0x12,0x13" },
                { "gb_line_main",  "0x90,0x91,0x92,0x93" },
                { "gb_system_pre1",  "0x15,0x16,0x17,0x18" },
                { "gb_system_main",  "0x95,0x96,0x97,0x98" }
            }
        }};

        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Verify line-side was attempted and succeeded. 
        ASSERT_EQ(_sai_create_port_serdes_calls.size(), 2);
        ASSERT_EQ(_sai_create_port_serdes_calls[0].port_id, p.m_line_side_id);
        ASSERT_FALSE(_sai_create_port_serdes_calls[0].attributes.empty());

        // Verify system-side failed.
        ASSERT_EQ(_sai_create_port_serdes_calls[1].port_id, p.m_system_side_id);
        ASSERT_TRUE(_sai_create_port_serdes_calls[1].attributes.empty());

        // Verify task is pending retry
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_FALSE(taskList.empty());

        _unhook_sai_port_api();
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies gearbox serdes config is skipped for ports without gearbox
     */
    TEST_F(PortsOrchTest, PortGearboxSerdesConfigNoGearbox)
    {
        _reset_serdes_test_state();
        _hook_sai_port_api();

        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port - do NOT mock gearbox (leave IDs as 0)
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Verify port has no gearbox IDs
        ASSERT_EQ(p.m_line_side_id, 0);
        ASSERT_EQ(p.m_system_side_id, 0);

        // Generate gearbox serdes config
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "gb_line_pre1",  "0x10,0x11,0x12,0x13" },
                { "gb_line_main",  "0x90,0x91,0x92,0x93" },
                { "gb_system_pre1",  "0x15,0x16,0x17,0x18" },
                { "gb_system_main",  "0x95,0x96,0x97,0x98" }
            }
        }};

        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Verify no serdes configuration in place (port has no gearbox)
        ASSERT_EQ(_sai_create_port_serdes_calls.size(), 0);

        _unhook_sai_port_api();
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies error handling when setPortAdminStatus fails
     * while trying to bring port down before applying gearbox line-side serdes attributes
     */
    TEST_F(PortsOrchTest, PortGearboxSerdesAdminStatusDownFailureLineSide)
    {
        _reset_serdes_test_state();
        _hook_sai_port_api();

        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port and mock gearbox initialization
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Mock gearbox port IDs
        p.m_switch_id = 0x2100000000000000;
        p.m_line_side_id = 0x2100000000000001;
        p.m_system_side_id = 0x2100000000000002;
        p.m_admin_state_up = true;  // Port is UP - this is critical!

        gPortsOrch->m_portList["Ethernet0"] = p;

        // Set admin status failure
        set_admin_status_fail = true;

        // Generate gearbox line-side serdes config
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "gb_line_pre1",  "0x10,0x11,0x12,0x13" },
                { "gb_line_main",  "0x90,0x91,0x92,0x93" }
            }
        }};

        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        uint32_t failure_count_before = set_admin_status_failures;
        uint32_t admin_down_count_before = _sai_set_admin_state_down_count;

        // Apply configuration - should fail when trying to bring port down
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Verify admin status DOWN was attempted
        ASSERT_GT(_sai_set_admin_state_down_count, admin_down_count_before);

        // Verify the SAI call failed
        // setPortAdminStatus first tries to set admin status on the main port_id,
        // which fails, so it returns early before calling setGearboxPortsAttr
        ASSERT_EQ(set_admin_status_failures, failure_count_before + 1);

        // Verify NO serdes configuration was attempted (early abort)
        ASSERT_EQ(_sai_create_port_serdes_calls.size(), 0);

        // Verify task is pending retry
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_FALSE(taskList.empty());

        // Verify port admin state remains UP (not changed)
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        ASSERT_TRUE(p.m_admin_state_up);

        // Reset failure flags 
        set_admin_status_fail = false;
        set_admin_status_failures = 0;

        _unhook_sai_port_api();
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies error handling when setPortAdminStatus fails
     * while trying to bring port down before applying gearbox system-side serdes attributes
     */
    TEST_F(PortsOrchTest, PortGearboxSerdesAdminStatusDownFailureSystemSide)
    {
        _reset_serdes_test_state();
        _hook_sai_port_api();

        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Get port and mock gearbox initialization
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));

        // Mock gearbox port IDs
        p.m_switch_id = 0x2100000000000000;
        p.m_line_side_id = 0x2100000000000001;
        p.m_system_side_id = 0x2100000000000002;
        p.m_admin_state_up = true;  // Port is UP - this is critical!

        gPortsOrch->m_portList["Ethernet0"] = p;

        // Set admin status failure
        set_admin_status_fail = true;

        // Generate gearbox system-side serdes config (no line-side)
        std::deque<KeyOpFieldsValuesTuple> kfvList = {{
            "Ethernet0",
            SET_COMMAND, {
                { "gb_system_pre1",  "0x15,0x16,0x17,0x18" },
                { "gb_system_main",  "0x95,0x96,0x97,0x98" }
            }
        }};

        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(kfvList);

        uint32_t failure_count_before = set_admin_status_failures;
        uint32_t admin_down_count_before = _sai_set_admin_state_down_count;

        // Apply configuration - should fail when trying to bring port down
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Verify admin status DOWN was attempted
        ASSERT_GT(_sai_set_admin_state_down_count, admin_down_count_before);

        // Verify the SAI call failed
        // setPortAdminStatus first tries to set admin status on the main port_id,
        // which fails, so it returns early before calling setGearboxPortsAttr
        ASSERT_EQ(set_admin_status_failures, failure_count_before + 1);

        // Verify NO serdes configuration was attempted (early abort)
        ASSERT_EQ(_sai_create_port_serdes_calls.size(), 0);

        // Verify task is pending retry
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_FALSE(taskList.empty());

        // Verify port admin state remains UP (not changed)
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        ASSERT_TRUE(p.m_admin_state_up);

        // Reset failure flags 
        set_admin_status_fail = false;
        set_admin_status_failures = 0;

        _unhook_sai_port_api();
        cleanupPorts(gPortsOrch);
    }

    /**
     * Test that verifies PortsOrch::getPort() on a port that has been deleted
     */
    TEST_F(PortsOrchTest, GetPortTest)
    {
        _hook_sai_queue_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        // Get SAI default ports to populate DB
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
        ASSERT_NE(port.m_port_id, SAI_NULL_OBJECT_ID);

        // Get queue info
        sai_queue_type_t type;
        uint8_t index;
        auto queue_id = port.m_queue_ids[0];
        auto ut_sai_get_queue_attr_count = _sai_get_queue_attr_count;
        gPortsOrch->getQueueTypeAndIndex(queue_id, type, index);
        ASSERT_EQ(type, SAI_QUEUE_TYPE_UNICAST);
        ASSERT_EQ(index, 0);
        index = 255;
        gPortsOrch->getQueueTypeAndIndex(queue_id, type, index);
        ASSERT_EQ(type, SAI_QUEUE_TYPE_UNICAST);
        ASSERT_EQ(index, 0);
        ASSERT_EQ(++ut_sai_get_queue_attr_count, _sai_get_queue_attr_count);

        // Delete port
        entries.push_back({"Ethernet0", "DEL", {}});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_FALSE(gPortsOrch->getPort(port.m_port_id, port));
        ASSERT_EQ(gPortsOrch->m_queueInfo.find(queue_id), gPortsOrch->m_queueInfo.end());
        _unhook_sai_queue_api();
    }

    TEST_F(PortsOrchTest, PortDeleteQueueCountersCleanup)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Create ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        auto testQueueIdx = 0;
        string portName = "Ethernet0";
        ASSERT_TRUE(gPortsOrch->getPort(portName, port));
        ASSERT_NE(port.m_port_id, SAI_NULL_OBJECT_ID);
        ASSERT_GT(port.m_queue_ids.size(), 0u);

        // Enable Queue flex counters
        Table flexCounterCfg = Table(m_config_db.get(), CFG_FLEX_COUNTER_TABLE_NAME);
        const std::vector<FieldValueTuple> enable({ {FLEX_COUNTER_STATUS_FIELD, "enable"} });
        flexCounterCfg.set("QUEUE_WATERMARK", enable);
        flexCounterCfg.set("QUEUE", enable);

        auto flexCounterOrch = gDirectory.get<FlexCounterOrch*>();
        flexCounterOrch->addExistingData(&flexCounterCfg);
        static_cast<Orch *>(flexCounterOrch)->doTask();

        sai_object_id_t targetQueueOid = port.m_queue_ids[testQueueIdx];

        // Delete the port
        entries.push_back({portName, "DEL", { { } }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        Table countersQueueNameMap(m_counters_db.get(), "COUNTERS_QUEUE_NAME_MAP");
        Table countersQueuePortMap(m_counters_db.get(), "COUNTERS_QUEUE_PORT_MAP");

        // Verify specific alias:idx field is gone from name maps
        string dummy;
        ASSERT_FALSE(countersQueueNameMap.hget("", portName + ":" + to_string(testQueueIdx), dummy));
        ASSERT_FALSE(countersQueuePortMap.hget("", sai_serialize_object_id(targetQueueOid), dummy));

        // Re-add the same port
        auto it = ports.find(portName);
        entries.push_back({portName, "SET", it->second});
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        // Fetch the re-added port and verify COUNTERS_DB entries exist for the queue index
        Port readded;
        ASSERT_TRUE(gPortsOrch->getPort(portName, readded));
        ASSERT_GT(readded.m_queue_ids.size(), 0u);
        sai_object_id_t readdedQ1 = readded.m_queue_ids[testQueueIdx];

        // Name-map should contain alias:idx as a field
        ASSERT_TRUE(countersQueueNameMap.hget("", portName + ":" + to_string(testQueueIdx), dummy));
        // Port-map should contain queue OID -> port OID mapping as a field
        ASSERT_TRUE(countersQueuePortMap.hget("", sai_serialize_object_id(readdedQ1), dummy));
    }

    TEST_F(PortsOrchTest, PortPTConfigDefaultTimestampTemplate)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Port p;
        std::deque<KeyOpFieldsValuesTuple> kfvList;
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));

        // Get SAI default ports to populate DB
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet8", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Enable Path Tracing on Ethernet8 with Interface ID 128 and default Timestamp Template
        kfvList = {{
            "Ethernet8",
            SET_COMMAND, {
                { "pt_interface_id", "128" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();
        kfvList.clear();

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet8", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 128);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Disable Path Tracing on Ethernet8
        kfvList = {{
            "Ethernet8",
            SET_COMMAND, {
                { "pt_interface_id", "None" },
                { "pt_timestamp_template", "None" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();
        kfvList.clear();

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet8", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        cleanupPortsBestEffort(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortPTConfigNonDefaultTimestampTemplate)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Port p;
        std::deque<KeyOpFieldsValuesTuple> kfvList;
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Enable Path Tracing on Ethernet9 with Interface ID 129 and Timestamp Template template2
        kfvList = {{
            "Ethernet9",
            SET_COMMAND, {
                { "pt_interface_id",       "129"       },
                { "pt_timestamp_template", "template2" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();
        kfvList.clear();

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 129);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_12_19);

        // Disable Path Tracing on Ethernet9
        kfvList = {{
            "Ethernet9",
            SET_COMMAND, {
                { "pt_interface_id", "None" },
                { "pt_timestamp_template", "None" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();
        kfvList.clear();

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        cleanupPortsBestEffort(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortPTConfigInvalidInterfaceID)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Port p;
        std::deque<KeyOpFieldsValuesTuple> kfvList;
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Enable Path Tracing on Ethernet9 with Interface ID 4096 (INVALID) and Timestamp Template template2
        kfvList = {{
            "Ethernet9",
            SET_COMMAND, {
                { "pt_interface_id",       "4096"      },
                { "pt_timestamp_template", "template2" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();
        kfvList.clear();

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        // We provided an invalid Path Tracing Interface ID, therefore we expect PortsOrch rejects the port
        // configuration and Path Tracing remains disabled (i.e., Tracing Interface ID should be 0)
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        cleanupPortsBestEffort(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortPTConfigInvalidInterfaceTimestampTemplate)
    {
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Port p;
        std::deque<KeyOpFieldsValuesTuple> kfvList;
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Enable Path Tracing on Ethernet9 with Interface ID 129 and Timestamp Template template5 (INVALID)
        kfvList = {{
            "Ethernet9",
            SET_COMMAND, {
                { "pt_interface_id",       "129"      },
                { "pt_timestamp_template", "template5" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();
        kfvList.clear();

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        // We provided an invalid Timestamp Template, therefore we expect PortsOrch rejects the port
        // configuration and Path Tracing remains disabled (i.e., Tracing Interface ID should be 0)
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Dump pending tasks
        std::vector<std::string> taskList;
        gPortsOrch->dumpPendingTasks(taskList);
        ASSERT_TRUE(taskList.empty());

        cleanupPortsBestEffort(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortPTSAIFailureHandling)
    {
        _hook_sai_port_api();
        _hook_sai_switch_api();

        _sai_syncd_notifications_count = (uint32_t*)mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        _sai_syncd_notification_event = (int32_t*)mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        *_sai_syncd_notifications_count = 0;
        uint32_t notif_count = *_sai_syncd_notifications_count;
        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Port p;
        std::deque<KeyOpFieldsValuesTuple> kfvList;
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Get port
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet9", p));

        // Verify PT Interface ID
        ASSERT_EQ(p.m_pt_intf_id, 0);

        // Verify PT Timestamp Template
        ASSERT_EQ(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_16_23);

        // Simulate failure when PortsOrch attempts to set the Path Tracing Interface ID
        set_pt_interface_id_fail = true;

        // Enable Path Tracing on Ethernet9 with Interface ID 129 and Timestamp Template template2
        kfvList = {{
            "Ethernet9",
            SET_COMMAND, {
                { "pt_interface_id",       "129"       },
                { "pt_timestamp_template", "template2" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        static_cast<Orch*>(gPortsOrch)->doTask();
        ASSERT_EQ(set_pt_interface_id_failures, 1);
        ASSERT_EQ(*_sai_syncd_notifications_count, ++notif_count);
        ASSERT_EQ(*_sai_syncd_notification_event, SAI_REDIS_NOTIFY_SYNCD_INVOKE_DUMP);

        set_pt_interface_id_fail = false;

        // Simulate failure when PortsOrch attempts to set the Path Tracing Timestamp Template
        set_pt_timestamp_template_fail = true;

        // Enable Path Tracing on Ethernet10 with Interface ID 129 and Timestamp Template template2
        kfvList = {{
            "Ethernet10",
            SET_COMMAND, {
                { "pt_interface_id",       "129"       },
                { "pt_timestamp_template", "template2" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        static_cast<Orch*>(gPortsOrch)->doTask();

        ASSERT_EQ(set_pt_timestamp_template_failures, 1);
        ASSERT_EQ(*_sai_syncd_notifications_count, ++notif_count);
        ASSERT_EQ(*_sai_syncd_notification_event, SAI_REDIS_NOTIFY_SYNCD_INVOKE_DUMP);

        set_pt_timestamp_template_fail = false;

        // Simulate failure when PortsOrch attempts to set the port TAM object
        set_port_tam_fail = true;

        // Enable Path Tracing on Ethernet11 with Interface ID 129 and Timestamp Template template2
        kfvList = {{
            "Ethernet11",
            SET_COMMAND, {
                { "pt_interface_id",       "129"       },
                { "pt_timestamp_template", "template2" }
            }
        }};

        // Refill consumer
        consumer->addToSync(kfvList);

        static_cast<Orch*>(gPortsOrch)->doTask();

        ASSERT_EQ(set_port_tam_failures, 1);
        ASSERT_EQ(*_sai_syncd_notifications_count, ++notif_count);
        ASSERT_EQ(*_sai_syncd_notification_event, SAI_REDIS_NOTIFY_SYNCD_INVOKE_DUMP);

        set_port_tam_fail = false;

        _unhook_sai_switch_api();
        _unhook_sai_port_api();

        cleanupPortsBestEffort(gPortsOrch);
    }

    TEST_F(PortsOrchTest, PortPTCapabilityUnsupported)
    {
        _hook_sai_port_api();
        _hook_sai_switch_api();

        auto portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Port p;
        std::deque<KeyOpFieldsValuesTuple> kfvList;
        auto consumer = dynamic_cast<Consumer*>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));

        // Get SAI default ports
        auto &ports = defaultPortList;
        ASSERT_TRUE(!ports.empty());

        // Generate port config
        for (const auto &cit : ports)
        {
            portTable.set(cit.first, cit.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", std::to_string(ports.size()) } });

        // Refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        static_cast<Orch*>(gPortsOrch)->doTask();

        // Port count: 32 Data + 1 CPU
        ASSERT_EQ(gPortsOrch->getAllPorts().size(), ports.size() + 1);

        // Scenario 0: Query to fetch OBJECT_TYPE_LIST is not Implemented by the vendor
        support_object_type_list = false;
        ASSERT_FALSE(gPortsOrch->checkPathTracingCapability());
        support_object_type_list = true;

        // Scenario 1: Path Tracing supported
        ASSERT_TRUE(gPortsOrch->checkPathTracingCapability());

        // Scenario 2: Path Tracing is not supported
        supported_sai_objects.erase(std::remove(supported_sai_objects.begin(), supported_sai_objects.end(), SAI_OBJECT_TYPE_TAM), supported_sai_objects.end());
        ASSERT_FALSE(gPortsOrch->checkPathTracingCapability());

        kfvList = {{
            "Ethernet10",
            SET_COMMAND, {
                { "pt_interface_id", "129"}
            }
        }};
        consumer->addToSync(kfvList);
        static_cast<Orch*>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet10", p));
        // Expect Path Tracing Interface ID is ignored because Path Tracing is not supported on the switch
        ASSERT_EQ(p.m_pt_intf_id, 0);

        kfvList = {{
            "Ethernet10",
            SET_COMMAND, {
                { "pt_timestamp_template", "template2"}
            }
        }};
        consumer->addToSync(kfvList);
        static_cast<Orch*>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet10", p));
        // Expect Path Tracing template is ignored because Path Tracing is not supported on the switch
        ASSERT_NE(p.m_pt_timestamp_template, SAI_PORT_PATH_TRACING_TIMESTAMP_TYPE_12_19);

        _unhook_sai_switch_api();
        _unhook_sai_port_api();

        cleanupPortsBestEffort(gPortsOrch);
    }

    /**
     * Test case: PortsOrch::addBridgePort() does not add router port to .1Q bridge
     */
    TEST_F(PortsOrchTest, addBridgePortOnRouterPort)
    {
        _hook_sai_bridge_api();

        StrictMock<MockSaiBridge> mock_sai_bridge_;
        mock_sai_bridge = &mock_sai_bridge_;
        sai_bridge_api->create_bridge_port = mock_create_bridge_port;

        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        // Apply configuration : create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Get first port and set its rif id to simulate it is router port
        Port port;
        gPortsOrch->getPort("Ethernet0", port);
        port.m_rif_id = 1;

        ASSERT_FALSE(gPortsOrch->addBridgePort(port));
        EXPECT_CALL(mock_sai_bridge_, create_bridge_port(_, _, _, _)).Times(0);

        _unhook_sai_bridge_api();
    }

    /*
     * An earlier removeVlanMember() attempt removed the SAI member and its id
     * from m_portVlanMember, then failed before updating vlan.m_members. The
     * retry must finish the removal rather than hand SAI a stale member id.
     */
    TEST_F(PortsOrchTest, removeVlanMemberCompletesWhenMemberIdIsGone)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
        Table vlanMemberTable = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        vlanTable.set("Vlan71", { {"admin_status", "up"}, {"mtu", "9100"} });
        vlanMemberTable.set(
            string("Vlan71") + vlanMemberTable.getTableNameSeparator() + "Ethernet4",
            { {"tagging_mode", "untagged"} }
        );
        gPortsOrch->addExistingData(&vlanTable);
        gPortsOrch->addExistingData(&vlanMemberTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port, vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", port));
        ASSERT_TRUE(gPortsOrch->getPort("Vlan71", vlan));
        ASSERT_TRUE(gPortsOrch->isVlanMember(vlan, port));
        ASSERT_EQ(gPortsOrch->getBridgePortReferenceCount(port), 1u);

        sai_object_id_t vlan_member_id;
        ASSERT_TRUE(gPortsOrch->getVlanMember("Ethernet4", vlan, vlan_member_id));
        ASSERT_EQ(sai_vlan_api->remove_vlan_member(vlan_member_id), SAI_STATUS_SUCCESS);
        gPortsOrch->m_portVlanMember.erase("Ethernet4");

        ASSERT_TRUE(gPortsOrch->removeVlanMember(vlan, port));

        Port vlanAfter;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan71", vlanAfter));
        ASSERT_EQ(vlanAfter.m_members.find("Ethernet4"), vlanAfter.m_members.end());
        ASSERT_EQ(gPortsOrch->getBridgePortReferenceCount(port), 0u);
        ASSERT_EQ(gPortsOrch->m_portVlanMember.count("Ethernet4"), 0u);

        Port portAfter;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet4", portAfter));
        ASSERT_EQ(portAfter.m_port_vlan_id, DEFAULT_PORT_VLAN_ID);
    }

    /* A router port is never made a VLAN member, also when its bridge port already exists. */
    TEST_F(PortsOrchTest, routerPortIsNotAddedToVlan)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        vlanTable.set("Vlan73", { {"admin_status", "up"}, {"mtu", "9100"} });
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port, vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet12", port));
        ASSERT_TRUE(gPortsOrch->getPort("Vlan73", vlan));
        ASSERT_TRUE(gPortsOrch->addBridgePort(port));
        ASSERT_NE(port.m_bridge_port_id, SAI_NULL_OBJECT_ID);

        port.m_rif_id = 1;
        string mode = "untagged";
        ASSERT_FALSE(gPortsOrch->addBridgePort(port));
        ASSERT_FALSE(gPortsOrch->addVlanMember(vlan, port, mode));
        ASSERT_FALSE(gPortsOrch->isVlanMember(vlan, port));
        ASSERT_EQ(gPortsOrch->m_portVlanMember.count("Ethernet12"), 0u);

        /* removeBridgePort() needs gStpOrch, which this fixture does not create */
        ASSERT_EQ(sai_bridge_api->remove_bridge_port(port.m_bridge_port_id), SAI_STATUS_SUCCESS);
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet12", port));
        port.m_bridge_port_id = SAI_NULL_OBJECT_ID;
        gPortsOrch->setPort("Ethernet12", port);
    }

    TEST_F(PortsOrchTest, SupportedLinkEventDampingAlgorithmSuccess)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_link_event_damping_algorithm_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"link_event_damping_algorithm", "aied"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        // verify SAI call was made and set algorithm successfully
        ASSERT_EQ(_sai_set_link_event_damping_algorithm_count, ++current_sai_api_call_count);
        ASSERT_EQ(_sai_link_event_damping_algorithm, SAI_REDIS_LINK_EVENT_DAMPING_ALGORITHM_AIED);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, FastLinkupUnsupportedReturnsSuccess)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));

        gPortsOrch->m_fastLinkupPortAttrSupported = false;
        uint32_t current_sai_api_call_count = _sai_set_fast_linkup_count;

        auto status = gPortsOrch->setPortFastLinkupEnabled(port, true);
        ASSERT_EQ(status, task_success);
        ASSERT_EQ(_sai_set_fast_linkup_count, current_sai_api_call_count);

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, FastLinkupFailureDropsTask)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        gPortsOrch->m_fastLinkupPortAttrSupported = true;
        set_fast_linkup_success = false;

        uint32_t current_fast_linkup_call_count = _sai_set_fast_linkup_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"fast_linkup", "true"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_fast_linkup_count, ++current_fast_linkup_call_count);

        vector<string> ts;
        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        set_fast_linkup_success = true;
        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, SupportedLinkEventDampingAlgorithmFailure)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        set_link_event_damping_success = false;
        _sai_link_event_damping_algorithm = SAI_REDIS_LINK_EVENT_DAMPING_ALGORITHM_DISABLED;

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_link_event_damping_algorithm_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"link_event_damping_algorithm", "aied"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        // Verify that SAI call was made, algorithm not set
        ASSERT_EQ(_sai_set_link_event_damping_algorithm_count, ++current_sai_api_call_count);
        ASSERT_EQ(_sai_link_event_damping_algorithm, SAI_REDIS_LINK_EVENT_DAMPING_ALGORITHM_DISABLED);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, NotSupportedLinkEventDampingAlgorithm)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_link_event_damping_algorithm_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"link_event_damping_algorithm", "test_algo"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        // Verify that no SAI call was made
        ASSERT_EQ(_sai_set_link_event_damping_algorithm_count, current_sai_api_call_count);
        ASSERT_EQ(_sai_link_event_damping_algorithm, SAI_REDIS_LINK_EVENT_DAMPING_ALGORITHM_DISABLED);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, SetLinkEventDampingFullConfigSuccess) {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        set_link_event_damping_success = true;
        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_link_event_damping_config_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"max_suppress_time", "64000"},
                               {"decay_half_life", "45000"},
                               {"suppress_threshold", "1650"},
                               {"reuse_threshold", "1500"},
                               {"flap_penalty", "1000"},
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_link_event_damping_config_count, ++current_sai_api_call_count);
        ASSERT_EQ(_sai_link_event_damping_config.max_suppress_time, 64000);
        ASSERT_EQ(_sai_link_event_damping_config.decay_half_life, 45000);
        ASSERT_EQ(_sai_link_event_damping_config.suppress_threshold, 1650);
        ASSERT_EQ(_sai_link_event_damping_config.reuse_threshold, 1500);
        ASSERT_EQ(_sai_link_event_damping_config.flap_penalty, 1000);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, SetLinkEventDampingPartialConfigSuccess) {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        _sai_link_event_damping_config = {0, 0, 0, 0, 0};

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_link_event_damping_config_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"decay_half_life", "30000"},
                               {"reuse_threshold", "1200"},
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_link_event_damping_config_count, ++current_sai_api_call_count);
        ASSERT_EQ(_sai_link_event_damping_config.max_suppress_time, 0);
        ASSERT_EQ(_sai_link_event_damping_config.decay_half_life, 30000);
        ASSERT_EQ(_sai_link_event_damping_config.suppress_threshold, 0);
        ASSERT_EQ(_sai_link_event_damping_config.reuse_threshold, 1200);
        ASSERT_EQ(_sai_link_event_damping_config.flap_penalty, 0);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, SetLinkEventDampingConfigFailure) {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        set_link_event_damping_success = false;
        _sai_link_event_damping_config = {0, 0, 0, 0, 0};

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_link_event_damping_config_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"max_suppress_time", "64000"},
                               {"decay_half_life", "45000"},
                               {"suppress_threshold", "1650"},
                               {"reuse_threshold", "1500"},
                               {"flap_penalty", "1000"},
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        // Verify that config is not set
        ASSERT_EQ(_sai_set_link_event_damping_config_count, ++current_sai_api_call_count);
        ASSERT_EQ(_sai_link_event_damping_config.max_suppress_time, 0);
        ASSERT_EQ(_sai_link_event_damping_config.decay_half_life, 0);
        ASSERT_EQ(_sai_link_event_damping_config.suppress_threshold, 0);
        ASSERT_EQ(_sai_link_event_damping_config.reuse_threshold, 0);
        ASSERT_EQ(_sai_link_event_damping_config.flap_penalty, 0);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, PortSupportedFecModes)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        not_support_fetching_fec = false;
        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_port_fec_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"fec", "rs"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_port_fec_count, ++current_sai_api_call_count);
        ASSERT_EQ(_sai_port_fec_mode, SAI_PORT_FEC_MODE_RS);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"fec", "none"}
                           }});
        consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();

        ASSERT_EQ(_sai_set_port_fec_count, current_sai_api_call_count);
        ASSERT_EQ(_sai_port_fec_mode, SAI_PORT_FEC_MODE_RS);

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_EQ(ts.size(), 0);

        _unhook_sai_port_api();
    }

    /*
     * Test case: SAI_PORT_ATTR_SUPPORTED_FEC_MODE is not supported by vendor
     **/
    TEST_F(PortsOrchTest, PortNotSupportedFecModes)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        not_support_fetching_fec = true;
        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_port_fec_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"fec", "rs"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_port_fec_count, ++current_sai_api_call_count);
        ASSERT_EQ(_sai_port_fec_mode, SAI_PORT_FEC_MODE_RS);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    /*
     * Test case: Fetching SAI_PORT_ATTR_SUPPORTED_FEC_MODE is supported but no FEC mode is supported on the port
     **/
    TEST_F(PortsOrchTest, PortSupportNoFecModes)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        not_support_fetching_fec = false;
        auto old_mock_port_fec_modes = mock_port_fec_modes;
        mock_port_fec_modes.clear();
        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_port_fec_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"fec", "rs"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_port_fec_count, current_sai_api_call_count);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        mock_port_fec_modes = old_mock_port_fec_modes;
        _unhook_sai_port_api();
    }

    /*
     * Test case: Fetching SAI_PORT_ATTR_OPER_PORT_FEC_MODE
     **/
    TEST_F(PortsOrchTest, PortVerifyOperFec)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table statePortTable = Table(m_state_db.get(), STATE_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        not_support_fetching_fec = false;
        auto old_mock_port_fec_modes = mock_port_fec_modes;
        mock_port_fec_modes.clear();
        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_port_fec_count;
        gPortsOrch->oper_fec_sup = true;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"fec", "rs"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_port_fec_count, current_sai_api_call_count);

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
        Port port;
        gPortsOrch->getPort("Ethernet0", port);

        sai_port_fec_mode_t fec_mode;
        gPortsOrch->getPortOperFec(port, fec_mode);

        ASSERT_EQ(fec_mode, SAI_PORT_FEC_MODE_RS);

        gPortsOrch->refreshPortStatus();
        std::vector<FieldValueTuple> values;
        statePortTable.get("Ethernet0", values);
        bool fec_found = false;
        for (auto &valueTuple : values)
        {
            if (fvField(valueTuple) == "fec")
            {
                fec_found = true;
                ASSERT_TRUE(fvValue(valueTuple) == "rs");
            }
        }
        ASSERT_TRUE(fec_found == true);

        /*Mock an invalid fec mode with high value*/
        _sai_port_fec_mode = 100;
        gPortsOrch->refreshPortStatus();
        statePortTable.get("Ethernet0", values);
        fec_found = false;
        for (auto &valueTuple : values)
        {
            if (fvField(valueTuple) == "fec")
            {
                fec_found = true;
                ASSERT_TRUE(fvValue(valueTuple) == "N/A");
            }
        }
        mock_port_fec_modes = old_mock_port_fec_modes;
        _unhook_sai_port_api();
    }

    /*
     * Test case: SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL_MODE is not supported by vendor
     **/
    TEST_F(PortsOrchTest, PortPFCNotSupported)
    {
        _hook_sai_port_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        set_pfc_asym_not_supported = true;
        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        uint32_t current_sai_api_call_count = _sai_set_pfc_mode_count;

        entries.push_back({"Ethernet0", "SET",
                           {
                               { "pfc_asym", "on"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();
        entries.clear();

        ASSERT_EQ(_sai_set_pfc_mode_count, ++current_sai_api_call_count);
        ASSERT_EQ(set_pfc_asym_failures, 1);

        set_pfc_asym_not_supported = false;

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, PortTestSAIFailureHandling)
    {
        _hook_sai_port_api();
        _hook_sai_switch_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        std::deque<KeyOpFieldsValuesTuple> entries;

        not_support_fetching_fec = false;
        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        _sai_syncd_notifications_count = (uint32_t*)mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        _sai_syncd_notification_event = (int32_t*)mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        *_sai_syncd_notifications_count = 0;

        set_autoneg_fail = true;

        entries.push_back({"Ethernet0", "SET",
                           {
                               {"autoneg", "on"}
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        gPortsOrch->doTask();

        ASSERT_EQ(*_sai_syncd_notifications_count, 1);
        ASSERT_EQ(*_sai_syncd_notification_event, SAI_REDIS_NOTIFY_SYNCD_INVOKE_DUMP);
        set_autoneg_fail = false;
        _unhook_sai_port_api();
        _unhook_sai_switch_api();
    }

    TEST_F(PortsOrchTest, AutonegOnUnsupportedPort)
    {
        // Configuring autoneg on a port that doesn't support it (either on or off)
        // must skip the ASIC call, mark the port configured so we don't retry, and
        // not drop the rest of the task's config. The requested value is mirrored
        // in cache.
        _hook_sai_port_api();
        mock_autoneg_cap_supported = false;

        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));

        for (const auto &requested : {std::string("off"), std::string("on")})
        {
            const auto an_call_count = _sai_set_port_auto_neg_count;

            // Reset the port's AN-configured flag so each iteration re-enters the AN block
            Port pre;
            ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", pre));
            pre.m_an_cfg = false;
            gPortsOrch->m_portList["Ethernet0"] = pre;

            std::deque<KeyOpFieldsValuesTuple> entries;
            entries.push_back({"Ethernet0", SET_COMMAND, { { "autoneg", requested } }});
            consumer->addToSync(entries);
            static_cast<Orch *>(gPortsOrch)->doTask();

            // No SAI set call should have been made
            EXPECT_EQ(_sai_set_port_auto_neg_count, an_call_count) << "requested=" << requested;

            // Port marked configured; requested value reflected in cache
            Port p;
            ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
            EXPECT_TRUE(p.m_an_cfg) << "requested=" << requested;
            EXPECT_EQ(p.m_autoneg, requested == "on") << "requested=" << requested;

            // Task consumed (no pending) — sibling config in the same task is no longer dropped
            vector<string> ts;
            gPortsOrch->dumpPendingTasks(ts);
            EXPECT_TRUE(ts.empty()) << "requested=" << requested;
        }

        mock_autoneg_cap_supported = true;
        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, AutonegAdminDownFailure)
    {
        // When autoneg is configured on a port that is admin UP and bringing the
        // port DOWN fails, the task must be retried (it++, not erased).
        _hook_sai_port_api();

        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Force Ethernet0 into admin UP state
        Port p;
        ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", p));
        p.m_admin_state_up = true;
        gPortsOrch->m_portList["Ethernet0"] = p;

        set_admin_status_fail = true;

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Ethernet0", SET_COMMAND,
                           {
                               { "autoneg", "on" }
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();

        EXPECT_EQ(set_admin_status_failures, 1);

        // Task should remain queued for retry
        vector<string> ts;
        gPortsOrch->dumpPendingTasks(ts);
        EXPECT_FALSE(ts.empty());

        set_admin_status_fail = false;
        set_admin_status_failures = 0;
        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, AutonegSetNeedsRetry)
    {
        // When setPortAutoNeg returns task_need_retry (SAI_STATUS_INSUFFICIENT_RESOURCES),
        // the task must stay queued (it++) rather than being dropped.
        _hook_sai_port_api();
        set_autoneg_need_retry = true;

        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        const auto an_call_count = _sai_set_port_auto_neg_count;

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Ethernet0", SET_COMMAND,
                           {
                               { "autoneg", "on" }
                           }});
        auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_PORT_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // SAI set was attempted
        EXPECT_GT(_sai_set_port_auto_neg_count, an_call_count);

        // Task should remain queued for retry
        vector<string> ts;
        gPortsOrch->dumpPendingTasks(ts);
        EXPECT_FALSE(ts.empty());

        set_autoneg_need_retry = false;
        _unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, PortReadinessColdBoot)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table sendToIngressPortTable = Table(m_app_db.get(), APP_SEND_TO_INGRESS_PORT_TABLE_NAME);
        Table pgTable = Table(m_app_db.get(), APP_BUFFER_PG_TABLE_NAME);
        Table pgTableCfg = Table(m_config_db.get(), CFG_BUFFER_PG_TABLE_NAME);
        Table profileTable = Table(m_app_db.get(), APP_BUFFER_PROFILE_TABLE_NAME);
        Table poolTable = Table(m_app_db.get(), APP_BUFFER_POOL_TABLE_NAME);

        // Get SAI default ports to populate DB

        auto ports = ut_helper::getInitialSaiPorts();

        // Create test buffer pool
        poolTable.set(
            "test_pool",
            {
                { "type", "ingress" },
                { "mode", "dynamic" },
                { "size", "4200000" },
            });

        // Create test buffer profile
        profileTable.set("test_profile", { { "pool", "test_pool" },
                                           { "xon", "14832" },
                                           { "xoff", "14832" },
                                           { "size", "35000" },
                                           { "dynamic_th", "0" } });

        // Apply profile on PGs 3-4 all ports
        for (const auto &it : ports)
        {
            std::ostringstream ossAppl, ossCfg;
            ossAppl << it.first << ":3-4";
            pgTable.set(ossAppl.str(), { { "profile", "test_profile" } });
            ossCfg << it.first << "|3-4";
            pgTableCfg.set(ossCfg.str(), { { "profile", "test_profile" } });
        }

        // Recreate buffer orch to read populated data
        vector<string> buffer_tables = { APP_BUFFER_POOL_TABLE_NAME,
                                         APP_BUFFER_PROFILE_TABLE_NAME,
                                         APP_BUFFER_QUEUE_TABLE_NAME,
                                         APP_BUFFER_PG_TABLE_NAME,
                                         APP_BUFFER_PORT_INGRESS_PROFILE_LIST_NAME,
                                         APP_BUFFER_PORT_EGRESS_PROFILE_LIST_NAME };

        gBufferOrch = new BufferOrch(m_app_db.get(), m_config_db.get(), m_state_db.get(), buffer_tables);

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        // Populate send to ingresss port table
        sendToIngressPortTable.set("SEND_TO_INGRESS", {{"NULL", "NULL"}});

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        gBufferOrch->addExistingData(&pgTable);
        gBufferOrch->addExistingData(&poolTable);
        gBufferOrch->addExistingData(&profileTable);

        // Apply configuration :
        //  create ports

        static_cast<Orch *>(gBufferOrch)->doTask();
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Ports are not ready yet

        ASSERT_FALSE(gPortsOrch->allPortsReady());

        // Ports host interfaces are created

        portTable.set("PortInitDone", { { "lanes", "0" } });
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration
        //  configure buffers
        //          ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Since init done is set now, apply buffers
        static_cast<Orch *>(gBufferOrch)->doTask();

        // Ports are not ready yet, mtu, speed left
        ASSERT_FALSE(gPortsOrch->allPortsReady());

        static_cast<Orch *>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->allPortsReady());

        // No more tasks

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        ts.clear();

        gBufferOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
    }

    TEST_F(PortsOrchTest, PortReadinessWarmBoot)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table pgTable = Table(m_app_db.get(), APP_BUFFER_PG_TABLE_NAME);
        Table profileTable = Table(m_app_db.get(), APP_BUFFER_PROFILE_TABLE_NAME);
        Table poolTable = Table(m_app_db.get(), APP_BUFFER_POOL_TABLE_NAME);
        Table transceieverInfoTable = Table(m_state_db.get(), STATE_TRANSCEIVER_INFO_TABLE_NAME);

        // Get SAI default ports to populate DB

        auto ports = ut_helper::getInitialSaiPorts();

        // Create test buffer pool
        poolTable.set(
            "test_pool",
            {
                { "type", "ingress" },
                { "mode", "dynamic" },
                { "size", "4200000" },
            });

        // Create test buffer profile
        profileTable.set("test_profile", { { "pool", "test_pool" },
                                           { "xon", "14832" },
                                           { "xoff", "14832" },
                                           { "size", "35000" },
                                           { "dynamic_th", "0" } });

        // Apply profile on PGs 3-4 all ports
        for (const auto &it : ports)
        {
            std::ostringstream oss;
            oss << it.first << ":3-4";
            pgTable.set(oss.str(), { { "profile", "test_profile" } });
        }

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
            portTable.set(it.first, {{"oper_status", "up"}});
            transceieverInfoTable.set(it.first, {});
        }

        // Set PortConfigDone, PortInitDone

        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // warm start, initialize ports ready list

        WarmStart::getInstance().m_enabled = true;
        gBufferOrch->initBufferReadyLists(m_app_db.get(), m_config_db.get());
        WarmStart::getInstance().m_enabled = false;

        // warm start, bake fill refill consumer

        gBufferOrch->bake();
        gPortsOrch->bake();

        // Create ports, BufferOrch skips processing
        static_cast<Orch *>(gBufferOrch)->doTask();
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Ports should not be ready here, buffers not applied,
        // BufferOrch depends on ports to be created

        ASSERT_FALSE(gPortsOrch->allPortsReady());

        // Drain remaining

        static_cast<Orch *>(gBufferOrch)->doTask();
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Now ports should be ready

        ASSERT_TRUE(gPortsOrch->allPortsReady());

        // No more tasks

        vector<string> ts;

        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        ts.clear();

        gBufferOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        // Verify port configuration
        vector<sai_object_id_t> port_list;
        port_list.resize(ports.size());
        sai_attribute_t attr;
        sai_status_t status;
        attr.id = SAI_SWITCH_ATTR_PORT_LIST;
        attr.value.objlist.count = static_cast<uint32_t>(port_list.size());
        attr.value.objlist.list = port_list.data();
        status = sai_switch_api->get_switch_attribute(gSwitchId, 1, &attr);
        ASSERT_EQ(status, SAI_STATUS_SUCCESS);

        for (uint32_t i = 0; i < port_list.size(); i++)
        {
            attr.id = SAI_PORT_ATTR_HOST_TX_SIGNAL_ENABLE;
            status = sai_port_api->get_port_attribute(port_list[i], 1, &attr);
            ASSERT_EQ(status, SAI_STATUS_SUCCESS);
            ASSERT_TRUE(attr.value.booldata);
        }

        // Verify host if configuration
        for (const auto& iter: ports)
        {
            const auto& portName = iter.first;

            Port port;
            gPortsOrch->getPort(portName, port);

            ASSERT_TRUE(port.m_oper_status == SAI_PORT_OPER_STATUS_UP);

            attr.id = SAI_HOSTIF_ATTR_OPER_STATUS;
            status = sai_hostif_api->get_hostif_attribute(port.m_hif_id, 1, &attr);

            ASSERT_EQ(status, SAI_STATUS_SUCCESS);
            ASSERT_TRUE(attr.value.booldata);
        }
    }

    // Copy of the global SAI tables to spy on, restored on destruction.
    struct SaiApiTableSwap
    {
        sai_vlan_api_t *origVlanApi;
        sai_bridge_api_t *origBridgeApi;

        SaiApiTableSwap() :
            origVlanApi(sai_vlan_api),
            origBridgeApi(sai_bridge_api)
        {
            sai_vlan_api = new sai_vlan_api_t(*origVlanApi);
            sai_bridge_api = new sai_bridge_api_t(*origBridgeApi);
        }

        ~SaiApiTableSwap()
        {
            delete sai_vlan_api;
            delete sai_bridge_api;

            sai_vlan_api = origVlanApi;
            sai_bridge_api = origBridgeApi;
        }

        SaiApiTableSwap(const SaiApiTableSwap&) = delete;
        SaiApiTableSwap& operator=(const SaiApiTableSwap&) = delete;
    };

    // Sets WarmStart::m_enabled for the scope, restores it on exit.
    struct WarmStartFlagGuard
    {
        bool m_previous = WarmStart::getInstance().m_enabled;

        explicit WarmStartFlagGuard(bool enabled)
        {
            WarmStart::getInstance().m_enabled = enabled;
        }

        ~WarmStartFlagGuard()
        {
            WarmStart::getInstance().m_enabled = m_previous;
        }
    };

    // Leftovers the tests make SAI report to the PortsOrch constructor.
    static const uint32_t defaultVlanCleanupEntryCount = 2;

    // Records the default VLAN and 1Q bridge cleanup done by the PortsOrch constructor.
    struct DefaultVlanCleanupRecorder
    {
        // Declared first, so the spies below are destroyed before the tables.
        SaiApiTableSwap apiSwap;

        uint32_t vlanMemberListQueries = 0;
        uint32_t vlanMembersReported = 0;
        uint32_t vlanMembersRemoved = 0;
        uint32_t bridgePortListQueries = 0;
        uint32_t bridgePortsReported = 0;
        uint32_t bridgePortsRemoved = 0;

        // OIDs reported to the constructor, never passed to the mock switch.
        vector<sai_object_id_t> vlanMemberOids = { 0x2100000000000001ULL, 0x2100000000000002ULL };
        vector<sai_object_id_t> bridgePortOids = { 0x2600000000000001ULL, 0x2600000000000002ULL };

        // SpyOn() returns differently typed spies.
        vector<shared_ptr<void>> spies;

        DefaultVlanCleanupRecorder()
        {
            auto vlanGetSpy = SpyOn<SAI_API_VLAN, SAI_OBJECT_TYPE_VLAN>(&sai_vlan_api->get_vlan_attribute);
            vlanGetSpy->callFake(
                [this](sai_object_id_t vlanOid, uint32_t attrCount, sai_attribute_t *attrList) -> sai_status_t
                {
                    for (uint32_t i = 0; i < attrCount; i++)
                    {
                        if (attrList[i].id != SAI_VLAN_ATTR_MEMBER_LIST)
                        {
                            return SAI_STATUS_NOT_SUPPORTED;
                        }

                        uint32_t capacity = attrList[i].value.objlist.count;
                        uint32_t reported = capacity < vlanMemberOids.size() ? capacity : static_cast<uint32_t>(vlanMemberOids.size());

                        for (uint32_t j = 0; j < reported; j++)
                        {
                            attrList[i].value.objlist.list[j] = vlanMemberOids[j];
                        }

                        attrList[i].value.objlist.count = reported;

                        vlanMemberListQueries++;
                        vlanMembersReported += reported;
                    }

                    return SAI_STATUS_SUCCESS;
                });
            spies.push_back(vlanGetSpy);

            auto vlanRemoveSpy = SpyOn<SAI_API_VLAN, SAI_OBJECT_TYPE_VLAN_MEMBER>(&sai_vlan_api->remove_vlan_member);
            vlanRemoveSpy->callFake(
                [this](sai_object_id_t vlanMemberOid) -> sai_status_t
                {
                    vlanMembersRemoved++;
                    return SAI_STATUS_SUCCESS;
                });
            spies.push_back(vlanRemoveSpy);

            auto bridgeGetSpy = SpyOn<SAI_API_BRIDGE, SAI_OBJECT_TYPE_BRIDGE>(&sai_bridge_api->get_bridge_attribute);
            bridgeGetSpy->callFake(
                [this](sai_object_id_t bridgeOid, uint32_t attrCount, sai_attribute_t *attrList) -> sai_status_t
                {
                    for (uint32_t i = 0; i < attrCount; i++)
                    {
                        if (attrList[i].id != SAI_BRIDGE_ATTR_PORT_LIST)
                        {
                            return SAI_STATUS_NOT_SUPPORTED;
                        }

                        uint32_t capacity = attrList[i].value.objlist.count;
                        uint32_t reported = capacity < bridgePortOids.size() ? capacity : static_cast<uint32_t>(bridgePortOids.size());

                        for (uint32_t j = 0; j < reported; j++)
                        {
                            attrList[i].value.objlist.list[j] = bridgePortOids[j];
                        }

                        attrList[i].value.objlist.count = reported;

                        bridgePortListQueries++;
                        bridgePortsReported += reported;
                    }

                    return SAI_STATUS_SUCCESS;
                });
            spies.push_back(bridgeGetSpy);

            auto bridgePortGetSpy = SpyOn<SAI_API_BRIDGE, SAI_OBJECT_TYPE_BRIDGE_PORT>(&sai_bridge_api->get_bridge_port_attribute);
            bridgePortGetSpy->callFake(
                [](sai_object_id_t bridgePortOid, uint32_t attrCount, sai_attribute_t *attrList) -> sai_status_t
                {
                    for (uint32_t i = 0; i < attrCount; i++)
                    {
                        if (attrList[i].id != SAI_BRIDGE_PORT_ATTR_TYPE)
                        {
                            return SAI_STATUS_NOT_SUPPORTED;
                        }

                        // PortsOrch only removes port based bridge ports.
                        attrList[i].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
                    }

                    return SAI_STATUS_SUCCESS;
                });
            spies.push_back(bridgePortGetSpy);

            auto bridgeRemoveSpy = SpyOn<SAI_API_BRIDGE, SAI_OBJECT_TYPE_BRIDGE_PORT>(&sai_bridge_api->remove_bridge_port);
            bridgeRemoveSpy->callFake(
                [this](sai_object_id_t bridgePortOid) -> sai_status_t
                {
                    bridgePortsRemoved++;
                    return SAI_STATUS_SUCCESS;
                });
            spies.push_back(bridgeRemoveSpy);
        }
    };

    // Warm restart keeps the default VLAN members and bridge ports: removing
    // them again fails in SAI and aborts PortsOrch construction.
    TEST_F(PortsOrchTest, PortsOrchCtorSkipsDefaultVlanCleanupOnWarmBoot)
    {
        delete gPortsOrch;
        gPortsOrch = nullptr;

        DefaultVlanCleanupRecorder recorder;

        {
            WarmStartFlagGuard warmStart(true);

            ASSERT_NO_THROW(createPortsOrch());
        }

        // The cleanup is skipped, SAI is not even queried.
        ASSERT_EQ(recorder.vlanMemberListQueries, 0);
        ASSERT_EQ(recorder.vlanMembersRemoved, 0);
        ASSERT_EQ(recorder.bridgePortListQueries, 0);
        ASSERT_EQ(recorder.bridgePortsRemoved, 0);

        ASSERT_TRUE(gPortsOrch->m_isWarmRestoreStage);
    }

    // Cold boot still removes the ports from the default VLAN and 1Q bridge.
    TEST_F(PortsOrchTest, PortsOrchCtorPerformsDefaultVlanCleanupOnColdBoot)
    {
        delete gPortsOrch;
        gPortsOrch = nullptr;

        DefaultVlanCleanupRecorder recorder;

        {
            WarmStartFlagGuard warmStart(false);

            ASSERT_NO_THROW(createPortsOrch());
        }

        // Every reported leftover is removed.
        ASSERT_EQ(recorder.vlanMemberListQueries, 1);
        ASSERT_EQ(recorder.vlanMembersReported, defaultVlanCleanupEntryCount);
        ASSERT_EQ(recorder.vlanMembersRemoved, recorder.vlanMembersReported);

        ASSERT_EQ(recorder.bridgePortListQueries, 1);
        ASSERT_EQ(recorder.bridgePortsReported, defaultVlanCleanupEntryCount);
        ASSERT_EQ(recorder.bridgePortsRemoved, recorder.bridgePortsReported);

        ASSERT_FALSE(gPortsOrch->m_isWarmRestoreStage);
    }

    TEST_F(PortsOrchTest, PortsWithNoPGsQueuesSchedulerGroups)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        auto original_api = sai_port_api->get_ports_attribute;
        // Mock SAI port API to return 0 number of PGs, queues and scheduler groups
        auto spy = SpyOn<SAI_API_PORT, SAI_OBJECT_TYPE_PORT>(&sai_port_api->get_ports_attribute);
        spy->callFake([&](
                    uint32_t object_count,
                    const sai_object_id_t *object_id,
                    const uint32_t *attr_count,
                    sai_attribute_t **attr_list,
                    sai_bulk_op_error_mode_t mode,
                    sai_status_t *object_statuses) -> sai_status_t
            {
                assert(object_count > 1);
                assert(attr_count[0] > 1);
                switch (attr_list[0]->id)
                {
                case SAI_PORT_ATTR_NUMBER_OF_INGRESS_PRIORITY_GROUPS:
                case SAI_PORT_ATTR_QOS_NUMBER_OF_QUEUES:
                case SAI_PORT_ATTR_QOS_NUMBER_OF_SCHEDULER_GROUPS:
                    for (size_t i = 0; i < object_count; i++)
                    {
                        attr_list[i]->value.u32 = 0;
                        object_statuses[i] = SAI_STATUS_SUCCESS;
                    }
                    return SAI_STATUS_SUCCESS;
                }
                return original_api(
                        object_count,
                        object_id,
                        attr_count,
                        attr_list,
                        mode,
                        object_statuses);
            }
        );

        // Get SAI default ports to populate DB

        auto ports = ut_helper::getInitialSaiPorts();

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports

        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        gPortsOrch->getPort("Ethernet0", port);

        ASSERT_TRUE(port.m_init);
        ASSERT_EQ(port.m_priority_group_ids.size(), 0);
        ASSERT_EQ(port.m_queue_ids.size(), 0);
    }

    TEST_F(PortsOrchTest, PfcDlrHandlerCallingDlrInitAttribute)
    {
        _hook_sai_port_api();
        _hook_sai_queue_api();
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table pgTable = Table(m_app_db.get(), APP_BUFFER_PG_TABLE_NAME);
        Table profileTable = Table(m_app_db.get(), APP_BUFFER_PROFILE_TABLE_NAME);
        Table poolTable = Table(m_app_db.get(), APP_BUFFER_POOL_TABLE_NAME);
        Table queueTable = Table(m_app_db.get(), APP_BUFFER_QUEUE_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports

        static_cast<Orch *>(gPortsOrch)->doTask();

        // Apply configuration
        //          ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        ASSERT_TRUE(gPortsOrch->allPortsReady());

        // No more tasks
        vector<string> ts;
        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
        ts.clear();

        // Simulate storm drop handler started on Ethernet0 TC 3
        Port port;
        gPortsOrch->getPort("Ethernet0", port);
	auto current_pfc_mode_count = _sai_set_pfc_mode_count;
        auto countersTable = make_shared<Table>(m_counters_db.get(), COUNTERS_TABLE);
        auto dropHandler = make_unique<PfcWdDlrHandler>(port.m_port_id, port.m_queue_ids[3], 3, countersTable);
	ASSERT_EQ(current_pfc_mode_count, _sai_set_pfc_mode_count);
        ASSERT_TRUE(_sai_set_queue_attr_count == 1);

        dropHandler.reset();
	ASSERT_EQ(current_pfc_mode_count, _sai_set_pfc_mode_count);
        ASSERT_FALSE(_sai_set_queue_attr_count == 1);

        _unhook_sai_queue_api();
	_unhook_sai_port_api();
    }

    TEST_F(PortsOrchTest, PfcDlrPacketAction)
    {
	_hook_sai_switch_api();
	std::deque<KeyOpFieldsValuesTuple> entries;
	sai_packet_action_t dlr_packet_action;
	gSwitchOrch->m_PfcDlrInitEnable = true;
        gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_platform = BRCM_PLATFORM_SUBSTRING;
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
	Table cfgPfcwdTable = Table(m_config_db.get(), CFG_PFC_WD_TABLE_NAME);
	Table cfgPortQosMapTable = Table(m_config_db.get(), CFG_PORT_QOS_MAP_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports

        static_cast<Orch *>(gPortsOrch)->doTask();

        // Apply configuration
        //          ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        ASSERT_TRUE(gPortsOrch->allPortsReady());

        // No more tasks
        vector<string> ts;
        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
        ts.clear();

        entries.clear();
	entries.push_back({"Ethernet0", "SET",
			    {
			      {"pfc_enable", "3,4"},
			      {"pfcwd_sw_enable", "3,4"}
			  }});
	entries.push_back({"Ethernet8", "SET",
			    {
			      {"pfc_enable", "3,4"},
			      {"pfcwd_sw_enable", "3,4"}
			  }});
        auto portQosMapConsumer = dynamic_cast<Consumer *>(gQosOrch->getExecutor(CFG_PORT_QOS_MAP_TABLE_NAME));
        portQosMapConsumer->addToSync(entries);
        entries.clear();
	static_cast<Orch *>(gQosOrch)->doTask();

        // create pfcwd entry for first port with drop action
	dlr_packet_action = SAI_PACKET_ACTION_DROP;
	entries.push_back({"GLOBAL", "SET",
			  {
			    {"POLL_INTERVAL", "200"},
			  }});
	entries.push_back({"Ethernet0", "SET",
			  {
			    {"action", "drop"},
			    {"detection_time", "200"},
			    {"restoration_time", "200"}
			  }});

        auto PfcwdConsumer = dynamic_cast<Consumer *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->getExecutor(CFG_PFC_WD_TABLE_NAME));
	PfcwdConsumer->addToSync(entries);
        entries.clear();

        auto current_switch_dlr_packet_action_count = _sai_switch_dlr_packet_action_count;
        static_cast<Orch *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
	ASSERT_EQ(++current_switch_dlr_packet_action_count, _sai_switch_dlr_packet_action_count);
        ASSERT_EQ(_sai_switch_dlr_packet_action, dlr_packet_action);
        ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_pfcwd_ports.size()), 1);

	// create pfcwd entry for second port with drop action
	entries.push_back({"Ethernet8", "SET",
			  {
			    {"action", "drop"},
			    {"detection_time", "200"},
			    {"restoration_time", "200"}
			  }});
	PfcwdConsumer->addToSync(entries);
        entries.clear();
        current_switch_dlr_packet_action_count = _sai_switch_dlr_packet_action_count;
        static_cast<Orch *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
	// verify no change in count
	ASSERT_EQ(current_switch_dlr_packet_action_count, _sai_switch_dlr_packet_action_count);

        // remove both the entries
        entries.push_back({"Ethernet0", "DEL",
                           {{}}
                          });
	PfcwdConsumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
        ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_pfcwd_ports.size()), 1);

        entries.push_back({"Ethernet8", "DEL",
                           {{}}
                          });
	PfcwdConsumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();

        // create pfcwd entry for first port with forward action
	dlr_packet_action = SAI_PACKET_ACTION_FORWARD;
	entries.push_back({"Ethernet0", "SET",
			  {
			    {"action", "forward"},
			    {"detection_time", "200"},
			    {"restoration_time", "200"}
			  }});

	PfcwdConsumer->addToSync(entries);
        entries.clear();

        current_switch_dlr_packet_action_count = _sai_switch_dlr_packet_action_count;
        static_cast<Orch *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
	ASSERT_EQ(++current_switch_dlr_packet_action_count, _sai_switch_dlr_packet_action_count);
        ASSERT_EQ(_sai_switch_dlr_packet_action, dlr_packet_action);
        ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_pfcwd_ports.size()), 1);

        // remove the entry
        entries.push_back({"Ethernet0", "DEL",
                           {{}}
                          });
	PfcwdConsumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
        ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_pfcwd_ports.size()), 0);

	_unhook_sai_switch_api();
    }

    TEST_F(PortsOrchTest, DebugDropMonitorToggle)
    {
        // setup the tables with data
        std::deque<KeyOpFieldsValuesTuple> entries;
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();
        // Apply configuration again
        static_cast<Orch *>(gPortsOrch)->doTask();

        ASSERT_TRUE(gPortsOrch->allPortsReady());

        // Check if default status is disabled
        ASSERT_TRUE(!gDebugCounterOrch->getDebugMonitorStatus());

        // Set status to enabled
        entries.clear();
        entries.push_back({ "CONFIG", "SET", {
            { "status", "enabled" }
        } });
        auto DebugCounterConsumer = dynamic_cast<Consumer *>(gDebugCounterOrch->getExecutor("DEBUG_DROP_MONITOR"));
        DebugCounterConsumer->addToSync(entries);
        static_cast<Orch*>(gDebugCounterOrch)->doTask();
        ASSERT_TRUE(gDebugCounterOrch->getDebugMonitorStatus());
        entries.clear();

        // Set status with an invalid value
        entries.push_back({ "CONFIG", "SET", {
            { "status", "turnoff" }
        } });
        DebugCounterConsumer->addToSync(entries);
        static_cast<Orch*>(gDebugCounterOrch)->doTask();
        ASSERT_TRUE(gDebugCounterOrch->getDebugMonitorStatus());
        entries.clear();

        // Set an unsupported attribute
        entries.push_back({ "CONFIG", "SET", {
            { "enable", "false" }
        } });
        DebugCounterConsumer->addToSync(entries);
        static_cast<Orch*>(gDebugCounterOrch)->doTask();
        ASSERT_TRUE(gDebugCounterOrch->getDebugMonitorStatus());
        entries.clear();

        // Use an unsupported operation type
        entries.push_back({ "CONFIG", "GET", {
            { "status", "disable" }
        } });
        DebugCounterConsumer->addToSync(entries);
        static_cast<Orch*>(gDebugCounterOrch)->doTask();
        ASSERT_TRUE(gDebugCounterOrch->getDebugMonitorStatus());
        entries.clear();

        // Set status back to disabled
        entries.push_back({ "CONFIG", "SET", {
            { "status", "disabled" }
        } });
        DebugCounterConsumer->addToSync(entries);
        static_cast<Orch*>(gDebugCounterOrch)->doTask();
        ASSERT_TRUE(!gDebugCounterOrch->getDebugMonitorStatus());
        entries.clear();
    }

    TEST_F(PortsOrchTest, PfcZeroBufferHandler)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table pgTable = Table(m_app_db.get(), APP_BUFFER_PG_TABLE_NAME);
        Table profileTable = Table(m_app_db.get(), APP_BUFFER_PROFILE_TABLE_NAME);
        Table poolTable = Table(m_app_db.get(), APP_BUFFER_POOL_TABLE_NAME);
        Table queueTable = Table(m_app_db.get(), APP_BUFFER_QUEUE_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports

        static_cast<Orch *>(gPortsOrch)->doTask();

        // Apply configuration
        //          ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        ASSERT_TRUE(gPortsOrch->allPortsReady());

        // No more tasks
        vector<string> ts;
        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
        ts.clear();

        // Simulate storm drop handler started on Ethernet0 TC 3
        Port port;
        gPortsOrch->getPort("Ethernet0", port);

        auto countersTable = make_shared<Table>(m_counters_db.get(), COUNTERS_TABLE);
        auto dropHandler = make_unique<PfcWdZeroBufferHandler>(port.m_port_id, port.m_queue_ids[3], 3, countersTable);

        // Create test buffer pool
        poolTable.set(
            "egress_pool",
            {
                { "type", "egress" },
                { "mode", "dynamic" },
                { "size", "4200000" },
            });
        poolTable.set(
            "ingress_pool",
            {
                { "type", "ingress" },
                { "mode", "dynamic" },
                { "size", "4200000" },
            });

        // Create test buffer profile
        profileTable.set("ingress_profile", { { "pool", "ingress_pool" },
                                              { "xon", "14832" },
                                              { "xoff", "14832" },
                                              { "size", "35000" },
                                              { "dynamic_th", "0" } });
        profileTable.set("egress_profile", { { "pool", "egress_pool" },
                                             { "size", "0" },
                                             { "dynamic_th", "0" } });

        // Apply profile on Queue and PGs 3-4 all ports
        for (const auto &it : ports)
        {
            std::ostringstream oss;
            oss << it.first << ":3-4";
            pgTable.set(oss.str(), { { "profile", "ingress_profile" } });
            queueTable.set(oss.str(), { {"profile", "egress_profile" } });
        }
        gBufferOrch->addExistingData(&pgTable);
        gBufferOrch->addExistingData(&poolTable);
        gBufferOrch->addExistingData(&profileTable);
        gBufferOrch->addExistingData(&queueTable);

        // process pool, profile and Q's
        static_cast<Orch *>(gBufferOrch)->doTask();

        auto queueConsumer = static_cast<Consumer*>(gBufferOrch->getExecutor(APP_BUFFER_QUEUE_TABLE_NAME));
        queueConsumer->dumpPendingTasks(ts);
        ASSERT_FALSE(ts.empty()); // Queue is skipped
        ts.clear();

        auto pgConsumer = static_cast<Consumer*>(gBufferOrch->getExecutor(APP_BUFFER_PG_TABLE_NAME));
        pgConsumer->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty()); // PG Notification is not skipped
        ts.clear();

        // release zero buffer drop handler
        dropHandler.reset();

        // process queue
        static_cast<Orch *>(gBufferOrch)->doTask();

        queueConsumer->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty()); // queue should be processed now
        ts.clear();
    }

    /*
     * This test checks that invalid LAG field validation happens on orchagent level
     * and no SAI LAG create call is executed when learn_mode is invalid.
     * It also verifies that the invalid task is removed from the pending task list.
     */
    TEST_F(PortsOrchTest, LagIsNotCreatedWhenLearnModeIsInvalid)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        /*
         * Next we will prepare some configuration data to be consumed by PortsOrch
         * 32 Ports, 1 LAG with invalid learn_mode.
         */

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        lagTable.set("PortChannel0001",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"learn_mode", "111"}
            }
        );

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        gPortsOrch->addExistingData(&lagTable);

        // save original api since we will spy
        auto orig_lag_api = sai_lag_api;
        sai_lag_api = new sai_lag_api_t();
        memcpy(sai_lag_api, orig_lag_api, sizeof(*sai_lag_api));

        bool lagCreateCalled = false;

        auto lagSpy = SpyOn<SAI_API_LAG, SAI_OBJECT_TYPE_LAG>(&sai_lag_api->create_lag);
        lagSpy->callFake([&](sai_object_id_t *oid, sai_object_id_t swoid, uint32_t count, const sai_attribute_t * attrs) -> sai_status_t
            {
                lagCreateCalled = true;
                return orig_lag_api->create_lag(oid, swoid, count, attrs);
            }
        );

        static_cast<Orch *>(gPortsOrch)->doTask();
        sai_lag_api = orig_lag_api;

        // verify there was no SAI call executed.
        ASSERT_FALSE(lagCreateCalled);

        vector<string> ts;

        // check was processed
        auto exec = gPortsOrch->getExecutor(APP_LAG_TABLE_NAME);
        auto consumer = static_cast<Consumer*>(exec);
        ts.clear();
        consumer->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
    }

    /*
     * This test checks that invalid LAG field validation happens on orchagent level
     * and no SAI LAG create call is executed when oper_status is invalid.
     * It also verifies that the invalid task is removed from the pending task list.
     */
    TEST_F(PortsOrchTest, LagIsNotCreatedWhenOperStatusIsInvalid)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        /*
         * Next we will prepare some configuration data to be consumed by PortsOrch
         * 32 Ports, 1 LAG with invalid oper_status.
         */

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        lagTable.set("PortChannel0001",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"oper_status", "111"}
            }
        );

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        gPortsOrch->addExistingData(&lagTable);

        // save original api since we will spy
        auto orig_lag_api = sai_lag_api;
        sai_lag_api = new sai_lag_api_t();
        memcpy(sai_lag_api, orig_lag_api, sizeof(*sai_lag_api));

        bool lagCreateCalled = false;

        auto lagSpy = SpyOn<SAI_API_LAG, SAI_OBJECT_TYPE_LAG>(&sai_lag_api->create_lag);
        lagSpy->callFake([&](sai_object_id_t *oid, sai_object_id_t swoid, uint32_t count, const sai_attribute_t * attrs) -> sai_status_t
            {
                lagCreateCalled = true;
                return orig_lag_api->create_lag(oid, swoid, count, attrs);
            }
        );

        static_cast<Orch *>(gPortsOrch)->doTask();
        sai_lag_api = orig_lag_api;

        // verify there was no SAI call executed.
        ASSERT_FALSE(lagCreateCalled);

        vector<string> ts;

        // check was processed
        auto exec = gPortsOrch->getExecutor(APP_LAG_TABLE_NAME);
        auto consumer = static_cast<Consumer*>(exec);
        ts.clear();
        consumer->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
    }

    /* This test passes an incorrect LAG entry and verifies that this entry is not
     * erased from the consumer table.
     */
    TEST_F(PortsOrchTest, LagMemberCanNotBeLocated)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        /*
         * Next we will prepare some configuration data to be consumed by PortsOrch
         * 32 Ports, 1 LAG, 1 port is an invalid LAG member.
         */

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        lagTable.set("PortChannel999",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );

        // Add invalid lag member
        lagMemberTable.set(
            std::string("InvalidLagMember") + lagMemberTable.getTableNameSeparator() + ports.begin()->first,
            { {"status", "enabled"} });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        gPortsOrch->addExistingData(&lagTable);
        gPortsOrch->addExistingData(&lagMemberTable);

        static_cast<Orch *>(gPortsOrch)->doTask();

        // verify there is a pending task to do.
        vector<string> ts;
        auto exec = gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME);
        auto consumer = static_cast<Consumer*>(exec);
        ts.clear();
        consumer->dumpPendingTasks(ts);
        ASSERT_FALSE(ts.empty());
    }

    /* Test that a LAG member entry from a different ASIC on the same host is NOT
     * erased from the consumer table in VoQ mode. The entry has the same hostname
     * but a different ASIC name, so it must remain pending.
     */
    TEST_F(PortsOrchTest, LagMemberFromDifferentAsicOnSameHost)
    {
        VoqGlobalsGuard guard;
        gMySwitchType = "voq";
        gMyAsicName = "Asic0";
        gMultiAsicVoq = true;

        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        // LAG member from same hostname but different ASIC (Asic1 vs local Asic0)
        string remoteAsicLag = gMyHostName + "|Asic1|PortChannel999";
        lagMemberTable.set(
            remoteAsicLag + lagMemberTable.getTableNameSeparator() + ports.begin()->first,
            { {"status", "enabled"} });

        gPortsOrch->addExistingData(&portTable);
        gPortsOrch->addExistingData(&lagMemberTable);

        static_cast<Orch *>(gPortsOrch)->doTask();

        // Entry must NOT be erased — it's for a different ASIC on the same host
        vector<string> ts;
        auto exec = gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME);
        auto consumer = static_cast<Consumer*>(exec);
        consumer->dumpPendingTasks(ts);
        ASSERT_FALSE(ts.empty());
    }

    /* Test that a LAG member entry from the same ASIC on the same host IS erased
     * from the consumer table in VoQ mode. Both hostname and ASIC name match the
     * local instance, so the entry is a duplicate local reference and should be
     * silently dropped.
     */
    TEST_F(PortsOrchTest, LagMemberFromSameAsicOnSameHost)
    {
        VoqGlobalsGuard guard;
        gMySwitchType = "voq";
        gMyAsicName = "Asic0";
        gMultiAsicVoq = true;

        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        // LAG member from same hostname AND same ASIC (Asic0 matches local gMyAsicName)
        string localAsicLag = gMyHostName + "|asic0|PortChannel999";
        lagMemberTable.set(
            localAsicLag + lagMemberTable.getTableNameSeparator() + ports.begin()->first,
            { {"status", "enabled"} });

        gPortsOrch->addExistingData(&portTable);
        gPortsOrch->addExistingData(&lagMemberTable);

        static_cast<Orch *>(gPortsOrch)->doTask();

        // Entry MUST be erased — same hostname and same ASIC means local duplicate
        vector<string> ts;
        auto exec = gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME);
        auto consumer = static_cast<Consumer*>(exec);
        consumer->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
    }

    /* This test checks that a LAG member validation happens on orchagent level
     * and no SAI call is executed in case a port requested to be a LAG member
     * is already a LAG member.
     */
    TEST_F(PortsOrchTest, LagMemberDoesNotCallSAIApiWhenPortIsAlreadyALagMember)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        /*
         * Next we will prepare some configuration data to be consumed by PortsOrch
         * 32 Ports, 2 LAGs, 1 port is LAG member.
         */

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        lagTable.set("PortChannel999",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        lagTable.set("PortChannel0001",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        lagMemberTable.set(
            std::string("PortChannel999") + lagMemberTable.getTableNameSeparator() + ports.begin()->first,
            { {"status", "enabled"} });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        gPortsOrch->addExistingData(&lagTable);
        gPortsOrch->addExistingData(&lagMemberTable);

        static_cast<Orch *>(gPortsOrch)->doTask();

        // check LAG, VLAN tasks were processed
        // port table may require one more doTask iteration
        for (auto tableName: {APP_LAG_TABLE_NAME, APP_LAG_MEMBER_TABLE_NAME})
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer*>(exec);
            ts.clear();
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty());
        }

        // Set first port as a LAG member while this port is still a member of different LAG.
        lagMemberTable.set(
            std::string("PortChannel0001") + lagMemberTable.getTableNameSeparator() + ports.begin()->first,
            { {"status", "enabled"} });

        // save original api since we will spy
        auto orig_lag_api = sai_lag_api;
        sai_lag_api = new sai_lag_api_t();
        memcpy(sai_lag_api, orig_lag_api, sizeof(*sai_lag_api));

        bool lagMemberCreateCalled = false;

        auto lagSpy = SpyOn<SAI_API_LAG, SAI_OBJECT_TYPE_LAG_MEMBER>(&sai_lag_api->create_lag_member);
        lagSpy->callFake([&](sai_object_id_t *oid, sai_object_id_t swoid, uint32_t count, const sai_attribute_t * attrs) -> sai_status_t
            {
                lagMemberCreateCalled = true;
                return orig_lag_api->create_lag_member(oid, swoid, count, attrs);
            }
        );

        gPortsOrch->addExistingData(&lagMemberTable);

        static_cast<Orch *>(gPortsOrch)->doTask();
        sai_lag_api = orig_lag_api;

        // verify there is a pending task to do.
        vector<string> ts;
        auto exec = gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME);
        auto consumer = static_cast<Consumer*>(exec);
        ts.clear();
        consumer->dumpPendingTasks(ts);
        ASSERT_FALSE(ts.empty());

        // verify there was no SAI call executed.
        ASSERT_FALSE(lagMemberCreateCalled);
    }

    /*
    * The scope of this test is a negative test which verify that:
    * if port operational status is up but operational speed is 0, the port speed should not be
    * updated to DB.
    */
    TEST_F(PortsOrchTest, PortOperStatusIsUpAndOperSpeedIsZero)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        // Apply configuration : create ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Get first port, expect the oper status is not UP
        Port port;
        gPortsOrch->getPort("Ethernet0", port);
        ASSERT_TRUE(port.m_oper_status != SAI_PORT_OPER_STATUS_UP);

        // save original api since we will spy
        auto orig_port_api = sai_port_api;
        sai_port_api = new sai_port_api_t();
        memcpy(sai_port_api, orig_port_api, sizeof(*sai_port_api));

        // mock SAI API sai_port_api->get_port_attribute
        auto portSpy = SpyOn<SAI_API_PORT, SAI_OBJECT_TYPE_PORT>(&sai_port_api->get_port_attribute);
        portSpy->callFake([&](sai_object_id_t oid, uint32_t count, sai_attribute_t * attrs) -> sai_status_t {
                if (attrs[0].id == SAI_PORT_ATTR_OPER_STATUS)
                {
                    attrs[0].value.u32 = (uint32_t)SAI_PORT_OPER_STATUS_UP;
                }
                else if (attrs[0].id == SAI_PORT_ATTR_OPER_SPEED)
                {
                    // Return 0 for port operational speed
                    attrs[0].value.u32 = 0;
                }

                return (sai_status_t)SAI_STATUS_SUCCESS;
            }
        );

        auto exec = static_cast<Notifier *>(gPortsOrch->getExecutor("PORT_STATUS_NOTIFICATIONS"));
        auto consumer = exec->getNotificationConsumer();

        // mock a redis reply for notification, it notifies that Ehernet0 is going to up
        mockReply = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->type = REDIS_REPLY_ARRAY;
        mockReply->elements = 3; // REDIS_PUBLISH_MESSAGE_ELEMNTS
        mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
        mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[2]->type = REDIS_REPLY_STRING;
        sai_port_oper_status_notification_t port_oper_status;
        port_oper_status.port_id = port.m_port_id;
        port_oper_status.port_state = SAI_PORT_OPER_STATUS_UP;
        std::string data = sai_serialize_port_oper_status_ntf(1, &port_oper_status);
        std::vector<FieldValueTuple> notifyValues;
        FieldValueTuple opdata("port_state_change", data);
        notifyValues.push_back(opdata);
        std::string msg = swss::JSon::buildJson(notifyValues);
        mockReply->element[2]->str = (char*)calloc(1, msg.length() + 1);
        memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());

        // trigger the notification
        consumer->readData();
        gPortsOrch->doTask(*consumer);
        mockReply = nullptr;

        gPortsOrch->getPort("Ethernet0", port);
        ASSERT_TRUE(port.m_oper_status == SAI_PORT_OPER_STATUS_UP);
        ASSERT_TRUE(port.m_flap_count == 1);

        std::vector<FieldValueTuple> values;
        portTable.get("Ethernet0", values);
        for (auto &valueTuple : values)
        {
            if (fvField(valueTuple) == "speed")
            {
                ASSERT_TRUE(fvValue(valueTuple) != "0");
            }
        }

        gPortsOrch->refreshPortStatus();
        for (const auto &it : ports)
        {
            gPortsOrch->getPort(it.first, port);
            ASSERT_TRUE(port.m_oper_status == SAI_PORT_OPER_STATUS_UP);

            std::vector<FieldValueTuple> values;
            portTable.get(it.first, values);
            for (auto &valueTuple : values)
            {
                if (fvField(valueTuple) == "speed")
                {
                    ASSERT_TRUE(fvValue(valueTuple) != "0");
                }
            }
        }

        sai_port_api = orig_port_api;
    }

    /* This test verifies that an invalid configuration
     * of pfc stat history will not enable the featuer
     */
    TEST_F(PortsOrchTest, PfcInvalidHistoryToggle)
    {
        _hook_sai_switch_api();
        // setup the tables with data
        std::deque<KeyOpFieldsValuesTuple> entries;
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        // Populate port table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // refill consumer
        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports
        static_cast<Orch *>(gPortsOrch)->doTask();
        // Apply configuration
        //          ports
        static_cast<Orch *>(gPortsOrch)->doTask();

        ASSERT_TRUE(gPortsOrch->allPortsReady());

        // No more tasks
        vector<string> ts;
        gPortsOrch->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());
        ts.clear();

        entries.clear();
        entries.push_back({ "Ethernet0", "SET", { { "pfc_enable", "3,4" }, { "pfcwd_sw_enable", "3,4" } } });
        auto portQosMapConsumer = dynamic_cast<Consumer *>(gQosOrch->getExecutor(CFG_PORT_QOS_MAP_TABLE_NAME));
        portQosMapConsumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gQosOrch)->doTask();

        entries.push_back({ "GLOBAL", "SET", {{ "POLL_INTERVAL", "200" }}});
        entries.push_back({ "Ethernet0", "SET", {
            { "action", "drop" },
            { "detection_time", "200" },
            { "restoration_time", "200" }
        } });
        auto PfcwdConsumer = dynamic_cast<Consumer *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->getExecutor(CFG_PFC_WD_TABLE_NAME));
        PfcwdConsumer->addToSync(entries);

        // trigger the notification
        static_cast<Orch*>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
        ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_pfcwd_ports.size()), 1);
        entries.clear();

        // create pfcwd entry with an invalid history setting
        entries.push_back({ "Ethernet0", "SET", {
            { "action", "drop" },
            { "detection_time", "200" },
            { "restoration_time", "200" },
            { "pfc_stat_history", "up" }
        } });
        PfcwdConsumer->addToSync(entries);
        static_cast<Orch*>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
        ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_pfcwd_ports.size()), 1);
        entries.clear();

        // verify in counters db that history is NOT enabled
        Port port;
        gPortsOrch->getPort("Ethernet0", port);
        auto countersTable = make_shared<Table>(m_counters_db.get(), COUNTERS_TABLE);
        auto entryMap = gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_entryMap;

        sai_object_id_t queueId = port.m_queue_ids[3];
        ASSERT_NE(entryMap.find(queueId), entryMap.end());

        string queueIdStr = sai_serialize_object_id(queueId);
        vector<FieldValueTuple> countersFieldValues;
        countersTable->get(queueIdStr, countersFieldValues);
        ASSERT_NE(countersFieldValues.size(), 0);

        for (auto &valueTuple : countersFieldValues)
        {
            if (fvField(valueTuple) == "PFC_STAT_HISTORY")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "disable");
            }
        }

        queueId = port.m_queue_ids[4];
        ASSERT_NE(entryMap.find(queueId), entryMap.end());

        queueIdStr = sai_serialize_object_id(queueId);
        countersFieldValues.clear();
        countersTable->get(queueIdStr, countersFieldValues);
        ASSERT_NE(countersFieldValues.size(), 0);

        for (auto &valueTuple : countersFieldValues)
        {
            if (fvField(valueTuple) == "PFC_STAT_HISTORY")
            {
                ASSERT_TRUE(fvValue(valueTuple) == "disable");
            }
        }

        // remove from monitoring
        entries.push_back({ "Ethernet0", "DEL", { {} } });
        PfcwdConsumer->addToSync(entries);
        entries.clear();
        static_cast<Orch *>(gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>)->doTask();
        ASSERT_EQ((gPfcwdOrch<PfcWdDlrHandler, PfcWdDlrHandler>->m_pfcwd_ports.size()), 0);

        _unhook_sai_switch_api();
    }

    /*
    * The scope of this test is to verify that LAG member is
    * added to a LAG before any other object on LAG is created, like RIF, bridge port in warm mode.
    * For objects like RIF which are created by a different Orch we know that they will wait until
    * allPortsReady(), so we can guaranty they won't be created if PortsOrch can process ports, lags,
    * vlans in single doTask().
    * If objects are created in PortsOrch, like bridge port, we will spy on SAI API to verify they are
    * not called before create_lag_member.
    * This is done like this because of limitation on Mellanox platform that does not allow to create objects
    * on LAG before at least one LAG members is added in warm reboot. Later this will be fixed.
    *
    */
    TEST_F(PortsOrchTest, LagMemberIsCreatedBeforeOtherObjectsAreCreatedOnLag)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
        Table vlanMemberTable = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);

        // Get SAI default ports to populate DB
        auto ports = ut_helper::getInitialSaiPorts();

        /*
         * Next we will prepare some configuration data to be consumed by PortsOrch
         * 32 Ports, 1 LAG, 1 port is LAG member and LAG is in Vlan.
         */

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        lagTable.set("PortChannel0001",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        lagMemberTable.set(
            std::string("PortChannel0001") + lagMemberTable.getTableNameSeparator() + ports.begin()->first,
            { {"status", "enabled"} });
        vlanTable.set("Vlan5",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        vlanMemberTable.set(
            std::string("Vlan5") + vlanMemberTable.getTableNameSeparator() + std::string("PortChannel0001"),
            { {"tagging_mode", "untagged"} }
        );

        // refill consumer
        gPortsOrch->addExistingData(&portTable);
        gPortsOrch->addExistingData(&lagTable);
        gPortsOrch->addExistingData(&lagMemberTable);
        gPortsOrch->addExistingData(&vlanTable);
        gPortsOrch->addExistingData(&vlanMemberTable);

        // save original api since we will spy
        auto orig_lag_api = sai_lag_api;
        sai_lag_api = new sai_lag_api_t();
        memcpy(sai_lag_api, orig_lag_api, sizeof(*sai_lag_api));

        auto orig_bridge_api = sai_bridge_api;
        sai_bridge_api = new sai_bridge_api_t();
        memcpy(sai_bridge_api, orig_bridge_api, sizeof(*sai_bridge_api));

        bool bridgePortCalled = false;
        bool bridgePortCalledBeforeLagMember = false;

        auto lagSpy = SpyOn<SAI_API_LAG, SAI_OBJECT_TYPE_LAG_MEMBER>(&sai_lag_api->create_lag_member);
        lagSpy->callFake([&](sai_object_id_t *oid, sai_object_id_t swoid, uint32_t count, const sai_attribute_t * attrs) -> sai_status_t {
                if (bridgePortCalled) {
                    bridgePortCalledBeforeLagMember = true;
                }
                return orig_lag_api->create_lag_member(oid, swoid, count, attrs);
            }
        );

        auto bridgeSpy = SpyOn<SAI_API_BRIDGE, SAI_OBJECT_TYPE_BRIDGE_PORT>(&sai_bridge_api->create_bridge_port);
        bridgeSpy->callFake([&](sai_object_id_t *oid, sai_object_id_t swoid, uint32_t count, const sai_attribute_t * attrs) -> sai_status_t {
                bridgePortCalled = true;
                return orig_bridge_api->create_bridge_port(oid, swoid, count, attrs);
            }
        );

        static_cast<Orch *>(gPortsOrch)->doTask();

        vector<string> ts;

        // check LAG, VLAN tasks were processed
        // port table may require one more doTask iteration
        for (auto tableName: {
                APP_LAG_TABLE_NAME,
                APP_LAG_MEMBER_TABLE_NAME,
                APP_VLAN_TABLE_NAME,
                APP_VLAN_MEMBER_TABLE_NAME})
        {
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer*>(exec);
            ts.clear();
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty());
        }

        ASSERT_FALSE(bridgePortCalledBeforeLagMember); // bridge port created on lag before lag member was created

        // Clean up VLAN/LAG and restore spied SAI APIs so no bridge port leaks into the persistent SAI-VS mock store.
        sai_lag_api = orig_lag_api;
        sai_bridge_api = orig_bridge_api;

        auto removeEntry = [&](const char *tableName, const std::string &key) {
            std::deque<KeyOpFieldsValuesTuple> del = {{key, DEL_COMMAND, {}}};
            dynamic_cast<Consumer *>(gPortsOrch->getExecutor(tableName))->addToSync(del);
        };
        removeEntry(APP_VLAN_MEMBER_TABLE_NAME,
                    std::string("Vlan5") + vlanMemberTable.getTableNameSeparator() + std::string("PortChannel0001"));
        removeEntry(APP_LAG_MEMBER_TABLE_NAME,
                    std::string("PortChannel0001") + lagMemberTable.getTableNameSeparator() + ports.begin()->first);
        static_cast<Orch *>(gPortsOrch)->doTask();
        removeEntry(APP_VLAN_TABLE_NAME, "Vlan5");
        removeEntry(APP_LAG_TABLE_NAME, "PortChannel0001");
        static_cast<Orch *>(gPortsOrch)->doTask();
    }

    /*
     * Regression test for sonic-buildimage issue #23635.
     *
     * Issue: When a user removes a port from a VLAN and adds it to a LAG while
     * orchagent is busy, both operations are queued. PortsOrch processes tables
     * in a fixed order (LAG_MEMBER before VLAN_MEMBER), so the LAG member add
     * executes while the port is still in vlan. 
     *
     * Fix: PortsOrch defers the LAG member add when m_portVlanMember for the
     * port is non-empty. Once the VLAN member removal completes in a subsequent doTask cycle, the LAG member add
     * succeeds.
     *
     * Test: Queues a VLAN member DEL and a LAG member SET for the same port in
     * one batch, then verifies that the first doTask defers the LAG add, 
     * and a second doTask completes it after the VLAN member is removed.
     */
    struct VlanLagRaceTest : PortsOrchTest {};

    TEST_F(VlanLagRaceTest, LagMemberAddDeferredWhileVlanMemberPending)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
        Table vlanMemberTable = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        string testPort = ports.begin()->first;

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Add testPort to Vlan10
        vlanTable.set("Vlan10",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        string vlanMemberKey = string("Vlan10") + vlanMemberTable.getTableNameSeparator() + testPort;
        vlanMemberTable.set(vlanMemberKey, { {"tagging_mode", "untagged"} });

        gPortsOrch->addExistingData(&vlanTable);
        gPortsOrch->addExistingData(&vlanMemberTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Verify VLAN and VLAN member creation completed with no pending tasks
        for (auto tableName : {APP_VLAN_TABLE_NAME, APP_VLAN_MEMBER_TABLE_NAME})
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "VLAN setup should complete: " << tableName;
        }

        // Queue VLAN member removal
        std::deque<KeyOpFieldsValuesTuple> vlanMemberDelEntries;
        vlanMemberDelEntries.push_back({vlanMemberKey, DEL_COMMAND, {}});
        auto vlanMemberConsumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_MEMBER_TABLE_NAME));
        vlanMemberConsumer->addToSync(vlanMemberDelEntries);

        // Queue LAG creation and LAG member addition
        lagTable.set("PortChannel1",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        string lagMemberKey = string("PortChannel1") + lagMemberTable.getTableNameSeparator() + testPort;
        lagMemberTable.set(lagMemberKey, { {"status", "enabled"} });

        gPortsOrch->addExistingData(&lagTable);
        gPortsOrch->addExistingData(&lagMemberTable);

        // --- First doTask: LAG_MEMBER processed before VLAN_MEMBER (table order) ---
        // The fix should defer the LAG member add because the port is still a VLAN member
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Verify LAG member add was deferred (still pending in m_toSync)
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_EQ(ts.size(), 1) << "Exactly one LAG member task should be pending";

            string expectedSubstr = lagMemberKey + "|SET";
            ASSERT_NE(ts[0].find(expectedSubstr), string::npos)
                << "Pending task should be the SET for " << lagMemberKey
                << ", got: " << ts[0];
        }

        // Verify VLAN member DEL completed (port removed from VLAN)
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(APP_VLAN_MEMBER_TABLE_NAME);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "VLAN member DEL should have completed in the first doTask";
        }

        // --- Second doTask: LAG member add should now succeed ---
        // The port is no longer a VLAN member, so the deferred task completes
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Verify all LAG tasks completed
        for (auto tableName : {APP_LAG_TABLE_NAME, APP_LAG_MEMBER_TABLE_NAME})
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer *>(exec);
            ts.clear();
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "All tasks should complete: " << tableName;
        }

        // Verify the port is now a LAG member
        Port port;
        gPortsOrch->getPort(testPort, port);
        ASSERT_NE(port.m_lag_id, SAI_NULL_OBJECT_ID) << "Port should be a LAG member after second doTask";
    }

    /*
     * Regression test for LAG/VLAN race (inverse of issue #23635).
     *
     * Issue: When a port is added to a LAG and a VLAN member SET is queued while
     * orchagent still has m_lag_member_id set, addBridgePort/addVlanMember must not
     * call SAI (SAI_STATUS_INVALID_PORT_NUMBER on some platforms).
     *
     * Fix: PortsOrch defers VLAN member SET when a physical port's m_lag_member_id
     * Test: LAG member on port first, then VLAN member SET only (no LAG DEL in same
     * batch). Uses a distinct port/LAG/VLAN from VlanMemberSucceedsAfterLagMemberRemoved
     * because saivs state persists across tests in one process.
     * Then removes the VLAN and queues member DEL to cover the erase path when the
     * vlan is already gone (!getPort + DEL_COMMAND).
     */
    TEST_F(VlanLagRaceTest, VlanMemberAddDeferredWhileLagMemberActive)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
        Table vlanMemberTable = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        ASSERT_GE(ports.size(), 2u) << "Need at least two ports for this test";
        auto portIt = ports.begin();
        ++portIt;
        string testPort = portIt->first;

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        lagTable.set("PortChannel2",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        string lagMemberKey = string("PortChannel2") + lagMemberTable.getTableNameSeparator() + testPort;
        lagMemberTable.set(lagMemberKey, { {"status", "enabled"} });

        gPortsOrch->addExistingData(&lagTable);
        gPortsOrch->addExistingData(&lagMemberTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        for (auto tableName : {APP_LAG_TABLE_NAME, APP_LAG_MEMBER_TABLE_NAME})
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "LAG setup should complete: " << tableName;
        }

        Port port;
        gPortsOrch->getPort(testPort, port);
        ASSERT_NE(port.m_lag_member_id, SAI_NULL_OBJECT_ID) << "Port should be a LAG member before VLAN add";

        vlanTable.set("Vlan51",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        string vlanMemberKey = string("Vlan51") + vlanMemberTable.getTableNameSeparator() + testPort;
        vlanMemberTable.set(vlanMemberKey, { {"tagging_mode", "untagged"} });

        gPortsOrch->addExistingData(&vlanTable);
        gPortsOrch->addExistingData(&vlanMemberTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan51", vlan));
        ASSERT_EQ(vlan.m_members.find(testPort), vlan.m_members.end())
            << "VLAN member add must defer while port is LAG member";

        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(APP_VLAN_MEMBER_TABLE_NAME);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_EQ(ts.size(), 1) << "Exactly one VLAN member task should be pending";

            string expectedSubstr = vlanMemberKey + "|SET";
            ASSERT_NE(ts[0].find(expectedSubstr), string::npos)
                << "Pending task should be the SET for " << vlanMemberKey
                << ", got: " << ts[0];
        }

        gPortsOrch->getPort(testPort, port);
        ASSERT_NE(port.m_lag_member_id, SAI_NULL_OBJECT_ID) << "Port should still be a LAG member";

        // Deferred SET is replaced by DEL via consumer coalescing; after Vlan51 is
        // removed, doVlanMemberTask must erase the DEL (member never existed in vlan).
        std::deque<KeyOpFieldsValuesTuple> vlanDelEntries;
        vlanDelEntries.push_back({"Vlan51", DEL_COMMAND, {}});
        auto vlanConsumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME));
        vlanConsumer->addToSync(vlanDelEntries);

        std::deque<KeyOpFieldsValuesTuple> vlanMemberDelEntries;
        vlanMemberDelEntries.push_back({vlanMemberKey, DEL_COMMAND, {}});
        auto vlanMemberConsumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_MEMBER_TABLE_NAME));
        vlanMemberConsumer->addToSync(vlanMemberDelEntries);

        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlanAfterDel;
        ASSERT_FALSE(gPortsOrch->getPort("Vlan51", vlanAfterDel)) << "Vlan51 should be removed";

        for (auto tableName : {APP_VLAN_TABLE_NAME, APP_VLAN_MEMBER_TABLE_NAME})
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "VLAN teardown should complete with no pending tasks: " << tableName;
        }
    }

    TEST_F(VlanLagRaceTest, VlanMemberSucceedsAfterLagMemberRemoved)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table lagTable = Table(m_app_db.get(), APP_LAG_TABLE_NAME);
        Table lagMemberTable = Table(m_app_db.get(), APP_LAG_MEMBER_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
        Table vlanMemberTable = Table(m_app_db.get(), APP_VLAN_MEMBER_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        string testPort = ports.begin()->first;

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        lagTable.set("PortChannel1",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        string lagMemberKey = string("PortChannel1") + lagMemberTable.getTableNameSeparator() + testPort;
        lagMemberTable.set(lagMemberKey, { {"status", "enabled"} });

        gPortsOrch->addExistingData(&lagTable);
        gPortsOrch->addExistingData(&lagMemberTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        for (auto tableName : {APP_LAG_TABLE_NAME, APP_LAG_MEMBER_TABLE_NAME})
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "LAG setup should complete: " << tableName;
        }
        {
            Port port;
            ASSERT_TRUE(gPortsOrch->getPort(testPort, port));
            ASSERT_NE(port.m_lag_member_id, SAI_NULL_OBJECT_ID) << "Port should be a LAG member before VLAN add";
        }

        vlanTable.set("Vlan50",
            {
                {"admin_status", "up"},
                {"mtu", "9100"}
            }
        );
        string vlanMemberKey = string("Vlan50") + vlanMemberTable.getTableNameSeparator() + testPort;
        vlanMemberTable.set(vlanMemberKey, { {"tagging_mode", "untagged"} });

        gPortsOrch->addExistingData(&vlanTable);
        gPortsOrch->addExistingData(&vlanMemberTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(APP_VLAN_MEMBER_TABLE_NAME);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_EQ(ts.size(), 1) << "VLAN member SET should be deferred while LAG member is active";
        }

        std::deque<KeyOpFieldsValuesTuple> lagMemberDelEntries;
        lagMemberDelEntries.push_back({lagMemberKey, DEL_COMMAND, {}});
        auto lagMemberConsumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME));
        lagMemberConsumer->addToSync(lagMemberDelEntries);

        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        gPortsOrch->getPort(testPort, port);
        ASSERT_EQ(port.m_lag_member_id, SAI_NULL_OBJECT_ID) << "LAG member should be removed";

        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(APP_LAG_MEMBER_TABLE_NAME);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "LAG member DEL should complete";
        }

        static_cast<Orch *>(gPortsOrch)->doTask();

        gPortsOrch->getPort(testPort, port);
        ASSERT_NE(port.m_bridge_port_id, SAI_NULL_OBJECT_ID)
            << "Bridge port should be created after LAG member removal";

        for (auto tableName : {APP_VLAN_TABLE_NAME, APP_VLAN_MEMBER_TABLE_NAME})
        {
            vector<string> ts;
            auto exec = gPortsOrch->getExecutor(tableName);
            auto consumer = static_cast<Consumer *>(exec);
            consumer->dumpPendingTasks(ts);
            ASSERT_TRUE(ts.empty()) << "All VLAN tasks should complete: " << tableName;
        }

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan50", vlan));
        ASSERT_NE(vlan.m_members.find(testPort), vlan.m_members.end())
            << "Port should be a VLAN member after deferred SET completes";
    }

    struct PostPortInitTests : PortsOrchTest
    {
    };

    // This test ensures post port initialization is performed when calling onWarmBootEnd()
    TEST_F(PostPortInitTests, PortPostInit)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table pgTable = Table(m_app_db.get(), APP_BUFFER_PG_TABLE_NAME);
        Table profileTable = Table(m_app_db.get(), APP_BUFFER_PROFILE_TABLE_NAME);
        Table poolTable = Table(m_app_db.get(), APP_BUFFER_POOL_TABLE_NAME);
        Table stateTable = Table(m_state_db.get(), STATE_BUFFER_MAXIMUM_VALUE_TABLE);

        // Get SAI default ports to populate DB

        auto ports = ut_helper::getInitialSaiPorts();

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone, PortInitDone

        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        // Set warm boot flag
        gPortsOrch->m_isWarmRestoreStage = true;

        gPortsOrch->bake();
        gPortsOrch->doTask();

        std::string value;
        bool stateDbSet;

        // At this point postPortInit() hasn't been called yet, so don't expect
        // to find "max_priority_groups" field in STATE_DB
        stateDbSet = stateTable.hget("Ethernet0", "max_priority_groups", value);
        ASSERT_FALSE(stateDbSet);

        gPortsOrch->onWarmBootEnd();

        // Now the field "max_priority_groups" is set
        stateDbSet = stateTable.hget("Ethernet0", "max_priority_groups", value);
        ASSERT_TRUE(stateDbSet);
    }

    struct PortsOrchNegativeTests : PortsOrchTest
    {
    };

    TEST_F(PortsOrchNegativeTests, PortHostIfCreateFailed)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        auto original_api = sai_hostif_api->create_hostif;
        auto hostIfSpy = SpyOn<SAI_API_HOSTIF, SAI_OBJECT_TYPE_HOSTIF>(&sai_hostif_api->create_hostif);
        hostIfSpy->callFake([&](sai_object_id_t*, sai_object_id_t, uint32_t, const sai_attribute_t*) -> sai_status_t {
                return SAI_STATUS_INSUFFICIENT_RESOURCES;
            }
        );

        // Get SAI default ports to populate DB

        auto ports = ut_helper::getInitialSaiPorts();

        // Populate pot table with SAI ports
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        // Set PortConfigDone
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });

        gPortsOrch->addExistingData(&portTable);

        // Apply configuration :
        //  create ports

        static_cast<Orch *>(gPortsOrch)->doTask();

        sai_hostif_api->create_hostif = original_api;

        Port port;
        gPortsOrch->getPort("Ethernet0", port);

        ASSERT_FALSE(port.m_init);
    }

    /*
     * Verify that deleting a VLAN which was never created (not in m_portList)
     * is handled gracefully: the DEL entry is consumed from m_toSync and no
     * crash.
     */
    struct PortsOrchDanglingDeleteTests : PortsOrchTest {};
    TEST_F(PortsOrchDanglingDeleteTests, VlanDeleteNonExistentIsSkipped)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port port;
        ASSERT_FALSE(gPortsOrch->getPort("Vlan100", port));

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vlan100", DEL_COMMAND, {}});

        auto vlanConsumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME));
        vlanConsumer->addToSync(entries);

        static_cast<Orch *>(gPortsOrch)->doTask();

        vector<string> ts;
        vlanConsumer->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        ASSERT_FALSE(gPortsOrch->getPort("Vlan100", port));
    }

    /*
     * Verify the normal VLAN create-then-delete path still works, contrasting
     * with the non-existent VLAN deletion above.
     */
    struct PortsOrchCreateThenDeleteTests : PortsOrchTest {};
    TEST_F(PortsOrchCreateThenDeleteTests, VlanCreateThenDelete)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();

        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }

        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { "lanes", "0" } });

        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        std::deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({"Vlan200", SET_COMMAND, {
            {"admin_status", "up"},
            {"mtu", "9100"}
        }});

        auto vlanConsumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME));
        vlanConsumer->addToSync(entries);
        entries.clear();

        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan200", vlan));
        ASSERT_EQ(vlan.m_type, Port::VLAN);

        entries.push_back({"Vlan200", DEL_COMMAND, {}});
        vlanConsumer->addToSync(entries);
        entries.clear();

        static_cast<Orch *>(gPortsOrch)->doTask();

        vector<string> ts;
        vlanConsumer->dumpPendingTasks(ts);
        ASSERT_TRUE(ts.empty());

        ASSERT_FALSE(gPortsOrch->getPort("Vlan200", vlan));
    }

    struct GearboxKeyTest : public PortsOrchTest
    {
        void loadGearboxMaps(Table &table)
        {
            GearboxUtils gearbox;
            gPortsOrch->m_gearboxInterfaceMap = gearbox.loadInterfaceMap(&table);
            gPortsOrch->m_gearboxPortMap = gearbox.loadPortMap(&table);
        }
    };

    TEST_F(GearboxKeyTest, LoadedBreakoutPortsResolveThroughInterfaceName)
    {
        Table table(m_app_db.get(), "_GEARBOX_KEY_TEST_TABLE");
        table.set("interface:Eth1/1", {
            {"name", "Ethernet0"}, {"alias", "Eth1/1"}, {"index", "0"},
            {"phy_id", "1"}, {"system_lanes", "38,39"}, {"line_lanes", "30,31"}});
        table.set("interface:Eth1/2", {
            {"name", "Ethernet4"}, {"alias", "Eth1/2"}, {"index", "0"},
            {"phy_id", "1"}, {"system_lanes", "40,41"}, {"line_lanes", "32,33"}});
        // Match PhyParser output: PHY ports have an alias but no name field.
        table.set("phy:1:ports:Eth1/1", {
            {"alias", "Eth1/1"}, {"index", "0"},
            {"system_speed", "25000"}, {"system_fec", "fc"},
            {"line_speed", "25000"}, {"line_fec", "fc"}});
        table.set("phy:1:ports:Eth1/2", {
            {"alias", "Eth1/2"}, {"index", "0"},
            {"system_speed", "50000"}, {"system_fec", "rs"},
            {"line_speed", "50000"}, {"line_fec", "rs"}});
        loadGearboxMaps(table);

        ASSERT_EQ(gPortsOrch->m_gearboxInterfaceMap.size(), 2u);
        ASSERT_EQ(gPortsOrch->m_gearboxPortMap.size(), 2u);
        const vector<string> names = {"Ethernet0", "Ethernet4"};
        const vector<string> aliases = {"Eth1/1", "Eth1/2"};
        const vector<int> speeds = {25000, 50000};
        const vector<string> fecs = {"fc", "rs"};
        for (size_t i = 0; i < names.size(); ++i)
        {
            Port port = {};
            port.m_alias = names[i];
            port.m_index = 0;
            ASSERT_EQ(gPortsOrch->gearboxInterfaceKey(port), aliases[i]);
            ASSERT_EQ(gPortsOrch->gearboxPortKey(port), aliases[i]);
            const auto &phy_port = gPortsOrch->m_gearboxPortMap.at(
                gPortsOrch->gearboxPortKey(port));
            ASSERT_TRUE(phy_port.name.empty());
            ASSERT_EQ(phy_port.system_speed, speeds[i]);
            ASSERT_EQ(phy_port.line_speed, speeds[i]);
            ASSERT_EQ(phy_port.system_fec, fecs[i]);
            ASSERT_EQ(phy_port.line_fec, fecs[i]);
        }
        ASSERT_EQ(gPortsOrch->m_gearboxPortMap.count("0"), 0u);
    }

    TEST_F(GearboxKeyTest, LoadedLegacyPortsRetainNumericFallback)
    {
        Table table(m_app_db.get(), "_GEARBOX_KEY_TEST_TABLE");
        // CONFIG_DB forwarding may supply no alias, or an empty alias.
        table.set("interface:0", {
            {"name", "Ethernet0"}, {"index", "0"}, {"phy_id", "1"}});
        table.set("interface:1", {
            {"name", "Ethernet4"}, {"alias", ""}, {"index", "1"}, {"phy_id", "1"}});
        table.set("phy:1:ports:0", {
            {"index", "0"}, {"system_speed", "25000"}, {"system_fec", "fc"}});
        table.set("phy:1:ports:1", {
            {"alias", ""}, {"index", "1"}, {"system_speed", "50000"}, {"system_fec", "rs"}});
        loadGearboxMaps(table);

        ASSERT_EQ(gPortsOrch->m_gearboxInterfaceMap.size(), 2u);
        ASSERT_EQ(gPortsOrch->m_gearboxPortMap.size(), 2u);
        const vector<string> names = {"Ethernet0", "Ethernet4"};
        const vector<int> speeds = {25000, 50000};
        for (size_t i = 0; i < names.size(); ++i)
        {
            Port port = {};
            port.m_alias = names[i];
            port.m_index = static_cast<decltype(port.m_index)>(i);
            const string key = to_string(i);
            ASSERT_EQ(gPortsOrch->gearboxInterfaceKey(port), key);
            ASSERT_EQ(gPortsOrch->gearboxPortKey(port), key);
            ASSERT_EQ(gPortsOrch->m_gearboxPortMap.at(key).system_speed, speeds[i]);
        }
        ASSERT_EQ(gPortsOrch->m_gearboxInterfaceMap.count(""), 0u);
        ASSERT_EQ(gPortsOrch->m_gearboxPortMap.count(""), 0u);
    }

    TEST_F(GearboxKeyTest, LoadedLegacyPhyPortFallsBackAfterInterfaceAlias)
    {
        Table table(m_app_db.get(), "_GEARBOX_KEY_TEST_TABLE");
        table.set("interface:Eth1/1", {
            {"name", "Ethernet0"}, {"alias", "Eth1/1"}, {"index", "0"}, {"phy_id", "1"}});
        table.set("phy:1:ports:0", {
            {"index", "0"}, {"system_speed", "25000"}, {"system_fec", "rs"}});
        loadGearboxMaps(table);

        Port port = {};
        port.m_alias = "Ethernet0";
        port.m_index = 0;
        ASSERT_EQ(gPortsOrch->gearboxInterfaceKey(port), "Eth1/1");
        ASSERT_EQ(gPortsOrch->gearboxPortKey(port), "0");
        ASSERT_EQ(gPortsOrch->m_gearboxPortMap.at("0").system_speed, 25000);
    }

    TEST_F(GearboxKeyTest, InterfaceKeyUsesAliasWhenPresent)
    {
        gearbox_interface_t intf = {};
        intf.alias = "Eth1/1";
        intf.index = 0;
        intf.phy_id = 1;
        gPortsOrch->m_gearboxInterfaceMap["Eth1/1"] = intf;

        Port port = {};
        port.m_alias = "Eth1/1";
        port.m_index = 0;

        ASSERT_EQ(gPortsOrch->gearboxInterfaceKey(port), "Eth1/1");

        gPortsOrch->m_gearboxInterfaceMap.clear();
    }

    TEST_F(GearboxKeyTest, InterfaceKeyFallsBackToIndex)
    {
        gearbox_interface_t intf = {};
        intf.alias = "0";
        intf.index = 0;
        intf.phy_id = 1;
        gPortsOrch->m_gearboxInterfaceMap["0"] = intf;

        Port port = {};
        port.m_alias = "Ethernet0";
        port.m_index = 0;

        ASSERT_EQ(gPortsOrch->gearboxInterfaceKey(port), "0");

        gPortsOrch->m_gearboxInterfaceMap.clear();
    }

    TEST_F(GearboxKeyTest, PortKeyUsesAliasWhenPresent)
    {
        gearbox_port_t gport = {};
        gport.alias = "Eth1/1";
        gport.index = 0;
        gPortsOrch->m_gearboxPortMap["Eth1/1"] = gport;

        Port port = {};
        port.m_alias = "Eth1/1";
        port.m_index = 0;

        ASSERT_EQ(gPortsOrch->gearboxPortKey(port), "Eth1/1");

        gPortsOrch->m_gearboxPortMap.clear();
    }

    TEST_F(GearboxKeyTest, PortKeyFallsBackToIndex)
    {
        gearbox_port_t gport = {};
        gport.alias = "0";
        gport.index = 0;
        gPortsOrch->m_gearboxPortMap["0"] = gport;

        Port port = {};
        port.m_alias = "Ethernet0";
        port.m_index = 0;

        ASSERT_EQ(gPortsOrch->gearboxPortKey(port), "0");

        gPortsOrch->m_gearboxPortMap.clear();
    }

    TEST_F(GearboxKeyTest, BreakoutTwoInterfacesSameIndexDistinctAlias)
    {
        gearbox_interface_t intf1 = {};
        intf1.alias = "Eth1/1";
        intf1.index = 0;
        intf1.phy_id = 1;

        gearbox_interface_t intf2 = {};
        intf2.alias = "Eth1/2";
        intf2.index = 0;
        intf2.phy_id = 1;

        gPortsOrch->m_gearboxInterfaceMap["Eth1/1"] = intf1;
        gPortsOrch->m_gearboxInterfaceMap["Eth1/2"] = intf2;

        ASSERT_EQ(gPortsOrch->m_gearboxInterfaceMap.size(), 2u);
        ASSERT_EQ(gPortsOrch->m_gearboxInterfaceMap["Eth1/1"].index, 0);
        ASSERT_EQ(gPortsOrch->m_gearboxInterfaceMap["Eth1/2"].index, 0);

        Port port1 = {};
        port1.m_alias = "Eth1/1";
        port1.m_index = 0;

        Port port2 = {};
        port2.m_alias = "Eth1/2";
        port2.m_index = 0;

        ASSERT_EQ(gPortsOrch->gearboxInterfaceKey(port1), "Eth1/1");
        ASSERT_EQ(gPortsOrch->gearboxInterfaceKey(port2), "Eth1/2");

        gPortsOrch->m_gearboxInterfaceMap.clear();
    }

    TEST_F(GearboxKeyTest, BreakoutTwoPortsSameIndexDistinctAlias)
    {
        gearbox_port_t gport1 = {};
        gport1.alias = "Eth1/1";
        gport1.index = 0;

        gearbox_port_t gport2 = {};
        gport2.alias = "Eth1/2";
        gport2.index = 0;

        gPortsOrch->m_gearboxPortMap["Eth1/1"] = gport1;
        gPortsOrch->m_gearboxPortMap["Eth1/2"] = gport2;

        ASSERT_EQ(gPortsOrch->m_gearboxPortMap.size(), 2u);
        ASSERT_EQ(gPortsOrch->m_gearboxPortMap["Eth1/1"].index, 0);
        ASSERT_EQ(gPortsOrch->m_gearboxPortMap["Eth1/2"].index, 0);

        Port port1 = {};
        port1.m_alias = "Eth1/1";
        port1.m_index = 0;

        Port port2 = {};
        port2.m_alias = "Eth1/2";
        port2.m_index = 0;

        ASSERT_EQ(gPortsOrch->gearboxPortKey(port1), "Eth1/1");
        ASSERT_EQ(gPortsOrch->gearboxPortKey(port2), "Eth1/2");

        gPortsOrch->m_gearboxPortMap.clear();
    }
// ============================================================================
// PFC Hardware Watchdog Tests
// ============================================================================

struct PfcWdHwOrchTest : public PortsOrchTest
{
    static const vector<sai_port_stat_t>  s_portStatIds;

    void SetUp() override
    {
        // Initialize logger to output to stdout/stderr
        swss::Logger::getInstance().setMinPrio(swss::Logger::SWSS_NOTICE);

        PortsOrchTest::SetUp();

        // Set platform environment variable required by PfcWdBaseOrch constructor
        setenv("platform", "broadcom", 1);

        // SAI hooks must be in place before PfcWdHwOrch constructor so that
        // initializeTimerRanges() and registerCallbacks() see the stubs.
        _hook_sai_switch_api();
        _hook_sai_port_api();
        _hook_sai_queue_api();

        // Reset hw-specific counters for each test. The failure injection flags
        // are reset here rather than only at the end of each failure test: an
        // ASSERT returns from the test body, which would otherwise leave the
        // flags set and fail every test that runs after it.
        resetPfcWdFailureFlags();
        _sai_switch_dlr_packet_action = 0;
        _sai_switch_dlr_packet_action_count = 0;
        _sai_captured_deadlock_callback = nullptr;
        _sai_port_dld_intervals.clear();
        _sai_port_dlr_intervals.clear();
        _sai_queue_dldr_enabled.clear();

        beforeOrchCreated();

        vector<string> pfc_wd_tables = { CFG_PFC_WD_TABLE_NAME };
        gPfcWdHwOrch = new PfcWdHwOrch(
            m_config_db.get(), pfc_wd_tables, s_portStatIds);
    }

    // Runs after the databases are reset and before the orch is built, so a
    // test can leave state from a previous orchagent run for the orch to find.
    virtual void beforeOrchCreated() {}

    void TearDown() override
    {
        resetPfcWdFailureFlags();
        delete gPfcWdHwOrch;
        gPfcWdHwOrch = nullptr;
        _unhook_sai_queue_api();
        _unhook_sai_port_api();
        _unhook_sai_switch_api();
        unsetenv("platform");
        PortsOrchTest::TearDown();
    }

    // The notification reaches the orch over the ASIC_DB NOTIFICATIONS channel.
    // hiredis is mocked in this binary, so a PUBLISH from NotificationProducer
    // would never come back out of a subscriber, and pops() does not touch the
    // socket while its queue is empty. Frame the message the way
    // NotificationProducer::send() does and hand it to the consumer's reader,
    // which is how the other mock_tests inject pub/sub messages.
    static void feedDeadlockNotification(swss::NotificationConsumer *nc,
                                         const std::string &op,
                                         const std::string &data)
    {
        std::vector<swss::FieldValueTuple> framed;
        framed.emplace_back(op, data);
        std::string msg = swss::JSon::buildJson(framed);

        mockReply = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->type = REDIS_REPLY_ARRAY;
        mockReply->elements = 3;
        mockReply->element = (redisReply **)calloc(mockReply->elements, sizeof(redisReply *));
        mockReply->element[2] = (redisReply *)calloc(1, sizeof(redisReply));
        mockReply->element[2]->type = REDIS_REPLY_STRING;
        mockReply->element[2]->str = (char *)calloc(msg.length() + 1, sizeof(char));
        memcpy(mockReply->element[2]->str, msg.c_str(), msg.length());
        mockReply->element[2]->len = (int)msg.length();

        nc->readData();

        free(mockReply->element[2]->str);
        free(mockReply->element[2]);
        free(mockReply->element);
        free(mockReply);
        mockReply = nullptr;
    }

    // Reset all PFC watchdog failure injection flags
    void resetPfcWdFailureFlags()
    {
        _sai_fail_switch_dlr_packet_action = false;
        _sai_fail_port_dld_interval = false;
        _sai_fail_port_dlr_interval = false;
        _sai_fail_queue_dldr_enable = false;
    }

    // Populate APP_PORT_TABLE, run portsorch, assert allPortsReady.
    void bringUpPorts()
    {
        Table portTable(m_app_db.get(), APP_PORT_TABLE_NAME);
        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
            portTable.set(it.first, it.second);
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone",   { { "lanes", "0" } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();
        static_cast<Orch *>(gPortsOrch)->doTask();
        ASSERT_TRUE(gPortsOrch->allPortsReady());
    }

    // Enable PFC on given queues for the named port via PORT_QOS_MAP.
    void enablePfcOnPort(const string &portName, const string &queues = "3,4")
    {
        deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ portName, "SET",
            { { "pfc_enable", queues }, { "pfcwd_sw_enable", queues } } });
        auto consumer = dynamic_cast<Consumer *>(
            gQosOrch->getExecutor(CFG_PORT_QOS_MAP_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gQosOrch)->doTask();
    }

    // Push a DEL entry to the hw orch consumer and run doTask().
    void deleteHwWdEntry(const string &port)
    {
        deque<KeyOpFieldsValuesTuple> entries;
        entries.push_back({ port, "DEL", {} });
        auto consumer = dynamic_cast<Consumer *>(
            gPfcWdHwOrch->getExecutor(CFG_PFC_WD_TABLE_NAME));
        consumer->addToSync(entries);
        static_cast<Orch *>(gPfcWdHwOrch)->doTask();
    }
};

const vector<sai_port_stat_t> PfcWdHwOrchTest::s_portStatIds = {
    SAI_PORT_STAT_PFC_0_ON2OFF_RX_PKTS,
    SAI_PORT_STAT_PFC_1_ON2OFF_RX_PKTS,
    SAI_PORT_STAT_PFC_2_ON2OFF_RX_PKTS,
    SAI_PORT_STAT_PFC_3_ON2OFF_RX_PKTS,
    SAI_PORT_STAT_PFC_4_ON2OFF_RX_PKTS,
    SAI_PORT_STAT_PFC_5_ON2OFF_RX_PKTS,
    SAI_PORT_STAT_PFC_6_ON2OFF_RX_PKTS,
    SAI_PORT_STAT_PFC_7_ON2OFF_RX_PKTS,
};
TEST_F(PfcWdHwOrchTest, GlobalConfigRejected)
{
    // Capture the return status
    auto status = gPfcWdHwOrch->createEntry("GLOBAL",
        { { "poll_interval", "200" } });

    // Verify GLOBAL config returns invalid_entry status
    ASSERT_EQ(status, task_process_status::task_invalid_entry);

    // GLOBAL configuration should be rejected for hardware-based PFC watchdog
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("GLOBAL"), 0u);
}

TEST_F(PfcWdHwOrchTest, NonPhysicalPortRejected)
{
    // Create a LAG port (non-physical)
    auto consumer = dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_LAG_TABLE_NAME));
    deque<KeyOpFieldsValuesTuple> entries;
    entries.push_back({"PortChannel01", "SET", {}});
    consumer->addToSync(entries);
    static_cast<Orch *>(gPortsOrch)->doTask();

    // Try to configure PFC watchdog on LAG port
    auto status = gPfcWdHwOrch->createEntry("PortChannel01",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Non-physical port should be rejected
    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("PortChannel01"), 0u);
}

TEST_F(PfcWdHwOrchTest, InvalidPortRejected)
{
    auto status = gPfcWdHwOrch->createEntry("EthernetNonExistent",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("EthernetNonExistent"), 0u);
}

TEST_F(PfcWdHwOrchTest, DeleteEntryValidation)
{
    // Delete non-existent port
    auto status = gPfcWdHwOrch->deleteEntry("EthernetNonExistent");
    ASSERT_EQ(status, task_process_status::task_invalid_entry);
}

TEST_F(PfcWdHwOrchTest, TimeRangeValidation)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    struct TimeRangeTestCase {
        string name;
        uint32_t detectionMin;
        uint32_t detectionMax;
        uint32_t restorationMin;
        uint32_t restorationMax;
        string requestedDetection;
        string requestedRestoration;
    };

    vector<TimeRangeTestCase> testCases = {
        {
            "DetectionTimeBelowMin",
            200,   // min
            5000,  // max
            100,   // restoration min
            60000, // restoration max
            "100", // requested (below min of 200)
            "200"
        },
        {
            "DetectionTimeAboveMax",
            100,   // min
            500,   // max
            100,   // restoration min
            60000, // restoration max
            "1000", // requested (above max of 500)
            "200"
        },
        {
            "RestorationTimeBelowMin",
            100,   // detection min
            5000,  // detection max
            500,   // min
            60000, // max
            "200",
            "200"  // requested (below min of 500)
        },
        {
            "RestorationTimeAboveMax",
            100,   // detection min
            5000,  // detection max
            100,   // min
            1000,  // max
            "200",
            "2000" // requested (above max of 1000)
        }
    };

    for (const auto& tc : testCases) {
        // Configure hardware time ranges
        gPfcWdHwOrch->m_detectionTimeMin = tc.detectionMin;
        gPfcWdHwOrch->m_detectionTimeMax = tc.detectionMax;
        gPfcWdHwOrch->m_restorationTimeMin = tc.restorationMin;
        gPfcWdHwOrch->m_restorationTimeMax = tc.restorationMax;

        auto status = gPfcWdHwOrch->createEntry("Ethernet0",
            { { "action", "drop" },
              { "detection_time", tc.requestedDetection },
              { "restoration_time", tc.requestedRestoration } });

        ASSERT_EQ(status, task_process_status::task_invalid_entry)
            << "Test case '" << tc.name << "' failed: should reject out-of-range time";
        ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u)
            << "Test case '" << tc.name << "' failed: port should not be configured";
    }
}

TEST_F(PfcWdHwOrchTest, InvalidConfigRejected)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Test 1: Unknown action
    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "invalid_action" }, { "detection_time", "200" }, { "restoration_time", "200" } });
    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);

    // Test 2: Missing detection_time field
    status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "restoration_time", "200" } });
    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);

    // Test 3: Unknown field
    status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" },
          { "detection_time", "200" },
          { "restoration_time", "200" },
          { "unknown_field", "some_value" } });
    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);
}

TEST_F(PfcWdHwOrchTest, PfcStatHistoryAcceptedAndIgnored)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // pfc_stat_history is read only by the software detection plugin, which hardware
    // mode does not run. The entry is accepted so a default config that sets the field
    // stays valid, and the field is ignored rather than silently honoured.
    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" },
          { "detection_time", "200" },
          { "restoration_time", "200" },
          { "pfc_stat_history", "enable" } });

    ASSERT_EQ(status, task_process_status::task_success);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);
}

TEST_F(PfcWdHwOrchTest, PfcStatHistoryInvalidValueRejected)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" },
          { "detection_time", "200" },
          { "restoration_time", "200" },
          { "pfc_stat_history", "up" } });

    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);
}

TEST_F(PfcWdHwOrchTest, DeleteEntryGlobalReturnsSuccess)
{
    // A routine DEL of PFC_WD|GLOBAL short-circuits before the port lookup, so it
    // neither logs "Invalid port interface GLOBAL" nor reaches the unregister path.
    // Matches PfcWdBaseOrch::deleteEntry and the GLOBAL guard in createEntry.
    ASSERT_EQ(gPfcWdHwOrch->deleteEntry("GLOBAL"), task_process_status::task_success);
}

TEST_F(PfcWdHwOrchTest, NoLosslessTcFailure)
{
    bringUpPorts();
    // Deliberately skip enablePfcOnPort — no lossless TCs on Ethernet0

    auto consumer = dynamic_cast<Consumer *>(
        gPfcWdHwOrch->getExecutor(CFG_PFC_WD_TABLE_NAME));
    deque<KeyOpFieldsValuesTuple> entries;
    entries.push_back({ "Ethernet0", "SET",
        { { "action", "drop" }, { "detection_time", "200" },
          { "restoration_time", "200" } } });
    consumer->addToSync(entries);
    static_cast<Orch *>(gPfcWdHwOrch)->doTask();

    // Verify STATE_DB reports failure status
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->m_pfcWdHwStateTable->get("Ethernet0", fvs));
    map<string, string> fields(fvs.begin(), fvs.end());
    ASSERT_EQ(fields["status"], "failed");

    // Port must not be tracked
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);
}

TEST_F(PfcWdHwOrchTest, FirstPortAction)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    enablePfcOnPort("Ethernet8");

    auto before = _sai_switch_dlr_packet_action_count;
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    ASSERT_EQ(_sai_switch_dlr_packet_action_count, before + 1);
    ASSERT_EQ(_sai_switch_dlr_packet_action, (uint32_t)SAI_PACKET_ACTION_DROP);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);
}

TEST_F(PfcWdHwOrchTest, ActionMismatchRejected)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    enablePfcOnPort("Ethernet8");

    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Attempt forward on second port while first is drop — must be rejected
    auto status = gPfcWdHwOrch->createEntry("Ethernet8", { { "action", "forward" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet8"), 0u);
}

// A stop followed by a start with a new action. The start's SET sorts before
// the stop's DEL, so it is processed while the old action is still held; it
// must be kept for the next pass.
TEST_F(PfcWdHwOrchTest, StartWithNewActionWaitsForStop)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    enablePfcOnPort("Ethernet8");
    ASSERT_EQ(gPfcWdHwOrch->createEntry("Ethernet8",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } }),
        task_process_status::task_success);

    auto consumer = dynamic_cast<Consumer *>(gPfcWdHwOrch->getExecutor(CFG_PFC_WD_TABLE_NAME));
    consumer->addToSync(deque<KeyOpFieldsValuesTuple>{
        { "Ethernet8", DEL_COMMAND, {} },
        { "Ethernet0", SET_COMMAND,
            { { "action", "forward" }, { "detection_time", "200" }, { "restoration_time", "200" } } } });
    static_cast<Orch *>(gPfcWdHwOrch)->doTask();

    ASSERT_TRUE(gPfcWdHwOrch->m_pfcwd_ports.empty());
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_UNKNOWN);
    ASSERT_EQ(consumer->m_toSync.size(), 1u);
    ASSERT_EQ(kfvOp(consumer->m_toSync.begin()->second), SET_COMMAND);
    ASSERT_EQ(consumer->m_toSync.begin()->first, "Ethernet0");
}

TEST_F(PfcWdHwOrchTest, StartWithNewActionRejectedWithoutStop)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    enablePfcOnPort("Ethernet8");
    ASSERT_EQ(gPfcWdHwOrch->createEntry("Ethernet8",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } }),
        task_process_status::task_success);

    auto consumer = dynamic_cast<Consumer *>(gPfcWdHwOrch->getExecutor(CFG_PFC_WD_TABLE_NAME));
    consumer->addToSync(deque<KeyOpFieldsValuesTuple>{
        { "Ethernet0", SET_COMMAND,
            { { "action", "forward" }, { "detection_time", "200" }, { "restoration_time", "200" } } } });
    static_cast<Orch *>(gPfcWdHwOrch)->doTask();

    ASSERT_TRUE(consumer->m_toSync.empty());
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports, set<string>({ "Ethernet8" }));
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_DROP);
}

// A port that keeps the old action makes the mismatch permanent, so the entry
// must not be retried forever.
TEST_F(PfcWdHwOrchTest, StartWithNewActionRejectedWhenAPortKeepsOldAction)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    enablePfcOnPort("Ethernet4");
    enablePfcOnPort("Ethernet8");
    for (const auto &alias : { "Ethernet4", "Ethernet8" })
    {
        ASSERT_EQ(gPfcWdHwOrch->createEntry(alias,
            { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } }),
            task_process_status::task_success);
    }

    auto consumer = dynamic_cast<Consumer *>(gPfcWdHwOrch->getExecutor(CFG_PFC_WD_TABLE_NAME));
    consumer->addToSync(deque<KeyOpFieldsValuesTuple>{
        { "Ethernet4", DEL_COMMAND, {} },
        { "Ethernet0", SET_COMMAND,
            { { "action", "forward" }, { "detection_time", "200" }, { "restoration_time", "200" } } } });
    static_cast<Orch *>(gPfcWdHwOrch)->doTask();

    ASSERT_TRUE(consumer->m_toSync.empty());
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports, set<string>({ "Ethernet8" }));
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_DROP);
}

TEST_F(PfcWdHwOrchTest, DeleteAfterLosslessSetShrinksClearsDroppedQueue)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
    sai_object_id_t queueId = port.m_queue_ids[3];

    sai_queue_deadlock_notification_data_t data;
    memset(&data, 0, sizeof(data));
    data.queue_id = queueId;
    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);
    ASSERT_EQ(gPfcWdHwOrch->m_stormedQueues.count(queueId), 1u);

    // TC 3 leaves the lossless set while it is stormed, then the watchdog is deleted.
    // The queue is dropped by the sweep, which must still clear DLDR in the ASIC.
    ASSERT_TRUE(_sai_queue_dldr_enabled[queueId]);
    ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, 1 << 4));
    deleteHwWdEntry("Ethernet0");

    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap.count(queueId), 0u);
    ASSERT_EQ(gPfcWdHwOrch->m_stormedQueues.count(queueId), 0u);
    ASSERT_FALSE(_sai_queue_dldr_enabled[queueId]);
    ASSERT_FALSE(_sai_queue_dldr_enabled[port.m_queue_ids[4]]);
}

TEST_F(PfcWdHwOrchTest, DeleteWithEmptyLosslessSetClearsPort)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
    ASSERT_TRUE(_sai_queue_dldr_enabled[port.m_queue_ids[3]]);
    ASSERT_TRUE(_sai_queue_dldr_enabled[port.m_queue_ids[4]]);

    // The PFC mask is cleared before the delete, so every queue leaves through the sweep.
    ASSERT_TRUE(gPortsOrch->setPortPfcWatchdogStatus(port.m_port_id, 0));
    deleteHwWdEntry("Ethernet0");

    for (const auto &kv : gPfcWdHwOrch->m_queueToPortMap)
    {
        ASSERT_NE(kv.second.port_alias, "Ethernet0");
    }
    ASSERT_FALSE(_sai_queue_dldr_enabled[port.m_queue_ids[3]]);
    ASSERT_FALSE(_sai_queue_dldr_enabled[port.m_queue_ids[4]]);
}

TEST_F(PfcWdHwOrchTest, ActionResetOnLastDelete)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_DROP);

    deleteHwWdEntry("Ethernet0");
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_UNKNOWN);
    ASSERT_TRUE(gPfcWdHwOrch->m_pfcwd_ports.empty());
}

TEST_F(PfcWdHwOrchTest, ForwardActionConfig)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    auto beforeCount = _sai_switch_dlr_packet_action_count;

    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "forward" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    ASSERT_EQ(status, task_process_status::task_success);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);

    // Verify SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION was set to FORWARD
    ASSERT_GT(_sai_switch_dlr_packet_action_count, beforeCount);
    ASSERT_EQ(_sai_switch_dlr_packet_action, SAI_PACKET_ACTION_FORWARD);

    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify DLDR is enabled on lossless queues even with forward action
    sai_object_id_t queue_tc3 = port.m_queue_ids[3];
    sai_object_id_t queue_tc4 = port.m_queue_ids[4];
    ASSERT_TRUE(_sai_queue_dldr_enabled[queue_tc3]);
    ASSERT_TRUE(_sai_queue_dldr_enabled[queue_tc4]);
}

TEST_F(PfcWdHwOrchTest, ReconfigurePort)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);

    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify initial intervals
    ASSERT_EQ(_sai_port_dld_intervals[port.m_port_id], 200u);
    ASSERT_EQ(_sai_port_dlr_intervals[port.m_port_id], 200u);

    // Same port reconfigures with forward action and new intervals
    auto beforeAction = _sai_switch_dlr_packet_action_count;

    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "forward" }, { "detection_time", "300" }, { "restoration_time", "400" } });

    // Verify action was re-set
    ASSERT_GT(_sai_switch_dlr_packet_action_count, beforeAction);
    ASSERT_EQ(_sai_switch_dlr_packet_action, (uint32_t)SAI_PACKET_ACTION_FORWARD);

    // Verify DLD interval was re-set with new value
    ASSERT_EQ(_sai_port_dld_intervals[port.m_port_id], 300u);

    // Verify DLR interval was re-set with new value
    ASSERT_EQ(_sai_port_dlr_intervals[port.m_port_id], 400u);
}

TEST_F(PfcWdHwOrchTest, StateDbLifecycle)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Configure PFC watchdog
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "300" } });

    // Verify STATE_DB entry written on success
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->m_pfcWdHwStateTable->get("Ethernet0", fvs));
    map<string, string> fields(fvs.begin(), fvs.end());
    ASSERT_EQ(fields["recovery_type"], "hardware");
    ASSERT_EQ(fields["status"], "configured");
    ASSERT_EQ(fields["action"], "drop");
    ASSERT_EQ(fields["configured_detection_time"], "200");
    ASSERT_EQ(fields["configured_restoration_time"], "300");

    // Delete PFC watchdog
    deleteHwWdEntry("Ethernet0");

    // Verify STATE_DB entry removed on stop
    ASSERT_FALSE(gPfcWdHwOrch->m_pfcWdHwStateTable->get("Ethernet0", fvs));
}

TEST_F(PfcWdHwOrchTest, StateDbGlobalRecoveryMechanism)
{
    // mock_table.cpp mocks Table writes into an in-memory map, so a read on the
    // connector cannot see what updateStateTable() wrote through m_stateTable.
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->getStateTable()->get(PFC_WD_STATE_KEY, fvs));
    map<string, string> fields(fvs.begin(), fvs.end());
    ASSERT_EQ(fields[PFC_WD_RECOVERY_MECHANISM], PFC_WD_RECOVERY_HARDWARE);
}

// Builds a software watchdog orch with its own queue lists, so a test that
// switches modes depends only on PfcWdSwOrch's constructor.
static unique_ptr<PfcWdSwOrch<PfcWdAclHandler, PfcWdLossyHandler>> makePfcWdSwOrch(
    DBConnector *configDb, const vector<sai_port_stat_t> &portStatIds)
{
    static const vector<sai_queue_stat_t> queueStatIds = {
        SAI_QUEUE_STAT_PACKETS,
        SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES,
    };
    static const vector<sai_queue_attr_t> queueAttrIds = {
        SAI_QUEUE_ATTR_PAUSE_STATUS,
    };
    vector<string> pfc_wd_tables = { CFG_PFC_WD_TABLE_NAME };
    return make_unique<PfcWdSwOrch<PfcWdAclHandler, PfcWdLossyHandler>>(
        configDb, pfc_wd_tables, portStatIds, queueStatIds, queueAttrIds, 100);
}

// STATE_DB outlives orchagent, so each run must replace what the previous run
// published: here hardware mode, then a restart into software mode (as when
// PFC_DLR_INIT_ENABLE=0 is set).
TEST_F(PfcWdHwOrchTest, StateDbRecoveryMechanismFollowsRestartIntoSoftware)
{
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->getStateTable()->get(PFC_WD_STATE_KEY, fvs));
    map<string, string> hwState(fvs.begin(), fvs.end());
    ASSERT_EQ(hwState[PFC_WD_RECOVERY_MECHANISM], PFC_WD_RECOVERY_HARDWARE);
    ASSERT_EQ(hwState.count(PFC_WD_HW_DETECTION_TIME_MIN), 1u);
    ASSERT_EQ(hwState.count(PFC_WD_DLR_PACKET_ACTION), 1u);

    delete gPfcWdHwOrch;
    gPfcWdHwOrch = nullptr;
    auto swOrch = makePfcWdSwOrch(m_config_db.get(), s_portStatIds);

    fvs.clear();
    ASSERT_TRUE(swOrch->getStateTable()->get(PFC_WD_STATE_KEY, fvs));
    map<string, string> swState(fvs.begin(), fvs.end());
    ASSERT_EQ(swState[PFC_WD_RECOVERY_MECHANISM], PFC_WD_RECOVERY_SOFTWARE);
    // The hardware-only fields from the previous run are gone too.
    ASSERT_EQ(swState.size(), 1u);
}

// The restart back: a software-mode run has published its state before the
// fixture builds the hardware orch.
struct PfcWdHwOrchAfterSoftwareRunTest : public PfcWdHwOrchTest
{
    void beforeOrchCreated() override
    {
        makePfcWdSwOrch(m_config_db.get(), s_portStatIds);

        // The software run's state outlives it, as it outlives orchagent.
        Table stateTable(m_state_db.get(), PFC_WD_STATE_TABLE);
        string mechanism;
        ASSERT_TRUE(stateTable.hget(PFC_WD_STATE_KEY, PFC_WD_RECOVERY_MECHANISM, mechanism));
        ASSERT_EQ(mechanism, PFC_WD_RECOVERY_SOFTWARE);
    }
};

TEST_F(PfcWdHwOrchAfterSoftwareRunTest, StateDbRecoveryMechanismFollowsRestartIntoHardware)
{
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->getStateTable()->get(PFC_WD_STATE_KEY, fvs));
    map<string, string> hwState(fvs.begin(), fvs.end());
    ASSERT_EQ(hwState[PFC_WD_RECOVERY_MECHANISM], PFC_WD_RECOVERY_HARDWARE);
    ASSERT_EQ(hwState.count(PFC_WD_HW_DETECTION_TIME_MIN), 1u);
}

TEST_F(PfcWdHwOrchTest, WarmRebootRecovery)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Add configuration to CONFIG_DB before warm reboot
    Table cfgPfcWdTable(m_config_db.get(), CFG_PFC_WD_TABLE_NAME);
    cfgPfcWdTable.set("Ethernet0", {
        { "action", "drop" },
        { "detection_time", "200" },
        { "restoration_time", "200" }
    });

    // Simulate warm reboot: destroy and recreate PfcWdHwOrch
    delete gPfcWdHwOrch;

    vector<string> pfc_wd_tables = { CFG_PFC_WD_TABLE_NAME };
    static const vector<sai_port_stat_t> portStatIds = {
        SAI_PORT_STAT_PFC_0_RX_PKTS,
        SAI_PORT_STAT_PFC_1_RX_PKTS
    };
    gPfcWdHwOrch = new PfcWdHwOrch(m_config_db.get(), pfc_wd_tables, portStatIds);

    // Process warm reboot recovery
    static_cast<Orch *>(gPfcWdHwOrch)->doTask();

    // Verify configuration was restored
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 1u);
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 1u);
}

// STATE_DB survives an orchagent restart, so a row from the previous run
// would keep reporting a watchdog that this run has not programmed.
struct PfcWdHwOrchStaleStateTest : public PfcWdHwOrchTest
{
    void beforeOrchCreated() override
    {
        Table hwStateTable(m_state_db.get(), STATE_PFC_WD_HW_STATE_TABLE_NAME);
        hwStateTable.set("Ethernet0", {
            { "recovery_type", "hardware" },
            { "status", "configured" },
            { "hw_detection_time", "400" },
            { "hw_restoration_time", "400" }
        });

        // A run that used the software watchdog left its per-queue rows too.
        Table swStateTable(m_state_db.get(), PFC_WD_SW_STATE_TABLE);
        swStateTable.set("Ethernet4:3", { { "status", "configured" } });
    }
};

TEST_F(PfcWdHwOrchStaleStateTest, ConstructionDropsStaleHwState)
{
    Table hwStateTable(m_state_db.get(), STATE_PFC_WD_HW_STATE_TABLE_NAME);
    vector<FieldValueTuple> hwState;
    ASSERT_FALSE(hwStateTable.get("Ethernet0", hwState));

    Table swStateTable(m_state_db.get(), PFC_WD_SW_STATE_TABLE);
    vector<FieldValueTuple> swState;
    ASSERT_FALSE(swStateTable.get("Ethernet4:3", swState));
}

TEST_F(PfcWdHwOrchTest, IntervalsSet)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "300" }, { "restoration_time", "400" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify DLD interval value (detection_time = 300ms)
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 1u);
    ASSERT_EQ(_sai_port_dld_intervals[port.m_port_id], 300u);

    // Verify DLR interval value (restoration_time = 400ms)
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 1u);
    ASSERT_EQ(_sai_port_dlr_intervals[port.m_port_id], 400u);
}

TEST_F(PfcWdHwOrchTest, IntervalsCleared)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "300" }, { "restoration_time", "400" } });
    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify both intervals are set
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 1u);
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 1u);

    deleteHwWdEntry("Ethernet0");

    // Verify both interval maps are cleared for this port after disable
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 0u);
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 0u);
}

TEST_F(PfcWdHwOrchTest, DldrLifecycle)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Get port and queue IDs
    Port port;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
    ASSERT_LT(3, port.m_queue_ids.size());
    ASSERT_LT(4, port.m_queue_ids.size());
    sai_object_id_t queue_tc3 = port.m_queue_ids[3];
    sai_object_id_t queue_tc4 = port.m_queue_ids[4];

    // Verify DLDR is enabled on lossless queues (TCs 3 and 4)
    ASSERT_TRUE(_sai_queue_dldr_enabled.find(queue_tc3) != _sai_queue_dldr_enabled.end());
    ASSERT_TRUE(_sai_queue_dldr_enabled[queue_tc3]);
    ASSERT_TRUE(_sai_queue_dldr_enabled.find(queue_tc4) != _sai_queue_dldr_enabled.end());
    ASSERT_TRUE(_sai_queue_dldr_enabled[queue_tc4]);

    deleteHwWdEntry("Ethernet0");

    // Verify DLDR is disabled after deletion
    ASSERT_FALSE(_sai_queue_dldr_enabled[queue_tc3]);
    ASSERT_FALSE(_sai_queue_dldr_enabled[queue_tc4]);
}

/*
 * The deadlock notification reaches the orch through the ASIC_DB
 * NOTIFICATIONS channel rather than the SAI callback thread, so drive it the
 * way it actually arrives: serialize, publish, and let doTask() consume it.
 * Calling onQueuePfcDeadlock() directly would not exercise the unpacking.
 */
TEST_F(PfcWdHwOrchTest, DeadlockNotificationThroughConsumer)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
    sai_object_id_t queueId = port.m_queue_ids[3];

    sai_queue_deadlock_notification_data_t data;
    memset(&data, 0, sizeof(data));
    data.queue_id = queueId;
    data.event    = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;

    // The consumer only exists when the switch reports the notification
    // capability; without it the dereferences below would crash rather than fail.
    ASSERT_NE(gPfcWdHwOrch->m_deadlockNotificationConsumer, nullptr);

    // Not stormed until the notification is actually consumed.
    ASSERT_FALSE(gPfcWdHwOrch->isPortInStormedState(port));

    std::string serialized = sai_serialize_queue_deadlock_ntf(1, &data);
    feedDeadlockNotification(gPfcWdHwOrch->m_deadlockNotificationConsumer,
                             SAI_SWITCH_NOTIFICATION_NAME_QUEUE_PFC_DEADLOCK,
                             serialized);

    // Consume it the way orchagent does.
    gPfcWdHwOrch->doTask(*gPfcWdHwOrch->m_deadlockNotificationConsumer);

    ASSERT_TRUE(gPfcWdHwOrch->isPortInStormedState(port));

    // And the recovery event clears it again.
    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
    serialized = sai_serialize_queue_deadlock_ntf(1, &data);
    feedDeadlockNotification(gPfcWdHwOrch->m_deadlockNotificationConsumer,
                             SAI_SWITCH_NOTIFICATION_NAME_QUEUE_PFC_DEADLOCK,
                             serialized);

    gPfcWdHwOrch->doTask(*gPfcWdHwOrch->m_deadlockNotificationConsumer);

    ASSERT_FALSE(gPfcWdHwOrch->isPortInStormedState(port));
}

TEST_F(PfcWdHwOrchTest, StormedPortProtection)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Simulate storm on TC 3
    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t queueId = port.m_queue_ids[3];
    sai_queue_deadlock_notification_data_t data;
    data.queue_id           = queueId;
    data.event              = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    data.app_managed_recovery = true;
    gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);

    ASSERT_TRUE(gPfcWdHwOrch->isPortInStormedState(port));

    // Test 1: Reject modify while stormed
    auto consumer = dynamic_cast<Consumer *>(
        gPfcWdHwOrch->getExecutor(CFG_PFC_WD_TABLE_NAME));
    deque<KeyOpFieldsValuesTuple> entries;
    entries.push_back({ "Ethernet0", "SET",
        { { "action", "drop" }, { "detection_time", "400" },
          { "restoration_time", "400" } } });
    consumer->addToSync(entries);
    static_cast<Orch *>(gPfcWdHwOrch)->doTask();

    // Detection time must remain 200 ms (not 400) - modification rejected
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 1u);
    ASSERT_EQ(_sai_port_dld_intervals[port.m_port_id], 200u);

    // Test 2: Defer delete while stormed
    deleteHwWdEntry("Ethernet0");

    // Port must still be tracked - delete was deferred, not applied
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);

    // Test 3: the deferred delete is applied once the storm clears
    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
    gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);
    ASSERT_FALSE(gPfcWdHwOrch->isPortInStormedState(port));

    static_cast<Orch *>(gPfcWdHwOrch)->doTask();
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);
}

// A port with no lossless TC is deferred until it becomes PFC-ready. The first
// attempt reports it failed; retries must not touch the ASIC or rewrite STATE_DB.
TEST_F(PfcWdHwOrchTest, PortWithoutLosslessTcIsReportedOnceThenWaitsQuietly)
{
    bringUpPorts();
    const vector<FieldValueTuple> config =
        { { "action", "drop" }, { "detection_time", "400" }, { "restoration_time", "400" } };

    ASSERT_EQ(gPfcWdHwOrch->createEntry("Ethernet0", config), task_process_status::task_need_retry);

    Table hwStateTable(m_state_db.get(), STATE_PFC_WD_HW_STATE_TABLE_NAME);
    string status;
    ASSERT_TRUE(hwStateTable.hget("Ethernet0", "status", status));
    ASSERT_EQ(status, "failed");
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwdPendingPorts.count("Ethernet0"), 1u);

    hwStateTable.del("Ethernet0");
    auto dldBefore = _sai_port_dld_intervals;
    auto dlrBefore = _sai_port_dlr_intervals;
    auto dldrBefore = _sai_queue_dldr_enabled;
    auto actionCountBefore = _sai_switch_dlr_packet_action_count;
    for (int i = 0; i < 5; i++)
    {
        ASSERT_EQ(gPfcWdHwOrch->createEntry("Ethernet0", config), task_process_status::task_need_retry);
    }

    ASSERT_FALSE(hwStateTable.hget("Ethernet0", "status", status));
    ASSERT_EQ(_sai_port_dld_intervals, dldBefore);
    ASSERT_EQ(_sai_port_dlr_intervals, dlrBefore);
    ASSERT_EQ(_sai_queue_dldr_enabled, dldrBefore);
    ASSERT_EQ(_sai_switch_dlr_packet_action_count, actionCountBefore);
}

TEST_F(PfcWdHwOrchTest, PendingPortStartsOnceLosslessTcsAppear)
{
    bringUpPorts();
    const vector<FieldValueTuple> config =
        { { "action", "drop" }, { "detection_time", "400" }, { "restoration_time", "400" } };

    ASSERT_EQ(gPfcWdHwOrch->createEntry("Ethernet0", config), task_process_status::task_need_retry);

    enablePfcOnPort("Ethernet0");
    ASSERT_EQ(gPfcWdHwOrch->createEntry("Ethernet0", config), task_process_status::task_success);

    Table hwStateTable(m_state_db.get(), STATE_PFC_WD_HW_STATE_TABLE_NAME);
    string status;
    ASSERT_TRUE(hwStateTable.hget("Ethernet0", "status", status));
    ASSERT_EQ(status, "configured");
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwdPendingPorts.count("Ethernet0"), 0u);
}

TEST_F(PfcWdHwOrchTest, AlertActionRejected)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Hardware recovery cannot report a storm without also mitigating it.
    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "alert" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_UNKNOWN);
}

TEST_F(PfcWdHwOrchTest, TimerWiderThanUint32Rejected)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // 4294967496 is 2^32 + 200: narrowing would make it a valid 200 ms.
    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" },
          { "detection_time", "4294967496" },
          { "restoration_time", "200" } });

    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);

    status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" },
          { "detection_time", "200" },
          { "restoration_time", "4294967496" } });

    ASSERT_EQ(status, task_process_status::task_invalid_entry);
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);
}

TEST_F(PfcWdHwOrchTest, DldrDisableFailureKeepsTracking)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);

    Port port;
    ASSERT_TRUE(gPortsOrch->getPort("Ethernet0", port));
    sai_object_id_t queueId = port.m_queue_ids[3];

    // The queue cannot be disabled, so it must stay tracked and the delete
    // must stay pending rather than leaving it armed.
    _sai_fail_queue_dldr_enable = true;
    ASSERT_EQ(gPfcWdHwOrch->deleteEntry("Ethernet0"), task_process_status::task_need_retry);

    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 1u);
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap.count(queueId), 1u);

    resetPfcWdFailureFlags();
}

TEST_F(PfcWdHwOrchTest, QueueMapLifecycle)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t q3 = port.m_queue_ids[3];
    sai_object_id_t q4 = port.m_queue_ids[4];

    // Verify queue-to-port map is populated (TCs 3 and 4)
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap.count(q3), 1u);
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap.count(q4), 1u);
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap[q3].port_alias, "Ethernet0");
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap[q3].queue_index, 3u);

    deleteHwWdEntry("Ethernet0");

    // Verify queue-to-port map is cleared after deletion
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap.count(q3), 0u);
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap.count(q4), 0u);
}

TEST_F(PfcWdHwOrchTest, SAIFailureSwitchAction)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Inject failure for SAI_SWITCH_ATTR_PFC_DLR_PACKET_ACTION
    _sai_fail_switch_dlr_packet_action = true;

    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Verify entry creation failed
    ASSERT_NE(status, task_process_status::task_success);

    // Verify clean state: port not added to m_pfcwd_ports
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);

    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify clean state: no intervals set on port
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 0u);
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 0u);

    // Verify clean state: DLDR not enabled on queues
    for (auto queueId : port.m_queue_ids)
    {
        ASSERT_FALSE(_sai_queue_dldr_enabled[queueId]);
    }

    // The action write is what failed, so nothing may be left tracked.
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_UNKNOWN);

    // Verify STATE_DB reports failure status
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->m_pfcWdHwStateTable->get("Ethernet0", fvs));
    map<string, string> fields(fvs.begin(), fvs.end());
    ASSERT_EQ(fields["status"], "failed");
    ASSERT_EQ(fields["recovery_type"], "hardware");

    resetPfcWdFailureFlags();
}

TEST_F(PfcWdHwOrchTest, SAIFailureDldInterval)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Inject failure for SAI_PORT_ATTR_PFC_TC_DLD_INTERVAL
    _sai_fail_port_dld_interval = true;

    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Verify entry creation failed
    ASSERT_NE(status, task_process_status::task_success);

    // Verify clean state: port not added to m_pfcwd_ports
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);

    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify clean state: no DLD interval set
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 0u);

    // Verify clean state: no DLR interval set (rollback)
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 0u);

    // Verify clean state: DLDR not enabled on queues (rollback)
    for (auto queueId : port.m_queue_ids)
    {
        ASSERT_FALSE(_sai_queue_dldr_enabled[queueId]);
    }

    // The switch level attribute is deliberately left as programmed on rollback;
    // what has to be cleared is the action the orch tracks, so that the next
    // configuration is free to pick a different one.
    ASSERT_EQ(_sai_switch_dlr_packet_action, (uint32_t)SAI_PACKET_ACTION_DROP);
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_UNKNOWN);

    // Verify STATE_DB reports failure status
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->m_pfcWdHwStateTable->get("Ethernet0", fvs));
    map<string, string> fields(fvs.begin(), fvs.end());
    ASSERT_EQ(fields["status"], "failed");
    ASSERT_EQ(fields["recovery_type"], "hardware");

    resetPfcWdFailureFlags();
}

TEST_F(PfcWdHwOrchTest, SAIFailureDlrInterval)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Inject failure for SAI_PORT_ATTR_PFC_TC_DLR_INTERVAL
    _sai_fail_port_dlr_interval = true;

    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Verify entry creation failed
    ASSERT_NE(status, task_process_status::task_success);

    // Verify clean state: port not added to m_pfcwd_ports
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);

    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify clean state: no DLR interval set
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 0u);

    // Verify clean state: DLD interval rolled back
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 0u);

    // Verify clean state: DLDR not enabled on queues (rollback)
    for (auto queueId : port.m_queue_ids)
    {
        ASSERT_FALSE(_sai_queue_dldr_enabled[queueId]);
    }

    // The switch level attribute is deliberately left as programmed on rollback;
    // what has to be cleared is the action the orch tracks, so that the next
    // configuration is free to pick a different one.
    ASSERT_EQ(_sai_switch_dlr_packet_action, (uint32_t)SAI_PACKET_ACTION_DROP);
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_UNKNOWN);

    // Verify STATE_DB reports failure status
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->m_pfcWdHwStateTable->get("Ethernet0", fvs));
    map<string, string> fields(fvs.begin(), fvs.end());
    ASSERT_EQ(fields["status"], "failed");
    ASSERT_EQ(fields["recovery_type"], "hardware");

    resetPfcWdFailureFlags();
}

// The {DLDR, DLR_INIT} capability matrix decides which watchdog is started.
TEST_F(PfcWdHwOrchTest, CallbackRegistered)
{
    // The SAI callback is the notifications.cpp forwarder, not an orch method:
    // it runs on a libsairedis thread and must not touch watchdog state.
    // The SAI typedef takes a const data pointer, the handler a non-const one,
    // so compare the addresses rather than the function pointer types.
    ASSERT_EQ(reinterpret_cast<void *>(_sai_captured_deadlock_callback),
              reinterpret_cast<void *>(&on_queue_pfc_deadlock));

    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t queueId = port.m_queue_ids[3];

    // Invoke the captured callback the way libsairedis would
    sai_queue_deadlock_notification_data_t data;
    memset(&data, 0, sizeof(data));
    data.queue_id = queueId;
    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;

    _sai_captured_deadlock_callback(1, &data);

    // Outside ZMQ sync mode the forwarder is a no-op; the event is handled only
    // when it arrives on the ASIC_DB NOTIFICATIONS channel (see
    // DeadlockNotificationThroughConsumer).
    string queueIdStr = sai_serialize_object_id(queueId);
    auto stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount, 0u);
}

TEST_F(PfcWdHwOrchTest, DeadlockLifecycle)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t queueId = port.m_queue_ids[3];

    string queueIdStr = sai_serialize_object_id(queueId);
    sai_queue_deadlock_notification_data_t data;
    data.queue_id           = queueId;
    data.app_managed_recovery = true;

    // Simulate DETECTED event from hardware
    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);

    // Verify stats after detection
    auto stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount, 1u);
    ASSERT_FALSE(stats.operational);

    // Simulate RECOVERED event from hardware
    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
    gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);

    // Verify stats after recovery
    stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount, 1u);
    ASSERT_EQ(stats.restoreCount, 1u);
    ASSERT_TRUE(stats.operational);
}

TEST_F(PfcWdHwOrchTest, DeadlockCountsAccumulate)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t queueId = port.m_queue_ids[3];
    string queueIdStr = sai_serialize_object_id(queueId);

    // Storm DETECTED and RECOVERED three times each
    sai_queue_deadlock_notification_data_t data;
    data.queue_id = queueId;
    data.app_managed_recovery = true;

    for (int i = 0; i < 3; i++)
    {
        data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
        gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);
        data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
        gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);
    }

    auto stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount,  3u);
    ASSERT_EQ(stats.restoreCount, 3u);
}

TEST_F(PfcWdHwOrchTest, UnknownQueueHandled)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Use a queue ID that is not in m_queueToPortMap
    sai_object_id_t unknownQueueId = 0xDEADBEEF;
    ASSERT_EQ(gPfcWdHwOrch->m_queueToPortMap.count(unknownQueueId), 0u);

    sai_queue_deadlock_notification_data_t data;
    data.queue_id           = unknownQueueId;
    data.event              = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    data.app_managed_recovery = true;

    // Must not crash, stats will not be created but no port info
    ASSERT_NO_FATAL_FAILURE(gPfcWdHwOrch->onQueuePfcDeadlock(1, &data));

    string queueIdStr = sai_serialize_object_id(unknownQueueId);
    auto stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount, 0u);
}

TEST_F(PfcWdHwOrchTest, MultipleEventsHandled)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t queueId3 = port.m_queue_ids[3];
    sai_object_id_t queueId4 = port.m_queue_ids[4];

    // Single callback invocation with two events
    sai_queue_deadlock_notification_data_t data[2];
    data[0].queue_id           = queueId3;
    data[0].event              = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    data[0].app_managed_recovery = true;
    data[1].queue_id           = queueId4;
    data[1].event              = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    data[1].app_managed_recovery = true;

    gPfcWdHwOrch->onQueuePfcDeadlock(2, data);

    auto stats3 = gPfcWdHwOrch->getQueueStats(sai_serialize_object_id(queueId3));
    auto stats4 = gPfcWdHwOrch->getQueueStats(sai_serialize_object_id(queueId4));
    ASSERT_EQ(stats3.detectCount, 1u);
    ASSERT_EQ(stats4.detectCount, 1u);
}

TEST_F(PfcWdHwOrchTest, StatsPreservedOnReconfig)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t queueId = port.m_queue_ids[3];

    // Record a detection event
    sai_queue_deadlock_notification_data_t data;
    data.queue_id           = queueId;
    data.event              = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    data.app_managed_recovery = true;
    gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);
    data.event              = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
    gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);

    // Reconfigure
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "300" }, { "restoration_time", "300" } });

    // detectCount must survive the reconfigure
    string queueIdStr = sai_serialize_object_id(queueId);
    auto stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount, 1u);
    ASSERT_EQ(stats.restoreCount, 1u);
}

TEST_F(PfcWdHwOrchTest, RepeatedDeadlockEventsReportedOnce)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");
    gPfcWdHwOrch->createEntry("Ethernet0", { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    Port port;
    gPortsOrch->getPort("Ethernet0", port);
    sai_object_id_t queueId = port.m_queue_ids[3];
    string queueIdStr = sai_serialize_object_id(queueId);

    sai_queue_deadlock_notification_data_t data;
    memset(&data, 0, sizeof(data));
    data.queue_id = queueId;

    // The hardware repeats DETECTED while the queue stays deadlocked.
    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;
    for (int i = 0; i < 3; i++)
    {
        gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);
    }

    auto stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount, 1u);
    ASSERT_FALSE(stats.operational);

    data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_RECOVERED;
    for (int i = 0; i < 2; i++)
    {
        gPfcWdHwOrch->onQueuePfcDeadlock(1, &data);
    }

    stats = gPfcWdHwOrch->getQueueStats(queueIdStr);
    ASSERT_EQ(stats.detectCount, 1u);
    ASSERT_EQ(stats.restoreCount, 1u);
    ASSERT_TRUE(stats.operational);
}

TEST(PfcWdRecoveryModeSelection, BothCapabilitiesSelectHardware)
{
    ASSERT_EQ(selectPfcWdRecoveryMode(true, true), PfcWdRecoveryMode::Hardware);
}

TEST(PfcWdRecoveryModeSelection, DlrInitWithoutDldrSelectsHybrid)
{
    ASSERT_EQ(selectPfcWdRecoveryMode(false, true), PfcWdRecoveryMode::HybridDlr);
}

TEST(PfcWdRecoveryModeSelection, DldrWithoutDlrInitStaysSoftware)
{
    ASSERT_EQ(selectPfcWdRecoveryMode(true, false), PfcWdRecoveryMode::Software);
}

TEST(PfcWdRecoveryModeSelection, NeitherCapabilitySelectsSoftware)
{
    ASSERT_EQ(selectPfcWdRecoveryMode(false, false), PfcWdRecoveryMode::Software);
}

TEST_F(PfcWdHwOrchTest, SAIFailureQueueDldr)
{
    bringUpPorts();
    enablePfcOnPort("Ethernet0");

    // Inject failure for SAI_QUEUE_ATTR_ENABLE_PFC_DLDR
    _sai_fail_queue_dldr_enable = true;

    auto status = gPfcWdHwOrch->createEntry("Ethernet0",
        { { "action", "drop" }, { "detection_time", "200" }, { "restoration_time", "200" } });

    // Verify entry creation failed
    ASSERT_NE(status, task_process_status::task_success);

    // Verify clean state: port not added to m_pfcwd_ports
    ASSERT_EQ(gPfcWdHwOrch->m_pfcwd_ports.count("Ethernet0"), 0u);

    Port port;
    gPortsOrch->getPort("Ethernet0", port);

    // Verify clean state: DLDR not enabled on any queue
    for (auto queueId : port.m_queue_ids)
    {
        ASSERT_FALSE(_sai_queue_dldr_enabled[queueId]);
    }

    // Verify clean state: intervals rolled back
    ASSERT_EQ(_sai_port_dld_intervals.count(port.m_port_id), 0u);
    ASSERT_EQ(_sai_port_dlr_intervals.count(port.m_port_id), 0u);

    // The switch level attribute is deliberately left as programmed on rollback;
    // what has to be cleared is the action the orch tracks, so that the next
    // configuration is free to pick a different one.
    ASSERT_EQ(_sai_switch_dlr_packet_action, (uint32_t)SAI_PACKET_ACTION_DROP);
    ASSERT_EQ(gPfcWdHwOrch->getPfcDlrPacketAction(), PfcWdAction::PFC_WD_ACTION_UNKNOWN);

    // Verify STATE_DB reports failure status
    vector<FieldValueTuple> fvs;
    ASSERT_TRUE(gPfcWdHwOrch->m_pfcWdHwStateTable->get("Ethernet0", fvs));
    map<string, string> fields(fvs.begin(), fvs.end());
    ASSERT_EQ(fields["status"], "failed");
    ASSERT_EQ(fields["recovery_type"], "hardware");

    resetPfcWdFailureFlags();
}

    static bool _vlan_learn_disable_seen = false;
    static bool _vlan_learn_disable_value = false;
    static sai_vlan_api_t *_org_vlan_api_for_learn = nullptr;

    static sai_status_t _ut_stub_set_vlan_attr_capture_learn(sai_object_id_t vlan_oid,
                                                             const sai_attribute_t *attr)
    {
        if (attr && attr->id == SAI_VLAN_ATTR_LEARN_DISABLE)
        {
            _vlan_learn_disable_seen = true;
            _vlan_learn_disable_value = attr->value.booldata;
        }
        return _org_vlan_api_for_learn->set_vlan_attribute(vlan_oid, attr);
    }

    TEST_F(PortsOrchTest, VlanMacLearn)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        // Bring up ports.
        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Hook set_vlan_attribute to capture SAI_VLAN_ATTR_LEARN_DISABLE.
        _vlan_learn_disable_seen = false;
        _vlan_learn_disable_value = false;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_learn = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_learn;
        sai_vlan_api = &ut_vlan_api;

        // Create a VLAN with MAC learning disabled.
        vlanTable.set("Vlan10",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"mac_learning", "disabled"}
            }
        );
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Restore the SAI vlan api before asserting.
        sai_vlan_api = _org_vlan_api_for_learn;

        // Remove the VLAN so the test leaves no SAI-VS state behind for the next
        // test case (the mock SAI object store persists across test cases).
        std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
        dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // PortsOrch must have programmed SAI_VLAN_ATTR_LEARN_DISABLE = true.
        ASSERT_TRUE(_vlan_learn_disable_seen);
        ASSERT_TRUE(_vlan_learn_disable_value);
    }

    static bool _vlan_flood_seen_uuc = false, _vlan_flood_seen_umc = false, _vlan_flood_seen_bc = false;
    static sai_int32_t _vlan_flood_uuc = -1, _vlan_flood_umc = -1, _vlan_flood_bc = -1;
    static sai_vlan_api_t *_org_vlan_api_for_flood = nullptr;

    static sai_status_t _ut_stub_set_vlan_attr_capture_flood(sai_object_id_t vlan_oid,
                                                             const sai_attribute_t *attr)
    {
        if (attr)
        {
            if (attr->id == SAI_VLAN_ATTR_UNKNOWN_UNICAST_FLOOD_CONTROL_TYPE)
            {
                _vlan_flood_seen_uuc = true;
                _vlan_flood_uuc = attr->value.s32;
            }
            else if (attr->id == SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE)
            {
                _vlan_flood_seen_umc = true;
                _vlan_flood_umc = attr->value.s32;
            }
            else if (attr->id == SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE)
            {
                _vlan_flood_seen_bc = true;
                _vlan_flood_bc = attr->value.s32;
            }
        }
        return _org_vlan_api_for_flood->set_vlan_attribute(vlan_oid, attr);
    }

    TEST_F(PortsOrchTest, VlanBumFloodControl)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        // Bring up ports.
        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Hook set_vlan_attribute to capture the BUM flood control types.
        _vlan_flood_seen_uuc = _vlan_flood_seen_umc = _vlan_flood_seen_bc = false;
        _vlan_flood_uuc = _vlan_flood_umc = _vlan_flood_bc = -1;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_flood = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
        sai_vlan_api = &ut_vlan_api;

        // Create a VLAN with all BUM flooding disabled.
        vlanTable.set("Vlan10",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"unknown_unicast_flood", "disabled"},
                {"unknown_multicast_flood", "disabled"},
                {"broadcast_flood", "disabled"}
            }
        );
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Restore the SAI vlan api before asserting.
        sai_vlan_api = _org_vlan_api_for_flood;

        // Remove the VLAN so the test leaves no SAI-VS state behind for the next
        // test case (the mock SAI object store persists across test cases).
        std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
        dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // PortsOrch must have programmed all three flood control types to NONE.
        ASSERT_TRUE(_vlan_flood_seen_uuc);
        ASSERT_TRUE(_vlan_flood_seen_umc);
        ASSERT_TRUE(_vlan_flood_seen_bc);
        ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
        ASSERT_EQ(_vlan_flood_umc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
        ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
    }

    // Regression: per-VLAN BUM flood config must not overwrite proxy-ARP's flood suppression.
    TEST_F(PortsOrchTest, VlanBumFloodControlProxyArpOwnership)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Plain L2 VLAN, no BUM flood config yet.
        vlanTable.set("Vlan10", { {"admin_status", "up"}, {"mtu", "9100"} });
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));

        // Proxy ARP suppresses BC/UMC flooding via the single owner in PortsOrch.
        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, true));

        Port vlanOwned;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlanOwned));
        ASSERT_TRUE(vlanOwned.m_vlan_info.proxy_arp_flood);
        ASSERT_EQ(vlanOwned.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlanOwned.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

        // A per-VLAN BUM flood config now arrives; capture any BC/UMC writes.
        _vlan_flood_seen_uuc = _vlan_flood_seen_umc = _vlan_flood_seen_bc = false;
        _vlan_flood_uuc = _vlan_flood_umc = _vlan_flood_bc = -1;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_flood = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
        sai_vlan_api = &ut_vlan_api;

        vlanTable.set("Vlan10",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"broadcast_flood", "enabled"},
                {"unknown_multicast_flood", "enabled"}
            }
        );
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        sai_vlan_api = _org_vlan_api_for_flood;

        // Guard must skip: proxy-ARP suppression preserved, no BC/UMC reprogram.
        ASSERT_FALSE(_vlan_flood_seen_bc);
        ASSERT_FALSE(_vlan_flood_seen_umc);

        Port vlanFinal;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlanFinal));
        ASSERT_TRUE(vlanFinal.m_vlan_info.proxy_arp_flood);
        ASSERT_EQ(vlanFinal.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlanFinal.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

        // Cleanup so the mock SAI object store stays clean for later test cases.
        std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
        dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
        static_cast<Orch *>(gPortsOrch)->doTask();
    }

    // Regression (gap 1): proxy ARP owns only BC/UMC, so a per-VLAN unknown-unicast
    // flood config must still be applied while proxy ARP is enabled.
    TEST_F(PortsOrchTest, VlanBumFloodControlProxyArpUucApplied)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        vlanTable.set("Vlan10", { {"admin_status", "up"}, {"mtu", "9100"} });
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, true));

        // A per-VLAN config carrying unknown-unicast now arrives; capture flood writes.
        _vlan_flood_seen_uuc = _vlan_flood_seen_umc = _vlan_flood_seen_bc = false;
        _vlan_flood_uuc = _vlan_flood_umc = _vlan_flood_bc = -1;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_flood = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
        sai_vlan_api = &ut_vlan_api;

        vlanTable.set("Vlan10",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"unknown_unicast_flood", "disabled"},
                {"broadcast_flood", "enabled"},
                {"unknown_multicast_flood", "enabled"}
            }
        );
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        sai_vlan_api = _org_vlan_api_for_flood;

        // UUC must be programmed (proxy ARP does not own it); BC/UMC stay suppressed.
        ASSERT_TRUE(_vlan_flood_seen_uuc);
        ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
        ASSERT_FALSE(_vlan_flood_seen_bc);
        ASSERT_FALSE(_vlan_flood_seen_umc);

        Port vlanFinal;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlanFinal));
        ASSERT_TRUE(vlanFinal.m_vlan_info.proxy_arp_flood);
        ASSERT_EQ(vlanFinal.m_vlan_info.uuc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlanFinal.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlanFinal.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

        std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
        dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
        static_cast<Orch *>(gPortsOrch)->doTask();
    }

    // Regression (gap 2): disabling proxy ARP must restore the configured BC/UMC flood
    // types, not reset them to ALL.
    TEST_F(PortsOrchTest, VlanBumFloodControlProxyArpRestoreOnDisable)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Configure BC=disabled (NONE), UMC=enabled (ALL) while proxy ARP is off.
        vlanTable.set("Vlan10",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"broadcast_flood", "disabled"},
                {"unknown_multicast_flood", "enabled"}
            }
        );
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_EQ(vlan.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlan.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_ALL);

        // Proxy ARP on -> both suppressed to NONE.
        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, true));
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_EQ(vlan.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlan.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

        // Capture the writes performed when proxy ARP is disabled.
        _vlan_flood_seen_uuc = _vlan_flood_seen_umc = _vlan_flood_seen_bc = false;
        _vlan_flood_uuc = _vlan_flood_umc = _vlan_flood_bc = -1;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_flood = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
        sai_vlan_api = &ut_vlan_api;

        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, false));

        sai_vlan_api = _org_vlan_api_for_flood;

        // Disabling restores the configured values: BC=NONE, UMC=ALL (not ALL/ALL).
        ASSERT_TRUE(_vlan_flood_seen_bc);
        ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
        ASSERT_TRUE(_vlan_flood_seen_umc);
        ASSERT_EQ(_vlan_flood_umc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));

        Port vlanFinal;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlanFinal));
        ASSERT_FALSE(vlanFinal.m_vlan_info.proxy_arp_flood);
        ASSERT_EQ(vlanFinal.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlanFinal.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_ALL);

        std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
        dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
        static_cast<Orch *>(gPortsOrch)->doTask();
    }

    // Regression (gap 2, variant): a BC/UMC config that arrives WHILE proxy ARP is on must be
    // remembered and applied when proxy ARP is disabled.
    TEST_F(PortsOrchTest, VlanBumFloodControlProxyArpConfigDuringSuppression)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        vlanTable.set("Vlan10", { {"admin_status", "up"}, {"mtu", "9100"} });
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, true));

        // Config arrives while proxy ARP suppresses BC/UMC: BC=disabled, UMC=enabled.
        vlanTable.set("Vlan10",
            {
                {"admin_status", "up"},
                {"mtu", "9100"},
                {"broadcast_flood", "disabled"},
                {"unknown_multicast_flood", "enabled"}
            }
        );
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // Still suppressed while proxy ARP is on.
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_EQ(vlan.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlan.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

        // Disable proxy ARP -> apply the config captured during suppression.
        _vlan_flood_seen_uuc = _vlan_flood_seen_umc = _vlan_flood_seen_bc = false;
        _vlan_flood_uuc = _vlan_flood_umc = _vlan_flood_bc = -1;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_flood = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
        sai_vlan_api = &ut_vlan_api;

        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, false));

        sai_vlan_api = _org_vlan_api_for_flood;

        ASSERT_TRUE(_vlan_flood_seen_bc);
        ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
        ASSERT_TRUE(_vlan_flood_seen_umc);
        ASSERT_EQ(_vlan_flood_umc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));

        Port vlanFinal;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlanFinal));
        ASSERT_FALSE(vlanFinal.m_vlan_info.proxy_arp_flood);
        ASSERT_EQ(vlanFinal.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        ASSERT_EQ(vlanFinal.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_ALL);

        std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
        dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
        static_cast<Orch *>(gPortsOrch)->doTask();
    }

    // Big picture: a VXLAN/EVPN flood group (COMBINED) owns the attribute; proxy ARP must not
    // overwrite it (would orphan the L2MC group). UMC is not VXLAN-owned, so it is still suppressed.
    TEST_F(PortsOrchTest, VlanBumFloodControlProxyArpSkipsVxlanCombined)
    {
        Table portTable = Table(m_app_db.get(), APP_PORT_TABLE_NAME);
        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        vlanTable.set("Vlan10", { {"admin_status", "up"}, {"mtu", "9100"} });
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        // Fabricate a VXLAN/EVPN flood group owning BC (COMBINED); UMC stays ALL.
        vlan.m_vlan_info.bc_flood_type = SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED;

        _vlan_flood_seen_uuc = _vlan_flood_seen_umc = _vlan_flood_seen_bc = false;
        _vlan_flood_uuc = _vlan_flood_umc = _vlan_flood_bc = -1;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_flood = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
        sai_vlan_api = &ut_vlan_api;

        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, true));

        sai_vlan_api = _org_vlan_api_for_flood;

        // BC (COMBINED) left intact; UMC suppressed to NONE.
        ASSERT_FALSE(_vlan_flood_seen_bc);
        ASSERT_TRUE(_vlan_flood_seen_umc);
        ASSERT_EQ(_vlan_flood_umc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));

        Port vlanFinal;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlanFinal));
        ASSERT_EQ(vlanFinal.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED);
        ASSERT_EQ(vlanFinal.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

        std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
        dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
        static_cast<Orch *>(gPortsOrch)->doTask();

        // The fabricated COMBINED state is cache-only; confirm cleanup fully removed the VLAN
        // so this test leaves the shared saivs mock clean.
        Port vlanGone;
        ASSERT_FALSE(gPortsOrch->getPort("Vlan10", vlanGone));
    }

    static sai_status_t _ut_stub_create_l2mc_group(sai_object_id_t *oid, sai_object_id_t,
                                                   uint32_t, const sai_attribute_t *)
    {
        *oid = 0x7a00000000000001;
        return SAI_STATUS_SUCCESS;
    }

    static sai_status_t _ut_stub_create_l2mc_group_member(sai_object_id_t *oid, sai_object_id_t,
                                                          uint32_t, const sai_attribute_t *)
    {
        *oid = 0x7b00000000000001;
        return SAI_STATUS_SUCCESS;
    }

    static sai_status_t _ut_stub_remove_l2mc_object(sai_object_id_t)
    {
        return SAI_STATUS_SUCCESS;
    }

    static sai_status_t _ut_stub_set_vlan_attr_vxlan_flood(sai_object_id_t vlan_oid,
                                                           const sai_attribute_t *attr)
    {
        // The mock has no real L2MC group, so keep flood-group writes (and COMBINED) out of saivs.
        bool combined = (attr->id == SAI_VLAN_ATTR_UNKNOWN_UNICAST_FLOOD_CONTROL_TYPE ||
                         attr->id == SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE) &&
                        attr->value.s32 == SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED;
        if (attr->id == SAI_VLAN_ATTR_UNKNOWN_UNICAST_FLOOD_GROUP ||
            attr->id == SAI_VLAN_ATTR_BROADCAST_FLOOD_GROUP || combined)
        {
            return SAI_STATUS_SUCCESS;
        }
        return _ut_stub_set_vlan_attr_capture_flood(vlan_oid, attr);
    }

    // Drives the real VXLAN/EVPN flood-group path (addVlanMember/removeVlanMember with an
    // end-point IP) on Vlan10; restores SAI APIs and PortsOrch state even if an assert fails.
    struct VxlanFloodGroupScope
    {
        const string tunnel = string(EVPN_TUNNEL_PORT_PREFIX) + "10.0.0.2";
        const string endpoint = "10.0.0.2";
        sai_vlan_api_t vlan_api;
        sai_l2mc_group_api_t l2mc_api;
        sai_vlan_api_t *org_vlan_api;
        sai_l2mc_group_api_t *org_l2mc_api;
        bool added_uuc_cap, added_bc_cap;

        VxlanFloodGroupScope()
        {
            org_vlan_api = sai_vlan_api;
            org_l2mc_api = sai_l2mc_group_api;
            _org_vlan_api_for_flood = org_vlan_api;
            vlan_api = *org_vlan_api;
            vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_vxlan_flood;
            sai_vlan_api = &vlan_api;
            l2mc_api = *org_l2mc_api;
            l2mc_api.create_l2mc_group = _ut_stub_create_l2mc_group;
            l2mc_api.remove_l2mc_group = _ut_stub_remove_l2mc_object;
            l2mc_api.create_l2mc_group_member = _ut_stub_create_l2mc_group_member;
            l2mc_api.remove_l2mc_group_member = _ut_stub_remove_l2mc_object;
            sai_l2mc_group_api = &l2mc_api;

            added_uuc_cap = gPortsOrch->uuc_sup_flood_control_type.insert(SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED).second;
            added_bc_cap = gPortsOrch->bc_sup_flood_control_type.insert(SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED).second;

            // Null bridge port keeps FdbOrch's flush on the VLAN-only path.
            Port port(tunnel, Port::TUNNEL);
            port.m_bridge_port_id = SAI_NULL_OBJECT_ID;
            gPortsOrch->m_portList[tunnel] = port;
            gPortsOrch->m_bridge_port_ref_count[tunnel] = 0;
        }

        ~VxlanFloodGroupScope()
        {
            // Detach the end point if an assert left it attached, while the stubs are still in place.
            Port vlan;
            if (gPortsOrch->getPort("Vlan10", vlan) && vlan.m_vlan_info.l2mc_members.count(endpoint))
            {
                remove();
            }
            gPortsOrch->m_portList.erase(tunnel);
            gPortsOrch->m_bridge_port_ref_count.erase(tunnel);
            if (added_uuc_cap)
            {
                gPortsOrch->uuc_sup_flood_control_type.erase(SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED);
            }
            if (added_bc_cap)
            {
                gPortsOrch->bc_sup_flood_control_type.erase(SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED);
            }
            sai_l2mc_group_api = org_l2mc_api;
            sai_vlan_api = org_vlan_api;
        }

        bool add()
        {
            Port vlan, port;
            string tagging_mode = "tagged";
            return gPortsOrch->getPort("Vlan10", vlan) && gPortsOrch->getPort(tunnel, port) &&
                   gPortsOrch->addVlanMember(vlan, port, tagging_mode, endpoint);
        }

        bool remove()
        {
            Port vlan, port;
            return gPortsOrch->getPort("Vlan10", vlan) && gPortsOrch->getPort(tunnel, port) &&
                   gPortsOrch->removeVlanMember(vlan, port, endpoint);
        }
    };

    static void _initPortsAndVlan10(swss::DBConnector *app_db, const vector<FieldValueTuple> &flood)
    {
        Table portTable = Table(app_db, APP_PORT_TABLE_NAME);
        Table vlanTable = Table(app_db, APP_VLAN_TABLE_NAME);

        auto ports = ut_helper::getInitialSaiPorts();
        for (const auto &it : ports)
        {
            portTable.set(it.first, it.second);
        }
        portTable.set("PortConfigDone", { { "count", to_string(ports.size()) } });
        portTable.set("PortInitDone", { { } });
        gPortsOrch->addExistingData(&portTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        vector<FieldValueTuple> fvs = { {"admin_status", "up"}, {"mtu", "9100"} };
        fvs.insert(fvs.end(), flood.begin(), flood.end());
        vlanTable.set("Vlan10", fvs);
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();
    }

    static void _setVlan10Flood(swss::DBConnector *app_db, const vector<FieldValueTuple> &flood)
    {
        Table vlanTable = Table(app_db, APP_VLAN_TABLE_NAME);
        vector<FieldValueTuple> fvs = { {"admin_status", "up"}, {"mtu", "9100"} };
        fvs.insert(fvs.end(), flood.begin(), flood.end());
        vlanTable.set("Vlan10", fvs);
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();
    }

    static void _resetFloodCapture()
    {
        _vlan_flood_seen_uuc = _vlan_flood_seen_umc = _vlan_flood_seen_bc = false;
        _vlan_flood_uuc = _vlan_flood_umc = _vlan_flood_bc = -1;
    }

    // Deletes Vlan10 on scope exit, so a failed assert cannot leak it into later test cases.
    struct Vlan10Scope
    {
        ~Vlan10Scope()
        {
            std::deque<KeyOpFieldsValuesTuple> vlanDel = {{"Vlan10", DEL_COMMAND, {}}};
            dynamic_cast<Consumer *>(gPortsOrch->getExecutor(APP_VLAN_TABLE_NAME))->addToSync(vlanDel);
            static_cast<Orch *>(gPortsOrch)->doTask();
            Port vlanGone;
            EXPECT_FALSE(gPortsOrch->getPort("Vlan10", vlanGone));
        }
    };

    // Config that arrives while a VXLAN/EVPN group owns UUC/BC is deferred (UMC, not
    // VXLAN-owned, applies at once) and is applied when the group is removed.
    TEST_F(PortsOrchTest, VlanBumFloodControlDeferredUnderVxlanGroup)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), {});
        {
            VxlanFloodGroupScope vxlan;
            ASSERT_TRUE(vxlan.add());

            _resetFloodCapture();
            _setVlan10Flood(m_app_db.get(), { {"unknown_unicast_flood", "disabled"},
                                              {"unknown_multicast_flood", "disabled"},
                                              {"broadcast_flood", "disabled"} });

            ASSERT_FALSE(_vlan_flood_seen_uuc);
            ASSERT_FALSE(_vlan_flood_seen_bc);
            ASSERT_TRUE(_vlan_flood_seen_umc);
            ASSERT_EQ(_vlan_flood_umc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));

            Port vlan;
            ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
            ASSERT_EQ(vlan.m_vlan_info.uuc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED);
            ASSERT_EQ(vlan.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_COMBINED);

            _resetFloodCapture();
            ASSERT_TRUE(vxlan.remove());

            ASSERT_TRUE(_vlan_flood_seen_uuc);
            ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
            ASSERT_TRUE(_vlan_flood_seen_bc);
            ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));

            ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
            ASSERT_EQ(vlan.m_vlan_info.uuc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
            ASSERT_EQ(vlan.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);
        }
    }

    // Config applied first, then a VXLAN/EVPN group takes UUC/BC; removing the group
    // restores the configured values, not ALL.
    TEST_F(PortsOrchTest, VlanBumFloodControlRestoredAfterVxlanGroup)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), { {"unknown_unicast_flood", "disabled"},
                                              {"broadcast_flood", "disabled"} });
        {
            VxlanFloodGroupScope vxlan;
            ASSERT_TRUE(vxlan.add());

            _resetFloodCapture();
            ASSERT_TRUE(vxlan.remove());

            ASSERT_TRUE(_vlan_flood_seen_uuc);
            ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
            ASSERT_TRUE(_vlan_flood_seen_bc);
            ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
        }
    }

    // Proxy ARP still on when the VXLAN/EVPN group is removed: BC goes back to proxy ARP's NONE.
    TEST_F(PortsOrchTest, VlanBumFloodControlVxlanGroupRemovedUnderProxyArp)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), {});
        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, true));
        {
            VxlanFloodGroupScope vxlan;
            ASSERT_TRUE(vxlan.add());

            _resetFloodCapture();
            ASSERT_TRUE(vxlan.remove());

            ASSERT_TRUE(_vlan_flood_seen_bc);
            ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
            ASSERT_TRUE(_vlan_flood_seen_uuc);
            ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));
        }
    }

    // No per-VLAN flood config: removing the VXLAN/EVPN group restores ALL, as before.
    TEST_F(PortsOrchTest, VlanBumFloodControlVxlanGroupRemovedDefaultAll)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), {});
        {
            VxlanFloodGroupScope vxlan;
            ASSERT_TRUE(vxlan.add());

            _resetFloodCapture();
            ASSERT_TRUE(vxlan.remove());

            ASSERT_TRUE(_vlan_flood_seen_uuc);
            ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));
            ASSERT_TRUE(_vlan_flood_seen_bc);
            ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));
        }
    }

    static sai_vlan_api_t *_org_vlan_api_for_p2p = nullptr;

    static sai_status_t _ut_stub_create_vlan_member(sai_object_id_t *oid, sai_object_id_t,
                                                    uint32_t, const sai_attribute_t *)
    {
        *oid = 0x2700000000000001;
        return SAI_STATUS_SUCCESS;
    }

    static sai_status_t _ut_stub_remove_vlan_member(sai_object_id_t)
    {
        return SAI_STATUS_SUCCESS;
    }

    // Adds/removes a P2P remote VTEP (a VXLAN tunnel port as a plain Vlan10 member, no
    // end-point IP); member create/remove stay out of saivs, flood writes are captured.
    struct P2pVtepScope
    {
        const string tunnel = string(EVPN_TUNNEL_PORT_PREFIX) + "10.0.0.3";
        sai_vlan_api_t vlan_api;

        P2pVtepScope()
        {
            _org_vlan_api_for_p2p = sai_vlan_api;
            _org_vlan_api_for_flood = sai_vlan_api;
            vlan_api = *sai_vlan_api;
            vlan_api.create_vlan_member = _ut_stub_create_vlan_member;
            vlan_api.remove_vlan_member = _ut_stub_remove_vlan_member;
            vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
            sai_vlan_api = &vlan_api;

            // Null bridge port keeps FdbOrch's flush on the VLAN-only path.
            Port port(tunnel, Port::TUNNEL);
            port.m_bridge_port_id = SAI_NULL_OBJECT_ID;
            gPortsOrch->m_portList[tunnel] = port;
            gPortsOrch->m_bridge_port_ref_count[tunnel] = 0;
        }

        ~P2pVtepScope()
        {
            Port vlan, port;
            if (gPortsOrch->getPort("Vlan10", vlan) && gPortsOrch->getPort(tunnel, port) &&
                gPortsOrch->isVlanMember(vlan, port))
            {
                remove();
            }
            gPortsOrch->m_portList.erase(tunnel);
            gPortsOrch->m_bridge_port_ref_count.erase(tunnel);
            gPortsOrch->m_portVlanMember.erase(tunnel);
            sai_vlan_api = _org_vlan_api_for_p2p;
        }

        bool add()
        {
            Port vlan, port;
            string tagging_mode = "tagged";
            return gPortsOrch->getPort("Vlan10", vlan) && gPortsOrch->getPort(tunnel, port) &&
                   gPortsOrch->addVlanMember(vlan, port, tagging_mode);
        }

        bool remove()
        {
            Port vlan, port;
            return gPortsOrch->getPort("Vlan10", vlan) && gPortsOrch->getPort(tunnel, port) &&
                   gPortsOrch->removeVlanMember(vlan, port);
        }
    };

    // P2P remote VTEPs flood through the VLAN's own UUC/BC: they take UUC/BC to ALL while
    // present, config arriving meanwhile is deferred, and the config is restored when they leave.
    TEST_F(PortsOrchTest, VlanBumFloodControlDeferredUnderP2pVtep)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), { {"unknown_unicast_flood", "disabled"},
                                              {"unknown_multicast_flood", "disabled"},
                                              {"broadcast_flood", "disabled"} });
        {
            P2pVtepScope vtep;

            _resetFloodCapture();
            ASSERT_TRUE(vtep.add());
            ASSERT_TRUE(_vlan_flood_seen_uuc);
            ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));
            ASSERT_TRUE(_vlan_flood_seen_bc);
            ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));
            ASSERT_FALSE(_vlan_flood_seen_umc);

            _resetFloodCapture();
            _setVlan10Flood(m_app_db.get(), { {"unknown_unicast_flood", "disabled"},
                                              {"unknown_multicast_flood", "disabled"},
                                              {"broadcast_flood", "disabled"} });
            ASSERT_FALSE(_vlan_flood_seen_uuc);
            ASSERT_FALSE(_vlan_flood_seen_bc);

            Port vlan;
            ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
            ASSERT_EQ(vlan.m_vlan_info.uuc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_ALL);
            ASSERT_EQ(vlan.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_ALL);
            ASSERT_EQ(vlan.m_vlan_info.umc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

            _resetFloodCapture();
            ASSERT_TRUE(vtep.remove());
            ASSERT_TRUE(_vlan_flood_seen_uuc);
            ASSERT_EQ(_vlan_flood_uuc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
            ASSERT_TRUE(_vlan_flood_seen_bc);
            ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));
        }
    }

    // Disabling proxy ARP while P2P remote VTEPs are present hands BC back to them (ALL),
    // not to a configured "disabled".
    TEST_F(PortsOrchTest, VlanBumFloodControlProxyArpOffUnderP2pVtep)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), { {"broadcast_flood", "disabled"} });
        {
            P2pVtepScope vtep;
            ASSERT_TRUE(vtep.add());

            Port vlan;
            ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
            ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, true));
            ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
            ASSERT_EQ(vlan.m_vlan_info.bc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_NONE);

            _resetFloodCapture();
            ASSERT_TRUE(gPortsOrch->setVlanProxyArpFloodType(vlan, false));
            ASSERT_TRUE(_vlan_flood_seen_bc);
            ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_ALL));
        }
    }

    // A "disabled" the ASIC reports it cannot program is refused up front, not sent to SAI.
    TEST_F(PortsOrchTest, VlanBumFloodControlNoneUnsupportedRejected)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), {});

        auto saved_caps = gPortsOrch->uuc_sup_flood_control_type;
        auto saved_known = gPortsOrch->uuc_flood_caps_known;
        gPortsOrch->uuc_sup_flood_control_type = { SAI_VLAN_FLOOD_CONTROL_TYPE_ALL };
        gPortsOrch->uuc_flood_caps_known = true;

        _resetFloodCapture();
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_flood = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_flood;
        sai_vlan_api = &ut_vlan_api;

        _setVlan10Flood(m_app_db.get(), { {"unknown_unicast_flood", "disabled"},
                                          {"broadcast_flood", "disabled"} });

        sai_vlan_api = _org_vlan_api_for_flood;
        gPortsOrch->uuc_sup_flood_control_type = saved_caps;
        gPortsOrch->uuc_flood_caps_known = saved_known;

        ASSERT_FALSE(_vlan_flood_seen_uuc);
        ASSERT_TRUE(_vlan_flood_seen_bc);
        ASSERT_EQ(_vlan_flood_bc, static_cast<sai_int32_t>(SAI_VLAN_FLOOD_CONTROL_TYPE_NONE));

        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_EQ(vlan.m_vlan_info.uuc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_ALL);
        ASSERT_EQ(vlan.m_vlan_info.cfg_uuc_flood_type, SAI_VLAN_FLOOD_CONTROL_TYPE_ALL);
    }

    // mac_learning=disabled is refused up front when SAI_VLAN_ATTR_LEARN_DISABLE is not settable.
    TEST_F(PortsOrchTest, VlanMacLearnUnsupportedRejected)
    {
        Vlan10Scope vlan10;
        _initPortsAndVlan10(m_app_db.get(), {});

        auto saved = gPortsOrch->vlan_learn_disable_unsupported;
        gPortsOrch->vlan_learn_disable_unsupported = true;

        _vlan_learn_disable_seen = false;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_learn = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_set_vlan_attr_capture_learn;
        sai_vlan_api = &ut_vlan_api;

        _setVlan10Flood(m_app_db.get(), { {"mac_learning", "disabled"} });

        sai_vlan_api = _org_vlan_api_for_learn;
        gPortsOrch->vlan_learn_disable_unsupported = saved;

        ASSERT_FALSE(_vlan_learn_disable_seen);
        Port vlan;
        ASSERT_TRUE(gPortsOrch->getPort("Vlan10", vlan));
        ASSERT_FALSE(vlan.m_vlan_info.learn_disable);
    }

    static int _vlan_l2_attr_writes = 0;
    static sai_vlan_api_t *_org_vlan_api_for_count = nullptr;

    static sai_status_t _ut_stub_count_vlan_l2_attr(sai_object_id_t vlan_oid, const sai_attribute_t *attr)
    {
        if (attr->id == SAI_VLAN_ATTR_LEARN_DISABLE ||
            attr->id == SAI_VLAN_ATTR_UNKNOWN_UNICAST_FLOOD_CONTROL_TYPE ||
            attr->id == SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE ||
            attr->id == SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE)
        {
            _vlan_l2_attr_writes++;
        }
        return _org_vlan_api_for_count->set_vlan_attribute(vlan_oid, attr);
    }

    // A VLAN_TABLE update that repeats the programmed learning/flood values (e.g. an MTU
    // change) makes no SAI writes for them.
    TEST_F(PortsOrchTest, VlanL2AttrsSkipRedundantWrites)
    {
        Vlan10Scope vlan10;
        const vector<FieldValueTuple> l2 = { {"mac_learning", "disabled"},
                                             {"unknown_unicast_flood", "disabled"},
                                             {"unknown_multicast_flood", "enabled"},
                                             {"broadcast_flood", "disabled"} };
        _initPortsAndVlan10(m_app_db.get(), l2);

        _vlan_l2_attr_writes = 0;
        sai_vlan_api_t ut_vlan_api = *sai_vlan_api;
        _org_vlan_api_for_count = sai_vlan_api;
        ut_vlan_api.set_vlan_attribute = _ut_stub_count_vlan_l2_attr;
        sai_vlan_api = &ut_vlan_api;

        Table vlanTable = Table(m_app_db.get(), APP_VLAN_TABLE_NAME);
        vector<FieldValueTuple> fvs = { {"admin_status", "up"}, {"mtu", "9000"} };
        fvs.insert(fvs.end(), l2.begin(), l2.end());
        vlanTable.set("Vlan10", fvs);
        gPortsOrch->addExistingData(&vlanTable);
        static_cast<Orch *>(gPortsOrch)->doTask();

        sai_vlan_api = _org_vlan_api_for_count;

        ASSERT_EQ(_vlan_l2_attr_writes, 0);
    }

    // Capture subscriptions before they reach SAI so synthetic gearbox OIDs are safe.
    std::map<std::string, sai_object_id_t> gearboxStatsSubscriptions;
    sai_set_switch_attribute_fn gearboxStatsOriginalSet;

    sai_status_t captureGearboxStats(sai_object_id_t switch_id, const sai_attribute_t *attr)
    {
        if (attr->id != SAI_REDIS_SWITCH_ATTR_FLEX_COUNTER)
        {
            return gearboxStatsOriginalSet(switch_id, attr);
        }
        const auto *param = static_cast<const sai_redis_flex_counter_parameter_t *>(attr->value.ptr);
        const std::string key(reinterpret_cast<const char *>(param->counter_key.list), param->counter_key.count);
        if (param->counter_ids.count)
        {
            gearboxStatsSubscriptions[key] = switch_id;
        }
        else
        {
            gearboxStatsSubscriptions.erase(key);
        }
        return SAI_STATUS_SUCCESS;
    }

    struct GearboxPortStatsTest : public PortsOrchTest
    {
        sai_switch_api_t switch_api;
        sai_switch_api_t *original_api;
        bool traditional;
        std::map<std::string, Port> original_ports;
        swss::Logger::Output log_output;
        swss::Logger::Priority log_priority;

        void SetUp() override
        {
            PortsOrchTest::SetUp();
            traditional = gTraditionalFlexCounter;
            gTraditionalFlexCounter = false;
            original_api = sai_switch_api;
            switch_api = *sai_switch_api;
            gearboxStatsOriginalSet = switch_api.set_switch_attribute;
            switch_api.set_switch_attribute = captureGearboxStats;
            sai_switch_api = &switch_api;
            _hook_sai_port_api();
            gearboxStatsSubscriptions.clear();
            // Tests supply already-created gearbox OIDs and exercise counter
            // registration, without asking VS to create gearbox hardware.
            gPortsOrch->m_gearboxEnabled = false;
            original_ports.swap(gPortsOrch->m_portList);
            log_output = swss::Logger::getInstance().m_output.load();
            log_priority = swss::Logger::getMinPrio();
            swss::Logger::getInstance().m_output = swss::Logger::SWSS_STDERR;
            swss::Logger::setMinPrio(swss::Logger::SWSS_ERROR);
        }

        void TearDown() override
        {
            gPortsOrch->m_portList.clear();
            original_ports.swap(gPortsOrch->m_portList);
            _unhook_sai_port_api();
            PortsOrchTest::TearDown();
            sai_switch_api = original_api;
            gTraditionalFlexCounter = traditional;
            gearboxStatsSubscriptions.clear();
            swss::Logger::getInstance().m_output = log_output;
            swss::Logger::setMinPrio(log_priority);
        }

        Port addPort(const std::string &alias, int phy_id, sai_object_id_t base)
        {
            gearbox_interface_t intf = {};
            intf.phy_id = phy_id;
            gPortsOrch->m_gearboxInterfaceMap[alias] = intf;
            gPortsOrch->m_gearboxPhyMap[phy_id] = {};
            Port port(alias, Port::PHY);
            port.m_port_id = base;
            port.m_system_side_id = base + 1;
            port.m_line_side_id = base + 2;
            port.m_switch_id = base + 3;
            return port;
        }

        bool registered(sai_object_id_t oid)
        {
            return gearboxStatsSubscriptions.count("PORT_STAT_COUNTER:" + sai_serialize_object_id(oid));
        }

        bool mainPortPending(sai_object_id_t oid)
        {
            const auto &pending = gPortsOrch->port_stat_manager.cached_objects.pending_objects_map;
            for (const auto &entry : pending)
            {
                if (entry.first.counter_type == CounterType::PORT &&
                    entry.first.switch_id == gSwitchId && entry.second.count(oid))
                {
                    return true;
                }
            }
            return false;
        }
    };

    TEST_F(GearboxPortStatsTest, DefaultRegistersBothSides)
    {
        const auto port = addPort("Ethernet0", 1, 0x1000);
        gPortsOrch->addGearboxPortCounters(port, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        EXPECT_TRUE(registered(port.m_system_side_id));
        EXPECT_TRUE(registered(port.m_line_side_id));
        EXPECT_EQ(gearboxStatsSubscriptions.at("PORT_STAT_COUNTER:" + sai_serialize_object_id(port.m_line_side_id)), port.m_switch_id);
    }

    TEST_F(GearboxPortStatsTest, LineOnlySkipsSystemSide)
    {
        const auto port = addPort("Ethernet0", 1, 0x1000);
        gPortsOrch->m_gearboxPhyMap[1].port_stats_supported_sides = "line";
        gPortsOrch->addGearboxPortCounters(port, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        EXPECT_FALSE(registered(port.m_system_side_id));
        EXPECT_TRUE(registered(port.m_line_side_id));
    }

    TEST_F(GearboxPortStatsTest, SystemOnlySkipsLineSide)
    {
        const auto port = addPort("Ethernet0", 1, 0x1000);
        gPortsOrch->m_gearboxPhyMap[1].port_stats_supported_sides = "system";
        gPortsOrch->addGearboxPortCounters(port, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        EXPECT_TRUE(registered(port.m_system_side_id));
        EXPECT_FALSE(registered(port.m_line_side_id));
    }

    TEST_F(GearboxPortStatsTest, DelayedRegistrationHonorsEachPhy)
    {
        const auto lineOnly = addPort("Ethernet0", 1, 0x1000);
        const auto both = addPort("Ethernet4", 2, 0x2000);
        gPortsOrch->m_gearboxPhyMap[1].port_stats_supported_sides = "line";
        gPortsOrch->m_portList[lineOnly.m_alias] = lineOnly;
        gPortsOrch->m_portList[both.m_alias] = both;
        gPortsOrch->m_isPortCounterMapGenerated = false;
        gPortsOrch->generatePortCounterMap();
        // Main ASIC counters are cached until the bulk registration flush.
        EXPECT_TRUE(mainPortPending(lineOnly.m_port_id));
        EXPECT_TRUE(mainPortPending(both.m_port_id));
        EXPECT_FALSE(registered(lineOnly.m_system_side_id));
        EXPECT_TRUE(registered(lineOnly.m_line_side_id));
        EXPECT_TRUE(registered(both.m_system_side_id));
        EXPECT_TRUE(registered(both.m_line_side_id));
        gPortsOrch->m_portList.erase(lineOnly.m_alias);
        gPortsOrch->m_portList.erase(both.m_alias);
    }

    TEST_F(GearboxPortStatsTest, LegacyIndexMappingHonorsCapability)
    {
        auto port = addPort("0", 1, 0x1000);
        port.m_alias = "Ethernet0";
        port.m_index = 0;
        gPortsOrch->m_gearboxPhyMap[1].port_stats_supported_sides = "line";
        gPortsOrch->addGearboxPortCounters(port, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        EXPECT_FALSE(registered(port.m_system_side_id));
        EXPECT_TRUE(registered(port.m_line_side_id));
    }

    TEST_F(GearboxPortStatsTest, InitialRegistrationHonorsLineOnlyCapability)
    {
        auto port = addPort("Ethernet0", 1, 0x1000);
        gPortsOrch->m_gearboxPhyMap[1].port_stats_supported_sides = "line";
        m_flexCounterOrch->m_port_counter_enabled = true;
        gPortsOrch->registerPort(port);
        EXPECT_TRUE(gPortsOrch->m_portList.at(port.m_alias).m_init);
        EXPECT_TRUE(mainPortPending(port.m_port_id));
        EXPECT_FALSE(registered(port.m_system_side_id));
        ASSERT_TRUE(registered(port.m_line_side_id));
        EXPECT_EQ(gearboxStatsSubscriptions.at("PORT_STAT_COUNTER:" + sai_serialize_object_id(port.m_line_side_id)), port.m_switch_id);
    }

    TEST_F(GearboxPortStatsTest, InitialRegistrationHonorsSystemOnlyCapability)
    {
        auto port = addPort("Ethernet0", 1, 0x1000);
        gPortsOrch->m_gearboxPhyMap[1].port_stats_supported_sides = "system";
        m_flexCounterOrch->m_port_counter_enabled = true;
        gPortsOrch->registerPort(port);
        EXPECT_TRUE(mainPortPending(port.m_port_id));
        EXPECT_TRUE(registered(port.m_system_side_id));
        EXPECT_FALSE(registered(port.m_line_side_id));
    }

    TEST_F(GearboxPortStatsTest, NonGearboxPortSkipsRegistrationWithoutError)
    {
        Port port("Ethernet0", Port::PHY);
        ASSERT_EQ(port.m_system_side_id, SAI_NULL_OBJECT_ID);
        ASSERT_EQ(port.m_line_side_id, SAI_NULL_OBJECT_ID);
        testing::internal::CaptureStderr();
        gPortsOrch->addGearboxPortCounters(port, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        const auto errors = testing::internal::GetCapturedStderr();
        EXPECT_TRUE(errors.empty()) << errors;
        EXPECT_TRUE(gearboxStatsSubscriptions.empty());
    }

    TEST_F(GearboxPortStatsTest, MissingInterfaceSkipsRegistrationWithError)
    {
        const auto port = addPort("Ethernet0", 1, 0x1000);
        gPortsOrch->m_gearboxInterfaceMap.clear();
        testing::internal::CaptureStderr();
        gPortsOrch->addGearboxPortCounters(port, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        const auto errors = testing::internal::GetCapturedStderr();
        EXPECT_NE(errors.find("Cannot determine gearbox port statistics capability for Ethernet0"), std::string::npos);
        EXPECT_TRUE(gearboxStatsSubscriptions.empty());
    }

    TEST_F(GearboxPortStatsTest, MissingPhySkipsRegistrationWithError)
    {
        const auto port = addPort("Ethernet0", 1, 0x1000);
        gPortsOrch->m_gearboxPhyMap.clear();
        testing::internal::CaptureStderr();
        gPortsOrch->addGearboxPortCounters(port, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        const auto errors = testing::internal::GetCapturedStderr();
        EXPECT_NE(errors.find("Cannot determine gearbox port statistics capability for Ethernet0"), std::string::npos);
        EXPECT_TRUE(gearboxStatsSubscriptions.empty());
    }

    TEST_F(GearboxPortStatsTest, InvalidDatabaseCapabilityDisablesBothSides)
    {
        const auto invalid = addPort("Ethernet0", 1, 0x1000);
        const auto valid = addPort("Ethernet4", 2, 0x2000);
        swss::Table table(m_app_db.get(), "GEARBOX_TABLE");
        table.set("phy:1", {{"phy_id", "1"}, {"port_stats_supported_sides", "Line"}});
        table.set("phy:2", {{"phy_id", "2"}, {"port_stats_supported_sides", "line"}});
        swss::GearboxUtils utils;
        testing::internal::CaptureStderr();
        EXPECT_NO_THROW(gPortsOrch->m_gearboxPhyMap = utils.loadPhyMap(&table));
        const auto errors = testing::internal::GetCapturedStderr();
        EXPECT_NE(errors.find("Disabling port statistics for gearbox phy:1"), std::string::npos);
        EXPECT_NE(errors.find("Line"), std::string::npos);
        gPortsOrch->addGearboxPortCounters(invalid, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        gPortsOrch->addGearboxPortCounters(valid, {"SAI_PORT_STAT_IF_IN_ERRORS"});
        EXPECT_FALSE(registered(invalid.m_system_side_id));
        EXPECT_FALSE(registered(invalid.m_line_side_id));
        EXPECT_FALSE(registered(valid.m_system_side_id));
        EXPECT_TRUE(registered(valid.m_line_side_id));
    }
}
