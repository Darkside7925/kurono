// O_ASYNC: a signal (SIGIO, or the one F_SETSIG names) to the F_SETOWN owner when
// an fd is ready: pipe, socket, terminal, inotify. it hangs on the wake keys poll
// and epoll waiters use, so every wake raises it too. user mode linux relies on it.
#include "ls_internal.h"
#include "../system/limits.h"
#include "ls_proclim.h"
#include "ls_async.h"

namespace {
constexpr int MAX_ASYNC = 256;
constexpr uint32_t O_ASYNC_ = 0x2000;
struct Async {
    const LinuxFd* tab;      // the fd table and the fd: one entry each
    int      fd;
    uint32_t key;            // the wake key while O_ASYNC is set, else 0
    int32_t  owner;          // F_SETOWN: > 0 a process, < 0 a process group
    int      sig;            // F_SETSIG, 0 = SIGIO
    uint32_t uid;            // who asked: it only reaches processes kill() would reach
};
Async    g_async[MAX_ASYNC];
Spinlock g_async_lock;       // leaf: nothing is posted under it
uint32_t g_async_on = 0;     // entries with a key: a wake costs one load without them
uint32_t g_async_n = 0;      // entries in use

Async* find_locked(const LinuxFd* tab, int fd, bool make) {
    Async* spare = nullptr;
    for (Async& a : g_async) {
        if (a.tab == tab && a.fd == fd) return &a;
        if (!a.tab && !spare) spare = &a;
    }
    if (!make || !spare) return nullptr;
    *spare = Async{tab, fd, 0, 0, 0, 0};
    __atomic_add_fetch(&g_async_n, 1u, __ATOMIC_RELAXED);
    return spare;
}
void set_key_locked(Async* a, uint32_t key) {
    if (!a->key && key) __atomic_add_fetch(&g_async_on, 1u, __ATOMIC_RELEASE);
    if (a->key && !key) __atomic_sub_fetch(&g_async_on, 1u, __ATOMIC_RELEASE);
    a->key = key;
}
}  // namespace

namespace lsx {

bool async_fcntl(LinuxProcess* p, int fd, int cmd, uint64_t arg, int64_t* ret) {
    if (cmd != 8 && cmd != 9 && cmd != 10 && cmd != 11 && cmd != 15 && cmd != 16) return false;
    struct { int32_t type, pid; } ex = { 0, 0 };   // f_owner_ex: 0 thread, 1 process, 2 group
    if (cmd == 15) {
        if (UAccess::CopyFromUser(&ex, arg, sizeof(ex)) != 0) { *ret = -14; return true; }
        if (ex.type < 0 || ex.type > 2 || ex.pid < 0) { *ret = -22; return true; }
    }
    int32_t owner = cmd == 15 ? (ex.type == 2 ? -ex.pid : ex.pid) : (int32_t)arg;
    if (cmd == 8 || cmd == 15) {
        bool there = owner == 0;
        for (int i = 0; i < LINUX_MAX_PROCS && !there; i++) {
            LinuxProcess* q = LinuxSyscall::GetProcess(i);
            there = q && !q->exited && (owner > 0 ? q->pid == (uint32_t)owner : q->pgid == (uint32_t)-owner);
        }
        if (!there) { *ret = -3; return true; }
    }
    if (cmd == 10 && (int64_t)arg > 63) { *ret = -22; return true; }
    SpinLockGuard g(g_async_lock);
    Async* a = find_locked(p->fds, fd, cmd == 8 || cmd == 10 || cmd == 15);
    switch (cmd) {
        case 8: case 15: if (a) { a->owner = owner; a->uid = p->euid; } else Limits::Full(Limits::ASYNC); *ret = a ? 0 : -12; break;
        case 10: if (a) a->sig = (int)arg; *ret = a ? 0 : -12; break;
        case 9:  *ret = a ? a->owner : 0; break;
        case 11: *ret = a ? a->sig : 0; break;
        default:
            ex.type = a && a->owner < 0 ? 2 : 1;
            ex.pid = a ? (a->owner < 0 ? -a->owner : a->owner) : 0;
            *ret = 1;
    }
    if (cmd != 16) return true;
    *ret = UAccess::CopyToUser(arg, &ex, sizeof(ex)) == 0 ? 0 : -14;
    return true;
}

// F_SETFL or FIOASYNC set the flags: follow O_ASYNC
void async_flags(LinuxProcess* p, int fd, uint32_t flags) {
    const bool on = (flags & O_ASYNC_) != 0;
    if (!on && !__atomic_load_n(&g_async_n, __ATOMIC_RELAXED)) return;
    // an eventfd and a timerfd take the flag and never signal, as on linux
    const bool can = p->fds[fd].type != LFD_EVENTFD && p->fds[fd].type != LFD_TIMERFD;
    const uint32_t key = on && can ? poll_key_of(p, fd) : 0;
    SpinLockGuard g(g_async_lock);
    if (Async* a = find_locked(p->fds, fd, on)) set_key_locked(a, key);
}

void async_closed(const LinuxFd* tab, int fd) {
    if (!__atomic_load_n(&g_async_n, __ATOMIC_RELAXED)) return;
    SpinLockGuard g(g_async_lock);
    for (Async& a : g_async)
        if (a.tab == tab && (fd < 0 || a.fd == fd)) {
            set_key_locked(&a, 0);
            a.tab = nullptr;
            __atomic_sub_fetch(&g_async_n, 1u, __ATOMIC_RELAXED);
        }
}

// something happened on the object behind key. callable where a poll waiter is woken,
// an interrupt included.
void async_event(uint32_t key) {
    if (!key || !__atomic_load_n(&g_async_on, __ATOMIC_ACQUIRE)) return;
    struct { int32_t owner; int sig; uint32_t uid; } hit[8];
    int n = 0;
    {
        SpinLockGuard g(g_async_lock);
        for (const Async& a : g_async) {
            if (!a.tab || a.key != key || !a.owner) continue;
            const int sig = a.sig ? a.sig : 29;
            bool dup = false;
            for (int i = 0; i < n; i++) dup |= hit[i].owner == a.owner && hit[i].sig == sig && hit[i].uid == a.uid;
            if (!dup && n < 8) { hit[n].owner = a.owner; hit[n].uid = a.uid; hit[n++].sig = sig; }
        }
    }
    for (int k = 0; k < n; k++)
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* q = LinuxSyscall::GetProcess(i);
            if (!q || q->exited) continue;
            if (hit[k].owner > 0 ? q->pid != (uint32_t)hit[k].owner : q->pgid != (uint32_t)-hit[k].owner) continue;
            // kill() asks an administrator for a process of another user; here nobody can be asked
            if (hit[k].uid != 0 && q->uid != hit[k].uid) continue;
            plim::siginfo_set(q, hit[k].sig, 1, 0, 0);   // POLL_IN
            sig_post(q, hit[k].sig);
            if (hit[k].owner > 0) break;
        }
}

}  // namespace lsx

// end of file.
