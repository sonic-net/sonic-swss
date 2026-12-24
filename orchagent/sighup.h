#pragma once

#include <signal.h>

typedef void (*SighupHandler)(int);
typedef SighupHandler (*SignalInstaller)(int, SighupHandler);

/* Sets the recorder rotate flags. Sent by logrotate after a rotate. */
void sighup_handler(int signo);

/* Constructs the Recorder singleton and installs sighup_handler. Exits on failure. */
void setupSighupHandler(SignalInstaller installer = signal);
