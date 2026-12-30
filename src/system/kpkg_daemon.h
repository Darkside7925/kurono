#pragma once
#include "../kernel/types.h"

// kurono os: kpkg-daemon, the package install and download daemon. kpkg-daemon moves the download and
// install loop into a dedicated worker. the loop is slow (large tars, slirp bound networking), and run
// inline on the calling thread it would block the desktop during a gui install. a caller queues an
// install request and returns at once.

namespace KpkgDaemon {

enum JobState : uint8_t {
    KPKG_IDLE = 0,      // no job
    KPKG_QUEUED,        // request accepted, not yet started
    KPKG_DOWNLOADING,   // worker is installing (download+extract)
    KPKG_DONE,          // finished ok
    KPKG_FAILED         // finished with an error
};

constexpr int KPKG_NAME_LEN = 32;

// what the worker runs. Settings uses all five; the shell's --daemon route uses install.
enum JobOp : uint8_t { OP_INSTALL = 0, OP_REMOVE, OP_UPDATE, OP_UPDATE_ALL, OP_SYNC };

struct JobStatus {
    JobState state;
    JobOp    op;
    char     package[KPKG_NAME_LEN];
    int      percent;          // 0..100 best-effort
    char     message[96];      // last status line
};

// start the daemon: create the request ring + spawn the worker kernel-process.
// idempotent.
void Init();

// enqueue an install request. returns true if accepted (queued), false if the
// daemon is busy with another job or the queue is full. NON-BLOCKING. the gui /
// shell calls this and returns immediately.
bool RequestInstall(const char* package);

// the same for the other package operations. package may be null for OP_UPDATE_ALL / OP_SYNC.
// force: reinstall / replace a built in copy (install) or ignore dependants (remove).
bool RequestOp(JobOp op, const char* package, bool force);

// current job status snapshot (for the gui progress bar + `kpkg-daemon status`).
//
void GetStatus(JobStatus* out);

// true once a job has been requested and the worker hasn't gone idle.
bool IsBusy();

// shell command: `kpkg-daemon status|install <pkg>`. also reachable via the
// `kpkg install --daemon <pkg>` route wired in pkgmgr.
int  Cmd(void* sh, int argc, const char** argv, char* out, int mx);
void RegisterShellCommands(void* shell);

}  // namespace KpkgDaemon

// end of file.
