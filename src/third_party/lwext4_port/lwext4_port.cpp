//  kurono os - lwext4 bridge implementation
//
//  See lwext4_port.h for the threading and callback contract. The only job
//  wired up today is journal replay at mount time.

#include "lwext4_port.h"

#include "../../kernel/heap.h"
#include "../../kernel/time.h"
#include "../../drivers/serial.h"
#include "../../proc/spinlock.h"

extern "C" {
#include <ext4.h>
#include <ext4_blockdev.h>
#include <ext4_errno.h>
#include <ext4_types.h>
#include <ext4_fs.h>
#include <ext4_super.h>
#include <ext4_crc32.h>
#include <ext4_bcache.h>
#include <ext4_journal.h>
}

// ── freestanding libc pieces lwext4 needs that the kernel does not provide ──
// memcpy/memset/memcmp/memmove/strlen live in kernel/types.cpp already.

extern "C" int strcmp(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

extern "C" int strncmp(const char* a, const char* b, size_t n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

extern "C" char* strcpy(char* dst, const char* src) {
    char* d = dst;
    while ((*d++ = *src++)) {}
    return dst;
}

extern "C" char* strncpy(char* dst, const char* src, size_t n) {
    size_t i = 0;
    while (i < n && src[i]) { dst[i] = src[i]; i++; }
    while (i < n) dst[i++] = 0;
    return dst;
}

static void lw_swap(uint8_t* a, uint8_t* b, size_t n) {
    while (n--) { uint8_t t = *a; *a++ = *b; *b++ = t; }
}

// qsort for lwext4's htree directory sort (ext4_dir_idx.c). Plain recursive
// quicksort with a byte swap; only a few thousand entries at most.
static void lw_qsort(uint8_t* base, size_t n, size_t sz,
                     int (*cmp)(const void*, const void*)) {
    while (n > 8) {
        size_t mid = n / 2;
        if (cmp(base, base + mid * sz) < 0) lw_swap(base, base + mid * sz, sz);
        if (cmp(base, base + (n - 1) * sz) < 0) lw_swap(base, base + (n - 1) * sz, sz);
        if (cmp(base + mid * sz, base + (n - 1) * sz) < 0)
            lw_swap(base + mid * sz, base + (n - 1) * sz, sz);
        lw_swap(base + mid * sz, base + (n - 1) * sz, sz);
        uint8_t* pivot = base + (n - 1) * sz;
        size_t i = 0;
        for (size_t j = 0; j < n - 1; j++) {
            if (cmp(base + j * sz, pivot) <= 0) {
                if (i != j) lw_swap(base + i * sz, base + j * sz, sz);
                i++;
            }
        }
        lw_swap(base + i * sz, base + (n - 1) * sz, sz);
        // recurse into the smaller half, loop on the larger
        if (i < n - i - 1) {
            lw_qsort(base, i, sz, cmp);
            base += (i + 1) * sz;
            n -= i + 1;
        } else {
            lw_qsort(base + (i + 1) * sz, n - i - 1, sz, cmp);
            n = i;
        }
    }
    for (size_t i = 1; i < n; i++) {
        for (size_t j = i; j > 0 && cmp(base + (j - 1) * sz, base + j * sz) > 0; j--)
            lw_swap(base + (j - 1) * sz, base + j * sz, sz);
    }
}

extern "C" void qsort(void* base, size_t nmemb, size_t size,
                      int (*cmp)(const void*, const void*)) {
    if (base && nmemb > 1 && size) lw_qsort((uint8_t*)base, nmemb, size, cmp);
}

// ── lwext4 allocator (CONFIG_USE_USER_MALLOC) ──────────────────────────────

extern "C" void* ext4_user_malloc(size_t size) {
    return KernelHeap::Alloc(size ? size : 1);
}

extern "C" void* ext4_user_calloc(size_t count, size_t size) {
    size_t n = count * size;
    if (size && n / size != count) return nullptr;
    void* p = KernelHeap::Alloc(n ? n : 1);
    if (p) memset(p, 0, n);
    return p;
}

extern "C" void* ext4_user_realloc(void* ptr, size_t size) {
    return KernelHeap::Realloc(ptr, size ? size : 1);
}

extern "C" void ext4_user_free(void* ptr) {
    if (ptr) KernelHeap::Free(ptr);
}

// ── block device over the caller's read/write callbacks ────────────────────

namespace {

struct LwDev {
    LwExt4::ReadFn  rd;
    LwExt4::WriteFn wr;
    void*           ctx;
    uint64_t        base;      // absolute byte offset of the filesystem
    uint32_t        sector;    // physical sector size
    // replay only (satoru)
    bool            fixsb;
    LwExt4::FlushFn flush;
    void*           fctx;
    uint64_t        jsb;       // byte offset of the journal superblock, 0 = not replaying
    int             sbs;       // 1: a superblock image waits in sbimg, 2: the log is marked empty
    uint8_t         sbimg[1024];
};

LwDev            g_dev;
struct ext4_blockdev      g_bd;
struct ext4_blockdev_iface g_iface;
uint8_t*         g_bbuf;
Spinlock         g_lock;
uint64_t         g_calls, g_replayed, g_failed;
// set if ext4_umount() failed after a replay: v1.1.3 then keeps the mount
// point, the device and its block cache alive (the superblock could not be
// written). Freeing our buffer or unregistering the device under it would
// leave lwext4 writing through stale pointers, so the bridge wedges itself
// instead and every later replay reports failure (the driver stays read-only).
bool             g_wedged;

int lw_open(struct ext4_blockdev*) { return EOK; }
int lw_close(struct ext4_blockdev*) { return EOK; }

int lw_bread(struct ext4_blockdev*, void* buf, uint64_t blk_id, uint32_t blk_cnt) {
    if (!blk_cnt) return EOK;
    uint64_t off = g_dev.base + blk_id * (uint64_t)g_dev.sector;
    uint64_t len = (uint64_t)blk_cnt * g_dev.sector;
    if (len > 0xFFFFFFFFull) return EIO;
    if (g_dev.rd(off, (uint32_t)len, buf, g_dev.ctx) != 0) return EIO;
    if (g_dev.fixsb && off - g_dev.base == 1024 && len >= 1024) {
        // a cut in the middle of the superblock's own write leaves one new and one old sector, and
        // so a wrong checksum. the whole image is in the log: let the replay reach it. (satoru)
        uint8_t* b = (uint8_t*)buf;
        uint32_t c = ext4_crc32c(0xFFFFFFFFu, b, 1020);
        if ((*(const uint32_t*)(b + 100) & 0x400u) && *(const uint32_t*)(b + 1020) != c) {
            SerialLogger::Log("[lwext4] superblock checksum wrong before the replay (a torn write?)\r\n");
            memcpy(b + 1020, &c, 4);
        }
    }
    return EOK;
}

int lw_bwrite(struct ext4_blockdev*, const void* buf, uint64_t blk_id, uint32_t blk_cnt) {
    if (!blk_cnt) return EOK;
    uint64_t off = g_dev.base + blk_id * (uint64_t)g_dev.sector;
    uint64_t len = (uint64_t)blk_cnt * g_dev.sector;
    if (len > 0xFFFFFFFFull) return EIO;
    if (g_dev.jsb) {
        // recovery writes the superblock from its own copy, in place and before anything is
        // flushed. hold it back: the image that counts is the one from the log, and it goes out
        // with the other blocks before the log is marked empty. what comes after that is
        // lwext4's idea of a clean superblock, which is the mount's job here. (satoru)
        if (off - g_dev.base == 1024 && len == 1024) {
            if (g_dev.sbs != 2) { memcpy(g_dev.sbimg, buf, 1024); g_dev.sbs = 1; }
            return EOK;
        }
        if (off - g_dev.base == g_dev.jsb) {
            if (g_dev.sbs == 1 && g_dev.wr(g_dev.base + 1024, 1024, g_dev.sbimg, g_dev.ctx) != 0) return EIO;
            if (g_dev.flush && !g_dev.flush(g_dev.fctx)) return EIO;
            g_dev.sbs = 2;
        }
    }
    return g_dev.wr(off, (uint32_t)len, buf, g_dev.ctx) == 0 ? EOK : EIO;
}

constexpr uint16_t LW_SB_MAGIC_OFF    = 56;
constexpr uint16_t LW_SB_FCOMPAT_OFF  = 92;
constexpr uint16_t LW_SB_MAGIC        = 0xEF53;
constexpr uint32_t LW_FCOM_HAS_JOURNAL = 0x0004;

// Timestamps: jbd2 replay never writes i-node times, but a replayed
// superblock/group descriptor carries none either; lwext4 v1.1.3 stamps the
// superblock's write/mount times and any metadata it writes itself. Give it
// the kernel's realtime clock so a filesystem recovered here is not left with
// 1970 timestamps. lwext4 only ever calls this from its own single-threaded
// code under our one lock, and TimeManager is irq-safe. (satoru)
uint32_t lw_now_utc() {
    uint64_t us = TimeManager::NowUTC().us;
    uint64_t s = us / 1000000ull;
    return s > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)s;
}

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// the device the callbacks reach, registered under `name` for ext4_mount (null: not registered)
bool lw_setup(LwExt4::ReadFn rd, LwExt4::WriteFn wr, void* ctx,
              uint64_t off, uint64_t bytes, uint32_t sector, const char* name) {
    if (!rd || !bytes) return false;
    if (sector != 512 && sector != 4096) sector = 512;
    bytes -= bytes % sector;
    if (!bytes) return false;

    g_dev.rd = rd; g_dev.wr = wr; g_dev.ctx = ctx;
    g_dev.base = off; g_dev.sector = sector; g_dev.jsb = 0; g_dev.fixsb = false;

    g_bbuf = (uint8_t*)KernelHeap::Alloc(sector);
    if (!g_bbuf) return false;

    ext4_clock_setup(lw_now_utc);
    memset(&g_bd, 0, sizeof(g_bd));
    memset(&g_iface, 0, sizeof(g_iface));
    g_iface.open    = lw_open;
    g_iface.bread   = lw_bread;
    g_iface.bwrite  = lw_bwrite;
    g_iface.close   = lw_close;
    g_iface.ph_bsize = sector;
    g_iface.ph_bcnt  = bytes / sector;
    g_iface.ph_bbuf  = g_bbuf;
    g_bd.bdif = &g_iface;
    g_bd.part_offset = 0;         // callbacks add the partition base
    g_bd.part_size   = bytes;

    if (name && ext4_device_register(&g_bd, name) != EOK) {
        KernelHeap::Free(g_bbuf);
        g_bbuf = nullptr;
        return false;
    }
    return true;
}

}  // namespace

int LwExt4::ReplayJournal(ReadFn rd, WriteFn wr, void* dev_ctx,
                          uint64_t part_off, uint64_t part_bytes,
                          uint32_t sector, FlushFn flush, void* flush_ctx) {
    if (!rd || !wr || !part_bytes) return -1;
    if (sector != 512 && sector != 4096) sector = 512;
    if (part_bytes % sector) part_bytes -= part_bytes % sector;
    if (!part_bytes) return -1;

    SpinLockCpuGuard g(g_lock);
    g_calls++;

    // an unclean fs with no journal (ext2) cannot be made safe by replay, so the caller must stay
    // read-only.
    uint8_t sb[1024];
    if (rd(part_off + 1024, sizeof(sb), sb, dev_ctx) != 0) { g_failed++; return -1; }
    if (le16(sb + LW_SB_MAGIC_OFF) != LW_SB_MAGIC) { g_failed++; return -1; }
    if (!(le32(sb + LW_SB_FCOMPAT_OFF) & LW_FCOM_HAS_JOURNAL)) return -2;

    // the replay alone, not a mount: ext4_mount writes "errors" into the superblock first and
    // ext4_recover frees orphans outside the journal, so a second power cut in there left a volume
    // nobody could trust. replaying is repeatable until the log is marked empty. (satoru)
    if (!lw_setup(rd, wr, dev_ctx, part_off, part_bytes, sector, nullptr)) { g_failed++; return -1; }
    g_dev.fixsb = true;
    g_dev.flush = flush;
    g_dev.fctx = flush_ctx;
    g_dev.sbs = 0;
    struct ext4_fs* fs = (struct ext4_fs*)ext4_user_calloc(1, sizeof(struct ext4_fs));
    struct jbd_fs* jf = (struct jbd_fs*)ext4_user_calloc(1, sizeof(struct jbd_fs));
    struct ext4_bcache* bc = (struct ext4_bcache*)ext4_user_calloc(1, sizeof(struct ext4_bcache));
    int result = -1, rc = ENOMEM;
    if (fs && jf && bc && (rc = ext4_block_init(&g_bd)) == EOK) {
        bool cache = false;
        rc = ext4_fs_init(fs, &g_bd, true);
        const uint32_t bs = rc == EOK ? ext4_sb_get_block_size(&fs->sb) : 0;
        if (rc == EOK) rc = ext4_block_set_lb_size(&g_bd, bs);
        if (rc == EOK) rc = ext4_bcache_init_dynamic(bc, CONFIG_BLOCK_DEV_CACHE_SIZE, bs);
        if (rc == EOK) { cache = true; rc = ext4_block_bind_bcache(&g_bd, bc); }
        if (rc == EOK) {
            g_bd.fs = fs;
            fs->read_only = false;
            ext4_fsblk_t j0 = 0;
            rc = jbd_get_fs(fs, jf);
            if (rc == EOK) rc = jbd_inode_bmap(jf, 0, &j0);
            if (rc == EOK && !jbd_get32(&jf->sb, start)) result = 0;
            else if (rc == EOK) {
                g_dev.jsb = j0 * bs;
                rc = jbd_recover(jf);
                g_dev.jsb = 0;
                if (rc == EOK && (g_dev.sbs != 2 || (flush && !flush(flush_ctx)))) rc = EIO;
                if (rc == EOK) result = 1;
            }
        }
        if (cache) { ext4_bcache_cleanup(bc); ext4_bcache_fini_dynamic(bc); }
        ext4_block_fini(&g_bd);
    }
    if (result < 0) {
        SerialLogger::Log("[lwext4] replay failed rc=");
        SerialLogger::LogDec(rc);
        SerialLogger::Log("\r\n");
        g_failed++;
    } else if (result == 1) g_replayed++;
    ext4_user_free(fs); ext4_user_free(jf); ext4_user_free(bc);
    KernelHeap::Free(g_bbuf);
    g_bbuf = nullptr;
    return result;
}

// ── one-file read / write (the GRUB entry's custom.cfg) ────────────────────
// Both run under g_lock like the replay, and both register the same device
// name, so they can never overlap each other. The callers' block callbacks are
// already bounded to the partition.

namespace {

void lw_cleanup(const char* name) {
    ext4_device_unregister(name);
    if (g_bbuf) { KernelHeap::Free(g_bbuf); g_bbuf = nullptr; }
}

// "/lwgrub" + "/boot/grub/custom.cfg" -> "/lwgrub/boot/grub/custom.cfg"
bool lw_path(char* out, int cap, const char* path) {
    const char* mp = "/lwgrub";
    int n = 0;
    for (const char* p = mp; *p && n < cap - 1; p++) out[n++] = *p;
    for (const char* p = path; *p && n < cap - 1; p++) out[n++] = *p;
    out[n] = 0;
    return path && path[0] == '/';
}

}  // namespace

int LwExt4::ReadFile(ReadFn rd, WriteFn wr, void* dev_ctx,
                     uint64_t part_off, uint64_t part_bytes, uint32_t sector,
                     const char* path, void* buf, uint32_t max,
                     uint32_t* out_len) {
    if (!path || !path[0] || !out_len) return -1;
    *out_len = 0;
    SpinLockCpuGuard g(g_lock);
    if (g_wedged) return -2;
    if (!lw_setup(rd, wr, dev_ctx, part_off, part_bytes, sector, "lwgrub")) return -1;

    int result = -1;
    if (ext4_mount("lwgrub", "/lwgrub/", true) == EOK) {
        char fp[300];
        lw_path(fp, sizeof(fp), path);
        ext4_file f;
        int rc = ext4_fopen(&f, fp, "rb");
        if (rc == ENOENT) {
            result = 1;
        } else if (rc == EOK) {
            size_t got = 0;
            if (ext4_fread(&f, buf, max, &got) == EOK) {
                *out_len = (uint32_t)got;
                result = 0;
            }
            ext4_fclose(&f);
        }
        int ur = ext4_umount("/lwgrub/");
        if (ur != EOK) {
            g_wedged = true;
            SerialLogger::Log("[lwext4] read umount failed rc=");
            SerialLogger::LogDec(ur);
            SerialLogger::Log(" (mount point left live)\r\n");
            return -1;
        }
    }
    lw_cleanup("lwgrub");
    return result;
}

int LwExt4::WriteFile(ReadFn rd, WriteFn wr, void* dev_ctx,
                      uint64_t part_off, uint64_t part_bytes, uint32_t sector,
                      const char* path, const void* data, uint32_t len) {
    if (!path || !path[0]) return -1;
    SpinLockCpuGuard g(g_lock);
    if (g_wedged) return -2;
    if (!lw_setup(rd, wr, dev_ctx, part_off, part_bytes, sector, "lwgrub")) return -1;

    int result = -1;
    if (ext4_mount("lwgrub", "/lwgrub/", false) == EOK) {
        char fp[300];
        lw_path(fp, sizeof(fp), path);
        ext4_file f;
        int rc = ext4_fopen(&f, fp, "wb");
        if (rc == EOK) {
            size_t w = 0;
            if (len == 0 || (ext4_fwrite(&f, data, len, &w) == EOK && w == len)) result = 0;
            if (ext4_fclose(&f) != EOK) result = -1;
        } else {
            SerialLogger::Log("[lwext4] fopen for write failed rc=");
            SerialLogger::LogDec(rc);
            SerialLogger::Log("\r\n");
        }
        int ur = ext4_umount("/lwgrub/");
        if (ur != EOK) {
            g_wedged = true;
            SerialLogger::Log("[lwext4] write umount failed rc=");
            SerialLogger::LogDec(ur);
            SerialLogger::Log(" (mount point left live)\r\n");
            return -1;
        }
    }
    lw_cleanup("lwgrub");
    return result;
}

void LwExt4::Stats(uint64_t* out3) {
    if (!out3) return;
    out3[0] = g_calls;
    out3[1] = g_replayed;
    out3[2] = g_failed;
}
