//  see clipboard_ui.h.
#include "clipboard_ui.h"
#include "emoji_picker.h"
#include "emoji_kernel.h"
#include "font.h"
#include "modern_draw.h"
#include "theme.h"
#include "wm_motion.h"
#include "window_manager.h"
#include "wayland_server.h"
#include "lockscreen.h"
#include "app_icons.h"
#include "../apps/terminal.h"
#include "../apps/alpine_term.h"
#include "../apps/system_settings.h"
#include "../kui/kui_kernel.h"
#include "../kui/kui_image.h"
#include "../security/ksa.h"
#include "../system/clipboard.h"
#include "../system/ui_config.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../kernel/heap.h"

namespace {

const int W = 420, PAD = 12;
const int HEAD = 54, ROW = 56, ROWS = 7, FOOT = 30;
const int BODY = ROWS * ROW;
const int H = HEAD + BODY + FOOT;      // the most; the panel is as tall as its rows
const int QMAX = 48;
const int THUMB_W = 80, THUMB_H = 44;
const int N = (int)ClipboardManager::MAX_HISTORY;
const int DOCK_CLEAR = 84;

// paste and lending
uint32_t g_paste_at = 0;
int g_paste_win = -1;
uint32_t g_end_at = 0;
const uint32_t LEND_MS = 1500;

// the panel
int g_wid = -1, g_prev = -1;
volatile int g_req = 0;
volatile bool g_open = false;
bool g_forced_off = false, g_on = true;
struct KeyEv { int key; uint8_t shift, ctrl, caps; };
const int KQ = 32;
KeyEv g_kq[KQ];
volatile uint32_t g_kq_head = 0, g_kq_tail = 0;

int g_list[N];                 // history indices that match the search
int g_n = 0;
char g_q[QMAX];
int g_qlen = 0;
int g_sel = 0, g_click = -1, g_click_what = 0;   // 1 paste, 2 pin, 3 delete, 4 clear all
int g_scroll_to = 0;
WMMotion::Spring1 g_scroll, g_in, g_sy, g_bh;   // g_bh: the list's height now
int g_edge_y = 0;              // the edge that stays while the height changes
bool g_from_bottom = false;
uint32_t g_open_ms = 0, g_step_ms = 0, g_frame_ms = 0;
bool g_moving = false, g_full = false;
int g_mx = -1, g_my = -1, g_caret_phase = -1;

// thumbnails: the panel asks, the worker decodes
struct Thumb { volatile int state; uint32_t serial; int w, h; uint32_t* px; };   // 0 free, 1 asked, 2 ready, 3 failed
Thumb g_thumb[N];

void redraw() {
    if (g_wid > 0) WindowManager::MarkDirty(g_wid);
    Graphics::MarkUIDirty();
}

void filter() {
    g_n = 0;
    const int count = ClipboardManager::HistoryCount();
    for (int i = 0; i < count && i < N; i++) {
        if (g_qlen) {
            ClipboardManager::HistoryInfo e;
            if (!ClipboardManager::HistoryGet(i, &e)) continue;
            if (e.picture) {                        // "picture" or "image" finds pictures
                const char* a = "picture image png";
                bool hit = false;
                for (int s = 0; a[s] && !hit; s++) {
                    int k = 0;
                    while (k < g_qlen && a[s + k] == g_q[k]) k++;
                    hit = k == g_qlen;
                }
                if (!hit) continue;
            } else if (!ClipboardManager::HistoryContains(i, g_q)) continue;
        }
        g_list[g_n++] = i;
    }
    if (g_sel >= g_n) g_sel = g_n ? g_n - 1 : 0;
}

int body_h() { return (g_n < 1 ? 1 : g_n > ROWS ? ROWS : g_n) * ROW; }   // an empty list keeps a row for its note

void fit_window() {
    const int h = HEAD + (int)(g_bh.x + 0.5f) + FOOT;
    Window* w = WindowManager::GetWindow(g_wid);
    if (!w || w->h == h) return;
    if (g_from_bottom) WindowManager::MoveWindow(g_wid, w->x, g_edge_y - h);
    WindowManager::ResizeWindow(g_wid, W, h);
}

void keep_visible() {
    const int y = g_sel * ROW;
    if (y < g_scroll_to) g_scroll_to = y;
    if (y + ROW > g_scroll_to + BODY) g_scroll_to = y + ROW - BODY;
    const int max = g_n * ROW - BODY;
    if (g_scroll_to > max) g_scroll_to = max;
    if (g_scroll_to < 0) g_scroll_to = 0;
}

// the first utf-8 line of s that fits maxw, with three dots when cut; returns the rest
const char* fit_line(const char* s, char* out, int cap, float px, int maxw) {
    int n = 0;
    while (s[n] && s[n] != '\n' && n < cap - 4) n++;
    int len = n;
    for (;;) {
        for (int i = 0; i < len; i++) out[i] = s[i];
        const bool cut = len < n;
        if (cut) { out[len] = '.'; out[len + 1] = '.'; out[len + 2] = '.'; out[len + 3] = 0; }
        else out[len] = 0;
        if (!len || FontTTF::MeasureText(px, out) <= maxw) break;
        len -= len > 40 ? 6 : 1;
        while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80) len--;
    }
    while (s[n] && s[n] != '\n') n++;
    return s[n] ? s + n + 1 : s + n;
}

Thumb* thumb_for(uint32_t serial) {
    Thumb* free_one = nullptr;
    for (int i = 0; i < N; i++) {
        Thumb& t = g_thumb[i];
        const int st = __atomic_load_n(&t.state, __ATOMIC_ACQUIRE);
        if (st && t.serial == serial) return &t;
        if (!st && !free_one) free_one = &t;
    }
    if (free_one) {
        free_one->serial = serial;
        free_one->px = nullptr;
        __atomic_store_n(&free_one->state, 1, __ATOMIC_RELEASE);
        EmojiKernel::Kick();
    }
    return free_one;
}

// free what is finished and not listed (all: the panel closed)
void thumbs_drop(bool all) {
    for (int i = 0; i < N; i++) {
        Thumb& t = g_thumb[i];
        const int st = __atomic_load_n(&t.state, __ATOMIC_ACQUIRE);
        if (st < 2) continue;
        bool keep = false;
        if (!all)
            for (int k = 0; k < ClipboardManager::HistoryCount() && !keep; k++) {
                ClipboardManager::HistoryInfo e;
                keep = ClipboardManager::HistoryGet(k, &e) && e.serial == t.serial;
            }
        if (keep) continue;
        if (t.px) KernelHeap::Free(t.px);
        t.px = nullptr;
        __atomic_store_n(&t.state, 0, __ATOMIC_RELEASE);
    }
}

// right-hand controls of a row, from the panel's right edge
const int DEL_X = 30, PIN_X = 58;

void draw_row(int x, int y, int w, const ClipboardManager::HistoryInfo& e, const MDraw::Palette& P, bool sel) {
    const int text_w = w - 14 - 66;
    if (e.picture) {
        Thumb* t = thumb_for(e.serial);
        const int st = t ? __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) : 0;
        MDraw::RoundRect(x + 10, y + 5, THUMB_W, THUMB_H, 5, P.panel2, 255);
        if (st == 2 && t->px) {
            const int tx = x + 10 + (THUMB_W - t->w) / 2, ty = y + 5 + (THUMB_H - t->h) / 2;
            for (int yy = 0; yy < t->h; yy++)
                for (int xx = 0; xx < t->w; xx++) {
                    const uint32_t v = t->px[yy * t->w + xx];
                    if (v >> 24) Graphics::BlendPixel(tx + xx, ty + yy, (v >> 16) & 255, (v >> 8) & 255, v & 255, v >> 24);
                }
        }
        char line[48];
        int n = 0;
        const char* w0 = "Picture ";
        while (w0[n]) { line[n] = w0[n]; n++; }
        auto num = [&](int v) {
            char d[8];
            int k = 0;
            do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 7);
            while (k) line[n++] = d[--k];
        };
        num(e.pic_w);
        line[n++] = ' '; line[n++] = 'x'; line[n++] = ' ';
        num(e.pic_h);
        line[n] = 0;
        FontTTF::DrawText(x + 10 + THUMB_W + 12, y + 18, 13.5f, line, P.text);
    } else {
        char line[ClipboardManager::PREVIEW + 4];
        const char* rest = fit_line(e.preview, line, sizeof(line), 13.5f, text_w);
        const bool two = rest[0] != 0;
        FontTTF::DrawText(x + 12, y + (two ? 9 : 18), 13.5f, line, P.text);
        if (two) {
            fit_line(rest, line, sizeof(line), 13.5f, text_w);
            FontTTF::DrawText(x + 12, y + 28, 13.5f, line, P.text2);
        }
    }
    // pin: a dot, filled when pinned; delete: a cross. shown for the selection and for pins
    const int cy = y + ROW / 2, px = x + w - PIN_X + 16, dx = x + w - DEL_X + 16;
    if (e.pinned) MDraw::Circle(px, cy, 6, P.accent, 255);
    else if (sel) { MDraw::Circle(px, cy, 6, P.text2, 255); MDraw::Circle(px, cy, 4, P.panel2, 255); }
    if (sel)
        for (int k = 0; k < 2; k++) {
            Graphics::DrawLine(dx - 5 + k, cy - 5, dx + 5 + k, cy + 5, P.text2);
            Graphics::DrawLine(dx + 5 + k, cy - 5, dx - 5 + k, cy + 5, P.text2);
        }
}

void render_cb(Window* win, int cx, int cy, int cw, int ch) {
    (void)win;
    const MDraw::Palette& P = MDraw::Pal();
    const bool themed = Theme::Active();
    const int r_ctl = themed ? Theme::Cur().r_ctl : 9;
    const int r_tile = themed ? (Theme::Cur().r_tile < 12 ? Theme::Cur().r_tile : 12) : 8;
    Graphics::FillRect(cx, cy, cw, ch, P.panel);
    if (themed && (Theme::Cur().depth == Theme::Depth::Hard || Theme::Cur().depth == Theme::Depth::Outline)) {
        const uint32_t edge = Theme::Opaque(Theme::C().edge);
        MDraw::RoundOutline(cx, cy, cw, ch, 0, edge, 255);
        MDraw::RoundOutline(cx + 1, cy + 1, cw - 2, ch - 2, 0, edge, 255);
    } else MDraw::RoundOutline(cx, cy, cw, ch, 0, P.line, P.dark ? 40 : 30);
    const int rise = (int)((1.0f - g_in.x) * 14.0f);
    const uint32_t now = Timer::GetRealMs();

    // search box and "clear all"
    const int bx = cx + PAD, by = cy + 10, bw = cw - PAD * 2 - 86;
    MDraw::RoundRect(bx, by, bw, 34, r_ctl, P.panel2, 255);
    MDraw::RoundOutline(bx, by, bw, 34, r_ctl, P.accent, 150);
    if (g_qlen) FontTTF::DrawText(bx + 10, by + 8, 15.0f, g_q, P.text);
    else FontTTF::DrawText(bx + 10, by + 8, 15.0f, "Search clipboard", P.text2);
    if (((now - g_open_ms) / 530) % 2 == 0)
        Graphics::FillRect(bx + 11 + (g_qlen ? FontTTF::MeasureText(15.0f, g_q) : 0), by + 9, 2, 17, P.accent);
    Graphics::RequestFrameAt(now + 270);
    MDraw::RoundRect(cx + cw - PAD - 78, by, 78, 34, r_ctl, P.panel2, 255);
    FontTTF::DrawText(cx + cw - PAD - 68, by + 9, 13.0f, "Clear all", P.danger);

    const int top = cy + HEAD + rise - (int)g_scroll.x;
    const int body = ch - HEAD - FOOT;
    Graphics::PushClipRect(cx, cy + HEAD, cw, body);
    if (g_n)
        MDraw::RoundRect(cx + 6, top + (int)g_sy.x + 1, cw - 12, ROW - 2, r_tile, P.accent, 70);
    for (int i = 0; i < g_n; i++) {
        const int y = top + i * ROW;
        if (y + ROW < cy + HEAD || y > cy + HEAD + body) continue;
        ClipboardManager::HistoryInfo e;
        if (!ClipboardManager::HistoryGet(g_list[i], &e)) continue;
        draw_row(cx, y, cw, e, P, i == g_sel);
        if (i + 1 < g_n) Graphics::FillRectAlpha(cx + PAD + 4, y + ROW - 1, cw - PAD * 2 - 8, 1, 22, P.text);
    }
    if (!g_n) {
        const char* why = !g_on ? "Clipboard history is off (Settings)"
                        : g_qlen ? "No entry matches" : "Nothing copied yet";
        FontTTF::DrawText(cx + PAD + 4, top + 16, 14.0f, why, P.text2);
    }
    Graphics::PopClipRect();

    Graphics::FillRectAlpha(cx + PAD, cy + HEAD + body + 2, cw - PAD * 2, 1, 30, P.text);
    FontTTF::DrawText(cx + PAD + 4, cy + HEAD + body + 9, 12.0f,
                      g_full ? "12 entries are pinned already"
                             : "Enter paste    Del remove    Ctrl+P pin    Esc close", P.text2);
}

void input_cb(Window* win, int ev, int p1, int p2) {
    (void)win;
    if (ev == 1 || ev == 5) {
        // a pointer resting where the panel opened must not take the selection
        const bool moved = g_mx != -1 && (p1 != g_mx || p2 != g_my);
        g_mx = p1; g_my = p2;
        if (ev == 5 && !moved) return;
        if (ev == 1 && p2 < HEAD) {
            if (p1 >= W - PAD - 78 && p2 >= 10 && p2 < 44) { g_click_what = 4; g_click = 0; redraw(); }
            return;
        }
        if (p2 < HEAD || p2 >= HEAD + (int)g_bh.x) return;
        const int i = (p2 - HEAD + (int)g_scroll.x) / ROW;
        if (i < 0 || i >= g_n) return;
        g_sel = i;
        if (ev == 1) {
            g_click = i;
            g_click_what = p1 >= W - DEL_X ? 3 : p1 >= W - PIN_X ? 2 : 1;
        }
        redraw();
    } else if (ev == 3) {
        const int max = g_n * ROW - BODY;
        g_scroll_to += p1 > 0 ? ROW : -ROW;
        if (g_scroll_to > max) g_scroll_to = max;
        if (g_scroll_to < 0) g_scroll_to = 0;
        redraw();
    }
}

void close_now(bool restore) {
    if (!g_open) return;
    g_open = false;
    WindowManager::SetVisible(g_wid, false);
    const int prev = g_prev;
    g_prev = -1;
    if (restore && prev > 0 && WindowManager::GetWindow(prev)) WindowManager::Focus(prev);
    thumbs_drop(true);
    redraw();
}

void activate(int i) {
    if (i < 0 || i >= g_n) return;
    ClipboardManager::HistoryActivate(g_list[i]);     // it is the current one now
    const int prev = g_prev;
    close_now(true);
    if (prev > 0) ClipboardUI::PasteInto(prev);
}

void remove(int i) {
    if (i < 0 || i >= g_n) return;
    ClipboardManager::HistoryDelete(g_list[i]);
    filter();
    keep_visible();
}

void pin(int i) {
    if (i < 0 || i >= g_n) return;
    ClipboardManager::HistoryInfo e;
    if (!ClipboardManager::HistoryGet(g_list[i], &e)) return;
    g_full = !ClipboardManager::HistoryPin(g_list[i], !e.pinned);
}

void clear_all() {
    ClipboardManager::HistoryClear(false);      // pins stay, as their name says
    filter();
    g_sel = 0;
    g_scroll_to = 0;
}

void open_now() {
    Window* fw = WindowManager::GetFocusedWindow();
    Window* w = g_wid > 0 ? WindowManager::GetWindow(g_wid) : nullptr;
    if (!w || w->state == WIN_CLOSED) {
        g_wid = WindowManager::CreateWindow("Clipboard", -1, -1, W, H, render_cb, input_cb);
        w = WindowManager::GetWindow(g_wid);
        if (!w) return;
        w->has_titlebar = false;
        w->resizable = false;
        w->closable = false;
        w->visible = false;
    }
    g_prev = (fw && fw->id != g_wid) ? fw->id : -1;
    w->bg_color = MDraw::Pal().panel;
    w->open_tint = MDraw::Pal().panel;
    g_qlen = 0; g_q[0] = 0; g_sel = 0; g_click = -1; g_full = false; g_scroll_to = 0;
    filter();
    const int sw = WindowManager::GetScreenWidth(), sh = WindowManager::GetScreenHeight();
    int mx = 0, my = 0;
    Mouse::GetPosition(mx, my);
    Window* pw = g_prev > 0 ? WindowManager::GetWindow(g_prev) : nullptr;
    int x = mx - W / 2, y = my + 18;
    if (pw && !(mx >= pw->x && mx < pw->x + pw->w && my >= pw->y && my < pw->y + pw->h)) {
        x = pw->x + (pw->w - W) / 2;
        y = pw->y + pw->h - H - 12;
    }
    int top = 30, bottom = sh - DOCK_CLEAR;
    if (Theme::Active()) {
        const Theme::Box area = Theme::WorkArea(sw, sh);
        top = area.y + 4;
        bottom = area.y + area.h - 4;
    }
    if (y + H > bottom) y = my - H - 18 > top ? my - H - 18 : bottom - H;
    if (x + W > sw - 8) x = sw - W - 8;
    if (x < 8) x = 8;
    if (y < top) y = top;
    // placed with room for the tallest it can get. a panel above the pointer or along the
    // bottom of a window keeps that edge while its height changes, any other keeps its top
    g_from_bottom = y + H <= my || (pw && y == pw->y + pw->h - H - 12);
    g_edge_y = y + H;
    WMMotion::SpringSet(g_bh, (float)body_h());
    const int h = HEAD + body_h() + FOOT;
    if (g_from_bottom) y = g_edge_y - h;
    WindowManager::MoveWindow(g_wid, x, y);
    WindowManager::ResizeWindow(g_wid, W, h);
    g_open_ms = Timer::GetRealMs();
    g_step_ms = 0;
    g_mx = g_my = -1;
    WMMotion::SpringSet(g_scroll, 0.0f);
    WMMotion::SpringSet(g_sy, 0.0f);
    WMMotion::SpringSet(g_in, 0.0f);
    g_in.t = 1.0f;
    WindowManager::SetVisible(g_wid, true);
    WindowManager::Focus(g_wid);
    g_open = true;
    redraw();
    int entries = 0, blobs = 0;
    uint32_t bytes = 0;
    ClipboardManager::HistoryStats(&entries, &bytes, &blobs);
    SerialLogger::Log("[cliphist] open n="); SerialLogger::LogDec(entries);
    SerialLogger::Log(" bytes="); SerialLogger::LogDec((int)bytes);
    SerialLogger::Log(" blobs="); SerialLogger::LogDec(blobs);
    SerialLogger::Log("\r\n");
}

void handle_key(const KeyEv& k) {
    g_full = false;
    if (k.key == KEY_ESC) { close_now(true); return; }
    if (k.key == KEY_ENTER || k.key == KEY_KP_ENTER) { activate(g_sel); return; }
    if (k.key == KEY_UP) { if (g_sel > 0) g_sel--; }
    else if (k.key == KEY_DOWN) { if (g_sel + 1 < g_n) g_sel++; }
    else if (k.key == KEY_PAGEUP) { g_sel = g_sel > ROWS ? g_sel - ROWS : 0; }
    else if (k.key == KEY_PAGEDOWN) { g_sel = g_sel + ROWS < g_n ? g_sel + ROWS : (g_n ? g_n - 1 : 0); }
    else if (k.key == KEY_DELETE) { if (k.shift) clear_all(); else remove(g_sel); }
    else if (k.ctrl && k.key == KEY_P) pin(g_sel);
    else if (k.ctrl) return;
    else if (k.key == KEY_BACKSPACE) {
        if (g_qlen) { g_q[--g_qlen] = 0; g_sel = 0; filter(); }
    } else {
        char c = Keyboard::KeyToChar((Key)k.key, k.shift, k.caps);
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c < 32 || c >= 127 || g_qlen >= QMAX - 1) return;
        g_q[g_qlen++] = c;
        g_q[g_qlen] = 0;
        g_sel = 0;
        filter();
    }
    keep_visible();
    redraw();
}

bool animate(uint32_t now) {
    float dt = g_step_ms ? (float)(now - g_step_ms) / 1000.0f : 0.0f;
    if (dt > 0.05f) dt = 0.05f;
    g_step_ms = now;
    g_scroll.t = (float)g_scroll_to;
    g_sy.t = (float)(g_sel * ROW);
    g_bh.t = (float)body_h();
    const Theme::SpringP pop = Theme::Active() ? Theme::Cur().menu : Theme::SpringP{ 0.26f, 0.80f };
    const Theme::SpringP move = Theme::Active() ? Theme::Cur().snap : Theme::SpringP{ 0.18f, 0.95f };
    WMMotion::SpringStep(g_in, pop.response, pop.damping, dt);
    WMMotion::SpringStep(g_scroll, move.response, move.damping, dt);
    WMMotion::SpringStep(g_sy, move.response, move.damping, dt);
    WMMotion::SpringStep(g_bh, move.response, move.damping, dt);
    const bool still = UIConfig::Bool("compositor.reduced_motion", false);
    const bool moving = !still && (!WMMotion::SpringRest(g_in, 0.004f) || !WMMotion::SpringRest(g_scroll, 0.4f) ||
                                   !WMMotion::SpringRest(g_sy, 0.4f) || !WMMotion::SpringRest(g_bh, 0.4f));
    if (!moving) { g_in.x = g_in.t; g_scroll.x = g_scroll.t; g_sy.x = g_sy.t; g_bh.x = g_bh.t; }
    return moving;
}

// nothing is recorded while the sign-in or an approval screen is up, or when turned off
bool gate() { return g_on && !g_forced_off && !LockScreen::IsUp() && !KSA::ModalActive() && !KSA::SecureDesktopActive(); }

void pump() {
    const uint32_t now = Timer::GetRealMs();
    static uint32_t checked = 0;
    static bool hooked = false;
    if (!hooked) { hooked = true; ClipboardManager::SetHistoryGate(gate); }
    if (now - checked >= 500) {
        checked = now;
        const bool on = !g_forced_off && UIConfig::Bool("clipboard.history", true);
        if (!on && g_on) ClipboardManager::HistoryClear(true);   // off: nothing is kept
        g_on = on;
    }
    const int rq = __atomic_exchange_n(&g_req, 0, __ATOMIC_ACQ_REL);
    if (rq & 1) {
        if (g_open) close_now(true);
        else open_now();
    }
    if (!g_open) {
        __atomic_store_n(&g_kq_tail, __atomic_load_n(&g_kq_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        thumbs_drop(true);        // one the worker finished after the panel closed
        return;
    }
    Window* w = WindowManager::GetWindow(g_wid);
    if (!w || w->state == WIN_CLOSED) { g_open = false; return; }
    Window* fw = WindowManager::GetFocusedWindow();
    if ((!fw || fw->id != g_wid) && now - g_open_ms > 250) { close_now(false); return; }
    uint32_t t = __atomic_load_n(&g_kq_tail, __ATOMIC_RELAXED);
    while (g_open && t != __atomic_load_n(&g_kq_head, __ATOMIC_ACQUIRE)) {
        const KeyEv e = g_kq[t];
        t = (t + 1) % KQ;
        __atomic_store_n(&g_kq_tail, t, __ATOMIC_RELEASE);
        handle_key(e);
    }
    if (g_open && g_click >= 0) {
        const int i = g_click, what = g_click_what;
        g_click = -1;
        if (what == 1) activate(i);
        else if (what == 2) pin(i);
        else if (what == 3) remove(i);
        else clear_all();
        redraw();
    }
    if (!g_open || now == g_frame_ms) return;
    g_frame_ms = now;
    // something was copied while the panel is open, or a thumbnail arrived
    static uint32_t seen_top = 0, seen_ready = 0;
    ClipboardManager::HistoryInfo e;
    const uint32_t newest = ClipboardManager::HistoryGet(0, &e) ? e.serial : 0;
    uint32_t ready = 0;
    for (int i = 0; i < N; i++) if (g_thumb[i].state == 2) ready++;
    if (newest != seen_top) { seen_top = newest; filter(); redraw(); }
    if (ready != seen_ready) { seen_ready = ready; redraw(); }
    const bool was = g_moving;
    g_moving = animate(now);
    fit_window();
    const int ph = (int)((now - g_open_ms) / 530) & 1;
    if (g_moving || was || ph != g_caret_phase) {
        g_caret_phase = ph;
        WindowManager::MarkDirty(g_wid);
        Graphics::RequestFrameAt(now + 4);
    }
}

// the picked entry goes where the user was: terminals take ctrl+shift+v, everything else ctrl+v
void paste_now() {
    Window* w = WindowManager::GetFocusedWindow();
    if (!w || w->id != g_paste_win) return;
    if (WaylandServer::IsWaylandWindow(w->id)) {
        bool term = w->app_icon == (int)AppIcons::TERMINAL;
        for (const char* t = w->title; !term && t[0]; t++)
            if ((t[0] == 'T' || t[0] == 't') && t[1] == 'e' && t[2] == 'r' && t[3] == 'm') term = true;
            else if (t[0] == 'f' && t[1] == 'o' && t[2] == 'o' && t[3] == 't') term = true;
        const uint32_t mods = WaylandServer::WL_MOD_CTRL | (term ? WaylandServer::WL_MOD_SHIFT : 0);
        WaylandServer::ForwardKey((int)KEY_LCTRL, true, WaylandServer::WL_MOD_CTRL);
        if (term) WaylandServer::ForwardKey((int)KEY_LSHIFT, true, mods);
        WaylandServer::ForwardKey((int)KEY_V, true, mods);
        WaylandServer::ForwardKey((int)KEY_V, false, mods);
        if (term) WaylandServer::ForwardKey((int)KEY_LSHIFT, false, WaylandServer::WL_MOD_CTRL);
        WaylandServer::ForwardKey((int)KEY_LCTRL, false, 0);
        return;
    }
    // kurono's own kernel windows: each takes it only when it has the focus
    if (TerminalApp::PasteClipboard()) return;
    AlpineTerminal::KeyEvent((int)KEY_INSERT, true, false, false);
    KuiKernel::KeyEvent((int)KEY_V, true, false, true, false);
    KuiKernel::KeyEvent((int)KEY_V, false, false, true, false);
    SystemSettings::KeyEvent((int)KEY_V, false, true, false);
}

}  // namespace

namespace ClipboardUI {

void Tick() {
    if (g_end_at) {
        if (Timer::GetRealMs() >= g_end_at) { g_end_at = 0; ClipboardManager::EndInsert(); }
        else Graphics::RequestFrameAt(g_end_at);
    }
    if (g_paste_at) {
        if (Timer::GetRealMs() >= g_paste_at) { g_paste_at = 0; paste_now(); }
        else Graphics::RequestFrameAt(g_paste_at);
    }
    pump();
}

void Request() { __atomic_add_fetch(&g_req, 1, __ATOMIC_ACQ_REL); Graphics::MarkUIDirty(); }
bool IsOpen() { return g_open; }
int WindowId() { return g_wid; }
void Disable() { g_forced_off = true; g_on = false; }

bool KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt) {
    (void)alt;
    if (!g_open) return false;
    if (!pressed) return true;
    if (key == KEY_LSHIFT || key == KEY_RSHIFT || key == KEY_LCTRL || key == KEY_RCTRL ||
        key == KEY_LALT || key == KEY_RALT || key == KEY_LSUPER || key == KEY_RSUPER) return true;
    const uint32_t h = __atomic_load_n(&g_kq_head, __ATOMIC_RELAXED);
    if ((h + 1) % KQ == __atomic_load_n(&g_kq_tail, __ATOMIC_ACQUIRE)) return true;
    g_kq[h].key = key;
    g_kq[h].shift = shift;
    g_kq[h].ctrl = ctrl;
    g_kq[h].caps = Keyboard::Moment().caps_lock;
    __atomic_store_n(&g_kq_head, (h + 1) % KQ, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
    return true;
}

void PasteInto(int wid) {
    g_paste_win = wid;
    g_paste_at = Timer::GetRealMs() + 120;
    Graphics::RequestFrameAt(g_paste_at);
}

void InsertInto(int wid, const char* text) {
    ClipboardManager::BeginInsert(text);
    PasteInto(wid);
    g_end_at = Timer::GetRealMs() + LEND_MS;
}

// one thumbnail: decode and shrink, never on the desktop's frame
bool Work() {
    for (int i = 0; i < N; i++) {
        Thumb& t = g_thumb[i];
        if (__atomic_load_n(&t.state, __ATOMIC_ACQUIRE) != 1) continue;
        uint8_t* png = nullptr;
        uint32_t len = 0;
        kui::img::Image full = { 0, 0, nullptr }, small = { 0, 0, nullptr };
        bool ok = ClipboardManager::HistoryCopyData(t.serial, &png, &len) && kui::img::Decode(png, len, &full);
        if (ok && full.w > 0 && full.h > 0) {
            int w = THUMB_W, h = full.h * THUMB_W / full.w;
            if (h > THUMB_H) { h = THUMB_H; w = full.w * THUMB_H / full.h; }
            ok = kui::img::Resize(full, w > 0 ? w : 1, h > 0 ? h : 1, &small);
        } else ok = false;
        if (png) KernelHeap::Free(png);
        kui::img::Free(&full);
        if (ok) {
            const size_t bytes = (size_t)small.w * small.h * 4;
            uint32_t* px = (uint32_t*)KernelHeap::Alloc(bytes);
            if (px) { memcpy(px, small.px, bytes); t.px = px; t.w = small.w; t.h = small.h; }
            ok = px != nullptr;
        }
        kui::img::Free(&small);
        __atomic_store_n(&t.state, ok ? 2 : 3, __ATOMIC_RELEASE);
        Graphics::MarkUIDirty();
        return true;
    }
    return false;
}

}  // namespace ClipboardUI

// end of file.
