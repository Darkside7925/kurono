#include "kfs.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../drivers/serial.h"

// kfs implementation, see kfs.h. Each save formats a fresh volume and writes the user-data tree as
// real files and directories. The bump allocator hands out contiguous block runs, so a whole file goes
// to disk in one multi-page nvme command and is described by a single extent.

namespace {
    KFSReadFn  g_rd  = nullptr;
    KFSWriteFn g_wr  = nullptr;
    void*      g_ctx = nullptr;

    KFSSuper   g_sb;
    bool       g_mounted = false;

    uint8_t*   g_bitmap = nullptr;   // in-ram free-block bitmap (pmm-backed)
    uint8_t*   g_inodes = nullptr;   // in-ram inode table (pmm-backed)
    uint32_t   g_bitmap_bytes = 0;   // pmm allocation sizes for FreeBytes
    uint32_t   g_inodes_bytes = 0;
    uint32_t   g_next   = 0;         // bump hint for contiguous allocation

    KFSStats   g_stats = {};

    //  a page-aligned, physically-contiguous bounce for multi-page block i/o. one
    //  command moves at most this many blocks (matches the nvme prp-list cap of
    //  512 pages / ~2 MB); bigger files are written in successive runs.
    uint8_t*   g_bounce = nullptr;
    uint32_t   g_bounce_cap = 0;
    static const uint32_t KFS_MAX_RUN_BLOCKS = 512;
    bool g_kfs_run_reads = true;   // ReadFileAt coalesces contiguous blocks
    bool g_kfs_run_verify = false; // kurono.mmappfverify=1: re-read each run block by block and compare
    uint32_t g_kfs_run_bad = 0, g_kfs_run_checked = 0;

    uint32_t crc32(const uint8_t* p, uint32_t n) {
        uint32_t c = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1))); }
        return ~c;
    }

    //  the snapshot writer walks the same few directory blocks for every file it adds:
    //  a small write-through cache for single block i/o, only there while one is open.
    const uint32_t CACHE_N = 128;
    uint8_t*  g_cache = nullptr;
    uint32_t  g_cache_tag[CACHE_N];
    void cache_open()  { if (!g_cache) g_cache = (uint8_t*)PMM::AllocBytes(CACHE_N * KFS_BLOCK_SIZE); for (uint32_t i = 0; i < CACHE_N; i++) g_cache_tag[i] = 0; }
    void cache_close() { if (g_cache) PMM::FreeBytes(g_cache, CACHE_N * KFS_BLOCK_SIZE); g_cache = nullptr; }

    bool rd_block(uint64_t b, uint32_t n, void* buf) {
        if (!g_rd) return false;
        if (!g_cache || n != 1 || b == 0) return g_rd(b, n, buf, g_ctx);
        uint32_t s = (uint32_t)(b % CACHE_N);
        uint8_t* line = g_cache + (uint64_t)s * KFS_BLOCK_SIZE;
        if (g_cache_tag[s] != (uint32_t)b) {
            g_cache_tag[s] = 0;
            if (!g_rd(b, 1, line, g_ctx)) return false;
            g_cache_tag[s] = (uint32_t)b;
        }
        for (uint32_t i = 0; i < KFS_BLOCK_SIZE / 8; i++) ((uint64_t*)buf)[i] = ((uint64_t*)line)[i];
        return true;
    }
    bool wr_block(uint64_t b, uint32_t n, const void* buf) {
        if (!g_wr) return false;
        if (g_cache) {
            if (n == 1 && b != 0) {
                uint32_t s = (uint32_t)(b % CACHE_N);
                uint8_t* line = g_cache + (uint64_t)s * KFS_BLOCK_SIZE;
                for (uint32_t i = 0; i < KFS_BLOCK_SIZE / 8; i++) ((uint64_t*)line)[i] = ((const uint64_t*)buf)[i];
                g_cache_tag[s] = (uint32_t)b;
            } else {
                for (uint32_t i = 0; i < CACHE_N; i++)
                    if (g_cache_tag[i] >= b && g_cache_tag[i] < b + n) g_cache_tag[i] = 0;
            }
        }
        return g_wr(b, n, buf, g_ctx);
    }

    KFSInode* inode_ptr(uint32_t ino) {
        if (ino == 0 || ino >= g_sb.inode_count || !g_inodes) return nullptr;
        return (KFSInode*)(g_inodes + (uint64_t)ino * KFS_INODE_SIZE);
    }

    void bit_set(uint32_t b) { if (g_bitmap) g_bitmap[b >> 3] |= (uint8_t)(1u << (b & 7)); }
    bool bit_get(uint32_t b) { return g_bitmap && ((g_bitmap[b >> 3] >> (b & 7)) & 1u); }

    // this bump-allocates contiguous blocks and falls back to a first-fit bitmap scan
    // when the bump space runs out. bump never reuses free space.
    bool           g_cow = false;
    bool           g_nospace = false;
    const uint8_t* g_avoid = nullptr;
    uint32_t       g_avoid_blocks = 0;
    uint32_t       g_ino_hint = 2;
    uint32_t       g_last_ino = 0;
    // an edited snapshot (BeginEdit)
    uint32_t       g_room = 0;          // blocks free in both snapshots
    uint32_t       g_keep = 0;          // of those, only for small files, folders and the tables
    uint32_t       g_bm_run = 0, g_in_run = 0, g_in_len = 0;   // where the tables go, taken at the start
    uint32_t       g_serial_top = 1;    // never given out twice, also not after a save that failed
    uint32_t cow_find(uint32_t n, uint32_t from, uint32_t to) {
        uint32_t run = 0, s = 0;
        for (uint32_t b = from; b < to; b++) {
            uint8_t m = g_bitmap[b >> 3];
            if (b < g_avoid_blocks) m |= g_avoid[b >> 3];
            if ((b & 7) == 0 && m == 0xFF) { run = 0; b += 7; continue; }
            if ((m >> (b & 7)) & 1u) { run = 0; continue; }
            if (run == 0) s = b;
            if (++run == n) return s;
        }
        return 0;
    }
    uint32_t cow_alloc(uint32_t n) {
        if (n > g_sb.free_blocks) return 0;
        uint32_t s = cow_find(n, g_next, g_sb.total_blocks);
        if (!s) s = cow_find(n, 1, g_sb.total_blocks);
        if (!s) return 0;
        for (uint32_t i = 0; i < n; i++) bit_set(s + i);
        g_sb.free_blocks -= n;
        g_room -= n < g_room ? n : g_room;
        g_next = s + n;
        return s;
    }

    uint32_t alloc_run(uint32_t n) {
        if (n == 0) return 0;
        if (g_cow) return cow_alloc(n);
        if (g_next < g_sb.data_start) g_next = g_sb.data_start;
        if ((uint64_t)g_next + n <= g_sb.total_blocks) {
            uint32_t start = g_next;
            for (uint32_t i = 0; i < n; i++) bit_set(start + i);
            g_next += n;
            g_sb.free_blocks -= n;
            return start;
        }
        // first-fit bitmap scan for a free run of n. safe because every alloc
        // path maintains the bitmap (bit_set above) and Mount loads it from
        // disk, so a clear bit really is free space.
        uint32_t run = 0, s = 0;
        for (uint32_t b = g_sb.data_start; b < g_sb.total_blocks; b++) {
            if (bit_get(b)) { run = 0; continue; }
            if (run == 0) s = b;
            if (++run == n) {
                for (uint32_t i = 0; i < n; i++) bit_set(s + i);
                g_sb.free_blocks -= n;
                return s;
            }
        }
        return 0;
    }
    uint32_t alloc_block() { return alloc_run(1); }

    //  ensure the bounce buffer holds at least `bytes`.
    bool ensure_bounce(uint32_t bytes) {
        if (g_bounce && g_bounce_cap >= bytes) return true;
        if (g_bounce) PMM::FreeBytes(g_bounce, g_bounce_cap);
        uint32_t cap = (bytes + KFS_BLOCK_SIZE - 1) & ~(KFS_BLOCK_SIZE - 1);
        g_bounce = (uint8_t*)PMM::AllocBytes(cap);
        g_bounce_cap = g_bounce ? cap : 0;
        return g_bounce != nullptr;
    }

    // extent helpers
    //  append one extent {start,len} to an inode, auto-merging with the previous
    //  extent if it is physically adjacent (so the snapshot writer's contiguous
    //  runs collapse to a single extent). spills to an overflow-block chain when
    //  the inline slots fill, so the extent list is unbounded.
    bool ext_append(KFSInode* n, uint32_t start, uint32_t len) {
        if (len == 0) return true;
        // try to merge with the last extent (inline or last overflow).
        if (n->ext_count > 0) {
            if (n->ext_count <= KFS_INLINE_EXTENTS) {
                KFSExtent* last = &n->extent[n->ext_count - 1];
                if (last->start + last->len == start) { last->len += len; n->blocks += len; return true; }
            } else if (n->ext_overflow) {
                uint8_t blk[KFS_BLOCK_SIZE];
                uint32_t cur = n->ext_overflow;
                while (cur) {
                    if (!rd_block(cur, 1, blk)) return false;
                    KFSExtOverflow* o = (KFSExtOverflow*)blk;
                    if (o->next == 0) {
                        if (o->count > 0) {
                            KFSExtent* last = &o->ext[o->count - 1];
                            if (last->start + last->len == start) {
                                last->len += len; n->blocks += len;
                                return wr_block(cur, 1, blk);
                            }
                        }
                        break;
                    }
                    cur = o->next;
                }
            }
        }
        // store inline while there is room.
        if (n->ext_count < KFS_INLINE_EXTENTS) {
            n->extent[n->ext_count].start = start;
            n->extent[n->ext_count].len   = len;
            n->ext_count++; n->blocks += len; g_stats.extents_used++;
            return true;
        }
        // spill to an overflow block: walk to the last block with room, else add.
        uint8_t blk[KFS_BLOCK_SIZE];
        uint32_t cur = n->ext_overflow, last_blk = 0;
        while (cur) {
            if (!rd_block(cur, 1, blk)) return false;
            KFSExtOverflow* o = (KFSExtOverflow*)blk;
            last_blk = cur;
            if (o->count < KFS_EXT_PER_OVF) {
                o->ext[o->count].start = start; o->ext[o->count].len = len;
                o->count++;
                if (!wr_block(cur, 1, blk)) return false;
                n->ext_count++; n->blocks += len; g_stats.extents_used++;
                return true;
            }
            cur = o->next;
        }
        // allocate a new overflow block.
        uint32_t nb = alloc_block();
        if (!nb) { g_nospace = true; return false; }
        for (uint32_t k = 0; k < KFS_BLOCK_SIZE; k++) blk[k] = 0;
        KFSExtOverflow* o = (KFSExtOverflow*)blk;
        o->next = 0; o->count = 1; o->ext[0].start = start; o->ext[0].len = len;
        if (!wr_block(nb, 1, blk)) return false;
        if (last_blk == 0) {
            n->ext_overflow = nb;
        } else {
            // patch the previous tail's next pointer.
            uint8_t pblk[KFS_BLOCK_SIZE];
            if (!rd_block(last_blk, 1, pblk)) return false;
            ((KFSExtOverflow*)pblk)->next = nb;
            if (!wr_block(last_blk, 1, pblk)) return false;
        }
        n->ext_count++; n->blocks += len; g_stats.extents_used++;
        return true;
    }

    // resolves the i-th logical data block of an inode to its physical block by walking the
    // extents. This is linear in the extent count, which is about 1 for a contiguous file.
    uint32_t logical_to_phys(KFSInode* n, uint32_t lblk) {
        uint32_t base = 0;
        uint32_t inline_n = n->ext_count < KFS_INLINE_EXTENTS ? n->ext_count : KFS_INLINE_EXTENTS;
        for (uint32_t i = 0; i < inline_n; i++) {
            if (lblk < base + n->extent[i].len) return n->extent[i].start + (lblk - base);
            base += n->extent[i].len;
        }
        uint8_t blk[KFS_BLOCK_SIZE];
        uint32_t cur = (n->ext_count > KFS_INLINE_EXTENTS) ? n->ext_overflow : 0;
        while (cur) {
            if (!rd_block(cur, 1, blk)) return 0;
            KFSExtOverflow* o = (KFSExtOverflow*)blk;
            for (uint32_t i = 0; i < o->count; i++) {
                if (lblk < base + o->ext[i].len) return o->ext[i].start + (lblk - base);
                base += o->ext[i].len;
            }
            cur = o->next;
        }
        return 0;
    }

    //  path helpers - split into components, no allocation.
    bool comp_eq(const char* a, const char* b, int blen) {
        for (int i = 0; i < blen; i++) if (a[i] != b[i]) return false;
        return a[blen] == 0;
    }

    // directory machinery (extent-backed, unbounded entries)
    //  the directory's data is a run of dir-entry blocks described by the inode's
    //  extents (64 entries/block). lookup/add/list walk those blocks.
    const uint32_t DIRENTS = KFS_BLOCK_SIZE / (uint32_t)sizeof(KFSDirEnt);
    const int      ENT_NAME = KFS_NAME_MAX + 1;   // 56 name bytes per slot
    //  slots an entry with this name takes: one, or more for a long name.
    uint32_t ent_slots(int nlen) { return nlen <= KFS_NAME_MAX ? 1u : (uint32_t)((nlen + ENT_NAME - 1) / ENT_NAME); }
    //  the name of entry j of a directory block, long ones put back together. returns
    //  its length, 0 when the entry is damaged.
    int ent_name(const KFSDirEnt* e, uint32_t j, char* out) {
        int nlen = e[j].name_len;
        if (nlen <= 0 || nlen > KFS_LONG_NAME) return 0;
        uint32_t slots = ent_slots(nlen);
        if (j + slots > DIRENTS) return 0;
        for (uint32_t s = 1; s < slots; s++) if (e[j + s].inode != KFS_DIRENT_CONT) return 0;
        for (int k = 0; k < nlen; k++) out[k] = e[j + (uint32_t)(k / ENT_NAME)].name[k % ENT_NAME];
        out[nlen] = 0;
        return nlen;
    }
    void ent_put(KFSDirEnt* e, uint32_t j, const char* name, int nlen, uint32_t child, KFSType t) {
        uint32_t slots = ent_slots(nlen);
        for (uint32_t s = 0; s < slots; s++) {
            KFSDirEnt* d = &e[j + s];
            for (uint32_t k = 0; k < sizeof(KFSDirEnt); k++) ((uint8_t*)d)[k] = 0;
            d->inode = s ? KFS_DIRENT_CONT : child;
        }
        e[j].name_len = (uint16_t)nlen; e[j].type = (uint16_t)t;
        for (int k = 0; k < nlen; k++) e[j + (uint32_t)(k / ENT_NAME)].name[k % ENT_NAME] = name[k];
    }

    uint32_t dir_lookup(KFSInode* dir, const char* name, int nlen) {
        if (!dir || dir->type != KFS_DIR) return 0;
        uint8_t blk[KFS_BLOCK_SIZE];
        uint32_t nblocks = (uint32_t)((dir->size + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        for (uint32_t i = 0; i < nblocks; i++) {
            uint32_t pb = logical_to_phys(dir, i);
            if (!pb) continue;
            if (!rd_block(pb, 1, blk)) return 0;
            KFSDirEnt* e = (KFSDirEnt*)blk;
            for (uint32_t j = 0; j < KFS_BLOCK_SIZE / sizeof(KFSDirEnt); j++) {
                if (!e[j].inode || e[j].inode == KFS_DIRENT_CONT || e[j].name_len != (uint16_t)nlen) continue;
                if (nlen <= KFS_NAME_MAX) {
                    if (comp_eq(e[j].name, name, nlen)) return e[j].inode;
                    continue;
                }
                char full[KFS_LONG_NAME + 1];
                if (ent_name(e, j, full) != nlen) continue;
                int k = 0;
                while (k < nlen && full[k] == name[k]) k++;
                if (k == nlen) return e[j].inode;
            }
        }
        return 0;
    }

    //  add (name -> child) to directory `dir`, growing it a block at a time. no
    //  cap on entries - growth chains extents like a file.
    bool dir_add(KFSInode* dir, const char* name, int nlen, uint32_t child, KFSType t) {
        if (!dir || nlen <= 0 || nlen > KFS_LONG_NAME) return false;
        uint8_t blk[KFS_BLOCK_SIZE];
        uint32_t per = KFS_BLOCK_SIZE / sizeof(KFSDirEnt);
        uint32_t nblocks = (uint32_t)((dir->size + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        uint32_t need = ent_slots(nlen);
        // try to reuse a free slot in an existing block.
        for (uint32_t i = 0; i < nblocks; i++) {
            uint32_t pb = logical_to_phys(dir, i);
            if (!pb) continue;
            if (!rd_block(pb, 1, blk)) return false;
            KFSDirEnt* e = (KFSDirEnt*)blk;
            for (uint32_t j = 0; j + need <= per; j++) {
                uint32_t f = 0;
                while (f < need && !e[j + f].inode) f++;
                if (f == need) {
                    ent_put(e, j, name, nlen, child, t);
                    return wr_block(pb, 1, blk);
                }
                j += f;
            }
        }
        // grow: allocate a fresh dir block and record it as an extent.
        uint32_t nb = alloc_block();
        if (!nb) { g_nospace = true; return false; }
        for (uint32_t k = 0; k < KFS_BLOCK_SIZE; k++) blk[k] = 0;
        KFSDirEnt* e = (KFSDirEnt*)blk;
        ent_put(e, 0, name, nlen, child, t);
        if (!wr_block(nb, 1, blk)) return false;
        if (!ext_append(dir, nb, 1)) return false;
        dir->size = (uint64_t)(nblocks + 1) * KFS_BLOCK_SIZE;
        return true;
    }

    //  resolve an absolute path to its inode number; 0 if any component is
    //  missing.
    uint32_t resolve(const char* path) {
        if (!path || path[0] != '/') return 0;
        uint32_t cur = KFS_ROOT_INODE;
        const char* p = path + 1;
        while (*p) {
            const char* s = p;
            while (*p && *p != '/') p++;
            int nlen = (int)(p - s);
            if (nlen > 0) {
                KFSInode* d = inode_ptr(cur);
                cur = dir_lookup(d, s, nlen);
                if (!cur) return 0;
            }
            while (*p == '/') p++;
        }
        return cur;
    }

    //  allocate + initialize a fresh inode of `type`; returns its number or 0.
    uint32_t new_inode(KFSType type, uint16_t mode) {
        // inodes are never freed on a mounted volume, so the search goes on from the last one
        for (uint32_t i = g_ino_hint; i < g_sb.inode_count; i++) {
            KFSInode* n = inode_ptr(i);
            if (n && n->type == KFS_FREE) {
                for (uint32_t k = 0; k < KFS_INODE_SIZE; k++) ((uint8_t*)n)[k] = 0;
                n->type = type; n->mode = mode; n->nlink = (type == KFS_DIR) ? 2 : 1;
                g_ino_hint = i + 1; g_last_ino = i;
                return i;
            }
        }
        g_nospace = true;
        return 0;
    }

    //  make `path` a directory (creating parents); returns its inode or 0.
    uint32_t mkdirs_ino(const char* path) {
        if (!path || path[0] != '/') return 0;
        uint32_t cur = KFS_ROOT_INODE;
        const char* p = path + 1;
        while (*p) {
            const char* s = p;
            while (*p && *p != '/') p++;
            int nlen = (int)(p - s);
            if (nlen > 0) {
                KFSInode* d = inode_ptr(cur);
                uint32_t child = dir_lookup(d, s, nlen);
                if (!child) {
                    child = new_inode(KFS_DIR, 0755);
                    if (!child) return 0;
                    if (!dir_add(d, s, nlen, child, KFS_DIR)) return 0;
                    g_stats.dirs_made++;
                }
                cur = child;
            }
            while (*p == '/') p++;
        }
        return cur;
    }

    //  split "/a/b/c" -> parent inode of "c" + the leaf name. parent_path is a
    //  4096-byte buffer (linux PATH_MAX) so deep canonical paths fit; it is on
    //  the heap because the recursion makes a 4 KB stack buffer here unsafe.
    bool split_parent(const char* path, uint32_t* parent, const char** leaf, int* leaf_len, bool make) {
        if (!path || path[0] != '/') return false;
        const char* last = path + 1;
        const char* p = path + 1;
        const char* lstart = path + 1;
        while (*p) {
            if (*p == '/') { if (p[1]) lstart = p + 1; }
            p++;
        }
        last = lstart;
        int llen = 0; while (last[llen] && last[llen] != '/') llen++;
        if (llen == 0) return false;
        int plen = (int)(last - path);
        if (plen <= 1) { *parent = KFS_ROOT_INODE; }
        else {
            char* parent_path = (char*)KernelHeap::Alloc(4096);
            if (!parent_path) return false;
            if (plen >= 4096) { KernelHeap::Free(parent_path); return false; }
            for (int i = 0; i < plen; i++) parent_path[i] = path[i];
            parent_path[plen] = 0;
            *parent = make ? mkdirs_ino(parent_path) : resolve(parent_path);
            KernelHeap::Free(parent_path);
            if (!*parent) return false;
        }
        *leaf = last; *leaf_len = llen;
        return true;
    }

    //  read file inode `n` into buf (up to max). returns bytes or -1. reads each
    //  contiguous physical run through the page-aligned bounce (one multi-page
    //  command per ≤2 MB chunk). inline files copy straight out of the inode.
    int64_t read_file(KFSInode* n, void* buf, uint64_t max) {
        if (!n || (n->type != KFS_FILE && n->type != KFS_SYMLINK)) return -1;
        uint64_t len = n->size; if (len > max) len = max;
        if (len == 0) return 0;
        uint8_t* out = (uint8_t*)buf;
        if (n->flags & KFS_FLAG_INLINE) {
            if (n->size > KFS_INLINE_MAX) return -1;   // corrupt inode: size is from disk
            for (uint64_t i = 0; i < len; i++) out[i] = n->inline_data[i];
            return (int64_t)len;
        }
        uint64_t done = 0;
        uint32_t lblk = 0;
        uint32_t total_blocks = (uint32_t)((n->size + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        while (done < len && lblk < total_blocks) {
            // find the longest contiguous physical run starting at lblk.
            uint32_t pstart = logical_to_phys(n, lblk);
            if (!pstart) return -1;
            uint32_t run = 1;
            while (lblk + run < total_blocks && run < KFS_MAX_RUN_BLOCKS) {
                if (logical_to_phys(n, lblk + run) == pstart + run) run++;
                else break;
            }
            uint32_t run_bytes = run * KFS_BLOCK_SIZE;
            if (!ensure_bounce(run_bytes)) return -1;
            if (!rd_block(pstart, run, g_bounce)) return -1;
            uint64_t copy = len - done; if (copy > run_bytes) copy = run_bytes;
            for (uint64_t i = 0; i < copy; i++) out[done + i] = g_bounce[i];
            done += copy; lblk += run;
        }
        return (int64_t)done;
    }

    //  common writer for files + symlinks: store small payloads inline, large ones
    //  as one (or a few) extents.
    bool write_payload(KFSInode* f, const void* data, uint64_t len, KFSType t) {
        f->type = t;
        // stamp size LAST: stamping it up-front meant any failure below left a
        // ZOMBIE inode (size > 0 with no covering extents) - FileSize() then
        // reports the full size forever while ReadFile() returns -1 (the
        // firefox cursor "short read got=-1" restore failures).
        f->size = 0;
        f->flags = 0; f->ext_count = 0; f->ext_overflow = 0; f->blocks = 0;
        if (len == 0) return true;

        // tiny payload -> store inline, no data block.
        if (len <= KFS_INLINE_MAX) {
            const uint8_t* src = (const uint8_t*)data;
            for (uint64_t i = 0; i < len; i++) f->inline_data[i] = src[i];
            for (uint64_t i = len; i < KFS_INLINE_MAX; i++) f->inline_data[i] = 0;
            f->flags |= KFS_FLAG_INLINE;
            f->size = len;
            g_stats.inline_files++;
            return true;
        }

        // one contiguous run for the whole file -> a single extent + a few
        // multi-page commands. on any failure roll the inode back to an empty
        // (size 0) file so it can never restore as a zombie.
        uint32_t nblocks = (uint32_t)((len + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        uint32_t start = alloc_run(nblocks);
        if (!start) { g_nospace = true; return false; }
        if (!ext_append(f, start, nblocks)) {
            f->ext_count = 0; f->ext_overflow = 0; f->blocks = 0;
            return false;
        }

        const uint8_t* src = (const uint8_t*)data;
        uint32_t per = KFS_MAX_RUN_BLOCKS;
        uint64_t off = 0;
        uint32_t blk_off = 0;
        bool ok = true;
        while (off < len) {
            uint32_t run_blocks = nblocks - blk_off; if (run_blocks > per) run_blocks = per;
            uint32_t run_bytes  = run_blocks * KFS_BLOCK_SIZE;
            if (!ensure_bounce(run_bytes)) { ok = false; break; }
            uint64_t copy = len - off; if (copy > run_bytes) copy = run_bytes;
            for (uint64_t i = 0; i < copy; i++) g_bounce[i] = src[off + i];
            for (uint64_t i = copy; i < run_bytes; i++) g_bounce[i] = 0;   // zero-pad tail
            if (!wr_block(start + blk_off, run_blocks, g_bounce)) { ok = false; break; }
            off     += copy;
            blk_off += run_blocks;
        }
        if (!ok) {
            f->ext_count = 0; f->ext_overflow = 0; f->blocks = 0;   // rollback (blocks leak until next format)
            return false;
        }
        f->size = len;
        return true;
    }

    //  a file read in pieces from its source straight into the bounce: no copy of the
    //  whole file in ram, and it may use several runs when no single one is free. a source
    //  that ends early gives a shorter file.
    bool write_stream(KFSInode* f, uint64_t len, KFS::StreamFn src, void* ctx) {
        f->size = 0; f->flags = 0; f->ext_count = 0; f->ext_overflow = 0; f->blocks = 0;
        if (len <= KFS_INLINE_MAX) {
            uint8_t small[KFS_INLINE_MAX];
            int64_t got = len ? src(ctx, 0, small, (uint32_t)len) : 0;
            return got >= 0 && write_payload(f, small, (uint64_t)got, KFS_FILE);
        }
        uint32_t left = (uint32_t)((len + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        uint64_t off = 0;
        bool ended = false;
        while (left && !ended) {
            uint32_t want = left, start = 0;
            while (want && !(start = alloc_run(want))) want /= 2;
            if (!start) { g_nospace = true; return false; }
            if (!ext_append(f, start, want)) return false;
            for (uint32_t done = 0; done < want && !ended; ) {
                uint32_t run = want - done; if (run > KFS_MAX_RUN_BLOCKS) run = KFS_MAX_RUN_BLOCKS;
                uint32_t bytes = run * KFS_BLOCK_SIZE;
                if (!ensure_bounce(KFS_MAX_RUN_BLOCKS * KFS_BLOCK_SIZE)) return false;
                uint32_t ask = len - off < bytes ? (uint32_t)(len - off) : bytes, have = 0;
                while (have < ask) {
                    int64_t got = src(ctx, off + have, g_bounce + have, ask - have);
                    if (got < 0) return false;
                    if (got == 0) { ended = true; break; }
                    have += (uint32_t)got;
                }
                for (uint32_t i = have; i < bytes; i++) g_bounce[i] = 0;
                if (!wr_block(start + done, run, g_bounce)) return false;
                off += have; done += run;
            }
            left -= want;
        }
        f->size = off;
        return true;
    }
}

void KFS::SetBackend(KFSReadFn rd, KFSWriteFn wr, void* ctx) { g_rd = rd; g_wr = wr; g_ctx = ctx; }
bool KFS::IsMounted() { return g_mounted; }
uint64_t KFS::FreeBytes() { return g_mounted ? (uint64_t)g_sb.free_blocks * 4096ull : 0; }
uint64_t KFS::TotalBytes() { return g_mounted ? (uint64_t)g_sb.total_blocks * 4096ull : 0; }
const KFSStats& KFS::Stats() { return g_stats; }
void KFS::ResetStats() { for (uint32_t i = 0; i < sizeof(g_stats); i++) ((uint8_t*)&g_stats)[i] = 0; }

//  layer 6: the 64-bit user-data fingerprint lives in superblock reserved[0..1]
//  (lo, hi). it survives reboot because Sync() writes the superblock.
uint64_t KFS::MountedFingerprint() {
    if (!g_mounted) return 0;
    return ((uint64_t)g_sb.reserved[1] << 32) | g_sb.reserved[0];
}
void KFS::SetFingerprint(uint64_t fp) {
    g_sb.reserved[0] = (uint32_t)(fp & 0xFFFFFFFFu);
    g_sb.reserved[1] = (uint32_t)(fp >> 32);
}

bool KFS::Layout(uint32_t total_blocks, uint32_t* inodes, uint32_t* data_blocks) {
    if (total_blocks < 64) return false;
    uint32_t bitmap_blocks = (total_blocks + (KFS_BLOCK_SIZE * 8 - 1)) / (KFS_BLOCK_SIZE * 8);
    uint32_t inode_count = total_blocks / 32; if (inode_count < 256) inode_count = 256;
    uint32_t inode_blocks = (inode_count + KFS_INODES_PER_BLOCK - 1) / KFS_INODES_PER_BLOCK;
    uint32_t data_start = 1 + bitmap_blocks + inode_blocks;   // bitmap_start is block 1
    if (data_start >= total_blocks) return false;
    if (inodes) *inodes = inode_count;
    if (data_blocks) *data_blocks = total_blocks - data_start;
    return true;
}

bool KFS::Format(uint32_t total_blocks) {
    if (!g_wr || total_blocks < 64) return false;
    KFSSuper sb;
    for (uint32_t i = 0; i < sizeof(sb); i++) ((uint8_t*)&sb)[i] = 0;
    sb.magic = KFS_MAGIC; sb.version = KFS_VERSION; sb.block_size = KFS_BLOCK_SIZE;
    sb.inode_size    = KFS_INODE_SIZE;
    sb.total_blocks  = total_blocks;
    sb.bitmap_start  = 1;
    sb.bitmap_blocks = (total_blocks + (KFS_BLOCK_SIZE * 8 - 1)) / (KFS_BLOCK_SIZE * 8);
    sb.inode_count   = total_blocks / 32; if (sb.inode_count < 256) sb.inode_count = 256;
    sb.inode_start   = sb.bitmap_start + sb.bitmap_blocks;
    sb.inode_blocks  = (sb.inode_count + KFS_INODES_PER_BLOCK - 1) / KFS_INODES_PER_BLOCK;
    sb.data_start    = sb.inode_start + sb.inode_blocks;
    if (sb.data_start >= total_blocks) return false;
    sb.free_blocks   = total_blocks - sb.data_start;

    // (re)allocate the in-ram metadata caches. pmm-backed, NOT kernel-heap: the
    // ~36 mb inode table + bitmap were prime targets for the documented stale-
    // writer class (a use-after-free write landing inside the inode table reads
    // back as garbage sizes/extents); pmm blocks live off the heap freelist
    // entirely, out of that blast radius.
    if (g_bitmap) PMM::FreeBytes(g_bitmap, g_bitmap_bytes);
    if (g_inodes) PMM::FreeBytes(g_inodes, g_inodes_bytes);
    g_bitmap_bytes = sb.bitmap_blocks * KFS_BLOCK_SIZE;
    g_inodes_bytes = sb.inode_blocks  * KFS_BLOCK_SIZE;
    g_bitmap = (uint8_t*)PMM::AllocBytes(g_bitmap_bytes);
    g_inodes = (uint8_t*)PMM::AllocBytes(g_inodes_bytes);
    if (!g_bitmap || !g_inodes) return false;
    for (uint32_t i = 0; i < sb.bitmap_blocks * KFS_BLOCK_SIZE; i++) g_bitmap[i] = 0;
    for (uint32_t i = 0; i < sb.inode_blocks  * KFS_BLOCK_SIZE; i++) g_inodes[i] = 0;

    g_sb = sb;
    g_next = sb.data_start;
    g_cow = false; g_ino_hint = 2; g_nospace = false;
    ResetStats();
    // mark all metadata blocks used.
    for (uint32_t b = 0; b < sb.data_start; b++) bit_set(b);
    // root directory.
    KFSInode* root = inode_ptr(KFS_ROOT_INODE);
    root->type = KFS_DIR; root->mode = 0755; root->nlink = 2; root->size = 0;

    g_mounted = true;
    return Sync();
}

// this validates a superblock before trusting its fields. the crc only proves
// internal consistency, so every field is bounded and the math is 64-bit.
static bool kfs_super_sane(const KFSSuper* sb) {
    // hard ceiling on the volume: the in-ram metadata caches scale with it
    // (bitmap = total/8 bytes, inode table = total*8 bytes), so persist.cpp caps
    // a real volume at ~59M blocks. mirror that here as the trust boundary.
    const uint64_t MAX_TOTAL_BLOCKS = 59000000ull;

    uint64_t total   = sb->total_blocks;
    uint64_t bm_strt = sb->bitmap_start;
    uint64_t bm_blks = sb->bitmap_blocks;
    uint64_t in_strt = sb->inode_start;
    uint64_t in_blks = sb->inode_blocks;
    uint64_t in_cnt  = sb->inode_count;
    uint64_t dt_strt = sb->data_start;

    // basic ranges.
    if (total < 64 || total > MAX_TOTAL_BLOCKS) return false;
    bool cow = sb->version == KFS_VERSION_COW;
    if (!cow && bm_strt != 1) return false;         // bitmap always follows the superblock
    if (bm_blks == 0 || in_blks == 0 || in_cnt < 2) return false;

    // the bitmap must be big enough to cover every block, and not absurdly big.
    //
    uint64_t need_bm = (total + (KFS_BLOCK_SIZE * 8 - 1)) / (KFS_BLOCK_SIZE * 8);
    if (bm_blks < need_bm || bm_blks > need_bm + 1) return false;

    // the inode table must exactly cover inode_count inodes (16 per block).
    uint64_t need_in = (in_cnt + KFS_INODES_PER_BLOCK - 1) / KFS_INODES_PER_BLOCK;
    if (in_blks != need_in) return false;
    if (in_cnt > total) return false;               // can't have more inodes than blocks

    // the in-ram caches are allocated as (blocks * KFS_BLOCK_SIZE) BYTES with a
    // u32 multiply; even within the block ceiling above, inode_blocks*4096 can
    // overflow a u32. bound both byte sizes in 64-bit so the allocation size is
    // exactly what the subsequent read fills (no wrap -> tiny-buffer overflow).
    // cap at 512 MB each (matches persist.cpp's metadata-cache budget).
    const uint64_t MAX_CACHE_BYTES = 512ull * 1024 * 1024;
    if (bm_blks * (uint64_t)KFS_BLOCK_SIZE > MAX_CACHE_BYTES) return false;
    if (in_blks * (uint64_t)KFS_BLOCK_SIZE > MAX_CACHE_BYTES) return false;

    // the regions must be laid out in order, non-overlapping, and entirely inside
    // the volume: [sb][bitmap][inodes][data...].
    if (cow) {   // both tables sit in the data area, anywhere but on each other
        if (bm_strt < 1 || bm_strt + bm_blks > total || in_strt < 1 || in_strt + in_blks > total) return false;
        if (bm_strt < in_strt + in_blks && in_strt < bm_strt + bm_blks) return false;
        return dt_strt == 1 && sb->free_blocks <= total;
    }
    if (in_strt != bm_strt + bm_blks) return false;
    if (dt_strt != in_strt + in_blks) return false;
    if (dt_strt >= total) return false;             // at least one data block
    if (sb->free_blocks > total) return false;

    return true;
}

bool KFS::Mount() {
    if (!g_rd) return false;
    uint8_t blk[KFS_BLOCK_SIZE];
    if (!rd_block(0, 1, blk)) return false;
    KFSSuper* sb = (KFSSuper*)blk;
    if (sb->magic != KFS_MAGIC || sb->block_size != KFS_BLOCK_SIZE ||
        (sb->version != KFS_VERSION && sb->version != KFS_VERSION_COW))
        return false;
    if (crc32((uint8_t*)sb, __builtin_offsetof(KFSSuper, crc)) != sb->crc) return false;
    // A superblock that passes the magic and crc checks but is corrupt or malicious must not be able
    // to overflow g_bitmap or g_inodes.
    if (!kfs_super_sane(sb)) {
        SerialLogger::Log("[KFS] superblock failed sanity check; refusing mount\r\n");
        return false;
    }
    g_sb = *sb;

    if (g_bitmap) PMM::FreeBytes(g_bitmap, g_bitmap_bytes);
    if (g_inodes) PMM::FreeBytes(g_inodes, g_inodes_bytes);
    g_bitmap_bytes = g_sb.bitmap_blocks * KFS_BLOCK_SIZE;
    g_inodes_bytes = g_sb.inode_blocks  * KFS_BLOCK_SIZE;
    g_bitmap = (uint8_t*)PMM::AllocBytes(g_bitmap_bytes);
    g_inodes = (uint8_t*)PMM::AllocBytes(g_inodes_bytes);
    if (!g_bitmap || !g_inodes) return false;
    if (!rd_block(g_sb.bitmap_start, g_sb.bitmap_blocks, g_bitmap)) return false;
    if (!rd_block(g_sb.inode_start,  g_sb.inode_blocks,  g_inodes)) return false;
    // start the bump hint past the highest used block. the bump allocator never consults
    // the bitmap, so starting at data_start would re-allocate blocks over existing files
    // on a mounted volume; scan the loaded bitmap for the high-water mark instead.
    {
        uint32_t hi = g_sb.data_start;
        uint32_t bytes = (g_sb.total_blocks + 7u) / 8u;
        for (uint32_t i = bytes; i > 0; i--) {
            if (g_bitmap[i - 1] == 0) continue;
            uint32_t bit = 7;
            while (bit > 0 && !((g_bitmap[i - 1] >> bit) & 1u)) bit--;
            hi = (i - 1) * 8u + bit + 1u;
            break;
        }
        if (hi < g_sb.data_start)   hi = g_sb.data_start;
        if (hi > g_sb.total_blocks) hi = g_sb.total_blocks;
        g_next = hi;
    }
    g_cow = false; g_ino_hint = 2;
    g_mounted = true;
    return true;
}

uint64_t KFS::MetadataBytes() {
    if (!g_mounted) return 0;
    return (uint64_t)g_bitmap_bytes + g_inodes_bytes + g_bounce_cap;
}

void KFS::Unmount() {
    // drop the in-ram metadata caches - the bitmap + inode table together run
    // ~36 mb on the 4 gb data disk and were held for the whole session after a
    // boot restore. callers that WROTE must Sync() first; this only frees.
    // the next Mount() re-reads everything from disk.
    if (!g_mounted) return;
    if (g_bitmap) { PMM::FreeBytes(g_bitmap, g_bitmap_bytes); g_bitmap = nullptr; g_bitmap_bytes = 0; }
    if (g_inodes) { PMM::FreeBytes(g_inodes, g_inodes_bytes); g_inodes = nullptr; g_inodes_bytes = 0; }
    if (g_bounce) { PMM::FreeBytes(g_bounce, g_bounce_cap); g_bounce = nullptr; g_bounce_cap = 0; }
    cache_close();
    g_cow = false; g_avoid = nullptr; g_avoid_blocks = 0;
    g_room = g_keep = 0; g_bm_run = g_in_run = g_in_len = 0;
    g_mounted = false;
}

static bool write_super() {
    uint8_t blk[KFS_BLOCK_SIZE];
    for (uint32_t i = 0; i < KFS_BLOCK_SIZE; i++) blk[i] = 0;
    g_sb.crc = crc32((uint8_t*)&g_sb, __builtin_offsetof(KFSSuper, crc));
    for (uint32_t i = 0; i < sizeof(KFSSuper); i++) blk[i] = ((uint8_t*)&g_sb)[i];
    return wr_block(0, 1, blk);
}

bool KFS::BeginSnapshot(uint32_t total_blocks, uint32_t inode_count,
                        const uint8_t* avoid, uint32_t avoid_blocks, uint32_t generation) {
    Unmount();
    if (!g_wr || total_blocks < 64) return false;
    if (inode_count < 256) inode_count = 256;
    inode_count = (inode_count + KFS_INODES_PER_BLOCK - 1) / KFS_INODES_PER_BLOCK * KFS_INODES_PER_BLOCK;
    if (inode_count > total_blocks) return false;
    KFSSuper sb;
    for (uint32_t i = 0; i < sizeof(sb); i++) ((uint8_t*)&sb)[i] = 0;
    sb.magic = KFS_MAGIC; sb.version = KFS_VERSION_COW; sb.block_size = KFS_BLOCK_SIZE;
    sb.inode_size     = KFS_INODE_SIZE;
    sb.total_blocks   = total_blocks;
    sb.bitmap_blocks  = (total_blocks + (KFS_BLOCK_SIZE * 8 - 1)) / (KFS_BLOCK_SIZE * 8);
    sb.inode_count    = inode_count;
    sb.inode_blocks   = inode_count / KFS_INODES_PER_BLOCK;
    sb.data_start     = 1;
    sb.free_blocks    = total_blocks - 1;
    sb.checkpoint_gen = generation;
    g_bitmap_bytes = sb.bitmap_blocks * KFS_BLOCK_SIZE;
    g_inodes_bytes = sb.inode_blocks  * KFS_BLOCK_SIZE;
    g_bitmap = (uint8_t*)PMM::AllocBytes(g_bitmap_bytes);
    g_inodes = (uint8_t*)PMM::AllocBytes(g_inodes_bytes);
    cache_open();
    g_mounted = true;   // Unmount frees whatever did get allocated
    if (!g_bitmap || !g_inodes || !g_cache) { Unmount(); return false; }
    for (uint32_t i = 0; i < g_bitmap_bytes; i++) g_bitmap[i] = 0;
    for (uint32_t i = 0; i < g_inodes_bytes; i++) g_inodes[i] = 0;
    g_sb = sb;
    g_next = 1; g_ino_hint = 2; g_last_ino = 0;
    g_cow = true; g_nospace = false;
    g_avoid = avoid; g_avoid_blocks = avoid ? avoid_blocks : 0;
    ResetStats();
    g_room = 0; g_keep = 0; g_bm_run = g_in_run = g_in_len = 0;
    bit_set(0);
    KFSInode* root = inode_ptr(KFS_ROOT_INODE);
    root->type = KFS_DIR; root->mode = 0755; root->nlink = 2;
    return true;
}

// editing a copy of the snapshot in use
namespace {
    bool in_old(uint32_t b) { return b < g_avoid_blocks && ((g_avoid[b >> 3] >> (b & 7)) & 1u); }
    void give_back(uint32_t start, uint32_t len) {
        for (uint32_t b = start; b < start + len && b < g_sb.total_blocks; b++) {
            if (b == 0 || !bit_get(b)) continue;
            g_bitmap[b >> 3] &= (uint8_t)~(1u << (b & 7));
            g_sb.free_blocks++;
            if (!in_old(b)) g_room++;
        }
    }
    void take_back(uint32_t start, uint32_t len) {
        for (uint32_t b = start; b < start + len && b < g_sb.total_blocks; b++) {
            if (b == 0 || bit_get(b)) continue;
            bit_set(b);
            g_sb.free_blocks--;
            if (!in_old(b) && g_room) g_room--;
        }
    }
    // every run of blocks an inode owns, its overflow blocks too
    typedef void (*RunFn)(uint32_t, uint32_t);
    bool each_run(const KFSInode* n, RunFn fn) {
        if (n->flags & KFS_FLAG_INLINE) return true;
        uint32_t inl = n->ext_count < KFS_INLINE_EXTENTS ? n->ext_count : KFS_INLINE_EXTENTS;
        for (uint32_t i = 0; i < inl; i++) fn(n->extent[i].start, n->extent[i].len);
        uint8_t* blk = nullptr;
        uint32_t cur = n->ext_count > KFS_INLINE_EXTENTS ? n->ext_overflow : 0;
        bool ok = true;
        for (uint32_t guard = 0; cur && ok; guard++) {
            if (!blk) blk = (uint8_t*)KernelHeap::Alloc(KFS_BLOCK_SIZE);
            ok = blk && guard < 100000 && cur < g_sb.total_blocks && rd_block(cur, 1, blk);
            if (!ok) break;
            KFSExtOverflow* o = (KFSExtOverflow*)blk;
            if (o->count > KFS_EXT_PER_OVF) { ok = false; break; }
            for (uint32_t i = 0; i < o->count; i++) fn(o->ext[i].start, o->ext[i].len);
            uint32_t next = o->next;
            fn(cur, 1);
            cur = next;
        }
        if (blk) KernelHeap::Free(blk);
        return ok;
    }
    bool grow_inodes(uint32_t count) {
        count = (count + KFS_INODES_PER_BLOCK - 1) / KFS_INODES_PER_BLOCK * KFS_INODES_PER_BLOCK;
        if (count > g_sb.total_blocks) return false;
        uint32_t bytes = count * KFS_INODE_SIZE;
        uint8_t* t = (uint8_t*)PMM::AllocBytes(bytes);
        if (!t) return false;
        uint32_t have = g_inodes ? g_sb.inode_count * KFS_INODE_SIZE : 0;
        for (uint32_t i = 0; i < have / 8; i++) ((uint64_t*)t)[i] = ((uint64_t*)g_inodes)[i];
        for (uint32_t i = have / 8; i < bytes / 8; i++) ((uint64_t*)t)[i] = 0;
        if (g_inodes) PMM::FreeBytes(g_inodes, g_inodes_bytes);
        g_inodes = t; g_inodes_bytes = bytes;
        g_sb.inode_count = count; g_sb.inode_blocks = count / KFS_INODES_PER_BLOCK;
        return true;
    }
    // may a file take this many blocks more? a big one leaves the room kept for small files,
    // any file leaves a quarter of that for folders and the tables
    bool fits(uint32_t blocks, bool big) { return g_room >= blocks && g_room - blocks >= (big ? g_keep : g_keep / 4); }

    //  the content of `n` from its source, 256 KB at a time; a piece that is what `old`
    //  has at that place keeps old's blocks. changed: something differs. -1, -2 as PutFile.
    int write_pieces(KFSInode* n, const KFSInode* old, uint64_t len, KFS::StreamFn src, void* ctx, bool* changed) {
        const uint32_t PB = 64, PIECE = PB * KFS_BLOCK_SIZE;
        n->size = 0; n->flags = 0; n->ext_count = 0; n->ext_overflow = 0; n->blocks = 0;
        const bool diff = old->size && !(old->flags & KFS_FLAG_INLINE) && old->ext_count <= 512;
        const uint32_t old_blocks = diff ? (uint32_t)((old->size + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE) : 0;
        uint64_t off = 0;
        if (!ensure_bounce(KFS_MAX_RUN_BLOCKS * KFS_BLOCK_SIZE)) return -1;
        uint8_t* was = g_bounce + PIECE;
        while (off < len) {
            uint32_t ask = len - off < PIECE ? (uint32_t)(len - off) : PIECE, have = 0;
            while (have < ask) {
                int64_t got = src(ctx, off + have, g_bounce + have, ask - have);
                if (got < 0) return -1;
                if (got == 0) break;
                have += (uint32_t)got;
            }
            if (!have) break;
            uint32_t blocks = (have + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE;
            for (uint32_t i = have; i < blocks * KFS_BLOCK_SIZE; i++) g_bounce[i] = 0;
            uint32_t lb = (uint32_t)(off / KFS_BLOCK_SIZE);
            bool same = lb + blocks <= old_blocks;
            for (uint32_t i = 0; same && i < blocks; ) {
                uint32_t pb = logical_to_phys(const_cast<KFSInode*>(old), lb + i), run = 1;
                if (!pb) { same = false; break; }
                while (i + run < blocks && logical_to_phys(const_cast<KFSInode*>(old), lb + i + run) == pb + run) run++;
                if (pb + run > g_sb.total_blocks || !rd_block(pb, run, was)) return -1;
                if (__builtin_memcmp(was, g_bounce + i * KFS_BLOCK_SIZE, run * KFS_BLOCK_SIZE) != 0) { same = false; break; }
                i += run;
            }
            if (same) {
                for (uint32_t i = 0; i < blocks; ) {
                    uint32_t pb = logical_to_phys(const_cast<KFSInode*>(old), lb + i), run = 1;
                    while (i + run < blocks && logical_to_phys(const_cast<KFSInode*>(old), lb + i + run) == pb + run) run++;
                    if (!ext_append(n, pb, run)) return g_nospace ? -2 : -1;
                    i += run;
                }
            } else {
                *changed = true;
                if (!fits(blocks, len > (1u << 20))) return -2;
                for (uint32_t i = 0; i < blocks; ) {
                    uint32_t want = blocks - i, s = 0;
                    while (want && !(s = alloc_run(want))) want /= 2;
                    if (!s) return -2;
                    if (!ext_append(n, s, want)) return g_nospace ? -2 : -1;
                    if (!wr_block(s, want, g_bounce + i * KFS_BLOCK_SIZE)) return -1;
                    i += want;
                }
                g_stats.bytes_written += have;
            }
            off += have;
            if (have < ask) break;
        }
        n->size = off;
        if (off != old->size) *changed = true;
        return 0;
    }
    struct MemSrc { const uint8_t* p; uint64_t len; };
    int64_t mem_read(void* c, uint64_t off, void* buf, uint32_t len) {
        const MemSrc* m = (const MemSrc*)c;
        if (off >= m->len) return 0;
        if (len > m->len - off) len = (uint32_t)(m->len - off);
        __builtin_memcpy(buf, m->p + off, len);
        return len;
    }
}

const KFSSuper* KFS::Super() { return g_mounted ? &g_sb : nullptr; }
const uint8_t* KFS::InodeTable() { return g_mounted ? g_inodes : nullptr; }
uint32_t KFS::Lookup(const char* path) { return g_mounted ? resolve(path) : 0; }

bool KFS::BeginEdit(const KFSSuper* old, const uint8_t* bitmap, const uint8_t* inodes, uint32_t total_blocks) {
    if (!old) {
        if (!BeginSnapshot(total_blocks, 1024, nullptr, 0, 1)) return false;
        g_room = g_sb.free_blocks;
        g_serial_top = 1;
    } else {
        Unmount();
        if (!g_wr || !bitmap || !inodes || total_blocks < old->total_blocks) return false;
        g_sb = *old;
        g_sb.version = KFS_VERSION_COW; g_sb.data_start = 1;
        g_sb.checkpoint_gen = old->checkpoint_gen + 1;
        g_sb.total_blocks = total_blocks;
        g_sb.bitmap_blocks = (total_blocks + (KFS_BLOCK_SIZE * 8 - 1)) / (KFS_BLOCK_SIZE * 8);
        g_bitmap_bytes = g_sb.bitmap_blocks * KFS_BLOCK_SIZE;
        g_bitmap = (uint8_t*)PMM::AllocBytes(g_bitmap_bytes);
        uint32_t used = old->inode_count;
        while (used > 2 && ((const KFSInode*)(inodes + (uint64_t)(used - 1) * KFS_INODE_SIZE))->type == KFS_FREE) used--;
        g_sb.inode_count = 0;
        g_mounted = true;   // Unmount frees what did get allocated
        cache_open();
        if (!g_bitmap || !g_cache || !grow_inodes(used + 1024)) { Unmount(); return false; }
        for (uint32_t i = 0; i < used * (KFS_INODE_SIZE / 8); i++) ((uint64_t*)g_inodes)[i] = ((const uint64_t*)inodes)[i];
        uint32_t ob = (old->total_blocks + 7) / 8;
        for (uint32_t i = 0; i < g_bitmap_bytes; i++) g_bitmap[i] = i < ob ? bitmap[i] : 0;
        g_cow = true; g_nospace = false;
        g_avoid = bitmap; g_avoid_blocks = old->total_blocks;
        g_ino_hint = 2; g_last_ino = 0;
        ResetStats();
        bit_set(0);
        uint32_t taken = 0, both = 0;
        for (uint32_t b = 0; b < total_blocks; b++) {
            if ((b & 7) == 0 && g_bitmap[b >> 3] == 0xFF && b + 8 <= total_blocks) { taken += 8; b += 7; continue; }
            if (bit_get(b)) taken++; else both++;
        }
        g_sb.free_blocks = total_blocks - taken;
        g_room = both;
        give_back(old->bitmap_start, old->bitmap_blocks);
        give_back(old->inode_start, old->inode_blocks);
        if (old->next_serial > g_serial_top) g_serial_top = old->next_serial;
        // an older kernel does not write next_serial, so look at the inodes too
        for (uint32_t i = 1; i < used; i++) if (inode_ptr(i)->serial >= g_serial_top) g_serial_top = inode_ptr(i)->serial + 1;
        g_next = 1;
    }
    g_keep = total_blocks / 64 < 2048 ? total_blocks / 64 : 2048;
    g_in_len = g_sb.inode_blocks;
    g_bm_run = alloc_run(g_sb.bitmap_blocks);
    g_in_run = g_bm_run ? alloc_run(g_in_len) : 0;
    if (!g_in_run) { g_nospace = true; return false; }
    return true;
}

bool KFS::Node(uint32_t ino, KFSInode* out) {
    KFSInode* n = g_mounted ? inode_ptr(ino) : nullptr;
    if (!n || n->type == KFS_FREE) return false;
    if (out) *out = *n;
    return true;
}

uint32_t KFS::NewNode(uint32_t type) {
    if (!g_mounted || !g_cow) return 0;
    uint32_t i = g_ino_hint;
    while (i < g_sb.inode_count && inode_ptr(i)->type != KFS_FREE) i++;
    if (i >= g_sb.inode_count && !grow_inodes(g_sb.inode_count + 4096)) return 0;
    KFSInode* n = inode_ptr(i);
    for (uint32_t k = 0; k < KFS_INODE_SIZE; k++) ((uint8_t*)n)[k] = 0;
    n->type = type; n->mode = type == KFS_DIR ? 0755 : type == KFS_SYMLINK ? 0777 : 0644;
    n->nlink = type == KFS_DIR ? 2 : 1;
    n->serial = g_serial_top++;
    g_ino_hint = i + 1;
    return i;
}

KFSItem* KFS::ReadDir(uint32_t ino, int* count) {
    *count = -1;
    KFSInode* d = g_mounted ? inode_ptr(ino) : nullptr;
    if (!d || d->type != KFS_DIR) return nullptr;
    uint32_t nblocks = (uint32_t)((d->size + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
    if (!nblocks) { *count = 0; return nullptr; }
    if (nblocks > d->blocks) return nullptr;
    uint8_t* blk = (uint8_t*)KernelHeap::Alloc(KFS_BLOCK_SIZE);
    KFSItem* out = nullptr;
    int n = 0, cap = 0;
    bool ok = blk != nullptr;
    for (uint32_t i = 0; ok && i < nblocks; i++) {
        uint32_t pb = logical_to_phys(d, i);
        if (!pb || !rd_block(pb, 1, blk)) { ok = false; break; }
        const KFSDirEnt* e = (const KFSDirEnt*)blk;
        for (uint32_t j = 0; j < DIRENTS; j++) {
            if (!e[j].inode || e[j].inode == KFS_DIRENT_CONT) continue;
            if (n == cap) {
                int nc = cap ? cap * 2 : 64;
                KFSItem* no = (KFSItem*)KernelHeap::Alloc((uint32_t)nc * sizeof(KFSItem));
                if (!no) { ok = false; break; }
                if (n) __builtin_memcpy(no, out, (uint32_t)n * sizeof(KFSItem));
                if (out) KernelHeap::Free(out);
                out = no; cap = nc;
            }
            if (!ent_name(e, j, out[n].name)) continue;
            out[n].ino = e[j].inode; out[n].type = e[j].type;
            n++;
        }
    }
    if (blk) KernelHeap::Free(blk);
    if (!ok) { if (out) KernelHeap::Free(out); return nullptr; }
    *count = n;
    return out;
}

// swaps the content of an inode: the blocks of `from` that `to` does not use are free after it
static bool swap_content(const KFSInode* from, const KFSInode* to) {
    bool ok = each_run(from, give_back);
    return each_run(to, take_back) && ok;
}

bool KFS::WriteDir(uint32_t ino, const KFSItem* items, int n) {
    KFSInode* d = g_mounted && g_cow ? inode_ptr(ino) : nullptr;
    if (!d || d->type != KFS_DIR) return false;
    uint32_t nb = 0, slot = DIRENTS;
    for (int i = 0; i < n; i++) {
        int l = 0; while (items[i].name[l]) l++;
        uint32_t need = ent_slots(l);
        if (slot + need > DIRENTS) { nb++; slot = 0; }
        slot += need;
    }
    KFSInode was = *d, neu = *d;
    neu.size = 0; neu.flags &= (uint16_t)~KFS_FLAG_INLINE; neu.ext_count = 0; neu.ext_overflow = 0; neu.blocks = 0;
    if (nb) {
        uint8_t* buf = (uint8_t*)PMM::AllocBytes(nb * KFS_BLOCK_SIZE);
        if (!buf) return false;
        for (uint32_t i = 0; i < nb * KFS_BLOCK_SIZE / 8; i++) ((uint64_t*)buf)[i] = 0;
        uint32_t b = 0; slot = 0;
        for (int i = 0; i < n; i++) {
            int l = 0; while (items[i].name[l]) l++;
            uint32_t need = ent_slots(l);
            if (slot + need > DIRENTS) { b++; slot = 0; }
            ent_put((KFSDirEnt*)(buf + (uint64_t)b * KFS_BLOCK_SIZE), slot, items[i].name, l, items[i].ino, (KFSType)items[i].type);
            slot += need;
        }
        MemSrc m = { buf, (uint64_t)nb * KFS_BLOCK_SIZE };
        uint16_t fl = neu.flags;
        bool ok = write_stream(&neu, m.len, mem_read, &m);
        PMM::FreeBytes(buf, nb * KFS_BLOCK_SIZE);
        if (!ok) { swap_content(&neu, &was); return false; }
        neu.flags = fl;
    }
    *d = neu;
    swap_content(&was, &neu);
    return true;
}

int KFS::PutFile(uint32_t ino, uint64_t len, StreamFn read, void* ctx) {
    KFSInode* f = g_mounted && g_cow ? inode_ptr(ino) : nullptr;
    if (!f || f->type != KFS_FILE) return -1;
    KFSInode was = *f, neu = *f;
    const uint16_t keep = was.flags & KFS_FLAG_META;
    int r = 0;
    bool changed = false;
    g_nospace = false;
    if (len <= KFS_INLINE_MAX) {
        neu.size = 0; neu.flags = 0; neu.ext_count = 0; neu.ext_overflow = 0; neu.blocks = 0;
        if (!write_stream(&neu, len, read, ctx)) return -1;
        changed = was.size != neu.size || (was.size && !(was.flags & KFS_FLAG_INLINE)) ||
                  __builtin_memcmp(was.inline_data, neu.inline_data, neu.size) != 0;
        if (!changed) return 0;
    } else {
        uint32_t blocks = (uint32_t)((len + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        const uint32_t had = (uint32_t)((was.size + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
        if (was.size > KFS_INLINE_MAX && blocks > had && !fits(blocks - had, blocks > 256)) return -2;   // it grew by more than there is
        if (was.size > KFS_INLINE_MAX) {
            r = write_pieces(&neu, &was, len, read, ctx, &changed);
            if (r == 0 && !changed) { swap_content(&neu, &was); return 0; }
        } else if (!fits(blocks, blocks > 256)) return -2;
        else {
            changed = true;
            if (!write_stream(&neu, len, read, ctx)) r = g_nospace ? -2 : -1;
            else g_stats.bytes_written += neu.size;
        }
        if (r < 0) { swap_content(&neu, &was); return r; }
    }
    neu.flags |= keep;
    f = inode_ptr(ino);
    *f = neu;
    swap_content(&was, &neu);
    g_stats.files_written++;
    return 1;
}

bool KFS::PutLink(uint32_t ino, const char* target) {
    KFSInode* f = g_mounted && g_cow ? inode_ptr(ino) : nullptr;
    if (!f || f->type != KFS_SYMLINK || !target) return false;
    uint64_t len = 0; while (target[len]) len++;
    KFSInode was = *f, neu = *f;
    if (was.size == len && (was.flags & KFS_FLAG_INLINE) && __builtin_memcmp(was.inline_data, target, len) == 0) return true;
    if (!write_payload(&neu, target, len, KFS_SYMLINK)) { swap_content(&neu, &was); return false; }
    neu.flags |= was.flags & KFS_FLAG_META;
    *f = neu;
    swap_content(&was, &neu);
    return true;
}

bool KFS::SetMeta(uint32_t ino, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime) {
    KFSInode* n = g_mounted && g_cow ? inode_ptr(ino) : nullptr;
    if (!n || n->type == KFS_FREE) return false;
    if ((n->flags & KFS_FLAG_META) && n->mode == mode && n->uid == uid && n->gid == gid && n->mtime == mtime) return false;
    n->mode = mode; n->uid = uid; n->gid = gid; n->mtime = mtime;
    n->flags |= KFS_FLAG_META;
    return true;
}

void KFS::FreeNode(uint32_t ino) {
    KFSInode* n = g_mounted && g_cow && ino > KFS_ROOT_INODE ? inode_ptr(ino) : nullptr;
    if (!n || n->type == KFS_FREE) return;
    each_run(n, give_back);
    for (uint32_t k = 0; k < KFS_INODE_SIZE; k++) ((uint8_t*)n)[k] = 0;
    if (ino < g_ino_hint) g_ino_hint = ino;
}

uint64_t KFS::RoomBytes() { return g_mounted && g_room > g_keep ? (uint64_t)(g_room - g_keep) * KFS_BLOCK_SIZE : 0; }

bool KFS::Detach(KFSSuper* sb, uint8_t** bitmap, uint32_t* bitmap_bytes, uint8_t** inodes, uint32_t* inodes_bytes) {
    if (!g_mounted || !g_bitmap || !g_inodes) return false;
    *sb = g_sb;
    *bitmap = g_bitmap; *bitmap_bytes = g_bitmap_bytes;
    *inodes = g_inodes; *inodes_bytes = g_inodes_bytes;
    g_bitmap = nullptr; g_inodes = nullptr; g_bitmap_bytes = g_inodes_bytes = 0;
    Unmount();
    return true;
}

void KFS::Adopt(const KFSSuper& sb, uint8_t* bitmap, uint32_t bitmap_bytes, uint8_t* inodes, uint32_t inodes_bytes) {
    if (g_bitmap) PMM::FreeBytes(g_bitmap, g_bitmap_bytes);
    if (g_inodes) PMM::FreeBytes(g_inodes, g_inodes_bytes);
    g_sb = sb;
    g_bitmap = bitmap; g_bitmap_bytes = bitmap_bytes;
    g_inodes = inodes; g_inodes_bytes = inodes_bytes;
    g_cow = false; g_ino_hint = 2;
    g_next = sb.total_blocks;   // nothing is written through this instance: the bitmap search, never the bump
    g_mounted = true;
}

bool KFS::CommitSnapshot(bool (*flush)()) {
    if (!g_mounted || !g_cow) return false;
    uint32_t bm = g_bm_run, in = g_in_run;
    if (bm) {
        // the tables' places were taken at the start. the inode table goes out up to the
        // last inode in use; grown past its place, it needs a new one
        uint32_t top = g_sb.inode_count;
        while (top > 256 && inode_ptr(top - 1)->type == KFS_FREE) top--;
        g_sb.inode_blocks = (top + KFS_INODES_PER_BLOCK - 1) / KFS_INODES_PER_BLOCK;
        g_sb.inode_count = g_sb.inode_blocks * KFS_INODES_PER_BLOCK;
        if (g_sb.inode_blocks > g_in_len) { give_back(in, g_in_len); in = alloc_run(g_sb.inode_blocks); }
        else give_back(in + g_sb.inode_blocks, g_in_len - g_sb.inode_blocks);
        g_bm_run = g_in_run = g_in_len = 0;
        g_sb.next_serial = g_serial_top;
    } else {
        bm = alloc_run(g_sb.bitmap_blocks);
        in = bm ? alloc_run(g_sb.inode_blocks) : 0;
    }
    if (!in) { g_nospace = true; return false; }
    g_sb.bitmap_start = bm; g_sb.inode_start = in;
    if (!wr_block(bm, g_sb.bitmap_blocks, g_bitmap)) return false;
    if (!wr_block(in, g_sb.inode_blocks,  g_inodes)) return false;
    if (flush && !flush()) return false;      // everything the new superblock points at is on the disk
    if (!write_super()) return false;
    return !flush || flush();
}

bool KFS::Share(const char* path, const KFSInode* src) {
    if (!g_mounted || !g_cow || !path || !src || src->type != KFS_FILE) return false;
    uint32_t parent; const char* leaf; int llen;
    if (!split_parent(path, &parent, &leaf, &llen, true)) return false;
    uint32_t ino = new_inode(KFS_FILE, 0644);
    if (!ino) return false;
    if (!dir_add(inode_ptr(parent), leaf, llen, ino, KFS_FILE)) return false;
    KFSInode* n = inode_ptr(ino);
    *n = *src;
    n->nlink = 1;
    g_last_ino = ino;
    g_stats.files_written++;
    if (n->flags & KFS_FLAG_INLINE) return true;
    // the blocks stay where they are: only this snapshot's bitmap learns about them
    auto take = [](uint32_t start, uint32_t len) {
        if (start == 0 || (uint64_t)start + len > g_sb.total_blocks) return false;
        for (uint32_t i = 0; i < len; i++) {
            if (bit_get(start + i)) return false;   // two files over one block: a damaged volume
            bit_set(start + i);
        }
        g_sb.free_blocks -= len;
        return true;
    };
    uint32_t inl = n->ext_count < KFS_INLINE_EXTENTS ? n->ext_count : KFS_INLINE_EXTENTS;
    for (uint32_t i = 0; i < inl; i++) if (!take(n->extent[i].start, n->extent[i].len)) return false;
    uint8_t blk[KFS_BLOCK_SIZE];
    uint32_t cur = n->ext_count > KFS_INLINE_EXTENTS ? n->ext_overflow : 0;
    while (cur) {
        if (!take(cur, 1) || !rd_block(cur, 1, blk)) return false;
        KFSExtOverflow* o = (KFSExtOverflow*)blk;
        if (o->count > KFS_EXT_PER_OVF) return false;
        for (uint32_t i = 0; i < o->count; i++) if (!take(o->ext[i].start, o->ext[i].len)) return false;
        cur = o->next;
    }
    return true;
}

bool KFS::WriteStream(const char* path, uint64_t len, StreamFn read, void* ctx) {
    if (!g_mounted || !path || !read) return false;
    uint32_t parent; const char* leaf; int llen;
    if (!split_parent(path, &parent, &leaf, &llen, true)) return false;
    uint32_t ino = new_inode(KFS_FILE, 0644);
    if (!ino) return false;
    // the name goes in last: a read that fails half way must not leave an empty file
    if (!write_stream(inode_ptr(ino), len, read, ctx)) { inode_ptr(ino)->type = KFS_FREE; return false; }
    if (!dir_add(inode_ptr(parent), leaf, llen, ino, KFS_FILE)) return false;
    g_last_ino = ino;
    g_stats.files_written++; g_stats.bytes_written += len;
    return true;
}

bool KFS::OutOfSpace() { return g_nospace; }
const uint8_t* KFS::Bitmap(uint32_t* blocks) {
    if (blocks) *blocks = g_mounted ? g_sb.total_blocks : 0;
    return g_mounted ? g_bitmap : nullptr;
}
uint32_t KFS::Generation() { return g_mounted ? g_sb.checkpoint_gen : 0; }
uint32_t KFS::UsedInodes() {
    uint32_t n = 0;
    if (g_mounted) for (uint32_t i = 1; i < g_sb.inode_count; i++) if (inode_ptr(i)->type != KFS_FREE) n++;
    return n;
}
bool KFS::GetInode(const char* path, KFSInode* out) {
    KFSInode* n = g_mounted ? inode_ptr(resolve(path)) : nullptr;
    if (!n || !out) return false;
    *out = *n;
    return true;
}
void KFS::StampLast(uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime) {
    KFSInode* n = g_mounted ? inode_ptr(g_last_ino) : nullptr;
    if (!n) return;
    n->mode = mode; n->uid = uid; n->gid = gid; n->mtime = mtime;
    n->flags |= KFS_FLAG_META;
}

bool KFS::Sync() {
    if (!g_mounted) return false;
    if (!write_super()) return false;
    if (!wr_block(g_sb.bitmap_start, g_sb.bitmap_blocks, g_bitmap)) return false;
    if (!wr_block(g_sb.inode_start,  g_sb.inode_blocks,  g_inodes)) return false;
    return true;
}

bool KFS::Mkdirs(const char* path) {
    if (!g_mounted) return false;
    uint32_t ino = mkdirs_ino(path);
    if (ino) g_last_ino = ino;
    return ino != 0;
}

bool KFS::WriteFile(const char* path, const void* data, uint64_t len) {
    if (!g_mounted || !path) return false;

    uint32_t parent; const char* leaf; int llen;
    if (!split_parent(path, &parent, &leaf, &llen, true)) return false;
    KFSInode* pdir = inode_ptr(parent);
    if (!pdir) return false;

    // fresh file inode (snapshot model: paths are unique per format).
    uint32_t fino = new_inode(KFS_FILE, 0644);
    if (!fino) return false;
    if (!dir_add(pdir, leaf, llen, fino, KFS_FILE)) return false;
    KFSInode* f = inode_ptr(fino);
    if (!write_payload(f, data, len, KFS_FILE)) return false;
    g_stats.files_written++; g_stats.bytes_written += len;
    return true;
}

int64_t KFS::ReadFile(const char* path, void* buf, uint64_t max) {
    if (!g_mounted) return -1;
    KFSInode* n = inode_ptr(resolve(path));
    if (n && n->type == KFS_SYMLINK) return -1;  // symlinks read via ReadLink
    return read_file(n, buf, max);
}

static int64_t read_at(KFSInode* n, uint64_t off, void* buf, uint64_t len);
extern bool g_kfs_direct;   // persist.cpp
// range read: a lazy kvfs file only fetches the blocks a page actually covers.
// inline files copy out of the inode, extents are read one block at a time.
int64_t KFS::ReadFileAt(const char* path, uint64_t off, void* buf, uint64_t len) {
    if (!g_mounted || !buf) return -1;
    KFSInode* n = inode_ptr(resolve(path));
    if (!n || n->type != KFS_FILE) return -1;
    return read_at(n, off, buf, len);
}
// the same by inode number, for a file that may have a new name by now. a number that
// belongs to another file since has another serial.
int64_t KFS::ReadNodeAt(uint32_t ino, uint32_t serial, uint64_t off, void* buf, uint64_t len) {
    if (!g_mounted || !buf) return -1;
    KFSInode* n = inode_ptr(ino);
    if (!n || (n->type != KFS_FILE && n->type != KFS_SYMLINK) || n->serial != serial) return -1;
    return read_at(n, off, buf, len);
}
static int64_t read_at(KFSInode* n, uint64_t off, void* buf, uint64_t len) {
    if (off >= n->size) return 0;
    uint64_t avail = n->size - off;
    if (len > avail) len = avail;
    if (len == 0) return 0;
    uint8_t* out = (uint8_t*)buf;
    if (n->flags & KFS_FLAG_INLINE) {
        if (n->size > KFS_INLINE_MAX) return -1;   // corrupt inode: size is from disk
        for (uint64_t i = 0; i < len; i++) out[i] = n->inline_data[off + i];
        return (int64_t)len;
    }
    // one command per physically contiguous run (like read_file), not one per
    // 4 kb block: a lazy library mapped in 256 kb chunks was 64 serial nvme
    // commands per chunk, ~32 mb/s, all of it under g_vfs_lock. the old
    // one-block loop stays behind kurono.kfsrun=0 for A/B.
    uint64_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint32_t lblk = (uint32_t)(pos / KFS_BLOCK_SIZE);
        uint32_t boff = (uint32_t)(pos % KFS_BLOCK_SIZE);
        uint32_t pb = logical_to_phys(n, lblk);
        if (!pb) return -1;
        uint64_t n2 = len - done;
        if (g_kfs_run_reads) {
            uint64_t want_blocks = ((uint64_t)boff + n2 + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE;
            uint32_t run = 1;
            while (run < want_blocks && run < KFS_MAX_RUN_BLOCKS &&
                   logical_to_phys(n, lblk + run) == pb + run) run++;
            uint64_t run_bytes = (uint64_t)run * KFS_BLOCK_SIZE;
            // whole blocks into kernel memory: straight there, not through the bounce buffer. (kernel
            // buffers are one physical run, the driver counts on it.) kurono.kfsdirect=0
            if (g_kfs_direct && !g_kfs_run_verify && boff == 0 && n2 >= run_bytes && ((uintptr_t)(out + done) & 0xFFF) == 0 &&
                (uint64_t)(uintptr_t)(out + done) >= 0xFFFF800000000000ull) {
                if (!rd_block(pb, run, out + done)) return -1;
                done += run_bytes;
                continue;
            }
            if (!ensure_bounce((uint32_t)run_bytes)) return -1;
            if (!rd_block(pb, run, g_bounce)) return -1;
            if (g_kfs_run_verify) {
                uint8_t vb[KFS_BLOCK_SIZE];
                for (uint32_t r = 0; r < run; r++) {
                    if (!rd_block(pb + r, 1, vb)) return -1;
                    g_kfs_run_checked++;
                    bool same = true;
                    for (uint32_t k = 0; k < KFS_BLOCK_SIZE; k++)
                        if (vb[k] != g_bounce[(uint64_t)r * KFS_BLOCK_SIZE + k]) { same = false; break; }
                    if (!same && g_kfs_run_bad++ < 8) {
                        SerialLogger::Log("[kfsrun] MISMATCH pb="); SerialLogger::LogDec((int)(pb + r));
                        SerialLogger::Log(" run="); SerialLogger::LogDec((int)run);
                        SerialLogger::Log(" r="); SerialLogger::LogDec((int)r); SerialLogger::Log("\r\n");
                    }
                }
            }
            if (n2 > run_bytes - boff) n2 = run_bytes - boff;
            for (uint64_t i = 0; i < n2; i++) out[done + i] = g_bounce[boff + i];
        } else {
            uint8_t blk[KFS_BLOCK_SIZE];
            if (!rd_block(pb, 1, blk)) return -1;
            if (n2 > KFS_BLOCK_SIZE - boff) n2 = KFS_BLOCK_SIZE - boff;
            for (uint64_t i = 0; i < n2; i++) out[done + i] = blk[boff + i];
        }
        done += n2;
    }
    return (int64_t)done;
}

void KFS::SetRunReads(bool on) { g_kfs_run_reads = on; }   // kurono.kfsrun=0
void KFS::SetRunVerify(bool on) { g_kfs_run_verify = on; }   // kurono.mmappfverify=1
void KFS::RunVerifyStats(uint32_t* checked, uint32_t* bad) { if (checked) *checked = g_kfs_run_checked; if (bad) *bad = g_kfs_run_bad; }

bool KFS::Symlink(const char* path, const char* target) {
    if (!g_mounted || !path || !target) return false;
    uint32_t parent; const char* leaf; int llen;
    if (!split_parent(path, &parent, &leaf, &llen, true)) return false;
    KFSInode* pdir = inode_ptr(parent);
    if (!pdir) return false;
    uint32_t sino = new_inode(KFS_SYMLINK, 0777);
    if (!sino) return false;
    if (!dir_add(pdir, leaf, llen, sino, KFS_SYMLINK)) return false;
    KFSInode* s = inode_ptr(sino);
    uint64_t tlen = 0; while (target[tlen]) tlen++;
    return write_payload(s, target, tlen, KFS_SYMLINK);
}

int KFS::ReadLink(const char* path, char* buf, int max) {
    if (!g_mounted || !buf || max <= 0) return -1;
    KFSInode* n = inode_ptr(resolve(path));
    if (!n || n->type != KFS_SYMLINK) return -1;
    int64_t got = read_file(n, buf, (uint64_t)(max - 1));
    if (got < 0) return -1;
    buf[got] = 0;
    return (int)got;
}

bool KFS::Exists(const char* path)  { return g_mounted && resolve(path) != 0; }
bool KFS::IsDir(const char* path)   { KFSInode* n = g_mounted ? inode_ptr(resolve(path)) : nullptr; return n && n->type == KFS_DIR; }
bool KFS::IsSymlink(const char* path){ KFSInode* n = g_mounted ? inode_ptr(resolve(path)) : nullptr; return n && n->type == KFS_SYMLINK; }
int64_t KFS::FileSize(const char* path){ KFSInode* n = g_mounted ? inode_ptr(resolve(path)) : nullptr; return (n && n->type == KFS_FILE) ? (int64_t)n->size : -1; }

int KFS::List(const char* path, ListCb cb, void* ctx) {
    if (!g_mounted || !cb) return -1;
    KFSInode* d = inode_ptr(resolve(path));
    if (!d || d->type != KFS_DIR) return -1;
    uint8_t blk[KFS_BLOCK_SIZE];
    uint32_t nblocks = (uint32_t)((d->size + KFS_BLOCK_SIZE - 1) / KFS_BLOCK_SIZE);
    int count = 0;
    for (uint32_t i = 0; i < nblocks; i++) {
        uint32_t pb = logical_to_phys(d, i);
        if (!pb) continue;
        if (!rd_block(pb, 1, blk)) return -1;
        KFSDirEnt* e = (KFSDirEnt*)blk;
        for (uint32_t j = 0; j < KFS_BLOCK_SIZE / sizeof(KFSDirEnt); j++) {
            if (!e[j].inode || e[j].inode == KFS_DIRENT_CONT) continue;
            char full[KFS_LONG_NAME + 1];
            if (ent_name(e, j, full)) { cb(full, e[j].type == KFS_DIR, ctx); count++; }
        }
    }
    return count;
}
// end of file.
