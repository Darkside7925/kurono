// the picture at the top is the desk, where screens can be dragged or moved with the
// arrow keys. a single screen shows its measures, and the frame inside is this window
// at real size. layout and mode changes are applied, then the kernel asks to keep them.
#include "system_settings.h"
#include "settings_kit.h"
#include "../kui/kui.h"
#include "../drivers/graphics.h"
#include "../drivers/display_mgr.h"
#include "../drivers/outputs.h"
#include "../drivers/intel_modeset.h"
#include "../drivers/timer.h"
#include "../system/display_change.h"
#include "../system/ui_config.h"
#include "../ui/frame_pacer.h"
#include "../ui/night_light.h"

using namespace SettingsUI;
using SKit::C;

enum { MODE_JOIN = 0, MODE_MIRROR = 1, MODE_SINGLE = 2 };

struct Disp { char name[16]; int num; int pw, ph; bool port; };                                      // port: on the external intel port
struct Cfg  { bool on[OUTPUT_MAX]; int ax[OUTPUT_MAX], ay[OUTPUT_MAX]; int primary; };

static Disp s_d[OUTPUT_MAX];
static int  s_n = 0;              // screens of this session, in an order that stays
static bool s_multi = false;
static Cfg  s_live, s_st;         // as it is, and as put together here
static int  s_sel = 0;
static uint32_t s_sig = 0;
static bool s_said = false;       // the last change was not made: say so until the next one

static int      s_mode_count = 0;
static DisplayMode s_modes[DISPLAY_MODE_COUNT];
static const int kRates[]   = {0, 60, 120, 144, 165, 240};
static const int kRateCount = (int)(sizeof(kRates) / sizeof(kRates[0]));
static const int kScales[4]  = {100, 125, 150, 200};

static int  s_drag = -1;                        // the screen in the hand
static int  s_drag_x = 0, s_drag_y = 0;         // where it is held, model px
static int  s_grab_x = 0, s_grab_y = 0;
struct Fit { float k; int ox, oy; };
static Fit  s_fit, s_held_fit;

static int imin(int a, int b){ return a < b ? a : b; }
static int imax(int a, int b){ return a > b ? a : b; }
static int iabs(int a){ return a < 0 ? -a : a; }
static bool s_eq(const char* a, const char* b){ while(*a && *a == *b){ a++; b++; } return *a == *b; }
static void app_int(char* b, int v, int mx){ char t[12]; IntToStr(v, t, 12); StrApp(b, t, mx); }
static void res_str(int w, int h, char* b, int mx){ IntToStr(w, b, mx); StrApp(b, " x ", mx); app_int(b, h, mx); }

static int parse_num(const char* name, int fallback){
    int n = 0, v = 0; while(name[n]) n++;
    int i = n; while(i > 0 && name[i - 1] >= '0' && name[i - 1] <= '9') i--;
    for(int k = i; k < n; k++) v = v * 10 + (name[k] - '0');
    return i < n ? v : fallback;
}
static int slot_of(int d){
    for(int i = 0; i < Outputs::Total(); i++){
        const Output* o = Outputs::Get(i);
        if(o && o->pw == s_d[d].pw && o->ph == s_d[d].ph && s_eq(o->name, s_d[d].name)) return i;
    }
    return -1;
}
static bool can_switch(){
    if(s_multi || s_mode_count <= 0) return false;
    DisplayBackend be = DisplayManager::GetBackend();
    return be == DISPLAY_BACKEND_BGA || be == DISPLAY_BACKEND_VIRTIO_GPU;
}

static void build_displays(){
    s_multi = Graphics::MultiActive() && Outputs::Total() >= 2;
    uint64_t ip = 0; int iw = 0, ih = 0; uint32_t ipt = 0;
    const bool port = IntelModeset::GetOutput(&ip, &iw, &ih, &ipt);
    if(s_multi){
        // keep the session order stable unless the output set changed
        bool same = (s_n == Outputs::Total());
        for(int d = 0; same && d < s_n; d++) if(slot_of(d) < 0) same = false;
        if(same) return;
        s_n = imin(Outputs::Total(), OUTPUT_MAX);
        for(int i = 0; i < s_n; i++){
            const Output* o = Outputs::Get(i);
            StrCpy(s_d[i].name, o->name, 16);
            s_d[i].num = parse_num(o->name, i + 1);
            s_d[i].pw = o->pw; s_d[i].ph = o->ph;
            s_d[i].port = port && o->phys == ip;
        }
        // 1, 2, 3: the order of their numbers, whichever is the main one now
        for(int i = 0; i < s_n; i++) for(int j = i + 1; j < s_n; j++) if(s_d[j].num < s_d[i].num){ Disp t = s_d[i]; s_d[i] = s_d[j]; s_d[j] = t; }
        if(s_sel >= s_n) s_sel = 0;
        return;
    }
    s_n = 1; s_sel = 0;
    StrCpy(s_d[0].name, "Display", 16);
    s_d[0].num = 1;
    s_d[0].pw = (int)DisplayManager::GetWidth();
    s_d[0].ph = (int)DisplayManager::GetHeight();
    if(s_d[0].pw <= 0 || s_d[0].ph <= 0){
        s_d[0].pw = (int)Graphics::GetWidth() * Graphics::GetUIScale() / 100;
        s_d[0].ph = (int)Graphics::GetHeight() * Graphics::GetUIScale() / 100;
    }
    s_d[0].port = false;
}
static void read_live(Cfg& c){
    for(int d = 0; d < OUTPUT_MAX; d++){ c.on[d] = false; c.ax[d] = 0; c.ay[d] = 0; }
    c.primary = 0;
    if(!s_multi){ c.on[0] = true; return; }
    for(int d = 0; d < s_n; d++){
        int s = slot_of(d);
        const Output* o = Outputs::Get(s);
        if(!o) continue;
        c.on[d] = o->connected; c.ax[d] = o->ax; c.ay[d] = o->ay;
        if(s == 0) c.primary = d;
    }
    int bx = c.ax[c.primary], by = c.ay[c.primary];
    for(int d = 0; d < s_n; d++){ c.ax[d] -= bx; c.ay[d] -= by; }
}
static bool cfg_same(const Cfg& a, const Cfg& b){
    if(a.primary != b.primary) return false;
    for(int d = 0; d < s_n; d++){
        if(a.on[d] != b.on[d]) return false;
        if(a.on[d] && (a.ax[d] != b.ax[d] || a.ay[d] != b.ay[d])) return false;
    }
    return true;
}

static int on_count(const Cfg& c){ int n = 0; for(int d = 0; d < s_n; d++) if(c.on[d]) n++; return n; }

static int mode_of(const Cfg& c){
    if(s_n < 2) return MODE_JOIN;
    int n = on_count(c);
    if(n == 1) return MODE_SINGLE;
    for(int d = 0; d < s_n; d++)
        if(c.on[d] && (c.ax[d] != 0 || c.ay[d] != 0)) return MODE_JOIN;
    return MODE_MIRROR;
}

static bool mirror_possible(){
    if(!s_multi || s_n < 2) return false;
    for(int d = 1; d < s_n; d++) if(s_d[d].pw != s_d[0].pw || s_d[d].ph != s_d[0].ph) return false;
    return true;
}

// arrangement geometry (model = physical px, primary at 0,0)
static bool ov(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh){
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}
static bool touch(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh){
    bool vy = ay < by + bh && by < ay + ah;
    bool vx = ax < bx + bw && bx < ax + aw;
    return ((ax == bx + bw || bx == ax + aw) && vy) || ((ay == by + bh || by == ay + ah) && vx);
}
// valid spot for d at (x,y) against the displays in `set`: on-screen of the
// origin, no overlap, and (when need_touch) sharing an edge with one of them.
static bool spot_ok(const Cfg& c, int d, int x, int y, const bool* set, bool need_touch){
    if(x < 0 || y < 0) return false;
    bool t = !need_touch;
    for(int e = 0; e < s_n; e++){
        if(e == d || !set[e] || !c.on[e]) continue;
        if(ov(x, y, s_d[d].pw, s_d[d].ph, c.ax[e], c.ay[e], s_d[e].pw, s_d[e].ph)) return false;
        if(touch(x, y, s_d[d].pw, s_d[d].ph, c.ax[e], c.ay[e], s_d[e].pw, s_d[e].ph)) t = true;
    }
    return t;
}
static int align(int v, int lo, int hi, int size, int thr){
    if(iabs(v - lo) <= thr) return lo;
    if(iabs(v + size - hi) <= thr) return hi - size;
    int mid = (lo + hi) / 2 - size / 2;
    if(iabs(v - mid) <= thr) return mid;
    return v;
}
// nearest edge-to-edge spot for d around the displays in `set`. returns false
// when there is none (the caller keeps a fallback).
// `bias` (px) favours spots whose edge lines up with the neighbour's, so a
// re-attached display lands flush instead of one pixel off.
static bool snap_spot(const Cfg& c, int d, int fx, int fy, const bool* set, int thr, int* ox, int* oy, int bias = 0){
    int w = s_d[d].pw, h = s_d[d].ph;
    long long best = -1; int bx = 0, by = 0;
    for(int t = 0; t < s_n; t++){
        if(t == d || !set[t] || !c.on[t]) continue;
        int tx = c.ax[t], ty = c.ay[t], tw = s_d[t].pw, th = s_d[t].ph;
        for(int side = 0; side < 4; side++){
            int x, y;
            if(side < 2){
                x = side == 0 ? tx + tw : tx - w;
                // share at least a quarter of the shorter edge, never a sliver
                int mo = imax(imin(h, th) / 4, 1);
                int lo = imax(ty - h + mo, 0), hi = ty + th - mo;
                if(lo > hi) continue;
                y = fy < lo ? lo : (fy > hi ? hi : fy);
                int ya = align(y, ty, ty + th, h, thr);
                if(ya >= lo && ya <= hi) y = ya;
            } else {
                y = side == 2 ? ty + th : ty - h;
                int mo = imax(imin(w, tw) / 4, 1);
                int lo = imax(tx - w + mo, 0), hi = tx + tw - mo;
                if(lo > hi) continue;
                x = fx < lo ? lo : (fx > hi ? hi : fx);
                int xa = align(x, tx, tx + tw, w, thr);
                if(xa >= lo && xa <= hi) x = xa;
            }
            if(!spot_ok(c, d, x, y, set, true)) continue;
            long long dx = x - fx, dy = y - fy, dist = dx * dx + dy * dy;
            bool aligned = side < 2 ? (y == ty || y + h == ty + th) : (x == tx || x + w == tx + tw);
            if(!aligned) dist += (long long)bias * bias;
            if(best < 0 || dist < best){ best = dist; bx = x; by = y; }
        }
    }
    if(best < 0) return false;
    *ox = bx; *oy = by;
    return true;
}
// make the staged layout valid: primary at the origin, every on display edge
// connected to the rest with no gaps or overlaps. `keep` is placed first when it
// is already valid; reflect mirrors displays pushed to negative coordinates
// (a primary change) to the other side instead of stacking them.
static void fix_layout(Cfg& c, int keep, bool reflect){
    int p = c.primary;
    int bx = c.ax[p], by = c.ay[p];
    for(int d = 0; d < s_n; d++){ c.ax[d] -= bx; c.ay[d] -= by; }
    if(reflect){
        for(int d = 0; d < s_n; d++){
            if(!c.on[d] || d == p) continue;
            if(c.ax[d] < 0) c.ax[d] = s_d[p].pw + (-(c.ax[d] + s_d[d].pw));
            if(c.ay[d] < 0) c.ay[d] = s_d[p].ph + (-(c.ay[d] + s_d[d].ph));
        }
    }
    bool placed[OUTPUT_MAX] = {false, false, false, false};
    placed[p] = true;
    if(keep >= 0 && keep != p && c.on[keep] && spot_ok(c, keep, c.ax[keep], c.ay[keep], placed, true))
        placed[keep] = true;
    for(int guard = 0; guard < OUTPUT_MAX; guard++){
        int left = -1;
        bool progress = false;
        for(int d = 0; d < s_n; d++){
            if(!c.on[d] || placed[d]) continue;
            if(spot_ok(c, d, c.ax[d], c.ay[d], placed, true)){ placed[d] = true; progress = true; }
            else if(left < 0 || iabs(c.ax[d]) + iabs(c.ay[d]) < iabs(c.ax[left]) + iabs(c.ay[left])) left = d;
        }
        if(progress) continue;
        if(left < 0) break;
        int nx, ny;
        int bias = imin(s_d[left].pw, s_d[left].ph) / 4;
        if(!snap_spot(c, left, c.ax[left], c.ay[left], placed, 0, &nx, &ny, bias)){
            // right of everything placed, at the top of the rightmost one.
            int mr = 0, my = 0;
            for(int e = 0; e < s_n; e++) if(placed[e] && c.ax[e] + s_d[e].pw > mr){ mr = c.ax[e] + s_d[e].pw; my = c.ay[e]; }
            nx = mr; ny = my;
        }
        c.ax[left] = nx; c.ay[left] = ny;
        placed[left] = true;
    }
}

// staged edits
static void place_new(Cfg& c, int d){
    int mr = 0;
    for(int e = 0; e < s_n; e++) if(e != d && c.on[e] && c.ax[e] + s_d[e].pw > mr) mr = c.ax[e] + s_d[e].pw;
    c.ax[d] = mr; c.ay[d] = 0;
}
static void strip(Cfg& c){
    int x = s_d[c.primary].pw;
    c.ax[c.primary] = 0; c.ay[c.primary] = 0;
    for(int d = 0; d < s_n; d++){
        if(d == c.primary) continue;
        c.on[d] = true; c.ax[d] = x; c.ay[d] = 0; x += s_d[d].pw;
    }
    c.on[c.primary] = true;
}
static void set_mode(int m){
    int cur = mode_of(s_st);
    if(m == cur) return;
    if(m == MODE_MIRROR && !mirror_possible()) return;
    if(m == MODE_MIRROR){
        for(int d = 0; d < s_n; d++){ s_st.on[d] = true; s_st.ax[d] = 0; s_st.ay[d] = 0; }
        s_sel = s_st.primary;
    } else if(m == MODE_SINGLE){
        if(!s_st.on[s_sel]) s_sel = s_st.primary;
        s_st.primary = s_sel;
        for(int d = 0; d < s_n; d++) s_st.on[d] = (d == s_st.primary);
        s_st.ax[s_st.primary] = 0; s_st.ay[s_st.primary] = 0;
    } else {
        // join: reuse the live arrangement when it was joined, else a strip
        if(mode_of(s_live) == MODE_JOIN && s_live.primary == s_st.primary){
            for(int d = 0; d < s_n; d++){ s_st.on[d] = true; s_st.ax[d] = s_live.ax[d]; s_st.ay[d] = s_live.ay[d]; }
            for(int d = 0; d < s_n; d++) if(!s_live.on[d]) place_new(s_st, d);
            fix_layout(s_st, -1, false);
        } else {
            strip(s_st);
        }
    }
}
static void set_primary(int d){
    if(d == s_st.primary || !s_st.on[d]) return;
    bool mirror = mode_of(s_st) == MODE_MIRROR;
    s_st.primary = d;
    if(!mirror) fix_layout(s_st, -1, true);
}
static void set_enabled(int d, bool on){
    if(s_st.on[d] == on) return;
    if(!on && on_count(s_st) <= 1)return;
    bool mirror = mode_of(s_st) == MODE_MIRROR;
    s_st.on[d] = on;
    if(on){
        if(mirror){ s_st.ax[d] = 0; s_st.ay[d] = 0; }
        else { place_new(s_st, d); fix_layout(s_st, d, false); }
    } else {
        if(d == s_st.primary){
            for(int e = 0; e < s_n; e++) if(s_st.on[e]){ s_st.primary = e; break; }
        }
        if(!mirror || on_count(s_st) == 1) fix_layout(s_st, -1, true);
    }
}

// a change made elsewhere (the shell's `display`, the kernel going back) shows here at once
static uint32_t live_sig(){
    uint32_t h = 2166136261u ^ (uint32_t)DisplayManager::GetWidth() ^ ((uint32_t)DisplayManager::GetHeight() << 12) ^ (s_multi ? 1u : 0u);
    for(int i = 0; i < Outputs::Total(); i++){
        const Output* o = Outputs::Get(i);
        if(!o) continue;
        h = (h ^ (uint32_t)(o->connected ? 1 : 0)) * 16777619u;
        h = (h ^ (uint32_t)o->ax) * 16777619u;
        h = (h ^ (uint32_t)o->ay) * 16777619u;
        h = (h ^ (uint32_t)(uintptr_t)o->phys) * 16777619u;
    }
    return h;
}
static void sync_live(){
    uint32_t sig = live_sig();
    if(sig == s_sig && s_n > 0) return;
    const bool untouched = s_n == 0 || cfg_same(s_st, s_live) || DisplayChange::Left() > 0;
    s_sig = sig;
    build_displays();
    read_live(s_live);
    if(untouched || s_drag < 0) s_st = s_live;
}

static void display_on_show(){
    int count = 0;
    s_mode_count = DisplayManager::GetSupportedModes(s_modes, DISPLAY_MODE_COUNT, &count) && count > 0 ? count : 0;
    s_n = 0; s_drag = -1; s_said = false; s_sig = 0;
    sync_live();
    s_st = s_live;
}

static void request(int w, int h, int hz){
    DisplayChange::Plan p = {};
    p.w = w; p.h = h; p.hz = hz;
    for(int d = 0; d < s_n; d++){
        int s = s_multi ? slot_of(d) : 0;
        if(s < 0) continue;
        p.on[s] = s_st.on[d]; p.ax[s] = s_st.ax[d]; p.ay[s] = s_st.ay[d];
        if(d == s_st.primary) p.primary = s;
    }
    s_said = false;
    DisplayChange::Request(p);
}

// the desk
static Fit fit_of(const Rect& r, bool measures){
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
    const bool mirror = mode_of(s_st) == MODE_MIRROR;
    for(int d = 0; d < s_n; d++){
        if(!s_st.on[d] || (mirror && d != s_st.primary)) continue;
        x0 = imin(x0, s_st.ax[d]); y0 = imin(y0, s_st.ay[d]);
        x1 = imax(x1, s_st.ax[d] + s_d[d].pw); y1 = imax(y1, s_st.ay[d] + s_d[d].ph);
    }
    if(x1 <= x0){ x0 = y0 = 0; x1 = 1920; y1 = 1080; }
    // several screens: a scale at which any order of them fits, so nothing changes size while one is moved
    int sw = x1 - x0, sh = y1 - y0;
    if(s_multi){ sw = sh = 0; for(int d = 0; d < s_n; d++){ sw += s_d[d].pw; sh += s_d[d].ph; } }
    const int mx = measures ? 60 : 30, mt = measures ? 34 : 14, mb = measures ? 14 : 14;
    float k = (float)(r.w - 2 * mx) / (float)sw, k2 = (float)(r.h - mt - mb) / (float)sh;
    if(k2 < k) k = k2;
    Fit f;
    f.k = k;
    f.ox = r.x + (r.w - (int)((float)(x1 - x0) * k)) / 2 - (int)((float)x0 * k);
    f.oy = r.y + mt + (r.h - mt - mb - (int)((float)(y1 - y0) * k)) / 2 - (int)((float)y0 * k);
    return f;
}

// what is on a screen: the menu bar and dock on the main one, and this window at its true size where it would be
static void draw_screen(int d, int x, int y, int w, int h, bool sel, bool lifted, const Act& a){
    const Theme& t = T();
    const kui::Theme& kt = kui::CurrentTheme();
    const bool ink = SKit::L().ctl == 1 || SKit::L().ctl == 3 || SKit::L().ctl == 4;
    const int R = ink ? 3 : 7;
    const uint32_t glass = t.dark ? 0xFF0B0D0E : 0xFF1A1D20;
    const uint32_t wall0 = kui::Themed(kt) ? Mix(kt.app.win2, kt.app.accent, 60) : (t.dark ? 0xFF35505A : 0xFF7F9BA3);
    const uint32_t wall1 = kui::Themed(kt) ? Mix(kt.app.win2, kt.app.text, 40) : (t.dark ? 0xFF1C2A30 : 0xFFB9C7C9);
    if(lifted) FillRound(x + 5, y + 7, w, h, R, 0xFF000000u, 70);
    float hv = Spring(a.id ^ 3u, a.hover || a.held ? 1.0f : 0.0f, 0);
    FillRound(x, y, w, h, R, glass);
    const int ix = x + 4, iy = y + 4, iw = w - 8, ih = h - 8;
    FillRound(ix, iy, iw, ih, R > 4 ? R - 4 : 0, wall0);
    // two far hills, so it reads as a picture and not as a button
    SKit::PushClip(ix, iy, iw, ih);
    const float p1[8] = { (float)ix, (float)(iy + ih), (float)ix, (float)iy + ih * 0.66f, (float)ix + iw * 0.36f, (float)iy + ih * 0.44f, (float)ix + iw * 0.86f, (float)(iy + ih) };
    const float p2[8] = { (float)ix + iw * 0.18f, (float)(iy + ih), (float)ix + iw * 0.70f, (float)iy + ih * 0.52f, (float)(ix + iw), (float)iy + ih * 0.70f, (float)(ix + iw), (float)(iy + ih) };
    Poly(p1, 4, Mix(wall0, wall1, 130));
    Poly(p2, 4, wall1);
    const bool main = d == s_st.primary || mode_of(s_st) == MODE_MIRROR;
    const float px = (float)iw / (float)imax(1, s_d[d].pw) * (float)Graphics::GetUIScale() / 100.0f;   // one ui pixel here
    if(main){
        FillRound(ix, iy, iw, imax(2, (int)(28.0f * px)), 0, t.dark ? 0xFF111315 : 0xFFF4F4F2, 235);
        int dw = (int)(450.0f * px), dh = imax(3, (int)(58.0f * px));
        FillRound(ix + (iw - dw) / 2, iy + ih - dh - 2, dw, dh, dh / 3, t.dark ? 0xFF111315 : 0xFFF4F4F2, 235);
    }
    if(!s_multi || sel){
        int ww = imin((int)(1040.0f * px), iw - 6), wh = imin((int)(766.0f * px), ih - (int)(100.0f * px));
        int wx = ix + (iw - ww) / 2, wy = iy + (int)(32.0f * px) + (ih - (int)(100.0f * px) - wh) / 2;
        FillRound(wx, wy, ww, wh, 3, t.bg);
        FillRound(wx, wy, (int)(232.0f * px), wh, 3, t.sidebar);
        StrokeRound(wx, wy, ww, wh, 3, Mix(t.bg, t.text, 80), 200);
        FillRound(wx + (int)(268.0f * px), wy + (int)(62.0f * px), (int)(150.0f * px), imax(2, (int)(16.0f * px)), 1, t.text, 200);
        for(int i = 0; i < 4; i++) FillRound(wx + (int)(268.0f * px), wy + (int)((330.0f + 70.0f * (float)i) * px), ww - (int)(304.0f * px), 1, 0, t.text, 90);
    }
    SKit::PopClip();
    if(hv > 0.01f && s_multi) StrokeRound(x, y, w, h, R, t.text, (int)(hv * 150.0f));
    if(sel && s_multi) for(int i = 2; i < 5; i++) StrokeRound(x - i, y - i, w + 2 * i, h + 2 * i, R + i, a.focus && C.focus_visible ? t.focus : t.accent, i == 2 ? 170 : 255);
    if(s_multi){
        char num[6];
        const int s = h > 90 ? 30 : 22;
        const float f = (float)s * 0.62f;
        const bool both = mode_of(s_st) == MODE_MIRROR;       // the same picture on all: all their numbers
        uint32_t u = C.under; C.under = glass;
        for(int i = 0, at = 0; i < s_n; i++){
            if(both ? !s_st.on[i] : i != d) continue;
            IntToStr(s_d[i].num, num, 6);
            const int bx = x + 10 + at * (s + 6); at++;
            FillRound(bx, y + 10, s, s, ink ? 2 : 6, glass);
            Text(bx + (s - TextWidth(f, num, true)) / 2, y + 10 + (s - (int)(f * 1.25f)) / 2, f, num, 0xFFFFFFFF, true);
        }
        C.under = u;
    }
}

// a measure like on a drawing: a line with its two ends and the number on it
static void measure(int x0, int y0, int x1, int y1, const char* s){
    const Theme& t = T();
    const uint32_t c = t.text2;
    const int tw = TextWidth(12.5f, s);
    if(y0 == y1){
        const int mid = (x0 + x1) / 2;
        FillRound(x0, y0, mid - tw / 2 - 8 - x0, 1, 0, c); FillRound(mid + tw / 2 + 8, y0, x1 - mid - tw / 2 - 8, 1, 0, c);
        FillRound(x0, y0 - 4, 1, 9, 0, c); FillRound(x1 - 1, y0 - 4, 1, 9, 0, c);
        Text(mid - tw / 2, y0 - 8, 12.5f, s, t.text);
    } else {
        const int mid = (y0 + y1) / 2;
        FillRound(x0, y0, 1, mid - 14 - y0, 0, c); FillRound(x0, mid + 14, 1, y1 - mid - 14, 0, c);
        FillRound(x0 - 4, y0, 9, 1, 0, c); FillRound(x0 - 4, y1 - 1, 9, 1, 0, c);
        Text(x0 - tw / 2 + 2, mid - 8, 12.5f, s, t.text);
    }
}

static void desk(){
    const bool mirror = mode_of(s_st) == MODE_MIRROR;
    const int H = s_multi ? 292 : 250;
    Rect r = Wide(H);
    s_fit = r.w ? fit_of(r, !s_multi) : s_fit;
    const Fit f = s_drag >= 0 ? s_held_fit : s_fit;
    if(r.w && Drawing()){
        const Theme& t = T();
        // the desk top itself: a quiet floor, not a card
        FillRound(r.x, r.y, r.w, r.h, imin(SKit::L().r, 12), Mix(t.bg, t.text, t.dark ? 10 : 9));
    }
    int land_x = 0, land_y = 0; bool land = false;
    bool set[OUTPUT_MAX] = {true, true, true, true};
    if(s_drag >= 0 && s_drag != s_st.primary) land = snap_spot(s_st, s_drag, s_drag_x, s_drag_y, set, (int)(10.0f / f.k), &land_x, &land_y);
    for(int pass = 0; pass < (Drawing() ? 2 : 1); pass++)
        for(int d = 0; d < s_n; d++){
            if(!s_st.on[d] || (mirror && d != s_st.primary)) continue;
            if(Drawing() && (pass == 1) != (d == s_drag)) continue;
            const int tw = imax(24, (int)((float)s_d[d].pw * f.k)), th = imax(18, (int)((float)s_d[d].ph * f.k));
            float mx = (float)s_st.ax[d], my = (float)s_st.ay[d];
            PushId(d);
            if(Drawing()){
                if(d == s_drag){ mx = (float)s_drag_x; my = (float)s_drag_y; Spring(Hash("sx") + (uint32_t)d, mx * f.k, 0); Spring(Hash("sy") + (uint32_t)d, my * f.k, 0); }
                mx = Spring(Hash("sx") + (uint32_t)d, mx * f.k, 3); my = Spring(Hash("sy") + (uint32_t)d, my * f.k, 3);
                if(d == s_drag){ mx = (float)s_drag_x * f.k; my = (float)s_drag_y * f.k; }
            } else { mx *= f.k; my *= f.k; }
            const int x = f.ox + (int)(mx + 0.5f), y = f.oy + (int)(my + 0.5f);
            if(Drawing() && r.w && d == s_drag && land){
                SKit::PushClip(r.x, r.y, r.w, r.h);
                const int lx = f.ox + (int)((float)land_x * f.k), ly = f.oy + (int)((float)land_y * f.k);
                FillRound(lx, ly, tw, th, 7, T().accent, 50); StrokeRound(lx, ly, tw, th, 7, T().accent, 255); StrokeRound(lx + 1, ly + 1, tw - 2, th - 2, 6, T().accent, 255);
                SKit::PopClip();
            }
            Act a = Zone("screen", x, y, r.w ? tw : 0, th, s_multi);
            if(Eventing() && s_multi){
                if(a.press || (a.click && !a.key)) s_sel = d;
                if(a.press){ s_grab_x = a.mx - x; s_grab_y = a.my - y; s_held_fit = s_fit; }
                if(a.drag && !a.release && !mirror && d != s_st.primary && on_count(s_st) > 1){
                    s_drag = d;
                    int sx = a.mx - s_grab_x, sy = a.my - s_grab_y;
                    sx = imax(r.x + 4, imin(sx, r.x + r.w - 4 - tw)); sy = imax(r.y + 4, imin(sy, r.y + r.h - 4 - th));
                    s_drag_x = (int)((float)(sx - s_held_fit.ox) / s_held_fit.k); s_drag_y = (int)((float)(sy - s_held_fit.oy) / s_held_fit.k);
                    Took(false);
                }
                if(a.release && s_drag == d){
                    if(land){ s_st.ax[d] = land_x; s_st.ay[d] = land_y; }
                    fix_layout(s_st, d, false);
                    s_drag = -1;
                    Took(true);
                }
                if(a.click && a.key) s_sel = d;
                // arrow keys put it on a side of the main screen
                if(a.key && d != s_st.primary && !mirror && (a.key == SKit::K_RIGHT || a.key == SKit::K_DOWN)){
                    int p = s_st.primary, nx = a.key == SKit::K_RIGHT ? s_d[p].pw : 0, ny = a.key == SKit::K_DOWN ? s_d[p].ph : 0;
                    if(snap_spot(s_st, d, nx, ny, set, 0, &land_x, &land_y)){ s_st.ax[d] = land_x; s_st.ay[d] = land_y; fix_layout(s_st, d, false); s_sel = d; }
                    Took(true);
                }
            }
            if(Drawing() && r.w) draw_screen(d, x, y, tw, th, d == s_sel || mirror, d == s_drag, a);
            PopId();
            if(Drawing() && r.w && !s_multi){
                char b[24];
                const int sc = Graphics::GetUIScale();
                IntToStr(s_d[0].pw * 100 / (sc > 0 ? sc : 100), b, 24); measure(x, y - 18, x + tw, y - 18, b);
                IntToStr(s_d[0].ph * 100 / (sc > 0 ? sc : 100), b, 24); measure(x + tw + 26, y, x + tw + 26, y + th, b);
            }
        }
}

// the question after a change, over the page. the kernel counts; this only shows it
static bool question(){
    const int left = DisplayChange::Left();
    if(left <= 0) return false;
    const int w = imin(420, C.view_w - 40), h = 176, x = C.view_x + (C.view_w - w) / 2, y = C.view_y + imax(20, (C.view_h - h) / 2 - 30);
    if(Drawing()){
        const Theme& t = T();
        FillRound(C.view_x, C.view_y, C.view_w, C.view_h, 0, t.bg, 190);
        const int R = imin(SKit::L().r + 4, 16);
        const bool ink = SKit::L().ctl == 1 || SKit::L().ctl == 3 || SKit::L().ctl == 4;
        if(ink){ FillRound(x + 6, y + 6, w, h, R, t.text); FillRound(x, y, w, h, R, t.text); FillRound(x + 2, y + 2, w - 4, h - 4, R - 2, t.bg); }
        else { SKit::Shadow(x, y, w, h, R, 14, 5, t.dark ? 150 : 70); FillRound(x, y, w, h, R, t.dark ? Mix(t.sidebar, t.text, 10) : t.bg); StrokeRound(x, y, w, h, R, Mix(t.bg, t.text, 50)); }
        SKit::TextIn(x + 26, y + 22, 21.0f, "Keep this setup?", t.text, SKit::L().title_face >= 3 ? SKit::L().title_face : 1);
        const int s = (left + 999) / 1000;
        char m[48] = "It goes back in "; app_int(m, s, 48); StrApp(m, s == 1 ? " second." : " seconds.", 48);
        Text(x + 26, y + 56, 14.0f, m, t.text2);
        Bar(x + 26, y + 88, w - 52, 6, (float)left / (float)DisplayChange::KEEP_MS, t.accent);
        Graphics::MarkUIDirty();
    }
    static const char* const b[2] = { "Go back", "Keep" };
    static const int k[2] = { BTN_SECONDARY, BTN_PRIMARY };
    const int sx = C.row_x, sw = C.row_w, sy = C.y, sd = C.dy;
    C.row_x = x; C.row_w = w - 26; C.dy = 0;
    C.y = y + h - 58 - C.origin_y - 6;
    C.focus_count = 0;
    int hit = Buttons(b, k, 2);
    C.row_x = sx; C.row_w = sw; C.y = sy; C.dy = sd;
    if(hit == 0) DisplayChange::Undo();
    if(hit == 1) DisplayChange::Keep();
    return true;
}

static void screen_rows(int d){
    char buf[64];
    const int slot = s_multi ? slot_of(d) : 0;
    if(s_multi && mode_of(s_st) == MODE_JOIN){
        bool on = s_st.on[d];
        if(Toggle("Use this screen", &on) && (on || on_count(s_st) > 1)) set_enabled(d, on);
        if(s_st.on[d] && d != s_st.primary){ if(Button("Main screen", "Make this the main screen")) set_primary(d); }
    }
    // resolution
    if(can_switch()){
        static char names[40][24]; static const char* items[40]; static int idx[40];
        int n = 0, cur = -1;
        for(int i = 0; i < s_mode_count && n < 40; i++){
            if(s_modes[i].width & 7) continue;
            bool dup = false; for(int k = 0; k < n; k++) if(s_modes[idx[k]].width == s_modes[i].width && s_modes[idx[k]].height == s_modes[i].height) dup = true;
            if(!dup) idx[n++] = i;
        }
        for(int i = 0; i < n; i++) for(int j = i + 1; j < n; j++){
            const long long ai = (long long)s_modes[idx[i]].width * s_modes[idx[i]].height, aj = (long long)s_modes[idx[j]].width * s_modes[idx[j]].height;
            if(aj > ai || (aj == ai && s_modes[idx[j]].width > s_modes[idx[i]].width)){ int t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
        }
        for(int i = 0; i < n; i++){
            res_str((int)s_modes[idx[i]].width, (int)s_modes[idx[i]].height, names[i], 24); items[i] = names[i];
            if((int)s_modes[idx[i]].width == s_d[d].pw && (int)s_modes[idx[i]].height == s_d[d].ph) cur = i;
        }
        if(cur < 0 && n < 40){ res_str(s_d[d].pw, s_d[d].ph, names[n], 24); items[n] = names[n]; idx[n] = -1; cur = n++; }
        int sel = cur;
        if(Dropdown("Resolution", items, n, &sel) && sel != cur && idx[sel] >= 0) request((int)s_modes[idx[sel]].width, (int)s_modes[idx[sel]].height, 0);
    }
    // refresh rate
    if(s_d[d].port){
        uint32_t rates[8]; static char rn[8][12]; static const char* ri[8];
        int n = IntelModeset::Rates(rates, 8), cur = -1;
        for(int i = 0; i < n; i++){ IntToStr((int)rates[i], rn[i], 12); StrApp(rn[i], " Hz", 12); ri[i] = rn[i]; if(rates[i] == IntelModeset::CurrentHz()) cur = i; }
        if(n > 1){ int sel = cur < 0 ? 0 : cur; if(Dropdown("Refresh rate", ri, n, &sel) && sel != cur) request(0, 0, (int)rates[sel]); }
    }
    // brightness: at once while the slider moves, kept when it is let go
    if(slot >= 0 && (!s_multi || s_st.on[d])){
        static int held[OUTPUT_MAX]; static bool holding[OUTPUT_MAX];
        int v = holding[d] ? held[d] : DisplayChange::Brightness(slot);
        IntToStr(v, buf, 64); StrApp(buf, "%", 64);
        if(Slider("Brightness", &v, 10, 100, 1, buf)){
            held[d] = v; holding[d] = !Committed();
            DisplayChange::SetBrightness(slot, v, Committed());
        }
    }
    // facts last
    if(!can_switch()){ res_str(s_d[d].pw, s_d[d].ph, buf, 64); Info("Resolution", buf); }
    if(!(s_d[d].port && IntelModeset::CurrentHz())){
        const Output* o = Outputs::Get(slot);
        int hz = o && o->refresh_mhz ? (int)((o->refresh_mhz + 500) / 1000) : (d == s_live.primary ? (int)FramePacer::PanelHz() : 0);
        if(hz > 0){ IntToStr(hz, buf, 64); StrApp(buf, " Hz", 64); Info("Refresh rate", buf); }
    }
    if(s_multi && d == s_st.primary && s_st.on[d]) Info("Main screen", "Yes, it has the menu bar and the dock");
}

static void display_build(){
    sync_live();
    const DisplayChange::Answer ans = DisplayChange::Result();
    if(ans == DisplayChange::REFUSED){ s_said = true; DisplayChange::Settle(); s_st = s_live; }
    if(ans == DisplayChange::APPLIED) DisplayChange::Settle();
    const bool asking = DisplayChange::Left() > 0;
    {   // the question starts on "Keep", for the pointer and for the keys
        static bool was = false;
        if(asking != was){ was = asking; C.focus = asking ? 1 : -1; if(asking){ C.focus_visible = true; C.pop.open = false; } }
    }
    // a change is on its way: a key or a click now would land on whatever is under the question to come
    if(ans == DisplayChange::ASKING && Eventing()){ C.consumed = true; return; }
    // while the question stands nothing else can be pressed or reached with the keys
    if(asking && Eventing()){ question(); return; }
    const int keep_focus = C.focus; const bool keep_ptr = C.pointer_ok;
    if(asking && Drawing()){ C.focus = -1; C.pointer_ok = false; }

    desk();
    const bool staged = s_multi && !cfg_same(s_st, s_live) && ans != DisplayChange::ASKING;
    if(s_multi || s_said){
        Rect r = Wide(s_multi ? 46 : 24, true);
        if(r.w && Drawing()){
            const char* m = s_said ? "The change was not made. Everything is as it was."
                          : ans == DisplayChange::ASKING ? "Changing the screens."
                          : mode_of(s_st) == MODE_MIRROR ? "All screens show the same picture."
                          : mode_of(s_st) == MODE_SINGLE ? "The others stay dark."
                          : "Drag a screen to where it stands on your desk. The main one stays at the top left.";
            SKit::Paragraph(r.x, r.y + (s_multi ? 9 : 9), 12.5f, m, s_said ? T().danger : T().text2, s_multi ? r.w - (staged ? 330 : 150) : r.w, 17, 0, true);
        }
    }
    if(s_multi){
        static const char* const two[3] = { "Show numbers", "Discard", "Apply" };
        static const int kinds[3] = { BTN_SECONDARY, BTN_SECONDARY, BTN_PRIMARY };
        C.y -= 46;                                 // on the line of the sentence, at its right
        int hit = Buttons(two, kinds, staged ? 3 : 1);
        if(hit == 0) DisplayChange::Identify();
        if(hit == 1) s_st = s_live;
        if(hit == 2) request(0, 0, 0);

        Group("Together", mirror_possible() ? nullptr : "Mirroring needs screens of the same resolution.");
        const char* names[3]; int map[3], n = 0, sel = 0;
        names[n] = "Extend"; map[n++] = MODE_JOIN;
        if(mirror_possible()){ names[n] = "Mirror"; map[n++] = MODE_MIRROR; }
        names[n] = "Only one"; map[n++] = MODE_SINGLE;
        for(int i = 0; i < n; i++) if(map[i] == mode_of(s_st)) sel = i;
        if(Segmented("Use the screens to", names, n, &sel)) set_mode(map[sel]);
        if(mode_of(s_st) == MODE_SINGLE){
            const char* dn[OUTPUT_MAX]; int s1 = s_st.primary;
            for(int d = 0; d < s_n; d++) dn[d] = s_d[d].name;
            if(Segmented("Which one", dn, s_n, &s1)){ s_st.primary = s1; s_sel = s1; for(int d = 0; d < s_n; d++) s_st.on[d] = d == s1; s_st.ax[s1] = s_st.ay[s1] = 0; }
        } else if(on_count(s_st) < s_n){
            // a screen that is off is not in the picture: it comes back from here
            for(int d = 0; d < s_n; d++) if(!s_st.on[d]){ PushId(d); char l[40]; StrCpy(l, s_d[d].name, 40); StrApp(l, " is off", 40); if(Button(l, "Turn on")){ set_enabled(d, true); s_sel = d; } PopId(); }
        }
        EndGroup();
    }
    const int d = s_multi && !s_st.on[s_sel] ? s_st.primary : s_sel;
    // the same picture on all of them: there is no choosing one in the picture, so each has its section
    const bool each = s_multi && mode_of(s_st) == MODE_MIRROR;
    for(int k = 0; k < (each ? s_n : 1); k++){
        const int q = each ? k : d;
        Group(s_multi ? s_d[q].name : "Screen");
        screen_rows(q);
        EndGroup();
    }

    Group("Scale", s_multi ? "Text, windows and the pointer, on every screen." : "Text, windows and the pointer.");
    {
        static const char* const names[4] = { "100%", "125%", "150%", "200%" };
        int cur = 0; const int sc = Graphics::GetUIScale();
        for(int i = 0; i < 4; i++) if(iabs(kScales[i] - sc) < iabs(kScales[cur] - sc)) cur = i;
        if(Segmented("Scale", names, 4, &cur)){
            UIConfig::SetInt("display.ui_scale", kScales[cur], true); UIConfig::Save();
            Graphics::RequestUIScale(kScales[cur]);
        }
    }
    EndGroup();

    Group("Night light", "Warmer colours in the evening.");
    {
        bool on = NightLight::IsOn();
        if(Toggle("Night light", &on)) NightLight::Set(on);
        static int held = 0; static bool holding = false;
        int v = holding ? held : NightLight::Strength();
        char b[12]; IntToStr(v, b, 12); StrApp(b, "%", 12);
        if(Slider("Warmth", &v, 10, 100, 1, b)){ held = v; holding = !Committed(); NightLight::SetStrength(v); }
        bool sch = NightLight::ScheduleOn();
        if(Toggle("Every day at set times", &sch)) NightLight::SetSchedule(sch);
        if(sch){
            static int f = 0, t = 0; static bool in = false;
            if(!in){ f = NightLight::FromMinutes(); t = NightLight::ToMinutes(); }
            if(DayRange("On", &f, &t, true)){ in = !Committed(); if(Committed()) NightLight::SetRange(f, t); }
        }
    }
    EndGroup();

    Group("Motion", "A lower limit saves battery. Sync keeps a moving picture from tearing.");
    if(FramePacer::CmdlineHz()){
        char b[40]; IntToStr((int)FramePacer::CmdlineHz(), b, 40); StrApp(b, " Hz, set by a boot option", 40);
        Info("Pictures per second", b);
    } else {
        static char rn[6][24]; static const char* ri[6]; int cur = 0;
        for(int i = 0; i < kRateCount; i++){
            if(kRates[i]){ IntToStr(kRates[i], rn[i], 24); } else { StrCpy(rn[i], "As the screen, ", 24); app_int(rn[i], (int)FramePacer::CapHz(), 24); }
            ri[i] = rn[i]; if(kRates[i] == (int)FramePacer::Mode()) cur = i;
        }
        if(Dropdown("Pictures per second", ri, kRateCount, &cur)) FramePacer::SetMode((uint32_t)kRates[cur]);
    }
    bool vs = UIConfig::Int("display.vsync", 1) != 0;
    if(Toggle("Sync with the screen", &vs)){
        UIConfig::SetInt("display.vsync", vs ? 1 : 0, true); UIConfig::Save();
        DisplayManager::SetVSync(vs ? VSYNC_ON : VSYNC_OFF); FramePacer::ReloadConfig();
    }
    EndGroup();

    if(asking){
        if(Drawing()){ C.focus = keep_focus; C.pointer_ok = keep_ptr; }
        question();
    }
}

// enter keeps, esc goes back, wherever the focus is
static bool display_key(int, int, bool, char key, int){
    if(DisplayChange::Left() <= 0) return false;
    if(key == 27){ DisplayChange::Undo(); return true; }
    if((key == '\n' || key == '\r') && !(C.focus == 0 && C.focus_visible)){ DisplayChange::Keep(); return true; }
    return false;
}

// `extern` forces EXTERNAL linkage on this const definition so the shell's
// `extern const SettingsModule g_display_module;` resolves at link time.
extern const SettingsModule g_display_module = {
    "display", "Display", "", display_on_show, nullptr, display_key, nullptr, display_build
};
// end of file.
