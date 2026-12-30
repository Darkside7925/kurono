// the drag log. [drag] is one line a person can read, [drag+] the numbers to find a cause, [wall] the
// live wallpaper every five minutes. nothing is printed, allocated or locked while a drag runs.
#include "drag_log.h"
#include "frame_cost.h"
#include "frame_pacer.h"
#include "window_manager.h"
#include "live_wallpaper.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../drivers/graphics.h"
#include "../drivers/intel_accel.h"

namespace DragLog {
namespace {

constexpr int MAX_DRAGS = 40, BINS = 256, WHYS = 24, SLOW = 5, PEND = 4;
struct SlowFrame { uint32_t at_ms, render_us, present_us, kpx, passes, wp, desk, win, bar, ovl, shadow; };
struct Other { uint8_t icon, way; uint16_t id; uint32_t gen0; };
struct Drag {
    int no, id, icon;
    uint32_t start_ms, last_ms, frames, shown, late, ran, full, wall_pics;
    uint64_t render_ns, present_ns, area, passes, wl_cyc;
    uint64_t sec[FrameCost::S_N];
    uint32_t h_frame[BINS], h_gap[BINS], h_ptr[BINS];   // 100 us, 500 us, 1 ms
    uint32_t max_frame_us, max_gap_us, max_ptr_us, n_ptr, n_gap;
    uint32_t why[WHYS];
    SlowFrame slow[SLOW];
    Other other[8];
    int n_other, more_other;
    int w, h;
    uint32_t mhz;
    const char* hz_src;
    bool wall;
    uint64_t cyc_per_us;
};

bool g_on = true;
Drag g_cur, g_done[PEND];
int g_n_done = 0;
bool g_in = false;
int g_no = 0;
const char* g_why_name[WHYS];
uint64_t g_tsc0 = 0, g_cyc = 0;
uint32_t g_ms0 = 0;
uint64_t g_last_count = 0, g_last_shown_tsc = 0;
bool g_count_flip = false;
// what came in for the frame that is being presented
uint64_t g_f_wl = 0, g_f_ptr = 0;
int g_f_why = -1;
uint32_t g_f_wall = 0;
// totals over all drags of this boot
uint64_t g_t_drags = 0, g_t_ms = 0, g_t_shown = 0, g_t_late = 0, g_t_frames = 0, g_t_ran = 0;
uint32_t g_t_worst_us = 0;
bool g_t_new = false;
// wallpaper, per five minutes
uint32_t g_w_ms = 0, g_w_n = 0, g_w_hist[BINS], g_w_pause = 0;
uint32_t g_w_shown0 = 0, g_w_late0 = 0, g_w_drop0 = 0, g_w_wait0 = 0, g_w_forced0 = 0;

void s(const char* t) { SerialLogger::Log(t); }
void d(uint64_t v) { SerialLogger::LogDec((int)v); }
void kv(const char* k, uint64_t v) { s(k); d(v); }
void ms1(uint64_t us) { d(us / 1000u); s("."); d((us % 1000u) / 100u); }

uint32_t pct(const uint32_t* h, uint64_t n, uint32_t p, uint32_t step) {
    if (!n) return 0;
    uint64_t want = (n * p + 99u) / 100u, acc = 0;
    for (int i = 0; i < BINS; i++) { acc += h[i]; if (acc >= want) return (uint32_t)i * step + step / 2u; }
    return (uint32_t)(BINS - 1) * step;
}
void add(uint32_t* h, uint32_t us, uint32_t step) { uint32_t b = us / step; h[b < BINS ? b : BINS - 1]++; }

const char* app_name(int icon) {
    static const char* const n[] = { "Terminal", "Files", "Calculator", "Editor", "Settings", "Browser", "Tasks",
                                     "Media", "Home", "Firefox", "app", "Clock", "Store", "Camera" };
    return (icon >= 0 && icon < (int)(sizeof(n) / sizeof(n[0]))) ? n[icon] : "app";
}

uint64_t shown_count() {
    g_count_flip = IntelAccel::FlipActive();
    if (g_count_flip) { IntelAccel::FlipTotals f; IntelAccel::GetFlipTotals(&f); return f.flips; }
    Graphics::PresentStats p; Graphics::GetPresentStats(&p);
    return p.frames;
}

void start_drag(uint32_t now) {
    g_cur = Drag{};
    g_cur.no = ++g_no;
    g_cur.start_ms = g_cur.last_ms = now;
    g_cur.w = Graphics::GetWidth();
    g_cur.h = Graphics::GetHeight();
    g_cur.mhz = FramePacer::PanelMilliHz();
    g_cur.hz_src = FramePacer::PanelSource();
    if (!g_cur.mhz) { g_cur.mhz = FramePacer::CurrentHz() * 1000u; g_cur.hz_src = "pacer"; }
    g_cur.wall = LiveWP::Playing();
    g_cur.icon = -1;
    const Window* ws = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS && ws; i++) {
        const Window& w = ws[i];
        if (w.state == WIN_CLOSED || !w.visible || w.state == WIN_MINIMIZED) continue;
        if (w.focused && g_cur.icon < 0) { g_cur.id = w.id; g_cur.icon = w.app_icon; continue; }
        if (g_cur.n_other >= 8) { g_cur.more_other++; continue; }
        Other& o = g_cur.other[g_cur.n_other++];
        o.id = (uint16_t)w.id; o.icon = (uint8_t)w.app_icon; o.gen0 = w.paint_gen; o.way = 0;
    }
    g_last_shown_tsc = 0;
}

void end_drag() {
    if (g_cur.last_ms - g_cur.start_ms < 300u || !g_cur.frames) { g_no--; return; }
    for (int i = 0; i < g_cur.n_other; i++) {
        Window* w = WindowManager::GetWindow(g_cur.other[i].id);
        g_cur.other[i].way = (w && w->paint_gen != g_cur.other[i].gen0) ? 1 : 0;
    }
    g_cur.cyc_per_us = g_cyc;
    if (g_n_done < PEND) g_done[g_n_done++] = g_cur;
}

void print_drag(const Drag& q) {
    const uint32_t ms = q.last_ms - q.start_ms;
    const uint32_t hz = (q.mhz + 500u) / 1000u;
    const uint32_t fps = ms ? (uint32_t)((uint64_t)q.shown * 1000u / ms) : 0;
    const uint32_t newpct = q.frames ? (uint32_t)((uint64_t)q.ran * 100u / q.frames) : 0;
    const uint32_t med = pct(q.h_frame, q.frames, 50, 100);
    kv("[drag] #", (uint64_t)q.no); s(" "); s(app_name(q.icon)); s(" "); ms1(ms); s(" s: ");
    d(fps); kv(" pictures a second of ", hz); s(", middle "); ms1(med); s(" ms, slowest "); ms1(q.max_frame_us);
    kv(" ms, ", q.late); s(" late, wallpaper "); s(q.wall ? "video" : "still"); kv(", new way ", newpct); s(" %\r\n");

    kv("[drag+] #", (uint64_t)q.no);
    kv(" out=", (uint64_t)q.w); kv("x", (uint64_t)q.h); kv("@", q.mhz); s("mHz("); s(q.hz_src); s(")");
    kv(" ms=", ms); kv(" frames=", q.frames); kv(" shown=", q.shown); s(g_count_flip ? "(flips)" : "(copies)");
    kv(" frame_us p50=", med); kv(" p90=", pct(q.h_frame, q.frames, 90, 100)); kv(" p99=", pct(q.h_frame, q.frames, 99, 100)); kv(" max=", q.max_frame_us);
    kv(" gap_us p50=", pct(q.h_gap, q.n_gap, 50, 500)); kv(" p90=", pct(q.h_gap, q.n_gap, 90, 500)); kv(" p99=", pct(q.h_gap, q.n_gap, 99, 500)); kv(" max=", q.max_gap_us);
    s(" others=");
    for (int i = 0; i < q.n_other; i++) { if (i) s(","); s(app_name(q.other[i].icon)); if (q.other[i].way) s("(drew)"); }
    if (q.more_other) kv("+", (uint64_t)q.more_other);
    s("\r\n");

    const uint64_t n = q.frames ? q.frames : 1, cpu = q.cyc_per_us ? q.cyc_per_us : 1;
    auto part = [&](const char* k, uint64_t cyc) { kv(k, cyc / cpu / n); };
    kv("[drag+] #", (uint64_t)q.no);
    s(" us/frame");
    kv(" render=", q.render_ns / n / 1000u); kv(" copy_present=", q.present_ns / n / 1000u);
    part(" wallpaper=", q.sec[FrameCost::S_WP]);
    part(" desktop=", q.sec[FrameCost::S_DESK] > q.sec[FrameCost::S_WP] ? q.sec[FrameCost::S_DESK] - q.sec[FrameCost::S_WP] : 0);
    part(" windows=", q.sec[FrameCost::S_WINS]); part(" of_it_programs=", q.wl_cyc);
    part(" shadows=", q.sec[FrameCost::S_SHADOW]); part(" bar=", q.sec[FrameCost::S_BAR]); part(" overlays=", q.sec[FrameCost::S_OVL]);
    kv(" kpx=", q.area / n / 1000u); kv(" passes_x10=", q.passes * 10u / n); kv(" full=", q.full); kv(" wall_pictures=", q.wall_pics);
    s(" onepass:");
    for (int i = 0; i < WHYS; i++) if (q.why[i] && g_why_name[i]) { s(" "); s(g_why_name[i]); kv("=", q.why[i]); }
    kv(" pointer_us n=", q.n_ptr); kv(" p50=", pct(q.h_ptr, q.n_ptr, 50, 1000)); kv(" p99=", pct(q.h_ptr, q.n_ptr, 99, 1000)); kv(" max=", q.max_ptr_us);
    s(" lock_wait=not_measured\r\n");

    kv("[drag+] #", (uint64_t)q.no);
    s(" slowest");
    for (int i = 0; i < SLOW && q.slow[i].render_us + q.slow[i].present_us; i++) {
        const SlowFrame& f = q.slow[i];
        if (i == 3) { s("\r\n"); kv("[drag+] #", (uint64_t)q.no); s(" slowest"); }   // a long line gets cut by the logger
        kv(" | at_ms=", f.at_ms); kv(" render=", f.render_us); kv(" present=", f.present_us); kv(" kpx=", f.kpx); kv(" passes=", f.passes);
        kv(" wp=", f.wp); kv(" desk=", f.desk); kv(" win=", f.win); kv(" shadow=", f.shadow); kv(" bar=", f.bar); kv(" ovl=", f.ovl);
    }
    s("\r\n");
}

void print_total() {
    kv("[drag] total: drags=", g_t_drags); kv(" seconds=", g_t_ms / 1000u);
    kv(" pictures_a_second=", g_t_ms ? g_t_shown * 1000u / g_t_ms : 0); kv(" late=", g_t_late);
    kv(" slowest_us=", g_t_worst_us); kv(" new_way_pct=", g_t_frames ? g_t_ran * 100u / g_t_frames : 0);
    s("\r\n");
    g_t_new = false;
}

void wall_line(uint32_t now) {
    uint32_t shown = 0, late = 0, drops = 0, waits = 0, forced = 0, pause = 0;
    const bool on = LiveWP::Counters(&shown, &late, &drops, &waits, &forced, &pause);
    if (on || g_w_n) {
        kv("[wall] seconds=", (now - g_w_ms) / 1000u); kv(" shown=", shown - g_w_shown0); kv(" late=", late - g_w_late0);
        kv(" dropped=", drops - g_w_drop0); kv(" waited=", waits - g_w_wait0); kv(" forced=", forced - g_w_forced0);
        kv(" decode_us p50=", pct(g_w_hist, g_w_n, 50, 250)); kv(" p99=", pct(g_w_hist, g_w_n, 99, 250));
        kv(" pause_bits_seen=", g_w_pause | pause);
        s(" (late: no decoded picture when one was due; dropped: the decoder skipped to catch up)\r\n");
    }
    g_w_shown0 = shown; g_w_late0 = late; g_w_drop0 = drops; g_w_wait0 = waits; g_w_forced0 = forced;
    g_w_ms = now; g_w_n = 0; g_w_pause = 0;
    for (int i = 0; i < BINS; i++) g_w_hist[i] = 0;
}

}  // namespace

void SetOn(bool on) { g_on = on; }
void Input(uint64_t us) { g_f_ptr = us ? us : 1; }
void Why(int why, const char* name) {
    if (why < 0 || why >= WHYS) return;
    g_why_name[why] = name;
    g_f_why = why;
}
void Wayland(uint64_t cycles) { g_f_wl += cycles; }
void WallShown(uint32_t dec_us) {
    g_f_wall++;
    g_w_n++;
    add(g_w_hist, dec_us, 250);
}

void Frame(uint64_t render_ns, uint64_t present_ns, bool full, int passes, uint64_t area_px, const uint64_t* sec) {
    if (!g_on) return;
    const uint32_t now = Timer::GetRealMs();
    const uint64_t tsc = FrameCost::Tsc();
    if (!g_ms0) { g_ms0 = now; g_tsc0 = tsc; g_w_ms = now; }
    if (now - g_ms0 >= 1000u) { g_cyc = (tsc - g_tsc0) / ((uint64_t)(now - g_ms0) * 1000u); g_ms0 = now; g_tsc0 = tsc; }
    const bool drag = WindowManager::IsWindowDragActive() && g_no < MAX_DRAGS + (g_in ? 1 : 0);
    if (drag && !g_in) { g_in = true; start_drag(now); g_last_count = shown_count(); }
    if (!drag && g_in) { g_in = false; end_drag(); }
    if (g_in) {
        Drag& q = g_cur;
        const uint64_t count = shown_count();
        const uint32_t us = (uint32_t)((render_ns + present_ns) / 1000u);
        q.frames++; q.last_ms = now;
        q.render_ns += render_ns; q.present_ns += present_ns; q.area += area_px; q.passes += (uint64_t)passes;
        q.wl_cyc += g_f_wl; q.wall_pics += g_f_wall;
        if (full) q.full++;
        for (int k = 0; k < FrameCost::S_N; k++) q.sec[k] += sec[k];
        add(q.h_frame, us, 100);
        if (us > q.max_frame_us) q.max_frame_us = us;
        if (count != g_last_count) {
            q.shown += (uint32_t)(count - g_last_count);
            g_last_count = count;
            if (g_last_shown_tsc && g_cyc) {
                const uint32_t gap = (uint32_t)((tsc - g_last_shown_tsc) / g_cyc);
                add(q.h_gap, gap, 500); q.n_gap++;
                if (gap > q.max_gap_us) q.max_gap_us = gap;
                if (q.mhz && (uint64_t)gap * q.mhz > 1500000000ull) q.late++;   // over 1.5 refreshes
            }
            g_last_shown_tsc = tsc;
        }
        if (g_f_ptr) {
            const uint32_t p = (uint32_t)g_f_ptr;
            add(q.h_ptr, p, 1000); q.n_ptr++;
            if (p > q.max_ptr_us) q.max_ptr_us = p;
        }
        if (g_f_why >= 0) { q.why[g_f_why]++; if (g_f_why == 0) q.ran++; }
        int at = SLOW;
        while (at > 0 && us > q.slow[at - 1].render_us + q.slow[at - 1].present_us) at--;
        if (at < SLOW) {
            for (int i = SLOW - 1; i > at; i--) q.slow[i] = q.slow[i - 1];
            const uint64_t c = g_cyc ? g_cyc : 1;
            SlowFrame& f = q.slow[at];
            f.at_ms = now - q.start_ms; f.render_us = (uint32_t)(render_ns / 1000u); f.present_us = (uint32_t)(present_ns / 1000u);
            f.kpx = (uint32_t)(area_px / 1000u); f.passes = (uint32_t)passes;
            f.wp = (uint32_t)(sec[FrameCost::S_WP] / c);
            f.desk = (uint32_t)((sec[FrameCost::S_DESK] > sec[FrameCost::S_WP] ? sec[FrameCost::S_DESK] - sec[FrameCost::S_WP] : 0) / c);
            f.win = (uint32_t)(sec[FrameCost::S_WINS] / c); f.bar = (uint32_t)(sec[FrameCost::S_BAR] / c);
            f.ovl = (uint32_t)(sec[FrameCost::S_OVL] / c); f.shadow = (uint32_t)(sec[FrameCost::S_SHADOW] / c);
        }
    }
    g_f_wl = 0; g_f_ptr = 0; g_f_why = -1; g_f_wall = 0;
    {
        uint32_t a, b, c2, e, f2, pause = 0;
        if (LiveWP::Counters(&a, &b, &c2, &e, &f2, &pause)) g_w_pause |= pause;
    }
    // written only between drags
    if (!g_in && g_n_done) {
        for (int i = 0; i < g_n_done; i++) {
            const Drag& q = g_done[i];
            print_drag(q);
            g_t_drags++; g_t_ms += q.last_ms - q.start_ms; g_t_shown += q.shown; g_t_late += q.late;
            g_t_frames += q.frames; g_t_ran += q.ran;
            if (q.max_frame_us > g_t_worst_us) g_t_worst_us = q.max_frame_us;
            g_t_new = true;
        }
        g_n_done = 0;
        if (g_no >= MAX_DRAGS) print_total();
    }
    if (!g_in && now - g_w_ms >= 300000u) {
        if (g_t_new) print_total();
        wall_line(now);
    }
}

}  // namespace DragLog
