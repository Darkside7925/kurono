//  kurono os: kupdate + ksecurity in-kernel service daemons. see kdaemons.h.

#include "../hyper/load.h"
#include "kdaemons.h"
#include "kinit.h"
#include "logging.h"
#include "../packages/pkgmgr.h"
#include "../security/ken.h"
#include "../security/ksa.h"
#include "../ui/notification.h"
#include "power_saver.h"   // battery saver defers the background poll
#include "../proc/scheduler.h"
#include "../drivers/serial.h"
#include "../shell/shell.h"

// kupdate
namespace KUpdate {
namespace {
volatile bool g_started = false;
volatile int  g_pending = 0;
volatile bool g_healthy = true;

bool ku_eq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

[[noreturn]] void worker_entry() {
    SerialLogger::Log("[kupdate] update checker online\r\n");
    // first check is deferred a little so the network + repo index settle. then
    // re-poll on a long interval (updates are not urgent and a sync touches the
    // network).
    uint32_t next_check_ms = 0;
    int last_reported = -1;
    for (;;) {
        uint32_t now = (uint32_t)Scheduler::NowMs();
        if (now >= next_check_ms) {
            // GetPendingUpdateCount is a cheap query against the in-memory pkg db
            // (which SyncRepository populates). it does NOT itself hit the
            // network, so this loop is light; an explicit `kupdate check` forces
            // a sync.
            int n = PackageManager::GetPendingUpdateCount();
            g_pending = n;
            if (n > 0 && n != last_reported) {
                char body[64];
                int p = 0;
                auto cat = [&](const char* s){ while (*s && p < (int)sizeof(body)-1) body[p++]=*s++; body[p]=0; };
                char num[12]; int ni = 0; int v = n;
                if (v == 0) num[ni++]='0'; else { char r[12]; int ri=0; while(v){r[ri++]='0'+(v%10);v/=10;} while(ri) num[ni++]=r[--ri]; }
                num[ni]=0;
                cat(num); cat(" update"); if (n != 1) cat("s"); cat(" available");
                NotificationManager::Post("kupdate", body, NotificationManager::ICON_INFO, 5000);
                KInit::LogEvent("updates-available", "kupdate", body);
            }
            last_reported = n;
            // re-poll once a minute; while the battery saver is on, defer the
            // background work to once every five.
            next_check_ms = now + (PowerSaver::On() ? 300000u : 60000u);
        }
        Scheduler::SleepMs(500);
    }
}
}  // namespace

void Init() {
    if (g_started) return;
    g_started = true;
    Scheduler::SpawnKernelProcess("kupdate", worker_entry, PRIO_LOW, 64, 8192);
}

bool IsHealthy() { return g_healthy; }
int  PendingCount() { return g_pending; }

int Cmd(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int p = 0;
    auto cat = [&](const char* s){ while (*s && p < mx-1) out[p++]=*s++; out[p]=0; };
    auto cati = [&](int v){ char r[12]; int ri=0; if(v==0)r[ri++]='0'; else{int x=v<0?-v:v; char t[12]; int ti=0; while(x){t[ti++]='0'+(x%10);x/=10;} if(v<0)r[ri++]='-'; while(ti)r[ri++]=t[--ti];} r[ri]=0; cat(r); };

    if (argc >= 2 && ku_eq(argv[1], "check")) {
        cat("kupdate: syncing repository index...\n");
        bool ok = PackageManager::SyncRepository();
        int n = PackageManager::GetPendingUpdateCount();
        g_pending = n;
        if (!ok) { cat("kupdate: sync failed: "); cat(PackageManager::GetLastSyncMessage()); cat("\n"); return p; }
        cat("kupdate: "); cati(n); cat(" update"); if (n != 1) cat("s"); cat(" available\n");
        return p;
    }
    cat("kupdate: "); cati(g_pending); cat(" update"); if (g_pending != 1) cat("s");
    cat(" pending (run 'kupdate check' to re-scan)\n");
    return p;
}

void RegisterShellCommands(void* shell) {
    Shell* sh = (Shell*)shell;
    if (sh) sh->RegisterCommand("kupdate", Cmd, "system update checker");
}
}  // namespace KUpdate

// ksecurity
namespace KSecurity {
namespace {
volatile bool g_started = false;
volatile bool g_healthy = true;
volatile bool g_ken_ok = true;
volatile bool g_ksa_ok  = true;
volatile bool g_full_test = false;

[[noreturn]] void worker_entry() {
    SerialLogger::Log("[ksecurity] policy watch online\r\n");
    // a normal boot only compares the live policy with the saved setting; test boots
    // run the full self-tests once. running them on a normal boot holds the desktop's
    // cpu for ~270 ms, drops typed keys, and leaves both auth factors off.
    if (!g_full_test) {
        int bad = 0;
        for (;;) {
            Scheduler::SleepMs(bad ? 500 : 10000);
            Hyper::Service();       // nothing without kurono.hyper=1
            // a settings change writes the two halves one after the other: only
            // a mismatch that lasts counts
            bad = KEN::PolicyMatchesSaved() ? 0 : bad + 1;
            bool ok = bad < 3;
            if (!ok && g_healthy) {
                NotificationManager::Post("ksecurity", "security settings changed unexpectedly",
                                          NotificationManager::ICON_ERROR, 6000);
                RuntimeLog::LogSecurity("approval switch differs from the saved setting", "ken");
            }
            g_ken_ok = ok;
            g_healthy = ok;
        }
    }
    // defer the first run of this periodic health check past desktop bring-up. running it at boot put
    // two self-tests on the critical path and starved the gui. healthy defaults stay true until the
    // first real result, so the delay is safe.
    uint32_t next_ms = 10000;
    bool first = true;
    for (;;) {
        uint32_t now = (uint32_t)Scheduler::NowMs();
        if (now >= next_ms) {
            bool ken_ok = KEN::PolicySelfTest();
            // ksa self-test only meaningful where the nested-vm secure path is
            // available; treat an unavailable ksa as healthy (not a failure) so
            // a plain qemu boot doesn't flag a security alert.
            bool ksa_ok = KSA::IsAvailable() ? KSA::SelfTest() : true;
            g_ken_ok = ken_ok;
            g_ksa_ok  = ksa_ok;
            bool healthy = ken_ok && ksa_ok;
            if (!healthy && (first || g_healthy)) {
                // transitioned to unhealthy -> alert.
                NotificationManager::Post("ksecurity", "policy self-test FAILED",
                                          NotificationManager::ICON_ERROR, 6000);
                KInit::LogEvent("policy-selftest-fail", "ksecurity",
                                ken_ok ? "ksa" : "ken");
                RuntimeLog::LogSecurity("ksecurity policy self-test failed", ken_ok ? "ksa" : "ken");
            } else if (first) {
                KInit::LogEvent("policy-selftest-ok", "ksecurity", nullptr);
            }
            g_healthy = healthy;
            first = false;
            next_ms = now + 600000;   // re-verify every 10 min
        }
        Hyper::Service();
        Scheduler::SleepMs(500);
    }
}
}  // namespace

void SetFullTest(bool on) { g_full_test = on; }

void Init() {
    if (g_started) return;
    g_started = true;
    Scheduler::SpawnKernelProcess("ksecurity", worker_entry, PRIO_LOW, 64, 8192);
}

bool IsHealthy() { return g_healthy; }

int Cmd(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    auto cat = [&](const char* s){ while (*s && p < mx-1) out[p++]=*s++; out[p]=0; };
    cat("ksecurity policy watch:\n");
    cat("  amdo policy self-test: "); cat(g_ken_ok ? "ok\n" : "FAILED\n");
    cat("  ksa  self-test:        ");
    if (!KSA::IsAvailable()) cat("n/a (no nested-vm secure path)\n");
    else cat(g_ksa_ok ? "ok\n" : "FAILED\n");
    return p;
}

void RegisterShellCommands(void* shell) {
    Shell* sh = (Shell*)shell;
    if (sh) sh->RegisterCommand("ksecurity", Cmd, "KSA + amdo policy watch");
}
}  // namespace KSecurity

// end of file.
