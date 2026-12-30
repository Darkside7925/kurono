// store.cpp: the Store app. the sidebar and the content follow the design in
// kw/store-design/FINAL/DESIGN.md. everything that is not drawing goes through
// store/store_api.h, which never blocks. the kernel kui backend is used today, and the same
// source builds for ring 3 once store_api has its ring-3 half.
#include "../kui/kui.h"
#include "../kui/kui_image.h"
#include "../store/store_api.h"
#include "../store/store_installed.h"

namespace {

using kui::Color;
using kui::Face;

// small helpers
int  sl(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sc(char* d, const char* s, int cap) { int i = 0; if (s) for (; s[i] && i < cap - 1; i++) d[i] = s[i]; if (cap > 0) d[i] = 0; }
void sa(char* d, const char* s, int cap) { int n = sl(d); sc(d + n, s, cap - n); }
bool seq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
void sau(char* d, uint64_t v, int cap) {
    char t[24]; int k = 0; if (!v) t[k++] = '0';
    while (v && k < 23) { t[k++] = (char)('0' + v % 10); v /= 10; }
    char r[24]; int j = 0; while (k) r[j++] = t[--k]; r[j] = 0; sa(d, r, cap);
}
void fmt_size(char* out, int cap, uint64_t b) {
    out[0] = 0;
    if (!b) { sc(out, "-", cap); return; }
    uint64_t mb10 = b * 10 / (1024 * 1024);
    if (mb10 >= 10240) { uint64_t g10 = b * 10 / (1024ull * 1024 * 1024); sau(out, g10 / 10, cap); sa(out, ".", cap); sau(out, g10 % 10, cap); sa(out, " GB", cap); }
    else if (mb10 >= 100) { sau(out, mb10 / 10, cap); sa(out, " MB", cap); }
    else { sau(out, mb10 / 10, cap); sa(out, ".", cap); sau(out, mb10 % 10, cap); sa(out, " MB", cap); }
}
char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

// theme
struct Pal {
    Color bg, side, surface, surface2, chip, line, text, text2, text3, accent, accent_text, sel;
    Color kur, kur_bg, lin, lin_bg, mine, mine_bg, warn, danger;
    bool dark;
};
Pal pal() {
    const kui::Theme& t = kui::CurrentTheme();
    Pal p;
    p.dark = t.pal.dark;
    p.accent = t.pal.accent ? t.pal.accent : 0xFF0A84FF;
    if (p.dark) {
        p.bg = 0xFF1B1C21; p.side = 0xFF1A1B20; p.surface = 0xFF25262D; p.surface2 = 0xFF2F3038; p.chip = 0xFF3A3B44;
        p.line = 0xFF2E2F37; p.text = 0xFFF2F3F8; p.text2 = 0xFFA4A6B2; p.text3 = 0xFF737584; p.accent_text = 0xFF4DA3FF;
        p.sel = 0xFF2C2D35; p.kur = 0xFF3DDBB0; p.kur_bg = 0xFF173A33; p.lin = 0xFFB79CFF; p.lin_bg = 0xFF2D2648;
        p.mine = 0xFFA4A6B2; p.mine_bg = 0xFF2A2B33; p.warn = 0xFFFFB340; p.danger = 0xFFFF6B61;
    } else {
        p.bg = 0xFFF5F5F7; p.side = 0xFFEDEDF0; p.surface = 0xFFFFFFFF; p.surface2 = 0xFFECECF1; p.chip = 0xFFE1E1E8;
        p.line = 0xFFE2E2E8; p.text = 0xFF1C1C1E; p.text2 = 0xFF5F6068; p.text3 = 0xFF8E8F98; p.accent_text = 0xFF0068D6;
        p.sel = 0xFFDCDCE2; p.kur = 0xFF0B8F6E; p.kur_bg = 0xFFDCF4EC; p.lin = 0xFF6B47D6; p.lin_bg = 0xFFECE6FF;
        p.mine = 0xFF5F6068; p.mine_bg = 0xFFEBEBF0; p.warn = 0xFFB86E00; p.danger = 0xFFD93025;
    }
    return p;
}

const char* const kCatNames[7] = { "Internet", "Graphics", "Sound & Video", "Office", "Development", "Games", "Utilities" };
const char* const kCatLine[7] = {
    "Browsers, mail, chat and everything that talks to the network.",
    "Paint, draw, edit photos and make diagrams.",
    "Play and make music and video.",
    "Write, calculate, present and read documents.",
    "Editors, tools and languages for making software.",
    "Games to play on Kurono.",
    "Small tools that keep the computer tidy.",
};

// apps worth showing first on Discover (picked by hand)
const char* const kPicks[] = {
    // a first set of apps that already run natively on kurono, so the first things a person
    // tries work. ids the catalog does not have are skipped.
    "org.gnome.Shotwell", "com.github.xournalpp.xournalpp", "org.gnome.Maps", "org.gnome.Evince",
    "org.gnome.TextEditor", "org.xfce.mousepad", "org.geany.Geany", "com.transmissionbt.transmission",
    "org.gnome.Calculator", "org.pwmt.zathura", nullptr
};

// images
struct Slot { char key[176]; kui::img::Image im; uint32_t used; uint8_t state; };   // state 1 ok 2 failed
const int NSLOT = 96;
Slot g_img[NSLOT];
uint32_t g_tick = 0;

const kui::img::Image* image(const char* path, int maxw, int maxh) {
    if (!path || !path[0]) return nullptr;
    g_tick++;
    int free_i = -1, lru = 0;
    for (int i = 0; i < NSLOT; i++) {
        if (g_img[i].state && seq(g_img[i].key, path)) { g_img[i].used = g_tick; return g_img[i].state == 1 ? &g_img[i].im : nullptr; }
        if (!g_img[i].state && free_i < 0) free_i = i;
        if (g_img[i].used < g_img[lru].used) lru = i;
    }
    int i = free_i >= 0 ? free_i : lru;
    if (g_img[i].state == 1) kui::img::Free(&g_img[i].im);
    sc(g_img[i].key, path, sizeof(g_img[i].key));
    g_img[i].used = g_tick;
    kui::img::Image im = { 0, 0, nullptr };
    if (!kui::img::LoadFile(path, &im)) { g_img[i].state = 2; return nullptr; }
    // keep it at most twice the size it is drawn at
    if (im.w > maxw * 2 || im.h > maxh * 2) {
        int w = im.w, h = im.h;
        while (w > maxw * 2 || h > maxh * 2) { w /= 2; h /= 2; }
        kui::img::Image sm = { 0, 0, nullptr };
        if (w > 0 && h > 0 && kui::img::Resize(im, w, h, &sm)) { kui::img::Free(&im); im = sm; }
    }
    g_img[i].im = im;
    g_img[i].state = 1;
    return &g_img[i].im;
}

// the app
enum Page { P_DISCOVER, P_CATEGORY, P_SEARCH, P_APP, P_INSTALLED, P_UPDATES };
enum Act {
    A_NONE, A_NAV, A_CAT, A_APP, A_INSTALL, A_OPEN, A_CANCEL, A_BACK, A_TRY_KURONO, A_MOVE_LINUX,
    A_KURONO_ANYWAY, A_REMOVE, A_FILTER, A_REFRESH, A_SEARCHBOX, A_OPEN_ID, A_DETAILS, A_INSTALL_LINUX, A_CHECK
};
struct Hit { kui::Rect r; int act, arg; };

struct Store : kui::AppHandler {
    Page page = P_DISCOVER, back_page = P_DISCOVER;
    int cat = 0, app = -1, filter = 0;
    int scroll[6] = { 0, 0, 0, 0, 0, 0 };
    int content_h = 0;
    char query[64] = { 0 };
    bool search_focus = false;
    bool details = false;
    Hit hits[200];
    int nhits = 0;
    int hover = -1;
    int mx = -1, my = -1;
    uint32_t last_seq = 0;
    char toast[120] = { 0 };
    uint32_t toast_ms = 0;

    void hit(int x, int y, int w, int h, int act, int arg = 0) {
        if (nhits < 200) hits[nhits++] = { { x, y, w, h }, act, arg };
    }
    bool hovered(int x, int y, int w, int h) const { return mx >= x && my >= y && mx < x + w && my < y + h; }

    // primitives
    void icon(kui::Canvas& c, const StoreCat::Reader* R, int idx, int x, int y, int s, const Pal& p, const char* name) {
        char path[160];
        const kui::img::Image* im = nullptr;
        if (idx >= 0 && StoreApi::IconPath(idx, path, sizeof(path))) im = image(path, s, s);
        if (im) { c.BlitScaledRounded({ x, y, s, s }, im->px, im->w, im->h, im->w, s / 6, false); return; }
        (void)R;
        c.RoundRect(x, y, s, s, s / 4, p.surface2, 255);
        char l[2] = { name && name[0] ? (char)(name[0] >= 'a' && name[0] <= 'z' ? name[0] - 32 : name[0]) : '?', 0 };
        int fs = s / 2;
        int w = kui::MeasureWidth(Face::SansBold, (float)fs, l);
        c.Text(x + (s - w) / 2, y + (s - fs) / 2 - fs / 8, Face::SansBold, (float)fs, l, p.text2);
    }

    int button(kui::Canvas& c, int x, int y, const char* label, int style, int act, int arg, const Pal& p, int h = 28, int minw = 0) {
        // style 0 get (surface2 + accent text), 1 primary, 2 quiet, 3 danger
        int fs = h >= 36 ? 14 : 13;
        int w = kui::MeasureWidth(Face::SansBold, (float)fs, label) + (h >= 36 ? 44 : 30);
        if (w < minw) w = minw;
        bool hv = hovered(x, y, w, h);
        Color bgc = style == 1 ? p.accent : style == 3 ? (p.dark ? 0xFF3F2226 : 0xFFFDE7E5) : p.surface2;
        if (hv) bgc = kui::Mix(bgc, p.dark ? 0xFFFFFFFF : 0xFF000000, 20);
        Color fg = style == 0 ? p.accent_text : style == 1 ? 0xFFFFFFFF : style == 3 ? p.danger : p.text;
        c.RoundRect(x, y, w, h, h / 2, bgc, 255);
        int tw = kui::MeasureWidth(Face::SansBold, (float)fs, label);
        c.Text(x + (w - tw) / 2, y + (h - fs) / 2 - 2, Face::SansBold, (float)fs, label, fg);
        hit(x, y, w, h, act, arg);
        return w;
    }

    int badge(kui::Canvas& c, int x, int y, const char* label, Color fg, Color bgc, bool ring = false) {
        int w = kui::MeasureWidth(Face::SansBold, 11.5f, label) + 26;
        if (ring) c.RoundOutline(x, y, w, 22, 11, fg, 120);
        else c.RoundRect(x, y, w, 22, 11, bgc, 255);
        c.RoundOutline(x + 8, y + 6, 10, 10, 2, fg, 255);   // the window glyph
        c.FillRect(x + 8, y + 6, 10, 3, fg);
        c.Text(x + 22, y + 3, Face::SansBold, 11.5f, label, fg);
        return w;
    }

    int wrap(kui::Canvas& c, int x, int y, int w, const char* s, Face f, float px, Color col, int line_h, int max_lines = 99) {
        int lines = 0;
        char buf[256];
        while (s && *s && lines < max_lines) {
            while (*s == ' ') s++;
            int nl = 0; while (s[nl] && s[nl] != '\n') nl++;
            int fit = kui::FitChars(f, px, s, w);
            if (fit > nl) fit = nl;
            if (fit < nl) { int b = fit; while (b > 0 && s[b] != ' ') b--; if (b > 0) fit = b; }
            if (fit <= 0) fit = nl > 0 ? 1 : 0;
            int n = fit < 255 ? fit : 255;
            for (int i = 0; i < n; i++) buf[i] = s[i];
            buf[n] = 0;
            if (lines == max_lines - 1 && s[fit] && s[fit] != '\n') c.TextFit(x, y + lines * line_h, f, px, s, col, w);
            else c.Text(x, y + lines * line_h, f, px, buf, col);
            lines++;
            s += fit;
            if (*s == '\n') { s++; if (*s == '\n') { lines++; s++; } }
            if (nl == 0 && !*s) break;
        }
        return lines * line_h;
    }

    // what the main button says for an app; returns the action
    int app_action(const char* id, char* label, int cap, int* style, StoreApi::Job* jout = nullptr) {
        StoreApi::AppState st; StoreApi::State(id, &st);
        StoreApi::Job j;
        bool hasj = StoreApi::JobFor(id, &j);
        if (jout) { if (hasj) *jout = j; else jout->id[0] = 0; }
        if (hasj && j.active) {
            *style = 1;
            switch (j.step) {
                case StoreApi::JS_QUEUED: sc(label, "Waiting", cap); break;
                case StoreApi::JS_DOWNLOAD: sc(label, "Downloading", cap); break;
                case StoreApi::JS_CHECK: sc(label, "Checking", cap); break;
                case StoreApi::JS_TRY: sc(label, "Trying... ", cap); sau(label, j.trial_s, cap); sa(label, " s", cap); break;
                case StoreApi::JS_LINUX_START: sc(label, "Starting Linux", cap); break;
                case StoreApi::JS_REMOVE: sc(label, "Removing", cap); break;
                default: sc(label, "Installing", cap); break;
            }
            return A_CANCEL;
        }
        if (st.place != StoreApi::PL_NONE) { sc(label, "Open", cap); *style = 2; return A_OPEN; }
        sc(label, "Get", cap); *style = 0;
        return A_INSTALL;
    }

    void place_badge(kui::Canvas& c, int x, int y, const StoreApi::AppState& st, const Pal& p) {
        switch (st.place) {
            case StoreApi::PL_KURONO: case StoreApi::PL_KPKG: badge(c, x, y, "Runs on Kurono", p.kur, p.kur_bg); break;
            case StoreApi::PL_BUILTIN: badge(c, x, y, "Built in", p.mine, p.mine_bg); break;
            case StoreApi::PL_LINUX: badge(c, x, y, "Runs in Linux", p.lin, p.lin_bg); break;
            case StoreApi::PL_MYLINUX: badge(c, x, y, "On your Linux", p.mine, p.mine_bg, true); break;
            default:
                if (st.remembered == 1) badge(c, x, y, "Runs on Kurono", p.kur, p.kur_bg);
                else if (st.remembered == 2) badge(c, x, y, "Needs Linux", p.lin, p.lin_bg);
                else badge(c, x, y, "Not tried yet", p.text2, p.surface2);
        }
    }

    // sidebar
    void sidebar(kui::Canvas& c, int H, const Pal& p) {
        const int W = 224;
        c.FillRect(0, 0, W, H, p.side);
        // search field
        Color sf = p.surface;
        c.RoundRect(12, 10, W - 24, 34, 9, sf, 255);
        if (search_focus) c.RoundOutline(12, 10, W - 24, 34, 9, p.accent, 255);
        c.Circle(30, 26, 5, p.text3, 255); c.Circle(30, 26, 3, sf, 255);
        c.DrawLine(33, 29, 37, 33, p.text3, 2);
        if (query[0]) c.TextFit(46, 18, Face::Sans, 13.5f, query, p.text, W - 70);
        else c.Text(46, 18, Face::Sans, 13.5f, "Search apps", p.text3);
        if (search_focus) { int tw = kui::MeasureWidth(Face::Sans, 13.5f, query); c.FillRect(47 + tw, 17, 2, 17, p.accent); }
        else c.Text(W - 56, 19, Face::Sans, 11.0f, "Ctrl K", p.text3);
        hit(12, 10, W - 24, 34, A_SEARCHBOX);
        int y = 56;
        auto item = [&](const char* label, bool sel, int act, int arg, int count) {
            bool hv = hovered(12, y, W - 24, 32);
            if (sel) c.RoundRect(12, y, W - 24, 32, 8, p.sel, 255);
            else if (hv) c.RoundRect(12, y, W - 24, 32, 8, p.sel, 140);
            c.Circle(31, y + 16, 3, sel ? p.accent : p.text3, 255);
            c.Text(46, y + 8, sel ? Face::SansBold : Face::Sans, 13.5f, label, p.text);
            if (count > 0) {
                char n[8]; n[0] = 0; sau(n, (uint64_t)count, sizeof(n));
                int nw = kui::MeasureWidth(Face::SansBold, 11.0f, n) + 10;
                if (nw < 18) nw = 18;
                c.RoundRect(W - 22 - nw, y + 7, nw, 18, 9, p.accent, 255);
                c.Text(W - 22 - nw + (nw - kui::MeasureWidth(Face::SansBold, 11.0f, n)) / 2, y + 8, Face::SansBold, 11.0f, n, 0xFFFFFFFF);
            }
            hit(12, y, W - 24, 32, act, arg);
            y += 32;
        };
        item("Discover", page == P_DISCOVER, A_NAV, P_DISCOVER, 0);
        c.Text(22, y + 12, Face::SansBold, 11.0f, "Categories", p.text3); y += 32;
        for (int i = 0; i < 7; i++) item(kCatNames[i], page == P_CATEGORY && cat == i, A_CAT, i, 0);
        c.Text(22, y + 12, Face::SansBold, 11.0f, "Your apps", p.text3); y += 32;
        item("Installed", page == P_INSTALLED, A_NAV, P_INSTALLED, 0);
        item("Updates", page == P_UPDATES, A_NAV, P_UPDATES, StoreApi::UpdatesCount());
        // activity card
        StoreApi::Job j;
        if (StoreApi::CurrentJob(&j) && j.active && H - 76 > y) {
            int cy = H - 76;
            c.RoundRect(12, cy, W - 24, 64, 12, p.surface, 255);
            const StoreCat::Reader* R = StoreApi::Catalog();
            int idx = R ? R->FindId(j.id) : -1;
            icon(c, R, idx, 22, cy + 14, 32, p, j.name);
            char t[80]; sc(t, j.step == StoreApi::JS_TRY ? "Trying " : "Installing ", sizeof(t)); sa(t, j.name, sizeof(t));
            c.TextFit(62, cy + 10, Face::SansBold, 12.5f, t, p.text, W - 86);
            char l[80];
            if (j.step == StoreApi::JS_TRY) { sc(l, "On Kurono, ", sizeof(l)); sau(l, j.trial_s, sizeof(l)); sa(l, " s", sizeof(l)); }
            else sc(l, j.line, sizeof(l));
            c.TextFit(62, cy + 27, Face::Sans, 11.5f, l, p.text2, W - 86);
            c.RoundRect(62, cy + 46, W - 98, 5, 2, p.surface2, 255);
            c.RoundRect(62, cy + 46, (W - 98) * (j.pct > 100 ? 100 : j.pct) / 100, 5, 2, p.accent, 255);
            hit(12, cy, W - 24, 64, A_OPEN_ID, idx);
        }
    }

    // rows and cards
    void app_row(kui::Canvas& c, const StoreCat::Reader* R, int idx, int x, int y, int w, const Pal& p, int num = 0) {
        StoreCat::App a;
        if (!R->Get(idx, &a)) return;
        int ix = x;
        if (num) { char n[4]; n[0] = 0; sau(n, (uint64_t)num, sizeof(n)); c.Text(x, y + 10, Face::Display, 24.0f, n, p.text3); ix += 30; }
        icon(c, R, idx, ix, y + 6, 40, p, a.name);
        char label[32]; int style;
        int act = app_action(a.id, label, sizeof(label), &style);
        int bw = kui::MeasureWidth(Face::SansBold, 13.0f, label) + 30;
        int tx = ix + 52, tw = x + w - bw - tx - 12;
        c.TextFit(tx, y + 7, Face::SansBold, 14.5f, a.name, p.text, tw);
        c.TextFit(tx, y + 27, Face::Sans, 12.0f, a.summary ? a.summary : "", p.text2, tw);
        hit(x, y, w - bw - 8, 52, A_APP, idx);
        button(c, x + w - bw, y + 12, label, style, act, idx, p);
        c.FillRect(tx, y + 51, x + w - tx, 1, p.line);
    }

    // pages
    int discover(kui::Canvas& c, int x0, int y, int W, const Pal& p) {
        const StoreCat::Reader* R = StoreApi::Catalog();
        if (!R || R->Count() == 0) return empty_catalog(c, x0, y, W, p);
        int picks[8], np = 0;
        for (int i = 0; kPicks[i] && np < 8; i++) {
            int k = R->FindId(kPicks[i]);
            if (k < 0) { char t[128]; sc(t, kPicks[i], sizeof(t)); sa(t, ".desktop", sizeof(t)); k = R->FindId(t); }   // older AppStream ids
            if (k >= 0) picks[np++] = k;
        }
        // Discover: window apps Alpine or Kurono has (console apps only in search and categories)
        const int SRC = StoreCat::AV_ALPINE | StoreCat::AV_KPKG;
        int pop0[40]; int np0 = R->Popular(-1, pop0, 40, SRC);
        int pop[16]; int npop = 0;
        for (int i = 0; i < np0 && npop < 16; i++) { StoreCat::App t; if (R->Get(pop0[i], &t) && t.kind != 1) pop[npop++] = pop0[i]; }
        for (int i = 0; i < npop && np < 4; i++) { bool dup = false; for (int k = 0; k < np; k++) if (picks[k] == pop[i]) dup = true; if (!dup) picks[np++] = pop[i]; }
        // hero: the first pick
        int hero = np ? picks[0] : -1;
        if (hero >= 0) {
            StoreCat::App a; R->Get(hero, &a);
            int hh = 290;
            c.GradientV(x0, y, W, hh, 0xFF43205A, 0xFF1F1030, 18);
            char sp[160];
            const kui::img::Image* shot = StoreApi::ShotPath(hero, 0, sp, sizeof(sp)) ? image(sp, 560, 350) : nullptr;
            c.PushClip(x0, y, W, hh);
            if (shot) {
                c.SoftShadow((float)(x0 + 400), (float)(y + 42), 560.0f, 350.0f, 12.0f, 24.0f, 12.0f, 140);
                c.BlitScaledRounded({ x0 + 400, y + 42, 560, 350 }, shot->px, shot->w, shot->h, shot->w, 12, true);
            } else {
                icon(c, R, hero, x0 + W - 230, y + 60, 170, p, a.name);
            }
            c.PopClip();
            int tx = x0 + 34;
            c.TextTracked(tx, y + 32, Face::SansBold, 11.0f, "EDITOR'S PICK", 0xFFFF9CCB, 1.1f);
            int ty = y + 52;
            ty += wrap(c, tx, ty, 340, a.name, Face::Display, 40.0f, 0xFFFFFFFF, 42, 2) + 8;
            ty += wrap(c, tx, ty, 340, a.summary ? a.summary : "", Face::Sans, 13.5f, 0xBEFFFFFF, 20, 3);
            icon(c, R, hero, tx, y + hh - 80, 48, p, a.name);
            c.TextFit(tx + 60, y + hh - 76, Face::SansBold, 14.5f, a.name, 0xFFFFFFFF, 200);
            c.TextFit(tx + 60, y + hh - 56, Face::Sans, 12.0f, a.developer ? a.developer : "", 0x99FFFFFF, 200);
            char label[32]; int style; int act = app_action(a.id, label, sizeof(label), &style);
            int bw = kui::MeasureWidth(Face::SansBold, 13.5f, label) + 44;
            c.RoundRect(x0 + 380 - bw - 6, y + hh - 74, bw, 34, 17, 0xFFFFFFFF, 255);
            c.Text(x0 + 380 - bw - 6 + 22, y + hh - 66, Face::SansBold, 13.5f, label, 0xFF1C1C1E);
            hit(x0 + 380 - bw - 6, y + hh - 74, bw, 34, act, hero);
            hit(x0, y, 380 - bw - 10, hh, A_APP, hero);
            y += hh + 26;
        }
        // worth a try + most installed
        int colw = W - 250 - 28;
        c.Text(x0, y, Face::DisplayBold, 22.0f, "Worth a try", p.text);
        c.Text(x0 + kui::MeasureWidth(Face::DisplayBold, 22.0f, "Worth a try") + 12, y + 8, Face::Sans, 12.0f, "Picked by hand", p.text2);
        int cw = (colw - 32) / 3, cy = y + 40;
        for (int k = 0; k < 3 && k + 1 < np; k++) {
            int idx = picks[k + 1];
            StoreCat::App a; R->Get(idx, &a);
            int cx = x0 + k * (cw + 16);
            int sh = cw * 10 / 16;
            char sp[160];
            const kui::img::Image* shot = StoreApi::ShotPath(idx, 0, sp, sizeof(sp)) ? image(sp, cw, sh) : nullptr;
            if (shot) c.BlitScaledRounded({ cx, cy, cw, sh }, shot->px, shot->w, shot->h, shot->w, 10, true);
            else { c.RoundRect(cx, cy, cw, sh, 10, p.surface, 255); icon(c, R, idx, cx + cw / 2 - 28, cy + sh / 2 - 28, 56, p, a.name); }
            hit(cx, cy, cw, sh, A_APP, idx);
            icon(c, R, idx, cx, cy + sh + 10, 32, p, a.name);
            char label[32]; int style; int act = app_action(a.id, label, sizeof(label), &style);
            int bw = kui::MeasureWidth(Face::SansBold, 13.0f, label) + 22;
            c.TextFit(cx + 40, cy + sh + 8, Face::SansBold, 14.0f, a.name, p.text, cw - 48 - bw);
            c.TextFit(cx + 40, cy + sh + 27, Face::Sans, 12.0f, kCatNames[a.primary_cat < 7 ? a.primary_cat : 6], p.text2, cw - 48 - bw);
            button(c, cx + cw - bw, cy + sh + 12, label, style, act, idx, p, 26);
        }
        c.Text(x0, cy + cw * 10 / 16 + 58, Face::Sans, 12.0f, "Not tried on this PC yet. Each one is tried on Kurono when you install it.", p.text2);
        int rx = x0 + colw + 28;
        c.Text(rx, y, Face::DisplayBold, 22.0f, "Most installed", p.text);
        for (int i = 0; i < 5 && i < npop; i++) app_row(c, R, pop[i], rx, y + 36 + i * 52, 250, p, i + 1);
        y += 36 + 5 * 52 + 24;
        // new in alpine
        int rec0[24]; int nr0 = R->Recent(rec0, 24, SRC);
        int rec[8]; int nr = 0;
        for (int i = 0; i < nr0 && nr < 8; i++) { StoreCat::App t; if (R->Get(rec0[i], &t) && t.kind != 1) rec[nr++] = rec0[i]; }
        if (nr > 0) {
            c.Text(x0, y, Face::DisplayBold, 22.0f, "New in Alpine", p.text);
            y += 36;
            int hw = (W - 28) / 2;
            for (int i = 0; i < nr && i < 8; i++) app_row(c, R, rec[i], x0 + (i & 1) * (hw + 28), y + (i / 2) * 56, hw, p);
            y += ((nr < 8 ? nr : 8) + 1) / 2 * 56 + 20;
        }
        return y;
    }

    int empty_catalog(kui::Canvas& c, int x0, int y, int W, const Pal& p) {
        char msg[120];
        int st = StoreApi::CatalogState(msg, sizeof(msg));
        c.Text(x0, y + 40, Face::Display, 34.0f, st == 2 ? "Getting the list of apps" : "The Store is offline", p.text);
        y += 90;
        y += wrap(c, x0, y, W - 40, st == 2 ? "Kurono is downloading the list of apps from Alpine. It takes a minute the first time; after that the Store opens at once, even offline."
                                            : "Kurono couldn't get the list of apps yet. Your apps still work. Connect to the internet and try again.",
                  Face::Sans, 14.0f, p.text2, 21, 4);
        if (msg[0]) { y += 6; c.TextFit(x0, y, Face::Sans, 12.0f, msg, p.text3, W - 40); y += 20; }
        if (st != 2) button(c, x0, y + 16, "Try again", 1, A_REFRESH, 0, p, 34);
        return y + 70;
    }

    int category(kui::Canvas& c, int x0, int y, int W, const Pal& p) {
        const StoreCat::Reader* R = StoreApi::Catalog();
        c.Text(x0, y, Face::Display, 34.0f, kCatNames[cat], p.text);
        c.Text(x0, y + 44, Face::Sans, 13.5f, kCatLine[cat], p.text2);
        y += 80;
        if (!R) return empty_catalog(c, x0, y, W, p);
        static int list[400];
        int n = R->ByCategory(cat, list, 400);
        int hw = (W - 28) / 2;
        for (int i = 0; i < n; i++) {
            int ry = y + (i / 2) * 56;
            if (ry - scroll[page] > 900) break;   // below the window: skip the rest (cheap)
            app_row(c, R, list[i], x0 + (i & 1) * (hw + 28), ry, hw, p);
        }
        return y + (n + 1) / 2 * 56 + 30;
    }

    int search(kui::Canvas& c, int x0, int y, int W, const Pal& p) {
        const StoreCat::Reader* R = StoreApi::Catalog();
        char t[96]; sc(t, "Results for \"", sizeof(t)); sa(t, query, sizeof(t)); sa(t, "\"", sizeof(t));
        c.Text(x0, y, Face::Display, 30.0f, t, p.text);
        y += 56;
        if (!R) return empty_catalog(c, x0, y, W, p);
        int list[60];
        int n = R->Search(query, list, 60);
        if (n == 0) {
            char m[120]; sc(m, "No apps match \"", sizeof(m)); sa(m, query, sizeof(m)); sa(m, "\". Check the spelling, or try a shorter word.", sizeof(m));
            wrap(c, x0, y, W, m, Face::Sans, 14.0f, p.text2, 20, 3);
            return y + 60;
        }
        for (int i = 0; i < n; i++) app_row(c, R, list[i], x0, y + i * 56, W, p);
        return y + n * 56 + 20;
    }

    void step_track(kui::Canvas& c, int x, int y, int w, const StoreApi::Job& j, const Pal& p) {
        static const char* const names[4] = { "Download", "Check", "Try on Kurono", "Install" };
        int cur = 0;
        switch (j.step) {
            case StoreApi::JS_QUEUED: case StoreApi::JS_DOWNLOAD: cur = 0; break;
            case StoreApi::JS_CHECK: cur = 1; break;
            case StoreApi::JS_TRY: cur = 2; break;
            default: cur = 3; break;
        }
        int sw = w / 4;
        for (int i = 0; i < 4; i++) {
            int sx = x + i * sw;
            bool done = i < cur, now = i == cur;
            if (i < 3) c.FillRect(sx + 24, y + 11, sw - 24, 2, done ? p.kur : p.surface2);
            if (done) { c.Circle(sx + 12, y + 12, 12, p.kur_bg, 255); c.DrawLine(sx + 7, y + 12, sx + 11, y + 16, p.kur, 2); c.DrawLine(sx + 11, y + 16, sx + 17, y + 8, p.kur, 2); }
            else if (now) { c.Circle(sx + 12, y + 12, 15, p.accent, 70); c.Circle(sx + 12, y + 12, 12, p.accent, 255); c.Circle(sx + 12, y + 12, 4, 0xFFFFFFFF, 255); }
            else c.Circle(sx + 12, y + 12, 12, p.surface2, 255);
            c.Text(sx, y + 34, Face::SansBold, 13.5f, names[i], (done || now) ? p.text : p.text2);
            char sub[48]; sub[0] = 0;
            if (i == 0) { if (j.dl_total) fmt_size(sub, sizeof(sub), j.dl_total); }
            else if (i == 1) sc(sub, done ? "Signed by Alpine" : "Alpine's signature", sizeof(sub));
            else if (i == 2) { if (now) { sau(sub, j.trial_s, sizeof(sub)); sa(sub, " of 20 s", sizeof(sub)); } else sc(sub, "20 seconds", sizeof(sub)); }
            else sc(sub, j.fell_back ? "In Linux" : "On Kurono", sizeof(sub));
            c.Text(sx, y + 53, Face::Sans, 12.0f, sub, p.text2);
        }
    }

    int app_page(kui::Canvas& c, int x0, int y, int W, const Pal& p) {
        const StoreCat::Reader* R = StoreApi::Catalog();
        StoreCat::App a;
        if (!R || app < 0 || !R->Get(app, &a)) { page = P_DISCOVER; return y; }
        StoreApi::AppState st; StoreApi::State(a.id, &st);
        char label[32]; int style; StoreApi::Job j;
        int act = app_action(a.id, label, sizeof(label), &style, &j);
        bool running = j.id[0] && j.active;
        // wash
        Color wash = st.place == StoreApi::PL_LINUX ? 0xFF2D2648 : 0xFF3A1E4F;
        if (!p.dark) wash = 0xFFE9E2F5;
        c.GradientV(x0 - 28, y - 22, W + 56, 330, (wash & 0x00FFFFFF) | 0xFF000000, (p.bg & 0x00FFFFFF) | 0xFF000000, 0);
        // back
        c.Circle(x0 + 15, y + 15, 15, p.dark ? 0xFFFFFFFF : 0xFF000000, p.dark ? 40 : 24);   // alpha goes in the last argument
        c.DrawLine(x0 + 18, y + 9, x0 + 12, y + 15, p.text, 2); c.DrawLine(x0 + 12, y + 15, x0 + 18, y + 21, p.text, 2);
        hit(x0, y, 30, 30, A_BACK);
        y += 44;
        c.SoftShadow((float)x0, (float)y, 112.0f, 112.0f, 24.0f, 24.0f, 12.0f, 110);
        icon(c, R, app, x0, y, 112, p, a.name);
        int tx = x0 + 134, tw = W - 134 - 190;
        char kick[64]; sc(kick, kCatNames[a.primary_cat < 7 ? a.primary_cat : 6], sizeof(kick));
        for (char* k = kick; *k; k++) if (*k >= 'a' && *k <= 'z') *k = (char)(*k - 32);
        c.TextTracked(tx, y + 6, Face::SansBold, 11.0f, kick, p.text2, 1.1f);
        c.TextFit(tx, y + 22, Face::Display, 38.0f, a.name, p.text, tw);
        int dx = tx;
        if (a.developer && a.developer[0]) dx += c.TextFit(tx, y + 66, Face::SansBold, 13.5f, a.developer, p.accent_text, tw / 2) + 8;
        c.TextFit(dx, y + 66, Face::Sans, 13.5f, a.summary ? a.summary : "", p.text2, tw - (dx - tx));
        place_badge(c, tx, y + 92, st, p);
        const char* bl = st.place == StoreApi::PL_KURONO ? "It runs right here on Kurono."
                       : st.place == StoreApi::PL_LINUX ? "It didn't work on Kurono yet, so it runs in Kurono's Linux."
                       : st.place == StoreApi::PL_KPKG ? "A Kurono package, made for Kurono."
                       : st.place == StoreApi::PL_MYLINUX ? "Installed on your own Linux. Kurono can open it, not change it."
                       : running ? "You can keep using the Store while it runs."
                       : st.remembered == 2 ? (st.reason[0] ? st.reason : "It didn't work on Kurono on this PC.")
                       : st.remembered ? "It worked on Kurono on this PC before."
                       : "Before it installs, Kurono tries it for 20 seconds. If it doesn't start, it goes to Linux.";
        c.TextFit(tx + 150, y + 95, Face::Sans, 12.0f, bl, p.text2, W - 150 - 134 - 20);
        // actions
        int bx = x0 + W - 150;
        if (running) {
            int cw = 150;
            c.RoundRect(bx, y + 14, cw, 40, 20, p.dark ? 0xFF164C86 : 0xFFBFDBFF, 255);
            int fw = j.step == StoreApi::JS_TRY ? cw * (j.trial_s > 20 ? 20 : j.trial_s) / 20 : cw * j.pct / 100;
            if (fw > 0) { c.PushClip(bx, y + 14, fw, 40); c.RoundRect(bx, y + 14, cw, 40, 20, p.accent, 255); c.PopClip(); }
            int lw = kui::MeasureWidth(Face::SansBold, 14.0f, label);
            c.Text(bx + (cw - lw) / 2, y + 25, Face::SansBold, 14.0f, label, 0xFFFFFFFF);
            hit(bx, y + 14, cw, 40, A_NONE);
            c.Circle(bx - 26, y + 34, 20, p.surface2, 255);
            c.DrawLine(bx - 32, y + 28, bx - 20, y + 40, p.text, 2); c.DrawLine(bx - 20, y + 28, bx - 32, y + 40, p.text, 2);
            hit(bx - 46, y + 14, 40, 40, A_CANCEL);
            const char* sn[] = { "Step 1 of 4", "Step 1 of 4", "Step 2 of 4", "Step 3 of 4", "Step 4 of 4", "Starting Linux", "Installing in Linux" };
            if (j.step < 7) c.Text(bx + cw - kui::MeasureWidth(Face::Sans, 12.0f, sn[j.step]), y + 62, Face::Sans, 12.0f, sn[j.step], p.text2);
        } else {
            button(c, bx + (st.place ? 30 : 10), y + 14, label, st.place ? 1 : 1, act, app, p, 40, st.place ? 110 : 130);
            char sz[24]; fmt_size(sz, sizeof(sz), st.size ? st.size : a.installed_size[StoreCat::SRC_ALPINE]);
            char cap[64]; sc(cap, st.version[0] ? st.version : (a.version ? a.version : ""), sizeof(cap)); sa(cap, "  ", sizeof(cap)); sa(cap, sz, sizeof(cap));
            c.Text(x0 + W - kui::MeasureWidth(Face::Sans, 12.0f, cap), y + 62, Face::Sans, 12.0f, cap, p.text2);
        }
        y += 140;
        // the last job for it failed: say why, plainly, before anything else
        if (!running && j.id[0] && j.step == StoreApi::JS_FAILED && st.place == StoreApi::PL_NONE) {
            int ch = j.detail[0] ? 116 : 90;
            c.RoundRect(x0, y, W, ch, 14, p.surface, 255);
            c.FillRect(x0, y + 14, 4, ch - 28, p.danger);
            c.Text(x0 + 22, y + 18, Face::DisplayBold, 17.0f, "It didn't install", p.text);
            wrap(c, x0 + 22, y + 46, W - 44, j.reason[0] ? j.reason : "Something went wrong.", Face::Sans, 13.0f, p.text2, 19, 2);
            if (j.detail[0]) {
                c.Text(x0 + 22, y + ch - 30, Face::SansBold, 12.5f, "Details", p.accent_text);
                hit(x0 + 22, y + ch - 32, 70, 20, A_DETAILS);
                if (details) c.TextFit(x0 + 90, y + ch - 30, Face::Mono, 11.0f, j.detail, p.text3, W - 120);
            }
            y += ch + 20;
        }
        // the middle: trial panel / installed report / facts strip
        if (running && j.kind != StoreApi::J_REMOVE) {
            c.RoundRect(x0, y, W, 250, 14, p.surface, 255);
            int px = x0 + 26, pw = W - 26 - 250;
            c.TextTracked(px, y + 22, Face::SansBold, 11.0f, j.step == StoreApi::JS_LINUX_START || j.step == StoreApi::JS_LINUX_INSTALL ? "IN LINUX" : "SEALED TRIAL", j.fell_back ? p.lin : p.kur, 1.1f);
            char h[96];
            if (j.fell_back) { sc(h, a.name, sizeof(h)); sa(h, " will run in Linux", sizeof(h)); }
            else { sc(h, "Trying ", sizeof(h)); sa(h, a.name, sizeof(h)); sa(h, " on Kurono", sizeof(h)); }
            c.TextFit(px, y + 40, Face::DisplayBold, 22.0f, h, p.text, pw);
            const char* body = j.fell_back ? "It didn't work on Kurono yet, so it goes into Kurono's Linux instead. You'll use it the same way."
                                           : "For about 20 seconds it runs sealed off: it can't see your files. If it works, it installs right here on Kurono. If not, it goes into Linux.";
            wrap(c, px, y + 72, pw, body, Face::Sans, 13.0f, p.text2, 19, 3);
            step_track(c, px, y + 134, pw, j, p);
            // checks
            int cyy = y + 214, cx = px;
            auto chk = [&](const char* t, bool ok) {
                c.Circle(cx + 3, cyy + 8, 3, ok ? p.kur : p.text3, 255);
                cx += 12 + c.Text(cx + 12, cyy, Face::Sans, 12.5f, t, p.text2) + 18;
            };
            if (j.step == StoreApi::JS_TRY || j.step > StoreApi::JS_TRY) {
                char t1[48];
                if (j.window_ms) { sc(t1, "Window opened after ", sizeof(t1)); sau(t1, j.window_ms / 1000, sizeof(t1)); sa(t1, ".", sizeof(t1)); sau(t1, (j.window_ms % 1000) / 100, sizeof(t1)); sa(t1, " s", sizeof(t1)); chk(t1, true); }
                else chk("Waiting for its window", false);
                chk("No crash so far", true);
            } else chk(j.line, false);
            // the icon with the seconds counter.
            int lx = x0 + W - 236, ly = y + 20;
            c.RoundRect(lx, ly, 216, 210, 14, p.bg, 255);
            int cxx = lx + 108, cyc = ly + 78;
            c.Circle(cxx, cyc, 48, p.surface2, 255);
            int secs = j.step == StoreApi::JS_TRY ? j.trial_s : 0;
            // the ring: 60 dots up to the seconds done
            for (int d = 0; d < 60; d++) {
                if (d * 20 > secs * 60) break;
                static const int8_t cs[60][2] = {
                    {0,-46},{5,-46},{10,-45},{14,-44},{19,-42},{23,-40},{27,-37},{31,-34},{34,-31},{37,-27},{40,-23},{42,-19},{44,-14},{45,-10},{46,-5},
                    {46,0},{46,5},{45,10},{44,14},{42,19},{40,23},{37,27},{34,31},{31,34},{27,37},{23,40},{19,42},{14,44},{10,45},{5,46},
                    {0,46},{-5,46},{-10,45},{-14,44},{-19,42},{-23,40},{-27,37},{-31,34},{-34,31},{-37,27},{-40,23},{-42,19},{-44,14},{-45,10},{-46,5},
                    {-46,0},{-46,-5},{-45,-10},{-44,-14},{-42,-19},{-40,-23},{-37,-27},{-34,-31},{-31,-34},{-27,-37},{-23,-40},{-19,-42},{-14,-44},{-10,-45},{-5,-46} };
                c.Circle(cxx + cs[d][0], cyc + cs[d][1], 3, p.accent, 255);
            }
            c.Circle(cxx, cyc, 42, p.bg, 255);
            icon(c, R, app, cxx - 30, cyc - 30, 60, p, a.name);
            char s[16]; s[0] = 0; sau(s, (uint64_t)secs, sizeof(s)); sa(s, " s", sizeof(s));
            c.TextCenter(cxx, ly + 136, Face::Display, 38.0f, s, p.text);
            c.TextCenter(cxx, ly + 182, Face::Sans, 12.0f, "of 20", p.text2);
            y += 274;
        } else if (st.place == StoreApi::PL_KURONO || st.place == StoreApi::PL_LINUX) {
            int lw = (W - 16) * 55 / 100, rw = W - 16 - lw;
            c.RoundRect(x0, y, lw, 220, 14, p.surface, 255);
            c.Text(x0 + 22, y + 20, Face::DisplayBold, 17.0f, "What the trial found", p.text);
            int ry = y + 54;
            auto line = [&](const char* t, bool ok, const char* tm) {
                c.Circle(x0 + 31, ry + 9, 9, ok ? p.kur_bg : p.lin_bg, 255);
                c.Circle(x0 + 31, ry + 9, 3, ok ? p.kur : p.lin, 255);
                c.TextFit(x0 + 50, ry, Face::Sans, 13.0f, t, p.text, lw - 130);
                if (tm) c.Text(x0 + lw - 22 - kui::MeasureWidth(Face::Sans, 12.0f, tm), ry + 1, Face::Sans, 12.0f, tm, p.text3);
                ry += 30;
            };
            line("Downloaded and checked, signed by Alpine", true, nullptr);
            if (st.place == StoreApi::PL_KURONO) {
                char tm[24]; tm[0] = 0;
                if (st.window_ms) { sc(tm, "after ", sizeof(tm)); sau(tm, st.window_ms / 1000, sizeof(tm)); sa(tm, ".", sizeof(tm)); sau(tm, (st.window_ms % 1000) / 100, sizeof(tm)); sa(tm, " s", sizeof(tm)); }
                line(st.console ? "It ran and answered" : "Its window came up", true, tm[0] ? tm : nullptr);
                line("No crash while it was watched", true, nullptr);
                line("Installed on Kurono", true, nullptr);
            } else {
                line("Tried on Kurono", true, nullptr);
                line(st.reason[0] ? st.reason : "It didn't work on Kurono", false, nullptr);
                line("Installed in Linux instead", true, nullptr);
            }
            StoreApi::Job lj;
            if (StoreApi::JobFor(a.id, &lj) && lj.detail[0]) {
                c.Text(x0 + 22, y + 188, Face::SansBold, 13.0f, "Details", p.accent_text);
                hit(x0 + 22, y + 186, 60, 20, A_DETAILS);
                if (details) c.TextFit(x0 + 90, y + 189, Face::Mono, 11.0f, lj.detail, p.text3, lw - 110);
            }
            int rx = x0 + lw + 16;
            c.RoundRect(rx, y, rw, 220, 14, p.surface, 255);
            c.Text(rx + 22, y + 20, Face::DisplayBold, 17.0f, "Where it runs", p.text);
            // segmented control
            int sx = rx + 22, sy = y + 54;
            int s1 = kui::MeasureWidth(Face::SansBold, 12.5f, "On Kurono") + 28, s2 = kui::MeasureWidth(Face::SansBold, 12.5f, "In Linux") + 28;
            c.RoundRect(sx, sy, s1 + s2 + 6, 34, 10, p.surface2, 255);
            bool onk = st.place == StoreApi::PL_KURONO;
            c.RoundRect(onk ? sx + 3 : sx + 3 + s1, sy + 3, onk ? s1 : s2, 28, 8, p.bg, 255);
            c.Text(sx + 17, sy + 9, Face::SansBold, 12.5f, "On Kurono", onk ? p.kur : p.text2);
            c.Text(sx + 3 + s1 + 14, sy + 9, Face::SansBold, 12.5f, "In Linux", onk ? p.text2 : p.lin);
            if (!onk) hit(sx, sy, s1, 34, A_TRY_KURONO, app);
            else hit(sx + s1, sy, s2, 34, A_MOVE_LINUX, app);
            wrap(c, rx + 22, sy + 50, rw - 44,
                 onk ? "It worked in its trial, so Kurono runs it directly. Moving it to Linux installs it there and takes it off Kurono."
                     : "Kurono chose Linux because of its trial. Switching to Kurono runs the 20 second trial again; if it still doesn't start, it stays in Linux.",
                 Face::Sans, 13.0f, p.text2, 19, 4);
            if (!onk) { c.Text(rx + 22, y + 188, Face::SansBold, 13.0f, "Use Kurono anyway", p.accent_text); hit(rx + 22, y + 186, 140, 20, A_KURONO_ANYWAY, app); }
            int rmx = rx + rw - 22 - kui::MeasureWidth(Face::SansBold, 13.0f, "Remove");
            c.Text(rmx, y + 188, Face::SansBold, 13.0f, "Remove", p.danger);
            hit(rmx, y + 186, 70, 20, A_REMOVE, app);
            y += 244;
        } else {
            // facts strip
            const char* lab[5] = { "RUNS", "SIZE", "FROM", "LICENCE", "VERSION" };
            char val[5][40];
            sc(val[0], st.place == StoreApi::PL_KPKG || st.place == StoreApi::PL_BUILTIN ? "On Kurono" : st.place == StoreApi::PL_MYLINUX ? "Your Linux" : st.remembered == 2 ? "Needs Linux" : st.remembered == 1 ? "On Kurono" : "Not tried", 40);
            fmt_size(val[1], 40, a.installed_size[StoreCat::SRC_ALPINE] ? a.installed_size[StoreCat::SRC_ALPINE] : a.download_size[StoreCat::SRC_ALPINE]);
            sc(val[2], (a.avail & StoreCat::AV_KPKG) ? "Kurono" : (a.avail & StoreCat::AV_ALPINE) ? "Alpine" : "Debian", 40);
            sc(val[3], a.licence && a.licence[0] ? a.licence : "-", 40);
            sc(val[4], a.version && a.version[0] ? a.version : "-", 40);
            int fw = W / 5;
            for (int i = 0; i < 5; i++) {
                int fx = x0 + i * fw;
                if (i) c.FillRect(fx, y, 1, 46, p.line);
                c.TextTracked(fx + (i ? 16 : 0), y, Face::SansBold, 11.0f, lab[i], p.text2, 1.1f);
                c.TextFit(fx + (i ? 16 : 0), y + 18, Face::DisplayBold, 17.0f, val[i], i == 0 && st.remembered == 2 ? p.lin : p.text, fw - 24);
            }
            y += 70;
        }
        // screenshots
        // only the screenshots that arrived: a missing one leaves no empty box
        int nsh = a.nshots < 4 ? a.nshots : 4, shw = 360, shh = 225;
        const kui::img::Image* shots[4]; int got = 0;
        for (int i = 0; i < nsh; i++) {
            char sp[160];
            const kui::img::Image* im = StoreApi::ShotPath(app, i, sp, sizeof(sp)) ? image(sp, shw, shh) : nullptr;
            if (im) shots[got++] = im;
        }
        if (got > 0) {
            c.PushClip(x0, y, W + 28, shh + 4);
            for (int i = 0; i < got; i++)
                c.BlitScaledRounded({ x0 + i * (shw + 14), y, shw, shh }, shots[i]->px, shots[i]->w, shots[i]->h, shots[i]->w, 12, true);
            c.PopClip();
            y += shh + 28;
        }
        // about
        c.Text(x0, y, Face::DisplayBold, 22.0f, "About", p.text); y += 36;
        y += wrap(c, x0, y, W - 40, a.description && a.description[0] ? a.description : (a.summary ? a.summary : ""), Face::Sans, 13.5f, p.text2, 20, 14) + 20;
        if (a.release_notes && a.release_notes[0]) {
            c.Text(x0, y, Face::DisplayBold, 22.0f, "What's new", p.text); y += 36;
            y += wrap(c, x0, y, W - 40, a.release_notes, Face::Sans, 13.5f, p.text2, 20, 8) + 20;
        }
        return y;
    }

    int installed(kui::Canvas& c, int x0, int y, int W, const Pal& p) {
        int n = StoreApi::InstalledCount();
        c.Text(x0, y, Face::Display, 34.0f, "Installed", p.text);
        char sub[48]; sub[0] = 0; sau(sub, (uint64_t)n, sizeof(sub)); sa(sub, n == 1 ? " app on this computer" : " apps on this computer", sizeof(sub));
        c.Text(x0, y + 44, Face::Sans, 13.5f, sub, p.text2);
        // meters: the free space the system reports, never a fixed cap
        StoreApi::Space sp; StoreApi::GetSpace(&sp);
        int mw = 196, mx2 = x0 + W - mw, mx1 = mx2 - mw - 22;
        char f1[32]; fmt_size(f1, sizeof(f1), sp.kurono_free); sa(f1, " free", sizeof(f1));
        c.Text(mx1, y + 4, Face::Sans, 12.5f, "Kurono", p.text);
        c.Text(mx1 + mw - kui::MeasureWidth(Face::SansBold, 12.5f, f1), y + 4, Face::SansBold, 12.5f, f1, p.text);
        c.RoundRect(mx1, y + 26, mw, 6, 3, p.surface2, 255);
        uint64_t tot = sp.kurono_free + sp.apps_bytes;
        if (tot) c.RoundRect(mx1, y + 26, (int)(mw * sp.apps_bytes / tot) + 2, 6, 3, p.kur, 255);
        char a1[40]; sc(a1, "Apps use ", sizeof(a1)); fmt_size(a1 + 9, sizeof(a1) - 9, sp.apps_bytes);
        c.Text(mx1, y + 38, Face::Sans, 12.0f, a1, p.text2);
        c.Text(mx2, y + 4, Face::Sans, 12.5f, "Linux disk", p.text);
        char f2[32];
        if (sp.linux_free) { fmt_size(f2, sizeof(f2), sp.linux_free); sa(f2, " free", sizeof(f2)); } else sc(f2, sp.linux_distro ? "-" : "Not set up", sizeof(f2));
        c.Text(mx2 + mw - kui::MeasureWidth(Face::SansBold, 12.5f, f2), y + 4, Face::SansBold, 12.5f, f2, p.text);
        c.RoundRect(mx2, y + 26, mw, 6, 3, p.surface2, 255);
        c.Text(mx2, y + 38, Face::Sans, 12.0f, sp.linux_distro == 2 ? (sp.linux_running ? "Debian, running" : "Debian, stopped")
                                               : sp.linux_distro == 1 ? (sp.linux_running ? "Alpine, running" : "Alpine, stopped") : "No Linux yet", p.text2);
        y += 76;
        // filter
        static const char* const fl[4] = { "All", "On Kurono", "In Linux", "On your Linux" };
        int fx = x0;
        c.RoundRect(x0, y, 4 * 0 + 10, 0, 0, 0, 0);
        int segw[4], total = 6;
        for (int i = 0; i < 4; i++) { segw[i] = kui::MeasureWidth(Face::SansBold, 12.5f, fl[i]) + 28; total += segw[i] + 2; }
        c.RoundRect(x0, y, total, 34, 10, p.surface2, 255);
        fx = x0 + 3;
        for (int i = 0; i < 4; i++) {
            if (filter == i) c.RoundRect(fx, y + 3, segw[i], 28, 8, p.bg, 255);
            c.Text(fx + 14, y + 9, Face::SansBold, 12.5f, fl[i], filter == i ? p.text : p.text2);
            hit(fx, y + 3, segw[i], 28, A_FILTER, i);
            fx += segw[i] + 2;
        }
        y += 52;
        // groups
        struct G { int where_a, where_b; const char* title; const char* line; int f; Color dot; };
        const G gs[3] = {
            { StoreInstalled::W_KPKG, StoreInstalled::W_NATIVE, "On Kurono", "Runs directly on Kurono", 1, p.kur },
            { StoreInstalled::W_LINUX, -1, "In Linux", "They open as normal Kurono windows", 2, p.lin },
            { StoreInstalled::W_MYLINUX, -1, "On your Linux", "Kurono can open these, not change them", 3, p.mine },
        };
        const StoreCat::Reader* R = StoreApi::Catalog();
        for (int g = 0; g < 3; g++) {
            if (filter && filter != gs[g].f) continue;
            int cnt = 0;
            for (int i = 0; i < n; i++) { StoreInstalled::Entry e; if (StoreApi::InstalledGet(i, &e) && (e.where == gs[g].where_a || e.where == gs[g].where_b)) cnt++; }
            bool builtins = g == 0;
            if (!cnt && !builtins) continue;
            c.Circle(x0 + 5, y + 11, 5, gs[g].dot, 255);
            int tw = c.Text(x0 + 18, y, Face::DisplayBold, 17.0f, gs[g].title, p.text);
            c.Text(x0 + 30 + tw, y + 4, Face::Sans, 12.0f, gs[g].line, p.text2);
            y += 32;
            if (builtins) {
                int bn = 0;
                for (int i = 0; i < n; i++) { StoreInstalled::Entry e; if (StoreApi::InstalledGet(i, &e) && e.where == StoreInstalled::W_BUILTIN) bn++; }
                c.RoundRect(x0, y, W, 72, 14, p.surface, 255);
                c.Text(x0 + 16, y + 16, Face::SansBold, 14.0f, "Built into Kurono", p.text);
                char bt[48]; bt[0] = 0; sau(bt, (uint64_t)bn, sizeof(bt)); sa(bt, " apps, updated with Kurono", sizeof(bt));
                c.Text(x0 + 16, y + 38, Face::Sans, 12.0f, bt, p.text2);
                int bx = x0 + 230, shown = 0;
                for (int i = 0; i < n && bx + 62 < x0 + W; i++) {
                    StoreInstalled::Entry e;
                    if (!StoreApi::InstalledGet(i, &e) || e.where != StoreInstalled::W_BUILTIN) continue;
                    icon(c, R, -1, bx + 15, y + 8, 32, p, e.name);
                    int nw = kui::MeasureWidth(Face::Sans, 11.5f, e.name);
                    if (nw <= 64) c.Text(bx + 31 - nw / 2, y + 46, Face::Sans, 11.5f, e.name, p.text2);
                    else c.TextFit(bx, y + 46, Face::Sans, 11.5f, e.name, p.text2, 64);
                    hit(bx, y, 62, 72, A_OPEN_ID, 1000 + i);
                    bx += 66; shown++;
                }
                y += 82;
            }
            if (!cnt) { y += 6; continue; }
            int rows = 0;
            c.RoundRect(x0, y, W, cnt * 50, 14, p.surface, 255);
            for (int i = 0; i < n; i++) {
                StoreInstalled::Entry e;
                if (!StoreApi::InstalledGet(i, &e) || !(e.where == gs[g].where_a || e.where == gs[g].where_b)) continue;
                int ry = y + rows * 50;
                int idx = R ? R->FindId(e.id) : -1;
                icon(c, R, idx, x0 + 16, ry + 9, 32, p, e.name);
                c.TextFit(x0 + 60, ry + 7, Face::SansBold, 14.0f, e.name, p.text, W - 300);
                char l2[120]; l2[0] = 0;
                sa(l2, e.where == StoreInstalled::W_KPKG ? "Kurono package" : e.distro == StoreInstalled::D_DEBIAN ? "Debian" : "Alpine", sizeof(l2));
                if (e.size_bytes) { sa(l2, "  ", sizeof(l2)); char s[24]; fmt_size(s, sizeof(s), e.size_bytes); sa(l2, s, sizeof(l2)); }
                if (e.flags & StoreInstalled::F_STALE) sa(l2, "  (Linux is off: last known)", sizeof(l2));
                c.TextFit(x0 + 60, ry + 26, Face::Sans, 12.0f, l2, p.text2, W - 300);
                if (e.where == StoreInstalled::W_MYLINUX) badge(c, x0 + W - 260, ry + 14, "Read-only", p.mine, p.mine_bg, true);
                c.Text(x0 + W - 150 - kui::MeasureWidth(Face::Sans, 12.5f, e.version), ry + 16, Face::Sans, 12.5f, e.version, p.text3);
                button(c, x0 + W - 90, ry + 12, "Open", 2, A_OPEN_ID, 1000 + i, p, 26);
                if (idx >= 0) hit(x0, ry, W - 160, 50, A_APP, idx);
                if (rows) c.FillRect(x0 + 60, ry, W - 60, 1, p.line);
                rows++;
            }
            y += cnt * 50 + 22;
        }
        return y;
    }

    int updates(kui::Canvas& c, int x0, int y, int W, const Pal& p) {
        int n = StoreApi::InstalledCount();
        int cnt = StoreApi::UpdatesCount();
        char t[48]; t[0] = 0;
        if (cnt) { sau(t, (uint64_t)cnt, sizeof(t)); sa(t, cnt == 1 ? " update" : " updates", sizeof(t)); } else sc(t, "Up to date", sizeof(t));
        c.Text(x0, y, Face::Display, 34.0f, t, p.text);
        c.Text(x0, y + 44, Face::Sans, 13.5f, cnt ? "Apps on Kurono are tried on Kurono again before an update replaces them." : "Every app is on its newest version. Kurono's own apps update with Kurono (Settings, System).", p.text2);
        y += 86;
        button(c, x0, y - 10, "Check now", 2, A_CHECK, 0, p, 28);
        y += 40;
        if (!cnt) return y;
        int rows = 0;
        c.RoundRect(x0, y, W, cnt * 56, 14, p.surface, 255);
        const StoreCat::Reader* R = StoreApi::Catalog();
        for (int i = 0; i < n; i++) {
            StoreInstalled::Entry e;
            if (!StoreApi::InstalledGet(i, &e) || !(e.flags & StoreInstalled::F_UPDATE)) continue;
            int ry = y + rows * 56;
            int idx = R ? R->FindId(e.id) : -1;
            icon(c, R, idx, x0 + 16, ry + 10, 36, p, e.name);
            c.TextFit(x0 + 64, ry + 9, Face::SansBold, 14.0f, e.name, p.text, W - 260);
            char v[80]; sc(v, e.version, sizeof(v)); sa(v, "  ->  ", sizeof(v)); sa(v, e.update_to, sizeof(v));
            sa(v, e.where == StoreInstalled::W_LINUX ? "   Updates inside Linux" : "   Tried again on Kurono first", sizeof(v));
            c.TextFit(x0 + 64, ry + 29, Face::Sans, 12.0f, v, p.text2, W - 260);
            if (idx >= 0) button(c, x0 + W - 110, ry + 14, "Update", 0, A_INSTALL, idx, p, 28);
            if (rows) c.FillRect(x0 + 64, ry, W - 64, 1, p.line);
            rows++;
        }
        return y + cnt * 56 + 20;
    }

    // frame
    void OnCreate(kui::Window& w) override {
        (void)w;
        kui::img::CacheOpen("/system/store/imgcache", 32u << 20);
        StoreApi::Init();
        kui::StartTimer(&w, 250, true);
    }

    void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t now) override {
        (void)now;
        Pal p = pal();
        int W = c.Width(), H = c.Height();
        nhits = 0;
        c.Clear(p.bg);
        int x0 = 224 + 28, cw = W - 224 - 56;
        c.PushClip(224, 0, W - 224, H);
        int y0 = 22 - scroll[page];
        int end = y0;
        switch (page) {
            case P_DISCOVER:  end = discover(c, x0, y0, cw, p); break;
            case P_CATEGORY:  end = category(c, x0, y0, cw, p); break;
            case P_SEARCH:    end = search(c, x0, y0, cw, p); break;
            case P_APP:       end = app_page(c, x0, y0, cw, p); break;
            case P_INSTALLED: end = installed(c, x0, y0, cw, p); break;
            case P_UPDATES:   end = updates(c, x0, y0, cw, p); break;
        }
        content_h = end + scroll[page];
        // bottom fade
        c.GradientV(224, H - 30, W - 224, 30, p.bg & 0x00FFFFFF, p.bg, 0);
        c.PopClip();
        // sidebar on top (its hits win over content that scrolled under nothing)
        sidebar(c, H, p);
        if (toast[0] && kui::NowMs() - toast_ms < 4000) {
            int tw = kui::MeasureWidth(Face::SansBold, 13.0f, toast) + 40;
            c.RoundRect(224 + (W - 224 - tw) / 2, H - 60, tw, 38, 19, p.surface2, 255);
            c.Text(224 + (W - 224 - tw) / 2 + 20, H - 50, Face::SansBold, 13.0f, toast, p.text);
        }
        (void)w;
    }

    void say(const char* t) { sc(toast, t, sizeof(toast)); toast_ms = kui::NowMs(); }

    void go(Page pg) { if (pg != P_APP) back_page = pg; page = pg; scroll[pg] = 0; details = false; }

    void act(int a, int arg) {
        const StoreCat::Reader* R = StoreApi::Catalog();
        StoreCat::App ap; bool have = R && arg >= 0 && arg < 1000 && R->Get(arg, &ap);
        switch (a) {
            case A_NAV: go((Page)arg); break;
            case A_CAT: cat = arg; go(P_CATEGORY); break;
            case A_APP: if (arg >= 0) { if (page != P_APP) back_page = page; app = arg; page = P_APP; scroll[P_APP] = 0; details = false; } break;
            case A_BACK: page = back_page; break;
            case A_INSTALL: if (have) { int r = StoreApi::Request(StoreApi::J_INSTALL, ap.id); if (r == 0) { if (page != P_APP) back_page = page; app = arg; page = P_APP; scroll[P_APP] = 0; } } break;
            case A_INSTALL_LINUX: if (have) StoreApi::Request(StoreApi::J_INSTALL_LINUX, ap.id); break;
            case A_OPEN: if (have) { char why[96]; if (!StoreApi::Open(ap.id, why, sizeof(why))) say(why); } break;
            case A_OPEN_ID:
                if (arg >= 1000) { StoreInstalled::Entry e; char why[96]; if (StoreApi::InstalledGet(arg - 1000, &e) && !StoreApi::Open(e.id, why, sizeof(why))) say(why); }
                else if (arg >= 0) act(A_APP, arg);
                break;
            case A_CANCEL: StoreApi::Cancel(); say("Cancelling. Nothing is kept."); break;
            case A_TRY_KURONO: if (have) StoreApi::Request(StoreApi::J_TRY_KURONO, ap.id); break;
            case A_MOVE_LINUX: if (have) StoreApi::Request(StoreApi::J_MOVE_LINUX, ap.id); break;
            case A_KURONO_ANYWAY: if (have) StoreApi::Request(StoreApi::J_INSTALL_KURONO, ap.id); break;
            case A_REMOVE: if (have) StoreApi::Request(StoreApi::J_REMOVE, ap.id); break;
            case A_FILTER: filter = arg; break;
            case A_REFRESH: StoreApi::RefreshCatalog(true); break;
            case A_SEARCHBOX: search_focus = true; break;
            case A_DETAILS: details = !details; break;
            case A_CHECK: StoreApi::CheckForUpdates(); say("Looking for updates."); break;
        }
    }

    bool OnEvent(kui::Window& w, const kui::Event& e) override {
        (void)w;
        switch (e.type) {
            case kui::EventType::PointerMove: mx = e.x; my = e.y; return true;
            case kui::EventType::PointerLeave: mx = my = -1; return true;
            case kui::EventType::Click: {
                for (int i = nhits - 1; i >= 0; i--) {
                    const kui::Rect& r = hits[i].r;
                    if (e.x >= r.x && e.y >= r.y && e.x < r.x + r.w && e.y < r.y + r.h) {
                        if (hits[i].act != A_SEARCHBOX) search_focus = false;
                        act(hits[i].act, hits[i].arg);
                        return true;
                    }
                }
                search_focus = false;
                return true;
            }
            case kui::EventType::Scroll: {
                if (e.x < 224) return false;
                // dy is positive for wheel up: the store ran backwards. the part of a pixel is kept for the pad.
                static float part = 0;
                part -= e.dy * 60.0f;
                int px = (int)part; part -= (float)px;
                int s = scroll[page] + px;
                int maxs = content_h - w.ContentSize().h + 40;
                if (s > maxs) s = maxs;
                if (s < 0) s = 0;
                scroll[page] = s;
                return true;
            }
            case kui::EventType::KeyDown: {
                bool ctrl = (e.mods & kui::M_CTRL) != 0;
                if (ctrl && (e.key == 'k' || e.key == 'f')) { search_focus = true; return true; }
                if (ctrl && e.key >= '1' && e.key <= '3') { go(e.key == '1' ? P_DISCOVER : e.key == '2' ? P_INSTALLED : P_UPDATES); return true; }
                if (e.key == K_ESC_KEY) {
                    if (query[0]) { query[0] = 0; if (page == P_SEARCH) page = back_page; }
                    else if (page == P_APP) page = back_page;
                    search_focus = false;
                    return true;
                }
                if ((e.mods & kui::M_ALT) && e.key == kui::K_LEFT && page == P_APP) { page = back_page; return true; }
                if (e.key == kui::K_PGDN || e.key == kui::K_DOWN) { scroll[page] += e.key == kui::K_PGDN ? 400 : 60; int maxs = content_h - w.ContentSize().h + 40; if (scroll[page] > maxs) scroll[page] = maxs > 0 ? maxs : 0; return true; }
                if (e.key == kui::K_PGUP || e.key == kui::K_UP) { scroll[page] -= e.key == kui::K_PGUP ? 400 : 60; if (scroll[page] < 0) scroll[page] = 0; return true; }
                if (e.key == kui::K_BS) {
                    int n = sl(query);
                    if (n) { query[n - 1] = 0; if (!query[0] && page == P_SEARCH) page = back_page; }
                    else if (page == P_APP) page = back_page;
                    return true;
                }
                if (e.key == kui::K_ENTER && page == P_APP && app >= 0) {
                    const StoreCat::Reader* R = StoreApi::Catalog(); StoreCat::App ap;
                    if (R && R->Get(app, &ap)) { char l[32]; int s; act(app_action(ap.id, l, sizeof(l), &s), app); }
                    return true;
                }
                if (e.key == kui::K_ENTER && page == P_SEARCH) {
                    const StoreCat::Reader* R = StoreApi::Catalog(); int list[1];
                    if (R && R->Search(query, list, 1) > 0) act(A_APP, list[0]);
                    return true;
                }
                // typing anywhere starts a search
                if (e.text[0] && (unsigned char)e.text[0] >= 32 && !ctrl) {
                    int n = sl(query);
                    if (n < (int)sizeof(query) - 1) { query[n] = e.text[0]; query[n + 1] = 0; }
                    search_focus = true;
                    if (page != P_SEARCH) { if (page != P_APP) back_page = page; page = P_SEARCH; scroll[P_SEARCH] = 0; }
                    return true;
                }
                return false;
            }
            case kui::EventType::Timer: {
                StoreApi::Job j;
                uint32_t s = StoreApi::CurrentJob(&j) ? j.seq : 0;
                s += StoreApi::CatalogGen() * 7919u;
                static uint32_t ticks = 0;
                if (s != last_seq || j.active || (++ticks % 4) == 0) { last_seq = s; return true; }   // images arrive too
                return false;
            }
            default: return false;
        }
    }

    static const int K_ESC_KEY = kui::K_ESC;
};

kui::AppHandler* MakeStore() { return new Store; }

const kui::WindowSpec kSpec = { "Store", "store", 1100, 682, 860, 520, -1, -1, true, true, 0, -1 };

}  // namespace

KUI_APP(store, kSpec, MakeStore)
