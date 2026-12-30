// see kld_gpu_auto.h
#include "kld_gpu_auto.h"
#include "kld_auto.h"
#include "kld_broker.h"
#include "kld_dri.h"
#include "kld_fw.h"
#include "kld_igpu.h"
#include "kld_model.h"
#include "pmm.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../linux/dri_dev.h"
#include "../linux/gpu_env.h"
#include "../linux/gl_support.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"

// a build without the guard starts nothing by itself.
namespace HwTrial {
bool MayStart(const char* name) __attribute__((weak));
void Healthy(const char* name) __attribute__((weak));
void Failed(const char* name, const char* reason) __attribute__((weak));
void NotStarted(const char* name, const char* why) __attribute__((weak));
}

namespace KldGpu {
namespace {
struct Rec { char name[16]; volatile int state; };
Rec g_rec[4];
int g_nrec;
Spinlock g_rec_lock;
Choice g_choice = AUTO;

bool same(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
Rec* find(const char* f) {
    for (int i = 0; i < g_nrec; i++) if (same(g_rec[i].name, f)) return &g_rec[i];
    return nullptr;
}
bool starts(const char* p, const char* w) {
    while (*w && *p == *w) { p++; w++; }
    return !*w && (!*p || *p == ' ');
}
}  // namespace

void Parse(const char* cmdline) {
    const char* k = "kurono.gpu=";
    for (const char* p = cmdline; p && *p; p++) {
        if (p != cmdline && p[-1] != ' ') continue;
        int i = 0;
        while (k[i] && p[i] == k[i]) i++;
        if (k[i]) continue;
        const char* v = p + i;
        g_choice = starts(v, "intel") ? INTEL : starts(v, "nvidia") ? NVIDIA
                 : starts(v, "off") || starts(v, "0") ? OFF : AUTO;
    }
}

Choice Wanted() { return g_choice; }

State Get(const char* family) {
    SpinLockGuard g(g_rec_lock);
    Rec* r = find(family);
    return r ? (State)r->state : STARTING;
}

void Report(const char* family, State s, const char* why) {
    static const char* const word[] = { "starting", "serving", "not here", "refused", "failed" };
    {
        SpinLockGuard g(g_rec_lock);
        Rec* r = find(family);
        if (!r) {
            if (g_nrec >= 4) return;
            r = &g_rec[g_nrec];
            int i = 0;
            for (; family[i] && i < 15; i++) r->name[i] = family[i];
            r->name[i] = 0;
            g_nrec++;
        }
        r->state = s;
    }
    SerialLogger::Log("[gpu-pick] "); SerialLogger::Log(family); SerialLogger::Log(": ");
    SerialLogger::Log(word[s]);
    if (why && *why) { SerialLogger::Log(", "); SerialLogger::Log(why); }
    SerialLogger::Log("\r\n");
}
}  // namespace KldGpu

namespace KldGpuAuto {
namespace {

int g_flag = -1;                  // kurono.igpu.render=
bool g_test_hang;                 // kurono.igpu.test=hang
bool g_test_glrun;                // kurono.igpu.test=glrun: run glrun once for its env log
const char* g_state = "not looked for yet";
volatile bool g_idle, g_again;    // nothing was started this boot; look again

void say(const char* s) { SerialLogger::Log("[igpu-start] "); SerialLogger::Log(s); SerialLogger::Log("\r\n"); }

bool find_igpu(uint32_t* bdf, uint32_t* dev) {
    int n = KldBroker::ScanDeviceCount();
    for (int i = 0; i < n; i++) {
        uint32_t v, d, sv, sd, cc, b;
        if (!KldBroker::ScanDeviceAt(i, &b, &v, &d, &sv, &sd, &cc)) continue;
        if (v != 0x8086 || (cc >> 16) != 0x03) continue;
        bool need = false;
        if (!KldAuto::FamilyMatchDeviceByName("i915", v, d, sv, sd, cc, &need)) continue;
        *bdf = b; *dev = d;
        return true;
    }
    return false;
}

bool firmware_there() {
    const char* f = "/system/lib/firmware/i915/mtl_guc_70.bin";
    KldFw::EnsureFileFamily(f, "i915");
    return KVFS::Resolve(f) != nullptr;
}

void failed(const char* why) {
    g_state = why;
    say(why);
    if (HwTrial::Failed) HwTrial::Failed("igpu", why);
    KldGpu::Report("i915", KldGpu::FAILED, why);
}

// not started, nothing went wrong.
void left(KldGpu::State s, const char* why) {
    g_state = why;
    say(why);
    if (HwTrial::NotStarted) HwTrial::NotStarted("igpu", why);
    KldGpu::Report("i915", s, why);
}

[[noreturn]] void park() { for (;;) Scheduler::SleepMs(60000); }

}  // namespace

[[noreturn]] void glrun_proof()
{
    Scheduler::SleepMs(10000);
    char out[256];
    const char* av[] = { "glrun", "/system/bin/busybox", "true", nullptr };
    int n = GlSupport::CmdRun(nullptr, 3, av, out, (int)sizeof(out));
    if (n < 0) n = 0;
    if (n > (int)sizeof(out) - 1) n = (int)sizeof(out) - 1;
    out[n] = 0;
    SerialLogger::Log("[igpu-test] glrun out: "); SerialLogger::Log(out); SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

void BootInit(const char* cmdline) {
    KldGpu::Parse(cmdline);
    if (!KldModel::Enabled())
        KldModel::BootInit(cmdline);
    KldAuto::ParseModelRigs(cmdline);
    const char* k = "kurono.igpu.render=";
    for (const char* p = cmdline; p && *p; p++) {
        if (p != cmdline && p[-1] != ' ') continue;
        int i = 0;
        while (k[i] && p[i] == k[i]) i++;
        if (!k[i]) g_flag = p[i] == '0' ? 0 : 1;
    }
    const char* h = "kurono.igpu.test=hang";
    for (const char* p = cmdline; p && *p; p++) {
        if (p != cmdline && p[-1] != ' ') continue;
        int i = 0;
        while (h[i] && p[i] == h[i]) i++;
        if (!h[i] && (!p[i] || p[i] == ' ' || p[i] == '\t')) g_test_hang = true;
    }
    h = "kurono.igpu.test=glrun";
    for (const char* p = cmdline; p && *p; p++) {
        if (p != cmdline && p[-1] != ' ') continue;
        int i = 0;
        while (h[i] && p[i] == h[i]) i++;
        if (!h[i] && (!p[i] || p[i] == ' ' || p[i] == '\t')) g_test_glrun = true;
    }
}

static void try_start();

static void wait_asked() {
    __atomic_store_n(&g_idle, true, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_again, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(250);
    __atomic_store_n(&g_again, false, __ATOMIC_RELEASE);
}

void Entry() {
    if (g_test_glrun)
        Scheduler::SpawnKernelProcess("glrun-proof", glrun_proof, PRIO_NORMAL, 64, 64 * 1024);
    // this driver has not run on the real gpu; a kernel swap returns by itself only
    // in its first seconds. kurono.igpu.render=1 starts it at boot; otherwise start it by hand.
    if (g_flag != 1) {
        left(KldGpu::REFUSED, "waits to be started by hand (kos driver restart i915)");
        wait_asked();
    }
    for (;;) {
        try_start();              // comes back only when nothing was started
        wait_asked();
    }
}

// by hand (`kos driver restart i915`): the same way as after the desktop, render only and guarded.
// started any other way the driver would take the screen.
int StartNow(uint32_t wait_ms, const char** why) {
    if (!__atomic_exchange_n(&g_idle, false, __ATOMIC_ACQ_REL)) { *why = g_state; return -1; }
    __atomic_store_n(&g_again, true, __ATOMIC_RELEASE);
    int r = -1;
    for (uint32_t t = 0; t < wait_ms; t += 100) {
        Scheduler::SleepMs(100);
        if (KldGpu::Get("i915") == KldGpu::SERVING) { r = 0; break; }
        if (__atomic_load_n(&g_idle, __ATOMIC_ACQUIRE) || KldGpu::Get("i915") == KldGpu::FAILED) break;
    }
    *why = g_state;
    return r;
}

static void try_start() {
    using namespace KldGpu;
    if (g_flag == 0) return left(REFUSED, "turned off (kurono.igpu.render=0)");
    if (Wanted() == OFF) return left(REFUSED, "turned off (kurono.gpu=off)");
    if (Wanted() == NVIDIA) return left(REFUSED, "the nvidia card was chosen (kurono.gpu=nvidia)");
    Scheduler::SleepMs(3000);
    uint32_t bdf = 0, dev = 0;
    if (!find_igpu(&bdf, &dev)) return left(NOT_HERE, "no intel gpu this driver knows");
    if (KldAuto::RunningFamilyFor(bdf)) return left(REFUSED, "already driven by another container");
    if (!KldAuto::ImageReady("i915")) return left(NOT_HERE, "KLDI915.ELF is not on the KURONO partition");
    // without the guc nothing runs on this gpu generation.
    if (dev == 0x7D67 && !firmware_there())
        return left(NOT_HERE, "its firmware is not installed (Settings, Linux, Download)");
    if (HwTrial::MayStart) {
        if (!HwTrial::MayStart("igpu")) return left(REFUSED, "left off by the start guard");
    } else if (g_flag != 1) {
        return left(REFUSED, "no start guard in this build, not started");
    }
    KldIgpu::SetShare(true);
    DriDev::g_enabled = true;
    g_state = "starting";
    if (!KldAuto::StartLate("i915", bdf)) { failed("the container could not be started"); park(); }
    // healthy is 3 s in a row of service. a container that dies on the way is
    // restarted twice by its supervisor, that is not a failure yet. 90 s hold
    // three starts with firmware load, engine requests and the fill test.
    int up = 0;
    for (int i = 0; i < 900 && up < 30 && !KldAuto::LateGaveUp("i915"); i++) {
        Scheduler::SleepMs(100);
        up = GpuEnv::Driving("i915") ? up + 1 : 0;
    }
    if (up < 30) {
        // nothing may attach after this was said: the fallback starts on it.
        KldAuto::StopLate("i915");
        for (int i = 0; i < 100 && !KldAuto::LateGaveUp("i915"); i++) Scheduler::SleepMs(100);
        failed(KldIgpu::Why()[0] ? KldIgpu::Why() : "the gpu did not pass its check, programs stay on software");
        park();
    }
    KldIgpu::DisplayIntact(true);
    g_state = "running";
    say("PASS render only, programs use the gpu");
    if (HwTrial::Healthy) HwTrial::Healthy("igpu");
    Report("i915", SERVING, "");
    if (g_test_hang && KldModel::IsModel(bdf)) {
        uint64_t p = KldModel::BarPagePhys(0, 0x190ff0 / 4096);
        if (p) {
            *(volatile uint32_t*)((uint8_t*)PMM::PhysToVirt(p) + (0x190ff0 & 0xfff)) = 0xdead;
            SerialLogger::Log("[igpu-test] hang: engine held still\r\n");
        }
    }
    // the supervisor restarts a dead container twice. once it gives up, the
    // fallback may have the job.
    while (!KldAuto::LateGaveUp("i915")) Scheduler::SleepMs(1000);
    failed("the graphics driver stopped and could not be restarted");
    park();
}

int Status(char* out, int cap) {
    int p = 0;
    for (const char* s = g_state; *s && p < cap - 1; ) out[p++] = *s++;
    if (cap > 0) out[p] = 0;
    return p;
}

}  // namespace KldGpuAuto

// end of file.
