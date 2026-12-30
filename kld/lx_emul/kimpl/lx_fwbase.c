
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/cred.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/fs.h>
#include <linux/firmware.h>
#include <linux/kernel_read_file.h>
#include <linux/initrd.h>
#include <linux/reboot.h>
#include <linux/moduleparam.h>
#include <linux/errno.h>
#include <linux/string.h>

#include "lx_kshim.h"

// the buffer cache for __getname and __putname. it is weak so the seq-file
// definition wins when a family links both.
__attribute__((weak)) struct kmem_cache *names_cachep;

void lx_fwbase_init(void)
{
    if (!names_cachep)
        names_cachep = kmem_cache_create("names_cache", PATH_MAX, 0, 0, NULL);
}

// reads a firmware file with the kernel_read_file contract: bytes read or an error.
// the buffer is vmalloc'd because the loader frees it with vfree, and -ENOENT passes through.
int lx_fw_loaded;   // files a card starts from, not the country rules: tells a missing file from a card that failed

ssize_t kernel_read_file_from_path_initns(const char *path, loff_t offset,
                                          void **buf, size_t buf_size,
                                          size_t *file_size,
                                          enum kernel_read_file_id id)
{
    long i_size;
    void *allocated = NULL;
    size_t pos, copied = 0, wanted;
    bool whole_file;
    long n;
    int ret = 0;

    (void)id;
    if (!path || !*path)
        return -EINVAL;
    if (offset < 0 || (offset != 0 && (!*buf || !file_size)))
        return -EINVAL;
    i_size = lx_os_file_size(path);
    if (i_size < 0)
        return -ENOENT;
    if (i_size <= 0)
        return -EINVAL;
    if (!strstr(path, "regulatory"))
        lx_fw_loaded++;
    // a full read must fit the buffer; a partial read (file_size set) may be
    // smaller than the file, exactly as upstream.
    if (!file_size && offset == 0 && (size_t)i_size > buf_size)
        return -EFBIG;
    whole_file = (offset == 0 && (size_t)i_size <= buf_size);

    if (file_size)
        *file_size = (size_t)i_size;
    // the loader frees the buffer with vfree(), so it must be vmalloc'd.
    if (!*buf) {
        *buf = allocated = vmalloc((unsigned long)i_size);
        if (!*buf)
            return -ENOMEM;
    }

    pos = (size_t)offset;
    wanted = buf_size - copied;
    if (wanted > (size_t)i_size - pos)
        wanted = (size_t)i_size - pos;
    if (wanted) {
        n = lx_os_read_file_at(path, (char *)*buf + copied,
                               (unsigned long)wanted, (long)pos);
        if (n < 0) {
            ret = -EIO;
            goto out;
        }
        copied += (size_t)n;
        pos += (size_t)n;
    }
    if (whole_file && pos != (size_t)i_size) {
        ret = -EIO;
        goto out;
    }

out:
    if (ret < 0 && allocated) {
        vfree(*buf);
        *buf = NULL;
    }
    return ret < 0 ? ret : (ssize_t)copied;
}

// the credential sentinel the firmware loader uses around its read. prepare_kernel_cred
// must not be NULL, or the loader returns -ENOMEM; usage resets to 1 and the static
// object is never freed.
struct task_struct init_task;

static struct cred lx_kernel_cred;

struct cred *prepare_kernel_cred(struct task_struct *daemon)
{
    (void)daemon;
    memset(&lx_kernel_cred, 0, sizeof(lx_kernel_cred));
    atomic_long_set(&lx_kernel_cred.usage, 1);
    return &lx_kernel_cred;
}

const struct cred *override_creds(const struct cred *new)
{
    (void)new;
    return NULL;
}

void revert_creds(const struct cred *old)
{
    (void)old;
}

void __put_cred(struct cred *cred)
{
    (void)cred;
}

// built-in firmware: none is linked into a container
bool firmware_is_builtin(const struct firmware *fw)
{
    (void)fw;
    return false;
}

bool firmware_request_builtin_buf(struct firmware *fw, const char *name,
                                  void *buf, size_t size)
{
    (void)fw; (void)name; (void)buf; (void)size;
    return false;
}

// no initramfs, no reboot notifier consumer
void wait_for_initramfs(void)
{
}

int register_reboot_notifier(struct notifier_block *nb)
{
    (void)nb;
    return 0;
}

int unregister_reboot_notifier(struct notifier_block *nb)
{
    (void)nb;
    return 0;
}

// end of file.
