// lx_emul shim override for <asm/current.h>, used ONLY for the upstream
// scheduler/time core translation units (the Makefile adds this include dir to
// the kernel/time/timer.o rule alone).
//
// The kernel's current reads pcpu_hot.current_task through %gs, and a Kurono
// ring-3 process has no meaningful %gs base, so the shim keeps ONE shared dummy
// task (lx_data.c). That is fine for drivers, but kernel/time/timer.c uses
// current for real: schedule_timeout() stores `current` in its on-stack timer
// and waits for the timer callback to wake that exact task. With the shared
// dummy the wake would miss and the caller would park forever.
//
// This header redefines current to the calling thread's real lx_task (the same
// object lx_sched.c parks and wakes), which is what the kernel means by
// current. It is a shim header, not an upstream copy: only the macro changes.
//

#ifndef KLD_LX_SHIM_TIMER_ASM_CURRENT_H
#define KLD_LX_SHIM_TIMER_ASM_CURRENT_H

#include_next <asm/current.h>

struct task_struct;
extern struct task_struct *lx_current_task(void);

#undef current
#define current lx_current_task()

#endif
// end of file.
