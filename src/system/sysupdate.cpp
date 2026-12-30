// sysupdate: see sysupdate.h.
#include "sysupdate.h"
#include "update_set.h"
#include "bootcfg.h"
#include "power.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../fs/datafs.h"
#include "../hal/hal.h"
#include "../kernel/pmm.h"
#include "../packages/kpkg_repo.h"
#include "../proc/scheduler.h"
#include "../security/kcrypto.h"

namespace SysUpdate {
namespace {

Status g_st;
volatile int g_busy = 0;
char g_slot[32];
char g_test[16];
int  g_pause = 0;
bool g_broken = false;
Op   g_op;

void cpy(char* d, const char* s, int cap) { int i = 0; while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; } d[i] = 0; }
void app(char* d, const char* s, int cap) { int n = 0; while (d[n]) n++; cpy(d + n, s, cap - n); }
void num(char* d, uint64_t v, int cap) {
    char t[24]; int n = 23; t[n] = 0;
    do { t[--n] = (char)('0' + v % 10); v /= 10; } while (v);
    app(d, t + n, cap);
}

void say(const char* a, const char* b = nullptr) {
    cpy(g_st.msg, a, sizeof(g_st.msg));
    if (b) app(g_st.msg, b, sizeof(g_st.msg));
    SerialLogger::Log("[sysupdate] "); SerialLogger::Log(g_st.msg); SerialLogger::Log("\r\n");
}

void step(int n) {
    SerialLogger::Log("[sysupdate] step "); SerialLogger::LogDec(n); SerialLogger::Log(" done\r\n");
    if (g_pause == n) {
        SerialLogger::Log("[sysupdate] paused for a power cut\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
}

// one buffer of whole MiB from the pmm, freed with the scope.
struct Buf {
    uint8_t* p; uint64_t cap;
    explicit Buf(uint64_t n) : cap((n + 0xFFFFFull) & ~0xFFFFFull) { p = (uint8_t*)PMM::AllocBytes(cap); }
    ~Buf() { if (p) PMM::FreeBytes(p, cap); }
};

bool sha_is(const uint8_t* p, uint32_t n, const uint8_t want[32]) {
    uint8_t got[32];
    KCrypto::Sha256Once(p, n, got);
    for (int i = 0; i < 32; i++) if (got[i] != want[i]) return false;
    return true;
}

// a small text file of the KURONO root, NUL terminated. bytes read, 0 none.
uint32_t read_text(const char* n83, char* out, uint32_t cap) {
    uint64_t sz = 0;
    out[0] = 0;
    if (DiskLog::StatRootFile(n83, &sz) != 0 || !sz || sz >= cap) return 0;
    Buf b(sz + 1);
    if (!b.p || DiskLog::ReadRootFile(n83, b.p, b.cap, nullptr) != 0) return 0;
    for (uint32_t i = 0; i < sz; i++) out[i] = (char)b.p[i];
    out[sz] = 0;
    return (uint32_t)sz;
}

bool write_text(const char* n83, const char* s, uint32_t n) {
    int rc = DiskLog::RemoveRootFile(n83);
    if (rc != 0 && rc != 2) return false;
    return DiskLog::WriteRootFile(n83, s, n) == 0;
}

int running_set() { return UpdSet::SetOfSlot(g_slot); }
const char* kset_name(int set) { return set == 1 ? "KSET1   TXT" : "KSET2   TXT"; }
const uint32_t LIST_CAP = 16384;
char g_list[LIST_CAP];
char g_run_list[LIST_CAP];   // apart: g_list is written to disk as the new set's list
UpdSet::Manifest g_man, g_run;

// the manifest the running set came with (set 0: none).
bool running_manifest() {
    int set = running_set();
    const char* err;
    uint32_t n = set ? read_text(kset_name(set), g_run_list, LIST_CAP) : 0;
    return n && UpdSet::Parse(g_run_list, n, &g_run, &err);
}
uint32_t running_serial() { return running_manifest() ? g_run.serial : 0; }

uint32_t highest_serial() {
    char t[32];
    read_text("KUPSER  TXT", t, sizeof(t));
    uint32_t v = 0;
    for (int i = 0; t[i] >= '0' && t[i] <= '9'; i++) v = v * 10 + (uint32_t)(t[i] - '0');
    return v;
}

// fetch the signed list into g_list and g_man.
bool get_list(uint32_t* len) {
    char why[120] = "", sig[256];
    uint32_t n = 0, sn = 0;
    if (!KpkgRepo::Fetch("/system/update.txt", (uint8_t*)g_list, LIST_CAP, &n, why, sizeof(why)) ||
        !KpkgRepo::Fetch("/system/update.txt.sig", (uint8_t*)sig, sizeof(sig) - 1, &sn, why, sizeof(why))) {
        say("could not ask for updates: ", why);
        return false;
    }
    if (!KpkgRepo::VerifyDetached((const uint8_t*)g_list, n, sig, (int)sn)) { say("refused: the update list is not signed by us"); return false; }
    const char* err = "";
    if (!UpdSet::Parse(g_list, n, &g_man, &err)) { say("refused: ", err); return false; }
    *len = n;
    return true;
}

bool fetch_file(const UpdSet::File& f, uint8_t* dst, uint64_t total_before, uint64_t total) {
    char path[96] = "/system/", why[120] = "";
    num(path, g_man.serial, sizeof(path));
    app(path, "/", sizeof(path));
    app(path, f.name, sizeof(path));
    const uint32_t CHUNK = 4u << 20;
    for (uint32_t off = 0; off < f.size; ) {
        uint32_t want = f.size - off < CHUNK ? f.size - off : CHUNK;
        bool ok = false;
        for (int t = 0; t < 3 && !ok; t++) ok = KpkgRepo::FetchRange(path, off, want, dst + off, why, sizeof(why));
        if (!ok) { say("download failed: ", why); return false; }
        off += want;
        g_st.pct = (int)((total_before + off) * 100 / (total ? total : 1));
    }
    if (!sha_is(dst, f.size, f.sha)) { say("refused: a download does not match the signed list: ", f.name); return false; }
    return true;
}

// write under `n83` and read it back.
bool put_file(const char* n83, const uint8_t* data, const UpdSet::File& f) {
    int rc = DiskLog::WriteRootFile(n83, data, f.size);
    if (rc != 0) { say("writing failed: ", DiskLog::RootFileMsg(rc)); return false; }
    Buf back(f.size);
    uint64_t have = 0;
    if (!back.p || DiskLog::StatRootFile(n83, &have) != 0 || have != f.size ||
        DiskLog::ReadRootFile(n83, back.p, back.cap, nullptr) != 0 || !sha_is(back.p, f.size, f.sha)) {
        say("a written file does not read back the same: ", f.name);
        return false;
    }
    return true;
}

// everything the target set owns on disk goes.
bool clear_set(const char* slot83, int set) {
    int rc = DiskLog::RemoveRootFile(slot83);
    if (rc != 0 && rc != 2) return false;
    static const char* const ext[] = { "EL", "SO", "TA", "DA", "BI", "BG" };
    for (const char* e : ext) {
        char e3[4] = { e[0], e[1], (char)('0' + set), 0 };
        static char names[UpdSet::MAX_FILES][12];
        static uint32_t sizes[UpdSet::MAX_FILES];
        int n = DiskLog::ListRootFiles(e3, names, sizes, UpdSet::MAX_FILES);
        for (int i = 0; i < n; i++)
            if (UpdSet::IsSetName(names[i], set) && DiskLog::RemoveRootFile(names[i]) != 0) return false;
    }
    rc = DiskLog::RemoveRootFile(kset_name(set));
    return rc == 0 || rc == 2;
}

// can this boot change the slots at all? fills s.
bool slots_ready(BootCfg::State* s) {
    if (!g_slot[0]) { say("updates need the Kurono boot loader (this start did not come from it)"); return false; }
    if (!BootCfg::Read(s)) { say("updates need KBOOT.CFG on the KURONO partition"); return false; }
    if (s->trial[0] && UpdSet::eq(g_slot, s->trial)) { say("this version is still being tried: wait a minute"); return false; }
    return true;
}

void do_check() {
    uint32_t n;
    g_st.available = false;
    if (!get_list(&n)) return;
    const char* no = UpdSet::Refuse(g_man.serial, running_serial(), highest_serial());
    if (no) { say(no); return; }
    g_st.available = true;
    say("an update is ready: ", g_man.version);
}

const char STAGE_LOADER[] = "KSLOTN  EFI";

// the names of the new set's files, staged and final.
void set_names(const UpdSet::File& f, int set, char staged[12], char final_[12], const char* slot83) {
    if (UpdSet::eq(f.name, "KURONO.EFI")) { cpy(staged, STAGE_LOADER, 12); cpy(final_, slot83, 12); return; }
    UpdSet::StageName(f.name83, staged);
    UpdSet::AltName(f.name83, set, final_);
}

// download (or copy) every file under its staged name and read it back. nothing the
// loader or a kernel reads is touched here.
bool stage_all(int set, const char* slot83) {
    uint64_t total = 0, done = 0;
    for (int i = 0; i < g_man.count; i++) total += g_man.f[i].size;
    uint64_t fr = 0, cap = 0;
    if (DiskLog::RootSpace(&fr, &cap) && fr < total + (64ull << 20)) {
        char m[64] = "";
        num(m, (total + (64ull << 20) - fr) >> 20, sizeof(m));
        say("not enough room on the KURONO partition, MB missing: ", m);
        return false;
    }
    for (int i = 0; i < g_man.count; i++) {
        const UpdSet::File& f = g_man.f[i];
        bool loader = UpdSet::eq(f.name, "KURONO.EFI");
        char to[12], last[12];
        set_names(f, set, to, last, slot83);
        Buf b(f.size);
        if (!b.p) { say("not enough memory"); return false; }
        // a file the running set has already is copied, not downloaded again.
        uint64_t have = 0;
        bool local = !loader && DiskLog::StatRootFile(f.name83, &have) == 0 && have == f.size &&
                     DiskLog::ReadRootFile(f.name83, b.p, b.cap, nullptr) == 0 && sha_is(b.p, f.size, f.sha);
        say(local ? "copying " : "downloading ", f.name);
        if (!local && !fetch_file(f, b.p, done, total)) return false;
        if (loader && (f.size < 0x200 || b.p[0] != 'M' || b.p[1] != 'Z')) { say("refused: KURONO.EFI is not an EFI program"); return false; }
        if (!put_file(to, b.p, f)) return false;
        done += f.size;
        g_st.pct = (int)(done * 100 / total);
        if (i == 0) step(3);
    }
    return true;
}

void do_install() {
    BootCfg::State s;
    uint32_t list_len = 0;
    if (!slots_ready(&s) || !get_list(&list_len)) return;
    const char* no = UpdSet::Refuse(g_man.serial, running_serial(), highest_serial());
    if (no) { say(no); return; }
    const char* slot = UpdSet::TargetSlot(s.current);
    int set = UpdSet::SetOfSlot(slot);
    if (set == running_set()) { say("restart first: the running version is not the default one"); return; }
    char slot83[12];
    UpdSet::To83(slot, 10, slot83);
    step(1);
    if (!clear_set(STAGE_LOADER, UpdSet::STAGE_SET)) { say("left over files of an earlier try could not be removed"); return; }
    step(2);
    // the previous version stays untouched until every new file is here and checked.
    if (!stage_all(set, slot83)) { clear_set(STAGE_LOADER, UpdSet::STAGE_SET); return; }
    step(4);

    // no pointer may name the slot while its files change.
    if (!BootCfg::Update([](BootCfg::State& st, void* c) {
            const char* sl = (const char*)c;
            // the slot is about to be overwritten: the set as installed is still whole, so
            // there is always something to go back to.
            if (UpdSet::eq(st.previous, sl)) cpy(st.previous, "EMBEDDED", 32);
            if (UpdSet::eq(st.trial, sl)) { st.trial[0] = 0; st.trial_tries = 0; }
        }, (void*)slot)) { say("KBOOT.CFG could not be written"); return; }
    g_st.restart_needed = false;
    if (!clear_set(slot83, set)) { say("old files of the other slot could not be removed"); return; }
    step(5);
    for (int i = 0; i < g_man.count; i++) {
        char from[12], to[12];
        set_names(g_man.f[i], set, from, to, slot83);
        int rc = DiskLog::RenameRootFile(from, to);
        if (rc != 0) { say("a new file could not be put in place: ", DiskLog::RootFileMsg(rc)); return; }
    }
    char ser[24] = "";
    num(ser, g_man.serial, sizeof(ser));
    int n = 0; while (ser[n]) n++;
    if (!write_text(kset_name(set), g_list, list_len) || !write_text("KUPSER  TXT", ser, (uint32_t)n)) {
        say("could not record the version");
        return;
    }
    DiskLog::Flush();
    step(6);
    DiskLog::PrepareTrialLog();
    if (!BootCfg::SetTrial(slot, 1)) { say("KBOOT.CFG could not be written"); return; }
    g_st.available = false;
    g_st.restart_needed = true;
    say("installed, restart to use version ", g_man.version);
    step(7);
}

bool slot_present(const char* slot) {
    if (!slot[0]) return false;
    if (UpdSet::eq(slot, "EMBEDDED")) return true;
    char n83[12];
    int len = 0; while (slot[len]) len++;
    uint64_t sz = 0;
    return UpdSet::To83(slot, len, n83) && DiskLog::StatRootFile(n83, &sz) == 0 && sz > 0;
}

void do_back() {
    BootCfg::State s;
    if (!slots_ready(&s)) return;
    if (!slot_present(s.previous)) { say("there is no previous version to go back to"); return; }
    if (!BootCfg::Update([](BootCfg::State& st, void*) {
            char was[32];
            cpy(was, st.current[0] ? st.current : "EMBEDDED", 32);
            cpy(st.current, st.previous, 32);
            cpy(st.previous, was, 32);
            st.trial[0] = 0;
            st.trial_tries = 0;
        }, nullptr)) { say("KBOOT.CFG could not be written"); return; }
    g_st.restart_needed = true;
    say("the previous version starts after a restart");
}

void run_op(Op op) {
    g_st.pct = 0;
    if (op == OP_CHECK) do_check();
    else if (op == OP_INSTALL) do_install();
    else do_back();
}

void worker() {
    run_op(g_op);
    g_st.busy = false;
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    // the update check worker exits here, so repeated checks do not pile up behind a sleeping
    // one.
    Scheduler::Exit();
}

void broken_entry() {
    Scheduler::SleepMs(20000);
    SerialLogger::Log("[sysupdate] test: this set never reaches its desktop, restarting\r\n");
    HAL::Reboot();
}

// kurono.sysupdate.run=dltest: fetch /system/dl.bin again and again through the update's own
// path. the server's file is word i = i * DL_MUL, so a wrong word tells where its bytes came
// from. tools/update/dl_test.sh serves it.
const uint32_t DL_MUL = 0x9E3779B1u, DL_INV = 0x0144CBC9u, DL_BYTES = 64u << 20, DL_ROUNDS = 20;

void dl_report(const uint8_t* p) {
    const uint32_t* w = (const uint32_t*)p;
    int runs = 0;
    for (uint32_t i = 0; i < DL_BYTES / 4 && runs < 8; i++) {
        if (w[i] == i * DL_MUL) continue;
        uint32_t j = i;
        while (j < DL_BYTES / 4 && w[j] != j * DL_MUL) j++;
        uint32_t off = i * 4, len = (j - i) * 4;
        // where do the wrong bytes come from? try the four byte alignments: a word of the file
        // followed by the next one. the source offset is a multiple of 4 minus k.
        long from = -1;
        for (uint32_t k = 0; k < 4 && from < 0 && off + 64 + k + 8 < DL_BYTES; k++) {
            uint32_t a, b;
            __builtin_memcpy(&a, p + off + 64 + k, 4);
            __builtin_memcpy(&b, p + off + 68 + k, 4);
            if (b - a == DL_MUL && a * DL_INV < DL_BYTES / 4) from = (long)(a * DL_INV) * 4 - (long)k - 64;
        }
        SerialLogger::Log("[dltest]   diff off="); SerialLogger::LogDec((int)off);
        SerialLogger::Log(" len="); SerialLogger::LogDec((int)len);
        SerialLogger::Log(" off%4096="); SerialLogger::LogDec((int)(off % 4096));
        SerialLogger::Log(" off%4M="); SerialLogger::LogDec((int)(off % (4u << 20)));
        if (w[i] == 0 && i) SerialLogger::Log(" zeros");
        else if (w[i] == 0xAAAAAAAAu) SerialLogger::Log(" never-written");
        else if (from >= 0) { SerialLogger::Log(" holds-bytes-of="); SerialLogger::LogDec((int)from); SerialLogger::Log(" shift="); SerialLogger::LogDec((int)(from - (long)off)); }
        else SerialLogger::Log(" unrelated");
        SerialLogger::Log("\r\n");
        runs++;
        i = j;
    }
}

void dl_test() {
    Buf b(DL_BYTES);
    if (!b.p) { say("dltest: no memory"); return; }
    int bad = 0, failed = 0;
    for (uint32_t r = 0; r < DL_ROUNDS; r++) {
        for (uint32_t i = 0; i < DL_BYTES; i++) b.p[i] = 0xAA;
        char why[120] = "";
        bool ok = true;
        for (uint32_t off = 0; off < DL_BYTES && ok; off += 4u << 20) {
            ok = false;
            for (int t = 0; t < 3 && !ok; t++) ok = KpkgRepo::FetchRange("/system/dl.bin", off, 4u << 20, b.p + off, why, sizeof(why));
        }
        const uint32_t* w = (const uint32_t*)b.p;
        uint32_t wrong = 0;
        for (uint32_t i = 0; i < DL_BYTES / 4; i++) if (w[i] != i * DL_MUL) wrong++;
        SerialLogger::Log("[dltest] round "); SerialLogger::LogDec((int)r);
        if (!ok) { SerialLogger::Log(" FETCH-FAILED "); SerialLogger::Log(why); failed++; }
        else if (wrong) { SerialLogger::Log(" BAD words="); SerialLogger::LogDec((int)wrong); bad++; }
        else SerialLogger::Log(" ok");
        SerialLogger::Log("\r\n");
        if (ok && wrong) dl_report(b.p);
    }
    SerialLogger::Log(bad || failed ? "[dltest] FAIL" : "[dltest] PASS 20/20");
    SerialLogger::Log(" [dltest] done bad="); SerialLogger::LogDec(bad);
    SerialLogger::Log(" failed="); SerialLogger::LogDec(failed); SerialLogger::Log("\r\n");
}

void test_entry() {
    Scheduler::SleepMs(15000);   // network and desktop first
    Op op = UpdSet::eq(g_test, "check") ? OP_CHECK : UpdSet::eq(g_test, "back") ? OP_BACK : OP_INSTALL;
    // a user restarting before the desktop counts, again and again (the flag stays): none of
    // these starts may end in recovery.
    if (UpdSet::eq(g_test, "restart")) {
        SerialLogger::Log("[sysupdate] test restart\r\n");
        PowerManager::Request(PowerManager::ACTION_RESTART, "test");
        for (;;) Scheduler::SleepMs(600000);
    }
    if (UpdSet::eq(g_test, "dltest")) { dl_test(); for (;;) Scheduler::SleepMs(600000); }
    Run(op);
    SerialLogger::Log("[sysupdate] test op finished\r\n");
    if (op != OP_CHECK && g_st.restart_needed) Restart();
    for (;;) Scheduler::SleepMs(600000);
}

}  // namespace

void SetBootSlot(const char* slot) {
    cpy(g_slot, slot, sizeof(g_slot));
    DiskLog::SetFileSet(UpdSet::SetOfSlot(g_slot));
}

bool Run(Op op) {
    if (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE)) return false;
    g_st.busy = true;
    run_op(op);
    g_st.busy = false;
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    return true;
}

bool Request(Op op) {
    if (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE)) return false;
    g_st.busy = true;
    g_op = op;
    cpy(g_st.msg, op == OP_BACK ? "going back" : "asking for updates", sizeof(g_st.msg));
    if (!Scheduler::SpawnKernelProcess("sysupdate", worker, PRIO_NORMAL, 16, 128)) {
        g_st.busy = false;
        __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
        return false;
    }
    return true;
}

void GetStatus(Status* out) { *out = g_st; }

void RunningVersion(char* out, int cap) {
    // its own buffers: the ui asks while a worker may be parsing.
    static char list[LIST_CAP];
    static UpdSet::Manifest m;
    static bool done = false;
    static char ver[48];
    if (!done && DiskLog::Ready()) {
        int set = running_set();
        const char* err;
        uint32_t n = set ? read_text(kset_name(set), list, LIST_CAP) : 0;
        cpy(ver, "as installed", sizeof(ver));
        if (n && UpdSet::Parse(list, n, &m, &err)) {
            cpy(ver, m.version, sizeof(ver));
            app(ver, " (serial ", sizeof(ver));
            num(ver, m.serial, sizeof(ver));
            app(ver, ")", sizeof(ver));
        }
        done = true;
    }
    cpy(out, done ? ver : "", cap);
}

bool CanGoBack() {
    // the ui asks twice a second: read KBOOT.CFG at most every 3 s.
    static uint64_t at = 0;
    static bool yes = false;
    uint64_t now = Scheduler::NowMs();
    if (!at || now - at > 3000) {
        BootCfg::State s;
        yes = g_slot[0] && BootCfg::Read(&s) && s.previous[0];
        at = now ? now : 1;
    }
    return yes;
}

void Restart() {
    BootCfg::CleanRestart();
    DataFs::SyncAll();
    DiskLog::Flush();
    HAL::Reboot();
}

int Command(bool back, bool check_only, char* out, int mx) {
    out[0] = 0;
    if (!Run(back ? OP_BACK : check_only ? OP_CHECK : OP_INSTALL)) cpy(out, "an update is running\n", mx);
    else { cpy(out, g_st.msg, mx - 1); app(out, "\n", mx); }
    int n = 0; while (out[n]) n++;
    return n;
}

void SetTestRun(const char* what) { cpy(g_test, what, sizeof(g_test)); }
void SetTestPause(int n) { g_pause = n; }
void SetTestBroken() { g_broken = true; }
void StartTestRun() {
    if (g_broken) Scheduler::SpawnKernelProcess("sysupdbrk", broken_entry, PRIO_NORMAL, 16, 64);
    if (g_test[0]) Scheduler::SpawnKernelProcess("sysupdtest", test_entry, PRIO_NORMAL, 16, 128);
}

}  // namespace SysUpdate

// end of file.
