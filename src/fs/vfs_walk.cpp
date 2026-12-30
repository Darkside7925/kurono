//  kurono os - mount-aware directory walker.  See vfs_walk.h.
#include "vfs_walk.h"
#include "../kernel/heap.h"
#include "pathbuf.h"

namespace VfsWalk {

void JoinPath(char* out, int cap, const char* dir, const char* name) {
    if (cap <= 0) return;
    int p = 0;
    while (dir && dir[p] && p < cap - 1) { out[p] = dir[p]; p++; }
    if (p > 0 && out[p - 1] != '/' && p < cap - 1) out[p++] = '/';
    int i = 0;
    while (name && name[i] && p < cap - 1) out[p++] = name[i++];
    out[p] = 0;
    // too long: no path at all is better than the cut one, which may be another file
    if (name && name[i]) { const char* no = "/proc/.path-too-long"; for (p = 0; no[p] && p < cap - 1; p++) out[p] = no[p]; out[p] = 0; }
}

const char* BaseName(const char* path) {
    if (!path) return "";
    const char* b = path;
    for (const char* p = path; *p; p++) if (*p == '/') b = p + 1;
    return b;
}

bool OnMount(const char* path) {
    KVFSStatInfo si;
    return KVFS::StatInfo(path, &si, false) == KVFS_OK && si.dev != 1;
}

bool PatternMatch(const char* pat, const char* s) {
    const char* p = pat;
    const char* q = s;
    const char* star_p = nullptr;
    const char* star_s = nullptr;
    while (*q) {
        if (*p == '?') { p++; q++; }
        else if (*p == '*') { star_p = ++p; star_s = q; }
        else if (*p == *q) { p++; q++; }
        else if (star_p) { p = star_p; q = ++star_s; }
        else return false;
    }
    while (*p == '*') p++;
    return *p == 0;
}

//  depth-first traversal.  One ListNode page per loop; on a directory with many
//  entries the `start` cursor advances page by page, so no fixed-size child
//  array is needed.
struct WalkCtx {
    uint32_t flags;
    VisitFn  cb;
    void*    ctx;
    int      err;
};

static bool walk_dir(const char* dir, int depth, WalkCtx& w) {
    if (depth > 64) return true;   // bounded: never blow the kernel stack
    int start = 0;
    for (;;) {
        KVFSEntry ent[4];   // recursive: keep the stack small
        int next = 0;
        int got = KVFS::ListNode(dir, start, ent, 4, &next, nullptr, nullptr);
        if (got < 0) { w.err = got; return false; }
        if (got == 0) break;
        for (int i = 0; i < got; i++) {
            PathBuf cp;
            if (!cp.ok()) { w.err = KVFS_ERR_NO_MEM; return false; }
            JoinPath(cp, KVFS_MAX_PATH, dir, ent[i].name);
            if (!w.cb(w.ctx, cp, ent[i], depth + 1)) return false;
            bool d = (ent[i].type == KVFS_DIR || ent[i].type == KVFS_MOUNTPOINT);
            if (!d) continue;
            if ((w.flags & WALK_STAY_MOUNT) && ent[i].type == KVFS_MOUNTPOINT) continue;
            if (!walk_dir(cp, depth + 1, w)) return false;
        }
        if (next <= start) break;
        start = next;
    }
    return true;
}

int Walk(const char* root, uint32_t flags, VisitFn cb, void* ctx) {
    if (!cb || !root) return 0;
    WalkCtx w{flags, cb, ctx, 0};
    walk_dir(root, 0, w);
    return w.err;
}

//  recursive delete.  Each pass lists the first page and removes it from the
//  END, so the earlier indices stay valid and the next pass simply re-lists the
//  now-shorter directory: O(n) over the whole tree, no index churn.
static int rm_dir(const char* path, int depth) {
    if (depth > 64) return KVFS_ERR_INVALID;
    for (;;) {
        KVFSEntry ent[4];   // recursive: keep the stack small
        int next = 0;
        int got = KVFS::ListNode(path, 0, ent, 4, &next, nullptr, nullptr);
        if (got < 0) return got;
        if (got == 0) break;
        bool any = false;
        for (int i = got - 1; i >= 0; i--) {
            PathBuf cp;
            if (!cp.ok()) return KVFS_ERR_NO_MEM;
            JoinPath(cp, KVFS_MAX_PATH, path, ent[i].name);
            bool d = (ent[i].type == KVFS_DIR || ent[i].type == KVFS_MOUNTPOINT);
            int r = d ? rm_dir(cp, depth + 1) : KVFS::Unlink(cp);
            if (r != KVFS_OK && r != KVFS_ERR_NOT_FOUND) return r;
            if (r == KVFS_OK) any = true;
        }
        if (!any) return KVFS_ERR_NOT_FOUND;   // listed but not there: the same page would come back for ever
    }
    return KVFS::Rmdir(path);
}

int RmTree(const char* path) {
    // a link goes, never what it points at
    KVFSStatInfo ln;
    int sr = KVFS::StatInfo(path, &ln, true);
    if (sr != KVFS_OK) return sr;
    if (ln.type == KVFS_SYMLINK) return KVFS::Unlink(path);   // in ram too: the folder behind it was deleted
    if (!OnMount(path)) return KVFS::RmTree(path);
    // never delete a mount root: its volume-relative path is "/", and wiping it
    // would empty the whole volume.  A caller removes things INSIDE a mount.
    if (KVFS::IsMountPoint(path)) return KVFS_ERR_PERM;
    return rm_dir(path, 0);
}

struct DuCtx { uint64_t total; };

static bool du_cb(void* c, const char* p, const KVFSEntry& ent, int) {
    if (ent.type == KVFS_FILE) {
        KVFSStatInfo si;
        if (KVFS::StatInfo(p, &si, true) == KVFS_OK) ((DuCtx*)c)->total += si.size;
    }
    return true;
}

uint32_t DiskUsage(const char* path) {
    KVFSStatInfo si;
    if (KVFS::StatInfo(path, &si, false) != KVFS_OK) return 0;
    if (si.dev == 1) return KVFS::DiskUsage(path);
    if (si.type == KVFS_FILE) return (uint32_t)si.size;
    DuCtx c{0};
    Walk(path, 0, du_cb, &c);
    return (uint32_t)c.total;
}

struct FindCtx {
    const char* pat;
    char (*names)[KVFS_MAX_NAME];
    int max;
    int n;
};

static bool find_cb(void* v, const char* p, const KVFSEntry& ent, int) {
    FindCtx* c = (FindCtx*)v;
    if (PatternMatch(c->pat, ent.name) && c->n < c->max) {
        int k = 0;
        while (ent.name[k] && k < KVFS_MAX_NAME - 1) { c->names[c->n][k] = ent.name[k]; k++; }
        c->names[c->n][k] = 0;
        c->n++;
    }
    return c->n < c->max;
}

int Find(const char* path, const char* pattern, char names[][KVFS_MAX_NAME], int max) {
    if (!names || max <= 0 || !KVFS::Exists(path)) return 0;
    if (!OnMount(path)) {
        KVFSNode* results[32];
        int cap = max < 32 ? max : 32;
        int n = KVFS::Find(path, pattern, results, cap);
        for (int i = 0; i < n; i++) {
            const char* nm = results[i] ? results[i]->name : "";
            int k = 0;
            while (nm[k] && k < KVFS_MAX_NAME - 1) { names[i][k] = nm[k]; k++; }
            names[i][k] = 0;
        }
        return n;
    }
    FindCtx c{pattern, names, max, 0};
    Walk(path, 0, find_cb, &c);
    return c.n;
}

int Grep(const char* path, const char* pattern, char* output, int max_output) {
    if (!output || max_output <= 0) return 0;
    output[0] = 0;
    KVFSStatInfo si;
    if (KVFS::StatInfo(path, &si, false) != KVFS_OK) return 0;
    if (si.dev == 1) return KVFS::Grep(path, pattern, output, max_output);
    if (si.type != KVFS_FILE) return 0;

    uint32_t cap = (si.size > KVFS_MAX_CONTENT) ? (uint32_t)KVFS_MAX_CONTENT : (uint32_t)si.size;
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc(cap + 1);
    if (!buf) return 0;
    int clen = KVFS::ReadFile(path, buf, cap + 1);
    if (clen < 0) { KernelHeap::Free(buf); return 0; }

    int plen = 0; while (pattern[plen]) plen++;
    int out_pos = 0, line_num = 1, line_start = 0;
    for (int i = 0; i <= clen; i++) {
        if (i == clen || buf[i] == '\n') {
            bool found = false;
            for (int j = line_start; j <= i - plen; j++) {
                bool match = true;
                for (int k = 0; k < plen; k++) {
                    if (buf[j + k] != (uint8_t)pattern[k]) { match = false; break; }
                }
                if (match) { found = true; break; }
            }
            if (found && out_pos < max_output - 64) {
                char num[12]; int nd = 0, ln = line_num;
                char tmp[12]; int ti = 0;
                if (ln == 0) tmp[ti++] = '0';
                while (ln > 0) { tmp[ti++] = (char)('0' + (ln % 10)); ln /= 10; }
                while (ti > 0) num[nd++] = tmp[--ti];
                num[nd] = 0;
                for (int k = 0; num[k] && out_pos < max_output - 2; k++) output[out_pos++] = num[k];
                output[out_pos++] = ':';
                output[out_pos++] = ' ';
                for (int k = line_start; k < i && out_pos < max_output - 2; k++) output[out_pos++] = (char)buf[k];
                output[out_pos++] = '\n';
            }
            line_num++;
            line_start = i + 1;
        }
    }
    if (out_pos < max_output) output[out_pos] = 0;
    else output[max_output - 1] = 0;
    KernelHeap::Free(buf);
    return out_pos;
}

}  // namespace VfsWalk
