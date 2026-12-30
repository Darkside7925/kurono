//  see emoji_picker.h.
#include "emoji_picker.h"
#include "emoji.h"
#include "font.h"
#include "modern_draw.h"
#include "theme.h"
#include "wm_motion.h"
#include "window_manager.h"
#include "clipboard_ui.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../kernel/heap.h"
#include "../system/ui_config.h"
#include "../fs/kvfs.h"

namespace {

const int COLS = 8, ROWS = 6, CELL = 40, PAD = 12;
const int W = PAD * 2 + COLS * CELL;
const int HEAD = 54, LABEL = 20, FOOT = 30;
const int BODY = ROWS * CELL;
const int EPX = 28;             // picture side in the grid
const int H = HEAD + BODY + FOOT;
const int QMAX = 48;
const int RECENT_N = COLS * 2;
const char* RECENT_PATH = "/home/user/.config/kurono/emoji-recent";

int g_wid = -1, g_prev = -1;
const int DOCK_CLEAR = 84;      // the standard look's dock and its margin
volatile int g_req = 0;
volatile bool g_open = false;
struct KeyEv { int key; uint8_t shift, caps; };
const int KQ = 32;
KeyEv g_kq[KQ];
volatile uint32_t g_kq_head = 0, g_kq_tail = 0;

uint16_t* g_all = nullptr;      // every listed emoji in unicode order; only while open
int g_all_n = 0;
uint16_t* g_hit = nullptr;      // what the query leaves
int g_hit_n = 0;
uint16_t g_recent[RECENT_N];
int g_recent_n = 0;
char g_q[QMAX];
int g_qlen = 0;
int g_sel = 0, g_pick = -1;
int g_scroll_to = 0;            // px
WMMotion::Spring1 g_scroll, g_in, g_sx, g_sy;
uint32_t g_open_ms = 0, g_step_ms = 0, g_frame_ms = 0;
bool g_moving = false;
int g_mx = -1, g_my = -1, g_caret_phase = -1;

uint32_t g_seen_gen = 0;        // Emoji::Generation() the list was made from
uint64_t tsc() {
    uint32_t a, d;
    __asm__ volatile("rdtsc" : "=a"(a), "=d"(d));
    return ((uint64_t)d << 32) | a;
}
void redraw() {
    if (g_wid > 0) WindowManager::MarkDirty(g_wid);
    Graphics::MarkUIDirty();
}

// the grid: recents (only without a query), then the matches; each part starts a row
int recents_shown() { return g_qlen ? 0 : g_recent_n; }
int count() { return recents_shown() + g_hit_n; }
int entry_at(int i) {
    int r = recents_shown();
    if (i < 0 || i >= count()) return -1;
    return i < r ? g_recent[i] : g_hit[i - r];
}
int recent_rows() { return (recents_shown() + COLS - 1) / COLS; }
// position of item i inside the scrolled body
void place(int i, int* x, int* y) {
    int r = recents_shown();
    if (i < r) { *x = (i % COLS) * CELL; *y = LABEL + (i / COLS) * CELL; return; }
    int k = i - r;
    *x = (k % COLS) * CELL;
    *y = (r ? LABEL + recent_rows() * CELL : 0) + LABEL + (k / COLS) * CELL;
}
int body_height() {
    int r = recents_shown();
    return (r ? LABEL + recent_rows() * CELL : 0) + LABEL + ((g_hit_n + COLS - 1) / COLS) * CELL;
}
int item_at(int lx, int ly) {          // body coordinates
    if (lx < 0 || lx >= COLS * CELL) return -1;
    int r = recents_shown(), col = lx / CELL;
    if (r) {
        if (ly < LABEL) return -1;
        if (ly < LABEL + recent_rows() * CELL) {
            int i = (ly - LABEL) / CELL * COLS + col;
            return i < r ? i : -1;
        }
        ly -= LABEL + recent_rows() * CELL;
    }
    if (ly < LABEL) return -1;
    int k = (ly - LABEL) / CELL * COLS + col;
    return k < g_hit_n ? r + k : -1;
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
// 3 = a whole word of the name or a keyword, 2 = the start of one, 1 = inside one, 0 = not there
int find_word(const char* name, const char* w, int wn) {
    int best = 0;
    for (int i = 0; name[i]; i++) {
        int k = 0;
        while (k < wn && name[i + k] && lower(name[i + k]) == w[k]) k++;
        if (k != wn) continue;
        int r = 1;
        if (i == 0 || name[i - 1] == ' ' || name[i - 1] == '|' || name[i - 1] == '-')
            r = !name[i + k] || name[i + k] == ' ' || name[i + k] == '|' || name[i + k] == '-' ? 3 : 2;
        if (r > best) best = r;
        if (best == 3) break;
    }
    return best;
}
// every word of the query must be in the name or its keywords; the weakest word decides
int rank(const char* name) {
    int i = 0, worst = 3;
    while (i < g_qlen) {
        while (i < g_qlen && g_q[i] == ' ') i++;
        int s = i;
        while (i < g_qlen && g_q[i] != ' ') i++;
        if (i == s) break;
        int r = find_word(name, g_q + s, i - s);
        if (!r) return 0;
        if (r < worst) worst = r;
    }
    return worst;
}

// 1..6: rank over name and keywords, one higher when the name alone does it
int score(const char* all) {
    const int r = rank(all);
    if (!r) return 0;
    char name[96];
    int n = 0;
    while (all[n] && all[n] != '|' && n < 95) { name[n] = all[n]; n++; }
    name[n] = 0;
    return rank(name) == r ? r * 2 : r * 2 - 1;
}

void filter() {
    g_hit_n = 0;
    if (!g_qlen) for (int i = 0; i < g_all_n; i++) g_hit[g_hit_n++] = g_all[i];
    else {
        // whole words of the name, then of a keyword, then starts of words, then the rest
        for (int want = 6; want >= 1; want--)
            for (int i = 0; i < g_all_n; i++)
                if (score(Emoji::Name(g_all[i])) == want) g_hit[g_hit_n++] = g_all[i];
    }
    g_sel = 0;
    g_scroll_to = 0;
    WMMotion::SpringSet(g_scroll, 0.0f);
}

void load_recent() {
    g_recent_n = 0;
    static char buf[1024];
    int n = KVFS::ReadFile(RECENT_PATH, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = 0;
    for (char* p = buf; *p && g_recent_n < RECENT_N;) {
        char* e = p;
        while (*e && *e != '\n') e++;
        char c = *e;
        *e = 0;
        Emoji::Hit h;
        if (e > p && Emoji::Match(p, &h)) g_recent[g_recent_n++] = (uint16_t)h.entry;
        p = c ? e + 1 : e;
    }
}

void save_recent(int entry) {
    int o = 0, kept = 0;
    static char buf[1024];
    char u[64];
    int n = Emoji::Utf8(entry, u, sizeof(u));
    for (int i = 0; i < n; i++) buf[o++] = u[i];
    buf[o++] = '\n';
    for (int k = 0; k < g_recent_n && kept < RECENT_N - 1; k++) {
        if (g_recent[k] == entry) continue;
        int m = Emoji::Utf8(g_recent[k], u, sizeof(u));
        if (o + m + 1 >= (int)sizeof(buf)) break;
        for (int i = 0; i < m; i++) buf[o++] = u[i];
        buf[o++] = '\n';
        kept++;
    }
    KVFS::Mkdirs("/home/user/.config/kurono");
    KVFS::WriteFile(RECENT_PATH, buf, (uint32_t)o);
}

bool load() {
    int total = Emoji::Count();
    if (!total) return false;
    g_all = (uint16_t*)KernelHeap::Alloc(sizeof(uint16_t) * total);
    g_hit = (uint16_t*)KernelHeap::Alloc(sizeof(uint16_t) * total);
    uint16_t* at = (uint16_t*)KernelHeap::Alloc(sizeof(uint16_t) * 4096);   // unicode order -> entry
    if (!g_all || !g_hit || !at) {
        if (at) KernelHeap::Free(at);
        return false;
    }
    for (int i = 0; i < 4096; i++) at[i] = 0xFFFF;
    for (int i = 0; i < total; i++) {
        int order = 0;
        if (Emoji::Listed(i, nullptr, &order) && order < 4096) at[order] = (uint16_t)i;
    }
    g_all_n = 0;
    for (int i = 0; i < 4096; i++) if (at[i] != 0xFFFF) g_all[g_all_n++] = at[i];
    KernelHeap::Free(at);
    return g_all_n > 0;
}

void unload() {
    if (g_all) KernelHeap::Free(g_all);   // the names stay: they were read at idle
    if (g_hit) KernelHeap::Free(g_hit);
    g_all = g_hit = nullptr;
    g_all_n = g_hit_n = 0;
}

// the theme's own springs; the standard look has its own two
void spring_step(WMMotion::Spring1& s, float dt, bool popup) {
    Theme::SpringP p = Theme::Active() ? (popup ? Theme::Cur().menu : Theme::Cur().snap)
                                       : Theme::SpringP{ popup ? 0.26f : 0.18f, popup ? 0.80f : 0.95f };
    WMMotion::SpringStep(s, p.response, p.damping, dt);
}

// move the springs once per frame; true while something is still moving
bool animate(uint32_t now) {
    float dt = g_step_ms ? (float)(now - g_step_ms) / 1000.0f : 0.0f;
    if (dt > 0.05f) dt = 0.05f;
    g_step_ms = now;
    g_scroll.t = (float)g_scroll_to;
    int x = 0, y = 0;
    if (count()) place(g_sel, &x, &y);
    g_sx.t = (float)x;
    g_sy.t = (float)y;
    spring_step(g_in, dt, true);
    spring_step(g_scroll, dt, false);
    spring_step(g_sx, dt, false);
    spring_step(g_sy, dt, false);
    const bool still = UIConfig::Bool("compositor.reduced_motion", false);
    bool moving = !still && (!WMMotion::SpringRest(g_in, 0.004f) || !WMMotion::SpringRest(g_scroll, 0.4f) ||
                  !WMMotion::SpringRest(g_sx, 0.4f) || !WMMotion::SpringRest(g_sy, 0.4f));
    if (!moving) {
        g_in.x = g_in.t; g_scroll.x = g_scroll.t; g_sx.x = g_sx.t; g_sy.x = g_sy.t;
    }
    return moving;
}

void render_cb(Window* win, int cx, int cy, int cw, int ch) {
    (void)win;
    const MDraw::Palette& P = MDraw::Pal();
    const bool themed = Theme::Active();
    const int r_ctl = themed ? Theme::Cur().r_ctl : 9;
    const int r_tile = themed ? (Theme::Cur().r_tile < 12 ? Theme::Cur().r_tile : 12) : 8;
    Graphics::FillRect(cx, cy, cw, ch, P.panel);
    if (themed && (Theme::Cur().depth == Theme::Depth::Hard || Theme::Cur().depth == Theme::Depth::Outline)) {
        uint32_t edge = Theme::Opaque(Theme::C().edge);
        MDraw::RoundOutline(cx, cy, cw, ch, 0, edge, 255);
        MDraw::RoundOutline(cx + 1, cy + 1, cw - 2, ch - 2, 0, edge, 255);
    } else MDraw::RoundOutline(cx, cy, cw, ch, 0, P.line, P.dark ? 40 : 30);
    const int rise = (int)((1.0f - g_in.x) * 14.0f);   // the contents rise into place as it opens

    // search box
    int bx = cx + PAD, by = cy + 10, bw = cw - PAD * 2;
    MDraw::RoundRect(bx, by, bw, 34, r_ctl, P.panel2, 255);
    MDraw::RoundOutline(bx, by, bw, 34, r_ctl, P.accent, 150);
    if (g_qlen) FontTTF::DrawText(bx + 10, by + 8, 15.0f, g_q, P.text);
    else FontTTF::DrawText(bx + 10, by + 8, 15.0f, "Search emoji", P.text2);
    uint32_t now = Timer::GetRealMs();
    if (((now - g_open_ms) / 530) % 2 == 0)
        Graphics::FillRect(bx + 11 + (g_qlen ? FontTTF::MeasureText(15.0f, g_q) : 0), by + 9, 2, 17, P.accent);
    Graphics::RequestFrameAt(now + 270);

    // the grid, clipped to the body
    const int gx = cx + PAD, gy = cy + HEAD + rise, sc = (int)g_scroll.x;
    Graphics::PushClipRect(cx, cy + HEAD, cw, BODY);
    const int top = gy - sc;
    if (recents_shown()) FontTTF::DrawText(gx + 4, top + 3, 12.0f, "Recently used", P.text2);
    int ly = (recents_shown() ? LABEL + recent_rows() * CELL : 0);
    FontTTF::DrawText(gx + 4, top + ly + 3, 12.0f, g_qlen ? "Results" : "All", P.text2);
    if (count())
        MDraw::RoundRect(gx + (int)g_sx.x + 1, top + (int)g_sy.x + 1, CELL - 2, CELL - 2, r_tile, P.accent, 100);
    // a picture not seen before is read and decoded on the worker and fades in
    for (int i = 0; i < count(); i++) {
        int x, y;
        place(i, &x, &y);
        int yy = top + y;
        if (yy + CELL < cy + HEAD || yy > cy + HEAD + BODY) continue;
        FontTTF::DrawEmoji(entry_at(i), gx + x + 6, yy + 6, EPX);
    }
    if (g_qlen && !g_hit_n) FontTTF::DrawText(gx + 4, top + LABEL + 8, 14.0f, "No emoji with that name", P.text2);
    Graphics::PopClipRect();

    // the name of the selection
    Graphics::FillRectAlpha(cx + PAD, cy + HEAD + BODY + 2, cw - PAD * 2, 1, 30, P.text);
    int e = entry_at(g_sel);
    if (e >= 0) {
        const char* nm = Emoji::Name(e);
        char line[64];
        int n = 0;
        while (nm[n] && nm[n] != '|' && n < 50) { line[n] = nm[n]; n++; }
        line[n] = 0;
        FontTTF::DrawText(cx + PAD + 4, cy + HEAD + BODY + 9, 13.0f, line, P.text2);
    }
}

void keep_visible() {
    if (!count()) return;
    int x, y;
    place(g_sel, &x, &y);
    int top = y - (g_sel < COLS ? LABEL : 0);
    if (top < g_scroll_to) g_scroll_to = top;
    if (y + CELL > g_scroll_to + BODY) g_scroll_to = y + CELL - BODY;
    int max = body_height() - BODY;
    if (g_scroll_to > max) g_scroll_to = max;
    if (g_scroll_to < 0) g_scroll_to = 0;
}

// up or down a row: the nearest item of that column in the next row, across the two parts
void step_row(int dir) {
    int x, y;
    place(g_sel, &x, &y);
    int ny = y + dir * CELL;
    for (int tries = 0; tries < 2; tries++, ny += dir * LABEL) {
        int i = item_at(x, ny);
        if (i >= 0) { g_sel = i; return; }
        for (int cx = x - CELL; cx >= 0; cx -= CELL)
            if ((i = item_at(cx, ny)) >= 0) { g_sel = i; return; }
    }
}

void input_cb(Window* win, int ev, int p1, int p2) {
    (void)win;
    if (ev == 1 || ev == 5) {
        // a pointer resting where the panel opened must not take the selection
        const bool moved = g_mx != -1 && (p1 != g_mx || p2 != g_my);
        g_mx = p1; g_my = p2;
        if (ev == 5 && !moved) return;
        int i = p2 >= HEAD && p2 < HEAD + BODY ? item_at(p1 - PAD, p2 - HEAD + (int)g_scroll.x) : -1;
        if (i < 0) return;
        g_sel = i;
        if (ev == 1) g_pick = entry_at(i);
        redraw();
    } else if (ev == 3) {
        int max = body_height() - BODY;
        g_scroll_to += p1 > 0 ? CELL * 2 : -CELL * 2;
        if (g_scroll_to > max) g_scroll_to = max;
        if (g_scroll_to < 0) g_scroll_to = 0;
        redraw();
    }
}

void close_now(bool restore) {
    if (!g_open) return;
    g_open = false;
    WindowManager::SetVisible(g_wid, false);
    int prev = g_prev;
    g_prev = -1;
    if (restore && prev > 0 && WindowManager::GetWindow(prev)) WindowManager::Focus(prev);
    unload();
    redraw();
}

void choose(int entry) {
    if (entry < 0) return;
    char u[64];
    if (!Emoji::Utf8(entry, u, sizeof(u))) return;
    save_recent(entry);
    int prev = g_prev;
    close_now(true);
    if (prev > 0) ClipboardUI::InsertInto(prev, u);   // the clipboard is left as it was
}

void open_now() {
    const uint64_t t0 = tsc();
    if (!load()) {
        unload();
        if (!Emoji::Present()) {
            SerialLogger::Log("[emoji] picker: no emoji pack, nothing to show\r\n");
            return;
        }
        Emoji::Preload();          // the panel opens now and fills when the index is in
    }
    g_seen_gen = Emoji::Generation();
    Window* fw = WindowManager::GetFocusedWindow();
    if (g_wid <= 0 || !WindowManager::GetWindow(g_wid) || WindowManager::GetWindow(g_wid)->state == WIN_CLOSED) {
        g_wid = WindowManager::CreateWindow("Emoji", -1, -1, W, H, render_cb, input_cb);
        Window* w = WindowManager::GetWindow(g_wid);
        if (!w) { unload(); return; }
        w->has_titlebar = false;
        w->resizable = false;
        w->closable = false;
        w->visible = false;
    }
    g_prev = (fw && fw->id != g_wid) ? fw->id : -1;
    Window* w = WindowManager::GetWindow(g_wid);
    w->bg_color = MDraw::Pal().panel;
    w->open_tint = MDraw::Pal().panel;
    g_qlen = 0; g_q[0] = 0; g_pick = -1;
    load_recent();
    filter();
    // where the pointer is, when it is over the window being typed into; else low in that window
    int sw = WindowManager::GetScreenWidth(), sh = WindowManager::GetScreenHeight();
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
        Theme::Box area = Theme::WorkArea(sw, sh);
        top = area.y + 4;
        bottom = area.y + area.h - 4;
    }
    if (y + H > bottom) y = my - H - 18 > top ? my - H - 18 : bottom - H;
    if (x + W > sw - 8) x = sw - W - 8;
    if (x < 8) x = 8;
    if (y < top) y = top;
    WindowManager::MoveWindow(g_wid, x, y);
    WindowManager::ResizeWindow(g_wid, W, H);
    g_open_ms = Timer::GetRealMs();
    g_step_ms = 0;
    g_mx = g_my = -1;
    int sx, sy;
    place(0, &sx, &sy);
    WMMotion::SpringSet(g_sx, (float)sx);
    WMMotion::SpringSet(g_sy, (float)sy);
    WMMotion::SpringSet(g_in, 0.0f);
    g_in.t = 1.0f;
    WindowManager::SetVisible(g_wid, true);
    WindowManager::Focus(g_wid);
    g_open = true;
    redraw();
    SerialLogger::Log("[emoji] picker open, us=");
    SerialLogger::LogDec((int)((tsc() - t0) * 1000 / (Timer::TscPerMs() ? Timer::TscPerMs() : 1)));
    SerialLogger::Log("\r\n");
}

void handle_key(const KeyEv& k) {
    int n = count();
    if (k.key == KEY_ESC) { close_now(true); return; }
    if (k.key == KEY_ENTER || k.key == KEY_KP_ENTER) { choose(entry_at(g_sel)); return; }
    if (k.key == KEY_LEFT) { if (g_sel > 0) g_sel--; }
    else if (k.key == KEY_RIGHT) { if (g_sel + 1 < n) g_sel++; }
    else if (k.key == KEY_UP) { if (n) step_row(-1); }
    else if (k.key == KEY_DOWN) { if (n) step_row(1); }
    else if (k.key == KEY_PAGEUP) { for (int i = 0; i < ROWS && n; i++) step_row(-1); }
    else if (k.key == KEY_PAGEDOWN) { for (int i = 0; i < ROWS && n; i++) step_row(1); }
    else if (k.key == KEY_BACKSPACE) {
        if (g_qlen) { g_q[--g_qlen] = 0; filter(); }
    } else {
        char c = lower(Keyboard::KeyToChar((Key)k.key, k.shift, k.caps));
        if (c >= 32 && c < 127 && g_qlen < QMAX - 1) {
            g_q[g_qlen++] = c;
            g_q[g_qlen] = 0;
            filter();
        } else return;
    }
    keep_visible();
    redraw();
}

}  // namespace

namespace EmojiPicker {

void Request() { __atomic_add_fetch(&g_req, 1, __ATOMIC_ACQ_REL); Graphics::MarkUIDirty(); }

bool IsOpen() { return g_open; }

int WindowId() { return g_wid; }

bool KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt) {
    (void)ctrl; (void)alt;
    if (!g_open) return false;
    if (!pressed) return true;
    if (key == KEY_LSHIFT || key == KEY_RSHIFT || key == KEY_LCTRL || key == KEY_RCTRL ||
        key == KEY_LALT || key == KEY_RALT || key == KEY_LSUPER || key == KEY_RSUPER) return true;
    uint32_t h = __atomic_load_n(&g_kq_head, __ATOMIC_RELAXED);
    if ((h + 1) % KQ == __atomic_load_n(&g_kq_tail, __ATOMIC_ACQUIRE)) return true;
    g_kq[h].key = key;
    g_kq[h].shift = shift;
    g_kq[h].caps = Keyboard::Moment().caps_lock;
    __atomic_store_n(&g_kq_head, (h + 1) % KQ, __ATOMIC_RELEASE);
    Graphics::MarkUIDirty();
    return true;
}

void Pump() {
    int rq = __atomic_exchange_n(&g_req, 0, __ATOMIC_ACQ_REL);
    if (rq & 1) {
        if (g_open) close_now(true);
        else open_now();
    }
    if (!g_open) {
        __atomic_store_n(&g_kq_tail, __atomic_load_n(&g_kq_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        return;
    }
    // a click outside: close and leave the focus where it went
    Window* w = WindowManager::GetWindow(g_wid);
    if (!w || w->state == WIN_CLOSED) { g_open = false; unload(); return; }
    Window* fw = WindowManager::GetFocusedWindow();
    uint32_t now = Timer::GetRealMs();
    if ((!fw || fw->id != g_wid) && now - g_open_ms > 250) { close_now(false); return; }
    uint32_t t = __atomic_load_n(&g_kq_tail, __ATOMIC_RELAXED);
    while (g_open && t != __atomic_load_n(&g_kq_head, __ATOMIC_ACQUIRE)) {
        KeyEv e = g_kq[t];
        t = (t + 1) % KQ;
        __atomic_store_n(&g_kq_tail, t, __ATOMIC_RELEASE);
        handle_key(e);
    }
    if (g_open && g_pick >= 0) {
        int e = g_pick;
        g_pick = -1;
        choose(e);
    }
    if (!g_open) return;
    if (g_seen_gen != Emoji::Generation()) {     // the index or the names came in after the panel
        g_seen_gen = Emoji::Generation();
        if (!g_all_n && load()) filter();
        else if (g_qlen && !g_hit_n) filter();
        WindowManager::MarkDirty(g_wid);
    }
    if (now != g_frame_ms) {
        g_frame_ms = now;
        bool was = g_moving;
        g_moving = animate(now);
        int ph = (int)((now - g_open_ms) / 530) & 1;
        if (g_moving || was || ph != g_caret_phase) {
            g_caret_phase = ph;
            WindowManager::MarkDirty(g_wid);
            Graphics::RequestFrameAt(now + 4);
        }
    }
}

}  // namespace EmojiPicker
