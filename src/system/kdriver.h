// kos driver: one driver table and restart command for kld containers and the
// machine's native drivers (see `kos driver list|log|restart`).
#pragma once
#include "../kernel/types.h"

namespace KDriver {

// argv[0]="kos", argv[1]="driver". returns the shell exit status (0 ok, 1 failed,
// 2 usage / unknown driver, 3 refused, 4 no such device).
int Command(int argc, const char** argv, char* out, int mx);

// Settings > Devices and the touchpad page: the same table/restart the command
// uses. info keys are kdriver.N.* (name, plain, family, device, state, reason).
int  InfoCount();
bool InfoAt(int i, char* plain, int pcap, char* family, int fcap, char* device, int dcap,
            char* state, int scap, char* reason, int rcap, bool* restartable);
bool RestartByIndex(int i, bool force, char* out, int mx, int* status);

// Settings buttons: one restart at a time on a worker process; the page reads
// busy and the last result while it redraws.
bool RequestRestart(const char* name, bool force);
bool Busy();
void LastResult(int* status, char* msg, int cap, char* name, int ncap);

// for the Settings service: turn a restart result into words and a state.
void LogLine(const char* what);

}  // namespace KDriver
// end of file.
