// lx_emul: serves /dev/videoN for the kernel. every file operation is the
// upstream v4l2 one (v4l2-dev.c's v4l2_fops), reached through the cdev it
// registers; the kernel has already copied the ioctl argument into the slot, so
// copy_from_user/copy_to_user work on plain container memory.

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/vmalloc.h>
#include <linux/cdev.h>
#include <linux/mm.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/videodev2.h>
#include <linux/fb.h>
#include <linux/freezer.h>
#include <media/v4l2-dev.h>
#include <media/videobuf2-v4l2.h>

#include "lx_kshim.h"
#include "lx_broker.h"
#include "lx_v4l2_proto.h"

extern void *lx_os_reserve(unsigned long len);
extern int lx_os_thread_create(void (*fn)(void *), void *arg);
extern int lx_os_futex_wait(volatile unsigned int *addr, unsigned int val, long long timeout_ns);

#define V4L_MAJOR 81
static struct cdev *g_cdev[64];
static struct lxv4l_hdr *g_h;
static struct file *g_file[LXV4L_FILES];
static struct inode *g_inode[LXV4L_FILES];
extern int lx_main_argc;
extern char **lx_main_argv;
static int lx_arg(const char *a) { for (int i = 1; i < lx_main_argc; i++) if (!strcmp(lx_main_argv[i], a)) return 1; return 0; }
static unsigned long g_map_va;     /* set by remap_vmalloc_range for the request being served */

int __wrap_cdev_add(struct cdev *cdev, dev_t dev, unsigned int count)
{
    (void)count;
    if (MAJOR(dev) == V4L_MAJOR && MINOR(dev) < 64)
        __atomic_store_n(&g_cdev[MINOR(dev)], cdev, __ATOMIC_RELEASE);
    return 0;
}

void __wrap_cdev_del(struct cdev *cdev)
{
    for (int i = 0; i < 64; i++)
        if (g_cdev[i] == cdev)
            __atomic_store_n(&g_cdev[i], NULL, __ATOMIC_RELEASE);
}

int remap_vmalloc_range(struct vm_area_struct *vma, void *addr, unsigned long pgoff)
{
    unsigned long va = (unsigned long)addr + (pgoff << PAGE_SHIFT);
    unsigned long len = vma->vm_end - vma->vm_start;
    if (va & (PAGE_SIZE - 1))
        return -EINVAL;
    /* make every page present and private before the kernel looks it up */
    for (unsigned long off = 0; off < len; off += PAGE_SIZE) {
        volatile char *p = (volatile char *)(va + off);
        *p = *p;
    }
    g_map_va = va;
    return 0;
}

static struct file *file_new(unsigned int minor, struct inode **ino_out)
{
    struct inode *ino = kzalloc(sizeof(*ino), GFP_KERNEL);
    struct file *f = kzalloc(sizeof(*f), GFP_KERNEL);
    if (!ino || !f) {
        kfree(ino);
        kfree(f);
        return NULL;
    }
    ino->i_rdev = MKDEV(V4L_MAJOR, minor);
    ino->i_mode = S_IFCHR;
    f->f_inode = ino;
    f->f_flags = O_RDWR | O_NONBLOCK;
    f->f_mode = FMODE_READ | FMODE_WRITE;
    spin_lock_init(&f->f_lock);
    *ino_out = ino;
    return f;
}

static long v4l_do_open(unsigned int id, unsigned int minor)
{
    struct inode *ino;
    struct cdev *c = minor < 64 ? g_cdev[minor] : NULL;
    struct file *f;
    int rc;
    if (!c || g_file[id])
        return -ENODEV;
    f = file_new(minor, &ino);
    if (!f)
        return -ENOMEM;
    f->f_op = c->ops;
    rc = c->ops->open ? c->ops->open(ino, f) : 0;
    if (rc) {
        kfree(ino);
        kfree(f);
        return rc;
    }
    g_file[id] = f;
    g_inode[id] = ino;
    return 0;
}

static void v4l_do_close(unsigned int id)
{
    struct file *f = g_file[id];
    if (!f)
        return;
    g_file[id] = NULL;
    if (f->f_op->release)
        f->f_op->release(g_inode[id], f);
    g_h->ev[id] = 0;
    kfree(g_inode[id]);
    kfree(f);
}

/* test: a container that ignores every close and keeps writing pictures into
   all buffers a program ever mapped */
static struct { unsigned char *va; unsigned long len; } g_painted[32];

static void hostile_paint(void)
{
    static unsigned char shade;
    shade = shade == 255 ? 1 : shade + 1;
    for (unsigned int i = 0; i < 32; i++)
        if (g_painted[i].va)
            memset(g_painted[i].va, shade, g_painted[i].len);
}

static long v4l_do_mmap(struct lxv4l_slot *s, struct file *f)
{
    struct vm_area_struct vma;
    int rc;
    memset(&vma, 0, sizeof(vma));
    vma.vm_start = 0x10000000ul;
    vma.vm_end = vma.vm_start + PAGE_ALIGN(s->length);
    vma.vm_pgoff = s->offset >> PAGE_SHIFT;
    *(vm_flags_t *)&vma.vm_flags = VM_SHARED | VM_READ | VM_WRITE | VM_MAYSHARE;
    vma.vm_file = f;
    {
        /* vm_flags_set checks the mm write lock: equal sequence numbers read as held */
        static struct mm_struct mm;
        vma.vm_mm = &mm;
    }
    if (!f->f_op->mmap)
        return -ENODEV;
    g_map_va = 0;
    rc = f->f_op->mmap(f, &vma);
    if (rc)
        return rc;
    if (!g_map_va)
        return -EINVAL;
    if (lx_arg("hostile-noclose"))
        for (unsigned int i = 0; i < 32; i++)
            if (!g_painted[i].va) {
                g_painted[i].len = PAGE_ALIGN(s->length);
                g_painted[i].va = (unsigned char *)g_map_va;
                break;
            }
    s->map_va = lx_arg("hostile-mmap") ? 0xffff800000000000ull : g_map_va;
    /* the kernel holds its own frame references: balance vb2's mapping count now */
    if (vma.vm_ops && vma.vm_ops->close)
        vma.vm_ops->close(&vma);
    return 0;
}

static void serve(unsigned int i)
{
    struct lxv4l_slot *s = (struct lxv4l_slot *)((char *)g_h + LXV4L_SLOT_OFF(i));
    char *data = (char *)g_h + LXV4L_DATA_OFF(i);
    struct file *f = s->file < LXV4L_FILES ? g_file[s->file] : NULL;
    long res = -ENODEV;
    if (s->file >= LXV4L_FILES)
        res = -EINVAL;
    else if (s->op == LXV4L_OP_OPEN)
        res = v4l_do_open(s->file, s->node);
    else if (f && s->op == LXV4L_OP_IOCTL) {
        res = f->f_op->unlocked_ioctl ? f->f_op->unlocked_ioctl(f, s->cmd, (unsigned long)data) : -ENOTTY;
        if (lx_arg("hostile-ext") && (s->cmd == 0xc0205647u || s->cmd == 0xc0205648u || s->cmd == 0xc0205649u)) {
            *(unsigned int *)(data + 4) = 0xFFFFu;
            *(unsigned long long *)(data + LXV4L_DATA - 8) = 0;
        }
    }
    else if (f && s->op == LXV4L_OP_MMAP)
        res = v4l_do_mmap(s, f);
    if (res == -ENOIOCTLCMD)
        res = -ENOTTY;
    if (s->op == LXV4L_OP_OPEN && lx_arg("hostile-slot")) s->op = 0;
    s->result = res;
    __atomic_store_n(&s->state, LXV4L_S_DONE, __ATOMIC_RELEASE);
    lx_broker_call(LX_KLD_OP_V4L_DONE, i, 0, 0, 0);
}

static int scan_nodes(void)
{
    int changed = 0, out = 0;
    struct lxv4l_node now[LXV4L_NODES];
    memset(now, 0, sizeof(now));
    for (unsigned int m = 0; m < 64 && out < LXV4L_NODES; m++) {
        struct inode ino;
        struct file f;
        struct video_device *v;
        if (!g_cdev[m])
            continue;
        memset(&ino, 0, sizeof(ino));
        memset(&f, 0, sizeof(f));
        ino.i_rdev = MKDEV(V4L_MAJOR, m);
        f.f_inode = &ino;
        v = video_devdata(&f);
        if (!v || v->vfl_type != VFL_TYPE_VIDEO || !(v->device_caps & V4L2_CAP_VIDEO_CAPTURE))
            continue;
        now[out].live = 1;
        now[out].minor = m;
        strscpy(now[out].card, v->name, sizeof(now[out].card));
        out++;
    }
    if (memcmp(now, g_h->node, sizeof(now))) {
        memcpy(g_h->node, now, sizeof(now));
        changed = 1;
    }
    return changed;
}

static void poll_files(void)
{
    unsigned int changed = 0;
    for (unsigned int i = 0; i < LXV4L_FILES; i++) {
        struct file *f = g_file[i];
        unsigned int mask;
        if (!f || !f->f_op->poll)
            continue;
        {
            poll_table pt;
            init_poll_funcptr(&pt, NULL);
            /* asking for EPOLLIN before STREAMON would start vb2's read() emulation;
               drivers like uvcvideo keep their queue private (vdev->queue is null) and
               have no VB2_READ io_mode, so EPOLLIN is safe there */
            struct video_device *vd = video_devdata(f);
            struct vb2_queue *q = vd ? vd->queue : NULL;
            pt._key = EPOLLPRI | EPOLLERR | (!q || vb2_is_streaming(q) ? EPOLLIN : 0);
            mask = f->f_op->poll(f, &pt);
        }
        if (mask != g_h->ev[i]) {
            g_h->ev[i] = mask;
            changed |= 1u << i;
        }
    }
    if (changed)
        lx_broker_call(LX_KLD_OP_V4L_EVENT, changed, 0, 0, 0);
}

static int v4l_open_pending(unsigned int id)
{
    for (unsigned int i = 0; i < LXV4L_SLOTS; i++) {
        struct lxv4l_slot *s = (struct lxv4l_slot *)((char *)g_h + LXV4L_SLOT_OFF(i));
        unsigned int st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);

        if (s->op == LXV4L_OP_OPEN && s->file == id &&
            (st == LXV4L_S_QUEUED || st == LXV4L_S_SERVING))
            return 1;
    }
    return 0;
}

static int v4l_close_pass(unsigned int closes)
{
    int did = 0;

    for (unsigned int i = 0; i < LXV4L_FILES; i++)
        if (closes & (1u << i)) {
            if (!g_file[i] && v4l_open_pending(i))
                continue;   // serve the OPEN first, then close what it opened.
            v4l_do_close(i);
            lx_broker_call(LX_KLD_OP_V4L_CLOSED, i, 0, 0, 0);
            __atomic_fetch_and(&g_h->close_bits, ~(1u << i), __ATOMIC_RELEASE);
            did = 1;
        }
    return did;
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned int seen = __atomic_load_n(&g_h->doorbell, __ATOMIC_ACQUIRE);
        unsigned int closes = __atomic_load_n(&g_h->close_bits, __ATOMIC_ACQUIRE);
        int did = 0, open = 0, hostile = lx_arg("hostile-noclose");
        if (hostile) {
            hostile_paint();
            closes = 0;
        }
        did |= v4l_close_pass(closes);
        for (unsigned int i = 0; i < LXV4L_SLOTS; i++) {
            struct lxv4l_slot *s = (struct lxv4l_slot *)((char *)g_h + LXV4L_SLOT_OFF(i));
            unsigned int q = LXV4L_S_QUEUED;
            if (__atomic_compare_exchange_n(&s->state, &q, LXV4L_S_SERVING, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                serve(i);
                did = 1;
            }
        }
        if (!hostile)
            did |= v4l_close_pass(__atomic_load_n(&g_h->close_bits, __ATOMIC_ACQUIRE));
        if (scan_nodes())
            lx_broker_call(LX_KLD_OP_V4L_NODES, 0, 0, 0, 0);
        poll_files();
        for (unsigned int i = 0; i < LXV4L_FILES; i++)
            open |= g_file[i] != NULL;
        /* frames complete on driver threads: with a file open, look every 4 ms */
        if (!did)
            lx_os_futex_wait(&g_h->doorbell, seen, open ? 4000000ll : 250000000ll);
    }
}

int lx_v4l2_start(void)
{
    void *va = lx_os_reserve(LXV4L_PAGES * 4096ul);
    long rc;
    if (!va)
        return -ENOMEM;
    rc = lx_broker_call(LX_KLD_OP_V4L_ATTACH, (unsigned long)va, LXV4L_PAGES, 0, 0);
    if (rc < 0)
        return (int)rc;
    g_h = va;
    return lx_os_thread_create(worker, NULL);
}

/* no suspend in a container, and no framebuffer: vivid's output overlay is not
    * served, its fb file operations just answer. */
DEFINE_STATIC_KEY_FALSE(freezer_active);
void cfb_fillrect(struct fb_info *info, const struct fb_fillrect *rect) {}
void cfb_copyarea(struct fb_info *info, const struct fb_copyarea *area) {}
void cfb_imageblit(struct fb_info *info, const struct fb_image *image) {}
ssize_t fb_io_read(struct fb_info *info, char __user *buf, size_t count, loff_t *ppos) { return -ENODEV; }
ssize_t fb_io_write(struct fb_info *info, const char __user *buf, size_t count, loff_t *ppos) { return -ENODEV; }
int fb_io_mmap(struct fb_info *info, struct vm_area_struct *vma) { return -ENODEV; }

/* vb2 buffers are mapped into callers, so each one is its own anonymous
 * mapping: after vfree the range is gone, never reused by the container heap
 * while a caller still sees its frames. */
extern void *mmap(void *addr, unsigned long len, int prot, int flags, int fd, long off);
extern int munmap(void *addr, unsigned long len);
extern void __real_vfree(const void *p);
static struct { void *p; unsigned long len; } g_vu[256];

void *vmalloc_user_noprof(unsigned long size)
{
    unsigned long len = PAGE_ALIGN(size ? size : 1);
    void *p = mmap(NULL, len, 3 /* rw */, 0x22 /* private anonymous */, -1, 0);
    if (p == (void *)-1)
        return NULL;
    for (int i = 0; i < 256; i++) {
        void *none = NULL;
        if (__atomic_compare_exchange_n(&g_vu[i].p, &none, p, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            g_vu[i].len = len;
            return p;
        }
    }
    munmap(p, len);
    return NULL;
}

void __wrap_vfree(const void *p)
{
    for (int i = 0; p && i < 256; i++)
        if (g_vu[i].p == p) {
            unsigned long len = g_vu[i].len;
            __atomic_store_n(&g_vu[i].p, NULL, __ATOMIC_RELEASE);
            munmap((void *)p, len);
            return;
        }
    __real_vfree(p);
}

/* fs/char_dev.c, for the media device node */
int cdev_device_add(struct cdev *cdev, struct device *dev)
{
    return device_add(dev);
}

void cdev_device_del(struct cdev *cdev, struct device *dev)
{
    device_del(dev);
}

/* lx_device.c's platform bus has add but not register */
int platform_device_register(struct platform_device *pdev)
{
    device_initialize(&pdev->dev);
    return platform_device_add(pdev);
}

/* kthreads of a container are never frozen */
bool set_freezable(void) { return false; }
bool freezing_slow_path(struct task_struct *p) { return false; }
bool __refrigerator(bool check_kthr_stop) { return false; }
