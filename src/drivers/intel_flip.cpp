// the direct page flip: see intel_flip.h. the logic is in flip_chain.h, this file is
// the memory, the registers, the compositor hooks and the log.
#include "intel_flip.h"
#include "flip_chain.h"
#include "flip_model.h"
#include "intel_accel.h"
#include "dp_edid_decode.h"
#include "graphics.h"
#include "outputs.h"
#include "serial.h"
#include "cpu_detect.h"
#include "../kernel/kimage.h"
#include "../kernel/pmm.h"
#include "../proc/spinlock.h"
#include "../ui/frame_pacer.h"
#include "../ui/magnifier.h"
#include "../ui/boot_anim.h"
#include "../ui/blit_simd.h"
#include "../ui/ap_help.h"
#include "../system/setup_screen.h"

extern volatile bool g_kscreen_hold;   // system/error_screen.cpp

namespace {

using namespace FlipChain;
using DpEdid::Txt;
constexpr int N = Chain::N;

struct Ln {
    char b[400];
    Txt t;
    Ln() : t(b, sizeof(b)) {}
    void go() { SerialLogger::Log("[igpu-flip] "); SerialLogger::Log(b); SerialLogger::Log("\r\n"); }
};
void say(const char* s) { Ln l; l.t.s(s); l.go(); }

// flags
bool g_want = false, g_test = false, g_script = false, g_model = false, g_verify = false, g_poison = false, g_no_phase = false;
uint32_t g_test_hz = 240, g_test_stall = 0, g_test_underrun = 0;

Spinlock g_lk;
Chain g_c;
Flipper g_f;
PipeModel g_m;
volatile uint8_t* g_mmio = nullptr;
uint32_t g_surf_reg = 0, g_blocked = 0;

volatile bool g_active = false;
bool g_dead = false;                  // a flip failed: no more of it this boot
volatile bool g_off_req = false;
char g_off_why[64];
bool g_alloc = false;
uint8_t* g_buf[N];                    // what the compositor draws into
uint32_t g_surf[N];
uint8_t* g_seen[N];                   // vm: the memory as the display sees it
uint8_t* g_mirror = nullptr;          // vm: the screen as the copy path would leave it
int g_w = 0, g_h = 0;
uint32_t g_pitch = 0;
size_t g_bytes = 0;
uint32_t g_fw_surf = 0;               // the firmware's surface
uint32_t g_mhz = 60000;
uint64_t g_next_try = 0;              // ns
bool g_ok_once = false;
char g_last_why[64];
uint64_t g_check_back = 0;            // look once more after the firmware surface went back

// what this window did, and forever
struct Win {
    uint64_t t0;
    uint32_t frm0, now0;
    uint32_t shows; uint64_t show_ns, show_max;
    uint32_t carries; uint64_t carry_ns, carry_max;
    uint64_t flush_px, carry_px, saved_px;
    uint32_t phase_ok, phase_bad;
} g_wn;
struct Tot { uint64_t bytes, flips, full, held; } g_tot;
struct GuiWin { uint32_t flips, held, fails, lat_max; uint64_t bytes, ns; } g_gw;
uint32_t g_missed = 0, g_underruns = 0;    // either one ends the flip
bool g_clwb = false, g_clopt = false;     // read once at boot, the rows run on another cpu too
uint32_t g_ver_frames = 0, g_ver_bad = 0, g_ver_poison = 0, g_ver_shown_bad = 0;

inline uint64_t now_ns() { return FramePacer::NowNs(); }

// registers: the chip, or the model
uint32_t hw_rd(uint32_t off) { return *(volatile uint32_t*)(g_mmio + off); }
void hw_wr(uint32_t off, uint32_t v) {
    if (off != g_surf_reg) { g_blocked++; return; }   // nothing else, ever
    *(volatile uint32_t*)(g_mmio + off) = v;
    __asm__ __volatile__("" ::: "memory");
}
uint32_t md_rd(uint32_t off) { g_m.Run(now_ns() / 1000u); return g_m.Rd(off); }
void md_wr(uint32_t off, uint32_t v) { g_m.Run(now_ns() / 1000u); g_m.Wr(off, v); }
Io io() { return g_test ? Io{ md_rd, md_wr } : Io{ hw_rd, hw_wr }; }

int index_of(uint32_t surf) {
    for (int i = 0; i < N; i++) if ((g_surf[i] & 0xFFFFF000u) == (surf & 0xFFFFF000u)) return i;
    return -1;
}

// the model's panel starts showing a buffer: what was written back of it goes onto the
// vm's screen. a buffer that changed after it was sent shows as a difference.
void md_take(uint32_t surf) {
    int k = index_of(surf);
    uint8_t* fb = Graphics::GetFrontBuffer();
    if (k < 0 || !fb || !g_model) return;
    if (g_verify) {
        for (int y = 0; y < g_h; y++)
            if (memcmp(g_seen[k] + (size_t)y * g_pitch, g_buf[k] + (size_t)y * g_pitch, (size_t)g_w * 4)) { g_ver_shown_bad++; break; }
    }
    for (int y = 0; y < g_h; y++)
        BlitSIMD::CopyNT(fb + (size_t)y * g_pitch, g_seen[k] + (size_t)y * g_pitch, (size_t)g_w * 4);
    __asm__ __volatile__("sfence" ::: "memory");
}

// rows of one box, split with an idle cpu when it is large
struct RowJob { int d, s, x0, x1; };
void flush_rows(void* p, int ya, int yb, bool) {
    RowJob* j = (RowJob*)p;
    for (int y = ya; y < yb; y++) {
        const uint8_t* a = g_buf[j->d] + (size_t)y * g_pitch + (size_t)j->x0 * 4;
        const uint8_t* e = g_buf[j->d] + (size_t)y * g_pitch + (size_t)j->x1 * 4;
        if (g_clwb)         for (; a < e; a += 64) __asm__ __volatile__("clwb (%0)" :: "r"(a) : "memory");
        else if (g_clopt)   for (; a < e; a += 64) __asm__ __volatile__("clflushopt (%0)" :: "r"(a) : "memory");
        else              for (; a < e; a += 64) __asm__ __volatile__("clflush (%0)" :: "r"(a) : "memory");
        if (g_model) memcpy(g_seen[j->d] + (size_t)y * g_pitch + (size_t)j->x0 * 4,
                           g_buf[j->d] + (size_t)y * g_pitch + (size_t)j->x0 * 4, (size_t)(j->x1 - j->x0) * 4);
    }
    __asm__ __volatile__("sfence" ::: "memory");
}
void copy_rows(void* p, int ya, int yb, bool) {
    RowJob* j = (RowJob*)p;
    const size_t off = (size_t)j->x0 * 4, n = (size_t)(j->x1 - j->x0) * 4;
    for (int y = ya; y < yb; y++) {
        const size_t r = (size_t)y * g_pitch + off;
        BlitSIMD::CopyNT(g_buf[j->d] + r, g_buf[j->s] + r, n);
        if (g_model) memcpy(g_seen[j->d] + r, g_buf[j->s] + r, n);
    }
    __asm__ __volatile__("sfence" ::: "memory");
}
// whole cache lines: 16 pixels, the pitch is a multiple of 64 bytes
uint64_t rows(void (*fn)(void*, int, int, bool), int d, int s, const Box& b) {
    RowJob j{ d, s, b.x0 & ~15, (b.x1 + 15) & ~15 };
    if (j.x1 > (int)(g_pitch / 4)) j.x1 = (int)(g_pitch / 4);
    const uint64_t px = (uint64_t)(j.x1 - j.x0) * (uint64_t)(b.y1 - b.y0);
    if (px < 400000 || !WMMotion::ParallelRows(fn, &j, b.y0, b.y1)) fn(&j, b.y0, b.y1, false);
    return px;
}

// the back buffer is about to be drawn or read: give it what it misses. painted lists
// boxes the frame repaints from the wallpaper up, null when that is not known.
void carry_locked(const Region* painted) {
    if (!g_c.carry) return;
    uint64_t t0 = now_ns();
    static Pieces p;
    static Region had;
    const uint64_t all = g_c.stale[g_c.back].Sum();
    if (g_poison) had = g_c.stale[g_c.back];
    g_c.Carry(painted, &p);
    uint64_t px = 0;
    for (int i = 0; i < p.n; i++) px += rows(copy_rows, g_c.back, g_c.cur, p.b[i]);
    if (g_poison && painted) {
        // vm: what is left out turns pink. a pink pixel in a sent picture is a place the
        // frame promised to paint and did not.
        for (int i = 0; i < had.n; i++) for (int c = 0; c < painted->n; c++) {
            Box a = had.b[i]; const Box& b = painted->b[c];
            if (a.x0 < b.x0) a.x0 = b.x0;
            if (a.y0 < b.y0) a.y0 = b.y0;
            if (a.x1 > b.x1) a.x1 = b.x1;
            if (a.y1 > b.y1) a.y1 = b.y1;
            for (int y = a.y0; y < a.y1; y++) {
                uint32_t* r = (uint32_t*)(g_buf[g_c.back] + (size_t)y * g_pitch);
                for (int x = a.x0; x < a.x1; x++) r[x] = 0xFFFF00FEu;
            }
        }
    }
    Graphics::SetBackStale(false);
    uint64_t dt = now_ns() - t0;
    g_wn.carries++; g_wn.carry_ns += dt;
    if (dt > g_wn.carry_max) g_wn.carry_max = dt;
    g_wn.carry_px += px;
    if (all > px) g_wn.saved_px += all - px;
    g_tot.bytes += px * 4; g_gw.bytes += px * 4;
}

void turn_back() {   // the compositor draws into g_c.back from here on
    Graphics::SetFlipBack(g_buf[g_c.back]);
    Graphics::SetBackStale(g_c.carry);
}

// can a frame go out this way right now?
bool usable(char* why, int n) {
    if (!Graphics::FlipUsable(why, n)) return false;
    Txt w(why, n);
    if (Graphics::ToneSignature()) { w.s("night light, dim or a colour filter"); return false; }
    if (Magnifier::IsOn()) { w.s("magnifier"); return false; }
    if (Graphics::MultiActive() || Outputs::Connected() > 1) { w.s("more than one output"); return false; }
    if (Graphics::AuxPresentHooked()) { w.s("another driver shows the picture too"); return false; }
    if (SetupScreen::IsOpen()) { w.s("setup"); return false; }
    if (BootAnim::Active() || BootAnim::CoversScreen()) { w.s("start or shutdown film"); return false; }
    if (IntelAccel::OtherFlipActive()) { w.s("the old flip or zero-copy is on"); return false; }
    if (g_alloc && (Graphics::GetWidth() != g_w || Graphics::GetHeight() != g_h || Graphics::GetPitch() != g_pitch)) {
        w.s("screen size changed"); return false;
    }
    return true;
}

void window_reset() {
    g_wn = Win{};
    g_wn.t0 = now_ns();
    g_wn.frm0 = g_f.R(F_FRMCNT);
    g_wn.now0 = g_f.io.rd(R_NOW);
    g_f.c = Counts{};
}

void report(const char* tag) {
    const Counts& c = g_f.c;
    const uint32_t frames = g_f.R(F_FRMCNT) - g_wn.frm0, us = g_f.io.rd(R_NOW) - g_wn.now0;
    const uint32_t sh = g_wn.shows ? g_wn.shows : 1, ca = g_wn.carries ? g_wn.carries : 1;
    Ln l;
    l.t.s(tag); l.t.s(" flips="); l.t.d(c.flips); l.t.s(" latched="); l.t.d(c.latched); l.t.s(" late="); l.t.d(c.late);
    l.t.s(" held="); l.t.d(c.held); l.t.s(" repeated="); l.t.d(c.skipped); l.t.s(" missed="); l.t.d(g_missed); l.t.s(" underruns="); l.t.d(g_underruns);
    l.t.s(" | present avg="); l.t.d(g_wn.show_ns / sh / 1000); l.t.s(" max="); l.t.d(g_wn.show_max / 1000);
    l.t.s(" us, carry avg="); l.t.d(g_wn.carry_ns / ca / 1000); l.t.s(" max="); l.t.d(g_wn.carry_max / 1000);
    l.t.s(" us | per flip kB: written back "); l.t.d(g_wn.flush_px * 4 / 1024 / sh);
    l.t.s(", carried "); l.t.d(g_wn.carry_px * 4 / 1024 / sh); l.t.s(", carry saved "); l.t.d(g_wn.saved_px * 4 / 1024 / sh);
    l.t.s(" | latch avg="); l.t.d(c.latched ? c.lat_sum / c.latched : 0); l.t.s(" max="); l.t.d(c.lat_max); l.t.s(" us stamps=");
    l.t.d(c.fts_ok); l.t.s(" | panel "); l.t.hz(us ? (uint32_t)((uint64_t)frames * 1000000000ull / us) : 0);
    l.t.s(" Hz, frames started on vblank "); l.t.d(g_wn.phase_ok); l.t.s(" not "); l.t.d(g_wn.phase_bad);
    l.t.s(" pace "); l.t.d(FramePacer::CurrentHz());
    l.t.s(" status 0x"); l.t.x(g_f.R(F_STATUS), 8);
    if (g_blocked) { l.t.s(" BLOCKED WRITES "); l.t.d(g_blocked); }
    l.go();
    if (g_verify) {
        Ln v; v.t.s("verify: pictures "); v.t.d(g_ver_frames); v.t.s(" differ from the copy path "); v.t.d(g_ver_bad);
        v.t.s(", unpainted "); v.t.d(g_ver_poison); v.t.s(", changed or not written back when shown "); v.t.d(g_ver_shown_bad);
        v.t.s(", model writes "); v.t.d(g_m.writes); v.t.s(" to other registers "); v.t.d(g_m.bad_writes); v.go();
    }
}

// everything back to the copy path: the newest picture into the compositor's own back
// buffer and into the firmware framebuffer, then the plane goes back to that.
void stop_locked(const char* why, bool failed, bool touch_regs = true) {
    if (!g_active) return;
    report("until now");
    carry_locked(nullptr);
    const uint8_t* from = g_buf[g_c.back];
    Graphics::SetBackStale(false);
    Graphics::SetBackTouchHook(nullptr);
    Graphics::SetFlipBack(nullptr);
    uint8_t* home = Graphics::GetBackBuffer();
    if (home) memcpy(home, from, g_bytes);
    Graphics::SetFlipHooks(nullptr, nullptr);   // marks the whole screen for the copy path
    FramePacer::SetVblankSource(nullptr);
    g_active = false;
    if (!Graphics::ToneSignature() && !Magnifier::IsOn()) Graphics::CopyBackToFront();
    const uint32_t shown = g_f.R(F_SURFLIVE);
    if (touch_regs) g_f.io.wr(g_f.base + F_SURF, g_fw_surf);
    g_f.armed = false;
    g_ok_once = false;
    g_next_try = now_ns() + 500000000ull;
    g_check_back = touch_regs ? now_ns() + 60000000ull : 0;
    if (failed) { g_dead = true; g_gw.fails++; }
    Ln l;
    l.t.s(failed ? "FAILED, back to copying for this boot: " : "back to copying: "); l.t.s(why);
    if (failed) {
        l.t.s(" | waited "); l.t.d(g_f.dead_us); l.t.s(" us and "); l.t.d(g_f.dead_frames); l.t.s(" refreshes, surface asked 0x");
        l.t.x(g_f.last_surf, 8); l.t.s(" shown 0x"); l.t.x(shown, 8); l.t.s(" plane 0x"); l.t.x(g_f.R(F_CTL), 8);
        l.t.s(" pipe 0x"); l.t.x(g_f.R(F_TRANSCONF), 8); l.t.s(" line "); l.t.d(g_f.R(F_DSL) & 0xFFFFF);
        l.t.s(" underrun bits 0x"); l.t.x(g_f.bad_status, 8); l.t.s(" live 0x"); l.t.x(g_f.bad_isr, 8);
    }
    l.go();
}

// true while the path stays on
bool handle(Flipper::Got g) {
    switch (g) {
    case Flipper::DEAD: g_missed++; stop_locked("the display did not take a flip", true); return false;
    case Flipper::UNDERRUN: g_underruns++; stop_locked("the display reported an underrun", true); return false;
    case Flipper::STOLEN: stop_locked("something else moved the plane", true, false); return false;
    default: return true;
    }
}

void verify_locked(const Region& d) {
    const uint8_t* b = g_buf[g_c.back];
    int x0 = g_w, y0 = g_h, x1 = -1, y1 = -1; uint32_t bad = 0, pink = 0;
    bool lines = true;
    for (int i = 0; i < d.n; i++) {
        const Box& q = d.b[i];
        for (int y = q.y0; y < q.y1; y++)
            memcpy(g_mirror + (size_t)y * g_pitch + (size_t)q.x0 * 4, b + (size_t)y * g_pitch + (size_t)q.x0 * 4, (size_t)(q.x1 - q.x0) * 4);
    }
    for (int y = 0; y < g_h; y++) {
        const uint32_t* a = (const uint32_t*)(b + (size_t)y * g_pitch);
        const uint32_t* m = (const uint32_t*)(g_mirror + (size_t)y * g_pitch);
        if (memcmp(g_seen[g_c.back] + (size_t)y * g_pitch, a, (size_t)g_w * 4)) lines = false;
        if (g_poison) for (int x = 0; x < g_w; x++) if (a[x] == 0xFFFF00FEu) pink++;
        if (!memcmp(a, m, (size_t)g_w * 4)) continue;
        for (int x = 0; x < g_w; x++) {
            if (a[x] == m[x]) continue;
            bad++;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    }
    g_ver_frames++;
    if (pink) g_ver_poison++;
    if (bad || !lines) g_ver_bad++;
    if ((bad || !lines || pink) && g_ver_bad + g_ver_poison <= 40) {
        Ln l; l.t.s("verify MISMATCH picture "); l.t.d(g_ver_frames); l.t.s(": "); l.t.d(bad); l.t.s(" px differ from the copy path in (");
        l.t.d((uint64_t)(bad ? x0 : 0)); l.t.c(','); l.t.d((uint64_t)(bad ? y0 : 0)); l.t.s(")-("); l.t.d((uint64_t)(x1 + 1)); l.t.c(','); l.t.d((uint64_t)(y1 + 1));
        l.t.s(") unpainted "); l.t.d(pink); l.t.s(lines ? "" : " LINES NOT WRITTEN BACK"); l.go();
    }
    if (bad) memcpy(g_mirror, b, g_bytes);
}

// the finished picture in the back buffer goes to the display
bool send_locked(const Region& d) {
    const uint64_t t0 = now_ns();
    uint64_t px = 0;
    for (int i = 0; i < d.n; i++) px += rows(flush_rows, g_c.back, g_c.back, d.b[i]);
    if (g_verify) verify_locked(d);
    __asm__ __volatile__("mfence" ::: "memory");   // the lines are in memory before the surface moves
    if (!handle(g_f.Arm(g_surf[g_c.back]))) return false;
    g_c.Sent(d);
    turn_back();
    const uint64_t dt = now_ns() - t0;
    g_wn.shows++; g_wn.show_ns += dt; g_wn.flush_px += px;
    if (dt > g_wn.show_max) g_wn.show_max = dt;
    g_tot.flips++; g_gw.flips++; g_gw.ns += dt;
    if (d.n == 1 && Has(d.b[0], g_c.Whole())) g_tot.full++;
    return true;
}

// notice a flip that landed. repick: nothing is being drawn, so the buffer the panel
// just gave back may take the place of an older one.
bool poll_locked(bool repick) {
    Flipper::Got g = g_f.Poll();
    if (g != Flipper::TAKEN) return handle(g);
    if (g_f.c.lat_max > g_gw.lat_max) g_gw.lat_max = g_f.c.lat_max;
    const int k = index_of(g_f.last_surf);
    if (repick) { if (g_c.Shown(k)) turn_back(); }
    else { g_c.live = k; if (g_c.pend == k) g_c.pend = -1; }
    return true;
}

bool on_present(const Graphics::Rect* r, int count) {
    SpinLockCpuGuard g(g_lk);
    if (!g_active) return false;
    char why[64];
    if (!usable(why, sizeof(why))) { stop_locked(why, false); return false; }
    static Region d;
    d.Clear();
    if (!r || count <= 0) d.Add(g_c.Whole());
    else for (int i = 0; i < count; i++) d.Add(g_c.Clip(Box{ r[i].x, r[i].y, r[i].x + r[i].w, r[i].y + r[i].h }));
    if (!d.n) return true;
    carry_locked(nullptr);
    if (!poll_locked(false)) return false;
    d.AddAll(g_c.queued);
    if (g_f.armed) {
        // the picture before this one still waits for its vblank. inside a gui frame this
        // one waits too and the next frame is drawn on top of it; every other caller has
        // nobody to finish the job, so it waits here, at most three refreshes.
        if (Graphics::InGuiFrame()) {
            g_c.queued = d;
            g_f.c.held++; g_tot.held++; g_gw.held++;
            return true;
        }
        while (g_f.armed) { __asm__ __volatile__("pause"); if (!poll_locked(false)) return false; }
    }
    return send_locked(d);
}

void on_suspend() {
    SpinLockCpuGuard g(g_lk);
    stop_locked("the compositor changes its buffers", false);
}

void on_touch(const Graphics::Rect* r, int n) {
    SpinLockCpuGuard g(g_lk);
    if (!g_active) { Graphics::SetBackStale(false); return; }
    // nothing is drawn yet: if the last flip landed meanwhile, the buffer the panel gave
    // back misses less than this one.
    if (g_c.carry && g_f.armed && !poll_locked(true)) return;
    if (n <= 0 || !r) { carry_locked(nullptr); return; }
    static Region p;
    p.Clear();
    for (int i = 0; i < n; i++) p.Add(g_c.Clip(Box{ r[i].x, r[i].y, r[i].x + r[i].w, r[i].y + r[i].h }));
    carry_locked(&p);
}

// the pacer asks where the panel is, once per frame
bool on_vblank(uint64_t* at_ns, uint64_t* period_ns) {
    if (!g_active || g_no_phase || !g_lk.TryLock()) return false;
    uint32_t us = 0;
    bool ok = g_f.SinceVblank(&us);
    if (ok) g_wn.phase_ok++; else g_wn.phase_bad++;
    g_lk.Unlock();
    if (!ok) return false;
    *at_ns = now_ns() - (uint64_t)us * 1000u;
    *period_ns = 1000000000000ull / g_mhz;
    return true;
}

bool alloc_locked(char* why, int n) {
    if (g_alloc) return true;
    Txt w(why, n);
    g_w = Graphics::GetWidth(); g_h = Graphics::GetHeight(); g_pitch = Graphics::GetPitch();
    g_bytes = (size_t)g_pitch * (size_t)g_h;
    if (g_w <= 0 || g_h <= 0 || (g_pitch & 63) || g_pitch < (uint32_t)g_w * 4) { w.s("the pitch is not whole cache lines"); return false; }
    for (int i = 0; i < N; i++) {
        g_buf[i] = (uint8_t*)PMM::AllocBytes(g_bytes);
        if (!g_buf[i]) { w.s("no memory in one piece"); for (int k = 0; k < i; k++) { PMM::FreeBytes(g_buf[k], g_bytes); g_buf[k] = nullptr; } return false; }
        // the allocator's zeros must not be written back over a later picture
        for (size_t o = 0; o < g_bytes; o += 64) __asm__ __volatile__("clflush (%0)" :: "r"(g_buf[i] + o) : "memory");
    }
    __asm__ __volatile__("mfence" ::: "memory");
    if (g_test) {
        for (int i = 0; i < N; i++) {
            g_surf[i] = 0x40100000u + (uint32_t)i * 0x2000000u;
            if (!(g_seen[i] = (uint8_t*)PMM::AllocBytes(g_bytes))) { w.s("no memory for the vm's display"); g_dead = true; return false; }
        }
        if (!(g_mirror = (uint8_t*)PMM::AllocBytes(g_bytes))) { w.s("no memory for the vm's copy path"); g_dead = true; return false; }
    } else {
        void* scratch = PMM::AllocBytes(4096);
        for (int i = 0; i < N; i++)
            if (!scratch || !IntelAccel::GgttMapScanout(KernelPhysOf(g_buf[i]), (uint32_t)((g_bytes + 4095) / 4096), KernelPhysOf(scratch), &g_surf[i])) {
                w.s("no ggtt window"); g_dead = true; return false;   // what was mapped stays, nothing shows it
            }
    }
    g_alloc = true;
    return true;
}

bool start_locked(char* why, int n) {
    Txt w(why, n);
    uint32_t period;
    if (!g_test) {
        IntelAccel::FlipPlane pl{};
        if (!IntelAccel::FlipProbePlane(&pl, why, n)) return false;
        if ((int)pl.w != Graphics::GetWidth() || (int)pl.h != Graphics::GetHeight() || pl.stride != Graphics::GetPitch()) {
            w.s("the plane is "); w.d(pl.w); w.c('x'); w.d(pl.h); w.s(" stride "); w.d(pl.stride); w.s(", not the compositor's size"); return false;
        }
        g_mmio = IntelAccel::Mmio();
        g_surf_reg = 0x70000 + F_SURF;
        g_fw_surf = pl.surf;
        g_mhz = FramePacer::PanelMilliHz() ? FramePacer::PanelMilliHz() : 60000;
    } else {
        g_mhz = g_test_hz * 1000u;
        g_fw_surf = 0xFF000000u;
    }
    period = (uint32_t)(1000000000ull / g_mhz);
    if (!alloc_locked(why, n)) return false;
    if (g_test) { g_m.Init(period, now_ns() / 1000u, g_fw_surf); g_m.on_take = md_take; g_m.stall_after = g_test_stall; g_m.underrun_at = g_test_underrun; }
    g_f.Begin(io(), 0, period, g_fw_surf);
    const uint32_t frm = g_f.R(F_FRMCNT);
    if (g_f.Underrun()) { w.s("the display reports an underrun already"); g_dead = true; return false; }
    const uint8_t* home = Graphics::GetBackBuffer();
    memcpy(g_buf[0], home, g_bytes);
    g_c.Start(g_w, g_h);
    rows(flush_rows, 0, 0, g_c.Whole());
    if (g_verify) memcpy(g_mirror, home, g_bytes);
    __asm__ __volatile__("mfence" ::: "memory");
    window_reset();
    if (g_f.Arm(g_surf[0]) != Flipper::WAITING) { w.s("the plane moved while starting"); return false; }
    g_c.pend = 0;
    g_active = true;
    if (!g_test) IntelAccel::ArmPanicHook();
    Graphics::SetBackTouchHook(on_touch);
    Graphics::SetFlipHooks(on_present, on_suspend);
    turn_back();
    FramePacer::SetVblankSource(on_vblank);
    Ln l;
    l.t.s(g_test ? "ON (vm, register model): " : "ON: "); l.t.d((uint64_t)g_w); l.t.c('x'); l.t.d((uint64_t)g_h); l.t.s(" stride "); l.t.d(g_pitch);
    l.t.s(" at "); l.t.hz(g_mhz); l.t.s(" Hz, drawing into 3 buffers at ggtt 0x"); l.t.x(g_surf[0], 8); l.t.s(" 0x"); l.t.x(g_surf[1], 8); l.t.s(" 0x"); l.t.x(g_surf[2], 8);
    l.t.s(", firmware surface 0x"); l.t.x(g_fw_surf, 8); l.t.s(", refresh "); l.t.d(frm);
    l.t.s(g_clwb ? ", lines written back with clwb" : g_clopt ? ", lines written back with clflushopt" : ", lines written back with clflush");
    if (g_f.status_seen | g_f.isr_seen) {
        l.t.s(", underrun bits set before the first flip and ignored: status 0x"); l.t.x(g_f.status_seen, 8); l.t.s(" live 0x"); l.t.x(g_f.isr_seen, 8);
    }
    l.go();
    return true;
}

// kurono.igpu.fliptest.script=1 (vm only): what has to leave the flip and come back,
// one after the other, three seconds each: night light, the magnifier, a full screen
// message drawn straight into the framebuffer. after each the vm's screen has to be
// the newest picture again.
void script() {
    static uint64_t t0 = 0; static int step = 0;
    if (!t0) { if (!g_active) return; t0 = now_ns(); }
    if (now_ns() - t0 < (uint64_t)(step + 1) * 3000000000ull) return;
    static const char* const what[] = { "night light on", "night light off", "magnifier on", "magnifier off", "message on", "message off", "end" };
    if (step > 6) return;
    bool same = true; uint32_t blue = 0;
    const uint8_t* fb = Graphics::GetFrontBuffer();
    if (g_active) IntelFlip::Settle(50);
    for (int y = 0; y < g_h; y++) {
        const uint32_t* a = (const uint32_t*)(fb + (size_t)y * g_pitch);
        if (g_active && memcmp(a, g_seen[g_c.cur] + (size_t)y * g_pitch, (size_t)g_w * 4)) same = false;
        for (int x = 0; x < g_w; x++) if (a[x] == 0xFF1144CCu) blue++;
    }
    Ln l; l.t.s("script: before '"); l.t.s(what[step]); l.t.s("' the flip is "); l.t.s(g_active ? "on" : "off");
    if (g_active) l.t.s(same ? ", the screen shows the newest picture" : ", the screen shows something else");
    if (blue) { l.t.s(", message pixels "); l.t.d(blue); }
    l.go();
    switch (step++) {
    case 0: Graphics::SetNightLight(40); break;
    case 1: Graphics::SetNightLight(0); break;
    case 2: Magnifier::SetOn(true); break;
    case 3: Magnifier::SetOn(false); break;
    case 4: g_kscreen_hold = true; IntelFlip::YieldScreen();
        for (int y = 0; y < g_h; y++) for (int x = 0; x < g_w; x++) ((uint32_t*)(fb + (size_t)y * g_pitch))[x] = 0xFF1144CCu;
        break;
    case 5: g_kscreen_hold = false; Graphics::MarkFullScreenDirty(); Graphics::SwapBuffers(); break;
    default: break;
    }
    Graphics::MarkFullScreenDirty(); Graphics::MarkUIDirty();
}

bool tok(const char* c, const char* t, const char** val = nullptr) {
    int n = 0; while (t[n]) n++;
    for (const char* p = c; p && *p; ) {
        while (*p == ' ') p++;
        int i = 0; while (i < n && p[i] == t[i]) i++;
        if (i == n && (val || !p[n] || p[n] == ' ')) { if (val) *val = p + n; return true; }
        while (*p && *p != ' ') p++;
    }
    return false;
}
uint32_t num(const char* c, const char* t, uint32_t def) {
    const char* v; if (!tok(c, t, &v)) return def;
    uint32_t r = 0; while (*v >= '0' && *v <= '9') r = r * 10 + (uint32_t)(*v++ - '0');
    return r;
}

}  // namespace

void IntelFlip::Boot(const char* c) {
    g_test = tok(c, "kurono.igpu.fliptest=1");
    g_want = g_test || tok(c, "kurono.igpu.flip=1");
    if (!g_want) return;
    g_verify = g_test && tok(c, "kurono.igpu.fliptest.verify=1");
    g_poison = g_verify && tok(c, "kurono.igpu.fliptest.poison=1");
    // fast: no display memory and nothing on the vm's screen, so the times are the real ones
    g_model = g_test && !tok(c, "kurono.igpu.fliptest.fast=1");
    if (!g_model) g_verify = g_poison = false;
    g_script = g_model && tok(c, "kurono.igpu.fliptest.script=1");
    g_test_hz = num(c, "kurono.igpu.fliptest.hz=", 240);
    if (g_test_hz < 24 || g_test_hz > 500) g_test_hz = 240;
    g_test_stall = num(c, "kurono.igpu.fliptest.stall=", 0);
    g_test_underrun = num(c, "kurono.igpu.fliptest.underrun=", 0);
    g_clopt = CPUDetect::HasCLFLUSHOPT();
    g_clwb = CPUDetect::HasCLWB() && !(g_clopt && tok(c, "kurono.igpu.flip.flush=opt"));
    g_no_phase = tok(c, "kurono.pace.vsync=0");
    if (g_test) {
        // the vm's screen reports no refresh, the model has one
        FramePacer::SetPanelMilliHz(g_test_hz * 1000u, "fliptest");
        for (int i = 0; i < Outputs::Total(); i++) Outputs::SetRefreshMilliHz(i, g_test_hz * 1000u);
        FramePacer::OutputsChanged();
    }
    say(g_test ? "asked for (kurono.igpu.fliptest=1), starts with the desktop" : "asked for (kurono.igpu.flip=1), starts with the desktop");
}

bool IntelFlip::Wanted() { return g_want; }
bool IntelFlip::Active() { return g_active; }

bool IntelFlip::Busy() {
    if (!g_want) return false;
    if (g_script) return true;
    if (g_off_req) return true;
    if (g_active) return g_f.armed || g_c.queued.n || Magnifier::IsOn();
    return (!g_dead && now_ns() >= g_next_try) || (g_check_back && now_ns() >= g_check_back);
}

void IntelFlip::Service(bool gui) {
    if (g_script && gui) script();
    if (!g_want || g_kscreen_hold) return;
    SpinLockCpuGuard g(g_lk);
    char why[96]; why[0] = 0;
    if (g_off_req && gui) {
        g_off_req = false;
        stop_locked(g_off_why, false);
        g_dead = true;               // until gpuaccel flipon
        return;
    }
    if (g_active) {
        if (gui && !usable(why, sizeof(why))) { stop_locked(why, false); return; }
        if (!poll_locked(true)) return;
        if (!g_f.armed && g_c.queued.n) { static Region q; q = g_c.queued; if (!send_locked(q)) return; }
        if (now_ns() - g_wn.t0 >= 10000000000ull) { if (g_f.c.flips) report("10 s:"); window_reset(); }
        return;
    }
    if (g_check_back && now_ns() >= g_check_back) {
        g_check_back = 0;
        const uint32_t live = g_f.R(F_SURFLIVE);
        Ln l; l.t.s((live & 0xFFFFF000u) == (g_fw_surf & 0xFFFFF000u) ? "the panel shows the firmware surface again" : "the panel STILL shows 0x");
        if ((live & 0xFFFFF000u) != (g_fw_surf & 0xFFFFF000u)) { l.t.x(live, 8); l.t.s(", the screen may stand still"); }
        l.go();
    }
    if (g_dead || !gui || now_ns() < g_next_try) return;
    g_next_try = now_ns() + 250000000ull;
    bool ok = usable(why, sizeof(why));
    // twice in a row, so a scale change or a film that just ended has settled
    if (ok && !g_ok_once) { g_ok_once = true; return; }
    if (ok) ok = start_locked(why, sizeof(why));
    if (ok) { g_last_why[0] = 0; return; }
    g_ok_once = false;
    int i = 0; while (why[i] && why[i] == g_last_why[i]) i++;
    if (why[i] != g_last_why[i]) {   // each reason once
        for (i = 0; i < 63 && why[i]; i++) g_last_why[i] = why[i];
        g_last_why[i] = 0;
        Ln l; l.t.s("not now, copying: "); l.t.s(why); l.go();
    }
}

void IntelFlip::Off(const char* why) {
    if (!g_want) return;
    int i = 0; for (; why[i] && i < 63; i++) g_off_why[i] = why[i];
    g_off_why[i] = 0;
    if (g_active) { g_off_req = true; Graphics::MarkUIDirty(); }
    else g_dead = true;
}

int IntelFlip::On(char* out, int maxo) {
    Txt t(out, maxo);
    g_off_req = false; g_dead = false; g_ok_once = false; g_next_try = 0;
    Graphics::MarkUIDirty();
    t.s("page flip asked for, it starts within a second (gpuaccel status)\n");
    return t.n;
}

void IntelFlip::YieldScreen() {
    if (!g_want) return;
    SpinLockCpuGuard g(g_lk);
    if (!g_active) return;
    carry_locked(nullptr);
    if (!g_f.Ours()) return;
    g_f.io.wr(g_f.base + F_SURF, g_fw_surf);
    g_f.last_surf = g_fw_surf;
    g_f.armed = false;
    g_c.live = g_c.pend = -1;
    g_c.queued.Add(g_c.Whole());     // the next service or present shows the picture again
    say("the firmware surface is shown for a full screen message");
}

void IntelFlip::PanicRestore() {
    if (!g_active || g_test || !g_mmio) return;
    g_active = false;
    *(volatile uint32_t*)(g_mmio + 0x70000 + F_SURF) = g_fw_surf;
    __asm__ __volatile__("mfence" ::: "memory");
}

bool IntelFlip::Settle(uint32_t max_ms) {
    const uint64_t end = now_ns() + (uint64_t)max_ms * 1000000ull;
    while (g_active && now_ns() < end) {
        Service(false);
        if (!g_f.armed && !g_c.queued.n) return true;
        __asm__ __volatile__("pause");
    }
    return !g_active;
}

bool IntelFlip::FrontBuffer(const uint8_t** p, uint32_t* pitch, int* w, int* h, bool* standin) {
    SpinLockCpuGuard g(g_lk);
    if (!g_active) return false;
    if (p) *p = g_model ? g_seen[g_c.cur] : g_buf[g_c.cur];
    if (pitch) *pitch = g_pitch;
    if (w) *w = g_w;
    if (h) *h = g_h;
    if (standin) *standin = g_model;   // fast: like the chip, only the buffer can be looked at
    return true;
}

void IntelFlip::AddTotals(uint64_t* bytes, uint64_t* flips, uint64_t* full, uint64_t* held) {
    *bytes += g_tot.bytes; *flips += g_tot.flips; *full += g_tot.full; *held += g_tot.held;
}

void IntelFlip::TakeStats(uint32_t* flips, uint32_t* held, uint32_t* fails, uint64_t* kb, uint64_t* cycles, uint32_t* latch_max) {
    SpinLockCpuGuard g(g_lk);
    if (flips) *flips = g_gw.flips;
    if (held) *held = g_gw.held;
    if (fails) *fails = g_gw.fails;
    if (kb) *kb = g_gw.bytes / 1024;
    if (cycles) *cycles = g_gw.ns * (CPUDetect::GetInfo().frequency.tsc_frequency / 1000000ull) / 1000ull;
    if (latch_max) *latch_max = g_gw.lat_max;
    g_gw = GuiWin{};
}

bool IntelFlip::StatusLine(char* out, int maxo) {
    if (!g_want) return false;
    Txt t(out, maxo);
    t.s("direct flip: "); t.s(g_active ? "on" : g_dead ? "off for this boot" : "waiting");
    if (g_last_why[0] && !g_active) { t.s(" ("); t.s(g_last_why); t.s(")"); }
    t.s(" | flips "); t.d(g_tot.flips); t.s(" held "); t.d(g_tot.held); t.s(" whole pictures "); t.d(g_tot.full);
    t.s(" carried MB "); t.d(g_tot.bytes >> 20);
    return true;
}

// end of file.
