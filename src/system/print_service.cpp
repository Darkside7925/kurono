// kernel side of printing: runs kprintd only when there is something for it to do,
// raises its notifications, and carries the desktop's requests to it
#include "print_service.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../fs/persist.h"
#include "../drivers/serial.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../proc/scheduler.h"
#include "../packages/pkgmgr.h"
#include "../system/kasset.h"
#include "../ui/notification.h"
#include "../kui/kui.h"
#include "../ui/wayland_server.h"
#include "../system/ui_config.h"
#include "../userprogs/embedded_userprogs.h"

extern "C" {
    extern const uint8_t _binary_kprintd_elf_start[]     __attribute__((weak));
    extern const uint8_t _binary_kprintd_elf_end[]       __attribute__((weak));
    extern const uint8_t _binary_dejavu_mono_ttf_start[] __attribute__((weak));
    extern const uint8_t _binary_dejavu_mono_ttf_end[]   __attribute__((weak));
}

namespace PrintService {

static bool g_on = true;
static bool g_installed = false;
static volatile int g_want = 0;
static volatile int g_runtime = 0;
static char g_test[160];

void SetTest(const char* uri) {
    int i = 0;
    while (uri[i] && uri[i] != ' ' && i < (int)sizeof(g_test) - 1) { g_test[i] = uri[i]; i++; }
    g_test[i] = 0;
}

bool Enabled() { return g_on; }
void SetEnabled(bool on) { g_on = on; }

static uint32_t len_of(const char* s) { uint32_t n = 0; while (s[n]) n++; return n; }

void Install() {
    if (!g_on || !_binary_kprintd_elf_start || g_installed) return;
    KVFS::Mkdirs("/system/bin");
    KVFS::WriteFile("/system/bin/kprintd", _binary_kprintd_elf_start,
                    (uint32_t)(_binary_kprintd_elf_end - _binary_kprintd_elf_start));
    KVFS::Chmod("/system/bin/kprintd", 0755);
    static const char* const names[] = { "/system/bin/lp", "/system/bin/lpstat", "/system/bin/cancel",
                                         "/system/bin/lpadmin", "/system/bin/lpinfo" };
    for (auto n : names) KVFS::Symlink("/system/bin/kprintd", n);
    g_installed = true;
}

void Ensure() {
    if (g_on && g_installed) __atomic_store_n(&g_want, 1, __ATOMIC_RELEASE);
}

bool Command(const char* line) {
    if (!g_on || !g_installed) return false;
    KVFS::Mkdirs("/system/run/kprint/cmd");
    static uint32_t seq;
    uint32_t s = __atomic_add_fetch(&seq, 1u, __ATOMIC_RELAXED);
    char path[64] = "/system/run/kprint/cmd/k000000";
    for (int i = 29; i > 23; i--) { path[i] = (char)('0' + s % 10); s /= 10; }
    if (KVFS::WriteFile(path, line, len_of(line)) < 0) return false;
    Ensure();
    return true;
}

int ReadStatus(char* out, int max) {
    if (max <= 0) return 0;
    int n = KVFS::Exists("/system/run/kprint/status") ? KVFS::ReadFile("/system/run/kprint/status", out, (uint32_t)(max - 1)) : 0;
    if (n < 0) n = 0;
    out[n] = 0;
    return n;
}

bool ReadRequest(char* path, int pn, char* title, int tn) {
    static char b[400];
    if (!KVFS::Exists("/system/run/kprint/request")) return false;
    int n = KVFS::ReadFile("/system/run/kprint/request", b, sizeof(b) - 1);
    if (n <= 0) return false;
    b[n] = 0;
    int i = 0, k = 0;
    while (b[i] && b[i] != '\n' && i < pn - 1) { path[i] = b[i]; i++; }
    path[i] = 0;
    if (b[i] != '\n') return false;
    i++;
    while (b[i] && b[i] != '\n' && k < tn - 1) title[k++] = b[i++];
    title[k] = 0;
    return true;
}
void ClearRequest() { KVFS::Unlink("/system/run/kprint/request"); }

// the print runtime (alpine's libcups and pdftoppm) is a pack file, unpacked once a boot
void InstallRuntime() {   // unpacks about 40 MB, so only when something needs it
    if (!g_on || __atomic_exchange_n(&g_runtime, 1, __ATOMIC_ACQ_REL)) return;
    if (KVFS::Exists("/system/lib/print/.ready")) return;
    KVFS::Mkdirs("/system/lib/print");
    KVFS::Unlink("/system/lib/print/.missing");
    const uint8_t* d = KAsset::Data("PRINTRT TAR", nullptr, nullptr);
    uint32_t len = d ? KAsset::Size("PRINTRT TAR", nullptr, nullptr) : 0;
    if (!len) {
        KVFS::WriteFile("/system/lib/print/.missing", "1", 1);
        SerialLogger::Log("[print] no PRINTRT.TAR on the Kurono partition: pdf conversion and libcups not installed\r\n");
        return;
    }
    bool ok = PackageManager::ExtractTar((const char*)d, (int)len, "/system");
    SerialLogger::Log(ok ? "[print] runtime unpacked\r\n" : "[print] runtime unpack FAILED\r\n");
    if (ok) KVFS::WriteFile("/system/lib/print/.ready", "1", 1);
    else KVFS::WriteFile("/system/lib/print/.missing", "1", 1);
    KAsset::Release("PRINTRT TAR");
}

// is there anything that needs the service without anyone asking: a printer, a queued job
// only unfinished jobs start the service by themselves. saved printers do not:
// it starts when something asks and stops again when idle
static bool has_work() {
    int n = 0;
    KVFSEntry* e = KVFS::ListCopy("/home/user/.local/state/kprint/spool", &n);   // the home may be a mounted volume
    bool work = false;
    for (int i = 0; i < n && !work; i++) {
        const char* p = e[i].name;
        while (*p) p++;
        work = p - e[i].name > 4 && p[-4] == '.' && p[-3] == 'd' && p[-2] == 'a' && p[-1] == 't';
    }
    if (e) KernelHeap::Free(e);
    return work;
}

static bool g_save = false;

static void test_step(int tick) {
    static char line[220];
    auto cmd = [](const char* a, const char* b) {
        int n = 0;
        while (a[n]) { line[n] = a[n]; n++; }
        for (int i = 0; b[i] && n < 218; i++) line[n++] = b[i];
        line[n] = 0;
        Command(line);
    };
    const bool disc = g_test[0] == 'd';
    const bool quiet = (g_test[0] == 'q' || g_test[0] == 'e') && g_test[1] == ':';   // q:URI adds the printer and nothing else
    if (tick == 16) { if (disc) cmd("discover", ""); else cmd("add\tt1\t", quiet ? g_test + 2 : g_test); }
    if (quiet && g_test[0] == 'e') {
        if (tick == 24) kui::Launch::App("texteditor");
        if (tick % 12) return;
    }
    if (quiet && g_test[0] == 'q' && tick == 24) {   // one small pdf through the pdf to raster path
        static const char pdf[] = "%PDF-1.1\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj "
            "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 595 842]/Contents 4 0 R>>endobj 4 0 obj<</Length 24>>stream\n100 100 200 300 re f\n"
            "endstream endobj\ntrailer<</Root 1 0 R>>\n%%EOF\n";
        KVFS::WriteFile("/system/share/kprint/sample.pdf", pdf, sizeof(pdf) - 1);
        cmd("print\tt1\t/system/share/kprint/sample.pdf\tsample.pdf\t", "");
    }
    if (quiet && tick > 24) { if (tick % 12) return; }
    // open the print dialog once, for screenshots
    if (tick == 50 && !disc && !quiet) {
        KVFS::WriteFile("/system/run/kprint/request", "/system/share/kprint/sample.txt\nsample\n", 39);
        kui::Launch::App("settings");
    }
    if (tick == 140 && !disc) KVFS::Unlink("/system/run/kprint/request");
    if (tick == 36 && !disc && !quiet) cmd("test\tt1", "");
    if (tick == 37 && !disc && !quiet) {
        KVFS::WriteFile("/system/share/kprint/sample.txt", "kurono print sample\n", 20);
        cmd("print\tPDF\t/system/share/kprint/sample.txt\tsample\tout=", "/home/user/test.pdf");
    }
    if (tick > 20 && tick % 12 == 0 && tick < 200) {
        static char st[3000];
        if (ReadStatus(st, sizeof(st)) > 0) { SerialLogger::Log("[printtest] status\r\n"); SerialLogger::Log(st); }
        else SerialLogger::Log("[printtest] no status yet\r\n");
        int n = KVFS::Exists("/system/run/kprint/log") ? KVFS::ReadFile("/system/run/kprint/log", st, sizeof(st) - 1) : 0;
        if (n > 0) { st[n] = 0; SerialLogger::Log(st); }
    }
}

static void events() {
    if (!KVFS::Exists("/system/run/kprint/events")) return;
    static char buf[4096];
    int n = KVFS::ReadFile("/system/run/kprint/events", buf, sizeof(buf) - 1);
    KVFS::Unlink("/system/run/kprint/events");
    if (n <= 0) return;
    buf[n] = 0;
    char* p = buf;
    while (*p) {
        char* line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        char* title = line;
        while (*title && *title != '\t') title++;
        if (!*title) continue;
        *title++ = 0;
        char* body = title;
        while (*body && *body != '\t') body++;
        if (*body) *body++ = 0;
        if (line[0] == '-') {
            if (title[0] == 'r') InstallRuntime();   // a job needs pdftoppm
            else g_save = true;
            continue;
        }
        int icon = line[0] - '0';
        if (icon < 0 || icon > 3) icon = 0;
        NotificationManager::PostFrom("Printing", title, body, icon, 6000);
        SerialLogger::Log("[print] notify: "); SerialLogger::Log(title);
        SerialLogger::Log(": "); SerialLogger::Log(body); SerialLogger::Log("\r\n");
    }
}

static void prepare_env() {
    KVFS::Mkdirs("/system/run/kprint/cmd");
    KVFS::Mkdirs("/system/run/cups");
    KVFS::Mkdirs("/system/share/kprint");
    KVFS::Chmod("/system/run/kprint", 0777);
    KVFS::Chmod("/system/run/kprint/cmd", 0777);
    if (_binary_dejavu_mono_ttf_start && !KVFS::Exists("/system/share/kprint/mono.ttf"))
        KVFS::WriteFile("/system/share/kprint/mono.ttf", _binary_dejavu_mono_ttf_start,
                        (uint32_t)(_binary_dejavu_mono_ttf_end - _binary_dejavu_mono_ttf_start));
}

[[noreturn]] static void watcher() {
    DetachedHandle h;
    bool running = false;
    int starts = 0, tick = 0;
    Scheduler::SleepMs(4000);             // let the saved files come back first
    prepare_env();                        // programs may write commands before the first start
    for (;;) {
        Scheduler::SleepMs(500);
        events();
        static int tt;
        if (g_test[0]) test_step(++tt);
        if (running && !Userspace::DetachedAlive(h)) {
            int rc = Userspace::ReapDetached(h);
            running = false;
            SerialLogger::Log("[print] kprintd exited rc="); SerialLogger::LogDec(rc); SerialLogger::Log("\r\n");
            // a clean exit is the idle stop. a crash gets a few restarts
            if (rc == 0) starts = 0;
        }
        // a linux program with a window may open a print dialog at any time, and that
        // dialog only asks once: have the service up, and looking, while one runs
        static uint32_t gui;
        if ((++gui % (running ? 600 : 10)) == 0 && starts < 5 && WaylandServer::ClientCount() > 0)
            Command(running ? "refresh" : "discover");
        bool want = __atomic_load_n(&g_want, __ATOMIC_ACQUIRE) != 0;
        // a command written by a program (ring-3 settings, lp) also wakes it
        KVFSNode* c[1];
        if (!running && KVFS::Exists("/system/run/kprint/cmd") && KVFS::Listdir("/system/run/kprint/cmd", c, 1) > 0) want = true;
        if (!running && (want || ((++tick % 10) == 1 && has_work())) && starts < 5) {
            __atomic_store_n(&g_want, 0, __ATOMIC_RELEASE);
            prepare_env();
            Process* p = ElfLoader::LoadELF64FromVFS("/system/bin/kprintd", "kprintd");
            if (!p) { SerialLogger::Log("[print] cannot load kprintd\r\n"); starts++; continue; }
            const char* av[] = { "kprintd", nullptr };
            // paper size follows the region
            static char cc[24] = "KP_COUNTRY=";
            const char* r = UIConfig::Str("locale.region", "us");
            for (int i = 0; i < 12; i++) { cc[11 + i] = r[i]; if (!r[i]) break; }
            const char* envp[] = { cc, "PATH=/system/lib/print/bin:/usr/bin:/system/bin", "HOME=/home/user", "KP_CONF=/home/user/.config/kprint", "KP_FONT=/system/share/kprint/mono.ttf",
                                   "KP_LIBPATH=/system/lib/print/lib:/system/lib", nullptr };
            starts++;
            if (Userspace::CanSpawnDetached()) {
                if (Userspace::SpawnDetached(p, av, envp, 0, 0, &h) >= 0) running = true;
            } else {
                SerialLogger::Log("[print] no second cpu to run the print service\r\n");
                starts = 5;
            }
            SerialLogger::Log(running ? "[print] kprintd started\r\n" : "[print] kprintd not started\r\n");
        }
        // a queued job and new printers must survive a restart
        static int since;
        if (g_save && ++since > 10) {
            since = 0; g_save = false;
            if (PersistStore::Available()) PersistStore::SaveTree();
        }
    }
}

void Start() {
    if (!g_on || !g_installed) return;
    Scheduler::SpawnKernelProcess("printsvc", watcher, PRIO_NORMAL, 64, 64 * 1024);
}

}  // namespace PrintService
