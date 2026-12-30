// kurono os - the Store: install, remove and update apps inside the Linux guest Alpine (apk) or Debian
// (apt-get) guest, through the guest agent (VMHost::Exec). Everything here blocks: call from the Store
// worker only. One job at a time (Busy()). The job runs detached in the guest (a log file + an rc
// file) so Progress can be polled from another thread while it runs.
#pragma once
#include "../kernel/types.h"

namespace StoreVm {

enum Op : int { OP_NONE = 0, OP_INSTALL, OP_REMOVE, OP_UPDATE, OP_CHECK };
enum State : int {
    S_IDLE = 0,
    S_STARTING_VM,   // starting the guest / waiting for its agent
    S_PREPARING,     // refreshing package indexes
    S_DOWNLOADING,
    S_INSTALLING,    // installing / removing / upgrading (the op says which)
    S_DONE,
    S_FAILED         // reason says why
};
enum Fail : int {
    E_NONE = 0, E_NO_LINUX,     // Linux is off, no guest image, or My Linux is the selected distro
    E_VM_START,                 // the guest did not start / no agent
    E_NETWORK,                  // mirror unreachable
    E_NOT_FOUND,                // package does not exist in the repositories
    E_DISK_FULL,
    E_CONFLICT,                 // dependency / conflict / held packages
    E_TIMEOUT,
    E_BAD_NAME,                 // the package name is not a plain package name
    E_BUSY,
    E_OTHER
};

struct Progress {
    int      op;
    int      state;             // State
    int      fail;              // Fail, when state == S_FAILED
    int      pct;               // 0..100, best effort (apk gives n/m, apt phases)
    int      rc;                // the guest command's exit code, -1 not finished
    uint32_t elapsed_ms;
    uint32_t seq;               // bumps on every change: the UI redraws when it moves
    char     pkg[64];
    char     line[120];         // the latest output line ("(3/9) Installing foo")
    char     reason[160];       // S_FAILED: one readable sentence
};

// what the guest is: configured distro, whether it can start, whether it runs, free space on its /
struct Status {
    int      distro;            // StoreInstalled::D_ALPINE / D_DEBIAN, 0 = none usable
    bool     enabled;           // Linux is on in Settings
    bool     installed;         // the distro's image + kernel are on the disk (VMHost::DistroInstalled == 0)
    bool     running;
    bool     agent;
    uint64_t disk_free_bytes;   // of the guest's /, 0 when unknown (VM off)
    char     why[120];          // when distro == 0: why not
};

void GetStatus(Status* s);                       // cheap, no guest call
bool Busy();
void GetProgress(Progress* out);                 // any thread, last or current job

// start the guest when it is off (never the user's own Linux), wait up to timeout_s for its agent
bool EnsureRunning(uint32_t timeout_s, char* why, int cap);

// pkg is the distro's package name (the catalog's pkg). All of them return true on success; the
// result (and the reason) stay in GetProgress. live (optional) is also written while the job runs.
// Install adds the new window apps to the dock (like Settings > Linux "Show in dock") unless
// add_to_dock is false, and refreshes the installed list (StoreInstalled::Rescan(R_VM)).
bool Install(const char* pkg, Progress* live = nullptr, bool add_to_dock = true);
bool Remove(const char* pkg, Progress* live = nullptr);      // also takes its apps off the dock
bool Update(const char* pkg, Progress* live = nullptr);      // one package to the newest version
bool UpdateAll(Progress* live = nullptr);                    // every upgradable package

// package indexes + the upgradable list (apk version -l '<' / apt list --upgradable), applied to the
// installed list as F_UPDATE. Returns how many packages can update, -1 when the guest could not be asked.
struct Upgradable { char pkg[64]; char from[32]; char to[32]; };
int  CheckUpdates(Upgradable* out, int max);

// the dock, shared with Settings > Linux: name is the .desktop Name, exec its command
void ShowInDock(const char* name, const char* exec, bool on);
bool InDock(const char* exec);

// plain package name check: [A-Za-z0-9][A-Za-z0-9._+-]*, at most 63 chars
bool NameOk(const char* pkg);

// parsers, exposed for the self test (no guest needed)
int  ClassifyFailure(const char* log);                       // log tail -> Fail
void ParseProgressLine(const char* line, int* state, int* pct);

// kurono.storetest=vm|installed|all runs from a kernel process (SpawnKernelProcess "storetest")
void BootTest(const char* what);
void SetTestPackage(const char* pkg);   // kurono.storetest.pkg=NAME (default foot)
bool BootTestPending();
void BootTestEntry();

}  // namespace StoreVm
