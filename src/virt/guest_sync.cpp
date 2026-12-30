// hands the running guest kurono's own kwl-proxy (see guest_sync.h). the agent's exec
// channel carries it as base64 lines, the guest checks the sha-256 before it moves it
// into place and restarts the service. alpine and debian only: my linux gets the
// current one from its initramfs every boot.
#include "guest_sync.h"
#include "vm_host.h"
#include "wlbridge.h"
#include "hypervisor.h"
#include "cpio_writer.h"
#include "../drivers/serial.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../proc/scheduler.h"
#include "../security/kcrypto.h"

extern "C" {
    extern const uint8_t _binary_ownkit_tar_start[] __attribute__((weak));
    extern const uint8_t _binary_ownkit_tar_end[]   __attribute__((weak));
}

namespace {

    const uint32_t STEP_MS = 120000;   // a slow or nested guest
    bool g_started = false;

    // a file in the ustar kit this kernel carries
    const uint8_t* kit_data(const char* want, uint32_t* size) {
        if (!_binary_ownkit_tar_start || !_binary_ownkit_tar_end) return nullptr;
        const uint8_t* p = _binary_ownkit_tar_start;
        const uint8_t* e = _binary_ownkit_tar_end;
        while (p + 512 <= e && p[0]) {
            uint64_t sz = 0;
            for (int i = 124; i < 136 && p[i] >= '0' && p[i] <= '7'; i++) sz = sz * 8 + (uint64_t)(p[i] - '0');
            const char* nm = (const char*)p;
            if (nm[0] == '.' && nm[1] == '/') nm += 2;
            int k = 0;
            while (want[k] && nm[k] == want[k]) k++;
            if (!want[k] && !nm[k] && p + 512 + sz <= e) { *size = (uint32_t)sz; return p + 512; }
            p += 512 + ((sz + 511) & ~511ull);
        }
        return nullptr;
    }

    const uint8_t* kit_proxy(uint32_t* size) { return kit_data("kwl-proxy", size); }

    bool c_pre(const char* s, const char* p, uint32_t n) { for (uint32_t i = 0; i < n; i++) if (s[i] != p[i]) return false; return true; }
    char* c_app(char* d, const char* s, uint32_t n) { for (uint32_t i = 0; i < n; i++) d[i] = s[i]; return d + n; }

    int put(char* o, int p, int max, const char* s) {
        while (*s && p < max - 1) o[p++] = *s++;
        o[p] = 0;
        return p;
    }

    bool has(const char* hay, const char* needle) {
        for (; *hay; hay++) {
            int k = 0;
            while (needle[k] && hay[k] == needle[k]) k++;
            if (!needle[k]) return true;
        }
        return false;
    }

    bool sync_once() {
        uint32_t n = 0;
        const uint8_t* bin = kit_proxy(&n);
        if (!bin || !n) return false;
        uint8_t h[32];
        KCrypto::Sha256Once(bin, n, h);
        char hex[65];
        for (int i = 0; i < 32; i++) {
            hex[i * 2] = "0123456789abcdef"[h[i] >> 4];
            hex[i * 2 + 1] = "0123456789abcdef"[h[i] & 15];
        }
        hex[64] = 0;
        static char cmd[4300];
        static char out[512];
        int rc = -1;
        if (VMHost::Exec("[ -e /usr/bin/kwl-proxy ] && sha256sum /usr/bin/kwl-proxy || echo none",
                         out, sizeof(out), STEP_MS, &rc) < 0) { SerialLogger::Log("[guestsync] no answer to the check\r\n"); return false; }
        if (has(out, hex)) { SerialLogger::Log("[guestsync] proxy is current\r\n"); return true; }
        if (has(out, "none")) { SerialLogger::Log("[guestsync] this guest has no wayland proxy\r\n"); return true; }
        auto step = [&](const char* what, int n_) {   // one line per step, a slow guest shows where
            SerialLogger::Log("[guestsync] "); SerialLogger::Log(what); SerialLogger::Log(" n="); SerialLogger::LogDec(n_);
            SerialLogger::Log(" rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
        };
        if (VMHost::Exec(": >/tmp/kwl.b64", out, sizeof(out), STEP_MS, &rc) < 0 || rc != 0) { step("no scratch file", 0); return false; }
        static const char* A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const uint32_t STEP = 3000;                        // 4000 characters a line, the agent takes 4400
        for (uint32_t off = 0; off < n; off += STEP) {
            const uint32_t m = n - off < STEP ? n - off : STEP;
            int p = put(cmd, 0, sizeof(cmd), "printf %s '");
            for (uint32_t i = 0; i < m; i += 3) {
                const uint32_t a = bin[off + i];
                const uint32_t b = i + 1 < m ? bin[off + i + 1] : 0;
                const uint32_t c = i + 2 < m ? bin[off + i + 2] : 0;
                const uint32_t v = (a << 16) | (b << 8) | c;
                cmd[p++] = A[(v >> 18) & 63];
                cmd[p++] = A[(v >> 12) & 63];
                cmd[p++] = i + 1 < m ? A[(v >> 6) & 63] : '=';
                cmd[p++] = i + 2 < m ? A[v & 63] : '=';
            }
            cmd[p] = 0;
            put(cmd, p, sizeof(cmd), "' >>/tmp/kwl.b64");
            if (VMHost::Exec(cmd, out, sizeof(out), STEP_MS, &rc) < 0 || rc != 0) { step("piece failed", (int)off); return false; }
            if (off % (STEP * 8) == 0) step("sent", (int)off);
        }
        int p = put(cmd, 0, sizeof(cmd), "base64 -d /tmp/kwl.b64 >/usr/bin/kwl-proxy.new && chmod 755 /usr/bin/kwl-proxy.new && sha256sum /usr/bin/kwl-proxy.new | grep -q ");
        p = put(cmd, p, sizeof(cmd), hex);
        put(cmd, p, sizeof(cmd), " && mv -f /usr/bin/kwl-proxy.new /usr/bin/kwl-proxy && rm -f /tmp/kwl.b64 && echo installed");
        if (VMHost::Exec(cmd, out, sizeof(out), STEP_MS, &rc) < 0 || !has(out, "installed")) { step("install failed", (int)n); return false; }
        // a restart closes the guest's windows: with one open the new proxy waits for the next start
        if (WLBridge::ClientCount() == 0) {
            // restart it however this image runs it (openrc, systemd, or the plain init)
            VMHost::Exec("{ rc-service kwl-proxy restart || systemctl restart kurono-wayland || "
                         "{ for p in /proc/[0-9]*; do [ \"$(cat $p/comm 2>/dev/null)\" = kwl-proxy ] && kill ${p#/proc/}; done; "
                         "sleep 0.3; setsid /usr/bin/kwl-proxy >>/var/log/kwl-proxy.log 2>&1 </dev/null & }; } >/dev/null 2>&1",
                         out, sizeof(out), STEP_MS, &rc);
        }
        SerialLogger::Log("[guestsync] proxy updated, bytes=");
        SerialLogger::LogDec((int)n);
        SerialLogger::Log("\r\n");
        return true;
    }

    void worker() {
        uint32_t done_gen = 0;
        int tries = 0;
        for (;;) {
            Scheduler::SleepMs(200);
            if (!VMHost::AgentReady() || VMHost::Generation() == done_gen) continue;
            VMHost::Info vi;
            VMHost::GetInfo(&vi);
            const uint32_t gen = VMHost::Generation();
            if (vi.distro != VMHost::DISTRO_ALPINE && vi.distro != VMHost::DISTRO_DEBIAN) { done_gen = gen; continue; }
            const bool ok = sync_once();
            if (ok || ++tries >= 3) {
                if (!ok) SerialLogger::Log("[guestsync] could not update the proxy, the image's own one stays\r\n");
                done_gen = gen;
                tries = 0;
            }
        }
    }
}

bool GuestSync::InitrdEnabled() {
    return Hypervisor::FlagNum("kurono.vm.proxyinit", 1) != 0;   // kurono.vm.proxyinit=0: old console way
}

bool GuestSync::BuildInitrd(const uint8_t* initrd, uint32_t initrd_size, const char* cmdline,
                            const uint8_t** new_initrd, uint32_t* new_size,
                            uint8_t** owned, uint32_t* owned_bytes,
                            char* cmdline_out, int cmdline_cap) {
    if (!InitrdEnabled() || !initrd || !initrd_size) return false;
    uint32_t ksz = 0, isz = 0, ssz = 0, asz = 0, dsz = 0;
    const uint8_t* kd = kit_data("kwl-proxy", &ksz);
    const uint8_t* id = kit_data("kurono-init", &isz);
    const uint8_t* sd = kit_data("kurono-proxy-sync", &ssz);
    const uint8_t* ad = kit_data("kwl-proxy.initd", &asz);
    const uint8_t* dd = kit_data("kurono-kurono-init.sh", &dsz);
    if (!kd || !ksz || !id || !isz || !sd || !ssz || !ad || !asz || !dd || !dsz) {
        SerialLogger::Log("[guestinit] embedded kit has no proxy hook, initrd left as it is\r\n");
        return false;
    }
    uint32_t off = (initrd_size + 3u) & ~3u;   // each archive starts on a 4 byte boundary
    uint32_t need = off + ksz + isz + ssz + asz + dsz + 4096;
    uint8_t* out = (uint8_t*)PMM::AllocBytes(need);
    if (!out) { SerialLogger::Log("[guestinit] out of memory for the initrd hook\r\n"); return false; }
    memset(out, 0, need);
    memcpy(out, initrd, initrd_size);
    CpioNewc::Cpio c = { out + off, need - off, 0, 0, false };
    CpioNewc::cp_file(&c, "kurono-init", id, isz, 0100755);
    CpioNewc::cp_file(&c, "kurono-proxy-sync", sd, ssz, 0100755);
    CpioNewc::cp_file(&c, "kurono-kwl-proxy", kd, ksz, 0100755);
    CpioNewc::cp_file(&c, "kurono-kwl-proxy.initd", ad, asz, 0100755);
    CpioNewc::cp_file(&c, "kurono-kurono-init.sh", dd, dsz, 0100755);
    CpioNewc::cp_ent(&c, "TRAILER!!!", 0, nullptr, 0);
    if (c.err || off + c.len > need) {
        SerialLogger::Log("[guestinit] the initrd hook did not fit\r\n");
        PMM::FreeBytes(out, need);
        return false;
    }
    // drop any rdinit= and ask for the hook; it hands over to the real /init
    const char* q = cmdline ? cmdline : "";
    int p = 0;
    while (*q) {
        while (*q == ' ') q++;
        if (!*q) break;
        const char* t = q;
        while (*q && *q != ' ') q++;
        uint32_t n = (uint32_t)(q - t);
        if (n >= 7 && c_pre(t, "rdinit=", 7)) continue;
        if (p + (int)n + 1 >= cmdline_cap) break;
        if (p) cmdline_out[p++] = ' ';
        cmdline_out[p] = 0;
        c_app(cmdline_out + p, t, n);
        p += (int)n;
        cmdline_out[p] = 0;
    }
    static const char add[] = " rdinit=/kurono-init";
    if (p + (int)sizeof(add) < cmdline_cap) {
        memcpy(cmdline_out + p, add, sizeof(add) - 1);
        p += (int)sizeof(add) - 1;
        cmdline_out[p] = 0;
    }
    *new_initrd = out;
    *new_size = off + c.len;
    *owned = out;
    *owned_bytes = need;
    SerialLogger::Log("[guestinit] initrd ");
    SerialLogger::LogDec((int)initrd_size);
    SerialLogger::Log(" + ");
    SerialLogger::LogDec((int)c.len);
    SerialLogger::Log(" bytes, rdinit=/kurono-init\r\n");
    return true;
}

void GuestSync::FreeInitrd(uint8_t* owned, uint32_t owned_bytes) {
    if (owned) PMM::FreeBytes(owned, owned_bytes);
}

void GuestSync::Start() {
    if (g_started) return;
    g_started = true;
    const bool console = !InitrdEnabled() || Hypervisor::FlagNum("kurono.vm.proxyconsole", 0) != 0;   // old way only by flag
    if (!console) return;
    Scheduler::SpawnKernelProcess("guestsync", worker, PRIO_NORMAL, 64, 256);
}
