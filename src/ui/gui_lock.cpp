// g_gui_lock implementation. see gui_lock.h for what it protects and why. a plain per cpu owner and a
// per cpu recursion depth are therefore enough: a cpu runs one task at a time in ring 0 and cannot
// re-enter the render on a second task. the waiter pause-spins and never sleeps. a render never
// blocks, which is the same contract as the kls hold it replaces.

#include "gui_lock.h"
#include "../proc/smp.h"
#include "../linux/ls_internal.h"   // ls_kls_global, ls_boot_flag
#include "../proc/lockcheck.h"

namespace {
volatile uint32_t g_gui_word = 0;
int               g_gui_depth[SMP_MAX_CPUS] = {};
// kurono.kls.gui=global: the render keeps the whole-section kls hold and no one
// touches g_gui_lock (the old shape, byte for byte). read once.
bool g_gui_split = false;
bool g_gui_init = false;

inline uint32_t gl_cpu() {
    uint32_t c = SMP::CpuIndex();
    return c < (uint32_t)SMP_MAX_CPUS ? c : 0;
}

// owner word = cpu + 1 (never 0, since a free word is 0). the gui render runs on
// one cpu and never migrates mid-block (ring-0, no yield under the block).
inline uint32_t gl_self() { return gl_cpu() + 1u; }

void gl_init() {
    if (g_gui_init) return;
    g_gui_init = true;
    g_gui_split = !(ls_kls_global() || ls_boot_flag("kurono.kls.gui=global"));
    LockCheck::Register((const void*)&g_gui_word, LockCheck::RANK_GUI, "gui");
}
}  // namespace

bool gui_lock_enabled() { gl_init(); return g_gui_split; }

bool GuiLock::HeldHere() {
    if (!g_gui_split) return false;
    return __atomic_load_n(&g_gui_word, __ATOMIC_RELAXED) == gl_self();
}

void GuiLock::Init() { gl_init(); }

void gui_lock() {
    if (!g_gui_split) return;                  // reverted: nothing to take
    // lockdep-lite: report the acquire so the order checker sees gui on this
    // cpu's stack. that is what proves (or catches) the one inversion this step
    // must never have: the render holds gui and takes kls below it. OnAcquire
    // ignores a recursive re-acquire of a lock already on the stack.
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnAcquire((const void*)&g_gui_word, (uint64_t)__builtin_return_address(0));
    uint32_t cpu = gl_cpu();
    uint32_t me = cpu + 1u;
    if (__atomic_load_n(&g_gui_word, __ATOMIC_RELAXED) == me) { g_gui_depth[cpu]++; return; }
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&g_gui_word, &expected, me, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            g_gui_depth[cpu] = 1;
            return;
        }
        // contended: hand back a pending TLB round while we spin if IF is off.
        uint64_t fl;
        __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
        const bool if_off = (fl & 0x200ULL) == 0;
        uint32_t spins = 0;
        do {
            __asm__ __volatile__("pause" ::: "memory");
            if (if_off && ((++spins & 0x3FFu) == 0)) SMP::ServicePendingTlbInline();
        } while (__atomic_load_n(&g_gui_word, __ATOMIC_RELAXED) != 0);
    }
}

void gui_unlock() {
    if (!g_gui_split) return;
    uint32_t cpu = gl_cpu();
    uint32_t me = cpu + 1u;
    if (__atomic_load_n(&g_gui_word, __ATOMIC_RELAXED) != me) return;   // never release a non-hold
    if (--g_gui_depth[cpu] > 0) return;
    // report the release only when the last recursive hold goes: like kls, the
    // stack entry is one per cpu hold, not one per nesting level.
    if (__builtin_expect(g_lockcheck_on, 0)) LockCheck::OnRelease((const void*)&g_gui_word);
    __atomic_store_n(&g_gui_word, 0u, __ATOMIC_RELEASE);
}
