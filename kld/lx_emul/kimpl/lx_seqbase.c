// lx_emul: the bottom layer under the upstream fs/seq_file.c core.
//
// fs/seq_file.c is the real, unmodified "synthetic files" helper library
// (seq_open/seq_printf/seq_write/single_open/seq_list_*). Drivers use it for
// /proc and debugfs show() callbacks; in the container the entries themselves
// are inert (lx_proc.c returns a dummy), but the code must still be the real
// thing rather than an abort stub. What seq_file.c expects from the platform
// is small:
//
//   iov_iter        seq_read/seq_read_iter copy with copy_to_iter(). The
//                   container has no address-space boundary: a "user" pointer
//                   is an ordinary pointer in this process, and the shim's
//                   copy_to_user is a straight copy. So iov_iter_init() and
//                   _copy_to_iter() only need to walk the iterator correctly;
//                   the actual copy is the shim's.
//   num_to_str      the decimal helper lib/vsprintf.c exports for
//                   seq_put_decimal_*; reimplemented here so importing the
//                   whole vsprintf (sprint_symbol, rng, ...) is not needed.
//   hex_dump         seq_hex_dump() formats through hex_dump_to_buffer(); the
//                   real lib/hexdump.c is linked by the families that link
//                   seq_file.c (see the Makefile rule that renames its colliding
//                   hex_asc/print_hex_dump).
//   d_path          seq_path/seq_dentry call the real fs/d_path.c, which walks
//                   the rename/mount seqlocks: one-cpu zero-initialized locks
//                   are the correct static answer. names_cachep backs the
//                   __getname() macro in fs.h.
//
//

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/dcache.h>
#include <linux/seqlock.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/uaccess.h>

#include "lx_kshim.h"

// fs/dcache.c and fs/namespace.c own these on a real kernel: the two global
// seqlocks that make the parent walk in fs/d_path.c safe against concurrent
// renames/mounts. The container never renames or mounts anything, so the
// unlocked initial state is exact, not an approximation.
DEFINE_SEQLOCK(rename_lock);
DEFINE_SEQLOCK(mount_lock);

// fs.h's __getname()/__putname() macros allocate PATH_MAX name buffers from
// this cache. Created by lx_seqbase_init() below.
struct kmem_cache *names_cachep;

void lx_seqbase_init(void)
{
    if (!names_cachep)
        names_cachep = kmem_cache_create("names_cache", PATH_MAX, 0, 0, NULL);
}

// file_path is a short wrapper around d_path. d_path comes from fs/d_path.c, which only seq
// families link, so other families keep the auto-stub. the sound family's iterator walk moved.
char *file_path(struct file *filp, char *buf, int buflen)
{
    if (!filp)
        return NULL;
    return d_path(&filp->f_path, buf, buflen);
}

// end of file.
