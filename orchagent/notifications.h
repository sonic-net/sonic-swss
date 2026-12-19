#pragma once

extern "C" {
#include "sai.h"
#include "saiextensions.h"
}

#include <cstdint>
#include <string>

#include "dbconnector.h"
#include "notificationconsumer.h"

/*
 * Create the NotificationConsumer an orch uses for SAI switch notifications
 * on the "NOTIFICATIONS" channel.
 *
 *   - ZMQ mode: an in-process consumer.  libsairedis delivers notifications on
 *     its own thread, and the on_* callbacks below push them into the consumer
 *     with NotificationConsumer::enqueue().  db is not used.
 *   - Otherwise: the usual Redis-subscribed consumer on db.
 *
 * Either way the orch wraps the result in a Notifier and handles it in
 * doTask(NotificationConsumer&).
 *
 * An in-process consumer removes itself from the op registry when it is
 * deleted, so the owner does not need to unregister it.
 */
swss::NotificationConsumer *createSaiNotificationConsumer(
    swss::DBConnector *db,
    swss::NotificationQueuePolicy policy = swss::NotificationQueuePolicy::Fifo);

/*
 * Route SAI notifications with this op to the given consumer.  Does nothing
 * for Redis-subscribed consumers, so orchs can call it unconditionally.
 * Registering an op again replaces the earlier consumer and logs a warning.
 */
void registerSaiNotificationConsumer(const std::string &op, swss::NotificationConsumer *consumer);

/*
 * Stop routing SAI notifications to the consumer, for every op it was
 * registered for.  Returns after any dispatch that is using the consumer has
 * finished, so the caller can delete it afterwards.  Does nothing if the
 * consumer is not registered.
 *
 * Consumers from createSaiNotificationConsumer() call this when they are
 * deleted, so orchs normally do not call it themselves.
 */
void unregisterSaiNotificationConsumer(swss::NotificationConsumer *consumer);

/*
 * Deliver a serialized SAI notification from a libsairedis callback thread
 * (ZMQ mode) into the in-process consumer registered for op.  sdata is the
 * sai_serialize_*_ntf() payload.
 *
 * If no consumer is registered for op, the notification is dropped: it is
 * counted (see getUnregisteredSaiNotificationDropCount()) and logged at a limited
 * rate.  It is not published to Redis, because no orchagent consumer in ZMQ
 * mode reads it from there.
 */
void dispatchSaiNotification(const std::string &op, const std::string &sdata);

/*
 * Number of notifications for op that dispatchSaiNotification() dropped
 * because no consumer was registered for it.
 */
uint64_t getUnregisteredSaiNotificationDropCount(const std::string &op);

/*
 * Wake registered in-process consumers that still hold queued entries.  Call
 * when a condition that doTask() gates on (e.g. PortsOrch::allPortsReady())
 * becomes true, so entries queued before it are not left waiting for the next
 * notification.
 */
void wakeSaiNotificationConsumers();

void on_fdb_event(uint32_t count, sai_fdb_event_notification_data_t *data);
void on_port_state_change(uint32_t count, sai_port_oper_status_notification_t *data);
void on_bfd_session_state_change(uint32_t count, sai_bfd_session_state_notification_t *data);
void on_queue_pfc_deadlock(uint32_t count, sai_queue_deadlock_notification_data_t *data);

void on_twamp_session_event(uint32_t count, sai_twamp_session_event_notification_data_t *data);
void on_ha_set_event(uint32_t count, sai_ha_set_event_data_t *data);
void on_ha_scope_event(uint32_t count, sai_ha_scope_event_data_t *data);
void on_flow_bulk_get_session_event(sai_object_id_t flow_bulk_session_id, uint32_t count, sai_flow_bulk_get_session_event_data_t *data);

// The function prototype information can be found here:
//      https://github.com/sonic-net/sonic-sairedis/blob/master/meta/NotificationSwitchShutdownRequest.cpp#L49
void on_switch_shutdown_request(sai_object_id_t switch_id);

void on_port_host_tx_ready(sai_object_id_t switch_id, sai_object_id_t port_id, sai_port_host_tx_ready_status_t m_portHostTxReadyStatus);

void on_switch_asic_sdk_health_event(sai_object_id_t switch_id,
                                     sai_switch_asic_sdk_health_severity_t severity,
                                     sai_timespec_t timestamp,
                                     sai_switch_asic_sdk_health_category_t category,
                                     sai_switch_health_data_t data,
                                     const sai_u8_list_t description);

void on_tam_tel_type_config_change(sai_object_id_t tam_tel_id);

void on_switch_macsec_post_status_notify(sai_object_id_t switch_id,
                                         sai_switch_macsec_post_status_t switch_macsec_post_status);
void on_macsec_post_status_notify(sai_object_id_t macsec_id,
                                  sai_macsec_post_status_t macsec_post_status);
