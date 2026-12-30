// lx_fasync: the fasync list a character driver (hidraw) hands its file to.
//
// The bodies are fs/fcntl.c's: the same list under the file's f_lock and one
// global lock, the same FASYNC flag/entry invariant, and the removed entry is
// freed through RCU because kill_fasync walks the list without the lock.
//
// Delivery differs and is documented: kill_fasync() sends SIGIO through
// send_sigio(fown, fd, band). A container file has no f_owner (there is no
// fcntl path that could set one and no process the driver could signal), so
// the walk has nothing to deliver. It still validates every entry and takes
// the entry lock, which is what the driver's list bookkeeping relies on; an
// owner would be reported rather than silently dropped.
//
// end

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/rcupdate.h>

static DEFINE_SPINLOCK(lx_fasync_lock);

struct fasync_struct *fasync_alloc(void)
{
    return kmalloc(sizeof(struct fasync_struct), GFP_KERNEL);
}

void fasync_free(struct fasync_struct *new)
{
    kfree(new);
}

struct fasync_struct *fasync_insert_entry(int fd, struct file *filp,
                                          struct fasync_struct **fapp,
                                          struct fasync_struct *new)
{
    struct fasync_struct *fa, **fp;

    spin_lock(&filp->f_lock);
    spin_lock(&lx_fasync_lock);
    for (fp = fapp; (fa = *fp) != NULL; fp = &fa->fa_next) {
        if (fa->fa_file != filp)
            continue;

        write_lock_irq(&fa->fa_lock);
        fa->fa_fd = fd;
        write_unlock_irq(&fa->fa_lock);
        goto out;
    }

    rwlock_init(&new->fa_lock);
    new->magic = FASYNC_MAGIC;
    new->fa_file = filp;
    new->fa_fd = fd;
    new->fa_next = *fapp;
    rcu_assign_pointer(*fapp, new);
    filp->f_flags |= FASYNC;

out:
    spin_unlock(&lx_fasync_lock);
    spin_unlock(&filp->f_lock);
    return fa;
}

int fasync_remove_entry(struct file *filp, struct fasync_struct **fapp)
{
    struct fasync_struct *fa, **fp;
    int result = 0;

    spin_lock(&filp->f_lock);
    spin_lock(&lx_fasync_lock);
    for (fp = fapp; (fa = *fp) != NULL; fp = &fa->fa_next) {
        if (fa->fa_file != filp)
            continue;

        write_lock_irq(&fa->fa_lock);
        fa->fa_file = NULL;
        write_unlock_irq(&fa->fa_lock);

        *fp = fa->fa_next;
        kfree_rcu(fa, fa_rcu);
        filp->f_flags &= ~FASYNC;
        result = 1;
        break;
    }
    spin_unlock(&lx_fasync_lock);
    spin_unlock(&filp->f_lock);
    return result;
}

static int fasync_add_entry(int fd, struct file *filp,
                            struct fasync_struct **fapp)
{
    struct fasync_struct *new;

    new = fasync_alloc();
    if (!new)
        return -ENOMEM;

    // insert returns the old (updated) entry when the file was already on the
    // list; then the new node was not used and the caller sees "no change".
    if (fasync_insert_entry(fd, filp, fapp, new)) {
        fasync_free(new);
        return 0;
    }
    return 1;
}

int fasync_helper(int fd, struct file *filp, int on,
                  struct fasync_struct **fapp)
{
    if (!on)
        return fasync_remove_entry(filp, fapp);
    return fasync_add_entry(fd, filp, fapp);
}

static void kill_fasync_rcu(struct fasync_struct *fa, int sig, int band)
{
    while (fa) {
        unsigned long flags;

        if (fa->magic != FASYNC_MAGIC) {
            pr_err("kill_fasync: bad magic number in fasync_struct!\n");
            return;
        }
        read_lock_irqsave(&fa->fa_lock, flags);
        if (fa->fa_file && file_f_owner(fa->fa_file))
            pr_warn("kill_fasync: sig %d band %d for an owned file; the container has no signal delivery\n",
                    sig, band);
        read_unlock_irqrestore(&fa->fa_lock, flags);
        fa = rcu_dereference(fa->fa_next);
    }
}

void kill_fasync(struct fasync_struct **fp, int sig, int band)
{
    if (*fp) {
        rcu_read_lock();
        kill_fasync_rcu(rcu_dereference(*fp), sig, band);
        rcu_read_unlock();
    }
}

// end of file.
