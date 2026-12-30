// lx_emul shim override for <asm/irqflags.h>.
//
// The container runs in ring 3, so the real inline `cli`/`sti` in this header
// raise #GP the first time a driver takes an irq-safe lock. The shim already
// treats irqsave as a token (lx_sync.c), so this override keeps the same API
// and makes the save/restore pair a no-op. It is a shim header, not a copy of
// the upstream file: only the privileged instructions are replaced.
//
// end

#ifndef _X86_IRQFLAGS_H_
#define _X86_IRQFLAGS_H_

#include <asm/processor-flags.h>

#ifndef __ASSEMBLY__

static __always_inline unsigned long native_save_fl(void)
{
    return X86_EFLAGS_IF;
}

static __always_inline void native_irq_disable(void) { }
static __always_inline void native_irq_enable(void) { }
static __always_inline void native_safe_halt(void) { }
static __always_inline void native_halt(void) { }

static __always_inline int native_irqs_disabled_flags(unsigned long flags)
{
    return !(flags & X86_EFLAGS_IF);
}

static __always_inline unsigned long native_local_irq_save(void)
{
    return X86_EFLAGS_IF;
}

static __always_inline void native_local_irq_restore(unsigned long flags)
{
    (void)flags;
}

static __always_inline unsigned long arch_local_save_flags(void)
{
    return X86_EFLAGS_IF;
}

static __always_inline void arch_local_irq_disable(void) { }
static __always_inline void arch_local_irq_enable(void) { }

static __always_inline unsigned long arch_local_irq_save(void)
{
    return X86_EFLAGS_IF;
}

static __always_inline int arch_irqs_disabled_flags(unsigned long flags)
{
    return !(flags & X86_EFLAGS_IF);
}

static __always_inline int arch_irqs_disabled(void)
{
    return 0;
}

static __always_inline void arch_local_irq_restore(unsigned long flags)
{
    (void)flags;
}

#endif /* __ASSEMBLY__ */

#endif

// end of file.
