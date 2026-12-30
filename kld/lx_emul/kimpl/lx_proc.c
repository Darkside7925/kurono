// lx_proc: procfs is absent in the container.
//
// input-core (and a few other cores) create /proc entries in their init and
// treat a NULL return as fatal. there is no procfs in a container, but the
// entries are only a debugging interface; return one static dummy so the init
// succeeds and the entries are never reachable. no proc callback is ever
// called because no file exists.

#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

static char lx_proc_dummy;

// block/genhd.c's proc_genhd_init creates /proc/diskstats and /proc/partitions
// through proc_create_seq (the proc_create_seq_private alias). same story as
// proc_create: no procfs, one dummy entry, no callback can ever fire.
struct proc_dir_entry *proc_create_seq_private(const char *name, umode_t mode,
                                               struct proc_dir_entry *parent,
                                               const struct seq_operations *ops,
                                               unsigned int state_size,
                                               void *data)
{
    (void)name;
    (void)mode;
    (void)parent;
    (void)ops;
    (void)state_size;
    (void)data;
    return (struct proc_dir_entry *)&lx_proc_dummy;
}

struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *parent)
{
    (void)name;
    (void)parent;
    return (struct proc_dir_entry *)&lx_proc_dummy;
}

struct proc_dir_entry *proc_create(const char *name, umode_t mode,
                                   struct proc_dir_entry *parent,
                                   const struct proc_ops *proc_ops)
{
    (void)name;
    (void)mode;
    (void)parent;
    (void)proc_ops;
    return (struct proc_dir_entry *)&lx_proc_dummy;
}

// scsi_proc.c creates /proc/scsi/<host>/<id> through proc_create_data (the
// proc_create variant that also takes the private data); the entry is only a
// debugging interface and no procfs exists here. a non-NULL dummy keeps
// scsi_proc_host_add from logging a registration failure.
struct proc_dir_entry *proc_create_data(const char *name, umode_t mode,
                                       struct proc_dir_entry *parent,
                                       const struct proc_ops *proc_ops,
                                       void *data)
{
    (void)name;
    (void)mode;
    (void)parent;
    (void)proc_ops;
    (void)data;
    return (struct proc_dir_entry *)&lx_proc_dummy;
}

void remove_proc_entry(const char *name, struct proc_dir_entry *parent)
{
    (void)name;
    (void)parent;
}

// end of file.
