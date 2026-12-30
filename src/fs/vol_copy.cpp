#include "vol_copy.h"
#include "../kernel/heap.h"
#include "../linux/ext4.h"

namespace {

const uint32_t CHUNK = 256 * 1024;
const int PATH_CAP = 4096, LIST_N = 48, LINKS_MAX = 2048, DEPTH_MAX = 200;

struct HardLink { uint32_t ino; char* path; };

struct Ctx {
    Ext4Vol* a;
    Ext4Vol* b;
    VolCopy::Stats* st;
    uint8_t* x;
    uint8_t* y;
    HardLink* links;
    int nlinks;
    bool compare;
};

bool bad(Ctx* c, const char* path) {
    if (!c->st->bad[0]) {
        int i = 0;
        for (; path[i] && i < (int)sizeof(c->st->bad) - 1; i++) c->st->bad[i] = path[i];
        c->st->bad[i] = 0;
    }
    return false;
}
uint64_t size_of(const Ext4Inode& n) { return ((uint64_t)n.i_size_high << 32) | n.i_size_lo; }
int64_t uid_of(const Ext4Inode& n) { return n.i_uid | ((int64_t)(n.i_osd2[4] | (n.i_osd2[5] << 8)) << 16); }
int64_t gid_of(const Ext4Inode& n) { return n.i_gid | ((int64_t)(n.i_osd2[6] | (n.i_osd2[7] << 8)) << 16); }
bool dots(const char* s) { return s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2])); }
bool all_zero(const uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; i++) if (p[i]) return false; return true; }

bool read_all(Ext4Vol* v, int fd, uint64_t off, uint8_t* p, uint32_t len) {
    while (len) {
        const int k = v->PReadFd(fd, off, p, len);
        if (k <= 0) return false;
        off += (uint32_t)k; p += k; len -= (uint32_t)k;
    }
    return true;
}
bool write_all(Ext4Vol* v, int fd, uint64_t off, const uint8_t* p, uint32_t len) {
    while (len) {
        const int k = v->WriteFd(fd, 0, false, off, p, len);
        if (k <= 0) return false;
        off += (uint32_t)k; p += k; len -= (uint32_t)k;
    }
    return true;
}

bool file_bytes(Ctx* c, const char* path, uint64_t size) {
    const int ra = c->a->Open(path, 1);
    const int rb = ra < 0 ? -1 : c->b->Open(path, c->compare ? 1 : 2);
    bool ok = ra >= 0 && rb >= 0;
    for (uint64_t off = 0; ok && off < size; ) {
        const uint32_t n = size - off > CHUNK ? CHUNK : (uint32_t)(size - off);
        ok = read_all(c->a, ra, off, c->x, n);
        if (ok && c->compare) ok = read_all(c->b, rb, off, c->y, n) && memcmp(c->x, c->y, n) == 0;
        else if (ok && !all_zero(c->x, n)) ok = write_all(c->b, rb, off, c->x, n);
        off += n;
    }
    if (rb >= 0) c->b->Close(rb);
    if (ra >= 0) c->a->Close(ra);
    if (ok && !c->compare) ok = c->b->FileSize(path) == (int64_t)size || c->b->Truncate(path, size) == 0;
    return ok;
}

// the path a file with several names was first copied under, or null
const char* first_name(Ctx* c, uint32_t ino, const char* path, bool* full) {
    for (int i = 0; i < c->nlinks; i++) if (c->links[i].ino == ino) return c->links[i].path;
    *full = c->nlinks >= LINKS_MAX;
    if (*full) return nullptr;
    int n = 0; while (path[n]) n++;
    char* p = (char*)KernelHeap::Alloc((uint64_t)n + 1);
    if (!p) { *full = true; return nullptr; }
    memcpy(p, path, (size_t)n + 1);
    c->links[c->nlinks].ino = ino;
    c->links[c->nlinks++].path = p;
    return nullptr;
}

bool same_meta(Ctx* c, const char* path, const Ext4Inode& n, bool dir) {
    Ext4Inode m;
    if (c->b->Stat(path, &m) != 0) return false;
    return m.i_mode == n.i_mode && uid_of(m) == uid_of(n) && gid_of(m) == gid_of(n) && m.i_mtime == n.i_mtime &&
           (dir || (size_of(m) == size_of(n) && m.i_links_count == n.i_links_count));
}

bool walk(Ctx* c, const char* dir, int depth);

bool one(Ctx* c, const char* path, uint32_t ino, int depth) {
    Ext4Inode n;
    if (c->a->Stat(path, &n) != 0) return bad(c, path);
    const uint32_t kind = n.i_mode & 0xF000u;
    bool ok = false;
    if (kind == 0x4000u) {
        if (!c->compare && !c->b->IsDir(path) && c->b->Mkdir(path, 0755) != 0) return bad(c, path);
        if (!walk(c, path, depth + 1)) return bad(c, path);
        c->st->dirs++; c->st->nodes++;
        ok = true;
    } else if (kind == 0xA000u) {
        char* t = (char*)KernelHeap::Alloc(2 * PATH_CAP);
        if (!t) return bad(c, path);
        const int k = c->a->ReadLink(path, t, PATH_CAP - 1);
        if (k >= 0) {
            t[k] = 0;
            if (c->compare) {
                const int m = c->b->ReadLink(path, t + PATH_CAP, PATH_CAP - 1);
                ok = m == k && memcmp(t, t + PATH_CAP, (size_t)k) == 0;
            } else ok = c->b->Symlink(t, path) == 0;
        }
        KernelHeap::Free(t);
        c->st->links++; c->st->nodes++;
    } else if (kind == 0x8000u) {
        bool full = false;
        const char* had = !c->compare && n.i_links_count > 1 ? first_name(c, ino, path, &full) : nullptr;
        if (full) return bad(c, path);
        if (had) ok = c->b->Link(had, path) == 0;
        else {
            ok = (c->compare || c->b->CreateFile(path, 0600) == 0) && file_bytes(c, path, size_of(n));
            c->st->bytes += size_of(n); c->st->nodes++;
        }
        c->st->files++;
    } else {
        c->st->skipped++; c->st->nodes++;
        return true;
    }
    if (!ok) return bad(c, path);
    if (c->compare) return same_meta(c, path, n, kind == 0x4000u) || bad(c, path);
    // a folder last: what was put into it moved its time
    return c->b->SetMeta(path, n.i_mode & 07777, uid_of(n), gid_of(n), n.i_atime, n.i_mtime) == 0 || bad(c, path);
}

bool walk(Ctx* c, const char* dir, int depth) {
    if (depth > DEPTH_MAX) return bad(c, dir);
    Ext4DirInfo* e = (Ext4DirInfo*)KernelHeap::Alloc(sizeof(Ext4DirInfo) * LIST_N + PATH_CAP);
    if (!e) return bad(c, dir);
    char* path = (char*)(e + LIST_N);
    int base = 0;
    while (dir[base]) { path[base] = dir[base]; base++; }
    if (path[base - 1] != '/') path[base++] = '/';
    bool ok = true;
    for (uint32_t at = 0; ok; ) {
        const int n = c->a->ListDir(dir, e, LIST_N, at);
        if (n < 0) { ok = bad(c, dir); break; }
        for (int i = 0; ok && i < n; i++) {
            const char* nm = e[i].name;
            if (dots(nm)) continue;
            int p = base, k = 0;
            while (nm[k] && p < PATH_CAP - 1) path[p++] = nm[k++];
            path[p] = 0;
            ok = nm[k] ? bad(c, path) : one(c, path, e[i].inode, depth);
        }
        if (n < LIST_N) break;
        at = EXT4_LIST_AT | e[n - 1].place;   // a place, not a count
    }
    KernelHeap::Free(e);
    return ok;
}

bool run(Ext4Vol* a, Ext4Vol* b, VolCopy::Stats* st, bool compare) {
    memset(st, 0, sizeof(*st));
    Ctx c = { a, b, st, nullptr, nullptr, nullptr, 0, compare };
    c.x = (uint8_t*)KernelHeap::Alloc(CHUNK);
    c.y = (uint8_t*)KernelHeap::Alloc(CHUNK);
    c.links = (HardLink*)KernelHeap::Alloc(sizeof(HardLink) * LINKS_MAX);
    const bool ok = a && b && c.x && c.y && c.links && walk(&c, "/", 0);
    for (int i = 0; i < c.nlinks; i++) KernelHeap::Free(c.links[i].path);
    if (c.links) KernelHeap::Free(c.links);
    if (c.y) KernelHeap::Free(c.y);
    if (c.x) KernelHeap::Free(c.x);
    return ok;
}

}

bool VolCopy::Copy(Ext4Vol* from, Ext4Vol* to, Stats* st) { return run(from, to, st, false); }
bool VolCopy::Same(Ext4Vol* from, Ext4Vol* to, Stats* st) { return run(from, to, st, true); }
