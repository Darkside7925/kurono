// kui_rec.cpp: the list of draw calls behind kui_rec.h
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "kui_rec.h"
#include "../../ui/font.h"

namespace kui {
namespace rec {

bool g_on = false;

namespace {

struct Op {
    PaintFn fn;
    Box b;                 // what it can touch, screen
    Box c;                 // clip pushed inside its layer, screen
    int i[10]; float f[8];
    uint8_t ni, nf, layer; bool flat;
    uint32_t off, n;       // its bytes in the arena
    uint64_t h;            // the call with heights counted from its layer's top line
};
struct Lay { bool on; Box b; int oy; };
struct List {
    Op* op; int n, cap;
    uint8_t* mem; uint32_t used, room;
    Lay lay[MAX_LAYER + 1];
    int w, h;
};
List g_l[2];
int g_new = 0;
int g_cur_layer = 0;
const Box kAll = { -0x20000000, -0x20000000, 0x20000000, 0x20000000 };
Box g_clip = kAll, g_stack[32];
int g_sp = 0;

inline Box cut(const Box& a, const Box& b) {
    Box r = { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 };
    return r;
}
inline bool none(const Box& b) { return b.x1 <= b.x0 || b.y1 <= b.y0; }
inline bool holds(const Box& a, const Box& b) { return a.x0 <= b.x0 && a.y0 <= b.y0 && a.x1 >= b.x1 && a.y1 >= b.y1; }
inline bool meets(const Box& a, const Box& b) { return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1; }
inline Box shift(Box b, int dy) { b.y0 -= dy; b.y1 -= dy; return b; }

inline uint64_t mixh(uint64_t h, uint64_t v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
uint64_t bytesh(uint64_t h, const uint8_t* p, uint32_t n) {
    while (n >= 8) { uint64_t v; memcpy(&v, p, 8); h = mixh(h, v); p += 8; n -= 8; }
    uint64_t v = 0; if (n) memcpy(&v, p, n);
    return mixh(h, v ^ ((uint64_t)n << 56));
}

// where an op can show: its own box, its clip and its layer
inline Box shown(const List& l, const Op& o) {
    Box b = cut(o.b, o.c);
    if (o.layer) b = cut(b, l.lay[o.layer].b);
    Box win = { 0, 0, l.w, l.h };
    return cut(b, win);
}

void add_box(Plan& p, Box b, int w, int h) {
    Box win = { 0, 0, w, h };
    b = cut(b, win);
    if (none(b)) return;
    for (;;) {
        // join with a box that it touches or nearly covers the same place with
        int hit = -1; long best = 0;
        for (int k = 0; k < p.n; k++) {
            const Box& a = p.box[k];
            Box u = { a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
            long ua = (long)(u.x1 - u.x0) * (u.y1 - u.y0);
            long sa = (long)(a.x1 - a.x0) * (a.y1 - a.y0) + (long)(b.x1 - b.x0) * (b.y1 - b.y0);
            long extra = ua - sa;
            if (extra <= sa / 4 + 2000 || p.n >= MAX_BOX) if (hit < 0 || extra < best) { hit = k; best = extra; }
        }
        if (hit < 0) { p.box[p.n++] = b; return; }
        const Box a = p.box[hit];
        b = Box{ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
        p.box[hit] = p.box[--p.n];
    }
}

}  // namespace

Pic::Pic(const uint32_t* src, int w, int h, int st) {
    static uint32_t* tmp;
    h0 = h1 = 0; big = src; stride = st;
    const uint32_t bytes = (uint32_t)w * (uint32_t)h * 4u;
    if (bytes <= 256u * 1024u) {
        kind = 0; n = bytes; stride = w;
        if (st == w) { p = src; return; }
        if (!tmp) tmp = (uint32_t*)malloc(256u * 1024u);
        if (tmp) { for (int j = 0; j < h; j++) memcpy(tmp + (size_t)j * w, src + (size_t)j * st, (size_t)w * 4); p = tmp; return; }
        stride = st;
    }
    uint64_t c = 0;
    for (int j = 0; j < h; j++) c = bytesh(c, (const uint8_t*)(src + (size_t)j * st), (uint32_t)w * 4u);
    kind = 1; p = &big; n = sizeof(big); h0 = (int)(uint32_t)c; h1 = (int)(uint32_t)(c >> 32);
}

int Ops() { return g_l[g_new].n; }
Box ClipNow() { return g_cur_layer ? cut(g_clip, g_l[g_new].lay[g_cur_layer].b) : g_clip; }

void Begin(raster::Target& t, int w, int h) {
    g_new ^= 1;
    List& l = g_l[g_new];
    l.n = 0; l.used = 0; l.w = w; l.h = h;
    memset(l.lay, 0, sizeof(l.lay));
    g_cur_layer = 0; g_clip = kAll; g_sp = 0;
    t.px = nullptr; t.rec = true; t.x0 = 0; t.y0 = 0; t.x1 = w; t.y1 = h;
    g_on = true;
}

void Layer(int id, int x, int y, int w, int h, int oy) {
    if (!g_on || id < 1 || id > MAX_LAYER) return;
    Lay& a = g_l[g_new].lay[id];
    a.on = true; a.b = Box{ x, y, x + w, y + h }; a.oy = oy;
    g_cur_layer = id;
    if (g_sp < 32) g_stack[g_sp] = g_clip;
    g_sp++; g_clip = kAll;
}
void LayerEnd() {
    if (!g_on || !g_cur_layer) return;
    g_cur_layer = 0;
    PopClip();
}
void PushClip(int x, int y, int w, int h) {
    if (!g_on) return;
    if (g_sp < 32) g_stack[g_sp] = g_clip;
    g_sp++;
    g_clip = cut(g_clip, Box{ x, y, x + (w > 0 ? w : 0), y + (h > 0 ? h : 0) });
    if (g_clip.x1 < g_clip.x0) g_clip.x1 = g_clip.x0;
    if (g_clip.y1 < g_clip.y0) g_clip.y1 = g_clip.y0;
}
void PopClip() {
    if (!g_on || g_sp <= 0) return;
    g_sp--;
    if (g_sp < 32) g_clip = g_stack[g_sp];
}

void Custom(PaintFn fn, const Box& b, const int* i, int ni, unsigned my, const float* f, int nf, unsigned mf,
            const void* p, uint32_t n, bool flat) {
    List& l = g_l[g_new];
    if (!g_on) return;
    Op o;
    memset(&o, 0, sizeof(o));
    o.fn = fn; o.b = b; o.c = g_clip; o.layer = (uint8_t)g_cur_layer; o.flat = flat;
    if (none(shown(l, o))) return;
    int oy = g_cur_layer ? l.lay[g_cur_layer].oy : 0;
    o.ni = (uint8_t)(ni > 10 ? 10 : ni); o.nf = (uint8_t)(nf > 8 ? 8 : nf);
    uint64_t h = mixh((uint64_t)(uintptr_t)fn, (uint64_t)(g_cur_layer * 4 + (flat ? 1 : 0)));
    for (int k = 0; k < o.ni; k++) { o.i[k] = i[k]; h = mixh(h, (uint32_t)((my >> k) & 1 ? i[k] - oy : i[k])); }
    for (int k = 0; k < o.nf; k++) {
        o.f[k] = f[k];
        float v = (mf >> k) & 1 ? f[k] - (float)oy : f[k];
        uint32_t u; memcpy(&u, &v, 4); h = mixh(h, u);
    }
    const bool open = g_clip.x0 == kAll.x0 && g_clip.x1 == kAll.x1 && g_clip.y0 == kAll.y0 && g_clip.y1 == kAll.y1;
    if (!open) { h = mixh(h, ((uint64_t)(uint32_t)g_clip.x0 << 32) | (uint32_t)g_clip.x1); h = mixh(h, ((uint64_t)(uint32_t)(g_clip.y0 - oy) << 32) | (uint32_t)(g_clip.y1 - oy)); }
    if (n) {
        if (l.used + n + 16 > l.room) {
            uint32_t want = (l.used + n + 16) * 2; if (want < 65536) want = 65536;
            uint8_t* m = (uint8_t*)realloc(l.mem, want);
            if (!m) return;
            l.mem = m; l.room = want;
        }
        memcpy(l.mem + l.used, p, n);
        h = bytesh(h, (const uint8_t*)p, n);
        o.off = l.used; o.n = n; l.used += (n + 15) & ~15u;
    }
    o.h = h;
    if (l.n >= l.cap) {
        int want = l.cap ? l.cap * 2 : 512;
        Op* m = (Op*)realloc(l.op, sizeof(Op) * (size_t)want);
        if (!m) return;
        l.op = m; l.cap = want;
    }
    l.op[l.n++] = o;
}

void End(Plan& p, bool full) {
    g_on = false;
    p.n = p.nm = 0; p.full = false;
    List& N = g_l[g_new]; List& P = g_l[g_new ^ 1];
    Box win = { 0, 0, N.w, N.h };
    if (full || P.w != N.w || P.h != N.h || !P.n) { p.full = true; p.box[0] = win; p.n = 1; return; }
    // which layers moved, and can be moved: same place, less than their height, over one flat colour
    int dy[MAX_LAYER + 1] = {0}; bool whole[MAX_LAYER + 1] = {false};
    for (int a = 1; a <= MAX_LAYER; a++) {
        const Lay &q = P.lay[a], &r = N.lay[a];
        if (!q.on && !r.on) continue;
        if (q.on != r.on || memcmp(&q.b, &r.b, sizeof(Box))) { whole[a] = true; add_box(p, q.on ? q.b : r.b, N.w, N.h); add_box(p, r.on ? r.b : q.b, N.w, N.h); continue; }
        dy[a] = q.oy - r.oy;
        if (!dy[a]) continue;
        Box lb = cut(r.b, win);
        int ad = dy[a] < 0 ? -dy[a] : dy[a];
        bool flat[2] = { false, false };
        for (int s = 0; s < 2; s++) {
            const List& L = s ? N : P;
            for (int k = 0; k < L.n; k++) if (!L.op[k].layer && L.op[k].flat && holds(shown(L, L.op[k]), lb)) { flat[s] = true; break; }
        }
        if (ad >= lb.y1 - lb.y0 || !flat[0] || !flat[1]) { whole[a] = true; add_box(p, lb, N.w, N.h); continue; }
        // only the columns something was drawn in move
        int x0 = lb.x1, x1 = lb.x0;
        for (int s = 0; s < 2; s++) {
            const List& L = s ? N : P;
            for (int k = 0; k < L.n; k++) if (L.op[k].layer == a) { Box b = shown(L, L.op[k]); if (b.x0 < x0) x0 = b.x0; if (b.x1 > x1) x1 = b.x1; }
        }
        if (x1 <= x0) continue;
        Box mb = { x0, lb.y0, x1, lb.y1 };
        p.mv[p.nm].b = mb; p.mv[p.nm].dy = dy[a]; p.nm++;
        Box strip = mb;
        if (dy[a] > 0) strip.y0 = mb.y1 - ad; else strip.y1 = mb.y0 + ad;
        add_box(p, strip, N.w, N.h);
        // what does not scroll but lies over the layer was carried along, and is missing at its own place
        for (int s = 0; s < 2; s++) {
            const List& L = s ? N : P;
            for (int k = 0; k < L.n; k++) {
                const Op& o = L.op[k];
                if (o.layer == a) continue;
                Box b = shown(L, o);
                if (o.flat && !o.layer && holds(b, lb)) continue;
                b = cut(b, mb);
                if (none(b)) continue;
                add_box(p, b, N.w, N.h);
                if (!s) add_box(p, cut(shift(b, dy[a]), mb), N.w, N.h);
            }
        }
    }
    // walk both lists: the calls that are in both, in the same order, need no work
    int i = 0, j = 0;
    while (i < P.n || j < N.n) {
        if (i < P.n && j < N.n && P.op[i].h == N.op[j].h) { i++; j++; continue; }
        int si = 0, sj = 0;
        if (i < P.n && j < N.n) {
            si = sj = 1;
            for (int k = 1; k <= 96; k++) {
                if (i + k < P.n && P.op[i + k].h == N.op[j].h) { si = k; sj = 0; break; }
                if (j + k < N.n && N.op[j + k].h == P.op[i].h) { si = 0; sj = k; break; }
            }
        } else if (i < P.n) si = 1;
        else sj = 1;
        for (; si > 0; si--, i++) {
            const Op& o = P.op[i];
            if (whole[o.layer]) continue;
            Box b = shown(P, o);
            if (o.layer && dy[o.layer]) b = cut(shift(b, dy[o.layer]), P.lay[o.layer].b);
            add_box(p, b, N.w, N.h);
        }
        for (; sj > 0; sj--, j++) if (!whole[N.op[j].layer]) add_box(p, shown(N, N.op[j]), N.w, N.h);
    }
}

void Paint(raster::Target& t, const Box& box) {
    List& l = g_l[g_new];
    // nothing under the last flat fill that covers the whole box can be seen
    int from = 0;
    for (int k = l.n - 1; k > 0; k--) if (l.op[k].flat && holds(shown(l, l.op[k]), box)) { from = k; break; }
    raster::Target save = t;
    t.rec = false;
    for (int k = from; k < l.n; k++) {
        const Op& o = l.op[k];
        Box b = cut(shown(l, o), box);
        if (none(b)) continue;
        // the clip is the box and the op's own clips, never the op's box: a painter may round its edges
        Box c = cut(o.c, box);
        if (o.layer) c = cut(c, l.lay[o.layer].b);
        t.x0 = c.x0 < 0 ? 0 : c.x0; t.y0 = c.y0 < 0 ? 0 : c.y0; t.x1 = c.x1 > l.w ? l.w : c.x1; t.y1 = c.y1 > l.h ? l.h : c.y1;
        o.fn(t, o.i, o.f, o.n ? l.mem + o.off : nullptr);
    }
    t = save;
}

int Damage(const Plan& p, Box out[4]) {
    Box b[MAX_BOX + MAX_LAYER]; int n = 0;
    for (int k = 0; k < p.nm; k++) b[n++] = p.mv[k].b;
    for (int k = 0; k < p.n; k++) {
        bool in = false;
        for (int j = 0; j < p.nm && !in; j++) in = holds(p.mv[j].b, p.box[k]);
        if (!in) b[n++] = p.box[k];
    }
    while (n > 4) {
        int bi = 0, bj = 1; long best = -1;
        for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) {
            Box u = { b[i].x0 < b[j].x0 ? b[i].x0 : b[j].x0, b[i].y0 < b[j].y0 ? b[i].y0 : b[j].y0, b[i].x1 > b[j].x1 ? b[i].x1 : b[j].x1, b[i].y1 > b[j].y1 ? b[i].y1 : b[j].y1 };
            long e = (long)(u.x1 - u.x0) * (u.y1 - u.y0) - (long)(b[i].x1 - b[i].x0) * (b[i].y1 - b[i].y0) - (long)(b[j].x1 - b[j].x0) * (b[j].y1 - b[j].y0);
            if (best == -1 || e < best) { best = e; bi = i; bj = j; if (best == -1) best = 0; }
        }
        Box u = { b[bi].x0 < b[bj].x0 ? b[bi].x0 : b[bj].x0, b[bi].y0 < b[bj].y0 ? b[bi].y0 : b[bj].y0, b[bi].x1 > b[bj].x1 ? b[bi].x1 : b[bj].x1, b[bi].y1 > b[bj].y1 ? b[bi].y1 : b[bj].y1 };
        b[bi] = u; b[bj] = b[--n];
    }
    for (int k = 0; k < n; k++) out[k] = b[k];
    return n;
}

// kurono.kui.reccheck=1: paint the whole list somewhere else and compare
bool Check(const uint32_t* px, int pitch, int w, int h) {
    static uint32_t* full; static size_t cap;
    size_t need = (size_t)w * (size_t)h;
    if (cap < need) { free(full); full = (uint32_t*)malloc(need * 4); cap = full ? need : 0; }
    if (!full) return true;
    raster::Target t; memset(&t, 0, sizeof(t));
    t.px = full; t.pitch = w; t.w = w; t.h = h; t.x1 = w; t.y1 = h;
    Box win = { 0, 0, w, h };
    Paint(t, win);
    int x0 = w, y0 = h, x1 = 0, y1 = 0, n = 0, big = 0;
    for (int y = 0; y < h; y++) {
        const uint32_t *a = px + (size_t)y * pitch, *b = full + (size_t)y * w;
        if (!memcmp(a, b, (size_t)w * 4)) continue;
        for (int x = 0; x < w; x++) if ((a[x] ^ b[x]) & 0xFFFFFFu) {
            n++;
            for (int s = 0; s < 24; s += 8) { int d = (int)((a[x] >> s) & 255) - (int)((b[x] >> s) & 255); if (d < 0) d = -d; if (d > big) big = d; }
            if (x < x0) x0 = x;
            if (y < y0) y0 = y;
            if (x >= x1) x1 = x + 1;
            y1 = y + 1;
        }
    }
    if (n) { static int said; if (said++ < 40) fprintf(stderr, "[kuirec] WRONG %d pixels, most by %d, in %d,%d..%d,%d\n", n, big, x0, y0, x1, y1); }
    return n == 0;
}

}  // namespace rec
}  // namespace kui

// end of file.
