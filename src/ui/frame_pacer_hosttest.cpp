// host unit test for the frame pacer state machine. not part of the kernel
// build. run from src/ui:
//   g++ -std=c++17 -O1 -Wall -o /tmp/fp_test frame_pacer_hosttest.cpp && /tmp/fp_test
// the sequences are synthetic frame outcomes; budgets are recomputed here
// from the rate, not taken from the code under test.
#include <cstdio>
#include <cstdint>
#include "frame_pacer_policy.h"

using namespace FramePacerPolicy;

static int g_fail = 0, g_pass = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t period_ns(uint32_t hz) { return 1000000000ull / hz; }

// one continuous real frame that had work and missed its budget badly.
static void feed_load(Pacer& p, int frames, uint64_t cost_ns) {
    for (int i = 0; i < frames; i++) {
        uint32_t now = 1000u + (uint32_t)i * 4u;
        p.OnFrame(now, cost_ns, period_ns(p.CurrentHz()) / 2 + 1, true, true, true);
    }
}

// one continuous real idle frame (nothing to draw).
static void feed_idle(Pacer& p, int frames) {
    static uint32_t now = 50000u;
    for (int i = 0; i < frames; i++)
        p.OnFrame(now++, 200000ull, 0, true, true, false);
}

static void test_cap_clamp() {
    Pacer p;
    p.SetEven(false);
    p.Rebuild(240, 144);
    CHECK(p.CapHz() == 144, "cap clamps to the output, got %u", p.CapHz());
    CHECK(p.CurrentHz() == 144, "rate starts at the clamped cap");
    p.Rebuild(165, 240);
    CHECK(p.CapHz() == 165, "a chosen rate below the output is kept, got %u", p.CapHz());
    p.Rebuild(240, 0);
    CHECK(p.CapHz() == 240, "no reported output keeps the chosen cap");
    p.Rebuild(30, 0);
    CHECK(p.CapHz() == 60, "floor is 60, got %u", p.CapHz());
}

static void test_boot_burst_does_not_step_down() {
    Pacer p;
    p.SetEven(false);
    p.Rebuild(165, 240);
    // boot animation / hand-off: expensive but not real desktop frames.
    for (int i = 0; i < 400; i++)
        p.OnFrame(1000u + (uint32_t)i, 20000000ull, 15000000ull, true, false, true);
    CHECK(p.CurrentHz() == 165, "boot film must not step down, got %u", p.CurrentHz());
    // a broken continuity also resets the window: alternating real frames
    // cannot complete one.
    for (int i = 0; i < 400; i++)
        p.OnFrame(2000u + (uint32_t)i * 4u, 20000000ull, 15000000ull, (i & 1) == 0, true, true);
    CHECK(p.CurrentHz() == 165, "non-continuous frames must not step down, got %u", p.CurrentHz());
}

static void test_idle_recovers() {
    Pacer p;
    p.SetEven(false);
    p.Rebuild(165, 240);
    // the ladder starts at the cap: idle must not push it down.
    feed_idle(p, 2000);
    CHECK(p.CurrentHz() == 165, "idle must not step down, got %u", p.CurrentHz());

    // a fresh pacer capped low, idle-only windows step back up to the cap.
    Pacer q;
    q.SetEven(false);
    q.Rebuild(240, 240);
    feed_load(q, 400, 30000000ull);            // heavy: steps down from 240
    CHECK(q.CurrentHz() < 240, "heavy frames must step down, got %u", q.CurrentHz());
    uint32_t low = q.CurrentHz();
    feed_idle(q, 4000);                        // plenty of all-idle windows
    CHECK(q.CurrentHz() == 240, "idle should recover to the cap, got %u (from %u)", q.CurrentHz(), low);
    CHECK(q.LastAction() == ACT_UP, "last decision was a step up");

    // the real idle desktop only renders the 250 ms fallback frame, so each
    // idle sample is NOT continuous with the previous one. those gapped idle
    // frames must still recover.
    Pacer r;
    r.SetEven(false);
    r.Rebuild(240, 240);
    feed_load(r, 400, 30000000ull);
    uint32_t low2 = r.CurrentHz();
    for (int i = 0; i < 200; i++)
        r.OnFrame(60000u + (uint32_t)i * 300u, 800000ull, 0, false, true, false);
    CHECK(r.CurrentHz() == 240, "gapped idle fallback frames recover too, got %u (from %u)", r.CurrentHz(), low2);
}

static void test_load_then_recovery() {
    Pacer p;
    p.SetEven(false);
    p.Rebuild(240, 240);
    feed_load(p, 120, 10000000ull);            // 10 ms frames in a 4.17 ms budget
    CHECK(p.CurrentHz() == 165, "240 -> 165 after a heavy window, got %u", p.CurrentHz());
    // keep missing: walks down the ladder, one step per window.
    for (int step = 0; step < 5 && p.CurrentHz() > 60; step++) feed_load(p, 400, 10000000ull);
    CHECK(p.CurrentHz() == 60, "sustained load reaches the 60 floor, got %u", p.CurrentHz());

    // the load drops: cheap frames with work still present. four clean
    // windows at 60 hz (~2 s) must step back up.
    int guard = 0;
    while (p.CurrentHz() < 240 && guard++ < 200) {
        for (int i = 0; i < 40; i++)
            p.OnFrame(90000u + (uint32_t)guard * 100u + (uint32_t)i, 500000ull, 0, true, true, true);
    }
    CHECK(p.CurrentHz() == 240, "cheap work frames recover to the cap, got %u", p.CurrentHz());

    // and a single isolated miss in an otherwise idle window is not load.
    Pacer r;
    r.SetEven(false);
    r.Rebuild(240, 240);
    for (int w = 0; w < 8; w++) {
        for (int i = 0; i < 119; i++) r.OnFrame(70000u + (uint32_t)w * 200u + (uint32_t)i, 100000ull, 0, true, true, false);
        r.OnFrame(70000u + (uint32_t)w * 200u + 119u, 20000000ull, 15000000ull, true, true, true);
    }
    CHECK(r.CurrentHz() == 240, "one slow frame per idle window is not sustained load, got %u", r.CurrentHz());
}

// kurono.pace.hold: only a consecutive over-budget streak steps the rate down,
// and recovery takes 2 clean windows instead of 4.
static void test_hold_policy() {
    // alternating misses (a 33% miss window) step the default policy down but
    // must never move a holding one: no consecutive streak.
    for (int mode = 0; mode < 2; mode++) {
        Pacer p;
        p.SetEven(false);
        p.SetHold(mode == 1);
        p.Rebuild(240, 240);
        for (int w = 0; w < 6; w++) {
            for (int i = 0; i < 120; i++) {
                bool miss = (i % 3) == 0;
                p.OnFrame(100000u + (uint32_t)w * 600u + (uint32_t)i,
                          miss ? 6000000ull : 500000ull,
                          miss ? period_ns(240) / 2 + 1 : 0, true, true, true);
            }
        }
        if (mode == 0) CHECK(p.CurrentHz() < 240, "default: a 33%% miss window steps down, got %u", p.CurrentHz());
        else CHECK(p.CurrentHz() == 240, "hold: alternating misses never step down, got %u", p.CurrentHz());
    }
    // sustained consecutive misses step a holding pacer down just the same.
    Pacer q;
    q.SetEven(false);
    q.SetHold(true);
    q.Rebuild(240, 240);
    feed_load(q, 200, 10000000ull);
    CHECK(q.CurrentHz() == 165, "hold: sustained load still steps down, got %u", q.CurrentHz());
    // and it recovers in 2 clean windows (1 s) once the load drops.
    int guard = 0;
    while (q.CurrentHz() < 240 && guard++ < 20) {
        for (int i = 0; i < 130; i++)
            q.OnFrame(200000u + (uint32_t)guard * 600u + (uint32_t)i, 500000ull, 0, true, true, true);
    }
    CHECK(q.CurrentHz() == 240, "hold: 2 clean windows recover, got %u after %d windows", q.CurrentHz(), guard);
    CHECK(guard <= 6, "hold: recovery is quick (%d windows)", guard);
}

// a session: frames come when the pointer reports (145 a second), paced by
// the grid; cost is what the frame took. returns the lowest rate seen.
struct Sim {
    Pacer& p; uint64_t t_ns = 1000000000ull; uint32_t low = 1000;
    void run(uint32_t ms, double reports, uint64_t cost_ns, uint64_t late_ns = 0) {
        const uint64_t end = t_ns + (uint64_t)ms * 1000000ull;
        const uint64_t step = (uint64_t)(1e9 / reports);
        while (t_ns < end) {
            // a report that comes later than one period finds the loop asleep:
            // the frame does not follow the last one (as in the gui loop).
            bool cont = step < period_ns(p.CurrentHz()) + 500000ull;
            p.OnFrame((uint32_t)(t_ns / 1000000ull), cost_ns, late_ns, cont, true, true);
            if (p.CurrentHz() < low) low = p.CurrentHz();
            t_ns += step > cost_ns ? step : cost_ns;
        }
    }
    void idle(uint32_t ms) {   // the 250 ms fallback frame
        for (uint32_t i = 0; i < ms; i += 250) { t_ns += 250000000ull; p.OnFrame((uint32_t)(t_ns / 1000000ull), 0, 0, false, true, false); }
    }
};

static void test_even_ladder() {
    Pacer p;
    p.SetBase(240); p.Rebuild(240, 240);
    Sim s{p};
    for (int i = 0; i < 40; i++) s.run(500, 1000, 30000000ull);
    CHECK(s.low == 60, "heavy load reaches the floor, got %u", s.low);
    // every rung met on the way down divides 240
    Pacer q; q.SetBase(240); q.Rebuild(240, 240);
    uint32_t seen[8]; int ns = 0; seen[ns++] = q.CurrentHz();
    Sim sq{q};
    for (int i = 0; i < 100 && q.CurrentHz() > 60; i++) {
        sq.run(100, 1000, 30000000ull);
        if (q.CurrentHz() != seen[ns - 1] && ns < 8) seen[ns++] = q.CurrentHz();
    }
    CHECK(ns == 4 && seen[1] == 120 && seen[2] == 80 && seen[3] == 60, "240 panel: 240 120 80 60, got %d rungs %u %u %u", ns, seen[1], seen[2], seen[3]);
    for (int i = 0; i < ns; i++) CHECK(240 % seen[i] == 0, "%u does not divide 240", seen[i]);
    // a 144 panel has 144 and 72; a picked 165 on a 240 panel tops out at 120
    Pacer r; r.SetBase(144); r.Rebuild(144, 0);
    CHECK(r.CurrentHz() == 144 && r.PeriodNs() == 1000000000ull / 144, "144 panel starts at 144");
    Sim sr{r}; for (int i = 0; i < 20; i++) sr.run(500, 1000, 30000000ull);
    CHECK(r.CurrentHz() == 72, "144 panel floor 72, got %u", r.CurrentHz());
    Pacer u; u.SetBase(240); u.Rebuild(165, 0);
    CHECK(u.CurrentHz() == 120, "picked 165 on 240 is a maximum, got %u", u.CurrentHz());
    Pacer v; v.SetBase(240); v.Rebuild(120, 0);
    CHECK(v.CapHz() == 120 && v.CurrentHz() == 120, "picked 120 stays, got %u", v.CurrentHz());
    Sim sv{v}; sv.run(5000, 145, 1000000ull);
    CHECK(v.CurrentHz() == 120, "never above the picked rate, got %u", v.CurrentHz());
    Pacer w; w.SetBase(100); w.Rebuild(60, 0);
    CHECK(w.CurrentHz() == 60, "no even rate under the cap: the cap, got %u", w.CurrentHz());
}

static void test_even_pointer_session() {
    // the pointer moves: 145 reports a second, cheap frames, one late wakeup
    // in three (cpu1 busy with something else): never steps down.
    Pacer p; p.SetBase(240); p.Rebuild(240, 240);
    Sim s{p};
    for (int i = 0; i < 60; i++) { s.run(70, 145, 2700000ull); s.run(30, 145, 2700000ull, 7160000ull); }
    CHECK(s.low == 240, "late wakeups on cheap frames do not step down, low %u", s.low);
    // a 0.7 s hold of cpu1: one huge late frame.
    s.run(20, 145, 1000000ull, 713000000ull);
    s.run(2000, 145, 1000000ull);
    CHECK(s.low == 240, "a 0.7 s stall does not step down, low %u", s.low);
    // 0.7 s of expensive frames (a wallpaper rebuild): at most one rung, and
    // back at 240 within 2 s of it ending, the pointer still moving.
    s.run(700, 145, 47000000ull);
    const uint32_t after = p.CurrentHz();
    s.run(2000, 145, 1500000ull);
    CHECK(after >= 120, "a 0.7 s hiccup drops one rung at most, got %u", after);
    CHECK(p.CurrentHz() == 240, "back at 240 within 2 s while the pointer moves, got %u", p.CurrentHz());
    // the old rule pins it low on the same session.
    Pacer o; o.SetEven(false); o.Rebuild(240, 240);
    Sim so{o};
    feed_load(o, 130, 10000000ull);   // one step down, then only pointer input
    const uint32_t olow = o.CurrentHz();
    so.run(20000, 145, 1500000ull);
    CHECK(olow < 240 && o.CurrentHz() == olow, "old rule: pointer gaps never let it recover, %u -> %u", olow, o.CurrentHz());
}

static void test_even_sustained_and_recover() {
    // 6 ms frames: cannot keep 240, keeps 120, and does not flap.
    Pacer p; p.SetBase(240); p.Rebuild(240, 240);
    Sim s{p};
    s.run(1500, 1000, 6000000ull);
    CHECK(p.CurrentHz() == 120, "sustained 6 ms frames -> 120, got %u", p.CurrentHz());
    int ups = 0; uint32_t prev = p.CurrentHz();
    for (int i = 0; i < 100; i++) { s.run(100, 145, 6000000ull); if (p.CurrentHz() > prev) ups++; prev = p.CurrentHz(); }
    CHECK(p.CurrentHz() == 120 && ups == 0, "stays at 120 while frames cost 6 ms, got %u ups %d", p.CurrentHz(), ups);
    s.run(1600, 145, 1500000ull);
    CHECK(p.CurrentHz() == 240, "load gone: 240 within 1.6 s, got %u", p.CurrentHz());
    // idle desktop recovers too
    s.run(2000, 1000, 30000000ull);
    CHECK(p.CurrentHz() < 240, "load again steps down, got %u", p.CurrentHz());
    s.idle(9000);
    CHECK(p.CurrentHz() == 240, "idle recovers, got %u", p.CurrentHz());
    // a load whose frames fit 120 but not 240 after stepping up: the retry
    // interval grows instead of flapping every second.
    Pacer f; f.SetBase(240); f.Rebuild(240, 240);
    int downs = 0; prev = 240;
    uint64_t t = 1000000000ull;
    for (int i = 0; i < 20000 && t < 61000000000ull; i++) {
        const uint64_t cost = f.CurrentHz() > 120 ? 6000000ull : 2500000ull;   // bigger damage at the higher rate
        f.OnFrame((uint32_t)(t / 1000000ull), cost, 0, true, true, true);
        if (f.CurrentHz() < prev) downs++;
        prev = f.CurrentHz();
        t += period_ns(f.CurrentHz()) > cost ? period_ns(f.CurrentHz()) : cost;
    }
    CHECK(downs <= 12, "a marginal rate does not flap, %d step downs in 60 s", downs);
}

// frames against a display with known vblanks: never two starts in one refresh, the
// asked rate on average, every start right after a blank.
static void test_vblank_grid() {
    struct { uint32_t hz, panel; double cost_ms; uint32_t want; } T[] = {
        { 240, 240, 2.0, 240 }, { 240, 240, 4.0, 240 }, { 165, 240, 2.0, 165 }, { 144, 240, 2.0, 144 },
        { 120, 240, 5.0, 120 }, { 60, 240, 5.0, 60 }, { 360, 240, 1.0, 240 }, { 60, 60, 9.0, 60 }, { 240, 240, 5.0, 120 },
    };
    for (auto& t : T) {
        VblankGrid g;
        const uint64_t ref = 1000000000000ull / (t.panel * 1000ull), per = period_ns(t.hz), t0 = 5000000000ull;
        uint64_t now = t0 + 1234567, prev = ~0ull; int n = 0, twice = 0, off = 0;
        while (now < t0 + 2000000000ull) {
            uint64_t blank = t0 + (now - t0) / ref * ref;
            uint64_t due = g.Due(now, per, blank, ref);
            uint64_t start = due > now ? due : now;
            uint64_t k = (start - t0) / ref;
            if (k == prev) twice++;
            if (n > 1 && due > now && (due - t0) % ref > 90000) off++;
            prev = k; n++;
            now = start + (uint64_t)(t.cost_ms * 1e6);
        }
        double hz = n / 2.0;
        // a 5 ms frame at 240 cannot make every refresh: two starts may not share one, the rate is whatever fits
        if (t.cost_ms < 4.1 || t.hz < 240) CHECK(hz > t.want - 2 && hz < t.want + 2, "%u on %u hz, %.1f ms: %.1f starts a second", t.hz, t.panel, t.cost_ms, hz);
        else CHECK(hz > t.want - 2 && hz < 202, "%u on %u hz, %.1f ms: %.1f starts a second", t.hz, t.panel, t.cost_ms, hz);
        CHECK(twice <= 1, "%u on %u: %d starts shared a refresh", t.hz, t.panel, twice);
        CHECK(off == 0, "%u on %u: %d starts not on a vblank", t.hz, t.panel, off);
    }
    VblankGrid g; const uint64_t r = 4166666;
    g.Due(1000000000, r, 999000000, r);
    CHECK(g.Due(2000000000, r, 1999000000, r) == 2000000000, "after a gap the frame starts at once");
}

int main() {
    test_cap_clamp();
    test_boot_burst_does_not_step_down();
    test_idle_recovers();
    test_load_then_recovery();
    test_hold_policy();
    test_even_ladder();
    test_even_pointer_session();
    test_even_sustained_and_recover();
    test_vblank_grid();
    printf("frame pacer: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

// end of file.
