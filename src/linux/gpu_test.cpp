// see gpu_test.h. the list /apps/gltest.txt has one line each: <shell command>
// runs as uid 1000, waits 60 s, prints output and exit code; & starts it and goes on.
#include "gpu_test.h"
#include "gpu_env.h"
#include "linux_syscall.h"
#include "../store/app_sandbox.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../kernel/kld_dri.h"
#include "../kernel/kld_broker.h"
#include "../proc/scheduler.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"

namespace GpuTest {

static bool g_on;
static const char* const LAYER = "/apps/alpine/root";
static int g_prof;
static int g_mode;           // 0 auto, 1 soft, 2 hard
static uint32_t g_tmo = 60000;

struct Bg { bool used; DetachedHandle h; Process* p; };
static Bg g_bg[16];

static bool starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
static uint32_t num(const char* s) { while (*s == ' ') s++; uint32_t v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (uint32_t)(*s++ - '0'); return v; }
static void log(const char* s) { SerialLogger::Log(s); }

void BootInit(const char* cmdline) {
    const char* k = "kurono.gltest=1";
    for (const char* p = cmdline; p && *p; p++) {
        int i = 0; while (k[i] && p[i] == k[i]) i++;
        if (!k[i]) { g_on = true; return; }
    }
}
bool Pending() { return g_on; }

static void print_file(const char* path) {
    int sz = KVFS::GetFileSize(path);
    if (sz <= 0) return;
    if (sz > 48000) sz = 48000;
    char* b = (char*)KernelHeap::Alloc((uint32_t)sz + 1);
    if (!b) return;
    int got = KVFS::ReadFile(path, b, (uint32_t)sz);
    if (got > 0) {
        b[got] = 0;
        for (char* l = b; *l; ) {
            char* e = l; while (*e && *e != '\n') e++;
            bool end = !*e; *e = 0;
            log("[gl>] "); log(l); log("\r\n");
            if (end) break;
            l = e + 1;
        }
    }
    KernelHeap::Free(b);
}

static bool spawn(const char* cmd, const char* outp, DetachedHandle* h, Process** pp) {
    const char* env[48]; int n = 0;
    static const char* const fixed[] = {
        "HOME=/home/user", "USER=user", "PATH=/usr/local/bin:/usr/bin:/bin", "LANG=C.UTF-8", "TERM=xterm-256color",
        "LD_LIBRARY_PATH=/apps/alpine/root/usr/lib:/apps/alpine/root/lib",
        "XDG_RUNTIME_DIR=/system/run/user/1000", "WAYLAND_DISPLAY=wayland-0", "XDG_SESSION_TYPE=wayland",
        "XDG_DATA_DIRS=/usr/share", "XDG_CONFIG_DIRS=/etc/xdg", "MOZ_ENABLE_WAYLAND=1",
        "GDK_BACKEND=wayland", "SDL_VIDEODRIVER=wayland", nullptr
    };
    for (int i = 0; fixed[i]; i++) env[n++] = fixed[i];
    if (g_mode == 1) { env[n++] = "LIBGL_ALWAYS_SOFTWARE=1"; env[n++] = "GALLIUM_DRIVER=llvmpipe"; }
    else if (g_mode == 0) n = GpuEnv::Put(env, n, 46);
    env[n] = nullptr;
    char* line = (char*)KernelHeap::Alloc(1400);
    if (!line) return false;
    int p = 0;
    auto cat = [&](const char* s) { while (*s && p < 1399) line[p++] = *s++; line[p] = 0; };
    cat("{ "); cat(cmd); cat("\n} >"); cat(outp); cat(" 2>&1");
    const char* av[] = { "sh", "-c", line, nullptr };
    if (!Userspace::IsReady()) Userspace::Init();
    Process* pr = ElfLoader::LoadELF64FromVFS("/usr/bin/busybox", "sh");
    if (!pr) { KernelHeap::Free(line); return false; }
    AppSandbox::Bind(pr, g_prof);
    if (Userspace::SpawnDetached(pr, av, env, 1000, 1000, h) < 0) {
        AppSandbox::TakeSpawn(pr); Scheduler::DestroyProcess(pr); KernelHeap::Free(line); return false;
    }
    *pp = pr;
    KernelHeap::Free(line);
    return true;
}

static void kill_all() {
    for (int i = 0; i < 256; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (!lp || !lp->active || lp->exited || (lp->task && lp->task->is_thread())) continue;
        if (AppSandboxSlotProfile(i) == g_prof) LinuxSyscall::PostSignalIdx(i, 9);
    }
}

static void reap_bg() {
    for (Bg& b : g_bg) {
        if (!b.used || Userspace::DetachedAlive(b.h)) continue;
        if (!b.h.exit_known) { b.h.exit_code = b.p->exit_code; b.h.exit_known = true; }
        int rc = Userspace::ReapDetached(b.h);
        log("[gltest] background exit rc="); SerialLogger::LogDec(rc); log("\r\n");
        b.used = false;
    }
}

static void run_line(const char* c) {
    while (*c == ' ') c++;
    if (!*c || *c == '#') return;
    log("[gltest] > "); log(c); log("\r\n");
    if (starts(c, "@wait-dri")) {
        uint32_t s = num(c + 9); uint64_t t0 = Timer::GetRealMs64();
        while (!KldDri::MinorAvailable(128) && Timer::GetRealMs64() - t0 < s * 1000ull) Scheduler::SleepMs(50);
        char st[128]; GpuEnv::Status(st, sizeof st);
        log("[gltest] gpu: "); log(st); log(" after ms="); SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0)); log("\r\n");
        return;
    }
    if (starts(c, "@sleep"))   { Scheduler::SleepMs(num(c + 6)); return; }
    if (starts(c, "@shot")) { while (*c && *c != ' ') c++; while (*c == ' ') c++; SerialLogger::Log("[gltest] SHOT "); SerialLogger::Log(c); SerialLogger::Log("\r\n"); Scheduler::SleepMs(2500); return; }   // tools/gpu/run.sh takes the picture
    if (starts(c, "@timeout")) { g_tmo = num(c + 8) * 1000; return; }
    if (starts(c, "@soft"))    { g_mode = 1; return; }
    if (starts(c, "@hard"))    { g_mode = 2; return; }
    if (starts(c, "@auto"))    { g_mode = 0; return; }
    if (starts(c, "@note"))    return;
    if (starts(c, "@killall")) { kill_all(); Scheduler::SleepMs(500); reap_bg(); return; }
    if (starts(c, "@killcontainer")) {
        const char* p = c + 14;
        while (*p == ' ') p++;
        int server = (*p >= '0' && *p <= '1') ? (*p - '0') : -1;
        bool ok = KldDri::KillContainer(server);
        if (!ok) log("[gltest] no container");
        else log("[gltest] container killed");
        if (server >= 0) { log(" "); SerialLogger::LogDec(server); }
        log("\r\n");
        return;
    }
    if (starts(c, "@status")) { char b[320]; KldDri::Status(b, sizeof b); log("[gltest] "); log(b); log("\r");
        log("[gltest] free_kb="); SerialLogger::LogDec((int)(PMM::GetFreeFrames() * 4)); log("\r\n"); return; }
    static uint32_t seq;
    char outp[40] = "/tmp/gltest-000.out";
    uint32_t s = seq++; outp[12] = (char)('0' + s / 100 % 10); outp[13] = (char)('0' + s / 10 % 10); outp[14] = (char)('0' + s % 10);
    char kout[48] = "/system"; { int k = 7; for (int i = 0; outp[i]; i++) kout[k++] = outp[i]; kout[k] = 0; }
    if (*c == '&') {
        for (Bg& b : g_bg) if (!b.used) {
            if (spawn(c + 1, outp, &b.h, &b.p)) b.used = true; else log("[gltest] spawn failed\r\n");
            break;
        }
        return;
    }
    DetachedHandle h; Process* p = nullptr;
    if (!spawn(c, outp, &h, &p)) { log("[gltest] spawn failed\r\n"); return; }
    uint64_t t0 = Timer::GetRealMs64(); bool cut = false;
    while (Userspace::DetachedAlive(h)) {
        if (Timer::GetRealMs64() - t0 > g_tmo) {
            cut = true;
            log("[gltest] TIMEOUT, killing\r\n");
            kill_all();
            break;
        }
        Scheduler::SleepMs(5);
    }
    if (!cut && !h.exit_known) { h.exit_code = p->exit_code; h.exit_known = true; }
    int rc = Userspace::ReapDetached(h);
    print_file(KVFS::Exists(outp) ? outp : kout);
    log("[gltest] exit rc="); SerialLogger::LogDec(cut ? -4 : rc);
    log(" ms="); SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0)); log("\r\n");
    reap_bg();
}

void Entry() {
    const char* list = "/apps/gltest.txt";
    for (int i = 0; i < 600 && !KVFS::Exists(list); i++) Scheduler::SleepMs(50);
    Scheduler::SleepMs(1500);
    const char* layers[] = { LAYER, nullptr };
    g_prof = AppSandbox::Create(layers, nullptr, false);
    int sz = KVFS::GetFileSize(list);
    char* b = sz > 0 ? (char*)KernelHeap::Alloc((uint32_t)sz + 1) : nullptr;
    if (!b || KVFS::ReadFile(list, b, (uint32_t)sz) != sz) { log("[gltest] no /apps/gltest.txt\r\n[gltest] DONE\r\n"); }
    else {
        b[sz] = 0;
        for (char* l = b; *l; ) {
            char* e = l; while (*e && *e != '\n') e++;
            bool end = !*e; *e = 0;
            run_line(l);
            if (end) break;
            l = e + 1;
        }
        log("[gltest] DONE\r\n");
    }
    for (;;) { reap_bg(); Scheduler::SleepMs(500); }
}

}  // namespace GpuTest
