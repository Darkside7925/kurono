// linux_get: the setup's linux and driver downloads. see linux_get.h.
#include "../kernel/kld_nvidia.h"
#include "../security/admin.h"
#include "linux_get.h"
#include "kasset.h"
#include "wifi_fw.h"
#include "ui_config.h"
#include "../virt/vm_host.h"
#include "../virt/vnet.h"
#include "../drivers/disklog.h"
#include "../drivers/usb.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../kernel/pci.h"
#include "../kernel/kld_fw.h"
#include "../proc/scheduler.h"
#include "../proc/kernel_processes.h"   // yields of the download job
#include "../proc/spinlock.h"
#include "../linux/linux_syscall.h"
#include "../net/network.h"

#if __has_include("lg_fw_table.h")
#include "lg_fw_table.h"
#define LG_HAVE_FW 1
#else
#define LG_HAVE_FW 0
#endif

extern "C" {
    // tools/linuxget/kit + the guest overlays + the static guest tools, as a
    // ustar (src/Makefile, guestkit.tar). weak: a build without it has no
    // linux download.
    extern const uint8_t _binary_guestkit_tar_start[] __attribute__((weak));
    extern const uint8_t _binary_guestkit_tar_end[]   __attribute__((weak));
}

extern bool ls_boot_flag(const char* token);   // linux_syscall.cpp

namespace {

// small string helpers
int  sl(const char* s) { int n = 0; if (s) while (s[n]) n++; return n; }
void scpy(char* d, const char* s, int mx) { int i = 0; if (s) for (; s[i] && i < mx - 1; i++) d[i] = s[i]; if (mx > 0) d[i] = 0; }
void scat(char* d, const char* s, int mx) { int n = sl(d); int i = 0; if (s) while (s[i] && n < mx - 1) d[n++] = s[i++]; if (mx > 0) d[n] = 0; }
bool seq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
bool starts(const char* s, const char* p) { if (!s || !p) return false; while (*p) if (*s++ != *p++) return false; return true; }
void utoa(uint64_t v, char* out) {
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 23);
    for (int i = 0; i < n; i++) out[i] = t[n - 1 - i];
    out[n] = 0;
}
void scatu(char* d, uint64_t v, int mx) { char t[24]; utoa(v, t); scat(d, t, mx); }
uint64_t parse_u(const char* s, const char** end = nullptr) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0');
    if (end) *end = s;
    return v;
}
// "12.3 MB"
void fmt_mb(uint64_t b, char* out, int mx) {
    uint64_t t = (b * 10 + (1u << 19)) >> 20;
    out[0] = 0;
    scatu(out, t / 10, mx);
    if (t < 1000) { char d[3] = { '.', (char)('0' + t % 10), 0 }; scat(out, d, mx); }
    scat(out, " MB", mx);
}
void log(const char* a, const char* b = nullptr, const char* c = nullptr) {
    SerialLogger::Log("[linuxget] ");
    SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (c) SerialLogger::Log(c);
    SerialLogger::Log("\r\n");
}
void logu(const char* a, uint64_t v, const char* b = "") {
    SerialLogger::Log("[linuxget] ");
    SerialLogger::Log(a);
    SerialLogger::LogDec((int)v);
    SerialLogger::Log(b);
    SerialLogger::Log("\r\n");
}

// sha-256 (fips 180-4), for the firmware pins and the builder's hand back
struct Sha256 { uint32_t h[8]; uint64_t len; uint8_t buf[64]; uint32_t n; };
const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
inline uint32_t ror(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }
void sha_block(Sha256* s, const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = ((uint32_t)p[4*i] << 24) | ((uint32_t)p[4*i+1] << 16) | ((uint32_t)p[4*i+2] << 8) | p[4*i+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i-15], 7) ^ ror(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ror(w[i-2], 17) ^ ror(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
void sha256_hex(const uint8_t* d, uint64_t n, char out[65]) {
    Sha256 s;
    static const uint32_t H0[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    for (int i = 0; i < 8; i++) s.h[i] = H0[i];
    uint64_t i = 0;
    for (; i + 64 <= n; i += 64) {
        sha_block(&s, d + i);
        if ((i & 0x3FFFFu) == 0x3FFC0u) KernelProcesses::SvcResched();   // every 256 KB
    }
    uint8_t t[128];
    uint32_t r = (uint32_t)(n - i);
    for (uint32_t k = 0; k < r; k++) t[k] = d[i + k];
    t[r] = 0x80;
    uint32_t tl = (r < 56) ? 64 : 128;
    for (uint32_t k = r + 1; k < tl; k++) t[k] = 0;
    uint64_t bits = n * 8;
    for (int k = 0; k < 8; k++) t[tl - 1 - k] = (uint8_t)(bits >> (8 * k));
    sha_block(&s, t);
    if (tl == 128) sha_block(&s, t + 64);
    static const char hx[] = "0123456789abcdef";
    for (int k = 0; k < 8; k++)
        for (int j = 0; j < 4; j++) {
            uint8_t b = (uint8_t)(s.h[k] >> (24 - 8 * j));
            out[k * 8 + j * 2] = hx[b >> 4];
            out[k * 8 + j * 2 + 1] = hx[b & 15];
        }
    out[64] = 0;
}

// job state
bool g_enabled = true;
char g_alp_mirror[128] = "https://dl-cdn.alpinelinux.org/alpine";
char g_alp_branch[16]  = "v3.23";
char g_deb_mirror[128] = "http://deb.debian.org/debian";
char g_deb_release[16] = "trixie";
char g_deb_security[128] = "http://security.debian.org/debian-security";
char g_fw_base[160] = "";             // kurono.lg.fwbase=, else the table's LG_FW_BASE
uint32_t g_ram_mb = 0;                 // builder ram, 0 = per distro
uint16_t g_fake_ven = 0, g_fake_dev = 0;   // kurono.lg.fwtest=VVVV:DDDD: a device qemu cannot have

const char* const TMP = "/system/stage/lg";
const char* const SHARE = "/home/user/vmshare";
const uint64_t RANGE = 4ull << 20;
const uint32_t IMG_MB = 3072;          // the developer scripts' default size

Spinlock g_lock;                       // g_st and the request
LinuxGet::Status g_st;
volatile int  g_req = 0;
int           g_req_distro = -1;
uint32_t      g_req_flags = 0;
volatile bool g_cancel = false;
volatile bool g_busy = false;
bool          g_worker_up = false;
uint64_t      g_t0 = 0;

// live counters, read by GetStatus without the worker (it may sit in a helper)
volatile uint64_t g_kbytes = 0;        // bytes the kernel side fetched this job
volatile uint64_t g_vm_rx0 = 0;        // builder: VNet::RxBytes at its start
volatile bool     g_vm_on = false;
volatile uint64_t g_phase_base = 0;    // done bytes of the current phase before the running fetch
volatile uint64_t g_phase_total = 0;
volatile uint64_t g_build_need = 0;    // the builder's latest KB: need, and rx when it said so
volatile uint64_t g_build_need_rx = 0;

// rate: a few (ms, bytes) samples taken by GetStatus
uint64_t g_rs_t[8], g_rs_b[8];
int g_rs_n = 0, g_rs_at = 0;

void set_phase(int ph, const char* label) {
    SpinLockGuard g(g_lock);
    g_st.phase = ph;
    if (label) scpy(g_st.label, label, sizeof(g_st.label));
    g_phase_base = 0;
    g_phase_total = 0;
    log("phase: ", label ? label : "-");
}
void set_label(const char* label) { SpinLockGuard g(g_lock); scpy(g_st.label, label, sizeof(g_st.label)); }
void set_detail(const char* d) { SpinLockGuard g(g_lock); scpy(g_st.detail, d, sizeof(g_st.detail)); }
void set_pct(int p) { SpinLockGuard g(g_lock); if (p > g_st.pct) g_st.pct = p > 100 ? 100 : p; }
bool cancelled() { return __atomic_load_n(&g_cancel, __ATOMIC_ACQUIRE); }

// the download sink: a kvfs node whose writes land in a kernel buffer
uint8_t* volatile g_sink = nullptr;
volatile uint64_t g_sink_cap = 0, g_sink_base = 0, g_sink_hi = 0;
int sink_write(KVFSNode*, uint32_t off, uint32_t len, const uint8_t* buf) {
    uint8_t* dst = g_sink;                 // read once: the worker may clear it
    uint64_t at = g_sink_base + off;
    if (!dst || at + len > g_sink_cap) return KVFS_ERR_NO_MEM;
    for (uint32_t i = 0; i < len; i++) dst[at + i] = buf[i];
    if (at + len > g_sink_hi) {
        __atomic_add_fetch(&g_kbytes, (at + len) - g_sink_hi, __ATOMIC_RELAXED);
        g_sink_hi = at + len;
    }
    return (int)len;
}

// run a ring-3 helper to its end, detached when this boot can so a cancel or
// stuck download can be cut off, else the blocking launcher. why gets its console
// chatter. rc: exit code, -1 not startable, -3 cancelled, -4 timed out.
int run_prog(const char* path, const char* const* av, char* why, int wcap, uint32_t timeout_ms) {
    if (why && wcap) why[0] = 0;
    if (!KVFS::Exists(path)) return -1;
    if (!Userspace::IsReady()) Userspace::Init();
    Process* p = ElfLoader::LoadELF64FromVFS(path, av[0]);
    if (!p) return -1;
    AdminGate::StageLease lease(p->pid);   // it writes the download into /system/stage
    const char* envp[] = { "PATH=/usr/bin:/bin", "HOME=/root", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    int rc;
    if (Userspace::CanSpawnDetached()) {
        DetachedHandle h;
        int sr = Userspace::SpawnDetached(p, av, envp, 0, 0, &h);
        if (sr < 0) { Scheduler::DestroyProcess(p); return -1; }
        uint64_t t0 = Timer::GetRealMs64();
        int cut = 0;
        // a 5 ms poll like Userspace::RunDetached: a helper that exits and is
        // reaped between two polls is never seen Terminated, and only a waiter
        // this quick may read the code off the struct (the free-later ring keeps
        // it >= 2 s)
        while (Userspace::DetachedAlive(h)) {
            if (cancelled()) { cut = -3; break; }
            if (timeout_ms && Timer::GetRealMs64() - t0 > timeout_ms) { cut = -4; break; }
            Scheduler::SleepMs(5);
        }
        if (!cut && !h.exit_known) { h.exit_code = p->exit_code; h.exit_known = true; }
        rc = Userspace::ReapDetached(h);
        if (cut) rc = cut;
    } else {
        rc = Userspace::RunProcessWithArgs(p, av, envp);
        Scheduler::DestroyProcess(p);
    }
    if (why && wcap > 1) {
        int n = LinuxSyscall::ReadConsoleOutput(why, wcap - 1);
        if (n < 0) n = 0;
        why[n] = 0;
        for (int i = 0; i < n; i++) if (why[i] == '\n' || why[i] == '\r' || why[i] == '\t') why[i] = ' ';
    }
    return rc;
}

const char* kfetch_reason(int rc) {
    switch (rc) {
        case -1: return "the kfetch helper is not in this build";
        case -3: return "cancelled";
        case -4: return "the download stalled";
        case 2:  return "bad download address";
        case 3:  return "could not resolve or reach the mirror (is the network up?)";
        case 4:  return "the mirror's tls certificate did not check out (or the clock is wrong)";
        case 5:  return "the mirror answered with an http error";
        case 6:  return "the download was cut short";
        default: return "the download helper failed";
    }
}

// fetch url into buf. size known (> 0): exactly that many bytes, in ranges,
// from *have on (resume); else one plain get of at most cap bytes (*have = got).
// every range is retried 4 times with a growing pause. 0 ok, else a kfetch rc
int fetch(const char* url, uint8_t* buf, uint64_t size, uint64_t cap, uint64_t* have, char* why, int wcap) {
    KVFS::Mkdirs(TMP);
    // one sink node for the whole boot, never unlinked: a helper cut off mid
    // write may still reach it after we moved on (its hook then refuses)
    static const char* SINK = "/system/stage/lg/.sink";
    if (!KVFS::Exists(SINK)) KVFS::CreateFile(SINK);
    KVFSNode* sink = KVFS::Resolve(SINK);
    if (!sink) { scpy(why, "could not make the download sink", wcap); return -1; }
    g_sink_cap = 0;
    g_sink = buf;
    g_sink_cap = size ? size : cap;
    sink->dev_write = sink_write;
    int rc = 0;
    if (!size) {
        for (int attempt = 0; attempt < 4; attempt++) {
            if (cancelled()) { rc = -3; break; }
            g_sink_base = 0; g_sink_hi = 0;
            const char* av[] = { "kfetch", "-q", url, SINK, nullptr };
            rc = run_prog("/usr/bin/kfetch", av, why, wcap, 120000);
            if (rc == 0 || rc == -1 || rc == -3 || rc == 2) break;
            log("retrying a download: ", why);
            Scheduler::SleepMs(1000u << attempt);
        }
        if (rc == 0) *have = g_sink_hi;
    } else {
        uint64_t first = *have;
        while (first < size && rc == 0) {
            uint64_t last = first + RANGE - 1;
            if (last >= size) last = size - 1;
            char rng[48]; rng[0] = 0;
            scatu(rng, first, sizeof(rng)); scat(rng, "-", sizeof(rng)); scatu(rng, last, sizeof(rng));
            for (int attempt = 0; attempt < 5; attempt++) {
                if (cancelled()) { rc = -3; break; }
                g_sink_base = first; g_sink_hi = first;
                const char* av[] = { "kfetch", "-q", "-r", rng, url, SINK, nullptr };
                rc = run_prog("/usr/bin/kfetch", av, why, wcap, 180000);
                if (rc == 0 && g_sink_hi == last + 1) break;
                if (rc == 0) rc = 6;
                if (rc == -1 || rc == -3 || rc == 2) break;
                log("retrying a range: ", why);
                // the bytes of the failed try are on the meter already; keep them,
                // they were really fetched
                Scheduler::SleepMs(1000u << attempt);
            }
            if (rc != 0) break;
            first = last + 1;
            *have = first;
            g_phase_base += (uint64_t)(last + 1 - (g_sink_base));
        }
    }
    g_sink = nullptr;
    g_sink_cap = 0;
    g_sink_hi = 0; g_sink_base = 0;
    // the helper's own chatter goes to the log; the person reads a sentence
    if (rc != 0 && why) {
        if (why[0]) log("download failed: ", why);
        scpy(why, kfetch_reason(rc), wcap);
    }
    return rc;
}

// packages (kept between runs of one boot, so a retry resumes)
struct Pkg {
    const char* name;
    char     ver[48];
    char     q1[64];
    uint64_t size;
    uint8_t* buf;
    uint64_t alloc;
    uint64_t have;
};
Pkg g_pkgs[3] = { { "linux-virt", "", "", 0, nullptr, 0, 0 },
                  { "busybox-static", "", "", 0, nullptr, 0, 0 },
                  { "apk-tools-static", "", "", 0, nullptr, 0, 0 } };
void pkg_free(Pkg& p) {
    if (p.buf) PMM::FreeBytes(p.buf, (size_t)p.alloc);
    p.buf = nullptr; p.alloc = 0; p.have = 0; p.size = 0; p.ver[0] = 0; p.q1[0] = 0;
}

void tmp_path(char* out, int mx, const char* name) { scpy(out, TMP, mx); scat(out, "/", mx); scat(out, name, mx); }

// "6.18.64-r0" -> "6.18.64-0-virt" (alpine's kernel release naming)
void kv_from_ver(const char* v, char* out, int mx) {
    int n = sl(v), r = -1;
    for (int i = n - 1; i > 0; i--) if (v[i] == 'r' && v[i - 1] == '-') { r = i; break; }
    if (r < 0) { scpy(out, v, mx); scat(out, "-virt", mx); return; }
    int i = 0;
    for (; i < r - 1 && i < mx - 1; i++) out[i] = v[i];
    out[i] = 0;
    scat(out, "-", mx);
    scat(out, v + r + 1, mx);
    scat(out, "-virt", mx);
}

// the firmware
struct FwNeed { int blob; const char* family; bool ok; };
const int FW_MAX = 64;
FwNeed g_fw[FW_MAX];
int g_fw_n = 0;
char g_fw_line[96];

bool wifi_family(const char* f) {
    return seq(f, "iwlwifi") || seq(f, "mt7921e") || seq(f, "mt7925") ||
           seq(f, "rtw89") || seq(f, "ath11k") || seq(f, "ath12k");
}

void fw_add(int blob, const char* fam) {
    for (int i = 0; i < g_fw_n; i++) if (g_fw[i].blob == blob && seq(g_fw[i].family, fam)) return;
    if (g_fw_n < FW_MAX) { g_fw[g_fw_n].blob = blob; g_fw[g_fw_n].family = fam; g_fw[g_fw_n].ok = false; g_fw_n++; }
}

// present pci and usb devices x the pinned table. the families in the table come
// from the drivers' own id and cfg data (tools/linuxget/gen_fw_table.py).
int fw_scan(uint64_t* bytes) {
    g_fw_n = 0;
    g_fw_line[0] = 0;
    uint64_t total = 0;
#if LG_HAVE_FW
    const char* fams[8]; int nf = 0;
    auto match = [&](uint16_t ven, uint16_t did, uint16_t sv, uint16_t sd, const char* only) {
        for (int i = 0; i < lg_fw_dev_n; i++) {
            const LgFwDev& e = lg_fw_devs[i];
            if (only && !seq(e.family, only)) continue;
            if (e.vendor != ven || e.device != did) continue;
            if (seq(e.family, "nouveau") && KldNvidia::Off()) continue;   // 64 MB, not with kurono.kld.nvidia=0
            if (e.subvendor != 0xFFFF && e.subvendor != sv) continue;
            if (e.subdevice != 0xFFFF && e.subdevice != sd) continue;
            for (int k = 0; k < e.count; k++) fw_add(lg_fw_dev_blob[e.first + k], e.family);
            if (wifi_family(e.family)) {
                fw_add(lg_fw_regdb, "");
                fw_add(lg_fw_regdb_p7s, "");
            }
            bool seen = false;
            for (int q = 0; q < nf; q++) if (seq(fams[q], e.family)) seen = true;
            if (!seen && nf < 8) fams[nf++] = e.family;
            break;   // most specific row first
        }
    };
    if (g_fake_ven) match(g_fake_ven, g_fake_dev, 0xFFFF, 0xFFFF, nullptr);
    for (int bus = 0; bus < 256; bus++)
        for (int dev = 0; dev < 32; dev++)
            for (int fn = 0; fn < 8; fn++) {
                uint16_t ven = PCI::GetVendor((uint8_t)bus, (uint8_t)dev, (uint8_t)fn);
                if (ven == 0xFFFF || ven == 0) { if (fn == 0) break; continue; }
                uint16_t did = PCI::GetDevice((uint8_t)bus, (uint8_t)dev, (uint8_t)fn);
                uint32_t ss = PCI::Read32((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0x2C);
                uint16_t sv = (uint16_t)(ss & 0xFFFF), sd = (uint16_t)(ss >> 16);
                match(ven, did, sv, sd, nullptr);
                if (fn == 0 && !(PCI::Read8((uint8_t)bus, (uint8_t)dev, 0, 0x0E) & 0x80)) break;
            }
    for (int i = 0; i < USB::GetDeviceCount(); i++) {
        const USBDeviceInfo* d = USB::GetDevice(i);
        if (d && d->connected) match(d->vendor_id, d->product_id, 0xFFFF, 0xFFFF, "btusb");
    }
    for (int k = 0; k < lg_fw_r8152_n; k++) fw_add(lg_fw_r8152[k], "r8152");
    if (lg_fw_r8152_n) {
        bool seen = false;
        for (int q = 0; q < nf; q++) if (seq(fams[q], "r8152")) seen = true;
        if (!seen && nf < 8) fams[nf++] = "r8152";

    }
    for (int i = 0; i < g_fw_n; i++) total += lg_fw_blobs[g_fw[i].blob].size;
    for (int q = 0; q < nf; q++) {
        if (q) scat(g_fw_line, ", ", sizeof(g_fw_line));
        const char* f = fams[q];
        scat(g_fw_line, seq(f, "iwlwifi") ? "Intel Wi-Fi"
                      : (seq(f, "mt7921e") || seq(f, "mt7925")) ? "MediaTek Wi-Fi"
                      : seq(f, "rtw89") ? "Realtek Wi-Fi"
                      : (seq(f, "ath11k") || seq(f, "ath12k")) ? "Qualcomm Wi-Fi"
                      : seq(f, "btusb") ? "Bluetooth"
                      : seq(f, "i915") ? "Intel graphics"
                      : seq(f, "nouveau") ? "NVIDIA graphics"
                      : seq(f, "r8169") ? "Realtek Ethernet"
                      : seq(f, "r8152") ? "USB Ethernet adapters"
                      : seq(f, "tg3") ? "Broadcom Ethernet" : f, sizeof(g_fw_line));
    }
#endif
    if (bytes) *bytes = total;
    return g_fw_n;
}

#if LG_HAVE_FW
void upper83(const char* s, char* out, int mx) {
    int i = 0;
    for (; s[i] && i < mx - 1; i++) out[i] = (s[i] >= 'a' && s[i] <= 'z') ? (char)(s[i] - 32) : s[i];
    out[i] = 0;
}
// a linux-firmware path in a url: everything outside [A-Za-z0-9._/-] as %XX
void url_path(char* d, const char* s, int mx) {
    static const char hx[] = "0123456789ABCDEF";
    int n = sl(d);
    for (; *s && n < mx - 4; s++) {
        char c = *s;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '/' || c == '-';
        if (ok) d[n++] = c;
        else { d[n++] = '%'; d[n++] = hx[((uint8_t)c) >> 4]; d[n++] = hx[c & 15]; }
    }
    d[n] = 0;
}

// download, check and store every needed file; then each family's manifest,
// keeping lines of an older manifest for names this job does not provide (a
// hand-packed store stays usable). false when any file failed.
bool do_firmware(char* why, int wcap) {
    uint64_t total = 0;
    fw_scan(&total);
    { SpinLockGuard g(g_lock); g_st.fw_files = g_fw_n; g_st.fw_have = 0; }
    if (!g_fw_n) { log("firmware: nothing this machine needs is in the table"); return true; }
    set_phase(LinuxGet::PH_FIRMWARE, "Downloading drivers");
    g_phase_total = total;
    bool all = true;
    for (int i = 0; i < g_fw_n && !cancelled(); i++) {
        const LgFwBlob& b = lg_fw_blobs[g_fw[i].blob];
        char lab[72]; scpy(lab, "Downloading drivers (", sizeof(lab));
        scatu(lab, (uint64_t)(i + 1), sizeof(lab)); scat(lab, " of ", sizeof(lab)); scatu(lab, (uint64_t)g_fw_n, sizeof(lab)); scat(lab, ")", sizeof(lab));
        set_label(lab);
        log("firmware: ", b.name);
        uint64_t alloc = ((uint64_t)b.size + 4095) & ~4095ull;
        uint8_t* buf = (uint8_t*)PMM::AllocBytes((size_t)alloc);
        if (!buf) { scpy(why, "out of memory for a firmware file", wcap); all = false; break; }
        uint64_t have = 0;
        int rc = 0;
        // the setup ISO carries the Wi-Fi set: serve the pinned
        // bytes from the image before going to the network, so the ISO session
        // needs no download for a card in that set. the pin is still checked.
        uint32_t carried = 0;
        uint8_t* cimg = WiFiFw::Read(b.name, &carried);
        if (cimg) {
            if (carried == b.size) {
                for (uint32_t k = 0; k < carried; k++) buf[k] = cimg[k];
                have = carried;
                log("firmware: ", b.name, " from the ISO");
            } else {
                log("firmware: ", b.name, " carried size differs, downloading");
            }
            KernelHeap::Free(cimg);
        }
        if (!have) {
            char url[512];
            if (starts(b.path, "https://")) scpy(url, b.path, sizeof(url));   // the wireless-regdb files, a whole url
            else {
                scpy(url, g_fw_base[0] ? g_fw_base : LG_FW_BASE, sizeof(url));
                url_path(url, b.path, sizeof(url));
                scat(url, "?h=", sizeof(url)); scat(url, LG_FW_TAG, sizeof(url));
            }
            // git.kernel.org's plain view is dynamic: one get, no ranges
            rc = fetch(url, buf, 0, b.size, &have, why, wcap);
        }
        char hex[65];
        auto good = [&]() {
            if (rc != 0 || have != b.size) return false;
            sha256_hex(buf, have, hex);
            return seq(hex, b.sha256);
        };
        bool ok = good();
        // the project's own copy at gitlab: the first server may be down, or answer with a web page
        // instead of the file. the pinned checksum decides, not the server.
        if (!ok && rc != -3 && !starts(b.path, "https://") && !g_fw_base[0]) {
            char url[512];
            scpy(url, LG_FW_BASE2, sizeof(url)); scat(url, LG_FW_TAG "/", sizeof(url));
            url_path(url, b.path, sizeof(url));
            log("firmware: ", b.name, " trying the second source");
            have = 0;
            rc = fetch(url, buf, 0, b.size, &have, why, wcap);
            ok = good();
        }
        g_phase_base += b.size;
        if (!ok) {
            log("firmware: ", b.name, rc ? " download failed" : " size or sha256 does not match the pin, dropped");
            if (!rc) scpy(why, "a firmware file did not match its pinned checksum", wcap);
            PMM::FreeBytes(buf, (size_t)alloc);
            all = false;
            if (rc == -3) break;
            continue;
        }
        char path[64];
        if (!g_fw[i].family[0]) {
            scpy(path, "FIRMWARE/", sizeof(path));
            scat(path, seq(b.name, "regulatory.db") ? "REGULATO.DB" : "REGULATO.P7S", sizeof(path));
        } else {
            char fam[16]; upper83(g_fw[i].family, fam, sizeof(fam));
            scpy(path, "FIRMWARE/", sizeof(path)); scat(path, fam, sizeof(path)); scat(path, "/LG", sizeof(path));
            char num[8]; int v = g_fw[i].blob;
            for (int k = 5; k >= 0; k--) { num[k] = (char)('0' + v % 10); v /= 10; }
            num[6] = 0;
            scat(path, num, sizeof(path)); scat(path, ".BIN", sizeof(path));
        }
        int wr = DiskLog::WritePathFile(path, buf, b.size);
        PMM::FreeBytes(buf, (size_t)alloc);
        if (wr != 0) {
            log("firmware: writing ", path, " failed");
            scpy(why, DiskLog::RootFileMsg(wr), wcap);
            all = false;
            continue;
        }
        log("firmware: ", b.name, " ok");
        g_fw[i].ok = true;
        { SpinLockGuard g(g_lock); g_st.fw_have++; }
    }
    // manifests, one per family
    for (int i = 0; i < g_fw_n; i++) {
        const char* fam = g_fw[i].family;
        if (!fam[0]) continue;
        bool first = true;
        for (int k = 0; k < i; k++) if (seq(g_fw[k].family, fam)) first = false;
        if (!first) continue;
        char famu[16]; upper83(fam, famu, sizeof(famu));
        char mpath[48]; scpy(mpath, "FIRMWARE/", sizeof(mpath)); scat(mpath, famu, sizeof(mpath)); scat(mpath, "/MANIFEST.TXT", sizeof(mpath));
        const uint32_t MCAP = 32u << 10;
        char* m = (char*)KernelHeap::Alloc(MCAP);
        char* old = (char*)KernelHeap::Alloc(MCAP + 1);
        if (!m || !old) { if (m) KernelHeap::Free(m); if (old) KernelHeap::Free(old); all = false; continue; }
        m[0] = 0;
        scat(m, "# kld firmware store, written by the kurono setup from linux-firmware ", MCAP);
        scat(m, LG_FW_TAG, MCAP);
        scat(m, "\n# name store size sha256\n", MCAP);
        for (int k = 0; k < g_fw_n; k++) {
            if (!seq(g_fw[k].family, fam) || !g_fw[k].ok) continue;
            const LgFwBlob& b = lg_fw_blobs[g_fw[k].blob];
            char st[16] = "LG"; char num[8]; int v = g_fw[k].blob;
            for (int q = 5; q >= 0; q--) { num[q] = (char)('0' + v % 10); v /= 10; }
            num[6] = 0;
            scat(st, num, sizeof(st)); scat(st, ".BIN", sizeof(st));
            scat(m, b.name, MCAP); scat(m, " ", MCAP); scat(m, st, MCAP); scat(m, " ", MCAP);
            scatu(m, b.size, MCAP); scat(m, " ", MCAP); scat(m, b.sha256, MCAP); scat(m, "\n", MCAP);
        }
        uint32_t osz = 0;
        if (DiskLog::ReadPathFile(mpath, old, MCAP, &osz) == 0 && osz) {
            old[osz] = 0;
            for (char* p = old; *p; ) {
                char* line = p;
                while (*p && *p != '\n') p++;
                if (*p) *p++ = 0;
                if (!line[0] || line[0] == '#') continue;
                char nm[128]; int n = 0;
                while (line[n] && line[n] != ' ' && line[n] != '\t' && n < 127) { nm[n] = line[n]; n++; }
                nm[n] = 0;
                bool ours = false;
                for (int k = 0; k < g_fw_n; k++) if (seq(g_fw[k].family, fam) && g_fw[k].ok && seq(lg_fw_blobs[g_fw[k].blob].name, nm)) ours = true;
                if (ours) continue;
                scat(m, line, MCAP); scat(m, "\n", MCAP);
            }
        }
        int wr = DiskLog::WritePathFile(mpath, m, (uint32_t)sl(m));
        if (wr != 0) { log("firmware: manifest ", mpath, " failed"); all = false; }
        KernelHeap::Free(m);
        KernelHeap::Free(old);
    }
    KldFw::StoreChanged();
    return all && !cancelled();
}
#endif

// the guest
const char* distro_id(int d) { return d == VMHost::DISTRO_DEBIAN ? "debian" : "alpine"; }
const char* distro_nice(int d) { return d == VMHost::DISTRO_DEBIAN ? "Debian" : "Alpine"; }

bool vfs_put_static(const char* name, const void* data, uint64_t len) {
    char p[96]; tmp_path(p, sizeof(p), name);
    KVFS::Unlink(p);
    return len <= 0xFFFFFFFFull && KVFS::WriteFileStatic(p, data, (uint32_t)len) == KVFS_OK;
}

// read plan.txt: "name version size Q1..." per package
bool read_plan(char* why, int wcap) {
    char p[96]; tmp_path(p, sizeof(p), "plan.txt");
    char buf[1024];
    int n = KVFS::ReadFile(p, buf, sizeof(buf) - 1);
    if (n <= 0) { scpy(why, "kapk wrote no package plan", wcap); return false; }
    buf[n] = 0;
    int found = 0;
    for (char* s = buf; *s; ) {
        char* line = s;
        while (*s && *s != '\n') s++;
        if (*s) *s++ = 0;
        char f[4][64]; int nf = 0;
        for (char* q = line; *q && nf < 4; ) {
            while (*q == ' ') q++;
            int k = 0;
            while (*q && *q != ' ' && k < 63) f[nf][k++] = *q++;
            f[nf][k] = 0;
            while (*q && *q != ' ') q++;
            if (k) nf++;
        }
        if (nf != 4) continue;
        for (int i = 0; i < 3; i++) {
            if (!seq(f[0], g_pkgs[i].name)) continue;
            uint64_t sz = parse_u(f[2]);
            // a new version (the index moved on) drops what was fetched of the old
            if (!seq(g_pkgs[i].ver, f[1]) || !seq(g_pkgs[i].q1, f[3]) || g_pkgs[i].size != sz) {
                pkg_free(g_pkgs[i]);
                scpy(g_pkgs[i].ver, f[1], sizeof(g_pkgs[i].ver));
                scpy(g_pkgs[i].q1, f[3], sizeof(g_pkgs[i].q1));
                g_pkgs[i].size = sz;
            }
            found++;
        }
    }
    if (found != 3) { scpy(why, "the alpine index lacks a needed package", wcap); return false; }
    for (int i = 0; i < 3; i++)
        if (!g_pkgs[i].size || g_pkgs[i].size > (160ull << 20)) { scpy(why, "a package size in the index is out of range", wcap); return false; }
    return true;
}

// the builder's KB: lines
struct Watch {
    bool ok, failed;
    char fail[160];
    int step, steps;
    char line[200]; int ll;
};
void kb_line(Watch* w, const char* l) {
    if (!starts(l, "KB: ")) {
        // the last plain line is the detail the settings page can show
        if (l[0]) set_detail(l);
        return;
    }
    const char* a = l + 4;
    SerialLogger::Log("[linuxget] builder: ");
    SerialLogger::Log(a);
    SerialLogger::Log("\r\n");
    if (starts(a, "step ")) {
        const char* e;
        int i = (int)parse_u(a + 5, &e);
        if (*e == ' ') e++;
        int n = (int)parse_u(e, &e);
        if (*e == ' ') e++;
        if (n > 0 && n < 100 && i > 0 && i <= n) { w->step = i; w->steps = n; }
        // "Installing Debian (4 of 8)"; the builder's own step name goes to the detail line
        char lab[72]; scpy(lab, "Installing ", sizeof(lab)); scat(lab, distro_nice(g_req_distro), sizeof(lab));
        scat(lab, " (", sizeof(lab)); scatu(lab, (uint64_t)w->step, sizeof(lab)); scat(lab, " of ", sizeof(lab));
        scatu(lab, (uint64_t)w->steps, sizeof(lab)); scat(lab, ")", sizeof(lab));
        set_label(lab);
        set_detail(e);
        SpinLockGuard g(g_lock);
        g_st.step = w->step; g_st.steps = w->steps;
        g_build_need = 0;
    } else if (starts(a, "need ")) {
        g_build_need = parse_u(a + 5);
        g_build_need_rx = VNet::RxBytes();
    } else if (starts(a, "info ")) {
        set_detail(a + 5);
    } else if (seq(a, "ok")) {
        w->ok = true;
    } else if (starts(a, "fail")) {
        w->failed = true;
        scpy(w->fail, a[4] == ' ' ? a + 5 : "the builder failed", sizeof(w->fail));
    }
}

// the builder's hand back: vmshare/.kb-NAME files, checked against
// .kb-MANIFEST.TXT (its own sha256 and size: the transfer, not the source,
// which the guest already checked)
// a home on the data volume has no ram node: the file is read into a block of its
// own, once per name, and stays until clear_share
struct ShareCopy { char name[24]; uint8_t* data; uint32_t len; };
ShareCopy g_share[5];
uint8_t* share_file(const char* name, uint32_t* len) {
    char p[96]; scpy(p, SHARE, sizeof(p)); scat(p, "/.kb-", sizeof(p)); scat(p, name, sizeof(p));
    if (VfsWalk::OnMount(SHARE)) {
        ShareCopy* s = nullptr;
        for (ShareCopy& c : g_share) {
            if (c.data && seq(c.name, name)) { *len = c.len; return c.data; }
            if (!c.data && !s) s = &c;
        }
        KVFSStatInfo si;
        if (!s || KVFS::StatInfo(p, &si, false) != KVFS_OK || si.type != KVFS_FILE || !si.size || si.size > (1ull << 30)) return nullptr;
        uint8_t* d = (uint8_t*)PMM::AllocBytes((size_t)si.size);
        if (!d) { log("no memory to read back ", name); return nullptr; }
        if (KVFS::ReadFile(p, d, (uint32_t)si.size) != (int)si.size) {
            log("could not read back ", name);
            PMM::FreeBytes(d, (size_t)si.size);
            return nullptr;
        }
        scpy(s->name, name, sizeof(s->name));
        s->data = d; s->len = (uint32_t)si.size;
        *len = s->len;
        return d;
    }
    KVFSNode* n = KVFS::Resolve(p);
    if (!n || !n->is_file() || !n->size) return nullptr;
    uint8_t* d = KVFS::Materialize(n);
    if (!d) d = n->content;
    *len = n->size;
    return d;
}
bool manifest_has(const char* man, const char* name, uint32_t size, const char* hex) {
    for (const char* p = man; *p; ) {
        const char* line = p;
        while (*p && *p != '\n') p++;
        int ll = (int)(p - line);
        if (*p) p++;
        if (ll < 70 || line[64] != ' ') continue;
        bool h = true;
        for (int k = 0; k < 64; k++) if (line[k] != hex[k]) { h = false; break; }
        if (!h) continue;
        const char* e;
        uint64_t sz = parse_u(line + 65, &e);
        if (sz != size || *e != ' ') continue;
        e++;
        int nl = sl(name);
        if ((int)(line + ll - e) == nl) {
            bool m = true;
            for (int k = 0; k < nl; k++) if (e[k] != name[k]) { m = false; break; }
            if (m) return true;
        }
    }
    return false;
}
void clear_share() {
    static const char* names[] = { "done", "MANIFEST.TXT", "ALPINIT.BIN", "DEBKERN.BIN", "DEBINIT.BIN" };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char p[96]; scpy(p, SHARE, sizeof(p)); scat(p, "/.kb-", sizeof(p)); scat(p, names[i], sizeof(p));
        KVFS::Unlink(p);
    }
    for (ShareCopy& c : g_share) if (c.data) { PMM::FreeBytes(c.data, c.len); c.data = nullptr; }
}
void name83(const char* n, char out[12]) {
    for (int k = 0; k < 11; k++) out[k] = ' ';
    out[11] = 0;
    int i = 0, k = 0;
    while (n[i] && n[i] != '.' && k < 8) out[k++] = n[i++];
    while (n[i] && n[i] != '.') i++;
    if (n[i] == '.') i++;
    k = 8;
    while (n[i] && k < 11) out[k++] = n[i++];
}
// the boot files of one guest go in as a set: every new file under a side name
// first (ALPINIT.~NW); only when all are on disk do the old ones go and the side
// names become the real ones. a full partition or an io error leaves the old
// set untouched.
struct OutFile { const char* name; const uint8_t* data; uint32_t len; };
void side83(const char* name, char out[12]) { name83(name, out); out[8] = '~'; out[9] = 'N'; out[10] = 'W'; }
void old83(const char* name, char out[12]) { name83(name, out); out[8] = '~'; out[9] = 'O'; out[10] = 'L'; }
bool put_set(const OutFile* f, int n, char* why, int wcap) {
    for (int i = 0; i < n; i++) {
        char s8[12]; side83(f[i].name, s8);
        DiskLog::RemoveRootFile(s8);
        int rc = DiskLog::WriteRootFile(s8, f[i].data, f[i].len);
        if (rc != 0) {
            scpy(why, "could not write ", wcap); scat(why, f[i].name, wcap); scat(why, ": ", wcap); scat(why, DiskLog::RootFileMsg(rc), wcap);
            for (int k = 0; k <= i; k++) { char t8[12]; side83(f[k].name, t8); DiskLog::RemoveRootFile(t8); }
            return false;
        }
    }
    // the old files step aside (NAME.~OL), the new ones take their names, and
    // only then do the old ones go: an error half way puts the old set back
    int moved = 0;
    for (int i = 0; i < n; i++) {
        char n8[12], s8[12], o8[12]; name83(f[i].name, n8); side83(f[i].name, s8); old83(f[i].name, o8);
        DiskLog::RemoveRootFile(o8);
        int rc = DiskLog::RenameRootFile(n8, o8);
        if (rc == 2) rc = 0;                       // there was no old one
        if (rc == 0) rc = DiskLog::RenameRootFile(s8, n8);
        if (rc != 0) {
            scpy(why, "could not put ", wcap); scat(why, f[i].name, wcap); scat(why, " in place: ", wcap); scat(why, DiskLog::RootFileMsg(rc), wcap);
            for (int k = i; k >= 0; k--) {
                char a8[12], b8[12], c8[12]; name83(f[k].name, a8); side83(f[k].name, b8); old83(f[k].name, c8);
                if (k < i || moved > i) { DiskLog::RemoveRootFile(b8); DiskLog::RenameRootFile(a8, b8); }
                DiskLog::RenameRootFile(c8, a8);
                KAsset::Forget(a8);
            }
            return false;
        }
        moved = i + 1;
    }
    for (int i = 0; i < n; i++) {
        char n8[12], o8[12]; name83(f[i].name, n8); old83(f[i].name, o8);
        DiskLog::RemoveRootFile(o8);
        KAsset::Forget(n8);
        log("wrote ", f[i].name);
    }
    return true;
}

int g_rec_before_d = -1, g_rec_before_st = -1;   // LXSETUP.CFG as the job found it
int  g_made_d = -1;                                // the distro whose image this boot's own unfinished job formatted
bool g_image_touched = false;                      // the job made or formatted the image
// an image that already holds a file system is formatted only by an explicit
// rebuild, and that rebuild asks first. a record that says "pending" is no proof
// that nothing is on the image: a finished debian install can have one. an image
// this job formatted a moment ago, before it was cut short, may be used again.
bool image_taken(int d, char* why, int wcap) {
    const VMHost::DistroDesc* dd = VMHost::GetDistro(d);
    if ((g_req_flags & LinuxGet::F_REBUILD) || g_made_d == d) return false;
    if (DiskLog::GuestImage(dd->image83, nullptr, nullptr) != 0 || !LinuxGet::ImageHoldsFs(dd->image83)) return false;
    scpy(why, dd->image_name, wcap);
    scat(why, " already holds a file system, nothing was changed. Settings > Linux > Rebuild erases it", wcap);
    log(why);
    return true;
}

bool do_guest(int d, char* why, int wcap) {
    if (!_binary_guestkit_tar_start || !_binary_guestkit_tar_end || +_binary_guestkit_tar_end <= +_binary_guestkit_tar_start) {
        scpy(why, "this kernel carries no guest builder kit (guestkit.tar)", wcap);
        return false;
    }
    if (!KVFS::Exists("/usr/bin/kapk")) { scpy(why, "this kernel has no kapk helper", wcap); return false; }
    KVFS::Mkdirs(TMP);
    const VMHost::DistroDesc* dd = VMHost::GetDistro(d);

    // asked before anything is downloaded, and again right before the disk is used
    DiskLog::RescanGuestImages();
    if (image_taken(d, why, wcap)) return false;
    // alpine's signed index. check room for the 3 gb disk first, before downloading
    // packages; kurono.lg.spacecheck=0 skips the early check.
    if (!ls_boot_flag("kurono.lg.spacecheck=0")) {
        const char* who = DiskLog::GuestPartition(nullptr, 0, nullptr);
        DiskLog::RescanGuestImages();
        if (!(who && seq(who, distro_id(d))) && DiskLog::GuestImage(dd->image83, nullptr, nullptr) == 1) {
            uint64_t fr = 0, run = 0;
            if (DiskLog::RootSpace(&fr, &run) && run < ((uint64_t)IMG_MB << 20)) {
                scpy(why, "Not enough free space for the 3 GB Linux disk (", wcap);
                scatu(why, run >> 20, wcap);
                scat(why, " MB free in one piece). Free some space on the KURONO partition and try again", wcap);
                log(why);
                return false;
            }
        }
    }
    set_phase(LinuxGet::PH_INDEX, "Checking the package index");
    char url[256];
    scpy(url, g_alp_mirror, sizeof(url)); scat(url, "/", sizeof(url)); scat(url, g_alp_branch, sizeof(url));
    scat(url, "/main/x86_64/APKINDEX.tar.gz", sizeof(url));
    const uint64_t ICAP = 16ull << 20;
    uint8_t* ibuf = (uint8_t*)PMM::AllocBytes((size_t)ICAP);
    if (!ibuf) { scpy(why, "out of memory for the package index", wcap); return false; }
    uint64_t ilen = 0;
    int rc = fetch(url, ibuf, 0, ICAP, &ilen, why, wcap);
    if (rc == 0) {
        vfs_put_static("APKINDEX.tar.gz", ibuf, ilen);
        char ip[96], pp[96];
        tmp_path(ip, sizeof(ip), "APKINDEX.tar.gz");
        tmp_path(pp, sizeof(pp), "plan.txt");
        KVFS::Unlink(pp);
        const char* av[] = { "kapk", "index", ip, pp, "linux-virt", "busybox-static", "apk-tools-static", nullptr };
        char out[200];
        rc = run_prog("/usr/bin/kapk", av, out, sizeof(out), 120000);
        if (rc != 0) {
            scpy(why, "alpine's package index failed its signature check: ", wcap); scat(why, out, wcap);
            log(why);
        }
        KVFS::Unlink(ip);
    }
    PMM::FreeBytes(ibuf, (size_t)ICAP);
    if (rc != 0) return false;
    if (!read_plan(why, wcap)) return false;
    set_pct(d == VMHost::DISTRO_DEBIAN ? 4 : 8);
    if (cancelled()) return false;

    // check room for the disk first, before anything is downloaded.
    DiskLog::RescanGuestImages();
    if (DiskLog::GuestImage(dd->image83, nullptr, nullptr) == 1) {
        const char* who = DiskLog::GuestPartition(nullptr, 0, nullptr);
        uint64_t freeb = 0, run = 0;
        if (!(who && seq(who, distro_id(d))) && DiskLog::RootSpace(&freeb, &run) && run < ((uint64_t)IMG_MB << 20)) {
            scpy(why, "Not enough free space for the 3 GB Linux disk", wcap);
            return false;
        }
    }

    // 2. the three packages, resumable
    set_phase(LinuxGet::PH_PACKAGES, d == VMHost::DISTRO_DEBIAN ? "Downloading Debian" : "Downloading Alpine");
    uint64_t tot = 0, have = 0;
    for (int i = 0; i < 3; i++) { tot += g_pkgs[i].size; have += g_pkgs[i].have; }
    g_phase_total = tot;
    g_phase_base = have;
    for (int i = 0; i < 3; i++) {
        Pkg& p = g_pkgs[i];
        if (!p.buf) {
            p.alloc = (p.size + 4095) & ~4095ull;
            p.buf = (uint8_t*)PMM::AllocBytes((size_t)p.alloc);
            if (!p.buf) { p.alloc = 0; scpy(why, "out of memory for the packages", wcap); return false; }
            p.have = 0;
        }
        if (p.have >= p.size) continue;
        scpy(url, g_alp_mirror, sizeof(url)); scat(url, "/", sizeof(url)); scat(url, g_alp_branch, sizeof(url));
        scat(url, "/main/x86_64/", sizeof(url)); scat(url, p.name, sizeof(url)); scat(url, "-", sizeof(url));
        scat(url, p.ver, sizeof(url)); scat(url, ".apk", sizeof(url));
        uint64_t base_before = g_phase_base;
        rc = fetch(url, p.buf, p.size, 0, &p.have, why, wcap);
        (void)base_before;
        if (rc != 0) return false;
    }
    set_pct(d == VMHost::DISTRO_DEBIAN ? 8 : 25);

    // 3. kapk checks them again and lays out the builder initramfs
    set_phase(LinuxGet::PH_VERIFY, "Verifying packages");
    for (int i = 0; i < 3; i++) {
        char nm[40]; scpy(nm, g_pkgs[i].name, sizeof(nm)); scat(nm, ".apk", sizeof(nm));
        vfs_put_static(nm, g_pkgs[i].buf, g_pkgs[i].size);
    }
    vfs_put_static("kit.tar", _binary_guestkit_tar_start, (uint64_t)(_binary_guestkit_tar_end - _binary_guestkit_tar_start));
    char kv[48]; kv_from_ver(g_pkgs[0].ver, kv, sizeof(kv));
    {
        char jc[1024]; jc[0] = 0;
        scat(jc, "distro=", sizeof(jc)); scat(jc, distro_id(d), sizeof(jc));
        scat(jc, "\nalpine_mirror=", sizeof(jc)); scat(jc, g_alp_mirror, sizeof(jc));
        scat(jc, "\nalpine_branch=", sizeof(jc)); scat(jc, g_alp_branch, sizeof(jc));
        scat(jc, "\nkv=", sizeof(jc)); scat(jc, kv, sizeof(jc));
        scat(jc, "\ndebian_mirror=", sizeof(jc)); scat(jc, g_deb_mirror, sizeof(jc));
        scat(jc, "\ndebian_release=", sizeof(jc)); scat(jc, g_deb_release, sizeof(jc));
        scat(jc, "\ndebian_security=", sizeof(jc)); scat(jc, g_deb_security, sizeof(jc));
        scat(jc, "\nout=kxfer\n", sizeof(jc));
        char p[96]; tmp_path(p, sizeof(p), "job.conf");
        KVFS::WriteFile(p, jc, (uint32_t)sl(jc));
    }
    char wd[96], kt[96], jp[96], cp[96], vp[96];
    scpy(wd, TMP, sizeof(wd));
    tmp_path(kt, sizeof(kt), "kit.tar");
    tmp_path(jp, sizeof(jp), "job.conf");
    tmp_path(cp, sizeof(cp), "builder.cpio");
    tmp_path(vp, sizeof(vp), "vmlinuz");
    KVFS::Unlink(cp); KVFS::Unlink(vp);
    {
        const char* av[] = { "kapk", "builder", wd, kt, jp, cp, vp, nullptr };
        char out[200];
        rc = run_prog("/usr/bin/kapk", av, out, sizeof(out), 600000);
        if (rc != 0) {
            scpy(why, "the alpine packages failed their check: ", wcap); scat(why, out, wcap);
            log(why);
            // a package that fails is fetched again next time, not kept
            for (int i = 0; i < 3; i++) pkg_free(g_pkgs[i]);
            return false;
        }
        log("kapk: ", out);
    }
    KVFSNode* cn = KVFS::Resolve(cp);
    KVFSNode* vn = KVFS::Resolve(vp);
    const uint8_t* cpio = cn ? KVFS::Materialize(cn) : nullptr;
    const uint8_t* vml = vn ? KVFS::Materialize(vn) : nullptr;
    if (cn && !cpio) cpio = cn->content;
    if (vn && !vml) vml = vn->content;
    if (!cpio || !vml || !cn->size || !vn->size) { scpy(why, "kapk left no builder initramfs", wcap); return false; }
    set_pct(d == VMHost::DISTRO_DEBIAN ? 9 : 28);
    if (cancelled()) return false;

    // 4. the guest image: the setup made it; else one zero filled contiguous file
    set_phase(LinuxGet::PH_IMAGE, "Preparing the Linux disk");
    DiskLog::RescanGuestImages();
    int why_img = DiskLog::GuestImage(dd->image83, nullptr, nullptr);
    // the setup gave this distro its own partition: that partition, or nothing (no
    // 3 GB file in its place)
    bool on_part = false;
    if (!DiskLog::GuestPartitionKnown()) {
        scpy(why, "Could not read the Linux disk record (LXSETUP.CFG) or the partition table. Try again", wcap);
        return false;
    }
    {
        const char* pwhy = nullptr;
        const char* who = DiskLog::GuestPartition(nullptr, 0, &pwhy);
        on_part = who && seq(who, distro_id(d));
        if (on_part && why_img != 0) {
            scpy(why, "The Linux partition (KURONO-LINUX) is not usable: ", wcap);
            scat(why, pwhy ? pwhy : "not found", wcap);
            return false;
        }
        if (on_part) {
            uint64_t pb = 0;
            DiskLog::GuestImage(dd->image83, nullptr, &pb);
            logu("the linux disk is its own partition, MB ", pb >> 20);
        }
    }
    if (why_img == 1) {
        set_label("Creating the Linux disk (3 GB)");
        uint32_t cl = DiskLog::ClusterBytes();
        uint32_t bytes = IMG_MB << 20;
        if (cl) bytes = bytes / cl * cl;
        uint64_t lba = 0;
        g_image_touched = true;
        g_made_d = d;
        int cr = DiskLog::CreateGuestChunk(dd->image83, bytes, &lba);
        if (cr != 0) {
            scpy(why, cr == 6 ? "Not enough free space for the 3 GB Linux disk"
                              : DiskLog::RootFileMsg(cr), wcap);
            return false;
        }
        DiskLog::RescanGuestImages();
        why_img = DiskLog::GuestImage(dd->image83, nullptr, nullptr);
    }
    if (why_img != 0) {
        scpy(why, dd->image_name, wcap);
        scat(why, why_img == 2 ? " is fragmented on the KURONO partition" : " could not be found after making it", wcap);
        return false;
    }
    // an image that already holds a filesystem is someone's linux: the builder
    // formats it, so only an explicit rebuild may go on
    {
        if (image_taken(d, why, wcap)) return false;
        if (LinuxGet::ImageHoldsFs(dd->image83)) log("rebuild: the existing filesystem on ", dd->image_name, " is replaced");
        // the old guest's chunk files (its disk grown past the image) go with it,
        // whatever the image holds now (an earlier try may have half formatted
        // it): the new filesystem starts at the image size, and they hold space
        {
            char pre[9]; for (int k = 0; k < 8; k++) pre[k] = dd->image83[k];
            pre[8] = 0;
            static uint64_t lbas[1000];
            int nch = DiskLog::GuestChunkScan(pre, 64u << 20, lbas, 1000);
            int gone = 0;
            for (int c = 0; nch > 0 && c < 1000; c++) {
                if (!lbas[c]) continue;
                char n8[12]; for (int k = 0; k < 8; k++) n8[k] = pre[k];
                n8[8] = (char)('0' + c / 100); n8[9] = (char)('0' + (c / 10) % 10); n8[10] = (char)('0' + c % 10); n8[11] = 0;
                if (DiskLog::RemoveRootFile(n8) == 0) gone++;
            }
            if (gone) logu("rebuild: old disk chunk files removed: ", (uint64_t)gone);
        }
    }
    VMHost::ForgetInstalled();
    set_pct(d == VMHost::DISTRO_DEBIAN ? 10 : 32);

    // 5. the builder vm
    set_phase(LinuxGet::PH_BUILD, d == VMHost::DISTRO_DEBIAN ? "Installing Debian" : "Installing Alpine");
    VMHost::State vs = VMHost::GetState();
    if (vs != VMHost::VMH_OFF && vs != VMHost::VMH_FAILED) {
        log("a linux guest is up: stopping it for the builder");
        VMHost::Stop();
        for (int i = 0; i < 400 && !cancelled(); i++) {
            vs = VMHost::GetState();
            if (vs == VMHost::VMH_OFF || vs == VMHost::VMH_FAILED) break;
            Scheduler::SleepMs(100);
        }
        if (vs != VMHost::VMH_OFF && vs != VMHost::VMH_FAILED) { scpy(why, "the running linux guest did not stop", wcap); return false; }
    }
    KVFS::Mkdirs(SHARE);
    clear_share();
    uint64_t cur = VMHost::ConsoleHead();
    VMHost::BuilderSpec bs = {};
    bs.kernel = vml; bs.kernel_size = vn->size;
    bs.initrd = cpio; bs.initrd_size = cn->size;
    bs.image83 = dd->image83;
    bs.cmdline = "rdinit=/init";
    bs.ram_mb = g_ram_mb ? g_ram_mb : (d == VMHost::DISTRO_DEBIAN ? 2048u : 1536u);
    g_image_touched = true;
    g_made_d = d;                                  // its file system is ours to make again until it is finished
    if (!VMHost::StartBuilder(bs)) {
        g_made_d = -1;
        scpy(why, "the builder vm did not start: ", wcap); scat(why, VMHost::LastError(), wcap);
        return false;
    }
    Watch w = {};
    uint64_t t0 = Timer::GetRealMs64(), last_act = t0;
    uint64_t rx_last = 0;
    bool seen_run = false;
    const uint64_t STALL_MS = 20ull * 60 * 1000;
    const uint64_t MAX_MS = (d == VMHost::DISTRO_DEBIAN ? 300ull : 90ull) * 60 * 1000;
    bool cut = false;
    for (;;) {
        Scheduler::SleepMs(150);
        uint64_t now = Timer::GetRealMs64();
        vs = VMHost::GetState();
        if (vs == VMHost::VMH_RUNNING && !seen_run) {
            seen_run = true;
            g_vm_rx0 = VNet::RxBytes();
            g_vm_on = true;
            cur = VMHost::ConsoleHead() < cur ? VMHost::ConsoleHead() : cur;
        }
        char b[512];
        int n;
        while ((n = VMHost::ConsoleRead(&cur, b, sizeof(b))) > 0) {
            last_act = now;
            for (int i = 0; i < n; i++) {
                char c = b[i];
                if (c == '\r') continue;
                if (c == '\n' || w.ll >= (int)sizeof(w.line) - 1) {
                    w.line[w.ll] = 0;
                    kb_line(&w, w.line);
                    w.ll = 0;
                    if (c == '\n') continue;
                }
                if ((unsigned char)c >= 32 || c == '\t') w.line[w.ll++] = c;
            }
        }
        if (g_vm_on) {
            uint64_t rx = VNet::RxBytes();
            if (rx != rx_last) { rx_last = rx; last_act = now; }
        }
        // the bar inside the build: the step, plus the fetched share of its need
        if (w.steps) {
            int lo = d == VMHost::DISTRO_DEBIAN ? 10 : 32, hi = 96;
            float f = (float)(w.step - 1) / (float)w.steps;
            if (g_build_need) {
                uint64_t got = VNet::RxBytes() - g_build_need_rx;
                float in = (float)got / (float)g_build_need;
                if (in > 0.95f) in = 0.95f;
                f += in / (float)w.steps;
            }
            set_pct(lo + (int)(f * (float)(hi - lo)));
        }
        if (vs == VMHost::VMH_OFF || vs == VMHost::VMH_FAILED) {
            if (seen_run || now - t0 > 2000) break;
        }
        if (cancelled()) { log("cancel: stopping the builder"); VMHost::Kill(); cut = true; }
        else if (now - last_act > STALL_MS) {
            log("the builder made no progress for 20 minutes: stopping it");
            VMHost::Kill(); cut = true;
            scpy(why, "the builder stopped making progress (no output, no network for 20 minutes)", wcap);
        } else if (now - t0 > MAX_MS) {
            VMHost::Kill(); cut = true;
            scpy(why, "the builder ran past its time limit", wcap);
        }
        if (cut) {
            for (int i = 0; i < 600; i++) {
                vs = VMHost::GetState();
                if (vs == VMHost::VMH_OFF || vs == VMHost::VMH_FAILED) break;
                Scheduler::SleepMs(100);
            }
            break;
        }
    }
    if (g_vm_on) __atomic_add_fetch(&g_kbytes, VNet::RxBytes() - g_vm_rx0, __ATOMIC_RELAXED);
    g_vm_on = false;
    logu("builder ran s=", (Timer::GetRealMs64() - t0) / 1000);
    if (cut) return false;
    if (w.failed || !w.ok) {
        if (w.failed) { scpy(why, "the builder failed: ", wcap); scat(why, w.fail, wcap); }
        else { scpy(why, "the builder stopped without finishing: ", wcap); scat(why, VMHost::LastError(), wcap); }
        return false;
    }

    // 6. its hand back
    set_phase(LinuxGet::PH_INSTALL, "Finishing");
    uint32_t dl = 0, ml = 0;
    uint8_t* done = share_file("done", &dl);
    uint8_t* man = share_file("MANIFEST.TXT", &ml);
    if (!done || dl < 2 || done[0] != 'o' || done[1] != 'k' || !man || ml > 8192) {
        scpy(why, "the builder said ok but handed nothing back through vmshare", wcap);
        return false;
    }
    static char mtxt[8193];   // one job at a time; off the kernel stack
    for (uint32_t i = 0; i < ml; i++) mtxt[i] = (char)man[i];
    mtxt[ml] = 0;
    const char* outs_a[] = { "ALPINIT.BIN", nullptr };
    const char* outs_d[] = { "DEBKERN.BIN", "DEBINIT.BIN", nullptr };
    const char** outs = d == VMHost::DISTRO_DEBIAN ? outs_d : outs_a;
    for (int i = 0; outs[i]; i++) {
        uint32_t len = 0;
        uint8_t* data = share_file(outs[i], &len);
        char hex[65];
        if (!data || !len) { scpy(why, "the builder did not hand back ", wcap); scat(why, outs[i], wcap); return false; }
        sha256_hex(data, len, hex);
        if (!manifest_has(mtxt, outs[i], len, hex)) {
            scpy(why, outs[i], wcap); scat(why, " arrived damaged (sha256 / size differ from the builder's manifest)", wcap);
            return false;
        }
    }
    // the kernel of an alpine guest is the checked vmlinuz-virt itself
    OutFile set[3]; int ns = 0;
    if (d == VMHost::DISTRO_ALPINE) set[ns++] = { "ALPKERN.BIN", vml, vn->size };
    for (int i = 0; outs[i] && ns < 3; i++) {
        uint32_t len = 0;
        uint8_t* data = share_file(outs[i], &len);
        set[ns++] = { outs[i], data, len };
    }
    if (!put_set(set, ns, why, wcap)) return false;
    clear_share();
    KVFS::Unlink(cp); KVFS::Unlink(vp);
    VMHost::ForgetInstalled();
    DiskLog::RescanGuestImages();
    return true;
}

void cleanup_tmp(bool keep_pkgs) {
    static const char* f[] = { "linux-virt.apk", "busybox-static.apk", "apk-tools-static.apk", "kit.tar", "job.conf",
                               "plan.txt", "builder.cpio", "vmlinuz", "APKINDEX.tar.gz" };
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) { char p[96]; tmp_path(p, sizeof(p), f[i]); KVFS::Unlink(p); }
    if (!keep_pkgs) for (int i = 0; i < 3; i++) pkg_free(g_pkgs[i]);
}

[[noreturn]] void worker_entry() {
    for (;;) {
        if (!__atomic_exchange_n(&g_req, 0, __ATOMIC_ACQ_REL)) { Scheduler::SleepMs(200); continue; }
        int d; uint32_t fl;
        { SpinLockGuard g(g_lock); d = g_req_distro; fl = g_req_flags; }
        g_t0 = Timer::GetRealMs64();
        char why[160]; why[0] = 0;
        bool ok = true, fw_ok = true, guest_ok = false;
        log("job: ", (fl & LinuxGet::F_GUEST) ? distro_id(d) : "no guest", (fl & LinuxGet::F_FIRMWARE) ? " + firmware" : "");
        set_phase(LinuxGet::PH_NET, "Checking the network");
        char nl[96];
        if (!LinuxGet::Online(nl, sizeof(nl))) { ok = false; scpy(why, "No network connection", sizeof(why)); }
        if (ok && (fl & LinuxGet::F_FIRMWARE)) {
#if LG_HAVE_FW
            char fwhy[160]; fwhy[0] = 0;
            fw_ok = do_firmware(fwhy, sizeof(fwhy));
            if (fw_ok && g_fw_n > 0) WiFi::NoteFirmwareFetched();
            if (!fw_ok) log("firmware incomplete: ", fwhy);
            if (!fw_ok && !(fl & LinuxGet::F_GUEST)) { ok = false; scpy(why, fwhy[0] ? fwhy : "the drivers did not all download", sizeof(why)); }
#else
            log("firmware: this build has no pinned firmware table");
#endif
            set_pct((fl & LinuxGet::F_GUEST) ? 3 : 100);
        }
        if (ok && !cancelled() && (fl & LinuxGet::F_GUEST)) {
            // what the record said before this job marks it pending: the image
            // safety check in do_guest needs that, not its own mark
            g_rec_before_d = LinuxGet::ReadRecord(&g_rec_before_st);
            g_image_touched = false;
            LinuxGet::Record(d, 0);
            guest_ok = do_guest(d, why, sizeof(why));
            // nothing on disk changed (refused, offline, cancelled early): the
            // record goes back to what it said, a working guest stays "ready"
            if (!guest_ok && !g_image_touched && g_rec_before_d >= 0) LinuxGet::Record(g_rec_before_d, g_rec_before_st);
            if (guest_ok) {
                g_made_d = -1;
                LinuxGet::Record(d, 1);
                VMHost::SelectDistro(distro_id(d));
            }
            ok = guest_ok;
        }
        bool was_cut = cancelled();
        cleanup_tmp(!ok);   // a failed job keeps its packages for the retry
        {
            SpinLockGuard g(g_lock);
            g_st.running = false;
            g_st.guest_ok = guest_ok;
            g_st.fw_ok = fw_ok;
            g_st.phase = was_cut ? LinuxGet::PH_CANCELLED : (ok ? LinuxGet::PH_DONE : LinuxGet::PH_FAILED);
            if (ok) { g_st.pct = 100; scpy(g_st.label, (fl & LinuxGet::F_GUEST) ? "Linux is installed" : "Drivers are installed", sizeof(g_st.label)); }
            else if (was_cut) scpy(g_st.label, "Stopped", sizeof(g_st.label));
            else scpy(g_st.label, "Not finished", sizeof(g_st.label));
            if (!ok) scpy(g_st.detail, was_cut ? "Stopped. Download picks up where it stopped." : why, sizeof(g_st.detail));
            if (g_st.detail[0] >= 'a' && g_st.detail[0] <= 'z') g_st.detail[0] = (char)(g_st.detail[0] - 32);   // settings shows it as is
            g_st.elapsed_ms = (uint32_t)(Timer::GetRealMs64() - g_t0);
        }
        log(ok ? "job done" : (was_cut ? "job cancelled" : "job failed: "), ok || was_cut ? "" : why);
        logu("job downloaded kb=", __atomic_load_n(&g_kbytes, __ATOMIC_RELAXED) >> 10);
        __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE);
    }
}

}  // namespace

namespace LinuxGet {

void SetEnabled(bool on) { g_enabled = on; }
bool Enabled() { return g_enabled; }

void SetOption(const char* key, const char* value) {
    if (!key || !value) return;
    if (seq(key, "mirror")) scpy(g_alp_mirror, value, sizeof(g_alp_mirror));
    else if (seq(key, "debmirror")) scpy(g_deb_mirror, value, sizeof(g_deb_mirror));
    else if (seq(key, "fwbase")) scpy(g_fw_base, value, sizeof(g_fw_base));
    else if (seq(key, "ram")) g_ram_mb = (uint32_t)parse_u(value);
    else if (seq(key, "fwtest")) {
        auto hx = [](const char* p, const char** e) { uint32_t v = 0; int n = 0;
            for (; n < 4; n++, p++) { char c = *p; int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1; if (d < 0) break; v = v * 16 + (uint32_t)d; }
            *e = p; return n == 4 ? v : 0u; };
        const char* e;
        uint32_t v = hx(value, &e);
        if (v && *e == ':') { uint32_t d = hx(e + 1, &e); if (d) { g_fake_ven = (uint16_t)v; g_fake_dev = (uint16_t)d; } }
    }
}

bool Start(int distro, uint32_t flags, char* why, int cap) {
    if (why && cap) why[0] = 0;
    if (!g_enabled) { if (why) scpy(why, "downloads are off (kurono.setup.download=0)", cap); return false; }
    if (!flags) { if (why) scpy(why, "nothing to do", cap); return false; }
    if ((flags & F_GUEST) && distro != VMHost::DISTRO_ALPINE && distro != VMHost::DISTRO_DEBIAN) {
        if (why) scpy(why, "unknown distribution", cap);
        return false;
    }
    bool exp = false;
    if (!__atomic_compare_exchange_n(&g_busy, &exp, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (why) scpy(why, "a download is already running", cap);
        return false;
    }
    if (!g_worker_up) {
        if (!Scheduler::SpawnKernelProcess("linux-get", worker_entry, PRIO_NORMAL, 64, 512)) {
            __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE);
            if (why) scpy(why, "could not start the download worker", cap);
            return false;
        }
        g_worker_up = true;
    }
    {
        SpinLockGuard g(g_lock);
        for (unsigned i = 0; i < sizeof(g_st); i++) ((uint8_t*)&g_st)[i] = 0;
        g_st.running = true;
        g_st.distro = (flags & F_GUEST) ? distro : -1;
        g_st.flags = flags;
        g_st.phase = PH_NET;
        scpy(g_st.label, "Starting", sizeof(g_st.label));
        g_req_distro = distro;
        g_req_flags = flags;
        g_rs_n = 0; g_rs_at = 0;
    }
    g_kbytes = 0;
    g_vm_on = false;
    g_build_need = 0;
    __atomic_store_n(&g_cancel, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_req, 1, __ATOMIC_RELEASE);
    return true;
}

bool ImageHoldsFs(const char* image83) {
    uint8_t b[4096];
    for (uint64_t o = 0; o < 128 * 1024; o += sizeof(b)) {
        if (DiskLog::GuestDiskRead(image83, o, b, sizeof(b)) != (int64_t)sizeof(b)) return true;
        for (unsigned i = 0; i < sizeof(b); i++) if (b[i]) return true;
    }
    return false;
}

void Cancel() { if (Busy()) __atomic_store_n(&g_cancel, true, __ATOMIC_RELEASE); }
bool Busy() { return __atomic_load_n(&g_busy, __ATOMIC_ACQUIRE); }

void GetStatus(Status* out) {
    uint64_t now = Timer::GetRealMs64();
    SpinLockGuard g(g_lock);
    *out = g_st;
    uint64_t total = __atomic_load_n(&g_kbytes, __ATOMIC_RELAXED);
    if (g_vm_on) total += VNet::RxBytes() - g_vm_rx0;
    out->bytes = total;
    if (out->running) {
        out->elapsed_ms = (uint32_t)(now - g_t0);
        out->phase_total = g_phase_total;
        uint64_t pd = g_phase_base + (g_sink ? (g_sink_hi - g_sink_base) : 0);
        if (out->phase == PH_BUILD) { pd = g_vm_on ? VNet::RxBytes() - g_vm_rx0 : 0; out->phase_total = 0; }
        out->phase_done = pd;
        // a sample at most every 400 ms; the rate is over the last ~3 s
        int last = (g_rs_at + 7) % 8;
        if (!g_rs_n || now - g_rs_t[last] >= 400) {
            g_rs_t[g_rs_at] = now; g_rs_b[g_rs_at] = total;
            g_rs_at = (g_rs_at + 1) % 8;
            if (g_rs_n < 8) g_rs_n++;
        }
        int oldest = g_rs_n < 8 ? 0 : g_rs_at;
        uint64_t dt = now - g_rs_t[oldest];
        out->rate = dt >= 300 ? (uint32_t)((total - g_rs_b[oldest]) * 1000 / dt) : 0;
    } else out->rate = 0;
}

bool Online(char* line, int cap) {
    if (line && cap) line[0] = 0;
    int n = Network::GetInterfaceCount();
    NetworkInterface* ifs = Network::GetInterfaces();
    for (int i = 0; ifs && i < n; i++) {
        NetworkInterface& f = ifs[i];
        if (f.type != NIC_ETHERNET && f.type != NIC_WIFI) continue;
        if (f.state != NIC_UP) continue;
        bool ip = f.ip.bytes[0] || f.ip.bytes[1] || f.ip.bytes[2] || f.ip.bytes[3];
        bool gw = f.gateway.bytes[0] || f.gateway.bytes[1] || f.gateway.bytes[2] || f.gateway.bytes[3];
        if (!ip || !gw) continue;
        if (line) {
            char ips[20];
            Network::IPToString(f.ip, ips, sizeof(ips));
            if (f.type == NIC_WIFI) {
                WiFiNetwork* c = WiFi::GetConnectedNetwork();
                scpy(line, "Wi-Fi", cap);
                if (c && c->ssid[0]) { scat(line, " ", cap); scat(line, c->ssid, cap); }
            } else scpy(line, "Ethernet", cap);
            scat(line, ", ", cap);
            scat(line, ips, cap);
        }
        return true;
    }
    if (line) scpy(line, "Not connected", cap);
    return false;
}

int FirmwarePlan(uint64_t* bytes, char* line, int cap) {
    if (Busy()) { if (bytes) *bytes = 0; if (line) scpy(line, g_fw_line, cap); return g_fw_n; }
    int n = fw_scan(bytes);
    if (line) {
        line[0] = 0;
        if (n) {
            scpy(line, g_fw_line, cap);
            scat(line, ": ", cap);
            scatu(line, (uint64_t)n, cap);
            scat(line, n == 1 ? " file, " : " files, ", cap);
            char mb[24]; fmt_mb(bytes ? *bytes : 0, mb, sizeof(mb));
            scat(line, mb, cap);
        }
    }
    return n;
}

// the machine's needed firmware that this build carries: the
// same fw_scan, filtered to names WiFiFw::Read serves. the installer copies
// these onto the new partition so the installed system's KldFw finds them
// without a download. the strings point into the pinned table (static).
int CarriedPlan(const char** name, const char** family, uint32_t* size,
                const char** sha, int* blob, int max) {
    if (Busy() || !name || !family || !size || !sha || !blob || max <= 0) return 0;
    fw_scan(nullptr);
    int n = 0;
    for (int i = 0; i < g_fw_n && n < max; i++) {
        const LgFwBlob& b = lg_fw_blobs[g_fw[i].blob];
        uint32_t got = 0;
        uint8_t* d = WiFiFw::Read(b.name, &got);   // carried? (a free peek is enough)
        if (!d) continue;
        KernelHeap::Free(d);
        name[n] = b.name;
        family[n] = g_fw[i].family;
        size[n] = b.size;
        sha[n] = b.sha256;
        blob[n] = g_fw[i].blob;
        n++;
    }
    return n;
}

uint64_t EstimateBytes(int distro) {
    // the kernel side is about 45 MB (linux-virt, busybox-static, apk-tools-static).
    // the builder's own downloads take the rest, on the plain qemu rig.
    return distro == VMHost::DISTRO_DEBIAN ? (560ull << 20) : (170ull << 20);
}
uint32_t ImageMb(int) { return IMG_MB; }

// read once per boot and kept up to date by Record; "none" is asked again at most
// every 30 s, since the settings page and dock call this every frame.
int g_rec_d = -2, g_rec_st = -1;
uint64_t g_rec_miss_t = 0;
int RecordedDistro(int* state) {
    if (g_rec_d != -2) { if (state) *state = g_rec_st; return g_rec_d; }
    uint64_t now = Timer::GetRealMs64();
    if (g_rec_miss_t && now - g_rec_miss_t < 30000) { if (state) *state = -1; return -1; }
    int st = -1;
    int d = ReadRecord(&st);
    if (d >= 0) { g_rec_d = d; g_rec_st = st; g_rec_miss_t = 0; }
    else g_rec_miss_t = now ? now : 1;
    if (state) *state = st;
    return d;
}

int ReadRecord(int* state) {
    if (state) *state = -1;
    static const char n83[12] = "LXSETUP CFG";
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(n83, &sz) != 0 || sz == 0 || sz > 512) return -1;
    char b[513];
    if (DiskLog::ReadRootFile(n83, b, sizeof(b) - 1, nullptr) != 0) return -1;
    b[sz] = 0;
    int d = -1;
    for (char* p = b; *p; ) {
        char* l = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        if (starts(l, "distro=")) d = seq(l + 7, "debian") ? VMHost::DISTRO_DEBIAN : seq(l + 7, "alpine") ? VMHost::DISTRO_ALPINE : -1;
        else if (starts(l, "state=") && state) *state = seq(l + 6, "ready") ? 1 : 0;
    }
    return d;
}

void Record(int distro, int state) {
    char b[400]; b[0] = 0;
    scat(b, "# the linux the kurono setup chose (system/linux_get.cpp)\n", sizeof(b));
    scat(b, "distro=", sizeof(b)); scat(b, distro_id(distro), sizeof(b));
    scat(b, "\nstate=", sizeof(b)); scat(b, state ? "ready" : "pending", sizeof(b));
    scat(b, "\n", sizeof(b));
    // the guest's own partition (disk=, part=, partdistro=) stays as the installer
    // wrote it: those lines are the only record of which partition is the guest's
    {
        static const char c83[12] = "LXSETUP CFG";
        uint64_t sz = 0;
        char o[513];
        for (unsigned i = 0; i < sizeof(o); i++) o[i] = 0;
        int src = DiskLog::StatRootFile(c83, &sz);
        // the old record could not be read (not just missing): writing now could drop its
        // partition lines for good, so leave it
        if ((src != 0 && src != 2) || (src == 0 && sz > 0 && (sz > 512 || DiskLog::ReadRootFile(c83, o, sizeof(o) - 1, nullptr) != 0))) {
            log("LXSETUP.CFG: could not read the old record, not rewritten");
            return;
        }
        if (src == 0 && sz > 0) {
            o[sizeof(o) - 1] = 0;
            for (char* p = o; *p; ) {
                char* l = p;
                while (*p && *p != '\n') p++;
                if (*p) *p++ = 0;
                if (starts(l, "disk=") || starts(l, "part=") || starts(l, "partdistro=")) { scat(b, l, sizeof(b)); scat(b, "\n", sizeof(b)); }
            }
        }
    }
    static const char n83[12] = "LXSETUP CFG";
    int rc = DiskLog::WriteRootFileReplace(n83, b, (uint32_t)sl(b));
    if (rc != 0) log("LXSETUP.CFG: ", DiskLog::RootFileMsg(rc));
    else { g_rec_d = distro; g_rec_st = state ? 1 : 0; }
}

char g_test[32];
void BootTest(const char* spec) { scpy(g_test, spec ? spec : "", sizeof(g_test)); }
bool BootTestPending() { return g_test[0] != 0; }

void BootTestEntry() {
    int d = -1;
    uint32_t fl = 0;
    if (starts(g_test, "alpine")) { d = VMHost::DISTRO_ALPINE; fl |= F_GUEST; }
    else if (starts(g_test, "debian")) { d = VMHost::DISTRO_DEBIAN; fl |= F_GUEST; }
    for (const char* p = g_test; *p; p++) {
        if (starts(p, "fw")) fl |= F_FIRMWARE;
        if (starts(p, "rebuild")) fl |= F_REBUILD;
    }
    auto fail = [](const char* why) {
        log("lgtest FAIL ", why);
        SerialLogger::Log("[lgtest] FAIL "); SerialLogger::Log(why); SerialLogger::Log("\r\n");
        for (;;) Scheduler::SleepMs(60000);
    };
    if (!fl) fail("bad kurono.lgtest spec");
    char line[96];
    uint64_t t0 = Timer::GetRealMs64();
    while (!Online(line, sizeof(line))) {
        if (Timer::GetRealMs64() - t0 > 180000) fail("no network after 3 minutes");
        Scheduler::SleepMs(500);
    }
    SerialLogger::Log("[lgtest] network: "); SerialLogger::Log(line); SerialLogger::Log("\r\n");
    uint64_t fwb = 0; char fl_line[96];
    int nfw = FirmwarePlan(&fwb, fl_line, sizeof(fl_line));
    SerialLogger::Log("[lgtest] firmware plan: "); SerialLogger::LogDec(nfw); SerialLogger::Log(" files "); SerialLogger::Log(fl_line); SerialLogger::Log("\r\n");
    char why[160];
    if (!Start(d, fl, why, sizeof(why))) fail(why);
    uint64_t last = 0;
    Status st;
    for (;;) {
        Scheduler::SleepMs(1000);
        GetStatus(&st);
        uint64_t now = Timer::GetRealMs64();
        if (now - last >= 10000 || !st.running) {
            last = now;
            SerialLogger::Log("[lgtest] "); SerialLogger::LogDec(st.pct); SerialLogger::Log("% ");
            SerialLogger::Log(st.label);
            SerialLogger::Log(" | mb="); SerialLogger::LogDec((int)(st.bytes >> 20));
            SerialLogger::Log(" kbps="); SerialLogger::LogDec((int)(st.rate >> 10));
            SerialLogger::Log(" step="); SerialLogger::LogDec(st.step); SerialLogger::Log("/"); SerialLogger::LogDec(st.steps);
            SerialLogger::Log(" s="); SerialLogger::LogDec((int)(st.elapsed_ms / 1000));
            SerialLogger::Log("\r\n");
        }
        if (!st.running) break;
    }
    SerialLogger::Log("[lgtest] job ended phase="); SerialLogger::LogDec(st.phase);
    SerialLogger::Log(" guest_ok="); SerialLogger::LogDec(st.guest_ok ? 1 : 0);
    SerialLogger::Log(" fw_ok="); SerialLogger::LogDec(st.fw_ok ? 1 : 0);
    SerialLogger::Log(" fw="); SerialLogger::LogDec(st.fw_have); SerialLogger::Log("/"); SerialLogger::LogDec(st.fw_files);
    SerialLogger::Log(" mb="); SerialLogger::LogDec((int)(st.bytes >> 20));
    SerialLogger::Log(" s="); SerialLogger::LogDec((int)(st.elapsed_ms / 1000));
    SerialLogger::Log(" detail="); SerialLogger::Log(st.detail); SerialLogger::Log("\r\n");
    if (st.phase != PH_DONE) fail(st.detail[0] ? st.detail : "the job did not finish");
    if (!(fl & F_GUEST)) { SerialLogger::Log("[lgtest] PASS (firmware only)\r\n"); for (;;) Scheduler::SleepMs(60000); }
    // boot what was built, like a person would
    if (!VMHost::Start(d, 0)) fail(VMHost::LastError());
    // WaitAgent gives up at once while the host has not taken the start yet
    for (int i = 0; i < 600 && VMHost::GetState() != VMHost::VMH_RUNNING; i++) {
        if (VMHost::GetState() == VMHost::VMH_FAILED) fail(VMHost::LastError());
        Scheduler::SleepMs(100);
    }
    if (!VMHost::WaitAgent(300000)) fail("the built guest's agent never said hello");
    char out[512]; int rc = -1;
    int n = VMHost::Exec("uname -a; cat /etc/os-release | head -3; df -h / | tail -1", out, sizeof(out), 60000, &rc);
    if (n < 0 || rc != 0) fail("exec in the built guest failed");
    SerialLogger::Log("[lgtest] guest says: "); SerialLogger::Log(out); SerialLogger::Log("\r\n");
    SerialLogger::Log("[lgtest] PASS\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace LinuxGet

// end of file.
