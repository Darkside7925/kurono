// debug_mode.cpp: Debug Mode. a list of the tests somebody asked for, one press runs one: the window becomes a small
// card in the corner that says what to do, then it is judged and saved to DEBUG/R0001.TXT. the engine and the file
// format: system/debug_tests.h and tools/debugmode/README.md.
#include "../kui/kui.h"
#include "../system/debug_tests.h"
#include "../system/kos.h"

namespace {

using kui::Color;
using kui::Face;
namespace DT = DebugTests;

int  sl(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sc(char* d, const char* s, int cap) { int i = 0; if (s) for (; s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }
void sa(char* d, const char* s, int cap) { int n = sl(d); sc(d + n, s, cap - n); }
void sn(char* d, int v, int cap) { char t[12]; int k = 0; if (v < 0) v = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); char r[12]; int j = 0; while (k) r[j++] = t[--k]; r[j] = 0; sa(d, r, cap); }
bool same(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
void dur(char* d, int s, int cap) {
    if (s < 90) { sn(d, s, cap); sa(d, " s", cap); return; }
    sn(d, (s + 30) / 60, cap); sa(d, " min", cap);
}
int  absi(int v) { return v < 0 ? -v : v; }

struct Pal { Color bg, card, card2, line, text, text2, accent, ink, ok, bad, warn; bool dark; };
Pal pal() {
    const kui::Theme& t = kui::CurrentTheme();
    Pal p;
    p.dark = t.pal.dark;
    if (kui::Themed(t)) {
        p.bg = t.app.win; p.card = t.app.card; p.card2 = t.app.hover; p.line = t.app.line; p.text = t.app.text; p.text2 = t.app.text2;
        p.accent = t.app.accent; p.ink = t.app.accent_ink; p.ok = t.app.ok; p.bad = t.app.danger; p.warn = kui::Mix(t.app.danger, t.app.ok, 110);
        return p;
    }
    p.accent = t.pal.accent ? t.pal.accent : 0xFF0A84FF; p.ink = 0xFFFFFFFF;
    if (p.dark) { p.bg = 0xFF17181D; p.card = 0xFF22232A; p.card2 = 0xFF2D2E37; p.line = 0xFF2F3039; p.text = 0xFFF2F3F8; p.text2 = 0xFFA4A6B2; p.ok = 0xFF3DDC84; p.bad = 0xFFFF6B61; p.warn = 0xFFFFB340; }
    else        { p.bg = 0xFFF4F5F8; p.card = 0xFFFFFFFF; p.card2 = 0xFFE9EAF0; p.line = 0xFFDFE0E7; p.text = 0xFF1B1C20; p.text2 = 0xFF5F6170; p.ok = 0xFF1B9E57; p.bad = 0xFFD93025; p.warn = 0xFFB86E00; }
    return p;
}

enum Page { P_LIST, P_TEST, P_RUN, P_RESULT };
enum Act { A_NONE, A_TEST, A_RUN, A_RUNALL, A_BACK, A_RELOAD, A_DONE, A_SKIP, A_STOP, A_OPT, A_RATE, A_SEND, A_AGAIN, A_NEXT, A_GROUP };
struct Hit { kui::Rect r; int act, arg; float h; };   // h: how far the hover has come, 0..1

const int FULL_W = 980, FULL_H = 660, CARD_W = 440, CARD_H = 250;

struct DebugMode : kui::AppHandler {
    Page page = P_LIST;
    int sel = -1, group = 0;
    char groups[8][24]; int ngroups = 0;
    Hit hits[80]; int nh = 0;
    struct Hov { int act, arg; float v; } hov[24] = {};
    int mx = -1, my = -1;
    float scroll = 0, scroll_to = 0; int content_h = 0;
    uint32_t enter = 0, last = 0;
    bool motion = false;
    // the run
    int step = -1; uint32_t step_t0 = 0; bool all = false, finishing = false, ran = false;
    int queue_at = 0, ok_n = 0, bad_n = 0, done_n = 0;
    char typed[160] = { 0 };
    float prog = 0;
    int shown_s = -1;

    // motion
    void go(kui::Window& w, Page p) { page = p; enter = kui::NowMs(); scroll = scroll_to = 0; mx = my = -1; w.Invalidate(); w.RequestAnimationFrame(); }
    float in(int i) {                                   // the i-th thing of a page comes in a little later
        if (kui::CurrentTheme().reduced_motion) return 1.0f;
        float e = kui::Ease(enter, (i > 12 ? 12 : i) * 35, 320);
        if (e < 1.0f) motion = true;
        return e;
    }
    Color fade(Color c, Color bg, float e) { return kui::Mix(bg, c, (int)(e * 255.0f)); }
    float hover(int act, int arg, bool on, float dt) {
        int f = -1;
        for (int i = 0; i < 24; i++) { if (hov[i].act == act && hov[i].arg == arg) { f = i; break; } if (f < 0 && hov[i].v <= 0.0f) f = i; }
        if (f < 0) return on ? 1.0f : 0.0f;
        if (hov[f].act != act || hov[f].arg != arg) { hov[f].act = act; hov[f].arg = arg; hov[f].v = 0; }
        float to = on ? 1.0f : 0.0f, v = hov[f].v, k = dt * 14.0f;
        if (kui::CurrentTheme().reduced_motion || k > 1.0f) k = 1.0f;
        v += (to - v) * k;
        if (v < 0.01f && !on) v = 0; else if (v > 0.99f && on) v = 1; else motion = true;
        return hov[f].v = v;
    }
    float dt = 0.016f;
    void hit(int x, int y, int w, int h, int act, int arg = 0) { if (nh < 80) hits[nh++] = { { x, y, w, h }, act, arg, 0 }; }
    bool over(int x, int y, int w, int h) const { return mx >= x && my >= y && mx < x + w && my < y + h; }

    // pieces
    int pill(kui::Canvas& c, int x, int y, const char* s, int style, int act, int arg, const Pal& p, Color bg, float e = 1.0f, int h = 34, int minw = 0) {
        float fs = h >= 40 ? 15.0f : 13.5f;
        int tw = kui::MeasureWidth(Face::SansBold, fs, s), w = tw + (h >= 40 ? 48 : 32);
        if (w < minw) w = minw;
        float hv = hover(act, arg, over(x, y, w, h), dt);
        Color b = style == 1 ? p.accent : style == 3 ? kui::Mix(p.card, p.bad, 46) : p.card2;
        b = kui::Mix(b, p.dark ? 0xFFFFFFFF : 0xFF000000, (int)(hv * 26));
        Color f = style == 1 ? p.ink : style == 3 ? p.bad : p.text;
        if (style == 1 && hv > 0 && e >= 1.0f) c.SoftShadow((float)x, (float)y + 2, (float)w, (float)h, h / 2.0f, 14.0f, 4.0f, (int)(hv * 70));
        c.RoundRect(x, y, w, h, h / 2, fade(b, bg, e), 255);
        c.Text(x + (w - tw) / 2, y + (h - (int)fs) / 2 - 1, Face::SansBold, fs, s, fade(f, fade(b, bg, e), e));
        hit(x, y, w, h, act, arg);
        return w;
    }
    int pillw(const char* s, int h = 34) { return kui::MeasureWidth(Face::SansBold, h >= 40 ? 15.0f : 13.5f, s) + (h >= 40 ? 48 : 32); }
    int wrap(kui::Canvas* c, int x, int y, int w, const char* s, Face f, float px, Color col, int lh, int maxl) {
        int lines = 0; char b[260];
        while (*s && lines < maxl) {
            while (*s == ' ') s++;
            if (!*s) break;
            int n = sl(s), fit = kui::FitChars(f, px, s, w);
            if (fit < n) { int k = fit; while (k > 0 && s[k] != ' ') k--; if (k > 0) fit = k; }
            if (fit < 1) fit = 1;
            if (c) { if (lines == maxl - 1 && fit < n) c->TextFit(x, y + lines * lh, f, px, s, col, w);
                     else { sc(b, s, fit + 1 < 260 ? fit + 1 : 260); c->Text(x, y + lines * lh, f, px, b, col); } }
            s += fit; lines++;
        }
        return lines * lh;
    }
    Color group_color(const char* g, const Pal& p) {
        static const Color k[6] = { 0xFF5B8CFF, 0xFFB46CFF, 0xFFFF7A59, 0xFF1FC7A6, 0xFFFFB02E, 0xFFFF5C93 };
        unsigned h = 0; for (int i = 0; g[i]; i++) h = h * 31 + (unsigned char)g[i];
        return kui::Themed(kui::CurrentTheme()) ? kui::Mix(p.accent, k[h % 6], 90) : k[h % 6];
    }
    void mark(kui::Canvas& c, int x, int y, int s, DT::Verdict v, Color col, const Pal& p, Color bg, float e) {   // the round tile in front of a test
        Color b = v == DT::V_PASS ? p.ok : v == DT::V_FAIL ? p.bad : v == DT::V_DONE ? p.accent : col;
        c.RoundRect(x, y, s, s, s / 3, fade(kui::Mix(b, 0xFFFFFFFF, 40), bg, e), fade(b, bg, e), 255);
        Color w = fade(0xFFFFFFFF, b, e); int m = x + s / 2, n = y + s / 2, q = s / 6;
        if (v == DT::V_PASS || v == DT::V_DONE) { c.DrawLine(m - q - 2, n, m - 2, n + q, w, 3); c.DrawLine(m - 2, n + q, m + q + 2, n - q, w, 3); }
        else if (v == DT::V_FAIL) { c.DrawLine(m - q, n - q, m + q, n + q, w, 3); c.DrawLine(m - q, n + q, m + q, n - q, w, 3); }
        else for (int i = 0; i <= q * 2; i++) c.FillRect(m - q + 2 + i / 2 * 1, n - q + i / 2, 1 + (q * 2 - i), 1, 0), c.DrawLine(m - q + 2 + i, n - q + i / 2 + (i & 1), m - q + 2 + i, n + q - i / 2, w, 1);
    }
    int chip(kui::Canvas& c, int x, int y, const char* s, Color f, Color b, Color bg, float e) {
        int w = kui::MeasureWidth(Face::SansBold, 11.5f, s) + 18;
        c.RoundRect(x, y, w, 21, 10, fade(b, bg, e), 255);
        c.Text(x + 9, y + 3, Face::SansBold, 11.5f, s, fade(f, fade(b, bg, e), e));
        return w + 6;
    }

    void find_groups() {
        ngroups = 1; sc(groups[0], "All", 24);
        for (int i = 0; i < DT::Count(); i++) {
            const DT::Test* t = DT::Get(i); bool h = false;
            for (int g = 1; g < ngroups; g++) if (same(groups[g], t->group)) h = true;
            if (!h && ngroups < 8) sc(groups[ngroups++], t->group, 24);
        }
        if (group >= ngroups) group = 0;
    }
    bool visible(const DT::Test* t) const { return group == 0 || same(t->group, groups[group]); }
    int next_waiting(int from) { for (int i = from; i < DT::Count(); i++) { const DT::Test* t = DT::Get(i); if (visible(t) && !t->problem[0] && t->last == DT::V_NONE) return i; } return -1; }

    // pages
    void list(kui::Canvas& c, int W, int H, const Pal& p) {
        find_groups();
        int n = DT::Count(), waiting = 0, secs = 0, doneq = 0, usable = 0;
        for (int i = 0; i < n; i++) { const DT::Test* t = DT::Get(i); if (t->problem[0]) continue; usable++; if (t->last == DT::V_NONE) { waiting++; secs += t->secs; } else doneq++; }
        int x = 36, w = W - 72, y = 190 - (int)scroll, top = 176;
        c.PushClip(0, top, W, H - top);
        int k = 0;
        for (int i = 0; i < n; i++) {
            const DT::Test* t = DT::Get(i);
            if (!visible(t)) continue;
            const int ch = 84; float e = in(k + 2); int yy = y + (int)((1.0f - e) * 18.0f); k++;
            if (yy < H && yy + ch > top) {
                bool on = my >= top && over(x, yy, w, ch); float hv = hover(A_TEST, i, on, dt);
                Color cb = kui::Mix(p.card, p.dark ? 0xFFFFFFFF : p.accent, (int)(hv * 12));
                if (hv > 0) c.SoftShadow((float)x, (float)yy, (float)w, (float)ch, 16.0f, 18.0f, 5.0f, (int)(hv * 46));
                Color cc = fade(cb, p.bg, e);
                c.RoundRect(x, yy, w, ch, 16, cc, 255);
                c.RoundOutline(x, yy, w, ch, 16, fade(p.line, p.bg, e), 255);
                mark(c, x + 18, yy + 20, 44, t->last, group_color(t->group, p), p, cc, e);
                const char* bl = t->last == DT::V_NONE ? "Run" : "Again"; bool okf = !t->problem[0];
                int bw = okf ? pillw(bl) : 0;
                c.TextFit(x + 78, yy + 12, Face::SansBold, 15.5f, t->title, fade(p.text, cc, e), w - 110 - bw);
                c.TextFit(x + 78, yy + 33, Face::Sans, 12.5f, okf ? t->why : t->problem, fade(okf ? p.text2 : p.bad, cc, e), w - 110 - bw);
                int cx = x + 78; char m[48];
                sc(m, "for ", 48); sa(m, t->by, 48); cx += chip(c, cx, yy + 55, m, p.text2, p.card2, cc, e);
                m[0] = 0; dur(m, t->secs, 48); cx += chip(c, cx, yy + 55, m, p.text2, p.card2, cc, e);
                Color gc = group_color(t->group, p); cx += chip(c, cx, yy + 55, t->group, gc, kui::Mix(p.card, gc, 40), cc, e);
                if (t->last) { static const char* vn[] = { "", "Passed", "Failed", "Saved", "Stopped" }; Color vc = t->last == DT::V_PASS ? p.ok : t->last == DT::V_FAIL ? p.bad : p.text2; chip(c, cx, yy + 55, vn[t->last], vc, kui::Mix(p.card, vc, 40), cc, e); }
                if (yy + ch / 2 > top) { if (okf) pill(c, x + w - bw - 18, yy + 25, bl, t->last == DT::V_NONE ? 1 : 2, A_RUN, i, p, cc, e); hit(x, yy < top ? top : yy, w - bw - 24, ch - (yy < top ? top - yy : 0), A_TEST, i); }
            }
            y += ch + 12;
        }
        content_h = y + (int)scroll - 190 + 24;
        if (!k) {
            float e = in(2);
            const char* a = DT::Loading() ? "Looking for tests" : "No tests are waiting";
            const char* b = DT::Loading() ? "Reading the DEBUG folder" : "A test is a small text file in the DEBUG folder of the Kurono drive. Add one and press Look again.";
            c.TextCenter(W / 2, 300, Face::SansBold, 19.0f, a, fade(p.text, p.bg, e));
            c.TextCenter(W / 2, 330, Face::Sans, 13.5f, b, fade(p.text2, p.bg, e));
        }
        c.PopClip();
        // head
        float e = in(0); int dy = (int)((1.0f - e) * 10.0f);
        c.FillRect(0, 0, W, top, p.bg);
        c.Text(36, 26 + dy, Face::DisplayBold, 34.0f, "Debug Mode", fade(p.text, p.bg, e));
        char s[120]; s[0] = 0;
        if (!usable) sc(s, "Tests for the people and AIs who build Kurono", 120);
        else if (!waiting) sc(s, "Everything is done. Thank you! The results are saved.", 120);
        else { sn(s, waiting, 120); sa(s, waiting == 1 ? " test is waiting for you, about " : " tests are waiting for you, about ", 120); dur(s, secs, 120); }
        c.Text(38, 72 + dy, Face::Sans, 14.5f, s, fade(p.text2, p.bg, e));
        int rx = W - 36;
        if (waiting) { int bw = pillw("Run all", 42); rx -= bw; pill(c, rx, 34 + dy, "Run all", 1, A_RUNALL, 0, p, p.bg, e, 42); rx -= 10; }
        { int bw = pillw("Look again", 42); rx -= bw; pill(c, rx, 34 + dy, "Look again", 2, A_RELOAD, 0, p, p.bg, e, 42); }
        // how far the whole list is
        float want = usable ? (float)doneq / (float)usable : 0.0f; prog += (want - prog) * (dt * 8.0f > 1 ? 1 : dt * 8.0f);
        if (prog - want > 0.002f || want - prog > 0.002f) motion = true; else prog = want;
        c.RoundRect(36, 104, W - 72, 6, 3, fade(p.card2, p.bg, e), 255);
        if (prog > 0.01f) c.RoundRect(36, 104, (int)((float)(W - 72) * prog), 6, 3, p.ok, 255);
        int gx = 36;
        for (int g = 0; g < ngroups && n; g++) gx += pill(c, gx, 126, groups[g], g == group ? 1 : 2, A_GROUP, g, p, p.bg, in(1)) + 8;
        c.FillRect(0, top - 1, W, 1, scroll > 1 ? p.line : p.bg);
    }

    void test_page(kui::Canvas& c, int W, int H, const Pal& p) {
        const DT::Test* t = DT::Get(sel);
        if (!t) return;
        int top = 20 - (int)scroll; float e = in(0);
        pill(c, 36, top + 8, "Back", 2, A_BACK, 0, p, p.bg, e);
        mark(c, 36, top + 62, 56, t->last, group_color(t->group, p), p, p.bg, e);
        c.TextFit(108, top + 60, Face::DisplayBold, 27.0f, t->title, fade(p.text, p.bg, e), W - 300);
        char m[96]; sc(m, "For ", 96); sa(m, t->by, 96); sa(m, "  -  about ", 96); dur(m, t->secs, 96); sa(m, "  -  ", 96); sa(m, t->file, 96);
        c.Text(109, top + 97, Face::Sans, 13.0f, m, fade(p.text2, p.bg, e));
        if (!t->problem[0]) { int bw = pillw("Start", 42); pill(c, W - 36 - bw, top + 68, "Start", 1, A_RUN, sel, p, p.bg, e, 42); }
        int y = top + 136;
        const char* wy = t->problem[0] ? t->problem : t->why;
        y += wrap(&c, 36, y, W - 72, wy, Face::Sans, 14.5f, fade(t->problem[0] ? p.bad : p.text, p.bg, in(1)), 21, 5) + 18;
        c.Text(36, y, Face::SansBold, 14.0f, "What happens", fade(p.text2, p.bg, in(1))); y += 28;
        static const char* kn[] = { "You do", "You read", "Wait", "Opens", "Runs", "Plays", "Asks", "Asks", "Asks" };
        int y0 = y;
        for (int i = 0; i < t->nsteps; i++) {
            float q = in(i + 2); const DT::Step& s = t->steps[i]; int yy = y + (int)((1 - q) * 12);
            int h = wrap(nullptr, 0, 0, W - 260, s.text, s.kind == DT::K_RUN ? Face::Mono : Face::Sans, 14.0f, 0, 20, 4);
            if (i + 1 < t->nsteps) c.FillRect(49, y + 24, 2, h + 14, fade(p.line, p.bg, q));
            c.Circle(50, yy + 11, 13, fade(p.card2, p.bg, q), 255);
            char num[6]; num[0] = 0; sn(num, i + 1, 6); c.TextCenter(50, yy + 3, Face::SansBold, 12.0f, num, fade(p.text, p.bg, q));
            c.Text(76, yy + 2, Face::SansBold, 13.0f, kn[s.kind], fade(p.text2, p.bg, q));
            wrap(&c, 150, yy + 1, W - 260, s.text, s.kind == DT::K_RUN ? Face::Mono : Face::Sans, 14.0f, fade(p.text, p.bg, q), 20, 4);
            if (s.secs) { char d[16]; d[0] = 0; dur(d, s.secs, 16); chip(c, W - 96, yy, d, p.text2, p.card2, p.bg, q); }
            y += h + 18;
        }
        (void)y0;
        if (t->last && t->last_file[0]) { char r[64]; sc(r, "Last result: DEBUG/", 64); sa(r, t->last_file, 64); c.Text(36, y + 8, Face::Sans, 13.0f, r, p.text2); y += 30; }
        content_h = y + (int)scroll - 176 + 30;
    }

    void run_card(kui::Canvas& c, int W, int H, uint32_t now, const Pal& p) {
        const DT::Test* t = DT::Get(sel);
        if (!t) return;
        float e = in(0);
        c.TextFit(20, 14, Face::SansBold, 13.0f, t->title, p.text2, W - 130);
        // one short bar for each step
        int gap = 4, bw = (W - 40 - gap * (t->nsteps - 1)) / t->nsteps; if (bw < 3) bw = 3;
        for (int i = 0; i < t->nsteps; i++) {
            c.RoundRect(20 + i * (bw + gap), 38, bw, 4, 2, i < step ? p.ok : p.card2, 255);
            if (i == step) {
                const DT::Step& s = t->steps[i]; int el = (int)(now - step_t0); int lead = s.kind == DT::K_DO && s.secs ? 3000 : 0;
                int fill = s.secs && el > lead ? (int)((int64_t)bw * (el - lead) / (s.secs * 1000)) : 0;
                if (fill > bw) fill = bw;
                if (!s.secs) fill = bw;
                if (fill > 1) c.RoundRect(20 + i * (bw + gap), 38, fill, 4, 2, p.accent, 255);
            }
        }
        if (finishing || step < 0 || step >= t->nsteps) {
            c.Text(20, 70, Face::DisplayBold, 24.0f, "Saving the result", fade(p.text, p.bg, e));
            c.Text(20, 106, Face::Sans, 14.0f, "Collecting the log of this test", fade(p.text2, p.bg, e));
            return;
        }
        const DT::Step& s = t->steps[step];
        int by = H - 54, y = 58;
        Color tx = fade(p.text, p.bg, e);
        if (s.kind == DT::K_DO && s.secs) {
            int el = (int)(now - step_t0); char b[24]; b[0] = 0;
            bool ready = el < 3000; int left = ready ? 3 - el / 1000 : s.secs - (el - 3000) / 1000; if (left < 0) left = 0;
            sn(b, left, 24); int bwid = kui::MeasureWidth(Face::DisplayBold, 44.0f, b);
            c.Text(W - 20 - bwid, 52, Face::DisplayBold, 44.0f, b, ready ? p.warn : p.accent);
            c.Text(20, y, Face::SansBold, 13.0f, ready ? "Get ready" : "Go!", ready ? p.warn : p.ok); y += 22;
            wrap(&c, 20, y, W - 110, s.text, Face::SansBold, 17.0f, tx, 23, 4);
        } else if (s.kind == DT::K_RUN) {
            c.Text(20, y, Face::SansBold, 13.0f, "Running", p.accent); y += 24;
            wrap(&c, 20, y, W - 40, s.text, Face::Mono, 14.0f, tx, 20, 4);
        } else {
            const char* kt = s.kind == DT::K_DO ? "Your turn" : s.kind == DT::K_OPEN ? "Opening" : s.kind == DT::K_SCENE ? "Hands off, this one plays by itself" : s.kind == DT::K_WAIT ? "Wait" : s.kind == DT::K_SAY ? "Good to know" : "Question";
            c.Text(20, y, Face::SansBold, 13.0f, kt, p.accent); y += 22;
            wrap(&c, 20, y, W - 40, s.text, Face::SansBold, 17.0f, tx, 23, s.kind >= DT::K_ASK ? 3 : 4);
        }
        int x = 20;
        if (s.kind == DT::K_ASK) {
            int yy = by, tot = 0; for (int i = 0; i < s.nopts; i++) tot += pillw(s.opts[i]) + 8;
            if (tot > W - 40) yy -= 42;
            for (int i = 0; i < s.nopts; i++) { int w = pillw(s.opts[i]); if (x + w > W - 20) { x = 20; yy += 42; } pill(c, x, yy, s.opts[i], 2, A_OPT, i, p, p.bg, in(i + 1)); x += w + 8; }
            return;
        }
        if (s.kind == DT::K_RATE) {
            for (int i = 0; i < 5; i++) {
                int cx = 42 + i * 58, cy = by + 6; bool on = over(cx - 24, cy - 24, 48, 48); float hv = hover(A_RATE, i, on, dt), q = in(i + 1);
                c.Circle(cx, cy, 20 + (int)(hv * 3), fade(kui::Mix(p.card2, p.accent, (int)(hv * 255)), p.bg, q), 255);
                char n[3] = { (char)('1' + i), 0, 0 }; c.TextCenter(cx, cy - 11, Face::SansBold, 16.0f, n, kui::Mix(p.text, p.ink, (int)(hv * 255)));
                hit(cx - 24, cy - 24, 48, 48, A_RATE, i);
            }
            c.Text(W - 118, by - 3, Face::Sans, 12.0f, "1 bad, 5 perfect", p.text2);
            return;
        }
        if (s.kind == DT::K_WRITE) {
            int sw = pillw("Send");
            c.RoundRect(20, by - 2, W - 52 - sw, 38, 12, p.card, 255); c.RoundOutline(20, by - 2, W - 52 - sw, 38, 12, p.accent, 255);
            int off = 0, maxw = W - 80 - sw; while (kui::MeasureWidth(Face::Sans, 14.0f, typed + off) > maxw && typed[off]) off++;
            c.Text(32, by + 7, Face::Sans, 14.0f, typed[0] ? typed + off : "Type here", typed[0] ? p.text : p.text2);
            c.FillRect(33 + (typed[0] ? kui::MeasureWidth(Face::Sans, 14.0f, typed + off) : 0), by + 7, 2, 18, p.accent);
            pill(c, W - 20 - sw, by, typed[0] ? "Send" : "Skip", 1, A_SEND, 0, p, p.bg, e);
            return;
        }
        if (s.kind == DT::K_DO && !s.secs) x += pill(c, x, by, "Done", 1, A_DONE, 0, p, p.bg, e) + 8;
        if (s.kind == DT::K_SAY) x += pill(c, x, by, "Next", 1, A_DONE, 0, p, p.bg, e) + 8;
        if (s.kind == DT::K_DO) pill(c, x, by, "Skip", 2, A_SKIP, 0, p, p.bg, e);
        if (s.kind != DT::K_RUN) { int bw2 = pillw("Stop"); pill(c, W - 20 - bw2, by, "Stop", 3, A_STOP, 0, p, p.bg, e); }
    }

    void result(kui::Canvas& c, int W, int H, const Pal& p) {
        const DT::Test* t = DT::Get(sel); const DT::Result& r = DT::Last();
        if (!t) return;
        float e = in(0), q = in(3); int cx = W / 2, y = 90 + (int)((1 - e) * 20);
        Color col = r.v == DT::V_PASS ? p.ok : r.v == DT::V_FAIL ? p.bad : r.v == DT::V_STOPPED ? p.warn : p.accent;
        c.Circle(cx, y + 60, 54 + (int)((1 - q) * 26), fade(kui::Mix(p.bg, col, 60), p.bg, q), 255);
        c.Circle(cx, y + 60, (int)(46.0f * e), col, 255);
        if (e > 0.6f) {
            int s = 16;
            if (r.v == DT::V_FAIL || r.v == DT::V_STOPPED) { c.DrawLine(cx - s, y + 60 - s, cx + s, y + 60 + s, 0xFFFFFFFF, 6); c.DrawLine(cx - s, y + 60 + s, cx + s, y + 60 - s, 0xFFFFFFFF, 6); }
            else { c.DrawLine(cx - s - 2, y + 62, cx - 4, y + 60 + s, 0xFFFFFFFF, 6); c.DrawLine(cx - 4, y + 60 + s, cx + s + 4, y + 60 - s + 2, 0xFFFFFFFF, 6); }
        }
        const char* big = r.v == DT::V_PASS ? "Passed" : r.v == DT::V_FAIL ? "Failed" : r.v == DT::V_STOPPED ? "Stopped" : "Saved, thank you";
        c.TextCenter(cx, y + 136, Face::DisplayBold, 32.0f, big, fade(p.text, p.bg, in(1)));
        c.TextCenter(cx, y + 180, Face::SansBold, 15.0f, t->title, fade(p.text2, p.bg, in(2)));
        char b[160]; sc(b, r.why, 160);
        int bw = kui::MeasureWidth(Face::Sans, 14.0f, b); if (bw > W - 120) bw = W - 120;
        c.TextFit(cx - bw / 2, y + 208, Face::Sans, 14.0f, b, fade(p.text2, p.bg, in(2)), W - 118);
        b[0] = 0; if (r.saved) { sc(b, "DEBUG/", 160); sa(b, r.file, 160); sa(b, ", ", 160); sn(b, r.lines, 160); sa(b, " log lines, ", 160); dur(b, r.secs, 160); } else sc(b, "The result could not be saved", 160);
        c.TextCenter(cx, y + 234, Face::Mono, 12.5f, b, fade(r.saved ? p.text2 : p.bad, p.bg, in(3)));
        int nx = next_waiting(0); int w1 = pillw("Back to the list", 42), w2 = pillw("Again", 42), w3 = nx >= 0 ? pillw("Next test", 42) + 10 : 0;
        int x = cx - (w1 + w2 + 10 + w3) / 2, yy = y + 284;
        pill(c, x, yy, "Back to the list", 2, A_BACK, 0, p, p.bg, in(4), 42); x += w1 + 10;
        pill(c, x, yy, "Again", 2, A_RUN, sel, p, p.bg, in(4), 42); x += w2 + 10;
        if (nx >= 0) pill(c, x, yy, "Next test", 1, A_RUN, nx, p, p.bg, in(5), 42);
        (void)H;
    }

    void OnFrame(kui::Window& w, kui::Canvas& c, uint32_t now) override {
        dt = last ? (float)(now - last) / 1000.0f : 0.016f; if (dt > 0.05f) dt = 0.05f; last = now;
        nh = 0; motion = false;
        int W = c.Width(), H = c.Height(); Pal p = pal();
        c.FillRect(0, 0, W, H, p.bg);
        float d = scroll_to - scroll;
        if (d > 0.5f || d < -0.5f) { scroll += d * (dt * 16.0f > 1 ? 1 : dt * 16.0f); motion = true; } else scroll = scroll_to;
        if (page == P_LIST) list(c, W, H, p);
        else if (page == P_TEST) test_page(c, W, H, p);
        else if (page == P_RUN) run_card(c, W, H, now, p);
        else result(c, W, H, p);
        int maxs = content_h - (H - 176); if (maxs < 0) maxs = 0;
        if (scroll_to > (float)maxs) { scroll_to = (float)maxs; motion = true; }
        // a page that stands still costs nothing: that matters while a test measures drawing
        if (motion) w.RequestAnimationFrame();
    }

    // running
    void small(kui::Window& w) { kui::Rect a = kui::WorkArea(&w); w.Resize(CARD_W, CARD_H); w.Move(a.x + a.w - CARD_W - 28, a.y + a.h - CARD_H - 64); }
    void large(kui::Window& w) { kui::Rect a = kui::WorkArea(&w); int W = FULL_W < a.w - 40 ? FULL_W : a.w - 40, H = FULL_H < a.h - 60 ? FULL_H : a.h - 60; w.Resize(W, H); w.Move(a.x + (a.w - W) / 2, a.y + (a.h - H) / 2 - 10); w.Raise(); }
    void start(kui::Window& w, int i) {
        if (!DT::Start(i)) { w.Notify(2, "Debug Mode", "This test cannot start right now"); return; }
        sel = i; step = -1; finishing = false; typed[0] = 0;
        if (page != P_RUN) small(w);
        go(w, P_RUN); advance(w);
    }
    void advance(kui::Window& w) {
        const DT::Test* t = DT::Get(sel);
        step++; step_t0 = kui::NowMs(); shown_s = -1; typed[0] = 0; ran = false; enter = step_t0;
        if (!t || step >= t->nsteps) { finishing = true; w.Invalidate(); return; }   // OnTick saves it after a short rest
        DT::StepBegin(step);
        const DT::Step& s = t->steps[step];
        if (s.kind == DT::K_OPEN) { if (!Kos::OpenByName(s.text)) DT::Answer(step, "could not be opened"); }
        else if (s.kind == DT::K_SCENE) { if (!DT::Scene(step)) DT::Answer(step, "this scene is not known"); }
        w.Invalidate(); w.RequestAnimationFrame();
    }
    void OnTick(kui::Window& w, uint32_t now) override {
        if (page == P_LIST) { static bool was = false; bool l = DT::Loading(); if (was != l) { was = l; enter = now; w.Invalidate(); w.RequestAnimationFrame(); } return; }
        if (page != P_RUN) return;
        const DT::Test* t = DT::Get(sel);
        if (!t) return;
        uint32_t el = now - step_t0;
        if (finishing) {
            if (!ran && el > 2500 && !DT::Busy()) { ran = true; DT::Finish(false); }   // late log lines get in too
            else if (ran && !DT::Busy()) over_now(w);
            return;
        }
        if (step < 0 || step >= t->nsteps) return;
        const DT::Step& s = t->steps[step];
        if (s.kind == DT::K_DO && s.secs) {
            if (el >= (uint32_t)s.secs * 1000u + 3000u) { DT::Answer(step, "time over"); advance(w); return; }
            int sec = (int)(el / 1000); if (sec != shown_s) { shown_s = sec; w.Invalidate(); }   // one small redraw a second
        } else if (s.kind == DT::K_WAIT) { if (el >= (uint32_t)s.secs * 1000u) advance(w); else { int sec = (int)(el / 1000); if (sec != shown_s) { shown_s = sec; w.Invalidate(); } } }
        else if (s.kind == DT::K_OPEN) { if (el >= 2500) advance(w); }
        else if (s.kind == DT::K_SCENE) { if (el > 1500 && !DT::SceneRunning()) advance(w); }
        else if (s.kind == DT::K_RUN) { if (!ran) { if (!DT::Busy() && DT::RunCommand(step)) ran = true; } else if (!DT::Busy()) advance(w); }
    }
    void over_now(kui::Window& w) {
        DT::Verdict v = DT::Last().v;
        int nx = all && v != DT::V_STOPPED ? next_waiting(0) : -1;
        if (nx >= 0) { start(w, nx); return; }
        all = false; large(w); go(w, P_RESULT);
        w.Notify(v == DT::V_FAIL ? 2 : 1, "Debug Mode", DT::Last().saved ? "The result is saved" : "The result could not be saved");
    }

    void act(kui::Window& w, int a, int g) {
        const DT::Test* t = DT::Get(sel);
        switch (a) {
            case A_TEST: sel = g; go(w, P_TEST); break;
            case A_RUN: all = false; start(w, g); break;
            case A_RUNALL: { int n = next_waiting(0); if (n >= 0) { all = true; start(w, n); } break; }
            case A_BACK: go(w, P_LIST); break;
            case A_RELOAD: DT::Load(); go(w, P_LIST); break;
            case A_GROUP: group = g; scroll_to = 0; enter = kui::NowMs(); w.RequestAnimationFrame(); break;
            case A_DONE: DT::Answer(step, "done"); advance(w); break;
            case A_SKIP: DT::Answer(step, "skipped"); advance(w); break;
            case A_STOP: if (!DT::Busy()) { DT::Answer(step, "stopped here"); all = false; finishing = true; ran = true; DT::Finish(true); enter = kui::NowMs(); } break;
            case A_OPT: if (t && step >= 0 && step < t->nsteps && g < t->steps[step].nopts) { DT::Answer(step, t->steps[step].opts[g]); advance(w); } break;
            case A_RATE: { char n[8] = { (char)('1' + g), ' ', 'o', 'f', ' ', '5', 0 }; DT::Answer(step, n); advance(w); break; }
            case A_SEND: DT::Answer(step, typed[0] ? typed : "skipped"); advance(w); break;
            default: break;
        }
        w.Invalidate();
    }

    void OnCreate(kui::Window& w) override { kui::StartTimer(&w, 100, true); DT::Load(); enter = kui::NowMs(); }
    bool OnClose(kui::Window& w) override { (void)w; if (page == P_RUN && !finishing && !DT::Busy()) { DT::Answer(step, "the window was closed"); DT::Finish(true); } return true; }

    bool OnEvent(kui::Window& w, const kui::Event& e) override {
        switch (e.type) {
            case kui::EventType::PointerMove: mx = e.x; my = e.y; w.RequestAnimationFrame(); return true;
            case kui::EventType::PointerLeave: mx = my = -1; return true;
            case kui::EventType::Scroll: if (page == P_LIST || page == P_TEST) { scroll_to += e.dy * (e.finger ? 40.0f : 90.0f); if (scroll_to < 0) scroll_to = 0; w.RequestAnimationFrame(); return true; } return false;
            case kui::EventType::Click:
                for (int i = 0; i < nh; i++) { const kui::Rect& r = hits[i].r; if (e.x >= r.x && e.y >= r.y && e.x < r.x + r.w && e.y < r.y + r.h) { act(w, hits[i].act, hits[i].arg); return true; } }
                return false;
            case kui::EventType::KeyDown: return key(w, e);
            case kui::EventType::Timer: return false;       // OnTick does the work
            case kui::EventType::ThemeChanged: return true;
            default: return false;
        }
    }
    bool key(kui::Window& w, const kui::Event& e) {
        const DT::Test* t = DT::Get(sel);
        if (page == P_RUN && t && !finishing && step >= 0 && step < t->nsteps) {
            const DT::Step& s = t->steps[step];
            if (s.kind == DT::K_WRITE) {
                int n = sl(typed);
                if (e.key == kui::K_ENTER) { act(w, A_SEND, 0); return true; }
                if (e.key == kui::K_BS) { while (n > 0 && ((unsigned char)typed[n - 1] & 0xC0) == 0x80) n--; if (n > 0) n--; typed[n] = 0; return true; }
                if ((unsigned char)e.text[0] >= 32 && !(e.mods & (kui::M_CTRL | kui::M_ALT))) { int k = sl(e.text); if (n + k < (int)sizeof(typed)) sa(typed, e.text, sizeof(typed)); return true; }
                return false;
            }
            if (s.kind == DT::K_RATE && e.key >= '1' && e.key <= '5') { act(w, A_RATE, e.key - '1'); return true; }
            if (s.kind == DT::K_ASK && e.key >= '1' && e.key < '1' + s.nopts) { act(w, A_OPT, e.key - '1'); return true; }
            if (e.key == kui::K_ENTER && ((s.kind == DT::K_DO && !s.secs) || s.kind == DT::K_SAY)) { act(w, A_DONE, 0); return true; }
            return false;
        }
        if (e.key == kui::K_ESC && page != P_LIST && page != P_RUN) { go(w, P_LIST); return true; }
        if (e.key == kui::K_ENTER && page == P_TEST && t && !t->problem[0]) { act(w, A_RUN, sel); return true; }
        if (e.key == kui::K_DOWN) { scroll_to += 96; w.RequestAnimationFrame(); return true; }
        if (e.key == kui::K_UP) { scroll_to -= 96; if (scroll_to < 0) scroll_to = 0; w.RequestAnimationFrame(); return true; }
        return false;
    }
};

kui::AppHandler* make() { return new DebugMode; }
const kui::WindowSpec kSpec = { "Debug Mode", "debugmode", FULL_W, FULL_H, 420, 240, -1, -1, true, true, 0, -1 };

}  // namespace

KUI_APP(debugmode, kSpec, make)

// end of file.
