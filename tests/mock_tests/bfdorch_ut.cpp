#include <gtest/gtest.h>

// Include orch.h and observer.h first so that the private -> public hack below
// only applies to bfdorch.h.
#include "orch.h"
#include "observer.h"
#define private public
#include "bfdorch.h"
#undef private

#include "ut_helper.h"
#include "mock_orchagent_main.h"
#include "mock_table.h"
#include "notifications_orch_test_helper.h"
#include "sai_serialize.h"
#include "schema.h"
#include "table.h"

namespace bfdorch_ut
{
    using namespace std;
    using namespace swss;

    class BfdOrchZmqNotificationTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            ::testing_db::reset();
        }
    };

    /*
     * ZMQ mode: bfd_session_state_change reaches BfdOrch through its in-process
     * consumer, fed by on_bfd_session_state_change(), and the new session state
     * is written to STATE_DB.  BfdOrch is constructed while the mode is set,
     * because that is when its consumer type is chosen.
     *
     * The session is put in BfdOrch's session lookup directly instead of being
     * created through create_bfd_session(), which needs a BFD SAI.
     */
    TEST_F(BfdOrchZmqNotificationTest, SessionStateChangeDeliveredInProcess)
    {
        notifications_orch_test::ScopedZmqMode zmqMode;

        DBConnector appDb("APPL_DB", 0);
        DBConnector stateDb("STATE_DB", 0);
        BfdOrch bfdOrch(&appDb, APP_BFD_SESSION_TABLE_NAME,
                        TableConnector(&stateDb, STATE_BFD_SESSION_TABLE_NAME));

        auto *consumer = notifications_orch_test::getNotifierConsumer(&bfdOrch, "BFD_STATE_NOTIFICATIONS");
        ASSERT_NE(consumer, nullptr);
        ASSERT_TRUE(consumer->isInProcessDelivery());

        const sai_object_id_t sessionId = 0x3b00000000000001;
        const string peer = "default:default:10.0.0.2";
        bfdOrch.bfd_session_lookup[sessionId] = { peer, SAI_BFD_SESSION_STATE_DOWN };

        Table stateTable(&stateDb, STATE_BFD_SESSION_TABLE_NAME);
        string state;

        const vector<pair<sai_bfd_session_state_t, string>> transitions = {
            { SAI_BFD_SESSION_STATE_UP,   "Up"   },
            { SAI_BFD_SESSION_STATE_DOWN, "Down" },
            { SAI_BFD_SESSION_STATE_INIT, "Init" },
        };

        for (const auto &transition : transitions)
        {
            sai_bfd_session_state_notification_t ntf;
            memset(&ntf, 0, sizeof(ntf));
            ntf.bfd_session_id = sessionId;
            ntf.session_state = transition.first;

            on_bfd_session_state_change(1, &ntf);

            ASSERT_TRUE(consumer->hasData());
            ASSERT_TRUE(notifications_orch_test::runNotifier(&bfdOrch, "BFD_STATE_NOTIFICATIONS"));
            ASSERT_FALSE(consumer->hasData());

            ASSERT_TRUE(stateTable.hget(peer, "state", state));
            EXPECT_EQ(state, transition.second);
            EXPECT_EQ(bfdOrch.bfd_session_lookup[sessionId].state, transition.first);
        }
    }
}
