// per-thread preempt count for the container.
//
// Upstream's asm/preempt.h reads pcpu_hot.preempt_count through the absolute
// percpu path (lx_undef.h unsets CONFIG_USE_X86_SEG_SUPPORT). In a container
// there is one pcpu_hot shared by all threads, but the kernel contract is that
// the count belongs to the task. Redirect the accessors to lx_preempt.c's
// __thread word; everything else (masks, in_atomic/in_task/in_softirq) keeps
// using the upstream formulas. This is a shim header, not an upstream copy.
//

#ifndef KLD_LX_SHIM_ASM_PREEMPT_H
#define KLD_LX_SHIM_ASM_PREEMPT_H

#ifdef KLD_LX618
#include <linux/linkage.h>   // 6.18's header uses asmlinkage first
#endif
#include_next <asm/preempt.h>

extern __thread volatile int lx_preempt_count_word;

#undef preempt_count
#define preempt_count() \
    ((int)(lx_preempt_count_word & ~PREEMPT_NEED_RESCHED))

#undef preempt_count_set
#define preempt_count_set(pc) do { \
    lx_preempt_count_word = (int)((lx_preempt_count_word & PREEMPT_NEED_RESCHED) | \
                                  ((pc) & ~PREEMPT_NEED_RESCHED)); \
} while (0)

#undef __preempt_count_add
#define __preempt_count_add(val) (lx_preempt_count_word += (val))
#undef __preempt_count_sub
#define __preempt_count_sub(val) (lx_preempt_count_word -= (val))
#undef __preempt_count_dec_and_test
#define __preempt_count_dec_and_test() (--lx_preempt_count_word == 0)

#undef set_preempt_need_resched
#define set_preempt_need_resched() \
    (lx_preempt_count_word &= ~PREEMPT_NEED_RESCHED)
#undef clear_preempt_need_resched
#define clear_preempt_need_resched() \
    (lx_preempt_count_word |= PREEMPT_NEED_RESCHED)
#undef test_preempt_need_resched
#define test_preempt_need_resched() \
    (!(lx_preempt_count_word & PREEMPT_NEED_RESCHED))
#undef should_resched
#define should_resched(offset) (lx_preempt_count_word == (offset))

#endif
// end of file.
