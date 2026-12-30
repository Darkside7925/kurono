//  kurono os - universal search panel (see search_panel.h)
#include "search_panel.h"
#include "../system/hw_trial.h"
#include "window_manager.h"
#include "modern_draw.h"
#include "app_icons.h"
#include "font.h"
#include "desktop.h"
#include "notification.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/timer.h"
#include "../system/search_index.h"
#include "../system/clipboard.h"
#include "../kui/field_clip.h"
#include "../apps/system_settings.h"
#include "../kui/kui_kernel.h"
#include "../kui/kui_launch_proto.h"
#include "../fs/kvfs.h"
#include "../proc/kernel_processes.h"

namespace {

constexpr int PW        = 700;     // panel width
constexpr int HEAD_H    = 62;      // the search box band
constexpr int ROW_H     = 46;      // one result
constexpr int GRP_H     = 28;      // a group header
constexpr int FOOT_H    = 30;
constexpr int BODY_MAX  = 8 * ROW_H + 20;
constexpr int MAXRES    = 24;
constexpr int QMAX      = 96;

struct Line { int16_t res; uint8_t hdr; };   // res = -1 for a header, hdr = header text id
enum { H_RECENT = 0, H_ANSWER, H_COMMAND, H_APPS, H_SETTINGS, H_FILES, H_NONE };
const char* const kHdr[] = { "Recent", "Answer", "Command", "Apps", "Settings", "Files" };

// state (gui thread only, except the flags below)
int  g_wid = -1;
int  g_prev_focus = -1;
char g_q[QMAX];
int  g_qlen = 0;
SearchIndex::Result g_res[MAXRES];
bool g_isdir[MAXRES];
int  g_nres = 0;
Line g_lines[MAXRES * 2 + 2];
int  g_nlines = 0;
int  g_sel = 0;                // index into g_res
int  g_scroll = 0;             // px
float g_sel_y = 0;             // animated highlight (content-local y), px
bool g_sel_init = false;
uint32_t g_open_ms = 0;
uint32_t g_anim_ms = 0;
uint32_t g_caret_ms = 0;
int  g_hover = -1;

// cross-thread flags / key ring (input thread -> gui thread)
volatile int  g_req = 0;       // pending Request() count (parity)
volatile bool g_open = false;  // panel open (set by Pump)
struct KeyEv { int key; uint8_t shift, ctrl, alt, caps; };
constexpr int KQ = 64;
KeyEv g_kq[KQ];
volatile uint32_t g_kq_head = 0, g_kq_tail = 0;

bool g_animating = false;
int  g_mx = -1, g_my = -1;
int  g_caret_phase = -1;

// a window repaints only when it is marked dirty: the whole ui dirty flag alone is not enough
void redraw() {
    if (g_wid > 0) WindowManager::MarkDirty(g_wid);
    Graphics::MarkUIDirty();
}

int line_h(const Line& l) { return l.res < 0 ? GRP_H : ROW_H; }

int body_total() {
    int h = 0;
    for (int i = 0; i < g_nlines; i++) h += line_h(g_lines[i]);
    return h;
}

int body_view() {
    int t = body_total();
    if (g_qlen == 0 && g_nres == 0) return 0;
    if (t == 0) t = ROW_H;     // the "no results" row
    return t < BODY_MAX ? t : BODY_MAX;
}

int line_y(int idx) {
    int y = 0;
    for (int i = 0; i < idx && i < g_nlines; i++) y += line_h(g_lines[i]);
    return y;
}

int line_of_res(int r) {
    for (int i = 0; i < g_nlines; i++) if (g_lines[i].res == r) return i;
    return -1;
}

int hdr_for(int cat, bool recent) {
    if (recent) return H_RECENT;
    switch (cat) {
        case SearchIndex::CAT_ANSWER:  return H_ANSWER;
        case SearchIndex::CAT_COMMAND: return H_COMMAND;
        case SearchIndex::CAT_APP:     return H_APPS;
        case SearchIndex::CAT_SETTING: return H_SETTINGS;
        case SearchIndex::CAT_FILE:    return H_FILES;
    }
    return H_NONE;
}

void build_lines(bool recent) {
    g_nlines = 0;
    int last = -1;
    for (int i = 0; i < g_nres; i++) {
        int h = hdr_for(g_res[i].cat, recent);
        // an answer or command row stands on its own, like a search field result
        if (h != last && h != H_NONE) {
            g_lines[g_nlines].res = -1; g_lines[g_nlines].hdr = (uint8_t)h; g_nlines++;
            last = h;
        }
        g_lines[g_nlines].res = (int16_t)i; g_lines[g_nlines].hdr = (uint8_t)h; g_nlines++;
    }
}

void ensure_visible() {
    int li = line_of_res(g_sel);
    if (li < 0) return;
    int top = line_y(li), bot = top + ROW_H;
    // keep the group header with the first row of its group
    if (li > 0 && g_lines[li - 1].res < 0) top -= GRP_H;
    int view = body_view();
    if (top < g_scroll) g_scroll = top;
    if (bot > g_scroll + view) g_scroll = bot - view;
    int mx = body_total() - view; if (mx < 0) mx = 0;
    if (g_scroll > mx) g_scroll = mx;
    if (g_scroll < 0) g_scroll = 0;
}

void layout() {
    Window* w = WindowManager::GetWindow(g_wid);
    if (!w) return;
    int bv = body_view();
    int h = HEAD_H + (bv > 0 ? bv + 8 : 0) + FOOT_H;
    int sw = WindowManager::GetScreenWidth();
    int sh = WindowManager::GetScreenHeight();
    int pw = PW < sw - 24 ? PW : sw - 24;
    int x = (sw - pw) / 2;
    int y = sh / 7;
    if (y + h > sh - 20) y = sh - 20 - h;
    if (y < 34) y = 34;
    if (x < 0) x = 0;
    if (w->x != x || w->y != y) WindowManager::MoveWindow(g_wid, x, y);
    if (w->w != pw || w->h != h) WindowManager::ResizeWindow(g_wid, pw, h);
}

void requery() {
    g_nres = 0;
    bool recent = false;
    if (SearchIndex::Enabled()) {
        if (g_qlen == 0) { g_nres = SearchIndex::Recents(g_res, MAXRES); recent = true; }
        else g_nres = SearchIndex::Query(g_q, g_res, MAXRES);
    }
    if (g_nres < 0) g_nres = 0;
    if (g_nres > MAXRES) g_nres = MAXRES;
    for (int i = 0; i < g_nres; i++) {
        g_isdir[i] = (g_res[i].cat == SearchIndex::CAT_FILE) && g_res[i].payload[0] && KVFS::IsDir(g_res[i].payload);
    }
    build_lines(recent);
    g_sel = 0;
    g_scroll = 0;
    ensure_visible();
    layout();
    g_anim_ms = Timer::GetRealMs();
    redraw();
}

// launching (gui thread, after the panel closed)

void open_folder(const char* dir) {
    if (!dir || !dir[0]) return;
    KuiKernel::OpenArg("files", dir);
}

void launch_app(const char* tok) {
    HwTrial::NoteUse();
    if (!tok || !tok[0]) return;
    auto is = [&](const char* a) { const char* p = tok; while (*a && *a == *p) { a++; p++; } return !*a && !*p; };
    if (is("terminal"))        DesktopEnvironment::LaunchTerminal();
    else if (is("files"))      DesktopEnvironment::LaunchFileBrowser();
    else if (is("calculator")) DesktopEnvironment::LaunchCalculator();
    else if (is("texteditor")) DesktopEnvironment::LaunchTextEditor();
    else if (is("settings"))   DesktopEnvironment::LaunchSettings();
    else if (is("browser") || is("firefox")) DesktopEnvironment::LaunchBrowser();
    else if (is("mediaplayer")) DesktopEnvironment::LaunchMediaPlayer();
    else if (is("taskmgr"))    DesktopEnvironment::LaunchTaskManager();
    else if (is("camera"))     DesktopEnvironment::LaunchCamera();
    else if (is("debugmode"))  DesktopEnvironment::LaunchDebugMode();
    else if (is("installer"))  DesktopEnvironment::LaunchInstaller();
    else if (is("denji"))      KuiKernel::Open("denji");
    else if (is("alpine"))     DesktopEnvironment::LaunchAlpine();
    else if (!kui_launch_app_ok(tok)) {
        NotificationManager::Post("Search", "Could not start that app.", NotificationManager::ICON_INFO, 3000);
    } else {
        // an installed app: a kui app under /system/apps starts with kapp, anything else is a shell tool
        char cmd[200]; int n = 0;
        char path[200]; int pn = 0;
        const char* pre = "/system/apps/"; for (; pre[pn]; pn++) path[pn] = pre[pn];
        for (int i = 0; tok[i] && pn < 190; i++) path[pn++] = tok[i];
        path[pn] = 0;
        if (KVFS::Exists(path)) { const char* k = "kapp "; for (; k[n]; n++) cmd[n] = k[n]; }
        for (int i = 0; tok[i] && n < 190; i++) cmd[n++] = tok[i];
        cmd[n] = 0;
        if (!KernelProcesses::RunShellCommandDetached(cmd))
            NotificationManager::Post("Search", "Could not start that app.", NotificationManager::ICON_INFO, 3000);
    }
}

void do_activate(const SearchIndex::Result& r, bool reveal, bool isdir) {
    SearchIndex::NoteUsed(r);
    switch (r.act) {
        case SearchIndex::ACT_LAUNCH_APP:   launch_app(r.payload); break;
        case SearchIndex::ACT_OPEN_SETTING: SystemSettings::OpenPage(r.payload); break;
        case SearchIndex::ACT_OPEN_FILE:
        case SearchIndex::ACT_REVEAL_FILE: {
            if (reveal || r.act == SearchIndex::ACT_REVEAL_FILE) {
                char dir[160];
                int n = 0; while (r.payload[n] && n < 159) { dir[n] = r.payload[n]; n++; }
                dir[n] = 0;
                if (!isdir || r.act == SearchIndex::ACT_REVEAL_FILE || reveal) {
                    int cut = n; while (cut > 1 && dir[cut - 1] != '/') cut--;
                    if (cut > 1) cut--;
                    dir[cut] = 0;
                    if (!dir[0]) { dir[0] = '/'; dir[1] = 0; }
                }
                open_folder(dir);
            } else if (isdir) {
                open_folder(r.payload);
            } else if (!KuiKernel::OpenFile(r.payload)) {
                NotificationManager::Post("Search", "That file cannot be opened.", NotificationManager::ICON_INFO, 3000);
            }
            break;
        }
        case SearchIndex::ACT_RUN_COMMAND:
            if (!KuiKernel::OpenNew("terminal", r.payload)) DesktopEnvironment::LaunchTerminal();
            break;
        case SearchIndex::ACT_COPY_ANSWER:
            ClipboardManager::SetText(r.payload);
            NotificationManager::Post("Copied", r.payload, NotificationManager::ICON_INFO, 2000);
            break;
    }
}

// drawing

int fit(char* dst, int cap, const char* s, float px, int maxw, bool bold) {
    int n = 0; while (s[n] && n < cap - 1) { dst[n] = s[n]; n++; }
    dst[n] = 0;
    if (FontTTF::MeasureText(px, dst, bold) <= maxw) return n;
    while (n > 1) {
        n--;
        dst[n] = 0;
        char t[200]; int m = 0; while (dst[m] && m < 190) { t[m] = dst[m]; m++; }
        t[m] = '.'; t[m + 1] = '.'; t[m + 2] = '.'; t[m + 3] = 0;
        if (FontTTF::MeasureText(px, t, bold) <= maxw) {
            for (int i = 0; i < m + 4 && i < cap; i++) dst[i] = t[i];
            dst[cap - 1] = 0;
            return m + 3;
        }
    }
    return n;
}

void draw_icon(const SearchIndex::Result& r, bool isdir, int x, int y, int s) {
    const MDraw::Palette& P = MDraw::Pal();
    switch (r.cat) {
        case SearchIndex::CAT_APP:
            MDraw::AppTile(AppIcons::IdForName(r.title), x, y, s);
            break;
        case SearchIndex::CAT_SETTING:
            MDraw::AppTile(AppIcons::SETTINGS, x, y, s);
            break;
        case SearchIndex::CAT_FILE:
            if (isdir) {
                MDraw::RoundRect(x + 2, y + 6, s - 4, s - 10, 4, 0xFF6AA7FF, 0xFF4A86E8, 255);
                MDraw::RoundRect(x + 2, y + 3, s / 2, 7, 3, 0xFF8AB8FF, 255);
            } else {
                MDraw::RoundRect(x + 6, y + 2, s - 12, s - 4, 4, 0xFFF4F5F9, 0xFFD6D9E4, 255);
                MDraw::RoundRect(x + 10, y + 11, s - 20, 2, 1, 0xFF9AA0B8, 255);
                MDraw::RoundRect(x + 10, y + 16, s - 20, 2, 1, 0xFF9AA0B8, 255);
                MDraw::RoundRect(x + 10, y + 21, s - 26, 2, 1, 0xFF9AA0B8, 255);
            }
            break;
        default: {
            MDraw::RoundRect(x, y, s, s, s / 4, P.accent, 255);
            const char* g = (r.cat == SearchIndex::CAT_COMMAND) ? ">" : "=";
            int gw = FontTTF::MeasureText(20.0f, g, true);
            FontTTF::DrawText(x + (s - gw) / 2, y + 4, 20.0f, g, 0xFFFFFFFF, true);
        }
    }
}

void draw_glass(int cx, int cy, int cw, int ch) {
    const MDraw::Palette& P = MDraw::Pal();
    Graphics::FillRect(cx, cy, cw, ch, P.panel);
    // a faint top sheen, the hairline edge
    MDraw::RoundRect(cx, cy, cw, 1, 0, 0xFFFFFFFF, P.dark ? 40 : 120);
    MDraw::RoundOutline(cx, cy, cw, ch, 0, 0xFFFFFFFF, P.dark ? 36 : 0);
}

void render_cb(Window* win, int cx, int cy, int cw, int ch) {
    (void)win;
    const MDraw::Palette& P = MDraw::Pal();
    uint32_t now = Timer::GetRealMs();
    draw_glass(cx, cy, cw, ch);

    // the search box
    int bx = cx + 18, by = cy + 12, bw = cw - 36, bh = 38;
    MDraw::RoundRect(bx, by, bw, bh, 10, P.panel2, 255);
    SearchPanel::DrawGlyph(bx + 12, by + 10, 18, P.text2, P.panel2);
    int tx = bx + 42;
    if (g_qlen == 0) {
        FontTTF::DrawText(tx, by + 9, 18.0f, "Search apps, settings and files", P.text2);
    } else {
        char shown[QMAX];
        fit(shown, QMAX, g_q, 18.0f, bw - 60, false);
        FontTTF::DrawText(tx, by + 9, 18.0f, shown, P.text);
    }
    // caret
    {
        bool on = ((now - g_caret_ms) / 530) % 2 == 0;
        int cwid = g_qlen ? FontTTF::MeasureText(18.0f, g_q) : 0;
        if (cwid > bw - 60) cwid = bw - 60;
        if (on) Graphics::FillRect(tx + cwid + 1, by + 9, 2, 20, P.accent);
        Graphics::RequestFrameAt(now + 270);
    }

    g_animating = false;
    int bv = body_view();
    int body_y = cy + HEAD_H + 2;
    if (bv > 0) {
        Graphics::FillRectAlpha(cx + 18, body_y - 4, cw - 36, 1, 30, P.text);
        // selection pill, animated
        int li = line_of_res(g_sel);
        if (li >= 0) {
            float target = (float)line_y(li);
            if (!g_sel_init) { g_sel_y = target; g_sel_init = true; }
            float dt = (float)(now - g_anim_ms);
            if (dt > 60) dt = 60;
            g_anim_ms = now;
            float k = dt / 70.0f; if (k > 1.0f) k = 1.0f;
            g_sel_y += (target - g_sel_y) * k;
            if (g_sel_y - target > -0.6f && g_sel_y - target < 0.6f) g_sel_y = target;
            else { g_animating = true; Graphics::RequestFrameAt(now + 8); }
            int py = body_y + (int)g_sel_y - g_scroll;
            // clip the pill to the body band
            int top = py < body_y ? body_y : py;
            int bot = py + ROW_H - 4; if (bot > body_y + bv) bot = body_y + bv;
            if (bot > top) MDraw::RoundRect(cx + 10, top, cw - 20, bot - top, 10, P.accent, 105);
        }
        int y = body_y - g_scroll;
        for (int i = 0; i < g_nlines; i++) {
            int lh = line_h(g_lines[i]);
            if (y + lh <= body_y) { y += lh; continue; }
            if (y >= body_y + bv) break;
            if (g_lines[i].res < 0) {
                if (y >= body_y)
                    FontTTF::DrawText(cx + 26, y + 6, 12.5f, kHdr[g_lines[i].hdr], P.text2, true);
            } else if (y >= body_y - 6 && y + ROW_H <= body_y + bv + 6) {
                const SearchIndex::Result& r = g_res[g_lines[i].res];
                bool isdir = g_isdir[g_lines[i].res];
                draw_icon(r, isdir, cx + 22, y + 6, 30);
                char t[160], s[160];
                int rw = cw - 36 - 56 - 90;
                bool big = r.cat == SearchIndex::CAT_ANSWER;
                fit(t, sizeof(t), r.title, big ? 19.0f : 15.5f, rw, big);
                FontTTF::DrawText(cx + 64, y + (r.sub[0] ? 5 : 13), big ? 19.0f : 15.5f, t, P.text, big);
                if (r.sub[0]) {
                    fit(s, sizeof(s), r.sub, 12.5f, rw, false);
                    FontTTF::DrawText(cx + 64, y + 25, 12.5f, s, P.text2);
                }
                const char* hint = r.hint[0] ? r.hint : "";
                bool same = true;
                for (int q = 0; hint[q] || r.title[q]; q++) if (hint[q] != r.title[q]) { same = false; break; }
                if (hint[0] && !same) {
                    char hb[48]; fit(hb, sizeof(hb), hint, 12.0f, 84, false);
                    int hw = FontTTF::MeasureText(12.0f, hb);
                    FontTTF::DrawText(cx + cw - 28 - hw, y + 15, 12.0f, hb, P.text2);
                }
            }
            y += lh;
        }
        if (g_nlines == 0) {
            char m[140] = "No results for ";
            int n = 15; for (int i = 0; g_q[i] && n < 130; i++) m[n++] = g_q[i];
            m[n] = 0;
            char mb[140]; fit(mb, sizeof(mb), m, 15.0f, cw - 80, false);
            FontTTF::DrawText(cx + 28, body_y + 14, 15.0f, mb, P.text2);
        }
        // scroll indicator
        int tot = body_total();
        if (tot > bv) {
            int th = bv * bv / tot; if (th < 24) th = 24;
            int ty = body_y + (bv - th) * g_scroll / (tot - bv);
            MDraw::RoundRect(cx + cw - 8, ty, 3, th, 1, P.text2, 120);
        }
    }
    // footer
    int sc = g_nres ? g_res[g_sel].cat : -1;
    const char* foot = sc == SearchIndex::CAT_FILE ? "Enter open   Ctrl+Enter show folder   Tab next group   Esc close"
                     : sc == SearchIndex::CAT_ANSWER ? "Enter copy the answer   Esc close"
                     : sc == SearchIndex::CAT_COMMAND ? "Enter run in a terminal   Esc close"
                     : "Enter open   Tab next group   Esc close";
    FontTTF::DrawText(cx + 22, cy + ch - FOOT_H + 8, 12.0f, foot, P.text2);
    if (!SearchIndex::Enabled()) {
        FontTTF::DrawText(cx + 22, body_y + 4, 14.0f, "Search is turned off (Settings > Search)", P.text2);
    }
}

int line_at(int ch, int y) {
    (void)ch;
    int body_y = HEAD_H + 2;
    if (y < body_y || y >= body_y + body_view()) return -1;
    int rel = y - body_y + g_scroll, acc = 0;
    for (int i = 0; i < g_nlines; i++) {
        int lh = line_h(g_lines[i]);
        if (rel < acc + lh) return g_lines[i].res >= 0 ? g_lines[i].res : -1;
        acc += lh;
    }
    return -1;
}

uint32_t g_click_pending = 0;       // 1 + result index, served by Pump

void input_cb(Window* win, int ev, int p1, int p2) {
    int ch = win ? win->content_h : 0;
    if (ev == 1) {
        int r = line_at(ch, p2);
        if (r >= 0) { g_sel = r; g_click_pending = (uint32_t)r + 1; redraw(); }
    } else if (ev == 3) {
        int mx = body_total() - body_view(); if (mx < 0) mx = 0;
        g_scroll += (p1 > 0) ? ROW_H : -ROW_H;
        if (g_scroll < 0) g_scroll = 0;
        if (g_scroll > mx) g_scroll = mx;
        redraw();
    } else if (ev == 5) {
        // a pointer resting where the panel opened must not take the selection: only real movement does
        bool moved = (p1 != g_mx || p2 != g_my) && g_mx != -1;
        g_mx = p1; g_my = p2;
        if (!moved) return;
        int r = line_at(ch, p2);
        if (r >= 0 && r != g_sel) { g_sel = r; g_anim_ms = Timer::GetRealMs(); redraw(); }
    }
}

void ensure_window() {
    if (g_wid > 0) {
        Window* w = WindowManager::GetWindow(g_wid);
        if (w && w->state != WIN_CLOSED) return;
    }
    g_wid = WindowManager::CreateWindow("Search", -1, -1, PW, 200, render_cb, input_cb);
    Window* w = WindowManager::GetWindow(g_wid);
    if (!w) return;
    w->has_titlebar = false;
    w->resizable = false;
    w->closable = false;
    w->visible = false;
    w->bg_color = 0xFF1E1F27;
    w->open_tint = 0xFF1E1F27;
}

void open_now() {
    Window* fw = WindowManager::GetFocusedWindow();
    ensure_window();
    if (g_wid < 0) return;
    g_prev_focus = (fw && fw->id != g_wid) ? fw->id : -1;
    g_qlen = 0; g_q[0] = 0;
    g_sel_init = false;
    g_hover = -1;
    g_mx = -1; g_my = -1;
    g_click_pending = 0;
    g_open_ms = Timer::GetRealMs();
    g_caret_ms = g_open_ms;
    SearchIndex::RequestRescan();
    requery();
    layout();
    WindowManager::SetVisible(g_wid, true);
    WindowManager::Focus(g_wid);
    g_open = true;
    redraw();
}

void close_now(bool restore_focus) {
    if (!g_open) return;
    g_open = false;
    WindowManager::SetVisible(g_wid, false);
    int prev = g_prev_focus;
    g_prev_focus = -1;
    if (restore_focus && prev > 0 && WindowManager::GetWindow(prev)) WindowManager::Focus(prev);
    redraw();
}

void activate(int idx, bool reveal) {
    if (idx < 0 || idx >= g_nres) return;
    SearchIndex::Result r = g_res[idx];
    bool isdir = g_isdir[idx];
    close_now(false);
    do_activate(r, reveal, isdir);
}

void next_group(bool back) {
    if (g_nres == 0) return;
    int cur = hdr_for(g_res[g_sel].cat, g_qlen == 0);
    if (!back) {
        for (int i = g_sel + 1; i < g_nres; i++)
            if (hdr_for(g_res[i].cat, g_qlen == 0) != cur) { g_sel = i; return; }
        g_sel = 0;
    } else {
        int i = g_sel;
        while (i > 0 && hdr_for(g_res[i - 1].cat, g_qlen == 0) == cur) i--;   // start of this group
        if (i > 0) {
            int pg = hdr_for(g_res[i - 1].cat, g_qlen == 0);
            while (i > 0 && hdr_for(g_res[i - 1].cat, g_qlen == 0) == pg) i--;
            g_sel = i;
        } else {
            g_sel = g_nres - 1;
            while (g_sel > 0 && hdr_for(g_res[g_sel - 1].cat, g_qlen == 0) == hdr_for(g_res[g_nres - 1].cat, g_qlen == 0)) g_sel--;
        }
    }
}

void handle_key(const KeyEv& e) {
    int key = e.key;
    g_caret_ms = Timer::GetRealMs();
    if (key == KEY_ESC) { close_now(true); return; }
    if (key == KEY_UP)   { if (g_nres) g_sel = g_sel > 0 ? g_sel - 1 : g_nres - 1; }
    else if (key == KEY_DOWN) { if (g_nres) g_sel = g_sel + 1 < g_nres ? g_sel + 1 : 0; }
    else if (key == KEY_PAGEUP)   { g_sel -= 5; if (g_sel < 0) g_sel = 0; }
    else if (key == KEY_PAGEDOWN) { g_sel += 5; if (g_sel >= g_nres) g_sel = g_nres ? g_nres - 1 : 0; }
    else if (key == KEY_TAB) next_group(e.shift != 0);
    else if (key == KEY_ENTER || key == KEY_KP_ENTER) {
        if (g_nres) activate(g_sel, e.ctrl != 0);
        return;
    } else if (key == KEY_BACKSPACE) {
        if (e.ctrl) { g_qlen = 0; g_q[0] = 0; }
        else if (g_qlen > 0) g_q[--g_qlen] = 0;
        requery();
        return;
    } else if ((e.ctrl && (key == KEY_C || key == KEY_X || key == KEY_V)) || (key == KEY_INSERT && (e.ctrl || e.shift))) {
        const bool paste = key == KEY_V || (key == KEY_INSERT && e.shift);
        if (paste) g_qlen = FieldClip::Append(g_q, QMAX, g_qlen, ClipboardManager::GetText());
        else if (g_qlen) ClipboardManager::SetText(g_q);
        if (key == KEY_X) { g_qlen = 0; g_q[0] = 0; }
        requery();
        return;
    } else if (e.ctrl && key == KEY_U) {
        g_qlen = 0; g_q[0] = 0; requery(); return;
    } else if (!e.ctrl && !e.alt) {
        char c = Keyboard::KeyToChar((Key)key, e.shift != 0, e.caps != 0);
        if (c >= 32 && c < 127 && g_qlen < QMAX - 1) {
            g_q[g_qlen++] = c; g_q[g_qlen] = 0;
            requery();
            return;
        }
    } else return;
    ensure_visible();
    redraw();
}

}  // namespace

namespace SearchPanel {

void Request() { __atomic_add_fetch(&g_req, 1, __ATOMIC_ACQ_REL); Graphics::MarkUIDirty(); }

bool IsOpen() { return g_open; }

void Close() { close_now(true); }

bool KeyEvent(int key, bool pressed, bool shift, bool ctrl, bool alt) {
    if (!g_open) return false;
    // modifiers alone and releases are swallowed too: nothing reaches the app behind
    static bool s_space_down = false;      // super+space toggles on the first press only: a typematic
    if (key == KEY_SPACE) { if (!pressed) s_space_down = false; }   // repeat of the opening chord closed the panel at once
    if (!pressed) return true;
    uint32_t h = __atomic_load_n(&g_kq_head, __ATOMIC_RELAXED);
    uint32_t t = __atomic_load_n(&g_kq_tail, __ATOMIC_ACQUIRE);
    if ((h + 1) % KQ == t) return true;     // full: drop
    if (key == KEY_LSHIFT || key == KEY_RSHIFT || key == KEY_LCTRL || key == KEY_RCTRL ||
        key == KEY_LALT || key == KEY_RALT || key == KEY_LSUPER || key == KEY_RSUPER) return true;
    if (key == KEY_SPACE && Keyboard::Moment().super) {
        // the chord that opened the panel may still be repeating: ignore it for the first 700 ms
        if (!s_space_down && Timer::GetRealMs() - g_open_ms > 700) { s_space_down = true; Request(); }
        return true;
    }
    g_kq[h].key = key; g_kq[h].shift = shift; g_kq[h].ctrl = ctrl; g_kq[h].alt = alt;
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
        // drop stale keys
        __atomic_store_n(&g_kq_tail, __atomic_load_n(&g_kq_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        return;
    }
    // the window lost focus (a click outside): close, keep the new focus
    Window* w = WindowManager::GetWindow(g_wid);
    if (!w || w->state == WIN_CLOSED) { g_open = false; return; }
    Window* fw = WindowManager::GetFocusedWindow();
    if ((!fw || fw->id != g_wid) && Timer::GetRealMs() - g_open_ms > 250) { close_now(false); return; }
    {
        uint32_t nw = Timer::GetRealMs();
        int ph = (int)((nw - g_caret_ms) / 530) & 1;
        if (ph != g_caret_phase || g_animating) { g_caret_phase = ph; WindowManager::MarkDirty(g_wid); }
    }
    uint32_t t = __atomic_load_n(&g_kq_tail, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t h = __atomic_load_n(&g_kq_head, __ATOMIC_ACQUIRE);
        if (t == h) break;
        KeyEv e = g_kq[t];
        t = (t + 1) % KQ;
        __atomic_store_n(&g_kq_tail, t, __ATOMIC_RELEASE);
        if (g_open) handle_key(e);
    }
    if (g_open && g_click_pending) {
        int idx = (int)g_click_pending - 1;
        g_click_pending = 0;
        activate(idx, false);
    }
}

void RegisterSettingItems() {
    struct It { const char* page; const char* label; const char* kw; };
    static const It items[] = {
        { "network", "Wi-Fi", "wifi wireless internet connect network" },
        { "network", "Join automatically", "wifi auto join remembered networks" },
        { "display", "Resolution", "screen size monitor display" },
        { "display", "Refresh rate", "hz fps smooth monitor" },
        { "display", "Brightness", "screen dim bright backlight" },
        { "audio", "Mute", "sound volume silence speaker" },
        { "audio", "Volume", "sound loud quiet speaker output" },
        { "personalize", "Dark mode", "dark light appearance theme night" },
        { "personalize", "Accent colour", "color colour theme highlight" },
        { "personalize", "Wallpaper", "background desktop picture image live" },
        { "personalize", "Animations", "motion effects windows" },
        { "personalize", "Window shadows", "shadow drop windows" },
        { "personalize", "Lock screen", "lock clock smoke sign in" },
        { "a11y", "Reduce motion", "animation accessibility calm" },
        { "a11y", "Increase contrast", "high contrast accessibility" },
        { "a11y", "Sticky keys", "keyboard accessibility shortcut" },
        { "a11y", "Sound on window switch", "screen reader blind accessibility beep" },
        { "language", "24-hour time", "clock 12 hour format" },
        { "language", "Keyboard layout", "qwerty azerty input language" },
        { "shortcuts", "Keyboard shortcuts", "hotkeys keys super" },
        { "notifications", "Do Not Disturb", "dnd quiet focus silence notifications" },
        { "notifications", "Quiet hours", "schedule night do not disturb" },
        { "search", "Search files", "index files find spotlight" },
        { "search", "Clear recent searches", "history forget privacy" },
        { "storage", "Disk write guard", "disk safety protect write" },
        { "backup", "Back up now", "backup restore copy save" },
        { "system", "Set time automatically", "clock ntp time zone date" },
        { "system", "Compress inactive memory", "ram kmemx memory" },
        { "linux", "Use Linux", "vm virtual machine alpine debian" },
        { "apps", "Install an app", "package kpkg software store uninstall" },
        { "security", "Add a user", "account password sign in administrator" },
        { "power", "Power plan", "battery performance saver governor" },
        { "about", "About Kurono", "version cpu kernel hostname info" },
    };
    for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); i++)
        SearchIndex::RegisterSettingsItem(items[i].page, items[i].label, items[i].kw);
}

void DrawGlyph(int x, int y, int s, unsigned int color, unsigned int inner) {
    // a magnifier: ring + handle
    int r = s * 5 / 11;
    int cx = x + r + 1, cy = y + r + 1;
    MDraw::Circle(cx, cy, r, color, 255);
    MDraw::Circle(cx, cy, r - 2, inner, 255);
    for (int i = 0; i < 3; i++)
        Graphics::DrawLine(cx + r * 7 / 10 + i - 1, cy + r * 7 / 10, x + s - 2 + i - 1, y + s - 2, color);
}

}  // namespace SearchPanel

namespace SearchStats {
bool Enabled() { return SearchIndex::Enabled(); }
bool Ready() { return SearchIndex::Ready(); }
int  Files() { return SearchIndex::IndexedFileCount(); }
int  Bytes() { return SearchIndex::IndexBytes(); }
int  Recents() { return SearchIndex::Recents(nullptr, 0); }
void ClearRecents() { SearchIndex::ClearRecents(); }
}  // namespace SearchStats

// end
