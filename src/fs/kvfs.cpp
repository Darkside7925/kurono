#include "kvfs.h"
#include "../system/limits.h"
#include "fs_hooks.h"
#include "../linux/ls_inotify.h"
#include "mount_table.h"          // datafs mount table: forward mounted prefixes to the volume
#include "../drivers/serial.h"
#include "../drivers/disklog.h"   // root: lazy backing
#include "../kernel/time.h"
#include "../proc/kernel_locks.h"   // g_vfs_lock, SpinLockCpuGuard
#include "../kernel/pmm.h"          // ram top bounds the node-pointer sanity check
#include "../kernel/oom_guard.h" // what a big file buffer leaves free
#include "../kernel/taskmem.h"   // kurono.taskmem=1
#include "../drivers/timer.h"   // [kvfsgrow] timing
#include "../linux/ls_internal.h" // MmUserScope for the user bounce copies
#include "../system/kos.h"         // Kos::Cmdline for kurono.kvfs.smallcap
#include "../apps/denji_app.h"     // media playback use check

// file nodes and contents are shared filesystem data: with kurono.taskmem=1
// they are charged to the "File cache (KVFS)" bucket, not to whichever task
// happened to write the file (the shell restoring /apps held ~360 mb).
static void* kvfs_heap_alloc(size_t n) {
    TaskMem::AppScope s(TaskMem::APP_FILECACHE);
    return KernelHeap::Alloc(n);
}

// Mount-table forwarding helpers.  Every public KVFS path API calls
// these BEFORE taking g_vfs_lock: a mounted prefix goes to the volume (which
// takes its own ext4 locks), so g_vfs_lock is never held across ext4 I/O and
// the lock order stays vfs -> nothing, ext4 free-standing.

static int kstrlen(const char* s);
static bool kstreq(const char* a, const char* b);
static void kstrcpy(char* dst, const char* src, int max);
static void kmemcpy(void* dst, const void* src, uint32_t n);
static void kmemset(void* dst, uint8_t v, uint32_t n);

static int kvfs_e4_err(int r) {
    if (r == 0) return KVFS_OK;
    if (r == -1) return KVFS_ERR_PERM;
    switch (-r) {
        case 2:  return KVFS_ERR_NOT_FOUND;
        case 17: return KVFS_ERR_EXISTS;
        case 20: return KVFS_ERR_NOT_DIR;
        case 21: return KVFS_ERR_IS_DIR;
        case 28: return KVFS_ERR_FULL;
        case 13: case 1: return KVFS_ERR_PERM;
        case 39: return KVFS_ERR_NOT_EMPTY;
        case 22: return KVFS_ERR_INVALID;
        case 24: case 23: return KVFS_ERR_NO_FD;
        case 7: case 12: return KVFS_ERR_NO_MEM;
        default: return KVFS_ERR_PERM;
    }
}

// 1 = mounted (mp filled and pinned), 0 = KVFS path (norm holds the normalized
// path), negative = KVFS error.
static int kvfs_mount_lookup(const char* path, bool follow_final, KMountPath* mp) {
    if (!MountTable::Any() || !path) return 0;
    PathBuf norm;
    if (!norm.ok()) return KVFS_ERR_NO_MEM;
    if (!KVFS::Normalize(path, norm, norm.cap)) return KVFS_ERR_INVALID;
    if (!norm.p[0]) return 0;
    int r = MountTable::Resolve(path[0] == '/' ? path : norm.p, follow_final, mp);
    if (r < 0) return (r == -40) ? KVFS_ERR_INVALID : KVFS_ERR_NOT_FOUND;
    return mp->hit ? 1 : 0;
}

// the ram tree under a mounted directory is not the user's data. a walk that would
// go in there stops and counts itself, so the caller below can say it
static uint32_t g_ram_crossed = 0;   // under g_vfs_lock
// the kernel's own logs stay in ram: lines are written under the vfs, heap and ext4
// locks, a volume write from there would wait on itself
static bool kvfs_ram_kept(const KVFSNode* dir, const char* name) {
    return kstreq(name, "log") && kstreq(dir->name, "var") && dir->parent &&
           kstreq(dir->parent->name, "kurono") && dir->parent->parent && !dir->parent->parent->parent;
}
static bool kvfs_hidden(const KVFSNode* dir, const char* name) {
    if (dir->type != KVFS_MOUNTPOINT || kvfs_ram_kept(dir, name)) return false;
    g_ram_crossed++;
    return true;
}
// a ram-only call was given a path on a mounted volume: never a quiet "not found".
// one line per caller, the first 64 callers
static void kvfs_ram_only(const char* fn, const char* path, const void* from) {
    static const void* seen[64];
    static int n = 0;
    int have = __atomic_load_n(&n, __ATOMIC_ACQUIRE);
    for (int i = 0; i < have && i < 64; i++) if (seen[i] == from) return;
    int at = __atomic_fetch_add(&n, 1, __ATOMIC_ACQ_REL);
    if (at >= 64) return;
    seen[at] = from;
    SerialLogger::Log("[kvfs] RAM-ONLY ");
    SerialLogger::Log(fn);
    SerialLogger::Log(" on a mounted path: ");
    SerialLogger::Log(path ? path : "(null)");
    SerialLogger::Log(" from=");
    SerialLogger::LogHex64((uint64_t)(uintptr_t)from);
    SerialLogger::Log("\r\n");
}
// g_vfs_lock for one ram-only call; what it has to say comes after the lock is dropped
struct RamOnlyNote {
    const char* fn; const char* path; const void* from; bool bad;
    ~RamOnlyNote() { if (bad) kvfs_ram_only(fn, path, from); }
};
struct RamOnlyProbe {
    RamOnlyNote& n; uint32_t before;
    explicit RamOnlyProbe(RamOnlyNote& x) : n(x), before(g_ram_crossed) {}
    ~RamOnlyProbe() { if (g_ram_crossed != before) n.bad = true; }
};
struct RamOnlyGuard {
    RamOnlyNote note;
    SpinLockCpuGuard lock;
    RamOnlyProbe probe;   // goes first: it looks while the lock is still held
    RamOnlyGuard(const char* f, const char* p, const void* ra) : note{f, p, ra, false}, lock(g_vfs_lock), probe(note) {}
    bool on_mount(const KVFSNode* n) { if (n && n->type == KVFS_MOUNTPOINT) note.bad = true; return note.bad; }
};

static uint64_t kvfs_e4_size(const Ext4Inode& in) {
    return (uint64_t)in.i_size_lo | ((uint64_t)in.i_size_high << 32);
}

static KMountHit kvfs_md_hit(const KVFSFileDesc& d) {
    KMountHit h;
    h.vol = d.mount_vp;
    h.rest = d.mpath ? d.mpath : "";
    h.st_dev = d.mount_dev;
    h.flags = d.mount_flags;
    h.entry_id = d.mount_eid;
    return h;
}

static bool kvfs_e4_is_dir(const Ext4Inode& in) {
    return (in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
}

static int kv_media_err(int r);
static bool kv_media_dir_path(const char* path, char* full, int fcap, char* rel, int rcap, int* kind);

static void kvfs_vol_own(const KMountHit& h, const char* vpath);

// ensure every directory prefix of vpath (volume-relative, canonical) exists on
// the volume; the last component is treated as the file name.
static int kvfs_vol_ensure_dirs(const KMountHit& h, const char* vpath) {
    uint32_t l = 0; while (vpath[l]) l++;
    if (l >= KVFS_MAX_PATH) return KVFS_ERR_INVALID;
    PathBuf tmp;
    if (!tmp.ok() || !path_copy(tmp, tmp.cap, vpath)) return KVFS_ERR_NO_MEM;
    uint32_t last = 0;
    for (uint32_t i = l; i > 0; i--) if (tmp[i - 1] == '/') { last = i - 1; break; }
    if (last == 0) return KVFS_OK;
    PathBuf pref;
    if (!pref.ok()) return KVFS_ERR_NO_MEM;
    uint32_t i = 1;
    while (i < last) {
        while (i < last && tmp[i] == '/') i++;
        if (i >= last) break;
        while (i < last && tmp[i] != '/') i++;
        for (uint32_t k = 0; k <= i; k++) pref[k] = tmp[k];
        pref[i] = 0;
        if (pref[0] == '/' && pref[1] == 0) continue;
        if (MountTable::VolIsDir(h, pref)) continue;
        int r = MountTable::VolMkdir(h, pref, 0755);
        if (r != 0 && r != -17) {
            if (!MountTable::VolIsDir(h, pref)) return kvfs_e4_err(r);
        }
        if (r == 0) kvfs_vol_own(h, pref);
    }
    return KVFS_OK;
}

// what the kernel makes in a user's directory belongs to that user
static void kvfs_vol_own(const KMountHit& h, const char* vpath) {
    PathBuf par;
    if (!par.ok() || !path_copy(par, par.cap, vpath)) return;
    int l = kstrlen(par);
    while (l > 1 && par[l - 1] != '/') l--;
    if (l > 1) l--;
    par[l] = 0;
    Ext4Inode in;
    if (MountTable::VolStat(h, par, &in) != 0 || (!in.i_uid && !in.i_gid)) return;
    MountTable::VolSetMeta(h, vpath, -1, in.i_uid, in.i_gid, -1, -1);
}

// bounce-safe positional read/write on an open volume fd.
static int kvfs_vol_pread_k(const KMountHit& h, int fd, uint32_t gen,
                            uint64_t off, void* buf, uint32_t len) {
    if (len == 0) return 0;
    if (!buf) return KVFS_ERR_INVALID;
    if (Ext4::DmaSafe(buf, len)) {
        int r = MountTable::VolPReadFd(h, fd, off, buf, len, gen);
        return r < 0 ? kvfs_e4_err(r) : r;
    }
    uint8_t* tmp = (uint8_t*)KernelHeap::Alloc(32768);
    if (!tmp) return KVFS_ERR_NO_MEM;
    uint32_t done = 0;
    int last = 0;
    while (done < len) {
        uint32_t n = len - done < 32768 ? len - done : 32768;
        int r = MountTable::VolPReadFd(h, fd, off + done, tmp, n, gen);
        if (r > 0) {
            { lsx::MmUserScope _um(KernelVMM::GetCurrentAddressSpace());
              kmemcpy((uint8_t*)buf + done, tmp, (uint32_t)r); }
            done += (uint32_t)r;
        }
        last = r;
        if (r <= 0 || (uint32_t)r < n) break;
    }
    KernelHeap::Free(tmp);
    if (done) return (int)done;
    return last < 0 ? kvfs_e4_err(last) : last;
}

// a writer's bytes into a kernel buffer. a program's address goes through the checked copy:
// kernel memory is present in the lower half too, and a missing page is an error, not a panic.
static bool kvfs_copy_in(void* dst, const void* src, uint32_t n, bool user) {
    if (user) return UAccess::CopyFromUser(dst, (uint64_t)(uintptr_t)src, n) == 0;
    lsx::MmUserScope _um(KernelVMM::GetCurrentAddressSpace());
    kmemcpy(dst, src, n);
    return true;
}

static int kvfs_vol_pwrite_k(const KMountHit& h, int fd, uint32_t gen, bool append,
                             uint64_t off, const void* buf, uint32_t len, bool user) {
    if (len == 0) return 0;
    if (!buf) return KVFS_ERR_INVALID;
    if (!user && Ext4::DmaSafe(buf, len)) {
        int r = MountTable::VolWriteFd(h, fd, gen, append, off, buf, len);
        return r < 0 ? kvfs_e4_err(r) : r;
    }
    uint8_t* tmp = (uint8_t*)KernelHeap::Alloc(32768);
    if (!tmp) return KVFS_ERR_NO_MEM;
    uint32_t done = 0;
    int last = 0;
    while (done < len) {
        uint32_t n = len - done < 32768 ? len - done : 32768;
        if (!kvfs_copy_in(tmp, (const uint8_t*)buf + done, n, user)) { last = KVFS_ERR_FAULT; break; }
        int r = MountTable::VolWriteFd(h, fd, gen, append, off + done, tmp, n);
        if (r > 0) done += (uint32_t)r;
        last = r;
        if (r <= 0 || (uint32_t)r < n) break;
    }
    KernelHeap::Free(tmp);
    if (done) return (int)done;
    if (last == KVFS_ERR_FAULT) return last;
    return last < 0 ? kvfs_e4_err(last) : last;
}

static int kvfs_vol_read_file_h(const KMountHit& h, const char* vpath, void* buf, uint32_t max_len) {
    Ext4Inode in;
    if (MountTable::VolStat(h, vpath, &in) != 0) return KVFS_ERR_NOT_FOUND;
    if (kvfs_e4_is_dir(in)) return KVFS_ERR_IS_DIR;
    uint64_t sz = kvfs_e4_size(in);
    uint32_t n = sz < (uint64_t)max_len ? (uint32_t)sz : max_len;
    if (n == 0 || !buf) return (int)n;
    int fd = MountTable::VolOpen(h, vpath, 1);
    if (fd < 0) return KVFS_ERR_NOT_FOUND;
    uint32_t gen = MountTable::VolHandleGen(h, fd);
    int r = kvfs_vol_pread_k(h, fd, gen, 0, buf, n);
    MountTable::VolCloseFd(h, fd, gen);
    return r < 0 ? r : r;
}

static int kvfs_vol_write_file_h(const KMountHit& h, const char* vpath, const void* data, uint32_t len) {
    int es = kvfs_vol_ensure_dirs(h, vpath);
    if (es != KVFS_OK) return es;
    Ext4Inode in;
    int fd = -1;
    if (MountTable::VolStat(h, vpath, &in) == 0) {
        if (kvfs_e4_is_dir(in)) return KVFS_ERR_IS_DIR;
        fd = MountTable::VolOpen(h, vpath, 3);
    } else {
        uint32_t ino = 0;
        int cr = MountTable::VolCreateFileAt(h, vpath, 0644, &ino);
        if (cr != 0 && cr != -17) return kvfs_e4_err(cr);
        if (cr == 0) kvfs_vol_own(h, vpath);
        fd = MountTable::VolOpen(h, vpath, 3);
    }
    if (fd < 0) return KVFS_ERR_NOT_FOUND;
    uint32_t gen = MountTable::VolHandleGen(h, fd);
    MountTable::VolTruncateFd(h, fd);   // O_TRUNC: whole-file write starts at size 0
    int r = len ? kvfs_vol_pwrite_k(h, fd, gen, false, 0, data, len, false) : 0;
    MountTable::VolCloseFd(h, fd, gen);
    if (r < 0) return r;
    return KVFS_OK;
}

static void kvfs_fill_statinfo_e4(const Ext4Inode& in, uint32_t ino, uint64_t dev,
                                  const KMountHit& h, const char* vpath, KVFSStatInfo* o) {
    o->ClearLink();
    o->ino = ino;
    o->mode = (uint32_t)(in.i_mode & 07777);
    uint32_t fmt = in.i_mode & EXT4_S_IFMT;
    if (fmt == EXT4_S_IFDIR) o->type = KVFS_DIR;
    else if (fmt == EXT4_S_IFLNK) o->type = KVFS_SYMLINK;
    else o->type = KVFS_FILE;
    o->nlink = in.i_links_count;
    o->uid = in.i_uid;
    o->gid = in.i_gid;
    o->size = kvfs_e4_size(in);
    o->blksize = MountTable::VolBlockSize(h);
    o->blocks = in.i_blocks_lo;
    o->atime = in.i_atime;
    o->mtime = in.i_mtime;
    o->ctime = in.i_ctime;
    o->dev = dev;
    if (o->type == KVFS_SYMLINK) {
        PathBuf lt;
        if (!lt.ok()) { o->ClearLink(); return; }
        int rl = MountTable::VolReadLink(h, vpath, lt, KVFS_MAX_PATH);
        if (rl >= 0) {
            if (rl > KVFS_MAX_PATH - 1) rl = KVFS_MAX_PATH - 1;
            lt[rl] = 0;
            o->SetLink(lt);
        } else o->ClearLink();
    }
}

// KVFSNode children
void KVFSNode::rebuild_hash() {
    if (!hash_table || hash_size == 0) return;
    for (int i = 0; i < hash_size; i++) hash_table[i] = -1;
    for (int i = 0; i < child_count; i++) {
        if (!children[i]) continue;
        uint32_t h = hash_name(children[i]->name) & (uint32_t)(hash_size - 1);
        for (int probe = 0; probe < hash_size; probe++) {
            int slot = (int)((h + (uint32_t)probe) & (uint32_t)(hash_size - 1));
            if (hash_table[slot] < 0) { hash_table[slot] = i; break; }
        }
    }
}

// the save round (KVFS::SaveRound). a change marks the node and the folders above it, up to
// the first one that is marked already, so a program that writes all the time pays for the
// walk once a round. every name of a hard linked file is marked. g_vfs_lock is held.
static uint32_t g_round = 1;
// the bytes of a file are others from here on
static uint64_t g_ver = 0;
static void new_ver(KVFSNode* n) {
    if (n->kept) { n->kept = false; lsx::pc_forget(n->ver); }
    n->ver = ++g_ver;
}
static void touch(KVFSNode* n) {
    if (!n) return;
    new_ver(n);
    n->chg = g_round;
    for (KVFSNode* p = n; p && p->sub != g_round; p = p->parent) p->sub = g_round;
    for (KVFSNode* a = n->link_next; a; a = a->link_next) {
        a->chg = g_round;
        for (KVFSNode* p = a; p && p->sub != g_round; p = p->parent) p->sub = g_round;
    }
}

bool KVFSNode::add_child(KVFSNode* c) {
    if (child_count >= KVFS_DIR_LIMIT) return false;
    if (child_count >= child_cap) {
        int ncap = child_cap ? child_cap * 2 : 8;
        if (ncap > KVFS_DIR_LIMIT) ncap = KVFS_DIR_LIMIT;
        KVFSNode** nc = (KVFSNode**)kvfs_heap_alloc(sizeof(KVFSNode*) * (size_t)ncap);
        if (!nc) return false;
        for (int i = 0; i < child_count; i++) nc[i] = children[i];
        for (int i = child_count; i < ncap; i++) nc[i] = nullptr;
        int nhs = 16;
        while (nhs < ncap * 2) nhs <<= 1;
        int32_t* nh = (int32_t*)kvfs_heap_alloc(sizeof(int32_t) * (size_t)nhs);
        if (!nh) { KernelHeap::Free(nc); return false; }
        if (children) KernelHeap::Free(children);
        if (hash_table) KernelHeap::Free(hash_table);
        children = nc; child_cap = ncap;
        hash_table = nh; hash_size = nhs;
        rebuild_hash();
    }
    c->parent = this;
    c->order = ++order_top;
    children[child_count] = c;
    uint32_t h = hash_name(c->name) & (uint32_t)(hash_size - 1);
    for (int probe = 0; probe < hash_size; probe++) {
        int slot = (int)((h + (uint32_t)probe) & (uint32_t)(hash_size - 1));
        if (hash_table[slot] < 0) { hash_table[slot] = child_count; break; }
    }
    child_count++;
    touch(this);
    return true;
}
void KVFSNode::changed() { touch(this); }

void KVFSNode::free_child_arrays() {
    if (children) KernelHeap::Free(children);
    if (hash_table) KernelHeap::Free(hash_table);
    children = nullptr; hash_table = nullptr;
    child_cap = 0; hash_size = 0;
}

KVFSNode* KVFS::root = nullptr;
KVFSNode* KVFS::cwd = nullptr;
char KVFS::cwd_path[KVFS_MAX_PATH] = "/home/user";
KVFSFileDesc KVFS::fds[KVFS_MAX_FDS];
// unlinked-but-open files (posix): detached from the tree, freed by the last Close.
static const int KVFS_ORPHANS = 512;
static KVFSNode* g_orphans[KVFS_ORPHANS];
bool g_unlink_open_keep = true;   // kurono.unlinkkeep=0: unlink closes the open fds again (a/b)

static int kstrlen(const char* s) {
    int n = 0; while (s[n]) n++; return n;
}

static void kstrcpy(char* dst, const char* src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static void kstrcat(char* dst, const char* src, int max) {
    int d = kstrlen(dst);
    int i = 0;
    while (src[i] && d + i < max - 1) { dst[d + i] = src[i]; i++; }
    dst[d + i] = 0;
}

static bool kstreq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

bool KVFSNode::set_link(const char* s) {
    if (!s) s = "";
    int n = kstrlen(s);
    if (link_target == nullptr) link_target = link_short;
    if (n < (int)sizeof(link_short)) {
        if (link_target != link_short) { KernelHeap::Free(link_target); link_target = link_short; }
        for (int i = 0; i <= n; i++) link_target[i] = s[i];
        return true;
    }
    char* nb = (char*)KernelHeap::Alloc((size_t)n + 1);
    if (!nb) return false;
    for (int i = 0; i <= n; i++) nb[i] = s[i];
    if (link_target != link_short) KernelHeap::Free(link_target);
    link_target = nb;
    return true;
}

void KVFSNode::clear_link() {
    if (!link_target) { link_target = link_short; }
    if (link_target != link_short) { KernelHeap::Free(link_target); link_target = link_short; }
    link_short[0] = 0;
}

void KVFSStatInfo::SetLink(const char* s) {
    if (!s) s = "";
    int n = kstrlen(s);
    ClearLink();
    if (n < (int)sizeof(link_target)) {
        for (int i = 0; i <= n; i++) link_target[i] = s[i];
        return;
    }
    char* nb = (char*)KernelHeap::Alloc((size_t)n + 1);
    if (!nb) return;
    for (int i = 0; i <= n; i++) nb[i] = s[i];
    link_long = nb;
}

static void kmemcpy(void* dst, const void* src, uint32_t n) {
    // delegate to the kernel's 64-bit-word memcpy (kernel/types.cpp) instead of
    // a per-byte loop. a single file write copies the whole content here, so on
    // a big file (the ~130 mb firefox libxul) the byte loop was 130 m iterations
    // of pure copy overhead; the word-wise memcpy runs it at memory bandwidth.
    //
    memcpy(dst, src, (size_t)n);
}

static void kmemset(void* dst, uint8_t v, uint32_t n) {
    // the kernel's word-wise memset (kernel/types.cpp), like kmemcpy: a file
    // write that grows the content zeroes the whole new tail here (doubling: up
    // to tens of mb for a sqlite db), and the byte loop held kls 50-150 ms in
    // firefox's pwritev2/write of places/indexeddb/scriptCache files.
    memset(dst, (int)v, (size_t)n);
}

// small files use a 256 b size class so they do not round up to a 4 kb block and pin too
// much heap. kurono.kvfs.smallcap=0 restores the 4 kb minimum.
#define KVFS_SMALL_CAP 256
static bool kvfs_small_cap_enabled() {
    static int on = -1;
    int v = on;
    if (v < 0) {
        static const char kOff[] = "kurono.kvfs.smallcap=0";
        const char* s = Kos::Cmdline();
        v = 1;
        for (int i = 0; s && s[i] && v == 1; i++) {
            int j = 0;
            while (kOff[j] && s[i + j] == kOff[j]) j++;
            if (!kOff[j]) v = 0;
        }
        on = v;   // benign race: every cpu computes the same value
    }
    return v == 1;
}

// round a capacity up to the allocator's size class: a block multiple at or
// above one block, a doubling size class below it.
static uint32_t kvfs_cap_round(uint32_t need) {
    if (kvfs_small_cap_enabled()) {
        if (need <= KVFS_SMALL_CAP) return KVFS_SMALL_CAP;
        if (need <= KVFS_BLOCK_SIZE) {
            uint32_t cap = KVFS_SMALL_CAP;
            while (cap < need) cap <<= 1;
            return cap;
        }
    }
    uint32_t cap = (need + KVFS_BLOCK_SIZE - 1) & ~((uint32_t)KVFS_BLOCK_SIZE - 1);
    if (cap < KVFS_BLOCK_SIZE) cap = KVFS_BLOCK_SIZE;
    return cap;
}

// this grows the content capacity geometrically so an incremental writer
// reallocates logarithmically, and rounds up to a size class.
static uint32_t kvfs_grow_cap(uint32_t old_cap, uint32_t need) {
    uint32_t cap = old_cap ? old_cap : kvfs_cap_round(need);
    while (cap < need) {
        uint32_t doubled = cap << 1;
        if (doubled < cap) { cap = need; break; }   // overflow guard
        cap = doubled;
    }
    return kvfs_cap_round(cap);
}

// a bigger buffer for a file: twice the old one, or only what is needed when memory is
// short. doubling alone stopped a file at a quarter of the ram. sizes are 32 bit here and
// a seek is signed, so a file in ram ends below 2 GB. a large buffer never takes what the
// kernel keeps back for itself.
static const uint64_t KVFS_RAM_FILE_MAX = 0x7FF00000ull;
static uint8_t* kvfs_grow_buf(uint32_t old_cap, uint64_t need, uint32_t* cap_out) {
    if (need > KVFS_RAM_FILE_MAX) return nullptr;
    uint32_t n = (uint32_t)need;
    uint32_t tries[3] = { kvfs_grow_cap(old_cap, n), kvfs_cap_round(n + n / 8), kvfs_cap_round(n) };
    for (int i = 0; i < 3; i++) {
        uint32_t cap = tries[i];
        if (cap < n || (i && cap >= tries[i - 1])) continue;
        if (cap >= (1u << 20) && PMM::GetFreeMemory() < (uint64_t)cap + OomGuard::Reserve()) continue;
        uint8_t* b = (uint8_t*)kvfs_heap_alloc(cap);
        if (b) { *cap_out = cap; return b; }
    }
    return nullptr;
}

// lazy KFS-backed file bytes: installed by PersistStore when the volume is up.
static KVFS::LazyEnsureFn g_lazy_ensure = nullptr;
static KVFS::LazyReadFn   g_lazy_read   = nullptr;
void KVFS::SetLazyBackend(LazyEnsureFn ensure, LazyReadFn read) {
    g_lazy_ensure = ensure;
    g_lazy_read = read;
}
static bool lazy_backend_ready() {
    return g_lazy_ensure && g_lazy_read && g_lazy_ensure();
}
// a lazy node's backing is either a KFS path ("/...", the persist store above) or
// a file in the KURONO fat32 root ("root:" + its 11 char 8.3 name, WriteRootLazyFile):
// the user programs and runtime assets that left the kernel image. both read
// under g_vfs_lock like before.
static const char kRootPrefix[] = "root:";
static bool lazy_is_root(const char* p) {
    for (int i = 0; i < 5; i++) if (p[i] != kRootPrefix[i]) return false;
    return true;
}
// a slice of a KURONO fat32 root file (a tar member): "tar:" + 11 raw 8.3 name
// bytes (never NUL, pads with spaces) + 8 hex digits of the archive offset.
static const char kTarPrefix[] = "tar:";
static bool lazy_is_tarslice(const char* p) {
    for (int i = 0; i < 4; i++) if (p[i] != kTarPrefix[i]) return false;
    return true;
}
static uint32_t hex8(const char* p) {
    uint32_t v = 0;
    for (int i = 0; i < 8; i++) {
        char c = p[i];
        uint32_t d = (c >= '0' && c <= '9') ? (uint32_t)(c - '0')
                   : (c >= 'a' && c <= 'f') ? (uint32_t)(c - 'a' + 10) : 0;
        v = (v << 4) | d;
    }
    return v;
}
// "ino:" + 8 hex inode + 8 hex serial: the bytes are in that inode of the store
static const char kStorePrefix[] = "ino:";
static bool store_backing(const char* p, uint32_t* ino, uint32_t* serial) {
    for (int i = 0; i < 4; i++) if (!p || p[i] != kStorePrefix[i]) return false;
    for (int i = 4; i < 20; i++) if (!p[i]) return false;
    if (ino) *ino = hex8(p + 4);
    if (serial) *serial = hex8(p + 12);
    return true;
}
// "media:" + 8 hex first cluster + 8 hex size
static bool lazy_is_media(const char* p) {
    for (int i = 0; i < 6; i++) if (p[i] != "media:"[i]) return false;
    return true;
}
static int64_t lazy_read(const char* p, uint64_t off, void* buf, uint64_t len) {
    if (!p) return -1;
    if (lazy_is_media(p))
        return DiskLog::ReadChainAt(hex8(p + 6), hex8(p + 14), off, buf, len > (1u << 24) ? (1u << 24) : (uint32_t)len);
    if (lazy_is_tarslice(p)) {
        uint32_t base = hex8(p + 15);
        return DiskLog::ReadRootFileAt(p + 4, (uint64_t)base + off, buf, len);
    }
    if (lazy_is_root(p)) {
        int64_t got = DiskLog::ReadRootFileAt(p + 5, off, buf, len);
        return got;
    }
    if (!lazy_backend_ready()) return -1;
    return g_lazy_read(p, off, buf, len);
}
// a lazy file read in the KURONO root runs without g_vfs_lock, interrupts off, so
// another cpu's lookup is not held behind the nvme or a 64 mb DiskLog zero fill. the
// kfs backend keeps the lock; kurono.vfs.readunlocked=0 takes it again.
uint64_t g_vfs_read_hold_max;   // longest tsc span the lock was held by a lazy read, for kurono.vfsreadtest
static bool vfs_read_unlocked() {
    static int on = -1;
    if (on < 0) on = ls_boot_flag("kurono.vfs.readunlocked=0") ? 0 : 1;
    return on == 1;
}
static inline uint64_t vfs_tsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
struct VfsHoldMark {   // declared after the guard, so it measures the held part
    uint64_t t0 = vfs_tsc();
    bool on = false;
    ~VfsHoldMark() { if (on) { uint64_t d = vfs_tsc() - t0; if (d > g_vfs_read_hold_max) g_vfs_read_hold_max = d; } }
};
// copies a root: or tar: backing out of the node so the read can run unlocked
static bool lazy_take_backing(const KVFSNode* n, char out[32]) {
    const char* p = n->link_target;
    if (!vfs_read_unlocked() || !p || (!lazy_is_root(p) && !lazy_is_tarslice(p) && !lazy_is_media(p))) return false;
    int len = lazy_is_root(p) ? 16 : lazy_is_media(p) ? 22 : 23;   // "root:" + 11, "tar:" + 11 + 8 hex
    for (int i = 0; i < len; i++) out[i] = p[i];
    out[len] = 0;
    return true;
}
static int lazy_read_irqoff(const char* backing, uint32_t off, void* buf, uint32_t len) {
    uint64_t fl;
    __asm__ __volatile__("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    int64_t got = lazy_read(backing, off, buf, len);
    if (fl & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
    return got < 0 ? -1 : (int)got;
}

// caller holds g_vfs_lock. reads the whole file into owned heap content.
static uint8_t* materialize_nolock(KVFSNode* n) {
    if (!n) return nullptr;
    if (!n->lazy_kfs) return n->content;
    if (n->content) { n->lazy_kfs = false; return n->content; }
    if (n->size == 0) { n->lazy_kfs = false; return nullptr; }
    // a media file may be gigabytes and is read-only: never pulled into the heap
    if (n->link_target && lazy_is_media(n->link_target)) return nullptr;
    uint32_t cap = kvfs_grow_cap(0, n->size);
    uint8_t* buf = (uint8_t*)kvfs_heap_alloc(cap);
    if (!buf) return nullptr;
    bool ok = lazy_read(n->link_target, 0, buf, n->size) == (int64_t)n->size;
    if (!ok) { KernelHeap::Free(buf); return nullptr; }
    n->content = buf;
    n->content_capacity = cap;
    n->lazy_kfs = false;
    n->clear_link();
    return buf;
}

// small recently-resolved-path cache so repeated Open of the same path
// doesn't re-walk the tree
struct PathCacheEntry { char path[KVFS_MAX_PATH]; KVFSNode* node; uint32_t lru; bool valid; };
static const int PATH_CACHE_N = 16;
static PathCacheEntry path_cache[PATH_CACHE_N];
static uint32_t path_cache_clock = 0;

static KVFSNode* PathCacheGet(const char* p) {
    for (int i = 0; i < PATH_CACHE_N; i++) {
        if (path_cache[i].valid && kstreq(path_cache[i].path, p)) {
            path_cache[i].lru = ++path_cache_clock;
            return path_cache[i].node;
        }
    }
    return nullptr;
}

static void PathCachePut(const char* p, KVFSNode* n) {
    if (!n) return;
    int victim = 0;
    uint32_t worst = 0xFFFFFFFFu;
    for (int i = 0; i < PATH_CACHE_N; i++) {
        if (!path_cache[i].valid) { victim = i; break; }
        if (path_cache[i].lru < worst) { victim = i; worst = path_cache[i].lru; }
    }
    kstrcpy(path_cache[victim].path, p, KVFS_MAX_PATH);
    path_cache[victim].node = n;
    path_cache[victim].valid = true;
    path_cache[victim].lru = ++path_cache_clock;
}

static void PathCacheInvalidate() {
    for (int i = 0; i < PATH_CACHE_N; i++) path_cache[i].valid = false;
    path_cache_clock = 0;
}

// file times are wall-clock unix seconds (rtc/ntp base + uptime). they were never
// set (0 = 1970) except by utimensat, so make and git's racy-clean check could
// not see an edit that kept the size
// every file was from 1970 lmao. git hated me
static inline uint32_t kvfs_now() {
    return (uint32_t)(TimeManager::RealtimeBaseSeconds() + Timer::GetRealMs64() / 1000);
}

// copy a node's metadata while the caller holds g_vfs_lock (stat without kls).
static void kvfs_fill_statinfo(const KVFSNode* n, KVFSStatInfo* o) {
    o->ClearLink();
    o->ino      = (uint64_t)(uintptr_t)n;
    o->mode     = n->perms.mode;
    o->type     = (uint32_t)n->type;
    o->nlink    = 1;
    for (const KVFSNode* a = n->link_next; a; a = a->link_next) o->nlink++;
    o->uid      = n->perms.uid;
    o->gid      = n->perms.gid;
    o->size     = n->size;
    o->blksize  = 4096;
    o->blocks   = ((uint64_t)n->size + 511) / 512;
    o->dev      = 1;
    o->atime    = n->accessed;
    o->mtime    = n->modified;
    o->ctime    = n->modified;
    if (n->type == KVFS_SYMLINK) o->SetLink(n->link_target);
}

bool KVFSNode::set_name(const char* s) {
    size_t len = 0;
    while (s[len] && len < KVFS_MAX_NAME - 1) len++;
    char* to = sname;
    if (len >= KVFS_SHORT_NAME) {
        to = (char*)kvfs_heap_alloc(len + 1);
        if (!to) return false;
    }
    char* old = (name && name != sname) ? name : nullptr;
    for (size_t i = 0; i < len; i++) to[i] = s[i];
    to[len] = 0;
    name = to;
    if (old) KernelHeap::Free(old);
    return true;
}

void KVFSNode::take_name(KVFSNode* from) {
    if (name && name != sname) KernelHeap::Free(name);
    if (from->name == from->sname) {
        for (int i = 0; i < KVFS_SHORT_NAME; i++) sname[i] = from->sname[i];
        name = sname;
    } else {
        name = from->name;
        from->name = from->sname;
        from->sname[0] = 0;
    }
}

KVFSNode* KVFS::AllocNode(const char* name, KVFSNodeType type, uint16_t mode) {
    KVFSNode* n = (KVFSNode*)kvfs_heap_alloc(sizeof(KVFSNode));
    if (!n) return nullptr;
    kmemset(n, 0, sizeof(KVFSNode));
    n->name = n->sname;
    if (!n->set_name(name)) { KernelHeap::Free(n); return nullptr; }
    n->type = type;
    n->perms.mode = mode;
    n->perms.uid = 0;
    n->perms.gid = 0;
    n->size = 0;
    n->parent = nullptr;
    n->child_count = 0;
    n->content = nullptr;
    n->content_capacity = 0;
    n->dev_read = nullptr;
    n->dev_write = nullptr;
    n->link_target = n->link_short;
    n->link_short[0] = 0;
    n->created = n->modified = n->accessed = kvfs_now();
    n->children = nullptr; n->child_cap = 0;   // grown on the first add_child
    n->hash_table = nullptr; n->hash_size = 0;
    n->chg = n->sub = g_round;
    n->ver = ++g_ver;
    return n;
}

void KVFS::FreeNode(KVFSNode* node) {
    if (!node) return;
    if (node->kept) lsx::pc_forget(node->ver);
    if (node->content) KernelHeap::Free(node->content);
    if (node->link_target && node->link_target != node->link_short) KernelHeap::Free(node->link_target);
    if (node->name != node->sname) KernelHeap::Free(node->name);
    node->name = node->sname; node->sname[0] = 0;   // a stale holder reads an empty name
    node->free_child_arrays();
    KernelHeap::Free(node);
}

// leaves first, going up by the parent links: no list, so no tree is too large.
void KVFS::FreeTree(KVFSNode* node) {
    if (!node) return;
    KVFSNode* n = node;
    for (;;) {
        while (n->child_count > 0) {
            KVFSNode* c = n->children[n->child_count - 1];
            if (c && c->parent == n) { n = c; continue; }
            n->child_count--;                       // a hole, or a name of something that lives elsewhere
        }
        KVFSNode* up = n == node ? nullptr : n->parent;
        FreeNode(n);
        if (!up) return;
        up->child_count--;
        n = up;
    }
}

bool KVFS::NormalizePath(const char* input, char* output, int max_len) {
    if (!output || max_len <= 0) return false;
    if (!input) input = "";
    // fast path: a canonical absolute path is copied without a scratch PathBuf
    if (input[0] == '/') {
        if (!path_copy(output, max_len, input)) { output[0] = 0; return false; }
        int len = kstrlen(output);
        if (len == 1) return true;
        bool simple = output[len - 1] != '/';
        int st = 0;
        for (int i = 0; simple && i <= len; i++) {
            if (output[i] == '/' || output[i] == 0) {
                int cl = i - st;
                if (cl == 0) simple = false;
                else if (cl == 1 && output[st] == '.') simple = false;
                else if (cl == 2 && output[st] == '.' && output[st + 1] == '.') simple = false;
                st = i + 1;
            }
        }
        if (simple) return true;
    }
    PathBuf temp;
    if (!temp.ok()) { output[0] = 0; return false; }
    int cap = temp.cap;
    if (input[0] == '/') {
        if (!path_copy(temp, cap, input)) { output[0] = 0; return false; }
    } else if (input[0] == '~') {
        if (!path_copy(temp, cap, "/home/user")) { output[0] = 0; return false; }
        if (input[1]) {
            int tl = kstrlen(temp);
            if (tl + kstrlen(input + 1) >= cap) { output[0] = 0; return false; }
            kstrcat(temp, input + 1, cap);
        }
    } else {
        if (!path_copy(temp, cap, cwd_path)) { output[0] = 0; return false; }
        int tlen = kstrlen(temp);
        if ((tlen == 0 || temp[tlen - 1] != '/') && tlen + 1 < cap) { temp[tlen++] = '/'; temp[tlen] = 0; }
        if (tlen + kstrlen(input) >= cap) { output[0] = 0; return false; }
        kstrcat(temp, input, cap);
    }

    // split by /, resolve . and .. in place: the write position never passes the
    // read position.
    int op = 0, i = 0;
    while (temp[i]) {
        while (temp[i] == '/') i++;
        int s = i;
        while (temp[i] && temp[i] != '/') i++;
        int n = i - s;
        if (n == 0 || (n == 1 && temp[s] == '.')) continue;
        if (n == 2 && temp[s] == '.' && temp[s + 1] == '.') {
            while (op > 0 && temp[--op] != '/') {}
            continue;
        }
        if (op + 1 + n >= cap) { output[0] = 0; return false; }
        temp[op++] = '/';
        for (int x = 0; x < n; x++) temp[op++] = temp[s + x];
    }
    if (op == 0) { if (cap < 2) { output[0] = 0; return false; } temp[op++] = '/'; }
    if (op >= max_len) { output[0] = 0; return false; }
    for (int k = 0; k < op; k++) output[k] = temp[k];
    output[op] = 0;
    return true;
}

bool KVFS::Normalize(const char* input, char* output, int max_len) {
    return NormalizePath(input, output, max_len);
}

KVFSNode* KVFS::Resolve(const char* path) {
    RamOnlyGuard guard("Resolve", path, __builtin_return_address(0));
    return Resolve_nolock(path);
}

KVFSNode* KVFS::Resolve_nolock(const char* path) {
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return nullptr;
    KVFSNode* cached = PathCacheGet(norm);
    if (cached) return cached;
    KVFSNode* n = ResolvePath_nolock(norm, nullptr);
    if (n) PathCachePut(norm, n);
    return n;
}

// the node AT path without following a final symlink (lstat, readlink): the
// parent is resolved normally, the last component is looked up as is
KVFSNode* KVFS::ResolveNoFollow(const char* path) {
    RamOnlyGuard guard("ResolveNoFollow", path, __builtin_return_address(0));
    return ResolveNoFollow_nolock(path);
}

KVFSNode* KVFS::ResolveNoFollow_nolock(const char* path) {
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return nullptr;
    int len = kstrlen(norm);
    while (len > 1 && norm[len - 1] == '/') norm[--len] = 0;
    int last = -1;
    for (int i = len - 1; i >= 0; i--) if (norm[i] == '/') { last = i; break; }
    if (last < 0 || len <= 1) return ResolvePath_nolock(norm, nullptr);
    const char* name = norm + last + 1;
    if (kstreq(name, ".") || kstreq(name, "..")) return ResolvePath_nolock(norm, nullptr);
    PathBuf parent;
    if (last == 0) { parent[0] = '/'; parent[1] = 0; }
    else { for (int i = 0; i < last; i++) parent[i] = norm[i]; parent[last] = 0; }
    KVFSNode* dir = ResolvePath_nolock(parent, nullptr);
    if (!dir || !dir->is_dir() || kvfs_hidden(dir, name)) return nullptr;
    return dir->find_child(name);
}

KVFSNode* KVFS::ResolvePath(const char* path, KVFSNode* from) {
    RamOnlyGuard guard("ResolvePath", path, __builtin_return_address(0));
    return ResolvePath_nolock(path, from);
}

KVFSNode* KVFS::ResolvePath_nolock(const char* path, KVFSNode* from, int depth) {
    if (!root) return nullptr;
    if (!path || path[0] == 0) return cwd ? cwd : root;

    KVFSNode* cur;
    int i = 0;

    if (path[0] == '/') {
        cur = root;
        i = 1;
    } else {
        cur = from ? from : (cwd ? cwd : root);
    }

    if (path[0] == '/' && path[1] == 0) return root;

    // one byte more than any stored name: an over-long component stays over-long
    // and matches nothing, it is never cut down to another file's name
    char component[KVFS_MAX_NAME + 1];
    int ci = 0;

    while (true) {
        if (path[i] == '/' || path[i] == 0) {
            if (ci > 0) {
                component[ci] = 0;
                if (kstreq(component, ".")) {
                    // stay
                } else if (kstreq(component, "..")) {
                    if (cur->parent) cur = cur->parent;
                } else {
                    if (kvfs_hidden(cur, component)) return nullptr;
                    KVFSNode* child = cur->find_child(component);
                    if (!child) return nullptr;
                    // a link's target resolves like any path, a relative one from
                    // the link's own directory, and so does every link it leads
                    // to. depth ends a loop of links
                    if (child->type == KVFS_SYMLINK) {
                        if (depth >= 20 || !child->link_target[0]) return nullptr;
                        child = ResolvePath_nolock(child->link_target, child->parent, depth + 1);
                    }
                    if (!child) return nullptr;
                    cur = child;
                }
                ci = 0;
            }
            if (path[i] == 0) break;
            i++;
        } else {
            if (ci < KVFS_MAX_NAME) component[ci++] = path[i];
            i++;
        }
    }

    return cur;
}

int KVFS::MkdirRaw(const char* path, uint16_t mode) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, false, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        int r = MountTable::VolMkdir(mp.m, mp.rest, mode);
        if (r == 0) kvfs_vol_own(mp.m, mp.rest);
        return r == 0 ? KVFS_OK : kvfs_e4_err(r);
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;

    PathBuf parent_path;
    char name[KVFS_MAX_NAME];
    int len = kstrlen(norm);

    int last_slash = -1;
    for (int i = len - 1; i >= 0; i--) {
        if (norm[i] == '/') { last_slash = i; break; }
    }
    if (last_slash < 0) return KVFS_ERR_INVALID;

    if (last_slash == 0) {
        parent_path[0] = '/'; parent_path[1] = 0;
    } else {
        for (int i = 0; i < last_slash && i < KVFS_MAX_PATH - 1; i++) parent_path[i] = norm[i];
        parent_path[last_slash] = 0;
    }
    if (kstrlen(norm + last_slash + 1) >= KVFS_MAX_NAME) return KVFS_ERR_INVALID;
    kstrcpy(name, norm + last_slash + 1, KVFS_MAX_NAME);
    if (name[0] == 0) return KVFS_ERR_INVALID;

    KVFSNode* parent = ResolvePath_nolock(parent_path);
    if (!parent) return KVFS_ERR_NOT_FOUND;
    if (!parent->is_dir()) return KVFS_ERR_NOT_DIR;
    if (parent->find_child(name)) return KVFS_ERR_EXISTS;

    KVFSNode* dir = AllocNode(name, KVFS_DIR, mode);
    if (!dir) return KVFS_ERR_NO_MEM;
    if (!parent->add_child(dir)) { FreeNode(dir); return KVFS_ERR_FULL; }
    PathCacheInvalidate();
    return KVFS_OK;
}

int KVFS::Mkdirs(const char* path, uint16_t mode) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        PathBuf tmp;
        kstrcpy(tmp, mp.rest, KVFS_MAX_PATH);
        uint32_t n = (uint32_t)kstrlen(tmp);
        PathBuf pref;
        uint32_t i = 1;
        while (i < n) {
            while (i < n && tmp[i] == '/') i++;
            if (i >= n) break;
            while (i < n && tmp[i] != '/') i++;
            for (uint32_t k = 0; k <= i; k++) pref[k] = tmp[k];
            pref[i] = 0;
            if (MountTable::VolIsDir(mp.m, pref)) continue;
            int r = MountTable::VolMkdir(mp.m, pref, mode);
            if (r != 0 && r != -17 && !MountTable::VolIsDir(mp.m, pref))
                return kvfs_e4_err(r);
            if (r == 0) kvfs_vol_own(mp.m, pref);
        }
        return KVFS_OK;
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    return Mkdirs_nolock(path, mode);
}

int KVFS::Mkdirs_nolock(const char* path, uint16_t mode) {
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;

    KVFSNode* cur = root;
    int i = 1;
    // one byte more than any stored name: an over-long component stays over-long
    // and matches nothing, it is never cut down to another file's name
    char component[KVFS_MAX_NAME + 1];
    int ci = 0;

    while (true) {
        if (norm[i] == '/' || norm[i] == 0) {
            if (ci > 0) {
                component[ci] = 0;
                if (kvfs_hidden(cur, component)) return KVFS_ERR_PERM;
                KVFSNode* child = cur->find_child(component);
                if (!child) {
                    if (kstrlen(component) >= KVFS_MAX_NAME) return KVFS_ERR_INVALID;
                    child = AllocNode(component, KVFS_DIR, mode);
                    if (!child) return KVFS_ERR_NO_MEM;
                    if (!cur->add_child(child)) { FreeNode(child); return KVFS_ERR_FULL; }
                }
                // Mkdirs follows a symlink in an intermediate component, so /system/lib walks
                // through the compat link. a hop cap guards against a cycle.
                int hops = 0;
                while (child && child->type == KVFS_SYMLINK && hops < 16) {
                    child = ResolvePath_nolock(child->link_target, child->parent);
                    hops++;
                }
                if (!child) return KVFS_ERR_NOT_FOUND;
                if (!child->is_dir()) return KVFS_ERR_NOT_DIR;
                cur = child;
                ci = 0;
            }
            if (norm[i] == 0) break;
            i++;
        } else {
            if (ci < KVFS_MAX_NAME) component[ci++] = norm[i];
            i++;
        }
    }
    PathCacheInvalidate();
    return KVFS_OK;
}

int KVFS::SymlinkRaw(const char* path, const char* target) {
    if (MountTable::Any() && path) {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, false, &mp);
        if (mr < 0) return mr;
        if (mr > 0) {
            int r = MountTable::VolSymlink(mp.m, target, mp.rest);
            return r == 0 ? KVFS_OK : kvfs_e4_err(r);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    return Symlink_nolock(path, target);
}

// create a KVFS_SYMLINK node at `path` whose link_target is `target`. mirrors
// CreateFile_nolock's parent split + parent autocreate, but allocates a symlink
// node and copies the target string. if an entry already exists at `path` and
// is already a symlink, its target is just rewritten (idempotent re-install);
// any other existing node-type is left alone and EXISTS is returned.
int KVFS::Symlink_nolock(const char* path, const char* target) {
    if (!path || !target) return KVFS_ERR_INVALID;
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;

    PathBuf parent_path;
    char name[KVFS_MAX_NAME];
    int len = kstrlen(norm);
    int last_slash = -1;
    for (int i = len - 1; i >= 0; i--) {
        if (norm[i] == '/') { last_slash = i; break; }
    }
    if (last_slash < 0) return KVFS_ERR_INVALID;
    if (last_slash == 0) {
        parent_path[0] = '/'; parent_path[1] = 0;
    } else {
        for (int i = 0; i < last_slash && i < KVFS_MAX_PATH - 1; i++) parent_path[i] = norm[i];
        parent_path[last_slash] = 0;
    }
    if (kstrlen(norm + last_slash + 1) >= KVFS_MAX_NAME) return KVFS_ERR_INVALID;
    kstrcpy(name, norm + last_slash + 1, KVFS_MAX_NAME);
    if (name[0] == 0) return KVFS_ERR_INVALID;

    KVFSNode* parent = ResolvePath_nolock(parent_path);
    if (!parent) {
        Mkdirs_nolock(parent_path);
        parent = ResolvePath_nolock(parent_path);
        if (!parent) return KVFS_ERR_NOT_FOUND;
    }
    if (!parent->is_dir()) return KVFS_ERR_NOT_DIR;

    KVFSNode* existing = parent->find_child(name);
    if (existing) {
        // idempotent: rewrite an existing symlink's target; never clobber a
        // real dir/file that already lives at this name.
        if (existing->type == KVFS_SYMLINK) {
            if (!existing->set_link(target)) return KVFS_ERR_NO_MEM;
            touch(existing);
            PathCacheInvalidate();
            return KVFS_OK;
        }
        return KVFS_ERR_EXISTS;
    }

    KVFSNode* link = AllocNode(name, KVFS_SYMLINK, 0777);
    if (!link) return KVFS_ERR_NO_MEM;
    if (!link->set_link(target)) { FreeNode(link); return KVFS_ERR_NO_MEM; }
    if (!parent->add_child(link)) { FreeNode(link); return KVFS_ERR_FULL; }
    PathCacheInvalidate();
    return KVFS_OK;
}

int KVFS::RmdirRaw(const char* path) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, false, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        int r = MountTable::VolRmdir(mp.m, mp.rest);
        return r == 0 ? KVFS_OK : kvfs_e4_err(r);
    }
    {
        KVFSStatInfo si;
        if (KVFS::StatInfo(path, &si, true) == KVFS_OK && si.type == KVFS_DIR) {
            PathBuf full, rel;
            int kind = 0;
            if (full.ok() && rel.ok() && kv_media_dir_path(path, full, KVFS_MAX_PATH, rel, KVFS_MAX_PATH, &kind) && rel[0]) {
                KVFSEntry e1[1];
                int next = 0;
                int got = KVFS::ListNode(path, 0, e1, 1, &next, nullptr, nullptr);
                if (got == 0) {
                    int rr = DiskLog::MediaRemove(rel);
                    if (rr != 0 && rr != 2) return kv_media_err(rr);
                }
            }
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    // rmdir of a link is not rmdir of its target
    KVFSNode* entry = EntryAt_nolock(path);
    if (entry && entry->type == KVFS_SYMLINK) return KVFS_ERR_NOT_DIR;
    KVFSNode* node = Resolve_nolock(path);
    if (!node) return KVFS_ERR_NOT_FOUND;
    if (!node->is_dir()) return KVFS_ERR_NOT_DIR;
    if (node->child_count > 0) return KVFS_ERR_NOT_EMPTY;
    if (!node->parent) return KVFS_ERR_PERM;
    KVFSNode* p = node->parent;
    p->remove_child(node->name);
    FreeNode(node);
    PathCacheInvalidate();
    return KVFS_OK;
}

KVFSNode* KVFS::EntryAt_nolock(const char* path) {
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return nullptr;
    int len = kstrlen(norm);
    while (len > 1 && norm[len - 1] == '/') norm[--len] = 0;
    int last = len - 1;
    while (last >= 0 && norm[last] != '/') last--;
    if (last < 0 || len <= 1) return nullptr;
    PathBuf parent;
    kstrcpy(parent, norm, KVFS_MAX_PATH);
    parent[last > 0 ? last : 1] = 0;
    KVFSNode* dir = ResolvePath_nolock(parent, nullptr);
    return (dir && dir->is_dir() && !kvfs_hidden(dir, norm + last + 1)) ? dir->find_entry(norm + last + 1) : nullptr;
}

// remove one name of a linked file. the data node stays as long as a name does,
// so open fds and lookups keep working.
void KVFS::DropLinkedEntry_nolock(KVFSNode* e) {
    KVFSNode* dir = e->parent;
    if (e->link_to) {
        KVFSNode** pp = &e->link_to->link_next;
        while (*pp && *pp != e) pp = &(*pp)->link_next;
        if (*pp) *pp = e->link_next;
        dir->remove_child(e->name);
        FreeNode(e);
    } else {
        // the name holding the data goes: the node takes over an alias's name
        KVFSNode* a = e->link_next;
        KVFSNode* adir = a->parent;
        e->link_next = a->link_next;
        dir->remove_child(e->name);
        adir->remove_child(a->name);
        e->take_name(a);
        adir->add_child(e);   // cannot fail, a slot was just freed there
        FreeNode(a);
    }
    PathCacheInvalidate();
}

void KVFS::UnlinkLinked_nolock(KVFSNode* dir) {
    for (int i = 0; i < dir->child_count; ) {
        KVFSNode* c = dir->children[i];
        if (c && !c->is_dir() && c->is_linked()) { DropLinkedEntry_nolock(c); i = 0; continue; }
        if (c && c->is_dir()) UnlinkLinked_nolock(c);
        i++;
    }
}

int KVFS::Link(const char* oldpath, const char* newpath, bool follow) {
    if (MountTable::Any() && oldpath && newpath) {
        // both names on one volume: its own hard link. across volumes there is none
        KMountPath mo, mn;
        int ro = kvfs_mount_lookup(oldpath, follow, &mo);
        if (ro < 0) return ro;
        int rn = kvfs_mount_lookup(newpath, false, &mn);
        if (rn < 0) return rn;
        if (ro > 0 || rn > 0) {
            if (!(ro > 0 && rn > 0) || mo.entry_id != mn.entry_id) return KVFS_ERR_INVALID;
            int r = MountTable::VolLink(mn.m, mo.rest, mn.rest);
            return r == 0 ? KVFS_OK : kvfs_e4_err(r);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* src = follow ? Resolve_nolock(oldpath) : ResolveNoFollow_nolock(oldpath);
    if (!src) return KVFS_ERR_NOT_FOUND;
    if (src->is_dir() || src->type == KVFS_DEVICE) return KVFS_ERR_PERM;
    if (src->lazy_kfs && !materialize_nolock(src)) return KVFS_ERR_NO_MEM;
    if (EntryAt_nolock(newpath)) return KVFS_ERR_EXISTS;
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(newpath, norm, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;
    int cut = kstrlen(norm) - 1;
    while (cut > 0 && norm[cut] != '/') cut--;
    const char* name = norm + cut + 1;
    if (!name[0] || kstrlen(name) >= KVFS_MAX_NAME) return KVFS_ERR_INVALID;
    PathBuf parent;
    kstrcpy(parent, norm, KVFS_MAX_PATH);
    parent[cut > 0 ? cut : 1] = 0;
    KVFSNode* dir = Resolve_nolock(parent);
    if (!dir) return KVFS_ERR_NOT_FOUND;
    if (!dir->is_dir()) return KVFS_ERR_NOT_DIR;
    KVFSNode* a = AllocNode(name, src->type, src->perms.mode);
    if (!a) return KVFS_ERR_NO_MEM;
    a->perms = src->perms; a->size = src->size;
    a->created = src->created; a->modified = src->modified; a->accessed = src->accessed;
    if (!dir->add_child(a)) { FreeNode(a); return KVFS_ERR_FULL; }
    a->link_to = src;
    a->link_next = src->link_next;
    src->link_next = a;
    touch(src);
    PathCacheInvalidate();
    return KVFS_OK;
}

bool KVFS::SameNode(const char* a, const char* b) {
    if (MountTable::Any()) {
        KMountPath ma, mb;
        int ra = kvfs_mount_lookup(a, false, &ma), rb = kvfs_mount_lookup(b, false, &mb);
        if (ra < 0 || rb < 0) return false;
        if (ra > 0 || rb > 0) {
            uint32_t ia = 0, ib = 0;
            return ra > 0 && rb > 0 && ma.m.st_dev == mb.m.st_dev &&
                   MountTable::VolLookupIno(ma.m, ma.rest, &ia) == 0 &&
                   MountTable::VolLookupIno(mb.m, mb.rest, &ib) == 0 && ia == ib;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* x = ResolveNoFollow_nolock(a);
    return x && x == ResolveNoFollow_nolock(b);
}

int KVFS::MkFifo(const char* path, uint16_t mode) {
    RamOnlyGuard guard("MkFifo", path, __builtin_return_address(0));
    if (ResolveNoFollow_nolock(path)) return KVFS_ERR_EXISTS;
    int r = CreateFile_nolock(path, mode);
    if (r != KVFS_OK) return r;
    KVFSNode* n = ResolveNoFollow_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    n->type = KVFS_PIPE;
    touch(n);
    PathCacheInvalidate();
    return KVFS_OK;
}

KVFSEntry* KVFS::ListCopy(const char* path, int* count) {
    *count = 0;
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return nullptr;
        if (mr > 0) {   // a mounted directory, page by page
            int cap = 0, n = 0, at = 0;
            KVFSEntry* out = nullptr;
            for (;;) {
                if (n + 64 > cap) {
                    int nc = cap ? cap * 2 : 64;
                    KVFSEntry* nb = (KVFSEntry*)KernelHeap::Alloc((uint32_t)nc * sizeof(KVFSEntry));
                    if (!nb) { if (out) KernelHeap::Free(out); return nullptr; }
                    if (n) kmemcpy(nb, out, (uint32_t)n * sizeof(KVFSEntry));
                    if (out) KernelHeap::Free(out);
                    out = nb; cap = nc;
                }
                int next = at;
                int got = ListNode(mp.full, at, out + n, 64, &next, nullptr, nullptr);
                if (got < 0) { KernelHeap::Free(out); return nullptr; }
                if (got == 0 || next <= at) break;
                n += got; at = next;
            }
            if (!n) { KernelHeap::Free(out); return nullptr; }
            *count = n;
            return out;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* node = Resolve_nolock(path);
    if (!node || !node->is_dir() || node->child_count <= 0) return nullptr;
    KVFSEntry* out = (KVFSEntry*)KernelHeap::Alloc((uint32_t)node->child_count * sizeof(KVFSEntry));
    if (!out) return nullptr;
    int n = 0;
    for (int i = 0; i < node->child_count; i++) {
        const KVFSNode* c = node->children[i];
        if (!c) continue;
        out[n].type = (uint32_t)(c->link_to ? c->link_to->type : c->type);
        out[n].ino = 0;
        int k = 0;
        while (c->name[k] && k < KVFS_MAX_NAME - 1) { out[n].name[k] = c->name[k]; k++; }
        out[n].name[k] = 0;
        n++;
    }
    *count = n;
    return out;
}

int KVFS::Listdir(const char* path, KVFSNode** out, int max_count) {
    RamOnlyGuard guard("Listdir", path, __builtin_return_address(0));
    KVFSNode* node = Resolve_nolock(path);
    if (guard.on_mount(node)) return KVFS_ERR_PERM;
    if (!node) return KVFS_ERR_NOT_FOUND;
    if (!node->is_dir()) return KVFS_ERR_NOT_DIR;
    int count = 0;
    for (int i = 0; i < node->child_count && count < max_count; i++) {
        KVFSNode* c = node->children[i];
        // an alias entry carries the name, so give it the file's current size and
        // times for callers that read the node
        if (c && c->link_to) {
            const KVFSNode* d = c->link_to;
            c->perms = d->perms; c->size = d->size;
            c->created = d->created; c->modified = d->modified; c->accessed = d->accessed;
        }
        out[count++] = c;
    }
    return count;
}

int KVFS::CreateFileRaw(const char* path, uint16_t mode) { return CreateFileRawMode(path, mode, false); }

int KVFS::CreateFileRawMode(const char* path, uint16_t mode, bool exclusive) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, false, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        int es = kvfs_vol_ensure_dirs(mp.m, mp.rest);
        if (es != KVFS_OK) return es;
        Ext4Inode in;
        if (MountTable::VolStat(mp.m, mp.rest, &in) == 0)
            return exclusive ? KVFS_ERR_EXISTS : (kvfs_e4_is_dir(in) ? KVFS_ERR_IS_DIR : KVFS_OK);
        int r = MountTable::VolCreateFile(mp.m, mp.rest, mode);
        if (r == 0) { kvfs_vol_own(mp.m, mp.rest); return KVFS_OK; }
        if (r == -17) {
            if (exclusive) return KVFS_ERR_EXISTS;
            if (MountTable::VolStat(mp.m, mp.rest, &in) == 0)
                return kvfs_e4_is_dir(in) ? KVFS_ERR_IS_DIR : KVFS_OK;
        }
        return kvfs_e4_err(r);
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    return CreateFileMode_nolock(path, mode, exclusive);
}

int KVFS::CreateFile_nolock(const char* path, uint16_t mode) { return CreateFileMode_nolock(path, mode, false); }

int KVFS::CreateFileMode_nolock(const char* path, uint16_t mode, bool exclusive) {
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;

    PathBuf parent_path;
    char name[KVFS_MAX_NAME];
    int len = kstrlen(norm);
    int last_slash = -1;
    for (int i = len - 1; i >= 0; i--) {
        if (norm[i] == '/') { last_slash = i; break; }
    }
    if (last_slash < 0) return KVFS_ERR_INVALID;
    if (last_slash == 0) {
        parent_path[0] = '/'; parent_path[1] = 0;
    } else {
        for (int i = 0; i < last_slash && i < KVFS_MAX_PATH - 1; i++) parent_path[i] = norm[i];
        parent_path[last_slash] = 0;
    }
    if (kstrlen(norm + last_slash + 1) >= KVFS_MAX_NAME) return KVFS_ERR_INVALID;
    kstrcpy(name, norm + last_slash + 1, KVFS_MAX_NAME);
    if (name[0] == 0) return KVFS_ERR_INVALID;

    KVFSNode* parent = ResolvePath_nolock(parent_path);
    if (!parent) {
        Mkdirs_nolock(parent_path);
        parent = ResolvePath_nolock(parent_path);
        if (!parent) return KVFS_ERR_NOT_FOUND;
    }
    if (!parent->is_dir()) return KVFS_ERR_NOT_DIR;
    if (kvfs_hidden(parent, name)) return KVFS_ERR_PERM;

    KVFSNode* existing = parent->find_child(name);
    if (existing) {
        if (exclusive) return KVFS_ERR_EXISTS;   // any name already there is EEXIST for O_EXCL
        if (existing->is_dir()) return KVFS_ERR_IS_DIR;
        return KVFS_OK;
    }

    KVFSNode* f = AllocNode(name, KVFS_FILE, mode);
    if (!f) return KVFS_ERR_NO_MEM;
    if (!parent->add_child(f)) { FreeNode(f); return KVFS_ERR_FULL; }
    PathCacheInvalidate();
    return KVFS_OK;
}

int KVFS::WriteFileRaw(const char* path, const void* data, uint32_t len) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) return kvfs_vol_write_file_h(mp.m, mp.rest, data, len);
    SpinLockCpuGuard guard(g_vfs_lock);
    return WriteFile_nolock(path, data, len);
}

// a program the kernel delivers gets its x bits, so access(X_OK) and the shells'
// PATH search can trust the mode
static void kvfs_mark_program(KVFSNode* node, const void* data, uint32_t len) {
    const uint8_t* d = (const uint8_t*)data;
    if (!d || len < 4 || node->perms.uid != 0 || node->perms.mode != 0644) return;
    if ((d[0] == '#' && d[1] == '!') || (d[0] == 0x7F && d[1] == 'E' && d[2] == 'L' && d[3] == 'F'))
        node->perms.mode = 0755;
}

int KVFS::WriteFile_nolock(const char* path, const void* data, uint32_t len) {
    KVFSNode* node = Resolve_nolock(path);
    if (!node) {
        int r = CreateFile_nolock(path);
        if (r != KVFS_OK) return r;
        node = Resolve_nolock(path);
        if (!node) return KVFS_ERR_NOT_FOUND;
    }
    if (node->is_dir()) return KVFS_ERR_IS_DIR;

    if (!node->content || node->content_capacity < len) {
        uint32_t new_cap = 0;
        uint8_t* new_buf = kvfs_grow_buf(kvfs_cap_round(len), len, &new_cap);
        if (!new_buf) return KVFS_ERR_NO_MEM;
        // only free a LIVE heap block - node->content may be a stale/non-heap
        // pointer (deserialized image / freed elsewhere); a stray Free() trips
        // heap "bad magic" and corrupts the allocator.
        if (node->content && KernelHeap::IsValidBlock(node->content)) KernelHeap::Free(node->content);
        node->content = new_buf;
        node->content_capacity = new_cap;
    }
    // a full overwrite replaces the volume-backed copy with heap content. done
    // only now: clearing it before a failed alloc left a lazy file with no
    // data and no backing.
    node->lazy_kfs = false;
    node->clear_link();

    if (len > 0 && data) kmemcpy(node->content, data, len);
    node->size = len;
    node->modified = kvfs_now();
    touch(node);
    kvfs_mark_program(node, data, len);
    return KVFS_OK;
}

int KVFS::WriteFileStatic(const char* path, const void* data, uint32_t len) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) return kvfs_vol_write_file_h(mp.m, mp.rest, data, len);
    SpinLockCpuGuard guard(g_vfs_lock);
    if (!data || len == 0) return WriteFile_nolock(path, data, len);
    KVFSNode* node = Resolve_nolock(path);
    if (!node) {
        int r = CreateFile_nolock(path);
        if (r != KVFS_OK) return r;
        node = Resolve_nolock(path);
        if (!node) return KVFS_ERR_NOT_FOUND;
    }
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    node->lazy_kfs = false;
    node->clear_link();
    if (node->content && KernelHeap::IsValidBlock(node->content)) KernelHeap::Free(node->content);
    node->content = (uint8_t*)data;
    node->content_capacity = 0;
    node->size = len;
    node->modified = kvfs_now();
    touch(node);
    kvfs_mark_program(node, data, len);
    return KVFS_OK;
}

int KVFS::AppendFileRaw(const char* path, const void* data, uint32_t len) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        int es = kvfs_vol_ensure_dirs(mp.m, mp.rest);
        if (es != KVFS_OK) return es;
        Ext4Inode in;
        int fd = -1;
        if (MountTable::VolStat(mp.m, mp.rest, &in) == 0) {
            if (kvfs_e4_is_dir(in)) return KVFS_ERR_IS_DIR;
            fd = MountTable::VolOpen(mp.m, mp.rest, 3);
        } else {
            int cr = MountTable::VolCreateFile(mp.m, mp.rest, 0644);
            if (cr != 0 && cr != -17) return kvfs_e4_err(cr);
            fd = MountTable::VolOpen(mp.m, mp.rest, 3);
        }
        if (fd < 0) return KVFS_ERR_NOT_FOUND;
        uint32_t gen = MountTable::VolHandleGen(mp.m, fd);
        int r = len ? kvfs_vol_pwrite_k(mp.m, fd, gen, true, 0, data, len, false) : 0;
        MountTable::VolCloseFd(mp.m, fd, gen);
        if (r < 0) return r;
        return KVFS_OK;
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* node = Resolve_nolock(path);
    if (!node) return WriteFile_nolock(path, data, len);
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    // the saved bytes could not be read: a write now would put zeros over the rest of them
    if (node->lazy_kfs && !materialize_nolock(node) && node->lazy_kfs) return KVFS_ERR_NO_MEM;

    // a stale content pointer would trip the heap's bad-magic check, so this drops it.
    // borrowed static content is copied before appending.
    if (node->content && node->content_capacity == 0 && node->size > 0 &&
        !KernelHeap::IsValidBlock(node->content)) {
        uint32_t cap = 0;
        uint8_t* own = kvfs_grow_buf(0, (uint64_t)node->size + len, &cap);
        if (!own) return KVFS_ERR_NO_MEM;
        kmemcpy(own, node->content, node->size);
        node->content = own;
        node->content_capacity = cap;
    }
    if (node->content && !KernelHeap::IsValidBlock(node->content)) {
        node->content = nullptr;
        node->content_capacity = 0;
        node->size = 0;
    }

    if ((uint64_t)node->size + len > KVFS_RAM_FILE_MAX) return KVFS_ERR_NO_MEM;
    uint32_t new_size = node->size + len;
    if (!node->content || node->content_capacity < new_size) {
        // grow geometrically so repeated small appends amortize to O(n) total
        // copying instead of re-copying on every 4 kb boundary.
        uint32_t new_cap = 0;
        uint8_t* new_buf = kvfs_grow_buf(node->content_capacity, new_size, &new_cap);
        if (!new_buf) return KVFS_ERR_NO_MEM;
        if (node->content) {
            kmemcpy(new_buf, node->content, node->size);
            KernelHeap::Free(node->content);
        }
        kmemset(new_buf + node->size, 0, new_cap - node->size);   // a later write past the end leaves a gap that reads as zeros
        node->content = new_buf;
        node->content_capacity = new_cap;
    }

    if (len > 0 && data) kmemcpy(node->content + node->size, data, len);
    node->size = new_size;
    node->modified = kvfs_now();
    touch(node);
    return KVFS_OK;
}

uint32_t KVFS::SaveRound() {
    SpinLockCpuGuard guard(g_vfs_lock);
    return ++g_round;
}
bool KVFS::ChangedSince(const char* path, uint32_t round) {
    SpinLockCpuGuard guard(g_vfs_lock);
    const KVFSNode* n = Resolve_nolock(path);
    return n && n->sub >= round;
}
static void save_ent_fill(const KVFSNode* e, KVFSSaveEnt* o) {
    const KVFSNode* n = e->link_to ? e->link_to : e;
    o->id = n;
    o->type = (uint32_t)n->type;
    o->mode = n->perms.mode; o->uid = n->perms.uid; o->gid = n->perms.gid;
    o->mtime = n->modified; o->size = n->size;
    o->chg = n->chg > e->chg ? n->chg : e->chg;
    o->sub = n->sub > e->sub ? n->sub : e->sub;
    o->save_ino = e->save_ino; o->save_serial = e->save_serial;   // each name has its own inode
    uint32_t ino, serial;
    // bytes that are still on the store say themselves which inode is this file's
    o->on_store = n->lazy_kfs && !n->content && store_backing(n->link_target, &ino, &serial);
    if (o->on_store) { o->save_ino = ino; o->save_serial = serial; }
    o->media = n->type == KVFS_FILE && n->lazy_kfs && !n->content && n->link_target && lazy_is_media(n->link_target);
    kstrcpy(o->name, e->name, (int)sizeof(o->name));
}
bool KVFS::SaveEntry(const char* path, KVFSSaveEnt* out) {
    SpinLockCpuGuard guard(g_vfs_lock);
    const KVFSNode* n = Resolve_nolock(path);
    if (!n || !out) return false;
    save_ent_fill(n, out);
    return true;
}
KVFSSaveEnt* KVFS::SaveList(const char* path, int* count) {
    *count = -1;
    // the memory is taken without the lock, for a folder that may have grown meanwhile
    for (int turn = 0; turn < 8; turn++) {
        int cap = 0;
        {
            SpinLockCpuGuard guard(g_vfs_lock);
            const KVFSNode* n = Resolve_nolock(path);
            if (!n || !n->is_dir()) return nullptr;
            cap = n->child_count;
        }
        if (cap == 0) { *count = 0; return nullptr; }
        cap += 16;
        KVFSSaveEnt* out = (KVFSSaveEnt*)KernelHeap::Alloc((size_t)cap * sizeof(KVFSSaveEnt));
        if (!out) return nullptr;
        SpinLockCpuGuard guard(g_vfs_lock);
        const KVFSNode* n = Resolve_nolock(path);
        if (n && n->is_dir() && n->child_count <= cap) {
            int k = 0;
            for (int i = 0; i < n->child_count; i++) if (n->children[i]) save_ent_fill(n->children[i], &out[k++]);
            *count = k;
            return out;
        }
        KernelHeap::Free(out);
        if (!n) return nullptr;
    }
    return nullptr;
}
bool KVFS::SetSaved(const char* path, const void* id, uint32_t ino, uint32_t serial, bool same) {
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* e = EntryAt_nolock(path);
    if (!e) e = Resolve_nolock(path);
    if (!e || (id && id != (const void*)(e->link_to ? e->link_to : e))) return false;
    e->save_ino = ino; e->save_serial = serial;
    if (same) e->chg = 0;
    return true;
}
void KVFS::MarkChanged(const char* path) {
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* e = EntryAt_nolock(path);
    touch(e ? e : Resolve_nolock(path));
}
int KVFS::WriteStoreFile(const char* path, uint32_t size, uint32_t ino, uint32_t serial) {
    RamOnlyGuard guard("WriteStoreFile", path, __builtin_return_address(0));
    if (!path || !size || !ino) return KVFS_ERR_INVALID;
    KVFSNode* node = Resolve_nolock(path);
    if (!node) {
        int r = CreateFile_nolock(path);
        if (r != KVFS_OK) return r;
        node = Resolve_nolock(path);
        if (!node) return KVFS_ERR_NOT_FOUND;
    }
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    if (node->content && KernelHeap::IsValidBlock(node->content)) KernelHeap::Free(node->content);
    node->content = nullptr;
    node->content_capacity = 0;
    node->size = size;
    node->lazy_kfs = true;
    node->clear_link();
    int k = 0;
    for (; kStorePrefix[k]; k++) node->link_target[k] = kStorePrefix[k];
    static const char HEX[] = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) node->link_target[k++] = HEX[(ino >> (4 * i)) & 0xF];
    for (int i = 7; i >= 0; i--) node->link_target[k++] = HEX[(serial >> (4 * i)) & 0xF];
    node->link_target[k] = 0;
    touch(node);
    node->save_ino = ino; node->save_serial = serial;
    return KVFS_OK;
}
static const int SAVE_ROOTS = 12;
static KVFSNode* g_save_root[SAVE_ROOTS];
static uint32_t g_store_moves = 0;
void KVFS::SetSaveRoots(const char* const* paths, int n) {
    SpinLockCpuGuard guard(g_vfs_lock);
    for (int i = 0; i < SAVE_ROOTS; i++) g_save_root[i] = i < n ? Resolve_nolock(paths[i]) : nullptr;
}
uint32_t KVFS::StoreMoves() { return __atomic_load_n(&g_store_moves, __ATOMIC_ACQUIRE); }
static bool in_save_root(const KVFSNode* n) {
    for (; n; n = n->parent) for (int i = 0; i < SAVE_ROOTS; i++) if (n == g_save_root[i]) return true;
    return false;
}
// every file below n that still reads from the store is read into ram; false: no memory
static bool keep_in_ram(KVFSNode* n, int depth) {
    if (n->is_dir()) {
        if (depth > 64) return false;
        for (int i = 0; i < n->child_count; i++)
            if (n->children[i] && !keep_in_ram(n->children[i], depth + 1)) return false;
        return true;
    }
    if (n->link_to) n = n->link_to;
    if (!n->lazy_kfs || n->content || !store_backing(n->link_target, nullptr, nullptr)) return true;
    return materialize_nolock(n) != nullptr;
}

uint64_t KVFS::KeepNameless() {
    uint64_t bytes = 0;
    for (int i = 0; i < KVFS_ORPHANS; i++) {
        SpinLockCpuGuard guard(g_vfs_lock);
        KVFSNode* n = g_orphans[i];
        if (!n || !n->lazy_kfs || n->content || !store_backing(n->link_target, nullptr, nullptr)) continue;
        if (materialize_nolock(n)) bytes += n->size;
    }
    return bytes;
}

int KVFS::ReadAt(KVFSNode* node, uint32_t off, uint32_t len, void* buf) {
    char backing[32];
    {
        SpinLockCpuGuard guard(g_vfs_lock);
        VfsHoldMark mark;
        if (!node || !buf || len == 0) return 0;
        if (off >= node->size) return 0;
        uint32_t avail = node->size - off;
        if (len > avail) len = avail;
        if (node->lazy_kfs && !node->content) {
            mark.on = true;
            if (!lazy_take_backing(node, backing)) {
                int64_t got = lazy_read(node->link_target, off, buf, len);
                return got < 0 ? -1 : (int)got;
            }
        } else {
            if (node->content) kmemcpy(buf, node->content + off, len);
            return (int)len;
        }
    }
    return lazy_read_irqoff(backing, off, buf, len);
}

int KVFS::ReadHandleAt(int fd, uint32_t off, uint32_t len, void* buf, const void* expect) {
    char backing[32];
    {
        SpinLockCpuGuard guard(g_vfs_lock);
        VfsHoldMark mark;
        if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return -1;
        KVFSNode* node = fds[fd].node;
        if (!node || node->is_dir()) return -1;
        if (expect && (const void*)node != expect) return -1;
        if (!buf || len == 0 || off >= node->size) return 0;
        uint32_t avail = node->size - off;
        if (len > avail) len = avail;
        if (node->lazy_kfs && !node->content) {
            mark.on = true;
            if (!lazy_take_backing(node, backing)) {
                int64_t got = lazy_read(node->link_target, off, buf, len);
                return got < 0 ? -1 : (int)got;
            }
        } else {
            if (!node->content) return 0;
            kmemcpy(buf, node->content + off, len);
            return (int)len;
        }
    }
    return lazy_read_irqoff(backing, off, buf, len);
}

bool KVFS::HandleInfo(int fd, const void** node_id, uint32_t* size, bool* lazy, uint64_t* ver, bool keep) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return false;
    KVFSNode* node = fds[fd].node;
    if (!node || node->is_dir()) return false;
    if (node_id) *node_id = (const void*)node;
    if (size) *size = node->size;
    if (lazy) *lazy = node->lazy_kfs && !node->content;
    if (ver) *ver = node->dev_read ? 0 : node->ver;
    if (keep) node->kept = true;
    return true;
}

int KVFS::ReadLazyPath(const char* kfs_path, uint32_t off, uint32_t len, void* buf) {
    SpinLockCpuGuard guard(g_vfs_lock);   // the kfs reader keeps its old serialization
    if (!kfs_path || !kfs_path[0] || !buf || len == 0) return 0;
    int64_t got = lazy_read(kfs_path, off, buf, len);
    return got < 0 ? -1 : (int)got;
}

bool KVFS::FdIsLazy(int fd) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return false;
    KVFSNode* node = fds[fd].node;
    return node && !node->dev_read && node->lazy_kfs && !node->content;
}

bool KVFS::LazyBacking(int fd, const char* kfs_path) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return false;
    KVFSNode* node = fds[fd].node;
    return node && node->lazy_kfs && !node->content && kstreq(node->link_target, kfs_path);
}

bool KVFS::FdIsDevice(int fd) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return true;
    KVFSNode* node = fds[fd].node;
    return !node || node->dev_read || node->dev_write;
}

void* KVFS::AllocLazyContent(uint32_t size, uint32_t* cap_out) {
    uint32_t cap = kvfs_grow_cap(0, size);
    void* b = kvfs_heap_alloc(cap);
    if (cap_out) *cap_out = b ? cap : 0;
    return b;
}

bool KVFS::AdoptLazyContent(KVFSNode* node, const char* kfs_path, uint32_t size, void* buf, uint32_t cap) {
    if (!buf) return false;
    SpinLockCpuGuard guard(g_vfs_lock);
    bool same = node && !node->is_dir() && node->lazy_kfs && !node->content &&
                node->size == size && cap >= size && kfs_path;
    for (int i = 0; same && i < KVFS_MAX_PATH; i++) {
        if (node->link_target[i] != kfs_path[i]) same = false;
        if (!kfs_path[i]) break;
    }
    if (!same) { KernelHeap::Free(buf); return false; }
    node->content = (uint8_t*)buf;
    node->content_capacity = cap;
    node->lazy_kfs = false;
    node->clear_link();
    return true;
}

uint8_t* KVFS::Materialize(KVFSNode* node) {
    SpinLockCpuGuard guard(g_vfs_lock);
    return materialize_nolock(node);
}

int KVFS::WriteLazyFile(const char* path, uint32_t size) {
    RamOnlyGuard guard("WriteLazyFile", path, __builtin_return_address(0));
    if (!path) return KVFS_ERR_INVALID;
    if (kstrlen(path) >= KVFS_MAX_PATH) return KVFS_ERR_INVALID;
    KVFSNode* node = Resolve_nolock(path);
    if (!node) {
        int r = CreateFile_nolock(path);
        if (r != KVFS_OK) return r;
        node = Resolve_nolock(path);
        if (!node) return KVFS_ERR_NOT_FOUND;
    }
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    if (node->content && KernelHeap::IsValidBlock(node->content)) KernelHeap::Free(node->content);
    node->content = nullptr;
    node->content_capacity = 0;
    node->size = size;
    node->lazy_kfs = size > 0;
    if (!node->set_link(path)) return KVFS_ERR_NO_MEM;
    touch(node);
    return KVFS_OK;
}

// a file whose bytes stay in the KURONO fat32 root (name83, 11 chars) until read:
// the pack copy of a user program or runtime asset. like WriteLazyFile, but the
// backing is "root:" + the 8.3 name instead of a KFS path. a write materializes it
// into the heap first (every write path already does that for lazy nodes).
int KVFS::WriteRootLazyFile(const char* path, const char* name83, uint32_t size) {
    RamOnlyGuard guard("WriteRootLazyFile", path, __builtin_return_address(0));
    if (!path || !name83 || size == 0) return KVFS_ERR_INVALID;
    if (kstrlen(path) >= KVFS_MAX_PATH) return KVFS_ERR_INVALID;
    KVFSNode* node = Resolve_nolock(path);
    if (!node) {
        int r = CreateFile_nolock(path);
        if (r != KVFS_OK) return r;
        node = Resolve_nolock(path);
        if (!node) return KVFS_ERR_NOT_FOUND;
    }
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    if (node->content && KernelHeap::IsValidBlock(node->content)) KernelHeap::Free(node->content);
    node->content = nullptr;
    node->content_capacity = 0;
    node->size = size;
    node->lazy_kfs = true;
    node->clear_link();
    int k = 0;
    for (; kRootPrefix[k]; k++) node->link_target[k] = kRootPrefix[k];
    for (int i = 0; i < 11; i++) node->link_target[k++] = name83[i];
    new_ver(node);
    node->link_target[k] = 0;
    node->modified = kvfs_now();
    // the pack's programs and libraries (8.3 extension ELF or SO)
    if (node->perms.mode == 0644 && ((name83[8] == 'E' && name83[9] == 'L' && name83[10] == 'F') ||
                                     (name83[8] == 'S' && name83[9] == 'O' && name83[10] == ' ')))
        node->perms.mode = 0755;
    return KVFS_OK;
}

int KVFS::WriteMediaFile(const char* path, uint32_t first_cluster, uint32_t size) {
    RamOnlyGuard guard("WriteMediaFile", path, __builtin_return_address(0));
    if (!path || !size || first_cluster < 2 || kstrlen(path) >= KVFS_MAX_PATH) return KVFS_ERR_INVALID;
    if (Resolve_nolock(path)) return KVFS_ERR_EXISTS;   // a file of the user's own wins
    int r = CreateFile_nolock(path);
    if (r != KVFS_OK) return r;
    KVFSNode* node = Resolve_nolock(path);
    if (!node) return KVFS_ERR_NOT_FOUND;
    node->size = size;
    node->lazy_kfs = true;
    node->clear_link();
    int k = 0;
    for (const char* p = "media:"; *p; p++) node->link_target[k++] = *p;
    new_ver(node);
    for (int i = 0; i < 8; i++) node->link_target[k++] = "0123456789abcdef"[(first_cluster >> (28 - 4 * i)) & 15];
    for (int i = 0; i < 8; i++) node->link_target[k++] = "0123456789abcdef"[(size >> (28 - 4 * i)) & 15];
    node->link_target[k] = 0;
    node->modified = kvfs_now();
    node->perms.mode = 0444;
    node->perms.uid = 1000; node->perms.gid = 1000;
    return KVFS_OK;
}

bool KVFS::IsMedia(const char* path) {
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* node = Resolve_nolock(path);
    return node && node->lazy_kfs && !node->content && node->link_target && lazy_is_media(node->link_target);
}

// a member of a tar that lives in the KURONO fat32 root: the node's bytes are
// [tar_off, tar_off+size) of name83. the archive itself is not held in ram, so
// unpacking it costs one node per member and no content at all. a write
// materializes the slice into the heap first, like every other lazy node.
int KVFS::WriteRootTarSliceFile(const char* path, const char* name83, uint32_t tar_off, uint32_t size) {
    RamOnlyGuard guard("WriteRootTarSliceFile", path, __builtin_return_address(0));
    if (!path || !name83 || size == 0) return KVFS_ERR_INVALID;
    if (kstrlen(path) >= KVFS_MAX_PATH) return KVFS_ERR_INVALID;
    KVFSNode* node = Resolve_nolock(path);
    if (!node) {
        int r = CreateFile_nolock(path);
        if (r != KVFS_OK) return r;
        node = Resolve_nolock(path);
        if (!node) return KVFS_ERR_NOT_FOUND;
    }
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    if (node->content && KernelHeap::IsValidBlock(node->content)) KernelHeap::Free(node->content);
    node->content = nullptr;
    node->content_capacity = 0;
    node->size = size;
    node->lazy_kfs = true;
    node->clear_link();
    int k = 0;
    for (; kTarPrefix[k]; k++) node->link_target[k] = kTarPrefix[k];
    new_ver(node);
    for (int i = 0; i < 11; i++) node->link_target[k++] = name83[i];
    static const char HEX[] = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) node->link_target[k++] = HEX[(tar_off >> (4 * i)) & 0xF];
    node->link_target[k] = 0;
    node->modified = kvfs_now();
    {   // the bytes are not read here: a name with no extension, or a .so, is a program
        bool dot = false, so = false;
        for (const char* c = node->name; *c; c++)
            if (*c == '.') { dot = true; if (c[1] == 's' && c[2] == 'o' && (c[3] == 0 || c[3] == '.')) so = true; }
        const bool bin = path[0] == '/' && path[1] == 's' && path[2] == 'y' && path[3] == 's' && path[4] == 't' &&
                         path[5] == 'e' && path[6] == 'm' && path[7] == '/' && path[8] == 'b' && path[9] == 'i' &&
                         path[10] == 'n' && path[11] == '/';   // the recovery tools (fsck.fat)
        if (node->perms.mode == 0644 && (!dot || so || bin)) node->perms.mode = 0755;
    }
    return KVFS_OK;
}

int KVFS::ReadFileAt(const char* path, uint32_t offset, void* buf, uint32_t len) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        Ext4Inode in;
        if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return KVFS_ERR_NOT_FOUND;
        if (kvfs_e4_is_dir(in)) return KVFS_ERR_IS_DIR;
        uint64_t sz = kvfs_e4_size(in);
        if (offset >= sz || !buf || !len) return 0;
        uint32_t n = (uint64_t)len < sz - offset ? len : (uint32_t)(sz - offset);
        int fd = MountTable::VolOpen(mp.m, mp.rest, 1);
        if (fd < 0) return KVFS_ERR_NOT_FOUND;
        uint32_t gen = MountTable::VolHandleGen(mp.m, fd);
        int r = kvfs_vol_pread_k(mp.m, fd, gen, offset, buf, n);
        MountTable::VolCloseFd(mp.m, fd, gen);
        return r;
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* node = Resolve_nolock(path);
    if (!node) return KVFS_ERR_NOT_FOUND;
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    if (offset >= node->size || !buf || !len) return 0;
    uint32_t n = node->size - offset < len ? node->size - offset : len;
    if (node->lazy_kfs && !node->content) {
        int64_t got = lazy_read(node->link_target, offset, buf, n);
        return got < 0 ? -1 : (int)got;
    }
    if (!node->content) return 0;
    kmemcpy(buf, node->content + offset, n);
    return (int)n;
}

int KVFS::WriteFileAtRaw(const char* path, uint32_t offset, const void* data, uint32_t len) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        Ext4Inode in;
        if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return KVFS_ERR_NOT_FOUND;
        if (kvfs_e4_is_dir(in)) return KVFS_ERR_IS_DIR;
        uint64_t sz = kvfs_e4_size(in);
        if ((uint64_t)offset > sz || (uint64_t)len > sz - offset) return -1;
        int fd = MountTable::VolOpen(mp.m, mp.rest, 3);
        if (fd < 0) return -1;
        uint32_t gen = MountTable::VolHandleGen(mp.m, fd);
        int r = len ? kvfs_vol_pwrite_k(mp.m, fd, gen, false, offset, data, len, false) : 0;
        MountTable::VolCloseFd(mp.m, fd, gen);
        if (r < 0) return -1;
        return (int)len;
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* node = Resolve_nolock(path);
    if (!node) return KVFS_ERR_NOT_FOUND;
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    // the saved bytes could not be read: a write now would put zeros over the rest of them
    if (node->lazy_kfs && !materialize_nolock(node) && node->lazy_kfs) return KVFS_ERR_NO_MEM;
    // only an owned heap copy is written in place; borrowed images stay read-only
    if (!node->content || node->content_capacity == 0 || !KernelHeap::IsValidBlock(node->content)) return -1;
    if (offset > node->size || len > node->size - offset) return -1;
    kmemcpy(node->content + offset, data, len);
    node->modified = kvfs_now();
    touch(node);
    return (int)len;
}

int KVFS::ReadFileRaw(const char* path, void* buf, uint32_t max_len) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) return kvfs_vol_read_file_h(mp.m, mp.rest, buf, max_len);
    SpinLockCpuGuard guard(g_vfs_lock);
    return ReadFile_nolock(path, buf, max_len);
}

int KVFS::ReadFile_nolock(const char* path, void* buf, uint32_t max_len) {
    KVFSNode* node = Resolve_nolock(path);
    if (!node) return KVFS_ERR_NOT_FOUND;
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    uint32_t to_read = node->size < max_len ? node->size : max_len;
    if (node->lazy_kfs && !node->content && to_read > 0 && buf) {
        int64_t got = lazy_read(node->link_target, 0, buf, to_read);
        return got < 0 ? -1 : (int)got;
    }
    if (node->content && to_read > 0 && buf)
        kmemcpy(buf, node->content, to_read);
    return (int)to_read;
}

// media nodes under /home/user/Videos or Music point into the KURONO partition's MEDIA
// folder on FAT32. delete and rename have to reach that folder, or the name would come
// back at the next start from MediaScan.
static bool kv_media_rel_from_path(const char* full, char* out, int cap, int* kind_out = nullptr) {
    static const char* const pre[] = {
        "/home/user/Videos/", "/home/user/Music/",
        "/kurono/home/user/Videos/", "/kurono/home/user/Music/",
        "/kurono/user/home/user/Videos/", "/kurono/user/home/user/Music/",
    };
    const char* rest = nullptr;
    int kind = 0;
    for (int i = 0; i < 6 && !rest; i++) {
        const char* p = pre[i];
        int k = 0;
        while (p[k] && full[k] == p[k]) k++;
        if (!p[k] && full[0] == '/' && k > 0) { rest = full + k; kind = (i & 1) ? 2 : 1; }
    }
    if (!rest || !rest[0]) return false;
    int n = 0;
    for (int i = 0; rest[i]; i++) {
        if (n >= cap - 1) return false;
        out[n++] = rest[i];
    }
    out[n] = 0;
    if (kind_out) *kind_out = kind;
    return true;
}

static bool kv_media_rel_same_parent(const char* a, const char* b) {
    int ai = -1, bi = -1;
    for (int i = 0; a[i]; i++) if (a[i] == '/') ai = i;
    for (int i = 0; b[i]; i++) if (b[i] == '/') bi = i;
    if (ai < 0 || bi < 0) return ai == bi;
    if (ai != bi) return false;
    for (int i = 0; i <= ai; i++) if (a[i] != b[i]) return false;
    return true;
}

// 0 not media (or on a mounted volume), 1 media with rel (and full path, kind) filled,
// -1 media that cannot be mapped back to MEDIA/<rel>.
static int kv_media_lookup(const char* path, char* rel, int cap, char* full_out = nullptr,
                           int fcap = 0, int* kind_out = nullptr) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, false, &mp);
        if (mr != 0) return 0;   // mounted or bad path: the volume owns it, not a kvfs media node
    }
    KVFSStatInfo si;
    if (KVFS::StatInfo(path, &si, true) != KVFS_OK || si.type != KVFS_FILE) return 0;
    if (!KVFS::IsMedia(path)) return 0;
    char full[KVFS_MAX_PATH];
    if (!KVFS::CanonPath(path, full, KVFS_MAX_PATH, false, nullptr)) return -1;
    if (!kv_media_rel_from_path(full, rel, cap, kind_out)) return -1;
    if (full_out && fcap > 0) {
        int k = 0;
        while (full[k] && k < fcap - 1) { full_out[k] = full[k]; k++; }
        full_out[k] = 0;
    }
    return 1;
}

static int kv_media_err(int r) {
    switch (r) {
        case 0: return KVFS_OK;
        case 2: return KVFS_ERR_NOT_FOUND;
        case 6: return KVFS_ERR_FULL;
        case 7: return KVFS_ERR_EXISTS;
        case 8: return KVFS_ERR_INVALID;
        default: return KVFS_ERR_PERM;
    }
}

// a path under Videos or Music (the folders the KURONO MEDIA tree is shown in), with or
// without a trailing part. rel is "" for the Videos/Music folder itself.
static bool kv_media_rel_any(const char* full, char* out, int cap, int* kind_out) {
    static const char* const pre[] = {
        "/home/user/Videos", "/home/user/Music",
        "/kurono/home/user/Videos", "/kurono/home/user/Music",
        "/kurono/user/home/user/Videos", "/kurono/user/home/user/Music",
    };
    for (int i = 0; i < 6; i++) {
        const char* p = pre[i];
        int k = 0;
        while (p[k] && full[k] == p[k]) k++;
        if (p[k]) continue;
        if (full[k] != 0 && full[k] != '/') continue;
        const char* rest = full + k;
        if (*rest == '/') rest++;
        int n = 0;
        while (rest[n] && n < cap - 1) { out[n] = rest[n]; n++; }
        out[n] = 0;
        if (rest[n]) return false;
        if (kind_out) *kind_out = (i & 1) ? 2 : 1;
        return true;
    }
    return false;
}

static bool kv_media_dir_path(const char* path, char* full, int fcap, char* rel, int rcap, int* kind) {
    {
        KMountPath mp;
        if (kvfs_mount_lookup(path, false, &mp) != 0) return false;
    }
    if (!KVFS::CanonPath(path, full, fcap, false, nullptr)) return false;
    return kv_media_rel_any(full, rel, rcap, kind);
}

// a folder delete checks the whole tree for a clip in use before changing anything
static int kv_media_check_use(const char* path, int depth) {
    if (depth > 32) return KVFS_ERR_INVALID;
    int start = 0;
    for (;;) {
        KVFSEntry ent[4];
        int next = 0;
        int got = KVFS::ListNode(path, start, ent, 4, &next, nullptr, nullptr);
        if (got < 0) return got;
        if (got == 0) break;
        for (int i = 0; i < got; i++) {
            PathBuf cp;
            if (!cp.ok()) return KVFS_ERR_NO_MEM;
            kstrcpy(cp, path, KVFS_MAX_PATH);
            kstrcat(cp, "/", KVFS_MAX_PATH);
            kstrcat(cp, ent[i].name, KVFS_MAX_PATH);
            bool d = (ent[i].type == KVFS_DIR || ent[i].type == KVFS_MOUNTPOINT);
            if (d) {
                int r = kv_media_check_use(cp, depth + 1);
                if (r != KVFS_OK) return r;
            } else if (ent[i].type == KVFS_FILE && KVFS::IsMedia(cp) && KVFS::MediaInUse(cp)) {
                return KVFS_ERR_BUSY;
            }
        }
        if (next <= start) break;
        start = next;
    }
    return KVFS_OK;
}

// remove a folder's media files and then its folders from the FAT32 MEDIA tree, children first.
// the caller has not taken g_vfs_lock: DiskLog does disk I/O and waits.
static int kv_media_rmtree(const char* path, const char* rel, int depth) {
    if (depth > 32) return KVFS_ERR_INVALID;
    int start = 0;
    for (;;) {
        KVFSEntry ent[4];
        int next = 0;
        int got = KVFS::ListNode(path, start, ent, 4, &next, nullptr, nullptr);
        if (got < 0) return got;
        if (got == 0) break;
        for (int i = 0; i < got; i++) {
            PathBuf cp, cr;
            if (!cp.ok() || !cr.ok()) return KVFS_ERR_NO_MEM;
            kstrcpy(cp, path, KVFS_MAX_PATH);
            kstrcat(cp, "/", KVFS_MAX_PATH);
            kstrcat(cp, ent[i].name, KVFS_MAX_PATH);
            if (rel[0]) { kstrcpy(cr, rel, KVFS_MAX_PATH); kstrcat(cr, "/", KVFS_MAX_PATH); }
            else cr[0] = 0;
            kstrcat(cr, ent[i].name, KVFS_MAX_PATH);
            bool d = (ent[i].type == KVFS_DIR || ent[i].type == KVFS_MOUNTPOINT);
            if (d) {
                int r = kv_media_rmtree(cp, cr, depth + 1);
                if (r != KVFS_OK) return r;
            } else if (ent[i].type == KVFS_FILE) {
                if (KVFS::IsMedia(cp)) {
                    if (KVFS::MediaInUse(cp)) return KVFS_ERR_BUSY;
                    int mr = DiskLog::MediaRemove(cr);
                    if (mr != 0 && mr != 2) return kv_media_err(mr);
                    int ur = KVFS::Unlink(cp);   // the RAM name goes with its file
                    if (ur != KVFS_OK && ur != KVFS_ERR_NOT_FOUND) return ur;
                }
            }
        }
        if (next <= start) break;
        start = next;
    }
    if (rel[0]) {
        int mr = DiskLog::MediaRemove(rel);
        if (mr != 0 && mr != 2) return kv_media_err(mr);
    }
    return KVFS_OK;
}

bool KVFS::MediaInUse(const char* path) {
    if (!path) return false;
    bool open = false;
    {
        SpinLockCpuGuard guard(g_vfs_lock);
        KVFSNode* n = Resolve_nolock(path);
        if (n) {
            for (int i = 0; i < KVFS_MAX_FDS; i++) {
                if (fds[i].open && fds[i].node == n) { open = true; break; }
            }
        }
    }
    if (open) return true;
    return DenjiApp::IsUsingPath(path);
}

int KVFS::UnlinkRaw(const char* path) {
    {
        char rel[KVFS_MAX_PATH];
        int ms = kv_media_lookup(path, rel, (int)sizeof(rel));
        if (ms < 0) {
            SerialLogger::Log("[media] delete refused: the file is not under Videos or Music\r\n");
            return KVFS_ERR_PERM;
        }
        if (ms > 0) {
            if (MediaInUse(path)) return KVFS_ERR_BUSY;
            int mr = DiskLog::MediaRemove(rel);
            if (mr != 0 && mr != 2) {
                SerialLogger::Log("[media] delete refused (see disklog) rc=");
                SerialLogger::LogDec(mr);
                SerialLogger::Log("\r\n");
                return kv_media_err(mr);
            }
        }
    }
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, false, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        int r = MountTable::VolUnlink(mp.m, mp.rest);
        return r == 0 ? KVFS_OK : kvfs_e4_err(r);
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    return Unlink_nolock(path);
}

// an open file leaves the tree and Close frees it with its last fd. the table only lists
// them for KeepNameless: one that does not fit still lives until then
void KVFS::DetachOpen_nolock(KVFSNode* node) {
    if (!node || !node->parent) return;   // already detached: an open twice is one node
    int i = 0;
    while (i < (int)Limits::Cap(Limits::ORPHANS) && g_orphans[i]) i++;
    if (i < (int)Limits::Cap(Limits::ORPHANS)) {
        Limits::Used(Limits::ORPHANS, (uint32_t)i + 1);
        g_orphans[i] = node;
    } else Limits::Full(Limits::ORPHANS);
    node->parent->remove_child(node->name);
    node->parent = nullptr;
}

int KVFS::Unlink_nolock(const char* path) {
    // unlink removes the directory entry itself, which for a symlink is the link, not
    // its target. following it made rm link delete the real file.
    KVFSNode* node = nullptr;
    {
        PathBuf norm;
        if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;
        int len = kstrlen(norm);
        while (len > 1 && norm[len - 1] == '/') norm[--len] = 0;
        int last = -1;
        for (int i = len - 1; i >= 0; i--) if (norm[i] == '/') { last = i; break; }
        const char* name = last >= 0 ? norm + last + 1 : norm;
        if (last < 0 || len <= 1 || kstreq(name, ".") || kstreq(name, "..")) {
            node = ResolvePath_nolock(norm, nullptr);
        } else {
            PathBuf parent;
            if (last == 0) { parent[0] = '/'; parent[1] = 0; }
            else { for (int i = 0; i < last; i++) parent[i] = norm[i]; parent[last] = 0; }
            KVFSNode* dir = ResolvePath_nolock(parent, nullptr);
            node = (dir && dir->is_dir()) ? dir->find_entry(name) : nullptr;
        }
    }
    if (!node) return KVFS_ERR_NOT_FOUND;
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    if (!node->parent) return KVFS_ERR_PERM;
    if (node->is_linked()) {   // other names remain: only this one goes
        DropLinkedEntry_nolock(node);
        return KVFS_OK;
    }
    // an unlinked file stays readable through its open fds until the last close. the
    // node lives in a small orphan table, and a full table falls back to close-and-free.
    bool open_fd = false;
    for (int i = 0; i < KVFS_MAX_FDS && !open_fd; i++)
        if (fds[i].open && fds[i].node == node) open_fd = true;
    if (open_fd && g_unlink_open_keep) {
        DetachOpen_nolock(node);
        PathCacheInvalidate();
        return KVFS_OK;
    }
    // close any fds that reference this node to prevent UAF
    for (int i = 0; i < KVFS_MAX_FDS; i++) {
        if (fds[i].open && fds[i].node == node) fds[i].node = nullptr;   // taken until its holder closes it
    }
    KVFSNode* p = node->parent;
    p->remove_child(node->name);
    FreeNode(node);
    PathCacheInvalidate();
    return KVFS_OK;
}

// a read/write of a USER buffer must not copy user memory while g_vfs_lock is
// held: a demand fault there takes mm_lock under vfs (LOCK_ORDER inversion, and a
// real ABBA once mm is elided). user buffers go through a kernel bounce under the
// lock; the user copy runs with vfs released. kurono.kls.kvfsbounce=global puts
// the old in-lock copy back.
bool ls_boot_flag(const char* token);   // ls_internal.h CORE section, linux_syscall.cpp
static int g_kvfs_bounce = -1;          // -1 unknown, 1 = revert flag set
static const uint32_t KVFS_BOUNCE_MAX = 32768;
static bool kvfs_bounce_off() {
    if (g_kvfs_bounce < 0) g_kvfs_bounce = ls_boot_flag("kurono.kls.kvfsbounce=global") ? 1 : 0;
    return g_kvfs_bounce != 0;
}
// user-half pointer. a low kernel identity pointer would also take the bounce
// path, which still copies correctly (plain memcpy outside the lock), so a
// misjudged buffer costs a bounce, never correctness.
static inline bool kvfs_user_buf(const void* p, uint32_t len) {
    return p && len && ((uint64_t)(uintptr_t)p < 0x0000800000000000ULL);
}

int KVFS::Open(const char* path, uint8_t flags) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) {
        Ext4Inode in;
        bool exists = MountTable::VolStat(mp.m, mp.rest, &in) == 0;
        if (exists && kvfs_e4_is_dir(in)) return KVFS_ERR_IS_DIR;
        if (!exists && (flags & 2)) {
            int es = kvfs_vol_ensure_dirs(mp.m, mp.rest);
            if (es != KVFS_OK) return es;
            int cr = MountTable::VolCreateFile(mp.m, mp.rest, 0644);
            if (cr != 0 && cr != -17) return kvfs_e4_err(cr);
        } else if (!exists) {
            return KVFS_ERR_NOT_FOUND;
        }
        uint8_t ef = flags & 3;
        if (!ef) ef = 1;
        int e4fd = MountTable::VolOpen(mp.m, mp.rest, ef);
        if (e4fd < 0) return KVFS_ERR_NOT_FOUND;
        uint32_t e4gen = MountTable::VolHandleGen(mp.m, e4fd);
        uint32_t ino = 0;
        MountTable::VolLookupIno(mp.m, mp.rest, &ino);
        uint32_t start_off = 0;
        if (flags & 4) {
            if (MountTable::VolStat(mp.m, mp.rest, &in) == 0)
                start_off = (uint32_t)kvfs_e4_size(in);
        }
        int slot = -1;
        {
            SpinLockCpuGuard guard(g_vfs_lock);
            for (int i = 3; i < (int)Limits::Cap(Limits::KVFS_FDS); i++) {
                if (!fds[i].open) {
                    // allocate the path first: a failed allocation must not leave a closed slot
                    // returned as a live fd, nor consume its limit slot.
                    char* mpath = (char*)KernelHeap::Alloc((size_t)kstrlen(mp.rest) + 1);
                    if (!mpath) continue;
                    kstrcpy(mpath, mp.rest, (int)kstrlen(mp.rest) + 1);
                    slot = i;
                    Limits::Used(Limits::KVFS_FDS, (uint32_t)i + 1);
                    KVFSFileDesc& d = fds[i];
                    kmemset(&d, 0, sizeof(d));
                    d.node = nullptr;
                    d.offset = start_off;
                    d.flags = flags;
                    d.open = true;
                    d.refs = 1;
                    d.mount = true;
                    d.e4fd = e4fd;
                    d.e4gen = e4gen;
                    d.mount_dev = mp.m.st_dev;
                    d.mount_ino = ino;
                    d.mount_eid = mp.entry_id;
                    d.mount_flags = mp.m.flags;
                    d.mount_vp = mp.m.vol;
                    d.mpath = mpath;
                    break;
                }
            }
        }
        if (slot < 0) {
            Limits::Full(Limits::KVFS_FDS);
            MountTable::VolCloseFd(mp.m, e4fd, e4gen);
            return KVFS_ERR_NO_FD;
        }
        // the mount pin moves into the KVFS fd (released on last close)
        mp.hit = false;
        return slot;
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* node = Resolve_nolock(path);
    if (!node) {
        if (flags & 2) {
            int r = CreateFile_nolock(path);
            if (r != KVFS_OK) return r;
            node = Resolve_nolock(path);
            if (!node) return KVFS_ERR_NOT_FOUND;
        } else {
            return KVFS_ERR_NOT_FOUND;
        }
    }
    if (node->is_dir()) return KVFS_ERR_IS_DIR;
    for (int i = 3; i < (int)Limits::Cap(Limits::KVFS_FDS); i++) {
        if (!fds[i].open) {
            Limits::Used(Limits::KVFS_FDS, (uint32_t)i + 1);
            fds[i].node = node;
            fds[i].offset = (flags & 4) ? node->size : 0;
            fds[i].flags = flags;
            fds[i].open = true;
            fds[i].refs = 1;
            return i;
        }
    }
    Limits::Full(Limits::KVFS_FDS);
    return KVFS_ERR_NO_FD;
}

int KVFS::Read_nolock(int fd, void* buf, uint32_t len) {
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
    KVFSNode* node = fds[fd].node;
    if (!node) return KVFS_ERR_INVALID;

    if (node->dev_read) {
        int r = node->dev_read(node, fds[fd].offset, len, (uint8_t*)buf);
        if (r > 0) fds[fd].offset += (uint32_t)r;
        return r;
    }
    uint32_t avail = node->size > fds[fd].offset ? node->size - fds[fd].offset : 0;
    uint32_t to_read = len < avail ? len : avail;
    if (node->lazy_kfs && !node->content && to_read > 0 && buf) {
        int64_t got = lazy_read(node->link_target, fds[fd].offset, buf, to_read);
        if (got < 0) return -1;
        fds[fd].offset += (uint32_t)got;
        return (int)got;
    }
    if (!node->content) return 0;
    if (to_read > 0 && buf) kmemcpy(buf, node->content + fds[fd].offset, to_read);
    fds[fd].offset += to_read;
    return (int)to_read;
}

int KVFS::ReadRaw(int fd, void* buf, uint32_t len) {
    {
        KVFSFileDesc md;
        PathBuf mdpath;
        bool ism = false;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount) {
                md = fds[fd];
                if (md.mpath) { if (path_copy(mdpath, mdpath.cap, md.mpath)) md.mpath = mdpath; }
                ism = true;
            }
        }
        if (ism) {
            if (!buf || len == 0) return 0;
            KMountHit h = kvfs_md_hit(md);
            int r = kvfs_vol_pread_k(h, md.e4fd, md.e4gen, md.offset, buf, len);
            if (r > 0) {
                SpinLockCpuGuard g(g_vfs_lock);
                if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount &&
                    fds[fd].e4fd == md.e4fd)
                    fds[fd].offset = md.offset + (uint32_t)r;
            }
            return r;
        }
    }
    if (!kvfs_user_buf(buf, len) || kvfs_bounce_off()) {
        SpinLockCpuGuard guard(g_vfs_lock);
        return Read_nolock(fd, buf, len);
    }
    uint32_t bcap = len < KVFS_BOUNCE_MAX ? len : KVFS_BOUNCE_MAX;
    uint8_t* bounce = (uint8_t*)KernelHeap::Alloc(bcap);
    if (!bounce) return KVFS_ERR_NO_MEM;
    uint64_t done = 0;
    int last = 0;
    while (done < len) {
        uint32_t n = (uint32_t)(len - done) < bcap ? (uint32_t)(len - done) : bcap;
        int r;
        {
            SpinLockCpuGuard guard(g_vfs_lock);
            r = Read_nolock(fd, bounce, n);
        }
        if (r > 0) {
            // a sibling elided munmap must not remove the user buffer between the bounce and
            // this copy.
            { lsx::MmUserScope _um(KernelVMM::GetCurrentAddressSpace());
              kmemcpy((uint8_t*)buf + done, bounce, (uint32_t)r); }   // user copy, vfs released
            done += (uint64_t)r;
        }
        last = r;
        if (r <= 0 || (uint32_t)r < n) break;
    }
    KernelHeap::Free(bounce);
    return done ? (int)done : last;
}

int KVFS::Write_nolock(int fd, const void* buf, uint32_t len) {
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
    if (!(fds[fd].flags & 2)) return KVFS_ERR_PERM;
    KVFSNode* node = fds[fd].node;
    if (!node) return KVFS_ERR_INVALID;

    if (node->dev_write) {
        int r = node->dev_write(node, fds[fd].offset, len, (const uint8_t*)buf);
        if (r > 0) fds[fd].offset += (uint32_t)r;
        return r;
    }
    // the saved bytes could not be read: a write now would put zeros over the rest of them
    if (node->lazy_kfs && !materialize_nolock(node) && node->lazy_kfs) return KVFS_ERR_NO_MEM;

    // O_APPEND writes at the end of the file whatever lseek set, like the ram file's mounted sibling
    const uint32_t at = (fds[fd].flags & 4) ? node->size : fds[fd].offset;
    // a sum past 32 bits wrapped to a small number and the copy below ran over the heap
    if ((uint64_t)at + len > KVFS_RAM_FILE_MAX) return KVFS_ERR_NO_MEM;
    uint32_t write_end = at + len;
    if (!node->content || node->content_capacity < write_end) {
        // grow geometrically (amortized O(n)) instead of re-copying on every 4
        // kb boundary, which made a large file written in small fd chunks
        // O(n^2). zero only the newly-exposed tail (from the old size up) so a
        // write past the end keeps hole-fill semantics without re-zeroing bytes
        // we already hold.
        uint32_t new_cap = 0;
        uint64_t gt0 = Timer::GetRealMs64();   // [kvfsgrow]
        // room for all of the file: one that borrows its bytes (WriteFileStatic) has no capacity and is longer
        // than this write, and its bytes were copied behind a buffer made for the write alone
        uint8_t* new_buf = kvfs_grow_buf(node->content_capacity, write_end > node->size ? write_end : node->size, &new_cap);
        if (!new_buf) return KVFS_ERR_NO_MEM;
        uint64_t gt1 = Timer::GetRealMs64();
        uint32_t old_size = node->size, old_cap = node->content_capacity;
        if (node->content) {
            kmemcpy(new_buf, node->content, node->size);
            KernelHeap::Free(node->content);
            if (new_cap > node->size) kmemset(new_buf + node->size, 0, new_cap - node->size);
        } else {
            kmemset(new_buf, 0, new_cap);
        }
        node->content = new_buf;
        node->content_capacity = new_cap;
        uint64_t gt2 = Timer::GetRealMs64();
        // [kvfsgrow]: a content grow that took >= 10 ms (alloc vs copy+free+zero),
        // bounded. diagnostic for the kls-held file writes that stall the gui.
        static uint32_t s_grow_logs = 0;
        if (gt2 - gt0 >= 10 && s_grow_logs < 60) {
            s_grow_logs++;
            SerialLogger::Log("[kvfsgrow] alloc_ms="); SerialLogger::LogDec((int)(gt1 - gt0));
            SerialLogger::Log(" copy_ms="); SerialLogger::LogDec((int)(gt2 - gt1));
            SerialLogger::Log(" old_size="); SerialLogger::LogDec((int)old_size);
            SerialLogger::Log(" old_cap="); SerialLogger::LogDec((int)old_cap);
            SerialLogger::Log(" new_cap="); SerialLogger::LogDec((int)new_cap);
            SerialLogger::Log(" name="); SerialLogger::Log(node->name);
            SerialLogger::Log("\r\n");
        }
    }
    if (len > 0 && buf) kmemcpy(node->content + at, buf, len);
    fds[fd].offset = at + len;
    if (fds[fd].offset > node->size) node->size = fds[fd].offset;
    if (len) { node->modified = kvfs_now(); touch(node); }
    return (int)len;
}

int KVFS::WriteRaw(int fd, const void* buf, uint32_t len, bool user) {
    {
        KVFSFileDesc md;
        PathBuf mdpath;
        bool ism = false;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount) {
                if (!(fds[fd].flags & 2)) return KVFS_ERR_PERM;
                md = fds[fd];
                if (md.mpath) { if (path_copy(mdpath, mdpath.cap, md.mpath)) md.mpath = mdpath; }
                ism = true;
            }
        }
        if (ism) {
            if (len == 0) return 0;
            KMountHit h = kvfs_md_hit(md);
            bool app = (md.flags & 4) != 0;
            int r = kvfs_vol_pwrite_k(h, md.e4fd, md.e4gen, app, md.offset, buf, len, user);
            if (r > 0) {
                uint32_t newoff = md.offset + (uint32_t)r;
                if (app) {
                    Ext4Inode in;
                    if (MountTable::VolStat(h, md.mpath, &in) == 0)
                        newoff = (uint32_t)kvfs_e4_size(in);
                }
                SpinLockCpuGuard g(g_vfs_lock);
                if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount &&
                    fds[fd].e4fd == md.e4fd)
                    fds[fd].offset = newoff;
            }
            return r;
        }
    }
    if (!len || (!user && (!kvfs_user_buf(buf, len) || kvfs_bounce_off()))) {
        SpinLockCpuGuard guard(g_vfs_lock);
        return Write_nolock(fd, buf, len);
    }
    // answer EBADF/EPERM BEFORE touching the caller's buffer: a write to a
    // read-only kvfs fd must not fault on an unmapped user pointer (rev-b).
    {
        SpinLockCpuGuard guard(g_vfs_lock);
        if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
        if (!(fds[fd].flags & 2)) return KVFS_ERR_PERM;
    }
    uint32_t bcap = len < KVFS_BOUNCE_MAX ? len : KVFS_BOUNCE_MAX;
    uint8_t* bounce = (uint8_t*)KernelHeap::Alloc(bcap);
    if (!bounce) return KVFS_ERR_NO_MEM;
    uint64_t done = 0;
    int last = 0;
    while (done < len) {
        uint32_t n = (uint32_t)(len - done) < bcap ? (uint32_t)(len - done) : bcap;
        if (!kvfs_copy_in(bounce, (const uint8_t*)buf + done, n, user)) { last = KVFS_ERR_FAULT; break; }   // vfs released
        int r;
        {
            SpinLockCpuGuard guard(g_vfs_lock);
            r = Write_nolock(fd, bounce, n);
        }
        if (r > 0) done += (uint64_t)r;
        last = r;
        if (r <= 0 || (uint32_t)r < n) break;
    }
    KernelHeap::Free(bounce);
    return done ? (int)done : last;
}

int KVFS::Seek(int fd, int32_t offset, int whence) {
    {
        KVFSFileDesc md;
        PathBuf mdpath;
        bool ism = false;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount) {
                md = fds[fd];
                if (md.mpath) { if (path_copy(mdpath, mdpath.cap, md.mpath)) md.mpath = mdpath; }
                ism = true;
            }
        }
        if (ism) {
            KMountHit h = kvfs_md_hit(md);
            int64_t base = 0;
            if (whence == 0) base = 0;
            else if (whence == 1) base = md.offset;
            else if (whence == 2) {
                Ext4Inode in;
                if (MountTable::VolStat(h, md.mpath, &in) != 0) return KVFS_ERR_INVALID;
                base = (int64_t)kvfs_e4_size(in);
            } else return KVFS_ERR_INVALID;
            int64_t no = base + (int64_t)offset;
            if (no < 0) no = 0;
            if (no > 0xFFFFFFFFll) no = 0xFFFFFFFFll;
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount &&
                fds[fd].e4fd == md.e4fd)
                fds[fd].offset = (uint32_t)no;
            return (int)no;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
    KVFSNode* node = fds[fd].node;
    if (!node) return KVFS_ERR_INVALID;
    int32_t new_off;
    switch (whence) {
        case 0: new_off = offset; break;
        case 1: new_off = (int32_t)fds[fd].offset + offset; break;
        case 2: new_off = (int32_t)node->size + offset; break;
        default: return KVFS_ERR_INVALID;
    }
    if (new_off < 0) new_off = 0;
    fds[fd].offset = (uint32_t)new_off;
    return (int)fds[fd].offset;
}

int KVFS::TruncateRaw(const char* path, uint32_t size) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return mr;
        if (mr > 0) {
            int r = MountTable::VolTruncatePath(mp.m, mp.rest, (uint64_t)size);
            return r == 0 ? KVFS_OK : kvfs_e4_err(r);
        }
    }
    {
        SpinLockCpuGuard guard(g_vfs_lock);
        KVFSNode* n = Resolve_nolock(path);
        if (!n) return KVFS_ERR_NOT_FOUND;
        if (n->is_dir()) return KVFS_ERR_IS_DIR;
        if (size <= n->size) {
            // the buffer stays (a borrowed image keeps pointing at its blob); only
            // the size changes, and stale bytes past it are cleared where we own
            // the buffer so a later write with a gap reads zeros
            if (n->content && n->content_capacity > size) {
                uint32_t end = n->size < n->content_capacity ? n->size : n->content_capacity;
                for (uint32_t i = size; i < end; i++) n->content[i] = 0;
            }
            if (n->size != size) touch(n);
            n->size = size;
            return KVFS_OK;
        }
        // grow: the new part reads as zeros. this wrote through WriteFileAt, which never
        // goes past the end, so no file could be grown.
        if (n->dev_read || n->dev_write) return KVFS_ERR_INVALID;
        // the saved bytes could not be read: a write now would put zeros over the rest of them
        if (n->lazy_kfs && !materialize_nolock(n) && n->lazy_kfs) return KVFS_ERR_NO_MEM;
        if (!n->content || n->content_capacity < size) {
            uint32_t cap = 0;
            uint8_t* nb = kvfs_grow_buf(n->content_capacity, size, &cap);
            if (!nb) return KVFS_ERR_NO_MEM;
            uint32_t have = n->content ? n->size : 0;
            if (have) kmemcpy(nb, n->content, have);
            if (n->content && KernelHeap::IsValidBlock(n->content)) KernelHeap::Free(n->content);
            kmemset(nb + have, 0, cap - have);
            n->content = nb;
            n->content_capacity = cap;
        } else {
            kmemset(n->content + n->size, 0, size - n->size);
        }
        n->size = size;
        n->modified = kvfs_now();
        touch(n);
    }
    return KVFS_OK;
}

int KVFS::CloseRaw(int fd) {
    {
        KVFSFileDesc md;
        PathBuf mdpath;
        bool ism = false;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
            if (fds[fd].mount) {
                if (fds[fd].refs > 1) { fds[fd].refs--; return KVFS_OK; }
                md = fds[fd];
                md.mpath = fds[fd].mpath;
                fds[fd].open = false;
                fds[fd].node = nullptr;
                fds[fd].mount = false;
                fds[fd].refs = 0;
                fds[fd].e4fd = -1;
                fds[fd].mpath = nullptr;
                ism = true;
            }
        }
        if (ism) {
            KMountHit h = kvfs_md_hit(md);
            if (md.e4fd >= 0) MountTable::VolCloseFd(h, md.e4fd, md.e4gen);
            MountTable::Unpin(h);
            if (md.mpath) KernelHeap::Free(md.mpath);
            return KVFS_OK;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
    if (fds[fd].refs > 1) { fds[fd].refs--; return KVFS_OK; }   // an alias still owns it
    KVFSNode* node = fds[fd].node;
    fds[fd].open = false;
    fds[fd].node = nullptr;
    fds[fd].refs = 0;
    // the last fd of an unlinked file frees it (see Unlink_nolock)
    if (node && !node->parent) {
        bool still = false;
        for (int k = 0; k < KVFS_MAX_FDS && !still; k++)
            if (fds[k].open && fds[k].node == node) still = true;
        if (!still) {
            for (int i = 0; i < KVFS_ORPHANS; i++)
                if (g_orphans[i] == node) g_orphans[i] = nullptr;
            FreeNode(node);
        }
    }
    return KVFS_OK;
}

void KVFS::Retain(int fd) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return;
    if (fds[fd].refs < 0xFFFF) fds[fd].refs++;
}

void KVFS::Release(int fd) { Close(fd); }

// metadata of the node behind an OPEN fd, copied under the lock: fstat sees the
// file it opened even after the path was renamed or unlinked. dir fds carry no
// handle (backend -1) and answer KVFS_ERR_INVALID, so the caller falls back to
// StatInfo(path).
int KVFS::StatInfoByFd(int fd, KVFSStatInfo* out) {
    if (!out) return KVFS_ERR_INVALID;
    {
        KVFSFileDesc md;
        PathBuf mdpath;
        bool ism = false;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
            if (fds[fd].mount) {
                md = fds[fd];
                if (md.mpath) { if (path_copy(mdpath, mdpath.cap, md.mpath)) md.mpath = mdpath; }
                ism = true;
            }
        }
        if (ism) {
            Ext4Inode in;
            KMountHit h = kvfs_md_hit(md);
            if (MountTable::VolStatByFd(h, md.e4fd, &in) != 0) return KVFS_ERR_INVALID;
            kvfs_fill_statinfo_e4(in, md.mount_ino, md.mount_dev, h, md.mpath, out);
            return KVFS_OK;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open || !fds[fd].node) return KVFS_ERR_INVALID;
    kvfs_fill_statinfo(fds[fd].node, out);
    return KVFS_OK;
}

int KVFS::StatInfo(const char* path, KVFSStatInfo* out, bool nofollow) {
    if (!out) return KVFS_ERR_INVALID;
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, !nofollow, &mp);
        if (mr < 0) return mr;
        if (mr > 0) {
            Ext4Inode in;
            if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return KVFS_ERR_NOT_FOUND;
            uint32_t ino = 0;
            MountTable::VolLookupIno(mp.m, mp.rest, &ino);
            kvfs_fill_statinfo_e4(in, ino, mp.m.st_dev, mp.m, mp.rest, out);
            return KVFS_OK;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = nofollow ? ResolveNoFollow_nolock(path) : Resolve_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    kvfs_fill_statinfo(n, out);
    return KVFS_OK;
}

bool KVFS::FdIsMount(int fd) {
    SpinLockCpuGuard guard(g_vfs_lock);
    return fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount;
}
uint32_t KVFS::FdMountDev(int fd) {
    SpinLockCpuGuard guard(g_vfs_lock);
    return (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount) ? fds[fd].mount_dev : 1;
}
void* KVFS::FdMountVolume(int fd) {
    SpinLockCpuGuard guard(g_vfs_lock);
    return (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount) ? (void*)fds[fd].mount_vp : nullptr;
}
int KVFS::FdMountFlush(int fd) {
    int e4fd = -1;
    uint32_t e4gen = 0;
    {
        SpinLockCpuGuard guard(g_vfs_lock);
        if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open || !fds[fd].mount) return -1;
        e4fd = fds[fd].e4fd;
        e4gen = fds[fd].e4gen;
    }
    if (e4fd < 0) return -1;
    return Ext4::Fsync(e4fd, e4gen);
}

int KVFS::ListNode(const char* path, int start, KVFSEntry* out, int max,
                   int* next, uint64_t* dir_ino, uint64_t* parent_ino) {
    if (!out || max <= 0) return KVFS_ERR_INVALID;
    if (start < 0) start = 0;
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return mr;
        if (mr > 0) {
            if (!MountTable::VolIsDir(mp.m, mp.rest)) return KVFS_ERR_NOT_DIR;
            Ext4DirInfo sbuf[16];
            Ext4DirInfo* ents = sbuf;
            bool heap = false;
            if (max > 16) {
                ents = (Ext4DirInfo*)KernelHeap::Alloc(sizeof(Ext4DirInfo) * (size_t)max);
                if (!ents) return KVFS_ERR_NO_MEM;
                heap = true;
            }
            // "." and ".." are the entries at bytes 0 and 12 of every ext4 directory: from the
            // beginning means behind them
            int n = MountTable::VolListDir(mp.m, mp.rest, ents, max, EXT4_LIST_AT | (uint32_t)(start < 13 ? 13 : start));
            if (n < 0) {
                if (heap) KernelHeap::Free(ents);
                return KVFS_ERR_NOT_FOUND;
            }
            int outn = 0;
            for (int i = 0; i < n; i++) {
                const char* nm = ents[i].name;
                if ((nm[0] == '.' && nm[1] == 0) ||
                    (nm[0] == '.' && nm[1] == '.' && nm[2] == 0)) continue;
                KVFSEntry* e = &out[outn++];
                e->ino = ents[i].inode;
                uint8_t ft = ents[i].file_type;
                e->type = (ft == EXT4_FT_DIR) ? KVFS_DIR :
                          (ft == EXT4_FT_SYMLINK) ? KVFS_SYMLINK :
                          (ft == EXT4_FT_CHRDEV || ft == EXT4_FT_BLKDEV) ? KVFS_DEVICE :
                          (ft == EXT4_FT_FIFO) ? KVFS_PIPE : KVFS_FILE;
                kstrcpy(e->name, ents[i].name, (int)sizeof(e->name));
                e->place = ents[i].place;
            }
            if (heap) KernelHeap::Free(ents);
            n = outn;
            if (next) *next = n ? (int)out[n - 1].place : start;
            uint32_t dino = 0;
            if (dir_ino) {
                if (MountTable::VolLookupIno(mp.m, mp.rest, &dino) == 0) *dir_ino = dino;
            }
            if (parent_ino) {
                uint32_t pino = dino;
                PathBuf pp;
                kstrcpy(pp, mp.rest, KVFS_MAX_PATH);
                int l = (int)kstrlen(pp);
                while (l > 1 && pp[l - 1] != '/') l--;
                if (l > 1) {
                    pp[l - 1] = 0;
                    if (MountTable::VolLookupIno(mp.m, pp, &pino) != 0) pino = dino;
                }
                *parent_ino = pino;
            }
            return n;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = Resolve_nolock(path);
    if (!n || !n->is_dir()) return KVFS_ERR_NOT_DIR;
    if (dir_ino) *dir_ino = (uint64_t)(uintptr_t)n;
    if (parent_ino) *parent_ino = (uint64_t)(uintptr_t)(n->parent ? n->parent : n);
    int cnt = 0;
    for (int i = n->after((uint32_t)start); i < n->child_count && cnt < max; i++) {
        KVFSNode* c = n->children[i];
        if (!c) continue;
        KVFSEntry* e = &out[cnt++];
        e->ino = (uint64_t)(uintptr_t)(c->link_to ? c->link_to : c);
        e->type = (uint32_t)c->type;
        e->place = c->order;
        kstrcpy(e->name, c->name, KVFS_MAX_NAME);
    }
    if (next) *next = cnt ? (int)out[cnt - 1].place : start;
    return cnt;
}

// positional read: no cursor, no user memory (kbuf is a kernel bounce the linux
// layer copies out after this returns).
int KVFS::PReadRaw(int fd, void* kbuf, uint32_t len, uint32_t off) {
    {
        KVFSFileDesc md;
        PathBuf mdpath;
        bool ism = false;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount) {
                md = fds[fd];
                if (md.mpath) { if (path_copy(mdpath, mdpath.cap, md.mpath)) md.mpath = mdpath; }
                ism = true;
            }
        }
        if (ism) {
            KMountHit h = kvfs_md_hit(md);
            return kvfs_vol_pread_k(h, md.e4fd, md.e4gen, off, kbuf, len);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
    KVFSNode* node = fds[fd].node;
    if (!node || node->dev_read) return KVFS_ERR_INVALID;   // devices keep kls
    uint32_t avail = node->size > off ? node->size - off : 0;
    uint32_t to_read = len < avail ? len : avail;
    if (node->lazy_kfs && !node->content && to_read > 0 && kbuf) {
        int64_t got = lazy_read(node->link_target, off, kbuf, to_read);
        if (got < 0) return KVFS_ERR_INVALID;
        return (int)got;
    }
    if (!node->content) return 0;
    if (to_read > 0 && kbuf) kmemcpy(kbuf, node->content + off, to_read);
    return (int)to_read;
}

// positional write: grows like Write, but never reads or moves fds[fd].offset.
int KVFS::PWriteRaw(int fd, const void* kbuf, uint32_t len, uint32_t off) {
    {
        KVFSFileDesc md;
        PathBuf mdpath;
        bool ism = false;
        {
            SpinLockCpuGuard g(g_vfs_lock);
            if (fd >= 0 && fd < KVFS_MAX_FDS && fds[fd].open && fds[fd].mount) {
                if (!(fds[fd].flags & 2)) return KVFS_ERR_PERM;
                md = fds[fd];
                if (md.mpath) { if (path_copy(mdpath, mdpath.cap, md.mpath)) md.mpath = mdpath; }
                ism = true;
            }
        }
        if (ism) {
            KMountHit h = kvfs_md_hit(md);
            if ((uint64_t)off + (uint64_t)len > 0xFFFFFFFFull) return KVFS_ERR_INVALID;
            return kvfs_vol_pwrite_k(h, md.e4fd, md.e4gen, false, off, kbuf, len, false);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open) return KVFS_ERR_INVALID;
    if (!(fds[fd].flags & 2)) return KVFS_ERR_PERM;
    KVFSNode* node = fds[fd].node;
    if (!node || node->dev_write) return KVFS_ERR_INVALID;   // devices keep kls
    // the saved bytes could not be read: a write now would put zeros over the rest of them
    if (node->lazy_kfs && !materialize_nolock(node) && node->lazy_kfs) return KVFS_ERR_NO_MEM;
    if (off > 0xFFFFFFFFu - len) return KVFS_ERR_INVALID;   // off + len would wrap, so check before adding.
    uint32_t write_end = off + len;
    if (!node->content || node->content_capacity < write_end) {
        uint32_t new_cap = 0;
        uint8_t* new_buf = kvfs_grow_buf(node->content_capacity, write_end > node->size ? write_end : node->size, &new_cap);   // as Write_nolock
        if (!new_buf) return KVFS_ERR_NO_MEM;
        if (node->content) {
            kmemcpy(new_buf, node->content, node->size);
            KernelHeap::Free(node->content);
            if (new_cap > node->size) kmemset(new_buf + node->size, 0, new_cap - node->size);
        } else {
            kmemset(new_buf, 0, new_cap);
        }
        node->content = new_buf;
        node->content_capacity = new_cap;
    }
    if (len > 0 && kbuf) kmemcpy(node->content + off, kbuf, len);
    if (write_end > node->size) node->size = write_end;
    if (len) { node->modified = kvfs_now(); touch(node); }
    return (int)len;
}

// DIR/.kcopy-xxxxxxxx beside path
static bool kvfs_side_name(const char* path, char* side, int cap) {
    int cut = kstrlen(path);
    while (cut > 0 && path[cut - 1] != '/') cut--;
    if (cut + 16 > cap) return false;
    for (int i = 0; i < cut; i++) side[i] = path[i];
    static uint32_t seq = 0;
    uint32_t id = __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED) ^ (uint32_t)kvfs_now();
    kstrcpy(side + cut, ".kcopy-", 8);
    for (int i = 0; i < 8; i++) side[cut + 7 + i] = "0123456789abcdef"[(id >> (28 - 4 * i)) & 15];
    side[cut + 15] = 0;
    return true;
}

// one file from anywhere to anywhere, a piece at a time: into a side name first, then
// renamed over the target, so a failure leaves the old target whole
int KVFS::StreamFile(const char* src, const char* dst, bool keep_all) {
    KVFSStatInfo si;
    int r = StatInfo(src, &si, false);
    if (r != KVFS_OK) return r;
    if (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT) return KVFS_ERR_IS_DIR;
    if (si.type != KVFS_FILE) return KVFS_ERR_INVALID;
    if (IsDir(dst)) return KVFS_ERR_IS_DIR;
    PathBuf real, side;
    if (!real.ok() || !side.ok()) return KVFS_ERR_NO_MEM;
    CanonPath(dst, real, real.cap, true, nullptr);   // a link keeps pointing at its file
    if (!kvfs_side_name(real, side, side.cap)) return KVFS_ERR_INVALID;
    KMountPath ms, md;
    int rs = kvfs_mount_lookup(src, true, &ms), rd = kvfs_mount_lookup(side, false, &md);
    if (rs < 0 || rd < 0) return rs < 0 ? rs : rd;
    if (si.size > 0xFFFFFFFFull && !(rs > 0 && rd > 0)) return KVFS_ERR_FULL;   // ram files are 32 bit
    r = CreateFileRaw(side, (uint16_t)(si.mode & 07777));
    if (r != KVFS_OK) return r;
    const uint32_t STEP = 256 * 1024;
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc(STEP);
    int fs = rs > 0 ? MountTable::VolOpen(ms.m, ms.rest, 1) : -1;
    int fd = rd > 0 ? MountTable::VolOpen(md.m, md.rest, 3) : -1;
    uint32_t gs = fs >= 0 ? MountTable::VolHandleGen(ms.m, fs) : 0, gd = fd >= 0 ? MountTable::VolHandleGen(md.m, fd) : 0;
    if (!buf) r = KVFS_ERR_NO_MEM;
    else if ((rs > 0 && fs < 0) || (rd > 0 && fd < 0)) r = KVFS_ERR_NO_FD;
    for (uint64_t off = 0; r == KVFS_OK && off < si.size; ) {
        uint32_t n = si.size - off < STEP ? (uint32_t)(si.size - off) : STEP;
        int got = rs > 0 ? kvfs_vol_pread_k(ms.m, fs, gs, off, buf, n) : ReadFileAt(src, (uint32_t)off, buf, n);
        if (got != (int)n) { r = got < 0 ? got : KVFS_ERR_INVALID; break; }
        if (rd > 0) {
            int w = kvfs_vol_pwrite_k(md.m, fd, gd, false, off, buf, n, false);
            if (w != (int)n) { r = w < 0 ? w : KVFS_ERR_FULL; break; }
        } else {
            int w = AppendFileRaw(side, buf, n);
            if (w < 0) { r = w; break; }
        }
        off += n;
    }
    if (fs >= 0) MountTable::VolCloseFd(ms.m, fs, gs);
    if (fd >= 0) MountTable::VolCloseFd(md.m, fd, gd);
    if (buf) KernelHeap::Free(buf);
    KVFSStatInfo old;
    if (r == KVFS_OK && !keep_all && StatInfo(real, &old, false) == KVFS_OK) {   // the target keeps its owner and mode
        Chown(side, (uint16_t)old.uid, (uint16_t)old.gid);
        Chmod(side, (uint16_t)(old.mode & 07777));
    }
    if (r == KVFS_OK && keep_all) r = RestoreMeta(side, (uint16_t)(si.mode & 07777), (uint16_t)si.uid, (uint16_t)si.gid, (uint32_t)si.mtime);
    if (r == KVFS_OK) r = MoveRaw(side, real);
    if (r != KVFS_OK) UnlinkRaw(side);
    return r;
}

int KVFS::CopyRaw(const char* src, const char* dst) {
    {
        KMountPath ms, md;
        int rs = kvfs_mount_lookup(src, true, &ms);
        if (rs < 0) return rs;
        int rd = kvfs_mount_lookup(dst, true, &md);
        if (rd < 0) return rd;
        if (rs > 0 || rd > 0) {
            if (SameNode(rs > 0 ? ms.full : src, rd > 0 ? md.full : dst)) return KVFS_OK;
            return StreamFile(src, dst, false);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    return Copy_nolock(src, dst);
}

int KVFS::Copy_nolock(const char* src, const char* dst) {
    KVFSNode* s = Resolve_nolock(src);
    if (!s) return KVFS_ERR_NOT_FOUND;
    if (s->is_dir()) return KVFS_ERR_IS_DIR;
    // if dst is the same node (cp x x), WriteFile_nolock would free node->content
    // and then copy from that just-freed pointer -> use-after-free. no-op.
    if (Resolve_nolock(dst) == s) return 0;
    if (s->lazy_kfs) {
        if (!materialize_nolock(s)) return KVFS_ERR_NO_MEM;
    }
    return WriteFile_nolock(dst, s->content, s->size);
}

int KVFS::MoveRaw(const char* src, const char* dst) {
    {
        char oldrel[KVFS_MAX_PATH];
        int okind = 0, ms = kv_media_lookup(src, oldrel, (int)sizeof(oldrel), nullptr, 0, &okind);
        if (ms < 0) {
            SerialLogger::Log("[media] rename refused: the file is not under Videos or Music\r\n");
            return KVFS_ERR_PERM;
        }
        if (ms > 0) {
            PathBuf nn;
            char newrel[KVFS_MAX_PATH];
            int nkind = 0;
            if (!nn.ok() || !NormalizePath(dst, nn, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;
            int ln = kstrlen(nn);
            while (ln > 1 && nn[ln - 1] == '/') nn[--ln] = 0;
            if (!kv_media_rel_from_path(nn, newrel, (int)sizeof(newrel), &nkind) ||
                okind != nkind || !kv_media_rel_same_parent(oldrel, newrel)) {
                SerialLogger::Log("[media] rename refused: rename inside the same folder only\r\n");
                return KVFS_ERR_PERM;
            }
            int mr = DiskLog::MediaRename(oldrel, newrel);
            if (mr != 0) {
                SerialLogger::Log("[media] rename refused (see disklog) rc=");
                SerialLogger::LogDec(mr);
                SerialLogger::Log("\r\n");
                return kv_media_err(mr);
            }
        }
    }
    {
        KMountPath ms, md;
        int rs = kvfs_mount_lookup(src, false, &ms);
        if (rs < 0) return rs;
        int rd = kvfs_mount_lookup(dst, false, &md);
        if (rd < 0) return rd;
        if (rs > 0 || rd > 0) {
            if (!(rs > 0 && rd > 0) || ms.entry_id != md.entry_id) {
                // no rename between ram and a volume: copy, then drop the source. a
                // directory is refused
                KVFSStatInfo si;
                int r = StatInfo(src, &si, true);
                if (r != KVFS_OK) return r;
                if (si.type == KVFS_SYMLINK) {
                    PathBuf side;   // the old target goes only when the new link is there
                    if (!side.ok()) return KVFS_ERR_NO_MEM;
                    if (IsDir(dst)) return KVFS_ERR_IS_DIR;
                    if (!kvfs_side_name(rd > 0 ? md.full : dst, side, side.cap)) return KVFS_ERR_INVALID;
                    r = SymlinkRaw(side, si.LinkTarget());
                    if (r == KVFS_OK) { r = MoveRaw(side, dst); if (r != KVFS_OK) UnlinkRaw(side); }
                } else {
                    r = StreamFile(src, dst, true);
                }
                if (r != KVFS_OK) {
                    SerialLogger::Log("[kvfs] move between ram and a volume failed (");
                    SerialLogger::LogDec(r);
                    SerialLogger::Log("): ");
                    SerialLogger::Log(src);
                    SerialLogger::Log("\r\n");
                    return r;
                }
                return UnlinkRaw(src);
            }
            bool same = true;
            for (int i = 0; ms.rest[i] || md.rest[i]; i++) {
                if (ms.rest[i] != md.rest[i]) { same = false; break; }
            }
            if (same) return KVFS_OK;
            int r = MountTable::VolRename(ms.m, ms.rest, md.rest);
            return r == 0 ? KVFS_OK : kvfs_e4_err(r);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    // mv x x (or x ./x): Copy_nolock no-ops on the same node, and the unlink
    // below then deleted the only copy.
    KVFSNode* e = EntryAt_nolock(src);
    KVFSNode* d = EntryAt_nolock(dst);
    if (e && d && (e->link_to ? e->link_to : e) == (d->link_to ? d->link_to : d)) return KVFS_OK;
    if (e && e->parent && e->type != KVFS_DEVICE && e->type != KVFS_MOUNTPOINT) {
        // the entry itself changes name and directory: no copy, links stay links,
        // open handles and hard links keep the node
        PathBuf norm;
        if (!norm.ok() || !NormalizePath(dst, norm, KVFS_MAX_PATH)) return KVFS_ERR_INVALID;
        int cut = kstrlen(norm) - 1;
        while (cut > 0 && norm[cut] != '/') cut--;
        const char* name = norm + cut + 1;
        if (!name[0] || kstrlen(name) >= KVFS_MAX_NAME) return KVFS_ERR_INVALID;
        PathBuf par;
        kstrcpy(par, norm, KVFS_MAX_PATH);
        par[cut > 0 ? cut : 1] = 0;
        KVFSNode* dir = Resolve_nolock(par);
        if (!dir) return KVFS_ERR_NOT_FOUND;
        if (!dir->is_dir()) return KVFS_ERR_NOT_DIR;
        for (KVFSNode* a = dir; a; a = a->parent) if (a == e) return KVFS_ERR_INVALID;   // into itself
        KVFSNode* have = dir->find_entry(name);
        if (have == e) return KVFS_OK;
        if (in_save_root(e->parent)) {
            if (!in_save_root(dir) && !keep_in_ram(e, 0)) return KVFS_ERR_NO_MEM;
            __atomic_add_fetch(&g_store_moves, 1u, __ATOMIC_ACQ_REL);
        }
        if (have) {
            if (e->is_dir() != have->is_dir()) return have->is_dir() ? KVFS_ERR_IS_DIR : KVFS_ERR_NOT_DIR;
            if (have->is_dir()) {
                if (have->type == KVFS_MOUNTPOINT || have->child_count > 0) return KVFS_ERR_NOT_EMPTY;
                dir->remove_child(have->name);
                FreeNode(have);
                PathCacheInvalidate();
            } else {
                int u = Unlink_nolock(norm);
                if (u != KVFS_OK) return u;
            }
        }
        KVFSNode* from = e->parent;
        char old[KVFS_MAX_NAME];
        kstrcpy(old, e->name, KVFS_MAX_NAME);
        from->remove_child(old);
        if (!e->set_name(name)) { from->add_child(e); return KVFS_ERR_NO_MEM; }
        if (!dir->add_child(e)) {
            e->set_name(old);
            from->add_child(e);
            return KVFS_ERR_FULL;
        }
        PathCacheInvalidate();
        return KVFS_OK;
    }
    int r = Copy_nolock(src, dst);
    if (r < 0) return r;
    return Unlink_nolock(src);
}

int KVFS::Chmod(const char* path, uint16_t mode) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return mr;
        if (mr > 0) {
            int r = MountTable::VolSetMeta(mp.m, mp.rest, (int32_t)(mode & 07777),
                                           -1, -1, -1, -1);
            return r == 0 ? KVFS_OK : kvfs_e4_err(r);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = Resolve_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    if (n->perms.mode != mode) touch(n);
    n->perms.mode = mode;
    return KVFS_OK;
}

int KVFS::RestoreMeta(const char* path, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, false, &mp);
        if (mr < 0) return mr;
        if (mr > 0) return kvfs_e4_err(MountTable::VolSetMeta(mp.m, mp.rest, mode, uid, gid, -1, mtime));
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = ResolveNoFollow_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    n->perms.mode = mode; n->perms.uid = uid; n->perms.gid = gid;
    n->modified = mtime;
    touch(n);
    return KVFS_OK;
}

int KVFS::Chown(const char* path, uint16_t uid, uint16_t gid) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return mr;
        if (mr > 0) {
            int r = MountTable::VolSetMeta(mp.m, mp.rest, -1, (int64_t)uid, (int64_t)gid, -1, -1);
            return r == 0 ? KVFS_OK : kvfs_e4_err(r);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = Resolve_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    if (n->perms.uid != uid || n->perms.gid != gid) touch(n);
    n->perms.uid = uid;
    n->perms.gid = gid;
    return KVFS_OK;
}

int KVFS::ChownLink(const char* path, uint16_t uid, uint16_t gid) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, false, &mp);
        if (mr < 0) return mr;
        if (mr > 0) return kvfs_e4_err(MountTable::VolSetMeta(mp.m, mp.rest, -1, uid, gid, -1, -1));
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = ResolveNoFollow_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    if (n->perms.uid != uid || n->perms.gid != gid) touch(n);
    n->perms.uid = uid;
    n->perms.gid = gid;
    return KVFS_OK;
}

int KVFS::Stat(const char* path, KVFSNode** out) {
    RamOnlyGuard guard("Stat", path, __builtin_return_address(0));
    KVFSNode* n = Resolve_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    if (out) *out = n;
    return KVFS_OK;
}

void KVFS::SetCwd(const char* path) {
    // mounted directory: cwd_path is the canonical full path so
    // getcwd and relative-path normalisation route through the mount table.
    if (MountTable::Any() && path) {
        PathBuf norm;
        if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return;
        KMountPath mp;
        int mr = MountTable::Resolve(norm, true, &mp);
        if (mr == 0 && mp.hit) {
            if (MountTable::VolIsDir(mp.m, mp.rest)) {
                SpinLockCpuGuard guard(g_vfs_lock);
                cwd = nullptr;
                kstrcpy(cwd_path, mp.full, KVFS_MAX_PATH);
            }
            return;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    PathBuf norm;
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return;
    KVFSNode* node = ResolvePath_nolock(norm);
    if (node && node->is_dir()) {
        cwd = node;
        kstrcpy(cwd_path, norm, KVFS_MAX_PATH);
    }
}

const char* KVFS::GetCwd() { SpinLockCpuGuard guard(g_vfs_lock); return cwd_path; }
KVFSNode* KVFS::GetCwdNode() { SpinLockCpuGuard guard(g_vfs_lock); return cwd; }

bool KVFS::PatternMatch(const char* pattern, const char* str) {
    // iterative wildcard match (no recursion): backtracks on '*' star
    const char* p = pattern;
    const char* s = str;
    const char* star_p = nullptr;
    const char* star_s = nullptr;
    while (*s) {
        if (*p == '?') { p++; s++; }
        else if (*p == '*') { star_p = ++p; star_s = s; }
        else if (*p == *s) { p++; s++; }
        else if (star_p) { p = star_p; s = ++star_s; }
        else return false;
    }
    while (*p == '*') p++;
    return *p == 0;
}

void KVFS::FindRecursive(KVFSNode* node, const char* pattern,
                          KVFSNode** results, int max_results, int& count) {
    if (!node || count >= max_results) return;
    // iterative BFS to avoid blowing the kernel stack on deep trees
    KVFSNode* stack[256];
    int sp = 0;
    stack[sp++] = node;
    while (sp > 0 && count < max_results) {
        KVFSNode* n = stack[--sp];
        for (int i = 0; i < n->child_count; i++) {
            KVFSNode* c = n->children[i];
            if (!c) continue;
            if (PatternMatch(pattern, c->name)) {
                if (count < max_results) results[count++] = c;
            }
            if (c->is_dir() && sp < 256) stack[sp++] = c;
        }
    }
}

int KVFS::Find(const char* path, const char* pattern, KVFSNode** results, int max_results) {
    RamOnlyGuard guard("Find", path, __builtin_return_address(0));
    KVFSNode* node = Resolve_nolock(path);
    if (guard.on_mount(node)) return 0;
    if (!node || !node->is_dir()) return 0;
    int count = 0;
    FindRecursive(node, pattern, results, max_results, count);
    return count;
}

int KVFS::Grep(const char* path, const char* pattern, char* output, int max_output) {
    RamOnlyGuard guard("Grep", path, __builtin_return_address(0));
    KVFSNode* node = Resolve_nolock(path);
    if (node && node->lazy_kfs && !materialize_nolock(node)) {
        if (output && max_output > 0) output[0] = 0;
        return 0;
    }
    if (!node || !node->content) { if (output && max_output > 0) output[0] = 0; return 0; }

    int plen = kstrlen(pattern);
    int out_pos = 0;
    int line_num = 1;

    const char* content = (const char*)node->content;
    int clen = (int)node->size;
    int line_start = 0;

    for (int i = 0; i <= clen; i++) {
        if (i == clen || content[i] == '\n') {
            bool found = false;
            for (int j = line_start; j <= i - plen; j++) {
                bool match = true;
                for (int k = 0; k < plen; k++) {
                    if (content[j + k] != pattern[k]) { match = false; break; }
                }
                if (match) { found = true; break; }
            }
            if (found && out_pos < max_output - 64) {
                char num[12];
                int nd = 0;
                int ln = line_num;
                if (ln == 0) { num[nd++] = '0'; }
                else {
                    char tmp[12]; int ti = 0;
                    while (ln > 0) { tmp[ti++] = '0' + (ln % 10); ln /= 10; }
                    while (ti > 0) num[nd++] = tmp[--ti];
                }
                num[nd] = 0;
                for (int k = 0; num[k] && out_pos < max_output - 2; k++)
                    output[out_pos++] = num[k];
                output[out_pos++] = ':';
                output[out_pos++] = ' ';
                for (int k = line_start; k < i && out_pos < max_output - 2; k++)
                    output[out_pos++] = content[k];
                output[out_pos++] = '\n';
            }
            line_num++;
            line_start = i + 1;
        }
    }
    if (out_pos < max_output) output[out_pos] = 0;
    else if (max_output > 0) output[max_output - 1] = 0;
    return out_pos;
}

int KVFS::RmTree(const char* path) {
    {
        char rel[KVFS_MAX_PATH];
        int ms = kv_media_lookup(path, rel, (int)sizeof(rel));
        if (ms < 0) return KVFS_ERR_PERM;
        if (ms > 0) {
            if (MediaInUse(path)) return KVFS_ERR_BUSY;
            int mr = DiskLog::MediaRemove(rel);
            if (mr != 0 && mr != 2) return kv_media_err(mr);
        } else {
            KVFSStatInfo si;
            if (KVFS::StatInfo(path, &si, true) == KVFS_OK &&
                (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT)) {
                PathBuf full, drel;
                int kind = 0;
                if (!full.ok() || !drel.ok()) return KVFS_ERR_NO_MEM;
                if (kv_media_dir_path(path, full, KVFS_MAX_PATH, drel, KVFS_MAX_PATH, &kind)) {
                    int cr = kv_media_check_use(full, 0);
                    if (cr != KVFS_OK) return cr;
                    int mr = kv_media_rmtree(full, drel, 0);
                    if (mr != KVFS_OK) return mr;
                }
            }
        }
    }
    RamOnlyGuard guard("RmTree", path, __builtin_return_address(0));
    // a link goes, never what it points at
    KVFSNode* entry = EntryAt_nolock(path);
    if (entry && entry->type == KVFS_SYMLINK) return Unlink_nolock(path);
    KVFSNode* node = Resolve_nolock(path);
    if (guard.on_mount(node)) return KVFS_ERR_PERM;
    if (!node) return KVFS_ERR_NOT_FOUND;
    if (!node->parent) return KVFS_ERR_PERM;
    // linked names go first so no survivor points into freed memory
    if (node->is_dir()) UnlinkLinked_nolock(node);
    else if (node->is_linked()) {
        KVFSNode* e = EntryAt_nolock(path);
        if (e) { DropLinkedEntry_nolock(e); return KVFS_OK; }
    }
    // an open file in the subtree leaves it and lives on until its last close: the fd slot
    // is its holder's, closing it here gave it to the next open
    bool kept = false;
    for (int i = 0; i < KVFS_MAX_FDS; i++) {
        if (!fds[i].open) continue;
        KVFSNode* f = fds[i].node;
        KVFSNode* n = f;
        while (n && n != node) n = n->parent;
        if (!n) continue;
        if (f == node) kept = true;
        DetachOpen_nolock(f);
    }
    if (!kept) {
        node->parent->remove_child(node->name);
        FreeTree(node);
    }
    PathCacheInvalidate();
    return KVFS_OK;
}

uint32_t KVFS::CountNodes() {
    RamOnlyGuard guard("CountNodes", "/", __builtin_return_address(0));
    KVFSNode* node = Resolve_nolock("/");
    if (!node) return 0;
    KVFSNode* stack[256];
    int sp = 0;
    uint32_t total = 0;
    const uintptr_t ram_top = (uintptr_t)PMM::GetPhysTop();
    stack[sp++] = node;
    while (sp > 0) {
        KVFSNode* n = stack[--sp];
        total++;
        if (n->is_file()) continue;
        for (int i = 0; i < n->child_count && i < KVFS_DIR_LIMIT && sp < 256; i++) {
            KVFSNode* c = n->children[i];
            if (c && ((uintptr_t)c < ram_top || (uintptr_t)c >= 0xffff800000000000ull)) stack[sp++] = c;
        }
    }
    return total;
}

uint32_t KVFS::DiskUsage(const char* path) {
    RamOnlyGuard guard("DiskUsage", path, __builtin_return_address(0));
    KVFSNode* node = Resolve_nolock(path);
    if (guard.on_mount(node)) return 0;
    if (!node) return 0;
    if (node->is_file()) return node->size;
    uint32_t total = 0;
    KVFSNode* stack[256];
    int sp = 0;
    stack[sp++] = node;
    while (sp > 0) {
        KVFSNode* n = stack[--sp];
        if (n->is_file()) total += n->size;
        // bound the child scan to the real children[] array and skip null or implausible child
        // pointers, meaning non-canonical ones or ones outside managed RAM. Managed RAM can go past
        // 16 GB, and heap regions can sit above that. Without this check, a corrupt child_count or
        // a dangling tree node passes a wild pointer on, and the traversal faults with a #GP.
        const uintptr_t ram_top = (uintptr_t)PMM::GetPhysTop();
        for (int i = 0; i < n->child_count && i < KVFS_DIR_LIMIT && sp < 256; i++) {
            KVFSNode* c = n->children[i];
            if (c && (uintptr_t)c < ram_top) stack[sp++] = c;
        }
    }
    return total;
}

KVFSNode* KVFS::GetRoot() { SpinLockCpuGuard guard(g_vfs_lock); return root; }

int KVFS::GetFileSize(const char* path) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return KVFS_ERR_NOT_FOUND;
        if (mr > 0) {
            if (!MountTable::VolExists(mp.m, mp.rest)) return KVFS_ERR_NOT_FOUND;
            Ext4Inode in;
            if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return KVFS_ERR_NOT_FOUND;
            uint64_t sz = kvfs_e4_size(in);
            return (int)(sz > 0x7FFFFFFFull ? 0x7FFFFFFFull : sz);
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = Resolve_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    return (int)n->size;
}

bool KVFS::Exists(const char* path) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return false;
        if (mr > 0) return MountTable::VolExists(mp.m, mp.rest);
    }
    SpinLockCpuGuard guard(g_vfs_lock); return Resolve_nolock(path) != nullptr;
}
bool KVFS::IsDir(const char* path) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return false;
        if (mr > 0) return MountTable::VolIsDir(mp.m, mp.rest);
    }
    SpinLockCpuGuard guard(g_vfs_lock); KVFSNode* n = Resolve_nolock(path); return n && n->is_dir();
}
bool KVFS::IsFile(const char* path) {
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return false;
        if (mr > 0) return MountTable::VolIsFile(mp.m, mp.rest);
    }
    SpinLockCpuGuard guard(g_vfs_lock); KVFSNode* n = Resolve_nolock(path); return n && n->is_file();
}

// mount-point bit for the datafs mount table: mark the resolved
// directory node as KVFS_MOUNTPOINT while a mount covers the path.
bool KVFS::MountAlias(const char* path, bool follow_final, char* out, int cap) {
    if (!path || path[0] != '/') return false;
    PathBuf cur, next;
    if (!cur.ok() || !next.ok()) return false;
    kstrcpy(cur, path, KVFS_MAX_PATH);
    SpinLockCpuGuard guard(g_vfs_lock);
    if (!root || PathCacheGet(cur)) return false;   // it resolves inside ram
    KVFSNode* dir = root;
    int i = 0, hops = 0;
    char comp[KVFS_MAX_NAME + 1];
    for (;;) {
        while (cur[i] == '/') i++;
        if (dir->type == KVFS_MOUNTPOINT) {
            int ci = 0;
            for (int k = i; cur[k] && cur[k] != '/' && ci < KVFS_MAX_NAME; k++) comp[ci++] = cur[k];
            comp[ci] = 0;
            if (!(ci && kvfs_ram_kept(dir, comp))) {
                if (kstrlen(dir->link_target) + 1 + kstrlen(cur + i) >= (out ? cap : KVFS_MAX_PATH)) return false;
                if (out) {
                    kstrcpy(out, dir->link_target, cap);
                    if (cur[i]) { kstrcat(out, "/", cap); kstrcat(out, cur + i, cap); }
                }
                return true;
            }
        }
        if (!cur[i]) return false;
        int ci = 0;
        while (cur[i] && cur[i] != '/') { if (ci < KVFS_MAX_NAME) comp[ci++] = cur[i]; i++; }
        comp[ci] = 0;
        if (kstreq(comp, ".")) continue;
        if (kstreq(comp, "..")) { if (dir->parent) dir = dir->parent; continue; }
        KVFSNode* c = dir->find_child(comp);
        if (!c) return false;
        int rest = i;
        while (cur[rest] == '/') rest++;
        if (c->type == KVFS_SYMLINK) {
            if (!cur[rest] && !follow_final) return false;
            if (++hops > 40 || !c->link_target || !c->link_target[0]) return false;
            if (kstrlen(c->link_target) + 1 + kstrlen(cur + rest) >= KVFS_MAX_PATH) return false;
            kstrcpy(next, c->link_target, KVFS_MAX_PATH);
            if (cur[rest]) { kstrcat(next, "/", KVFS_MAX_PATH); kstrcat(next, cur + rest, KVFS_MAX_PATH); }
            if (next[0] == '/') dir = root;
            kstrcpy(cur, next, KVFS_MAX_PATH);
            i = 0;
            continue;
        }
        if (!c->is_dir()) return false;
        dir = c;
    }
}

int KVFS::SetMountPoint(const char* path, bool on) {
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = Resolve_nolock(path);
    if (!n) return KVFS_ERR_NOT_FOUND;
    if (!n->is_dir()) return KVFS_ERR_NOT_DIR;
    if (on) {
        if (n->type == KVFS_MOUNTPOINT) return KVFS_ERR_EXISTS;
        if (!n->set_link(path)) return KVFS_ERR_NO_MEM;   // the mount's name, for MountAlias
    } else {
        if (n->type != KVFS_MOUNTPOINT) return KVFS_OK;
        n->clear_link();
    }
    n->type = on ? KVFS_MOUNTPOINT : KVFS_DIR;
    PathCacheInvalidate();
    return KVFS_OK;
}
bool KVFS::IsMountPoint(const char* path) {
    SpinLockCpuGuard guard(g_vfs_lock);
    KVFSNode* n = Resolve_nolock(path);
    return n && n->type == KVFS_MOUNTPOINT;
}

int KVFS::WriteString(const char* path, const char* str) {
    KMountPath mp;
    int mr = kvfs_mount_lookup(path, true, &mp);
    if (mr < 0) return mr;
    if (mr > 0) return kvfs_vol_write_file_h(mp.m, mp.rest, str, (uint32_t)kstrlen(str));
    SpinLockCpuGuard guard(g_vfs_lock);
    return WriteFile_nolock(path, str, (uint32_t)kstrlen(str));
}

int KVFS::ReadString(const char* path, char* buf, int max_len) {
    if (max_len <= 0 || !buf) return KVFS_ERR_INVALID;
    {
        KMountPath mp;
        int mr = kvfs_mount_lookup(path, true, &mp);
        if (mr < 0) return mr;
        if (mr > 0) {
            int r = kvfs_vol_read_file_h(mp.m, mp.rest, buf, (uint32_t)(max_len - 1));
            if (r < 0) { buf[0] = 0; return r; }
            buf[r] = 0;
            return r;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    int r = ReadFile_nolock(path, buf, (uint32_t)(max_len - 1));
    if (r < 0) { buf[0] = 0; return r; }
    buf[r] = 0;
    return r;
}

// persistence is a flat depth-first binary format, little-endian. header
// { u32 magic=0x4B564653; u32 version; u32 node_count; }, then each node in pre-order:
// u8 type; u16 mode; u16 uid; u16 gid; u32 created; u32 modified; u32 accessed; u32 size;
// u16 name_len; name[name_len]; u16 link_len; link_target[link_len];
// u32 content_len; content[content_len]; u32 child_count; children follow recursively.
// pointers, hash_table and device fn-ptrs are not serialized.

#define KVFS_SERIAL_MAGIC   0x4B564653u
#define KVFS_SERIAL_VERSION 1u

// little-endian fixed-width writers; each checks bounds before writing and
// advances *pos. they no-op once an overflow has been seen.
static bool kput8(uint8_t* b, size_t max, size_t* pos, uint8_t v) {
    if (*pos + 1 > max) return false;
    b[*pos] = v; *pos += 1; return true;
}
static bool kput16(uint8_t* b, size_t max, size_t* pos, uint16_t v) {
    if (*pos + 2 > max) return false;
    b[*pos] = (uint8_t)(v & 0xFF);
    b[*pos + 1] = (uint8_t)((v >> 8) & 0xFF);
    *pos += 2; return true;
}
static bool kput32(uint8_t* b, size_t max, size_t* pos, uint32_t v) {
    if (*pos + 4 > max) return false;
    b[*pos] = (uint8_t)(v & 0xFF);
    b[*pos + 1] = (uint8_t)((v >> 8) & 0xFF);
    b[*pos + 2] = (uint8_t)((v >> 16) & 0xFF);
    b[*pos + 3] = (uint8_t)((v >> 24) & 0xFF);
    *pos += 4; return true;
}
static bool kputbytes(uint8_t* b, size_t max, size_t* pos,
                      const void* src, uint32_t n) {
    if (*pos + n > max) return false;
    if (n) kmemcpy(b + *pos, src, n);
    *pos += n; return true;
}

// little-endian fixed-width readers; each checks bounds against the buffer
// length and advances *pos. return false on underflow.
static bool kget8(const uint8_t* b, size_t size, size_t* pos, uint8_t* out) {
    if (*pos + 1 > size) return false;
    *out = b[*pos]; *pos += 1; return true;
}
static bool kget16(const uint8_t* b, size_t size, size_t* pos, uint16_t* out) {
    if (*pos + 2 > size) return false;
    *out = (uint16_t)(b[*pos] | ((uint16_t)b[*pos + 1] << 8));
    *pos += 2; return true;
}
static bool kget32(const uint8_t* b, size_t size, size_t* pos, uint32_t* out) {
    if (*pos + 4 > size) return false;
    *out = (uint32_t)b[*pos] | ((uint32_t)b[*pos + 1] << 8) |
           ((uint32_t)b[*pos + 2] << 16) | ((uint32_t)b[*pos + 3] << 24);
    *pos += 4; return true;
}

bool KVFS::SerializeNode(const KVFSNode* node, uint8_t* buffer,
                         size_t maxSize, size_t* pos, uint32_t* count,
                         bool persist_content) {
    if (!node) return true;

    uint16_t name_len = (uint16_t)kstrlen(node->name);
    if (name_len > KVFS_MAX_NAME) name_len = KVFS_MAX_NAME;
    // the format has no links: every name is saved with the contents
    const char* own_name = node->name;
    if (node->link_to) node = node->link_to;
    uint16_t link_len = (node->type == KVFS_SYMLINK)
                        ? (uint16_t)kstrlen(node->link_target) : 0;
    if (link_len > KVFS_MAX_PATH) link_len = KVFS_MAX_PATH;
    // only real files carry content, in user-data subtrees and up to the per-file
    // ceiling. big re-seeded binaries are stored as empty entries so one huge file
    // cannot fail the restore.
    uint32_t content_len = (node->is_file() && node->content && persist_content
                            && node->size <= KVFS_MAX_FILE_SIZE) ? node->size : 0;

    if (!kput8(buffer, maxSize, pos, (uint8_t)node->type)) return false;
    if (!kput16(buffer, maxSize, pos, node->perms.mode)) return false;
    if (!kput16(buffer, maxSize, pos, node->perms.uid)) return false;
    if (!kput16(buffer, maxSize, pos, node->perms.gid)) return false;
    if (!kput32(buffer, maxSize, pos, node->created)) return false;
    if (!kput32(buffer, maxSize, pos, node->modified)) return false;
    if (!kput32(buffer, maxSize, pos, node->accessed)) return false;
    if (!kput32(buffer, maxSize, pos, node->size)) return false;
    if (!kput16(buffer, maxSize, pos, name_len)) return false;
    if (!kputbytes(buffer, maxSize, pos, own_name, name_len)) return false;
    if (!kput16(buffer, maxSize, pos, link_len)) return false;
    if (!kputbytes(buffer, maxSize, pos, node->link_target, link_len)) return false;
    if (!kput32(buffer, maxSize, pos, content_len)) return false;
    if (content_len &&
        !kputbytes(buffer, maxSize, pos, node->content, content_len)) return false;

    // count valid children (defensive against holes)
    uint32_t nchild = 0;
    for (int i = 0; i < node->child_count; i++)
        if (node->children[i]) nchild++;
    if (!kput32(buffer, maxSize, pos, nchild)) return false;

    (*count)++;

    for (int i = 0; i < node->child_count; i++) {
        if (!node->children[i]) continue;
        // turn on content persistence when descending into a user-data top-level
        // dir; stays on for the whole subtree below it.
        bool cp = persist_content;
        if (node == root) {
            const char* nm = node->children[i]->name;
            if (kstreq(nm, "home") || kstreq(nm, "etc") || kstreq(nm, "root"))
                cp = true;
        }
        if (!SerializeNode(node->children[i], buffer, maxSize, pos, count, cp))
            return false;
    }
    return true;
}

size_t KVFS::Serialize(uint8_t* buffer, size_t maxSize) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (!buffer || !root) return 0;
    if (maxSize < 12) return 0;  // need at least the header

    size_t pos = 0;
    // reserve header; node_count is back-patched after the walk
    if (!kput32(buffer, maxSize, &pos, KVFS_SERIAL_MAGIC)) return 0;
    if (!kput32(buffer, maxSize, &pos, KVFS_SERIAL_VERSION)) return 0;
    size_t count_pos = pos;
    if (!kput32(buffer, maxSize, &pos, 0)) return 0;

    uint32_t count = 0;
    if (!SerializeNode(root, buffer, maxSize, &pos, &count, false)) return 0;

    // back-patch node_count
    size_t tmp = count_pos;
    if (!kput32(buffer, maxSize, &tmp, count)) return 0;

    return pos;
}

// this rebuilds one node and its subtree. a static depth counter under g_vfs_lock
// stops a crafted deep image from blowing the stack.
namespace {
struct DeserDepth { static int d; DeserDepth(){d++;} ~DeserDepth(){d--;} };
int DeserDepth::d = 0;
}

static KVFSNode* kvfs_deser_node(const uint8_t* b, size_t size, size_t* pos,
                                 KVFSNode* (*alloc)(const char*, KVFSNodeType,
                                                    uint16_t)) {
    if (DeserDepth::d >= 64) return nullptr;   // recursion bound
    DeserDepth _dg;
    uint8_t type;
    uint16_t mode, uid, gid;
    uint32_t created, modified, accessed, sz;
    uint16_t name_len;
    if (!kget8(b, size, pos, &type)) return nullptr;
    if (type > KVFS_MOUNTPOINT) return nullptr;  // unknown node type
    if (!kget16(b, size, pos, &mode)) return nullptr;
    if (!kget16(b, size, pos, &uid)) return nullptr;
    if (!kget16(b, size, pos, &gid)) return nullptr;
    if (!kget32(b, size, pos, &created)) return nullptr;
    if (!kget32(b, size, pos, &modified)) return nullptr;
    if (!kget32(b, size, pos, &accessed)) return nullptr;
    if (!kget32(b, size, pos, &sz)) return nullptr;
    if (!kget16(b, size, pos, &name_len)) return nullptr;
    if (name_len >= KVFS_MAX_NAME) return nullptr;

    char name[KVFS_MAX_NAME];
    if (*pos + name_len > size) return nullptr;
    for (uint16_t i = 0; i < name_len; i++) name[i] = (char)b[*pos + i];
    name[name_len] = 0;
    *pos += name_len;

    KVFSNode* n = alloc(name, (KVFSNodeType)type, mode);
    if (!n) return nullptr;
    n->perms.uid = uid;
    n->perms.gid = gid;
    n->created = created;
    n->modified = modified;
    n->accessed = accessed;
    n->size = sz;

    uint16_t link_len;
    if (!kget16(b, size, pos, &link_len)) return nullptr;
    if (link_len >= KVFS_MAX_PATH) return nullptr;
    if (*pos + link_len > size) return nullptr;
    {
        PathBuf lt;
        if (!lt.ok()) return nullptr;
        for (uint16_t i = 0; i < link_len; i++) lt[i] = (char)b[*pos + i];
        lt[link_len] = 0;
        if (!n->set_link(lt)) return nullptr;
    }
    *pos += link_len;

    uint32_t content_len;
    if (!kget32(b, size, pos, &content_len)) return nullptr;
    if (content_len > KVFS_MAX_FILE_SIZE) return nullptr;
    if (*pos + content_len > size) return nullptr;
    if (content_len) {
        uint32_t cap = kvfs_cap_round(content_len);
        n->content = (uint8_t*)kvfs_heap_alloc(cap);
        if (!n->content) return nullptr;
        kmemcpy(n->content, b + *pos, content_len);
        n->content_capacity = cap;
        n->size = content_len;
        *pos += content_len;
    }

    uint32_t nchild;
    if (!kget32(b, size, pos, &nchild)) return nullptr;
    if (nchild > KVFS_DIR_LIMIT) return nullptr;
    for (uint32_t i = 0; i < nchild; i++) {
        KVFSNode* c = kvfs_deser_node(b, size, pos, alloc);
        if (!c) return nullptr;             // child malformed
        if (!n->add_child(c)) return nullptr;  // would overflow children[]
    }
    return n;
}

bool KVFS::Deserialize(const uint8_t* buffer, size_t size) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (!buffer || size < 12) return false;

    size_t pos = 0;
    uint32_t magic = 0, version = 0, node_count = 0;
    if (!kget32(buffer, size, &pos, &magic)) return false;
    if (magic != KVFS_SERIAL_MAGIC) return false;
    if (!kget32(buffer, size, &pos, &version)) return false;
    if (version != KVFS_SERIAL_VERSION) return false;
    if (!kget32(buffer, size, &pos, &node_count)) return false;

    // only swap on full success so a malformed blob never corrupts the live tree.
    KVFSNode* new_root = kvfs_deser_node(buffer, size, &pos, &KVFS::AllocNode);
    if (!new_root) return false;

    // swap in the new tree, tear down the old, reset volatile state
    KVFSNode* old_root = root;
    root = new_root;
    root->parent = nullptr;
    cwd = root;
    kstrcpy(cwd_path, "/", KVFS_MAX_PATH);
    for (int i = 0; i < KVFS_MAX_FDS; i++) {
        if (fds[i].mpath) { KernelHeap::Free(fds[i].mpath); fds[i].mpath = nullptr; }
        fds[i].open = false; fds[i].node = nullptr;
    }
    PathCacheInvalidate();
    if (old_root) FreeTree(old_root);

    return true;
}

bool KVFS::TryWriteCrashDump(const char* path, const void* data, uint32_t len) {
    // the panic handler may interrupt a process holding g_vfs_lock, so it tries the
    // lock without spinning and returns false if busy.
    if (!g_vfs_lock.TryLock()) return false;
    bool ok = false;
    if (root) {
        // Mirror panic.cpp's old "mkdir parent then write" but via the _nolock
        // cores so we never re-enter the lock we just took by hand.
        PathBuf parent;
        int last_slash = -1;
        for (int i = 0; path[i] && i < KVFS_MAX_PATH - 1; i++)
            if (path[i] == '/') last_slash = i;
        if (last_slash > 0) {
            for (int i = 0; i < last_slash; i++) parent[i] = path[i];
            parent[last_slash] = 0;
            Mkdirs_nolock(parent);
        }
        ok = (WriteFile_nolock(path, data, len) == KVFS_OK);
    }
    g_vfs_lock.Unlock();
    return ok;
}

// this installs the /kurono tree and the compat symlink overlay before anything
// else, so later paths resolve instead of creating stray /system or /etc.
void KVFS::InstallCanonicalLayout() {
    // real directories under /kurono (the single home for everything)
    static const char* real_dirs[] = {
        "/kurono",
        // core os
        "/kurono/system",
        "/kurono/system/bin",
        "/kurono/system/lib",
        "/kurono/system/drivers",
        "/kurono/system/drivers/wifi",
        "/kurono/system/drivers/audio",
        "/kurono/system/drivers/video",
        "/kurono/system/config",          // the compat /etc target
        "/kurono/system/config/kurono",
        "/kurono/system/config/network",
        "/kurono/system/config/wifi",
        "/kurono/system/boot",
        "/kurono/system/security",
        "/kurono/system/scripts",
        "/kurono/system/themes",
        // linux compat (linker libs live here; /lib + /usr/lib point in)
        "/kurono/linux",
        "/kurono/linux/compat",
        "/kurono/linux/compat/bin",
        "/kurono/linux/compat/lib",
        "/kurono/linux/linker",
        "/kurono/linux/bridge",
        "/kurono/linux/drivers",
        // windows compat
        "/kurono/windows",
        "/kurono/windows/System32",
        "/kurono/windows/Users",
        "/kurono/windows/Program Files",
        // native apps + packages
        "/kurono/apps",
        "/kurono/apps/bin",
        "/kurono/apps/lib",
        "/kurono/packages",
        // all user data
        "/kurono/user",
        "/kurono/user/home",
        "/kurono/user/home/user",
        "/kurono/user/home/user/Documents",
        "/kurono/user/home/user/Downloads",
        "/kurono/user/home/user/Desktop",
        "/kurono/user/home/user/Pictures",
        "/kurono/user/home/user/Music",
        "/kurono/user/home/user/Videos",
        "/kurono/user/shared",
        // live state, conceptually cleared on boot
        "/kurono/runtime",
        "/kurono/runtime/proc",
        "/kurono/runtime/dev",
        "/kurono/runtime/tmp",
        "/kurono/runtime/sockets",
        // persistent var
        "/kurono/var",
        "/kurono/var/log",
        "/kurono/var/lib",
        "/kurono/var/updates",
        "/kurono/var/state",
        nullptr,
    };
    for (int i = 0; real_dirs[i]; i++) Mkdirs_nolock(real_dirs[i]);

    // /usr must be a REAL dir so the per-subdir symlinks (/usr/bin, /usr/lib)
    // can live inside it; /usr/share stays a real dir too.
    Mkdirs_nolock("/usr");
    Mkdirs_nolock("/usr/share");

    // a handful of bare FHS dirs that aren't remapped keep their own real homes;
    // nothing in the spec routes them into /kurono.
    Mkdirs_nolock("/sbin");
    Mkdirs_nolock("/lib64");
    Mkdirs_nolock("/root");
    Mkdirs_nolock("/opt");
    Mkdirs_nolock("/opt/kurono");
    Mkdirs_nolock("/mnt");
    Mkdirs_nolock("/mnt/usb");
    Mkdirs_nolock("/sys");
    Mkdirs_nolock("/boot");

    // compat symlinks: old top-level names -> canonical /kurono dirs
    // intermediate-component symlink following (Resolve + Mkdirs) makes
    // /system/lib/x, /etc/hostname, /home/user/... all resolve through here.
    Symlink_nolock("/system", "/kurono/system");
    Symlink_nolock("/home",   "/kurono/user/home");
    Symlink_nolock("/etc",    "/kurono/system/config");
    Symlink_nolock("/bin",    "/kurono/system/bin");
    Symlink_nolock("/lib",    "/kurono/linux/compat");
    Symlink_nolock("/usr/bin","/kurono/linux/compat/bin");
    Symlink_nolock("/usr/lib","/kurono/linux/compat/lib");
    Symlink_nolock("/tmp",    "/kurono/runtime/tmp");
    Symlink_nolock("/proc",   "/kurono/runtime/proc");
    Symlink_nolock("/dev",    "/kurono/runtime/dev");
    Symlink_nolock("/var",    "/kurono/var");
    Symlink_nolock("/apps",   "/kurono/apps");
    Symlink_nolock("/windows","/kurono/windows");

    PathCacheInvalidate();
}

void KVFS::BuildDefaultTree() {
    // lay the canonical /kurono tree + compat symlinks FIRST; every path below
    // (and in every later boot stage) resolves through the overlay.
    InstallCanonicalLayout();

    // remaining seed dirs - these resolve through the symlinks into /kurono. the
    // top-level names (/etc, /home, /var, ...) are now symlinks, so Mkdirs walks
    // through them into the real dirs.
    const char* dirs[] = {
        "/usr/share",
        "/etc/kurono", "/etc/network", "/etc/wifi",
        "/home/user", "/home/user/Documents", "/home/user/Downloads",
        "/home/user/Desktop", "/home/user/Pictures", "/home/user/Music",
        "/home/user/Videos",
        "/var/log", "/var/lib", "/var/cache",
        nullptr,
    };

    for (int i = 0; dirs[i]; i++) Mkdirs(dirs[i]);

    WriteString("/etc/kurono/os-release",
        "NAME=\"Kurono OS\"\nVERSION=\"0.7.9\"\nID=kurono\nPRETTY_NAME=\"Kurono OS 0.7.9\"\n");
    WriteString("/etc/kurono/hostname", "kurono-machine\n");
    WriteString("/etc/kurono/version", "0.7.9");
    WriteString("/etc/kurono/passwd",
        "root:x:0:0:root:/root:/bin/ksh\nuser:x:1000:1000:User:/home/user:/bin/ksh\n");
    WriteString("/etc/network/interfaces",
        "auto lo\niface lo inet loopback\nauto eth0\niface eth0 inet dhcp\n");
    WriteString("/etc/wifi/wpa_supplicant.conf",
        "ctrl_interface=/var/run/wpa_supplicant\nnetwork={\n  ssid=\"KuronoNet\"\n  psk=\"kurono\"\n}\n");
    WriteString("/kurono/config/theme.json",
        "{\"name\":\"Kurono Dark\",\"accent\":\"#7C6FFF\",\"bg\":\"#0D0D2B\",\"glass\":true}");
    WriteString("/kurono/drivers/wifi/driver.ini",
        "[wifi]\ndriver=kurono_wifi_ng\nversion=1.0\nchips=Intel,Broadcom,Realtek,Atheros\n");
    WriteString("/proc/version", "Kurono 0.7.9 #1 SMP x86_64");
    WriteString("/proc/cpuinfo",
        "processor\t: 0\nvendor_id\t: KuronoChip\nmodel name\t: Kurono CPU @ 3.60GHz\ncpu cores\t: 4\n");
    WriteString("/proc/meminfo",
        "MemTotal:     8388608 kB\nMemFree:      4194304 kB\nMemAvailable: 5242880 kB\n");
    WriteString("/var/log/kurono.log", "[boot] Kurono OS started successfully.\n");
}

// NOTE: runs once at boot, single-threaded, BEFORE the scheduler starts.
// Holds NO g_vfs_lock and calls the public (locked) wrappers below - they
// acquire the lock without nesting. Adding a guard here would self-deadlock
// because BuildDefaultTree() calls the locked Mkdirs()/WriteString().
void KVFS::Init() {
    SerialLogger::Log("KVFS: Initializing...\r\n");

    for (int i = 0; i < KVFS_MAX_FDS; i++) {
        fds[i].open = false;
        fds[i].node = nullptr;
    }
    for (int i = 0; i < PATH_CACHE_N; i++) path_cache[i].valid = false;

    root = AllocNode("/", KVFS_DIR, 0755);
    cwd = root;
    kstrcpy(cwd_path, "/", KVFS_MAX_PATH);

    BuildDefaultTree();
    SetCwd("/home/user");

    SerialLogger::Log("KVFS: Ready.\r\n");
}

// shared-map coherence and inotify around the public writers and readers. each
// wrapper is one or two counter checks while nothing is mapped or watched.

// the absolute name of a node in the tree. false for an unlinked one.
bool KVFS::NodePath_nolock(const KVFSNode* node, char* out, int cap) {
    const KVFSNode* chain[64];
    int n = 0;
    for (const KVFSNode* k = node; k && n < 64; k = k->parent) chain[n++] = k;
    if (!n || chain[n - 1] != root) return false;
    int at = 0;
    for (int i = n - 2; i >= 0; i--) {
        if (at < cap - 1) out[at++] = '/';
        for (const char* c = chain[i]->name; *c && at < cap - 1; c++) out[at++] = *c;
    }
    if (!at) out[at++] = '/';
    out[at] = 0;
    return true;
}

// `path` with every symlink on the way resolved. false when the last component
// does not exist; out then holds the resolved parent plus that name.
bool KVFS::CanonPath(const char* path, char* out, int cap, bool follow, bool* is_dir) {
    PathBuf norm;
    if (is_dir) *is_dir = false;
    {
        KMountPath mp;
        if (kvfs_mount_lookup(path, follow, &mp) > 0) {
            kstrcpy(out, mp.full, cap);
            Ext4Inode in;
            if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return false;
            if (is_dir) *is_dir = kvfs_e4_is_dir(in);
            return true;
        }
    }
    SpinLockCpuGuard guard(g_vfs_lock);
    if (!norm.ok() || !NormalizePath(path, norm, KVFS_MAX_PATH)) return false;
    int len = kstrlen(norm);
    while (len > 1 && norm[len - 1] == '/') norm[--len] = 0;
    KVFSNode* node = follow ? Resolve_nolock(norm) : ResolveNoFollow_nolock(norm);
    if (node && NodePath_nolock(node, out, cap)) {
        if (is_dir) *is_dir = node->is_dir();
        return true;
    }
    int last = -1;
    for (int i = len - 1; i >= 0; i--) if (norm[i] == '/') { last = i; break; }
    kstrcpy(out, norm, cap);
    if (last > 0) {
        PathBuf name;
        kstrcpy(name, norm + last + 1, KVFS_MAX_PATH);
        norm[last] = 0;
        KVFSNode* dir = Resolve_nolock(norm);
        if (dir && NodePath_nolock(dir, out, cap)) {
            if (kstrlen(out) > 1) kstrcat(out, "/", cap);
            kstrcat(out, name, cap);
        }
    }
    return false;
}

const void* KVFS::NodeId(const char* path) {
    SpinLockCpuGuard guard(g_vfs_lock);
    return Resolve_nolock(path);
}

// node, offset and name of an open handle; null for a closed or mounted one
const void* KVFS::FdInfo(int fd, uint32_t* off, char* path, int cap, bool* last_writer) {
    SpinLockCpuGuard guard(g_vfs_lock);
    if (path) path[0] = 0;
    if (fd < 0 || fd >= KVFS_MAX_FDS || !fds[fd].open || fds[fd].mount || !fds[fd].node) return nullptr;
    const KVFSNode* node = fds[fd].node;
    if (off) *off = fds[fd].offset;
    if (last_writer) *last_writer = fds[fd].refs <= 1 && (fds[fd].flags & 2);
    if (node->dev_read || node->dev_write) return nullptr;
    if (path && !NodePath_nolock(node, path, cap)) path[0] = 0;
    return node;
}

// report an event on a path that exists (or just stopped existing)
static void kvfs_notify(const char* path, uint32_t mask, bool is_dir) {
    PathBuf c;
    KVFS::CanonPath(path, c, KVFS_MAX_PATH, false, nullptr);
    lsx::ino_event(c, mask, is_dir);
}

int KVFS::Read(int fd, void* buf, uint32_t len) {
    if (g_fmap_live) {
        uint32_t off = 0;
        const void* node = FdInfo(fd, &off, nullptr, 0, nullptr);
        if (node) lsx::fmap_flush(node, off, len);
    }
    return ReadRaw(fd, buf, len);
}

int KVFS::PRead(int fd, void* kbuf, uint32_t len, uint32_t off) {
    if (g_fmap_live) {
        const void* node = FdInfo(fd, nullptr, nullptr, 0, nullptr);
        if (node) lsx::fmap_flush(node, off, len);
    }
    return PReadRaw(fd, kbuf, len, off);
}

int KVFS::ReadFile(const char* path, void* buf, uint32_t max_len) {
    if (g_fmap_live) lsx::fmap_flush(NodeId(path), 0, 0);
    return ReadFileRaw(path, buf, max_len);
}

int KVFS::Write(int fd, const void* buf, uint32_t len, bool user) {
    struct FmapOrder { int idx = -1; ~FmapOrder() { if (idx >= 0) lsx::fmap_write_end(idx); } } order;
    if (g_fmap_live) order.idx = lsx::fmap_write_begin(FdInfo(fd, nullptr, nullptr, 0, nullptr));
    int r = WriteRaw(fd, buf, len, user);
    if (r > 0 && (g_fmap_live || g_ino_watches)) {
        uint32_t off = 0;
        PathBuf path;
        const void* node = FdInfo(fd, &off, path, KVFS_MAX_PATH, nullptr);
        if (node) {
            lsx::fmap_after_write(node, off - (uint32_t)r, (uint32_t)r);
            if (path[0]) lsx::ino_event(path, IN_MODIFY, false);
        }
    }
    return r;
}

int KVFS::PWrite(int fd, const void* kbuf, uint32_t len, uint32_t off) {
    struct FmapOrder { int idx = -1; ~FmapOrder() { if (idx >= 0) lsx::fmap_write_end(idx); } } order;
    if (g_fmap_live) order.idx = lsx::fmap_write_begin(FdInfo(fd, nullptr, nullptr, 0, nullptr));
    int r = PWriteRaw(fd, kbuf, len, off);
    if (r > 0 && (g_fmap_live || g_ino_watches)) {
        PathBuf path;
        const void* node = FdInfo(fd, nullptr, path, KVFS_MAX_PATH, nullptr);
        if (node) {
            lsx::fmap_after_write(node, off, (uint32_t)r);
            if (path[0]) lsx::ino_event(path, IN_MODIFY, false);
        }
    }
    return r;
}

int KVFS::Close(int fd) {
    if (g_ino_watches) {
        PathBuf path;
        bool writer = false;
        const void* node = FdInfo(fd, nullptr, path, KVFS_MAX_PATH, &writer);
        int r = CloseRaw(fd);
        if (r == KVFS_OK && node && writer && path[0]) lsx::ino_event(path, IN_CLOSE_WRITE, false);
        return r;
    }
    return CloseRaw(fd);
}

int KVFS::Mkdir(const char* path, uint16_t mode) {
    int r = MkdirRaw(path, mode);
    if (r == KVFS_OK && g_ino_watches) kvfs_notify(path, IN_CREATE, true);
    return r;
}

int KVFS::Symlink(const char* path, const char* target) {
    int r = SymlinkRaw(path, target);
    if (r == KVFS_OK && g_ino_watches) kvfs_notify(path, IN_CREATE, false);
    return r;
}

int KVFS::CreateFile(const char* path, uint16_t mode) {
    int r = CreateFileRaw(path, mode);
    if (r == KVFS_OK && g_ino_watches) kvfs_notify(path, IN_CREATE, false);
    return r;
}

int KVFS::CreateFileExclusive(const char* path, uint16_t mode) {
    int r = CreateFileRawMode(path, mode, true);
    if (r == KVFS_OK && g_ino_watches) kvfs_notify(path, IN_CREATE, false);
    return r;
}

int KVFS::Rmdir(const char* path) {
    if (!g_ino_watches) return RmdirRaw(path);
    PathBuf c;
    CanonPath(path, c, KVFS_MAX_PATH, false, nullptr);
    int r = RmdirRaw(path);
    if (r == KVFS_OK) lsx::ino_event(c, IN_DELETE, true);
    return r;
}

int KVFS::Unlink(const char* path) {
    if (!g_ino_watches) return UnlinkRaw(path);
    PathBuf c;
    CanonPath(path, c, KVFS_MAX_PATH, false, nullptr);
    int r = UnlinkRaw(path);
    if (r == KVFS_OK) lsx::ino_event(c, IN_DELETE, false);
    return r;
}

// whole-file writers used by the kernel itself (editor, shell, services)
static void kvfs_wrote(const char* path, bool existed, uint32_t off, uint32_t len) {
    if (g_fmap_live) lsx::fmap_after_write(KVFS::NodeId(path), off, len);
    if (g_ino_watches) {
        if (!existed) kvfs_notify(path, IN_CREATE, false);
        kvfs_notify(path, IN_MODIFY, false);
        kvfs_notify(path, IN_CLOSE_WRITE, false);
    }
}

int KVFS::WriteFile(const char* path, const void* data, uint32_t len) {
    if (!g_fmap_live && !g_ino_watches) return WriteFileRaw(path, data, len);
    bool existed = Exists(path);
    int r = WriteFileRaw(path, data, len);
    if (r >= 0) {
        if (g_fmap_live) lsx::fmap_truncated(NodeId(path), len);
        kvfs_wrote(path, existed, 0, len);
    }
    return r;
}

int KVFS::AppendFile(const char* path, const void* data, uint32_t len) {
    if (!g_fmap_live && !g_ino_watches) return AppendFileRaw(path, data, len);
    bool existed = Exists(path);
    int at = existed ? GetFileSize(path) : 0;
    int r = AppendFileRaw(path, data, len);
    if (r >= 0) kvfs_wrote(path, existed, at > 0 ? (uint32_t)at : 0, len);
    return r;
}

int KVFS::WriteFileAt(const char* path, uint32_t offset, const void* data, uint32_t len) {
    int r = WriteFileAtRaw(path, offset, data, len);
    if (r >= 0 && (g_fmap_live || g_ino_watches)) kvfs_wrote(path, true, offset, len);
    return r;
}

int KVFS::Truncate(const char* path, uint32_t size) {
    if (!g_fmap_live && !g_ino_watches) return TruncateRaw(path, size);
    int before = GetFileSize(path);
    if (g_fmap_live) lsx::fmap_flush(NodeId(path), 0, 0);
    race_delay();   // kurono.racedelay
    // no writeback between the cut and the pages' cut: one that had read the old size
    // wrote the old end back
    const int ord = g_fmap_live ? lsx::fmap_write_begin(NodeId(path)) : -1;
    int r = TruncateRaw(path, size);
    if (r == KVFS_OK && before != (int)size && g_fmap_live) lsx::fmap_truncated(NodeId(path), size);
    if (ord >= 0) lsx::fmap_write_end(ord);
    if (r == KVFS_OK && before != (int)size) {
        if (g_ino_watches) kvfs_notify(path, IN_MODIFY, false);
    }
    return r;
}

int KVFS::Copy(const char* src, const char* dst) {
    if (!g_fmap_live && !g_ino_watches) return CopyRaw(src, dst);
    if (g_fmap_live) lsx::fmap_flush(NodeId(src), 0, 0);
    bool existed = Exists(dst);
    int r = CopyRaw(src, dst);
    if (r >= 0 && g_ino_watches) kvfs_notify(dst, existed ? IN_MODIFY : IN_CREATE, false);
    return r;
}

int KVFS::Move(const char* src, const char* dst) {
    if (!g_fmap_live && !g_ino_watches) return MoveRaw(src, dst);
    const void* old_node = g_fmap_live ? NodeId(src) : nullptr;
    if (old_node) lsx::fmap_flush(old_node, 0, 0);
    PathBuf from; PathBuf to;
    bool isdir = false;
    CanonPath(src, from, KVFS_MAX_PATH, false, &isdir);
    int r = MoveRaw(src, dst);
    if (r == KVFS_OK) {
        if (old_node) lsx::fmap_renamed(old_node, dst);
        CanonPath(dst, to, KVFS_MAX_PATH, false, nullptr);
        if (g_ino_watches) lsx::ino_moved(from, to, isdir);
    }
    return r;
}

// end of file.

// kurono.vfsreadtest=1: reads VFSTEST.BIN from the KURONO root as a lazy file and prints how long
// g_vfs_lock stayed held by one read, plus a checksum. run with and without readunlocked=0.
void KvfsLazyReadTest() {
    while (Timer::GetTicks() < 15000u) Scheduler::SleepMs(250);
    const uint32_t size = 32u << 20, chunk = 256u << 10;
    KVFS::WriteRootLazyFile("/tmp/vfstest.bin", "VFSTEST BIN", size);
    int fd = KVFS::Open("/tmp/vfstest.bin", 1);
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc(chunk);
    uint64_t sum = 0;
    uint32_t got_all = 0;
    g_vfs_read_hold_max = 0;
    uint32_t t0 = Timer::GetTicks();
    for (uint32_t off = 0; fd >= 0 && buf && off < size; off += chunk) {
        int got = KVFS::ReadHandleAt(fd, off, chunk, buf, nullptr);
        if (got <= 0) break;
        got_all += (uint32_t)got;
        for (int i = 0; i < got; i++) sum = sum * 31 + buf[i];
        Scheduler::SleepMs(1);
    }
    uint32_t ms = Timer::GetTicks() - t0;
    SerialLogger::Log("[vfsread] bytes="); SerialLogger::LogDec(got_all);
    SerialLogger::Log(" sum="); SerialLogger::LogHex64(sum);
    SerialLogger::Log(" ms="); SerialLogger::LogDec(ms);
    SerialLogger::Log(" held_max_kcyc="); SerialLogger::LogDec((uint32_t)(g_vfs_read_hold_max / 1000));
    SerialLogger::Log("\r\n");
    if (fd >= 0) KVFS::Close(fd);
    KernelHeap::Free(buf);
}
