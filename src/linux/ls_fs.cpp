// fs area: file/KVFS syscalls, stat family, getdents, /proc and /dev generators, ext4/block dev
#include "../ui/kcast.h"
#include "ls_internal.h"
#include "../fs/datafs.h"
#include "ls_async.h"
#include "ls_fifo.h"
#include "ls_inotify.h"
#include "ls_netlink.h"
#include "ls_proclim.h"
extern uint64_t hal_interrupt_total();      // /proc/stat counters
extern uint64_t sched_ctxt_total();
extern uint32_t nvme_io_inflight();
extern uint32_t ahci_io_inflight();
#include "../fs/fs_hooks.h"
#include "../fs/mount_table.h"   // datafs mount table routing
#include "../store/app_sandbox.h"
#include "../system/gfx_pack.h"    // the graphics pack layer
#include "ls_fs.h"
#include "kls.h"                   // the pc's name for uname

namespace {
// kls-elision helpers for the fs area (kurono.kls.fs=global reverts).

// type of an fd under the per-process fd table lock; -1 if closed. the elision
// gate looks at the slot here (the bodies then re-check the type they see).
int fs_fd_type_locked(LinuxProcess* p, int fd) {
    if (!p || !p->fds || fd < 0 || fd >= LINUX_MAX_FDS) return -1;
    FdTabHdr* h = fdt_hdr(p->fds);
    SpinLockGuard g(h->lock);
    if (!p->fds[fd].open) return -1;
    return (int)p->fds[fd].type;
}

// fstat of these types is a constant answer; no kvfs/ext4/proc state is read.
bool fs_fstat_const_type(int t) {
    return t == LFD_CONSOLE || t == LFD_PTY_MASTER || t == LFD_PTY_SLAVE ||
           t == LFD_DEVNULL || t == LFD_DEVURANDOM || t == LFD_DEVKSHELL ||
           t == LFD_SIGNALFD || t == LFD_TIMERFD || t == LFD_KCAST;
}

// paths whose resolution reaches state that is not lock-protected on this branch:
// /proc generators walk procs[], the /proc/self/fd substitution reads the fd table,
// /dev stat/open touches blkfd/kshell, and the firmware path writes kvfs via KldFw.
bool fs_elide_path_excluded(const char* p) {
    if (!p) return true;
    static const char* const k[] = {
        "/proc", "/system/proc", "/dev", "/system/dev",
        // ResolvePath's xlate table sends all of these to /system/lib/firmware,
        // where kld_fw_resolved -> KldFw::EnsureFile writes KVFS. (rev-b)
        "/system/lib/firmware", "/usr/lib/firmware", "/lib/firmware",
        "/usr/lib64/firmware", "/lib64/firmware"
    };
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        const char* q = k[i];
        int n = 0; while (q[n]) n++;
        int j = 0; while (p[j] == q[j] && j < n) j++;
        if (j == n && (p[n] == 0 || p[n] == '/')) return true;
    }
    return false;
}

// path of an fd under the fd table lock (getdents gate: a /dev or /proc dir must
// keep kls). false when the slot is closed or the path does not fit.
bool fs_fd_path_locked(LinuxProcess* p, int fd, char* out, int mx) {
    if (!p || !p->fds || !out || fd < 0 || fd >= LINUX_MAX_FDS) return false;
    FdTabHdr* h = fdt_hdr(p->fds);
    SpinLockGuard g(h->lock);
    if (!p->fds[fd].open) return false;
    const char* src = fd_path(&p->fds[fd]);
    int sl = 0; while (src[sl]) sl++;
    if (sl >= mx) { out[0] = 0; return false; }
    for (int i = 0; i <= sl; i++) out[i] = src[i];
    return true;
}

// copy a user path once and test THAT copy (a sibling thread rewriting the user
// string cannot race the elision condition). false = keep kls.
bool fs_path_copy_ok(uintptr_t uptr, char* out, int mx) {
    if (!uptr || !out) return false;
    int64_t n = UAccess::StrNCopyFromUser(out, uptr, (int)mx);
    if (n < 0 || n >= mx - 1) return false;
    return !fs_elide_path_excluded(out);
}

// take kls only when this call really was elided and the body turned out to need
// the old serializer (a slot changed type, or access got a special path); released
// on scope exit, so nothing below kls is ever taken while it is held.
struct FsKlsGuard {
    bool taken;
    explicit FsKlsGuard(bool need = false) : taken(false) { if (need) take(); }
    void take() { if (!taken && !kls_held_here()) { kls_lock(); taken = true; } }
    ~FsKlsGuard() { if (taken) kls_unlock(); }
};

// ext4 namespace operations and creating or truncating opens run without the big lock.
// the ext4 namespace lock serializes them. kurono.kls.ext4ns=global,
// kurono.kls.ext4=global, kurono.kls.fs=global or kurono.kls=global reverts.
bool ls_ext4ns_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.ext4ns=global") &&
                    !ls_boot_flag("kurono.kls.ext4=global") && !ls_boot_flag("kurono.kls.fs=global")) ? 1 : 0;
    return v == 1;
}
// "/a/b" -> "/a", "/a" -> "/"
void ns_parent_of(const char* path, char* out, int mx) {
    int n = 0; while (path[n] && n < mx - 1) { out[n] = path[n]; n++; }
    out[n] = 0;
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    int i = n - 1;
    while (i > 0 && out[i] != '/') i--;
    if (i <= 0) { out[0] = '/'; out[1] = 0; } else out[i] = 0;
}
// ext4 (and not KVFS) owns this resolved path for a namespace change. KVFS has neither the node nor,
// for a create, the parent directory, and ext4 has that parent. the decision is the same with or
// without kls. kurono.kls.ext4ns=global only changes where the call runs, not what it does. an
// open(O_CREAT) under a directory that only ext4 knows would otherwise make a flat KVFS node.
bool ns_ext4_owned(const char* resolved, bool create) {
    if (!resolved || resolved[0] != '/' || !Ext4::IsMounted()) return false;
    if (fs_elide_path_excluded(resolved)) return false;
    if (AdminGate::PathNeedsElevation(resolved)) return false;
    if (KVFS::Exists(resolved)) return false;
    if (create) {
        PathBuf par;
        if (!par.ok()) return false;
        ns_parent_of(resolved, par, KVFS_MAX_PATH);
        if (KVFS::Exists(par)) return false;
        if (!Ext4::IsDir(par)) return false;
    }
    return true;
}

// ring-3 /etc and /var union helpers.  /var/run and /var/lock stay RAM
// (they point at /run as on Linux), so they never fall back to the data volume.
bool fs_var_union_excluded(const char* p) {
    if (!p) return false;
    return ls_seq(p, "/var/run") || ls_starts(p, "/var/run/") ||
           ls_seq(p, "/var/lock") || ls_starts(p, "/var/lock/");
}
bool fs_union_data_path(const char* resolved) {
    if (!resolved) return false;
    if (MountTable::IsKuronoMountAt("/etc") &&
        (ls_seq(resolved, "/etc") || ls_starts(resolved, "/etc/"))) return true;
    if (MountTable::IsKuronoMountAt("/var") &&
        (ls_seq(resolved, "/var") || ls_starts(resolved, "/var/")) &&
        !fs_var_union_excluded(resolved)) return true;
    return false;
}
// map a data-volume-side resolved path to the generated system view used for
// existence checks / copy-up of shadowed directories.
bool fs_union_gen_path(const char* p, char* out, int mx) {
    if (!p || !out || mx <= 0) return false;
    const char* pre = nullptr;
    int plen = 0;
    if (ls_seq(p, "/etc") || ls_starts(p, "/etc/")) { pre = "/system/etc"; plen = 4; }
    else if (ls_seq(p, "/var/log") || ls_starts(p, "/var/log/")) { pre = "/system/log"; plen = 8; }
    else if (ls_seq(p, "/var/tmp") || ls_starts(p, "/var/tmp/")) { pre = "/system/tmp"; plen = 8; }
    else if ((ls_seq(p, "/var") || ls_starts(p, "/var/")) && !fs_var_union_excluded(p)) {
        pre = "/system/var"; plen = 4;
    } else return false;
    ls_scpy(out, pre, mx);
    ls_cat(out, p + plen, mx);
    return true;
}
// true when the union parent directory exists in the generated /system view
// (creating a new file inside it needs a data-side directory copy-up).
bool fs_union_parent_exists(const char* resolved) {
    PathBuf par;
    PathBuf gp;
    if (!par.ok() || !gp.ok()) return false;
    ns_parent_of(resolved, par, KVFS_MAX_PATH);
    if (!fs_union_gen_path(par, gp, KVFS_MAX_PATH)) return false;
    KVFSStatInfo ux;
    return KVFS::StatInfo(gp, &ux, true) == KVFS_OK;
}
}  // namespace

static bool path_set(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return false;
    int i = 0;
    if (s) { while (s[i] && i < cap - 1) { d[i] = s[i]; i++; } }
    d[i] = 0;
    return !s || s[i] == 0;
}
static bool path_add(char* d, int cap, const char* s) {
    int n = 0; while (d[n]) n++;
    if (!s) return true;
    for (int i = 0; s[i]; i++) {
        if (n + 1 >= cap) return false;
        d[n++] = s[i];
    }
    d[n] = 0;
    return true;
}
static bool path_names_ok(const char* p) {
    int n = 0;
    for (const char* q = p; ; q++) {
        if (*q == '/' || *q == 0) {
            if (n > 255) return false;
            n = 0;
            if (*q == 0) return true;
        } else n++;
    }
}

int LinuxSyscall::ResolvePath(const char* linux_path, char* kurono_path,
                                int max_len, LinuxProcess* p) {
    PathBuf abs;
    PathBuf procsub;
    PathBuf ubuf(4097);
    PathBuf fdsub;
    PathBuf devfd;
    PathBuf alt;
    if (!devfd.ok() || !abs.ok() || !procsub.ok() || !ubuf.ok() || !fdsub.ok() || !alt.ok()) return -12;
    if (!kurono_path || max_len <= 0) return -22;
    kurono_path[0] = 0;
    // SMAP: the syscall layer hands this function the raw user path pointer (it
    // re-validated the range, but the read is a supervisor access to a user
    // page). copy it once through UAccess so every read below is kernel memory;
    // a race that unmaps it mid-copy resolves to a path that cannot exist.
    if ((uint64_t)(uintptr_t)linux_path <= USER_SPACE_TOP) {
        int64_t n = UAccess::StrNCopyFromUser(ubuf, (uint64_t)(uintptr_t)linux_path, (int)ubuf.cap);
        if (n < 0) return -14;
        if (n >= KVFS_MAX_PATH) return -36;
        linux_path = ubuf;
    }
    if (!linux_path) return -22;
    // /dev/fd/N and /dev/stdin, stdout, stderr are names for /proc/self/fd/N: bash's <(cmd)
    // opens them and they did not exist
    if (ls_starts(linux_path, "/dev/fd") && (linux_path[7] == 0 || linux_path[7] == '/')) {
        if (!path_set(devfd, devfd.cap, "/proc/self/fd") || !path_add(devfd, devfd.cap, linux_path + 7)) return -36;
        linux_path = devfd;
    } else if (ls_seq(linux_path, "/dev/stdin")) linux_path = "/proc/self/fd/0";
    else if (ls_seq(linux_path, "/dev/stdout")) linux_path = "/proc/self/fd/1";
    else if (ls_seq(linux_path, "/dev/stderr")) linux_path = "/proc/self/fd/2";
    // /proc/self/fd/N[/rest] names an open fd's file (or directory): runtimes (bun, node)
    // open a directory once and then mkdir/stat/open "/proc/self/fd/N/child" through it.
    // substitute the fd's recorded path so every path syscall sees the real location.
    if (p && ls_starts(linux_path, "/proc/self/fd/")) {
        const char* q = linux_path + 14;
        int n = 0, digits = 0;
        while (*q >= '0' && *q <= '9' && digits < 6) { n = n * 10 + (*q - '0'); q++; digits++; }
        if (digits && (*q == 0 || *q == '/') && n < LINUX_MAX_FDS && p->fds[n].open && fd_path(&p->fds[n])[0] &&
            !ls_starts(fd_path(&p->fds[n]), "/dev/std")) {   // the console fds are cloned by open
            if (!path_set(fdsub, fdsub.cap, fd_path(&p->fds[n]))) return -36;
            if (*q && !path_add(fdsub, fdsub.cap, q)) return -36;
            linux_path = fdsub;
        }
    }

    // /proc/<self|pid>/{exe,cwd}: these are virtual symlinks. execve() of
    // /proc/self/exe is how busybox re-runs itself for an applet, so it must
    // resolve to the real image, not the static text file the vfs used to
    // carry.
    {
        const char* rest = nullptr;
        LinuxProcess* tp = nullptr;
        if (ls_starts(linux_path, "/proc/self/")) { tp = p; rest = linux_path + 11; }
        else if (ls_starts(linux_path, "/proc/") && linux_path[6] >= '0' && linux_path[6] <= '9') {
            const char* q = linux_path + 6;
            uint32_t pid = 0; int nd = 0;
            while (*q >= '0' && *q <= '9' && nd < 6) { pid = pid * 10 + (uint32_t)(*q - '0'); q++; nd++; }
            if (*q == '/') { tp = proc_lp_by_pid(pid); rest = q + 1; }
        }
        if (tp && rest) {
            const char* target = nullptr;
            if (ls_starts(rest, "exe") && (rest[3] == 0 || rest[3] == '/')) {
                target = (tp->task && tp->task->exe_path[0]) ? tp->task->exe_path
                       : (tp->name[0] ? tp->name : nullptr);
                rest += 3;
            } else if (ls_starts(rest, "cwd") && (rest[3] == 0 || rest[3] == '/')) {
                target = tp->cwd[0] ? tp->cwd : "/";
                rest += 3;
            }
            if (target && target[0] == '/') {
                if (!path_set(procsub, procsub.cap, target)) return -36;
                if (!path_add(procsub, procsub.cap, rest)) return -36;
                linux_path = procsub;
            }
        }
    }

    if (linux_path[0] != '/') {
        // relative path - prepend cwd. guard against an empty cwd (ls_slen==0
        // would index abs[-1]).
        if (!path_set(abs, abs.cap, p ? p->cwd : "/")) return -36;
        int alen = ls_slen(abs);
        if (alen == 0 || abs[alen - 1] != '/') if (!path_add(abs, abs.cap, "/")) return -36;
        if (!path_add(abs, abs.cap, linux_path)) return -36;
        // ring-3 /etc and /var unions: a process sitting in a generated
        // /system view (e.g. after cd /etc or cd /var/lib) addresses the union,
        // so keep relative names on the /etc or /var path instead of bypassing
        // the table as /system/*.
        if (ls_starts(abs, "/system/etc") && (abs[11] == 0 || abs[11] == '/')) {
            if (!path_set(alt, alt.cap, "/etc")) return -36;
            if (!path_add(alt, alt.cap, abs + 11)) return -36;
            if (!path_set(abs, abs.cap, alt)) return -36;
        } else if (ls_starts(abs, "/system/var") && (abs[11] == 0 || abs[11] == '/')) {
            if (!path_set(alt, alt.cap, "/var")) return -36;
            if (!path_add(alt, alt.cap, abs + 11)) return -36;
            if (!path_set(abs, abs.cap, alt)) return -36;
        } else if (ls_starts(abs, "/system/log") && (abs[11] == 0 || abs[11] == '/')) {
            if (!path_set(alt, alt.cap, "/var/log")) return -36;
            if (!path_add(alt, alt.cap, abs + 11)) return -36;
            if (!path_set(abs, abs.cap, alt)) return -36;
        }
    } else {
        if (!path_set(abs, abs.cap, linux_path)) return -36;
    }
    if (!path_names_ok(abs)) return -36;

    // app sandbox profile (store/app_sandbox.h): layered alpine roots and the sealed
    // trial view come before every other rule.
    if (p) {
        int ap = AppSandboxSlotProfile(LinuxSyscall::SlotOf(p));
        if (ap && AppSandbox::Resolve(ap, abs, kurono_path, max_len,
                                      [](const char* a, char* o, int m) { ResolvePath(a, o, m, nullptr); })) return 0;
    }
    // the installed graphics pack is visible to every Linux program at its usual
    // /usr and /etc paths, with no environment variables.
    if (GfxPack::ResolvePath(abs, kurono_path, max_len)) return 0;

    // table of (linux_prefix, kurono_prefix) substitutions.
    // ordering matters - longer prefixes must come first so /usr/lib64
    // matches before /usr.
    struct Xlate { const char* lin; const char* kur; };
    static const Xlate table[] = {
        { "/usr/lib64/",   "/system/lib/" },
        { "/usr/lib/",     "/system/lib/" },
        { "/usr/libexec/", "/system/libexec/" },
        { "/usr/bin/",     "/system/bin/" },
        { "/usr/sbin/",    "/system/bin/" },
        { "/usr/share/",   "/system/share/" },
        { "/usr/include/", "/system/include/" },
        { "/usr/local/",   "/system/local/" },
        { "/var/log/",     "/system/log/" },
        { "/var/log",      "/system/log" },
        { "/var/run/",     "/system/run/" },
        { "/var/run",      "/system/run" },
        { "/var/lock/",    "/system/run/lock/" },
        { "/var/lock",     "/system/run/lock" },
        { "/var/tmp/",     "/system/tmp/" },
        { "/var/tmp",      "/system/tmp" },
        { "/var/cache/",   "/system/var/cache/" },
        { "/var/cache",    "/system/var/cache" },
        { "/var/lib/",     "/system/var/lib/" },
        { "/var/lib",      "/system/var/lib" },
        { "/var/spool/",   "/system/var/spool/" },
        { "/var/spool",    "/system/var/spool" },
        { "/var/",         "/system/var/" },
        { "/etc/",         "/system/etc/" },
        { "/etc",          "/system/etc" },   // bare dir too: getdents(/etc) must list what stat(/etc/x) sees
        { "/proc/",        "/system/proc/" },
        { "/proc",         "/system/proc" },
        { "/dev/",         "/system/dev/" },
        { "/dev",          "/system/dev" },
        { "/sys/",         "/system/sys/" },
        { "/sys",          "/system/sys" },
        { "/run/",         "/system/run/" },
        { "/tmp/",         "/system/tmp/" },
        { "/tmp",          "/system/tmp" },
        { "/lib64/",       "/system/lib/" },
        { "/lib/",         "/system/lib/" },
        { "/sbin/",        "/system/bin/" },
        { "/bin/",         "/system/bin/" },
        // the bare directories too, or getdents lists kvfs /usr/bin while
        // stat of each entry looks in /system/bin and fails.
        { "/usr/bin",      "/system/bin" },
        { "/bin",          "/system/bin" },
        { nullptr, nullptr }
    };

    // Pass-through prefixes - these are already kurono-native.
    if (ls_starts(abs, "/system/") || ls_starts(abs, "/home/") ||
        ls_starts(abs, "/apps/")   || ls_starts(abs, "/linux/") ||
        ls_starts(abs, "/boot/")) {
        if (!path_set(kurono_path, max_len, abs)) return -36;
        kld_fw_resolved(kurono_path, max_len, p);
        return 0;
    }

    // ring-3 /var bare dir union: generated /system/var wins when the
    // data volume serves /var; KFS/off keeps today's pass-through /var.
    if (ls_seq(abs, "/var") && MountTable::IsKuronoMountAt("/var")) {
        KVFSStatInfo vy;
        if (KVFS::StatInfo("/system/var", &vy, true) == KVFS_OK)
            { if (!path_set(kurono_path, max_len, "/system/var")) return -36; }
        else
            { if (!path_set(kurono_path, max_len, "/var")) return -36; }
        kld_fw_resolved(kurono_path, max_len, p);
        return 0;
    }

    for (int i = 0; table[i].lin; i++) {
        if (ls_starts(abs, table[i].lin)) {
            int lin_len = ls_slen(table[i].lin);
            // a bare prefix ("/sys", "/dev", "/tmp", "/bin" ...) only matches a whole path
            // component: "/system" is not under "/sys". the bare match sent stat("/system")
            // to /system/systemtem while getdents(/) listed it, so `ls /` exited 1.
            if (table[i].lin[lin_len - 1] != '/' && abs[lin_len] != 0 && abs[lin_len] != '/') continue;
            if (!path_set(kurono_path, max_len, table[i].kur)) return -36;
            // Append the suffix after the matched prefix.
            if (!path_add(kurono_path, max_len, abs + lin_len)) return -36;
            // Ring-3 /etc union: when the data volume serves /etc, a
            // generated /system/etc/<rest> wins if it exists; otherwise the
            // lookup/create goes to the data volume's /etc/<rest>.
            if ((ls_seq(kurono_path, "/system/etc") || ls_starts(kurono_path, "/system/etc/")) &&
                MountTable::IsKuronoMountAt("/etc")) {
                KVFSStatInfo ux;
                if (KVFS::StatInfo(kurono_path, &ux, true) != KVFS_OK) {
                    if (!path_set(alt, alt.cap, "/etc")) return -36;
                    if (!path_add(alt, alt.cap, kurono_path + 11)) return -36;
                    if (!path_set(kurono_path, max_len, alt)) return -36;
                }
            }
            // Ring-3 /var union: generated /system/var (and the
            // /system/log,/system/tmp views) win if they exist; absent names
            // fall back to the data volume's /var path.  /var/run and /var/lock
            // stay RAM (the table sends them to /system/run[/lock]).
            if ((ls_seq(abs, "/var") || ls_starts(abs, "/var/")) &&
                MountTable::IsKuronoMountAt("/var") && !fs_var_union_excluded(abs)) {
                KVFSStatInfo vx;
                if (KVFS::StatInfo(kurono_path, &vx, true) != KVFS_OK)
                    if (!path_set(kurono_path, max_len, abs)) return -36;
            }
            kld_fw_resolved(kurono_path, max_len, p);
            return 0;
        }
    }

    // default: pass through unchanged
    if (!path_set(kurono_path, max_len, abs)) return -36;
    kld_fw_resolved(kurono_path, max_len, p);
    return 0;
}

//  syscall dispatcher

// close-on-exec tracking. the flag lives in LinuxFd::flags as O_CLOEXEC (0x80000). open()
// stores the flags of the caller already; every other fd-creating syscall that can take a
// CLOEXEC flag gets it applied here, after the real handler ran. dup/dup2/F_DUPFD clear
// it (linux semantics), dup3/F_DUPFD_CLOEXEC set it, execve closes the marked fds.

namespace lsx {
static bool proc_parse_u32(const char** pp, uint32_t* v) {
    const char* c = *pp;
    if (*c < '0' || *c > '9') return false;
    uint32_t n = 0; int nd = 0;
    while (*c >= '0' && *c <= '9' && nd < 10) { n = n * 10u + (uint32_t)(*c - '0'); c++; nd++; }
    *pp = c; *v = n;
    return nd > 0;
}

// one /proc target: a linux process (leader or thread) or a kernel task. the
// scheduler snapshot is copied here, under its short lock, so formatting never
// touches a Process* that could be reaped underneath us.

bool proc_resolve(const char* path, LinuxProcess* curp, ProcRef* r) {
    memset(r, 0, sizeof(*r));
    const char* c = path;
    if (ls_starts(c, "/system/proc")) c += 7;
    if (!ls_starts(c, "/proc")) return false;
    c += 5;
    if (*c == '/') c++;
    if (*c == 0) { r->ok = true; r->leaf = c; return true; }

    if (ls_starts(c, "self") && (c[4] == 0 || c[4] == '/')) {
        if (!curp || !curp->task) return false;
        r->lp = curp; r->kernel = false;
        r->top_pid = curp->pid; r->shown_pid = curp->pid;
        r->spid = curp->task->pid;
        c += 4;
    } else {
        uint32_t pid = 0;
        if (!proc_parse_u32(&c, &pid)) return false;
        if (*c != 0 && *c != '/') return false;
        r->top_pid = pid; r->shown_pid = pid;
        if (pid >= 100u && pid < KPID_BASE) {
            LinuxProcess* lp = proc_lp_by_pid(pid);
            if (!lp || !lp->task) return false;
            r->lp = lp; r->kernel = false; r->spid = lp->task->pid;
        } else {
            uint32_t spid = 0;
            if (!proc_sched_pid_for(pid, &spid)) return false;
            SchedulerProcessSnapshot s;
            if (!Scheduler::GetProcessSnapshotByPid(spid, &s)) return false;
            if (s.flags & PROCESS_FLAG_USER) return false;   // user tasks live in the linux id space
            r->kernel = true; r->spid = spid; r->snap = s; r->has_snap = true;
        }
    }
    if (*c == '/') c++;
    r->leaf = c;

    if (ls_starts(c, "task") && (c[4] == 0 || c[4] == '/')) {
        c += 4; if (*c == '/') c++;
        uint32_t tid = 0;
        if (!proc_parse_u32(&c, &tid)) return false;
        if (*c != 0 && *c != '/') return false;
        if (*c == '/') c++;
        r->has_task = true; r->tid = tid; r->shown_pid = tid; r->leaf = c;
        if (r->kernel) {
            if (tid != r->top_pid) return false;
            r->shown_pid = r->top_pid;
        } else {
            LinuxProcess* tl = proc_lp_by_pid(tid);
            if (!tl || !tl->task) return false;
            if (proc_group_lpid(tl) != proc_group_lpid(r->lp)) return false;
            r->lp = tl; r->spid = tl->task->pid;
        }
    }
    if (!r->kernel) {
        SchedulerProcessSnapshot s;
        if (Scheduler::GetProcessSnapshotByPid(r->spid, &s)) { r->snap = s; r->has_snap = true; }
    }
    r->ok = true;
    return true;
}

// true when the path names a numeric /proc/<pid> subtree whose pid has no live task. linux
// open() fails with ENOENT for such a path. if it succeeded, read would return zero bytes,
// and busybox killall (which writes through strchr of the stat line) would die on a null
// write when a process ended between its /proc listing and its read.
bool proc_numeric_pid_gone(const char* resolved) {
    const char* pp = resolved;
    if (ls_starts(pp, "/system/proc")) pp += 7;
    if (!ls_starts(pp, "/proc")) return false;
    pp += 5;
    if (*pp == '/') pp++;
    if (*pp < '0' || *pp > '9') return false;
    uint32_t pid = 0; int n = 0;
    while (*pp >= '0' && *pp <= '9') { if (n++ > 9) return false; pid = pid * 10u + (uint32_t)(*pp - '0'); pp++; }
    if (*pp != 0 && *pp != '/') return false;
    if (pid == 0) return false;
    ProcRef r;
    return !proc_resolve(resolved, LinuxSyscall::Current(), &r);
}

static bool proc_group(const ProcRef& r) {
    if (r.kernel) return false;
    if (r.has_task) return false;
    return !(r.lp && r.lp->task && r.lp->task->is_thread());
}

static void proc_cpu_ms(const ProcRef& r, bool group, uint64_t* user_ms, uint64_t* sys_ms) {
    *user_ms = 0; *sys_ms = 0;
    if (r.kernel) { hal_pid_cpu_ms(r.spid, user_ms, sys_ms, nullptr); return; }
    if (!r.lp || !r.lp->task) return;
    if (!group) { hal_pid_cpu_ms(r.lp->task->pid, user_ms, sys_ms, nullptr); return; }
    uint32_t pids[64];
    int n = Scheduler::CollectAddressSpacePids(r.lp->task->pid, pids, 64);
    if (n <= 0) { hal_pid_cpu_ms(r.lp->task->pid, user_ms, sys_ms, nullptr); return; }
    for (int i = 0; i < n; i++) {
        uint64_t u = 0, s = 0;
        hal_pid_cpu_ms(pids[i], &u, &s, nullptr);
        *user_ms += u; *sys_ms += s;
    }
}

static int proc_thread_count(const ProcRef& r, bool group) {
    if (r.kernel || !group || !r.lp || !r.lp->task) return 1;
    uint32_t pids[64];
    int n = Scheduler::CollectAddressSpacePids(r.lp->task->pid, pids, 64);
    return n > 0 ? n : 1;
}

static void proc_taskmem_kb(const ProcRef& r, bool group, uint64_t* heap_kb, uint64_t* frames_kb, uint64_t* peak_kb) {
    *heap_kb = 0; *frames_kb = 0; *peak_kb = 0;
    if (!TaskMem::On()) return;
    if (r.kernel) {
        TaskMem::Row row;
        if (TaskMem::GetForPid(r.spid, &row)) {
            *heap_kb = row.heap_bytes >> 10;
            *frames_kb = row.frame_bytes >> 10;
            *peak_kb = row.peak_bytes >> 10;
        }
        return;
    }
    if (!r.lp || !r.lp->task) return;
    uint32_t pids[64];
    int n = 1; pids[0] = r.lp->task->pid;
    if (group) { int gn = Scheduler::CollectAddressSpacePids(r.lp->task->pid, pids, 64); if (gn > 0) n = gn; }
    for (int i = 0; i < n; i++) {
        TaskMem::Row row;
        if (TaskMem::GetForPid(pids[i], &row)) {
            *heap_kb += row.heap_bytes >> 10;
            *frames_kb += row.frame_bytes >> 10;
            *peak_kb += row.peak_bytes >> 10;
        }
    }
}

static char proc_state_char(const ProcRef& r) {
    if (!r.has_snap) return 'R';
    switch (r.snap.state) {
        case Process_Running:    return 'R';
        case Process_Ready:      return 'R';
        case Process_Sleeping:   return 'S';
        case Process_Blocked:    return 'S';
        case Process_Terminated: return 'Z';
        default:                 return '?';
    }
}
static const char* proc_state_word(char c) {
    switch (c) {
        case 'R': return "running";
        case 'S': return "sleeping";
        case 'T': return "stopped";
        case 'Z': return "zombie";
        default:  return "unknown";
    }
}

void pb_s(ProcBuf* w, const char* s) {
    if (!s) return;
    while (*s && w->n < w->mx - 1) w->b[w->n++] = *s++;
    w->b[w->n] = 0;
}
void pb_u(ProcBuf* w, uint64_t v) {
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + (v % 10)); v /= 10; } while (v && n < 23);
    while (n > 0 && w->n < w->mx - 1) w->b[w->n++] = t[--n];
    w->b[w->n] = 0;
}
static void pb_i(ProcBuf* w, int64_t v) {
    if (v < 0) { pb_s(w, "-"); pb_u(w, (uint64_t)(-v)); }
    else pb_u(w, (uint64_t)v);
}
void pb_hex(ProcBuf* w, uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    char t[17]; int n = 0;
    if (v == 0) { pb_s(w, "0"); return; }
    while (v && n < 16) { t[n++] = hx[v & 0xF]; v >>= 4; }
    while (n > 0 && w->n < w->mx - 1) w->b[w->n++] = t[--n];
    w->b[w->n] = 0;
}

// memory of the named target. user: the process page tables. kernel: its
// committed kernel stack; the task heap is reported separately.
static void proc_mem(const ProcRef& r, bool group, uint32_t* rss_kb, uint32_t* shared_kb, uint32_t* pt_kb, uint64_t* vsize_kb) {
    *rss_kb = 0; *shared_kb = 0; *pt_kb = 0; *vsize_kb = 0;
    if (r.kernel) {
        *rss_kb = r.has_snap ? r.snap.stack_kb : 0;
        return;
    }
    if (!r.lp || !r.lp->task) return;
    MemAcct::SpaceMem sm = {0, 0, 0, 0};
    if (r.lp->task->address_space) MemAcct::QuerySpace(r.lp->task->address_space, 1000, &sm);
    *rss_kb = sm.rss_kb;
    *shared_kb = sm.shared_kb;
    *pt_kb = sm.pt_kb;
    *vsize_kb = linux_vm_size_kb(r.lp, sm.rss_kb);
    (void)group;   // threads share the address space
}

int proc_format_status(const ProcRef& r, char* out, int mx) {
    ProcBuf w{out, 0, mx};
    bool group = proc_group(r);
    uint64_t web = 0, wfr = 0, wpk = 0;
    proc_taskmem_kb(r, group, &web, &wfr, &wpk);
    uint32_t rss = 0, shr = 0, pt = 0; uint64_t vs = 0;
    proc_mem(r, group, &rss, &shr, &pt, &vs);

    const char* name = r.kernel ? (r.has_snap && r.snap.name[0] ? r.snap.name : "ktask")
                                : (r.lp && r.lp->name[0] ? r.lp->name : "process");
    // linux Name: is the comm (basename, <=15 chars), not the exec path.
    if (!r.kernel && name) {
        const char* base = name;
        for (const char* q = name; *q; q++) if (*q == '/') base = q + 1;
        static char namebuf[16];
        int nn = 0; while (base[nn] && nn < 15) { namebuf[nn] = base[nn]; nn++; }
        namebuf[nn] = 0;
        name = namebuf;
    }
    char st = proc_state_char(r);
    uint32_t tgid = r.kernel ? r.top_pid
                   : (r.lp && r.lp->task && r.lp->task->is_thread() ? proc_group_lpid(r.lp) : r.shown_pid);
    uint32_t ppid;
    if (r.kernel) {
        // linux shows the kernel threads as children of kthreadd (2); kurono's
        // scheduler tasks have parent_pid 0, so report 2 for them, except for
        // the root kernel task itself.
        ppid = r.has_snap ? r.snap.parent_pid : 0;
        if (!ppid && r.top_pid != 2) ppid = 2;
    } else {
        ppid = r.lp ? r.lp->ppid : 0;
    }
    uint32_t uid = r.kernel ? 0 : (r.lp ? r.lp->uid : 0);
    uint32_t gid = r.kernel ? 0 : (r.lp ? r.lp->gid : 0);
    uint32_t euid = r.kernel ? 0 : (r.lp ? r.lp->euid : 0);
    uint32_t egid = r.kernel ? 0 : (r.lp ? r.lp->egid : 0);

    pb_s(&w, "Name:\t");   pb_s(&w, name);  pb_s(&w, "\n");
    {   // the process's real umask, in octal
        uint32_t um = 022;
        int us = r.lp ? LinuxSyscall::SlotOf(r.lp) : -1;
        if (us >= 0) um = g_proc_umask[us];
        char ub[8] = { 'U','m','a','s','k',':','\t', 0 };
        pb_s(&w, ub);
        char o[6] = { '0', (char)('0' + ((um >> 6) & 7)), (char)('0' + ((um >> 3) & 7)), (char)('0' + (um & 7)), '\n', 0 };
        pb_s(&w, o);
    }
    pb_s(&w, "State:\t");  { char sc[2] = { st, 0 }; pb_s(&w, sc); }
    pb_s(&w, " (");        pb_s(&w, proc_state_word(st)); pb_s(&w, ")\n");
    pb_s(&w, "Tgid:\t");   pb_u(&w, tgid);  pb_s(&w, "\n");
    pb_s(&w, "Ngid:\t0\n");
    pb_s(&w, "Pid:\t");    pb_u(&w, r.shown_pid); pb_s(&w, "\n");
    pb_s(&w, "PPid:\t");   pb_u(&w, ppid);  pb_s(&w, "\n");
    pb_s(&w, "TracerPid:\t0\n");
    pb_s(&w, "Uid:\t");    pb_u(&w, uid); pb_s(&w, "\t"); pb_u(&w, euid);
    pb_s(&w, "\t");        pb_u(&w, euid); pb_s(&w, "\t"); pb_u(&w, euid); pb_s(&w, "\n");
    pb_s(&w, "Gid:\t");    pb_u(&w, gid); pb_s(&w, "\t"); pb_u(&w, egid);
    pb_s(&w, "\t");        pb_u(&w, egid); pb_s(&w, "\t"); pb_u(&w, egid); pb_s(&w, "\n");
    pb_s(&w, "FDSize:\t256\nGroups:\t0\n");
    pb_s(&w, "VmSize:\t"); pb_u(&w, vs); pb_s(&w, " kB\n");
    pb_s(&w, "VmRSS:\t");  pb_u(&w, rss); pb_s(&w, " kB\n");
    pb_s(&w, "RssAnon:\t"); pb_u(&w, rss >= shr ? rss - shr : 0); pb_s(&w, " kB\n");
    pb_s(&w, "RssShmem:\t"); pb_u(&w, shr); pb_s(&w, " kB\n");
    pb_s(&w, "VmPTE:\t");  pb_u(&w, pt); pb_s(&w, " kB\n");
    pb_s(&w, "Threads:\t"); pb_u(&w, (uint64_t)proc_thread_count(r, group)); pb_s(&w, "\n");
    pb_s(&w, "SigQ:\t0/16384\n");
    // kurono-specific lines: the task manager reads these to show the same
    // kernel stack / taskmem columns as the in-kernel one.
    pb_s(&w, "KuronoKernelTask:\t"); pb_u(&w, r.kernel ? 1 : 0); pb_s(&w, "\n");
    pb_s(&w, "KuronoSchedPid:\t");   pb_u(&w, r.spid); pb_s(&w, "\n");
    pb_s(&w, "KuronoState:\t");     pb_u(&w, r.has_snap ? (uint64_t)r.snap.state : 0ull); pb_s(&w, "\n");
    if (r.has_snap) {
        pb_s(&w, "KuronoPriority:\t"); pb_u(&w, r.snap.priority); pb_s(&w, "\n");
        pb_s(&w, "KuronoNice:\t");     pb_i(&w, r.snap.nice); pb_s(&w, "\n");
        pb_s(&w, "KuronoPrioTier:\t"); pb_u(&w, r.snap.prio_tier); pb_s(&w, "\n");
        pb_s(&w, "KuronoStack:\t");    pb_u(&w, r.snap.stack_kb); pb_s(&w, " kB\n");
        pb_s(&w, "KuronoStackCap:\t"); pb_u(&w, r.snap.stack_cap_kb); pb_s(&w, " kB\n");
        pb_s(&w, "KuronoStackGrows:\t"); pb_u(&w, r.snap.stack_grow_count); pb_s(&w, "\n");
        pb_s(&w, "KuronoCpuMs:\t");    pb_u(&w, r.snap.cpu_ms_total); pb_s(&w, " ms\n");
    }
    // the vm host task's own heap is tiny (~128 kb): the guest's ram is backed
    // separately, chunk by chunk as the guest touches it. report that backed ram
    // (low ram + resident high chunks) as the task's frames so the task manager
    // shows what the linux vm really uses.
    uint64_t guest_kb = 0;
    if (r.kernel && name) {
        const char* vh = "vmhost"; int k = 0;
        while (vh[k] && name[k] == vh[k]) k++;
        if (!vh[k] && !name[k])
            guest_kb = ((uint64_t)GuestMemoryManager::GetLowRAMSize() + GuestMemoryManager::ResidentBytes()) >> 10;
    }
    pb_s(&w, "KuronoTaskHeap:\t");   pb_u(&w, web); pb_s(&w, " kB\n");
    pb_s(&w, "KuronoTaskFrames:\t"); pb_u(&w, wfr + guest_kb); pb_s(&w, " kB\n");
    if (guest_kb) { pb_s(&w, "KuronoGuestRam:\t"); pb_u(&w, guest_kb); pb_s(&w, " kB\n"); }
    pb_s(&w, "KuronoTaskHeapPeak:\t"); pb_u(&w, wpk); pb_s(&w, " kB\n");
    return w.n;
}

int proc_format_statm(const ProcRef& r, char* out, int mx) {
    ProcBuf w{out, 0, mx};
    bool group = proc_group(r);
    uint32_t rss = 0, shr = 0, pt = 0; uint64_t vs = 0;
    proc_mem(r, group, &rss, &shr, &pt, &vs);
    uint64_t vsp = (vs * 1024ull) / 4096ull;
    uint64_t rsp = (uint64_t)(rss + 3) / 4ull;
    uint64_t shp = (uint64_t)(shr + 3) / 4ull;
    pb_u(&w, vsp); pb_s(&w, " "); pb_u(&w, rsp); pb_s(&w, " "); pb_u(&w, shp);
    pb_s(&w, " 0 0 "); pb_u(&w, vsp); pb_s(&w, " 0\n");
    return w.n;
}

int proc_format_stat(const ProcRef& r, char* out, int mx) {
    ProcBuf w{out, 0, mx};
    bool group = proc_group(r);
    uint32_t rss = 0, shr = 0, pt = 0; uint64_t vs = 0;
    proc_mem(r, group, &rss, &shr, &pt, &vs);
    uint64_t ums = 0, sms = 0;
    proc_cpu_ms(r, group, &ums, &sms);
    uint64_t utime = ums / 10ull;   // USER_HZ = 100
    uint64_t stime = sms / 10ull;

    const char* name = r.kernel ? (r.has_snap && r.snap.name[0] ? r.snap.name : "ktask")
                                : (r.lp && r.lp->name[0] ? r.lp->name : "process");
    char stc = proc_state_char(r);
    uint32_t ppid = r.kernel ? (r.has_snap ? r.snap.parent_pid : 0) : (r.lp ? r.lp->ppid : 0);
    uint32_t pgrp = r.kernel ? 0 : (r.lp ? r.lp->pgid : 0);
    uint32_t sid  = r.kernel ? 0 : (r.lp ? r.lp->sid : 0);
    int32_t tpgid = r.kernel ? -1 : (r.lp ? r.lp->ctty_pgrp : -1);
    uint32_t flags = r.kernel ? 0x00200000u : 0;   // PF_KTHREAD
    int nicev = r.has_snap ? r.snap.nice : 0;
    uint32_t prio = (uint32_t)(20 + nicev);
    uint32_t nthreads = (uint32_t)proc_thread_count(r, group);
    uint64_t vsize_b = r.kernel ? 0ull : vs * 1024ull;
    uint64_t rss_pages = (uint64_t)rss / 4ull;
    int exit_code = (!r.kernel && r.lp && r.lp->exited) ? r.lp->exit_code : 0;

    pb_u(&w, r.shown_pid); pb_s(&w, " ("); pb_s(&w, name); pb_s(&w, ") ");
    { char sc[2] = { stc, 0 }; pb_s(&w, sc); } pb_s(&w, " ");
    pb_u(&w, ppid);   pb_s(&w, " ");
    pb_u(&w, pgrp);   pb_s(&w, " ");
    pb_u(&w, sid);    pb_s(&w, " ");
    pb_u(&w, 0);      pb_s(&w, " ");         // tty_nr
    pb_i(&w, tpgid);  pb_s(&w, " ");
    pb_u(&w, flags);  pb_s(&w, " ");
    pb_u(&w, 0); pb_s(&w, " ");              // minflt
    pb_u(&w, 0); pb_s(&w, " ");              // cminflt
    pb_u(&w, 0); pb_s(&w, " ");              // majflt
    pb_u(&w, 0); pb_s(&w, " ");              // cmajflt
    pb_u(&w, utime); pb_s(&w, " ");
    pb_u(&w, stime); pb_s(&w, " ");
    pb_u(&w, 0); pb_s(&w, " ");              // cutime
    pb_u(&w, 0); pb_s(&w, " ");              // cstime
    pb_u(&w, prio);  pb_s(&w, " ");
    pb_i(&w, nicev); pb_s(&w, " ");
    pb_u(&w, nthreads); pb_s(&w, " ");
    pb_u(&w, 0); pb_s(&w, " ");              // itrealvalue
    pb_u(&w, 0); pb_s(&w, " ");              // starttime
    pb_u(&w, vsize_b); pb_s(&w, " ");
    pb_u(&w, rss_pages); pb_s(&w, " ");
    pb_u(&w, ~0ull); pb_s(&w, " ");          // rsslim
    pb_u(&w, 0); pb_s(&w, " ");              // startcode
    pb_u(&w, 0); pb_s(&w, " ");              // endcode
    pb_u(&w, 0); pb_s(&w, " ");              // startstack
    pb_u(&w, 0); pb_s(&w, " ");              // kstkesp
    pb_u(&w, 0); pb_s(&w, " ");              // kstkeip
    pb_u(&w, 0); pb_s(&w, " ");              // signal
    pb_u(&w, 0); pb_s(&w, " ");              // blocked
    pb_u(&w, 0); pb_s(&w, " ");              // sigignore
    pb_u(&w, 0); pb_s(&w, " ");              // sigcatch
    pb_u(&w, 0); pb_s(&w, " ");              // wchan
    pb_u(&w, 0); pb_s(&w, " ");              // nswap
    pb_u(&w, 0); pb_s(&w, " ");              // cnswap
    pb_u(&w, 17); pb_s(&w, " ");             // exit_signal (SIGCHLD)
    pb_u(&w, 0); pb_s(&w, " ");              // processor
    pb_u(&w, 0); pb_s(&w, " ");              // rt_priority
    pb_u(&w, 0); pb_s(&w, " ");              // policy
    pb_u(&w, 0); pb_s(&w, " ");              // delayacct_blkio_ticks
    pb_u(&w, 0); pb_s(&w, " ");              // guest_time
    pb_u(&w, 0); pb_s(&w, " ");              // cguest_time
    pb_u(&w, 0); pb_s(&w, " ");              // start_data
    pb_u(&w, 0); pb_s(&w, " ");              // end_data
    pb_u(&w, 0); pb_s(&w, " ");              // start_brk
    pb_u(&w, 0); pb_s(&w, " ");              // arg_start
    pb_u(&w, 0); pb_s(&w, " ");              // arg_end
    pb_u(&w, 0); pb_s(&w, " ");              // env_start
    pb_u(&w, 0); pb_s(&w, " ");              // env_end
    pb_i(&w, exit_code); pb_s(&w, "\n");
    return w.n;
}


// /proc/stat from the scheduler's per-cpu millisecond accounting. USER_HZ is
// 100, so a millisecond converts to a tick with *100/1000 (rounded down).
int proc_format_sys_stat(char* out, int mx) {
    ProcBuf w{out, 0, mx};
    const uint64_t HZ = 100;
    uint32_t ncpu = SMP::CpuCount();
    if (ncpu < 1) ncpu = 1;
    if (ncpu > (uint32_t)HAL_CPU_SLOTS) ncpu = (uint32_t)HAL_CPU_SLOTS;
    uint64_t au = 0, as = 0, ai = 0, at = 0;
    for (uint32_t c = 0; c < ncpu; c++) {
        uint64_t total = g_cpu_total_ms[c] * HZ / 1000ull;
        uint64_t user  = g_cpu_user_ms[c]  * HZ / 1000ull;
        uint64_t sys   = g_cpu_sys_ms[c]   * HZ / 1000ull;
        if (total < user + sys) total = user + sys;
        uint64_t idle = total - user - sys;
        au += user; as += sys; ai += idle; at += total;
        pb_s(&w, "cpu"); pb_u(&w, c); pb_s(&w, " ");
        pb_u(&w, user); pb_s(&w, " 0 "); pb_u(&w, sys); pb_s(&w, " ");
        pb_u(&w, idle); pb_s(&w, " 0 0 0 0 0 0\n");
    }
    pb_s(&w, "cpu ");
    pb_u(&w, au); pb_s(&w, " 0 "); pb_u(&w, as); pb_s(&w, " ");
    pb_u(&w, ai); pb_s(&w, " 0 0 0 0 0 0\n");
    // kernel time no task row owns (early boot, scheduler idle paths), in
    // USER_HZ ticks. the task manager's System group reads it as its own
    // "Kernel" row so the per-process figures plus it add up.
    pb_s(&w, "kurono_kernel ");
    pb_u(&w, hal_kernel_cpu_ms() * HZ / 1000ull); pb_s(&w, "\n");
    pb_s(&w, "intr "); pb_u(&w, hal_interrupt_total()); pb_s(&w, "\nctxt "); pb_u(&w, sched_ctxt_total()); pb_s(&w, "\n");
    pb_s(&w, "btime "); pb_u(&w, (uint64_t)TimeManager::RealtimeBaseSeconds()); pb_s(&w, "\n");
    pb_s(&w, "processes "); pb_u(&w, (uint64_t)Scheduler::next_pid); pb_s(&w, "\n");
    pb_s(&w, "procs_running "); pb_u(&w, (uint64_t)Scheduler::CountRunnableUser());
    pb_s(&w, "\nprocs_blocked "); pb_u(&w, (uint64_t)(nvme_io_inflight() + ahci_io_inflight()));   // block io in flight
    pb_s(&w, "\nsoftirq 0 0 0 0 0 0 0 0 0 0\n");
    (void)at;
    return w.n;
}

int proc_format_uptime(char* out, int mx) {
    ProcBuf w{out, 0, mx};
    uint64_t ms = Timer::GetRealMs64();
    uint32_t ncpu = SMP::CpuCount(); if (ncpu < 1) ncpu = 1; if (ncpu > (uint32_t)HAL_CPU_SLOTS) ncpu = HAL_CPU_SLOTS;
    uint64_t idle_ms = 0, total_ms = 0;
    for (uint32_t c = 0; c < ncpu; c++) {
        uint64_t t = g_cpu_total_ms[c];
        uint64_t u = g_cpu_user_ms[c] + g_cpu_sys_ms[c];
        total_ms += t;
        if (t > u) idle_ms += t - u;
    }
    (void)total_ms;
    pb_u(&w, ms / 1000ull); pb_s(&w, "."); pb_u(&w, (ms % 1000ull) / 10ull); pb_s(&w, " ");
    pb_u(&w, idle_ms / 1000ull); pb_s(&w, "."); pb_u(&w, (idle_ms % 1000ull) / 10ull); pb_s(&w, "\n");
    return w.n;
}

// /proc/diskstats: nvme goes through the controller's own counters (filesystems
// and the persist layer call NVMe:: directly), everything else through the
// generic block layer's per-device counters.
static void pb_disk_line(ProcBuf* w, uint32_t major, uint32_t minor, const char* name,
                         uint64_t reads, uint64_t sectors_read,
                         uint64_t writes, uint64_t sectors_written) {
    pb_u(w, major); pb_s(w, " "); pb_u(w, minor); pb_s(w, " "); pb_s(w, name);
    pb_s(w, " "); pb_u(w, reads);  pb_s(w, " 0 "); pb_u(w, sectors_read);
    pb_s(w, " 0 "); pb_u(w, writes); pb_s(w, " 0 "); pb_u(w, sectors_written);
    pb_s(w, " 0 0 0 0\n");
}
int proc_format_diskstats(char* out, int mx) {
    ProcBuf w{out, 0, mx};
    int n = BlockDev::Count();
    for (int i = 0; i < n; i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d || !d->present || !d->name[0]) continue;
        uint64_t reads = 0, sr = 0, writes = 0, sw = 0;
        BlockDev::GetStats(i, &reads, &sr, &writes, &sw);
        uint32_t major = 8;   // scsi/sata disk major
        if (ls_starts(d->name, "nvme")) {
            major = 259;
            if (NVMe::IsDetected()) {
                reads = NVMe::GetReadCount();
                writes = NVMe::GetWriteCount();
                sr = NVMe::GetBytesRead() / 512ull;
                sw = NVMe::GetBytesWritten() / 512ull;
            }
        }
        pb_disk_line(&w, major, (uint32_t)i, d->name, reads, sr, writes, sw);
    }
    if (n == 0 && NVMe::IsDetected()) {
        pb_disk_line(&w, 259, 0, "nvme0n1", NVMe::GetReadCount(),
                     NVMe::GetBytesRead() / 512ull, NVMe::GetWriteCount(),
                     NVMe::GetBytesWritten() / 512ull);
    }
    return w.n;
}

// /proc/partitions: the disks that are really there (it was a fixed 16 gb sda).
int proc_format_partitions(char* out, int mx) {
    ProcBuf w{out, 0, mx};
    pb_s(&w, "major minor  #blocks  name\n\n");
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d || !d->present || !d->name[0]) continue;
        pb_s(&w, ls_starts(d->name, "nvme") ? " 259        " : "   8        ");
        pb_u(&w, (uint64_t)i); pb_s(&w, "  ");
        pb_u(&w, d->capacity_lba * (uint64_t)d->sector_size / 1024ull); pb_s(&w, " ");
        pb_s(&w, d->name); pb_s(&w, "\n");
    }
    return w.n;
}

void proc_format_uuid(char* out) {
    uint8_t r[16] = {0};
    LinuxSyscall::GetRandomBytes(r, sizeof(r));
    r[6] = (uint8_t)((r[6] & 0x0F) | 0x40); r[8] = (uint8_t)((r[8] & 0x3F) | 0x80);   // version 4
    int p = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[p++] = '-';
        out[p++] = "0123456789abcdef"[r[i] >> 4];
        out[p++] = "0123456789abcdef"[r[i] & 15];
    }
    out[p++] = '\n'; out[p] = 0;
}

// live /proc/net/dev, the same counters the in-kernel task manager reads.
int proc_format_netdev(char* out, int mx) {
    ProcBuf w{out, 0, mx};
    pb_s(&w, "Inter-|   Receive                                                |  Transmit\n"
             " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
    int n = Network::GetInterfaceCount();
    NetworkInterface* ifs = Network::GetInterfaces();
    for (int i = 0; i < n; i++) {
        NetworkInterface* ni = &ifs[i];
        if (!ni->name[0]) continue;
        pb_s(&w, "  "); pb_s(&w, ni->name); pb_s(&w, ": ");
        pb_u(&w, ni->rx_bytes); pb_s(&w, " "); pb_u(&w, ni->rx_packets); pb_s(&w, " ");
        pb_u(&w, ni->rx_errors); pb_s(&w, " 0 0 0 0 0 ");
        pb_u(&w, ni->tx_bytes); pb_s(&w, " "); pb_u(&w, ni->tx_packets); pb_s(&w, " ");
        pb_u(&w, ni->tx_errors); pb_s(&w, " 0 0 0 0 0\n");
    }
    return w.n;
}

// uid_map/gid_map/setgroups: the initial user namespace's identity map. Claude
// Code reads /proc/self/uid_map before it sets up its cross-session messaging
// socket dir; an empty map read as "a user namespace without a uid mapping"
// and turned the feature off
static const char* const k_proc_leaf_files[] = {
    "status", "stat", "statm", "cmdline", "comm", "exe", "cwd", "task", "fd",
    "uid_map", "gid_map", "setgroups"
};
static const uint8_t k_proc_leaf_types[] = { 8, 8, 8, 8, 8, 10, 10, 4, 4, 8, 8, 8 };


// stat of a synthesized /proc entry. returns true when the path is ours
// (directory or virtual file); false lets the kvfs/ext4 lookup handle static
// /proc files such as /proc/cpuinfo.
static bool proc_stat_path(const char* resolved, uint32_t* mode, uint64_t* ino, uint64_t* size) {
    const char* pp = resolved;
    if (ls_starts(pp, "/system/proc")) pp += 7;
    if (!ls_starts(pp, "/proc")) return false;
    if (ls_seq(pp, "/proc") || ls_seq(pp, "/proc/")) {
        *mode = 0040555; *ino = 0x70000000ull; *size = 0; return true;
    }
    // the task directory itself has no <tid> leaf, so proc_resolve rejects it.
    const char* tpos = nullptr;
    for (const char* q = pp; *q; q++)
        if (ls_starts(q, "/task") && (q[5] == 0 || q[5] == '/')) tpos = q;
    if (tpos && (tpos[5] == 0 || (tpos[5] == '/' && tpos[6] == 0))) {
        PathBuf base;
        if (!base.ok()) return false;
        int bl = (int)(tpos - pp);
        if (bl <= 0 || bl >= base.cap) return false;
        memcpy(base, pp, (size_t)bl); base[bl] = 0;
        ProcRef r;
        if (!proc_resolve(base, LinuxSyscall::Current(), &r)) return false;
        *mode = 0040555; *ino = 0x71000000ull | ((uint64_t)r.top_pid << 4) | 1ull; *size = 0;
        return true;
    }
    ProcRef r;
    if (!proc_resolve(pp, LinuxSyscall::Current(), &r)) return false;
    if (!r.leaf || r.leaf[0] == 0) {
        *mode = 0040555; *ino = 0x71000000ull | ((uint64_t)r.shown_pid << 4); *size = 0;
        return true;
    }
    // /proc/<pid>/fd and fdinfo are directories; fd/N is a symlink. linux
    // tools (ls -l /proc/self/fd, lsof, bash's redirections) depend on it.
    if (ls_seq(r.leaf, "fd") || ls_seq(r.leaf, "fdinfo")) {
        *mode = 0040555; *ino = 0x73000000ull | ((uint64_t)r.shown_pid << 8); *size = 0;
        return true;
    }
    if (ls_starts(r.leaf, "fd/") || ls_starts(r.leaf, "fdinfo/")) {
        *mode = 0120777; *ino = 0x74000000ull | ((uint64_t)r.shown_pid << 8); *size = 0;
        return true;
    }
    if (ls_seq(r.leaf, "exe") || ls_seq(r.leaf, "cwd")) {
        *mode = 0120777; *ino = 0x72000000ull | ((uint64_t)r.shown_pid << 8); *size = 0;
        return true;
    }
    int n = (int)(sizeof(k_proc_leaf_files) / sizeof(k_proc_leaf_files[0]));
    for (int i = 0; i < n; i++) {
        if (ls_seq(r.leaf, k_proc_leaf_files[i])) {
            *mode = 0100444; *ino = 0x72000000ull | ((uint64_t)r.shown_pid << 8) | (uint64_t)i;
            *size = 0; return true;
        }
    }
    return false;
}

// reading a lazy kvfs file releases the big lock during the disk read. a user page
// fault there would invert locks, so the data lands in a kernel buffer first.
// kurono.rdunlock=0 reverts.
static bool g_rd_unlock = true;
int read_lazy_unlocked(LinuxProcess* proc, LinuxFd* lfd, void* dst, uint64_t count) {
    if (!g_rd_unlock || !proc || !lfd || !dst || count == 0) return READ_LAZY_NOT_TAKEN;
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) return READ_LAZY_NOT_TAKEN;
    if (!g_x64_entry[cpu] || !kls_held_here() || g_kls_depth[cpu] != 1 || elided_here()) return READ_LAZY_NOT_TAKEN;
    int kfd = lfd->backend_fd;
    if (!KVFS::FdIsLazy(kfd)) return READ_LAZY_NOT_TAKEN;
    uint32_t n = count > (4ull << 20) ? (4u << 20) : (uint32_t)count;   // a short read past 4 mb is legal
    uint8_t* bounce = (uint8_t*)KernelHeap::Alloc(n);
    if (!bounce) return READ_LAZY_NOT_TAKEN;
    uint32_t pid = proc->pid;
    uint32_t me = cpu + 1u;
    int depth = g_kls_depth[cpu];
    kp_pause(cpu);
    g_kls_hold_start_ms[cpu] = 0;
    { uint32_t kls_exp = me; __atomic_compare_exchange_n(&g_kls_word, &kls_exp, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED); }   // cas, not a store: a hard steal may have taken it since we checked; never erase the thief
    int r = KVFS::Read(kfd, bounce, n);
    kls_acquire_spin(cpu, me);
    g_kls_depth[cpu] = depth;
    g_kls_hold_start_ms[cpu] = Timer::GetRealMs64();
    kp_resume(cpu);
    if (LinuxSyscall::Current() != proc || proc->pid != pid) { KernelHeap::Free(bounce); return -4; }   // -EINTR
    if (r > 0) {
        // dst passed user_dst_writable (demand-zero allowed); hold the AS mm so
        // an elided sibling munmap cannot remove it before the copy, and let a
        // demand-zero fault resolve reentrantly. (race 9)
        { MmUserScope _um(proc->task ? proc->task->address_space : 0ull);
          if (!user_put(dst, bounce, (uint64_t)r)) { KernelHeap::Free(bounce); return -14; } }
        if (lfd->open && lfd->backend_fd == kfd) lfd->offset += r;
    }
    KernelHeap::Free(bounce);
    return r;
}
// reading a kvfs fd into a user buffer with no big lock. no user page is touched under
// the vfs lock; the bytes are bounced and copied out under the address-space lock. a
// sibling close just ends the read.
}
bool g_kill_race = false;
namespace lsx {
int kvfs_read_user_nokls(LinuxProcess* proc, LinuxFd* lfd, uint8_t* dst, uint64_t count) {
    if (!proc || !lfd || !dst || count == 0) return 0;
    const uint32_t cap = 4u << 20;   // a short read past 4 mb is legal
    uint32_t bcap = count > (uint64_t)cap ? cap : (uint32_t)count;
    uint8_t* bounce = (uint8_t*)KernelHeap::Alloc(bcap);
    if (!bounce) {
        bcap = bcap > 32768u ? 32768u : bcap;
        bounce = (uint8_t*)KernelHeap::Alloc(bcap);
        if (!bounce) return KVFS_ERR_NO_MEM;
    }
    int kfd = lfd->backend_fd;
    uint64_t done = 0;
    int last = 0;
    while (done < count) {
        uint32_t n = (count - done) < (uint64_t)bcap ? (uint32_t)(count - done) : bcap;
        int r = KVFS::Read(kfd, bounce, n);
        if (r > 0) {
            // dst passed user_dst_writable (demand-zero allowed); hold the AS mm so
            // an elided sibling munmap cannot remove it before the copy, and let a
            // demand-zero fault resolve reentrantly. (race 9)
            // kurono.killrace=1, for tools/mmtest/krace.c: a kill and its wait land before the copy
            if (__builtin_expect(g_kill_race, 0) && r == 4096) { const uint64_t e = Timer::GetRealMs64() + 4; while (Timer::GetRealMs64() < e) __asm__ volatile("pause"); }
            // the test case has no address space and no window. it panics.
            const uint64_t uas = proc->task ? proc->task->address_space : (g_reap_busy ? 0 : MmUserScope::NONE);
            { MmUserScope _um(uas);
              if (uas == MmUserScope::NONE) memcpy(dst + done, bounce, (size_t)r);
              else if (!user_put(dst + done, bounce, (uint64_t)r)) { last = -14; break; } }
            done += (uint64_t)r;
            __atomic_add_fetch(&lfd->offset, (uint64_t)r, __ATOMIC_RELAXED);
        }
        last = r;
        if (r <= 0 || (uint32_t)r < n) break;
    }
    KernelHeap::Free(bounce);
    return done ? (int)done : last;
}
}  // namespace lsx
void LinuxSyscall::SetReadUnlock(bool on) { g_rd_unlock = on; }   // kurono.rdunlock=0


// an ordinary file of another user, asked for reading: the permission bits decide
static bool read_refused(const char* resolved, const LinuxProcess* p) {
    if (!p || p->euid == 0) return false;
    KVFSStatInfo si;
    if (KVFS::StatInfo(resolved, &si, false) != KVFS_OK || si.type != KVFS_FILE) return false;
    if (si.uid == p->euid) return false;
    const uint32_t shift = si.gid == p->egid ? 3 : 0;
    if ((si.mode >> shift) & 4u) return false;
    SerialLogger::Log("[perm] read refused: "); SerialLogger::Log(resolved); SerialLogger::Log("\r\n");
    return true;
}

int32_t LinuxSyscall::sys_open(uintptr_t pathname, uint32_t flags, uint32_t mode) {
    LinuxProcess* p = Current();
    if (!p) return -9;

    // O_TMPFILE is not supported; report that so programs take their fallback instead
    // of getting the directory itself.
    if (flags & 0x400000u) return -95;

    const char* path = (const char*)pathname;
    // an elided open runs this block without kls. the gate is O_RDONLY and an absolute path
    // that is not under /dev, /proc or a firmware dir. the path is copied once, and that copy
    // is judged and resolved. anything that is not a clean kvfs or ext4 hit takes kls and runs
    // the body below unchanged, from the top.
    PathBuf osnap;
    FsKlsGuard okg;
    if (!osnap.ok()) return -12;
    if (elided_here() && !(flags & (L_O_CREAT | L_O_TRUNC))) {   // creating and truncating opens go to the namespace block below.
        int64_t on = UAccess::StrNCopyFromUser(osnap, pathname, osnap.cap);
        // a read-only open of a path kvfs already knows runs without the big lock. the checks it
        // skips cannot apply here, and the result is the same fd the body below gives. a symlink,
        // device or pipe is left to the body below.
        if (ls_kvfsopen_on() && on >= 0 && on < KVFS_MAX_PATH - 1 && osnap[0] == '/' &&
            (flags & 3) == 0 && !fs_elide_path_excluded(osnap)) {
            PathBuf kres;
            if (!kres.ok()) return -12;
            int rr = ResolvePath(osnap, kres, KVFS_MAX_PATH, p);
            if (rr < 0) return rr;
            KVFSStatInfo ksi;
            if (kres[0] == '/' && !fs_elide_path_excluded(kres) &&
                !MountTable::NeedsSlow(kres) &&
                KVFS::StatInfo(kres, &ksi, false) == KVFS_OK &&
                (ksi.type == KVFS_FILE || ksi.type == KVFS_DIR || ksi.type == KVFS_MOUNTPOINT) &&
                !read_refused(kres, p)) {   // refused: the body below answers
                const bool kdir = (ksi.type != KVFS_FILE);
                int kfd = -1;
                if (!kdir) {
                    uint8_t kf = 1;                                  // O_RDONLY
                    if (flags & L_O_APPEND) kf |= 4;
                    kfd = KVFS::Open(kres, kf);
                }
                if (kdir || kfd >= 0) {
                    int oidx = AllocFd(p);
                    if (oidx < 0) { if (kfd >= 0) KVFS::Close(kfd); return -24; }
                    LinuxFd* kl = &p->fds[oidx];
                    fd_clear(kl);
                    if (!fd_set_path(kl, kres)) { fd_clear(kl); return -12; }
                    kl->flags = flags;
                    kl->type = LFD_KVFS; kl->bgen = plim::ofd_new();
                    kl->backend_fd = kfd;
                    kl->open = true;
                    return oidx;
                }
            }
        }
        if (on < 0 || on >= KVFS_MAX_PATH - 1 || osnap[0] != '/' || !ls_ext4meta_on() ||
            !Ext4::IsMounted() || (flags & 0x40) || (flags & 0x200) || (flags & 3) != 0 ||
            fs_elide_path_excluded(osnap)) {
            okg.take();
        } else {
            PathBuf oresolved;
            if (!oresolved.ok()) return -12;
            int rr = ResolvePath(osnap, oresolved, KVFS_MAX_PATH, p);
            if (rr < 0) return rr;
            KVFSStatInfo osi;
            if (fs_elide_path_excluded(oresolved) || oresolved[0] != '/' ||
                MountTable::NeedsSlow(oresolved) ||
                KVFS::StatInfo(oresolved, &osi, false) == KVFS_OK) {
                okg.take();
            } else {
                int e4fd = Ext4::OpenFast(oresolved, 1);
                if (e4fd < 0) {
                    okg.take();   // absent, busy or table full: the old body decides
                } else {
                    int oidx = AllocFd(p);
                    if (oidx < 0) { Ext4::Close(e4fd); return -24; }
                    LinuxFd* ol = &p->fds[oidx];
                    fd_clear(ol);
                    if (!fd_set_path(ol, oresolved)) { fd_clear(ol); Ext4::Close(e4fd); return -12; }
                    ol->flags = flags;
                    ol->type = LFD_EXT4;
                    ol->backend_fd = e4fd;
                    ol->bgen = Ext4::HandleGen(e4fd);
                    ol->open = true;
                    return oidx;
                }
            }
        }
    }
    // a creating or truncating open of an ext4-only path arrives here without kls. the path is
    // copied once, and no user pointer is read after that. a path KVFS or a device may own
    // takes kls now, before anything below runs.
    FsKlsGuard kg;
    PathBuf snapo;
    if (!snapo.ok()) return -12;
    if (elided_here()) {
        int64_t cn = UAccess::StrNCopyFromUser(snapo, pathname, snapo.cap);
        if (cn < 0 || cn >= KVFS_MAX_PATH - 1) kg.take(); else path = snapo;
    }
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    bool e4only = false;
    if (!kg.taken && (flags & (L_O_CREAT | L_O_TRUNC))) {
        e4only = ns_ext4_owned(resolved, (flags & L_O_CREAT) != 0);
        if (!e4only && elided_here()) kg.take();
    } else if (elided_here()) kg.take();
    KMountPath mpath;
    if (MountTable::Any()) {
        int mr = MountTable::Resolve(resolved, true, &mpath);
        if (mr < 0) return mr;
        if (!path_set(resolved, KVFS_MAX_PATH, mpath.full)) return -36;
    }

    // a fifo open may park and restart too
    if (!mpath.hit) {
        int psd = -1;
        int64_t pr = 0;
        if (fifo_open(p, resolved, flags, &psd, &pr)) {
            if (psd < 0) return (int32_t)pr;
            int pidx = AllocFd(p);
            if (pidx < 0) { UnixSocket::Close(psd); return -24; }
            LinuxFd* pl = &p->fds[pidx];
            fd_clear(pl);
            if (!fd_set_path(pl, resolved)) { fd_clear(pl); UnixSocket::Close(psd); return -12; }
            pl->flags = flags;
            pl->type = LFD_PIPE;
            pl->backend_fd = psd;
            pl->open = true;
            return pidx;
        }
    }

    // /dev/videoN: the open parks while the camera container answers
    if (VideoDev::PathIsVideo(resolved)) {
        int vfile = -1;
        int64_t vr = VideoDev::Open(p, resolved, flags, &vfile);
        if (vr != VideoDev::OPEN_READY) return (int32_t)vr;
        LinuxFd tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.type = LFD_V4L;
        tmp.backend_fd = vfile;
        tmp.bgen = VideoDev::FileGen(vfile);
        int vidx = AllocFd(p);
        if (vidx < 0) { VideoDev::Close(&tmp); return -24; }
        LinuxFd* dl = &p->fds[vidx];
        memset(dl, 0, sizeof(LinuxFd));
        ls_scpy(dl->path, resolved, sizeof(dl->path));
        dl->flags = flags;
        dl->type = LFD_V4L;
        dl->backend_fd = vfile;
        dl->bgen = tmp.bgen;
        dl->open = true;
        return vidx;
    }
    // /dev/dri (kurono.kld.dri=1): the open may park and restart, so it runs before
    // an fd slot is taken.
    if (DriDev::Enabled() && DriDev::PathIsDri(resolved)) {
        int dfile = -1;
        int64_t dr = DriDev::Open(p, resolved, flags, &dfile);
        if (dr != DriDev::OPEN_READY) return (int32_t)dr;
        int didx = AllocFd(p);
        if (didx < 0) { DriDev::OpenAbort(dfile); return -24; }
        LinuxFd* dl = &p->fds[didx];
        fd_clear(dl);
        if (!fd_set_path(dl, resolved)) { fd_clear(dl); DriDev::OpenAbort(dfile); return -12; }
        dl->flags = flags;
        dl->type = LFD_DRM;
        dl->backend_fd = dfile;
        dl->open = true;
        return didx;
    }

    int lfd_idx = AllocFd(p);
    if (lfd_idx < 0) return -24;  // emfile

    LinuxFd* lfd = &p->fds[lfd_idx];
    fd_clear(lfd);
    if (!fd_set_path(lfd, resolved)) { fd_clear(lfd); return -12; }
    lfd->flags = flags;

    // /dev/null  (translation already mapped /dev/* -> /system/dev/*)
    if (ls_seq(resolved, "/system/dev/null") || ls_seq(resolved, "/dev/null")) {
        lfd->type = LFD_DEVNULL;
        lfd->open = true;
        return lfd_idx;
    }
    if (ls_seq(resolved, "/system/dev/full") || ls_seq(resolved, "/dev/full")) {
        lfd->type = LFD_DEVNULL;
        lfd->seals = 0x46554C4Cu;   // "FULL"
        lfd->open = true;
        return lfd_idx;
    }
    // /dev/kmsg: writes go to the kernel log (see the write path); reads are
    // empty (dmesg uses klogctl here).
    if (ls_seq(resolved, "/system/dev/kmsg") || ls_seq(resolved, "/dev/kmsg")) {
        lfd->type = LFD_DEVNULL;
        lfd->seals = 0x4B4D5347u;
        lfd->open = true;
        return lfd_idx;
    }
    // /dev/zero: a null device whose reads return zeros ("ZERO" in seals). it
    // was missing, so dd if=/dev/zero, head -c N /dev/zero and every tool that
    // zero-fills through it failed with ENOENT
    if (ls_seq(resolved, "/system/dev/zero") || ls_seq(resolved, "/dev/zero")) {
        lfd->type = LFD_DEVNULL;
        lfd->seals = 0x5A45524Fu;
        lfd->open = true;
        return lfd_idx;
    }

    // /dev/kcast: screen sharing. only the kernel's own kcastd may open it, plus
    // kcasttest under the boot flag. the device logic lives in ui/kcast.cpp.
    if (ls_seq(resolved, "/system/dev/kcast") || ls_seq(resolved, "/dev/kcast")) {
        int kslot = KCast::OpenFile(p);
        if (kslot < 0) { lfd->open = false; return kslot; }
        lfd->type = LFD_KCAST;
        lfd->backend_fd = kslot;
        lfd->open = true;
        return lfd_idx;
    }

    // /dev/kexec: the terminal exec bridge. a line written to it runs a kernel built-in for the
    // caller's terminal; a read waits until it finished; "!cancel" kills it.
    if (!g_pty_legacy && (ls_seq(resolved, "/system/dev/kexec") || ls_seq(resolved, "/dev/kexec"))) {
        lfd->type = LFD_DEVKEXEC;
        lfd->backend_fd = 0;
        lfd->open = true;
        return lfd_idx;
    }
    // /dev/ptmx: a new pty pair, this fd is its master (locked until unlockpt)
    if (!g_pty_legacy && (ls_seq(resolved, "/system/dev/ptmx") || ls_seq(resolved, "/dev/ptmx"))) {
        int pt = Kpty::Alloc(80, 25, Kpty::F_VISIBLE | Kpty::F_LOCKED | Kpty::F_USERMASTER);
        if (pt < 0) { lfd->open = false; return -23; }   // ENFILE
        lfd->type = LFD_PTY_MASTER;
        lfd->backend_fd = pt;
        lfd->open = true;
        return lfd_idx;
    }
    // /dev/pts/N: the slave side of pair N (devpts). a session leader without a controlling tty
    // gets this one unless it passed O_NOCTTY.
    if (!g_pty_legacy) {
        const char* q = nullptr;
        if (ls_starts(resolved, "/system/dev/pts/")) q = resolved + 16;
        else if (ls_starts(resolved, "/dev/pts/")) q = resolved + 9;
        if (q && *q >= '0' && *q <= '9') {
            int n = 0;
            while (*q >= '0' && *q <= '9' && n < 1000) n = n * 10 + (*q++ - '0');
            if (*q == 0) {
                if (!Kpty::Visible(n)) { lfd->open = false; return -2; }
                if (Kpty::Locked(n)) { lfd->open = false; return -5; }
                pty_attach_slave(p, lfd, n, flags, resolved + (resolved[1] == 's' ? 7 : 0));
                return lfd_idx;
            }
        }
    }
    // /dev/tty: the caller's controlling tty (its session's pair); ENXIO without one
    if (!g_pty_legacy && (ls_seq(resolved, "/system/dev/tty") || ls_seq(resolved, "/dev/tty"))) {
        int pt = p->sid ? Kpty::FindBySession((int)p->sid) : -1;
        if (pt < 0) { lfd->open = false; return -6; }
        pty_attach_slave(p, lfd, pt, flags | 0x100u, "/dev/tty");
        return lfd_idx;
    }
    // /dev/tty + /dev/console: the controlling terminal, i.e. the console fd type.
    if (ls_seq(resolved, "/system/dev/tty") || ls_seq(resolved, "/dev/tty") ||
        ls_seq(resolved, "/system/dev/console") || ls_seq(resolved, "/dev/console")) {
        // a process that called setsid() has no controlling terminal: /dev/tty is ENXIO for it
        // (a shell that finds one turns job control on and stops itself with SIGTTIN).
        if (p->ctty_pgrp < 0) { lfd->open = false; return -6; }
        lfd->type = LFD_CONSOLE;
        lfd->backend_fd = 0;
        lfd->open = true;
        return lfd_idx;
    }

    // /dev/urandom and /dev/random return crypto-grade random bytes. NSS softoken reads /dev/urandom
    // to seed before opening its cert and key database; without these devices NSS init failed and
    // firefox showed the Personal Security Manager error on every https page.
    if (ls_seq(resolved, "/system/dev/urandom") || ls_seq(resolved, "/dev/urandom") ||
        ls_seq(resolved, "/system/dev/random")  || ls_seq(resolved, "/dev/random")) {
        lfd->type = LFD_DEVURANDOM;
        lfd->open = true;
        return lfd_idx;
    }

    // /dev/<blockdev>: raw disk/partition access for prebuilt recovery tools.
    // matched before the generic /dev handling so ntfsfix, dd, fdisk and friends
    // can open a real device instead of getting ENOENT.
    {
        const char* devname = nullptr;
        if (ls_starts(resolved, "/system/dev/"))   devname = resolved + 12;
        else if (ls_starts(resolved, "/dev/"))     devname = resolved + 5;
        if (devname && devname[0]) {
            bool has_slash = false;
            for (const char* c = devname; *c; c++) if (*c == '/') has_slash = true;
            if (!has_slash) {
                int slot = blkfd_open_name(devname);
                if (slot >= 0) {
                    // raw block access needs administrator approval. this is
                    // checked before the fd is handed out, so a normal user
                    // cannot dd over the disk even via a recovery tool.
                    if (!AdminGate::Authorize("raw block device", resolved)) {
                        lfd->open = false;
                        return -1;   // -EPERM
                    }
                    lfd->type = LFD_BLOCKDEV;
                    lfd->backend_fd = slot;
                    lfd->offset = 0;
                    lfd->open = true;
                    return lfd_idx;
                }
            }
        }
    }

    // /dev/kshell is the command channel of the rescue agent. write a diagnostic command line, then
    // read back its output. see the KShellSession block above. /dev/kaudio is the same channel under
    // an audio name, so a program or a shell can find it: `echo "audio restart" > /dev/kaudio`. the
    // kshell allowlist already permits the `audio` command.
    if (ls_seq(resolved, "/system/dev/kshell") || ls_seq(resolved, "/dev/kshell") ||
        ls_seq(resolved, "/system/dev/kaudio") || ls_seq(resolved, "/dev/kaudio")) {
        int slot = kshell_alloc();
        if (slot < 0) return -24;            // EMFILE: both sessions in use
        lfd->type = LFD_DEVKSHELL;
        lfd->backend_fd = slot;
        lfd->open = true;
        return lfd_idx;
    }

    // /proc/self/fd/N reopens an existing fd by path. firefox uses it for a read-only handle on its
    // writable memfd, so the reopened fd must point at the same shared pages. clone the source, not
    // a generic proc file.
    if (ls_starts(resolved, "/system/proc/") || ls_starts(resolved, "/proc/")) {
        const char* after_fd = nullptr;
        for (const char* c = resolved; c[0]; c++) {
            if (c[0] == '/' && c[1] == 'f' && c[2] == 'd' && c[3] == '/')
                after_fd = c + 4;            // last "/fd/" segment
        }
        if (after_fd && *after_fd) {
            int srcfd = 0; bool num = true;
            for (const char* d = after_fd; *d; d++) {
                if (*d < '0' || *d > '9') { num = false; break; }
                srcfd = srcfd * 10 + (*d - '0');
            }
            // snapshot the source slot under the fd table lock. an unlocked read sees a torn fd if a sibling
            // closes or dup2's it, and for a memfd that could name a freed or recycled shared-memory slot.
            LinuxFd src;
            FdPathRef src_path;
            bool found = false, published = false, ref_ok = true;
            // writing through a copy of a read-only fd went around the administrator gate:
            // judge the file it names, as a plain open would
            if (num && srcfd >= 0 && srcfd < LINUX_MAX_FDS && (flags & (3u | L_O_TRUNC)) && p->fds[srcfd].open &&
                (p->fds[srcfd].flags & 3) == 0 && p->fds[srcfd].type != LFD_PTY_SLAVE && fd_path(&p->fds[srcfd])[0] &&
                AdminGate::PathNeedsElevation(fd_path(&p->fds[srcfd])) && !AdminGate::IsPrivileged() &&
                !AdminGate::NotAsking("system path write", fd_path(&p->fds[srcfd]))) {
                fd_clear(lfd);
                return -13;
            }
            if (num && srcfd >= 0 && srcfd < LINUX_MAX_FDS && srcfd != lfd_idx) {
                SpinLockGuard g(fdt_hdr(p->fds)->lock);
                if (p->fds[srcfd].open) {
                    src = p->fds[srcfd];
                    src_path.retain_from(&src);   // hold the path after the lock drops
                    found = true;
                    if (src.type == LFD_MEMFD) {
                        LinuxShmObj* s = shm_slot(src.backend_fd);
                        if (s) __atomic_add_fetch(&s->refcount, 1, __ATOMIC_SEQ_CST);  // shared shm survives either close (atomic under -smp)
                        // publish the clone INSIDE this section: a close of the source
                        // clears `open` under the same lock before its release scan, so
                        // either the scan sees this slot or the read above sees the
                        // source closed - never a clone of a freed shm slot.
                        *lfd = src;
                        fd_path_retain(lfd);
                        // read-only, or a read-only one opened again: it stays read-only
                        const bool ro = (flags & 3) == 0 || (src.flags & L_FD_MEM_RO);
                        lfd->flags  = (flags & ~L_FD_MEM_RO) | (ro ? L_FD_MEM_RO : 0);
                        lfd->offset = 0;
                        lfd->ofile = 0;   // a fresh open file description
                        lfd->open = true;
                        published = true;
                    } else if (src.type != LFD_KVFS) {
                        // every refcounted backend takes its reference here under the same lock as close and fork, so the
                        // source cannot be freed under the clone. without this a clone of a concurrently closed
                        // ext4 or inet fd named a dead slot.
                        if (!lsx::retain_dup_backend(&src)) ref_ok = false;   // a stale dma-buf id: no clone
                    }
                }
            }
            if (!ref_ok) return -24;          // the reference could not be taken (a stale dma-buf): do not clone
            if (published) return lfd_idx;    // memfd: fully installed under the lock
            if (found) {
                *lfd = src;                   // clone type/backend/path/offset
                fd_path_retain(lfd);
                lfd->flags  = flags;
                lfd->offset = 0;
                lfd->ofile  = 0;              // a fresh open file description
                if (src.type == LFD_KVFS) {
                    // give the dup its own kvfs cursor; dir fds keep backend -1.
                    // reopen access mirrors the requested open flags. KVFS::Open
                    // takes g_vfs_lock (level 6), so it stays outside the fd lock.
                    uint8_t rf = ((flags & 3) == L_O_WRONLY) ? 2
                               : ((flags & 3) == L_O_RDWR)   ? 3 : 1;
                    lfd->backend_fd = (src.backend_fd >= 0)
                                          ? KVFS::Open(fd_path(&src), rf) : -1;
                }
                lfd->open = true;
                return lfd_idx;
            }
        }
    }

    // /proc files  (translation maps /proc/* -> /system/proc/*; also accept legacy)
    if (ls_starts(resolved, "/system/proc") || ls_starts(resolved, "/proc")) {
        if (proc_numeric_pid_gone(resolved)) { lfd->open = false; return -2; }   // ENOENT, as linux
        lfd->type = LFD_PROC;
        lfd->open = true;
        return lfd_idx;
    }

    // writes/creates under a system root need administrator approval. checked
    // here (after the device/proc special cases) so the prompt never fires for
    // /dev/null, ptys, /proc/self/fd or a read-only open.
    if (((flags & 3) != 0 || (flags & 0x40) || (flags & 0x200)) &&
        AdminGate::PathNeedsElevation(resolved) &&
        !AdminGate::AuthorizePathWrite(resolved, "open for write")) {
        lfd->open = false;
        return -1;   // -EPERM
    }

    if ((flags & 3) != 1) {   // read or read-write
        bool refused = read_refused(resolved, p);
        if (mpath.hit && p->euid != 0) {
            Ext4Inode ri;
            refused = MountTable::VolStat(mpath.m, mpath.rest, &ri) == 0 && (ri.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR &&
                      ri.i_uid != p->euid && !((ri.i_mode >> (ri.i_gid == p->egid ? 3 : 0)) & 4u);
        }
        if (refused) { lfd->open = false; return -13; }
    }

    // mounted prefix: the volume owns the path; KVFS never sees it
    if (mpath.hit) {
        Ext4Inode ein;
        bool exists = MountTable::VolStat(mpath.m, mpath.rest, &ein) == 0;
        bool isdir = exists && ((ein.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR);
        if (flags & L_O_DIRECTORY) {
            if (!exists) { lfd->open = false; return -2; }
            if (!isdir) { lfd->open = false; return -20; }
        }
        if (flags & L_O_CREAT) {
            uint16_t cmode = (uint16_t)(apply_umask(p, mode) & 0777);
            int cr = MountTable::VolCreateFile(mpath.m, mpath.rest, cmode);
            if (cr == -2 && fs_union_data_path(resolved) && fs_union_parent_exists(resolved) &&
                MountTable::VolEnsureParents(mpath.m, mpath.rest) == 0)
                cr = MountTable::VolCreateFile(mpath.m, mpath.rest, cmode);
            if (cr == -17 && (flags & L_O_EXCL)) { lfd->open = false; return -17; }
            if (cr != 0 && cr != -17) { lfd->open = false; return cr; }
            if (cr == 0) {
                lsx::ino_event(resolved, IN_CREATE, false);
                exists = true; isdir = false;
                (void)MountTable::VolSetMeta(mpath.m, mpath.rest, -1,
                                             (int64_t)p->euid, (int64_t)p->egid, -1, -1);
            } else if (cr == -17) {
                exists = MountTable::VolStat(mpath.m, mpath.rest, &ein) == 0;
                isdir = exists && ((ein.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR);
            }
        }
        if (!exists) { lfd->open = false; return -2; }
        if (isdir) {
            if ((flags & 3) != 0) { lfd->open = false; return -21; }   // EISDIR
            lfd->type = LFD_KVFS; lfd->bgen = plim::ofd_new();
            lfd->backend_fd = -1;   // dir fd: listing/stat are mount-forwarded KVFS calls
            lfd->open = true;
            return lfd_idx;
        }
        uint8_t e4flags = ((flags & 3) == L_O_RDONLY) ? 1 :
                          ((flags & 3) == L_O_WRONLY) ? 2 : 3;
        int e4fd = MountTable::VolOpen(mpath.m, mpath.rest, e4flags);
        if (e4fd < 0) { lfd->open = false; return e4fd == -1 ? -2 : e4fd; }
        if ((flags & L_O_TRUNC) && (flags & 3) != L_O_RDONLY)
            MountTable::VolTruncateFd(mpath.m, e4fd);
        lfd->type = LFD_EXT4;
        lfd->backend_fd = e4fd;
        lfd->bgen = MountTable::VolHandleGen(mpath.m, e4fd);
        lfd->open = true;
        return lfd_idx;
    }

    // try kvfs first
    uint8_t kvfs_flags = 0;
    if ((flags & 3) == L_O_RDONLY) kvfs_flags = 1;
    else if ((flags & 3) == L_O_WRONLY) kvfs_flags = 2;
    else if ((flags & 3) == L_O_RDWR) kvfs_flags = 3;
    if (flags & L_O_APPEND) kvfs_flags |= 4;

    if (!e4only && (flags & L_O_CREAT)) {
        if (flags & L_O_EXCL) {
            // create-only is one atomic check-and-create: a name that is there, or won by
            // another opener, is EEXIST
            int crc = KVFS::CreateFileExclusive(resolved, (uint16_t)(apply_umask(p, mode) & 0777));
            if (crc == KVFS_ERR_EXISTS) { lfd->open = false; return -17; }
            if (crc != 0) { lfd->open = false; return crc < 0 && crc > -256 ? crc : -1; }
            KVFS::Chown(resolved, (uint16_t)p->euid, (uint16_t)p->egid);   // creator owns a new file
        } else if (!KVFS::Exists(resolved)) {
            int crc = KVFS::CreateFile(resolved, (uint16_t)(apply_umask(p, mode) & 0777));
            if (crc == 0) KVFS::Chown(resolved, (uint16_t)p->euid, (uint16_t)p->egid);   // creator owns a new file
            if (crc < 0 && p->pid >= 100 && p->pid < 140) {
                SerialLogger::Log("[nsscr] pid="); SerialLogger::LogDec((int)p->pid);
                SerialLogger::Log(" rc="); SerialLogger::LogDec(crc);
                SerialLogger::Log(" "); SerialLogger::Log(resolved);
                SerialLogger::Log("\r\n");
            }
        }
    }

    if (!e4only && KVFS::Exists(resolved)) {
        // opening a directory: KVFS::Open rejects dirs, but getdents and fstat resolve by path anyway, so
        // register a dir fd with no backend handle. without this opendir returned ENOENT, readdir saw an
        // empty tree and firefox found no fonts.
        KVFSNode* knode = KVFS::Resolve(resolved);
        if (knode && knode->is_dir()) {
            if ((flags & 3) != 0 || (flags & (L_O_CREAT | L_O_TRUNC))) { lfd->open = false; return -21; }   // EISDIR
            lfd->type = LFD_KVFS; lfd->bgen = plim::ofd_new();
            lfd->backend_fd = -1;     // dir fd: no kvfs file handle
            lfd->open = true;
            return lfd_idx;
        }
        int kfd = KVFS::Open(resolved, kvfs_flags);
        if (kfd >= 0) {
            // O_TRUNC was never applied: `cmd > file` over a longer file left the
            // old tail after the new text (kwork's change list carried stale lines
            // into cpio: "cpio: N: No such file")
            if (g_kvfs_trunc && (flags & L_O_TRUNC) && (flags & 3) != L_O_RDONLY) KVFS::Truncate(resolved, 0);
            lfd->type = LFD_KVFS; lfd->bgen = plim::ofd_new();
            lfd->backend_fd = kfd;
            lfd->open = true;
            if (g_fftrace && p->pid >= 100 && p->pid < 140 &&
                (probe_has(resolved, ".mozilla") || ls_starts(resolved, "/system/dev/"))) {
                SerialLogger::Log("[nssok] pid="); SerialLogger::LogDec((int)p->pid);
                SerialLogger::Log(" fd="); SerialLogger::LogDec(lfd_idx);
                SerialLogger::Log(" fl="); SerialLogger::LogHex((uint32_t)flags);
                SerialLogger::Log(" "); SerialLogger::Log(resolved);
                SerialLogger::Log("\r\n");
            }
            return lfd_idx;
        }
        // [nsskv] logs a file that exists but that KVFS::Open refused (permissions, the handle table,
        // or the file is a directory). otherwise that error is swallowed into ENOENT.
        if (p->pid >= 100 && p->pid < 140) {
            SerialLogger::Log("[nsskv] pid="); SerialLogger::LogDec((int)p->pid);
            SerialLogger::Log(" kfd="); SerialLogger::LogDec(kfd);
            SerialLogger::Log(" fl="); SerialLogger::LogHex((uint32_t)flags);
            SerialLogger::Log(" "); SerialLogger::Log(resolved);
            SerialLogger::Log("\r\n");
        }
    }

    // try ext4
    if (Ext4::IsMounted()) {
        uint8_t e4flags = 0;
        if ((flags & 3) == L_O_RDONLY) e4flags = 1;
        else if ((flags & 3) == L_O_WRONLY) e4flags = 2;
        else e4flags = 3;

        if (flags & L_O_CREAT) {
            // the driver does lookup and create in one step under its writer token, and answers -EEXIST
            // for a name that is already there. checking with Exists and then calling CreateFile raced
            // with other writers.
            int cr = Ext4::CreateFile(resolved, (uint16_t)(apply_umask(p, mode) & 0777));
            if (cr == -17 && (flags & L_O_EXCL)) { lfd->open = false; return -17; }
            if (cr != 0 && cr != -17) { lfd->open = false; return cr; }
            if (cr == 0)
                (void)Ext4::SetMeta(resolved, -1, (int64_t)p->euid, (int64_t)p->egid, -1, -1);
        }

        int e4fd = Ext4::Open(resolved, e4flags);
        if (e4fd >= 0) {
            if ((flags & L_O_TRUNC) && (flags & 3) != L_O_RDONLY) Ext4::TruncateFd(e4fd);
            lfd->type = LFD_EXT4;
            lfd->backend_fd = e4fd;
            lfd->bgen = Ext4::HandleGen(e4fd);
            lfd->open = true;
            return lfd_idx;
        }
    }

    // [nssop] logs every failed open for firefox pids, with flags and mode, so a failure in the
    // nss or psm profile db names its path.
    if (g_fftrace && p->pid >= 100 && p->pid < 140) {
        SerialLogger::Log("[nssop] pid="); SerialLogger::LogDec((int)p->pid);
        SerialLogger::Log(" fl="); SerialLogger::LogHex((uint32_t)flags);
        SerialLogger::Log(" md="); SerialLogger::LogHex((uint32_t)mode);
        SerialLogger::Log(" "); SerialLogger::Log(resolved);
        SerialLogger::Log("\r\n");
    }
    return -2;  // enoent
}

int32_t LinuxSyscall::sys_close(int fd) {
    LinuxProcess* p = Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;

    // take the slot out of the table first, under the fd lock, and finish the close on a
    // private copy: an exempt reader that looks fd up afterwards sees it closed, and one
    // that pinned the backend before this point keeps its own reference.
    LinuxFd snap;
    FdPathRef snap_path;
    {
        FdTabHdr* fh = fdt_hdr(p->fds);
        SpinLockGuard fg(fh->lock);
        if (!p->fds[fd].open) return -9;
        snap = p->fds[fd];
        // move the slot's path reference to the snapshot: the copy below may wait
        // for kls, and the long path must stay valid until this function ends.
        snap_path.adopt(snap.lpath);
        p->fds[fd].lpath = nullptr;
        p->fds[fd].open = false;
        p->fds[fd].ofile = 0;
        p->fds[fd].path[0] = 0;
    }
    lsx::async_closed(p->fds, fd);
    lsx::ofile_release(snap.ofile);  // last close of a watched open file drops its epoll watches
    // elided for a pipe/socket/memfd fd (kls_elide case 3): any other type found in
    // the snapshot (the fd was reopened since the gate) finishes under kls, as before.
    // a memfd release (shm_maybe_release) is the same lock-free path the memfd family
    // already runs off kls.
    FsKlsGuard kg(elided_here() && snap.type != LFD_SOCKET && snap.type != LFD_PIPE &&
                  snap.type != LFD_MEMFD &&
                  !(ls_close2_on() && ls_close2_type((int)snap.type)));
    LinuxFd* lfd = &snap;
    int memfd_slot = -1;   // item 6: release check once this fd is gone
    // posix: closing ANY fd of a file drops the process's byte-range locks on
    // it. sqlite's unix vfs is designed around exactly this, so honour it.
    if ((lfd->type == LFD_KVFS || lfd->type == LFD_EXT4) && fd_path(lfd)[0])
        flock_drop(region_owner(p->task), flock_path_hash(fd_path(lfd)));
    if (lfd->type == LFD_KVFS) { if (lfd->backend_fd >= 0) kvfs_release(lfd->backend_fd); }  // dir fds have no backend handle; dup aliases are counted
    else if (lfd->type == LFD_EXT4) {
        if (g_ino_watches && (lfd->flags & 3)) lsx::ino_path_event(fd_path(lfd), IN_CLOSE_WRITE);
        // an ext4 close that runs without kls. the gen-checked release only ends the description
        // this fd still names. the slot's device reap runs under ext4's own object locks (CloseGen,
        // then ic_release), not kls. under kls it is an unconditional ext4_release.
        if (elided_here() && ls_close2_on() && ls_close2_type((int)snap.type))
            ext4_release_gen(lfd->backend_fd, lfd->bgen);
        else
            ext4_release(lfd->backend_fd);
    }
    // release epoll/eventfd/timerfd table slots back to the pool so the
    // bounded tables don't leak across a long-lived process
    else if (event_fd_release(lfd)) {
    } else if (lfd->type == LFD_DEVKSHELL) {
        // a shell redirect (`echo cmd >&3`) dup2s the session fd onto 0/1 and closes
        // that copy again. the slot only goes back to the pool when no other fd in
        // this process still names it; freeing on the first close threw the command's
        // output away before the caller could read it.
        bool others = false;
        for (int i = 0; i < LINUX_MAX_FDS; i++) {
            if (&p->fds[i] != lfd && p->fds[i].open && p->fds[i].type == LFD_DEVKSHELL &&
                p->fds[i].backend_fd == lfd->backend_fd) { others = true; break; }
        }
        if (!others) kshell_free(lfd->backend_fd);
    } else if (lfd->type == LFD_V4L) {
        VideoDev::Close(lfd);
    } else if (lfd->type == LFD_KCAST) {
        KCast::Close(lfd);
    } else if (lfd->type == LFD_DRM || lfd->type == LFD_DMABUF || lfd->type == LFD_SYNCFILE) {
        DriDev::FdClose(p, lfd);
    } else if (lfd->type == LFD_INET) {
        // refcounted release - the 16-slot kurono stack table makes close
        // discipline critical (firefox churns connections).
        LinuxNetBridge::Close(lfd->backend_fd);
    } else if (lfd->type == LFD_NETLINK) {
        lsnet::Release(lfd->backend_fd);
    } else if (lfd->type == LFD_MEMFD) {
        // just drop the refcount here; do NOT reclaim the slot on close. a
        // wl_shm pool memfd is shared with the in-kernel wayland compositor, which may
        // still need the object after firefox closes its own fd, so nulling the slot
        // races the compositor. the 2048-slot table (see g_linux_shm) is sized so
        // startup + a browsing session can't exhaust it without reclaim.
        LinuxShmObj* s = shm_slot(lfd->backend_fd);
        if (s) __atomic_sub_fetch(&s->refcount, 1, __ATOMIC_SEQ_CST);
        memfd_slot = lfd->backend_fd;
    } else if (lfd_is_pty(lfd)) {
        pty_fd_release(lfd);
    } else if (lfd->type == LFD_SOCKET || lfd->type == LFD_PIPE) {
        // actually close the socket or pipe so the peer sees hangup. the old bare flip left a reader
        // polling a dead child's pipe until the timeout (4 seconds on glxtest every boot). Close is
        // so this severs only on the last alias and wakes the peer's poller.
        if (lfd->backend_fd >= 0) UnixSocket::Close(lfd->backend_fd);
    }
    if (memfd_slot >= 0) shm_maybe_release(memfd_slot);
    if (snap.type == LFD_INOTIFY) lsx::ino_gc();   // the last descriptor frees the instance
    return 0;
}

// lseek with a 64-bit offset and result. Ext4Vol::Seek returns 0 on success
// (the driver contract), so the syscall layer computes and returns the new
// offset itself and mirrors it into the LinuxFd.
int64_t linux_lseek64_impl(int fd, int64_t offset, uint32_t whence) {
    LinuxProcess* p = LinuxSyscall::Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
    LinuxFd* lfd = &p->fds[fd];
    if (!lfd->open) return -9;
    const int ty = (int)lfd->type;
    if (ty == LFD_KVFS) {
        if (offset < -0x7FFFFFFFll || offset > 0x7FFFFFFFll) return -75;
        {   // a folder: the cursor of getdents, for rewinddir and seekdir
            KVFSStatInfo si;
            if (whence <= 1 && KVFS::StatInfoByFd(lfd->backend_fd, &si) == KVFS_OK &&
                (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT)) {
                const int64_t to = whence ? (int64_t)lfd->offset + offset : offset;
                if (to < 0) return -22;
                lfd->offset = (uint64_t)to;
                return to;
            }
        }
        if (whence == 3 || whence == 4) {   // SEEK_DATA, SEEK_HOLE: no holes, the end is one
            int cur = KVFS::Seek(lfd->backend_fd, 0, 1);
            int end = KVFS::Seek(lfd->backend_fd, 0, 2);
            if (cur < 0 || end < 0) return -9;
            int64_t to = whence == 3 ? offset : end;
            if (offset < 0 || offset >= end) { KVFS::Seek(lfd->backend_fd, cur, 0); return -6; }   // ENXIO
            return KVFS::Seek(lfd->backend_fd, (int32_t)to, 0);
        }
        return KVFS::Seek(lfd->backend_fd, (int32_t)offset, (int)whence);
    }
    if (ty == LFD_EXT4) {
        const int bfd = lfd->backend_fd;
        int64_t base = 0;
        if (whence == 0) base = 0;
        else if (whence == 1) base = (int64_t)lfd->offset;
        else if (whence == 2) {
            Ext4Inode in;
            if (Ext4::StatByFd(bfd, &in) != 0) return -9;
            base = (int64_t)((uint64_t)in.i_size_lo | ((uint64_t)in.i_size_high << 32));
        } else return -22;
        __int128 np128 = (__int128)base + (__int128)offset;
        if (np128 < 0) np128 = 0;
        if (np128 > 0x7FFFFFFFFFFFFFFFll) return -75;
        int64_t np = (int64_t)np128;
        int sr = Ext4::Seek(bfd, offset, (int)whence);
        if (sr < 0) return -9;
        lfd->offset = (uint64_t)np;
        return np;
    }
    if (ty == LFD_MEMFD) {
        LinuxShmObj* s = shm_slot(lfd->backend_fd);
        if (!s) return -9;
        const int64_t len = (int64_t)s->len;
        int64_t to;
        if (whence == 0) to = offset;
        else if (whence == 1 || whence == 2) {
            if (__builtin_add_overflow(whence == 1 ? (int64_t)lfd->offset : len, offset, &to)) return -75;
        } else if (whence == 3 || whence == 4) {   // data up to the end, one hole behind it
            if (offset < 0 || offset >= len) return -6;
            to = whence == 3 ? offset : len;
        } else return -22;
        if (to < 0) return -22;
        lfd->offset = (uint64_t)to;
        return to;
    }
    if (ty == LFD_PROC) {
        // procfs virtual files take SEEK_SET and SEEK_CUR; SEEK_END is EINVAL on
        // linux for these single-open files. pread64 rewinds through this.
        int64_t base;
        if (whence == 0) base = 0;
        else if (whence == 1) base = (int64_t)lfd->offset;
        else return -22;
        int64_t to;
        if (__builtin_add_overflow(base, offset, &to)) return -75;
        if (to < 0) return -22;
        lfd->offset = (uint64_t)to;
        return to;
    }
    if (ty == LFD_DEVNULL || ty == LFD_DEVURANDOM) return 0;   // null, zero, random
    if (ty == LFD_BLOCKDEV) {
        int64_t out = 0;
        if (blkfd_lseek64(p, fd, offset, whence, &out)) return out;
        return -9;
    }
    return -29;
}

int32_t LinuxSyscall::sys_lseek(int fd, int32_t offset, uint32_t whence) {
    LinuxProcess* p = Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
    LinuxFd* lfd = &p->fds[fd];
    if (!lfd->open) return -9;
    const int ty = (int)lfd->type;
    FsKlsGuard kg(elided_here() && ty != LFD_KVFS && ty != LFD_EXT4);
    return (int32_t)linux_lseek64_impl(fd, (int64_t)offset, whence);
}


// filled in kernel memory, then copied: the bodies below wrote it field by field through the program's
// pointer, and one page of it missing stopped the kernel
int32_t LinuxSyscall::sys_stat(uintptr_t pathname, uintptr_t statbuf) {
    LinuxStat ks = {};
    const int32_t r = stat32(pathname, &ks);
    return r ? r : UAccess::CopyToUser(statbuf, &ks, sizeof(ks)) ? -14 : 0;
}
int32_t LinuxSyscall::sys_fstat(int fd, uintptr_t statbuf) {
    LinuxStat ks = {};
    const int32_t r = fstat32(fd, &ks);
    return r ? r : UAccess::CopyToUser(statbuf, &ks, sizeof(ks)) ? -14 : 0;
}

int32_t LinuxSyscall::stat32(uintptr_t pathname, LinuxStat* st) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    const char* path = (const char*)pathname;
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }

    {
        KMountPath mp;
        if (MountTable::Any()) {
            int mr = MountTable::Resolve(resolved, true, &mp);
            if (mr < 0) return mr;
            if (!path_set(resolved, KVFS_MAX_PATH, mp.full)) return -36;
            if (mp.hit) {
                Ext4Inode in;
                if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return -2;
                uint32_t ino = 0;
                MountTable::VolLookupIno(mp.m, mp.rest, &ino);
                st->st_dev     = mp.m.st_dev;
                st->st_ino     = ino;
                st->st_mode    = in.i_mode;
                st->st_nlink   = in.i_links_count;
                st->st_uid     = in.i_uid;
                st->st_gid     = in.i_gid;
                st->st_size    = in.i_size_lo;
                st->st_blksize = MountTable::VolBlockSize(mp.m);
                st->st_blocks  = in.i_blocks_lo;
                st->st_atime   = in.i_atime;
                st->st_mtime   = in.i_mtime;
                st->st_ctime   = in.i_ctime;
                return 0;
            }
        }
    }

    // synthesized /proc entries have no kvfs node.
    {
        uint32_t pm = 0; uint64_t pi = 0, ps = 0;
        if (proc_stat_path(resolved, &pm, &pi, &ps)) {
            st->st_ino = (uint32_t)pi;
            st->st_mode = pm;
            st->st_nlink = 1;
            st->st_size = (uint32_t)ps;
            st->st_blksize = 4096;
            return 0;
        }
    }

    // try kvfs
    KVFSNode* node = KVFS::Resolve(resolved);
    if (node) {
        st->st_ino = (uint32_t)(uintptr_t)node;
        st->st_mode = node->perms.mode;
        if (node->is_dir()) st->st_mode |= EXT4_S_IFDIR;
        else st->st_mode |= EXT4_S_IFREG;
        st->st_nlink = 1;
        st->st_uid = node->perms.uid;
        st->st_gid = node->perms.gid;
        st->st_size = node->size;
        st->st_blksize = 4096;
        st->st_blocks = (node->size + 511) / 512;
        return 0;
    }

    // try ext4
    if (Ext4::IsMounted()) {
        Ext4Inode in;
        if (Ext4::Stat(resolved, &in) == 0) {
            st->st_mode = in.i_mode;
            st->st_nlink = in.i_links_count;
            st->st_uid = in.i_uid;
            st->st_gid = in.i_gid;
            st->st_size = in.i_size_lo;
            st->st_blksize = Ext4::BlockSize();
            st->st_blocks = in.i_blocks_lo;
            st->st_atime = in.i_atime;
            st->st_mtime = in.i_mtime;
            st->st_ctime = in.i_ctime;
            return 0;
        }
    }

    return -2;  // enoent
}

int32_t LinuxSyscall::fstat32(int fd, LinuxStat* st) {
    LinuxProcess* p = Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;
    LinuxFd* lfd = &p->fds[fd];

    if (lfd->type == LFD_CONSOLE || lfd_is_pty(lfd)) {
        st->st_mode = 0020666;  // character device
        st->st_blksize = 1024;
        return 0;
    }

    // a block fd must fstat as S_IFBLK with its real size: testdisk fstats
    // the device after open and drops anything that is not a block device
    // or a regular file, which is how it reported "no disk detected".
    if (lfd->type == LFD_BLOCKDEV && lfd->backend_fd >= 0 &&
        lfd->backend_fd < BLKFD_MAX && g_blkfd[lfd->backend_fd].used) {
        BlkFd* b = &g_blkfd[lfd->backend_fd];
        st->st_mode    = 0060660;
        st->st_size    = b->len;
        st->st_blksize = b->ssz;
        st->st_blocks  = b->len / 512u;
        return 0;
    }
    if (lfd->type == LFD_DEVNULL || lfd->type == LFD_DEVURANDOM ||
        lfd->type == LFD_DEVKSHELL || lfd->type == LFD_BLOCKDEV ||
        lfd->type == LFD_SIGNALFD || lfd->type == LFD_TIMERFD) {
        // char device / anon-inode fd: a path-fallback stat would ENOENT (no
        // kvfs node). signalfd/timerfd had read + poll wired but fstat fell
        // through to the path lookup - the "/dev fd needs every surface" rule.
        st->st_mode = 0020666;
        st->st_blksize = 4096;
        return 0;
    }

    if (lfd->type == LFD_INET) {
        st->st_mode = 0140777;   // S_IFSOCK
        st->st_blksize = 4096;
        return 0;
    }

    // delegate to stat with the stored path. lfd->path is a kernel
    // address (64-bit under mcmodel=large) so pass the full pointer
    return stat32((uintptr_t)fd_path(lfd), st);
}

// x86_64 stat family
// x64 musl/glibc expect the 144-byte `struct LinuxStat64`, not the i386 layout
// that sys_stat/sys_fstat fill.  These handlers share the same kvfs/ext4
// resolution but format the 64-bit struct and validate the user statbuf.

namespace {

// Reject a statbuf the kernel must not write through: null, a wrapping range,
// or one not fully contained in a single mapped user region of the caller.
// Demand-zero pages *inside* a valid region fault in correctly on write, so we
// only require region membership, not that every page is already present.
static bool stat_buf_writable(LinuxProcess* p, uint64_t ptr, uint64_t len) {
    if (!p || !p->task || !p->task->is_user()) return false;
    if (!ptr || len == 0) return false;
    uint64_t end = ptr + len;
    if (end < ptr) return false;                       // address-space wrap
    // UACCESS: the range gate MUST come before the mapped-pages fallback below.
    // That fallback exists for a good reason (stack + ld-kurono elf segments live
    // outside the region table), but on its own it accepts a KERNEL address,
    // because kernel pages are mapped too - the same flaw clock_gettime had.
    // AccessOk confines everything to the user half first.
    if (!UAccess::AccessOk(ptr, len)) return false;
    // a tracked WRITABLE region covers demand-zero pages not yet faulted in; the
    // user stack and ld-kurono-mapped elf segments live OUTSIDE the region table
    // and pass when their pages are mapped writable (or cow) - e.g. musl fstat()s
    // into a stack buffer while loading a shared library. a read-only region or a
    // read-only non-cow page is -EFAULT, not a ring-0 store into it.
    return user_dst_writable(p->task, p, ptr, len);
}

// Neutral stat result, shared by the formatter so the kvfs/ext4 resolution
// lives in one place.
struct KStatInfo {
    uint64_t dev;
    uint64_t rdev;
    uint64_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    uint64_t blksize;
    uint64_t blocks;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
};

// Resolve an already-translated kurono path via kvfs then ext4.  Returns 0 on
// success, or a negative errno mirroring sys_stat (-2 ENOENT).
// true when a resolved path names a live /dev block node (sda, sda1,
// nvme0n1p2). readlink uses it: musl realpath() walks every component, and a
// device that answers ENOENT there makes ntfs-3g refuse to open it.
static bool blkdev_path_exists(const char* resolved) {
    const char* dn = nullptr;
    if (ls_starts(resolved, "/system/dev/"))   dn = resolved + 12;
    else if (ls_starts(resolved, "/dev/"))     dn = resolved + 5;
    if (!dn || !dn[0]) return false;
    for (const char* c = dn; *c; c++) if (*c == '/') return false;
    int s = blkfd_open_name(dn);
    if (s < 0) return false;
    blkfd_free(s);
    return true;
}

static bool g_stat_nofollow = false;   // set around one lstat-style gather (under kls)
static void fs_si_to_info(const KVFSStatInfo& si, KStatInfo* out);   // defined below
// /dev nodes with no kvfs file: stat and the fstat of the opened fd answer from here
static bool dev_node_info(const char* path, KStatInfo* out) {
    const char* dn = nullptr;
    if (ls_starts(path, "/system/dev/")) dn = path + 12;
    else if (ls_starts(path, "/dev/")) dn = path + 5;
    if (!dn) return false;
    static const struct { const char* name; uint16_t major, minor; } nodes[] = {
        { "null", 1, 3 }, { "zero", 1, 5 }, { "full", 1, 7 }, { "random", 1, 8 }, { "urandom", 1, 9 },
        { "kmsg", 1, 11 }, { "tty", 5, 0 }, { "console", 5, 1 }, { "ptmx", 5, 2 },
    };
    for (unsigned i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        if (!ls_seq(dn, nodes[i].name)) continue;
        memset(out, 0, sizeof(*out));
        out->mode = 0020666; out->nlink = 1; out->blksize = 4096;
        out->rdev = ((uint32_t)nodes[i].major << 8) | nodes[i].minor;
        out->ino = 4600u + i;
        return true;
    }
    return false;
}

static int gather_stat_path(const char* resolved, KStatInfo* out) {
    memset(out, 0, sizeof(*out));
    if (dev_node_info(resolved, out)) return 0;
    KMountPath mp;   // resolved points into it until the end
    {
        if (MountTable::Any()) {
            int mr = MountTable::Resolve(resolved, !(g_stat_nofollow && !g_symlink_old), &mp);
            if (mr < 0) return mr;
            resolved = mp.full;   // canonical (and symlink-resolved through the table)
            if (mp.hit) {
                Ext4Inode in;
                if (MountTable::VolStat(mp.m, mp.rest, &in) != 0) return -2;
                uint32_t ino = 0;
                MountTable::VolLookupIno(mp.m, mp.rest, &ino);
                out->dev     = mp.m.st_dev;
                out->ino     = ino;
                out->mode    = in.i_mode;
                out->nlink   = in.i_links_count;
                out->uid     = in.i_uid;
                out->gid     = in.i_gid;
                out->size    = (uint64_t)in.i_size_lo | ((uint64_t)in.i_size_high << 32);
                out->blksize = MountTable::VolBlockSize(mp.m);
                out->blocks  = in.i_blocks_lo;
                out->atime   = in.i_atime;
                out->mtime   = in.i_mtime;
                out->ctime   = in.i_ctime;
                return 0;
            }
        }
    }

    // /dev/videoN: character device 81:n
    if (VideoDev::PathNode(resolved) >= 0 && KVFS::Exists(resolved)) {
        int n = VideoDev::PathNode(resolved);
        out->mode = 0020666; out->nlink = 1; out->blksize = 4096; out->rdev = (81u << 8) | (uint32_t)n; out->ino = 4500u + (uint32_t)n;
        return 0;
    }

    // /dev/dri nodes are character devices 226:minor (libdrm compares this with the fstat of the opened fd)
    if (DriDev::Enabled() && DriDev::PathIsDri(resolved)) {
        int mn = DriDev::PathMinor(resolved);
        if (mn >= 0) { out->mode = 0020666; out->nlink = 1; out->blksize = 4096; out->rdev = (226u << 8) | (uint32_t)mn; out->ino = 4000u + (uint32_t)mn; return 0; }
    }

    // /dev/pts/N and /dev/ptmx: character devices, inode 3000+N / 2999 like the fstat of the fd
    // (glibc ttyname compares the two).
    {
        const char* q = nullptr;
        if (ls_starts(resolved, "/system/dev/pts/")) q = resolved + 16;
        else if (ls_starts(resolved, "/dev/pts/")) q = resolved + 9;
        if (q && *q >= '0' && *q <= '9') {
            int n = 0;
            while (*q >= '0' && *q <= '9' && n < 1000) n = n * 10 + (*q++ - '0');
            if (*q == 0 && Kpty::Visible(n)) {
                out->ino = (uint64_t)(3000 + n); out->mode = 0020620; out->nlink = 1; out->blksize = 1024;
                return 0;
            }
        }
    }

    // block devices first: there is no kvfs node for /dev/sda1, and a tool that
    // cannot STAT the device never gets as far as opening it. ntfs-3g's
    // ntfs_check_if_mounted() stats the path, so ntfsfix reported "Volume is
    // corrupt. You should run chkdsk" on a healthy disk purely because stat
    // returned ENOENT. report S_IFBLK plus the real size.
    {
        const char* dn = nullptr;
        if (ls_starts(resolved, "/system/dev/"))   dn = resolved + 12;
        else if (ls_starts(resolved, "/dev/"))     dn = resolved + 5;
        if (dn && dn[0]) {
            bool slash = false;
            for (const char* c = dn; *c; c++) if (*c == '/') slash = true;
            if (!slash) {
                int s = blkfd_open_name(dn);
                if (s >= 0) {
                    BlkFd* b = &g_blkfd[s];
                    out->mode    = 0060000 | 0660;      // S_IFBLK | rw-rw----
                    out->nlink   = 1;
                    out->size    = b->len;
                    out->blksize = b->ssz;
                    out->blocks  = b->len / 512u;
                    out->ino     = (uint64_t)(1000 + s);
                    blkfd_free(s);                      // stat only, no handle kept
                    return 0;
                }
            }
        }
    }

    {
        uint32_t pm = 0; uint64_t pi = 0, ps = 0;
        if (proc_stat_path(resolved, &pm, &pi, &ps)) {
            out->ino = pi; out->mode = pm; out->nlink = 1; out->size = ps;
            out->blksize = 4096; out->blocks = 0;
            return 0;
        }
    }

    // lstat semantics: report a symlink as itself instead of following it. kurono's
    // overlay links (/system to /kurono/system) stay opaque. copy stat info out under
    // g_vfs_lock; reading it after is a use-after-free since kvfs close can free it without kls.
    {
        bool nofollow = g_stat_nofollow && !g_symlink_old;
        KVFSStatInfo si;
        if (KVFS::StatInfo(resolved, &si, nofollow) == KVFS_OK) {
            if (si.type == KVFS_SYMLINK && ls_starts(si.LinkTarget(), "/kurono/")) {
                if (KVFS::StatInfo(resolved, &si, false) != KVFS_OK) return -2;
            }
            fs_si_to_info(si, out);
            return 0;
        }
    }

    if (Ext4::IsMounted()) {
        Ext4Inode in;
        if (Ext4::Stat(resolved, &in) == 0) {
            out->mode    = in.i_mode;
            out->nlink   = in.i_links_count;
            out->uid     = in.i_uid;
            out->gid     = in.i_gid;
            out->size    = in.i_size_lo;
            out->blksize = Ext4::BlockSize();
            out->blocks  = in.i_blocks_lo;
            out->atime   = in.i_atime;
            out->mtime   = in.i_mtime;
            out->ctime   = in.i_ctime;
            return 0;
        }
    }
    return -2;  // ENOENT
}

// a KVFSStatInfo (copied under g_vfs_lock) into the neutral stat shape.
static void fs_si_to_info(const KVFSStatInfo& si, KStatInfo* out) {
    memset(out, 0, sizeof(*out));
    out->dev     = si.dev ? si.dev : 1;
    out->ino     = si.ino;
    out->mode    = si.mode;
    switch (si.type) {
        case KVFS_DIR:
        case KVFS_MOUNTPOINT: out->mode |= 0040000; break;   // S_IFDIR
        case KVFS_SYMLINK:    out->mode |= 0120000; break;   // S_IFLNK
        case KVFS_DEVICE:     out->mode |= 0020000; break;   // S_IFCHR
        case KVFS_PIPE:       out->mode |= 0010000; break;   // S_IFIFO
        default:              out->mode |= 0100000; break;   // S_IFREG
    }
    out->nlink   = si.nlink ? si.nlink : 1;
    out->uid     = si.uid;
    out->gid     = si.gid;
    out->size    = si.size;
    out->blksize = si.blksize;
    out->blocks  = si.blocks;
    out->atime   = si.atime;
    out->mtime   = si.mtime;
    out->ctime   = si.ctime;
}

// the kvfs fast path for an elided stat-family call: a private path copy, then a
// g_vfs-locked metadata copy, then the user write with no lock held. resolve is
// LinuxSyscall::ResolvePath (a private static member, so passed in by the caller).
typedef int (*FsResolveFn)(const char*, char*, int, LinuxProcess*);
static void fs_e4i_to_info(const Ext4Inode& in, KStatInfo* out, uint64_t ino = 0, uint64_t dev = 1);
static int fs_stat_fast(LinuxProcess* p, uintptr_t pathname, bool nofollow, KStatInfo* out,
                        FsResolveFn resolve) {
    PathBuf kb;
    PathBuf resolved;
    if (!kb.ok() || !resolved.ok()) return 1;
    if (!fs_path_copy_ok(pathname, kb, kb.cap)) return 1;   // caller takes kls
    { int rr = resolve(kb, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    // the literal test above cannot see a cwd-relative /proc or /dev path, or an
    // xlate alias: judge the RESOLVED path too, and take kls for gather_stat_path
    // (proc/block-node synthesis, KldFw). (rev-b)
    if (fs_elide_path_excluded(resolved)) return 1;
    if (MountTable::NeedsSlow(resolved)) return 1;   // mounted path: slow body (ksl)
    KVFSStatInfo si;
    if (KVFS::StatInfo(resolved, &si, nofollow) != KVFS_OK) {
        if (Ext4::IsMounted()) {
            if (!ls_ext4meta_on()) return 1;   // a runtime mount appeared, so the body below handles this.
            // kvfs does not know this path, so it is an ext4 path. ext4 is the fallback namespace, and
            // there is no mount point node. the walk is validated and runs lock-free. when it finds the
            // volume busy (a create or unlink is running, or a remount) it takes kls.
            Ext4Inode ein;
            int er = Ext4::StatPathFast(resolved, &ein);
            if (er == 0) { fs_e4i_to_info(ein, out); return 0; }
            if (er == -2) return -2;
            return 1;
        }
        return -2;                          // ENOENT
    }
    // kurono's own overlay links stay opaque: lstat of them reports the target,
    // as gather_stat_path did.
    if (nofollow && !g_symlink_old && si.type == KVFS_SYMLINK && ls_starts(si.LinkTarget(), "/kurono/")) {
        if (KVFS::StatInfo(resolved, &si, false) != KVFS_OK) return -2;
    }
    fs_si_to_info(si, out);
    return 0;
}

// an ext4 inode (cached copy, no device I/O) into the neutral stat shape. same
// fields gather_stat_path's ext4 branch fills; ino stays 0 as it did there.
static void fs_e4i_to_info(const Ext4Inode& in, KStatInfo* out, uint64_t ino, uint64_t dev) {
    memset(out, 0, sizeof(*out));
    out->dev     = dev;
    out->ino     = ino;
    out->mode    = in.i_mode;
    out->nlink   = in.i_links_count;
    out->uid     = in.i_uid;
    out->gid     = in.i_gid;
    out->size    = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    out->blksize = Ext4::BlockSize();
    out->blocks  = in.i_blocks_lo;
    out->atime   = in.i_atime;
    out->mtime   = in.i_mtime;
    out->ctime   = in.i_ctime;
}

// fstat/statx-by-fd snapshot: pin the long path and the kvfs/ext4 handle under
// the fd lock, then read only the private copy (a concurrent close/reuse is
// EBADF or the old handle, never ENOENT from a recycled slot).
struct FdStatSnap {
    LinuxFd fd;
    FdPathRef path;
    bool backend_held;
    FdStatSnap() : backend_held(false) { memset(&fd, 0, sizeof(fd)); }
    ~FdStatSnap() { release(); }
    FdStatSnap(const FdStatSnap&) = delete;
    FdStatSnap& operator=(const FdStatSnap&) = delete;
    void release() {
        if (!backend_held) return;
        backend_held = false;
        if (fd.type == LFD_KVFS) kvfs_release(fd.backend_fd);
        else if (fd.type == LFD_EXT4) ext4_release(fd.backend_fd);
    }
};
static int fd_stat_snap(LinuxProcess* p, int fd, FdStatSnap* out) {
    if (!p || !p->fds || fd < 0 || fd >= LINUX_MAX_FDS) return -9;
    SpinLockGuard g(fdt_hdr(p->fds)->lock);
    LinuxFd* f = &p->fds[fd];
    if (!f->open) return -9;
    out->fd = *f;
    out->path.retain_from(&out->fd);
    if ((out->fd.type == LFD_KVFS || out->fd.type == LFD_EXT4) && out->fd.backend_fd >= 0) {
        if (!lsx::retain_dup_backend(&out->fd)) return -24;
        out->backend_held = true;
    }
    return 0;
}

// the constant-answer fd metadata sys_fstat64 reports for the char-dev set: the
// kvfs has no node for /dev/(u)random, the console/ptys or an anon signalfd/
// timerfd, so the path fallback below would ENOENT. one source for fstat and
// statx's AT_EMPTY_PATH leg, so their answers cannot drift.
static bool fs_fstat_const_info(int ty, const LinuxFd* lfd, KStatInfo* out) {
    switch (ty) {
        case LFD_CONSOLE: case LFD_PTY_MASTER: case LFD_PTY_SLAVE:
        case LFD_DEVNULL: case LFD_DEVURANDOM: case LFD_DEVKSHELL:
        case LFD_SIGNALFD: case LFD_TIMERFD: case LFD_KCAST: {
            // the same answer as stat of the path: programs compare the two
            if ((ty == LFD_DEVNULL || ty == LFD_DEVURANDOM) && dev_node_info(fd_path(lfd), out)) return true;
            memset(out, 0, sizeof(*out));
            out->mode    = 0020666;   // S_IFCHR | rw-rw-rw-
            out->nlink   = 1;
            out->blksize = (ty == LFD_CONSOLE) ? 1024 : 4096;
            if (ty == LFD_PTY_SLAVE) { out->ino = (uint64_t)(3000 + lfd->backend_fd); out->mode = 0020620; }
            return true;
        }
        case LFD_MEMFD: {   // a plain file with its exact size
            LinuxShmObj* s = shm_slot(lfd->backend_fd);
            memset(out, 0, sizeof(*out));
            out->mode = 0100777; out->nlink = 0; out->blksize = 4096;
            out->size = s ? s->len : 0; out->blocks = (out->size + 511) / 512;
            out->ino = (uint64_t)(200000 + lfd->backend_fd);
            return true;
        }
        case LFD_INET: {
            memset(out, 0, sizeof(*out));
            out->mode    = 0140777;   // S_IFSOCK
            out->nlink   = 1;
            out->blksize = 4096;
            out->ino     = (uint64_t)(7000 + lfd->backend_fd);
            return true;
        }
        // these have no path: the fallback resolved an empty one to the current directory, and
        // python with a pipe as stdout died on "Is a directory: 1" (gimp's plug-ins).
        case LFD_SOCKET: case LFD_EPOLL: case LFD_EVENTFD: case LFD_INOTIFY: {
            const bool pipe = ty == LFD_SOCKET && lfd->bgen == 1;
            memset(out, 0, sizeof(*out));
            out->mode    = pipe ? 0010600 : ty == LFD_SOCKET ? 0140777 : 0000600;
            out->nlink   = 1;
            out->blksize = 4096;
            out->ino     = 100000ull * (uint64_t)ty + (uint32_t)lfd->backend_fd;
            return true;
        }
        default:
            return false;
    }
}

static void fill_stat64(LinuxStat64* st, const KStatInfo* in) {
    memset(st, 0, sizeof(*st));
    st->st_dev     = in->dev ? in->dev : 1;
    st->st_ino     = in->ino;
    st->st_nlink   = in->nlink;
    st->st_mode    = in->mode;
    st->st_uid     = in->uid;
    st->st_gid     = in->gid;
    st->st_rdev    = in->rdev;
    st->st_size    = (int64_t)in->size;
    st->st_blksize = (int64_t)in->blksize;
    st->st_blocks  = (int64_t)in->blocks;
    st->st_atime   = in->atime;
    st->st_mtime   = in->mtime;
    st->st_ctime   = in->ctime;
}
// built here, then one checked copy: the buffer may be gone or read only by now
static int32_t put_stat64(uintptr_t statbuf, const KStatInfo* in) {
    LinuxStat64 st;
    fill_stat64(&st, in);
    return UAccess::CopyToUser(statbuf, &st, sizeof(st)) == 0 ? 0 : -14;
}

}  // namespace

// statx(332) result: the neutral KStatInfo into the Linux 5.x `struct LinuxStatx`.
// S_IFMT is already in KStatInfo::mode (fs_si_to_info / fs_e4i_to_info add it), the
// same value the stat64 family reports. stx_btime has no separate source: the
// kvfs snapshot (KVFSStatInfo) carries no creation time and the ext4 leg never
// filled one either (klkl_mount's statx has always reported btime = mtime), so
// this reports the modification time there too. stx_mask names what is filled.
static void fill_statx(LinuxStatx* x, const KStatInfo* in) {
    memset(x, 0, sizeof(*x));
    // STATX_BASIC_STATS (type, mode, nlink, uid, gid, atime, mtime, ctime, ino,
    // size, blocks). every field below is filled, so that is the mask we report;
    // an unsupported field (btime, mount id beyond the flat namespace) is named
    // in the mask only when there is a real source, as linux does.
    x->stx_mask       = 0x7FF;
    x->stx_blksize    = (uint32_t)(in->blksize ? in->blksize : 4096);
    x->stx_nlink      = in->nlink;
    x->stx_uid        = in->uid;
    x->stx_gid        = in->gid;
    x->stx_mode       = (uint16_t)in->mode;
    x->stx_ino        = in->ino;
    x->stx_size       = in->size;
    x->stx_blocks     = in->blocks;
    x->stx_atime.tv_sec = (int64_t)in->atime;
    x->stx_btime.tv_sec = (int64_t)in->mtime;
    x->stx_ctime.tv_sec = (int64_t)in->ctime;
    x->stx_mtime.tv_sec = (int64_t)in->mtime;
    x->stx_rdev_major = (uint32_t)(in->rdev >> 8);
    x->stx_rdev_minor = (uint32_t)(in->rdev & 0xFF);
    if (in->dev > 1) {
        uint32_t dv = (uint32_t)in->dev;
        x->stx_dev_major = (dv & 0xfff00u) >> 8;
        x->stx_dev_minor = (dv & 0xffu) | ((dv >> 12) & 0xfff00u);
        x->stx_mnt_id    = dv;
    } else {
        x->stx_dev_major  = 8;
        x->stx_dev_minor  = 1;
        x->stx_mnt_id     = 1;
    }
}

// the fd leg of statx (AT_EMPTY_PATH): the OPEN file's metadata, the way
// sys_fstat64 reports it. KVFS/ext4 answer from their handles (a renamed or
// unlinked file still stats as itself); any other fd resolves its recorded path,
// and an anon fd with no path has no statx to give (-EBADF, as fstat of a
// closed slot).
static int fs_statx_by_fd(LinuxProcess* p, int fd, KStatInfo* out, FsResolveFn resolve) {
    FdStatSnap snap;
    int sr = fd_stat_snap(p, fd, &snap);
    if (sr < 0) return sr;
    LinuxFd* lfd = &snap.fd;
    const int ty = (int)lfd->type;
    const bool e4m = ty == LFD_EXT4 && fd_path(lfd)[0] && MountTable::NeedsSlow(fd_path(lfd));
    // the gate pre-filtered the fd type; re-decide here exactly as sys_fstat64
    // does. a constant type answers with no lock, an ext4/kvfs fd from its pinned
    // handle, and anything else falls to gather_stat_path under kls.
    FsKlsGuard kg(elided_here() && ((ty != LFD_KVFS && ty != LFD_EXT4 && !fs_fstat_const_type(ty)) || e4m));
    if (ty == LFD_EXT4 && !e4m) {
        Ext4Inode ein;
        if (Ext4::StatByFd(lfd->backend_fd, &ein) != 0) return -9;
        fs_e4i_to_info(ein, out);
        return 0;
    }
    if (ty == LFD_KVFS) {
        KVFSStatInfo si;
        int kr;
        if (lfd->backend_fd >= 0) kr = KVFS::StatInfoByFd(lfd->backend_fd, &si);
        else {
            if (!fd_path(lfd)[0]) return -9;
            kr = KVFS::StatInfo(fd_path(lfd), &si, false);
        }
        if (kr != KVFS_OK) return -2;
        fs_si_to_info(si, out);
        return 0;
    }
    // char-dev/anonymous fd: the same constant answer fstat gives (a console fd's
    // path lookup would ENOENT, and would touch /dev state without kls).
    if (fs_fstat_const_info(ty, lfd, out)) return 0;
    if (!fd_path(lfd)[0]) return -9;   // no path and not a file: pipe/socket/anon
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = resolve(fd_path(lfd), resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    return gather_stat_path(resolved, out);
}

// statx does the same kvfs and ext4 lookup as stat64 into LinuxStatx. it replaces an i386
// handler that used a raw node pointer after resolve, skipped ext4, and wrote to the user pointer
// without a gate.
int32_t LinuxSyscall::sys_statx(int dirfd, uintptr_t pathname, uint32_t flags,
                                 uintptr_t statxbuf) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    if (!stat_buf_writable(p, statxbuf, sizeof(LinuxStatx))) return -14;  // -EFAULT
    constexpr int AT_EMPTY_PATH = 0x1000;
    const bool nofollow = (flags & 0x100) != 0;   // AT_SYMLINK_NOFOLLOW

    if ((flags & AT_EMPTY_PATH) && dirfd >= 0) {
        const char* path = (const char*)pathname;
        char c0 = 0;
        if (!path || UAccess::CopyFromUser(&c0, (uint64_t)(uintptr_t)path, 1) == 0) {
            if (c0 == 0) {
                KStatInfo info;
                int fr = fs_statx_by_fd(p, dirfd, &info, &LinuxSyscall::ResolvePath);
                if (fr != 0) return fr;
                LinuxStatx x;
                fill_statx(&x, &info);
                return UAccess::CopyToUser(statxbuf, &x, sizeof(x)) == 0 ? 0 : -14;
            }
        }
    }

    if (elided_here()) {
        KStatInfo info;
        int fr = fs_stat_fast(p, pathname, nofollow && !g_symlink_old, &info, &LinuxSyscall::ResolvePath);
        if (fr == 0) {
            LinuxStatx x;
            fill_statx(&x, &info);
            return UAccess::CopyToUser(statxbuf, &x, sizeof(x)) == 0 ? 0 : -14;
        }
        if (fr < 0) return fr;
    }
    FsKlsGuard kg(elided_here());   // the private copy was special/faulted

    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath((const char*)pathname, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    KStatInfo info;
    g_stat_nofollow = nofollow;
    int r = gather_stat_path(resolved, &info);
    g_stat_nofollow = false;
    if (r != 0) return r;
    LinuxStatx x;
    fill_statx(&x, &info);
    return UAccess::CopyToUser(statxbuf, &x, sizeof(x)) == 0 ? 0 : -14;
}

int32_t LinuxSyscall::sys_stat64(uintptr_t pathname, uintptr_t statbuf) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    if (!stat_buf_writable(p, statbuf, sizeof(LinuxStat64))) return -14;  // EFAULT

    if (elided_here()) {
        KStatInfo info;
        int fr = fs_stat_fast(p, pathname, false, &info, &LinuxSyscall::ResolvePath);
        if (fr == 0) { return put_stat64(statbuf, &info); }
        if (fr < 0) return fr;
    }
    FsKlsGuard kg(elided_here());   // the private copy was special/faulted

    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath((const char*)pathname, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }

    KStatInfo info;
    int r = gather_stat_path(resolved, &info);
    if (r != 0) return r;

    return put_stat64(statbuf, &info);
}

int32_t LinuxSyscall::sys_fstat64(int fd, uintptr_t statbuf) {
    LinuxProcess* p = Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS) return -9;   // EBADF
    if (!stat_buf_writable(p, statbuf, sizeof(LinuxStat64))) return -14;      // EFAULT
    FdStatSnap snap;
    int sr = fd_stat_snap(p, fd, &snap);
    if (sr < 0) return sr;
    LinuxFd* lfd = &snap.fd;
    const int ty = (int)lfd->type;
    const bool e4m = ty == LFD_EXT4 && fd_path(lfd)[0] && MountTable::NeedsSlow(fd_path(lfd));
    FsKlsGuard kg(elided_here() && (((ty != LFD_KVFS && ty != LFD_EXT4) && !fs_fstat_const_type(ty)) || e4m));

    // block fd: S_IFBLK plus the window size (see sys_fstat above)
    if (ty == LFD_BLOCKDEV && lfd->backend_fd >= 0 &&
        lfd->backend_fd < BLKFD_MAX && g_blkfd[lfd->backend_fd].used) {
        BlkFd* bf = &g_blkfd[lfd->backend_fd];
        KStatInfo info;
        memset(&info, 0, sizeof(info));
        info.mode    = 0060660;   // S_IFBLK | rw-rw----
        info.nlink   = 1;
        info.size    = bf->len;
        info.blksize = bf->ssz;
        info.blocks  = bf->len / 512u;
        info.ino     = (uint64_t)(1000 + lfd->backend_fd);
        return put_stat64(statbuf, &info);
    }
    // drm file: char device 226:minor; dma-buf: a 0600 file of its size; sync_file: an
    // anon-inode 0600 regular file with no size.
    if (ty == LFD_DRM || ty == LFD_DMABUF || ty == LFD_SYNCFILE || ty == LFD_V4L) {
        KStatInfo info;
        memset(&info, 0, sizeof(info));
        info.nlink = 1; info.blksize = 4096;
        if (ty == LFD_V4L) {
            info.mode = 0020666;
            info.rdev = (81u << 8) | (uint32_t)VideoDev::Node(lfd);
            info.ino = 4500u + (uint32_t)VideoDev::Node(lfd);
        } else if (ty == LFD_DRM) {
            info.mode = 0020666;
            info.rdev = (226u << 8) | DriDev::FileMinor(lfd);
            info.ino = 4000u + DriDev::FileMinor(lfd);
        } else if (ty == LFD_SYNCFILE) {
            info.mode = 0100600;
            info.ino = 6000u + (uint32_t)lfd->backend_fd;
        } else {
            info.mode = 0100600;
            info.size = (uint64_t)DriDev::DmabufPages((uint32_t)lfd->backend_fd) * 4096ull;
            info.ino = 5000u + (uint32_t)lfd->backend_fd;
        }
        return put_stat64(statbuf, &info);
    }
    {
        // /dev/(u)random included: the path fallback below would ENOENT since
        // the kvfs has no node for it - nss/softoken fstats the fd it seeds
        // from. signalfd/timerfd are anon-inode fds with the same problem. the
        // constant answer lives in fs_fstat_const_info, shared with statx.
        KStatInfo info;
        if (fs_fstat_const_info(ty, lfd, &info)) {
            return put_stat64(statbuf, &info);
        }
    }

    // elided fstat of an ext4 fd: the cached inode of the OPEN file, copied under
    // the ext4 fd-table lock (5b) with no device I/O.
    if (elided_here() && !e4m && ty == LFD_EXT4) {
        Ext4Inode ein;
        if (Ext4::StatByFd(lfd->backend_fd, &ein) != 0) return -9;
        KStatInfo info;
        fs_e4i_to_info(ein, &info);
        return put_stat64(statbuf, &info);
    }

    // elided fstat of a kvfs fd: metadata of the OPEN node (survives rename/unlink),
    // no path walk and no kls. a dir fd has no handle, so go by its path.
    if (elided_here() && ty == LFD_KVFS) {
        KVFSStatInfo si;
        int kr;
        if (lfd->backend_fd >= 0) {
            kr = KVFS::StatInfoByFd(lfd->backend_fd, &si);
        } else {
            // dir fd: no handle, stat by the snapshotted path.
            if (!fd_path(lfd)[0]) return -9;
            kr = KVFS::StatInfo(fd_path(lfd), &si, false);
        }
        if (kr != KVFS_OK) return -2;   // ENOENT, as the path fallback answered
        KStatInfo info;
        fs_si_to_info(si, &info);
        return put_stat64(statbuf, &info);
    }

    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(fd_path(lfd), resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }

    KStatInfo info;
    int r = gather_stat_path(resolved, &info);
    if (r != 0) return r;

    return put_stat64(statbuf, &info);
}

// the body's half of the gate (see ls_fs_kls_elide, cases 89 and 267). an elided readlink may run
// lock-free only for an absolute path outside the excluded prefixes. /proc virtual links walk another
// process's records, a /dev path reaches the block-dev registry, and a dirfd-relative *at() call has
// already been rewritten to a kernel stack path by the x64 entry. all of those keep kls.
static bool readlink_nokls_ok(const char* path) {
    return path && path[0] == '/' && !fs_elide_path_excluded(path);
}

// readlink(2)/readlinkat(2) from user space: resolve into a kernel buffer, then
// check only the bytes the result writes (linux writes len bytes, not bufsiz)
// before the copy: a read-only / unmapped / broker read-only destination is
// -EFAULT instead of a ring-0 store through the WP fallback.
int LinuxSyscall::ReadlinkUser(const char* path, char* buf, int bufsiz) {
    if (!path || !buf || bufsiz <= 0) return -22;   // -EINVAL
    PathBuf tmp(4096);
    if (!tmp.ok()) return -12;
    int cap = bufsiz < tmp.cap ? bufsiz : tmp.cap;
    // the entry gate elided this call; reclaim kls for any shape it cannot answer lock-free (/proc,
    // /dev or a relative path). copy the path into the frame first, so a sibling rewrite cannot race
    // and an unmapped pointer is EFAULT. if the copy fails, use the old body.
    const bool el = elided_here();
    PathBuf snap;
    if (!snap.ok()) return -12;
    const char* use = path;
    bool copied = false;
    // a user pointer is copied on both ways in: the /proc test in ReadlinkResolve read it raw, and a bad one
    // stopped the kernel. a pointer above user space is the x64 entry's own copy
    if (el || (uint64_t)(uintptr_t)path <= USER_SPACE_TOP) {
        int64_t cn = UAccess::StrNCopyFromUser(snap, (uint64_t)(uintptr_t)path, snap.cap);
        if (cn < 0) return -14;
        if (cn >= KVFS_MAX_PATH) return -36;
        use = snap;
        copied = cn < KVFS_MAX_PATH - 1;
    }
    FsKlsGuard rg(el && !(copied && readlink_nokls_ok(use) && !MountTable::NeedsSlow(use)));
    int n = ReadlinkResolve(use, tmp, cap);
    if (n <= 0) return n;
    // this may run elided. an elided entry skips the clone-built record resync, so Current() can
    // be stale or empty. the caller's own TASK is authoritative. resolve its record the way
    // prctl (157) and rt_sigreturn (15) do, or the destination check and the copy would use
    // another process's address space.
    Process* t = Scheduler::GetCurrentProcess();
    int pidx = find_process_index_by_task(t);
    LinuxProcess* p = pidx >= 0 ? LinuxSyscall::GetProcess(pidx) : nullptr;
    if (!p || !p->task || !user_dst_writable(p->task, p, (uint64_t)(uintptr_t)buf, (uint64_t)n)) return -14;
    // race 9: readlink keeps kls but an elided munmap can still remove the user
    // buffer under this store.
    { MmUserScope _um(p->task->address_space); if (!user_put(buf, tmp, (uint64_t)n)) return -14; }
    return n;
}

// a kvfs link target as the linux path it stands for (/system/tmp/c -> /tmp/c):
// the inverse of the ResolvePath prefix table for the directories a link made
// through the linux layer can point into
const char* LinuxSyscall::LinuxPathOfLinkTarget(const char* t, char* out, int mx) {
    struct R { const char* kur; const char* lin; };
    static const R rev[] = {
        { "/system/tmp/",       "/tmp/" },       { "/system/tmp",      "/tmp" },
        { "/system/etc/",       "/etc/" },       { "/system/etc",      "/etc" },
        { "/system/var/cache/", "/var/cache/" }, { "/system/var/lib/", "/var/lib/" },
        { "/system/var/spool/", "/var/spool/" }, { "/system/var/",     "/var/" },
        { "/system/log/",       "/var/log/" },   { "/system/run/",     "/run/" },
        { "/system/bin/",       "/usr/bin/" },   { "/system/bin",      "/usr/bin" },
        { "/system/lib/",       "/usr/lib/" },   { "/system/libexec/", "/usr/libexec/" },
        { "/system/share/",     "/usr/share/" }, { "/system/include/", "/usr/include/" },
        { "/system/local/",     "/usr/local/" }, { "/system/dev/",     "/dev/" },
        { "/system/proc/",      "/proc/" },      { "/system/sys/",     "/sys/" },
        { nullptr, nullptr }
    };
    for (int i = 0; rev[i].kur; i++) {
        if (!ls_starts(t, rev[i].kur)) continue;
        int kl = ls_slen(rev[i].kur);
        if (rev[i].kur[kl - 1] != '/' && t[kl] != 0) continue;   // bare dir: whole component only
        ls_scpy(out, rev[i].lin, mx);
        ls_cat(out, t + kl, mx);
        return out;
    }
    return t;
}

int LinuxSyscall::ReadlinkResolve(const char* path, char* buf, int bufsiz) {
    if (!path || !buf || bufsiz <= 0) return -22;   // -EINVAL
    // SMAP: path is the caller's string and buf is its output buffer; both are
    // declared user memory for this call, so one AC window covers the walk and
    // the copy-out (no block/schedule happens in here).
    UAccess::AcScope _ac;
    // resolve the caller's record from its TASK, not the per-cpu linux index. an elided entry skips
    // the clone-built record resync (see the prctl note in LOCK_ORDER). on the kls path the entry
    // resynced it anyway, so the record is the same there. this also makes sure ResolvePath's relative
    // branch and the /proc/self substitution read the address space of the process that is asking.
    Process* rt = Scheduler::GetCurrentProcess();
    int rpi = find_process_index_by_task(rt);
    LinuxProcess* p = rpi >= 0 ? LinuxSyscall::GetProcess(rpi) : Current();
    auto streq = [](const char* x, const char* y) {
        while (*x && *y) { if (*x != *y) return false; x++; y++; }
        return *x == *y;
    };
    // /proc/<self|pid>/{exe,cwd,root,fd/N}: the virtual symlinks linux exposes
    // for a process. busybox's applet dispatcher execs /proc/self/exe, so a
    // broken exe here made most applets "not found" inside busybox sh.
    {
        const char* pp = path;
        if (ls_starts(pp, "/system/proc")) pp += 7;
        if (ls_starts(pp, "/proc/") && pp[6]) {
            const char* c = pp + 6;
            LinuxProcess* target = nullptr;
            if (ls_starts(c, "self") && (c[4] == '/' || c[4] == 0)) { target = p; c += 4; }
            else if (*c >= '0' && *c <= '9') {
                uint32_t tpid = 0; int nd = 0;
                while (*c >= '0' && *c <= '9' && nd < 6) { tpid = tpid * 10 + (uint32_t)(*c - '0'); c++; nd++; }
                if (*c == 0 || *c == '/') target = proc_lp_by_pid(tpid);
            }
            if (*c == '/') c++;
            if (target) {
                if (streq(c, "exe")) {
                    const char* exe = (target->task && target->task->exe_path[0]) ? target->task->exe_path
                                    : (target->name[0] ? target->name : nullptr);
                    if (!exe) return -2;
                    int n = 0; while (exe[n] && n < bufsiz) { buf[n] = exe[n]; n++; }
                    return n;
                }
                if (streq(c, "cwd")) {
                    const char* d = target->cwd[0] ? target->cwd : "/";
                    int n = 0; while (d[n] && n < bufsiz) { buf[n] = d[n]; n++; }
                    return n;
                }
                if (streq(c, "root")) {
                    const char* d = "/";
                    int n = 0; while (d[n] && n < bufsiz) { buf[n] = d[n]; n++; }
                    return n;
                }
                if (ls_starts(c, "fd/") && target->fds) {
                    int fd = 0; bool num = true;
                    for (const char* d = c + 3; *d; d++) {
                        if (*d < '0' || *d > '9') { num = false; break; }
                        fd = fd * 10 + (*d - '0');
                    }
                    if (!num || fd < 0 || fd >= LINUX_MAX_FDS) return -2;
                    // copy under the fd lock: close clears/frees the path in that same
                    // section, so an unlocked fd_path read could see a recycled slot.
                    SpinLockGuard fg(fdt_hdr(target->fds)->lock);
                    LinuxFd* tf = &target->fds[fd];
                    if (!tf->open) return -2;
                    const char* fp = fd_path(tf);
                    if (fp && fp[0]) {
                        int n = 0; while (fp[n] && n < bufsiz) { buf[n] = fp[n]; n++; }
                        return n;
                    }
                    const char* anon = tf->type == LFD_PIPE ? "pipe:[1]"
                                     : tf->type == LFD_SOCKET ? "socket:[1]"
                                     : "anon_inode:[1]";
                    int n = 0; while (anon[n] && n < bufsiz) { buf[n] = anon[n]; n++; }
                    return n;
                }
            }
        }
    }
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    if (DriDev::Enabled()) { int rl = DriDev::Readlink(resolved, buf, bufsiz); if (rl >= 0) return rl; }   // the drm sysfs links (kvfs resolves a final symlink away)
    // readlink returns the link itself, not its target, and keeps the overlay links opaque. stat info
    // is copied under g_vfs_lock, so no raw node pointer outlives the lock; that was a real
    // use-after-free on the elided path.
    KVFSStatInfo si;
    const bool nofollow = !g_symlink_old;
    bool have = KVFS::StatInfo(resolved, &si, nofollow) == KVFS_OK;
    if (have && si.type == KVFS_SYMLINK && ls_starts(si.LinkTarget(), "/kurono/"))
        have = KVFS::StatInfo(resolved, &si, false) == KVFS_OK;
    if (have && si.type == KVFS_SYMLINK) {
        // a real symlink -> return its target, as the linux path
        PathBuf lin;
        if (!lin.ok()) return -12;
        const char* t = LinuxPathOfLinkTarget(si.LinkTarget(), lin, KVFS_MAX_PATH);
        int k = 0; while (t[k] && k < bufsiz) { buf[k] = t[k]; k++; }
        return k;
    }
    // a path that exists but is not a symlink returns -EINVAL; returning -ENOENT
    // breaks rust canonicalize and floods the logs with NotFound retries. missing
    // paths still return -ENOENT.
    if (have) return -22;   // -EINVAL: real node, not a symlink
    if (blkdev_path_exists(resolved)) return -22;  // block node, not a symlink
    return -2;           // -ENOENT: nothing at that path
}

int32_t LinuxSyscall::sys_fstatat64(int dirfd, uintptr_t pathname,
                                    uintptr_t statbuf, int flags) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    if (!stat_buf_writable(p, statbuf, sizeof(LinuxStat64))) return -14;  // EFAULT

    const char* path = (const char*)pathname;
    constexpr int AT_EMPTY_PATH = 0x1000;
    // musl/glibc implement fstat() as newfstatat(fd, "", buf, AT_EMPTY_PATH): an empty
    // path means stat the dirfd itself. read the user string only through UAccess,
    // never as a direct user read.
    if (flags & AT_EMPTY_PATH) {
        if (!pathname) return sys_fstat64(dirfd, statbuf);
        char ebuf[2];
        int64_t en = UAccess::StrNCopyFromUser(ebuf, pathname, (int)sizeof(ebuf));
        if (en < 0) return -14;
        if (en == 0) return sys_fstat64(dirfd, statbuf);
    }

    const bool nofollow = (flags & 0x100) != 0;   // AT_SYMLINK_NOFOLLOW
    if (elided_here()) {
        KStatInfo info;
        int fr = fs_stat_fast(p, pathname, nofollow && !g_symlink_old, &info, &LinuxSyscall::ResolvePath);
        if (fr == 0) { return put_stat64(statbuf, &info); }
        if (fr < 0) return fr;
    }
    FsKlsGuard kg(elided_here());   // the private copy was special/faulted

    // dirfd is otherwise ignored: relative paths resolve against the process
    // cwd, matching the i386 LSYS_FSTATAT handler.
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }

    KStatInfo info;
    g_stat_nofollow = nofollow;
    int r = gather_stat_path(resolved, &info);
    g_stat_nofollow = false;
    if (r != 0) return r;

    return put_stat64(statbuf, &info);
}

// lstat(2): stat without following a final symlink
int32_t LinuxSyscall::sys_lstat64(uintptr_t pathname, uintptr_t statbuf) {
    return sys_fstatat64(-100, pathname, statbuf, 0x100);
}

// build the uname result on the kernel stack and copy it out through UAccess,
// never writing through an unvalidated user pointer.
int32_t LinuxSyscall::sys_uname(uintptr_t buf) {
    LinuxUtsname u;
    memset(&u, 0, sizeof(u));
    ls_scpy(u.sysname, "Linux", sizeof(u.sysname));
    {   // the pc's name: the kls config's copy, set at boot and by the first-boot setup
        KLSConfig* kc = KLS::GetConfig();
        char hn[32];
        int i = 0;
        if (kc) for (; i < (int)sizeof(hn) - 1 && kc->hostname[i]; i++) hn[i] = kc->hostname[i];
        hn[i] = 0;
        ls_scpy(u.nodename, hn[0] ? hn : "kurono", sizeof(u.nodename));
    }
    ls_scpy(u.release, "6.1.0-kurono", sizeof(u.release));
    ls_scpy(u.version, "#1 SMP Kurono OS Linux Subsystem", sizeof(u.version));
    ls_scpy(u.machine, "i686", sizeof(u.machine));
    ls_scpy(u.domainname, "(none)", sizeof(u.domainname));
    if (UAccess::CopyToUser((uint64_t)buf, &u, sizeof(u)) != 0) return -14;  // -EFAULT
    return 0;
}

// bounded, staged on the kernel stack and copied out through the validated
// UAccess helper, not written straight into the user pointer with a user-supplied size.
int64_t LinuxSyscall::sys_getcwd(uintptr_t buf, uint64_t size) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    if (size == 0) return -22;                       // -EINVAL
    // measure the whole cwd first: the old check ran on the already-cut copy,
    // so a small buffer got a truncated path instead of -ERANGE.
    uint64_t n = 0;
    while (n < LINUX_PATH_MAX - 1 && p->cwd[n]) n++;
    if (n + 1 > size) return -34;                    // -ERANGE: buffer too small
    if (UAccess::CopyToUser((uint64_t)buf, p->cwd, n + 1) != 0) return -14;
    // this impl returns the (possibly >4gb) user buffer pointer; widen the
    // return so it is not truncated/sign-mangled back to userspace
    return (int64_t)(uintptr_t)buf;
}

int32_t LinuxSyscall::sys_chdir(uintptr_t pathname) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    const char* path = (const char*)pathname;
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    {
        KMountPath mp;
        if (MountTable::Any()) {
            int mr = MountTable::Resolve(resolved, true, &mp);
            if (mr < 0) return mr;
            if (!path_set(resolved, KVFS_MAX_PATH, mp.full)) return -36;
            if (mp.hit) {
                if (MountTable::VolIsDir(mp.m, mp.rest)) {
                    ls_scpy(p->cwd, resolved, LINUX_PATH_MAX);
                    return 0;
                }
                if (MountTable::VolExists(mp.m, mp.rest)) return -20;
                return -2;
            }
        }
    }

    if (KVFS::IsDir(resolved) || (Ext4::IsMounted() && Ext4::IsDir(resolved))) {
        ls_scpy(p->cwd, resolved, LINUX_PATH_MAX);
        return 0;
    }
    // -ENOTDIR only for something that exists; a missing path is -ENOENT
    if (KVFS::Exists(resolved) || (Ext4::IsMounted() && Ext4::Exists(resolved))) return -20;
    return -2;
}

int32_t LinuxSyscall::sys_mkdir(uintptr_t pathname, uint32_t mode) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    const char* path = (const char*)pathname;
    FsKlsGuard kg;    // an ext4-only path stays off kls, anything else takes it here.
    PathBuf snapm;
    if (!snapm.ok()) return -12;
    if (elided_here()) {
        int64_t cn = UAccess::StrNCopyFromUser(snapm, pathname, snapm.cap);
        if (cn < 0 || cn >= KVFS_MAX_PATH - 1) kg.take(); else path = snapm;
    }
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    KMountPath mp;
    if (MountTable::Any()) {
        int mr = MountTable::Resolve(resolved, false, &mp);
        if (mr < 0) return mr;
        if (!path_copy(resolved, resolved.cap, mp.full)) return -36;   // sizeof here is the object, not the buffer
        if (mp.hit && elided_here() && !kg.taken) kg.take();
    }
    bool e4only = false;
    if (elided_here() && !kg.taken) {
        e4only = ns_ext4_owned(resolved, true);
        if (!e4only) kg.take();
    }
    if (!AdminGate::AuthorizePathWrite(resolved, "mkdir")) return -1;

    if (mp.hit) {
        uint16_t kmode = (uint16_t)(apply_umask(p, mode) & 0777);
        int er = MountTable::VolMkdir(mp.m, mp.rest, kmode);
        if (er == -2 && fs_union_data_path(resolved) && fs_union_parent_exists(resolved) &&
            MountTable::VolEnsureParents(mp.m, mp.rest) == 0)
            er = MountTable::VolMkdir(mp.m, mp.rest, kmode);
        if (er == 0) {
            MountTable::VolSetMeta(mp.m, mp.rest, -1, (int64_t)p->euid, (int64_t)p->egid, -1, -1);
            lsx::ino_event(resolved, IN_CREATE, true); return 0;
        }
        return er < -1 ? er : -13;
    }

    int r = e4only ? -1 : KVFS::Mkdir(resolved, (uint16_t)(apply_umask(p, mode) & 0777));
    if (r == 0) {
        // a new directory belongs to its creator, as on linux.
        KVFS::Chown(resolved, (uint16_t)p->euid, (uint16_t)p->egid);
        return 0;
    }

    // kvfs has the name: that is EEXIST, whatever volume is mounted. a read-only one
    // answered EROFS here and every `mkdir -p` of an existing folder failed
    if (r == KVFS_ERR_EXISTS && !ls_boot_flag("kurono.shellmount=legacy")) return -17;
    if (Ext4::IsMounted()) {
        int er = Ext4::Mkdir(resolved, (uint16_t)(apply_umask(p, mode) & 0777));
        if (er == 0) {
            (void)Ext4::SetMeta(resolved, -1, (int64_t)p->euid, (int64_t)p->egid, -1, -1);
            return 0;
        }
        if (er < -1) return er;     // errno from the driver (EEXIST, ENOENT, ENOTDIR, ENOSPC)
    }
    // if the path exists return -EEXIST, not -EPERM. gecko maps EPERM to access denied while it
    // treats EEXIST as success, so -1 made the profile directory fail with Profile Missing.
    if (KVFS::Exists(resolved) || (Ext4::IsMounted() && Ext4::Exists(resolved)))
        return -17;   // -EEXIST
    {   // say why a create failed (first few): the kvfs error code names the real cause
        static int nmk = 0;
        if (g_sctrace_dbg() && nmk < 12) {
            nmk++;
            SerialLogger::Log("[mkdir] fail r="); SerialLogger::LogDec(r);
            SerialLogger::Log(" "); SerialLogger::Log(resolved); SerialLogger::Log("\r\n");
        }
    }
    switch (r) {
        case KVFS_ERR_NOT_FOUND: return -2;    // parent missing: ENOENT, so mkdirp creates it and retries
        case KVFS_ERR_NOT_DIR:   return -20;   // ENOTDIR
        case KVFS_ERR_NO_MEM:    return -12;   // ENOMEM
        case KVFS_ERR_FULL:      return -28;   // ENOSPC
        case KVFS_ERR_INVALID:   return -22;   // EINVAL
        default: break;
    }
    return -13;       // -EACCES for a genuine create failure
}

int32_t LinuxSyscall::sys_rmdir(uintptr_t pathname) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    const char* path = (const char*)pathname;
    FsKlsGuard kg;
    PathBuf snapr;
    if (!snapr.ok()) return -12;
    if (elided_here()) {
        int64_t cn = UAccess::StrNCopyFromUser(snapr, pathname, snapr.cap);
        if (cn < 0 || cn >= KVFS_MAX_PATH - 1) kg.take(); else path = snapr;
    }
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    KMountPath mp;
    if (MountTable::Any()) {
        int mr = MountTable::Resolve(resolved, false, &mp);
        if (mr < 0) return mr;
        if (!path_copy(resolved, resolved.cap, mp.full)) return -36;   // sizeof here is the object, not the buffer
        if (mp.hit && elided_here() && !kg.taken) kg.take();
    }
    bool e4only = false;
    if (elided_here() && !kg.taken) {
        e4only = ns_ext4_owned(resolved, false);
        if (!e4only) kg.take();
    }
    if (!AdminGate::AuthorizePathWrite(resolved, "rmdir")) return -1;

    if (mp.hit) {
        int er = MountTable::VolRmdir(mp.m, mp.rest);
        if (er == 0) { lsx::ino_event(resolved, IN_DELETE, true); return 0; }
        return er < -1 ? er : -2;
    }

    if (!e4only) {
        int rr = KVFS::Rmdir(resolved);
        if (rr == 0) return 0;
        if (rr == KVFS_ERR_BUSY) return -16;
    }
    if (Ext4::IsMounted()) {
        int er = Ext4::Rmdir(resolved);
        if (er == 0) return 0;
        if (er < -1) return er;
    }
    return -2;
}

int32_t LinuxSyscall::sys_unlink(uintptr_t pathname) {
    LinuxProcess* p = Current();
    if (!p) return -1;
    const char* path = (const char*)pathname;
    FsKlsGuard kg;
    PathBuf snapu;
    if (!snapu.ok()) return -12;
    if (elided_here()) {
        int64_t cn = UAccess::StrNCopyFromUser(snapu, pathname, snapu.cap);
        if (cn < 0 || cn >= KVFS_MAX_PATH - 1) kg.take(); else path = snapu;
    }
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    KMountPath mp;
    if (MountTable::Any()) {
        int mr = MountTable::Resolve(resolved, false, &mp);
        if (mr < 0) return mr;
        if (!path_copy(resolved, resolved.cap, mp.full)) return -36;   // sizeof here is the object, not the buffer
        if (mp.hit && elided_here() && !kg.taken) kg.take();
    }
    bool e4only = false;
    if (elided_here() && !kg.taken) {
        e4only = ns_ext4_owned(resolved, false);
        if (!e4only) kg.take();
    }
    if (!AdminGate::AuthorizePathWrite(resolved, "unlink")) return -1;

    if (mp.hit) {
        int er = MountTable::VolUnlink(mp.m, mp.rest);
        if (er == 0) { lsx::ino_event(resolved, IN_DELETE, false); return 0; }
        return er < -1 ? er : -2;
    }

    if (!e4only) {
        int ur = KVFS::Unlink(resolved);
        if (ur == 0) return 0;
        if (ur == KVFS_ERR_BUSY) return -16;
    }
    if (Ext4::IsMounted()) {
        int er = Ext4::Unlink(resolved);
        if (er == 0) return 0;
        if (er < -1) return er;
    }
    return -2;
}

// rename/renameat/renameat2 (all normalized here by the dispatcher). the KVFS move is exactly the
// old body; a source that only ext4 has goes to Ext4::Rename (EXDEV across the two).
int32_t LinuxSyscall::sys_rename(uintptr_t oldpath, uintptr_t newpath) {
    LinuxProcess* p = Current();
    const char* oldp = (const char*)oldpath;
    const char* newp = (const char*)newpath;
    if (!p || !oldp || !newp) return -22;   // -EINVAL
    FsKlsGuard kg;
    PathBuf so, sn;
    if (!so.ok() || !sn.ok()) return -12;
    if (elided_here()) {
        int64_t a = UAccess::StrNCopyFromUser(so, oldpath, so.cap);
        int64_t b = UAccess::StrNCopyFromUser(sn, newpath, sn.cap);
        if (a < 0 || a >= KVFS_MAX_PATH - 1 || b < 0 || b >= KVFS_MAX_PATH - 1) kg.take();
        else { oldp = so; newp = sn; }
    }
    PathBuf ro, rn;
    if (!ro.ok() || !rn.ok()) return -12;
    { int rr = ResolvePath(oldp, ro, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    { int rr = ResolvePath(newp, rn, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    KMountPath mpo, mpn;
    if (MountTable::Any()) {
        int a = MountTable::Resolve(ro, false, &mpo);
        if (a < 0) return a;
        if (!path_set(ro, KVFS_MAX_PATH, mpo.full)) return -36;
        int b = MountTable::Resolve(rn, false, &mpn);
        if (b < 0) return b;
        if (!path_set(rn, KVFS_MAX_PATH, mpn.full)) return -36;
        if ((mpo.hit || mpn.hit) && elided_here() && !kg.taken) kg.take();
    }
    if (elided_here() && !kg.taken) {
        if (!(ns_ext4_owned(ro, false) && ns_ext4_owned(rn, true))) kg.take();
    }
    if ((AdminGate::PathNeedsElevation(ro) && !AdminGate::AuthorizePathWrite(ro, "rename")) ||
        (AdminGate::PathNeedsElevation(rn) && !AdminGate::AuthorizePathWrite(rn, "rename"))) return -1;
    if (mpo.hit || mpn.hit) {
        if (!(mpo.hit && mpn.hit) || mpo.entry_id != mpn.entry_id) return -18;   // EXDEV
        int er = MountTable::VolRename(mpo.m, mpo.rest, mpn.rest);
        if (er == -2 && fs_union_data_path(rn) && fs_union_parent_exists(rn) &&
            MountTable::VolEnsureParents(mpo.m, mpn.rest) == 0)
            er = MountTable::VolRename(mpo.m, mpo.rest, mpn.rest);
        if (er == 0) lsx::ino_moved(ro, rn, false);
        return er == 0 ? 0 : (er < -1 ? er : -2);
    }
    if (Ext4::IsMounted() && ls_ext4ns_on() && !kg.taken && elided_here()) {
        // every elided rename is ext4-owned on both ends (checked above)
        int er = Ext4::Rename(ro, rn);
        return er == 0 ? 0 : (er < -1 ? er : -2);
    }
    if (Ext4::IsMounted() && !KVFS::Exists(ro) && Ext4::Exists(ro)) {
        PathBuf par;
        if (!par.ok()) return -12;
        ns_parent_of(rn, par, KVFS_MAX_PATH);
        if (KVFS::Exists(rn) || KVFS::Exists(par)) return -18;   // -EXDEV
        int er = Ext4::Rename(ro, rn);
        return er == 0 ? 0 : (er < -1 ? er : -2);
    }
    // check the source before the target is touched. otherwise rename(a, a) would unlink a and
    // then fail the move, and a missing source would still delete the target.
    if (!KVFS::Exists(ro)) return -2;        // -ENOENT
    if (ls_seq(ro, rn)) return 0;            // same file: linux does nothing
    if (KVFS::SameNode(ro, rn)) return 0;    // two names of one file: also nothing
    // Move replaces the target itself, and only once it knows the rename can work. deleting the
    // target first would lose it when the rename is refused, for example a folder over a file.
    switch (KVFS::Move(ro, rn)) {
        case KVFS_OK:            return 0;
        case KVFS_ERR_NOT_DIR:   return -20;
        case KVFS_ERR_IS_DIR:    return -21;
        case KVFS_ERR_INVALID:   return -22;   // a folder into itself
        case KVFS_ERR_BUSY:      return -16;   // EBUSY
        case KVFS_ERR_EXISTS:    return -17;   // EEXIST
        case KVFS_ERR_NOT_EMPTY: return -39;
        case KVFS_ERR_NO_MEM:    return -12;
        case KVFS_ERR_FULL:      return -28;
        default:                 return -2;
    }
}

// the mode bits against the caller's ids. root passes, except that nothing is
// executable without an x bit somewhere.
static int access_check(const KStatInfo& st, uint32_t uid, uint32_t gid, uint32_t mode) {
    if (!mode) return 0;
    const bool dir = (st.mode & 0170000) == 0040000;
    if (uid == 0) return (mode & 1) && !dir && !(st.mode & 0111) ? -13 : 0;
    const uint32_t bits = uid == st.uid ? (st.mode >> 6) : gid == st.gid ? (st.mode >> 3) : st.mode;
    return (bits & mode & 7) == mode ? 0 : -13;
}

static bool access_pseudo_dev(const char* path) {
    const char* n = ls_starts(path, "/system/dev/") ? path + 12 : ls_starts(path, "/dev/") ? path + 5 : nullptr;
    if (!n) return false;
    static const char* const names[] = { "null", "zero", "urandom", "random", "tty", "console", "ptmx", "kmsg" };
    for (const char* d : names) if (ls_seq(n, d)) return true;
    return false;
}

int32_t LinuxSyscall::sys_access(uintptr_t pathname, uint32_t mode, uint32_t flags, int dirfd) {
    const uint32_t F_NOFOLLOW = 0x100, F_EACCESS = 0x200, F_EMPTY = 0x1000;
    LinuxProcess* p = Current();
    if (!p) return -1;
    if ((mode & ~7u) || (flags & ~(F_NOFOLLOW | F_EACCESS | F_EMPTY))) return -22;
    const uint32_t uid = (flags & F_EACCESS) ? p->euid : p->uid;
    const uint32_t gid = (flags & F_EACCESS) ? p->egid : p->gid;
    const bool nofollow = (flags & F_NOFOLLOW) != 0;
    char c0 = 0;
    const bool copied = UAccess::CopyFromUser(&c0, pathname, 1) == 0;
    KStatInfo info;
    if (!pathname) return -14;
    // a dirfd-relative path arrives rewritten in a kernel buffer, which the user
    // copy refuses; only a readable empty string is AT_EMPTY_PATH
    if (copied && c0 == 0) {
        if (!(flags & F_EMPTY)) return -2;
        int fr = fs_statx_by_fd(p, dirfd, &info, &LinuxSyscall::ResolvePath);
        return fr != 0 ? fr : access_check(info, uid, gid, mode);
    }
    // same two paths as stat: the lock-free kvfs answer, else under kls
    if (elided_here()) {
        int fr = fs_stat_fast(p, pathname, nofollow && !g_symlink_old, &info, &LinuxSyscall::ResolvePath);
        if (fr == 0) return access_check(info, uid, gid, mode);
        if (fr < 0 && fr != -2) return fr;
    }
    FsKlsGuard kg(elided_here());
    PathBuf resolved;
    if (!resolved.ok()) return -12;
    { int rr = ResolvePath((const char*)pathname, resolved, KVFS_MAX_PATH, p); if (rr < 0) return rr; }
    g_stat_nofollow = nofollow;
    int r = gather_stat_path(resolved, &info);
    g_stat_nofollow = false;
    if (r == -2 && access_pseudo_dev(resolved)) {   // open() makes these up by name
        memset(&info, 0, sizeof(info));
        info.mode = 0020666;
        r = 0;
    }
    if (r != 0) return r;
    return access_check(info, uid, gid, mode);
}


static int proc_put_dirent(uint8_t* buf, uint32_t pos, uint64_t count,
                           const char* name, uint8_t type, uint64_t ino, uint64_t off) {
    int nl = ls_slen(name);
    if (nl > 255) nl = 255;
    uint16_t reclen = (uint16_t)(19 + nl + 1 + 7) & ~7;
    if (pos + reclen > count) return 0;
    LinuxDirent64* de = (LinuxDirent64*)(buf + pos);
    de->d_ino = ino;
    de->d_type = type;
    memcpy(de->d_name, name, nl);
    de->d_name[nl] = 0;
    de->d_reclen = reclen;
    de->d_off = off;
    return reclen;
}

// synthesized numeric /proc tree: /proc, /proc/<pid>, /proc/<pid>/task and
// /proc/<pid>/task/<tid>. every other path still lists kvfs.
static int proc_getdents_lfd(LinuxFd* lfd, uint8_t* buf, uint64_t count) {
    const char* pp = fd_path(lfd);
    if (ls_starts(pp, "/system/proc")) pp += 7;

    // root: kvfs static children first, then one directory per process.
    if (ls_seq(pp, "/proc") || ls_seq(pp, "/proc/")) {
        KVFSNode* node = KVFS::Resolve("/system/proc");
        int static_n = (node && node->is_dir()) ? node->child_count : 0;
        uint32_t pids[LINUX_MAX_PROCS + 64];
        int np = 0;
        for (int i = 0; i < LINUX_MAX_PROCS && np < LINUX_MAX_PROCS; i++) {
            LinuxProcess* q = LinuxSyscall::GetProcess(i);
            if (!q || !q->active || q->exited) continue;
            if (q->task && q->task->is_thread()) continue;   // threads live under /proc/<pid>/task
            pids[np++] = q->pid;
        }
        uint32_t kp[64];
        int nk = Scheduler::CollectKernelTaskPids(kp, 64);
        for (int i = 0; i < nk && np < LINUX_MAX_PROCS + 63; i++) pids[np++] = proc_display_pid(kp[i]);

        int total = static_n + np;
        int idx = (int)lfd->offset;
        uint32_t pos = 0;
        while (idx < total && pos + 280 < count) {
            if (idx < static_n) {
                KVFSNode* child = node->children[idx];
                if (!child) { idx++; lfd->offset = (uint64_t)idx; continue; }
                uint8_t ty = child->is_dir() ? 4 : child->type == KVFS_SYMLINK ? 10 :
                             child->type == KVFS_DEVICE ? 2 : child->type == KVFS_PIPE ? 1 : 8;
                int rl = proc_put_dirent(buf, pos, count, child->name, ty,
                                         (uint64_t)(uintptr_t)(child->link_to ? child->link_to : child), (uint64_t)(idx + 1));
                if (!rl) break;
                pos += (uint32_t)rl;
            } else {
                char nb[16];
                { int v = (int)pids[idx - static_n], n = 0; char t[16];
                  if (v == 0) t[n++] = '0';
                  while (v > 0) { t[n++] = (char)('0' + v % 10); v /= 10; }
                  int k = 0; while (n > 0) nb[k++] = t[--n]; nb[k] = 0; }
                int rl = proc_put_dirent(buf, pos, count, nb, 4,
                                         (uint64_t)pids[idx - static_n], (uint64_t)(idx + 1));
                if (!rl) break;
                pos += (uint32_t)rl;
            }
            idx++;
            lfd->offset = (uint64_t)idx;
        }
        return (int)pos;
    }

    // find a /task component, so the directory itself can be listed even when
    // its <tid> child does not resolve as a complete leaf path.
    const char* tpos = nullptr;
    for (const char* q = pp; *q; q++) {
        if (ls_starts(q, "/task") && (q[5] == 0 || q[5] == '/')) tpos = q;
    }
    if (tpos && (tpos[5] == 0 || (tpos[5] == '/' && tpos[6] == 0))) {
        PathBuf base;
        if (!base.ok()) return 0;
        int bl = (int)(tpos - pp);
        if (bl <= 0 || bl >= base.cap) return 0;
        memcpy(base, pp, (size_t)bl); base[bl] = 0;
        ProcRef ref;
        if (!proc_resolve(base, LinuxSyscall::Current(), &ref)) return 0;
        uint32_t tids[LINUX_MAX_PROCS];
        int nt = 0;
        if (ref.kernel) {
            tids[nt++] = ref.top_pid;
        } else if (ref.lp) {
            uint32_t gl = proc_group_lpid(ref.lp);
            for (int i = 0; i < LINUX_MAX_PROCS && nt < LINUX_MAX_PROCS; i++) {
                LinuxProcess* q = LinuxSyscall::GetProcess(i);
                if (!q || !q->active || q->exited || !q->task) continue;
                if (proc_group_lpid(q) != gl) continue;
                tids[nt++] = q->pid;
            }
        }
        int idx = (int)lfd->offset;
        uint32_t pos = 0;
        while (idx < nt && pos + 280 < count) {
            char nb[16]; int v = (int)tids[idx], n = 0; char t[16];
            if (v == 0) t[n++] = '0';
            while (v > 0) { t[n++] = (char)('0' + v % 10); v /= 10; }
            int k = 0; while (n > 0) nb[k++] = t[--n]; nb[k] = 0;
            int rl = proc_put_dirent(buf, pos, count, nb, 4, (uint64_t)tids[idx], (uint64_t)(idx + 1));
            if (!rl) break;
            pos += (uint32_t)rl;
            idx++; lfd->offset = (uint64_t)idx;
        }
        return (int)pos;
    }

    ProcRef ref;
    if (!proc_resolve(pp, LinuxSyscall::Current(), &ref)) return 0;
    if (ref.leaf && (ls_seq(ref.leaf, "fd") || ls_seq(ref.leaf, "fdinfo"))) {
        // one dirent per open fd, named by its number, like linux.
        if (ref.kernel || !ref.lp || !ref.lp->fds) return 0;
        int idx = (int)lfd->offset;
        uint32_t pos = 0;
        for (int fdn = idx; fdn < LINUX_MAX_FDS && pos + 280 < count; fdn++) {
            if (!ref.lp->fds[fdn].open) { lfd->offset = (uint64_t)(fdn + 1); continue; }
            char nb[12]; int v = fdn, n = 0; char t[12];
            if (v == 0) t[n++] = '0';
            while (v > 0) { t[n++] = (char)('0' + v % 10); v /= 10; }
            int k = 0; while (n > 0) nb[k++] = t[--n]; nb[k] = 0;
            int rl = proc_put_dirent(buf, pos, count, nb, 10,
                                     (uint64_t)((ref.shown_pid << 8) | (uint32_t)fdn),
                                     (uint64_t)(fdn + 1));
            if (!rl) break;
            pos += (uint32_t)rl;
            lfd->offset = (uint64_t)(fdn + 1);
        }
        return (int)pos;
    }
    if (!ref.leaf || ref.leaf[0]) return 0;   // a leaf file, not a directory

    int nfiles = (int)(sizeof(k_proc_leaf_files) / sizeof(k_proc_leaf_files[0]));
    int idx = (int)lfd->offset;
    uint32_t pos = 0;
    while (idx < nfiles && pos + 280 < count) {
        int rl = proc_put_dirent(buf, pos, count, k_proc_leaf_files[idx],
                                 k_proc_leaf_types[idx],
                                 (uint64_t)((ref.shown_pid << 8) | (uint32_t)idx),
                                 (uint64_t)(idx + 1));
        if (!rl) break;
        pos += (uint32_t)rl;
        idx++; lfd->offset = (uint64_t)idx;
    }
    return (int)pos;
}

// ring-3 /etc union directory listing: when the data volume serves /etc,
// a /system/etc directory lists its generated children first, then the data
// volume's /etc children whose names are not already present (system wins).
namespace {
int gd_etc_union_path(const char* syspath, char* datapath, int dcap) {
    if (!syspath || dcap <= 0) return 0;
    if (MountTable::IsKuronoMountAt("/etc") &&
        (ls_seq(syspath, "/system/etc") || ls_starts(syspath, "/system/etc/"))) {
        ls_scpy(datapath, "/etc", dcap);
        ls_cat(datapath, syspath + 11, dcap);
        return 1;
    }
    if (MountTable::IsKuronoMountAt("/var")) {
        if (ls_seq(syspath, "/system/var") || ls_starts(syspath, "/system/var/")) {
            const char* suf = syspath + 11;
            // /var/run and /var/lock stay RAM (they point at /run)
            if (ls_seq(suf, "/run") || ls_starts(suf, "/run/") ||
                ls_seq(suf, "/lock") || ls_starts(suf, "/lock/")) return 0;
            ls_scpy(datapath, "/var", dcap);
            ls_cat(datapath, suf, dcap);
            return 1;
        }
        if (ls_seq(syspath, "/system/log") || ls_starts(syspath, "/system/log/")) {
            ls_scpy(datapath, "/var/log", dcap);
            ls_cat(datapath, syspath + 11, dcap);
            return 1;
        }
        if (ls_seq(syspath, "/system/tmp") || ls_starts(syspath, "/system/tmp/")) {
            ls_scpy(datapath, "/var/tmp", dcap);
            ls_cat(datapath, syspath + 11, dcap);
            return 1;
        }
    }
    return 0;
}
int gd_list_all(const char* path, KVFSEntry** out_arr, int* out_n,
                uint64_t* di, uint64_t* pi) {
    if (out_arr) *out_arr = nullptr;
    if (out_n) *out_n = 0;
    int cap = 64;
    KVFSEntry* arr = (KVFSEntry*)KernelHeap::Alloc(sizeof(KVFSEntry) * (size_t)cap);
    if (!arr) return KVFS_ERR_NO_MEM;
    int total = 0, start = 0;
    for (;;) {
        if (total >= cap) {
            if (cap >= KVFS_DIR_LIMIT) break;
            int ncap = cap * 2;
            KVFSEntry* na = (KVFSEntry*)KernelHeap::Alloc(sizeof(KVFSEntry) * (size_t)ncap);
            if (!na) { KernelHeap::Free(arr); return KVFS_ERR_NO_MEM; }
            memcpy(na, arr, sizeof(KVFSEntry) * (size_t)total);
            KernelHeap::Free(arr);
            arr = na; cap = ncap;
        }
        int req = cap - total; if (req > 32) req = 32;
        int next = start;
        int got = KVFS::ListNode(path, start, arr + total, req, &next,
                                 total == 0 ? di : nullptr, total == 0 ? pi : nullptr);
        if (got < 0) { KernelHeap::Free(arr); return got; }
        total += got;
        if (got == 0 || got < req) break;
        if (next <= start) break;
        start = next;
    }
    if (out_arr) *out_arr = arr; else KernelHeap::Free(arr);
    if (out_n) *out_n = total;
    return 0;
}
int32_t gd_etc_union(LinuxProcess* p, int fd, const char* syspath, const char* datapath,
                     uintptr_t dirp, uint64_t count) {
    uint64_t di = 0, pi = 0;
    KVFSEntry* sysarr = nullptr; int sysn = 0;
    int er = gd_list_all(syspath, &sysarr, &sysn, &di, &pi);
    if (er < 0) return -20;   // -ENOTDIR / gone, as the plain KVFS listing answers
    KVFSEntry* datarr = nullptr; int datan = 0;
    if (gd_list_all(datapath, &datarr, &datan, nullptr, nullptr) < 0) {
        datan = 0; datarr = nullptr;
    }
    bool filter_var_root = ls_seq(datapath, "/var") || ls_seq(datapath, "/var/");
    int dn = 0;
    for (int i = 0; i < datan; i++) {
        const char* nm = datarr[i].name;
        if ((nm[0] == '.' && nm[1] == 0) ||
            (nm[0] == '.' && nm[1] == '.' && nm[2] == 0)) continue;
        if (filter_var_root && (ls_seq(nm, "run") || ls_seq(nm, "lock"))) continue;
        bool dup = false;
        for (int j = 0; j < sysn; j++) if (ls_seq(nm, sysarr[j].name)) { dup = true; break; }
        if (!dup) {
            if (dn != i) datarr[dn] = datarr[i];
            dn++;
        }
    }
    datan = dn;
    LinuxFd* lfd = &p->fds[fd];
    // the cursor: ".", "..", then the place of the last entry in the one folder, from
    // SECOND on in the other. entries deleted in between do not move it
    int idx = (int)lfd->offset;
    const int dots = g_getdents_nodots ? 0 : 2;
    const int SECOND = 0x40000000;
    int at = 0;
    const int total = sysn + datan;
    if (idx < SECOND) while (at < sysn && (int)sysarr[at].place + dots <= idx) at++;
    else for (at = sysn; at < total && (int)datarr[at - sysn].place + SECOND <= idx; ) at++;
    uint8_t kbuf[2048]; uint32_t kpos = 0;
    for (;;) {
        LinuxDirent64 tde;
        memset(&tde, 0, sizeof(tde));
        uint16_t reclen;
        if (idx < dots) {
            int k = idx;
            tde.d_ino = (uint64_t)((k == 1) ? pi : di);
            tde.d_type = 4;
            tde.d_name[0] = '.';
            tde.d_name[1] = (k == 1) ? '.' : 0;
            tde.d_name[2] = 0;
            reclen = (uint16_t)((19 + (k + 1) + 1 + 7) & ~7);
            tde.d_off = (uint64_t)(k + 1);
        } else {
            const int child = at;
            if (child >= total) break;
            const KVFSEntry* en = child < sysn ? &sysarr[child] : &datarr[child - sysn];
            tde.d_ino = en->ino;
            tde.d_type = (en->type == KVFS_DIR || en->type == KVFS_MOUNTPOINT) ? 4 :
                         en->type == KVFS_SYMLINK ? 10 : en->type == KVFS_DEVICE ? 2 :
                         en->type == KVFS_PIPE ? 1 : 8;
            int nl = ls_slen(en->name); if (nl > 255) nl = 255;
            memcpy(tde.d_name, en->name, nl);
            tde.d_name[nl] = 0;
            reclen = (uint16_t)((19 + nl + 1 + 7) & ~7);
            tde.d_off = (uint64_t)(child < sysn ? (int)en->place + dots : (int)en->place + SECOND);
        }
        tde.d_reclen = reclen;
        if (kpos + reclen > sizeof(kbuf) || (uint64_t)kpos + reclen > count) break;
        memcpy(kbuf + kpos, &tde, reclen);
        kpos += reclen;
        if (idx < dots) idx++;
        else { idx = (int)tde.d_off; at++; }
        lfd->offset = (uint64_t)idx;
    }
    if (sysarr) KernelHeap::Free(sysarr);
    if (datarr) KernelHeap::Free(datarr);
    if (kpos) {
        MmUserScope _um(p->task ? p->task->address_space : 0ull);
        if (!user_put((void*)dirp, kbuf, kpos)) return -14;
    }
    return (int32_t)kpos;
}
}  // namespace

int32_t LinuxSyscall::sys_getdents64(int fd, uintptr_t dirp, uint64_t count) {
    LinuxProcess* p = Current();
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return -9;

    // the dirent stream is written straight into the caller's buffer, so a
    // kernel address here would have the kernel write its own memory on the
    // process's behalf. the synthesized /proc tree made this path much larger.
    //
    if (!UAccess::OutOk(dirp, count)) return -14;   // -EFAULT
    if (!user_dst_writable(p->task, p, dirp, count)) return -14;   // read-only / unmapped
    // a KVFS dir fd whose path is under a mounted volume: the listing
    // comes from the forwarded KVFS::ListNode.  Detect it before the kls guard so
    // the elided path takes kls and the statements below are safe.
    PathBuf gdpath;
    if (!gdpath.ok()) return -12;
    bool gd_mountdir = false;
    if (p->fds[fd].type == LFD_KVFS && MountTable::Any()) {
        if (fs_fd_path_locked(p, fd, gdpath, KVFS_MAX_PATH) && gdpath[0]) {
            PathBuf gdrest;
            if (!gdrest.ok()) return -12;
            uint32_t gddev = 0; uint8_t gdfl = 0;
            if (MountTable::RestOf(gdpath, gdrest, KVFS_MAX_PATH, &gddev, &gdfl))
                gd_mountdir = true;
        }
    }
    // the gate saw a kvfs or ext4 directory fd. if the slot changed type since, the generators
    // below still need the serializer. this is taken before the mm scope, since kls is never
    // taken under mm.
    FsKlsGuard gkg(elided_here() && ((p->fds[fd].type != LFD_KVFS &&
                  !(p->fds[fd].type == LFD_EXT4 && ls_ext4meta_on())) || gd_mountdir));
    if (p->fds[fd].type == LFD_KVFS && gdpath[0]) {
        PathBuf etcdp;
        if (!etcdp.ok()) return -12;
        if (gd_etc_union_path(gdpath, etcdp, KVFS_MAX_PATH))
            return gd_etc_union(p, fd, gdpath, etcdp, dirp, count);
    }
    // an elided ext4 directory listing. the walk is the validated lock-free ListDirFast, and kls is
    // taken only when it answers busy. the dirents are formatted in a kernel bounce and copied out
    // with no lock held. this runs before the function-wide mm scope, because the busy fallback takes
    // kls, and kls must never be taken under mm (lockchk order).
    if (p->fds[fd].type == LFD_EXT4 && elided_here() && ls_ext4meta_on()) {
        LinuxFd* lfd = &p->fds[fd];
        PathBuf dpath;
        if (!dpath.ok() || !fs_fd_path_locked(p, fd, dpath, KVFS_MAX_PATH) || !dpath[0]) return -9;
        // pages the listing through the caller's buffer. the entry array is sized to the bounce (the
        // smallest dirent is 24 bytes), and ListDir starts at the cursor. entries are packed until the
        // buffer is full. a long name can leave the tail of the array unused, and the cursor only
        // advances over what was packed, so nothing is lost.
        uint32_t cap = (uint32_t)(count < 8192 ? count : 8192);
        if (cap < 24) return 0;
        int emax = (int)(cap / 24);
        Ext4DirInfo* ents = (Ext4DirInfo*)KernelHeap::Alloc(sizeof(Ext4DirInfo) * (size_t)emax);
        uint8_t* kbuf = (uint8_t*)KernelHeap::Alloc(cap);
        if (!ents || !kbuf) {
            if (ents) KernelHeap::Free(ents);
            if (kbuf) KernelHeap::Free(kbuf);
            return -12;
        }
        int n;
        {
            FsKlsGuard ekg;
            n = Ext4::ListDirFast(dpath, ents, emax, EXT4_LIST_AT | (uint32_t)lfd->offset);
            if (n == -2) {
                ekg.take();
                n = Ext4::IsMounted() ? Ext4::ListDir(dpath, ents, emax, EXT4_LIST_AT | (uint32_t)lfd->offset) : -1;
            }
        }
        uint32_t kpos = 0;
        for (int i = 0; i < n; i++) {
            int nl = ls_slen(ents[i].name);
            uint16_t reclen = (uint16_t)((19 + nl + 1 + 7) & ~7);
            if (kpos + reclen > cap || kpos + reclen > count) break;
            LinuxDirent64* de = (LinuxDirent64*)(kbuf + kpos);
            de->d_ino = ents[i].inode;
            de->d_type = ents[i].file_type;
            memcpy(de->d_name, ents[i].name, nl);
            de->d_name[nl] = 0;
            de->d_reclen = reclen;
            lfd->offset = ents[i].place;
            de->d_off = lfd->offset;
            kpos += reclen;
        }
        bool put = true;
        if (kpos) { MmUserScope _um2(p->task ? p->task->address_space : 0ull); put = user_put((void*)dirp, kbuf, kpos); }
        KernelHeap::Free(ents);
        KernelHeap::Free(kbuf);
        return put ? (int32_t)kpos : -14;
    }

    // race 9: every dirent path below writes the caller's buffer directly
    // (demand-zero pages must fault in, so no UAccess page_ok); hold mm for the
    // whole listing so an elided munmap cannot remove it.
    MmUserScope _um(p->task ? p->task->address_space : 0ull);
    // looked at again under the lock: it was checked before, and another thread may have unmapped it
    if (!user_dst_writable(p->task, p, (uint64_t)dirp, count)) return -14;

    LinuxFd* lfd = &p->fds[fd];
    uint8_t* buf = (uint8_t*)dirp;
    uint32_t pos = 0;

    // elided kvfs directory listing: ListNode copies the entries out under
    // g_vfs_lock, the dirents are formatted in a kernel bounce, and only then is
    // the user buffer written (no lock held). a short read is legal; the cursor
    // counts "." and ".." first, then child indexes.
    if (lfd->type == LFD_KVFS && (elided_here() || gd_mountdir)) {
        // snapshot the recorded path under the fd lock: a CLONE_FILES sibling can
        // close+reopen this fd number and rewrite the inline array. (rev-b)
        PathBuf dpath;
        if (!dpath.ok() || !fs_fd_path_locked(p, fd, dpath, KVFS_MAX_PATH) || !dpath[0]) return -9;
        uint8_t kbuf[2048];
        uint32_t kpos = 0;
        int idx = (int)lfd->offset;
        const int dots = g_getdents_nodots ? 0 : 2;
        const int MAXE = 16;
        KVFSEntry ent[MAXE];
        int start = idx - dots; if (start < 0) start = 0;
        int next = start;
        uint64_t di = 0, pi = 0;
        // the cursor behind an entry is its place, not a count: entries deleted since the
        // last call must not move it
        int cnt = KVFS::ListNode(dpath, start, ent, MAXE, &next, &di, &pi);
        (void)next;
        if (cnt < 0) return -20;   // -ENOTDIR / gone
        int e = 0;
        while (kpos + 280 < count && kpos + 280 < sizeof(kbuf)) {
            LinuxDirent64* de = (LinuxDirent64*)(kbuf + kpos);
            uint16_t reclen;
            if (idx < dots) {
                int k = idx;
                de->d_ino = (k == 1) ? pi : di;
                de->d_type = 4;
                de->d_name[0] = '.'; de->d_name[1] = (k == 1) ? '.' : 0; de->d_name[2] = 0;
                reclen = (uint16_t)(19 + (k + 1) + 1 + 7) & ~7;
                de->d_off = (uint64_t)(k + 1);
            } else {
                if (e >= cnt) break;
                KVFSEntry& en = ent[e++];
                de->d_ino = en.ino;
                de->d_type = (en.type == KVFS_DIR || en.type == KVFS_MOUNTPOINT) ? 4 :
                             en.type == KVFS_SYMLINK ? 10 : en.type == KVFS_DEVICE ? 2 :
                             en.type == KVFS_PIPE ? 1 : 8;
                int nl = ls_slen(en.name); if (nl > 255) nl = 255;
                memcpy(de->d_name, en.name, nl); de->d_name[nl] = 0;
                reclen = (uint16_t)(19 + nl + 1 + 7) & ~7;
                idx = (int)en.place + dots - 1;
                de->d_off = (uint64_t)(idx + 1);
            }
            de->d_reclen = reclen;
            kpos += reclen;
            idx++;
            lfd->offset = (uint64_t)idx;
        }
        // plain copy, not UAccess::CopyToUser: the dirent buffer is often a
        // fresh malloc page (demand-zero, no PTE yet) and CopyToUser would
        // answer EFAULT where the old in-lock direct write faulted it in. no
        // lock is held here, so letting the fault resolve is safe.
        if (kpos) {
            MmUserScope _um2(p->task ? p->task->address_space : 0ull);
            if (!user_put((void*)dirp, kbuf, kpos)) return -14;
        }
        return (int32_t)kpos;
    }

    if (lfd->type == LFD_PROC) {
        return (int32_t)proc_getdents_lfd(lfd, buf, count);
    }
    if (lfd->type == LFD_KVFS) {
        KVFSNode* node = KVFS::Resolve(fd_path(lfd));
        if (!node || !node->is_dir()) return -20;

        // a debug probe for a fontconfig run that finds no fonts. it logs each directory listing a
        // firefox thread requests, with the path and child_count. if /system/fonts shows child_count
        // 0, the extracted fonts are not linked as children (a kvfs bug). if it is above 0, the
        // listing works and the problem is further down, in parsing or the cache.
        if (false && p->pid >= 100 && lfd->offset == 0) {  // [gdents] gated off - fonts confirmed
            SerialLogger::Log("[gdents] "); SerialLogger::Log(fd_path(lfd));
            SerialLogger::Log(" n="); SerialLogger::LogDec(node->child_count);
            SerialLogger::Log("\r\n");
        }

        // "." and ".." come first like on linux (stream offsets 0 and 1, the
        // children follow at 2..). they were missing: ls -a showed neither,
        // and code that skips the first two entries lost two real files
        //
        const int dots = g_getdents_nodots ? 0 : 2;
        while ((int)lfd->offset < dots && pos + 280 < count) {
            int k = (int)lfd->offset;
            LinuxDirent64* de = (LinuxDirent64*)(buf + pos);
            KVFSNode* dn = (k == 1 && node->parent) ? node->parent : node;
            de->d_ino = (uint64_t)(uintptr_t)dn;
            de->d_type = 4;
            de->d_name[0] = '.';
            de->d_name[1] = k == 1 ? '.' : 0;
            de->d_name[2] = 0;
            uint16_t reclen = (uint16_t)(19 + (k + 1) + 1 + 7) & ~7;
            de->d_reclen = reclen;
            de->d_off = (uint64_t)(k + 1);
            pos += reclen;
            lfd->offset = (uint64_t)(k + 1);
        }
        int start = (int)lfd->offset - dots;
        if (start < 0) start = 0;
        const uint64_t DEV_NODES = 0x40000000u;   // the block nodes of /dev come behind any child
        int i = lfd->offset >= DEV_NODES ? node->child_count : node->after((uint32_t)start);
        for (; i < node->child_count && pos + 280 < count; i++) {
            KVFSNode* child = node->children[i];
            if (!child) continue;

            LinuxDirent64* de = (LinuxDirent64*)(buf + pos);
            de->d_ino = (uint64_t)(uintptr_t)(child->link_to ? child->link_to : child);
            // the real node type: devices and symlinks listed as DT_REG made recursive
            // searches (ripgrep, grep -r) open /dev/tty, /dev/kshell, /dev/urandom as
            // plain files and block or read forever.
            de->d_type = child->is_dir() ? 4 : child->type == KVFS_SYMLINK ? 10 :
                         child->type == KVFS_DEVICE ? 2 : child->type == KVFS_PIPE ? 1 : 8;
            int nl = ls_slen(child->name);
            memcpy(de->d_name, child->name, nl);
            de->d_name[nl] = 0;
            uint16_t reclen = (uint16_t)(19 + nl + 1 + 7) & ~7;  // align 8
            de->d_reclen = reclen;
            lfd->offset = (uint64_t)child->order + dots;
            de->d_off = lfd->offset;
            pos += reclen;
        }

        // /dev also lists the block nodes (sda, sda1, nvme0n1p2). they have
        // no kvfs node, and tools like testdisk find disks by globbing
        // /dev/sd[a-z], so without this they report "no disk detected".
        // offsets continue past the kvfs children.
        // glob() opens "/dev/" with the trailing slash, so accept both
        if ((ls_seq(fd_path(lfd), "/system/dev") || ls_seq(fd_path(lfd), "/dev") ||
             ls_seq(fd_path(lfd), "/system/dev/") || ls_seq(fd_path(lfd), "/dev/")) &&
            i >= node->child_count) {
            const int base = (int)DEV_NODES;
            if (lfd->offset < DEV_NODES) lfd->offset = DEV_NODES;
            int nd = BlockDev::Count();
            int np = Installer::GetPartitionCount();
            for (int j = (int)lfd->offset - base; j < nd + np && pos + 280 < count; j++) {
                const char* nm = nullptr;
                if (j < nd) {
                    BlockDevice* bd = BlockDev::Get(j);
                    if (bd) nm = bd->name;
                } else {
                    InstallerPartitionInfo* pi = Installer::GetPartition(j - nd);
                    if (pi && pi->present) nm = pi->name;
                }
                lfd->offset = (uint64_t)(base + j + 1);
                if (!nm || !nm[0]) continue;
                LinuxDirent64* de = (LinuxDirent64*)(buf + pos);
                de->d_ino = (uint64_t)(1000 + j);
                de->d_type = 6;                         // DT_BLK
                int nl = ls_slen(nm);
                memcpy(de->d_name, nm, nl);
                de->d_name[nl] = 0;
                uint16_t reclen = (uint16_t)(19 + nl + 1 + 7) & ~7;
                de->d_reclen = reclen;
                de->d_off = (uint64_t)(base + j + 1);
                pos += reclen;
            }
        }
    } else if (lfd->type == LFD_EXT4 && Ext4::IsMounted()) {
        // paged from lfd->offset, like the elided branch: a fixed 32-entry listing from 0
        // emitted nothing once the cursor passed 32, so this fallback (kls, or
        // kurono.kls.ext4meta=global) truncated an ext4 directory at 32 entries too.
        uint32_t room = (uint32_t)(count < 8192 ? count : 8192);
        int emax = (int)(room / 24);   // 24 = smallest dirent
        if (room < 24) return 0;
        Ext4DirInfo* entries = (Ext4DirInfo*)KernelHeap::Alloc(sizeof(Ext4DirInfo) * (size_t)emax);
        if (!entries) return -12;
        int n = Ext4::ListDir(fd_path(lfd), entries, emax, EXT4_LIST_AT | (uint32_t)lfd->offset);
        for (int i = 0; n > 0 && i < n; i++) {
            int nl = ls_slen(entries[i].name);
            uint16_t reclen = (uint16_t)((19 + nl + 1 + 7) & ~7);
            if ((uint64_t)pos + reclen > count) break;
            LinuxDirent64* de = (LinuxDirent64*)(buf + pos);
            de->d_ino = entries[i].inode;
            de->d_type = entries[i].file_type;
            memcpy(de->d_name, entries[i].name, nl);
            de->d_name[nl] = 0;
            de->d_reclen = reclen;
            lfd->offset = entries[i].place;
            de->d_off = lfd->offset;
            pos += reclen;
        }
        KernelHeap::Free(entries);
    }

    return (int32_t)pos;
}

int32_t LinuxSyscall::sys_clock_gettime(uint32_t clk_id, uintptr_t tp) {
    // counts firefox clock_gettime syscalls. with the userspace vdso clock working, this should
    // stay near zero, since only the cputime clock fallbacks reach the kernel. CLOCK_MONOTONIC and
    // CLOCK_REALTIME are served in userspace with no syscall. the count shows as clk= in [ffcount].
    if (ff_is_firefox(Scheduler::GetCurrentProcess())) g_ff_clock_syscalls++;
    // x86_64 struct timespec is { long tv_sec; long tv_nsec; }. both fields are 8 bytes, so it is
    // 16 bytes. writing a 32-bit pair fills only 8 bytes of the user buffer on the x64 path.
    struct timespec64 { int64_t tv_sec; int64_t tv_nsec; };
    if (!tp) return -14;        // -EFAULT
    // validate that the 16-byte timespec is mapped in the caller's address space before the write. a
    // torn or wild tp could panic the kernel. one page walk suffices because both fields share a
    // for an aligned tp; check the next page too when unaligned.
    Process* task = Scheduler::GetCurrentProcess();
    if (!task || !task->is_user()) return -14;
    // UACCESS-MIGRATED. The old check validated only that the pages were MAPPED,
    // which a kernel address trivially satisfies - so passing a kernel pointer
    // here made the kernel write 16 bytes into its own memory. RangeOk adds the
    // range check (user half, no wrap) that actually closes the boundary, and
    // still validates mapping + writability.
    if (!UAccess::RangeOk(tp, sizeof(timespec64), /*need_write=*/true))
        return -14;
    // another thread may unmap it before the write: a checked copy at the end, not a raw one
    timespec64 kts, *ts = &kts;

    // CLOCK_REALTIME and CLOCK_REALTIME_COARSE must use the same clock as the vdso: TSC-based
    // milliseconds, not the PIT tick counter. otherwise the two drift, and deadlines computed in
    // userspace expire late.
    if (clk_id == 0 || clk_id == 5) {
        uint64_t rms = TimeManager::RealtimeBaseSeconds() * 1000ull + Timer::GetRealMs64();
        ts->tv_sec  = (int64_t)(rms / 1000ull);
        ts->tv_nsec = (int64_t)((rms % 1000ull) * 1000000ull);
        return UAccess::CopyToUser(tp, &kts, sizeof(kts)) == 0 ? 0 : -14;
    }

    // CLOCK_MONOTONIC, MONOTONIC_RAW and BOOTTIME return ns from the TSC uptime clock, so there
    // is no 49.7-day wrap and no dependence on tick delivery. a floor stops MONOTONIC from stepping
    // backward when the clock source changes at boot.
    static uint64_t mono_floor_ms = 0;
    uint64_t ms = Timer::GetRealMs64();
    // an atomic maximum: this call runs on every cpu at once
    uint64_t fl = __atomic_load_n(&mono_floor_ms, __ATOMIC_RELAXED);
    while (ms > fl && !__atomic_compare_exchange_n(&mono_floor_ms, &fl, ms, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (ms < fl) ms = fl;
    ts->tv_sec  = (int64_t)(ms / 1000ull);
    ts->tv_nsec = (int64_t)((ms % 1000ull) * 1000000ull);
    return UAccess::CopyToUser(tp, &kts, sizeof(kts)) == 0 ? 0 : -14;
}

int32_t LinuxSyscall::sys_set_thread_area(uintptr_t u_info) {
    (void)u_info;
    // tls setup is simplified here. it reports success without doing the full work.
    return 0;
}

//  console output capture - read syscall output back into the shell

bool LinuxSyscall::StdinReadable() {
    if (Kpty::Active()) return Kpty::SlaveReadable();
    return stdin_head != stdin_tail;
}

// raise a signal on every thread-group leader of a process group, used by the tty line
// discipline for ^C, ^\, resize and hangup. lseek on kvfs fds, access, fstat of
// constant fd types, fsync and statfs run without kls; stat, readlink and getdents wait.
static int g_kls_fs_flag = -1;    // -1 unknown, 1 kurono.kls.fs=global
static int g_kls_fs2_flag = -1;   // -1 unknown, 1 kurono.kls.fs2=global
static int g_kls_ext4_flag = -1;  // -1 unknown, 1 kurono.kls.ext4=global
// step 1 (ext4): lseek + fstat-by-fd only. the ext4 fd-table lock (5b) and the
// kernel-buffer bounce stay even with the flag (correctness, design section 5).
static bool fs_ext4_elide() {
    if (g_kls_ext4_flag < 0) g_kls_ext4_flag = ls_boot_flag("kurono.kls.ext4=global") ? 1 : 0;
    return g_kls_ext4_flag == 0;
}
// read and pread of an ext4 fd run without kls. the driver snapshots the inode under g_ext4_lock,
// reads the data with no lock held through its own bounce pool, and checks the gen again
// (Ext4::ReadFd, Ext4::PReadFd). writes stay under kls. kurono.kls.ext4rd=global reverts this, and so
// do kurono.kls.ext4=global, kurono.kls.fs=global and kurono.kls=global.
bool ls_ext4rd_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.ext4rd=global") &&
                    !ls_boot_flag("kurono.kls.ext4=global") && !ls_boot_flag("kurono.kls.fs=global")) ? 1 : 0;
    return v == 1;
}
// write and pwrite64 of an ext4 fd run without kls, under the metadata writer token. Ext4::WriteFd
// writes the data and the block map with no spinlock held, then publishes once from 5b to 6b with the
// gen bump. kurono.kls.ext4wr=global reverts this, and so do kurono.kls.ext4=global,
// kurono.kls.fs=global and kurono.kls=global.
bool ls_ext4wr_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.ext4wr=global") &&
                    !ls_boot_flag("kurono.kls.ext4=global") && !ls_boot_flag("kurono.kls.fs=global")) ? 1 : 0;
    return v == 1;
}
// open(O_RDONLY), stat, lstat, newfstatat, access and getdents64 on ext4 paths and fds run
// without kls, as validated lock-free walks (Ext4::StatPathFast, ListDirFast, OpenFast).
// kurono.kls.ext4meta=global reverts this, and so do kurono.kls.ext4=global,
// kurono.kls.fs=global and kurono.kls=global.
bool ls_ext4meta_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.ext4meta=global") &&
                    !ls_boot_flag("kurono.kls.ext4=global") && !ls_boot_flag("kurono.kls.fs=global")) ? 1 : 0;
    return v == 1;
}
// read, write and their vectored forms on a kvfs file run without kls. reads bounce into kernel
// memory and copy out under the caller's stripe; writes take g_vfs_lock only for node access.
// device nodes and writes needing approval keep kls. reverted by kurono.kls.kvfsio=global,
// kurono.kls.fs=global or kurono.kls=global.
bool ls_kvfsio_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.kvfsio=global") &&
                    !ls_boot_flag("kurono.kls.fs=global")) ? 1 : 0;
    return v == 1;
}
// a read-only open of a kvfs path answers without kls. StatInfo, Open and AllocFd each take their
// own lock, none nested. device paths, writes and creates still take kls. reverted by
// kurono.kls.kvfsopen=global, kurono.kls.fs=global or kurono.kls=global.
bool ls_kvfsopen_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.kvfsopen=global") &&
                    !ls_boot_flag("kurono.kls.fs=global")) ? 1 : 0;
    return v == 1;
}
// close of a kvfs or state-free fd runs without kls. an ext4 close also runs off kls now; its
// release takes ext4's locks and reaps an unlinked inode outside the fd lock. a sibling reopen
// is caught by the slot generation check. pty keeps kls. reverted by kurono.kls.ext4close=global,
// kurono.kls.close2=global, kurono.kls.close=global, kurono.kls.fs=global or kurono.kls=global.
bool ls_close2_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.close2=global") &&
                    !ls_boot_flag("kurono.kls.close=global") &&
                    !ls_boot_flag("kurono.kls.fs=global")) ? 1 : 0;
    return v == 1;
}
// the ext4 close has its own, narrower revert, so it can be A/B tested apart from the kvfs and
// state-free close. that keeps the risk of the ext4 path isolated.
static bool ls_ext4close_on() {
    static int v = -1;
    if (v < 0) v = (!ls_kls_global() && !ls_boot_flag("kurono.kls.ext4close=global")) ? 1 : 0;
    return v == 1;
}
bool ls_close2_type(int ty) {
    switch (ty) {
        case LFD_KVFS: case LFD_CONSOLE: case LFD_DEVNULL: case LFD_DEVURANDOM:
        case LFD_PROC: case LFD_URING: case LFD_LANDLOCK: case LFD_FANOTIFY:
        case LFD_SIGNALFD:
            return true;
        case LFD_EXT4:
            return ls_ext4close_on();
        default:
            return false;
    }
}
// msync held kls for the whole write-back and journal commit: 3 s on a busy disk, every other
// program waiting. kurono.kls.sync=global reverts.
static bool ls_sync_elide_on() {
    static int v = -1;
    if (v < 0) v = ls_boot_flag("kurono.kls.sync=global") ? 0 : 1;
    return v == 1;
}
bool ls_fs_kls_elide(const InterruptFrame* frame) {
    if (!frame || ls_kls_global()) return false;
    if (g_kls_fs_flag < 0) g_kls_fs_flag = ls_boot_flag("kurono.kls.fs=global") ? 1 : 0;
    if (g_kls_fs_flag) return false;
    LinuxProcess* p = LinuxSyscall::Current();
    if (!p) return false;
    // kvfs metadata and dirents are copied out under g_vfs_lock. its own revert flag turns
    // that off, and the area-wide kurono.kls.fs=global also disables it.
    if (g_kls_fs2_flag < 0) g_kls_fs2_flag = ls_boot_flag("kurono.kls.fs2=global") ? 1 : 0;
    if (!g_kls_fs2_flag) {
        switch (frame->rax) {
            case 4: case 6: {   // stat/lstat: a kvfs path, or (ext4 mounted) an ext4 path via the validated walk
                if (Ext4::IsMounted() && !ls_ext4meta_on()) break;
                char pb[256];
                if (fs_path_copy_ok(frame->rdi, pb, (int)sizeof(pb))) return true;
                break;
            }
            case 5:             // fstat of a kvfs fd (incl. directory fds)
                if (fs_fd_type_locked(p, (int)frame->rdi) == LFD_KVFS) return true;
                break;
            case 262: {         // newfstatat: fstat spelling or a kvfs path
                if (frame->r10 & 0x1000) {   // AT_EMPTY_PATH
                    const char* path = (const char*)frame->rsi;
                    if (path) {
                        char c = 1;
                        if (UAccess::CopyFromUser(&c, (uint64_t)path, 1) != 0 || c != 0) break;
                    }
                    if (fs_fd_type_locked(p, (int)frame->rdi) == LFD_KVFS) return true;
                } else {
                    if (Ext4::IsMounted() && !ls_ext4meta_on()) break;
                    char pb[256];
                    if (fs_path_copy_ok(frame->rsi, pb, (int)sizeof(pb))) return true;
                }
                break;
            }
            case 217: {         // getdents64 on a kvfs directory fd (not /dev), or an ext4 dir fd
                int fd = (int)frame->rdi;
                if (fs_fd_type_locked(p, fd) == LFD_EXT4) { if (ls_ext4meta_on()) return true; break; }
                if (fs_fd_type_locked(p, fd) != LFD_KVFS) break;
                char pb[256];
                if (!fs_fd_path_locked(p, fd, pb, (int)sizeof(pb))) break;
                if (!fs_elide_path_excluded(pb)) return true;
                break;
            }
            default: break;
        }
    }
    // namespace changes and creating opens of ext4-only absolute paths. the gate only pre-filters
    // (absolute, not in KVFS). the body decides again on its own copy of the path, and takes kls
    // late for anything KVFS or a device might own.
    if (Ext4::IsMounted() && ls_ext4ns_on()) {
        char pb[256], pc[256], par[256];
        switch (frame->rax) {
            case 2: case 257: {   // open / openat(AT_FDCWD) with O_CREAT or O_TRUNC
                uint64_t fl, up;
                if (frame->rax == 2) { up = frame->rdi; fl = frame->rsi; }
                else { if ((int)frame->rdi != -100) break; up = frame->rsi; fl = frame->rdx; }
                if (!(fl & (L_O_CREAT | L_O_TRUNC))) break;
                if (!fs_path_copy_ok(up, pb, (int)sizeof(pb)) || pb[0] != '/') break;
                if (KVFS::Exists(pb)) break;
                if (fl & L_O_CREAT) { ns_parent_of(pb, par, sizeof(par)); if (KVFS::Exists(par)) break; }
                return true;
            }
            case 83: case 258: {  // mkdir / mkdirat
                if (!fs_path_copy_ok(frame->rax == 83 ? frame->rdi : frame->rsi, pb, (int)sizeof(pb)) || pb[0] != '/') break;
                ns_parent_of(pb, par, sizeof(par));
                if (!KVFS::Exists(pb) && !KVFS::Exists(par)) return true;
                break;
            }
            case 84: case 87: case 263: {   // rmdir / unlink / unlinkat
                if (!fs_path_copy_ok(frame->rax == 263 ? frame->rsi : frame->rdi, pb, (int)sizeof(pb)) || pb[0] != '/') break;
                if (!KVFS::Exists(pb)) return true;
                break;
            }
            case 82: case 264: case 316: {  // rename / renameat / renameat2
                uint64_t uo = frame->rax == 82 ? frame->rdi : frame->rsi;
                uint64_t un = frame->rax == 82 ? frame->rsi : frame->r10;
                if (!fs_path_copy_ok(uo, pb, (int)sizeof(pb)) || pb[0] != '/') break;
                if (!fs_path_copy_ok(un, pc, (int)sizeof(pc)) || pc[0] != '/') break;
                ns_parent_of(pc, par, sizeof(par));
                if (!KVFS::Exists(pb) && !KVFS::Exists(pc) && !KVFS::Exists(par)) return true;
                break;
            }
            default: break;
        }
    }
    switch (frame->rax) {
        case 17: { // pread64 on an ext4 fd: the positional lock-dropped read (read(0) is gated in core)
            int t = fs_fd_type_locked(p, (int)frame->rdi);
            return t == LFD_EXT4 && ls_ext4rd_on();
        }
        case 18: { // pwrite64 on an ext4 fd: positional write under the writer token
            int t = fs_fd_type_locked(p, (int)frame->rdi);
            return t == LFD_EXT4 && ls_ext4wr_on();
        }
        case 8: {  // lseek: kvfs cursor (g_vfs_lock) or ext4 fd table (5b)
            int t = fs_fd_type_locked(p, (int)frame->rdi);
            return t == LFD_KVFS || (t == LFD_EXT4 && fs_ext4_elide());
        }
        case 2: case 257: {   // O_RDONLY open of an absolute path
            if (!ls_ext4meta_on() && !ls_kvfsopen_on()) return false;
            uintptr_t up; uint32_t fl;
            if (frame->rax == 2) { up = frame->rdi; fl = (uint32_t)frame->rsi; }
            else { if ((int)frame->rdi != -100) return false; up = frame->rsi; fl = (uint32_t)frame->rdx; }
            if ((fl & 3) != 0 || (fl & 0x40) || (fl & 0x200)) return false;   // writes/creates/truncs stay under kls
            char pb[256];
            if (!fs_path_copy_ok(up, pb, (int)sizeof(pb)) || pb[0] != '/') return false;
            // a device or /proc path (and the firmware dirs a resolve writes into) keeps
            // kls; so does anything the body cannot answer without it - the body takes
            // kls late there (okg/kg), so this only has to rule the prefixes out.
            return !fs_elide_path_excluded(pb);
        }
        case 269: case 439:   // faccessat/faccessat2 share sys_access (path in rsi)
            return !Ext4::IsMounted() || ls_ext4meta_on();
        case 21:   // access: kvfs Exists only; ext4 has no lock, so an installed
                   // system keeps the old serializer (the path is checked in the
                   // body, on a private copy)
            return !Ext4::IsMounted() || ls_ext4meta_on();
        case 26:               // msync: mm and the page sets lock themselves (munmap runs the same code)
            return ls_sync_elide_on();
        case 162: case 306:    // sync, syncfs of a data volume; the KFS snapshot waits with kls let go
            return DataFs::Active() && ls_sync_elide_on();
        case 74: case 75:      // fsync / fdatasync: no state
        case 137: case 138:    // statfs / fstatfs: constant struct, no state
            return true;
        case 89: case 267: {   // readlink/readlinkat of an absolute kvfs path
            // the body copies the path once and decides on that copy (readlink_nokls_ok),
            // so this only has to rule out the shapes that always keep kls: a /proc
            // virtual link (it walks another process's records), a /dev path (the block
            // registry) and a relative one (a dirfd rewrite may follow). a readlinkat
            // that the x64 entry rewrites is judged again on the rewritten path.
            static int8_t rl_global = -1;   // kurono.kls.readlink=global
            if (rl_global < 0) rl_global = ls_boot_flag("kurono.kls.readlink=global") ? 1 : 0;
            if (rl_global) return false;
            char pb[256];
            if (!fs_path_copy_ok(frame->rax == 89 ? frame->rdi : frame->rsi, pb, (int)sizeof(pb))) return false;
            return pb[0] == '/';
        }
        case 5: {  // fstat: constant fd type, or an ext4 fd (cached inode)
            int t = fs_fd_type_locked(p, (int)frame->rdi);
            return fs_fstat_const_type(t) || (t == LFD_EXT4 && fs_ext4_elide());
        }
        // statx (332): argument mapping and the path leg match stat64, while AT_EMPTY_PATH matches fstat.
        // the body decides again from its own path copy and takes kls late for special cases.
        case 332: {
            static int8_t stx_global = -1;   // kurono.kls.statx=global
            if (stx_global < 0) stx_global = ls_boot_flag("kurono.kls.statx=global") ? 1 : 0;
            if (stx_global) return false;
            if (frame->rdx & 0x1000) {   // AT_EMPTY_PATH: the fd leg
                int t = fs_fd_type_locked(p, (int)frame->rdi);
                // the same answer as fstat's case 5: a kvfs fd answers from its
                // handle under g_vfs_lock (6) / its recorded dir path, an ext4 fd
                // from the cached inode (5b), the char-dev set is constant.
                return t == LFD_KVFS || fs_fstat_const_type(t) ||
                       (t == LFD_EXT4 && fs_ext4_elide());
            }
            if (Ext4::IsMounted() && !ls_ext4meta_on()) return false;
            char pb[256];
            return fs_path_copy_ok((uintptr_t)frame->rsi, pb, (int)sizeof(pb)) && pb[0] == '/';
        }
        case 262: {   // newfstatat with AT_EMPTY_PATH is musl/glibc's fstat
            if (!(frame->r10 & 0x1000)) return false;   // AT_EMPTY_PATH
            const char* path = (const char*)frame->rsi;
            if (path) {
                char c = 1;
                if (UAccess::CopyFromUser(&c, (uint64_t)path, 1) != 0 || c != 0) return false;
            }
            int fd = (int)frame->rdi;
            int t = fs_fd_type_locked(p, fd);
            return fs_fstat_const_type(t) || (t == LFD_EXT4 && fs_ext4_elide());
        }
        default:
            return false;
    }
}
