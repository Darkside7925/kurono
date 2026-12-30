// datafs self-test (kurono.datafstest=1, QEMU disks only). It checks the boot path: DATAFS.CFG, the
// KFS or EXT4 choice, KURONO-DATA discovery, the foreign window lift, the mount and the MountTable
// entries. Then it checks the routing: a file written through KVFS at /home/datafs.proof must land on
// the volume and read back.
#include "datafs_runner.h"
#include "../drivers/blockdev.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/datafs.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"
#include "../kernel/heap.h"
#include "../fs/persist.h"
#include "../linux/ext4.h"
#include "../proc/scheduler.h"
#include "../security/admin.h"

namespace {

void say(const char* s) { SerialLogger::Log(s); }
void say_dec(int v) { SerialLogger::LogDec(v); }

bool model_is_qemu(BlockDevice* bd) {
    if (!bd) return false;
    return bd->model[0] == 'Q' && bd->model[1] == 'E' && bd->model[2] == 'M' && bd->model[3] == 'U';
}
bool s_eq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
int s_len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void put_dec(char* d, int v) {
    char t[12]; int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0) { t[n++] = (char)('0' + v % 10); v /= 10; }
    int k = 0; while (n) d[k++] = t[--n];
    d[k] = 0;
}

//  one file on the volume equals `want` byte for byte.
bool vol_file(Ext4Vol* vv, const char* path, const char* want) {
    if (!vv) return false;
    char b[128];
    int n = vv->ReadWholeFile(path, b, (uint32_t)sizeof(b) - 1);
    if (n < 0) n = 0;
    b[n] = 0;
    return n == s_len(want) && s_eq(b, want);
}

// A migration boot must have copied /home, /apps and /opt (a 300 file tree) and
// kept the symlink. It reads straight from our own volume, so it does not depend on
// mount table routing. It is skipped when the seed fixture is not on the disk.
void check_migrated(Ext4Vol* vv, bool* ok, const char* tag) {
    if (!vv || !vv->IsFile("/apps/seed.txt")) {
        say("[datafs-test] migration fixture not on this disk: no copy check (");
        say(tag); say(")\r\n");
        return;
    }
    static const char* const paths[] = {
        "/home/user/mig.txt", "/apps/seed.txt", "/opt/seed.txt",
        "/apps/seedbig/f0.txt", "/apps/seedbig/f299.txt",
    };
    static const char* const wants[] = {
        "migrated-home-v1", "apps-seed-v1", "opt-seed-v1", "big 0", "big 299",
    };
    int good = 0;
    for (int i = 0; i < 5; i++) if (vol_file(vv, paths[i], wants[i])) good++;
    char tg[64];
    int n = vv->ReadLink("/apps/seedlink", tg, (int)sizeof(tg) - 1);
    if (n < 0) n = 0;
    tg[n] = 0;
    bool link_ok = s_eq(tg, "seed.txt");
    say("[datafs-test] KFS->ext4 copy: ");
    say_dec(good); say("/5 files, symlink "); say(link_ok ? "ok" : "MISSING");
    say(" ("); say(tag); say(")\r\n");
    if (good != 5 || !link_ok) *ok = false;
}

//  what a program may write under the volume's /var without an administrator: the inside
//  of cache and tmp, by its real path, and not the package manager's records
bool check_admin_paths() {
    bool all = true;
    auto t = [&](const char* p, bool ask) {
        if (AdminGate::PathNeedsElevation(p) == ask) return;
        say("[datafs-test] admin path "); say(p); say(ask ? ": open to everybody, FAILED\r\n" : ": asks, FAILED\r\n");
        all = false;
    };
    KVFS::Mkdirs("/var/cache/dvadm"); KVFS::Mkdirs("/var/tmp"); KVFS::Mkdirs("/var/lib/dvadm");
    KVFS::Symlink("/var/cache/dvadm/dir", "/var/lib/dvadm");
    KVFS::Symlink("/var/cache/dvadm/new", "/var/lib/dvadm/new");      // nothing there yet
    KVFS::Symlink("/var/cache/dvadm/rel", "../../lib/dvadm");
    KVFS::Symlink("/var/cache/dvadm/hop", "/home/user/dvadm.lnk");    // over a second link
    KVFS::Symlink("/home/user/dvadm.lnk", "/etc");
    KVFS::Symlink("/var/cache/dvadm/in", "/var/cache/dvadm");
    static const char* const no[] = {
        "/var", "/var/cache", "/var/tmp", "/var/cache/", "/var/lib", "/var/lib/x", "/var/cachefoo", "/var/cachefoo/x", "/var/tmpfoo/x",
        "/var/cache/../lib", "/var/cache/../lib/x", "/var/cache/dvadm/../../lib/x", "/var/tmp/../cache", "/var//cache/..//lib/x",
        "/var/cache/dvadm/dir", "/var/cache/dvadm/dir/x", "/var/cache/dvadm/new", "/var/cache/dvadm/rel/x", "/var/cache/dvadm/hop/passwd",
        "/var/cache/kpkg", "/var/cache/kpkg/a/manifest.json", "/var/cache/./kpkg/a", "/var/cache/dvadm/../kpkg/a",
        "/system/var/cache/kpkg/a", "/kurono/system/var/cache/kpkg/a", "/kurono/var/cache/kpkg/a",
    };
    static const char* const yes[] = { "/var/cache/dvadm", "/var/cache/dvadm/x", "/var/cache/fontconfig/a.cache-9", "/var/tmp/x",
                                       "/var/cache/kpkgfoo/x", "/var/cache/dvadm/in/x", "/system/var/cache/x" };
    for (const char* p : no) t(p, true);
    for (const char* p : yes) t(p, false);
    VfsWalk::RmTree("/var/cache/dvadm"); VfsWalk::RmTree("/var/lib/dvadm"); KVFS::Unlink("/home/user/dvadm.lnk");
    say("[datafs-test] admin paths under /var: "); say(all ? "ok" : "FAILED"); say("\r\n");
    return all;
}

//  the kernel's own file calls on a mounted path, one by one: each must reach the
//  volume or refuse, never answer from the ram tree under the mount
bool check_kvfs_routes() {
    bool all = true;
    auto t = [&](const char* what, bool good) {
        if (good) return;
        say("[datafs-test] route "); say(what); say(": FAILED\r\n");
        all = false;
    };
    auto holds = [](const char* p, const char* want) {
        char b[64]; int n = KVFS::ReadString(p, b, (int)sizeof(b));
        return n > 0 && s_eq(b, want);
    };
    const char* D = "/home/user/.dvroute";
    KVFSStatInfo a, b;
    VfsWalk::RmTree(D);
    KVFS::Unlink("/system/dvroute.lnk"); KVFS::Unlink("/system/dvroute.txt");
    t("mkdirs", KVFS::Mkdirs("/home/user/.dvroute/sub") == KVFS_OK && KVFS::IsDir("/home/user/.dvroute/sub"));
    t("write", KVFS::WriteString("/home/user/.dvroute/a", "one") == KVFS_OK && holds("/home/user/.dvroute/a", "one"));
    // one file, whatever name leads to it
    t("canonical name", holds("/kurono/user/home/user/.dvroute/a", "one") &&
      KVFS::WriteString("/kurono/user/home/user/.dvroute/c", "two") == KVFS_OK && holds("/home/user/.dvroute/c", "two") &&
      DataFs::Volume() && DataFs::Volume()->IsFile("/home/user/.dvroute/c"));
    t("ram link into the volume", KVFS::Symlink("/system/dvroute.lnk", "/home/user/.dvroute/a") == KVFS_OK &&
      holds("/system/dvroute.lnk", "one"));
    char c[256]; bool dir = true;
    t("real path", KVFS::CanonPath("/kurono/user/home/user/.dvroute/a", c, (int)sizeof(c), true, &dir) &&
      s_eq(c, "/home/user/.dvroute/a") && !dir);
    int n = 0;
    KVFSEntry* e = KVFS::ListCopy(D, &n);
    t("list", e && n == 3);
    if (e) KernelHeap::Free(e);
    t("list of a missing directory", !KVFS::ListCopy("/home/user/.dvroute/none", &n) && n == 0);
    t("same file", KVFS::SameNode("/home/user/.dvroute/a", "/kurono/user/home/user/.dvroute/a") &&
      !KVFS::SameNode("/home/user/.dvroute/a", "/home/user/.dvroute/c"));
    t("mode and owner", KVFS::Chmod("/home/user/.dvroute/a", 0640) == KVFS_OK && KVFS::Chown("/home/user/.dvroute/a", 1000, 1000) == KVFS_OK &&
      KVFS::StatInfo("/home/user/.dvroute/a", &a, true) == KVFS_OK && a.mode == 0640 && a.uid == 1000 && a.gid == 1000);
    t("times", KVFS::RestoreMeta("/home/user/.dvroute/a", 0640, 1000, 1000, 1700000000u) == KVFS_OK &&
      KVFS::StatInfo("/home/user/.dvroute/a", &a, true) == KVFS_OK && a.mtime == 1700000000u);
    // over the border and back: the bytes, the mode, the time, and nothing left behind
    t("move to ram", KVFS::Move("/home/user/.dvroute/a", "/system/dvroute.txt") == KVFS_OK && holds("/system/dvroute.txt", "one") &&
      !KVFS::Exists("/home/user/.dvroute/a") && KVFS::StatInfo("/system/dvroute.txt", &b, true) == KVFS_OK && b.mode == 0640 && b.mtime == 1700000000u);
    t("move to the volume", KVFS::Move("/system/dvroute.txt", "/home/user/.dvroute/c") == KVFS_OK && holds("/home/user/.dvroute/c", "one") &&
      !KVFS::Exists("/system/dvroute.txt"));
    t("copy to ram", KVFS::Copy("/home/user/.dvroute/c", "/system/dvroute.txt") == KVFS_OK && holds("/system/dvroute.txt", "one") &&
      holds("/home/user/.dvroute/c", "one"));
    t("refused move keeps both", KVFS::Move("/system/dvroute.txt", "/home/user/.dvroute/sub") != KVFS_OK &&
      holds("/system/dvroute.txt", "one") && KVFS::IsDir("/home/user/.dvroute/sub"));
    t("a directory does not move over", KVFS::Move("/home/user/.dvroute/sub", "/system/dvroute.d") != KVFS_OK && KVFS::IsDir("/home/user/.dvroute/sub"));
    // a big one goes over in pieces
    {
        const uint32_t N = 5u << 20;
        uint8_t* m = (uint8_t*)KernelHeap::Alloc(N);
        bool g = m != nullptr;
        for (uint32_t i = 0; g && i < N; i++) m[i] = (uint8_t)(i * 7 + (i >> 12));
        g = g && KVFS::WriteFile("/system/dvroute.txt", m, N) == KVFS_OK && KVFS::Move("/system/dvroute.txt", "/home/user/.dvroute/big") == KVFS_OK &&
            KVFS::GetFileSize("/home/user/.dvroute/big") == (int)N;
        for (uint32_t i = 0; g && i < N; i++) m[i] = 0;
        g = g && KVFS::ReadFile("/home/user/.dvroute/big", m, N) == (int)N;
        for (uint32_t i = 0; g && i < N; i++) if (m[i] != (uint8_t)(i * 7 + (i >> 12))) g = false;
        if (m) KernelHeap::Free(m);
        t("5 MB over the border", g);
    }
    // calls that can only answer from ram refuse, and the log names the caller
    KVFSNode* kid = nullptr;
    say("[datafs-test] five RAM-ONLY lines follow on purpose\r\n");
    t("ram-only calls refuse", !KVFS::Resolve("/home/user/.dvroute/c") && KVFS::Listdir(D, &kid, 1) < 0 &&
      KVFS::RmTree(D) != KVFS_OK && KVFS::MkFifo("/home/user/.dvroute/f", 0600) != KVFS_OK &&
      KVFS::WriteRootLazyFile("/home/user/.dvroute/z", "NOSUCH  BIN", 5) != KVFS_OK && KVFS::IsFile("/home/user/.dvroute/c"));
    say("[datafs-test] end of the RAM-ONLY lines\r\n");
    t("kernel logs stay in ram", KVFS::Exists("/kurono/var/log/system.log") && KVFS::StatInfo("/kurono/var/log/system.log", &a, true) == KVFS_OK && a.dev == 1);
    // names below a linked directory are the target's, wherever the link points
    {
        const char* S = "/home/user/.dvroute/sub";
        bool g = KVFS::Symlink("/home/user/.dvroute/rel", "sub") == KVFS_OK && KVFS::Symlink("/home/user/.dvroute/abs", S) == KVFS_OK &&
                 KVFS::Mkdirs("/home/user/.dvroute/sub/in") == KVFS_OK;
        t("write below a link", g && KVFS::WriteString("/home/user/.dvroute/rel/in/x", "deep") == KVFS_OK &&
          holds("/home/user/.dvroute/sub/in/x", "deep") && holds("/home/user/.dvroute/abs/in/x", "deep") && KVFS::IsFile("/home/user/.dvroute/abs/in/x"));
        t("a missing name below a link", !KVFS::Exists("/home/user/.dvroute/rel/none") && KVFS::Unlink("/home/user/.dvroute/rel/none") != KVFS_OK);
        t("remove below a link", KVFS::Unlink("/home/user/.dvroute/rel/in/x") == KVFS_OK && KVFS::Rmdir("/home/user/.dvroute/abs/in") == KVFS_OK &&
          !KVFS::Exists("/home/user/.dvroute/sub/in") && KVFS::IsDir(S));
        t("a link to a file only the volume's /etc has", KVFS::WriteString("/etc/dvroute.conf", "etc") == KVFS_OK &&
          KVFS::Symlink("/home/user/.dvroute/conf", "/etc/dvroute.conf") == KVFS_OK && holds("/home/user/.dvroute/conf", "etc"));
        KVFS::Unlink("/etc/dvroute.conf");
    }
    // removing a link never removes what it points at
    t("rm of a link", KVFS::Symlink("/home/user/.dvroute/l", "/home/user/.dvroute/sub") == KVFS_OK &&
      VfsWalk::RmTree("/home/user/.dvroute/l") == KVFS_OK && KVFS::IsDir("/home/user/.dvroute/sub"));
    KVFS::Unlink("/system/dvroute.lnk"); KVFS::Unlink("/system/dvroute.txt");
    t("tree removal", VfsWalk::RmTree(D) == KVFS_OK && !KVFS::Exists(D));
    say("[datafs-test] kernel file calls on the volume: "); say(all ? "ok" : "FAILED"); say("\r\n");
    return all;
}

}  // namespace

[[noreturn]] void DataFsRunnerEntry() {
    Scheduler::SleepMs(3000);
    bool ok = true;
    bool mount_only = false;
    // clear a previous boot's power-test one-shot marker so a test boot can shut
    // itself down cleanly (the rigs' check scripts do the same).
    if (KVFS::Exists("/home/user/.power_test_done")) KVFS::Unlink("/home/user/.power_test_done");

    const DataFs::Cfg* c = DataFs::Config();
    say("[datafs-test] cfg present="); say(c && c->present ? "1" : "0");
    if (c && c->present) {
        say(" fs="); say(c->fs_ext4 ? "ext4" : "?");
        say(" part="); say(c->part[0] ? c->part : "-");
        say(" state=");
        switch (c->state) {
            case DataFs::Cfg::READY: say("ready"); break;
            case DataFs::Cfg::MIGRATING: say("migrating"); break;
            case DataFs::Cfg::NONE: say("none"); break;
            case DataFs::Cfg::WANTED: say("wanted"); break;
            default: say("unknown"); break;
        }
        say(" journal="); say_dec(c->journal ? 1 : 0);
    }
    say("\r\n");

    DataFs::Mode m = DataFs::ModeForThisBoot();
    say("[datafs-test] mode="); say(m == DataFs::EXT4 ? "ext4" : "kfs");
    say(" mounted="); say(DataFs::Mounted() ? "1" : "0");
    say(" active="); say(DataFs::Active() ? "1" : "0");
    say("\r\n");
    bool mode_ok = !(c && c->present && c->fs_ext4 && c->state == DataFs::Cfg::READY) ||
                   m == DataFs::EXT4;

    const DataFs::VolumeInfo* v = DataFs::Find();
    if (!v || !v->found) {   // no data volume on this disk: build the KFS migration fixture
        // migration fixture: no KURONO-DATA on this disk yet. Put a known file in
        // KVFS and snapshot it to KURONO.KFS; a later boot with an empty ext4
        // KURONO-DATA must migrate it.
        const char* seed = "migrated-home-v1";
        KVFS::Mkdirs("/home/user");
        int w = KVFS::WriteString("/home/user/mig.txt", seed);
        // fixture: files under /apps and /opt, a 300 file tree and a symlink.
        KVFS::Mkdirs("/apps/seedbig");
        KVFS::Mkdirs("/opt");
        int wa = KVFS::WriteString("/apps/seed.txt", "apps-seed-v1");
        int wo = KVFS::WriteString("/opt/seed.txt", "opt-seed-v1");
        int nl = KVFS::Symlink("/apps/seedlink", "seed.txt");
        int big = 0;
        for (int i = 0; i < 300; i++) {
            char p[64];
            int k = 0;
            const char* pre = "/apps/seedbig/f";
            while (pre[k]) { p[k] = pre[k]; k++; }
            char num[8];
            put_dec(num, i);
            for (int j = 0; num[j]; j++) p[k++] = num[j];
            for (const char* s2 = ".txt"; *s2; s2++) p[k++] = *s2;
            p[k] = 0;
            char val[24];
            const char* bp = "big ";
            int q = 0;
            while (bp[q]) { val[q] = bp[q]; q++; }
            put_dec(val + q, i);
            if (KVFS::WriteString(p, val) == KVFS_OK) big++;
        }
        bool saved = PersistStore::SaveTree();
        say("[datafs-test] seed /home/user/mig.txt ");
        say(w == KVFS_OK ? "ok" : "FAIL");
        say(", /apps "); say(wa == KVFS_OK ? "ok" : "FAIL");
        say(", /opt "); say(wo == KVFS_OK ? "ok" : "FAIL");
        say(", symlink "); say(nl == KVFS_OK ? "ok" : "FAIL");
        say(", big="); say_dec(big);
        say(", SaveTree "); say(saved ? "ok" : "FAIL"); say("\r\n");
        say("[datafs-test] DATAfS: SEED\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    say("[datafs-test] find found="); say(v && v->found ? "1" : "0");
    if (v && v->found) {
        say(" dev="); say(v->devname);
        say(" lba="); say_dec((int)v->lba_lo); say(".."); say_dec((int)(v->lba_end - 1));
        say(" label="); say(v->label[0] ? v->label : "-");
        say(" blocksize="); say_dec((int)v->block_size);
        say(" MiB="); say_dec((int)((v->total_blocks * v->block_size) >> 20));
        say(" partuuid="); say(v->partuuid);
    }
    say("\r\n");
    if (!v || !v->found) ok = false;
    if (!mode_ok) ok = false;

    if (v && v->found) {
        BlockDevice* bd = BlockDev::Get(v->dev);
        if (!model_is_qemu(bd)) {
            say("[datafs-test] REFUSED: not a QEMU disk (the self-test never writes real hardware)\r\n");
            ok = false;
        } else {
            if (!DataFs::Mounted()) DataFs::MountVolume();
            if (!DataFs::Mounted()) {
                // it was mounted at boot (see the [datafs] Ext4Vol line), but it does not answer
                // now. The platform cleared the pool object, which is an open bug.
                say("[datafs-test] the volume did not stay mounted (boot mount was logged)\r\n");
                ok = false;
            } else if (!DataFs::Active()) {
                // The mount table cannot reach our Ext4Vol, because its Vol* wrappers still use the
                // legacy facade. So this proves the own volume directly. It is the part that must
                // not regress.
                say("[datafs-test] routing unavailable; proving the own Ext4Vol directly\r\n");
                Ext4Vol* vv = DataFs::Volume();
                const char* m = "datafs-ownvol-v1";
                int ml = 0; while (m[ml]) ml++;
                if (!vv || (!vv->Exists("/datafs.mnt") && vv->CreateFile("/datafs.mnt", 0600) != 0) ||
                    vv->WriteFile("/datafs.mnt", m, (uint32_t)ml) != 0) {
                    say("[datafs-test] own-volume write FAILED\r\n");
                    ok = false;
                } else {
                    char b[64];
                    int n = vv->ReadWholeFile("/datafs.mnt", b, (uint32_t)sizeof(b) - 1);
                    if (n < 0) n = 0;
                    b[n] = 0;
                    bool same = (n == ml) && s_eq(b, m);
                    say("[datafs-test] own-volume write/read: "); say(same ? "ok" : "MISMATCH");
                    say(" n="); say_dec(n); say("\r\n");
                    if (!same) ok = false;
                }
                // migration check, read straight from our own volume.
                check_migrated(vv, &ok, "direct");
                if (DataFs::Sync() != 0) { say("[datafs-test] Sync FAILED\r\n"); ok = false; }
                mount_only = true;
            } else {
                say("[datafs-test] protect ranges cleared=");
                say_dec((int)DataFs::ProtectRangesCleared());
                say("\r\n");
                const char* want = "datafs-proof-v1";
                char buf[64];
                int n = KVFS::ReadString("/home/datafs.proof", buf, (int)sizeof(buf));
                if (n > 0 && s_eq(buf, want)) {
                    say("[datafs-test] /home/datafs.proof mode=verify ok\r\n");
                } else {
                    if (KVFS::WriteString("/home/datafs.proof", want) != KVFS_OK) {
                        say("[datafs-test] write /home/datafs.proof FAILED (routing?)\r\n");
                        ok = false;
                    } else {
                        n = KVFS::ReadString("/home/datafs.proof", buf, (int)sizeof(buf));
                        bool same = n > 0 && s_eq(buf, want);
                        say("[datafs-test] /home/datafs.proof mode=create ");
                        say(same ? "ok" : "MISMATCH");
                        say(" n="); say_dec(n); say("\r\n");
                        if (!same) ok = false;
                    }
                }
                // the kernel's own hard link: the store builds an app's trial tree with it
                KVFS::Unlink("/apps/dvlink.b"); KVFS::Unlink("/apps/dvlink.a");
                KVFSStatInfo sa, sb;
                bool lk = KVFS::WriteString("/apps/dvlink.a", want) == KVFS_OK &&
                          KVFS::Link("/apps/dvlink.a", "/apps/dvlink.b", false) == KVFS_OK &&
                          KVFS::Link("/apps/dvlink.a", "/apps/dvlink.b", false) == KVFS_ERR_EXISTS &&
                          KVFS::Link("/apps/dvlink.a", "/system/dvlink", false) != KVFS_OK &&
                          KVFS::StatInfo("/apps/dvlink.a", &sa, true) == KVFS_OK &&
                          KVFS::StatInfo("/apps/dvlink.b", &sb, true) == KVFS_OK &&
                          sa.ino == sb.ino && sa.nlink == 2 &&
                          KVFS::Unlink("/apps/dvlink.a") == KVFS_OK &&
                          KVFS::ReadString("/apps/dvlink.b", buf, (int)sizeof(buf)) > 0 && s_eq(buf, want) &&
                          KVFS::Unlink("/apps/dvlink.b") == KVFS_OK;
                say("[datafs-test] kernel hard link: "); say(lk ? "ok" : "FAILED"); say("\r\n");
                if (!lk) ok = false;
                if (!check_kvfs_routes()) ok = false;
                if (!check_admin_paths()) ok = false;
                // /home, /apps and /opt, a 300 file tree and a symlink, all copied from KFS into
                // the volume.
                check_migrated(DataFs::Volume(), &ok, "routed");
                if (DataFs::Sync() != 0) { say("[datafs-test] Sync FAILED\r\n"); ok = false; }
            }
            // left mounted on purpose: the host reboots this same image to check it.
        }
    }

    if (!ok) say("[datafs-test] DATAfS: FAIL\r\n");
    else say(mount_only ? "[datafs-test] DATAfS: MOUNT-ONLY PASS\r\n"
                        : "[datafs-test] DATAfS: PASS\r\n");
    for (;;) Scheduler::SleepMs(60000);
}
// end
