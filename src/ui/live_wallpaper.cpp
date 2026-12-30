// live_wallpaper: animated wallpapers, the kernel half. see live_wallpaper.h and
// livewp_proto.h.
#include "live_wallpaper.h"
#include "../system/limits.h"
#include "livewp_proto.h"
#include "desktop.h"
#include "window_manager.h"
#include "frame_pacer.h"
#include "ap_help.h"
#include "drag_log.h"
#include "frame_cost.h"
#include "../drivers/graphics.h"
#include "../drivers/outputs.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/pmm.h"
#include "../proc/spinlock.h"
#include "../fs/kvfs.h"
#include "../system/ui_config.h"
#include "../system/battery.h"
#include "../linux/linux_syscall.h"
#include "../linux/uaccess.h"
#include "../proc/scheduler.h"
#include "../drivers/disklog.h"
#include "../system/kasset.h"
#include "../drivers/blockdev.h"
#include "../userprogs/embedded_userprogs.h"   // the packed ffmpeg

extern "C" void* memset(void* dst, int v, size_t n);
extern "C" void* memcpy(void* dst, const void* src, size_t n);

namespace LiveWP {

// settings
static bool g_enabled = true;
static int  g_slots = 3;
static int  g_workers = 2;
static char g_src[KWP_MAX_OUT][KWP_PATH_MAX];
static int  g_opt[OPT_COUNT] = { KWP_FIT_FILL, 0, POL_DRIFT, POL_DRIFT, POL_PAUSE, 450 };
static const int kOptLo[OPT_COUNT] = { 0, 0, 0, 0, 0, 0 };
static const int kOptHi[OPT_COUNT] = { 3, 240, 2, 2, 2, 3000 };
static const char* kOptKey[OPT_COUNT] = { "fit", "fps", "battery", "power", "covered", "xfade_ms" };
static const char* kConf = "/etc/kurono/livewp.conf";
static Spinlock g_lock;                      // g_src, g_opt, g_srcgen, g_state_gen, g_pause
static volatile uint32_t g_state_gen = 1;    // bumped on every change the daemon should see
static uint32_t g_srcgen[KWP_MAX_OUT] = { 1, 1, 1, 1 };
static volatile uint32_t g_pause[KWP_MAX_OUT];
static volatile bool g_locked = false;
static char g_boot_src[KWP_PATH_MAX];
static uint32_t g_failed_gen[KWP_MAX_OUT];   // src_gen the daemon could not play
static volatile uint32_t g_scan_req = 0, g_scan_done = 0;

// rings
struct Ring {
    bool      on;
    kwp_ring* hdr;                 // shared page 0 (untrusted except slot states)
    uint8_t*  base;
    uint64_t  size;
    uint32_t  shm_slot, shm_gen;
    int       w, h, nslots;
    uint64_t  off[KWP_MAX_SLOTS];  // validated copies of the slot offsets
    uint32_t  src_gen;             // assignment it was attached for
    uint32_t  fps_milli;           // the clip's rate, from the daemon
    int       shown;               // slot on screen, -1 = none yet
    uint32_t  epoch;
    uint64_t  base_idx, t_base_us, clip_base_us, clip_step_us, clock;
    uint32_t  period_us;
    int       pol;                 // effective POL_* the timeline was set up for
    bool      paused;
    uint8_t   waited;              // refreshes the due picture was put off
    uint64_t  attach_us;
    uint32_t  frames, late;        // shown since attach / due ticks with no frame
    uint32_t  waits, forced;       // pictures put off / shown because two refreshes passed
    uint32_t  dec_us, dec_n;       // daemon decode cost (OP_STAT)
    char      ident;               // its address is the picture identity
};
static Ring g_ring[KWP_MAX_OUT];

// an attach request: the geometry op_attach checked is copied here, so the gui
// thread never reads it again from the daemon-writable header.
struct Pending { bool attach, detach; uint8_t* base; uint64_t size; uint32_t slot, gen, fps; uint32_t src_gen;
                 int w, h, nslots; uint64_t off[KWP_MAX_SLOTS]; };
static Spinlock g_mb_lock;
static Pending g_mb[KWP_MAX_OUT];
static volatile bool g_owner_gone = false;
static uint64_t g_owner = 0;
static volatile uint64_t g_last_call_us = 0;

static inline uint64_t now_us() { return FramePacer::NowNs() / 1000u; }
static uint32_t g_fb_frames = 0;   // FrameBegin calls: no crossfade before the desktop has shown

static void s_copy(char* d, const char* s, int cap) {
    int i = 0;
    if (s) while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static bool s_eq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static void bump_gen() { __atomic_add_fetch(&g_state_gen, 1u, __ATOMIC_RELEASE); }

void SetEnabled(bool on) { g_enabled = on; }
bool Enabled() { return g_enabled; }
void SetRingSlots(int n) { if (n < 2) n = 2; if (n > KWP_MAX_SLOTS) n = KWP_MAX_SLOTS; g_slots = n; }
void SetWorkers(int n) { if (n < 1) n = 1; if (n > 4) n = 4; g_workers = n; }
void SetBootSource(const char* p) { s_copy(g_boot_src, p, KWP_PATH_MAX); }
void SetLocked(bool on) { g_locked = on; bump_gen(); }

// config file: key=value lines, src0..src3 and the options
static void save_config() {
    char buf[1600];
    int p = 0;
    auto put = [&](const char* s) { while (*s && p < (int)sizeof(buf) - 1) buf[p++] = *s++; };
    auto put_int = [&](int v) {
        char t[12]; int n = 0; bool neg = v < 0; unsigned u = neg ? (unsigned)-v : (unsigned)v;
        do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u && n < 11);
        if (neg) put("-");
        while (n) { char c[2] = { t[--n], 0 }; put(c); }
    };
    put("# live wallpaper (kurono settings > appearance). srcN = output N, src1..3 empty = mirror output 0\n");
    for (int i = 0; i < KWP_MAX_OUT; i++) {
        put("src"); put_int(i); put("="); put(g_src[i]); put("\n");
    }
    for (int k = 0; k < OPT_COUNT; k++) { put(kOptKey[k]); put("="); put_int(g_opt[k]); put("\n"); }
    buf[p] = 0;
    KVFS::Mkdirs("/etc/kurono");
    KVFS::WriteFile(kConf, buf, (uint32_t)p);
}

void LoadConfig() {
    static char buf[2048];
    int n = KVFS::ReadFile(kConf, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        char* line = buf;
        while (*line) {
            char* e = line;
            while (*e && *e != '\n') e++;
            char save = *e; *e = 0;
            char* eq = line;
            while (*eq && *eq != '=') eq++;
            if (*eq == '=' && line[0] != '#') {
                *eq = 0;
                const char* k = line; const char* v = eq + 1;
                if (k[0] == 's' && k[1] == 'r' && k[2] == 'c' && k[3] >= '0' && k[3] < '0' + KWP_MAX_OUT && !k[4]) {
                    char* d = g_src[k[3] - '0'];
                    s_copy(d, v, KWP_PATH_MAX);
                    for (int i = 0; d[i]; i++) if (d[i] == '\r') { d[i] = 0; break; }
                } else {
                    for (int o = 0; o < OPT_COUNT; o++) if (s_eq(k, kOptKey[o])) {
                        int x = 0; bool neg = *v == '-'; if (neg) v++;
                        while (*v >= '0' && *v <= '9') x = x * 10 + (*v++ - '0');
                        if (neg) x = -x;
                        if (x < kOptLo[o]) x = kOptLo[o];
                        if (x > kOptHi[o]) x = kOptHi[o];
                        g_opt[o] = x;
                    }
                }
            }
            *e = save;
            line = *e ? e + 1 : e;
        }
    }
    if (g_boot_src[0]) s_copy(g_src[0], g_boot_src, KWP_PATH_MAX);   // kurono.wallpaper.live= wins
    for (int i = 0; i < KWP_MAX_OUT; i++) g_srcgen[i]++;
    bump_gen();
    SerialLogger::Log("[livewp] config: src0=");
    SerialLogger::Log(g_src[0][0] ? g_src[0] : "(none)");
    SerialLogger::Log(g_enabled ? " anim=on\r\n" : " anim=off (kurono.wallpaper.anim=0)\r\n");
}

static void set_source(int out, const char* src, bool persist) {
    if (out < 0 || out >= KWP_MAX_OUT) return;
    {
        SpinLockGuard _g(g_lock);
        s_copy(g_src[out], src ? src : "", KWP_PATH_MAX);
        g_srcgen[out]++;
    }
    bump_gen();
    if (persist) save_config();
    Graphics::MarkUIDirty();
}
void SetSource(int out, const char* src) { set_source(out, src, true); }
void SetSessionSource(int out, const char* src) { set_source(out, src, false); }
static volatile bool g_force_run = false;
static bool g_bench = false;
void SetBench(bool on) { g_bench = on; }
void SetForceRun(bool on) { g_force_run = on; bump_gen(); Graphics::MarkUIDirty(); }
static volatile bool g_saver_paused = false;
void SetSaverPaused(bool on) {
    if (g_saver_paused == on) return;
    g_saver_paused = on;
    bump_gen();
    Graphics::MarkUIDirty();
}
static volatile int g_session_fps = 0;
void SetSessionFpsCap(int fps) { g_session_fps = fps < 0 ? 0 : fps; bump_gen(); Graphics::MarkUIDirty(); }
// the setup's scenes dissolve slower than a wallpaper change; not saved
static int g_session_xfade = 0;
void SetSessionXfadeMs(int ms) { g_session_xfade = ms < 0 ? 0 : (ms > 5000 ? 5000 : ms); }
static int xfade_ms() { return g_session_xfade > 0 ? g_session_xfade : g_opt[OPT_XFADE_MS]; }
const char* Source(int out) { return (out >= 0 && out < KWP_MAX_OUT) ? g_src[out] : ""; }

void SetOption(int opt, int v) {
    if (opt < 0 || opt >= OPT_COUNT) return;
    if (v < kOptLo[opt]) v = kOptLo[opt];
    if (v > kOptHi[opt]) v = kOptHi[opt];
    {
        SpinLockGuard _g(g_lock);
        g_opt[opt] = v;
        if (opt == OPT_FIT) for (int i = 0; i < KWP_MAX_OUT; i++) g_srcgen[i]++;   // re-render the ring
    }
    bump_gen();
    save_config();
    Graphics::MarkUIDirty();
}
int Option(int opt) { return (opt >= 0 && opt < OPT_COUNT) ? g_opt[opt] : 0; }

static bool out_wants(int i) {
    if (!g_enabled || i < 0 || i >= KWP_MAX_OUT || !g_src[i][0]) return false;
    if (g_failed_gen[i] == g_srcgen[i]) return false;
    if (i == 0) return true;
    return Outputs::IsLive(i) && Outputs::Multi();
}
bool AnyLive() {
    for (int i = 0; i < KWP_MAX_OUT; i++) if (out_wants(i)) return true;
    return false;
}
void RequestScan() { if (!g_enabled) return; g_scan_req++; bump_gen(); }
static bool g_lazy_scan = true;
bool LazyScan() { return g_lazy_scan; }
void SetLazyScan(bool on) { g_lazy_scan = on; }
bool ScanWanted() { return g_enabled && g_scan_req != g_scan_done; }
uint32_t ScanDone() { return g_scan_done; }
int ReadFile(const char* path, void* buf, int cap) { return KVFS::ReadFile(path, buf, (uint32_t)cap); }
bool Failed(int out) { return out >= 0 && out < KWP_MAX_OUT && g_src[out][0] && g_failed_gen[out] == g_srcgen[out]; }

// the ring geometry the compositor expects for output i: output 0 is the
// desktop's primary cache (Graphics' width x height), the others their own
// logical size.
static void out_geom(int i, int* x, int* y, int* w, int* h) {
    if (i == 0) { *x = 0; *y = 0; Desktop::PrimarySize(w, h); return; }
    const Output* o = Outputs::Get(i);
    if (!o) { *x = *y = *w = *h = 0; return; }
    *x = o->x; *y = o->y; *w = o->w; *h = o->h;
}

// crossfade (output 0 and its mirrors)
// one buffer: each fade step lerps the buffer toward the new picture so the
// outgoing picture's weight follows 1 - ease(t). the incoming frames mix a
// little during the fade, which reads as a soft dissolve.
static uint32_t* g_fade = nullptr;
static size_t    g_fade_bytes = 0;
static int       g_fade_w = 0, g_fade_h = 0;
static uint64_t  g_fade_t0 = 0;          // 0 = holding (the new picture is not there yet)
static uint64_t  g_fade_hold_us = 0;     // when the hold began
static uint32_t  g_fade_wold = 65536;    // the outgoing picture's weight in the buffer, 16.16
static uint64_t  g_fade_last = 0;
static char      g_fade_ident;

// the fade buffer is one screen, and getting it from the allocator took 2 to
// 25 ms of the gui frame that began a switch. with ram to spare one buffer
// stays for the next switch, and the first is made by the daemon's attach call,
// off the gui thread. kurono.wallpaper.keepstill=0: allocated per switch, as
// before.
struct Spare { void* p; size_t bytes; };
static Spare g_spare;
static Spinlock g_spare_lock;
static bool keep_spare() { return FrameCost::g_wp_keepstill && PMM::GetTotalMemory() >= (3ull << 29); }
static void* spare_take(size_t bytes) {
    SpinLockGuard _g(g_spare_lock);
    if (!g_spare.p || g_spare.bytes != bytes) return nullptr;
    void* p = g_spare.p;
    g_spare.p = nullptr;
    return p;
}
static void spare_give(void* p, size_t bytes) {
    Spare old = { nullptr, 0 };
    if (keep_spare()) {
        SpinLockGuard _g(g_spare_lock);
        old = g_spare;
        g_spare.p = p; g_spare.bytes = bytes;
    } else old = { p, bytes };
    if (old.p) PMM::FreeBytes(old.p, old.bytes);
}
static void spare_reserve(size_t bytes) {
    if (!keep_spare()) return;
    {
        SpinLockGuard _g(g_spare_lock);
        if (g_spare.p && g_spare.bytes == bytes) return;
    }
    void* p = PMM::AllocBytes(bytes);
    if (p) spare_give(p, bytes);
}
static void spare_drop() {
    Spare old;
    {
        SpinLockGuard _g(g_spare_lock);
        old = g_spare;
        g_spare.p = nullptr;
    }
    if (old.p) PMM::FreeBytes(old.p, old.bytes);
}
static void fade_free() {
    if (g_fade) spare_give(g_fade, g_fade_bytes);
    g_fade = nullptr; g_fade_bytes = 0; g_fade_w = g_fade_h = 0;
}
bool Fading() { return g_fade != nullptr; }

struct CopyJob { uint32_t* dst; const uint32_t* src; int w; };
static void copy_rows(void* ctx, int ya, int yb) {
    const CopyJob* j = (const CopyJob*)ctx;
    memcpy(j->dst + (size_t)ya * j->w, j->src + (size_t)ya * j->w, (size_t)(yb - ya) * j->w * 4u);
}

void BeginFade(const uint32_t* cache, int w, int h) {
    if (!xfade_ms() || !cache || w <= 0 || h <= 0 || g_fb_frames < 2) { fade_free(); return; }
    size_t bytes = (size_t)w * (size_t)h * 4u;
    if (g_fade && g_fade_bytes != bytes) fade_free();
    if (!g_fade) {
        g_fade = (uint32_t*)spare_take(bytes);
        if (!g_fade) g_fade = (uint32_t*)PMM::AllocBytes(bytes);
        if (!g_fade) return;   // no memory: just cut
        g_fade_bytes = bytes;
    }
    if (cache != g_fade) {
        CopyJob c = { g_fade, cache, w };
        if (!WMMotion::ParallelBands(copy_rows, &c, 0, h, (size_t)w * 4u)) copy_rows(&c, 0, h);
    }
    g_fade_w = w; g_fade_h = h;
    g_fade_t0 = 0;
    g_fade_hold_us = now_us();
    g_fade_wold = 65536;
    g_fade_last = 0;
}

struct BlendJob { uint32_t* dst; const uint32_t* src; int w; uint32_t s; };
static void blend_rows(void* ctx, int ya, int yb) {
    const BlendJob* j = (const BlendJob*)ctx;
    const uint32_t s = j->s, t = 256u - s;
    for (int y = ya; y < yb; y++) {
        uint32_t* d = j->dst + (size_t)y * j->w;
        const uint32_t* a = j->src + (size_t)y * j->w;
        for (int x = 0; x < j->w; x++) {
            uint32_t p = d[x], q = a[x];
            uint32_t rb = (((p & 0x00FF00FFu) * t + (q & 0x00FF00FFu) * s) >> 8) & 0x00FF00FFu;
            uint32_t g  = (((p & 0x0000FF00u) * t + (q & 0x0000FF00u) * s) >> 8) & 0x0000FF00u;
            d[x] = 0xFF000000u | rb | g;
        }
    }
}

const uint32_t* FadeCompose(const uint32_t* target, int w, int h, const void** ident) {
    if (!g_fade) return target;
    if (w != g_fade_w || h != g_fade_h) { fade_free(); return target; }
    uint64_t now = now_us();
    if (!target) {
        // the new picture is not there yet: hold the old one, at most 4 s
        if (now - g_fade_hold_us > 4000000ull) { fade_free(); return nullptr; }
        if (ident) *ident = &g_fade_ident;
        return g_fade;
    }
    if (!g_fade_t0) g_fade_t0 = now;
    uint64_t dur = (uint64_t)xfade_ms() * 1000u;
    uint64_t el = now - g_fade_t0;
    if (el >= dur) { fade_free(); return target; }
    // 60 steps a second are plenty for a dissolve; on a 240 hz desktop the
    // other frames reuse the buffer (no damage marked for them).
    if (g_fade_last && now - g_fade_last < 15000u) { if (ident) *ident = &g_fade_ident; return g_fade; }
    g_fade_last = now;
    // smoothstep on t, outgoing weight 1 - e
    uint32_t t16 = (uint32_t)((el << 16) / dur);
    uint64_t e = ((uint64_t)t16 * t16 >> 16) * (3u * 65536u - 2u * t16) >> 16;   // 3t^2 - 2t^3
    uint32_t want = e >= 65536u ? 0u : (uint32_t)(65536u - e);
    // lerp factor s so that wold * (1 - s) = want
    uint32_t s = g_fade_wold ? (uint32_t)(256u - ((uint64_t)want * 256u + g_fade_wold / 2) / g_fade_wold) : 256u;
    if (s > 256u) s = 256u;
    if (s) {
        BlendJob j = { g_fade, target, w, s };
        if (!WMMotion::ParallelBands(blend_rows, &j, 0, h, (size_t)w * 4u)) blend_rows(&j, 0, h);
        g_fade_wold = (uint32_t)(((uint64_t)g_fade_wold * (256u - s)) >> 8);
    }
    if (ident) *ident = &g_fade_ident;
    return g_fade;
}

// visible region / coverage
// area of [x0,x1)x[y0,y1) covered by the union of rects (bands over x edges).
static uint64_t covered_area(const Graphics::Rect* oc, int no, int x0, int y0, int x1, int y1) {
    int xs[2 + 2 * 64]; int nx = 0;
    xs[nx++] = x0; xs[nx++] = x1;
    for (int k = 0; k < no && k < 64; k++) {
        int a = oc[k].x, b = oc[k].x + oc[k].w;
        if (a > x0 && a < x1) xs[nx++] = a;
        if (b > x0 && b < x1) xs[nx++] = b;
    }
    for (int i = 1; i < nx; i++) { int v = xs[i], j = i - 1; while (j >= 0 && xs[j] > v) { xs[j + 1] = xs[j]; j--; } xs[j + 1] = v; }
    uint64_t area = 0;
    for (int b = 0; b + 1 < nx; b++) {
        int ax = xs[b], bx = xs[b + 1];
        if (bx <= ax) continue;
        int ya[64], yb[64], m = 0;
        for (int k = 0; k < no && k < 64 && m < 64; k++) {
            const Graphics::Rect& o = oc[k];
            if (o.x > ax || o.x + o.w < bx) continue;
            int a = o.y > y0 ? o.y : y0, c = o.y + o.h < y1 ? o.y + o.h : y1;
            if (c <= a) continue;
            int j = m - 1;
            while (j >= 0 && ya[j] > a) { ya[j + 1] = ya[j]; yb[j + 1] = yb[j]; j--; }
            ya[j + 1] = a; yb[j + 1] = c; m++;
        }
        int cov = 0, ca = 0, cb = 0;
        for (int i = 0; i < m; i++) {
            if (i == 0) { ca = ya[0]; cb = yb[0]; continue; }
            if (ya[i] > cb) { cov += cb - ca; ca = ya[i]; cb = yb[i]; }
            else if (yb[i] > cb) cb = yb[i];
        }
        if (m) cov += cb - ca;
        area += (uint64_t)(bx - ax) * (uint64_t)cov;
    }
    return area;
}

// damage the part of [x0,x1)x[y0,y1) no opaque window inside covers: what a
// new wallpaper frame changes on screen. horizontal bands where the covering
// set is constant, the spans between covers in each band; a band's spans are
// merged into its bounding box when there would be too many rects.
static void damage_visible(const Graphics::Rect* oc, int no, int x0, int y0, int x1, int y1) {
    if (no <= 0) { Graphics::MarkDirty(x0, y0, x1 - x0, y1 - y0); return; }
    int ys[2 + 2 * 64]; int ny = 0;
    ys[ny++] = y0; ys[ny++] = y1;
    for (int k = 0; k < no && k < 64; k++) {
        const Graphics::Rect& o = oc[k];
        if (o.x >= x1 || o.x + o.w <= x0) continue;
        if (o.y > y0 && o.y < y1) ys[ny++] = o.y;
        if (o.y + o.h > y0 && o.y + o.h < y1) ys[ny++] = o.y + o.h;
    }
    for (int i = 1; i < ny; i++) { int v = ys[i], j = i - 1; while (j >= 0 && ys[j] > v) { ys[j + 1] = ys[j]; j--; } ys[j + 1] = v; }
    struct Span { int x0, x1, y0, y1; };
    Span act[66], nxt[66];
    int na = 0, marks = 0;
    bool overflow = false;
    auto emit = [&](const Span& q) {
        int w = q.x1 - q.x0, h = q.y1 - q.y0;
        if (w <= 0 || h <= 0) return;
        if (marks >= 48) { overflow = true; return; }
        Graphics::MarkDirty(q.x0, q.y0, w, h);
        marks++;
    };
    for (int bi = 0; bi + 1 < ny; bi++) {
        int a = ys[bi], b = ys[bi + 1];
        if (b <= a) continue;
        int is[64], ie[64], ni = 0;
        for (int k = 0; k < no && k < 64; k++) {
            const Graphics::Rect& o = oc[k];
            if (o.y > a || o.y + o.h < b) continue;
            int s0 = o.x > x0 ? o.x : x0, s1 = o.x + o.w < x1 ? o.x + o.w : x1;
            if (s1 <= s0) continue;
            int j = ni - 1;
            while (j >= 0 && is[j] > s0) { is[j + 1] = is[j]; ie[j + 1] = ie[j]; j--; }
            is[j + 1] = s0; ie[j + 1] = s1; ni++;
        }
        // spans of this band
        int sx[66], sw[66], ns = 0, cur = x0;
        for (int k = 0; k < ni; k++) {
            if (is[k] > cur && ns < 65) { sx[ns] = cur; sw[ns] = is[k] - cur; ns++; }
            if (ie[k] > cur) cur = ie[k];
        }
        if (cur < x1 && ns < 65) { sx[ns] = cur; sw[ns] = x1 - cur; ns++; }
        if (!ns) {
            for (int k = 0; k < na; k++) emit(act[k]);
            na = 0;
            continue;
        }
        bool used[66] = { false };
        int nn = 0;
        for (int k = 0; k < ns; k++) {
            int a0 = sx[k], a1 = sx[k] + sw[k], at = -1;
            for (int j = 0; j < na; j++)
                if (!used[j] && act[j].x0 == a0 && act[j].x1 == a1) { used[j] = true; at = j; break; }
            if (at >= 0) nxt[nn++] = Span{ a0, a1, act[at].y0, b };
            else if (nn < 66) nxt[nn++] = Span{ a0, a1, a, b };
        }
        for (int j = 0; j < na; j++) if (!used[j]) emit(act[j]);
        for (int k = 0; k < nn; k++) act[k] = nxt[k];
        na = nn;
    }
    for (int k = 0; k < na; k++) emit(act[k]);
    if (overflow) Graphics::MarkFullScreenDirty();
}

// pause bits for output i from the window state, lock, battery and plan. a
// maximised or full screen focused window on the output, or opaque windows
// over 90% of it, count as covered.
static uint32_t pause_bits(int i, const Graphics::Rect* oc, int no, int* pol_out) {
    uint32_t bits = 0;
    int x, y, w, h;
    out_geom(i, &x, &y, &w, &h);
    if (w <= 0 || h <= 0) return KWP_P_OFF;
    if (g_force_run) { if (pol_out) *pol_out = POL_RUN; return 0; }   // the setup's scene
    if (g_bench && g_ring[i].on && g_ring[i].shown >= 0 && g_ring[i].frames > 8) { if (pol_out) *pol_out = POL_PAUSE; return KWP_P_POWER; }
    if (g_saver_paused) { if (pol_out) *pol_out = POL_PAUSE; return KWP_P_POWER; }   // battery saver
    bool covered = false;
    Window* fw = WindowManager::GetFocusedWindow();
    if (fw && fw->visible && (fw->state == WIN_FULLSCREEN || fw->state == WIN_MAXIMIZED) &&
        fw->fx_mode == 0 && Outputs::At(fw->x + fw->w / 2, fw->y + fw->h / 2) == i) covered = true;
    if (!covered && no > 0) {
        uint64_t cov = covered_area(oc, no, x, y, x + w, y + h);
        covered = cov * 10u >= (uint64_t)w * (uint64_t)h * 9u;
    }
    int pol = POL_RUN;
    auto worst = [&](int p) { if (p > pol) pol = p; };
    if (covered) { worst(g_opt[OPT_COVERED]); if (g_opt[OPT_COVERED] == POL_PAUSE) bits |= KWP_P_COVERED; }
    if (g_locked) { pol = POL_PAUSE; bits |= KWP_P_LOCKED; }
    if (Battery::Present() && Battery::GetState() == Battery::S_DISCHARGING) {
        worst(g_opt[OPT_BATTERY]);
        if (g_opt[OPT_BATTERY] == POL_PAUSE) bits |= KWP_P_BATTERY;
    }
    if (UIConfig::Int("power.plan", 1) == 2) {
        worst(g_opt[OPT_POWER]);
        if (g_opt[OPT_POWER] == POL_PAUSE) bits |= KWP_P_POWER;
    }
    if (pol_out) *pol_out = pol;
    return bits;
}

// ring lifetime (gui thread only)
static void ring_retire(int i) {
    Ring& r = g_ring[i];
    if (!r.on) return;
    r.on = false;
    LinuxSyscall::KernelUnpinMemfd(r.shm_slot, r.shm_gen);
    r.hdr = nullptr; r.base = nullptr; r.shown = -1;
    // its own picture is gone: the output repaints from the mirror / static
    if (i > 0) {
        const Output* o = Outputs::Get(i);
        if (o) Graphics::MarkDirty(o->x, o->y, o->w, o->h);
        Graphics::MarkUIDirty();
    }
    bump_gen();
}

static const uint32_t* ring_px(const Ring& r, int s) {
    return (const uint32_t*)(r.base + r.off[s]);
}

// the timeline for the effective policy: rate capped by the fps option, the
// drift mode at a quarter of the clip speed and at most 12 steps a second. a
// change starts a new epoch at the current clip position.
static void ring_timeline(Ring& r, int pol, uint64_t now) {
    uint32_t fps = r.fps_milli ? r.fps_milli : 30000u;
    if (g_opt[OPT_FPS] > 0 && (uint32_t)g_opt[OPT_FPS] * 1000u < fps) fps = (uint32_t)g_opt[OPT_FPS] * 1000u;
    if (g_session_fps > 0 && (uint32_t)g_session_fps * 1000u < fps) fps = (uint32_t)g_session_fps * 1000u;
    uint32_t speed_q = 1024;                 // clip speed, 1/1024
    if (pol == POL_DRIFT) { speed_q = 256; if (fps > 12000u) fps = 12000u; }
    uint32_t period = (uint32_t)(1000000000ull / fps);
    uint64_t step = (uint64_t)period * speed_q / 1024u;
    bool paused = pol == POL_PAUSE;
    if (period == r.period_us && step == r.clip_step_us && r.epoch) {
        if (paused != r.paused) {
            // resume: the next index is due one period from now, same epoch, so
            // the pictures decoded during the pause stay valid.
            if (!paused) r.t_base_us = now - (r.clock - r.base_idx) * r.period_us;
            r.paused = paused;
        }
        return;
    }
    // clip position at the current index under the old timeline
    uint64_t clip_now = r.epoch ? r.clip_base_us + (r.clock - r.base_idx) * r.clip_step_us : 0;
    r.epoch++;
    r.base_idx = r.clock;
    r.clip_base_us = clip_now;
    r.clip_step_us = step;
    r.period_us = period;
    r.t_base_us = now;
    r.paused = paused;
    r.pol = pol;
}

static void ring_activate(int i, const Pending& p) {
    Ring& r = g_ring[i];
    kwp_ring* hdr = (kwp_ring*)p.base;
    Ring n;
    memset(&n, 0, sizeof(n));
    n.on = true; n.hdr = hdr; n.base = p.base; n.size = p.size;
    n.shm_slot = p.slot; n.shm_gen = p.gen;
    n.w = p.w; n.h = p.h; n.nslots = p.nslots;
    for (int s = 0; s < n.nslots && s < KWP_MAX_SLOTS; s++) n.off[s] = p.off[s];
    n.src_gen = p.src_gen; n.fps_milli = p.fps;
    n.shown = -1;
    n.attach_us = now_us();
    // keep the picture on screen for the crossfade before the old ring goes
    if (i == 0) {
        int w = 0, h = 0;
        const void* id = nullptr;
        const uint32_t* cur = Picture(0, &w, &h, &id);
        if (!cur) { cur = Desktop::StaticCache(); Desktop::PrimarySize(&w, &h); }
        if (cur && !Fading()) BeginFade(cur, w, h);
    }
    ring_retire(i);
    r = n;
    ring_timeline(r, POL_RUN, now_us());
    hdr->k_shown = ~0ull;
    hdr->k_frames = 0;
    SerialLogger::Log("[livewp] out"); SerialLogger::LogDec(i);
    SerialLogger::Log(" attached "); SerialLogger::LogDec(n.w); SerialLogger::Log("x"); SerialLogger::LogDec(n.h);
    SerialLogger::Log(" slots="); SerialLogger::LogDec(n.nslots);
    SerialLogger::Log(" ring_kb="); SerialLogger::LogDec((int)(p.size >> 10));
    SerialLogger::Log(" fps_milli="); SerialLogger::LogDec((int)p.fps); SerialLogger::Log("\r\n");
    bump_gen();
}

const uint32_t* Picture(int out, int* w, int* h, const void** ident) {
    if (out < 0 || out >= KWP_MAX_OUT) return nullptr;
    const Ring& r = g_ring[out];
    if (!r.on || r.shown < 0) return nullptr;
    if (w) *w = r.w;
    if (h) *h = r.h;
    if (ident) *ident = &r.ident;
    return ring_px(r, r.shown);
}

bool Playing() { return g_ring[0].on && g_ring[0].shown >= 0 && !g_ring[0].paused; }

static bool g_took_picture = false;
bool TookPicture() { return g_took_picture; }

bool Waiting(int out) {
    if (out < 0 || out >= KWP_MAX_OUT) return false;
    const Ring& r = g_ring[out];
    return r.on && r.shown < 0 && now_us() - r.attach_us < 4000000ull;
}


// kurono.wallpaper.cycletest=1: every switch of a playing wallpaper on a timer
// from its first picture, so a boot can measure each one.
static void cycle_test() {
    static uint64_t t0 = 0;
    static int step = 0;
    static char saved[KWP_PATH_MAX];
    uint64_t now = now_us();
    Graphics::RequestFrameAt(Timer::GetRealMs() + 100u);
    if (!t0) {
        if (g_ring[0].on && g_ring[0].shown >= 0) { t0 = now; s_copy(saved, g_src[0], KWP_PATH_MAX); }
        return;
    }
    static const uint32_t at[] = { 6, 11, 16, 24, 32 };   // seconds
    static const char* const nm[] = { "pause", "resume", "off", "on", "reload" };
    if (step >= 5 || now - t0 < (uint64_t)at[step] * 1000000ull) return;
    SerialLogger::Log("[wpcycle] "); SerialLogger::Log(nm[step]); SerialLogger::Log("\r\n");
    if (step == 0) SetSaverPaused(true);
    else if (step == 1) SetSaverPaused(false);
    else if (step == 2) SetSessionSource(0, "");
    else SetSessionSource(0, saved);
    step++;
}

void FrameBegin() {
    g_fb_frames++;
    g_took_picture = false;
    if (FrameCost::g_wp_cycle) cycle_test();
    // daemon gone: the rings are still pinned, so the last frame stays valid
    // until we let go; fade from it to the static wallpaper.
    if (g_owner_gone) {
        g_owner_gone = false;
        // attach requests the dead daemon left: nobody will fill those rings
        {
            Pending mb[KWP_MAX_OUT];
            {
                SpinLockGuard _g(g_mb_lock);
                memcpy(mb, g_mb, sizeof(mb));
                memset(g_mb, 0, sizeof(g_mb));
            }
            for (int i = 0; i < KWP_MAX_OUT; i++) if (mb[i].attach) LinuxSyscall::KernelUnpinMemfd(mb[i].slot, mb[i].gen);
        }
        int w = 0, h = 0;
        const uint32_t* cur = Picture(0, &w, &h, nullptr);
        if (cur) BeginFade(cur, w, h);
        for (int i = 0; i < KWP_MAX_OUT; i++) ring_retire(i);
        Desktop::EnsureStaticCache();
    }
    // apply attach / detach requests
    {
        Pending mb[KWP_MAX_OUT];
        {
            SpinLockGuard _g(g_mb_lock);
            memcpy(mb, g_mb, sizeof(mb));
            memset(g_mb, 0, sizeof(g_mb));
        }
        for (int i = 0; i < KWP_MAX_OUT; i++) {
            if (mb[i].attach) {
                if (!out_wants(i) || mb[i].src_gen != g_srcgen[i]) {
                    LinuxSyscall::KernelUnpinMemfd(mb[i].slot, mb[i].gen);   // stale request
                } else {
                    ring_activate(i, mb[i]);
                }
            } else if (mb[i].detach) {
                if (i == 0) { int w, h; const uint32_t* cur = Picture(0, &w, &h, nullptr); if (cur) BeginFade(cur, w, h); }
                ring_retire(i);
                if (i == 0) Desktop::EnsureStaticCache();
            }
        }
    }
    // a source that was turned off or changed under a live ring
    for (int i = 0; i < KWP_MAX_OUT; i++) {
        Ring& r = g_ring[i];
        if (!r.on) continue;
        int x, y, w, h;
        out_geom(i, &x, &y, &w, &h);
        if (!out_wants(i) || r.src_gen != g_srcgen[i] || w != r.w || h != r.h) {
            if (i == 0) { int pw, ph; const uint32_t* cur = Picture(0, &pw, &ph, nullptr); if (cur && pw == w && ph == h) BeginFade(cur, pw, ph); }
            ring_retire(i);
            if (i == 0) Desktop::EnsureStaticCache();
        }
    }

    if (!g_fade && g_spare.p && !AnyLive()) spare_drop();   // no live wallpaper left

    Graphics::Rect oc[64];
    // the setup's scene: no window can cover it, and its frame may be drawn
    // with kls let go, so the window list is not read at all
    int no = g_force_run ? 0 : WindowManager::OpaqueRects(oc, 64);
    uint64_t now = now_us();
    bool any_on = false;
    for (int i = 0; i < KWP_MAX_OUT; i++) {
        int pol = POL_RUN;
        uint32_t bits = out_wants(i) ? pause_bits(i, oc, no, &pol) : KWP_P_OFF;
        if (g_pause[i] != bits) { g_pause[i] = bits; bump_gen(); }
        Ring& r = g_ring[i];
        if (!r.on) continue;
        any_on = true;
        if (g_bench && r.shown >= 0 && r.frames > 8) {
            int x, y, w, h;
            out_geom(i, &x, &y, &w, &h);
            damage_visible(oc, no, x, y, x + w, y + h);
            g_took_picture = true;
            Graphics::MarkUIDirty();
        }
        kwp_ring* hd = r.hdr;
        ring_timeline(r, pol, now);
        if (!r.paused) r.clock = r.base_idx + (now - r.t_base_us) / (r.period_us ? r.period_us : 16666u);
        // newest ready picture of this epoch that is due; stale ones go back
        int best = -1;
        uint64_t best_idx = 0;
        for (int s = 0; s < r.nslots; s++) {
            uint32_t st = __atomic_load_n(&hd->slot[s].state, __ATOMIC_ACQUIRE);
            if (st != KWP_READY) continue;
            uint32_t ep = hd->slot[s].epoch;
            uint64_t ix = hd->slot[s].idx;
            if (ep != r.epoch) { __atomic_store_n(&hd->slot[s].state, (uint32_t)KWP_FREE, __ATOMIC_RELEASE); continue; }
            // the first picture of an attach shows at once: it is the still
            if (ix > r.clock && r.shown >= 0) continue;
            // after a wait take the oldest due picture, so none is skipped
            const bool older = FrameCost::g_wp_yield && r.waited > 0;
            if (best < 0 || (older ? ix < best_idx : ix > best_idx)) { best = s; best_idx = ix; }
        }
        // a new wallpaper picture waits while something else moves and a frame with a
        // picture has been costing most of the budget; at most two refreshes, and never
        // into the next picture's own refresh.
        bool waits = false;
        uint64_t budget_ns = FramePacer::PeriodNs();
        if (budget_ns > 4166667ull) budget_ns = 4166667ull;   // the 240 hz frame target
        uint32_t period_us = (uint32_t)(FramePacer::PeriodNs() / 1000u);
        if (!period_us) period_us = 16666u;
        uint32_t ratio = r.period_us > period_us ? r.period_us / period_us : 1u;
        uint32_t max_wait = ratio > 2u ? 2u : (ratio > 1u ? 1u : 0u);
        if (best >= 0 && r.shown >= 0 && FrameCost::g_wp_yield && max_wait > 0 && !g_force_run &&
            r.waited < max_wait && FrameCost::WallpaperShouldWait(budget_ns)) {
            waits = true; r.waited++; r.waits++; best = -1;
        } else if (best >= 0) {
            if (r.waited > 0 && r.waited >= max_wait) r.forced++;
            r.waited = 0;
        }
        if (best >= 0) {
            for (int s = 0; s < r.nslots; s++) {
                if (s == best) continue;
                uint32_t st = __atomic_load_n(&hd->slot[s].state, __ATOMIC_ACQUIRE);
                if (st == KWP_READY && hd->slot[s].epoch == r.epoch && hd->slot[s].idx < best_idx)
                    __atomic_store_n(&hd->slot[s].state, (uint32_t)KWP_FREE, __ATOMIC_RELEASE);
            }
            int old = r.shown;
            __atomic_store_n(&hd->slot[best].state, (uint32_t)KWP_SHOWN, __ATOMIC_RELEASE);
            r.shown = best;
            if (old >= 0) __atomic_store_n(&hd->slot[old].state, (uint32_t)KWP_FREE, __ATOMIC_RELEASE);
            if (old < 0 && best_idx > r.clock) { r.base_idx = best_idx; r.clock = best_idx; r.t_base_us = now; }
            hd->k_shown = best_idx;
            r.frames++;
            hd->k_frames = r.frames;
            DragLog::WallShown(r.dec_us);
            int x, y, w, h;
            out_geom(i, &x, &y, &w, &h);
            damage_visible(oc, no, x, y, x + w, y + h);
            g_took_picture = true;
            // mirrors of output 0 change with it
            if (i == 0 && Outputs::Multi())
                for (int k = 1; k < Outputs::Total(); k++) {
                    if (g_ring[k].on || !Outputs::IsLive(k)) continue;
                    const Output* o = Outputs::Get(k);
                    if (o) damage_visible(oc, no, o->x, o->y, o->x + o->w, o->y + o->h);
                }
        } else if (waits) {
            Graphics::MarkUIDirty();   // look again with the next frame
        } else if (!r.paused && r.shown >= 0 && hd->k_shown < r.clock) {
            r.late++;
        }
        {
            uint32_t sq = hd->k_seq;
            if (sq & 1u) sq++;   // the daemon cannot write it, but it can scribble on it
            __atomic_store_n(&hd->k_seq, sq + 1u, __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            hd->k_epoch = r.epoch;
            hd->k_paused = bits;
            hd->k_base_idx = r.base_idx;
            hd->k_clip_base_us = r.clip_base_us;
            hd->k_clip_step_us = r.clip_step_us;
            hd->k_period_us = r.period_us;
            hd->k_clock = r.clock;
            __atomic_store_n(&hd->k_seq, sq + 2u, __ATOMIC_RELEASE);
        }
        // the next due index wakes the compositor; a late picture gets a short
        // retry so it does not wait a whole period.
        if (!r.paused) {
            uint64_t due = r.t_base_us + (r.clock + 1 - r.base_idx) * r.period_us;
            uint64_t retry = (best < 0 && r.shown >= 0 && hd->k_shown < r.clock) ? now + 3000u : due;
            if (r.shown < 0) retry = Waiting(i) ? now + 4000u : due;   // no 250 hz probing for a ring that never fills
            uint64_t at = retry < due ? retry : due;
            uint32_t at_ms = (uint32_t)(Timer::GetRealMs() + (at > now ? (at - now + 999u) / 1000u : 1u));
            Graphics::RequestFrameAt(at_ms);
        } else if (r.shown < 0 && Waiting(i)) {
            Graphics::RequestFrameAt(Timer::GetRealMs() + 8u);   // paused before the still arrived
        }
    }
    FrameCost::FrameWallpaperTook(g_took_picture);
    if (any_on) {
        static uint64_t s_census_us = 0;
        if (!s_census_us) s_census_us = now;
        if (now - s_census_us >= 10000000ull) {
            s_census_us = now;
            char line[400];
            Census(line, sizeof(line));
            SerialLogger::Log(line); SerialLogger::Log("\r\n");
        }
    }
    // the static cache is not needed under a live primary once the fade is over
    if (g_ring[0].on && g_ring[0].shown >= 0 && !Fading()) Desktop::DropStaticCache();
    if (Fading()) {
        int x, y, w, h;
        out_geom(0, &x, &y, &w, &h);
        damage_visible(oc, no, x, y, x + w, y + h);
        g_took_picture = true;
        if (Outputs::Multi())
            for (int k = 1; k < Outputs::Total(); k++) {
                if (g_ring[k].on || !Outputs::IsLive(k)) continue;
                const Output* o = Outputs::Get(k);
                if (o) damage_visible(oc, no, o->x, o->y, o->x + o->w, o->y + o->h);
            }
        Graphics::RequestFrameAt(Timer::GetRealMs() + 16u);
    }
}

// syscall
void SetOwner(uint64_t as) { g_owner = as; g_last_call_us = 0; }
bool DaemonAlive() {
    uint64_t t = g_last_call_us;
    return g_owner && t && now_us() - t < 3000000ull;
}
void OwnerGone() { g_owner = 0; g_owner_gone = true; Graphics::MarkUIDirty(); }

static int64_t op_attach(uint32_t out, int fd, uint32_t fps_milli, uint32_t src_gen) {
    if (out >= KWP_MAX_OUT) return -22;
    uint8_t* base = nullptr; uint64_t size = 0; uint32_t slot = 0, gen = 0;
    if (!LinuxSyscall::KernelPinMemfd(fd, &base, &size, &slot, &gen)) return -9;
    auto fail = [&](int64_t rc) { LinuxSyscall::KernelUnpinMemfd(slot, gen); return rc; };
    if (size < KWP_HDR_BYTES) return fail(-22);
    // the header is daemon-writable: read each field once into a local, check
    // the locals, and keep only those.
    const volatile kwp_ring* hdr = (const volatile kwp_ring*)base;
    uint32_t magic = hdr->magic, version = hdr->version, hw = hdr->w, hh = hdr->h, stride = hdr->stride, ns = hdr->nslots;
    int x, y, w, h;
    out_geom((int)out, &x, &y, &w, &h);
    if (magic != KWP_MAGIC || version != KWP_VERSION) return fail(-22);
    if ((int)hw != w || (int)hh != h || w <= 0 || h <= 0) return fail(-34);   // ERANGE: size changed, retry
    if (stride != hw * 4u) return fail(-22);
    if (ns < 2 || ns > KWP_MAX_SLOTS) return fail(-22);
    uint64_t off[KWP_MAX_SLOTS];
    uint64_t sb = (uint64_t)stride * hh;
    uint64_t lo = KWP_HDR_BYTES;
    for (uint32_t s = 0; s < ns; s++) {
        uint64_t o = hdr->slot_off[s];
        // ascending, no overlap, and no u64 wrap in the end check
        if ((o & 4095u) || o < lo || o > size || sb > size - o) return fail(-22);
        off[s] = o;
        lo = o + sb;
    }
    if (fps_milli < 1000u || fps_milli > 240000u) fps_milli = 30000u;
    Pending p;
    memset(&p, 0, sizeof(p));
    p.attach = true; p.base = base; p.size = size; p.slot = slot; p.gen = gen; p.fps = fps_milli; p.src_gen = src_gen;
    p.w = w; p.h = h; p.nslots = (int)ns;
    for (uint32_t s = 0; s < ns; s++) p.off[s] = off[s];
    if (out == 0) spare_reserve((size_t)w * (size_t)h * 4u);   // before the gui needs it
    Pending old;
    {
        SpinLockGuard _g(g_mb_lock);
        old = g_mb[out];
        g_mb[out] = p;
    }
    if (old.attach) LinuxSyscall::KernelUnpinMemfd(old.slot, old.gen);
    Graphics::MarkUIDirty();
    return 0;
}

static int64_t op_state(uint64_t uptr) {
    static kwp_state st;   // one daemon, one caller at a time
    memset(&st, 0, sizeof(st));
    st.version = KWP_VERSION;
    st.nout = KWP_MAX_OUT;
    st.slots = (uint32_t)g_slots;
    st.workers = (uint32_t)g_workers;
    st.now_us = now_us();
    bool any = false;
    {
        SpinLockGuard _g(g_lock);
        st.gen = g_state_gen;
        for (int i = 0; i < KWP_MAX_OUT; i++) {
            kwp_out& o = st.out[i];
            o.live = out_wants(i) ? 1u : 0u;
            int x, y, w, h;
            out_geom(i, &x, &y, &w, &h);
            o.x = (uint32_t)x; o.y = (uint32_t)y; o.w = (uint32_t)w; o.h = (uint32_t)h;
            o.fit = (uint32_t)g_opt[OPT_FIT];
            o.paused = g_pause[i];
            o.attached = g_ring[i].on ? 1u : 0u;
            o.src_gen = g_srcgen[i];
            o.bg = 0xFF000000u;
            o.fps_cap = (uint32_t)g_opt[OPT_FPS];
            s_copy(o.path, g_src[i], KWP_PATH_MAX);
            if (o.live) any = true;
        }
    }
    st.scan_gen = g_scan_req;
    st.scan_done = g_scan_done;
    st.quit = (any || g_scan_req != g_scan_done) ? 0u : 1u;
    if (UAccess::CopyToUser(uptr, &st, sizeof(st))) return -14;
    return 0;
}

// raw reads for the windows library: the partition tables, or inside a volume
// whose boot sector says NTFS (the validated volumes are remembered). never a
// write, never another filesystem.
struct NtfsVol { int dev; uint32_t gen; uint64_t part_off, bytes; };
static NtfsVol g_nvol[8];
static int g_nvol_n = 0;
static Spinlock g_nvol_lock;

static uint64_t rd_le(const uint8_t* p, int n) { uint64_t v = 0; for (int k = n - 1; k >= 0; k--) v = (v << 8) | p[k]; return v; }

// the end (bytes) of the partition of disk `dev` that starts exactly at
// part_off, from the kernel's own read of the gpt / mbr; 0 when part_off is not
// a partition start.
static uint64_t part_end_at(int dev, uint32_t ss, uint64_t cap, uint64_t part_off) {
    uint32_t tb = 34u * ss;
    uint8_t* t = (uint8_t*)PMM::AllocBytes(tb);
    if (!t) return 0;
    uint64_t end = 0;
    if (BlockDev::ReadBytes(dev, 0, tb, t) && t[510] == 0x55 && t[511] == 0xAA) {
        if (t[446 + 4] == 0xEE && !memcmp(t + ss, "EFI PART", 8)) {
            uint64_t elba = rd_le(t + ss + 72, 8);
            uint32_t ne = (uint32_t)rd_le(t + ss + 80, 4), es = (uint32_t)rd_le(t + ss + 84, 4);
            if (elba >= 2 && elba < 34 && es >= 128 && es <= 512) {
                for (uint32_t i = 0; i < ne && i < 1024; i++) {
                    uint64_t eo = elba * ss + (uint64_t)i * es;
                    if (eo > tb || es > tb - eo) break;
                    uint64_t first = rd_le(t + eo + 32, 8), last = rd_le(t + eo + 40, 8);
                    if (first && last >= first && first * ss == part_off) { end = (last + 1) * ss; break; }
                }
            }
        } else {
            for (int i = 0; i < 4; i++) {
                const uint8_t* e = t + 446 + 16 * i;
                uint64_t start = rd_le(e + 8, 4), cnt = rd_le(e + 12, 4);
                if (e[4] && start && cnt && start * ss == part_off) { end = (start + cnt) * ss; break; }
            }
        }
    }
    PMM::FreeBytes(t, tb);
    if (end > cap) end = cap;
    return end;
}

static int64_t op_diskread(uint64_t a0, uint64_t part_off, uint64_t off, uint64_t ubuf) {
    int dev = (int)(a0 & 0xFF);
    uint32_t len = (uint32_t)(a0 >> 8);
    if (len == 0) return 0;
    if (len > (1u << 20)) return -22;
    BlockDevice* d = BlockDev::Get(dev);
    if (!d || !d->present || !d->sector_size) return -19;
    uint64_t cap = d->capacity_lba * d->sector_size;
    uint32_t gen = BlockDev::Generation();
    if (part_off == 0) {
        uint64_t lim = 34ull * d->sector_size;
        if (off > lim || len > lim - off) return -13;
    } else {
        if (part_off % d->sector_size || part_off >= cap) return -22;
        uint64_t vb = 0;
        {
            SpinLockGuard _g(g_nvol_lock);
            for (int i = 0; i < g_nvol_n; i++)
                if (g_nvol[i].dev == dev && g_nvol[i].part_off == part_off && g_nvol[i].gen == gen) vb = g_nvol[i].bytes;
        }
        if (!vb) {
            // a partition start in the table, and an NTFS boot sector there: the
            // volume, capped at the partition's end
            uint64_t pend = part_end_at(dev, d->sector_size, cap, part_off);
            if (!pend || pend <= part_off) return -13;
            uint8_t* bs = (uint8_t*)PMM::AllocBytes(4096);
            if (!bs) return -12;
            bool ok = BlockDev::ReadBytes(dev, part_off, 512, bs);
            if (ok && !memcmp(bs + 3, "NTFS    ", 8) && bs[510] == 0x55 && bs[511] == 0xAA) {
                uint64_t bps = rd_le(bs + 11, 2);
                uint64_t ts = rd_le(bs + 0x28, 8);
                vb = (bps >= 256 && bps <= 4096 && ts < (1ull << 48)) ? (ts + 1) * bps : 0;
                if (vb > pend - part_off) vb = pend - part_off;
            }
            PMM::FreeBytes(bs, 4096);
            if (!vb) return -13;   // not an ntfs volume: refused
            SpinLockGuard _g(g_nvol_lock);
            int slot = -1;
            for (int i = 0; i < g_nvol_n; i++) if (g_nvol[i].gen != gen) { slot = i; break; }   // stale after hotplug
            if (slot < 0 && g_nvol_n < 8) slot = g_nvol_n++;
            if (slot >= 0) g_nvol[slot] = { dev, gen, part_off, vb };
        }
        if (off >= vb) return 0;
        if (len > vb - off) len = (uint32_t)(vb - off);
    }
    uint8_t* kb = (uint8_t*)PMM::AllocBytes(len);
    if (!kb) return -12;
    bool ok = BlockDev::ReadBytes(dev, part_off + off, len, kb);
    int64_t rc = ok ? (int64_t)len : -5;
    if (ok && UAccess::CopyToUser(ubuf, kb, len)) rc = -14;
    PMM::FreeBytes(kb, len);
    return rc;
}

int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)a3;
    uint64_t as = cur ? cur->address_space : 0ull;
    if (!as || as != g_owner) return -1;   // EPERM: only the daemon the supervisor spawned
    g_last_call_us = now_us();
    switch (op) {
        case KWP_OP_HELLO: return KWP_VERSION;
        case KWP_OP_STATE: return op_state(a0);
        case KWP_OP_ATTACH: return op_attach((uint32_t)a0, (int)a1, (uint32_t)a2, (uint32_t)a3);
        case KWP_OP_DETACH: {
            if (a0 >= KWP_MAX_OUT) return -22;
            Pending old;
            {
                SpinLockGuard _g(g_mb_lock);
                old = g_mb[a0];
                memset(&g_mb[a0], 0, sizeof(Pending));
                g_mb[a0].detach = true;
            }
            if (old.attach) LinuxSyscall::KernelUnpinMemfd(old.slot, old.gen);
            Graphics::MarkUIDirty();
            return 0;
        }
        case KWP_OP_LOG: {
            char line[200];
            uint64_t n = a1 < sizeof(line) - 1 ? a1 : sizeof(line) - 1;
            if (UAccess::CopyFromUser(line, a0, n)) return -14;
            line[n] = 0;
            for (uint64_t i = 0; i < n; i++) if ((unsigned char)line[i] < 32) line[i] = ' ';
            SerialLogger::Log("[kwallpaperd] "); SerialLogger::Log(line); SerialLogger::Log("\r\n");
            return 0;
        }
        case KWP_OP_FAIL: {
            if (a0 >= KWP_MAX_OUT) return -22;
            {
                SpinLockGuard _g(g_lock);
                if ((uint32_t)a1 == g_srcgen[a0]) g_failed_gen[a0] = (uint32_t)a1;
            }
            bump_gen();
            Graphics::MarkUIDirty();
            return 0;
        }
        case KWP_OP_SCANNED: g_scan_done = (uint32_t)a0; return 0;
        case KWP_OP_READ: {
            char name[12];
            if (UAccess::CopyFromUser(name, a0, 11)) return -14;
            name[11] = 0;
            // only wallpaper media from the root, never the other files kept there
            if (!((name[8] == 'K' && name[9] == 'V' && name[10] == 'D') || (name[8] == 'M' && name[9] == 'P' && name[10] == '4'))) return -13;
            uint32_t len = (uint32_t)(a2 > (512u << 10) ? (512u << 10) : a2);
            if (!len) return 0;
            uint8_t* kb = (uint8_t*)PMM::AllocBytes(len);
            if (!kb) return -12;
            int n = DiskLog::ReadRootFileStream(name, a1, kb, len);
            int64_t rc = n;
            if (n > 0 && UAccess::CopyToUser(a3, kb, (uint64_t)n)) rc = -14;
            static int s_bad = 0;
            if (rc <= 0 && s_bad < 8) {
                s_bad++;
                SerialLogger::Log("[livewp] root read failed off="); SerialLogger::LogDec((int)a1);
                SerialLogger::Log(" len="); SerialLogger::LogDec((int)len);
                SerialLogger::Log(" n="); SerialLogger::LogDec(n);
                SerialLogger::Log(" rc="); SerialLogger::LogDec((int)rc); SerialLogger::Log("\r\n");
            }
            PMM::FreeBytes(kb, len);
            return rc < 0 && rc != -14 ? -5 : rc;
        }
        case KWP_OP_TOOL: {
            if (a0 != 1) return -22;
            bool ok = KAsset::EnsureVfsFile("/usr/bin/ffmpeg", "FFMPEG  ELF", _binary_ffmpeg_elf_start, _binary_ffmpeg_elf_end);
            return ok ? 0 : -2;
        }
        case KWP_OP_DISKS: {
            static char out[BLOCKDEV_MAX * 64];
            int p = 0;
            auto put = [&](const char* t) { while (*t && p < (int)sizeof(out) - 1) out[p++] = *t++; };
            auto num = [&](uint64_t v) { char t[24]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 23); while (n && p < (int)sizeof(out) - 1) out[p++] = t[--n]; };
            for (int i = 0; i < BlockDev::Count(); i++) {
                BlockDevice* d = BlockDev::Get(i);
                if (!d || !d->present) continue;
                num((uint64_t)i); put("\t"); put(d->name); put("\t"); num(d->capacity_lba * d->sector_size); put("\t"); num(d->sector_size); put("\n");
            }
            if ((uint64_t)p > a1) p = (int)a1;
            if (p && UAccess::CopyToUser(a0, out, (uint64_t)p)) return -14;
            return p;
        }
        case KWP_OP_DISKREAD: return op_diskread(a0, a1, a2, a3);
        case KWP_OP_LISTROOT: {
            static char names[256][12];
            static uint32_t sizes[256];
            static char out[256 * 32];
            const int rcap = (int)Limits::Cap(Limits::WP_ROOT);
            int n = DiskLog::ListRootFiles("KVD", names, sizes, rcap);
            if (n >= rcap) Limits::Full(Limits::WP_ROOT);
            if (n > 0) Limits::Used(Limits::WP_ROOT, (uint32_t)n);
            if (n < 0) return -5;
            int p = 0;
            for (int i = 0; i < n; i++) {
                int k = 0;
                for (; k < 8 && names[i][k] != ' '; k++) out[p++] = names[i][k];
                out[p++] = '.';
                for (int e = 8; e < 11 && names[i][e] != ' '; e++) out[p++] = names[i][e];
                out[p++] = '\t';
                char t[12]; int tn = 0; uint32_t v = sizes[i];
                do { t[tn++] = (char)('0' + v % 10); v /= 10; } while (v && tn < 11);
                while (tn) out[p++] = t[--tn];
                out[p++] = '\n';
            }
            uint64_t cap = a1;
            if ((uint64_t)p > cap) p = (int)cap;
            if (p && UAccess::CopyToUser(a0, out, (uint64_t)p)) return -14;
            return p;
        }
        case KWP_OP_STAT: {
            if (a0 >= KWP_MAX_OUT) return -22;
            g_ring[a0].dec_us = (uint32_t)a1;
            g_ring[a0].dec_n = (uint32_t)a2;
            return 0;
        }
    }
    return -38;   // ENOSYS
}

bool Counters(uint32_t* shown, uint32_t* late, uint32_t* drops, uint32_t* waits, uint32_t* forced, uint32_t* pause) {
    const Ring& r = g_ring[0];
    if (!r.on) return false;
    *shown = r.frames; *late = r.late; *drops = r.hdr ? (uint32_t)r.hdr->d_drops : 0; *waits = r.waits; *forced = r.forced; *pause = g_pause[0];
    return true;
}

void Census(char* out, int max) {
    // "[livewp] out0 2560x1600 shown=600 pub=602 drops=0 late=1 dec_us=8100 ring_kb=49152 fade=0"
    int p = 0;
    auto put = [&](const char* s) { while (*s && p < max - 1) out[p++] = *s++; };
    auto num = [&](uint64_t v) { char t[24]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 23); while (n && p < max - 1) out[p++] = t[--n]; };
    put("[livewp]");
    for (int i = 0; i < KWP_MAX_OUT; i++) {
        const Ring& r = g_ring[i];
        if (!r.on) continue;
        put(" out"); num((uint64_t)i); put(" "); num((uint64_t)r.w); put("x"); num((uint64_t)r.h);
        put(" shown="); num(r.frames);
        put(" pub="); num(r.hdr ? r.hdr->d_frames : 0);
        put(" drops="); num(r.hdr ? r.hdr->d_drops : 0);
        put(" late="); num(r.late);
        put(" dec_us="); num(r.dec_us);
        put(" ring_kb="); num(r.size >> 10);
        put(" pause="); num(g_pause[i]);
        put(" pol="); num((uint64_t)r.pol);
        put(" period_us="); num(r.period_us);
        put(" waits="); num(r.waits);
        put(" forced="); num(r.forced);
    }
    put(" fade="); num(g_fade ? 1 : 0);
    put(" fb="); num(g_fb_frames);
    out[p] = 0;
}

}  // namespace LiveWP

// end of file.
