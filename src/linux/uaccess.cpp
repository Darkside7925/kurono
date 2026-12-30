//  uaccess implementation. See uaccess.h for why this exists and for the
//  mandatory ordering (primitives -> sweep -> SMAP).
//
//  end

#include "uaccess.h"
#include "../kernel/kld_broker.h"   // container output buffers
#include "../drivers/serial.h"
#include "../proc/smp.h"            // per-cpu user-copy recovery
#include "ls_internal.h"             // the mm API (MM section owns the declaration)

namespace UAccess {

// SMAP state (see uaccess.h). defined here, outside the anonymous namespace, so
// the header's extern declarations and the inline helpers resolve to them.
bool g_smap_supported = false;
bool g_smap_enabled = false;
bool g_smap_audit = false;

namespace {
// a copy into user memory can lose the page to a sibling munmap between check and
// store. each helper arms a per-cpu setjmp and the #PF handler longjmps with EFAULT.
constexpr int UCOPY_DEPTH = 4;
struct UserCopyArm {
    void*    jb[8];          // __builtin_setjmp buffer (>=5 words on x86_64)
    volatile uint64_t prog;  // bytes completed at the fault
    uint64_t rflags;         // IF state to restore after longjmp
    bool     ac;             // this helper turned RFLAGS.AC on (clear it on fault)
    bool     probe;
};
struct UserCopyCpu { UserCopyArm st[UCOPY_DEPTH]; int depth; };
UserCopyCpu g_ucopy[SMP_MAX_CPUS];
inline UserCopyCpu& ucopy_cpu() {
    uint32_t c = SMP::CpuIndex();
    return g_ucopy[c < SMP_MAX_CPUS ? c : 0];
}
inline UserCopyArm* ucopy_arm(uint64_t* prog) {
    UserCopyCpu& a = ucopy_cpu();
    if (a.depth >= UCOPY_DEPTH) return nullptr;
    UserCopyArm* f = &a.st[a.depth++];
    f->prog = 0;
    f->probe = false;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(f->rflags) :: "memory");
    (void)prog;
    return f;
}
inline void ucopy_disarm() { UserCopyCpu& a = ucopy_cpu(); if (a.depth > 0) a.depth--; }
inline void ucopy_if_restore(uint64_t rflags) {
    if (rflags & 0x200ULL) __asm__ __volatile__("sti" ::: "memory");
    else                   __asm__ __volatile__("cli" ::: "memory");
    // restore the AC window exactly as it was when the frame was armed: the #PF
    // handler may have been entered with the cpu's AC cleared.
    if (g_smap_supported) {
        if (rflags & (1ull << 18)) __asm__ __volatile__("stac" ::: "memory");
        else                       __asm__ __volatile__("clac" ::: "memory");
    }
}

Stats g_stats = {};

// take AC for one raw user copy. returns true when THIS call turned it on, i.e.
// when it must be cleared again (an outer AC window, e.g. an MmUserScope or a
// nested helper, keeps its own).
inline bool ac_take(UserCopyArm* f) {
    bool on = false;
    if (g_smap_supported && !AcOn()) { Stac(); on = true; }
    if (f) f->ac = on;
    return on;
}
inline void ac_drop(bool on) { if (on) Clac(); }

constexpr uint64_t PG = 4096ull;

// is one page of the CURRENT address space present (and writable if asked)?
// QueryMappingInAddressSpace returns 0 for a not-present leaf, which is exactly
// the "would fault" condition we need to reject.
bool page_ok(uint64_t as, uint64_t va, bool need_write) {
    uint64_t phys = KernelVMM::QueryMappingInAddressSpace(as, va & ~(PG - 1));
    if (phys == 0) return false;
    uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, va & ~(PG - 1));
    // the kernel image and its view of ram sit in the lower half of every address space, present
    // but not the program's: without this any program could hand write() or read() a kernel
    // address and have it copied. a kernel thread that calls a syscall body (the boot self-tests)
    // passes its own buffers. test: tools/gpu/uptr_test.c
    if (!(fl & PTE_USER)) {
        Process* t = Scheduler::GetCurrentProcess();
        if (t && t->is_user()) return false;
    }
    if (need_write) {
        // a CoW page is mapped read-only on purpose; writing it is legitimate and
        // the fault handler resolves it, so do NOT reject on !WRITABLE when the
        // CoW marker is set - that would break fork'd children.
        if (!(fl & PTE_WRITABLE) && !(fl & PTE_COW)) return false;
    }
    return true;
}

void note_range_reject(uint64_t p, uint64_t l) {
    g_stats.range_rejects++;
    g_stats.last_bad_ptr = p;
    g_stats.last_bad_len = l;
}

void note_unmapped_reject(uint64_t p, uint64_t l) {
    g_stats.unmapped_rejects++;
    g_stats.last_bad_ptr = p;
    g_stats.last_bad_len = l;
}
}  // namespace

// a page of the range is mapped, and not for the program. not mapped at all passes: that
// is demand memory, or a fault the caller's copy turns into EFAULT
bool KernelPageIn(uint64_t ptr, uint64_t len) {
    Process* t = Scheduler::GetCurrentProcess();
    if (!t || !t->is_user()) return false;     // kernel tasks pass their own buffers
    const uint64_t as = KernelVMM::GetCurrentAddressSpace();
    if (!as) return false;
    for (uint64_t va = ptr & ~(PG - 1); va < ptr + len; va += PG) {
        if (len > 512 * PG) {      // a length out of the air kept the cpu here for minutes
            bool kernels;
            const uint64_t skip = KernelVMM::EmptyRun(as, va, &kernels);
            if (kernels) return true;
            if (skip) { va += (skip - 1) * PG; continue; }
        }
        if (!KernelVMM::QueryMappingInAddressSpace(as, va)) continue;
        if (!(KernelVMM::QueryPageFlagsInAddressSpace(as, va) & PTE_USER)) return true;
    }
    return false;
}

bool RangeOk(uint64_t ptr, uint64_t len, bool need_write) {
    if (!AccessOk(ptr, len)) { note_range_reject(ptr, len); return false; }
    if (len == 0) return true;
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    if (as == 0) return false;
    for (uint64_t va = ptr & ~(PG - 1); va < ptr + len; va += PG) {
        if (!page_ok(as, va, need_write)) { note_unmapped_reject(ptr, len); return false; }
    }
    return true;
}

bool OutOk(uint64_t ptr, uint64_t len) {
    if (!AccessOk(ptr, len)) { note_range_reject(ptr, len); return false; }
    if (len == 0) return true;
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    const char* fam = as ? KldBroker::FamilyOfAddressSpace(as) : nullptr;
    if (!fam || !fam[0]) return true;   // "" (never null) for a non-container: one lookup, no page walk
    // only broker pages are judged: an ordinary page that is not present yet
    // (demand-zero heap) is the fault handler's business, as for any process.
    // a broker mapping that is read-only for the container is refused.
    for (uint64_t va = ptr & ~(PG - 1); va < ptr + len; va += PG) {
        if (!KldBroker::RangeIsBrokerMapping(as, va, PG)) continue;
        uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(as, va);
        if (!KernelVMM::QueryMappingInAddressSpace(as, va) || !(fl & PTE_WRITABLE)) {
            note_unmapped_reject(ptr, len);
            return false;
        }
    }
    return true;
}

uint64_t CopyFromUser(void* dst, uint64_t user_src, uint64_t len) {
    if (!AccessOk(user_src, len)) { note_range_reject(user_src, len); return len; }
    if (len == 0) return 0;
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    if (as == 0) return len;
    bool mmh = lsx::mm_lock_as(as);
    UserCopyArm* f = ucopy_arm(nullptr);
    bool ac = ac_take(f);
    if (f && __builtin_setjmp(f->jb) != 0) {
        // faulted mid-copy (released locks + longjmp'd from the #PF handler)
        uint64_t d0 = f->prog, fl = f->rflags;
        if (f->ac) Clac();
        ucopy_disarm();
        ucopy_if_restore(fl);
        if (mmh) lsx::mm_unlock_as(as);
        note_unmapped_reject(user_src + d0, len - d0);
        return len - d0;
    }

    uint8_t* d = (uint8_t*)dst;
    uint64_t done = 0;
    while (done < len) {
        uint64_t va = user_src + done;
        if (!page_ok(as, va, false) && !(f && lsx::user_page_can_fault_in(as, va, false))) { note_unmapped_reject(va, len - done); break; }
        // copy up to the end of this page, so a partially-mapped range copies
        // what it can and reports the remainder - matching linux.
        uint64_t page_end = (va & ~(PG - 1)) + PG;
        uint64_t chunk = page_end - va;
        if (chunk > len - done) chunk = len - done;
        const uint8_t* s = (const uint8_t*)(uintptr_t)va;
        if (f) f->prog = done;
        memcpy(d + done, s, (size_t)chunk);
        done += chunk;
    }
    if (f) ucopy_disarm();
    ac_drop(ac);
    if (mmh) lsx::mm_unlock_as(as);
    return len - done;
}

uint64_t CopyToUser(uint64_t user_dst, const void* src, uint64_t len) {
    if (!AccessOk(user_dst, len)) { note_range_reject(user_dst, len); return len; }
    if (len == 0) return 0;
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    if (as == 0) return len;
    bool mmh = lsx::mm_lock_as(as);
    UserCopyArm* f = ucopy_arm(nullptr);
    bool ac = ac_take(f);
    if (f && __builtin_setjmp(f->jb) != 0) {
        uint64_t d0 = f->prog, fl = f->rflags;
        if (f->ac) Clac();
        ucopy_disarm();
        ucopy_if_restore(fl);
        if (mmh) lsx::mm_unlock_as(as);
        note_unmapped_reject(user_dst + d0, len - d0);
        return len - d0;
    }

    const uint8_t* s = (const uint8_t*)src;
    uint64_t done = 0;
    while (done < len) {
        uint64_t va = user_dst + done;
        // a page the program allocated and never touched is not mapped yet. it is a good
        // buffer: the access below faults it in like the program's own would. refusing it
        // gave EFAULT for any fresh buffer (busybox cat on /proc: "Bad address").
        if (!page_ok(as, va, true) && !(f && lsx::user_page_can_fault_in(as, va, true))) { note_unmapped_reject(va, len - done); break; }
        uint64_t page_end = (va & ~(PG - 1)) + PG;
        uint64_t chunk = page_end - va;
        if (chunk > len - done) chunk = len - done;
        uint8_t* d = (uint8_t*)(uintptr_t)va;
        if (f) f->prog = done;
        memcpy(d, s + done, (size_t)chunk);
        done += chunk;
    }
    if (f) ucopy_disarm();
    ac_drop(ac);
    if (mmh) lsx::mm_unlock_as(as);
    return len - done;
}

int64_t StrNCopyFromUser(char* dst, uint64_t user_src, uint64_t max) {
    if (max == 0) return -14;                      // -EFAULT: nowhere to put a NUL
    if (!AccessOk(user_src, 1)) { note_range_reject(user_src, 1); return -14; }
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    if (as == 0) return -14;
    bool mmh = lsx::mm_lock_as(as);
    UserCopyArm* f = ucopy_arm(nullptr);
    bool ac = ac_take(f);
    if (f && __builtin_setjmp(f->jb) != 0) {
        uint64_t d0 = f->prog, fl = f->rflags;
        if (f->ac) Clac();
        ucopy_disarm();
        ucopy_if_restore(fl);
        if (mmh) lsx::mm_unlock_as(as);
        note_unmapped_reject(user_src + d0, 1);
        if (d0 < max) dst[d0] = 0;
        return -14;
    }

    uint64_t i = 0;
    while (i < max - 1) {
        uint64_t va = user_src + i;
        if (f) f->prog = i;
        if (va > USER_SPACE_TOP) { note_range_reject(va, 1); dst[i] = 0; if (f) ucopy_disarm(); ac_drop(ac); if (mmh) lsx::mm_unlock_as(as); return -14; }
        if (!page_ok(as, va, false) && !(f && lsx::user_page_can_fault_in(as, va, false))) { note_unmapped_reject(va, 1); dst[i] = 0; if (f) ucopy_disarm(); ac_drop(ac); if (mmh) lsx::mm_unlock_as(as); return -14; }
        char c = *(const char*)(uintptr_t)va;
        dst[i] = c;
        if (c == 0) { if (f) ucopy_disarm(); ac_drop(ac); if (mmh) lsx::mm_unlock_as(as); return (int64_t)i; }
        i++;
    }
    dst[max - 1] = 0;                              // always terminated
    if (f) ucopy_disarm();
    ac_drop(ac);
    if (mmh) lsx::mm_unlock_as(as);
    return (int64_t)(max - 1);
}

// called from the #PF handler for a ring-0 fault on an unmapped user address.
// if a copy helper on this cpu armed a recovery frame, longjmp to it (the
// helper returns EFAULT); otherwise return false so the fault stays fatal.
bool FaultRecoverUserCopy() {
    UserCopyCpu& a = ucopy_cpu();
    if (a.depth <= 0) return false;
    UserCopyArm* f = &a.st[a.depth - 1];
    __builtin_longjmp(f->jb, 1);
    return false;   // not reached
}

// true when the innermost armed frame is SmapProbe's deliberate raw access, so
// the #PF handler can recover it without logging it as a stray site or retrying
// it with AC under smapaudit (which would make the probe answer "no fault").
bool UserCopyProbeArmed() {
    UserCopyCpu& a = ucopy_cpu();
    return a.depth > 0 && a.st[a.depth - 1].probe;
}

const Stats& GetStats() { return g_stats; }

void SmapInit(bool supported, bool enabled) {
    g_smap_supported = supported;
    g_smap_enabled   = supported && enabled;
}
void SetSmapAudit(bool on) { g_smap_audit = on; }
bool SmapAudit() { return g_smap_audit; }

// the uatest proof that CR4.SMAP really blocks a stray ring-0 user access: arm
// the normal user-copy recovery and then read the caller's buffer through a RAW
// load (no STAC). with SMAP on the #PF handler longjmps us here, i.e. faulted=0;
// with SMAP off the load just succeeds and the answer is 1.
int SmapProbe(uint64_t user_addr) {
    if (!g_smap_enabled) return 2;   // nothing to prove: the test SKIPs
    if (!AccessOk(user_addr, 1)) return 2;
    uint64_t as = KernelVMM::GetCurrentAddressSpace();
    if (as == 0) return 2;
    bool mmh = lsx::mm_lock_as(as);
    UserCopyArm* f = ucopy_arm(nullptr);
    if (!f) { if (mmh) lsx::mm_unlock_as(as); return 2; }
    f->ac = false;
    f->probe = true;
    if (__builtin_setjmp(f->jb) != 0) {
        uint64_t fl = f->rflags;
        ucopy_disarm();
        ucopy_if_restore(fl);
        if (mmh) lsx::mm_unlock_as(as);
        return 0;   // the raw access faulted: SMAP did its job
    }
    volatile uint8_t v = *(volatile uint8_t*)(uintptr_t)user_addr;
    (void)v;
    ucopy_disarm();
    if (mmh) lsx::mm_unlock_as(as);
    return 1;      // the raw access succeeded: SMAP is not blocking it
}

void LogStats() {
    SerialLogger::Log("[uaccess] range_rejects=");
    SerialLogger::LogDec((int)g_stats.range_rejects);
    SerialLogger::Log(" unmapped_rejects=");
    SerialLogger::LogDec((int)g_stats.unmapped_rejects);
    if (g_stats.range_rejects || g_stats.unmapped_rejects) {
        SerialLogger::Log(" last_bad_ptr=");
        SerialLogger::LogHex64(g_stats.last_bad_ptr);
    }
    SerialLogger::Log("\r\n");
}

}  // namespace UAccess

// end of file.
