#pragma once
// the built-in user pictures, drawn in code at the size they are asked for: the emblem, one small scene from the world of
// each shell theme, and a mended bowl. header only, no libm, used by the kernel (lock screen, setup) and by the ring-3
// Settings alike. an account's avatar_id is 0..7 for its initial on a colour, FIRST..FIRST+COUNT-1 for these, -1 for a
// picture of its own (a .kav file, see KAV_*).
#include <stdint.h>

namespace AvatarArt {

const int FIRST = 8, COUNT = 8;
inline bool Is(int id) { return id >= FIRST && id < FIRST + COUNT; }
inline const char* Name(int id) {
    static const char* const n[COUNT] = { "Kurono", "Ridge", "Print", "Raked garden", "Station", "Grapefruit", "Dial", "Mended bowl" };
    return Is(id) ? n[id - FIRST] : "";
}
// the eight colours behind an initial (avatar_id 0..7)
inline uint32_t Colour(int id) {
    static const uint32_t c[8] = { 0xFF3D6FB4, 0xFFB4513D, 0xFF3F7F5F, 0xFF8A5A9E, 0xFFA8781F, 0xFF35798A, 0xFFA34A6B, 0xFF565D6B };
    return c[(id >= 0 ? id : 0) & 7];
}

// a user's own picture on disk: "KAV1", side, then side*side opaque 0xffrrggbb pixels. one size only.
const uint32_t KAV_MAGIC = 0x3156414Bu;
const int KAV_SIDE = 256, KAV_HEAD = 16, KAV_BYTES = KAV_HEAD + KAV_SIDE * KAV_SIDE * 4;
inline bool KavOk(const void* p, long n) {
    const uint32_t* h = (const uint32_t*)p;
    return n == KAV_BYTES && h[0] == KAV_MAGIC && h[1] == (uint32_t)KAV_SIDE && h[2] == (uint32_t)KAV_SIDE;
}

namespace art {
struct C3 { float r, g, b; };
inline C3 hex(uint32_t c) { return C3{ (float)((c >> 16) & 255), (float)((c >> 8) & 255), (float)(c & 255) }; }
inline C3 mix(C3 a, C3 b, float t) { t = t < 0 ? 0 : (t > 1 ? 1 : t); return C3{ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t }; }
inline float ab(float v) { return v < 0 ? -v : v; }
inline float sq(float v) { return v > 0 ? __builtin_sqrtf(v) : 0; }
inline float len(float x, float y) { return sq(x * x + y * y); }
inline float flr(float v) { int i = (int)v; return (float)(v < (float)i ? i - 1 : i); }
inline float sn(float x) {                       // sine, x in turns
    x -= flr(x);
    float t = x < 0.5f ? x * 2.0f : x * 2.0f - 1.0f, y = 4.0f * t * (1.0f - t);
    y = y * (0.775f + 0.225f * y);
    return x < 0.5f ? y : -y;
}
// the angle of a point, in turns 0..1
inline float turn(float x, float y) {
    float ax = ab(x), ay = ab(y), m = ax > ay ? ax : ay;
    if (m < 1e-6f) return 0;
    float a = (ax < ay ? ax : ay) / m, s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = 1.57079637f - r;
    if (x < 0) r = 3.14159274f - r;
    if (y < 0) r = 6.28318548f - r;
    return r / 6.28318548f;
}
inline float seg(float x, float y, float ax, float ay, float bx, float by) {
    float px = x - ax, py = y - ay, dx = bx - ax, dy = by - ay, h = (px * dx + py * dy) / (dx * dx + dy * dy);
    h = h < 0 ? 0 : (h > 1 ? 1 : h);
    return len(px - dx * h, py - dy * h);
}
inline bool quad(const float* p, float x, float y) {
    bool pos = false, neg = false;
    for (int i = 0; i < 4; i++) {
        int k = (i + 1) & 3;
        float c = (p[k * 2] - p[i * 2]) * (y - p[i * 2 + 1]) - (p[k * 2 + 1] - p[i * 2 + 1]) * (x - p[i * 2]);
        if (c > 0) pos = true; else neg = true;
    }
    return !(pos && neg);
}

inline C3 at(int k, float x, float y) {          // x, y in 0..1
    switch (k) {
    case 0: {                                    // the emblem on graphite
        static const float A[8] = { 187, 80, 182, 113, 124, 171, 97, 169 }, B[8] = { 155, 154, 190, 187, 196, 221, 142, 168 };
        float ex = 146.5f + (x - 0.5f) * 262.0f, ey = 150.5f + (y - 0.5f) * 262.0f;
        if (quad(A, ex, ey)) return hex(0xF4F1EA);
        if (quad(B, ex, ey)) return hex(0xE3B66B);
        return mix(hex(0x232A2E), hex(0x121618), y * 0.7f + x * 0.3f);
    }
    case 1: {
        C3 c = mix(hex(0x5E7D86), hex(0xE9C9A0), y * 1.5f);
        if (len(x - 0.66f, y - 0.36f) < 0.12f) c = hex(0xFFF1D6);
        static const uint32_t lay[4] = { 0x9DB0AC, 0x6F8B8A, 0x3E5B5F, 0x172A2F };
        for (int i = 0; i < 4; i++) {
            float f = (float)i, h = 0.50f + f * 0.13f + 0.055f * sn(x * (1.1f + f * 0.35f) + f * 0.31f) + 0.022f * sn(x * (3.7f + f) + f * 0.17f);
            if (y > h) c = mix(hex(lay[i]), c, 0.10f * (3.0f - f) * (1.0f - (y - h) * 3.0f));
        }
        return c;
    }
    case 2: {                                    // two inks, a little off register
        C3 paper = hex(0xFBF0D9), ink = hex(0x24358A), red = hex(0xE2492B);
        C3 c = paper;
        if (len(x - 0.54f, y - 0.42f) < 0.265f) c = hex(0xF7C548);
        if (len(x - 0.50f, y - 0.40f) < 0.265f) c = red;
        float hill = 0.66f + 0.10f * sn(x * 0.8f + 0.12f);
        if (y > hill) {
            float u = (x + y) * 15.0f, v = (x - y) * 15.0f, d = len(u - flr(u) - 0.5f, v - flr(v) - 0.5f);
            if (d < 0.22f + (y - hill) * 1.5f) c = ink;
        } else {
            float u = x * 17.0f, v = y * 17.0f, d = len(u - flr(u) - 0.5f, v - flr(v) - 0.5f);
            if (len(x - 0.5f, y - 0.4f) >= 0.265f && d < 0.24f - y * 0.34f) c = ink;
        }
        return c;
    }
    case 3: {                                    // gravel raked around a stone
        float d = len((x - 0.44f) * 1.0f, (y - 0.56f) * 1.18f);
        C3 sand = hex(0xE6DFD0), low = hex(0xC9BFAB);
        float w = d < 0.46f ? sn(d * 15.0f) : sn(y * 15.0f);
        C3 c = mix(sand, low, 0.5f + 0.5f * w);
        if (d < 0.205f) c = mix(hex(0x6E756A), hex(0x2F342E), (y - 0.36f) * 2.6f + (x - 0.3f) * 0.6f);
        if (len(x - 0.80f, y - 0.22f) < 0.062f) c = hex(0xBC3D22);
        return c;
    }
    case 4: {                                    // where three lines meet
        C3 c = hex(0xF2EFE6);
        if (ab(x - y * 0.0f - 0.32f) < 0.055f) c = hex(0x007A4D);
        if (ab((x - y) * 0.7071f - 0.06f) < 0.055f) c = hex(0xFFC400);
        if (ab(y - 0.60f) < 0.055f && x < 0.70f) c = hex(0x0957C3);
        if (x >= 0.70f && ab((x - 0.70f) + (y - 0.60f)) * 0.7071f < 0.055f && y <= 0.64f) c = hex(0x0957C3);
        float d = len(x - 0.68f, y - 0.595f);
        if (d < 0.155f) c = hex(0x111114);
        if (d < 0.100f) c = hex(0xFFFFFF);
        float e = len(x - 0.32f, y - 0.24f);
        if (e < 0.085f) c = hex(0x111114);
        if (e < 0.050f) c = hex(0xFFFFFF);
        return c;
    }
    case 5: {                                    // half a grapefruit
        float d = len(x - 0.5f, y - 0.5f);
        C3 c = mix(hex(0xFFE3A3), hex(0xFFD07A), y);
        if (d < 0.415f) c = hex(0xF4803C);
        if (d < 0.378f) c = hex(0xFFF3DC);
        if (d < 0.342f && d > 0.035f) {
            float a = turn(x - 0.5f, y - 0.5f) * 9.0f + 0.2f, f = a - flr(a);
            float edge = (f < 0.5f ? f : 1.0f - f) * d * 0.698f;
            if (edge > 0.013f) c = mix(hex(0xFF8F7C), hex(0xE84A5F), d * 2.6f);
        }
        return c;
    }
    case 6: {                                    // a brass dial and a thin moon
        float d = len(x - 0.5f, y - 0.5f), a = turn(x - 0.5f, y - 0.5f) * 24.0f;
        C3 c = mix(hex(0x17344E), hex(0x0A1826), y);
        C3 brass = hex(0xF0C27B);
        if (d > 0.405f && d < 0.425f) c = brass;
        float f = a - flr(a + 0.5f), n = flr(a + 0.5f);
        bool big = ((int)n % 6) == 0;
        if (d > (big ? 0.325f : 0.365f) && d < 0.405f && ab(f) * d * 0.262f < (big ? 0.009f : 0.005f)) c = brass;
        if (len(x - 0.47f, y - 0.50f) < 0.20f && len(x - 0.555f, y - 0.455f) > 0.185f) c = hex(0xF8F0D9);
        if (len(x - 0.62f, y - 0.42f) < 0.012f || len(x - 0.66f, y - 0.57f) < 0.009f || len(x - 0.57f, y - 0.63f) < 0.008f) c = hex(0xF8F0D9);
        return c;
    }
    default: {                                   // a dark bowl mended with gold
        float d = len(x - 0.5f, y - 0.5f);
        C3 c = mix(hex(0xD8D2C6), hex(0xBDB5A6), y);
        if (len(x - 0.51f, y - 0.53f) < 0.405f) c = mix(c, hex(0x6B6458), 0.35f);
        if (d < 0.395f) c = mix(hex(0x3C4650), hex(0x1A2026), d * 1.2f + (y - x) * 0.5f);
        if (d < 0.285f) c = mix(hex(0x151A1F), hex(0x2E3740), (y - 0.25f) * 1.3f);
        if (d < 0.395f) {
            float g = seg(x, y, 0.23f, 0.21f, 0.44f, 0.43f), m;
            m = seg(x, y, 0.44f, 0.43f, 0.40f, 0.63f); if (m < g) g = m;
            m = seg(x, y, 0.40f, 0.63f, 0.52f, 0.90f); if (m < g) g = m;
            m = seg(x, y, 0.44f, 0.43f, 0.66f, 0.38f); if (m < g) g = m;
            m = seg(x, y, 0.66f, 0.38f, 0.90f, 0.46f); if (m < g) g = m;
            m = seg(x, y, 0.66f, 0.38f, 0.70f, 0.12f); if (m < g) g = m;
            if (g < 0.0125f) c = mix(hex(0xF2CE86), hex(0xC7923A), y);
        }
        return c;
    }
    }
}
}  // namespace art

// n x n opaque pixels, 3 x 3 samples each
inline void Paint(uint32_t* px, int n, int id) {
    const float s = 1.0f / ((float)n * 3.0f);
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++) {
            float r = 0, g = 0, b = 0;
            for (int v = 0; v < 3; v++)
                for (int u = 0; u < 3; u++) {
                    art::C3 c = art::at(id - FIRST, ((float)(i * 3 + u) + 0.5f) * s, ((float)(j * 3 + v) + 0.5f) * s);
                    r += c.r; g += c.g; b += c.b;
                }
            px[j * n + i] = 0xFF000000u | ((uint32_t)(r / 9.0f) << 16) | ((uint32_t)(g / 9.0f) << 8) | (uint32_t)(b / 9.0f);
        }
}
// box filter down (or nearest up) from a square of side sn
inline void Scale(const uint32_t* src, int sn, uint32_t* dst, int n) {
    for (int j = 0; j < n; j++) {
        int y0 = j * sn / n, y1 = (j + 1) * sn / n; if (y1 <= y0) y1 = y0 + 1;
        for (int i = 0; i < n; i++) {
            int x0 = i * sn / n, x1 = (i + 1) * sn / n; if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, k = 0;
            for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) { uint32_t c = src[y * sn + x]; r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; k++; }
            dst[j * n + i] = 0xFF000000u | ((r / k) << 16) | ((g / k) << 8) | (b / k);
        }
    }
}

}  // namespace AvatarArt
