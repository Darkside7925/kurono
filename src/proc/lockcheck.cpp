//  kurono os - lockdep-lite slow paths (kurono.lockcheck=1)
//
//  all state is side tables: a per-cpu held-lock stack and a global order
//  table.  no field is added to Spinlock or to struct Process.  when the flag
//  is off every hook returns on the first branch.

#include "lockcheck.h"
#include "stress.h"
#include "../kernel/types.h"
#include "../drivers/serial.h"
#include "../proc/smp.h"
#include "../proc/kernel_locks.h"   // g_vfs_lock

volatile bool g_lockcheck_on = false;
volatile bool g_lock_race = false;   // kurono.stress.race
static bool g_check = false;         // kurono.lockcheck

namespace {

constexpr int LC_MAX_CPUS  = SMP_MAX_CPUS;
constexpr int LC_DEPTH     = 16;   // held-lock stack depth per cpu
constexpr int LC_MAX_REG   = 224;  // registered lock classes: 64 mm stripes + 64 pty pairs + the rest
constexpr int LC_LOG_BUDGET = 256; // hard cap on [lockchk] lines per boot

struct RegEntry  { const void* lock; int rank; const char* name; };
struct HeldEntry { const void* lock; int rank; uint8_t if_on; uint64_t caller; };

RegEntry  s_reg[LC_MAX_REG];
int       s_nreg = 0;

HeldEntry s_held[LC_MAX_CPUS][LC_DEPTH];
uint8_t   s_depth[LC_MAX_CPUS];
uint8_t   s_in_hook[LC_MAX_CPUS];    // inside a report: suppress recursive tracking

const void* s_kls_lock = nullptr;    // the kls word, exempt from the blocking rule

// rate limiting: one line per distinct (held rank, taken rank) pair; one per
// blocking cause; a small cap for mismatches.
uint64_t s_pair[64];
uint64_t s_block_seen = 0;
uint32_t s_mismatch_seen = 0;
int      s_log_budget = LC_LOG_BUDGET;

static inline uint64_t lc_read_flags() {
    uint64_t f;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(f) :: "memory");
    return f;
}

static inline uint32_t lc_cpu() {
    uint32_t c = SMP::CpuIndex();
    return c < (uint32_t)LC_MAX_CPUS ? c : 0;
}

static int find_rank(const void* lock) {
    for (int i = 0; i < s_nreg; i++)
        if (s_reg[i].lock == lock) return s_reg[i].rank;
    return -1;
}
static const char* find_name(const void* lock) {
    if (!lock) return "none";
    for (int i = 0; i < s_nreg; i++)
        if (s_reg[i].lock == lock) return s_reg[i].name;
    return "?";
}

// suppress recursion into the checker while we are writing to serial (Log may
// itself take a Spinlock downstream); cli keeps an IRQ from nesting here and
// unbalancing the stack.  the exact IF is restored.
static uint64_t lc_enter_log(uint32_t cpu) {
    uint64_t f = lc_read_flags();
    __asm__ __volatile__("cli" ::: "memory");
    s_in_hook[cpu] = 1;
    return f;
}
static void lc_leave_log(uint32_t cpu, uint64_t f) {
    s_in_hook[cpu] = 0;
    if (f & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
}

// a bare Lock runs with interrupts on, so a timer IRQ can land in the hook and nest one on
// the same cpu. updating the stack field by field let the IRQ overwrite the outer entry. make one
// stack step atomic: cli, update, restore the caller's IF. read IF for the blocking rule first.
static inline uint64_t lc_stack_enter() {
    uint64_t f = lc_read_flags();
    __asm__ __volatile__("cli" ::: "memory");
    return f;
}
static inline void lc_stack_leave(uint64_t f) {
    if (f & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
}

static void report_order(uint32_t cpu, int hr, const void* held, int tr,
                         const void* taken, uint64_t held_at, uint64_t take_at) {
    if (hr <= 0 || tr <= 0 || hr >= 64 || tr >= 64) return;
    if (s_pair[hr] & (1ull << tr)) return;      // this pair already reported
    s_pair[hr] |= (1ull << tr);
    if (s_log_budget <= 0) return;
    s_log_budget--;
    uint64_t f = lc_enter_log(cpu);
    SerialLogger::Log("[lockchk] order: hold ");
    SerialLogger::Log(find_name(held));
    SerialLogger::Log("("); SerialLogger::LogDec(hr); SerialLogger::Log(") then take ");
    SerialLogger::Log(find_name(taken));
    SerialLogger::Log("("); SerialLogger::LogDec(tr); SerialLogger::Log(")");
    SerialLogger::Log(" held_at="); SerialLogger::LogHex64(held_at);
    SerialLogger::Log(" take_at="); SerialLogger::LogHex64(take_at);
    SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)cpu);
    SerialLogger::Log("\r\n");
    lc_leave_log(cpu, f);
}

static void report_block(uint32_t cpu, uint64_t block_at, bool ifoff,
                         const void* held, int hrank, uint64_t held_at) {
    int key = ifoff ? 63 : (hrank > 0 ? hrank : 0);
    if (s_block_seen & (1ull << key)) return;
    s_block_seen |= (1ull << key);
    if (s_log_budget <= 0) return;
    s_log_budget--;
    uint64_t f = lc_enter_log(cpu);
    SerialLogger::Log("[lockchk] block: ");
    if (ifoff) {
        SerialLogger::Log("IF off");
        if (held) {
            SerialLogger::Log(" holding "); SerialLogger::Log(find_name(held));
            SerialLogger::Log("("); SerialLogger::LogDec(hrank); SerialLogger::Log(")");
            SerialLogger::Log(" held_at="); SerialLogger::LogHex64(held_at);
        }
    } else {
        SerialLogger::Log("holding "); SerialLogger::Log(find_name(held));
        SerialLogger::Log("("); SerialLogger::LogDec(hrank); SerialLogger::Log(")");
        SerialLogger::Log(" held_at="); SerialLogger::LogHex64(held_at);
    }
    SerialLogger::Log(" block_at="); SerialLogger::LogHex64(block_at);
    SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)cpu);
    SerialLogger::Log("\r\n");
    lc_leave_log(cpu, f);
}

static void report_mismatch(uint32_t cpu, const void* lock, int depth, int idx, uint64_t caller) {
    if (s_mismatch_seen >= 16) return;
    s_mismatch_seen++;
    if (s_log_budget <= 0) return;
    s_log_budget--;
    uint64_t f = lc_enter_log(cpu);
    SerialLogger::Log("[lockchk] mismatch: ");
    if (idx == -1)      SerialLogger::Log("release with empty stack");
    else if (idx == -2) SerialLogger::Log("release of a lock this cpu never took");
    else                SerialLogger::Log("out-of-order release");
    SerialLogger::Log(" lock="); SerialLogger::Log(find_name(lock));
    SerialLogger::Log(" depth="); SerialLogger::LogDec(depth);
    if (idx >= 0) { SerialLogger::Log(" idx="); SerialLogger::LogDec(idx); }
    SerialLogger::Log(" at="); SerialLogger::LogHex64(caller);
    SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)cpu);
    SerialLogger::Log("\r\n");
    lc_leave_log(cpu, f);
}

}  // namespace

void LockCheck::Register(const void* lock, int rank, const char* name) {
    if (!lock) return;
    for (int i = 0; i < s_nreg; i++) {
        if (s_reg[i].lock == lock) {
            s_reg[i].rank = rank; s_reg[i].name = name;
            if (rank == RANK_KLS) s_kls_lock = lock;
            return;
        }
    }
    if (s_nreg >= LC_MAX_REG) {   // never silently drop a registration
        static bool s_full = false;
        if (!s_full) { s_full = true; SerialLogger::Log("[lockchk] registration table full, lock unregistered\r\n"); }
        return;
    }
    {
        s_reg[s_nreg].lock = lock;
        s_reg[s_nreg].rank = rank;
        s_reg[s_nreg].name = name;
        s_nreg++;
    }
    if (rank == RANK_KLS) s_kls_lock = lock;
}

void LockCheck::Enable(bool on) { g_check = on; g_lockcheck_on = on || g_lock_race; }
bool LockCheck::Enabled() { return g_lockcheck_on; }

void LockCheck::RegisterAll() {
    // g_vfs_lock is a real global (kernel_locks.h).
    Register(&g_vfs_lock, RANK_VFS, "vfs");
    // kls + the file-local linux locks live in linux_syscall.cpp.
    ls_lockcheck_register();
}

// the lock hooks are where the soak's random waits happen (kurono.stress.race, stress.h): right after a
// lock is taken, before and after it is given back. the checker itself runs only with kurono.lockcheck
void LockCheck::OnReleased() { STRESS_POINT(); }

void LockCheck::OnAcquire(const void* lock, uint64_t caller) {
    if (g_lock_race) Stress::Point();
    if (!g_check) return;
    uint32_t cpu = lc_cpu();
    if (s_in_hook[cpu]) return;

    uint64_t f = lc_stack_enter();            // IF was read before the cli
    bool if_on = (f & 0x200ULL) != 0;
    uint8_t d = s_depth[cpu];
    // recursive re-acquire of a lock already on this cpu's stack (kls is
    // recursive; a cpu-owner-recursive guard re-enters the same way): do not
    // push it twice.
    for (int i = 0; i < d; i++)
        if (s_held[cpu][i].lock == lock) { lc_stack_leave(f); return; }

    int r  = find_rank(lock);
    int tr = (r > 0) ? r : 0;

    // inversion: taking a lower rank while holding a higher one.
    if (tr > 0) {
        for (int i = 0; i < d; i++) {
            int hr = s_held[cpu][i].rank;
            if (hr > 0 && tr < hr) {
                report_order(cpu, hr, s_held[cpu][i].lock, tr, lock,
                             s_held[cpu][i].caller, caller);
                break;
            }
        }
    }

    if (d < LC_DEPTH) {
        s_held[cpu][d].lock   = lock;
        s_held[cpu][d].rank   = tr;
        s_held[cpu][d].if_on  = if_on ? 1 : 0;
        s_held[cpu][d].caller = caller;
        s_depth[cpu] = (uint8_t)(d + 1);
    }
    // depth overflow: pathological nesting, stop tracking.
    lc_stack_leave(f);
}

void LockCheck::OnRelease(const void* lock) {
    if (g_lock_race) Stress::Point();
    if (!g_check) return;
    uint32_t cpu = lc_cpu();
    if (s_in_hook[cpu]) return;

    uint64_t f = lc_stack_enter();            // keep a nested IRQ off the stack
    uint8_t d = s_depth[cpu];
    if (d == 0) {
        report_mismatch(cpu, lock, 0, -1, (uint64_t)__builtin_return_address(0));
        lc_stack_leave(f);
        return;
    }

    int idx = -1;
    for (int i = d - 1; i >= 0; i--)
        if (s_held[cpu][i].lock == lock) { idx = i; break; }
    if (idx < 0) {
        report_mismatch(cpu, lock, d, -2, (uint64_t)__builtin_return_address(0));
        lc_stack_leave(f);
        return;
    }
    if (idx != d - 1) report_mismatch(cpu, lock, d, idx, (uint64_t)__builtin_return_address(0));

    // pop idx and keep the rest in order (a mismatched pop removes the entry the
    // unlock actually named, so the stack stays usable for later checks).
    for (int i = idx; i < d - 1; i++) s_held[cpu][i] = s_held[cpu][i + 1];
    s_depth[cpu] = (uint8_t)(d - 1);
    lc_stack_leave(f);
}

void LockCheck::OnBlock(uint64_t caller) {
    if (!g_check) return;
    uint32_t cpu = lc_cpu();
    if (s_in_hook[cpu]) return;

    uint64_t f = lc_read_flags();
    bool if_on = (f & 0x200ULL) != 0;         // the caller's IF, before our own cli
    __asm__ __volatile__("cli" ::: "memory");
    uint8_t d = s_depth[cpu];
    // rule 2a: blocking with interrupts disabled.
    if (!if_on) {
        const void* hl = d ? s_held[cpu][0].lock : nullptr;
        int hr = d ? s_held[cpu][0].rank : 0;
        uint64_t hat = d ? s_held[cpu][0].caller : 0;
        report_block(cpu, caller, true, hl, hr, hat);
        lc_stack_leave(f);
        return;
    }
    // rule 2b: blocking while holding any spinlock other than kls (kls is
    // released around blocking by design, so it is exempt).
    for (int i = 0; i < d; i++) {
        if (s_held[cpu][i].lock != s_kls_lock) {
            const void* hl = s_held[cpu][i].lock;
            int hr = s_held[cpu][i].rank;
            uint64_t hat = s_held[cpu][i].caller;
            report_block(cpu, caller, false, hl, hr, hat);
            lc_stack_leave(f);
            return;
        }
    }
    lc_stack_leave(f);
}

// the panic screen's "Held:" field: the names of the locks `cpu` holds by
// this side table, outermost first, comma separated. read only, no locks, so
// it may run from the panic path; 0 when lockcheck is off (nothing tracked).
int LockCheckPanicHeld(uint32_t cpu, char* out, int cap) {
    if (!out || cap < 2) return 0;
    out[0] = 0;
    if (!g_lockcheck_on || cpu >= (uint32_t)LC_MAX_CPUS) return 0;
    int d = s_depth[cpu], p = 0, n = 0;
    if (d > LC_DEPTH) d = LC_DEPTH;
    for (int i = 0; i < d; i++) {
        const void* l = s_held[cpu][i].lock;
        if (!l || l == s_kls_lock) continue;   // kls is shown from its own word
        const char* nm = find_name(l);
        if (!nm) nm = "?";
        if (n && p + 2 < cap) { out[p++] = ','; out[p++] = ' '; }
        while (*nm && p + 1 < cap) out[p++] = *nm++;
        n++;
    }
    out[p] = 0;
    return n;
}
