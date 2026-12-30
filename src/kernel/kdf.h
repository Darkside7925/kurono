#pragma once
#include "types.h"

// kurono os: kdf, the kernel driver framework. kdf is the ring 0 sandbox layer of the hybrid kernel.
// The perf critical core (vmm, pmm, scheduler, compositor, nvme fast path, tcp) stays in plain ring 0.
// A kdf managed driver also runs in ring 0, with the same privilege and the same cr3. Every dma buffer
// and mmio window it gets through kdf is fenced by unmapped guard pages before and after.

namespace KDF {

constexpr int      KDF_MAX_DRIVERS   = 32;
constexpr int      KDF_NAME_LEN      = 24;
constexpr int      KDF_MAX_REGIONS   = 24;   // dma + mmio regions per driver
constexpr uint64_t KDF_PAGE_SIZE     = 4096ULL;

// the higher-half virtual window kdf carves driver regions out of. far above the
// identity map (low ~16gb) and the user canonical lower half, so a fault here is
// unambiguously a kdf guard-page hit. each driver gets a KDF_DRIVER_VA_STRIDE
// slice; guard pages are unmapped holes inside that slice.
constexpr uint64_t KDF_VA_BASE          = 0xFFFFC00000000000ULL;
constexpr uint64_t KDF_DRIVER_VA_STRIDE = 0x0000000040000000ULL;  // 1 GiB per driver

// driver lifecycle / health state tracked by kdf (mirrors kinit's view but is
// the kdf-side truth used by the crash path).
enum KDFState : uint8_t {
    KDF_UNUSED = 0,
    KDF_INIT,        // registered, init in progress
    KDF_RUNNING,     // healthy
    KDF_CRASHED,     // a guard-page fault tripped; awaiting restart
    KDF_RESTARTING,  // restart requested, re-init pending
    KDF_FAILED       // gave up after too many crashes
};

// what kind of region a driver mapping is, for the quarantine + log path.
enum KDFRegionKind : uint8_t {
    KDF_REGION_NONE = 0,
    KDF_REGION_DMA,         // AllocDMA: kdf-owned pmm frames, guard-fenced
    KDF_REGION_CONTIGUOUS,  // AllocContiguous: physically contiguous + guard-fenced
    KDF_REGION_MMIO         // MapMMIO: a device bar window, guard-fenced
};

// one fenced region. `user_va` is the address handed back to the driver (the
// first usable byte, one guard page in from region_va).
struct KDFRegion {
    KDFRegionKind kind;
    uint64_t      region_va;    // base of the whole slice incl. lead guard page
    uint64_t      user_va;      // first usable byte returned to the driver
    uint64_t      phys;         // backing physical base (== user_va's phys)
    uint64_t      bytes;        // usable size (page-rounded)
    uint64_t      total_pages;  // lead guard + payload + trail guard
    bool          quarantined;  // unmapped after a fault
};

// crash record for diagnostics + kinit.
struct KDFCrashInfo {
    char     driver[KDF_NAME_LEN];
    uint64_t fault_addr;        // cr2 at the guard fault
    uint64_t fault_rip;         // rip at the fault
    uint32_t crash_count;       // total crashes for this driver
    bool     valid;
};

// lifecycle
void Init();                    // reserve the kdf va window; called once, early

// register a driver context. `init` is the driver's (re-)init entry: kdf calls
// it on first bring-up via Start() and again after a crash. may be null for a
// driver that re-inits via kinit instead. returns a driver id >= 0, or -1.
typedef bool (*KDFInitFn)();
int  RegisterDriver(const char* name, KDFInitFn init);
int  FindDriver(const char* name);

// run a driver's init entry inside the crash sandbox. returns true if it
// initialized cleanly, false if it faulted or its init returned false.
bool Start(int driver_id);

// run op as driver_id with the crash sandbox armed. a guard-page fault inside unwinds back here
// and returns false with the region quarantined. nesting saves and restores the previous context.
typedef void (*KDFGuardedOp)(void* arg);
bool RunGuarded(int driver_id, KDFGuardedOp op, void* arg);

// resource apis the driver calls (only valid inside its init / RunGuarded)
// every allocation is fenced by an unmapped guard page on each side.
void* AllocDMA(uint64_t size);                 // page-aligned dma buffer
void* AllocContiguous(uint64_t size);          // physically-contiguous + fenced
void* MapMMIO(uint64_t paddr, uint64_t size);  // bounds-checked device bar window

// release a region previously returned by AllocDMA/AllocContiguous: unmaps its
// payload, frees its backing frames, and frees the region slot for reuse (so a
// driver that cycles scratch buffers does not exhaust KDF_MAX_REGIONS). a no-op
// for a va that is not a live kdf dma region (mmio is not freed here; it is
// reclaimed on quarantine / teardown).
void FreeDMA(void* user_va);

// translate a kdf user_va back to its backing physical address (for dma program-
// ming: prp/descriptor base). returns 0 if the va is not a live kdf region. the
// payload is physically contiguous so phys+offset is valid across the buffer.
//
uint64_t PhysOf(void* user_va);

// register a crash-isolated irq handler for `vector` (a pic irq line 0..15). the
// real handler runs inside the owning driver's sandbox, so a fault in an isr
// quarantines + reports instead of panicking.
typedef void (*KDFIrqHandler)();
bool RegisterIRQ(int driver_id, uint8_t vector, KDFIrqHandler handler);

// append a line to /kurono/var/log/drivers.log (and mirror to serial).
void LogDriver(const char* name, const char* msg);

// report a driver crash: records it, logs it, and notifies kinit so it can
// restart the driver. called by the fault path; also callable directly by a
// driver that detects an unrecoverable hardware state.
void ReportCrash(const char* name, const char* reason);

// install kinit's crash-notify callback. kdf calls it from ReportCrash with the
// crashed driver's name + reason; kinit then runs its restart/backoff policy.
// kept as a registered hook so kdf.cpp does not hard-depend on kinit (avoids an
// init-order / link cycle).
void SetCrashNotifier(void (*fn)(const char* driver, const char* reason));

// enable mirroring driver-log lines into /kurono/var/log/drivers.log. call once
// kvfs is up (kdf.Init runs before kvfs so nvme can use kdf during the mount).
//
void EnableFileLog();

// called from the page fault handler. if cr2 is in a live kdf guard page or a quarantined page,
// quarantine the region, dump registers and longjmp back to the active sandbox. returns false if
// the address is not kdf; true without a sandbox means there is nothing to unwind to.
bool HandleGuardFault(uint64_t cr2, uint64_t rip);

// status / introspection
KDFState    GetState(int driver_id);
const char* StateName(KDFState s);
int         GetDriverCount();
bool        GetCrashInfo(int driver_id, KDFCrashInfo* out);
// render a human status table (driver, state, regions, dma kib, crashes) into out.
//
int         Status(char* out, int mx);
// total bytes of dma+mmio kdf currently has fenced for a driver.
uint64_t    DriverMappedBytes(int driver_id);
// pmm-backed bytes (AllocDMA/AllocContiguous only, no mmio windows) across all
// drivers, for the boot ram census.
uint64_t    DmaBytes();

// mark a driver healthy/crashed from outside (kinit restart bookkeeping).
void        SetRunning(int driver_id);
void        SetRestarting(int driver_id);

// crash-recovery self-test (kurono.kdf.test gate; kdf_test.cpp)
// register a deliberately-faulting test driver as a supervised kinit kdf unit.
// call before KInit::Boot.
void RegisterCrashTestDriver();
// power off after the test finishes (kurono.kdf.poweroff).
void SetCrashTestPoweroff(bool v);
// run the 3 crash-recovery scenarios (sandbox unwind / kinit restart / in-bounds
// still-works) and log PASS/FAIL to serial. call from a kernel-process after the
// desktop is up so kinit's monitor is ticking.
void RunCrashRecoveryTest();

// shell integration
// register the `hwfw` command (prints KDF + UDF + IRP + KExec status tables). the
// shell pointer is opaque here to avoid a header dependency.
void RegisterShellCommands(void* shell);

}  // namespace KDF

// end of file.
