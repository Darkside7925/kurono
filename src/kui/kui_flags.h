#pragma once
// boot flags for the ring-3 kui apps, passed as KUI_FLAGS by kui_launch.cpp. the bit order is the list in
// kurono_kernel.cpp. every bit but the first turns one new behaviour back off.
#include <stdlib.h>
#include <stdint.h>
#include <time.h>

enum {
    KF_STATS = 1,        // kurono.term.stats=1: [termstat] lines on stderr
    KF_KEYFRAME = 2,     // kurono.term.keyframe=1: a key paints a frame before its echo.
    KF_NODRAINLIM = 4,   // kurono.term.drain=0: one drain reads up to 256 KB however long it takes (old)
    KF_ALLROWS = 8,      // kurono.term.rows=0: every frame draws the whole grid (old)
    KF_NOFOLLOW = 16,    // kurono.term.follow=0: new output jumps back to the bottom (old)
    KF_SLOWTEXT = 32,    // kurono.kui.textfast=0: a call per glyph pixel (old)
    KF_NOBUFAGE = 64,    // kurono.kui.bufage=0: copy the whole last frame into the other buffer (old)
    KF_NOPOOLKEEP = 128, // kurono.kui.poolkeep=0: a new memfd for every window size (old)
    KF_NOFEEL = 256,     // kurono.kui.feel=0: no [feel] line every 10 s
    KF_NODIFF = 512,     // kurono.kui.diff=0: paint the whole window every frame (old)
    KF_RECCHECK = 1024   // kurono.kui.reccheck=1: compare every such frame with a full one (test, slow)
};

static inline unsigned kui_flags() {
    static unsigned f = ~0u;
    if (f == ~0u) { const char* e = getenv("KUI_FLAGS"); f = e ? (unsigned)strtoul(e, nullptr, 10) : 0; }
    return f;
}

// microseconds from the tsc: clock_gettime here has only millisecond steps
static inline uint64_t kui_ms_clock() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
inline uint64_t kui_us() {
    static uint64_t per_us;
    if (!per_us) {
        uint64_t m = kui_ms_clock(), m0, a;
        while ((m0 = kui_ms_clock()) == m) {}
        a = __builtin_ia32_rdtsc();
        while (kui_ms_clock() - m0 < 20) {}
        per_us = (__builtin_ia32_rdtsc() - a) / 20000u;
        if (!per_us) per_us = 1;
    }
    return __builtin_ia32_rdtsc() / per_us;
}

// the same without the 20 ms wait: whole ms until a second has passed, then the tsc measured over that second
inline uint64_t kui_soft_us() {
    static uint64_t t0, m0; static double per;
    if (per > 0) return m0 * 1000u + (uint64_t)((double)(__builtin_ia32_rdtsc() - t0) / per);
    uint64_t m = kui_ms_clock();
    if (!t0) { m0 = m; t0 = __builtin_ia32_rdtsc(); }
    if (m - m0 >= 1000u) { per = (double)(__builtin_ia32_rdtsc() - t0) / ((double)(m - m0) * 1000.0); }
    return m * 1000u;
}

// end of file.
