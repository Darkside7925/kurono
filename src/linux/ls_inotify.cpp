// inotify: watches are kept by canonical path, events queue per instance in the
// linux wire format. the lock here is a leaf: nothing is taken under it, and
// pollers are woken after it is dropped.
#include "ls_internal.h"
#include "../system/limits.h"
#include "ls_inotify.h"
#include "../fs/fs_hooks.h"
#include "../fs/mount_table.h"
#include "../fs/pathbuf.h"

volatile uint32_t g_ino_watches = 0;

namespace lsx {
namespace {

constexpr int      INO_INST    = 128;
constexpr int      INO_WATCHES = 4096;
constexpr uint32_t INO_QCAP    = 32768;   // queued bytes per instance
constexpr uint32_t INO_HDR     = 16;

struct InoInst { bool used; int next_wd; uint8_t* q; uint32_t len; uint32_t last; uint32_t seq; bool over; bool pending; };
struct InoWatch { int inst; int wd; uint32_t mask; bool isdir; char* path; };
struct InoHdr { int32_t wd; uint32_t mask; uint32_t cookie; uint32_t len; };

Spinlock  g_ino_lock;
InoInst   g_inst[INO_INST];
InoWatch* g_watch[INO_WATCHES];
int       g_watch_hi = 0;   // highest slot ever used + 1
uint32_t  g_cookie = 0;

bool path_eq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// append one event. a full queue gets one IN_Q_OVERFLOW and drops the rest.
void push_locked(int i, int wd, uint32_t mask, uint32_t cookie, const char* name) {
    InoInst& in = g_inst[i];
    if (!in.used || !in.q) return;
    uint32_t nlen = 0;
    if (name && name[0]) {
        uint32_t n = 0; while (name[n]) n++;
        nlen = (n + 1 + 15) & ~15u;
    }
    if (in.len) {   // linux merges an event equal to the last one queued
        const InoHdr* l = (const InoHdr*)(in.q + in.last);
        if (l->wd == wd && l->mask == mask && l->cookie == cookie && l->len == nlen &&
            (!nlen || path_eq((const char*)(l + 1), name))) return;
    }
    if (in.len + INO_HDR + nlen > INO_QCAP - INO_HDR) {
        if (in.over) return;
        in.over = true;
        wd = -1; mask = IN_Q_OVERFLOW; cookie = 0; nlen = 0;
    }
    InoHdr* h = (InoHdr*)(in.q + in.len);
    h->wd = wd; h->mask = mask; h->cookie = cookie; h->len = nlen;
    if (nlen) {
        char* d = (char*)(h + 1);
        memset(d, 0, nlen);
        for (uint32_t k = 0; name[k]; k++) d[k] = name[k];
    }
    in.last = in.len;
    in.len += INO_HDR + nlen;
    in.seq++;
}

// remove watch slot w, queueing IN_IGNORED. returns the block to free.
InoWatch* drop_locked(int w, uint32_t* woke) {
    InoWatch* x = g_watch[w];
    if (!x) return nullptr;
    push_locked(x->inst, x->wd, IN_IGNORED, 0, nullptr);
    *woke |= 1u << x->inst;
    g_watch[w] = nullptr;
    __atomic_sub_fetch(&g_ino_watches, 1u, __ATOMIC_SEQ_CST);
    return x;
}

void free_watch(InoWatch* x) {
    if (!x) return;
    if (x->path) KernelHeap::Free(x->path);
    KernelHeap::Free(x);
}

void wake(uint32_t mask) {
    for (int i = 0; mask; i++, mask >>= 1)
        if (mask & 1u) poll_wake_key(poll_obj_key(INO_POLL_TYPE, i));
}

// deliver `ev` for path: to the watch on the parent (with the name) and to the
// watch on the file itself (self_ev, 0 = none).
void deliver(const char* path, uint32_t ev, uint32_t self_ev, uint32_t cookie, bool is_dir) {
    int slash = -1;
    for (int k = 0; path[k]; k++) if (path[k] == '/') slash = k;
    if (slash < 0) return;
    if (slash > 256 * 20) return;
    PathBuf dir;
    int dl = slash ? slash : 1;
    if (!dir.ok() || dl >= KVFS_MAX_PATH) return;
    memcpy(dir, path, (size_t)dl);
    dir[dl] = 0;
    const char* name = path + slash + 1;
    const uint32_t dirbit = is_dir ? IN_ISDIR : 0;
    uint32_t woke = 0;
    InoWatch* dead[8];
    int ndead = 0;
    {
        SpinLockGuard g(g_ino_lock);
        for (int w = 0; w < g_watch_hi; w++) {
            InoWatch* x = g_watch[w];
            if (!x) continue;
            bool hit = false;
            if (ev && (x->mask & ev) && path_eq(x->path, dir)) {
                push_locked(x->inst, x->wd, ev | dirbit, cookie, name);
                hit = true;
            } else if (self_ev && (x->mask & self_ev) && path_eq(x->path, path)) {
                push_locked(x->inst, x->wd, self_ev | dirbit, 0, nullptr);
                hit = true;
            }
            if (hit) woke |= 1u << x->inst;
            bool gone = (self_ev == IN_DELETE_SELF && path_eq(x->path, path)) ||
                        (hit && (x->mask & IN_ONESHOT));
            if (gone && ndead < 8) dead[ndead++] = drop_locked(w, &woke);
        }
    }
    for (int i = 0; i < ndead; i++) free_watch(dead[i]);
    wake(woke);
}

void release_slot(int i) {
    uint8_t* q = nullptr;
    for (int w = 0; w < g_watch_hi; w++) {
        InoWatch* dead = nullptr;
        {
            SpinLockGuard g(g_ino_lock);
            if (g_watch[w] && g_watch[w]->inst == i) {
                dead = g_watch[w];
                g_watch[w] = nullptr;
                __atomic_sub_fetch(&g_ino_watches, 1u, __ATOMIC_SEQ_CST);
            }
        }
        if (dead) free_watch(dead);
    }
    {
        SpinLockGuard g(g_ino_lock);
        q = g_inst[i].q;
        g_inst[i].q = nullptr;
        g_inst[i].used = false;
        g_inst[i].len = 0;
    }
    if (q) KernelHeap::Free(q);
}

bool slot_referenced(int slot) {
    for (int q = 0; q < LINUX_MAX_PROCS; q++) {
        const LinuxProcess* lp = LinuxSyscall::GetProcess(q);
        if (!lp || !lp->fds || lp->fds == g_dead_fds) continue;
        for (int fd = 0; fd < LINUX_MAX_FDS; fd++) {
            const LinuxFd* f = &lp->fds[fd];
            if (f->type == LFD_INOTIFY && f->backend_fd == slot && f->open) return true;
        }
    }
    return false;
}

}  // namespace

// free instances no descriptor names any more (close, exit, reap)
void ino_gc() {
    for (int i = 0; i < INO_INST; i++)
        if (g_inst[i].used && g_inst[i].q && !g_inst[i].pending && !slot_referenced(i)) release_slot(i);
}

int ino_alloc() {
    ino_gc();
    uint8_t* q = (uint8_t*)KernelHeap::Alloc(INO_QCAP);
    if (!q) return -12;
    {
        SpinLockGuard g(g_ino_lock);
        for (int i = 0; i < (int)Limits::Cap(Limits::INOTIFY); i++) {
            if (g_inst[i].used) continue;
            Limits::Used(Limits::INOTIFY, (uint32_t)i + 1);
            g_inst[i].used = true;
            g_inst[i].next_wd = 1;
            g_inst[i].q = q;
            g_inst[i].len = 0;
            g_inst[i].over = false;
            g_inst[i].pending = true;   // no fd names it yet: gc leaves it
            return i;
        }
    }
    Limits::Full(Limits::INOTIFY);
    KernelHeap::Free(q);
    return -24;
}

// the fd now names the slot
void ino_publish(int slot) {
    if (slot >= 0 && slot < INO_INST) g_inst[slot].pending = false;
}

// the slot was allocated but no fd could be
void ino_free(int slot) {
    if (slot >= 0 && slot < INO_INST) release_slot(slot);
}

int ino_add(int slot, const char* canon, uint32_t mask, bool isdir) {
    if (slot < 0 || slot >= INO_INST || !g_inst[slot].used) return -22;
    InoWatch* nw = (InoWatch*)KernelHeap::Alloc(sizeof(InoWatch));
    if (!nw) return -12;
    nw->path = (char*)KernelHeap::Alloc(KVFS_MAX_PATH);
    if (!nw->path) { KernelHeap::Free(nw); return -12; }
    int rc = -28;   // ENOSPC
    {
        SpinLockGuard g(g_ino_lock);
        int free_w = -1;
        const int wcap = (int)Limits::Cap(Limits::INOWATCH);
        for (int w = 0; w < wcap && (w < g_watch_hi || free_w < 0); w++) {
            InoWatch* x = g_watch[w];
            if (!x) { if (free_w < 0) free_w = w; continue; }
            if (x->inst == slot && path_eq(x->path, canon)) {
                if (mask & IN_MASK_CREATE) rc = -17;
                else {
                    x->mask = (mask & IN_MASK_ADD) ? (x->mask | mask) : mask;
                    rc = x->wd;
                }
                free_w = -2;
                break;
            }
        }
        if (free_w < 0) Limits::Full(Limits::INOWATCH);
        if (free_w >= 0) {
            nw->inst = slot;
            nw->wd = g_inst[slot].next_wd++;
            nw->mask = mask;
            nw->isdir = isdir;
            if (!path_copy(nw->path, KVFS_MAX_PATH, canon)) { KernelHeap::Free(nw->path); KernelHeap::Free(nw); return -36; }
            g_watch[free_w] = nw;
            if (free_w >= g_watch_hi) g_watch_hi = free_w + 1;
            Limits::Used(Limits::INOWATCH, (uint32_t)free_w + 1);
            __atomic_add_fetch(&g_ino_watches, 1u, __ATOMIC_SEQ_CST);
            rc = nw->wd;
            nw = nullptr;
        }
    }
    if (nw) { if (nw->path) KernelHeap::Free(nw->path); KernelHeap::Free(nw); }
    return rc;
}

int ino_remove(int slot, int wd) {
    InoWatch* dead = nullptr;
    uint32_t woke = 0;
    {
        SpinLockGuard g(g_ino_lock);
        for (int w = 0; w < g_watch_hi; w++)
            if (g_watch[w] && g_watch[w]->inst == slot && g_watch[w]->wd == wd) { dead = drop_locked(w, &woke); break; }
    }
    if (!dead) return -22;
    free_watch(dead);
    wake(woke);
    return 0;
}

uint32_t ino_pending(int slot) {
    if (slot < 0 || slot >= INO_INST) return 0;
    return __atomic_load_n(&g_inst[slot].len, __ATOMIC_ACQUIRE);
}

uint32_t ino_seq(int slot) {
    return (slot >= 0 && slot < INO_INST) ? g_inst[slot].seq : 0;
}

// move as many whole events as fit into kbuf. 0 = queue empty, -22 = the first
// event does not fit.
int ino_take(int slot, uint8_t* kbuf, uint32_t cap) {
    if (slot < 0 || slot >= INO_INST) return -22;
    SpinLockGuard g(g_ino_lock);
    InoInst& in = g_inst[slot];
    if (!in.used || !in.len) return 0;
    uint32_t n = 0;
    while (n < in.len) {
        uint32_t sz = INO_HDR + ((const InoHdr*)(in.q + n))->len;
        if (n + sz > cap) break;
        n += sz;
    }
    if (!n) return -22;
    memcpy(kbuf, in.q, n);
    for (uint32_t k = n; k < in.len; k++) in.q[k - n] = in.q[k];
    in.len -= n;
    in.last = in.last >= n ? in.last - n : 0;
    in.over = false;
    return (int)n;
}

void ino_event(const char* path, uint32_t mask, bool is_dir) {
    if (!g_ino_watches || !path || path[0] != '/') return;
    uint32_t self = 0;
    if (mask == IN_DELETE) self = IN_DELETE_SELF;
    else if (mask & (IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE)) self = mask;
    deliver(path, mask, self, 0, is_dir);
}

void ino_moved(const char* from, const char* to, bool is_dir) {
    if (!g_ino_watches) return;
    uint32_t cookie = __atomic_add_fetch(&g_cookie, 1u, __ATOMIC_SEQ_CST);
    deliver(to, 0, IN_DELETE_SELF, 0, is_dir);       // a replaced target goes away
    deliver(from, IN_MOVED_FROM, 0, cookie, is_dir);
    deliver(to, IN_MOVED_TO, 0, cookie, is_dir);
    // watches on the moved file, or below the moved directory, follow it
    int fl = 0; while (from[fl]) fl++;
    uint32_t woke = 0;
    PathBuf npp;
    if (!npp.ok()) return;
    {
        SpinLockGuard g(g_ino_lock);
        for (int w = 0; w < g_watch_hi; w++) {
            InoWatch* x = g_watch[w];
            if (!x) continue;
            int k = 0;
            while (k < fl && x->path[k] == from[k]) k++;
            if (k < fl || (x->path[fl] && x->path[fl] != '/')) continue;
            if (!x->path[fl] && (x->mask & IN_MOVE_SELF)) {
                push_locked(x->inst, x->wd, IN_MOVE_SELF, 0, nullptr);
                woke |= 1u << x->inst;
            }
            char* np = npp;
            int n = 0;
            for (; to[n] && n < KVFS_MAX_PATH - 1; n++) np[n] = to[n];
            for (int j = fl; x->path[j] && n < KVFS_MAX_PATH - 1; j++) np[n++] = x->path[j];
            np[n] = 0;
            ls_scpy(x->path, np, KVFS_MAX_PATH);
        }
    }
    wake(woke);
}

void ino_path_event(const char* path, uint32_t mask) {
    if (!g_ino_watches || !path || !path[0]) return;
    PathBuf c;
    if (!c.ok()) return;
    bool isdir = false;
    KVFS::CanonPath(path, c, c.cap, false, &isdir);
    ino_event(c, mask, isdir);
}

// inotify_add_watch, with the path already absolute
int ino_add_path(int slot, const char* res, uint32_t mask) {
    if (!(mask & IN_ALL_EVENTS)) return -22;
    PathBuf c;
    if (!c.ok()) return -12;
    bool isdir = false;
    bool found = KVFS::CanonPath(res, c, c.cap, !(mask & IN_DONT_FOLLOW), &isdir);
    if (!found) {   // not a kvfs node: a mounted volume or the static ext4 one
        KMountPath mp;
        Ext4Inode in;
        if (MountTable::Any() && MountTable::Resolve(c, true, &mp) >= 0 && mp.hit) {
            if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return -2;
            isdir = (in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
        } else if (!(Ext4::IsMounted() && Ext4::Exists(c))) {
            return -2;
        }
    }
    if ((mask & IN_ONLYDIR) && !isdir) return -20;
    return ino_add(slot, c, mask, isdir);
}

}  // namespace lsx

// end of file.
