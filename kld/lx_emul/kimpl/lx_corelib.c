// lx_emul: one-time initialisation of the imported core library.
//
// lib/radix-tree.c creates its node cache in radix_tree_init(), which the real
// kernel calls from init/main.c. the container has no init/main.c, so call it
// once before any xarray/idr user runs.
//
// end

#include <linux/kernel.h>

#include "lx_kshim.h"

extern void radix_tree_init(void) __attribute__((weak));
// init/main.c calls this right after the radix tree init; it creates the maple
// node cache that lib/maple_tree.c allocates every node from. weak because only
// the regmap families link maple_tree.c.
extern void maple_tree_init(void) __attribute__((weak));
// net/socket.c's sock_init() calls this on a real boot; it creates
// net_hotdata.skbuff_cache, the fclone cache and the small-head cache, which
// __alloc_skb/napi_alloc_skb allocate from. weak: only families that link
// net/core/skbuff.c have it.
extern void skb_init(void) __attribute__((weak));
// fs/seq_file.c's only init step (the seq_file slab cache). upstream calls it
// from vfs_caches_init(), which the container does not run; the file itself
// has no initcall. weak because only families that link fs/seq_file.c have it.
//
extern void seq_file_init(void) __attribute__((weak));
// the seq_file bottom layer (names_cachep for fs/d_path.c's __getname).
extern void lx_seqbase_init(void) __attribute__((weak));
// the firmware-loader bottom layer (names_cachep for fs.h's __getname). weak
// because only FW_LOADER_FAMILIES link lx_fwbase.c.
extern void lx_fwbase_init(void) __attribute__((weak));
extern initcall_entry_t __initcall0_end[];
extern initcall_entry_t __initcall1_end[];
extern initcall_entry_t __initcall2_end[];
extern initcall_entry_t __initcall3_end[];
extern initcall_entry_t __initcall4_end[];
extern initcall_entry_t __initcall5_end[];
extern initcall_entry_t __initcall6_end[];
extern initcall_entry_t __initcall7_end[];
extern initcall_entry_t __initcall7s_start[];
extern initcall_entry_t __initcall7s_end[];

static void lx_run_one(const char *level, initcall_entry_t *b, initcall_entry_t *e)
{
    if (!b || !e)
        return;
    (void)level;
    for (initcall_entry_t *p = b; p < e; p++) {
        initcall_t fn = initcall_from_entry(p);
        if (fn)
            (void)fn();
    }
}

// lx_work.c: starts the timer thread, which also keeps jiffies current.
void lx_timers_start(void);

// the drm families never ran the built-in initcalls (dma-buf's needs a real
// kern_mount); they keep that behaviour, the others run every level.
void lx_corelib_init(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    lx_timers_start();
    if (radix_tree_init)
        radix_tree_init();
    if (maple_tree_init)
        maple_tree_init();
    if (skb_init)
        skb_init();
    if (lx_seqbase_init)
        lx_seqbase_init();
    if (seq_file_init)
        seq_file_init();
    // firmware_class_init() is an fs_initcall (level 5) and reads its path
    // through fs.h's __getname(), so names_cachep must exist before the initcall
    // loop below.
    if (lx_fwbase_init)
        lx_fwbase_init();
#ifdef KLD_WQ_UPSTREAM
    // init/main.c calls these between the early mm/lib init and the initcalls;
    // workqueue's pool ids are an idr, so the radix tree node cache above must
    // already exist.
    lx_workqueue_core_start();
#endif
// hrtimers_init() is called from lx_timers_start() (it must precede the tick
// thread, which expires the hrtimer queues), not here.
#ifndef KLD_DRM_OWNS_MODULE_OPS
    lx_run_one("0", __initcall0_start, __initcall0_end);
    lx_run_one("1", __initcall1_start, __initcall1_end);
    lx_run_one("2", __initcall2_start, __initcall2_end);
    lx_run_one("3", __initcall3_start, __initcall3_end);
    lx_run_one("4", __initcall4_start, __initcall4_end);
    lx_run_one("5", __initcall5_start, __initcall5_end);
    lx_run_one("6", __initcall6_start, __initcall6_end);
    lx_run_one("7", __initcall7_start, __initcall7_end);
    lx_run_one("7s", __initcall7s_start, __initcall7s_end);
#endif
}

// end of file.
