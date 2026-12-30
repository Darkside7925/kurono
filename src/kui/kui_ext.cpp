// kui_ext.cpp: the store's drawing additions to libkurono-ui, built into both backends
// gradients with alpha at both ends, scaled images with anti-aliased rounded corners (area-average downscale),
// letter-spaced text, and the pixel-only parts of kui_image.h (Image alloc, Resize, average / dominant colour).
// integer arithmetic only, so it behaves the same in the kernel and in ring 3. no heap use in the draw path.
#include "kui_internal.h"
#if defined(KUI_BACKEND_WAYLAND)
#include "ring3/kui_rec.h"
#endif
#include "kui_image.h"

namespace kui {

namespace {

inline int div255(int x) { return (x + 128 + ((x + 128) >> 8)) >> 8; }

const uint8_t kBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

const int kMaxR = 64;

// coverage 0..16 of each pixel of an r x r corner (outer corner at 0,0), 4x4 supersampled
void corner_mask(int r, uint8_t* m) {
    for (int j = 0; j < r; j++)
        for (int i = 0; i < r; i++) {
            int n = 0;
            for (int b = 0; b < 4; b++) {
                int dy = 4 * j + 2 * b + 1 - 4 * r;
                for (int a = 0; a < 4; a++) {
                    int dx = 4 * i + 2 * a + 1 - 4 * r;
                    if (dx * dx + dy * dy <= 16 * r * r) n++;
                }
            }
            m[j * r + i] = (uint8_t)n;
        }
}

inline int clampr(int r, int w, int h) {
    if (r < 0) r = 0;
    if (r > kMaxR) r = kMaxR;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    return r;
}

// premultiplied pixel over dst, A = alpha 0..255, P* premultiplied channels
inline uint32_t over(uint32_t d, int A, int pr, int pg, int pb) {
    int inv = 255 - A;
    int r = pr + div255((int)((d >> 16) & 0xFF) * inv);
    int g = pg + div255((int)((d >> 8) & 0xFF) * inv);
    int b = pb + div255((int)(d & 0xFF) * inv);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

struct Prem { int a, r, g, b; };

inline Prem premul(uint32_t c) {
    Prem p;
    p.a = (int)(c >> 24);
    p.r = div255((int)((c >> 16) & 0xFF) * p.a);
    p.g = div255((int)((c >> 8) & 0xFF) * p.a);
    p.b = div255((int)(c & 0xFF) * p.a);
    return p;
}

void gradient(Canvas::Impl& ci, int x, int y, int w, int h, uint32_t c0, uint32_t c1, int r, bool vert) {
    raster::Target& t = ci.t;
#if defined(KUI_BACKEND_WAYLAND)
    if (t.rec) {
        const int i[] = { ci.ox + x, ci.oy + y, w, h, (int)c0, (int)c1, r, vert ? 1 : 0 };
        rec::Custom([](raster::Target& t, const int* i, const float*, const void*) { Canvas::Impl ci; ci.t = t; ci.ox = ci.oy = 0; ci.sp = 0; gradient(ci, i[0], i[1], i[2], i[3], (uint32_t)i[4], (uint32_t)i[5], i[6], i[7] != 0); },
                    rec::Box{ i[0], i[1], i[0] + w, i[1] + h }, i, 8, 2, nullptr, 0, 0, nullptr, 0);
        return;
    }
#endif
    if (!t.px || w <= 0 || h <= 0) return;
    int X = ci.ox + x, Y = ci.oy + y;
    r = clampr(r, w, h);
    uint8_t mask[kMaxR * kMaxR];
    if (r > 0) corner_mask(r, mask);
    Prem p0 = premul(c0), p1 = premul(c1);
    int jy0 = t.y0 - Y > 0 ? t.y0 - Y : 0, jy1 = t.y1 - Y < h ? t.y1 - Y : h;
    int ix0 = t.x0 - X > 0 ? t.x0 - X : 0, ix1 = t.x1 - X < w ? t.x1 - X : w;
    for (int j = jy0; j < jy1; j++) {
        int py = Y + j;
        uint32_t* row = t.px + (size_t)py * t.pitch + X;
        int wt = vert ? (int)(((int64_t)(2 * j + 1) * 32768) / h) : 0;
        int cj = j < r ? j : (j >= h - r ? h - 1 - j : -1);
        for (int i = ix0; i < ix1; i++) {
            if (!vert) wt = (int)(((int64_t)(2 * i + 1) * 32768) / w);
            int th = kBayer[((X + i) & 3) | (((py) & 3) << 2)] * 16 + 8;
            int A  = ((p0.a << 8) + (((p1.a - p0.a) * wt) >> 8) + th) >> 8;
            if (A <= 0) continue;
            int R  = ((p0.r << 8) + (((p1.r - p0.r) * wt) >> 8) + th) >> 8;
            int G  = ((p0.g << 8) + (((p1.g - p0.g) * wt) >> 8) + th) >> 8;
            int B  = ((p0.b << 8) + (((p1.b - p0.b) * wt) >> 8) + th) >> 8;
            if (A > 255) A = 255;
            if (R > A) R = A;
            if (G > A) G = A;
            if (B > A) B = A;
            if (r > 0 && cj >= 0) {
                int ci_ = i < r ? i : (i >= w - r ? w - 1 - i : -1);
                if (ci_ >= 0) {
                    int cov = mask[cj * r + ci_];
                    if (cov == 0) continue;
                    if (cov < 16) { A = A * cov >> 4; R = R * cov >> 4; G = G * cov >> 4; B = B * cov >> 4; }
                }
            }
            if (A >= 255) row[i] = 0xFF000000u | ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
            else if (A > 0) row[i] = over(row[i], A, R, G, B);
        }
    }
}

// image sampling: shared by Canvas::BlitScaledRounded and img::Resize

struct View {
    const uint32_t* px;
    int stride, sw, sh;
    uint32_t x0, y0;      // 16.16 origin of the sampled region
    uint32_t sx, sy;      // 16.16 source pixels per destination pixel
    bool box;
};

// the (dst i, j) pixel as premultiplied channels
inline void sample(const View& v, int i, int j, Prem* o) {
    if (v.box) {
        uint32_t fx0 = v.x0 + (uint32_t)i * v.sx, fy0 = v.y0 + (uint32_t)j * v.sy;
        int xa = (int)(fx0 >> 16), xb = (int)((fx0 + v.sx + 0xFFFFu) >> 16);
        int ya = (int)(fy0 >> 16), yb = (int)((fy0 + v.sy + 0xFFFFu) >> 16);
        if (xa > v.sw - 1) xa = v.sw - 1;
        if (ya > v.sh - 1) ya = v.sh - 1;
        if (xb > v.sw) xb = v.sw;
        if (yb > v.sh) yb = v.sh;
        if (xb <= xa) xb = xa + 1;
        if (yb <= ya) yb = ya + 1;
        uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
        for (int yy = ya; yy < yb; yy++) {
            const uint32_t* row = v.px + (size_t)yy * v.stride;
            for (int xx = xa; xx < xb; xx++) {
                uint32_t c = row[xx];
                uint32_t a = c >> 24;
                sa += a;
                sr += ((c >> 16) & 0xFF) * a;
                sg += ((c >> 8) & 0xFF) * a;
                sb += (c & 0xFF) * a;
            }
        }
        uint32_t n = (uint32_t)((xb - xa) * (yb - ya));
        o->a = (int)((sa + n / 2) / n);
        o->r = (int)((sr + 127u * n) / (255u * n));
        o->g = (int)((sg + 127u * n) / (255u * n));
        o->b = (int)((sb + 127u * n) / (255u * n));
        return;
    }
    // bilinear, pixel centres
    int64_t fx = (int64_t)v.x0 + (int64_t)i * v.sx + (v.sx >> 1) - 32768;
    int64_t fy = (int64_t)v.y0 + (int64_t)j * v.sy + (v.sy >> 1) - 32768;
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    int x0 = (int)(fx >> 16), y0 = (int)(fy >> 16);
    int wx = (int)((fx >> 8) & 0xFF), wy = (int)((fy >> 8) & 0xFF);
    if (x0 > v.sw - 1) { x0 = v.sw - 1; wx = 0; }
    if (y0 > v.sh - 1) { y0 = v.sh - 1; wy = 0; }
    int x1 = x0 + 1 < v.sw ? x0 + 1 : x0, y1 = y0 + 1 < v.sh ? y0 + 1 : y0;
    const uint32_t* r0 = v.px + (size_t)y0 * v.stride;
    const uint32_t* r1 = v.px + (size_t)y1 * v.stride;
    Prem t00 = premul(r0[x0]), t10 = premul(r0[x1]), t01 = premul(r1[x0]), t11 = premul(r1[x1]);
    int w00 = (256 - wx) * (256 - wy), w10 = wx * (256 - wy), w01 = (256 - wx) * wy, w11 = wx * wy;
    o->a = (t00.a * w00 + t10.a * w10 + t01.a * w01 + t11.a * w11 + 32768) >> 16;
    o->r = (t00.r * w00 + t10.r * w10 + t01.r * w01 + t11.r * w11 + 32768) >> 16;
    o->g = (t00.g * w00 + t10.g * w10 + t01.g * w01 + t11.g * w11 + 32768) >> 16;
    o->b = (t00.b * w00 + t10.b * w10 + t01.b * w01 + t11.b * w11 + 32768) >> 16;
}

// view of src for a dw x dh destination; cover crops the middle to keep the aspect
bool make_view(View* v, const uint32_t* src, int w, int h, int stride, int dw, int dh, bool cover) {
    if (!src || w <= 0 || h <= 0 || stride < w || dw <= 0 || dh <= 0 || dw > 16384 || dh > 16384) return false;
    if (w > 16384 || h > 16384) return false;
    v->px = src; v->stride = stride; v->sw = w; v->sh = h;
    int64_t rw = (int64_t)w << 16, rh = (int64_t)h << 16;   // sampled region in 16.16
    int64_t ox = 0, oy = 0;
    if (cover) {
        if ((int64_t)w * dh > (int64_t)h * dw) {            // source is wider than dst: crop the sides
            int64_t nw = ((int64_t)h * dw << 16) / dh;
            ox = (rw - nw) / 2; rw = nw;
        } else {                                             // taller: crop top and bottom
            int64_t nh = ((int64_t)w * dh << 16) / dw;
            oy = (rh - nh) / 2; rh = nh;
        }
    }
    v->x0 = (uint32_t)ox; v->y0 = (uint32_t)oy;
    v->sx = (uint32_t)(rw / dw); v->sy = (uint32_t)(rh / dh);
    if (v->sx == 0) v->sx = 1;
    if (v->sy == 0) v->sy = 1;
    v->box = v->sx > 98304u || v->sy > 98304u;
    return true;
}

}  // namespace

// Canvas additions

void Canvas::GradientV(int x, int y, int w, int h, Color top, Color bottom, int radius) {
    gradient(*impl_, x, y, w, h, top, bottom, radius, true);
}
void Canvas::GradientH(int x, int y, int w, int h, Color left, Color right, int radius) {
    gradient(*impl_, x, y, w, h, left, right, radius, false);
}

void Canvas::BlitScaledRounded(const Rect& d, const uint32_t* src, int w, int h, int stride, int radius, bool cover) {
    Impl& ci = *impl_;
    raster::Target& t = ci.t;
#if defined(KUI_BACKEND_WAYLAND)
    if (t.rec) {
        if (!src || w <= 0 || h <= 0) return;
        rec::Pic q(src, w, h, stride);
        const int i[] = { ci.ox + d.x, ci.oy + d.y, d.w, d.h, (w << 16) | (h & 0xFFFF), q.stride, (radius << 1) | (cover ? 1 : 0), q.kind, q.h0, q.h1 };
        rec::Custom([](raster::Target& t, const int* i, const float*, const void* p) {
            Canvas::Impl ci; ci.t = t; ci.ox = ci.oy = 0; ci.sp = 0; Canvas c(&ci);
            c.BlitScaledRounded(Rect{ i[0], i[1], i[2], i[3] }, rec::Pic::Get(p, i[7]), i[4] >> 16, i[4] & 0xFFFF, i[5], i[6] >> 1, (i[6] & 1) != 0); },
            rec::Box{ i[0], i[1], i[0] + d.w, i[1] + d.h }, i, 10, 2, nullptr, 0, 0, q.p, q.n);
        return;
    }
#endif
    if (!t.px) return;
    View v;
    if (!make_view(&v, src, w, h, stride, d.w, d.h, cover)) return;
    int X = ci.ox + d.x, Y = ci.oy + d.y;
    int r = clampr(radius, d.w, d.h);
    uint8_t mask[kMaxR * kMaxR];
    if (r > 0) corner_mask(r, mask);
    int jy0 = t.y0 - Y > 0 ? t.y0 - Y : 0, jy1 = t.y1 - Y < d.h ? t.y1 - Y : d.h;
    int ix0 = t.x0 - X > 0 ? t.x0 - X : 0, ix1 = t.x1 - X < d.w ? t.x1 - X : d.w;
    for (int j = jy0; j < jy1; j++) {
        uint32_t* row = t.px + (size_t)(Y + j) * t.pitch + X;
        int cj = j < r ? j : (j >= d.h - r ? d.h - 1 - j : -1);
        for (int i = ix0; i < ix1; i++) {
            int cov = 16;
            if (r > 0 && cj >= 0) {
                int cc = i < r ? i : (i >= d.w - r ? d.w - 1 - i : -1);
                if (cc >= 0) { cov = mask[cj * r + cc]; if (!cov) continue; }
            }
            Prem p;
            sample(v, i, j, &p);
            if (cov < 16) { p.a = p.a * cov >> 4; p.r = p.r * cov >> 4; p.g = p.g * cov >> 4; p.b = p.b * cov >> 4; }
            if (p.a >= 255) row[i] = 0xFF000000u | ((uint32_t)p.r << 16) | ((uint32_t)p.g << 8) | (uint32_t)p.b;
            else if (p.a > 0) row[i] = over(row[i], p.a, p.r, p.g, p.b);
        }
    }
}

int Canvas::TextTracked(int x, int y, Face f, float px, const char* s, Color c, float tracking) {
    if (!s) return 0;
    float pen = (float)x;
    while (*s) {
        unsigned char b = (unsigned char)*s;
        int len = b < 0x80 ? 1 : b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
        char g[5];
        int k = 0;
        while (k < len && s[k]) { g[k] = s[k]; k++; }
        g[k] = 0;
        int ix = (int)(pen + 0.5f);
        int adv = Text(ix, y, f, px, g, c);
        pen += (float)adv + tracking;
        s += k;
    }
    return (int)(pen + 0.5f) - x;
}

// kui::img: the pixel-only half

namespace img {

const Limits kDefaultLimits = { 16u << 20, 8192, 16 << 20 };

void Free(Image* im) {
    if (!im) return;
    if (im->px) kui::Free(im->px);
    im->px = nullptr; im->w = 0; im->h = 0;
}

bool Alloc(Image* im, int w, int h) {
    if (!im) return false;
    im->px = nullptr; im->w = 0; im->h = 0;
    if (w <= 0 || h <= 0 || w > kDefaultLimits.max_side || h > kDefaultLimits.max_side) return false;
    if ((int64_t)w * h > kDefaultLimits.max_pixels) return false;
    size_t n = (size_t)w * (size_t)h * 4u;
    uint32_t* p = (uint32_t*)kui::Alloc(n);
    if (!p) return false;
    __builtin_memset(p, 0, n);
    im->px = p; im->w = w; im->h = h;
    return true;
}

bool Resize(const Image& src, int w, int h, Image* out) {
    if (!out || !src.px) return false;
    View v;
    if (!make_view(&v, src.px, src.w, src.h, src.w, w, h, false)) return false;
    Image o;
    if (!Alloc(&o, w, h)) return false;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            Prem p;
            sample(v, i, j, &p);
            uint32_t px;
            if (p.a <= 0) px = 0;
            else if (p.a >= 255) px = 0xFF000000u | ((uint32_t)p.r << 16) | ((uint32_t)p.g << 8) | (uint32_t)p.b;
            else {
                int r = (p.r * 255 + p.a / 2) / p.a, g = (p.g * 255 + p.a / 2) / p.a, b = (p.b * 255 + p.a / 2) / p.a;
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
                px = ((uint32_t)p.a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
            o.px[(size_t)j * w + i] = px;
        }
    *out = o;
    return true;
}

uint32_t AverageColor(const Image& im) {
    if (!im.px || im.w <= 0 || im.h <= 0) return 0xFF808080u;
    int sx = (im.w + 63) / 64, sy = (im.h + 63) / 64;
    uint64_t sa = 0, sr = 0, sg = 0, sb = 0;
    for (int y = sy / 2; y < im.h; y += sy) {
        const uint32_t* row = im.px + (size_t)y * im.w;
        for (int x = sx / 2; x < im.w; x += sx) {
            uint32_t c = row[x];
            uint32_t a = c >> 24;
            sa += a; sr += ((c >> 16) & 0xFF) * a; sg += ((c >> 8) & 0xFF) * a; sb += (c & 0xFF) * a;
        }
    }
    if (!sa) return 0xFF808080u;
    return 0xFF000000u | ((uint32_t)(sr / sa) << 16) | ((uint32_t)(sg / sa) << 8) | (uint32_t)(sb / sa);
}

uint32_t DominantColor(const Image& im) {
    if (!im.px || im.w <= 0 || im.h <= 0) return 0xFF808080u;
    uint32_t cnt[512], sr[512], sg[512], sb[512], ss[512];
    for (int i = 0; i < 512; i++) cnt[i] = sr[i] = sg[i] = sb[i] = ss[i] = 0;
    int sx = (im.w + 63) / 64, sy = (im.h + 63) / 64;
    uint32_t total = 0;
    for (int y = sy / 2; y < im.h; y += sy) {
        const uint32_t* row = im.px + (size_t)y * im.w;
        for (int x = sx / 2; x < im.w; x += sx) {
            uint32_t c = row[x];
            if ((c >> 24) < 128) continue;
            int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
            int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
            int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
            if (mx < 28 || mn > 232) continue;               // near black / near white are not a brand colour
            int bin = ((r >> 5) << 6) | ((g >> 5) << 3) | (b >> 5);
            cnt[bin]++; sr[bin] += r; sg[bin] += g; sb[bin] += b; ss[bin] += mx - mn;
            total++;
        }
    }
    if (!total) return AverageColor(im);
    int best = -1; uint64_t bs = 0;
    for (int i = 0; i < 512; i++) {
        if (!cnt[i]) continue;
        uint64_t score = (uint64_t)cnt[i] * (24 + ss[i] / cnt[i]) * (24 + ss[i] / cnt[i]);
        if (score > bs) { bs = score; best = i; }
    }
    if (best < 0) return AverageColor(im);
    uint32_t n = cnt[best];
    return 0xFF000000u | ((sr[best] / n) << 16) | ((sg[best] / n) << 8) | (sb[best] / n);
}

uint32_t WashColor(uint32_t c, bool dark) {
    int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    int d = mx - mn, hp = 0;                                    // hue in 1/1000 of a sextant, 0..6000
    if (d) {
        if (mx == r) { hp = (g - b) * 1000 / d; if (hp < 0) hp += 6000; }
        else if (mx == g) hp = (b - r) * 1000 / d + 2000;
        else hp = (r - g) * 1000 / d + 4000;
    }
    int L = dark ? 170 : 920, S = 450;                          // 0..1000
    int twoL = 2 * L - 1000; if (twoL < 0) twoL = -twoL;
    int C = (1000 - twoL) * S / 1000;
    int hm = hp % 2000 - 1000; if (hm < 0) hm = -hm;
    int X = C * (1000 - hm) / 1000;
    int m = L - C / 2;
    int r1 = 0, g1 = 0, b1 = 0;
    switch (hp / 1000) {
    case 0: r1 = C; g1 = X; break;
    case 1: r1 = X; g1 = C; break;
    case 2: g1 = C; b1 = X; break;
    case 3: g1 = X; b1 = C; break;
    case 4: r1 = X; b1 = C; break;
    default: r1 = C; b1 = X; break;
    }
    int R = (r1 + m) * 255 / 1000, G = (g1 + m) * 255 / 1000, B = (b1 + m) * 255 / 1000;
    if (R < 0) { R = 0; }
    if (R > 255) { R = 255; }
    if (G < 0) { G = 0; }
    if (G > 255) { G = 255; }
    if (B < 0) { B = 0; }
    if (B > 255) { B = 255; }
    return 0xFF000000u | ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
}

}  // namespace img
}  // namespace kui

// end
