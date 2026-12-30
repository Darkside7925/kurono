// kbackup_test: boot test rig, selected by kurono.backuptest=STEP+STEP. each step logs
// [kbtest] and the run ends ALL PASS or FAILED.
// scan lists targets. put:PATH:TEXT and get:PATH:TEXT test the tree, "-" means absent. save calls
// SaveTree, apps calls RestoreApps, fillmb:PATH:N writes N MB with fresh bytes.
// backup:DEV/N:FLAGS, verify:DEV/N, restore:DEV/N:FLAGS (a ! suffix expects failure), and
// expectfail:backup:... must fail.
// rootsize:NAME83:N, rootempty:NAME83, rootdel:NAME83 and rootfill:NAME83:N:C manage root files.
// dvmount, dvumount, dvput, dvget, dvsize, dvsm, dvcm, dvsym, dvrl, dvdel on an ext4 volume.
// restart and poweroff call PowerManager; sleep:N pauses.
// flags: g guests, l logins, m media, o logs, f format, r replace old, k keep newer,
// p partition guest, s finish setup, c all config, i in place, h allow a shorter backup.
#include "kbackup.h"
#include "power.h"
#include "../drivers/disklog.h"
#include "../drivers/blockdev.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../proc/scheduler.h"

namespace KBackup {

namespace {
char g_spec[512];
bool g_pending = false;

int slen(const char* s) { int n = 0; while (s[n]) n++; return n; }
bool seq(const char* a, const char* b) { for (;; a++, b++) { if (*a != *b) return false; if (!*a) return true; } }
bool sst(const char* s, const char* p) { for (; *p; s++, p++) if (*s != *p) return false; return true; }
void lg(const char* a, const char* b = "", const char* c = "") {
    SerialLogger::Log("[kbtest] "); SerialLogger::Log(a); SerialLogger::Log(b); SerialLogger::Log(c); SerialLogger::Log("\r\n");
}
uint64_t dec(const char* s) { uint64_t v = 0; for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (uint64_t)(*s - '0'); return v; }
// a metadata summary for the dvcm log line.
void sapp_meta(char* d, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime, int cap) {
    int n = slen(d);
    auto adds = [&](const char* s) { while (*s && n < cap - 1) d[n++] = *s++; d[n] = 0; };
    auto addu = [&](uint64_t v) {
        char t[24]; int k = 0;
        if (!v) t[k++] = '0';
        while (v) { t[k++] = (char)('0' + v % 10); v /= 10; }
        while (k > 0 && n < cap - 1) d[n++] = t[--k];
        d[n] = 0;
    };
    char m[8]; int k = 0;
    m[k++] = '0';
    for (int i = 2; i >= 0; i--) m[k++] = (char)('0' + ((mode >> (i * 3)) & 7));
    m[k] = 0;
    adds("mode="); adds(m); adds(" uid="); addu(uid); adds(" gid="); addu(gid); adds(" mtime="); addu(mtime);
}

uint32_t flags_of(const char* f) {
    uint32_t o = 0;
    for (; *f; f++) switch (*f) {
        case 'g': o |= F_GUESTS; break; case 'l': o |= F_LOGINS; break; case 'm': o |= F_MEDIA; break;
        case 'o': o |= F_LOGS; break; case 'f': o |= F_FORMAT; break; case 'r': o |= F_REPLACE_OLD; break;
        case 'k': o |= F_KEEP_NEWER; break; case 'p': o |= F_GUEST_OVER_PART; break; case 's': o |= F_FINISH_SETUP; break;
        case 'c': o |= F_CONFIG_ALL; break; case 'i': o |= F_INPLACE; break;
        case 'h': o |= F_REPLACE_SHORTER; break; default: break;
    }
    return o;
}

bool wait_job(const char* what);
// "sda/1" -> index into Targets(); the disks are scanned first when nobody did
int find_target(const char* t) {
    { Target probe[1]; if (Targets(probe, 1) == 0) { char w[64]; if (StartScan(w, sizeof(w))) wait_job("scan"); } }
    char dev[16]; int n = 0;
    while (t[n] && t[n] != '/' && n < 15) { dev[n] = t[n]; n++; }
    dev[n] = 0;
    int part = t[n] == '/' ? (int)dec(t + n + 1) : 1;
    Target tg[MAX_TARGETS];
    int cnt = Targets(tg, MAX_TARGETS);
    for (int i = 0; i < cnt; i++) if (seq(tg[i].dev_name, dev) && tg[i].part_no == part) return i;
    return -1;
}

bool wait_job(const char* what) {
    for (int i = 0; i < 4000000 && Busy(); i++) {
        Scheduler::SleepMs(250);
        static int tick = 0;
        if (++tick % 20 == 0) {
            Status s; GetStatus(&s);
            lg(what, ": ", s.label);
            SerialLogger::Log("[kbtest]   "); SerialLogger::LogDec(s.pct); SerialLogger::Log("%\r\n");
        }
    }
    Status s; GetStatus(&s);
    lg(what, s.result == RES_OK ? " ok: " : " NOT ok: ", s.detail);
    return s.result == RES_OK;
}

void print_plan(uint32_t opt) {
    Plan* p = (Plan*)PMM::AllocBytes(sizeof(Plan));
    if (!p) return;
    GetPlan(opt, p);
    lg(p->valid ? "plan:" : "plan: (no backup open)");
    for (int i = 0; i < p->n_lines; i++) { SerialLogger::Log("[kbtest]   ["); SerialLogger::LogDec(p->lines[i].sev); SerialLogger::Log("] "); SerialLogger::Log(p->lines[i].text); SerialLogger::Log("\r\n"); }
    SerialLogger::Log("[kbtest]   counts new="); SerialLogger::LogDec((int)p->n_new);
    SerialLogger::Log(" replace="); SerialLogger::LogDec((int)p->n_replace);
    SerialLogger::Log(" keep="); SerialLogger::LogDec((int)p->n_keep);
    SerialLogger::Log(" refused="); SerialLogger::LogDec((int)p->n_refused);
    SerialLogger::Log(" ok="); SerialLogger::LogDec((int)p->n_ok);
    SerialLogger::Log(" bad="); SerialLogger::LogDec((int)p->n_bad);
    SerialLogger::Log(" can="); SerialLogger::LogDec(p->can_restore ? 1 : 0);
    SerialLogger::Log("\r\n");
    PMM::FreeBytes(p, sizeof(Plan));
}

bool run_step(char* st, bool expect_fail) {
    char why[200];
    if (sst(st, "expectfail:")) return run_step(st + 11, true);
    if (seq(st, "apps")) return PersistStore::RestoreApps();
    char* a = st; char* b = nullptr; char* c = nullptr;
    {
        int cols = 0;
        for (char* p = st; *p; p++) {
            if (*p != ':') continue;
            if (cols == 0) { *p = 0; b = p + 1; }
            else if (cols == 1) { *p = 0; c = p + 1; }
            cols++;
        }
    }
    // text may hold ':' in c: only the first two colons split the step
    bool ok = false;
    if (seq(a, "scan")) {
        ok = StartScan(why, sizeof(why)) && wait_job("scan");
        Target tg[MAX_TARGETS]; int n = Targets(tg, MAX_TARGETS);
        for (int i = 0; i < n; i++) {
            SerialLogger::Log("[kbtest]   target "); SerialLogger::Log(tg[i].dev_name); SerialLogger::Log("/"); SerialLogger::LogDec(tg[i].part_no);
            SerialLogger::Log(" "); SerialLogger::Log(tg[i].fs); SerialLogger::Log(" kind="); SerialLogger::LogDec(tg[i].kind);
            SerialLogger::Log(" label="); SerialLogger::Log(tg[i].label); SerialLogger::Log(" size_mb="); SerialLogger::LogDec((int)(tg[i].size_bytes >> 20));
            SerialLogger::Log(tg[i].has_backup ? " has-backup " : " "); SerialLogger::Log(tg[i].has_backup ? tg[i].backup_when : tg[i].why); SerialLogger::Log("\r\n");
        }
        Source s; GetSource(&s);
        SerialLogger::Log("[kbtest]   source files="); SerialLogger::LogDec((int)s.n_files);
        SerialLogger::Log(" data_kb="); SerialLogger::LogDec((int)(s.data_bytes >> 10));
        SerialLogger::Log(" guest_kb="); SerialLogger::LogDec((int)(s.guest_bytes >> 10));
        SerialLogger::Log(" pack_kb="); SerialLogger::LogDec((int)(s.pack_bytes >> 10)); SerialLogger::Log("\r\n");
    } else if (seq(a, "put") && b && c) {
        // make the parent directory only: "/x" is a file in the root, not a directory named /x
        char dir[128]; int n = 0; for (; b[n] && n < 127; n++) dir[n] = b[n]; dir[n] = 0;
        int sl = -1; for (int i = n - 1; i >= 0; i--) if (dir[i] == '/') { sl = i; break; }
        if (sl > 0) { dir[sl] = 0; KVFS::Mkdirs(dir); }
        ok = KVFS::WriteFile(b, c, (uint32_t)slen(c)) >= 0;
        if (!ok) ok = KVFS::CreateFile(b) >= 0 && KVFS::WriteFile(b, c, (uint32_t)slen(c)) >= 0;
    } else if (seq(a, "get") && b && c) {
        char buf[256]; buf[0] = 0;
        int n = KVFS::ReadFile(b, buf, sizeof(buf) - 1);
        if (n >= 0) buf[n] = 0;
        ok = seq(c, "-") ? n < 0 : (n >= 0 && seq(buf, c));
        lg("get ", b, ok ? " as expected" : " WRONG");
        if (n >= 0) lg("   content: ", buf);
    } else if (seq(a, "fillmb") && b && c) {
        // for the full-store cases: one save that does not fit, or fits only once
        static uint32_t s_seed = 1;
        uint32_t n = (uint32_t)dec(c) << 20;
        uint8_t* m = (uint8_t*)KernelHeap::Alloc(n);
        if (m) {
            for (uint32_t i = 0; i + 4 <= n; i += 4) { s_seed = s_seed * 1664525u + 1013904223u; *(uint32_t*)(m + i) = s_seed; }
            ok = KVFS::WriteFile(b, m, n) >= 0;
            KernelHeap::Free(m);
        }
    } else if (seq(a, "save")) ok = PersistStore::SaveTree();
    else if (seq(a, "backup") && b) {
        int t = find_target(b);
        ok = t >= 0 && StartBackup(t, c ? flags_of(c) : 0, why, sizeof(why)) && wait_job("backup");
        if (t < 0) lg("no such target ", b);
    } else if (seq(a, "verify") && b) {
        int t = find_target(b);
        ok = t >= 0 && StartInspect(t, why, sizeof(why)) && wait_job("inspect");
        print_plan(F_RESTORE_DEFAULT);
    } else if (seq(a, "restore") && b) {
        int t = find_target(b);
        uint32_t o = c ? flags_of(c) : 0;
        if (t < 0) lg("no such target ", b);
        ok = t >= 0 && StartInspect(t, why, sizeof(why)) && wait_job("inspect");
        if (ok || t >= 0) print_plan(o);
        if (ok) ok = StartRestore(o, why, sizeof(why)) && wait_job("restore");
    } else if (seq(a, "dvput") && b && c) {
        // write a file on the data volume (the datafs worker's /home /etc ... tree)
        int r = DvRigPut(b, c, (uint32_t)slen(c));
        ok = r == 0;
        lg("dvput ", b, ok ? " ok" : " FAILED");
    } else if (seq(a, "dvget") && b && c) {
        char buf[256]; buf[0] = 0;
        int n = DvRigGet(b, buf, sizeof(buf) - 1);
        if (n >= 0) buf[n] = 0;
        ok = seq(c, "-") ? n < 0 : (n >= 0 && seq(buf, c));
        lg("dvget ", b, ok ? " as expected" : " WRONG");
        if (n >= 0) lg("   content: ", buf);
    } else if (seq(a, "dvsize") && b && c) {
        uint64_t sz = 0;
        int r = DvRigStat(b, &sz, nullptr);
        ok = r == 0 ? (seq(c, "-") ? false : sz == dec(c)) : seq(c, "-");
        lg("dvsize ", b, ok ? " as expected" : " WRONG");
    } else if (seq(a, "dvdel") && b) {
        ok = DvRigUnlink(b) == 0;
        lg("dvdel ", b, ok ? " ok" : " FAILED");
    } else if (seq(a, "dvsym") && b && c) {
        // symlink target is the rest after the path (c)
        int r = DvRigSymlink(c, b);
        ok = r == 0;
        lg("dvsym ", b, ok ? " ok" : " FAILED");
    } else if (seq(a, "dvrl") && b && c) {
        char tgt[256]; tgt[0] = 0;
        int r = DvRigReadLink(b, tgt, sizeof(tgt) - 1);
        if (r >= 0) tgt[r] = 0;
        ok = r >= 0 && seq(tgt, c);
        lg("dvrl ", b, ok ? " as expected" : " WRONG");
    } else if ((seq(a, "dvsm") || seq(a, "dvcm")) && b && c) {
        // dvsm:PATH:MODE:UID:GID:MTIME (MODE octal); dvcm checks the same fields.
        char t[96]; int tn = 0;
        for (int i = 0; c[i] && i < (int)sizeof(t) - 1; i++) t[tn++] = c[i];
        t[tn] = 0;
        char* f[4]; int nf = 0; char* p = t;
        while (nf < 4) { f[nf++] = p; while (*p && *p != ':') p++; if (*p == ':') *p++ = 0; else break; }
        auto num = [](const char* s, int base) -> uint32_t {
            uint32_t v = 0;
            for (; *s; s++) {
                int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
                if (d < 0 || d >= base) break;
                v = v * (uint32_t)base + (uint32_t)d;
            }
            return v;
        };
        if (nf == 4) {
            uint16_t mode = (uint16_t)num(f[0], 8), uid = (uint16_t)num(f[1], 10), gid = (uint16_t)num(f[2], 10);
            uint32_t mt = num(f[3], 10);
            if (seq(a, "dvsm")) ok = DvRigSetMeta(b, mode, uid, gid, mt) == 0;
            else {
                uint16_t gm = 0, gu = 0, gg = 0; uint32_t gmt = 0;
                ok = DvRigMeta(b, &gm, &gu, &gg, &gmt) == 0 && gm == mode && gu == uid && gg == gid && gmt == mt;
                char got[128]; got[0] = 0;
                sapp_meta(got, gm, gu, gg, gmt, sizeof(got));
                lg("dvcm ", b, ok ? " as expected" : " WRONG");
                if (!ok) lg("   meta: ", got);
            }
        }
    } else if (seq(a, "dvmount")) {
        ok = RigMountDataVolume(why, sizeof(why));
        lg("dvmount ", ok ? "ok" : "FAILED: ", ok ? "" : why);
    } else if (seq(a, "dvumount")) {
        RigUnmountDataVolume();
        ok = true;
    } else if (seq(a, "guard") && b) {
        // the write guard with the backup window open on one partition: a raw write to ANOTHER partition
        // of the same disk, to the first lba of the kurono partition and to the gpt must all be refused
        int t = find_target(b);
        Target tg[MAX_TARGETS]; int cnt = Targets(tg, MAX_TARGETS);
        ok = t >= 0;
        if (ok) {
            int dev = -1;
            for (int i = 0; i < BlockDev::Count(); i++) { BlockDevice* d = BlockDev::Get(i); if (d && seq(d->name, tg[t].dev_name)) dev = i; }
            BlockDevice* bd = BlockDev::Get(dev);
            ok = bd != nullptr;
            if (ok) {
                int kind = bd->driver[0] == 'n' ? 0 : bd->driver[0] == 'a' ? 1 : 2;
                NVMe::SetBackupWindow(kind, kind == 0 ? 0 : (int)(intptr_t)bd->ctx, tg[t].start_lba, tg[t].start_lba + tg[t].sectors);
                // the write guard is off by default; this step is about the guard, so turn it on
                // for its length and put it back.
                bool was_guard = NVMe::WriteGuardOn();
                NVMe::SetWriteGuard(true);
                uint8_t* buf = (uint8_t*)PMM::AllocBytes(4096);
                for (int i = 0; i < 4096; i++) buf[i] = 0xA5;
                int refused = 0, tried = 0;
                for (int i = 0; i < cnt; i++) {   // the first lba of every other partition on this disk
                    if (i == t || !seq(tg[i].dev_name, tg[t].dev_name)) continue;
                    tried++;
                    if (!BlockDev::Write(dev, tg[i].start_lba, 1, buf)) refused++;
                }
                tried++; if (!BlockDev::Write(dev, 1, 1, buf)) refused++;                       // the gpt header
                tried++; if (!BlockDev::Write(dev, tg[t].start_lba - 1, 1, buf)) refused++;     // just before the target
                tried++; if (!BlockDev::Write(dev, tg[t].start_lba + tg[t].sectors, 1, buf)) refused++;   // just after it
                NVMe::SetWriteGuard(was_guard);
                NVMe::SetBackupWindow(0, 0, 0, 0);
                PMM::FreeBytes(buf, 4096);
                lg("guard: refused ", refused == tried ? "all" : "NOT ALL", " raw writes outside the target");
                ok = refused == tried;
            }
        }
    } else if (seq(a, "rootsize") && b && c) {
        char n83[12]; for (int i = 0; i < 11; i++) n83[i] = b[i] ? b[i] : ' '; n83[11] = 0;
        // names are given as 11 chars with '_' for spaces
        for (int i = 0; i < 11; i++) if (n83[i] == '_') n83[i] = ' ';
        uint64_t sz = 0;
        int r = DiskLog::StatRootFile(n83, &sz);
        ok = seq(c, "-") ? r != 0 : (r == 0 && sz == dec(c));
        lg("rootsize ", b, ok ? " as expected" : " WRONG");
    } else if ((seq(a, "rootempty") || seq(a, "rootdel")) && b) {
        char n83[12]; for (int i = 0; i < 11; i++) n83[i] = b[i] ? b[i] : ' '; n83[11] = 0;
        for (int i = 0; i < 11; i++) if (n83[i] == '_') n83[i] = ' ';
        int r = seq(a, "rootempty") ? DiskLog::CreateRootFileEmpty(n83) : DiskLog::RemoveRootFile(n83);
        ok = r == 0 || (seq(a, "rootdel") && r == 2);
        lg(a, ok ? " ok: " : " FAILED: ", b);
    } else if (seq(a, "restart")) { PowerManager::Request(PowerManager::ACTION_RESTART, "kbtest"); for (;;) Scheduler::SleepMs(1000); }
    else if (seq(a, "poweroff")) { PowerManager::Request(PowerManager::ACTION_SHUTDOWN, "kbtest"); for (;;) Scheduler::SleepMs(1000); }
    else if (seq(a, "sleep") && b) { Scheduler::SleepMs((uint32_t)dec(b) * 1000); ok = true; }
    else lg("unknown step ", a);
    if (expect_fail) { lg(ok ? "step passed but was expected to fail" : "step failed as expected"); return !ok; }
    return ok;
}

}  // namespace

void BootTest(const char* spec) {
    int i = 0;
    for (; spec[i] && i < (int)sizeof(g_spec) - 1; i++) g_spec[i] = spec[i];
    g_spec[i] = 0;
    g_pending = i > 0;
}
bool BootTestPending() { return g_pending; }

[[noreturn]] void BootTestEntry() {
    // wait for the disks and the scheduler to settle
    Scheduler::SleepMs(3000);
    bool all = true;
    int n = 0;
    char* p = g_spec;
    while (*p) {
        char* e = p;
        while (*e && !(*e == '+' && e[1] != '+')) e++;
        char save = *e; *e = 0;
        char step[256]; int k = 0; for (; p[k] && k < 255; k++) step[k] = p[k]; step[k] = 0;
        n++;
        SerialLogger::Log("[kbtest] step "); SerialLogger::LogDec(n); SerialLogger::Log(": "); SerialLogger::Log(step); SerialLogger::Log("\r\n");
        bool ok = run_step(step, false);
        SerialLogger::Log(ok ? "[kbtest] step passed\r\n" : "[kbtest] step FAILED\r\n");
        if (!ok) { all = false; break; }
        *e = save;
        p = save ? e + 1 : e;
    }
    lg(all ? "ALL PASS" : "FAILED");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace KBackup

// end of file.
