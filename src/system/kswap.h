// kswap replaces an app or driver container while the system runs. an app's new
// file is checked, the old copy asked to close, and the new one takes its window;
// a crash brings the old one back.
#pragma once
#include <stdint.h>

namespace KSwap {

// apps (kui_launch.cpp)
bool AppPath(const char* name, char* out, int max);      // this session's replacement, if any
void AppStarted(const char* name, uint32_t pid);         // kapp loaded an instance
void AppExited(uint32_t pid, int rc);                    // and it ended
bool AppLaunchFailed(const char* name);                  // true: a swap watches this app, no in-kernel fallback
bool AppStatePath(const char* name, char* out, int max); // true when a saved state waits for this launch
void AppBootRecover(const char* name83);                 // a keep cut short: put the old pack file back

// kld containers (kld_auto.cpp, kld_supervisor.cpp, the i2chid and iwlwifi runners)
const char* DriverPath(const char* family, const char* fallback);   // the image to load
void DriverNamed(const char* family, const char* name83);   // its file on the KURONO partition
void DriverStarted(const char* family, uint32_t pid, uint64_t address_space);
bool DriverExited(const char* family);                   // true: load again at once, a swap is under way
void DriverOp(uint64_t address_space, uint32_t op);      // every broker call, for the health check
bool DriverSwapping(const char* family);
bool DriverLoadFailed(const char* family);                // the image did not load: true to try the next one

// a kernel swap (hotswap/hotswap.cpp): every program window is written down and closed the polite way, and
// opened again at its place with its state, by the next kernel or by this one when it comes back. stop() is
// asked while programs close; what it stops is opened again by SessionRestore.
bool SessionSave(bool (*stop)(), void (*waiting)(const char* app), char* why, int max);
int  SessionRestore();                                   // how many windows came back
void SessionForget();
bool Busy();
bool ProgramsBusy(bool nobody, char* why, int max);       // a window that would lose something; nothing is closed. nobody: at the pc for ten minutes

void SetTrace(bool on);                                  // kurono.swap.trace=1: saved states in the log
void GuiPump();                                          // from KuiKernel::Pump

int  Command(int argc, const char** argv, char* out, int mx);   // argv[0]="kos", argv[1]="swap"

}  // namespace KSwap

// end of file.
