/* lx_emul override: the upstream asm/vdso/processor.h cpu_relax is a plain
 * rep;nop inline, so a driver's read_poll_timeout(cpu_relax) loop would never
 * see jiffies advance once the timer thread stopped waking periodically (M9
 * N2). refresh jiffies (rate limited in lx_time.c) before the pause. the rest
 * of the file is upstream's. */
#ifndef __ASM_VDSO_PROCESSOR_H
#define __ASM_VDSO_PROCESSOR_H

#ifndef __ASSEMBLY__

/* rate-limited jiffies refresh from kernel-context shim code (lx_time.c). */
void lx_cpu_relax_tick(void);

/* REP NOP (PAUSE) is a good thing to insert into busy-wait loops. */
static __always_inline void rep_nop(void)
{
	asm volatile("rep; nop" ::: "memory");
}

static __always_inline void cpu_relax(void)
{
	lx_cpu_relax_tick();
	rep_nop();
}

struct getcpu_cache;

notrace long __vdso_getcpu(unsigned *cpu, unsigned *node, struct getcpu_cache *unused);

#endif /* !__ASSEMBLY__ */

#endif /* __ASM_VDSO_PROCESSOR_H */
