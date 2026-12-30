// the small window that shows the test guest's screen, one line about the work,
// how far it is, and Stop. it opens by itself, never takes the keyboard, and
// Stop ends the guest and kwork at once; nothing goes on until Continue (virt/workguest.h).
#include "workshop.h"
#include "../kui/kui.h"
#include "../virt/workguest.h"
#include "../hotswap/care.h"
#include "../ui/window_manager.h"

namespace {

using kui::Color;
using kui::Face;

int  sl(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sc(char* d, const char* s, int cap) { int i = 0; if (s) for (; s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }
void sn(char* d, int v, int cap) { char t[12]; int k = 0; if (v < 0) v = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); int n = sl(d); while (k && n < cap - 1) d[n++] = t[--k]; d[n] = 0; }
void sa(char* d, const char* s, int cap) { int n = sl(d); sc(d + n, s, cap - n); }
bool same(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

struct Pal { Color bg, card, line, text, text2, accent, ink, ok, bad; bool dark; };
Pal pal() {
    const kui::Theme& t = kui::CurrentTheme();
    Pal p; p.dark = t.pal.dark;
    if (kui::Themed(t)) {
        p.bg = t.app.win; p.card = t.app.card; p.line = t.app.line; p.text = t.app.text; p.text2 = t.app.text2;
        p.accent = t.app.accent; p.ink = t.app.accent_ink; p.ok = t.app.ok; p.bad = t.app.danger;
        return p;
    }
    p.accent = t.pal.accent ? t.pal.accent : 0xFF0A84FF; p.ink = 0xFFFFFFFF;
    if (p.dark) { p.bg = 0xFF17181D; p.card = 0xFF25262E; p.line = 0xFF2F3039; p.text = 0xFFF2F3F8; p.text2 = 0xFFA4A6B2; p.ok = 0xFF3DDC84; p.bad = 0xFFFF6B61; }
    else        { p.bg = 0xFFF4F5F8; p.card = 0xFFE6E7ED; p.line = 0xFFDFE0E7; p.text = 0xFF1B1C20; p.text2 = 0xFF5F6170; p.ok = 0xFF1B9E57; p.bad = 0xFFD93025; }
    return p;
}

const int W0 = 372, H0 = 322, PAD = 12, FOOT = 78;
// the kernel swaps, newest first: four lines, the wheel shows older ones
const int ROWS = 4, ROW_H = 18, LIST_HEAD = 26;
char g_list[6000]; const char* g_row[40]; int g_rows = 0; uint32_t g_list_of = 0;
void read_list() {
    const uint32_t c = HotCare::Changes();
    if (c == g_list_of) return;
    g_list_of = c; g_rows = 0;
    HotCare::List(g_list, (int)sizeof(g_list), 40);
    for (char* p = g_list; *p && g_rows < 40;) { g_row[g_rows++] = p; while (*p && *p != '\n') p++; if (*p) *p++ = 0; }
}
int list_height() { read_list(); return g_rows ? LIST_HEAD + (g_rows < ROWS ? g_rows : ROWS) * ROW_H + 6 : 0; }
int      g_wid = -1;                         // the wm's id while it is open
uint32_t g_seen = 0;                         // the last start this window knows about
uint32_t g_closed_for = 0;                   // the session it was closed in
uint32_t* g_pic = nullptr; int g_pw = 0, g_ph = 0; bool g_have = false;

struct App : kui::AppHandler {
    WorkGuest::Work now_ = {}, was = {};
    uint32_t change = 0, last = 0, pic_at = 0, pulse0 = 0, stop_at = 0;
    float fill = 0, vfill = 0, live = 0, press = 0, hov = 0, stopped = 0;
    int mx = -1, my = -1; bool down = false; int first = 0; uint32_t list_of = 0;
    // asked for in OnFrame, marked in OnTick: RequestFrameAt makes the desktop draw a frame before the window is
    // marked, and a frame without a mark repaints the whole screen
    bool fast = true, slow = false; uint32_t drawn = 0;
    kui::Rect btn = { 0, 0, 0, 0 };

    bool working() const { return now_.phase == WorkGuest::W_BUILD || now_.phase == WorkGuest::W_START || now_.phase == WorkGuest::W_TEST || (now_.phase == WorkGuest::W_USE && WorkGuest::Busy()); }

    void OnTick(kui::Window& w, uint32_t now) override {
        if (list_of != HotCare::Changes()) { list_of = HotCare::Changes(); first = 0; w.Invalidate(); }
        WorkGuest::Work n;
        WorkGuest::Doing(&n);
        if (n.phase != now_.phase || n.done != now_.done || n.total != now_.total || !same(n.text, now_.text)) {
            was = now_; now_ = n; change = now;
            w.Invalidate();
        }
        if (fast || (slow && now - drawn >= 33)) { fast = slow = false; w.Invalidate(); }
        // the guest's screen: ten times a second while it is on, and only when it is not the same
        if (now - pic_at >= 100 && WorkGuest::Running()) {
            pic_at = now;
            if (g_pic) {
                bool diff = false;
                if (WorkGuest::Frame(g_pic, g_pw, g_ph, g_pw, &diff)) { if (!g_have) { g_have = true; diff = true; } if (diff) w.Invalidate(); }
            }
        }
        if (WorkGuest::Stopped() != (stopped > 0.5f)) w.Invalidate();
    }

    void toward(float& v, float to, float k, bool& moving) {
        if (kui::CurrentTheme().reduced_motion || k > 1) k = 1;
        v += (to - v) * k;
        if (v - to < 0.004f && to - v < 0.004f) v = to; else moving = true;
    }

    void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t now) override {
        const Pal p = pal();
        const int lh = c.Height() - list_height() < 230 ? 0 : list_height();      // a small window shows the work alone
        const int W = c.Width(), H = c.Height() - lh;
        float dt = last ? (float)(now - last) / 1000.0f : 0.016f; if (dt > 0.05f) dt = 0.05f; last = now;
        bool moving = false;       // slow: the pulse, 30 pictures a second are plenty
        drawn = now; slow = false;
        const bool calm = kui::CurrentTheme().reduced_motion, off = WorkGuest::Stopped(), on = WorkGuest::Running(), work = working() && !off;
        c.FillRect(0, 0, W, H, p.bg);
        // the picture, as large as fits at 16 to 10
        int aw = W - PAD * 2, ah = H - PAD - FOOT;
        int pw = aw, ph = pw * 10 / 16;
        if (ph > ah) { ph = ah; pw = ph * 16 / 10; }
        if (pw < 32) pw = 32;
        if (ph < 20) ph = 20;
        const int px = PAD + (aw - pw) / 2, py = PAD + (ah - ph) / 2;
        if (pw != g_pw || ph != g_ph || !g_pic) {
            uint32_t* n = (uint32_t*)kui::Alloc((size_t)pw * (size_t)ph * 4);
            if (n) {
                // the last picture stays, at the new size, until the guest gives a new one
                for (int y = 0; y < ph; y++) for (int x = 0; x < pw; x++) n[y * pw + x] = g_pic && g_have ? g_pic[(y * g_ph / ph) * g_pw + x * g_pw / pw] : p.card;
                if (g_pic) kui::Free(g_pic);
                g_pic = n; g_pw = pw; g_ph = ph; pic_at = 0;
            }
        }
        toward(live, on ? 1.0f : 0.0f, dt * 7.0f, moving);
        c.RoundRect(px, py, pw, ph, 10, p.card, 255);
        if (g_pic && g_have) {
            c.BlitScaledRounded(kui::Rect{ px, py, pw, ph }, g_pic, g_pw, g_ph, g_pw, 10);
            if (live < 1.0f) c.RoundRect(px, py, pw, ph, 10, p.bg, (int)((1.0f - live) * 130));
        }
        c.RoundOutline(px, py, pw, ph, 10, p.line, 255);
        if (!g_have || live < 0.98f) {
            const char* s = g_have ? "Last picture" : work ? "The picture comes when it starts" : "Nothing is running";
            const int tw = kui::MeasureWidth(Face::SansBold, 12.5f, s);
            const int al = (int)((1.0f - live) * 235);
            c.RoundRect(px + (pw - tw) / 2 - 11, py + ph / 2 - 13, tw + 22, 26, 13, p.bg, al);
            c.Text(px + (pw - tw) / 2, py + ph / 2 - 8, Face::SansBold, 12.5f, s, kui::Mix(p.bg, p.text2, al));
        }
        // what is going on: the old line slides out as the new one comes in
        const int fy = H - FOOT + 12;
        const float e = calm ? 1.0f : kui::Ease(change, 0, 260);
        if (e < 1.0f) moving = true;
        const char* const names[] = { "Idle", "Building", "Starting", "Trying it out", "Testing", "Done", "It failed", "It crashed" };
        const int ph1 = now_.phase >= 0 && now_.phase < 8 ? now_.phase : 0;
        const Color dot = off ? p.bad : ph1 == WorkGuest::W_GOOD ? p.ok : ph1 == WorkGuest::W_BAD || ph1 == WorkGuest::W_CRASH ? p.bad : work ? p.accent : p.text2;
        const char* bl = off ? "Continue" : "Stop";
        const int bw = 92, bh = 36, bx = W - PAD - bw, by = fy;
        const int tx = PAD + 20, tw = bx - tx - 12;
        if (work && !calm) {
            const float t = (float)((now - pulse0) % 1600) / 1600.0f;
            c.Circle(PAD + 6, fy + 9, 4 + (int)(t * 7.0f), dot, (int)((1.0f - t) * 90));
            slow = true;
        }
        c.Circle(PAD + 6, fy + 9, 4, dot, 255);
        char head[64]; sc(head, off ? "Stopped by you" : names[ph1], 64);
        if (!off && now_.total > 0 && work) { sa(head, "  ", 64); sn(head, now_.done, 64); sa(head, " of ", 64); sn(head, now_.total, 64); }
        c.PushClip(tx, fy - 6, tw, 48);
        const int dy = (int)((1.0f - e) * 10.0f);
        c.TextFit(tx, fy, Face::SansBold, 14.5f, head, p.text, tw);
        const char* line = off ? "Claude waits until you let it go on" : now_.text[0] ? now_.text : work ? "" : "Claude is not working on Kurono now";
        c.TextFit(tx, fy + 21 + dy, Face::Sans, 12.5f, line, kui::Mix(p.bg, p.text2, (int)(e * 255.0f)), tw);
        c.PopClip();
        // how far
        const int gy = H - 16, gw = W - PAD * 2;
        float to = off ? 0.0f : now_.total > 0 ? (float)now_.done / (float)now_.total : ph1 == WorkGuest::W_GOOD ? 1.0f : 0.0f;
        if (to > 1) to = 1;
        vfill += ((to - fill) * 90.0f - vfill * 17.0f) * dt;
        fill += vfill * dt;
        if (calm) { fill = to; vfill = 0; }
        if (to - fill > 0.002f || fill - to > 0.002f || vfill > 0.01f || vfill < -0.01f) moving = true; else { fill = to; vfill = 0; }
        c.RoundRect(PAD, gy, gw, 4, 2, p.card, 255);
        int fw = (int)(fill * (float)gw); if (fw > gw) fw = gw;
        if (fw > 3) c.RoundRect(PAD, gy, fw, 4, 2, dot, 255);
        else if (work && now_.total <= 0 && !calm) {
            // no number to show: a piece that walks along
            const float t = (float)((now - pulse0) % 1800) / 1800.0f;
            const int sw = gw / 4, sx = (int)(t * (float)(gw + sw)) - sw;
            c.PushClip(PAD, gy, gw, 4); c.RoundRect(PAD + sx, gy, sw, 4, 2, dot, 255); c.PopClip();
        }
        // the button
        btn = kui::Rect{ bx, by, bw, bh };
        const bool can = off || work || on;
        toward(hov, can && mx >= bx && my >= by && mx < bx + bw && my < by + bh ? 1.0f : 0.0f, dt * 14.0f, moving);
        toward(press, down ? 1.0f : 0.0f, dt * 24.0f, moving);
        toward(stopped, off ? 1.0f : 0.0f, dt * 10.0f, moving);
        const Color base = kui::Mix(can ? kui::Mix(p.card, p.bad, 60) : p.card, p.accent, (int)(stopped * 255.0f));
        const Color ink = can ? kui::Mix(p.bad, p.ink, (int)(stopped * 255.0f)) : kui::Mix(p.card, p.text2, 120);
        const int in = (int)(press * 2.0f + 0.5f);
        c.RoundRect(bx + in, by + in, bw - in * 2, bh - in * 2, (bh - in * 2) / 2, kui::Mix(base, can && off ? p.accent : p.bad, (int)(hov * 40.0f)), 255);
        c.TextCenter(bx + bw / 2, by + 9, Face::SansBold, 14.0f, bl, ink);
        fast = moving;
        if (lh) {
            c.FillRect(PAD, H + 1, W - PAD * 2, 1, p.line);
            c.Text(PAD, H + 9, Face::SansBold, 12.0f, "Kernel swaps", p.text2);
            const int show = g_rows < ROWS ? g_rows : ROWS;
            if (first > g_rows - show) first = g_rows - show;
            for (int i = 0; i < show; i++) {
                const char* t = g_row[first + i];
                // the time in front, red when the old one had to come back
                bool back = false;
                for (const char* q = t; *q; q++) { const char* b = "  came back:"; int k = 0; while (b[k] && q[k] == b[k]) k++; if (!b[k]) back = true; }
                const int y = H + LIST_HEAD + i * ROW_H + 4;
                c.Circle(PAD + 4, y + 6, 3, back ? p.bad : p.ok, 255);
                c.TextFit(PAD + 14, y, Face::Sans, 12.0f, t, p.text, W - PAD * 2 - 14);
            }
        }
    }

    bool OnEvent(kui::Window&, const kui::Event& e) override {
        using T = kui::EventType;
        const bool in = e.x >= btn.x && e.y >= btn.y && e.x < btn.x + btn.w && e.y < btn.y + btn.h;
        if (e.type == T::PointerMove) { mx = e.x; my = e.y; return true; }
        if (e.type == T::PointerLeave) { mx = my = -1; return true; }
        if (e.type == T::PointerDown && in && e.button == kui::Button::Left) {
            // on the press, not on the release: it is a stop button
            down = true;
            // a double click on Stop must not be a Stop and a Continue
            if (WorkGuest::Stopped()) { if (kui::NowMs() - stop_at > 1000) WorkGuest::OwnerContinue(); }
            else if (working() || WorkGuest::Running() || WorkGuest::Busy()) { WorkGuest::OwnerStop(); stop_at = kui::NowMs(); }
            change = kui::NowMs();
            return true;
        }
        if (e.type == T::PointerUp) { down = false; return true; }
        if (e.type == T::Scroll && g_rows > ROWS) {
            first -= e.scroll_steps;
            if (first > g_rows - ROWS) first = g_rows - ROWS;
            if (first < 0) first = 0;
            return true;
        }
        return e.type == T::ThemeChanged || e.type == T::Resize;
    }
    bool OnClose(kui::Window&) override { g_wid = -1; g_closed_for = WorkGuest::Session(); return true; }
};

kui::AppHandler* make() { return new App; }

int window_id() {
    Window* w = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (w[i].state != WIN_CLOSED && same(w[i].title, "Workshop")) return w[i].id;
    return -1;
}

void open(bool quiet) {
    const kui::Rect a = kui::WorkArea(nullptr);
    const int h0 = H0 + list_height();
    const kui::WindowSpec s = { "Workshop", "workshop", W0, h0, 300, 250, a.x + a.w - W0 - 26, a.y + a.h - h0 - 60, true, true, 0, -1 };
    // the keyboard stays where it was: somebody may be typing
    int keep = -1;
    Window* w = WindowManager::GetWindows();
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (w[i].state != WIN_CLOSED && w[i].focused) keep = w[i].id;
    kui::Run(s, make);
    g_wid = window_id();
    if (quiet && keep >= 0 && keep != g_wid) WindowManager::Focus(keep);
}

}  // namespace

void Workshop::Open() {
    const int id = window_id();
    if (id >= 0) { WindowManager::Unminimize(id); WindowManager::Focus(id); WindowManager::BringToFront(id); return; }
    open(false);
}

void Workshop::GuiTurn() {
    const uint32_t g = WorkGuest::Generation();
    if (g == g_seen) return;
    g_seen = g;
    if (window_id() >= 0) return;
    // closed during this session's work: it stays closed until another session begins
    if (g_closed_for && g_closed_for == WorkGuest::Session()) return;
    open(true);
}

// end of file.
