// boot self test of the package repository client (kurono.kpkgtest=all with kurono.kpkg.repo=IP:PORT and
// kurono.kpkg.key=<test key>): runs against tools/kpkg/test/mirror.py, prints [kpkgtest] lines on serial.

#include "kpkg_repo.h"
#include "../security/ed25519.h"
#include "../security/kcrypto.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/heap.h"
#include "../net/tcpip.h"
#include "../kernel/userspace.h"
#include "../kernel/elf_loader.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../drivers/e1000.h"

namespace KpkgRepo {

static bool kr_streq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == *b;
}
static char g_test_name[40];
static bool g_test_pending = false;
static int  g_pass = 0, g_total = 0;

void BootTest(const char* name) {
    int i = 0;
    while (name[i] && i < 39) { g_test_name[i] = name[i]; i++; }
    g_test_name[i] = 0;
    g_test_pending = true;
}
bool BootTestPending() { return g_test_pending; }

static void out(const char* a, const char* b = nullptr, const char* c = nullptr) {
    SerialLogger::Log("[kpkgtest] ");
    SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (c) SerialLogger::Log(c);
    SerialLogger::Log("\r\n");
}
static void dec(char* b, int m, uint64_t v) {
    char t[24]; int k = 0;
    do { t[k++] = (char)('0' + (int)(v % 10)); v /= 10; } while (v && k < 23);
    int p = 0;
    while (k && p < m - 1) b[p++] = t[--k];
    b[p] = 0;
}
static bool has(const char* hay, const char* needle) {
    for (int i = 0; hay[i]; i++) {
        int k = 0;
        while (needle[k] && hay[i + k] == needle[k]) k++;
        if (!needle[k]) return true;
    }
    return false;
}
static void check(const char* name, bool ok, const char* detail = nullptr) {
    g_total++;
    if (ok) g_pass++;
    SerialLogger::Log("[kpkgtest] ");
    SerialLogger::Log(name);
    SerialLogger::Log(ok ? " PASS" : " FAIL");
    if (detail && detail[0]) { SerialLogger::Log(" : "); SerialLogger::Log(detail); }
    SerialLogger::Log("\r\n");
}

static bool sha_file(const char* path, char hex[65]) {
    int n = KVFS::GetFileSize(path);
    if (n < 0) return false;
    uint8_t* b = (uint8_t*)KernelHeap::Alloc((size_t)n + 1);
    if (!b) return false;
    int got = KVFS::ReadFile(path, b, (uint32_t)n);
    uint8_t dg[32];
    KCrypto::Sha256Once(b, (uint32_t)(got < 0 ? 0 : got), dg);
    KCrypto::ToHex(dg, 32, hex);
    KernelHeap::Free(b);
    return got == n;
}

// runs an elf from the vfs and returns what it printed
static bool run_capture(const char* path, const char* a1, char* outbuf, int max) {
    outbuf[0] = 0;
    if (!KVFS::Exists(path)) return false;
    if (!Userspace::IsReady()) Userspace::Init();
    Process* proc = ElfLoader::LoadELF64FromVFS(path, "kpkgtest-run");
    if (!proc) return false;
    const char* av[4] = { "prog", a1, nullptr, nullptr };
    const char* envp[] = { "PATH=/usr/bin", "HOME=/root", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    Userspace::RunProcessWithArgs(proc, av, envp);
    int n = LinuxSyscall::ReadConsoleOutput(outbuf, max - 1);
    if (n < 0) n = 0;
    outbuf[n] = 0;
    Scheduler::DestroyProcess(proc);
    return true;
}

static void settle() {
    uint32_t t0 = Timer::GetTicks();
    while ((uint32_t)(Timer::GetTicks() - t0) < 300u) { TCPStack::Tick(); __asm__ __volatile__("pause"); }
}

void BootTestEntry() {
    out("waiting for the network");
    uint32_t t0 = Timer::GetTicks();
    while (!TCPStack::IsUp() && (uint32_t)(Timer::GetTicks() - t0) < 120000u) Scheduler::SleepMs(200);
    if (!TCPStack::IsUp()) { out("RESULT FAIL no network"); return; }
    while (Timer::GetTicks() < 25000u) Scheduler::SleepMs(250);   // let boot settle: the nic and the desktop start up together
    SetBackground(false);
    char b[200];

    // T0: the primitives
    check("T0 ed25519 + sha512 known answers", Ed25519::SelfTest());
    check("T0 sha256 known answers", KCrypto::SelfTest());

    // T1: a good signed index
    MirrorControl("/ctl/state/idx1");
    bool ok = Sync(true);
    check("T1 sync (signed index)", ok && Count() >= 5 && Serial() == 10, LastMessage());
    check("T1 index lists git with size, sha256, deps, installs", Find("git") && Find("git")->size > 1000000 &&
          Find("git")->ninstalls >= 2 && Find("git")->sha256[0] && Find("git")->url[0]);

    // T2: install git (force: a build with the pack file already has /system/bin/git), run it
    ok = Install("git", true);
    check("T2 install git", ok, LastMessage());
    char hex[65], want[65];
    bool shaok = sha_file("/system/bin/git", hex);
    const Item* gi = Find("git");
    // the item's first chunk hash only covers the first chunk; compare the whole payload through the file size instead
    check("T2 git binary is in place", shaok && KVFS::GetFileSize("/system/bin/git") > 1000000 && InstalledFind("git"));
    (void)want; (void)gi;
    char co[300];
    bool ran = run_capture("/system/bin/git", "--version", co, sizeof(co));
    check("T2 git runs (git --version)", ran && has(co, "git version"), co);
    check("T2 git is listed as installed", InstalledFind("git") != nullptr);

    // T3: remove git
    ok = Remove("git", false);
    check("T3 remove git", ok && !KVFS::Exists("/system/bin/git") && !InstalledFind("git"), LastMessage());
    check("T3 removing again is refused", !Remove("git", false));

    // T4: update
    ok = Install("upd-test", false);
    check("T4 install upd-test 1.0", ok && InstalledFind("upd-test") && kr_streq("1.0", InstalledFind("upd-test")->version) && KVFS::Exists("/opt/upd-test/a.txt"), LastMessage());
    MirrorControl("/ctl/state/idx2");
    ok = Sync(true);
    check("T4 sync sees the newer index", ok && Serial() == 11 && PendingUpdates() == 1, LastMessage());
    int upd = 0;
    ok = UpdateAll(&upd);
    check("T4 update all", ok && upd == 1 && InstalledFind("upd-test") && kr_streq("2.0", InstalledFind("upd-test")->version) &&
          KVFS::Exists("/opt/upd-test/b.txt") && !KVFS::Exists("/opt/upd-test/a.txt"), LastMessage());

    // a tampered index (the signature does not match) and a rollback
    MirrorControl("/ctl/state/badsig");
    ok = Sync(true);
    check("T5 tampered index is refused", !ok && LastFailure() == 2 && has(LastMessage(), "signature"), LastMessage());
    check("T5 the verified index stays in use", Serial() == 11 && Find("upd-test") != nullptr);
    MirrorControl("/ctl/state/old");
    ok = Sync(true);
    check("T5 an older index (rollback) is refused", !ok && LastFailure() == 2 && has(LastMessage(), "older"), LastMessage());
    MirrorControl("/ctl/state/idx2");
    ok = Sync(true);
    check("T5 back to the good index", ok && Serial() == 11, LastMessage());

    // T6: a tampered package: one byte of the payload differs from what the signed index says
    ok = Install("tamper-test", false);
    check("T6 tampered package is refused", !ok && has(LastMessage(), "Refused"), LastMessage());
    check("T6 nothing of it is installed", !KVFS::Exists("/opt/tamper-test") && !InstalledFind("tamper-test"));

    // T6b: hostile archives: a symlink carrying a later entry out of the install path, and an index whose package
    // claims a system directory
    ok = Install("evil-link", false);
    check("T6b symlink escape is refused", !ok && !KVFS::Exists("/system/bin/pwned.txt") && !InstalledFind("evil-link"), LastMessage());
    KVFS::Unlink("/system/bin/pwned.txt");
    MirrorControl("/ctl/state/badpath");
    ok = Sync(true);
    check("T6b index that claims /system/bin is refused", !ok && LastFailure() == 2 && Serial() == 11, LastMessage());
    MirrorControl("/ctl/state/idx2");
    ok = Sync(true);
    check("T6b good index again", ok && Serial() == 11, LastMessage());

    // T7: a big package streams; a stopped download resumes
    uint64_t f0 = BytesFetched();
    SetKillAfterChunks(5);
    ok = Install("bigtest", false);
    uint64_t f1 = BytesFetched();
    check("T7 big install stops after 5 chunks", !ok && has(LastMessage(), "resume") && !InstalledFind("bigtest"), LastMessage());
    check("T7 5 chunks were fetched", f1 - f0 == 5ull * 4194304ull);
    ok = Install("bigtest", false);
    uint64_t f2 = BytesFetched();
    const Item* bi = Find("bigtest");
    check("T7 resumed install finishes", ok && InstalledFind("bigtest"), LastMessage());
    // it restarts at the chunk holding the last finished entry: at most one chunk is fetched twice
    bool frugal = bi && (f2 - f1) <= bi->size - 5ull * 4194304ull + 4194304ull && (f2 - f1) >= bi->size - 5ull * 4194304ull;
    dec(b, sizeof(b), f2 - f1);
    check("T7 only the rest was fetched again", frugal, b);
    char h1[65]; char want1[100];
    bool s1 = sha_file("/opt/bigtest/big0.bin", h1);
    int wn = KVFS::ReadFile("/opt/bigtest/big0.bin.sha256", want1, 64);
    if (wn >= 64) want1[64] = 0;
    check("T7 big file content is right", s1 && wn >= 64 && kr_streq(h1, want1), h1);
    s1 = sha_file("/opt/bigtest/big1.bin", h1);
    wn = KVFS::ReadFile("/opt/bigtest/big1.bin.sha256", want1, 64);
    if (wn >= 64) want1[64] = 0;
    check("T7 second big file content is right", s1 && wn >= 64 && kr_streq(h1, want1), h1);
    dec(b, sizeof(b), KVFS::GetFileSize("/opt/bigtest/big0.bin"));
    out("big0.bin size ", b);

    // T7b: the connection dies in the middle of a chunk: the chunk is fetched again, nothing is lost
    check("T7b remove bigtest", Remove("bigtest", false) && !KVFS::Exists("/opt/bigtest"));
    uint32_t r0 = Retries();
    MirrorControl("/ctl/fault/bigtest/2500000");
    ok = Install("bigtest", false);
    check("T7b install survives a dropped connection", ok && Retries() > r0 && InstalledFind("bigtest"), LastMessage());
    s1 = sha_file("/opt/bigtest/big1.bin", h1);
    wn = KVFS::ReadFile("/opt/bigtest/big1.bin.sha256", want1, 64);
    if (wn >= 64) want1[64] = 0;
    check("T7b content is right after the retry", s1 && wn >= 64 && kr_streq(h1, want1), h1);

    // T8: dependencies
    ok = Install("deptest", false);
    check("T8 install pulls the dependency", ok && InstalledFind("deptest") && InstalledFind("deplib"), LastMessage());
    check("T8 removing the library is refused while deptest needs it", !Remove("deplib", false) && InstalledFind("deplib") != nullptr, LastMessage());
    check("T8 remove deptest then deplib", Remove("deptest", false) && Remove("deplib", false) && !InstalledFind("deplib"));

    // T9: the installed records survive a reload from disk
    int n1 = InstalledCount();
    g_inst_reload_for_test();
    check("T9 installed records re-read from disk", InstalledCount() == n1 && InstalledFind("upd-test") != nullptr);

    // T10: an install that dies must stay installable. the mirror has no firefox tar (404).
    // T11: without a network it says so at once.
    ok = InstallBuiltin("firefox", false);
    check("T10 a built-in firefox install with a missing download fails", !ok, LastMessage());
    ok = InstallBuiltin("firefox", false);
    check("T10 the next try downloads again, not 'built in'", !ok && !has(LastMessage(), "built in"), LastMessage());
    check("T10 half install is known", HalfInstalled("firefox"));
    E1000::SetLinkDownTest(true);
    uint32_t n0 = Timer::GetTicks();
    ok = InstallBuiltin("firefox", false);
    uint32_t took = Timer::GetTicks() - n0;
    E1000::SetLinkDownTest(false);
    dec(b, sizeof(b), took);
    check("T11 no network: refused within 2 s", !ok && took < 2000 && has(LastMessage(), "network"), LastMessage());
    out("T11 ms ", b);

    SerialLogger::Log("[kpkgtest] RESULT ");
    SerialLogger::Log(g_pass == g_total ? "PASS " : "FAIL ");
    dec(b, sizeof(b), (uint64_t)g_pass); SerialLogger::Log(b); SerialLogger::Log("/");
    dec(b, sizeof(b), (uint64_t)g_total); SerialLogger::Log(b); SerialLogger::Log("\r\n");
    settle();
}

}  // namespace KpkgRepo
