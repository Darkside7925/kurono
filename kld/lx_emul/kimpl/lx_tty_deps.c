// lx_emul: address-taken functions the TTY core stores in struct file_operations and its sysctl table.
// tty_io.c's tty_fops uses copy_splice_read/iter_file_splice_write and the tty_table uses proc_dobool.
// The symbols are referenced through DATA relocations (the table initialisers), so gen_stubs
// classifies them as DATA and refuses to emit a call stub.

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/sysctl.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/errno.h>

__attribute__((weak))
ssize_t copy_splice_read(struct file *in, loff_t *ppos,
                         struct pipe_inode_info *pipe, size_t len,
                         unsigned int flags)
{
    (void)in; (void)ppos; (void)pipe; (void)len; (void)flags;
    return -EINVAL;
}

__attribute__((weak))
ssize_t iter_file_splice_write(struct pipe_inode_info *pipe, struct file *out,
                               loff_t *ppos, size_t len, unsigned int flags)
{
    (void)pipe; (void)out; (void)ppos; (void)len; (void)flags;
    return -EINVAL;
}

__attribute__((weak))
int proc_dobool(const struct ctl_table *table, int write, void *buffer,
                size_t *lenp, loff_t *ppos)
{
    (void)table; (void)write; (void)buffer; (void)lenp; (void)ppos;
    return -EINVAL;
}

// drivers/tty/tty_io.c calls these from tty_register_driver()/
// tty_unregister_driver(); with CONFIG_PROC_FS on they are the fs/proc/proc_tty.c
// implementations, which the container does not link (no procfs tree). /proc/tty
// is a debugging view only, so registration is inert.
__attribute__((weak))
void proc_tty_register_driver(struct tty_driver *driver)
{
    (void)driver;
}

__attribute__((weak))
void proc_tty_unregister_driver(struct tty_driver *driver)
{
    (void)driver;
}

// credentials
// tty_ldisc_get() gates a dynamically-loaded line discipline on
// capable(CAP_SYS_MODULE) || tty_ldisc_autoload. The container is the
// privileged host of its device (it holds the broker grant) and has no cred
// structure; a driver's capable() gate therefore passes. Same answer as the
// skb bottom layer's copy.
__attribute__((weak))
bool capable(int cap)
{
    (void)cap;
    return true;
}

__attribute__((weak))
bool ns_capable(struct user_namespace *ns, int cap)
{
    (void)ns; (void)cap;
    return true;
}

// the TTY start-up the container does not get for free
// A real kernel reaches the TTY core through drivers/char/mem.c's
// chr_dev_init (fs_initcall), which ends with tty_init(); n_tty_init() is
// called by printk's console_init() (kernel/printk/printk.c). The container has
// neither those files nor init/main.c, so the built-in initcall levels do not
// carry them and the N_TTY line discipline is never registered - which is what
// made tty_ldisc_get() fall through to capable()/request_module in the first
// place. Run them once, in order, before any usb-serial port is opened.
//
static int lx_tty_started;

void lx_tty_core_start(void)
{
    extern void n_tty_init(void);
    extern int tty_init(void);
    if (lx_tty_started)
        return;
    lx_tty_started = 1;
    n_tty_init();      // printk's console_init order: the ldisc before the core
    (void)tty_init();  // chr_dev_init's tail: /dev/tty + /dev/console + tty class
}

// end of file.
