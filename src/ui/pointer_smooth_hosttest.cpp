// host test for ui/pointer_smooth.h. run from src/ui:
//   g++ -std=c++17 -O1 -Wall -o /tmp/ps_test pointer_smooth_hosttest.cpp && /tmp/ps_test
//
#include <cstdio>
#include <cstdint>
#include <cmath>
#include "pointer_smooth.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// a finger moving at a steady speed: reports every report_ns, frames every
// frame_ns. returns the standard deviation of the per frame step over its mean,
// and the worst distance behind the newest report in ns of travel.
static void run(bool smooth, uint64_t report_ns, uint64_t frame_ns, double* dev, double* lag_ns, int* over) {
    PointerSmooth::Path p;
    const double px_per_ns = 1.0 / 100000.0;   // 10000 px a second
    const uint64_t start = 1000000000ull;
    uint64_t next_report = start;
    int cur = 0, prev = 0, n = 0;
    double sum = 0, sq = 0;
    *lag_ns = 0;
    *over = 0;
    for (uint64_t t = start + 1000000; t < start + 1000000000ull; t += frame_ns) {
        while (next_report <= t) {
            cur = (int)((double)(next_report - start) * px_per_ns);
            p.Report(next_report, cur, 0);
            next_report += report_ns;
        }
        int x = cur, y = 0;
        if (smooth) p.At(t, frame_ns, cur, 0, &x, &y);
        if (x > cur) (*over)++;
        const double lag = (double)(cur - x) / px_per_ns;
        if (lag > *lag_ns) *lag_ns = lag;
        if (t > start + 100000000ull) {
            const double d = x - prev;
            sum += d; sq += d * d; n++;
        }
        prev = x;
    }
    const double mean = sum / n;
    *dev = sqrt(sq / n - mean * mean) / mean;
}

int main() {
    const uint64_t frame = 4166666, report = 6896551;   // 240 hz, 145 reports a second
    double d0, d1, l0, l1;
    int o0, o1;
    run(false, report, frame, &d0, &l0, &o0);
    run(true, report, frame, &d1, &l1, &o1);
    printf("145/s on 240 hz: step spread %.2f -> %.2f of the mean, worst extra delay %.2f ms\n", d0, d1, l1 / 1e6);
    CHECK(o1 == 0, "never past the newest report, %d frames were", o1);
    CHECK(l1 <= (double)frame * 1.02, "at most one frame behind, got %.2f ms", l1 / 1e6);
    CHECK(d1 < d0 * 0.7, "steps are more even: %.2f -> %.2f", d0, d1);
    // a 1000 hz mouse is drawn where it is
    double d, l;
    int o;
    run(true, 1000000, frame, &d, &l, &o);
    CHECK(l == 0.0, "a fast mouse gets no delay, got %.2f ms", l / 1e6);
    // a finger that stops is reached within a frame
    PointerSmooth::Path p;
    p.Report(1000000000ull, 0, 0);
    p.Report(1000000000ull + report, 100, 50);
    int x, y;
    bool more = p.At(1000000000ull + report, frame, 100, 50, &x, &y);
    CHECK(more && x > 0 && x < 100, "part of the step first, got %d", x);
    more = p.At(1000000000ull + report + frame, frame, 100, 50, &x, &y);
    CHECK(!more && x == 100 && y == 50, "there after one frame, got %d,%d", x, y);
    // warped pointer and first touch after a rest are not interpolated
    more = p.At(1000000000ull + report, frame, 700, 700, &x, &y);
    CHECK(!more && x == 700, "a warped pointer is drawn where it is");
    p.Report(2000000000ull, 300, 300);
    more = p.At(2000000000ull, frame, 300, 300, &x, &y);
    CHECK(!more && x == 300, "first report after a rest is drawn at once");
    printf("pointer smooth: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

// end of file.
