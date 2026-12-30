#include "theme_art.h"
#include "wm_motion.h"
#include "blit_simd.h"
#include "frame_cost.h"
#include "../drivers/graphics.h"

namespace ThemeArt {

static int lo(int a, int b) { return a < b ? a : b; }
static int hi(int a, int b) { return a > b ? a : b; }

// mirror one corner and stretch its last row and column over the edges.
void WideShadow(int x, int y, int w, int h, int radius, int alpha) {
    if (alpha <= 0 || w < 1 || h < 1 || Graphics::GetBpp() != 32) return;
    static bool s_ws_split = false;
    if (Graphics::ClipRegionOn() && !s_ws_split) {
        s_ws_split = true;
        int sx = 0, sy = 0, sw = 0, sh = 0;
        bool had = Graphics::GetScissor(sx, sy, sw, sh);
        int rn = Graphics::ClipRegionCount();
        for (int i = 0; i < rn; i++) {
            Graphics::Rect b = Graphics::ClipRegionBox(i);
            if (had) {
                int ax0 = b.x > sx ? b.x : sx, ay0 = b.y > sy ? b.y : sy;
                int ax1 = b.x + b.w < sx + sw ? b.x + b.w : sx + sw;
                int ay1 = b.y + b.h < sy + sh ? b.y + b.h : sy + sh;
                if (ax1 <= ax0 || ay1 <= ay0) continue;
                b = Graphics::Rect{ ax0, ay0, ax1 - ax0, ay1 - ay0 };
            }
            Graphics::SetScissor(b.x, b.y, b.w, b.h);
            WideShadow(x, y, w, h, radius, alpha);
        }
        if (had) Graphics::SetScissor(sx, sy, sw, sh); else Graphics::ClearScissor();
        s_ws_split = false;
        return;
    }
    FrameCost::Prof cost(FrameCost::S_SHADOW);
    auto* buf = (uint32_t*)Graphics::GetBuffer();
    if (!buf) return;
    int pitch = Graphics::GetPitch() / 4;
    constexpr int spread = 56, dy = 14, limit = 48;
    static uint8_t corner[spread + limit + 1][spread + limit + 1];
    static int cached = -1;
    int r = hi(0, lo(limit, lo(radius, lo(w,h)/2)));
    int end = r + spread;
    if (cached != r) {
        for (int i = 0; i <= end; ++i) {
            for (int j = 0; j <= end; ++j) {
                float a = i == end ? 0 : end - i - .5f;
                float b = j == end ? 0 : end - j - .5f;
                float t = (end - WMMotion::Sqrt(a*a + b*b)) / (2 * spread);
                corner[i][j] = t <= 0 ? 0 : (uint8_t)(255 * t*t*t * (10 + t*(6*t - 15)));
            }
        }
        cached = r;
    }
    alpha = lo(alpha,255);
    int l,t,u,v;
    Graphics::ScissorBounds(l,t,u,v);
    l = hi(l,x-spread);
    u = lo(u,x+w+spread);
    if (l >= u) return;
    for (int py = hi(t,y+dy-spread); py < lo(v,y+dy+h+spread); ++py) {
        auto* row = buf + (size_t)py * pitch;
        const auto* mask = corner[lo(end,spread + lo(py-y-dy,y+dy+h-1-py))];
        bool inside = py >= y && py < y+h;
        int skip = inside && (py < y+r || py >= y+h-r) ? r : 0;
        auto edge = [&](int a, int b, int i, int step) {
            for (int px = a; px < b; ++px, i += step) {
                int opacity = (mask[i] * alpha) >> 8;
                if (!opacity) continue;
                uint32_t p = row[px], m = 256 - opacity;
                row[px] = 0xff000000u | ((p & 0xff00ff)*m >> 8 & 0xff00ff) |
                          ((p & 0xff00)*m >> 8 & 0xff00);
            }
        };
        edge(l,lo(u,x+(inside ? skip : r)),l-x+spread,1);
        int a = hi(l,x+w-(inside ? skip : r));
        edge(a,u,x+w+spread-a-1,-1);
        if (!inside) {
            int left = hi(l,x+r), right = lo(u,x+w-r);
            int opacity = (mask[end] * alpha) >> 8;
            if (right > left && opacity) BlitSIMD::BlendWeight256(row+left,right-left,0,opacity);
        }
    }
}
}
