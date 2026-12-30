// guestctl: runs commands in the background linux guest, for the linux-side `kguest` client
// (tools/devkit/kguest.sh, /system/bin/kguest).
//
// The channel is files in the vmshare drop box (/home/user/vmshare, the one host directory a
// guest sees through the v9fs hypercall), plus one agent exec:
//   client  writes vmshare/.kx-<id>.sh
//   kernel  `vm xrun <id> <secs>` asks the guest agent to run the xrun helper
//   guest   kxfer get .kx-<id>.sh; sh -l it >o 2>e; kxfer put .kx-<id>.o/.e; exit rc
//   client  prints .kx-<id>.o to stdout, .kx-<id>.e to stderr, exits with rc
//
// Stdout and stderr stay apart. The output is binary safe with no size cap, and the command
// line needs no quoting through /dev/kshell. `vm xprep` lays kxfer (a static binary embedded
// in the kernel) and the helper into the guest once. They stay on the guest disk afterwards.
// It works with the guest images as built (the stock kurono-agent).
#pragma once
#include "../kernel/types.h"

namespace GuestCtl {

// the guest has kxfer + xrun (pushes them when missing). one line into msg.
bool Prepare(char* msg, int cap);

// run vmshare/.kx-<id>.sh. returns the guest exit code (0..255), 124 when it
// timed out (the command keeps running in the guest), 125 when the guest or
// its agent is gone.
int Run(const char* id, uint32_t timeout_s, char* msg, int cap);

// kurono.xrunsync=1 selects the blocking xrun. It holds the agent for the whole command, so
// only one kguest call runs at a time.
void SetSyncXrun(bool on);

}  // namespace GuestCtl

// end of file.
