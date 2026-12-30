// kos controls the whole machine from a shell, so claude inside kurono can drive
// it without the gui. change commands go through the admin gate, read-only ones do not.
#pragma once
#include "../kernel/types.h"

namespace Kos {

// the shell command itself.
int Command(int argc, const char** argv, char* out, int mx);

// the boot cmdline as the loader gave it, copied early (the multiboot info is
// not kept). `kos boot cmdline` prints it with credentials redacted.
void SaveCmdline(const char* cmdline);
const char* Cmdline();
void SetShotAsync(bool on);   // kurono.shot.async=0: the gui packs the png itself

// window ops and screenshots run on the gui thread: kshell callers post a
// request and wait. the desktop's per-frame update calls this.
void ApplyPendingUi();

// true for a kos command line that changes the machine (admin gate).
// start one of the built-in apps by its `kos app launch` name. gui thread only
bool OpenByName(const char* name);

bool NeedsElevation(const char* args_after_kos);

}  // namespace Kos

// end of file.
