// host test of the page flip logic against a register model, not part of the kernel build. it
// checks that every shown frame matches the copy path byte for byte and that a missing cache
// flush is noticed. -DBREAK=n breaks a rule on purpose and must fail.
#define FLIP_CHAIN_HOST 1
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "flip_model.h"

#ifndef BREAK
#define BREAK 0
#endif

using namespace FlipChain;
static int g_fail = 0; static long g_pass = 0;
#define CHECK(c, ...) do { if (c) g_pass++; else { if (g_fail++ < 12) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

constexpr int W = 64, H = 40;
typedef uint32_t Pic[H][W];
static Pic pix[3], ram[3], sent[3], ref_back, ref_front;
static const uint32_t SURF[3] = { 0x40100000, 0x42100000, 0x44100000 };
static const uint32_t FW = 0xFF000000;
static PipeModel M;
static Chain C;
static Flipper F;
static long g_taken = 0, g_carried = 0, g_dropped = 0;

static uint32_t rnd() { static uint64_t s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 16); }
static int idx(uint32_t surf) { for (int i = 0; i < 3; i++) if (SURF[i] == surf) return i; return -1; }
static uint32_t mrd(uint32_t o) { return M.Rd(o); }
static void mwr(uint32_t o, uint32_t v) { M.Wr(o, v); }

static void took(uint32_t surf) {
    int k = idx(surf);
    if (k < 0) return;
    g_taken++;
    CHECK(!memcmp(ram[k], sent[k], sizeof(Pic)), "the panel took buffer %d and its ram is not the picture that was sent", k);
}
static void writable(int k) { CHECK(k != idx(M.surflive) && !(M.pending && k == idx(M.surf)), "wrote into buffer %d while the panel owns it", k); }

static void copy(int d, int s, Box b) {
    writable(d);
    for (int y = b.y0; y < b.y1; y++) for (int x = b.x0; x < b.x1; x++) { pix[d][y][x] = ram[d][y][x] = pix[s][y][x]; g_carried++; }
}
static void flush(int k, Box b) {   // whole 16 pixel lines, like the cache does it
    for (int y = b.y0; y < b.y1; y++) for (int x = b.x0 & ~15; x < ((b.x1 + 15) & ~15); x++) ram[k][y][x] = pix[k][y][x];
}
static void touch(const Region* painted) {
    if (!C.carry) return;
    Region before = C.stale[C.back];
    Pieces p;
    C.Carry(painted, &p);
#if BREAK == 1
    p.n = p.n ? p.n - 1 : 0;       // one box of the carry-over forgotten
#endif
    if (painted)                    // whatever is left out must be painted: make it ugly first
        for (int i = 0; i < before.n; i++) for (int c = 0; c < painted->n; c++) {
            Box a = before.b[i], b = painted->b[c];
            Box q = { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 };
            if (Empty(q)) continue;
            for (int y = q.y0; y < q.y1; y++) for (int x = q.x0; x < q.x1; x++) { pix[C.back][y][x] = 0xBADBAD; g_dropped++; }
        }
    for (int i = 0; i < p.n; i++) copy(C.back, C.cur, p.b[i]);
}
static Box rbox() {
    int x0 = (int)(rnd() % W), y0 = (int)(rnd() % H);
    int w = 1 + (int)(rnd() % (rnd() % 4 ? 12 : W)), h = 1 + (int)(rnd() % (rnd() % 4 ? 8 : H));
    return C.Clip(Box{ x0, y0, x0 + w, y0 + h });
}
static Flipper::Got send(const Region& d) {
    int k = C.back;
#if BREAK != 2
    for (int i = 0; i < d.n; i++) flush(k, d.b[i]);
#endif
    memcpy(sent[k], ref_front, sizeof(Pic));
    CHECK(!memcmp(pix[k], ref_front, sizeof(Pic)), "buffer %d is not the picture of the copy path", k);
    Flipper::Got g = F.Arm(SURF[k]);
    if (g == Flipper::WAITING) {
        Region dd = d;
#if BREAK == 3
        if (dd.n > 1) dd.n--;      // damage lost on the way to the other buffers
#endif
        C.Sent(dd);
    }
    return g;
}
static Flipper::Got service() {
    Flipper::Got g = F.Poll();
    if (g == Flipper::TAKEN) {
        C.Shown(idx(F.last_surf));
        if (C.queued.n) { Region q = C.queued; return send(q); }
    }
    return g;
}
static void frame() {
    Region dmg; dmg.Clear();
    int n = rnd() % 9 == 0 ? 70 : (int)(rnd() % 6);
    for (int i = 0; i < n; i++) dmg.Add(rbox());
    if (rnd() % 12 == 0) dmg.Add(C.Whole());
    bool declared = rnd() % 3 != 0;
    if (dmg.n && declared) touch(&dmg); else if (dmg.n || rnd() % 2) touch(nullptr);
    if (dmg.n) writable(C.back);
    for (int i = 0; i < dmg.n; i++) {
        uint32_t v = rnd();
        for (int y = dmg.b[i].y0; y < dmg.b[i].y1; y++) for (int x = dmg.b[i].x0; x < dmg.b[i].x1; x++) {
            // half of the frames blend with what is below, like a window shadow. a declared
            // box is painted from the bottom up, so it never reads the old pixel
            uint32_t val = declared ? v + (uint32_t)(x * y) : (v ^ (pix[C.back][y][x] * 31u));
            uint32_t rv = declared ? val : (v ^ (ref_back[y][x] * 31u));
            pix[C.back][y][x] = val; ref_back[y][x] = rv;
        }
    }
    if (!dmg.n) return;
    // the copy path's present: the damage goes to the front buffer
    for (int i = 0; i < dmg.n; i++) for (int y = dmg.b[i].y0; y < dmg.b[i].y1; y++)
        memcpy(&ref_front[y][dmg.b[i].x0], &ref_back[y][dmg.b[i].x0], (size_t)(dmg.b[i].x1 - dmg.b[i].x0) * 4);
    if (F.armed) service();
    dmg.AddAll(C.queued);
    if (F.armed) { F.c.held++; C.queued = dmg; return; }
    send(dmg);
}
static void begin(uint32_t period) {
    M.Init(period, 5000000, FW); M.on_take = took;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) ref_back[y][x] = ref_front[y][x] = rnd();
    memcpy(pix[0], ref_back, sizeof(Pic)); memcpy(ram[0], ref_back, sizeof(Pic)); memcpy(sent[0], ref_back, sizeof(Pic));
    for (int k = 1; k < 3; k++) { memset(pix[k], 0x55, sizeof(Pic)); memset(ram[k], 0x55, sizeof(Pic)); }
    C.Start(W, H);
    F.Begin(Io{ mrd, mwr }, 0, period, FW);
    CHECK(F.Arm(SURF[0]) == Flipper::WAITING, "first arm");
    C.pend = 0;
}
int main() {
    // subtract: exact on random boxes when there is room
    for (int t = 0; t < 20000; t++) {
        C.w = W; C.h = H;
        static uint8_t a[H][W], b[H][W];
        memset(a, 0, sizeof a); memset(b, 0, sizeof b);
        Region in, cut; in.Clear(); cut.Clear();
        int ni = 1 + (int)(rnd() % (t % 10 ? 6 : 64)), nc = (int)(rnd() % (t % 10 ? 6 : 64));
        for (int i = 0; i < ni; i++) in.Add(rbox());
        for (int i = 0; i < nc; i++) cut.Add(rbox());
        for (int i = 0; i < in.n; i++) for (int y = in.b[i].y0; y < in.b[i].y1; y++) for (int x = in.b[i].x0; x < in.b[i].x1; x++) a[y][x] = 1;
        for (int i = 0; i < cut.n; i++) for (int y = cut.b[i].y0; y < cut.b[i].y1; y++) for (int x = cut.b[i].x0; x < cut.b[i].x1; x++) a[y][x] = 0;
        Pieces p; Subtract(in, &cut, &p);
        CHECK(p.n <= Pieces::CAP, "too many pieces %d", p.n);
        for (int i = 0; i < p.n; i++) for (int y = p.b[i].y0; y < p.b[i].y1; y++) for (int x = p.b[i].x0; x < p.b[i].x1; x++) b[y][x] = 1;
        bool miss = false, more = false;
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { if (a[y][x] && !b[y][x]) miss = true; if (!a[y][x] && b[y][x]) more = true; }
        CHECK(!miss, "subtract lost a pixel");
        if (t % 10) CHECK(!more, "subtract kept a pixel it had room to cut");
    }
    // long random runs at several refresh rates and frame speeds
    const uint32_t periods[] = { 4167, 6944, 16667 };
    for (uint32_t per : periods) for (int speed = 0; speed < 4; speed++) {
        begin(per);
        uint64_t t = M.now;
        const uint32_t step = speed == 0 ? 300 : speed == 1 ? per / 2 : speed == 2 ? per : per * 3;
        for (int i = 0; i < 6000 && !g_fail; i++) {
            t += rnd() % (step * 2 + 1);
            M.Run(t);
            Flipper::Got g = service();
            CHECK(g != Flipper::DEAD && g != Flipper::UNDERRUN && g != Flipper::STOLEN, "false alarm %d at step %d (frames %u, %u us)", (int)g, i, F.dead_frames, F.dead_us);
            if (rnd() % 4) frame();
            CHECK(C.back != C.live && C.back != C.pend && C.back >= 0, "drawing into %d, live %d pend %d", C.back, C.live, C.pend);
        }
        for (int i = 0; i < 4; i++) { t += per; M.Run(t); service(); }
        CHECK(!F.armed && !C.queued.n && M.surflive == SURF[C.cur], "the last picture never reached the panel");
        CHECK(!memcmp(ram[C.cur], ref_front, sizeof(Pic)), "the panel's last picture differs from the copy path");
        CHECK(!M.bad_writes, "%u writes to other registers", M.bad_writes);
        CHECK(M.writes == F.c.flips, "%u writes for %u flips", M.writes, F.c.flips);
        CHECK(F.c.latched == F.c.flips, "%u of %u flips taken", F.c.latched, F.c.flips);
        CHECK(F.c.late == 0 || step > 300, "late flips %u", F.c.late);
        CHECK(F.c.fts_ok == F.c.latched, "flip stamps %u of %u", F.c.fts_ok, F.c.latched);
        printf("%5u us, step %5u: flips %5u held %5u skipped %4u late %u latch avg %llu max %u us\n", per, step, F.c.flips, F.c.held, F.c.skipped, F.c.late,
               (unsigned long long)(F.c.latched ? F.c.lat_sum / F.c.latched : 0), F.c.lat_max);
    }
    // a flip that is never taken: noticed within 4 refreshes
    {
        begin(4167); M.stall_after = 5; uint64_t t = M.now; Flipper::Got g = Flipper::NOTHING;
        for (int i = 0; i < 4000; i++) { t += 200; M.Run(t); g = service(); if (g == Flipper::DEAD) break; frame(); }
        CHECK(g == Flipper::DEAD, "a stuck flip went unnoticed");
        CHECK(F.dead_us <= 4167u * 4u, "noticed after %u us", F.dead_us);
        printf("stuck flip: noticed after %u refreshes, %u us\n", F.dead_frames, F.dead_us);
    }
    // the frame counter stands still too (the pipe is gone): the clock notices
    {
        begin(4167); M.Run(M.now + 9000); service(); frame();
        uint64_t stop = M.now; uint64_t f0 = M.frame; Flipper::Got g = Flipper::NOTHING; uint32_t waited = 0;
        for (waited = 0; waited < 200000 && g != Flipper::DEAD; waited += 500) { M.now = stop + waited; M.frame = f0; g = F.Poll(); }
        CHECK(g == Flipper::DEAD && waited < 62000, "a dead pipe took %u us", waited);
    }
    // an underrun reported at flip 7, and one the firmware left behind
    {
        begin(4167); M.underrun_at = 7; uint64_t t = M.now; Flipper::Got g = Flipper::NOTHING; int i = 0;
        for (; i < 4000; i++) { t += 700; M.Run(t); g = service(); if (g == Flipper::UNDERRUN) break; frame(); }
        CHECK(g == Flipper::UNDERRUN && F.bad_status == (1u << 28), "the underrun went unnoticed");
        M.Init(4167, 1000, FW); M.status = 1u << 31; F.Begin(Io{ mrd, mwr }, 0, 4167, FW);
        CHECK(!F.Underrun(), "an old underrun bit counts as new");
        M.status |= 1u << 27; CHECK(F.Underrun(), "a new bit next to an old one was missed");
    }
    // another driver moved the plane: nothing is written
    {
        begin(4167); M.Run(M.now + 9000); service(); M.surf = 0x12340000; uint32_t w0 = M.writes;
        CHECK(F.Arm(SURF[1]) == Flipper::STOLEN && M.writes == w0, "wrote a plane somebody else moved");
    }
    // the laptop's own register values are accepted, with the ggtt entry as the cursor probe
    // found it; anything that would make a bare surface write wrong is refused.
    {
        PlaneRegs ok{};
        ok.pwr_state = 0xfc0f; ok.srd_ctl = 0x00100001; ok.psr2_ctl = 0x00004811;
        ok.transconf[0] = 0xc0000000; ok.transconf[3] = 0xffffffff;
        ok.ctl[0] = 0x84000008; for (int i = 1; i < 5; i++) ok.ctl[i] = 8;
        ok.stride = 160; ok.size = 0x063f09ff; ok.surf = ok.surflive = 0xff000000;
        ok.gsm_base = 0x70000000; ok.fb_phys = 0x70800000; ok.first_pte = 0x00800000ull | 3;
        CHECK(!PlaneRefusal(ok), "the laptop's plane is refused: %s", PlaneRefusal(ok));
        int n = 0;
        auto no = [&](auto change) { PlaneRegs r = ok; change(r); CHECK(PlaneRefusal(r) != nullptr, "case %d accepted", n); n++; };
        no([](PlaneRegs& r) { r.pwr_state = 1; });
        no([](PlaneRegs& r) { r.dc_state = 2; });
        no([](PlaneRegs& r) { r.srd_ctl |= 1u << 31; });
        no([](PlaneRegs& r) { r.psr2_ctl |= 1u << 31; });
        no([](PlaneRegs& r) { r.fbc_a = 1u << 31; });
        no([](PlaneRegs& r) { r.transconf[1] = 0xc0000000; });
        no([](PlaneRegs& r) { r.transconf[0] = 0; });
        no([](PlaneRegs& r) { r.ctl[0] &= 0x7fffffff; });
        no([](PlaneRegs& r) { r.ctl[0] |= 1u << 10; });
        no([](PlaneRegs& r) { r.ctl[0] |= 1u << 20; });
        no([](PlaneRegs& r) { r.ctl[0] |= 1u << 9; });
        no([](PlaneRegs& r) { r.ctl[0] = 0x82000008; });
        no([](PlaneRegs& r) { r.ctl[2] = 0x84000008; });
        no([](PlaneRegs& r) { r.offset = 16; });
        no([](PlaneRegs& r) { r.pos = 1; });
        no([](PlaneRegs& r) { r.surflive = 0x40100000; });
        no([](PlaneRegs& r) { r.surf = r.surflive = 0xff000004; });
        no([](PlaneRegs& r) { r.first_pte &= ~1ull; });
        no([](PlaneRegs& r) { r.first_pte += 0x1000; });
        no([](PlaneRegs& r) { r.first_pte &= ~2ull; });
        printf("plane check: the laptop's registers accepted, %d wrong ones refused\n", n);
    }
    // vblank age
    { begin(4167); uint32_t a = 0; M.Run(M.now + 4167 * 10 + 1234); CHECK(F.SinceVblank(&a) && a == 1234, "vblank age %u", a); }
    printf("pictures taken by the panel %ld, pixels carried over %ld, left out because painted again %ld\n", g_taken, g_carried, g_dropped);
    printf("%s: %ld checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
    return g_fail != 0;
}

// end of file.
