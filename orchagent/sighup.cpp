#include <stdlib.h>

#include "logger.h"
#include "recorder.h"
#include "sighup.h"

using namespace swss;

void sighup_handler(int signo)
{
    /*
     * Don't do any logging since they are using mutexes.
     */
    Recorder::Instance().retry.setRotate(true);
    Recorder::Instance().swss.setRotate(true);
    Recorder::Instance().sairedis.setRotate(true);
    Recorder::Instance().respub.setRotate(true);
}

void setupSighupHandler(SignalInstaller installer)
{
    /* Construct the singleton here, not in the signal handler (not async-signal-safe). */
    Recorder::Instance();

    if (installer(SIGHUP, sighup_handler) == SIG_ERR)
    {
        SWSS_LOG_ERROR("failed to setup SIGHUP action");
        exit(1);
    }
}
