// the ringing panel, a small window that stays on top while an alarm or a timer rings. Kernel build
// only. AlarmService::Tick calls ClockRingPanel::Pump() on the gui thread every pass. Pump opens the
// panel when something rings, keeps it above the other windows without taking keyboard focus, and
// closes it once the ring is over.
#include "clock_ring.h"
#include "clock_api.h"
#include "../kui/kui.h"
#include "../ui/window_manager.h"
#include "../system/ui_config.h"

namespace {

typedef uint32_t U32;
const int SIN60[60] = {
    0,105,208,309,407,500,588,669,743,809,866,914,951,978,995,1000,995,978,951,914,866,809,743,669,588,500,407,309,208,105,
    0,-105,-208,-309,-407,-500,-588,-669,-743,-809,-866,-914,-951,-978,-995,-1000,-995,-978,-951,-914,-866,-809,-743,-669,-588,-500,-407,-309,-208,-105
};

kui::Window* g_panel = nullptr;
void* g_handler = nullptr;
U32 g_raise_ms = 0;

char* put_s(char* p, const char* s) { while (*s) *p++ = *s++; return p; }
char* put_i(char* p, int v) {
    char t[12]; int n = 0;
    if (v < 0) v = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 11);
    while (n) *p++ = t[--n];
    return p;
}
char* put_2(char* p, int v) { *p++ = (char)('0' + (v / 10) % 10); *p++ = (char)('0' + v % 10); return p; }

struct RingPanel : kui::AppHandler {
    int hov = 0;                 // 1 snooze, 2 dismiss
    U32 t0 = 0;
    kui::Rect snooze_r = {0, 0, 0, 0}, dismiss_r = {0, 0, 0, 0};

    ~RingPanel() override {
        if (g_handler == this) { g_handler = nullptr; g_panel = nullptr; }
    }

    void OnCreate(kui::Window& w) override {
        t0 = kui::NowMs();
        w.RequestAnimationFrame();
        kui::Log("clockring", "open");
    }

    static bool In(const kui::Rect& r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

    bool OnClose(kui::Window& w) override { (void)w; return false; }   // only the two buttons end a ring

    bool OnEvent(kui::Window& w, const kui::Event& e) override {
        (void)w;
        switch (e.type) {
        case kui::EventType::PointerMove: {
            int h = In(snooze_r, e.x, e.y) ? 1 : (In(dismiss_r, e.x, e.y) ? 2 : 0);
            if (h == hov) return false;
            hov = h;
            return true;
        }
        case kui::EventType::PointerLeave:
            if (!hov) return false;
            hov = 0;
            return true;
        case kui::EventType::Click:
            if (In(snooze_r, e.x, e.y)) { ClockApi::Snooze(); return true; }
            if (In(dismiss_r, e.x, e.y)) { ClockApi::Dismiss(); return true; }
            return false;
        case kui::EventType::KeyDown:
            if (e.key == kui::K_ENTER || e.key == '\r' || e.key == ' ' || e.key == kui::K_ESC) { ClockApi::Dismiss(); return true; }
            if (e.key == 's' || e.key == 'S') { ClockApi::Snooze(); return true; }
            return false;
        default:
            return false;
        }
    }

    void OnFrame(kui::Window& win, kui::Canvas& c, U32 now_ms) override {
        const kui::Palette& P = kui::CurrentTheme().pal;
        int W = c.Width(), H = c.Height();
        U32 bg = P.dark ? 0xFF1F1F26 : 0xFFF5F5F7;
        const kui::Theme& T = kui::CurrentTheme();
        if (kui::Themed(T)) bg = T.app.win;
        U32 txt = P.text, txt2 = P.text2;
        c.FillRect(0, 0, W, H, bg);

        ClockApi::RingState rs;
        bool ringing = ClockApi::Ring(&rs);
        ClockApi::NowInfo ni = {};
        ClockApi::Now(&ni);
        bool timer = rs.kind == ClockApi::RING_TIMER;

        // a pulsing amber badge with a clock face, two soft rings spreading out of it (clock-sn)
        int cx = 66, cy = H / 2 - 18, r = 26;
        U32 amber = 0xFFFF9F0A;
        U32 ph = (now_ms - t0) % 1400u;
        for (int k = 0; k < 2; k++) {
            U32 pk = (ph + (U32)k * 700u) % 1400u;
            int rr = r + (int)(pk * 22u / 1400u);
            int al = 110 - (int)(pk * 110u / 1400u);
            c.RoundOutline(cx - rr, cy - rr, 2 * rr, 2 * rr, rr, amber, al);
        }
        c.Circle(cx, cy, r, amber, 255);
        c.Circle(cx, cy, r - 4, 0xFFFFFFFF, 255);
        for (int i = 0; i < 12; i += 3) {
            int idx = i * 5;
            c.FillRect(cx + (r - 8) * SIN60[idx] / 1000 - 1, cy - (r - 8) * SIN60[(idx + 15) % 60] / 1000 - 1, 3, 3, 0xFF8E8E93);
        }
        // the hands tick with the time of day, the whole badge shakes a little like a bell (clock-sn)
        int hi = ((ni.h % 12) * 5 + ni.m / 12) % 60;
        c.DrawLine(cx, cy, cx + (r * 5 / 10) * SIN60[hi] / 1000, cy - (r * 5 / 10) * SIN60[(hi + 15) % 60] / 1000, 0xFF1C1C1E, 3);
        c.DrawLine(cx, cy, cx + (r * 72 / 100) * SIN60[ni.m % 60] / 1000, cy - (r * 72 / 100) * SIN60[(ni.m + 15) % 60] / 1000, 0xFF1C1C1E, 2);
        c.Circle(cx, cy, 3, amber, 255);

        int tx = 118;
        // what rings: "ALARM" / "TIMER", then the time or "Time's up", then the label (clock-sn)
        c.Text(tx, 24, kui::Face::SansBold, 12.0f, timer ? "TIMER" : "ALARM", amber);
        char big[24];
        if (timer) { char* p = put_s(big, "Time's up"); *p = 0; }
        else if (ni.h24) { char* p = put_2(big, ni.h); *p++ = ':'; p = put_2(p, ni.m); *p = 0; }
        else { int h12 = ni.h % 12; if (h12 == 0) h12 = 12; char* p = put_i(big, h12); *p++ = ':'; p = put_2(p, ni.m); p = put_s(p, ni.h >= 12 ? " PM" : " AM"); *p = 0; }
        c.Text(tx, 42, kui::Face::SansBold, 38.0f, big, txt);
        char lab[48];
        { char* p = lab; if (rs.label[0]) p = put_s(p, rs.label); else p = put_s(p, timer ? "Timer" : "Alarm"); *p = 0; }
        c.TextFit(tx, 90, kui::Face::Sans, 16.0f, lab, txt, W - tx - 18);
        // ringing for mm:ss, and what else is waiting (clock-sn)
        {
            int el = ni.utc_s - rs.since_utc;
            if (el < 0) el = 0;
            char t2[48]; char* p = put_s(t2, "ringing for ");
            p = put_i(p, el / 60); *p++ = ':'; p = put_2(p, el % 60);
            if (rs.count > 1) { p = put_s(p, "   +"); p = put_i(p, rs.count - 1); p = put_s(p, " more waiting"); }
            *p = 0;
            c.TextFit(tx, 114, kui::Face::Sans, 13.0f, t2, txt2, W - tx - 18);
        }

        // buttons (clock-sn)
        int bh = 38, by = H - bh - 18;
        int bw = (W - 18 * 2 - 12) / 2;
        snooze_r = kui::Rect{ 18, by, bw, bh };
        dismiss_r = kui::Rect{ 18 + bw + 12, by, bw, bh };
        U32 sn = P.dark ? 0xFF3A3B44 : 0xFFE0E0E6;
        if (hov == 1) sn = kui::Mix(sn, txt, 28);
        U32 dm = P.accent;
        if (kui::Themed(T)) sn = T.app.card;
        if (hov == 2) dm = kui::Mix(dm, 0xFFFFFFFF, 30);
        c.RoundRect(snooze_r.x, snooze_r.y, snooze_r.w, snooze_r.h, bh / 2, sn, 255);
        c.RoundRect(dismiss_r.x, dismiss_r.y, dismiss_r.w, dismiss_r.h, bh / 2, dm, 255);
        const char* sl = "Snooze";
        const char* dl = "Dismiss";
        c.Text(snooze_r.x + snooze_r.w / 2 - kui::MeasureWidth(kui::Face::SansBold, 15.0f, sl) / 2, by + bh / 2 - 9, kui::Face::SansBold, 15.0f, sl, txt);
        c.Text(dismiss_r.x + dismiss_r.w / 2 - kui::MeasureWidth(kui::Face::SansBold, 15.0f, dl) / 2, by + bh / 2 - 9, kui::Face::SansBold, 15.0f, dl, kui::Themed(T) ? T.app.accent_ink : 0xFFFFFFFF);
        (void)ringing;
        win.RequestFrameAt(now_ms + 33);   // the rings animate at about 30 fps while the panel is up (clock-sn)
    }
};

kui::WindowSpec ring_spec() {
    kui::WindowSpec s;
    s.title = "Clock";
    s.app_id = "clockring";
    s.w = 400; s.h = 190;
    s.min_w = 400; s.min_h = 190;
    kui::Size sz = kui::ScreenSize(nullptr);
    s.x = sz.w > 0 ? (sz.w - 400) / 2 : -1;
    s.y = 90;
    s.resizable = false;
    s.closable = false;
    s.bg = kui::CurrentTheme().pal.dark ? 0xFF1F1F26 : 0xFFF5F5F7;
    s.app_icon = -1;
    return s;
}

// the wm window behind the panel, or null (compares the kui window's backend pointer) (clock-sn)
::Window* wm_window() {
    if (!g_panel) return nullptr;
    ::Window* wl = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wl[i].state != WIN_CLOSED && wl[i].user_data == (void*)g_panel->impl) return &wl[i];
    return nullptr;
}

}  // namespace

namespace ClockRingPanel {

void Pump() {
    ClockApi::RingState rs;
    bool ringing = ClockApi::Ring(&rs);
    if (!ringing) {
        if (g_panel) {
            kui::Window* w = g_panel;
            g_panel = nullptr; g_handler = nullptr;   // the handler is freed by the backend after Close
            w->Close();
        }
        return;
    }
    if (!g_panel) {
        RingPanel* h = new RingPanel;
        g_handler = h;
        g_panel = kui::OpenWindow(ring_spec(), h);
        if (!g_panel) { g_handler = nullptr; return; }
        g_panel->Raise();
        g_raise_ms = kui::NowMs();
        return;
    }
    // keep it above every other window, without taking the keyboard focus again (clock-sn)
    U32 now = kui::NowMs();
    if (now - g_raise_ms < 250u) return;
    ::Window* mw = wm_window();
    if (!mw) { g_panel = nullptr; g_handler = nullptr; return; }
    if (mw->state == WIN_MINIMIZED) { WindowManager::Unminimize(mw->id); g_raise_ms = now; return; }
    int top = -1;
    ::Window* wl = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wl[i].state != WIN_CLOSED && wl[i].state != WIN_MINIMIZED && wl[i].z_order > top) top = wl[i].z_order;
    if (mw->z_order < top) { WindowManager::BringToFront(mw->id); g_raise_ms = now; }
}

}  // namespace ClockRingPanel

// end (clock-sn)
