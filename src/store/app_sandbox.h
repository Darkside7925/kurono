#pragma once
#include <stdint.h>

struct Process;

namespace AppSandbox {

static const int MAX = 16;
static const int LAYERS = 3;
static const int PATH = 96;

struct Profile {
    volatile uint8_t used;
    uint8_t  sealed;
    uint8_t  nlayers;
    uint8_t  pad;
    char     layer[LAYERS][PATH];
    char     home[PATH];          // sealed: what /home/user becomes
    // evidence, written by the hooks (any cpu), read by the trial runner
    volatile uint64_t created_ms;
    volatile uint64_t window_ms;  // first toplevel window, 0 = none yet
    volatile uint32_t windows;
    volatile uint32_t faults;
    volatile uint64_t fault_rip;
    volatile uint32_t enosys;     // count
    volatile int32_t  enosys_nr[4];   // the first distinct numbers
    volatile uint32_t processes;  // spawned + forked into it
};

// make a profile. layers: nullptr-terminated list (at most LAYERS). home may be nullptr
// when not sealed. returns the id (1..MAX-1) or -1 when the table is full.
int  Create(const char* const* layers, const char* home, bool sealed);
// forget a profile. Call it once its processes are gone. A process that still
// carries the id keeps it, but the id resolves to nothing: no layers, and sealed
// paths stay sealed.
void Release(int id);
const Profile* Get(int id);

// spawn binding: call Bind(proc, id) before Userspace::SpawnDetached(proc, ...);
// SpawnDetached calls TakeSpawn(proc) to learn the id for the new slot.
void Bind(Process* proc, int id);
int  TakeSpawn(Process* proc);

// hooks (cheap; id 0 returns at once)
// path: absolute linux path (already cwd-joined). true = out holds the kvfs path to use.
// sysmap: how the plain linux table maps abs (no profile); with it, a name no layer and
// no system file has is made in the top layer when its directory is there.
typedef void (*SysPath)(const char* abs, char* out, int max);
bool Resolve(int id, const char* abs, char* out, int max, SysPath sysmap = nullptr);
void NoteWindow(int id);
void NoteFault(int id, uint64_t rip);
void NoteEnosys(int id, int nr);
void NoteProcess(int id);

void SetOverlay(bool on);   // kurono.store.sandbox=0 -> false
bool Overlay();

}  // namespace AppSandbox

// the per-slot profile id (linux_syscall.cpp). lookups by the current linux process.
int  AppSandboxSlotProfile(int slot);
int  AppSandboxCurrentProfile();
int  AppSandboxProfileOfTask(Process* task);
int  AppSandboxProfileOfLpid(uint32_t lpid);
