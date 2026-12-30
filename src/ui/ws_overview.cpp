//  kurono os - workspace overview (see ws_overview.h)
#include "ws_overview.h"
#include "workspaces.h"
#include "window_manager.h"
#include "modern_draw.h"
#include "wm_motion.h"
#include "kss.h"
#include "ui_elements.h"
#include "app_icons.h"
#include "font.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/timer.h"
#include "../drivers/outputs.h"
#include "../drivers/serial.h"
#include "../system/kos.h"   // cmdline: kurono.wsovtest (self test)

namespace {

const int OPEN_MS  = 220;
const int CLOSE_MS = 150;
const int QMAX = 16;
const int KEY_TOGGLE = -1;       // queue entry: Super+Tab

// input thread -> desktop frame: the key hook only queues, the frame acts.
volatile int s_q[QMAX];
volatile int s_qh = 0, s_qt = 0;
volatile bool s_open = false;    // drawn (also while fading out)
volatile bool s_closing = false;
int s_swallow = 0;               // key whose release the hook still eats

uint32_t s_t0 = 0, s_tc = 0;     // open / close start (real ms)
bool s_manual = false;           // the touchpad's fingers set how far it is open
float s_manual_t = 0.0f;
int  s_sel = 0;                  // keyboard / hover selection (workspace index)
bool s_down_prev = false;
int  s_press_id = -1, s_press_ws = -1, s_press_x = 0, s_press_y = 0;
bool s_drag = false;
int  s_mx = 0, s_my = 0, s_last_mx = -1, s_last_my = -1;
bool s_want_grab = false;
int  s_grab_tries = 0;
uint32_t s_last_sig = 0;
bool s_drawn = false;
bool s_test_on = false, s_test_done = false;   // kurono.wsovtest=1
int  s_test_wait = 0;

void q_push(int v) {
    int t = s_qt;
    int nt = (t + 1) % QMAX;
    if (nt == s_qh) return;      // full: drop
    s_q[t] = v;
    s_qt = nt;
}

bool is_modifier(int k) {
    return k == (int)KEY_LSHIFT || k == (int)KEY_RSHIFT || k == (int)KEY_LCTRL || k == (int)KEY_RCTRL ||
           k == (int)KEY_LALT || k == (int)KEY_RALT || k == (int)KEY_LSUPER || k == (int)KEY_RSUPER;
}

// called from InputManager for every key edge (input thread). true = eaten.
bool key_hook(int key, bool pressed, bool shift, bool ctrl, bool alt, bool super) {
    if (!pressed) {
        if (s_swallow && key == s_swallow) { s_swallow = 0; return true; }
        return false;
    }
    if (!s_open) {
        if (key == (int)KEY_TAB && super && !alt && !ctrl) {
            q_push(KEY_TOGGLE);
            s_swallow = key;
            Graphics::MarkUIDirty();
            return true;
        }
        return false;
    }
    if (is_modifier(key)) return false;
    // Super+Ctrl+arrows (switch / take along) stay with the workspace code,
    // other Ctrl/Alt chords (console switch, ...) are not ours either.
    if (ctrl || alt) return false;
    if (key == (int)KEY_TAB && super) { q_push(KEY_TOGGLE); s_swallow = key; Graphics::MarkUIDirty(); return true; }
    int code = key;
    if (key == (int)KEY_TAB && shift) code = 0x1000;     // Shift+Tab = previous
    q_push(code);
    s_swallow = key;
    Graphics::MarkUIDirty();
    return true;          // while the overview is up it owns the keyboard
}

uint32_t accent() { return KSS::Sheet::LiveAccent(); }

bool anim_on() { return Workspaces::AnimationEnabled(); }

void itoa_small(int v, char* o) {
    char t[12]; int n = 0;
    if (v <= 0) { o[0] = '0'; o[1] = 0; return; }
    while (v > 0 && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    for (int i = 0; i < n; i++) o[i] = t[n - 1 - i];
    o[n] = 0;
}

void scat(char* d, const char* s, int cap) {
    int i = 0; while (d[i]) i++;
    for (int j = 0; s[j] && i < cap - 1; j++) d[i++] = s[j];
    d[i] = 0;
}

struct Lay {
    int ax, ay, aw, ah;          // area the cards live in (primary output, under the menu bar)
    int cols, rows, cw, ch, gap, lab;
    int x0, y0;
    int vw, vh;                  // the virtual desktop the windows are placed in
};

void layout(Lay& L) {
    int n = Workspaces::Count();
    if (n < 1) n = 1;
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    if (Outputs::Multi()) {
        const Output* po = Outputs::Get(0);
        if (po && po->connected && po->w > 0 && po->h > 0) { sw = po->w; sh = po->h; }
    }
    L.vw = WindowManager::GetScreenWidth();  if (L.vw < 1) L.vw = sw;
    L.vh = WindowManager::GetScreenHeight(); if (L.vh < 1) L.vh = sh;
    L.ax = 0;
    L.ay = WindowManager::GetDesktopY();
    L.aw = sw;
    int bottom = sh - 112;                       // the dock
    int dh = L.ay + WindowManager::GetDesktopH();
    if (dh > 0 && dh < bottom) bottom = dh;
    L.ah = bottom - L.ay;
    if (L.ah < 120) L.ah = 120;
    L.gap = 22; L.lab = 30;
    int pad = 48;
    int avail = L.aw - pad * 2;
    if (avail < 160) avail = L.aw;
    L.cols = n; L.rows = 1;
    int cw = (avail - L.gap * (n - 1)) / n;
    if (cw < 200 && n > 1) {
        L.cols = (n + 1) / 2; L.rows = 2;
        cw = (avail - L.gap * (L.cols - 1)) / L.cols;
    }
    if (cw > 440) cw = 440;
    // fit the height: rows of (card + label)
    for (;;) {
        int ch = cw * L.vh / L.vw;
        int total = L.rows * (ch + L.lab) + (L.rows - 1) * L.gap;
        if (total <= L.ah - 24 || cw <= 120) break;
        cw -= 8;
    }
    if (cw < 80) cw = 80;
    L.cw = cw;
    L.ch = cw * L.vh / L.vw;
    if (L.ch < 40) L.ch = 40;
    int total = L.rows * (L.ch + L.lab) + (L.rows - 1) * L.gap;
    L.x0 = L.ax + (L.aw - (L.cols * L.cw + (L.cols - 1) * L.gap)) / 2;
    L.y0 = L.ay + (L.ah - total) / 2 - 6;
    if (L.y0 < L.ay + 8) L.y0 = L.ay + 8;
}

// top-left of card k (the last row is centred when it holds fewer).
void card_xy(const Lay& L, int k, int* x, int* y) {
    int n = Workspaces::Count();
    int row = k / L.cols, col = k % L.cols;
    int in_row = L.cols;
    if (row == L.rows - 1) in_row = n - row * L.cols;
    int off = (L.cols - in_row) * (L.cw + L.gap) / 2;
    *x = L.x0 + off + col * (L.cw + L.gap);
    *y = L.y0 + row * (L.ch + L.lab + L.gap);
}

// where window w lands inside card (cx, cy): the window rect scaled by
// card/desktop, clipped to the card. false when nothing of it is left.
bool win_rect(const Lay& L, int cx, int cy, const Window* w, int* x, int* y, int* ww, int* hh,
              int* sx0, int* sy0, int* sx1, int* sy1) {
    long long x0 = w->x, y0 = w->y, x1 = (long long)w->x + w->w, y1 = (long long)w->y + w->h;
    long long ox0 = x0, oy0 = y0;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > L.vw) x1 = L.vw;
    if (y1 > L.vh) y1 = L.vh;
    if (x1 <= x0 || y1 <= y0 || w->w <= 0 || w->h <= 0) return false;
    *x = cx + (int)(x0 * L.cw / L.vw);
    *y = cy + (int)(y0 * L.ch / L.vh);
    int xe = cx + (int)(x1 * L.cw / L.vw), ye = cy + (int)(y1 * L.ch / L.vh);
    *ww = xe - *x; *hh = ye - *y;
    if (*ww < 3) *ww = 3;
    if (*hh < 3) *hh = 3;
    *sx0 = (int)(x0 - ox0); *sy0 = (int)(y0 - oy0);
    *sx1 = (int)(x1 - ox0); *sy1 = (int)(y1 - oy0);
    return true;
}

bool shown(const Window* w) {
    return w && w->state != WIN_CLOSED && w->state != WIN_MINIMIZED && w->visible;
}

// pointer -> workspace card (or -1) and the window under it (or -1).
void hit(const Lay& L, int mx, int my, int* ws, int* win) {
    *ws = -1; *win = -1;
    int n = Workspaces::Count();
    for (int k = 0; k < n; k++) {
        int cx, cy;
        card_xy(L, k, &cx, &cy);
        if (mx < cx || mx >= cx + L.cw || my < cy || my >= cy + L.ch + L.lab) continue;
        *ws = k;
        if (my >= cy + L.ch) return;
        int ids[WM_MAX_WINDOWS];
        int m = Workspaces::WindowsOn(k, ids, WM_MAX_WINDOWS);
        for (int i = m - 1; i >= 0; i--) {     // WindowsOn is bottom -> top: topmost first
            Window* w = WindowManager::GetWindow(ids[i]);
            if (!shown(w)) continue;
            int x, y, ww, hh, a, b, c, d;
            if (!win_rect(L, cx, cy, w, &x, &y, &ww, &hh, &a, &b, &c, &d)) continue;
            if (mx >= x && mx < x + ww && my >= y && my < y + hh) { *win = ids[i]; return; }
        }
        return;
    }
}

void dirty_all() {
    Graphics::MarkDirty(0, 0, Graphics::GetWidth(), Graphics::GetHeight());
    Graphics::MarkUIDirty();
}

float open_t() {
    if (s_manual) return s_manual_t;
    uint32_t now = Timer::GetRealMs();
    if (!anim_on()) return s_closing ? 0.0f : 1.0f;
    if (s_closing) {
        float c = Animation::EaseMs(now - s_tc, CLOSE_MS, Animation::EaseOutCubic);
        if (c < 0) c = 0;
        if (c > 1) c = 1;
        return 1.0f - c;
    }
    float t = Animation::EaseMs(now - s_t0, OPEN_MS, Animation::EaseOutCubic);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    return t;
}

// one window of a card: its cached thumbnail, or the app tile on a plain fill.
void draw_window(const Lay& L, int cx, int cy, const Window* w, int alpha, bool sticky) {
    int x, y, ww, hh, sx0, sy0, sx1, sy1;
    if (!win_rect(L, cx, cy, w, &x, &y, &ww, &hh, &sx0, &sy0, &sx1, &sy1)) return;
    const unsigned int* px = nullptr; int tw = 0, th = 0;
    bool have = WindowManager::TabThumb(w->id, &px, &tw, &th) && px && tw > 0 && th > 0;
    if (have) {
        // thumbnail covers the whole window; map the clipped part of it
        int a0 = (int)((long long)sx0 * tw / w->w), b0 = (int)((long long)sy0 * th / w->h);
        int a1 = (int)((long long)sx1 * tw / w->w), b1 = (int)((long long)sy1 * th / w->h);
        if (a1 <= a0) a1 = a0 + 1;
        if (b1 <= b0) b1 = b0 + 1;
        WMMotion::Snapshot sn;
        sn.px = (uint32_t*)px; sn.w = tw; sn.h = th;
        WMMotion::Blit(sn, a0, b0, a1 - a0, b1 - b0, x, y, ww, hh, alpha);
    } else {
        MDraw::RoundRect(x, y, ww, hh, 3, 0xFF2A2C3A, 0xFF1E2030, 235 * alpha / 255);
        int icon = w->app_icon >= 0 ? w->app_icon : AppIcons::IdForName(w->title);
        int isz = (ww < hh ? ww : hh) / 2;
        if (isz > 44) isz = 44;
        if (isz >= 14) MDraw::AppTile(icon, x + (ww - isz) / 2, y + (hh - isz) / 2, isz);
    }
    MDraw::RoundOutline(x, y, ww, hh, 3, 0xFFFFFFFF, 46 * alpha / 255);
    if (sticky && ww > 14 && hh > 14) {
        MDraw::Circle(x + ww - 6, y + 6, 3, accent(), alpha);
        MDraw::Circle(x + ww - 6, y + 6, 1, 0xFFFFFFFF, alpha);
    }
}

void go_to(int ws) {
    Workspaces::SwitchTo(ws);
}

void do_key(int code) {
    int n = Workspaces::Count();
    if (code == KEY_TOGGLE) { WsOverview::Toggle(); return; }
    if (!s_open || s_closing) return;
    Lay L; layout(L);
    if (code == (int)KEY_ESC) { WsOverview::Close(); return; }
    if (code == (int)KEY_ENTER) { go_to(s_sel); WsOverview::Close(); return; }
    if (code == (int)KEY_LEFT)  { s_sel = (s_sel + n - 1) % n; return; }
    if (code == (int)KEY_RIGHT || code == (int)KEY_TAB) { s_sel = (s_sel + 1) % n; return; }
    if (code == 0x1000) { s_sel = (s_sel + n - 1) % n; return; }
    if (code == (int)KEY_UP)    { if (s_sel - L.cols >= 0) s_sel -= L.cols; return; }
    if (code == (int)KEY_DOWN)  { if (s_sel + L.cols < n) s_sel += L.cols; return; }
    if (code >= (int)KEY_1 && code <= (int)KEY_9) {
        int d = code - (int)KEY_1;
        if (d < n) { s_sel = d; go_to(d); WsOverview::Close(); }
        return;
    }
}

}  // namespace

namespace WsOverview {

void Init() {
    Workspaces::SetOverviewKeyHandler(key_hook);
    Workspaces::SetOverviewOpenFn(IsOpen);
    const char* cl = Kos::Cmdline();
    static const char tok[] = "kurono.wsovtest=1";
    for (const char* q = cl; q && *q; q++) {
        if (q != cl && q[-1] != ' ') continue;
        int i = 0;
        while (tok[i] && q[i] == tok[i]) i++;
        if (!tok[i] && (q[i] == 0 || q[i] == ' ')) s_test_on = true;
    }
}

bool IsOpen() { return s_open; }

void Open() {
    if (s_open && !s_closing) return;
    s_open = true;
    s_closing = false;
    s_t0 = Timer::GetRealMs();
    s_sel = Workspaces::Current();
    s_drag = false; s_press_id = -1; s_press_ws = -1;
    s_down_prev = true;              // the press that is still held is not ours
    s_want_grab = true; s_grab_tries = 0;
    s_drawn = false;
    s_last_mx = -1;
    dirty_all();
}

void OpenForTest() { Open(); }

void Close() {
    if (!s_open || s_closing) return;
    s_closing = true;
    s_tc = Timer::GetRealMs();
    s_drag = false; s_press_id = -1;
    dirty_all();
}

void Toggle() {
    s_manual = false;
    if (s_open && !s_closing) Close(); else Open();
}

bool SwipeBegin(bool opening) {
    if (opening) {
        if (s_open && !s_closing) return false;
        s_manual = true; s_manual_t = 0.0f;
        Open();
    } else {
        if (!s_open || s_closing) return false;
        s_manual = true; s_manual_t = 1.0f;
        s_drag = false; s_press_id = -1;
    }
    dirty_all();
    return true;
}

void SwipeTo(float t) {
    if (!s_manual) return;
    s_manual_t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    dirty_all();
}

void SwipeEnd(bool open) {
    if (!s_manual) return;
    const float t = s_manual_t;
    s_manual = false;
    const uint32_t now = Timer::GetRealMs();
    // the ease goes on from where the fingers left it: find the time on the curve
    const float want = open ? t : 1.0f - t;
    int lo = 0, hi = open ? OPEN_MS : CLOSE_MS;
    const int dur = hi;
    for (int k = 0; k < 10; k++) {
        const int mid = (lo + hi) / 2;
        if (Animation::EaseMs((uint32_t)mid, dur, Animation::EaseOutCubic) < want) lo = mid; else hi = mid;
    }
    if (open) { s_t0 = now - (uint32_t)lo; s_closing = false; }
    else { s_closing = true; s_tc = now - (uint32_t)lo; }
    dirty_all();
}

bool Animating() {
    if (!s_open) return false;
    uint32_t now = Timer::GetRealMs();
    if (s_closing || s_want_grab) return true;
    return now - s_t0 < (uint32_t)OPEN_MS + 40;
}

// the pointer half of HandleInput, also driven by the self test with scripted
// positions. true = swallowed.
static bool pointer_step(int mx, int my, bool mouse_down, bool clicked) {
    if (!s_open) { s_down_prev = mouse_down; return false; }
    s_mx = mx; s_my = my;
    if (s_closing) { s_down_prev = mouse_down; return true; }

    Lay L; layout(L);
    int hws, hwin;
    hit(L, mx, my, &hws, &hwin);
    if (mx != s_last_mx || my != s_last_my) {
        if (s_last_mx >= 0 && hws >= 0) s_sel = hws;
        s_last_mx = mx; s_last_my = my;
        if (s_drag) dirty_all();
    }
    bool released = s_down_prev && !mouse_down;
    if (clicked && !s_down_prev) {
        s_press_ws = hws; s_press_id = hwin; s_press_x = mx; s_press_y = my; s_drag = false;
        if (hws < 0) {                      // empty space: close
            Close();
            s_down_prev = mouse_down;
            return true;
        }
    }
    if (mouse_down && s_press_id >= 0 && !s_drag) {
        int dx = mx - s_press_x, dy = my - s_press_y;
        if (dx * dx + dy * dy > 36) {
            Window* w = WindowManager::GetWindow(s_press_id);
            if (w && !Workspaces::IsSticky(s_press_id)) { s_drag = true; dirty_all(); }
            else s_press_id = -1;           // a sticky window is on every workspace: no drag
        }
    }
    if (released) {
        if (s_drag) {
            if (hws >= 0 && hws != s_press_ws && s_press_id >= 0) Workspaces::MoveWindow(s_press_id, hws);
            s_drag = false; s_press_id = -1; s_press_ws = -1;
            dirty_all();
        } else if (s_press_ws >= 0 && hws == s_press_ws) {
            int id = (s_press_id >= 0 && hwin == s_press_id) ? s_press_id : -1;
            go_to(s_press_ws);
            if (id >= 0) {
                Window* w = WindowManager::GetWindow(id);
                if (w && w->state == WIN_MINIMIZED) WindowManager::Unminimize(id);
                WindowManager::Focus(id);
            }
            s_press_id = -1; s_press_ws = -1;
            Close();
        } else {
            s_press_id = -1; s_press_ws = -1;
        }
    }
    s_down_prev = mouse_down;
    return true;
}

// kurono.wsovtest=1 (with kurono.wstest=overview, which seeds windows and opens the
// overview): once the fade is done, drives pointer_step with scripted positions:
// press a window thumbnail, drag it onto another card, drop (it must move there),
// then click it (the overview must go to that workspace, focus the window and
// start closing). prints [wsovtest] PASS or FAIL why.
static void ovtest_log(const char* a, const char* b) {
    SerialLogger::Log(a); if (b) SerialLogger::Log(b); SerialLogger::Log("\r\n");
}
static void ovtest_run() {
    int fails = 0;
    auto fail = [&](const char* why) { fails++; ovtest_log("[wsovtest] FAIL ", why); };
    Lay L; layout(L);
    int n = Workspaces::Count();
    int src_ws = -1, src_id = -1;
    for (int k = 0; k < n && src_id < 0; k++) {
        int ids[WM_MAX_WINDOWS];
        int m = Workspaces::WindowsOn(k, ids, WM_MAX_WINDOWS);
        for (int i = m - 1; i >= 0; i--) {
            Window* w = WindowManager::GetWindow(ids[i]);
            if (shown(w) && !Workspaces::IsSticky(ids[i])) { src_ws = k; src_id = ids[i]; break; }
        }
    }
    if (src_id < 0 || n < 2) { fail("no window or one workspace"); ovtest_log("[wsovtest] FAIL (setup)", nullptr); return; }
    int dst_ws = n > 2 ? (src_ws + 2) % n : (src_ws + 1) % n;
    Window* w = WindowManager::GetWindow(src_id);
    int cx, cy, x, y, ww, hh, a, b, c, d;
    card_xy(L, src_ws, &cx, &cy);
    if (!win_rect(L, cx, cy, w, &x, &y, &ww, &hh, &a, &b, &c, &d)) { fail("window has no rect in its card"); return; }
    int px = x + ww / 2, py = y + hh / 2;
    int hws, hwin;
    hit(L, px, py, &hws, &hwin);
    if (hws != src_ws || hwin != src_id) fail("hit test missed the window thumbnail");
    int dx0, dy0;
    card_xy(L, dst_ws, &dx0, &dy0);
    int tx = dx0 + L.cw / 2, ty = dy0 + L.ch / 2;

    pointer_step(px, py, false, false);
    pointer_step(px, py, true, true);
    if (s_press_id != src_id) fail("press did not pick the window");
    pointer_step(px + 3, py + 2, true, false);
    if (s_drag) fail("drag started inside the threshold");
    pointer_step(tx, ty, true, false);
    if (!s_drag) fail("drag did not start");
    pointer_step(tx, ty, false, false);
    if (s_drag) fail("drag state left after the drop");
    if (Workspaces::OfWindow(src_id) != dst_ws) fail("the drop did not move the window");
    if (Workspaces::Current() == dst_ws && dst_ws != src_ws) fail("the drop switched workspace");

    // click the window in its new card: go there, focus it, start closing
    Lay L2; layout(L2);
    card_xy(L2, dst_ws, &cx, &cy);
    w = WindowManager::GetWindow(src_id);
    if (!w || !win_rect(L2, cx, cy, w, &x, &y, &ww, &hh, &a, &b, &c, &d)) { fail("moved window has no rect"); }
    else {
        px = x + ww / 2; py = y + hh / 2;
        pointer_step(px, py, false, false);
        pointer_step(px, py, true, true);
        pointer_step(px, py, false, false);
        if (Workspaces::Current() != dst_ws) fail("click on a window did not go to its workspace");
        if (WindowManager::GetFocusedWindow() != w) fail("click on a window did not focus it");
        if (!s_closing) fail("the overview did not start closing");
    }
    // a click on empty space (reopen first) closes
    if (!fails) ovtest_log("[wsovtest] PASS", nullptr);
    else ovtest_log("[wsovtest] FAIL total ", fails > 9 ? "many" : "see above");
}

bool HandleInput(int mx, int my, bool mouse_down, bool clicked, char key) {
    (void)key;
    if (Workspaces::TakeOverviewToggle()) Toggle();
    while (s_qh != s_qt) {
        int v = s_q[s_qh];
        s_qh = (s_qh + 1) % QMAX;
        do_key(v);
    }
    return pointer_step(mx, my, mouse_down, clicked);
}

void Render() {
    if (!s_open) return;
    uint32_t now = Timer::GetRealMs();
    if (s_closing && now - s_tc >= (uint32_t)CLOSE_MS) {
        s_open = false; s_closing = false; s_drawn = false;
        Workspaces::RehomeFocus();   // a window moved away while open must not keep hidden focus
        dirty_all();
        return;
    }
    // the scene under the overview is whole now: take the current workspace's
    // thumbnails before the dim goes over it (the others keep their cache).
    if (s_want_grab) {
        int gx, gy, gw, gh;
        int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
        bool whole = !Graphics::GetScissor(gx, gy, gw, gh) ||
                     (gx <= 0 && gy <= 0 && gx + gw >= sw && gy + gh >= sh);
        if (whole || ++s_grab_tries > 20) {
            WindowManager::GrabVisibleThumbnails();
            s_want_grab = false;
        } else {
            dirty_all();
        }
    }

    if (s_test_on && !s_test_done && !s_closing && now - s_t0 > 1500u && !s_want_grab) {
        // wait for the scripted seed (windows on 2+ workspaces); give up after ~30 s
        int busy = 0;
        for (int k = 0; k < Workspaces::Count(); k++) if (Workspaces::CountOn(k) > 0) busy++;
        if (busy >= 2 || ++s_test_wait > 1800) { s_test_done = true; ovtest_run(); return; }
    }

    float t = open_t();
    int fade = (int)(255.0f * t);
    int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    Graphics::FillRectAlpha(0, 0, sw, sh, (uint8_t)(176 * fade / 255), 0xFF000000u);

    Lay L; layout(L);
    int n = Workspaces::Count();
    int cur = Workspaces::Current();
    int rise = (int)((1.0f - t) * 16.0f);
    int hws = -1, hwin = -1;
    hit(L, s_mx, s_my, &hws, &hwin);
    const uint32_t ac = accent();
    int drop_ws = (s_drag && hws >= 0 && hws != s_press_ws) ? hws : -1;

    uint32_t sig = 2166136261u;
    auto mix = [&](uint32_t v) { sig = (sig ^ v) * 16777619u; };
    mix((uint32_t)n); mix((uint32_t)cur); mix((uint32_t)s_sel); mix((uint32_t)(s_drag ? s_mx * 4099 + s_my : 0));
    mix((uint32_t)(drop_ws + 1)); mix((uint32_t)(s_drawn ? 1 : 0));

    for (int k = 0; k < n; k++) {
        int cx, cy;
        card_xy(L, k, &cx, &cy);
        cy += rise;
        bool is_cur = k == cur;
        bool hot = k == s_sel;
        WMMotion::SoftShadow((float)cx, (float)cy, (float)L.cw, (float)L.ch, 10.0f, 18.0f, 6.0f, 110 * fade / 255, false);
        MDraw::RoundRect(cx, cy, L.cw, L.ch, 10, 0xFF2D3048, 0xFF171926, 250 * fade / 255);
        if (hot) MDraw::RoundRect(cx, cy, L.cw, L.ch, 10, 0xFFFFFFFF, 12 * fade / 255);
        if (k == drop_ws) MDraw::RoundRect(cx, cy, L.cw, L.ch, 10, ac, 70 * fade / 255);

        int ids[WM_MAX_WINDOWS];
        int m = Workspaces::WindowsOn(k, ids, WM_MAX_WINDOWS);
        int shown_n = 0;
        for (int i = 0; i < m; i++) {              // bottom first
            Window* w = WindowManager::GetWindow(ids[i]);
            if (!shown(w)) continue;
            shown_n++;
            mix((uint32_t)ids[i]); mix((uint32_t)(w->x * 31 + w->y)); mix((uint32_t)(w->w * 17 + w->h));
            if (s_drag && ids[i] == s_press_id) {
                // the window being dragged leaves a faint place holder behind
                draw_window(L, cx, cy, w, 70 * fade / 255, false);
                continue;
            }
            draw_window(L, cx, cy, w, fade, Workspaces::IsSticky(ids[i]));
        }
        if (shown_n == 0) {
            const char* e = "Empty";
            int ew = FontTTF::MeasureText(13.0f, e, false);
            FontTTF::DrawText(cx + (L.cw - ew) / 2, cy + L.ch / 2 - 8, 13.0f, e, MDraw::Mix(0xFF1E2030, 0xFF8A8FA8, fade), false);
        }
        mix((uint32_t)shown_n);

        // frame: the current workspace in the accent colour, a hovered one lighter
        if (is_cur) {
            MDraw::RoundOutline(cx - 2, cy - 2, L.cw + 4, L.ch + 4, 12, ac, 255 * fade / 255);
            MDraw::RoundOutline(cx - 1, cy - 1, L.cw + 2, L.ch + 2, 11, ac, 255 * fade / 255);
        } else {
            MDraw::RoundOutline(cx, cy, L.cw, L.ch, 10, 0xFFFFFFFF, (hot ? 90 : 30) * fade / 255);
        }

        // label: "Workspace 2" and the window count
        char lab[24]; lab[0] = 0;
        scat(lab, "Workspace ", sizeof(lab));
        char nb[12]; itoa_small(k + 1, nb);
        scat(lab, nb, sizeof(lab));
        uint32_t lc = is_cur ? 0xFFFFFFFFu : 0xFFD6D9E8u;
        lc = MDraw::Mix(0xFF101018, lc, fade);
        FontTTF::DrawText(cx + 4, cy + L.ch + 8, 13.5f, lab, lc, is_cur);
        char cnt[16]; cnt[0] = 0;
        itoa_small(shown_n, nb);
        scat(cnt, nb, sizeof(cnt));
        scat(cnt, shown_n == 1 ? " window" : " windows", sizeof(cnt));
        int cwid = FontTTF::MeasureText(12.0f, cnt, false);
        FontTTF::DrawText(cx + L.cw - cwid - 4, cy + L.ch + 10, 12.0f, cnt, MDraw::Mix(0xFF101018, 0xFF9CA1BA, fade), false);
    }

    // the dragged window follows the pointer, a little larger than in its card
    if (s_drag && s_press_id >= 0) {
        Window* w = WindowManager::GetWindow(s_press_id);
        if (w) {
            int gw = w->w * L.cw / L.vw * 5 / 4, gh = w->h * L.ch / L.vh * 5 / 4;
            if (gw < 40) gw = 40;
            if (gh < 28) gh = 28;
            int gx = s_mx - gw / 2, gy = s_my - gh / 2;
            WMMotion::SoftShadow((float)gx, (float)gy, (float)gw, (float)gh, 6.0f, 16.0f, 8.0f, 120, false);
            const unsigned int* px = nullptr; int tw = 0, th = 0;
            if (WindowManager::TabThumb(w->id, &px, &tw, &th) && px && tw > 0 && th > 0) {
                WMMotion::Snapshot sn;
                sn.px = (uint32_t*)px; sn.w = tw; sn.h = th;
                WMMotion::Blit(sn, 0, 0, tw, th, gx, gy, gw, gh, 235);
            } else {
                MDraw::RoundRect(gx, gy, gw, gh, 4, 0xFF2A2C3A, 0xFF1E2030, 235);
                int icon = w->app_icon >= 0 ? w->app_icon : AppIcons::IdForName(w->title);
                int isz = (gw < gh ? gw : gh) / 2;
                if (isz > 48) isz = 48;
                if (isz >= 14) MDraw::AppTile(icon, gx + (gw - isz) / 2, gy + (gh - isz) / 2, isz);
            }
            MDraw::RoundOutline(gx, gy, gw, gh, 4, ac, 230);
        }
    }

    // hint under the cards
    {
        const char* hint = "Click a workspace or a window. Drag a window onto another workspace to move it. Esc closes.";
        int hw = FontTTF::MeasureText(12.5f, hint, false);
        int hy = L.y0 + L.rows * (L.ch + L.lab) + (L.rows - 1) * L.gap + 14;
        if (hy + 16 < L.ay + L.ah + 40 && hw < sw - 40)
            FontTTF::DrawText((sw - hw) / 2, hy, 12.5f, hint, MDraw::Mix(0xFF101018, 0xFF9CA1BA, fade), false);
    }

    // damage: the whole output while it fades or when anything on it changed
    bool animating = (t < 1.0f) || s_closing;
    if (animating || !s_drawn || sig != s_last_sig) {
        Graphics::MarkDirty(0, 0, sw, sh);
        Graphics::MarkUIDirty();
    }
    // the gui loop only draws when something asks: keep frames coming through
    // the fade (and while the first thumbnails are still being grabbed)
    if (animating || s_want_grab) Graphics::RequestFrameAt(Timer::GetRealMs() + 1);
    s_last_sig = sig;
    s_drawn = true;
}

}  // namespace WsOverview
