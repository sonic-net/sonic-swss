#include "gtest/gtest.h"
#include "sairedis.h"
#include "notifications.h"
#include "table.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <string>
#include <thread>
#include <vector>

extern sai_redis_communication_mode_t gRedisCommunicationMode;

namespace notifications_zmq_test
{
    using namespace std;

    class NotificationsZmqForwardingTest : public ::testing::Test
    {
    protected:
        sai_redis_communication_mode_t m_oldMode;

        void SetUp() override
        {
            m_oldMode = gRedisCommunicationMode;
            gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;
        }

        void TearDown() override
        {
            gRedisCommunicationMode = m_oldMode;
        }
    };

    TEST_F(NotificationsZmqForwardingTest, FdbEventForwarding)
    {
        sai_fdb_event_notification_data_t data;
        memset(&data, 0, sizeof(data));
        data.event_type = SAI_FDB_EVENT_LEARNED;
        data.fdb_entry.switch_id = 0x1;
        data.fdb_entry.bv_id = 0x2000;

        // Set a MAC address
        uint8_t mac[] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        memcpy(data.fdb_entry.mac_address, mac, sizeof(mac));

        data.attr_count = 0;
        data.attr = nullptr;

        // No consumer is registered for this op here, so the notification is
        // counted and dropped.  It must not crash.
        ASSERT_NO_THROW(on_fdb_event(1, &data));
    }

    TEST_F(NotificationsZmqForwardingTest, FdbEventMultipleEntries)
    {
        const int count = 3;
        sai_fdb_event_notification_data_t data[count];
        memset(data, 0, sizeof(data));

        for (int i = 0; i < count; i++)
        {
            data[i].event_type = SAI_FDB_EVENT_LEARNED;
            data[i].fdb_entry.switch_id = 0x1;
            data[i].fdb_entry.bv_id = 0x2000 + i;
            uint8_t mac[] = {0x00, 0x11, 0x22, 0x33, 0x44, (uint8_t)(0x50 + i)};
            memcpy(data[i].fdb_entry.mac_address, mac, sizeof(mac));
            data[i].attr_count = 0;
            data[i].attr = nullptr;
        }

        ASSERT_NO_THROW(on_fdb_event(count, data));
    }

    TEST_F(NotificationsZmqForwardingTest, PortStateChangeForwarding)
    {
        sai_port_oper_status_notification_t data;
        memset(&data, 0, sizeof(data));
        data.port_id = 0x100;
        data.port_state = SAI_PORT_OPER_STATUS_UP;

        ASSERT_NO_THROW(on_port_state_change(1, &data));
    }

    TEST_F(NotificationsZmqForwardingTest, PortStateChangeMultiple)
    {
        const int count = 4;
        sai_port_oper_status_notification_t data[count];
        memset(data, 0, sizeof(data));

        for (int i = 0; i < count; i++)
        {
            data[i].port_id = 0x100 + i;
            data[i].port_state = (i % 2 == 0) ? SAI_PORT_OPER_STATUS_UP : SAI_PORT_OPER_STATUS_DOWN;
        }

        ASSERT_NO_THROW(on_port_state_change(count, data));
    }

    TEST_F(NotificationsZmqForwardingTest, BfdSessionStateChangeForwarding)
    {
        sai_bfd_session_state_notification_t data;
        memset(&data, 0, sizeof(data));
        data.bfd_session_id = 0x200;
        data.session_state = SAI_BFD_SESSION_STATE_UP;

        ASSERT_NO_THROW(on_bfd_session_state_change(1, &data));
    }

    TEST_F(NotificationsZmqForwardingTest, BfdSessionStateChangeMultiple)
    {
        const int count = 2;
        sai_bfd_session_state_notification_t data[count];
        memset(data, 0, sizeof(data));

        data[0].bfd_session_id = 0x200;
        data[0].session_state = SAI_BFD_SESSION_STATE_UP;
        data[1].bfd_session_id = 0x201;
        data[1].session_state = SAI_BFD_SESSION_STATE_DOWN;

        ASSERT_NO_THROW(on_bfd_session_state_change(count, data));
    }

    TEST_F(NotificationsZmqForwardingTest, TwampSessionEventForwarding)
    {
        sai_twamp_session_event_notification_data_t data;
        memset(&data, 0, sizeof(data));
        data.twamp_session_id = 0x300;
        data.session_state = SAI_TWAMP_SESSION_STATE_ACTIVE;

        ASSERT_NO_THROW(on_twamp_session_event(1, &data));
    }

    TEST_F(NotificationsZmqForwardingTest, PortHostTxReadyForwarding)
    {
        sai_object_id_t switch_id = 0x1;
        sai_object_id_t port_id = 0x400;
        sai_port_host_tx_ready_status_t status = SAI_PORT_HOST_TX_READY_STATUS_READY;

        ASSERT_NO_THROW(on_port_host_tx_ready(switch_id, port_id, status));
    }

    TEST_F(NotificationsZmqForwardingTest, PortHostTxReadyNotReady)
    {
        sai_object_id_t switch_id = 0x1;
        sai_object_id_t port_id = 0x401;
        sai_port_host_tx_ready_status_t status = SAI_PORT_HOST_TX_READY_STATUS_NOT_READY;

        ASSERT_NO_THROW(on_port_host_tx_ready(switch_id, port_id, status));
    }

    TEST_F(NotificationsZmqForwardingTest, TamTelTypeConfigChangeForwarding)
    {
        sai_object_id_t tam_tel_id = 0x500;

        ASSERT_NO_THROW(on_tam_tel_type_config_change(tam_tel_id));
    }

    TEST_F(NotificationsZmqForwardingTest, QueuePfcDeadlockForwarding)
    {
        sai_queue_deadlock_notification_data_t data;
        memset(&data, 0, sizeof(data));
        data.queue_id = 0x600;
        data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;

        ASSERT_NO_THROW(on_queue_pfc_deadlock(1, &data));
    }

    // Verify callbacks are no-ops in non-ZMQ mode (no forwarding)
    TEST(NotificationsNonZmqTest, FdbEventNoForwardingInRedisMode)
    {
        sai_redis_communication_mode_t oldMode = gRedisCommunicationMode;
        gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;

        sai_fdb_event_notification_data_t data;
        memset(&data, 0, sizeof(data));
        data.event_type = SAI_FDB_EVENT_LEARNED;
        data.fdb_entry.switch_id = 0x1;
        data.attr_count = 0;
        data.attr = nullptr;

        // In Redis mode, callback should be a no-op (no forwarding needed)
        ASSERT_NO_THROW(on_fdb_event(1, &data));

        gRedisCommunicationMode = oldMode;
    }

    TEST(NotificationsNonZmqTest, BfdNoForwardingInRedisMode)
    {
        sai_redis_communication_mode_t oldMode = gRedisCommunicationMode;
        gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;

        sai_bfd_session_state_notification_t data;
        memset(&data, 0, sizeof(data));
        data.bfd_session_id = 0x200;
        data.session_state = SAI_BFD_SESSION_STATE_UP;

        ASSERT_NO_THROW(on_bfd_session_state_change(1, &data));

        gRedisCommunicationMode = oldMode;
    }

    TEST(NotificationsNonZmqTest, PortStateChangeNoForwardingInRedisMode)
    {
        sai_redis_communication_mode_t oldMode = gRedisCommunicationMode;
        gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;

        sai_port_oper_status_notification_t data;
        memset(&data, 0, sizeof(data));
        data.port_id = 0x100;
        data.port_state = SAI_PORT_OPER_STATUS_UP;

        ASSERT_NO_THROW(on_port_state_change(1, &data));

        gRedisCommunicationMode = oldMode;
    }

    TEST(NotificationsNonZmqTest, QueuePfcDeadlockNoForwardingInRedisMode)
    {
        sai_redis_communication_mode_t oldMode = gRedisCommunicationMode;
        gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;

        sai_queue_deadlock_notification_data_t data;
        memset(&data, 0, sizeof(data));
        data.queue_id = 0x600;
        data.event = SAI_QUEUE_PFC_DEADLOCK_EVENT_TYPE_DETECTED;

        ASSERT_NO_THROW(on_queue_pfc_deadlock(1, &data));

        gRedisCommunicationMode = oldMode;
    }

    // Repeated calls with no consumer registered: each drop is counted and the
    // log line is rate limited.
    TEST_F(NotificationsZmqForwardingTest, RepeatedFdbEventsStable)
    {
        for (int i = 0; i < 100; i++)
        {
            sai_fdb_event_notification_data_t data;
            memset(&data, 0, sizeof(data));
            data.event_type = (i % 2 == 0) ? SAI_FDB_EVENT_LEARNED : SAI_FDB_EVENT_AGED;
            data.fdb_entry.switch_id = 0x1;
            data.fdb_entry.bv_id = 0x2000;
            uint8_t mac[] = {0x00, 0x11, 0x22, 0x33, (uint8_t)(i >> 8), (uint8_t)(i & 0xff)};
            memcpy(data.fdb_entry.mac_address, mac, sizeof(mac));
            data.attr_count = 0;
            data.attr = nullptr;

            ASSERT_NO_THROW(on_fdb_event(1, &data));
        }
    }

    TEST_F(NotificationsZmqForwardingTest, RepeatedBfdEventsStable)
    {
        for (int i = 0; i < 50; i++)
        {
            sai_bfd_session_state_notification_t data;
            memset(&data, 0, sizeof(data));
            data.bfd_session_id = 0x200 + i;
            data.session_state = (i % 2 == 0) ? SAI_BFD_SESSION_STATE_UP : SAI_BFD_SESSION_STATE_DOWN;

            ASSERT_NO_THROW(on_bfd_session_state_change(1, &data));
        }
    }

    /*
     * Registry tests.  The registry is process wide, so every test uses op
     * names that no real orch registers.  A consumer removes itself from the
     * registry when it is deleted, so the tests delete the consumers they
     * create.
     */
    class NotificationsRegistryTest : public NotificationsZmqForwardingTest
    {
    protected:
        static std::deque<swss::KeyOpFieldsValuesTuple> drain(swss::NotificationConsumer *consumer)
        {
            std::deque<swss::KeyOpFieldsValuesTuple> entries;
            consumer->pops(entries);
            return entries;
        }
    };

    TEST_F(NotificationsRegistryTest, CreateConsumerIsInProcessInZmqMode)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        ASSERT_NE(consumer, nullptr);
        EXPECT_TRUE(consumer->isInProcessDelivery());
        delete consumer;
    }

    TEST_F(NotificationsRegistryTest, ForwardReachesRegisteredConsumer)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        consumer->setOpAllowList({"ut_registry_op"});
        registerSaiNotificationConsumer("ut_registry_op", consumer);

        uint64_t dropped = getUnregisteredSaiNotificationDropCount("ut_registry_op");
        dispatchSaiNotification("ut_registry_op", "payload-1");

        auto entries = drain(consumer);
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(kfvOp(entries.front()), "ut_registry_op");
        EXPECT_EQ(kfvKey(entries.front()), "payload-1");
        // A delivered notification is not counted as dropped.
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_op"), dropped);
        delete consumer;
    }

    TEST_F(NotificationsRegistryTest, ForwardKeepsOrderForFifoConsumer)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr, swss::NotificationQueuePolicy::Fifo);
        registerSaiNotificationConsumer("ut_registry_fifo_op", consumer);

        dispatchSaiNotification("ut_registry_fifo_op", "a");
        dispatchSaiNotification("ut_registry_fifo_op", "b");
        dispatchSaiNotification("ut_registry_fifo_op", "a");

        auto entries = drain(consumer);
        ASSERT_EQ(entries.size(), 3u);
        EXPECT_EQ(kfvKey(entries[0]), "a");
        EXPECT_EQ(kfvKey(entries[1]), "b");
        EXPECT_EQ(kfvKey(entries[2]), "a");
        delete consumer;
    }

    TEST_F(NotificationsRegistryTest, ForwardCollapsesDuplicatesForLruDedupConsumer)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr, swss::NotificationQueuePolicy::LruDedup);
        registerSaiNotificationConsumer("ut_registry_lru_op", consumer);

        dispatchSaiNotification("ut_registry_lru_op", "same");
        dispatchSaiNotification("ut_registry_lru_op", "same");
        dispatchSaiNotification("ut_registry_lru_op", "other");

        EXPECT_EQ(drain(consumer).size(), 2u);
        delete consumer;
    }

    TEST_F(NotificationsRegistryTest, ReregisteringOpReplacesConsumer)
    {
        auto *first = createSaiNotificationConsumer(nullptr);
        auto *second = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_replace_op", first);
        // Logs a warning: the op already has a different consumer.
        registerSaiNotificationConsumer("ut_registry_replace_op", second);

        dispatchSaiNotification("ut_registry_replace_op", "x");

        EXPECT_EQ(drain(first).size(), 0u);
        EXPECT_EQ(drain(second).size(), 1u);
        delete first;
        delete second;
    }

    TEST_F(NotificationsRegistryTest, RegisteringSameConsumerAgainKeepsDelivery)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_same_op", consumer);
        registerSaiNotificationConsumer("ut_registry_same_op", consumer);

        dispatchSaiNotification("ut_registry_same_op", "x");

        EXPECT_EQ(drain(consumer).size(), 1u);
        delete consumer;
    }

    TEST_F(NotificationsRegistryTest, UnregisteredOpIsCountedAndDropped)
    {
        // No consumer registered: the notification is counted and dropped.
        // It is not published to Redis.
        const std::string op = "ut_registry_unregistered_op";
        uint64_t before = getUnregisteredSaiNotificationDropCount(op);

        ASSERT_NO_THROW(dispatchSaiNotification(op, "x"));
        ASSERT_NO_THROW(dispatchSaiNotification(op, "y"));

        EXPECT_EQ(getUnregisteredSaiNotificationDropCount(op), before + 2);
    }

    TEST_F(NotificationsRegistryTest, UnregisteredCountIsPerOp)
    {
        uint64_t beforeA = getUnregisteredSaiNotificationDropCount("ut_registry_count_a");
        uint64_t beforeB = getUnregisteredSaiNotificationDropCount("ut_registry_count_b");

        dispatchSaiNotification("ut_registry_count_a", "x");

        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_count_a"), beforeA + 1);
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_count_b"), beforeB);
    }

    TEST_F(NotificationsRegistryTest, RegisterIgnoresNullConsumer)
    {
        ASSERT_NO_THROW(registerSaiNotificationConsumer("ut_registry_null_op", nullptr));

        uint64_t before = getUnregisteredSaiNotificationDropCount("ut_registry_null_op");
        ASSERT_NO_THROW(dispatchSaiNotification("ut_registry_null_op", "x"));
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_null_op"), before + 1);
    }

    TEST_F(NotificationsRegistryTest, UnregisterNullConsumerIsSafe)
    {
        ASSERT_NO_THROW(unregisterSaiNotificationConsumer(nullptr));
    }

    TEST_F(NotificationsRegistryTest, UnregisterStopsDelivery)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_unreg_op", consumer);
        unregisterSaiNotificationConsumer(consumer);

        uint64_t before = getUnregisteredSaiNotificationDropCount("ut_registry_unreg_op");
        dispatchSaiNotification("ut_registry_unreg_op", "x");

        EXPECT_EQ(drain(consumer).size(), 0u);
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_unreg_op"), before + 1);
        delete consumer;
    }

    TEST_F(NotificationsRegistryTest, UnregisterOfUnknownConsumerIsSafe)
    {
        auto *registered = createSaiNotificationConsumer(nullptr);
        auto *other = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_unknown_op", registered);

        ASSERT_NO_THROW(unregisterSaiNotificationConsumer(other));

        dispatchSaiNotification("ut_registry_unknown_op", "x");
        EXPECT_EQ(drain(registered).size(), 1u);
        delete other;
        delete registered;
    }

    // The registry must not keep a pointer to a consumer once its owner has
    // deleted it (the Executor destructor deletes it when an orch goes away).
    TEST_F(NotificationsRegistryTest, DeletingConsumerStopsDelivery)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_delete_op", consumer);
        delete consumer;

        uint64_t before = getUnregisteredSaiNotificationDropCount("ut_registry_delete_op");
        ASSERT_NO_THROW(dispatchSaiNotification("ut_registry_delete_op", "x"));
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_delete_op"), before + 1);
    }

    // MACsec registers one consumer for two ops.
    TEST_F(NotificationsRegistryTest, DeletingConsumerUnregistersEveryOp)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_multi_op_1", consumer);
        registerSaiNotificationConsumer("ut_registry_multi_op_2", consumer);

        dispatchSaiNotification("ut_registry_multi_op_1", "a");
        dispatchSaiNotification("ut_registry_multi_op_2", "b");
        EXPECT_EQ(drain(consumer).size(), 2u);

        delete consumer;

        uint64_t before1 = getUnregisteredSaiNotificationDropCount("ut_registry_multi_op_1");
        uint64_t before2 = getUnregisteredSaiNotificationDropCount("ut_registry_multi_op_2");
        ASSERT_NO_THROW(dispatchSaiNotification("ut_registry_multi_op_1", "a"));
        ASSERT_NO_THROW(dispatchSaiNotification("ut_registry_multi_op_2", "b"));
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_multi_op_1"), before1 + 1);
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount("ut_registry_multi_op_2"), before2 + 1);
    }

    TEST_F(NotificationsRegistryTest, DeletingConsumerKeepsOtherConsumers)
    {
        auto *first = createSaiNotificationConsumer(nullptr);
        auto *second = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_keep_op_1", first);
        registerSaiNotificationConsumer("ut_registry_keep_op_2", second);

        delete first;

        dispatchSaiNotification("ut_registry_keep_op_2", "x");
        EXPECT_EQ(drain(second).size(), 1u);
        delete second;
    }

    // Deleting a consumer that an op no longer points to must not unregister
    // the consumer that replaced it.
    TEST_F(NotificationsRegistryTest, DeletingReplacedConsumerKeepsReplacement)
    {
        auto *first = createSaiNotificationConsumer(nullptr);
        auto *second = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_replaced_op", first);
        registerSaiNotificationConsumer("ut_registry_replaced_op", second);

        delete first;

        dispatchSaiNotification("ut_registry_replaced_op", "x");
        EXPECT_EQ(drain(second).size(), 1u);
        delete second;
    }

    TEST_F(NotificationsRegistryTest, WakeConsumersWithEmptyQueuesIsSafe)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_wake_op", consumer);
        ASSERT_NO_THROW(wakeSaiNotificationConsumers());
        delete consumer;
    }

    TEST_F(NotificationsRegistryTest, WakeAfterConsumerDeletedIsSafe)
    {
        auto *consumer = createSaiNotificationConsumer(nullptr);
        registerSaiNotificationConsumer("ut_registry_wake_deleted_op", consumer);
        delete consumer;
        ASSERT_NO_THROW(wakeSaiNotificationConsumers());
    }

    // The libsairedis callback thread enqueues while the orchagent main thread
    // drains, as in a real ZMQ run.  Nothing may be lost or reordered.
    TEST_F(NotificationsRegistryTest, EnqueueFromCallbackThreadWhileMainThreadDrains)
    {
        const std::string op = "ut_registry_thread_op";
        const int total = 5000;

        auto *consumer = createSaiNotificationConsumer(nullptr, swss::NotificationQueuePolicy::Fifo);
        registerSaiNotificationConsumer(op, consumer);

        std::thread callbackThread([&]() {
            for (int i = 0; i < total; i++)
            {
                dispatchSaiNotification(op, std::to_string(i));
            }
        });

        std::vector<std::string> received;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (received.size() < static_cast<size_t>(total) && std::chrono::steady_clock::now() < deadline)
        {
            auto entries = drain(consumer);
            for (auto &entry : entries)
            {
                received.push_back(kfvKey(entry));
            }
            if (entries.empty())
            {
                std::this_thread::yield();
            }
        }

        callbackThread.join();

        // Anything admitted after the last drain above.
        for (auto &entry : drain(consumer))
        {
            received.push_back(kfvKey(entry));
        }

        ASSERT_EQ(received.size(), static_cast<size_t>(total));
        for (int i = 0; i < total; i++)
        {
            ASSERT_EQ(received[i], std::to_string(i)) << "out of order at " << i;
        }

        delete consumer;
    }

    // Two callback threads dispatch different ops at the same time.  Each op's
    // consumer receives exactly its own notifications.
    TEST_F(NotificationsRegistryTest, ConcurrentDispatchToDifferentOpsDoesNotMix)
    {
        const int total = 2000;

        auto *consumerA = createSaiNotificationConsumer(nullptr, swss::NotificationQueuePolicy::Fifo);
        auto *consumerB = createSaiNotificationConsumer(nullptr, swss::NotificationQueuePolicy::Fifo);
        registerSaiNotificationConsumer("ut_registry_concurrent_a", consumerA);
        registerSaiNotificationConsumer("ut_registry_concurrent_b", consumerB);

        std::thread threadA([&]() {
            for (int i = 0; i < total; i++)
            {
                dispatchSaiNotification("ut_registry_concurrent_a", "a" + std::to_string(i));
            }
        });
        std::thread threadB([&]() {
            for (int i = 0; i < total; i++)
            {
                dispatchSaiNotification("ut_registry_concurrent_b", "b" + std::to_string(i));
            }
        });
        threadA.join();
        threadB.join();

        std::vector<std::string> keysA;
        std::vector<std::string> keysB;
        for (;;)
        {
            auto entries = drain(consumerA);
            if (entries.empty())
            {
                break;
            }
            for (auto &entry : entries)
            {
                keysA.push_back(kfvKey(entry));
            }
        }
        for (;;)
        {
            auto entries = drain(consumerB);
            if (entries.empty())
            {
                break;
            }
            for (auto &entry : entries)
            {
                keysB.push_back(kfvKey(entry));
            }
        }

        ASSERT_EQ(keysA.size(), static_cast<size_t>(total));
        ASSERT_EQ(keysB.size(), static_cast<size_t>(total));
        for (int i = 0; i < total; i++)
        {
            ASSERT_EQ(keysA[i], "a" + std::to_string(i));
            ASSERT_EQ(keysB[i], "b" + std::to_string(i));
        }

        delete consumerA;
        delete consumerB;
    }

    // An orch can be destroyed while the callback thread is still dispatching
    // its op.  Deleting the consumer must wait for a dispatch that is using it
    // and must stop later ones from reaching it.  Run under ASAN, a freed
    // consumer being used shows up as a heap-use-after-free.
    TEST_F(NotificationsRegistryTest, DeletingConsumerWhileCallbackThreadDispatches)
    {
        const std::string op = "ut_registry_race_op";
        std::atomic<bool> stop(false);

        std::thread callbackThread([&]() {
            while (!stop.load())
            {
                dispatchSaiNotification(op, "payload");
            }
        });

        for (int i = 0; i < 300; i++)
        {
            auto *consumer = createSaiNotificationConsumer(nullptr);
            registerSaiNotificationConsumer(op, consumer);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            delete consumer;
        }

        stop.store(true);
        callbackThread.join();

        // After the last delete the op has no consumer again.
        uint64_t before = getUnregisteredSaiNotificationDropCount(op);
        dispatchSaiNotification(op, "after");
        EXPECT_EQ(getUnregisteredSaiNotificationDropCount(op), before + 1);
    }
}
