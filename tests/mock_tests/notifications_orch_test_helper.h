#pragma once

/*
 * Helpers for tests that drive an orch's SAI notification consumer the way
 * orchagent does in ZMQ mode:
 *
 *   on_<op>()  ->  dispatchSaiNotification()  ->  the orch's in-process
 *   NotificationConsumer  ->  Select wakes up  ->  Notifier::execute()  ->
 *   Orch::doTask(NotificationConsumer&)
 *
 * The orch under test must be constructed while ScopedZmqMode is alive, because
 * createSaiNotificationConsumer() picks the consumer type at construction time.
 */

#include <string>

#include "notifications.h"
#include "notifier.h"
#include "orch.h"
#include "sairedis.h"
#include "select.h"

extern sai_redis_communication_mode_t gRedisCommunicationMode;

namespace notifications_orch_test
{

/* Switch the SAI redis communication mode to ZMQ_SYNC for the lifetime of the object. */
class ScopedZmqMode
{
public:
    ScopedZmqMode() : m_old(gRedisCommunicationMode)
    {
        gRedisCommunicationMode = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;
    }

    ~ScopedZmqMode()
    {
        gRedisCommunicationMode = m_old;
    }

    ScopedZmqMode(const ScopedZmqMode &) = delete;
    ScopedZmqMode &operator=(const ScopedZmqMode &) = delete;

private:
    sai_redis_communication_mode_t m_old;
};

/* The Notifier registered by the orch under executorName, or nullptr. */
inline Notifier *getNotifier(Orch *orch, const std::string &executorName)
{
    // Orch::getExecutor() is protected; getSelectables() hands out the same executors.
    for (auto *selectable : orch->getSelectables())
    {
        auto *executor = dynamic_cast<Executor *>(selectable);
        if (executor != nullptr && executor->getName() == executorName)
        {
            return dynamic_cast<Notifier *>(executor);
        }
    }
    return nullptr;
}

/* The consumer behind the Notifier registered under executorName, or nullptr. */
inline swss::NotificationConsumer *getNotifierConsumer(Orch *orch, const std::string &executorName)
{
    auto *notifier = getNotifier(orch, executorName);
    return notifier == nullptr ? nullptr : notifier->getNotificationConsumer();
}

/*
 * Do what the orchagent main loop does for one notification executor: wait for
 * its consumer in a Select, and when Select reports it ready, run the
 * executor.  Returns false when Select does not report the consumer as ready,
 * which means nothing woke the main loop.
 */
inline bool runNotifier(Orch *orch, const std::string &executorName, int timeoutMs = 1000)
{
    auto *notifier = getNotifier(orch, executorName);
    if (notifier == nullptr)
    {
        return false;
    }

    auto *consumer = notifier->getNotificationConsumer();

    swss::Select select;
    select.addSelectable(consumer);

    swss::Selectable *ready = nullptr;
    if (select.select(&ready, timeoutMs) != swss::Select::OBJECT || ready != consumer)
    {
        return false;
    }

    notifier->execute();
    return true;
}

} // namespace notifications_orch_test
