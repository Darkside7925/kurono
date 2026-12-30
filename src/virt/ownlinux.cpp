//  kurono os - the user's own installed linux as a guest (see ownlinux.h)
#include "ownlinux.h"
#include "cow_disk.h"
#include "efi_disk.h"
#include "vm_host.h"
#include "hypervisor.h"
#include "cpio_writer.h"
#include "../drivers/nvme.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"
#include "../kernel/types.h"
namespace lsx { bool klkl_holds_lba(uint64_t lba); }   // linux/klkl_mount.cpp
#include "../proc/scheduler.h"
#include "../system/ui_config.h"
#include "../userprogs/embedded_userprogs.h"
#include "../third_party/lwext4_port/lwext4_port.h"   // in-RAM journal replay for reading a dirty ext4

extern "C" {
    // tools/ownlinux (init, guest agent, net helper, kunzstd, kwl-proxy), built by src/Makefile
    extern const uint8_t _binary_ownkit_tar_start[] __attribute__((weak));
    extern const uint8_t _binary_ownkit_tar_end[]   __attribute__((weak));
}

namespace {
    // small helpers
    int  s_len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
    bool s_eq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
    bool s_pre(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
    void s_cpy(char* d, const char* s, int cap) { int i = 0; while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; } if (cap > 0) d[i] = 0; }
    void s_cat(char* d, const char* s, int cap) { int n = s_len(d); while (s && *s && n < cap - 1) d[n++] = *s++; if (cap > 0) d[n] = 0; }
    void s_catn(char* d, uint64_t v, int cap) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } char r[24]; int j = 0; while (k) r[j++] = t[--k]; r[j] = 0; s_cat(d, r, cap); }
    bool s_ieq(const char* a, const char* b) {
        for (;; a++, b++) { char x = *a, y = *b; if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; if (x != y) return false; if (!x) return true; }
    }
    inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
    inline uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
    inline uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
    void put(char* m, int cap, const char* a, const char* b = nullptr, const char* c = nullptr) {
        if (!m || cap <= 0) return;
        m[0] = 0; s_cat(m, a, cap); if (b) s_cat(m, b, cap); if (c) s_cat(m, c, cap);
    }
    void logl(const char* a, const char* b = nullptr, const char* c = nullptr) {
        SerialLogger::Log("[ownlinux] "); SerialLogger::Log(a); if (b) SerialLogger::Log(b); if (c) SerialLogger::Log(c); SerialLogger::Log("\r\n");
    }
    uint32_t crc32(const uint8_t* p, uint32_t n) {
        uint32_t c = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1))); }
        return ~c;
    }
    void guid_text(const uint8_t* g, char* out) {   // gpt guid: mixed endian
        static const char hx[] = "0123456789abcdef";
        static const int ord[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
        int n = 0;
        for (int i = 0; i < 16; i++) { if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-'; uint8_t b = g[ord[i]]; out[n++] = hx[b >> 4]; out[n++] = hx[b & 15]; }
        out[n] = 0;
    }
    void uuid_text(const uint8_t* g, char* out) {   // filesystem uuid: bytes in order
        static const char hx[] = "0123456789abcdef";
        int n = 0;
        for (int i = 0; i < 16; i++) { if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-'; out[n++] = hx[g[i] >> 4]; out[n++] = hx[g[i] & 15]; }
        out[n] = 0;
    }

    // state
    bool     g_enabled = true;
    bool     g_writetest = false;
    char     g_part_ovr[40] = "";
    char     g_kver_ovr[64] = "";
    volatile int g_lock = 0;
    uint8_t* g_io = nullptr;                 // PMM bounce for every read here
    const uint32_t IO = 256 * 1024;
    const int MAXF = 8;
    OwnLinux::Found g_found[MAXF];
    int      g_nfound = 0;
    bool     g_scanned = false;
    bool     g_bootscanned = false;
    uint64_t g_scan_ms = 0;
    // every linux partition (roots and swap) on the disk, protect slot each
    struct Part { int partno; uint64_t lba, lbas; uint8_t guid[16]; int kind; /*1 ext4 2 swap 3 hibernated swap 4 btrfs 5 xfs 6 io 7 luks 8 lvm 9 raid*/ uint8_t swap_uuid[16]; bool claimed; };
    Part     g_parts[16];
    int      g_nparts = 0;
    // a running guest
    bool     g_running = false;
    int      g_run_idx = -1;
    bool     g_run_write = false;
    uint8_t* g_kbuf = nullptr; uint32_t g_kcap = 0, g_klen = 0;
    uint8_t* g_ibuf = nullptr; uint32_t g_icap = 0, g_ilen = 0;
    char     g_note[200] = "";
    bool     g_ovl_dirty = true;       // the overlay changed: the host thread reads it again
    uint64_t g_run_lba = 0, g_run_lbas = 0; // the partition a write-through guest holds
    volatile bool g_rescan_req = false, g_discard_req = false;
    char     g_discard_msg[160] = "";
    uint64_t g_ovl_bytes = 0; uint32_t g_ovl_chunks = 0; bool g_ovl_have = false;   // cached for settings
    bool g_conf_repair = false, g_conf_hiber = false, g_conf_fresh = false;
    char g_hiber_ok[40] = "";          // this install's hibernated session was thrown away this boot
    char g_old_ovl_msg[160] = "";      // the old overlay was kept aside
    char g_act_msg[160] = "";          // last Settings action result
    // every read of the install counts against this, so a corrupt filesystem
    // (an extent tree that points back into itself, a huge directory) ends
    // the look instead of hanging it
    uint64_t g_budget = 0;

    bool lock_try(int spins) {
        for (int i = 0; i < spins; i++) {
            int e = 0;
            if (__atomic_compare_exchange_n(&g_lock, &e, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
            if (i < 200) __asm__ __volatile__("pause"); else Scheduler::SleepMs(2);
        }
        return false;
    }
    void unlock() { __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE); }

    bool dev_read(uint64_t lba, uint32_t count, void* dst) {   // into g_io
        bool ok = false;
        for (int t = 0; t < 3 && !ok; t++) ok = NVMe::Read(lba, count, dst);
        return ok;
    }

    // raw byte reads/writes inside one device extent, aligned to the device lbas
    bool raw_read_bytes(uint64_t lba0, uint64_t lbas, uint64_t rel, uint32_t len, uint8_t* dst) {
        uint32_t lz = NVMe::GetLBASize();
        uint64_t total = lbas * lz;
        if (lz < 512 || rel > total || (uint64_t)len > total - rel) return false;
        uint8_t* d = (uint8_t*)dst;
        while (len) {
            uint64_t l = lba0 + rel / lz;
            uint32_t skip = (uint32_t)(rel % lz);
            uint32_t want = len > IO - 4096 ? IO - 4096 : len;
            uint32_t nl = (uint32_t)((skip + (uint64_t)want + lz - 1) / lz);
            if (!dev_read(l, nl, g_io)) return false;
            memcpy(d, g_io + skip, want);
            d += want; rel += want; len -= want;
        }
        return true;
    }
    bool raw_write_bytes(uint64_t lba0, uint64_t lbas, uint64_t rel, uint32_t len, const uint8_t* src) {
        uint32_t lz = NVMe::GetLBASize();
        uint64_t total = lbas * lz;
        if (lz < 512 || rel > total || (uint64_t)len > total - rel) return false;
        const uint8_t* q = src;
        while (len) {
            uint64_t l = lba0 + rel / lz;
            uint32_t skip = (uint32_t)(rel % lz);
            uint32_t want = len > IO - 4096 ? IO - 4096 : len;
            uint32_t nl = (uint32_t)((skip + (uint64_t)want + lz - 1) / lz);
            if (skip || (want % lz)) {
                if (!dev_read(l, nl, g_io)) return false;
            }
            memcpy(g_io + skip, q, want);
            if (!NVMe::Write(l, nl, g_io)) return false;
            q += want; rel += want; len -= want;
        }
        return true;
    }

    // a sparse map of 4 KiB blocks changed by an in-RAM journal replay (never written to disk)
    const uint32_t ROV_BLK = 4096;
    const int ROV_MAX = 32768;
    struct RamOv {
        uint64_t* key;        // blk + 1, 0 = empty
        uint8_t** val;
        int cap, n;
    };
    uint64_t rov_hash(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ull; k ^= k >> 33; return k; }
    bool rov_init(RamOv* o) {
        memset(o, 0, sizeof(*o));
        o->cap = 1024; o->n = 0;
        o->key = (uint64_t*)KernelHeap::Alloc(sizeof(uint64_t) * (size_t)o->cap);
        o->val = (uint8_t**)KernelHeap::Alloc(sizeof(uint8_t*) * (size_t)o->cap);
        if (!o->key || !o->val) { if (o->key) KernelHeap::Free(o->key); if (o->val) KernelHeap::Free(o->val); o->key = nullptr; o->val = nullptr; o->cap = 0; return false; }
        memset(o->key, 0, sizeof(uint64_t) * (size_t)o->cap);
        return true;
    }
    void rov_clear(RamOv* o) {
        if (!o) return;
        if (o->val) for (int i = 0; i < o->cap; i++) if (o->key[i] && o->val[i]) KernelHeap::Free(o->val[i]);
        if (o->key) KernelHeap::Free(o->key);
        if (o->val) KernelHeap::Free(o->val);
        memset(o, 0, sizeof(*o));
    }
    uint8_t* rov_find(RamOv* o, uint64_t blk) {
        if (!o || !o->key || !o->cap) return nullptr;
        uint64_t k = blk + 1;
        uint32_t m = (uint32_t)o->cap - 1, i = (uint32_t)(rov_hash(k) & m);
        for (int p = 0; p < o->cap; p++) {
            if (!o->key[i]) return nullptr;
            if (o->key[i] == k) return o->val[i];
            i = (i + 1) & m;
        }
        return nullptr;
    }
    bool rov_grow(RamOv* o) {
        int nc = o->cap * 2;
        uint64_t* nk = (uint64_t*)KernelHeap::Alloc(sizeof(uint64_t) * (size_t)nc);
        uint8_t** nv = (uint8_t**)KernelHeap::Alloc(sizeof(uint8_t*) * (size_t)nc);
        if (!nk || !nv) { if (nk) KernelHeap::Free(nk); if (nv) KernelHeap::Free(nv); return false; }
        memset(nk, 0, sizeof(uint64_t) * (size_t)nc);
        for (int i = 0; i < o->cap; i++) if (o->key[i]) {
            uint32_t m = (uint32_t)nc - 1, j = (uint32_t)(rov_hash(o->key[i]) & m);
            while (nk[j]) j = (j + 1) & m;
            nk[j] = o->key[i]; nv[j] = o->val[i];
        }
        KernelHeap::Free(o->key); KernelHeap::Free(o->val);
        o->key = nk; o->val = nv; o->cap = nc;
        return true;
    }
    bool rov_put(RamOv* o, uint64_t blk, uint8_t* data) {
        if (!o) return false;
        if ((o->n + 1) * 2 >= o->cap && !rov_grow(o)) return false;
        uint64_t k = blk + 1;
        uint32_t m = (uint32_t)o->cap - 1, i = (uint32_t)(rov_hash(k) & m);
        for (int p = 0; p < o->cap; p++) {
            if (!o->key[i]) { o->key[i] = k; o->val[i] = data; o->n++; return true; }
            if (o->key[i] == k) { KernelHeap::Free(o->val[i]); o->val[i] = data; return true; }
            i = (i + 1) & m;
        }
        return false;
    }
    bool ramov_read(uint64_t lba0, uint64_t lbas, RamOv* ov, uint64_t rel, uint32_t len, uint8_t* dst) {
        uint64_t total = lbas * NVMe::GetLBASize();
        if (rel > total || (uint64_t)len > total - rel) return false;
        uint8_t* d = dst;
        while (len) {
            uint64_t blk = rel / ROV_BLK;
            uint32_t in = (uint32_t)(rel % ROV_BLK);
            uint32_t piece = ROV_BLK - in; if (piece > len) piece = len;
            uint8_t* p = ov ? rov_find(ov, blk) : nullptr;
            if (p) memcpy(d, p + in, piece);
            else if (!raw_read_bytes(lba0, lbas, rel, piece, d)) return false;
            d += piece; rel += piece; len -= piece;
        }
        return true;
    }
    bool ramov_write(uint64_t lba0, uint64_t lbas, RamOv* ov, uint64_t rel, uint32_t len, const uint8_t* src) {
        if (!ov) return false;
        uint64_t total = lbas * NVMe::GetLBASize();
        if (rel > total || (uint64_t)len > total - rel) return false;
        const uint8_t* q = src;
        while (len) {
            if (ov->n >= ROV_MAX) return false;
            uint64_t blk = rel / ROV_BLK;
            uint32_t in = (uint32_t)(rel % ROV_BLK);
            uint32_t piece = ROV_BLK - in; if (piece > len) piece = len;
            uint8_t* p = rov_find(ov, blk);
            if (!p) {
                p = (uint8_t*)KernelHeap::Alloc(ROV_BLK);
                if (!p) return false;
                uint64_t brel = blk * ROV_BLK;
                uint32_t blen = ROV_BLK;
                if (brel + blen > total) blen = (uint32_t)(total - brel);
                memset(p, 0, ROV_BLK);
                if (blen && !raw_read_bytes(lba0, lbas, brel, blen, p)) { KernelHeap::Free(p); return false; }
                if (!rov_put(ov, blk, p)) { KernelHeap::Free(p); return false; }
            }
            memcpy(p + in, q, piece);
            q += piece; rel += piece; len -= piece;
        }
        return true;
    }
    struct RovCtx { uint64_t lba0, lbas, base_byte; RamOv* ov; };
    int rov_rd(uint64_t off, uint32_t len, void* buf, void* ctx) {
        RovCtx* c = (RovCtx*)ctx;
        if (off < c->base_byte) return -1;
        return ramov_read(c->lba0, c->lbas, c->ov, off - c->base_byte, len, (uint8_t*)buf) ? 0 : -1;
    }
    int rov_wr(uint64_t off, uint32_t len, const void* buf, void* ctx) {
        RovCtx* c = (RovCtx*)ctx;
        if (off < c->base_byte) return -1;
        return ramov_write(c->lba0, c->lbas, c->ov, off - c->base_byte, len, (const uint8_t*)buf) ? 0 : -1;
    }
    bool rov_flush(void*) { return true; }
    // replay the dirty journal of a partition into RAM only; returns 1 replayed, 0 empty log, <0 failed
    int replay_journal_ram(const Part& pt, RamOv* ov) {
        RovCtx c; c.lba0 = pt.lba; c.lbas = pt.lbas; c.base_byte = pt.lba * NVMe::GetLBASize(); c.ov = ov;
        uint64_t bytes = pt.lbas * NVMe::GetLBASize();
        return LwExt4::ReplayJournal(rov_rd, rov_wr, &c, c.base_byte, bytes, 512, rov_flush, nullptr);
    }
    // read-only ext4
    // every read is checked against the partition: a broken or hostile filesystem
    // can make this return garbage, never reach another partition. no write path.
    struct Fs {
        uint64_t lba0, lbas;
        uint32_t lbasz, bs, isz, ipg, bpg, dsz, first_data, first_meta_bg, groups;
        uint64_t blocks, free_blocks;
        uint32_t compat, incompat, ro_compat;
        uint16_t state;
        uint8_t  sb[1024];
        // tiny block cache for metadata (inode tables, dirs, extent index)
        uint64_t cblk[8]; uint8_t* cbuf; uint32_t cnext;
        RamOv*   ov;                     // journal-replayed blocks in RAM, never on disk
    };
    const uint32_t INC_RECOVER = 0x4, INC_JDEV = 0x8, INC_METABG = 0x10, INC_EXTENTS = 0x40, INC_64 = 0x80,
                   INC_INLINE = 0x8000, INC_COMPRESS = 0x1;
    const uint32_t RO_ORPHAN_PRESENT = 0x10000;
    const uint32_t COMPAT_JOURNAL = 0x4;
    const uint32_t FL_EXTENTS = 0x80000, FL_INLINE = 0x10000000;

    bool fs_read(Fs* f, uint64_t off, void* dst, uint32_t len) {
        if (g_budget == 0) return false;
        g_budget--;
        uint64_t total = f->lbas * f->lbasz;
        if (off + len > total || off + len < off) return false;
        if (f->ov) return ramov_read(f->lba0, f->lbas, f->ov, off, len, (uint8_t*)dst);
        uint8_t* d = (uint8_t*)dst;
        while (len) {
            uint64_t l0 = off / f->lbasz;
            uint32_t skip = (uint32_t)(off % f->lbasz);
            uint32_t want = len;
            if (want > IO - 4096) want = IO - 4096;
            uint32_t nl = (uint32_t)((skip + (uint64_t)want + f->lbasz - 1) / f->lbasz);
            if (l0 + nl > f->lbas) return false;
            if (!dev_read(f->lba0 + l0, nl, g_io)) return false;
            memcpy(d, g_io + skip, want);
            d += want; off += want; len -= want;
        }
        return true;
    }
    const uint8_t* fs_block(Fs* f, uint64_t blk) {   // cached
        if (blk >= f->blocks) return nullptr;
        for (int i = 0; i < 8; i++) if (f->cblk[i] == blk + 1) return f->cbuf + (uint64_t)i * f->bs;
        uint32_t s = f->cnext++ % 8;
        if (!fs_read(f, blk * f->bs, f->cbuf + (uint64_t)s * f->bs, f->bs)) { f->cblk[s] = 0; return nullptr; }
        f->cblk[s] = blk + 1;
        return f->cbuf + (uint64_t)s * f->bs;
    }
    void fs_close(Fs* f) { if (f->cbuf) { KernelHeap::Free(f->cbuf); f->cbuf = nullptr; } }
    // parse the superblock already in f->sb
    int fs_parse_sb(Fs* f) {
        const uint8_t* s = f->sb;
        if (rd16(s + 0x38) != 0xEF53) return 1;
        uint32_t lbs = rd32(s + 0x18);
        if (lbs > 6) return 3;
        f->bs = 1024u << lbs;
        f->blocks = rd32(s + 0x4);
        f->free_blocks = rd32(s + 0xC);
        f->first_data = rd32(s + 0x14);
        f->bpg = rd32(s + 0x20);
        f->ipg = rd32(s + 0x28);
        f->state = rd16(s + 0x3A);
        f->compat = rd32(s + 0x5C); f->incompat = rd32(s + 0x60); f->ro_compat = rd32(s + 0x64);
        f->isz = rd32(s + 0x4C) >= 1 ? rd16(s + 0x58) : 128;
        if (f->incompat & INC_64) {
            f->blocks |= (uint64_t)rd32(s + 0x150) << 32;
            f->free_blocks |= (uint64_t)rd32(s + 0x158) << 32;
            f->dsz = rd16(s + 0xFE);
            if (f->dsz < 32) f->dsz = 32;
        } else f->dsz = 32;
        f->first_meta_bg = rd32(s + 0x104);
        if (!f->bpg || !f->ipg || f->isz < 128 || f->isz > f->bs || f->dsz > 1024) return 3;
        if ((f->isz & (f->isz - 1)) || (f->dsz & (f->dsz - 1))) return 3;   // whole entries per block only
        if ((f->incompat & (INC_COMPRESS | INC_JDEV))) return 3;
        if (f->blocks * f->bs > f->lbas * f->lbasz + f->bs) return 3;   // bigger than its partition
        f->groups = (uint32_t)((f->blocks - f->first_data + f->bpg - 1) / f->bpg);
        if (!f->cbuf) {
            f->cbuf = (uint8_t*)KernelHeap::Alloc((size_t)f->bs * 8);
            if (!f->cbuf) return 2;
        }
        memset(f->cblk, 0, sizeof(f->cblk));
        return 0;
    }
    // 0 ok, 1 not ext4, 2 io, 3 unsupported
    int fs_open(Fs* f, uint64_t lba0, uint64_t lbas) {
        memset(f, 0, sizeof(*f));
        f->lba0 = lba0; f->lbas = lbas; f->lbasz = NVMe::GetLBASize();
        if (f->lbasz < 512 || f->lbasz > 4096 || lbas * f->lbasz < 65536) return 1;
        if (!fs_read(f, 1024, f->sb, 1024)) return 2;
        return fs_parse_sb(f);
    }
    // open a partition and, when its ext4 is not clean, replay its journal into RAM so
    // every read sees the newest state while the real disk is never written
    int fs_open_latest(Fs* f, const Part& pt, RamOv** ov_out, bool* dirty_out) {
        if (ov_out) *ov_out = nullptr;
        if (dirty_out) *dirty_out = false;
        int r = fs_open(f, pt.lba, pt.lbas);
        if (r != 0) return r;
        bool journal = (f->compat & COMPAT_JOURNAL) != 0;
        bool orphan = (f->ro_compat & RO_ORPHAN_PRESENT) != 0;
        bool recover = (f->incompat & INC_RECOVER) != 0;
        bool unclean = recover || orphan || !(f->state & 1);
        if (!unclean) return 0;
        if (dirty_out) *dirty_out = true;
        if (!journal) return 0;
        RamOv* ov = (RamOv*)KernelHeap::Alloc(sizeof(RamOv));
        if (!ov) return 0;
        if (!rov_init(ov)) { KernelHeap::Free(ov); return 0; }
        int rr = replay_journal_ram(pt, ov);
        if (rr < 0) { rov_clear(ov); KernelHeap::Free(ov); logl("its dirty journal could not be replayed in RAM; reading the disk state as it is"); return 0; }
        // attach the RAM blocks and reload the superblock from the replayed view
        f->ov = ov;
        // make sure the cache address is usable before the replayed superblock is read
        if (!f->cbuf) { f->cbuf = (uint8_t*)KernelHeap::Alloc((size_t)f->bs * 8); if (!f->cbuf) { f->ov = nullptr; rov_clear(ov); KernelHeap::Free(ov); return 0; } }
        if (!fs_read(f, 1024, f->sb, 1024) || fs_parse_sb(f) != 0) {
            f->ov = nullptr; rov_clear(ov); KernelHeap::Free(ov);
            return 0;
        }
        if (ov_out) *ov_out = ov;
        return 0;
    }
    void fs_release_ov(Fs* f, RamOv* ov) {
        if (f->ov == ov) f->ov = nullptr;
        if (ov) { rov_clear(ov); KernelHeap::Free(ov); }
    }
    bool has_super(Fs* f, uint32_t g) {
        if (!(f->ro_compat & 0x1)) return true;   // no sparse_super
        if (g <= 1) return true;
        static const uint32_t pw[3] = { 3u, 5u, 7u };
        for (int i = 0; i < 3; i++) { uint64_t v = pw[i]; while (v < g) v *= pw[i]; if (v == g) return true; }
        return false;
    }
    bool group_desc(Fs* f, uint32_t g, uint8_t* out /*64*/) {
        if (g >= f->groups) return false;
        uint32_t dpb = f->bs / f->dsz;
        uint64_t blk; uint32_t off;
        if (!(f->incompat & INC_METABG) || g / dpb < f->first_meta_bg) {
            blk = f->first_data + 1 + ((uint64_t)g * f->dsz) / f->bs;
            off = (uint32_t)(((uint64_t)g * f->dsz) % f->bs);
        } else {
            uint32_t g0 = (g / dpb) * dpb;
            blk = f->first_data + (uint64_t)g0 * f->bpg + (has_super(f, g0) ? 1 : 0);
            off = (g % dpb) * f->dsz;
        }
        const uint8_t* b = fs_block(f, blk);
        if (!b) return false;
        memset(out, 0, 64);
        memcpy(out, b + off, f->dsz > 64 ? 64 : f->dsz);
        return true;
    }
    struct Ino { uint32_t no; uint16_t mode; uint32_t flags; uint64_t size; uint8_t blk[60]; };
    bool inode(Fs* f, uint32_t no, Ino* o) {
        if (!no || (uint64_t)no > (uint64_t)f->ipg * f->groups) return false;
        uint32_t g = (no - 1) / f->ipg, idx = (no - 1) % f->ipg;
        uint8_t gd[64];
        if (!group_desc(f, g, gd)) return false;
        uint64_t itab = rd32(gd + 8);
        if (f->dsz >= 64) itab |= (uint64_t)rd32(gd + 0x28) << 32;
        uint64_t off = (uint64_t)idx * f->isz;
        const uint8_t* b = fs_block(f, itab + off / f->bs);
        if (!b) return false;
        const uint8_t* r = b + off % f->bs;
        o->no = no;
        o->mode = rd16(r);
        o->size = rd32(r + 4) | ((uint64_t)rd32(r + 0x6C) << 32);
        o->flags = rd32(r + 0x20);
        memcpy(o->blk, r + 0x28, 60);
        return true;
    }
    bool is_dir(const Ino& i) { return (i.mode & 0xF000) == 0x4000; }
    bool is_reg(const Ino& i) { return (i.mode & 0xF000) == 0x8000; }
    bool is_lnk(const Ino& i) { return (i.mode & 0xF000) == 0xA000; }

    // copy [off, off+len) of the file; holes and unwritten extents read as zeros
    // want: the depth this node must have (-1 at the root: whatever it says, up to 5)
    bool ext_walk(Fs* f, const uint8_t* node, uint32_t nodelen, int want, uint64_t off, uint8_t* dst, uint32_t len) {
        if (nodelen < 12 || rd16(node) != 0xF30A) return false;
        uint16_t n = rd16(node + 2), depth = rd16(node + 6);
        if (depth > 5 || (want >= 0 && depth != want)) return false;
        if (12 + (uint32_t)n * 12 > nodelen) return false;
        uint64_t lo_blk = off / f->bs, hi_blk = (off + len - 1) / f->bs;
        for (uint16_t i = 0; i < n; i++) {
            const uint8_t* e = node + 12 + i * 12;
            uint32_t lblk = rd32(e);
            if (depth == 0) {
                uint32_t l = rd16(e + 4);
                bool uninit = l > 32768;
                if (uninit) l -= 32768;
                uint64_t phys = ((uint64_t)rd16(e + 6) << 32) | rd32(e + 8);
                uint64_t a = lblk, b = (uint64_t)lblk + l;   // [a, b) logical
                if (b <= lo_blk || a > hi_blk || uninit) continue;
                uint64_t s = a > lo_blk ? a : lo_blk, t = b - 1 < hi_blk ? b - 1 : hi_blk;
                uint64_t fo = s * f->bs, fe = (t + 1) * f->bs;
                if (fo < off) fo = off;
                if (fe > off + len) fe = off + len;
                uint64_t pb = phys + (s - a);
                if (pb + (t - s) >= f->blocks) return false;
                if (!fs_read(f, pb * f->bs + (fo - s * f->bs), dst + (fo - off), (uint32_t)(fe - fo))) return false;
            } else {
                uint64_t next = (i + 1 < n) ? rd32(e + 12) : 0xFFFFFFFFull + 1;
                if (next <= lo_blk || lblk > hi_blk) continue;
                uint64_t leaf = ((uint64_t)rd16(e + 8) << 32) | rd32(e + 4);
                uint8_t* tmp = (uint8_t*)KernelHeap::Alloc(f->bs);
                if (!tmp) return false;
                bool ok = leaf < f->blocks && fs_read(f, leaf * f->bs, tmp, f->bs) && ext_walk(f, tmp, f->bs, depth - 1, off, dst, len);
                KernelHeap::Free(tmp);
                if (!ok) return false;
            }
        }
        return true;
    }
    uint64_t map_indirect(Fs* f, const Ino& in, uint64_t lb) {   // old block maps
        uint32_t per = f->bs / 4;
        if (lb < 12) return rd32(in.blk + lb * 4);
        lb -= 12;
        uint64_t root; int levels;
        if (lb < per) { root = rd32(in.blk + 48); levels = 1; }
        else if ((lb -= per) < (uint64_t)per * per) { root = rd32(in.blk + 52); levels = 2; }
        else { lb -= (uint64_t)per * per; root = rd32(in.blk + 56); levels = 3; }
        uint64_t b = root;
        for (int l = levels - 1; l >= 0 && b; l--) {
            uint64_t div = 1; for (int k = 0; k < l; k++) div *= per;
            const uint8_t* blk = fs_block(f, b);
            if (!blk) return 0;
            b = rd32(blk + ((lb / div) % per) * 4);
        }
        return b;
    }
    bool file_read(Fs* f, const Ino& in, uint64_t off, uint8_t* dst, uint32_t len) {
        if (off >= in.size) return len == 0;
        if (off + len > in.size) return false;
        memset(dst, 0, len);
        if (in.flags & FL_INLINE) {
            if (off + len > 60) return false;   // the xattr part of inline data: not read
            memcpy(dst, in.blk + off, len);
            return true;
        }
        if (in.flags & FL_EXTENTS) return ext_walk(f, in.blk, 60, -1, off, dst, len);
        for (uint64_t p = off; p < off + len; ) {
            uint64_t lb = p / f->bs; uint32_t in_b = (uint32_t)(p % f->bs);
            uint32_t n = f->bs - in_b; if (n > off + len - p) n = (uint32_t)(off + len - p);
            uint64_t pb = map_indirect(f, in, lb);
            if (pb) { if (pb >= f->blocks || !fs_read(f, pb * f->bs + in_b, dst + (p - off), n)) return false; }
            p += n;
        }
        return true;
    }
    // name -> inode in one directory
    uint32_t dir_find(Fs* f, const Ino& d, const char* name, int nlen) {
        if (!is_dir(d) || (d.flags & FL_INLINE) || d.size > (64u << 20)) return 0;
        uint8_t* b = (uint8_t*)KernelHeap::Alloc(f->bs);
        if (!b) return 0;
        uint32_t found = 0;
        for (uint64_t o = 0; o < d.size && !found; o += f->bs) {
            if (!file_read(f, d, o, b, f->bs)) break;
            for (uint32_t p = 0; p + 8 <= f->bs; ) {
                uint32_t ino = rd32(b + p); uint16_t rl = rd16(b + p + 4); uint8_t nl = b[p + 6];
                if (rl < 8 || p + rl > f->bs) break;
                if (ino && nl == nlen && p + 8 + nl <= f->bs) {
                    bool m = true; for (int k = 0; k < nlen; k++) if (b[p + 8 + k] != (uint8_t)name[k]) { m = false; break; }
                    if (m) { found = ino; break; }
                }
                p += rl;
            }
        }
        KernelHeap::Free(b);
        return found;
    }
    typedef void (*DirCb)(void* ctx, const char* name, int nlen, uint32_t ino, uint8_t type);
    bool dir_list(Fs* f, const Ino& d, DirCb cb, void* ctx) {
        if (!is_dir(d) || (d.flags & FL_INLINE) || d.size > (16u << 20)) return false;
        uint8_t* b = (uint8_t*)KernelHeap::Alloc(f->bs);
        if (!b) return false;
        char nm[256];
        for (uint64_t o = 0; o < d.size; o += f->bs) {
            if (!file_read(f, d, o, b, f->bs)) { KernelHeap::Free(b); return false; }
            for (uint32_t p = 0; p + 8 <= f->bs; ) {
                uint32_t ino = rd32(b + p); uint16_t rl = rd16(b + p + 4); uint8_t nl = b[p + 6], ty = b[p + 7];
                if (rl < 8 || p + rl > f->bs) break;
                if (ino && nl && p + 8 + nl <= f->bs) {
                    memcpy(nm, b + p + 8, nl); nm[nl] = 0;
                    if (!(nl == 1 && nm[0] == '.') && !(nl == 2 && nm[0] == '.' && nm[1] == '.')) cb(ctx, nm, nl, ino, ty);
                }
                p += rl;
            }
        }
        KernelHeap::Free(b);
        return true;
    }
    // a path inside the install, symlinks followed the way that system would (an
    // absolute link is relative to its root, never to kurono's)
    bool lookup(Fs* f, const char* path, Ino* out, bool follow_last = true) {
        char cur[512], tmp[512], done[512];
        s_cpy(cur, path, sizeof(cur));
        for (int hops = 0; hops < 24; hops++) {
            uint32_t stack[64]; int dl[64]; int sp = 0;
            stack[sp] = 2; dl[sp] = 0; sp++;
            done[0] = 0;
            Ino d; if (!inode(f, 2, &d)) return false;
            const char* p = cur;
            bool restart = false;
            while (*p) {
                while (*p == '/') p++;
                if (!*p) break;
                const char* e = p; while (*e && *e != '/') e++;
                int nl = (int)(e - p);
                if (nl == 1 && p[0] == '.') { p = e; continue; }
                if (nl == 2 && p[0] == '.' && p[1] == '.') {
                    if (sp > 1) sp--;
                    done[dl[sp - 1]] = 0;
                    if (!inode(f, stack[sp - 1], &d)) return false;
                    p = e; continue;
                }
                if (!is_dir(d)) return false;
                uint32_t ino = dir_find(f, d, p, nl);
                if (!ino) return false;
                Ino n; if (!inode(f, ino, &n)) return false;
                bool last = true; for (const char* q = e; *q; q++) if (*q != '/') { last = false; break; }
                if (is_lnk(n) && (!last || follow_last)) {
                    if (n.size == 0 || n.size >= 400) return false;
                    char tg[400];
                    if ((n.flags & FL_EXTENTS) || n.size >= 60) { if (!file_read(f, n, 0, (uint8_t*)tg, (uint32_t)n.size)) return false; }
                    else memcpy(tg, n.blk, n.size);
                    tg[n.size] = 0;
                    // an absolute link is relative to the install's root, never kurono's
                    if (tg[0] == '/') s_cpy(tmp, tg, sizeof(tmp));
                    else { s_cpy(tmp, done, sizeof(tmp)); s_cat(tmp, "/", sizeof(tmp)); s_cat(tmp, tg, sizeof(tmp)); }
                    s_cat(tmp, e, sizeof(tmp));
                    s_cpy(cur, tmp, sizeof(cur));
                    restart = true;
                    break;
                }
                if (sp >= 64) return false;
                int k = s_len(done);
                if (k + nl + 2 >= (int)sizeof(done)) return false;
                done[k++] = '/'; memcpy(done + k, p, nl); done[k + nl] = 0;
                stack[sp] = ino; dl[sp] = k + nl; sp++;
                d = n;
                p = e;
            }
            if (!restart) { *out = d; return true; }
        }
        return false;
    }
    // a small text file of the install into a heap buffer (NUL ended)
    char* read_text(Fs* f, const char* path, uint32_t maxb, uint32_t* len_out = nullptr) {
        Ino in;
        if (!lookup(f, path, &in) || !is_reg(in) || in.size == 0 || in.size > maxb) return nullptr;
        char* b = (char*)KernelHeap::Alloc((size_t)in.size + 1);
        if (!b) return nullptr;
        if (!file_read(f, in, 0, (uint8_t*)b, (uint32_t)in.size)) { KernelHeap::Free(b); return nullptr; }
        b[in.size] = 0;
        if (len_out) *len_out = (uint32_t)in.size;
        return b;
    }
    bool exists(Fs* f, const char* path) { Ino in; return lookup(f, path, &in); }

    // gpt
    const uint8_t T_ESP[16]   = { 0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B };
    struct GptEnt { int partno; uint64_t lo, end; uint8_t type[16], guid[16]; char name[40]; };
    GptEnt*  g_gpt = nullptr;
    int      g_ngpt = 0;
    bool read_gpt() {
        g_ngpt = 0;
        if (!NVMe::IsDetected()) return false;
        if (!g_gpt) g_gpt = (GptEnt*)KernelHeap::Alloc(sizeof(GptEnt) * 128);
        if (!g_gpt) return false;
        uint32_t lz = NVMe::GetLBASize();
        if (lz < 512 || lz > 4096) return false;
        if (!dev_read(1, 1, g_io)) return false;
        uint8_t hdr[512]; memcpy(hdr, g_io, 512);
        static const char sig[8] = { 'E','F','I',' ','P','A','R','T' };
        for (int i = 0; i < 8; i++) if (hdr[i] != (uint8_t)sig[i]) return false;
        uint32_t hs = rd32(hdr + 12), hc = rd32(hdr + 16);
        if (hs < 92 || hs > 512) return false;
        uint8_t h2[512]; memcpy(h2, hdr, 512); h2[16] = h2[17] = h2[18] = h2[19] = 0;
        if (crc32(h2, hs) != hc) return false;
        uint64_t ent_lba = rd64(hdr + 72), cap = NVMe::GetCapacityLBA();
        uint32_t ne = rd32(hdr + 80), es = rd32(hdr + 84), ec = rd32(hdr + 88);
        if (es < 128 || es > 512 || ne == 0 || ne > 256 || (uint64_t)ne * es > IO - 4096) return false;
        uint32_t nl = (ne * es + lz - 1) / lz;
        if (!dev_read(ent_lba, nl, g_io)) return false;
        if (crc32(g_io, ne * es) != ec) return false;
        for (uint32_t i = 0; i < ne && g_ngpt < 128; i++) {
            const uint8_t* e = g_io + (uint64_t)i * es;
            bool used = false; for (int k = 0; k < 16; k++) if (e[k]) { used = true; break; }
            if (!used) continue;
            uint64_t lo = rd64(e + 32), last = rd64(e + 40);
            if (last < lo || last >= cap) continue;
            GptEnt& g = g_gpt[g_ngpt++];
            g.partno = (int)i + 1; g.lo = lo; g.end = last + 1;
            memcpy(g.type, e, 16); memcpy(g.guid, e + 16, 16);
            for (int k = 0; k < 36 && k < 39; k++) { uint16_t c = rd16(e + 56 + k * 2); g.name[k] = (c >= 32 && c < 127) ? (char)c : (c ? '?' : 0); if (!c) break; }
            g.name[36] = 0;
        }
        return true;
    }
    bool kurono_overlap(uint64_t lo, uint64_t end) {
        uint64_t klo = 0, kend = 0;
        if (!DiskLog::PartitionRange(&klo, &kend)) return false;
        return lo < kend && klo < end;
    }
    // what kind of linux thing is at the start of this partition
    int probe_kind(uint64_t lo, uint64_t lbas, uint8_t* swap_uuid) {
        uint32_t lz = NVMe::GetLBASize();
        if (lbas * lz < 65536 + 4096) return 0;
        uint32_t nl = 8192 / lz;
        if (!dev_read(lo, nl, g_io)) return -1;
        if (rd16(g_io + 1024 + 0x38) == 0xEF53) return 1;
        const uint8_t* sg = g_io + 4096 - 10;
        auto sig = [&](const char* s) { for (int i = 0; s[i]; i++) if (sg[i] != (uint8_t)s[i]) return false; return true; };
        if (sig("SWAPSPACE2") || sig("SWAP-SPACE")) { memcpy(swap_uuid, g_io + 1036, 16); return 2; }
        if (sig("S1SUSPEND") || sig("S2SUSPEND") || sig("ULSUSPEND") || sig("LINHIB0001")) { memcpy(swap_uuid, g_io + 1036, 16); return 3; }
        // btrfs at 64 KiB + 0x40, xfs at 0: a linux root kurono cannot read yet
        if (g_io[0] == 'X' && g_io[1] == 'F' && g_io[2] == 'S' && g_io[3] == 'B') return 5;
        // encrypted, lvm and raid containers a linux root may live in
        if (g_io[0] == 'L' && g_io[1] == 'U' && g_io[2] == 'K' && g_io[3] == 'S') return 7;
        if (memcmp(g_io + 512, "LABELONE", 8) == 0 || memcmp(g_io + 4096, "LABELONE", 8) == 0) return 8;
        {
            const uint8_t rm[4] = { 0xfc, 0x4e, 0x2b, 0xa9 };   // md raid superblock magic 0xa92b4efc
            if (memcmp(g_io, rm, 4) == 0 || memcmp(g_io + 4096, rm, 4) == 0) return 9;
        }
        if (dev_read(lo + 65536 / lz, 4096 / lz, g_io)) {
            const char* m = "_BHRfS_M";
            bool b = true; for (int i = 0; i < 8; i++) if (g_io[0x40 + i] != (uint8_t)m[i]) { b = false; break; }
            if (b) return 4;
        }
        return 0;
    }
    // false: the disk could not be read; the last good list (and its protection) stays
    bool scan_parts() {
        static Part np[16];
        int nn = 0;
        if (!read_gpt()) return false;
        for (int i = 0; i < g_ngpt; i++) {
            if (nn >= 16) { logl("more than 16 linux partitions: the rest are not protected"); break; }
            GptEnt& g = g_gpt[i];
            if (memcmp(g.type, T_ESP, 16) == 0) continue;            // the esp: never ours to boot or guard
            if (kurono_overlap(g.lo, g.end)) continue;                // KURONO itself
            // kurono's own guest partition; KURONO-DATA is the kernel's own data volume, never a Linux install.
            if (s_eq(g.name, "KURONO-LINUX") || s_eq(g.name, "KURONO") || s_eq(g.name, "KURONO-DATA")) continue;
            uint8_t su[16]; memset(su, 0, 16);
            int k = probe_kind(g.lo, g.end - g.lo, su);
            // a head that cannot be read stays protected (fail closed), it is just not looked into
            if (k < 0) k = 6;
            if (k == 0) continue;
            Part& p = np[nn++];
            p.partno = g.partno; p.lba = g.lo; p.lbas = g.end - g.lo; memcpy(p.guid, g.guid, 16);
            p.kind = k; memcpy(p.swap_uuid, su, 16); p.claimed = false;
        }
        memcpy(g_parts, np, sizeof(Part) * (size_t)nn);
        g_nparts = nn;
        return true;
    }
    // the slots hold exactly the linux partitions found, minus the one a write-through
    // guest holds. a range that stays keeps its slot untouched; new ones go into free
    // slots first, stale ones are cleared after, so nothing is unprotected in between
    void protect_all() {
        // the other-systems table (DiskLog::ProtectForeignPartitions) lists this
        // partition too: lift it there for exactly the write-through guest, put
        // it back otherwise
        if (g_running && g_run_write) NVMe::SetForeignLift(g_run_lba, g_run_lba + g_run_lbas);
        else NVMe::SetForeignLift(0, 0);
        uint64_t want_lo[16], want_end[16]; int nw = 0;
        for (int i = 0; i < g_nparts && nw < 16; i++) {
            if (g_running && g_run_write && g_parts[i].lba == g_run_lba && g_parts[i].lbas == g_run_lbas) continue;
            want_lo[nw] = g_parts[i].lba; want_end[nw] = g_parts[i].lba + g_parts[i].lbas; nw++;
        }
        bool have[16]; for (int k = 0; k < 16; k++) have[k] = false;
        for (int s2 = 0; s2 < 16; s2++) {
            uint64_t lo, end;
            if (!NVMe::GetProtectRange(s2, &lo, &end)) continue;
            for (int k = 0; k < nw; k++) if (want_lo[k] == lo && want_end[k] == end) have[k] = true;
        }
        for (int k = 0; k < nw; k++) {
            if (have[k]) continue;
            for (int s2 = 0; s2 < 16; s2++) {
                if (NVMe::GetProtectRange(s2, nullptr, nullptr)) continue;
                NVMe::SetProtectRange(s2, want_lo[k], want_end[k]);
                break;
            }
        }
        for (int s2 = 0; s2 < 16; s2++) {
            uint64_t lo, end;
            if (!NVMe::GetProtectRange(s2, &lo, &end)) continue;
            bool keep = false;
            for (int k = 0; k < nw; k++) if (want_lo[k] == lo && want_end[k] == end) keep = true;
            if (!keep) NVMe::SetProtectRange(s2, 0, 0);
        }
        // anything that found no free slot before the stale ones went
        for (int k = 0; k < nw; k++) {
            bool in = false;
            for (int s2 = 0; s2 < 16 && !in; s2++) { uint64_t lo, end; if (NVMe::GetProtectRange(s2, &lo, &end) && lo == want_lo[k] && end == want_end[k]) in = true; }
            for (int s2 = 0; s2 < 16 && !in; s2++) if (!NVMe::GetProtectRange(s2, nullptr, nullptr)) { NVMe::SetProtectRange(s2, want_lo[k], want_end[k]); in = true; }
        }
    }

    // the install's files
    // mounts that are not a disk filesystem of their own
    bool fs_virtual(const char* t) {
        static const char* const virt[] = { "tmpfs", "proc", "sysfs", "devpts", "devtmpfs", "nfs", "nfs4", "cifs", "smb3", "9p", "sshfs", "none", "bind", "efivarfs", "securityfs", "cgroup", "cgroup2", "debugfs", "tracefs", "configfs", "fusectl", "hugetlbfs", "mqueue", "binfmt_misc", nullptr };
        bool v = s_pre(t, "fuse");
        for (int k = 0; virt[k] && !v; k++) if (s_eq(t, virt[k])) v = true;
        return v;
    }
    bool fs_is_efi_type(const char* t) { return s_eq(t, "vfat") || s_eq(t, "fat") || s_eq(t, "msdos"); }
    struct Fstab {
        char root_spec[96]; char root_type[16];
        char home_spec[96]; bool sep_home;
        char boot_spec[96]; char boot_type[16]; bool sep_boot;
        bool sep_usr, sep_var;
        bool root_mapper, root_md;
        int nswap; char swap[4][96];
        char efi[4][64]; char efi_spec[4][96]; int nefi;
        char data[6][64]; int ndata;
    };
    void parse_fstab(char* t, Fstab* fx) {
        memset(fx, 0, sizeof(*fx));
        for (char* p = t; *p; ) {
            char* l = p; while (*p && *p != '\n') p++; if (*p) *p++ = 0;
            char* w[4]; int n = 0; char* q = l;
            while (*q && n < 4) { while (*q == ' ' || *q == '\t') *q++ = 0; if (!*q || *q == '#') break; w[n++] = q; while (*q && *q != ' ' && *q != '\t') q++; }
            if (n < 3 || w[0][0] == '#') continue;
            bool virt = fs_virtual(w[2]);
            if (s_eq(w[1], "/")) {
                s_cpy(fx->root_spec, w[0], 96); s_cpy(fx->root_type, w[2], 16);
                fx->root_mapper = s_pre(w[0], "/dev/mapper/") || s_pre(w[0], "/dev/dm-");
                fx->root_md = s_pre(w[0], "/dev/md");
            }
            else if (s_eq(w[2], "swap")) { if (fx->nswap < 4) s_cpy(fx->swap[fx->nswap++], w[0], 96); }
            else if (s_eq(w[1], "/home")) { if (!virt) { fx->sep_home = true; s_cpy(fx->home_spec, w[0], 96); } }
            else if (s_eq(w[1], "/usr")) { if (!virt) fx->sep_usr = true; }
            else if (s_eq(w[1], "/var")) { if (!virt) fx->sep_var = true; }
            else if (s_eq(w[1], "/boot")) {
                if (!virt) {
                    if (fs_is_efi_type(w[2])) {
                        if (fx->nefi < 4) { s_cpy(fx->efi[fx->nefi], "/boot", 64); s_cpy(fx->efi_spec[fx->nefi], w[0], 96); fx->nefi++; }
                    }
                    else { fx->sep_boot = true; s_cpy(fx->boot_spec, w[0], 96); s_cpy(fx->boot_type, w[2], 16); }
                }
            }
            else if (s_eq(w[1], "/boot/efi") || s_eq(w[1], "/efi")) {
                if (!virt && fx->nefi < 4) { s_cpy(fx->efi[fx->nefi], w[1], 64); s_cpy(fx->efi_spec[fx->nefi], w[0], 96); fx->nefi++; }
            }
            else if (w[1][0] == '/' && !virt) {
                // a data disk: the guest does not see it, only left out and said so
                if (fx->ndata < 6) s_cpy(fx->data[fx->ndata++], w[1], 64);
            }
        }
    }
    // KEY=value / KEY="value"
    bool kv_get(const char* t, const char* key, char* out, int cap) {
        int kl = s_len(key);
        for (const char* p = t; *p; ) {
            const char* l = p; while (*p && *p != '\n') p++;
            if (s_pre(l, key) && l[kl] == '=') {
                const char* v = l + kl + 1; int n = 0;
                char qch = (*v == '"' || *v == '\'') ? *v++ : 0;
                while (v < p && *v != qch && *v != '\r' && n < cap - 1) { if (*v == '\\' && v + 1 < p) v++; out[n++] = *v++; }
                out[n] = 0; return n > 0;
            }
            if (*p) p++;
        }
        return false;
    }
    // compare two version strings numerically, part by part
    int ver_cmp(const char* a, const char* b) {
        while (*a || *b) {
            if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
                uint64_t x = 0, y = 0;
                while (*a >= '0' && *a <= '9') x = x * 10 + (uint64_t)(*a++ - '0');
                while (*b >= '0' && *b <= '9') y = y * 10 + (uint64_t)(*b++ - '0');
                if (x != y) return x < y ? -1 : 1;
            } else {
                if (*a != *b) return (uint8_t)*a < (uint8_t)*b ? -1 : 1;
                a++; b++;
            }
        }
        return 0;
    }
    // the version string a bzImage carries (setup header kernel_version)
    bool kernel_version(Fs* f, const Ino& in, char* out, int cap) {
        if (!is_reg(in) || in.size < (1u << 20) || in.size > (96u << 20)) return false;
        uint8_t* h = (uint8_t*)KernelHeap::Alloc(32768);
        if (!h) return false;
        bool ok = file_read(f, in, 0, h, 32768) && h[0x1FE] == 0x55 && h[0x1FF] == 0xAA &&
                  h[0x202] == 'H' && h[0x203] == 'd' && h[0x204] == 'r' && h[0x205] == 'S';
        if (ok) {
            uint32_t vo = rd16(h + 0x20E) + 0x200u;
            if (vo < 0x200 || vo >= 32768 - 64) ok = false;
            else { int n = 0; while (n < cap - 1 && vo + n < 32768 && h[vo + n] > ' ' && h[vo + n] < 127) { out[n] = (char)h[vo + n]; n++; } out[n] = 0; ok = n > 0; }
        }
        KernelHeap::Free(h);
        return ok;
    }
    struct KList { Fs* f; const char* dir; int n; char names[24][80]; };
    void boot_cb(void* ctx, const char* nm, int nl, uint32_t, uint8_t) {
        KList* k = (KList*)ctx;
        if (k->n >= 24 || nl >= 78) return;
        if (s_pre(nm, "vmlinuz") || s_pre(nm, "vmlinux") || s_pre(nm, "bzImage") || s_pre(nm, "kernel-") || s_eq(nm, "linux"))
            s_cpy(k->names[k->n++], nm, 80);
    }
    struct VList { int n; char names[24][64]; };
    void ver_cb(void* ctx, const char* nm, int nl, uint32_t, uint8_t) {
        VList* v = (VList*)ctx;
        if (v->n < 24 && nl < 63) s_cpy(v->names[v->n++], nm, 64);
    }
    // grub's first menu entry: its kernel's file name and its init=
    void grub_default(Fs* f, char* kname, int kcap, char* init_arg, int icap) {
        kname[0] = 0; init_arg[0] = 0;
        char* t = read_text(f, "/boot/grub/grub.cfg", 1u << 20);
        if (!t) t = read_text(f, "/boot/grub2/grub.cfg", 1u << 20);
        if (!t) return;
        bool in_entry = false;
        for (char* p = t; *p; ) {
            char* l = p; while (*p && *p != '\n') p++; if (*p) *p++ = 0;
            while (*l == ' ' || *l == '\t') l++;
            if (s_pre(l, "menuentry ")) in_entry = true;
            if (!in_entry) continue;
            if (s_pre(l, "linux ") || s_pre(l, "linux16 ") || s_pre(l, "linuxefi ")) {
                char* q = l; while (*q && *q != ' ') q++; while (*q == ' ') q++;
                char* path = q; while (*q && *q != ' ') q++;
                char c = *q; *q = 0;
                const char* base = path; for (char* r = path; *r; r++) if (*r == '/') base = r + 1;
                s_cpy(kname, base, kcap);
                *q = c;
                for (char* r = q; *r; ) {
                    while (*r == ' ') r++;
                    char* w = r; while (*r && *r != ' ') r++;
                    char cc = *r; *r = 0;
                    if (s_pre(w, "init=")) s_cpy(init_arg, w + 5, icap);
                    *r = cc;
                }
                break;
            }
        }
        KernelHeap::Free(t);
    }
    bool spec_matches(const char* spec, const char* fsuuid, const char* partuuid, const char* label) {
        if (s_pre(spec, "UUID=")) return s_ieq(spec + 5, fsuuid);
        if (s_pre(spec, "PARTUUID=")) return s_ieq(spec + 9, partuuid);
        if (s_pre(spec, "LABEL=")) return s_eq(spec + 6, label);
        if (s_pre(spec, "/dev/disk/by-uuid/")) return s_ieq(spec + 18, fsuuid);
        if (s_pre(spec, "/dev/disk/by-partuuid/")) return s_ieq(spec + 22, partuuid);
        return false;
    }
    // the swap that spec names on this disk (by fs uuid, partuuid or label), -1 none
    int swap_part(const char* spec) {
        for (int i = 0; i < g_nparts; i++) {
            if (g_parts[i].kind != 2 && g_parts[i].kind != 3) continue;
            char u[40], pu[40]; uuid_text(g_parts[i].swap_uuid, u); guid_text(g_parts[i].guid, pu);
            if (spec_matches(spec, u, pu, "")) return i;
        }
        return -1;
    }
    // FAT volume id and label of the filesystem at lba
    bool fat_ident(uint64_t lba, uint64_t lbas, char* uuid, int uc, char* label, int lc) {
        if (uuid && uc) uuid[0] = 0;
        if (label && lc) label[0] = 0;
        uint32_t lz = NVMe::GetLBASize();
        if (lz < 512 || !lbas) return false;
        if (!dev_read(lba, 1, g_io)) return false;
        const uint8_t* b = g_io;
        bool fat32 = b[82] == 'F' && b[83] == 'A' && b[84] == 'T' && b[85] == '3' && b[86] == '2';
        uint32_t ser = rd32(b + (fat32 ? 0x43 : 0x27));
        if (uuid && uc >= 10) {
            static const char hx[] = "0123456789ABCDEF";
            for (int i = 0; i < 4; i++) { uuid[i] = hx[(ser >> (28 - 4 * i)) & 15]; uuid[5 + i] = hx[(ser >> (12 - 4 * i)) & 15]; }
            uuid[4] = '-'; uuid[9] = 0;
        }
        if (label && lc > 1) {
            const uint8_t* lb = b + (fat32 ? 0x47 : 0x2B);
            int n = 0; while (n < 11 && n < lc - 1 && lb[n] >= 32 && lb[n] < 127) { label[n] = (char)lb[n]; n++; }
            while (n > 0 && label[n - 1] == ' ') n--;
            label[n] = 0;
        }
        return true;
    }
    bool ident_eq(const char* a, const char* b) {
        if (!a || !b) return false;
        while (*a || *b) {
            while (*a == '-') a++;
            while (*b == '-') b++;
            char x = *a, y = *b;
            if (x >= 'a' && x <= 'z') x -= 32;
            if (y >= 'a' && y <= 'z') y -= 32;
            if (x != y) return false;
            if (!x) return true;
            a++; b++;
        }
        return true;
    }
    bool efi_spec_match(const char* spec, const char* uuid, const char* label, const char* partuuid, int partno) {
        if (!spec || !spec[0]) return false;
        if (s_pre(spec, "UUID=")) return ident_eq(spec + 5, uuid);
        if (s_pre(spec, "PARTUUID=")) return ident_eq(spec + 9, partuuid);
        if (s_pre(spec, "LABEL=") || s_pre(spec, "/dev/disk/by-label/")) {
            const char* v = s_pre(spec, "LABEL=") ? spec + 6 : spec + 18;
            return ident_eq(v, label);
        }
        if (s_pre(spec, "/dev/disk/by-uuid/")) return ident_eq(spec + 18, uuid);
        if (s_pre(spec, "/dev/disk/by-partuuid/")) return ident_eq(spec + 22, partuuid);
        if (s_pre(spec, "/dev/nvme0n1p")) {
            int n = 0; for (const char* q = spec + 13; *q >= '0' && *q <= '9'; q++) n = n * 10 + (*q - '0');
            return n && n == partno;
        }
        return false;
    }
    // the real EFI partition behind the install's fstab EFI mount (read only): by its spec,
    // else an ESP on the same disk that is not Kurono's. false: none found, why says so
    bool find_efi_part(const char* spec, int* partno, uint64_t* lba, uint64_t* lbas, uint8_t* guid, bool* matched, char* why, int wcap) {
        *partno = 0; *lba = 0; *lbas = 0; memset(guid, 0, 16); *matched = false; if (why) why[0] = 0;
        bool any_spec = spec && spec[0];
        if (any_spec) {
            for (int i = 0; i < g_ngpt; i++) {
                GptEnt& g = g_gpt[i];
                if (kurono_overlap(g.lo, g.end)) continue;
                if (s_eq(g.name, "KURONO") || s_eq(g.name, "KURONO-LINUX") || s_eq(g.name, "KURONO-DATA")) continue;
                char uuid[16], label[16], pu[40];
                if (!fat_ident(g.lo, g.end - g.lo, uuid, sizeof(uuid), label, sizeof(label))) continue;
                guid_text(g.guid, pu);
                if (efi_spec_match(spec, uuid, label, pu, g.partno)) {
                    *partno = g.partno; *lba = g.lo; *lbas = g.end - g.lo; memcpy(guid, g.guid, 16);
                    *matched = true;
                    return true;
                }
            }
        }
        // no exact match: an ESP on this disk. prefer one whose name says Linux
        int best = -1, best2 = -1;
        for (int i = 0; i < g_ngpt; i++) {
            GptEnt& g = g_gpt[i];
            if (memcmp(g.type, T_ESP, 16) != 0) continue;
            if (kurono_overlap(g.lo, g.end)) continue;
            if (s_eq(g.name, "KURONO") || s_eq(g.name, "KURONO-LINUX") || s_eq(g.name, "KURONO-DATA")) continue;
            if (best < 0) best = i;
            // Linux or distro named ESP
            const char* nm = g.name;
            bool lin = false;
            for (const char* q = nm; *q; q++) {
                if ((q[0] == 'L' || q[0] == 'l') && (q[1] == 'I' || q[1] == 'i') && (q[2] == 'N' || q[2] == 'n')) lin = true;
            }
            if (lin && best2 < 0) best2 = i;
        }
        int pick = best2 >= 0 ? best2 : best;
        if (pick >= 0) {
            GptEnt& g = g_gpt[pick];
            *partno = g.partno; *lba = g.lo; *lbas = g.end - g.lo; memcpy(guid, g.guid, 16);
            *matched = false;
            if (why && wcap) { s_cpy(why, any_spec ? "fstab's EFI mount does not match a partition; using the disk's ESP" : "no fstab EFI line; using the disk's ESP", wcap); }
            return true;
        }
        if (why && wcap) s_cpy(why, any_spec ? "its fstab mounts an EFI directory, but no EFI partition was found on this disk" : "no EFI partition found", wcap);
        return false;
    }

    void prefix_of(int partno, char* p8);                  // defined with the initramfs helpers
    void fingerprint(const uint8_t* sb, uint8_t* fp);       // defined with the initramfs helpers
    // the whole look at one ext4 partition
    void examine(const Part& pt, OwnLinux::Found* o) {
        memset(o, 0, sizeof(*o));
        o->partno = pt.partno; o->lba = pt.lba; o->lbas = pt.lbas;
        memcpy(o->guid_raw, pt.guid, 16);
        guid_text(pt.guid, o->partuuid);
        s_cpy(o->fstype, "ext4", 12);
        o->size_bytes = pt.lbas * NVMe::GetLBASize();
        Fs f; RamOv* ov = nullptr; bool dirty = false;
        int r = fs_open_latest(&f, pt, &ov, &dirty);
        if (r != 0) { o->state = r == 2 ? OwnLinux::ST_IOERR : OwnLinux::ST_UNSUPPORTED; put(o->why, 200, r == 2 ? "Its disk could not be read" : "This ext4 has a layout Kurono cannot read"); fs_close(&f); return; }
        o->dirty = dirty;
        uuid_text(f.sb + 0x68, o->fsuuid);
        { int n = 0; for (; n < 16 && f.sb[0x78 + n] >= 32 && f.sb[0x78 + n] < 127; n++) o->label[n] = (char)f.sb[0x78 + n]; o->label[n] = 0; }
        o->used_bytes = (f.blocks - f.free_blocks) * f.bs;
        {
            uint8_t fpf[CowDisk::FP_LEN], rsb[1024];
            if (!raw_read_bytes(pt.lba, pt.lbas, 1024, 1024, rsb)) memcpy(rsb, f.sb, 1024);
            fingerprint(rsb, fpf);
            char p8x[8]; prefix_of(pt.partno, p8x);
            bool stale = false; char smsg[96];
            if (CowDisk::CheckStale(p8x, pt.guid, fpf, pt.lbas, NVMe::GetLBASize(), &stale, smsg, sizeof(smsg)) && stale) o->stale_overlay = true;
        }
        char* t = read_text(&f, "/etc/os-release", 16384);
        if (!t) t = read_text(&f, "/usr/lib/os-release", 16384);
        if (t) {
            if (!kv_get(t, "PRETTY_NAME", o->name, 64)) kv_get(t, "NAME", o->name, 64);
            kv_get(t, "ID", o->id, 24);
            KernelHeap::Free(t);
        }
        bool has_init = exists(&f, "/sbin/init") || exists(&f, "/usr/lib/systemd/systemd") || exists(&f, "/lib/systemd/systemd");
        if (!o->name[0] && !has_init) { o->state = OwnLinux::ST_UNSUPPORTED; put(o->why, 200, "No Linux system on it (no /etc/os-release, no /sbin/init)"); fs_release_ov(&f, ov); fs_close(&f); return; }
        if (!o->name[0]) s_cpy(o->name, "Linux", 64);
        o->systemd = exists(&f, "/usr/lib/systemd/systemd") || exists(&f, "/lib/systemd/systemd");
        // bedrock: its meta init asks which init to run; the default answers it
        if (exists(&f, "/bedrock/etc/bedrock.conf")) {
            o->bedrock = true;
            char* bc = read_text(&f, "/bedrock/etc/bedrock.conf", 1u << 20);
            if (bc) {
                bool sect = false;
                for (char* p = bc; *p; ) {
                    char* l = p; while (*p && *p != '\n') p++; if (*p) *p++ = 0;
                    while (*l == ' ' || *l == '\t') l++;
                    if (*l == '[') { sect = s_pre(l, "[init]"); continue; }
                    if (sect && s_pre(l, "default")) {
                        char* v = l + 7; while (*v == ' ' || *v == '\t' || *v == '=') v++;
                        int n = 0; while (v[n] && v[n] != ' ' && v[n] != '\t' && v[n] != '\r' && n < 63) { o->bedrock_init[n] = v[n]; n++; } o->bedrock_init[n] = 0;
                    }
                }
                KernelHeap::Free(bc);
            }
        }
        // fstab
        Fstab fx; memset(&fx, 0, sizeof(fx));
        char* ft = read_text(&f, "/etc/fstab", 65536);
        if (ft) { parse_fstab(ft, &fx); KernelHeap::Free(ft); }
        if (fx.sep_home) s_cpy(o->home, fx.home_spec, 96);
        o->sep_boot = fx.sep_boot;
        // the overlay starts without them; writing to the system itself does not
        s_cpy(o->other_mount, fx.sep_boot ? "/boot" : fx.sep_var ? "/var" : fx.sep_home ? "/home" : "", 64);
        o->left_out[0] = 0;
        for (int i = 0; i < fx.ndata; i++) {
            if (o->left_out[0]) s_cat(o->left_out, ", ", sizeof(o->left_out));
            s_cat(o->left_out, fx.data[i], sizeof(o->left_out));
        }
        if (fx.nefi > 0) {
            o->has_efi = true;
            s_cpy(o->efi_dir, fx.efi[0], sizeof(o->efi_dir));
            s_cpy(o->efi_spec, fx.efi_spec[0], sizeof(o->efi_spec));
            bool spec_match = false;
            if (find_efi_part(fx.efi_spec[0], &o->efi_partno, &o->efi_lba, &o->efi_lbas, o->efi_guid_raw, &spec_match, o->efi_why, sizeof(o->efi_why))) {
                o->efi_matched = spec_match;
            }
        }
        // the checks that refuse a start
        bool journal = (f.compat & COMPAT_JOURNAL) != 0;
        // errors, or not clean without a journal: e2fsck in the guest, before anything is mounted
        if ((f.state & 0x2) || (!journal && !(f.state & 1))) o->dirty = true;
        {
            for (int i = 0; i < fx.nswap; i++) {
                int sp = swap_part(fx.swap[i]);
                if (sp >= 0) g_parts[sp].claimed = true;
                if (sp >= 0 && g_parts[sp].kind == 3) { o->hibernated = true; o->hib_part = g_parts[sp].partno; break; }
                if (fx.swap[i][0] == '/' && !s_pre(fx.swap[i], "/dev/")) {   // a swap file
                    Ino si;
                    if (lookup(&f, fx.swap[i], &si) && is_reg(si) && si.size >= 4096) {
                        uint8_t* pg = (uint8_t*)KernelHeap::Alloc(4096);
                        if (pg && file_read(&f, si, 0, pg, 4096)) {
                            const uint8_t* sg = pg + 4086;
                            if ((sg[0] == 'S' && (sg[1] == '1' || sg[1] == '2') && sg[2] == 'S') || (sg[0] == 'U' && sg[1] == 'L' && sg[2] == 'S') || (sg[0] == 'L' && sg[1] == 'I' && sg[2] == 'N' && sg[3] == 'H')) {
                                o->hibernated = true;
                            }
                        }
                        if (pg) KernelHeap::Free(pg);
                    }
                }
            }
        }
        // what the system needs to be itself: do not start a half system
        if (!o->state && fx.sep_usr) { o->state = OwnLinux::ST_UNSUPPORTED; put(o->why, 200, "It keeps /usr on a separate partition. Kurono can only start a system whose files are all on one partition; this one cannot start here"); }
        if (!o->state && fx.root_mapper) { o->state = OwnLinux::ST_UNSUPPORTED; put(o->why, 200, "Its root is on an LVM or encrypted volume (/dev/mapper). Kurono cannot open that kind of volume"); }
        if (!o->state && fx.root_md) { o->state = OwnLinux::ST_UNSUPPORTED; put(o->why, 200, "Its root is on a software RAID volume (/dev/md). Kurono cannot open that kind of volume"); }
        if (!o->state && fx.root_spec[0] && !spec_matches(fx.root_spec, o->fsuuid, o->partuuid, o->label) && !s_pre(fx.root_spec, "/dev/"))
            logl("note: fstab's root ", fx.root_spec, " does not name this partition");
        // kernels: /boot, else <modules>/vmlinuz (arch, fedora)
        char gk[80], ginit[80];
        grub_default(&f, gk, sizeof(gk), ginit, sizeof(ginit));
        s_cpy(o->init_arg, ginit, 80);
        static KList kl; memset(&kl, 0, sizeof(kl));
        Ino bd;
        if (lookup(&f, "/boot", &bd) && is_dir(bd)) dir_list(&f, bd, boot_cb, &kl);
        static VList vl; memset(&vl, 0, sizeof(vl));
        Ino md;
        bool have_mods = lookup(&f, "/lib/modules", &md) && is_dir(md) && dir_list(&f, md, ver_cb, &vl);
        // every bootable kernel that has its modules, then the pick: kurono.ownlinux.kernel=,
        // else grub's default entry, else the newest version
        struct Cand { char v[64]; char p[128]; bool grub; };
        static Cand cand[24];
        int nk = 0;
        for (int i = 0; i < kl.n && nk < 24; i++) {
            char path[128]; put(path, 128, "/boot/", kl.names[i]);
            Ino ki; char v[64];
            if (!lookup(&f, path, &ki) || !kernel_version(&f, ki, v, 64)) continue;
            char dep[160]; put(dep, 160, "/lib/modules/", v, "/modules.dep");
            if (!exists(&f, dep)) continue;
            s_cpy(cand[nk].v, v, 64); s_cpy(cand[nk].p, path, 128); cand[nk].grub = gk[0] && s_eq(kl.names[i], gk); nk++;
        }
        for (int i = 0; have_mods && i < vl.n && nk < 24; i++) {
            char path[160]; put(path, 160, "/lib/modules/", vl.names[i], "/vmlinuz");
            Ino ki; char v[64];
            if (!lookup(&f, path, &ki) || !kernel_version(&f, ki, v, 64)) continue;
            char dep[160]; put(dep, 160, "/lib/modules/", v, "/modules.dep");
            if (!exists(&f, dep)) continue;
            bool dup = false; for (int k = 0; k < nk; k++) if (s_eq(cand[k].v, v)) dup = true;
            if (dup) continue;
            s_cpy(cand[nk].v, v, 64); s_cpy(cand[nk].p, path, 128); cand[nk].grub = false; nk++;
        }
        int best = -1;
        for (int k = 0; k < nk; k++) {
            if (best < 0) { best = k; continue; }
            if (g_kver_ovr[0]) { if (s_eq(cand[k].v, g_kver_ovr) && !s_eq(cand[best].v, g_kver_ovr)) best = k; continue; }
            if (cand[k].grub != cand[best].grub) { if (cand[k].grub) best = k; continue; }
            if (ver_cmp(cand[k].v, cand[best].v) > 0) best = k;
        }
        char best_v[64] = "", best_p[128] = "";
        if (best >= 0) { s_cpy(best_v, cand[best].v, 64); s_cpy(best_p, cand[best].p, 128); }
        o->nkernels = nk;
        if (best_v[0]) { s_cpy(o->kver, best_v, 64); s_cpy(o->kpath, best_p, 128); }
        else if (!o->state) {
            o->state = OwnLinux::ST_NOKERNEL;
            if (fx.boot_spec[0] && (s_eq(fx.boot_type, "vfat") || s_eq(fx.boot_type, "fat")))
                put(o->why, 200, "Its kernels are on the EFI partition (/boot is FAT), which Kurono cannot read yet");
            else if (fx.boot_spec[0]) put(o->why, 200, "Its kernels are on a separate /boot partition, which Kurono cannot read yet");
            else put(o->why, 200, "No kernel with its modules was found in /boot or /lib/modules");
        }
        // the kernel needs a virtio disk driver, built in or as a module
        if (!o->state) {
            char p[160]; put(p, 160, "/lib/modules/", o->kver, "/modules.builtin");
            char* bt = read_text(&f, p, 4u << 20);
            put(p, 160, "/lib/modules/", o->kver, "/modules.dep");
            char* dp = read_text(&f, p, 16u << 20);
            auto has = [](const char* t, const char* needle) {
                if (!t) return false;
                int nl = s_len(needle);
                for (const char* q = t; *q; q++) {
                    if (*q == '/' && s_pre(q + 1, needle) && q[1 + nl] == '.' && q[2 + nl] == 'k' && q[3 + nl] == 'o') return true;
                }
                return false;
            };
            bool vb_b = has(bt, "virtio_blk"), vb_m = has(dp, "virtio_blk");
            bool e4_b = has(bt, "ext4"), e4_m = has(dp, "ext4");
            if (!vb_b && !vb_m) { o->state = OwnLinux::ST_NOVIRTIO; put(o->why, 200, "Its kernel ", o->kver, " has no virtio disk driver (virtio_blk)"); }
            else if (!e4_b && !e4_m) { o->state = OwnLinux::ST_NOVIRTIO; put(o->why, 200, "Its kernel ", o->kver, " has no ext4 driver"); }
            o->mods_builtin = vb_b && e4_b;
            if (bt) KernelHeap::Free(bt);
            if (dp) KernelHeap::Free(dp);
        }
        fs_release_ov(&f, ov);
        fs_close(&f);
    }

    // initramfs
    // the cpio writer lives in cpio_writer.h
    using namespace CpioNewc;

    // a file in the embedded kit tar (ustar)
    const uint8_t* kit_file(const char* name, uint32_t* size) {
        if (!_binary_ownkit_tar_start || !_binary_ownkit_tar_end) return nullptr;
        const uint8_t* p = _binary_ownkit_tar_start; const uint8_t* e = _binary_ownkit_tar_end;
        while (p + 512 <= e && p[0]) {
            uint64_t sz = 0; for (int i = 124; i < 136 && p[i] >= '0' && p[i] <= '7'; i++) sz = sz * 8 + (uint64_t)(p[i] - '0');
            const char* nm = (const char*)p; if (nm[0] == '.' && nm[1] == '/') nm += 2;
            bool m = true; int k = 0;
            for (; name[k]; k++) if (k >= 100 || nm[k] != name[k]) { m = false; break; }
            if (m && (k >= 100 || nm[k] == 0) && (p[156] == '0' || p[156] == 0)) { if (p + 512 + sz > e) return nullptr; *size = (uint32_t)sz; return p + 512; }
            p += 512 + ((sz + 511) & ~511ull);
        }
        return nullptr;
    }

    // modules.dep: name -> path, deps
    struct Mod { const char* path; const char* deps; char name[48]; };
    void mod_name(const char* path, char* out, int cap) {
        const char* b = path; for (const char* q = path; *q; q++) if (*q == '/') b = q + 1;
        int n = 0; while (b[n] && !(b[n] == '.' && b[n + 1] == 'k' && b[n + 2] == 'o') && n < cap - 1) { out[n] = b[n] == '-' ? '_' : b[n]; n++; } out[n] = 0;
    }
    struct ModSet {
        Mod* m; int n;
        int order[96]; int no;
        int stack[40]; int nst;
    };
    int mod_find(ModSet* s, const char* want) {
        char w[48]; int i = 0; for (; want[i] && i < 47; i++) w[i] = want[i] == '-' ? '_' : want[i]; w[i] = 0;
        for (int k = 0; k < s->n; k++) if (s_eq(s->m[k].name, w)) return k;
        return -1;
    }
    bool mod_visit_deps(ModSet* s, int k, int depth);
    bool mod_visit(ModSet* s, int k, int depth) {
        if (depth > 32) return false;
        for (int i = 0; i < s->no; i++) if (s->order[i] == k) return true;
        for (int i = 0; i < s->nst; i++) if (s->stack[i] == k) return true;   // a cycle: already on its way
        if (s->nst >= 40) return false;
        s->stack[s->nst++] = k;
        bool r = mod_visit_deps(s, k, depth);
        s->nst--;
        return r;
    }
    bool mod_visit_deps(ModSet* s, int k, int depth) {
        // deps first
        const char* d = s->m[k].deps;
        char path[256];
        while (d && *d) {
            while (*d == ' ') d++;
            int n = 0; while (d[n] && d[n] != ' ' && n < 255) { path[n] = d[n]; n++; } path[n] = 0; d += n;
            if (!n) break;
            char nm[48]; mod_name(path, nm, 48);
            int j = mod_find(s, nm);
            if (j >= 0 && !mod_visit(s, j, depth + 1)) return false;
        }
        for (int i = 0; i < s->no; i++) if (s->order[i] == k) return true;
        if (s->no >= 96) return false;
        s->order[s->no++] = k;
        return true;
    }
    bool builtin_has(const char* bt, const char* name) {
        if (!bt) return false;
        char w[48]; int i = 0; for (; name[i] && i < 47; i++) w[i] = name[i] == '-' ? '_' : name[i]; w[i] = 0;
        for (const char* p = bt; *p; ) {
            const char* l = p; while (*p && *p != '\n') p++;
            char path[256]; int n = 0; while (l + n < p && n < 255) { path[n] = l[n]; n++; } path[n] = 0;
            char nm[48]; mod_name(path, nm, 48);
            if (s_eq(nm, w)) return true;
            if (*p) p++;
        }
        return false;
    }
    // single quotes out of a value for the init's sh config
    void conf_line(char* conf, int cap, const char* k, const char* v) {
        s_cat(conf, k, cap); s_cat(conf, "='", cap);
        int n = s_len(conf);
        for (const char* q = v; q && *q && n < cap - 4; q++) if (*q != '\'' && *q != '\n' && *q != '\\') conf[n++] = *q;
        conf[n] = 0;
        s_cat(conf, "'\n", cap);
    }
    void prefix_of(int partno, char* p8) {   // "OWN07   ", two base-36 digits: partitions up to 1295
        static const char d36[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        p8[0] = 'O'; p8[1] = 'W'; p8[2] = 'N';
        p8[3] = d36[(partno / 36) % 36]; p8[4] = d36[partno % 36];
        p8[5] = p8[6] = p8[7] = ' ';
    }
    void efi_prefix_of(int partno, char* p8) {   // "OWN07EFI": the EFI overlay chunk files
        prefix_of(partno, p8);
        p8[5] = 'E'; p8[6] = 'F'; p8[7] = 'I';
    }
    // what the overlay checks the real partition against: fields every rw mount
    // or unmount changes
    void fingerprint(const uint8_t* sb, uint8_t* fp) {
        memset(fp, 0, CowDisk::FP_LEN);
        memcpy(fp, sb + 0x68, 16);           // uuid
        memcpy(fp + 16, sb + 0x2C, 4);       // s_mtime
        memcpy(fp + 20, sb + 0x30, 4);       // s_wtime
        memcpy(fp + 24, sb + 0x34, 2);       // s_mnt_count
        memcpy(fp + 26, sb + 0x3A, 2);       // s_state
        memcpy(fp + 28, sb + 0x178, 8);      // s_kbytes_written
        memcpy(fp + 36, sb + 0x60, 4);       // incompat (recover bit)
        memcpy(fp + 40, sb + 0x40, 4);       // s_lastcheck
        memcpy(fp + 44, sb + 0x4, 4);        // blocks
        memcpy(fp + 48, sb + 0x10, 4);       // free inodes
    }
    void aside_of(const char* p8, char* out) {
        for (int i = 0; i < 8; i++) out[i] = p8[i];
        out[0] = 'O'; out[1] = 'L'; out[2] = 'D';
    }
    void root83(char* out11, const char* p8, const char* ext3) {
        for (int i = 0; i < 8; i++) out11[i] = p8[i];
        for (int i = 0; i < 3; i++) out11[8 + i] = ext3[i];
        out11[11] = 0;
    }
    // lift the never-write protections of one partition for a write done by Kurono itself
    struct WriteLift {
        struct Saved { int slot; uint64_t lo, end; } sv[16];
        int n = 0;
        void begin(const Part& pt) {
            n = 0;
            for (int i = 0; i < 16; i++) {
                uint64_t lo = 0, end = 0;
                if (!NVMe::GetProtectRange(i, &lo, &end) || !end) continue;
                if (pt.lba < end && lo < pt.lba + pt.lbas) {
                    NVMe::SetProtectRange(i, 0, 0);
                    sv[n].slot = i; sv[n].lo = lo; sv[n].end = end; n++;
                }
            }
            NVMe::SetForeignLift(pt.lba, pt.lba + pt.lbas);
            NVMe::SetWriteWindow3(pt.lba, pt.lba + pt.lbas);
        }
        void end() {
            NVMe::SetWriteWindow3(0, 0);
            NVMe::SetForeignLift(0, 0);
            for (int i = n - 1; i >= 0; i--) NVMe::SetProtectRange(sv[i].slot, sv[i].lo, sv[i].end);
        }
    };
    // one file of the recovery toolbox (a plain ustar)
    const uint8_t* tool_from_tar(const char* name, uint32_t* size) {
        *size = 0;
        if (!EmbeddedUserprogs::HasRecoveryTools()) return nullptr;
        const uint8_t* t = EmbeddedUserprogs::RecoveryToolsData();
        uint64_t n = EmbeddedUserprogs::RecoveryToolsSize(), o = 0;
        while (t && o + 512 <= n && t[o]) {
            uint64_t sz = 0;
            for (int i = 124; i < 135 && t[o + i] >= '0' && t[o + i] <= '7'; i++) sz = sz * 8 + (uint64_t)(t[o + i] - '0');
            const char* nm = (const char*)t + o;
            if (nm[0] == '.' && nm[1] == '/') nm += 2;
            if (o + 512 + sz > n) return nullptr;
            if (s_eq(nm, name)) { *size = (uint32_t)sz; return t + o + 512; }
            o += 512 + ((sz + 511) & ~511ull);
        }
        return nullptr;
    }
    // take the saved session out of a swap partition: the swap signature that lies beside it goes
    // back, as the kernel does after a resume. nothing else is written.
    bool clear_hibernation(int partno, char* err, int cap) {
        const Part* pt = nullptr;
        for (int i = 0; i < g_nparts; i++) if (partno > 0 && g_parts[i].partno == partno && g_parts[i].kind == 3) pt = &g_parts[i];
        if (!pt) { put(err, cap, "Its saved session is in a swap file or in another system's swap, which Kurono cannot clear. Turn off Write to the installed system to start it"); return false; }
        uint8_t* pg = (uint8_t*)KernelHeap::Alloc(4096);
        bool ok = pg && raw_read_bytes(pt->lba, pt->lbas, 0, 4096, pg);
        if (ok) ok = (memcmp(pg + 4076, "SWAPSPACE2", 10) == 0 || memcmp(pg + 4076, "SWAP-SPACE", 10) == 0) &&
                     (memcmp(pg + 4086, "S1SUSPEND", 9) == 0 || memcmp(pg + 4086, "S2SUSPEND", 9) == 0 || memcmp(pg + 4086, "ULSUSPEND", 9) == 0 || memcmp(pg + 4086, "LINHIB0001", 10) == 0);
        if (ok) {
            memcpy(pg + 4086, pg + 4076, 10);
            WriteLift wl; wl.begin(*pt);
            ok = raw_write_bytes(pt->lba, pt->lbas, 0, 4096, pg) && NVMe::Flush();
            wl.end();
        }
        if (pg) KernelHeap::Free(pg);
        if (!ok) put(err, cap, "The hibernated session could not be thrown away; nothing was started");
        return ok;
    }
}

void OwnLinux::SetEnabled(bool on) { g_enabled = on; }
bool OwnLinux::Enabled() { return g_enabled; }
void OwnLinux::SetPartOverride(const char* v) { s_cpy(g_part_ovr, v, sizeof(g_part_ovr)); }
void OwnLinux::SetKernelOverride(const char* v) { s_cpy(g_kver_ovr, v, sizeof(g_kver_ovr)); }
void OwnLinux::SetWriteTest(bool on) { g_writetest = on; }
bool OwnLinux::WriteTestFlag() { return g_writetest; }
bool OwnLinux::WriteThrough() { return g_writetest || UIConfig::Bool("linux.own.write", false); }
bool OwnLinux::Running() { return g_running; }
bool OwnLinux::RunningWrite() { return g_running && g_run_write; }
bool OwnLinux::IsChosenLba(uint64_t lba) {
    int i = Chosen();
    return i >= 0 && g_found[i].lba == lba;
}
const char* OwnLinux::Note() { return g_note; }

void OwnLinux::BootScan() {
    if (!g_enabled || !NVMe::IsDetected()) return;
    if (!g_io) g_io = (uint8_t*)PMM::AllocBytes(IO);
    if (!g_io || !lock_try(1000)) return;
    bool ok = scan_parts();
    if (ok) protect_all();
    g_bootscanned = true;
    unlock();
    if (!ok) { logl("disk scan: the partition table could not be read; nothing protected yet (the worker tries again)"); return; }
    int nr = 0, ns = 0;
    for (int i = 0; i < g_nparts; i++) { if (g_parts[i].kind == 1) nr++; else if (g_parts[i].kind == 2 || g_parts[i].kind == 3) ns++; }
    SerialLogger::Log("[ownlinux] disk scan: "); SerialLogger::LogDec(nr); SerialLogger::Log(" ext4, ");
    SerialLogger::LogDec(ns); SerialLogger::Log(" swap, "); SerialLogger::LogDec(g_nparts - nr - ns);
    SerialLogger::Log(" other linux partitions; all write-protected\r\n");
}

int OwnLinux::Scan(bool force) {
    if (!g_enabled) return 0;
    if (g_scanned && !force) return g_nfound;
    if (!g_io) g_io = (uint8_t*)PMM::AllocBytes(IO);
    if (g_running) return g_nfound;   // the table a running guest uses stays as it is
    if (!g_io || !lock_try(force ? 3000 : 50)) return g_nfound;
    g_budget = 400000;
    if (!scan_parts()) { unlock(); logl("the disk could not be read: the last scan (and its protection) stays"); return g_nfound; }
    protect_all();
    int n = 0;
        for (int i = 0; i < g_nparts && n < MAXF; i++) {
            if (g_parts[i].kind == 1) { examine(g_parts[i], &g_found[n]); n++; }
            else if (g_parts[i].kind >= 4 && g_parts[i].kind <= 5) {
                Found& o = g_found[n++];
                memset(&o, 0, sizeof(o));
                o.partno = g_parts[i].partno; o.lba = g_parts[i].lba; o.lbas = g_parts[i].lbas;
                memcpy(o.guid_raw, g_parts[i].guid, 16); guid_text(g_parts[i].guid, o.partuuid);
                s_cpy(o.fstype, g_parts[i].kind == 4 ? "btrfs" : "xfs", 12);
                s_cpy(o.name, "Linux", 64);
                o.size_bytes = g_parts[i].lbas * NVMe::GetLBASize();
                o.state = ST_UNSUPPORTED;
                put(o.why, 200, "Its root filesystem is ", o.fstype, ", which Kurono cannot read (ext4 only)");
            } else if (g_parts[i].kind >= 7 && g_parts[i].kind <= 9) {
                Found& o = g_found[n++];
                memset(&o, 0, sizeof(o));
                o.partno = g_parts[i].partno; o.lba = g_parts[i].lba; o.lbas = g_parts[i].lbas;
                memcpy(o.guid_raw, g_parts[i].guid, 16); guid_text(g_parts[i].guid, o.partuuid);
                s_cpy(o.fstype, g_parts[i].kind == 7 ? "luks" : (g_parts[i].kind == 8 ? "lvm" : "raid"), 12);
                s_cpy(o.name, g_parts[i].kind == 7 ? "Encrypted Linux volume" : (g_parts[i].kind == 8 ? "LVM Linux volume" : "RAID Linux volume"), 64);
                o.size_bytes = g_parts[i].lbas * NVMe::GetLBASize();
                o.state = ST_UNSUPPORTED;
                if (g_parts[i].kind == 7) put(o.why, 200, "This volume is encrypted (LUKS), which Kurono cannot open");
                else if (g_parts[i].kind == 8) put(o.why, 200, "This volume is an LVM physical volume, which Kurono cannot open");
                else put(o.why, 200, "This volume is a Linux RAID member, which Kurono cannot open");
            }
        }
    // a resume image in a swap no install claims: it may belong to any of them
    for (int i = 0; i < g_nparts; i++) {
        if (g_parts[i].kind != 3 || g_parts[i].claimed) continue;
        for (int k = 0; k < n; k++) if (g_found[k].state == ST_OK) g_found[k].hibernated = true;
    }
    g_nfound = n;
    g_scanned = true;
    g_scan_ms = Timer::GetRealMs64();
    unlock();
    for (int k = 0; k < n; k++) {
        Found& o = g_found[k];
        char b[64]; b[0] = 0; s_catn(b, (uint64_t)o.partno, 64);
        SerialLogger::Log("[ownlinux] p"); SerialLogger::Log(b); SerialLogger::Log(" "); SerialLogger::Log(o.name);
        SerialLogger::Log(" ("); SerialLogger::Log(o.fstype); SerialLogger::Log(" "); SerialLogger::Log(o.fsuuid);
        SerialLogger::Log(") kernel "); SerialLogger::Log(o.kver[0] ? o.kver : "-"); SerialLogger::Log(" ");
        SerialLogger::Log(o.kpath); SerialLogger::Log(o.systemd ? " systemd" : ""); SerialLogger::Log(o.bedrock ? " bedrock" : "");
        if (o.state != ST_OK) {
            SerialLogger::Log(": refused: "); SerialLogger::Log(o.why); SerialLogger::Log("\r\n");
        } else {
            SerialLogger::Log(": can start");
            if (o.dirty) SerialLogger::Log(" (was not shut down cleanly; its journal is replayed in a copy or repaired before starting)");
            if (o.hibernated) SerialLogger::Log(" (hibernated: throw the saved session away to start)");
            if (o.stale_overlay) SerialLogger::Log(" (Kurono's old changes no longer fit the present state)");
            SerialLogger::Log("\r\n");
        }
        if (o.left_out[0]) {
            SerialLogger::Log("[ownlinux] p"); SerialLogger::Log(b);
            SerialLogger::Log(" data disks left out of the guest: "); SerialLogger::Log(o.left_out); SerialLogger::Log("\r\n");
        }
        if (o.has_efi) {
            SerialLogger::Log("[ownlinux] p"); SerialLogger::Log(b);
            if (o.efi_matched) {
                SerialLogger::Log(" EFI files kept inside Kurono: p"); SerialLogger::LogDec(o.efi_partno);
                SerialLogger::Log(" is copied to a disk of its own, the real "); SerialLogger::Log(o.efi_dir); SerialLogger::Log(" is never written\r\n");
            } else {
                SerialLogger::Log(" EFI files kept inside Kurono for "); SerialLogger::Log(o.efi_dir);
                if (o.efi_why[0]) { SerialLogger::Log(" ("); SerialLogger::Log(o.efi_why); SerialLogger::Log(")"); }
                SerialLogger::Log("\r\n");
            }
        }
    }
    return n;
}

int OwnLinux::Count() { return g_enabled ? g_nfound : 0; }
bool OwnLinux::Get(int i, Found* out) { if (i < 0 || i >= g_nfound || !out) return false; *out = g_found[i]; return true; }

int OwnLinux::Chosen() {
    // the cached scan only: callers sit on the gui thread or under the settings
    // lock; the vm host thread does the reading (Poll)
    if (!g_enabled || g_nfound == 0) return -1;
    const char* want = g_part_ovr[0] ? g_part_ovr : UIConfig::Str("linux.own.part", "");
    if (want && want[0]) {
        for (int i = 0; i < g_nfound; i++) {
            char n[8]; n[0] = 0; s_catn(n, (uint64_t)g_found[i].partno, 8);
            if (s_ieq(want, g_found[i].partuuid) || s_eq(want, n)) return i;
        }
    }
    for (int i = 0; i < g_nfound; i++) if (g_found[i].state == ST_OK) return i;
    return 0;
}
bool OwnLinux::ChoosePart(const char* partuuid) {
    for (int i = 0; i < g_nfound; i++) if (s_ieq(partuuid, g_found[i].partuuid)) { UIConfig::Set("linux.own.part", g_found[i].partuuid, true); UIConfig::Save(); return true; }
    return false;
}

void OwnLinux::SetConfirm(int what, bool on) {
    if (what == CONF_REPAIR) g_conf_repair = on;
    else if (what == CONF_HIBERNATE) g_conf_hiber = on;
    else if (what == CONF_FRESH) g_conf_fresh = on;
}
bool OwnLinux::Confirm(int what) {
    if (what == CONF_REPAIR) return g_conf_repair;
    if (what == CONF_HIBERNATE) return g_conf_hiber;
    if (what == CONF_FRESH) return g_conf_fresh;
    return false;
}
void OwnLinux::StartWith(int what) {
    SetConfirm(what, true);
    VMHost::Start(VMHost::DISTRO_OWN, 0);
}
const char* OwnLinux::ActionMsg() { return g_act_msg; }
bool OwnLinux::HasOldOverlay() {
    int i = Chosen();
    if (i < 0) return false;
    char p8[8], ap[8]; prefix_of(g_found[i].partno, p8); aside_of(p8, ap);
    return CowDisk::Probe(ap, nullptr, nullptr);
}
int OwnLinux::DeleteOldOverlay(char* msg, int cap) {
    if (!lock_try(3000)) { put(msg, cap, "Busy, try again"); return 8; }
    int i = Chosen(), rc = 1;
    if (g_running) { put(msg, cap, "Stop My Linux first"); rc = 9; }
    else if (i < 0) put(msg, cap, "No installed Linux was found");
    else {
        char p8[8], ap[8]; prefix_of(g_found[i].partno, p8); aside_of(p8, ap);
        if (!CowDisk::Probe(ap, nullptr, nullptr)) put(msg, cap, "There is no old overlay to delete");
        else {
            rc = CowDisk::Discard(ap);
            put(msg, cap, rc == 0 ? "The old overlay is gone" : "Some old overlay files could not be removed");
            if (rc == 0) g_old_ovl_msg[0] = 0;
        }
    }
    g_ovl_dirty = true;
    unlock();
    return rc;
}
// ask before changes: is this partition free for a second kernel to write
bool OwnLinux::FilesMayWrite(uint64_t lba, const char** why) {
    static const char* const w[] = { "", "My Linux is running on it", "Kurono keeps changes of My Linux apart; writing to the partition would make them useless", "it is hibernated" };
    int r = 0;
    if (g_running) r = 1;
    else for (int i = 0; i < g_nfound; i++) if (g_found[i].lba == lba) {
        char p8[8]; prefix_of(g_found[i].partno, p8);
        if (CowDisk::Probe(p8, nullptr, nullptr)) r = 2;
        else if (g_found[i].hibernated) r = 3;
    }
    if (why) *why = w[r];
    return r == 0;
}

bool OwnLinux::Prepare(LinuxGuestSpec* sp, int ncpu, bool debug, char* err, int cap) {
    g_note[0] = 0;
    if (!g_enabled) { put(err, cap, "My Linux is turned off (kurono.ownlinux=0)"); return false; }
    if (g_running) { put(err, cap, "My Linux is already running"); return false; }
    Scan(true);   // fresh: the state may have changed since the last look
    if (!lock_try(3000)) { put(err, cap, "the disk scan is busy, try again"); return false; }
    int idx = Chosen();
    Found o;
    if (idx >= 0) o = g_found[idx];   // copied under the lock: never a scan's half-written entry
    if (idx < 0) { unlock(); put(err, cap, "No installed Linux was found on this disk"); return false; }
    if (o.state != ST_OK) { unlock(); put(err, cap, o.why); return false; }
    // Kurono has it mounted through LKL (/mnt/<label>, klkl_mount.cpp): two
    // kernels on one filesystem. unmount it first (klkl umount).
    if (lsx::klkl_holds_lba(o.lba)) { unlock(); put(err, cap, "This partition is mounted in Kurono (/mnt). Unmount it in Files or with klkl umount first"); return false; }
    if (WriteThrough() && o.other_mount[0]) {
        unlock();
        put(err, cap, "This Linux keeps ", o.other_mount, " on another partition, which its guest does not see. Turn off Write to the installed system to start it");
        return false;
    }
    if (WriteThrough() && !s_pre(o.kpath, "/boot/")) {
        // the guest sees only the root: a write-through guest would update a kernel
        // or files it cannot see while the real ones stay behind
        unlock();
        put(err, cap, "Write-through needs its kernel in /boot on the root partition, but this Linux boots ", o.kpath, ". Start it in overlay mode or keep /boot on the root partition");
        return false;
    }
    g_budget = 2000000;
    bool ok = false;
    bool write = WriteThrough();
    int fsck = write ? 1 : 2;   // 1: what e2fsck repairs without asking, 2: everything
    Part pr; memset(&pr, 0, sizeof(pr));
    pr.partno = o.partno; pr.lba = o.lba; pr.lbas = o.lbas; memcpy(pr.guid, o.guid_raw, 16);
    char p8[8]; prefix_of(o.partno, p8);
    // hibernated: the saved session is thrown away and the system starts fresh
    if (o.hibernated) {
        if (!s_ieq(g_hiber_ok, o.partuuid)) {
            if (!g_conf_hiber) {
                unlock();
                put(err, cap, "It is hibernated (a saved session is in its swap). Throw the hibernated session away and start? The saved session will be lost, and the system starts as it is on disk now");
                return false;
            }
            // a session left in the swap would be resumed over a changed disk and destroy it
            if (write && !clear_hibernation(o.hib_part, err, cap)) { g_conf_hiber = false; unlock(); return false; }
            g_conf_hiber = false;
            s_cpy(g_hiber_ok, o.partuuid, sizeof(g_hiber_ok));
            logl("hibernated session thrown away; starting the system as it is on disk");
        }
    }
    // not shut down cleanly: overlay mode lets the guest replay the journal into Kurono's
    // overlay; write-through asks once, then replays with a saved undo of the blocks
    if (o.dirty) {
        if (write) {
            if (!g_conf_repair) {
                unlock();
                put(err, cap, "Your Linux was not shut down cleanly. Repair it and start?");
                return false;
            }
            g_conf_repair = false;
            fsck = 2;
            logl("the answer was yes: its own disk check repairs it before it is mounted");
        } else {
            fsck = 2;   // only the overlay is written
            logl("its ext4 was not shut down cleanly: it is repaired in Kurono's overlay before it is mounted");
        }
    }
    // never drop or write over an existing overlay without the user asking first
    if (write && CowDisk::Probe(p8, nullptr, nullptr)) {
        if (o.stale_overlay && g_conf_fresh) {
            g_conf_fresh = false;
            char ap[8]; aside_of(p8, ap);
            if (CowDisk::SetAside(p8, ap) != 0) { unlock(); put(err, cap, "the old overlay could not be kept aside"); return false; }
            s_cpy(g_old_ovl_msg, "The old overlay was kept aside; delete it in Settings > Linux when you no longer need it", sizeof(g_old_ovl_msg));
        } else if (o.stale_overlay) {
            unlock();
            put(err, cap, "Its superblock changed since Kurono made its changes, so the old changes no longer fit it. Choose Start with the present state to keep the old changes aside and start from the installed system as it is now");
            return false;
        }
    }
    if (write && CowDisk::Probe(p8, nullptr, nullptr)) {
        unlock();
        put(err, cap, "Kurono's changes to this Linux are still kept apart in an overlay. Discard them in Settings > Linux > Kurono's changes (or vm mylinux discard) before writing to the installed system, or start it in overlay mode");
        return false;
    }
    Fs f; memset(&f, 0, sizeof(f));
    RamOv* lov = nullptr; bool ldirty = false;
    char* dep = nullptr; char* bt = nullptr;
    Mod* mods = nullptr;
    uint8_t* fp = nullptr;
    static char conf[1400];
    static char cl[1600];
    static ModSet ms;
    static const char* const want_req[] = { "virtio_pci", "virtio_blk", "ext4" };
    static const char* const want_opt[] = { "virtio_console", "virtio_net", "crc32c_generic", "crc32c_intel", "crc32c_cryptoapi", "libcrc32c", "crc32c" };
    do {
        if (fs_open_latest(&f, pr, &lov, &ldirty) != 0) { put(err, cap, "its disk could not be read"); break; }
        if (o.has_efi && o.efi_lba) {
            char efi8[8]; efi_prefix_of(o.partno, efi8);
            char em[96];
            int er = EfiDisk::Open(o.efi_lba, o.efi_lbas, efi8, em, sizeof(em));
            if (er != EfiDisk::OPEN_OK) { put(err, cap, "Its EFI files could not be kept inside Kurono: ", em); break; }
        } else if (o.has_efi) {
            logl("its fstab mounts an EFI directory, but no matching EFI partition was found; starting without /boot/efi");
        }
        // kernel
        Ino ki;
        if (!lookup(&f, o.kpath, &ki) || !is_reg(ki) || ki.size > (96u << 20)) { put(err, cap, "its kernel could not be read: ", o.kpath); break; }
        if (g_kcap < ki.size) { if (g_kbuf) PMM::FreeBytes(g_kbuf, g_kcap); g_kcap = (uint32_t)((ki.size + 0xFFFFF) & ~0xFFFFFull); g_kbuf = (uint8_t*)PMM::AllocBytes(g_kcap); if (!g_kbuf) g_kcap = 0; }
        if (!g_kbuf) { put(err, cap, "no memory for its kernel"); break; }
        if (!file_read(&f, ki, 0, g_kbuf, (uint32_t)ki.size)) { put(err, cap, "its kernel could not be read: ", o.kpath); break; }
        g_klen = (uint32_t)ki.size;
        // modules
        char p[160];
        put(p, 160, "/lib/modules/", o.kver, "/modules.dep");
        uint32_t dlen = 0;
        dep = read_text(&f, p, 16u << 20, &dlen);
        put(p, 160, "/lib/modules/", o.kver, "/modules.builtin");
        bt = read_text(&f, p, 4u << 20);
        if (!dep) { put(err, cap, "modules.dep of ", o.kver, " could not be read"); break; }
        int lines = 0; for (uint32_t i = 0; i < dlen; i++) if (dep[i] == '\n') lines++;
        mods = (Mod*)KernelHeap::Alloc(sizeof(Mod) * (size_t)(lines + 1));
        if (!mods) { put(err, cap, "no memory for the module list"); break; }
        int nm = 0;
        for (char* q = dep; *q && nm <= lines; ) {
            char* l = q; while (*q && *q != '\n') q++; if (*q) *q++ = 0;
            char* c = l; while (*c && *c != ':') c++;
            if (!*c) continue;
            *c = 0;
            mods[nm].path = l; mods[nm].deps = c + 1;
            mod_name(l, mods[nm].name, 48);
            nm++;
        }
        memset(&ms, 0, sizeof(ms)); ms.m = mods; ms.n = nm;
        bool bad = false;
        for (const char* w : want_req) {
            if (builtin_has(bt, w)) continue;
            int k = mod_find(&ms, w);
            if (k < 0) {
                if (s_eq(w, "virtio_pci")) continue;   // some kernels have no separate virtio_pci
                put(err, cap, "its kernel has no ", w, " (neither built in nor a module)"); bad = true; break;
            }
            if (!mod_visit(&ms, k, 0)) { put(err, cap, "the module dependencies of ", w, " could not be resolved"); bad = true; break; }
        }
        if (bad) break;
        for (const char* w : want_opt) {
            if (builtin_has(bt, w)) continue;
            int k = mod_find(&ms, w);
            if (k >= 0) mod_visit(&ms, k, 0);
        }
        // the initramfs
        uint32_t bbs = EmbeddedUserprogs::HasBusybox() ? EmbeddedUserprogs::BusyboxSize() : 0;
        if (!bbs) { put(err, cap, "this Kurono has no busybox to build the guest's initramfs"); break; }
        uint32_t init_sz = 0, agent_sz = 0, net_sz = 0, udh_sz = 0, kz_sz = 0, kwl_sz = 0;
        const uint8_t* init_d = kit_file("init", &init_sz);
        const uint8_t* agent_d = kit_file("agent", &agent_sz);
        const uint8_t* net_d = kit_file("net.sh", &net_sz);
        const uint8_t* udh_d = kit_file("udhcpc.script", &udh_sz);
        const uint8_t* kz_d = kit_file("kunzstd", &kz_sz);
        const uint8_t* kwl_d = kit_file("kwl-proxy", &kwl_sz);
        if (!init_d || !agent_d) { put(err, cap, "this Kurono was built without its own-Linux kit (ownkit.tar)"); break; }
        uint64_t modbytes = 0;
        static Ino mi[96];
        bool mfail = false;
        for (int i = 0; i < ms.no; i++) {
            put(p, 160, "/lib/modules/", o.kver, "/");
            s_cat(p, mods[ms.order[i]].path, 160);
            if (!lookup(&f, p, &mi[i]) || !is_reg(mi[i]) || mi[i].size > (32u << 20)) { put(err, cap, "a module could not be read: ", mods[ms.order[i]].path); mfail = true; break; }
            modbytes += mi[i].size;
            const char* mp = mods[ms.order[i]].path;
            int ml = s_len(mp);
            if (ml > 4 && s_eq(mp + ml - 4, ".zst") && !kz_d) { put(err, cap, "its modules are zstd compressed and this Kurono has no kunzstd"); mfail = true; break; }
        }
        if (mfail) break;
        uint64_t need = (uint64_t)bbs + init_sz + agent_sz + net_sz + udh_sz + kz_sz + kwl_sz + modbytes + 64 * 1024 +
                        (EmbeddedUserprogs::HasKxfer() ? EmbeddedUserprogs::KxferSize() : 0) + (uint64_t)ms.no * 512;
        if (need > (192u << 20)) { put(err, cap, "the initramfs would be too big"); break; }
        uint32_t esz = 0; const uint8_t* e2 = tool_from_tar("e2fsck", &esz);
        if (!e2 || esz >= (4u << 20)) esz = 0;
        need += esz + 4096;
        if (g_icap < need) { if (g_ibuf) PMM::FreeBytes(g_ibuf, g_icap); g_icap = (uint32_t)((need + 0xFFFFF) & ~0xFFFFFull); g_ibuf = (uint8_t*)PMM::AllocBytes(g_icap); if (!g_ibuf) g_icap = 0; }
        if (!g_ibuf) { put(err, cap, "no memory for the initramfs"); break; }
        Cpio c = { g_ibuf, g_icap, 0, 0, false };
        cp_dir(&c, "bin"); cp_dir(&c, "dev"); cp_dir(&c, "proc"); cp_dir(&c, "sys"); cp_dir(&c, "run");
        cp_dir(&c, "tmp"); cp_dir(&c, "newroot"); cp_dir(&c, "mods"); cp_dir(&c, "kurono");
        cp_ent(&c, "dev/console", 0020600, nullptr, 0, 5, 1);
        cp_file(&c, "init", init_d, init_sz);
        cp_file(&c, "bin/busybox", EmbeddedUserprogs::BusyboxData(), bbs);
        cp_file(&c, "kurono/agent", agent_d, agent_sz);
        if (net_d) cp_file(&c, "kurono/net.sh", net_d, net_sz);
        if (udh_d) cp_file(&c, "kurono/udhcpc.script", udh_d, udh_sz);
        if (kz_d) cp_file(&c, "bin/kunzstd", kz_d, kz_sz);
        bool have_fsck = false;
        // out of the recovery toolbox, for the look at the disk before it is mounted
        if (esz) { cp_file(&c, "kurono/e2fsck", e2, esz); have_fsck = true; }
        else logl("no e2fsck in this build: its disk is mounted without a check");
        if (kwl_d) cp_file(&c, "kurono/kwl-proxy", kwl_d, kwl_sz);
        if (EmbeddedUserprogs::HasKxfer()) cp_file(&c, "kurono/kxfer", EmbeddedUserprogs::KxferData(), EmbeddedUserprogs::KxferSize());
        static char order[96 * 72];
        order[0] = 0;
        for (int i = 0; i < ms.no && !c.err; i++) {
            const char* mp = mods[ms.order[i]].path;
            const char* b = mp; for (const char* q = mp; *q; q++) if (*q == '/') b = q + 1;
            char nmx[96]; nmx[0] = 0;
            if (i < 10) s_cat(nmx, "0", 96);
            s_catn(nmx, (uint64_t)i, 96); s_cat(nmx, "-", 96); s_cat(nmx, b, 96);
            // straight from the install into the archive, no copy in between
            uint32_t msz = (uint32_t)mi[i].size;
            char full[110]; put(full, 110, "mods/", nmx);
            uint32_t nl = (uint32_t)s_len(full) + 1;
            if (c.len + 110 + nl + 4 + msz + 4 > c.cap) { c.err = true; break; }
            // header + name, then the data read in place
            uint32_t at = c.len;
            cp_ent(&c, full, 0100644, nullptr, 0);
            // rewrite the size field (offset 54) and append the data
            { static const char hx[] = "0123456789ABCDEF"; for (int k = 0; k < 8; k++) c.b[at + 54 + k] = (uint8_t)hx[(msz >> ((7 - k) * 4)) & 15]; }
            if (!file_read(&f, mi[i], 0, c.b + c.len, msz)) { put(err, cap, "a module could not be read: ", mp); c.err = true; mfail = true; break; }
            c.len += msz; cp_pad(&c);
            s_cat(order, nmx, sizeof(order)); s_cat(order, "\n", sizeof(order));
        }
        if (mfail) break;
        cp_file(&c, "mods/order.txt", order, (uint32_t)s_len(order), 0100644);
        // the per-start config the init reads
        conf[0] = 0;
        conf_line(conf, sizeof(conf), "K_NAME", o.name);
        conf_line(conf, sizeof(conf), "K_ID", o.id);
        conf_line(conf, sizeof(conf), "K_KVER", o.kver);
        conf_line(conf, sizeof(conf), "K_MODE", write ? "write" : "overlay");
        conf_line(conf, sizeof(conf), "K_SYSTEMD", o.systemd ? "1" : "0");
        conf_line(conf, sizeof(conf), "K_BEDROCK", o.bedrock ? "1" : "0");
        conf_line(conf, sizeof(conf), "K_INIT", o.init_arg);
        conf_line(conf, sizeof(conf), "K_HOME", o.home);
        conf_line(conf, sizeof(conf), "K_FSCK", have_fsck ? (fsck == 2 ? "2" : "1") : "0");
        conf_line(conf, sizeof(conf), "K_EFI_DIR", (o.has_efi && o.efi_lba && EfiDisk::Active()) ? o.efi_dir : "");
        cp_file(&c, "kurono/conf", conf, (uint32_t)s_len(conf), 0100644);
        cp_ent(&c, "TRAILER!!!", 0, nullptr, 0);
        if (c.err) { put(err, cap, "the initramfs did not fit"); break; }
        g_ilen = c.len;
        // the disk
        uint8_t sbn[1024];
        if (!raw_read_bytes(o.lba, o.lbas, 1024, 1024, sbn)) { put(err, cap, "its disk could not be read"); break; }
        if (write) {
            // write-through: this partition only, for this vm only
            g_running = true; g_run_idx = idx; g_run_write = true;
            g_run_lba = o.lba; g_run_lbas = o.lbas;
            protect_all();
            NVMe::SetWriteWindow3(o.lba, o.lba + o.lbas);
            sp->disk_lba = o.lba;
            sp->disk_bytes = o.lbas * NVMe::GetLBASize();
            sp->no_chunks = true;
            sp->cow = false;
            put(g_note, sizeof(g_note), "Write-through: changes go to the installed system itself");
            logl("WRITE-THROUGH: the guest writes to the installed partition itself");
        } else {
            fp = (uint8_t*)KernelHeap::Alloc(CowDisk::FP_LEN);
            if (!fp) { put(err, cap, "no memory"); break; }
            fingerprint(sbn, fp);
            char m[160];
            // without room its writes fail one after the other and its disk goes read-only: say it before
            uint64_t room = 0, run = 0;
            if (DiskLog::RootSpace(&room, &run) && !CowDisk::Probe(p8, nullptr, nullptr) && (room < (256ull << 20) || run < (64ull << 20))) {
                put(err, cap, "The KURONO partition has no room for the changes of this Linux (it needs 256 MB free). Make room and start it again");
                break;
            }
            int rc = CowDisk::Open(o.lba, o.lbas, p8, o.guid_raw, fp, m, sizeof(m));
            if (rc == CowDisk::OPEN_STALE) {
                if (!g_conf_fresh) {
                    logl("the overlay does not fit the installed system any more: ", m);
                    put(err, cap, "Its superblock changed since Kurono made its changes (", m, "), so those changes no longer fit it. Choose Start with the present state to keep the old changes aside and start from the installed system as it is now");
                    break;
                }
                g_conf_fresh = false;
                char ap[8]; aside_of(p8, ap);
                if (CowDisk::SetAside(p8, ap) != 0) { put(err, cap, "the old overlay could not be kept aside"); break; }
                s_cpy(g_old_ovl_msg, "The old overlay was kept aside; delete it in Settings > Linux when you no longer need it", sizeof(g_old_ovl_msg));
                rc = CowDisk::Open(o.lba, o.lbas, p8, o.guid_raw, fp, m, sizeof(m));
                if (rc == CowDisk::OPEN_STALE) {
                    put(err, cap, "Its superblock changed again while the old overlay was moved aside; try once more");
                    break;
                }
            }
            if (rc != CowDisk::OPEN_OK) {
                put(err, cap, "the overlay on KURONO could not be opened: ", m, rc == CowDisk::OPEN_BAD ? " (Settings > Linux > Discard Kurono's changes)" : "");
                break;
            }
            g_running = true; g_run_idx = idx; g_run_write = false;
            g_run_lba = o.lba; g_run_lbas = o.lbas;
            protect_all();
            sp->disk_lba = o.lba;
            sp->disk_bytes = o.lbas * NVMe::GetLBASize();
            sp->no_chunks = true;
            sp->cow = true;
        }
        // the kernel command line
        cl[0] = 0;
        s_cat(cl, debug ? "console=ttyS0 console=hvc0 loglevel=7 " : "console=hvc0 loglevel=4 ", sizeof(cl));
        s_cat(cl, "rdinit=/init root=/dev/vda rw panic=10 nokaslr noapic acpi=off i8042.noaux i8042.nokbd ", sizeof(cl));
        if (ncpu <= 1 && !sp->single_lapic) s_cat(cl, "nolapic nosmp ", sizeof(cl));
        // a text boot with a login on the kurono console; nothing that would reach for
        // firmware or bootloader updates (there is no efi or real disk in the vm anyway)
        s_cat(cl, "systemd.unit=multi-user.target systemd.show_status=auto systemd.firstboot=0 "
                  "systemd.mask=fwupd.service systemd.mask=fwupd-refresh.timer systemd.mask=systemd-boot-update.service "
                  "systemd.mask=systemd-hibernate-resume.service ", sizeof(cl));
        if (o.bedrock && o.bedrock_init[0]) { s_cat(cl, "bedrock_init=", sizeof(cl)); s_cat(cl, o.bedrock_init, sizeof(cl)); s_cat(cl, " ", sizeof(cl)); }
        s_cat(cl, "kurono.guest=mylinux", sizeof(cl));
        sp->name = "mylinux";
        sp->kernel = g_kbuf; sp->kernel_size = g_klen;
        sp->initrd = g_ibuf; sp->initrd_size = g_ilen;
        sp->cmdline = cl;
        sp->disk_id = "kurono-mylinux";
        if (o.has_efi && o.efi_lba && EfiDisk::Active()) { sp->efi_dev = true; sp->efi_id = "kurono-mylinux-efi"; }
        sp->net = true;
        sp->gpu = false;
        {
            char b[200]; b[0] = 0;
            s_cat(b, o.name, 200); s_cat(b, ", kernel ", 200); s_cat(b, o.kver, 200); s_cat(b, ", ", 200);
            s_catn(b, (uint64_t)ms.no, 200); s_cat(b, " modules into a ", 200); s_catn(b, g_ilen >> 10, 200);
            s_cat(b, " KB initramfs, ", 200); s_cat(b, write ? "write-through" : "overlay", 200);
            logl("starting ", b);
        }
        ok = true;
    } while (0);
    if (dep) KernelHeap::Free(dep);
    if (bt) KernelHeap::Free(bt);
    if (mods) KernelHeap::Free(mods);
    if (fp) KernelHeap::Free(fp);
    fs_release_ov(&f, lov);
    fs_close(&f);
    unlock();
    if (!ok) Teardown();
    return ok;
}

bool OwnLinux::EfiInUse() {
    int i = Chosen();
    if (i < 0) return false;
    char e8[8]; efi_prefix_of(g_found[i].partno, e8);
    return EfiDisk::Probe(e8, nullptr);
}
void OwnLinux::AfterLoad() {
    // keep the buffers for the next start (they are big, allocating them again
    // fragments the frame pool) but drop the contents' meaning
    g_klen = 0; g_ilen = 0;
}

void OwnLinux::Teardown() {
    if (CowDisk::Active()) CowDisk::Close();
    if (EfiDisk::Active()) EfiDisk::Close();
    if (g_running && g_run_write) NVMe::SetWriteWindow3(0, 0);
    bool was = g_running;
    g_ovl_dirty = true;
    g_running = false; g_run_idx = -1; g_run_write = false; g_run_lba = g_run_lbas = 0;
    if (lock_try(1000)) { protect_all(); unlock(); }
    else protect_all();
    if (was) logl("guest gone: the installed partition is write-protected again");
    g_rescan_req = true;   // the host thread looks again (the overlay size, a changed disk)
}

bool OwnLinux::OverlayInfo(uint64_t* bytes, uint32_t* chunks) {
    // no disk i/o here (settings asks under its lock): the live overlay from
    // memory, else what the host thread last read (Poll)
    int i = Chosen();
    if (i < 0) return false;
    if (CowDisk::Active()) {
        char p8[8]; prefix_of(g_found[i].partno, p8);
        return CowDisk::Probe(p8, bytes, chunks);
    }
    if (bytes) *bytes = g_ovl_bytes;
    if (chunks) *chunks = g_ovl_chunks;
    return g_ovl_have;
}

int OwnLinux::DiscardOverlayNow(char* msg, int cap) {
    if (!lock_try(3000)) { put(msg, cap, "Busy, try again"); return 8; }
    int rc;
    int i = Chosen();
    if (g_running) { put(msg, cap, "Stop My Linux first"); rc = 9; }
    else if (i < 0) { put(msg, cap, "No installed Linux was found"); rc = 1; }
    else {
        char p8[8]; prefix_of(g_found[i].partno, p8);
        rc = CowDisk::Discard(p8);
        put(msg, cap, rc == 0 ? "Kurono's changes to it are gone: the next start sees the installed system as it is" : "Some overlay files could not be removed");
    }
    g_ovl_dirty = true;
    unlock();
    return rc;
}
int OwnLinux::DiscardOverlay(char* msg, int cap) {
    if (g_running) { put(msg, cap, "Stop My Linux first"); return 9; }
    g_discard_req = true;
    put(msg, cap, "Discarding Kurono's changes...");
    return 0;
}
void OwnLinux::RequestRescan() { g_rescan_req = true; }

// the scans, rescans and discards run here, never on the gui thread or under the
// settings lock; the vm host thread exists only once a vm was started
static void worker_entry() {
    for (;;) {
        OwnLinux::Poll();
        Scheduler::SleepMs(500);
    }
}
void OwnLinux::StartWorker() {
    static bool started = false;
    if (started || !g_enabled) return;
    started = true;
    Scheduler::SpawnKernelProcess("ownlinux", worker_entry, PRIO_NORMAL, 64, 256);
}
const char* OwnLinux::DiscardMsg() { return g_discard_msg; }

void OwnLinux::Poll() {
    if (!g_enabled || g_running) return;
    static uint64_t retry_at = 0;
    static bool failed_logged = false;
    uint64_t now = Timer::GetRealMs64();
    if (g_rescan_req || (!g_scanned && now >= retry_at)) {
        g_rescan_req = false;
        Scan(true);
        g_ovl_dirty = true;
        if (!g_scanned) {   // the disk did not answer: again in 30 s, said once
            retry_at = now + 30000;
            if (!failed_logged) { failed_logged = true; logl("the disk scan failed, trying again every 30 s"); }
        }
    }
    if (g_discard_req) { g_discard_req = false; DiscardOverlayNow(g_discard_msg, sizeof(g_discard_msg)); }
    if (g_ovl_dirty) {
        g_ovl_dirty = false;
        int i = Chosen();
        uint64_t b = 0; uint32_t c = 0; bool h = false;
        if (i >= 0) { char p8[8]; prefix_of(g_found[i].partno, p8); h = CowDisk::Probe(p8, &b, &c); }
        g_ovl_bytes = b; g_ovl_chunks = c; g_ovl_have = h;
    }
}

int OwnLinux::Report(char* out, int max) {
    if (!out || max <= 0) return 0;
    out[0] = 0;
    if (!g_enabled) { s_cat(out, "my linux: off (kurono.ownlinux=0)\n", max); return s_len(out); }
    RequestRescan();   // the worker reads the disk; this shows the last scan
    if (!g_scanned) s_cat(out, "my linux: the disk has not been scanned yet, try again in a moment\n", max);
    int ch = Chosen();
    if (!g_nfound) s_cat(out, "my linux: no installed Linux found on the disk that holds KURONO\n", max);
    bool dirty_through = WriteThrough();
    for (int i = 0; i < g_nfound; i++) {
        Found& o = g_found[i];
        s_cat(out, i == ch ? "* p" : "  p", max); s_catn(out, (uint64_t)o.partno, max); s_cat(out, " ", max);
        s_cat(out, o.name, max); s_cat(out, " [", max); s_cat(out, o.fstype, max); s_cat(out, " ", max); s_cat(out, o.fsuuid, max);
        s_cat(out, "] ", max); s_catn(out, o.size_bytes >> 30, max); s_cat(out, " GB, kernel ", max);
        s_cat(out, o.kver[0] ? o.kver : "-", max); s_cat(out, " (", max); s_cat(out, o.kpath, max); s_cat(out, ")", max);
        if (o.systemd) s_cat(out, " systemd", max);
        if (o.bedrock) { s_cat(out, " bedrock init=", max); s_cat(out, o.bedrock_init, max); }
        if (o.home[0]) { s_cat(out, " home=", max); s_cat(out, o.home, max); }
        if (o.state != ST_OK) { s_cat(out, "\n    refused: ", max); s_cat(out, o.why, max); s_cat(out, "\n", max); }
        else {
            s_cat(out, "\n    can start", max);
            if (o.dirty) s_cat(out, dirty_through ? "; not shut down cleanly: overlay replays its journal, write-through asks to repair and start" : "; not shut down cleanly: write-through asks to repair and start", max);
            if (o.hibernated) s_cat(out, "; hibernated: throw the saved session away and start", max);
            if (o.stale_overlay) s_cat(out, "; old changes no longer fit: start with the present state", max);
            s_cat(out, "\n", max);
        }
        if (o.left_out[0]) { s_cat(out, "    data disks left out of the guest: ", max); s_cat(out, o.left_out, max); s_cat(out, "\n", max); }
        if (o.has_efi) { s_cat(out, "    EFI files kept inside Kurono at ", max); s_cat(out, o.efi_dir[0] ? o.efi_dir : "/boot/efi", max); s_cat(out, "\n", max); }
    }
    uint64_t ob = 0; uint32_t oc = 0;
    if (ch >= 0) {
        bool have = OverlayInfo(&ob, &oc);
        s_cat(out, "mode: ", max); s_cat(out, WriteThrough() ? "WRITE-THROUGH (changes go to the installed system)" : "overlay (the installed system is never written)", max);
        s_cat(out, "\noverlay on KURONO: ", max);
        if (have) { s_catn(out, ob >> 20, max); s_cat(out, " MB\n", max); } else s_cat(out, "none yet\n", max);
    }
    s_cat(out, "protected writes refused: ", max); s_catn(out, NVMe::ProtectDenied(), max); s_cat(out, "\n", max);
    if (g_note[0]) { s_cat(out, "note: ", max); s_cat(out, g_note, max); s_cat(out, "\n", max); }
    return s_len(out);
}

// the Store's read-only look at an install's apps (store/store_installed.cpp)
namespace {
    struct NameSink { char* buf; uint32_t cap, len; int n; };
    void name_cb(void* ctx, const char* nm, int nl, uint32_t, uint8_t ty) {
        NameSink* s = (NameSink*)ctx;
        if (ty == 2 || nl <= 0 || nl > 120 || s->len + (uint32_t)nl + 1 > s->cap) return;   // a directory
        memcpy(s->buf + s->len, nm, nl); s->buf[s->len + nl] = 0; s->len += nl + 1; s->n++;
    }
    // every non-directory name in dir (NUL separated in a heap buffer, the caller frees)
    int list_names(Fs* f, const char* dir, char** out) {
        *out = nullptr;
        Ino d;
        if (!lookup(f, dir, &d) || !is_dir(d)) return 0;
        NameSink s; s.cap = 48 * 1024; s.len = 0; s.n = 0;
        s.buf = (char*)KernelHeap::Alloc(s.cap);
        if (!s.buf) return 0;
        dir_list(f, d, name_cb, &s);
        *out = s.buf;
        return s.n;
    }
    bool ends_with(const char* s, const char* suf) {
        int a = s_len(s), b = s_len(suf);
        return a >= b && s_eq(s + a - b, suf);
    }
}

int OwnLinux::ScanApps(int idx, AppScanCb cb, void* ctx, char* why, int cap) {
    if (why && cap > 0) why[0] = 0;
    if (!g_enabled || idx < 0 || idx >= g_nfound || !cb) { put(why, cap, "no installed Linux found"); return -1; }
    const Found& o = g_found[idx];
    if (o.state != ST_OK && o.state != ST_NOKERNEL && o.state != ST_NOVIRTIO) { put(why, cap, "not read: ", o.why); return -1; }
    if (g_running && g_run_write && g_run_lba == o.lba) { put(why, cap, "not read while a write-through guest holds it"); return -1; }
    if (!g_io) g_io = (uint8_t*)PMM::AllocBytes(IO);
    if (!g_io || !lock_try(3000)) { put(why, cap, "the disk reader is busy"); return -1; }
    g_budget = 3000000;
    Fs fs; RamOv* ov = nullptr; bool dirty = false;
    Part pr; memset(&pr, 0, sizeof(pr));
    pr.partno = o.partno; pr.lba = o.lba; pr.lbas = o.lbas; memcpy(pr.guid, o.guid_raw, 16);
    int r = fs_open_latest(&fs, pr, &ov, &dirty);
    if (r != 0) { unlock(); put(why, cap, "its filesystem could not be opened"); return -1; }
    int calls = 0;
    for (int pass = 0; pass < 2; pass++) {   // desktop files, then metainfo
        char* names = nullptr;
        int n = list_names(&fs, pass == 0 ? "/usr/share/applications" : "/usr/share/metainfo", &names);
        const char* p = names;
        for (int i = 0; i < n && p; i++, p += s_len(p) + 1) {
            if (!ends_with(p, pass == 0 ? ".desktop" : ".xml")) continue;
            char path[256];
            s_cpy(path, pass == 0 ? "/usr/share/applications/" : "/usr/share/metainfo/", sizeof(path)); s_cat(path, p, sizeof(path));
            uint32_t len = 0;
            char* t = read_text(&fs, path, pass == 0 ? 32768 : 131072, &len);
            if (!t) continue;
            cb(ctx, pass, p, t, len); calls++;
            KernelHeap::Free(t);
        }
        if (names) KernelHeap::Free(names);
    }
    // the package database: blocks ending on a blank line, so one record is never cut
    for (int k = 0; k < 2; k++) {
        const char* path = k == 0 ? "/lib/apk/db/installed" : "/var/lib/dpkg/status";
        Ino in;
        if (!lookup(&fs, path, &in) || !is_reg(in) || in.size == 0 || in.size > (64u << 20)) continue;
        const uint32_t CH = 192 * 1024;
        char* b = (char*)KernelHeap::Alloc(2 * CH + 16);
        if (!b) continue;
        uint32_t carry = 0; uint64_t off = 0;
        while (off < in.size || carry) {
            uint32_t want = CH; if (off + want > in.size) want = (uint32_t)(in.size - off);
            if (want && !file_read(&fs, in, off, (uint8_t*)b + carry, want)) break;
            off += want;
            uint32_t have = carry + want;
            b[have] = 0;
            uint32_t cut = have;
            if (off < in.size) {   // keep the unfinished record for the next block
                cut = 0;
                for (uint32_t q = have; q >= 2; q--) if (b[q - 1] == '\n' && b[q - 2] == '\n') { cut = q; break; }
                if (!cut) break;   // one record bigger than a block: stop
            }
            char save = b[cut]; b[cut] = 0;
            cb(ctx, 2 + k, "", b, cut); calls++;
            b[cut] = save;
            carry = have - cut;
            if (carry > CH) break;
            if (carry) memcpy(b, b + cut, carry);
            if (!want) break;
        }
        KernelHeap::Free(b);
    }
    fs_release_ov(&fs, ov);
    fs_close(&fs);
    unlock();
    return calls;
}

// end of file.
