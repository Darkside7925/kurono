//  kurono os - kernel ext4 formatter
//  See ext4_mkfs.h for the contract and the feature set.

#include "ext4_mkfs.h"

namespace {

//  crc32c (Castagnoli, reflected): same on-disk algorithm as the driver's
//  e4_crc32c (src/linux/ext4.cpp).  Kept local so the formatter has no private
//  symbol dependency on the driver.
struct MkfsCrcTable {
    uint32_t v[256];
    constexpr MkfsCrcTable() : v() {
        const uint32_t poly = 0x82F63B78u;
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int b = 0; b < 8; b++)
                c = (c >> 1) ^ (poly & (uint32_t)(-(int32_t)(c & 1)));
            v[i] = c;
        }
    }
};
constexpr MkfsCrcTable kCrc{};
constexpr uint32_t CRC_INIT = 0xFFFFFFFFu;

uint32_t crc32c(uint32_t crc, const void* buf, uint32_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    for (uint32_t i = 0; i < len; i++)
        crc = (crc >> 8) ^ kCrc.v[(crc ^ p[i]) & 0xFFu];
    return crc;
}

inline void put_le16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
inline void put_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
inline void put_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

//  Feature bits we emit.  has_journal(compat 0x4) is added only when a journal
//  is requested; the rest are the driver's write-safe set (ext4.cpp:2027).
constexpr uint32_t F_COMPAT_BASE   = 0x0008u /*ext_attr*/ | 0x0020u /*dir_index*/;
constexpr uint32_t F_COMPAT_JOURNAL = 0x0004u /*has_journal*/;
constexpr uint32_t F_INCOMPAT      = 0x0002u /*filetype*/ | 0x0040u /*extents*/ |
                                     0x0080u /*64bit*/    | 0x0200u /*flex_bg*/;
constexpr uint32_t F_RO_COMPAT     = 0x0001u /*sparse_super*/ | 0x0002u /*large_file*/ |
                                     0x0008u /*huge_file*/    | 0x0020u /*dir_nlink*/  |
                                     0x0040u /*extra_isize*/  | 0x0400u /*metadata_csum*/;

constexpr uint32_t BG_INODE_UNINIT = 0x0001u;
constexpr uint32_t BG_BLOCK_UNINIT = 0x0002u;
constexpr uint32_t BG_ITABLE_ZEROED = 0x0004u;

constexpr uint32_t INODE_SIZE = 256;
constexpr uint32_t DESC_SIZE  = 64;
constexpr uint32_t EXTRA_ISIZE = 32;
constexpr uint32_t FLEX_GROUPS = 16;
constexpr uint32_t LOG_FLEX_GROUPS = 4;

//  scratch blocks: Format is a single-threaded, one-shot operation (install or
//  boot hook), so file-scope buffers keep 12 KiB off the kernel stack.
uint8_t g_bblk[4096];   // one group's block bitmap
uint8_t g_iblk[4096];   // one group's inode bitmap
uint8_t g_blk[4096];    // one 4 KiB block image (gdt block, superblock, dir)

struct Geo;

struct Geo {
    uint64_t bytes;          // volume bytes the caller asked for
    uint32_t bs;             // block size (2048/4096)
    uint64_t total_blocks;   // fs blocks (may be slightly below bytes/bs)
    uint32_t bpg;            // blocks per group (8*bs)
    uint32_t groups;
    uint32_t ipg;            // inodes per group (multiple of 16)
    uint32_t itable_blocks;  // per-group inode-table blocks
    uint32_t gdt_blocks;     // group-descriptor-table blocks
    uint32_t jblocks;        // journal blocks (0 = no journal)
    uint64_t jstart;         // journal's first physical block
    uint64_t root_block;
    uint64_t lf_block;
    uint64_t meta_end0;      // end of flex-group-0 metadata region
    uint32_t inodes_count;
};

uint32_t flex_n(const Geo& g, uint32_t f) {
    uint32_t g0 = f * FLEX_GROUPS;
    uint32_t left = g.groups - g0;
    return left > FLEX_GROUPS ? FLEX_GROUPS : left;
}

uint64_t flex_base(const Geo& g, uint32_t f) {
    if (f == 0) return (uint64_t)(1 + g.gdt_blocks);
    return (uint64_t)f * FLEX_GROUPS * g.bpg;
}

bool is_backup_group(uint32_t grp) {
    if (grp == 0) return false;
    for (uint64_t p = 1; p <= grp; p *= 3) if (p == grp) return true;
    for (uint64_t p = 1; p <= grp; p *= 5) if (p == grp) return true;
    for (uint64_t p = 1; p <= grp; p *= 7) if (p == grp) return true;
    return false;
}

//  metadata block numbers for group `grp` (flex_bg packs 16 block bitmaps,
//  16 inode bitmaps, then the per-group inode tables at the flex start).  The
//  unused slots of a partial last flex group stay free, exactly as mke2fs.
void group_meta(const Geo& g, uint32_t grp, uint64_t* bb, uint64_t* ib, uint64_t* it) {
    uint32_t f = grp / FLEX_GROUPS;
    uint32_t i = grp % FLEX_GROUPS;
    uint64_t base = flex_base(g, f);
    *bb = base + i;
    *ib = base + FLEX_GROUPS + i;
    *it = base + 2 * FLEX_GROUPS + (uint64_t)i * g.itable_blocks;
}

uint32_t group_valid_blocks(const Geo& g, uint32_t grp) {
    uint64_t g0 = (uint64_t)grp * g.bpg;
    if (g.total_blocks <= g0) return 0;
    uint64_t v = g.total_blocks - g0;
    return v > g.bpg ? g.bpg : (uint32_t)v;
}

uint32_t log_block_size(uint32_t bs) {
    if (bs == 1024) return 0;
    if (bs == 2048) return 1;
    if (bs == 4096) return 2;
    return 0;
}

//  Work out the geometry, clamping the request so the layout always fits:
//  inode tables are shrunk until the last flex group can hold its metadata,
//  and a too-tiny partial last group that would host a backup superblock is
//  dropped (the fs simply uses the full groups before it).
int compute_geo(uint64_t bytes, const Ext4MkfsOpts& o, Geo* g) {
    uint32_t bs = o.block_size ? o.block_size : 4096;
    if (bs != 2048 && bs != 4096) return -22;          // 4 KiB (2 KiB tolerated)
    if (bytes < (uint64_t)16 * 1024 * 1024) return -22;

    memset(g, 0, sizeof(*g));
    g->bytes = bytes;
    g->bs = bs;
    g->bpg = 8 * bs;
    uint64_t total = bytes / bs;
    if (total < 64) return -22;

    // groups, and drop a partial last group that cannot carry what it owes:
    // a backup superblock (if it is a backup group) or its own flex metadata
    // when it is the sole group of a flex group.  mke2fs rounds the fs down to
    // whole groups in the same situation.
    for (;;) {
        uint32_t groups = (uint32_t)((total + g->bpg - 1) / g->bpg);
        if (groups == 0) return -22;
        uint32_t gdtb = (uint32_t)(((uint64_t)groups * DESC_SIZE + bs - 1) / bs);
        uint32_t last = groups - 1;
        uint32_t valid = (uint32_t)(total - (uint64_t)last * g->bpg);
        bool too_small_backup = is_backup_group(last) && valid < 1 + gdtb;
        bool too_small_flex = ((last % FLEX_GROUPS) == 0) && valid < (2 * FLEX_GROUPS + 1);
        if (too_small_backup || too_small_flex) {
            if (groups <= 1) return -28;
            total = (uint64_t)(groups - 1) * g->bpg;
            continue;
        }
        g->groups = groups;
        g->gdt_blocks = gdtb;
        break;
    }
    g->total_blocks = total;

    // inode count: one per inode_ratio bytes, rounded so the bitmap and the
    // inode table stay clean.
    uint32_t ratio = o.inode_ratio ? o.inode_ratio : 16384;
    uint64_t target = bytes / ratio;
    uint32_t ipg = (uint32_t)((target + g->groups - 1) / g->groups);
    if (ipg < 16) ipg = 16;
    ipg = (ipg + 15u) & ~15u;
    uint32_t max_ipg = bs * 8;          // inode bitmap is one bs-byte block
    if (ipg > max_ipg) ipg = max_ipg;

    // The flex metadata region of a flex group is 32 + n*itable blocks (16+16
    // reserved bitmap slots plus the real inode tables).  Shrink ipg until
    // every flex group - including a partial last one - can hold it.
    uint32_t nf = (g->groups + FLEX_GROUPS - 1) / FLEX_GROUPS;
    uint32_t itable = (ipg * INODE_SIZE + bs - 1) / bs;
    for (;;) {
        uint32_t max_allowed = 0xFFFFFFFFu;
        bool bad = false;
        for (uint32_t f = 0; f < nf; f++) {
            uint32_t g0 = f * FLEX_GROUPS;
            uint32_t n = flex_n(*g, f);
            uint64_t base = flex_base(*g, f);
            uint64_t end = (uint64_t)(g0 + n) * g->bpg;
            if (end > g->total_blocks) end = g->total_blocks;
            if (end <= base + 32 + n) { bad = true; max_allowed = 0; break; }
            uint64_t avail = end - base;
            uint32_t lim = (uint32_t)((avail - 32) / n);
            if (lim < max_allowed) max_allowed = lim;
        }
        if (itable <= max_allowed) break;
        if (bad || max_allowed < 1) return -28;
        // itable = ceil(ipg*INODE_SIZE/bs); choose the largest ipg with
        // ceil(...) <= max_allowed, rounded down to a multiple of 16.
        uint32_t max_ipg_it = (uint32_t)(((uint64_t)max_allowed * bs) / INODE_SIZE);
        max_ipg_it &= ~15u;
        if (max_ipg_it >= ipg) return -28;   // no progress possible
        ipg = max_ipg_it;
        if (ipg < 16) return -28;
        itable = (ipg * INODE_SIZE + bs - 1) / bs;
    }
    g->ipg = ipg;
    g->itable_blocks = itable;
    g->inodes_count = ipg * g->groups;
    return 0;
}

//  Does [a,b) intersect a block range the filesystem owns?  If so, returns the
//  largest end among the intersecting ranges in *ce, so the journal search can
//  jump past it.
bool reserved_hit(const Geo& g, uint64_t a, uint64_t b, uint64_t* ce) {
    uint64_t hit = 0;
    struct { uint64_t a, b; } r[3];
    uint32_t nr = 0;
    r[nr].a = 0; r[nr].b = 1 + g.gdt_blocks; nr++;                       // primary super+GDT
    r[nr].a = g.root_block; r[nr].b = g.root_block + 2; nr++;             // root + lost+found
    // flex metadata regions
    uint32_t nf = (g.groups + FLEX_GROUPS - 1) / FLEX_GROUPS;
    for (uint32_t f = 0; f < nf; f++) {
        uint64_t base = flex_base(g, f);
        uint64_t end = base + 32 + (uint64_t)flex_n(g, f) * g.itable_blocks;
        if (a < end && b > base) { if (end > hit) hit = end; }
    }
    for (uint32_t k = 0; k < nr; k++) {
        if (a < r[k].b && b > r[k].a) { if (r[k].b > hit) hit = r[k].b; }
    }
    // backup super+GDT regions
    for (uint32_t grp = 1; grp < g.groups; grp++) {
        if (!is_backup_group(grp)) continue;
        uint64_t ba = (uint64_t)grp * g.bpg;
        uint64_t be = ba + 1 + g.gdt_blocks;
        if (a < be && b > ba) { if (be > hit) hit = be; }
    }
    if (hit) { *ce = hit; return true; }
    return false;
}

uint64_t find_journal_start(const Geo& g) {
    uint64_t cursor = g.lf_block + 1;
    for (int iter = 0; iter < 128; iter++) {
        uint64_t b = cursor + g.jblocks;
        if (b > g.total_blocks || b < cursor) return 0;
        uint64_t ce = 0;
        if (!reserved_hit(g, cursor, b, &ce)) return cursor;
        if (ce <= cursor) return 0;
        cursor = ce;
    }
    return 0;
}

//  mark [a,b) into a group's block bitmap, clamped to the group's valid blocks.
void mark_range(uint8_t* bmp, uint64_t g0, uint32_t valid,
                uint64_t a, uint64_t b, uint32_t* cnt) {
    uint64_t lim = g0 + valid;
    if (b > lim) b = lim;
    if (a < g0) a = g0;
    if (a >= b) return;
    for (uint64_t k = a; k < b; k++) {
        uint32_t i = (uint32_t)(k - g0);
        uint8_t bit = (uint8_t)(1u << (i & 7));
        if (!(bmp[i >> 3] & bit)) {
            bmp[i >> 3] |= bit;
            (*cnt)++;
        }
    }
}

//  Build group `grp`'s block bitmap into `bmp` (bs bytes) and count used
//  blocks (not counting padding beyond total_blocks).
uint32_t build_block_bitmap(const Geo& g, uint32_t grp, uint8_t* bmp) {
    memset(bmp, 0, g.bs);
    uint64_t g0 = (uint64_t)grp * g.bpg;
    uint32_t valid = group_valid_blocks(g, grp);
    uint32_t cnt = 0;

    if (grp == 0)
        mark_range(bmp, g0, valid, 0, (uint64_t)(1 + g.gdt_blocks), &cnt);

    if ((grp % FLEX_GROUPS) == 0) {
        uint32_t f = grp / FLEX_GROUPS;
        uint32_t n = flex_n(g, f);
        uint64_t base = flex_base(g, f);
        // actual inode tables (contiguous after the 16+16 bitmap slots)
        mark_range(bmp, g0, valid, base + 2 * FLEX_GROUPS,
                   base + 2 * FLEX_GROUPS + (uint64_t)n * g.itable_blocks, &cnt);
        // the n block bitmaps and n inode bitmaps actually in use
        for (uint32_t i = 0; i < n; i++) {
            mark_range(bmp, g0, valid, base + i, base + i + 1, &cnt);
            mark_range(bmp, g0, valid, base + FLEX_GROUPS + i,
                       base + FLEX_GROUPS + i + 1, &cnt);
        }
    }

    if (is_backup_group(grp))
        mark_range(bmp, g0, valid, g0, g0 + 1 + g.gdt_blocks, &cnt);

    mark_range(bmp, g0, valid, g.root_block, g.root_block + 2, &cnt);
    if (g.jblocks)
        mark_range(bmp, g0, valid, g.jstart, g.jstart + g.jblocks, &cnt);

    // padding bits past the real end of the last group must be set
    if (valid < g.bpg) {
        for (uint32_t i = valid; i < g.bpg; i++)
            bmp[i >> 3] |= (uint8_t)(1u << (i & 7));
    }
    return cnt;
}

void build_inode_bitmap(const Geo& g, uint32_t grp, uint8_t* bmp) {
    memset(bmp, 0, g.bs);
    if (grp == 0) {
        // inodes 1..11 (reserved 1..10 + lost+found 11) are in use
        uint32_t n = g.ipg < 11 ? g.ipg : 11;
        for (uint32_t i = 0; i < n; i++)
            bmp[i >> 3] |= (uint8_t)(1u << (i & 7));
    }
    // e2fsck requires the inode-bitmap padding (bits past inodes_per_group to
    // the end of the bitmap block) to be set to 1; mke2fs does the same.  ipg
    // is a multiple of 16, so ipg/8 is byte aligned.
    uint32_t used_bytes = g.ipg / 8;
    if (used_bytes < g.bs) memset(bmp + used_bytes, 0xFF, g.bs - used_bytes);
}

//  checksum helpers, matching src/linux/ext4.cpp exactly.
uint32_t gd_csum(const Ext4GroupDesc* gd, uint32_t desc_size, uint32_t seed, uint32_t grp) {
    uint8_t img[64];
    memcpy(img, gd, desc_size);
    img[0x1E] = 0; img[0x1F] = 0;
    uint32_t c = crc32c(seed, &grp, 4);
    c = crc32c(c, img, desc_size);
    return c & 0xFFFFu;
}

uint32_t bitmap_csum(uint32_t seed, const uint8_t* bmp, uint32_t bytes) {
    return crc32c(seed, bmp, bytes);
}

void inode_csum_set(uint8_t* img, uint32_t ino, uint32_t gen, uint32_t seed) {
    img[0x7C] = 0; img[0x7D] = 0;
    img[0x82] = 0; img[0x83] = 0;
    uint32_t c = crc32c(seed, &ino, 4);
    c = crc32c(c, &gen, 4);
    c = crc32c(c, img, INODE_SIZE);
    put_le16(img + 0x7C, (uint16_t)(c & 0xFFFFu));
    put_le16(img + 0x82, (uint16_t)(c >> 16));
}

void dir_csum_set(uint8_t* blk, uint32_t bs, uint32_t ino, uint32_t gen, uint32_t seed) {
    uint32_t tail = bs - 12;
    uint8_t* t = blk + tail;
    t[4] = 12; t[5] = 0;
    t[6] = 0;
    t[7] = 0xDE;   // EXT4_DIRENTRY_DIR_CSUM
    uint32_t c = crc32c(seed, &ino, 4);
    c = crc32c(c, &gen, 4);
    c = crc32c(c, blk, tail);
    put_le32(t + 8, c);
}

//  fill an inode's i_block with an extent root mapping [0,nblocks) starting at
//  `phys`; returns false if it needs more than the 4 inline entries.
bool build_extents(Ext4Inode* in, uint64_t phys, uint32_t nblocks) {
    uint8_t* ib = (uint8_t*)in->i_block;
    memset(ib, 0, 60);
    uint16_t entries = 0;
    uint32_t logical = 0, left = nblocks;
    uint64_t p = phys;
    while (left > 0 && entries < 4) {
        uint32_t chunk = left > 32768 ? 32768 : left;
        uint8_t* e = ib + 12 + (uint32_t)entries * 12;
        put_le32(e + 0, logical);
        put_le16(e + 4, (uint16_t)chunk);
        put_le16(e + 6, (uint16_t)(p >> 32));
        put_le32(e + 8, (uint32_t)p);
        logical += chunk;
        p += chunk;
        left -= chunk;
        entries++;
    }
    if (left != 0) return false;
    put_le16(ib + 0, 0xF30A);
    put_le16(ib + 2, entries);
    put_le16(ib + 4, 4);
    put_le16(ib + 6, 0);
    put_le32(ib + 8, 0);
    return true;
}

void inode_base(Ext4Inode* in, uint16_t mode, uint16_t links) {
    memset(in, 0, sizeof(*in));
    in->i_mode = mode;
    in->i_links_count = links;
    in->i_flags = EXT4_EXTENTS_FL;
    in->i_extra_isize = EXTRA_ISIZE;
}

void dirent(uint8_t* blk, uint32_t off, uint32_t ino, uint16_t rec_len,
            uint8_t ft, const char* name, uint8_t nlen) {
    put_le32(blk + off, ino);
    put_le16(blk + off + 4, rec_len);
    blk[off + 6] = nlen;
    blk[off + 7] = ft;
    memcpy(blk + off + 8, name, nlen);
}

struct Fmt {
    const Ext4DevOps* dev;
    Geo g;
    uint8_t uuid[16];
    uint32_t seed;
    int err;
    uint64_t written;
    uint64_t estimate;
    uint32_t last_pct;
    void (*prog)(uint32_t, void*);
    void* parg;
};

void prog_update(Fmt& f) {
    if (!f.prog) return;
    uint32_t pct = f.estimate ? (uint32_t)((f.written * 100) / f.estimate) : 0;
    if (pct > 99) pct = 99;
    if (pct != f.last_pct) {
        f.last_pct = pct;
        f.prog(pct, f.parg);
    }
}

//  Every device write goes through here and is range-checked against the
//  caller's partition: a write at any byte outside
//  [dev.part_offset, dev.part_offset + bytes) is refused.
bool W(Fmt& f, uint64_t off, uint32_t len, const void* buf) {
    if (!f.dev->write) { f.err = -30; return false; }
    if (off > f.g.bytes || (uint64_t)len > f.g.bytes - off) {
        f.err = -22;
        return false;
    }
    int r = f.dev->write(f.dev->part_offset + off, len, buf, f.dev->ctx);
    if (r != 0) { f.err = (r < 0) ? r : -5; return false; }
    f.written += len;
    prog_update(f);
    return true;
}

uint64_t count_backups(uint32_t groups) {
    uint64_t n = 0;
    for (uint32_t g = 1; g < groups; g++) if (is_backup_group(g)) n++;
    return n;
}

int compute_journal(const Ext4MkfsOpts& o, Geo* g) {
    g->jblocks = 0;
    g->jstart = 0;
    if (!o.journal) return 0;
    uint64_t desired;
    if (o.journal_blocks) {
        desired = o.journal_blocks;
    } else if (g->bytes < (uint64_t)128 * 1024 * 1024 * 1024) {
        desired = (uint64_t)64 * 1024 * 1024 / g->bs;    // 64 MiB under 128 GiB
    } else {
        desired = (uint64_t)256 * 1024 * 1024 / g->bs;   // 256 MiB at/above (cap 1 GiB)
    }
    uint64_t cap = g->total_blocks / 4;
    if (desired > cap) desired = cap;
    if (desired > 4ull * 32768) desired = 4ull * 32768;   // inline extent root capacity
    if (desired < 8) return -28;
    g->jblocks = (uint32_t)desired;
    g->jstart = find_journal_start(*g);
    if (g->jstart == 0) { g->jblocks = 0; return -28; }
    return 0;
}

void gen_uuid(const Ext4MkfsOpts& o, uint64_t bytes, uint8_t out[16]) {
    bool z = true;
    for (int i = 0; i < 16; i++) if (o.uuid[i]) { z = false; break; }
    if (!z) { memcpy(out, o.uuid, 16); return; }
    static uint32_t ctr = 0;
    uint32_t h = 0x9E3779B9u ^ (uint32_t)bytes ^ (uint32_t)(bytes >> 32) ^ (++ctr * 2654435761u);
    for (int i = 0; i < 16; i++) {
        h = h * 1664525u + 1013904223u;
        out[i] = (uint8_t)(h >> 24);
    }
    out[6] = (uint8_t)((out[6] & 0x0F) | 0x40);   // version 4
    out[8] = (uint8_t)((out[8] & 0x3F) | 0x80);   // RFC 4122 variant
}

}  // namespace

namespace Ext4Mkfs {

int Format(const Ext4DevOps& dev, uint64_t bytes, const Ext4MkfsOpts& o,
           void (*progress)(uint32_t pct, void* a), void* a) {
    if (!dev.write) return -30;

    Fmt f;
    memset(&f, 0, sizeof(f));
    f.dev = &dev;
    f.prog = progress;
    f.parg = a;
    f.err = 0;

    int rc = compute_geo(bytes, o, &f.g);
    if (rc) return rc;
    Geo& g = f.g;
    gen_uuid(o, bytes, f.uuid);
    f.seed = crc32c(CRC_INIT, f.uuid, 16);

    // layout: root + lost+found sit right after flex group 0's metadata, then
    // the journal is placed in the first free contiguous run large enough.
    uint32_t n0 = flex_n(g, 0);
    g.meta_end0 = flex_base(g, 0) + 32 + (uint64_t)n0 * g.itable_blocks;
    g.root_block = g.meta_end0;
    g.lf_block = g.root_block + 1;
    if (g.root_block + 2 > g.total_blocks) return -28;
    rc = compute_journal(o, &g);
    if (rc) return rc;

    f.estimate = (uint64_t)g.gdt_blocks * g.bs
               + count_backups(g.groups) * (1 + (uint64_t)g.gdt_blocks) * g.bs
               + (uint64_t)g.groups * g.bs * 2
               + (uint64_t)g.itable_blocks * g.bs
               + 2 * g.bs
               + (g.jblocks ? g.bs : 0)
               + g.bs;
    if (f.prog) { f.last_pct = 0; f.prog(0, f.parg); }

    // pass 1: bitmaps for every group; write block bitmaps that are
    // initialized and every inode bitmap (zeroed for uninit groups so our
    // driver's raw read sees all-free even before it learns INODE_UNINIT).
    uint64_t free_blocks_total = 0, free_inodes_total = 0;
    for (uint32_t grp = 0; grp < g.groups; grp++) {
        uint32_t used = build_block_bitmap(g, grp, g_bblk);
        uint32_t valid = group_valid_blocks(g, grp);
        bool blk_uninit = (used == 0 && grp != g.groups - 1);
        uint64_t bb, ib, it;
        group_meta(g, grp, &bb, &ib, &it);
        if (!blk_uninit) {
            if (!W(f, bb * g.bs, g.bs, g_bblk)) return f.err;
        }
        build_inode_bitmap(g, grp, g_iblk);
        if (!W(f, ib * g.bs, g.bs, g_iblk)) return f.err;
        free_blocks_total += (valid - used);
        free_inodes_total += (grp == 0) ? (g.ipg - 11) : g.ipg;
    }

    // group 0's inode table: zeroed, then the special inodes.
    uint64_t bb0, ib0, it0;
    group_meta(g, 0, &bb0, &ib0, &it0);

    // build the three live inodes into 256-byte images
    uint8_t img_root[INODE_SIZE], img_lf[INODE_SIZE], img_journal[INODE_SIZE];
    Ext4Inode in;

    // root dir (inode 2): 3 links (itself + lost+found's "..")
    inode_base(&in, (uint16_t)(EXT4_S_IFDIR | 0755), 3);
    in.i_size_lo = g.bs;
    in.i_blocks_lo = g.bs / 512;
    build_extents(&in, g.root_block, 1);
    memset(img_root, 0, sizeof(img_root));
    memcpy(img_root, &in, sizeof(Ext4Inode));
    inode_csum_set(img_root, 2, 0, f.seed);

    // lost+found (inode 11)
    inode_base(&in, (uint16_t)(EXT4_S_IFDIR | 0700), 2);
    in.i_size_lo = g.bs;
    in.i_blocks_lo = g.bs / 512;
    build_extents(&in, g.lf_block, 1);
    memset(img_lf, 0, sizeof(img_lf));
    memcpy(img_lf, &in, sizeof(Ext4Inode));
    inode_csum_set(img_lf, 11, 0, f.seed);

    // journal (inode 8)
    memset(img_journal, 0, sizeof(img_journal));
    if (g.jblocks) {
        inode_base(&in, (uint16_t)(EXT4_S_IFREG | 0600), 1);
        in.i_size_lo = (uint32_t)((uint64_t)g.jblocks * g.bs);
        in.i_size_high = (uint32_t)(((uint64_t)g.jblocks * g.bs) >> 32);
        in.i_blocks_lo = (uint32_t)((uint64_t)g.jblocks * (g.bs / 512));
        if (!build_extents(&in, g.jstart, g.jblocks)) return -28;
        memcpy(img_journal, &in, sizeof(Ext4Inode));
        inode_csum_set(img_journal, 8, 0, f.seed);
    }

    // table block 0 holds inodes 1..16 (bs/inode_size == 16)
    memset(g_blk, 0, g.bs);
    memcpy(g_blk + (2u - 1u) * INODE_SIZE, img_root, INODE_SIZE);
    if (g.jblocks)
        memcpy(g_blk + (8u - 1u) * INODE_SIZE, img_journal, INODE_SIZE);
    memcpy(g_blk + (11u - 1u) * INODE_SIZE, img_lf, INODE_SIZE);
    if (!W(f, it0 * g.bs, g.bs, g_blk)) return f.err;
    memset(g_blk, 0, g.bs);
    for (uint32_t k = 1; k < g.itable_blocks; k++) {
        if (!W(f, (it0 + k) * g.bs, g.bs, g_blk)) return f.err;
    }

    // root and lost+found directory blocks
    memset(g_blk, 0, g.bs);
    dirent(g_blk, 0, 2, 12, 2, ".", 1);
    dirent(g_blk, 12, 2, 12, 2, "..", 2);
    dirent(g_blk, 24, 11, (uint16_t)(g.bs - 12 - 24), 2, "lost+found", 10);
    dir_csum_set(g_blk, g.bs, 2, 0, f.seed);
    if (!W(f, g.root_block * g.bs, g.bs, g_blk)) return f.err;

    memset(g_blk, 0, g.bs);
    dirent(g_blk, 0, 11, 12, 2, ".", 1);
    dirent(g_blk, 12, 2, (uint16_t)(g.bs - 12 - 12), 2, "..", 2);
    dir_csum_set(g_blk, g.bs, 11, 0, f.seed);
    if (!W(f, g.lf_block * g.bs, g.bs, g_blk)) return f.err;

    // jbd2 journal superblock (V2, no checksum feature)
    if (g.jblocks) {
        memset(g_blk, 0, g.bs);
        put_be32(g_blk + 0, 0xc03b3998u);   // magic
        put_be32(g_blk + 4, 4);             // blocktype = SUPERBLOCK_V2
        put_be32(g_blk + 8, 0);             // h_sequence
        put_be32(g_blk + 12, g.bs);         // s_blocksize
        put_be32(g_blk + 16, g.jblocks);    // s_maxlen
        put_be32(g_blk + 20, 1);            // s_first
        put_be32(g_blk + 24, 1);            // s_sequence
        put_be32(g_blk + 28, 0);            // s_start = 0 (empty log)
        memcpy(g_blk + 48, f.uuid, 16);     // s_uuid
        if (!W(f, g.jstart * g.bs, g.bs, g_blk)) return f.err;
    }

    // group descriptors (GDT) + their backup copies
    uint32_t descs_per_block = g.bs / DESC_SIZE;
    uint32_t gdt_idx = 0;
    memset(g_blk, 0, g.bs);
    for (uint32_t grp = 0; grp < g.groups; grp++) {
        uint32_t used = build_block_bitmap(g, grp, g_bblk);
        uint32_t valid = group_valid_blocks(g, grp);
        bool blk_uninit = (used == 0 && grp != g.groups - 1);
        build_inode_bitmap(g, grp, g_iblk);

        Ext4GroupDesc gd;
        memset(&gd, 0, sizeof(gd));
        uint64_t bb, ib, it;
        group_meta(g, grp, &bb, &ib, &it);
        gd.bg_block_bitmap_lo = (uint32_t)bb;
        gd.bg_block_bitmap_hi = (uint32_t)(bb >> 32);
        gd.bg_inode_bitmap_lo = (uint32_t)ib;
        gd.bg_inode_bitmap_hi = (uint32_t)(ib >> 32);
        gd.bg_inode_table_lo = (uint32_t)it;
        gd.bg_inode_table_hi = (uint32_t)(it >> 32);
        uint32_t freeb = valid - used;
        uint32_t freei = (grp == 0) ? (g.ipg - 11) : g.ipg;
        gd.bg_free_blocks_count_lo = (uint16_t)(freeb & 0xFFFF);
        gd.bg_free_blocks_count_hi = (uint16_t)(freeb >> 16);
        gd.bg_free_inodes_count_lo = (uint16_t)(freei & 0xFFFF);
        gd.bg_free_inodes_count_hi = (uint16_t)(freei >> 16);
        gd.bg_used_dirs_count_lo = (grp == 0) ? 2 : 0;
        gd.bg_used_dirs_count_hi = 0;
        uint32_t itunused = (grp == 0) ? (g.ipg - 11) : g.ipg;
        gd.bg_itable_unused_lo = (uint16_t)(itunused & 0xFFFF);
        gd.bg_itable_unused_hi = (uint16_t)(itunused >> 16);
        uint16_t flags = 0;
        if (grp == 0) flags |= (uint16_t)BG_ITABLE_ZEROED;
        else flags |= (uint16_t)BG_INODE_UNINIT;
        if (blk_uninit) flags |= (uint16_t)BG_BLOCK_UNINIT;
        gd.bg_flags = flags;

        if (!blk_uninit) {
            uint32_t c = bitmap_csum(f.seed, g_bblk, g.bpg / 8);
            gd.bg_block_bitmap_csum_lo = (uint16_t)(c & 0xFFFF);
            gd.bg_block_bitmap_csum_hi = (uint16_t)(c >> 16);
        }
        if (grp == 0) {
            uint32_t c = bitmap_csum(f.seed, g_iblk, g.ipg / 8);
            gd.bg_inode_bitmap_csum_lo = (uint16_t)(c & 0xFFFF);
            gd.bg_inode_bitmap_csum_hi = (uint16_t)(c >> 16);
        }
        gd.bg_checksum = 0;
        gd.bg_checksum = (uint16_t)gd_csum(&gd, DESC_SIZE, f.seed, grp);

        uint32_t slot = grp % descs_per_block;
        if (slot == 0) memset(g_blk, 0, g.bs);
        memcpy(g_blk + slot * DESC_SIZE, &gd, DESC_SIZE);

        if (slot == descs_per_block - 1 || grp == g.groups - 1) {
            uint64_t off = (uint64_t)(1 + gdt_idx) * g.bs;
            if (!W(f, off, g.bs, g_blk)) return f.err;
            // backup GDT block for every backup group
            for (uint32_t bg = 1; bg < g.groups; bg++) {
                if (!is_backup_group(bg)) continue;
                uint64_t boff = ((uint64_t)bg * g.bpg + 1 + gdt_idx) * g.bs;
                if (!W(f, boff, g.bs, g_blk)) return f.err;
            }
            gdt_idx++;
        }
    }

    // the primary superblock
    Ext4Superblock sb;
    memset(&sb, 0, sizeof(sb));
    uint64_t rblocks = g.total_blocks / 20;
    sb.s_inodes_count = g.inodes_count;
    sb.s_blocks_count_lo = (uint32_t)g.total_blocks;
    sb.s_blocks_count_hi = (uint32_t)(g.total_blocks >> 32);
    sb.s_r_blocks_count_lo = (uint32_t)rblocks;
    sb.s_r_blocks_count_hi = (uint32_t)(rblocks >> 32);
    sb.s_free_blocks_count_lo = (uint32_t)free_blocks_total;
    sb.s_free_blocks_count_hi = (uint32_t)(free_blocks_total >> 32);
    sb.s_free_inodes_count = (uint32_t)free_inodes_total;
    sb.s_first_data_block = 0;
    sb.s_log_block_size = log_block_size(g.bs);
    sb.s_log_cluster_size = log_block_size(g.bs);
    sb.s_blocks_per_group = g.bpg;
    sb.s_clusters_per_group = g.bpg;
    sb.s_inodes_per_group = g.ipg;
    sb.s_mtime = 0;
    sb.s_wtime = 0;
    sb.s_lastcheck = 0;
    sb.s_mkfs_time = 0;
    sb.s_mnt_count = 0;
    sb.s_max_mnt_count = 0xFFFF;
    sb.s_magic = EXT4_SUPER_MAGIC;
    sb.s_state = 1;    // EXT4_VALID_FS
    sb.s_errors = 1;   // continue
    sb.s_minor_rev_level = 0;
    sb.s_checkinterval = 0;
    sb.s_creator_os = 0;
    sb.s_rev_level = 1;
    sb.s_first_ino = 11;
    sb.s_inode_size = (uint16_t)INODE_SIZE;
    sb.s_block_group_nr = 0;
    sb.s_feature_compat = F_COMPAT_BASE | (g.jblocks ? F_COMPAT_JOURNAL : 0);
    sb.s_feature_incompat = F_INCOMPAT;
    sb.s_feature_ro_compat = F_RO_COMPAT;
    memcpy(sb.s_uuid, f.uuid, 16);
    if (o.label) {
        for (uint32_t i = 0; i < 16 && o.label[i]; i++) sb.s_volume_name[i] = o.label[i];
    }
    sb.s_journal_inum = g.jblocks ? 8 : 0;
    sb.s_jnl_backup_type = g.jblocks ? 1 : 0;
    if (g.jblocks) {
        memcpy(sb.s_jnl_blocks, (const void*)in.i_block, 60);
        sb.s_jnl_blocks[15] = in.i_size_high;
        sb.s_jnl_blocks[16] = in.i_size_lo;
    }
    // hash seed: fixed, derived from the uuid so it is reproducible
    for (int i = 0; i < 4; i++) {
        uint32_t h = crc32c(CRC_INIT ^ (uint32_t)i, f.uuid, 16);
        sb.s_hash_seed[i] = h;
    }
    sb.s_def_hash_version = 1;   // half_md4
    sb.s_desc_size = (uint16_t)DESC_SIZE;
    sb.s_reserved_gdt_blocks = 0;
    sb.s_min_extra_isize = (uint16_t)EXTRA_ISIZE;
    sb.s_want_extra_isize = (uint16_t)EXTRA_ISIZE;
    sb.s_flags = 1;              // incompat feature set in use
    sb.s_log_groups_per_flex = (uint8_t)LOG_FLEX_GROUPS;
    sb.s_checksum_type = 1;      // crc32c
    sb.s_checksum = crc32c(CRC_INIT, &sb, 0x3FC);

    memset(g_blk, 0, g.bs);
    memcpy(g_blk + 1024, &sb, sizeof(sb));   // primary superblock at byte 1024
    if (!W(f, 0, g.bs, g_blk)) return f.err;

    // backup superblocks (at offset 0 of each backup group's first block)
    for (uint32_t bg = 1; bg < g.groups; bg++) {
        if (!is_backup_group(bg)) continue;
        Ext4Superblock bs_copy = sb;
        bs_copy.s_block_group_nr = (uint16_t)bg;
        bs_copy.s_checksum = crc32c(CRC_INIT, &bs_copy, 0x3FC);
        memset(g_blk, 0, g.bs);
        memcpy(g_blk, &bs_copy, sizeof(bs_copy));
        if (!W(f, (uint64_t)bg * g.bpg * g.bs, g.bs, g_blk)) return f.err;
    }

    if (f.prog && f.last_pct != 100) { f.last_pct = 100; f.prog(100, f.parg); }
    return 0;
}

int MakeLayout(const Ext4DevOps& dev) {
    if (!dev.write) return -30;
    void* fctx = dev.flush_ctx ? dev.flush_ctx : dev.ctx;
    int rc = Ext4::Mount(dev.read, dev.write, dev.ctx, dev.part_offset, dev.flush, fctx);
    if (rc != 0) return rc < 0 ? rc : -5;
    static const char* const kDirs[] = { "home", "root", "apps", "opt", "etc", "var", "srv" };
    int firsterr = 0;
    for (unsigned i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
        char path[16];
        path[0] = '/';
        uint32_t n = 0;
        while (kDirs[i][n] && n < 14) { path[1 + n] = kDirs[i][n]; n++; }
        path[1 + n] = 0;
        int r = Ext4::Mkdir(path, 0755);
        if (r != 0 && r != -17 && firsterr == 0) firsterr = r;
    }
    Ext4::Unmount();
    return firsterr;
}

}  // namespace Ext4Mkfs
