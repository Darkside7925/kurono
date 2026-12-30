// proc area: fork/clone/execve/exit/wait, process table, credentials, rlimits, user-fault dumps
#include "../ui/kcast.h"
#include "../fs/pathbuf.h"
#include "../system/limits.h"
#include "ls_internal.h"
#include "ls_ipc.h"
#include "ls_fifo.h"
#include "ls_proclim.h"
#include "ls_seccomp.h"
#include "ls_mm.h"
#include "ls_inotify.h"
#include "../fs/fs_hooks.h"
#include "../store/app_sandbox.h"
#include "../fs/mount_table.h"      // a mounted prefix keeps the exec prologue under kls
#include "ls_proc.h"
#include "ls_netlink.h"

bool g_wait_claim = true;   // kurono.waitclaim=0, see wait_for_owner
// local copy of the klsphase profiling helper (ls_internal.h does not carry it)
namespace {
constexpr int KPH_N = 8;
struct KpPhase {
    uint64_t* acc; uint64_t t; int i;
    explicit KpPhase(uint64_t* a) : acc(g_klsprof ? a : nullptr), t(acc ? kp_tsc() : 0), i(0) {}
    void mark() { if (!acc) return; uint64_t n = kp_tsc(); if (i < KPH_N) acc[i] += n - t; i++; t = n; }
};
}
// [klsphase] exec (kurono.klsprof=1): tsc per phase of the execve kls hold, per cpu
// clock, accumulated under kls. pre (path, header, size), args (image + argv/envp
// buffers, copy-in), as (new space), chk (record check + frees after the build),
// reg (region wipe), retire (old space), tail (signals, frame), cloexec.
uint64_t g_kph_exec[8], g_kph_exec_n;
static uint64_t g_xph_t[SMP_MAX_CPUS];
static inline uint32_t xph_cpu() { uint32_t c = SMP::CpuIndex(); return c < SMP_MAX_CPUS ? c : 0; }
static inline void xph_start() { g_xph_t[xph_cpu()] = g_klsprof ? kp_tsc() : 0; }
static inline void xph_mark(int i) {
    uint32_t c = xph_cpu(); uint64_t t = g_xph_t[c];
    if (!t) return;
    uint64_t n = kp_tsc(); g_kph_exec[i & 7] += n - t; g_xph_t[c] = n;
}
// defined below; used by release_dead_thread_records/post_sigchld before it
namespace lsx { static void sig_group_release(Process* leader); }
namespace lsx { static void proc_close_again_tick(); }

// the process table's own lock. it ranks between kls and mm (LOCK_ORDER.md). it protects the slot claim
// and publish, g_next_lpid, the vfork links, the g_proc_* side tables and the wait4 and exit handshake.
// so wait4, waitid and exit can run without kls. only short work goes under it. user memory writes and
// anything that can sleep happen outside.
namespace lsx { Spinlock g_proc_lock; }
static int g_proc_hi = 0;                          // highest claimed slot + 1
static uint8_t g_proc_claimed[LINUX_MAX_PROCS];   // slot reserved, record not published yet
static uint8_t g_proc_reaping[LINUX_MAX_PROCS];   // a reaper owns this record; UNTOLD: and no wait has reported it yet
static constexpr uint8_t UNTOLD = 2;
static uint8_t g_proc_exiting[LINUX_MAX_PROCS];   // sys_exit is still running for it
static uint8_t g_proc_selfdone[LINUX_MAX_PROCS];  // its own sys_exit went all the way: the task does not touch the record any more
static uint32_t g_proc_gen[LINUX_MAX_PROCS];      // bumped on every publish: detects slot reuse
static uint8_t g_proc_vfork_zombie[LINUX_MAX_PROCS]; // vfork child that exited pre-exec; init may reap it
static bool    g_proc_defer_pub[SMP_MAX_CPUS];    // fork and clone publish their own slot.
static LinuxFd* g_proc_claim_fds[LINUX_MAX_PROCS]; // fd table the CLAIM allocated (NULL once aliased/shared)
// a thread coming or going is not logged, only counted: one session's wallpaper
// made 103067 threads and they were 208000 of its 232000 log lines, each with a
// log file of its own. kurono.threadlog=1 writes them all again.
static bool g_proc_thread_new[SMP_MAX_CPUS];          // set by clone around CreateProcess
static uint8_t g_proc_is_thread[LINUX_MAX_PROCS];
static uint8_t g_proc_tg[LINUX_MAX_PROCS];            // made with CLONE_THREAD: one of its leader's threads, not a process
static uint32_t g_lead_code[LINUX_MAX_PROCS];         // a leader that waits for his last thread: his exit code | 0x100
static uint32_t g_threads_made = 0, g_threads_gone = 0;
// Teardown-race fix (C): DestroyProcess saw a task that may still run (on a cpu
// or in a claim window) and left the record for the heartbeat's deferred reap.
static uint8_t  g_proc_destroy_deferred[LINUX_MAX_PROCS];
static uint32_t g_proc_destroy_defgen[LINUX_MAX_PROCS];
static volatile uint32_t g_proc_destroy_n = 0;
// a child that was already waited for, with only its teardown left, is not a process for kill(2).
namespace lsx { bool proc_told(int idx) { return idx >= 0 && idx < LINUX_MAX_PROCS && g_proc_destroy_deferred[idx] == 2; } }
bool g_reap_busy = true;   // kurono.reapbusy=0: a wait takes the record of a killed child away at once (old)
// when a wait has claimed a killed child, the child may still be inside a syscall on
// another cpu. the parent is told at once, but the record keeps its task and files
// until that cpu leaves, and the heartbeat takes it.
static bool reap_must_wait_locked(int idx, Process* t) {
    if (!g_reap_busy || idx < 0 || idx >= LINUX_MAX_PROCS || !t || t == Scheduler::GetCurrentProcess() ||
        g_proc_selfdone[idx] || !Scheduler::TaskMayUseRecord(t)) return false;
    if (!g_proc_destroy_deferred[idx]) __atomic_add_fetch(&g_proc_destroy_n, 1u, __ATOMIC_RELAXED);
    g_proc_destroy_deferred[idx] = 2;
    g_proc_destroy_defgen[idx] = g_proc_gen[idx];
    static uint32_t s_n = 0;
    const uint32_t n = __atomic_add_fetch(&s_n, 1u, __ATOMIC_RELAXED);
    if (n <= 4 || (n & 255u) == 0) {
        SerialLogger::Log("[reapbusy] a killed process was still inside the kernel, its record stays until it is out: pid=");
        SerialLogger::LogDec((int)t->pid); SerialLogger::Log(" n="); SerialLogger::LogDec((int)n); SerialLogger::Log("\r\n");
    }
    return true;
}

namespace lsx { static void proc_copy_cmdline_locked(LinuxProcess* dst, const LinuxProcess* src); }
namespace {
// forward declarations of the anon-namespace helpers used by the exported
// claim/publish/release functions above their definitions
static bool exec_record_alive(LinuxProcess* proc, int pidx, uint32_t lpid, uint32_t lgen, Process* task);
static void destroy_process_body(int pid_idx);
static void proc_publish_slot_locked(int idx, LinuxProcess* p) {
    p->active = true;
    g_proc_claimed[idx] = 0;
    g_proc_reaping[idx] = 0;
    g_proc_exiting[idx] = 0;
    g_proc_selfdone[idx] = 0;
    g_proc_vfork_zombie[idx] = 0;
    g_proc_claim_fds[idx] = nullptr;   // the record now owns its table
    g_proc_gen[idx]++;   // the only gen bump: this slot is a different process
}
}
static bool threadlog_on() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.threadlog=1") ? 1 : 0;
    return s != 0;
}
namespace lsx {
void proc_set_thread_new(bool on) {
    uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS) g_proc_thread_new[c] = on;
}
void proc_thread_counts(uint32_t* made, uint32_t* gone) {
    *made = __atomic_exchange_n(&g_threads_made, 0u, __ATOMIC_RELAXED);
    *gone = __atomic_exchange_n(&g_threads_gone, 0u, __ATOMIC_RELAXED);
}
void proc_set_defer_publish(bool on) {
    uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS) g_proc_defer_pub[c] = on;
}
}

// kurono.kls.proctab=global: the old all-under-kls behaviour, no lock taken.
static bool proctab_global() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.kls.proctab=global") ? 1 : 0;
    return s != 0 || ls_kls_global();
}
// kurono.kls.exit=global: exit(60) keeps kls (again)
static bool exit_global() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.kls.exit=global") ? 1 : 0;
    return s != 0;
}
// kurono.kls.exitgroup=global: exit_group(231) keeps kls for its whole body again
static bool exitgroup_global() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.kls.exitgroup=global") ? 1 : 0;
    return s != 0;
}
// kurono.kls.fork=global: fork(57)/clone(56)/vfork(58)/clone3(435) keep kls
static bool fork_global() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.kls.fork=global") ? 1 : 0;
    return s != 0;
}
static void proc_lock_register_once() {
    static bool done = false;
    if (done) return;
    done = true;
    // RANK_PROC (2): the order checker flags proc-versus-kls or proc-versus-mm inversions here.
    LockCheck::Register((const void*)&lsx::g_proc_lock, LockCheck::RANK_PROC, "proc");
}
namespace lsx { void proc_lock_ensure_registered() { proc_lock_register_once(); } }   // for the kill phases
// conditional guard: no-op when the revert flag is set
struct ProcGuard {
    ProcGuard() : on(!proctab_global()), flags(0) {
        if (on) { proc_lock_register_once(); lsx::g_proc_lock.LockIrqSave(&flags); }
    }
    ~ProcGuard() { if (on) lsx::g_proc_lock.UnlockIrqRestore(flags); }
    ProcGuard(const ProcGuard&) = delete;
    ProcGuard& operator=(const ProcGuard&) = delete;
    bool on;
private:
    uint64_t flags;
};

// the user-word stores of exit and wait, and a dying thread's stack unmap, take the
// target's mm lock themselves instead of the big lock. the big lock is needed only in
// the old fallback or with kurono.kls.uwrite=global.
static bool uwrite_needs_kls() {
    static int8_t s = -1;
    if (s < 0) s = (ls_kls_global() || ls_boot_flag("kurono.kls.uwrite=global")) ? 1 : 0;
    return s == 1 || !lsx::mm_locks_on();
}
// write a 4-byte word into a (possibly another task's) user page; kls only when the
// mm locks do not serialize page tables (uwrite_needs_kls).
static void user_write_u32_kls(Process* t, uint64_t addr, uint32_t v) {
    if (!t || !addr) return;
    bool need = uwrite_needs_kls() && !LinuxSyscall::KlsHeldHere();
    if (need) kls_lock();
    write_user_u32(t, addr, v);
    if (need) kls_unlock();
}
// cmdline buffers outlive their slot by a grace age, so the /proc reader that
// runs under kls never touches a freed buffer.
static constexpr int CMDLINE_RETIRE_CAP = 64;
static constexpr uint64_t CMDLINE_RETIRE_MS = 2000;
static char*    g_cmdline_retire[CMDLINE_RETIRE_CAP];
static uint64_t g_cmdline_retire_ms[CMDLINE_RETIRE_CAP];
static int      g_cmdline_retire_n = 0;
static void cmdline_retire_push_locked(int slot) {
    char* b = g_proc_cmdline[slot];
    g_proc_cmdline[slot] = nullptr;
    g_proc_cmdline_len[slot] = 0;
    if (!b) return;
    if (g_cmdline_retire_n >= CMDLINE_RETIRE_CAP) {   // bounded: free the oldest
        KernelHeap::Free(g_cmdline_retire[0]);   // heap (rank 11) under proc (rank 2) is ordered
        for (int i = 1; i < CMDLINE_RETIRE_CAP; i++) {
            g_cmdline_retire[i - 1] = g_cmdline_retire[i];
            g_cmdline_retire_ms[i - 1] = g_cmdline_retire_ms[i];
        }
        g_cmdline_retire_n--;
    }
    if (g_cmdline_retire_n < CMDLINE_RETIRE_CAP) {
        g_cmdline_retire[g_cmdline_retire_n] = b;
        g_cmdline_retire_ms[g_cmdline_retire_n] = Timer::GetRealMs64();
        g_cmdline_retire_n++;
    }
}

namespace lsx {
// publishes a fork or clone slot that CreateProcess left claimed (the defer flag). the task must not be
// a killed or reaped child. an unpublished thread clone shares the caller's address space, so a group
// kill could end it before it is published.
static void proc_slot_release_locked(int idx, LinuxProcess* p) {
    if (!g_proc_claimed[idx]) return;
    if (p) {
        // only free the fd table that the claim allocated. after CLONE_FILES or a share, the record points at
        // the parent group's table, which must never be freed here.
        LinuxFd* own = g_proc_claim_fds[idx];
        if (own && p->fds == own && own != g_dead_fds) fdt_free(own);
        if (p->fds == own) p->fds = g_dead_fds;
        p->task = nullptr;
        p->active = false;
        p->exited = false;
    }
    g_proc_claim_fds[idx] = nullptr;
    cmdline_retire_push_locked(idx);
    g_proc_claimed[idx] = 0;
    g_proc_reaping[idx] = 0;
    g_proc_exiting[idx] = 0;
    g_proc_selfdone[idx] = 0;
    g_proc_vfork_zombie[idx] = 0;
}
bool proc_publish_deferred(int idx, LinuxProcess* p) {
    if (idx < 0 || idx >= LINUX_MAX_PROCS || !p) return false;
    ProcGuard pg;
    if (LinuxSyscall::GetProcess(idx)) return false;   // already published
    if (!g_proc_claimed[idx]) return false;
    Process* t = p->task;
    if (t && (t->state == Process_Terminated || t->reaped != 0)) {
        proc_slot_release_locked(idx, p);   // killed child: free the claim, no leak
        return false;
    }
    proc_publish_slot_locked(idx, p);
    return true;
}
// releases a claimed slot that was never published, after a failed fork or clone. the fd table the
// claim allocated and the cmdline buffer must not leak.
void proc_slot_release(int idx, LinuxProcess* p) {
    if (idx < 0 || idx >= LINUX_MAX_PROCS) return;
    ProcGuard pg;
    if (LinuxSyscall::GetProcess(idx)) return;   // published: not ours to release
    proc_slot_release_locked(idx, p);
}
bool proc_record_alive(LinuxProcess* p, int idx, uint32_t lpid, uint32_t gen, Process* task) {
    ProcGuard pg;
    return exec_record_alive(p, idx, lpid, gen, task);
}
uint32_t proc_gen_of(int idx) {
    return (idx >= 0 && idx < LINUX_MAX_PROCS) ? g_proc_gen[idx] : 0;
}
bool proc_snapshot_parent(int idx, LinuxProcess* p, uint32_t lpid, uint32_t gen,
                          Process* task, ProcParentSnap* out) {
    if (!out) return false;
    out->ok = false; out->ignore = 0;
    if (!out->cwd.ok()) return false;
    if (!p || idx < 0 || idx >= LINUX_MAX_PROCS) return false;
    ProcGuard pg;
    if (!exec_record_alive(p, idx, lpid, gen, task)) return false;
    out->pid = p->pid; out->sid = p->sid; out->pgid = p->pgid;
    out->uid = p->uid; out->gid = p->gid; out->euid = p->euid; out->egid = p->egid;
    out->umask = g_proc_umask[idx];
    out->brk_base = p->brk_base; out->brk_cur = p->brk_current; out->brk_max = p->brk_max;
    out->sigmask = p->signal_mask; out->sigblocked = p->sig_blocked; out->pending = p->pending_signals;
    ls_scpy(out->name, p->name, sizeof(out->name));
    ls_scpy(out->cwd, p->cwd, LINUX_PATH_MAX);
    Process* ldr = task ? region_owner(task) : nullptr;
    int li = ldr ? find_process_index_by_task(ldr) : -1;
    LinuxProcess* lp = li >= 0 ? LinuxSyscall::GetProcess(li) : nullptr;
    out->ppid = (lp && lp != p) ? lp->pid : p->pid;
    if (lp) { out->sid = lp->sid ? lp->sid : out->sid; out->pgid = lp->pgid ? lp->pgid : out->pgid; }
    LinuxSigGroup* grp = ldr ? sig_group_for(ldr, false) : nullptr;
    if (grp) {
        SpinLockGuard sg(g_sig_lock);   // act[] is written under the sig lock
        for (int sn = 1; sn < 64; sn++) if (grp->act[sn].handler == 1) out->ignore |= (1ull << sn);
    }
    out->ok = true;
    return true;
}
bool proc_fork_inherit_fds(int idx, LinuxProcess* parent, uint32_t lpid, uint32_t gen,
                           Process* task, LinuxProcess* child, bool share) {
    if (!parent || !child || idx < 0 || idx >= LINUX_MAX_PROCS) return false;
    ProcGuard pg;
    if (!exec_record_alive(parent, idx, lpid, gen, task)) return false;
    if (share) {
        if (child->fds && child->fds != g_dead_fds) fdt_free(child->fds);
        child->fds = parent->fds;
        g_proc_claim_fds[idx] = nullptr;   // never free the shared parent table on release
    } else {
        clone_file_descriptors(parent, child);
    }
    return true;
}
bool proc_copy_cmdline_if_alive(LinuxProcess* dst, LinuxProcess* src, int pidx,
                                uint32_t lpid, uint32_t gen, Process* task) {
    if (!dst || !src || pidx < 0 || pidx >= LINUX_MAX_PROCS) return false;
    ProcGuard pg;
    if (!exec_record_alive(src, pidx, lpid, gen, task)) return false;
    proc_copy_cmdline_locked(dst, src);
    return true;
}
}

namespace {
constexpr uint64_t EXEC_STACK_BYTES = 16 * 1024;
// the arena an exec'd image starts from: the same high base as a fresh process, and it
// can grow above 4 gb.
}
namespace {
static bool is_valid_exec_elf(const void* data, uint32_t size) {
    if (size < sizeof(Elf32Header)) return false;

    const Elf32Header* header = (const Elf32Header*)data;
    if (header->e_magic != ELF_MAGIC) return false;
    if (header->e_class != 1 || header->e_data != 1) return false;
    if (header->e_machine != 3) return false;
    return true;
}

static bool load_exec_segments(uint64_t address_space, const uint8_t* image,
                               uint32_t size, uint32_t* entry_point,
                               uint32_t* brk_end) {
    const Elf32Header* header = (const Elf32Header*)image;
    // compute in 64-bit so a crafted ELF (e_phnum/e_phentsize = 0xFFFF) can't
    // overflow the bound check and pass, then OOB-read past the image.
    if ((uint64_t)header->e_phoff +
        (uint64_t)header->e_phnum * (uint64_t)header->e_phentsize > (uint64_t)size)
        return false;

    uint32_t highest_end = 0;
    for (int i = 0; i < header->e_phnum; i++) {
        if (header->e_phentsize < sizeof(Elf32Phdr)) return false;
        const Elf32Phdr* ph = (const Elf32Phdr*)(image + header->e_phoff + i * header->e_phentsize);
        if (ph->p_type != PT_LOAD) continue;
        if ((uint64_t)ph->p_offset + ph->p_filesz > size || ph->p_filesz > ph->p_memsz) return false;   // no 32 bit wrap

        uint32_t seg_start = ph->p_vaddr & ~(uint32_t)(PAGE_SIZE - 1);
        uint32_t seg_end = (ph->p_vaddr + ph->p_memsz + PAGE_SIZE - 1) & ~(uint32_t)(PAGE_SIZE - 1);
        uint64_t page_flags = PTE_USER;
        if (ph->p_flags & 0x2U) page_flags |= PTE_WRITABLE;
        if (!(ph->p_flags & 0x1U)) page_flags |= PTE_NX;

        for (uint32_t page_va = seg_start; page_va < seg_end; page_va += PAGE_SIZE) {
            void* page = PMM::AllocBytes(PAGE_SIZE);
            if (!page) return false;

            uint32_t file_begin = ph->p_vaddr;
            uint32_t file_end = ph->p_vaddr + ph->p_filesz;
            uint32_t copy_begin = (page_va > file_begin) ? page_va : file_begin;
            uint32_t copy_end = ((page_va + PAGE_SIZE) < file_end) ? (page_va + PAGE_SIZE) : file_end;
            if (copy_begin < copy_end) {
                memcpy((uint8_t*)page + (copy_begin - page_va),
                       image + ph->p_offset + (copy_begin - ph->p_vaddr),
                       copy_end - copy_begin);
            }

            if (!KernelVMM::MapPageInAddressSpace(address_space, page_va,
                                                  (uint64_t)(uintptr_t)page,
                                                  page_flags)) {
                PMM::FreeBytes(page, PAGE_SIZE);
                return false;
            }
        }

        uint32_t segment_end = ph->p_vaddr + ph->p_memsz;
        if (segment_end > highest_end) highest_end = segment_end;
    }

    if (entry_point) *entry_point = header->e_entry;
    if (brk_end) {
        uint32_t aligned = (highest_end + PAGE_SIZE - 1) & ~(uint32_t)(PAGE_SIZE - 1);
        *brk_end = aligned > LINUX_BRK_INITIAL ? aligned : LINUX_BRK_INITIAL;
    }
    return true;
}

static bool map_exec_stack(uint64_t address_space, uint64_t stack_top, void** out_stack_phys) {
    void* stack_phys = PMM::AllocBytes(EXEC_STACK_BYTES);
    if (!stack_phys) return false;

    uint64_t stack_base = stack_top - EXEC_STACK_BYTES;
    for (uint64_t offset = 0; offset < EXEC_STACK_BYTES; offset += PAGE_SIZE) {
        if (!KernelVMM::MapPageInAddressSpace(address_space, stack_base + offset,
                                              (uint64_t)(uintptr_t)stack_phys + offset,
                                              PTE_USER | PTE_WRITABLE)) {
            PMM::FreeBytes(stack_phys, EXEC_STACK_BYTES);
            return false;
        }
    }

    *out_stack_phys = stack_phys;
    return true;
}

// the i386 stack from the collected vectors. the caller checked that they fit.
static void build_exec_stack(void* stack_phys, uint64_t stack_top, const ExecArgs& a,
                             uint32_t* slots, uint64_t* out_rsp) {
    uint64_t stack_base = stack_top - EXEC_STACK_BYTES;
    uint64_t sp = stack_top;
    auto word = [&](uint32_t v) {
        sp -= sizeof(uint32_t);
        *(uint32_t*)((uint8_t*)stack_phys + (sp - stack_base)) = v;
    };
    for (int i = 0; i < a.argc + a.envc; i++) {
        const char* s = i < a.argc ? a.av[i] : a.ev[i - a.argc];
        int len = 0;
        while (s[len]) len++;
        sp -= (uint64_t)(len + 1);
        memcpy((uint8_t*)stack_phys + (sp - stack_base), s, len + 1);
        slots[i] = (uint32_t)sp;
    }
    sp &= ~0xFULL;
    word(0);
    word(0);
    for (int i = a.envc - 1; i >= 0; i--) word(slots[a.argc + i]);
    word(0);
    for (int i = a.argc - 1; i >= 0; i--) word(slots[i]);
    word((uint32_t)a.argc);
    *out_rsp = sp;
}

// execve builds its new image with kls dropped. kurono.kls.exec=global, or kurono.kls=global, puts
// the whole syscall back under the one hold. the flag is read once and cached.
static bool exec_off_kls() {
    static int cached = -1;
    int v = cached;
    if (v < 0) {
        v = (ls_kls_global() || ls_boot_flag("kurono.kls.exec=global")) ? 0 : 1;
        cached = v;
    }
    return v != 0;
}
// kurono.kls.execpre=global keeps execve's prologue, the path resolve and the shebang or ELF header
// probe, inside a kls hold.
static bool exec_pre_elide_on() {
    static int8_t s = -1;
    if (s < 0) s = (exec_off_kls() && !ls_boot_flag("kurono.kls.execpre=global")) ? 1 : 0;
    return s == 1;
}
// can the exec path resolve this path without the big lock? relative paths,
// /proc/self/fd and /proc/pid entries need the caller's or another record, and /dev
// needs to write kvfs. other paths are plain lookups.
static bool exec_pre_plain(const char* p) {
    if (!p || p[0] != '/') return false;   // relative: reads the caller's cwd (record)
    static const char* const k[] = {
        "/proc", "/system/proc", "/dev", "/system/dev",
        "/system/lib/firmware", "/usr/lib/firmware", "/lib/firmware",
        "/usr/lib64/firmware", "/lib64/firmware"
    };
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        const char* q = k[i];
        int n = 0; while (q[n]) n++;
        int j = 0; while (p[j] == q[j] && j < n) j++;
        if (j == n && (p[n] == 0 || p[n] == '/')) return false;
    }
    return true;
}

}
namespace {
static void release_dead_thread_records(LinuxProcess* leader_rec, Process* leader) {
    if (!leader_rec || !leader) return;
    int claimed[LINUX_MAX_PROCS];
    int nc = 0;
    {
        ProcGuard pg;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* lp = LinuxSyscall::GetProcess(i);
            Process* t = lp ? lp->task : nullptr;
            if (!t || lp == leader_rec || t == leader || !t->is_thread()) continue;
            if (g_proc_reaping[i] || g_proc_exiting[i]) continue;
            if (t->state != Process_Terminated) continue;
            // old mode: a killed thread is never switched away through the hand-off, so its
            // on_cpu stays 1 forever and this release never happened there - the record kept
            // pointing at the task, the reaper's free-later ring saw it referenced and never
            // freed the ~200 KB struct (3 per killed churn child; the ring overflowed). there,
            // "not current on any cpu" is the proof instead.
            if (Scheduler::SchedV2() ? __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) != 0
                                     : Scheduler::IsCurrentAnywhere(t)) continue;
            Process* q = t;
            for (int g = 0; q && q->is_thread() && g < 64; g++) q = q->parent;
            bool member = (q == leader);
            if (!member) {
                // the deferred group reaper may already have unlinked the dead threads (their
                // parent chain is gone): fall back to the linux records' ppid chain.
                LinuxProcess* r = lp;
                for (int g = 0; r && g < 64 && !member; g++) {
                    if (r->ppid == leader_rec->pid) { member = true; break; }
                    LinuxProcess* up = nullptr;
                    for (int k = 0; k < LINUX_MAX_PROCS && !up; k++) {
                        LinuxProcess* c = LinuxSyscall::GetProcess(k);
                        if (c && c != r && c->pid == r->ppid && c->task && c->task->is_thread()) up = c;
                    }
                    r = up;
                }
            }
            if (!member) continue;
            g_proc_reaping[i] = 1;   // owned by this release
            if (lp->fds == leader_rec->fds) lp->fds = g_dead_fds;
            lp->exited = true;
            claimed[nc++] = i;
        }
    }
    for (int k = 0; k < nc; k++) destroy_process_body(claimed[k]);
}

// execve ends the other threads, and a thread that is not the leader takes the leader's place: his pid,
// his record, his parent. called when the new image is built and nothing can fail any more, with kls
// held and the caller already in the new space.
static Process* thread_leader(Process* t) {
    // not region_owner(): a sibling that builds an image of its own at the same time already names
    // another address space, and it has to end too
    for (int g = 0; t && t->is_thread() && t->parent && g < 64; g++) t = t->parent;
    return t;
}
// the tasks to end: whoever runs in the old space or is a thread of this leader. a vfork or
// posix_spawn child uses the space of its parent but is a process of its own: it stays, and one that
// execs itself ends nobody
static int exec_group_members(Process* self, Process* leader, uint64_t old_as, Process** out, int max) {
    Process* in_as[256];
    const int na = Scheduler::CollectByAddressSpace(old_as, self, in_as, 256);
    int n = 0;
    ProcGuard pg;
    for (int i = 0; i < na && n < max; i++) {
        const int s = find_process_index_by_task(in_as[i]);
        if (in_as[i]->is_thread() && s >= 0 && !g_proc_tg[s]) continue;
        out[n++] = in_as[i];
    }
    for (int i = 0; i < LINUX_MAX_PROCS && n < max; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        Process* t = q ? q->task : nullptr;
        if (!t || t == self || !(g_proc_tg[i] || t == leader) || t->reaped || t->address_space == old_as ||
            t->state == Process_Terminated || thread_leader(t) != leader) continue;
        out[n++] = t;
    }
    return n;
}
// a leader that ends alone (pthread_exit in main) stays until his last thread is gone: only then does
// the parent hear of it, and until then a thread can exec and take his place. the parent was told at
// once, and what the threads still did ran under a number nobody knew.
static bool leader_has_threads(Process* leader) {
    ProcGuard pg;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = g_proc_tg[i] ? LinuxSyscall::GetProcess(i) : nullptr;
        if (q && !q->exited && q->task && q->task->state != Process_Terminated && thread_leader(q->task) == leader) return true;
    }
    return false;
}
}
namespace lsx {
int leader_exit_waits(uint32_t code, int32_t* ret) {
    LinuxProcess* p = LinuxSyscall::Current();
    Process* t = p ? p->task : nullptr;
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    if (!t || !t->is_user() || t->is_thread() || !g_x64_entry[c] || !current_syscall_frame) return 0;
    const int s = LinuxSyscall::SlotOf(p);
    if (s < 0) return 0;
    if (!g_lead_code[s]) {
        if (!leader_has_threads(t)) return 0;
        g_lead_code[s] = 0x100u | (code & 0xFFu);
        plim::robust_task_exit(p);
        if (const uint64_t ctid = t->clear_child_tid) {   // who joins him goes on now
            const bool need = uwrite_needs_kls() && !LinuxSyscall::KlsHeldHere();
            if (need) kls_lock();
            write_user_u32(t, ctid, 0);
            const uint64_t ph = futex_phys_key(t, (uintptr_t)ctid);
            if (need) kls_unlock();
            futex_do_wake(t->address_space, (uintptr_t)ctid, ph, 0x7FFFFFFF, 0xFFFFFFFFu);
            t->clear_child_tid = 0;
        }
    }
    poll_register_task_only(t);          // the last thread wakes him, see sys_exit
    if (!leader_has_threads(t)) {
        poll_unregister(t);
        const uint32_t v = g_lead_code[s] & 0xFFu;
        g_lead_code[s] = 0;
        p->poll_blocking = false;
        *ret = (int32_t)v;
        return 2;
    }
    p->poll_blocking = true; p->poll_deadline_ms = 0xFFFFFFFFFFFFFFFFull;
    *ret = 0;
    if (poll_try_deschedule(p, 60)) return 1;
    poll_unregister(t);
    kls_relax_sleep_ms(1);
    current_syscall_frame->rip -= 2;
    *ret = 60;
    return 1;
}
}
namespace {
// false: somebody ended this task meanwhile. *as_left: the old space goes with the old leader
static bool exec_end_group(LinuxProcess** pproc, Process* task, uint64_t old_as, bool* as_left) {
    LinuxProcess* proc = *pproc;
    const int      my_slot = lp_slot_of(proc);
    const uint32_t my_lpid = proc->pid, my_gen = g_proc_gen[my_slot];
    const bool     thr     = task->is_thread();
    *as_left = thr;                       // a thread never owned the space
    if (thr && !g_proc_tg[my_slot]) return true;
    Process* leader = thread_leader(task);
    // nobody may tell the leader's parent that he is gone while his place changes hands
    int ls = -1;
    bool was_exited = false;
    if (thr && leader != task) {
        ProcGuard pg;
        ls = find_process_index_by_task(leader);
        if (ls >= 0 && (g_proc_reaping[ls] || g_proc_exiting[ls])) ls = -1;
        if (ls >= 0) { g_proc_exiting[ls] = 1; was_exited = LinuxSyscall::GetProcess(ls)->exited; }
    }
    Process* m[256];
    uint32_t gone[256];                   // the numbers of the ended threads
    int ng = 0;
    bool alive = true;
    for (int round = 0; round < 8; round++) {
        // kls orders two threads that exec at once: the first one marks the other, who sees it here
        alive = __atomic_load_n(&task->state.v, __ATOMIC_ACQUIRE) != Process_Terminated;
        const int n = alive ? exec_group_members(task, leader, old_as, m, 256) : 0;
        if (n <= 0) break;
        for (int i = 0; i < n && ng < 256; i++) {
            LinuxProcess* q = LinuxSyscall::GetProcess(find_process_index_by_task(m[i]));
            if (q) gone[ng++] = q->pid;
        }
        // they leave their cpus before the new program starts. one that was making a thread is seen
        // again in the next round
        Scheduler::EndTasks(m, n);
        const int kd = LinuxSyscall::KlsDropAll();
        const uint64_t t0 = Timer::GetRealMs64();
        bool busy;
        while ((busy = Scheduler::TasksBusy(m, n)) && Timer::GetRealMs64() - t0 < 1500) {   // the reaper keeps the structs 2 s
            Scheduler::KickIdleCpu();
            kls_relax_sleep_ms(1);
        }
        LinuxSyscall::KlsRestore(kd);
        if (busy) SerialLogger::Log("[exec] a thread of the old program did not leave its cpu in 1.5 s\r\n");
        ProcGuard pg;
        alive = exec_record_alive(proc, my_slot, my_lpid, my_gen, task);
        if (!alive) break;
    }
    if (alive && ls >= 0) seccomp_slot_init(ls, my_slot);   // the filters of the thread that execs
    int drop = -1;
    {
        ProcGuard pg;
        LinuxProcess* l = ls >= 0 ? LinuxSyscall::GetProcess(ls) : nullptr;
        if (l) g_proc_exiting[ls] = 0;
        if (l && l->exited && !was_exited) alive = false;   // a kill -9 of the process reached only the old leader
        if (alive && thr) {
            if (ng < 256) gone[ng++] = my_lpid; else gone[0] = my_lpid;
            if (l) {
                l->task = task;
                l->exited = false; l->exit_code = -1;
                l->sig_blocked = proc->sig_blocked; l->signal_mask = proc->signal_mask;
                __atomic_or_fetch(&l->sig_pending, proc->sig_pending, __ATOMIC_ACQ_REL);
                l->poll_blocking = false; l->snd_done = 0;
                g_lead_code[ls] = 0;
                LinuxFd* t = l->fds; l->fds = proc->fds;
                proc->fds = t == l->fds ? g_dead_fds : t;
                proc->task = nullptr; proc->exited = true;
                g_proc_reaping[my_slot] = 1;
                g_proc_selfdone[ls] = 0;
                LinuxSyscall::SetCurrent(ls);
                *pproc = l;
                drop = my_slot;
            } else {                      // the leader ended before and was waited for: go on under the own number
                g_proc_tg[my_slot] = 0; g_proc_is_thread[my_slot] = 0;
            }
        }
        // the children of the ended threads are children of the process
        for (int i = 0; alive && ng && i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* c = LinuxSyscall::GetProcess(i);
            if (!c || c == *pproc || c == proc) continue;
            bool ours = c->ppid == (*pproc)->pid;
            for (int k = 0; k < ng && !ours; k++) ours = c->ppid == gone[k];
            if (!ours) continue;
            c->ppid = (*pproc)->pid;
            // its exit is told to the task of this record, not to the ended one that forked it
            if (!g_proc_tg[i] && c->task && c->task->parent != task) plim::set_reparented(i);
        }
    }
    if (!alive) {
        if (__atomic_load_n(&task->state.v, __ATOMIC_ACQUIRE) != Process_Terminated) Scheduler::EndTasks(&task, 1);
        return false;
    }
    if (thr) {
        // the ignored signals and the file locks belong to the process, both hang on the leader's task
        sig_group_copy_for_child(leader, task);
        {
            SpinLockGuard g(g_flock_lock);
            for (int i = 0; i < KFILE_LOCK_SLOTS; i++)
                if (g_file_locks[i].active && g_file_locks[i].owner == leader) g_file_locks[i].owner = task;
        }
        Scheduler::TakeLeaderPlace(task, leader);
        if (drop >= 0) destroy_process_body(drop);
    }
    release_dead_thread_records(*pproc, task);
    return true;
}

// the wait(2) status word for a recorded exit code. a task killed by the kill paths is
// recorded as -sig (-9), which reports as WIFSIGNALED(sig), not a normal exit code 137.
// 128+sig stays a normal exit: a voluntary exit(130) must not read as a signal death.
static uint32_t wait_status_of(int code) {
    if (code <= -2 && code > -64) return (uint32_t)(-code) & 0x7FU;   // -1 = "no code recorded"
    return ((uint32_t)code & 0xFFU) << 8;
}

// wait4/exit handshake, all under g_proc_lock
// the waiter and the exiting child both take the lock, so "child marked exited
// but parent not armed yet" cannot lose the wake.
static void proc_wait_arm_locked(Process* pt, uint32_t child_pid, uint64_t status_ptr,
                                 uint8_t opts, int pslot) {
    if (!pt) return;
    if (pslot >= 0 && pslot < LINUX_MAX_PROCS) g_wait_opts[pslot] = opts;
    pt->waiting_for_child = true;
    pt->waiting_child_pid = child_pid;
    pt->waiting_status_ptr = status_ptr;
}
static void proc_wait_disarm_locked(Process* pt) {
    if (!pt) return;
    pt->waiting_for_child = false;
    pt->waiting_child_pid = 0;
    pt->waiting_status_ptr = 0;
}
// child side: finish the parent's blocked wait4 if it is armed for this child.
// returns true and the status word when it fired.
static bool proc_wait_take_exit_locked(Process* pt, uint32_t child_pid, int code,
                                       uint64_t* status_ptr, uint32_t* status_val) {
    if (!pt || !pt->waiting_for_child) return false;
    if (pt->waiting_child_pid != 0 && pt->waiting_child_pid != child_pid) return false;
    if (status_ptr) *status_ptr = pt->waiting_status_ptr;
    if (status_val) *status_val = wait_status_of(code);
    proc_wait_disarm_locked(pt);
    pt->user_frame.rax = child_pid;
    return true;
}
}
namespace lsx {
// the signal path's half of the wait handshake (ls_sig.cpp job_notify_parent):
// a stopped/continued child re-runs the blocked wait4.
bool proc_wait_clear_stop(Process* pt, uint32_t child_pid) {
    ProcGuard pg;
    if (!pt || !pt->waiting_for_child) return false;
    if (child_pid != 0 && pt->waiting_child_pid != 0 && pt->waiting_child_pid != child_pid) return false;
    proc_wait_disarm_locked(pt);
    pt->user_frame.rip -= 2;
    pt->user_frame.rax = 61;                    // wait4
    return true;
}
}
extern volatile uint64_t g_sf_wait_us;   // smp.cpp
namespace {

// release a reaped child's signal-handler group at the reap, because the wait path
// clears the child task first. a fast-forking shell otherwise runs out of groups.
// the kernel also sends SIGCHLD to the parent; kurono.sigchld=0 turns that off.
static void post_sigchld(LinuxProcess* child) {
    if (!g_sigchld || !child || child->ppid <= 0) return;
    const int cs = LinuxSyscall::SlotOf(child);
    if (child->task && child->task->is_thread() && !(cs >= 0 && g_proc_vfork_zombie[cs])) return;
    LinuxProcess* par = lp_find_pid((int)child->ppid);
    if (!par || !par->active || par->exited || par == child) return;
    const int ec = child->exit_code;
    const bool killed = (ec > 128 && ec < 160) || (ec <= -2 && ec > -64);
    uint64_t ut = 0, st = 0;
    plim::child_times(cs, &ut, &st);
    plim::siginfo_set(par, 17, killed ? 2 : 1, child->pid, child->uid,
                      killed ? (int)((ec < 0 ? -ec : ec - 128) & 0x7F) : (ec & 0xFF), ut, st);
    sig_post(par, 17);
    // SIGCHLD ignored or SA_NOCLDWAIT: nobody will wait for it, init reaps it
    if (plim::autoreaps(par)) child->ppid = 1;
    plim::wake_restart_waiters(par);
}

// the thread a child's exit reports to: the forking thread, or the parent on record
// when that one is gone (an orphan's new parent, or the forking thread has ended)
static Process* proc_wait_link(LinuxProcess* child, int child_index, Process* child_task) {
    if (!plim::reparented(child_index) && child_task->parent) return child_task->parent;
    if (child->ppid <= 0) return nullptr;
    LinuxProcess* np = lp_find_pid((int)child->ppid);
    return np && !np->exited ? np->task : nullptr;
}

// the task actually parked in wait4 for a child. any thread of the parent group may
// wait, so the forking thread's link is only a fallback when a driver thread is the waiter.
static Process* proc_find_waiting_task_locked(uint64_t group_as, Process* fallback, uint32_t child_pid) {
    if (fallback && fallback->waiting_for_child &&
        (fallback->waiting_child_pid == 0 || fallback->waiting_child_pid == child_pid))
        return fallback;
    if (!group_as) return nullptr;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (!q || !q->task || q->exited) continue;
        Process* t = q->task;
        if (t->address_space != group_as) continue;
        if (!t->waiting_for_child) continue;
        if (t->waiting_child_pid != 0 && t->waiting_child_pid != child_pid) continue;
        return t;
    }
    return nullptr;
}

// caller holds ProcGuard. finishes the parent's wait4 and claims the child
// record; returns true when it woke the parent.
static bool wake_waiting_parent_locked(LinuxProcess* child, int child_index, Process* child_task,
                                       Process** status_parent, uint64_t* status_ptr,
                                       uint32_t* status_val, bool* reaped) {
    if (reaped) *reaped = false;
    if (!child || !child_task) return false;
    Process* link = proc_wait_link(child, child_index, child_task);
    uint64_t gas = link ? link->address_space : 0ull;
    Process* parent_task = proc_find_waiting_task_locked(gas, link, child->pid);
    if (!parent_task) return false;
    if (!proc_wait_take_exit_locked(parent_task, child->pid, child->exit_code, status_ptr, status_val))
        return false;
    if (status_parent) *status_parent = parent_task;
    plim::charge_parent(child_index);   // before the waiter can ask for its times
    if (child_index >= 0 && child_index < LINUX_MAX_PROCS &&
        LinuxSyscall::GetProcess(child_index) == child && !g_proc_reaping[child_index]) {
        g_proc_reaping[child_index] = 1;
        if (!reap_must_wait_locked(child_index, child_task)) {
            child->task = nullptr;
            if (reaped) *reaped = true;
        }
    }
    return true;
}

static void wake_waiting_parent_ex(LinuxProcess* child, int child_index,
                                   Process* child_task, bool claimed) {
    // no early return on a missing task->parent: the exit of an orphan whose first parent was
    // reaped woke nobody, and the new parent slept in wait4 forever
    if (!child || !child_task) return;
    Process* parent_task = nullptr;
    bool wake = false, reaped = false;
    uint64_t sptr = 0; uint32_t sval = 0;
    {
        ProcGuard pg;
        if (claimed) {
            Process* link = proc_wait_link(child, child_index, child_task);
            Process* pt = proc_find_waiting_task_locked(link ? link->address_space : 0ull, link, child->pid);
            if (pt && proc_wait_take_exit_locked(pt, child->pid, child->exit_code, &sptr, &sval)) {
                parent_task = pt; wake = true; reaped = true;
            }
        } else {
            wake = wake_waiting_parent_locked(child, child_index, child_task,
                                              &parent_task, &sptr, &sval, &reaped);
        }
    }
    if (!wake) return;

    // the status store comes first. it needs kls or mm, so it cannot run under g_sched. then the claim from
    // Blocked to Running and the publish of Ready happen under the scheduler state lock. MarkProcessExited's
    // Terminated store takes the same lock, so a concurrent kill cannot be overwritten with Ready. a lost
    // claim means the task is not parked: the status is written, and nothing is published.
    user_write_u32_kls(parent_task, sptr, sval);
    uint64_t sf; Scheduler::StateLock(&sf);
    if (wake_blocked_claim(parent_task)) {
        parent_task->sleep_ticks = 0;
        wake_publish_ready(parent_task);
    }
    Scheduler::StateUnlock(sf);

    if (!reaped) return;   // another reaper owns the record
    release_dead_thread_records(child, child_task);
    sig_group_release(child_task);
    Scheduler::ReapProcess(child_task);
    destroy_process_body(child_index);
}
static void wake_waiting_parent(LinuxProcess* child, int child_index) {
    if (!child) return;
    Process* t = child->task;
    if (!t) return;
    wake_waiting_parent_ex(child, child_index, t, false);
}

// real futex wait-queue
// a waiter is keyed by (address_space, uaddr): two distinct processes can map
// the same virtual address yet must not cross-wake, and threads in one process
// share an address space so they DO match.
}
namespace lsx {
void vfork_register(Process* child, Process* parent) {
    if (g_vfdbg && child && parent) {
        SerialLogger::Log("[vfdbg] reg child="); SerialLogger::LogDec((int)child->pid);
        SerialLogger::Log(" parent="); SerialLogger::LogDec((int)parent->pid);
        SerialLogger::Log(" pflags="); SerialLogger::LogHex((uint32_t)parent->flags);
        SerialLogger::Log(" as="); SerialLogger::LogHex64(parent->address_space);
        SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)SMP::CpuIndex());
        SerialLogger::Log("\r\n");
    }
    ProcGuard pg;
    for (int i = 0; i < 16; i++) {
        if (!g_vfork_links[i].active) {
            g_vfork_links[i].child  = child;
            g_vfork_links[i].parent = parent;
            g_vfork_links[i].active = true;
            g_vfork_links[i].parked = false;
            g_vfork_links[i].orig_sp = 0;
            g_vfork_links[i].copy_sp = 0;
            g_vfork_links[i].copy_len = 0;
            return;
        }
    }
}

// the vfork child runs on a relocated copy of the parent's stack window (see
// the clone handler). vfork's contract is a SHARED stack: a child that fails
// before exec must be able to set a flag in the parent's frame (busybox's
// https helper uses exactly that). copy the window back before waking the
// parent; it was suspended, so nothing of its own changed meanwhile.
void vfork_set_stack_copy(Process* child, uint64_t orig, uint64_t copy, uint64_t len) {
    ProcGuard pg;
    for (int i = 0; i < 16; i++) {
        if (g_vfork_links[i].active && g_vfork_links[i].child == child) {
            g_vfork_links[i].orig_sp = orig;
            g_vfork_links[i].copy_sp = copy;
            g_vfork_links[i].copy_len = len;
            return;
        }
    }
}

}
bool g_vfork_copyfix = true;   // kurono.vfcopyfix=0 restores the old copy-back (a/b)
namespace lsx {
// bro this copy was eating firefox's env for weeks and i blamed firefox the whole time
static void vfork_copy_window(Process* pt, uint64_t dst, uint64_t src, uint64_t len) {
    if (!pt || !len) return;
    uint64_t as = pt->address_space;
    // the copy goes through the kernel's own view of the frame, where no page protection stops it:
    // the right to write and the frame are looked up in one mm section with it
    MmUserScope _um(as);
    for (uint64_t off = 0; off < len; ) {
        uint64_t dva = dst + off, sva = src + off;
        // a program picks the address of the child's stack: a page it may only read is not written, one
        // it shares gets its own frame first. a library mapped there was changed for everybody.
        {
            const uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, dva & ~0xFFFULL);
            if (!(fl & PTE_PRESENT) || !(fl & PTE_USER)) break;
            if (fl & PTE_COW) { if (!proc_ensure_user_page(pt, nullptr, dva)) break; }
            else if (!(fl & PTE_WRITABLE)) break;
        }
        uint64_t dphys = KernelVMM::QueryMappingInAddressSpace(as, dva & ~0xFFFULL);
        uint64_t sphys = KernelVMM::QueryMappingInAddressSpace(as, sva & ~0xFFFULL);
        if (!dphys || !sphys) break;
        // the parent stack copy must stop at the source page boundary too, as kurono.envwatch
        // caught. a chunk sized only by the destination read past the source frame into a
        // stranger and corrupts env strings. never write through a non-user mapping.
        if (g_vfork_copyfix) {
            uint64_t df = KernelVMM::QueryPageFlagsInAddressSpace(as, dva & ~0xFFFULL);
            uint64_t sf = KernelVMM::QueryPageFlagsInAddressSpace(as, sva & ~0xFFFULL);
            if (!(df & PTE_USER) || !(sf & PTE_USER)) break;
        }
        uint64_t n = PAGE_SIZE - (dva & 0xFFFULL);
        if (g_vfork_copyfix && n > PAGE_SIZE - (sva & 0xFFFULL)) n = PAGE_SIZE - (sva & 0xFFFULL);
        if (n > len - off) n = len - off;
        memcpy(PMM::PhysToVirt(dphys + (dva & 0xFFFULL)),
               (const void*)PMM::PhysToVirt(sphys + (sva & 0xFFFULL)), (size_t)n);
        off += n;
    }
}

// wake the suspended vfork parent of `child` (the child has execve'd or exited).
// returns true iff `child` was a registered vfork child.
}
bool g_vfork_fix = true;   // kurono.vforkfix=0: copy the window back even into a resumed parent, keep its poll registration (a/b)
namespace lsx {
// the parent goes to sleep, if the child has not left his memory yet. both under the lock the child
// takes his link with: a parent that did not sleep was "woken" in the wait4 he had come to meanwhile,
// and that returned its own call number
bool vfork_park(Process* child, Process* parent, bool on) {
    ProcGuard pg;
    for (int i = 0; i < 16; i++) {
        if (!g_vfork_links[i].active || g_vfork_links[i].child != child) continue;
        g_vfork_links[i].parked = on;
        if (on) { uint64_t sf; Scheduler::StateLock(&sf); Scheduler::SetLiveState(parent, Process_Blocked); parent->sleep_ticks = 0; Scheduler::StateUnlock(sf); }
        return true;
    }
    return false;
}
bool vfork_wake_parent(Process* child) {
    Process* p = nullptr;
    bool parked = false;
    uint64_t orig_sp = 0, copy_sp = 0, copy_len = 0;
    bool found = false;
    {
        ProcGuard pg;
        for (int i = 0; i < 16; i++) {
            if (g_vfork_links[i].active && g_vfork_links[i].child == child) {
                p = g_vfork_links[i].parent;
                orig_sp = g_vfork_links[i].orig_sp;
                copy_sp = g_vfork_links[i].copy_sp;
                copy_len = g_vfork_links[i].copy_len;
                parked = g_vfork_links[i].parked;
                g_vfork_links[i].active = false;   // the window copy runs unlocked
                found = true;
                break;
            }
        }
    }
    if (!found) return false;
    if (g_vfdbg) {
        SerialLogger::Log("[vfdbg] wake child="); SerialLogger::LogDec((int)child->pid);
        SerialLogger::Log(" parent="); SerialLogger::LogDec(p ? (int)p->pid : -1);
        SerialLogger::Log(" pst="); SerialLogger::LogDec(p ? (int)p->state : -1);
        SerialLogger::Log(" poncpu="); SerialLogger::LogDec(p ? (int)p->on_cpu : -1);
        SerialLogger::Log(" win="); SerialLogger::LogHex64(orig_sp);
        SerialLogger::Log("+"); SerialLogger::LogDec((int)copy_len);
        SerialLogger::Log(" cas="); SerialLogger::LogHex64(child->address_space);
        SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)SMP::CpuIndex());
        SerialLogger::Log("\r\n");
    }
    // copy the cloned stack back only into a parent still parked in the vfork. a parent
    // woken early is running on that stack, and overwriting its live frames corrupts the program.
    if (p && copy_len && ((parked && p->state == Process_Blocked) || !g_vfork_fix))
        vfork_copy_window(p, orig_sp, copy_sp, copy_len);
    if (p && p->state != Process_Blocked) {
        static uint32_t s_vf_early = 0;
        if (s_vf_early++ < 16) {
            SerialLogger::Log("[vfork] parent pid=");
            SerialLogger::LogDec((int)p->pid);
            SerialLogger::Log(" was not parked at the child's exec/exit (st=");
            SerialLogger::LogDec((int)p->state);
            SerialLogger::Log(g_vfork_fix ? "): stack window not copied back\r\n" : "): stack window COPIED BACK over a running parent (vforkfix=0)\r\n");
        }
    }
    // deferred promotion (multicore) - see futex_do_wake. single-owner
    // state transition under g_sched_lock.
    if (p && parked) {
        uint64_t sf; Scheduler::StateLock(&sf);
        if (wake_blocked_claim(p)) { p->sleep_ticks = 0; wake_publish_ready(p); }
        Scheduler::StateUnlock(sf);
    }
    return true;
}

// true iff `child` is a registered vfork child that has not execve'd yet.
bool vfork_is_child(Process* child) {
    ProcGuard pg;
    for (int i = 0; i < 16; i++)
        if (g_vfork_links[i].active && g_vfork_links[i].child == child) return true;
    return false;
}

int ls_slen(const char* s) {
    int n = 0; while (s && s[n]) n++; return n;
}

void ls_scpy(char* d, const char* s, int mx) {
    int i = 0;
    while (s && s[i] && i < mx - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

bool ls_seq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

bool ls_starts(const char* s, const char* prefix) {
    while (*prefix) {
        if (*s != *prefix) return false;
        s++; prefix++;
    }
    return true;
}

void ls_cat(char* d, const char* s, int mx) {
    int dl = ls_slen(d);
    int i = 0;
    while (s[i] && dl + i < mx - 1) { d[dl + i] = s[i]; i++; }
    d[dl + i] = 0;
}

// minimal int-to-ascii (decimal or hex, base 10/16) for /proc generation
void ls_itoa(int v, char* out, int base) {
    char tmp[24];
    int i = 0;
    bool neg = false;
    unsigned int uv;
    if (base == 10 && v < 0) { neg = true; uv = (unsigned int)(-v); }
    else uv = (unsigned int)v;
    if (uv == 0) tmp[i++] = '0';
    else while (uv && i < (int)sizeof(tmp)) {
        unsigned int d = uv % (unsigned int)base;
        tmp[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        uv /= (unsigned int)base;
    }
    int o = 0;
    if (neg) out[o++] = '-';
    while (i > 0) out[o++] = tmp[--i];
    out[o] = 0;
}

// substring test for the nss and psm profile db probes in sys_open, ftruncate, fcntl locks and sys_mmap.
// the probes look for the syscall behind firefox's NSS init failure ("Personal Security Manager" or the
// crypto SDR GetService failure).
bool probe_has(const char* s, const char* sub) {
    if (!s || !sub || !sub[0]) return false;
    for (int i = 0; s[i]; i++) {
        int j = 0;
        while (sub[j] && s[i + j] == sub[j]) j++;
        if (!sub[j]) return true;
    }
    return false;
}

// signal delivery at a syscall boundary: a pending signal fires only when the target
// crosses a syscall return. that is slower than linux but enough for musl's raise and
// kill. handlers are shared per group and masks per thread.



// signal-handler groups grow on demand in chunks of 64; a chunk is never freed or
// moved once published, so a LinuxSigGroup* stays valid for the life of the kernel.
// the first chunk is static; up to 16 chunks (1024 live processes with their own
// handler tables). a full table is logged once; the process then runs with default
// handlers, which is what lost busybox children their SIG_IGN of SIGTTOU.
static const int SIG_GROUP_CHUNK = 64;
static const int SIG_GROUP_CHUNKS = 16;
static LinuxSigGroup  g_siggroups0[SIG_GROUP_CHUNK];
static LinuxSigGroup* g_sgchunk[SIG_GROUP_CHUNKS] = { g_siggroups0 };
static volatile int   g_sg_cap = SIG_GROUP_CHUNK;   // published entries
Spinlock      g_sig_lock;
static inline LinuxSigGroup& SG(int i) { return g_sgchunk[i / SIG_GROUP_CHUNK][i % SIG_GROUP_CHUNK]; }

LinuxSigGroup* sig_group_for(Process* leader, bool create) {
    if (!leader) return nullptr;
    for (int round = 0; round < SIG_GROUP_CHUNKS; round++) {
        int cap;
        {
            SpinLockGuard g(g_sig_lock);
            cap = g_sg_cap;
            for (int i = 0; i < cap; i++)
                if (SG(i).used && SG(i).leader == leader) return &SG(i);
            if (!create) return nullptr;
            for (int i = 0; i < cap; i++)
                if (!SG(i).used) {
                    LinuxSigGroup& e = SG(i);
                    e.used = true;
                    e.leader = leader;
                    for (int s = 0; s < 64; s++) {
                        e.act[s].handler = 0; e.act[s].flags = 0;
                        e.act[s].restorer = 0; e.act[s].mask = 0;
                    }
                    return &e;
                }
        }
        // full: add a chunk, allocated outside the lock
        if (cap >= SIG_GROUP_CHUNK * SIG_GROUP_CHUNKS) break;
        LinuxSigGroup* c = (LinuxSigGroup*)KernelHeap::Alloc(sizeof(LinuxSigGroup) * SIG_GROUP_CHUNK);
        if (!c) break;
        memset(c, 0, sizeof(LinuxSigGroup) * SIG_GROUP_CHUNK);
        bool used = false;
        {
            SpinLockGuard g(g_sig_lock);
            if (g_sg_cap == cap) {
                g_sgchunk[cap / SIG_GROUP_CHUNK] = c;
                __atomic_store_n(&g_sg_cap, cap + SIG_GROUP_CHUNK, __ATOMIC_RELEASE);
                used = true;
            }
        }
        if (!used) KernelHeap::Free(c);   // another cpu grew it first: search again
    }
    {   // full: the caller runs with default handlers. say so once.
        static bool s_logged = false;
        if (!s_logged) { s_logged = true; SerialLogger::Log("[signal] handler group table full: a new process starts with default handlers\r\n"); }
    }
    return nullptr;
}

// the handler table helpers need one hold to find or create a group and update an
// entry. entries are copied under the lock, and the handler is stored last so the
// lock-free interrupt peek never pairs a new handler with an old restorer.
static LinuxSigGroup* sig_group_find_locked(Process* leader) {
    if (!leader) return nullptr;
    int cap = g_sg_cap;
    for (int i = 0; i < cap; i++)
        if (SG(i).used && SG(i).leader == leader) return &SG(i);
    return nullptr;
}

bool sig_action_get(Process* leader, int sig, LinuxSigaction* out) {
    if (!leader || !out || sig <= 0 || sig >= 64) return false;
    SpinLockGuard g(g_sig_lock);
    LinuxSigGroup* grp = sig_group_find_locked(leader);
    if (!grp) return false;
    *out = grp->act[sig];
    return true;
}

bool sig_action_set(Process* leader, int sig, const LinuxSigaction* in, LinuxSigaction* old_out) {
    if (!leader || !in || sig <= 0 || sig >= 64) return false;
    LinuxSigaction v = *in;
    // user bit -> kernel bit. KILL and STOP are taken out here, as on linux: a program in
    // a SIGSYS handler that blocks everything could not be killed.
    v.mask = sigset_from_user(in->mask) & ~((1ull << 9) | (1ull << 19));
    LinuxSigGroup* grp = sig_group_for(leader, true);   // create (allocates outside the lock)
    if (!grp) return false;
    SpinLockGuard g(g_sig_lock);
    // re-find under the lock: a concurrent sig_group_release between the create
    // and this hold would have recycled the slot.
    LinuxSigGroup* cur = sig_group_find_locked(leader);
    if (!cur) return false;   // the leader is being destroyed
    if (old_out) *old_out = cur->act[sig];
    // fields first, handler last (release): a lock-free reader that sees the new
    // handler sees the rest of the entry too.
    cur->act[sig].flags    = v.flags;
    cur->act[sig].restorer = v.restorer;
    cur->act[sig].mask     = v.mask;
    __atomic_store_n(&cur->act[sig].handler, v.handler, __ATOMIC_RELEASE);
    return true;
}

// SA_RESETHAND: clear the entry only if it still holds the handler we just ran,
// so a handler re-installed in between is not wiped.
bool sig_action_reset_if(Process* leader, int sig, uint64_t handler) {
    if (!leader || sig <= 0 || sig >= 64) return false;
    SpinLockGuard g(g_sig_lock);
    LinuxSigGroup* grp = sig_group_find_locked(leader);
    if (!grp || grp->act[sig].handler != handler) return false;
    grp->act[sig].flags = 0; grp->act[sig].restorer = 0; grp->act[sig].mask = 0;
    __atomic_store_n(&grp->act[sig].handler, (uint64_t)0, __ATOMIC_RELEASE);
    return true;
}

void sig_action_default(Process* leader, int sig) { sig_action_reset_if(leader, sig, 0); }

// force_sigsegv: the entry must become SIG_DFL whatever it held (reset_if only
// clears a matching handler, which is wrong here).
void sig_action_force_default(Process* leader, int sig) {
    if (!leader || sig <= 0 || sig >= 64) return;
    SpinLockGuard g(g_sig_lock);
    LinuxSigGroup* grp = sig_group_find_locked(leader);
    if (!grp) return;
    grp->act[sig].flags = 0; grp->act[sig].restorer = 0; grp->act[sig].mask = 0;
    __atomic_store_n(&grp->act[sig].handler, (uint64_t)0, __ATOMIC_RELEASE);
}

// posix execve reset, under one hold (the old body re-wrote a pointer that a
// concurrent release could have recycled).
void sig_action_exec_reset(Process* leader) {
    if (!g_sig_exec_reset || !leader) return;
    SpinLockGuard g(g_sig_lock);
    LinuxSigGroup* grp = sig_group_find_locked(leader);
    if (!grp) return;
    for (int sn = 0; sn < 64; sn++) {
        if (grp->act[sn].handler == 1) continue;   // SIG_IGN survives exec
        grp->act[sn].flags = 0; grp->act[sn].restorer = 0; grp->act[sn].mask = 0;
        __atomic_store_n(&grp->act[sn].handler, (uint64_t)0, __ATOMIC_RELEASE);
    }
}

// a vfork/posix_spawn child gets its own handler table on its first write: make
// sure it exists and copy the parent's under one hold.
bool sig_group_copy_for_child(Process* leader, Process* task) {
    if (!leader || !task || leader == task) return false;
    if (!sig_group_for(task, true)) return false;
    SpinLockGuard g(g_sig_lock);
    LinuxSigGroup* pg = sig_group_find_locked(leader);
    LinuxSigGroup* own = sig_group_find_locked(task);
    if (!pg || !own) return false;
    for (int sn = 0; sn < 64; sn++) own->act[sn] = pg->act[sn];
    return true;
}

// after execve, caught signals return to default and ignored ones stay ignored.
// without this, a program started from a shell kept the shell's handler address and
// took its first signal into the new image's read-only data.
}
bool g_sig_exec_reset = true;   // kurono.sigexecreset=0 skips the reset on exec (cases a and b).
bool g_kvfs_trunc = true;       // kurono.kvfstrunc=0: O_TRUNC / ftruncate ignored on kvfs files again (a/b)
bool g_vfsig_own = true;        // kurono.vfsigown=0: a vfork child's sigaction edits the parent's table again (a/b)
namespace lsx {
static void sig_exec_reset(Process* task) {
    sig_action_exec_reset(task);   // one g_sig_lock hold for the reset.
    ptimer_exec(task);             // posix timers die with the old image
    plim::exec_reset(task);
}

// release a group's handler table when its leader is destroyed, so a recycled
// Process* can't inherit stale handlers.
static void sig_group_release(Process* leader) {
    if (!leader) return;
    SpinLockGuard g(g_sig_lock);
    int cap = g_sg_cap;
    for (int i = 0; i < cap; i++)
        if (SG(i).used && SG(i).leader == leader) {
            SG(i).used = false; SG(i).leader = nullptr;
        }
}

// rt_sigsuspend: the temporary mask is installed in sig_blocked while the call waits; the
// real mask of the caller is parked here and put back (saved into the sigframe, so
// rt_sigreturn restores it) when the signal is delivered. indexed by LinuxProcess slot.
bool     g_ss_valid[LINUX_MAX_PROCS];
uint64_t g_ss_old[LINUX_MAX_PROCS];
bool     g_ss_parked[LINUX_MAX_PROCS];    // a sigsuspend parked; restart reads the stash
uint64_t g_ss_park_old[LINUX_MAX_PROCS];

// sigaltstack: the alternate signal stack per thread, in a side table keyed by
// the thread's Process* plus its address space (an exec or a recycled struct gets
// a new address space, so a stale entry never matches; a CLONE_VM thread is a
// different Process* and starts without one, as on linux).
struct SigAltStack { Process* task; uint64_t as; uint64_t sp; uint64_t size; uint32_t flags; };
// one per thread that set one, the whole system. 128 were not enough: an entry goes
// with its task struct, about two seconds after the end, so a hundred short programs
// filled it, sigaltstack failed and signals went to the normal stack. an ended task's
// entry is taken over now when it is full.
static const int      SIG_ALT_MAX = 2048;
static int            g_sigalt_hi = 0;      // entries ever used: the searches stop there
static SigAltStack    g_sigalt[SIG_ALT_MAX];
static Spinlock       g_sigalt_lock;

bool sigalt_get(Process* task, uint64_t* sp, uint64_t* size, uint32_t* flags) {
    if (!task) return false;
    SpinLockGuard g(g_sigalt_lock);
    for (int i = 0; i < g_sigalt_hi; i++)
        if (g_sigalt[i].task == task && g_sigalt[i].as == task->address_space) {
            *sp = g_sigalt[i].sp; *size = g_sigalt[i].size; *flags = g_sigalt[i].flags;
            return true;
        }
    return false;
}
// size 0 removes the entry. returns false when the table is full.
bool sigalt_set(Process* task, uint64_t sp, uint64_t size, uint32_t flags) {
    if (!task) return false;
    SpinLockGuard g(g_sigalt_lock);
    int freei = -1;
    for (int i = 0; i < SIG_ALT_MAX && (i < g_sigalt_hi || freei < 0); i++) {
        if (g_sigalt[i].task == task) {
            if (!size) { g_sigalt[i].task = nullptr; return true; }
            g_sigalt[i].as = task->address_space; g_sigalt[i].sp = sp;
            g_sigalt[i].size = size; g_sigalt[i].flags = flags;
            return true;
        }
        if (freei < 0 && (!g_sigalt[i].task || g_sigalt[i].task->state == Process_Terminated)) freei = i;
    }
    if (!size) return true;
    if (freei < 0) return false;
    if (freei >= g_sigalt_hi) g_sigalt_hi = freei + 1;
    g_sigalt[freei].task = task; g_sigalt[freei].as = task->address_space;
    g_sigalt[freei].sp = sp; g_sigalt[freei].size = size; g_sigalt[freei].flags = flags;
    return true;
}
static void sigalt_release(Process* task) {
    if (!task) return;
    SpinLockGuard g(g_sigalt_lock);
    for (int i = 0; i < g_sigalt_hi; i++)
        if (g_sigalt[i].task == task) g_sigalt[i].task = nullptr;
}
bool sigalt_on(uint64_t rsp, uint64_t sp, uint64_t size) {
    return rsp > sp && rsp - sp <= size;
}

// a corrupt rt sigframe: make SIGSEGV fatal (default action, unblocked) and post
// it, so the syscall-exit boundary kills the group. linux force_sigsegv.
}
namespace lsx {

}
namespace lsx {

// a per-task record for an interruptible sleep. the remaining time pointer and
// flag live here because the process struct must not grow, and only this table
// marks the sleeping flag.
}
namespace lsx {
int g_sleep_hi = 0;
SleepWait g_sleep_waits[SLEEP_WAIT_MAX];
Spinlock  g_sleep_wait_lock;

void proc_lockcheck_register() {
    LockCheck::Register((const void*)&g_sigalt_lock, LockCheck::RANK_SIG, "sigalt");
    LockCheck::Register((const void*)&g_sleep_wait_lock, LockCheck::RANK_SIG, "sleepw");
}

// post a pending signal bit onto a target thread (LinuxProcess). signals 1..63. gc waiting on a thread
// waiting on the gc.
}
bool g_futex_sig = true;   // kurono.futexsig=0
void LinuxSyscall::SetNextProcessCwd(const char* cwd) {
    // g_next_cwd is consumed by an elided fork's claim, so the writer takes the same lock. a user fork must
    // not take a kernel launch's cwd.
    ProcGuard pg;
    int i = 0;
    if (cwd) while (cwd[i] && i < LINUX_PATH_MAX - 1) { g_next_cwd[i] = cwd[i]; i++; }
    g_next_cwd[i] = 0;
}
namespace lsx {

// free the linux slots of tasks that were killed and reaped without running the exit
// syscall. they leaked slots, and a few crashed firefoxes later clone returned out of
// memory. exited threads waiting for a slot are swept here.
}
uint32_t g_retire_pending_dbg = 0;   // census: exits waiting to retire
namespace lsx {
void retire_sweep();
static void retire_note(Process* t) {
    if (!t) return;
    // no sweep from here any more: an elided exit may call this without kls, and
    // the sweep retires tasks (takes the scheduler locks). ReapTick sweeps.
    ProcGuard pg;
    if (g_retire_n < 512) { g_retire_ms[g_retire_n] = Timer::GetRealMs64(); g_retire_ring[g_retire_n++] = t; }
    g_retire_pending_dbg = g_retire_n;
}
void retire_sweep() {
    // 50 ms after its exit syscall a thread is long off its cpu (the exit path
    // is microseconds); RetireExitedThread still refuses any cpu's current.
    uint64_t now = Timer::GetRealMs64();
    Process* due[512];
    char* cf[CMDLINE_RETIRE_CAP];
    int nd = 0, nc = 0;
    {
        ProcGuard pg;
        for (uint32_t i = 0; i < g_retire_n && nd < 512; i++)
            if (now - g_retire_ms[i] >= 50) due[nd++] = g_retire_ring[i];
        // remove due cmdline buffers from the retire list while still under the
        // proc lock so a concurrent push that frees the oldest cannot free one
        // that this sweep is about to free too
        int wc = 0;
        for (int i = 0; i < g_cmdline_retire_n; i++) {
            if (now - g_cmdline_retire_ms[i] >= CMDLINE_RETIRE_MS) {
                if (nc < CMDLINE_RETIRE_CAP) cf[nc++] = g_cmdline_retire[i];
            } else {
                g_cmdline_retire[wc] = g_cmdline_retire[i];
                g_cmdline_retire_ms[wc] = g_cmdline_retire_ms[i];
                wc++;
            }
        }
        g_cmdline_retire_n = wc;
    }
    bool ok[512];
    for (int k = 0; k < nd; k++) ok[k] = Scheduler::RetireExitedThread(due[k]);
    if (nc) {
        // the /proc cmdline reader now takes ProcGuard too, so the free rule is
        // the same lock (not kls): no reader can be copying a buffer we free.
        // proc(2) -> heap(11) is ordered (cmdline_retire_push_locked does it).
        ProcGuard pg;
        for (int k = 0; k < nc; k++) KernelHeap::Free(cf[k]);
    }
    {
        ProcGuard pg;
        int w = 0;
        for (uint32_t i = 0; i < g_retire_n; i++) {
            bool drop = false;
            for (int k = 0; k < nd && !drop; k++)
                if (ok[k] && g_retire_ring[i] == due[k]) drop = true;
            if (drop) continue;
            g_retire_ring[w] = g_retire_ring[i];
            g_retire_ms[w] = g_retire_ms[i];
            w++;
        }
        g_retire_n = w;
        g_retire_pending_dbg = g_retire_n;
    }
}

// sched=2 heartbeat: retry the record destroys DestroyProcess deferred because
// the record's task was still on a cpu or claimable. Runs from ReapTick.
static void reap_deferred_records() {
    if (!__atomic_load_n(&g_proc_destroy_n, __ATOMIC_RELAXED)) return;
    static int idxs[LINUX_MAX_PROCS];            // the heartbeat is the only caller
    static Process* told_task[LINUX_MAX_PROCS];
    int n = 0;
    {
        ProcGuard pg;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            if (!g_proc_destroy_deferred[i]) continue;
            LinuxProcess* p = LinuxSyscall::GetProcess(i);
            if (!p || g_proc_gen[i] != g_proc_destroy_defgen[i]) {
                // slot already gone (or reused by a new record): drop the marker
                g_proc_destroy_deferred[i] = 0;
                __atomic_sub_fetch(&g_proc_destroy_n, 1u, __ATOMIC_RELAXED);
                continue;
            }
            const bool told = g_proc_destroy_deferred[i] == 2;      // claimed by a wait already, see reap_must_wait_locked
            if ((g_proc_reaping[i] && !told) || g_proc_exiting[i]) continue;   // an owner has it; retry later
            if (Scheduler::TaskMayUseRecord(p->task)) continue;     // still busy; retry later
            told_task[n] = told ? p->task : nullptr;
            if (told) p->task = nullptr;
            g_proc_destroy_deferred[i] = 0;
            __atomic_sub_fetch(&g_proc_destroy_n, 1u, __ATOMIC_RELAXED);
            g_proc_reaping[i] = 1;
            idxs[n++] = i;
        }
    }
    for (int k = 0; k < n; k++) {
        LinuxProcess* p = told_task[k] ? LinuxSyscall::GetProcess(idxs[k]) : nullptr;
        if (p) {   // what the wait left out
            release_dead_thread_records(p, told_task[k]);
            sig_group_release(told_task[k]);
            Scheduler::ReapProcess(told_task[k]);
        }
        destroy_process_body(idxs[k]);
    }
}

// sched=2 heartbeat (the scheduler kernel proc, under its kls section): retire
// exited threads even when no clone comes along to sweep them.
// init's job: reap exited process leaders whose parent is gone (ppid 1, set when
// the parent was destroyed). a launcher-run app (ppid 0) is still its launcher's to
// tear down. runs under kls from the heartbeat, like the wait paths.
static void orphan_sweep() {
    int idxs[LINUX_MAX_PROCS];
    Process* tasks[LINUX_MAX_PROCS];
    int n = 0;
    {
        ProcGuard pg;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* p = LinuxSyscall::GetProcess(i);
            if (!p || !p->exited || p->ppid != 1 || !p->task) continue;
            Process* t = p->task;
            // a pre-exec vfork child that exited keeps its record for its parent;
            // if the parent is gone (ppid==1) init reaps it like a zombie. its task
            // still shares the (dead) group's AS, so DestroyProcess skips the AS.
            if ((t->is_thread() && !g_proc_vfork_zombie[i]) || t->state != Process_Terminated) continue;
            if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) continue;
            if (Scheduler::TermCheck() && Scheduler::TaskMayUseRecord(t)) continue;
            if (g_proc_reaping[i] || g_proc_exiting[i]) continue;
            g_proc_reaping[i] = 1;
            p->task = nullptr;
            idxs[n] = i; tasks[n] = t; n++;
        }
    }
    for (int k = 0; k < n; k++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(idxs[k]);
        if (!p) continue;
        release_dead_thread_records(p, tasks[k]);
        sig_group_release(tasks[k]);
        Scheduler::ReapProcess(tasks[k]);
        destroy_process_body(idxs[k]);
    }
}

}
void LinuxSyscall::ReapTick() {
    fd_path_reap(4096);   // drain expired FdLongPath garbage even when idle; bounded per heartbeat
    fdt_reap();           // and destroyed fd tables past their 2 s grace
    scm_reap();           // files of dropped unix socket messages
    lsx::mm_proof_tick();
    Scheduler::CheckRunBits();
    lsx::pc_tick();
    lsx::proc_close_again_tick();
    reap_deferred_records();   // C: retry record destroys deferred off a busy task
    {   // [fdslots]: the kernel wide slots that are taken and the flush rounds of the last 10 s, when either moved
        static uint64_t s_at = 0, s_last = ~0ull, s_fc = 0, s_fi = 0;
        const uint64_t now = Timer::GetRealMs64();
        if (now - s_at >= 10000) {
            int ep, ev, tm, blk; event_fd_counts(&ep, &ev, &tm, &blk);
            const uint64_t k = (uint64_t)ep | (uint64_t)ev << 16 | (uint64_t)tm << 32 | (uint64_t)blk << 48;
            uint64_t fc, fi; uint32_t fl, fm; SMP::FlushSpaceStats(&fc, &fi, &fl, &fm);
            const uint64_t dt = s_at ? now - s_at : 10000;
            if (k != s_last || fi - s_fi > 500) {
                s_last = k;
                SerialLogger::Log("[fdslots] epoll="); SerialLogger::LogDec(ep);
                SerialLogger::Log(" eventfd="); SerialLogger::LogDec(ev);
                SerialLogger::Log(" timerfd="); SerialLogger::LogDec(tm);
                SerialLogger::Log(" blockdev="); SerialLogger::LogDec(blk);
                SerialLogger::Log(" | tlb: spaces/s="); SerialLogger::LogDec((int)((fc - s_fc) * 1000 / dt));
                SerialLogger::Log(" ipis/s="); SerialLogger::LogDec((int)((fi - s_fi) * 1000 / dt));
                SerialLogger::Log(" total="); SerialLogger::LogDec((int)fc);
                SerialLogger::Log(" ipis="); SerialLogger::LogDec((int)fi);
                SerialLogger::Log(" wait_ms="); SerialLogger::LogDec((int)(g_sf_wait_us / 1000));
                SerialLogger::Log(" late="); SerialLogger::LogDec((int)fl);
                SerialLogger::Log(" max_us="); SerialLogger::LogDec((int)fm);
                SerialLogger::Log("\r\n");
            }
            s_at = now; s_fc = fc; s_fi = fi;
        }
    }
    if (!Scheduler::SchedV2()) return;
    retire_sweep();
    orphan_sweep();
}
namespace lsx {

}
int LinuxSyscall::ReapDeadSlots() {
    int idxs[LINUX_MAX_PROCS];
    int n = 0;
    {
        ProcGuard pg;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* p = GetProcess(i);
            if (!p || !p->task || i == current_proc) continue;
            Process* t = p->task;
            // threads only: a killed process slot keeps its exit status for the
            // parent's wait, and a launcher's leader slot is torn down by the
            // launcher itself (userspace.cpp) - reclaiming it here could hand the
            // index out twice.
            if (!t->is_thread()) continue;
            if (t->state != Process_Terminated || t->reaped != 1) continue;
            if (Scheduler::TermCheck() && Scheduler::TaskMayUseRecord(t)) continue;
            if (g_proc_reaping[i] || g_proc_exiting[i]) continue;
            g_proc_reaping[i] = 1;   // claim so no elided wait4 races it
            idxs[n++] = i;
        }
    }
    for (int k = 0; k < n; k++) destroy_process_body(idxs[k]);
    return n;
}
namespace lsx {

// the argv vector a process was started with, NUL-joined, for /proc/<pid>/cmdline.
// side table on purpose: struct Process must not grow, and this keeps the
// linux process record's layout stable across kernel versions.
char*    g_proc_cmdline[LINUX_MAX_PROCS];
uint32_t g_proc_cmdline_len[LINUX_MAX_PROCS];

int proc_slot_of(const LinuxProcess* p) {
    if (!p) return -1;
    for (int i = 0; i < LINUX_MAX_PROCS; i++)
        if (LinuxSyscall::GetProcess(i) == p) return i;
    return -1;
}

// the /proc/<pid>/cmdline reader runs under kls only, while proc_store_cmdline /
// proc_copy_cmdline / the retire free swap this pointer+len pair under ProcGuard:
// copy the bytes under the same lock so the kls-only reader can never pair a new
// pointer with an old (longer) length.
int proc_cmdline_snapshot(int slot, char* dst, int max) {
    if (slot < 0 || slot >= LINUX_MAX_PROCS || !dst || max <= 0) return 0;
    ProcGuard pg;
    char* b = g_proc_cmdline[slot];
    uint32_t n = g_proc_cmdline_len[slot];
    if (!b || !n) return 0;
    if ((int)n > max) n = (uint32_t)max;
    for (uint32_t i = 0; i < n; i++) dst[i] = b[i];
    return (int)n;
}

static void proc_store_cmdline(LinuxProcess* p, const char* const* argv) {
    int slot = proc_slot_of(p);
    if (slot < 0) return;
    char* buf = nullptr;
    uint32_t at = 0;
    if (argv && argv[0]) {
        uint32_t total = 0;
        for (int i = 0; argv[i] && i < 128; i++) {
            const char* s = argv[i];
            uint32_t n = 0;
            while (s[n]) n++;
            total += n + 1;
            if (total >= 4096) { total = 4096; break; }
        }
        if (total) {
            buf = (char*)KernelHeap::Alloc(total);
            if (buf) {
                for (int i = 0; argv[i] && i < 128 && at < total; i++) {
                    const char* s = argv[i];
                    while (*s && at < total) buf[at++] = *s++;
                    if (at < total) buf[at++] = 0;
                }
                if (at && buf[at - 1] != 0) { if (at < total) buf[at++] = 0; else buf[total - 1] = 0; }
            }
        }
    }
    ProcGuard pg;
    cmdline_retire_push_locked(slot);   // the old buffer outlives a /proc read
    g_proc_cmdline[slot] = buf;
    g_proc_cmdline_len[slot] = at;
}

// caller holds ProcGuard (fork's fill copies the parent's argv under its snapshot
// guard); the exported wrapper takes it.
static void proc_copy_cmdline_locked(LinuxProcess* dst, const LinuxProcess* src) {
    int ds = proc_slot_of(dst);
    int ss = proc_slot_of(src);
    if (ds < 0) return;
    cmdline_retire_push_locked(ds);   // the old buffer outlives a /proc read
    if (ss < 0 || !g_proc_cmdline[ss] || !g_proc_cmdline_len[ss]) return;
    uint32_t n = g_proc_cmdline_len[ss];
    char* buf = (char*)KernelHeap::Alloc(n);
    if (!buf) return;
    for (uint32_t i = 0; i < n; i++) buf[i] = g_proc_cmdline[ss][i];
    g_proc_cmdline[ds] = buf;
    g_proc_cmdline_len[ds] = n;
}

}
namespace lsx {
void proc_copy_cmdline(LinuxProcess* dst, const LinuxProcess* src) {
    ProcGuard pg;
    proc_copy_cmdline_locked(dst, src);
}
}
void LinuxSyscall::SetProcessCmdline(int pid_idx, const char* const* argv) {
    if (pid_idx < 0 || pid_idx >= LINUX_MAX_PROCS) return;
    proc_store_cmdline(&procs[pid_idx], argv);
}
namespace lsx {

static uint32_t g_next_lpid = 100;
static uint32_t alloc_lpid(int slot) {
    for (int tries = 0; tries < 70000; tries++) {
        uint32_t pid = g_next_lpid++;
        if (g_next_lpid >= 32768u) g_next_lpid = 100;
        bool used = false;
        for (int j = 0; j < LINUX_MAX_PROCS && !used; j++) {
            LinuxProcess* q = LinuxSyscall::GetProcess(j);
            if (j != slot && q && q->pid == pid) used = true;
        }
        if (!used) return pid;
    }
    return (uint32_t)(slot + 100);
}

// umask(2): per process now, and applied to new files and directories. it was
// one global value nobody applied, so every file came out 0666 and every
// directory 0777 (world-writable)
}
int LinuxSyscall::Umask(uint32_t m) {
    LinuxProcess* p = Current();
    int s = p ? (int)(p - procs) : -1;
    if (s < 0 || s >= LINUX_MAX_PROCS) return 022;
    ProcGuard pg;
    uint16_t old = g_proc_umask[s];
    g_proc_umask[s] = (uint16_t)(m & 0777);
    return old;
}
namespace lsx {
uint32_t apply_umask(LinuxProcess* p, uint32_t mode) {
    if (!g_umask_on || !p) return mode;
    int s = LinuxSyscall::SlotOf(p);
    ProcGuard pg;
    return (s >= 0) ? (mode & ~(uint32_t)g_proc_umask[s]) : mode;
}

}
int LinuxSyscall::SlotOf(const LinuxProcess* p) {
    if (!p || p < procs || p >= procs + LINUX_MAX_PROCS) return -1;
    return (int)(p - procs);
}
namespace lsx {

}
int LinuxSyscall::CreateProcess(const char* name, uint32_t uid, uint32_t gid) {
    bool swept = false;
    retire_sweep();   // exited threads give back their live-task cap slots
retry_slot:
    int i = -1;
    uint32_t new_pid = 0;
    uint32_t par_pid = 0, par_sid = 0, par_pgid = 0;
    bool have_parent = false;
    uint16_t inherited_umask = 022;
    uint8_t  inherited_appprof = 0;
    {
        ProcGuard pg;
        for (int j = 0; j < (int)Limits::Cap(Limits::LPROCS); j++) {
            if (!procs[j].active && !g_proc_claimed[j]) {
                g_proc_claimed[j] = 1; g_proc_claim_fds[j] = nullptr; i = j;
                if (j >= g_proc_hi) __atomic_store_n(&g_proc_hi, j + 1, __ATOMIC_RELEASE);
                Limits::Used(Limits::LPROCS, (uint32_t)j + 1);
                break;
            }
        }
        if (i >= 0) {
            // linux pids start at 100 and count up, wrapping below 32768, and never reuse a pid
            // still in the table. kurono.pidmono=0 restores the slot+100 scheme, where the next
            // process could get the pid of the one just reaped.
            new_pid = g_pid_mono ? alloc_lpid(i) : (uint32_t)(i + 100);
            LinuxProcess* up = Current();
            int us = up ? (int)(up - procs) : -1;
            if (us >= 0 && us < LINUX_MAX_PROCS && us != i) {
                inherited_umask = g_proc_umask[us];
                inherited_appprof = g_proc_appprof[us];
                have_parent = true;
                par_pid  = up->pid;
                par_sid  = up->sid;
                par_pgid = up->pgid;
                // fork's child belongs to the parent's THREAD GROUP, so ppid is
                // the group leader's pid, not the forking thread's. deriving it
                // here (instead of after publish in sys_fork) means a wait4 that
                // sees the published record already matches it.
                Process* lt = up->task ? region_owner(up->task) : nullptr;
                int li = lt ? find_process_index_by_task(lt) : -1;
                LinuxProcess* lp = li >= 0 ? LinuxSyscall::GetProcess(li) : nullptr;
                if (lp && lp != up) par_pid = lp->pid;
            }
        }
    }
    if (i < 0) { if (!swept) { swept = true; if (ReapDeadSlots() > 0) goto retry_slot; } Limits::Full(Limits::LPROCS); return -1; }

    LinuxProcess* p = &procs[i];
    memset(p, 0, sizeof(LinuxProcess));
    g_proc_cmdline[i] = nullptr; g_proc_cmdline_len[i] = 0;   // side table, fresh slot
    g_proc_umask[i] = have_parent ? inherited_umask : 022;
    g_proc_appprof[i] = have_parent ? inherited_appprof : 0;
    if (g_proc_appprof[i]) AppSandbox::NoteProcess(g_proc_appprof[i]);
    g_ss_parked[i] = false; g_ss_valid[i] = false;   // no stale sigsuspend mask in a reused slot
    AdminGate::ForgetProcess(i);   // a reused slot never inherits a grant
    // heap-allocate this slot's fd table (the struct now holds a pointer, not
    // an inline array). a CLONE_FILES thread re-points this at its leader's
    // table below so threads share fds. NOTE: not freed on exit yet -- a
    // small bounded leak; refcounted free is a follow-up.
    p->fds = fdt_alloc();   // header + table, see FdTabHdr
    if (!p->fds) { ProcGuard pg; g_proc_claimed[i] = 0; return -1; }
    {   // limits and prctl state come from the creating process
        Process* ct = Scheduler::GetCurrentProcess();
        LinuxProcess* up = (have_parent && ct && ct->is_user()) ? Current() : nullptr;
        plim::slot_init(i, up ? plim::leader_slot(up) : -1, p->fds);
        lsx::seccomp_slot_init(i, up ? LinuxSyscall::SlotOf(up) : -1);
    }
    { ProcGuard pg; g_proc_claim_fds[i] = p->fds; }   // the claim owns this table
    p->pid = new_pid;
    p->ppid = have_parent ? par_pid : 1;
    p->uid = uid;
    p->gid = gid;
    p->euid = uid;
    p->egid = gid;
    ls_scpy(p->cwd, g_next_cwd[0] ? g_next_cwd : "/", sizeof(p->cwd));
    g_next_cwd[0] = 0;
    ls_scpy(p->name, name, sizeof(p->name));
    p->brk_base = LINUX_BRK_INITIAL;
    p->brk_current = LINUX_BRK_INITIAL;
    p->brk_max = LINUX_BRK_MAX;
    p->exited = false;
    p->exit_code = -1;
    p->task = nullptr;
    p->signal_mask = 0;
    p->pending_signals = 0;
    p->sig_pending = 0;   // a bit posted to the exited record of this slot must not reach the new process

    // session/pgrp: child inherits from parent; otherwise it's its own
    // session leader so getsid()/getpgid() return real values.
    if (have_parent) {
        p->sid  = par_sid  ? par_sid  : p->pid;
        p->pgid = par_pgid ? par_pgid : p->pid;
    } else {
        p->sid  = p->pid;
        p->pgid = p->pid;
    }
    p->ctty_pgrp = (int)p->pgid;
    p->is_session_leader = (p->sid == p->pid);

    // initialize file descriptors
    for (int j = 0; j < LINUX_MAX_FDS; j++)
        p->fds[j].open = false;
    InitStdFds(p);
    g_job_stopped[i] = 0; g_job_stopsig[i] = 0; g_job_report[i] = 0; g_wait_opts[i] = 0;
    apply_launch_ctx(p);   // a kernel proc's launch: new session, terminal / capture stdio

    // publish last. a reader that sees active=true sees the whole record. fork and clone set the per-cpu
    // defer flag and publish themselves after they fill task and fds, so a half built record
    // is never visible.
    {
        ProcGuard pg;
        uint32_t dc = SMP::CpuIndex(); if (dc >= SMP_MAX_CPUS) dc = 0;
        if (!g_proc_defer_pub[dc]) proc_publish_slot_locked(i, p);
    }

    {
        uint32_t tc = SMP::CpuIndex(); if (tc >= SMP_MAX_CPUS) tc = 0;
        g_proc_is_thread[i] = g_proc_thread_new[tc] && !threadlog_on() ? 1 : 0;
        g_proc_tg[i] = g_proc_thread_new[tc] ? 1 : 0;
        g_lead_code[i] = 0;
    }
    if (g_proc_is_thread[i]) {
        __atomic_add_fetch(&g_threads_made, 1u, __ATOMIC_RELAXED);
        return i;
    }

    SerialLogger::Log("[LinuxSyscall] Created process: ");
    SerialLogger::Log(name);
    SerialLogger::Log(" pid=");
    SerialLogger::LogDec((int)p->pid);
    SerialLogger::Log("\r\n");

    char detail[64];
    char num[24];
    detail[0] = 0;
    ls_cat(detail, "uid=", sizeof(detail));
    ls_itoa((int)uid, num, 10);
    ls_cat(detail, num, sizeof(detail));
    ls_cat(detail, " gid=", sizeof(detail));
    ls_itoa((int)gid, num, 10);
    ls_cat(detail, num, sizeof(detail));
    RuntimeLog::LogProcessEvent(p->name, (int)p->pid, "created", detail);

    return i;
}
namespace lsx {

static void shm_report_outlived(uint32_t pid, const char* comm);
}
bool g_exit_fds = true;   // kurono.exitfds=0: epoll, eventfd and timerfd slots stay taken after a process death
namespace {
// close(2) of an inet socket runs under kls, so the exit sweeps do too
static void inet_exit_close(int bfd) {
    bool need = !LinuxSyscall::KlsHeldHere();
    if (need) kls_lock();
    LinuxNetBridge::Close(bfd);
    if (need) kls_unlock();
}
// give back whatever the table still names and close its entries
static void fd_table_empty(LinuxProcess* p, LinuxFd* t, bool fds_shared, int* memfd_slots, int* memfd_n) {
    for (int i = 0; t && t != g_dead_fds && i < LINUX_MAX_FDS; i++) {
        if (t[i].open) {
            lsx::ofile_release(t[i].ofile);
            t[i].ofile = 0;
            // a thread record on a shared table wipes every entry below (open = false), so its
            // memfd slots must be released here too. collecting only for the last owner would never
            // release them: one empty allocation fd slot per launch, plus any unpinned backing.
            if (t[i].type == LFD_MEMFD && memfd_slots)
                memfd_slots[(*memfd_n)++] = t[i].backend_fd;
            // kvfs handles are released here at exit. the table is global, shared by every process, so a session
            // that runs tools would exhaust it.
            if (t[i].type == LFD_KVFS && t[i].backend_fd >= 0 && !fds_shared && !g_cc_nokvfs_destroy)
                kvfs_release(t[i].backend_fd);
            if (t[i].type == LFD_EXT4)
                ext4_release(t[i].backend_fd);
            // sever sockets and pipes at process death too: a dead child's pipe must deliver POLLHUP
            // to its parent right away, not after the parent's 4 s poll timeout. refcounted, so
            // shared fds only sever on the last holder.
            else if ((t[i].type == LFD_SOCKET || t[i].type == LFD_PIPE) &&
                     t[i].backend_fd >= 0)
                UnixSocket::Close(t[i].backend_fd);
            else if (t[i].type == LFD_INET)
                inet_exit_close(t[i].backend_fd);
            else if (t[i].type == LFD_NETLINK)
                lsnet::Release(t[i].backend_fd);
            else if (lfd_is_pty(&t[i]) && !fds_shared) {
                // a last master reference hangs the session up. TtyHangupSession walks procs[] and posts signals. a
                // user task's wait4, waitid and exit_group reap through here with no lock held, so they get the same
                // serialization the sys_exit sweep has. kernel process reapers are not serialized this way.
                Process* ct = Scheduler::GetCurrentProcess();
                bool need = !LinuxSyscall::KlsHeldHere() && ct && ct->is_user();
                if (need) kls_lock();
                pty_fd_release(&t[i]);
                if (need) kls_unlock();
            }
            else if ((t[i].type == LFD_DRM || t[i].type == LFD_DMABUF || t[i].type == LFD_SYNCFILE) && !fds_shared)
                DriDev::FdClose(p, &t[i]);
            else if (t[i].type == LFD_KCAST && !fds_shared)
                KCast::Close(&t[i]);
            else if (t[i].type == LFD_V4L && !fds_shared)
                VideoDev::Close(&t[i]);
            else if (g_exit_fds) event_fd_release(&t[i]);
            // kvfs fds closed similarly
            fd_release_path(&t[i]);
            t[i].open = false;
        }
    }
}
// a whole table that nobody names any more
static void fd_table_drop(LinuxProcess* p, LinuxFd* t) {
    int* ms = (int*)KernelHeap::Alloc(sizeof(int) * LINUX_MAX_FDS);
    int mn = 0;
    fd_table_empty(p, t, false, ms, &mn);
    flock_release_table(t);
    fdt_free(t);
    for (int i = 0; i < mn; i++) shm_maybe_release(ms[i]);
    if (ms) KernelHeap::Free(ms);
}
// the body requires the slot to be claimed (g_proc_reaping), so another reaper
// and an elided wait4 skip it. publishes active=false LAST.
static void destroy_process_body(int pid_idx) {
    LinuxProcess* p = LinuxSyscall::GetProcess(pid_idx);
    if (!p) { ProcGuard pg; g_proc_reaping[pid_idx] = 0; return; }

    char detail[64];
    char num[24];
    detail[0] = 0;
    ls_cat(detail, "exit_code=", sizeof(detail));
    ls_itoa(p->exit_code, num, 10);
    ls_cat(detail, num, sizeof(detail));
    if (g_proc_is_thread[pid_idx]) g_proc_is_thread[pid_idx] = 0;
    else RuntimeLog::LogProcessEvent(p->name, (int)p->pid, "destroyed", detail);

    // a CLONE_FILES thread shares the leader's table: only the last owner may release
    // kvfs handles, so a thread exit never closes files the leader still uses.
    bool fds_shared = false, fds_live = false;
    {
        ProcGuard pg;
        for (int q = 0; q < LINUX_MAX_PROCS; q++) {
            LinuxProcess* qp = LinuxSyscall::GetProcess(q);
            if (q == pid_idx || !qp || qp->fds != p->fds) continue;
            fds_shared = true;
            // somebody who can still run uses the table: it is his, the last one empties it.
            if (g_exit_fds && (g_reap_busy || !qp->exited) && qp->task && qp->task != p->task &&
                (g_reap_busy ? Scheduler::TaskMayUseRecord(qp->task) : qp->task->state != Process_Terminated)) { fds_live = true; break; }
            if (!g_exit_fds) break;
        }
    }

    const bool tab_shared = fds_shared;   // the table itself goes with the last record that names it
    // item 6: memfd slots this table held, checked for release once it is gone.
    int* memfd_slots = (int*)KernelHeap::Alloc(sizeof(int) * LINUX_MAX_FDS);
    int memfd_n = 0;
    plim::charge_parent(pid_idx);
    // every holder is dead here, so whoever comes first gives everything back once and the
    // entry is closed below. slots that only close() gave back would otherwise stay taken
    // for good: 16 dead processes could exhaust the 32 epoll slots and every start would fail.
    if (g_exit_fds) fds_shared = false;
    if (!fds_live) fd_table_empty(p, p->fds, fds_shared, memfd_slots, &memfd_n);
    // p->task may already be a recycled struct (see below): then it is someone else's.
    bool task_reused = false;
    Process* task_gone = nullptr;
    {
        ProcGuard pg;
        if (p->task)
            for (int q = 0; q < LINUX_MAX_PROCS && !task_reused; q++) {
                LinuxProcess* qp = LinuxSyscall::GetProcess(q);
                if (q != pid_idx && qp && qp->task == p->task) task_reused = true;
            }
        if (!task_reused) task_gone = p->task;
        // orphans go to init: the children of a process that is gone get ppid 1, so the
        // reap tick collects them once they exit. nothing waited for them before, so
        // every terminal window left its shell behind as a zombie with its address
        // space, region table and fds (memcensus: 8 runs, 8 exited records).
        if (p->pid > 1 && !(p->task && p->task->is_thread() && !task_reused)) {
            for (int q = 0; q < LINUX_MAX_PROCS; q++) {
                LinuxProcess* qp = LinuxSyscall::GetProcess(q);
                if (q != pid_idx && qp && qp->ppid == p->pid) qp->ppid = 1;
            }
        }
    }
    if (task_gone) VideoDev::TaskGone(task_gone);
    if (DriDev::Enabled() && task_gone) DriDev::TaskGone(task_gone);   // abandon a request this thread was parked in
    // release a signal-handler group only while the process still points at its own task.
    // the scheduler can free the process and fork reuse the struct, and releasing the new
    // child's group lost an inherited ignore setting.
    if (task_gone) sig_group_release(task_gone);
    // the last holder of an fd table frees it. the slot then points at an all-closed static
    // table, not freed memory, so a late reader of a dead slot sees no open fds. fcntl locks
    // keyed by the table pointer are dropped first so a reused address never inherits them.
    if (!tab_shared && p->fds && p->fds != g_dead_fds) {
        flock_release_table(p->fds);
        fdt_free(p->fds);
        p->fds = g_dead_fds;
    }
    for (int i = 0; i < memfd_n; i++) shm_maybe_release(memfd_slots[i]);
    if (memfd_slots) KernelHeap::Free(memfd_slots);
    if (g_fftrace && !fds_shared) shm_report_outlived(p->pid, p->name);
    lsx::seccomp_slot_free(pid_idx);

    {
        ProcGuard pg;
        cmdline_retire_push_locked(pid_idx);   // freed after a grace age
        p->task = nullptr;
        p->exited = false;
        p->active = false;   // publish last
        g_proc_reaping[pid_idx] = 0;
        g_proc_exiting[pid_idx] = 0;
        g_proc_vfork_zombie[pid_idx] = 0;
        if (LinuxSyscall::GetCurrentIndex() == pid_idx) LinuxSyscall::SetCurrent(-1);
    }
}
}   // namespace
void LinuxSyscall::DestroyProcess(int pid_idx) {
    if (pid_idx < 0 || pid_idx >= LINUX_MAX_PROCS) return;
    {
        ProcGuard pg;
        LinuxProcess* p = LinuxSyscall::GetProcess(pid_idx);
        // never tear a record down under the elided exit body: it still dereferences
        // p->task (stk_unmap/clear_child_tid) and publishes the record itself. the
        // exiting cpu or the heartbeat (after it clears the flag) reaps it.
        if (!p || g_proc_reaping[pid_idx] || g_proc_exiting[pid_idx]) return;
        // never deactivate a record whose task may still be on a cpu, or inside the window between
        // picking a task and loading it (not Terminated, on_cpu, or current on some cpu). the reap is
        // deferred to the heartbeat's reap_deferred_records() instead. kurono.termcheck=0 turns this off.
        if (Scheduler::TermCheck() && Scheduler::TaskMayUseRecord(p->task)) {
            // refresh the gen on every defer: the slot may have been destroyed
            // elsewhere and republished since a previous defer.
            g_proc_destroy_defgen[pid_idx] = g_proc_gen[pid_idx];
            if (!g_proc_destroy_deferred[pid_idx]) {
                g_proc_destroy_deferred[pid_idx] = 1;
                __atomic_add_fetch(&g_proc_destroy_n, 1u, __ATOMIC_RELAXED);
            }
            return;
        }
        g_proc_reaping[pid_idx] = 1;
    }
    destroy_process_body(pid_idx);
}
namespace lsx {

// item 8: a memfd slot that outlives its creator. names the creator, the
// memfd_create name, the size, the pins and every fd of a live process that still
// names it, so the holder is visible. fftrace only, at most 24 lines.
static void shm_report_outlived(uint32_t pid, const char* comm) {
    static int s_lines = 0;
    if (!g_linux_shm_meta) return;
    for (int s = 0; s < LINUX_SHM_SLOTS && s_lines < 24; s++) {
        if (!g_linux_shm[s].used || g_linux_shm[s].borrowed) continue;
        if (g_linux_shm_meta[s].pid != pid) continue;
        s_lines++;
        SerialLogger::Log("[memfdleft] slot="); SerialLogger::LogDec(s);
        SerialLogger::Log(" creator="); SerialLogger::LogDec((int)pid);
        SerialLogger::Log(" "); SerialLogger::Log(comm);
        SerialLogger::Log(" name="); SerialLogger::Log(g_linux_shm_meta[s].name);
        SerialLogger::Log(" size="); SerialLogger::LogDec((int)g_linux_shm[s].size);
        SerialLogger::Log(" pins="); SerialLogger::LogDec((int)g_linux_shm[s].pins);
        SerialLogger::Log(" holders:");
        for (int q = 0; q < LINUX_MAX_PROCS; q++) {
            const LinuxProcess* lp = LinuxSyscall::GetProcess(q);
            if (!lp || !lp->fds || lp->fds == g_dead_fds) continue;
            for (int fd = 0; fd < LINUX_MAX_FDS; fd++) {
                const LinuxFd* f = &lp->fds[fd];
                if (!f->open || f->type != LFD_MEMFD) continue;
                int bs = f->backend_fd;
                bool via = (bs == s) || (bs >= 0 && bs < LINUX_SHM_SLOTS && g_linux_shm[bs].borrowed &&
                                         g_linux_shm[bs].src_slot == (uint32_t)s);
                if (!via) continue;
                SerialLogger::Log(" pid"); SerialLogger::LogDec((int)lp->pid);
                SerialLogger::Log(":fd"); SerialLogger::LogDec(fd);
            }
        }
        SerialLogger::Log("\r\n");
    }
}

}
void LinuxSyscall::LayerLock()   {
    if (g_klsprof) {
        kls_set_ctx(KP_KPROC);
        uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
        g_klslong_nr[lc] = KP_KPROC; g_klslong_a0[lc] = 0; g_klslong_a1[lc] = 0;   // [klslong]
    }
    kls_lock();
}
void LinuxSyscall::LayerUnlock() { fd_rsv_release(fd_owner()); kls_unlock(); }
bool LinuxSyscall::LayerTryLock() {
    if (!kls_try_lock()) return false;
    if (g_klsprof) {
        uint32_t lc = SMP::CpuIndex(); if (lc >= SMP_MAX_CPUS) lc = 0;
        g_klslong_nr[lc] = KP_KPROC; g_klslong_a0[lc] = 0; g_klslong_a1[lc] = 0;   // [klslong]
    }
    return true;
}
namespace lsx {

// admin gate support: release every recursive level this cpu holds, then put
// them back. only used around a human-scale modal, never on a hot path.
}
bool LinuxSyscall::KlsHeldHere() {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    return __atomic_load_n(&g_kls_word, __ATOMIC_RELAXED) == cpu + 1u;
}
namespace lsx {

}
namespace {
// a record may not survive a lock-dropped window. check that the active flag, id, task
// and generation still match under the process lock, and that no reaper has claimed
// it. once verified with the big lock held, no new claim can appear.
static bool exec_record_alive(LinuxProcess* proc, int pidx, uint32_t lpid, uint32_t lgen,
                              Process* task) {
    return LinuxSyscall::GetProcess(pidx) == proc && proc->pid == lpid &&
           proc->task == task && g_proc_gen[pidx] == lgen &&
           !proc->exited && !g_proc_reaping[pidx] && !g_proc_exiting[pidx];
}
}
int LinuxSyscall::KlsDropAll() {
    int d = 0;
    while (d < 64 && kls_held_here()) { kls_unlock(); d++; }
    return d;
}
void LinuxSyscall::KlsRestore(int depth) {
    for (int i = 0; i < depth && i < 64; i++) kls_lock();
}
namespace lsx {

}
int LinuxSyscall::ReleaseDeadGroupRecords(const Process* leader, uint64_t as) {
    int idxs[LINUX_MAX_PROCS];
    int n = 0;
    {
        ProcGuard pg;
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* p = &procs[i];
            Process* t = p->active ? p->task : nullptr;
            if (!t || t == leader || t->state != Process_Terminated) continue;
            if (Scheduler::TermCheck()) {
                // sched=1 never publishes on_cpu=0 for an exited task; there "current on
                // no cpu" is the proof instead (same as release_dead_thread_records).
                if (Scheduler::SchedV2() ? __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) != 0
                                         : Scheduler::IsCurrentAnywhere(t)) continue;
                if (Scheduler::TaskMayUseRecord(t)) continue;
            } else if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) continue;
            if (g_proc_reaping[i] || g_proc_exiting[i]) continue;   // owned / still exiting
            // a member still carries the group's address space; a member the group
            // reaper already released has address_space 0 and reaped 1 and is a thread
            // whose linux parent chain reaches this leader. another process's killed
            // child has the same address_space 0 and reaped 1 and must keep its record
            // for its parent's wait.
            bool member = (as && t->address_space == as);
            if (!member && t->is_thread() && t->address_space == 0 && t->reaped == 1) {
                uint32_t leader_pid = 0;
                for (int li = 0; li < LINUX_MAX_PROCS && !leader_pid; li++) {
                    LinuxProcess* lq = LinuxSyscall::GetProcess(li);
                    if (lq && lq->task == leader) leader_pid = lq->pid;
                }
                if (leader_pid && leader) {
                    LinuxProcess* r = p;
                    for (int g = 0; r && g < 64 && !member; g++) {
                        if (r->ppid == leader_pid) { member = true; break; }
                        LinuxProcess* up = nullptr;
                        for (int k = 0; k < LINUX_MAX_PROCS && !up; k++) {
                            LinuxProcess* c = LinuxSyscall::GetProcess(k);
                            if (c && c != r && c->pid == r->ppid && c->task && c->task->is_thread()) up = c;
                        }
                        r = up;
                    }
                }
            }
            if (!member) continue;
            g_proc_reaping[i] = 1;
            p->exited = true;
            idxs[n++] = i;
        }
    }
    for (int k = 0; k < n; k++) destroy_process_body(idxs[k]);
    return n;
}
namespace lsx {

}
static bool proc_task_flag(const Process* task, bool preload) {
    if (!task) return false;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = LinuxSyscall::GetProcess(i);
        if (p && p->task == task)
            return preload ? p->preload_exec : p->traced;
    }
    return false;
}
bool LinuxSyscall::PreloadedByTask(const Process* task) { return proc_task_flag(task, true); }
bool LinuxSyscall::TracedByTask(const Process* task) { return proc_task_flag(task, false); }

LinuxProcess* LinuxSyscall::GetProcess(int pid_idx) {
    // no slot past the highest one ever claimed is looked at: a record is 4 KB, the scans stay short
    if (pid_idx < 0 || pid_idx >= __atomic_load_n(&g_proc_hi, __ATOMIC_ACQUIRE)) return nullptr;
    return procs[pid_idx].active ? &procs[pid_idx] : nullptr;
}
void LinuxSyscall::PostSignalIdx(int pid_idx, int sig) {
    if (pid_idx >= 0 && pid_idx < LINUX_MAX_PROCS && procs[pid_idx].active) sig_post(&procs[pid_idx], sig);
}
namespace lsx {

}
LinuxProcess* LinuxSyscall::Current() {
    if (current_proc < 0 || current_proc >= LINUX_MAX_PROCS) return nullptr;
    return procs[current_proc].active ? &procs[current_proc] : nullptr;
}
namespace lsx {

}
int LinuxSyscall::GetCurrentIndex() {
    return current_proc;
}
namespace lsx {

}
void LinuxSyscall::SetCurrent(int pid_idx) {
    current_proc = pid_idx;
}
namespace lsx {

}
void LinuxSyscall::SyncCurrentToTask(Process* task) {
    int idx = find_process_index_by_task(task);
    if (idx >= 0) current_proc = idx;   // per-cpu (macro)
}
namespace lsx {

// starts round-robin preemption of user threads. application processor timer preempts
// also call the futex heal, so parked render threads are released. kurono.schedtrace=1
// prints task states and active futex waiters every 3 seconds.
}
bool g_schedtrace = false;
namespace lsx {
struct IrqKill { uint32_t leader_pid; int sig; bool fault; };   // fault: a contained user fault, wake the waiting parent. the monotonic scheduler pid, not a raw Process*: a freed+recycled struct must not match a queued entry.
static IrqKill  g_irqkill[64];
static int      g_irqkill_n = 0;
static Spinlock g_irqkill_lock;

bool linux_irq_sig_pending(Process* task) {
    if (!task) return false;
    int idx = find_process_index_by_task(task);
    LinuxProcess* p = LinuxSyscall::GetProcess(idx);
    return p && p->task == task && (__atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~p->sig_blocked);
}
bool linux_irq_signal(InterruptFrame* frame) {
    (void)frame;
    Process* task = Scheduler::GetCurrentProcess();
    if (!task) return false;
    int idx = find_process_index_by_task(task);
    LinuxProcess* p = LinuxSyscall::GetProcess(idx);
    if (!p || p->task != task) return false;
    uint64_t deliverable = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~p->sig_blocked;
    Process* leader = region_owner(task);
    LinuxSigGroup* grp = sig_group_for(leader, false);   // racy read of the table: ok, one word per signal
    int fatal = 0;
    for (int sig = 1; sig < 64 && !fatal; sig++) {
        if (!(deliverable & (1ull << sig))) continue;
        if (sig >= 19 && sig <= 22) continue;   // stop signals are not fatal
        uint64_t h = (grp && sig != 9 && sig != 19) ? grp->act[sig].handler : 0;
        if (h == 0 && !sig_default_ignore(sig)) fatal = sig;
    }
    if (!fatal || vfork_is_child(task)) return false;   // a vfork child: leave it to the syscall path
    __atomic_and_fetch(&p->sig_pending, ~(1ull << fatal), __ATOMIC_SEQ_CST);
    {
        SpinLockGuard g(g_irqkill_lock);
        if (g_irqkill_n < 64) { g_irqkill[g_irqkill_n].leader_pid = (leader ? leader : task)->pid; g_irqkill[g_irqkill_n].sig = fatal; g_irqkill[g_irqkill_n].fault = false; g_irqkill_n++; }
    }
    // the group includes this very task: allow_self, or the kill is refused and the task keeps running
    // in ring 3 while the heartbeat marks its record exited and the parent frees its memory (the sigterm
    // git segfaults, exit 139 instead of 143). kurono.irqkillself=0 restores the refusal.
    bool killed = Scheduler::KillProcessGroupAsync(leader ? leader->pid : task->pid, nullptr, g_irqkill_self);
    if (!killed) { static uint32_t s_nk = 0; if (s_nk++ < 4) SerialLogger::Log("[sig] irq kill refused, task keeps running\r\n"); }
    static uint32_t s_n = 0;
    if (s_n++ < 8) {
        SerialLogger::Log("[sig] fatal signal "); SerialLogger::LogDec(fatal);
        SerialLogger::Log(" taken at interrupt by pid="); SerialLogger::LogDec((int)task->pid);
        SerialLogger::Log("\r\n");
    }
    return true;
}
// heartbeat, under kls: finish the linux side of the kills taken above.
// a fault-killed child's task has no parent link any more (the group kill
// detached it), so wake_waiting_parent cannot see the parent blocked in wait4:
// find it through the linux record's ppid and finish its wait the same way. a
// parent not waiting yet sees `exited` on its own wait4.
static void proc_close_again_locked(int idx);
static void wake_parent_of_killed_ex(LinuxProcess* child, int child_index,
                                     Process* child_task, bool claimed) {
    if (!child || !child_task) return;
    Process* pt = nullptr;
    bool wake = false, reaped = false;
    uint64_t sptr = 0; uint32_t sval = 0;
    {
        ProcGuard pg;
        LinuxProcess* par = lp_find_pid((int)child->ppid);
        Process* fallback = (par && par->active && !par->exited) ? par->task : child_task->parent;
        uint64_t gas = fallback ? fallback->address_space : 0ull;
        pt = proc_find_waiting_task_locked(gas, fallback, child->pid);
        if (pt) wake = proc_wait_take_exit_locked(pt, child->pid, child->exit_code, &sptr, &sval);
        if (wake) {
            plim::charge_parent(child_index);
            if (claimed) { g_proc_reaping[child_index] = 1; if (!reap_must_wait_locked(child_index, child_task)) { child->task = nullptr; reaped = true; } }
            else if (child_index >= 0 && child_index < LINUX_MAX_PROCS &&
                     LinuxSyscall::GetProcess(child_index) == child && !g_proc_reaping[child_index]) {
                g_proc_reaping[child_index] = 1;
                if (!reap_must_wait_locked(child_index, child_task)) { child->task = nullptr; reaped = true; }
            }
        } else if (claimed && child_index >= 0 && child_index < LINUX_MAX_PROCS &&
                   LinuxSyscall::GetProcess(child_index) == child) {
            // nobody was parked in wait4: hand the record back to a later wait4 /
            // the deferred reaper instead of leaving it claimed forever.
            child->task = child_task;
            g_proc_reaping[child_index] = 0;
            if (g_wait_claim) proc_close_again_locked(child_index);
        }
    }
    if (!wake) return;
    // futex ordering: status first, then claim + Ready publish under the state
    // lock (Terminated cannot be overwritten).
    user_write_u32_kls(pt, sptr, sval);
    uint64_t sf; Scheduler::StateLock(&sf);
    if (wake_blocked_claim(pt)) { pt->sleep_ticks = 0; wake_publish_ready(pt); }
    Scheduler::StateUnlock(sf);
    if (!reaped) return;
    release_dead_thread_records(child, child_task);
    sig_group_release(child_task);
    Scheduler::ReapProcess(child_task);   // a queued group member stays the deferred reaper's
    destroy_process_body(child_index);
}
// a killed process lets go of its sockets and pipes now, as sys_exit does: its
// peers must see eof before anyone waits for it
static void proc_close_conns(LinuxProcess* p) {
    LinuxFd* const t = p->fds;
    if (!t || t == g_dead_fds) return;
    const uint64_t as = p->task ? p->task->address_space : 0ull;
    {
        ProcGuard pg;   // a live process that shares the table keeps it
        for (int i = 0; i < LINUX_MAX_PROCS; i++) {
            LinuxProcess* o = LinuxSyscall::GetProcess(i);
            if (o && o != p && o->active && !o->exited && o->fds == t &&
                o->task && o->task->address_space != as) return;
        }
    }
    // a thread of it may still be on another cpu, inside close(2): each slot is taken out under the
    // table's lock, as sys_close does it. both closed the same socket before, one reference too
    // many, and a stranger who had that number by then lost his connection.
    FdTabHdr* const h = fdt_hdr(t);
    { SpinLockGuard g(h->lock); h->nofile_plus1 = 1; }   // and it gets no new ones
    for (int i = 0; i < LINUX_MAX_FDS; i++) {
        LinuxFd was;
        {
            SpinLockGuard g(h->lock);
            const LinuxFdType ty = t[i].type;
            if (!t[i].open || !(((ty == LFD_SOCKET || ty == LFD_PIPE) && t[i].backend_fd >= 0) || ty == LFD_INET)) continue;
            was = t[i];
            t[i].lpath = nullptr; t[i].path[0] = 0;
            t[i].ofile = 0;
            t[i].open = false;
        }
        lsx::ofile_release(was.ofile);
        fd_release_path(&was);
        if (was.type == LFD_INET) inet_exit_close(was.backend_fd);
        else UnixSocket::Close(was.backend_fd);
    }
}
// a thread that was inside pipe(2) or accept(2) when its program died can fill a slot after that:
// once all of them are out of the kernel the heartbeat goes over the table again.
static uint32_t g_proc_again[LINUX_MAX_PROCS];   // the generation it is for + 1, 0 none
static uint32_t g_proc_again_n = 0;
static void proc_close_again_locked(int idx) {
    if (!g_proc_again[idx]) __atomic_add_fetch(&g_proc_again_n, 1u, __ATOMIC_RELAXED);
    g_proc_again[idx] = g_proc_gen[idx] + 1u ? g_proc_gen[idx] + 1u : 1u;
}
static void proc_close_again_tick() {
    if (!__atomic_load_n(&g_proc_again_n, __ATOMIC_RELAXED)) return;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* p = nullptr;
        {
            ProcGuard pg;
            if (!g_proc_again[i]) continue;
            p = LinuxSyscall::GetProcess(i);
            const bool ours = p && p->exited && p->fds && p->fds != g_dead_fds && g_proc_again[i] == g_proc_gen[i] + 1u && g_proc_reaping[i] != 1;
            if (ours) {
                bool busy = g_proc_reaping[i] || g_proc_exiting[i];
                for (int k = 0; k < LINUX_MAX_PROCS && !busy; k++) {
                    LinuxProcess* o = LinuxSyscall::GetProcess(k);
                    if (o && o->fds == p->fds && o->task && Scheduler::TaskMayUseRecord(o->task)) busy = true;
                }
                if (busy) continue;                      // next time
                g_proc_reaping[i] = UNTOLD;              // a wait stays for it meanwhile
            }
            g_proc_again[i] = 0;
            __atomic_sub_fetch(&g_proc_again_n, 1u, __ATOMIC_RELAXED);
            if (!ours) continue;
        }
        proc_close_conns(p);
        ProcGuard pg;
        g_proc_reaping[i] = 0;
    }
}
// SIGKILL from another process: the victim never runs its own exit, so the
// parent-death work, SIGCHLD and a parked wait4 are finished here
void proc_killed_by_signal(LinuxProcess* t) {
    const int idx = LinuxSyscall::SlotOf(t);
    if (idx < 0 || !t->task) return;
    plim::proc_death(idx);
    proc_close_conns(t);
    post_sigchld(t);
    wake_parent_of_killed_ex(t, idx, t->task, false);
}
// a child that has ended but is still in someone's hands, such as the heartbeat finishing a kill or
// the child's own exit, is neither gone nor alive. without this wait, wait4 answered ECHILD for it 12
// to 68 times in 400 runs, and a shell never heard of the crash. SIGCHLD is also out by then, and a
// handler that polls with WNOHANG and is told nothing yet never asks again.
static bool wait_for_owner(int* tries) {
    if (!g_wait_claim) return false;
    if (*tries == 50) {
        ++*tries;
        static uint32_t s_n = 0;
        if (__atomic_add_fetch(&s_n, 1u, __ATOMIC_RELAXED) <= 20) SerialLogger::Log("[wait] a child that has ended is still held after 50 ms, the wait goes on without it\r\n");
    }
    if (*tries > 50) return false;
    if ((*tries)++ == 0) { for (int i = 0; i < 2000; i++) __asm__ volatile("pause"); if (!LinuxSyscall::KlsHeldHere()) return true; }
    kls_relax_sleep_ms(1);
    return true;
}
void linux_irq_kill_finish() {
    IrqKill local[64]; int n = 0;
    {
        SpinLockGuard g(g_irqkill_lock);
        for (int i = 0; i < g_irqkill_n; i++) local[n++] = g_irqkill[i];
        g_irqkill_n = 0;
    }
    for (int i = 0; i < n; i++) {
        int idx = -1;
        LinuxProcess* lp = nullptr;
        Process* t = nullptr;
        bool marked = false;
        {
            ProcGuard pg;
            // find the leader's record by its monotonic scheduler pid, all under
            // one ProcGuard hold: never a raw Process* from the ring.
            for (int s = 0; s < LINUX_MAX_PROCS; s++) {
                LinuxProcess* q = LinuxSyscall::GetProcess(s);
                if (!q || !q->active || q->exited || !q->task) continue;
                if (q->task->pid != local[i].leader_pid) continue;
                idx = s; lp = q; break;
            }
            if (!lp) continue;
            if (g_proc_reaping[idx] || g_proc_exiting[idx]) continue;
            lp->exit_code = -local[i].sig;
            lp->exited = true;
            g_proc_reaping[idx] = g_wait_claim ? UNTOLD : 1;   // claimed: the wake below will reap it
            t = lp->task;
            if (!g_reap_busy) lp->task = nullptr;   // it may be inside a syscall and use the link; the claim above is enough
            marked = true;
        }
        // nothing else will tell a parent blocked in wait4: the task never runs
        // its own exit. SIGCHLD + the wake the exit path gives (the reap there
        // leaves a queued group member to the deferred reaper)
        if (marked) plim::proc_death(idx);
        // both kinds the same way: whoever is told owns the record from then on. after a signal the
        // record went back before the parent was told, so its next wait got the same child again.
        // and a crashed program's sockets and pipes stayed open until it was waited for: a parent
        // that reads to the end first never got there.
        if (marked && g_wait_claim) { proc_close_conns(lp); post_sigchld(lp); wake_parent_of_killed_ex(lp, idx, t, true); }
        else if (marked && local[i].fault) { post_sigchld(lp); wake_parent_of_killed_ex(lp, idx, t, true); }
        else if (marked) {
            proc_close_conns(lp);   // still claimed, so the record stays
            post_sigchld(lp);
            // not a fault kill: give the record back (the task is the deferred
            // reaper's, KillProcessGroupAsync queued it) and still finish a
            // wait4 parked for it - without kls the parent can be parked here.
            Process* pt = nullptr;
            bool woke = false;
            uint64_t sptr = 0; uint32_t sval = 0;
            {
                ProcGuard pg;
                g_proc_reaping[idx] = 0;
                lp->task = t;
                LinuxProcess* par = lp_find_pid((int)lp->ppid);
                Process* fallback = (par && par->active && !par->exited) ? par->task
                                                                        : (t ? t->parent : nullptr);
                uint64_t gas = fallback ? fallback->address_space : 0ull;
                pt = proc_find_waiting_task_locked(gas, fallback, lp->pid);
                if (pt) woke = proc_wait_take_exit_locked(pt, lp->pid, lp->exit_code, &sptr, &sval);
            }
            if (woke) {
                // futex ordering: status first, then claim + publish under the
                // state lock (heartbeat path, off kls).
                user_write_u32_kls(pt, sptr, sval);
                uint64_t sf; Scheduler::StateLock(&sf);
                if (wake_blocked_claim(pt)) { pt->sleep_ticks = 0; wake_publish_ready(pt); }
                Scheduler::StateUnlock(sf);
            }
        }
    }
}

}
void LinuxSyscall::FinishIrqKills() { if (Scheduler::SchedV2()) linux_irq_kill_finish(); }
namespace lsx {
// a contained ring-3 fault (hal.cpp) killed the task's group in the kernel
// only: the linux record never exited, so the parent's wait4 waited forever (a
// segfaulting program hung the bash that ran it). queue it like a fatal signal
// taken at interrupt: the heartbeat marks it killed by sig, wait4 then reports
// the signal (bash: "Segmentation fault", $? 139). kurono.faultwait=0 reverts.
}
bool g_fault_wait = true;
void LinuxSyscall::QueueFaultKill(Process* task, int sig) {
    if (!g_fault_wait || !task || !task->is_user() || vfork_is_child(task)) return;
    Process* leader = region_owner(task);
    SpinLockGuard g(g_irqkill_lock);
    if (g_irqkill_n < 64) { g_irqkill[g_irqkill_n].leader_pid = (leader ? leader : task)->pid; g_irqkill[g_irqkill_n].sig = sig; g_irqkill[g_irqkill_n].fault = true; g_irqkill_n++; }
}
namespace lsx {

// sched=2: Scheduler is about to free t's struct. no table may keep pointing
// at it: a killed task can still own futex waiter slots (the sweep reads
// w->task->state), a poll registration, a vfork link.
void linux_task_free_hook(Process* t) {
    {
        SpinLockGuard fg(g_futex_lock);
        for (int i = 0; i < g_ftx_hi; i++)
            if (g_futex_waiters[i].task == t) { g_futex_waiters[i].active = false; g_futex_waiters[i].task = nullptr; }
    }
    poll_unregister(t);
    fifo_task_gone(t);         // a parked fifo open
    sysv_task_gone(t);
    conn_wait_clear_task(t);   // a parked blocking connect
    wait_clock_clear_task(t);  // a parked lock wait
    ptimer_task_gone(t);       // posix timers it owns or is the target of
    klkl_task_gone(t);         // an LKL server's mount, a parked /mnt request
    {
        ProcGuard pg;
        for (int i = 0; i < 16; i++)
            if (g_vfork_links[i].active && (g_vfork_links[i].child == t || g_vfork_links[i].parent == t))
                g_vfork_links[i].active = false;
    }
    // keyed by the Process*. a struct recycled at the same address must not inherit the dead one's handlers
    // or file locks.
    sig_group_release(t);
    sigalt_release(t);
    {
        SpinLockGuard lg(g_flock_lock);
        for (int i = 0; i < KFILE_LOCK_SLOTS; i++)
            if (g_file_locks[i].active && g_file_locks[i].owner == t) g_file_locks[i].active = false;
    }
    for (uint32_t c = 0; c < SMP_MAX_CPUS; c++)
        if (g_fr_cache_owner[c] == t) g_fr_cache_owner[c] = nullptr;
}
// sched=2: does a linux record still point at t (a zombie the parent has not
// harvested yet)? then its struct must outlive the harvest.
bool linux_task_referenced(Process* t) {
    if (sig_wake_hp_held(t)) return true;   // a kls-free signal wake is mid-flight on it
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (lp && lp->task == t) return true;
    }
    return false;
}

void kls_ap_futex_maint() {
    alarm_sweep();   // real-time timers fire even when the bsp is idle
    futex_sweep_timeouts();
    // with sched=2 the bsp never runs ring 3, so the [ffcount] sample is emitted from the first program cpu
    // instead. with kurono.svccpu, cpu 1 hosts the desktop.
    if (Scheduler::SchedV2() && SMP::CpuIndex() == Scheduler::FirstProgramCpu()) { ff_meas_sample(); kls_prof_dump(); if (g_schedtrace) sched_trace_dump(); }
}
}
void LinuxSyscall::SetSchedTrace(bool on) { g_schedtrace = on; }   // kurono.schedtrace=1
namespace lsx {

}
int32_t LinuxSyscall::sys_exit(uint32_t code) {
    LinuxProcess* p = Current();
    if (p) {
        int this_index = (int)(p - procs);
        uint32_t my_gen = 0;
        // capture the vfork identity BEFORE vfork_wake_parent consumes the link:
        // a CLONE_VM|CLONE_VFORK child that exits BEFORE exec is still flagged
        // thread, but it is a process to its parent and must stay a zombie.
        const bool was_vfork = p->task && vfork_is_child(p->task);
        {
            // mark it exited AND "exit still running" under one lock, so an
            // elided wait4 cannot reap the record while this body still uses it.
            ProcGuard pg;
            p->exit_code = (int)code;
            p->exited = true;
            if (this_index >= 0 && this_index < LINUX_MAX_PROCS) {
                g_proc_exiting[this_index] = 1;
                if (was_vfork) g_proc_vfork_zombie[this_index] = 1;   // init may reap it
                my_gen = g_proc_gen[this_index];   // detect slot reuse after a self-reap
            }
        }
        {   // a leader exiting releases its tty; it walks procs[] and sig_posts,
            // so the serialization from before kls elision is kept when exit runs without kls. only a session leader
            // does anything here (SessionLeaderExit's own first test, on this exiting record's fields). a thread or a
            // plain process exit does not take kls for this.
            bool need = p->is_session_leader && p->sid == p->pid && !LinuxSyscall::KlsHeldHere();
            if (need) kls_lock();
            SessionLeaderExit(this_index);
            if (need) kls_unlock();
        }
        sysv_sweep();   // detach, and SEM_UNDO when this was the last thread
        // a thread that ends badly is still written down
        if (g_proc_is_thread[this_index] && code == 0) {
            __atomic_add_fetch(&g_threads_gone, 1u, __ATOMIC_RELAXED);
        } else {
            SerialLogger::Log("[LinuxSyscall] Process exited: ");
            SerialLogger::LogDec((int)code);
            SerialLogger::Log(" pid="); SerialLogger::LogDec(p->pid);   // [texit] which thread
            SerialLogger::Log("\r\n");
        }
        // for a leader whose stdout is a pty, leaves its last printed words in the log
        // without control bytes. ptys and the fd table are big-lock state, so an elided exit
        // takes the lock for this read.
        if (p->task && !p->task->is_thread() && p->fds[1].open && p->fds[1].type == LFD_PTY_SLAVE) {
            static uint32_t s_xt = 0;
            const bool drop = !ls_boot_flag("kurono.pty.dropreplies=0");
            bool xneed = (drop || s_xt < 48) && !LinuxSyscall::KlsHeldHere();
            if (xneed) kls_lock();
            if (drop && p->fds[1].open && p->fds[1].type == LFD_PTY_SLAVE) Kpty::DropReplies(p->fds[1].backend_fd);
            if (s_xt++ < 48 && p->fds[1].open && p->fds[1].type == LFD_PTY_SLAVE) {
                uint8_t raw[1024]; char txt[420]; int tn = 0;
                int rn = Kpty::OutTail(p->fds[1].backend_fd, raw, (int)sizeof(raw));
                bool esc = false, sp = false;
                for (int i = 0; i < rn; i++) {
                    uint8_t c = raw[i];
                    if (esc) { if ((c >= 0x40 && c <= 0x7E && c != '[' && c != ']') || c == 7) esc = false; continue; }
                    if (c == 0x1B) { esc = true; continue; }
                    if (c < 0x20 || c == 0x7F) { if (!sp && tn) { txt[tn++ % 410] = ' '; sp = true; } continue; }
                    if (c >= 0x80) continue;   // utf-8 box drawing etc.
                    if (c == ' ' && sp) continue;
                    sp = (c == ' ');
                    if (tn >= 400) { for (int k = 0; k < 300; k++) txt[k] = txt[k + 100]; tn = 300; }
                    txt[tn++] = (char)c;
                }
                txt[tn] = 0;
                // a typed command line is part of it: one with a password stays out of the log.
                // spaces do not count, the terminal breaks long lines anywhere.
                auto has = [&](const char* w) {
                    for (int i = 0; txt[i]; i++) {
                        int k = i, j = 0;
                        while (w[j] && txt[k]) {
                            if (txt[k] == ' ') { k++; continue; }
                            if ((txt[k] | 0x20) != w[j]) break;
                            k++; j++;
                        }
                        if (!w[j]) return true;
                    }
                    return false;
                };
                if (has("passw") || has("wificonnect") || has("psk=")) {
                    const char* z = "(not shown, there may be a password in it)";
                    int k = 0; for (; z[k]; k++) txt[k] = z[k];
                    txt[k] = 0;
                }
                SerialLogger::Log("[exittty] pid="); SerialLogger::LogDec(p->pid);
                SerialLogger::Log(" code="); SerialLogger::LogDec((int)code);
                SerialLogger::Log(" last output: "); SerialLogger::Log(txt);
                SerialLogger::Log("\r\n");
            }
            if (xneed) kls_unlock();
        }

        if (p->task) {
            int current_index = current_proc;
            // capture the exiting task before waking the parent, because that can reap the record
            // and clear the pointer. the application-processor exit tail needs it to clear the
            // on-cpu flag.
            Process* exiting_task = p->task;

            // retire any armed poll registration before exit. a parked waiter with a live registration would
            // leave a stale task pointer; after waitpid frees the struct, a producer could write freed heap.
            // this also prevents leaks in the 192-entry table.
            poll_unregister(p->task);

            // then the cpu totals, and for a whole process the parent death work.
            plim::robust_task_exit(p);
            if (p->task->is_thread() && !was_vfork) plim::thread_exit_cpu(p);
            else plim::proc_death(this_index);

            // sever the process's sockets and pipes at exit, not reap, so the peer sees hangup at once. gate
            // on fd-table ownership, not is_thread: a vfork child has its own copied fd table and must sweep,
            // while a pthread shares the leader's and must not.
            {
                bool table_shared = false;
                {
                    ProcGuard pg;
                    for (int oi = 0; oi < LINUX_MAX_PROCS; oi++) {
                        LinuxProcess* op = GetProcess(oi);
                        if (!op || op == p || !op->active) continue;
                        if (op->exited) continue;
                        if (op->task && op->task->state == Process_Terminated) continue;
                        if (op->fds == p->fds) { table_shared = true; break; }
                    }
                }
                if (!table_shared) {
                    // each entry is taken out under the table's lock: the last two threads of a program
                    // may be here at the same time, and both closed everything
                    LinuxFd* tab = p->fds;
                    for (int i = 0; tab && tab != g_dead_fds && i < LINUX_MAX_FDS; i++) {
                        if (!tab[i].open) continue;
                        LinuxFd was;
                        {
                            SpinLockGuard fg(fdt_hdr(tab)->lock);
                            LinuxFd& f = tab[i];
                            const int ty = (int)f.type;
                            const bool conn = ((ty == LFD_SOCKET || ty == LFD_PIPE) && f.backend_fd >= 0) || ty == LFD_INET;
                            const bool ev = ty == LFD_EPOLL || ty == LFD_EVENTFD || ty == LFD_TIMERFD || ty == LFD_BLOCKDEV;
                            if (!f.open || !(conn || lfd_is_pty(&f) || (g_exit_fds && ev))) continue;
                            was = f;
                            f.lpath = nullptr; f.path[0] = 0; f.ofile = 0;
                            f.open = false;
                        }
                        lsx::ofile_release(was.ofile);
                        if (was.type == LFD_SOCKET || was.type == LFD_PIPE) UnixSocket::Close(was.backend_fd);
                        // or a dead server keeps its port and its clients never see eof
                        else if (was.type == LFD_INET) inet_exit_close(was.backend_fd);
                        else if (lfd_is_pty(&was)) {
                            // a last master ref hangs the session up (TtyHangupSession walks
                            // procs[] and posts signals): the same serialization as the
                            // SessionLeaderExit above when exit runs without kls.
                            bool need = !LinuxSyscall::KlsHeldHere();
                            if (need) kls_lock();
                            pty_fd_release(&was);
                            if (need) kls_unlock();
                        } else event_fd_release(&was);
                        fd_release_path(&was);
                    }
                }
            }

            // release a deferred stack-range munmap: a sibling munmapped this thread's in-use stack
            // while it was live, and the va and pages were kept. re-run the unmap as the dying
            // thread; PageIsLiveStack excludes the caller, so the pages free and the region trims.
            if (p->task->stk_unmap_start && p->task->stk_unmap_end > p->task->stk_unmap_start) {
                uint64_t us = p->task->stk_unmap_start;
                uint64_t ue = p->task->stk_unmap_end;
                p->task->stk_unmap_start = 0;
                p->task->stk_unmap_end   = 0;
                // munmap is an mm-stripe writer now; kls only in the mm revert
                bool need = uwrite_needs_kls() && !LinuxSyscall::KlsHeldHere();
                if (need) kls_lock();
                sys_munmap(us, ue - us);
                if (need) kls_unlock();
            }

            // clone child_cleartid: a thread exiting must zero *clear_child_tid
            // and futex-wake it so a joiner blocked in pthread_join wakes up.
            // the write goes through this task's (shared) address space.
            if (p->task->clear_child_tid) {
                uint64_t ctid = p->task->clear_child_tid;
                if (g_fftrace && ctid >= 0x100000000000ull) {   // probe: ctid inside the mmap arena
                    static int s_cw = 0;
                    UserMemoryRegion* cr = find_region(region_owner(p->task), ctid);
                    if (cr && ctid < cr->end && s_cw++ < 40) {
                        SerialLogger::Log("[ctidwr] pid="); SerialLogger::LogDec((int)p->pid);
                        SerialLogger::Log(" ctid="); SerialLogger::LogHex64(ctid);
                        SerialLogger::Log(" region="); SerialLogger::LogHex64(cr->start);
                        SerialLogger::Log("-"); SerialLogger::LogHex64(cr->end);
                        SerialLogger::Log("\r\n");
                    }
                }
                // the ctid page is user memory (COW/munmap): write_user_u32 and
                // futex_phys_key hold its mm stripe; kls only in the mm revert.
                // the wake itself is futex-locked.
                bool need = uwrite_needs_kls() && !LinuxSyscall::KlsHeldHere();
                if (need) kls_lock();
                write_user_u32(p->task, ctid, 0);
                uint64_t ctphys = futex_phys_key(p->task, (uintptr_t)ctid);
                if (need) kls_unlock();
                futex_do_wake(p->task->address_space, (uintptr_t)ctid, ctphys,
                              0x7FFFFFFF, 0xFFFFFFFFu);
                p->task->clear_child_tid = 0;
            }

            // if a vfork child exits before execve (e.g. the exec failed), wake the
            // suspended vfork parent so it doesn't hang. (no-op if it already
            // execve'd - the link was cleared there.) the wake copies the stack
            // window back into the shared address space; an elided exit_group
            // (posix_spawn's _exit(127)) keeps kls for it, as exec does.
            {
                bool need = was_vfork && !LinuxSyscall::KlsHeldHere();
                if (need) kls_lock();
                vfork_wake_parent(p->task);
                if (need) kls_unlock();
            }

            Process* lead = p->task->is_thread() && !was_vfork ? thread_leader(p->task) : nullptr;
            Scheduler::MarkProcessExited(p->task, (int)code);
            if (lead && lead != p->task) {   // a leader that waits for his last thread
                const int ls = find_process_index_by_task(lead);
                if (ls >= 0 && g_lead_code[ls]) poll_wake_task(lead);
            }
            // off kls (elided exit/exit_group) this is a kill-phase-B style post: no
            // revalidation of the parent record, at worst a spurious wake through
            // sig_post_effects (WakeHp + free-later); kurono.kls.killwake=global does not
            // cover it, kurono.kls.exitgroup=global does.
            post_sigchld(p);   // before the reap below can free the record
            wake_waiting_parent(p, current_index);

            // reclaim the LinuxProcess slot of an exiting CLONE_THREAD task once its ctid futex handshake is
            // done. without this, short-lived pool threads leaked slots until the 256-entry table filled
            // and clone returned ENOMEM. real processes keep their slot until waitpid for the exit code.
            if (exiting_task && exiting_task->is_thread() && !was_vfork) {
                // and give its live-task cap slot back (the cap counter leaked one
                // per exited thread until clone() failed).
                retire_note(exiting_task);
                LinuxFd* last_tab = nullptr;
                {
                ProcGuard pg;
                // the wait4 wake above may have reaped this record already; only
                // touch it while it is still ours (a slot is reused after this).
                if (this_index >= 0 && this_index < LINUX_MAX_PROCS &&
                    LinuxSyscall::GetProcess(this_index) == p &&
                    g_proc_gen[this_index] == my_gen) {
                    cmdline_retire_push_locked(this_index);
                    LinuxFd* tab = p->fds;
                    for (int q = 0; tab && q < LINUX_MAX_PROCS; q++) {
                        LinuxProcess* qp = LinuxSyscall::GetProcess(q);
                        if (q != this_index && qp && qp->fds == tab) tab = nullptr;
                    }
                    if (tab == g_dead_fds) tab = nullptr;
                    if (g_exit_fds && tab) { last_tab = tab; p->fds = g_dead_fds; }   // the leader's record went first: this thread was the last one to hold the files
                    p->task = nullptr;
                    p->active = false;
                    g_proc_reaping[this_index] = 0;
                    { g_proc_exiting[this_index] = 0; g_proc_selfdone[this_index] = 1; }
                    if (current_proc == this_index) current_proc = -1;
                }
                }
                if (last_tab) fd_table_drop(p, last_tab);
            } else if (this_index >= 0 && this_index < LINUX_MAX_PROCS) {
                ProcGuard pg;
                if (LinuxSyscall::GetProcess(this_index) == p && g_proc_gen[this_index] == my_gen)
                    { g_proc_exiting[this_index] = 0; g_proc_selfdone[this_index] = 1; }
            }

            if (Userspace::IsActive() && current_syscall_frame) {
                if (!switch_to_ready_user(current_syscall_frame)) {
                    if (SMP::CpuIndex() != 0) {
                        // an ap's last thread exited and nothing else is ready: return to the ap dispatch loop instead of
                        // unwinding the session, which belongs to the bsp. under sched=2 queue it so FinishSwitch
                        // publishes on_cpu=0 once this cpu has left its kernel stack.
                        if (Scheduler::SchedV2()) Scheduler::ReleaseOnCpu(exiting_task);
                        SMP::ApIdleFrame(current_syscall_frame);
                        current_frame_rewritten = true;
                    } else {
                        current_frame_rewritten = true;
                        resume_userspace_session = true;
                        resume_userspace_exit_code = (int)code;
                    }
                }
            }
        } else {
            ProcGuard pg;
            if (LinuxSyscall::GetProcess(this_index) == p && g_proc_gen[this_index] == my_gen) {
                cmdline_retire_push_locked(this_index);
                p->task = nullptr;
                p->active = false;
                g_proc_reaping[this_index] = 0;
                { g_proc_exiting[this_index] = 0; g_proc_selfdone[this_index] = 1; }
                if (current_proc == this_index) current_proc = -1;
            }
        }
    }
    return 0;
}
namespace lsx {

}
int32_t LinuxSyscall::sys_fork() {
    LinuxProcess* parent = Current();
    Process* parent_task = Scheduler::GetCurrentProcess();
    if (!parent || !parent_task || !parent_task->is_user() || !current_syscall_frame) {
        return -38;
    }
    if (!plim::nproc_allows(parent)) return -11;   // RLIMIT_NPROC
    // clone()'s fork path may have left a CHILD_SETTID / CHILD_CLEARTID request
    // for this call on this cpu (see LSYS_CLONE); take it now, a plain fork has none.
    uint64_t fk_ctid = 0;
    uint8_t  fk_mode = 0;
    {
        uint32_t fc = SMP::CpuIndex();
        if (fc >= SMP_MAX_CPUS) fc = 0;
        fk_ctid = g_fork_ctid[fc];
        fk_mode = g_fork_ctid_mode[fc];
        g_fork_ctid[fc] = 0;
        g_fork_ctid_mode[fc] = 0;
    }

    // kurono.kls.fork=global: the entry took kls again, so keep the old publish
    // point and skip the elided-only flush proof. the parent snapshot guard stays:
    // wait4/exit elision is independent and can still reap the parent record.
    const bool fk_new = !fork_global();

    KpPhase kph(g_kph_fork);   // [klsphase]
    SerialLogger::Log("[fork] pid="); SerialLogger::LogDec(parent->pid);
    SerialLogger::Log(" t="); SerialLogger::LogDec((int)Timer::GetRealMs64());
    SerialLogger::Log("\r\n");
    kph.mark();

    // do not read the parent's LinuxProcess record live: on_cpu protects the task, not the record. a
    // SIGKILL and an elided wait4 can destroy it while this fork fills the child. snapshot fields
    // under g_proc_lock, remember gen and revalidate before copying. the guard is needed even
    // under kls (kurono.kls.fork=global only), since wait4 may be elided. no-op in full proc revert.
    const int      fk_pidx = SlotOf(parent);
    const uint32_t fk_lpid = parent->pid;
    uint32_t fk_lgen = (fk_pidx >= 0) ? g_proc_gen[fk_pidx] : 0;
    uint32_t fk_uid = parent->uid, fk_gid = parent->gid, fk_euid = parent->euid, fk_egid = parent->egid;
    uint32_t fk_sid = parent->sid, fk_pgid = parent->pgid, fk_ppid = parent->pid;
    uint16_t fk_umask = 022;
    uint64_t fk_brk_base = parent->brk_base, fk_brk_cur = parent->brk_current, fk_brk_max = parent->brk_max;
    uint64_t fk_sigmask = parent->signal_mask, fk_sigblocked = parent->sig_blocked, fk_pending = parent->pending_signals;
    uint64_t fk_ignore = 0;   // SIG_IGN bits 1..63 of the parent's group
    char     fk_name[sizeof(parent->name)];
    PathBuf  fk_cwd;
    if (!fk_cwd.ok()) return -12;
    ls_scpy(fk_name, parent->name, sizeof(fk_name));
    ls_scpy(fk_cwd, parent->cwd, LINUX_PATH_MAX);
    {
        ProcGuard pg;
        if (fk_pidx >= 0 && !exec_record_alive(parent, fk_pidx, fk_lpid, fk_lgen, parent_task)) {
            // marked exited/being reaped/republished: this fork cannot trust the
            // record. the caller is dying; fail like an interrupted fork.
            return -4;
        }
        fk_uid = parent->uid; fk_gid = parent->gid; fk_euid = parent->euid; fk_egid = parent->egid;
        fk_sid = parent->sid; fk_pgid = parent->pgid;
        fk_brk_base = parent->brk_base; fk_brk_cur = parent->brk_current; fk_brk_max = parent->brk_max;
        fk_sigmask = parent->signal_mask; fk_sigblocked = parent->sig_blocked; fk_pending = parent->pending_signals;
        ls_scpy(fk_name, parent->name, sizeof(fk_name));
        ls_scpy(fk_cwd, parent->cwd, LINUX_PATH_MAX);
        if (fk_pidx >= 0) fk_umask = g_proc_umask[fk_pidx];
        // ppid is the thread group leader's pid, snapshotted here. reading it later, at fill time, could catch a
        // pid that is in the middle of being reaped.
        Process* ldr = region_owner(parent_task);
        int li = ldr ? find_process_index_by_task(ldr) : -1;
        LinuxProcess* lp = li >= 0 ? GetProcess(li) : nullptr;
        fk_ppid = (lp && lp != parent) ? lp->pid : parent->pid;
        fk_sid = lp ? lp->sid : fk_sid;
        fk_pgid = lp ? lp->pgid : fk_pgid;
        // posix: signals the parent's group ignores stay ignored in the child. copy
        // the SIG_IGN bits (a bitmask snapshot, the table itself is sig-locked).
        LinuxSigGroup* grp = ldr ? sig_group_for(ldr, false) : nullptr;
        if (grp) {
            SpinLockGuard sg(g_sig_lock);   // act[] is written under the sig lock
            for (int sn = 1; sn < 64; sn++) if (grp->act[sn].handler == 1) fk_ignore |= (1ull << sn);
        }
    }

    // hold one parent-mm span across the pte clone and the region snapshot, so an elided sibling mmap
    // cannot tear the child's table. the demotion flush runs in CloneAddressSpace while the span is
    // held. false means kls is the serializer.
    uint64_t fk_parent_as = parent_task->address_space;
    bool fk_mmh = lsx::mm_lock_as(fk_parent_as);
    if (!lsx::shared_anon_populate(region_owner(parent_task))) {
        if (fk_mmh) lsx::mm_unlock_as(fk_parent_as);
        return -12;
    }
    Process* child_task = Scheduler::CloneUserProcess(parent_task);
    if (!child_task) {
        if (fk_mmh) lsx::mm_unlock_as(fk_parent_as);
        return -12;
    }
    kph.mark();
    // CloneUserProcess copies the region table of the forking thread, but every mm syscall and
    // find_region resolve region_owner().
    Process* fk_owner = region_owner(parent_task);
    if (fk_owner) memcpy(child_task->regions, fk_owner->regions, sizeof(child_task->regions));
    if (g_mm_groupbump) {
        // g_mmap_lock is the revert-mode lock only; never nest it under mm
        if (!fk_mmh) g_mmap_lock.Lock();
        child_task->next_mmap_base = (fk_owner ? fk_owner : parent_task)->next_mmap_base;
        if (!fk_mmh) g_mmap_lock.Unlock();
    }
    // clone the process's region-extension chunks before the child can fault (rext_find is
    // keyed by the owning process pointer, not the forking thread).
    bool fk_rext_ok = rext_copy(fk_owner ? fk_owner : parent_task, child_task);
    // take the proof stamp after CloneUserProcess demoted the parent, drop mm and start a new flush
    // round whose completion must pass the stamp. otherwise a stale broadcast can make an unproven
    // demotion look safe.
    uint64_t fk_stamp = SMP::TlbFlushFullSeq();
    bool fk_proof = fk_mmh && SMP::CpuCount() > 1;   // single cpu: no stale tlb possible
    if (fk_mmh) { lsx::mm_unlock_as(fk_parent_as); fk_mmh = false; }
    if (fk_new && fk_proof) {
        // one round gives up after ~20 ms, and a cpu that is late (a busy host, a long irq-off
        // stretch) made fork fail with EAGAIN: programs then did not start. ask again for up to
        // a second, and still refuse when no round was ever fully acknowledged.
        uint64_t fk_t0 = Timer::GetRealMs64();
        int fk_rounds = 0;
        do {
            SMP::BroadcastTlbFlush();
            fk_rounds++;
        } while (SMP::TlbFlushFullSeq() <= fk_stamp && Timer::GetRealMs64() - fk_t0 < 1000);
        if (fk_rounds > 1) {
            SerialLogger::Log("[fork] tlb proof took "); SerialLogger::LogDec(fk_rounds);
            SerialLogger::Log(" rounds, "); SerialLogger::LogDec((int)(Timer::GetRealMs64() - fk_t0));
            SerialLogger::Log(" ms\r\n");
        }
        if (SMP::TlbFlushFullSeq() <= fk_stamp) {
            rext_release_owner(child_task);   // partial rext chunks are released too.
            Scheduler::DestroyProcess(child_task);
            return -11;   // -EAGAIN: could not prove the COW demotion
        }
    }
    if (!fk_rext_ok) {
        rext_release_owner(child_task);
        Scheduler::DestroyProcess(child_task);
        return -12;
    }

    kph.mark();
    // claims the child record but does not publish it. the fill below (task, fds, creds) must become visible
    // together, so publishing waits until it is done.
    if (fk_new) proc_set_defer_publish(true);
    int child_idx = CreateProcess(fk_name, fk_uid, fk_gid);
    if (fk_new) proc_set_defer_publish(false);
    if (child_idx < 0) {
        rext_release_owner(child_task);
        Scheduler::DestroyProcess(child_task);
        return -12;
    }
    kph.mark();

    LinuxProcess* child = &procs[child_idx];
    child->uid = fk_uid; child->gid = fk_gid;
    child->euid = fk_euid; child->egid = fk_egid;
    child->ppid = fk_ppid;
    child->sid = fk_sid ? fk_sid : child->pid;
    child->pgid = fk_pgid ? fk_pgid : child->pid;
    child->ctty_pgrp = (int)child->pgid;
    child->is_session_leader = (child->sid == child->pid);
    child->preload_exec = (fk_pidx >= 0 && fk_pidx < LINUX_MAX_PROCS) ? procs[fk_pidx].preload_exec : false;
    child->traced = (fk_pidx >= 0 && fk_pidx < LINUX_MAX_PROCS) ? procs[fk_pidx].traced : false;
    g_proc_umask[child_idx] = fk_umask;
    g_proc_appprof[child_idx] = (fk_pidx >= 0 && fk_pidx < LINUX_MAX_PROCS) ? g_proc_appprof[fk_pidx] : 0;
    if (g_proc_appprof[child_idx]) AppSandbox::NoteProcess(g_proc_appprof[child_idx]);
    child->brk_base = fk_brk_base; child->brk_current = fk_brk_cur; child->brk_max = fk_brk_max;
    child->exit_code = -1;
    child->exited = false;
    child->task = child_task;
    child->signal_mask = fk_sigmask;
    child->pending_signals = fk_pending;
    child->sig_blocked = fk_sigblocked;
    child->sig_pending = 0;
    ls_scpy(child->cwd, fk_cwd, LINUX_PATH_MAX);
    ls_scpy(child->name, fk_name, sizeof(child->name));
    // the fd table and the argv copy need the parent record to still be there. it is revalidated under the
    // lock that also stops a reaper from claiming it, and both copies are made inside that hold.
    // clone_file_descriptors takes the fd header lock, and proc_copy_cmdline_locked is the body without one.
    bool fk_parent_ok = true;
    {
        ProcGuard pg;
        // this runs whatever the fork flag says. wait4 and exit elision do not depend on the flag, so the parent
        // record can be reaped and published again under either.
        if (fk_pidx >= 0 &&
            !exec_record_alive(parent, fk_pidx, fk_lpid, fk_lgen, parent_task)) {
            fk_parent_ok = false;
        } else {
            clone_file_descriptors(parent, child);
            lsx::proc_copy_cmdline_locked(child, parent);
        }
    }
    if (!fk_parent_ok) {
        proc_slot_release(child_idx, child);
        rext_release_owner(child_task);
        Scheduler::DestroyProcess(child_task);
        return -4;
    }
    if (fk_ignore) {
        LinuxSigGroup* cg = sig_group_for(child_task, true);
        if (cg) for (int sn = 1; sn < 64; sn++) if (fk_ignore & (1ull << sn)) cg->act[sn].handler = 1;
    }
    kph.mark();

    sysv_fork(fk_parent_as, child_task->address_space);   // attaches are inherited
    child_task->user_frame.rax = 0;
    child_task->rip = (uintptr_t)child_task->user_frame.rip;
    child_task->rsp = (uintptr_t)child_task->user_frame.rsp;
    child_task->rbp = (uintptr_t)child_task->user_frame.rbp;

    // CLONE_CHILD_SETTID writes the child's tid into its copy of ctid only. the page is copy-on-write
    // with the parent, so privatise it in the child's space first. the child is not runnable yet,
    // so no outer mm span is needed.
    if (fk_ctid && (fk_mode & 1)) {
        if (proc_ensure_user_page(child_task, child, fk_ctid))
            write_user_u32(child_task, fk_ctid, (uint32_t)child->pid);
    }
    if (fk_ctid && (fk_mode & 2)) child_task->clear_child_tid = fk_ctid;

    // publish LAST, with the generation bump; refuse if the child task died
    // before the record became visible (a group kill can hit a fork child only
    // through its own pid, but keep the invariant uniform with the thread path).
    if (fk_new && !proc_publish_deferred(child_idx, child)) {
        rext_release_owner(child_task);
        Scheduler::DestroyProcess(child_task);
        return -4;
    }

    // sched=2: the child is fully built (slot, fds, rax=0) only now, so only now
    // may an application processor claim it. it then runs, blocks and exits on
    // the aps like a thread instead of waiting for the parent's cpu.
    if (Scheduler::SchedV2()) {
        Scheduler::MarkApResumable(child_task);
        Scheduler::KickIdleCpu();
    }
    kph.mark();
    if (g_klsprof) g_kph_fork_n++;

    return (int32_t)child->pid;
}

namespace lsx {

// fork children belong to the parent's thread group, so any thread may wait for
// them. live entries sharing our address space are threads, not children.
// link-table read with ProcGuard already held (recursive ProcGuard would
// deadlock); kls serializes it when the revert flag makes ProcGuard a no-op.
static bool vfork_link_active_nolock(Process* child) {
    for (int i = 0; i < 16; i++)
        if (g_vfork_links[i].active && g_vfork_links[i].child == child) return true;
    return false;
}
// a signal ends a blocked wait: restart the call after an SA_RESTART handler, else EINTR
static int32_t proc_wait_interrupted(LinuxProcess* p, int nr) {
    uint64_t d = __atomic_load_n(&p->sig_pending, __ATOMIC_ACQUIRE) & ~p->sig_blocked;
    Process* l = p->task ? region_owner(p->task) : nullptr;
    while (d) {
        int sig = __builtin_ctzll(d);
        d &= d - 1;
        if (!sig_wakes_waiter(p, sig)) continue;
        LinuxSigaction a;
        if (l && sig_action_get(l, sig, &a) && a.handler > 1 && !(a.flags & 0x10000000ull)) return -4;
    }
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    if (!g_x64_entry[c] || !current_syscall_frame) return -4;
    current_syscall_frame->rip -= 2;
    return rd_restart(nr);
}
static bool is_group_child(LinuxProcess* c, LinuxProcess* caller, Process* ctask) {
    if (!c || c == caller) return false;
    // a record that is still being linked by fork/clone has no task yet: it is
    // not a waitable child (publishing active only at the end of CreateProcess
    // leaves that window).
    if (!c->exited && !c->task) return false;
    // a PRE-EXEC vfork child shares our address space but is a process to its
    // parent (posix_spawn): it must be waitable, not filtered as a thread.
    if (!c->exited && c->task && c->task->address_space == ctask->address_space &&
        !vfork_link_active_nolock(c->task)) return false;
    if (c->ppid == caller->pid) return true;
    Process* leader = region_owner(ctask);
    LinuxProcess* lp = LinuxSyscall::GetProcess(leader ? find_process_index_by_task(leader) : -1);
    return lp && c->ppid == lp->pid;
}

// waitid(P_ALL/P_PID/P_PGID, id, infop, WEXITED|WSTOPPED|WCONTINUED[|WNOHANG|WNOWAIT]). firefox's child
// watcher uses it; ENOSYS made it declare every content process dead.
}
int32_t LinuxSyscall::sys_waitid(int idtype, int32_t id, uint64_t infop, uint32_t options) {
    if (!Scheduler::SchedV2()) Scheduler::DrainDeferredReaps();   // see sys_waitpid
    const uint32_t W_NOHANG = 1, W_STOPPED = 2, W_EXITED = 4, W_CONTINUED = 8, W_NOWAIT = 0x01000000;
    LinuxProcess* caller = Current();
    Process* ctask = Scheduler::GetCurrentProcess();
    if (!caller || !ctask || !ctask->is_user()) return -10;
    uint32_t c0 = SMP::CpuIndex(); if (c0 >= SMP_MAX_CPUS) c0 = 0;
    const uint64_t rusage = (g_x64_entry[c0] && current_syscall_frame) ? current_syscall_frame->r8 : 0;
    const int cslot = SlotOf(caller);
    plim::set_wait_restart(cslot, false);
    // P_PIDFD (3): the id is a pidfd; resolve it to the pid it was opened for.
    if (idtype == 3) {
        if (id < 0 || id >= LINUX_MAX_FDS || !caller->fds[id].open || caller->fds[id].seals != 0x50494446u) return -9;
        id = (int32_t)caller->fds[id].offset;
        idtype = 1;
    }
    if (idtype < 0 || idtype > 2 || !(options & (W_EXITED | W_STOPPED | W_CONTINUED)) ||
        (options & ~(W_NOHANG | W_STOPPED | W_EXITED | W_CONTINUED | W_NOWAIT | 0xE0000000u))) return -22;
    if (idtype == 2 && id == 0) id = (int32_t)caller->pgid;
    int owner_tries = 0;
    for (;;) {
        bool owned = false, found = false, have_info = false, reap = false, reap_late = false;
        int reap_i = -1, info_i = -1;
        Process* reap_task = nullptr;
        uint32_t si_code = 0, si_pid = 0, si_uid = 0, si_status = 0;
        {
            ProcGuard pg;
            for (int i = 0; i < LINUX_MAX_PROCS; i++) {
                LinuxProcess* c = GetProcess(i);
                if (!is_group_child(c, caller, ctask)) continue;
                if (idtype == 1 && c->pid != (uint32_t)id) continue;
                if (idtype == 2 && c->pgid != (uint32_t)id) continue;
                if (g_proc_reaping[i]) { if (g_proc_reaping[i] == UNTOLD) found = owned = true; continue; }   // see wait_for_owner
                found = true;
                if (!c->exited && c->task && g_job_report[i] &&
                    ((g_job_report[i] == 1 && (options & W_STOPPED)) || (g_job_report[i] == 2 && (options & W_CONTINUED)))) {
                    have_info = true;
                    si_code = g_job_report[i] == 1 ? 5u : 6u;   // CLD_STOPPED / CLD_CONTINUED
                    si_status = g_job_report[i] == 1 ? (uint32_t)g_job_stopsig[i] : 18u;
                    si_pid = c->pid; si_uid = c->uid;
                    if (!(options & W_NOWAIT)) g_job_report[i] = 0;
                    break;
                }
                if (!(options & W_EXITED) || !c->exited || !c->task) continue;
                if (g_proc_exiting[i]) { owned = true; continue; }   // wait for it to finish
                if (!(options & W_NOWAIT)) {
                    g_proc_reaping[i] = 1;
                    reap_i = i; reap_task = c->task;
                    reap_late = reap_must_wait_locked(i, reap_task);
                    if (!reap_late) c->task = nullptr;
                    reap = true;
                }
                // siginfo_t: signo, errno, code, pad, pid, uid, status
                bool killed = (c->exit_code > 128 && c->exit_code < 160) || (c->exit_code <= -2 && c->exit_code > -64);   // 128+sig or -sig
                have_info = true;
                info_i = i;
                si_code = killed ? 2u : 1u;   // CLD_KILLED / CLD_EXITED
                si_pid = c->pid;
                si_uid = c->uid;
                si_status = killed ? (uint32_t)((c->exit_code < 0 ? -c->exit_code : c->exit_code - 128) & 0x7F)
                                   : ((uint32_t)c->exit_code & 0xFFu);
                break;
            }
            if (reap) plim::charge_parent(reap_i);
        }
        if (have_info) {
            uint64_t ut = 0, st = 0;
            if (info_i >= 0) plim::child_times(info_i, &ut, &st);
            if (infop) {
                uint8_t si[48];
                memset(si, 0, sizeof(si));
                *(uint32_t*)&si[0]  = 17;   // SIGCHLD
                *(uint32_t*)&si[8]  = si_code;
                *(uint32_t*)&si[16] = si_pid;
                *(uint32_t*)&si[20] = si_uid;
                *(uint32_t*)&si[24] = si_status;
                *(uint64_t*)&si[32] = ut;
                *(uint64_t*)&si[40] = st;
                // the caller's own AS: kls still serializes mm (a sibling can unmap).
                bool need = !LinuxSyscall::KlsHeldHere();
                if (need) kls_lock();
                int bad = UAccess::CopyToUser(infop, si, sizeof(si));
                if (need) kls_unlock();
                if (bad != 0 && !reap) return -14;
            }
            if (rusage && info_i >= 0) plim::copy_child_rusage(info_i, rusage);
        }
        if (reap) {
            LinuxProcess* c = GetProcess(reap_i);
            if (reap_late) {
            } else if (c) {
                release_dead_thread_records(c, reap_task);
                sig_group_release(reap_task);
                Scheduler::ReapProcess(reap_task);
                destroy_process_body(reap_i);
            } else {
                ProcGuard pg; g_proc_reaping[reap_i] = 0;
            }
            return 0;
        }
        if (have_info) return 0;   // W_NOWAIT or a stop report
        if (!found) return -10;   // ECHILD
        if (owned && (options & W_EXITED) && wait_for_owner(&owner_tries)) continue;
        if (options & W_NOHANG) {
            if (infop) {
                uint8_t zero[32] = {};
                bool need = !LinuxSyscall::KlsHeldHere();
                if (need) kls_lock();
                int bad = UAccess::CopyToUser(infop, zero, sizeof(zero));
                if (need) kls_unlock();
                if (bad != 0) return -14;
            }
            return 0;
        }
        if (conn_signal_acts(caller)) return proc_wait_interrupted(caller, 247);
        plim::set_wait_restart(cslot, true);
        if (poll_try_deschedule(caller, 247)) return 0;   // re-run on wake
        plim::set_wait_restart(cslot, false);
        kls_relax_sleep_ms(1);
    }
}
namespace lsx {

// crash census diagnostics
// a silent module map: every image a process maps (musl's whole-image offset-0
// map of each .so, plus ld-kurono's own loads) is recorded here without a serial
// line, so a fault or a wedge snapshot can print module+offset. the old
// [libmap] serial line cost ~1s of uart time per launch; this costs a store.
}
namespace {
struct ModMapEnt { uint64_t as, base, len; char name[40]; };
constexpr int MODMAP_SLOTS = 512;
ModMapEnt g_modmap[MODMAP_SLOTS];
uint32_t  g_modmap_head = 0;
Spinlock  g_modmap_lock;

const ModMapEnt* modmap_find(uint64_t as, uint64_t va) {
    // newest first: an address space recycled for a later launch must resolve
    // against the newest image map, not a stale one.
    for (uint32_t k = 0; k < MODMAP_SLOTS; k++) {
        uint32_t i = (g_modmap_head + MODMAP_SLOTS - 1 - k) % MODMAP_SLOTS;
        const ModMapEnt* e = &g_modmap[i];
        if (e->len && e->as == as && va >= e->base && va < e->base + e->len) return e;
    }
    return nullptr;
}

bool user_peek64(uint64_t as, uint64_t va, uint64_t* out) {
    if ((va & 7) || va >= 0x800000000000ull) return false;
    uint64_t ph = KernelVMM::QueryMappingInAddressSpace(as, va);
    if (!ph || ph >= PMM::GetPhysTop()) return false;
    *out = *(const volatile uint64_t*)PMM::PhysToVirt(ph);
    return true;
}

bool user_peek(uint64_t as, uint64_t va, void* out, int n) {
    uint8_t* o = (uint8_t*)out;
    if (va >= 0x800000000000ull || va + (uint64_t)n > 0x800000000000ull) return false;   // user half only
    for (int i = 0; i < n; i++) {
        uint64_t ph = KernelVMM::QueryMappingInAddressSpace(as, va + (uint64_t)i);
        if (!ph || ph >= PMM::GetPhysTop()) return false;
        o[i] = *(const volatile uint8_t*)PMM::PhysToVirt(ph);
    }
    return true;
}

// scan the user stack for code-looking qwords that land inside a recorded
// module and print them symbolized. -O2 gecko has no frame pointers, so a raw
// scan is the only unwinder available here; stale frames show up too.
void log_stack_syms(uint64_t as, uint64_t rsp, int max_words, int max_hits) {
    uint64_t sp = rsp & ~7ull;
    int hits = 0;
    for (int w = 0; w < max_words && hits < max_hits; w++) {
        uint64_t v = 0;
        if (!user_peek64(as, sp + (uint64_t)w * 8, &v)) break;
        if (v < 0x10000ull || v >= 0x800000000000ull) continue;
        const ModMapEnt* e = modmap_find(as, v);
        if (!e) continue;
        SerialLogger::Log(" ");
        SerialLogger::Log(e->name);
        SerialLogger::Log("+");
        SerialLogger::LogHex64(v - e->base);
        hits++;
    }
}
}  // namespace
namespace lsx {

// the firefox address-space cache is per launch: a relaunch gets a new address
// space, and a stale cache made it "not firefox" for every gate. the firefox
// launcher clears it when its instance is gone.
}
void LinuxSyscall::ResetFirefoxCache() {
    __atomic_store_n(&g_ff_meas_as, (uint64_t)0, __ATOMIC_RELAXED);
}
namespace lsx {

}
void LinuxSyscall::NoteModule(uint64_t as, uint64_t base, uint64_t len, const char* name) {
    if (!as || !len || !name) return;
    uint64_t f; g_modmap_lock.LockIrqSave(&f);
    ModMapEnt* e = &g_modmap[g_modmap_head % MODMAP_SLOTS];
    g_modmap_head = (g_modmap_head + 1) % MODMAP_SLOTS;
    e->as = as; e->base = base; e->len = len;
    // keep the basename only
    const char* b = name;
    for (const char* q = name; *q; q++) if (*q == '/') b = q + 1;
    int k = 0;
    while (b[k] && k < (int)sizeof(e->name) - 1) { e->name[k] = b[k]; k++; }
    e->name[k] = 0;
    g_modmap_lock.UnlockIrqRestore(f);
}
namespace lsx {

}
void LinuxSyscall::LogSymAddr(uint64_t as, uint64_t va) {
    const ModMapEnt* e = modmap_find(as, va);
    if (e) { SerialLogger::Log(e->name); SerialLogger::Log("+"); SerialLogger::LogHex64(va - e->base); }
    else SerialLogger::LogHex64(va);
}
namespace lsx {

}
void LinuxSyscall::RecordUserFault(Process* task, const InterruptFrame* f) {
    if (!task || !f) return;
    static char rec[KPanicLog::SLOT_BYTES];
    static volatile uint32_t s_in = 0;
    if (__atomic_exchange_n(&s_in, 1u, __ATOMIC_ACQUIRE)) return;   // another cpu is writing one
    uint64_t as = task->address_space;
    KPanicLog::Buf o{rec, 0, sizeof(rec)};
    auto sym = [&](uint64_t va) {
        const ModMapEnt* e = modmap_find(as, va);
        if (e) { o.sn(e->name, (int)sizeof(e->name)); o.s("+"); o.x(va - e->base); }
        else o.x(va);
    };
    KPanicLog::Header(o, "user");
    o.s("build "); o.x16(KPanicLog::BuildId()); o.c('\n');
    uint64_t up = Scheduler::NowMs();   // the log's [ms] clock
    o.s("time uptime "); o.u(up / 1000); o.c('.'); o.u((up / 100) % 10); o.s(" s\n");
    const char* vn = f->vector == 14 ? "page fault" : f->vector == 13 ? "general protection fault" :
                     f->vector == 6 ? "invalid opcode" : f->vector == 0 ? "divide error" :
                     f->vector == 3 ? "breakpoint (int3)" : "cpu exception";
    o.s("reason "); o.s(vn); o.s(" in user code, the process was killed (exit 139, vector "); o.u(f->vector); o.s(")\n");
    o.s("cpu "); o.u(SMP::CpuIndex()); o.c('\n');
    int li = find_process_index_by_task(task);
    o.s("process "); o.sn(task->name, 32); o.s(" pid "); o.u(task->pid);
    if (li >= 0) { o.s(" lpid "); o.u((uint64_t)procs[li].pid); }
    if (task->exe_path[0]) { o.s(" exe "); o.sn(task->exe_path, 120); }
    o.c('\n');
    o.s("rip "); o.x(f->rip); o.s(" cs "); o.x(f->cs); o.s(" rflags "); o.x(f->rflags); o.s(" rsp "); o.x(f->rsp); o.s(" ss "); o.x(f->ss); o.c('\n');
    o.s("cr2 "); o.x(f->vector == 14 ? f->cr2 : 0); o.s(" err "); o.x(f->error_code); o.s(" cr3 "); o.x(as); o.c('\n');
    o.s("regs rax="); o.x(f->rax); o.s(" rbx="); o.x(f->rbx); o.s(" rcx="); o.x(f->rcx); o.s(" rdx="); o.x(f->rdx);
    o.s(" rsi="); o.x(f->rsi); o.s(" rdi="); o.x(f->rdi); o.s(" rbp="); o.x(f->rbp);
    o.s(" r8="); o.x(f->r8); o.s(" r9="); o.x(f->r9); o.s(" r10="); o.x(f->r10); o.s(" r11="); o.x(f->r11);
    o.s(" r12="); o.x(f->r12); o.s(" r13="); o.x(f->r13); o.s(" r14="); o.x(f->r14); o.s(" r15="); o.x(f->r15); o.c('\n');
    o.s("user rip "); sym(f->rip);
    if (f->vector == 14) { o.s(" cr2 "); sym(f->cr2); }
    o.c('\n');
    // return addresses on the user stack that land in a known module
    o.s("user stack");
    {
        uint64_t sp = f->rsp & ~7ull;
        int hits = 0;
        for (int w = 0; w < 1024 && hits < 24; w++) {
            uint64_t v = 0;
            if (!user_peek64(as, sp + (uint64_t)w * 8, &v)) break;
            if (v < 0x10000ull || v >= 0x800000000000ull) continue;
            if (!modmap_find(as, v)) continue;
            o.c(' '); sym(v); hits++;
        }
    }
    o.c('\n');
    o.s("log\n");
    KPanicLog::LogTail(o, 40);
    KPanicLog::Commit(rec, o.p, false);
    __atomic_store_n(&s_in, 0u, __ATOMIC_RELEASE);
}
namespace lsx {

}
void LinuxSyscall::DumpUserFault(Process* task, uint64_t rip, uint64_t rsp, uint64_t cr2) {
    if (!task) return;
    uint64_t as = task->address_space;
    SerialLogger::Log("[ffault] pid="); SerialLogger::LogDec((int)task->pid);
    SerialLogger::Log(" thr="); SerialLogger::Log(task->name);
    {   // who this really is: linux pid, exe, thread flag, parent, the live cr3
        int li = find_process_index_by_task(task);
        LinuxProcess* lp = li >= 0 ? &procs[li] : nullptr;
        if (li >= 0 && g_proc_appprof[li]) AppSandbox::NoteFault(g_proc_appprof[li], rip);
        uint64_t c3; __asm__ __volatile__("mov %%cr3, %0" : "=r"(c3));
        SerialLogger::Log(" lpid="); SerialLogger::LogDec(lp ? (int)lp->pid : -1);
        SerialLogger::Log(" exe="); SerialLogger::Log(task->exe_path);
        SerialLogger::Log(" flags="); SerialLogger::LogHex((uint32_t)task->flags);
        SerialLogger::Log(" ppid="); SerialLogger::LogDec(task->parent ? (int)task->parent->pid : -1);
        SerialLogger::Log(" as="); SerialLogger::LogHex64(as);
        SerialLogger::Log(" cr3="); SerialLogger::LogHex64(c3);
        SerialLogger::Log(" vfchild="); SerialLogger::LogDec(vfork_is_child(task) ? 1 : 0);
    }
    SerialLogger::Log(" rip="); LogSymAddr(as, rip);
    SerialLogger::Log(" cr2="); SerialLogger::LogHex64(cr2);
    SerialLogger::Log("\r\n");
    {   // [ubchk] the raw rsp, the code bytes the cpu really fetched at rip (read
        // through this address space's tables, compare with the file) and the
        // thread's recent kernel-boundary history.
        extern void UbDump(const Process* p);
        SerialLogger::Log("[ffault] rsp="); SerialLogger::LogHex64(rsp);
        SerialLogger::Log(" rsp_phys="); SerialLogger::LogHex64(KernelVMM::QueryMappingInAddressSpace(as, rsp & ~0xFFFull));
        SerialLogger::Log(" rip_phys="); SerialLogger::LogHex64(KernelVMM::QueryMappingInAddressSpace(as, rip & ~0xFFFull));
        SerialLogger::Log(" rip_pte="); SerialLogger::LogHex64(KernelVMM::QueryPageFlagsInAddressSpace(as, rip & ~0xFFFull));
        SerialLogger::Log(" code@rip-8:");
        uint8_t cb[24];
        if (user_peek(as, rip - 8, cb, 24)) {
            for (int i = 0; i < 24; i++) {
                static const char hx[] = "0123456789abcdef";
                char t[4] = { ' ', hx[cb[i] >> 4], hx[cb[i] & 15], 0 };
                SerialLogger::Log(t);
            }
        } else SerialLogger::Log(" unreadable");
        SerialLogger::Log("\r\n");
        // pmm state of the two frames: refs, used, mapped bit, and the last
        // allocation site (kurono.memcensus=1) - a code or stack frame that a
        // different allocator handed out since is a use-after-free.
        uint64_t fr[2] = { KernelVMM::QueryMappingInAddressSpace(as, rip & ~0xFFFull),
                           KernelVMM::QueryMappingInAddressSpace(as, rsp & ~0xFFFull) };
        for (int k = 0; k < 2; k++) {
            uint64_t ph = fr[k] & 0x000FFFFFFFFFF000ull;
            if (!ph) continue;
            SerialLogger::Log(k ? "[ffault] rspframe" : "[ffault] ripframe");
            SerialLogger::Log(" phys="); SerialLogger::LogHex64(ph);
            SerialLogger::Log(" refs="); SerialLogger::LogDec((int)PMM::GetFrameRefCount(ph));
            SerialLogger::Log(" used="); SerialLogger::LogDec(PMM::CensusFrameUsed(ph >> 12) ? 1 : 0);
            SerialLogger::Log(" mapped="); SerialLogger::LogDec(PMM::IsFrameMapped(ph) ? 1 : 0);
            SerialLogger::Log(" site="); SerialLogger::LogHex64(PMM::CensusSite(ph >> 12));
            SerialLogger::Log("\r\n");
        }
        UbDump(task);
    }
    // address-space history: the region covering cr2 (if any) and the recent
    // mmap/munmap/mprotect/brk events that touched the chunk around cr2. a
    // fault at an address no region covers names the event that removed it or
    // proves it was never mapped.
    if (cr2 < 0x800000000000ull) {
        UserMemoryRegion* fr = find_region(task, cr2);
        SerialLogger::Log("[ffault] reg=");
        if (fr) {
            SerialLogger::LogHex64(fr->start); SerialLogger::Log("-"); SerialLogger::LogHex64(fr->end);
            SerialLogger::Log(" pf="); SerialLogger::LogHex((uint32_t)fr->page_flags);
            SerialLogger::Log(" fl="); SerialLogger::LogHex((uint32_t)fr->flags);
        } else {
            SerialLogger::Log("none");
        }
        uint64_t clo = (cr2 & ~0xFFFFFull) - 0x100000ull;
        uint64_t chi = (cr2 & ~0xFFFFFull) + 0x200000ull;
        uint32_t rh = __atomic_load_n(&g_remap_head, __ATOMIC_RELAXED);
        uint32_t rn = rh > 512 ? 512 : rh;
        bool hdr = false;
        for (uint32_t k = 0; k < rn; k++) {
            RemapEv* e = &g_remap_ring[(rh - rn + k) & 511u];
            if (e->as != as || !e->len) continue;
            if (e->addr + e->len <= clo || e->addr >= chi) continue;
            if (!hdr) { SerialLogger::Log("\r\n[ffring]"); hdr = true; }
            SerialLogger::Log(" "); SerialLogger::LogDec((int)e->kind);
            SerialLogger::Log(":"); SerialLogger::LogHex64(e->addr);
            SerialLogger::Log("+"); SerialLogger::LogHex64(e->len);
        }
    }
    SerialLogger::Log("\r\n[ffault] stk");
    log_stack_syms(as, rsp, 512, 20);
    SerialLogger::Log("\r\n");
    // kurono.sctrace=1: the module census for this address space, so a rip
    // outside every stack entry still resolves to its image.
    if (g_sctrace) {
        // one module per line: a single long line loses entries when another
        // cpu prints into the serial capture at the same time.
        int shown = 0;
        for (uint32_t k = 0; k < MODMAP_SLOTS && shown < 96; k++) {
            uint32_t i = (g_modmap_head + MODMAP_SLOTS - 1 - k) % MODMAP_SLOTS;
            const ModMapEnt* e = &g_modmap[i];
            if (!e->len || e->as != as) continue;
            SerialLogger::Log("[mm] "); SerialLogger::Log(e->name);
            SerialLogger::Log("@"); SerialLogger::LogHex64(e->base);
            SerialLogger::Log("+"); SerialLogger::LogHex64(e->len);
            SerialLogger::Log("\r\n");
            shown++;
        }
    }
    // gecko's MOZ_CRASH: `mov gMozCrashReason@GOT(%rip),%rcx; mov %rax,(%rcx);
    // xor %eax,%eax; mov $line,%ecx` right before the null store at rip. the
    // reason string pointer is in rax at the fault, but only the frame has it,
    // so read it back through the got slot.
    if (cr2 < 0x1000) {
        // dump musl's live environ so a null-store crash shows whether the launcher's ICU_DATA entry is
        // missing. icu was reading its compiled-in path because getenv returned empty.
        uint64_t musl = 0;
        for (uint32_t k = 0; k < MODMAP_SLOTS; k++) {
            const ModMapEnt* e = &g_modmap[k];
            if (e->len && e->as == as && e->name[0] == 'l' && e->name[1] == 'd' && e->name[2] == '-' &&
                e->name[3] == 'm') { musl = e->base; break; }
        }
        uint64_t envp = 0;
        if (musl && user_peek(as, musl + 0xa6d60, &envp, 8)) {
            SerialLogger::Log("[ffenv2] __environ="); SerialLogger::LogHex64(envp);
            SerialLogger::Log("\r\n");
            int bad = 0;
            for (int k = 0; k < 64 && envp; k++) {
                uint64_t sp = 0;
                if (!user_peek(as, envp + (uint64_t)k * 8, &sp, 8)) { SerialLogger::Log("[ffenv2] array unreadable\r\n"); break; }
                if (!sp) { SerialLogger::Log("[ffenv2] end n="); SerialLogger::LogDec(k); SerialLogger::Log("\r\n"); break; }
                char t[64]; int n = 0;
                while (n < 60 && user_peek(as, sp + n, &t[n], 1) && t[n]) {
                    if (t[n] < 0x20 || t[n] > 0x7E) { t[n] = '?'; bad++; }
                    n++;
                }
                t[n] = 0;
                SerialLogger::Log("[ffenv2] "); SerialLogger::LogDec(k);
                SerialLogger::Log(" @"); SerialLogger::LogHex64(sp);
                SerialLogger::Log(" "); SerialLogger::Log(t);
                SerialLogger::Log("\r\n");
                if (bad > 40) break;
            }
        }
        DbgWatch::Dump("ffenv2");   // kurono.envwatch writers of the env page
        // rust panics end in RustMozCrash: `mov gMozCrashReason@GOT(%rip),%rax;
        // mov %rdx,(%rax); movslq %esi,%rax; xor %ecx,%ecx` then the null store
        // at rip. the reason is the formatted panic message.
        uint8_t rc[15];
        if (user_peek(as, rip - 15, rc, 15) &&
            rc[0] == 0x48 && rc[1] == 0x8B && rc[2] == 0x05 &&
            rc[7] == 0x48 && rc[8] == 0x89 && rc[9] == 0x10 &&
            rc[13] == 0x31 && rc[14] == 0xC9) {
            int32_t disp = (int32_t)(rc[3] | rc[4] << 8 | rc[5] << 16 | (uint32_t)rc[6] << 24);
            uint64_t got = rip - 15 + 7 + (int64_t)disp, var = 0, str = 0;
            char msg[200];
            int n = 0;
            if (user_peek(as, got, &var, 8) && user_peek(as, var, &str, 8) && str) {
                while (n < (int)sizeof(msg) - 1 && user_peek(as, str + n, &msg[n], 1) && msg[n]) n++;
            }
            msg[n] = 0;
            SerialLogger::Log("[ffault] RUST PANIC: ");
            SerialLogger::Log(msg);
            SerialLogger::Log("\r\n");
        }
        uint8_t code[17];
        if (user_peek(as, rip - 17, code, 17) &&
            code[0] == 0x48 && code[1] == 0x8B && code[2] == 0x0D &&
            code[7] == 0x48 && code[8] == 0x89 && code[9] == 0x01 &&
            code[10] == 0x31 && code[11] == 0xC0 && code[12] == 0xB9) {
            int32_t disp = (int32_t)(code[3] | code[4] << 8 | code[5] << 16 | (uint32_t)code[6] << 24);
            uint32_t line = code[13] | code[14] << 8 | code[15] << 16 | (uint32_t)code[16] << 24;
            uint64_t got = rip - 17 + 7 + (int64_t)disp, var = 0, str = 0;
            char msg[200];
            int n = 0;
            if (user_peek(as, got, &var, 8) && user_peek(as, var, &str, 8) && str) {
                while (n < (int)sizeof(msg) - 1 && user_peek(as, str + n, &msg[n], 1) && msg[n]) n++;
            }
            msg[n] = 0;
            SerialLogger::Log("[ffault] MOZ_CRASH line ");
            SerialLogger::LogDec((int)line);
            SerialLogger::Log(": ");
            SerialLogger::Log(msg);
            SerialLogger::Log("\r\n");
        }
    }
}
namespace lsx {

}
void LinuxSyscall::DumpThreadsSymbolized(uint64_t as, const char* why) {
    if (!as) return;
    SerialLogger::Log("[ffsnap] begin "); SerialLogger::Log(why ? why : "");
    SerialLogger::Log("\r\n");
    int guard = 0;
    for (Process* p2 = Scheduler::ready_queue; p2 && guard < 512; p2 = p2->next, guard++) {
        if (!p2->is_user() || p2->address_space != as) continue;
        SerialLogger::Log("[ffsnap] pid="); SerialLogger::LogDec((int)p2->pid);
        SerialLogger::Log(" "); SerialLogger::Log(p2->name);
        SerialLogger::Log(" st="); SerialLogger::LogDec((int)p2->state);
        SerialLogger::Log(" nr="); SerialLogger::LogDec((int)p2->user_frame.rax);
        SerialLogger::Log(" rip="); LogSymAddr(as, p2->user_frame.rip);
        SerialLogger::Log(" |");
        log_stack_syms(as, p2->user_frame.rsp, 384, 14);
        SerialLogger::Log("\r\n");
    }
    SerialLogger::Log("[ffsnap] end\r\n");
}
namespace lsx {

// kurono.usnap=N: every user thread of every address space, symbolized,
// plus the live vfork links. the disklog worker calls it every N s with kls
// held, so a stall where nothing runs (no syscall, no preempt sample) still
// names the parked thread and its syscall.
}
void LinuxSyscall::DumpAllUserThreads(const char* why) {
    uint64_t seen[32]; int ns = 0;
    int guard = 0;
    for (Process* q = Scheduler::ready_queue; q && guard < 2048; q = q->next, guard++) {
        if (!q->is_user() || q->reaped || !q->address_space) continue;
        bool dup = false;
        for (int i = 0; i < ns; i++) if (seen[i] == q->address_space) { dup = true; break; }
        if (dup || ns >= 32) continue;
        seen[ns++] = q->address_space;
        DumpThreadsSymbolized(q->address_space, why);
        ff_dump_waiters_impl(q->address_space, 40);   // pid@uaddr e<expected> p<phys> v<live value>
        DbgWatch::Dump("usnap");   // kurono.dbgwatch writers of the watched word
    }
    for (int i = 0; i < 16; i++) {
        if (!g_vfork_links[i].active) continue;
        SerialLogger::Log("[usnap] vfork child=");
        SerialLogger::LogDec(g_vfork_links[i].child ? (int)g_vfork_links[i].child->pid : -1);
        SerialLogger::Log(" parent=");
        SerialLogger::LogDec(g_vfork_links[i].parent ? (int)g_vfork_links[i].parent->pid : -1);
        SerialLogger::Log("\r\n");
    }
}
namespace lsx {

}
bool g_exit_wait = true;   // kurono.exitwait=0
int32_t LinuxSyscall::sys_exit_group(uint32_t code) {
    lsx::fmap_flush_all();   // MAP_SHARED writes reach their files at exit
    // a fatal signal that is already pending (posted while the task was parked
    // in a sleep: the wake hands it EINTR and resumes it straight to user space,
    // so the signal had not acted yet) decides how the process ended. without
    // this, `kill` of a sleeping `sleep` (and timeout(1)) reported exit 0
    // instead of death by the signal
    if (g_exit_pending_sig && (int)code >= 0) {   // a negative code already names its signal
        LinuxProcess* xp = Current();
        if (xp) {
            uint64_t d = __atomic_load_n(&xp->sig_pending, __ATOMIC_ACQUIRE) & ~xp->sig_blocked;
            for (int sig = 1; sig < 64 && d; sig++) {
                if (!(d & (1ull << sig))) continue;
                if (sig_is_fatal_default(xp, sig)) { code = (uint32_t)(128 + sig); break; }
            }
        }
    }
    // exit_group ends the whole thread group. helper threads that stay alive after main quits keep the
    // launcher from getting the exit code, and the profile lock stays held. the siblings are killed the way
    // the fatal signal path kills them, and then the normal exit runs.
    {
        // the exit group kill and the leader handshake run without kls. each structure has its own lock, and the
        // destroy is claimed by a CAS, so kls only added ordering between concurrent exits. with the default
        // free-later ring no entries leak. kurono.churn=1 with kurono.freelater=512 shows the ring size leaks.
        // kurono.kls.xg=global puts the hold back.
        static int s_xg_off = -1;
        if (s_xg_off < 0)
            s_xg_off = (ls_kls_global() || ls_boot_flag("kurono.kls.xg=global")) ? 0 : 1;
        struct XgKls {
            bool took = false;
            bool want;
            XgKls(bool w) : want(w) {
                if (want && !LinuxSyscall::KlsHeldHere()) { kls_lock(); took = true; }
            }
            void drop() { if (took) { kls_unlock(); took = false; } }
            ~XgKls() { drop(); }
        } xk(!s_xg_off);
        Process* task = Scheduler::GetCurrentProcess();
        // a CLONE_VM|CLONE_VFORK child (posix_spawn / vfork, e.g. a shell whose command failed
        // to exec and does _exit(127)) shares the parent's address space until execve, so the
        // group walk below would kill the parent and all its threads. linux's exit_group only
        // ends the caller's own thread group, so a pending vfork child just exits itself and
        // sys_exit wakes the parent.
        if (task && task->is_user() && !vfork_is_child(task)) {
            Process* gl = region_owner(task);
            plim::robust_group_exit(task);
            plim::capture_death(find_process_index_by_task(gl ? gl : task));   // before the siblings go
            if (Scheduler::KillProcessGroupAsync(gl ? gl->pid : task->pid, task) &&
                gl && gl != task) {
                // a non-leader thread called exit_group: the group's waited-for process is the
                // leader, which the kill marked -9 and which will never run its own sys_exit.
                // hand the parent the real exit_group code and wake it.
                int gi = find_process_index_by_task(gl);
                LinuxProcess* glp = nullptr;
                Process* glt = nullptr;
                Process* pt = nullptr;
                bool marked = false, woke = false, reaped = false;
                uint64_t sptr = 0; uint32_t sval = 0;
                {
                    // the leader record is claimed only when the wake hands it
                    // to this path, so an elided wait4 cannot free it under the
                    // status stores.
                    ProcGuard pg;
                    glp = gi >= 0 ? GetProcess(gi) : nullptr;
                    if (glp && glp->active && !glp->exited && !g_proc_reaping[gi] && !g_proc_exiting[gi]) {
                        glp->exit_code = (int)code;
                        glp->exited = true;
                        gl->exit_code = (int)code;
                        glt = glp->task;
                        marked = true;
                        if (glt)
                            woke = wake_waiting_parent_locked(glp, gi, glt, &pt, &sptr, &sval, &reaped);
                    }
                }
                if (marked) {
                    plim::proc_death(gi);
                    post_sigchld(glp);
                    if (woke) {
                        // futex ordering: status first, then claim + publish under the
                        // state lock (exit runs off kls now).
                        user_write_u32_kls(pt, sptr, sval);
                        uint64_t sf; Scheduler::StateLock(&sf);
                        if (wake_blocked_claim(pt)) { pt->sleep_ticks = 0; wake_publish_ready(pt); }
                        Scheduler::StateUnlock(sf);
                    }
                    if (reaped) {
                        release_dead_thread_records(glp, glt);
                        sig_group_release(glt);
                        Scheduler::ReapProcess(glt);
                        destroy_process_body(gi);
                    }
                }
            }
            // wait for siblings to leave their cpus before tearing down the space. the kill only marks
            // them, and a sibling still running on another cpu can fault and leak the whole space after
            // waitpid. bounded at 2 s with kls released. kurono.exitwait=0 skips it.
            xk.drop();   // the elided path's kls ends with the handshake
            if (g_exit_wait && task->address_space) {
                uint64_t t0 = Timer::GetRealMs64();
                while (Scheduler::AsRunningOnOtherCpu(task->address_space, task) &&
                       Timer::GetRealMs64() - t0 < 2000) {
                    Scheduler::KickIdleCpu();
                    kls_relax_sleep_ms(1);
                }
            }
        }
    }
    return sys_exit(code);
}
namespace lsx {

}
int32_t LinuxSyscall::sys_waitpid(uint32_t pid, uintptr_t status, uint32_t options) {
    // old mode: a killed child's group is only marked and queued for the deferred reaper, which the
    // parent starves while it owns the bsp. queued address spaces keep copy-on-write frames shared,
    // so every later parent write copies them. reap ready children first.
    if (!Scheduler::SchedV2()) Scheduler::DrainDeferredReaps();

    LinuxProcess* parent = Current();
    Process* parent_task = Scheduler::GetCurrentProcess();
    if (!parent || !parent_task || !parent_task->is_user()) return -10;

    int32_t requested_pid = (int32_t)pid;
    bool any_child = requested_pid <= 0;
    if (options & ~(1u | 2u | 8u | 0xE0000000u)) return -22;
    if (requested_pid == (int32_t)0x80000000) return -3;
    uint32_t c0 = SMP::CpuIndex(); if (c0 >= SMP_MAX_CPUS) c0 = 0;
    const uint64_t rusage = (g_x64_entry[c0] && current_syscall_frame) ? current_syscall_frame->r10 : 0;
    const int wslot = lp_slot_of(parent);
    plim::set_wait_restart(wslot, false);
    // process group forms: 0 = the caller's group, < -1 = group -pid
    const uint32_t want_pgrp = requested_pid == 0 ? parent->pgid : (requested_pid < -1 ? (uint32_t)-requested_pid : 0);
    const bool autoreap = plim::autoreaps(parent);
    // the child's exit can only finish a plain wait by itself. the rest re-scan
    // a wait a signal handler may have to interrupt re-scans too: the direct
    // completion only ever returns a child
    bool caught = false;
    {
        Process* l = region_owner(parent_task);
        LinuxSigaction a;
        for (int s = 1; l && !caught && s < 64; s++)
            if (s != 17 && sig_action_get(l, s, &a) && a.handler > 1) caught = true;
    }
    const bool rescan = want_pgrp || rusage || autoreap || caught;
    int owner_tries = 0;
    poll_unregister(parent_task);   // a leftover poll registration must not end this wait early

    for (;;) {
        bool found_child = false, reap = false, reap_late = false, live_possible = false, exiting_possible = false;
        bool arm_switch = false, arm_restart = false, owned = false;
        int reap_i = -1, job_i = -1, job_pid = 0, job_report = 0;
        uint32_t job_status = 0;
        Process* reap_task = nullptr;
        int reap_code = 0; int32_t reap_pid = 0;
        {
            ProcGuard pg;
            for (int i = 0; i < LINUX_MAX_PROCS; i++) {
                LinuxProcess* child = GetProcess(i);
                if (!is_group_child(child, parent, parent_task)) continue;
                if (!any_child && child->pid != (uint32_t)requested_pid) continue;
                if (want_pgrp && child->pgid != want_pgrp) continue;

                // already reported to somebody: no child any more, WNOHANG said 0 for it
                if (g_proc_reaping[i] == 1 && g_wait_claim) continue;
                found_child = true;
                // a record another reaper owns is being torn down right now: it can
                // give this waiter neither a report nor a wake, so do not count it
                // as a live child (the !task test below must not run first).
                // unless nobody was told yet: that one is still to come
                if (g_proc_reaping[i]) { if (g_proc_reaping[i] == UNTOLD) exiting_possible = true; continue; }
                // WUNTRACED / WCONTINUED: a stopped (or continued) child is reported once
                if (!child->exited && child->task) {
                    int cs = lp_slot_of(child);
                    if (cs >= 0 && cs < LINUX_MAX_PROCS && g_job_report[cs] &&
                        ((g_job_report[cs] == 1 && (options & 2u)) || (g_job_report[cs] == 2 && (options & 8u)))) {
                        job_i = cs; job_pid = (int)child->pid; job_report = g_job_report[cs];
                        g_job_report[cs] = 0;
                        break;
                    }
                }
                if (!child->exited || !child->task) { live_possible = true; continue; }
                if (g_proc_exiting[i]) {
                    // its only wait4 wake already ran, before this waiter armed. the
                    // exit body will clear the flag but will NOT wake us again, so
                    // park on a restart frame (timer) and re-scan instead of the
                    // plain switch - arming here would sleep forever.
                    exiting_possible = true;
                    continue;
                }
                g_proc_reaping[i] = 1;
                reap_i = i; reap_task = child->task;
                reap_late = reap_must_wait_locked(i, reap_task);
                if (!reap_late) child->task = nullptr;
                reap_code = child->exit_code; reap_pid = (int32_t)child->pid;
                reap = true;
                plim::charge_parent(i);
                break;
            }
            owned = exiting_possible && !reap && job_i < 0;
            if (owned && g_wait_claim && owner_tries < 50) {
                // nothing is armed, look again below
            } else if (job_i >= 0) {
                // capture the stop report while the job slot is stable
                if (status)
                    job_status = job_report == 1 ? (((uint32_t)g_job_stopsig[job_i] << 8) | 0x7fu) : 0xffffu;
            } else if (!reap && found_child && !(options & 1u) && current_syscall_frame) {
                // the wake of one that is still exiting may be over: with another child alive it armed for
                // that one and slept on
                if (rescan || (exiting_possible && g_wait_claim)) {
                    arm_restart = live_possible || exiting_possible;
                } else if (live_possible) {
                    if (conn_signal_acts(parent)) {
                        arm_restart = true;
                    } else {
                        int pslot = lp_slot_of(parent);
                        proc_wait_arm_locked(parent_task, any_child ? 0 : (uint32_t)requested_pid,
                                             status, (uint8_t)options, pslot);
                        // direct arm keeps the syscall frame; only an exit or stop waker may wake it
                        // a tick count left by an earlier park would end this wait early
                        uint64_t sf; Scheduler::StateLock(&sf); Scheduler::SetLiveState(parent_task, Process_Blocked); parent_task->sleep_ticks = 0; Scheduler::StateUnlock(sf);
                        arm_switch = true;
                    }
                } else if (exiting_possible) {
                    arm_restart = true;   // no arm: the exit wake is already gone
                }
            }
        }
        if (owned && wait_for_owner(&owner_tries)) continue;
        if (arm_restart) {
            if (conn_signal_acts(parent)) return proc_wait_interrupted(parent, 61);
            plim::set_wait_restart(wslot, true);
            if (poll_try_deschedule(parent, 61)) return 0;   // re-scan after the exit body
            plim::set_wait_restart(wslot, false);
            kls_relax_sleep_ms(1);
            continue;
        }
        if (job_i >= 0) {
            if (status) user_write_u32_kls(parent_task, status, job_status);
            return job_pid;
        }
        if (reap) {
            if (status) user_write_u32_kls(parent_task, status, wait_status_of(reap_code));
            if (rusage) plim::copy_child_rusage(reap_i, rusage);
            LinuxProcess* child = GetProcess(reap_i);
            if (reap_late) {
            } else if (child) {
                release_dead_thread_records(child, reap_task);
                sig_group_release(reap_task);
                Scheduler::ReapProcess(reap_task);
                destroy_process_body(reap_i);
            } else {
                ProcGuard pg; g_proc_reaping[reap_i] = 0;
            }
            lsx::fmap_sweep();   // a killed child's shared file pages
            lsx::Ext4MapReap();
            lsx::ino_gc();
            return reap_pid;
        }
        if (!found_child) return -10;
        if (options & 1u) return 0;                 // WNOHANG: nothing to report yet
        if (!live_possible && !exiting_possible) return -10;   // only owned records left: ECHILD
        if (!current_syscall_frame) return -11;
        if (!arm_switch) return 0;                  // defensive: nothing was armed

        if (!switch_to_ready_user(current_syscall_frame)) {
            bool woke = false;
            {
                ProcGuard pg;   // one hold: the child may exit between a check and a disarm
                if (!parent_task->waiting_for_child) woke = true;
                else proc_wait_disarm_locked(parent_task);
            }
            if (woke) {
                // the waker disarms before its status store and claim, so wait
                // while Blocked to let both land before returning to user space.
                while (__atomic_load_n((int*)&parent_task->state, __ATOMIC_ACQUIRE) == (int)Process_Blocked)
                    kls_relax_sleep_ms(1);
                bool restart = false;
                {
                    uint64_t sf; Scheduler::StateLock(&sf);
                    restart = parent_task->user_frame.rip != current_syscall_frame->rip;
                    if (parent_task->state != Process_Terminated) Scheduler::SetLiveState(parent_task, Process_Running);
                    Scheduler::StateUnlock(sf);
                }
                if (restart) {   // a stop or continue report rewound the frame
                    current_syscall_frame->rip -= 2;
                    return 61;
                }
                // the child's exit completed this wait while the switch failed.
                // the waker wrote the pid into the saved user_frame and cleared
                // the handshake; return it through THIS frame (the entry copies
                // it to rax) and make sure the cpu keeps owning the task.
                return (int32_t)parent_task->user_frame.rax;
            }
            { uint64_t sf; Scheduler::StateLock(&sf); Scheduler::SetLiveState(parent_task, Process_Running); Scheduler::StateUnlock(sf); }
            // when there is no other thread to run, a blocking wait parks here instead of failing with EAGAIN. a shell
            // reads EAGAIN as "no child to wait for", and a job control shell would then read the tty from the
            // background. the wait parks on the restart frame, like a blocking read, and is run again every few ticks
            // until a child changes state.
            if (poll_try_deschedule(parent, 61)) return 0;
            if (SMP::CpuIndex() == 0) pump_ui_throttled();
            kls_relax_sleep_ms(1);
            if (!current_syscall_frame) return -11;
            current_syscall_frame->rip -= 2;
            return 61;
        }
        return 0;
    }
}
namespace lsx {

// the shared tail of a successful exec: the task has a new space, so retire the old. a vfork
// child shares the old space with its suspended parent, so wake the parent and keep the space;
// otherwise free it unless a sibling still lives in it.
static void exec_destroy_old_as(Process* task, uint64_t old_as) {
    // straggler guard. a sibling clone thread that is still live in old_as must not have its page tables freed
    // under it, so on any hit the tables are leaked instead. a thread that has just ended leaves the space
    // within a tick.
    for (int i = 0; i < 50 && Scheduler::AddressSpaceLiveElsewhere(old_as, task); i++) kls_relax_sleep_ms(1);
    if (!Scheduler::AddressSpaceLiveElsewhere(old_as, task)) {
        bool dmmh = lsx::mm_lock_as(old_as);   // step B: as-destroy is an mm writer
        // deferred off kls the mm stripe is the only serializer: if it was refused
        // (only possible in the mm revert, which disables the deferral), take kls
        // like scheduler.cpp destroy_as_serialized does. kls -> mm is the rank order.
        bool kh = !dmmh && !LinuxSyscall::KlsHeldHere();
        if (kh) kls_lock();
        KernelVMM::DestroyAddressSpace(old_as);
        if (kh) kls_unlock();
        if (dmmh) lsx::mm_unlock_as(old_as);
    } else {
        SerialLogger::Log("[asguard] execve leak: old as live elsewhere\r\n");
    }
}

// kurono.kls.execretire=global: destroy the old image inside execve's kls hold again.
// the deferral needs the mm locks live (they serialize the page-table free off kls)
// and the exec build off kls. it was ~150 us of every ~210 us execve hold.
static bool exec_retire_defer_on() {
    static int8_t s = -1;
    if (s < 0) s = (exec_off_kls() && lsx::mm_locks_on() && !ls_boot_flag("kurono.kls.execretire=global")) ? 1 : 0;
    return s == 1;
}

// with defer, a non-vfork retire hands the old space back through *defer instead of
// destroying it here: sys_execve destroys it after the kls release (ExecRetire). the
// space is private by then: task->address_space names new_as, the vfork case keeps
// its wake here, and the straggler check runs at destroy time.
static void exec_retire_old_as(Process* task, uint64_t old_as, uint64_t* defer = nullptr) {
    if (vfork_wake_parent(task)) {
        /* shared AS retained for the resuming vfork parent */
    } else if (defer) {
        *defer = old_as;
    } else {
        exec_destroy_old_as(task, old_as);
    }
}


// x86_64 dynamic execve: load `resolved` (an elf64 dynamic PIE, e.g. firefox
// re-execing /proc/self/exe for a content process) via ld-kurono ExecPIE into a
// FRESH address space for the calling task, copying argv/envp out of the caller's
// still-active old AS first, then rewrite the syscall frame to the new entry.
// mirrors the i386 static path but for elf64 dynamic binaries.
static int32_t execve_dynamic64(const char* resolved, uintptr_t argv_u, uintptr_t envp_u,
                                LinuxProcess* proc, Process* task,
                                const char* const* pre = nullptr, int npre = 0,
                                uint64_t* retire_defer = nullptr,
                                uint8_t* given = nullptr, int given_sz = 0) {   // an image already read, ours to free
    const bool off_kls = exec_off_kls();   // kurono.kls.exec=global reverts
    int fsz = given ? given_sz : KVFS::GetFileSize(resolved);
    if (fsz <= 0 && Ext4::IsMounted()) {   // a 64-bit program on the data volume
        int64_t es = Ext4::FileSize(resolved);
        if (es > 0 && es <= 0x7FFFFFFF) fsz = (int)es;
    }
    xph_mark(0);   // [klsphase] exec pre
    if (fsz <= 0) return -2;
    // a CLONE_VM|CLONE_VFORK child is a thread only while it shares the suspended parent's address
    // space, until exec succeeds. capture the link before the parent wake clears it: after exec it
    // a new space and must become a normal process, or its exit will free the slot waitpid needs.
    const bool was_vfork_child = vfork_is_child(task);
    // a big image the vfs only borrows (WriteFileStatic) is loaded in place. copying it would
    // mean a 300 mb kernel heap block plus a 300 mb copy under the vfs lock on every
    // re-exec. ExecPIE copies the segments out, so nothing keeps the pointer.
    const uint8_t* borrowed = nullptr;
    if (!given && fsz >= (16 << 20)) {
        KVFSNode* bn = KVFS::Resolve(resolved);
        if (bn && bn->is_file() && bn->content && bn->content_capacity == 0 &&
            bn->size == (uint32_t)fsz && !KernelHeap::IsValidBlock(bn->content))
            borrowed = bn->content;
    }
    // the record is snapshotted before the first window where kls is dropped. a SIGKILL plus the parent's
    // wait4 can destroy it, and a fork can publish the slot again while no kls is held. so both windows are
    // followed by exec_record_alive.
    const int      my_pidx = LinuxSyscall::GetCurrentIndex();
    const uint32_t my_lpid = proc->pid;
    const uint32_t my_gen  = (my_pidx >= 0 && my_pidx < LINUX_MAX_PROCS) ? g_proc_gen[my_pidx] : 0;
    // args window, KLS DROPPED (kurono.kls.execargs=global keeps it held)
    // the image buffer (a heap block of the whole file: >= 256 kb comes zeroed from the
    // pmm), the argv/envp buffers and the copy-in from the caller's own, still active
    // address space are private to this call. ~19 of the ~50 us execve held kls for.
    static int8_t s_args_off = -1;
    // the copy-in reads the caller's page tables: off kls only while the mm stripe
    // serializes them (the mm revert flags put munmap/faults/kmemx back on kls).
    if (s_args_off < 0) s_args_off = (off_kls && lsx::mm_locks_on() && !ls_boot_flag("kurono.kls.execargs=global")) ? 1 : 0;
    const bool args_off = s_args_off == 1;
    int kda = args_off ? LinuxSyscall::KlsDropAll() : 0;
    uint8_t* image = given ? given : borrowed ? (uint8_t*)borrowed : (uint8_t*)KernelHeap::Alloc((uint32_t)fsz);
    auto drop_image = [&]() { if (image && !borrowed) KernelHeap::Free(image); };
    // the image READ itself moved into the kls-dropped build window below: it is the
    // first real cost (up to 300 mb) and the bytes are private until publication.

    // copy argv/envp out of the caller's address space (still active here). the copies
    // are uaccess reads, safe against a sibling's munmap without kls.
    ExecArgs args = { nullptr, nullptr, nullptr, 0, 0 };
    int args_rc = exec_args_collect((uint64_t)argv_u, (uint64_t)envp_u, 8, pre, npre, &args);
    const char** av = args.av;
    const char** ev = args.ev;
    bool env_preload = false;
    for (int i = 0; ev && ev[i]; i++)
        if (ls_starts(ev[i], "LD_PRELOAD=") && ev[i][11]) { env_preload = true; break; }

    if (args_off) { LinuxSyscall::KlsRestore(kda); xph_start(); }   // [klsphase]: the window is not held
    bool args_rec = true;
    if (args_off) {
        ProcGuard pg;
        args_rec = exec_record_alive(proc, my_pidx, my_lpid, my_gen, task) &&
                   // a sibling's exit_group only marks the threads Terminated (not their
                   // records): stop here, before any address-space work.
                   __atomic_load_n(&task->state.v, __ATOMIC_ACQUIRE) != Process_Terminated;
    }
    if (!image || args_rc || !args_rec) {
        drop_image();
        exec_args_free(&args);
        if (!args_rec) return -4;   // -EINTR: killed and reaped during the window
        return args_rc ? args_rc : -12;
    }
    // claude started by any launcher gets the CLAUDE.ENV login and the defaults
    // the kernel `claude` command sets (see ClaudeHost::AugmentExecEnv)
    if (ClaudeHost::IsClaudeBinary(resolved)) {
        int en = 0; while (ev[en]) en++;
        ClaudeHost::AugmentExecEnv(ev, en, en + EXEC_ENV_SPARE);
    } else if (OpenCodeHost::IsOpenCodeBinary(resolved)) {
        int en = 0; while (ev[en]) en++;
        OpenCodeHost::AugmentExecEnv(ev, en, en + EXEC_ENV_SPARE);   // OPENCODE.ENV keys + defaults
    }
    proc_store_cmdline(proc, av);   // /proc/<pid>/cmdline after this exec
    xph_mark(1);   // [klsphase] exec args

    uint64_t old_as = task->address_space;
    mmap_dead_post(old_as);
    uint64_t new_as = KernelVMM::CreateAddressSpace();
    if (!new_as) {
        drop_image(); exec_args_free(&args);
        return -12;
    }
    task->address_space = new_as;
    const uint64_t U_STACK_TOP   = 0x40200000ULL;
    const uint64_t U_STACK_BYTES = 8ULL * 1024 * 1024;
    const uint64_t sbase         = U_STACK_TOP - U_STACK_BYTES;
    // activate new_as before ExecPIE so loader writes land in the new space, not the old one. a
    // vfork child shares the old space with its parent, so loading through it corrupts the parent and
    // leaves the child stack unmapped. the initial launch already does this.
    KernelVMM::ActivateAddressSpace(new_as);
    HAL::SetKernelStack(task->kernel_stack_top);

    // snapshot what the kls-dropped window needs from LinuxProcess. a SIGKILL and wait4 can
    // destroy it and a fork can republish the slot while no kls is held, so do not read fields live;
    // revalidate before publishing name and fds.
    const uint32_t my_uid  = proc->uid;
    const uint32_t my_gid  = proc->gid;

    // private image build, KLS DROPPED (kurono.kls.exec=global reverts)
    // everything here writes only new_as / kernel buffers, and the task is the
    // current one on this cpu, so no other cpu can fork/reap it mid-build. the
    // region table and the mmap arena are NOT touched here: they are published
    // under kls below, so a failed load leaves the caller's old image intact.
    uint64_t entry = 0, rsp = 0;
    const uint64_t old_stack_top = task->user_stack_top;   // restored on a failed load
    bool read_ok = true, stack_ok = true, ok = false;
    xph_mark(2);   // [klsphase] exec as
    int kd = off_kls ? LinuxSyscall::KlsDropAll() : 0;
    if (!borrowed && !given) {
        int got = KVFS::ReadFile(resolved, image, (uint32_t)fsz);
        // a 64-bit program on the data volume: read the image from ext4
        if (got != fsz && Ext4::IsMounted()) got = Ext4::ReadWholeFile(resolved, image, (uint32_t)fsz);
        if (got != fsz) read_ok = false;
    }
    if (read_ok) {
        // map a fresh writable user stack in new_as. ExecPIE writes argv, envp and auxv to user_stack_top
        // but does not map the stack, and a vfork child's top is its old child_stack, unmapped in the new
        // space. without this the first stack push faults.
        void* ustk = PMM::AllocBytes((size_t)U_STACK_BYTES);
        if (!ustk) stack_ok = false;
        else {
            for (uint64_t off = 0; off < U_STACK_BYTES; off += PAGE_SIZE) {
                KernelVMM::MapPageInAddressSpace(new_as, sbase + off,
                                                 (uint64_t)(uintptr_t)ustk + off,
                                                 PTE_USER | PTE_WRITABLE);
            }
            task->user_stack_top = U_STACK_TOP - 16;
            ok = LdKurono::ExecPIE(task, image, (uint64_t)fsz, resolved, av, ev,
                                   my_uid, my_gid, &entry, &rsp, borrowed != nullptr);
        }
    }
    if (off_kls) LinuxSyscall::KlsRestore(kd);
    xph_start();   // [klsphase] exec: the dropped window is not part of the hold
    // kls is held again after the load. the record may have been reaped and its slot reused by a fork
    // while the build ran, so publish only if it is still this process. otherwise fail EINTR and skip
    // the CLOEXEC sweep, which would close a stranger's fds.
    bool rec_ok = true;
    if (off_kls) {
        ProcGuard pg;   // g_proc_lock: reads the claim/exited/gen writers' state atomically
        rec_ok = exec_record_alive(proc, my_pidx, my_lpid, my_gen, task);
    }
    // the new image stands: now the other threads end. before this point a failure leaves the program
    // as it was, all of its threads included
    bool as_left = false;
    if (read_ok && stack_ok && ok && rec_ok && !was_vfork_child) {
        LinuxProcess* was = proc;
        rec_ok = exec_end_group(&proc, task, old_as, &as_left);
        if (rec_ok && proc != was) proc_store_cmdline(proc, av);
    }
    drop_image(); exec_args_free(&args);
    if (!read_ok || !stack_ok || !ok || !rec_ok) {
        task->address_space = old_as;                 // keep the caller's AS live
        task->user_stack_top = old_stack_top;         // it names a stack in the OLD AS
        KernelVMM::ActivateAddressSpace(old_as);      // restore (we activated new_as above)
        KernelVMM::DestroyAddressSpace(new_as);       // private, needs no mm lock
        if (!rec_ok) return -4;                       // EINTR: killed/reaped during the build
        if (!read_ok) return -2;
        if (!stack_ok) return -12;
        SerialLogger::Log("execve: ld-kurono failed to load dynamic image\r\n");
        return -8;
    }

    xph_mark(3);   // [klsphase] exec chk
    // publish the new image's region table and arena under kls. wiping the old table writes the
    // old address space's mm state, so hold its mm lock for that span only, never across ExecPIE or
    // I/O. a failed load leaves the old table intact.
    {
        bool emmh = lsx::mm_lock_as(old_as);
        memset(task->regions, 0, sizeof(task->regions));
        rext_release_owner(task);   // item 10: the old image's extension chunks
        if (emmh) lsx::mm_unlock_as(old_as);
    }
    task->next_mmap_base = USER_MMAP_BASE;
    // reserve the main thread's stack in the region table. without it the mmap arena reaches
    // the stack range and hands it to a clone thread, whose buffer overwrites the main frame.
    // mark it so it does not coalesce with heap or mmap regions.
    add_region(task, sbase, U_STACK_TOP, PTE_USER | PTE_WRITABLE,
               USER_REGION_STACK);

    // debug trace gated off: name every dynamic execve (which child re-execs), one line per
    // exec.
    if (false) {
        SerialLogger::Log("[exv] pid="); SerialLogger::LogDec((int)my_lpid);
        SerialLogger::Log(" "); SerialLogger::Log(resolved);
        SerialLogger::Log("\r\n");
    }

    if (g_vfdbg) {
        SerialLogger::Log("[vfdbg] exec pid="); SerialLogger::LogDec((int)task->pid);
        SerialLogger::Log(" lpid="); SerialLogger::LogDec((int)my_lpid);
        SerialLogger::Log(" "); SerialLogger::Log(resolved);
        SerialLogger::Log(" vf="); SerialLogger::LogDec(was_vfork_child ? 1 : 0);
        SerialLogger::Log(" flags="); SerialLogger::LogHex((uint32_t)task->flags);
        SerialLogger::Log(" old="); SerialLogger::LogHex64(old_as);
        SerialLogger::Log(" new="); SerialLogger::LogHex64(new_as);
        SerialLogger::Log(" cpu="); SerialLogger::LogDec((int)SMP::CpuIndex());
        SerialLogger::Log("\r\n");
    }
    // new_as already activated + kernel stack set above (before ExecPIE). if this
    // task is a vfork child (posix_spawn), old_as is SHARED with the suspended
    // parent: wake the parent and do NOT destroy the shared address space.
    // otherwise old_as is our own previous image - free it.
    xph_mark(4);   // [klsphase] exec reg
    // one owner: a leader destroys his old space here (deferred past the kls release), a thread leaves
    // it to the leader it had, whom the reaper takes down with it. a vfork child never had one
    if (was_vfork_child) vfork_wake_parent(task);
    else if (!as_left) exec_retire_old_as(task, old_as, retire_defer);
    xph_mark(5);   // [klsphase] exec retire

    // the new image starts with default handlers. a vfork child's lookup resolves to itself, because its
    // address space is its own and not the parent's any more.
    sig_exec_reset(region_owner(task) == task ? task : nullptr);
    sysv_sweep();   // the old image's shared memory is detached

    // a task that exec succeeds for always owns a fresh address space, so it is not a thread any more. this
    // holds even for a vfork child whose link was never registered. the thread flag is cleared, so exit keeps
    // the record for waitpid, and a vfork child is marked AP resumable so an application processor can still
    // pick it up.
    task->flags &= ~PROCESS_FLAG_THREAD;
    if (was_vfork_child || as_left) {   // as_left: it was a thread, those may run anywhere
        // old mode: a child pinned off the bsp (spawned by a SpawnDetached daemon on its
        // ap) must stay ap-resumable too, or nothing may run it after the exec.
        if (Scheduler::SchedV2() || (task->cpu_affinity && (task->cpu_affinity & 1u) == 0))
            Scheduler::MarkApResumable(task);
    }

    ls_scpy(task->exe_path, resolved, sizeof(task->exe_path));
    ls_scpy(proc->name, resolved, sizeof(proc->name));
    proc->preload_exec = env_preload;

    current_syscall_frame->rip = entry;
    current_syscall_frame->rsp = rsp;
    current_syscall_frame->rbp = 0;
    current_syscall_frame->rax = 0; current_syscall_frame->rbx = 0;
    current_syscall_frame->rcx = 0; current_syscall_frame->rdx = 0;
    current_syscall_frame->rsi = 0; current_syscall_frame->rdi = 0;
    current_syscall_frame->r8  = 0; current_syscall_frame->r9  = 0;
    current_syscall_frame->r10 = 0; current_syscall_frame->r11 = 0;
    current_syscall_frame->r12 = 0; current_syscall_frame->r13 = 0;
    current_syscall_frame->r14 = 0; current_syscall_frame->r15 = 0;
    current_syscall_frame->rflags = 0x202ULL;
    // reset fs_base to zero on execve, as linux does; musl's __init_tls installs its own. else
    // child inherits the parent's fs_base, runs with the wrong TLS and can fault on its stack canary
    // mid-function.
    {
        constexpr uint32_t MSR_FS_BASE = 0xC0000100;
        __asm__ __volatile__("wrmsr" : : "c"(MSR_FS_BASE), "a"(0u), "d"(0u));
        task->fs_base = 0;
    }
    Scheduler::SaveUserFrame(task, current_syscall_frame, 8);   // site 8 = execve entry
    current_frame_rewritten = true;
    return 0;
}

}
namespace {
// with kurono.kls.exec off, the syscall entry skips kls for execve. so this takes it for the bookkeeping
// half (path and argv, the address space swap, publish) and gives it back on every return. when the entry
// already took kls, the revert flag case, this does nothing and the body never drops it.
struct ExecKls {
    bool took;
    ExecKls() : took(false) {
        if (exec_off_kls() && !LinuxSyscall::KlsHeldHere()) { kls_lock(); took = true; }
    }
    ~ExecKls() { if (took) kls_unlock(); }
};
// the old image's teardown, run after ExecKls released kls (declared before it, so
// destroyed after it). with kls still held (the entry took it: execveat, the revert
// flags) it runs under kls as before, which the kls -> mm order allows.
struct ExecRetire {
    Process* task = nullptr;
    uint64_t as = 0;
    uint64_t* slot() { return lsx::exec_retire_defer_on() ? &as : nullptr; }
    ~ExecRetire() { if (as) lsx::exec_destroy_old_as(task, as); }
};
// read up to `max` bytes of an exec path: the vfs first, then the mounted ext4 volume,
// because a program on the data volume (INTERFACES §4) is not a kvfs node. The volume
// read is the legacy static Ext4:: API; when Ext4Vol lands this is the one place that
// changes. <=0 on failure, like KVFS::ReadFile.
static int exec_read_path(const char* path, void* buf, uint32_t max) {
    int n = KVFS::ReadFile(path, buf, (int)max);
    if (n <= 0 && Ext4::IsMounted()) n = Ext4::ReadWholeFile(path, buf, max);
    return n;
}
}
// execveat: a path as execve does it, or with AT_EMPTY_PATH the file behind the fd,
// a memfd included (its bytes are copied: it has no name to open).
int32_t LinuxSyscall::sys_execveat(int dirfd, uint64_t upath, uint64_t argv, uint64_t envp, uint32_t flags) {
    if (flags & ~0x1100u) return -22;   // AT_EMPTY_PATH, AT_SYMLINK_NOFOLLOW
    LinuxProcess* proc = Current();
    Process* task = Scheduler::GetCurrentProcess();
    if (!proc || !task || !task->is_user() || !current_syscall_frame) return -38;
    char c0 = 0;
    if (UAccess::CopyFromUser(&c0, upath, 1) != 0) return -14;
    if (c0 && (c0 == '/' || dirfd == -100)) return sys_execve(upath, argv, envp);
    if (!c0 && !(flags & 0x1000u)) return -2;
    if (dirfd < 0 || dirfd >= LINUX_MAX_FDS || !proc->fds[dirfd].open) return -9;
    LinuxFd* f = &proc->fds[dirfd];
    if (c0 || f->type != LFD_MEMFD) {
        const char* base = fd_path(f);
        if (!base[0]) return c0 ? -20 : -13;
        PathBuf full(KVFS_MAX_PATH);
        if (!full.ok()) return -12;
        if (!path_copy(full, full.cap, base)) return -36;
        if (c0) {
            int n = ls_slen(full);
            if (n + 2 >= full.cap) return -36;
            if (n == 0 || full[n - 1] != '/') { full[n++] = '/'; full[n] = 0; }
            int64_t un = UAccess::StrNCopyFromUser((char*)full + n, upath, full.cap - n);
            if (un < 0) return -14;
            if (un >= full.cap - n - 1) return -36;
        }
        return sys_execve((uintptr_t)(const char*)full, argv, envp);
    }
    int slot = f->backend_fd;
    if (slot < 0 || slot >= LINUX_SHM_SLOTS) return -9;
    // hold the object while its bytes are copied: a sibling's close must not free it
    const uint8_t* mbase = nullptr;
    uint64_t sz = 0;
    {
        SpinLockGuard sg(g_shm_lock);
        if (!g_linux_shm[slot].used || !shm_fd_names(proc, dirfd, slot)) return -9;
        mbase = g_linux_shm[slot].base; sz = g_linux_shm[slot].size;
        if (sz < 64 || !mbase) return -8;
        if (sz > (256ull << 20)) return -12;
        g_linux_shm[slot].pins++;
    }
    const int xidx = GetCurrentIndex();
    const uint32_t xpid = proc->pid, xgen = xidx >= 0 && xidx < LINUX_MAX_PROCS ? g_proc_gen[xidx] : 0;
    const int kd = KlsDropAll();
    uint8_t* img = (uint8_t*)KernelHeap::Alloc((uint32_t)sz);
    if (img) memcpy(img, mbase, sz);
    KlsRestore(kd);
    { SpinLockGuard sg(g_shm_lock); g_linux_shm[slot].pins--; }
    shm_maybe_release(slot);
    if (!img) return -12;
    bool alive;
    { ProcGuard pg; alive = exec_record_alive(proc, xidx, xpid, xgen, task); }
    if (!alive) { KernelHeap::Free(img); return -4; }
    if (!(img[0] == 0x7F && img[1] == 'E' && img[2] == 'L' && img[3] == 'F' && img[4] == 2)) { KernelHeap::Free(img); return -8; }
    ExecRetire er; er.task = task;
    ExecKls ek;
    int32_t r = execve_dynamic64("/memfd:exec", argv, envp, proc, task, nullptr, 0, er.slot(), img, (int)sz);
    if (r != 0) return r;
    proc = Current();   // a thread that execs goes on as the leader
    for (int cfd = 0; !g_nocloexec && cfd < LINUX_MAX_FDS; cfd++)
        if (proc->fds[cfd].open && (proc->fds[cfd].flags & L_FD_CLOEXEC)) sys_close(cfd);
    ls_scpy(task->exe_path, "/memfd:exec (deleted)", sizeof(task->exe_path));
    return 0;
}

int32_t LinuxSyscall::sys_execve(uintptr_t filename, uintptr_t argv, uintptr_t envp) {
    (void)envp;
    // whether the entry really ran us with kls released (the x64 gate). an int-0x80
    // or revert-flag call arrives with kls held; the prologue drop (below) must not
    // release a hold the entry itself owns. captured before ExecKls takes it.
    const bool entry_elided = !LinuxSyscall::KlsHeldHere();
    ExecRetire _er;   // before _ek: runs after the kls release
    ExecKls _ek;
    xph_start();   // [klsphase] exec

    Process* task = Scheduler::GetCurrentProcess();
    // the elided x64 entry skips the "record appeared while kls was being taken"
    // resync (core does it only on the path that took kls), so do it here now that
    // ExecKls holds kls. a CLONE_VM|CLONE_VFORK (posix_spawn) child starts running
    // before its parent's clone finished filling the record and its first syscall
    // is this execve; without the resync Current() is null and exec fails -38.
    if (!Current() && task) LinuxSyscall::SyncCurrentToTask(task);
    LinuxProcess* proc = Current();
    if (!proc || !task || !task->is_user() || !current_syscall_frame) return -38;
    _er.task = task;

    // SMAP: filename is the caller's string. copy it once so the #! path below
    // (which passes it on as the script argv[0]) never reads user memory raw.
    PathBuf ubuf(4097);
    PathBuf resolved;
    PathBuf origpath;
    KMountPath mpath;
    if (!ubuf.ok() || !resolved.ok() || !origpath.ok()) return -12;
    const char* path = (const char*)(uintptr_t)filename;
    if ((uint64_t)(uintptr_t)path <= USER_SPACE_TOP) {
        int64_t un = UAccess::StrNCopyFromUser(ubuf, (uint64_t)(uintptr_t)path, ubuf.cap);
        if (un < 0) return -14;
        if (un >= KVFS_MAX_PATH) return -36;
        path = ubuf;
    }

    // resolve the path and probe the shebang or ELF header without kls when the entry elided it, the
    // path is plain and no ext4 volume is mounted. a reaped record is revalidated after the window.
    // kurono.kls.execpre=global restores the hold, and an ext4 mount keeps the prologue under kls.
    char hb[256];
    int  hn = -1;
    uint8_t eh[5] = {0,0,0,0,0};
    int  en = -1;
    // keep the prologue under kls for a mounted path (the mount table's volume reads
    // run the slow body) and for the legacy ext4 volume, as before.
    const bool pre_off = entry_elided && exec_pre_elide_on() && !Ext4::IsMounted() &&
                         !MountTable::NeedsSlow(path) && exec_pre_plain(path);
    const int my_pidx = LinuxSyscall::GetCurrentIndex();
    const uint32_t my_lpid = proc->pid;
    const uint32_t my_gen  = (my_pidx >= 0 && my_pidx < LINUX_MAX_PROCS) ? g_proc_gen[my_pidx] : 0;
    int kda = pre_off ? LinuxSyscall::KlsDropAll() : 0;
    { int rr = ResolvePath(path, resolved, KVFS_MAX_PATH, proc); if (rr < 0) { if (pre_off) LinuxSyscall::KlsRestore(kda); return rr; } }
    if (!path_copy(origpath, origpath.cap, resolved)) { if (pre_off) LinuxSyscall::KlsRestore(kda); return -36; }
    // a symlink on a mounted volume that points out of it must exec the targetpath
    if (MountTable::Any()) {
        int mr = MountTable::Resolve(resolved, true, &mpath);
        if (mr < 0) { if (pre_off) LinuxSyscall::KlsRestore(kda); return mr; }
        if (!path_copy(resolved, resolved.cap, mpath.full)) { if (pre_off) LinuxSyscall::KlsRestore(kda); return -36; }
    }
    {
        hn = exec_read_path(resolved, hb, 255);
        if (!(hn >= 3 && hb[0] == '#' && hb[1] == '!')) en = exec_read_path(resolved, eh, 5);   // not a script: ELF magic
    }
    if (pre_off) {
        LinuxSyscall::KlsRestore(kda);
        ProcGuard pg;
        if (!exec_record_alive(proc, my_pidx, my_lpid, my_gen, task)) return -4;   // reaped/republished in the window
    }

    // #! script: exec the interpreter with the script as its first argument. /bin/sh, ash and
    // bash mean the embedded busybox (argv[0] "sh").
    if (hn >= 3 && hb[0] == '#' && hb[1] == '!') {
        {
            const int got = hn < 255 ? hn : 255;
            hb[got] = 0;
            int a = 2; while (hb[a] == ' ' || hb[a] == '\t') a++;
            int b = a; while (hb[b] && hb[b] != ' ' && hb[b] != '\t' && hb[b] != '\n' && hb[b] != '\r') b++;
            if (!hb[b] && got >= 255) return -8;   // the line does not end: a cut name is another program
            // the rest of the line is one argument, as on linux
            int o = b; while (hb[o] == ' ' || hb[o] == '\t') o++;
            int e = o; while (hb[e] && hb[e] != '\n' && hb[e] != '\r') e++;
            if (!hb[e] && got >= 255) return -8;
            while (e > o && (hb[e - 1] == ' ' || hb[e - 1] == '\t')) e--;
            hb[e] = 0;
            const char* optarg = e > o ? hb + o : nullptr;
            hb[b] = 0;
            // per call, not static: execve_dynamic64 reads these through argv with kls
            // dropped, and two #! execs on two cpus would overwrite one shared copy.
            char interp[256];
            PathBuf scr;
            if (!scr.ok()) return -12;
            ls_scpy(interp, hb + a, sizeof(interp));
            if (!path_copy(scr, scr.cap, path)) return -36;
            const char* base = interp; for (int k = 0; interp[k]; k++) if (interp[k] == '/') base = interp + k + 1;
            const char* run = interp; const char* av0 = base;
            if (ls_seq(base, "sh") || ls_seq(base, "ash") || ls_seq(base, "bash")) { run = "/system/bin/busybox"; av0 = "sh"; }
            const char* pre[3] = { av0, optarg ? optarg : (const char*)scr, scr };
            const int npre = optarg ? 3 : 2;
            PathBuf rres;
            if (!rres.ok()) return -12;
            int rrr = ResolvePath(run, rres, KVFS_MAX_PATH, proc);
            if (rrr < 0) return rrr;
            int32_t er = execve_dynamic64(rres, argv, envp, proc, task, pre, npre, _er.slot());
            if (er == 0) proc = Current();   // a thread that execs goes on as the leader
            if (er == 0 && !g_nocloexec) {
                for (int cfd = 0; cfd < LINUX_MAX_FDS; cfd++)
                    if (proc->fds[cfd].open && (proc->fds[cfd].flags & L_FD_CLOEXEC)) sys_close(cfd);
            }
            return er;
        }
    }

    // x86_64 dynamic ELF (firefox re-execs /proc/self/exe for content procs):
    // route through ld-kurono ExecPIE. is_valid_exec_elf below only accepts i386
    // static ELFs, so an elf64 execve would otherwise be rejected.
    {
        if (en < 5 && Ext4::IsMounted()) en = Ext4::ReadWholeFile(resolved, eh, 5);   // no ext4 mount: probe was already done
        if (en >= 5 && eh[0] == 0x7F && eh[1] == 'E' && eh[2] == 'L' && eh[3] == 'F' && eh[4] == 2) {
            int32_t er = execve_dynamic64(resolved, argv, envp, proc, task, nullptr, 0, _er.slot());
            xph_mark(6);   // [klsphase] exec tail
            // close on exec. fds marked O_CLOEXEC or FD_CLOEXEC do not survive into the new image, so a child does not
            // inherit every fd.
            if (er == 0) proc = Current();   // a thread that execs goes on as the leader
            if (er == 0 && !g_nocloexec) {
                for (int cfd = 0; cfd < LINUX_MAX_FDS; cfd++)
                    if (proc->fds[cfd].open && (proc->fds[cfd].flags & L_FD_CLOEXEC)) sys_close(cfd);
            }
            if (er == 0) {
                ls_scpy(task->exe_path, origpath, sizeof(task->exe_path));   // the path given, as without a volume
                xph_mark(7); if (g_klsprof) g_kph_exec_n++;   // [klsphase] exec cloexec
            }
            return er;
        }
    }

    // a static i386 ELF: size the image buffer to the file instead of a fixed 1 MiB,
    // which truncated any larger binary. The vfs answers first, then the mounted
    // data volume (INTERFACES §4); an unknown size keeps the old 1 MiB cap.
    int64_t isz = KVFS::GetFileSize(resolved);
    if (isz <= 0 && Ext4::IsMounted()) isz = Ext4::FileSize(resolved);
    uint32_t icap = (isz > 0 && isz <= (int64_t)(1 << 30)) ? (uint32_t)isz : (1024 * 1024);
    uint8_t* image = (uint8_t*)KernelHeap::Alloc(icap);
    if (!image) return -12;

    int size = exec_read_path(resolved, image, icap);
    if (size <= 0 || !is_valid_exec_elf(image, (uint32_t)size)) {
        KernelHeap::Free(image);
        // an existing file that is not an elf is ENOEXEC: a shell then runs it as a script
        // (the terminal bridge stubs in /system/bin rely on it).
        return size > 0 ? -8 : -2;
    }

    // i386: 4 byte pointers. what does not fit the small stack is refused
    ExecArgs args = { nullptr, nullptr, nullptr, 0, 0 };
    uint32_t* slots = nullptr;
    {
        int rc = exec_args_collect((uint32_t)argv, (uint32_t)envp, 4, nullptr, 0, &args);
        if (!rc) {
            uint64_t need = 64;
            for (int i = 0; i < args.argc + args.envc; i++) {
                const char* s = i < args.argc ? args.av[i] : args.ev[i - args.argc];
                uint64_t n = 0; while (s[n]) n++;
                need += n + 1 + 4;
            }
            if (need > EXEC_STACK_BYTES / 2) rc = -7;
            else if (!(slots = (uint32_t*)KernelHeap::Alloc((uint32_t)((args.argc + args.envc + 1) * 4)))) rc = -12;
        }
        if (rc) { exec_args_free(&args); KernelHeap::Free(image); return rc; }
    }
    struct ArgsGone { ExecArgs* a; uint32_t* s; ~ArgsGone() { exec_args_free(a); KernelHeap::Free(s); } } args_gone{ &args, slots };

    uint64_t new_address_space = KernelVMM::CreateAddressSpace();
    if (!new_address_space) {
        KernelHeap::Free(image);
        return -12;
    }

    uint32_t entry_point = 0;
    uint32_t brk_end = LINUX_BRK_INITIAL;
    if (!load_exec_segments(new_address_space, image, (uint32_t)size, &entry_point, &brk_end)) {
        KernelVMM::DestroyAddressSpace(new_address_space);
        KernelHeap::Free(image);
        return -8;
    }

    void* stack_phys = nullptr;
    uint64_t stack_top = task->user_stack_top + 16;
    if (!map_exec_stack(new_address_space, stack_top, &stack_phys)) {
        KernelVMM::DestroyAddressSpace(new_address_space);
        KernelHeap::Free(image);
        return -12;
    }

    uint64_t new_rsp = 0;
    // this is the i386 elf32 static exec path (is_valid_exec_elf requires
    // EM_386/ELFCLASS32), so argv is a genuine sub-4gb pointer; the explicit
    // narrow keeps the 32-bit stack builder unchanged
    build_exec_stack(stack_phys, stack_top, args, slots, &new_rsp);

    const bool was_vfork_child = vfork_is_child(task);   // before the wake clears the link
    uint64_t old_address_space = task->address_space;
    mmap_dead_post(old_address_space);
    task->address_space = new_address_space;
    KernelVMM::ActivateAddressSpace(new_address_space);
    bool as_left = false;
    if (!was_vfork_child && !exec_end_group(&proc, task, old_address_space, &as_left)) {   // as on the 64-bit path
        task->address_space = old_address_space;
        KernelVMM::ActivateAddressSpace(old_address_space);
        KernelVMM::DestroyAddressSpace(new_address_space);
        KernelHeap::Free(image);
        return -4;
    }
    task->rip = (uintptr_t)entry_point;
    task->rsp = (uintptr_t)new_rsp;
    task->rbp = 0;
    task->user_stack_top = stack_top - 16;
    task->waiting_for_child = false;
    task->waiting_child_pid = 0;
    task->waiting_status_ptr = 0;
    // the previous image's region table and extension chunks are mm state of
    // old_address_space; hold its mm lock for the wipe.
    bool smmh = lsx::mm_lock_as(old_address_space);
    memset(task->regions, 0, sizeof(task->regions));
    rext_release_owner(task);   // item 10: the old image's extension chunks
    if (smmh) lsx::mm_unlock_as(old_address_space);
    task->next_mmap_base = USER_MMAP_BASE_I386;   // a 32-bit image needs its maps below 4 gb

    proc->brk_base = brk_end;
    proc->brk_current = brk_end;
    proc->brk_max = brk_end + 0x01000000U;
    proc->exited = false;
    proc->preload_exec = false;   // no dynamic loader on the i386 static path
    sig_exec_reset(region_owner(task) == task ? task : nullptr);   // posix exec: caught -> SIG_DFL
    ls_scpy(proc->name, origpath, sizeof(proc->name));
    // record the real exec path on the task too, so /proc/self/exe resolves to
    // it (the dynamic-pie path records this in ld-kurono::ExecPIE).
    ls_scpy(task->exe_path, origpath, sizeof(task->exe_path));

    KernelVMM::ActivateAddressSpace(new_address_space);
    HAL::SetKernelStack(task->kernel_stack_top);

    current_syscall_frame->rip = entry_point;
    current_syscall_frame->rsp = new_rsp;
    current_syscall_frame->rbp = 0;
    current_syscall_frame->rax = 0;
    current_syscall_frame->rbx = 0;
    current_syscall_frame->rcx = 0;
    current_syscall_frame->rdx = 0;
    current_syscall_frame->rsi = 0;
    current_syscall_frame->rdi = 0;
    current_syscall_frame->r8 = 0;
    current_syscall_frame->r9 = 0;
    current_syscall_frame->r10 = 0;
    current_syscall_frame->r11 = 0;
    current_syscall_frame->r12 = 0;
    current_syscall_frame->r13 = 0;
    current_syscall_frame->r14 = 0;
    current_syscall_frame->r15 = 0;
    current_syscall_frame->rflags = 0x202ULL;

    // reset TLS base like linux execve (see the dynamic-PIE path for the full
    // rationale): the fresh image must start with fs_base = 0 so musl installs
    // its own TLS, not inherit the parent's fs_base.
    {
        constexpr uint32_t MSR_FS_BASE = 0xC0000100;
        __asm__ __volatile__("wrmsr" : : "c"(MSR_FS_BASE), "a"(0u), "d"(0u));
        task->fs_base = 0;
    }
    Scheduler::SaveUserFrame(task, current_syscall_frame, 8);   // site 8 = execve entry
    current_frame_rewritten = true;

    // a vfork/posix_spawn child shares old_address_space with its suspended parent: the
    // same wake + keep-the-space rule as the 64-bit path, never an unconditional destroy
    // (the parent resumed into a freed pml4 and the cpu triple-faulted).
    if (was_vfork_child) vfork_wake_parent(task);
    else if (!as_left) exec_retire_old_as(task, old_address_space);
    KernelHeap::Free(image);
    // a successful exec always ends the thread identity (same reason as the
    // dynamic path above): the record must survive for the parent's wait4.
    task->flags &= ~PROCESS_FLAG_THREAD;
    if ((was_vfork_child || as_left) &&
        (Scheduler::SchedV2() || (task->cpu_affinity && (task->cpu_affinity & 1u) == 0)))
        Scheduler::MarkApResumable(task);   // same as the 64-bit path
    // close-on-exec for the static route too, same as the dynamic one above.
    if (!g_nocloexec) {
        for (int cfd = 0; cfd < LINUX_MAX_FDS; cfd++)
            if (proc->fds[cfd].open && (proc->fds[cfd].flags & L_FD_CLOEXEC)) sys_close(cfd);
    }
    return 0;
}
namespace lsx {

// is [ptr, ptr+len) a span the kernel may read on the caller's behalf? every page must belong to the
// program, or be one its own access could fault in. the kernel image and its view of ram are mapped in the
// lower half of every address space too, so present alone is not enough. tty i/o uses this check so the
// faultable user access never happens under the pty lock.
bool user_span_valid(Process* t, uint64_t ptr, uint64_t len) {
    if (len == 0) return true;
    if (!t || !t->is_user()) return false;
    if (!UAccess::AccessOk(ptr, len)) return false;
    uint64_t first = ptr & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t last  = (ptr + len - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    for (uint64_t pg = first; pg <= last; pg += PAGE_SIZE) {
        const uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(t->address_space, pg);
        if ((fl & PTE_PRESENT) && (fl & PTE_USER)) continue;
        if (!user_page_can_fault_in(t->address_space, pg, false)) return false;
    }
    return true;
}

// pty fd I/O, tty ioctls and the devpts opens
// the master (/dev/ptmx) and slave (/dev/pts/N, a terminal's stdio, /dev/tty) fds all land
// here; backend_fd is the kpty pair index. mirrors drivers/tty/pty.c, tty_io.c (tty_ioctl,
// tty_open) and tty_jobctrl.c.

}
uint32_t LinuxSyscall::PidOfTask(uint32_t task_pid) {
    // the number getpid() gives the program behind a scheduler pid (any of its threads), for telling one program
    // who another is. 0 when it is gone or no program.
    Process* t = task_pid ? Scheduler::FindProcessByPid(task_pid) : nullptr;
    Process* leader = t && t->is_user() ? region_owner(t) : nullptr;
    return leader ? (uint32_t)lpid_of_task(leader) : 0;
}

int32_t LinuxSyscall::sys_getpid() {
    // getpid returns the thread-group leader's pid, the same for every thread, as linux requires.
    // without this each pthread returned its own pid and gecko's IPC endpoint check failed. gettid
    // still returns the per-thread id.
    Process* t = Scheduler::GetCurrentProcess();
    if (t && t->is_user()) {
        Process* leader = region_owner(t);
        if (leader) return (int32_t)lpid_of_task(leader);
    }
    LinuxProcess* p = Current();
    return p ? (int32_t)p->pid : -1;
}

int32_t LinuxSyscall::sys_getppid() {
    LinuxProcess* p = Current();
    return p ? (int32_t)p->ppid : -1;
}

int32_t LinuxSyscall::sys_getuid() {
    LinuxProcess* p = Current();
    return p ? (int32_t)p->uid : 0;
}

int32_t LinuxSyscall::sys_getgid() {
    LinuxProcess* p = Current();
    return p ? (int32_t)p->gid : 0;
}

int32_t LinuxSyscall::sys_geteuid() {
    LinuxProcess* p = Current();
    return p ? (int32_t)p->euid : 0;
}

int32_t LinuxSyscall::sys_getegid() {
    LinuxProcess* p = Current();
    return p ? (int32_t)p->egid : 0;
}


// decides which proc syscalls run without kls. false means every one keeps kls.
bool ls_proc_kls_elide(const InterruptFrame* frame) {
    if (!frame) return false;
    // execve is independent of the proc-table flag: it answers only to its own
    // kurono.kls.exec=global revert. the body takes kls itself for the bookkeeping
    // and drops it around the private image build (see sys_execve/execve_dynamic64).
    if (frame->rax == 59) return exec_off_kls();
    if (proctab_global()) return false;   // kurono.kls.proctab=global
    if (!Scheduler::SchedV2()) return false;        // old mode keeps the serialized wait paths
    switch (frame->rax) {
        case 61:    // wait4/waitpid: plain waits only; WUNTRACED/WCONTINUED keep kls
                    // because job_notify_parent is the cross-file handshake writer.
            return (frame->rdx & (2u | 8u)) == 0;
        case 247:   // waitid: P_PIDFD still reads the caller's fd table, keep kls.
            return (int)frame->rdi != 3;
        case 60:    // exit: the proc_lock handshake is elided; the mm/pty pieces take
                    // kls internally.
            return !exit_global();
        case 231:   // exit_group: kls only around the sibling kill + leader handshake
                    // (sys_exit_group takes it); its sys_exit tail is exit(60)'s.
            return !exit_global() && !exitgroup_global();
        case 56:    // clone/fork/vfork/clone3: only with the mm locks live (else a fork
        case 57:    // would run with neither kls nor mm against a kls munmap) and its
        case 58:    // own revert flag. clone3(435) routes to sys_fork.
        case 435:
            return !fork_global() && lsx::mm_locks_on();
        default:
            return false;
    }
}
