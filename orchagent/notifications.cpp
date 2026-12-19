extern "C" {
#include "sai.h"
}

#include "logger.h"
#include "notifications.h"
#include "switchorch.h"

#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

extern SwitchOrch *gSwitchOrch;
extern sai_redis_communication_mode_t gRedisCommunicationMode;

/*
 * Set by the orchagent signal handler.  Once it is set,
 * dispatchSaiNotification() returns without forwarding.  Graceful shutdown
 * exits without running destructors, so this stops new work that the main
 * loop will no longer drain.
 */
volatile sig_atomic_t gOrchShutdownRequested = 0;

#ifdef ASAN_ENABLED
#include <sanitizer/lsan_interface.h>
#endif

namespace
{

/*
 * The consumer registered for one op.  consumer is nullptr once it has been
 * unregistered.
 *
 * mutex is held while the consumer is used (enqueue(), notifyPending()) and
 * while it is unregistered or replaced.  That keeps the consumer alive for the
 * duration of a call, without holding the registry lock across it: a slow
 * enqueue() for one op does not delay dispatch for any other op.
 *
 * Lock order: gConsumerRegistryMutex, then ConsumerSlot::mutex.  Code that
 * holds a slot mutex never takes the registry mutex.
 */
struct ConsumerSlot
{
    std::mutex mutex;
    swss::NotificationConsumer *consumer = nullptr;
};

/*
 * op -> slot.  Written from orch constructors and destructors on the
 * orchagent main thread and read from the libsairedis callback thread, so
 * every access takes gConsumerRegistryMutex.  Callers copy the slot's
 * shared_ptr out under the lock and use the slot after releasing it.
 */
std::mutex gConsumerRegistryMutex;
std::unordered_map<std::string, std::shared_ptr<ConsumerSlot>> gConsumerRegistry;

/*
 * Notifications dropped because no in-process consumer was registered for the
 * op, with the time of the last log line for the op.  The count is exposed
 * through getUnregisteredSaiNotificationDropCount().
 */
struct UnregisteredOpStats
{
    uint64_t count = 0;
    std::chrono::steady_clock::time_point lastLog;
};

constexpr std::chrono::seconds kUnregisteredOpLogInterval(60);

std::mutex gUnregisteredOpMutex;
std::unordered_map<std::string, UnregisteredOpStats> gUnregisteredOps;

/*
 * Count a dropped notification and log it.  The first drop for an op is
 * logged right away, later ones at most once per kUnregisteredOpLogInterval,
 * so an op whose orch does not exist cannot flood the log from the callback
 * thread.
 */
void countUnregisteredSaiNotification(const std::string &op)
{
    uint64_t total = 0;
    bool logIt = false;

    {
        std::lock_guard<std::mutex> lock(gUnregisteredOpMutex);
        auto &stats = gUnregisteredOps[op];
        auto now = std::chrono::steady_clock::now();

        stats.count++;
        total = stats.count;
        if (stats.count == 1 || now - stats.lastLog >= kUnregisteredOpLogInterval)
        {
            stats.lastLog = now;
            logIt = true;
        }
    }

    if (logIt)
    {
        SWSS_LOG_WARN("Dropped SAI notification for op %s: no in-process consumer is registered "
                      "(%" PRIu64 " dropped for this op so far)",
                      op.c_str(), total);
    }
}

/*
 * The consumer type createSaiNotificationConsumer() hands out.  It removes
 * itself from the registry when it is destroyed, so whichever code deletes it
 * (an Executor destructor, or an orch constructor error path) can never leave
 * a dangling pointer for the callback thread.
 */
class SaiNotificationConsumer : public swss::NotificationConsumer
{
public:
    using swss::NotificationConsumer::NotificationConsumer;

    ~SaiNotificationConsumer()
    {
        if (isInProcessDelivery())
        {
            unregisterSaiNotificationConsumer(this);
        }
    }
};

} // namespace

/*
 * Hand a SAI notification to the orch that owns it.  Runs on the libsairedis
 * callback thread, in ZMQ mode only.
 *
 * The owning orch registered an in-process NotificationConsumer for the op, so
 * push straight into it; its executor runs the usual
 * doTask(NotificationConsumer&) on the orchagent main thread.
 *
 * If no consumer is registered for the op, the notification is dropped, and
 * counted and logged (rate limited).  Publishing it to Redis would reach
 * nothing: in ZMQ mode every orchagent consumer of SAI notifications is
 * in-process.  This happens for an op that arrives before its orch has
 * registered (the same notification would have been lost on the Redis
 * channel before the orch subscribed), or for an op whose orch does not
 * exist on this platform.
 */
void dispatchSaiNotification(const std::string &op, const std::string &sdata)
{
    if (gOrchShutdownRequested != 0)
    {
        return;
    }

    std::shared_ptr<ConsumerSlot> slot;

    {
        std::lock_guard<std::mutex> lock(gConsumerRegistryMutex);
        auto it = gConsumerRegistry.find(op);
        if (it != gConsumerRegistry.end())
        {
            slot = it->second;
        }
    }

    if (slot != nullptr)
    {
        // The registry lock is already released: only this op's slot is held
        // while the message is built and queued.
        std::lock_guard<std::mutex> slotLock(slot->mutex);
        if (slot->consumer != nullptr)
        {
            std::vector<swss::FieldValueTuple> values;
            slot->consumer->enqueue(op, sdata, values);
            return;
        }
    }

    countUnregisteredSaiNotification(op);
}

/*
 * Create the NotificationConsumer an orch uses to receive SAI switch
 * notifications on the "NOTIFICATIONS" channel.  The kind of consumer depends
 * on the SAI redis communication mode:
 *
 *   - ZMQ mode: an in-process consumer.  Notifications are pushed into it with
 *     NotificationConsumer::enqueue() from the SAI callbacks.  db is not used.
 *   - Any other mode: a consumer subscribed to the channel through db.
 *
 * policy selects the queue policy (Fifo or LruDedup).
 */
swss::NotificationConsumer *createSaiNotificationConsumer(swss::DBConnector *db,
                                                          swss::NotificationQueuePolicy policy)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        return new SaiNotificationConsumer("NOTIFICATIONS", policy);
    }

    if (policy == swss::NotificationQueuePolicy::Fifo)
    {
        return new SaiNotificationConsumer(db, "NOTIFICATIONS");
    }

    return new SaiNotificationConsumer(db, "NOTIFICATIONS",
                                       100,    // pri, same as the 2-arg ctor default
                                       swss::DEFAULT_NC_POP_BATCH_SIZE,
                                       policy);
}

void registerSaiNotificationConsumer(const std::string &op, swss::NotificationConsumer *consumer)
{
    if (consumer == nullptr || !consumer->isInProcessDelivery())
    {
        return;
    }

    std::lock_guard<std::mutex> lock(gConsumerRegistryMutex);

    auto &slot = gConsumerRegistry[op];
    if (slot == nullptr)
    {
        slot = std::make_shared<ConsumerSlot>();
    }

    // Waits for a dispatch that is still using the consumer being replaced.
    std::lock_guard<std::mutex> slotLock(slot->mutex);

    if (slot->consumer != nullptr && slot->consumer != consumer)
    {
        SWSS_LOG_WARN("In-process SAI notification consumer for op %s is replaced by a different consumer; "
                      "the earlier consumer no longer receives this op",
                      op.c_str());
    }

    slot->consumer = consumer;
    SWSS_LOG_NOTICE("Registered in-process SAI notification consumer for op %s", op.c_str());
}

void unregisterSaiNotificationConsumer(swss::NotificationConsumer *consumer)
{
    if (consumer == nullptr)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(gConsumerRegistryMutex);

    // One consumer can serve more than one op (MACsec), so check every slot.
    for (auto it = gConsumerRegistry.begin(); it != gConsumerRegistry.end();)
    {
        // Keep the slot alive until its lock is released, even though the
        // entry may be erased below.
        std::shared_ptr<ConsumerSlot> slot = it->second;

        // Waits for a dispatch that is still using the consumer.
        std::lock_guard<std::mutex> slotLock(slot->mutex);

        if (slot->consumer == consumer)
        {
            slot->consumer = nullptr;
            it = gConsumerRegistry.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void wakeSaiNotificationConsumers()
{
    std::vector<std::shared_ptr<ConsumerSlot>> slots;

    {
        std::lock_guard<std::mutex> lock(gConsumerRegistryMutex);
        slots.reserve(gConsumerRegistry.size());
        for (auto &entry : gConsumerRegistry)
        {
            slots.push_back(entry.second);
        }
    }

    for (auto &slot : slots)
    {
        std::lock_guard<std::mutex> slotLock(slot->mutex);
        if (slot->consumer != nullptr)
        {
            slot->consumer->notifyPending();
        }
    }
}

uint64_t getUnregisteredSaiNotificationDropCount(const std::string &op)
{
    std::lock_guard<std::mutex> lock(gUnregisteredOpMutex);
    auto it = gUnregisteredOps.find(op);
    return it == gUnregisteredOps.end() ? 0 : it->second.count;
}

void on_fdb_event(uint32_t count, sai_fdb_event_notification_data_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        dispatchSaiNotification("fdb_event", sai_serialize_fdb_event_ntf(count, data));
    }
}

/*
 * Don't perform DB operations within this event handler, because it runs by
 * libsairedis in a separate thread which causes concurrency issues.
 * For platforms which use zmq between orchagent and syncd, it is an acceptable
 * workaround to forward the notifications from the callback handler to the
 * owning orch's in-process NotificationConsumer, which is drained by the
 * orchagent main loop.
 */
void on_port_state_change(uint32_t count, sai_port_oper_status_notification_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        dispatchSaiNotification("port_state_change", sai_serialize_port_oper_status_ntf(count, data));
    }
}

void on_queue_pfc_deadlock(uint32_t count, sai_queue_deadlock_notification_data_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        dispatchSaiNotification(SAI_SWITCH_NOTIFICATION_NAME_QUEUE_PFC_DEADLOCK,
                                sai_serialize_queue_deadlock_ntf(count, data));
    }
}

void on_bfd_session_state_change(uint32_t count, sai_bfd_session_state_notification_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        dispatchSaiNotification("bfd_session_state_change", sai_serialize_bfd_session_state_ntf(count, data));
    }
}

void on_twamp_session_event(uint32_t count, sai_twamp_session_event_notification_data_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        dispatchSaiNotification("twamp_session_event", sai_serialize_twamp_session_event_ntf(count, data));
    }
}

void on_ha_set_event(uint32_t count, sai_ha_set_event_data_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        // Forward ha_set_event notification to be handled in dashhaorch doTask()
        dispatchSaiNotification(SAI_SWITCH_NOTIFICATION_NAME_HA_SET_EVENT,
                                sai_serialize_ha_set_event_ntf(count, data));
    }
}

void on_ha_scope_event(uint32_t count, sai_ha_scope_event_data_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        // Forward ha_scope_event notification to be handled in dashhaorch doTask()
        dispatchSaiNotification(SAI_SWITCH_NOTIFICATION_NAME_HA_SCOPE_EVENT,
                                sai_serialize_ha_scope_event_ntf(count, data));
    }
}

void on_flow_bulk_get_session_event(sai_object_id_t flow_bulk_session_id, uint32_t count, sai_flow_bulk_get_session_event_data_t *data)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        // Forward flow_bulk_get_session_event notification to be handled in orchagent doTask()
        dispatchSaiNotification(SAI_SWITCH_NOTIFICATION_NAME_FLOW_BULK_GET_SESSION_EVENT,
                                sai_serialize_flow_bulk_get_session_event_ntf(flow_bulk_session_id, count, data));
    }
}

void on_switch_shutdown_request(sai_object_id_t switch_id)
{
    SWSS_LOG_ENTER();

    /* TODO: Later a better restart story will be told here */
    SWSS_LOG_ERROR("Syncd stopped");

    if (gSwitchOrch->isFatalEventReceived())
    {
        SWSS_LOG_ERROR("Orchagent aborted due to fatal SAI error received");
        abort();
    }

    /*
        The quick_exit() is used instead of the exit() to avoid a following data race:
            * the exit() calls the destructors for global static variables (e.g.BufferOrch::m_buffer_type_maps)
            * in parallel to that, orchagent accesses the global static variables
        Since quick_exit doesn't call atexit() flows, the LSAN check is called explicitly via __lsan_do_leak_check()
    */

#ifdef ASAN_ENABLED
    __lsan_do_leak_check();
#endif

    quick_exit(EXIT_FAILURE);
}

void on_port_host_tx_ready(sai_object_id_t switch_id, sai_object_id_t port_id, sai_port_host_tx_ready_status_t m_portHostTxReadyStatus)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        dispatchSaiNotification("port_host_tx_ready",
                                sai_serialize_port_host_tx_ready_ntf(switch_id, port_id, m_portHostTxReadyStatus));
    }
}

void on_switch_asic_sdk_health_event(sai_object_id_t switch_id,
                                     sai_switch_asic_sdk_health_severity_t severity,
                                     sai_timespec_t timestamp,
                                     sai_switch_asic_sdk_health_category_t category,
                                     sai_switch_health_data_t data,
                                     const sai_u8_list_t description)
{
    gSwitchOrch->onSwitchAsicSdkHealthEvent(switch_id,
                                            severity,
                                            timestamp,
                                            category,
                                            data,
                                            description);
}

void on_tam_tel_type_config_change(sai_object_id_t tam_tel_id)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        dispatchSaiNotification(SAI_SWITCH_NOTIFICATION_NAME_TAM_TEL_TYPE_CONFIG_CHANGE,
                                sai_serialize_object_id(tam_tel_id));
    }
}

void on_switch_macsec_post_status_notify(sai_object_id_t switch_id,
                                         sai_switch_macsec_post_status_t switch_macsec_post_status)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        // Forward switch_macsec_post_status notification to be handled in macsecorch doTask()
        dispatchSaiNotification("switch_macsec_post_status",
                                sai_serialize_switch_macsec_post_status_ntf(switch_id, switch_macsec_post_status));
    }
}

void on_macsec_post_status_notify(sai_object_id_t macsec_id,
                                  sai_macsec_post_status_t macsec_post_status)
{
    if (gRedisCommunicationMode == SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC)
    {
        // Forward macsec_post_status notification to be handled in macsecorch doTask()
        dispatchSaiNotification("macsec_post_status",
                                sai_serialize_macsec_post_status_ntf(macsec_id, macsec_post_status));
    }
}
