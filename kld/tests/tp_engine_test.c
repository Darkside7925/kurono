// host test of tp_engine with finger tracks: strokes, taps while typing, a resting
// thumb, a palm, two finger scroll with drift, three finger swipes. the pad is the
// ELAN06FA's 117 x 72 mm, a report every 8 ms.
// run: sh kld/tests/tp_engine_test.sh

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tp_engine.h"

#define MM(x) ((int)((x) * 1000))

static struct tpe_state S;
static struct tpe_config C;
static struct tpe_frame F;
static struct tpe_event ev[4096];
static int nev, fails, total;
static long long now;

static void collect(const struct tpe_event *e, int n)
{
    for (int i = 0; i < n && nev < 4096; i++) ev[nev++] = e[i];
}

static void step_ms(int ms)
{
    struct tpe_event e[32];
    now += ms;
    F.now_ms = now;
    F.dt_us = (unsigned)ms * 1000;
    collect(e, tpe_frame(&S, &C, &F, e, 32));
}
static void step(void) { step_ms(8); }

// time passes with no reports
static void idle(int ms)
{
    struct tpe_event e[8];
    for (int i = 0; i < ms; i += 4) { now += 4; collect(e, tpe_tick(&S, &C, now, e, 8)); }
}

static void finger(int slot, double x, double y)
{
    F.c[slot].active = 1;
    F.c[slot].x = MM(x);
    F.c[slot].y = MM(y);
}
static void lift(int slot) { F.c[slot].active = 0; F.c[slot].palm = 0; }
static void lift_all(void) { for (int i = 0; i < TPE_MAX; i++) lift(i); }

static void fresh(void)
{
    tpe_init(&S);
    tpe_default_config(&C, MM(117), MM(72));
    memset(&F, 0, sizeof(F));
    nev = 0;
    now += 5000;
}

// drag slot from where it is by (dx, dy) mm in n reports
static void slide(int slot, double dx, double dy, int n)
{
    double x = F.c[slot].x / 1000.0, y = F.c[slot].y / 1000.0;
    for (int i = 1; i <= n; i++) { finger(slot, x + dx * i / n, y + dy * i / n); step(); }
}
static void slide2(double dx, double dy, int n)
{
    double x0 = F.c[0].x / 1000.0, y0 = F.c[0].y / 1000.0, x1 = F.c[1].x / 1000.0, y1 = F.c[1].y / 1000.0;
    for (int i = 1; i <= n; i++) {
        finger(0, x0 + dx * i / n, y0 + dy * i / n);
        finger(1, x1 + dx * i / n, y1 + dy * i / n);
        step();
    }
}

static int count(int type) { int n = 0; for (int i = 0; i < nev; i++) n += ev[i].type == type; return n; }
static int sum_a(int type) { int n = 0; for (int i = 0; i < nev; i++) if (ev[i].type == type) n += ev[i].a; return n; }
static int sum_b(int type) { int n = 0; for (int i = 0; i < nev; i++) if (ev[i].type == type) n += ev[i].b; return n; }
static int btn_count(int mask) { int n = 0; for (int i = 0; i < nev; i++) n += ev[i].type == TPE_BUTTON && ev[i].a == mask; return n; }
static int find(int type) { for (int i = 0; i < nev; i++) if (ev[i].type == type) return i; return -1; }
static int last_button(void) { int b = -1; for (int i = 0; i < nev; i++) if (ev[i].type == TPE_BUTTON) b = ev[i].a; return b; }

static void check(const char *name, int ok, const char *fmt_a, int a, int b)
{
    total++;
    printf("[tp_engine] %s %s", ok ? "PASS" : "FAIL", name);
    if (fmt_a) printf("  (%s %d %d)", fmt_a, a, b);
    printf("\n");
    fails += !ok;
}

static void pointer_tests(void)
{
    // slow stroke: 30 mm at 25 mm/s is near 1:1, 10.5 px/mm
    fresh();
    finger(0, 30, 30); step(); idle(200);
    slide(0, 30, 0, 150);
    int dx = sum_a(TPE_MOVE);
    check("slow stroke is 1:1 (30 mm at 25 mm/s)", dx > 270 && dx < 330 && sum_b(TPE_MOVE) == 0, "px", dx, 0);
    lift_all(); step();

    fresh();
    finger(0, 30, 30); step(); idle(200);
    slide(0, 30, 0, 12);            // 30 mm in 96 ms, 312 mm/s
    int fast = sum_a(TPE_MOVE);
    check("fast stroke is accelerated", fast > dx * 2 && fast < dx * 4, "px", fast, dx);
    lift_all(); step();

    fresh();
    finger(0, 30, 30); step(); idle(200);
    slide(0, 3, 0, 100);            // 3 mm in 800 ms: 3.75 mm/s, slowed
    int slow = sum_a(TPE_MOVE);
    check("very slow movement is slowed, not lost", slow > 12 && slow < 30, "px", slow, 0);

    fresh();
    finger(0, 30, 30); step(); idle(200);
    for (int i = 0; i < 100; i++) { finger(0, 30 + (i & 1) * 0.06, 30 + (i % 3) * 0.04); step(); }
    check("a trembling finger does not move the pointer", count(TPE_MOVE) == 0, "moves", count(TPE_MOVE), 0);

    // sub pixel: 300 reports of 0.02 mm add up
    fresh();
    C.jitter_um = 0;
    finger(0, 30, 30); step(); idle(200);
    slide(0, 6, 0, 300);
    int sp = sum_a(TPE_MOVE);
    check("sub pixel remainders are kept", sp > 25 && sp < 45, "px", sp, 0);

    fresh();
    C.speed = 100;
    finger(0, 30, 30); step(); idle(200);
    slide(0, 30, 0, 150);
    int f2 = sum_a(TPE_MOVE);
    check("speed setting", f2 > dx * 2 && f2 < dx * 5 / 2, "px", f2, dx);

    // another finger lands and leaves: no jump
    fresh();
    finger(0, 30, 30); step(); idle(200);
    slide(0, 10, 0, 20);
    int before = sum_a(TPE_MOVE);
    finger(1, 80, 40); step();
    lift(1); step();
    int after = sum_a(TPE_MOVE);
    check("landing and lifting a second finger never jumps", after - before < 12, "px", after - before, 0);
}

static void tap_tests(void)
{
    fresh();
    finger(0, 50, 30); step(); step(); step_ms(40);
    lift_all(); step();
    check("one finger tap: left press", btn_count(1) == 1, "press", btn_count(1), 0);
    idle(300);
    check("tap releases after the drag wait", last_button() == 0 && btn_count(0) == 1, "release", btn_count(0), 0);

    fresh();
    finger(0, 50, 30); finger(1, 65, 30); step(); step_ms(50); lift(0); step(); lift(1); step(); idle(300);
    check("two finger tap: right", btn_count(2) == 1 && btn_count(1) == 0, "right", btn_count(2), btn_count(1));

    fresh();
    finger(0, 40, 30); finger(1, 55, 28); finger(2, 70, 30); step(); step_ms(50); lift_all(); step(); idle(300);
    check("three finger tap: middle", btn_count(4) == 1, "middle", btn_count(4), 0);

    fresh();
    finger(0, 50, 30); step(); slide(0, 4, 0, 4); lift_all(); step(); idle(300);
    check("a moved touch is not a tap", count(TPE_BUTTON) == 0, "buttons", count(TPE_BUTTON), 0);

    fresh();
    finger(0, 50, 30); step(); step_ms(250); lift_all(); step(); idle(300);
    check("a long touch is not a tap", count(TPE_BUTTON) == 0, "buttons", count(TPE_BUTTON), 0);

    fresh();
    F.typing = 1;
    finger(0, 50, 30); step(); step_ms(40); lift_all(); step(); idle(300);
    int i = find(TPE_TAP_REFUSED);
    check("tap while typing refused, with the reason", count(TPE_BUTTON) == 0 && i >= 0 && ev[i].a == TPE_TYPING, "buttons", count(TPE_BUTTON), i);

    fresh();
    F.typing = 1;
    finger(0, 50, 30); step(); step_ms(40); F.key_ms = F.now_ms; step_ms(40); F.typing = 0; slide(0, 15, 0, 10); lift_all(); step();
    check("a palm that lay there while keys went down never moves", count(TPE_MOVE) == 0, "moves", count(TPE_MOVE), 0);

    fresh();
    F.typing = 1; F.key_ms = F.now_ms;
    step_ms(100);
    finger(0, 50, 30); step(); step_ms(300);
    check("a finger put down after the last key waits for the typing to end", count(TPE_MOVE) == 0, "moves", count(TPE_MOVE), 0);
    F.typing = 0; slide(0, 15, 0, 10); lift_all(); step(); idle(300);
    check("and moves the pointer then, without lifting", count(TPE_MOVE) > 5, "moves", count(TPE_MOVE), 0);
    check("but does not click", count(TPE_BUTTON) == 0, "buttons", count(TPE_BUTTON), 0);

    fresh();
    finger(0, 30, 30); step(); idle(200); slide(0, 20, 0, 20); lift_all(); step(); step_ms(40);
    finger(0, 60, 30); step(); step_ms(30); lift_all(); step(); idle(300);
    i = find(TPE_TAP_REFUSED);
    check("tap right after moving refused (tap_guard)", count(TPE_BUTTON) == 0 && i >= 0 && ev[i].a == TPE_MOVING, "buttons", count(TPE_BUTTON), i);

    fresh();
    C.tap = 0;
    finger(0, 50, 30); step(); step_ms(40); lift_all(); step(); idle(300);
    check("tap to click off", count(TPE_BUTTON) == 0, "buttons", count(TPE_BUTTON), 0);

    // double tap: press release press release
    fresh();
    finger(0, 50, 30); step(); step_ms(40); lift_all(); step(); idle(60);
    finger(0, 50, 30); step(); step_ms(40); lift_all(); step(); idle(300);
    check("two quick taps are a double click", btn_count(1) == 2 && btn_count(0) == 2, "p r", btn_count(1), btn_count(0));

    // tap and drag
    fresh();
    finger(0, 40, 30); step(); step_ms(40); lift_all(); step(); idle(60);
    finger(0, 40, 30); step(); slide(0, 25, 0, 40);
    int held = last_button() == 1;
    lift_all(); step();
    check("tap and drag holds the button while moving", held && sum_a(TPE_MOVE) > 150 && last_button() == 0 && btn_count(1) == 1, "px", sum_a(TPE_MOVE), held);

    fresh();
    C.drag_lock = 1;
    finger(0, 40, 30); step(); step_ms(40); lift_all(); step(); idle(60);
    finger(0, 40, 30); step(); slide(0, 25, 0, 40); lift_all(); step(); idle(500);
    int still_held = last_button() == 1;
    finger(0, 40, 30); step(); slide(0, 20, 0, 30); lift_all(); step(); idle(500);
    int still2 = last_button() == 1;
    finger(0, 40, 30); step(); step_ms(30); lift_all(); step(); idle(500);
    check("drag lock: stays down over lifts, a tap ends it", still_held && still2 && last_button() == 0 && btn_count(1) == 1, "held", still_held, still2);
}

static void click_tests(void)
{
    fresh();
    finger(0, 50, 40); step(); F.buttons = 1; step(); F.buttons = 0; step(); lift_all(); step(); idle(300);
    check("click with one finger: left, and no tap", btn_count(1) == 1 && count(TPE_BUTTON) == 2, "n", count(TPE_BUTTON), 0);

    fresh();
    finger(0, 45, 40); finger(1, 62, 40); step(); F.buttons = 1; step(); F.buttons = 0; step(); lift_all(); step();
    check("click with two fingers: right", btn_count(2) == 1, "r", btn_count(2), 0);

    fresh();
    finger(0, 40, 40); finger(1, 55, 38); finger(2, 70, 40); step(); F.buttons = 1; step(); F.buttons = 0; step(); lift_all(); step();
    check("click with three fingers: middle", btn_count(4) == 1, "m", btn_count(4), 0);

    fresh();
    finger(0, 30, 20); finger(1, 80, 66); step(); idle(100); F.buttons = 1; step(); F.buttons = 0; step();
    check("a thumb far below does not make a right click", btn_count(1) == 1 && btn_count(2) == 0, "l", btn_count(1), btn_count(2));

    fresh();
    C.click_method = TPE_CLICK_CORNER;
    finger(0, 105, 66); step(); F.buttons = 1; step(); F.buttons = 0; step();
    check("corner: bottom right is right click", btn_count(2) == 1, "r", btn_count(2), 0);

    fresh();
    C.click_method = TPE_CLICK_AREAS;
    finger(0, 58, 66); step(); F.buttons = 1; step(); F.buttons = 0; step(); lift_all(); step();
    finger(0, 90, 66); step(); F.buttons = 1; step(); F.buttons = 0; step(); lift_all(); step();
    finger(0, 20, 66); finger(1, 30, 66); step(); F.buttons = 1; step(); F.buttons = 0; step();
    check("areas: middle, right, left", btn_count(4) == 1 && btn_count(2) == 1 && btn_count(1) == 1, "m r", btn_count(4), btn_count(2));

    // press with a resting thumb, move with the other finger
    fresh();
    finger(0, 60, 66); step(); F.buttons = 1; step(); idle(50);
    finger(1, 40, 25); step(); slide(1, 30, 5, 40);
    int moved = sum_a(TPE_MOVE);
    F.buttons = 0; step();
    check("click and drag with a second finger", moved > 200 && btn_count(1) == 1 && last_button() == 0, "px", moved, 0);
}

static void rest_palm_tests(void)
{
    fresh();
    finger(0, 58, 65); step(); idle(500);      // thumb resting low
    finger(1, 30, 25); step(); slide(1, 30, 0, 40);
    check("a resting thumb does not freeze the pointer", sum_a(TPE_MOVE) > 200 && count(TPE_SCROLL) == 0 && count(TPE_PINCH_BEGIN) == 0, "px", sum_a(TPE_MOVE), count(TPE_SCROLL));

    fresh();
    finger(1, 30, 25); step(); idle(100); slide(1, 10, 0, 20);
    int a = sum_a(TPE_MOVE);
    finger(0, 60, 66); step();                 // the thumb lands while moving
    slide(1, 20, 0, 40);
    int b = sum_a(TPE_MOVE) - a;
    check("a thumb landing while moving does not jump or stop it", b > 150 && b < 320 && count(TPE_SCROLL) == 0, "px", b, a);

    fresh();
    finger(0, 3, 30); step(); slide(0, 0, 20, 30); lift_all(); step(); idle(300);
    check("palm at the edge: nothing", count(TPE_MOVE) == 0 && count(TPE_BUTTON) == 0, "moves", count(TPE_MOVE), count(TPE_BUTTON));

    fresh();
    finger(0, 4, 30); step(); slide(0, 25, 0, 14);
    check("a finger coming in from the edge is a finger", count(TPE_MOVE) > 0, "moves", count(TPE_MOVE), 0);

    fresh();
    F.c[0].palm = 1;
    finger(0, 40, 30); F.c[0].palm = 1; step(); slide(0, 10, 0, 20);
    lift_all(); step(); idle(300);
    check("the pad's palm flag", count(TPE_MOVE) == 0 && count(TPE_BUTTON) == 0, "moves", count(TPE_MOVE), 0);

    fresh();
    F.c[0].major = MM(30);
    finger(0, 40, 30); step(); slide(0, 10, 0, 20);
    check("a large contact is a palm", count(TPE_MOVE) == 0, "moves", count(TPE_MOVE), 0);

    fresh();
    finger(0, 3, 50); step(); idle(300);        // a palm on the left edge
    finger(1, 60, 30); step(); slide(1, 25, 0, 30);
    check("the pointer moves while a palm lies at the edge", sum_a(TPE_MOVE) > 150, "px", sum_a(TPE_MOVE), 0);
}

static void scroll_tests(void)
{
    fresh();
    finger(0, 45, 20); finger(1, 65, 22); step(); slide2(0, 30, 40);
    int v = sum_b(TPE_SCROLL);
    check("two finger scroll down: 3 mm a notch", v > 1100 && v < 1300 && sum_a(TPE_SCROLL) == 0 && count(TPE_MOVE) == 0, "v h", v, sum_a(TPE_SCROLL));
    lift_all(); step();
    int i = find(TPE_SCROLL_END);
    check("scroll end with the speed", i >= 0 && ev[i].b > 2000 && ev[i].a == 0, "speed", i >= 0 ? ev[i].b : -1, 0);

    fresh();
    finger(0, 45, 20); finger(1, 65, 22); step(); slide2(5, 30, 40);
    check("drift does not scroll sideways (axis lock)", sum_a(TPE_SCROLL) == 0 && sum_b(TPE_SCROLL) > 1100, "h v", sum_a(TPE_SCROLL), sum_b(TPE_SCROLL));

    fresh();
    finger(0, 30, 30); finger(1, 50, 32); step(); slide2(30, -2, 40);
    check("horizontal scroll", sum_a(TPE_SCROLL) > 1100 && sum_b(TPE_SCROLL) == 0, "h v", sum_a(TPE_SCROLL), sum_b(TPE_SCROLL));

    fresh();
    finger(0, 30, 20); finger(1, 50, 22); step(); slide2(20, 20, 40);
    check("diagonal stays free", sum_a(TPE_SCROLL) > 600 && sum_b(TPE_SCROLL) > 600, "h v", sum_a(TPE_SCROLL), sum_b(TPE_SCROLL));

    fresh();
    C.natural = 1;
    finger(0, 45, 20); finger(1, 65, 22); step(); slide2(0, 30, 40);
    check("natural scrolling turns it round", sum_b(TPE_SCROLL) < -1100, "v", sum_b(TPE_SCROLL), 0);

    fresh();
    finger(0, 45, 20); finger(1, 65, 22); step(); slide2(0, 10, 20); lift(0); step();
    int m0 = count(TPE_MOVE);
    slide(1, 1, 1, 5);
    check("the finger left after a scroll does not jerk the pointer", count(TPE_MOVE) == m0, "moves", count(TPE_MOVE), m0);

    // fingers that arrive one after the other still scroll
    fresh();
    finger(0, 45, 30); step(); step_ms(30); finger(1, 65, 32); step(); slide2(0, 20, 30);
    check("fingers landing 40 ms apart scroll", count(TPE_SCROLL) > 5 && count(TPE_PINCH_BEGIN) == 0, "n", count(TPE_SCROLL), 0);
}

static void edge_tests(void)
{
    fresh();
    finger(0, 5, 20); finger(1, 30, 22); step(); slide2(0, 25, 30);
    check("two finger scroll with a finger at the edge", sum_b(TPE_SCROLL) > 800 && count(TPE_MOVE) == 0, "v m", sum_b(TPE_SCROLL), count(TPE_MOVE));

    fresh();
    finger(0, 45, 20); step(); step_ms(16); finger(1, 65, 22); step(); slide2(0, 30, 40);
    check("fingers landing apart: no pointer drift before the scroll", sum_a(TPE_MOVE) == 0 && sum_b(TPE_MOVE) == 0 && count(TPE_SCROLL) > 10, "m", count(TPE_MOVE), count(TPE_SCROLL));
}

static void gesture_tests(void)
{
    fresh();
    finger(0, 40, 30); finger(1, 55, 28); finger(2, 70, 30); step();
    for (int i = 1; i <= 30; i++) { finger(0, 40 - i, 30); finger(1, 55 - i, 28); finger(2, 70 - i, 30); step(); }
    lift_all(); step();
    int b = find(TPE_SWIPE_BEGIN), e = find(TPE_SWIPE_END);
    check("three finger swipe left, live", b >= 0 && ev[b].a == 3 && count(TPE_SWIPE_UPDATE) > 20 && sum_a(TPE_SWIPE_UPDATE) < -27000 && e > b, "dx um", sum_a(TPE_SWIPE_UPDATE), count(TPE_SWIPE_UPDATE));
    check("swipe end speed", e >= 0 && ev[e].a == 0 && ev[e].b < -80000, "speed", e >= 0 ? ev[e].b : 0, 0);
    check("a swipe moves no pointer and clicks nothing", count(TPE_MOVE) == 0 && count(TPE_BUTTON) == 0 && count(TPE_SCROLL) == 0, "m b", count(TPE_MOVE), count(TPE_BUTTON));

    fresh();
    finger(0, 40, 50); step(); step_ms(8); finger(1, 55, 48); finger(2, 70, 50); step(); step_ms(8);
    finger(3, 85, 52); step();
    for (int i = 1; i <= 25; i++) { finger(0, 40, 50 - i); finger(1, 55, 48 - i); finger(2, 70, 50 - i); finger(3, 85, 52 - i); step(); }
    b = find(TPE_SWIPE_BEGIN);
    check("four finger swipe up", b >= 0 && ev[b].a == 4 && sum_b(TPE_SWIPE_UPDATE) < -20000, "dy", sum_b(TPE_SWIPE_UPDATE), b >= 0 ? ev[b].a : 0);
    // lifting in steps must not restart it
    lift(3); step(); lift(2); step(); slide(0, 0, -5, 3); lift_all(); step(); idle(300);
    check("uneven lifting: one swipe, no scroll, no click", count(TPE_SWIPE_BEGIN) == 1 && count(TPE_SWIPE_END) == 1 && count(TPE_SCROLL) == 0 && count(TPE_BUTTON) == 0, "n", count(TPE_SWIPE_BEGIN), count(TPE_SWIPE_END));

    fresh();
    finger(0, 50, 36); finger(1, 66, 36); step();
    for (int i = 1; i <= 30; i++) { finger(0, 50 - i * 0.4, 36); finger(1, 66 + i * 0.4, 36); step(); }
    int last = -1;
    for (int i = 0; i < nev; i++) if (ev[i].type == TPE_PINCH_UPDATE) last = i;
    check("pinch out", find(TPE_PINCH_BEGIN) >= 0 && count(TPE_SCROLL) == 0 && last >= 0 && ev[last].c > 65536 * 2, "scale", last >= 0 ? ev[last].c * 100 / 65536 : 0, 0);
    lift_all(); step();
    check("pinch ends", count(TPE_PINCH_END) == 1, "n", count(TPE_PINCH_END), 0);

    fresh();
    finger(0, 40, 36); finger(1, 80, 36); step();
    for (int i = 1; i <= 30; i++) { finger(0, 40 + i * 0.4, 36); finger(1, 80 - i * 0.4, 36); step(); }
    for (int i = 0; i < nev; i++) if (ev[i].type == TPE_PINCH_UPDATE) last = i;
    check("pinch in", find(TPE_PINCH_BEGIN) >= 0 && ev[last].c < 65536 * 3 / 4, "scale", ev[last].c * 100 / 65536, 0);

    fresh();
    finger(0, 50, 36); finger(1, 66, 36); step(); idle(250);
    check("two fingers held still: hold begins", count(TPE_HOLD_BEGIN) == 1, "n", count(TPE_HOLD_BEGIN), 0);
    lift_all(); step(); idle(300);
    check("hold ends, not cancelled, and is no tap", count(TPE_HOLD_END) == 1 && ev[find(TPE_HOLD_END)].a == 0 && count(TPE_BUTTON) == 0, "b", count(TPE_BUTTON), 0);

    fresh();
    finger(0, 40, 30); finger(1, 55, 28); finger(2, 70, 30); step();
    for (int i = 1; i <= 10; i++) { finger(0, 40 - i, 30); finger(1, 55 - i, 28); finger(2, 70 - i, 30); step(); }
    struct tpe_event e2[8];
    int k = tpe_reset(&S, e2, 8), cancelled = 0;
    for (int i = 0; i < k; i++) cancelled |= e2[i].type == TPE_SWIPE_END && e2[i].a;
    check("reset cancels an open gesture", cancelled, "n", k, 0);

    fresh();
    finger(0, 40, 30); step(); F.buttons = 1; step();
    k = tpe_reset(&S, e2, 8);
    check("reset releases a held button", k == 1 && e2[0].type == TPE_BUTTON && e2[0].a == 0, "n", k, 0);
}

int main(void)
{
    pointer_tests();
    tap_tests();
    click_tests();
    rest_palm_tests();
    scroll_tests();
    edge_tests();
    gesture_tests();
    printf("[tp_engine] %d/%d %s\n", total - fails, total, fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}

// end of file.
