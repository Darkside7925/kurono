#pragma once
#include <stdint.h>

// where to draw the pointer between slow reports: the path from one frame ago, never
// past the newest report and at most one frame behind. hit testing uses the true
// position. kurono.pointer.smooth=0 draws at the newest.
namespace PointerSmooth {

struct Path {
    uint64_t t0 = 0, t1 = 0;   // the last two report times, ns
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;

    void Report(uint64_t t, int x, int y) {
        // a large movement arrives in pieces at one instant: one report
        if (t1 && t - t1 < 2000000ull) { x1 = x; y1 = y; return; }
        t0 = t1; x0 = x1; y0 = y1;
        t1 = t; x1 = x; y1 = y;
    }

    // true while the drawn position has not reached the newest report: another
    // frame is wanted. a mouse faster than the panel, the first report after a
    // rest and a jump from somewhere else (the pointer was warped) are drawn
    // where they are.
    bool At(uint64_t now, uint64_t frame_ns, int cur_x, int cur_y, int* x, int* y) const {
        *x = cur_x;
        *y = cur_y;
        if (!t0 || cur_x != x1 || cur_y != y1) return false;
        const uint64_t gap = t1 - t0;
        if (gap <= frame_ns + frame_ns / 5 || gap > 30000000ull) return false;
        if (now < frame_ns) return false;
        const uint64_t s = now - frame_ns;
        if (s >= t1) return false;
        if (s <= t0) { *x = x0; *y = y0; return true; }
        const int64_t a = (int64_t)(s - t0), g = (int64_t)gap;
        *x = x0 + (int)((int64_t)(x1 - x0) * a / g);
        *y = y0 + (int)((int64_t)(y1 - y0) * a / g);
        return true;
    }
};

}  // namespace PointerSmooth

// end of file.
