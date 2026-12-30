// mm area: page faults, mmap/munmap/mprotect/madvise/brk, region table, frame quarantine, shm/memfd
#include "../ui/kcast.h"
#include "../kernel/oom_guard.h"
#include "ls_internal.h"
#include "ld_kurono.h"
#include "ls_ipc.h"
#include "ls_mm.h"
#include "ls_proclim.h"
#include "ls_seccomp.h"
#include "../fs/fs_hooks.h"   // shared pages of kvfs files
#include "../system/kos.h"   // Kos::Cmdline for the ext4 map pool cap
#include "../fs/mount_table.h"
#include "../fs/pathbuf.h"   // mounted exec/mmap paths route to their Ext4Vol

// L1 map instrumentation (kurono.vmatrace=1): the per-operation origin the page
// table trace attributes allocations to, plus mmap/munmap size histograms.
// counters only, no behaviour change when off.
namespace lsx {
// the per-address-space mm lock, replacing global g_mmap_lock. it is striped over a static table
// by cr3 root, so the fault path can try-lock with no lifetime tracking. every thread of a group
// shares the stripe. it is reentrant per cpu for faults during copies, with order kls, mm, then
// rext/shm. kurono.mm.stripes=16 uses the old table size.
static constexpr int MM_LOCK_STRIPES = 64;
static uint32_t g_mm_mask = MM_LOCK_STRIPES - 1;
static Spinlock g_mm_lock[MM_LOCK_STRIPES];
static uint16_t g_mm_held[SMP_MAX_CPUS][MM_LOCK_STRIPES];   // per-cpu reentrancy count
uint8_t g_mm_cur[SMP_MAX_CPUS];          // the one stripe this cpu holds + 1, 0 = none
// who holds a stripe and who waits for one, for the [stall], [kls] and [mmlk] lines
struct MmOwner { volatile uint32_t cpu1; volatile uint64_t as, rip; };
static MmOwner g_mm_owner[MM_LOCK_STRIPES];
static volatile uint8_t g_mm_wait[SMP_MAX_CPUS];   // stripe + 1 this cpu spins on
// the two half-revert flags are coupled: the fault and mmap family must move together,
// because a mixed pair lets a kls-only fault race an elided munmap on the same ptes.
// either token reverts both halves, even kurono.kls.fault=global alone; kurono.kls=global too.
static bool g_mm_revert_cached = false, g_mm_revert_read = false;
static bool mm_half_reverted() {
    if (!g_mm_revert_read) {
        g_mm_revert_read = true;
        g_mm_revert_cached = ls_kls_global()
            || ls_boot_flag("kurono.kls.mmap=global")
            || ls_boot_flag("kurono.kls.fault=global");
        if (g_mm_revert_cached)
            SerialLogger::Log("[mmlk] revert: mm + fault stay under kls\r\n");
        if (ls_boot_flag("kurono.mm.stripes=16")) g_mm_mask = 15;
    }
    return g_mm_revert_cached;
}
static bool mm_revert() { return mm_half_reverted(); }
static bool fault_revert() { return mm_half_reverted(); }
static inline int mm_stripe(uint64_t as) {
    uint64_t h = (as >> 12) ^ ((as >> 12) >> 17);
    h *= 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    return (int)(h & g_mm_mask);
}
static inline uint32_t mm_cpu() {
    uint32_t c = SMP::CpuIndex();
    return c < SMP_MAX_CPUS ? c : 0;
}
// take the stripe for an address space, or false if there is none or the revert flag is set.
// refusing a second different stripe on one cpu avoids abba between two address spaces, which
// the checker cannot see. no path needs one after the handoff.
static bool mm_second_stripe(uint32_t c, int s) {
    const int k = (int)g_mm_cur[c] - 1;
    if (k < 0 || k == s) return false;
    static uint32_t s_two = 0;
    if (s_two++ < 16) {
        SerialLogger::Log("[mmlk] second stripe refused cpu="); SerialLogger::LogDec((int)c);
        SerialLogger::Log(" held="); SerialLogger::LogDec(k);
        SerialLogger::Log(" want="); SerialLogger::LogDec(s);
        SerialLogger::Log(g_mm_owner[k].cpu1 == c + 1 ? " taken=" : " (not the owner) taken="); SerialLogger::LogHex64(g_mm_owner[k].rip);
        SerialLogger::Log(" at="); SerialLogger::LogHex64((uint64_t)(uintptr_t)__builtin_return_address(0));
        Process* t = Scheduler::GetCurrentProcess();
        SerialLogger::Log(" by "); SerialLogger::Log(t ? t->name : "-");
        SerialLogger::Log("\r\n");
    }
    return true;
}
// [mmlong] (kurono.klsprof=1): an address space's lock held for 20 ms or longer, and where
// it was taken. a kls holder of the same stripe waits that long, and all others for it.
static uint64_t g_mm_t0[MM_LOCK_STRIPES];
static void mm_long_note(int s, uint64_t cyc, uint64_t rip) {
    static uint32_t s_n = 0;
    if (!g_kp_tpu || cyc < 20000ull * g_kp_tpu || s_n++ >= 300) return;
    Process* t = Scheduler::GetCurrentProcess();
    SerialLogger::Log("[mmlong] ms="); SerialLogger::LogDec((int)(cyc / g_kp_tpu / 1000));
    SerialLogger::Log(" by "); SerialLogger::Log(t ? t->name : "-");
    SerialLogger::Log(" stripe="); SerialLogger::LogDec(s);
    SerialLogger::Log(kls_held_here() ? " kls=held taken=" : " kls=no taken=");
    SerialLogger::LogHex64(rip);
    SerialLogger::Log("\r\n");
}
static inline void mm_took(uint32_t c, int s, uint64_t as, uint64_t rip) {
    if (__builtin_expect(g_klsprof, 0)) g_mm_t0[s] = kp_tsc();
    g_mm_held[c][s] = 1;
    g_mm_cur[c] = (uint8_t)(s + 1);
    g_mm_owner[s].as = as; g_mm_owner[s].rip = rip;
    g_mm_owner[s].cpu1 = c + 1;
}
// text for a log line: the stripe cpu c spins on, who holds it and where it was taken.
// racy reads of plain words, called while something is already stuck.
void mm_log_wait(uint32_t c) {
    if (c >= SMP_MAX_CPUS || !g_mm_wait[c]) return;
    const int s = (int)g_mm_wait[c] - 1;
    const uint32_t oc = g_mm_owner[s].cpu1;
    PerCpu* op = oc ? SMP::ByIndex(oc - 1) : nullptr;
    Process* ot = op ? op->current : nullptr;
    SerialLogger::Log(" waits=mm"); SerialLogger::LogDec(s);
    SerialLogger::Log(" owner=cpu"); SerialLogger::LogDec((int)oc - 1);
    SerialLogger::Log(":"); SerialLogger::Log(ot ? ot->name : "-");
    SerialLogger::Log(" as="); SerialLogger::LogHex64(g_mm_owner[s].as);
    SerialLogger::Log(" taken="); SerialLogger::LogHex64(g_mm_owner[s].rip);
}
bool mm_wait_info(uint32_t c, MmWaitInfo* o) {
    if (c >= SMP_MAX_CPUS || !g_mm_wait[c]) return false;
    const int s = (int)g_mm_wait[c] - 1;
    o->stripe = s; o->owner_cpu = (int)g_mm_owner[s].cpu1 - 1;
    o->as = g_mm_owner[s].as; o->rip = g_mm_owner[s].rip;
    return true;
}
// a cpu that holds an address space's lock must not take kls or sleep (LOCK_ORDER rules 1
// and 4): a kls holder may be waiting for exactly that lock, and then every syscall of the
// machine waits with it. always on, one load per check, one line per place.
void mm_held_misuse(const char* what, uint64_t rip) {
    const uint32_t c = mm_cpu();
    const int s = (int)g_mm_cur[c] - 1;
    if (s < 0) return;
    static uint64_t s_seen[16];
    const uint64_t key = g_mm_owner[s].rip ^ (rip << 20);
    int k = 0;
    for (; k < 16; k++) {
        uint64_t none = 0;
        if (__atomic_compare_exchange_n(&s_seen[k], &none, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
        if (none == key) return;
    }
    if (k == 16) return;
    Process* t = Scheduler::GetCurrentProcess();
    SerialLogger::Log("[mmlk] BUG: "); SerialLogger::Log(what);
    SerialLogger::Log(" with an mm lock held cpu="); SerialLogger::LogDec((int)c);
    SerialLogger::Log(" by "); SerialLogger::Log(t ? t->name : "-");
    SerialLogger::Log(" stripe="); SerialLogger::LogDec(s);
    SerialLogger::Log(" taken="); SerialLogger::LogHex64(g_mm_owner[s].rip);
    SerialLogger::Log(" at="); SerialLogger::LogHex64(rip);
    SerialLogger::Log("\r\n");
}
bool g_mmlk_roots = false;   // kurono.mmlk.roots=1: name every lock taken for an address that is no program's space
static void mm_no_root(uint64_t as, uint64_t rip) {
    static uint32_t n = 0;
    if (__atomic_fetch_add(&n, 1u, __ATOMIC_RELAXED) >= 40) return;
    Process* t = Scheduler::GetCurrentProcess();
    SerialLogger::Log("[mmlk] BUG: lock for no space: as="); SerialLogger::LogHex64(as);
    SerialLogger::Log(" cr3 as="); SerialLogger::LogHex64(KernelVMM::GetCurrentAddressSpace());
    SerialLogger::Log(" taken="); SerialLogger::LogHex64(rip);
    SerialLogger::Log(" by "); SerialLogger::Log(t ? t->name : "-");
    SerialLogger::Log("\r\n");
}
bool mm_lock_as(uint64_t as) {
    const uint64_t rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
    if (!as || mm_revert()) return false;
    if (__builtin_expect(g_mmlk_roots, 0) && !KernelVMM::RootAlive(as)) mm_no_root(as, rip);
    int s = mm_stripe(as);
    uint32_t c = mm_cpu();
    if (g_mm_held[c][s]) { g_mm_held[c][s]++; return true; }   // same stripe: recursive
    if (mm_second_stripe(c, s)) return false;
    if (g_mm_lock[s].TryLock()) { mm_took(c, s, as, rip); return true; }
    g_mm_wait[c] = (uint8_t)(s + 1);
    // an IF-off waiter cannot take the TLB broadcast IPI, so it could never ack
    // a fork's demotion shootdown and the broadcaster would time out with the
    // stale-writable window unproven. Service a pending round inline while it
    // spins (sched=2: per-cpu round acks).
    uint64_t fl;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
    if (!(fl & 0x200ULL)) {
        uint32_t spins = 0;
        for (;;) {
            if (g_mm_lock[s].TryLock()) break;
            if ((++spins & 0x3FFu) == 0) SMP::ServicePendingTlbInline();
            __asm__ __volatile__("pause" ::: "memory");
        }
    } else {
        g_mm_lock[s].Lock();
    }
    g_mm_wait[c] = 0;
    mm_took(c, s, as, rip);
    return true;
}
// like mm_lock_as but never spins: for the #PF path (LOCK_ORDER 2). true with
// the depth incremented (pair it with mm_unlock_as); false = nothing taken.
bool mm_trylock_as(uint64_t as) {
    if (!as || mm_revert()) return false;
    int s = mm_stripe(as);
    uint32_t c = mm_cpu();
    if (g_mm_held[c][s]) { g_mm_held[c][s]++; return true; }
    if (mm_second_stripe(c, s)) return false;
    if (!g_mm_lock[s].TryLock()) return false;
    mm_took(c, s, as, (uint64_t)(uintptr_t)__builtin_return_address(0));
    return true;
}
// an mm-stripe wait for a context with interrupts off, such as a kernel page fault. each spin
// services a pending TLB flush inline rather than spinning blind, so this cpu acks broadcasts
// instead of letting them time out.
bool mm_lock_as_ifoff(uint64_t as) {
    if (!as || mm_revert()) return false;
    int s = mm_stripe(as);
    uint32_t c = mm_cpu();
    if (g_mm_held[c][s]) { g_mm_held[c][s]++; return true; }
    if (mm_second_stripe(c, s)) return false;
    for (;;) {
        if (g_mm_lock[s].TryLock()) {
            g_mm_wait[c] = 0;
            mm_took(c, s, as, (uint64_t)(uintptr_t)__builtin_return_address(0));
            return true;
        }
        g_mm_wait[c] = (uint8_t)(s + 1);
        SMP::ServicePendingTlbInline();
        for (int i = 0; i < 32; i++) __asm__ __volatile__("pause" ::: "memory");
    }
}
void mm_unlock_as(uint64_t as) {
    if (!as || mm_revert()) return;
    int s = mm_stripe(as);
    uint32_t c = mm_cpu();
    if (!g_mm_held[c][s]) return;      // released by a cpu that did not take it
    if (--g_mm_held[c][s] == 0) {
        uint64_t held = __builtin_expect(g_klsprof, 0) && g_mm_t0[s] ? kp_tsc() - g_mm_t0[s] : 0;
        const uint64_t rip = g_mm_owner[s].rip;
        g_mm_t0[s] = 0;
        g_mm_cur[c] = 0;
        g_mm_owner[s].cpu1 = 0;
        g_mm_lock[s].Unlock();
        if (__builtin_expect(held != 0, 0)) mm_long_note(s, held, rip);   // the lock is free again
    }
}
// a cpu that comes in from ring 3 holds no address space lock. if one does, an earlier call left
// without giving the lock back. then every other cpu that needs this space waits for good, with
// interrupts off in the fault handler, and this cpu's own next fault is refused. give it back and
// say where it was taken.
void mm_lost_lock(uint32_t c, uint32_t where) {
    const int s = (int)g_mm_cur[c] - 1;
    if (s < 0) return;
    const uint64_t rip = g_mm_owner[s].rip, as = g_mm_owner[s].as;
    const bool mine = g_mm_owner[s].cpu1 == c + 1;
    const uint32_t deep = g_mm_held[c][s];
    g_mm_held[c][s] = 0;
    g_mm_cur[c] = 0;
    if (mine) { g_mm_owner[s].cpu1 = 0; g_mm_lock[s].Unlock(); }
    static uint32_t n = 0;
    if (n++ >= 24) return;
    Process* t = Scheduler::GetCurrentProcess();
    SerialLogger::Log("[mmlk] LOST LOCK given back: cpu="); SerialLogger::LogDec((int)c);
    SerialLogger::Log(" stripe="); SerialLogger::LogDec(s);
    SerialLogger::Log(mine ? " mine" : " not mine"); SerialLogger::Log(" deep="); SerialLogger::LogDec((int)deep);
    SerialLogger::Log(" taken="); SerialLogger::LogHex64(rip);
    SerialLogger::Log(" as="); SerialLogger::LogHex64(as);
    SerialLogger::Log(where ? " seen at a fault by " : " seen at a call by "); SerialLogger::Log(t ? t->name : "-");
    SerialLogger::Log(" as="); SerialLogger::LogHex64(t ? t->address_space : 0ull);
    SerialLogger::Log("\r\n");
}
bool mm_lock_held_as(uint64_t as) {
    if (!as || mm_revert()) return false;
    return g_mm_held[mm_cpu()][mm_stripe(as)] != 0;
}
bool g_mmlk_test = false, g_mmlk_guard = true;
void mm_test_foreign_lock() {
    static uint32_t n = 0;
    Process* t = Scheduler::GetCurrentProcess();
    if ((++n % 5) || !t || mm_lock_held_any()) return;
    uint64_t f = t->address_space + 0x1000;
    while (mm_stripe(f) == mm_stripe(t->address_space)) f += 0x1000;
    mm_lock_as(f);                    // and never given back
    SerialLogger::Log("[mmlk] test: a lock is left behind\r\n");
}
bool mm_lock_held_any() {
    return g_mm_cur[mm_cpu()] != 0;
}
bool mm_locks_on() { return !mm_half_reverted(); }
// true when this cpu already holds a DIFFERENT stripe (so mm_lock_as/trylock_as
// will refuse `as`). the fault gate uses it to pick the old kls body instead of
// running the handler without the target address space's lock.
bool mm_second_stripe_held(uint64_t as) {
    if (!as || mm_revert()) return false;
    return mm_second_stripe(mm_cpu(), mm_stripe(as));
}

// a just-cloned thread's linux record may not be published yet; the x64 entry only
// re-resolves Current() when kls was taken, and these syscalls are elided, so re-sync
// once from the scheduler task.
static inline LinuxProcess* mm_current() {
    LinuxProcess* p = LinuxSyscall::Current();
    if (!p && current_syscall_frame) {
        LinuxSyscall::SyncCurrentToTask(Scheduler::GetCurrentProcess());
        p = LinuxSyscall::Current();
    }
    return p;
}

static bool g_maptrace = false;
struct MapSizeStat { uint64_t size; uint32_t calls; };
static uint64_t g_mm_calls = 0, g_mm_bytes = 0, g_mu_calls = 0, g_mu_bytes = 0;
static uint64_t g_mm_anon_calls = 0, g_mm_anon_bytes = 0;
static uint64_t g_mm_fd_calls = 0, g_mm_fd_bytes = 0;
static MapSizeStat g_mm_sz[64]; static int g_mm_sz_n = 0;
static MapSizeStat g_mu_sz[64]; static int g_mu_sz_n = 0;
static void map_size_note(MapSizeStat* a, int* n, uint64_t size) {
    if (!g_maptrace) return;
    for (int i = 0; i < *n; i++) if (a[i].size == size) { a[i].calls++; return; }
    if (*n < 64) { a[*n].size = size; a[*n].calls = 1; (*n)++; }
}

// L2 mmap hole cache (kurono.mmap.reuse=1, default off): freed auto-placement
// ranges per address space, handed back by choose_mmap_base after the same
// three belts the bump loop runs. a side table protected by g_mmap_lock (held
// across choose -> map -> add_region in sys_mmap, and across the unmap/trim in
// sys_munmap). nothing here runs with the flag off.
static bool g_mmap_reuse = false;
struct MmapHole { uint64_t as, start, len; };
static constexpr int MMAP_HOLES = 256;
static MmapHole g_holes[MMAP_HOLES];
static int      g_hole_n = 0;
static uint64_t g_hole_cached = 0, g_hole_hits = 0, g_hole_bump = 0, g_hole_rej = 0;
static uint64_t g_hole_flush_unacked = 0;   // own flush did not prove the range at once: parked
static uint64_t g_hole_pend_late = 0, g_hole_pend_drop = 0;
static bool     g_mmap_noflush = false;     // TEST-ONLY: cache without the shootdown
// a freed range enters the cache only on the tlb proof the frame quarantine uses:
// a shootdown that STARTED after the ptes were cleared (stamp = SMP::TlbFlushStartSeq
// read after the clear, before that flush) and that every online cpu acked
// (SMP::TlbFlushFullSeq > stamp). until then the range waits in this list.
// PROOF_NONE: no other cpu is online, nothing can hold a stale entry.
static constexpr uint64_t MMAP_PROOF_NONE = ~0ull;
struct MmapPend { uint64_t as, start, end, seq; };
static constexpr int MMAP_PENDS = 64;
static MmapPend g_pend[MMAP_PENDS];
static int      g_pend_n = 0;
// the hole cache is GLOBAL (tagged by address space) while mm_lock is per
// address space, so it gets its own leaf lock: rank 3, taken under mm, never
// nested with g_fq_lock. only touched while kurono.mmap.reuse is on.
static Spinlock g_hole_lock;
// g_holes is always edited under g_hole_lock, order kls, mm, g_hole_lock, g_rext_lock. mmap
// arena grows up from USER_MMAP_BASE but now reaches the canonical user top instead of a 4gb cap,
// and high addresses round-trip through the 64-bit syscall ABI.
constexpr uint64_t USER_MMAP_LIMIT = USER_SPACE_TOP;

constexpr uint32_t PFERR_PRESENT = 1U << 0;
constexpr uint32_t PFERR_WRITE   = 1U << 1;
constexpr uint32_t PFERR_USER    = 1U << 2;
constexpr uint32_t PFERR_FETCH   = 1U << 4;

constexpr uint32_t LINUX_PROT_WRITE = 0x2;
constexpr uint32_t LINUX_PROT_EXEC  = 0x4;

// madvise advice values we act on (linux x86 abi). MADV_DONTNEED discards the pages
// now; MADV_FREE is lazy on linux but kurono has no swap so we treat it the same.

// user ranges reaching the broker-map refusals are normalised once and refused
// on overflow: a wrapped length must never slip past the overlap test.
bool broker_map_overlap(uint64_t as, uint64_t addr, uint64_t len)
{
    uint64_t a0 = addr & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t end = 0;
    if (__builtin_add_overflow(addr, len, &end)) return true;
    if (end <= a0) return false;
    return KldBroker::RangeIsBrokerMapping(as, a0, end - a0);
}

constexpr uint32_t LINUX_MADV_DONTNEED = 4;
constexpr uint32_t LINUX_MADV_FREE     = 8;
// one bump pointer per address space. each thread carried its own, so a lagging thread could
// reuse ranges another thread had mapped or unmapped. the arena now lives on the group leader
// and never moves backward. kurono.mmap.groupbump=0 restores the per-thread pointer.
bool g_mm_groupbump = true;
static bool g_mm_ctidbelt = true;    // TEST-ONLY kurono.mmap.ctidbelt=0 (A/B timing, hazard counters)
static bool g_mm_audit = false;      // count lagging-pointer hand-outs
Process* mm_arena(Process* t) { return g_mm_groupbump ? region_owner(t) : t; }
// commit a hand-out: group mode only ever raises the pointer; the old mode assigns.
void mm_commit(Process* t, uint64_t end) {
    if (!g_mm_groupbump) { t->next_mmap_base = end; return; }
    Process* a = region_owner(t);
    if (end > a->next_mmap_base) a->next_mmap_base = end;
}
// a map placed far above the pointer by a hint or MAP_FIXED leaves the pointer alone. it used to
// drag it, which sent later maps much higher and made scudo walk millions of steps. closes
// above the pointer still work as before. kurono.mm.hintdrag=1 restores dragging.
bool g_mm_hintdrag = false;
constexpr uint64_t MM_HINT_NEAR = 4ull << 30;
static bool mm_stands_alone(Process* t, uint64_t base) {
    const uint64_t next = mm_arena(t)->next_mmap_base;
    return !g_mm_hintdrag && next >= (1ull << 32) && base > next && base - next > MM_HINT_NEAR;
}

// per-cpu one-entry cache of the last region found. a demand-zero storm walks one region many
// times, and scanning all 4096 slots each time was expensive. keyed by owner and revalidated so a
// stale entry cannot match another process or a freed slot.
Process*          g_fr_cache_owner[SMP_MAX_CPUS] = {};
static UserMemoryRegion* g_fr_cache_region[SMP_MAX_CPUS] = {};

// the inline region table has 4096 slots and firefox's main process fills it, then mmap fails
// with ENOMEM. struct Process cannot grow, so a full table gets extension chunks of 4096 slots
// heap, up to 7 chunks or 32768 regions. chunks never move, so the fault path stays lock-free.
static constexpr int REXT_CHUNK      = PROCESS_MAX_USER_REGIONS;
static constexpr int REXT_MAX_CHUNKS = 7;
static constexpr int REXT_OWNERS     = 32;
struct RegionExt {
    Process*          owner;
    uint32_t          pid;
    uint64_t          as;
    int               nchunks;
    UserMemoryRegion* chunk[REXT_MAX_CHUNKS];
};
static RegionExt g_rext[REXT_OWNERS];
static Spinlock  g_rext_lock;
static uint32_t  g_rext_chunks_live = 0;   // census / log

static RegionExt* rext_find(Process* p) {
    if (!p) return nullptr;
    for (int i = 0; i < REXT_OWNERS; i++) {
        RegionExt* e = &g_rext[i];
        if (__atomic_load_n(&e->owner, __ATOMIC_ACQUIRE) == p &&
            e->pid == p->pid && e->as == p->address_space) return e;
    }
    return nullptr;
}
static inline int region_limit(const RegionExt* e) {
    return PROCESS_MAX_USER_REGIONS +
           (e ? __atomic_load_n(&e->nchunks, __ATOMIC_ACQUIRE) * REXT_CHUNK : 0);
}
static inline UserMemoryRegion* region_at(Process* p, RegionExt* e, int i) {
    if (i < PROCESS_MAX_USER_REGIONS) return &p->regions[i];
    i -= PROCESS_MAX_USER_REGIONS;
    return &e->chunk[i / REXT_CHUNK][i % REXT_CHUNK];
}
// drop the per-cpu find_region cache entries that point into this owner's
// chunks, so a cached pointer never outlives the chunk.
static void rext_forget_cache(const RegionExt* e) {
    for (int cpu = 0; cpu < SMP_MAX_CPUS; cpu++) {
        UserMemoryRegion* c = g_fr_cache_region[cpu];
        if (!c) continue;
        for (int k = 0; k < e->nchunks; k++) {
            if (c >= e->chunk[k] && c < e->chunk[k] + REXT_CHUNK) {
                g_fr_cache_owner[cpu] = nullptr;
                g_fr_cache_region[cpu] = nullptr;
                break;
            }
        }
    }
}
static void rext_free_entry(RegionExt* e) {
    UserMemoryRegion* chunks[REXT_MAX_CHUNKS];
    int n;
    {
        SpinLockGuard _g(g_rext_lock);
        if (!e->owner) return;
        n = e->nchunks;
        for (int c = 0; c < n; c++) chunks[c] = e->chunk[c];
        rext_forget_cache(e);
        __atomic_store_n(&e->owner, (Process*)nullptr, __ATOMIC_RELEASE);
        e->nchunks = 0; e->pid = 0; e->as = 0;
        for (int c = 0; c < REXT_MAX_CHUNKS; c++) e->chunk[c] = nullptr;
        g_rext_chunks_live -= (uint32_t)n;
    }
    for (int c = 0; c < n; c++) KernelHeap::Free(chunks[c]);
}
// execve: the old image's regions are gone with the old address space.
void mmap_dead_post(uint64_t as);   // defined with the L2 cache
void rext_release_owner(Process* p) {
    for (int i = 0; i < REXT_OWNERS; i++)
        if (__atomic_load_n(&g_rext[i].owner, __ATOMIC_ACQUIRE) == p) rext_free_entry(&g_rext[i]);
}
// stack auto-grow budget: the no-region fault path can keep mapping stack pages forever under
// runaway recursion. count pages per address space and stop at 16 mb, then the program gets
// SIGSEGV. normal stacks never come near this.
static constexpr int      AG_SLOTS     = 128;
static constexpr uint32_t AG_MAX_PAGES = 4096;   // 16 mb per address space
struct AgSlot { uint64_t as; uint32_t pages; bool warned; };
static AgSlot   g_ag[AG_SLOTS];
static Spinlock g_ag_lock;
static bool autogrow_charge(uint64_t as) {
    SpinLockGuard _g(g_ag_lock);
    AgSlot* s = nullptr; AgSlot* empty = nullptr;
    for (int i = 0; i < AG_SLOTS; i++) {
        if (g_ag[i].as == as) { s = &g_ag[i]; break; }
        if (!g_ag[i].as && !empty) empty = &g_ag[i];
    }
    if (!s) {
        if (!empty) return true;   // table full: fail open.
        s = empty; s->as = as; s->pages = 0; s->warned = false;
    }
    if (s->pages >= AG_MAX_PAGES) {
        if (!s->warned) {
            s->warned = true;
            SerialLogger::Log("[autogrow] stack budget (16 mb) used up, refusing as=0x");
            SerialLogger::LogHex64(as);
            SerialLogger::Log("\r\n");
        }
        return false;
    }
    s->pages++;
    return true;
}
// a program under a seccomp filter with a SIGSEGV handler of its own runs somebody
// else's code and stack (user mode linux). it has to hear of every missing page: one
// filled in here it did not know, and it later mapped an empty page over the data the
// guest had pushed. firefox and the rest have no filter and keep the net.
static bool serves_own_faults(Process* task) {
    if (!__atomic_load_n(&lsx::g_seccomp_live, __ATOMIC_RELAXED)) return false;
    LinuxProcess* p = LinuxSyscall::Current();
    LinuxSigaction a;
    return p && p->task == task && lsx::seccomp_mode(p) == 2 &&
           sig_action_get(sig_table_owner(task), 11, &a) && a.handler > 1;
}
static void autogrow_uncharge(uint64_t as) {
    SpinLockGuard _g(g_ag_lock);
    for (int i = 0; i < AG_SLOTS; i++)
        if (g_ag[i].as == as) { if (g_ag[i].pages) g_ag[i].pages--; return; }
}
static void autogrow_forget(uint64_t as) {
    SpinLockGuard _g(g_ag_lock);
    for (int i = 0; i < AG_SLOTS; i++)
        if (g_ag[i].as == as) { g_ag[i].as = 0; g_ag[i].pages = 0; g_ag[i].warned = false; }
}
// address space teardown (KernelVMM hook): its tables die with it.
void rext_release_as(uint64_t root) {
    autogrow_forget(root);   // a recycled root starts with a fresh stack budget
    // the root frame dies here, so its cached mmap holes must die with it.
    mmap_dead_post(root);   // lock-free: purged at the next mapping call
    for (int i = 0; i < REXT_OWNERS; i++)
        if (__atomic_load_n(&g_rext[i].owner, __ATOMIC_ACQUIRE) && g_rext[i].as == root)
            rext_free_entry(&g_rext[i]);
}
// a fresh zeroed chunk for p's table; the chunk is published before nchunks, so a reader that sees the
// new count also sees the pointer.
static UserMemoryRegion* rext_grow(Process* p) {
    UserMemoryRegion* fresh = (UserMemoryRegion*)KernelHeap::Alloc(sizeof(UserMemoryRegion) * REXT_CHUNK);
    if (!fresh) return nullptr;
    memset(fresh, 0, sizeof(UserMemoryRegion) * REXT_CHUNK);
    RegionExt* e = nullptr;
    {
        SpinLockGuard _g(g_rext_lock);
        for (int i = 0; i < REXT_OWNERS && !e; i++) {
            RegionExt* x = &g_rext[i];
            if (x->owner == p && x->pid == p->pid && x->as == p->address_space) e = x;
        }
        if (!e) {
            for (int i = 0; i < REXT_OWNERS && !e; i++) {
                RegionExt* x = &g_rext[i];
                if (!x->owner) {
                    x->pid = p->pid; x->as = p->address_space; x->nchunks = 0;
                    __atomic_store_n(&x->owner, p, __ATOMIC_RELEASE);
                    e = x;
                }
            }
        }
        if (e && e->nchunks < REXT_MAX_CHUNKS) {
            e->chunk[e->nchunks] = fresh;
            __atomic_store_n(&e->nchunks, e->nchunks + 1, __ATOMIC_RELEASE);
            g_rext_chunks_live++;
            fresh = nullptr;   // published
        }
    }
    if (fresh) { KernelHeap::Free(fresh); return nullptr; }
    static uint32_t s_logs = 0;
    if (e->nchunks == 1) MemCensus::RegionTableFull(p);   // profile at the first extension (census builds)
    if (s_logs < 8) {
        s_logs++;
        SerialLogger::Log("[region] table extended pid=");
        SerialLogger::LogDec((int)p->pid);
        SerialLogger::Log(" chunks=");
        SerialLogger::LogDec(e->nchunks);
        SerialLogger::Log(" slots=");
        SerialLogger::LogDec(region_limit(e));
        SerialLogger::Log("\r\n");
    }
    return e->chunk[e->nchunks - 1];
}
// fork: the child's inline table is a copy of the parent's (CloneUserProcess);
// give it a copy of the chunks too.
bool rext_copy(Process* from, Process* to) {
    RegionExt* src = rext_find(from);
    if (!src || !to) return true;
    int n = __atomic_load_n(&src->nchunks, __ATOMIC_ACQUIRE);
    for (int c = 0; c < n; c++) {
        UserMemoryRegion* dst = rext_grow(to);
        if (!dst) return false;
        memcpy(dst, src->chunk[c], sizeof(UserMemoryRegion) * REXT_CHUNK);
    }
    return true;
}
UserMemoryRegion* find_region(Process* proc, uint64_t addr) {
    proc = region_owner(proc);
    if (!proc) return nullptr;

    uint32_t cpu = SMP::CpuIndex();
    if (cpu < SMP_MAX_CPUS && g_fr_cache_owner[cpu] == proc) {
        UserMemoryRegion* c = g_fr_cache_region[cpu];
        if (c && c->active && addr >= c->start && addr < c->end) return c;
    }

    RegionExt* rx = rext_find(proc);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* region = region_at(proc, rx, i);
        if (!region->active) continue;
        if (addr >= region->start && addr < region->end) {
            if (cpu < SMP_MAX_CPUS) { g_fr_cache_owner[cpu] = proc; g_fr_cache_region[cpu] = region; }
            return region;
        }
    }
    return nullptr;
}

static UserMemoryRegion* find_region_by_flag(Process* proc, uint32_t flag) {
    proc = region_owner(proc);
    if (!proc) return nullptr;

    RegionExt* rx = rext_find(proc);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* region = region_at(proc, rx, i);
        if (region->active && (region->flags & flag)) return region;
    }
    return nullptr;
}

static UserMemoryRegion* find_free_region_slot(Process* proc) {
    proc = region_owner(proc);
    if (!proc) return nullptr;

    RegionExt* rx = rext_find(proc);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* r = region_at(proc, rx, i);
        if (!r->active) return r;
    }
    return rext_grow(proc);   // item 10: every slot in use
}

static bool region_overlaps(Process* proc, uint64_t start, uint64_t end) {
    proc = region_owner(proc);
    if (!proc) return false;

    RegionExt* rx = rext_find(proc);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        const UserMemoryRegion* region = region_at(proc, rx, i);
        if (!region->active) continue;
        if (start < region->end && end > region->start) return true;
    }
    return false;
}

// the highest end of the regions [start, end) runs into, 0 = none
static uint64_t region_overlap_end(Process* proc, uint64_t start, uint64_t end) {
    proc = region_owner(proc);
    if (!proc) return 0;
    uint64_t hi = 0;
    RegionExt* rx = rext_find(proc);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        const UserMemoryRegion* r = region_at(proc, rx, i);
        if (r->active && start < r->end && end > r->start && r->end > hi) hi = r->end;
    }
    return hi;
}

UserMemoryRegion* add_region(Process* proc, uint64_t start, uint64_t end,
                                    uint64_t page_flags, uint32_t flags) {
    proc = region_owner(proc);
    if (!proc || start >= end) return nullptr;

    RegionExt* rx = rext_find(proc);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* region = region_at(proc, rx, i);
        if (!region->active) continue;
        if (region->page_flags != page_flags || region->flags != flags) continue;

        if (region->end == start) {
            region->end = end;
            return region;
        }
        if (region->start == end) {
            region->start = start;
            return region;
        }
    }

    UserMemoryRegion* slot = find_free_region_slot(proc);
    if (!slot) {
        // when the region table is full, every further mmap returns -ENOMEM and the caller's malloc
        // fails with "memory allocation of N bytes failed". this logs once, so a raised cap can be
        // checked and sized.
        static bool s_region_full_warned = false;
        if (!s_region_full_warned) {
            s_region_full_warned = true;
            SerialLogger::Log("[region] TABLE FULL (");
            SerialLogger::LogDec(PROCESS_MAX_USER_REGIONS * (1 + REXT_MAX_CHUNKS));
            SerialLogger::Log(" slots incl. extension) owner pid=");
            SerialLogger::LogDec((int)proc->pid);
            SerialLogger::Log(" -> mmap ENOMEM\r\n");
            MemCensus::RegionTableFull(proc);   // no-op unless kurono.memcensus=1
        }
        return nullptr;
    }

    slot->start = start;
    slot->end = end;
    slot->page_flags = page_flags;
    slot->flags = flags;
    slot->active = true;
    slot->file_node = nullptr;      // not file backed unless file_node is set.
    slot->file_off_base = ~0ull;
    return slot;
}

bool g_mm_hintfall = true;    // kurono.mm.hintfall=0: a hint beyond the user range is ENOMEM
bool g_mm_protnone = true;     // kurono.mm.protnone=0: PROT_NONE reads like PROT_READ
bool g_mm_fixedsplit = true;   // kurono.mm.fixedsplit=0: a fixed anonymous map leaves the old region
uint64_t page_flags_from_prot(uint32_t prot) {
    uint64_t flags = PTE_USER;
    if (g_mm_protnone && !(prot & 7u)) flags |= PTE_NOACCESS;
    if (prot & LINUX_PROT_WRITE) flags |= PTE_WRITABLE;
    if (!(prot & LINUX_PROT_EXEC)) flags |= PTE_NX;
    return flags;
}

// firefox boot-speed measurement, inert by default. leader-tagged counters attribute the
// launch-to-paint time and tell whether firefox maps executable memory via a memfd dual map or
// mmap then mprotect. emitted about once a second as [ffcount], never per syscall.
volatile uint64_t g_ff_meas_as = 0;   // firefox's shared address space, cached once
uint64_t g_ff_mmap_exec_calls = 0;    // mmap() with PROT_EXEC
uint64_t g_ff_memfd_exec_maps = 0;    // memfd mapped with PROT_EXEC - the disambiguator
uint64_t g_ff_memfd_dualmaps  = 0;    // a 2nd view of one memfd base with a different exec bit
uint64_t g_ff_mprot_rx_calls  = 0;    // mprotect RW->RX flips
uint64_t g_ff_mprot_rx_pages  = 0;
uint64_t g_ff_mprot_rx_ms     = 0;    // total wall time in RW->RX mprotect bodies
uint64_t g_ff_mprot_flush_ms  = 0;    // total wall time in their BroadcastTlbFlush
uint64_t g_ff_clock_syscalls  = 0;    // clock_gettime SYSCALLS (vdso miss) - should be ~0
// per-nr syscall histogram, one window per sample, so a syscall spin storm shows which nr is
// spinning. futex WAIT outcome counters separate a wait that can never block (enqueue or
// deschedule fails, a spurious 0, and a retest loop in ring 3) from waits that really block.
// plain adds, printed and cleared at 1 Hz by ff_meas_sample.
uint32_t g_ff_nr_hist[352]    = {0};  // amd64 nr -> calls this window
uint64_t g_ftx_wait_calls     = 0;    // FUTEX_WAIT entries
uint64_t g_ftx_wait_blocked   = 0;    // enqueued + descheduled ok
uint64_t g_ftx_wait_spur      = 0;    // could not block -> spurious 0
uint64_t g_ftx_wait_parked    = 0;    // blocked by idling the ap (no successor)
// explains why a wait was spurious and who is spinning. r1 to r4 split fspur by cause, and the
// last-spinner sample names the pid and uaddr of the storm.
uint64_t g_ftx_spur_nouphys   = 0;    // uaddr unmapped at enqueue (kmemx?)
uint64_t g_ftx_spur_valchg    = 0;    // value changed under the queue lock
uint64_t g_ftx_spur_qfull     = 0;    // waiter table full
uint64_t g_ftx_spur_noswitch  = 0;    // could not deschedule (undo path)
volatile uint32_t g_ftx_spin_pid   = 0;   // last spurious waiter
volatile uint64_t g_ftx_spin_uaddr = 0;

// dump user stack pointers for every firefox task; the return addresses show where each thread is
// stuck. the leader is dumped first because it usually names the real blocker. saved rsp is valid
// for parked tasks, and for a spinner it is the last syscall-entry rsp.
void ff_dump_stacks() {
    if (!g_fftrace) return;
    uint64_t as2 = __atomic_load_n(&g_ff_meas_as, __ATOMIC_RELAXED);
    if (!as2) return;
    for (int pass = 0; pass < 2; pass++) {
        for (Process* p2 = Scheduler::ready_queue; p2; p2 = p2->next) {
            if (!p2->is_user() || p2->address_space != as2) continue;
            if ((pass == 0) != !p2->is_thread()) continue;   // leaders first
            SerialLogger::Log("[wstk] pid="); SerialLogger::LogDec((int)p2->pid);
            SerialLogger::Log("=");           SerialLogger::Log(p2->name);
            SerialLogger::Log(" s");          SerialLogger::LogDec((int)p2->state);
            SerialLogger::Log("#");           SerialLogger::LogDec((int)p2->last_save_site);
            SerialLogger::Log("n");           SerialLogger::LogDec((int)p2->user_frame.rax);
            SerialLogger::Log(" rsp=");       SerialLogger::LogHex64(p2->user_frame.rsp);
            SerialLogger::Log(" rip=");       SerialLogger::LogHex64(p2->user_frame.rip);
            SerialLogger::Log("\r\n[wstk]");
            uint64_t sp2 = p2->user_frame.rsp & ~7ull;
            int shown2 = 0;
            for (int w = 0; w < 128 && shown2 < 24; w++) {
                uint64_t va = sp2 + (uint64_t)w * 8;
                uint64_t ph = KernelVMM::QueryMappingInAddressSpace(as2, va);
                if (!ph) break;
                uint64_t qv = *(const volatile uint64_t*)PMM::PhysToVirt(ph);
                // only CODE-looking qwords (module region) - return addrs.
                if (qv >= 0x100000000ull && qv < 0x800000000000ull) {
                    SerialLogger::Log(" ");
                    SerialLogger::LogHex64(qv);
                    shown2++;
                }
            }
            SerialLogger::Log("\r\n");
        }
    }
}
uint64_t g_ftx_wait_eagain    = 0;    // value already changed -> -EAGAIN
uint64_t g_ftx_wake_calls     = 0;    // FUTEX_WAKE entries
uint64_t g_ftx_woken_total    = 0;    // waiters actually woken
// tiny ring of recently-mapped shm object bases + their exec bit, to spot a
// second mapping of the same memfd with a flipped exec bit (the dual-map).
static uint64_t g_ff_shm_ring_base[16] = {0};
static uint8_t  g_ff_shm_ring_exec[16] = {0};
static int      g_ff_shm_ring_head = 0;

// is this task in the firefox thread group? caches firefox's shared address
// space on first name match so the hot path is a single load+compare (all
// firefox threads share one cr3). region_owner (above) walks to the tg leader.
bool ff_is_firefox(Process* task) {
    if (!task || !task->address_space) return false;
    uint64_t as = __atomic_load_n(&g_ff_meas_as, __ATOMIC_RELAXED);
    if (as) return task->address_space == as;
    Process* owner = region_owner(task);
    if (!owner) return false;
    const char* n = owner->name;
    if (n[0]=='f'&&n[1]=='i'&&n[2]=='r'&&n[3]=='e'&&n[4]=='f'&&n[5]=='o'&&n[6]=='x'&&n[7]==0) {
        __atomic_store_n(&g_ff_meas_as, owner->address_space, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}
// note a memfd mapping's (base, exec) and flag a dual-map when the same base is
// seen again with a different exec bit.
static void ff_note_memfd_map(uint64_t base, bool exec) {
    for (int i = 0; i < 16; i++) {
        if (g_ff_shm_ring_base[i] == base && g_ff_shm_ring_exec[i] != (exec?1:0)) {
            g_ff_memfd_dualmaps++;
            break;
        }
    }
    g_ff_shm_ring_base[g_ff_shm_ring_head] = base;
    g_ff_shm_ring_exec[g_ff_shm_ring_head] = exec ? 1 : 0;
    g_ff_shm_ring_head = (g_ff_shm_ring_head + 1) & 15;
}
// deferred user-frame free on smp. a frame unmapped from a shared address space may still sit in
// another core's tlb, so freeing it lets a stale writer corrupt a reused frame. quarantine
// until a shootdown started after the pte was cleared is acked by every cpu. the ring has
// its own leaf lock, taken under mm and never across a broadcast.
static constexpr int FQ_SLOTS = 16384;   // 64MB of frames in flight
static constexpr int FQ_MASK  = FQ_SLOTS - 1;
static uint64_t g_fq_phys[FQ_SLOTS];
static uint64_t g_fq_ms[FQ_SLOTS];
static uint64_t g_fq_seq[FQ_SLOTS];
static int g_fq_head = 0, g_fq_tail = 0;
static uint32_t g_fq_leaked = 0;         // unproven ring-full entries leaked, never freed
static bool g_fq_leak_logged = false;
static Spinlock g_fq_lock;               // protects the ring above
// a page-table frame riding the same ring. the entry is page-aligned, so bit 0 tags a table
// (see table_frame_quarantine).
static constexpr uint64_t FQ_TABLE = 1;
// kurono.mm.ptfree=0 means a page table is never freed at munmap.
// the flag is read once, and the vmm walk reader sections are armed only when it is on.
// it is armed at boot, before any user address space exists, so no cpu can be inside a
// walk that began while the switch was still off.
static bool g_ptfree = true, g_ptfree_read = false;
static bool ptfree_on() {
    if (!g_ptfree_read) {
        g_ptfree_read = true;
        bool req = !ls_boot_flag("kurono.mm.ptfree=0");
        // the prune is only excluded against the other PTE writers by the REAL
        // per-AS mm lock. with the mmap family or the fault reverted (either
        // coupled token) mm_lock_as is a no-op, so reclaim must stay off.
        bool mm_real = !mm_revert();
        g_ptfree = req && mm_real;
        g_ptfree = KernelVMM::SetPageTableReclaim(g_ptfree);   // may refuse (PCIDE)
        if (!g_ptfree) {
            SerialLogger::Log("[ptfree] disabled (");
            SerialLogger::Log(req ? "kurono.kls.mmap/fault=global" : "kurono.mm.ptfree=0");
            SerialLogger::Log(")\r\n");
        }
    }
    return g_ptfree;
}
// this frees quarantine entries past one tick that have an acked shootdown started
// after their ptes were cleared. on overflow it leaks unproven entries, and a table
// at the tail stops the drain.
static void quarantine_release_proven() {
    // bounded per call: the caller runs with g_fq_lock and therefore IF off, so
    // a 16k-entry drain would be a long IRQ-off window. the rest waits
    // for the next call; the overflow path gets a larger budget to make room.
    constexpr int AGED_BUDGET = 256, OVERFLOW_BUDGET = 2048;
    uint64_t now = Timer::GetRealMs64();
    uint64_t safe_seq = SMP::TlbFlushFullSeq();
    if (__builtin_expect(g_mm_flushtest == 1, 0)) { safe_seq = ~0ull; now += 1000; }   // broken on purpose, see vmm.cpp
    // with one online cpu BroadcastTlbFlush is a no-op, so the epoch never
    // advances; the pruning cpu did the local cr3 reload (FlushTLB in the
    // unlink helper) and no other core exists, so age alone is the proof there.
    //
    const bool single = SMP::OnlineCount() <= 1;
    bool tbl_ok = KernelVMM::PageTableWalkQuiescent();
    int budget = AGED_BUDGET;
    while (budget-- > 0 && g_fq_tail != g_fq_head && now - g_fq_ms[g_fq_tail] >= 4 &&
           (single || safe_seq > g_fq_seq[g_fq_tail])) {
        uint64_t raw = g_fq_phys[g_fq_tail];
        bool tbl = (raw & FQ_TABLE) != 0;
        uint64_t qp = raw & ~FQ_TABLE;
        if (tbl && !tbl_ok) break;   // a walker may still hold its pointer
        if (!tbl && PMM::PtAudit() && KernelVMM::IsTableFrame(qp)) {
            static uint32_t s_qs = 0;
            if (s_qs++ < 16) {
                SerialLogger::Log("[PTAUDIT] quarantine-stale phys=0x");
                SerialLogger::LogHex64(qp);
                SerialLogger::Log("\r\n");
            }
            KernelVMM::PtHistory(qp);
        }
        KernelVMM::PtQuarantineRelease(qp);
        if (tbl) KernelVMM::TableFrameFreeNote(qp);   // clear the PTAUDIT table flag
        PMM::FreeFrame(qp);
        KernelVMM::PtQuarantineDone(qp);
        g_fq_tail = (g_fq_tail + 1) & FQ_MASK;
    }
    if (((g_fq_head + 1) & FQ_MASK) == g_fq_tail) {
        // full: the epoch proof alone is enough, age is just the cheap filter.
        budget = OVERFLOW_BUDGET;
        while (budget-- > 0 && g_fq_tail != g_fq_head && (single || safe_seq > g_fq_seq[g_fq_tail])) {
            uint64_t raw = g_fq_phys[g_fq_tail];
            bool tbl = (raw & FQ_TABLE) != 0;
            uint64_t qp = raw & ~FQ_TABLE;
            if (tbl && !tbl_ok) break;
            if (!tbl && PMM::PtAudit() && KernelVMM::IsTableFrame(qp)) {
                static uint32_t s_qs2 = 0;
                if (s_qs2++ < 16) {
                    SerialLogger::Log("[PTAUDIT] quarantine-stale phys=0x");
                    SerialLogger::LogHex64(qp);
                    SerialLogger::Log("\r\n");
                }
                KernelVMM::PtHistory(qp);
            }
            KernelVMM::PtQuarantineRelease(qp);
            if (tbl) KernelVMM::TableFrameFreeNote(qp);
            PMM::FreeFrame(qp);
            KernelVMM::PtQuarantineDone(qp);
            g_fq_tail = (g_fq_tail + 1) & FQ_MASK;
        }
    }
}
// counts the page tables unlinked since boot. a line is logged every 10 s when it has moved.
// it is logged from the drain, so no mm is held at that point.
static uint64_t g_ptf_tables = 0;
static uint64_t g_ptf_log_count = 0;
static uint32_t g_ptf_log_ms = 0;
static void ptfree_log_maybe() {
    if (g_ptf_tables == g_ptf_log_count) return;
    uint32_t now = Timer::GetRealMs();
    if (g_ptf_log_ms && (uint32_t)(now - g_ptf_log_ms) < 10000u) return;
    g_ptf_log_ms = now;
    g_ptf_log_count = g_ptf_tables;
    SerialLogger::Log("[ptfree] tables retired=");
    SerialLogger::LogDec((int)g_ptf_tables);
    SerialLogger::Log("\r\n");
}
// release what the last broadcast proved; call with mm released.
static void quarantine_drain() {
    {
        SpinLockGuard _g(g_fq_lock);
        quarantine_release_proven();
    }
    ptfree_log_maybe();
}
// the shared pages of ext4 files are in ls_e4map.cpp. a page is written back with no mm lock
// held: declare this before the MmLock, so that it runs after the lock is released.
struct E4MapDrainOnExit { ~E4MapDrainOnExit() { e4map_drain(); } };

// one displaced frame; called with mm held (syscall or fault context), which
// is why it never broadcasts.
static void user_frame_quarantine(uint64_t phys) {
    if (!phys) return;
    phys &= ~(uint64_t)(PAGE_SIZE - 1);
    if (PMM::PtAudit() && KernelVMM::IsTableFrame(phys)) {
        static uint32_t s_qt = 0;
        if (s_qt++ < 16) {
            SerialLogger::Log("[PTAUDIT] quarantine-table phys=0x");
            SerialLogger::LogHex64(phys);
            SerialLogger::Log("\r\n");
        }
        KernelVMM::PtHistory(phys);
        return;
    }
    if (SMP::OnlineCount() <= 1) { PMM::FreeFrame(phys); return; }
    if (PMM::PtTrace())
        KernelVMM::PtQuarantineEvent(phys, (uint64_t)(uintptr_t)__builtin_return_address(0));
    uint64_t now = Timer::GetRealMs64();
    uint64_t stamp = SMP::TlbFlushStartSeq();
    {
        SpinLockGuard _g(g_fq_lock);
        quarantine_release_proven();
        if (((g_fq_head + 1) & FQ_MASK) == g_fq_tail) {
            // still no proof for the oldest entry: leak it rather than free it
            // unproven (fault context, or the broadcast timed out on a wedged
            // peer). one slot is enough for this enqueue.
            g_fq_leaked++;
            g_fq_tail = (g_fq_tail + 1) & FQ_MASK;
        }
        g_fq_phys[g_fq_head] = phys;
        g_fq_ms[g_fq_head]   = now;
        g_fq_seq[g_fq_head]  = stamp;
        g_fq_head = (g_fq_head + 1) & FQ_MASK;
    }
    if (g_fq_leaked && !g_fq_leak_logged) {
        g_fq_leak_logged = true;
        SerialLogger::Log("[tlbq] quarantine overflow: leaked frames=");
        SerialLogger::LogDec((int)g_fq_leaked);
        SerialLogger::Log(" (unproven, never freed)\r\n");
    }
}

// many of them, one take of the lock. bit 0 of an entry is not part of the address
static void user_frames_quarantine(const uint64_t* phys, uint32_t n) {
    if (!n) return;
    if (SMP::OnlineCount() <= 1) { for (uint32_t i = 0; i < n; i++) PMM::FreeFrame(phys[i] & ~(uint64_t)(PAGE_SIZE - 1)); return; }
    const uint64_t now = Timer::GetRealMs64(), stamp = SMP::TlbFlushStartSeq();
    uint32_t leaked = 0;
    {
        SpinLockGuard _g(g_fq_lock);
        quarantine_release_proven();
        for (uint32_t i = 0; i < n; i++) {
            if (((g_fq_head + 1) & FQ_MASK) == g_fq_tail) quarantine_release_proven();
            if (((g_fq_head + 1) & FQ_MASK) == g_fq_tail) { g_fq_leaked++; leaked++; g_fq_tail = (g_fq_tail + 1) & FQ_MASK; }
            g_fq_phys[g_fq_head] = phys[i] & ~(uint64_t)(PAGE_SIZE - 1);
            g_fq_ms[g_fq_head]   = now;
            g_fq_seq[g_fq_head]  = stamp;
            g_fq_head = (g_fq_head + 1) & FQ_MASK;
        }
    }
    if (leaked && !g_fq_leak_logged) {
        g_fq_leak_logged = true;
        SerialLogger::Log("[tlbq] quarantine overflow: leaked frames=");
        SerialLogger::LogDec((int)g_fq_leaked);
        SerialLogger::Log(" (unproven, never freed)\r\n");
    }
}

// a page table that munmap just unlinked. its entries are gone from the tree, but another cpu
// may still hold its address in a paging structure cache, or be suspended inside a software walk.
// the ring's epoch check covers the hardware caches, and the drain's PageTableWalkQuiescent()
// check covers the software pointer. the caller holds mm.
static void table_frame_quarantine(uint64_t phys) {
    if (!phys) return;
    phys &= ~(uint64_t)(PAGE_SIZE - 1);
    // EVERY table goes through the ring, even on one online cpu: the pruning
    // cpu's own paging-structure cache needed the local cr3 reload and the
    // release path is what proves it.
    if (PMM::PtTrace())
        KernelVMM::PtQuarantineEvent(phys, (uint64_t)(uintptr_t)__builtin_return_address(0));
    uint64_t now = Timer::GetRealMs64();
    uint64_t stamp = SMP::TlbFlushStartSeq();   // read AFTER the unlink
    {
        SpinLockGuard _g(g_fq_lock);
        quarantine_release_proven();
        if (((g_fq_head + 1) & FQ_MASK) == g_fq_tail) {
            // no proof for the oldest entry and the ring is full: leak one slot
            // rather than overwrite an entry (step C's enqueue rule).
            g_fq_leaked++;
            g_fq_tail = (g_fq_tail + 1) & FQ_MASK;
        }
        g_fq_phys[g_fq_head] = phys | FQ_TABLE;
        g_fq_ms[g_fq_head]   = now;
        g_fq_seq[g_fq_head]  = stamp;
        g_fq_head = (g_fq_head + 1) & FQ_MASK;
    }
    if (g_fq_leaked && !g_fq_leak_logged) {
        g_fq_leak_logged = true;
        SerialLogger::Log("[tlbq] quarantine overflow: leaked frames=");
        SerialLogger::LogDec((int)g_fq_leaked);
        SerialLogger::Log(" (unproven, never freed)\r\n");
    }
}

// the mm section is scoped to one address space. with kurono.kls.mmap=global, mm_lock_as does
// nothing, and this takes the single global g_mmap_lock instead.
// flush() releases the section for the broadcast and retakes it, so the TLB shootdown never runs
// under mm (LOCK_ORDER 3).
static int parked_frames() { return (g_fq_head - g_fq_tail) & FQ_MASK; }
static void mmap_pend_proven(uint64_t as, uint64_t round);
// a call that found the page already as it wants it must not return while the round of the call
// that made it so is still on its way (linux ends the round before it lets go of the lock). rounds
// on their way per stripe, counted under the lock; and the number of a round that gave up, until a
// full round after it is through.
static volatile uint32_t g_mm_open[1024];
static volatile uint64_t g_mm_failed[1024];
static uint64_t g_mm_owed_n = 0;
// before the lock is let go of with a round to come, and after that round
static void mm_round_begin(uint64_t as) { if (as) __atomic_add_fetch(&g_mm_open[mm_stripe(as)], 1u, __ATOMIC_SEQ_CST); }
static void mm_round_end(uint64_t as, bool ok) {
    if (!as) return;
    const int s = mm_stripe(as);
    if (!ok) {
        const uint64_t now = SMP::TlbFlushStartSeq();
        uint64_t f = __atomic_load_n(&g_mm_failed[s], __ATOMIC_SEQ_CST);
        while (f < now && !__atomic_compare_exchange_n(&g_mm_failed[s], &f, now, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { }   // only ever up
    }
    __atomic_sub_fetch(&g_mm_open[s], 1u, __ATOMIC_SEQ_CST);
}
static_assert(sizeof(g_mm_lock) / sizeof(g_mm_lock[0]) <= 1024, "g_mm_open");
static uint16_t g_mmap_revert_depth[SMP_MAX_CPUS];   // g_mmap_lock is not reentrant
class MmLock {
public:
    explicit MmLock(uint64_t as) : as_(as) {
        held_ = mm_lock_as(as_);
        if (!held_ && as_ && mm_revert()) {
            uint32_t c = mm_cpu();
            if (!g_mmap_revert_depth[c]) g_mmap_lock.Lock();
            g_mmap_revert_depth[c]++;
            glob_ = true;
        }
    }
    ~MmLock() { if (owe_) flush(false); unlock(); }
    // a frame was displaced: every way out of the call makes the round
    void owe() { owe_ = true; }
    // at the end of a call that changes mappings
    void settle(bool changed) {
        const bool other = owed();
        if (other) KernelVMM::FlushTLB();   // the page the other call cleared may be in our own tlb: a round asks only the others
        second_ = other && !changed;
        if (changed || owe_ || other) flush();
    }
    bool owed() const {
        if (!g_mm_flushas || !as_ || SMP::OnlineCount() <= 1) return false;
        const int s = mm_stripe(as_);
        // a round that gives up notes that first and then counts itself out: look the other way round
        const bool open = __atomic_load_n(&g_mm_open[s], __ATOMIC_SEQ_CST) != 0;
        const uint64_t f = __atomic_load_n(&g_mm_failed[s], __ATOMIC_SEQ_CST);
        const bool r = open || (f && SMP::TlbFlushFullSeq() <= f);
        if (r) __atomic_add_fetch(&g_mm_owed_n, 1ull, __ATOMIC_RELAXED);
        return r;
    }
    void unlock() {
        if (held_) { mm_unlock_as(as_); held_ = false; }
        if (glob_) {
            uint32_t c = mm_cpu();
            if (g_mmap_revert_depth[c] && --g_mmap_revert_depth[c] == 0) g_mmap_lock.Unlock();
            glob_ = false;
        }
    }
    // drop the mapping, shoot down, release the frames the flush has cleared, then take the
    // lock again. only cpus that run this address space can hold its translations, so the
    // full round for parked frames runs once by the heartbeat (mm_proof_tick), or here.
    void flush(bool retake = true) {
        owe_ = false;
        mm_round_begin(as_);
        unlock();
        if (__builtin_expect(g_mm_flushtest == 3 || (g_mm_flushtest == 4 && !second_), 0)) for (const uint64_t t0 = Timer::GetRealMs64(); Timer::GetRealMs64() - t0 < 3;) __asm__ volatile("pause");
        uint64_t round = 0;
        bool done = true;
        if (__builtin_expect(g_mm_flushtest == 1, 0)) {
            // no round at all: tools/mmtest/mmgone must fail then
        } else if (g_mm_flushas && as_ && Scheduler::SchedV2() && parked_frames() < FQ_SLOTS / 4 && SMP::FlushSpace(as_, 1000, g_mmap_reuse ? &round : nullptr)) {
            if (g_mmap_reuse) mmap_pend_proven(as_, round);
        } else {
            const uint64_t before = SMP::TlbFlushStartSeq();
            SMP::BroadcastTlbFlush();
            // munmap, mprotect, madvise and a fixed mmap return to a program that counts on every
            // thread seeing the change. a round that gave up is no answer: ask those cpus again.
            if (g_cow_flush && as_ && SMP::TlbFlushFullSeq() <= before) done = SMP::FlushSpace(as_, 1000);
        }
        mm_round_end(as_, done);
        quarantine_drain();
        if (!retake) return;
        if (as_ && !mm_revert()) { held_ = mm_lock_as(as_); }
        else if (as_ && mm_revert()) {
            uint32_t c = mm_cpu();
            if (!g_mmap_revert_depth[c]) g_mmap_lock.Lock();
            g_mmap_revert_depth[c]++;
            glob_ = true;
        }
    }
private:
    uint64_t as_;
    bool owe_ = false;
    bool second_ = false;   // test only
    bool held_ = false;
    bool glob_ = false;
};

static uint64_t user_leaf(uint64_t as, uint64_t va);
// returns true when at least one page was cleared: the caller must broadcast
// (and drain the quarantine) after it releases mm - the final shootdown is not
// taken here any more (LOCK_ORDER 3).
static uint32_t g_fmap_unmaps = 0;   // shared file frames unmapped so far
// the round in the middle of a big unmap, with the lock let go of. a second call on these pages
// finds them gone while it is on its way
static void unmap_round(uint64_t as) {
    mm_round_begin(as);
    mm_unlock_as(as);
    if (__builtin_expect(g_mm_flushtest == 3, 0)) for (const uint64_t t0 = Timer::GetRealMs64(); Timer::GetRealMs64() - t0 < 3;) __asm__ volatile("pause");
    const uint64_t before = SMP::TlbFlushStartSeq();
    SMP::BroadcastTlbFlush();
    mm_round_end(as, SMP::TlbFlushFullSeq() > before || SMP::OnlineCount() <= 1);
    quarantine_drain();
    mm_lock_as(as);
}
static bool unmap_user_range(Process* proc, uint64_t start, uint64_t end,
                             uint64_t* kept_lo = nullptr, uint64_t* kept_hi = nullptr,
                             uint64_t* proof_seq = nullptr) {
    if (!proc || start >= end) return false;
    if (proof_seq) *proof_seq = MMAP_PROOF_NONE;

    Process* const stack_owner = Scheduler::FindStackOwnerInRange(proc->address_space, proc, start, end);   // once, it walks all tasks
    // stray-writer detector: does this unmap cover the LIVE saved rsp of a
    // DIFFERENT thread sharing this address space? that thread's stack top is
    // about to be freed + refaulted-to-zero under it = the STKCORRUPT
    // pointer->0 stomp. log it (throttled) with both pids so the culprit
    // syscall + victim are named.
    {
        static uint32_t s_unmapwarn = 0;
        static uint32_t s_unmap_t0 = 0;
        static int s_perboot = -1;
        if (s_perboot < 0) s_perboot = ls_boot_flag("kurono.tracebudget=boot") ? 1 : 0;
        if (!s_perboot && (uint32_t)(Timer::GetTicks() - s_unmap_t0) >= 60000u) {   // budget per minute, not per boot
            s_unmap_t0 = Timer::GetTicks();
            s_unmapwarn = 0;
        }
        if (s_unmapwarn < 12) {
            Process* victim = stack_owner;
            if (victim) {
                s_unmapwarn++;
                SerialLogger::Log("[UNMAPSTACK] unmapper pid=");
                SerialLogger::LogDec((int)proc->pid);
                SerialLogger::Log(" range=");
                SerialLogger::LogHex64(start);
                SerialLogger::Log("..");
                SerialLogger::LogHex64(end);
                SerialLogger::Log(" COVERS live rsp of pid=");
                SerialLogger::LogDec((int)victim->pid);
                SerialLogger::Log(" rsp=");
                SerialLogger::LogHex64(victim->user_frame.rsp);
                SerialLogger::Log(" vstate=");
                SerialLogger::LogDec((int)victim->state);
                SerialLogger::Log(" voncpu=");
                SerialLogger::LogDec((int)victim->on_cpu);
                SerialLogger::Log("\r\n");
            }
        }
    }

    uint64_t page_start = align_down_u64(start, PAGE_SIZE);
    uint64_t page_end = align_up_u64(end, PAGE_SIZE);
    bool any = false;
    bool multi = SMP::OnlineCount() > 1;
    uint32_t batched = 0;
    uint64_t quarantined_user = 0;   // user leaves cleared without a free
    // does this address space have another live thread whose in-use stack this
    // range covers? if so, per-page skip the in-use stack pages (see below).
    // the cheap pre-check avoids the per-page scheduler walk on the common case
    // (no overlap). window: the freed range can be at most this big, so a live
    // rsp anywhere in it makes [rsp, rsp+range] the in-use span to protect.
    bool guard_stack = (page_end - page_start) <= (16ULL << 20) && stack_owner != nullptr;
    const bool runs = multi && !guard_stack;
    for (uint64_t page = page_start; page < page_end; page += PAGE_SIZE) {
        if (runs) {   // a page table at a time
            uint64_t fr[128];
            uint32_t got = 0, packed = 0;
            const uint64_t left = (page_end - page) / PAGE_SIZE;
            const uint64_t did = KernelVMM::UnmapUserRun(proc->address_space, page, left < 128 ? (uint32_t)left : 128u, fr, &got, &packed);
            if (did) {
                if (packed) any = true;   // the range changed: the caller has to do its round
                if (got) {
                    const bool files = e4map_any() || g_fmap_live;
                    for (uint32_t i = 0; i < got; i++) {
                        if (fr[i] & 1) quarantined_user++;
                        if (!files) continue;
                        e4map_unmapping(fr[i] & ~1ull);
                        if (g_fmap_live && fmap_locate(fr[i] & ~1ull, nullptr) >= 0) __atomic_add_fetch(&g_fmap_unmaps, 1u, __ATOMIC_RELAXED);
                    }
                    user_frames_quarantine(fr, got);
                    any = true;
                    batched += got;
                    if (batched >= 2048) { batched = 0; if (!g_mmap_noflush) unmap_round(proc->address_space); }
                }
                page += (did < left ? did : left) * PAGE_SIZE - PAGE_SIZE;
                continue;
            }
        }
        // only the program's own pages: the kernel's low view of ram answers QueryMapping too, a
        // large page with frame = address, so only a user leaf counts. a program maps PROT_NONE
        // at 0x1000 to 0x3fff each start, which must not free frames 1 to 3.
        uint64_t phys = user_leaf(proc->address_space, page);
        if (!phys) {
            // packed away by kmemx: gone as well, or madvise would bring the old bytes back
            if (KernelVMM::KmemxIsCompressed(proc->address_space, page)) { KernelVMM::UnmapPageInAddressSpace(proc->address_space, page, true); any = true; }
            continue;
        }
        // never free a page that is live stack of a running or on_cpu thread in this
        // space. firefox can munmap a worker's stack while it runs, zeroing its return address.
        if (guard_stack &&
            Scheduler::PageIsLiveStack(proc->address_space, proc, page, page_end - page_start)) {
            // this reports the exact kept span so only that span stays claimed. trimming the
            // region left a hole the next thread's stack chose, putting two threads on one stack.
            if (kept_lo && page < *kept_lo) *kept_lo = page;
            if (kept_hi && page > *kept_hi) *kept_hi = page;
            continue;
        }
        // with other cores online, unmap quarantines the frame instead of freeing it, so a
        // stale tlb entry cannot alias a reused frame. this also uncharges the memory.max ledger.
        uint64_t leaf_flags = multi ? KernelVMM::QueryPageFlagsInAddressSpace(proc->address_space, page) : 0;
        // an ext4 MAP_SHARED page: its writeback is queued here and drained off the mm
        // stripe (the ext4 writer token must not be taken under mm). the mapping's own
        // frame reference is dropped below like any page's, the page set keeps its.
        e4map_unmapping(phys);
        if (g_fmap_live && fmap_locate(phys, nullptr) >= 0)
            __atomic_add_fetch(&g_fmap_unmaps, 1u, __ATOMIC_RELAXED);   // written back after mm is dropped
        KernelVMM::UnmapPageInAddressSpace(proc->address_space, page, !multi);
        if (multi) {
            if (leaf_flags & PTE_USER) quarantined_user++;
            user_frame_quarantine(phys);
            // a huge unmap flushes the quarantine every 2048 frames so queued entries gain
            // epoch proof. the mm lock is released across the broadcast.
            if (++batched >= 2048) {
                batched = 0;
                if (!g_mmap_noflush) unmap_round(proc->address_space);
            }
        }
        any = true;
        if (Scheduler::GetCurrentProcess() == proc) {
            KernelVMM::InvalidatePage(page);
        }
    }
    // unlinks the page tables this range just emptied, and retires their frames through the same
    // quarantine. this still runs under the caller's mm. the caller's flush() covers the epoch, and
    // the drain's walk quiescence check confirms that no cpu is suspended in a walk. only then is a
    // table reused.
    if (any && ptfree_on()) {
        uint64_t tframes[64];
        int tn = KernelVMM::UnlinkEmptyTablesInAddressSpace(proc->address_space,
                                                            page_start, page_end,
                                                            tframes, 64);
        if (tn > 0) g_ptf_tables += (uint64_t)tn;
        for (int ti = 0; ti < tn; ti++) table_frame_quarantine(tframes[ti]);
    }
    // a fully acked flush advances the epoch that lets the quarantine release frames.
    // kurono.mmap.reuse hands the caller the epoch stamp, read after the ptes are clear.
    if (proof_seq && multi) *proof_seq = SMP::TlbFlushStartSeq();
    if (quarantined_user)
        Cgroup::UnchargeUserPages(proc->address_space, quarantined_user * PAGE_SIZE);   // one ledger take
    return any;
}

static bool ensure_heap_region(LinuxProcess* proc, Process* task, uint64_t new_break,
                               bool* cleared = nullptr) {
    if (!proc || !task) return false;
    if (cleared) *cleared = false;

    uint64_t region_start = align_up_u64(proc->brk_base, PAGE_SIZE);
    uint64_t region_end = align_up_u64(new_break, PAGE_SIZE);
    UserMemoryRegion* region = find_region_by_flag(task, USER_REGION_HEAP);

    if (region_end <= region_start) {
        if (region && region->active) {
            if (unmap_user_range(task, region->start, region->end) && cleared) *cleared = true;
            region->active = false;
        }
        return true;
    }

    if (!region) {
        region = add_region(task, region_start, region_end,
                            PTE_USER | PTE_WRITABLE | PTE_NX,
                            USER_REGION_DEMAND_ZERO | USER_REGION_HEAP);
        return region != nullptr;
    }

    if (region_end < region->end) {
        if (unmap_user_range(task, region_end, region->end) && cleared) *cleared = true;
    }
    region->start = region_start;
    region->end = region_end;
    region->page_flags = PTE_USER | PTE_WRITABLE | PTE_NX;
    region->flags = USER_REGION_DEMAND_ZERO | USER_REGION_HEAP;
    region->active = true;
    return true;
}

// each thread has its own region list, so a thread could pick a base a sibling
// already owned. this checks all tasks sharing the address space.
static bool region_overlaps_cross_thread(Process* proc, uint64_t start, uint64_t end) {
    if (!proc) return false;
    // every thread's regions live on the leader's table, so one scan covers the group.
    // the old loop re-scanned it per sibling and cost threads times regions.
    return region_overlaps(proc, start, end);
}

// the destroy hook posts the dead root in a lock-free slot, and the next mmap
// purges it under the lock. a full array sets g_dead_all.
static constexpr int MMAP_DEAD_SLOTS = 32;
static volatile uint64_t g_dead_key[MMAP_DEAD_SLOTS];
static volatile uint32_t g_dead_all = 0;
static void mmap_holes_forget(uint64_t as);
void mmap_dead_post(uint64_t as) {
    if (!g_mmap_reuse || !as) return;
    for (int i = 0; i < MMAP_DEAD_SLOTS; i++) {
        uint64_t z = 0;
        if (__atomic_compare_exchange_n(&g_dead_key[i], &z, as, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }
    __atomic_store_n(&g_dead_all, 1u, __ATOMIC_RELEASE);
}
// caller holds g_hole_lock.
static void mmap_dead_drain_locked() {
    if (__atomic_load_n(&g_dead_all, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_dead_all, 0u, __ATOMIC_RELEASE);
        g_hole_n = 0; g_pend_n = 0;
    }
    for (int i = 0; i < MMAP_DEAD_SLOTS; i++) {
        uint64_t k = __atomic_load_n(&g_dead_key[i], __ATOMIC_ACQUIRE);
        if (!k) continue;
        k = __atomic_exchange_n(&g_dead_key[i], 0ull, __ATOMIC_ACQ_REL);
        if (k) mmap_holes_forget(k);
    }
}
static void mmap_holes_forget(uint64_t as) {
    for (int i = 0; i < g_hole_n; ) {
        if (g_holes[i].as == as) g_holes[i] = g_holes[--g_hole_n];
        else i++;
    }
    for (int i = 0; i < g_pend_n; ) {
        if (g_pend[i].as == as) g_pend[i] = g_pend[--g_pend_n];
        else i++;
    }
}
// the cache operations take the table as parameters so the self-test can run
// them on a private instance and never touch the live g_holes.
static void hole_insert_in(MmapHole* H, int* N, uint64_t* C, uint64_t as, uint64_t start, uint64_t end) {
    if (start >= end) return;
    if (end - start < PAGE_SIZE) return;
    // union with every touching or overlapping hole. real munmaps can cover a
    // range that laps a previously freed hole; leaving two overlapping entries
    // would hand the same va out twice.
    for (;;) {
        int hit = -1;
        for (int i = 0; i < *N; i++) {
            MmapHole& h = H[i];
            if (h.as != as) continue;
            if (h.start <= end && start <= h.start + h.len) { hit = i; break; }
        }
        if (hit < 0) break;
        if (H[hit].start < start) start = H[hit].start;
        if (H[hit].start + H[hit].len > end) end = H[hit].start + H[hit].len;
        H[hit] = H[--*N];
    }
    if (*N < MMAP_HOLES) {
        H[*N].as = as; H[*N].start = start; H[*N].len = end - start;
        (*N)++; (*C)++;
        return;
    }
    int small = 0;
    for (int i = 1; i < *N; i++) if (H[i].len < H[small].len) small = i;
    H[small].as = as; H[small].start = start; H[small].len = end - start;
    (*C)++;
}
static void mmap_hole_insert(uint64_t as, uint64_t start, uint64_t end) {
    if (!g_mmap_reuse) return;
    SpinLockGuard _h(g_hole_lock);
    hole_insert_in(g_holes, &g_hole_n, &g_hole_cached, as, start, end);
}

// consume a cached hole: exact length first, else the smallest that fits. the
// caller runs the belts; a rejected candidate was already dropped.
static bool hole_find_in(MmapHole* H, int* N, uint64_t as, uint64_t length, uint64_t* out_start) {
    int idx = -1, best = -1;
    for (int i = 0; i < *N; i++) {
        if (H[i].as != as) continue;
        if (H[i].len == length) { idx = i; break; }
        if (H[i].len >= length && (best < 0 || H[i].len < H[best].len)) best = i;
    }
    if (idx < 0) idx = best;
    if (idx < 0) return false;
    *out_start = H[idx].start;
    if (H[idx].len == length) H[idx] = H[--*N];
    else { H[idx].start += length; H[idx].len -= length; }
    return true;
}
static bool mmap_hole_find_as(uint64_t as, uint64_t length, uint64_t* out_start) {
    SpinLockGuard _h(g_hole_lock);
    return hole_find_in(g_holes, &g_hole_n, as, length, out_start);
}
static bool mmap_hole_find(Process* task, uint64_t length, uint64_t* out_start) {
    if (!g_mmap_reuse || !task) return false;
    return mmap_hole_find_as(task->address_space, length, out_start);
}
// the same three checks the bump loop runs, factored so a hole candidate gets them
// too. past (optional): where the big page in the way ends, 0 if it was something else.
static bool mmap_candidate_ok(Process* task, uint64_t base, uint64_t length, uint64_t* past = nullptr) {
    // cross-thread: never hand back a range a SIBLING thread (same cr3, own
    // regions[]) already owns -- that collision gave two thread stacks one
    // address and corrupted control flow under the futex storm.
    bool clash = region_overlaps_cross_thread(task, base, base + length);
    // this never hands out a range holding a live sibling's in-use stack, even when
    // the table says free. strict containment only, not the old 256 KB margin.
    if (!clash) {
        Process* victim = Scheduler::FindStackOwnerInRange(
            task->address_space, nullptr, base, base + length);
        if (victim) {
            static uint32_t s_reuse_logs = 0;
            if (s_reuse_logs < 12) {
                s_reuse_logs++;
                SerialLogger::Log("[STKREUSE] victim=");
                SerialLogger::LogDec((int)victim->pid);
                SerialLogger::Log(" base=");
                SerialLogger::LogHex64(base);
                SerialLogger::Log(" len=");
                SerialLogger::LogHex64(length);
                SerialLogger::Log("\r\n");
            }
            clash = true;
        }
    }
    // this never hands out a range that still has present ptes, even when the table
    // says free. it scans stack-sized ranges fully and samples big ones.
    uint64_t hit_at = 0;
    const int hit = clash ? 0 : KernelVMM::AnyMapped(task->address_space, base, align_up_u64(length, PAGE_SIZE) / PAGE_SIZE, &hit_at);
    if (hit) {
        uint64_t stride = (length <= (256ull << 10)) ? PAGE_SIZE
                          : align_up_u64(length / 32, PAGE_SIZE);
        for (uint64_t o = 0; o < length; o += stride) {
            uint64_t pv = hit == 1 ? hit_at : base + o;   // the walk found one: that is it, sampled or not
                // only a user page is a clash, because a fresh space carries the supervisor
                // identity map. above that ceiling a present supervisor page is a live kernel mapping too.
            bool pv_present = KernelVMM::QueryMappingInAddressSpace(task->address_space, pv);
            bool pv_user = pv_present &&
                (KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, pv) & PTE_USER);
            if (hit == 1 || (pv_present && (pv_user || pv >= PMM::IDENTITY_CEIL_BYTES))) {
                static uint32_t s_clash_logs = 0;
                if (s_clash_logs < 12) {
                    s_clash_logs++;
                    SerialLogger::Log("[MMAPCLASH] pid=");
                    SerialLogger::LogDec((int)task->pid);
                    SerialLogger::Log(" base=");
                    SerialLogger::LogHex64(base);
                    SerialLogger::Log(" len=");
                    SerialLogger::LogHex64(length);
                    SerialLogger::Log(" presentva=");
                    SerialLogger::LogHex64(pv);
                    SerialLogger::Log("\r\n");
                }
                clash = true;
                if (past) {
                    uint64_t w[4];
                    KernelVMM::RawWalk(task->address_space, pv, w);
                    const uint64_t sz = (w[1] & PTE_HUGE) ? 1ull << 30 : (w[2] & PTE_HUGE) ? 2ull << 20 : 0;
                    if (sz) *past = (pv | (sz - 1)) + 1;
                }
                break;
            }
        }
    }
    return !clash;
}
// this caches a just-unmapped range only when it is pure user arena. a range with
// a live clear_child_tid inside is never cached.
static bool g_mmap_noctid = false;   // TEST-ONLY kurono.mmap.reuse.noctid=1: T4 must then fail
static bool mmap_range_has_ctid(uint64_t as, uint64_t start, uint64_t end) {
    if (g_mmap_noctid) return false;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        Process* t = lp ? lp->task : nullptr;
        if (!t || t->address_space != as) continue;
        uint64_t c = t->clear_child_tid;
        if (c && c + 4 > start && c < end) return true;
    }
    return false;
}
static uint64_t g_hole_ctid_skip = 0;
// a flush of one space that began after these ranges were cleared proves them for that space
static void mmap_pend_proven(uint64_t as, uint64_t round) {
    if (!g_pend_n) return;
    SpinLockGuard _h(g_hole_lock);
    for (int i = 0; i < g_pend_n; i++) if (g_pend[i].as == as && g_pend[i].seq < round) g_pend[i].seq = 0;
}
static void mmap_pend_drain() {
    SpinLockGuard _h(g_hole_lock);
    mmap_dead_drain_locked();
    if (!g_pend_n) return;
    uint64_t full = SMP::TlbFlushFullSeq();
    for (int i = 0; i < g_pend_n; ) {
        if (full > g_pend[i].seq || !g_pend[i].seq) {
            MmapPend q = g_pend[i];
            g_pend[i] = g_pend[--g_pend_n];
            if (!mmap_range_has_ctid(q.as, q.start, q.end))
                hole_insert_in(g_holes, &g_hole_n, &g_hole_cached, q.as, q.start, q.end);
            else g_hole_ctid_skip++;
            g_hole_pend_late++;
        } else i++;
    }
}
// proof = the stamp unmap_user_range handed back for this range. halted cpus: the
// v2 flush counts a cpu observed halted as done. a halted ap sits on the kernel
// cr3 (LoadKernelCr3 runs before it publishes idle, with interrupts off), so it
// holds no translation of this address space, and its next entry into user code
// writes cr3 (no pcid), which loads fresh tables written before this point.
static void mmap_hole_munmap_insert(Process* task, uint64_t start, uint64_t end,
                                    uint64_t proof) {
    if (!g_mmap_reuse || !task || start >= end) return;
    if (mm_arena(task)->next_mmap_base < (1ull << 32)) return;
    if (start < PMM::IDENTITY_CEIL_BYTES) return;
    if (end > mm_arena(task)->next_mmap_base) return;
    if (PMM::IsUserOverlayRange(start, end)) return;
    if (PMM::IsInImageWindow(start) || PMM::IsInImageWindow(end - PAGE_SIZE)) return;
    const char* fam = KldBroker::FamilyOfAddressSpace(task->address_space);
    if (fam && fam[0]) return;
    mmap_pend_drain();
    if (mmap_range_has_ctid(task->address_space, start, end)) { g_hole_ctid_skip++; return; }
    // TEST-ONLY noflush arm skips the shootdown, so no proof can ever come.
    if (g_mmap_noflush || proof == MMAP_PROOF_NONE || SMP::TlbFlushFullSeq() > proof) {
        mmap_hole_insert(task->address_space, start, end);
        return;
    }
    SpinLockGuard _h(g_hole_lock);   // the list is one for all spaces, the mm lock is per space
    g_hole_flush_unacked++;
    if (g_pend_n >= MMAP_PENDS) { g_hole_pend_drop++; return; }
    g_pend[g_pend_n].as = task->address_space;
    g_pend[g_pend_n].start = start;
    g_pend[g_pend_n].end = end;
    g_pend[g_pend_n].seq = proof;
    g_pend_n++;
}

// the live threads' clear_child_tid addresses inside the mmap arena, collected once per
// choose call; more than 32 of them fall back to the full scan per candidate.
struct CtidSet { uint64_t v[96]; int n; bool over; bool built; };
static void ctid_build(uint64_t as, CtidSet* s) {
    s->n = 0; s->over = false; s->built = true;
    if (g_run_bits) {   // the program's own tasks, not every record of the system
        uint64_t w[96];
        const int n = Scheduler::TidWords(as, w, 96);
        if (n > 96) s->over = true;
        for (int i = 0; i < n && i < 96; i++) {
            if (w[i] < PMM::IDENTITY_CEIL_BYTES) continue;   // libc data etc: never in the arena
            if (s->n < 96) s->v[s->n++] = w[i]; else s->over = true;
        }
        return;
    }
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        Process* t = lp ? lp->task : nullptr;
        if (!t || t->address_space != as) continue;
        uint64_t c = t->clear_child_tid;
        if (c < PMM::IDENTITY_CEIL_BYTES) continue;     // libc data etc: never in the arena
        if (s->n < 96) s->v[s->n++] = c; else s->over = true;
    }
}
static bool ctid_set_hit(const CtidSet& s, uint64_t as, uint64_t start, uint64_t end) {
    for (int i = 0; i < s.n; i++) if (s.v[i] + 4 > start && s.v[i] < end) return true;
    return s.over ? mmap_range_has_ctid(as, start, end) : false;
}
// it counts auto placed hand outs whose base lies below the highest end handed out before in that
// address space (a lagging pointer), how many of those overlap a range some thread unmapped earlier,
// and how many held a live thread's clear_child_tid. it runs under g_mmap_lock.
struct AuditAs { uint64_t as, hi; };
struct AuditUn { uint64_t as, s, e; };
static AuditAs g_aud_as[8];
static AuditUn* g_aud_un = nullptr;
static uint32_t g_aud_un_n = 0;
static constexpr uint32_t AUD_UN = 8192;
static uint64_t g_aud_auto = 0, g_aud_below = 0, g_aud_ovl = 0, g_aud_ctid = 0;
static void mm_audit_unmap(uint64_t as, uint64_t s, uint64_t e) {
    if (!g_aud_un) {      // allocated on first use: the heap is not ready at flag parse
        g_aud_un = (AuditUn*)KernelHeap::Alloc(sizeof(AuditUn) * AUD_UN);
        if (!g_aud_un) return;
        memset(g_aud_un, 0, sizeof(AuditUn) * AUD_UN);
    }
    AuditUn& u = g_aud_un[g_aud_un_n++ % AUD_UN];
    u.as = as; u.s = s; u.e = e;
}
static void mm_audit_handout(uint64_t as, uint64_t base, uint64_t len, bool ctid_hit) {
    int slot = -1;
    for (int i = 0; i < 8; i++) if (g_aud_as[i].as == as) { slot = i; break; }
    if (slot < 0) { for (int i = 0; i < 8; i++) if (!g_aud_as[i].as) { slot = i; g_aud_as[i].as = as; g_aud_as[i].hi = 0; break; } }
    if (slot < 0) { slot = (int)(g_aud_auto & 7); g_aud_as[slot].as = as; g_aud_as[slot].hi = 0; }
    g_aud_auto++;
    if (base < g_aud_as[slot].hi) {
        g_aud_below++;
        if (g_aud_un) {
            uint32_t n = g_aud_un_n < AUD_UN ? g_aud_un_n : AUD_UN;
            for (uint32_t i = 0; i < n; i++)
                if (g_aud_un[i].as == as && g_aud_un[i].s < base + len && base < g_aud_un[i].e) { g_aud_ovl++; break; }
        }
        if (ctid_hit) g_aud_ctid++;
    }
    if (base + len > g_aud_as[slot].hi) g_aud_as[slot].hi = base + len;
}

uint64_t choose_mmap_base(Process* task, uint64_t requested, uint64_t length,
                                 bool allow_reuse, uint64_t* hole_base_out) {
    if (hole_base_out) *hole_base_out = 0;
    uint64_t base = requested ? align_down_u64(requested, PAGE_SIZE)
                              : align_up_u64(mm_arena(task)->next_mmap_base, PAGE_SIZE);
    // a base inside the kernel identity map is hoisted above the ceiling in one step.
    // an i386 image cannot hoist and fails cleanly.
    const bool compat32 = mm_arena(task)->next_mmap_base < (1ull << 32);
    // a hint no program could be given is only a hint: place the map as if there
    // were none, as linux does. firefox 153's allocator asks at random addresses,
    // many above 47 bits, and got ENOMEM for each.
    if (g_mm_hintfall && requested) {
        const uint64_t top = compat32 ? (1ull << 32) : USER_MMAP_LIMIT;
        if (base >= top || length > top - base) {
            requested = 0;
            base = align_up_u64(mm_arena(task)->next_mmap_base, PAGE_SIZE);
        }
    }
    bool in_overlay = PMM::IsUserOverlayRange(base, align_up_u64(base + length, PAGE_SIZE));
    // in demand mode the low image window is virtual only, and only identity backed pages may
    // live there. so a hint in it is hoisted like any other identity range hint. in reserved mode
    // it is still a real overlay, as main uses it. the main stack overlay is not affected.
    if (in_overlay && !PMM::ImageWindowFullyReserved() &&
        (PMM::IsInImageWindow(base) ||
         PMM::IsInImageWindow(align_up_u64(base + length, PAGE_SIZE) - PAGE_SIZE))) {
        in_overlay = false;
    }
    if (base < PMM::IDENTITY_CEIL_BYTES && !in_overlay) {
        if (compat32) return 0;
        base = PMM::IDENTITY_CEIL_BYTES;
    }
    const uint64_t limit = compat32 ? (1ull << 32) : USER_MMAP_LIMIT;

    // L2: pure auto-placement may take a cached hole before the bump path. a
    // candidate that fails a belt is dropped (mmap_hole_find consumed it) and
    // logged once; after four failures fall back to the bump.
    if (allow_reuse && requested == 0 && g_mmap_reuse) {
        mmap_pend_drain();
        for (int tryn = 0; tryn < 4; tryn++) {
            uint64_t cand = 0;
            if (!mmap_hole_find(task, length, &cand)) break;
            if (mmap_range_has_ctid(task->address_space, cand, cand + length)) {
                g_hole_ctid_skip++;    // consumed from the cache, never handed out
                continue;
            }
            if (mmap_candidate_ok(task, cand, length)) {
                g_hole_hits++;
                if (hole_base_out) *hole_base_out = cand;
                return cand;
            }
            g_hole_rej++;
            static uint32_t s_rej_logs = 0;
            if (s_rej_logs < 8) {
                s_rej_logs++;
                SerialLogger::Log("[mmapreuse] reject va=0x"); SerialLogger::LogHex64(cand);
                SerialLogger::Log(" len=0x"); SerialLogger::LogHex64(length);
                SerialLogger::Log("\r\n");
            }
        }
        g_hole_bump++;
    }
    CtidSet cs;
    cs.built = false;
    const bool want_ctid = g_mm_ctidbelt && !g_mmap_noctid;
    while (base + length <= limit) {
        // a range a live thread's clear_child_tid points into is never handed out: that
        // thread writes a zero word there when it exits, long after the range may belong
        // to a new mapping (L3; unconditional, flag-independent). the thread list is read
        // once per call.
        if (want_ctid) {
            if (!cs.built) ctid_build(task->address_space, &cs);
            if (g_mm_ctidbelt && ctid_set_hit(cs, task->address_space, base, base + length)) {
                g_hole_ctid_skip++;
                base = align_up_u64(base + length + PAGE_SIZE, PAGE_SIZE);
                continue;
            }
        }
        uint64_t past = 0;
        if (mmap_candidate_ok(task, base, length, &past)) {
            if (g_mm_audit && requested == 0) {
                bool hit = false;
                if (!cs.built) ctid_build(task->address_space, &cs);
                hit = ctid_set_hit(cs, task->address_space, base, base + length);
                mm_audit_handout(task->address_space, base, length, hit);
            }
            // reported like a hole: the caller then leaves the pointer alone
            if (requested && hole_base_out && mm_stands_alone(task, base)) *hole_base_out = base;
            return base;
        }
        // go on behind the mapping that is in the way. one step of the wanted length at a
        // time crawled through all of it, each step a scan of the whole region table: a
        // firefox gc hint (1 mb) into the kernel's 1 gb identity pages above 1 tb held the
        // mm lock for 2 to 13 s, a kls holder waiting for it would have stopped the machine
        // as long. kurono.mmap.probe=old
        static int s_old = -1;
        if (s_old < 0) s_old = ls_boot_flag("kurono.mmap.probe=old") ? 1 : 0;
        if (!past) past = region_overlap_end(task, base, base + length);
        base = align_up_u64((!s_old && past > base ? past : base + length) + PAGE_SIZE, PAGE_SIZE);
    }
    return 0;
}

static bool split_or_trim_region(Process* task, UserMemoryRegion* region,
                                 uint64_t trim_start, uint64_t trim_end) {
    if (!task || !region || !region->active || trim_start >= trim_end) return false;

    if (trim_start <= region->start && trim_end >= region->end) {
        region->active = false;
        return true;
    }

    if (trim_start <= region->start) {
        region->start = trim_end;
        return true;
    }

    if (trim_end >= region->end) {
        region->end = trim_start;
        return true;
    }

    UserMemoryRegion* split = find_free_region_slot(task);
    if (!split) return false;

    *split = *region;
    split->start = trim_end;
    region->end = trim_start;
    return true;
}

// a memfd is a contiguous PMM allocation that a shared mmap maps without a copy.
uint32_t g_shm_pin_seq = 1;
// with kurono.wl.poolfree=0 a passed memfd is pinned forever (pins counted, no ids, no
// unpin), so the unpin paths return at once. g_shm_untracked counts passes beyond the
// 16 tracked ids, a safe leak shown in the memcensus line.
bool g_shm_poolfree = false;
uint32_t g_shm_untracked = 0;
// this side table records who made each memfd slot. firefox creates hundreds at
// startup, so the table is sized for a real session and sys_close reclaims slots.
LinuxShmObj g_linux_shm[LINUX_SHM_SLOTS];
LinuxShmMeta* g_linux_shm_meta = nullptr;   // allocated on the first memfd_create under fftrace

int shm_alloc_slot() {
    // atomic scan-and-claim: without the lock two cores read the same
    // `used==false` slot and both claim it -> aliased memfd objects (see g_shm_lock).
    // short leaf critical section (no alloc under it), so it can't stall a sibling.
    SpinLockGuard _g(g_shm_lock);
    for (int i = 0; i < LINUX_SHM_SLOTS; i++) {
        if (!g_linux_shm[i].used) {
            g_linux_shm[i].used = true;
            g_linux_shm[i].gen++;   // a new object, so a scan from an older release does not apply
            g_linux_shm[i].base = nullptr;
            g_linux_shm[i].size = 0;
            g_linux_shm[i].len = 0;
            g_linux_shm[i].cap = 0;
            g_linux_shm[i].refcount = 1;
            g_linux_shm[i].pins = 0;
            g_linux_shm[i].pin_n = 0;
            g_linux_shm[i].src_slot = 0; g_linux_shm[i].src_pin = 0;
            g_linux_shm[i].borrowed = false;
            return i;
        }
    }
    return -1;
}
LinuxShmObj* shm_slot(int idx) {
    if (idx < 0 || idx >= LINUX_SHM_SLOTS || !g_linux_shm[idx].used) return nullptr;
    return &g_linux_shm[idx];
}
// resolve a process fd to its shm object, or null when the fd isn't a memfd
LinuxShmObj* shm_for_fd(LinuxProcess* p, int fd) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return nullptr;
    if (!p->fds[fd].open || p->fds[fd].type != LFD_MEMFD) return nullptr;
    return shm_slot(p->fds[fd].backend_fd);
}

// this scans for any open fd still naming the memfd slot, because fork, exit and
// dup never maintained a refcount. mappings own their own frame references.
static bool shm_slot_referenced(int slot);
static uint32_t g_shm_released = 0;
static uint64_t g_shm_released_kb = 0;
void shm_maybe_release(int slot) {
    LinuxShmObj* s = shm_slot(slot);
    if (!s) return;
    // the reference scan runs outside g_shm_lock: remember which object it was made
    // for, and free only that one (two releasers that both scanned clean, then an
    // elided memfd_create claiming the slot between them, would otherwise lose the
    // new object to the second releaser).
    const uint32_t gen0 = __atomic_load_n(&s->gen, __ATOMIC_ACQUIRE);
    if (s->pins || shm_slot_referenced(slot)) {
        if (g_fftrace && !s->size) {     // item 8 probe: an unbacked slot kept alive
            static int s_keep = 0;
            if (s_keep++ < 16) {
                SerialLogger::Log("[memfdkeep] slot="); SerialLogger::LogDec(slot);
                SerialLogger::Log(" pins="); SerialLogger::LogDec((int)s->pins);
                SerialLogger::Log(s->pins ? "\r\n" : " referenced\r\n");
            }
        }
        return;
    }
    uint8_t* base = nullptr;
    uint64_t size = 0;
    bool own = false, borrowed = false;
    uint32_t sslot = 0, spin = 0;
    {
        SpinLockGuard _g(g_shm_lock);
        if (!s->used || s->pins || s->gen != gen0) return;
        base = s->base; size = s->cap ? s->cap : s->size; own = !s->borrowed;
        borrowed = s->borrowed; sslot = s->src_slot; spin = s->src_pin;
        s->used = false; s->base = nullptr; s->size = 0; s->len = 0;
    }
    if (borrowed) LinuxSyscall::ShmUnpinPin(sslot, spin);
    // drops the object's own reference on each frame; frames a mapping still
    // holds survive until that mapping goes.
    if (own && base && size) {
        PMM::FreeBytes(base, (size_t)size);
        g_shm_released++;
        g_shm_released_kb += size >> 10;
    }
}
// does fd still name memfd slot `slot`? the elided memfd bodies ask this under
// g_shm_lock before they commit to the object: close clears `open` under the fd
// lock before its release scan, and the release clears `used` under g_shm_lock,
// so a yes here means the slot cannot be released until we drop g_shm_lock.
bool shm_fd_names(LinuxProcess* p, int fd, int slot) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return false;
    const LinuxFd* f = &p->fds[fd];
    return __atomic_load_n(&f->open, __ATOMIC_ACQUIRE) && f->type == LFD_MEMFD && f->backend_fd == slot;
}
// the memfd family runs without kls unless kurono.kls.memfd=global, kurono.kls=global
// or the mm revert is set (the memfd mmap needs the mm locks live).
bool ls_memfd_elide_on() {
    static int8_t s = -1;
    if (s < 0) s = (mm_revert() || ls_kls_global() || ls_boot_flag("kurono.kls.memfd=global")) ? 0 : 1;
    return s == 1;
}
bool ls_kvfsmap_elide_on() {
    static int8_t s = -1;
    if (s < 0) s = (mm_revert() || ls_kls_global() || ls_boot_flag("kurono.kls.kvfsmap=global")) ? 0 : 1;
    return s == 1;
}
// this maps a lazy kvfs file off kls. kurono.kls.kvfsmaplazy=global reverts it.
bool ls_kvfsmaplazy_on() {
    static int8_t s = -1;
    if (s < 0) s = (mm_revert() || ls_kls_global() || ls_boot_flag("kurono.kls.kvfsmaplazy=global") ||
                    !ls_kvfsmap_elide_on()) ? 0 : 1;
    return s == 1;
}
// a memfd that outgrew its room moves to a larger run, as long as nobody maps, passes
// or pins the old one: the frames are one physical run, so a mapping would be left
// behind on it.
static int shm_move(LinuxShmObj* s, uint64_t size, LinuxProcess* p, int fd) {
    const uint64_t need = align_up_u64(size, PAGE_SIZE);
    uint64_t cap = s->cap * 2 > need ? s->cap * 2 : need;
    uint8_t* mem = (uint8_t*)PMM::AllocBytes((size_t)cap);
    if (!mem && cap > need) { cap = need; mem = (uint8_t*)PMM::AllocBytes((size_t)cap); }
    if (!mem) return -28;
    uint8_t* old = nullptr;
    uint64_t oldcap = 0;
    int rc = 0;
    {
        SpinLockGuard _g(g_shm_lock);
        if (!s->used || (p && !shm_fd_names(p, fd, (int)(s - g_linux_shm)))) rc = -9;
        else if (s->pins || s->borrowed || !s->base || s->cap >= cap) rc = -28;
        for (uint64_t o = 0; !rc && o < s->cap; o += PAGE_SIZE)
            if (PMM::GetFrameRefCount(PMM::VirtToPhys(s->base) + o) > 1) rc = -28;
        if (!rc) {
            memcpy(mem, s->base, (size_t)s->size);
            old = s->base; oldcap = s->cap;
            s->base = mem; s->cap = cap; s->size = need;
        }
    }
    if (rc) { PMM::FreeBytes(mem, (size_t)cap); return rc; }
    PMM::FreeBytes(old, (size_t)oldcap);
    return 0;
}

// grow a memfd's backing to at least `size` bytes; first ftruncate wins. with p, the
// commit also requires that p's fd still names the object (the elided ftruncate:
// a concurrent close + release + memfd_create could hand the slot to a stranger);
// -9 then.
static int shm_back_fd(LinuxShmObj* s, uint64_t size, LinuxProcess* p, int fd) {
    if (!s || size == 0) return -28;
    if (__atomic_load_n(&s->base, __ATOMIC_ACQUIRE)) {   // already sized; never shrink (fast path)
        if (s->size >= size) return 0;
        // the frames behind base are already there up to cap: mappings stay
        if (!p && size <= s->cap) { s->size = align_up_u64(size, PAGE_SIZE); return 0; }
        if (p && size <= s->cap) {
            SpinLockGuard _g(g_shm_lock);
            if (!s->used || !shm_fd_names(p, fd, (int)(s - g_linux_shm))) return -9;
            s->size = align_up_u64(size, PAGE_SIZE);
            return 0;
        }
        int mv = shm_move(s, size, p, fd);
        // a frame an munmap just let go of keeps its reference until the round of the heartbeat:
        // make that round here and look again, a few ms at most
        for (int i = 0; mv == -28 && i < 8 && parked_frames() && !mm_lock_held_any(); i++) {
            if (i) kls_relax_sleep_ms(1);
            mm_proof_tick();
            mv = shm_move(s, size, p, fd);
        }
        if (mv == -28) {
            SerialLogger::Log("[shm] cannot grow a memfd to kb=");
            SerialLogger::LogDec((int)(size >> 10));
            SerialLogger::Log("\r\n");
        }
        return mv;
    }
    // this allocates a big memfd outside the lock, then commits under a short lock so
    // the first ftruncate wins. the loser frees its copy.
    uint64_t rounded = align_up_u64(size, PAGE_SIZE);
    // a memfd sized to a few pages is usually a pool that grows (the wayland
    // cursor theme, toolkit buffers): keep room for it behind the same address
    uint64_t cap = rounded <= 16384 ? (1u << 20) : rounded;
    void* mem = PMM::AllocBytes((size_t)cap);
    if (!mem) { cap = rounded; mem = PMM::AllocBytes((size_t)cap); }
    if (!mem) {
        SerialLogger::Log("[shm] no contiguous memory for kb=");
        SerialLogger::LogDec((int)(rounded >> 10));
        SerialLogger::Log("\r\n");
        return -28;
    }
    int rc;
    {
        SpinLockGuard _g(g_shm_lock);
        int slot = (int)(s - g_linux_shm);
        if (!s->used || (p && !shm_fd_names(p, fd, slot))) rc = -9;
        else if (!s->base) {
            // size first, base last: a lock-free reader that sees base sees its size
            s->size = rounded;
            s->cap = cap;
            __atomic_store_n(&s->base, (uint8_t*)mem, __ATOMIC_RELEASE);
            rc = 1;
        } else rc = s->size >= size ? 0 : -28;
    }
    if (rc != 1) { PMM::FreeBytes(mem, (size_t)cap); return rc; }
    return 0;
}

// ftruncate and fallocate (grow only). the exact length is kept, what a shorter one
// cuts off reads as zeros when the file grows again.
int shm_set_size_fd(LinuxShmObj* s, uint64_t size, LinuxProcess* p, int fd, bool only_grow) {
    if (!s) return -28;
    // rounded up to pages, a size near the end of 64 bits became 0: the object got a length without memory,
    // and the next shorter ftruncate cleared the kernel's memory behind it
    if ((int64_t)size < 0) return -22;
    if (size > (1ull << 40)) return -27;                                      // EFBIG, as shm_io
    if (only_grow && size <= s->len) return 0;
    if (size) {
        const int rc = shm_back_fd(s, size, p, fd);
        if (rc) return rc;
    }
    SpinLockGuard _g(g_shm_lock);
    if (!s->used) return -9;
    if (s->base && size < s->len)
        memset(s->base + size, 0, (size_t)(s->len - size));
    s->len = size;
    return 0;
}

// read and write of a memfd: it had neither, only mmap. pos null = the fd's position,
// which moves. the object is pinned while user memory is touched, so a close or a
// move in another thread cannot take the frames away.
int64_t shm_io(LinuxProcess* p, int fd, uint64_t ubuf, uint64_t count, const uint64_t* pos, bool write) {
    LinuxShmObj* s = shm_for_fd(p, fd);
    if (!s) return -9;
    LinuxFd* f = &p->fds[fd];
    const int slot = (int)(s - g_linux_shm);
    const uint64_t at = pos ? *pos : write && (f->flags & L_O_APPEND) ? s->len : f->offset;
    if ((int64_t)at < 0) return -22;
    if (count > 0x7FFFF000ull) count = 0x7FFFF000ull;
    if (!count) return 0;
    if (write) {
        if (f->seals & 0x18u) return -1;                                  // F_SEAL_WRITE, FUTURE_WRITE
        if ((f->seals & 4u) && at + count > s->len) return -1;            // F_SEAL_GROW
        if (at + count > (1ull << 40)) return -27;
        if (at + count > s->size) {
            const int rc = shm_back_fd(s, at + count, p, fd);
            if (rc) return rc;
        }
    }
    uint8_t* base;
    {
        SpinLockGuard _g(g_shm_lock);
        if (!s->used || !shm_fd_names(p, fd, slot)) return -9;
        const uint64_t end = write ? s->size : s->len;
        if (!s->base || at >= end) return write ? -28 : 0;
        if (count > end - at) count = end - at;
        base = s->base;
        s->pins++;
    }
    const uint64_t left = write ? UAccess::CopyFromUser(base + at, ubuf, count) : UAccess::CopyToUser(ubuf, base + at, count);
    const uint64_t done = count - left;
    {
        SpinLockGuard _g(g_shm_lock);
        s->pins--;
        if (write && done && at + done > s->len) s->len = at + done;
    }
    shm_maybe_release(slot);
    if (!done) return -14;
    if (!pos) f->offset = at + done;
    return (int64_t)done;
}
bool shm_set_size(LinuxShmObj* s, uint64_t size) { return shm_set_size_fd(s, size, nullptr, -1) == 0; }

// shmat: map a segment's frames shared, at addr or wherever there is room. each
// page takes its own frame reference, like a memfd mapping
int64_t sysv_shm_map(Process* task, int shm_slot_idx, uint64_t addr, uint64_t len, uint32_t prot) {
    if (!task || !task->is_user()) return -22;
    MmLock guard(task->address_space);
    LinuxShmObj* s = shm_slot(shm_slot_idx);
    if (!s || !s->base) return -22;
    const uint64_t msize = align_up_u64(len, PAGE_SIZE);
    uint64_t vbase = addr, hole_base = 0;
    if (addr) {
        if (addr < PMM::IDENTITY_CEIL_BYTES || addr + msize < addr || addr + msize > USER_MMAP_LIMIT ||
            region_overlaps(task, addr, addr + msize)) return -22;
    } else {
        vbase = choose_mmap_base(task, 0, msize, g_mmap_reuse, &hole_base);
        if (!vbase) return -12;
    }
    const uint64_t pflags = page_flags_from_prot(prot) | PTE_SHARED;
    if (!add_region(task, vbase, vbase + msize, pflags, USER_REGION_MMAP)) return -12;
    for (uint64_t o = 0; o < msize; o += PAGE_SIZE) {
        if (!KernelVMM::MapPageInAddressSpace(task->address_space, vbase + o,
                                              (uint64_t)(uintptr_t)s->base + o, pflags)) return -12;
        PMM::RetainFrame((uint64_t)(uintptr_t)s->base + o);
    }
    if (as_live_here(task))
        for (uint64_t o = 0; o < msize; o += PAGE_SIZE) KernelVMM::InvalidatePage(vbase + o);
    if (!addr && vbase != hole_base) mm_commit(task, vbase + msize);
    return (int64_t)vbase;
}

static uint8_t g_pf_dz_present[SMP_MAX_CPUS];   // [pfloop]: demand-zero found the page present
static bool handle_demand_zero_fault(Process* task, UserMemoryRegion* region,
                                     uint64_t page_base, InterruptFrame* frame) {
    if (!task || !region || !frame) return false;
    VmOriginGuard _vmo(KernelVMM::VMO_FAULT);
    if (!(region->flags & USER_REGION_DEMAND_ZERO)) return false;
    if (region->page_flags & PTE_NOACCESS) return false;   // PROT_NONE

    if ((frame->error_code & PFERR_WRITE) && !(region->page_flags & PTE_WRITABLE)) {
        return false;
    }
    if ((frame->error_code & PFERR_FETCH) && (region->page_flags & PTE_NX)) {
        return false;
    }

    // two cores can fault the same page at once, and kls serializes handlers, not
    // faults. the loser must not allocate and remap over the winner's writes.
    if (KernelVMM::QueryMappingInAddressSpace(task->address_space, page_base)) {
        KernelVMM::InvalidatePage(page_base);
        { uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) g_pf_dz_present[c] = 1; }   // [pfloop]
        if (frame->error_code & PFERR_USER) {
            Scheduler::SaveUserFrame(task, frame, 5);   // site 5 = page-fault resolve
        }
        return true;
    }

    // kurono.pflooptest=1: self-test for [pfloop]. the first ring-3 demand-zero
    // fault of a thread named "firefox" past 60 s of uptime is "resolved"
    // 50000 times without a mapping (the cpu re-faults each time), then served
    // normally. test boots only.
    if (g_pflooptest && (frame->error_code & PFERR_USER)) {
        static uint64_t s_t_va = 0, s_t_as = 0;
        static uint32_t s_t_n = 0;
        if (!s_t_va && Timer::GetRealMs64() > 60000 && task->name[0] == 'f' &&
            task->name[1] == 'i' && task->name[2] == 'r' && task->name[7] == 0) { s_t_va = page_base; s_t_as = task->address_space; }
        if (s_t_va == page_base && s_t_as == task->address_space && s_t_n < 50000) {
            s_t_n++;
            return true;
        }
    }
    // short of memory: a ring-3 program waits for the page by faulting again, with nothing
    // held in between. a fault inside the kernel gets its page from the reserve.
    if ((frame->error_code & PFERR_USER) && OomGuard::HoldFault()) return true;
    void* page = PMM::AllocBytes(PAGE_SIZE);
    if (!page) return false;

    if (!KernelVMM::MapPageInAddressSpace(task->address_space, page_base,
                                          (uint64_t)(uintptr_t)page,
                                          region->page_flags)) {
        PMM::FreeBytes(page, PAGE_SIZE);
        return false;
    }

    if (as_live_here(task)) {
        KernelVMM::InvalidatePage(page_base);
    }

    // fault-ahead batching maps the next pages of a same region, cutting demand-zero
    // faults about 16 times. giant reservations over 1 GB are excluded because they crashed.
    bool batch_ok = false && (region->end - region->start) <= (1ULL << 30);
    for (int ahead = 1; batch_ok && ahead < 16; ahead++) {
        uint64_t next = page_base + (uint64_t)ahead * PAGE_SIZE;
        if (next >= region->end) break;                    // stay inside the region
        if (KernelVMM::QueryMappingInAddressSpace(task->address_space, next))
            continue;                                      // already mapped (another thread)
        void* np = PMM::AllocBytes(PAGE_SIZE);
        if (!np) break;                                    // low memory: stop batching
        if (!KernelVMM::MapPageInAddressSpace(task->address_space, next,
                                              (uint64_t)(uintptr_t)np,
                                              region->page_flags)) {
            PMM::FreeBytes(np, PAGE_SIZE);
            break;
        }
    }

    // only persist the trap frame as the task's USER state for a ring-3 fault; a
    // kernel-mode fault (the kernel touching lazy user mem mid-syscall, e.g.
    // mremap's memcpy) carries the kernel exception frame -- saving it would corrupt
    // the task's saved user frame. the kernel just re-executes the faulting
    // instruction once we've mapped the page.
    if (frame->error_code & PFERR_USER) {
        Scheduler::SaveUserFrame(task, frame, 5);   // site 5 = page-fault resolve
    }
    return true;
}

// the writer gets its own page, but other threads may still hold the old one in
// their tlb. this makes the copy read-only first, lets every cpu drop it, then allows writes.
static uint32_t g_cow_unproven = 0;
static bool cow_break(uint64_t as, uint64_t page, uint64_t phys, uint64_t flags, bool ring3) {
    const uint64_t rw = (flags | PTE_WRITABLE) & ~PTE_COW;
    if (PMM::GetFrameRefCount(phys) <= 1)
        return KernelVMM::MapPageInAddressSpace(as, page, phys, rw);   // the last owner keeps the frame, so nobody can see an old one
    uint64_t nf = PMM::AllocFrame();
    if (!nf) return false;
    memcpy(PMM::PhysToVirt(nf), PMM::PhysToVirt(phys), PAGE_SIZE);
    if (!g_cow_flush || SMP::OnlineCount() <= 1) {
        if (!KernelVMM::MapPageInAddressSpace(as, page, nf, rw)) { PMM::FreeFrame(nf); return false; }
        user_frame_quarantine(phys);
        return true;
    }
    if (!KernelVMM::MapPageInAddressSpace(as, page, nf, flags)) { PMM::FreeFrame(nf); return false; }
    // a ring-3 fault holds nothing but the mm lock, whose waiters answer the round while they
    // spin. a fault inside the kernel may hold a lock that cpu wants: that wait is short.
    // and a ring-3 fault came with interrupts on, so it waits with them on too.
    if (ring3) __asm__ __volatile__("sti" ::: "memory");
    const bool all = SMP::FlushSpace(as, ring3 ? 1000 : 50);
    if (ring3) __asm__ __volatile__("cli" ::: "memory");
    if (!all && __atomic_fetch_add(&g_cow_unproven, 1u, __ATOMIC_RELAXED) < 8)
        SerialLogger::Log("[cow] a cpu did not drop a copied page in time\r\n");
    KernelVMM::ProtectPageInAddressSpace(as, page, rw, true);
    user_frame_quarantine(phys);
    return true;
}

static bool handle_cow_fault(Process* task, uint64_t page_base,
                             uint64_t page_flags, InterruptFrame* frame) {
    if (!task || !frame) return false;
    if (!(page_flags & PTE_COW) || !(frame->error_code & PFERR_WRITE)) return false;

    uint64_t phys = user_leaf(task->address_space, page_base);   // only a user leaf, never the kernel's low view
    if (!phys) return false;

    if (PMM::GetFrameRefCount(phys) > 1 && (frame->error_code & PFERR_USER) && OomGuard::HoldFault()) return true;
    if (!cow_break(task->address_space, page_base, phys, page_flags, (frame->error_code & PFERR_USER) != 0)) return false;

    if (as_live_here(task)) {
        KernelVMM::InvalidatePage(page_base);
    }
    // only a ring-3 fault saves the trap frame as the task's user state. a kernel-mode
    // cow fault carries a ring-0 frame and would iretq into garbage.
    if (frame->error_code & PFERR_USER) {
        Scheduler::SaveUserFrame(task, frame, 5);   // site 5 = page-fault resolve
    }
    return true;
}

// make one user page writable for a kernel copy (syslog's log buffer, which a
// libc allocates with mmap/brk and has not touched yet). a demand-zero region
// or the brk window gets a fresh zero page; a COW page is privatised. returns
// false for a genuinely unmapped address so the caller can EFAULT.
bool proc_ensure_user_page(Process* task, LinuxProcess* lp, uint64_t va) {
    if (!task) return false;
    // a copy-out caller may fault this page in: it mutates the address space's
    // ptes, so it takes the same lock as mmap/munmap/madvise.
    MmLock _mm_guard(task->address_space);
    uint64_t pg = va & ~0xFFFULL;
    uint64_t flags = KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, pg);
    if ((flags & PTE_PRESENT) && (flags & PTE_USER) && (flags & PTE_WRITABLE) && !(flags & PTE_COW))
        return true;
    if ((flags & PTE_PRESENT) && (flags & PTE_COW)) {
        uint64_t phys = KernelVMM::QueryMappingInAddressSpace(task->address_space, pg);
        if (!phys) return false;
        if (!cow_break(task->address_space, pg, phys, flags, false)) return false;
        KernelVMM::InvalidatePage(pg);
        return true;
    }
    if (!lp) {
        // callers that pass NULL, such as clone's tid stores, still need the brk window. so the task's own
        // record is resolved here, and a lazy brk page is honoured.
        int li = find_process_index_by_task(task);
        lp = li >= 0 ? LinuxSyscall::GetProcess(li) : nullptr;
    }
    Process* own = region_owner(task);
    UserMemoryRegion* r = find_region(own, va);
    uint64_t pf = 0;
    if (r && (r->flags & USER_REGION_DEMAND_ZERO) && (r->page_flags & PTE_WRITABLE))
        pf = r->page_flags | PTE_USER | PTE_WRITABLE;
    else if (lp && lp->brk_base && va >= lp->brk_base && va < lp->brk_max)
        pf = PTE_USER | PTE_WRITABLE | PTE_NX;
    else
        return false;
    void* page = PMM::AllocBytes(PAGE_SIZE);
    if (!page) return false;
    memset(page, 0, PAGE_SIZE);
    if (!KernelVMM::MapPageInAddressSpace(task->address_space, pg,
                                          (uint64_t)(uintptr_t)page, pf)) {
        PMM::FreeBytes(page, PAGE_SIZE);
        return false;
    }
    KernelVMM::InvalidatePage(pg);
    // the kernel's own view of ram was mapped here before: a kernel copy on another cpu must not go
    // on into that frame
    if (g_cow_flush && (flags & PTE_PRESENT)) SMP::FlushSpace(task->address_space, 50);
    return true;
}

// a store by the kernel to a page the program may only read, in code that has no way to report
// EFAULT, gets the program its own writable copy of the page, and the store runs again. the
// write can then only spoil the program itself, and not a library's or a file's shared pages.
// called with nothing held but what the interrupted code holds. kurono.wpcopy=0 turns the copy off.

// 1 means run it again. 0 means nobody else has the page, so the plain store may go on. -1 means
// it must not.
static uint64_t g_ro_spare[SMP_MAX_CPUS][4];   // frames for the day there is none, refilled by the heartbeat: a store over a page border needs two
void ro_spare_fill() {
    for (uint32_t c = 0; c < SMP::CpuCount() && c < SMP_MAX_CPUS; c++) for (uint64_t& at : g_ro_spare[c]) {
        if (__atomic_load_n(&at, __ATOMIC_ACQUIRE)) continue;
        const uint64_t f = PMM::AllocFrame();
        if (!f) return;
        uint64_t none = 0;
        if (!__atomic_compare_exchange_n(&at, &none, f, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) PMM::FreeFrame(f);
    }
}
static uint64_t ro_frame() {
    if (g_wpcopy_test == 0) if (const uint64_t f = PMM::AllocFrame()) return f;
    const uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS && g_wpcopy_test != 2)
        for (uint64_t& at : g_ro_spare[c]) if (const uint64_t f = __atomic_exchange_n(&at, (uint64_t)0, __ATOMIC_ACQ_REL)) return f;
    return 0;
}
int KernelStoreToReadOnly(InterruptFrame* frame) {
    if (!g_wp_copy) return 0;
    const uint64_t as = KernelVMM::GetCurrentAddressSpace() & ~0xFFFULL, pg = frame->cr2 & ~0xFFFULL;
    if (frame->cr2 > USER_SPACE_TOP) return -1;
    if (UAccess::FaultRecoverUserCopy()) return 1;   // this one can say EFAULT
    if (KldBroker::RangeIsBrokerMapping(as, pg, PAGE_SIZE)) return -1;   // device memory of a driver
    Process* task = Scheduler::GetCurrentProcess();
    {   // only an old entry in this cpu's tlb: nothing to change, no lock needed
        const uint64_t now = KernelVMM::QueryPageFlagsInAddressSpace(as, pg);
        if (!(now & PTE_PRESENT) || !(now & PTE_USER)) return -1;
        if (now & PTE_WRITABLE) { KernelVMM::InvalidatePage(pg); return 1; }
    }
    const bool own = task && task->is_user() && as_live_here(task);
    const bool locked = own && (mm_revert() || mm_lock_as_ifoff(as));
    const uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, pg);
    const uint64_t phys = KernelVMM::QueryMappingInAddressSpace(as, pg) & ~0xFFFULL;
    int ok = 0;
    if ((fl & PTE_PRESENT) && (fl & PTE_USER) && phys && locked) {
        if (fl & PTE_WRITABLE) ok = 1;                // changed meanwhile, or an old entry in the tlb
        else if (fl & PTE_COW) ok = cow_break(as, pg, phys, fl, false) ? 1 : 0;
        if (!ok) {
            const uint64_t nf = ro_frame();
            if (nf) {
                memcpy(PMM::PhysToVirt(nf), PMM::PhysToVirt(phys), PAGE_SIZE);
                // in place of the old one, which is charged to the program already
                if (KernelVMM::SwapUserFrame(as, pg, phys, nf, (fl | PTE_WRITABLE) & ~(uint64_t)(PTE_COW | PTE_SHARED | PTE_SHARED_RO))) {
                    e4map_unmapping(phys);
                    user_frame_quarantine(phys);
                    SMP::FlushSpace(as, 50);          // the other threads must see the store
                    ok = 1;
                } else PMM::FreeFrame(nf);
            }
        }
        if (ok) KernelVMM::InvalidatePage(pg);
    }
    if (locked && !mm_revert()) mm_unlock_as(as);
    // no copy to be had: write protection may only go off for a page that is the program's alone
    if (!ok && (!phys || (fl & (PTE_SHARED | PTE_SHARED_RO)) || PMM::GetFrameRefCount(phys) != 1)) ok = -1;
    static uint32_t s_n = 0;
    if (!(fl & PTE_WRITABLE) && s_n < 32) {
        s_n++;
        SerialLogger::Log("[wpro] a kernel store to a read only page of pid="); SerialLogger::LogDec(task ? (int)task->pid : -1);
        SerialLogger::Log(" va="); SerialLogger::LogHex64(frame->cr2);
        SerialLogger::Log(" rip="); SerialLogger::LogHex64(frame->rip);
        SerialLogger::Log(ok > 0 ? ": it got its own copy\r\n" : ok == 0 ? ": no copy, nobody else has the page\r\n" : ": refused, others have the page\r\n");
    }
    return ok;
}

// this pre-checks whether a syscall may write the caller's range, because a bad
// ring-0 store cannot become -EFAULT mid-copy. a tracked region decides by protection.
bool user_dst_writable(Process* task, LinuxProcess* lp, uint64_t ptr, uint64_t len) {
    if (len == 0) return true;
    if (!task || !task->is_user()) return false;
    if (!UAccess::AccessOk(ptr, len)) return false;
    uint64_t end = ptr + len;
    uint64_t va = ptr;
    // a kld container's broker mappings (a read-only BAR page) can sit inside a
    // writable anonymous region: there the region shortcut would pass a page
    // whose pte refuses the write, and the store would go through the WP
    // fallback. for a container, judge every broker page by its pte.
    // FamilyOfAddressSpace returns "" (never null) for a non-container.
    const char* fam = KldBroker::FamilyOfAddressSpace(task->address_space);
    // one lookup per call: only a destination that really overlaps a broker
    // mapping takes the per-page pte rule. a fresh malloc/mmap buffer of a
    // container (firmware, recv) is a lazy writable region whose pages are not
    // present yet; judging those by pte made every such read/recv -EFAULT.
    const bool container = fam && fam[0] &&
        KldBroker::RangeIsBrokerMapping(task->address_space, ptr, len);
    while (va < end) {
        uint64_t pg = va & ~(uint64_t)(PAGE_SIZE - 1);
        if (container && KldBroker::RangeIsBrokerMapping(task->address_space, pg, PAGE_SIZE)) {
            uint64_t bf = KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, pg);
            if (!(bf & PTE_PRESENT) || !(bf & PTE_USER) || !(bf & PTE_WRITABLE)) return false;
            va = pg + PAGE_SIZE;
            continue;
        }
        UserMemoryRegion* r = find_region(task, va);
        if (r && (r->page_flags & PTE_WRITABLE)) {
            // a non-broker page of a writable region is fine (present or not); a
            // destination that touches a broker mapping walks page by page.
            if (!container && pg < PMM::IDENTITY_CEIL_BYTES) {
                // low fixed memory: the kernel's own view of ram is still under a page the program
                // has not touched, and a plain store would land in that ram.
                const uint64_t lf = KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, pg);
                if ((lf & PTE_PRESENT) && !(lf & PTE_USER) && !proc_ensure_user_page(task, lp, va)) return false;
                va = pg + PAGE_SIZE;
                continue;
            }
            va = container ? pg + PAGE_SIZE : r->end;      // whole writable region in one step
            continue;
        }
        uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, pg);
        bool ok = (fl & PTE_PRESENT) && (fl & PTE_USER) && (fl & (PTE_WRITABLE | PTE_COW));
        if (!ok && !r && !(fl & PTE_PRESENT) && lp && lp->brk_base &&
            va >= lp->brk_base && va < lp->brk_max)
            ok = true;                                     // lazy brk page (proc_ensure_user_page)
        if (!ok) return false;
        va = pg + PAGE_SIZE;
    }
    return true;
}
// may the calling task's own access to a page that is not mapped yet succeed? then a kernel
// copy may take the fault too; if the handler still refuses it, the copy's recovery frame
// answers EFAULT.
bool user_page_can_fault_in(uint64_t as, uint64_t va, bool write) {
    Process* t = Scheduler::GetCurrentProcess();
    if (!t || !t->is_user() || t->address_space != as) return false;
    uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, va & ~0xFFFULL);
    if ((fl & PTE_PRESENT) && (fl & PTE_USER)) return false;
    int li = find_process_index_by_task(t);
    LinuxProcess* lp = li >= 0 ? LinuxSyscall::GetProcess(li) : nullptr;
    // the program's untouched page with the kernel's own view of ram still under it: a copy would
    // not fault, it would hit that ram. give the program its page first.
    if (fl & PTE_PRESENT) return proc_ensure_user_page(t, lp, va);
    if (write) return user_dst_writable(t, lp, va, 1);
    if (find_region(t, va)) return true;
    return lp && lp->brk_base && va >= lp->brk_base && va < lp->brk_max;
}
// [pfloop] per-thread fault-repeat slots (side table, struct Process must not
// grow). last_path is the resolve path the most recent fault took: low nibble
// = HandlePageFault branch, 0x10 = handle_demand_zero_fault found the page
// already present and only flushed.
struct pf_loop_slot {
    const Process* owner; uint64_t va, as, rip; uint32_t err, n;
    uint8_t last_path; uint32_t hist[32];
};
static constexpr int PF_LOOP_SLOTS = 128;
static pf_loop_slot g_pf_loop[PF_LOOP_SLOTS];
static inline void pf_path(pf_loop_slot* s, uint8_t code) { if (s) s->last_path |= code; }

// dont touch this unless u know what u are doing cause it can take 200h out of your life
}
// would the cpu take this access with the tables of its own root as they are now?
static bool live_walk_allows(Process* task, const InterruptFrame* frame) {
    const uint32_t err = (uint32_t)frame->error_code;
    if (!(err & PFERR_PRESENT) || (err & ~(PFERR_PRESENT | PFERR_WRITE | PFERR_USER | PFERR_FETCH)) || frame->cr2 > USER_SPACE_TOP) return false;
    if ((err & PFERR_FETCH) && !(err & PFERR_USER)) return false;
    if (!as_live_here(task)) return false;   // another root is loaded: the walk below says nothing
    uint64_t w[4];
    KernelVMM::RawWalk(task->address_space, frame->cr2 & ~0xFFFULL, w);
    for (int i = 0; i < 4; i++) {
        if (!(w[i] & PTE_PRESENT) || !(w[i] & PTE_USER)) return false;
        if ((err & PFERR_WRITE) && !(w[i] & PTE_WRITABLE)) return false;
        if ((err & PFERR_FETCH) && (w[i] & PTE_NX)) return false;
        if ((i == 1 || i == 2) && (w[i] & PTE_HUGE)) return true;
    }
    return true;
}
bool LinuxSyscall::HandlePageFault(InterruptFrame* frame) {
    if (!frame) return false;

    Process* task = Scheduler::GetCurrentProcess();
    if (!task || !task->is_user()) return false;

    // demand-zero and cow take the per-address-space mm lock without kls. it only
    // try-locks and waits with IF on, because a second stripe on this cpu is illegal.
    struct FaultGate {
        uint64_t as;
        bool mm_held = false, kls_taken = false;
        // a fault of the kernel itself while this cpu holds the lock of another space (a copy that locked the
        // space of the record and wrote through the loaded tables). refusing it stopped the machine. the other
        // lock is put down for the length of the fault and taken up again, so a cpu never holds two.
        int swap_s = -1; uint16_t swap_deep = 0; uint64_t swap_as = 0, swap_rip = 0;
        void swap_out(uint64_t cr2, uint64_t rip) {
            const uint32_t c = mm_cpu();
            swap_s = (int)g_mm_cur[c] - 1;
            if (swap_s < 0) return;
            swap_as = g_mm_owner[swap_s].as; swap_rip = g_mm_owner[swap_s].rip; swap_deep = g_mm_held[c][swap_s];
            g_mm_held[c][swap_s] = 0; g_mm_cur[c] = 0;
            g_mm_owner[swap_s].cpu1 = 0; g_mm_lock[swap_s].Unlock();
            static uint32_t n = 0;
            if (n++ >= 24) return;
            Process* t = Scheduler::GetCurrentProcess();
            SerialLogger::Log("[mmlk] SWAP at a kernel fault: cpu="); SerialLogger::LogDec((int)c);
            SerialLogger::Log(" by "); SerialLogger::Log(t ? t->name : "-");
            SerialLogger::Log(" va="); SerialLogger::LogHex64(cr2); SerialLogger::Log(" rip="); SerialLogger::LogHex64(rip);
            SerialLogger::Log(" as="); SerialLogger::LogHex64(as); SerialLogger::Log(" cr3 as="); SerialLogger::LogHex64(KernelVMM::GetCurrentAddressSpace());
            SerialLogger::Log(" had as="); SerialLogger::LogHex64(swap_as); SerialLogger::Log(" taken="); SerialLogger::LogHex64(swap_rip);
            SerialLogger::Log("\r\n");
        }
        void swap_in() {
            if (swap_s < 0) return;
            const int s = swap_s; swap_s = -1;
            if (!mm_lock_as_ifoff(swap_as)) return;
            g_mm_held[mm_cpu()][s] = swap_deep;
            g_mm_owner[s].rip = swap_rip;
        }
        void kls_wait(bool ring3) {
            if (ring3 && Scheduler::SchedV2()) {
                __asm__ __volatile__("sti" ::: "memory");
                kls_lock();
                __asm__ __volatile__("cli" ::: "memory");
            } else {
                kls_lock();
            }
            kls_taken = true;
        }
        bool refused = false;   // second-different-stripe: cannot lock this AS
        FaultGate(uint64_t a, bool ring3, uint64_t cr2, uint64_t rip) : as(a) {
            if (g_klsprof) {
                kls_set_ctx(352);
                // [klslong] names a long fault hold by its address and rip, not
                // by the syscall this cpu ran before. a fault inside a syscall
                // (kls already ours) keeps the syscall's record.
                if (!kls_held_here()) {
                    uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
                    g_klslong_nr[lc] = 352; g_klslong_a0[lc] = cr2; g_klslong_a1[lc] = rip;
                }
            }
            if (fault_revert()) { kls_wait(ring3); return; }      // old path: kls only
            if (!as) return;
            if (ring3) mm_from_ring3(1);
            // a second stripe cannot appear or disappear while we hold nothing, so it is checked once here
            // instead of on every retry.
            if (mm_second_stripe_held(as)) { if (ring3 || !g_mmlk_guard) { refused = true; return; } swap_out(cr2, rip); }
            if (kls_held_here()) {
                // nested kernel fault inside a kls syscall: kls -> mm is the
                // legal order; the wait may run IF off (an IF-off kls section),
                // so it services a pending TLB round each iteration.
                mm_held = mm_lock_as_ifoff(as);
                if (!mm_held) refused = true;
                return;
            }
            for (unsigned n = 0; n < 100000; n++) {
                if (mm_trylock_as(as)) { mm_held = true; return; }
                __asm__ __volatile__("sti" ::: "memory");
                for (int i = 0; i < 32; i++) __asm__ __volatile__("pause" ::: "memory");
                __asm__ __volatile__("cli" ::: "memory");
            }
            if (ring3) {
                // bounded try failed on a ring-3 fault: keep waiting with IF ON
                // (LOCK_ORDER 2), never with interrupts off.
                __asm__ __volatile__("sti" ::: "memory");
                mm_held = mm_lock_as(as);
                __asm__ __volatile__("cli" ::: "memory");
            } else {
                // with IF off, a kernel fault cannot mask interrupts while waiting. it keeps
                // waiting and services pending flush rounds inline for the holder.
                mm_held = mm_lock_as_ifoff(as);
            }
            if (!mm_held) refused = true;
        }
        // release before an EFAULT-recovery longjmp (the unsubscribe below the
        // fault handler never runs its destructors): longjmp abandons this
        // frame, so the mm/kls we took must be given back first.
        void release() {
            if (mm_held) { mm_unlock_as(as); mm_held = false; }
            if (kls_taken) { kls_unlock(); kls_taken = false; }
            swap_in();
        }
        ~FaultGate() { release(); }
    } _fault_gate(task->address_space, (frame->cs & 3) == 3, frame->cr2, frame->rip);
    if (_fault_gate.refused) {
        // this cpu already holds a different address space's mm, so taking this one would
        // be a two-space ABBA. return EFAULT through an armed frame if there is one.
        static uint32_t s_ref = 0;
        if (s_ref++ < 8) SerialLogger::Log("[mmlk] fault second stripe refused (no mm)\r\n");
        _fault_gate.release();
        if (!(frame->error_code & PFERR_USER) && frame->cr2 <= USER_SPACE_TOP &&
            UAccess::FaultRecoverUserCopy()) return true;
        return false;
    }

    // this catches the same ring-3 fault repeated by one thread. at 20000 repeats the
    // log names the path histogram, real cr3 and page walk three ways.
    pf_loop_slot* pls = nullptr;
    if (frame->error_code & PFERR_USER) {
        static uint32_t s_pl_logs = 0;
        pls = &g_pf_loop[(uint32_t)(((uint64_t)(uintptr_t)task * 0x9E3779B97F4A7C15ull) >> 57) % PF_LOOP_SLOTS];   // whole-pointer mix
        uint64_t va = frame->cr2 & ~0xFFFULL;
        if (pls->owner == task && pls->va == va && pls->as == task->address_space &&
            pls->rip == frame->rip && pls->err == (uint32_t)frame->error_code) {
            if (pls->last_path < 32) pls->hist[pls->last_path]++;
            uint32_t n = ++pls->n;
            if ((n == 20000 || n == 40000) && s_pl_logs < 16) {
                s_pl_logs++;
                uint64_t cr3v;
                __asm__ __volatile__("mov %%cr3, %0" : "=r"(cr3v));
                cr3v &= ~0xFFFULL;
                UserMemoryRegion* lr = find_region(task, frame->cr2);
                SerialLogger::Log(n == 20000 ? "[pfloop] pid=" : "[pfloop] STILL LOOPING (40000) pid=");
                SerialLogger::LogDec((int)task->pid);
                SerialLogger::Log(" thr="); SerialLogger::Log(task->name);
                SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)SMP::CpuIndex());
                SerialLogger::Log(" cr2="); SerialLogger::LogHex64(frame->cr2);
                SerialLogger::Log(" err="); SerialLogger::LogHex((uint32_t)frame->error_code);
                SerialLogger::Log(" rip="); SerialLogger::LogHex64(frame->rip);
                SerialLogger::Log(" pte=");
                SerialLogger::LogHex64(KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, va));
                SerialLogger::Log(" map=");
                SerialLogger::LogHex64(KernelVMM::QueryMappingInAddressSpace(task->address_space, va));
                SerialLogger::Log(" cr3="); SerialLogger::LogHex64(cr3v);
                SerialLogger::Log(cr3v == (task->address_space & ~0xFFFULL) ? " (=root)" : " (!= ROOT)");
                if (lr) {
                    SerialLogger::Log(" region="); SerialLogger::LogHex64(lr->start);
                    SerialLogger::Log(".."); SerialLogger::LogHex64(lr->end);
                    SerialLogger::Log(" rflags="); SerialLogger::LogHex((uint32_t)lr->flags);
                    SerialLogger::Log(" rpf="); SerialLogger::LogHex64(lr->page_flags);
                } else {
                    SerialLogger::Log(" region=none");
                }
                SerialLogger::Log("\r\n[pfloop] paths:");
                static const char* const pn[] = {
                    "?", "yprot", "cow", "stale-tlb-retry", "supv-unmap+dz", "reapply-region-flags",
                    "stack-grow", "efnet", "demand-zero", "refused" };
                for (int k = 0; k < 32; k++) {
                    if (!pls->hist[k]) continue;
                    int outer = k & 0xF;
                    SerialLogger::Log(" ");
                    SerialLogger::Log(outer < 10 ? pn[outer] : "?");
                    if (k & 0x10) SerialLogger::Log("/dz-already-present");
                    SerialLogger::Log("=");
                    SerialLogger::LogDec((int)pls->hist[k]);
                }
                SerialLogger::Log("\r\n");
                KernelVMM::DebugWalkDump(task->address_space, frame->cr2);
                if (n == 20000 && cr3v != (task->address_space & ~0xFFFULL)) {
                    SerialLogger::Log("[pfloop] cr3 is not the task's root: reloading it once\r\n");
                    KernelVMM::ActivateAddressSpace(task->address_space);
                }
            }
        } else {
            pls->owner = task; pls->va = va; pls->as = task->address_space;
            pls->rip = frame->rip; pls->err = (uint32_t)frame->error_code; pls->n = 0;
            for (int k = 0; k < 32; k++) pls->hist[k] = 0;
        }
        pls->last_path = 0;
    }

    // a write fault on a parked thread's write-protected fingerprint page catches the
    // corruptor. log [YWRITE] with the writer's rip, restore RW and retry the store; check
    // this first so cow or demand-zero do not misread the armed page.
    if ((frame->error_code & 0x2) &&
        Scheduler::YProtCheckFault(task->address_space, frame->cr2, frame->rip)) {
        pf_path(pls, 1);   // [pfloop]
        return true;
    }

    // if the tables now allow the access, this cpu only held an older entry, so drop
    // it and retry. kurono.pfstale=0 limits the retries.
    if (g_pf_stale && live_walk_allows(task, frame)) {
        KernelVMM::InvalidatePage(align_down_u64(frame->cr2, PAGE_SIZE));
        if (frame->error_code & PFERR_USER) Scheduler::SaveUserFrame(task, frame, 5);   // site 5
        pf_path(pls, 3);   // [pfloop]
        return true;
    }

    // a kernel-mode fault can touch not-yet-faulted demand-zero memory for a syscall,
    // such as mremap's memcpy. honour it only when a user region covers cr2.
    if (!(frame->error_code & PFERR_USER) && !find_region(task, frame->cr2)) {
        // shared-cow exec images live outside the region table (ld-kurono maps
        // them directly). a syscall writing a user buffer in such a page must
        // still resolve to a private copy instead of panicking the kernel.
        uint64_t pf = KernelVMM::QueryPageFlagsInAddressSpace(
            task->address_space, align_down_u64(frame->cr2, PAGE_SIZE));
        if (!(pf & PTE_USER) || !(pf & PTE_COW)) {
            // race 9: a kernel copy into/out of the caller's buffer whose page a
            // sibling munmap removed after the helper validated it. if a uaccess
            // copy helper on this cpu armed a recovery frame, return EFAULT from
            // it instead of panicking the kernel (the frame below never runs
            // destructors, so release the mm/kls gate first).
            _fault_gate.release();
            if (frame->cr2 <= USER_SPACE_TOP && UAccess::FaultRecoverUserCopy()) return true;
            return false;
        }
    }

    uint64_t page_base = align_down_u64(frame->cr2, PAGE_SIZE);
    uint64_t page_flags = KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, page_base);

    if (frame->error_code & PFERR_PRESENT) {
        // Standard COW path first.
        if (handle_cow_fault(task, page_base, page_flags, frame)) { pf_path(pls, 2); return true; }   // [pfloop] path

        // if the live pte already permits the access, the fault is this core's stale
        // entry. retry after invlpg even when the region table says nothing.
        if ((frame->error_code & PFERR_USER) && (page_flags & PTE_USER) &&
            (!(frame->error_code & PFERR_WRITE) || (page_flags & PTE_WRITABLE))) {
            static uint64_t s_pf_retry_va[SMP_MAX_CPUS];
            static uint32_t s_pf_retry_n[SMP_MAX_CPUS];
            static uint64_t s_pf_retry_ms[SMP_MAX_CPUS];
            uint32_t rcpu = SMP::CpuIndex();
            if (rcpu >= SMP_MAX_CPUS) rcpu = 0;
            // the bound is for a fault that repeats with no progress. a jit
            // flips one page rw<->rx thousands of times, and each flip can cost
            // one harmless stale-entry fault, so only count repeats that come
            // within 50 ms of the last retry here; a lifetime count made the 9th
            // good flip fatal. kurono.pfretry=0 keeps the lifetime count.
            uint64_t rnow = g_pf_retry_window ? Timer::GetRealMs64() : 0;
            if (s_pf_retry_va[rcpu] != page_base ||
                (g_pf_retry_window && rnow - s_pf_retry_ms[rcpu] > 50)) {
                s_pf_retry_va[rcpu] = page_base;
                s_pf_retry_n[rcpu]  = 0;
            }
            s_pf_retry_ms[rcpu] = rnow;
            if (s_pf_retry_n[rcpu]++ < 8) {
                KernelVMM::InvalidatePage(page_base);
                if (frame->error_code & PFERR_USER) Scheduler::SaveUserFrame(task, frame, 5);   // site 5
                pf_path(pls, 3);   // [pfloop]
                return true;
            }
        }

        // Otherwise: a user-mode access hit a present mapping that
        // didn't have PTE_USER set (typically the kernel identity map
        // covering the brk/mmap window in low physical memory).  If we
        // have a registered user region covering this address, promote
        // by unmapping the supervisor PTE and falling through to the
        // demand-zero allocator below.
        UserMemoryRegion* r = find_region(task, frame->cr2);
        if (!r) {
            // fatal refusal: say WHY on the way out so the [RAWEXC] boots
            // self-identify (no region vs region-not-writable).
            SerialLogger::Log("[pfref] present fault, no region. pteflags=");
            SerialLogger::LogHex((uint32_t)page_flags);
            SerialLogger::Log("\r\n");
            return false;
        }
        if (!(page_flags & PTE_USER)) {
            KernelVMM::UnmapPageInAddressSpace(task->address_space, page_base, false);
            KernelVMM::InvalidatePage(page_base);
            if (g_cow_flush) SMP::FlushSpace(task->address_space, 50);   // as in proc_ensure_user_page
            {   // [pfloop] path 4 (+0x10 when demand-zero only flushed)
                uint32_t pc = SMP::CpuIndex(); if (pc >= SMP_MAX_CPUS) pc = 0;
                g_pf_dz_present[pc] = 0;
                bool ok4 = handle_demand_zero_fault(task, r, page_base, frame);
                if (ok4) pf_path(pls, (uint8_t)(4 | (g_pf_dz_present[pc] ? 0x10 : 0)));
                return ok4;
            }
        }
        // a write faulted on a present user page whose region is writable. re-apply the
        // region flags, flush and retry; a real write to a read-only region still SIGSEGVs.
        if ((frame->error_code & PFERR_WRITE) && (r->page_flags & PTE_WRITABLE) && !(page_flags & PTE_SHARED_RO)) {
            // a read-only broker page (BAR / platform mmio / acpi opregion /
            // the kld scanout) keeps the protection the broker gave it; a
            // writable broker page (the ring, dma) may take the region flags.
            // an uncached page (mmio) never takes them: re-applying the region
            // flags would drop its cache bits.
            if ((!(page_flags & PTE_WRITABLE) || (page_flags & (PTE_PCD | PTE_PWT))) &&
                KldBroker::RangeIsBrokerMapping(task->address_space, page_base, PAGE_SIZE)) {
                SerialLogger::Log("[kldb] write to broker mapping refused va=0x");
                SerialLogger::LogHex64(page_base);
                SerialLogger::Log(" (fatal)\r\n");
                return false;
            }
            KernelVMM::ProtectPageInAddressSpace(task->address_space, page_base, r->page_flags, true);
            KernelVMM::InvalidatePage(page_base);
            if (frame->error_code & PFERR_USER) Scheduler::SaveUserFrame(task, frame, 5);   // site 5
            pf_path(pls, 5);   // [pfloop]
            return true;
        }
        // full 64-bit flags: nx is bit 63, a 32-bit print hid it.
        SerialLogger::Log("[pfref] present fault refused. pteflags=");
        SerialLogger::LogHex64(page_flags);
        SerialLogger::Log(" regflags=");
        SerialLogger::LogHex64(r->page_flags);
        SerialLogger::Log(" err=");
        SerialLogger::LogHex((uint32_t)frame->error_code);
        SerialLogger::Log(" reg=");
        SerialLogger::LogHex64(r->start);
        SerialLogger::Log("-");
        SerialLogger::LogHex64(r->end);
        {   // every level: nx or a missing user bit above the leaf also refuses a fetch.
            uint64_t w[4];
            KernelVMM::RawWalk(task->address_space, page_base, w);
            SerialLogger::Log(" walk=");
            for (int i = 0; i < 4; i++) { SerialLogger::LogHex64(w[i]); SerialLogger::Log(i < 3 ? "/" : ""); }
            uint64_t cr3v; __asm__ __volatile__("mov %%cr3, %0" : "=r"(cr3v));
            SerialLogger::Log(" cr3="); SerialLogger::LogHex64(cr3v);
            SerialLogger::Log(" as="); SerialLogger::LogHex64(task->address_space);
        }
        SerialLogger::Log("\r\n");
        return false;
    }

    UserMemoryRegion* region = find_region(task, frame->cr2);
    if (!region) {
        // under smp a thread's first push can fault before its stack region is registered.
        // this maps a demand-zero page when a user write is within stack reach of rsp.
        if ((frame->error_code & PFERR_USER) &&
            (frame->error_code & PFERR_WRITE) &&
            !(frame->error_code & PFERR_PRESENT)) {
            uint64_t ursp = frame->rsp;
            // this maps the one faulting stack page directly, without adding a region. both
            // ends are bounded to the user half, and 0x10000 keeps the null page unmapped.
            if (frame->cr2 >= 0x10000ull && frame->cr2 <= USER_SPACE_TOP &&
                ursp <= USER_SPACE_TOP + 1 &&
                frame->cr2 + 0x20000ull >= ursp && frame->cr2 <= ursp + 0x1000ull &&
                !serves_own_faults(task) && autogrow_charge(task->address_space)) {
                void* pg = PMM::AllocBytes(PAGE_SIZE);
                if (!pg) autogrow_uncharge(task->address_space);
                if (pg) {
                    memset(pg, 0, PAGE_SIZE);
                    uint64_t pflags = page_flags_from_prot(0x1 | 0x2);  // PROT_READ|PROT_WRITE
                    if (KernelVMM::MapPageInAddressSpace(task->address_space, page_base,
                                                         (uint64_t)(uintptr_t)pg, pflags)) {
                        KernelVMM::InvalidatePage(page_base);
                        if (frame->error_code & PFERR_USER) Scheduler::SaveUserFrame(task, frame, 5);   // site 5
                        pf_path(pls, 6);   // [pfloop]
                        return true;
                    }
                    PMM::FreeBytes(pg, PAGE_SIZE);
                    autogrow_uncharge(task->address_space);
                }
            }
        }
        return false;
    }

    // a copy-out into a read-only demand-zero page is the case this covers. the page is mapped with the
    // region's read-only flags and the access retried, or uses kurono.wp=1.
    if (!(frame->error_code & PFERR_USER) && (frame->error_code & PFERR_WRITE) &&
        (region->flags & USER_REGION_DEMAND_ZERO) && !(region->page_flags & PTE_WRITABLE) &&
        !KernelVMM::QueryMappingInAddressSpace(task->address_space, page_base)) {
        void* zp = PMM::AllocBytes(PAGE_SIZE);
        if (zp) {
            memset(zp, 0, PAGE_SIZE);
            if (KernelVMM::MapPageInAddressSpace(task->address_space, page_base,
                                                  (uint64_t)(uintptr_t)zp, region->page_flags)) {
                KernelVMM::InvalidatePage(page_base);
                static uint32_t s_efnet = 0;
                if (s_efnet++ < 16) {
                    SerialLogger::Log("[efnet] ring-0 write into a read-only region page va=");
                    SerialLogger::LogHex64(frame->cr2);
                    SerialLogger::Log(" rip="); SerialLogger::LogHex64(frame->rip);
                    SerialLogger::Log(" regflags="); SerialLogger::LogHex((uint32_t)region->page_flags);
                    SerialLogger::Log(" (copy-out without a dst check; mapped read-only, no panic)\r\n");
                }
                pf_path(pls, 7);   // [pfloop]
                return true;
            }
            PMM::FreeBytes(zp, PAGE_SIZE);
        }
    }

    {
        uint32_t pc8 = SMP::CpuIndex(); if (pc8 >= SMP_MAX_CPUS) pc8 = 0;
        g_pf_dz_present[pc8] = 0;
        bool hz = handle_demand_zero_fault(task, region, page_base, frame);
        if (hz) pf_path(pls, (uint8_t)(8 | (g_pf_dz_present[pc8] ? 0x10 : 0)));   // [pfloop]
        // a disabled debug dump. when a region exists but the fault was not handled, it prints the region's
        // flags. that is what a write crash on a present read-only page looks like when the loader mapped a
        // data page read-only. the dump is capped.
        if (false && !hz) {
            static int npfr2 = 0;
            if (npfr2 < 20) {
                npfr2++;
                LinuxProcess* fp = Current();
                SerialLogger::Log("[pfr] pid="); SerialLogger::LogDec(fp ? fp->pid : -1);
                SerialLogger::Log(" UNHANDLED cr2=");
                SerialLogger::LogHex((uint32_t)(frame->cr2 >> 32));
                SerialLogger::Log(":"); SerialLogger::LogHex((uint32_t)frame->cr2);
                SerialLogger::Log(" ec="); SerialLogger::LogDec((int)frame->error_code);
                SerialLogger::Log(" reg=");
                SerialLogger::LogHex((uint32_t)(region->start >> 32));
                SerialLogger::Log(":"); SerialLogger::LogHex((uint32_t)region->start);
                SerialLogger::Log("-"); SerialLogger::LogHex((uint32_t)region->end);
                SerialLogger::Log(" pf="); SerialLogger::LogHex((uint32_t)region->page_flags);
                SerialLogger::Log(" fl="); SerialLogger::LogHex((uint32_t)region->flags);
                SerialLogger::Log("\r\n");
            }
        }
        if (!hz && !(frame->error_code & PFERR_USER) && frame->cr2 <= USER_SPACE_TOP) {
            _fault_gate.release();
            if (UAccess::FaultRecoverUserCopy()) return true;   // race 9: EFAULT
        }
        return hz;
    }
}
namespace lsx {
static bool shm_slot_referenced(int slot) {
    for (int q = 0; q < LINUX_MAX_PROCS; q++) {
        const LinuxProcess* lp = LinuxSyscall::GetProcess(q);
        if (!lp || !lp->fds || lp->fds == g_dead_fds) continue;
        for (int fd = 0; fd < LINUX_MAX_FDS; fd++) {
            const LinuxFd* f = &lp->fds[fd];
            if (f->open && f->type == LFD_MEMFD && f->backend_fd == slot) return true;
        }
    }
    return false;
}

// read-only counters for the kurono.memcensus=1 leak census: linux process
// records (active, and active but already exited) and memfd objects (slots in
// use and the bytes behind them). unlocked: a racy snapshot is fine.
}
void LinuxSyscall::ShmUnpinPin(uint32_t slot_i, uint32_t pin_id) {
    if (!g_shm_poolfree) return;   // flag off: pinned forever, as on main
    if (pin_id == 0 || slot_i >= (uint32_t)LINUX_SHM_SLOTS) return;   // untracked/full
    bool rel = false;
    {
        SpinLockGuard _g(g_shm_lock);
        LinuxShmObj& sh = g_linux_shm[slot_i];
        if (!sh.used) return;
        int found = -1;
        for (int i = 0; i < sh.pin_n; i++) if (sh.pin_ids[i] == pin_id) { found = i; break; }
        if (found < 0) return;
        sh.pin_ids[found] = sh.pin_ids[--sh.pin_n];
        if (sh.pins) sh.pins--;
        rel = (sh.pins == 0);
    }
    if (rel) shm_maybe_release((int)slot_i);
}

// live wallpaper rings: a plain pin taken and dropped by the kernel itself (no
// pass id: the wl.poolfree flag only governs SCM_RIGHTS passes). the slot's gen
// makes a late unpin of a recycled slot a no-op.
bool LinuxSyscall::KernelPinMemfd(int fd, uint8_t** base, uint64_t* size, uint32_t* slot, uint32_t* gen) {
    LinuxProcess* lp = LinuxSyscall::Current();
    if (!lp) return false;
    SpinLockGuard _g(g_shm_lock);
    LinuxShmObj* s = shm_for_fd(lp, fd);
    if (!s || !s->base || !s->size || s->borrowed) return false;
    s->pins++;
    if (base) *base = s->base;
    if (size) *size = s->size;
    if (slot) *slot = (uint32_t)(s - g_linux_shm);
    if (gen)  *gen  = s->gen;
    return true;
}

void LinuxSyscall::KernelUnpinMemfd(uint32_t slot_i, uint32_t gen) {
    if (slot_i >= (uint32_t)LINUX_SHM_SLOTS) return;
    bool rel = false;
    {
        SpinLockGuard _g(g_shm_lock);
        LinuxShmObj& sh = g_linux_shm[slot_i];
        if (!sh.used || sh.gen != gen || sh.pins == 0) return;
        sh.pins--;
        rel = (sh.pins == 0);
    }
    if (rel) shm_maybe_release((int)slot_i);
}

void LinuxSyscall::ShmKinds(int* pinned_slots, uint64_t* pinned_bytes, int* borrowed_slots) {
    if (pinned_slots) *pinned_slots = 0;
    if (pinned_bytes) *pinned_bytes = 0;
    if (borrowed_slots) *borrowed_slots = 0;
    for (int i = 0; i < LINUX_SHM_SLOTS; i++) {
        if (!g_linux_shm[i].used) continue;
        if (g_linux_shm[i].pins) {
            if (pinned_slots) (*pinned_slots)++;
            if (pinned_bytes) *pinned_bytes += g_linux_shm[i].size;
        }
        if (g_linux_shm[i].borrowed && borrowed_slots) (*borrowed_slots)++;
    }
}

void LinuxSyscall::SetMmapReuse(bool on) { g_mmap_reuse = on; }
void LinuxSyscall::SetMmapNoCtid(bool on) { g_mmap_noctid = on; }
void LinuxSyscall::SetGroupBump(bool on) { g_mm_groupbump = on; }
void LinuxSyscall::SetCtidBelt(bool on) { g_mm_ctidbelt = on; }
void LinuxSyscall::SetMmapAudit(bool on) {
    g_mm_audit = on;
}
void LinuxSyscall::MmapAuditDump() {
    if (!g_mm_audit) return;
    uint64_t a, bl, o, c;
    { SpinLockCpuGuard _g(g_mmap_lock); a = g_aud_auto; bl = g_aud_below; o = g_aud_ovl; c = g_aud_ctid; }
    SerialLogger::Log("[mmapaudit] auto="); SerialLogger::LogDec((int)a);
    SerialLogger::Log(" below="); SerialLogger::LogDec((int)bl);
    SerialLogger::Log(" overlap_unmapped="); SerialLogger::LogDec((int)o);
    SerialLogger::Log(" live_ctid="); SerialLogger::LogDec((int)c);
    SerialLogger::Log(g_mm_groupbump ? " groupbump" : " perthread");
    SerialLogger::Log(g_mm_ctidbelt ? " belt" : " nobelt");
    SerialLogger::Log("\r\n");
}
void LinuxSyscall::SetPoolFree(bool on) { g_shm_poolfree = on; }
uint32_t LinuxSyscall::ShmUntracked() { return g_shm_untracked; }
void LinuxSyscall::SetMmapNoFlush(bool on) { g_mmap_noflush = on; }
bool LinuxSyscall::MmapReuseEnabled() { return g_mmap_reuse; }
// L2 cache self-test: random insert/take/forget against a per-page reference
// model, no workload needed. checks no hole leaves freed pages, holes never
// overlap and a taken range is never handed twice.
namespace lsx {
static uint64_t holetest_rand(uint64_t* s) {
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s;
}
}
bool LinuxSyscall::MmapHoleSelfTest(uint64_t ops, uint64_t* done_out, uint64_t* fail_out) {
    const uint64_t AS_KEY = 0x4D4D4150484F4C45ull;
    const uint64_t BASE   = 0x0000100000000000ull;
    const uint32_t PAGES  = 1u << 16;
    const uint32_t MAXLEN = 64;
    uint8_t* model = (uint8_t*)KernelHeap::Alloc(PAGES);
    if (!model) return false;
    memset(model, 0, PAGES);
    // a private table instance: the live g_holes is never touched.
    MmapHole* H = (MmapHole*)KernelHeap::Alloc(sizeof(MmapHole) * MMAP_HOLES);
    if (!H) { KernelHeap::Free(model); return false; }
    int N = 0; uint64_t C = 0;
    {
        N = 0;
    }
    uint64_t seed = 0x9E3779B97F4A7C15ull, fails = 0;
    for (uint64_t n = 0; n < ops; n++) {
        if ((n & 8191) == 8191) Scheduler::YieldNow();   // a million ops must not hog the cpu
        uint32_t op = (uint32_t)(holetest_rand(&seed) % 100);
        if (op < 45) {
            uint32_t start = (uint32_t)(holetest_rand(&seed) % (PAGES - MAXLEN));
            uint32_t len = 1 + (uint32_t)(holetest_rand(&seed) % MAXLEN);
            for (uint32_t i = 0; i < len; i++) model[start + i] = 1;
            uint64_t va = BASE + (uint64_t)start * PAGE_SIZE;
            hole_insert_in(H, &N, &C, AS_KEY, va, va + (uint64_t)len * PAGE_SIZE);
            // every step: exactly one hole covers the inserted range, it lies
            // inside freed pages and no other hole touches it.
            int cover = 0;
            for (int h = 0; h < N; h++) {
                if (H[h].as != AS_KEY) continue;
                uint64_t hs = H[h].start, he = hs + H[h].len;
                if (hs < va + (uint64_t)len * PAGE_SIZE && va < he) {
                    cover++;
                    if (hs > va || he < va + (uint64_t)len * PAGE_SIZE) fails++;
                    uint64_t st = (hs - BASE) / PAGE_SIZE;
                    uint32_t l = (uint32_t)(H[h].len / PAGE_SIZE);
                    if (hs < BASE || st + l > PAGES) { fails++; continue; }
                    for (uint32_t i = 0; i < l; i++) if (!model[st + i]) { fails++; break; }
                }
            }
            if (cover != 1) fails++;
        } else if (op < 90) {
            uint32_t len = 1 + (uint32_t)(holetest_rand(&seed) % MAXLEN);
            uint64_t va = 0;
            bool got;
            {
                got = hole_find_in(H, &N, AS_KEY, (uint64_t)len * PAGE_SIZE, &va);
                if (got) {
                    uint64_t st = (va - BASE) / PAGE_SIZE;
                    for (uint32_t i = 0; i < len; i++)
                        if (st + i >= PAGES || !model[st + i]) { fails++; break; }
                    for (int h = 0; h < N; h++) {
                        if (H[h].as != AS_KEY) continue;
                        if (va < H[h].start + H[h].len &&
                            H[h].start < va + (uint64_t)len * PAGE_SIZE) { fails++; break; }
                    }
                    for (uint32_t i = 0; i < len; i++) if (st + i < PAGES) model[st + i] = 0;
                }
            }
        } else {
            N = 0;
        }
        if ((n & 1023) == 0) {
            for (int h = 0; h < N; h++) {
                if (H[h].as != AS_KEY) continue;
                if (H[h].start < BASE) { fails++; continue; }
                uint64_t st = (H[h].start - BASE) / PAGE_SIZE;
                uint32_t l = (uint32_t)(H[h].len / PAGE_SIZE);
                if (st + l > PAGES) { fails++; continue; }
                for (uint32_t i = 0; i < l; i++) if (!model[st + i]) { fails++; break; }
                for (int k = h + 1; k < N; k++) {
                    if (H[k].as != AS_KEY) continue;
                    if (H[h].start < H[k].start + H[k].len &&
                        H[k].start < H[h].start + H[h].len) fails++;
                }
            }
        }
    }
    {
        N = 0;
    }
    KernelHeap::Free(model);
    KernelHeap::Free(H);
    if (done_out) *done_out = ops;
    if (fail_out) *fail_out = fails;
    return fails == 0;
}

void LinuxSyscall::MmapReuseDump() {
    if (!g_mmap_reuse) return;
    int holes, pend; uint64_t cached, hits, bump, rej, unacked, late, pdrop;
    {
        SpinLockGuard _g(g_hole_lock);
        holes = g_hole_n; cached = g_hole_cached; hits = g_hole_hits;
        bump = g_hole_bump; rej = g_hole_rej; unacked = g_hole_flush_unacked;
        pend = g_pend_n; late = g_hole_pend_late; pdrop = g_hole_pend_drop;
    }
    SerialLogger::Log("[mmapreuse] holes="); SerialLogger::LogDec(holes);
    SerialLogger::Log(" cached="); SerialLogger::LogDec((int)cached);
    SerialLogger::Log(" hits="); SerialLogger::LogDec((int)hits);
    SerialLogger::Log(" bump="); SerialLogger::LogDec((int)bump);
    SerialLogger::Log(" rej="); SerialLogger::LogDec((int)rej);
    SerialLogger::Log(" unproven="); SerialLogger::LogDec((int)unacked);
    SerialLogger::Log(" pend="); SerialLogger::LogDec(pend);
    SerialLogger::Log(" late="); SerialLogger::LogDec((int)late);
    SerialLogger::Log(" pdrop="); SerialLogger::LogDec((int)pdrop);
    SerialLogger::Log(" ctidskip="); SerialLogger::LogDec((int)g_hole_ctid_skip);
    SerialLogger::Log(" timeouts="); SerialLogger::LogDec((int)SMP::TlbFlushTimeouts());
    SerialLogger::Log(g_mmap_noflush ? " NOFLUSH" : "");
    SerialLogger::Log("\r\n");
}
void LinuxSyscall::SetMapTrace(bool on) { g_maptrace = on; }
void LinuxSyscall::MapStatsDump() {
    if (!g_maptrace) return;
    SerialLogger::Log("[vmtrace] mmap calls="); SerialLogger::LogDec((int)g_mm_calls);
    SerialLogger::Log(" kb="); SerialLogger::LogDec((int)(g_mm_bytes >> 10));
    SerialLogger::Log(" anon="); SerialLogger::LogDec((int)g_mm_anon_calls);
    SerialLogger::Log("/"); SerialLogger::LogDec((int)(g_mm_anon_bytes >> 10));
    SerialLogger::Log("KB fd="); SerialLogger::LogDec((int)g_mm_fd_calls);
    SerialLogger::Log("/"); SerialLogger::LogDec((int)(g_mm_fd_bytes >> 10));
    SerialLogger::Log("KB top=");
    bool used[64] = {};
    for (int n = 0; n < 5; n++) {
        int best = -1;
        for (int i = 0; i < g_mm_sz_n; i++) {
            if (used[i]) continue;
            if (best < 0 || g_mm_sz[i].calls > g_mm_sz[best].calls) best = i;
        }
        if (best < 0) break;
        used[best] = true;
        SerialLogger::LogHex64(g_mm_sz[best].size);
        SerialLogger::Log(":"); SerialLogger::LogDec((int)g_mm_sz[best].calls);
        SerialLogger::Log(n == 4 ? "" : ",");
    }
    SerialLogger::Log(" | munmap calls="); SerialLogger::LogDec((int)g_mu_calls);
    SerialLogger::Log(" kb="); SerialLogger::LogDec((int)(g_mu_bytes >> 10));
    SerialLogger::Log(" top=");
    bool mused[64] = {};
    for (int n = 0; n < 5; n++) {
        int best = -1;
        for (int i = 0; i < g_mu_sz_n; i++) {
            if (mused[i]) continue;
            if (best < 0 || g_mu_sz[i].calls > g_mu_sz[best].calls) best = i;
        }
        if (best < 0) break;
        mused[best] = true;
        SerialLogger::LogHex64(g_mu_sz[best].size);
        SerialLogger::Log(":"); SerialLogger::LogDec((int)g_mu_sz[best].calls);
        SerialLogger::Log(n == 4 ? "\r\n" : ",");
    }
}

void LinuxSyscall::CensusCounts(int* recs_active, int* recs_exited,
                                int* shm_slots, uint64_t* shm_bytes) {
    int a = 0, e = 0, n = 0;
    uint64_t b = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        if (!procs[i].active) continue;
        a++;
        if (procs[i].exited) e++;
    }
    for (int i = 0; i < LINUX_SHM_SLOTS; i++) {
        if (!g_linux_shm[i].used) continue;
        n++;
        b += g_linux_shm[i].size;
    }
    *recs_active = a; *recs_exited = e; *shm_slots = n; *shm_bytes = b;
}

// total active regions of p's table, inline plus chunks (census).
int LinuxSyscall::ActiveRegionCount(Process* p) {
    if (!p) return 0;
    RegionExt* rx = rext_find(p);
    int n = 0;
    for (int i = 0, rn = region_limit(rx); i < rn; i++) if (region_at(p, rx, i)->active) n++;
    return n;
}

int LinuxSyscall::ActiveProcessCount() {
    int n = 0;
    for (int i = 0; i < LINUX_MAX_PROCS; i++)
        if (procs[i].active) n++;
    return n;
}
// real memory numbers for /proc and sysinfo
// bytes of live memfd / wl_shm objects (the "Shmem" line). unlocked read of the
// slot table: display only, a torn size just shifts the figure by one object.

// virtual size of a process in kb: the active mmap regions (including the
// extension chunks, read lock-free like find_region) plus the brk window and the
// 8 mb main stack, which are not region-table entries. never below the resident
// size, which a real vm size cannot be.
namespace lsx {
uint64_t linux_vm_size_kb(LinuxProcess* lp, uint32_t rss_kb) {
    if (!lp || !lp->task) return rss_kb;
    Process* owner = region_owner(lp->task);
    uint64_t bytes = 0;
    if (owner) {
        RegionExt* rx = rext_find(owner);
        for (int i = 0, rn = region_limit(rx); i < rn; i++) {
            const UserMemoryRegion* r = region_at(owner, rx, i);
            if (r->active && r->end > r->start) bytes += r->end - r->start;
        }
    }
    if (lp->brk_current > lp->brk_base && lp->brk_current - lp->brk_base < (1ULL << 40)) bytes += lp->brk_current - lp->brk_base;
    if (lp->task->user_stack_top) bytes += 8ULL * 1024 * 1024;
    uint64_t kb = bytes / 1024;
    return kb < rss_kb ? rss_kb : kb;
}
}
int64_t LinuxSyscall::sys_brk(uintptr_t addr) {
    LinuxProcess* p = mm_current();
    if (!p) return -1;

    // brk returns the (possibly >4gb) break address; validate against the
    // 64-bit per-process brk window and return it without truncation
    if (addr == 0) return (int64_t)p->brk_current;
    if (addr > p->brk_max) return (int64_t)p->brk_current;
    if (addr < p->brk_base) return (int64_t)p->brk_current;
    if (addr > p->brk_current && !plim::as_allows(p, addr - p->brk_current))
        return (int64_t)p->brk_current;   // RLIMIT_AS

    // same lock as mmap/munmap: the heap region and the range check below
    // must not race a sibling's map.
    VmOriginGuard _vmo(KernelVMM::VMO_BRK);
    MmLock _brk_guard(p->task ? p->task->address_space : 0ull);
    // linux semantics: the break never grows over another mapping. it did here,
    // silently: the heap was demand-mapped over whatever sat above it (the
    // libraries, see the MAP_FIXED note in sys_mmap) and malloc metadata
    // overwrote libstdc++'s hash table. refuse instead; musl's malloc then
    // falls back to mmap.
    if (addr > p->brk_current && p->task && p->task->is_user()) {
        uint64_t gs = align_up_u64(p->brk_current, PAGE_SIZE);
        uint64_t ge = align_up_u64(addr, PAGE_SIZE);
        if (gs < align_up_u64(p->brk_base, PAGE_SIZE)) gs = align_up_u64(p->brk_base, PAGE_SIZE);
        // the heap region itself may already reach past the break (page
        // rounding of the last brk): only what lies above it is new.
        UserMemoryRegion* hr = find_region_by_flag(p->task, USER_REGION_HEAP);
        if (hr && hr->active && hr->end > gs) gs = hr->end;
        if (ge > gs) {
            bool hit = region_overlaps_cross_thread(p->task, gs, ge);
            uint64_t stride = (ge - gs <= (1ull << 20)) ? PAGE_SIZE : align_up_u64((ge - gs) / 256, PAGE_SIZE);
            for (uint64_t v = gs; !hit && v < ge; v += stride) {
                if (KernelVMM::QueryMappingInAddressSpace(p->task->address_space, v) &&
                    (KernelVMM::QueryPageFlagsInAddressSpace(p->task->address_space, v) & PTE_USER))
                    hit = true;
            }
            if (hit) {
                static int s_brk_logs = 0;
                if (s_brk_logs < 4) {
                    s_brk_logs++;
                    SerialLogger::Log("[brk] growth refused, range is mapped: ");
                    SerialLogger::LogHex64(gs); SerialLogger::Log("..");
                    SerialLogger::LogHex64(ge);
                    UserMemoryRegion* br = find_region(p->task, gs);
                    if (br) {
                        SerialLogger::Log(" by region "); SerialLogger::LogHex64(br->start);
                        SerialLogger::Log("-"); SerialLogger::LogHex64(br->end);
                        SerialLogger::Log(" flags="); SerialLogger::LogHex64(br->flags);
                    }
                    SerialLogger::Log("\r\n");
                }
                return (int64_t)p->brk_current;
            }
        }
    }

    bool brk_cleared = false;
    if (p->task && p->task->is_user()) {
        if (!ensure_heap_region(p, p->task, addr, &brk_cleared)) {
            if (!g_mmap_noflush) _brk_guard.settle(brk_cleared);
            return (int64_t)p->brk_current;
        }
    }

    if (p->task && p->task->is_user() && ff_is_firefox(p->task))
        remap_note(6, p->task->address_space, (uint64_t)p->brk_current, addr);
    p->brk_current = addr;
    if (!g_mmap_noflush) _brk_guard.settle(brk_cleared);
    return (int64_t)addr;
}
// this prefetches a lazy file's pages into private frames with kls dropped, then
// re-takes kls and runs the unchanged map path. kurono.mmapprefetch=0 reads under kls.
namespace lsx {
static bool g_mmap_prefetch = true;
}
void LinuxSyscall::SetMmapPrefetch(bool on) { g_mmap_prefetch = on; }
void LinuxSyscall::SetMmapPrefetchVerify(bool on) { g_mmap_pf_verify = on; }
namespace lsx {
constexpr uint64_t MMAP_PF_MIN_BYTES = 64 * 1024;   // smaller reads stay inline
constexpr uint32_t MMAP_PF_CHUNK = 256 * 1024;      // same chunk as the map loop

// a fixed map of a file over the same place of the same file kept the pages that were there. but the
// program may have changed them, the file may have been written since, and the name it was told by
// (a node's address, a descriptor's number) may be another file by now. they are mapped anew;
// kept pages make that cheap. kurono.mapreuse=1: keep them (old).
static bool map_keeps_old() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.mapreuse=1") ? 1 : 0;
    return s == 1;
}
struct MmapPrefetch {
    const void* node = nullptr;   // identity only, never dereferenced after the release
    uint32_t fsize = 0;
    uint64_t off = 0;             // file offset of frames[0]
    uint64_t npages = 0;
    void** frames = nullptr;      // frames[i]: file bytes [off + i*4k, +4k), zero tail
    PathBuf kpath;   // the KFS path the bytes came from
    int pin = -1;                 // a kvfs handle kept open, so its node cannot become another file
    uint32_t gen = 0;             // the ext4 open the bytes came from
    int pc = -1;                  // the file's kept pages, pinned (ls_pcache.cpp)
    ~MmapPrefetch() { release(); pc_unpin(pc); if (pin >= 0) kvfs_release(pin); }
    void release() {
        if (frames) {
            for (uint64_t i = 0; i < npages; i++)
                if (frames[i]) PMM::FreeBytes(frames[i], PAGE_SIZE);
            KernelHeap::Free(frames);
        }
        frames = nullptr; npages = 0; node = nullptr;
    }
    // the frame mmap_prefetch_off filled for file offset fpos, or nullptr
    void* take_id(const void* id, uint32_t g, uint64_t fs, uint64_t fpos) {
        if (!frames || !id || id != node || g != gen || fs != fsize || fpos < off || ((fpos - off) & (PAGE_SIZE - 1))) return nullptr;
        const uint64_t i = (fpos - off) / PAGE_SIZE;
        if (i >= npages) return nullptr;
        void* f = frames[i];
        frames[i] = nullptr;
        return f;
    }
    // hand over the prefilled frame for file offset fpos, or nullptr. the node
    // must still be the same lazy file: same pointer, size and KFS path (a freed
    // and reused node, or one a writer materialized meanwhile, gets nothing).
    void* take(const KVFSNode* n, uint32_t fs, uint64_t fpos) {
        if (!frames || !n || (const void*)n != node || fs != fsize || fpos < off) return nullptr;
        if (!n->lazy_kfs || n->content || !kpath.ok()) return nullptr;
        for (int k = 0; k < KVFS_MAX_PATH; k++) {
            if (n->link_target[k] != kpath[k]) return nullptr;
            if (!kpath[k]) break;
        }
        uint64_t d = fpos - off;
        if (d & (PAGE_SIZE - 1)) return nullptr;
        uint64_t i = d / PAGE_SIZE;
        if (i >= npages) return nullptr;
        void* f = frames[i];
        frames[i] = nullptr;
        return f;
    }
};

// this reads a lazy file into a fresh buffer with kls released, and adopts it
// only if the node is unchanged. kurono.wrprefetch=0 reverts.
static bool g_wr_prefetch = true;
static uint64_t g_wr_pf_calls = 0, g_wr_pf_adopted = 0, g_wr_pf_kb = 0;
static const uint32_t WR_PF_MIN_BYTES = 64u * 1024u;
void write_prefetch_lazy(LinuxProcess* proc, int fd) {
    if (!g_wr_prefetch || !proc || fd < 0 || fd >= LINUX_MAX_FDS) return;
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) return;
    if (!g_x64_entry[cpu] || !kls_held_here() || g_kls_depth[cpu] != 1 || elided_here()) return;
    LinuxFd* lfd = &proc->fds[fd];
    if (!lfd->open || lfd->type != LFD_KVFS || !fd_path(lfd)[0]) return;
    { LinuxShmObj* shm = shm_for_fd(proc, fd); if (shm && shm->base) return; }
    KVFSNode* node = KVFS::Resolve(fd_path(lfd));
    if (!node || node->is_dir() || !node->lazy_kfs || node->content) return;
    uint32_t fsize = node->size;
    if (fsize < WR_PF_MIN_BYTES) return;
    PathBuf kpath;
    PathBuf upath;
    if (!kpath.ok() || !upath.ok()) return;
    if (!path_copy(kpath, kpath.cap, node->link_target)) return;
    if (!path_copy(upath, upath.cap, fd_path(lfd))) return;
    uint32_t pid = proc->pid;
    Process* task = proc->task;

    uint32_t me = cpu + 1u;
    int depth = g_kls_depth[cpu];
    kp_pause(cpu);
    g_kls_hold_start_ms[cpu] = 0;
    { uint32_t kls_exp = me; __atomic_compare_exchange_n(&g_kls_word, &kls_exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED); }   // cas, not a store: a hard steal may have taken it since we checked; never erase the thief
    uint32_t cap = 0;
    uint8_t* buf = (uint8_t*)KVFS::AllocLazyContent(fsize, &cap);
    bool ok = buf != nullptr;
    const uint32_t chunk = 256u * 1024u;   // the vfs lock is held one chunk at a time
    for (uint32_t pos = 0; ok && pos < fsize; pos += chunk) {
        uint32_t want = fsize - pos < chunk ? fsize - pos : chunk;
        int got = KVFS::ReadLazyPath(kpath, pos, want, buf + pos);
        if (got < 0 || (uint32_t)got < want) ok = false;
    }
    kls_acquire_spin(cpu, me);
    g_kls_depth[cpu] = depth;
    g_kls_hold_start_ms[cpu] = Timer::GetRealMs64();
    kp_resume(cpu);
    g_wr_pf_calls++;
    // the world may have moved while kls was dropped: same process, same open fd
    // on the same path, and kvfs checks the node itself.
    LinuxProcess* cur = LinuxSyscall::Current();
    bool same = ok && cur == proc && proc->pid == pid && proc->task == task &&
                proc->fds[fd].open && proc->fds[fd].type == LFD_KVFS;
    for (int i = 0; same && i < upath.cap; i++) {
        if (fd_path(&proc->fds[fd])[i] != upath[i]) same = false;
        if (!upath[i]) break;
    }
    KVFSNode* now = same ? KVFS::Resolve(upath) : nullptr;
    if (now && KVFS::AdoptLazyContent(now, kpath, fsize, buf, cap)) {
        g_wr_pf_adopted++; g_wr_pf_kb += fsize / 1024u;
    } else if (buf && !now) {
        KernelHeap::Free(buf);
    }
    // AdoptLazyContent frees the buffer itself when it refuses it.
}
}
void LinuxSyscall::SetWritePrefetch(bool on) { g_wr_prefetch = on; }   // kurono.wrprefetch=0

namespace lsx {
static uint64_t user_leaf(uint64_t as, uint64_t va);
static bool mmap_prefetch(LinuxProcess* proc, Process* task, uintptr_t addr, uint64_t length,
                          uint32_t flags, int fd, uint64_t offset, MmapPrefetch* pf) {
    if (!g_mmap_prefetch || fd < 0 || fd >= LINUX_MAX_FDS) return true;
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) return true;
    // only a ring-3 mmap(2) through the x64 gate holding the kls exactly once:
    // in-kernel callers (exec, the loader) may rely on the lock staying held.
    if (!g_x64_entry[cpu] || !current_syscall_frame || current_syscall_frame->rax != 9) return true;
    if (!kls_held_here() || g_kls_depth[cpu] != 1 || elided_here()) return true;
    LinuxFd* lfd = &proc->fds[fd];
    if (!lfd->open || lfd->type != LFD_KVFS) return true;
    { LinuxShmObj* shm = shm_for_fd(proc, fd); if (shm && shm->base) return true; }
    KVFSNode* node = KVFS::Resolve(fd_path(lfd));
    if (!node || node->is_dir() || !node->lazy_kfs || node->content) return true;
    uint32_t fsize = node->size;
    if (offset >= fsize) return true;
    uint64_t msize = align_up_u64(length, PAGE_SIZE);
    if (!msize || msize < length) return true;
    uint64_t fend = offset + msize;
    if (fend < offset || fend > fsize) fend = fsize;
    uint64_t np = (fend - offset + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np * PAGE_SIZE < MMAP_PF_MIN_BYTES) return true;

    void** frames = (void**)KernelHeap::Alloc(np * sizeof(void*));
    if (!frames) return true;
    for (uint64_t i = 0; i < np; i++) frames[i] = nullptr;
    // a fixed overlay of the same file at the same offset keeps the resident
    // frame (the map loop's reuse test): those pages need no read. a peek under
    // the mmap lock; the map loop decides again for real.
    uint64_t need = 0;
    {
        MmLock _g(task->address_space);
        bool fixed = (flags & 0x10) != 0;
        uint64_t vbase = addr & ~(uint64_t)(PAGE_SIZE - 1);
        UserMemoryRegion* freg = fixed ? find_region(task, vbase) : nullptr;
        bool same_backing = map_keeps_old() && freg && freg->file_node == (const void*)node &&
                            freg->file_off_base != ~0ull;
        for (uint64_t i = 0; i < np; i++) {
            if (same_backing) {
                uint64_t va = vbase + i * PAGE_SIZE;
                if (KernelVMM::QueryMappingInAddressSpace(task->address_space, va) &&
                    freg->file_off_base + (va - freg->start) == offset + i * PAGE_SIZE)
                    continue;
            }
            frames[i] = (void*)1;   // marker: needs a read
            need++;
        }
    }
    if (need * PAGE_SIZE < MMAP_PF_MIN_BYTES) { KernelHeap::Free(frames); return true; }
    char* kpath = pf->kpath;
    if (!kpath || !path_copy(kpath, pf->kpath.cap, node->link_target)) return true;
    uint32_t pid = proc->pid;

    // drop the kls for the i/o (same release/re-acquire as kls_relax, plus the
    // hold watchdog).
    uint32_t me = cpu + 1u;
    int depth = g_kls_depth[cpu];
    kp_pause(cpu);
    g_kls_hold_start_ms[cpu] = 0;
    { uint32_t kls_exp = me; __atomic_compare_exchange_n(&g_kls_word, &kls_exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED); }   // cas, not a store: a hard steal may have taken it since we checked; never erase the thief
    uint64_t t0 = kp_tsc();
    // frames are allocated with the lock dropped too (the pmm has its own
    // guard): a 128 mb library is 32768 of them. on a failure the remaining
    // markers are cleared, so release() only ever frees real frames.
    bool ok = true;
    for (uint64_t i = 0; i < np; i++) {
        if (!frames[i]) continue;
        frames[i] = ok ? PMM::AllocBytes(PAGE_SIZE) : nullptr;
        if (!frames[i]) ok = false;
    }
    uint8_t* rdbuf = ok ? (uint8_t*)PMM::AllocBytes(MMAP_PF_CHUNK) : nullptr;
    if (!rdbuf) ok = false;
    pf->node = node; pf->fsize = fsize; pf->off = offset; pf->npages = np; pf->frames = frames;
    const uint64_t per_chunk = MMAP_PF_CHUNK / PAGE_SIZE;
    for (uint64_t c = 0; c < np && ok; c += per_chunk) {
        uint64_t ce = c + per_chunk < np ? c + per_chunk : np;
        bool any = false;
        for (uint64_t i = c; i < ce; i++) if (frames[i]) { any = true; break; }
        if (!any) continue;
        uint64_t fpos = offset + c * PAGE_SIZE;
        uint64_t want = (uint64_t)fsize - fpos;
        if (want > (ce - c) * PAGE_SIZE) want = (ce - c) * PAGE_SIZE;
        int got = KVFS::ReadLazyPath(kpath, (uint32_t)fpos, (uint32_t)want, rdbuf);
        // a short read inside the file is an error here, not a zero tail. the map path then reads the file
        // the regular way.
        if (got < 0 || (uint64_t)got < want) { ok = false; break; }
        for (uint64_t i = c; i < ce; i++) {
            if (!frames[i]) continue;
            uint64_t within = (i - c) * PAGE_SIZE;
            uint64_t copy = 0;
            if (within < (uint64_t)got) {
                copy = (uint64_t)got - within;
                if (copy > PAGE_SIZE) copy = PAGE_SIZE;
                memcpy(frames[i], rdbuf + within, copy);
            }
            if (copy < PAGE_SIZE) memset((uint8_t*)frames[i] + copy, 0, PAGE_SIZE - copy);
            g_mmap_pf_pages++;
        }
    }
    uint64_t t1 = kp_tsc();
    kls_acquire_spin(cpu, me);
    g_kls_depth[cpu] = depth;
    g_kls_hold_start_ms[cpu] = Timer::GetRealMs64();
    kp_resume(cpu);
    g_mmap_pf_calls++;
    if (g_kp_tpu) g_mmap_pf_us += (t1 - t0) / g_kp_tpu;
    if (rdbuf) PMM::FreeBytes(rdbuf, MMAP_PF_CHUNK);
    if (!ok) pf->release();   // the map path reads (and fails) the regular way
    LinuxProcess* cur = LinuxSyscall::Current();
    if (cur != proc || proc->task != task || proc->pid != pid) { pf->release(); return false; }
    return true;
}

// this does the same read-ahead for a lazy kvfs map off kls and a private ext4
// map, reading with neither lock held. kurono.mmap.readlock=1 reads under locks.
static bool mmap_prefetch_off(LinuxProcess* proc, Process* task, uintptr_t addr, uint64_t length,
                              uint32_t flags, int fd, uint64_t offset, MmapPrefetch* pf) {
    static int s_old = -1;
    if (s_old < 0) s_old = ls_boot_flag("kurono.mmap.readlock=1") ? 1 : 0;
    if (s_old || !g_mmap_prefetch || fd < 0 || fd >= LINUX_MAX_FDS || pf->frames || (offset & (PAGE_SIZE - 1))) return true;
    const uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS || !g_x64_entry[cpu] || !current_syscall_frame || current_syscall_frame->rax != 9) return true;
    const bool el = elided_here();
    if (el ? kls_held_here() : (!kls_held_here() || g_kls_depth[cpu] != 1)) return true;
    if (mm_lock_held_any()) return true;
    LinuxFd* const ftab = proc->fds;
    LinuxFd* const lfd = &ftab[fd];
    int bfd = -1;
    const void* id = nullptr;
    uint64_t fsize = 0;
    uint32_t gen = 0;
    if (el) {
        {
            SpinLockGuard fg(fdt_hdr(ftab)->lock);
            // a writable shared map gets the file's own pages, not a copy
            if (lfd->open && lfd->type == LFD_KVFS && lfd->backend_fd >= 0 && !((flags & 1) && (lfd->flags & 3) == L_O_RDWR)) {
                bfd = lfd->backend_fd;
                kvfs_pin(bfd);
                pf->pin = bfd;
            }
        }
        uint32_t sz = 0; bool lazy = false;
        // a file that is in memory too: git maps a pack of 500 mb, and copying it under the lock
        // stopped its other threads, and every program on the same stripe (the wi-fi and bluetooth
        // drivers, the player), for 100 ms at a time. a shared map takes the file's own pages.
        if (bfd < 0 || !KVFS::HandleInfo(bfd, &id, &sz, &lazy) || (!lazy && ((flags & 1) || KVFS::FdIsDevice(bfd)))) return true;
        fsize = sz;
        if (lazy && offset < fsize && length && align_up_u64(length, PAGE_SIZE) >= length && offset + align_up_u64(length, PAGE_SIZE) > offset) {
            if (g_fmap_live) fmap_flush(id, 0, 0);   // as below; it makes the file one that is in memory
            const uint32_t pid = proc->pid;
            pf->pc = pc_get(bfd, id, offset, align_up_u64(length, PAGE_SIZE));
            if (LinuxSyscall::Current() != proc || proc->task != task || proc->pid != pid) return false;
            if (pf->pc >= 0) { pf->node = id; pf->fsize = sz; return true; }
        }
    } else {
        if ((flags & 1) || !lfd->open || lfd->type != LFD_EXT4 || lfd->backend_fd < 0 || (lfd->flags & 3) == L_O_WRONLY) return true;
        bfd = lfd->backend_fd;
        gen = lfd->bgen;
        Ext4Vol* const v = Ext4Vol::FdVol(bfd);
        Ext4Inode in;
        if (!v || !v->IsMounted() || Ext4::StatByFd(bfd, &in) != 0 || (in.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG) return true;
        fsize = (uint64_t)in.i_size_lo | ((uint64_t)in.i_size_high << 32);
        id = (const void*)(uintptr_t)(unsigned)(bfd + 1);   // the map body's name for it
    }
    const uint64_t msize = align_up_u64(length, PAGE_SIZE);
    if (offset >= fsize || !msize || msize < length || offset + msize < offset) return true;
    const uint64_t fend = offset + msize < fsize ? offset + msize : fsize;
    const uint64_t np = (fend - offset + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np * PAGE_SIZE < MMAP_PF_MIN_BYTES || np > PMM::GetFreeFrames() || fsize > 0xFFFFFFFFull) return true;
    void** frames = (void**)KernelHeap::Alloc(np * sizeof(void*));
    if (!frames) return true;
    memset(frames, 0, np * sizeof(void*));
    // the pages a fixed overlay keeps need no read (the map body's own test)
    uint64_t need = 0;
    {
        MmLock _g(task->address_space);
        const uint64_t vbase = addr & ~(uint64_t)(PAGE_SIZE - 1);
        UserMemoryRegion* freg = (flags & 0x10) ? find_region(task, vbase) : nullptr;
        const bool same = map_keeps_old() && freg && freg->file_node == id && freg->file_off_base != ~0ull;
        for (uint64_t i = 0; i < np; i++) {
            const uint64_t va = vbase + i * PAGE_SIZE;
            if (same && freg->file_off_base + (va - freg->start) == offset + i * PAGE_SIZE &&
                user_leaf(task->address_space, va)) continue;
            frames[i] = (void*)1;
            need++;
        }
    }
    if (need * PAGE_SIZE < MMAP_PF_MIN_BYTES) { KernelHeap::Free(frames); return true; }
    const uint32_t me = cpu + 1u, pid = proc->pid;
    const int depth = g_kls_depth[cpu];
    if (!el) {   // the release and the retake of mmap_prefetch
        kp_pause(cpu);
        g_kls_hold_start_ms[cpu] = 0;
        uint32_t e = me;
        __atomic_compare_exchange_n(&g_kls_word, &e, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    if (el && g_fmap_live) fmap_flush(id, 0, 0);   // the copy sees mapped writes
    bool ok = true;
    for (uint64_t i = 0; i < np; i++) {
        if (!frames[i]) continue;
        frames[i] = ok ? PMM::AllocBytes(PAGE_SIZE) : nullptr;
        if (!frames[i]) ok = false;
    }
    uint8_t* rdbuf = ok ? (uint8_t*)PMM::AllocBytes(MMAP_PF_CHUNK) : nullptr;
    if (!rdbuf) ok = false;
    pf->node = id; pf->gen = gen; pf->fsize = (uint32_t)fsize; pf->off = offset; pf->npages = np; pf->frames = frames;
    const uint64_t per = MMAP_PF_CHUNK / PAGE_SIZE;
    for (uint64_t c = 0; c < np && ok; c += per) {
        const uint64_t ce = c + per < np ? c + per : np;
        bool any = false;
        for (uint64_t i = c; i < ce && !any; i++) any = frames[i] != nullptr;
        if (!any) continue;
        const uint64_t fpos = offset + c * PAGE_SIZE;
        uint64_t want = fsize - fpos;
        if (want > (ce - c) * PAGE_SIZE) want = (ce - c) * PAGE_SIZE;
        const int got = el ? KVFS::ReadHandleAt(bfd, (uint32_t)fpos, (uint32_t)want, rdbuf, id)
                           : Ext4::PReadFd(bfd, fpos, rdbuf, (uint32_t)want, gen);
        if (got < 0 || (uint64_t)got < want) { ok = false; break; }   // the map body decides what that means
        for (uint64_t i = c; i < ce; i++) {
            if (!frames[i]) continue;
            const uint64_t at = (i - c) * PAGE_SIZE;
            const uint64_t n = want - at < PAGE_SIZE ? want - at : PAGE_SIZE;
            memcpy(frames[i], rdbuf + at, n);
            if (n < PAGE_SIZE) memset((uint8_t*)frames[i] + n, 0, PAGE_SIZE - n);
        }
    }
    if (!el) {
        kls_acquire_spin(cpu, me);
        g_kls_depth[cpu] = depth;
        g_kls_hold_start_ms[cpu] = Timer::GetRealMs64();
        kp_resume(cpu);
    }
    if (rdbuf) PMM::FreeBytes(rdbuf, MMAP_PF_CHUNK);
    if (!ok) pf->release();
    if (LinuxSyscall::Current() != proc || proc->task != task || proc->pid != pid) { pf->release(); return false; }
    return true;
}

// declared before MmLock in sys_munmap, so it runs after the mm stripe is dropped:
// write back what the unmapped range held and free pages nobody maps.
struct FmapDrainOnExit {
    uint32_t seen = __atomic_load_n(&g_fmap_unmaps, __ATOMIC_RELAXED);
    ~FmapDrainOnExit() {
        if (seen != __atomic_load_n(&g_fmap_unmaps, __ATOMIC_RELAXED)) { fmap_flush_all(); fmap_sweep(); }
    }
};

// MAP_SHARED of a kvfs file: map the file's shared pages (entry fm). the caller
// holds mm.
// the frame a program's own mapping holds at va, 0 when there is none. the kernel's low
// view of ram answers QueryMapping too: a fixed mapping over it must not give that
// frame back, it is not the program's.
static uint64_t user_leaf(uint64_t as, uint64_t va) {
    if (!(KernelVMM::QueryPageFlagsInAddressSpace(as, va) & PTE_USER)) return 0;
    return KernelVMM::QueryMappingInAddressSpace(as, va);
}

// a fixed shared mapping takes over what the table says about its range. the old entry
// stayed, and when it allowed writing and the new mapping did not, the fault handler
// went by the entry and made the page writable again: a page two user mode linux
// programs shared after a fork was written by both.
static void region_take_over(Process* task, uint64_t start, uint64_t end, uint64_t pflags) {
    Process* own = region_owner(task);
    RegionExt* rx = rext_find(own);
    for (int i = 0; i < region_limit(rx); i++) {
        UserMemoryRegion* r = region_at(own, rx, i);
        if (!r->active || start >= r->end || end <= r->start) continue;
        const uint64_t s = start > r->start ? start : r->start, e = end < r->end ? end : r->end;
        if (!split_or_trim_region(own, r, s, e)) return;   // no room for the split: the old entry stands
        rx = rext_find(own);
    }
    add_region(task, start, end, pflags, USER_REGION_MMAP);
}

// an anonymous MAP_FIXED: [start, end) is now anonymous memory with these rights,
// whatever regions were under it. the brk heap's region is left whole.
static void region_fixed_anon(Process* task, uint64_t start, uint64_t end, uint64_t pflags) {
    Process* own = region_owner(task);
    RegionExt* rx = rext_find(own);
    bool heap = false;
    for (int i = 0; i < region_limit(rx); i++) {
        UserMemoryRegion* r = region_at(own, rx, i);
        if (!r->active || start >= r->end || end <= r->start) continue;
        if (r->flags & USER_REGION_HEAP) { heap = true; continue; }
        // one region already says all of it
        if (r->start <= start && r->end >= end && r->page_flags == pflags && (r->flags & USER_REGION_DEMAND_ZERO)) return;
        const uint64_t s = start > r->start ? start : r->start, e = end < r->end ? end : r->end;
        if (!split_or_trim_region(own, r, s, e)) return;   // no room for the split: the old entry stands
        rx = rext_find(own);
    }
    if (!heap) add_region(task, start, end, pflags, USER_REGION_DEMAND_ZERO | USER_REGION_MMAP);
}

// a fixed map parks what it replaces, and the ring of parked frames has room for 64 mb: one large
// library over its own whole map ran it full, and what fell out was never freed. a round every
// 2048 pages, as unmap has them. the caller holds mm, whose waiters answer the round.
struct Displaced {
    MmLock& mm;
    uint32_t n = 0;
    void add(uint64_t old) {
        if (!old) return;
        user_frame_quarantine(old);
        mm.owe();
        if (++n < 2048) return;
        n = 0;
        SMP::BroadcastTlbFlush();
        for (int i = 0; i < 16; i++) { const int had = parked_frames(); quarantine_drain(); if (parked_frames() >= had) break; }
    }
};
// n frames at va, each with a reference for the mapping; what the program had there is parked.
// false: no memory, the references of the pages that did not get in are given back.
static bool map_frames(Process* task, uint64_t va, const uint64_t* fr, uint32_t n, uint64_t pflags, bool fixed, Displaced& gone) {
    for (uint32_t i = 0; i < n; ) {
        uint64_t old[128];
        const uint64_t at = va + (uint64_t)i * PAGE_SIZE;
        uint32_t did = KernelVMM::MapUserRun(task->address_space, at, fr + i, n - i, pflags, old);
        if (!did) {
            old[0] = fixed ? user_leaf(task->address_space, at) : 0;
            if (!KernelVMM::MapPageInAddressSpace(task->address_space, at, fr[i], pflags)) {
                for (; i < n; i++) PMM::FreeFrame(fr[i]);
                return false;
            }
            did = 1;
        }
        for (uint32_t j = 0; j < did; j++) {
            // the very page was there already, from the loader's map of the whole file: its reference
            // stays, the new one goes. the rights may be less now.
            if (old[j] == fr[i + j]) { PMM::FreeFrame(fr[i + j]); gone.mm.owe(); }
            else gone.add(old[j]);
        }
        i += did;
    }
    return true;
}
static int64_t map_file_shared(Process* task, int fm, uintptr_t addr, uint64_t msize,
                               uint64_t offset, uint64_t pflags, bool fixed, MmLock& mm) {
    Displaced gone{mm};
    if (offset & (PAGE_SIZE - 1)) return -22;
    uint64_t hole_base = 0;
    uint64_t vbase = fixed ? (addr & ~(uint64_t)(PAGE_SIZE - 1))
                           : choose_mmap_base(task, addr, msize, g_mmap_reuse, &hole_base);
    if (!vbase) return -12;
    const bool active = as_live_here(task);
    uint64_t done = 0;
    for (uint64_t o = 0; o < msize; o += PAGE_SIZE) {
        uint64_t va = vbase + o;
        uint64_t old = fixed ? user_leaf(task->address_space, va) : 0;
        uint64_t phys = fmap_page(fm, (offset + o) / PAGE_SIZE);
        if (!phys) break;
        if (!KernelVMM::MapPageInAddressSpace(task->address_space, va, phys, pflags)) {
            PMM::FreeBytes(PMM::PhysToVirt(phys), PAGE_SIZE);
            break;
        }
        gone.add(old);   // after the pte is replaced
        if (active) KernelVMM::InvalidatePage(va);
        done = o + PAGE_SIZE;
    }
    if (done < msize) {
        for (uint64_t o = 0; !fixed && o < done; o += PAGE_SIZE)
            KernelVMM::UnmapPageInAddressSpace(task->address_space, vbase + o, true);
        return -12;
    }
    if (fixed) region_take_over(task, vbase, vbase + msize, pflags);
    else add_region(task, vbase, vbase + msize, pflags, USER_REGION_MMAP);
    if (!fixed && vbase != hole_base) mm_commit(task, vbase + msize);
    return (int64_t)vbase;
}

// fork: an anonymous shared page not touched yet must be the same frame in parent
// and child, so give every one of them a frame before the address space is cloned.
// the caller holds the parent's mm lock. false = out of memory.
bool shared_anon_populate(Process* owner) {
    if (!owner) return true;
    RegionExt* rx = rext_find(owner);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* r = region_at(owner, rx, i);
        if (!r->active || !(r->flags & USER_REGION_DEMAND_ZERO) || !(r->page_flags & PTE_SHARED)) continue;
        for (uint64_t va = r->start; va < r->end; va += PAGE_SIZE) {
            if (user_leaf(owner->address_space, va)) continue;   // a present user leaf only
            void* pg = PMM::AllocBytes(PAGE_SIZE);
            if (!pg) return false;
            memset(pg, 0, PAGE_SIZE);
            if (!KernelVMM::MapPageInAddressSpace(owner->address_space, va, (uint64_t)(uintptr_t)pg, r->page_flags)) {
                PMM::FreeBytes(pg, PAGE_SIZE);
                return false;
            }
        }
    }
    return true;
}

// mremap(MAYMOVE) growth of a shared mapping: the new range takes the same frames,
// a copy would cut it off from the other mappers. 0 = not shared, take the copying
// path; else the new base or -errno. the caller unmaps the old range.
int64_t mremap_shared(uintptr_t old_addr, uint64_t old_sz, uint64_t new_sz) {
    LinuxProcess* proc = mm_current();
    Process* task = proc ? proc->task : nullptr;
    if (!task || !task->is_user() || (old_addr & (PAGE_SIZE - 1)) || !old_sz) return 0;
    const uint64_t osz = align_up_u64(old_sz, PAGE_SIZE), nsz = align_up_u64(new_sz, PAGE_SIZE);
    MmLock guard(task->address_space);
    Process* own = region_owner(task);
    UserMemoryRegion* r = find_region(own, old_addr);
    if (!r || !(r->page_flags & PTE_SHARED)) return 0;
    // the whole old range must be shared memory of this program: past its end lie other pages,
    // the kernel's view of ram among them, and their frames would be handed out
    for (uint64_t va = old_addr; va < old_addr + osz; ) {
        UserMemoryRegion* q = find_region(own, va);
        if (!q || !(q->page_flags & PTE_SHARED)) return -14;
        va = q->end;
    }
    const uint64_t pf = r->page_flags;
    const bool anon = (r->flags & USER_REGION_DEMAND_ZERO) != 0;
    const uint64_t first = user_leaf(task->address_space, old_addr);
    if (anon && !shared_anon_populate(own)) return -12;
    uint64_t fpidx = 0;
    const uint64_t last = user_leaf(task->address_space, old_addr + osz - PAGE_SIZE);
    const int fm = last ? fmap_locate(last, &fpidx) : -1;
    const int e4f = fm < 0 ? e4map_locate(last, &fpidx) : -1;   // an ext4 file: its next pages come from the volume
    uint64_t shm_lo = 0, shm_hi = 0;               // a memfd: its frames are one run
    if (fm < 0 && e4f < 0 && !anon && first) {
        SpinLockGuard g(g_shm_lock);
        for (int i = 0; i < LINUX_SHM_SLOTS; i++) {
            const LinuxShmObj& s = g_linux_shm[i];
            const uint64_t lo = (uint64_t)(uintptr_t)s.base;
            if (s.used && lo && first >= lo && first < lo + s.cap) {
                shm_lo = first; shm_hi = lo + align_up_u64(s.size, PAGE_SIZE); break;
            }
        }
    }
    uint64_t hole_base = 0;
    uint64_t base = choose_mmap_base(task, 0, nsz, g_mmap_reuse, &hole_base);
    if (!base) return -12;
    if (!add_region(task, base, base + nsz, pf, anon ? (USER_REGION_DEMAND_ZERO | USER_REGION_MMAP)
                                                     : USER_REGION_MMAP)) return -12;
    for (uint64_t o = 0; o < nsz; o += PAGE_SIZE) {
        uint64_t phys = 0;
        if (o < osz) {
            phys = user_leaf(task->address_space, old_addr + o);   // never retain the kernel's low view of ram
            if (phys) PMM::RetainFrame(phys);
        } else if (fm >= 0) {
            phys = fmap_page(fm, fpidx + 1 + (o - osz) / PAGE_SIZE);   // the next pages of the file
        } else if (shm_lo && shm_lo + o < shm_hi) {
            phys = shm_lo + o;
            PMM::RetainFrame(phys);
        } else if (e4f >= 0) {
            phys = e4map_page(e4f, fpidx + 1 + (o - osz) / PAGE_SIZE);
            if (phys && (pf & PTE_WRITABLE)) e4map_writable(phys);
        }
        if (!phys) continue;
        if (!KernelVMM::MapPageInAddressSpace(task->address_space, base + o, phys, pf)) {
            PMM::FreeBytes(PMM::PhysToVirt(phys), PAGE_SIZE);
            return -12;
        }
    }
    if (base != hole_base) mm_commit(task, base + nsz);
    return (int64_t)base;
}

}
static bool g_shm_ro_maps = false;   // a read-only memfd was mapped since the start: mprotect looks at the pages

int64_t LinuxSyscall::sys_mmap(uintptr_t addr, uint64_t length, uint32_t prot,
                                uint32_t flags, int fd, uint64_t offset) {
    e4map_drain();  // pages of ext4 files whose last mapping is gone
    fmap_sweep();   // shared file pages whose last mapping is gone
    if (length == 0) return -22;
    if (flags & 0x20) fd = -1;   // MAP_ANONYMOUS: whatever fd came along means nothing. 0 mapped stdin
    bool _isfd = (fd >= 0 && !(flags & 0x20));
    if (g_maptrace) {
        g_mm_calls++; g_mm_bytes += length;
        if (_isfd) { g_mm_fd_calls++; g_mm_fd_bytes += length; }
        else       { g_mm_anon_calls++; g_mm_anon_bytes += length; }
        map_size_note(g_mm_sz, &g_mm_sz_n, length);
    }
    VmOriginGuard _vmo(_isfd ? KernelVMM::VMO_FD : KernelVMM::VMO_ANON);

    LinuxProcess* proc = mm_current();
    Process* task = proc ? proc->task : nullptr;
    // rounding a length near 2^64 up to a page gave 0, and a mapping of nothing was reported
    if (!length) return -22;
    if (length > TASK_SIZE) return -12;
    if (task && !plim::as_allows(proc, length)) return -12;   // RLIMIT_AS
    if (!task || !task->is_user()) {
        // an elided mmap can run before its linux record is published, so this uses the
        // scheduler task. the old fallback handed ring 3 a kernel-heap pointer as a stack.
        Process* cur = Scheduler::GetCurrentProcess();
        if (fd < 0 && cur && cur->is_user()) {
            task = cur;   // anonymous mapping: no linux record needed
        } else {
            // a ring-3 caller must never receive a kernel-heap address. answer
            // ENOMEM like a failed user mapping; only a kernel caller (no ring-3
            // syscall frame) keeps the heap-pointer convention.
            if (current_syscall_frame && (current_syscall_frame->cs & 3) == 3) return -12;
            void* mem = KernelHeap::Alloc(length);
            if (!mem) return -12;
            memset(mem, 0, length);
            // kernel-heap address is 64-bit under mcmodel=large - return it
            // through the widened result so it is not truncated
            return (int64_t)(uintptr_t)mem;
        }
    }

    // serialize the reserve-and-map so concurrent same-cr3 threads under -smp
    // can't double-hand one virtual range (the SharedStringMap frozen-memfd crash). the
    // guard auto-releases on every return below. no cli/sti (maps can touch the buddy
    // allocator) - process-context leaf lock, so the same-core-preempt case resolves via
    // the timer re-scheduling the holder; no path re-enters sys_mmap under it.
    if (DriDev::Enabled()) DriDev::StaleCheck(proc, fd);   // same for a parked drm mmap
    if (fd >= 0 && fd < LINUX_MAX_FDS && proc->fds[fd].open && proc->fds[fd].type == LFD_KCAST) {
        if (elided_here()) return -9;
        return KCast::Mmap(proc, &proc->fds[fd], addr, length, prot, flags, offset);
    }
    if (fd >= 0 && fd < LINUX_MAX_FDS && proc->fds[fd].open && proc->fds[fd].type == LFD_V4L) {
        if (elided_here()) return -9;
        return VideoDev::Mmap(proc, &proc->fds[fd], length, prot, flags, offset);
    }
    // a drm fd's mmap parks for the container's answer, so it runs before the spin guard
    if (fd >= 0 && fd < LINUX_MAX_FDS && proc->fds[fd].open &&
        (proc->fds[fd].type == LFD_DRM || proc->fds[fd].type == LFD_DMABUF)) {
        // elided only for a memfd or a kvfs file: the fd was reopened as a drm node since
        // the gate looked. the drm map is not written for a kls-free caller.
        if (elided_here()) return -9;
        return DriDev::Mmap(proc, &proc->fds[fd], addr, length, prot, flags, offset);
    }

    // a lazy file's bytes are read here, kls released, before anything about
    // the mapping is decided (see mmap_prefetch).
    MmapPrefetch pf;
    if (fd >= 0 && !mmap_prefetch(proc, task, addr, length, flags, fd, offset, &pf)) return -4;
    if (fd >= 0 && !mmap_prefetch_off(proc, task, addr, length, flags, fd, offset, &pf)) return -4;

    MmLock _mmap_guard(task->address_space);

    // measurement only: counts the firefox mmap(PROT_EXEC) calls. it changes nothing.
    bool ff_meas = ff_is_firefox(task);
    if (ff_meas && (prot & LINUX_PROT_EXEC)) g_ff_mmap_exec_calls++;

    if (fd >= 0) {
        // (a) memfd / shared-memory objects: map the object's physical pages
        // straight into the caller so writes are shared (wl_shm pixel pools,
        // posix shm).
        LinuxShmObj* shm = shm_for_fd(proc, fd);
        if (shm) {
            // the other cpus are told after g_shm_lock is free again
            struct LateFlush { MmLock& g; bool on; ~LateFlush() { if (on) g.flush(); } } late{_mmap_guard, false};
            // no round can run under g_shm_lock: what a large fixed map replaces goes first
            const uint64_t big = align_up_u64(length, PAGE_SIZE);
            if ((flags & 0x10) && big > (32ull << 20) && big >= length && !(addr & (PAGE_SIZE - 1)) && addr <= TASK_SIZE - big &&
                unmap_user_range(task, addr, addr + big)) _mmap_guard.owe();
            // this holds the memfd table lock across the borrow, so a last close cannot free
            // the backing between frames. the fd must still name the slot under the lock.
            SpinLockGuard _shm_g(g_shm_lock);
            if (!shm_fd_names(proc, fd, (int)(shm - g_linux_shm))) return -9;   // closed/retyped since the lookup
            if ((flags & 0x01) && (prot & LINUX_PROT_WRITE) && (proc->fds[fd].flags & L_FD_MEM_RO)) return -13;   // eacces, before anything is unmapped or mapped
            if (shm->used && shm->base) {
            uint64_t msize = align_up_u64(length, PAGE_SIZE);
            // the backing of a memfd is rounded up to whole pages, so compare a full-size map
            // against the rounded size, not the exact length; an unaligned offset is invalid.
            uint64_t backing = align_up_u64(shm->size, PAGE_SIZE);
            if ((offset & (PAGE_SIZE - 1)) || msize < length || offset + msize < offset) return -22;
            // a mapping may reach past the end of the file, only touching that part fails.
            // user mode linux asks for one page more than its file has and got EINVAL.
            const uint64_t have = offset >= backing ? 0 : (msize < backing - offset ? msize : backing - offset);
            uint64_t hole_base = 0;
            // MAP_FIXED: exactly there, over whatever was mapped. it was taken for a hint,
            // and the map landed somewhere else.
            const bool at = (flags & 0x10) != 0;
            if (at && ((addr & (PAGE_SIZE - 1)) || addr > TASK_SIZE - msize)) return -22;
            uint64_t vbase = at ? (uint64_t)addr : choose_mmap_base(task, addr, msize, g_mmap_reuse, &hole_base);
            if (!vbase) return -12;
            uint64_t pflags = page_flags_from_prot(prot);
            // MAP_SHARED (0x01): mark the ptes so fork keeps them shared.
            if (flags & 0x01) pflags |= PTE_SHARED;
            // read-only for this holder: neither now nor by a later mprotect
            if ((flags & 0x01) && (proc->fds[fd].flags & L_FD_MEM_RO)) {
                pflags |= PTE_SHARED_RO;
                __atomic_store_n(&g_shm_ro_maps, true, __ATOMIC_RELEASE);
            }
            // MAP_PRIVATE: the first write takes a copy. it wrote into the object, so a private map
            // changed what every other holder saw, also through a read-only descriptor
            const uint64_t leaf = ((flags & 0x01) || !(pflags & PTE_WRITABLE)) ? pflags : ((pflags & ~(uint64_t)PTE_WRITABLE) | PTE_COW);
            uint64_t phys0 = (uint64_t)(uintptr_t)shm->base + offset;
            // is firefox mapping a memfd executable, and is this a second (dual-map) view of one
            // memfd? this tells a dual-map apart from a mprotect-flip jit.
            if (ff_meas) {
                bool xbit = (prot & LINUX_PROT_EXEC) != 0;
                if (xbit) g_ff_memfd_exec_maps++;
                ff_note_memfd_map((uint64_t)(uintptr_t)shm->base, xbit);
            }
            if (at && have < msize && unmap_user_range(task, vbase + have, vbase + msize)) _mmap_guard.owe();
            for (uint64_t o = 0; o < have; o += PAGE_SIZE) {
                const uint64_t old = at ? user_leaf(task->address_space, vbase + o) : 0;
                if (!KernelVMM::MapPageInAddressSpace(task->address_space,
                                                      vbase + o, phys0 + o, leaf)) {
                    return -12;
                }
                // the mapping borrows the shared memory object's frames, so it counts a reference.
                // without that, unmapping or remapping could free the backing still in use. this is
                // needed even on one cpu.
                PMM::RetainFrame(phys0 + o);
                if (old) { user_frame_quarantine(old); _mmap_guard.owe(); }   // after the pte is replaced
            }
            // tracked so munmap works; not demand-zero (pages already mapped).
            if (at) region_take_over(task, vbase, vbase + msize, pflags);
            else add_region(task, vbase, vbase + msize, pflags, USER_REGION_MMAP);
            if (as_live_here(task)) {
                for (uint64_t o = 0; o < msize; o += PAGE_SIZE)
                    KernelVMM::InvalidatePage(vbase + o);
            }
            if (at) late.on = true;
            else if (vbase != hole_base) mm_commit(task, vbase + msize);
            if (ff_is_firefox(task)) remap_note(4, task->address_space, vbase, msize);
            return (int64_t)vbase;
            }
        }
        // the gate elided kls for a memfd or a resident kvfs file. an unsized memfd answers -38, as
        // it does under kls. anything else goes on to (b), which takes its own pin on the kvfs handle
        // and answers -9 when the fd has stopped being one.
        const bool map_el = elided_here();
        if (map_el && shm) return -38;

        // a regular file is copied into fresh private pages and mapped. this is how the
        // dynamic linker loads shared objects, and a fixed overlay frees the page it replaces.
        constexpr uint32_t MAP_FIXED_FLAG = 0x10;
        // one load of the table pointer: a group release can swap proc->fds to the dead
        // table, and the lock must be the header of the table lfd points into.
        LinuxFd* const ftab = proc->fds;
        LinuxFd* lfd = (fd < LINUX_MAX_FDS) ? &ftab[fd] : nullptr;
        // kls-free (kurono.kls.kvfsmap): snapshot the fd and pin its kvfs handle under
        // the fd lock, the way dup takes its alias; every read below goes through the
        // pinned handle under g_vfs_lock, and the node pointer is an identity only.
        struct KvfsMapPin {
            int kfd = -1;
            ~KvfsMapPin() { if (kfd >= 0) kvfs_release(kfd); }
        } kpin;
        PathBuf el_path;
        if (!el_path.ok()) return -12;
        el_path[0] = 0;
        if (map_el) {
            {
                SpinLockGuard fg(fdt_hdr(ftab)->lock);
                if (lfd && lfd->open && lfd->type == LFD_KVFS && lfd->backend_fd >= 0) {
                    kpin.kfd = lfd->backend_fd;
                    kvfs_pin(kpin.kfd);
                    path_copy(el_path, el_path.cap, fd_path(lfd));
                }
            }
            if (kpin.kfd < 0) return -9;   // closed or retyped since the gate
        }
        if (map_el || (lfd && lfd->open && lfd->type == LFD_KVFS)) {
            const char* mpath = map_el ? el_path.p : fd_path(lfd);
            // under kls: the node by path, read in place. off kls: identity, size and
            // lazy state from the pinned handle; content is never touched directly.
            KVFSNode* node = nullptr;
            const void* node_id = nullptr;
            uint32_t fsize = 0;
            bool el_lazy = false;
            bool resolved;
            uint64_t fver = 0;
            // el_lazy: a dup2 since the gate can have put a lazy kvfs file on this fd. it maps
            // correctly off kls, only with its disk reads under g_vfs_lock and no prefetch;
            // kls cannot be retaken here (the mm stripe is held, rank 3 under kls).
            if (map_el) resolved = KVFS::HandleInfo(kpin.kfd, &node_id, &fsize, &el_lazy, &fver);
            else { node = KVFS::Resolve(fd_path(lfd)); resolved = node && !node->is_dir(); node_id = node; }
            if (!resolved) {
                if (proc->pid >= 100 && proc->pid < 140) {
                    SerialLogger::Log("[nssmm] pid="); SerialLogger::LogDec((int)proc->pid);
                    SerialLogger::Log(" fd="); SerialLogger::LogDec(fd);
                    SerialLogger::Log(" resolve-fail ");
                    SerialLogger::Log(mpath); SerialLogger::Log("\r\n");
                }
                return -13;          // eacces
            }
            const uint8_t* content = map_el ? nullptr : node->content;
            if (!map_el) fsize = node->size;
            if (g_lktrace && probe_has(mpath, "opencode")) {
                SerialLogger::Log("[lkmap] pid="); SerialLogger::LogDec((int)proc->pid);
                SerialLogger::Log(" flags="); SerialLogger::LogHex(flags);
                SerialLogger::Log(" prot="); SerialLogger::LogHex(prot);
                SerialLogger::Log(" off="); SerialLogger::LogHex((uint32_t)offset);
                SerialLogger::Log(" len="); SerialLogger::LogHex((uint32_t)length);
                SerialLogger::Log(" fsize="); SerialLogger::LogDec((int)fsize);
                SerialLogger::Log(" "); SerialLogger::Log(mpath);
                SerialLogger::Log("\r\n");
            }
            // MAP_SHARED: a writable descriptor (or a file somebody already maps that
            // way) gets the file's shared pages. a read-only map of a file nobody
            // writes through keeps the private copy below.
            {
                const int kfd = map_el ? kpin.kfd : lfd->backend_fd;
                if (!(flags & 0x01)) {
                    if (g_fmap_live) fmap_flush(node_id, 0, 0);   // the copy sees mapped writes
                } else if (kfd >= 0 && !KVFS::FdIsDevice(kfd)) {
                    const bool rdwr = (lfd->flags & 3) == L_O_RDWR;
                    if ((prot & LINUX_PROT_WRITE) && !rdwr) return -13;   // EACCES, as linux
                    const int fm = fmap_attach(kfd, rdwr);
                    if (fm == -12) return -12;
                    if (fm >= 0) {
                        const bool fixed_map = (flags & MAP_FIXED_FLAG) != 0;
                        const int64_t got = map_file_shared(task, fm, addr, align_up_u64(length, PAGE_SIZE),
                                                            offset, page_flags_from_prot(prot) | PTE_SHARED |
                                                            (rdwr ? 0 : PTE_SHARED_RO), fixed_map, _mmap_guard);
                        fmap_detach(fm);
                        if (fixed_map) _mmap_guard.flush();   // also when it failed half way
                        return got;
                    }
                }
            }
            // lazy kvfs: read the file a chunk at a time straight from KFS as
            // pages are mapped, instead of materializing the whole file. the
            // chunk is 256 kb so a 128 mb libxul costs ~500 nvme reads, not
            // 32768 per-page ones.
            const uint32_t RD_CHUNK = 256 * 1024;
            bool lazy_node = map_el ? el_lazy : (node->lazy_kfs && !node->content);
            uint8_t* rdbuf = nullptr;
            uint64_t rd_off = ~0ull;
            uint32_t rd_len = 0;
            uint64_t msize = align_up_u64(length, PAGE_SIZE);
            bool fixed = (flags & MAP_FIXED_FLAG) != 0;
            uint64_t hole_base = 0;
            uint64_t vbase = fixed ? (addr & ~(uint64_t)(PAGE_SIZE - 1))
                                   : choose_mmap_base(task, addr, msize, g_mmap_reuse, &hole_base);
            if (!vbase) return -12;
            const bool kept = lazy_node && map_el && node_id == pf.node && fsize == pf.fsize && pc_is(pf.pc, fver);
            if (lazy_node && !kept) {
                rdbuf = (uint8_t*)PMM::AllocBytes(RD_CHUNK);
                if (!rdbuf) return -12;
            }
            // [libmap] logs each .so base map (offset 0, the name and the base) so a stalled or faulting
            // rip can be symbolized against the library. it is gated off, because it prints about 110 lines
            // by t=18 s, which is about 1 s of uart busy wait in the startup window. turn it on only for a
            // symbolization hunt.
            if (false && offset == 0 && msize > 0x10000) {
                SerialLogger::Log("[libmap] "); SerialLogger::Log(mpath);
                SerialLogger::Log(" @"); SerialLogger::LogHex((uint32_t)(vbase >> 32));
                SerialLogger::Log(":"); SerialLogger::LogHex((uint32_t)(vbase & 0xFFFFFFFFu));
                SerialLogger::Log(" len="); SerialLogger::LogHex((uint32_t)length);
                SerialLogger::Log(" off="); SerialLogger::LogHex((uint32_t)offset);
                SerialLogger::Log("\r\n");
            }
            uint64_t pflags = page_flags_from_prot(prot);
            bool active = as_live_here(task);
            // the loader maps a whole image once and then maps each part over it, copying a
            // large image twice. if a fixed overlay lands on the same file bytes, keep the frame
            // and just rewrite its permissions.
            UserMemoryRegion* freg = fixed ? find_region(task, vbase) : nullptr;
            // when a fixed file overlay lands in an earlier anonymous reservation, mark that
            // reservation file-backed so the memory compressor does not treat library pages as
            // idle memory.
            if (fixed && freg && freg->file_node == nullptr) {
                freg->file_node = node_id;
            }
            bool same_backing = map_keeps_old() && freg && freg->file_node == node_id &&
                                freg->file_off_base != ~0ull;
            Displaced gone{_mmap_guard};
            // the kept frames themselves, or copies of them where the program may write, a page
            // table at a time
            uint64_t kept_end = 0;
            while (kept && kept_end < msize && offset + kept_end < fsize) {
                uint64_t fr[128];
                uint32_t n = 0;
                bool ok = true;
                for (uint64_t o = kept_end; n < 128 && o < msize && offset + o < fsize; o += PAGE_SIZE) {
                    uint64_t f = pc_frame(pf.pc, (offset + o) / PAGE_SIZE);
                    // or so many mappings of one page that its count is about to run over
                    if (f && ((pflags & PTE_WRITABLE) || PMM::GetFrameRefCount(f) >= 0xFF00u)) {
                        const uint64_t own = PMM::TakeFrame((void*)__builtin_return_address(0));
                        if (own) memcpy(PMM::PhysToVirt(own), PMM::PhysToVirt(f), PAGE_SIZE);
                        f = own;
                    } else if (f) PMM::RetainFrame(f);
                    if (!f) { ok = false; break; }
                    fr[n++] = f;
                }
                if (!map_frames(task, vbase + kept_end, fr, n, pflags, fixed, gone) || !ok) return -12;
                kept_end += (uint64_t)n * PAGE_SIZE;
            }
            // the frames read before the lock go in a page table at a time as well
            while (map_el && !fixed && kept_end < msize) {
                uint64_t fr[128];
                uint32_t n = 0;
                while (n < 128 && kept_end + n * PAGE_SIZE < msize) {
                    void* f = pf.take_id(node_id, 0, fsize, offset + kept_end + n * PAGE_SIZE);
                    if (!f) break;
                    fr[n++] = PMM::VirtToPhys(f);
                }
                if (!n) break;
                if (!map_frames(task, vbase + kept_end, fr, n, pflags, false, gone)) {
                    if (rdbuf) PMM::FreeBytes(rdbuf, RD_CHUNK);
                    return -12;
                }
                kept_end += (uint64_t)n * PAGE_SIZE;
            }
            for (uint64_t o = kept_end; o < msize; o += PAGE_SIZE) {
                uint64_t va = vbase + o;
                uint64_t old = 0;
                if (fixed) {
                    old = user_leaf(task->address_space, va);
                    // same file, same offset already resident -> reuse the frame
                    if (old && same_backing &&
                        (freg->file_off_base + (va - freg->start)) == (offset + o)) {
                        KernelVMM::ProtectPageInAddressSpace(task->address_space, va, pflags, true);
                        if (active) KernelVMM::InvalidatePage(va);
                        continue;
                    }
                }
                uint64_t fpos = offset + o;
                // a frame mmap_prefetch already filled outside the kls
                void* pre = !lazy_node && !map_el ? nullptr : map_el ? pf.take_id(node_id, 0, fsize, fpos) : pf.take(node, fsize, fpos);
                void* pg = pre ? pre : PMM::AllocBytes(PAGE_SIZE);
                if (!pg) return -12;
                uint32_t copy = 0;
                if (pre) {
                    copy = PAGE_SIZE;   // filled + zero-tailed by the prefetch
                    if (g_mmap_pf_verify && rdbuf && !map_el) {
                        // test only: the old inline read of the same page must match.
                        int got = KVFS::ReadAt(node, (uint32_t)fpos, PAGE_SIZE, rdbuf);
                        bool same = got >= 0;
                        for (int k = 0; same && k < PAGE_SIZE; k++)
                            same = ((uint8_t*)pre)[k] == (k < got ? rdbuf[k] : 0);
                        g_mmap_pf_vchecked++;
                        if (!same && g_mmap_pf_vbad++ < 8) {
                            SerialLogger::Log("[mmappf] MISMATCH "); SerialLogger::Log(mpath);
                            SerialLogger::Log(" fpos="); SerialLogger::LogHex64(fpos); SerialLogger::Log("\r\n");
                        }
                        rd_off = ~0ull; rd_len = 0;   // rdbuf was reused
                    }
                } else if (lazy_node) {
                    if (fpos < fsize) {
                        if (!(fpos >= rd_off && fpos < rd_off + rd_len)) {
                            uint64_t want = (uint64_t)fsize - fpos;
                            if (want > RD_CHUNK) want = RD_CHUNK;
                            int got = map_el ? KVFS::ReadHandleAt(kpin.kfd, (uint32_t)fpos, (uint32_t)want, rdbuf, node_id)
                                             : KVFS::ReadAt(node, (uint32_t)fpos, (uint32_t)want, rdbuf);
                            if (got < 0) {
                                PMM::FreeBytes(rdbuf, RD_CHUNK);
                                PMM::FreeBytes(pg, PAGE_SIZE);
                                return -12;
                            }
                            rd_off = fpos;
                            rd_len = (uint32_t)got;
                        }
                        uint64_t within = fpos - rd_off;
                        if (within < rd_len) {
                            uint64_t avail = (uint64_t)rd_len - within;
                            copy = (uint32_t)(avail < PAGE_SIZE ? avail : PAGE_SIZE);
                            memcpy(pg, rdbuf + within, copy);
                        }
                    }
                } else if (map_el && fpos < fsize) {
                    // off kls: one page through the pinned handle under g_vfs_lock; a
                    // file truncated meanwhile reads short and gets a zero tail.
                    int got = KVFS::ReadHandleAt(kpin.kfd, (uint32_t)fpos, PAGE_SIZE, pg, node_id);
                    if (got < 0) {
                        PMM::FreeBytes(pg, PAGE_SIZE);
                        if (rdbuf) PMM::FreeBytes(rdbuf, RD_CHUNK);
                        return -12;
                    }
                    copy = (uint32_t)got;
                } else if (content && fpos < fsize) {
                    uint64_t avail = (uint64_t)fsize - fpos;
                    copy = (uint32_t)(avail < PAGE_SIZE ? avail : PAGE_SIZE);
                    memcpy(pg, content + fpos, copy);
                }
                if (copy < PAGE_SIZE) memset((uint8_t*)pg + copy, 0, PAGE_SIZE - copy);
                if (!KernelVMM::MapPageInAddressSpace(task->address_space, va,
                                                      (uint64_t)(uintptr_t)pg, pflags)) {
                    PMM::FreeBytes(pg, PAGE_SIZE);
                    if (rdbuf) PMM::FreeBytes(rdbuf, RD_CHUNK);
                    return -12;
                }
                // quarantine the displaced frame only after its pte is actually replaced: stamping
                // before the replace lets a flush that started in the gap count as done.
                gone.add(old);
                if (active) KernelVMM::InvalidatePage(va);
            }
            // a fixed overlay sits inside an already-tracked reservation; only
            // record + bump the arena for a fresh (non-fixed) mapping.
            if (!fixed) {
                UserMemoryRegion* nr =
                    add_region(task, vbase, vbase + msize, pflags, USER_REGION_MMAP);
                // remembers which file and offset back this reservation, so a later MAP_FIXED overlay of the same
                // bytes can skip the copy.
                if (nr) { nr->file_node = node_id; nr->file_off_base = offset; }
                // silent census module map: the whole-image map of every .so
                // small kvfs-backed images (libwayland-egl, libffi, libdecor) are
                // .so files too; record them under kurono.sctrace so firefox's
                // fault dumps keep their normal module set.
                if (offset == 0 && (msize > 0x10000 ||
                    (g_sctrace && msize > 0x1000)))
                    NoteModule(task->address_space, vbase, msize, mpath);
                if (vbase != hole_base) mm_commit(task, vbase + msize);
            } else {
                // smp: the overlay REPLACED live translations - flush the other
                // cores so a sibling can't keep writing the displaced frames.
                // after the mm section: flush() releases it for the shootdown.
                _mmap_guard.flush();
            }
            if (ff_is_firefox(task)) remap_note(fixed ? 5 : 4, task->address_space, vbase, msize);
            if (rdbuf) PMM::FreeBytes(rdbuf, RD_CHUNK);
            return (int64_t)vbase;
        }

        // regular file on an ext4 volume. MAP_PRIVATE (RO/PROT_EXEC, the
        // ld.so library maps for a .so on the data volume - libxul) is an eager
        // private copy read through Ext4::PReadFd, mirroring the kvfs read-in above.
        // MAP_SHARED (the SQLite -shm / mmap'd DB shape) maps the file's shared page
        // set, one frame per page shared by every mapping and every process, so
        // writes are visible across them. The ext4 fd mmap is not KLS-elided
        // (ls_mm_kls_elide), so kls is held here.
        // an LFD_EXT4 fd is on some mounted ext4 volume (a MountTable volume or the
        // legacy static one); do not gate on Ext4::IsMounted(), which is legacy-only.
        if (lfd && lfd->open && lfd->type == LFD_EXT4) {
            constexpr uint32_t MAP_SHARED_FLAG = 0x01;
            constexpr uint32_t PROT_WRITE_FLAG = 0x2;
            const int e4fd = lfd->backend_fd;
            if (e4fd < 0) return -9;
            Ext4Vol* const fvol = Ext4Vol::FdVol(e4fd);
            if (!fvol || !fvol->IsMounted()) return -9;                    // volume gone
            const uint32_t e4gen = lfd->bgen;
            const uint32_t acc = lfd->flags & 3;
            if (acc == L_O_WRONLY || ((flags & MAP_SHARED_FLAG) && (prot & PROT_WRITE_FLAG) && acc != L_O_RDWR))
                return -13;   // EACCES, as linux
            Ext4Inode ein;
            if (Ext4::StatByFd(e4fd, &ein) != 0) return -9;   // EBADF
            if ((ein.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG) return -19;  // ENODEV: not a regular file
            const uint64_t fsize = (uint64_t)ein.i_size_lo | ((uint64_t)ein.i_size_high << 32);
            const uint64_t msize = align_up_u64(length, PAGE_SIZE);
            const bool fixed = (flags & MAP_FIXED_FLAG) != 0;
            const bool wants_shared = (flags & MAP_SHARED_FLAG) != 0;
            const bool active = as_live_here(task);
            uint64_t hole_base = 0;
            uint64_t vbase = fixed ? (addr & ~(uint64_t)(PAGE_SIZE - 1))
                                   : choose_mmap_base(task, addr, msize, g_mmap_reuse, &hole_base);
            if (!vbase) return -12;

            // MAP_SHARED: map the file's shared page set, one frame per page shared by
            // every mapping/process of this file (SQLite -shm). MAP_PRIVATE falls
            // through to the eager private copy below.
            if (wants_shared) {
                const int fidx = e4map_file_get(e4fd, e4gen);
                if (fidx < 0) return fidx;
                struct Put { int f; ~Put() { e4map_file_put(f); } } put{ fidx };
                bool wr = (prot & PROT_WRITE_FLAG) != 0;
                // a descriptor that may not write: mprotect must not add it later
                uint64_t pflags = page_flags_from_prot(prot) | PTE_SHARED | (acc == L_O_RDWR ? 0 : PTE_SHARED_RO);
                uint64_t done = 0;
                Displaced gone{_mmap_guard};
                for (uint64_t o = 0; o < msize; o += PAGE_SIZE) {
                    uint64_t va = vbase + o;
                    uint64_t old = fixed ? user_leaf(task->address_space, va) : 0;
                    uint64_t phys = e4map_page(fidx, (offset + o) / PAGE_SIZE);
                    if (!phys) break;
                    if (!KernelVMM::MapPageInAddressSpace(task->address_space, va, phys, pflags)) {
                        PMM::FreeFrame(phys);
                        break;
                    }
                    // the old pte is parked before it is replaced. a round that runs in between can then prove the old
                    // frame free.
                    if (old) e4map_unmapping(old);
                    gone.add(old);
                    if (wr) e4map_writable(phys);
                    if (active) KernelVMM::InvalidatePage(va);
                    done = o + PAGE_SIZE;
                }
                if (done < msize) {   // roll back what mapped, then fail ENOMEM
                    for (uint64_t o = 0; o < done; o += PAGE_SIZE) {
                        uint64_t va = vbase + o;
                        uint64_t p = user_leaf(task->address_space, va);
                        if (!p) continue;
                        e4map_unmapping(p);
                        KernelVMM::UnmapPageInAddressSpace(task->address_space, va, false);
                        Cgroup::UnchargeUserPages(task->address_space, PAGE_SIZE);
                        user_frame_quarantine(p);
                        _mmap_guard.owe();
                    }
                    return -12;
                }
                if (!fixed) {
                    UserMemoryRegion* nr = add_region(task, vbase, vbase + msize, pflags, USER_REGION_MMAP);
                    if (nr) { nr->file_node = (const void*)(uintptr_t)(unsigned)(fidx + 1); nr->file_off_base = offset; }
                    if (offset == 0 && (msize > 0x10000 || (g_sctrace && msize > 0x1000)))
                        NoteModule(task->address_space, vbase, msize, fd_path(lfd));
                    if (vbase != hole_base) mm_commit(task, vbase + msize);
                } else {
                    // or the entry of what was there says writable, and the fault handler goes by it
                    region_take_over(task, vbase, vbase + msize, pflags);
                    _mmap_guard.flush();
                }
                if (ff_is_firefox(task)) remap_note(fixed ? 5 : 4, task->address_space, vbase, msize);
                return (int64_t)vbase;
            }

            // MAP_PRIVATE: an eager private copy (never written back).
            const void* fid = (const void*)(uintptr_t)(unsigned)(e4fd + 1);   // per-fd identity for MAP_FIXED reuse
            const uint32_t RD_CHUNK = 256 * 1024;
            uint8_t* rdbuf = (uint8_t*)PMM::AllocBytes(RD_CHUNK);
            if (!rdbuf) return -12;
            uint64_t rd_off = ~0ull;
            uint32_t rd_len = 0;
            uint64_t pflags = page_flags_from_prot(prot);
            UserMemoryRegion* freg = fixed ? find_region(task, vbase) : nullptr;
            if (fixed && freg && freg->file_node == nullptr) freg->file_node = fid;
            bool same_backing = map_keeps_old() && freg && freg->file_node == fid && freg->file_off_base != ~0ull;
            Displaced gone{_mmap_guard};
            for (uint64_t o = 0; o < msize; o += PAGE_SIZE) {
                uint64_t va = vbase + o;
                uint64_t old = 0;
                if (fixed) {
                    old = user_leaf(task->address_space, va);
                    // same fd, same file offset already resident -> keep the frame (musl
                    // maps the whole image, then re-maps each PT_LOAD at the same bytes)
                    if (old && same_backing &&
                        (freg->file_off_base + (va - freg->start)) == (offset + o)) {
                        KernelVMM::ProtectPageInAddressSpace(task->address_space, va, pflags, true);
                        if (active) KernelVMM::InvalidatePage(va);
                        continue;
                    }
                }
                uint64_t fpos = offset + o;
                void* pre = pf.take_id(fid, e4gen, fsize, fpos);   // read before the locks
                void* pg = pre ? pre : PMM::AllocBytes(PAGE_SIZE);
                if (!pg) { PMM::FreeBytes(rdbuf, RD_CHUNK); return -12; }
                uint32_t copy = pre ? PAGE_SIZE : 0;
                if (!pre && fpos < fsize) {
                    if (!(fpos >= rd_off && fpos < rd_off + rd_len)) {
                        uint64_t want = fsize - fpos;
                        if (want > RD_CHUNK) want = RD_CHUNK;
                        int got = Ext4::PReadFd(e4fd, fpos, rdbuf, (uint32_t)want, e4gen);
                        if (got < 0) {
                            PMM::FreeBytes(pg, PAGE_SIZE);
                            PMM::FreeBytes(rdbuf, RD_CHUNK);
                            return -12;
                        }
                        rd_off = fpos;
                        rd_len = (uint32_t)got;
                    }
                    uint64_t within = fpos - rd_off;
                    if (within < rd_len) {
                        uint64_t avail = (uint64_t)rd_len - within;
                        copy = (uint32_t)(avail < PAGE_SIZE ? avail : PAGE_SIZE);
                        memcpy(pg, rdbuf + within, copy);
                    }
                }
                if (copy < PAGE_SIZE) memset((uint8_t*)pg + copy, 0, PAGE_SIZE - copy);
                if (!KernelVMM::MapPageInAddressSpace(task->address_space, va,
                                                      (uint64_t)(uintptr_t)pg, pflags)) {
                    PMM::FreeBytes(pg, PAGE_SIZE);
                    PMM::FreeBytes(rdbuf, RD_CHUNK);
                    return -12;
                }
                gone.add(old);
                if (active) KernelVMM::InvalidatePage(va);
            }
            if (!fixed) {
                UserMemoryRegion* nr = add_region(task, vbase, vbase + msize, pflags, USER_REGION_MMAP);
                if (nr) { nr->file_node = fid; nr->file_off_base = offset; }
                if (offset == 0 && (msize > 0x10000 || (g_sctrace && msize > 0x1000)))
                    NoteModule(task->address_space, vbase, msize, fd_path(lfd));
                if (vbase != hole_base) mm_commit(task, vbase + msize);
            } else {
                _mmap_guard.flush();
            }
            if (ff_is_firefox(task)) remap_note(fixed ? 5 : 4, task->address_space, vbase, msize);
            PMM::FreeBytes(rdbuf, RD_CHUNK);
            return (int64_t)vbase;
        }

        if (proc->pid >= 100 && proc->pid < 140) {
            SerialLogger::Log("[nssmm] pid="); SerialLogger::LogDec((int)proc->pid);
            SerialLogger::Log(" fd="); SerialLogger::LogDec(fd);
            SerialLogger::Log(" type="); SerialLogger::LogDec(lfd ? (int)lfd->type : -1);
            SerialLogger::Log(" unmappable ");
            SerialLogger::Log((lfd && lfd->open) ? fd_path(lfd) : "?");
            SerialLogger::Log("\r\n");
        }
        return -38;   // other fd types are not mmappable
    }

    uint64_t size = align_up_u64(length, PAGE_SIZE);
    uint64_t page_flags = page_flags_from_prot(prot);
    // MAP_SHARED anonymous: the pte mark keeps fork from turning it copy-on-write,
    // and the region carries it to pages faulted later.
    if (flags & 0x01) page_flags |= PTE_SHARED;

    // an anonymous fixed mapping must land at the exact address and replace what is
    // there. do not split the covering region, or region tracking and page tables drift apart.
    {
        constexpr uint32_t MAP_FIXED_FLAG = 0x10;
        if (flags & MAP_FIXED_FLAG) {
            uint64_t fbase = align_down_u64(addr, PAGE_SIZE);
            if (!fbase) return -22;                 // can't fix at NULL
            // a broker mapping is the kernel's, not a reservation the container
            // may overlay.
            if (broker_map_overlap(task->address_space, fbase, size))
                return -13;                         // eacces
            bool active = as_live_here(task);
            Displaced gone{_mmap_guard};
            // a PROT_NONE map over something takes the pages away, no zero pages
            // go in: present pages could be read.
            const bool none = (page_flags & PTE_NOACCESS) != 0;
            if (none && unmap_user_range(task, fbase, fbase + size)) _mmap_guard.owe();
            for (uint64_t o = 0; o < size && !none; o += PAGE_SIZE) {
                uint64_t va = fbase + o;
                uint64_t old = user_leaf(task->address_space, va);
                void* pg = PMM::AllocBytes(PAGE_SIZE);
                if (!pg) return -12;
                memset(pg, 0, PAGE_SIZE);
                if (!KernelVMM::MapPageInAddressSpace(task->address_space, va,
                                                      (uint64_t)(uintptr_t)pg, page_flags)) {
                    PMM::FreeBytes(pg, PAGE_SIZE);
                    return -12;
                }
                // quarantine only after the pte is replaced. a stamp taken before the replace would let a flush that
                // runs in the gap count as covering it.
                gone.add(old);
                if (active) KernelVMM::InvalidatePage(va);
            }
            // track the fixed range only when no region covers it; otherwise leave the covering
            // region alone. the region must take the new permissions or pages brought back by
            // madvise would fault.
            if (g_mm_fixedsplit) region_fixed_anon(task, fbase, fbase + size, page_flags);
            else if (!region_overlaps(task, fbase, fbase + size))
                add_region(task, fbase, fbase + size, page_flags, USER_REGION_MMAP);
            // a fixed map inside the brk window must not drag the arena there: musl's malloc puts a
            // MAP_FIXED guard page at the initial break, and a bump would place later libraries
            // inside the 256 mb heap window where brk grows.
            bool in_brk_win = proc && fbase < proc->brk_max && fbase + size > proc->brk_base;
            if (!in_brk_win && !mm_stands_alone(task, fbase) && mm_arena(task)->next_mmap_base < fbase + size) mm_commit(task, fbase + size);
            // smp: the fixed overlay replaced live translations - flush the other
            // cores so a sibling can't keep using the displaced frames.
            _mmap_guard.flush();
            if (ff_is_firefox(task)) remap_note(5, task->address_space, fbase, size);
            return (int64_t)fbase;
        }
    }

    uint64_t hole_base = 0;
    uint64_t base = choose_mmap_base(task, addr, size, g_mmap_reuse, &hole_base);
    // traces giant anonymous reservations, such as the 4 to 8 GB PROT_NONE linear memory maps of rlbox
    // or wasm2c. it prints the result base and the prot.
    if (length >= (1ULL << 30)) {
        SerialLogger::Log("[bigmap] len="); SerialLogger::LogHex((uint32_t)(length >> 32));
        SerialLogger::Log(":"); SerialLogger::LogHex((uint32_t)length);
        SerialLogger::Log(" prot="); SerialLogger::LogDec((int)prot);
        SerialLogger::Log(" base="); SerialLogger::LogHex((uint32_t)(base >> 32));
        SerialLogger::Log(":"); SerialLogger::LogHex((uint32_t)base);
        SerialLogger::Log("\r\n");
    }
    if (!base) return -12;

    if (!add_region(task, base, base + size, page_flags,
                    USER_REGION_DEMAND_ZERO | USER_REGION_MMAP)) {
        return -12;
    }

    if (base != hole_base) mm_commit(task, base + size);
    if (ff_is_firefox(task)) remap_note(4, task->address_space, base, size);
    // base may sit above 4gb; return the full 64-bit address
    return (int64_t)base;
}

// from the heartbeat: one full round for all frames, page tables and address ranges that were
// parked since the last one, then hand them back.
void lsx::mm_proof_tick() {
    ro_spare_fill();
    if (!g_mm_flushas) return;
    bool failed = false;
    for (int s = 0; s <= (int)g_mm_mask; s++) { const uint64_t f = g_mm_failed[s]; if (f && SMP::TlbFlushFullSeq() <= f) failed = true; }
    if (parked_frames() || g_pend_n || failed) {
        SMP::BroadcastTlbFlush();
        for (int i = 0; i < 64; i++) { const int n = parked_frames(); if (!n) break; quarantine_drain(); if (parked_frames() >= n) break; }
        mmap_pend_drain();
    }
}
int32_t LinuxSyscall::sys_munmap(uintptr_t addr, uint64_t length) {
    if (length == 0 || (addr & (PAGE_SIZE - 1)) || length > TASK_SIZE || addr > TASK_SIZE - length) return -22;
    if (g_maptrace) { g_mu_calls++; g_mu_bytes += length; map_size_note(g_mu_sz, &g_mu_sz_n, length); }

    LinuxProcess* proc = mm_current();
    Process* task = proc ? proc->task : nullptr;
    if (!task || !task->is_user()) {
        return 0;
    }
    // the same mmap lock as the mmap syscall. firefox unmaps a shared memfd and maps it
    // read-only again, and that must not race a sibling's mmap. all address-space
    // mutation is serialized.
    E4MapDrainOnExit _e4map_drain;
    FmapDrainOnExit _fmap_drain;
    // takes the per-address-space mm lock. kls is still held around it.
    MmLock _munmap_guard(task->address_space);
    if (!(addr & (PAGE_SIZE - 1))) sysv_note_unmap(task->address_space, addr, length);
    // the region table lives on the thread-group leader. a worker thread's mmap
    // registers there too, so look there rather than in the worker's empty table.
    Process* mmap_caller = task;   // its own next_mmap_base (the bump arena)
    task = region_owner(task);

    // the remap ring records silently, because serial logging here hid the wedge.
    if (ff_is_firefox(task)) remap_note(1, task->address_space, (uint64_t)addr, length);

    uint64_t start = align_down_u64(addr, PAGE_SIZE);
    uint64_t end = align_up_u64((uint64_t)addr + length, PAGE_SIZE);
    // a broker mapping is not the container's to unmap: dropping its ptes would
    // return a mapping ref the broker's final free still counts.
    if (broker_map_overlap(task->address_space, addr, length)) {
        static uint32_t s_munmap_refused;
        if (s_munmap_refused++ < 8) {
            SerialLogger::Log("[kldb] munmap of broker mapping refused va=0x");
            SerialLogger::LogHex64(start);
            SerialLogger::Log("\r\n");
        }
        return -13;   // eacces
    }
    // L2: the pieces actually unmapped (one per region overlap) with the flush
    // stamp of each, so only memory munmap really freed can be cached.
    struct MuPiece { uint64_t s, e, proof; };
    MuPiece pieces[8];
    int npieces = 0;
    bool unmapped = false;
    bool kept_any = false;
    bool any_cleared = false;   // a pte was cleared: shoot down after mm

    RegionExt* rx = rext_find(task);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* region = region_at(task, rx, i);
        if (!region->active) continue;

        uint64_t overlap_start = start > region->start ? start : region->start;
        uint64_t overlap_end = end < region->end ? end : region->end;
        if (overlap_start >= overlap_end) continue;

        // keep the part of a stack that is still live and reclaim it as a fresh region, so a
        // new thread cannot be handed the same pages. the rest of the range is released normally.
        uint64_t keep_pf = region->page_flags;
        uint32_t keep_fl = region->flags;
        uint64_t kept_lo = ~0ull, kept_hi = 0;
        uint64_t piece_proof = MMAP_PROOF_NONE;
        bool cleared = unmap_user_range(task, overlap_start, overlap_end, &kept_lo, &kept_hi,
                                        g_mmap_reuse ? &piece_proof : nullptr);
        if (cleared) any_cleared = true;
        if (!split_or_trim_region(task, region, overlap_start, overlap_end)) {
            if (!g_mmap_noflush) _munmap_guard.settle(any_cleared);
            return -12;
        }
        if (g_mm_audit) mm_audit_unmap(task->address_space, overlap_start, overlap_end);
        if (g_mmap_reuse && npieces < 8 && !(keep_fl & USER_REGION_HEAP)) {
            pieces[npieces].s = overlap_start; pieces[npieces].e = overlap_end;
            pieces[npieces].proof = piece_proof; npieces++;
        }
        if (kept_lo != ~0ull) {
            kept_any = true;
            uint64_t span_end = kept_hi + PAGE_SIZE;
            if (!add_region(task, kept_lo, span_end, keep_pf, keep_fl)) {
                SerialLogger::Log("[stkkeep] REGION TABLE FULL - va hole open\r\n");
            }
            // defer the release to the dying thread's exit instead of leaking it forever. the
            // span is recorded on the thread, whose exit unmaps its own pages.
            Process* victim = Scheduler::FindStackOwnerInRange(
                task->address_space, task, kept_lo, span_end);
            if (victim) {
                if (victim->stk_unmap_start == 0 || kept_lo < victim->stk_unmap_start)
                    victim->stk_unmap_start = kept_lo;
                if (span_end > victim->stk_unmap_end)
                    victim->stk_unmap_end = span_end;
            }
            static uint32_t s_keep_logs = 0;
            if (s_keep_logs < 12) {
                s_keep_logs++;
                SerialLogger::Log("[stkkeep] pid=");
                SerialLogger::LogDec((int)(task ? task->pid : 0));
                SerialLogger::Log(" kept=");
                SerialLogger::LogHex64(kept_lo);
                SerialLogger::Log("..");
                SerialLogger::LogHex64(span_end);
                SerialLogger::Log(" victim=");
                SerialLogger::LogDec(victim ? (int)victim->pid : 0);
                SerialLogger::Log("\r\n");
            }
        }
        unmapped = true;
    }

    // L2: cache what munmap really freed (per region piece, never a kept
    // live-stack span), each on its own tlb proof: sent to the pending list
    // unless the flush it started has already been acked by every online cpu.
    if (g_mmap_reuse && unmapped && !kept_any) {
        for (int pi = 0; pi < npieces; pi++)
            mmap_hole_munmap_insert(mmap_caller, pieces[pi].s, pieces[pi].e, pieces[pi].proof);
    }

    // do not rewind the mmap bump pointer when a range is freed. a core still holding a
    // stale tlb entry could write into the old frame while others use a new mapping.
    // monotonic addresses make freed addresses dead forever.

    // the shootdown runs after the mm section (LOCK_ORDER 3); the broadcast's
    // epoch then proves the quarantined frames for the drain inside flush().
    // the program and its libraries, as exec mapped them, are in no region: their pages
    // stayed, readable, after an munmap over them. user mode linux clears the whole
    // address space of a new process that way and read the old image there.
    if (start < USER_MMAP_BASE || end > mm_arena(task)->next_mmap_base) {
        uint64_t il = 0, ih = 0;
        for (int i = 0; LdKurono::ImageSpan(task, i, &il, &ih); i++) {
            const uint64_t s = start > il ? start : il, e = end < ih ? end : ih;
            if (s < e && unmap_user_range(task, s, e)) any_cleared = true;
        }
    }

    if (!g_mmap_noflush) _munmap_guard.settle(any_cleared);
    return 0;   // nothing there is fine, as on linux. it said EINVAL
}

// honour madvise discard for real. a no-op let firefox's allocator decommit without
// reclaiming until the host ran out of memory. present pages of anonymous regions are
// freed and the region kept, so the next touch gets a fresh zero page.
int32_t LinuxSyscall::sys_madvise(uintptr_t addr, uint64_t length, uint32_t advice) {
    // discard-now and free-later madvise are not the same. free-later must keep data
    // until it is reclaimed or written, and firefox's allocator reuses pages without
    // zeroing them. treating it as discard wiped live metadata, so it is now a no-op.
    if (advice == LINUX_MADV_DONTNEED || advice == LINUX_MADV_FREE || advice == 9u) {
        LinuxProcess* bp = Current();
        Process* bt = bp ? bp->task : nullptr;
        if (bt && length) {
            uint64_t a0 = (uint64_t)addr & ~(uint64_t)(PAGE_SIZE - 1);
            if (broker_map_overlap(bt->address_space, addr, length)) {
                static uint32_t s_madv_refused;
                if (s_madv_refused++ < 8) {
                    SerialLogger::Log("[kldb] madvise of broker mapping refused va=0x");
                    SerialLogger::LogHex64(a0);
                    SerialLogger::Log("\r\n");
                }
                return -13;   // eacces
            }
        }
    }
    if (advice != LINUX_MADV_DONTNEED) return 0;
    // the remap ring records silently, because serial logging here hid the wedge.
    {
        LinuxProcess* _rp = Current();
        if (_rp && _rp->task && ff_is_firefox(_rp->task))
            remap_note(2, _rp->task->address_space, (uint64_t)addr, length);
    }
    if (length == 0) return 0;
    // the address passed to madvise must be page aligned. aligning it down silently
    // extended the discard below the range and ate live neighbour data. the length still
    // rounds up.
    if (addr & (PAGE_SIZE - 1)) return -22;   // -EINVAL

    LinuxProcess* proc = mm_current();
    Process* task = proc ? proc->task : nullptr;
    if (!task || !task->is_user()) return 0;
    task = region_owner(task);   // regions live on the thread-group leader

    uint64_t start = addr;
    uint64_t end = align_up_u64((uint64_t)addr + length, PAGE_SIZE);
    if (end <= start) return 0;
    // madvise changes this address space's ptes (DONTNEED) and reads them (madvlazy), so it takes the
    // per-address-space mm lock too.
    MmLock _madv_guard(task->address_space);

    // an experiment that zeroes discarded pages in place instead of freeing and
    // remapping them. remapping needs a shootdown, and a missed one leaves a core writing
    // to the old frame. zeroing in place is safe but does not reclaim memory. kurono.madvlazy.
    extern bool g_madv_lazy;
    bool any_cleared = false;   // a pte was cleared: shoot down after mm
    RegionExt* rx = rext_find(task);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* region = region_at(task, rx, i);
        if (!region->active) continue;
        if (!(region->flags & USER_REGION_DEMAND_ZERO)) continue;   // anon only
        if (region->page_flags & PTE_SHARED) continue;   // others still read these pages
        uint64_t os = start > region->start ? start : region->start;
        uint64_t oe = end < region->end ? end : region->end;
        if (os >= oe) continue;
        if (g_madv_lazy) {
            // zero every PRESENT page in place via its phys mapping (low RAM is
            // identity-mapped; higher user frames are reached through the phys
            // window the vmm query returns). no unmap, no shootdown.
            for (uint64_t pg = os; pg < oe; pg += PAGE_SIZE) {
                uint64_t ph = user_leaf(task->address_space, pg);
                if (ph) memset(PMM::PhysToVirt(ph), 0, PAGE_SIZE);
            }
        } else {
            bool cleared = unmap_user_range(task, os, oe);   // frees present frames; region stays -> refaults zero
            if (cleared) any_cleared = true;
        }
    }
    if (!g_mmap_noflush) _madv_guard.settle(any_cleared);
    return 0;
}

// mprotect changes the protection of an existing mapping, which is what makes
// write-then-execute jits work. it updates the regions, rewrites live ptes and flushes the tlb.
int32_t LinuxSyscall::sys_mprotect(uintptr_t addr, uint64_t length, uint32_t prot) {
    // the read-write to read-execute transition is already correct: the page flags clear
    // no-execute and the tlb flush waits for every core. the remaining jit crash is
    // gecko's own code generation.
    if (length == 0) return 0;

    LinuxProcess* proc = mm_current();
    Process* task = proc ? proc->task : nullptr;
    if (!task || !task->is_user()) {
        // no per-process address space to reprotect; nothing to do
        return 0;
    }
    // same g_mmap_lock as sys_mmap/sys_munmap: mprotect mutates the shared
    // leader region table + page-table perms; must not race a sibling mmap/munmap in
    // the shared cr3. (the freeze dance + rlbox reservations mprotect concurrently.)
    MmLock _mprot_guard(task->address_space);
    // regions live on the thread-group leader (add_region/find_region resolve
    // region_owner). a worker thread mprotecting a range it mmap'd - musl
    // pthread_create unprotecting a new thread's stack - must scan the leader's
    // table, not its own empty one, or every such mprotect returns ENOMEM and
    // the thread spawn fails ("Failed creating SwComposite thread").
    task = region_owner(task);

    // addr must be page-aligned per posix; len rounds up to a page
    if (addr & (PAGE_SIZE - 1)) return -22;        // einval
    uint64_t start = align_down_u64(addr, PAGE_SIZE);
    uint64_t end = align_up_u64((uint64_t)addr + length, PAGE_SIZE);
    if (end <= start) return -22;                  // einval (overflow / empty)
    // broker-owned mappings keep their kernel-chosen protection: mprotect must
    // not make the read-only scanout writable or a BAR executable.
    if (broker_map_overlap(task->address_space, addr, length))
        return -13;                                // eacces
    if (end > USER_SPACE_TOP + 1) return -22;      // outside the user half

    uint64_t new_flags = page_flags_from_prot(prot);
    // kind 0x30|prot (48..55 in the [ffring] dump): mprotect with its prot bits.
    if (ff_is_firefox(task)) remap_note((uint8_t)(0x30u | (prot & 7u)), task->address_space, addr, length);

    // measures firefox RW to RX flips (prot = R+X, executable and non-writable, the
    // classic W^X jit protect). a large count with big flush_ms means a mprotect-flip storm;
    // near zero means firefox dual-maps instead.
    bool ff_rx = ff_is_firefox(task) && (prot & LINUX_PROT_EXEC) && !(prot & LINUX_PROT_WRITE);
    uint64_t ff_rx_t0 = ff_rx ? Timer::GetRealMs64() : 0;

    // a shared file mapping made from a descriptor that may not write stays read-only
    if ((prot & LINUX_PROT_WRITE) && (e4map_any() || g_fmap_live || __atomic_load_n(&g_shm_ro_maps, __ATOMIC_ACQUIRE))) {
        for (uint64_t page = start; page < end; page += PAGE_SIZE) {
            bool kernels;
            if (const uint64_t skip = KernelVMM::EmptyRun(task->address_space, page, &kernels)) { page += (skip - 1) * PAGE_SIZE; continue; }
            if (KernelVMM::QueryPageFlagsInAddressSpace(task->address_space, page) & PTE_SHARED_RO) return -13;
        }
    }

    // bring the region table in line so pages not yet faulted get the new protection on
    // first touch. each overlapping region is split and the covered span gets the new flags.
    bool covered_any = false;
    RegionExt* rx = rext_find(task);
    for (int i = 0, rn = region_limit(rx); i < rn; i++) {
        UserMemoryRegion* region = region_at(task, rx, i);
        if (!region->active) continue;

        uint64_t os = start > region->start ? start : region->start;
        uint64_t oe = end < region->end ? end : region->end;
        if (os >= oe) continue;                    // no overlap
        covered_any = true;

        const uint64_t want_flags = new_flags | (region->page_flags & (PTE_SHARED | PTE_SHARED_RO));
        if (region->page_flags == want_flags) continue;  // already this prot

        uint64_t rs = region->start, re = region->end;
        uint32_t rflags = region->flags;           // DEMAND_ZERO / MMAP / HEAP

        if (os <= rs && oe >= re) {
            // whole region covered - just restamp its protection
            region->page_flags = want_flags;
            continue;
        }

        // partial coverage: shrink this slot to one of the surviving pieces and
        // re-add the others. need up to two free slots (middle split). if none
        // are free we cannot split correctly, so fail rather than silently
        // reprotecting bytes outside [start,end).
        if (os <= rs) {
            // covered prefix [rs,oe): keep tail [oe,re) on old flags here,
            // add the covered head with new flags.
            region->start = oe;
            if (!add_region(task, rs, oe, want_flags, rflags)) return -12;  // enomem
        } else if (oe >= re) {
            // covered suffix [os,re): keep head [rs,os) on old flags here,
            // add the covered tail with new flags.
            region->end = os;
            if (!add_region(task, os, re, want_flags, rflags)) return -12;
        } else {
            // covered middle [os,oe): head [rs,os) stays here on old flags,
            // add covered middle (new flags) + tail [oe,re) (old flags).
            region->end = os;
            if (!add_region(task, os, oe, want_flags, rflags)) return -12;
            if (!add_region(task, oe, re, region->page_flags, rflags)) return -12;
        }
    }

    // rewrites the live pte of every page in [start, end) that is already mapped. faulted in rw
    // jit buffers are flipped to rx here. pages that are not present yet are skipped, since they
    // fault in later with the region flags updated above. it records whether anything changed,
    // so the caller can flush.
    bool active_cr3 = as_live_here(task);
    bool mapped_any = false, tighter = false;
    uint64_t ff_rx_pages = 0;
    const bool runs = !e4map_any();
    for (uint64_t page = start; page < end; page += PAGE_SIZE) {
        {   // nothing of the program for a gigabyte or more: a huge length held the cpu for a minute
            bool kernels;
            if (const uint64_t skip = KernelVMM::EmptyRun(task->address_space, page, &kernels)) { page += (skip - 1) * PAGE_SIZE; continue; }
        }
        if (runs) {   // a page table at a time
            const uint64_t left = (end - page) / PAGE_SIZE;
            uint64_t hit = 0;
            const uint64_t did = KernelVMM::ProtectUserRun(task->address_space, page, left < 512 ? (uint32_t)left : 512u, new_flags, &hit, &tighter);
            if (did) {
                if (hit) mapped_any = true;
                ff_rx_pages += hit;
                page += (did < left ? did : left) * PAGE_SIZE - PAGE_SIZE;
                continue;
            }
        }
        if (KernelVMM::ProtectPageInAddressSpace(task->address_space, page, new_flags, true, &tighter)) {
            mapped_any = true;
            ff_rx_pages++;
            if ((prot & LINUX_PROT_WRITE) && e4map_any())
                e4map_writable(KernelVMM::QueryMappingInAddressSpace(task->address_space, page));
            if (active_cr3) KernelVMM::InvalidatePage(page);
        }
    }
    // smp: flush stale translations on the other cores running this address
    // space's sibling threads (a page just flipped ro/nx must not stay writable
    // in another core's tlb). no-op with one online cpu.
    // a page that only gained rights needs no round: a cpu with the old entry faults once and looks
    // again, as on linux
    {
        uint64_t ff_flush_t0 = ff_rx ? Timer::GetRealMs64() : 0;
        _mprot_guard.settle(mapped_any && (tighter || !g_mm_flushas));   // release mm, shoot down, retake (LOCK_ORDER 3)
        if (ff_rx) g_ff_mprot_flush_ms += Timer::GetRealMs64() - ff_flush_t0;
    }
    // counts this firefox RW to RX flip: the count, the pages and the total time in ms.
    if (ff_rx) {
        g_ff_mprot_rx_calls++;
        g_ff_mprot_rx_pages += ff_rx_pages;
        g_ff_mprot_rx_ms += Timer::GetRealMs64() - ff_rx_t0;
    }

    // mprotect succeeds even when a range is not in the region table yet. it also
    // succeeds for pages mapped directly by the loader, such as elf segments made
    // read-only for relro. only reject when nothing is mapped there.
    if (!covered_any && !mapped_any) {
        return -12;
    }
    return 0;
}

// msync: the ext4 files mapped in the range, whole files
int lsx::Ext4MapMsync(uintptr_t addr, uint64_t len) {
    if (!e4map_any()) return 0;
    LinuxProcess* proc = mm_current();
    Process* task = proc ? proc->task : nullptr;
    if (!task || !task->is_user()) return 0;
    const uint64_t end = align_up_u64((uint64_t)addr + len, PAGE_SIZE);
    int rc = 0;
    for (uint64_t page = align_down_u64(addr, PAGE_SIZE); page < end;) {
        int f = -1;
        {
            MmLock guard(task->address_space);
            for (int n = 0; page < end && n < 4096; page += PAGE_SIZE, n++) {
                const int g = e4map_locate(KernelVMM::QueryMappingInAddressSpace(task->address_space, page), nullptr);
                if (g < 0) continue;
                if (f >= 0 && g != f) break;
                if (f < 0) { f = g; e4map_file_pin(f); }
            }
        }
        if (f < 0) continue;
        const int r = e4map_flush(f);
        e4map_file_put(f);
        if (r < 0 && !rc) rc = r;
    }
    return rc;
}

// global linkage: linux_syscall_x64.cpp declares this extern at global scope
uint64_t linux_shm_total_bytes() {
    uint64_t sum = 0;
    for (int i = 0; i < LINUX_SHM_SLOTS; i++)
        if (g_linux_shm[i].used && !g_linux_shm[i].borrowed) sum += g_linux_shm[i].size;
    return sum;
}

// lockdep-lite (kurono.lockcheck): g_rext_lock is file-local here; core's
// ls_lockcheck_register() calls this.
void ls_lockcheck_register_mm() {
    ptfree_on();   // boot-time: arm the walk-reader sections before userland
    LockCheck::Register((const void*)&g_rext_lock, LockCheck::RANK_REXT, "rext");
    LockCheck::Register((const void*)&g_fq_lock,   LockCheck::RANK_REXT, "fq");
    LockCheck::Register((const void*)&g_hole_lock, LockCheck::RANK_REXT, "hole");
    for (int i = 0; i < MM_LOCK_STRIPES; i++)   // per address space, rank MM
        LockCheck::Register((const void*)&g_mm_lock[i], LockCheck::RANK_MM, "mm");
}

// which mm syscalls run without the big lock. mprotect, munmap, brk and madvise
// touch only this address space and mm locks; mmap is elided for anonymous, memfd and
// resident kvfs mappings. kurono.kls.memfd=global, kurono.kls.kvfsmap=global,
// kurono.kls.mmap=global, kurono.kls.fault=global or kurono.kls=global reverts.
bool ls_mm_kls_elide(const InterruptFrame* frame) {
    if (!frame || mm_revert()) return false;
    switch (frame->rax) {
        case 10:   // mprotect
        case 11:   // munmap
        case 12:   // brk
        case 28:   // madvise
            return true;
        case 9: {  // mmap: fd < 0, or a memfd (a valid fd of any other type runs the
                   // fd table, DriDev and KVFS work even with MAP_ANONYMOUS. the memfd map holds mm and g_shm_lock,
                   // and rechecks the fd under them. kurono.kls.memfd=global makes it run under one global hold instead.
            int fd = (int)(int64_t)frame->r8;
            if (fd < 0) return true;
            if (fd >= LINUX_MAX_FDS) return false;
            LinuxProcess* p = LinuxSyscall::Current();
            if (!p) return false;
            int ty = -1, bk = -1;
            {
                SpinLockGuard g(fdt_hdr(p->fds)->lock);
                if (p->fds[fd].open) { ty = (int)p->fds[fd].type; bk = p->fds[fd].backend_fd; }
            }
            if (ty == LFD_MEMFD) return ls_memfd_elide_on();   // each family has its own revert flag
            // a kvfs file (ld.so's library maps): the body pins the handle and copies
            // under g_vfs_lock. a resident file is elided by kurono.kls.kvfsmap; a LAZY
            // one (the .so/libxul load) by kurono.kls.kvfsmaplazy (see ls_kvfsmaplazy_on:
            // it drops mmap_prefetch's read-ahead, reading inline under the mm stripe).
            if (ty != LFD_KVFS || bk < 0) return false;
            if (KVFS::FdIsLazy(bk)) return ls_kvfsmaplazy_on();
            return ls_kvfsmap_elide_on();
        }
        default:
            return false;
    }
}
