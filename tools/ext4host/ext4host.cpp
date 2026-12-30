// ext4host - drive Kurono's OWN ext4 driver (src/linux/ext4.cpp) against an
// image file on the host, then let e2fsck judge the result.
//
//   ext4host fill|check|crash IMAGE
//
// The kernel's tests need a QEMU boot per attempt (minutes); this links the
// real driver into a host binary so the driver's on-disk output can be checked
// in a second. Its block callbacks read/write the image with pread/pwrite.
//
//   fill   write a large file, many small files, dirs; rename, unlink, rmdir
//   check  read everything back and verify the bytes
//   both   fill+check, then Ext4::Unmount (a clean unmount)
//
// Exit 0 = the driver's own calls all succeeded. e2fsck is the real judge; run
// it after (tools/ext4host/run.sh does).
#include "../../src/linux/ext4.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>
#include <string.h>
#include <cstdint>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#include <pthread.h>

static int g_fd = -1;
static int g_fail = 0;
// block-layer call counters: the perf phase uses them to show what a cache
// actually removed (the host page cache hides latency, not call counts).
static uint64_t g_rd_calls = 0, g_rd_bytes = 0, g_wr_calls = 0, g_wr_bytes = 0;
static uint64_t g_rd_full = 0, g_rd_part = 0;   // reads of a whole block vs a piece
static uint64_t g_rd_64 = 0, g_rd_256 = 0, g_rd_512 = 0, g_rd_other = 0;
static uint64_t g_wr_64 = 0, g_wr_256 = 0, g_wr_512 = 0, g_wr_1024 = 0, g_wr_4096 = 0, g_wr_other = 0;
static int g_trace = 0;   // EXT4HOST_TRACE / traceops: print each block-layer call (off,len)

// crashat: a deterministic power-cut model. >0 = cut BEFORE the Nth device write from now: that
// write is not issued and the process _exit()s, so every earlier write is durable exactly as a real
// power loss would leave them (the host page cache makes pwrite synchronous, so "returned" == "on
// disk"). The sweep in run.sh arms it at each write of one create to exercise every metadata-window
// boundary. 0 = off (normal phases never set it).
static int g_crash_writes = 0;
static volatile int g_wdead = 0;   // jabort: every write fails while set

// the concurrent phase runs these from several threads: pread/pwrite at an
// explicit offset are already race-free on one fd, but the counters are not,
// so bump them atomically (a lost increment would only skew a diagnostic).
#define CNT(x) __atomic_add_fetch(&(x), 1, __ATOMIC_RELAXED)
static int img_read(uint64_t off, uint32_t len, void* buf, void*) {
    if (g_trace) printf("    IO R off=%llu len=%u rmw=%d\n", (unsigned long long)off, len,
                        (off % 512) != 0 || (len % 512) != 0);
    ssize_t n = pread(g_fd, buf, len, (off_t)off);
    CNT(g_rd_calls); __atomic_add_fetch(&g_rd_bytes, len, __ATOMIC_RELAXED);
    if (len >= 1024 && (len & 1023) == 0) CNT(g_rd_full); else CNT(g_rd_part);
    if (len == 64) CNT(g_rd_64);
    else if (len == 256) CNT(g_rd_256);
    else if (len == 512) CNT(g_rd_512);
    else CNT(g_rd_other);
    return n == (ssize_t)len ? 0 : -1;
}
// an adversarial device model for the mutator walk race. A block write can arrive in more than
// one transfer, and a lock-free reader that misses the metadata cache can see a half-updated
// dirent. WriteBlock splits the 1 KiB block inside a dirent and pauses between the pieces.
// This is only a test lever (EXT4HOST_TEAR=1) and never changes the disk.
static int g_tear = -1;                 // -1 unknown, 0 off, 1 on
static uint32_t g_tear_spin = 0;        // pause iterations inside the gap
static uint32_t g_tear_count = 0;       // tears injected (diagnostic)
static uint32_t g_tear_pick = 0;        // rotates which dirent we split inside
// If `b` is a directory block (its dirents tile the block exactly, with printable names), return a
// byte offset inside one of its dirents to split the write at; 0 if it is not a directory block.
static uint32_t dir_block_split(const uint8_t* b, uint32_t len) {
    if (len < 8) return 0;
    uint32_t off = 0, live_off[256], live = 0;
    while (off + 8 <= len) {
        const uint8_t* de = b + off;
        uint16_t rec = (uint16_t)(de[4] | (de[5] << 8));
        uint8_t nl = de[6];
        uint16_t ino = (uint16_t)(de[0] | (de[1] << 8));
        if (rec < 8 || off + rec > len) return 0;         // does not tile: not a dir block
        if ((uint32_t)8 + nl > rec) return 0;
        if (ino) {
            for (uint8_t k = 0; k < nl; k++) {             // printable name: strong dir signal
                unsigned char c = de[8 + k];
                if (c < 0x20 || c > 0x7e) return 0;
            }
            if (live < 256) live_off[live++] = off;
        }
        off += rec;
    }
    if (off != len || live == 0) return 0;                // must tile exactly
    uint32_t pick = live_off[g_tear_pick++ % live];
    // land inside the chosen dirent's rec_len field (bytes 4..5): the first half has the new low
    // byte, the second half the old high byte, so the reader read the chained rec_len as garbage.
    return pick + 5;
}
static int img_write(uint64_t off, uint32_t len, const void* buf, void*) {
    if (g_trace) printf("    IO W off=%llu len=%u rmw=%d\n", (unsigned long long)off, len,
                        (off % 512) != 0 || (len % 512) != 0);
    if (g_crash_writes > 0 && --g_crash_writes == 0)
        _exit(0);   // power cut: this write and every later one never happen (see g_crash_writes)
    if (g_wdead) return -1;   // jabort: the device stopped taking writes
    if (g_tear < 0) {
        const char* e = getenv("EXT4HOST_TEAR");
        g_tear = (e && e[0] == '1') ? 1 : 0;
        const char* s = getenv("EXT4HOST_TEAR_SPIN");
        g_tear_spin = s ? (uint32_t)strtoul(s, nullptr, 10) : 400000u;
    }
    if (g_tear && len == Ext4::BlockSize() && len >= 1024) {
        uint32_t k = dir_block_split((const uint8_t*)buf, len);
        if (k > 8 && k < len) {
            const uint8_t* p = (const uint8_t*)buf;
            ssize_t a = pwrite(g_fd, p, k, (off_t)off);
            for (volatile uint32_t i = 0; i < g_tear_spin; i++) __asm__ __volatile__("pause");
            ssize_t c = pwrite(g_fd, p + k, len - k, (off_t)(off + k));
            __atomic_add_fetch(&g_tear_count, 1, __ATOMIC_RELAXED);
            CNT(g_wr_calls); __atomic_add_fetch(&g_wr_bytes, len, __ATOMIC_RELAXED);
            return (a == (ssize_t)k && c == (ssize_t)(len - k)) ? 0 : -1;
        }
    }
    ssize_t n = pwrite(g_fd, buf, len, (off_t)off);
    CNT(g_wr_calls); __atomic_add_fetch(&g_wr_bytes, len, __ATOMIC_RELAXED);
    if (len == 64) CNT(g_wr_64);
    else if (len == 256) CNT(g_wr_256);
    else if (len == 512) CNT(g_wr_512);
    else if (len == 1024) CNT(g_wr_1024);
    else if (len == 4096) CNT(g_wr_4096);
    else CNT(g_wr_other);
    return n == (ssize_t)len ? 0 : -1;
}

static uint64_t now_us() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void expect(bool ok, const char* what, int64_t got) {
    if (ok) { printf("  ok   %s\n", what); return; }
    printf("  FAIL %s (got %lld)\n", what, (long long)got);
    g_fail++;
}

// deterministic payload for file "tag"/len, same idea as ext4test.c's records
static void fill_bytes(uint8_t* p, uint32_t len, uint32_t tag) {
    for (uint32_t i = 0; i < len; i++) p[i] = (uint8_t)((i * 7 + (i >> 10) * 13 + tag * 29 + 3) & 255);
}
static int check_bytes(const uint8_t* p, uint32_t len, uint32_t tag) {
    for (uint32_t i = 0; i < len; i++)
        if (p[i] != (uint8_t)((i * 7 + (i >> 10) * 13 + tag * 29 + 3) & 255)) return (int)i;
    return -1;
}

static int read_exact(const char* path, uint8_t* buf, uint32_t len) {
    return Ext4::ReadWholeFile(path, buf, len);
}

static void phase_fill(void) {
    printf("== fill\n");
    expect(Ext4::Mkdir("/e4bench", 0755) == 0, "mkdir /e4bench", 0);

    // one large file: 1.5 MB crosses the direct and single-indirect ranges
    const uint32_t BIG = 1536u * 1024u;
    uint8_t* big = (uint8_t*)malloc(BIG);
    fill_bytes(big, BIG, 7);
    int w = Ext4::WriteFile("/e4bench/big.bin", big, BIG);   // returns bytes written
    expect(w == (int)BIG, "write 1.5 MB file", w);
    free(big);

    // small files
    const int N = 64, SB = 512;
    uint8_t* sm = (uint8_t*)malloc(SB);
    char p[128];
    int made = 0;
    for (int i = 0; i < N; i++) {
        fill_bytes(sm, SB, (uint32_t)i + 100);
        snprintf(p, sizeof(p), "/e4bench/s%03d.bin", i);
        if (Ext4::WriteFile(p, sm, SB) == (int)SB) made++;
    }
    expect(made == N, "write 64 small files", made);
    free(sm);

    // nested dirs
    expect(Ext4::Mkdir("/e4bench/d0", 0755) == 0, "mkdir /e4bench/d0", 0);
    expect(Ext4::Mkdir("/e4bench/d0/d1", 0755) == 0, "mkdir /e4bench/d0/d1", 0);
    uint8_t tiny[40]; fill_bytes(tiny, sizeof(tiny), 42);
    int tw = Ext4::WriteFile("/e4bench/d0/d1/t.bin", tiny, sizeof(tiny));
    expect(tw == (int)sizeof(tiny), "write in nested dir", tw);

    // rename + unlink a copy
    expect(Ext4::Rename("/e4bench/s000.bin", "/e4bench/renamed.bin") == 0, "rename s000 -> renamed", 0);
    expect(Ext4::Unlink("/e4bench/s001.bin") == 0, "unlink s001", 0);
}

static void phase_check(void) {
    printf("== check\n");
    const uint32_t BIG = 1536u * 1024u;
    uint8_t* got = (uint8_t*)malloc(BIG);
    int r = read_exact("/e4bench/big.bin", got, BIG);
    expect(r == (int)BIG, "read 1.5 MB file back", r);
    if (r == (int)BIG) {
        int at = check_bytes(got, BIG, 7);
        expect(at < 0, "1.5 MB content matches", at);
    }
    free(got);

    // the rename survived, the unlink did not
    expect(Ext4::Exists("/e4bench/renamed.bin"), "renamed.bin exists", 0);
    expect(!Ext4::Exists("/e4bench/s001.bin"), "s001.bin is gone", 0);

    // every small file, except s001 (unlinked) and s000 (renamed)
    uint8_t* sb = (uint8_t*)malloc(512);
    char p[128];
    int ok = 0, n = 0;
    for (int i = 2; i < 64; i++) {
        snprintf(p, sizeof(p), "/e4bench/s%03d.bin", i);
        if (Ext4::ReadWholeFile(p, sb, 512) == 512 && check_bytes(sb, 512, (uint32_t)i + 100) < 0) ok++;
        n++;
    }
    expect(ok == n, "62 small files read back intact", ok);
    free(sb);

    uint8_t tiny[40];
    int t = Ext4::ReadWholeFile("/e4bench/d0/d1/t.bin", tiny, sizeof(tiny));
    expect(t == (int)sizeof(tiny) && check_bytes(tiny, sizeof(tiny), 42) < 0, "nested-dir file intact", t);

    // listing finds the dirs
    static Ext4DirInfo ents[128];
    int c = Ext4::ListDir("/e4bench", ents, 128);
    expect(c > 60, "list /e4bench finds the files", c);
}

// namespace-only: mkdir/rmdir, create/rename/unlink. no file data, so it does
// not need extent growth - this is the phase that proves the metadata
// checksums (superblock, descriptors, bitmaps, inodes, dir blocks) on their own.
static void phase_meta(void) {
    printf("== meta\n");
    char p[128];
    for (int i = 0; i < 8; i++) {
        snprintf(p, sizeof(p), "/m%d", i);
        expect(Ext4::Mkdir(p, 0755) == 0, "mkdir /mN", i);
    }
    uint8_t e[4] = {1,2,3,4};
    int ew = Ext4::WriteFile("/m0/f.bin", e, sizeof(e));
    expect(ew == (int)sizeof(e), "create file with data", ew);
    expect(Ext4::Rename("/m1", "/m1r") == 0, "rename dir", 0);
    expect(Ext4::Rmdir("/m2") == 0, "rmdir", 0);
    expect(Ext4::Unlink("/m0/f.bin") == 0, "unlink", 0);
    for (int i = 3; i < 8; i++) {
        snprintf(p, sizeof(p), "/m%d", i);
        expect(Ext4::Rmdir(p) == 0, "rmdir /mN", i);
    }
    expect(Ext4::Rmdir("/m0") == 0, "rmdir /m0", 0);
    expect(Ext4::Rmdir("/m1r") == 0, "rmdir /m1r", 0);
}

// extent-tree growth. a sequential write stays one extent, so it never grows
// the tree. here every other block of a file is written, which makes each new
// block non-mergeable: with a 1 KiB block and 4 inline root slots, this forces
// the root-full -> block-stored-leaf path in ExtentInsert. read it all back.
static void phase_frag(void) {
    printf("== frag\n");
    const uint32_t BS = Ext4::BlockSize();
    // an extent leaf holds (BS-12)/12 entries (84 at 1 KiB, 340 at 4 KiB), so
    // write just past that many scattered blocks: the leaf must split into a
    // second leaf indexed by the inline root. the count follows the block size
    // so the same phase crosses the limit at 1/2/4 KiB.
    const uint32_t leaf_cap = (BS - 12u) / 12u;
    const uint32_t NW = leaf_cap + 24;           // scattered blocks written
    const uint32_t NB = 2 * NW;                  // mapped blocks (holes between)
    uint8_t* blk = (uint8_t*)malloc(BS);
    fill_bytes(blk, BS, 3);
    const char* path = "/frag.bin";
    Ext4::Unlink(path);
    expect(Ext4::CreateFile(path, 0644) == 0, "create /frag.bin", 0);
    int fd = Ext4::Open(path, 2);                // O_RDWR
    expect(fd >= 0, "open /frag.bin", fd);
    if (fd < 0) { free(blk); return; }

    int failed = 0;
    for (uint32_t i = 0; i < NB; i += 2) {       // holes between every write
        fill_bytes(blk, BS, 3 + i);
        if (Ext4::Seek(fd, (int64_t)i * BS, 0) != 0) failed++;
        if (Ext4::Write(fd, blk, BS) != (int)BS) failed++;
    }
    expect(failed == 0, "scattered blocks written (past one leaf)", failed);
    Ext4::Close(fd);

    // verify: written blocks keep their payload, holes read back zero
    fd = Ext4::Open(path, 0);
    expect(fd >= 0, "reopen /frag.bin", fd);
    int bad = 0;
    // the highest offset written is block 62, so the file ends there; block 63
    // is past EOF and reads 0 bytes by design.
    for (uint32_t i = 0; i < NB - 1; i++) {
        if (Ext4::Seek(fd, (int64_t)i * BS, 0) != 0) { bad++; continue; }
        int r = Ext4::Read(fd, blk, BS);
        if ((i & 1) == 0) {
            uint8_t want[4096];
            fill_bytes(want, BS, 3 + i);
            if (r != (int)BS || memcmp(blk, want, BS) != 0) { printf("  .. payload %u bad (r=%d)\n", i, r); bad++; }
        } else {
            for (uint32_t k = 0; k < BS; k++)
                if (blk[k] != 0) { printf("  .. hole %u nonzero at %u (r=%d)\n", i, k, r); bad++; break; }
        }
    }
    expect(bad == 0, "holes and payloads read back", bad);
    Ext4::Close(fd);
    // this is the point of the phase: the non-mergeable extents cannot fit one
    // leaf, so the inline root (depth 1 now) must index more than one leaf.
    Ext4Inode in;
    expect(Ext4::Stat(path, &in) == 0, "stat /frag.bin", 0);
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)in.i_block;
    expect(eh->eh_magic == 0xF30A && eh->eh_depth == 1,
           "extent tree grew to depth 1", eh->eh_depth);
    expect(eh->eh_entries >= 2, "leaf split (root indexes 2+ leaves)", eh->eh_entries);
    // leave the file behind: e2fsck checks i_blocks against the real block map
    // only while the inode is live. phase_cleanup removes it.
    free(blk);
}

// a file with more non-mergeable extents than the inline root (4 leaves) can
// index. that is where ExtentInsert has to grow a depth-2 tree: root -> index
// block -> leaves. the count is derived from the block size so it crosses the
// limit at 1 KiB and 4 KiB alike.
static void phase_deep(void) {
    printf("== deep\n");
    const uint32_t BS = Ext4::BlockSize();
    const uint32_t leaf_cap = (BS - 12u) / 12u;          // e4_ext_cap for one block
    const uint32_t NW = 4 * leaf_cap + 200;              // extents: past 4 full leaves
    uint8_t* blk = (uint8_t*)malloc(BS);
    fill_bytes(blk, BS, 21);
    const char* path = "/deep.bin";
    Ext4::Unlink(path);
    expect(Ext4::CreateFile(path, 0644) == 0, "create /deep.bin", 0);
    int fd = Ext4::Open(path, 2);
    expect(fd >= 0, "open /deep.bin", fd);
    if (fd < 0) { free(blk); return; }
    int failed = 0;
    for (uint32_t i = 0; i < NW; i++) {                  // every other block: no two merge
        fill_bytes(blk, BS, 21 + i);
        if (Ext4::Seek(fd, (int64_t)(2u * i) * BS, 0) != 0) failed++;
        if (Ext4::Write(fd, blk, BS) != (int)BS) failed++;
    }
    printf("  .. %u extents written (leaf cap %u)\n", NW, leaf_cap);
    expect(failed == 0, "scattered extents written", failed);
    Ext4::Close(fd);

    fd = Ext4::Open(path, 0);
    expect(fd >= 0, "reopen /deep.bin", fd);
    int bad = 0;
    for (uint32_t i = 0; i < NW && bad < 4; i++) {
        uint8_t want[65536];
        if (Ext4::Seek(fd, (int64_t)(2u * i) * BS, 0) != 0) { bad++; continue; }
        int r = Ext4::Read(fd, blk, BS);
        fill_bytes(want, BS, 21 + i);
        if (r != (int)BS || memcmp(blk, want, BS) != 0) {
            printf("  .. extent %u bad (r=%d)\n", i, r);
            bad++;
        }
    }
    expect(bad == 0, "every scattered extent reads back", bad);
    // one hole in the middle must read as zeros
    if (Ext4::Seek(fd, (int64_t)1 * BS, 0) == 0) {
        int r = Ext4::Read(fd, blk, BS);
        int nz = 0;
        for (uint32_t k = 0; k < BS; k++) if (blk[k]) nz++;
        expect(r == (int)BS && nz == 0, "hole between extents reads zero", nz);
    }
    Ext4::Close(fd);

    Ext4Inode in;
    expect(Ext4::Stat(path, &in) == 0, "stat /deep.bin", 0);
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)in.i_block;
    expect(eh->eh_magic == 0xF30A && eh->eh_depth == 2,
           "extent tree grew to depth 2", eh->eh_depth);
    // the root now points at a depth-1 index block; its first key must not be
    // above the first extent (a lookup takes the last key <= the wanted block).
    expect(eh->eh_entries >= 1, "root indexes the index block", eh->eh_entries);
    free(blk);
    // left live for e2fsck (i_blocks + block map); phase_cleanup removes it
}

// a file whose extent tree outgrows one index block: at 1 KiB an index node holds 84
// leaves and the inline root 4 index nodes, so depth 3 needs more than 4*84*84 extents;
// writes at block 2*i so none merge, then reads every extent back for e2fsck.
static void phase_deep3(void) {
    const uint32_t BS = Ext4::BlockSize();
    if (BS != 1024) { printf("== deep3 (skipped: needs a 1 KiB block size)\n"); return; }
    printf("== deep3 (extent index-node split + depth-3 root)\n");
    const uint32_t node_cap = (BS - 12u) / 12u;          // one leaf or index block
    const uint32_t NW = 4u * node_cap * node_cap + 2u * node_cap;   // fill 4 index nodes, then grow
    uint8_t* blk = (uint8_t*)malloc(BS);
    if (!blk) { printf("  FAIL malloc\n"); g_fail++; return; }
    const char* path = "/deep3.bin";
    Ext4::Unlink(path);
    expect(Ext4::CreateFile(path, 0644) == 0, "create /deep3.bin", 0);
    int fd = Ext4::Open(path, 2);
    expect(fd >= 0, "open /deep3.bin", fd);
    if (fd < 0) { free(blk); return; }
    int failed = 0;
    for (uint32_t i = 0; i < NW; i++) {
        fill_bytes(blk, BS, 3000 + i);
        if (Ext4::Seek(fd, (int64_t)(2u * i) * BS, 0) != 0) failed++;
        if (Ext4::Write(fd, blk, BS) != (int)BS) failed++;
    }
    printf("  .. %u extents written (node cap %u)\n", NW, node_cap);
    expect(failed == 0, "scattered extents written", failed);
    Ext4::Close(fd);

    Ext4Inode in;
    expect(Ext4::Stat(path, &in) == 0, "stat /deep3.bin", 0);
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)in.i_block;
    expect(eh->eh_magic == 0xF30A && eh->eh_depth == 3,
           "extent tree grew to depth 3 (a full index node was split)", eh->eh_depth);
    expect(eh->eh_entries >= 1, "depth-3 root indexes a node", eh->eh_entries);

    fd = Ext4::Open(path, 0);
    expect(fd >= 0, "reopen /deep3.bin", fd);
    int bad = 0;
    uint8_t* want = (uint8_t*)malloc(BS);
    for (uint32_t i = 0; i < NW && bad < 4; i++) {
        if (Ext4::Seek(fd, (int64_t)(2u * i) * BS, 0) != 0) { bad++; continue; }
        int r = Ext4::Read(fd, blk, BS);
        fill_bytes(want, BS, 3000 + i);
        if (r != (int)BS || memcmp(blk, want, BS) != 0) {
            printf("  .. extent %u bad (r=%d)\n", i, r);
            bad++;
        }
    }
    expect(bad == 0, "every depth-3 extent reads back", bad);
    Ext4::Close(fd);
    free(want);
    free(blk);
    // left live for e2fsck (i_blocks + block map); phase_cleanup removes it
}

// Build the deep-split shape: grow /deepfault.bin extent by extent at logical block 2*i (holes
// between, so nothing merges) and STOP as soon as the next insert at 2*lb would need >= chain
// fresh blocks. Returns the target logical block (0 on failure) and stores the counted chain in
// *need_out. Leaves the file live. Shared by the in-process sweep and the prep/step pair below.
static uint32_t build_deepfault(int chain, int* need_out) {
    const uint32_t BS = Ext4::BlockSize();
    const char* path = "/deepfault.bin";
    Ext4::Unlink(path);
    expect(Ext4::CreateFile(path, 0644) == 0, "create /deepfault.bin", 0);
    uint32_t ino = 0;
    expect(Ext4::LookupInode(path, &ino) == 0 && ino != 0, "lookup /deepfault.bin", (int64_t)ino);
    if (!ino) return 0;
    uint8_t* blk = (uint8_t*)malloc(BS);
    if (!blk) { printf("  FAIL malloc\n"); g_fail++; return 0; }
    int fd = Ext4::Open(path, 2);
    expect(fd >= 0, "open /deepfault.bin", fd);
    if (fd < 0) { free(blk); return 0; }

    uint32_t lb = 0;
    int need = -1;
    const uint32_t LB_LIMIT = 4u * 84u * 84u + 4096u;     // bound: a bit past a full depth-2 tree
    int wfail = 0;
    for (;;) {
        need = Ext4::CountSplitFor(ino, 2u * lb);
        if (need >= chain || lb >= LB_LIMIT) break;
        fill_bytes(blk, BS, 7000 + lb);
        if (Ext4::Seek(fd, (int64_t)(2u * lb) * BS, 0) != 0) wfail++;
        if (Ext4::Write(fd, blk, BS) != (int)BS) wfail++;
        lb++;
    }
    Ext4::Close(fd);
    free(blk);
    printf("  .. %u extents written (write failures=%d); next insert needs %d block(s)\n", lb, wfail, need);
    expect(wfail == 0, "built the shape without write failures", wfail);

    Ext4Inode in;
    expect(Ext4::Stat(path, &in) == 0, "stat /deepfault.bin", 0);
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)in.i_block;
    printf("  .. tree depth %u, root entries %u\n", eh->eh_depth, eh->eh_entries);
    *need_out = need;
    return 2u * lb;      // just past the last written extent
}

// prep: build the shape in one process and print NEED=<n>. run.sh then drives ONE injected ENOSPC
// per FRESH copy of this image, each in its own process, so e2fsck can judge after EVERY allocation
// point (the brief's "ENOSPC at every allocation point, e2fsck clean each time"), not just at the
// end of the sweep.
static void phase_deepfaultprep(int chain) {
    const uint32_t BS = Ext4::BlockSize();
    if (BS != 1024) { printf("== deepfaultprep (skipped: needs a 1 KiB block size)\nSKIP=1\n"); return; }
    printf("== deepfaultprep (build until the next insert needs %d block(s))\n", chain);
    int need = -1;
    build_deepfault(chain, &need);
    if (need < chain) { printf("SKIP=1\n"); return; }   // this block size cannot reach the shape
    printf("NEED=%d\n", need);
}

// step: run the REAL insert once with an ENOSPC armed at the k-th allocation and require the known
// outcome (0 = failed with the tree unchanged, 1 = completed because the reservation was exact).
// run.sh e2fsck's the image right after this process exits.
static void phase_deepfaultstep(int k, int want) {
    uint32_t ino = 0;
    expect(Ext4::LookupInode("/deepfault.bin", &ino) == 0 && ino != 0, "lookup /deepfault.bin", (int64_t)ino);
    if (!ino) return;
    Ext4Inode in;
    expect(Ext4::Stat("/deepfault.bin", &in) == 0, "stat /deepfault.bin", 0);
    const uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    // prep wrote at 2*i, so size = (2*lb - 1) blocks and the target hole is 2*lb = size/BS + 1
    const uint32_t target = (uint32_t)(sz / Ext4::BlockSize()) + 1;
    int res = Ext4::SplitFaultTest(ino, target, k);
    printf("  .. k=%d target=%u -> result %d (want %d)\n", k, target, res, want);
    expect(res == want, "injected ENOSPC outcome", res);
}

static void phase_deepfault(bool wantfail_ok, int chain) {
    const uint32_t BS = Ext4::BlockSize();
    if (BS != 1024) { printf("== deepfault (skipped: needs a 1 KiB block size)\n"); return; }
    printf("== deepfault (%s; target chain >=%d)\n",
           wantfail_ok ? "expect some injected ENOSPC to corrupt (lazysplit)"
                       : "every injected ENOSPC leaves the tree unchanged", chain);
    const char* path = "/deepfault.bin";
    int need = -1;
    const uint32_t target = build_deepfault(chain, &need);
    if (target == 0) return;
    uint32_t ino = 0;
    expect(Ext4::LookupInode(path, &ino) == 0 && ino != 0, "lookup /deepfault.bin", (int64_t)ino);
    if (!ino) return;
    if (need < chain) {
        expect(0, "reached the target split chain length before the extent cap", need);
        return;
    }
    int corrupt = 0, cleanfail = 0, completed = 0;
    for (int k = 1; k <= need; k++) {
        int res = Ext4::SplitFaultTest(ino, target, k);
        if (res == 0) cleanfail++;
        else if (res == -1) { corrupt++; printf("  .. k=%d: FAILED and the tree CHANGED (corruption)\n", k); }
        else if (res == 1) printf("  .. k=%d: insert completed under an ENOSPC armed at k (unexpected)\n", k);
        else printf("  .. k=%d: setup error %d\n", k, res);
    }
    int res = Ext4::SplitFaultTest(ino, target, need + 1);   // no failure at all
    if (res == 1) completed++;
    else if (res == -1) corrupt++;

    printf("  .. swept k=1..%d: cleanfail=%d corrupt=%d completed-at-k+1=%d\n",
           need, cleanfail, corrupt, completed);
    if (wantfail_ok) {
        expect(corrupt >= 1, "lazysplit: some in-chain ENOSPC corrupts the tree (test bites)", corrupt);
    } else {
        expect(cleanfail == need, "every in-chain ENOSPC left the tree unchanged", cleanfail);
        expect(corrupt == 0, "no injected ENOSPC corrupted the tree", corrupt);
        expect(completed == 1, "with room to allocate, the insert completed", completed);
    }
    // leave /deepfault.bin live so e2fsck checks its (large) depth-3 tree and i_blocks;
    // phase_cleanup removes it.
}

// a directory past the inline root (4 blocks): the old extent branch of
// DirAddEntry refused to grow it, so the 4th block was the last one. create
// enough names to need 5+ blocks at any block size (a dirent is ~16 bytes),
// read them all back, then remove them.
static void phase_bigdir(void) {
    printf("== bigdir\n");
    const uint32_t BS = Ext4::BlockSize();
    const int N = (int)(BS / 4u) + 100;          // > 4 blocks of 16-byte dirents
    char p[128];
    uint8_t b[8] = {9,8,7,6,5,4,3,2};
    expect(Ext4::Mkdir("/bd", 0755) == 0, "mkdir /bd", 0);
    int made = 0;
    for (int i = 0; i < N; i++) {
        snprintf(p, sizeof(p), "/bd/entry%04d.bin", i);
        b[0] = (uint8_t)i;
        if (Ext4::WriteFile(p, b, sizeof(b)) == (int)sizeof(b)) made++;
    }
    expect(made == N, "write many files into one dir", made);

    static Ext4DirInfo ents[2048];
    int c = Ext4::ListDir("/bd", ents, 2048);
    expect(c == N + 2, "list /bd (all + . + ..)", c);

    Ext4Inode in;
    expect(Ext4::Stat("/bd", &in) == 0, "stat /bd", 0);
    uint64_t ds = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    printf("  .. /bd is %llu bytes\n", (unsigned long long)ds);
    expect(ds > 4 * (uint64_t)BS, "directory grew past 4 blocks", (int64_t)ds);

    int bad = 0;
    uint8_t got[8];
    for (int i = 0; i < N; i++) {
        snprintf(p, sizeof(p), "/bd/entry%04d.bin", i);
        int r = Ext4::ReadWholeFile(p, got, sizeof(got));
        if (r != (int)sizeof(got) || got[0] != (uint8_t)i || got[7] != 2) bad++;
    }
    expect(bad == 0, "all files read back", bad);

    // leave /bd (and its block map, now a depth-1 extent tree) live so e2fsck
    // checks the grown inode's i_blocks and every directory block's checksum;
    // phase_cleanup removes it.
}

// filler: allocating past group 0. Groups 2.. are EXT4_BG_BLOCK_UNINIT on a
// default mkfs ("bitmap undefined, group is empty"); allocating from one without
// clearing the flag leaves the filesystem in a state e2fsck reports as
// "blocks in use but group is marked BLOCK_UNINIT". The fill phase stays inside
// group 0, so this needs a volume worth of data. Keeps the file live.
static void phase_filler(void) {
    printf("== filler\n");
    const uint32_t BS = Ext4::BlockSize();
    const uint32_t N = 40u * 1024u * 1024u;    // 40 MB: well past 8192 blocks
    uint8_t* b = (uint8_t*)malloc(N);
    if (!b) { printf("  FAIL malloc\n"); g_fail++; return; }
    fill_bytes(b, N, 11);
    int w = Ext4::WriteFile("/filler.bin", b, N);
    expect(w == (int)N, "write 40 MB (past group 0)", w);
    uint8_t* got = (uint8_t*)malloc(N);
    int r = got ? Ext4::ReadWholeFile("/filler.bin", got, N) : -1;
    expect(r == (int)N && memcmp(got, b, N) == 0, "40 MB reads back intact", r);
    free(got);
    free(b);
    // leave it live so e2fsck checks its i_blocks; phase_cleanup removes it
}

static void phase_cleanup(void) {
    printf("== cleanup\n");
    static Ext4DirInfo ents[128];
    int c = Ext4::ListDir("/e4bench", ents, 128);
    char p[160];
    for (int i = 0; i < c; i++) {
        snprintf(p, sizeof(p), "/e4bench/%s", ents[i].name);
        if (ents[i].file_type == 2) continue;      // dirs after files
        Ext4::Unlink(p);
    }
    Ext4::Unlink("/e4bench/d0/d1/t.bin");
    Ext4::Unlink("/frag.bin");   // kept by phase_frag so e2fsck saw its i_blocks
    Ext4::Unlink("/deep.bin");   // ditto for phase_deep (a depth-2 extent tree)
    Ext4::Unlink("/deep3.bin");  // ditto for phase_deep3 (a depth-3 extent tree)
    Ext4::Unlink("/deepfault.bin"); // ditto for phase_deepfault (a packed depth-3 extent tree)
    Ext4::Unlink("/filler.bin"); // ditto for phase_filler
    // kept by phase_bigdir for the same reason (a depth-1 directory tree)
    for (int i = 0; i < 2048; i++) {
        snprintf(p, sizeof(p), "/bd/entry%04d.bin", i);
        Ext4::Unlink(p);
    }
    Ext4::Rmdir("/bd");
    Ext4::Rmdir("/e4bench/d0/d1");
    Ext4::Rmdir("/e4bench/d0");
    expect(Ext4::Rmdir("/e4bench") == 0, "rmdir /e4bench", 0);
}

// perf: the same shape as the kernel benchmark (512 x 512 B creates, 2000
// random small reads), plus the block-layer call counts. the host page cache
// hides latency but not the number of driver->block-layer calls, so this is
// where a directory/inode cache shows up. timing is wall clock (us).
static void phase_perf(void) {
    printf("== perf\n");
    const int N = 512, SB = 512, RAND_N = 2000;
    Ext4::Rmdir("/perf");
    expect(Ext4::Mkdir("/perf", 0755) == 0, "mkdir /perf", 0);
    uint8_t small[SB];
    fill_bytes(small, SB, 5);
    char p[128];
    uint64_t rd0 = g_rd_calls, wr0 = g_wr_calls;
    uint64_t w64 = g_wr_64, w256 = g_wr_256, w512 = g_wr_512, w1k = g_wr_1024, w4k = g_wr_4096, woth = g_wr_other;

    uint64_t t0 = now_us();
    int made = 0;
    for (int i = 0; i < N; i++) {
        snprintf(p, sizeof(p), "/perf/f%d", i);
        if (Ext4::WriteFile(p, small, SB) == SB) made++;
    }
    uint64_t t1 = now_us();
    expect(made == N, "create 512 small files", made);
    printf("  .. create: %d files in %llu us = %llu files/s, %llu reads %llu writes\n",
           made, (unsigned long long)(t1 - t0),
           (unsigned long long)((uint64_t)made * 1000000ull / (t1 - t0 ? t1 - t0 : 1)),
           (unsigned long long)(g_rd_calls - rd0), (unsigned long long)(g_wr_calls - wr0));
    printf("  .. create writes: 64B=%llu 256B=%llu 512B=%llu 1024B=%llu 4096B=%llu other=%llu\n",
           (unsigned long long)(g_wr_64 - w64), (unsigned long long)(g_wr_256 - w256),
           (unsigned long long)(g_wr_512 - w512), (unsigned long long)(g_wr_1024 - w1k),
           (unsigned long long)(g_wr_4096 - w4k), (unsigned long long)(g_wr_other - woth));

    uint8_t rb[SB];
    uint32_t rng = 0x12345678u;
    int bad = 0;
    rd0 = g_rd_calls; wr0 = g_wr_calls;
    uint64_t rf0 = g_rd_full, rp0 = g_rd_part;
    uint64_t r64 = g_rd_64, r256 = g_rd_256, r512 = g_rd_512, roth = g_rd_other;
    t0 = now_us();
    for (int i = 0; i < RAND_N; i++) {
        rng = rng * 1103515245u + 12345u;
        int id = (int)((rng >> 8) % (uint32_t)N);
        snprintf(p, sizeof(p), "/perf/f%d", id);
        int n = Ext4::ReadWholeFile(p, rb, SB);
        if (n != SB || rb[0] != small[0] || rb[SB - 1] != small[SB - 1]) bad++;
    }
    t1 = now_us();
    expect(bad == 0, "all random reads return the payload", bad);
    printf("  .. randread: %d in %llu us = %llu IOPS, %llu reads (%llu full-block, %llu part) %llu writes\n",
           RAND_N, (unsigned long long)(t1 - t0),
           (unsigned long long)((uint64_t)RAND_N * 1000000ull / (t1 - t0 ? t1 - t0 : 1)),
           (unsigned long long)(g_rd_calls - rd0), (unsigned long long)(g_rd_full - rf0),
           (unsigned long long)(g_rd_part - rp0), (unsigned long long)(g_wr_calls - wr0));
    printf("  .. randread sizes: 64B=%llu 256B=%llu 512B=%llu other=%llu\n",
           (unsigned long long)(g_rd_64 - r64), (unsigned long long)(g_rd_256 - r256),
           (unsigned long long)(g_rd_512 - r512), (unsigned long long)(g_rd_other - roth));

    for (int i = 0; i < N; i++) {
        snprintf(p, sizeof(p), "/perf/f%d", i);
        Ext4::Unlink(p);
    }
    Ext4::Rmdir("/perf");
}

// traceops: the per-operation device call table. It runs one of each namespace op and counts the
// block layer calls each one causes (counts and a byte size histogram). Block numbers are not
// printed here, use the EXT4HOST_TRACE=1 device log for them.
struct IoS { uint64_t rd, wr, rdb, wrb, rdf, rdp, w64, w256, w512, w1k, w4k, woth, r64, r256, r512, roth; };
static void io_take(IoS* s) {
    s->rd = g_rd_calls; s->wr = g_wr_calls; s->rdb = g_rd_bytes; s->wrb = g_wr_bytes;
    s->rdf = g_rd_full; s->rdp = g_rd_part;
    s->w64 = g_wr_64; s->w256 = g_wr_256; s->w512 = g_wr_512; s->w1k = g_wr_1024;
    s->w4k = g_wr_4096; s->woth = g_wr_other;
    s->r64 = g_rd_64; s->r256 = g_rd_256; s->r512 = g_rd_512; s->roth = g_rd_other;
}
static void io_report(const char* op, const IoS* s) {
    printf("  OP %-16s rd=%llu (%lluB: 64=%llu 256=%llu 512=%llu other=%llu; full=%llu part=%llu)"
           " wr=%llu (%lluB: 64=%llu 256=%llu 512=%llu 1k=%llu 4k=%llu other=%llu)\n",
           op,
           (unsigned long long)(g_rd_calls - s->rd), (unsigned long long)(g_rd_bytes - s->rdb),
           (unsigned long long)(g_rd_64 - s->r64), (unsigned long long)(g_rd_256 - s->r256),
           (unsigned long long)(g_rd_512 - s->r512), (unsigned long long)(g_rd_other - s->roth),
           (unsigned long long)(g_rd_full - s->rdf), (unsigned long long)(g_rd_part - s->rdp),
           (unsigned long long)(g_wr_calls - s->wr), (unsigned long long)(g_wr_bytes - s->wrb),
           (unsigned long long)(g_wr_64 - s->w64), (unsigned long long)(g_wr_256 - s->w256),
           (unsigned long long)(g_wr_512 - s->w512), (unsigned long long)(g_wr_1024 - s->w1k),
           (unsigned long long)(g_wr_4096 - s->w4k), (unsigned long long)(g_wr_other - s->woth));
}
static void phase_traceops(void) {
    printf("== traceops (blksz=%u)\n", Ext4::BlockSize());
    { const char* e = getenv("EXT4HOST_TRACE"); g_trace = (e && e[0] == '1') ? 1 : 0; }
    Ext4::Rmdir("/tr");
    uint8_t b[512]; fill_bytes(b, sizeof(b), 7);
    uint8_t rb[512];
    Ext4Inode in;
    static Ext4DirInfo ents[32];
    IoS s;
    io_take(&s); Ext4::Mkdir("/tr", 0755);                                 io_report("mkdir", &s);
    io_take(&s); Ext4::WriteFile("/tr/a", b, sizeof(b));                   io_report("create+write512", &s);
    io_take(&s); Ext4::Stat("/tr/a", &in);                                 io_report("stat file", &s);
    io_take(&s); Ext4::ReadWholeFile("/tr/a", rb, sizeof(rb));             io_report("read 512B", &s);
    io_take(&s); Ext4::Stat("/tr", &in);                                   io_report("stat dir", &s);
    io_take(&s); { int n = Ext4::ListDir("/tr", ents, 32); (void)n; }       io_report("list dir", &s);
    io_take(&s); Ext4::Unlink("/tr/a");                                     io_report("unlink", &s);
    io_take(&s); Ext4::Rmdir("/tr");                                        io_report("rmdir", &s);
}

// dirscale: does a namespace lookup/create/unlink scale with directory size? build N files in
// one directory, then time M Stat-by-path lookups, ListDir, and N unlinks, printing block calls.
static void phase_dirscale(int n) {
    printf("== dirscale N=%d (blksz=%u)\n", n, Ext4::BlockSize());
    Ext4::Rmdir("/ds");
    expect(Ext4::Mkdir("/ds", 0755) == 0, "mkdir /ds", 0);
    char p[128];
    IoS s; io_take(&s);
    uint64_t t0 = now_us();
    int made = 0;
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "/ds/e%05d", i);
        if (Ext4::CreateFile(p, 0644) == 0) made++;
    }
    uint64_t t1 = now_us();
    expect(made == n, "create N", made);
    printf("  .. create %d: %llu us (%llu/s) ", made, (unsigned long long)(t1-t0),
           (unsigned long long)((uint64_t)made*1000000ull/(t1-t0?t1-t0:1)));
    io_report("create*N", &s);

    // M lookups of random existing names (a full path walk + linear dir scan per lookup)
    int M = 2000; if (M > n) M = n;
    uint32_t rng = 0x9e3779b9u;
    Ext4Inode in; int found = 0;
    io_take(&s);
    t0 = now_us();
    for (int i = 0; i < M; i++) {
        rng = rng * 1103515245u + 12345u;
        int id = (int)((rng >> 8) % (uint32_t)n);
        snprintf(p, sizeof(p), "/ds/e%05d", id);
        if (Ext4::Stat(p, &in) == 0) found++;
    }
    t1 = now_us();
    expect(found == M, "stat N", found);
    printf("  .. stat %d random: %llu us (%llu/s) ", M, (unsigned long long)(t1-t0),
           (unsigned long long)((uint64_t)M*1000000ull/(t1-t0?t1-t0:1)));
    io_report("stat*M", &s);

    static Ext4DirInfo ents[70000];
    io_take(&s);
    t0 = now_us();
    int c = Ext4::ListDir("/ds", ents, 70000);
    t1 = now_us();
    expect(c >= n, "list N", c);
    printf("  .. list %d: %llu us ", c, (unsigned long long)(t1-t0));
    io_report("list", &s);

    io_take(&s);
    t0 = now_us();
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "/ds/e%05d", i);
        Ext4::Unlink(p);
    }
    t1 = now_us();
    printf("  .. unlink %d: %llu us (%llu/s) ", n, (unsigned long long)(t1-t0),
           (unsigned long long)((uint64_t)n*1000000ull/(t1-t0?t1-t0:1)));
    io_report("unlink*N", &s);
    Ext4::Rmdir("/ds");
}

// unlinktime: the bench's unlink phase became CPU-bound. Time unlink of one 32 MB file (8192
// blocks at 4K) vs one 4 MB file (1000 blocks) vs 512 small 512 B files vs rmdir, with device
// calls, so the CPU cost can be attributed (per-block free vs per-file/reaper).
static void phase_unlinktime(void) {
    printf("== unlinktime (blksz=%u)\n", Ext4::BlockSize());
    Ext4::Rmdir("/ut");
    expect(Ext4::Mkdir("/ut", 0755) == 0, "mkdir /ut", 0);
    const uint32_t BIG = 32u * 1024u * 1024u;
    uint8_t* buf = (uint8_t*)malloc(BIG);
    if (!buf) { printf("  FAIL malloc\n"); g_fail++; return; }
    fill_bytes(buf, BIG, 3);
    char p[128];
    expect(Ext4::WriteFile("/ut/big.bin", buf, BIG) == (int)BIG, "write big 32MB", 0);
    expect(Ext4::WriteFile("/ut/log.bin", buf, 4u * 1024u * 1024u) == (int)(4u * 1024u * 1024u), "write log 4MB", 0);
    uint8_t sm[512];
    fill_bytes(sm, sizeof(sm), 4);
    int made = 0;
    for (int i = 0; i < 512; i++) {
        snprintf(p, sizeof(p), "/ut/s%d", i);
        if (Ext4::WriteFile(p, sm, sizeof(sm)) == (int)sizeof(sm)) made++;
    }
    expect(made == 512, "512 small", made);
    free(buf);
    IoS s;
    uint64_t t0, t1;
    io_take(&s); t0 = now_us(); int r1 = Ext4::Unlink("/ut/big.bin"); t1 = now_us();
    printf("  .. unlink 32MB (8192 blk): %llu us rc=%d ", (unsigned long long)(t1 - t0), r1);
    io_report("unlink big", &s);
    io_take(&s); t0 = now_us(); int r2 = Ext4::Unlink("/ut/log.bin"); t1 = now_us();
    printf("  .. unlink 4MB (1000 blk): %llu us rc=%d ", (unsigned long long)(t1 - t0), r2);
    io_report("unlink log", &s);
    io_take(&s); t0 = now_us(); int ok = 0;
    for (int i = 0; i < 512; i++) {
        snprintf(p, sizeof(p), "/ut/s%d", i);
        if (Ext4::Unlink(p) == 0) ok++;
    }
    t1 = now_us();
    printf("  .. unlink 512 small: %llu us ok=%d ", (unsigned long long)(t1 - t0), ok);
    io_report("unlink small", &s);
    io_take(&s); t0 = now_us(); int r3 = Ext4::Rmdir("/ut"); t1 = now_us();
    printf("  .. rmdir: %llu us rc=%d ", (unsigned long long)(t1 - t0), r3);
    io_report("rmdir", &s);
    expect(r1 == 0 && r2 == 0 && ok == 512 && r3 == 0, "all unlink ops", 0);
    fflush(stdout);
}

// htreeops DIR [N]: mutate a Linux-built htree (dx) directory: create N new names, unlink 5
// existing fNNNNN, rename one. Lets a host run show what the linear driver does to an indexed
// directory (dx_root/dx_node) before and after the EXT4_INDEX_FL fix.
static void phase_htreeops(const char* dir, int n) {
    printf("== htreeops %s (n=%d)\n", dir, n);
    Ext4Inode in;
    expect(Ext4::Stat(dir, &in) == 0, "stat dir", 0);
    printf("  .. before: i_flags=0x%x INDEX_FL=%d size=%llu\n", in.i_flags,
           (in.i_flags & 0x1000) ? 1 : 0,
           (unsigned long long)(in.i_size_lo | ((uint64_t)in.i_size_high << 32)));
    char p[160]; int made = 0;
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "%s/new%04d", dir, i);
        if (Ext4::CreateFile(p, 0644) == 0) made++;
    }
    printf("  .. created %d/%d\n", made, n);
    int un = 0;
    for (int i = 0; i < 5; i++) {
        snprintf(p, sizeof(p), "%s/f%05d", dir, i);
        if (Ext4::Unlink(p) == 0) un++;
    }
    printf("  .. unlinked %d existing\n", un);
    char a[160], b[160];
    snprintf(a, sizeof(a), "%s/f00010", dir);
    snprintf(b, sizeof(b), "%s/renamed10", dir);
    int rr = Ext4::Rename(a, b);
    printf("  .. rename rc=%d\n", rr);
    expect(Ext4::Stat(dir, &in) == 0, "restat dir", 0);
    printf("  .. after: i_flags=0x%x INDEX_FL=%d size=%llu\n", in.i_flags,
           (in.i_flags & 0x1000) ? 1 : 0,
           (unsigned long long)(in.i_size_lo | ((uint64_t)in.i_size_high << 32)));
}

// concurrent: N pthreads, each writing and reading back its own file at the same time. In the kernel
// this volume is written by several vcpus through the driver's writer path. The single token driver
// serializes them, while the per-inode and per-group locks must let them run and stay correct (e2fsck
// is the judge).
struct cjob { int tid; int nfiles; uint32_t bytes; int fail; uint64_t us; };
static void* cwriter(void* arg) {
    cjob* j = (cjob*)arg;
    uint64_t t0 = now_us();
    uint8_t* b = (uint8_t*)malloc(j->bytes);
    if (!b) { j->fail++; return nullptr; }
    char p[128];
    for (int r = 0; r < 3; r++) {                       // several passes: reuse must be safe
        for (int i = 0; i < j->nfiles; i++) {
            uint32_t tag = (uint32_t)(j->tid * 100000 + i);
            fill_bytes(b, j->bytes, tag);
            snprintf(p, sizeof(p), "/conc/t%d_f%d", j->tid, i);
            int w = Ext4::WriteFile(p, b, j->bytes);
            if (w != (int)j->bytes) { printf("  FAIL t%d write %s rc=%d\n", j->tid, p, w); j->fail++; }
        }
        for (int i = 0; i < j->nfiles; i++) {
            uint32_t tag = (uint32_t)(j->tid * 100000 + i);
            snprintf(p, sizeof(p), "/conc/t%d_f%d", j->tid, i);
            int r2 = Ext4::ReadWholeFile(p, b, j->bytes);
            if (r2 != (int)j->bytes) { printf("  FAIL t%d read %s rc=%d\n", j->tid, p, r2); j->fail++; continue; }
            int at = check_bytes(b, j->bytes, tag);
            if (at >= 0) { printf("  FAIL t%d content %s at %d\n", j->tid, p, at); j->fail++; }
        }
    }
    free(b);
    j->us = now_us() - t0;
    return nullptr;
}

static void phase_conc(int nth, int nfiles, uint32_t bytes) {
    printf("== conc (%d threads x %d files x %u B)\n", nth, nfiles, bytes);
    Ext4::Rmdir("/conc");
    expect(Ext4::Mkdir("/conc", 0755) == 0, "mkdir /conc", 0);
    static cjob jobs[64];
    pthread_t th[64];
    int started = 0;
    for (int i = 0; i < nth && i < 64; i++) {
        jobs[i] = cjob{i, nfiles, bytes, 0, 0};
        if (pthread_create(&th[i], nullptr, cwriter, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    int fails = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fail;
    }
    expect(fails == 0, "every concurrent file intact", fails);
    // the threads all worked on disjoint names; a leftover pair would mean a
    // create was lost (two creates on one name overwrite silently).
    static Ext4DirInfo ents[4096];
    int c = Ext4::ListDir("/conc", ents, 4096);
    expect(c == started * nfiles + 2, "listing has every file once", c);   // +. +..
    for (int i = 0; i < started; i++) { char p[96]; snprintf(p, sizeof(p), "/conc/t%d_f0", i); Ext4::Unlink(p);
        for (int k = 1; k < nfiles; k++) { snprintf(p, sizeof(p), "/conc/t%d_f%d", i, k); Ext4::Unlink(p); } }
    Ext4::Rmdir("/conc");
}

// concurrency scaling: the same total file work at 1, 2 and 4 threads, wall
// time printed so the numbers can go straight into the notes (the "throughput
// at 1/2/4" step). it counts bytes at the driver/block layer, not just wall
// time (the host page cache hides latency but not the number of calls).
static void phase_scale(uint32_t bytes) {
    printf("== scale (%u B, 32 files total)\n", bytes);
    for (int nth = 1; nth <= 4; nth *= 2) {
        Ext4::Rmdir("/conc");
        expect(Ext4::Mkdir("/conc", 0755) == 0, "mkdir /conc", 0);
        const int per = 32 / nth;
        static cjob jobs[64]; pthread_t th[64];
        uint64_t wr0 = g_wr_calls, rd0 = g_rd_calls;
        uint64_t t0 = now_us();
        for (int i = 0; i < nth; i++) { jobs[i] = cjob{i, per, bytes, 0, 0}; pthread_create(&th[i], nullptr, cwriter, &jobs[i]); }
        for (int i = 0; i < nth; i++) pthread_join(th[i], nullptr);
        uint64_t us = now_us() - t0;
        uint64_t wr = g_wr_calls - wr0, rd = g_rd_calls - rd0;
        printf("  .. %d threads: %llu us, %llu files/s, writes=%llu reads=%llu\n",
               nth, (unsigned long long)us,
               (unsigned long long)(32ull * 1000000ull / (us ? us : 1)),
               (unsigned long long)wr, (unsigned long long)rd);
        char p[96];
        for (int i = 0; i < nth; i++)
            for (int k = 0; k < per; k++) { snprintf(p, sizeof(p), "/conc/t%d_f%d", i, k); Ext4::Unlink(p); }
        Ext4::Rmdir("/conc");
    }
}

// append: N threads each append many chunks to THEIR OWN pre-created file through the pure data
// path (WriteFd append=true). no namespace op, no kls - this is exactly what per-inode locks must
// let run at once, and what the single global token serialized. each file's bytes are verified at
// the end, so a lost update / cross-write is caught. e2fsck (by run.sh) judges the metadata.
struct ajob { int tid; int chunks; uint32_t bytes; int fail; uint64_t us; };
static void* appender(void* arg) {
    ajob* j = (ajob*)arg;
    uint64_t t0 = now_us();
    uint8_t* b = (uint8_t*)malloc(j->bytes);
    if (!b) { j->fail++; return nullptr; }
    char p[128];
    snprintf(p, sizeof(p), "/app/t%d.bin", j->tid);
    int fd = Ext4::Open(p, 2);                       // 2 = write-only
    if (fd < 0) { printf("  FAIL t%d open %s fd=%d\n", j->tid, p, fd); j->fail++; free(b); return nullptr; }
    for (int c = 0; c < j->chunks; c++) {
        uint32_t tag = (uint32_t)(j->tid * 1000000 + c);
        fill_bytes(b, j->bytes, tag);
        int w = Ext4::WriteFd(fd, 0, true, 0, b, j->bytes);   // append
        if (w != (int)j->bytes) { printf("  FAIL t%d append c%d rc=%d\n", j->tid, c, w); j->fail++; break; }
    }
    Ext4::Close(fd);
    free(b);
    j->us = now_us() - t0;
    return nullptr;
}

static void phase_append(int nth, int chunks, uint32_t bytes) {
    printf("== append (%d threads x %d chunks x %u B)\n", nth, chunks, bytes);
    Ext4::Rmdir("/app");
    expect(Ext4::Mkdir("/app", 0755) == 0, "mkdir /app", 0);
    char p[128];
    // pre-create each thread's file so the appenders take only the data path
    for (int i = 0; i < nth && i < 64; i++) {
        uint8_t z = 0;
        snprintf(p, sizeof(p), "/app/t%d.bin", i);
        if (Ext4::WriteFile(p, &z, 0) != 0) { printf("  FAIL precreate %s\n", p); g_fail++; }
    }
    static ajob jobs[64]; pthread_t th[64];
    int started = 0;
    for (int i = 0; i < nth && i < 64; i++) {
        jobs[i] = ajob{i, chunks, bytes, 0, 0};
        if (pthread_create(&th[i], nullptr, appender, &jobs[i]) == 0) started++;
        else printf("  FAIL pthread_create %d\n", i);
    }
    int fails = 0;
    for (int i = 0; i < started; i++) { pthread_join(th[i], nullptr); fails += jobs[i].fail; }
    expect(fails == 0, "every appender wrote every chunk", fails);
    // verify each file's size and bytes
    int bad = 0;
    uint8_t* rd = (uint8_t*)malloc((size_t)chunks * bytes);
    for (int i = 0; i < started; i++) {
        snprintf(p, sizeof(p), "/app/t%d.bin", i);
        uint32_t total = (uint32_t)chunks * bytes;
        int r = Ext4::ReadWholeFile(p, rd, total);
        if (r != (int)total) { printf("  FAIL t%d size %d != %u\n", i, r, total); bad++; continue; }
        for (int c = 0; c < chunks; c++) {
            int at = check_bytes(rd + (size_t)c * bytes, bytes, (uint32_t)(i * 1000000 + c));
            if (at >= 0) { printf("  FAIL t%d chunk %d byte %d\n", i, c, at); bad++; break; }
        }
    }
    free(rd);
    expect(bad == 0, "every appended file intact", bad);
    for (int i = 0; i < started; i++) { snprintf(p, sizeof(p), "/app/t%d.bin", i); Ext4::Unlink(p); }
    Ext4::Rmdir("/app");
}

// xa: the exact shape of src/userprogs/ext4test.c's appender check, which flakes ~1/20 with
// "xa record torn" in QEMU. N appender threads write 512-byte self-checking records with O_APPEND
// through ONE shared fd, and a reader thread repeatedly fstat()s the file, then pread()s the last
// few whole records and validates each. The reader only ever looks at whole records that lie
// entirely below the st_size it just read, so the append path must make a record's bytes visible
// with (not after) the size that covers it: the test's contract is "st_size grew => the appended
// record is already readable". A failure here is the same bug, in seconds instead of a boot.
struct xajob { int tid; int iters; int fail; uint64_t us; };
static volatile int g_xa_done = 0;
static volatile int g_xa_fail = 0;
static int g_xa_nw = 1;          // writers, for the reader's sanity bound
static int g_xa_fd = -1;
static const uint32_t XA_REC = 512;
static void xa_fill(uint8_t* b, uint32_t idx, uint32_t ver) {
    uint32_t* w = (uint32_t*)b;
    w[0] = 0xE4E40000u ^ idx; w[1] = idx; w[2] = ver; w[3] = 0;
    for (uint32_t i = 16; i < XA_REC; i++) b[i] = (uint8_t)(idx * 3u + ver * 5u + i);
}
// 0 valid, 1 all zero, -1 torn (same as ext4test.c's rec_check)
static int xa_check(const uint8_t* b, uint32_t idx) {
    const uint32_t* w = (const uint32_t*)b;
    int zero = 1;
    for (uint32_t i = 0; i < XA_REC; i++) if (b[i]) { zero = 0; break; }
    if (zero) return 1;
    if (w[0] != (0xE4E40000u ^ idx) || w[1] != idx || w[3] != 0) return -1;
    uint32_t ver = w[2];
    for (uint32_t i = 16; i < XA_REC; i++) if (b[i] != (uint8_t)(idx * 3u + ver * 5u + i)) return -1;
    return 0;
}
static void* xa_writer(void* arg) {
    xajob* j = (xajob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t rec[XA_REC];
    uint32_t seq = 0;
    while (!g_xa_done && seq < (uint32_t)j->iters) {
        xa_fill(rec, (uint32_t)((j->tid << 24) | seq), 7);
        int w = Ext4::WriteFd(g_xa_fd, 0, true, 0, rec, XA_REC);   // O_APPEND piece
        if (w != (int)XA_REC) { j->fail++; g_xa_fail = 1; break; }
        seq++;
        if ((seq & 7) == 0) sched_yield();
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void* xa_reader(void* arg) {
    xajob* j = (xajob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t b[8 * XA_REC];
    uint64_t last = 0;
    while (!g_xa_done && !g_xa_fail) {
        Ext4Inode in;
        if (Ext4::StatByFd(g_xa_fd, &in) != 0) { j->fail++; g_xa_fail = 1; break; }
        uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
        if (sz < last) { j->fail++; printf("  FAIL xa size shrank %llu < %llu\n",
                                           (unsigned long long)sz, (unsigned long long)last); g_xa_fail = 1; break; }
        if (sz % XA_REC) { j->fail++; g_xa_fail = 1; break; }
        last = sz;
        if (sz >= XA_REC) {
            uint64_t n = sz / XA_REC, first = n > 8 ? n - 8 : 0;
            int r = Ext4::PReadFd(g_xa_fd, first * XA_REC, b, (uint32_t)((n - first) * XA_REC));
            if (r != (int)((n - first) * XA_REC)) { j->fail++; g_xa_fail = 1; break; }
            for (uint64_t i = 0; i < n - first; i++) {
                const uint32_t* w = (const uint32_t*)(b + i * XA_REC);
                if (xa_check(b + i * XA_REC, w[1]) != 0 || (w[1] >> 24) >= (uint32_t)g_xa_nw) {
                    printf("  FAIL xa record torn idx=%llu w1=0x%08X\n",
                           (unsigned long long)(first + i), w[1]);
                    j->fail++; g_xa_fail = 1; break;
                }
            }
        }
        j->iters++;
        sched_yield();
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void phase_xa(int nw, int iters) {
    if (nw < 1) nw = 1;
    if (nw > 8) nw = 2;
    if (iters < 1) iters = 1;
    printf("== xa (%d append writers x %d records + a size-then-tail reader, 512 B records)\n", nw, iters);
    Ext4::Rmdir("/xad");
    expect(Ext4::Mkdir("/xad", 0755) == 0, "mkdir /xad", 0);
    uint8_t z = 0;
    expect(Ext4::WriteFile("/xad/xa.dat", &z, 0) == 0, "create empty xa.dat", 0);
    g_xa_fd = Ext4::Open("/xad/xa.dat", 2);   // 2 = writable; the append is WriteFd's flag, not the fd's
    if (g_xa_fd < 0) { printf("  FAIL open xa.dat\n"); g_fail++; Ext4::Rmdir("/xad"); return; }
    g_xa_done = 0; g_xa_fail = 0; g_xa_nw = nw;
    static xajob jobs[16]; pthread_t th[16];
    int started = 0;
    for (int i = 0; i < nw; i++) {
        jobs[i] = xajob{i, iters, 0, 0};
        if (pthread_create(&th[i], nullptr, xa_writer, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    jobs[nw] = xajob{nw, 0, 0, 0};
    if (pthread_create(&th[nw], nullptr, xa_reader, &jobs[nw]) == 0) started++;
    int fails = 0;
    for (int i = 0; i < started && i < nw; i++) { pthread_join(th[i], nullptr); fails += jobs[i].fail; }
    g_xa_done = 1;
    pthread_join(th[nw], nullptr);
    fails += jobs[nw].fail;
    expect(fails == 0, "every appended record visible the moment st_size covers it", fails);
    // final size: whole records, and exactly what the writers claim they wrote
    Ext4Inode in;
    Ext4::StatByFd(g_xa_fd, &in);
    uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    printf("  .. final size %llu B (%llu records)\n", (unsigned long long)sz, (unsigned long long)(sz / XA_REC));
    Ext4::Close(g_xa_fd); g_xa_fd = -1;
    Ext4::Rmdir("/xad");
}

// dcrace: the data block cache under concurrent rewrites. A file of DCR_NB blocks;
// writer w rewrites random runs of the blocks it owns (b % nw == w) with a new version, and publishes
// the version per block AFTER WriteFd returned. Every 8-byte word of a block is (block << 32 | ver).
// Readers (a 4 KiB sequential streamer that trips the read-ahead windows, a random sub-block reader,
// a random 8-block run reader) sample the published version of each block BEFORE their read and
// require every word they get to carry the right block and a version >= that sample: a stale cache
// slot or window would hand back an older version. At the end every block must read back exactly
// its last published version (a missed update would stay stale forever). Run with
// EXT4HOST_CMDLINE=kurono.ext4.dcbreak=1 (DevWrite does not update the cache) it must FAIL.
#define DCR_NB 768u
static uint32_t g_dcr_pub[DCR_NB];
static uint32_t g_dcr_ver = 0;
static volatile int g_dcr_done = 0, g_dcr_fail = 0;
static int g_dcr_fd = -1;
static int g_dcr_nw = 2;
static uint32_t g_dcr_bs = 0;
struct dcrjob { int id; int kind; uint64_t ops; };
static void dcr_fill_blk(uint8_t* b, uint32_t blk, uint32_t ver) {
    uint64_t* w = (uint64_t*)b;
    for (uint32_t i = 0; i < g_dcr_bs / 8; i++) w[i] = ((uint64_t)blk << 32) | ver;
}
// check the words of block blk in [boff, boff+n) (8-byte aligned)
static bool dcr_check(const uint8_t* p, uint32_t blk, uint32_t boff, uint32_t n, uint32_t minver, const char* who) {
    const uint64_t* w = (const uint64_t*)p;
    for (uint32_t i = 0; i < n / 8; i++) {
        uint32_t b = (uint32_t)(w[i] >> 32), v = (uint32_t)w[i];
        if (b != blk || v < minver) {
            if (!__atomic_exchange_n(&g_dcr_fail, 1, __ATOMIC_RELAXED))
                printf("  FAIL dcrace %s: block %u off %u word=(blk %u, ver %u) want ver >= %u\n",
                       who, blk, boff + i * 8, b, v, minver);
            return false;
        }
    }
    return true;
}
static uint32_t dcr_rand(uint64_t* s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)(*s >> 11); }
static void* dcr_writer(void* arg) {
    dcrjob* j = (dcrjob*)arg;
    uint64_t rs = 0x9E3779B97F4A7C15ull * (uint64_t)(j->id + 1);
    static __thread uint8_t buf[4 * 4096];
    while (!g_dcr_done && !g_dcr_fail) {
        uint32_t n = 1 + dcr_rand(&rs) % 4;
        uint32_t b0 = (dcr_rand(&rs) % (DCR_NB / g_dcr_nw)) * g_dcr_nw + (uint32_t)j->id;
        // a run of this writer's blocks only: b0, b0+nw, ... would not be contiguous, so write
        // n single-block pieces in one go when nw > 1, or a contiguous run when nw == 1
        uint32_t ver = __atomic_add_fetch(&g_dcr_ver, 1, __ATOMIC_RELAXED);
        if (g_dcr_nw == 1 && b0 + n <= DCR_NB) {
            for (uint32_t k = 0; k < n; k++) dcr_fill_blk(buf + k * g_dcr_bs, b0 + k, ver);
            int r = Ext4::WriteFd(g_dcr_fd, 0, false, (uint64_t)b0 * g_dcr_bs, buf, n * g_dcr_bs);
            if (r != (int)(n * g_dcr_bs)) { g_dcr_fail = 1; printf("  FAIL dcrace write %d\n", r); break; }
            for (uint32_t k = 0; k < n; k++) __atomic_store_n(&g_dcr_pub[b0 + k], ver, __ATOMIC_RELEASE);
        } else {
            dcr_fill_blk(buf, b0, ver);
            int r = Ext4::WriteFd(g_dcr_fd, 0, false, (uint64_t)b0 * g_dcr_bs, buf, g_dcr_bs);
            if (r != (int)g_dcr_bs) { g_dcr_fail = 1; printf("  FAIL dcrace write %d\n", r); break; }
            __atomic_store_n(&g_dcr_pub[b0], ver, __ATOMIC_RELEASE);
        }
        j->ops++;
    }
    return nullptr;
}
static void* dcr_reader(void* arg) {
    dcrjob* j = (dcrjob*)arg;
    uint64_t rs = 0xD1B54A32D192ED03ull * (uint64_t)(j->id + 7);
    static __thread uint8_t buf[8 * 4096];
    static __thread uint32_t pre[64];
    const uint32_t bs = g_dcr_bs;
    uint32_t seq = 0;
    while (!g_dcr_done && !g_dcr_fail) {
        uint64_t off; uint32_t len;
        if (j->kind == 0) {                       // sequential 4 KiB streamer
            off = (uint64_t)seq * 4096u;
            len = 4096u;
            seq = (seq + 1) % (DCR_NB * bs / 4096u);
        } else if (j->kind == 1) {                // random sub-block piece, 8-byte aligned
            uint32_t b = dcr_rand(&rs) % DCR_NB;
            uint32_t o = (dcr_rand(&rs) % (bs / 8)) * 8;
            uint32_t mx = bs - o;
            len = 8 * (1 + dcr_rand(&rs) % (mx / 8));
            off = (uint64_t)b * bs + o;
        } else {                                  // random 8-block run
            uint32_t b = dcr_rand(&rs) % (DCR_NB - 8);
            off = (uint64_t)b * bs;
            len = 8 * bs;
        }
        uint32_t fb = (uint32_t)(off / bs), lb = (uint32_t)((off + len - 1) / bs);
        for (uint32_t b = fb; b <= lb; b++) pre[b - fb] = __atomic_load_n(&g_dcr_pub[b], __ATOMIC_ACQUIRE);
        int r = Ext4::PReadFd(g_dcr_fd, off, buf, len);
        if (r != (int)len) { if (!__atomic_exchange_n(&g_dcr_fail, 1, __ATOMIC_RELAXED)) printf("  FAIL dcrace read %d\n", r); break; }
        static const char* nm[3] = { "streamer", "sub-block", "run" };
        for (uint32_t b = fb; b <= lb; b++) {
            uint64_t lo = (uint64_t)b * bs > off ? (uint64_t)b * bs : off;
            uint64_t hi = (uint64_t)(b + 1) * bs < off + len ? (uint64_t)(b + 1) * bs : off + len;
            if (!dcr_check(buf + (lo - off), b, (uint32_t)(lo - (uint64_t)b * bs), (uint32_t)(hi - lo), pre[b - fb], nm[j->kind])) break;
        }
        j->ops++;
    }
    return nullptr;
}
static void phase_dcrace(int nw, int ms) {
    if (nw < 1 || nw > 4) nw = 2;
    if (ms < 100) ms = 2000;
    g_dcr_bs = Ext4::BlockSize();
    printf("== dcrace (%d writers rewrite a %u-block file, 3 readers check versions, %d ms)\n", nw, DCR_NB, ms);
    Ext4::Unlink("/dcr/f.dat"); Ext4::Rmdir("/dcr");
    expect(Ext4::Mkdir("/dcr", 0755) == 0, "mkdir /dcr", 0);
    uint8_t z = 0;
    expect(Ext4::WriteFile("/dcr/f.dat", &z, 0) == 0, "create empty f.dat", 0);
    g_dcr_fd = Ext4::Open("/dcr/f.dat", 2);
    if (g_dcr_fd < 0) { printf("  FAIL open f.dat\n"); g_fail++; return; }
    static uint8_t blk[4096];
    bool ok = true;
    for (uint32_t b = 0; b < DCR_NB && ok; b++) {
        dcr_fill_blk(blk, b, 0);
        ok = Ext4::WriteFd(g_dcr_fd, 0, false, (uint64_t)b * g_dcr_bs, blk, g_dcr_bs) == (int)g_dcr_bs;
        g_dcr_pub[b] = 0;
    }
    expect(ok, "file written with version 0", 0);
    g_dcr_ver = 0; g_dcr_done = 0; g_dcr_fail = 0; g_dcr_nw = nw;
    static dcrjob jobs[8]; pthread_t th[8];
    int n = 0;
    for (int i = 0; i < nw; i++) { jobs[n] = dcrjob{i, 0, 0}; pthread_create(&th[n], nullptr, dcr_writer, &jobs[n]); n++; }
    for (int k = 0; k < 3; k++) { jobs[n] = dcrjob{k, k, 0}; pthread_create(&th[n], nullptr, dcr_reader, &jobs[n]); n++; }
    usleep((useconds_t)ms * 1000u);
    g_dcr_done = 1;
    for (int i = 0; i < n; i++) pthread_join(th[i], nullptr);
    printf("  .. writes %llu, streamer %llu, sub-block %llu, run %llu reads\n",
           (unsigned long long)(jobs[0].ops + (nw > 1 ? jobs[1].ops : 0)),
           (unsigned long long)jobs[nw].ops, (unsigned long long)jobs[nw + 1].ops, (unsigned long long)jobs[nw + 2].ops);
    expect(!g_dcr_fail, "no reader saw a version older than the one published before its read", g_dcr_fail);
    // the final state: every block exactly its last published version
    int stale = 0;
    for (uint32_t b = 0; b < DCR_NB; b++) {
        int r = Ext4::PReadFd(g_dcr_fd, (uint64_t)b * g_dcr_bs, blk, g_dcr_bs);
        const uint64_t* w = (const uint64_t*)blk;
        if (r != (int)g_dcr_bs || w[0] != (((uint64_t)b << 32) | g_dcr_pub[b])) {
            if (stale++ < 4) printf("  FAIL dcrace final block %u reads ver %u, published %u\n", b, (uint32_t)w[0], g_dcr_pub[b]);
        }
    }
    expect(stale == 0, "every block reads back its last published version", stale);
    Ext4::Close(g_dcr_fd); g_dcr_fd = -1;
    expect(Ext4::Unlink("/dcr/f.dat") == 0 && Ext4::Rmdir("/dcr") == 0, "remove /dcr", 0);
}

// winfrag: a file appended one block at a time
// while another file takes the block right after each exhausted window, so every new window lands
// non-adjacent and the inline root fills: [w1][w2][w3][unwritten]. The next append converts part
// of that last window with the "fold left" room credit. Checks after every append: the inode's
// i_generation and i_file_acl_lo never change (they sit right after i_block in the inode), the
// file reads back, and e2fsck (run.sh) is clean.
static void phase_winfrag(int cycles) {
    if (cycles < 1) cycles = 4;
    const uint32_t bs = Ext4::BlockSize();
    printf("== winfrag (%d windows exhausted with a 1-block file after each, %u B blocks)\n", cycles, bs);
    Ext4::Rmdir("/wf");
    expect(Ext4::Mkdir("/wf", 0755) == 0, "mkdir /wf", 0);
    uint8_t z = 0;
    expect(Ext4::WriteFile("/wf/f.dat", &z, 0) == 0, "create empty f.dat", 0);
    int fd = Ext4::Open("/wf/f.dat", 2);
    if (fd < 0) { printf("  FAIL open\n"); g_fail++; return; }
    static uint8_t blk[4096];
    Ext4Inode in0;
    Ext4::StatByFd(fd, &in0);
    const uint32_t gen0 = in0.i_generation;
    int bad = 0;
    uint32_t nblk = 0;
    for (int c = 0; c < cycles && !bad; c++) {
        for (int k = 0; k < 64 && !bad; k++) {
            memset(blk, (int)(0x30 + (nblk % 64)), bs);
            int w = Ext4::WriteFd(fd, 0, true, 0, blk, bs);
            if (w != (int)bs) { printf("  FAIL append %u: %d\n", nblk, w); bad++; break; }
            nblk++;
            Ext4Inode in;
            Ext4::StatByFd(fd, &in);
            const Ext4ExtentHeader* h = (const Ext4ExtentHeader*)in.i_block;
            if (in.i_file_acl_lo != 0 || in.i_generation != gen0) {
                printf("  FAIL after append %u (entries %u): i_file_acl_lo=0x%X i_generation=0x%X (was 0x%X)\n",
                       nblk, h->eh_entries, in.i_file_acl_lo, in.i_generation, gen0);
                bad++;
            }
        }
        char nm[32];
        snprintf(nm, sizeof nm, "/wf/g%d", c);
        memset(blk, 0x77, bs);
        expect(Ext4::WriteFile(nm, blk, bs) == (int)bs, "1-block spacer file", 0);
    }
    // a few more appends into the last window (the full-root case)
    for (int k = 0; k < 4 && !bad; k++) {
        memset(blk, (int)(0x30 + (nblk % 64)), bs);
        if (Ext4::WriteFd(fd, 0, true, 0, blk, bs) != (int)bs) { bad++; break; }
        nblk++;
        Ext4Inode in;
        Ext4::StatByFd(fd, &in);
        const Ext4ExtentHeader* h = (const Ext4ExtentHeader*)in.i_block;
        if (in.i_file_acl_lo != 0 || in.i_generation != gen0) {
            printf("  FAIL after append %u (entries %u): i_file_acl_lo=0x%X i_generation=0x%X (was 0x%X)\n",
                   nblk, h->eh_entries, in.i_file_acl_lo, in.i_generation, gen0);
            bad++;
        }
    }
    expect(bad == 0, "inode fields after i_block untouched by every append", bad);
    int rb = 0;
    for (uint32_t b = 0; b < nblk; b++) {
        int r = Ext4::PReadFd(fd, (uint64_t)b * bs, blk, bs);
        if (r != (int)bs || blk[0] != (uint8_t)(0x30 + (b % 64)) || blk[bs - 1] != (uint8_t)(0x30 + (b % 64))) {
            if (rb++ < 3) printf("  FAIL read back block %u: r=%d byte 0x%02X\n", b, r, blk[0]);
        }
    }
    expect(rb == 0, "every appended block reads back", rb);
    Ext4::Close(fd);
}

// uwwrite: write one block into a file whose UNWRITTEN extents were made by Linux's
// tools (debugfs fallocate), then read it back. arg n = the logical block. A Linux-preallocated
// file with more than 4 extents has them in a leaf block (depth >= 1), which the driver's inline
// window code does not convert: the bytes must still come back, or the write must fail.
static void phase_uwwrite(int lblk) {
    const uint32_t bs = Ext4::BlockSize();
    printf("== uwwrite (one block at logical %d of /uw.dat, %u B blocks)\n", lblk, bs);
    int fd = Ext4::Open("/uw.dat", 2);
    if (fd < 0) { printf("  FAIL open /uw.dat\n"); g_fail++; return; }
    Ext4Inode in;
    Ext4::StatByFd(fd, &in);
    const Ext4ExtentHeader* h = (const Ext4ExtentHeader*)in.i_block;
    printf("  .. root depth %u entries %u, size %u\n", h->eh_depth, h->eh_entries, in.i_size_lo);
    static uint8_t b[4096], r[4096];
    memset(b, 0xAB, bs);
    int w = Ext4::WriteFd(fd, 0, false, (uint64_t)lblk * bs, b, bs);
    printf("  .. write returned %d\n", w);
    memset(r, 0x11, bs);
    int n = Ext4::PReadFd(fd, (uint64_t)lblk * bs, r, bs);
    printf("  .. read returned %d, first byte 0x%02X\n", n, r[0]);
    expect(w < 0 || (n == (int)bs && r[0] == 0xAB && r[bs - 1] == 0xAB),
           "a write into an unwritten extent reads back (or the write fails)", r[0]);
    Ext4::Close(fd);
}

// smallfiles: N files made the way the syscall layer makes them (create empty, then
// one 4 KiB write through an fd at offset 0, close). Leaves them in place so the caller can count
// the blocks they hold (dumpe2fs free blocks / debugfs ex) after unmount.
static void phase_smallfiles(int n) {
    if (n < 1) n = 100;
    const uint32_t bs = Ext4::BlockSize();
    printf("== smallfiles (%d files, one 4 KiB fd write each, %u B blocks)\n", n, bs);
    Ext4::Mkdir("/sf", 0755);
    static uint8_t b[4096];
    memset(b, 0x5A, sizeof b);
    int bad = 0;
    for (int i = 0; i < n; i++) {
        char nm[32];
        snprintf(nm, sizeof nm, "/sf/f%d", i);
        uint8_t z = 0;
        if (Ext4::WriteFile(nm, &z, 0) != 0) { bad++; continue; }
        int fd = Ext4::Open(nm, 2);
        if (fd < 0) { bad++; continue; }
        if (Ext4::WriteFd(fd, 0, false, 0, b, 4096) != 4096) bad++;
        Ext4::Close(fd);
    }
    expect(bad == 0, "every small file written", bad);
}

// umreap: a file is unlinked while still open, so the Unmount that ends
// the phase reaps it (ic_release -> ReapInode under its own E4JbdTxGuard) while Unmount already
// holds the transaction lock. Run with kurono.ext4.journal=1 and look for
// "object lock released by a non-holder" in the output: a nested guard must not drop Unmount's hold.
static void phase_umreap() {
    printf("== umreap (open + unlink, then Unmount reaps it)\n");
    static uint8_t b[8192];
    memset(b, 0x6B, sizeof b);
    Ext4::Unlink("/umr.bin");
    expect(Ext4::WriteFile("/umr.bin", b, sizeof b) == (int)sizeof b, "write umr.bin", 0);
    int fd = Ext4::Open("/umr.bin", 1);
    expect(fd >= 0, "open umr.bin", fd);
    expect(Ext4::Unlink("/umr.bin") == 0, "unlink while open", 0);
    // fd left open on purpose: Unmount drains it and reaps the inode
}

// xaapp: a flake reproducer that the plain xa test cannot hit, because a sequential
// append to one file keeps extents adjacent and merges, so the tree stays at depth 0.
// with 20 threads xa.dat's blocks are not adjacent, so the tree reaches depth 1 or 2 and
// splits a leaf. churner threads allocate and free between appends to force that layout;
// a reader fstat then pread of the tail catches a torn record, zeroes inside st_size.
// every record visible below st_size must read back whole.
struct xaajob { int tid; uint32_t iters; int fail; };
static volatile int g_xaa_stop = 0, g_xaa_nw = 1;
static int g_xaa_fd = -1;
static void* xaa_writer(void* arg) {
    xaajob* j = (xaajob*)arg;
    static __thread uint8_t rec[XA_REC];
    uint32_t seq = 0;
    while (!g_xaa_stop && seq < j->iters) {
        xa_fill(rec, (uint32_t)(((uint32_t)j->tid << 24) | seq), 7);
        int w = Ext4::WriteFd(g_xaa_fd, 0, true, 0, rec, XA_REC);
        if (w != (int)XA_REC) { j->fail++; break; }
        seq++;
        if ((seq & 3) == 0) sched_yield();
    }
    return nullptr;
}
static void* xaa_churner(void* arg) {
    (void)arg;
    uint8_t b[3000];
    uint32_t n = 0;
    char p[64];
    while (!g_xaa_stop) {
        snprintf(p, sizeof(p), "/xac/c%u.bin", n++);
        Ext4::WriteFile(p, b, sizeof(b));
        Ext4::Unlink(p);
        sched_yield();
    }
    return nullptr;
}
static void* xaa_reader(void* arg) {
    xaajob* j = (xaajob*)arg;
    static __thread uint8_t b[8 * XA_REC];
    uint64_t last = 0;
    while (!g_xaa_stop && !j->fail) {
        Ext4Inode in;
        if (Ext4::StatByFd(g_xaa_fd, &in) != 0) { j->fail++; break; }
        uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
        if (sz < last || (sz % XA_REC)) { j->fail++; break; }
        last = sz;
        if (sz >= XA_REC) {
            uint64_t n = sz / XA_REC, first = n > 8 ? n - 8 : 0;
            int r = Ext4::PReadFd(g_xaa_fd, first * XA_REC, b, (uint32_t)((n - first) * XA_REC));
            if (r != (int)((n - first) * XA_REC)) { j->fail++; break; }
            for (uint64_t i = 0; i < n - first; i++) {
                const uint32_t* w = (const uint32_t*)(b + i * XA_REC);
                if (xa_check(b + i * XA_REC, w[1]) != 0 || (w[1] >> 24) >= (uint32_t)g_xaa_nw) {
                    printf("  .. xaa torn idx=%llu w1=0x%08X (a hole inside st_size)\n",
                           (unsigned long long)(first + i), w[1]);
                    j->fail++;
                    break;
                }
            }
        }
        sched_yield();
    }
    return nullptr;
}
static void phase_xaapp(int nw, uint32_t iters) {
    if (nw < 1) nw = 1;
    if (nw > 4) nw = 4;
    if (iters < 1) iters = 1;
    printf("== xaapp (%d append writers x %u records + 2 churners + a size-then-tail reader)\n", nw, iters);
    Ext4::Rmdir("/xad"); Ext4::Rmdir("/xac");
    expect(Ext4::Mkdir("/xad", 0755) == 0, "mkdir /xad", 0);
    expect(Ext4::Mkdir("/xac", 0755) == 0, "mkdir /xac", 0);
    uint8_t z = 0;
    expect(Ext4::WriteFile("/xad/xa.dat", &z, 0) == 0, "create empty xa.dat", 0);
    g_xaa_fd = Ext4::Open("/xad/xa.dat", 2);
    if (g_xaa_fd < 0) { printf("  FAIL open xa.dat\n"); g_fail++; Ext4::Rmdir("/xad"); Ext4::Rmdir("/xac"); return; }
    g_xaa_stop = 0; g_xaa_nw = nw;
    static xaajob jobs[8]; pthread_t th[8];
    int n = 0;
    for (int i = 0; i < nw; i++) {
        jobs[n] = xaajob{i, iters, 0};
        pthread_create(&th[n], nullptr, xaa_writer, &jobs[n]);
        n++;
    }
    pthread_create(&th[n++], nullptr, xaa_churner, nullptr);
    pthread_create(&th[n++], nullptr, xaa_churner, nullptr);
    const int rj = n;
    jobs[rj] = xaajob{nw, 0, 0};
    pthread_create(&th[n++], nullptr, xaa_reader, &jobs[rj]);
    for (int i = 0; i < nw; i++) pthread_join(th[i], nullptr);
    g_xaa_stop = 1;
    for (int i = nw; i < n; i++) pthread_join(th[i], nullptr);
    int fails = jobs[rj].fail;
    Ext4Inode in;
    Ext4::StatByFd(g_xaa_fd, &in);
    uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    const Ext4ExtentHeader* eh = (const Ext4ExtentHeader*)in.i_block;
    printf("  .. final size %llu B, tree depth %u\n",
           (unsigned long long)sz, eh->eh_depth);
    expect(fails == 0, "no hole inside st_size (block-stored tree read under the inode lock)", fails);
    Ext4::Close(g_xaa_fd); g_xaa_fd = -1;
    Ext4::Rmdir("/xad"); Ext4::Rmdir("/xac");
}

// openrace: the resolve and acquire steps in Open race with unlink. Open resolves the whole path (its
// final component included) and only then acquires the shared inode. A concurrent unlink in that
// window could DropLink the victim inode, run ReapInode (free its blocks and clear its inode bit) and
// let AllocInode reissue that ino to a new file. Open would then hand back an fd onto the other file.
static const uint32_t ORC_VSIZE = 1024, ORC_CSIZE = 3000;
static volatile int g_orc_stop = 0;
static volatile int g_orc_opened = 0;
struct orcjob { int tid; uint32_t iters; int fail; };
static void orc_fill(uint8_t* b, uint32_t n, uint8_t tag) {
    for (uint32_t i = 0; i < n; i++) b[i] = (uint8_t)(tag + (i * 5u) + (i >> 7));
}
static int orc_all(const uint8_t* b, uint32_t n, uint8_t tag) {
    for (uint32_t i = 0; i < n; i++) if (b[i] != (uint8_t)(tag + (i * 5u) + (i >> 7))) return 0;
    return 1;
}
static void* orc_victim(void*) {
    static __thread uint8_t b[ORC_VSIZE];
    orc_fill(b, ORC_VSIZE, 0xA5);
    while (!g_orc_stop) {
        Ext4::WriteFile("/orc/v.bin", b, ORC_VSIZE);
        Ext4::Unlink("/orc/v.bin");
        sched_yield();
    }
    return nullptr;
}
static void* orc_churner(void* arg) {
    orcjob* j = (orcjob*)arg;
    static __thread uint8_t b[ORC_CSIZE];
    orc_fill(b, ORC_CSIZE, 0x11 + (uint8_t)j->tid);
    uint32_t n = 0;
    char p[64];
    while (!g_orc_stop) {
        snprintf(p, sizeof(p), "/orc/c%d_%u.bin", j->tid, n++);
        Ext4::WriteFile(p, b, ORC_CSIZE);
        Ext4::Unlink(p);
        sched_yield();
    }
    return nullptr;
}
static void* orc_reader(void* arg) {
    orcjob* j = (orcjob*)arg;
    static __thread uint8_t b[ORC_VSIZE];
    for (uint32_t i = 0; i < j->iters && !g_orc_stop && !j->fail; i++) {
        int fd = Ext4::Open("/orc/v.bin", 0);
        if (fd < 0) { sched_yield(); continue; }        // ENOENT is a legal outcome of the churn
        __atomic_add_fetch(&g_orc_opened, 1, __ATOMIC_RELAXED);
        Ext4Inode in;
        if (Ext4::StatByFd(fd, &in) == 0) {
            uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
            if (sz != 0 && sz != ORC_VSIZE) {
                printf("  FAIL openrace: fd opened a different inode (size %llu, want 0 or %u)\n",
                       (unsigned long long)sz, ORC_VSIZE);
                j->fail = 1;
            } else if (sz == ORC_VSIZE) {
                int r = Ext4::Read(fd, b, ORC_VSIZE);
                if (r != (int)ORC_VSIZE || !orc_all(b, ORC_VSIZE, 0xA5)) {
                    printf("  FAIL openrace: victim fd read wrong bytes (r=%d)\n", r);
                    j->fail = 1;
                }
            }
        }
        Ext4::Close(fd);
        sched_yield();
    }
    return nullptr;
}
static void phase_openrace(int nr, uint32_t iters) {
    if (nr < 1) nr = 1;
    if (nr > 4) nr = 4;
    if (iters < 1) iters = 1;
    printf("== openrace (%d readers + 1 victim churn + 2 churners: Open must never attach a recycled ino)\n", nr);
    Ext4::Rmdir("/orc");
    expect(Ext4::Mkdir("/orc", 0755) == 0, "mkdir /orc", 0);
    g_orc_stop = 0; g_orc_opened = 0;
    static orcjob jobs[16]; pthread_t th[16];
    int n = 0;
    pthread_create(&th[n], nullptr, orc_victim, nullptr); n++;
    for (int i = 0; i < 2; i++) { jobs[n] = orcjob{i, 0, 0}; pthread_create(&th[n], nullptr, orc_churner, &jobs[n]); n++; }
    const int rbase = n;
    for (int i = 0; i < nr; i++) {
        jobs[n] = orcjob{i + 2, iters, 0};
        pthread_create(&th[n], nullptr, orc_reader, &jobs[n]); n++;
    }
    int fails = 0;
    for (int i = 0; i < nr; i++) pthread_join(th[rbase + i], nullptr);
    for (int i = 0; i < nr; i++) fails += jobs[rbase + i].fail;
    g_orc_stop = 1;
    for (int i = 0; i < rbase; i++) pthread_join(th[i], nullptr);
    printf("  .. %d successful opens observed during churn\n", g_orc_opened);
    expect(fails == 0, "Open never hands back an fd onto a recycled inode", fails);
    Ext4::Rmdir("/orc");
}

// append scaling: the same total append work at 1/2/4 threads.
static void phase_append_scale(uint32_t bytes) {
    printf("== append-scale (%u B, 32 files total)\n", bytes);
    for (int nth = 1; nth <= 4; nth *= 2) {
        Ext4::Rmdir("/app");
        expect(Ext4::Mkdir("/app", 0755) == 0, "mkdir /app", 0);
        char p[128];
        for (int i = 0; i < nth; i++) { uint8_t z = 0; snprintf(p, sizeof(p), "/app/t%d.bin", i); Ext4::WriteFile(p, &z, 0); }
        const int per = 32 / nth;
        static ajob jobs[64]; pthread_t th[64];
        uint64_t t0 = now_us();
        for (int i = 0; i < nth; i++) { jobs[i] = ajob{i, per, bytes, 0, 0}; pthread_create(&th[i], nullptr, appender, &jobs[i]); }
        for (int i = 0; i < nth; i++) pthread_join(th[i], nullptr);
        uint64_t us = now_us() - t0;
        printf("  .. %d threads: %llu us, %llu MB/s\n", nth, (unsigned long long)us,
               (unsigned long long)((uint64_t)32 * bytes * 1000000ull / (us ? us : 1) / (1024ull * 1024ull)));
        for (int i = 0; i < nth; i++) { snprintf(p, sizeof(p), "/app/t%d.bin", i); Ext4::Unlink(p); }
        Ext4::Rmdir("/app");
    }
}

// the differential test: a fixed seed drives a random operation log of mkdir, create,
// write, append, truncate, rename, unlink and rmdir over one small tree, then reads the
// tree back and prints one path, size and digest line per file. run it once per lock
// mode on two identically built images and diff the output; same seed gives same log.
static void dump_tree(const char* dir, int depth) {
    Ext4DirInfo e[64];              // one level's entries: local, so recursion can't clobber the parent
    static uint8_t rd[65536];
    int n = Ext4::ListDir(dir, e, 64);
    // names are unique per directory, so a simple insertion sort gives a stable order
    for (int i = 1; i < n; i++) {
        Ext4DirInfo k = e[i];
        int j = i - 1;
        while (j >= 0 && strcmp(e[j].name, k.name) > 0) { e[j + 1] = e[j]; j--; }
        e[j + 1] = k;
    }
    for (int i = 0; i < n; i++) {
        if (!strcmp(e[i].name, ".") || !strcmp(e[i].name, "..")) continue;
        char p[512];
        snprintf(p, sizeof(p), "%s/%.255s", dir, e[i].name);
        Ext4Inode in;
        if (Ext4::Stat(p, &in) != 0) { printf("  X %s stat-failed\n", p); continue; }
        uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
        if ((in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
            printf("  D %s\n", p);
            if (depth < 8) dump_tree(p, depth + 1);
        } else {
            uint32_t cap = sz > sizeof(rd) ? (uint32_t)sizeof(rd) : (uint32_t)sz;
            int r = Ext4::ReadWholeFile(p, rd, cap);
            uint32_t h = 0x811C9DC5u;                  // fnv-1a, so one line catches a lost update
            for (int k = 0; k < r; k++) { h ^= rd[k]; h *= 16777619u; }
            printf("  F %s size=%llu rc=%d digest=%08x\n",
                   p, (unsigned long long)sz, r, h);
        }
    }
}

static uint32_t e4_rng(uint32_t* s) { *s = *s * 1103515245u + 12345u; return *s >> 8; }

static void phase_ops(uint32_t seed) {
    printf("== ops (seed=%u)\n", seed);
    // a 3-level tree with several dirs per level, many files of sizes spanning one block to
    // past a leaf's worth of blocks, so both the extent tree and the block map are exercised.
    static const char* dirs[] = {
        "/ops/a", "/ops/b", "/ops/a/c", "/ops/a/d", "/ops/b/e", "/ops/b/e/f" };
    const int ND = 6, NPER = 12;
    uint32_t rng = seed;
    static uint8_t b[8192];
    Ext4::Rmdir("/ops");
    Ext4::Rmdir("/ops/b/e/f"); Ext4::Rmdir("/ops/b/e"); Ext4::Rmdir("/ops/b");
    Ext4::Rmdir("/ops/a/c"); Ext4::Rmdir("/ops/a/d"); Ext4::Rmdir("/ops/a"); Ext4::Rmdir("/ops");
    expect(Ext4::Mkdir("/ops", 0755) == 0, "mkdir /ops", 0);
    for (int i = 0; i < ND; i++) expect(Ext4::Mkdir(dirs[i], 0755) == 0, "mkdir child", i);
    for (int i = 0; i < NPER; i++) {
        for (int d = 0; d < ND; d++) {
            uint32_t len = 1 + e4_rng(&rng) % 7000;      // small, one-block and multi-block
            fill_bytes(b, len, (uint32_t)(seed * 131 + d * 1000 + (uint32_t)i));
            char p[320];
            snprintf(p, sizeof(p), "%s/n%d_%u_%u", dirs[d], i, e4_rng(&rng) & 0xFF, (uint32_t)d);
            expect(Ext4::WriteFile(p, b, len) == (int)len, "write", 0);
        }
    }
    // overwrite, append through an fd, truncate through an fd, rename across dirs and within
    // one dir, unlink a scattered half of what we made, then empty and remove two dirs. each
    // is a different write path, and the leftovers (two thirds of the tree) are what the two
    // modes must leave byte-identical.
    fill_bytes(b, 4096, 0x77);
    expect(Ext4::WriteFile("/ops/a/ow.bin", b, 4096) == 4096, "create ow.bin", 0);
    fill_bytes(b, 96, 0x11);
    expect(Ext4::WriteFile("/ops/a/ow.bin", b, 96) == 96, "overwrite ow.bin", 0);
    int fd = Ext4::Open("/ops/a/ow.bin", 2);
    expect(fd >= 0, "open ow.bin", fd);
    if (fd >= 0) {
        expect(Ext4::Seek(fd, 0, 2) == 0, "seek end", 0);
        expect(Ext4::Write(fd, b, 900) == 900, "append at eof", 0);
        Ext4::Close(fd);
    }
    expect(Ext4::Rename("/ops/a/ow.bin", "/ops/b/moved.bin") == 0, "rename across dirs", 0);
    expect(Ext4::Rename("/ops/b/moved.bin", "/ops/b/e/moved2.bin") == 0, "rename down a level", 0);
    fd = Ext4::Open("/ops/b/e/moved2.bin", 2);
    if (fd >= 0) {
        expect(Ext4::Write(fd, b, 200) == 200, "append moved2", 0);
        (void)Ext4::TruncateFd(fd);
        Ext4::Close(fd);
    }
    // unlink every 3rd file in each dir (deterministic by index, not name, so both modes
    // pick the same ones)
    static Ext4DirInfo e[128];
    for (int d = 0; d < ND; d++) {
        int n = Ext4::ListDir(dirs[d], e, 128);
        for (int i = 0, k = 0; i < n; i++) {
            if (!strcmp(e[i].name, ".") || !strcmp(e[i].name, "..")) continue;
            if (!(k++ % 3 == 0)) continue;
            char p[320]; snprintf(p, sizeof(p), "%s/%.255s", dirs[d], e[i].name);
            Ext4::Unlink(p);
        }
    }
    // empty and remove two whole directories (they have no subdir)
    static const char* rmd[] = { "/ops/a/c", "/ops/a/d" };
    for (int r = 0; r < 2; r++) {
        int n = Ext4::ListDir(rmd[r], e, 128);
        for (int i = 0; i < n; i++) {
            if (!strcmp(e[i].name, ".") || !strcmp(e[i].name, "..")) continue;
            char p[320]; snprintf(p, sizeof(p), "%s/%.255s", rmd[r], e[i].name);
            Ext4::Unlink(p);
        }
        expect(Ext4::Rmdir(rmd[r]) == 0, "rmdir", r);
    }

    printf("== ops tree\n");
    dump_tree("/ops", 0);
}

// opsscale: the same shape from N threads at once, each on its own disjoint subtree
// (/ops/t<N>/...): mkdir + 32 small creates + 32 unlinks + rmdir, N x the work. on the kernel
// these are the kls-serialized namespace syscalls; here they show whether the driver serializes
// them further. correctness is every worker's tree; wall time is the number.
struct ojob { int tid; uint32_t seed; int fail; uint64_t us; };
static void* oworker(void* arg) {
    ojob* j = (ojob*)arg;
    uint64_t t0 = now_us();
    char base[64];
    snprintf(base, sizeof(base), "/osc/t%d", j->tid);
    if (Ext4::Mkdir(base, 0755) != 0) { j->fail++; j->us = now_us() - t0; return nullptr; }
    static __thread uint8_t b[4096];
    uint32_t rng = j->seed;
    for (int i = 0; i < 32; i++) {
        uint32_t len = 1 + e4_rng(&rng) % 3000;
        fill_bytes(b, len, j->seed + (uint32_t)i);
        char p[128]; snprintf(p, sizeof(p), "%s/f%d", base, i);
        if (Ext4::WriteFile(p, b, len) != (int)len) j->fail++;
    }
    for (int i = 0; i < 32; i++) {
        char p[128]; snprintf(p, sizeof(p), "%s/f%d", base, i);
        if (Ext4::Unlink(p) != 0) j->fail++;
    }
    if (Ext4::Rmdir(base) != 0) j->fail++;
    j->us = now_us() - t0;
    return nullptr;
}

// one run with N threads creates N*32 files and prints microseconds and files/s; run
// it at 1, 2 and 4 threads to measure namespace contention.
static void phase_ops_scale(int nth) {
    printf("== ops-scale (%d threads x 32 files)\n", nth);
    Ext4::Rmdir("/osc");
    expect(Ext4::Mkdir("/osc", 0755) == 0, "mkdir /osc", 0);
    static ojob jobs[64]; pthread_t th[64];
    int started = 0;
    for (int i = 0; i < nth && i < 64; i++) {
        jobs[i] = ojob{i, (uint32_t)(0x1000 + i), 0, 0};
        if (pthread_create(&th[i], nullptr, oworker, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    int fails = 0;
    uint64_t maxus = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fail;
        if (jobs[i].us > maxus) maxus = jobs[i].us;
    }
    expect(fails == 0, "every worker's tree intact", fails);
    printf("  .. %d threads: %llu us (slowest worker), %llu files/s\n", started,
           (unsigned long long)maxus,
           (unsigned long long)((uint64_t)started * 32 * 1000000ull / (maxus ? maxus : 1)));
    Ext4::Rmdir("/osc");
}

// nsstress: the directory locks under contention. N threads create files in one shared
// directory (same DIR lock), rename each into their own directory, read it back, verify
// the bytes and unlink it. names are unique per thread, so errors show as read-back mismatch.
struct nsjob { int tid; int iters; int fail; uint64_t us; };
static void* nsworker(void* arg) {
    nsjob* j = (nsjob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t b[8192], rb[8192];
    for (int k = 0; k < j->iters; k++) {
        uint32_t tag = (uint32_t)(j->tid * 100000 + k);
        uint32_t len = 1 + tag % 7000;
        fill_bytes(b, len, tag);
        char p[128], q[128];
        snprintf(p, sizeof(p), "/nss/shared/s%d_%d", j->tid, k);
        if (Ext4::WriteFile(p, b, len) != (int)len) { j->fail++; continue; }
        snprintf(q, sizeof(q), "/nss/t%d/s%d_%d", j->tid, j->tid, k);
        if (Ext4::Rename(p, q) != 0) { j->fail++; Ext4::Unlink(p); continue; }
        int r = Ext4::ReadWholeFile(q, rb, len);
        if (r != (int)len || check_bytes(rb, len, tag) != -1) j->fail++;
        if (Ext4::Unlink(q) != 0) j->fail++;
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void phase_nsstress(int nth, int iters) {
    if (nth < 1) nth = 1;
    if (nth > 32) nth = 32;
    if (iters < 1) iters = 1;
    if (iters > 2000) iters = 2000;
    printf("== nsstress (%d threads x %d create+rename+verify+unlink)\n", nth, iters);
    Ext4::Rmdir("/nss");
    expect(Ext4::Mkdir("/nss", 0755) == 0, "mkdir /nss", 0);
    expect(Ext4::Mkdir("/nss/shared", 0755) == 0, "mkdir /nss/shared", 0);
    char d[64];
    for (int i = 0; i < nth; i++) {
        snprintf(d, sizeof(d), "/nss/t%d", i);
        expect(Ext4::Mkdir(d, 0755) == 0, "mkdir worker dir", i);
    }
    static nsjob jobs[32]; pthread_t th[32];
    int started = 0;
    for (int i = 0; i < nth; i++) {
        jobs[i] = nsjob{i, iters, 0, 0};
        if (pthread_create(&th[i], nullptr, nsworker, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    int fails = 0; uint64_t maxus = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fail;
        if (jobs[i].us > maxus) maxus = jobs[i].us;
    }
    expect(fails == 0, "every file's bytes and every syscall intact", fails);
    uint64_t ops = (uint64_t)started * (uint64_t)iters * 4;   // write+rename+read+unlink
    printf("  .. %d threads: %llu us (slowest worker), %llu ns ops/s\n", started,
           (unsigned long long)maxus,
           (unsigned long long)(ops * 1000000ull / (maxus ? maxus : 1)));
    // shared must be empty again; the worker dirs are still there (empty)
    Ext4DirInfo e[8];
    int n = Ext4::ListDir("/nss/shared", e, 8);
    int live = 0;
    for (int i = 0; i < n; i++)
        if (strcmp(e[i].name, ".") && strcmp(e[i].name, "..")) live++;
    expect(live == 0, "shared dir empty after unlinks", live);
}

// mix: the kernel stress's namespace shape, on the host so a failure iterates in seconds.
// N threads ALL work in one shared directory: create a file with O_EXCL semantics
// (CreateFile + Open, like sys_open), write it in 700-byte chunks through the fd (like
// ns_write_file), rename it into /mix/a then /mix/b (cross-directory renames), read it back and
// verify the bytes, then unlink. names are unique per thread/iteration. every path is one a
// rename or an unlink in another thread may be touching in the same block.
struct mixjob { int tid; int iters; int fail; uint64_t us; };
static void* mixworker(void* arg) {
    mixjob* j = (mixjob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t b[2048], rb[2048];
    const int CH = 700;
    for (int i = 0; i < j->iters; i++) {
        uint32_t tag = (uint32_t)(j->tid * 100000 + i);
        uint32_t len = 1500;
        fill_bytes(b, len, tag);
        char p[160], q[160], r[160];
        snprintf(p, sizeof(p), "/mix/shared/f%d_%d", j->tid, i);
        snprintf(q, sizeof(q), "/mix/a/f%d_%d", j->tid, i);
        snprintf(r, sizeof(r), "/mix/b/f%d_%d", j->tid, i);
        if (Ext4::CreateFile(p, 0644) != 0) { j->fail++; continue; }
        int fd = Ext4::Open(p, 2);
        if (fd < 0) { j->fail++; Ext4::Unlink(p); continue; }
        for (uint32_t off = 0; off < len; off += CH) {
            uint32_t n = len - off > (uint32_t)CH ? (uint32_t)CH : len - off;
            if (Ext4::Write(fd, b + off, n) != (int)n) j->fail++;
        }
        Ext4::Close(fd);
        if (Ext4::Rename(p, q) != 0) { j->fail++; Ext4::Unlink(p); continue; }
        if (Ext4::Rename(q, r) != 0) { j->fail++; Ext4::Unlink(q); continue; }
        int got = Ext4::ReadWholeFile(r, rb, len);
        if (got != (int)len || check_bytes(rb, len, tag) != -1) {
            j->fail++;
            printf("  FAIL mix t%d i%d read=%d at=%d\n", j->tid, i, got,
                   got == (int)len ? check_bytes(rb, len, tag) : -1);
        }
        if (Ext4::Unlink(r) != 0) j->fail++;
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void phase_mix(int nth, int iters) {
    if (nth < 1) nth = 1; if (nth > 32) nth = 32;
    if (iters < 1) iters = 1; if (iters > 5000) iters = 5000;
    printf("== mix (%d threads x %d create+fdwrite+rename x2+verify+unlink, one shared dir)\n", nth, iters);
    Ext4::Rmdir("/mix");
    expect(Ext4::Mkdir("/mix", 0755) == 0, "mkdir /mix", 0);
    expect(Ext4::Mkdir("/mix/shared", 0755) == 0, "mkdir /mix/shared", 0);
    expect(Ext4::Mkdir("/mix/a", 0755) == 0, "mkdir /mix/a", 0);
    expect(Ext4::Mkdir("/mix/b", 0755) == 0, "mkdir /mix/b", 0);
    static mixjob jobs[32]; pthread_t th[32];
    int started = 0;
    for (int i = 0; i < nth; i++) {
        jobs[i] = mixjob{i, iters, 0, 0};
        if (pthread_create(&th[i], nullptr, mixworker, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    int fails = 0; uint64_t maxus = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fail;
        if (jobs[i].us > maxus) maxus = jobs[i].us;
    }
    expect(fails == 0, "every mix file intact", fails);
    printf("  .. %d threads: %llu us (slowest), %llu files/s\n", started,
           (unsigned long long)maxus,
           (unsigned long long)((uint64_t)started * iters * 1000000ull / (maxus ? maxus : 1)));
    static Ext4DirInfo e[64];
    int n = Ext4::ListDir("/mix/shared", e, 64);
    int live = 0;
    for (int i = 0; i < n; i++) if (strcmp(e[i].name, ".") && strcmp(e[i].name, "..")) live++;
    expect(live == 0, "shared dir empty after unlinks", live);
}

// metarace: the reader side of the namespace path. a stable name is continuously replaced
// with rename(tmp, stable) while other threads churn names in the same directory, and
// lookups use StatPathFast/OpenFast/ListDirFast. the stable name must resolve whole.
struct metajob { int tid; int iters; int fail; int writer; uint64_t us; };
static void* meta_reader(void* arg) {
    metajob* j = (metajob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t b[4096];
    const int LEN = 2048;
    for (int i = 0; i < j->iters; i++) {
        Ext4Inode in;
        int r = Ext4::StatPathFast("/meta/stable.dat", &in);
        if (r != 0) { j->fail++; printf("  FAIL metarace stat stable: r=%d\n", r); break; }
        int fd = Ext4::OpenFast("/meta/stable.dat", 1);
        if (fd < 0) { j->fail++; printf("  FAIL metarace open stable (name vanished): fd=%d\n", fd); break; }
        int got = Ext4::Read(fd, b, LEN);
        Ext4::Close(fd);
        if (got != LEN) { j->fail++; printf("  FAIL metarace short read: %d\n", got); break; }
        int whole = 0;
        for (uint32_t tag = 1; tag <= 64 && !whole; tag++) if (check_bytes(b, LEN, tag) < 0) whole = 1;
        if (!whole) { j->fail++; printf("  FAIL metarace torn/mixed stable.dat\n"); break; }
        if ((i & 15) == 0) {
            static Ext4DirInfo e[64];
            int n = Ext4::ListDirFast("/meta", e, 64);
            int seen = 0;
            for (int k = 0; k < n; k++) if (!strcmp(e[k].name, "stable.dat")) seen = 1;
            if (n < 0 || !seen) { j->fail++; printf("  FAIL metarace listdir n=%d seen=%d\n", n, seen); break; }
        }
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void* meta_writer(void* arg) {
    metajob* j = (metajob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t b[4096];
    const int LEN = 2048;
    for (int i = 0; i < j->iters; i++) {
        char tmp[96], churn[96];
        snprintf(tmp, sizeof(tmp), "/meta/tmp%d_%d", j->tid, i);
        snprintf(churn, sizeof(churn), "/meta/c%d_%d", j->tid, i);
        uint32_t tag = (uint32_t)(1 + ((uint32_t)j->tid * 7u + (uint32_t)i) % 64u);
        fill_bytes(b, LEN, tag);
        if (Ext4::CreateFile(tmp, 0644) != 0) { j->fail++; break; }
        int fd = Ext4::Open(tmp, 2);
        if (fd < 0) { j->fail++; Ext4::Unlink(tmp); break; }
        int w = Ext4::Write(fd, b, LEN);
        Ext4::Close(fd);
        if (w != LEN) { j->fail++; Ext4::Unlink(tmp); break; }
        if (Ext4::Rename(tmp, "/meta/stable.dat") != 0) { j->fail++; Ext4::Unlink(tmp); break; }
        // churn another name in the same directory, so unlink/create mutates the block too
        if (Ext4::CreateFile(churn, 0644) != 0) { j->fail++; break; }
        fd = Ext4::Open(churn, 2);
        if (fd >= 0) { if (Ext4::Write(fd, b, 700) != 700) j->fail++; Ext4::Close(fd); }
        if (Ext4::Unlink(churn) != 0) { j->fail++; break; }
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void phase_metarace(int nth, int iters) {
    if (nth < 2) nth = 2;
    if (nth > 31) nth = 31;
    if (iters < 1) iters = 1;
    if (iters > 20000) iters = 20000;
    int writers = nth / 2;
    if (writers < 1) writers = 1;
    printf("== metarace (%d threads, %d writers: rename-over stable + churn, validated lookups)\n", nth, writers);
    Ext4::Rmdir("/meta");
    expect(Ext4::Mkdir("/meta", 0755) == 0, "mkdir /meta", 0);
    uint8_t sb[2048];
    fill_bytes(sb, sizeof(sb), 1);
    expect(Ext4::WriteFile("/meta/stable.dat", sb, sizeof(sb)) == sizeof(sb), "seed stable.dat", 0);
    static metajob jobs[32]; pthread_t th[32];
    int started = 0;
    for (int i = 0; i < nth; i++) {
        int isw = i < writers;
        jobs[i] = metajob{i, iters, 0, isw, 0};
        if (pthread_create(&th[i], nullptr, isw ? meta_writer : meta_reader, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    int fails = 0; uint64_t maxus = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fail;
        if (jobs[i].us > maxus) maxus = jobs[i].us;
    }
    expect(fails == 0, "stable name never vanished and its bytes are whole", fails);
    printf("  .. %d threads: %llu us (slowest)\n", started, (unsigned long long)maxus);
    Ext4::Rmdir("/meta");
}

// nestrace: the mutator side path walk, which metarace does not reach. Each thread makes a private
// subdir under one shared parent, writes and reads a file in it, unlinks it and removes the subdir.
// The parent path walk scans the shared dirent block while other threads add and remove dirs there.
struct nestjob { int tid; int iters; int fail; uint64_t us; };
static void* nestworker(void* arg) {
    nestjob* j = (nestjob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t b[1024], rb[1024];
    for (int i = 0; i < j->iters; i++) {
        uint32_t tag = (uint32_t)(j->tid * 100000 + i + 1);
        uint32_t len = 1 + tag % 900;
        fill_bytes(b, len, tag);
        char d[160], f[192];
        snprintf(d, sizeof(d), "/nest/shared/d%d_%d", j->tid, i);
        snprintf(f, sizeof(f), "%s/f", d);
        if (Ext4::Mkdir(d, 0755) != 0) { j->fail++; printf("  FAIL nest mkdir t%d i%d\n", j->tid, i); continue; }
        if (Ext4::WriteFile(f, b, len) != (int)len) {
            j->fail++; printf("  FAIL nest write t%d i%d (parent walk ENOENT)\n", j->tid, i);
            Ext4::Rmdir(d); continue;
        }
        int r = Ext4::ReadWholeFile(f, rb, len);
        if (r != (int)len || check_bytes(rb, len, tag) != -1) j->fail++;
        if (Ext4::Unlink(f) != 0) { j->fail++; printf("  FAIL nest unlink t%d i%d\n", j->tid, i); }
        if (Ext4::Rmdir(d) != 0) { j->fail++; printf("  FAIL nest rmdir t%d i%d\n", j->tid, i); }
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void phase_nestrace(int nth, int iters) {
    if (nth < 2) nth = 2;
    if (nth > 32) nth = 32;
    if (iters < 1) iters = 1;
    if (iters > 5000) iters = 5000;
    printf("== nestrace (%d threads x %d nested mkdir+write+verify+unlink+rmdir, one shared parent)\n", nth, iters);
    Ext4::Rmdir("/nest");
    expect(Ext4::Mkdir("/nest", 0755) == 0, "mkdir /nest", 0);
    expect(Ext4::Mkdir("/nest/shared", 0755) == 0, "mkdir /nest/shared", 0);
    // pre-fill so a walk scans several dirent blocks (a wider torn-read window)
    uint8_t tiny[8]; fill_bytes(tiny, sizeof(tiny), 9);
    int pre = 200, made = 0;
    for (int k = 0; k < pre; k++) {
        char z[128]; snprintf(z, sizeof(z), "/nest/shared/z%04d", k);
        if (Ext4::WriteFile(z, tiny, sizeof(tiny)) == (int)sizeof(tiny)) made++;
    }
    expect(made == pre, "prefill shared parent", made);
    static nestjob jobs[32]; pthread_t th[32];
    int started = 0;
    for (int i = 0; i < nth; i++) {
        jobs[i] = nestjob{i, iters, 0, 0};
        if (pthread_create(&th[i], nullptr, nestworker, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    int fails = 0; uint64_t maxus = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fail;
        if (jobs[i].us > maxus) maxus = jobs[i].us;
    }
    expect(fails == 0, "every nested create/unlink resolved its parent and its bytes are whole", fails);
    printf("  .. %d threads: %llu us (slowest), %llu files/s\n", started,
           (unsigned long long)maxus,
           (unsigned long long)((uint64_t)started * iters * 1000000ull / (maxus ? maxus : 1)));
    // clean up the pre-fill and the shared dir itself (else a second nestrace, e.g. the strict
    // run right after this one, cannot mkdir /nest again)
    for (int k = 0; k < pre; k++) {
        char z[128]; snprintf(z, sizeof(z), "/nest/shared/z%04d", k);
        Ext4::Unlink(z);
    }
    Ext4::Rmdir("/nest/shared");
    Ext4::Rmdir("/nest");
}

// tree: ext4test's th_ns_tree shape. each thread makes and removes a whole 5-directory tree
// under ONE shared parent, writes a 1500-byte file through an fd, and renames a directory inside
// the tree. that frees and reuses directory blocks and inodes in a shared group while the other
// threads are allocating, which is exactly what the kernel test does.
static void* treeworker(void* arg) {
    mixjob* j = (mixjob*)arg;
    uint64_t t0 = now_us();
    static __thread uint8_t b[2048], rb[2048];
    for (int i = 0; i < j->iters; i++) {
        uint32_t tag = (uint32_t)(j->tid * 100000 + i);
        uint32_t len = 1500;
        fill_bytes(b, len, tag);
        char t[128], a[160], ab[176], c[160], d[160], dm[176], f[176];
        snprintf(t,  sizeof(t),  "/mix/t%d", j->tid);
        snprintf(a,  sizeof(a),  "%s/a", t);
        snprintf(ab, sizeof(ab), "%s/b", a);
        snprintf(c,  sizeof(c),  "%s/c", t);
        snprintf(d,  sizeof(d),  "%s/d", t);
        snprintf(dm, sizeof(dm), "%s/d2", a);
        snprintf(f,  sizeof(f),  "%s/file", ab);
        if (Ext4::Mkdir(t, 0755) != 0) { j->fail++; printf("  FAIL mkdir t i%d\n", i); break; }
        if (Ext4::Mkdir(a, 0755) || Ext4::Mkdir(ab, 0755) || Ext4::Mkdir(c, 0755) || Ext4::Mkdir(d, 0755)) {
            j->fail++; printf("  FAIL mkdir children i%d\n", i); break;
        }
        if (Ext4::CreateFile(f, 0644) != 0) { j->fail++; printf("  FAIL create f i%d\n", i); break; }
        int fd = Ext4::Open(f, 2);
        if (fd < 0) { j->fail++; printf("  FAIL open f i%d\n", i); break; }
        for (uint32_t off = 0; off < len; off += 700) {
            uint32_t n = len - off > 700 ? 700 : len - off;
            int wr = Ext4::Write(fd, b + off, n);
            if (wr != (int)n) { j->fail++; printf("  FAIL write t%d i%d off%u rc%d\n", j->tid, i, off, wr); }
        }
        Ext4::Close(fd);
        if (Ext4::Rmdir(ab) == 0) { j->fail++; printf("  FAIL rmdir non-empty i%d\n", i); break; }
        if (Ext4::Rename(d, dm) != 0) { j->fail++; printf("  FAIL move dir i%d\n", i); break; }
        int got = Ext4::ReadWholeFile(f, rb, len);
        if (got != (int)len || check_bytes(rb, len, tag) != -1) {
            j->fail++; printf("  FAIL tree content t%d i%d read=%d at=%d\n", j->tid, i, got,
                              got == (int)len ? check_bytes(rb, len, tag) : -1);
        }
        int ur = Ext4::Unlink(f);
        if (ur != 0) { j->fail++; printf("  FAIL unlink f t%d i%d rc%d\n", j->tid, i, ur); }
        if (Ext4::Rmdir(dm) || Ext4::Rmdir(ab) || Ext4::Rmdir(c) || Ext4::Rmdir(a) || Ext4::Rmdir(t)) {
            j->fail++; printf("  FAIL tree rmdir i%d\n", i); break;
        }
    }
    j->us = now_us() - t0;
    return nullptr;
}
static void phase_tree(int nth, int iters) {
    if (nth < 1) nth = 1; if (nth > 32) nth = 32;
    if (iters < 1) iters = 1; if (iters > 5000) iters = 5000;
    printf("== tree (%d threads x %d make+write+move+verify+remove trees, one shared parent)\n", nth, iters);
    Ext4::Rmdir("/mix");
    expect(Ext4::Mkdir("/mix", 0755) == 0, "mkdir /mix", 0);
    static mixjob jobs[32]; pthread_t th[32];
    int started = 0;
    for (int i = 0; i < nth; i++) {
        jobs[i] = mixjob{i, iters, 0, 0};
        if (pthread_create(&th[i], nullptr, treeworker, &jobs[i]) == 0) started++;
        else { printf("  FAIL pthread_create %d\n", i); g_fail++; }
    }
    int fails = 0; uint64_t maxus = 0;
    for (int i = 0; i < started; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fail;
        if (jobs[i].us > maxus) maxus = jobs[i].us;
    }
    expect(fails == 0, "every tree intact", fails);
    printf("  .. %d threads: %llu us (slowest), %llu trees/s\n", started,
           (unsigned long long)maxus,
           (unsigned long long)((uint64_t)started * iters * 1000000ull / (maxus ? maxus : 1)));
    static Ext4DirInfo e[64];
    int n = Ext4::ListDir("/mix", e, 64);
    int live = 0;
    for (int i = 0; i < n; i++) if (strcmp(e[i].name, ".") && strcmp(e[i].name, "..")) live++;
    expect(live == 0, "shared parent empty after rmdirs", live);
}

static void phase_jbdlog(const char* which) {
    printf("== jbdlog %s\n", which);
    // make a file so its inode-table block + a data block are allocated and readable
    static uint8_t body[1024];
    fill_bytes(body, sizeof(body), 5);
    expect(Ext4::Mkdir("/jbdd", 0755) == 0, "mkdir /jbdd", 0);
    expect(Ext4::WriteFile("/jbdd/f.bin", body, sizeof(body)) == (int)sizeof(body), "write f.bin", 0);
    uint32_t bs = Ext4::BlockSize();
    // two target blocks: a scratch area at the very end of the device's data region (block 0 is
    // never journalled, so use two high blocks that hold no metadata on this fresh image).
    uint64_t total = 0;
    {
        // TotalBlocks() is the fs block count; pick blocks in the last group's free tail.
        total = Ext4::TotalBlocks();
    }
    uint64_t L[2] = { total - 8, total - 7 };
    printf("  jbd lbas: %llu %llu bs %u\n", (unsigned long long)L[0],
           (unsigned long long)L[1], bs);
    int rc = Ext4::JbdBegin();
    expect(rc == 0, "JbdBegin", rc);
    if (rc != 0) return;
    uint8_t img[4096];
    for (int i = 0; i < 2; i++) {
        memset(img, 0, bs);
        memcpy(img, "JBDLOG", 6);
        img[8] = (uint8_t)('A' + i);
        rc = Ext4::JbdStage(L[i], img);
        expect(rc == 0, "JbdStage", rc);
    }
    int mode = !strcmp(which, "noatom") ? 2 : !strcmp(which, "commit") ? 0 : 1;
    rc = Ext4::JbdCommitAt(mode);
    expect(rc == 0, "JbdCommitAt", rc);
    fflush(stdout);
    if (mode == 1) {
        // clean end state: do not crash, run.sh checks the log is empty and e2fsck is clean
        Ext4::Unmount();
        close(g_fd);
        printf(g_fail ? "EXT4HOST: FAIL %d\n" : "EXT4HOST: PASS\n", g_fail);
        _exit(g_fail ? 1 : 0);
    }
    _exit(0);   // no Unmount: the crash boundary the test is about
}

// crashimg: a crash as a kernel panic or a power cut looks to the device: mutate, then _exit without
// Unmount. The driver clears s_state bit 0 for the whole writable session (Mount), so the image must
// come back marked unclean. That is the only signal a later mount has, since this driver writes
// metadata without a journal. run.sh then checks the state and runs e2fsck.
static void phase_crashimg(void) {
    printf("== crashimg (mutate, then _exit with no Unmount)\n");
    expect(Ext4::Mkdir("/crashd", 0755) == 0, "mkdir /crashd", 0);
    static uint8_t b[4096];
    fill_bytes(b, sizeof(b), 11);
    expect(Ext4::WriteFile("/crashd/a.bin", b, sizeof(b)) == (int)sizeof(b), "write a.bin", 0);
    fill_bytes(b, 2048, 12);
    expect(Ext4::WriteFile("/crashd/b.bin", b, 2048) == 2048, "write b.bin", 0);
    expect(Ext4::Rename("/crashd/b.bin", "/crashd/c.bin") == 0, "rename b->c", 0);
    fflush(stdout);
    _exit(0);   // no Ext4::Unmount: the volume stays marked in use
}

// crashat: deterministic power-cut sweep of ONE create (see g_crash_writes). The setup is repeated
// identically on every fresh image so a cut index always lands on the same write; then the target
// create runs with the cut armed before its Nth device write. run.sh copies a pristine image per N,
// and after the crash replays the log (journal path) and requires e2fsck -fn clean: with the journal
// the whole create is crash-atomic at every write, while the write-back path has a bitmap/gd window
// (run.sh asserts that window is real, so the sweep provably bites). arg N = the cut write index;
// 0 = no cut: finish, Unmount, and print how many writes the create needed.
static void phase_crashat(int n) {
    printf("== crashat (cut before device write #%d of one create)\n", n);
    Ext4::Rmdir("/crashat");
    expect(Ext4::Mkdir("/crashat", 0755) == 0, "mkdir /crashat", 0);
    static uint8_t b[512];
    fill_bytes(b, sizeof(b), 7);
    expect(Ext4::WriteFile("/crashat/keep.bin", b, sizeof(b)) == (int)sizeof(b), "write keep.bin", 0);
    uint64_t w0 = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED);
    g_crash_writes = n;                     // cut before the Nth write of the target create below
    int r = Ext4::WriteFile("/crashat/a.bin", b, sizeof(b));
    g_crash_writes = 0;                     // reached here: the create finished before the cut
    uint64_t w = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED) - w0;
    printf("  create completed: %llu device writes, rc=%d\n", (unsigned long long)w, r);
    expect(r == (int)sizeof(b), "target create completed", r);
    fflush(stdout);
}

// crashatmkdir: deterministic power-cut sweep of ONE mkdir. The old Mkdir wrote the new directory
// INODE before its "."/".." block, so a cut between them left a reachable inode whose block #0
// never landed: e2fsck "Directory inode N, block #0: directory corrupted" and ABORT rc 12. arg n =
// cut BEFORE the nth device write of the target mkdir; 0 = no cut (measure its write count).
static void phase_crashat_mkdir(int n) {
    printf("== crashatmkdir (cut before device write #%d of one mkdir)\n", n);
    Ext4::Rmdir("/cmk");
    expect(Ext4::Mkdir("/cmk", 0755) == 0, "mkdir /cmk", 0);
    static uint8_t b[512];
    fill_bytes(b, sizeof(b), 7);
    expect(Ext4::WriteFile("/cmk/keep", b, sizeof(b)) == (int)sizeof(b), "write keep", 0);
    uint64_t w0 = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED);
    g_crash_writes = n;
    int r = Ext4::Mkdir("/cmk/newdir", 0755);
    g_crash_writes = 0;
    uint64_t w = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED) - w0;
    printf("  mkdir completed: %llu device writes, rc=%d\n", (unsigned long long)w, r);
    expect(r == 0, "target mkdir completed", r);
    fflush(stdout);
}

// crashop: the same power-cut sweep as crashat for the other metadata operations,
// so the write-back ordering of unlink / mkdir / rmdir / rename / a 4 KiB append can be classified
// cut by cut (crashsweep.sh prints e2fsck's findings per cut point). op: unlink mkdir rmdir rename
// append. the setup is identical on every fresh image; 0 = no cut, print the op's write count.
static void phase_crashop(const char* op, int n) {
    printf("== crashop %s (cut before device write #%d)\n", op, n);
    Ext4::Rmdir("/crashop");
    expect(Ext4::Mkdir("/crashop", 0755) == 0, "mkdir /crashop", 0);
    expect(Ext4::Mkdir("/crashop/d2", 0755) == 0, "mkdir /crashop/d2", 0);
    expect(Ext4::Mkdir("/crashop/empty", 0755) == 0, "mkdir /crashop/empty", 0);
    static uint8_t b[16384];
    fill_bytes(b, sizeof(b), 9);
    expect(Ext4::WriteFile("/crashop/keep.bin", b, 512) == 512, "write keep.bin", 0);
    expect(Ext4::WriteFile("/crashop/victim.bin", b, 3000) == 3000, "write victim.bin", 0);
    // the window opens only at E4_PREALLOC_MIN (4) blocks, so an append into it needs a 4-block
    // log.bin. A 1-block file never reaches the window path.
    const int log_blocks = (!strcmp(op, "appendmk") || !strcmp(op, "appendwin")) ? 4 : 1;
    expect(Ext4::WriteFile("/crashop/log.bin", b, (uint32_t)log_blocks * 4096) == log_blocks * 4096,
           "write log.bin", 0);
    int fd = -1;
    if (!strcmp(op, "append")) { fd = Ext4::Open("/crashop/log.bin", 3); expect(fd >= 0, "open log.bin", fd); Ext4::Seek(fd, 0, 2); }
    // appendmk: the cut op is the fd append that CREATES datapath's preallocation window (an append
    // at EOF of a 1-block file). appendwin: one append made the window before the window, the cut op
    // is the next append, which lands INSIDE the window (the boundary-move fast path).
    if (!strcmp(op, "appendmk") || !strcmp(op, "appendwin")) {
        fd = Ext4::Open("/crashop/log.bin", 3); expect(fd >= 0, "open log.bin", fd);
        if (!strcmp(op, "appendwin"))
            expect(Ext4::WriteFd(fd, 0, true, 0, b, 4096) == 4096, "append that makes the window", 0);
    }
    // reuse: a depth-1 file (6 one-block extents, so one extent LEAF block) is unlinked, then a new
    // 64 KiB file is written. With the journal on and one commit per op (jbdbatch=0) the freed leaf
    // block can come back as the new file's DATA in the next transaction: a replay of the unlink's
    // transaction must never write the old leaf over it. The sweep checks /crashop/new.bin bytes.
    if (!strcmp(op, "reuse")) {
        uint8_t z = 0;
        expect(Ext4::WriteFile("/crashop/frag.bin", &z, 0) == 0, "create frag.bin", 0);
        int ff = Ext4::Open("/crashop/frag.bin", 2);
        expect(ff >= 0, "open frag.bin", ff);
        for (int k = 0; k < 6; k++)
            expect(Ext4::WriteFd(ff, 0, false, (uint64_t)k * 2 * Ext4::BlockSize(), b, Ext4::BlockSize()) == (int)Ext4::BlockSize(), "frag block", k);
        Ext4::Close(ff);
    }
    uint64_t w0 = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED);
    g_crash_writes = n;
    int r = -99;
    if (!strcmp(op, "unlink")) r = Ext4::Unlink("/crashop/victim.bin");
    else if (!strcmp(op, "mkdir")) r = Ext4::Mkdir("/crashop/newdir", 0755);
    else if (!strcmp(op, "rmdir")) r = Ext4::Rmdir("/crashop/empty");
    else if (!strcmp(op, "rename")) r = Ext4::Rename("/crashop/victim.bin", "/crashop/d2/moved.bin");
    else if (!strcmp(op, "append")) r = Ext4::Write(fd, b, 4096) == 4096 ? 0 : -1;
    else if (!strcmp(op, "appendmk") || !strcmp(op, "appendwin"))
        r = Ext4::WriteFd(fd, 0, true, 0, b, 4096) == 4096 ? 0 : -1;
    else if (!strcmp(op, "reuse")) {
        static uint8_t nb[65536];
        memset(nb, 0xC3, sizeof nb);
        r = Ext4::Unlink("/crashop/frag.bin");
        if (r == 0) r = Ext4::WriteFile("/crashop/new.bin", nb, sizeof nb) == (int)sizeof nb ? 0 : -1;
    }
    g_crash_writes = 0;
    uint64_t w = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED) - w0;
    printf("  op completed: %llu device writes, rc=%d\n", (unsigned long long)w, r);
    expect(r == 0, "target op completed", r);
    if (fd >= 0) Ext4::Close(fd);
    fflush(stdout);
}

// journal: the live transaction layer (E4JbdTxGuard in src/linux/ext4.cpp), run with
// kurono.ext4.journal=1, so each outermost operation becomes one jbd2 transaction.
// run.sh checks the log is empty (start 0), no RECOVER, e2fsck clean and sequence
// advanced. journalcrash exits without Unmount so a committed transaction is replayed.
static void phase_journal(bool crash) {
    printf("== journal (%s)\n", crash ? "crash: mutate then _exit, a committed txn to replay"
                                       : "op log + Unmount, clean end state");
    static uint8_t b[4096];
    expect(Ext4::Mkdir("/jrn", 0755) == 0, "mkdir /jrn", 0);
    expect(Ext4::Mkdir("/jrn/d", 0755) == 0, "mkdir /jrn/d", 0);
    for (int i = 0; i < 6; i++) {
        uint32_t len = 1 + (uint32_t)i * 700;   // small and multi-block
        fill_bytes(b, len, (uint32_t)(0x50 + i));
        char p[64]; snprintf(p, sizeof(p), "/jrn/f%d.bin", i);
        expect(Ext4::WriteFile(p, b, len) == (int)len, "write f", i);
    }
    int fd = Ext4::Open("/jrn/f2.bin", 2);
    if (fd >= 0) { fill_bytes(b, 300, 9); expect(Ext4::Write(fd, b, 300) == 300, "append f2", 0); Ext4::Close(fd); }
    expect(Ext4::Rename("/jrn/f4.bin", "/jrn/d/moved.bin") == 0, "rename across dirs", 0);
    expect(Ext4::Rename("/jrn/f5.bin", "/jrn/f5b.bin") == 0, "rename in dir", 0);
    expect(Ext4::Unlink("/jrn/f0.bin") == 0, "unlink f0", 0);
    fflush(stdout);
    if (crash) _exit(0);   // no Unmount: the log may hold a committed, uncheckpointed transaction
}

// journalatom: with kurono.ext4.journal=1 kurono.ext4.jbdstop=1, the FIRST live mutator (a mkdir)
// becomes ONE committed jbd2 transaction that is NOT checkpointed: the log holds it and the final
// blocks still hold their OLD images. _exit right there - exactly what a power cut after the commit
// record looks like. run.sh copies the image and lets lwext4 ext4_recover (the driver's own mount
// path) and e2fsck -E journal_only replay it, then asserts e2fsck clean and /ja present. This
// proves the LIVE write path - not just the engine in isolation - is replayed by a real recoverer.
// Only ONE operation: after a commit-without-checkpoint the on-disk state is (correctly) still the
// pre-mkdir one, so a second operation in this process could not resolve /ja.
static void phase_journalatom(void) {
    printf("== journalatom (one live txn committed-uncheckpointed, then _exit)\n");
    expect(Ext4::Mkdir("/ja", 0755) == 0, "mkdir /ja", 0);
    // #25: the volume still serves what it committed (DataFs's routing probe creates a
    // marker and looks it up), and nothing lands in place beside the live log afterwards.
    Ext4Inode in;
    expect(Ext4::Stat("/ja", &in) == 0, "jbdstop: a lookup sees the committed, uncheckpointed mkdir", 0);
    expect(Ext4::IsReadOnly(), "jbdstop: the volume is read-only after that commit", 0);
    expect(Ext4::Mkdir("/jb", 0755) != 0, "jbdstop: a later mkdir does not land", 0);
    fflush(stdout);
    _exit(g_fail ? 1 : 0);   // the mkdir transaction is in the log, not checkpointed; /ja is not on disk yet
}

// unclean: the mount AFTER that crash. the volume is marked in use and its jbd2 log is empty
// (this driver never journals), so there is nothing to replay and the driver must refuse to
// write: read-only forced, and not a byte changed on disk (run.sh compares md5s).
static int phase_unclean(void) {
    printf("== unclean (assert the driver refuses to write a crash-marked volume)\n");
    if (!Ext4::IsReadOnlyForced()) {
        printf("  FAIL driver mounted a crash-marked volume read-write\n");
        g_fail++;
        return 1;
    }
    printf("  ok   mounted read-only: refused to write a crash-marked volume\n");
    return 0;
}

// explicit read-only mount (Ext4::MountRo) proofs
// roread drives the real driver mounted with NO write callback: it must read a whole, rich tree
// (every byte of every file) and refuse every mutator. run.sh opens the image read-only and md5s
// it before and after, so any device write at all - journal replay, the in-use marker, an atime
// update, an orphan cleanup - fails the step even if the driver's own calls returned success.
// rorefuse proves the refusal: a volume whose journal still needs recovery must not mount
// read-only, because reading it unreplayed is not a trustworthy picture and replaying it writes.
static uint64_t g_ro_hash = 1469598103934665603ull;   // fnv-1a 64
static void ro_mix(const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { g_ro_hash ^= b[i]; g_ro_hash *= 1099511628211ull; }
}
static void ro_walk(const char* dir, int depth, uint32_t* files, uint64_t* bytes) {
    const int cap = 4096;
    Ext4DirInfo* e = (Ext4DirInfo*)malloc(sizeof(Ext4DirInfo) * cap);
    if (!e) { printf("  FAIL malloc\n"); g_fail++; return; }
    static uint8_t rd[65536];
    int n = Ext4::ListDir(dir, e, cap);
    if (n < 0) { printf("  FAIL listdir %s (%d)\n", dir, n); g_fail++; free(e); return; }
    for (int i = 0; i < n; i++) {
        if (!strcmp(e[i].name, ".") || !strcmp(e[i].name, "..")) continue;
        char p[512];
        int pl = snprintf(p, sizeof p, "%s/%.255s", dir, e[i].name);
        if (pl < 0 || pl >= (int)sizeof p) continue;
        Ext4Inode in;
        if (Ext4::Stat(p, &in) != 0) { printf("  FAIL stat %s\n", p); g_fail++; continue; }
        uint64_t sz = (uint64_t)in.i_size_lo | ((uint64_t)in.i_size_high << 32);
        ro_mix(p, strlen(p));
        ro_mix(&in.i_mode, sizeof in.i_mode);
        ro_mix(&sz, sizeof sz);
        if ((in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
            if (depth < 8) ro_walk(p, depth + 1, files, bytes);
            continue;
        }
        int fd = Ext4::Open(p, 0);                 // read-only open
        if (fd < 0) { printf("  FAIL open %s (%d)\n", p, fd); g_fail++; continue; }
        uint64_t off = 0;
        int bad = 0;
        while (off < sz) {
            uint32_t cap2 = (sz - off) > sizeof rd ? (uint32_t)sizeof rd : (uint32_t)(sz - off);
            int r = Ext4::PReadFd(fd, off, rd, cap2, 0);
            if (r != (int)cap2) {
                printf("  FAIL read %s off=%llu got=%d want=%u\n",
                       p, (unsigned long long)off, r, cap2);
                g_fail++; bad = 1; break;
            }
            ro_mix(rd, cap2);
            off += cap2;
        }
        Ext4::Close(fd);
        if (!bad) { (*files)++; *bytes += sz; }
    }
    free(e);
}
static void phase_roread(void) {
    printf("== roread (explicit read-only mount: whole-tree reads x4, mutators refused)\n");
    expect(Ext4::IsReadOnly(), "mount reports read-only", Ext4::IsReadOnly());
    uint32_t files = 0; uint64_t bytes = 0;
    for (int pass = 0; pass < 4; pass++) ro_walk("/", 0, &files, &bytes);
    printf("  read %u files, %llu bytes per pass, 4 passes, digest=%016llx\n",
           files, (unsigned long long)bytes, (unsigned long long)g_ro_hash);
    expect(files > 0, "the tree had files to read", files);
    // after the read passes (so a broken ro path cannot disturb what we compare against):
    // every mutator must be refused. run.sh's md5 is the external proof that none wrote.
    expect(Ext4::CreateFile("/ro_probe", 0644) < 0, "create refused", 0);
    expect(Ext4::Mkdir("/ro_dir", 0755) < 0, "mkdir refused", 0);
    expect(Ext4::WriteFile("/ro_probe", "x", 1) < 0, "write-absent-file refused", 0);
    expect(Ext4::WriteFile("/e4bench/s0.bin", "XX", 2) < 0, "overwrite refused", 0);
    expect(Ext4::Unlink("/e4bench/s0.bin") < 0, "unlink refused", 0);
    expect(Ext4::Rmdir("/e4bench") < 0, "rmdir refused", 0);
}

// setrecover: raw superblock edit with no driver mount. Set s_feature_incompat RECOVER and clear
// s_state VALID_FS, the state a crashed Linux leaves. (The superblock checksum is left stale on
// purpose: this image is only fed to MountRo, which refuses on the RECOVER bit before any checksum
// use, and run.sh only md5s it - it never runs e2fsck on it.)
static int phase_setrecover(const char* path) {
    int fd = open(path, O_RDWR);
    if (fd < 0) { perror("open image"); return 1; }
    Ext4Superblock sb {};
    if (pread(fd, &sb, sizeof sb, 1024) != (ssize_t)sizeof sb) {
        perror("read superblock"); close(fd); return 1;
    }
    if (sb.s_magic != EXT4_SUPER_MAGIC) {
        printf("  FAIL not an ext4 image (magic=%04x)\n", sb.s_magic); close(fd); return 1;
    }
    sb.s_feature_incompat |= 0x0004;   // EXT4_FEATURE_INCOMPAT_RECOVER
    sb.s_state &= (uint16_t)~0x0001;   // EXT4_VALID_FS clear
    if (pwrite(fd, &sb, sizeof sb, 1024) != (ssize_t)sizeof sb) {
        perror("write superblock"); close(fd); return 1;
    }
    printf("  set NEEDS_RECOVERY + cleared VALID_FS\n");
    close(fd);
    return 0;
}


//  several volumes at once (datafs, DESIGN-volumes.md): the legacy facade volume is IMAGE (g_fd),
//  a second one is mounted through Ext4Vol::Mount on its own fd (the device ctx).
static int img_read_fd(uint64_t off, uint32_t len, void* buf, void* ctx) {
    ssize_t n = pread((int)(intptr_t)ctx, buf, len, (off_t)off);
    return n == (ssize_t)len ? 0 : -1;
}
static uint64_t g_wr_fd_calls = 0;   // pool-volume device writes (pcworkv, datafs)
static volatile int g_vd_after = 0;     // voldie: B's forced unmount has returned
static volatile int g_vd_fd = -1;
static uint32_t g_vd_late = 0;          // device writes to B after that point must stay 0
static int img_write_fd(uint64_t off, uint32_t len, const void* buf, void* ctx) {
    __atomic_add_fetch(&g_wr_fd_calls, 1, __ATOMIC_RELAXED);
    if (g_crash_writes > 0 && --g_crash_writes == 0) _exit(0);   // pcworkv's power cut
    if (g_vd_after && (int)(intptr_t)ctx == g_vd_fd) __atomic_add_fetch(&g_vd_late, 1, __ATOMIC_RELAXED);
    ssize_t n = pwrite((int)(intptr_t)ctx, buf, len, (off_t)off);
    return n == (ssize_t)len ? 0 : -1;
}
static uint32_t g_flush_b = 0;
static bool g_flush_b_fail = false;   // the device refuses its flush
static bool img_flush_fd(void* ctx) { (void)ctx; __atomic_add_fetch(&g_flush_b, 1, __ATOMIC_RELAXED); return !g_flush_b_fail; }
static Ext4Vol* vol_mount_fd(int fd, uint32_t flags, int* err) {
    Ext4DevOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.read = img_read_fd;
    ops.write = img_write_fd;
    ops.flush = img_flush_fd;
    ops.ctx = (void*)(intptr_t)fd;
    ops.part_offset = 0;
    ops.dev_id = 0x100u + (uint32_t)fd;
    return Ext4Vol::Mount(ops, flags, err);
}
// the facade (v == nullptr) or a pool volume: the same path calls
static int vx_write(Ext4Vol* v, const char* p, const void* d, uint32_t n) { return v ? v->WriteFile(p, d, n) : Ext4::WriteFile(p, d, n); }
static int vx_open(Ext4Vol* v, const char* p, uint8_t f) { return v ? v->Open(p, f) : Ext4::Open(p, f); }
static int vx_unlink(Ext4Vol* v, const char* p) { return v ? v->Unlink(p) : Ext4::Unlink(p); }
static int vx_mkdir(Ext4Vol* v, const char* p) { return v ? v->Mkdir(p, 0755) : Ext4::Mkdir(p, 0755); }
static int vx_rename(Ext4Vol* v, const char* a, const char* b) { return v ? v->Rename(a, b) : Ext4::Rename(a, b); }
static int vx_list(Ext4Vol* v, const char* p, Ext4DirInfo* e, int max, uint32_t st) { return v ? v->ListDir(p, e, max, st) : Ext4::ListDir(p, e, max, st); }
static int vx_symlink(Ext4Vol* v, const char* t, const char* p) { return v ? v->Symlink(t, p) : Ext4::Symlink(t, p); }
static int vx_readlink(Ext4Vol* v, const char* p, char* b, int n) { return v ? v->ReadLink(p, b, n) : Ext4::ReadLink(p, b, n); }
static void vfill(uint8_t* b, uint32_t n, char tag, int id, int i) {
    for (uint32_t k = 0; k < n; k++) b[k] = (uint8_t)(tag * 7 + id * 13 + i * 31 + k);
}
// read a whole file back through the GLOBAL fd functions (they dispatch on the slot's volume)
static int vx_readback(Ext4Vol* v, const char* p, uint8_t* out, uint32_t max, uint32_t chunk = 0) {
    int fd = vx_open(v, p, 1);
    if (fd < 0) return -1;
    uint32_t gen = Ext4::HandleGen(fd);
    uint32_t got = 0;
    while (got < max) {
        uint32_t want = max - got;
        if (chunk && want > chunk) want = chunk;   // small reads go through the data cache
        int r = Ext4::ReadFd(fd, out + got, want, gen);
        if (r <= 0) break;
        got += (uint32_t)r;
    }
    Ext4::Close(fd);
    return (int)got;
}

struct vpjob { Ext4Vol* v; char tag; int id; int n; int fails; int made; };
static void* vp_worker(void* a) {
    vpjob* j = (vpjob*)a;
    uint8_t w[3000], r[3000];
    char p[64], q[64], d[64];
    snprintf(d, sizeof(d), "/vpd_%c%d", j->tag, j->id);
    if (vx_mkdir(j->v, d) != 0) j->fails++;
    for (int i = 0; i < j->n; i++) {
        uint32_t n = 500 + (uint32_t)((i * 977 + j->id * 131) % 2400);
        snprintf(p, sizeof(p), "/vp_%c%d_%d", j->tag, j->id, i);
        vfill(w, n, j->tag, j->id, i);
        if (vx_write(j->v, p, w, n) != (int)n) { j->fails++; continue; }
        if (i % 3 == 0) {   // append through the slot: the facade dispatch must reach this volume
            int fd = vx_open(j->v, p, 3);
            if (fd < 0) { j->fails++; continue; }
            uint32_t gen = Ext4::HandleGen(fd);
            if (Ext4::WriteFd(fd, gen, true, 0, w, 100) != 100) j->fails++;
            Ext4Inode st;
            if (Ext4::StatByFd(fd, &st) != 0 || st.i_size_lo != n + 100) j->fails++;
            Ext4::Close(fd);
            memcpy(w + n, w, 100);
            n += 100;
        }
        int g = vx_readback(j->v, p, r, sizeof(r));
        if (g != (int)n || memcmp(w, r, n) != 0) j->fails++;
        if (i % 5 == 4) { if (vx_unlink(j->v, p) != 0) j->fails++; continue; }
        if (i % 7 == 6) {
            snprintf(q, sizeof(q), "%s/f%d", d, i);
            if (vx_rename(j->v, p, q) != 0) j->fails++;
            continue;
        }
        j->made++;
    }
    return nullptr;
}
// every root name of the form vp_<tag>... must carry this volume's tag and be counted
static int vp_census(Ext4Vol* v, char tag, int* foreign) {
    static Ext4DirInfo ents[256];
    int mine = 0;
    *foreign = 0;
    uint32_t start = 0;
    for (;;) {
        int n = vx_list(v, "/", ents, 256, start);
        if (n <= 0) break;
        for (int k = 0; k < n; k++) {
            if (strncmp(ents[k].name, "vp_", 3) != 0) continue;
            if (ents[k].name[3] == tag) mine++; else (*foreign)++;
        }
        start += (uint32_t)n;
    }
    return mine;
}
static void phase_volpair(const char* pathb, int nth) {
    printf("== volpair: %d threads on each of two volumes (A legacy, B Ext4Vol::Mount)\n", nth);
    int fdb = open(pathb, O_RDWR);
    if (fdb < 0) { expect(false, "open image B", fdb); return; }
    int err = 0;
    Ext4Vol* b = vol_mount_fd(fdb, E4V_KURONO_OWNED | E4V_JOURNAL, &err);
    expect(b != nullptr, "Ext4Vol::Mount B (journal on)", err);
    if (!b) { close(fdb); return; }
    expect(b->JournalOn() && !Ext4::Legacy()->JournalOn(), "journal on for B only", 0);
    int err2 = 0;
    Ext4Vol* b2 = vol_mount_fd(fdb, 0, &err2);
    expect(b2 == nullptr && err2 == -16, "a second mount of B is refused (-16)", err2);
    pthread_t th[64];
    vpjob jobs[64];
    if (nth > 32) nth = 32;
    for (int i = 0; i < 2 * nth; i++) {
        jobs[i] = vpjob{ (i & 1) ? b : nullptr, (char)((i & 1) ? 'B' : 'A'), i / 2, 60, 0, 0 };
        pthread_create(&th[i], nullptr, vp_worker, &jobs[i]);
    }
    int fails = 0, madeA = 0, madeB = 0;
    for (int i = 0; i < 2 * nth; i++) {
        pthread_join(th[i], nullptr);
        fails += jobs[i].fails;
        if (i & 1) madeB += jobs[i].made; else madeA += jobs[i].made;
    }
    expect(fails == 0, "volpair: every write/append/read-back/unlink/rename on both volumes", fails);
    int fa = 0, fb = 0;
    int ma = vp_census(nullptr, 'A', &fa), mb = vp_census(b, 'B', &fb);
    expect(fa == 0 && fb == 0, "no name of one volume appears on the other", fa + fb);
    expect(ma == madeA && mb == madeB, "each volume holds exactly its own files", (int64_t)ma * 100000 + mb);
    // symlinks: a fast one and a slow one, on each volume
    const char* longt = "/a/rather/long/symlink/target/that/does/not/fit/in/the/inode/itself/0123456789/abcdef";
    char rb[256];
    for (int k = 0; k < 2; k++) {
        Ext4Vol* v = k ? b : nullptr;
        int r1 = vx_symlink(v, "short/target", "/vp_lnks");
        int r2 = vx_symlink(v, longt, "/vp_lnkl");
        expect(r1 == 0 && r2 == 0, k ? "B: fast + slow symlink" : "A: fast + slow symlink", r1 * 100 + r2);
        int n1 = vx_readlink(v, "/vp_lnks", rb, sizeof(rb));
        expect(n1 == 12 && memcmp(rb, "short/target", 12) == 0, "readlink of the fast symlink", n1);
        int n2 = vx_readlink(v, "/vp_lnkl", rb, sizeof(rb));
        expect(n2 == (int)strlen(longt) && memcmp(rb, longt, (size_t)n2) == 0, "readlink of the slow symlink", n2);
        expect(vx_symlink(v, "x", "/vp_lnks") == -17, "symlink over an existing name: -17", 0);
    }
    uint64_t bl = 0, bf = 0, fi = 0, ff = 0;
    uint32_t bs = 0;
    int sr = b->StatFs(&bl, &bf, &fi, &ff, &bs);
    expect(sr == 0 && (bs == 1024 || bs == 4096) && bl > 0 && bf < bl && ff < fi, "StatFs(B)", sr);
    uint64_t al = 0, af = 0;
    expect(Ext4::StatFs(&al, &af, nullptr, nullptr, nullptr) == 0 && af < al, "StatFs(A)", 0);
    int fdx = b->Open("/vpd_B0", 1);
    expect(fdx >= 0, "open a slot on B", fdx);
    expect(Ext4::Fsync(fdx) == 0 && g_flush_b > 0, "Fsync(slot) reaches B's own flush", (int64_t)g_flush_b);
    // a stale handle (closed, slot reused) must not fsync whatever now holds the slot
    {
        uint32_t g0 = Ext4::HandleGen(fdx);
        expect(g0 != 0 && Ext4::Fsync(fdx, g0) == 0, "Fsync(slot, its gen)", (int64_t)g0);
        int fdy = b->Open("/vpd_B0", 1);
        uint32_t gy = Ext4::HandleGen(fdy);
        Ext4::Close(fdy);
        expect(Ext4::Fsync(fdy, gy) == -9, "Fsync with the generation of a closed handle: -9", 0);
        expect(Ext4::Fsync(fdx, g0 + 1) == -9, "Fsync with another generation: -9", 0);
    }
    expect(b->Unmount(false) == -16, "Unmount(B) with a slot open: -16", 0);
    Ext4::Close(fdx);
    // the session's end must be durable: a refused device flush makes Unmount say so
    expect(b->WriteFile("/vpd_unm", "x", 1) == 1, "a write before the unmount", 0);
    g_flush_b_fail = true;
    int um = b->Unmount(false);
    g_flush_b_fail = false;
    expect(um == -5, "Unmount(B) with a failing device flush: -5", um);
    expect(!b->IsMounted(), "B is unmounted anyway", 0);
    close(fdb);
}

// unmount B (force) again and again while A is hammered by other threads
static volatile int g_vd_stop = 0;
struct vdjob { int id; int fails; int ops; };
static void* vd_hammer(void* a) {
    vdjob* j = (vdjob*)a;
    uint8_t w[2048], r[2048];
    char p[64];
    for (int i = 0; !g_vd_stop; i++) {
        snprintf(p, sizeof(p), "/vd_%d_%d", j->id, i);   // unique: WriteFile does not truncate
        uint32_t n = 256 + (uint32_t)((i * 37) % 1700);
        vfill(w, n, 'H', j->id, i);
        int wr = Ext4::WriteFile(p, w, n);
        if (wr != (int)n) { if (j->fails++ < 3) printf("  hammer %d: write %s n=%u -> %d\n", j->id, p, n, wr); continue; }
        int g = vx_readback(nullptr, p, r, sizeof(r));
        if (g != (int)n || memcmp(w, r, n) != 0) { if (j->fails++ < 3) printf("  hammer %d: readback %s n=%u got %d\n", j->id, p, n, g); }
        if (i % 8 != 7) { int u = Ext4::Unlink(p); if (u != 0 && j->fails++ < 3) printf("  hammer %d: unlink %s -> %d\n", j->id, p, u); }
        j->ops++;
    }
    return nullptr;
}
struct vdwjob { int fd; uint32_t gen; int writes; };
static void* vd_bwriter(void* a) {   // appends to a B slot until the slot dies
    vdwjob* j = (vdwjob*)a;
    uint8_t x[4096];
    memset(x, 0x5A, sizeof(x));
    for (;;) {
        int r = Ext4::WriteFd(j->fd, j->gen, true, 0, x, sizeof(x));
        if (r <= 0) break;
        j->writes++;
    }
    return nullptr;
}
static void phase_voldie(const char* pathb, int rounds) {
    printf("== voldie: %d mount / use / forced unmount rounds of B while A is hammered\n", rounds);
    int fdb = open(pathb, O_RDWR);
    if (fdb < 0) { expect(false, "open image B", fdb); return; }
    pthread_t th[4];
    vdjob jobs[4];
    g_vd_stop = 0;
    for (int i = 0; i < 4; i++) { jobs[i] = vdjob{i, 0, 0}; pthread_create(&th[i], nullptr, vd_hammer, &jobs[i]); }
    int bad = 0, ebadf = 0;
    uint8_t w[1000], r[1000];
    for (int rd = 0; rd < rounds; rd++) {
        int err = 0;
        Ext4Vol* b = vol_mount_fd(fdb, (rd & 1) ? E4V_JOURNAL : 0, &err);
        if (!b) { bad++; printf("  FAIL mount B round %d err %d\n", rd, err); continue; }
        char p[64];
        if (rd > 0) {   // the previous round's file survived its forced unmount
            snprintf(p, sizeof(p), "/vdb_%d", rd - 1);
            vfill(w, sizeof(w), 'D', 0, rd - 1);
            int g = vx_readback(b, p, r, sizeof(r));
            if (g != (int)sizeof(w) || memcmp(w, r, sizeof(w)) != 0) { bad++; printf("  FAIL round %d: previous file\n", rd); }
        }
        snprintf(p, sizeof(p), "/vdb_%d", rd);
        vfill(w, sizeof(w), 'D', 0, rd);
        if (b->WriteFile(p, w, sizeof(w)) != (int)sizeof(w)) bad++;
        int held[3];
        uint32_t gens[3];
        for (int k = 0; k < 3; k++) { held[k] = b->Open(p, 3); gens[k] = held[k] >= 0 ? Ext4::HandleGen(held[k]) : 0; if (held[k] < 0) bad++; }
        if (b->Unmount(false) != -16) { bad++; printf("  FAIL round %d: Unmount(false) with open slots\n", rd); }
        // two writers append through their own slots while the forced unmount runs (L3)
        snprintf(p, sizeof(p), "/vdw_%d", rd);
        int wfd[2];
        pthread_t wth[2];
        vdwjob wj[2];
        for (int k = 0; k < 2; k++) {
            char wp[64];
            snprintf(wp, sizeof(wp), "%s_%d", p, k);
            b->WriteFile(wp, w, 16);
            wfd[k] = b->Open(wp, 3);
            wj[k] = vdwjob{ wfd[k], wfd[k] >= 0 ? Ext4::HandleGen(wfd[k]) : 0, 0 };
            pthread_create(&wth[k], nullptr, vd_bwriter, &wj[k]);
        }
        g_vd_fd = fdb;
        usleep(2000);
        if (b->Unmount(true) != 0) { bad++; printf("  FAIL round %d: Unmount(true)\n", rd); }
        g_vd_after = 1;
        for (int k = 0; k < 2; k++) pthread_join(wth[k], nullptr);
        g_vd_after = 0;
        printf("  info round %d: racing appends before the forced unmount: %d + %d\n", rd, wj[0].writes, wj[1].writes);
        for (int k = 0; k < 3; k++) {
            if (held[k] < 0) continue;
            uint8_t x[16];
            int a1 = Ext4::ReadFd(held[k], x, sizeof(x), gens[k]);
            int a2 = Ext4::WriteFd(held[k], gens[k], false, 0, x, sizeof(x));
            int a3 = (int)Ext4::HandleGen(held[k]);
            if (a1 < 0 && a2 < 0 && a3 == 0) ebadf++;
            else { bad++; printf("  FAIL round %d: slot %d still answers (%d %d %d)\n", rd, held[k], a1, a2, a3); }
        }
    }
    g_vd_stop = 1;
    int hf = 0, hops = 0;
    for (int i = 0; i < 4; i++) { pthread_join(th[i], nullptr); hf += jobs[i].fails; hops += jobs[i].ops; }
    printf("  info hammer ops on A: %d, dead slots that answered EBADF: %d\n", hops, ebadf);
    expect(bad == 0, "voldie: every round mounted, refused the busy unmount, forced it, kept its data", bad);
    expect(hf == 0 && hops > 0, "voldie: A's hammer saw no failure", hf);
    expect(g_vd_late == 0, "L3: no device write reached B after its forced unmount returned", g_vd_late);
    close(fdb);
}

// cache aliasing: B must read its own bytes even when A cached the same block numbers first.
// EXT4HOST_CMDLINE=kurono.ext4.cachealias=1 maps both volumes onto one cache: the phase must FAIL.
static void phase_volalias(const char* pathb) {
    printf("== volalias: same block numbers, different bytes on two volumes\n");
    int fdb = open(pathb, O_RDWR);
    if (fdb < 0) { expect(false, "open image B", fdb); return; }
    static uint8_t wa[65536], wb[65536], r[65536];
    memset(wa, 'A', sizeof(wa));
    memset(wb, 'B', sizeof(wb));
    expect(Ext4::WriteFile("/alias", wa, sizeof(wa)) == (int)sizeof(wa), "A: /alias", 0);
    int err = 0;
    Ext4Vol* b = vol_mount_fd(fdb, 0, &err);
    expect(b != nullptr, "mount B", err);
    if (!b) { close(fdb); return; }
    expect(b->WriteFile("/alias", wb, sizeof(wb)) == (int)sizeof(wb), "B: /alias", 0);
    expect(b->Unmount(false) == 0, "unmount B (its caches empty)", 0);
    Ext4::Unmount();
    expect(Ext4::Mount(img_read, img_write, nullptr, 0) == 0, "remount A (its caches empty)", 0);
    // both mounted (a mount bumps every stripe generation of its caches), THEN A fills its
    // caches, THEN B reads the same block numbers
    b = vol_mount_fd(fdb, 0, &err);
    expect(b != nullptr, "mount B again", err);
    if (!b) { close(fdb); return; }
    Ext4Inode ia, ib;
    expect(Ext4::Stat("/alias", &ia) == 0, "stat A /alias", 0);
    int ga = vx_readback(nullptr, "/alias", r, sizeof(r), 4096);
    expect(ga == (int)sizeof(r) && r[0] == 'A' && r[sizeof(r) - 1] == 'A', "A reads its bytes (now cached)", ga);
    expect(b->Stat("/alias", &ib) == 0, "stat B /alias", 0);
    printf("  info /alias: A first block %u, B first block %u\n", ia.i_block[5], ib.i_block[5]);
    expect(ia.i_block[5] == ib.i_block[5], "both files start at the same block number (the test can bite)", (int64_t)ib.i_block[5]);
    memset(r, 0, sizeof(r));
    int gb = vx_readback(b, "/alias", r, sizeof(r), 4096);
    int wrong = 0;
    for (uint32_t k = 0; k < sizeof(r); k++) if (r[k] != 'B') wrong++;
    expect(gb == (int)sizeof(r) && wrong == 0, "B reads ITS bytes, not A's cached ones (no aliasing)", wrong);
    expect(b->Unmount(false) == 0, "unmount B", 0);
    close(fdb);
}


// a journal commit that cannot reach the device aborts the session read-only: IsReadOnly() says so,
// every mutator answers -30, the unmount leaves the volume marked in use (the log is live), the abort
// flag ends with the session, and the next mount replays. pcwork and pcverify check a power cut at any
// device write of a journaled write and fsync workload. The workload makes, per step i:
static uint64_t pc_fdw();
static uint32_t pc_size(int i) { return 300u + (uint32_t)((i * 7919) % 40000); }
static void pc_fill(uint8_t* b, uint32_t n, int i) {
    fill_bytes(b, n, (uint32_t)(1000 + i));
    if (n >= 4) memcpy(b, &i, 4);
}
static int pc_side_open(const char* img, bool create) {
    char sp[512];
    snprintf(sp, sizeof(sp), "%s.pc", img);
    return open(sp, create ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDONLY, 0644);
}
static int pc_read_all(Ext4Vol* L, const char* p, uint8_t* out, uint32_t max) {
    int fd = L->Open(p, 1);
    if (fd < 0) return fd;
    uint32_t got = 0;
    for (;;) {
        int r = Ext4::Read(fd, out + got, max - got > 65536 ? 65536 : max - got);
        if (r <= 0) break;
        got += (uint32_t)r;
        if (got >= max) break;
    }
    Ext4::Close(fd);
    return (int)got;
}
static void phase_pcwork(Ext4Vol* L, const char* img, int cut, int steps) {
    printf("== pcwork (journaled write+fsync workload, cut before device write #%d)\n", cut);
    expect(L->JournalOn(), "journal on", 0);
    int side = pc_side_open(img, true);
    expect(side >= 0, "side file", side);
    static uint8_t b[65536];
    expect(L->Mkdir("/pc", 0755) == 0, "mkdir /pc", 0);
    pc_fill(b, 30000, 0);
    expect(L->WriteFile("/pc/tr", b, 30000) == 30000, "write /pc/tr", 0);
    expect(L->WriteFile("/pc/log", b, 0) == 0, "create /pc/log", 0);
    pc_fill(b, 2000, 0);
    expect(L->WriteFile("/pc/target", b, 2000) == 2000, "write /pc/target (step 0)", 0);
    pc_fill(b, 100, 0);
    expect(L->WriteFile("/pc/rec", b, 100) == 100, "write /pc/rec (step 0)", 0);
    pc_fill(b, 3000, 0);
    expect(L->WriteFile("/pc/q", b, 3000) == 3000, "write /pc/q (step 0)", 0);
    int holder = L->Open("/pc/q", 1);   // a second holder of /pc/q: its truncates go to quarantine
    expect(holder >= 0, "holder fd on /pc/q", holder);
    expect(L->Sync() == 0, "sync after setup", 0);
    int zero = 0;
    if (side >= 0) { (void)!pwrite(side, &zero, 4, 0); fsync(side); }
    uint64_t w0 = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED) + pc_fdw();
    g_crash_writes = cut;
    char p[64], q[64];
    int fails = 0;
    for (int i = 1; i <= steps; i++) {
        uint32_t n = pc_size(i);
        pc_fill(b, n, i);
        snprintf(p, sizeof(p), "/pc/s%d", i);
        if (L->WriteFile(p, b, n) != (int)n) fails++;
        uint32_t tn = 1000u + (uint32_t)(i * 37 % 3000);
        pc_fill(b, tn, i);
        if (L->WriteFile("/pc/t.tmp", b, tn) != (int)tn) fails++;
        if (L->Rename("/pc/t.tmp", "/pc/target") != 0) fails++;
        int fd = L->Open("/pc/log", 3);
        if (fd < 0) fails++;
        else {
            pc_fill(b, 4096, i);
            if (Ext4::WriteFd(fd, 0, true, 0, b, 4096) != 4096) fails++;
            Ext4::Close(fd);
        }
        snprintf(p, sizeof(p), "/pc/d%d", i);
        if (L->Mkdir(p, 0755) != 0) fails++;
        snprintf(q, sizeof(q), "/pc/d%d/c", i);
        pc_fill(b, 700, i);
        if (L->WriteFile(q, b, 700) != 700) fails++;
        if (i >= 2) {
            snprintf(q, sizeof(q), "/pc/d%d/c", i - 1);
            if (L->Unlink(q) != 0) fails++;
            snprintf(p, sizeof(p), "/pc/d%d", i - 1);
            if (L->Rmdir(p) != 0) fails++;
        }
        if (L->Truncate("/pc/tr", (uint64_t)((i * 3001) % 30000)) != 0) fails++;
        // "printf > file": open, O_TRUNC through the fd, write, close; /pc/q has another holder
        for (int w = 0; w < 2; w++) {
            const char* fp = w ? "/pc/q" : "/pc/rec";
            uint32_t wn = w ? 3000u : 100u;
            int tf = L->Open(fp, 3);
            if (tf < 0) { fails++; continue; }
            pc_fill(b, wn, i);
            if (L->TruncateFd(tf) != 0) fails++;
            if (Ext4::WriteFd(tf, 0, true, 0, b, wn) != (int)wn) fails++;
            Ext4::Close(tf);
        }
        snprintf(p, sizeof(p), "/pc/s%d", i);
        if (L->SetMeta(p, 0640, 1000 + i, 1000 + i, -1, 1700000000LL + i) != 0) fails++;
        if ((i & 1) == 0 || i == steps) {
            if (L->Sync() != 0) fails++;
            if (side >= 0) { (void)!pwrite(side, &i, 4, 0); fsync(side); }
        }
    }
    g_crash_writes = 0;
    if (holder >= 0) Ext4::Close(holder);
    uint64_t w = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED) + pc_fdw() - w0;
    printf("  pcwork completed: %llu device writes\n", (unsigned long long)w);
    expect(fails == 0, "every workload op", fails);
    if (side >= 0) close(side);
    fflush(stdout);
}
static void phase_pcverify(Ext4Vol* L, const char* img) {
    printf("== pcverify (the cut image: read-write, synced data present, a write works)\n");
    int side = pc_side_open(img, false);
    int s = -1;
    if (side >= 0) { if (pread(side, &s, 4, 0) != 4) s = -1; close(side); }
    printf("  info last synced step %d\n", s);
    expect(s >= 0, "the setup reached its sync (the cut is after it)", s);
    expect(!L->IsReadOnly(), "the cut volume mounts READ-WRITE", 0);
    static uint8_t b[131072], e[131072];
    char p[64];
    int bad = 0;
    for (int i = 1; i <= s; i++) {
        snprintf(p, sizeof(p), "/pc/s%d", i);
        uint32_t n = pc_size(i);
        pc_fill(e, n, i);
        int got = pc_read_all(L, p, b, sizeof(b));
        if (got != (int)n || memcmp(b, e, n) != 0) { if (bad++ < 4) printf("  FAIL %s got %d want %u\n", p, got, n); }
    }
    expect(bad == 0, "every synced /pc/s<i> holds its bytes", bad);
    int got = pc_read_all(L, "/pc/target", b, sizeof(b));
    int ts = got >= 4 ? *(int*)b : -1;
    bool tok = ts >= (s > 0 ? s : 0);
    if (tok) {
        uint32_t tn = ts == 0 ? 2000u : 1000u + (uint32_t)(ts * 37 % 3000);
        pc_fill(e, tn, ts);
        tok = got == (int)tn && memcmp(b, e, tn) == 0;
    }
    printf("  info /pc/target is step %d (%d bytes)\n", ts, got);
    expect(tok, "/pc/target is one whole version, at or after the last sync", ts);
    got = pc_read_all(L, "/pc/log", b, sizeof(b));
    bool lok = got >= 4096 * (s > 0 ? s : 0) && (got % 4096) == 0;
    for (int k = 0; lok && k < got / 4096; k++) {
        pc_fill(e, 4096, k + 1);
        if (memcmp(b + k * 4096, e, 4096) != 0) lok = false;
    }
    printf("  info /pc/log %d bytes\n", got);
    expect(lok, "/pc/log: every synced append present, every block right", got);
    for (int w = 0; w < 2; w++) {
        const char* fp = w ? "/pc/q" : "/pc/rec";
        uint32_t wn = w ? 3000u : 100u;
        int g2 = pc_read_all(L, fp, b, sizeof(b));
        int vs = g2 >= 4 ? *(int*)b : -1;
        pc_fill(e, wn, vs);
        // an unsynced O_TRUNC that landed without its write leaves the file empty (POSIX; Linux
        // ext4 too): that is a later step in flight, never the loss of a synced one
        bool ok2 = g2 == 0 || (g2 == (int)wn && vs >= (s > 0 ? s : 0) && memcmp(b, e, wn) == 0);
        printf("  info %s is step %d (%d bytes)\n", fp, vs, g2);
        expect(ok2, w ? "/pc/q (truncated while held): one whole version, at or after the last sync"
                      : "/pc/rec (open O_TRUNC write close): one whole version, at or after the last sync", vs);
    }
    pc_fill(e, 5000, 77);
    int wr = L->WriteFile("/pc/after", e, 5000);
    got = pc_read_all(L, "/pc/after", b, sizeof(b));
    expect(wr == 5000 && got == 5000 && memcmp(b, e, 5000) == 0, "a write after the cut works", wr);
    expect(L->Sync() == 0, "sync after the cut", 0);
}

// renover: a rename over a name that exists, while the directory changes. Firefox's prefs.js on
// KURONO-DATA ended with two entries of that name. The pattern:
static int ro_count(Ext4Vol* L, const char* dir, const char* name) {
    static Ext4DirInfo ents[512];
    int n = L->ListDir(dir, ents, 512, 0);
    int c = 0;
    for (int i = 0; i < n; i++) if (!strcmp(ents[i].name, name)) c++;
    return c;
}
static void phase_renover(Ext4Vol* L, int rounds, int nfiles) {
    printf("== renover (%d rounds over a %d-entry directory%s)\n", rounds, nfiles,
           L->JournalOn() ? ", journal on" : "");
    static uint8_t b[16384];
    char p[64], q[64];
    expect(L->Mkdir("/pf", 0755) == 0, "mkdir /pf", 0);
    for (int i = 0; i < nfiles; i++) {
        snprintf(p, sizeof(p), "/pf/profile-file-%03d.json", i);
        fill_bytes(b, 200 + i, (uint32_t)i);
        if (L->WriteFile(p, b, 200 + i) != 200 + i) { expect(false, "seed file", i); return; }
    }
    fill_bytes(b, 3000, 9000);
    expect(L->WriteFile("/pf/prefs.js", b, 3000) == 3000, "first prefs.js", 0);
    int dups = 0, bad = 0, cre = 0;
    uint32_t rs = 12345;
    for (int k = 1; k <= rounds; k++) {
        uint32_t n = 2000u + (uint32_t)(k * 131 % 9000);
        fill_bytes(b, n, (uint32_t)(9000 + k));
        if (L->WriteFile("/pf/prefs-1.js", b, n) != (int)n) bad++;
        if (L->Sync() != 0) bad++;
        if (L->Rename("/pf/prefs-1.js", "/pf/prefs.js") != 0) bad++;
        // open(O_CREAT) of names that exist: must answer -17 and add nothing
        if (L->CreateFile("/pf/prefs.js", 0644) != -17) cre++;
        rs = rs * 1103515245u + 12345u;
        snprintf(p, sizeof(p), "/pf/profile-file-%03u.json", (rs >> 8) % (uint32_t)nfiles);
        int cr = L->CreateFile(p, 0644);
        if (cr != -17 && cr != 0) bad++;
        // churn: free a slot somewhere in the directory, then fill another one
        rs = rs * 1103515245u + 12345u;
        snprintf(q, sizeof(q), "/pf/profile-file-%03u.json", (rs >> 8) % (uint32_t)nfiles);
        L->Unlink(q);
        if ((k % 3) == 0) {
            snprintf(q, sizeof(q), "/pf/sessionstore-%d.tmp", k);
            fill_bytes(b, 100, (uint32_t)k);
            if (L->WriteFile(q, b, 100) != 100) bad++;
            if (L->Unlink(q) != 0) bad++;
        }
        if (ro_count(L, "/pf", "prefs.js") != 1) { if (dups++ < 3) printf("  FAIL round %d: prefs.js x%d\n", k, ro_count(L, "/pf", "prefs.js")); }
        if (ro_count(L, "/pf", p + 4) > 1) { if (dups++ < 3) printf("  FAIL round %d: %s duplicated\n", k, p); }
    }
    expect(bad == 0, "every write/sync/rename/create/unlink", bad);
    expect(cre == 0, "O_CREAT of the existing prefs.js answers -17 every round", cre);
    expect(dups == 0, "every name exactly once in /pf after every round", dups);
    static uint8_t r[16384], e[16384];
    uint32_t n = 2000u + (uint32_t)(rounds * 131 % 9000);
    fill_bytes(e, n, (uint32_t)(9000 + rounds));
    int fd = L->Open("/pf/prefs.js", 1);
    int got = fd >= 0 ? Ext4::Read(fd, r, sizeof(r)) : fd;
    if (fd >= 0) Ext4::Close(fd);
    expect(got == (int)n && memcmp(r, e, n) == 0, "prefs.js holds the last round's bytes", got);
    expect(ro_count(L, "/pf", "prefs-1.js") == 0, "no prefs-1.js left", 0);
}


// orphan (#25, datafs): an unlinked file still open is an orphan on disk (links 0, blocks and inode
// bit still set) until its last close. While one is durable the superblock must not say clean;
// after the close and the next commit it says clean again. Reads s_state straight from the image.
static int sb_state_bit(void) {
    uint8_t v = 0;
    if (pread(g_fd, &v, 1, 1024 + 0x3A) != 1) return -1;
    return v & 1;
}
// the head of the on-disk orphan list (s_last_orphan) and whether RECOVER is set
static uint32_t sb_orphan_head() { uint32_t v = 0; return pread(g_fd, &v, 4, 1024 + 0xE8) == 4 ? v : 0xFFFFFFFFu; }
static int sb_recover_bit() { uint32_t v = 0; return pread(g_fd, &v, 4, 1024 + 0x60) == 4 ? (int)((v >> 2) & 1) : -1; }
static void phase_orphan(void) {
    printf("== orphan (an unlinked-open file is on the on-disk orphan list until its last close)\n");
    static uint8_t b[8192];
    fill_bytes(b, sizeof(b), 4242);
    expect(Ext4::WriteFile("/orph", b, sizeof(b)) == (int)sizeof(b), "write /orph", 0);
    expect(Ext4::Legacy()->Sync() == 0, "sync", 0);
    expect(sb_state_bit() == 1, "fully journaled: the superblock says clean", sb_state_bit());
    expect(sb_recover_bit() == 1, "a journaled session keeps RECOVER set", sb_recover_bit());
    expect(sb_orphan_head() == 0, "no orphan yet", (int)sb_orphan_head());
    Ext4Inode oi;
    expect(Ext4::Stat("/orph", &oi) == 0, "stat /orph", 0);
    int fd = Ext4::Open("/orph", 3);
    expect(fd >= 0, "open /orph", fd);
    expect(Ext4::Unlink("/orph") == 0, "unlink /orph while open", 0);
    expect(Ext4::Legacy()->Sync() == 0, "sync with the orphan", 0);
    expect(sb_orphan_head() != 0, "the orphan is on the list of the superblock", (int)sb_orphan_head());
    expect(sb_state_bit() == 1, "and the volume stays a journaled one", sb_state_bit());
    expect(Ext4::WriteFd(fd, 0, true, 0, b, 4096) == 4096, "write to the orphan", 0);
    Ext4::Close(fd);
    expect(Ext4::Legacy()->Sync() == 0, "sync after the last close", 0);
    expect(sb_orphan_head() == 0, "orphan reaped and committed: off the list", (int)sb_orphan_head());
    expect(Ext4::WriteFile("/orph2", b, 100) == 100, "a later write", 0);
    expect(Ext4::Legacy()->Sync() == 0, "sync", 0);
    expect(sb_state_bit() == 1, "still clean", sb_state_bit());
}

static uint64_t pc_fdw() { return __atomic_load_n(&g_wr_fd_calls, __ATOMIC_RELAXED); }
static void phase_jabort(void) {
    printf("== jabort: the device dies under a journalled op\n");
    expect(Ext4::Mkdir("/ja1", 0755) == 0, "mkdir /ja1 (journal on)", 0);
    expect(Ext4::WriteFile("/ja1/f", "hello", 5) == 5, "write /ja1/f", 0);
    g_wdead = 1;
    int r = Ext4::Mkdir("/ja2", 0755);
    printf("  info mkdir with a dead device: %d\n", r);
    g_wdead = 0;
    expect(Ext4::IsReadOnlyForced(), "the failed commit aborted the session", 0);
    expect(Ext4::IsReadOnly(), "R1: IsReadOnly() is true after the abort", 0);
    expect(Ext4::Mkdir("/ja3", 0755) == -30, "R1: mkdir answers EROFS", 0);
    expect(Ext4::WriteFile("/ja1/g", "x", 1) == -30, "R1: a file write answers EROFS", 0);
    expect(Ext4::Unlink("/ja1/f") == -30, "R1: unlink answers EROFS", 0);
    expect(Ext4::Symlink("t", "/ja4") == -30, "R1: symlink answers EROFS", 0);
    Ext4::Unmount();
    expect(!Ext4::IsReadOnlyForced(), "R3: the abort flag ended with the session", 0);
    uint8_t sbb[2];
    // #25: every metadata write of the session went through the journal and the dead device took
    // nothing after that, so the superblock still says clean (the last checkpoint is the image) and
    // the remount writes; run.sh's e2fsck -fn checks the claim.
    if (pread(g_fd, sbb, 2, 1024 + 0x3A) == 2)
        expect((sbb[0] & 1) == 1, "the aborted, fully journaled volume is still marked clean", sbb[0]);
    int m = Ext4::Mount(img_read, img_write, nullptr, 0);
    expect(m == 0, "remount after the abort", m);
    expect(!Ext4::IsReadOnly(), "clean + empty log: the remount is read-write", 0);
    Ext4Inode in;
    expect(Ext4::Stat("/ja1/f", &in) == 0 && in.i_size_lo == 5, "/ja1/f survived", 0);
    expect(Ext4::Mkdir("/ja5", 0755) == 0, "the remounted volume writes", 0);
}


// inoexh: every inode of the volume, through groups mke2fs left INODE_UNINIT (and, on a
// lazy_itable_init image, with tables never zeroed): create until -28, the count must be what
// StatFs said was free; unlink every other file, create them again; the file contents read back.
// run.sh runs it on `mkfs.ext4 -i 2500000` (3 groups x 64 inodes) and on a garbage-filled lazy
// image, then e2fsck -fn (INODE_UNINIT left set on a used group, or a new inode keeping the
// dead record's tail, fails there).
// staleino / stalecut: a failed create must not leave its inode record behind. The
// failing cases are an existing name for a file, directory and symlink, and a directory that
// cannot grow on a full volume (fault-injected block allocation).
static void phase_staleino(int cut) {
    printf("== staleino (cut before device write #%d of the failing creates)\n", cut);
    Ext4::Rmdir("/st");
    expect(Ext4::Mkdir("/st", 0755) == 0, "mkdir /st", 0);
    expect(Ext4::Mkdir("/st/many", 0755) == 0, "mkdir /st/many", 0);
    static uint8_t b[64];
    fill_bytes(b, sizeof(b), 9);
    expect(Ext4::WriteFile("/st/f", b, sizeof(b)) == (int)sizeof(b), "write /st/f", 0);
    expect(Ext4::Mkdir("/st/d", 0755) == 0, "mkdir /st/d", 0);
    expect(Ext4::Symlink("target", "/st/l") == 0, "symlink /st/l", 0);
    // fill the inode table, then free a few inodes: e2fsck scans a group whose
    // bg_itable_unused is 0, where a stale unused record shows.
    expect(Ext4::Mkdir("/st/fill", 0755) == 0, "mkdir /st/fill", 0);
    char p[128];
    int made = 0;
    for (; made < 1000; made++) {
        snprintf(p, sizeof(p), "/st/fill/f%04d", made);
        if (Ext4::CreateFile(p, 0644) != 0) break;
    }
    expect(made > 0, "filled the inode table", made);
    for (int k = 0; k < 32; k++) {
        snprintf(p, sizeof(p), "/st/fill/f%04d", k);
        expect(Ext4::Unlink(p) == 0, "unlink a fill inode", k);
    }
    uint64_t w0 = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED);
    g_crash_writes = cut;
    expect(Ext4::CreateFile("/st/f", 0644) == -17, "create existing file: -17", 0);
    expect(Ext4::Legacy()->Sync() == 0, "sync after existing file", 0);
    expect(Ext4::Mkdir("/st/d", 0755) == -17, "mkdir existing directory: -17", 0);
    expect(Ext4::Legacy()->Sync() == 0, "sync after existing directory", 0);
    expect(Ext4::Symlink("target", "/st/l") == -17, "symlink existing name: -17", 0);
    expect(Ext4::Legacy()->Sync() == 0, "sync after existing symlink", 0);
    int full = 0;
    for (int k = 0; k < 80; k++) {
        char nm[100];
        for (int i = 0; i < 80; i++) nm[i] = (char)('a' + ((k + i) % 26));
        nm[80] = 0;
        snprintf(p, sizeof(p), "/st/many/%s", nm);
        Ext4::SetAllocFail(1);
        int r = Ext4::CreateFile(p, 0644);
        Ext4::SetAllocFail(0);
        if (r == -28) { full = 1; break; }
        if (r != 0) { expect(false, "filling create", r); break; }
    }
    expect(Ext4::Legacy()->Sync() == 0, "sync after the full-directory create", 0);
    g_crash_writes = 0;
    uint64_t w = __atomic_load_n(&g_wr_calls, __ATOMIC_RELAXED) - w0;
    printf("  stale completed: %llu device writes\n", (unsigned long long)w);
    expect(full, "a create failed when the directory could not grow: -28", 0);
    fflush(stdout);
}

static void phase_inoexh(void) {
    printf("== inoexh: exhaust the inodes through INODE_UNINIT groups\n");
    uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0;
    uint32_t bs = 0;
    expect(Ext4::StatFs(&blocks, &bfree, &files, &ffree, &bs) == 0, "statfs", 0);
    printf("  info inodes %llu free %llu\n", (unsigned long long)files, (unsigned long long)ffree);
    expect(Ext4::Mkdir("/ie", 0755) == 0, "mkdir /ie", 0);
    char p[64], b[64];
    uint32_t n = 0;
    int last = 0;
    for (;;) {
        snprintf(p, sizeof(p), "/ie/f%04u", n);
        snprintf(b, sizeof(b), "inode %u payload", n);
        last = Ext4::WriteFile(p, b, (uint32_t)strlen(b));
        if (last != (int)strlen(b)) break;
        if (++n > 100000) break;
    }
    printf("  info created %u files, then %d\n", n, last);
    expect(last == -28, "the create past the last inode answers ENOSPC", last);
    expect((uint64_t)n + 1 == ffree, "every free inode was handed out (files + /ie)", (int)n);
    for (uint32_t i = 0; i < n; i += 2) {
        snprintf(p, sizeof(p), "/ie/f%04u", i);
        if (Ext4::Unlink(p) != 0) { expect(false, "unlink", (int)i); break; }
    }
    uint32_t again = 0;
    for (uint32_t i = 0; i < n; i += 2) {
        snprintf(p, sizeof(p), "/ie/g%04u", i);
        snprintf(b, sizeof(b), "again %u", i);
        if (Ext4::WriteFile(p, b, (uint32_t)strlen(b)) == (int)strlen(b)) again++;
    }
    expect(again == (n + 1) / 2, "the freed inodes are handed out again", (int)again);
    uint32_t bad = 0;
    for (uint32_t i = 1; i < n; i += 2) {
        char r[64];
        snprintf(p, sizeof(p), "/ie/f%04u", i);
        snprintf(b, sizeof(b), "inode %u payload", i);
        memset(r, 0, sizeof(r));
        int g = vx_readback(nullptr, p, (uint8_t*)r, sizeof(r) - 1);
        if (g != (int)strlen(b) || memcmp(r, b, strlen(b)) != 0) bad++;
    }
    expect(bad == 0, "every surviving file reads back", (int)bad);
}


// trunc and truncmap cover SetMeta, Truncate, FtruncateFd and O_TRUNC on a shared inode.
static bool tr_read_eq(const char* p, const uint8_t* want, uint32_t n, uint64_t size) {
    Ext4Inode in;
    if (Ext4::Stat(p, &in) != 0) return false;
    uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    if (sz != size) { printf("  .. %s size %llu want %llu\n", p, (unsigned long long)sz, (unsigned long long)size); return false; }
    uint8_t* got = (uint8_t*)malloc(size + 1);
    int r = Ext4::ReadWholeFile(p, got, (uint32_t)size);
    bool ok = r == (int)size;
    for (uint64_t i = 0; ok && i < size; i++) {
        uint8_t w = i < n ? want[i] : 0;
        if (got[i] != w) { printf("  .. %s byte %llu = %u want %u\n", p, (unsigned long long)i, got[i], w); ok = false; }
    }
    free(got);
    return ok;
}
static uint64_t tr_bfree(void) {
    uint64_t b = 0, f = 0, fi = 0, ff = 0;
    uint32_t bs = 0;
    Ext4::StatFs(&b, &f, &fi, &ff, &bs);
    return f;
}
static uint16_t tr_depth(const char* p) {
    Ext4Inode in;
    if (Ext4::Stat(p, &in) != 0) return 0xFFFF;
    return ((const Ext4ExtentHeader*)in.i_block)->eh_depth;
}
static void tr_shrink_grow(const char* p, uint32_t BS, uint32_t nblk) {
    // a contiguous file: shrink unaligned, grow (zeros), shrink into the direct range, to 0
    uint32_t n = nblk * BS;
    uint8_t* d = (uint8_t*)malloc(n);
    fill_bytes(d, n, 77);
    expect(Ext4::WriteFile(p, d, n) == (int)n, "write the file", 0);
    uint32_t c1 = (nblk / 4) * BS + 50;
    expect(Ext4::Truncate(p, c1) == 0, "shrink to an unaligned size", 0);
    expect(tr_read_eq(p, d, c1, c1), "the kept bytes read back", 0);
    uint32_t g1 = (nblk / 2) * BS + 3;
    expect(Ext4::Truncate(p, g1) == 0, "grow again", 0);
    expect(tr_read_eq(p, d, c1, g1), "the grown range reads zeros (the cut tail too)", 0);
    expect(Ext4::Truncate(p, 5 * BS) == 0, "shrink to 5 blocks", 0);
    expect(tr_read_eq(p, d, 5 * BS, 5 * BS), "5 blocks read back", 0);
    expect(Ext4::Truncate(p, 0) == 0, "truncate to 0", 0);
    expect(tr_read_eq(p, d, 0, 0), "empty", 0);
    expect(Ext4::Truncate(p, 3 * BS) == 0, "grow an empty file (a hole)", 0);
    expect(tr_read_eq(p, d, 0, 3 * BS), "the hole reads zeros", 0);
    free(d);
}
static void phase_trunc(bool map) {
    printf("== trunc%s\n", map ? "map (classic block map)" : "");
    const uint32_t BS = Ext4::BlockSize();
    expect(Ext4::Mkdir("/tm", 0755) == 0, "mkdir /tm", 0);
    if (map) {
        // 12 direct + one indirect block of pointers + into the double indirect range
        tr_shrink_grow("/tm/m", BS, 12 + BS / 4 + 40);
        return;
    }
    expect(Ext4::WriteFile("/tm/f", "meta", 4) == 4, "write /tm/f", 0);
    expect(Ext4::SetMeta("/tm/f", 0600, 1000, 1001, 1000000000LL, 4000000000LL) == 0, "SetMeta all fields", 0);
    Ext4Inode in;
    expect(Ext4::Stat("/tm/f", &in) == 0, "stat /tm/f", 0);
    expect((in.i_mode & 0xF000) == 0x8000 && (in.i_mode & 07777) == 0600, "mode 0600, still a regular file", in.i_mode);
    expect(in.i_uid == 1000 && in.i_gid == 1001, "uid 1000 gid 1001", in.i_uid);
    expect(in.i_atime == 1000000000u, "atime", (int)in.i_atime);
    expect(in.i_mtime == (uint32_t)4000000000ULL && (in.i_mtime_extra & 3) == 1, "mtime past 2038 (epoch bit)", (int)in.i_mtime_extra);
    expect(Ext4::SetMeta("/tm/f", -1, 70000, -1, -1, -1) == 0, "SetMeta uid only", 0);
    expect(Ext4::Stat("/tm/f", &in) == 0, "stat", 0);
    expect(in.i_uid == (70000 & 0xFFFF) && in.i_osd2[4] == 1 && in.i_osd2[5] == 0, "uid 70000 (high half)", in.i_uid);
    expect(in.i_gid == 1001 && (in.i_mode & 07777) == 0600 && in.i_atime == 1000000000u, "the other fields unchanged", 0);
    expect(Ext4::SetMeta("/tm", 0700, -1, 2000, -1, -1) == 0, "SetMeta on a directory", 0);
    expect(Ext4::Stat("/tm", &in) == 0 && (in.i_mode & 0xF000) == 0x4000 && (in.i_mode & 07777) == 0700 && in.i_gid == 2000,
           "directory mode/gid", in.i_mode);
    expect(Ext4::SetMeta("/tm/none", 0644, -1, -1, -1, -1) == -2, "SetMeta on a missing path", 0);
    // a deep extent tree, cut in the middle, near the start, to 0, then grown
    const uint32_t leaf_cap = (BS - 12u) / 12u;
    const uint32_t NW = 4 * leaf_cap * 2 + 100;   // past depth 1's 4 x leaf_cap entries
    int fd = Ext4::Open("/tm/deep", 2);
    if (fd < 0) { expect(Ext4::CreateFile("/tm/deep", 0644) == 0, "create /tm/deep", 0); fd = Ext4::Open("/tm/deep", 2); }
    expect(fd >= 0, "open /tm/deep", fd);
    uint8_t* blk = (uint8_t*)malloc(BS);
    int failed = 0;
    for (uint32_t i = 0; i < NW; i++) {   // every other block: no two extents merge
        fill_bytes(blk, BS, 300 + i);
        if (Ext4::Seek(fd, (int64_t)(2u * i) * BS, 0) != 0) failed++;
        if (Ext4::Write(fd, blk, BS) != (int)BS) failed++;
    }
    Ext4::Close(fd);
    expect(failed == 0, "scattered extents written", failed);
    printf("  info /tm/deep: %u extents, depth %u\n", NW, tr_depth("/tm/deep"));
    expect(tr_depth("/tm/deep") >= 1, "a block-stored tree", tr_depth("/tm/deep"));
    uint64_t f0 = tr_bfree();
    const uint32_t cutb = NW;   // logical block NW = extent NW/2: the middle of the tree
    expect(Ext4::Truncate("/tm/deep", (uint64_t)cutb * BS + 100) == 0, "cut the tree in the middle", 0);
    uint64_t f1 = tr_bfree();
    printf("  info freed %llu blocks\n", (unsigned long long)(f1 - f0));
    expect(f1 > f0 + NW / 2 - 4, "about half the data blocks came back", (int)(f1 - f0));
    int bad = 0;
    fd = Ext4::Open("/tm/deep", 0);
    for (uint32_t i = 0; i < NW && bad < 4; i++) {
        uint8_t want[65536];
        uint64_t at = (uint64_t)(2u * i) * BS;
        if (at >= (uint64_t)cutb * BS + 100) break;
        uint32_t n = BS;
        if (at + n > (uint64_t)cutb * BS + 100) n = (uint32_t)((uint64_t)cutb * BS + 100 - at);
        fill_bytes(want, BS, 300 + i);
        if (Ext4::Seek(fd, (int64_t)at, 0) != 0 || Ext4::Read(fd, blk, n) != (int)n || memcmp(blk, want, n) != 0) bad++;
    }
    Ext4::Close(fd);
    expect(bad == 0, "the kept extents read back", bad);
    expect(Ext4::Truncate("/tm/deep", 3 * BS + 7) == 0, "cut into the first leaf", 0);
    expect(Ext4::Truncate("/tm/deep", 0) == 0, "truncate the tree to 0", 0);
    expect(tr_depth("/tm/deep") == 0, "an empty inline root again", tr_depth("/tm/deep"));
    expect(Ext4::Truncate("/tm/deep", 10 * BS) == 0, "grow to 10 blocks", 0);
    expect(tr_read_eq("/tm/deep", blk, 0, 10 * BS), "10 blocks of zeros", 0);
    free(blk);
    tr_shrink_grow("/tm/c", BS, 300);
    // a truncate while another fd holds the inode: the blocks are freed on disk in the truncate's own
    // transaction, so a power cut cannot leave them marked used and unmapped. They are quarantined
    // too: the allocator does not hand them out until that fd is closed.
    {
        uint32_t n = 64 * BS;
        uint8_t* d = (uint8_t*)malloc(n);
        fill_bytes(d, n, 5);
        auto first_blk = [](const char* path) -> uint64_t {
            Ext4Inode in;
            if (Ext4::ReadInodeByPath(path, &in) != 0) return 0;
            const uint8_t* ib = (const uint8_t*)in.i_block;
            uint16_t hi; uint32_t lo;
            memcpy(&hi, ib + 12 + 6, 2); memcpy(&lo, ib + 12 + 8, 4);
            return ((uint64_t)hi << 32) | lo;
        };
        expect(Ext4::WriteFile("/tm/d", d, n) == (int)n, "write /tm/d", 0);
        uint64_t d0 = first_blk("/tm/d");
        int rfd = Ext4::Open("/tm/d", 0);
        expect(rfd >= 0, "open /tm/d", rfd);
        uint64_t a = tr_bfree();
        expect(Ext4::Truncate("/tm/d", 0) == 0, "truncate /tm/d with an fd open", 0);
        uint64_t b = tr_bfree();
        expect(b >= a + 64, "its blocks are free on disk at once (the truncate's transaction)", (int)(b - a));
        expect(Ext4::WriteFile("/tm/e", d, n) == (int)n, "write /tm/e while the fd is open", 0);
        uint64_t e0 = first_blk("/tm/e");
        expect(d0 && e0 && (e0 + 64 <= d0 || e0 >= d0 + 64), "the quarantined blocks are not handed out while the fd is open", (int64_t)e0 - (int64_t)d0);
        Ext4::Close(rfd);
        expect(Ext4::Unlink("/tm/e") == 0, "unlink /tm/e", 0);
        uint64_t c = tr_bfree();
        expect(c >= a + 64, "nothing leaked after the last close", (int)(c - a));
        // O_TRUNC with a second fd open
        expect(Ext4::WriteFile("/tm/d", d, n) == (int)n, "rewrite /tm/d", 0);
        int w1 = Ext4::Open("/tm/d", 2), r2 = Ext4::Open("/tm/d", 0);
        expect(w1 >= 0 && r2 >= 0, "two fds", 0);
        a = tr_bfree();
        expect(Ext4::TruncateFd(w1) == 0, "O_TRUNC on a shared inode", 0);
        Ext4::Close(w1);
        b = tr_bfree();
        Ext4::Close(r2);
        c = tr_bfree();
        expect(b >= a + 64 && c == b, "freed with the truncate; the last close frees nothing twice", (int)(c - a));
        // FtruncateFd
        int w = Ext4::Open("/tm/d", 2);
        expect(Ext4::FtruncateFd(w, 1234) == 0, "FtruncateFd to 1234", 0);
        Ext4::Close(w);
        expect(tr_read_eq("/tm/d", d, 0, 1234), "1234 zero bytes", 0);
        int r = Ext4::Open("/tm/d", 0);
        expect(Ext4::FtruncateFd(r, 0) == -22, "FtruncateFd on a read-only fd: EINVAL", 0);
        Ext4::Close(r);
        expect(Ext4::Truncate("/tm", 0) == -21, "Truncate on a directory: EISDIR", 0);
        free(d);
    }
}


// volident: one volume can be mounted only once, whichever path mounts it first (the legacy
// facade or the pool). Every path operation on an unmounted volume answers -19 before any inode
// math. Without that check, a boot hit a divide error on inodes_per_group = 0.
static void phase_volident(void) {
    printf("== volident: double mounts both ways, ops on unmounted volumes\n");
    Ext4DevOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.read = img_read;
    ops.write = img_write;
    ops.ctx = nullptr;
    ops.part_offset = 0;
    ops.dev_id = 0;
    int err = 0;
    Ext4Vol* v = Ext4Vol::Mount(ops, 0, &err);
    expect(!v && err == -16, "pool mount of the volume the legacy facade holds: -16", err);
    Ext4::Unmount();
    Ext4Inode in;
    Ext4DirInfo ents[4];
    char buf[64];
    expect(Ext4::Stat("/", &in) == -19, "#7: Stat on the unmounted legacy volume: -19", Ext4::Stat("/", &in));
    expect(!Ext4::Exists("/") && !Ext4::IsDir("/"), "#7: Exists/IsDir false", 0);
    expect(Ext4::ReadWholeFile("/x", buf, sizeof(buf)) < 0, "#7: ReadWholeFile fails", 0);
    expect(Ext4::ListDir("/", ents, 4) < 0, "#7: ListDir fails", 0);
    expect(Ext4::ReadLink("/l", buf, sizeof(buf)) < 0, "#7: ReadLink fails", 0);
    expect(Ext4::WriteFile("/x", "a", 1) < 0 && Ext4::Mkdir("/d", 0755) < 0, "#7: writes fail", 0);
    expect(Ext4::SetMeta("/", 0755, -1, -1, -1, -1) == -19 && Ext4::Truncate("/x", 0) == -19, "#7: SetMeta/Truncate -19", 0);
    expect(Ext4::Open("/x", 0) < 0, "#7: Open fails", 0);
    v = Ext4Vol::Mount(ops, 0, &err);
    expect(v != nullptr, "pool mount once the legacy volume let go", err);
    if (!v) return;
    expect(Ext4::Mount(img_read, img_write, nullptr, 0) == -16, "legacy mount of the volume the pool holds: -16", 0);
    expect(Ext4::MountRo(img_read, nullptr, 0) == -16, "legacy read-only mount of it: -16", 0);
    expect(v->WriteFile("/vi.txt", "pool", 4) == 4, "the pool volume still works", 0);
    expect(v->Unmount(true) == 0, "pool unmount", 0);
    expect(v->Stat("/", &in) == -19, "#7: Stat on the unmounted pool volume: -19", 0);
    expect(v->ListDir("/", ents, 4) < 0, "#7: ListDir on it fails", 0);
    expect(Ext4::Mount(img_read, img_write, nullptr, 0) == 0, "legacy mount after the pool let go", 0);
    expect(Ext4::ReadWholeFile("/vi.txt", buf, sizeof(buf)) == 4 && memcmp(buf, "pool", 4) == 0, "the pool's file is there", 0);
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s fill|check|both|meta|frag|deep|deep3|deepfault|deepfaultlazy|bigdir|filler|clean|perf|conc|scale|append|ascale|ops|opsscale|nsstress|mix|tree|nestrace|metarace|crashimg|unclean|jbdlog|journal|journalcrash|journalatom|crashat|roread|rorefuse|setrecover IMAGE [arg] [bytes]\n", argv[0]); return 2; }
    const char* mode = argv[1];
    // raw image helper: no mount, no driver at all.
    if (!strcmp(mode, "setrecover")) { int rc = phase_setrecover(argv[2]); printf(rc ? "EXT4HOST: FAIL\n" : "EXT4HOST: PASS\n"); return rc; }
    int arg_n = (argc > 3) ? atoi(argv[3]) : 4;        // threads for conc/scale
    int arg_b = (argc > 4) ? atoi(argv[4]) : 512;      // bytes per file for conc/scale
    // the read-only proofs open the image read-only: a write attempt would get EBADF at the
    // device on top of the driver having no write callback.
    bool ro_mode = !strcmp(mode, "roread") || !strcmp(mode, "rorefuse");
    g_fd = open(argv[2], ro_mode ? O_RDONLY : O_RDWR);
    if (g_fd < 0) { perror("open image"); return 2; }

    if (ro_mode) {
        int m = Ext4::MountRo(img_read, nullptr, 0);
        if (!strcmp(mode, "rorefuse")) {
            expect(m == -30, "read-only mount REFUSED a needs_recovery volume", m);
            if (m == 0) Ext4::Unmount();
            close(g_fd);
            printf(g_fail ? "EXT4HOST: FAIL %d\n" : "EXT4HOST: PASS\n", g_fail);
            return g_fail ? 1 : 0;
        }
        expect(m == 0, "MountRo", m);
        if (m == 0) phase_roread();
        if (m == 0) Ext4::Unmount();
        close(g_fd);
        printf(g_fail ? "EXT4HOST: FAIL %d\n" : "EXT4HOST: PASS\n", g_fail);
        return g_fail ? 1 : 0;
    }

    int m = Ext4::Mount(img_read, img_write, nullptr, 0);
    expect(m == 0, "mount", m);
    if (m != 0) return 1;
    // crashimg must NOT take the generic unmount below, and unclean EXPECTS the mount to have
    // been refused a write callback. both check their own precondition.
    if (!strcmp(mode, "crashimg")) { phase_crashimg(); }
    if (!strcmp(mode, "jbdlog")) { phase_jbdlog(argc > 3 ? argv[3] : "full"); }
    if (!strcmp(mode, "journalcrash")) {
        phase_journal(true);
        _exit(0);   // phase_journal(true) already _exit'd; unreachable, kept for clarity
    }
    if (!strcmp(mode, "journal")) { phase_journal(false); }
    if (!strcmp(mode, "journalatom")) {
        phase_journalatom();
        _exit(0);   // phase_journalatom already _exit'd; unreachable, kept for clarity
    }
    if (!strcmp(mode, "crashat")) { phase_crashat(argc > 3 ? atoi(argv[3]) : 0); }
    else if (!strcmp(mode, "crashatmkdir")) { phase_crashat_mkdir(argc > 3 ? atoi(argv[3]) : 0); }
    else if (!strncmp(mode, "crash", 5) && strcmp(mode, "crashimg")) { phase_crashop(mode + 5, argc > 3 ? atoi(argv[3]) : 0); }
    if (!strcmp(mode, "unclean")) {
        int rc = phase_unclean();
        Ext4::Unmount();
        close(g_fd);
        printf(rc ? "EXT4HOST: FAIL\n" : "EXT4HOST: PASS\n");
        return rc ? 1 : 0;
    }
    expect(!Ext4::IsReadOnlyForced(), "mounted read-write", 0);

    if (!strcmp(mode, "fill") || !strcmp(mode, "both"))  phase_fill();
    if (!strcmp(mode, "check") || !strcmp(mode, "both")) phase_check();
    if (!strcmp(mode, "meta"))                            phase_meta();
    if (!strcmp(mode, "frag"))                            phase_frag();
    if (!strcmp(mode, "deep"))                            phase_deep();
    if (!strcmp(mode, "deep3"))                           phase_deep3();
    if (!strcmp(mode, "deepfault"))                       phase_deepfault(false, 2);
    if (!strcmp(mode, "deepfault3"))                      phase_deepfault(false, 3);
    if (!strcmp(mode, "deepfaultprep"))                   phase_deepfaultprep(argc > 3 ? atoi(argv[3]) : 2);
    if (!strcmp(mode, "deepfaultstep"))
        phase_deepfaultstep(argc > 3 ? atoi(argv[3]) : 1, argc > 4 ? atoi(argv[4]) : 0);
    if (!strcmp(mode, "deepfaultlazy"))                   phase_deepfault(true, 2);
    if (!strcmp(mode, "deepfault3lazy"))                  phase_deepfault(true, 3);
    if (!strcmp(mode, "bigdir"))                          phase_bigdir();
    if (!strcmp(mode, "filler"))                          phase_filler();
    if (!strcmp(mode, "inoexh"))                          phase_inoexh();
    if (!strcmp(mode, "staleino"))                        phase_staleino(0);
    if (!strcmp(mode, "stalecut"))                        phase_staleino(argc > 3 ? atoi(argv[3]) : 0);
    if (!strcmp(mode, "trunc"))                           phase_trunc(false);
    if (!strcmp(mode, "truncmap"))                        phase_trunc(true);
    if (!strcmp(mode, "volident"))                        phase_volident();
    if (!strcmp(mode, "clean"))                          phase_cleanup();
    if (!strcmp(mode, "perf"))                           phase_perf();
    if (!strcmp(mode, "traceops"))                        phase_traceops();
    if (!strcmp(mode, "dirscale"))                        phase_dirscale(argc > 3 ? atoi(argv[3]) : 5000);
    if (!strcmp(mode, "unlinktime"))                      phase_unlinktime();
    if (!strcmp(mode, "htreeops"))                        phase_htreeops(argc > 3 ? argv[3] : "/big", argc > 4 ? atoi(argv[4]) : 20);
    if (!strcmp(mode, "conc"))                            phase_conc(arg_n, 8, (uint32_t)arg_b);
    if (!strcmp(mode, "scale"))                           phase_scale((uint32_t)arg_b);
    if (!strcmp(mode, "append"))                          phase_append(arg_n, 8, (uint32_t)arg_b);
    if (!strcmp(mode, "ascale"))                          phase_append_scale((uint32_t)arg_b);
    if (!strcmp(mode, "ops"))                             phase_ops((uint32_t)arg_n);   // arg3 = seed
    if (!strcmp(mode, "opsscale"))                        phase_ops_scale(arg_n);
    if (!strcmp(mode, "nsstress"))                        phase_nsstress(arg_n, arg_b);
    if (!strcmp(mode, "mix"))                             phase_mix(arg_n, arg_b);
    if (!strcmp(mode, "tree"))                            phase_tree(arg_n, arg_b);
    if (!strcmp(mode, "metarace"))                        phase_metarace(arg_n, arg_b);
    if (!strcmp(mode, "nestrace"))                        phase_nestrace(arg_n, arg_b);
    if (!strcmp(mode, "xa"))                              phase_xa(arg_n, arg_b);
    if (!strcmp(mode, "xaapp"))                           phase_xaapp(arg_n, (uint32_t)arg_b);
    if (!strcmp(mode, "openrace"))                        phase_openrace(arg_n, (uint32_t)arg_b);
    if (!strcmp(mode, "dcrace"))                          phase_dcrace(arg_n, arg_b);
    if (!strcmp(mode, "winfrag"))                         phase_winfrag(arg_n);
    if (!strcmp(mode, "uwwrite"))                         phase_uwwrite(arg_n);
    if (!strcmp(mode, "smallfiles"))                      phase_smallfiles(arg_n);
    if (!strcmp(mode, "umreap"))                          phase_umreap();
    if (!strcmp(mode, "volpair"))  phase_volpair(argc > 3 ? argv[3] : "", argc > 4 ? atoi(argv[4]) : 4);
    if (!strcmp(mode, "voldie"))   phase_voldie(argc > 3 ? argv[3] : "", argc > 4 ? atoi(argv[4]) : 20);
    if (!strcmp(mode, "volalias")) phase_volalias(argc > 3 ? argv[3] : "");
    if (!strcmp(mode, "jabort"))   phase_jabort();
    if (!strcmp(mode, "orphan"))   phase_orphan();
    if (!strcmp(mode, "pcwork"))   phase_pcwork(Ext4::Legacy(), argv[2], argc > 3 ? atoi(argv[3]) : 0, 24);
    if (!strcmp(mode, "pcverify")) phase_pcverify(Ext4::Legacy(), argv[2]);
    if (!strcmp(mode, "renover"))  phase_renover(Ext4::Legacy(), argc > 3 ? atoi(argv[3]) : 200, argc > 4 ? atoi(argv[4]) : 30);
    if (!strcmp(mode, "renoverv") && argc > 3) {
        int fdb = open(argv[3], O_RDWR);
        int err = 0;
        Ext4Vol* b = fdb >= 0 ? vol_mount_fd(fdb, E4V_KURONO_OWNED | E4V_JOURNAL, &err) : nullptr;
        expect(b != nullptr, "Ext4Vol::Mount (journal on)", err);
        if (b) {
            phase_renover(b, argc > 4 ? atoi(argv[4]) : 200, argc > 5 ? atoi(argv[5]) : 30);
            expect(b->Unmount(true) == 0, "unmount the pool volume", 0);
        }
        if (fdb >= 0) close(fdb);
    }
    if ((!strcmp(mode, "pcworkv") || !strcmp(mode, "pcverifyv")) && argc > 3) {
        int fdb = open(argv[3], O_RDWR);
        int err = 0;
        Ext4Vol* b = fdb >= 0 ? vol_mount_fd(fdb, E4V_KURONO_OWNED | E4V_JOURNAL, &err) : nullptr;
        expect(b != nullptr, "Ext4Vol::Mount (journal on)", err);
        if (b) {
            if (!strcmp(mode, "pcworkv")) phase_pcwork(b, argv[3], argc > 4 ? atoi(argv[4]) : 0, 24);
            else phase_pcverify(b, argv[3]);
            expect(b->Unmount(true) == 0, "unmount the pool volume", 0);
        }
        if (fdb >= 0) close(fdb);
    }

    Ext4::Unmount();
    close(g_fd);
    if (g_tear > 0) fprintf(stderr, "tear: %u torn dirent-block writes injected\n", g_tear_count);
    printf(g_fail ? "EXT4HOST: FAIL %d\n" : "EXT4HOST: PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
