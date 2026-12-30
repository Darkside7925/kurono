// kfs_edit_fuzz: random edits through KFSNext on an image in memory, with the power cut at a random block
// write of most saves, where the disk kept any part of what was not flushed yet; after each cut the volume must mount as exactly the old or the new tree.
#include "../../src/fs/kfs.h"
#include "../../src/kernel/heap.h"
#include "../../src/kernel/pmm.h"
#include "../../src/drivers/serial.h"
extern "C" { int printf(const char*, ...); void* malloc(unsigned long); void free(void*); void exit(int); int atoi(const char*); void* calloc(unsigned long, unsigned long); int memcmp(const void*, const void*, unsigned long); void* memcpy(void*, const void*, unsigned long); }
void* KernelHeap::Alloc(size_t n) { return malloc(n); }
void KernelHeap::Free(void* p) { free(p); }
void* PMM::AllocBytes(size_t n) { return calloc(1, n + 4096); }
void PMM::FreeBytes(void* p, size_t) { free(p); }
void SerialLogger::Log(const char* s) { printf("%s", s); }
void SerialLogger::LogDec(int v) { printf("%d", v); }

static uint64_t rs = 1;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return n ? (uint32_t)((rs >> 11) % n) : 0; }
static const uint32_t BLOCKS = 6000;
static uint8_t *disk, *image;          // what the kernel sees / what survives a cut
static uint32_t cut_at = 0, writes = 0;  // stop storing after this many block writes, 0: never
static uint8_t* mark;                  // blocks of the snapshot in use: a write to one before the commit is an error
static bool guard = false;
static uint32_t pend[70000]; static uint8_t* pdat; static uint32_t npend = 0;   // written, not flushed: a cut keeps any part of it
static int bad = 0;
static bool rd(uint64_t b, uint32_t n, void* buf, void*) { if (b + n > BLOCKS) { bad++; printf("read past end\n"); return false; } memcpy(buf, disk + b * 4096, (uint64_t)n * 4096); return true; }
static bool wr(uint64_t b, uint32_t n, const void* buf, void*) {
    if (b + n > BLOCKS) { bad++; printf("write past end %llu+%u\n", (unsigned long long)b, n); return false; }
    for (uint32_t i = 0; i < n; i++) {
        if (guard && b + i != 0 && mark[b + i]) { bad++; printf("WROTE over block %llu of the old snapshot\n", (unsigned long long)(b + i)); guard = false; }
        memcpy(disk + (b + i) * 4096, (const uint8_t*)buf + i * 4096ull, 4096);
        writes++;
        if (!cut_at || writes < cut_at) { pend[npend] = (uint32_t)(b + i); memcpy(pdat + npend * 4096ull, (const uint8_t*)buf + i * 4096ull, 4096); npend++; }
    }
    return true;
}
// the model: files and folders with parent links
struct M { int type, parent; char name[260]; uint32_t len; uint8_t* data; uint32_t ino; bool live; };
static const int MAXM = 400;
static M m[MAXM], old_m[MAXM];
static bool late = false; static int flushes = 0;   // late: the power goes after the superblock was sent, before its flush
static bool flush() { if (++flushes == 2 && late) return true; if (cut_at && writes >= cut_at) return true; for (uint32_t i = 0; i < npend; i++) memcpy(image + pend[i] * 4096ull, pdat + i * 4096ull, 4096); npend = 0; return true; }
static void cut() { for (uint32_t i = 0; i < npend; i++) if (rnd(2)) memcpy(image + pend[i] * 4096ull, pdat + i * 4096ull, 4096); npend = 0; }
static void copy_model(M* to, const M* from) { for (int i = 0; i < MAXM; i++) { if (to[i].data) free(to[i].data); to[i] = from[i]; if (from[i].data) { to[i].data = (uint8_t*)malloc(from[i].len + 1); memcpy(to[i].data, from[i].data, from[i].len); } } }
static int64_t src(void* c, uint64_t off, void* buf, uint32_t len) { M* f = (M*)c; if (off >= f->len) return 0; if (len > f->len - off) len = (uint32_t)(f->len - off); if (len > 262144) len = 262144; memcpy(buf, f->data + off, len); return len; }
static void newname(char* n) { int l = rnd(8) ? 3 + rnd(12) : 50 + rnd(200); for (int i = 0; i < l; i++) n[i] = (char)('a' + rnd(26)); n[l] = 0; }
static bool write_dir(int d) {
    static KFSItem it[MAXM]; int n = 0;
    for (int i = 1; i < MAXM; i++) if (m[i].live && m[i].parent == d) { it[n].ino = m[i].ino; it[n].type = (uint32_t)m[i].type; memcpy(it[n].name, m[i].name, 256); n++; }
    return KFSNext::WriteDir(m[d].ino, it, n);
}
static void die(const char* why, int round) { printf("FAIL round %d: %s\n", round, why); exit(1); }
template <class K> static int compare(const M* t, const uint8_t* bits_out) {
    int errs = 0; (void)bits_out;
    for (int i = 0; i < MAXM; i++) {
        if (!t[i].live) continue;
        KFSInode n;
        if (!K::Node(t[i].ino, &n) || (int)n.type != t[i].type) { printf(" node %d ino %u missing\n", i, t[i].ino); errs++; continue; }
        if (t[i].type == KFS_DIR) {
            int c = 0, want = 0; KFSItem* it = K::ReadDir(t[i].ino, &c);
            for (int k = 1; k < MAXM; k++) if (t[k].live && t[k].parent == i) {
                want++; bool f = false;
                for (int j = 0; j < c; j++) if (it[j].ino == t[k].ino) { int x = 0; while (it[j].name[x] && it[j].name[x] == t[k].name[x]) x++; f = it[j].name[x] == t[k].name[x]; }
                if (!f) { printf(" name of %d missing\n", k); errs++; }
            }
            if (c != want) { printf(" dir %d has %d, want %d\n", i, c, want); errs++; }
            if (it) free(it);
        } else {
            uint8_t* b = (uint8_t*)malloc(t[i].len + 1);
            int64_t g = t[i].len ? K::ReadNodeAt(t[i].ino, n.serial, 0, b, t[i].len) : 0;
            if (n.size != t[i].len || g != (int64_t)t[i].len || memcmp(b, t[i].data, t[i].len)) { printf(" file %d differs size %u/%llu got %lld\n", i, t[i].len, (unsigned long long)n.size, (long long)g); errs++; }
            free(b);
        }
    }
    return errs;
}
// every block has at most one owner, the owned ones are exactly the ones marked used
static int audit() {
    int errs = 0; static uint8_t own[BLOCKS]; for (uint32_t i = 0; i < BLOCKS; i++) own[i] = 0;
    const KFSSuper* sb = KFS::Super(); const uint8_t* bm = KFS::Bitmap(nullptr);
    auto take = [&](uint32_t s, uint32_t l) { for (uint32_t b = s; b < s + l; b++) { if (b >= BLOCKS || own[b]) errs++; else own[b] = 1; } };
    take(0, 1); take(sb->bitmap_start, sb->bitmap_blocks); take(sb->inode_start, sb->inode_blocks);
    for (uint32_t i = 1; i < sb->inode_count; i++) {
        KFSInode n; if (!KFS::Node(i, &n) || (n.flags & KFS_FLAG_INLINE)) continue;
        for (uint32_t k = 0; k < n.ext_count && k < KFS_INLINE_EXTENTS; k++) take(n.extent[k].start, n.extent[k].len);
        for (uint32_t c = n.ext_count > KFS_INLINE_EXTENTS ? n.ext_overflow : 0; c; ) { take(c, 1); KFSExtOverflow* o = (KFSExtOverflow*)(disk + c * 4096ull); for (uint32_t k = 0; k < o->count; k++) take(o->ext[k].start, o->ext[k].len); c = o->next; }
    }
    uint32_t used = 0;
    for (uint32_t b = 0; b < BLOCKS; b++) { bool u = (bm[b >> 3] >> (b & 7)) & 1; used += u; if (u != (own[b] != 0)) { if (errs < 5) printf(" block %u bitmap %d owner %d\n", b, u, own[b]); errs++; } }
    if (sb->free_blocks != BLOCKS - used) { printf(" free count %u, really %u\n", sb->free_blocks, BLOCKS - used); errs++; }
    return errs;
}
int main(int argc, char** argv) {
    rs = argc > 1 ? (uint64_t)atoi(argv[1]) * 7919 + 1 : 1; int rounds = argc > 2 ? atoi(argv[2]) : 300;
    disk = (uint8_t*)calloc(BLOCKS, 4096); image = (uint8_t*)calloc(BLOCKS, 4096); mark = (uint8_t*)calloc(BLOCKS, 1); pdat = (uint8_t*)calloc(70000, 4096);
    KFS::SetBackend(rd, wr, nullptr); KFSNext::SetBackend(rd, wr, nullptr);
    m[0].live = true; m[0].type = KFS_DIR; m[0].parent = -1; m[0].ino = KFS_ROOT_INODE;
    int olds = 0, news = 0, full = 0, kept = 0; bool ever = false;
    for (int r = 0; r < rounds; r++) {
        bool have = KFS::IsMounted();
        if (have != ever) die("not mounted", r);
        copy_model(old_m, m);
        for (uint32_t b = 0; b < BLOCKS; b++) mark[b] = have && ((KFS::Bitmap(nullptr)[b >> 3] >> (b & 7)) & 1);
        guard = have; writes = 0; npend = 0; flushes = 0; late = !rnd(3); cut_at = !late && rnd(3) ? 1 + rnd(rnd(2) ? 60 : 1500) : 0;
        if (!KFSNext::BeginEdit(have ? KFS::Super() : nullptr, have ? KFS::Bitmap(nullptr) : nullptr, have ? KFS::InodeTable() : nullptr, BLOCKS)) { if (!KFSNext::OutOfSpace()) die("begin", r); }
        bool dirty[MAXM] = {}; bool ok = true; dirty[0] = r == 0;
        int ops = 1 + rnd(25);
        for (int o = 0; o < ops && ok; o++) {
            int k = rnd(10);
            if (k < 4) {   // new
                int i = 1; while (i < MAXM && m[i].live) i++; if (i == MAXM) continue;
                int d = rnd(MAXM); while (!m[d].live || m[d].type != KFS_DIR) d = rnd(MAXM);
                if (m[i].data) free(m[i].data); m[i] = M(); m[i].type = rnd(4) ? KFS_FILE : KFS_DIR; m[i].parent = d; newname(m[i].name);
                m[i].ino = KFSNext::NewNode((uint32_t)m[i].type); if (!m[i].ino) die("newnode", r);
                if (m[i].type == KFS_FILE) {
                    m[i].len = rnd(3) ? rnd(6000) : rnd(1500000); m[i].data = (uint8_t*)malloc(m[i].len + 1); for (uint32_t b = 0; b < m[i].len; b++) m[i].data[b] = (uint8_t)rnd(256);
                    int p = KFSNext::PutFile(m[i].ino, m[i].len, src, &m[i]);
                    if (p == -2) { full++; KFSNext::FreeNode(m[i].ino); free(m[i].data); m[i] = M(); continue; }
                    if (p < 0) die("putfile", r);
                }
                m[i].live = true; dirty[d] = true;
            } else if (k < 8) {   // change a file: some bytes, longer, shorter
                int i = 1 + rnd(MAXM - 1); if (!m[i].live || m[i].type != KFS_FILE) continue;
                uint32_t nl = rnd(2) ? m[i].len : rnd(4) ? m[i].len + rnd(70000) : rnd(m[i].len + 1);
                uint8_t* nd = (uint8_t*)malloc(nl + 1); for (uint32_t b = 0; b < nl; b++) nd[b] = b < m[i].len ? m[i].data[b] : (uint8_t)rnd(256);
                for (int c = rnd(4); c > 0 && nl; c--) nd[rnd(nl)] ^= 1;
                uint8_t* od = m[i].data; uint32_t ol = m[i].len; m[i].data = nd; m[i].len = nl;
                int p = KFSNext::PutFile(m[i].ino, nl, src, &m[i]);
                if (p == -2) { full++; free(nd); m[i].data = od; m[i].len = ol; continue; }
                if (p < 0) die("change", r);
                if (p == 0) kept++;
                free(od);
            } else if (k == 8) {   // rename / move, not into itself
                int i = 1 + rnd(MAXM - 1), d = rnd(MAXM); if (!m[i].live || !m[d].live || m[d].type != KFS_DIR) continue;
                bool in = false; for (int a = d; a >= 0; a = m[a].parent) if (a == i) in = true;
                if (in) continue;
                dirty[m[i].parent] = dirty[d] = true; m[i].parent = d; if (rnd(2)) newname(m[i].name);
            } else {   // delete, folders with everything below
                int i = 1 + rnd(MAXM - 1); if (!m[i].live || (m[i].type == KFS_DIR && rnd(3))) continue;
                dirty[m[i].parent] = true;
                bool more = true; m[i].live = false; KFSNext::FreeNode(m[i].ino);
                while (more) { more = false; for (int c = 1; c < MAXM; c++) if (m[c].live && !m[m[c].parent].live) { m[c].live = false; KFSNext::FreeNode(m[c].ino); more = true; } }
            }
        }
        for (int d = 0; d < MAXM && ok; d++) if (dirty[d] && m[d].live && m[d].type == KFS_DIR && !write_dir(d)) { if (!KFSNext::OutOfSpace()) die("writedir", r); ok = false; }
        bool did = ok && KFSNext::CommitSnapshot([]() { guard = false; return flush(); });
        if (did) { ever = true;
            KFSSuper sb; uint8_t *bm, *in; uint32_t bb, ib; KFSNext::Detach(&sb, &bm, &bb, &in, &ib); KFS::Adopt(sb, bm, bb, in, ib);
            if (int e = compare<KFS>(m, nullptr)) { printf("%d errors\n", e); die("the new tree as handed over", r); }
            if (int e = audit()) { printf("%d errors\n", e); die("block owners", r); }
        } else { KFSNext::Unmount(); copy_model(m, old_m); full++; }
        if ((cut_at && writes >= cut_at) || (late && did)) {   // the power went: read what the disk really has
            cut(); memcpy(disk, image, (uint64_t)BLOCKS * 4096);
            KFS::Unmount();
            if (!KFS::Mount()) { if (have) die("does not mount after a cut", r); ever = false; for (int i = 1; i < MAXM; i++) m[i].live = false; continue; }
            bool isnew = did && KFS::Generation() == KFS::Super()->checkpoint_gen && compare<KFS>(m, nullptr) == 0;
            if (isnew) news++;
            else { if (compare<KFS>(old_m, nullptr)) die("neither the old nor the new tree", r); copy_model(m, old_m); olds++; }
            if (audit()) die("block owners after a cut", r);
        } else {
            memcpy(image, disk, (uint64_t)BLOCKS * 4096);
            if (!(r % 7)) { KFS::Unmount(); if (!KFS::Mount()) die("remount", r); if (compare<KFS>(m, nullptr)) die("after a remount", r); }
        }
        if (bad) die("bad write", r);
    }
    printf("ok: %d saves, cut to the old tree %d, to the new %d, no room %d, unchanged %d\n", rounds, olds, news, full, kept);
    return 0;
}
