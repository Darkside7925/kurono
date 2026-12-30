// kurono os - the Store: boot self test for the installed list and the guest install path
//
//   kurono.storetest=inst        unit-style checks of the parsers and the built-in / kpkg lists (no guest)
//   kurono.storetest=vm          the guest round trip: start Alpine, install foot, see it, remove it
//   kurono.storetest=installed   both, ends with "[storetest] installed PASS"
// the guest needs ALPINE.IMG on the test disk and kurono.vmdistro=alpine, and the network (apk mirror).
// kurono.storetest.pkg=NAME picks another package than foot.
#include "store_vm.h"
#include "store_installed.h"
#include "../virt/vm_host.h"
#include "../virt/ownlinux.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"

namespace StoreVm {

namespace {
char g_what[16];
char g_pkg[64] = "foot";
bool g_pending = false;

bool eq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
void put(const char* s) { SerialLogger::Log(s); }
void putn(const char* a, int n, const char* b = "") { SerialLogger::Log(a); SerialLogger::LogDec(n); SerialLogger::Log(b); SerialLogger::Log("\r\n"); }
int fails = 0;
void check(bool ok, const char* what) {
    put(ok ? "[storetest] ok   " : "[storetest] FAIL "); put(what); put("\r\n");
    if (!ok) fails++;
}

// a poller on another kernel process would do what the Store UI does: watch GetProgress while the job runs.
// here the job runs on this thread, so the states are recorded by Progress* live updates through a sampler thread
volatile bool g_sample_run = false;
volatile int g_saw_state[8];
void sampler_entry() {
    while (g_sample_run) {
        Progress p; GetProgress(&p);
        if (p.state >= 0 && p.state < 8) g_saw_state[p.state] = 1;
        Scheduler::SleepMs(300);
    }
    for (;;) Scheduler::SleepMs(1000);
}

bool vm_round_trip() {
    const char* pkg = g_pkg;
    uint32_t t0 = Timer::GetRealMs();
    char why[160];
    Status st; GetStatus(&st);
    putn("[storetest] vm status distro=", st.distro, st.installed ? " image ok" : " NO IMAGE");
    putn("[storetest] DistroInstalled(selected)=", VMHost::DistroInstalled(VMHost::SelectedDistro()), st.why);
    check(st.distro == StoreInstalled::D_ALPINE && st.installed, "the alpine guest is configured and installed");
    if (!st.installed) return false;
    bool up = EnsureRunning(700, why, sizeof(why));
    putn("[storetest] guest up in ms=", (int)(Timer::GetRealMs() - t0), up ? "" : why);
    check(up, "guest started and its agent answered");
    if (!up) return false;
    GetStatus(&st);
    putn("[storetest] disk free kb=", (int)(st.disk_free_bytes / 1024));
    // the list with the guest up
    uint32_t t1 = Timer::GetRealMs();
    int n = StoreInstalled::Rescan(StoreInstalled::R_ALL);
    int vm = 0, own = 0;
    for (int i = 0; i < n; i++) { StoreInstalled::Entry e; StoreInstalled::Get(i, &e); if (e.where == StoreInstalled::W_LINUX) vm++; else if (e.where == StoreInstalled::W_MYLINUX) own++; }
    putn("[storetest] rescan ms=", (int)(Timer::GetRealMs() - t1), "");
    putn("[storetest] entries=", n, "");
    putn("[storetest] guest apps=", vm, "");
    putn("[storetest] my linux apps=", own, "");
    check(StoreInstalled::VmListIsLive(), "the guest list was read live");
    for (int i = 0; i < n; i++) {
        StoreInstalled::Entry e; StoreInstalled::Get(i, &e);
        if (e.where != StoreInstalled::W_LINUX && e.where != StoreInstalled::W_MYLINUX) continue;
        put(e.where == StoreInstalled::W_LINUX ? "[storetest] guest app: " : "[storetest] my linux app: ");
        put(e.id); put(" | "); put(e.name); put(" | pkg="); put(e.pkg); put(" "); put(e.version); put("\r\n");
    }
    if (OwnLinux::Count() > 0) {
        char v[32];
        check(own > 0, "My Linux (read only, not booted) lists its apps");
        check(StoreInstalled::PkgInstalled(StoreInstalled::W_MYLINUX, 0, "musl", v) || StoreInstalled::PkgInstalled(StoreInstalled::W_MYLINUX, 0, "bash", v), "My Linux package set answers by package name");
        check(!OwnLinux::Running(), "My Linux was not started by the Store");
    } else put("[storetest] no installed Linux on this disk: My Linux part skipped\r\n");
    {   // what the guest looks like (network, apk lock holders): evidence for a failing job
        static char dbg[3000]; int rc = -1;
        VMHost::Exec("ps | grep -E 'apk|apt|sleep' | grep -v grep | head -n 8; cat /etc/apk/repositories | head -n 3; nslookup dl-cdn.alpinelinux.org 2>&1 | tail -n 4; ls -la /lib/apk/db | head -n 8; wget -q -O /dev/null -T 8 http://dl-cdn.alpinelinux.org/alpine/v3.23/main/x86_64/APKINDEX.tar.gz && echo WGET_OK || echo WGET_FAIL", dbg, sizeof(dbg), 60000, &rc);
        put("[storetest] guest probe:\r\n"); put(dbg); put("\r\n");
    }
    {
        static char dbg2[3000]; int rc = -1;
        VMHost::Exec("apk add --no-cache no-such-package-xyz 2>&1 | tail -n 6; echo; ps | head -n 30; (flock -n /lib/apk/db/lock true && echo FLOCK_OK || echo FLOCK_BUSY) 2>&1", dbg2, sizeof(dbg2), 120000, &rc);
        put("[storetest] direct apk run:\r\n"); put(dbg2); put("\r\n");
    }
    // clean start: the test package must not be there
    if (StoreInstalled::PkgInstalled(StoreInstalled::W_LINUX, StoreInstalled::D_ALPINE, pkg)) {
        put("[storetest] package already installed, removing it first\r\n");
        Remove(pkg);
    }
    // a failure first: the state machine ends in FAILED with a reason
    {
        Progress f; bool ok = Install("no-such-package-xyz", &f);
        put("[storetest] bad package: "); put(f.reason); put("\r\n");
        check(!ok && f.state == S_FAILED && f.reason[0], "installing a missing package fails with a reason");
        putn("[storetest] fail code=", f.fail, "");
        check(f.fail == E_NOT_FOUND || f.fail == E_NETWORK, "the failure is classified (not found or network)");
    }
    {
        Progress b; bool ok = Install("foo; reboot", &b);
        check(!ok && b.fail == E_BAD_NAME, "a package name with shell characters is refused");
    }
    // install
    g_sample_run = true;
    for (int i = 0; i < 8; i++) g_saw_state[i] = 0;
    Scheduler::SpawnKernelProcess("storesamp", sampler_entry, PRIO_LOW, 32, 64);
    uint32_t t2 = Timer::GetRealMs();
    Progress ip; bool ok = Install(pkg, &ip);
    uint32_t inst_ms = Timer::GetRealMs() - t2;
    g_sample_run = false;
    putn("[storetest] install ms=", (int)inst_ms, ok ? " ok" : " FAILED");
    put("[storetest] install line: "); put(ip.line); put("\r\n");
    if (!ok) { put("[storetest] install reason: "); put(ip.reason); put("\r\n"); }
    check(ok && ip.state == S_DONE && ip.rc == 0, "install finished (done, rc 0)");
    putn("[storetest] states seen by a poller: downloading=", g_saw_state[S_DOWNLOADING], "");
    putn("[storetest] installing=", g_saw_state[S_INSTALLING], "");
    check(StoreInstalled::PkgInstalled(StoreInstalled::W_LINUX, StoreInstalled::D_ALPINE, pkg), "the package shows as installed");
    StoreInstalled::Entry app;
    int ai = StoreInstalled::FindByPkg(StoreInstalled::W_LINUX, StoreInstalled::D_ALPINE, pkg, &app);
    if (ai >= 0) { put("[storetest] app: id="); put(app.id); put(" name="); put(app.name); put(" exec="); put(app.exec); put("\r\n"); }
    check(ai >= 0 && (app.flags & StoreInstalled::F_HAS_DESKTOP), "its window app appears in the installed list");
    check(ai >= 0 && StoreInstalled::IsInstalled(app.id, app.desktop_id, StoreInstalled::D_ALPINE, pkg), "the Store's matching says installed (by id)");
    char pinned_exec[160]; pinned_exec[0] = 0;
    for (int i = 0; i < StoreInstalled::Count(); i++) {
        StoreInstalled::Entry e; StoreInstalled::Get(i, &e);
        if (e.where == StoreInstalled::W_LINUX && eq(e.pkg, pkg) && (e.flags & StoreInstalled::F_PINNED)) { int k = 0; while (e.exec[3 + k] && k < 159) { pinned_exec[k] = e.exec[3 + k]; k++; } pinned_exec[k] = 0; put("[storetest] pinned in the dock: "); put(e.name); put("\r\n"); break; }
    }
    check(pinned_exec[0] && InDock(pinned_exec), "its main app was added to the dock");
    // updates
    uint32_t t3 = Timer::GetRealMs();
    Upgradable up_list[8];
    int nu = CheckUpdates(up_list, 8);
    putn("[storetest] updates check ms=", (int)(Timer::GetRealMs() - t3), "");
    putn("[storetest] updates available=", nu, "");
    check(nu >= 0, "the upgradable list could be read");
    // remove
    uint32_t t4 = Timer::GetRealMs();
    Progress rp; bool rok = Remove(pkg, &rp);
    putn("[storetest] remove ms=", (int)(Timer::GetRealMs() - t4), rok ? " ok" : " FAILED");
    check(rok && rp.state == S_DONE, "remove finished");
    check(!StoreInstalled::PkgInstalled(StoreInstalled::W_LINUX, StoreInstalled::D_ALPINE, pkg), "the package is gone from the installed list");
    check(StoreInstalled::FindByPkg(StoreInstalled::W_LINUX, StoreInstalled::D_ALPINE, pkg) < 0, "its app is gone too");
    check(pinned_exec[0] && !InDock(pinned_exec), "and off the dock");
    putn("[storetest] vm round trip total ms=", (int)(Timer::GetRealMs() - t0), "");
    return true;
}
}  // namespace

void BootTest(const char* what) {
    if (!what || !what[0]) return;
    int i = 0; while (what[i] && i < 15) { g_what[i] = what[i]; i++; } g_what[i] = 0;
    g_pending = true;
}
void SetTestPackage(const char* p) { int i = 0; while (p && p[i] && i < 63) { g_pkg[i] = p[i]; i++; } g_pkg[i] = 0; }
bool BootTestPending() {   // only its own values: native/catalog have their own runners
    return g_pending && (eq(g_what, "inst") || eq(g_what, "installed") || eq(g_what, "vm") || eq(g_what, "all"));
}

void BootTestEntry() {
    Scheduler::SleepMs(4000);                      // the desktop and the service cpus settle
    bool unit = eq(g_what, "inst") || eq(g_what, "installed") || eq(g_what, "all");
    bool vm = eq(g_what, "vm") || eq(g_what, "installed") || eq(g_what, "all");
    bool all = true;
    if (unit) { bool ok = StoreInstalled::SelfTest(); put(ok ? "[storetest] inst PASS\r\n" : "[storetest] inst FAIL\r\n"); all = all && ok; }
    if (vm) {
        fails = 0;
        bool ran = vm_round_trip();
        bool ok = ran && fails == 0;
        put(ok ? "[storetest] vm PASS\r\n" : "[storetest] vm FAIL\r\n");
        all = all && ok;
    }
    if (eq(g_what, "installed") || eq(g_what, "all")) put(all ? "[storetest] installed PASS\r\n" : "[storetest] installed FAIL\r\n");
    put("[storetest] DONE\r\n");
    for (;;) Scheduler::SleepMs(5000);
}

}  // namespace StoreVm
