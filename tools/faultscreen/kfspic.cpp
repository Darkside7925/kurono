// kfspic IN.JPG OUT [COUNT COLS] : reads a baseline jpeg, writes it in the player's own picture code
// (src/faultscreen/pic.h) after 8 bytes: width, height, channels, 0. COUNT pictures of a strip,
// COLS in a row, are put one below the other first. checks it by reading it
// back. build side only.
#include "jpeg.h"
#include "../../src/faultscreen/pic.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
typedef std::vector<uint8_t> Bytes;
struct Writer {
    Bytes o; uint64_t v = 0; uint32_t n = 0;
    void put(uint32_t x, uint32_t k) { for (int i = (int)k - 1; i >= 0; i--) { v = v << 1 | ((x >> i) & 1); if (++n == 8) { o.push_back((uint8_t)v); v = 0; n = 0; } } }
    void zeros(uint32_t z) { for (uint32_t i = 0; i < z; i++) put(0, 1); if (z < FS_LONG) put(1, 1); }
    void end() { while (n) put(0, 1); }
};
// near: how far green, and the difference of red and blue to it, may be off: 0 or 1. p becomes
// what the player will see: every guess is made from that, so nothing adds up.
static Bytes code(Bytes& p, const Bytes& was, uint32_t w, uint32_t h, uint32_t ch, uint32_t one, int near) {
    Writer b; FsCtx c[2][3][8]; const int step = 2 * near + 1;
    b.o.push_back((uint8_t)step);
    for (auto& m : c) for (auto& q : m) for (auto& x : q) { x.a = 16; x.n = 4; }
    auto of = [&](const Bytes& p, uint32_t x, uint32_t y, uint32_t k) -> int { const uint8_t* q = &p[((size_t)y * w + x) * ch]; const uint32_t at = ch == 1 ? 0 : k == 0 ? 1 : k == 1 ? 0 : 2; return k ? (uint8_t)(q[at] - q[1]) : q[at]; };
    auto plane = [&](uint32_t x, uint32_t y, uint32_t k) { return of(p, x, y, k); };
    std::vector<int> up(w), base(w), green(w), want(w), goal(w);
    for (uint32_t y = 0; y < h; y++) for (uint32_t k = 0; k < ch; k++) {
        const uint32_t at = ch == 1 ? 0 : k == 0 ? 1 : k == 1 ? 0 : 2;
        int since = 0; bool have = false;
        // what the row is told against: the one above, and for a change the picture before
        auto rows = [&](int m) {
            have = y && (!m || y % one);
            for (uint32_t x = 0; x < w; x++) {
                want[x] = was[((size_t)y * w + x) * ch + at]; green[x] = k ? p[((size_t)y * w + x) * ch + 1] : 0;
                base[x] = m ? plane(x, y - one, k) - 128 : 0; goal[x] = of(was, x, y, k) - base[x];
                if (have) up[x] = m ? (uint8_t)(plane(x, y - 1, k) - plane(x, y - 1 - one, k) + 128) : plane(x, y - 1, k);
            }
        };
        auto shown = [&](uint32_t x, int v) { return (uint8_t)(v + base[x] + green[x]); };
        auto close = [&](uint32_t x, int v) { return std::abs((int)(int8_t)(v - goal[x])) <= near && std::abs((int)shown(x, v) - want[x]) <= (k ? 2 * near : near); };
        // the smallest number of steps from a guess that comes close enough
        auto steps = [&](uint32_t x, int guess) {
            const int d = (int8_t)(goal[x] - guess), q = (d + (d < 0 ? -near : near)) / step;
            for (int t : { 0, d < 0 ? 1 : -1, d < 0 ? -1 : 1, -2, 2 }) if (close(x, guess + (q + t) * step)) return q + t;
            // next to black or white that would run over the end: the other way, a little further off
            int best = q, far = 999;
            for (int t = -2; t <= 2; t++) { const int f = std::abs((int)shown(x, guess + (q + t) * step) - want[x]); if (f < far) { far = f; best = q + t; } }
            return best;
        };
        if (one && y >= one) {
            double cost[2];
            for (int m = 0; m < 2; m++) {
                rows(m); double bits = 0; int l = have ? up[0] : m ? 128 : 0, ul = l;
                for (uint32_t x = 0; x < w; x++) {
                    int u = have ? up[x] : l; if (!have) ul = l;
                    if (!fs_grad(l, u, ul, near) && close(x, l)) bits += .05;
                    else { int g = fs_med(l, u, ul), q = steps(x, g); bits += q ? 1.5 + 2 * std::log2(1 + std::abs(q)) : 1; l = (uint8_t)(g + q * step); }
                    ul = u;
                }
                cost[m] = bits;
            }
            since = cost[1] < cost[0]; b.put((uint32_t)since, 1);
        }
        rows(since);
        int l = have ? up[0] : since ? 128 : 0, ul = l;
        for (uint32_t x = 0; x < w; x++) {
            int u = have ? up[x] : l;
            if (!have) ul = l;
            uint32_t e = fs_grad(l, u, ul, near);
            if (!e) {
                uint32_t run = 0; while (x + run < w && close(x + run, l)) run++;
                uint32_t z = 31 - (uint32_t)__builtin_clz(run + 1);
                b.zeros(z); b.put((run + 1) & ((1u << z) - 1), z);
                for (; run; run--, x++) p[((size_t)y * w + x) * ch + at] = shown(x, l);
                if (x >= w) break;
                u = have ? up[x] : l; ul = have ? (x ? up[x - 1] : u) : l; e = fs_grad(l, u, ul, near);
            }
            FsCtx& q = c[since][k][e]; uint32_t r = fs_rice(q);
            const int g = fs_med(l, u, ul), d = steps(x, g); uint32_t v = d < 0 ? (uint32_t)(-2 * d - 1) : (uint32_t)(2 * d);
            if ((v >> r) >= FS_LONG) { b.zeros(FS_LONG); b.put(v, 8); } else { b.zeros(v >> r); b.put(v & ((1u << r) - 1), r); }
            fs_learn(q, v); l = (uint8_t)(g + d * step); ul = u;
            p[((size_t)y * w + x) * ch + at] = shown(x, l);
        }
    }
    b.end(); return b.o;
}
int main(int argc, char** argv) {
    if (argc != 3 && argc != 5) { fprintf(stderr, "kfspic IN.JPG OUT [COUNT COLS]\n"); return 2; }
    Bytes in; FILE* f = fopen(argv[1], "rb"); if (!f) { perror(argv[1]); return 1; }
    for (int c; (c = fgetc(f)) != EOF; ) in.push_back((uint8_t)c);
    fclose(f);
    uint32_t w, h, ch, room = fs_jpeg_room(in.data(), (uint32_t)in.size(), &w, &h, &ch);
    static FsJpeg j; Bytes tmp(room), px((size_t)w * h * ch * (room ? 1 : 0));
    if (!room || !fs_jpeg(&j, in.data(), (uint32_t)in.size(), tmp.data(), px.data())) { fprintf(stderr, "%s: not a jpeg this can read (baseline, grey or 4:2:0)\n", argv[1]); return 1; }
    const uint32_t W = w, H = h; uint32_t one = 0;
    if (argc == 5) {
        const uint32_t n = (uint32_t)atoi(argv[3]), cols = (uint32_t)atoi(argv[4]), down = (n + cols - 1) / cols;
        if (!n || !cols || w % cols || h % down) { fprintf(stderr, "%s: does not hold %u pictures, %u in a row\n", argv[1], n, cols); return 1; }
        w /= cols; one = h / down; h = one * n; Bytes t((size_t)w * h * ch);
        for (uint32_t i = 0; i < n; i++) for (uint32_t y = 0; y < one; y++) memcpy(&t[((size_t)i * one + y) * w * ch], &px[(((size_t)(i / cols) * one + y) * W + (i % cols) * w) * ch], (size_t)w * ch);
        px.swap(t); if (n == 1) one = 0;
    }
    const Bytes was = px; const int near = one ? 1 : 0;     // moving pictures may be off by one, still ones not at all
    Bytes o = code(px, was, w, h, ch, one, near), back(px.size());
    int most = 0; for (size_t i = 0; i < px.size(); i++) most = std::max(most, std::abs((int)px[i] - (int)was[i]));
    if (most > 4 * near) { fprintf(stderr, "%s: a value is off by %d\n", argv[1], most); return 1; }
    if (!fs_unpack(o.data(), (uint32_t)o.size(), back.data(), w, h, ch, one) || back != px) { fprintf(stderr, "%s: comes back different\n", argv[1]); return 1; }
    const uint8_t head[8] = { (uint8_t)W, (uint8_t)(W >> 8), (uint8_t)H, (uint8_t)(H >> 8), (uint8_t)ch, 0, 0, 0 };
    f = fopen(argv[2], "wb"); if (!f) { perror(argv[2]); return 1; }
    fwrite(head, 1, 8, f); fwrite(o.data(), 1, o.size(), f); return fclose(f) != 0;
}
