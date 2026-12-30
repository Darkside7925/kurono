#include "kmemx.h"
#include "kmemx_pool.h"
#include "pmm.h"
#include "../proc/scheduler.h"
#include "../drivers/serial.h"
#include "../drivers/graphics.h"
#include "../drivers/timer.h"     // wall-clock telemetry cadence


namespace KMemX {

namespace {
bool g_proc_started = false;
bool g_idle_scan = true;   // kinit-driven scan (kurono.kmxidle=0 disables)

// per-tick page budget by pressure. green is gentle (compress only the oldest),
// red/critical push the 16-page batch.
int budget_for_pressure(Pressure p) {
    // the compression budget per 10 ms tick. while memory is plentiful the budget is zero
    // so the engine does no scanning; under pressure it is large enough to outrun an allocator.
    switch (p) {
        case PRESS_GREEN:    return 0;      // no work when memory is plentiful
        case PRESS_YELLOW:   return 512;    // ~5% cpu, headroom before it is urgent
        case PRESS_ORANGE:   return 1024;   // ~10% cpu
        case PRESS_RED:      return 2048;   // ~20% cpu, memory over frames
        case PRESS_CRITICAL: return 2048;   // emergency - full batch every tick
    }
    return 0;
}

// is the compositor mid-frame / about to render? a non-destructive peek at the
// dirty counter (we must NOT consume it - that is the gui loop's job). if there
// is pending visual work, kmemx steps aside this tick.
inline bool compositor_busy() {
    return Graphics::UIDirtyCount() > 0;
}

// a latency instrument for the compression worker. it tracks the worst gap between
// ticks and how many gaps pass a threshold, because the average hid short stalls.
static inline uint64_t kx_rdtsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t g_gap_max = 0;      // worst inter-tick gap, cycles
static uint64_t g_gap_sum = 0;
static uint32_t g_gap_n   = 0;
static uint32_t g_gap_over = 0;     // gaps > ~15ms at 2.9GHz

// periodic telemetry printed to serial: pool occupancy, compression ratio, fault-path
// latency and frames in use. one line per interval, with no floating point.
void log_stats(uint32_t tick) {
    const Stats& s = GetStats();
    uint64_t pool_total = KMemXPool::TotalBytes();
    uint64_t used_mb = (PMM::GetUsedFrames() * 4096ULL) / (1024 * 1024);
    uint64_t free_mb = (PMM::GetFreeFrames() * 4096ULL) / (1024 * 1024);
    uint64_t mean_ns = s.pages_out ? (s.ns_decompress_sum / s.pages_out) : 0;

    // prints the raw tick count rather than a divided rate, so small scheduler delays are
    // visible. the worker sleeps 10 ms under pressure and 50 ms while green.
    SerialLogger::Log("[kxjit] gapmax_kcyc=");
    SerialLogger::LogDec((int)(g_gap_max / 1000));
    SerialLogger::Log(" gapmean_kcyc=");
    SerialLogger::LogDec((int)(g_gap_n ? (g_gap_sum / g_gap_n / 1000) : 0));
    SerialLogger::Log(" over15ms=");
    SerialLogger::LogDec((int)g_gap_over);
    SerialLogger::Log(" samples=");
    SerialLogger::LogDec((int)g_gap_n);
    // starvation-valve telemetry: did the user-task donation fire, and did it
    // hand a slice over? a persisting stall with donate_ok=0 means the >50ms
    // trigger never tripped, which is a different bug from "donated and it did
    // not help".
    {
        uint64_t dc = 0, dok = 0, dnone = 0;
        Scheduler::GetDonateStats(&dc, &dok, &dnone);
        SerialLogger::Log(" donate=");
        SerialLogger::LogDec((int)dc);
        SerialLogger::Log("/ok=");
        SerialLogger::LogDec((int)dok);
        SerialLogger::Log("/gated=");
        SerialLogger::LogDec((int)dnone);
    }
    SerialLogger::Log("\r\n");

    SerialLogger::Log("[kmxstat] tick=");
    SerialLogger::LogDec((int)tick);
    SerialLogger::Log(" live=");
    SerialLogger::LogDec((int)s.live_pages);
    SerialLogger::Log(" poolkb=");
    SerialLogger::LogDec((int)(s.pool_used / 1024));
    SerialLogger::Log("/");
    SerialLogger::LogDec((int)(pool_total / 1024));
    SerialLogger::Log(" ratiox100=");
    SerialLogger::LogDec(RatioX100());
    SerialLogger::Log(" in=");
    SerialLogger::LogDec((int)s.pages_in);
    SerialLogger::Log(" out=");
    SerialLogger::LogDec((int)s.pages_out);
    SerialLogger::Log(" flt=");
    SerialLogger::LogDec((int)s.faults_served);
    SerialLogger::Log(" raw=");
    SerialLogger::LogDec((int)s.compress_fail);
    SerialLogger::Log(" dedup=");
    SerialLogger::LogDec((int)s.dedup_saved);
    SerialLogger::Log(" dns_min/mean/max=");
    SerialLogger::LogDec((int)s.ns_decompress_min);
    SerialLogger::Log("/");
    SerialLogger::LogDec((int)mean_ns);
    SerialLogger::Log("/");
    SerialLogger::LogDec((int)s.ns_decompress_max);
    SerialLogger::Log(" over10us=");
    SerialLogger::LogDec((int)s.decomp_over_10us);
    SerialLogger::Log(" press=");
    SerialLogger::Log(PressureName(CurrentPressure()));
    SerialLogger::Log(" pmm_used_mb=");
    SerialLogger::LogDec((int)used_mb);
    SerialLogger::Log(" pmm_free_mb=");
    SerialLogger::LogDec((int)free_mb);
    SerialLogger::Log("\r\n");
}

[[noreturn]] void kmemx_process_entry() {
    SerialLogger::Log("[KMemX] compression engine process online\r\n");
    uint32_t tick = 0;
    for (;;) {
        // 10ms cadence under pressure (the spec's scan interval); 50ms while the
        // machine is green, where the tick has nothing to do but read pressure,
        // so an idle boot costs almost no wakeups. the transition is one tick of
        // latency at most.
        Scheduler::SleepMs((IsEnabled() && CurrentPressure() != PRESS_GREEN) ? 10 : 50);
        tick++;
        {
            // sample the gap this tick actually took. skip the first sample
            // (no previous timestamp) and any absurd one from a clock reset.
            //
            static uint64_t s_last = 0;
            uint64_t now = kx_rdtsc();
            if (s_last) {
                uint64_t gap = now - s_last;
                if (gap < (1ULL << 40)) {
                    if (gap > g_gap_max) g_gap_max = gap;
                    g_gap_sum += gap;
                    g_gap_n++;
                    if (gap > 43000000ULL) g_gap_over++;   // ~15ms @2.9GHz
                }
            }
            s_last = now;
        }

        // emit telemetry before the early exits, so a disabled engine or busy compositor still
        // reports. while the pool holds chunks it also reports about every five seconds of wall time.
        {
            static uint32_t s_last_log_ms = 0;
            uint32_t now_ms = Timer::GetRealMs();
            bool busy_pool = KMemXPool::TotalBytes() > 0 || CurrentPressure() >= PRESS_YELLOW;
            if (tick == 50 || (tick % 500) == 0 ||
                (busy_pool && (uint32_t)(now_ms - s_last_log_ms) >= 5000u)) {
                log_stats(tick);
                s_last_log_ms = now_ms;
            }
        }

        if (!IsEnabled()) {
            // disabled -> idle, no scanning. still let the pool policy hand
            // back any chunk that drained after the engine went off.
            if (KMemXPool::TotalBytes() > 0 && (tick % 100) == 0) MaintainPool(CurrentPressure());
            continue;
        }

        // (1) refresh pressure from live free ram.
        Pressure p = UpdatePressure();

        // adaptive pool: grow under pressure, shrink after it clears, reclaim
        // orphans.
        MaintainPool(p);

        // no work at all while memory is plentiful: MaintainPool above still
        // shrinks empty chunks / reclaims orphans, but there is no aging, no
        // compression and no dedup at green, so an idle boot is free.
        if (p == PRESS_GREEN) continue;

        // (3) never compete with a render: if frames are pending, skip this tick.
        // under orange and worse memory matters more than a frame, so we proceed.
        //
        if (compositor_busy() && p == PRESS_YELLOW) continue;

        // (2)+(4) acquire the token budget and scan+compress up to it. the scan
        // itself is bounded (it ages a multiple of the budget, then stops), so a
        // single tick is a few microseconds of work.
        int budget = budget_for_pressure(p);
        ScanAndCompress(budget);

        // (5) low-priority dedup: every ~2s (200 ticks), one bounded pass. runs
        // last so it only uses spare cycles.
        if ((tick % 200) == 0) {
            DedupPass(8);
        }
    }
}
}  // namespace

int TokenBudget() { return budget_for_pressure(CurrentPressure()); }

void SetIdleScan(bool on) { g_idle_scan = on; }
bool IdleScanEnabled()    { return g_idle_scan; }

// a bounded scan driven from the bsp syscall exit, with fallbacks from kinit and
// the log worker. it is throttled to about 4 hz, because the dedicated worker can
// starve under firefox.
void BackgroundTick() {
    if (!g_idle_scan || !IsInitialized() || !IsEnabled()) return;
    static uint32_t s_last_tick_ms = 0;
    uint32_t now = Timer::GetRealMs();
    if ((uint32_t)(now - s_last_tick_ms) < 40u) return;   // ~25hz, only under pressure
    s_last_tick_ms = now;
    Pressure p = UpdatePressure();
    MaintainPool(p);
    if (p == PRESS_GREEN) return;   // no work when memory is plentiful
    int budget;
    switch (p) {
        case PRESS_YELLOW:   budget = 1024; break;
        case PRESS_ORANGE:   budget = 2048; break;
        case PRESS_RED:      budget = 4096; break;
        case PRESS_CRITICAL: budget = 4096; break;
        default:             budget = 0; break;
    }

    // one status line every 10s of wall time, independent of how often the
    // worker gets a slice: live pages, pool occupancy, ratio and the pmm free
    // figure are the whole measurement. log before the scan so a slow pass
    // cannot hide the trend.
    static uint32_t s_last_bg_log = 0;
    if ((uint32_t)(now - s_last_bg_log) >= 10000u) {
        s_last_bg_log = now;
        const Stats& s = GetStats();
        SerialLogger::Log("[kmxbg] live=");
        SerialLogger::LogDec((int)s.live_pages);
        SerialLogger::Log(" poolkb=");
        SerialLogger::LogDec((int)(s.pool_used / 1024));
        SerialLogger::Log("/");
        SerialLogger::LogDec((int)(KMemXPool::TotalBytes() / 1024));
        SerialLogger::Log(" ratiox100=");
        SerialLogger::LogDec(RatioX100());
        SerialLogger::Log(" saved_kb=");
        SerialLogger::LogDec((int)(s.bytes_saved / 1024));
        SerialLogger::Log(" in=");
        SerialLogger::LogDec((int)s.pages_in);
        SerialLogger::Log(" out=");
        SerialLogger::LogDec((int)s.pages_out);
        SerialLogger::Log(" flt=");
        SerialLogger::LogDec((int)s.faults_served);
        SerialLogger::Log(" press=");
        SerialLogger::Log(PressureName(p));
        SerialLogger::Log(" pmm_free_mb=");
        SerialLogger::LogDec((int)((PMM::GetFreeFrames() * 4096ULL) / (1024 * 1024)));
        SerialLogger::Log("\r\n");
    }

    ScanAndCompress(budget);
}

bool ProcessRunning() { return g_proc_started; }

bool StartProcess() {
    if (g_proc_started) return true;
    if (!IsInitialized()) return false;
    // high kernel-process priority but below the realtime scheduler heartbeat so
    // it never preempts the timebase; a modest stack (it does no deep recursion).
    //
    Process* p = Scheduler::SpawnKernelProcess("kmemx", kmemx_process_entry,
                                               PRIO_HIGH, 128, 4096);
    if (!p) {
        SerialLogger::Log("[KMemX] WARN: could not spawn compression process\r\n");
        return false;
    }
    g_proc_started = true;
    return true;
}

}  // namespace KMemX

// end of file.
