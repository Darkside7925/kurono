#include "stress.h"
#include "scheduler.h"
#include "smp.h"
#include "lockcheck.h"
#include "../drivers/timer.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"

// see stress.h
extern uint32_t nvme_io_inflight();
extern volatile bool g_lock_race;    // lockcheck.cpp: the lock hooks call Point

namespace Stress {
volatile bool g_race = false, g_warp = false;
namespace {
struct alignas(64) Row { uint64_t x; bool tick; };
Row g_row[SMP_MAX_CPUS];
uint64_t g_seed = 0, g_want_free = 0, g_want_low = 0;
uint32_t g_after = 8, g_step = 0;
bool g_want_race = false, g_want_warp = false;
// the meeting of all cpus for one jump
volatile uint8_t  g_idle[SMP_MAX_CPUS];
volatile uint64_t g_round = 0, g_came[SMP_MAX_CPUS], g_verdict = 0, g_add = 0;
volatile uint32_t g_in = 0, g_out = 0;
volatile uint64_t g_jumps = 0, g_jumped_ms = 0, g_called_off = 0, g_no_disk = 0, g_no_cpu = 0, g_no_time = 0;

inline uint64_t tsc() { uint32_t a, d; __asm__ volatile("rdtsc" : "=a"(a), "=d"(d)); return ((uint64_t)d << 32) | a; }
void add_tsc(uint64_t v) {
    uint32_t a, d;
    __asm__ volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(0x3Bu));
    v += ((uint64_t)d << 32) | a;
    __asm__ volatile("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(0x3Bu));
}
bool flag(const char* c, const char* key, uint64_t* out) {
    for (; c && *c; c++) {
        int i = 0;
        while (key[i] && c[i] == key[i]) i++;
        if (key[i]) continue;
        uint64_t v = 0;
        for (c += i; *c >= '0' && *c <= '9'; c++) v = v * 10 + (uint64_t)(*c - '0');
        *out = v;
        return true;
    }
    return false;
}
void num(const char* t, uint64_t v) { SerialLogger::Log(t); SerialLogger::LogDec((uint32_t)v); }

void entry() {
    Scheduler::SleepMs(g_after * 1000u);
    if (g_want_low) {       // all of it below 4 gb, then so much back
        const uint64_t keep = g_want_low << 8;
        uint64_t* back = (uint64_t*)PMM::AllocBytes(keep * 8 + 4096), n = 0, got = 0;
        for (uint64_t f; back && (f = PMM::AllocContiguousBelow(1, 1ull << 32)) != 0; got++) {
            back[n++ % keep] = f;
            if ((got & 255) == 255) Scheduler::SleepMs(1);
        }
        for (uint64_t i = 0; back && i < keep && i < n; i++) PMM::FreeFrame(back[i]);
        num("[stress] below 4 gb: taken mb=", got >> 8); num(" given back mb=", g_want_low); SerialLogger::Log("\r\n");
    }
    if (g_want_free) {
        uint64_t got = 0;
        while (PMM::GetFreeMemory() > (g_want_free << 20)) {
            if (!PMM::AllocFrame()) break;
            if ((++got & 255) == 0) Scheduler::SleepMs(1);
        }
        num("[stress] ram: taken mb=", got >> 8); num(" free mb=", PMM::GetFreeMemory() >> 20); SerialLogger::Log("\r\n");
    }
    if (g_want_race) {
        g_race = true; g_lock_race = true; g_lockcheck_on = true;
        num("[stress] random waits on, seed=", g_seed); SerialLogger::Log("\r\n");
    }
    if (g_want_warp) { g_warp = true; SerialLogger::Log("[stress] the clock jumps while nothing runs\r\n"); }
    for (;;) {
        Scheduler::SleepMs(g_jumps ? 600000 : 10000);
        if (!g_want_warp) continue;
        num("[stress] uptime s=", Timer::GetRealMs64() / 1000); num(" jumps=", g_jumps); num(" jumped s=", g_jumped_ms / 1000);
        num(" called off=", g_called_off);
        num(" refused: disk=", g_no_disk); num(" a cpu works=", g_no_cpu); num(" something is due=", g_no_time); SerialLogger::Log("\r\n");
    }
}
}   // namespace

void EarlyInit(const char* cmdline) {
    uint64_t v;
    if (NVMe::IsQemu() && flag(cmdline, "kurono.stress.uptime=", &v)) {
        Timer::StartAt(v * 1000ull);
        num("[stress] the clock starts at s=", v); SerialLogger::Log("\r\n");
    }
}

void Init(const char* cmdline) {
    if (!NVMe::IsQemu()) return;
    uint64_t v;
    if (flag(cmdline, "kurono.stress.after=", &v)) g_after = (uint32_t)v;
    if (flag(cmdline, "kurono.stress.race=", &g_seed)) g_want_race = true;
    if (flag(cmdline, "kurono.stress.warp=", &v) && v && Scheduler::SchedV2() && Timer::TscClock()) { g_want_warp = true; g_step = v > 900 ? 900 : (uint32_t)v; }
    flag(cmdline, "kurono.stress.free=", &g_want_free);
    flag(cmdline, "kurono.stress.low=", &g_want_low);
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++) g_row[c].x = (g_seed + 1) * 0x9E3779B97F4A7C15ull ^ ((uint64_t)(c + 1) * 0xD1342543DE82EF95ull);
    if (g_want_race || g_want_warp || g_want_free || g_want_low)
        Scheduler::SpawnKernelProcess("stress", entry, PRIO_LOW, 64, 256);
}

uint32_t Rand() {
    const uint32_t c = SMP::CpuIndex();
    if (c >= SMP_MAX_CPUS) return 0;
    uint64_t x = g_row[c].x;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    g_row[c].x = x;
    return (uint32_t)(x >> 24);
}

void Point() {
    const uint32_t c = SMP::CpuIndex();
    if (c >= SMP_MAX_CPUS) return;
    if (!g_row[c].tick) {      // program cpus look for another thread every ms, not every 10
        g_row[c].tick = true;
        if (c && !Scheduler::IsServiceCpu(c)) SMP::SetLapicTickHz(1000);
    }
    const uint32_t r = Rand();
    uint32_t us = 0;
    if ((r & 63) == 0) us = 1 + (r >> 8) % 15;
    if ((r & 8191) == 1) us = 40 + (r >> 14) % 400;
    if (!us) return;
    const uint64_t end = tsc() + Timer::TscPerMs() * us / 1000;
    while (tsc() < end) __asm__ volatile("pause");
}

void Idle(uint32_t cpu, bool on) { if (cpu < SMP_MAX_CPUS) __atomic_store_n(&g_idle[cpu], (uint8_t)on, __ATOMIC_SEQ_CST); }

// every cpu steps its own clock while all of them stand here, so no one ever sees two times
void WarpIpi() {
    const uint32_t c = SMP::CpuIndex();
    const uint64_t r = __atomic_load_n(&g_round, __ATOMIC_ACQUIRE);
    if (!r || c >= SMP_MAX_CPUS || g_came[c] == r) return;
    g_came[c] = r;
    __atomic_add_fetch(&g_in, 1u, __ATOMIC_ACQ_REL);
    uint64_t v;
    while ((v = __atomic_load_n(&g_verdict, __ATOMIC_ACQUIRE)) >> 1 != r) __asm__ volatile("pause");
    if (v & 1) add_tsc(g_add);
    __atomic_add_fetch(&g_out, 1u, __ATOMIC_ACQ_REL);
}

void TryWarp() {
    const uint32_t n = SMP::OnlineCount();
    if (nvme_io_inflight()) { g_no_disk++; return; }
    // the others are often done within the next moments: a halt here would cost a whole tick
    const uint64_t wait = tsc() + Timer::TscPerMs() / 5;
    for (uint32_t c = 1; c < n; ) {
        if (g_idle[c] || SMP::DebugIdle(c)) { c++; continue; }
        if (tsc() > wait) { g_no_cpu++; return; }
        __asm__ volatile("pause");
        c = 1;
    }
    const uint64_t now = Timer::GetRealMs64(), due = Scheduler::NextDue();
    uint64_t ms = due > now ? due - now : 0;
    if (g_step > 1 && ms < g_step) ms = g_step;
    if (!ms) { g_no_time++; return; }
    if (ms > 900) ms = 900;                  // a tick counts at most a second
    static uint64_t s_round = 0;
    g_in = 0; g_out = 0; g_add = ms * Timer::TscPerMs();
    const uint64_t r = ++s_round;
    __atomic_store_n(&g_round, r, __ATOMIC_SEQ_CST);
    for (uint32_t c = 1; c < n; c++) SMP::SendIpi(c, 0x42);
    const uint64_t end = tsc() + Timer::TscPerMs() * 2;
    while (__atomic_load_n(&g_in, __ATOMIC_ACQUIRE) < n - 1 && tsc() < end) __asm__ volatile("pause");
    bool go = __atomic_load_n(&g_in, __ATOMIC_ACQUIRE) == n - 1 && !nvme_io_inflight();
    // cut the round off from who comes late, then see again who is in it
    __atomic_store_n(&g_round, 0ull, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_verdict, (r << 1) | (go ? 1u : 0u), __ATOMIC_SEQ_CST);
    if (go) { add_tsc(g_add); g_jumps++; g_jumped_ms += ms; } else g_called_off++;
    while (__atomic_load_n(&g_out, __ATOMIC_ACQUIRE) < __atomic_load_n(&g_in, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
}
}   // namespace Stress
