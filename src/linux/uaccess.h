#pragma once
#include "../kernel/types.h"
#include "../kernel/vmm.h"

// user pointers in the syscall layer go through the helpers here: AccessOk, RangeOk, CopyToUser,
// CopyFromUser and StrNCopyFromUser. a raw dereference lets a ring-3 process name a kernel address.
// CR4.SMAP is on by default (kurono.smap=0 turns it off), so an access that skips these helpers
// faults. a new ioctl request must copy through CopyToUser or CopyFromUser too.

namespace UAccess {

// with CR4.SMAP on, a ring-0 access to a user page faults unless RFLAGS.AC is set.
// kurono.smap=0 turns it off, and the #PF handler uses g_smap_enabled.
extern bool g_smap_supported;
extern bool g_smap_enabled;
inline bool SmapSupported() { return g_smap_supported; }
inline bool SmapEnabled() { return g_smap_enabled; }
inline uint64_t ReadRflags() { uint64_t f; __asm__ __volatile__("pushfq; pop %0" : "=r"(f) :: "memory"); return f; }
inline bool AcOn() { return (ReadRflags() & (1ull << 18)) != 0; }
inline void Stac() { if (g_smap_supported) __asm__ __volatile__("stac" ::: "memory"); }
inline void Clac() { if (g_smap_supported) __asm__ __volatile__("clac" ::: "memory"); }
// RAII AC window for a raw kernel copy that is not already inside an UAccess
// helper or an MmUserScope (e.g. building a new process's initial user stack).
// nesting-safe: it only clears AC when it was the one that set it. NOT usable
// across a __builtin_setjmp recovery frame (a longjmp skips the destructor).
struct AcScope {
    bool set;
    AcScope() : set(false) { if (g_smap_supported && !AcOn()) { __asm__ __volatile__("stac" ::: "memory"); set = true; } }
    ~AcScope() { if (set) __asm__ __volatile__("clac" ::: "memory"); }
    AcScope(const AcScope&) = delete;
    AcScope& operator=(const AcScope&) = delete;
};
// preliminary setup from the boot CR4 block.
void SmapInit(bool supported, bool enabled);
// `kurono.smapaudit=1`: the #PF handler logs a stray ring-0 user access and
// continues with AC set instead of faulting, so one boot names every site that
// has not been migrated yet. never on for a normal boot.
bool SmapAudit(); void SetSmapAudit(bool on);
// the uatest proof: arm the user-copy recovery, then touch the caller's buffer
// through a RAW ring-0 load (no STAC). returns 0 when that access faulted (SMAP
// is doing its job), 1 when it succeeded (SMAP on but not blocking), 2 when SMAP is not enabled
// (kurono.smap=0 or a cpu without it) so the test can SKIP instead of fail.
// only the kernel calls it.
int SmapProbe(uint64_t user_addr);
// true when the innermost armed user-copy frame is SmapProbe's deliberate raw access.
bool UserCopyProbeArmed();

// this checks that the whole range is in the canonical user half with no
// wraparound. it closes the privilege boundary and must never be skipped, but
// it does not prove the range is mapped.
bool KernelPageIn(uint64_t ptr, uint64_t len);   // uaccess.cpp
static inline bool AccessOk(uint64_t ptr, uint64_t len) {
    if (len == 0) return true;                 // an empty range is vacuously fine
    if (ptr > USER_SPACE_TOP) return false;    // kernel or non-canonical
    if (len > TASK_SIZE) return false;         // absurd length
    uint64_t end = ptr + len;                  // cannot overflow: both bounded above
    if (end < ptr) return false;               // wrap
    if (end > TASK_SIZE) return false;         // straddles into the kernel half
    // the kernel image and its identity view of ram are in the lower half too: a store
    // through a pointer checked only here wrote kernel memory
    if (ptr < (1ULL << 39) && KernelPageIn(ptr, len)) return false;
    return true;
}

// convenience for a typed user pointer.
template <typename T>
static inline bool AccessOkT(uint64_t ptr) { return AccessOk(ptr, sizeof(T)); }

// an in-range but unmapped user address faults in the kernel and panics. RangeOk
// walks the range page by page and checks presence and writability, costing a walk per page.
bool RangeOk(uint64_t ptr, uint64_t len, bool need_write);

// this checks an output buffer the kernel will write: the access gate plus, for a
// kld container, every page present and writable in its own tables. read-only
// broker pages such as kurono.kld.bar=ro|window then cannot be written.
bool OutOk(uint64_t ptr, uint64_t len);

// the copy helpers
// Linux convention: return the number of bytes NOT copied (0 == full success),
// so callers can do `if (copy_from_user(...)) return -EFAULT;`. Both validate
// with AccessOk first and then per-page as they go, so a range that becomes
// unmapped midway stops cleanly instead of faulting.
uint64_t CopyFromUser(void* dst, uint64_t user_src, uint64_t len);
uint64_t CopyToUser(uint64_t user_dst, const void* src, uint64_t len);

// ring-0 user-copy fault recovery (mm-lock race 9): the copy helpers arm a
// per-cpu recovery frame; the page-fault handler calls this on a ring-0 fault
// on an unmapped user address. true = longjmp'd back to the copy helper, which
// returns EFAULT; false = no copy armed, the fault is fatal as before.
bool FaultRecoverUserCopy();

// bounded string copy from user. returns the length copied (excluding NUL), or
// negative on fault. Never reads past `max` and always NUL-terminates, so a
// user string with no terminator cannot walk the kernel off the end.
int64_t StrNCopyFromUser(char* dst, uint64_t user_src, uint64_t max);

// diagnostics: how many rejections have happened, and the last bad pointer.
// A nonzero reject count on a normal boot means something is passing bad
// pointers and is worth investigating rather than ignoring.
struct Stats {
    uint64_t range_rejects;    // AccessOk said no (the privilege boundary)
    uint64_t unmapped_rejects; // in range but not mapped
    uint64_t last_bad_ptr;
    uint64_t last_bad_len;
};
const Stats& GetStats();
void LogStats();

}  // namespace UAccess

// end of file.
