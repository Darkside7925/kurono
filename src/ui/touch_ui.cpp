// touchpad gestures for the desktop, see touch_ui.h.

#include "touch_ui.h"
#include "workspaces.h"
#include "ws_overview.h"
#include "wayland_server.h"
#include "lockscreen.h"
#include "../drivers/timer.h"
#include "../drivers/mouse.h"
#include "../drivers/serial.h"
#include "../drivers/graphics.h"
#include "../system/ui_config.h"
#include "../proc/spinlock.h"

namespace TouchUI {
namespace {

struct Msg { int kind, phase, a, b, c, d; uint32_t ms; };
constexpr int QN = 128;
Msg g_q[QN];
int g_head, g_tail;
Spinlock g_lock;

// the swipe in progress
enum What { NONE, DECIDING, WORKSPACES, OVERVIEW, TO_APP, IGNORE };
int g_what = NONE, g_fingers;
int g_tx, g_ty;                 // um moved so far
bool g_over_opening;

constexpr int DECIDE_UM = 4000;       // direction is chosen past this
constexpr int WS_UM = 60000;          // one workspace of finger travel
constexpr int OVERVIEW_UM = 45000;    // the overview fully open

int abs_i(int v) { return v < 0 ? -v : v; }

bool pop(Msg& m) {
    SpinLockGuard g(g_lock);
    if (g_head == g_tail) return false;
    m = g_q[g_head];
    g_head = (g_head + 1) % QN;
    return true;
}

void log_swipe(const char* what, int v) {
    SerialLogger::Log("[tp] swipe "); SerialLogger::Log(what); SerialLogger::Log(" "); SerialLogger::LogDec(v); SerialLogger::Log("\r\n");
}

void to_app(int kind, int phase, int fingers, int a, int b, int c, int d, int gx, int gy) {
    if (!UIConfig::Int("input.app_gestures", 1)) return;
    WaylandServer::PadGesture(gx, gy, kind, phase, fingers, a, b, c, d);
}

// um of fingers to surface pixels, about 10 a millimetre
int um_px(int um) { return um / 100; }

void swipe(const Msg& m, int gx, int gy) {
    if (m.phase == BEGIN) {
        g_fingers = m.a;
        g_tx = g_ty = 0;
        g_what = UIConfig::Int("input.gestures", 1) ? DECIDING : TO_APP;
        if (g_what == TO_APP) to_app(SWIPE, BEGIN, g_fingers, 0, 0, 0, 0, gx, gy);
        return;
    }
    if (m.phase == UPDATE) {
        g_tx += m.b; g_ty += m.c;
        if (g_what == DECIDING && (abs_i(g_tx) > DECIDE_UM || abs_i(g_ty) > DECIDE_UM)) {
            const bool horiz = abs_i(g_tx) > abs_i(g_ty);
            const bool open = WsOverview::IsOpen();
            if (horiz && !open && Workspaces::SwipeBegin()) g_what = WORKSPACES;
            else if (!horiz && (g_ty < 0) != open && WsOverview::SwipeBegin(!open)) { g_what = OVERVIEW; g_over_opening = !open; }
            else g_what = IGNORE;
            log_swipe(g_what == WORKSPACES ? "workspaces fingers" : g_what == OVERVIEW ? (g_over_opening ? "overview-open fingers" : "overview-close fingers") : "none fingers", g_fingers);
        }
        if (g_what == WORKSPACES)
            // fingers to the left bring the workspace on the right
            Workspaces::SwipeTo(-(float)g_tx / (float)WS_UM);
        else if (g_what == OVERVIEW) {
            float t = (float)(g_over_opening ? -g_ty : g_ty) / (float)OVERVIEW_UM;
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            WsOverview::SwipeTo(g_over_opening ? t : 1.0f - t);
        } else if (g_what == TO_APP)
            to_app(SWIPE, UPDATE, g_fingers, um_px(m.b), um_px(m.c), 0, 0, gx, gy);
        return;
    }
    // END
    const bool cancelled = m.a != 0;
    if (g_what == WORKSPACES) {
        const float v = -(float)m.b / (float)WS_UM;            // workspaces per second
        const int got = Workspaces::SwipeEnd(v, cancelled);
        log_swipe("workspaces end at", got);
    } else if (g_what == OVERVIEW) {
        float t = (float)(g_over_opening ? -g_ty : g_ty) / (float)OVERVIEW_UM;
        const int vy = g_over_opening ? -m.c : m.c;
        bool go = !cancelled && (t > 0.4f || (t > 0.08f && vy > 80000));
        if (vy < -80000) go = false;
        const bool open = g_over_opening ? go : !go;
        WsOverview::SwipeEnd(open);
        log_swipe("overview end open=", open);
    } else if (g_what == TO_APP)
        to_app(SWIPE, END, g_fingers, m.a, 0, 0, 0, gx, gy);
    g_what = NONE;
}

}  // namespace

void Post(int kind, int phase, int a, int b, int c, int d) {
    {
        SpinLockGuard g(g_lock);
        const int next = (g_tail + 1) % QN;
        if (next == g_head) {
            // full: updates merge into the last one, begins and ends are never lost
            if (phase == UPDATE) return;
            g_head = (g_head + 1) % QN;
        }
        g_q[g_tail] = Msg{ kind, phase, a, b, c, d, Timer::GetRealMs() };
        g_tail = next;
    }
    Mouse::PokePump();
}

void Pump(int gx, int gy) {
    Msg m;
    for (int i = 0; i < QN && pop(m); i++) {
        // the lock screen takes no gestures, and one that waited while nobody pumped is stale
        if (LockScreen::IsUp() || Timer::GetRealMs() - m.ms > 800) {
            if (m.kind == SWIPE && g_what != NONE) { Msg e = m; e.phase = END; e.a = 1; swipe(e, gx, gy); }
            continue;
        }
        if (m.kind == SWIPE) swipe(m, gx, gy);
        else if (m.kind == PINCH)
            to_app(PINCH, m.phase, m.phase == BEGIN ? m.a : 2, m.phase == UPDATE ? um_px(m.a) : m.a, um_px(m.b), m.c, m.d, gx, gy);
        else to_app(HOLD, m.phase, m.a, m.a, 0, 0, 0, gx, gy);
        Graphics::MarkUIDirty();
    }
}

}  // namespace TouchUI
// end of file.
