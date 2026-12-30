#include "mag_lens.h"

// the lens frame: a soft drop shadow outside a rounded rectangle, a 2 px light
// border with a dark hairline just inside it, and the four corners restored
// from the unzoomed picture (the zoomed content is a plain rectangle). every
// pixel is shaded from a signed distance to the rounded rect, so the edge is
// anti-aliased at any size. only the ring of pixels near the edge is touched:
// the deep interior of the lens is the zoomed picture and stays as it is. the
// frame is drawn into the final picture, so it is never zoomed or blurred.

namespace MagLens {

static const int kRadius = 14;
static const int kMargin = 28;      // shadow reach; DrawFrame never writes past it
static const float kShadowDy = 6.0f;
static const float kShadowMax = 0.42f;

int Radius() { return kRadius; }
int Margin() { return kMargin; }

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// signed distance from (px,py) to a rounded rect centred at (cx,cy) with
// half sizes hx,hy and corner radius r: negative inside.
static inline float sdf_rr(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = __builtin_fabsf(px - cx) - (hx - r);
    float qy = __builtin_fabsf(py - cy) - (hy - r);
    float ox = qx > 0.0f ? qx : 0.0f, oy = qy > 0.0f ? qy : 0.0f;
    float m = qx > qy ? qx : qy;
    if (m > 0.0f) m = 0.0f;
    return __builtin_sqrtf(ox * ox + oy * oy) + m - r;
}

static inline float mixf(float a, float b, float t) { return a + (b - a) * t; }

void DrawFrame(uint8_t* dst, uint32_t pitch, const uint8_t* src, uint32_t spitch,
               int dw, int dh, int x, int y, int w, int h, bool invert,
               uint32_t (*tone)(uint32_t c)) {
    if (!dst || !src || w < 8 || h < 8 || dw <= 0 || dh <= 0) return;
    float r = (float)kRadius;
    if (r > (float)w * 0.5f) r = (float)w * 0.5f;
    if (r > (float)h * 0.5f) r = (float)h * 0.5f;
    const float cx = (float)x + (float)w * 0.5f, cy = (float)y + (float)h * 0.5f;
    const float hx = (float)w * 0.5f, hy = (float)h * 0.5f;

    // the border colour: cool white, or amber over an inverted picture
    const float bcol[3] = { invert ? 255.0f : 245.0f, invert ? 184.0f : 247.0f, invert ? 77.0f : 255.0f };

    int y0 = y - kMargin; if (y0 < 0) y0 = 0;
    int y1 = y + h + kMargin; if (y1 > dh) y1 = dh;
    int band = kRadius + 4;   // the ring's width inside the rect: corners, border, hairline

    for (int py = y0; py < y1; py++) {
        int xa = x - kMargin; if (xa < 0) xa = 0;
        int xb = x + w + kMargin; if (xb > dw) xb = dw;
        // rows well inside the rect only have two bands, left and right
        bool deep = py >= y + band && py < y + h - band;
        uint32_t* drow = (uint32_t*)(dst + (size_t)py * pitch);
        const uint32_t* srow = (const uint32_t*)(src + (size_t)py * spitch);
        int span_end[2], span_beg[2], spans = 1;
        span_beg[0] = xa; span_end[0] = xb;
        if (deep) {
            span_end[0] = x + band; if (span_end[0] > xb) span_end[0] = xb;
            span_beg[1] = x + w - band; if (span_beg[1] < xa) span_beg[1] = xa;
            span_end[1] = xb;
            spans = 2;
            if (span_beg[1] < span_end[0]) { span_beg[1] = span_end[0]; }
        }
        for (int s = 0; s < spans; s++) {
            for (int px = span_beg[s]; px < span_end[s]; px++) {
                float fx = (float)px + 0.5f, fy = (float)py + 0.5f;
                float d = sdf_rr(fx, fy, cx, cy, hx, hy, r);
                if (d < -4.5f) continue;   // the zoomed picture, untouched
                uint32_t sp = srow[px], dp = drow[px];
                if (tone) sp = tone(sp);
                float inside = clampf(0.5f - d, 0.0f, 1.0f);
                float res[3];
                for (int c = 0; c < 3; c++) {
                    int sh = c * 8;
                    res[c] = (float)((sp >> sh) & 0xFF);
                }
                // outside: the unzoomed picture under a soft shadow
                if (inside < 1.0f) {
                    float ds = sdf_rr(fx, fy - kShadowDy, cx, cy, hx, hy, r);
                    float t = clampf(ds / (float)(kMargin - 8), 0.0f, 1.0f);
                    float a = kShadowMax * (1.0f - t) * (1.0f - t);
                    for (int c = 0; c < 3; c++) res[c] *= (1.0f - a);
                }
                if (inside > 0.0f) {
                    // inside: the zoomed content with a dark hairline and the border over it
                    float hl = clampf(1.0f - __builtin_fabsf(d + 3.4f), 0.0f, 1.0f) * 0.24f;
                    float ba = clampf(d + 2.5f, 0.0f, 1.0f) * 0.94f;
                    for (int c = 0; c < 3; c++) {
                        float dv = (float)((dp >> (c * 8)) & 0xFF);
                        dv *= (1.0f - hl);
                        // bcol is r,g,b; the pixel is 0x00RRGGBB so byte 0 is blue
                        float bc = bcol[2 - c];
                        float ic = mixf(dv, bc, ba);
                        res[c] = mixf(res[c], ic, inside);
                    }
                }
                uint32_t out = 0xFF000000u;
                for (int c = 0; c < 3; c++) {
                    int v = (int)(res[c] + 0.5f);
                    if (v < 0) v = 0;
                    if (v > 255) v = 255;
                    out |= (uint32_t)v << (c * 8);
                }
                drow[px] = out;
            }
        }
    }
}

}  // namespace MagLens

// end
