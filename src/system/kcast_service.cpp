// kernel side of screen sharing: installs and starts kcastd on demand when a
// program is on the session bus.
#include "kcast_service.h"
#include "../fs/kvfs.h"
#include "../system/kasset.h"
#include "../drivers/serial.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../proc/scheduler.h"
#include "../system/kos.h"
#include "../system/dbus_server.h"

extern "C" {
    extern const uint8_t _binary_kcastd_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kcastd_elf_end[]   __attribute__((weak));
    extern const uint8_t _binary_kpw_so_start[] __attribute__((weak));
    extern const uint8_t _binary_kpw_so_end[]   __attribute__((weak));
    extern const uint8_t _binary_kcastcli_elf_start[] __attribute__((weak));
    extern const uint8_t _binary_kcastcli_elf_end[]   __attribute__((weak));
}

namespace KCastService {

static bool g_on = true;
static bool g_installed = false;
static bool g_client = false;

static uint32_t slen(const char* s) { uint32_t n = 0; while (s && s[n]) n++; return n; }
static bool token_val(const char* cmd, const char* key, char* out, int cap) {
    if (!cmd || !key) return false;
    int kl = (int)slen(key);
    for (const char* p = cmd; *p; p++) {
        if (p != cmd && p[-1] != ' ') continue;
        int i = 0;
        while (i < kl && p[i] == key[i]) i++;
        if (i != kl) continue;
        int o = 0;
        const char* q = p + kl;
        while (*q && *q != ' ' && o < cap - 1) out[o++] = *q++;
        out[o] = 0;
        return o > 0;
    }
    return false;
}
static bool has_token(const char* cmd, const char* key) {
    if (!cmd || !key) return false;
    int kl = (int)slen(key);
    for (const char* p = cmd; *p; p++) {
        if (p != cmd && p[-1] != ' ') continue;
        int i = 0;
        while (i < kl && p[i] == key[i]) i++;
        if (i != kl) continue;
        if (!p[kl] || p[kl] == ' ') return true;
    }
    return false;
}
static void write_boot_files(const char* cmd) {
    KVFS::Mkdirs("/system/run/kcast");
    KVFS::Chmod("/system/run/kcast", 0777);
    char val[96];
    if (token_val(cmd, "kurono.kcast.fake=", val, sizeof(val))) {
        KVFS::WriteString("/system/run/kcast/fake", val);
        SerialLogger::Log("[kcast] fake source: "); SerialLogger::Log(val); SerialLogger::Log("\r\n");
    } else {
        KVFS::Unlink("/system/run/kcast/fake");
    }
    if (token_val(cmd, "kurono.kcast.rounds=", val, sizeof(val)))
        KVFS::WriteString("/system/run/kcast/client_rounds", val);
}

void Install() {
    const char* cmd = Kos::Cmdline();
    if (has_token(cmd, "kurono.kcast=0")) { g_on = false; return; }
    if (!g_on || g_installed) return;
    KVFS::Mkdirs("/usr/bin");
    KVFS::Mkdirs("/system/run/kcast");
    KVFS::Chmod("/system/run/kcast", 0777);
    if (!KAsset::EnsureVfsFile("/usr/bin/kcastd", "KCASTD  ELF",
                               _binary_kcastd_elf_start, _binary_kcastd_elf_end)) {
        SerialLogger::Log("[kcast] no KCASTD.ELF on the Kurono partition\r\n");
    }
    // our own libpipewire: firefox opens it by this name and reads the kernel's handle with it.
    KVFS::Mkdirs("/system/lib");
    if (!KAsset::EnsureVfsFile("/system/lib/libpipewire-0.3.so.0", "KPW     SO ",
                               _binary_kpw_so_start, _binary_kpw_so_end)) {
        SerialLogger::Log("[kcast] no KPW.SO on the Kurono partition\r\n");
    }
    if (has_token(cmd, "kurono.kcastclient=1")) {
        KAsset::EnsureVfsFile("/usr/bin/kcastcli", "KCASTCLIELF",
                              _binary_kcastcli_elf_start, _binary_kcastcli_elf_end);
        g_client = true;
    }
    write_boot_files(cmd);
    g_installed = true;
}

[[noreturn]] static void watcher() {
    DetachedHandle h, ch;
    bool running = false, client_running = false, client_started = false;
    int retry = 0, ticks = 0, fails = 0;
    Scheduler::SleepMs(1500);
    KVFS::Mkdirs("/system/run/kcast");
    KVFS::Chmod("/system/run/kcast", 0777);
    for (;;) {
        Scheduler::SleepMs(250);
        ticks++;
        if (running && !Userspace::DetachedAlive(h)) {
            int rc = Userspace::ReapDetached(h);
            running = false;
            SerialLogger::Log("[kcast] kcastd exited rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
            retry = 2;
        }
        if (client_running && !Userspace::DetachedAlive(ch)) {
            int rc = Userspace::ReapDetached(ch);
            client_running = false;
            SerialLogger::Log("[kcastcli] exited rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
        }
        if (!running && retry > 0) { retry--; continue; }
        if (!running && Userspace::CanSpawnDetached() && DBusServer::ClientCount() > 0) {
            Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kcastd", "kcastd");
            if (!p) { SerialLogger::Log("[kcast] cannot load kcastd\r\n"); retry = fails < 7 ? 8 << fails++ : 1200; continue; }   // 2 s, 4 s .. 5 min
            const char* av[] = { "kcastd", nullptr };
            const char* envp[] = {
                "HOME=/home/user", "USER=user",
                "PATH=/system/bin:/usr/bin:/bin",
                "LD_LIBRARY_PATH=/system/lib",
                "XDG_RUNTIME_DIR=/system/run/user/1000",
                "DBUS_SESSION_BUS_ADDRESS=unix:path=/system/run/user/1000/bus",
                nullptr
            };
            if (Userspace::SpawnDetached(p, av, envp, 0, 0, &h) >= 0) {
                running = true; fails = 0;
                SerialLogger::Log("[kcast] kcastd started\r\n");
            } else retry = 8;
        }
        if (g_client && !client_started && ticks > 6 && Userspace::CanSpawnDetached()) {
            Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/kcastcli", "kcastcli");
            if (!p) { SerialLogger::Log("[kcast] cannot load kcastcli\r\n"); g_client = false; continue; }
            const char* av[] = { "kcastcli", nullptr };
            const char* envp[] = {
                "HOME=/home/user", "USER=user",
                "PATH=/system/bin:/usr/bin:/bin",
                "LD_LIBRARY_PATH=/system/lib",
                "XDG_RUNTIME_DIR=/system/run/user/1000",
                "DBUS_SESSION_BUS_ADDRESS=unix:path=/system/run/user/1000/bus",
                nullptr
            };
            if (Userspace::SpawnDetached(p, av, envp, 0, 0, &ch) >= 0) {
                client_running = true; client_started = true;
            } else { g_client = false; }
        }
    }
}

void Start() {
    if (!g_on || !g_installed) return;
    Scheduler::SpawnKernelProcess("kcastsvc", watcher, PRIO_NORMAL, 64, 64 * 1024);
}

}
