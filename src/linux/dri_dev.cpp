//  /dev/dri for Linux programs: Linux ABI half of the KLD drm userspace
//  interface. See dri_dev.h, ../kernel/kld_dri.h and kld/lx_emul/kimpl/lx_dri.h.
//
//  How a call works: the caller's syscall submits a request to the container
//  (one of 32 ring slots) and parks, restartably, exactly like poll(): the
//  frame is rewound so the syscall re-runs on wake and finds its pending
//  request by task. Each wake is one of: the request is done; the container
//  wants to touch the caller's memory (the CALLER copies it, here, in its own
//  address space, through the slot's bounce area); or nothing yet. A pending
//  SIGKILL cancels a queued request or abandons a served one. Other signals
//  stay pending until the call returns, as in a real uninterruptible ioctl.
//
//
//  end

#include "dri_dev.h"
#include "gpu_env.h"
#include "../ui/wayland_server.h"
#include "linux_syscall.h"
#include "uaccess.h"
#include "ls_internal.h"
#include "../kernel/kld_dri.h"
#include "../kernel/pmm.h"
#include "../kernel/vmm.h"
#include "../kernel/heap.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../proc/cgroup.h"
#include "../shell/shell.h"
#include "../drivers/timer.h"
#include "../kernel/elf_loader.h"
#include "../kernel/userspace.h"
#include "../kernel/kld_dri_proto.h"

namespace DriDev {

bool g_enabled = false;
static uint32_t g_test = 0;
static bool g_noreap = false;
static bool g_cgtest = false;      // rig: item 9
static uint32_t g_cg_id;
uint32_t TestCg() { return g_cg_id; }
static bool g_killnow = false;   // no 150 ms wait before a requested kill
static bool g_reapexit = false;  // rig (I1): queue the deferred group reap for a child that exited by itself
static bool g_runold = false;    // rig (I2): the first runner: RunProcessWithArgs + a kill from the op context
static bool g_runexit = false;   // a runner ends itself with Scheduler::Exit() after one job.
static uint32_t g_refs[512];   // open fd aliases per file index (dup, fork)
static inline uint32_t ref_ix(uint32_t id) { return (id & 0xFF) | (id & KldDri::TAG ? 256u : 0u); }

static bool has_token(const char* cmd, const char* tok) {
    if (!cmd) return false;
    uint32_t tl = 0; while (tok[tl]) tl++;
    const char* p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        const char* t = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if ((uint32_t)(p - t) == tl) {
            uint32_t i = 0; while (i < tl && t[i] == tok[i]) i++;
            if (i == tl) return true;
        }
    }
    return false;
}

static bool g_trace;   // kurono.kld.dri.trace=1: every ioctl, mmap and result on the serial log
static void trace_in(uint32_t pid, const char* what, uint32_t cmd) {
    if (!g_trace) return;
    SerialLogger::Log("[dri-in] "); SerialLogger::LogDec((int)pid); SerialLogger::Log(what); SerialLogger::LogHex(cmd); SerialLogger::Log("\r\n");
}
static void trace(const char* what, uint32_t pid, uint32_t cmd, int64_t res) {
    if (!g_trace) return;
    SerialLogger::Log("[dri-tr] "); SerialLogger::LogDec((int)pid); SerialLogger::Log(what); SerialLogger::LogHex(cmd);
    SerialLogger::Log(" = "); if (res < 0) { SerialLogger::Log("-"); res = -res; } SerialLogger::LogHex((uint64_t)res); SerialLogger::Log("\r\n");
}

void BootInit(const char* cmdline) {
    g_trace = has_token(cmdline, "kurono.kld.dri.trace=1");
    g_enabled = has_token(cmdline, "kurono.kld.dri=1");
    if (!g_enabled || !cmdline) return;
    const char* k = "kurono.kld.dri.test=";
    for (const char* p = cmdline; *p; p++) {
        uint32_t i = 0; while (k[i] && p[i] == k[i]) i++;
        if (!k[i] && (p == cmdline || p[-1] == ' ')) {
            uint32_t v = 0; const char* d = p + i;
            while (*d >= '0' && *d <= '9') v = v * 10 + (uint32_t)(*d++ - '0');
            g_test = v;
            break;
        }
    }
    if (has_token(cmdline, "kurono.kld.dri.noflush=1")) KldDri::SetNoFlush(true);   // rig
    g_killnow = has_token(cmdline, "kurono.kld.dri.killnow=1");
    g_runexit = has_token(cmdline, "kurono.kld.dri.runexit=1");
    g_runold = has_token(cmdline, "kurono.kld.dri.runold=1");
    g_reapexit = has_token(cmdline, "kurono.kld.dri.reapexit=1");
    g_cgtest = has_token(cmdline, "kurono.kld.dri.cg=1");                             // rig: item 9, cgroup memory ledger
    g_noreap = has_token(cmdline, "kurono.kld.dri.noreap=1");                         // rig: reap a killed child 10 s late
    SerialLogger::Log("[dri] kurono.kld.dri=1: /dev/dri appears when a drm container attaches\r\n");
}

uint32_t TestId() { return g_test; }

bool MayOpen(uint32_t pid, uint32_t node) { (void)pid; (void)node; return true; }

static int parse_node(const char* resolved) {
    const char* q = nullptr;
    if (resolved[0] == '/' && resolved[1] == 's' && resolved[2] == 'y') q = resolved + 16;   // "/system/dev/dri/"
    else q = resolved + 9;                                                                     // "/dev/dri/"
    if (q[0] == 'c' && q[1] == 'a' && q[2] == 'r' && q[3] == 'd' && (q[4] == '0' || q[4] == '1') && !q[5]) return q[4] - '0';
    if (q[0] == 'r' && q[1] == 'e' && q[2] == 'n' && q[3] == 'd' && q[4] == 'e' && q[5] == 'r' &&
        q[6] == 'D' && q[7] == '1' && q[8] == '2' && (q[9] == '8' || q[9] == '9') && !q[10]) return 120 + (q[9] - '0');
    return -1;
}

static bool starts(const char* s, const char* p) {
    while (*p) { if (*s++ != *p++) return false; }
    return true;
}

bool PathIsDri(const char* resolved) {
    return starts(resolved, "/system/dev/dri/") || starts(resolved, "/dev/dri/");
}

// run the caller's side of a pending request. returns true with *rep filled
// when it completed (the slot is released); false with *ret set when the
// syscall must return *ret now (parked, or aborted by SIGKILL).
static bool Drive(LinuxProcess* p, int slot, KldDri::Reply* rep, int64_t* ret) {
    for (;;) {
        KldDri::UaReq ua;
        int pr = KldDri::Poll(slot, &ua, rep);
        if (pr == KldDri::POLL_DONE) { KldDri::Release(slot); return true; }
        if (pr == KldDri::POLL_UACC) {
            // the checked copies: every page must be the program's own (a present kernel page is refused),
            // an untouched one is faulted in, and a fault in the middle comes back as bytes not copied.
            // they hold the caller's mm lock themselves.
            uint8_t* b = (uint8_t*)PMM::PhysToVirt(ua.bounce_phys);
            bool in = ua.dir == LXDRI_UA_FROM_USER;
            int64_t nc = (int64_t)(in ? UAccess::CopyFromUser(b, ua.ptr, ua.len) : UAccess::CopyToUser(ua.ptr, b, ua.len));
            if (nc) {
                static uint32_t said;      // a client bug or a gap in the range check: say which, a few times
                if (said++ < 8) {
                    SerialLogger::Log("[dri] user range refused ptr="); SerialLogger::LogHex(ua.ptr);
                    SerialLogger::Log(" len="); SerialLogger::LogDec((int)ua.len);
                    SerialLogger::Log(in ? " read\r\n" : " write\r\n");
                }
            }
            KldDri::UaFinish(slot, &ua, nc);
            continue;
        }
        if (LinuxSyscall::DriFatalPending(p)) { KldDri::Abandon(slot); *ret = -4; return false; }
        *ret = LinuxSyscall::DriPark((uint32_t)slot, KldDri::ReqReady);
        return false;
    }
}

int64_t Open(LinuxProcess* p, const char* resolved, uint32_t flags, int* file_out) {
    Process* t = p->task;
    if (!t) return -3;
    int minor = parse_node(resolved);
    if (minor < 0) return -2;
    int slot = KldDri::FindBound(t, LXDRI_K_OPEN, ~0u, (uint32_t)minor, flags, 0, 0);
    if (slot < 0) {
        if (!KldDri::Attached() || !KldDri::MinorAvailable((uint32_t)minor)) return -19;
        if (!MayOpen(p->pid, (uint32_t)minor)) return -13;
        int fid = KldDri::FileAlloc((uint32_t)minor);
        if (fid < 0) return fid;
        slot = KldDri::Submit(t, t->address_space, LXDRI_K_OPEN, (uint32_t)fid, (uint32_t)minor, flags,
                              p->pid, p->pid, p->euid, p->egid, flags, 0, 0, 0, 0);
        if (slot < 0) { KldDri::FileFree((uint32_t)fid); return slot; }
    }
    KldDri::Reply rep; int64_t ret = 0;
    if (!Drive(p, slot, &rep, &ret)) return ret;
    if (rep.result < 0) { KldDri::FileFree(rep.file); return rep.result; }
    // a new file owns its index: a live count here would be a bug elsewhere, so add instead of overwriting
    if (__atomic_add_fetch(&g_refs[ref_ix(rep.file)], 1u, __ATOMIC_SEQ_CST) != 1)
        SerialLogger::Log("[dri] file index reused with a live alias count\r\n");
    *file_out = (int)rep.file;
    return OPEN_READY;
}

void OpenAbort(int file) {
    KldDri::FileClose((uint32_t)file);   // the open succeeded but no fd could be made: never counted
}

// prime: DRM_IOCTL_PRIME_HANDLE_TO_FD / FD_TO_HANDLE (struct drm_prime_handle { handle, flags, fd }). the upstream
// code exports into the container's own fd table; the kernel turns the container fd into a dma-buf object and a real
// fd of the caller, and for an import tells the container which of its dma-bufs the caller's fd names.
static bool DriUserRange(LinuxProcess* p, uint64_t ptr, uint64_t len) { (void)p; return UAccess::AccessOk(ptr, len); }
static const uint32_t PRIME_H2F = 0xC00C642Du, PRIME_F2H = 0xC00C642Eu;
// DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD / FD_TO_HANDLE (struct drm_syncobj_handle: 16 bytes).
// these export a sync_file (or a drm_syncobj_file) instead of a dma-buf; the fd is the
// same opaque container-fd bridge, the kernel does not interpret the object.
static const uint32_t SYNCOBJ_H2F = 0xC01064C1u, SYNCOBJ_F2H = 0xC01064C2u;
// newer headers add a 64 bit point behind it (24 bytes), and mesa passes that size. compared by exact number the
// container's own fd went back to the program. any size from the first one up is the same call.
static uint32_t known_size(uint32_t cmd) {
    const uint32_t SZ = 0x3FFFu << 16, base = cmd & ~SZ;
    static const uint32_t both[] = { SYNCOBJ_H2F, SYNCOBJ_F2H };
    for (uint32_t k : both)
        if (base == (k & ~SZ) && (cmd & SZ) > (k & SZ)) return k;
    return cmd;
}

// the ioctls of a dma-buf or sync fd are the upstream file's own (SYNC, EXPORT/IMPORT_SYNC_FILE, SYNC_IOC_MERGE,
// FILE_INFO, SET_DEADLINE): the container runs them, new fds land in the caller's table. only SET_NAME stays here, a
// label nobody reads.
static int32_t file_ioctl(LinuxProcess* p, LinuxFd* lfd, uint32_t cmd, uint64_t arg) {
    bool sync = lfd->type == LFD_SYNCFILE;
    trace_in(p->pid, sync ? " sync in " : " dmabuf in ", cmd);
    uint8_t type = (uint8_t)(cmd >> 8);
    if (type != (sync ? '>' : 'b')) return -25;
    if (!sync && (cmd & 0xFF) == 1) return 0;
    Process* t = p->task;
    if (!t) return -3;
    uint32_t cfd = sync ? KldDri::SyncFdCfd((uint32_t)lfd->backend_fd) : KldDri::DmabufCfd((uint32_t)lfd->backend_fd);
    if (!cfd) return -19;                       // the container that made it is gone
    int slot = KldDri::FindBound(t, LXDRI_K_FDIOCTL, cfd, cmd, arg, 0, 0);
    if (slot < 0) {
        slot = KldDri::Submit(t, t->address_space, LXDRI_K_FDIOCTL, cfd, cmd, arg,
                              p->pid, p->pid, p->euid, p->egid, lfd->flags, 0, 0, 0, 0);
        if (slot < 0) return slot;
    }
    KldDri::Reply rep; int64_t ret = 0;
    if (!Drive(p, slot, &rep, &ret)) return (int32_t)ret;
    trace(sync ? " sync ioctl " : " dmabuf ioctl ", p->pid, cmd, rep.result);
    return (int32_t)rep.result;
}

void KDone(uint32_t fdop, uint64_t cookie, int64_t result) {
    if (fdop == LXDRI_FDOP_CPU_READ) { WaylandServer::DmabufReady((uint32_t)cookie, result); return; }
    if (result == 0) return;                    // armed: FD_READY says the rest
    bool sync = (cookie & KldDri::FDKEY_SYNC) != 0;
    KldDri::FdUnarm(sync, (uint32_t)cookie & 0x1FFFFFFF, fdop);
}

int32_t Ioctl(LinuxProcess* p, LinuxFd* lfd, int fd, uint32_t cmd, uint64_t arg) {
    (void)fd;
    if (lfd->type == LFD_DMABUF || lfd->type == LFD_SYNCFILE) return file_ioctl(p, lfd, cmd, arg);
    trace_in(p->pid, " in ", cmd);
    Process* t = p->task;
    if (!t) return -3;
    uint32_t fid = (uint32_t)lfd->backend_fd;
    int slot = KldDri::FindBound(t, LXDRI_K_IOCTL, fid, cmd, arg, 0, 0);
    if (slot < 0) {
        if (!KldDri::FileAlive(fid)) return -19;   // ENODEV: the container is gone
        uint32_t sz = (cmd >> 16) & 0x3FFF;        // _IOC_SIZE
        if (sz && !UAccess::AccessOk(arg, sz)) return -14;
        uint32_t aux_cfd = 0, aux_fd = 0;
        const uint32_t cmd_sent = cmd;
        cmd = known_size(cmd);
        if ((cmd == PRIME_F2H || cmd == SYNCOBJ_F2H) &&
            DriUserRange(p, arg, cmd == SYNCOBJ_F2H ? 16 : 12)) {
            int32_t pfd = -1;
            if (!UAccess::CopyFromUser(&pfd, arg + 8, 4) && pfd >= 0 && pfd < LINUX_MAX_FDS &&
                p->fds[pfd].open) {
                LinuxFd* pf = &p->fds[pfd];
                if (cmd == PRIME_F2H && pf->type == LFD_DMABUF) {
                    aux_cfd = KldDri::DmabufCfd((uint32_t)pf->backend_fd);   // 0: exported by another container instance
                    aux_fd = (uint32_t)pfd;
                } else if (cmd == SYNCOBJ_F2H && pf->type == LFD_SYNCFILE) {
                    aux_cfd = KldDri::SyncFdCfd((uint32_t)pf->backend_fd);   // a sync_file this or another process exported
                    aux_fd = (uint32_t)pfd;
                }
            }
        }
        cmd = cmd_sent;             // the driver sees the size the program used
        slot = KldDri::Submit(t, t->address_space, LXDRI_K_IOCTL, fid, cmd, arg,
                              p->pid, p->pid, p->euid, p->egid, lfd->flags, 0, 0, 0, 0, aux_cfd, aux_fd);
        if (slot < 0) return slot;
    }
    KldDri::Reply rep; int64_t ret = 0;
    if (!Drive(p, slot, &rep, &ret)) return (int32_t)ret;
    trace(" ioctl ", p->pid, cmd, rep.result);
    cmd = known_size(cmd);
    if (cmd == PRIME_H2F && rep.exp_cfd) {
        if (rep.result != 0) { KldDri::DmabufRelease(rep.exp_cfd); return (int32_t)rep.result; }
        uint32_t id = 0;
        int rc = KldDri::DmabufCreate(&rep, rep.exp_cfd, &id);
        if (rc < 0) { KldDri::DmabufRelease(rep.exp_cfd); return rc; }
        uint32_t uflags = 0;
        UAccess::CopyFromUser(&uflags, arg + 4, 4);
        int nfd = LinuxSyscall::DriInstallFd(p, LFD_DMABUF, (int)id, uflags & 0x80000u);   // O_CLOEXEC kept as the fd's flag
        if (nfd < 0) { KldDri::DmabufUnref(id); return nfd; }
        int32_t out = nfd;
        if (UAccess::CopyToUser(arg + 8, &out, 4)) {    // the caller's argument vanished: take the fd back
            p->fds[nfd].open = false;
            KldDri::DmabufUnref(id);
            return -14;
        }
    }
    if (cmd == SYNCOBJ_H2F && rep.exp_cfd) {
        // a syncobj fd export: no frames, the fd only keeps the container's sync_file
        // (or drm_syncobj_file) alive and FD_TO_HANDLE hands the cfd back.
        if (rep.result != 0) { KldDri::DmabufRelease(rep.exp_cfd); return (int32_t)rep.result; }
        uint32_t id = 0;
        int rc = KldDri::SyncFdCreate(rep.exp_cfd, &id);
        if (rc < 0) { KldDri::DmabufRelease(rep.exp_cfd); return rc; }
        uint32_t uflags = 0;
        UAccess::CopyFromUser(&uflags, arg + 4, 4);
        int nfd = LinuxSyscall::DriInstallFd(p, LFD_SYNCFILE, (int)id, uflags & 0x80000u);
        if (nfd < 0) { KldDri::SyncFdUnref(id); return nfd; }
        int32_t out = nfd;
        if (UAccess::CopyToUser(arg + 8, &out, 4)) {
            p->fds[nfd].open = false;
            KldDri::SyncFdUnref(id);
            return -14;
        }
    }
    return (int32_t)rep.result;
}

int64_t Mmap(LinuxProcess* p, LinuxFd* lfd, uint64_t addr, uint64_t len, uint32_t prot,
             uint32_t flags, uint64_t offset) {
    if (lfd->type == LFD_DMABUF) {        // a dma-buf fd maps its frames the way a gem object does
        Process* tt = p->task;
        if (!tt || (flags & 0x10) || ((flags & 3) != 1 && (flags & 3) != 3) || (prot & 4)) return -22;
        if (len == 0 || offset & 4095) return -22;
        uint32_t did = (uint32_t)lfd->backend_fd;
        uint64_t total = KldDri::DmabufPages(did);
        if (!total) return -9;
        uint64_t np = (len + 4095) / 4096;
        if (len > ~0ull - 4096 || offset / 4096 + np > total) return -22;
        uint64_t* fr = (uint64_t*)KernelHeap::Alloc(np * 8);
        if (!fr) return -12;
        uint64_t at = 0;
        int rc = KldDri::DmabufFrames(did, offset / 4096, np, fr, &at);
        if (rc < 0) { KernelHeap::Free(fr); return rc; }
        int64_t r = LinuxSyscall::MapForeignFrames(tt, 0, np * 4096, prot, flags, fr, np, at);   // owns the references
        KernelHeap::Free(fr);
        return r;
    }

    Process* t = p->task;
    if (!t) return -3;
    // checked before rounding: (len + 4095) wraps for a huge length
    if (len == 0 || len > (1024ull << 20) || (offset & 4095) || (flags & 0x10) || (flags & 3) == 0 || (flags & 3) == 2)
        return (flags & 0x10) ? -22 : -22;                          // MAP_FIXED is refused, auto placement only
    uint64_t alen = (len + 4095) & ~4095ull;
    uint32_t fid = (uint32_t)lfd->backend_fd;
    int slot = KldDri::FindBound(t, LXDRI_K_MMAP, fid, 0, 0, offset, alen);
    if (slot < 0) {
        if ((flags & 3) != 1 && (flags & 3) != 3) return -22;      // MAP_SHARED only
        if (prot & 4) return -13;                                  // no PROT_EXEC on a device
        if (!KldDri::FileAlive(fid)) return -19;
        slot = KldDri::Submit(t, t->address_space, LXDRI_K_MMAP, fid, 0, 0,
                              p->pid, p->pid, p->euid, p->egid, lfd->flags, offset, alen, prot, flags);
        if (slot < 0) return slot;
    }
    KldDri::Reply rep; int64_t ret = 0;
    if (!Drive(p, slot, &rep, &ret)) return ret;
    trace(" mmap kb ", p->pid, (uint32_t)(alen >> 10), rep.result);
    if (rep.result < 0) return rep.result;
    uint64_t pages = alen / 4096;
    uint64_t* frames = (uint64_t*)KernelHeap::Alloc(pages * 8);
    if (!frames) return -12;
    uint64_t n = 0;
    uint64_t attr = 0;
    int rc = KldDri::ObjResolve(&rep, pages, frames, &n, &attr);
    if (rc < 0 || n != pages) {
        if (rc == 0) KldDri::FramesRelease(frames, n);
        KernelHeap::Free(frames);
        return rc < 0 ? rc : -22;
    }
    int64_t r = LinuxSyscall::MapForeignFrames(t, 0, alen, prot, flags, frames, n, attr);   // owns the n references
    KernelHeap::Free(frames);
    return r;
}

// read() on a drm fd: the event stream (page flip and vblank completions). nothing is asked of the container
// while no event is pending: a non-blocking read answers EAGAIN, a blocking one parks until the container's EVENT
// op (or the death of the file) wakes it. the container then serves a read that cannot block.
int64_t Read(LinuxProcess* p, LinuxFd* lfd, uint64_t buf, uint64_t count) {
    Process* t = p->task;
    if (!t) return -3;
    uint32_t fid = (uint32_t)lfd->backend_fd;
    int slot = KldDri::FindBound(t, LXDRI_K_READ, fid, 0, buf, 0, count);
    if (slot < 0) {
        if (!KldDri::FileAlive(fid)) return -19;
        if (count == 0) return 0;
        if (!UAccess::AccessOk(buf, count)) return -14;
        if (KldDri::FileEvBytes(fid) == 0) {
            if (lfd->flags & 0x800u) return -11;                                   // O_NONBLOCK
            if (LinuxSyscall::DriFatalPending(p)) return -4;
            return LinuxSyscall::DriPark(fid, KldDri::EvReady, 10);                 // returns with the syscall re-armed
        }
        if (count > 4096) count = 4096;       // one bounce page per request
        slot = KldDri::Submit(t, t->address_space, LXDRI_K_READ, fid, 0, buf,
                              p->pid, p->pid, p->euid, p->egid, lfd->flags, 0, count, 0, 0);
        if (slot < 0) return slot;
    }
    KldDri::Reply rep; int64_t ret = 0;
    if (!Drive(p, slot, &rep, &ret)) return ret;
    return rep.result;
}

int PathMinor(const char* resolved) { return parse_node(resolved); }
uint32_t FileMinor(const LinuxFd* lfd) { return lfd->type == LFD_DRM ? KldDri::FileMinor((uint32_t)lfd->backend_fd) : 0; }
uint32_t DmabufPages(uint32_t id) { return KldDri::DmabufPages(id); }
bool DmabufRef(uint32_t id) { return KldDri::DmabufRef(id); }
void DmabufUnref(uint32_t id) { KldDri::DmabufUnref(id); }

bool Retain(const LinuxFd* lfd) {
    if (lfd->type == LFD_DMABUF) return KldDri::DmabufRef((uint32_t)lfd->backend_fd);
    if (lfd->type == LFD_SYNCFILE) return KldDri::SyncFdRef((uint32_t)lfd->backend_fd);
    if (lfd->type == LFD_DRM) __atomic_add_fetch(&g_refs[ref_ix((uint32_t)lfd->backend_fd)], 1u, __ATOMIC_SEQ_CST);
    return true;
}

void FdClose(LinuxProcess* p, LinuxFd* lfd) {
    (void)p;
    if (lfd->type == LFD_DMABUF) { KldDri::DmabufUnref((uint32_t)lfd->backend_fd); return; }
    if (lfd->type == LFD_SYNCFILE) { KldDri::SyncFdUnref((uint32_t)lfd->backend_fd); return; }
    if (lfd->type != LFD_DRM) return;
    uint32_t idx = ref_ix((uint32_t)lfd->backend_fd);
    uint32_t left = __atomic_sub_fetch(&g_refs[idx], 1u, __ATOMIC_SEQ_CST);
    if (left == 0) KldDri::FileClose((uint32_t)lfd->backend_fd);
}

uint32_t Readiness(const LinuxFd* lfd) {
    if (lfd->type == LFD_SYNCFILE) return KldDri::FdPoll(true, (uint32_t)lfd->backend_fd, LXDRI_FDOP_ARM_READ) ? 1u : 0u;
    if (lfd->type == LFD_DMABUF) {
        uint32_t r = KldDri::FdPoll(false, (uint32_t)lfd->backend_fd, LXDRI_FDOP_ARM_READ | LXDRI_FDOP_ARM_WRITE);
        return ((r & LXDRI_FDOP_ARM_READ) ? 1u : 0u) | ((r & LXDRI_FDOP_ARM_WRITE) ? 4u : 0u);
    }
    if (lfd->type != LFD_DRM) return 4;
    uint32_t id = (uint32_t)lfd->backend_fd;
    if (!KldDri::FileAlive(id)) return 4 | 8 | 0x10;     // OUT | ERR | HUP
    return 4 | (KldDri::FileEvBytes(id) ? 1u : 0u);
}

// rig: unprivileged test processes
// the container cannot fork (it is multithreaded and holds broker mappings), so the
// kernel starts the test children: this same image run as uid 1000 with
// "--dri-child <mode> <handle> <arg>", one kernel process each.
struct Child { bool used; uint32_t mode, arg; volatile int state; volatile bool kill_req; int rc; uint32_t pid; uint64_t t0; };
static Child g_child[16];
static uint8_t g_pend[16];
static uint32_t g_pend_head, g_pend_tail;
static Spinlock g_child_lock;

// four persistent runner kernel processes; a kernel process cannot be ended safely by returning,
// so they wait for work forever.
static volatile uint32_t g_kill_pid;
void RequestKill(uint32_t pid) { g_kill_pid = pid; }

static void child_runner() {
  for (;;) {
    { uint32_t kp = g_kill_pid; if (kp && __sync_bool_compare_and_swap(&g_kill_pid, kp, 0)) Scheduler::KillProcessGroup(kp); }
    int h = -1;
    { SpinLockGuard g(g_child_lock); if (g_pend_head != g_pend_tail) h = g_pend[g_pend_tail++ % 16]; }
    if (h < 0) { Scheduler::SleepMs(10); continue; }
    if (g_child[h].mode == 11) {      // rig (I1): the shell's own path, `fdtest` = RunProcessWithArgs + DestroyProcess
        Child& c = g_child[h];
        static char sob[SHELL_OUTPUT_BUF];
        c.t0 = Timer::GetRealMs64(); c.state = 1;
        sob[0] = 0;
        KuronoShell::Execute("fdtest", sob, (int)sizeof sob);
        c.rc = 0; c.state = 2;
    } else {
        Child& c = g_child[h];
        Process* p = ElfLoader::LoadELF64FromVFS(c.mode == 8 ? "/usr/bin/fdtest" : "/usr/bin/kld-drmcirrus", "dri-child");   // mode 8 (I1): a small embedded program through the same launch path
        DetachedHandle dh;
        char hb[8], ab[16];
        static const char* const names[] = { "", "map-hold", "map-exit", "fork", "fuzz", "noop", "sleep", "hammer", "fdtest", "cgloop", "cganon", "shellfd", "dmasrv", "dmaexp", "modeset", "rdblock", "pollblock" };
        const char* mode = c.mode < 17 ? names[c.mode] : "map-exit";
        { uint32_t v = (uint32_t)h, n = 0; char t[8]; if (!v) t[n++] = '0'; while (v) { t[n++] = (char)('0' + v % 10); v /= 10; } uint32_t k = 0; while (n) hb[k++] = t[--n]; hb[k] = 0; }
        { uint32_t v = c.arg, n = 0; char t[12]; if (!v) t[n++] = '0'; while (v) { t[n++] = (char)('0' + v % 10); v /= 10; } uint32_t k = 0; while (n) ab[k++] = t[--n]; ab[k] = 0; }
        const char* av[] = { "kld-drmcirrus", "--dri-child", mode, hb, ab, nullptr };
        const char* envp[] = { "PATH=/usr/bin:/system/bin", nullptr };
        if (p && g_runold) {      // rig (I2): how the first version ran a child
            c.pid = p->pid; c.t0 = Timer::GetRealMs64(); c.state = 1;
            c.rc = Userspace::RunProcessWithArgs(p, av, envp, 1000, 1000);
            c.state = 2;
        } else if (!p || Userspace::SpawnDetached(p, av, envp, 1000, 1000, &dh) != 0) {
            SerialLogger::Log("[dri] child spawn failed\r\n");
            c.rc = -1; c.state = 2;
        } else {
            c.pid = p->pid;
            c.t0 = Timer::GetRealMs64();
            c.state = 1;
            if ((c.mode == 9 || c.mode == 10) && g_cgtest) {     // rig (item 9): a cgroup with a memory limit for this child
                {   // one cgroup per child: an unreaped leader keeps its address space ledger charged
                    char nm[16] = "dricg"; uint32_t v = c.pid, n = 5; char t[10]; int k = 0;
                    if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; }
                    while (k) nm[n++] = t[--k];
                    nm[n] = 0;
                    g_cg_id = Cgroup::Create(1, nm);
                    if (g_cg_id) { Cgroup::EnableController(g_cg_id, Cgroup::CTRL_MEMORY); Cgroup::SetMemoryMax(g_cg_id, 16ull << 20); }
                }
                if (!g_cg_id || !Cgroup::Attach(g_cg_id, p->pid)) SerialLogger::Log("[dri] cgroup attach failed\r\n");
            }
            bool killed = false;
            while (Userspace::DetachedAlive(dh)) {
                // a kill request waits until the process has run a little: killing one that is
                // still being launched is the scheduler's business, not this interface's.
                if (c.kill_req && !killed && Timer::GetRealMs64() - c.t0 >= (g_killnow ? 0u : 150u)) {
                    Scheduler::KillProcessGroup(c.pid);
                    killed = true;
                }
                Scheduler::SleepMs(5);
            }
            if (killed && g_noreap) Scheduler::SleepMs(10000);   // rig: the caller stays dead but unreaped
            Userspace::ReapDetached(dh);
            if (!killed && g_reapexit) Scheduler::DestroyProcess(p);   // rig (I1): the zombie leader nobody waits for
            c.rc = dh.exit_code;
            c.state = 2;
        }
    }
    if (g_runexit) Scheduler::Exit();   // rig (I2)
  }
}

int64_t ChildOp(uint32_t op, uint64_t a0, uint64_t a1) {
    if (op == 0xA7) {
        int h = -1;
        { SpinLockGuard g(g_child_lock);
          for (int i = 1; i < 16; i++) if (!g_child[i].used) { h = i; break; }
          if (h < 0 || g_pend_head - g_pend_tail >= 16) return -12;
          g_child[h] = Child();
          g_child[h].used = true; g_child[h].mode = (uint32_t)a0; g_child[h].arg = (uint32_t)a1; g_child[h].state = 0;
          g_pend[g_pend_head++ % 16] = (uint8_t)h; }
        static bool runners_started;
        if (!runners_started) {
            runners_started = true;
            for (int i = 0; i < 4; i++)
                Scheduler::SpawnKernelProcess("dri-child", child_runner, PRIO_NORMAL, 64, 64 * 1024);
        }
        return h;
    }
    if (a0 == 0 || a0 >= 16 || !g_child[a0].used) return -22;
    Child& c = g_child[a0];
    if (op == 0xA8) {
        if (c.state == 2) return 0;
        if (g_runold) {      // kills from here, after the wait.
            if (c.state != 1 || !c.pid || Timer::GetRealMs64() - c.t0 < (g_killnow ? 0u : 150u)) return -11;
            Scheduler::KillProcessGroup(c.pid);
            return 0;
        }
        c.kill_req = true;       // the child's own runner does the kill
        return 0;
    }
    if (op == 0xA9) return (int64_t)((uint64_t)c.state | ((uint64_t)c.pid << 8) | ((uint64_t)(c.rc & 0xff) << 40));
    if (op == 0xAA) { if (c.state == 1) return -16; SpinLockGuard g(g_child_lock); c.used = false; return 0; }
    return -22;
}

// a thread that was parked in a drm call resumes through its syscall; when that syscall now fails before
// reaching this file (the fd was closed by another thread, or names something else) the parked request
// is abandoned here, so slots never pile up and a reply never lands on the wrong call.
void StaleCheck(LinuxProcess* p, int fd) {
    if (!p || !p->task) return;
    int slot = KldDri::FindByTask(p->task);
    if (slot < 0) return;
    bool ok = false;
    if (fd >= 0 && fd < LINUX_MAX_FDS && p->fds[fd].open) {
        const LinuxFd& f = p->fds[fd];
        uint32_t id = (uint32_t)f.backend_fd, want = KldDri::ReqFile(slot);
        // a dma-buf's or sync fd's request names the container fd. without these two every such ioctl
        // that had to wait was thrown away and sent again, for ever.
        if (f.type == LFD_DRM)           ok = id == want;
        else if (f.type == LFD_DMABUF)   ok = KldDri::DmabufCfd(id) == want;
        else if (f.type == LFD_SYNCFILE) ok = KldDri::SyncFdCfd(id) == want;
    }
    if (!ok) KldDri::Abandon(slot);
}

void TaskGone(Process* task) { KldDri::TaskGone(task); }

void OnAttach(uint64_t as, uint32_t minors, const char* family, int server) {
    MakeSysfs(as, minors, family, server);
    KVFS::Mkdirs("/system/dev/dri");
    const char* const all[4] = { "/system/dev/dri/card0", "/system/dev/dri/renderD128",
                                 "/system/dev/dri/card1", "/system/dev/dri/renderD129" };
    const char* const* names = all + server * 2;
    for (int i = 0; i < 2; i++) {
        if (!(minors & (1u << i))) continue;
        if (!KVFS::Exists(names[i])) KVFS::CreateFile(names[i], 0666);
        KVFSNode* n = KVFS::Resolve(names[i]);
        if (n) n->type = KVFS_DEVICE;
    }
    GpuEnv::OnAttach(server, family);
}

void OnDetach(int server) {
    WaylandServer::DmabufLost(server);
    GpuEnv::OnDetach(server);
    // the nodes stay: opening them now answers ENODEV, not ENOENT.
}

}  // namespace DriDev

// end of file.
