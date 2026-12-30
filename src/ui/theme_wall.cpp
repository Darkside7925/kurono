#include "theme_wall.h"
#include "theme.h"
#include "modern_draw.h"
#include "../kernel/pmm.h"
#include "../kernel/taskmem.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../drivers/mouse.h"
#include "../drivers/graphics.h"
#include "../proc/scheduler.h"

namespace ThemeWall {
static uint32_t generation;
static bool painted, custom, keep_next;

// the arrow takes the theme's two cursor colours, black and white without one
static void cursor() {
    const bool on = Theme::Active();
    Mouse::SetCursorColors(on ? Theme::Opaque(Theme::C().cursorLine) : 0xFF000000u, on ? Theme::Opaque(Theme::C().cursor) : 0xFFFFFFFFu);
}

void Override() {
    if (painted) { painted = false; custom = true; }
}

void KeepPicked() {
    custom = true;
    keep_next = generation != Theme::Generation();
}

static uint32_t sample(const uint8_t* p) {
    return 0xff000000 | p[0] | (p[1] << 8) | (p[2] << 16);
}

// centre crop like the host svg, with 8-bit bilinear weights.
static bool load(uint32_t* pixels, int w, int h, const char* id, bool dark, bool yield = false) {
    constexpr int W = 1440, H = 900, bytes = W*H*3;
    char file[] = "W       BGR";
    int k = 0;
    while (k < 6 && id[k] >= 'a' && id[k] <= 'z') {
        file[k+1] = id[k] - 'a' + 'A';
        ++k;
    }
    file[k+1] = dark ? 'D' : 'L';
    uint64_t size = 0;
    if (!k || DiskLog::StatRootFile(file,&size) || size != bytes) return false;
    auto* raw = (uint8_t*)PMM::AllocBytes(bytes);
    if (!raw) return false;
    bool ok = DiskLog::ReadRootFile(file,raw,bytes,nullptr) == 0;
    if (ok) {
        int step = (w*H >= h*W) ? (W<<16)/w : (H<<16)/h;
        int left = ((W<<16) - w*step + step - 65536)/2;
        int top = ((H<<16) - h*step + step - 65536)/2;
        for (int y = 0; y < h; ++y) {
            if (yield && !(y & 63)) Scheduler::CondResched();   // the worker shares its cpu
            int v = top + step*y;
            if (v < 0) v = 0;
            int j = v>>16, dy = j == H-1 ? 0 : W*3;
            const uint8_t* row = raw + j*W*3;
            for (int x = 0; x < w; ++x) {
                int u = left + step*x;
                if (u < 0) u = 0;
                int i = u>>16, dx = i == W-1 ? 0 : 3;
                const uint8_t* p = row + i*3;
                int t = (u>>8)&255;
                auto mix = [t](const uint8_t* a, int d) {
                    return MDraw::Mix(sample(a),sample(a+d),t);
                };
                pixels[y*w+x] = MDraw::Mix(mix(p,dx),mix(p+dy,dx),(v>>8)&255);
            }
        }
    }
    PMM::FreeBytes(raw,bytes);
    return ok;
}

// a theme change reads its 3.9 mb picture and scales it on another cpu (wall-load) while
// the old look stays up, so the first frame only copies. doing it inline cost 31 ms of a
// 37 ms frame; kurono.theme.preload=0 restores that.
static bool g_preload = true;
void SetPreload(bool on) { g_preload = on; }
enum { PRE_IDLE, PRE_WANTED, PRE_DONE };
static volatile int g_pre = PRE_IDLE;
static struct { char id[24]; bool dark, ok; int w, h; uint32_t* px; } g_job;
static bool g_worker = false;

[[noreturn]] static void worker_entry() {
    for (;;) {
        if (__atomic_load_n(&g_pre, __ATOMIC_ACQUIRE) == PRE_WANTED) {
            g_job.ok = load(g_job.px, g_job.w, g_job.h, g_job.id, g_job.dark, true);
            __atomic_store_n(&g_pre, (int)PRE_DONE, __ATOMIC_RELEASE);
        }
        Scheduler::SleepMs(4);
    }
}

static bool job_is(const char* id, bool dark, int w, int h) {
    if (g_job.dark != dark || g_job.w != w || g_job.h != h) return false;
    int i = 0;
    while (id[i] && id[i] == g_job.id[i]) i++;
    return id[i] == g_job.id[i];
}

static void drop_job() {
    if (g_job.px) PMM::FreeBytes(g_job.px, (size_t)g_job.w*g_job.h*4);
    g_job.px = nullptr;
    __atomic_store_n(&g_pre, (int)PRE_IDLE, __ATOMIC_RELEASE);
}

// true = go on with the change (the picture is ready, or cannot be prepared);
// false = still loading, ask again next frame. gui only.
bool Prepare(const char* id, bool dark, int w, int h) {
    if (!g_preload || custom || w <= 0 || h <= 0) return true;
    const int st = __atomic_load_n(&g_pre, __ATOMIC_ACQUIRE);
    if (st == PRE_WANTED) return false;
    if (st == PRE_DONE && job_is(id,dark,w,h)) return true;
    if (st == PRE_DONE) drop_job();   // prepared for another look
    if (!g_worker) {
        g_worker = Scheduler::SpawnKernelProcess("wall-load", worker_entry, PRIO_NORMAL, 64, 4096) != nullptr;
        if (!g_worker) return true;
    }
    g_job.px = (uint32_t*)PMM::AllocBytes((size_t)w*h*4);
    if (!g_job.px) return true;
    int i = 0;
    for (; id[i] && i < (int)sizeof(g_job.id) - 1; i++) g_job.id[i] = id[i];
    g_job.id[i] = 0;
    g_job.dark = dark; g_job.w = w; g_job.h = h; g_job.ok = false;
    __atomic_store_n(&g_pre, (int)PRE_WANTED, __ATOMIC_RELEASE);
    return false;
}

void Fill(uint32_t* pixels, int w, int h) {
    cursor();
    bool ok = false, have = false;
    if (__atomic_load_n(&g_pre, __ATOMIC_ACQUIRE) == PRE_DONE && job_is(Theme::Cur().id, Theme::Dark(), w, h)) {
        ok = g_job.ok; have = true;
        if (ok) __builtin_memcpy(pixels, g_job.px, (size_t)w*h*4);
        drop_job();
    }
    if (!have) ok = load(pixels,w,h,Theme::Cur().id,Theme::Dark());
    if (!ok) {
        for (int y = 0; y < h; ++y) {
            uint32_t c = MDraw::Mix(Theme::C().bg, Theme::C().win2, y*255/h);
            for (int x = 0; x < w; ++x) pixels[y*w+x] = c;
        }
    }
    SerialLogger::Log(!ok ? "[wall] fallback " : have ? "[wall] ready " : "[wall] loaded ");
    SerialLogger::Log(Theme::Cur().id);
    SerialLogger::Log(Theme::Dark() ? " dark\r\n" : " light\r\n");
}

// reuse the desktop cache so a transition only needs one extra screen.
void Update(uint32_t*& pixels, int w, int h, size_t& bytes, int& rows, bool& image, uint32_t& revision, bool defer) {
    bool changed = generation != Theme::Generation();
    if (changed) {
        generation = Theme::Generation();
        custom = keep_next;
        keep_next = false;
        cursor();
    }
    if (!Theme::Active()) {
        if (painted) {
            if (pixels) {
                TaskMem::UnchargeFrames(pixels);
                PMM::FreeBytes(pixels,bytes);
            }
            pixels = nullptr; bytes = 0; rows = 0;
            image = painted = false;
            ++revision;
        }
        return;
    }
    if (custom || w <= 0 || h <= 0) return;
    if (defer && !pixels) return;   // rebuilt when it is needed again
    size_t need = (size_t)w*h*4;
    if (pixels && bytes == need && rows == h && painted && !changed) return;
    if (pixels && bytes != need) {
        TaskMem::UnchargeFrames(pixels);
        PMM::FreeBytes(pixels,bytes);
        pixels = nullptr;
    }
    if (!pixels) {
        pixels = (uint32_t*)PMM::AllocBytes(need);
        if (!pixels) { bytes = 0; rows = 0; image = painted = false; return; }
        TaskMem::ChargeFrames(pixels,need);
    }
    bytes = need;
    rows = h;
    Fill(pixels,w,h);
    painted = image = true;
    ++revision;
}
}
