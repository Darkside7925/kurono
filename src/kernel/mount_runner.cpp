// mount self-test (kurono.mounttest=1, QEMU disks only). It mounts two ext4 volumes at the same time,
// at /e4d and /mnt2, and checks the mount table, statfs, st_dev and DevId. It also checks KVFS SetCwd
// on a volume-only directory, KVFS mount fds, and a volume symlink through the elevation gate
// (PathNeedsElevation).
#include "../fs/kvfs.h"
#include "../fs/mount_table.h"
#include "../linux/ext4.h"
#include "../security/admin.h"
#include "../drivers/blockdev.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "../system/kos.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"

namespace {

static Spinlock g_mt_dev_lock;

static int mt_dev_read(uint64_t off, uint32_t len, void* buf, void* ctx) {
    int bd = (int)(intptr_t)ctx;
    SpinLockCpuGuard g(g_mt_dev_lock);
    return BlockDev::ReadBytes(bd, off, len, buf) ? 0 : -1;
}
static int mt_dev_write(uint64_t off, uint32_t len, const void* buf, void* ctx) {
    int bd = (int)(intptr_t)ctx;
    SpinLockCpuGuard g(g_mt_dev_lock);
    return BlockDev::WriteBytes(bd, off, len, buf) ? 0 : -1;
}
static bool mt_dev_flush(void* ctx) {
    int bd = (int)(intptr_t)ctx;
    SpinLockCpuGuard g(g_mt_dev_lock);
    return BlockDev::Flush(bd);
}
static bool qemu_model(BlockDevice* d) {
    if (!d) return false;
    return d->model[0] == 'Q' && d->model[1] == 'E' &&
           d->model[2] == 'M' && d->model[3] == 'U';
}
static bool token_in(const char* cmd, const char* tok) {
    if (!cmd || !tok || !*tok) return false;
    size_t n = 0; while (tok[n]) n++;
    for (const char* p = cmd; *p; p++) {
        if (p != cmd && p[-1] != ' ') continue;
        size_t i = 0; while (i < n && p[i] == tok[i]) i++;
        if (i == n && (p[n] == 0 || p[n] == ' ')) return true;
    }
    return false;
}
static void say(const char* s) { SerialLogger::Log(s); }
static void saydec(int v) { SerialLogger::LogDec(v); }

static void mount_runner_entry() {
    Scheduler::SleepMs(3000);
    bool ok = true;
    bool etc_union_mounted = false;
    bool var_union_mounted = false;
    auto fail = [&](const char* what) {
        ok = false;
        say("[mount2] FAIL "); say(what); say("\r\n");
    };

    // find two whole-disk ext4 volumes attached to QEMU disks
    int bds[2] = {-1, -1};
    int nf = 0;
    for (int i = 0; i < BlockDev::Count() && nf < 2; i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d || !d->present) continue;
        uint16_t magic = 0;
        if (!BlockDev::ReadBytes(i, 1024 + 56, 2, &magic)) continue;
        if (magic != 0xEF53) continue;
        if (!qemu_model(d)) {
            say("[mount2] REFUSED: an ext4 test disk is not a QEMU disk\r\n");
            say("MOUNT2: FAIL\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        bds[nf++] = i;
    }
    if (nf < 2) {
        say("[mount2] FAIL need two ext4 images attached (found ");
        saydec(nf); say(")\r\n");
        say("MOUNT2: FAIL\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    say("[mount2] volumes bd="); saydec(bds[0]); say(" and bd="); saydec(bds[1]);
    say("\r\n");
    if (NVMe::WriteGuardOn()) {
        NVMe::SetWriteGuard(false);
        say("[mount2] write guard off for the test volumes\r\n");
    }

    Ext4DevOps opsA = { mt_dev_read, mt_dev_write, mt_dev_flush,
                        (void*)(intptr_t)bds[0], nullptr, 0, (uint32_t)(bds[0] + 1) };
    Ext4DevOps opsB = { mt_dev_read, mt_dev_write, mt_dev_flush,
                        (void*)(intptr_t)bds[1], nullptr, 0, (uint32_t)(bds[1] + 1) };
    int err = 0;
    Ext4Vol* va = Ext4Vol::Mount(opsA, E4V_JOURNAL | E4V_KURONO_OWNED, &err);
    if (!va) { say("[mount2] FAIL mount A err="); saydec(err); say("\r\n"); ok = false; }
    Ext4Vol* vb = nullptr;
    if (ok) {
        err = 0;
        vb = Ext4Vol::Mount(opsB, E4V_JOURNAL | E4V_KURONO_OWNED, &err);
        if (!vb) { say("[mount2] FAIL mount B err="); saydec(err); say("\r\n"); ok = false; }
    }
    if (ok) {
        say("[mount2] mounted A dev="); saydec((int)va->DevId());
        say(" B dev="); saydec((int)vb->DevId()); say("\r\n");
        if (va->DevId() == vb->DevId()) fail("two volumes share DevId");
        KVFS::Mkdirs("/e4d");
        KVFS::Mkdirs("/mnt2");
        int ra = MountTable::Add("/e4d", va, "/", KM_KURONO);
        int rb = MountTable::Add("/mnt2", vb, "/", KM_KURONO);
        if (ra != 0) { say("[mount2] FAIL add /e4d err="); saydec(ra); say("\r\n"); ok = false; }
        if (rb != 0) { say("[mount2] FAIL add /mnt2 err="); saydec(rb); say("\r\n"); ok = false; }
    }
    if (ok) {
        KMountHit ha, hb; char brest[256];
        if (!MountTable::Lookup("/e4d/x", &ha, brest, sizeof(brest)) ||
            ha.vol != va || ha.st_dev != (0x100u + va->DevId())) fail("lookup /e4d volume/dev");
        else MountTable::Unpin(ha);
        if (!MountTable::Lookup("/mnt2/y", &hb, brest, sizeof(brest)) ||
            hb.vol != vb || hb.st_dev != (0x100u + vb->DevId())) fail("lookup /mnt2 volume/dev");
        else MountTable::Unpin(hb);

        uint64_t bl = 0, bf = 0, fi = 0, ff = 0; uint32_t bs = 0;
        if (va->StatFs(&bl, &bf, &fi, &ff, &bs) != 0 || bl == 0 || fi == 0 || bs < 1024)
            fail("StatFs");
        say("[mount2] statfs A MiB="); saydec((int)((bl * (uint64_t)bs) >> 20));
        say(" inodes="); saydec((int)fi); say(" bsize="); saydec((int)bs); say("\r\n");

        // KVFS SetCwd into a directory that exists only on the volume; relative
        // paths and getcwd after it.
        KVFS::SetCwd("/e4d/e4d");
        const char* cwd = KVFS::GetCwd();
        bool cwd_ok = cwd && cwd[0] == '/' && cwd[1] == 'e' && cwd[2] == '4' &&
                      cwd[3] == 'd' && cwd[4] == '/' && cwd[5] == 'e' &&
                      cwd[6] == '4' && cwd[7] == 'd' && cwd[8] == 0;
        if (!cwd_ok) fail("KVFS::SetCwd(/e4d/e4d)");
        if (ok) {
            if (KVFS::WriteFile("cwd_rel.txt", "relcwd", 6) != KVFS_OK)
                fail("relative KVFS::WriteFile after SetCwd");
            char rb[32]; memset(rb, 0, sizeof(rb));
            int rn = KVFS::ReadFile("/e4d/e4d/cwd_rel.txt", rb, sizeof(rb));
            if (rn != 6 || memcmp(rb, "relcwd", 6) != 0)
                fail("relative write not at /e4d/e4d/cwd_rel.txt");
        }
        KVFS::SetCwd("/");
        KVFS::SetCwd("/mnt2");
        const char* cwd2 = KVFS::GetCwd();
        if (!cwd2 || cwd2[0] != '/' || cwd2[1] != 'm' || cwd2[2] != 'n' ||
            cwd2[3] != 't' || cwd2[4] != '2' || cwd2[5] != 0)
            fail("KVFS::SetCwd(/mnt2)");
        KVFS::SetCwd("/");

        // KVFS mount fd path: Open/Write/Seek/Read/Close + FdMountFlush
        int kfd = KVFS::Open("/e4d/fdtest.txt", 3);
        if (kfd < 0) fail("KVFS::Open mount fd");
        else {
            if (!KVFS::FdIsMount(kfd)) fail("FdIsMount false");
            if (KVFS::FdMountDev(kfd) != (0x100u + va->DevId())) fail("FdMountDev");
            if (KVFS::Write(kfd, "fdpath", 6) != 6) fail("KVFS::Write mount fd");
            if (KVFS::Seek(kfd, 0, 0) < 0) fail("KVFS::Seek mount fd");
            char fb[32]; memset(fb, 0, sizeof(fb));
            int fn = KVFS::Read(kfd, fb, sizeof(fb));
            if (fn != 6 || memcmp(fb, "fdpath", 6) != 0) fail("KVFS::Read mount fd");
            if (KVFS::FdMountFlush(kfd) < 0) fail("FdMountFlush");
            KVFS::Close(kfd);
        }

        // volume symlink to /etc/x must be judged as /etc/x by the elevation gate
        int sr = KVFS::Symlink("/e4d/etclink", "/etc/x");
        if (sr != KVFS_OK) { say("[mount2] symlink rc="); saydec(sr); say("\r\n"); fail("KVFS::Symlink on volume"); }
        if (!AdminGate::PathNeedsElevation("/e4d/etclink"))
            fail("PathNeedsElevation(/e4d/etclink -> /etc/x) false");
        if (AdminGate::PathNeedsElevation("/e4d/e4d"))
            fail("PathNeedsElevation(/e4d/e4d) true");
        KMountPath mp; int rres = MountTable::Resolve("/e4d/etclink", true, &mp);
        if (rres != 0 || mp.hit || mp.full[0] != '/')
            fail("resolve volume symlink target");
        say("[mount2] etclink resolves to "); say(mp.full); say("\r\n");
    }

    // ring-3 /etc union fixture: data volume /etc + generated /system/etc,
    // then a KM_KURONO mount of that volume at /etc (datafs shape).
    if (ok) {
        if (!va->IsDir("/etc") && va->Mkdir("/etc", 0755) != 0) fail("va mkdir /etc");
        else if (!va->IsDir("/etc/uniondir") && va->Mkdir("/etc/uniondir", 0755) != 0)
            fail("va mkdir /etc/uniondir");
        else if (va->WriteFile("/etc/uniondir/data.txt", "DATA-UNION\n", 11) <= 0)
            fail("va write /etc/uniondir/data.txt");
        else if (va->WriteFile("/etc/uniondir/gen.txt", "DATA-GEN\n", 9) <= 0)
            fail("va write /etc/uniondir/gen.txt");
        else if (va->WriteFile("/etc/passwd", "DATA-PASSWD\n", 12) <= 0)
            fail("va write /etc/passwd");
        else if (va->WriteFile("/etc/dataonly.txt", "DATA-ONLY\n", 10) <= 0)
            fail("va write /etc/dataonly.txt");
        else {
            KVFS::Mkdirs("/system/etc/uniondir");
            KVFS::WriteString("/system/etc/uniondir/gen.txt", "SYSTEM-GEN\n");
            if (!KVFS::Exists("/system/etc/passwd"))
                KVFS::WriteString("/system/etc/passwd",
                    "root:x:0:0:root:/root:/bin/sh\nuser:x:1000:1000:User:/home/user:/bin/sh\n");
            if (!KVFS::Exists("/system/etc/resolv.conf"))
                KVFS::WriteString("/system/etc/resolv.conf", "nameserver 10.0.2.3\n");
            int re = MountTable::Add("/etc", va, "/etc", KM_KURONO);
            if (re != 0) {
                say("[mount2] FAIL add /etc err="); saydec(re); say("\r\n");
                ok = false;
            } else etc_union_mounted = true;
        }
    }

    // ring-3 /var union fixture: data volume /var + generated /system/var;
    // /var/lib is generated-only (copy-up is expected on a file create there).
    if (ok) {
        if (!va->IsDir("/var") && va->Mkdir("/var", 0755) != 0) fail("va mkdir /var");
        else if (!va->IsDir("/var/cache") && va->Mkdir("/var/cache", 0755) != 0)
            fail("va mkdir /var/cache");
        else if (va->WriteFile("/var/cache/gen.txt", "DATA-GEN\n", 9) <= 0)
            fail("va write /var/cache/gen.txt");
        else if (va->WriteFile("/var/cache/data.txt", "DATA-CACHE\n", 11) <= 0)
            fail("va write /var/cache/data.txt");
        else if (va->WriteFile("/var/dataonly.txt", "DATA-VAR\n", 9) <= 0)
            fail("va write /var/dataonly.txt");
        else {
            KVFS::Mkdirs("/system/var/cache");
            KVFS::Mkdirs("/system/var/lib");
            KVFS::WriteString("/system/var/cache/gen.txt", "SYSTEM-GEN\n");
            int rv = MountTable::Add("/var", va, "/var", KM_KURONO);
            if (rv != 0) {
                say("[mount2] FAIL add /var err="); saydec(rv); say("\r\n");
                ok = false;
            } else var_union_mounted = true;
        }
    }

    // syscall-level test in /usr/bin/ext4test (twomount mode)
    if (ok) {
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/ext4test", "mount2");
        if (!p) fail("load /usr/bin/ext4test");
        else {
            const char* av[] = { "ext4test", "twomount", nullptr };
            const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
            int rc = Userspace::RunProcessWithArgs(p, av, envp);
            say("[mount2] userprog rc="); saydec(rc); say("\r\n");
            if (rc != 0) fail("userprog twomount");
        }
    }

    if (var_union_mounted) {
        int ev = MountTable::Remove("/var");
        if (ev != 0) { say("[mount2] remove /var err="); saydec(ev); say("\r\n"); ok = false; }
    }
    if (etc_union_mounted) {
        int er = MountTable::Remove("/etc");
        if (er != 0) { say("[mount2] remove /etc err="); saydec(er); say("\r\n"); ok = false; }
    }
    int ra = MountTable::Remove("/e4d");
    int rb = MountTable::Remove("/mnt2");
    if (ra != 0) { say("[mount2] remove /e4d err="); saydec(ra); say("\r\n"); ok = false; }
    if (rb != 0) { say("[mount2] remove /mnt2 err="); saydec(rb); say("\r\n"); ok = false; }
    if (va) {
        int u = va->Unmount(false);
        if (u != 0) { say("[mount2] unmount A err="); saydec(u); say("\r\n"); ok = false; }
    }
    if (vb) {
        int u = vb->Unmount(false);
        if (u != 0) { say("[mount2] unmount B err="); saydec(u); say("\r\n"); ok = false; }
    }
    say(ok ? "MOUNT2: PASS\r\n" : "MOUNT2: FAIL\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace

void MountTestMaybeSpawn(const char* cmdline) {
    if (!token_in(cmdline, "kurono.mounttest=1")) return;
    Scheduler::SpawnKernelProcess("mounttest", mount_runner_entry, PRIO_NORMAL, 64, 32 * 1024);
}
