// a per-frame compositor trace. the frame path writes a record into a
// single-producer ring and never touches the uart; the logging process drains it and
// prints summaries.
#include "gfx_trace.h"
#include "desktop.h"
#include "frame_pacer.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/time.h"   // TimeManager::NowUTC for the pointer event stamp

namespace GfxTrace {

volatile bool g_on = false;

namespace {

int g_level = 0;

// the ring
// 1024 records: >4 s at 240 hz for the shell dump; the consumer only needs
// the newest. power of two so the slot is a mask.
constexpr uint32_t RING = 1024;
constexpr uint32_t RING_MASK = RING - 1;

struct FrameRec {
    uint32_t seq;
    uint32_t t_ms;        // frame start, ms since boot
    uint32_t total_us;    // work time, pacer wait excluded
    uint32_t budget_us;   // pacer period, 0 = uncapped
    uint32_t pacer_us;    // how long the pacer made us wait
    uint32_t step_us[PH_COUNT];
    uint32_t kls_us;
    uint32_t desched_us;
    uint32_t allocs;
    uint32_t alloc_bytes;
    uint32_t tmiss;
    uint32_t dmgpx;
    uint32_t lat_in_us;
    uint8_t  full;
    uint8_t  late;
};

FrameRec g_ring[RING];
volatile uint32_t g_wr = 0;   // records published (release)
uint32_t g_seq = 0;           // producer only

// frame-path state (producer only)
bool     g_have_frame = false;
uint64_t g_start_ns = 0, g_last_ns = 0;
uint64_t g_pacer_ns = 0;
uint32_t g_step_ns[PH_COUNT];
Phase    g_cur = PH_IN;
Phase    g_stack[8];
int      g_depth = 0;
uint64_t g_kls_ns = 0;
uint32_t g_lat_us = 0;     // worst pointer-event -> frame-start latency this frame
uint64_t g_alloc0 = 0, g_allocb0 = 0;
uint32_t g_tmiss0 = 0;
uint32_t g_budget_ns = 0;
bool     g_late = false;
uint64_t g_busy0 = 0;      // absolute busy-ms baseline (post-pacer)

// heap hot-path counters (monotonic, atomic: the consumer reads them)
uint64_t g_alloc_count = 0;
uint64_t g_alloc_bytes = 0;
uint32_t g_text_miss = 0;

inline void step_add(uint64_t ns) {
    uint32_t us = (uint32_t)(ns / 1000u);
    if (us > 4000000000u) us = 4000000000u;
    g_step_ns[g_cur] += us;
}

}  // namespace

// configuration
void Configure(int level) {
    if (level < 0) level = 0;
    if (level > 2) level = 2;
    g_level = level;
    g_on = level != 0;
    if (g_on) {
        SerialLogger::Log("[gfxtrace] on, level ");
        SerialLogger::LogDec(level);
        SerialLogger::Log(level >= 2 ? " (every frame)\r\n" : " (summary + stalls)\r\n");
    }
}

int Level() { return g_level; }

uint64_t NowUs() { return FramePacer::NowNs() / 1000ull; }

// frame path
void FrameBegin(uint64_t start_ns, uint64_t busy_ms) {
    g_have_frame = true;
    g_busy0 = busy_ms;
    g_start_ns = g_last_ns = start_ns;
    g_pacer_ns = 0;
    for (int i = 0; i < PH_COUNT; i++) g_step_ns[i] = 0;
    g_cur = PH_IN;
    g_depth = 0;
    g_kls_ns = 0;
    g_lat_us = 0;
    g_budget_ns = 0;
    g_late = false;
    g_alloc0 = __atomic_load_n(&g_alloc_count, __ATOMIC_RELAXED);
    g_allocb0 = __atomic_load_n(&g_alloc_bytes, __ATOMIC_RELAXED);
    g_tmiss0 = __atomic_load_n(&g_text_miss, __ATOMIC_RELAXED);
}

void PacerBegin() {
    if (!g_have_frame) return;
    // close the current step here, then ignore the wait entirely.
    uint64_t now = FramePacer::NowNs();
    if (now > g_last_ns) step_add(now - g_last_ns);
}

void PacerEnd(uint64_t busy_ms) {
    if (!g_have_frame) return;
    uint64_t now = FramePacer::NowNs();
    if (now > g_last_ns) g_pacer_ns += now - g_last_ns;
    g_last_ns = now;   // the pacer wait belongs to neither side
    g_busy0 = busy_ms;   // deschedule accounting starts after the pacer
}

void Mark(Phase p) {
    if (!g_have_frame) return;
    uint64_t now = FramePacer::NowNs();
    if (now > g_last_ns) step_add(now - g_last_ns);
    g_last_ns = now;
    g_cur = p;
}

void Enter(Phase p) {
    if (!g_have_frame) return;
    if (g_depth < (int)(sizeof(g_stack) / sizeof(g_stack[0]))) g_stack[g_depth++] = g_cur;
    g_cur = p;
}

void Exit() {
    if (!g_have_frame) return;
    if (g_depth > 0) g_cur = g_stack[--g_depth];
}

void NoteKlsWait(uint64_t ns) {
    g_kls_ns += ns;
    // the wait was the tail of the ambient phase's span: advance the phase
    // clock past it so the step numbers exclude the kls block.
    if (g_have_frame) g_last_ns += ns;
}

void NoteInputEvent(uint64_t event_us) {
    if (!event_us || !g_have_frame) return;
    // how old the delivered pointer motion already is at this point (present):
    // the age of the pointer position the frame shows. kurono.input.latepoll=1
    // moves the device poll from the loop top to right before the render, so
    // this should fall by up to a period.
    uint64_t now_utc = TimeManager::NowUTC().us;
    uint64_t age = now_utc > event_us ? now_utc - event_us : 0;
    if (age > 1000000ull) age = 1000000ull;
    if (age > g_lat_us) g_lat_us = (uint32_t)age;
}

void NoteHeap(size_t bytes) {
    __atomic_add_fetch(&g_alloc_count, 1ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_alloc_bytes, (uint64_t)bytes, __ATOMIC_RELAXED);
}

void NoteTextMiss() {
    __atomic_add_fetch(&g_text_miss, 1u, __ATOMIC_RELAXED);
}

uint64_t HeapAllocCount() { return __atomic_load_n(&g_alloc_count, __ATOMIC_RELAXED); }
uint64_t HeapAllocBytes() { return __atomic_load_n(&g_alloc_bytes, __ATOMIC_RELAXED); }
uint32_t TextMissCount() { return __atomic_load_n(&g_text_miss, __ATOMIC_RELAXED); }

void FrameEnd(uint64_t end_ns, uint64_t busy_ms) {
    if (!g_have_frame) return;
    g_have_frame = false;
    // close the last step (the caller may have gone through Exit already).
    {
        uint64_t now = end_ns;
        if (now < g_last_ns) now = g_last_ns;
        if (now > g_last_ns) step_add(now - g_last_ns);
    }
    uint64_t span_ns = end_ns > g_start_ns ? end_ns - g_start_ns : 0;
    uint64_t work_ns = span_ns > g_pacer_ns ? span_ns - g_pacer_ns : 0;
    uint32_t total_us = (uint32_t)(work_ns / 1000u);
    if (total_us > 4000000000u) total_us = 4000000000u;

    // the descheduled time is wall time minus the timer ticks charged since the pacer
    // ended. the tick is a coarse sampler, so no tick or a tick longer than the frame is
    // reported as unknown.
    uint64_t busy_us = busy_ms > g_busy0 ? (busy_ms - g_busy0) * 1000ull : 0;
    uint32_t kls_us = (uint32_t)(g_kls_ns / 1000u);
    uint32_t desched_us = 0;
    if (busy_us || kls_us) {
        uint64_t on = busy_us < total_us ? busy_us : total_us;
        uint32_t rem = total_us - (uint32_t)on;
        desched_us = rem > kls_us ? rem - kls_us : 0;   // kls is its own column
    }

    FrameRec r = {};
    r.seq = ++g_seq;
    r.t_ms = (uint32_t)(g_start_ns / 1000000ull);
    r.total_us = total_us;
    r.budget_us = g_budget_ns / 1000u;
    r.pacer_us = (uint32_t)(g_pacer_ns / 1000u);
    for (int i = 0; i < PH_COUNT; i++) r.step_us[i] = g_step_ns[i];
    r.kls_us = kls_us;
    r.desched_us = desched_us;
    r.allocs = (uint32_t)(__atomic_load_n(&g_alloc_count, __ATOMIC_RELAXED) - g_alloc0);
    r.alloc_bytes = (uint32_t)(__atomic_load_n(&g_alloc_bytes, __ATOMIC_RELAXED) - g_allocb0);
    r.tmiss = __atomic_load_n(&g_text_miss, __ATOMIC_RELAXED) - g_tmiss0;
    r.lat_in_us = g_lat_us;
    r.late = g_late ? 1 : 0;
    {
        uint64_t area = 0; bool full = false;
        DesktopEnvironment::LastScissorStats(&area, &full);
        if (!Graphics::ScissorEnabled()) { full = true; area = (uint64_t)Graphics::GetWidth() * (uint64_t)Graphics::GetHeight(); }
        if (full) area = (uint64_t)Graphics::GetWidth() * (uint64_t)Graphics::GetHeight();
        r.dmgpx = area > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)area;
        r.full = full ? 1 : 0;
    }
    uint32_t slot = (r.seq - 1) & RING_MASK;
    // the seqlock writes seq=0 while the fields are rewritten, then stores seq=n with release
    // once the record is complete. the reader copies between two acquire loads of seq, so a torn
    // record (old seq, new fields) never passes. this costs one extra store per frame and no clock
    // read.
    FrameRec* d = &g_ring[slot];
    d->seq = 0;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);   // fields stay after seq=0
    d->t_ms = r.t_ms;
    d->total_us = r.total_us;
    d->budget_us = r.budget_us;
    d->pacer_us = r.pacer_us;
    for (int i = 0; i < PH_COUNT; i++) d->step_us[i] = r.step_us[i];
    d->kls_us = r.kls_us;
    d->desched_us = r.desched_us;
    d->allocs = r.allocs;
    d->alloc_bytes = r.alloc_bytes;
    d->tmiss = r.tmiss;
    d->dmgpx = r.dmgpx;
    d->lat_in_us = r.lat_in_us;
    d->full = r.full;
    d->late = r.late;
    __atomic_store_n(&d->seq, r.seq, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wr, r.seq, __ATOMIC_RELEASE);
}

// seqlock read of one ring slot: require seq==expect before and after the copy
// (and in the copied bytes), so the producer's seq=0/rewrite/seq=n window can
// never yield a mix of two frames.
static bool read_rec(uint32_t idx, uint32_t expect, FrameRec& out) {
    const FrameRec* p = &g_ring[idx];
    uint32_t s1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
    if (s1 != expect) return false;
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    FrameRec r;
    __builtin_memcpy(&r, p, sizeof(r));
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    uint32_t s2 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
    if (s2 != s1 || r.seq != s1) return false;
    out = r;
    return true;
}

void NotePacer(uint32_t period_ns, bool late) {
    g_budget_ns = period_ns;
    g_late = late;
}

// consumer
namespace {

// 25 us buckets to 20 ms (same shape as GfxBench), overflow in the last.
constexpr int HB = 800;
constexpr uint32_t HB_US = 25;

uint32_t g_rd = 0;
uint32_t g_win_frames = 0;
uint32_t g_win_t0 = 0;
uint32_t g_hist[HB];
uint64_t g_kls_sum = 0, g_desch_sum = 0, g_heap_sum = 0;
uint32_t g_over = 0, g_stalls = 0;
uint32_t g_dropped = 0;
uint32_t g_win_max = 0;
uint32_t g_win_lat_max = 0;

uint32_t hist_pct(uint32_t pct) {
    if (!g_win_frames) return 0;
    uint64_t want = ((uint64_t)g_win_frames * pct + 99) / 100;
    if (want > g_win_frames) want = g_win_frames;   // tiny windows: no empty tail
    uint64_t run = 0;
    for (int i = 0; i < HB; i++) {
        run += g_hist[i];
        if (run >= want) return (uint32_t)(i + 1) * HB_US;
    }
    return (uint32_t)HB * HB_US;
}

void win_reset(uint32_t now_ms) {
    g_win_frames = 0;
    g_win_t0 = now_ms;
    for (int i = 0; i < HB; i++) g_hist[i] = 0;
    g_kls_sum = g_desch_sum = g_heap_sum = 0;
    g_over = 0;
    g_stalls = 0;
    g_win_max = 0;
    g_win_lat_max = 0;
}

void log_u(const char* k, uint32_t v) {
    SerialLogger::Log(k);
    SerialLogger::LogDec((int)v);
}

void rec_add(const FrameRec& r) {
    g_win_frames++;
    int b = (int)(r.total_us / HB_US);
    if (b >= HB) b = HB - 1;
    g_hist[b]++;
    if (r.total_us > g_win_max) g_win_max = r.total_us;
    if (r.lat_in_us > g_win_lat_max) g_win_lat_max = r.lat_in_us;
    g_kls_sum += r.kls_us;
    g_desch_sum += r.desched_us;
    g_heap_sum += r.alloc_bytes;
    if (r.budget_us && r.total_us > r.budget_us) g_over++;
}

void emit_stall(const FrameRec& r) {
    SerialLogger::Log("[fstall] ");
    log_u("t=", r.t_ms);
    log_u(" seq=", r.seq);
    log_u(" total_us=", r.total_us);
    log_u(" budget_us=", r.budget_us);
    log_u(" in=", r.step_us[PH_IN]);
    log_u(" wm=", r.step_us[PH_WM]);
    log_u(" dmg=", r.step_us[PH_DMG]);
    log_u(" bg=", r.step_us[PH_BG]);
    log_u(" win=", r.step_us[PH_WIN]);
    log_u(" fx=", r.step_us[PH_FX]);
    log_u(" text=", r.step_us[PH_TEXT]);
    log_u(" cur=", r.step_us[PH_CUR]);
    log_u(" present=", r.step_us[PH_PRESENT]);
    log_u(" kls=", r.kls_us);
    log_u(" desched=", r.desched_us);
    log_u(" allocs=", r.allocs);
    log_u(" dmgpx=", r.dmgpx);
    log_u(" lat_in_us=", r.lat_in_us);
    SerialLogger::Log("\r\n");
}

void emit_frame(const FrameRec& r) {
    SerialLogger::Log("[fr] ");
    log_u("seq=", r.seq);
    log_u(" t=", r.t_ms);
    log_u(" total=", r.total_us);
    log_u(" budget=", r.budget_us);
    log_u(" pacer=", r.pacer_us);
    log_u(" in=", r.step_us[PH_IN]);
    log_u(" wm=", r.step_us[PH_WM]);
    log_u(" dmg=", r.step_us[PH_DMG]);
    log_u(" bg=", r.step_us[PH_BG]);
    log_u(" win=", r.step_us[PH_WIN]);
    log_u(" fx=", r.step_us[PH_FX]);
    log_u(" text=", r.step_us[PH_TEXT]);
    log_u(" cur=", r.step_us[PH_CUR]);
    log_u(" present=", r.step_us[PH_PRESENT]);
    log_u(" kls=", r.kls_us);
    log_u(" desched=", r.desched_us);
    log_u(" allocs=", r.allocs);
    log_u(" bytes=", r.alloc_bytes);
    log_u(" tmiss=", r.tmiss);
    log_u(" dmgpx=", r.dmgpx);
    log_u(" full=", (uint32_t)r.full);
    log_u(" late=", (uint32_t)r.late);
    log_u(" lat=", r.lat_in_us);
    SerialLogger::Log("\r\n");
}

void emit_summary(uint32_t now_ms) {
    uint32_t span = now_ms - g_win_t0;
    uint32_t n = g_win_frames ? g_win_frames : 1;
    SerialLogger::Log("[ftrace] ");
    log_u("t=", now_ms);
    log_u(" n=", g_win_frames);
    log_u(" fps=", span ? (uint32_t)(((uint64_t)g_win_frames * 1000u + span / 2) / span) : 0);
    log_u(" p50=", hist_pct(50));
    log_u(" p99=", hist_pct(99));
    log_u(" p99.9=", hist_pct(999));
    log_u(" max=", g_win_max);
    log_u(" over=", g_over);
    log_u(" kls_us=", (uint32_t)(g_kls_sum / n));
    log_u(" sched_us=", (uint32_t)(g_desch_sum / n));
    log_u(" heap=", (uint32_t)(g_heap_sum / n));
    log_u(" lat_in_max_us=", g_win_lat_max);
    if (g_dropped) log_u(" dropped=", g_dropped);
    SerialLogger::Log("\r\n");
}

}  // namespace

void Dump() {
    if (!g_on) return;
    uint32_t now_ms = Timer::GetRealMs();
    uint32_t w = __atomic_load_n(&g_wr, __ATOMIC_ACQUIRE);
    if (w - g_rd >= RING) {
        // the dumper fell behind and the ring wrapped: skip the lost records
        // rather than read a slot the producer is rewriting.
        g_dropped += w - g_rd - RING;
        g_rd = w;
    }
    for (; g_rd != w; g_rd++) {
        FrameRec r;
        if (!read_rec(g_rd & RING_MASK, g_rd + 1, r)) continue;   // seqlock: rewritten slot
        rec_add(r);
        if (r.budget_us && r.total_us > r.budget_us && g_stalls < 50) {
            g_stalls++;
            emit_stall(r);
        }
        if (g_level >= 2) emit_frame(r);
    }
    if (!g_win_t0) { g_win_t0 = now_ms; return; }
    if (now_ms - g_win_t0 < 1000u) return;
    if (g_win_frames) emit_summary(now_ms);
    g_dropped = 0;
    win_reset(now_ms);
}

// shell dump
namespace {
struct Buf {
    char* d; int cap; int n;
    void s(const char* p) { while (p && *p && n < cap - 1) d[n++] = *p++; d[n] = 0; }
    void u(uint32_t v) {
        char t[12]; int k = 0;
        if (!v) t[k++] = '0';
        while (v && k < 11) { t[k++] = (char)('0' + v % 10); v /= 10; }
        while (k > 0 && n < cap - 1) d[n++] = t[--k];
        d[n] = 0;
    }
    void sp() { if (n < cap - 1) d[n++] = ' '; d[n] = 0; }
};
}

int DumpLast(char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    Buf b{ out, cap, 0 };
    b.s("gfxtrace level=");
    b.u((uint32_t)g_level);
    if (!g_level) { b.s(" (off: boot with kurono.gfxtrace=1)\n"); return b.n; }
    uint32_t w = __atomic_load_n(&g_wr, __ATOMIC_ACQUIRE);
    uint32_t have = w > RING ? RING : w;
    b.s(" frames=");
    b.u(w);
    b.s(" last ");
    b.u(have);
    b.s(":\n");
    constexpr int SHOW = 48;
    uint32_t first = have > SHOW ? have - SHOW : 0;
    for (uint32_t i = first; i < have; i++) {
        uint32_t seq = w - have + i + 1;
        FrameRec r;
        if (!read_rec((seq - 1) & RING_MASK, seq, r)) continue;   // overwritten
        b.s("  #"); b.u(r.seq);
        b.s(" t="); b.u(r.t_ms);
        b.s(" tot="); b.u(r.total_us);
        b.s(" bud="); b.u(r.budget_us);
        b.s(" in="); b.u(r.step_us[PH_IN]);
        b.s(" wm="); b.u(r.step_us[PH_WM]);
        b.s(" dmg="); b.u(r.step_us[PH_DMG]);
        b.s(" bg="); b.u(r.step_us[PH_BG]);
        b.s(" win="); b.u(r.step_us[PH_WIN]);
        b.s(" fx="); b.u(r.step_us[PH_FX]);
        b.s(" txt="); b.u(r.step_us[PH_TEXT]);
        b.s(" cur="); b.u(r.step_us[PH_CUR]);
        b.s(" pres="); b.u(r.step_us[PH_PRESENT]);
        b.s(" kls="); b.u(r.kls_us);
        b.s(" dsch="); b.u(r.desched_us);
        b.s(" al="); b.u(r.allocs);
        b.s(" dpx="); b.u(r.dmgpx);
        b.s(" lat="); b.u(r.lat_in_us);
        b.s("\n");
        if (b.n >= cap - 120) break;
    }
    // histogram + averages over the whole ring (100 us buckets, 12.8 ms).
    uint32_t h[128] = {};
    uint32_t n = 0, over = 0, max = 0;
    uint64_t sums[PH_COUNT] = {};
    uint64_t kls = 0, dsch = 0, allocs = 0, bytes = 0;
    for (uint32_t i = 0; i < have; i++) {
        uint32_t seq = w - have + i + 1;
        FrameRec r;
        if (!read_rec((seq - 1) & RING_MASK, seq, r)) continue;
        n++;
        int k = (int)(r.total_us / 100u);
        if (k >= 128) k = 127;
        h[k]++;
        if (r.total_us > max) max = r.total_us;
        if (r.budget_us && r.total_us > r.budget_us) over++;
        for (int p = 0; p < PH_COUNT; p++) sums[p] += r.step_us[p];
        kls += r.kls_us; dsch += r.desched_us; allocs += r.allocs; bytes += r.alloc_bytes;
    }
    if (n) {
        auto pct = [&](uint32_t p) -> uint32_t {
            uint64_t want = ((uint64_t)n * p + 99) / 100, run = 0;
            if (want > n) want = n;
            for (int i = 0; i < 128; i++) { run += h[i]; if (run >= want) return (uint32_t)(i + 1) * 100u; }
            return 128u * 100u;
        };
        b.s("hist n="); b.u(n);
        b.s(" p50="); b.u(pct(50));
        b.s(" p99="); b.u(pct(99));
        b.s(" p99.9="); b.u(pct(999));
        b.s(" max="); b.u(max);
        b.s(" over="); b.u(over);
        b.s(" (us)\navg in="); b.u((uint32_t)(sums[PH_IN] / n));
        b.s(" wm="); b.u((uint32_t)(sums[PH_WM] / n));
        b.s(" dmg="); b.u((uint32_t)(sums[PH_DMG] / n));
        b.s(" bg="); b.u((uint32_t)(sums[PH_BG] / n));
        b.s(" win="); b.u((uint32_t)(sums[PH_WIN] / n));
        b.s(" fx="); b.u((uint32_t)(sums[PH_FX] / n));
        b.s(" txt="); b.u((uint32_t)(sums[PH_TEXT] / n));
        b.s(" cur="); b.u((uint32_t)(sums[PH_CUR] / n));
        b.s(" pres="); b.u((uint32_t)(sums[PH_PRESENT] / n));
        b.s(" kls="); b.u((uint32_t)(kls / n));
        b.s(" dsch="); b.u((uint32_t)(dsch / n));
        b.s(" allocs="); b.u((uint32_t)(allocs / n));
        b.s(" bytes="); b.u((uint32_t)(bytes / n));
        b.s("\n");
    }
    return b.n;
}

}  // namespace GfxTrace

// end of file.
