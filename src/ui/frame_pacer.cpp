#include "frame_pacer.h"
#include "frame_pacer_policy.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"
#include "../drivers/cpu_detect.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../system/ui_config.h"
#include "../proc/scheduler.h"   // Scheduler::NowMs: the one pre-tsc clock epoch

// this pacer uses exact nanoseconds on a fixed grid, so a late frame does not push later
// ones back; a whole-millisecond budget would re-arm each frame with uneven cadence.

namespace FramePacer {

namespace {

FramePacerPolicy::Pacer g_pacer;

uint32_t g_panel_mhz = 0;
const char* g_panel_src = "default";
uint32_t g_cmdline_hz = 0;
uint32_t g_mode = 0;          // 0 auto, else fixed
bool     g_vsync = true;
uint32_t g_saver_cap = 0;     // battery saver session cap, 0 = off
uint32_t g_asked_cap = 0;     // what the pacer was last built for

uint64_t g_tsc_hz = 0;
int64_t  g_tsc_off_ns = 0;   // one-time anchor to the ms clock (see NowNs)
// 0 = no anchor yet, 1 = one cpu is computing it, 2 = g_tsc_off_ns valid. the anchor is
// published once by whichever cpu calls NowNs first and must be released before ready,
// or a second cpu gets raw tsc-ns with a stale 0 offset, a 1271 s step.
volatile uint32_t g_anchor_state = 0;

// the pacing experiments (kurono.pace.hold/spin/vsync/pacetrace).
bool g_hold = false;
bool g_spin = false;
bool g_vsync_lock = false;
bool g_pace_trace = false;

volatile uint64_t g_last_vblank_ns = 0;
volatile uint32_t g_vblank_seq = 0;

// [pace] window: the real deficit (how far over budget the work really is) and
// the wake lateness, so a rate the machine cannot hold is visible instead of
// silently hidden by a step-down.
uint32_t g_pw_t0 = 0;          // window start, ms (0 = not started)
uint32_t g_pw_frames = 0, g_pw_over = 0, g_pw_late = 0, g_pw_vb = 0, g_pw_vb0 = 0;
uint64_t g_pw_cost_sum = 0, g_pw_cost_max = 0;
uint64_t g_pw_late_sum = 0, g_pw_late_max = 0;

uint32_t panel_hz_rounded() {
    return g_panel_mhz ? (g_panel_mhz + 500) / 1000 : 0;
}

// the highest refresh any lit output actually shows. a rate above it is
// wasted: the pipe drops every extra frame. 0 when no output reports one.
//
uint32_t max_output_hz() {
    uint32_t mhz = Outputs::MaxRefreshMilliHz();
    // single-output boots have no registered output (the firmware framebuffer
    // is drawn directly): the lit primary is the panel that rate detection
    // measured. with outputs registered this never overrides their ceiling.
    if (!mhz && Outputs::Connected() == 0) mhz = panel_hz_rounded() * 1000u;
    return mhz ? (mhz + 500) / 1000 : 0;
}

// what the config asks for before the output ceiling is applied.
uint32_t requested_cap() {
    if (!g_vsync) return 360;                     // old "vsync off" behaviour
    uint32_t want = g_cmdline_hz ? g_cmdline_hz : g_mode;
    if (want == 0) {
        // auto: the panel rate, snapped down so a 239.96 or 143.98 hz panel
        // lands on 240 / 144 (rounded first), and a 59.94 one on 60.
        uint32_t p = panel_hz_rounded();
        if (g_pacer.Even()) return p ? p : 60;   // the panel's own rate
        return FramePacerPolicy::Pacer::SnapDown(p ? p : 60);
    }
    if (want < 60) want = 60;
    if (want > 360) want = 360;
    return want;
}

uint32_t compute_cap() {
    uint32_t want = requested_cap();
    // the battery saver's session cap sits on top of the configured rate; the
    // pacer floor is 60, so the agreed 60 Hz is a real cap on a faster panel.
    //
    if (g_saver_cap && want > g_saver_cap) want = g_saver_cap;
    uint32_t maxout = max_output_hz();
    if (maxout && want > maxout) want = maxout;
    if (want < 60) want = 60;
    return want;
}

void apply_rate(const char* why) {
    uint32_t hz = g_pacer.CurrentHz();
    Graphics::SetTargetFPS(hz);   // keeps GetTargetFPS() readers (settings, hud) in step
    SerialLogger::Log("[hz] rate ");
    SerialLogger::LogDec((int)hz);
    SerialLogger::Log(" cap=");
    SerialLogger::LogDec((int)g_pacer.CapHz());
    SerialLogger::Log(" panel=");
    SerialLogger::LogDec((int)panel_hz_rounded());
    SerialLogger::Log("(");
    SerialLogger::Log(g_panel_src);
    SerialLogger::Log(") out=");
    SerialLogger::LogDec((int)max_output_hz());
    SerialLogger::Log(" mode=");
    if (g_cmdline_hz) { SerialLogger::Log("cmdline:"); SerialLogger::LogDec((int)g_cmdline_hz); }
    else if (g_mode) { SerialLogger::Log("fixed:"); SerialLogger::LogDec((int)g_mode); }
    else SerialLogger::Log("auto");
    SerialLogger::Log(" (");
    SerialLogger::Log(why);
    SerialLogger::Log(")\r\n");
}

void rebuild_ladder(const char* why) {
    g_pacer.SetBase(max_output_hz());   // the even rates divide this
    g_asked_cap = compute_cap();
    g_pacer.Rebuild(g_asked_cap, 0);
    apply_rate(why);
}

void log_decision(FramePacerPolicy::Action act) {
    if (act == FramePacerPolicy::ACT_DOWN) {
        SerialLogger::Log("[hz] step down ");
        SerialLogger::LogDec((int)g_pacer.LastFromHz());
        SerialLogger::Log(" -> ");
        SerialLogger::LogDec((int)g_pacer.LastToHz());
        SerialLogger::Log(" miss_pct=");
        SerialLogger::LogDec((int)g_pacer.LastMissPct());
        SerialLogger::Log(" cost_us=");
        SerialLogger::LogDec((int)(g_pacer.LastCostNs() / 1000));
        SerialLogger::Log(" late_max_us=");
        SerialLogger::LogDec((int)(g_pacer.LastLateNs() / 1000));
        SerialLogger::Log("\r\n");
    } else if (act == FramePacerPolicy::ACT_UP) {
        SerialLogger::Log("[hz] step up ");
        SerialLogger::LogDec((int)g_pacer.LastFromHz());
        SerialLogger::Log(" -> ");
        SerialLogger::LogDec((int)g_pacer.LastToHz());
        SerialLogger::Log(" cost_us=");
        SerialLogger::LogDec((int)(g_pacer.LastCostNs() / 1000));
        SerialLogger::Log(" miss_pct=");
        SerialLogger::LogDec((int)g_pacer.LastMissPct());
        SerialLogger::Log("\r\n");
    }
    Graphics::SetTargetFPS(g_pacer.CurrentHz());
}

}  // namespace

void SetPanelMilliHz(uint32_t mhz, const char* source) {
    g_panel_mhz = mhz;
    g_panel_src = source ? source : "?";
    SerialLogger::Log("[hz] panel refresh ");
    SerialLogger::LogDec((int)(mhz / 1000));
    SerialLogger::Log(".");
    uint32_t fr = mhz % 1000;
    char d[4] = { (char)('0' + fr / 100), (char)('0' + (fr / 10) % 10), (char)('0' + fr % 10), 0 };
    SerialLogger::Log(d);
    SerialLogger::Log(" Hz from ");
    SerialLogger::Log(g_panel_src);
    SerialLogger::Log("\r\n");
    rebuild_ladder("panel detected");
}

uint32_t PanelHz() { return panel_hz_rounded(); }
uint32_t PanelMilliHz() { return g_panel_mhz; }
const char* PanelSource() { return g_panel_src; }

void SetCmdlineHz(uint32_t hz) {
    g_cmdline_hz = hz;
    rebuild_ladder("kurono.hz");
}

void ReloadConfig() {
    int m = UIConfig::Int("display.refresh_mode", 0);
    if (m < 0) m = 0;
    if (m > 360) m = 360;
    uint32_t mode = (uint32_t)m;
    bool vs = UIConfig::Bool("display.vsync", true);
    uint32_t old_cap = g_asked_cap;
    g_mode = mode;
    g_vsync = vs;
    // only rebuild (and reset the adaptive state) when the cap really changes:
    // (CapHz is the top rung, which even rates may put under the asked cap.)
    // ReloadFromConfig runs on every settings/personalize change.
    static bool s_first = true;
    g_asked_cap = compute_cap();
    if (s_first || g_asked_cap != old_cap) { s_first = false; rebuild_ladder("config"); }
    else Graphics::SetTargetFPS(g_pacer.CurrentHz());
}

void SetMode(uint32_t hz) {
    if (hz != 0 && hz < 60) hz = 60;
    if (hz > 360) hz = 360;
    UIConfig::SetInt("display.refresh_mode", (int)hz, true);
    UIConfig::Save();
    g_mode = hz;
    rebuild_ladder("settings");
}

void OutputsChanged() {
    // an output was lit/off or relit at another timing: the ceiling may have
    // moved. only reset the adaptive state when the cap really changed.
    if (compute_cap() == g_asked_cap) {
        Graphics::SetTargetFPS(g_pacer.CurrentHz());
        return;
    }
    rebuild_ladder("outputs");
}

void SetSaverCap(uint32_t hz) {
    if (hz && hz < 60) hz = 60;
    if (hz > 360) hz = 360;
    if (hz == g_saver_cap) return;
    g_saver_cap = hz;
    rebuild_ladder(hz ? "battery saver" : "battery saver off");
}

uint32_t Mode() { return g_mode; }
uint32_t CmdlineHz() { return g_cmdline_hz; }
uint32_t CapHz() { return g_pacer.CapHz(); }
uint32_t CurrentHz() { return g_pacer.CurrentHz(); }
uint64_t PeriodNs() { return g_pacer.PeriodNs(); }

// the pacing experiments
void SetHold(bool on) {
    g_hold = on;
    g_pacer.SetHold(on);
    // do not enable the trace here: hold is on by default, and a [pace] line per second in
    // the frame path is a cost the trace should not add. it stays explicit through
    // kurono.pacetrace=1.
}
bool Hold() { return g_hold; }

void SetSpin(bool on) {
    g_spin = on;
}
bool Spin() { return g_spin; }

void SetVsyncLock(bool on) { g_vsync_lock = on; }
bool VsyncLock() { return g_vsync_lock; }

void SetPaceTrace(bool on) { g_pace_trace = on; }

void SetEven(bool on) {
    g_pacer.SetEven(on);
    rebuild_ladder(on ? "even rates" : "old ladder");
}

void NoteVblank(uint64_t ns) {
    if (!ns) return;
    __atomic_store_n(&g_last_vblank_ns, ns, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_vblank_seq, 1u, __ATOMIC_RELAXED);
}

static VblankSource g_vb_src = nullptr;
static FramePacerPolicy::VblankGrid g_vb_grid;
void SetVblankSource(VblankSource fn) { g_vb_grid.Reset(); g_vb_src = fn; }

bool PhaseLockDue(uint64_t now_ns, uint64_t period_ns, uint64_t* due) {
    if (g_vb_src && period_ns && due) {
        uint64_t at = 0, refresh = 0;
        if (g_vb_src(&at, &refresh)) { *due = g_vb_grid.Due(now_ns, period_ns, at, refresh); return true; }
    }
    if (!g_vsync_lock || !period_ns || !due) return false;
    uint64_t vb = __atomic_load_n(&g_last_vblank_ns, __ATOMIC_ACQUIRE);
    if (!vb || now_ns < vb) return false;
    uint64_t age = now_ns - vb;
    // a latch this old is not a phase reference any more (no flips running).
    if (age > period_ns * 2) return false;
    // the next grid point phased on that vblank, strictly in the future and at
    // most one period away.
    uint64_t d = vb + (age / period_ns + 1) * period_ns;
    if (d <= now_ns) return false;
    *due = d;
    return true;
}

// one [pace] line per second: what the frames really cost against the budget
// the pacer is holding, how often and how far they were late, and whether a
// vblank phase reference is live. inert unless pacetrace/hold/spin asked.
void pace_window(uint32_t now_ms, uint64_t cost_ns, uint64_t late_ns, uint64_t period_ns) {
    if (!g_pace_trace) return;
    g_pw_frames++;
    g_pw_cost_sum += cost_ns;
    if (cost_ns > g_pw_cost_max) g_pw_cost_max = cost_ns;
    if (period_ns && cost_ns > period_ns) g_pw_over++;
    if (late_ns) {
        g_pw_late++;
        g_pw_late_sum += late_ns;
        if (late_ns > g_pw_late_max) g_pw_late_max = late_ns;
    }
    if (g_pw_t0 == 0) { g_pw_t0 = now_ms; return; }
    if ((uint32_t)(now_ms - g_pw_t0) < 1000u) return;
    uint32_t n = g_pw_frames ? g_pw_frames : 1;
    uint32_t vbseq = __atomic_load_n(&g_vblank_seq, __ATOMIC_RELAXED);
    g_pw_vb = vbseq - g_pw_vb0;   // vblanks seen in this window
    g_pw_vb0 = vbseq;
    SerialLogger::Log("[pace] t=");
    SerialLogger::LogDec((int)now_ms);
    SerialLogger::Log(" rate=");
    SerialLogger::LogDec((int)g_pacer.CurrentHz());
    SerialLogger::Log(" cap=");
    SerialLogger::LogDec((int)g_pacer.CapHz());
    SerialLogger::Log(" n=");
    SerialLogger::LogDec((int)g_pw_frames);
    SerialLogger::Log(" over=");
    SerialLogger::LogDec((int)g_pw_over);
    SerialLogger::Log(" cost_mean_us=");
    SerialLogger::LogDec((int)(g_pw_cost_sum / n / 1000ull));
    SerialLogger::Log(" cost_max_us=");
    SerialLogger::LogDec((int)(g_pw_cost_max / 1000ull));
    SerialLogger::Log(" late_n=");
    SerialLogger::LogDec((int)g_pw_late);
    SerialLogger::Log(" late_max_us=");
    SerialLogger::LogDec((int)(g_pw_late_max / 1000ull));
    SerialLogger::Log(" late_mean_us=");
    SerialLogger::LogDec((int)(g_pw_late ? g_pw_late_sum / g_pw_late / 1000ull : 0));
    SerialLogger::Log(" hold=");
    SerialLogger::LogDec(g_hold ? 1 : 0);
    SerialLogger::Log(" spin=");
    SerialLogger::LogDec(g_spin ? 1 : 0);
    SerialLogger::Log(" vsync=");
    SerialLogger::LogDec(g_vsync_lock ? 1 : 0);
    SerialLogger::Log(" vb=");
    SerialLogger::LogDec((int)g_pw_vb);
    SerialLogger::Log("\r\n");
    g_pw_t0 = now_ms;
    g_pw_frames = g_pw_over = g_pw_late = 0;
    g_pw_cost_sum = g_pw_cost_max = 0;
    g_pw_late_sum = g_pw_late_max = 0;
}

uint64_t NowNs() {
    // once the tsc epoch is published, every caller uses it. a cpu that still sees no
    // tsc frequency must not keep returning the ms clock. otherwise the two epochs
    // alternate for a few frames, and a deadline from one and now from the other give a
    // bogus 1271 s wait.
    if (__atomic_load_n(&g_anchor_state, __ATOMIC_ACQUIRE) != 2u && g_tsc_hz == 0) {
        uint64_t f = CPUDetect::GetInfo().frequency.tsc_frequency;
        if (f < 1000000ULL) {
            // this is the PIT-tick millisecond counter, not Timer::GetRealMs64. that one changes
            // source at boot (polled, then tsc). a source step between a stored deadline and
            // this read gives the same bogus 1271 s wait. NowMs has one epoch from boot.
            return Scheduler::NowMs() * 1000000ULL;
        }
        g_tsc_hz = f;
    }
    uint64_t c = __builtin_ia32_rdtsc();
    // split so cycles * 1e9 cannot overflow 64 bits.
    uint64_t tsc_ns = (c / g_tsc_hz) * 1000000000ULL + ((c % g_tsc_hz) * 1000000000ULL) / g_tsc_hz;
    // anchor once to the last time clock A returned, because reading the clock here would
    // step it. one cpu computes the offset and the others wait for it, so nobody reads a
    // half-initialized value.
    if (__atomic_load_n(&g_anchor_state, __ATOMIC_ACQUIRE) != 2u) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_anchor_state, &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            // continue from the same epoch clock A returns, so the grid the
            // pacer already holds stays valid across the switch.
            uint64_t base = Scheduler::NowMs() * 1000000ULL;
            int64_t off = (int64_t)base - (int64_t)tsc_ns;
            __atomic_store_n(&g_tsc_off_ns, off, __ATOMIC_RELAXED);
            __atomic_store_n(&g_anchor_state, 2u, __ATOMIC_RELEASE);
        } else {
            // the winner is a few instructions from publish; never use 0 here.
            while (__atomic_load_n(&g_anchor_state, __ATOMIC_ACQUIRE) != 2u)
                __asm__ __volatile__("pause" ::: "memory");
        }
    }
    int64_t off = __atomic_load_n(&g_tsc_off_ns, __ATOMIC_RELAXED);
    return (uint64_t)((int64_t)tsc_ns + off);
}

void OnFrame(uint64_t cost_ns, uint64_t late_ns, bool continuous, bool real, bool work) {
    FramePacerPolicy::Action act =
        g_pacer.OnFrame(Timer::GetRealMs(), cost_ns, late_ns, continuous, real, work);
    if (act != FramePacerPolicy::ACT_NONE) log_decision(act);
    // real frames only: an idle fallback frame and the boot film are not the
    // desktop's cost.
    if (real) pace_window(Timer::GetRealMs(), cost_ns, late_ns, g_pacer.PeriodNs());
}

}  // namespace FramePacer

// end of file.
