// blocktest data providers: real storage for the four DATA symbols the block
// request path reads but no object in this container defines.
//
// gen_stubs refuses to emit a function stub for these: a zero-arg function's
// code bytes read as a value is silent corruption, not a loud abort. Each one
// below is the real upstream type and the value the container's state makes
// true (kernel-context file, so every type is checked against the headers).
//
// end

#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/vmstat.h>
#include <linux/writeback.h>
#include <linux/jump_label.h>

// arch/x86/kernel/head_64.S: the shared zero page (ZERO_PAGE). blk-lib.c's
// blk_rq_map_kern zeroes a bounce buffer through it. a real zero page is the
// correct content - it must be all zeroes; PAGE_ALIGNED like the upstream one.
__attribute__((aligned(PAGE_SIZE))) unsigned long empty_zero_page[PAGE_SIZE / sizeof(unsigned long)] __visible;

// mm/page-writeback.c: "laptop mode" is off in a container (there is no
// writeback policy), and blk-mq only tests it for non-passthrough requests.
int laptop_mode;

// mm/vmstat.c (CONFIG_VM_EVENT_COUNTERS=y): the per-cpu vm event counters.
// count_vm_events() in blk-core.c increments event[PGPGIN/PGPGOUT]; a real
// per-cpu array of the real struct makes those increments land where the
// accessors expect. one cpu, one copy (this_cpu_off is 0).
DEFINE_PER_CPU(struct vm_event_state, vm_event_states) = {{0}};

// kernel/irq/manage.c (CONFIG_IRQ_FORCED_THREADING=y): the "threadirqs" static
// key. blk-mq's blk_mq_alloc_request reads it through the inline
// force_irqthreads() branch; false is the real state (no threadirqs on the
// command line), so the branch is statically disabled.
DEFINE_STATIC_KEY_FALSE(force_irqthreads_key);

// end of file.
