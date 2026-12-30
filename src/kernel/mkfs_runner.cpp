// kurono.mkfstest=1 is a QEMU-only check of the kernel ext4 formatter. It finds the KURONO-LINUX GPT
// partition (QEMU disks only) and formats it with Ext4Mkfs::Format. Then it mounts the fresh volume,
// lays down the ext4test fixture (the pattern files that the ext4img.sh volume normally carries), runs
// Ext4Bench and /usr/bin/ext4test, and unmounts cleanly.

#include "mkfs_runner.h"
#include "../fs/ext4_mkfs.h"
#include "../fs/ext4_bench.h"
#include "../fs/ext4_part.h"
#include "../linux/ext4.h"
#include "../drivers/blockdev.h"
#include "../drivers/nvme.h"
#include "../drivers/serial.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../system/kos.h"
#include "elf_loader.h"
#include "userspace.h"

namespace {

bool cmd_has_token(const char* cmd, const char* tok) {
    if (!cmd || !tok) return false;
    size_t n = strlen(tok);
    const char* p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        const char* s = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if ((size_t)(p - s) == n && memcmp(s, tok, n) == 0) return true;
    }
    return false;
}

uint32_t cmd_value_u32(const char* cmd, const char* key, uint32_t def) {
    if (!cmd || !key) return def;
    size_t kl = strlen(key);
    const char* p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        const char* s = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if ((size_t)(p - s) > kl && memcmp(s, key, kl) == 0 && s[kl] == '=') {
            uint32_t v = 0;
            const char* q = s + kl + 1;
            while (*q >= '0' && *q <= '9') { v = v * 10u + (uint32_t)(*q - '0'); q++; }
            return v;
        }
    }
    return def;
}

Spinlock g_mk_lock;
int g_mk_bd = -1;

int mk_read(uint64_t off, uint32_t len, void* buf, void*) {
    SpinLockCpuGuard g(g_mk_lock);
    return BlockDev::ReadBytes(g_mk_bd, off, len, buf) ? 0 : -1;
}

int mk_write(uint64_t off, uint32_t len, const void* buf, void*) {
    SpinLockCpuGuard g(g_mk_lock);
    return BlockDev::WriteBytes(g_mk_bd, off, len, buf) ? 0 : -1;
}

bool mk_flush(void*) {
    return BlockDev::Flush(g_mk_bd);
}

void mk_progress(uint32_t pct, void*) {
    if (pct == 0 || pct == 50 || pct == 100) {
        SerialLogger::Log("[mkfs] progress ");
        SerialLogger::LogDec((int)pct);
        SerialLogger::Log("%\r\n");
    }
}

[[noreturn]] void mk_idle() {
    for (;;) Scheduler::SleepMs(60000);
}

bool write_pattern(const char* path, uint32_t id, uint32_t size) {
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(size ? size : 1);
    if (!b) return false;
    for (uint32_t i = 0; i < size; i++)
        b[i] = (uint8_t)(i * 7u + (i >> 10) * 13u + id * 29u + 3u);
    int w = Ext4::WriteFile(path, b, size);
    KernelHeap::Free(b);
    return w == (int)size;
}

// the ext4img.sh fixture: /e4p{0..3}.bin, /e4seq.bin, /e4d/s0..s7, /e4w{0,1}.dat
bool build_fixture() {
    static const uint32_t pat_size[4] = { 5000, 70000, 300000, 1500000 };
    for (uint32_t id = 0; id < 4; id++) {
        char path[16];
        path[0] = '/'; path[1] = 'e'; path[2] = '4'; path[3] = 'p';
        path[4] = (char)('0' + id);
        path[5] = '.'; path[6] = 'b'; path[7] = 'i'; path[8] = 'n'; path[9] = 0;
        if (!write_pattern(path, id, pat_size[id])) return false;
    }
    uint8_t* seq = (uint8_t*)KernelHeap::Alloc(102400);
    if (!seq) return false;
    for (uint32_t i = 0; i < 102400; i++) seq[i] = (uint8_t)((i / 512) & 255);
    bool ok = Ext4::WriteFile("/e4seq.bin", seq, 102400) == 102400;
    KernelHeap::Free(seq);
    if (!ok) return false;
    if (Ext4::Mkdir("/e4d", 0755) != 0) return false;
    for (uint32_t k = 0; k < 8; k++) {
        uint32_t n = 64u + 100u * k;
        uint8_t* b = (uint8_t*)KernelHeap::Alloc(n);
        if (!b) return false;
        for (uint32_t i = 0; i < n; i++) b[i] = (uint8_t)(i * 3u + k);
        char path[16];
        path[0] = '/'; path[1] = 'e'; path[2] = '4'; path[3] = 'd'; path[4] = '/'; path[5] = 's';
        path[6] = (char)('0' + k);
        path[7] = 0;
        int w = Ext4::WriteFile(path, b, n);
        KernelHeap::Free(b);
        if (w != (int)n) return false;
    }
    if (Ext4::CreateFile("/e4w0.dat", 0644) != 0) return false;
    if (Ext4::CreateFile("/e4w1.dat", 0644) != 0) return false;
    return true;
}

[[noreturn]] void mkfstest_entry() {
    Scheduler::SleepMs(3000);
    static Ext4PartLoc loc;
    if (Ext4Part::FindNamed("KURONO-LINUX", &loc) != 0) {
        SerialLogger::Log("MKFSTEST: FAIL no KURONO-LINUX partition\r\n");
        mk_idle();
    }
    BlockDevice* d = BlockDev::Get(loc.bd);
    if (!d || !(d->model[0] == 'Q' && d->model[1] == 'E' &&
                d->model[2] == 'M' && d->model[3] == 'U')) {
        SerialLogger::Log("MKFSTEST: FAIL refused: volume disk is not a qemu disk\r\n");
        mk_idle();
    }
    if (NVMe::WriteGuardOn()) {
        NVMe::SetWriteGuard(false);
        SerialLogger::Log("[mkfs] write guard off for the test partition\r\n");
    }
    g_mk_bd = loc.bd;
    uint64_t bytes = loc.sectors * (uint64_t)loc.sector_size;
    Ext4DevOps dev;
    memset(&dev, 0, sizeof(dev));
    dev.read = mk_read;
    dev.write = mk_write;
    dev.flush = mk_flush;
    dev.ctx = nullptr;
    dev.part_offset = loc.byte_offset();
    dev.dev_id = (uint32_t)loc.bd + 1;
    Ext4MkfsOpts o;
    memset(&o, 0, sizeof(o));
    o.label = "KURONO-DATA";
    o.block_size = 4096;
    o.inode_ratio = 16384;
    o.journal = true;

    int rc = Ext4Mkfs::Format(dev, bytes, o, mk_progress, nullptr);
    SerialLogger::Log("MKFSTEST: format rc=");
    SerialLogger::LogDec(rc);
    SerialLogger::Log(" bytes=");
    SerialLogger::LogDec((int)(bytes >> 20));
    SerialLogger::Log(" MiB\r\n");
    if (rc != 0) { SerialLogger::Log("MKFSTEST: FAIL\r\n"); mk_idle(); }

    int mrc = Ext4::Mount(mk_read, mk_write, nullptr, loc.byte_offset(), mk_flush, nullptr);
    if (mrc != 0) {
        SerialLogger::Log("MKFSTEST: FAIL mount rc=");
        SerialLogger::LogDec(mrc);
        SerialLogger::Log("\r\n");
        mk_idle();
    }
    bool fx = build_fixture();
    SerialLogger::Log(fx ? "MKFSTEST: fixture PASS\r\n" : "MKFSTEST: fixture FAIL\r\n");

    bool bok = Ext4Bench::Run();
    SerialLogger::Log(bok ? "MKFSTEST: bench PASS\r\n" : "MKFSTEST: bench FAIL\r\n");

    uint32_t secs = cmd_value_u32(Kos::Cmdline(), "kurono.mkfstest.secs", 15);
    char secs_s[12];
    int sn = 0;
    if (secs == 0) secs = 1;
    uint32_t tv = secs;
    char tmp[12]; int tn = 0;
    while (tv) { tmp[tn++] = (char)('0' + (tv % 10u)); tv /= 10u; }
    while (tn) secs_s[sn++] = tmp[--tn];
    secs_s[sn] = 0;

    int trc = -1;
    Process* p = ElfLoader::LoadELF64FromVFS("/usr/bin/ext4test", "ext4test");
    if (!p) {
        SerialLogger::Log("MKFSTEST: FAIL load /usr/bin/ext4test\r\n");
    } else {
        const char* av[3] = { "ext4test", secs_s, nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        trc = Userspace::RunProcessWithArgs(p, av, envp);
        SerialLogger::Log("MKFSTEST: ext4test rc=");
        SerialLogger::LogDec(trc);
        SerialLogger::Log("\r\n");
    }

    Ext4::Unmount();
    SerialLogger::Log("MKFSTEST: unmounted\r\n");
    bool ok = (rc == 0 && mrc == 0 && fx && bok && trc == 0);
    SerialLogger::Log(ok ? "MKFSTEST: PASS\r\n" : "MKFSTEST: FAIL\r\n");
    mk_idle();
}

}  // namespace

void MkfsRunnerMaybeSpawn() {
    if (!cmd_has_token(Kos::Cmdline(), "kurono.mkfstest=1")) return;
    Scheduler::SpawnKernelProcess("mkfstest", mkfstest_entry, PRIO_NORMAL, 64, 32 * 1024);
}
