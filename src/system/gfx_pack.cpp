// see gfx_pack.h
#include "gfx_pack.h"
#include "linux_get.h"
#include "../store/store_native.h"
#include "../kernel/kld_broker.h"
#include "../kernel/kld_nvidia.h"
#include "../kernel/kld_auto.h"
#include "../kernel/kld_dri.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"
#include "../linux/linux_syscall.h"
#include "../linux/gpu_env.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"

namespace {

const char* const kBase[] = {
    "mesa-dri-gallium", "mesa-egl", "mesa-gbm", "mesa-gl", "mesa-gles",
    "vulkan-loader", "mesa-vulkan-swrast"
};
const char* const kIntel[] = { "mesa-vulkan-intel", "intel-media-driver" };
const char* const kNvidia[] = { "mesa-vulkan-nouveau" };

// installed sizes of the v3.23 closures (see GLPACK.md)
const uint64_t kBaseBytes = 249821584ull;
const uint64_t kIntelBytes = 78342950ull;
const uint64_t kNvidiaBytes = 15174946ull;

uint16_t g_fake_ven, g_fake_dev;
volatile bool g_running, g_failed, g_want, g_want_rm, g_cancel, g_worker_up, g_removing;
volatile int g_pack_on = -1;      // -1 unknown, 0 no, 1 yes (marker checked lazily)
StoreNative::Progress g_prog;
char g_why[128], g_detail[160];

int sl(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void sc(char* d, const char* s, int cap) { int i = 0; if (s) for (; s[i] && i < cap - 1; i++) d[i] = s[i]; if (cap > 0) d[i] = 0; }
void sa(char* d, const char* s, int cap) { int n = sl(d); sc(d + n, s, cap - n); }
bool seq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool sstarts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
int hex4(const char* p, const char** e) {
    uint32_t v = 0; int n = 0;
    for (; n < 4; n++, p++) {
        char c = *p; int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                    : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) break;
        v = v * 16 + (uint32_t)d;
    }
    *e = p;
    return n == 4 ? (int)v : -1;
}
void log(const char* a, const char* b = nullptr) {
    SerialLogger::Log("[gfx] "); SerialLogger::Log(a); if (b) SerialLogger::Log(b); SerialLogger::Log("\r\n");
}

bool marker_on() {
    int v = __atomic_load_n(&g_pack_on, __ATOMIC_ACQUIRE);
    if (v >= 0) return v == 1;
    char ver[40];
    bool on = StoreNative::PackState("gfx", ver, sizeof(ver), nullptr);
    __atomic_store_n(&g_pack_on, on ? 1 : 0, __ATOMIC_RELEASE);
    return on;
}

uint8_t kind_of_vendor(uint32_t ven, uint32_t dev) {
    if (ven == 0x8086) return GfxPack::K_INTEL;
    if (ven == 0x10de) return GfxPack::K_NVIDIA;
    if (ven == 0x1af4 && (dev == 0x1050 || dev == 0x1010)) return GfxPack::K_VIRTIO;
    return 0;
}
bool served(uint32_t ven) {
    if (ven == 0x8086) return KldAuto::FamilyKnown("i915") || KldAuto::FamilyEmbedded("i915");
    if (ven == 0x10de) return false;      // asked for by itself in detect_kind
    if (ven == 0x1af4) return KldAuto::FamilyKnown("virtio_gpu") || KldAuto::FamilyEmbedded("virtio_gpu");
    return false;
}
uint8_t detect_kind() {
    uint8_t k = 0;
    if (g_fake_ven) k |= kind_of_vendor(g_fake_ven, g_fake_dev);   // test device, treated as served
    int n = KldBroker::ScanDeviceCount();
    for (int i = 0; i < n; i++) {
        uint32_t bdf, ven, dev, sv, sd, cc;
        if (!KldBroker::ScanDeviceAt(i, &bdf, &ven, &dev, &sv, &sd, &cc)) continue;
        if (((cc >> 16) & 0xFFu) != 0x03u) continue;
        uint8_t kk = kind_of_vendor(ven, dev);
        if (kk && served(ven)) k |= kk;
    }
    // the nvidia card may still be without power, and one that drives a screen is left alone.
    if (KldNvidia::MayServe()) k |= GfxPack::K_NVIDIA;
    return k;
}
int build_roots(uint8_t kind, const char** out) {
    int n = 0;
    for (unsigned i = 0; i < sizeof(kBase) / sizeof(kBase[0]); i++) out[n++] = kBase[i];
    if (kind & GfxPack::K_INTEL) for (unsigned i = 0; i < sizeof(kIntel) / sizeof(kIntel[0]); i++) out[n++] = kIntel[i];
    if (kind & GfxPack::K_NVIDIA) for (unsigned i = 0; i < sizeof(kNvidia) / sizeof(kNvidia[0]); i++) out[n++] = kNvidia[i];
    return n;
}

void worker_entry() {
    for (;;) {
        if (__atomic_load_n(&g_want, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_want, false, __ATOMIC_RELEASE);
            uint8_t kind = detect_kind();
            const char* roots[16]; int nr = build_roots(kind, roots);
            for (uint32_t i = 0; i < sizeof(g_prog); i++) ((char*)&g_prog)[i] = 0;
            g_prog.step = StoreNative::S_INDEX;
            sc(g_prog.line, "Starting", sizeof(g_prog.line));
            int rc = StoreNative::PackInstall("gfx", roots, nr, &g_prog, &g_cancel);
            if (rc == 0) {
                __atomic_store_n(&g_failed, false, __ATOMIC_RELEASE);
                __atomic_store_n(&g_pack_on, 1, __ATOMIC_RELEASE);
                g_why[0] = 0; g_detail[0] = 0;
                log("installed");
            } else {
                __atomic_store_n(&g_failed, true, __ATOMIC_RELEASE);
                sc(g_why, StoreNative::WhyText(g_prog.why), sizeof(g_why));
                sc(g_detail, g_prog.detail, sizeof(g_detail));
                log("install failed: ", g_why);
            }
            __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
            __atomic_store_n(&g_cancel, false, __ATOMIC_RELEASE);
        } else if (__atomic_load_n(&g_want_rm, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_want_rm, false, __ATOMIC_RELEASE);
            for (uint32_t i = 0; i < sizeof(g_prog); i++) ((char*)&g_prog)[i] = 0;
            g_prog.step = StoreNative::S_INSTALL;
            sc(g_prog.line, "Removing", sizeof(g_prog.line));
            int rc = StoreNative::PackRemove("gfx", &g_prog);
            if (rc == 0) {
                __atomic_store_n(&g_failed, false, __ATOMIC_RELEASE);
                __atomic_store_n(&g_pack_on, 0, __ATOMIC_RELEASE);
                log("removed");
            } else {
                __atomic_store_n(&g_failed, true, __ATOMIC_RELEASE);
                sc(g_why, StoreNative::WhyText(g_prog.why), sizeof(g_why));
            }
            __atomic_store_n(&g_removing, false, __ATOMIC_RELEASE);
            __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
        }
        Scheduler::SleepMs(120);
    }
}

bool worker_start() {
    if (__atomic_load_n(&g_worker_up, __ATOMIC_ACQUIRE)) return true;
    if (!Scheduler::SpawnKernelProcess("gfxpack", worker_entry, PRIO_NORMAL, 64, 256)) return false;
    __atomic_store_n(&g_worker_up, true, __ATOMIC_RELEASE);
    return true;
}

}  // namespace

namespace GfxPack {

void BootInit(const char* cmdline) {
    if (!cmdline) return;
    // kurono.gfxpci=VVVV:DDDD: a display device qemu does not have (test)
    const char* k = "kurono.gfxpci=";
    for (const char* p = cmdline; p && *p; p++) {
        if (p != cmdline && p[-1] != ' ' && p[-1] != '\t') continue;
        int i = 0; while (k[i] && p[i] == k[i]) i++;
        if (k[i]) continue;
        const char* e;
        int v = hex4(p + i, &e);
        if (v > 0 && *e == ':') {
            int d = hex4(e + 1, &e);
            if (d > 0) { g_fake_ven = (uint16_t)v; g_fake_dev = (uint16_t)d; log("test pci device"); }
        }
    }
}

bool Needed() { return detect_kind() != 0; }

const char* KindName() {
    uint8_t k = detect_kind();
    if ((k & (K_INTEL | K_NVIDIA)) == (K_INTEL | K_NVIDIA)) return "Intel and NVIDIA";
    if (k & K_INTEL) return "Intel";
    if (k & K_NVIDIA) return "NVIDIA";
    if (k & K_VIRTIO) return "Virtio";
    return "None";
}

uint64_t SizeBytes() {
    uint8_t k = detect_kind();
    uint64_t n = k ? kBaseBytes : 0;
    if (k & K_INTEL) n += kIntelBytes;
    if (k & K_NVIDIA) n += kNvidiaBytes;
    return n;
}

Info State() {
    Info i;
    for (uint32_t k = 0; k < sizeof(i); k++) ((char*)&i)[k] = 0;
    uint8_t kind = detect_kind();
    i.kind = kind;
    i.size_bytes = SizeBytes();
    char ver[40]; uint64_t bytes = 0;
    bool inst = marker_on();
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        i.phase = DOWNLOADING;
        i.pct = g_prog.pct;
        if (i.pct > 100) i.pct = 100;
        i.dl_done = g_prog.dl_done; i.dl_total = g_prog.dl_total;
        sc(i.label, g_prog.line[0] ? g_prog.line : (g_removing ? "Removing" : "Starting"), sizeof(i.label));
        if (__atomic_load_n(&g_removing, __ATOMIC_ACQUIRE)) sc(i.label, "Removing", sizeof(i.label));
        return i;
    }
    if (inst) {
        i.phase = INSTALLED;
        i.pct = 100;
        if (StoreNative::PackState("gfx", ver, sizeof(ver), &bytes)) {
            sc(i.version, ver, sizeof(i.version));
            if (bytes) i.size_bytes = bytes;
        }
        sc(i.label, "Installed", sizeof(i.label));
        return i;
    }
    if (__atomic_load_n(&g_failed, __ATOMIC_ACQUIRE)) {
        i.phase = FAILED;
        sc(i.why, g_why, sizeof(i.why));
        sc(i.label, g_why[0] ? g_why : "Install failed", sizeof(i.label));
        return i;
    }
    if (!kind) { i.phase = NOT_NEEDED; sc(i.label, "Not needed", sizeof(i.label)); return i; }
    i.phase = NOT_INSTALLED;
    sc(i.label, "Not installed", sizeof(i.label));
    return i;
}

bool Start() {
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) return false;
    if (!Needed()) return false;
    char ver[40];
    if (marker_on() && StoreNative::PackState("gfx", ver, sizeof(ver), nullptr)) return true;
    if (!worker_start()) return false;
    __atomic_store_n(&g_failed, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cancel, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_removing, false, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < sizeof(g_prog); i++) ((char*)&g_prog)[i] = 0;
    g_prog.step = StoreNative::S_INDEX;
    sc(g_prog.line, "Starting", sizeof(g_prog.line));
    __atomic_store_n(&g_running, true, __ATOMIC_RELEASE);
    __atomic_store_n(&g_want, true, __ATOMIC_RELEASE);
    return true;
}

bool Remove() {
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) return false;
    char ver[40];
    if (!marker_on() || !StoreNative::PackState("gfx", ver, sizeof(ver), nullptr)) return false;
    if (!worker_start()) return false;
    __atomic_store_n(&g_failed, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cancel, false, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < sizeof(g_prog); i++) ((char*)&g_prog)[i] = 0;
    g_prog.step = StoreNative::S_INSTALL;
    sc(g_prog.line, "Removing", sizeof(g_prog.line));
    __atomic_store_n(&g_removing, true, __ATOMIC_RELEASE);
    __atomic_store_n(&g_running, true, __ATOMIC_RELEASE);
    __atomic_store_n(&g_want_rm, true, __ATOMIC_RELEASE);
    return true;
}

void Cancel() {
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) && !__atomic_load_n(&g_removing, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_cancel, true, __ATOMIC_RELEASE);
}

bool FirstBootDefault() { return Needed() && LinuxGet::Online(nullptr, 0); }

bool ResolvePath(const char* abs, char* out, int cap) {
    if (!abs || abs[0] != '/' || cap <= 0) return false;
    bool under = sstarts(abs, "/usr/") || seq(abs, "/usr") ||
                 sstarts(abs, "/etc/vulkan") || sstarts(abs, "/etc/drirc");
    if (!under) return false;
    if (!marker_on()) return false;
    char cand[256]; sc(cand, "/apps/alpine/root", sizeof(cand)); sa(cand, abs, sizeof(cand));
    if (!KVFS::Exists(cand)) return false;
    sc(out, cand, cap);
    return true;
}

// boot self test
char g_test[96];
void SetBootTest(const char* spec) { sc(g_test, spec, sizeof(g_test)); }
bool BootTestPending() { return g_test[0] != 0; }

static bool app_install(const char* pkg, bool with_trial) {
    StoreNative::Options o;
    for (uint32_t i = 0; i < sizeof(o); i++) ((char*)&o)[i] = 0;
    o.id = pkg; o.name = pkg; o.pkg = pkg;
    o.skip_trial = !with_trial;
    StoreNative::Progress pr; StoreNative::TrialResult tr;
    for (uint32_t i = 0; i < sizeof(pr); i++) ((char*)&pr)[i] = 0;
    int rc = StoreNative::Install(o, &pr, &tr, nullptr);
    SerialLogger::Log("[gfxtest] app "); SerialLogger::Log(pkg);
    SerialLogger::Log(" rc="); SerialLogger::LogDec(rc);
    SerialLogger::Log(" step="); SerialLogger::LogDec(pr.step);
    SerialLogger::Log(" why="); SerialLogger::LogDec(pr.why);
    SerialLogger::Log(" "); SerialLogger::Log(pr.detail);
    SerialLogger::Log("\r\n");
    return rc == 0 && StoreNative::Find(pkg, nullptr);
}

static bool app_remove(const char* pkg) {
    int rc = StoreNative::Remove(pkg, nullptr);
    bool gone = !StoreNative::Find(pkg, nullptr);
    SerialLogger::Log("[gfxtest] app remove "); SerialLogger::Log(pkg);
    SerialLogger::Log(" rc="); SerialLogger::LogDec(rc);
    SerialLogger::Log(" gone="); SerialLogger::LogDec(gone ? 1 : 0); SerialLogger::Log("\r\n");
    return rc == 0 && gone;
}

static bool file_there(const char* p) {
    bool e = KVFS::Exists(p);
    SerialLogger::Log(e ? "[gfxtest] file yes " : "[gfxtest] file no  "); SerialLogger::Log(p); SerialLogger::Log("\r\n");
    return e;
}

static uint32_t read_text(const char* p, char* out, int cap) {
    int n = KVFS::Exists(p) ? KVFS::ReadFile(p, out, (uint32_t)(cap - 1)) : 0;
    if (n < 0) n = 0;
    out[n] = 0;
    return (uint32_t)n;
}

// run one program with NO LD_LIBRARY_PATH and no app profile: the pack's path
// mapping is what makes its libraries and drivers visible
static bool gl_run(const char* prog, const char* outp, uint32_t ms, bool wl_dbg) {
    KVFS::Unlink(outp);
    char cmd[260]; sc(cmd, "exec ", sizeof(cmd)); sa(cmd, prog, sizeof(cmd));
    sa(cmd, " > ", sizeof(cmd)); sa(cmd, outp, sizeof(cmd)); sa(cmd, " 2>&1", sizeof(cmd));
    const char* av[] = { "sh", "-c", cmd, nullptr };
    const char* env[] = {
        "HOME=/home/user", "USER=user", "PATH=/usr/local/bin:/usr/bin:/bin", "TERM=xterm-256color",
        "XDG_RUNTIME_DIR=/system/run/user/1000", "WAYLAND_DISPLAY=wayland-0", "XDG_SESSION_TYPE=wayland",
        "XDG_DATA_DIRS=/usr/local/share:/usr/share", "XDG_CONFIG_DIRS=/etc/xdg",
        "MOZ_ENABLE_WAYLAND=1", "GDK_BACKEND=wayland", nullptr
    };
    const char* ev[48]; int en = 0;
    for (int i = 0; env[i] && en < 40; i++) ev[en++] = env[i];
    if (wl_dbg && en < 40) ev[en++] = "WAYLAND_DEBUG=1";
    en = GpuEnv::Put(ev, en, 46);
    ev[en] = nullptr;
    if (!Userspace::IsReady()) Userspace::Init();
    if (!Userspace::CanSpawnDetached()) { SerialLogger::Log("[gfxtest] cannot spawn\r\n"); return false; }
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/busybox", "sh");
    if (!p) { SerialLogger::Log("[gfxtest] no busybox\r\n"); return false; }
    DetachedHandle h;
    LinuxSyscall::ClearConsoleOutput();
    if (Userspace::SpawnDetached(p, av, ev, 1000, 1000, &h) < 0) {
        Scheduler::DestroyProcess(p);
        SerialLogger::Log("[gfxtest] spawn failed\r\n");
        return false;
    }
    uint64_t t0 = Timer::GetRealMs64();
    while (Userspace::DetachedAlive(h) && Timer::GetRealMs64() - t0 < ms) Scheduler::SleepMs(50);
    if (Userspace::DetachedAlive(h)) {
        // kill the leader (sh exec'd the program, same pid)
        for (int i = 0; i < 256; i++) {
            LinuxProcess* lp = LinuxSyscall::GetProcess(i);
            if (lp && lp->active && !lp->exited && lp->pid == (uint32_t)h.lpid) {
                LinuxSyscall::PostSignalIdx(i, 9);
            }
        }
        for (int k = 0; k < 30 && Userspace::DetachedAlive(h); k++) Scheduler::SleepMs(50);
    }
    int rc = h.exit_known ? h.exit_code : -1;
    if (!Userspace::DetachedAlive(h)) {
        if (!h.exit_known) { h.exit_code = p->exit_code; h.exit_known = true; }
        rc = Userspace::ReapDetached(h);
    }
    static char out[64000];
    uint32_t n = read_text(outp, out, sizeof(out));
    SerialLogger::Log("[gfxtest] gl exit="); SerialLogger::LogDec(rc);
    SerialLogger::Log(" bytes="); SerialLogger::LogDec((int)n); SerialLogger::Log("\r\n");
    char* l = out;
    int lines = 0;
    while (*l && lines < 24) {
        char* e = l; while (*e && *e != '\n' && *e != '\r') e++;
        bool end = !*e; char save = *e; *e = 0;
        if (*l) { SerialLogger::Log("[gfxtest] gl> "); SerialLogger::Log(l); SerialLogger::Log("\r\n"); lines++; }
        *e = save;
        if (end) break;
        l = e + 1;
        while (*l == '\n' || *l == '\r') l++;
    }
    bool got = false;
    for (const char* q = out; *q; q++) {
        if (sstarts(q, "GL_RENDERER") || sstarts(q, "glmark2 Score") || sstarts(q, "EGL_VERSION") ||
            sstarts(q, "wl_surface") || sstarts(q, "OpenGL ES")) { got = true; break; }
    }
    return got;
}

void BootTestEntry() {
    char line[96];
    bool net = false;
    uint64_t t0 = Timer::GetRealMs64();
    while ((net = LinuxGet::Online(line, sizeof(line))) == false && Timer::GetRealMs64() - t0 < 180000) Scheduler::SleepMs(500);
    Scheduler::SleepMs(1500);
    Info i = State();
    SerialLogger::Log("[gfxtest] needed="); SerialLogger::LogDec(Needed() ? 1 : 0);
    SerialLogger::Log(" kind="); SerialLogger::Log(KindName());
    SerialLogger::Log(" phase="); SerialLogger::LogDec(i.phase);
    SerialLogger::Log(" size="); SerialLogger::LogDec((int)i.size_bytes);
    SerialLogger::Log(" net="); SerialLogger::LogDec(net ? 1 : 0);
    SerialLogger::Log(" firstboot="); SerialLogger::LogDec(FirstBootDefault() ? 1 : 0);
    SerialLogger::Log("\r\n");
    if (seq(g_test, "status") || seq(g_test, "needed")) {
        SerialLogger::Log("[gfxtest] DONE PASS\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    auto wait_done = [&]() -> Info {
        for (;;) {
            Info s = State();
            if (s.phase != DOWNLOADING) return s;
            Scheduler::SleepMs(300);
        }
    };
    auto do_install = [&](bool expect_fail) -> bool {
        if (!Start()) {
            Info s = State();
            if (s.phase == INSTALLED) { SerialLogger::Log("[gfxtest] already installed\r\n"); return !expect_fail; }
            SerialLogger::Log("[gfxtest] start refused\r\n"); return false;
        }
        Info s = wait_done();
        SerialLogger::Log("[gfxtest] install phase="); SerialLogger::LogDec(s.phase);
        SerialLogger::Log(" version="); SerialLogger::Log(s.version);
        SerialLogger::Log(" why="); SerialLogger::Log(s.why);
        SerialLogger::Log("\r\n");
        bool ok = (s.phase == INSTALLED);
        return expect_fail ? !ok : ok;
    };
    auto do_remove = [&]() -> bool {
        if (!Remove()) { SerialLogger::Log("[gfxtest] remove refused\r\n"); return false; }
        Info s = wait_done();
        SerialLogger::Log("[gfxtest] remove phase="); SerialLogger::LogDec(s.phase);
        SerialLogger::Log(" why="); SerialLogger::Log(s.why); SerialLogger::Log("\r\n");
        return s.phase != INSTALLED;
    };
    bool ok = false;
    if (seq(g_test, "install")) ok = do_install(false);
    else if (seq(g_test, "expectfail")) ok = do_install(true);
    else if (seq(g_test, "remove")) ok = do_remove();
    else if (seq(g_test, "cycle")) { ok = do_install(false) && do_remove() && do_install(false); }
    else if (seq(g_test, "appbefore")) {
        bool a1 = app_install("mesa-utils", false);
        bool need_before = KVFS::Exists("/apps/alpine/root/usr/lib/libEGL.so.1.0.0");
        bool p1 = do_install(false);
        bool a2 = app_install("mesa-utils", false);  // already installed: update path reuses it
        bool rm = do_remove();
        bool keep = file_there("/apps/alpine/root/usr/lib/libEGL.so.1.0.0");
        bool ar = app_remove("mesa-utils");
        bool gone = !KVFS::Exists("/apps/alpine/root/usr/lib/libEGL.so.1.0.0");
        SerialLogger::Log("[gfxtest] appbefore a1="); SerialLogger::LogDec(a1 ? 1 : 0);
        SerialLogger::Log(" need="); SerialLogger::LogDec(need_before ? 1 : 0);
        SerialLogger::Log(" pack="); SerialLogger::LogDec(p1 ? 1 : 0);
        SerialLogger::Log(" a2="); SerialLogger::LogDec(a2 ? 1 : 0);
        SerialLogger::Log(" rm="); SerialLogger::LogDec(rm ? 1 : 0);
        SerialLogger::Log(" kept="); SerialLogger::LogDec(keep ? 1 : 0);
        SerialLogger::Log(" apprm="); SerialLogger::LogDec(ar ? 1 : 0);
        SerialLogger::Log(" gone="); SerialLogger::LogDec(gone ? 1 : 0); SerialLogger::Log("\r\n");
        ok = a1 && need_before && p1 && a2 && rm && keep && ar && gone;
    } else if (seq(g_test, "both")) {   // the store and the pack at the same moment, then each removed
        bool st = Start();
        bool a1 = app_install("mesa-utils", false);
        Info s = wait_done();
        bool both = st && a1 && s.phase == INSTALLED;
        const char* need[] = { "/apps/alpine/root/usr/lib/libEGL.so.1.0.0", "/apps/alpine/root/usr/lib/libGL.so.1.2.0",
                               "/apps/alpine/root/usr/lib/libgallium-25.2.7.so", "/apps/alpine/root/usr/bin/eglinfo" };
        bool files = true;
        for (const char* f : need) files = file_there(f) && files;
        bool ar = app_remove("mesa-utils");
        bool kept = file_there(need[0]) && file_there(need[2]);
        bool rm = do_remove();
        bool gone = !KVFS::Exists(need[0]) && !KVFS::Exists(need[2]);
        SerialLogger::Log("[gfxtest] both="); SerialLogger::LogDec(both ? 1 : 0);
        SerialLogger::Log(" files="); SerialLogger::LogDec(files ? 1 : 0);
        SerialLogger::Log(" kept="); SerialLogger::LogDec(kept ? 1 : 0);
        SerialLogger::Log(" gone="); SerialLogger::LogDec(gone ? 1 : 0); SerialLogger::Log("\r\n");
        ok = both && files && ar && kept && rm && gone;
    } else if (seq(g_test, "appafter")) {
        bool p1 = do_install(false);
        bool a1 = app_install("mesa-utils", false);
        bool rmapp = app_remove("mesa-utils");
        bool keep = file_there("/apps/alpine/root/usr/lib/libEGL.so.1.0.0");
        bool rm = do_remove();
        bool gone = !KVFS::Exists("/apps/alpine/root/usr/lib/libEGL.so.1.0.0");
        SerialLogger::Log("[gfxtest] appafter pack="); SerialLogger::LogDec(p1 ? 1 : 0);
        SerialLogger::Log(" app="); SerialLogger::LogDec(a1 ? 1 : 0);
        SerialLogger::Log(" apprm="); SerialLogger::LogDec(rmapp ? 1 : 0);
        SerialLogger::Log(" kept="); SerialLogger::LogDec(keep ? 1 : 0);
        SerialLogger::Log(" rm="); SerialLogger::LogDec(rm ? 1 : 0);
        SerialLogger::Log(" gone="); SerialLogger::LogDec(gone ? 1 : 0); SerialLogger::Log("\r\n");
        ok = p1 && a1 && rmapp && keep && rm && gone;
    } else if (seq(g_test, "gl")) {
        ok = do_install(false);
        if (ok) ok = app_install("mesa-demos", false);
        if (ok) {
            char st[128]; GpuEnv::Status(st, sizeof(st));
            SerialLogger::Log("[gfxtest] gpu env: "); SerialLogger::Log(st); SerialLogger::Log("\r\n");
            if (GpuEnv::Hardware()) {
                char ds[320]; KldDri::Status(ds, sizeof(ds));
                SerialLogger::Log("[gfxtest] dri: "); SerialLogger::Log(ds); SerialLogger::Log("\r\n");
            }
            const char* ecmd = GpuEnv::Hardware() ? "/apps/alpine/root/usr/bin/eglinfo -B -p gbm"
                                                  : "/apps/alpine/root/usr/bin/eglinfo -p wayland";
            bool info = gl_run(ecmd, "/system/tmp/gfxgl.info", 6000, false);
            bool gears = gl_run("/apps/alpine/root/usr/bin/es2gears_wayland", "/system/tmp/gfxgl.out", 7000, true);
            if (GpuEnv::Hardware()) {
                char ds[320]; KldDri::Status(ds, sizeof(ds));
                SerialLogger::Log("[gfxtest] dri after: "); SerialLogger::Log(ds); SerialLogger::Log("\r\n");
            }
            SerialLogger::Log("[gfxtest] gl info="); SerialLogger::LogDec(info ? 1 : 0);
            SerialLogger::Log(" gears="); SerialLogger::LogDec(gears ? 1 : 0); SerialLogger::Log("\r\n");
            ok = info && gears;
        }
        app_remove("mesa-demos");
    } else ok = false;
    SerialLogger::Log(ok ? "[gfxtest] DONE PASS\r\n" : "[gfxtest] DONE FAIL\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace GfxPack
