// the kernel half of the touchpad, see kld_touch.h.

#include "kld_touch.h"
#include "kld_input.h"
#include "../../kld/input/tp_engine.h"
#include "../../kld/input/tp_wire.h"
#include "../drivers/mouse.h"
#include "../drivers/keyboard.h"
#include "../drivers/graphics.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../system/ui_config.h"
#include "../system/hw_trial.h"
#include "../system/kos.h"
#include "../proc/spinlock.h"
#include "../ui/touch_ui.h"

extern volatile uint64_t g_kbd_typed_ms;     // drivers/keyboard.cpp
extern volatile uint32_t g_kbd_typed_run;    // characters typed in quick succession

namespace KldTouch {
namespace {

bool cmdline_has(const char* tok) {
    const char* cl = Kos::Cmdline();
    for (const char* q = cl; q && *q; q++) {
        if (q != cl && q[-1] != ' ') continue;
        int i = 0;
        while (tok[i] && q[i] == tok[i]) i++;
        if (!tok[i] && (q[i] == 0 || q[i] == ' ')) return true;
    }
    return false;
}

Spinlock g_lock;
tpe_state g_s;
tpe_config g_cfg;
bool g_init, g_tick_started;
uint64_t g_cfg_ms;
unsigned g_last_scan;
long long g_offset_min = 0;
bool g_offset_set;
int g_app_gestures = 1;
bool g_off_mouse;
volatile uint32_t g_all_reports, g_all_moves;   // since the start of the pc

// the once-a-second line
struct Stats {
    uint64_t from_ms;
    uint32_t reports, moves, scroll, fingers_max, palms, taps, refused, gestures, lag_n;
    uint64_t lag_sum, lag_max;
    int px, py;
} g_st;

int ci(const char* key, int def, int lo, int hi) {
    int v = UIConfig::Int(key, def);
    return v < lo ? lo : v > hi ? hi : v;
}
bool same(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

void load_config(int w_um, int h_um) {
    const uint64_t now = Scheduler::NowMs();
    if (g_cfg_ms && now - g_cfg_ms < 100 && g_cfg.pad_w_um == w_um && g_cfg.pad_h_um == h_um) return;
    g_cfg_ms = now;
    tpe_config c;
    tpe_default_config(&c, w_um, h_um);
    // 10.5 px per millimetre on a 1536 wide screen, more on a wider one
    int sw = Graphics::GetWidth();
    if (sw < 1024) sw = 1024;
    c.px_per_mm_q8 = 2688 * sw / 1536;
    c.speed = ci("input.pointer_speed", 0, -100, 100);
    c.flat = same(UIConfig::Str("input.accel_profile", "adaptive"), "flat");
    c.tap = ci("input.tap_click", 1, 0, 1);
    c.tap_drag = ci("input.tap_drag", 1, 0, 1);
    c.drag_lock = ci("input.drag_lock", 0, 0, 1);
    c.tap_guard = ci("input.tap_guard", 1, 0, 1);
    c.tap_ms = ci("input.tap_timeout_ms", 180, 100, 400);
    const char* m = UIConfig::Str("input.click_method", "fingers");
    c.click_method = same(m, "corner") ? TPE_CLICK_CORNER : same(m, "areas") ? TPE_CLICK_AREAS : TPE_CLICK_FINGERS;
    c.natural = ci("input.natural_scroll", 0, 0, 1) || Mouse::ScrollInverted();
    c.scroll_speed = ci("input.scroll_speed", 100, 25, 300);
    c.scroll_lock = ci("input.scroll_lock", 1, 0, 1);
    c.dwt = ci("input.disable_while_typing", 1, 0, 1);
    c.palm_edge_um = ci("input.palm_edge_mm", 8, 0, 20) * 1000;
    c.palm_size_um = ci("input.palm_size_mm", 20, 8, 60) * 1000;
    c.jitter_um = ci("input.jitter_filter", 10, 0, 50) * 10;
    g_cfg = c;
    g_app_gestures = ci("input.app_gestures", 1, 0, 1);
    g_off_mouse = ci("input.pad_off_with_mouse", 0, 0, 1) && Mouse::RealMouseSeen();
}

// typed a moment ago: 200 ms after a single key, 500 ms in a run of typing (libinput)
bool typing(uint64_t now) {
    const uint64_t t = g_kbd_typed_ms;
    return t && now >= t && now - t < (g_kbd_typed_run > 1 ? 500u : 200u);
}

void say_why(int why, const char* what, int fingers) {
    static const char* const w[] = { "ok", "typing", "moving", "palm flag", "large contact", "edge", "too long", "moved" };
    static uint64_t said;
    const uint64_t now = Scheduler::NowMs();
    if (now - said < 200) return;            // an untrusted producer: a few lines a second
    said = now;
    const uint64_t typed = g_kbd_typed_ms;
    SerialLogger::Log(what);
    SerialLogger::Log(why >= 0 && why <= 7 ? w[why] : "?");
    if (fingers) { SerialLogger::Log(" fingers="); SerialLogger::LogDec(fingers); }
    SerialLogger::Log(" key_ms="); SerialLogger::LogDec(typed && now - typed < 60000 ? (int)(now - typed) : -1);
    SerialLogger::Log("\r\n");
}

// kurono.tp.log=1: one line for every event of the engine, for tests
bool verbose() {
    static int v = -1;
    if (v < 0) v = cmdline_has("kurono.tp.log=1") ? 1 : 0;
    return v == 1;
}
void trace(const tpe_event& e) {
    static const char* const n[] = { "?", "move", "button", "scroll", "scroll-end", "swipe-begin", "swipe", "swipe-end",
                                     "pinch-begin", "pinch", "pinch-end", "hold-begin", "hold-end", "down", "refused", "palm" };
    if (e.type == TPE_MOVE || e.type == TPE_CONTACT_DOWN) return;
    if ((e.type == TPE_SCROLL || e.type == TPE_SWIPE_UPDATE || e.type == TPE_PINCH_UPDATE)) {
        static int k;
        if (++k % 8) return;
    }
    SerialLogger::Log("[tp-ev] "); SerialLogger::Log(e.type <= 15 ? n[e.type] : "?");
    SerialLogger::Log(" "); SerialLogger::LogDec(e.a); SerialLogger::Log(" "); SerialLogger::LogDec(e.b);
    SerialLogger::Log(" "); SerialLogger::LogDec(e.c); SerialLogger::Log("\r\n");
}

// one compact line for what the pad understood, at most ten a second
void said(const char* what, int a, int b) {
    static uint64_t win;
    static int n;
    const uint64_t now = Scheduler::NowMs() / 1000;
    if (now != win) { win = now; n = 0; }
    if (++n > 10) return;
    SerialLogger::Log("[tp] "); SerialLogger::Log(what);
    if (a) { SerialLogger::Log(" "); SerialLogger::LogDec(a); }
    if (b) { SerialLogger::Log(" "); SerialLogger::LogDec(b); }
    SerialLogger::Log("\r\n");
}

void dispatch(const tpe_event* ev, int n) {
    for (int i = 0; i < n; i++) {
        const tpe_event& e = ev[i];
        if (verbose()) trace(e);
        switch (e.type) {
        case TPE_MOVE:
            g_all_moves = g_all_moves + 1;
            g_st.moves++; g_st.px += e.a; g_st.py += e.b;
            Mouse::PadMove(e.a, e.b);
            break;
        case TPE_BUTTON:
            if (e.b && e.a) g_st.taps++;
            if (e.a) said(e.b ? "tap button" : "press button", e.a, 0);
            Mouse::PadButtons((uint8_t)e.a);
            break;
        case TPE_SCROLL:
            g_st.scroll++;
            Mouse::PadScroll(e.a, e.b);
            break;
        case TPE_SCROLL_END:
            Mouse::PadScrollEnd(e.a, e.b);
            said("scroll end speed", e.a, e.b);
            break;
        case TPE_CONTACT_DOWN:
            Mouse::PadTouch();
            break;
        case TPE_SWIPE_BEGIN:
            g_st.gestures++;
            TouchUI::Post(TouchUI::SWIPE, TouchUI::BEGIN, e.a, 0, 0, 0);
            break;
        case TPE_SWIPE_UPDATE:
            TouchUI::Post(TouchUI::SWIPE, TouchUI::UPDATE, 0, e.a, e.b, 0);
            break;
        case TPE_SWIPE_END:
            TouchUI::Post(TouchUI::SWIPE, TouchUI::END, e.a, e.b, e.c, 0);
            break;
        case TPE_PINCH_BEGIN:
            g_st.gestures++;
            said("pinch", 0, 0);
            if (g_app_gestures) TouchUI::Post(TouchUI::PINCH, TouchUI::BEGIN, e.a, 0, 0, 0);
            break;
        case TPE_PINCH_UPDATE:
            if (g_app_gestures) TouchUI::Post(TouchUI::PINCH, TouchUI::UPDATE, e.a, e.b, e.c, e.d);
            break;
        case TPE_PINCH_END:
            if (g_app_gestures) TouchUI::Post(TouchUI::PINCH, TouchUI::END, e.a, 0, 0, 0);
            break;
        case TPE_HOLD_BEGIN:
            said("hold fingers", e.a, 0);
            if (g_app_gestures) TouchUI::Post(TouchUI::HOLD, TouchUI::BEGIN, e.a, 0, 0, 0);
            break;
        case TPE_HOLD_END:
            if (g_app_gestures) TouchUI::Post(TouchUI::HOLD, TouchUI::END, e.a, 0, 0, 0);
            break;
        case TPE_TAP_REFUSED:
            g_st.refused++;
            say_why(e.a, "[tap] ignored, ", e.b);
            break;
        case TPE_PALM:
            g_st.palms++;
            say_why(e.a, "[tp] contact ignored, ", 0);
            break;
        default: break;
        }
    }
}

void report_line(uint64_t now) {
    if (!g_st.from_ms) { g_st.from_ms = now; return; }
    const uint64_t span = now - g_st.from_ms;
    if (span < 1000) return;
    if (g_st.reports) {
        SerialLogger::Log("[tp] 1s reports="); SerialLogger::LogDec((int)g_st.reports);
        SerialLogger::Log(" hz="); SerialLogger::LogDec((int)(g_st.reports * 1000 / span));
        SerialLogger::Log(" contacts="); SerialLogger::LogDec((int)g_st.fingers_max);
        SerialLogger::Log(" moves="); SerialLogger::LogDec((int)g_st.moves);
        SerialLogger::Log(" px="); SerialLogger::LogDec(g_st.px); SerialLogger::Log(","); SerialLogger::LogDec(g_st.py);
        SerialLogger::Log(" scrolls="); SerialLogger::LogDec((int)g_st.scroll);
        SerialLogger::Log(" gestures="); SerialLogger::LogDec((int)g_st.gestures);
        SerialLogger::Log(" taps="); SerialLogger::LogDec((int)g_st.taps);
        SerialLogger::Log(" refused="); SerialLogger::LogDec((int)g_st.refused);
        SerialLogger::Log(" palms="); SerialLogger::LogDec((int)g_st.palms);
        // delay from the pad to the pointer, against the quickest report seen
        SerialLogger::Log(" lag_ms="); SerialLogger::LogDec(g_st.lag_n ? (int)(g_st.lag_sum / g_st.lag_n / 1000) : -1);
        SerialLogger::Log("/"); SerialLogger::LogDec(g_st.lag_n ? (int)(g_st.lag_max / 1000) : -1);
        SerialLogger::Log("\r\n");
    }
    g_st = Stats{};
    g_st.from_ms = now;
    g_offset_set = false;          // the two clocks drift, each second its own quickest
}

void tick_entry() {
    for (;;) {
        uint32_t wait = 100;
        {
            g_lock.Lock();
            const uint64_t now = Scheduler::NowMs();
            tpe_event ev[16];
            dispatch(ev, tpe_tick(&g_s, &g_cfg, (long long)now, ev, 16));
            const long long dl = tpe_deadline(&g_s, &g_cfg);
            if (dl) wait = dl > (long long)now ? (uint32_t)(dl - (long long)now) : 2;
            if (wait > 100) wait = 100;
            if (wait < 2) wait = 2;
            report_line(now);
            g_lock.Unlock();
        }
        Scheduler::SleepMs(wait);
    }
}

}  // namespace

bool Enabled() {
    static int v = -1;
    if (v < 0) v = cmdline_has("kurono.tp.v2=0") ? 0 : 1;
    return v == 1;
}

int Frame(const tp_wire& w) {
    if (!Enabled() || w.magic != TPW_MAGIC) return -1;
    if (w.pad_w_um < 20000 || w.pad_w_um > 400000 || w.pad_h_um < 10000 || w.pad_h_um > 300000) return -1;
    if (!g_tick_started) {
        g_tick_started = true;
        Scheduler::SpawnKernelProcess("tptick", tick_entry, PRIO_NORMAL, 64, 32 * 1024);
        SerialLogger::Log("[tp] pad "); SerialLogger::LogDec(w.pad_w_um / 1000); SerialLogger::Log(" x ");
        SerialLogger::LogDec(w.pad_h_um / 1000); SerialLogger::Log(" mm\r\n");
    }
    g_lock.Lock();
    const uint64_t now = Scheduler::NowMs();
    tpe_event ev[48];
    if (!g_init || (w.flags & TPW_HELLO)) {
        if (g_init) dispatch(ev, tpe_reset(&g_s, ev, 48));
        tpe_init(&g_s);
        g_init = true;
        g_offset_set = false;
        g_last_scan = 0;
    }
    load_config(w.pad_w_um, w.pad_h_um);
    static bool off_before;
    if (g_off_mouse) {
        if (!off_before) { dispatch(ev, tpe_reset(&g_s, ev, 48)); SerialLogger::Log("[tp] off while a mouse is connected\r\n"); }
        off_before = true;
        g_lock.Unlock();
        return 0;
    }
    off_before = false;

    struct tpe_frame f{};
    for (int i = 0; i < (TPE_MAX < TPW_MAX ? TPE_MAX : TPW_MAX); i++) {
        f.c[i].active = w.c[i].active != 0;
        f.c[i].palm = w.c[i].palm != 0;
        f.c[i].x = w.c[i].x < -10000 ? -10000 : w.c[i].x > w.pad_w_um + 10000 ? w.pad_w_um + 10000 : w.c[i].x;
        f.c[i].y = w.c[i].y < -10000 ? -10000 : w.c[i].y > w.pad_h_um + 10000 ? w.pad_h_um + 10000 : w.c[i].y;
        f.c[i].major = w.c[i].major;
    }
    f.buttons = (int)(w.buttons & 1);
    f.now_ms = (long long)now;
    f.typing = typing(now);
    f.key_ms = (long long)g_kbd_typed_ms;
    if (w.scan_us && g_last_scan && w.scan_us > g_last_scan) f.dt_us = w.scan_us - g_last_scan;
    // how late this report is against the quickest one seen
    if (w.scan_us) {
        if (w.scan_us < g_last_scan) g_offset_set = false;
        const long long off = (long long)Scheduler::NowMs() * 1000 - (long long)w.scan_us;
        if (!g_offset_set || off < g_offset_min) { g_offset_min = off; g_offset_set = true; }
        const uint64_t lag = (uint64_t)(off - g_offset_min);
        g_st.lag_sum += lag; g_st.lag_n++;
        if (lag > g_st.lag_max) g_st.lag_max = lag;
    }
    g_last_scan = w.scan_us;
    g_st.reports++;
    g_all_reports = g_all_reports + 1;
    uint32_t fc = 0;
    for (int i = 0; i < TPE_MAX; i++) fc += f.c[i].active;
    if (fc > g_st.fingers_max) g_st.fingers_max = fc;

    static bool announced;
    if (!announced && fc) {
        announced = true;
        SerialLogger::Log("[kld-input] pointer bridge active\r\n");
        HwTrial::St st;
        if (HwTrial::GetState("touchpad", &st) && st.marked) HwTrial::Healthy("touchpad");
    }
    dispatch(ev, tpe_frame(&g_s, &g_cfg, &f, ev, 48));
    report_line(now);
    g_lock.Unlock();
    // 1: a simulated pad may play its test tracks
    static int tracks = -1;
    if (tracks < 0) tracks = cmdline_has("kurono.tp.tracks=1") ? 1 : 0;
    return tracks;
}

void Counts(uint32_t* reports, uint32_t* moves) { *reports = g_all_reports; *moves = g_all_moves; }

void Gone() {
    g_lock.Lock();
    if (g_init) {
        tpe_event ev[16];
        dispatch(ev, tpe_reset(&g_s, ev, 16));
        g_init = false;
        SerialLogger::Log("[tp] driver gone, pad state released\r\n");
    }
    g_lock.Unlock();
}

}  // namespace KldTouch
// end of file.
