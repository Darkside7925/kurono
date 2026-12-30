// seccomp filters (classic bpf) are per thread and inherited across fork, clone and exec. actions
// are allow, log, errno, trap, kill thread and kill process; trace and user notify return ENOSYS.
// off by default; kurono.seccomp=1 turns it on for every program.
#include "ls_internal.h"
#include "ls_proclim.h"
#include "ls_seccomp.h"

namespace {

struct Insn { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct Data { uint32_t nr, arch; uint64_t ip, args[6]; };   // struct seccomp_data, 64 bytes
struct Filter {
    Filter*  prev;      // the older filter: all of them run, the strictest answer wins
    uint32_t refs, n;
    Insn     in[1];
};

const int BPF_MAX = 4096;              // BPF_MAXINSNS
const uint32_t PATH_MAX_INSNS = 32768; // all filters of one thread together
const uint32_t ARCH_X64 = 0xC000003Eu;

const uint32_t RET_KILL_PROCESS = 0x80000000u, RET_KILL_THREAD = 0, RET_TRAP = 0x00030000u,
               RET_ERRNO = 0x00050000u, RET_NOTIF = 0x7FC00000u, RET_TRACE = 0x7FF00000u,
               RET_LOG = 0x7FFC0000u, RET_ALLOW = 0x7FFF0000u;

Filter*  g_filter[LINUX_MAX_PROCS];
uint8_t  g_admit[LINUX_MAX_PROCS];   // allowed without kurono.seccomp=1
uint32_t g_admit_pid[8];            // programs the kernel named, by task pid (never used twice)
uint32_t g_admit_n = 0;
Spinlock g_sec_lock;   // the table and every refcount; leaf

bool slot_ok(int s) { return s >= 0 && s < LINUX_MAX_PROCS; }

void drop(Filter* f) {
    while (f) {
        Filter* prev = nullptr;
        {
            SpinLockGuard g(g_sec_lock);
            if (--f->refs) return;
            prev = f->prev;
        }
        KernelHeap::Free(f);
        f = prev;
    }
}

// linux's rules (bpf_check_classic + seccomp_check_filter): known codes only, jumps
// forward and inside, loads aligned inside seccomp_data, the last one returns.
bool check(const Insn* in, uint32_t n) {
    uint16_t mem_ok = 0xFFFF, *at = (uint16_t*)KernelHeap::Alloc(n * sizeof(uint16_t));
    if (!at) return false;
    for (uint32_t i = 0; i < n; i++) at[i] = 0xFFFF;
    bool good = true;
    for (uint32_t i = 0; good && i < n; i++) {
        const Insn& x = in[i];
        // a scratch word is read only after every way there wrote it
        mem_ok = i ? (uint16_t)(mem_ok & at[i]) : 0;
        switch (x.code) {
            case 0x20: good = x.k < sizeof(Data) && !(x.k & 3); break;                   // ld [k]
            case 0x00: case 0x01: case 0x80: case 0x81: break;                           // ld/ldx #k, #len
            case 0x60: case 0x61: good = x.k < 16 && ((mem_ok >> x.k) & 1); break;       // ld/ldx M[k]
            case 0x02: case 0x03: good = x.k < 16; if (good) mem_ok |= (uint16_t)(1u << x.k); break;   // st/stx
            case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x3C:
            case 0x44: case 0x4C: case 0x54: case 0x5C: case 0x6C: case 0x7C:
            case 0x84: case 0xA4: case 0xAC: break;
            case 0x34: good = x.k != 0; break;                                           // div #0
            case 0x64: case 0x74: good = x.k < 32; break;
            case 0x05:
                good = x.k < n - i - 1;
                if (good) { at[i + 1 + x.k] &= mem_ok; mem_ok = 0xFFFF; }
                break;
            case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x35: case 0x3D: case 0x45: case 0x4D:
                good = i + x.jt + 1u < n && i + x.jf + 1u < n;
                if (good) { at[i + 1 + x.jt] &= mem_ok; at[i + 1 + x.jf] &= mem_ok; mem_ok = 0xFFFF; }
                break;
            case 0x06: case 0x16: break;                                                 // ret #k, ret a
            case 0x07: case 0x87: break;                                                 // tax, txa
            default: good = false;
        }
    }
    KernelHeap::Free(at);
    return good && (in[n - 1].code == 0x06 || in[n - 1].code == 0x16);
}

uint32_t run(const Filter* f, const Data& d) {
    const Insn* in = f->in;
    uint32_t a = 0, x = 0, m[16];
    for (uint32_t pc = 0; pc < f->n; pc++) {
        const Insn& i = in[pc];
        switch (i.code) {
            case 0x20: a = ((const uint32_t*)&d)[i.k / 4]; break;
            case 0x00: a = i.k; break;
            case 0x01: x = i.k; break;
            case 0x80: a = sizeof(Data); break;
            case 0x81: x = sizeof(Data); break;
            case 0x60: a = m[i.k]; break;
            case 0x61: x = m[i.k]; break;
            case 0x02: m[i.k] = a; break;
            case 0x03: m[i.k] = x; break;
            case 0x04: a += i.k; break;
            case 0x0C: a += x; break;
            case 0x14: a -= i.k; break;
            case 0x1C: a -= x; break;
            case 0x24: a *= i.k; break;
            case 0x2C: a *= x; break;
            case 0x34: a /= i.k; break;
            case 0x3C: if (!x) return 0; a /= x; break;
            case 0x44: a |= i.k; break;
            case 0x4C: a |= x; break;
            case 0x54: a &= i.k; break;
            case 0x5C: a &= x; break;
            case 0x64: a <<= i.k; break;
            case 0x6C: a <<= (x & 31); break;
            case 0x74: a >>= i.k; break;
            case 0x7C: a >>= (x & 31); break;
            case 0x84: a = 0u - a; break;
            case 0xA4: a ^= i.k; break;
            case 0xAC: a ^= x; break;
            case 0x05: pc += i.k; break;
            case 0x15: pc += a == i.k ? i.jt : i.jf; break;
            case 0x1D: pc += a == x ? i.jt : i.jf; break;
            case 0x25: pc += a > i.k ? i.jt : i.jf; break;
            case 0x2D: pc += a > x ? i.jt : i.jf; break;
            case 0x35: pc += a >= i.k ? i.jt : i.jf; break;
            case 0x3D: pc += a >= x ? i.jt : i.jf; break;
            case 0x45: pc += (a & i.k) ? i.jt : i.jf; break;
            case 0x4D: pc += (a & x) ? i.jt : i.jf; break;
            case 0x06: return i.k;
            case 0x16: return a;
            case 0x07: x = a; break;
            case 0x87: a = x; break;
            default: return RET_KILL_PROCESS;
        }
    }
    return RET_KILL_PROCESS;
}

bool action_known(uint32_t a) {
    return a == RET_KILL_PROCESS || a == RET_KILL_THREAD || a == RET_TRAP || a == RET_ERRNO ||
           a == RET_LOG || a == RET_ALLOW;
}

}  // namespace

namespace lsx {

uint32_t g_seccomp_live = 0;

void seccomp_admit(uint32_t task_pid) {
    SpinLockGuard g(g_sec_lock);
    g_admit_pid[g_admit_n++ % 8] = task_pid;
}

bool seccomp_on(LinuxProcess* p) {
    static int8_t s = -1;
    if (s < 0) s = ls_boot_flag("kurono.seccomp=1") ? 1 : 0;
    int i = p ? LinuxSyscall::SlotOf(p) : -1;
    if (s == 1 || (slot_ok(i) && g_admit[i])) return true;
    Process* t = p ? p->task : nullptr;
    for (uint32_t k = 0; t && t->pid && k < 8; k++)
        if (g_admit_pid[k] == t->pid) return true;
    return false;
}

// a fresh record: the creating thread's filters go along. an empty slot (parent -1)
// lets go of what the last owner had.
void seccomp_slot_init(int slot, int parent_slot) {
    if (!slot_ok(slot)) return;
    Filter* old = nullptr;
    const bool may = slot_ok(parent_slot) && seccomp_on(LinuxSyscall::GetProcess(parent_slot));
    {
        SpinLockGuard g(g_sec_lock);
        old = g_filter[slot];
        Filter* f = slot_ok(parent_slot) && parent_slot != slot ? g_filter[parent_slot] : nullptr;
        if (f) { f->refs++; __atomic_add_fetch(&g_seccomp_live, 1u, __ATOMIC_RELAXED); }
        g_filter[slot] = f;
        g_admit[slot] = may ? 1 : 0;
    }
    if (old) { __atomic_sub_fetch(&g_seccomp_live, 1u, __ATOMIC_RELAXED); drop(old); }
}

// the record is given up: its filters go now, not when the slot is used again. one
// left over made every call of every program look for a filter.
void seccomp_slot_free(int slot) {
    if (!slot_ok(slot)) return;
    Filter* old = nullptr;
    {
        SpinLockGuard g(g_sec_lock);
        old = g_filter[slot];
        g_filter[slot] = nullptr;
        g_admit[slot] = 0;
    }
    if (old) { __atomic_sub_fetch(&g_seccomp_live, 1u, __ATOMIC_RELAXED); drop(old); }
}

int seccomp_mode(LinuxProcess* p) {
    int s = p ? LinuxSyscall::SlotOf(p) : -1;
    return slot_ok(s) && g_filter[s] ? 2 : 0;
}

int64_t seccomp_call(LinuxProcess* p, uint32_t op, uint32_t flags, uint64_t uargs) {
    if (!seccomp_on(p)) return -38;
    int s = p ? LinuxSyscall::SlotOf(p) : -1;
    if (!slot_ok(s)) return -38;
    if (op == 2) {   // SECCOMP_GET_ACTION_AVAIL
        uint32_t a = 0;
        if (flags) return -22;
        if (UAccess::CopyFromUser(&a, uargs, 4) != 0) return -14;
        return action_known(a) ? 0 : -95;
    }
    if (op != 1) return -22;                 // strict mode and listener sizes: not here
    if (flags & ~7u) return -22;             // tsync, log, spec_allow; no listener
    struct { uint16_t len; uint16_t pad[3]; uint64_t ptr; } fp;
    if (UAccess::CopyFromUser(&fp, uargs, sizeof(fp)) != 0) return -14;
    if (!fp.len || fp.len > BPF_MAX) return -22;
    bool known = false;
    if (plim::prctl(p, 39, 0, 0, 0, 0, &known) != 1 && p->euid != 0) return -13;   // no_new_privs or root
    Filter* f = (Filter*)KernelHeap::Alloc(sizeof(Filter) + fp.len * sizeof(Insn));
    if (!f) return -12;
    f->prev = nullptr; f->refs = 1; f->n = fp.len;
    if (UAccess::CopyFromUser(f->in, fp.ptr, fp.len * sizeof(Insn)) != 0) { KernelHeap::Free(f); return -14; }
    if (!check(f->in, f->n)) { KernelHeap::Free(f); return -22; }

    // the thread group, worked out before the lock. a vfork child is its own process
    // although it shares the memory.
    bool mine[LINUX_MAX_PROCS];
    const int ls = plim::leader_slot(p);
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* o = (flags & 1u) && i != s ? LinuxSyscall::GetProcess(i) : nullptr;
        mine[i] = o && !o->exited && o->task && plim::leader_slot(o) == ls;
    }
    Filter* gone[LINUX_MAX_PROCS]; int ng = 0;
    int64_t bad = 0;
    {
        SpinLockGuard g(g_sec_lock);
        uint32_t total = f->n;
        for (Filter* q = g_filter[s]; q; q = q->prev) total += q->n + 4;
        if (total > PATH_MAX_INSNS) bad = -12;
        // tsync: every sibling must stand on our own filter or an older one of it
        if (!bad && (flags & 1u)) {
            for (int i = 0; i < LINUX_MAX_PROCS && !bad; i++) {
                if (!mine[i]) continue;
                Filter* q = g_filter[s];
                while (q && q != g_filter[i]) q = q->prev;
                if (g_filter[i] && !q) { LinuxProcess* o = LinuxSyscall::GetProcess(i); bad = o ? (int64_t)o->pid : -3; }
            }
        }
        if (!bad) {
            f->prev = g_filter[s];           // our reference moves into the new filter
            if (!g_filter[s]) __atomic_add_fetch(&g_seccomp_live, 1u, __ATOMIC_RELAXED);
            g_filter[s] = f;
            if (flags & 1u) {
                for (int i = 0; i < LINUX_MAX_PROCS; i++) {
                    if (!mine[i]) continue;
                    if (g_filter[i]) gone[ng++] = g_filter[i];
                    else __atomic_add_fetch(&g_seccomp_live, 1u, __ATOMIC_RELAXED);
                    f->refs++;
                    g_filter[i] = f;
                }
            }
        }
    }
    for (int i = 0; i < ng; i++) drop(gone[i]);
    if (bad) KernelHeap::Free(f);
    return bad;
}

void seccomp_kill(Process* task, LinuxProcess* p) {
    sig_action_force_default(sig_table_owner(task), 31);
    p->sig_blocked &= ~(1ull << 31);
    __atomic_or_fetch(&p->sig_pending, (1ull << 31), __ATOMIC_SEQ_CST);
}

// at the entry of a call. false: go on with it. true: it is answered (rax or the
// frame is rewritten) and must not run.
bool seccomp_entry(LinuxProcess* p, InterruptFrame* frame, bool* kill) {
    int s = p ? LinuxSyscall::SlotOf(p) : -1;
    if (!slot_ok(s)) return false;
    // the thread's own list only ever grows and is dropped with its record: no lock
    // for the walk. a tsync by a sibling swaps the head, an older one stays its tail.
    const Filter* f = __atomic_load_n(&g_filter[s], __ATOMIC_ACQUIRE);
    if (!f) return false;
    Data d = { (uint32_t)frame->rax, ARCH_X64, frame->rip,
               { frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8, frame->r9 } };
    uint32_t best = RET_ALLOW;
    for (; f; f = f->prev) {
        uint32_t r = run(f, d);
        if ((int32_t)(r & 0xFFFF0000u) < (int32_t)(best & 0xFFFF0000u)) best = r;
    }
    switch (best & 0xFFFF0000u) {
        case RET_ALLOW: case RET_LOG: return false;
        case RET_ERRNO: {
            uint32_t e = best & 0xFFFFu; if (e > 4095) e = 4095;
            frame->rax = (uint64_t)-(int64_t)e;
            return true;
        }
        case RET_TRAP: {
            SyncSignal si; memset(&si, 0, sizeof(si));
            si.sig = 31; si.code = 1; si.err_no = (int)(best & 0xFFFFu); si.addr = frame->rip;   // SIGSYS, SYS_SECCOMP
            si.extra = (uint64_t)(uint32_t)frame->rax | ((uint64_t)ARCH_X64 << 32);
            if (sig_deliver_sync(frame, si)) return true;
            *kill = true;
            return true;
        }
        case RET_TRACE: case RET_NOTIF:
            frame->rax = (uint64_t)-38ll;
            return true;
        default:
            *kill = true;
            return true;
    }
}

}  // namespace lsx
