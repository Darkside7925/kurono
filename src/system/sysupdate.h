// sysupdate: one click system updates (docs/developers/system-update.md). a
// signed set (KURONO.EFI plus pack files) goes into the slot that does not
// start by default, is tried once and becomes the default when its desktop
// came up; "go back" swaps the default and the previous one.
#pragma once
#include "../kernel/types.h"

namespace SysUpdate {

enum Op { OP_CHECK = 1, OP_INSTALL = 2, OP_BACK = 3 };

struct Status {
    bool busy;
    bool available;       // a newer set is offered (after a check)
    bool restart_needed;  // staged or swapped, the next start runs it
    int  pct;
    char msg[160];        // the last thing that happened, for the ui
};

// once at boot, before any KURONO root file is read: kurono.boot.slot picks
// the pack file set this kernel uses. null or "" = not started by the loader.
void SetBootSlot(const char* slot);
bool Request(Op op);              // starts a worker; false when one runs already
bool Run(Op op);                  // the same on the calling task (shell)
void GetStatus(Status* out);
// "1.2 (serial 7)" of the running set, "as installed" for set 0.
void RunningVersion(char* out, int cap);
bool CanGoBack();
void Restart();
// shell `kslot update [check]` / `kslot back`.
int  Command(bool back, bool check_only, char* out, int mx);
// test rig: kurono.sysupdate.run=check|install|back (install and back restart),
// kurono.sysupdate.pause=N stops for ever after step N (the harness then cuts
// the power). kurono.sysupdate.broken=1 (in a test build of a slot) restarts
// before the desktop counts, like a set that does not work.
void SetTestRun(const char* what);
void SetTestPause(int step);
void SetTestBroken();
void StartTestRun();

}  // namespace SysUpdate

// end of file.
