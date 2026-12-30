#pragma once
#include "types.h"

// kmemx, the kurono memory compression engine. Compresses inactive 4 KB pages across the whole OS into
// a fixed physical pool, using lz4 (see kmemx_lz4.*). A page that has not been touched for a while
// costs about 1.5-2 KB of physical ram instead of 4 KB, and the page fault that next touches it
// decompresses it.

namespace KMemX {

// pressure levels (stage 8 drives cpu budget + thresholds off these)
enum Pressure : uint8_t {
    PRESS_GREEN = 0,   // > 50% free: 1% cpu, compress oldest only
    PRESS_YELLOW,      // 30-50% free: 2% cpu, threshold 6
    PRESS_ORANGE,      // 15-30% free: 4% cpu, threshold 4, compress guests
    PRESS_RED,         // 5-15% free: 5% cpu, threshold 2, all guests compressed
    PRESS_CRITICAL     // < 5% free: emergency, compress everything safe
};

// per-page metadata (flat cache-friendly array; no pointer chasing)
// one entry per compressed page. the table is a fixed array sized at init from
// the pool size; lookups on the fault path hash (address_space, vaddr).
struct PageMeta {
    uint64_t address_space;   // owning pml4 physical (cr3) - 0 = free slot
    uint64_t vaddr;           // page-aligned virtual address in that space
    uint32_t pool_off;        // byte offset of the compressed blob in the pool
    uint16_t comp_size;       // compressed byte count (<= 4096; 4096 == stored raw)
    uint16_t flags;           // KMETA_*
    uint32_t crc32;           // crc32 of the ORIGINAL 4kb page (verified on decomp)
    uint32_t orig_pte_flags;  // the leaf pte permission/attr bits to restore
    uint32_t dedup_refs;      // shared-page reference count (>1 == deduped COW)
    uint8_t  generation;      // age at compression time (diagnostic)
    uint8_t  lock_bit;        // 1 while a fault is decompressing this entry
    uint16_t _pad;
};

constexpr uint16_t KMETA_NONE      = 0;
constexpr uint16_t KMETA_RAW       = 1 << 0;  // stored uncompressed (incompressible)
constexpr uint16_t KMETA_GUEST     = 1 << 1;  // a hypervisor ept guest page
constexpr uint16_t KMETA_DEDUP     = 1 << 2;  // merged into a shared cow blob
constexpr uint16_t KMETA_DEDUP_HEAD= 1 << 3;  // owns the shared blob's pool extent

// pool + engine stats (read by shell `kmemx stats` and Settings)
struct Stats {
    uint64_t pages_in;        // total pages compressed-in over the engine's life
    uint64_t pages_out;       // total pages decompressed-out (faults served)
    uint64_t faults_served;   // page faults resolved from the pool
    uint64_t bytes_saved;     // sum over live pages of (4096 - comp_size)
    uint64_t pool_bytes;      // total pool size in bytes
    uint64_t pool_used;       // bytes of the pool currently holding blobs
    uint32_t live_pages;      // entries currently compressed
    uint32_t dedup_saved;     // pages eliminated by dedup (shared)
    uint32_t panics_avoided;  // crc mismatches caught (always panics; diag)
    uint32_t compress_fail;   // pages that did not fit / declined (stored raw)
    uint64_t ns_compress_max; // worst single-page compress time (ns)
    uint64_t ns_decompress_max; // worst single-page decompress time (ns)
    uint64_t ns_decompress_min; // best single-page decompress time (ns) - warm path
    uint64_t ns_decompress_sum; // running sum for the mean decompress latency
    uint64_t decomp_over_10us;  // decompressions that blew the 10us invisibility budget
};

// initialize the compressor's metadata table and scratch buffers. no pool is reserved
// up front; it grows on demand. the function does not start the kernel process.
bool Init(int pool_pct);

// true once Init() has reserved the scratch buffers, the pool cap and the
// engine's other bookkeeping. the metadata table itself is deferred (lazy) on a
// normal boot so an idle machine reserves nothing; use EnsureMetaTable() before
// touching it directly.
bool IsInitialized();

// allocate the deferred metadata table once; a failed allocation is retried later.
bool EnsureMetaTable();

// is the engine ENABLED (user toggle / config). when disabled the process does
// not scan and the fault path is a no-op (nothing is ever compressed).
bool IsEnabled();
void SetEnabled(bool on);   // stage 11 toggle drives this

// compress one 4kb page into the pool and make its leaf not-present, so the next
// access faults. returns true if the page was taken into the pool.
bool CompressPage(uint64_t as, uint64_t vaddr);

// release compressed pages' spare frames, gated on a fully-acked tlb
// shootdown (stale sibling-core translations must never alias a recycled
// frame). called by the batch compress paths; safe to call anytime from
// process context.
void FlushPendingCompressFrees();

// the page-fault entry: if `vaddr` in the CURRENT address space is a compressed
// page, decompress it back into a fresh frame, restore the pte, free the pool
// slot + metadata, and return true (the faulting instruction is then retried).
// returns false if the address is not ours (the normal fault path continues).
// crc32 is verified here; a mismatch panics. designed for < 5us.
bool HandleFault(uint64_t fault_vaddr);

// is this (address_space,vaddr) page safe to compress? enforces the
// never-compress list. exposed so the scanner can pre-filter cheaply.
bool IsCompressible(uint64_t as, uint64_t vaddr);

// register a physical range that must NEVER be compressed (dma rings, the
// framebuffer, ept regions, interrupt stacks, ...). called by the owning
// subsystem at init. ranges are matched by the page's BACKING phys frame.
void ReserveNeverCompress(uint64_t phys_base, uint64_t bytes, const char* who);

// scanning / aging (stages 3-5)
// run one scan pass over candidate address spaces, compressing up to `budget`
// pages whose generation exceeds the current threshold. returns pages taken.
// honours the per-tick token bucket via the caller.
int ScanAndCompress(int budget);

// the generation threshold above which a page becomes a candidate, derived from
// the live pressure level (configurable base via SetThreshold).
int Threshold();
void SetThreshold(int gen);   // settings aggressiveness slider 4..16

// a bounded background scan driven by kinit, because the dedicated worker can be
// starved while a user task runs. it does nothing when disabled or when kurono.kmxidle=0.
void BackgroundTick();

// gate the kinit-driven scan (kurono.kmxidle=0 turns it off for an a/b). the
// worker's own loop is unaffected.
void SetIdleScan(bool on);
bool IdleScanEnabled();

// kurono.kmxactive=0: restrict compression to address spaces with no running
// task (default on: idle pages of an active browser are the whole point; the
// fault path proves any parked snapshot before serving it).
void SetActiveScan(bool on);

// kurono.kmxall=1: compress non-zero pages as well as zero pages. The default is zero-only,
// because a zero snapshot cannot be a torn read of live data. The self-test lifts the
// restriction for its synthetic pages.
void SetZeroOnly(bool on);

// pressure (stage 8)
Pressure CurrentPressure();
const char* PressureName(Pressure p);
// recompute pressure from live pmm free %; called every tick by the process
// and every second by kinit. returns the (possibly changed) level.
Pressure UpdatePressure();
void SetHeapFreeCache(bool on);   // kurono.kmxheapcache=0: no 250 ms cache of the heap walk

// kinit calls this once per second. it recomputes pressure and drives the
// cross-system reactions the engine owns: at Orange+ it aggressively compresses
// guest VM pages (signalling them to release memory); the level it returns lets
// kinit decide whether to stop launching services (Red) or shed the
// lowest-priority ones (Critical). logs a level transition to serial.
Pressure PressureTick();

// true when memory pressure is high enough (Red or Critical) that kinit should
// NOT launch new services.
bool ShouldBlockNewServices();

// true at Critical: kinit should gracefully terminate its lowest-priority
// services to free memory.
bool ShouldShedServices();

// pool sizing (settings slider 10..40%)
int  PoolPct();
// set the pool CAP to a pct of ram. the pool itself is adaptive: it starts
// empty, grows in 2mb chunks under memory pressure (MaintainPool) up to this
// cap, and gives empty chunks back once pressure clears. lowering the cap
// releases empty chunks above it right away. returns true.
bool SetPoolPct(int pct);

// the byte ceiling the pool may grow to right now: pct of ram, bounded by
// free-memory headroom, half of free memory and the metadata table.
uint64_t PoolCapBytes();

// the adaptive pool policy, called by the worker once per tick with the live
// pressure: grow by a chunk (or four at red+) when the pool is near full under
// yellow+, release wholly empty chunks after pressure has stayed green for a
// while, and reclaim entries orphaned by exited processes.
void MaintainPool(Pressure p);

// give back everything the engine holds (empty pool chunks, then the metadata
// table + scratch once no page is compressed). used when the engine is off.
// safe to call anytime; a later Enable() re-allocates.
void ReleaseResources();

// true when the machine is below the ram floor (~256mb) and kmemx stays fully
// off: Init reserves nothing and Enable refuses.
bool IsLowRamOff();

// stats
const Stats& GetStats();
// effective compression ratio x100 (e.g. 250 == 2.5:1) over live pages.
int RatioX100();

// bulk operations (shell `kmemx compress/decompress/flush`)
// compress all eligible pages of one process (by linux pid or kernel pid).
int CompressProcess(uint32_t pid);
// decompress every live page belonging to one process (restores its working set).
int DecompressProcess(uint32_t pid);
// decompress EVERY live page (used by `kmemx disable` / `flush`). drains the
// whole pool back into physical ram. returns pages restored.
int DecompressAll();

// dedup (stage 10)
// one dedup pass: find compressed pages with identical crc32 + identical bytes
// and merge them into a single shared cow blob. returns pages eliminated.
int DedupPass(int budget);

// guests (stage 9)
// register the hypervisor's ept root + a guest's name so guest pages can be
// compressed at the ept level. the ept root is passed as a host pointer cast to
// uint64_t (EPT_PML4*).
void RegisterGuest(uint64_t ept_root, const char* name);
void UnregisterGuest(uint64_t ept_root);

// compress up to `budget` idle guest-physical pages across all registered guests
// at the hypervisor ept level (the guest has zero knowledge). returns pages
// taken. called by PressureTick at Orange+ and by `kmemx compress --guests`. on
// a host with no running guest this is a no-op.
int CompressGuests(int budget);

// the ept-violation handler for a guest page the compressor stored away. if the
// page belongs to the compressor, it is restored into a fresh frame and the guest
// instruction is retried.
bool HandleGuestFault(uint64_t ept_root, uint64_t guest_phys);

// convenience for the ept-violation handler, which sees the guest-physical
// address but not which ept root it belongs to: try every registered guest's
// ept root. returns true if any served the fault. inert with no guest.
bool HandleGuestFaultAny(uint64_t guest_phys);

// start the dedicated compression process. it wakes every 10 ms, takes a budget based
// on memory pressure, yields while the compositor renders, and runs a rare dedup pass.
bool StartProcess();
// true once the process has been spawned this boot.
bool ProcessRunning();

// the per-tick page budget derived from the live pressure level (1..16). the
// token bucket caps the process to this many compressions per 10ms tick so cpu
// stays at 1-5% regardless of load. exposed for the shell `kmemx status`.
int TokenBudget();

// toggle + config (stage 11)
// read kmemx.enabled / kmemx.pool_pct / kmemx.threshold from UIConfig and apply
// them (SetEnabled + pool size + aggressiveness). called at boot after UIConfig
// is up. logs the boot banner ("[KMemX] starting... pool=NNMB" or "[KMemX]
// disabled by user configuration").
void ApplyConfig();

// cmdline kill switch (kurono.kmemx=0): disables now, and ApplyConfig keeps it off whatever
// the persisted kmemx.enabled says. Used as an a/b probe for the write-to-dead-frame wedge.
void ForceDisable();
// kurono.kmemx=1: on for this boot whatever the config says; the default is off
void ForceEnable();

// turn the engine ON at runtime: persist kmemx.enabled=1, mark enabled, and
// start the worker process if not already running. returns true.
bool Enable();

// turn the engine OFF at runtime: decompress EVERY pooled page back into ram
// (so nothing stays compressed), mark disabled (the worker then idles), and
// persist kmemx.enabled=0. returns the number of pages decompressed. takes a few
// seconds for a large pool.
int  Disable();

// write the human-readable /kurono/system/config/kmemx.conf the installer + boot
// path use (mirrors the UIConfig keys).
void WriteConfFile();

// the enable / disable disclaimer text (newline-separated paragraphs) shown by
// the shell + Settings + the installer. `ram_mb` lets the installer tailor the
// recommendation (RAM<512 -> strongly recommended; RAM>4096 -> optional); pass 0
// for the generic runtime text. returns bytes written (excluding NUL).
int  EnableDisclaimer(char* out, int mx, uint64_t ram_mb);
int  DisableDisclaimer(char* out, int mx);

// render a one-screen status summary (enabled, pool, ratio, live pages, faults,
// pressure, latency) into `out`. used by `kmemx status` + Settings.
int  StatusText(char* out, int mx);

// benchmark (stage 14)
// run an in-engine micro-benchmark (compress + decompress throughput + ratio by
// page type, latency percentiles) over synthetic pages and render a report into
// `out`. measures what is actually measurable on this host.
int  Benchmark(char* out, int mx);

// shell (stage 14)
// the `kmemx` shell command: status|stats|pressure|compress|decompress|flush|
// config|enable|disable|benchmark. signature matches the shell's void* handler.
//
int  CmdKmemx(void* sh, int argc, const char** argv, char* out, int mx);
void RegisterShellCommands(void* shell);

}  // namespace KMemX

// end of file.
