#pragma once
#include "../kernel/types.h"

// kurono os: kupdate and ksecurity, two small in-kernel service daemons managed by kinit. the daemons
// run as their own kernel processes, so they never block the gui. they wrap functionality the kernel
// already has. kupdate asks the package manager how many updates are pending
// (PackageManager::GetPendingUpdateCount) and publishes the count.

namespace KUpdate {
void Init();                 // spawn the update-checker kernel-process
bool IsHealthy();            // for kinit's health probe
int  PendingCount();         // last observed pending-update count
int  Cmd(void* sh, int argc, const char** argv, char* out, int mx);
void RegisterShellCommands(void* shell);
}

namespace KSecurity {
void Init();                 // spawn the policy-watch kernel-process
void SetFullTest(bool on);   // test boots: run the full self-tests once, 10 s in
bool IsHealthy();            // false if the last policy self-test failed
int  Cmd(void* sh, int argc, const char** argv, char* out, int mx);
void RegisterShellCommands(void* shell);
}

// end of file.
