// kld supervisor: restarts a kld container that crashed or hung (kurono.kld.sup=1,
// off by default). state lives in its own tables keyed by address space, never in
// struct Process.
#pragma once
#include <stdint.h>

namespace KldSupervisor {

// parse kurono.kld.sup=1 and kurono.faultinject=kld:<family>:<segv|hang>.
void BootInit(const char* boot_cmdline);
bool Enabled();
// the default wi-fi and touchpad containers are supervised without the flag
void SetEnabled(bool on);
// kurono.kld.sup=0 was given on this boot; explicit off wins over defaults.
bool DisabledByBoot();
// called after every container run; gave_up once the restarts are spent
typedef void (*ExitHook)(const char* family, bool gave_up, int rc);
void SetExitHook(ExitHook hook);
// the job row behind a supervised container: its pid while it runs, StopLate, a family
// that must not be started again after an exit, and that it stopped for good.
typedef void (*PidHook)(const char* family, uint32_t pid);
typedef bool (*StopHook)(const char* family);
typedef bool (*NoRestartHook)(const char* family, int rc);
typedef void (*GoneHook)(const char* family);
void SetJobHooks(PidHook pid, StopHook stop, NoRestartHook no_restart, GoneHook gone);

// `kld reload <family>`: stop the running instance and load the image at the
// family's path again (a new binary dropped there first), with no reboot and
// no crash accounting. -1 = supervisor off, -2 = family not running.
// one that gave up or was stopped starts again.
int RequestReload(const char* family);
// the container is not running, but this start had it and RequestReload brings it back
bool Parked(const char* family);
// `kos driver restart`: force kills the container at once instead of asking it to end, and
// resets its device before the next start.
int RequestReloadEx(const char* family, bool force);
// everything the driver table and `kos driver list` need about a supervised family.
struct FamilyInfo {
    bool known;      // this run has a supervisor slot for the family
    bool running;
    bool parked;
    bool hanging;    // killed or being killed because it stopped answering
    bool gave_up;
    bool stopped;    // stopped for good or ended cleanly
    bool off;        // switched off or disabled
    uint32_t starts; // container starts in this run
    uint32_t hangs;
    uint32_t pid;
    uint32_t last_rc;
    uint64_t since_ms;   // when the state last changed
    char reason[96];     // last reason in words
};
bool Info(const char* family, FamilyInfo* out);
// what a family is to be started with right now. asked twice a second, also while nothing runs:
// another argument starts the container again with it, *stop ends it, and a stopped or given up
// one starts as soon as the answer changes. for a switch in settings.
typedef const char* (*WantHook)(const char* family, const char* arg, bool* stop);
void SetWantHook(WantHook hook);
uint32_t ReloadCount(const char* family);
bool Running(const char* family);

// sleep to ram: stop every container and start none until Hold(false). false when one is
// still there after max_ms.
bool Hold(bool on, uint32_t max_ms);
// restart or power off: start nothing more, and an exit is no crash
void Ending(bool on);

// KLD_OP_HEARTBEAT from a container: remember when it was last alive.
void Heartbeat(uint64_t address_space);

// load and run the family's container under supervision. never returns.
[[noreturn]] void Run(const char* family, const char* path, const char* arg = nullptr, uint32_t pin = 0xFFFFFFFFu);

// KLD_FAULTINJECT value for a family (non-supervisor btusb loop uses it)
const char* FaultInjectEnv(const char* family);

}  // namespace KldSupervisor

// end of file.
