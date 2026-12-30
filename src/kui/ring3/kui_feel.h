// kui_feel.h: what the person in front of the screen feels, measured in every ring-3 kui app: from an input event
// to the shown picture, and the frames that came too late. one [feel] line every 10 s in which something was used.
// kurono.kui.feel=0 turns it off. header only, included by kui_wayland.cpp alone.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace feel {

// 32 steps of 250 us, then doubling: enough for a median and a 99th percentile without keeping samples
struct Dist {
    uint32_t n, max; uint64_t sum; uint16_t b[48];
    static int slot(uint32_t us) { if (us < 8000) return (int)(us / 250); int i = 32; for (uint32_t v = us / 8000; v > 1 && i < 47; v >>= 1) i++; return i; }
    static uint32_t top(int i) { return i < 32 ? (uint32_t)(i + 1) * 250u : 16000u << (i - 32); }
    void add(uint32_t us) { n++; sum += us; if (us > max) max = us; uint16_t& c = b[slot(us)]; if (c < 65535) c++; }
    uint32_t pct(uint32_t p) const {
        if (!n) return 0;
        uint32_t want = (n * p + 99) / 100, c = 0;
        for (int i = 0; i < 48; i++) { c += b[i]; if (c >= want) { uint32_t t = top(i); return t < max ? t : max; } }
        return max;
    }
    uint32_t avg() const { return n ? (uint32_t)(sum / n) : 0; }
};

enum In { IN_SCROLL, IN_MOVE, IN_PRESS, IN_KEY, IN_SIZE, IN_N };
enum Part { P_N = 6 };

struct State {
    Dist in[IN_N];                   // input read by the app -> the frame that shows it is on the screen
    Dist queue;                      // whole ms between the server's stamp and the read, in us
    Dist draw, copy, commit, wait;   // one frame: the app draws, carries old pixels over, hands it in, waits for the screen
    Dist gap;                        // between two shown frames while more was to be drawn
    uint32_t missed, frames, turn_max, tick_max; uint64_t area, full;
    uint32_t part_us[P_N], part_max[P_N];
    uint64_t mv_us; uint32_t mv_n, mv_ref, mv_late;   // while it scrolled: time, frames, refreshes, refreshes without a new frame
    uint64_t t0;
};
static State g;
static uint64_t g_wait_in[IN_N];     // first event of each kind no frame has taken yet
static uint64_t g_fly_in[IN_N];      // the ones the frame on its way shows
static uint64_t g_commit_at, g_shown_at;
static bool g_more;                  // the last shown frame was followed at once by another
static bool g_moving;                // the page is scrolling, as the app sees it
static uint32_t g_period = 16667;    // of the screen, from wl_output
static const char* g_part_name[P_N];
static char g_page[24];

static inline void Input(In k, uint64_t now) { if (!g_wait_in[k]) g_wait_in[k] = now; }

static inline void Frame(uint32_t copy, uint32_t draw, uint32_t commit, uint64_t at, uint64_t px, uint64_t all) {
    g.copy.add(copy); g.draw.add(draw); g.commit.add(commit);
    g.area += px; g.full += all; g.frames++;
    g_commit_at = at;
}
static inline void Committed(uint64_t t0, uint64_t t1, uint64_t t2, uint64_t t3, uint64_t px, uint64_t all) {
    Frame((uint32_t)(t1 - t0), (uint32_t)(t2 - t1), (uint32_t)(t3 - t2), t3, px, all);
}
static inline void Nothing() { for (int i = 0; i < IN_N; i++) g_fly_in[i] = 0; }   // the input changed no pixel
static inline void Take() { for (int i = 0; i < IN_N; i++) if (g_wait_in[i]) { if (!g_fly_in[i]) g_fly_in[i] = g_wait_in[i]; g_wait_in[i] = 0; } }

// the frame callback: the frame is on the screen. more: the window has something new to draw already
static inline void Shown(uint64_t now, bool more) {
    if (g_commit_at) g.wait.add((uint32_t)(now - g_commit_at));
    g_commit_at = 0;
    for (int i = 0; i < IN_N; i++) if (g_fly_in[i]) { g.in[i].add((uint32_t)(now - g_fly_in[i])); g_fly_in[i] = 0; }
    static bool was;
    if (was && g_moving && g_shown_at && now - g_shown_at < 500000u) {
        uint32_t d = (uint32_t)(now - g_shown_at), k = (d + g_period / 2) / g_period; if (k < 1) k = 1;
        g.mv_us += d; g.mv_n++; g.mv_ref += k; g.mv_late += k - 1;
    }
    was = g_moving;
    if (g_more && g_shown_at) {
        uint32_t d = (uint32_t)(now - g_shown_at);
        if (d > 500000u) { g_shown_at = now; g_more = more; return; }   // it had come to rest
        g.gap.add(d);
        uint32_t k = (d + g_period / 2) / g_period;
        if (k > 1) g.missed += k - 1;
    }
    g_shown_at = now; g_more = more;
}

static inline void Print(const char* app, uint64_t now, int w, int h) {
    if (!g.t0) { g.t0 = now; return; }
    if (now - g.t0 < 10000000u) return;
    uint32_t nin = 0;
    for (int i = 0; i < IN_N; i++) nin += g.in[i].n;
    if (nin || g.gap.n > 20) {
        static const char* const nm[IN_N] = { "wheel", "move", "press", "key", "size" };
        char b[640]; int n = 0;
        n += snprintf(b + n, sizeof(b) - n, "[feel] %s%s%s %dx%d@%u n=%u late=%u gap=%u/%u/%u |", app, g_page[0] ? "/" : "", g_page, w, h,
                      (1000000u + g_period / 2) / g_period, g.frames, g.missed, g.gap.pct(50), g.gap.pct(99), g.gap.max);
        if (g.mv_us > 20000) n += snprintf(b + n, sizeof(b) - n, " scrolled=%u.%02us fps=%u late/1000=%u |", (unsigned)(g.mv_us / 1000000), (unsigned)(g.mv_us / 10000 % 100),
                      (unsigned)((uint64_t)g.mv_n * 1000000u / g.mv_us), g.mv_ref ? g.mv_late * 1000 / g.mv_ref : 0);
        for (int i = 0; i < IN_N; i++) if (g.in[i].n)
            n += snprintf(b + n, sizeof(b) - n, " %s n=%u %u/%u/%u", nm[i], g.in[i].n, g.in[i].pct(50), g.in[i].pct(99), g.in[i].max);
        n += snprintf(b + n, sizeof(b) - n, " | q=%u draw=%u/%u copy=%u/%u commit=%u/%u wait=%u/%u area=%u%% ev=%u tick=%u", g.queue.max,
                      g.draw.avg(), g.draw.max, g.copy.avg(), g.copy.max, g.commit.avg(), g.commit.max, g.wait.avg(), g.wait.max,
                      g.full ? (unsigned)(g.area * 100 / g.full) : 0, g.turn_max, g.tick_max);
        for (int i = 0; i < P_N; i++) if (g_part_name[i])
            n += snprintf(b + n, sizeof(b) - n, " %s=%u/%u", g_part_name[i], g.frames ? g.part_us[i] / g.frames : 0, g.part_max[i]);
        if (n > (int)sizeof(b) - 2) n = (int)sizeof(b) - 2;
        b[n] = '\n'; b[n + 1] = 0;
        fputs(b, stderr);
    }
    memset(&g, 0, sizeof(g));
    g.t0 = now;
}

}  // namespace feel
