#include <signal.h>

#include <gtest/gtest.h>

#include "recorder.h"
#include "sighup.h"

using namespace swss;

namespace sighup_test
{
    static void clearRotateFlags()
    {
        Recorder::Instance().retry.setRotate(false);
        Recorder::Instance().swss.setRotate(false);
        Recorder::Instance().sairedis.setRotate(false);
        Recorder::Instance().respub.setRotate(false);
    }

    static SighupHandler failingInstaller(int, SighupHandler)
    {
        return SIG_ERR;
    }

    static void expectAllRotateFlags()
    {
        EXPECT_TRUE(Recorder::Instance().retry.isRotate());
        EXPECT_TRUE(Recorder::Instance().swss.isRotate());
        EXPECT_TRUE(Recorder::Instance().sairedis.isRotate());
        EXPECT_TRUE(Recorder::Instance().respub.isRotate());
    }

    class SighupTest : public ::testing::Test
    {
        protected:
            void SetUp() override
            {
                clearRotateFlags();
            }

            void TearDown() override
            {
                signal(SIGHUP, SIG_DFL);
                clearRotateFlags();
            }
    };

    TEST_F(SighupTest, handlerSetsAllRotateFlags)
    {
        sighup_handler(SIGHUP);

        expectAllRotateFlags();
    }

    TEST_F(SighupTest, setupInstallsHandler)
    {
        setupSighupHandler();

        // Without the handler, SIGHUP would terminate the test process
        ASSERT_EQ(raise(SIGHUP), 0);

        expectAllRotateFlags();
    }

    TEST_F(SighupTest, setupExitsWhenInstallFails)
    {
        EXPECT_EXIT(setupSighupHandler(failingInstaller), ::testing::ExitedWithCode(1), "");
    }
}
