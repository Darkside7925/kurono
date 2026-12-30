// named pipes over the pipe code, and mknod. a fifo is a kvfs node of type pipe with
// one shared read end and one shared write end, so dup, fork and close need no special handling.
#include "ls_internal.h"
#include "../system/limits.h"
#include "ls_fifo.h"
#include "ls_ipc.h"
#include "../fs/mount_table.h"
#include "../fs/pathbuf.h"

namespace lsx {
namespace {

constexpr int FIFO_MAX  = 32;
constexpr int FIFO_WAIT = 64;

struct Fifo {
    uint64_t key;              // kvfs inode, 0 = free
    int rsd, rgen, wsd, wgen;
    uint32_t ropens, wopens;   // bumped by every open, what a blocked peer waits on
    int waiters;
};
struct FifoWait { bool used; Process* task; int fifo; bool writer; int sd; uint32_t seen; };

Spinlock g_fifo_lock;
Fifo     g_fifo[FIFO_MAX];
FifoWait g_fwait[FIFO_WAIT];

bool alive(int sd, int gen) { return gen != 0 && UnixSocket::Gen(sd) == gen; }
bool idle(const Fifo& f) { return !f.waiters && !alive(f.rsd, f.rgen) && !alive(f.wsd, f.wgen); }

FifoWait* fwait_find_locked(Process* task) {
    for (int i = 0; i < FIFO_WAIT; i++) if (g_fwait[i].used && g_fwait[i].task == task) return &g_fwait[i];
    return nullptr;
}
// drop a parked open and the end it was holding
void fwait_abandon(Process* task) {
    int sd = -1;
    {
        SpinLockGuard g(g_fifo_lock);
        FifoWait* w = fwait_find_locked(task);
        if (!w) return;
        sd = w->sd;
        w->used = false;
        g_fifo[w->fifo].waiters--;
    }
    UnixSocket::Close(sd);
}

int parent_check(const char* path) {
    PathBuf par;
    if (!par.ok() || !path_copy(par, par.cap, path)) return -36;
    int i = ls_slen(par) - 1;
    while (i > 0 && par[i] != '/') i--;
    par[i > 0 ? i : 1] = 0;
    KVFSStatInfo si;
    if (KVFS::StatInfo(par, &si, true) != KVFS_OK) return -2;
    return (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT) ? 0 : -20;
}

}   // namespace

void fifo_task_gone(Process* task) { fwait_abandon(task); }

bool fifo_open(LinuxProcess* p, const char* resolved, uint32_t flags, int* sd, int64_t* ret) {
    *sd = -1;
    KVFSStatInfo si;
    if (KVFS::StatInfo(resolved, &si, true) != KVFS_OK || si.type != KVFS_PIPE) return false;
    if (flags & 0x200000) return false;                       // O_PATH
    if ((flags & L_O_CREAT) && (flags & 0x80)) { *ret = -17; return true; }   // O_EXCL
    if (flags & 0x10000) { *ret = -20; return true; }          // O_DIRECTORY
    if ((flags & 3) == 3 || (flags & 3) == 2) { *ret = -22; return true; }    // O_RDWR is not supported
    const bool writer = (flags & 3) == 1;
    const bool nonblock = (flags & L_O_NONBLOCK) != 0;
    if (p->euid != 0) {
        uint32_t m = si.mode;
        if (p->euid == si.uid) m >>= 6; else if (p->egid == si.gid) m >>= 3;
        if (!(m & (writer ? 2u : 4u))) { *ret = -13; return true; }
    }

    bool need_wait = false;
    int end = -1, drop = -1, err = 0;
    {
        SpinLockGuard g(g_fifo_lock);
        FifoWait* w = fwait_find_locked(p->task);
        if (w && p->poll_blocking && w->writer == writer && g_fifo[w->fifo].key == si.ino) {
            // the re-run of a parked open
            Fifo& f = g_fifo[w->fifo];
            const bool other = writer ? alive(f.rsd, f.rgen) : alive(f.wsd, f.wgen);
            end = w->sd;
            if (other || (writer ? f.ropens : f.wopens) != w->seen) { w->used = false; f.waiters--; }
            else need_wait = true;
        } else {
            if (w) { err = 1; }   // stale: a signal cut the last wait short, dropped below
            Fifo* f = nullptr;
            for (int i = 0; i < FIFO_MAX && !f; i++) if (g_fifo[i].key == si.ino) f = &g_fifo[i];
            for (int i = 0; i < FIFO_MAX && !f; i++)
                if (!g_fifo[i].key || idle(g_fifo[i])) { f = &g_fifo[i]; *f = {}; f->key = si.ino; }
            if (!f) { err = -23; Limits::Full(Limits::FIFO); }
            else if (!err) {
                const bool ra = alive(f->rsd, f->rgen), wa = alive(f->wsd, f->wgen);
                if (writer && nonblock && !ra) err = -6;                      // ENXIO
                else if (writer ? wa : ra) { end = writer ? f->wsd : f->rsd; UnixSocket::Retain(end); }
                else if (writer ? ra : wa) end = UnixSocket::Repeer(writer ? f->rsd : f->wsd);
                else {
                    int a = -1, b = -1;
                    if (UnixSocket::Pair(UnixSocket::UNIX_SOCK_STREAM, &a, &b) == 0) {
                        end = writer ? b : a;
                        drop = writer ? a : b;
                    }
                }
                if (!err && end < 0) err = -23;
                if (!err) {
                    if (writer) { f->wsd = end; f->wgen = UnixSocket::Gen(end); f->wopens++; }
                    else        { f->rsd = end; f->rgen = UnixSocket::Gen(end); f->ropens++; }
                    need_wait = !nonblock && !(writer ? ra : wa);
                    if (need_wait) {
                        FifoWait* n = nullptr;
                        for (int i = 0; i < FIFO_WAIT && !n; i++) if (!g_fwait[i].used) n = &g_fwait[i];
                        if (!n) { err = -23; need_wait = false; }
                        else {
                            *n = { true, p->task, (int)(f - g_fifo), writer, end, writer ? f->ropens : f->wopens };
                            f->waiters++;
                        }
                    }
                }
            }
        }
    }
    if (err == 1) {   // drop the stale record and start over
        fwait_abandon(p->task);
        p->poll_blocking = false;
        return fifo_open(p, resolved, flags, sd, ret);
    }
    if (drop >= 0) {
        UnixSocket::Close(drop);
        // no writer yet: a reader sees end of file, but no hangup until one has
        // come and gone, like linux
        if (!writer && !err) UnixSocket::SetNoHup(end);
    }
    if (err) {
        if (end >= 0) UnixSocket::Close(end);
        *ret = err;
        return true;
    }
    if (need_wait) {
        const int64_t r = park_restart(p, ~0ull);
        if (r == -4 || r == -11) { fwait_abandon(p->task); p->poll_blocking = false; }
        *ret = r;
        return true;
    }
    p->poll_blocking = false;
    *sd = end;
    return true;
}

int64_t do_mknod(LinuxProcess* p, const char* resolved, uint32_t mode) {
    const uint32_t type = mode & 0170000;
    if (type == 0040000) return -1;                                   // a directory: mkdir
    if (type == 0020000 || type == 0060000 || type == 0140000) return -1;   // no device or socket nodes
    if (type != 0 && type != 0100000 && type != 0010000) return -22;
    const bool fifo = type == 0010000;
    const int old = LinuxSyscall::Umask(0);
    LinuxSyscall::Umask((uint32_t)old);
    const uint16_t perm = (uint16_t)(mode & 0777 & ~(uint32_t)old);

    PathBuf path;
    if (!path.ok() || !path_copy(path, path.cap, resolved)) return -36;
    KMountPath mp;
    if (MountTable::Any()) {
        int mr = MountTable::Resolve(path, false, &mp);
        if (mr < 0) return mr;
        if (!path_copy(path, path.cap, mp.full)) return -36;
    }
    if (AdminGate::PathNeedsElevation(path) && !AdminGate::AuthorizePathWrite(path, "mknod")) return -1;
    if (mp.hit) {
        Ext4Inode in;
        if (MountTable::VolStat(mp.m, mp.rest, &in) == 0) return -17;
        if (fifo) return -1;   // a mounted volume gets no fifos
        return MountTable::VolCreateFile(mp.m, mp.rest, perm);
    }
    if (KVFS::ResolveNoFollow(path)) return -17;
    int pc = parent_check(path);
    if (pc) return pc;
    const int r = fifo ? KVFS::MkFifo(path, perm) : KVFS::CreateFile(path, perm);
    if (r == KVFS_ERR_EXISTS) return -17;
    if (r == KVFS_ERR_NO_MEM) return -12;
    if (r == KVFS_ERR_FULL) return -28;
    if (r != KVFS_OK) return -2;
    KVFS::Chown(path, (uint16_t)p->euid, (uint16_t)p->egid);
    return 0;
}

}   // namespace lsx
// end of file.
