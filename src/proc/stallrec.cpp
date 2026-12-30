// stallrec.cpp - the stall recorder behind the [stall] lines. always on: one clock
// read and a few compares per tick and switch. the interrupt side only fills a ring,
// Flush() prints. resolve the addresses with addr2line on the kernel elf.
#include "stallrec.h"
#include "scheduler.h"
#include "smp.h"
#include "../hal/hal.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../linux/ls_internal.h"   // mm_wait_info: the lock behind a wait

extern "C" char kernel_text_start[], kernel_text_end[];

namespace StallRec {
namespace {
constexpr uint32_t LIMIT_MS = 50;
constexpr int STACK = 6;
struct Cpu {
    uint64_t last_tick, since;      // since: when this stretch began (switch or idle)
    Process* cur;
    bool sampled;
    uint64_t rip, stack[STACK];
    uint32_t kls;
    // the mm lock this cpu waited for, or the one the kls holder waited for
    lsx::MmWaitInfo mm;
    bool mm_own, mm_kls;
    char kls_by[24], mm_by[24];   // names, copied: those tasks may be gone when it is printed
    volatile bool guest;            // see Guest()
};
Cpu g_cpu[SMP_MAX_CPUS];
enum { TICKGAP = 1, HOG = 2 };
struct Rec {
    uint32_t kind, cpu, ms, kls; uint64_t at, rip, stack[STACK]; char name[24];
    lsx::MmWaitInfo mm; bool mm_own, mm_kls; char kls_by[24], mm_by[24];
    volatile uint32_t ready;
};
constexpr uint32_t RING = 64;
Rec g_ring[RING];
volatile uint32_t g_head = 0, g_tail = 0, g_lost = 0;
volatile uint32_t g_ticks = 0;
volatile uint32_t g_gap_max = 0, g_gap_n = 0;   // cpu 0: the worst late tick of this second
volatile uint64_t g_gap_rip = 0, g_gap_at = 0;

void cpname(char* d, const char* s) {
    int n = 0;
    while (s && n < 23 && s[n]) { d[n] = s[n]; n++; }
    d[n] = 0;
}
const char* task_on(uint32_t cpu) {
    PerCpu* pc = cpu < SMP_MAX_CPUS ? SMP::ByIndex(cpu) : nullptr;
    Process* p = pc ? pc->current : nullptr;
    return p ? p->name : nullptr;
}
void put(uint32_t kind, uint32_t cpu, uint64_t ms, uint64_t now, const Process* p, const Cpu& c, uint64_t rip) {
    // a place is taken only when there is one: a record that was dropped after it had its number left a hole
    // the reader waits at for ever, and no stall was ever written again
    uint32_t h = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);
    do {
        if (h - __atomic_load_n(&g_tail, __ATOMIC_ACQUIRE) >= RING) { __atomic_add_fetch(&g_lost, 1u, __ATOMIC_RELAXED); return; }
    } while (!__atomic_compare_exchange_n(&g_head, &h, h + 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    Rec& r = g_ring[h % RING];
    r.kind = kind; r.cpu = cpu; r.ms = (uint32_t)ms; r.at = now; r.rip = rip; r.kls = c.kls;
    for (int i = 0; i < STACK; i++) r.stack[i] = c.sampled ? c.stack[i] : 0;
    r.mm_own = c.sampled && c.mm_own; r.mm_kls = c.sampled && c.mm_kls;
    r.mm = c.mm;
    cpname(r.name, p ? p->name : nullptr);
    cpname(r.kls_by, c.sampled ? c.kls_by : nullptr);
    cpname(r.mm_by, c.sampled ? c.mm_by : nullptr);
    __atomic_store_n(&r.ready, 1u, __ATOMIC_RELEASE);
}
bool in_text(uint64_t a) { return a >= (uint64_t)(uintptr_t)kernel_text_start && a < (uint64_t)(uintptr_t)kernel_text_end; }
void sample(Cpu& c, const InterruptFrame* f) {
    c.sampled = true;
    c.rip = f->rip;
    c.kls = __atomic_load_n(&lsx::g_kls_word, __ATOMIC_RELAXED);
    cpname(c.kls_by, c.kls ? task_on(c.kls - 1) : nullptr);
    c.mm_own = lsx::mm_wait_info(SMP::CpuIndex(), &c.mm);
    c.mm_kls = !c.mm_own && c.kls && lsx::mm_wait_info(c.kls - 1, &c.mm);
    cpname(c.mm_by, (c.mm_own || c.mm_kls) && c.mm.owner_cpu >= 0 ? task_on((uint32_t)c.mm.owner_cpu) : nullptr);
    int n = 0;
    const uint64_t* s = (const uint64_t*)(uintptr_t)(f->rsp & ~7ull);
    const uint64_t* end = (const uint64_t*)(uintptr_t)((f->rsp | 0xFFFull) + 1);   // the mapped page
    for (; n < STACK && s < end; s++) if (in_text(*s)) c.stack[n++] = *s;
    while (n < STACK) c.stack[n++] = 0;
}
// the gui's cpu: every stretch over 4 ms one kernel context kept it, summed by
// name and printed every 10 s ([hold1]; kurono.holdlog=0 off). the 50 ms
// [stall] lines miss what costs a 240 hz frame.
struct Hold { char name[24]; uint32_t n, max, sum; };
constexpr int HOLDS = 8;
Hold g_hold[HOLDS];
bool g_holdlog = true;
void note_hold(const Process* p, uint32_t ms) {
    const char* nm = (p && p->name[0]) ? p->name : "-";
    int slot = -1;
    for (int i = 0; i < HOLDS; i++) {
        if (!g_hold[i].n) { if (slot < 0) slot = i; continue; }
        int k = 0; while (k < 23 && g_hold[i].name[k] && g_hold[i].name[k] == nm[k]) k++;
        if (k == 23 || (!g_hold[i].name[k] && !nm[k])) { slot = i; break; }
    }
    if (slot < 0) return;
    Hold& h = g_hold[slot];
    if (!h.n) { int k = 0; while (k < 23 && nm[k]) { h.name[k] = nm[k]; k++; } h.name[k] = 0; h.max = h.sum = 0; }
    h.n++; h.sum += ms; if (ms > h.max) h.max = ms;
}
void close_stretch(uint32_t cpu, Cpu& c, uint64_t now) {
    if (g_holdlog && now - c.since > 4u && c.since && cpu == Scheduler::UiCpu()) note_hold(c.cur, (uint32_t)(now - c.since));
    if (c.sampled && now - c.since > LIMIT_MS) put(HOG, cpu, now - c.since, now, c.cur, c, c.rip);
    c.sampled = false;
    c.since = now;
}
}  // namespace

void Tick(uint32_t cpu, const InterruptFrame* frame) {
    if (cpu >= SMP_MAX_CPUS || !frame) return;
    Cpu& c = g_cpu[cpu];
    const uint64_t now = Timer::GetRealMs64();
    const bool kernel = (frame->cs & 3) == 0;
    const bool idle = kernel && *(const uint8_t*)(uintptr_t)(frame->rip - 1) == 0xF4;   // woke from hlt
    // a virtual machine ran here: its kernel or its programs had the cpu, not ours
    const bool guest = c.guest;
    if (c.last_tick && now - c.last_tick > LIMIT_MS && !idle)
        put(TICKGAP, cpu, now - c.last_tick, now, c.cur, c, frame->rip);
    if (cpu == 0 && c.last_tick && now - c.last_tick > 2u) {
        g_gap_n++;
        if (now - c.last_tick > g_gap_max) { g_gap_max = (uint32_t)(now - c.last_tick); g_gap_rip = frame->rip; g_gap_at = idle ? 1 : (kernel ? 0 : 2); }
    }
    c.last_tick = now;
    // user code is preempted by this very tick's path: only the kernel can keep a cpu
    if (guest) { c.sampled = false; c.since = now; return; }
    if (idle || !kernel) { close_stretch(cpu, c, now); return; }
    if (!c.sampled && c.since && now - c.since > LIMIT_MS) sample(c, frame);
}

void Switch(uint32_t cpu, Process* next) {
    if (cpu >= SMP_MAX_CPUS) return;
    Cpu& c = g_cpu[cpu];
    if (next == c.cur) return;
    close_stretch(cpu, c, Timer::GetRealMs64());
    c.cur = next;
}

void Guest(uint32_t cpu, bool on) { if (cpu < SMP_MAX_CPUS) g_cpu[cpu].guest = on; }

void Ticks(uint32_t n) { __atomic_add_fetch(&g_ticks, n, __ATOMIC_RELAXED); }

// a second in which the timer interrupts fell behind the tsc by 50 ms or more
static void clock_check() {
    static uint64_t s_t = 0;
    static uint32_t s_n = 0, s_lines = 0;
    const uint64_t t = Timer::GetRealMs64();
    if (!s_t) { s_t = t; s_n = g_ticks; return; }
    if (t - s_t < 1000u) return;
    const uint64_t ms = t - s_t;
    const uint32_t n = g_ticks - s_n;
    s_t = t; s_n += n;
    const uint32_t gm = g_gap_max, gn = g_gap_n;
    const uint64_t gr = g_gap_rip, gw = g_gap_at;
    g_gap_max = 0; g_gap_n = 0;
    if (ms >= n + LIMIT_MS && s_lines++ < 100) {
        SerialLogger::Log("[stall] clock: "); SerialLogger::LogDec((int)n);
        SerialLogger::Log(" timer ticks in "); SerialLogger::LogDec((int)ms);
        SerialLogger::Log(" ms of tsc, "); SerialLogger::LogDec((int)(ms - n));
        SerialLogger::Log(" lost, late ticks="); SerialLogger::LogDec((int)gn);
        SerialLogger::Log(" worst="); SerialLogger::LogDec((int)gm);
        SerialLogger::Log(gw == 1 ? " ms after hlt" : gw == 2 ? " ms in ring 3" : " ms in ring 0 rip=");
        if (!gw) SerialLogger::LogHex64(gr);
        SerialLogger::Log("\r\n");
    }
}

void SetHoldLog(bool on) { g_holdlog = on; }

static void hold_report() {
    static uint64_t s_t = 0;
    const uint64_t t = Timer::GetRealMs64();
    if (t - s_t < 10000u) return;
    s_t = t;
    bool any = false;
    for (int i = 0; i < HOLDS; i++) if (g_hold[i].n) any = true;
    if (!any) return;
    SerialLogger::Log("[hold1] ui cpu held over 4 ms in 10 s:");
    for (int i = 0; i < HOLDS; i++) {
        Hold& h = g_hold[i];
        if (!h.n) continue;
        SerialLogger::Log(" "); SerialLogger::Log(h.name);
        SerialLogger::Log(" n="); SerialLogger::LogDec((int)h.n);
        SerialLogger::Log(" max="); SerialLogger::LogDec((int)h.max);
        SerialLogger::Log(" sum="); SerialLogger::LogDec((int)h.sum);
        h.n = 0;
    }
    SerialLogger::Log("\r\n");
}

void Flush() {
    clock_check();
    hold_report();
    static uint32_t s_lines = 0;
    static uint64_t s_last = 0;
    // one line per 100 ms: printing many at once was itself a stall
    const uint64_t t = Timer::GetRealMs64();
    if (t - s_last < 100u) return;
    s_last = t;
    int printed = 0;
    while (printed++ < 1 && g_tail != __atomic_load_n(&g_head, __ATOMIC_ACQUIRE)) {
        Rec& r = g_ring[g_tail % RING];
        if (!__atomic_load_n(&r.ready, __ATOMIC_ACQUIRE)) break;
        if (s_lines++ < 600) {
            SerialLogger::Log("[stall] cpu"); SerialLogger::LogDec((int)r.cpu);
            SerialLogger::Log(r.kind == HOG ? " held " : " no-tick ");
            SerialLogger::LogDec((int)r.ms);
            SerialLogger::Log(" ms by "); SerialLogger::Log(r.name[0] ? r.name : "-");
            SerialLogger::Log(" at="); SerialLogger::LogDec((int)r.at);
            SerialLogger::Log(" kls="); SerialLogger::LogDec((int)r.kls);
            if (r.kls_by[0]) { SerialLogger::Log(":"); SerialLogger::Log(r.kls_by); }
            if (r.mm_own || r.mm_kls) {   // which mm lock, who has it, where it was taken
                SerialLogger::Log(r.mm_own ? " waits=mm" : " klswaits=mm"); SerialLogger::LogDec(r.mm.stripe);
                SerialLogger::Log(" owner=cpu"); SerialLogger::LogDec(r.mm.owner_cpu);
                SerialLogger::Log(":"); SerialLogger::Log(r.mm_by[0] ? r.mm_by : "-");
                SerialLogger::Log(" taken="); SerialLogger::LogHex64(r.mm.rip);
            }
            SerialLogger::Log(" rip="); SerialLogger::LogHex64(r.rip);
            for (int i = 0; i < STACK && r.stack[i]; i++) { SerialLogger::Log(" "); SerialLogger::LogHex64(r.stack[i]); }
            SerialLogger::Log("\r\n");
        }
        r.ready = 0;
        g_tail++;
        // the printing is not a stall of its own to report
        const uint32_t me = SMP::CpuIndex();
        if (me < SMP_MAX_CPUS) { g_cpu[me].since = Timer::GetRealMs64(); g_cpu[me].sampled = false; }
    }
}
}  // namespace StallRec

// end of file.
