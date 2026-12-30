// kdrm_render.c - kernel functions only a render node's real clients reach: Mesa's context and
// execbuffer ioctls. shared by every drm family (DRMCLIENT_<family> in the Makefile).
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <linux/mm.h>

// the name of the thread that serves the request, like comm of the calling task.
char *__get_task_comm(char *buf, size_t buf_size, struct task_struct *tsk)
{
    strscpy_pad(buf, tsk ? tsk->comm : "", buf_size);
    return buf;
}

void *vmemdup_user(const void __user *src, size_t len)
{
    void *p = kvmalloc(len, GFP_USER);
    if (!p)
        return ERR_PTR(-ENOMEM);
    if (copy_from_user(p, src, len)) {
        kvfree(p);
        return ERR_PTR(-EFAULT);
    }
    return p;
}

// returns the length without the NUL, count when there is none, -EFAULT on a bad pointer. read
// in small steps that never cross a page, so a string at the end of a mapping still works.
long strncpy_from_user(char *dst, const char __user *src, long count)
{
    long done = 0;
    while (done < count) {
        unsigned long at = (unsigned long)src + done;
        long n = 64 - (long)(at & 63);
        char *nul;
        if (n > count - done)
            n = count - done;
        if (copy_from_user(dst + done, (const void __user *)at, n))
            return -EFAULT;
        nul = memchr(dst + done, 0, n);
        if (nul)
            return nul - dst;
        done += n;
    }
    return count;
}

// end of file.
