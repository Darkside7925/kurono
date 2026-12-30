// runs the mmap test against a QEMU ext4 test volume when kurono.mmaptest=1 is set. The volume is
// either a whole-disk ext4 image attached as a SATA disk, or a GPT partition named KURONO-LINUX. QEMU
// disks only. Default mode uses the legacy static Ext4::Mount, and the test runs under /e4d (no
// mount-table entry, the legacy-volume path).
#include "mmap_runner.h"
#include "../drivers/blockdev.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"
#include "../fs/ext4_part.h"
#include "../fs/kvfs.h"
#include "../fs/mount_table.h"
#include "../kernel/heap.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../linux/ext4.h"
#include "../linux/ls_mm.h"   // lsx::Ext4MapFlushAll before unmount
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../system/kos.h"

extern "C" const uint8_t _binary_mmaptest_elf_start[] __attribute__((weak));
extern "C" const uint8_t _binary_mmaptest_elf_end[]   __attribute__((weak));
extern "C" const uint8_t _binary_dyntest_elf_start[]  __attribute__((weak));
extern "C" const uint8_t _binary_dyntest_elf_end[]    __attribute__((weak));

namespace {

int      g_mmap_bd = -1;
Ext4Vol* g_vol = nullptr;              // non-null in mounted mode
const char* g_base = "/e4d";           // the test directory the userprog runs under
Spinlock g_mmap_dev_lock;

static int mmap_read(uint64_t off, uint32_t len, void* buf, void*) {
    SpinLockCpuGuard g(g_mmap_dev_lock);
    return BlockDev::ReadBytes(g_mmap_bd, off, len, buf) ? 0 : -1;
}
static int mmap_write(uint64_t off, uint32_t len, const void* buf, void*) {
    SpinLockCpuGuard g(g_mmap_dev_lock);
    return BlockDev::WriteBytes(g_mmap_bd, off, len, buf) ? 0 : -1;
}
static bool mmap_flush(void*) { return BlockDev::Flush(g_mmap_bd); }

// path under the test directory: <g_base>/<name>
static void mpath(char* out, const char* name) {
    int k = 0;
    for (const char* p = g_base; *p && k < 60; p++) out[k++] = *p;
    out[k++] = '/';
    for (const char* p = name; *p && k < 120; p++) out[k++] = *p;
    out[k] = 0;
}
// write a file into the test directory: in mounted mode through the mount table (the
// KVFS path API forwards), else through the legacy static volume.
static int vol_write(const char* dst, const void* data, uint32_t len) {
    if (g_vol) return KVFS::WriteFile(dst, data, len) == KVFS_OK ? 0 : -1;
    int r = Ext4::WriteFile(dst, data, len);   // returns bytes written on success
    return r >= 0 ? 0 : -1;
}

// copy a vfs file into the test directory (read through KVFS, write through the volume)
// so the test can exec real programs from ext4. Tries a few source paths.
static void seed_from_vfs(const char* dst, const char* const* srcs, int nsrc) {
    for (int i = 0; i < nsrc; i++) {
        int n = KVFS::GetFileSize(srcs[i]);
        if (n <= 0) continue;
        void* b = KernelHeap::Alloc((uint32_t)n);
        if (!b) return;
        int got = KVFS::ReadFile(srcs[i], b, (uint32_t)n);
        if (got == n && vol_write(dst, b, n) == 0) {
            SerialLogger::Log("[mmapt] seeded "); SerialLogger::Log(dst);
            SerialLogger::Log(" ("); SerialLogger::LogDec(n); SerialLogger::Log(" bytes)\r\n");
        }
        KernelHeap::Free(b);
        return;
    }
}

static bool has_token(const char* cl, const char* tok) {
    if (!cl || !tok || !tok[0]) return false;
    int tl = 0; while (tok[tl]) tl++;
    for (const char* p = cl; *p;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        bool start = (p == cl) || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\r' || p[-1] == '\n';
        bool eq = true;
        for (int i = 0; i < tl; i++) if (p[i] != tok[i]) { eq = false; break; }
        char after = p[tl];
        if (start && eq && (after == 0 || after == ' ' || after == '\t' || after == '\r' || after == '\n'))
            return true;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    }
    return false;
}

}  // namespace

bool mmap_runner_wanted() { return has_token(Kos::Cmdline(), "kurono.mmaptest=1"); }

void mmap_runner_entry() {
    Scheduler::SleepMs(3000);
    int bd = -1;
    uint64_t part_off = 0;
    for (int i = 0; i < BlockDev::Count() && bd < 0; i++) {
        uint16_t magic = 0;
        if (BlockDev::ReadBytes(i, 1024 + 56, 2, &magic) && magic == 0xEF53) bd = i;
    }
    if (bd < 0) {
        Ext4PartLoc loc;
        if (Ext4Part::FindNamed("KURONO-LINUX", &loc) == 0) { bd = loc.bd; part_off = loc.byte_offset(); }
    }
    if (bd < 0) {
        SerialLogger::Log("MMAPTEST: FAIL no ext4 volume (attach a sata image, or a gpt partition named KURONO-LINUX)\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    BlockDevice* d = BlockDev::Get(bd);
    if (!d || d->model[0] != 'Q' || d->model[1] != 'E' || d->model[2] != 'M' || d->model[3] != 'U') {
        SerialLogger::Log("MMAPTEST: FAIL refused: the ext4 disk is not a qemu disk\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }
    g_mmap_bd = bd;
    if (NVMe::WriteGuardOn()) NVMe::SetWriteGuard(false);

    const bool mounted = has_token(Kos::Cmdline(), "kurono.mmaptest.mounted=1");
    if (mounted) {
        Ext4DevOps ops;
        ops.read = mmap_read; ops.write = mmap_write; ops.flush = mmap_flush;
        ops.ctx = nullptr; ops.flush_ctx = nullptr;
        ops.part_offset = part_off; ops.dev_id = (uint32_t)(bd + 1);
        int err = 0;
        g_vol = Ext4Vol::Mount(ops, E4V_JOURNAL | E4V_KURONO_OWNED, &err);
        if (!g_vol) {
            SerialLogger::Log("MMAPTEST: FAIL Ext4Vol mount err=");
            SerialLogger::LogDec(err); SerialLogger::Log("\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        KVFS::Mkdirs("/mnt/d");
        int ra = MountTable::Add("/mnt/d", g_vol, "/", KM_KURONO);
        if (ra != 0) {
            SerialLogger::Log("MMAPTEST: FAIL MountTable::Add err=");
            SerialLogger::LogDec(ra); SerialLogger::Log("\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        g_base = "/mnt/d";
        SerialLogger::Log("[mmapt] mounted via Ext4Vol dev="); SerialLogger::LogDec((int)g_vol->DevId());
        SerialLogger::Log(" at /mnt/d (mount table)\r\n");
    } else {
        if (Ext4::Mount(mmap_read, mmap_write, nullptr, part_off, mmap_flush, nullptr) != 0 ||
            Ext4::IsReadOnlyForced()) {
            SerialLogger::Log("MMAPTEST: FAIL ext4 mount (unclean or bad superblock)\r\n");
            for (;;) Scheduler::SleepMs(60000);
        }
        // a fresh image has no /e4d; the ext4test image pre-creates it.
        if (!Ext4::IsDir("/e4d")) Ext4::Mkdir("/e4d", 0755);
        g_base = "/e4d";
    }

    // seed real programs onto the volume so mmaptest can execve them from it: bash,
    // busybox, git (static) and the embedded dynamic-musl dyntest PIE, plus the libs
    // dyntest loads with LD_LIBRARY_PATH=<base>.
    {
        static const char* bbox_src[] = { "/system/bin/busybox", "/usr/bin/busybox" };
        static const char* bash_src[] = { "/system/bin/bash", "/usr/bin/bash" };
        static const char* git_src[]  = { "/system/bin/git", "/usr/bin/git" };
        static const char* foo_src[]  = { "/system/lib/libfoo.so" };
        static const char* musl_src[] = { "/system/lib/libc.musl-x86_64.so.1" };
        char dst[128];
        mpath(dst, "busybox"); seed_from_vfs(dst, bbox_src, 2);
        mpath(dst, "bash");    seed_from_vfs(dst, bash_src, 2);
        mpath(dst, "git");     seed_from_vfs(dst, git_src, 2);
        mpath(dst, "libfoo.so"); seed_from_vfs(dst, foo_src, 1);
        mpath(dst, "libc.musl-x86_64.so.1"); seed_from_vfs(dst, musl_src, 1);
        if (_binary_dyntest_elf_start && _binary_dyntest_elf_end &&
            +_binary_dyntest_elf_end > +_binary_dyntest_elf_start) {
            mpath(dst, "dyntest");
            vol_write(dst, _binary_dyntest_elf_start,
                      (uint32_t)(_binary_dyntest_elf_end - _binary_dyntest_elf_start));
        }
    }

    // register the embedded test program in the vfs, the way kurono_kernel's reg_bin does.
    int rc = -1;
    if (_binary_mmaptest_elf_start && _binary_mmaptest_elf_end &&
        +_binary_mmaptest_elf_end > +_binary_mmaptest_elf_start) {
        uint32_t len = (uint32_t)(_binary_mmaptest_elf_end - _binary_mmaptest_elf_start);
        KVFS::Mkdirs("/usr/bin");
        KVFS::WriteFileStatic("/usr/bin/mmaptest", _binary_mmaptest_elf_start, len);
        // also place the program in the test directory so the test's execve() loads an
        // ELF from the volume directly.
        char xdst[128]; mpath(xdst, "mmap.exec");
        if (vol_write(xdst, _binary_mmaptest_elf_start, len) != 0)
            SerialLogger::Log("[mmapt] warn: could not seed mmap.exec on the volume\r\n");
        SerialLogger::Log("[mmapt] running /usr/bin/mmaptest under "); SerialLogger::Log(g_base);
        SerialLogger::Log("\r\n");
        Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/mmaptest", "mmaptest");
        if (!p) {
            SerialLogger::Log("MMAPTEST: FAIL load of /usr/bin/mmaptest\r\n");
        } else {
            const bool evict = has_token(Kos::Cmdline(), "kurono.mmaptest.evict=1");
            const char* av[] = { "mmaptest", evict ? "evict" : nullptr, nullptr };
            char envbase[64]; int k = 0;
            const char* mb = "MMAPBASE=";
            while (*mb) envbase[k++] = *mb++;
            for (const char* p = g_base; *p && k < 60; p++) envbase[k++] = *p;
            envbase[k] = 0;
            const char* envp[] = { "PATH=/usr/bin:/system/bin", envbase, nullptr };
            rc = Userspace::RunProcessWithArgs(p, av, envp);
            SerialLogger::Log("[mmapt] runner rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
    } else {
        SerialLogger::Log("MMAPTEST: FAIL mmaptest not linked in\r\n");
    }

    // clean unmount so a host e2fsck sees a clean volume, then report and idle. The
    // shared page set holds its own ext4 fds; release them first or the unmount is EBUSY.
    if (g_vol) {
        lsx::Ext4MapFlushAll(g_vol);
        MountTable::Remove("/mnt/d");
        int ur = g_vol->Unmount(false);
        if (ur != 0) {
            SerialLogger::Log("[mmapt] unmount err="); SerialLogger::LogDec(ur); SerialLogger::Log("\r\n");
        }
    } else {
        lsx::Ext4MapFlushAll(nullptr);
        Ext4::Unmount();
    }
    SerialLogger::Log(rc == 0 ? "MMAPTEST: PASS\r\n" : "MMAPTEST: FAIL\r\n");
    for (;;) Scheduler::SleepMs(60000);
}
