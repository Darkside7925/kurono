#include "persist.h"
#include "vfs_walk.h"
#include "../system/kos.h"       // boot flags for the persist tests
#include "../system/power.h"     // the saver
#include "../drivers/nvme.h"
#include "../drivers/disklog.h"
#include "../drivers/timer.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"
#include "../drivers/serial.h"
#include "../proc/kernel_locks.h"   // g_vfs_lock
#include "kfs.h"
#include "pathbuf.h"
#include "kvfs.h"
#include "datafs.h"              // the data volume: served roots are not snapshotted to KFS
#include "../proc/scheduler.h"   // CondResched in the restore walk

//  raw-sector persistence - see persist.h. all i/o goes through a single page
//  aligned bounce buffer (PMM::AllocBytes hands out page-aligned, identity-mapped
//  frames) because nvme read/write here use prp1 only, so one command moves at
//  most one 4096-byte page.

bool g_kfs_direct = true;   // kurono.kfsdirect=0: reads of whole blocks go through the bounce buffer
namespace {
    const uint32_t KPS_MAGIC    = 0x4B505331u;  // "KPS1"
    const uint32_t KPS_VERSION  = 1u;
    const uint64_t KPS_HDR_LBA  = 0;            // header lives in the first sector
    const uint64_t KPS_DATA_OFF = 4096;         // blob starts at byte offset 4096

    struct KpsHeader {
        uint32_t magic;
        uint32_t version;
        uint32_t length;    // blob byte length
        uint32_t crc;       // crc32 of the blob
    };

    // standard crc32 (poly 0xedb88320), table-free to keep the footprint tiny.
    uint32_t crc32(const uint8_t* p, uint32_t n) {
        uint32_t c = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < n; i++) {
            c ^= p[i];
            for (int k = 0; k < 8; k++)
                c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
        }
        return ~c;
    }

    // lbas spanned by one 4096-byte page on this controller.
    uint32_t lbas_per_page() {
        uint32_t sz = NVMe::GetLBASize();
        if (!sz) sz = 512;
        uint32_t n = 4096u / sz;
        return n ? n : 1;
    }
}

// where the store lives: the preallocated contiguous KURONO.KFS file whenever the
// KURONO partition is open (guard on or off); else, on a qemu controller with the
// guard off and no partition table, the whole disk from lba 0 (raw test disks,
// relbatch). a real disk is never a raw store.
namespace {
    // a disk that carries a partition table is never the raw store. an unguarded
    // session (qemu) that has just installed kurono onto its only nvme disk would
    // otherwise format the new gpt away on its next autosave: seen when the
    // setup's linux download ran user programs past the 120 s autosave. a raw
    // store disk has no gpt at lba 1 and no mbr partition entries.
    volatile bool g_raw_blocked = false;   // BlockRawStore: an install started
    // the KURONO.KFS this session may use after an install starts: the one it already
    // had, or none for a live usb session. without the pin, a live session's autosave
    // could write its files into the new install.
    volatile uint64_t g_kfs_pin_lba = 0, g_kfs_pin_len = 0;
    bool g_part_known = false, g_part_cached = false;
    uint64_t g_part_t = 0;
    bool raw_disk_partitioned_read();
    // kfs_rd / kfs_wr reach this per block: the disk is read at most every 2 s,
    // and once a table is seen the answer stays yes
    bool raw_disk_partitioned() {
        if (__atomic_load_n(&g_raw_blocked, __ATOMIC_ACQUIRE)) return true;
        uint64_t now = Timer::GetRealMs64();
        if (g_part_known && (g_part_cached || now - g_part_t < 2000)) return g_part_cached;
        bool p = raw_disk_partitioned_read();
        g_part_cached = p; g_part_known = true; g_part_t = now;
        return p;
    }
    bool raw_disk_partitioned_read() {
        uint32_t lsz = NVMe::GetLBASize();
        if (lsz < 512 || lsz > 4096) lsz = 512;
        uint8_t* b = (uint8_t*)PMM::AllocBytes(8192);
        if (!b) return g_part_cached;   // no memory now: keep the last answer
        bool part = true;   // a disk that cannot be read counts as partitioned
        if (NVMe::Read(0, 2, b)) {
            part = false;
            const uint8_t* l1 = b + lsz;
            static const char gpt[8] = { 'E','F','I',' ','P','A','R','T' };
            bool g = true;
            for (int i = 0; i < 8; i++) if (l1[i] != (uint8_t)gpt[i]) { g = false; break; }
            bool mbr = b[510] == 0x55 && b[511] == 0xAA &&
                       (b[446 + 4] || b[462 + 4] || b[478 + 4] || b[494 + 4]);
            part = g || mbr;
        }
        PMM::FreeBytes(b, 8192);
        static bool said = false;
        if (part && !said) {
            said = true;
            SerialLogger::Log("[persist] the unguarded nvme disk has a partition table: no raw store on it\r\n");
        }
        return part;
    }
    // the raw store, which is the whole disk from lba 0, is only for qemu test disks. That means a
    // qemu controller, the guard off, and no partition table. A real disk is never treated as one,
    // whatever its contents, so a blank or table-less real disk is safe too. This check is the line
    // that keeps persist off a real disk, now that the guard is off by default.
    bool raw_store_ok() {
        return !DiskLog::LiveUsb() && NVMe::IsDetected() && NVMe::IsQemu() && !NVMe::WriteGuardOn() && !raw_disk_partitioned();
    }
    // uses KURONO.KFS in the KURONO partition whenever DiskLog found one, with the guard on or
    // off. Otherwise it uses the raw store, where that is allowed.
    bool kfs_target(uint64_t* base_lba, uint64_t* blocks4k) {
        uint64_t lba = 0, bytes = 0;
        if (DiskLog::KfsFile(&lba, &bytes)) {
            if (__atomic_load_n(&g_raw_blocked, __ATOMIC_ACQUIRE) &&
                (lba != g_kfs_pin_lba || bytes != g_kfs_pin_len)) return false;   // a new install's KURONO.KFS
            *base_lba = lba; *blocks4k = bytes / 4096u;
            return *blocks4k >= 64;
        }
        if (!NVMe::IsDetected()) return false;
        if (!raw_store_ok()) return false;
        *base_lba = 0; *blocks4k = 0; return true;
    }
    bool blob_ok() { return raw_store_ok(); }
}

void PersistStore::BlockRawStore() {
    if (__atomic_load_n(&g_raw_blocked, __ATOMIC_ACQUIRE)) return;
    uint64_t lba = 0, bytes = 0;
    if (!DiskLog::KfsFile(&lba, &bytes)) { lba = 0; bytes = 0; }
    g_kfs_pin_lba = lba; g_kfs_pin_len = bytes;   // before the flag: kfs_target reads the pin after it
    if (!__atomic_exchange_n(&g_raw_blocked, true, __ATOMIC_ACQ_REL))
        SerialLogger::Log(bytes ? "[persist] an install is writing a partition table: no raw store for the rest of this boot, saves stay on this session's own KURONO.KFS\r\n"
                                : "[persist] an install is writing a partition table: no raw store and no new KURONO.KFS for the rest of this boot\r\n");
}

bool PersistStore::Available() {
    uint64_t b, n;
    return kfs_target(&b, &n);
}

void PersistStore::Describe(char* out, int cap) {
    if (!out || cap < 2) return;
    int p = 0;
    auto app = [&](const char* s) { while (*s && p < cap - 1) out[p++] = *s++; out[p] = 0; };
    auto dec = [&](uint64_t v) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k && p < cap - 1) out[p++] = t[--k]; out[p] = 0; };
    out[0] = 0;
    uint64_t lba = 0, blocks = 0;
    if (!NVMe::IsDetected() && !DiskLog::LiveUsb()) { app("unavailable (no nvme)"); return; }
    if (!kfs_target(&lba, &blocks)) {
        if (NVMe::WriteGuardOn()) app("unavailable (guarded disk): ");
        else if (!NVMe::IsQemu()) app("unavailable (no KURONO.KFS; a real disk is never a raw store): ");
        else app("unavailable (disk with a partition table and no KURONO.KFS): ");
        app(DiskLog::KfsStatus());
        return;
    }
    if (blocks == 0) { app("raw disk store from lba 0 (qemu test disk, no partition table)"); return; }
    app("KFS volume on KURONO.KFS lba "); dec(lba); app(" size "); dec(blocks * 4096u >> 20); app(" MB");
}

bool PersistStore::Save(const uint8_t* blob, uint32_t len) {
    if (!blob_ok() || !blob || len == 0) return false;

    const uint32_t per      = lbas_per_page();
    const uint64_t data_lba  = KPS_DATA_OFF / NVMe::GetLBASize();  // 4096/512 = 8
    const uint32_t MAXCHUNK  = NVMe::MaxTransferBytes();           // ~2mb per command via the prp list

    // one big page-aligned, physically-contiguous bounce so a whole multi-mb blob
    // goes out in a handful of commands instead of hundreds of 4kb ones.
    uint8_t* bounce = (uint8_t*)PMM::AllocBytes(MAXCHUNK);
    if (!bounce) return false;

    bool ok = true;
    uint32_t off = 0;
    uint64_t lba = data_lba;
    while (off < len) {
        uint32_t chunk = len - off;
        if (chunk > MAXCHUNK) chunk = MAXCHUNK;
        uint32_t pages  = (chunk + 4095) / 4096;       // round up to whole pages
        memset(bounce, 0, pages * 4096);               // zero-pad the trailing partial page
        memcpy(bounce, blob + off, chunk);
        if (!NVMe::Write(lba, pages * per, bounce)) { ok = false; break; }
        off += chunk;
        lba += (uint64_t)pages * per;
    }

    if (ok) {
        // commit the header LAST: a torn blob write then fails the crc check on
        // load (falls back to the default tree) instead of advertising garbage.
        KpsHeader hdr;
        hdr.magic   = KPS_MAGIC;
        hdr.version = KPS_VERSION;
        hdr.length  = len;
        hdr.crc     = crc32(blob, len);
        memset(bounce, 0, 4096);
        memcpy(bounce, &hdr, sizeof(hdr));
        ok = NVMe::Write(KPS_HDR_LBA, per, bounce);
        NVMe::Flush();
    }

    PMM::FreeBytes(bounce, MAXCHUNK);
    if (ok) {
        SerialLogger::Log("[persist] saved "); SerialLogger::LogDec((int)len);
        SerialLogger::Log(" bytes to raw nvme store\r\n");
    }
    return ok;
}

bool PersistStore::Load(uint8_t* buf, uint32_t maxlen, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    if (!blob_ok() || !buf) return false;

    const uint32_t per      = lbas_per_page();
    const uint64_t data_lba  = KPS_DATA_OFF / NVMe::GetLBASize();
    const uint32_t MAXCHUNK  = NVMe::MaxTransferBytes();

    uint8_t* bounce = (uint8_t*)PMM::AllocBytes(MAXCHUNK);
    if (!bounce) return false;

    // read + validate the header. a fresh / foreign disk fails the magic check.
    if (!NVMe::Read(KPS_HDR_LBA, per, bounce)) { PMM::FreeBytes(bounce, MAXCHUNK); return false; }
    KpsHeader hdr;
    memcpy(&hdr, bounce, sizeof(hdr));
    if (hdr.magic != KPS_MAGIC || hdr.length == 0 || hdr.length > maxlen) {
        PMM::FreeBytes(bounce, MAXCHUNK);
        return false;
    }

    // read the blob back in big (multi-page) chunks.
    bool ok = true;
    uint32_t off = 0;
    uint64_t lba = data_lba;
    while (off < hdr.length) {
        uint32_t chunk = hdr.length - off;
        if (chunk > MAXCHUNK) chunk = MAXCHUNK;
        uint32_t pages = (chunk + 4095) / 4096;
        if (!NVMe::Read(lba, pages * per, bounce)) { ok = false; break; }
        memcpy(buf + off, bounce, chunk);
        off += chunk;
        lba += (uint64_t)pages * per;
    }
    PMM::FreeBytes(bounce, MAXCHUNK);
    if (!ok) return false;

    // reject a torn / corrupt blob rather than feeding garbage to deserialize.
    if (crc32(buf, hdr.length) != hdr.crc) return false;

    if (out_len) *out_len = hdr.length;
    SerialLogger::Log("[persist] loaded "); SerialLogger::LogDec((int)hdr.length);
    SerialLogger::Log(" bytes from raw nvme store\r\n");
    return true;
}

// KFS-backed persistence (the real-filesystem replacement for the raw blob)
//  the on-disk store is now a real Kurono filesystem: the kvfs user-data subtrees
//  are mirrored to it as ACTUAL files + dirs (browsable, fuse-mountable later)
//  instead of one opaque blob.
static bool data_owned(const char* path);   // the data volume holds this root

namespace {
    uint32_t kfs_lbs() { uint32_t s = DiskLog::LbaSize(); return s >= 512 && s <= 4096 ? s : 512; }
    bool store_flush() { return DiskLog::LiveUsb() ? DiskLog::BackingFlush() : NVMe::FlushSleeping(); }
    bool kfs_rd(uint64_t block, uint32_t count, void* buf, void*) {
        uint64_t base, n;
        if (!kfs_target(&base, &n)) return false;
        if (n && (block >= n || (uint64_t)count > n - block)) return false;   // past the file end
        uint32_t per = 4096u / kfs_lbs();
        return DiskLog::BackingRead(base + block * per, count * per, buf);
    }
    bool kfs_wr(uint64_t block, uint32_t count, const void* buf, void*) {
        uint64_t base, n;
        if (!kfs_target(&base, &n)) return false;
        if (n && (block >= n || (uint64_t)count > n - block)) return false;   // past the file end
        uint32_t per = 4096u / kfs_lbs();
        return DiskLog::BackingWrite(base + block * per, count * per, buf);
    }

    void path_join(char* out, int cap, const char* dir, const char* name) {
        int p = 0;
        for (int i = 0; dir[i] && p < cap - 1; i++) out[p++] = dir[i];
        if (p == 0 || out[p - 1] != '/') { if (p < cap - 1) out[p++] = '/'; }
        for (int i = 0; name[i] && p < cap - 1; i++) out[p++] = name[i];
        out[p] = 0;
    }

    //  how many items the last save_subtree could not write, and the first such path.
    //  SaveTree reads these to fail the save loudly instead of committing a partial
    //  snapshot (and stamping its fingerprint, which would stop any retry).
    uint32_t g_save_dropped = 0;
    char     g_save_first_drop[256];
    void note_drop(const char* path) {
        if (g_save_dropped == 0) {
            int i = 0;
            for (; path && path[i] && i < (int)sizeof(g_save_first_drop) - 1; i++) g_save_first_drop[i] = path[i];
            g_save_first_drop[i] = 0;
        }
        g_save_dropped++;
    }

    // scratch trees (a store trial layer) are temporary: never save or restore them
    bool trial_path(const char* path) {
        const char* p = "/apps/alpine/trial";
        int i = 0;
        for (; p[i] && path && path[i] == p[i]; i++) {}
        return p[i] == 0 && (!path[i] || path[i] == '/');
    }
    bool scratch_path(const char* path) {
        // the MEDIA files stay where they are, on the partition
        return (path && path[0] == '/' && KVFS::IsMedia(path)) || trial_path(path);
    }

    // mirrors a KVFS subtree into the mounted KFS volume and sizes the child list to the
    // directory. Real symlinks stay symlinks only in datafs mode. kurono.datafs=kfs takes the
    // plain KFS path.
    bool g_save_keep_links = false;

    //  top=true for the persisted roots: /home, /etc, /apps... are KVFS compat
    //  symlinks into /kurono, so follow them once and store the real tree. Below
    //  that, in datafs mode use nofollow so a real symlink stays a symlink in KFS
    //  instead of being materialised as a copy of its target.
    bool save_subtree(const char* path, bool top = true) {
        if (scratch_path(path)) return true;
        KVFSNode* node = (top || !g_save_keep_links) ? KVFS::Resolve(path) : KVFS::ResolveNoFollow(path);
        if (node && node->type == KVFS_SYMLINK) {
            // store the symlink target so the compat overlay survives reboots even
            // if InstallCanonicalLayout were ever skipped (defence in depth).
            if (!KFS::Symlink(path, node->link_target)) { note_drop(path); return false; }
            return true;
        }
        if (KVFS::IsDir(path)) {
            bool ok = KFS::Mkdirs(path);
            if (!ok) note_drop(path);
            int cap = node ? node->child_count : 0;
            if (cap <= 0) return ok;
            int n = 0;
            KVFSEntry* kids = KVFS::ListCopy(path, &n);
            if (!kids) { note_drop(path); return false; }
            for (int i = 0; i < n; i++) {
                // a path component can be up to 4 KB (linux PATH_MAX); heap-alloc
                // the join buffer so deep trees don't blow the recursion stack.
                char* child = (char*)KernelHeap::Alloc(4096);
                if (!child) { ok = false; note_drop(path); continue; }
                path_join(child, 4096, path, kids[i].name);
                if (!save_subtree(child, false)) ok = false;
                KernelHeap::Free(child);
            }
            KernelHeap::Free(kids);
            return ok;
        } else if (KVFS::IsFile(path)) {
            int sz = KVFS::GetFileSize(path);
            // kfs v2 extents have no ~4 mb file cap, only free disk space, so mirror whatever
            // kvfs holds.
            if (sz < 0) { note_drop(path); return false; }
            if (sz == 0) { if (!KFS::WriteFile(path, "", 0)) { note_drop(path); return false; } return true; }
            // a plain in-memory file: write straight from the node's own buffer. copying it into a
            // temporary heap block first (a 174 mb block for libxul) corrupted the ready queue right
            // before firefox started.
            if (node && node->type == KVFS_FILE && node->content && !node->dev_read && node->size == (uint32_t)sz) {
                if (!KFS::WriteFile(path, node->content, (uint64_t)(uint32_t)sz)) { note_drop(path); return false; }
                return true;
            }
            uint8_t* buf = (uint8_t*)KernelHeap::Alloc((uint32_t)sz);
            if (!buf) { note_drop(path); return false; }
            bool ok = false;
            if (KVFS::ReadFile(path, buf, (uint32_t)sz) == sz)
                ok = KFS::WriteFile(path, buf, (uint64_t)(uint32_t)sz);
            KernelHeap::Free(buf);
            if (!ok) note_drop(path);
            return ok;
        }
        return true;
    }

    // the save is copy on write. Changed data goes to blocks that the snapshot on disk does not
    // use, a file that did not change keeps its blocks, and one superblock write switches over
    // to the new snapshot. Never erase the volume before writing it again: a power cut in
    // between loses all of it.
    bool under(const char* path, const char* dir) {
        int i = 0; while (dir[i] && path[i] == dir[i]) i++;
        return !dir[i] && (!path[i] || path[i] == '/');
    }
    bool str_eq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

    //  KFS (the snapshot in use) is read under g_vfs_lock like every lazy file read: they
    //  share its bounce buffer.
    int64_t old_read(const char* path, uint64_t off, void* buf, uint32_t len) {
        SpinLockCpuGuard g(g_vfs_lock);
        return KFS::ReadFileAt(path, off, buf, len);
    }
    bool old_inode(const char* path, KFSInode* out) {
        SpinLockCpuGuard g(g_vfs_lock);
        return KFS::GetInode(path, out);
    }

    //  the bytes come through an open handle: a program that rewrites, truncates or
    //  deletes the file meanwhile cannot leave the save reading freed memory, which
    //  writing straight from the node buffer did.
    const uint32_t COW_CHUNK = 256u * 1024u;
    uint8_t *g_cow_new = nullptr, *g_cow_old = nullptr;
    int64_t fd_stream(void* ctx, uint64_t off, void* buf, uint32_t len) {
        if (len > COW_CHUNK) len = COW_CHUNK;
        Scheduler::CondResched();
        return KVFS::ReadHandleAt(*(int*)ctx, (uint32_t)off, len, buf);
    }
    bool same_as_saved(int fd, const char* path, uint32_t size) {
        for (uint32_t off = 0; off < size; ) {
            uint32_t n = size - off < COW_CHUNK ? size - off : COW_CHUNK;
            Scheduler::CondResched();
            if (KVFS::ReadHandleAt(fd, off, n, g_cow_new) != (int)n) return false;
            if (old_read(path, off, g_cow_old, n) != (int64_t)n) return false;
            if (memcmp(g_cow_new, g_cow_old, n) != 0) return false;
            off += n;
        }
        return true;
    }

    uint32_t g_cow_shared = 0;
    bool g_cow_blind = false;   // a folder could not be listed: what it holds is unknown
    // the file cannot be read now: the new snapshot keeps the version the old one has
    bool keep_old(const char* path) {
        KFSInode old;
        return !KFSNext::OutOfSpace() && old_inode(path, &old) && old.type == KFS_FILE && KFSNext::Share(path, &old);
    }
    bool cow_file(const char* path, const KVFSStatInfo& si) {
        KFSInode old;
        bool have_old = old_inode(path, &old) && old.type == KFS_FILE && old.size == si.size;
        int fd = KVFS::Open(path, 1);   // read
        if (fd < 0) { keep_old(path); return false; }
        bool ok;
        // a lazy file still at the path it was loaded from is the saved one
        bool shared = have_old && si.size > KFS_INLINE_MAX &&
                      (KVFS::LazyBacking(fd, path) || same_as_saved(fd, path, (uint32_t)si.size));
        if (shared) { ok = KFSNext::Share(path, &old); g_cow_shared++; }
        else        ok = KFSNext::WriteStream(path, si.size, fd_stream, &fd);
        KVFS::Close(fd);
        if (!ok && !shared) keep_old(path);
        return ok;
    }

    //  /etc as programs see it (/system/etc) is laid out fresh at every boot, so only what
    //  differs from that is user data. these are generated or belong to the system
    //  image: a saved copy would outlive the update that replaces them.
    const char* const SYS_ETC = "/system/etc";
    bool sys_etc_skip(const char* path) {
        static const char* const skip[] = {
            "/system/etc/ssl", "/system/etc/fonts", "/system/etc/dbus-1", "/system/etc/kurono",
            "/system/etc/ld.so.cache", "/system/etc/ld.so.conf.d/kurono.conf",
            "/system/etc/resolv.conf", "/system/etc/machine-id", "/system/etc/os-release",
            "/system/etc/localtime", "/system/etc/timezone", "/system/etc/TZ",
            "/system/etc/hostname", "/system/etc/deepseek.key" };
        for (const char* s : skip) if (under(path, s)) return true;
        return false;
    }
    struct EtcBase { uint64_t path, sum; };
    EtcBase* g_etc_base = nullptr;
    int      g_etc_n = 0, g_etc_cap = 0;

    uint64_t hash_str(const char* s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ull; } return h; }
    uint64_t hash_file(const char* path) {
        uint64_t h = 1469598103934665603ull;
        int sz = KVFS::GetFileSize(path);
        if (sz <= 0) return h;
        uint8_t* b = (uint8_t*)KernelHeap::Alloc((uint32_t)sz);
        if (!b) return 0;
        int n = KVFS::ReadFile(path, b, (uint32_t)sz);
        for (int i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
        KernelHeap::Free(b);
        return h;
    }
    bool etc_unchanged(const char* path) {
        uint64_t ph = hash_str(path);
        for (int i = 0; i < g_etc_n; i++) if (g_etc_base[i].path == ph) return g_etc_base[i].sum == hash_file(path);
        return false;
    }
    void etc_baseline(const char* dir) {
        KVFSNode* node = KVFS::Resolve(dir);
        int cap = node && node->is_dir() ? node->child_count : 0;
        if (cap <= 0) return;
        int n = 0;
        KVFSEntry* kids = KVFS::ListCopy(dir, &n);
        if (!kids) return;
        for (int i = 0; i < n; i++) {
            PathBuf child;
            if (!child.ok()) continue;
            path_join(child, KVFS_MAX_PATH, dir, kids[i].name);
            if (sys_etc_skip(child)) continue;
            if ((kids[i].type == KVFS_DIR || kids[i].type == KVFS_MOUNTPOINT)) { etc_baseline(child); continue; }
            if (kids[i].type != KVFS_FILE) continue;
            if (g_etc_n == g_etc_cap) {
                int nc = g_etc_cap ? g_etc_cap * 2 : 64;
                EtcBase* nb = (EtcBase*)KernelHeap::Alloc((uint32_t)nc * sizeof(EtcBase));
                if (!nb) break;
                for (int k = 0; k < g_etc_n; k++) nb[k] = g_etc_base[k];
                if (g_etc_base) KernelHeap::Free(g_etc_base);
                g_etc_base = nb; g_etc_cap = nc;
            }
            g_etc_base[g_etc_n++] = { hash_str(child), hash_file(child) };
        }
        KernelHeap::Free(kids);
    }

    // apps that did not fit this save: left out so that the user's files are saved
    constexpr int LEFT_MAX = 16;
    char g_left[LEFT_MAX][96];
    int  g_nleft = 0;
    bool left_out(const char* path) {
        for (int i = 0; i < g_nleft; i++) {
            int k = 0;
            while (g_left[i][k] && path[k] == g_left[i][k]) k++;
            if (!g_left[i][k] && (!path[k] || path[k] == '/')) return true;
        }
        return false;
    }

    bool cow_subtree(const char* path, bool top) {
        if (scratch_path(path) || left_out(path)) return true;
        KVFSStatInfo si;
        // the roots are compat links into /kurono: follow those, keep every other link a link
        if (KVFS::StatInfo(path, &si, !top) != KVFS_OK) return true;   // gone since it was listed
        bool etc = under(path, SYS_ETC);
        if (etc && sys_etc_skip(path)) return true;
        bool ok;
        if (si.type == KVFS_SYMLINK) {
            ok = KFSNext::Symlink(path, si.LinkTarget());
        } else if (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT) {
            ok = KFSNext::Mkdirs(path);
            if (ok) KFSNext::StampLast((uint16_t)si.mode, (uint16_t)si.uid, (uint16_t)si.gid, (uint32_t)si.mtime);
            if (!ok) note_drop(path);
            KVFSNode* node = KVFS::Resolve(path);
            int cap = node ? node->child_count : 0;
            if (cap <= 0) return ok;
            int n = 0;
            KVFSEntry* kids = KVFS::ListCopy(path, &n);
            if (!kids) {
                node = KVFS::Resolve(path);
                if (!node || node->child_count <= 0) return ok;   // emptied meanwhile
                g_cow_blind = true; note_drop(path); return false;
            }
            for (int i = 0; i < n && !KFSNext::OutOfSpace(); i++) {
                char* child = (char*)KernelHeap::Alloc(4096);
                if (!child) { ok = false; g_cow_blind = true; note_drop(path); break; }
                path_join(child, 4096, path, kids[i].name);
                if (!cow_subtree(child, false)) ok = false;
                KernelHeap::Free(child);
            }
            KernelHeap::Free(kids);
            return ok;
        } else if (si.type == KVFS_FILE) {
            if (etc && etc_unchanged(path)) return true;
            ok = cow_file(path, si);
        } else {
            return true;   // a device or pipe has nothing to save
        }
        if (ok) KFSNext::StampLast((uint16_t)si.mode, (uint16_t)si.uid, (uint16_t)si.gid, (uint32_t)si.mtime);
        else    note_drop(path);
        return ok;
    }

    //  inodes and data blocks a subtree needs in a fresh KFS. a conservative count:
    //  every node is one inode, a file <= KFS_INLINE_MAX (184 B) needs no data block,
    //  a directory needs one block per 64 (<=64-byte) entries. used by the pre-format
    //  fit check so an oversized set is refused BEFORE Format destroys the volume.
    struct MirrorNeed { uint32_t inodes, data_blocks; };
    bool g_cow_save = true;   // kurono.kfs.cow=0: erase and rewrite, the old save
    void need_subtree(const char* path, MirrorNeed* need, bool top = true) {
        if (scratch_path(path) || left_out(path)) return;
        // the old save follows links below the roots too
        KVFSNode* node = (top || !g_cow_save) ? KVFS::Resolve(path) : KVFS::ResolveNoFollow(path);
        if (!node) return;
        need->inodes++;
        if (node->type == KVFS_SYMLINK) {
            int t = 0; while (node->link_target[t]) t++;
            if (t > (int)KFS_INLINE_MAX) need->data_blocks += (uint32_t)((t + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
            return;
        }
        if (KVFS::IsDir(path)) {
            int kids = node->child_count;
            if (kids > 0) {
                uint32_t per = KFS_BLOCK_SIZE / 64u;   // one KFSDirEnt is 64 bytes
                need->data_blocks += (uint32_t)((kids + 2 + per - 1) / per);
            }
            if (kids <= 0) return;
            int n = 0;
            KVFSEntry* arr = KVFS::ListCopy(path, &n);
            if (!arr) return;
            for (int i = 0; i < n; i++) {
                char* child = (char*)KernelHeap::Alloc(4096);
                if (!child) continue;
                path_join(child, 4096, path, arr[i].name);
                need_subtree(child, need, false);
                KernelHeap::Free(child);
            }
            KernelHeap::Free(arr);
        } else if (KVFS::IsFile(path)) {
            int sz = KVFS::GetFileSize(path);
            if (sz > (int)KFS_INLINE_MAX) need->data_blocks += (uint32_t)((sz + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        }
    }

    // content fingerprint of a KVFS subtree. It accumulates a 64-bit hash over (path, type, size,
    // content) for every node, so two different trees almost never collide. Order matters. The walk is
    // depth first, and directory children come in listdir order, which is deterministic for the same
    // tree.
    void fp_mix(uint64_t* h, const uint8_t* p, uint32_t n) {
        uint64_t x = *h;
        for (uint32_t i = 0; i < n; i++) { x ^= p[i]; x *= 1099511628211ull; }   // fnv-1a-ish
        *h = x;
    }
    void fp_str(uint64_t* h, const char* s) { uint32_t n = 0; while (s[n]) n++; fp_mix(h, (const uint8_t*)s, n); }

    void fingerprint_subtree(const char* path, uint64_t* h, bool top = true) {
        if (scratch_path(path)) return;
        KVFSNode* node = top ? KVFS::Resolve(path) : KVFS::ResolveNoFollow(path);
        if (!node) return;
        if (under(path, SYS_ETC) && (sys_etc_skip(path) || (node->type == KVFS_FILE && etc_unchanged(path)))) return;
        fp_str(h, path);
        uint16_t meta[3] = { node->perms.mode, node->perms.uid, node->perms.gid };
        fp_mix(h, (const uint8_t*)meta, sizeof(meta));
        uint8_t t = (uint8_t)node->type; fp_mix(h, &t, 1);
        if (node->type == KVFS_SYMLINK) { fp_str(h, node->link_target); return; }
        if (KVFS::IsDir(path)) {
            int cap = node->child_count;
            if (cap <= 0) return;
            int n = 0;
            KVFSEntry* kids = KVFS::ListCopy(path, &n);
            if (!kids) return;
            for (int i = 0; i < n; i++) {
                char* child = (char*)KernelHeap::Alloc(4096);
                if (!child) continue;
                path_join(child, 4096, path, kids[i].name);
                fingerprint_subtree(child, h, false);
                KernelHeap::Free(child);
            }
            KernelHeap::Free(kids);
        } else if (KVFS::IsFile(path)) {
            int sz = KVFS::GetFileSize(path);
            if (sz < 0) return;
            uint32_t usz = (uint32_t)sz;
            fp_mix(h, (const uint8_t*)&usz, sizeof(usz));
            if (sz == 0) return;
            // bytes still on the volume are the saved ones: no need to read a whole
            // home folder from the disk to find that out.
            if (node->lazy_kfs && !node->content) { fp_str(h, node->link_target); return; }
            uint8_t* buf = (uint8_t*)KernelHeap::Alloc(usz);
            if (!buf) return;
            if (KVFS::ReadFile(path, buf, usz) == sz) fp_mix(h, buf, usz);
            KernelHeap::Free(buf);
        }
    }

    //  /apps and /opt are too big to hash by content, so names, sizes, modes and times
    //  tell whether anything changed there. the basis is what the last save or restore
    //  left; nothing here is written to the disk
    void meta_subtree(const char* path, uint64_t* h, bool top) {
        if (scratch_path(path)) return;
        KVFSStatInfo si;
        if (KVFS::StatInfo(path, &si, !top) != KVFS_OK) return;
        fp_str(h, path);
        uint64_t m[6] = { si.type, si.mode, si.uid, si.gid, si.size, si.type == KVFS_FILE ? si.mtime : 0 };
        fp_mix(h, (const uint8_t*)m, sizeof(m));
        if (si.type == KVFS_SYMLINK) { fp_str(h, si.LinkTarget()); return; }
        if (si.type != KVFS_DIR && si.type != KVFS_MOUNTPOINT) return;
        int n = 0;
        KVFSEntry* kids = KVFS::ListCopy(path, &n);
        for (int i = 0; i < n; i++) {
            PathBuf child;
            if (!child.ok()) { m[0] = ~0ull; fp_mix(h, (const uint8_t*)m, 8); break; }   // unknown: counts as changed
            path_join(child, KVFS_MAX_PATH, path, kids[i].name);
            meta_subtree(child, h, false);
        }
        if (kids) KernelHeap::Free(kids);
    }
    uint64_t g_prog_base = 0;             // 0: nothing saved or restored yet
    volatile bool g_prog_dirty = false;   // changed before a restore moved the basis
    uint64_t prog_print() {
        uint64_t h = 1469598103934665603ull;
        const char* roots[2] = { "/apps", "/opt" };
        for (int i = 0; i < 2; i++) if (!data_owned(roots[i]) && KVFS::Exists(roots[i])) meta_subtree(roots[i], &h, true);
        return h ? h : 1;
    }
    bool prog_changed() { return g_prog_dirty || prog_print() != g_prog_base; }

    //  fingerprint the whole persisted user-data set (the same roots SaveTree
    //  mirrors). a non-zero base so an empty tree isn't 0 (which means "unset").
    uint64_t fingerprint_userdata() {
        uint64_t h = 1469598103934665603ull;   // fnv offset basis
        const char* roots[4] = { "/home", "/etc", "/root", SYS_ETC };
        for (int i = 0; i < 4; i++) if (KVFS::Exists(roots[i])) fingerprint_subtree(roots[i], &h);
        if (h == 0) h = 1;   // 0 is the "unset" sentinel
        return h;
    }

    //  one dir's children collected off the kfs List callback, so the List scan's
    //  block buffer is released before we recurse (keeps the stack shallow). the
    //  collection grows on the heap with NO fixed cap, so a directory of any size
    //  restores in full.
    struct Collected {
        char (*names)[KFS_LONG_NAME + 1];
        bool* isdir;
        int   count;
        int   cap;
        bool  cut = false;   // memory ran out: names are missing
        bool  bad = false;   // a block of the directory could not be read
    };
    // a restore that could not bring an entry back: what the next save finds missing in
    // ram was not deleted by anyone, it is taken over from the old snapshot
    volatile bool g_restore_lost = false;
    int g_lose_every = 0;   // kurono.kfs.losetest=N, qemu: every Nth entry counts as out of memory
    void restore_lost(const char* path) {
        if (!g_restore_lost) {
            SerialLogger::Log("[persist] RESTORE incomplete, first: "); SerialLogger::Log(path);
            SerialLogger::Log(" (a save keeps the old copy)\r\n");
        }
        g_restore_lost = true;
    }
    bool lose_now() {
        static int n = 0;
        return g_lose_every > 0 && (++n % g_lose_every) == 0;
    }
    bool g_carry_bad = false;    // no memory to take the old snapshot over: do not commit
    bool g_carry_hole = false;   // a part of it cannot be read any more: commit the rest
    // the volume is there and did not mount: nothing was loaded, so nothing is saved over it
    // for this boot
    bool g_restore_incomplete = false;

    // kurono.persisttest=mount: the volume will not mount (low memory, a read error).
    // kurono.persisttest=restore: files named keep* cannot be loaded.
    bool persist_test(const char* what) {
        for (const char* c = Kos::Cmdline(); c && *c; c++) {
            const char* k = "kurono.persisttest=";
            int i = 0;
            while (k[i] && c[i] == k[i]) i++;
            if (k[i]) continue;
            int j = 0;
            while (what[j] && c[i + j] == what[j]) j++;
            if (!what[j]) return true;
        }
        return false;
    }
    bool test_keep_name(const char* p) {
        for (; *p; p++) if (p[0] == '/' && p[1] == 'k' && p[2] == 'e' && p[3] == 'e' && p[4] == 'p') return true;
        return false;
    }
    bool kfs_mount() { return !persist_test("mount") && KFS::Mount(); }
    // block 0 holds a volume, or cannot be read at all
    bool store_has_volume() {
        uint8_t* b = (uint8_t*)KernelHeap::Alloc(KFS_BLOCK_SIZE);
        if (!b) return true;
        bool has = !kfs_rd(0, 1, b, nullptr) || ((KFSSuper*)b)->magic == KFS_MAGIC;
        KernelHeap::Free(b);
        return has;
    }

    void collect_cb(const char* name, bool is_dir, void* ctxv) {
        Collected* c = (Collected*)ctxv;
        if (c->count >= c->cap) {
            int ncap = c->cap ? c->cap * 2 : 64;
            char (*nn)[KFS_LONG_NAME + 1] = (char(*)[KFS_LONG_NAME + 1])KernelHeap::Alloc((uint32_t)ncap * (KFS_LONG_NAME + 1));
            bool* nd = (bool*)KernelHeap::Alloc((uint32_t)ncap * sizeof(bool));
            if (!nn || !nd) { if (nn) KernelHeap::Free(nn); if (nd) KernelHeap::Free(nd); c->cut = true; return; }
            for (int i = 0; i < c->count; i++) {
                for (int k = 0; k <= KFS_LONG_NAME; k++) nn[i][k] = c->names[i][k];
                nd[i] = c->isdir[i];
            }
            if (c->names) KernelHeap::Free(c->names);
            if (c->isdir) KernelHeap::Free(c->isdir);
            c->names = nn; c->isdir = nd; c->cap = ncap;
        }
        int i = 0; for (; name[i] && i < KFS_LONG_NAME; i++) c->names[c->count][i] = name[i];
        c->names[c->count][i] = 0;
        c->isdir[c->count] = is_dir;
        c->count++;
    }

    //  a subtree of the old snapshot carried over as it is: an installed app nothing has
    //  loaded this session.
    bool carry_subtree(const char* path) {
        if (scratch_path(path)) return true;
        KFSInode in;
        if (!old_inode(path, &in)) return true;
        bool ok = true;
        if (in.type == KFS_DIR) {
            ok = KFSNext::Mkdirs(path);
            if (ok && (in.flags & KFS_FLAG_META)) KFSNext::StampLast(in.mode, in.uid, in.gid, in.mtime);
            Collected c; c.names = nullptr; c.isdir = nullptr; c.count = 0; c.cap = 0;
            if (KFS::List(path, collect_cb, &c) < 0) c.bad = true;
            if (c.cut) ok = false;
            if (c.bad) { note_drop(path); g_carry_hole = true; }
            for (int i = 0; i < c.count && ok; i++) {
                char* child = (char*)KernelHeap::Alloc(4096);
                if (!child) { ok = false; break; }
                path_join(child, 4096, path, c.names[i]);
                ok = carry_subtree(child);
                KernelHeap::Free(child);
            }
            if (c.names) KernelHeap::Free(c.names);
            if (c.isdir) KernelHeap::Free(c.isdir);
        } else if (in.type == KFS_FILE) {
            ok = KFSNext::Share(path, &in);
        } else if (in.type == KFS_SYMLINK) {
            char* t = (char*)KernelHeap::Alloc(4096);
            ok = t != nullptr;
            if (t && KFS::ReadLink(path, t, 4096) <= 0) { note_drop(path); g_carry_hole = true; }
            else if (t) ok = KFSNext::Symlink(path, t);
            if (t) KernelHeap::Free(t);
        }
        if (!ok) { note_drop(path); g_carry_bad = true; }
        return ok;
    }
    //  what the old snapshot has anywhere below `dir` and the restore did not bring
    //  back. a file deleted this session comes back too: better than one lost
    bool carry_lost(const char* dir) {
        KFSInode in;
        if (!old_inode(dir, &in) || in.type != KFS_DIR) return true;
        Collected c; c.names = nullptr; c.isdir = nullptr; c.count = 0; c.cap = 0;
        if (KFS::List(dir, collect_cb, &c) < 0) c.bad = true;
        bool ok = !c.cut;
        if (c.bad) { note_drop(dir); g_carry_hole = true; }
        for (int i = 0; i < c.count && ok; i++) {
            PathBuf child;
            if (!child.ok()) { ok = false; break; }
            path_join(child, KVFS_MAX_PATH, dir, c.names[i]);
            if (str_eq(child, "/opt/claude")) continue;   // carried by its own rule
            KVFSStatInfo si;
            if (KVFS::StatInfo(child, &si, true) != KVFS_OK) ok = carry_subtree(child);
            else if (c.isdir[i] && (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT)) ok = carry_lost(child);
        }
        if (c.names) KernelHeap::Free(c.names);
        if (c.isdir) KernelHeap::Free(c.isdir);
        if (!ok) g_carry_bad = true;
        return ok;
    }
    //  what the old snapshot has directly under `dir` and the running system never
    //  loaded.
    bool carry_missing(const char* dir) {
        KFSInode in;
        if (!old_inode(dir, &in) || in.type != KFS_DIR) return true;
        Collected c; c.names = nullptr; c.isdir = nullptr; c.count = 0; c.cap = 0;
        if (KFS::List(dir, collect_cb, &c) < 0) c.bad = true;
        bool ok = !c.cut;
        if (c.bad) { note_drop(dir); g_carry_hole = true; }
        for (int i = 0; i < c.count && ok; i++) {
            PathBuf child;
            if (!child.ok()) { ok = false; continue; }
            path_join(child, KVFS_MAX_PATH, dir, c.names[i]);
            KVFSStatInfo si;
            if (KVFS::StatInfo(child, &si, true) != KVFS_OK) ok = carry_subtree(child);
        }
        if (c.names) KernelHeap::Free(c.names);
        if (c.isdir) KernelHeap::Free(c.isdir);
        if (!ok) g_carry_bad = true;
        return ok;
    }

    void restore_meta(const char* path) {
        KFSInode in;
        if (!KFS::GetInode(path, &in) || !(in.flags & KFS_FLAG_META)) return;
        KVFS::RestoreMeta(path, in.mode, in.uid, in.gid, in.mtime);
    }
    void restore_file(const char* child);

    void restore_subtree(const char* path) {
        Collected c; c.names = nullptr; c.isdir = nullptr; c.count = 0; c.cap = 0;
        if (KFS::List(path, collect_cb, &c) < 0) c.bad = true;
        if (c.cut || c.bad) restore_lost(path);
        for (int i = 0; i < c.count; i++) {
            // per file: the /apps restore (288 mb) runs on the firefox launcher proc
            // and held the bsp for ~440 ms at a time (kplat).
            Scheduler::CondResched();
            char* child = (char*)KernelHeap::Alloc(4096);
            if (!child) { restore_lost(path); continue; }
            path_join(child, 4096, path, c.names[i]);
            if (scratch_path(child)) { KernelHeap::Free(child); continue; }
            if (lose_now()) { restore_lost(child); KernelHeap::Free(child); continue; }
            if (c.isdir[i]) {
                if (KVFS::Mkdirs(child) != KVFS_OK) { restore_lost(child); KernelHeap::Free(child); continue; }
                restore_subtree(child);
                restore_meta(child);
            } else if (KFS::IsSymlink(child)) {
                PathBuf tgt;
                if (!tgt.ok() || KFS::ReadLink(child, tgt, KVFS_MAX_PATH) <= 0 ||
                    KVFS::Symlink(child, tgt) != KVFS_OK) restore_lost(child);
            } else {
                restore_file(child);
                restore_meta(child);
            }
            KernelHeap::Free(child);
        }
        if (c.names) KernelHeap::Free(c.names);
        if (c.isdir) KernelHeap::Free(c.isdir);
    }

    void restore_entry(const char* child, bool is_dir) {
        if (lose_now()) { restore_lost(child); return; }
        if (is_dir) {
            if (KVFS::Mkdirs(child) != KVFS_OK) { restore_lost(child); return; }
            restore_subtree(child);
        } else if (!KFS::IsSymlink(child)) restore_file(child);
        else {
            PathBuf t;
            if (!t.ok() || KFS::ReadLink(child, t, KVFS_MAX_PATH) <= 0 || KVFS::Symlink(child, t) != KVFS_OK) { restore_lost(child); return; }
        }
        restore_meta(child);
    }

    void restore_file(const char* child) {
        int64_t sz = KFS::FileSize(child);
        if (sz < 0) { restore_lost(child); return; }
        if (sz == 0) { if (KVFS::WriteFile(child, "", 0) != KVFS_OK) restore_lost(child); return; }
        if (sz > (int64_t)0xFFFFFFFFll) {
            SerialLogger::Log("[persist] RESTORE implausible size, skipped ");
            SerialLogger::Log(child);
            SerialLogger::Log(" sz="); SerialLogger::LogDec((int)(sz >> 20)); SerialLogger::Log("MB\r\n");
            restore_lost(child);
            return;
        }
        if (persist_test("restore") && test_keep_name(child)) {
            SerialLogger::Log("[persist] RESTORE test fail "); SerialLogger::Log(child); SerialLogger::Log("\r\n");
            restore_lost(child);
            return;
        }
        // lazy: keep the bytes on the KFS volume, the node only records
        // size + backing path. the reader materializes or streams them.
        // long paths that do not fit the node backing slot take the old
        // eager path.
        if (KVFS::WriteLazyFile(child, (uint32_t)sz) == KVFS_OK) {
            return;
        }
        KVFS::Unlink(child);   // a node that could not become lazy is an empty file: not the saved one
        uint8_t* buf = (uint8_t*)KernelHeap::Alloc((uint32_t)sz);
        if (!buf) {   // a silent skip here leaves a restored install incomplete
            restore_lost(child);
            SerialLogger::Log("[persist] RESTORE alloc FAIL "); SerialLogger::Log(child);
            SerialLogger::Log(" sz="); SerialLogger::LogDec((int)sz); SerialLogger::Log("\r\n");
            return;
        }
        int64_t got;
        {
            SpinLockCpuGuard g(g_vfs_lock);   // lazy reads share the kfs bounce buffer
            got = KFS::ReadFile(child, buf, (uint64_t)sz);
            // a transient read failure here silently killed whole boots
            // (omni.ja got=-1 -> "Couldn't load XPCOM." -> firefox exit
            // 255, seen ~1/25 boots). the image is a fresh golden copy so
            // the data is good - retry before declaring it lost.
            for (int rt = 0; rt < 3 && got != sz; rt++) {
                SerialLogger::Log("[persist] RESTORE retry ");
                SerialLogger::LogDec(rt + 1);
                SerialLogger::Log(" "); SerialLogger::Log(child); SerialLogger::Log("\r\n");
                got = KFS::ReadFile(child, buf, (uint64_t)sz);
            }
        }
        if (got == sz) {
            if (KVFS::WriteFile(child, buf, (uint32_t)sz) != KVFS_OK) { KVFS::Unlink(child); restore_lost(child); }
        } else {   // a truncated restore is silent corruption -- surface it
            restore_lost(child);
            SerialLogger::Log("[persist] RESTORE short read "); SerialLogger::Log(child);
            SerialLogger::Log(" sz="); SerialLogger::LogDec((int)sz);
            SerialLogger::Log(" got="); SerialLogger::LogDec((int)got); SerialLogger::Log("\r\n");
        }
        KernelHeap::Free(buf);
    }

    // sizes the KFS volume to the full nvme capacity. its ram caches scale with the
    // volume, so the cache budget is capped at 512 MB.
    uint32_t kfs_disk_blocks() {
        uint64_t blocks = NVMe::IsDetected() ? NVMe::GetCapacityLBA() * (uint64_t)NVMe::GetLBASize() / KFS_BLOCK_SIZE : 0;
        {   // on KURONO.KFS the volume is exactly that file; the raw store is the disk
            uint64_t fb, fn;
            if (!kfs_target(&fb, &fn)) return 0;
            if (fn) blocks = fn;
        }
        // budget of about 9 bytes of metadata cache per block (bitmap 1/8 B plus inode 8 B).
        // 512 MB / 9 is about 59.6 M blocks, or about 228 GB addressable before the clamp.
        const uint64_t MAX_BLOCKS = 59000000ull;
        if (blocks > MAX_BLOCKS) blocks = MAX_BLOCKS;
        if (blocks > 0xFFFFFFFEull) blocks = 0xFFFFFFFEull;  // block numbers are u32
        if (blocks < 64) return 0;
        return (uint32_t)blocks;
    }
}


// set while RestoreApps walks /apps. the walk yields per file, so a save (format or
// unmount of the KFS caches) or a second restore must wait for it instead of running
// in the middle.
static volatile bool g_restoring = false;
static void wait_restore_done() {
    while (__atomic_load_n(&g_restoring, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(5);
}

// one snapshot writer at a time. the power action, the autosave worker and
// claude's shell exit can all reach SaveTree from different kernel processes;
// KFS's format/mount caches are process-global, so overlapping writers would
// corrupt the volume. the loser waits instead of skipping the save.
static volatile uint32_t g_save_busy = 0;
static bool save_lock_acquire() {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&g_save_busy, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return true;
    SerialLogger::Log("[persist] another save is running, waiting\r\n");
    uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_load_n(&g_save_busy, __ATOMIC_ACQUIRE)) {
        if (Timer::GetRealMs64() - t0 > 120000u) {
            SerialLogger::Log("[persist] gave up waiting for the running save\r\n");
            return false;
        }
        Scheduler::SleepMs(10);
    }
    expected = 0;
    return __atomic_compare_exchange_n(&g_save_busy, &expected, 1u, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
struct SaveLockRelease {
    ~SaveLockRelease() { __atomic_store_n(&g_save_busy, 0u, __ATOMIC_RELEASE); }
};

static void materialize_subtree(const char* path);

static volatile int  g_save_mode = 0;       // 0 normal, 1 held (a backup copies the kfs), 2 blocked this boot
static volatile bool g_save_deferred = false;
void PersistStore::HoldSaves(bool on) {
    if (on) {
        if (__atomic_load_n(&g_save_mode, __ATOMIC_ACQUIRE) == 2) return;   // blocked stays blocked
        __atomic_store_n(&g_save_mode, 1, __ATOMIC_RELEASE);
        // a save that began before the hold finishes first
        uint64_t t0 = Timer::GetRealMs64();
        while (__atomic_load_n(&g_save_busy, __ATOMIC_ACQUIRE) && Timer::GetRealMs64() - t0 < 120000u) Scheduler::SleepMs(10);
    } else {
        if (__atomic_load_n(&g_save_mode, __ATOMIC_ACQUIRE) != 1) return;
        __atomic_store_n(&g_save_mode, 0, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&g_save_deferred, false, __ATOMIC_ACQ_REL)) SaveTree();
    }
}
void PersistStore::BlockSavesThisBoot() {
    // straight to blocked, and a save that was deferred is dropped, never run: it would
    // write the old tree over the kfs that was just restored
    __atomic_store_n(&g_save_mode, 2, __ATOMIC_RELEASE);
    __atomic_store_n(&g_save_deferred, false, __ATOMIC_RELEASE);
    SerialLogger::Log("[persist] the kfs was restored from a backup: no save until the next start\r\n");
}
bool PersistStore::SavesBlocked() { return __atomic_load_n(&g_save_mode, __ATOMIC_ACQUIRE) == 2; }

//  a persistent root the data volume serves is written in place on ext4; SaveTree
//  and LoadTree must not also snapshot/restore it through KURONO.KFS.
static bool data_owned(const char* path) {
    return DataFs::Active() && DataFs::Serves(path);
}

static volatile bool g_etc_ready = false;       // RestoreSystemEtc ran
static volatile bool g_apps_restored = false;   // the saved /apps is in the tree: what is missing there was removed
void PersistStore::SetCowSave(bool on) { g_cow_save = on; }
void PersistStore::SetLoseTest(int every) { g_lose_every = every; }
static bool kfs_ensure_mounted();
static bool lazy_ensure_cb();
static int64_t lazy_read_cb(const char* path, uint64_t off, void* buf, uint64_t len);
static void note_room();

//  a file moved since it was loaded reads from its old path, which the new snapshot may
//  not have: read those into ram before the switch.
static void settle_lazy(const char* path, bool top) {
    KVFSNode* node = top ? KVFS::Resolve(path) : KVFS::ResolveNoFollow(path);
    if (!node) return;
    if (node->type == KVFS_FILE) {
        if (!node->lazy_kfs || node->content || node->link_target[0] != '/') return;
        KFSInode in;
        // still this file at the path it is read from? moved away, another of the same size may
        // have taken the name, and this one showed its bytes after the save
        if (KFSNext::GetInode(node->link_target, &in) && in.type == KFS_FILE && in.size == node->size &&
            KVFS::ResolveNoFollow(node->link_target) == node) return;
        KVFS::Materialize(node);
        return;
    }
    if (!node->is_dir() || node->child_count <= 0) return;
    int cap = node->child_count;
    int n = 0;
    KVFSEntry* kids = KVFS::ListCopy(path, &n);
    if (!kids) return;
    for (int i = 0; i < n; i++) {
        PathBuf child;
        if (!child.ok()) continue;
        path_join(child, KVFS_MAX_PATH, path, kids[i].name);
        settle_lazy(child, false);
    }
    KernelHeap::Free(kids);
}

//  1 saved, 0 failed with the previous snapshot untouched, -1 no room beside it.
static uint64_t g_save_short = 0;
static char g_left_text[200];
static uint64_t g_inc_short = 0, g_last_saved_bytes = 0;   // the save of what changed
static uint32_t g_left_more = 0;
static uint64_t g_left_key = 0;         // stands for the set of things left out
static uint64_t g_total_bytes = 0, g_free_bytes = 0;   // of the volume, for Settings
static uint64_t g_saved_ms = 0;
static bool g_claude_unloaded = true;   // the store's claude code has not been read into ram this session
const char* PersistStore::LeftOutText() { return g_left_text; }

// the biggest app still in the save, under /apps and /opt. false when none is left
static bool leave_out_largest() {
    if (g_nleft >= LEFT_MAX) return false;
    char best[96];
    uint32_t best_blocks = 0;
    const char* dirs[2] = { "/apps", "/opt" };
    for (int d = 0; d < 2; d++) {
        if (data_owned(dirs[d])) continue;
        int n = 0;
        KVFSEntry* e = KVFS::ListCopy(dirs[d], &n);
        for (int i = 0; e && i < n; i++) {
            if (e[i].name[0] == '.' && (!e[i].name[1] || (e[i].name[1] == '.' && !e[i].name[2]))) continue;
            char path[96];
            int p = 0;
            for (const char* c = dirs[d]; *c && p < 94; c++) path[p++] = *c;
            path[p++] = '/';
            for (const char* c = e[i].name; *c && p < 95; c++) path[p++] = *c;
            path[p] = 0;
            MirrorNeed need = { 0, 0 };
            need_subtree(path, &need);
            if (need.data_blocks > best_blocks) {
                best_blocks = need.data_blocks;
                for (int k = 0; k <= p; k++) best[k] = path[k];
            }
        }
        if (e) KernelHeap::Free(e);
    }
    if (!best_blocks) return false;
    for (int k = 0; k < 96; k++) { g_left[g_nleft][k] = best[k]; if (!best[k]) break; }
    g_nleft++;
    SerialLogger::Log("[persist] no room: leaving out "); SerialLogger::Log(best); SerialLogger::Log("\r\n");
    return true;
}

// "Claude Code was not saved, 240 MB more space is needed; your files are saved"
static void say_left_out(uint64_t short_bytes) {
    int n = 0;
    auto add = [&](const char* s) { while (*s && n < (int)sizeof(g_left_text) - 1) g_left_text[n++] = *s++; };
    for (int i = 0; i < g_nleft; i++) {
        const char* base = g_left[i];
        for (const char* c = g_left[i]; *c; c++) if (*c == '/') base = c + 1;
        bool claude = base[0] == 'c' && base[1] == 'l' && base[2] == 'a' && base[3] == 'u' && base[4] == 'd' && base[5] == 'e' && !base[6];
        if (i) add(", ");
        add(claude ? "Claude Code" : base);
    }
    add(g_nleft > 1 ? " were not saved, " : " was not saved, ");
    char d[12];
    int k = 0;
    for (uint64_t mb = (short_bytes + 0xFFFFFu) >> 20; mb && k < 11; mb /= 10) d[k++] = (char)('0' + mb % 10);
    while (k && n < (int)sizeof(g_left_text) - 1) g_left_text[n++] = d[--k];
    add(" MB more space is needed; your files are saved.");
    g_left_text[n] = 0;
}
bool PersistStore::RestoreIncomplete() { return g_restore_incomplete || g_restore_lost; }
uint64_t PersistStore::SaveShortBytes() { return __atomic_load_n(&g_save_short, __ATOMIC_ACQUIRE); }

static int save_cow(const char* const* roots, int nroots, uint64_t fp, uint32_t blocks, uint64_t t0) {
    bool have_old;
    // where a save spends its time: scan / plan / files / commit / remount
    uint32_t ph[5]; uint64_t pt = t0;
    auto lap = [&](int i) { uint64_t n = Timer::GetRealMs64(); ph[i] = (uint32_t)(n - pt); pt = n; };
    lap(0);
    {
        SpinLockCpuGuard g(g_vfs_lock);
        have_old = KFS::IsMounted() || kfs_mount();
    }
    // a volume that is there but did not mount is not an empty disk: a snapshot written
    // without it would overwrite it and carry nothing over
    if (!have_old && store_has_volume()) {
        SerialLogger::Log("[persist] SAVE FAILED: the saved volume cannot be read, it stays as it is\r\n");
        return 0;
    }
    uint32_t avoid_n = 0;
    const uint8_t* avoid = have_old ? KFS::Bitmap(&avoid_n) : nullptr;
    MirrorNeed need = { 0, 0 };
    for (int i = 0; i < nroots; i++) need_subtree(roots[i], &need);
    uint32_t inodes = need.inodes + (have_old ? KFS::UsedInodes() : 0) + 256;
    KFSNext::SetBackend(kfs_rd, kfs_wr, nullptr);
    g_cow_new = (uint8_t*)PMM::AllocBytes(COW_CHUNK);
    g_cow_old = (uint8_t*)PMM::AllocBytes(COW_CHUNK);
    g_cow_shared = 0;
    bool ok = g_cow_new && g_cow_old &&
              KFSNext::BeginSnapshot(blocks, inodes, avoid, avoid_n, (have_old ? KFS::Generation() : 0) + 1);
    bool complete = true;
    g_carry_bad = g_carry_hole = false;
    g_cow_blind = false;
    lap(1);
    if (ok) {
        for (int i = 0; i < nroots && !KFSNext::OutOfSpace(); i++)
            if (!cow_subtree(roots[i], true)) complete = false;
        // apps and claude code stay on the volume until something starts them
        if (have_old && !g_apps_restored && !data_owned("/apps") && !carry_missing("/apps")) complete = false;
        if (have_old && !g_etc_ready && !data_owned("/etc") && !carry_subtree(SYS_ETC)) complete = false;   // saved before the boot laid it out
        if (have_old && !data_owned("/opt") && !KVFS::Exists("/opt/claude") && !carry_subtree("/opt/claude")) complete = false;
        // an app left out keeps the copy the last snapshot has, which costs no room
        for (int i = 0; i < g_nleft; i++)
            if (have_old && !carry_subtree(g_left[i])) complete = false;
        for (int i = 0; have_old && g_restore_lost && i < nroots; i++)
            if (!(str_eq(roots[i], "/apps") && !g_apps_restored) && !carry_lost(roots[i])) complete = false;
        // without all of it the old snapshot stays: committing would delete the rest
        ok = !KFSNext::OutOfSpace() && !g_carry_bad && !g_cow_blind;
        if (g_carry_hole) complete = false;
    }
    bool nospace = KFSNext::OutOfSpace();
    lap(2);
    if (ok) {
        // one file that cannot be read must not cost the user every other change: the rest
        // is committed, and without a fingerprint the next save tries it again.
        KFSNext::SetFingerprint(complete ? fp : 0);
        for (int i = 0; i < nroots; i++) settle_lazy(roots[i], true);
        ok = KFSNext::CommitSnapshot([]() { return store_flush(); });
        nospace = !ok && KFSNext::OutOfSpace();
    }
    lap(3);
    KFSStats st = KFSNext::Stats();
    KFSNext::Unmount();
    if (g_cow_new) PMM::FreeBytes(g_cow_new, COW_CHUNK);
    if (g_cow_old) PMM::FreeBytes(g_cow_old, COW_CHUNK);
    g_cow_new = g_cow_old = nullptr;
    if (ok) {
        // lazy files read on from the new snapshot. the lock keeps every reader out while
        // the tables are swapped.
        SpinLockCpuGuard g(g_vfs_lock);
        KFS::Unmount();
        KFS::Mount();
    }
    if (nospace) {   // how much the user has to free
        uint64_t want = (uint64_t)need.data_blocks * 4096u;
        uint64_t room = have_old ? KFS::FreeBytes() : (uint64_t)blocks * 4096u;
        __atomic_store_n(&g_save_short, want > room ? want - room : 1u << 20, __ATOMIC_RELEASE);
        return -1;
    }
    lap(4);
    SerialLogger::Log(ok ? "[persist] save ok in " : "[persist] save FAILED, the previous one is kept: i/o error or no memory after ");
    SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0));
    SerialLogger::Log(" ms");
    if (ok) {
        SerialLogger::Log(" ("); SerialLogger::LogDec((int)st.files_written);
        SerialLogger::Log(" files, "); SerialLogger::LogDec((int)g_cow_shared);
        SerialLogger::Log(" kept in place, "); SerialLogger::LogDec((int)(st.bytes_written >> 10));
        SerialLogger::Log(" KB written) ms:");
        for (int i = 0; i < 5; i++) { SerialLogger::Log(i ? "/" : " "); SerialLogger::LogDec((int)ph[i]); }
    }
    SerialLogger::Log("\r\n");
    if (ok && !complete) {
        SerialLogger::Log("[persist] "); SerialLogger::LogDec((int)g_save_dropped);
        SerialLogger::Log(" item(s) could not be saved, first: ");
        SerialLogger::Log(g_save_first_drop[0] ? g_save_first_drop : "?"); SerialLogger::Log("\r\n");
    }
    return ok ? 1 : 0;
}

//  the save of what changed (kurono.save.inc=0: the old one, which writes the whole tree of
//  folders and inodes again every time and compares every file with the disk). KVFS marks
//  what changes, the walk only goes where a mark is, and the new snapshot starts as a copy
//  of the old one's tables. the commit is the same as before: everything new lies in blocks
//  the old snapshot does not use, then one block, the superblock, switches over.
namespace {
    bool g_inc = true;
    uint32_t g_inc_base = 0;      // what is marked with this round or later is not saved. 0: since the start
    uint32_t g_inc_round = 0;     // the round that began with this pass of the save
    int g_inc_pass = 0;
    uint32_t g_inc_moves = 0;     // KVFS::StoreMoves when this pass began
    uint32_t g_inc_from = 0;      // what this pass looks at: marked with this round or later
    const char* const INC_ROOTS[] = { "/home", "/etc", "/root", "/apps", "/opt", "/var/lib", "/system/var/lib", "/system/etc" };
    const int INC_ETC = 7;        // /system/etc, its own rules
    const int INC_N = 8;

    // caches and half done downloads: not worth a write
    bool inc_skip(const char* p) {
        static const char* const skip[] = { "/var/lib/kpkg/partial", "/var/lib/kurono/debian-rootfs.ext4", "/system/var/lib/dbus" };
        for (const char* s : skip) if (under(p, s)) return true;
        return trial_path(p) || (under(p, SYS_ETC) && sys_etc_skip(p));
    }

    struct Bits {
        uint8_t* b = nullptr; uint32_t n = 0;
        ~Bits() { if (b) PMM::FreeBytes(b, (n + 7) / 8); }
        bool init(uint32_t count) {
            n = count; b = (uint8_t*)PMM::AllocBytes((n + 7) / 8);
            if (b) memset(b, 0, (n + 7) / 8);
            return b != nullptr;
        }
        bool has(uint32_t i) const { return i < n && ((b[i >> 3] >> (i & 7)) & 1u); }
        void put(uint32_t i) { if (i < n) b[i >> 3] |= (uint8_t)(1u << (i & 7)); }
        void drop(uint32_t i) { if (i < n) b[i >> 3] &= (uint8_t)~(1u << (i & 7)); }
    };
    Bits* g_owned = nullptr;      // inodes some file or folder in ram says are its own
    Bits* g_used = nullptr;       // inodes the new tree has a name for
    uint32_t* g_gone = nullptr;   // inodes that lost their name in this save
    int g_gone_n = 0, g_gone_cap = 0;
    bool g_inc_edit = false, g_inc_part = false;   // the disk will differ / something could not be saved

    // names of a folder on the store, by hash
    struct NameMap {
        int* t = nullptr; int mask = 0; const KFSItem* it = nullptr;
        ~NameMap() { if (t) KernelHeap::Free(t); }
        bool init(const KFSItem* items, int n) {
            it = items;
            if (n <= 0) return true;
            int cap = 16; while (cap < n * 2) cap *= 2;
            t = (int*)KernelHeap::Alloc((uint32_t)cap * sizeof(int));
            if (!t) return false;
            mask = cap - 1;
            for (int i = 0; i < cap; i++) t[i] = -1;
            for (int i = 0; i < n; i++) {
                int s = (int)(hash_str(items[i].name) & (uint32_t)mask);
                while (t[s] >= 0) s = (s + 1) & mask;
                t[s] = i;
            }
            return true;
        }
        int find(const char* name) const {
            if (!t) return -1;
            for (int s = (int)(hash_str(name) & (uint32_t)mask); t[s] >= 0; s = (s + 1) & mask)
                if (str_eq(it[t[s]].name, name)) return t[s];
            return -1;
        }
    };

    uint32_t store_type(uint32_t t) {
        return t == KVFS_FILE ? KFS_FILE : (t == KVFS_DIR || t == KVFS_MOUNTPOINT) ? KFS_DIR : t == KVFS_SYMLINK ? KFS_SYMLINK : KFS_FREE;
    }
    bool own_ino(const KVFSSaveEnt& k, KFSInode* n) {
        return k.save_ino && KFSNext::Node(k.save_ino, n) && n->serial == k.save_serial && n->type == store_type(k.type);
    }

    // first pass over the changed folders: which inodes belong to a file that is still there,
    // under whatever name. an inode is only taken over by name when nobody owns it: after
    // "mv a b" and a new "a" the bytes of b are still read from a's old inode.
    // ino: this folder on the new snapshot, when an earlier pass of this save has been here:
    // the names it wrote are given out again by the pass that follows.
    bool claim_dir(const char* path, uint32_t ino, bool all, int depth) {
        if (depth > 200) return false;
        Scheduler::CondResched();
        if (ino) {
            int m = 0;
            KFSItem* it = KFSNext::ReadDir(ino, &m);
            for (int i = 0; i < m; i++) g_used->drop(it[i].ino);
            if (it) KernelHeap::Free(it);
        }
        int n = 0;
        KVFSSaveEnt* k = KVFS::SaveList(path, &n);
        if (n < 0) return !KVFS::Exists(path);
        bool ok = true;
        for (int i = 0; i < n && ok; i++) {
            KFSInode in;
            bool own = own_ino(k[i], &in);
            if (own) g_owned->put(k[i].save_ino);
            if (store_type(k[i].type) == KFS_DIR && (all || !own || k[i].sub >= g_inc_from)) {
                PathBuf child;
                if (!child.ok()) { ok = false; break; }
                path_join(child, KVFS_MAX_PATH, path, k[i].name);
                if (!inc_skip(child)) ok = claim_dir(child, g_inc_pass && own ? k[i].save_ino : 0, !own, depth + 1);
            }
        }
        if (k) KernelHeap::Free(k);
        return ok;
    }

    // bytes below path that are not on the store yet, at most.
    uint64_t unsaved_bytes(const char* path, bool all, int depth) {
        int n = 0;
        KVFSSaveEnt* k = depth > 200 ? nullptr : KVFS::SaveList(path, &n);
        uint64_t sum = 0;
        for (int i = 0; i < n && k; i++) {
            KFSInode in;
            bool own = own_ino(k[i], &in);
            if (k[i].media) continue;
            if (k[i].type == KVFS_FILE) {
                if (!(own && (k[i].on_store || k[i].chg < g_inc_from))) sum += ((uint64_t)k[i].size + 4095) & ~4095ull;
            } else if (store_type(k[i].type) == KFS_DIR && (all || !own || k[i].sub >= g_inc_from)) {
                PathBuf child;
                if (!child.ok()) continue;
                path_join(child, KVFS_MAX_PATH, path, k[i].name);
                sum += unsaved_bytes(child, !own, depth + 1);
            }
        }
        if (k) KernelHeap::Free(k);
        return sum;
    }

    // it does not fit: the save goes on without it, says so, and tries again later
    void leave_out(const char* path, uint64_t need) {
        g_inc_part = true;
        KVFS::MarkChanged(path);
        for (int i = 0; i < g_nleft; i++) if (str_eq(g_left[i], path)) return;   // seen by an earlier pass
        uint64_t room = KFSNext::RoomBytes();
        g_inc_short += need > room ? need - room : 4096;
        SerialLogger::Log("[persist] no room for "); SerialLogger::Log(path); SerialLogger::Log("\r\n");
        g_left_key = g_left_key * 31 + hash_str(path);
        if (g_nleft >= LEFT_MAX) { g_left_more++; return; }
        int i = 0;
        for (; path[i] && i < 95; i++) g_left[g_nleft][i] = path[i];
        g_left[g_nleft++][i] = 0;
    }

    // the store has it, ram does not: was it never loaded this session?
    bool not_loaded(const char* dir, const char* child) {
        if (g_restore_lost) return true;
        if (!g_apps_restored && (str_eq(dir, "/apps") || under(dir, "/apps/bin") || under(dir, "/apps/lib"))) return true;
        return str_eq(child, "/opt/claude") || (str_eq(dir, "/opt/claude") && !KVFS::Exists("/opt/claude/claude") && KVFS::Exists("/opt/claude") && g_claude_unloaded);
    }

    // 1 the content is on the store, 0 not this time (the old content stays), -1 give the save up
    int save_content(const char* path, const KVFSSaveEnt& k, uint32_t ino) {
        int fd = KVFS::Open(path, 1);
        const void* id = nullptr;
        uint32_t size = 0;
        if (fd < 0 || !KVFS::HandleInfo(fd, &id, &size, nullptr) || id != k.id) {   // replaced since it was listed
            if (fd >= 0) KVFS::Close(fd);
            KVFS::MarkChanged(path);
            return 0;
        }
        int r = KFSNext::PutFile(ino, size, fd_stream, &fd);
        KVFS::Close(fd);
        if (r == 1) g_inc_edit = true;
        if (r >= 0) return 1;
        if (r == -2) leave_out(path, size);
        else { note_drop(path); g_inc_part = true; KVFS::MarkChanged(path); }
        return 0;
    }

    // brings folder `ino` of the new snapshot to what ram has at path. all: nothing below is
    // known to be saved. false: give the save up, the old snapshot stays.
    bool save_dir(const char* path, uint32_t ino, bool all, int depth) {
        if (depth > 200) { note_drop(path); return false; }
        Scheduler::CondResched();
        KVFSSaveEnt self;
        if (!KVFS::SaveEntry(path, &self)) return true;   // gone since it was listed: the next save sees it
        int nk = 0, no = 0;
        KVFSSaveEnt* kids = KVFS::SaveList(path, &nk);
        if (nk < 0) { if (!KVFS::Exists(path)) return true; note_drop(path); return false; }
        KFSItem* old = KFSNext::ReadDir(ino, &no);
        KFSItem* neu = nullptr;
        NameMap map;
        PathBuf child;
        bool ok = child.ok();
        if (no < 0) {   // this folder cannot be read on the disk any more: ram has what there is
            note_drop(path); g_inc_part = true; no = 0; old = nullptr;
        }
        ok = ok && map.init(old, no);
        if (ok && nk + no > 0) {
            neu = (KFSItem*)KernelHeap::Alloc((uint32_t)(nk + no) * sizeof(KFSItem));
            ok = neu != nullptr;
        }
        int nn = 0;
        const bool units = str_eq(path, "/apps") || str_eq(path, "/opt");
        const bool etc = under(path, SYS_ETC);
        for (int i = 0; i < nk && ok; i++) {
            Scheduler::CondResched();
            const KVFSSaveEnt& k = kids[i];
            const uint32_t type = store_type(k.type);
            if (type == KFS_FREE || k.media) continue;   // a device or pipe has nothing to save
            path_join(child, KVFS_MAX_PATH, path, k.name);
            if (inc_skip(child)) continue;
            KFSInode in;
            uint32_t cino = 0;
            const bool own = own_ino(k, &in);
            // this pass met the file in another folder already, so it was renamed under the walk.
            // giving it a second inode here left its bytes in the first one, which then lost its
            // last name and went: the file was gone. the next pass finds it in one place.
            if (own && g_used->has(k.save_ino) && KVFS::StoreMoves() != g_inc_moves) continue;
            const bool known = own && !g_used->has(k.save_ino);
            if (etc && type == KFS_FILE && !(known && k.chg < g_inc_from) && etc_unchanged(child)) continue;
            const int o = map.find(k.name);
            if (known) cino = k.save_ino;
            else if (o >= 0 && k.chg < g_inc_round && KFSNext::Node(old[o].ino, &in) && in.type == type &&
                     !g_owned->has(old[o].ino) && !g_used->has(old[o].ino)) cino = old[o].ino;
            const bool fresh = cino == 0;
            const bool look = !known || k.chg >= g_inc_from;
            const bool below = type == KFS_DIR && (!known || k.sub >= g_inc_from);
            // an app is saved whole or not at all: half of one is of no use
            if (units && below) {
                const uint64_t need = unsaved_bytes(child, !known, depth + 1);
                if (need > KFSNext::RoomBytes()) {
                    leave_out(child, need);
                    if (o >= 0 && !g_used->has(old[o].ino)) { g_used->put(old[o].ino); neu[nn++] = old[o]; }   // the copy the disk has
                    continue;
                }
            }
            if (fresh && !(cino = KFSNext::NewNode(type))) { note_drop(child); ok = false; break; }
            KFSNext::Node(cino, &in);
            const uint32_t serial = in.serial;
            bool keep = true;
            if (type == KFS_FILE) {
                if (look && !(known && k.on_store)) {
                    const int r = save_content(child, k, cino);
                    if (r < 0) { ok = false; break; }
                    if (r == 0 && fresh) keep = false;
                }
            } else if (type == KFS_SYMLINK && look) {
                KVFSStatInfo si;
                if (KVFS::StatInfo(child, &si, true) != KVFS_OK || si.type != KVFS_SYMLINK) keep = !fresh;
                else if (!KFSNext::PutLink(cino, si.LinkTarget())) { note_drop(child); ok = false; break; }
            }
            if (!keep) { KFSNext::FreeNode(cino); continue; }
            g_used->put(cino);
            if (!known) KVFS::SetSaved(child, k.id, cino, serial, false);
            if (look && KFSNext::SetMeta(cino, (uint16_t)k.mode, (uint16_t)k.uid, (uint16_t)k.gid, k.mtime)) g_inc_edit = true;
            if (below && !save_dir(child, cino, !known, depth + 1)) { ok = false; break; }
            neu[nn].ino = cino; neu[nn].type = type;
            int c = 0; for (; k.name[c] && c < KFS_LONG_NAME; c++) neu[nn].name[c] = k.name[c];
            neu[nn++].name[c] = 0;
        }
        // names the store has and ram has not
        bool same = ok;
        if (ok) {
            NameMap now;
            ok = now.init(neu, nn);
            for (int i = 0; i < no && ok; i++) {
                const int j = now.find(old[i].name);
                if (j >= 0 && neu[j].ino == old[i].ino && neu[j].type == old[i].type) continue;
                path_join(child, KVFS_MAX_PATH, path, old[i].name);
                if (j < 0 && not_loaded(path, child) && !inc_skip(child) && !g_owned->has(old[i].ino) && !g_used->has(old[i].ino)) {
                    g_used->put(old[i].ino);
                    neu[nn++] = old[i];
                    continue;
                }
                same = false;
                if (g_gone_n == g_gone_cap) {
                    int nc = g_gone_cap ? g_gone_cap * 2 : 256;
                    uint32_t* ng = (uint32_t*)KernelHeap::Alloc((uint32_t)nc * 4);
                    if (!ng) { ok = false; break; }
                    if (g_gone_n) memcpy(ng, g_gone, (uint32_t)g_gone_n * 4);
                    if (g_gone) KernelHeap::Free(g_gone);
                    g_gone = ng; g_gone_cap = nc;
                }
                g_gone[g_gone_n++] = old[i].ino;
            }
            if (nn != no) same = false;
        }
        if (ok && !same) {
            ok = KFSNext::WriteDir(ino, neu, nn);
            if (!ok) note_drop(path);
            g_inc_edit = true;
        }
        if (kids) KernelHeap::Free(kids);
        if (old) KernelHeap::Free(old);
        if (neu) KernelHeap::Free(neu);
        return ok;
    }

    // an inode without a name goes, and what is below it unless it lives on elsewhere
    bool drop_node(uint32_t ino, int depth) {
        if (g_used->has(ino) || depth > 200) return true;
        KFSInode in;
        if (!KFSNext::Node(ino, &in)) return true;
        if (in.type == KFS_DIR) {
            int n = 0;
            KFSItem* it = KFSNext::ReadDir(ino, &n);
            for (int i = 0; i < n; i++) drop_node(it[i].ino, depth + 1);
            if (it) KernelHeap::Free(it);
        }
        KFSNext::FreeNode(ino);
        g_inc_edit = true;
        return true;
    }

    // marks every inode that has a name at or below folder ino
    bool name_all(uint32_t ino, int depth) {
        g_used->put(ino);
        if (depth > 200) return false;
        Scheduler::CondResched();
        int n = 0;
        KFSItem* it = KFSNext::ReadDir(ino, &n);
        bool ok = n >= 0;
        for (int i = 0; i < n && ok; i++) {
            g_used->put(it[i].ino);
            if (it[i].type == KFS_DIR) ok = name_all(it[i].ino, depth + 1);
        }
        if (it) KernelHeap::Free(it);
        return ok;
    }

    // the last look before a commit that takes something away: every file whose bytes are still
    // read from the store has its inode in the new snapshot. it costs a walk through memory and
    // no disk; when it finds one missing, the old snapshot stays.
    bool all_there(const char* path, int depth) {
        if (depth > 200) return false;
        Scheduler::CondResched();
        int n = 0;
        KVFSSaveEnt* k = KVFS::SaveList(path, &n);
        if (n < 0) return !KVFS::Exists(path);
        bool ok = true;
        for (int i = 0; i < n && ok; i++) {
            KFSInode in;
            if (k[i].on_store && !own_ino(k[i], &in)) {
                SerialLogger::Log("[persist] a file would lose its bytes, not saved this time: ");
                SerialLogger::Log(path); SerialLogger::Log("/"); SerialLogger::Log(k[i].name); SerialLogger::Log("\r\n");
                ok = false;
            }
            if (store_type(k[i].type) != KFS_DIR) continue;
            PathBuf child;
            if (!child.ok()) { ok = false; break; }
            path_join(child, KVFS_MAX_PATH, path, k[i].name);
            if (!inc_skip(child)) ok = ok && all_there(child, depth + 1);
        }
        if (k) KernelHeap::Free(k);
        return ok;
    }

    // the inode of folder `path` in the new snapshot, made when it is missing. 0: failed
    uint32_t store_folder(const char* path) {
        uint32_t cur = KFS_ROOT_INODE;
        for (int i = 1; path[i]; ) {
            char name[KFS_LONG_NAME + 1];
            int c = 0;
            while (path[i] && path[i] != '/') { if (c < KFS_LONG_NAME) name[c++] = path[i]; i++; }
            name[c] = 0;
            while (path[i] == '/') i++;
            int n = 0;
            KFSItem* it = KFSNext::ReadDir(cur, &n);
            if (n < 0) return 0;
            uint32_t next = 0;
            for (int k = 0; k < n; k++) if (str_eq(it[k].name, name) && it[k].type == KFS_DIR) next = it[k].ino;
            if (!next) {
                KFSItem* more = (KFSItem*)KernelHeap::Alloc((uint32_t)(n + 1) * sizeof(KFSItem));
                next = more ? KFSNext::NewNode(KFS_DIR) : 0;
                if (next) {
                    int m = 0;
                    for (int k = 0; k < n; k++) if (!str_eq(it[k].name, name)) more[m++] = it[k];
                    more[m].ino = next; more[m].type = KFS_DIR;
                    for (int k = 0; k <= c; k++) more[m].name[k] = name[k];
                    if (!KFSNext::WriteDir(cur, more, m + 1)) next = 0;
                    g_inc_edit = true;
                }
                if (more) KernelHeap::Free(more);
            }
            if (it) KernelHeap::Free(it);
            if (!next) return 0;
            g_used->put(next);
            cur = next;
        }
        return cur;
    }

    // "Movie.mkv, Claude Code: no room, 240 MB more space is needed. Everything else is saved."
    void say_no_room() {
        int n = 0;
        auto add = [&](const char* s) { while (*s && n < (int)sizeof(g_left_text) - 1) g_left_text[n++] = *s++; };
        auto num = [&](uint64_t v) { char d[20]; int k = 0; do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k && n < (int)sizeof(g_left_text) - 1) g_left_text[n++] = d[--k]; };
        const int show = g_nleft < 2 ? g_nleft : 2;
        for (int i = 0; i < show; i++) {
            const char* base = g_left[i];
            for (const char* c = g_left[i]; *c; c++) if (*c == '/') base = c + 1;
            if (i) add(", ");
            char nm[33];   // a long name must not push the rest off the toast
            int c = 0; for (; base[c] && c < 32; c++) nm[c] = base[c];
            nm[c] = 0;
            if (base[c]) { nm[29] = nm[30] = nm[31] = '.'; }
            add(str_eq(g_left[i], "/opt/claude") ? "Claude Code" : nm);
        }
        const uint32_t more = (uint32_t)(g_nleft - show) + g_left_more;
        if (more) { add(" and "); num(more); add(" more"); }
        add(g_nleft + (int)g_left_more > 1 ? " are not saved, " : " is not saved, ");
        num((g_inc_short + 0xFFFFFu) >> 20);
        for (uint64_t v = g_inc_short >> 24; v; v >>= 1) g_left_key++;   // twice as much is news again
        add(" MB more space is needed. Everything else is saved.");
        g_left_text[n] = 0;
    }

    const char* inc_root_path(int i) { return i == INC_ETC && !g_etc_ready ? nullptr : INC_ROOTS[i]; }

    //  1 saved, 0 failed (the snapshot on the disk is untouched), 2 look again: files were
    //  renamed under the walk
    int save_inc_once(uint64_t t0) {
        uint32_t ph[4]; uint64_t pt = t0;
        auto lap = [&](int i) { uint64_t n = Timer::GetRealMs64(); ph[i] = (uint32_t)(n - pt); pt = n; };
        const char* roots[INC_N];
        for (int i = 0; i < INC_N; i++) roots[i] = INC_ROOTS[i];
        KVFS::SetSaveRoots(roots, INC_N);
        g_inc_moves = KVFS::StoreMoves();
        g_inc_round = KVFS::SaveRound();
        g_inc_from = g_inc_base;
        bool any = false;
        for (int i = 0; i < INC_N && !any; i++) any = !data_owned(INC_ROOTS[i]) && inc_root_path(i) && KVFS::ChangedSince(INC_ROOTS[i], g_inc_base);
        bool have;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            have = KFS::IsMounted() || kfs_mount();
        }
        if (!have && store_has_volume()) {
            SerialLogger::Log("[persist] SAVE FAILED: the saved volume cannot be read, it stays as it is\r\n");
            return 0;
        }
        if (have && !any) { g_inc_base = g_inc_round; g_saved_ms = Timer::GetRealMs64(); return 1; }
        const uint32_t vol = kfs_disk_blocks();
        KFSNext::SetBackend(kfs_rd, kfs_wr, nullptr);
        g_inc_edit = !have; g_inc_part = false; g_inc_short = 0; g_nleft = 0; g_left_more = 0; g_left_key = 0; g_gone_n = 0;
        Bits owned, used;
        bool ok = vol && KFSNext::BeginEdit(have ? KFS::Super() : nullptr, have ? KFS::Bitmap(nullptr) : nullptr, have ? KFS::InodeTable() : nullptr, vol);
        const uint32_t inodes = ok ? KFSNext::Super()->inode_count + 1000000u : 0;   // room for the new ones
        ok = ok && owned.init(inodes) && used.init(inodes);
        g_owned = &owned; g_used = &used;
        // a file renamed from a folder this walk has not seen yet into one it has been to already
        // would be in neither: then the folders that changed meanwhile are done once more. such a
        // pass takes a millisecond, so one without a rename in it comes soon.
        int r = 2;
        for (int pass = 0; ok && r == 2 && pass < 200; pass++) {
            g_inc_pass = pass;
            if (pass) {
                if (pass > 20) Scheduler::SleepMs(2);
                g_inc_moves = KVFS::StoreMoves();
                g_inc_from = g_inc_round;
                g_inc_round = KVFS::SaveRound();
            }
            for (int i = 0; i < INC_N && ok; i++) {
                const char* rt = inc_root_path(i);
                if (rt && !data_owned(rt) && KVFS::ChangedSince(rt, g_inc_from)) ok = claim_dir(rt, pass ? KFSNext::Lookup(rt) : 0, g_inc_from == 0, 0);
            }
            if (!pass) lap(0);
            for (int i = 0; i < INC_N && ok; i++) {
                const char* rt = inc_root_path(i);
                if (!rt || data_owned(rt) || !KVFS::Exists(rt) || !KVFS::ChangedSince(rt, g_inc_from)) continue;
                const uint32_t ino = store_folder(rt);
                KVFSSaveEnt e;
                if (ino && KVFS::SaveEntry(rt, &e) && KFSNext::SetMeta(ino, (uint16_t)e.mode, (uint16_t)e.uid, (uint16_t)e.gid, e.mtime)) g_inc_edit = true;
                ok = ino && save_dir(rt, ino, g_inc_from == 0, 0);
            }
            if (KVFS::StoreMoves() == g_inc_moves) r = 0;
        }
        if (ok && r == 0 && g_inc_pass) {   // several passes: what has no name now is found from the root
            memset(used.b, 0, (used.n + 7) / 8);
            ok = name_all(KFS_ROOT_INODE, 0);
            const uint32_t top = KFSNext::Super()->inode_count;
            for (uint32_t i = KFS_ROOT_INODE + 1; ok && i < top; i++)
                if (!used.has(i) && KFSNext::Node(i, nullptr)) { KFSNext::FreeNode(i); g_inc_edit = true; }
        }
        for (int i = 0; i < g_gone_n && ok && r == 0 && !g_inc_pass; i++) { drop_node(g_gone[i], 0); Scheduler::CondResched(); }
        if (ok && r == 0 && (g_inc_pass || g_gone_n))
            for (int i = 0; i < INC_N && r == 0; i++)
                if (inc_root_path(i) && !data_owned(INC_ROOTS[i]) && !all_there(INC_ROOTS[i], 0)) r = 2;
        lap(1);
        const bool nospace = !ok && KFSNext::OutOfSpace();
        KFSStats st = KFSNext::Stats();
        if (ok && r == 0 && !g_inc_edit) r = 1;
        else if (ok && r == 0) {
            KVFS::KeepNameless();
            KFSNext::SetFingerprint(0);
            if (KFSNext::CommitSnapshot([]() { return store_flush(); })) {
                r = 1;
                KFSSuper sb; uint8_t *bm, *in; uint32_t bmb, inb;
                if (KFSNext::Detach(&sb, &bm, &bmb, &in, &inb)) {
                    SpinLockCpuGuard g(g_vfs_lock);   // no lazy read runs while the tables change hands
                    KFS::Adopt(sb, bm, bmb, in, inb);
                }
            }
        }
        lap(2);
        KFSNext::Unmount();
        g_owned = g_used = nullptr;
        if (r == 1) {
            g_inc_base = g_inc_round;
            g_saved_ms = Timer::GetRealMs64();
            note_room();
            if (g_inc_edit) {
                SerialLogger::Log("[persist] saved "); SerialLogger::LogDec((int)st.files_written);
                SerialLogger::Log(" files, "); SerialLogger::LogDec((int)(st.bytes_written >> 10));
                SerialLogger::Log(" KB in "); SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0));
                SerialLogger::Log(" ms (look "); SerialLogger::LogDec((int)ph[0]);
                SerialLogger::Log(", write "); SerialLogger::LogDec((int)ph[1]);
                SerialLogger::Log(", commit "); SerialLogger::LogDec((int)ph[2]); SerialLogger::Log(")\r\n");
            }
            g_last_saved_bytes = st.bytes_written;
            if (g_nleft) { say_no_room(); SerialLogger::Log("[persist] "); SerialLogger::Log(g_left_text); SerialLogger::Log("\r\n"); }
            else g_left_text[0] = 0;
            if (g_save_dropped) {
                SerialLogger::Log("[persist] "); SerialLogger::LogDec((int)g_save_dropped);
                SerialLogger::Log(" item(s) could not be saved, first: "); SerialLogger::Log(g_save_first_drop); SerialLogger::Log("\r\n");
            }
        } else if (r == 0 || !ok) {
            r = 0;
            if (nospace) __atomic_store_n(&g_save_short, (uint64_t)(8u << 20), __ATOMIC_RELEASE);
            SerialLogger::Log(nospace ? "[persist] SAVE FAILED: no room for the folders themselves, the last snapshot stays: "
                                      : "[persist] SAVE FAILED: disk error or no memory, the last snapshot stays: ");
            SerialLogger::Log(g_save_dropped ? g_save_first_drop : "at the commit"); SerialLogger::Log("\r\n");
        }
        return r;
    }

    bool save_inc(uint64_t t0) {
        for (int turn = 0; ; turn++) {
            const int r = save_inc_once(t0);
            if (r != 2) return r == 1;
            if (turn == 3) { SerialLogger::Log("[persist] files keep being renamed, saving later\r\n"); return false; }
            Scheduler::SleepMs(100u << turn);
        }
    }

    // the restore by inode number: one read per folder, none per file
    void restore_dir(const char* path, uint32_t ino, int depth);
    void restore_item(const char* child, const KFSItem& it, int depth) {
        KFSInode in;
        if (lose_now() || depth > 200) { restore_lost(child); return; }
        { SpinLockCpuGuard g(g_vfs_lock); if (!KFS::Node(it.ino, &in) || in.type != it.type) { in.type = KFS_FREE; } }
        if (in.type == KFS_DIR) {
            if (KVFS::Mkdirs(child) != KVFS_OK) { restore_lost(child); return; }
            restore_dir(child, it.ino, depth + 1);
        } else if (in.type == KFS_SYMLINK) {
            PathBuf t;
            int64_t n = -1;
            if (t.ok() && in.size < KVFS_MAX_PATH) { SpinLockCpuGuard g(g_vfs_lock); n = KFS::ReadNodeAt(it.ino, in.serial, 0, t, in.size); }
            if (n <= 0) { restore_lost(child); return; }
            t[n] = 0;
            if (KVFS::Symlink(child, t) != KVFS_OK) { restore_lost(child); return; }
        } else if (in.type == KFS_FILE) {
            if (persist_test("restore") && test_keep_name(child)) { restore_lost(child); return; }
            if (in.size > 0xFFFFFFFFull) { restore_lost(child); return; }
            int r = in.size ? KVFS::WriteStoreFile(child, (uint32_t)in.size, it.ino, in.serial) : KVFS::WriteFile(child, "", 0);
            if (r != KVFS_OK) { restore_lost(child); return; }
        } else { restore_lost(child); return; }
        if (in.flags & KFS_FLAG_META) KVFS::RestoreMeta(child, in.mode, in.uid, in.gid, in.mtime);
        KVFS::SetSaved(child, nullptr, it.ino, in.serial, true);
    }
    void restore_dir(const char* path, uint32_t ino, int depth) {
        int n = 0;
        KFSItem* it;
        { SpinLockCpuGuard g(g_vfs_lock); it = KFS::ReadDir(ino, &n); }
        if (n < 0) { restore_lost(path); return; }
        PathBuf child;
        if (!child.ok()) { restore_lost(path); n = 0; }
        for (int i = 0; i < n; i++) {
            Scheduler::CondResched();
            path_join(child, KVFS_MAX_PATH, path, it[i].name);
            if (!inc_skip(child)) restore_item(child, it[i], depth);
        }
        if (it) KernelHeap::Free(it);
    }
    // the entries of one folder that ram does not have yet. an app that is there is left
    // alone, it may be a newer one; the folders apps share are filled up
    void restore_missing(const char* path, const char* but, int depth) {
        int n = 0;
        KFSItem* it = nullptr;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            uint32_t ino = KFS::Lookup(path);
            if (ino) it = KFS::ReadDir(ino, &n);
        }
        if (n < 0) restore_lost(path);
        for (int i = 0; i < n; i++) {
            PathBuf child;
            if (!child.ok()) { restore_lost(path); break; }
            path_join(child, KVFS_MAX_PATH, path, it[i].name);
            KVFSStatInfo si;
            if (inc_skip(child) || (but && str_eq(it[i].name, but))) continue;
            if (KVFS::StatInfo(child, &si, true) == KVFS_OK) {
                const bool shared = under(child, "/opt") || under(child, "/apps/bin") || under(child, "/apps/lib");
                if (shared && it[i].type == KFS_DIR && store_type(si.type) == KFS_DIR && depth < 200) restore_missing(child, nullptr, depth + 1);
                continue;
            }
            restore_item(child, it[i], depth);
        }
        if (it) KernelHeap::Free(it);
    }
}
void PersistStore::SetIncSave(bool on) { g_inc = on; }
bool PersistStore::IncSave() { return g_inc && g_cow_save; }
const char* PersistStore::Unreadable() { return g_save_dropped ? g_save_first_drop : ""; }
uint64_t PersistStore::LeftOutKey() { return g_left_text[0] ? (g_left_key ? g_left_key : 1) : 0; }
uint64_t PersistStore::LastSavedBytes() { return g_last_saved_bytes; }
static void note_room() {
    if (!KFS::IsMounted()) return;
    g_total_bytes = KFS::TotalBytes(); g_free_bytes = KFS::FreeBytes();
}
// where the files are kept, or why they are not, in words for the user
bool PersistStore::Where(uint64_t* used, uint64_t* total, uint32_t* ago_s, char* why, int cap) {
    if (used) *used = g_total_bytes > g_free_bytes ? g_total_bytes - g_free_bytes : 0;
    uint64_t lba = 0, blocks = 0;
    const bool ok = kfs_target(&lba, &blocks);
    if (total) *total = g_total_bytes ? g_total_bytes : blocks * 4096ull;
    if (ago_s) *ago_s = g_saved_ms ? (uint32_t)((Timer::GetRealMs64() - g_saved_ms) / 1000) : 0xFFFFFFFFu;
    const char* w = "";
    uint64_t lo, hi;
    if (ok && g_left_text[0]) {   // kept, but not all of it
        int i = 0;
        for (; why && g_left_text[i] && i < cap - 1; i++) why[i] = g_left_text[i];
        if (why && cap > 0) why[i] = 0;
        return true;
    }
    if (g_restore_incomplete) w = "The saved files could not be read at this start. They stay as they are; restart to try again.";
    else if (PersistStore::SavesBlocked()) w = "Nothing is saved until the next start.";
    else if (!ok) {
        const char* st = DiskLog::KfsStatus();
        auto has = [&](const char* s) { for (const char* a = st; *a; a++) { int i = 0; while (s[i] && a[i] == s[i]) i++; if (!s[i]) return true; } return false; };
        if (!NVMe::IsDetected()) w = "Kurono found no NVMe disk to keep files on.";
        else if (!DiskLog::PartitionRange(&lo, &hi)) w = "There is no KURONO partition on the disk.";
        else if (has("fragmented")) w = "KURONO.KFS lies on the disk in pieces, it has to be in one.";
        else if (has("not found")) w = "The file for them, KURONO.KFS, is missing on the KURONO partition.";
        else w = "KURONO.KFS on the KURONO partition cannot be used.";
    }
    int i = 0;
    for (; why && w[i] && i < cap - 1; i++) why[i] = w[i];
    if (why && cap > 0) why[i] = 0;
    return !w[0];
}

// the partition is there and only the file is missing: how big a new one would be. a part of
// the room stays free for logs, updates and guests. 0: cannot be made
uint64_t PersistStore::CanCreate() {
    uint64_t lo, hi, fr = 0, run = 0;
    if (PersistStore::Available() || __atomic_load_n(&g_raw_blocked, __ATOMIC_ACQUIRE) || NVMe::WriteGuardOn() || DataFs::Active()) return 0;
    if (!DiskLog::PartitionRange(&lo, &hi) || !DiskLog::RootSpace(&fr, &run)) return 0;
    const char* st = DiskLog::KfsStatus();
    bool missing = false;
    for (const char* a = st; *a && !missing; a++) { const char* s = "not found"; int i = 0; while (s[i] && a[i] == s[i]) i++; missing = !s[i]; }
    uint64_t sz = 0;
    if (!missing || DiskLog::StatRootFile("KURONO  KFS", &sz) != 2) return 0;   // 2: read fine and not there
    const uint64_t MB = 1ull << 20, keep = 128 * MB;
    if (fr < keep + 64 * MB) return 0;
    uint64_t want = fr - keep;
    if (want > run) want = run;
    if (want > 4095 * MB) want = 4095 * MB;
    want = want / MB * MB;
    return want >= 64 * MB ? want : 0;
}
// makes it under another name, clears its first megabyte (an old store may have lain there)
// and gives it its name last
bool PersistStore::CreateStore() {
    const uint64_t bytes = CanCreate();
    if (!bytes) return false;
    static const char* const tmp = "KFSNEW  TMP";
    DiskLog::RemoveRootFile(tmp);
    int r = DiskLog::CreateRootFileContig(tmp, bytes);
    uint8_t* z = r == 0 ? (uint8_t*)KernelHeap::Alloc(65536) : nullptr;
    bool ok = z != nullptr;
    if (z) memset(z, 0, 65536);
    for (uint32_t off = 0; ok && off < (1u << 20); off += 65536) ok = DiskLog::WriteRootFileAt(tmp, off, z, 65536) == 0;
    if (z) KernelHeap::Free(z);
    ok = ok && store_flush() && DiskLog::RenameRootFile(tmp, "KURONO  KFS") == 0;
    if (!ok) DiskLog::RemoveRootFile(tmp);
    ok = ok && DiskLog::RescanKfs() && PersistStore::Available();
    SerialLogger::Log(ok ? "[persist] made KURONO.KFS, MB " : "[persist] could not make KURONO.KFS, MB ");
    SerialLogger::LogDec((int)(bytes >> 20)); SerialLogger::Log("\r\n");
    if (ok) KVFS::SetLazyBackend(lazy_ensure_cb, lazy_read_cb);
    return ok;
}
bool PersistStore::Dirty() {
    if (!PersistStore::Available() || g_restore_incomplete) return false;
    for (int i = 0; i < INC_N; i++)
        if (inc_root_path(i) && !data_owned(INC_ROOTS[i]) && KVFS::ChangedSince(INC_ROOTS[i], g_inc_base)) return true;
    return false;
}

bool PersistStore::SaveTree() {
    __atomic_store_n(&g_save_short, (uint64_t)0, __ATOMIC_RELEASE);
    // a fresh datafs install has no KURONO.KFS, so an active data volume must still be a save
    // target, even when the KFS store is absent.
    if (!DataFs::Active() && !PersistStore::Available()) return false;
    if (DataFs::ReadOnly()) {   // every write was refused, there is nothing to lose here
        SerialLogger::Log("[persist] nothing to save: the data volume is read-only this boot\r\n");
        return true;
    }
    // while datafs owns the tree but does not serve it yet (a migration cut, or a synced volume
    // waiting for the next boot), KVFS holds only the restored /home /etc /root. A KFS snapshot
    // would then drop /apps and /opt from the migration source, so KURONO.KFS is left alone.
    if (!DataFs::Active() && DataFs::KfsSnapshotBlocked()) {
        SerialLogger::Log("[persist] save skipped: data-volume migration/ownership in progress; "
                          "KURONO.KFS left untouched\r\n");
        return true;
    }
    {
        int mode = __atomic_load_n(&g_save_mode, __ATOMIC_ACQUIRE);
        if (mode == 1) { __atomic_store_n(&g_save_deferred, true, __ATOMIC_RELEASE); return true; }
        if (mode == 2) return false;
    }
    {
        bool ok = false;
        if (PersistStore::IncSave() && !DataFs::Active() && PowerManager::SaveElsewhere(&ok)) return ok;
    }
    uint64_t save_t0 = Timer::GetRealMs64();
    if (!save_lock_acquire()) return false;
    SaveLockRelease save_lock;
    {   // a backup hold that landed after the mode check above must keep this save off the kfs
        int mode = __atomic_load_n(&g_save_mode, __ATOMIC_ACQUIRE);
        if (mode == 1) { __atomic_store_n(&g_save_deferred, true, __ATOMIC_RELEASE); return true; }
        if (mode == 2) return false;
    }
    g_save_dropped = 0; g_save_first_drop[0] = 0;
    wait_restore_done();

    // datafs: when the data volume serves every existing persistent root, there is
    // nothing left for KURONO.KFS to hold. A save is a commit of the volume (journal
    // + superblock counters + the device's own cache flush), not a KFS reformat.
    const char* proots[5] = { "/home", "/etc", "/root", "/apps", "/opt" };
    {
        bool any_kfs_root = false;
        for (int i = 0; i < 5; i++)
            if (KVFS::Exists(proots[i]) && !data_owned(proots[i])) any_kfs_root = true;
        if (DataFs::Active()) {
            // say which roots the walk leaves to the volume, so the log proves the
            // skip instead of only "save ok"
            SerialLogger::Log("[persist] save: the data volume serves");
            for (int i = 0; i < 5; i++) if (data_owned(proots[i])) {
                SerialLogger::Log(" "); SerialLogger::Log(proots[i]);
            }
            SerialLogger::Log(" (not snapshotted)\r\n");
        }
        if (DataFs::Active() && !any_kfs_root) {
            int src = DataFs::Sync();
            SerialLogger::Log(src == 0 ? "[persist] save ok in " : "[persist] save FAILED in ");
            SerialLogger::LogDec((int)(Timer::GetRealMs64() - save_t0));
            SerialLogger::Log(" ms (data volume active: committed the ext4 volume)\r\n");
            return src == 0;
        }
    }
    // (a data volume does not ask the kfs store: it returned above)
    if (g_restore_incomplete) {
        SerialLogger::Log("[persist] SAVE FAILED: not everything was loaded at start, the disk stays as it is\r\n");
        return false;
    }
    KFS::SetBackend(kfs_rd, kfs_wr, nullptr);

    if (PersistStore::IncSave()) return save_inc(save_t0);

    // incremental save: if the user data fingerprint matches the valid volume already
    // on disk, skip the whole rewrite. a save with no changes becomes a quick mount.
    uint64_t cur_fp = fingerprint_userdata();
    const uint64_t prog_now = prog_print();   // before the walk: a change during the save shows next time
    bool mounted;
    { SpinLockCpuGuard g(g_vfs_lock); mounted = KFS::IsMounted() || KFS::Mount(); }
    if (mounted) {
        uint64_t prev_fp = KFS::MountedFingerprint();
        if (prev_fp != 0 && prev_fp == cur_fp && !prog_changed()) {
            SerialLogger::Log("[persist] save ok in ");
            SerialLogger::LogDec((int)(Timer::GetRealMs64() - save_t0));
            SerialLogger::Log(" ms (user data unchanged, full rewrite skipped)\r\n");
            return true;
        }
    }

    if (g_cow_save) {
        const char* roots[6]; int nroots = 0;
        for (int i = 0; i < 5; i++) if (KVFS::Exists(proots[i]) && !data_owned(proots[i])) roots[nroots++] = proots[i];
        // in ext4 mode the volume holds /etc for programs too
        if (g_etc_ready && !data_owned("/etc")) roots[nroots++] = SYS_ETC;
        uint32_t vol = kfs_disk_blocks();
        // the user's files first: when the whole set does not fit, apps drop out one at a
        // time, the biggest first, never the documents because of an app
        g_nleft = 0;
        g_left_text[0] = 0;
        uint64_t first_short = 0;
        int r = vol ? save_cow(roots, nroots, cur_fp, vol, save_t0) : 0;
        while (r < 0) {
            if (!first_short) first_short = PersistStore::SaveShortBytes();
            if (!leave_out_largest()) break;
            r = save_cow(roots, nroots, cur_fp, vol, save_t0);
        }
        if (r >= 0) {
            if (r == 1) {
                __atomic_store_n(&g_save_short, (uint64_t)0, __ATOMIC_RELEASE);
                g_prog_base = prog_now; g_prog_dirty = false;
                if (g_nleft) {
                    say_left_out(first_short);
                    SerialLogger::Log("[persist] "); SerialLogger::Log(g_left_text); SerialLogger::Log("\r\n");
                }
            }
            return r == 1;
        }
        // formatting the only snapshot to rewrite it lost everything on a cut or a failed
        // write. keep what is saved and say that this save did not happen
        SerialLogger::Log("[persist] SAVE FAILED: no room for a second snapshot, the saved files stay as they were; free some space\r\n");
        KFS::SetBackend(kfs_rd, kfs_wr, nullptr);
        return false;
    }

    // an installed claude code exists only on the volume after a reboot and the
    // format below would erase it: bring it back into pmm first so the /opt
    // root writes it out again.
    if (KFS::IsMounted() && KFS::Exists("/opt/claude/claude")) {
        KVFSNode* on = KVFS::Resolve("/opt/claude/claude");
        if (!on || !on->content) {
            if (!PersistStore::ClaudeImage(nullptr, nullptr, true))
                SerialLogger::Log("[persist] WARNING: could not keep /opt/claude across this save\r\n");
        }
    }

    uint32_t blocks = kfs_disk_blocks();
    if (!blocks) {
        SerialLogger::Log("[persist] save FAILED: no usable KFS volume blocks in ");
        SerialLogger::LogDec((int)(Timer::GetRealMs64() - save_t0));
        SerialLogger::Log(" ms\r\n");
        return false;
    }
    // check the fit before Format. Format erases the previous snapshot, so when the user data
    // does not fit this volume's inodes and data blocks, refuse while the old volume is still
    // intact. A write that fails after Format loses the old snapshot, and any retry too, because
    // the fingerprint would not change.
    {
        MirrorNeed need = { 0, 0 };
        for (int i = 0; i < 5; i++)
            if (KVFS::Exists(proots[i]) && !data_owned(proots[i])) need_subtree(proots[i], &need);
        uint32_t cap_in = 0, cap_data = 0;
        if (!KFS::Layout(blocks, &cap_in, &cap_data) ||
            need.inodes + 2 > cap_in || need.data_blocks > cap_data) {   // +root +reserved
            SerialLogger::Log("[persist] save FAILED: user data needs ");
            SerialLogger::LogDec((int)need.inodes);
            SerialLogger::Log(" inodes / ");
            SerialLogger::LogDec((int)need.data_blocks);
            SerialLogger::Log(" data blocks, the KFS volume offers ");
            SerialLogger::LogDec((int)cap_in);
            SerialLogger::Log(" / ");
            SerialLogger::LogDec((int)cap_data);
            SerialLogger::Log("; keeping the previous snapshot\r\n");
            return false;
        }
    }
    if (g_restore_lost) {   // the format would erase what the restore could not bring back
        SerialLogger::Log("[persist] save FAILED: this start could not restore everything, the previous snapshot is kept\r\n");
        return false;
    }
    // lazy nodes still point at the volume the format is about to erase.
    for (int i = 0; i < 5; i++)
        if (KVFS::Exists(proots[i]) && !data_owned(proots[i])) materialize_subtree(proots[i]);
    if (!KFS::Format(blocks)) {
        SerialLogger::Log("[persist] save FAILED: KFS format error in ");
        SerialLogger::LogDec((int)(Timer::GetRealMs64() - save_t0));
        SerialLogger::Log(" ms\r\n");
        return false;
    }
    // apps persists too, so a large installed package survives reboot. /opt carries the
    // claude code binary, saved straight from its borrowed buffer.
    g_save_keep_links = (DataFs::ModeForThisBoot() != DataFs::KFS);
    bool wrote_ok = true;
    for (int i = 0; i < 5; i++)
        if (KVFS::Exists(proots[i]) && !data_owned(proots[i])) { if (!save_subtree(proots[i])) wrote_ok = false; }
    if (!wrote_ok) {
        // a partial mirror must never be committed as a success: do not stamp the
        // fingerprint (it would make the next save say "unchanged" and never retry the
        // dropped files), and report the count + first path.
        SerialLogger::Log("[persist] save FAILED: ");
        SerialLogger::LogDec((int)g_save_dropped);
        SerialLogger::Log(" item(s) could not be written (KFS full / out of inodes); first: ");
        SerialLogger::Log(g_save_first_drop[0] ? g_save_first_drop : "?");
        SerialLogger::Log("; the snapshot is INCOMPLETE\r\n");
        KFS::Unmount();
        return false;
    }
    KFS::SetFingerprint(cur_fp);   // stamp only a COMPLETE snapshot
    bool ok = KFS::Sync();
    if (ok) { g_prog_base = prog_now; g_prog_dirty = false; }
    KFSStats st = KFS::Stats();
    if (ok) {
        SerialLogger::Log("[persist] save ok in ");
        SerialLogger::LogDec((int)(Timer::GetRealMs64() - save_t0));
        SerialLogger::Log(" ms (full snapshot, ");
        SerialLogger::LogDec((int)st.files_written);
        SerialLogger::Log(" files, ");
        SerialLogger::LogDec((int)(st.bytes_written >> 20));
        SerialLogger::Log(" MB)\r\n");
    } else {
        SerialLogger::Log("[persist] save FAILED: KFS sync error in ");
        SerialLogger::LogDec((int)(Timer::GetRealMs64() - save_t0));
        SerialLogger::Log(" ms\r\n");
    }
    // the save is on disk - drop the ~36 mb of in-ram kfs metadata. the next
    // persist op remounts on demand (kfs_ensure_mounted).
    KFS::Unmount();
    return ok;
}

// cheap-ish watch on claude's own directory only: the autosave worker hashes
// this every few seconds to notice a session/history write without reading the
// whole user-data set.
uint64_t PersistStore::ClaudeFingerprint() {
    uint64_t h = 1469598103934665603ull;   // fnv offset basis
    if (KVFS::Exists("/home/user/.claude")) fingerprint_subtree("/home/user/.claude", &h);
    if (h == 0) h = 1;
    return h;
}

// lazy kvfs backing: file bytes stay in the KFS volume until something reads
// them, so a restore only builds the tree (no 26 mb of /home or 288 mb of /apps
// heap copies at boot). a read remounts the volume if the idle trim dropped the
// metadata caches.
static bool kfs_ensure_mounted_locked();   // caller holds g_vfs_lock
static bool lazy_ensure_cb() { return kfs_ensure_mounted_locked(); }
static int64_t lazy_read_cb(const char* path, uint64_t off, void* buf, uint64_t len) {
    if (!kfs_ensure_mounted_locked()) return -1;
    if (path[0] == 'i') {   // "ino:" inode serial, KVFS::WriteStoreFile
        uint32_t v[2] = { 0, 0 };
        for (int k = 0; k < 16; k++) { const char c = path[4 + k]; v[k / 8] = (v[k / 8] << 4) | (uint32_t)(c <= '9' ? c - '0' : c - 'a' + 10); }
        return KFS::ReadNodeAt(v[0], v[1], off, buf, len);
    }
    return KFS::ReadFileAt(path, off, buf, len);
}

// bring every lazy file in a subtree into ram. SaveTree formats the volume, so
// any node still backed by the old volume must be read before the format.
static void materialize_subtree(const char* path) {
    if (scratch_path(path)) return;
    KVFSNode* node = KVFS::Resolve(path);
    if (!node) return;
    if (node->type == KVFS_FILE) { if (node->lazy_kfs) KVFS::Materialize(node); return; }
    if (!node->is_dir()) return;
    int cap = node->child_count;
    if (cap <= 0) return;
    int n = 0;
    KVFSEntry* kids = KVFS::ListCopy(path, &n);
    if (!kids) return;
    for (int i = 0; i < n; i++) {
        char* child = (char*)KernelHeap::Alloc(4096);
        if (!child) continue;
        path_join(child, 4096, path, kids[i].name);
        materialize_subtree(child);
        KernelHeap::Free(child);
    }
    KernelHeap::Free(kids);
}

void PersistStore::RestoreSystemEtc() {
    if (g_etc_ready || data_owned("/etc")) return;
    etc_baseline(SYS_ETC);
    if (PersistStore::Available() && kfs_ensure_mounted() && KFS::IsDir(SYS_ETC)) {
        if (PersistStore::IncSave()) restore_dir(SYS_ETC, KFS::Lookup(SYS_ETC), 0);
        else restore_subtree(SYS_ETC);
        SerialLogger::Log("[persist] restored the /etc changes of programs\r\n");
    }
    g_etc_ready = true;
}

bool PersistStore::LoadTree() {
    if (!PersistStore::Available()) return false;
    KFS::SetBackend(kfs_rd, kfs_wr, nullptr);
    if (!kfs_mount()) {
        if (store_has_volume()) g_restore_incomplete = true;
        return false;
    }
    KVFS::SetLazyBackend(lazy_ensure_cb, lazy_read_cb);
    note_room();
    // restores the small user data trees at boot: /home, /etc, /root, /var/lib and
    // /system/var/lib. /apps is skipped on purpose and restored later at launch, because
    // reading it early stalled firefox.
    const char* roots[5] = { "/home", "/etc", "/root", "/var/lib", "/system/var/lib" };
    for (int i = 0; i < (PersistStore::IncSave() ? 5 : 3); i++) {
        if (data_owned(roots[i])) {
            SerialLogger::Log("[persist] not restoring "); SerialLogger::Log(roots[i]);
            SerialLogger::Log(": the data volume serves it\r\n");
            continue;
        }
        if (PersistStore::IncSave()) { if (KFS::IsDir(roots[i])) { KVFS::Mkdirs(roots[i]); restore_dir(roots[i], KFS::Lookup(roots[i]), 0); } }
        else if (KFS::Exists(roots[i])) restore_subtree(roots[i]);
    }
    if (PersistStore::IncSave()) {
        if (!data_owned("/opt")) restore_missing("/opt", "claude", 0);
        g_prog_base = prog_print();
        SerialLogger::Log("[persist] restored the saved files (apps when they are needed)\r\n");
        return true;
    }
    // /opt was saved but never came back. claude's image loads when it is started.
    if (!data_owned("/opt") && KFS::IsDir("/opt")) {
        Collected c; c.names = nullptr; c.isdir = nullptr; c.count = 0; c.cap = 0;
        if (KFS::List("/opt", collect_cb, &c) < 0) c.bad = true;
        if (c.cut || c.bad) restore_lost("/opt");
        for (int i = 0; i < c.count; i++) {
            if (str_eq(c.names[i], "claude")) continue;
            PathBuf child;
            if (!child.ok()) { restore_lost("/opt"); continue; }
            path_join(child, KVFS_MAX_PATH, "/opt", c.names[i]);
            restore_entry(child, c.isdir[i]);
        }
        if (c.names) KernelHeap::Free(c.names);
        if (c.isdir) KernelHeap::Free(c.isdir);
    }
    g_prog_base = prog_print();
    SerialLogger::Log("[persist] restored kvfs user data from KFS volume (apps deferred)\r\n");
    return true;
}

// mount the KFS volume only if it is not already mounted. each KFS::Mount()
// FREES and re-allocates the ~36 mb in-ram bitmap+inode caches; calling it
// repeatedly at launch time (HasPersistedFirefox then RestoreApps) churned those
// large blocks on the live, fragmented desktop heap. the boot-time LoadTree
// already left the volume mounted, so reuse that state.
static bool kfs_ensure_mounted_locked() {
    KFS::SetBackend(kfs_rd, kfs_wr, nullptr);
    if (KFS::IsMounted()) return true;
    return KFS::Mount();
}
static bool kfs_ensure_mounted() {
    SpinLockCpuGuard g(g_vfs_lock);
    return kfs_ensure_mounted_locked();
}

bool PersistStore::IsRestoring() { return __atomic_load_n(&g_restoring, __ATOMIC_ACQUIRE); }

bool PersistStore::DropCaches() {
    // a save reads the mounted volume from start to end, and a lazy file read holds the
    // vfs lock: freeing the tables under either is a use after free.
    if (__atomic_load_n(&g_save_busy, __ATOMIC_ACQUIRE) || IsRestoring()) return false;
    SpinLockCpuGuard g(g_vfs_lock);
    if (__atomic_load_n(&g_save_busy, __ATOMIC_ACQUIRE) || IsRestoring()) return false;   // a save may have started
    if (!KFS::IsMounted()) return false;
    KFS::Unmount();
    return true;
}

bool PersistStore::RestoreApps() {
    // /apps is served in place from the data volume: there is no KFS copy to bring
    // back, and the check must come before Available() (a datafs install has no KFS).
    if (data_owned("/apps")) return true;
    if (!PersistStore::Available()) return false;
    SerialLogger::Log("[fftl] RestoreApps: available\r\n");   // launch timeline
    if (!kfs_ensure_mounted()) return false;
    SerialLogger::Log("[fftl] RestoreApps: mounted\r\n");
    if (!KFS::Exists("/apps")) return false;
    SerialLogger::Log("[fftl] RestoreApps: /apps exists\r\n");
    // already restored this boot? a populated /apps/firefox means RestoreApps ran
    // (or the install path created it), so don't re-read 288 mb.
    // a restore already running (it yields per file): wait for it, then this one is
    // satisfied by the populated tree.
    if (__atomic_load_n(&g_restoring, __ATOMIC_ACQUIRE)) { wait_restore_done(); return true; }
    if (g_apps_restored) return true;
    __atomic_store_n(&g_restoring, true, __ATOMIC_RELEASE);
    if (prog_changed()) g_prog_dirty = true;
    uint64_t t0 = Timer::GetRealMs64();
    if (PersistStore::IncSave()) restore_missing("/apps", nullptr, 0);
    else {
        // apps are saved one at a time, and an app that is already there is never overwritten.
        // Otherwise a reinstall hides every other saved app, and the next save drops them.
        Collected c; c.names = nullptr; c.isdir = nullptr; c.count = 0; c.cap = 0;
        if (KFS::List("/apps", collect_cb, &c) < 0) c.bad = true;
        if (c.cut || c.bad) restore_lost("/apps");
        for (int i = 0; i < c.count; i++) {
            PathBuf child;
            if (!child.ok()) { restore_lost("/apps"); continue; }
            path_join(child, KVFS_MAX_PATH, "/apps", c.names[i]);
            if (scratch_path(child)) continue;
            KVFSStatInfo si;
            if (KVFS::StatInfo(child, &si, true) == KVFS_OK) continue;
            restore_entry(child, c.isdir[i]);
        }
        if (c.names) KernelHeap::Free(c.names);
        if (c.isdir) KernelHeap::Free(c.isdir);
    }
    g_apps_restored = true;
    g_prog_base = prog_print();
    uint64_t t1 = Timer::GetRealMs64();
    __atomic_store_n(&g_restoring, false, __ATOMIC_RELEASE);
    SerialLogger::Log("[persist] restored /apps from KFS volume in ");
    SerialLogger::LogDec((int)(t1 - t0)); SerialLogger::Log(" ms\r\n");
    // NOTE: no KFS::Unmount() here - RestoreApps runs on the firefox LAUNCH
    // path, right before gecko's fragile multi-threaded startup, and freeing
    // ~36 mb of heap in that window perturbs the flaky SMP bringup. the caches
    // are released by SaveTree() (post-install) instead; a restored boot keeps
    // them, which is a bounded one-time cost, not a leak.
    return true;
}

// unloaded means missing under /apps is not a removal: the next save keeps the app in
// the store, and RestoreApps brings it back without a reinstall from FIREFOX.TAR or
// the network.
bool PersistStore::UnloadFirefox() {
    if (data_owned("/apps") || !PersistStore::Available()) return false;
    if ((PersistStore::IncSave() || prog_changed()) && !PersistStore::SaveTree()) return false;
    if (PersistStore::LeftOutKey() || !PersistStore::HasPersistedFirefox()) return false;   // the store has no whole copy
    // no save may look while the files go one by one: it would take the ones that are gone
    // already for deleted. and what changed there since the save above is not on the disk.
    if (!save_lock_acquire()) return false;
    SaveLockRelease lock;
    if (PersistStore::IncSave() && KVFS::ChangedSince("/apps/firefox", g_inc_base)) return false;
    g_apps_restored = false;
    VfsWalk::RmTree("/apps/firefox");
    g_prog_base = prog_print();
    g_prog_dirty = false;
    return true;
}

// last HasPersistedFirefox() probe result (-1 = never probed). volatile: the
// probe runs on boot-init/shell processes, the cached read on the gui.
static volatile int g_ff_persisted_probe = -1;

bool PersistStore::HasPersistedFirefox() {
    if (!PersistStore::Available()) { g_ff_persisted_probe = 0; return false; }
    bool have = false;
    {
        SpinLockCpuGuard g(g_vfs_lock);   // the mount and the lookup stay one section
        if (!kfs_ensure_mounted_locked()) { g_ff_persisted_probe = 0; return false; }
        // a non-empty firefox binary in the on-disk volume == a reusable install.
        have = KFS::Exists("/apps/firefox/firefox") &&
               KFS::FileSize("/apps/firefox/firefox") > 0;
    }
    g_ff_persisted_probe = have ? 1 : 0;
    return have;
}

bool PersistStore::HasPersistedFirefoxCached() {
    return g_ff_persisted_probe == 1;
}

bool PersistStore::ClaudeImage(const uint8_t** buf, uint64_t* len, bool load) {
    static const char* path = "/opt/claude/claude";
    if (data_owned("/opt")) {   // it lies on the data volume: read it into its own block
        KVFSStatInfo si;
        if (KVFS::StatInfo(path, &si, false) != KVFS_OK || si.type != KVFS_FILE ||
            si.size < 4096 || si.size > 0xF0000000ull) return false;
        if (!load || !buf) return true;
        uint64_t al = (si.size + 4095) & ~4095ull;
        uint8_t* m = (uint8_t*)PMM::AllocBytes((size_t)al);
        if (!m) { SerialLogger::Log("[persist] claude: no contiguous memory for the image\r\n"); return false; }
        uint64_t at = 0;
        while (at < si.size) {
            uint32_t want = si.size - at < (4u << 20) ? (uint32_t)(si.size - at) : (4u << 20);
            int got = KVFS::ReadFileAt(path, (uint32_t)at, m + at, want);
            if (got != (int)want) break;
            at += want;
        }
        if (at != si.size || m[0] != 0x7F || m[1] != 'E' || m[2] != 'L' || m[3] != 'F') {
            SerialLogger::Log("[persist] claude: the copy on the data volume is not readable\r\n");
            PMM::FreeBytes(m, (size_t)al);
            return false;
        }
        *buf = m;
        if (len) *len = si.size;
        return true;
    }
    KVFSNode* n = KVFS::Resolve(path);
    if (n && n->type == KVFS_FILE && n->content && n->size >= 4096) {
        if (buf) *buf = n->content;
        if (len) *len = n->size;
        return true;
    }
    if (!PersistStore::Available()) return false;
    int64_t sz = 0;
    uint64_t alloc = 0, t0 = 0;
    uint8_t* mem = nullptr;
    {
        SpinLockCpuGuard g(g_vfs_lock);   // mount, size and read stay with the kfs readers
        if (!kfs_ensure_mounted_locked()) return false;
        sz = KFS::FileSize(path);
        if (sz < 4096 || sz > (int64_t)0xF0000000ll) return false;
        if (!load) return true;
        alloc = ((uint64_t)sz + 4095) & ~4095ull;
        mem = (uint8_t*)PMM::AllocBytes((size_t)alloc);
        if (!mem) { SerialLogger::Log("[persist] claude: no contiguous memory for the image\r\n"); return false; }
        t0 = Timer::GetRealMs64();
        int64_t got = KFS::ReadFile(path, mem, (uint64_t)sz);
        if (got != sz) {
            SerialLogger::Log("[persist] claude: short read from the volume\r\n");
            PMM::FreeBytes(mem, (size_t)alloc);
            return false;
        }
    }
    KVFS::Mkdirs("/opt/claude");
    if (KVFS::WriteFileStatic(path, mem, (uint32_t)sz) != 0) {
        PMM::FreeBytes(mem, (size_t)alloc);
        return false;
    }
    KVFS::Chmod(path, 0755);
    if (PersistStore::IncSave()) {
        KFSInode in; uint32_t ino;
        { SpinLockCpuGuard g(g_vfs_lock); ino = KFS::Lookup(path); if (!KFS::Node(ino, &in)) ino = 0; }
        if (ino) KVFS::SetSaved(path, nullptr, ino, in.serial, true);   // ram has the very bytes of the store
    }
    g_claude_unloaded = false;
    SerialLogger::Log("[persist] claude: restored ");
    SerialLogger::LogDec((int)(sz >> 20));
    SerialLogger::Log(" MB from the volume in ");
    SerialLogger::LogDec((int)(Timer::GetRealMs64() - t0));
    SerialLogger::Log(" ms\r\n");
    if (buf) *buf = mem;
    if (len) *len = (uint64_t)sz;
    return true;
}
// end of file.
