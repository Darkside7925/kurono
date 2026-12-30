// the KLD block backend makes a Linux block driver, probed inside a KLD container, a disk that
// Kurono's own code can read and write. The container half (kld/lx_emul/kimpl/lx_disk.c) attaches a
// broker-owned ring and data window, then serves them from a thread.

#include "kld_broker.h"
#include "kld_auto.h"
#include "../drivers/blockdev.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../linux/ext4.h"
#include "../linux/linux_syscall.h"
#include "../linux/ls_internal.h"
#include "../shell/shell.h"
#include "pmm.h"

namespace KldDisk {

namespace {

bool      g_attached = false;
uint64_t  g_as = 0;
uint64_t  g_ring_phys = 0;
DiskRingHeader* g_hdr = nullptr;
uint8_t*  g_data = nullptr;
int       g_bdev_idx = -1;
uint64_t  g_capacity = 0;
uint32_t  g_sector = 0;
uint32_t  g_ticket = 0, g_turn = 0;   // the queue for the one slot: first come, first served
uint32_t  g_seq = 0;          // the last request posted, ours alone: the container can write the ring's copy
bool      g_owed = false;     // that request ran out of time and the container still works on it
constexpr int WAIT_MS = 3000;
// a program's read of the disk comes here with the linux layer's lock held, and the container needs that lock
// for every call it makes: it could not even start while we waited. each request took the three seconds until
// somebody broke the lock, and came late
void breathe() {
    if (LinuxSyscall::KlsHeldHere()) lsx::kls_relax_sleep_ms(1);
    else Scheduler::SleepMs(1);
}

void copy_bytes(void* dst, const void* src, uint64_t n)
{
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (uint64_t i = 0; i < n; i++) d[i] = s[i];
}

void copy_str(char* dst, const char* src, int n)
{
    int i = 0;
    for (; i < n - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

// post one request and wait for the container. returns true when the driver
// completed it without an error.
bool xfer(uint32_t op, uint64_t lba, uint32_t count, void* buf, bool write)
{
    if (!__atomic_load_n(&g_attached, __ATOMIC_ACQUIRE)) return false;
    // snapshot the backend once: Detach may null these concurrently, so never
    // re-read the globals after the attached check.
    DiskRingHeader* h = g_hdr;
    uint8_t* data = g_data;
    uint64_t capacity = g_capacity;
    uint32_t sector = g_sector;
    if (!h || !data) return false;

    uint64_t bytes = 0;
    if (op != 2) {
        if (count == 0) return false;
        bytes = (uint64_t)count * sector;
        if (bytes > (uint64_t)KLD_DISK_DATA_PAGES * 4096ull) return false;
        if (lba >= capacity || lba + count > capacity) return false;
    }

    // one request in flight: a second caller waits for its turn. it got an i/o error, for a disk that was
    // only busy. every turn ends, at the latest when its request runs out of time or the disk is gone
    const uint32_t mine = __atomic_fetch_add(&g_ticket, 1u, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&g_turn, __ATOMIC_ACQUIRE) != mine) breathe();
    struct Turn { ~Turn() { __atomic_fetch_add(&g_turn, 1u, __ATOMIC_ACQ_REL); } } turn;

    // we own the slot, so re-check the backend: Detach sets attached=false and
    // THEN waits for the queue, so either it sees our ticket and waits, or we see
    // its false here and back out before touching the ring.
    if (!__atomic_load_n(&g_attached, __ATOMIC_ACQUIRE)) return false;

    auto wait_for = [&](uint32_t seq) {
        for (int i = 0; i < WAIT_MS && __atomic_load_n(&g_attached, __ATOMIC_ACQUIRE); i++) {
            if (__atomic_load_n(&h->done_seq, __ATOMIC_ACQUIRE) == seq) return true;
            breathe();
        }
        return false;
    };
    // a request that ran out of time still owns the window: a late read puts its data there, and a write
    // posted meanwhile went to the disk with that data and was called good. so the window is touched
    // only when the container is done with the old one
    if (g_owed) {
        if (!wait_for(g_seq)) return false;
        g_owed = false;
    }

    const uint32_t seq = ++g_seq;
    if (write && bytes) copy_bytes(data, buf, bytes);
    h->req_op    = op;
    h->req_lba   = lba;
    h->req_count = count;
    h->req_bytes = (uint32_t)bytes;
    __atomic_store_n(&h->req_seq, seq, __ATOMIC_RELEASE);

    // the container's service thread polls the ring; 3 s covers a slow TCG run
    // and a queue that is still coming up.
    g_owed = !wait_for(seq);
    const bool ok = !g_owed && h->status == 0;
    if (ok && !write && bytes) copy_bytes(buf, data, bytes);
    return ok;
}

bool disk_read(void* ctx, uint64_t lba, uint32_t count, void* buf)
{
    (void)ctx;
    // the window holds 64 KB, more goes in pieces: such a read was refused as an i/o error
    const uint32_t most = KLD_DISK_DATA_PAGES * 4096u / (g_sector ? g_sector : 512u);
    for (uint8_t* b = (uint8_t*)buf; count > most; lba += most, count -= most, b += most * g_sector, buf = b)
        if (!xfer(0, lba, most, b, false)) return false;
    return xfer(0, lba, count, buf, false);
}

bool disk_write(void* ctx, uint64_t lba, uint32_t count, const void* buf)
{
    (void)ctx;
    const uint32_t most = KLD_DISK_DATA_PAGES * 4096u / (g_sector ? g_sector : 512u);
    uint8_t* b = (uint8_t*)const_cast<void*>(buf);
    for (; count > most; lba += most, count -= most, b += most * g_sector)
        if (!xfer(1, lba, most, b, true)) return false;
    return xfer(1, lba, count, b, true);
}

bool disk_flush(void* ctx)
{
    (void)ctx;
    return xfer(2, 0, 0, nullptr, false);
}

}  // namespace

int64_t Attach(uint64_t address_space, uint64_t ring_phys,
               uint64_t capacity_sectors, uint32_t sector_size)
{
    if (__atomic_load_n(&g_attached, __ATOMIC_ACQUIRE)) return KldBroker::KLD_EBUSY;
    // the ring is one header page + a 64 KiB data window; the container picked
    // the capacity and sector size from what its driver read back.
    if (capacity_sectors == 0) return KldBroker::KLD_EINVAL;
    if (sector_size != 512 && sector_size != 4096) return KldBroker::KLD_EINVAL;
    if ((capacity_sectors * sector_size) < capacity_sectors) return KldBroker::KLD_EINVAL;
    if (capacity_sectors > ~0ull / sector_size) return KldBroker::KLD_EINVAL;

    DiskRingHeader* h = (DiskRingHeader*)PMM::PhysToVirt(ring_phys);
    h->magic            = KLD_DISK_MAGIC;
    h->sector_size      = sector_size;
    h->capacity_sectors = capacity_sectors;
    h->req_seq = h->req_op = h->req_count = h->req_bytes = h->done_seq = 0;
    h->req_lba = 0;
    h->status = 0;
    h->data_pages = KLD_DISK_DATA_PAGES;
    h->pad0 = 0;

    g_hdr = h;
    g_data = (uint8_t*)PMM::PhysToVirt(ring_phys + 4096);
    g_ring_phys = ring_phys;
    g_as = address_space;
    g_capacity = capacity_sectors;
    g_sector = sector_size;
    g_seq = 0;                    // as the ring's req_seq and done_seq
    g_owed = false;

    BlockDevice d = {};
    copy_str(d.name, "kld0", (int)sizeof(d.name));
    copy_str(d.driver, "kld", (int)sizeof(d.driver));
    copy_str(d.model, "KLD container disk", (int)sizeof(d.model));
    d.capacity_lba = capacity_sectors;
    d.sector_size = sector_size;
    d.removable = false;
    d.ctx = nullptr;
    d.read = disk_read;
    d.write = disk_write;
    d.flush = disk_flush;
    g_bdev_idx = BlockDev::Register(d);
    if (g_bdev_idx < 0) {
        g_hdr = nullptr;
        g_data = nullptr;
        return KldBroker::KLD_ENOSPC;
    }

    __atomic_store_n(&g_attached, true, __ATOMIC_RELEASE);
    SerialLogger::Log("[klddisk] kernel disk = kld0, sectors=");
    {
        // capacity is 64-bit; print in decimal without LogDec's int wrap.
        char cap[24];
        int n = 0;
        uint64_t v = capacity_sectors;
        if (!v) cap[n++] = '0';
        char rev[24];
        int rn = 0;
        while (v && rn < (int)sizeof(rev)) { rev[rn++] = (char)('0' + v % 10); v /= 10; }
        while (rn) cap[n++] = rev[--rn];
        cap[n] = 0;
        SerialLogger::Log(cap);
    }
    SerialLogger::Log(" ssz=");
    SerialLogger::LogDec((int)sector_size);
    SerialLogger::Log("\r\n");
    return KldBroker::KLD_OK;
}

void Detach(uint64_t address_space)
{
    if (!__atomic_load_n(&g_attached, __ATOMIC_ACQUIRE) || g_as != address_space) return;
    // order matters: mark unattached first so no NEW request starts, then wait
    // for an in-flight one to drop the slot. The caller frees the ring + data
    // frames right after this returns, so returning while a reader still holds
    // the window would let it read freed physical frames.
    __atomic_store_n(&g_attached, false, __ATOMIC_RELEASE);
    if (g_bdev_idx >= 0) BlockDev::Unregister("kld0");
    g_bdev_idx = -1;
    // a request in flight times out on its own after 3 s; without a live
    // container nothing will complete it, so wait it out rather than racing.
    for (int i = 0; i < 3000 && __atomic_load_n(&g_turn, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_ticket, __ATOMIC_ACQUIRE); i++)
        Scheduler::SleepMs(1);
    g_hdr = nullptr;
    g_data = nullptr;
    SerialLogger::Log("[klddisk] kld0 detached (container gone)\r\n");
}

bool Attached() { return __atomic_load_n(&g_attached, __ATOMIC_ACQUIRE); }

int Index() { return g_bdev_idx; }

uint64_t AddressSpace() { return __atomic_load_n(&g_as, __ATOMIC_ACQUIRE); }

// byte-callback adapter for the kernel's ext4 driver over BlockDev. ext4 adds
// the partition offset itself, so `off` is already absolute on the disk.
static int g_fs_idx = -1;
static int fs_read_adapter(uint64_t off, uint32_t len, void* buf, void* ctx)
{
    (void)ctx;
    return BlockDev::ReadBytes(g_fs_idx, off, len, buf) ? 0 : -1;
}

// the write half of the same adapter: ext4's metadata + data writes become
// BlockDev::WriteBytes -> KldDisk::Write -> KLD_OP_DISK write on the container's
// disk.
static int fs_write_adapter(uint64_t off, uint32_t len, const void* buf, void* ctx)
{
    (void)ctx;
    return BlockDev::WriteBytes(g_fs_idx, off, len, buf) ? 0 : -1;
}

// the kernel half's own proof: read sector 0 through BlockDev and check the
// signature the virtio-blk/usb-storage test images carry. this exercises the
// whole bridge (BlockDev -> ring -> container bio -> driver -> ring -> here),
// not the container's internal path that the driver tests already cover.
//
void SelfTestEntry()
{
    static uint8_t buf[512];
    int idx = -1;
    for (int i = 0; i < 120 && idx < 0; i++) {
        if (Attached()) idx = Index();
        if (idx < 0) Scheduler::SleepMs(250);
    }
    if (idx < 0) {
        SerialLogger::Log("[kldtest] klddisk FAIL (container never attached a disk)\r\n");
        for (;;) Scheduler::SleepMs(60000);
    }

    bool ok = false;
    for (int i = 0; i < 40 && !ok; i++) {
        if (BlockDev::Read(idx, 0, 1, buf)) { ok = true; break; }
        Scheduler::SleepMs(250);
    }

    // the two block test images differ only in their 8-byte tag: virtio-blk's
    // runvblk.sh writes "KLDBLK01", usb-storage's runusbs.sh writes "KLDUSB01";
    // both then fill bytes 8..511 with (i*7+3)&0xFF. accept either tag so one
    // kernel-side self-test proves the bridge for both drivers.
    static const uint8_t sig_a[8] = { 'K', 'L', 'D', 'B', 'L', 'K', '0', '1' };
    static const uint8_t sig_b[8] = { 'K', 'L', 'D', 'U', 'S', 'B', '0', '1' };
    bool match = ok;
    bool tag_ok = false;
    for (int s = 0; s < 2 && !tag_ok; s++) {
        const uint8_t* sig = s == 0 ? sig_a : sig_b;
        bool same = true;
        for (int i = 0; i < 8; i++)
            if (buf[i] != sig[i]) { same = false; break; }
        tag_ok = same;
    }
    if (!tag_ok) match = false;
    for (int i = 8; i < 512 && match; i++)
        if (buf[i] != (uint8_t)((i * 7 + 3) & 0xFF)) match = false;

    SerialLogger::Log("[kldtest] klddisk ");
    SerialLogger::Log(match ? "PASS" : "FAIL");
    if (ok) {
        static const char hex[] = "0123456789abcdef";
        char s[17];
        for (int i = 0; i < 8; i++) { s[i * 2] = hex[(buf[i] >> 4) & 0xF]; s[i * 2 + 1] = hex[buf[i] & 0xF]; }
        s[16] = 0;
        SerialLogger::Log(" (sector0=");
        SerialLogger::Log(s);
        SerialLogger::Log(match ? " bytes=512 match" : " pattern mismatch");
        SerialLogger::Log(")");
    } else {
        SerialLogger::Log(" (kernel read of sector 0 failed)");
    }
    SerialLogger::Log("\r\n");

    // the real payoff is that mount, els and ecat reach kld0 like any block device.
    // shell commands run first against the name, and a missing superblock on usb-storage is a skip.
    const uint64_t fs_off = 2048ull * 512ull;
    bool has_fs = false;
    if (ok) {
        uint8_t magic[2] = { 0, 0 };
        has_fs = BlockDev::ReadBytes(idx, fs_off + 1024 + 56, 2, magic) &&
                 magic[0] == 0x53 && magic[1] == 0xEF;
        if (!has_fs) {
            SerialLogger::Log("[kldtest] kldfs SKIP (no ext4 at LBA 2048)\r\n");
        }
    }
    if (has_fs) {
        char out[768];
        KuronoShell::Execute("mount -t ext4 kld0 2048", out, (int)sizeof(out) - 1);
        SerialLogger::Log("[kldtest] kldfs mount: ");
        SerialLogger::Log(out);
        bool sh_mounted = Ext4::IsMounted();
        bool sh_listed = false, sh_read = false;
        if (sh_mounted) {
            KuronoShell::Execute("els /", out, (int)sizeof(out) - 1);
            for (int i = 0; out[i] && !sh_listed; i++) {
                const char* want = "hello.txt";
                int j = 0;
                while (want[j] && out[i + j] == want[j]) j++;
                if (!want[j]) sh_listed = true;
            }
            KuronoShell::Execute("ecat /hello.txt", out, (int)sizeof(out) - 1);
            const char* body = "hello from the kld container disk";
            for (int i = 0; out[i] && !sh_read; i++) {
                int j = 0;
                while (body[j] && out[i + j] == body[j]) j++;
                if (!body[j]) sh_read = true;
            }
            KuronoShell::Execute("umount", out, (int)sizeof(out) - 1);
        }
        bool shell_fs_ok = sh_mounted && sh_listed && sh_read && !Ext4::IsMounted();
        SerialLogger::Log("[kldtest] kldfs SHELL ");
        SerialLogger::Log(shell_fs_ok ? "PASS" : "FAIL");
        SerialLogger::Log(" (mount -t ext4 kld0 2048 / els / ecat)\r\n");
    }

    if (ok && has_fs) {
        g_fs_idx = idx;
        // mount READ-WRITE: the same byte adapter, now with a write half, so
        // ext4's metadata/data reach BlockDev::WriteBytes -> the container's
        // driver. the host e2fsck's the image afterwards to prove the write
        // is real on-disk, not just in a cache.
        int mr = Ext4::Mount(fs_read_adapter, fs_write_adapter, nullptr, fs_off);
        static const char want[] = "hello from the kld container disk\n";
        const int wlen = (int)sizeof(want) - 1;
        bool fs_ok = false;
        if (mr == 0) {
            Ext4Inode in;
            if (Ext4::Stat("/hello.txt", &in) == 0) {
                static uint8_t fbuf[128];
                int n = Ext4::ReadWholeFile("/hello.txt", fbuf, (uint32_t)sizeof(fbuf));
                if (n == wlen) {
                    fs_ok = true;
                    for (int i = 0; i < wlen; i++)
                        if (fbuf[i] != (uint8_t)want[i]) { fs_ok = false; break; }
                }
            }
        }
        // this writes a file through the bridge, proving the kernel can change the disk.
        // PASS waits for the file to read back, and the host e2fsck checks the image.
        bool wr_ok = false;
        int wrc = -1;
        if (mr == 0 && !Ext4::IsReadOnlyForced()) {
            static const char payload[] = "written by the kurono kld self-test\n";
            const uint32_t plen = (uint32_t)sizeof(payload) - 1;
            wrc = Ext4::WriteFile("/kldwrite.txt", payload, plen);
            if (wrc == (int)plen) {
                static uint8_t rbuf[128];
                int rn = Ext4::ReadWholeFile("/kldwrite.txt", rbuf, (uint32_t)sizeof(rbuf));
                if (rn == (int)plen) {
                    wr_ok = true;
                    for (uint32_t i = 0; i < plen; i++)
                        if (rbuf[i] != (uint8_t)payload[i]) { wr_ok = false; break; }
                }
            }
        }
        Ext4::Unmount();
        SerialLogger::Log("[kldtest] kldfs ");
        SerialLogger::Log(fs_ok ? "PASS" : "FAIL");
        SerialLogger::Log(" (ext4 @LBA2048, /hello.txt ");
        SerialLogger::Log(fs_ok ? "match" : "mount/read failed");
        SerialLogger::Log(", mount=");
        SerialLogger::LogDec(mr);
        SerialLogger::Log(")\r\n");

        if (mr == 0 && Ext4::IsReadOnlyForced()) {
            SerialLogger::Log("[kldtest] kldfswr SKIP (filesystem mounted read-only)\r\n");
        } else if (mr == 0) {
            SerialLogger::Log("[kldtest] kldfswr ");
            SerialLogger::Log(wr_ok ? "PASS" : "FAIL");
            SerialLogger::Log(" (/kldwrite.txt write+readback, WriteFile=");
            SerialLogger::LogDec(wrc);
            SerialLogger::Log(")\r\n");
        }
    }

    // hot-unplug kills the container and proves kld0 disappears. Detach waits out an
    // in-flight request before freeing the ring, and the lookup is by name.
    {
        uint64_t as = AddressSpace();
        if (as == 0) {
            SerialLogger::Log("[kldtest] kldhotplug SKIP (no container)\r\n");
        } else if (KldAuto::ReplugTest()) {
            // kurono.kld.replug=1: the container was started with "diskexit", so
            // it exits on its own ~12 s after attaching. the auto-loop then runs
            // the REAL teardown (release_container on a dead address space:
            // Detach + ring unmap + free) and relaunches it without "diskexit".
            // watch kld0 leave -> that is the unplug; then return -> the re-plug.
            //
            for (int i = 0; i < 30000 && Attached(); i++) Scheduler::SleepMs(1);
            bool gone = !Attached() && BlockDev::FindByName("kld0") == nullptr;
            SerialLogger::Log("[kldtest] kldhotplug ");
            SerialLogger::Log(gone ? "PASS (container exited, kld0 gone)\r\n"
                                   : "FAIL (container did not detach kld0)\r\n");

            // wait for the relaunched container to re-probe and re-attach kld0.
            int idx2 = -1;
            for (int i = 0; i < 60000 && idx2 < 0; i++) {
                if (Attached()) idx2 = Index();
                if (idx2 < 0) Scheduler::SleepMs(1);
            }
            bool back = idx2 >= 0 && BlockDev::FindByName("kld0") != nullptr;
            bool read_ok = false;
            if (back) {
                static uint8_t buf2[512];
                for (int i = 0; i < 40 && !read_ok; i++) {
                    if (BlockDev::Read(idx2, 0, 1, buf2)) { read_ok = true; break; }
                    Scheduler::SleepMs(250);
                }
                // same tag/pattern check the first read used.
                static const uint8_t s_a[8] = { 'K','L','D','B','L','K','0','1' };
                static const uint8_t s_b[8] = { 'K','L','D','U','S','B','0','1' };
                bool tag = false;
                for (int s = 0; s < 2 && !tag; s++) {
                    const uint8_t* sig = s == 0 ? s_a : s_b;
                    bool same = true;
                    for (int i = 0; i < 8; i++) if (buf2[i] != sig[i]) { same = false; break; }
                    tag = same;
                }
                if (!tag) read_ok = false;
                for (int i = 8; i < 512 && read_ok; i++)
                    if (buf2[i] != (uint8_t)((i * 7 + 3) & 0xFF)) read_ok = false;
            }
            SerialLogger::Log("[kldtest] kldreplug ");
            if (back && read_ok) {
                SerialLogger::Log("PASS (relaunched container re-attached kld0, read ok)\r\n");
            } else {
                SerialLogger::Log("FAIL (back=");
                SerialLogger::Log(back ? "1" : "0");
                SerialLogger::Log(" read=");
                SerialLogger::Log(read_ok ? "1" : "0");
                SerialLogger::Log(")\r\n");
            }
        } else {
            KldBroker::ReleaseAddressSpace(as);
            for (int i = 0; i < 3000 && Attached(); i++) Scheduler::SleepMs(1);

            bool gone = BlockDev::FindByName("kld0") == nullptr;
            // resolve the name at call time (post-kill): if kld0 is really gone
            // the lookup finds nothing and the read is refused. that is the
            // by-name read, not the compacted index.
            int bi = -1;
            for (int i = 0; i < BlockDev::Count() && bi < 0; i++) {
                BlockDevice* d = BlockDev::Get(i);
                if (d && d->name[0] == 'k' && d->name[1] == 'l' && d->name[2] == 'd' &&
                    d->name[3] == '0' && d->name[4] == 0)
                    bi = i;
            }
            bool no_read = true;
            if (bi >= 0) {
                static uint8_t scratch[512];
                no_read = !BlockDev::Read(bi, 0, 1, scratch);
            }

            SerialLogger::Log("[kldtest] kldhotplug ");
            if (gone && no_read) {
                SerialLogger::Log("PASS (kld0 gone, read refused)\r\n");
            } else {
                SerialLogger::Log("FAIL (gone=");
                SerialLogger::Log(gone ? "1" : "0");
                SerialLogger::Log(" read_refused=");
                SerialLogger::Log(no_read ? "1" : "0");
                SerialLogger::Log(")\r\n");
            }
        }
    }

    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace KldDisk

// end of file.
