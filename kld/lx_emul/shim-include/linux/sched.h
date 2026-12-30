// lx_emul shim override for <linux/sched.h>, used by every kernel-context file.
//
// current in the container is one shared dummy task (lx_data.c), so a driver's
// set_current_state() wrote the dummy and schedule() read the calling thread's
// real task state (TASK_RUNNING) and returned without sleeping. point the state
// macros at lx_current_task(), the task lx_sched.c parks and wakes.

#ifndef KLD_LX_SHIM_LINUX_SCHED_H
#define KLD_LX_SHIM_LINUX_SCHED_H

#include_next <linux/sched.h>

struct task_struct;
extern struct task_struct *lx_current_task(void);

#undef __set_current_state
#define __set_current_state(state_value)				\
	do {								\
		debug_normal_state_change((state_value));		\
		WRITE_ONCE(lx_current_task()->__state, (state_value));	\
	} while (0)

#undef set_current_state
#define set_current_state(state_value)					\
	do {								\
		debug_normal_state_change((state_value));		\
		smp_store_mb(lx_current_task()->__state, (state_value)); \
	} while (0)

#endif
