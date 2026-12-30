// kurono.privacytest=1: the camera and microphone rules, checked with real
// programs. wants a microphone (qemu hda-duplex) and prints one line per case,
// then ALL PASS or FAILED.
#include "privacy.h"
#include "mic_privacy.h"
#include "video_dev.h"
#include "../drivers/pulse_server.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../proc/scheduler.h"
#include "../security/admin.h"
#include "../userprogs/embedded_userprogs.h"

namespace {

using namespace Privacy;

bool g_all = true;
bool eq(const char* a, const char* b) { while (*a && *a == *b) a++, b++; return *a == *b; }

void report(const char* what, bool ok) {
    if (!ok) g_all = false;
    SerialLogger::Log("[privacytest] "); SerialLogger::Log(what);
    SerialLogger::Log(ok ? ": PASS\r\n" : ": FAIL\r\n");
}

template <class F> bool until(int ms, F f) {
    for (; ms > 0; ms -= 10) { if (f()) return true; Scheduler::SleepMs(10); }
    return f();
}

struct Prog {
    DetachedHandle h;
    bool on = false;
    bool start(const char* path, const char* a1, const char* a2 = nullptr, const char* a3 = nullptr) {
        Process* p = ElfLoader::LoadELF64FromVFS(path, "mictest");
        const char* av[] = { "mictest", a1, a2, a3, nullptr };
        const char* envp[] = { "PATH=/system/bin", "HOME=/home/user", nullptr };
        on = p && Userspace::SpawnDetached(p, av, envp, 1000, 1000, &h) >= 0;
        return on;
    }
    bool ended(int ms) { return until(ms, [&] { return !Userspace::DetachedAlive(h); }); }
    void stop() {
        if (!on) return;
        on = false;
        if (Userspace::DetachedAlive(h)) Scheduler::KillProcessGroupAsync(h.kpid, nullptr);
        ended(3000);
        Userspace::ReapDetached(h);
    }
};

Store& mic() { return MicPrivacy::Answers(); }
bool asked(Question* q, int ms = 6000) { return until(ms, [&] { return mic().Get(q); }); }
bool result_has(const char* file, const char* want) {
    char b[160];
    int n = KVFS::ReadFile(file, b, sizeof(b) - 1);
    if (n <= 0) return false;
    b[n] = 0;
    for (const char* s = b; *s; s++) { int i = 0; while (want[i] && s[i] == want[i]) i++; if (!want[i]) return true; }
    return false;
}
int verdict_of(const char* path) {
    char p[PATH]; int v = 0;
    for (int i = 0; mic().At(i, p, sizeof(p), &v); i++) if (eq(p, path)) return v;
    return 0;
}

const char* const PROG = "/usr/bin/mictest";
const char* const CONF = "/etc/kurono/privacytest.conf";

Verdict conf_says(const char* text, const char* prog) {
    static Store t(CONF, "privacytest");
    memset((void*)&t, 0, sizeof(t));
    t.conf = CONF; t.name = "privacytest";
    KVFS::Mkdirs("/system/etc/kurono", 0755);
    KVFS::WriteString(CONF, text);
    static Who w;
    memset(&w, 0, sizeof(w));
    w.can_always = true;
    RealFile(prog, w.prog); RealFile(prog, w.root);
    return t.Check(w);
}

void test_conf() {
    char p[PATH], text[1200];
    RealFile(PROG, p);
    auto build = [&](const char* a, const char* b, const char* c, const char* d) {
        char* o = text;
        const char* part[] = { a, b, c, d };
        for (const char* s : part) while (*s) *o++ = *s++;
        *o = 0;
        return (const char*)text;
    };
    report("conf: a saved yes is read", conf_says("enabled=1\nallow /usr/bin/mictest\t/usr/bin/mictest\n", p) == ALLOW);
    char bad[700]; int n = 0;
    for (const char* s = "enabled=1\n\x01\x02junk\nallow relative\nallow\ndeny\n"; *s; s++) bad[n++] = *s;
    for (int i = 0; i < 500; i++) bad[n++] = 'x';
    for (const char* s = "\nallow /usr/bin/mictest\t/usr/bin/mictest\n"; *s; s++) bad[n++] = *s;
    bad[n] = 0;
    report("conf: bad lines, then a no after a yes", conf_says(build(bad, "deny ", PROG, "\n"), p) == DENY);
    report("conf: bad lines, then a no cut off at the end", conf_says(build(bad, "deny ", PROG, ""), p) == DENY);
    report("conf: a yes cut off at the end does not count", conf_says("enabled=1\nallow /usr/bin/mictest", p) == ASK);
    KVFS::WriteString("/home/user/privt", "x");
    report("conf: a saved yes for /home does not count",
           conf_says("enabled=1\nallow /home/user/privt\t/home/user/privt\n", "/home/user/privt") == ASK);
    report("camera: no always for /home", !VideoDev::SetAppVerdict("/home/user/privt", 1));
    static Store t(CONF, "privacytest");
    memset((void*)&t, 0, sizeof(t));
    t.conf = CONF; t.name = "privacytest";
    KVFS::WriteString(CONF, "enabled=1\n");
    char name[] = "/home/user/deny00";
    for (int i = 0; i < 30; i++) { name[15] = (char)('0' + i / 10); name[16] = (char)('0' + i % 10); t.SetApp(name, -1, false); }
    static Who w;
    memset(&w, 0, sizeof(w));
    RealFile(name, w.prog); RealFile(name, w.root);
    report("a full table still takes a new no", t.Check(w) == DENY);
    KVFS::Unlink(CONF);
}

// a program in the user's folder, whatever its path looks like: shown with its
// own path, no "always", and asked again the next time
void test_name(const char* what, const char* path, bool link) {
    char real[PATH];
    if (link) { int i = 0; for (; path[i]; i++) real[i] = path[i]; real[i] = 0; }
    else AdminGate::CanonicalPath(path, real, PATH);
    const int before = mic().Count();
    Question q;
    Prog a;
    bool ok = a.start(path, "rec", "300", "/home/user/pt_name") && asked(&q);
    ok = ok && eq(q.who.prog, real) && !q.who.can_always;
    if (ok) mic().Answer(q.id, ALWAYS);
    a.ended(5000); a.stop();
    ok = ok && mic().Count() == before;
    Prog b;
    ok = b.start(path, "rec", "300", "/home/user/pt_name") && asked(&q) && ok;
    mic().Cancel(0);
    b.stop();
    report(what, ok);
}

void test_two() {
    Question q;
    Prog a, b, c;
    bool ok = a.start("/home/user/pt_a", "rec", "9000", "/home/user/pt_ra") && asked(&q);
    if (ok) mic().Answer(q.id, ONCE);
    ok = ok && until(3000, [] { return MicPrivacy::InUse(); });
    // the same file started a second time has to ask for itself
    KVFS::Unlink("/home/user/pt_rb"); KVFS::Unlink("/home/user/pt_rc");
    bool own = b.start("/home/user/pt_a", "rec", "600", "/home/user/pt_rb") && asked(&q);
    if (own) mic().Answer(q.id, ONCE);
    own = b.ended(6000) && own && result_has("/home/user/pt_rb", "killed=0");
    report("a second copy asks and gets its own yes", ok && own);
    bool no = c.start("/home/user/pt_a", "rec", "600", "/home/user/pt_rc") && asked(&q);
    if (no) mic().Answer(q.id, NOT_NOW);
    no = c.ended(6000) && no && result_has("/home/user/pt_rc", "error=1");
    bool still = a.ended(12000) && result_has("/home/user/pt_ra", "killed=0");
    report("a no to the second copy leaves the first alone", no && still);
    a.stop(); b.stop(); c.stop();
}

void test_asker_ends() {
    Question q;
    Prog a;
    bool ok = a.start("/home/user/pt_b", "rec", "300", "/home/user/pt_rd") && asked(&q);
    if (ok) Scheduler::KillProcessGroupAsync(a.h.kpid, nullptr);
    ok = ok && until(1500, [] { return !mic().Asking(); });
    a.stop();
    ok = ok && !mic().Answer(q.id, ONCE);
    Prog b;
    ok = b.start("/home/user/pt_b", "rec", "300", "/home/user/pt_rd") && asked(&q) && ok;   // the next one is not stuck behind it
    mic().Cancel(0);
    b.stop();
    report("the question goes when the asking program ends", ok);
}

// a client that never reads is dropped; the one recording beside it goes on
void test_noread() {
    Question q;
    Prog a, b;
    bool ok = a.start("/home/user/pt_a", "rec", "3000", "/home/user/pt_re") && asked(&q);
    if (ok) mic().Answer(q.id, ONCE);
    ok = ok && until(3000, [] { return MicPrivacy::InUse(); });
    const int before = PulseServer::ClientCount();
    for (int i = 0; i < 5 && ok; i++) { ok = b.start(PROG, "noread") && b.ended(4000); b.stop(); }
    ok = ok && until(1000, [&] { return PulseServer::ClientCount() == before; }) && PulseServer::StreamCount() == 1;
    ok = a.ended(8000) && ok && result_has("/home/user/pt_re", "killed=0");
    a.stop();
    report("a client that never reads hurts nobody", ok);
}

// a process in the leader's group but not of its address space has its own tree, even
// when the process that started it has ended and been reaped: it asks by itself.
void test_grp_foreign() {
    const char* res = "/home/user/pt_gf";
    KVFS::Unlink(res);
    Question q, q2;
    Prog a;
    bool ok = a.start(PROG, "grp_foreign", res) && asked(&q);
    const uint32_t first = ok ? q.id : 0;
    if (ok) ok = mic().Answer(first, ONCE);
    bool second = false;
    if (ok) {
        for (int i = 0; i < 700 && !second; i++) {
            if (asked(&q2, 10) && q2.id && q2.id != first) { second = true; break; }
            if (result_has(res, "child=1")) break;
        }
    }
    if (second) mic().Answer(q2.id, NOT_NOW);
    bool got_error = false;
    for (int i = 0; i < 300 && !got_error; i++) { got_error = result_has(res, "child=1 error="); if (!got_error) Scheduler::SleepMs(10); }
    a.ended(8000);
    a.stop();
    report("a process in the group with an ended parent is asked", ok && second && got_error);
}

// what a program can do through the settings socket without an administrator
void test_settings() {
    Prog a;
    MicPrivacy::SetEnabled(true);
    bool ok = a.start(PROG, "kss_off") && a.ended(8000) && until(500, [] { return !MicPrivacy::Enabled(); });
    a.stop();
    report("settings: off arrives behind a flood", ok);
    Prog b;
    ok = b.start(PROG, "kss_on");
    for (int i = 0; i < 300 && ok; i++) { if (MicPrivacy::Enabled()) ok = false; Scheduler::SleepMs(10); }
    b.stop();
    report("settings: a flood of on stays off", ok && !MicPrivacy::Enabled());
    MicPrivacy::SetEnabled(true);
    char p[PATH]; RealFile("/usr/bin/nltest", p);
    mic().SetApp(p, -1, true);
    Prog c;
    ok = verdict_of(p) < 0 && c.start(PROG, "kss_forget", "/usr/bin/nltest");
    for (int i = 0; i < 200 && ok; i++) { if (verdict_of(p) >= 0) ok = false; Scheduler::SleepMs(10); }
    c.stop();
    report("settings: a program cannot remove a no", ok);
    mic().SetApp(p, 0, true);
}

[[noreturn]] void runner() {
    Scheduler::SleepMs(4000);
    const uint8_t* d = EmbeddedUserprogs::MicTestData();
    const uint32_t n = EmbeddedUserprogs::MicTestSize();
    const char* odd = "/home/user/a (/usr/bin/firefox)";
    KVFS::Mkdirs("/home/user/a (/usr/bin", 0755);
    const char* copies[] = { odd, "/home/user/pt_a", "/home/user/pt_b" };
    for (const char* f : copies) { KVFS::WriteFile(f, d, n); KVFS::Chmod(f, 0755); }
    KVFS::Unlink("/home/user/pt_link");
    KVFS::Symlink("/home/user/pt_link", PROG);
    test_conf();
    test_name("a folder name made to look like a system path", odd, false);
    test_name("a link to a system program", "/home/user/pt_link", true);
    test_two();
    test_grp_foreign();
    test_asker_ends();
    test_noread();
    test_settings();
    SerialLogger::Log(g_all ? "[privacytest] ALL PASS\r\n" : "[privacytest] FAILED\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace

void Privacy::TestStart() {
    if (!EmbeddedUserprogs::HasMicTest()) { SerialLogger::Log("[privacytest] no mictest program, FAILED\r\n"); return; }
    Scheduler::SpawnKernelProcess("privacytest", runner, PRIO_NORMAL, 64, 48 * 1024);
}
