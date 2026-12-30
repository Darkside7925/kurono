// kld/drm/kdrm_uapi.c: the container side of /dev/dri. Kurono's kernel turns a program's open, ioctl
// or mmap on /dev/dri/cardN into a request in a shared ring (kimpl/lx_dri.h). Worker threads here
// claim a request and run the upstream handler on a struct file whose f_op is the driver's own fops
// (drm_open, drm_ioctl, drm_gem_mmap, ...).

#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/kdev_t.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_prime.h>
#include <linux/mount.h>
#include <linux/dma-buf.h>
#include <linux/scatterlist.h>
#include <linux/fs_context.h>
#include <linux/dcache.h>
#include <linux/pseudo_fs.h>

#include "kimpl/lx_kshim.h"
#include "kimpl/lx_dri.h"
#include "kdrm_fence.h"

extern long lx_broker_call(unsigned int op, unsigned long a0, unsigned long a1,
                           unsigned long a2, unsigned long a3);
extern unsigned long (*lx_uaccess_hook)(int dir, unsigned long uptr, void *kbuf, unsigned long n);
extern void kdri_app_driver(unsigned int test) __attribute__((weak));
extern void lx_pgobj_enable(void);
extern int dma_buf_init(void);   // dma-buf.c, symbol exported from the object by the Makefile
extern struct file *(*lx_fget_hook)(unsigned int fd);   // lx_drm_mm.c
extern void (*kdri_pseudo_free_hook)(struct file *f);   // lx_drm_mm.c fput
extern int  lx_pgobj_lookup(unsigned long va, unsigned int *obj, unsigned int *index);
extern void *lx_os_malloc(unsigned long n);
extern void lx_os_free(void *p);

#define KDRI_WORKERS 8     // at the start; one more whenever all of them are busy, up to one per slot

struct kdri_req {
    struct lxdri_slot *slot;
    unsigned char     *bounce;
    unsigned long long req_id;
    unsigned int       euid;
    unsigned int       aux_cfd, aux_fd;   // import: the dma-buf the caller's fd names
    unsigned int       exp_cfd;           // export: the container fd the upstream code installed
};

struct kdri_file {
    struct file  *filp;
    struct inode *inode;
    unsigned int  refs;
    unsigned int  state;   // 0 free, 1 opening, 2 open
    unsigned int  gen;
    unsigned int  closing;   // the base reference was dropped by a close request
};

static struct lxdri_hdr *g_hdr;
static unsigned char    *g_ring;
static struct drm_device *g_dev;
static void cfd_release(unsigned int cfd);
static long cfd_export_segs(unsigned int cfd, struct lxdri_slot *s);
static struct kdri_file  g_files[LXDRI_FILES];
static volatile unsigned int g_closer_lock;
static __thread struct kdri_req *kdri_cur;

static inline struct lxdri_slot *slot_at(unsigned int i)
{
    return (struct lxdri_slot *)(g_ring + LXDRI_SLOT_OFF(i));
}

// routed user access
static unsigned long kdri_ua(int dir, unsigned long uptr, void *kbuf, unsigned long n)
{
    struct kdri_req *r = kdri_cur;
    unsigned long done = 0;
    if (!r)
        return n;                       // outside a served request: all bytes failed
    while (done < n) {
        unsigned long chunk = n - done;
        unsigned int seq;
        long rc;
        if (chunk > LXDRI_BOUNCE)
            chunk = LXDRI_BOUNCE;
        if (dir == LXDRI_UA_TO_USER)
            memcpy(r->bounce, (char *)kbuf + done, chunk);
        seq = __atomic_load_n(&r->slot->ua_ack, __ATOMIC_ACQUIRE);
        rc = lx_broker_call(LX_KLD_OP_DRI_UACCESS, r->req_id, uptr + done, chunk, (unsigned long)dir);
        if (rc < 0)
            return n - done;            // abandoned, bad range or budget: whole rest fails
        // bounded wait: every 50 ms ask the kernel whether the caller is still there (killed, terminated
        // but not yet reaped); if not, the whole access fails and this worker is free again.
        while (__atomic_load_n(&r->slot->ua_ack, __ATOMIC_ACQUIRE) == seq) {
            lx_os_futex_wait(&r->slot->ua_ack, seq, 50000000ll);
            if (__atomic_load_n(&r->slot->ua_ack, __ATOMIC_ACQUIRE) != seq)
                break;
            if (lx_broker_call(LX_KLD_OP_DRI_UA_CHECK, r->req_id, 0, 0, 0) != 0)
                return n - done;
        }
        if (r->slot->ua_res)
            return n - done;
        if (dir == LXDRI_UA_FROM_USER)
            memcpy((char *)kbuf + done, r->bounce, chunk);
        done += chunk;
    }
    return 0;
}

int kdri_caller_euid(void)
{
    return kdri_cur ? (int)kdri_cur->euid : -1;
}

// get_user/put_user entry points. x86's inline asm calls these with a private
// register ABI (see arch/x86/lib/getuser.S, putuser.S): get: rax=ptr in,
// eax=err and rdx=value out; put: rax=value, rcx=ptr in, ecx=err out; nothing
// else may change. the thunks save everything and call the C routines.
struct kdri_gu { unsigned long val; long err; };

struct kdri_gu kdri_get_user(unsigned long ptr, unsigned long size)
{
    struct kdri_gu g = { 0, 0 };
    if (kdri_ua(LXDRI_UA_FROM_USER, ptr, &g.val, size))
        g.err = -14;
    return g;
}

long kdri_put_user(unsigned long ptr, unsigned long val, unsigned long size)
{
    return kdri_ua(LXDRI_UA_TO_USER, ptr, &val, size) ? -14 : 0;
}

#define KDRI_GET_THUNK(N) \
    __asm__(".text\n.globl __get_user_" #N "\n.type __get_user_" #N ",@function\n" \
            "__get_user_" #N ":\n" \
            "push %rcx\npush %rsi\npush %rdi\npush %r8\npush %r9\npush %r10\npush %r11\n" \
            "mov %rax, %rdi\nmov $" #N ", %esi\ncall kdri_get_user\n" \
            "xchg %rax, %rdx\n" \
            "pop %r11\npop %r10\npop %r9\npop %r8\npop %rdi\npop %rsi\npop %rcx\nret\n" \
            ".size __get_user_" #N ", .-__get_user_" #N "\n")
KDRI_GET_THUNK(1);
KDRI_GET_THUNK(2);
KDRI_GET_THUNK(4);
KDRI_GET_THUNK(8);

#define KDRI_PUT_THUNK(N) \
    __asm__(".text\n.globl __put_user_" #N "\n.type __put_user_" #N ",@function\n" \
            "__put_user_" #N ":\n" \
            "push %rax\npush %rdx\npush %rsi\npush %rdi\npush %r8\npush %r9\npush %r10\npush %r11\n" \
            "sub $8, %rsp\n" \
            "mov %rcx, %rdi\nmov %rax, %rsi\nmov $" #N ", %edx\ncall kdri_put_user\n" \
            "mov %rax, %rcx\n" \
            "add $8, %rsp\n" \
            "pop %r11\npop %r10\npop %r9\npop %r8\npop %rdi\npop %rsi\npop %rdx\npop %rax\nret\n" \
            ".size __put_user_" #N ", .-__put_user_" #N "\n")
KDRI_PUT_THUNK(1);
KDRI_PUT_THUNK(2);
KDRI_PUT_THUNK(4);
KDRI_PUT_THUNK(8);

// files
static struct kdri_file *file_get(unsigned int id)
{
    struct kdri_file *f = &g_files[id & 0xFF];
    unsigned int refs;
    if (__atomic_load_n(&f->state, __ATOMIC_ACQUIRE) != 2 || f->gen != (id >> 8))
        return NULL;
    refs = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
    while (refs) {
        if (__atomic_compare_exchange_n(&f->refs, &refs, refs + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return f;
    }
    return NULL;
}

static void file_release(struct kdri_file *f)
{
    struct file *filp = f->filp;
    struct inode *inode = f->inode;
    if (filp->f_op && filp->f_op->release)
        filp->f_op->release(inode, filp);
    kfree(filp);
    kfree(inode);
    f->filp = NULL;
    f->inode = NULL;
    __atomic_store_n(&f->state, 0, __ATOMIC_RELEASE);
}

static void file_put(struct kdri_file *f)
{
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) == 0)
        file_release(f);
}

static long do_open(struct lxdri_slot *s)
{
    struct kdri_file *f = &g_files[s->file_id & 0xFF];
    struct inode *inode;
    struct file *filp;
    unsigned int zero = 0;
    long ret;
    if (!__atomic_compare_exchange_n(&f->state, &zero, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -EBUSY;
    inode = kzalloc(sizeof(*inode), GFP_KERNEL);
    filp = kzalloc(sizeof(*filp), GFP_KERNEL);
    if (!inode || !filp || !g_dev->driver->fops) {
        kfree(inode); kfree(filp);
        __atomic_store_n(&f->state, 0, __ATOMIC_RELEASE);
        return -ENOMEM;
    }
    inode->i_rdev = MKDEV(226, s->open_minor);
    inode->i_mode = S_IFCHR | 0666;
    inode->i_mapping = &inode->i_data;
    lx_file_ref_init(filp);
    filp->f_inode = inode;
    filp->f_mapping = inode->i_mapping;
    filp->f_op = g_dev->driver->fops;
    filp->f_flags = s->open_flags;
    filp->f_mode = FMODE_READ | FMODE_WRITE;
    mutex_init(&filp->f_pos_lock);
    ret = filp->f_op->open ? filp->f_op->open(inode, filp) : 0;
    if (ret) {
        kfree(inode); kfree(filp);
        __atomic_store_n(&f->state, 0, __ATOMIC_RELEASE);
        return ret;
    }
    f->filp = filp;
    f->inode = inode;
    f->gen = s->file_id >> 8;
    f->closing = 0;
    __atomic_store_n(&f->refs, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&f->state, 2, __ATOMIC_RELEASE);
    return 0;
}

static unsigned int g_slow_ms;   // rig (test 8): GETRESOURCES takes this long to start, so a caller can be parked in it

// an ioctl the container cannot serve for real gets the error a kernel built without that option gives, before
// the driver runs into a function that is not there. a family lists its own.
long __weak kdri_family_refuse(unsigned int cmd)
{
    return 0;
}

// a family may prepare an object before drm's own mmap runs (nouveau moves a
// mapped buffer to system memory and pins it there). negative: the mmap's error.
long __weak kdri_family_prepare_mmap(struct file *filp, unsigned long pgoff, unsigned long npages)
{
    (void)filp; (void)pgoff; (void)npages;
    return 0;
}

// for the shim's wait paths: 0 no request, 1 still here, 2 caller abandoned.
int kdri_request_state(void)
{
    struct kdri_req *r = kdri_cur;
    if (!r || !r->slot)
        return 0;
    if (__atomic_load_n(&r->slot->state, __ATOMIC_ACQUIRE) != LXDRI_S_SERVING)
        return 0;
    return lx_broker_call(LX_KLD_OP_DRI_UA_CHECK, r->req_id, 0, 0, 0) ? 2 : 1;
}

static long do_ioctl(struct lxdri_slot *s)
{
    struct kdri_file *f = file_get(s->file_id);
    long ret;
    if (!f)
        return -ENODEV;
    if (g_slow_ms && (s->cmd & 0xFF) == 0xA0)
        lx_os_sleep_ns((unsigned long long)g_slow_ms * 1000000ull);
    ret = kdri_family_refuse(s->cmd);
    if (!ret)
        ret = f->filp->f_op->unlocked_ioctl ? f->filp->f_op->unlocked_ioctl(f->filp, s->cmd, (unsigned long)s->arg)
                                            : -ENOTTY;
    {   // the first refused calls of a boot, a program only says "no gpu"
        static int told;
        if (ret < 0 && ret != -EAGAIN && ret != -EINTR && ret != -ERESTARTSYS && ret != -ETIME && told < 40) {
            told++;
            pr_info("[kdri] ioctl 0x%02x size %u -> %ld\n", s->cmd & 0xFF, (s->cmd >> 16) & 0x3FFF, ret);
        }
    }
    if (kdri_cur && kdri_cur->exp_cfd) {          // the request installed one of our fds
        unsigned int cfd = kdri_cur->exp_cfd;
        long rc = 0;
        if ((s->cmd & 0xFF) == 0x2d)              // DRM_IOCTL_PRIME_HANDLE_TO_FD: a dma-buf, export its pages
            rc = ret == 0 ? cfd_export_segs(cfd, s) : ret;
        else if ((s->cmd & 0xFF) == 0xc1)          // DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD: a sync_file, opaque
            rc = ret;
        else                                       // no bridge for any other installed fd: refuse, never leak it
            rc = ret ? ret : -EOPNOTSUPP;
        if (rc) { cfd_release(cfd); if (!ret) ret = rc; }
        else s->exp_cfd = cfd;
    }
    file_put(f);
    return ret;
}

// a release request from the kernel. it never blocks: a file with requests in flight (they hold
// references) is retried on a later pass, and the kernel reuses the index only after the release
// is complete (closeq_cons advances over finished entries, in order). no lock is held across a
// wait; the pass lock only serialises the scan.
static unsigned char cq_done[LXDRI_CLOSEQ];
static unsigned int  g_cq_pending;

static int try_close(unsigned int id)
{
    if (id & LXDRI_CLOSE_DMABUF) { cfd_release(id & ~LXDRI_CLOSE_DMABUF); return 1; }
    struct kdri_file *f = &g_files[id & 0xFF];
    unsigned int st = __atomic_load_n(&f->state, __ATOMIC_ACQUIRE);
    if (st == 1)
        return 0;                       // still opening: the kernel orders the close after the open's reply
    if (st == 2 && f->gen == (id >> 8)) {
        if (!f->closing) {
            f->closing = 1;
            file_put(f);                // the base reference; the last put releases
        }
        return __atomic_load_n(&f->state, __ATOMIC_ACQUIRE) == 0;
    }
    return st == 0;
}

static int drain_closes(void)
{
    int did = 0;
    unsigned int zero = 0;
    if (!__atomic_compare_exchange_n(&g_closer_lock, &zero, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return 0;
    unsigned int cons = g_hdr->closeq_cons;
    unsigned int prod = __atomic_load_n(&g_hdr->closeq_prod, __ATOMIC_ACQUIRE);
    g_cq_pending = 0;
    for (unsigned int pos = cons; pos != prod; pos++) {
        if (!cq_done[pos % LXDRI_CLOSEQ]) {
            if (try_close(g_hdr->closeq[pos % LXDRI_CLOSEQ])) { cq_done[pos % LXDRI_CLOSEQ] = 1; did = 1; }
            else g_cq_pending++;
        }
    }
    while (cons != prod && cq_done[cons % LXDRI_CLOSEQ]) {
        cq_done[cons % LXDRI_CLOSEQ] = 0;
        cons++;
        __atomic_store_n(&g_hdr->closeq_cons, cons, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_closer_lock, 0, __ATOMIC_RELEASE);
    return did;
}

// the gem mmap handler runs on a fake vma, and its fault callback records the
// pages it would map. the kernel then maps the frames from that page list.
static __thread unsigned long *cap_pfn;
static __thread unsigned long cap_start, cap_n;
static struct mm_struct kdri_dummy_mm;

vm_fault_t vmf_insert_pfn(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn)
{
    (void)vma;
    if (cap_pfn && addr >= cap_start && addr < cap_start + cap_n * PAGE_SIZE)
        cap_pfn[(addr - cap_start) >> PAGE_SHIFT] = pfn;
    return VM_FAULT_NOPAGE;
}

// a user, present, writable pte prot: i915 builds its pfn pte with this
// (pfn_pte(pfn, vma->vm_page_prot)) and pte_pfn() only decodes a pte that has
// _PAGE_PRESENT - an all-zero prot would make it look like a PROT_NONE entry
// and pte_pfn() would invert the pfn.
pgprot_t vm_get_page_prot(unsigned long vm_flags)
{
    pgprotval_t p = _PAGE_PRESENT | _PAGE_USER | _PAGE_ACCESSED | _PAGE_DIRTY;
    if (vm_flags & VM_WRITE)
        p |= _PAGE_RW;
    if (!(vm_flags & VM_EXEC))
        p |= _PAGE_NX;
    return __pgprot(p);
}

// remap_io_sg walks the scatterlist through apply_to_page_range. with no page
// tables here, the callback gets a scratch pte and the pfn it writes is recorded.
int apply_to_page_range(struct mm_struct *mm, unsigned long address,
                        unsigned long size, pte_fn_t fn, void *data)
{
    unsigned long end = address + size;
    (void)mm;
    if (end < address)
        return -EINVAL;
    while (address < end) {
        pte_t pte = __pte(0);
        int err = fn(&pte, address, data);
        if (err)
            return err;
        if (cap_pfn && address >= cap_start && address < cap_start + cap_n * PAGE_SIZE)
            cap_pfn[(address - cap_start) >> PAGE_SHIFT] = pte_pfn(pte);
        address += PAGE_SIZE;
    }
    return 0;
}

// the unwind of a half-finished remap. nothing was mapped for real (the pfns
// above were only read), and the kernel tears a caller's mapping down itself,
// so there is nothing to zap.
void zap_vma_ptes(struct vm_area_struct *vma, unsigned long address, unsigned long size)
{
    (void)vma; (void)address; (void)size;
}

long kdri_mmap_request(struct kdri_file *f, struct lxdri_slot *s)
{
    unsigned long npages = (unsigned long)(s->mm_len >> PAGE_SHIFT);
    struct vm_area_struct *vma;
    unsigned long *pfns;
    unsigned long fl = VM_SHARED | VM_MAYSHARE;
    long ret;
    unsigned int nseg = 0, last_obj = 0, last_end = 0;
    if (!npages || npages > (1ul << 18))      // 1 GiB, the kernel's limit too
        return -EINVAL;
    vma = kzalloc(sizeof(*vma), GFP_KERNEL);
    pfns = lx_os_malloc(npages * sizeof(unsigned long));
    if (!vma || !pfns) {
        kfree(vma); if (pfns) lx_os_free(pfns);
        return -ENOMEM;
    }
    memset(pfns, 0, npages * sizeof(unsigned long));
    if (s->mm_prot & 1) fl |= VM_READ | VM_MAYREAD;
    if (s->mm_prot & 2) fl |= VM_WRITE | VM_MAYWRITE;
    vma->vm_mm = &kdri_dummy_mm;
    vma->vm_start = 0x100000000000ul;
    vma->vm_end = vma->vm_start + s->mm_len;
    vma->vm_pgoff = (unsigned long)(s->mm_offset >> PAGE_SHIFT);
    vm_flags_init(vma, fl);
    vma->vm_file = f->filp;
    vma->vm_page_prot = __pgprot(0);
    if (!f->filp->f_op->mmap) { ret = -ENODEV; goto out; }
    ret = kdri_family_prepare_mmap(f->filp, (unsigned long)(s->mm_offset >> PAGE_SHIFT), npages);
    if (ret < 0)
        goto out;
    // the driver's mmap edits vma flags (vm_flags_set/vma_start_write), which
    // assert the mmap lock is write-held. a real mmap(2) holds it; this scratch
    // vma's dummy mm is locked here for the same reason, so the container log
    // shows no false warning from the seam.
    down_write(&kdri_dummy_mm.mmap_lock);
    ret = f->filp->f_op->mmap(f->filp, vma);
    up_write(&kdri_dummy_mm.mmap_lock);
    if (ret) {
        lx_log("[kdrm-uapi] mmap op failed ");
        lx_log_u((unsigned long)-ret);
        lx_log("\n");
        goto out;
    }
    if (!vma->vm_ops || !vma->vm_ops->fault) {
        lx_log("[kdrm-uapi] mmap left no fault op\n");
        ret = -ENODEV;
        goto close;
    }
    cap_pfn = pfns; cap_start = vma->vm_start; cap_n = npages;
    for (unsigned long i = 0; i < npages; i++) {
        struct vm_fault vmf = { .vma = vma, .address = vma->vm_start + i * PAGE_SIZE,
                                .pgoff = vma->vm_pgoff + i, .flags = FAULT_FLAG_WRITE };
        vm_fault_t r = vma->vm_ops->fault(&vmf);
        if ((r & VM_FAULT_ERROR) || !pfns[i]) {
            // the rig needs to know which of the two failed and where: a driver
            // fault that returned an error, or a fault that claimed success but
            // installed no page (the shim seam is then the suspect).
            lx_log("[kdrm-uapi] mmap fault page ");
            lx_log_u(i);
            lx_log(" -> 0x");
            lx_log_hex(r);
            lx_log(" pfn ");
            lx_log_hex(pfns[i]);
            lx_log("\n");
            ret = -EFAULT;
            break;
        }
    }
    cap_pfn = NULL;
    if (ret)
        goto close;
    for (unsigned long i = 0; i < npages; i++) {
        unsigned int obj, idx;
        if (lx_pgobj_lookup(pfns[i] << PAGE_SHIFT, &obj, &idx)) {
            lx_log("[kdrm-uapi] mmap pfn not a kernel object page ");
            lx_log_hex(pfns[i]);
            lx_log("\n");
            ret = -EFAULT;
            goto close;
        }
        if (nseg && obj == last_obj && idx == last_end) {
            s->seg[nseg - 1].npages++;
            last_end++;
            continue;
        }
        if (nseg >= LXDRI_MAX_SEG) { ret = -ENOMEM; goto close; }
        s->seg[nseg].obj = obj; s->seg[nseg].first = idx; s->seg[nseg].npages = 1; s->seg[nseg].flags = 0;
        nseg++;
        last_obj = obj; last_end = idx + 1;
    }
    s->nseg = nseg;
    ret = 0;
close:
    if (vma->vm_ops && vma->vm_ops->close)
        vma->vm_ops->close(vma);
out:
    // a driver may have swapped the scratch vma's file (i915: an anonymous
    // "i915.gem" file, see vma_set_file above); the reference taken there is
    // dropped here, the mm's own teardown that would normally do it does not
    // exist for this scratch area.
    if (vma->vm_file && vma->vm_file != f->filp)
        fput(vma->vm_file);
    lx_os_free(pfns);
    kfree(vma);
    return ret;
}


// the generated stubs abort the whole process, so a hostile ioctl could kill the
// drm service. these versions refuse with an errno instead.
#include <linux/eventfd.h>
#include <linux/anon_inodes.h>
#include <linux/mount.h>
#include <linux/stdarg.h>

// an anonymous inode file: what i915's gem mmap (mmap_singleton) and the
// eventfd/prime paths ask for. it is defined after the pseudo-file block below
// (it needs g_pseudo_mnt and alloc_file_pseudo).

struct file *dentry_open(const struct path *path, int flags, const struct cred *cred)
{ (void)path; (void)flags; (void)cred; return ERR_PTR(-ENFILE); }

void kill_anon_super(struct super_block *sb) { (void)sb; }
struct eventfd_ctx *eventfd_ctx_fdget(int fd)
{
    // SYNCOBJ_EVENTFD: the kernel resolves the fd in the CALLER's table and pins the
    // eventfd, answering a ctx id (>0) we keep for signal/put. it is only meaningful
    // inside the request whose caller owns fd, so a fd from any other request (or
    // outside one) is a plain EBADF, as upstream would answer.
    struct kdri_req *r = kdri_cur;
    long id;
    if (!r)
        return ERR_PTR(-EBADF);
    id = lx_broker_call(LX_KLD_OP_DRI_EVFD_FDGET, (unsigned long)r->req_id, (unsigned long)fd, 0, 0);
    if (id <= 0)
        return ERR_PTR(id < 0 ? (int)id : -EBADF);
    return (struct eventfd_ctx *)(unsigned long)id;
}
void eventfd_ctx_put(struct eventfd_ctx *ctx)
{
    if (ctx)
        lx_broker_call(LX_KLD_OP_DRI_EVFD_PUT, (unsigned long)ctx, 0, 0, 0);
}
void eventfd_signal_mask(struct eventfd_ctx *ctx, __poll_t mask)
{
    (void)mask;      // i915 asks for plain eventfd_signal (mask 0); the mask is a poll hint we do not carry
    if (ctx)
        lx_broker_call(LX_KLD_OP_DRI_EVFD_SIGNAL, (unsigned long)ctx, 0, 0, 0);
}
void inode_set_bytes(struct inode *inode, loff_t bytes) { (void)inode; (void)bytes; }
// the callback vma is a scratch area that is freed at once; it never owned the
// caller's file, so only the NEW file is referenced here and kdri_mmap_request
// drops that reference when it discards the scratch vma.
void vma_set_file(struct vm_area_struct *vma, struct file *file)
{
    if (!vma || !file)
        return;
    if (vma->vm_file == file)
        return;
    lx_file_ref_inc(file);
    vma->vm_file = file;
}
void __copy_overflow(int size, unsigned long count) { (void)size; (void)count; }
void kernel_fpu_begin_mask(unsigned int kfpu_mask) { (void)kfpu_mask; }
void kernel_fpu_end(void) { }
struct work_struct *current_work(void) { return NULL; }
// ttm faults through this entry with the object's caching prot. record the
// pfn like vmf_insert_pfn; the caller checks it is a kernel-owned object page,
// so a device pfn (vram) is still refused there.
vm_fault_t vmf_insert_pfn_prot(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn, pgprot_t pgprot)
{ (void)vma; (void)pgprot; return vmf_insert_pfn(vma, addr, pfn); }
void __wake_up_locked_key(struct wait_queue_head *wq_head, unsigned int mode, void *key) { (void)wq_head; (void)mode; (void)key; }

// folio_mark_*, wake_up_state and _dev_printk are provided by lx_drm_kapi.c and
// lx_devlog.c for every family.

// dma-buf export uses the container's own fd table, which hands out container fds
// for the kernel to turn into a real fd. import goes back through fget.
#define KDRI_NCFD 2048
struct kdri_cfd {
    struct file            *file;
    struct drm_gem_object  *pinned;     // the gem object pinned for the export, unpinned when the file goes
    unsigned int            state;      // 0 free, 1 reserved, 2 installed
};
static struct kdri_cfd g_cfd[KDRI_NCFD];
static volatile unsigned int g_cfd_lock;
static struct vfsmount *g_pseudo_mnt;
static const struct dentry_operations *g_pseudo_dops;

// a MODE_ATOMIC out fence must be a real fd of the caller, because upstream writes
// it out before the sync_file exists. the kernel reserves a number and binds it later.
static int kdri_fd_is_callers(void)
{
    unsigned int nr;
    if (!kdri_cur)
        return 0;
    if (kdri_cur->slot->kind == LXDRI_K_FDIOCTL)
        return 1;
    nr = kdri_cur->slot->cmd & 0xFF;
    return kdri_cur->slot->kind == LXDRI_K_IOCTL && nr != 0x2d && nr != 0xc1;
}

int get_unused_fd_flags(unsigned flags)
{
    int ret = -EMFILE;
    (void)flags;
    if (kdri_fd_is_callers()) {
        long fd = lx_broker_call(LX_KLD_OP_DRI_OUT_FENCE_RESERVE, kdri_cur->req_id, 0, 0, 0);
        return (int)fd;              // <0 errno, else the caller's reserved fd
    }
    lx_flock(&g_cfd_lock);
    for (int i = 0; i < KDRI_NCFD; i++)
        if (!g_cfd[i].state) { g_cfd[i].state = 1; ret = (int)(LXDRI_CFD_BASE + i); break; }
    lx_funlock(&g_cfd_lock);
    return ret;
}

// the container fd a sync_file (or other exported file) gets when it only has to stay
// alive for a caller fd. state 2 with no pin: the release is the closeq entry the
// kernel sends when the last process fd is gone.
static unsigned int cfd_alloc_for(struct file *file)
{
    unsigned int cfd = 0;
    lx_flock(&g_cfd_lock);
    for (int i = 0; i < KDRI_NCFD; i++)
        if (!g_cfd[i].state) { g_cfd[i].state = 2; g_cfd[i].file = file; g_cfd[i].pinned = NULL; cfd = LXDRI_CFD_BASE + i; break; }
    lx_funlock(&g_cfd_lock);
    return cfd;
}

void put_unused_fd(unsigned int fd)
{
    if (fd < LXDRI_CFD_BASE) {       // an OUT_FENCE reservation: give the number back
        if (kdri_cur)
            lx_broker_call(LX_KLD_OP_DRI_OUT_FENCE_FREE, kdri_cur->req_id, fd, 0, 0);
        return;
    }
    unsigned int i = fd - LXDRI_CFD_BASE;
    lx_flock(&g_cfd_lock);
    if (i < KDRI_NCFD && g_cfd[i].state == 1)
        g_cfd[i].state = 0;
    lx_funlock(&g_cfd_lock);
}

void fd_install(unsigned int fd, struct file *file)
{
    if (fd < LXDRI_CFD_BASE) {       // OUT_FENCE_PTR: bind the reserved number to our sync_file
        unsigned int cfd = cfd_alloc_for(file);
        if (cfd && kdri_cur &&
            lx_broker_call(LX_KLD_OP_DRI_OUT_FENCE_INSTALL, kdri_cur->req_id, fd, cfd, 0) == 0)
            return;
        if (cfd)
            cfd_release(cfd);        // install refused: drop the file we made for it
        return;
    }
    unsigned int i = fd - LXDRI_CFD_BASE;
    lx_flock(&g_cfd_lock);
    if (i < KDRI_NCFD && g_cfd[i].state == 1) {
        g_cfd[i].file = file;
        g_cfd[i].state = 2;
        if (kdri_cur)
            kdri_cur->exp_cfd = fd;
    }
    lx_funlock(&g_cfd_lock);
}

struct vfsmount *kern_mount(struct file_system_type *type)
{
    struct fs_context *fc;
    struct vfsmount *m;
    struct pseudo_fs_context *ctx;
    int rc;
    if (!type || !type->init_fs_context)
        return ERR_PTR(-ENODEV);
    fc = kzalloc(sizeof(*fc), GFP_KERNEL);
    m = kzalloc(sizeof(*m), GFP_KERNEL);
    if (!fc || !m) { kfree(fc); kfree(m); return ERR_PTR(-ENOMEM); }
    rc = type->init_fs_context(fc);
    if (rc) { kfree(fc); kfree(m); return ERR_PTR(rc); }
    ctx = fc->fs_private;
    m->mnt_sb = (struct super_block *)m;      // only ever passed on to alloc_anon_inode, which ignores it
    g_pseudo_mnt = m;
    g_pseudo_dops = ctx ? ctx->dops : NULL;
    kfree(fc);
    return m;
}
void kern_unmount(struct vfsmount *mnt) { (void)mnt; }

struct file *alloc_file_pseudo(struct inode *inode, struct vfsmount *mnt, const char *name,
                               int flags, const struct file_operations *fops)
{
    struct file *f = kzalloc(sizeof(*f), GFP_KERNEL);
    struct dentry *d = kzalloc(sizeof(*d), GFP_KERNEL);
    (void)name;
    if (!f || !d) { kfree(f); kfree(d); return ERR_PTR(-ENOMEM); }
    d->d_inode = inode;
    d->d_op = g_pseudo_dops;
    lx_file_ref_init(f);
    f->f_inode = inode;
    f->f_mapping = inode->i_mapping;
#ifdef KLD_LX618
    f->__f_path.mnt = mnt;   // f_path is read-only outside the vfs
    f->__f_path.dentry = d;
#else
    f->f_path.mnt = mnt;
    f->f_path.dentry = d;
#endif
    f->f_op = fops;
    f->f_flags = flags;
    f->f_mode = FMODE_READ | FMODE_WRITE;
    mutex_init(&f->f_pos_lock);
    return f;
}

// an anonymous inode file: what i915's gem mmap (mmap_singleton) and the
// eventfd/prime paths ask for. the container has no anon_inode_mnt, so the
// pseudo mount the dma-buf init made stands in; the inode comes from the drm
// shim's alloc_anon_inode(), and kdri_pseudo_free() releases both when the
// last reference goes.
static const struct file_operations *g_sync_fops;
struct file *anon_inode_getfile(const char *name, const struct file_operations *fops,
                                void *priv, int flags)
{
    struct inode *inode;
    struct file *file;
    if (!g_pseudo_mnt || !fops)
        return ERR_PTR(-ENFILE);
    inode = alloc_anon_inode(NULL);
    if (IS_ERR(inode))
        return ERR_CAST(inode);
    inode->i_mode = S_IFREG | 0600;
    file = alloc_file_pseudo(inode, g_pseudo_mnt, name ? name : "anon_inode",
                             flags, fops);
    if (IS_ERR(file)) {
        kfree(inode);
        return file;
    }
    if (name && !strcmp(name, "sync_file"))
        g_sync_fops = fops;          // how a sync_file is told from the other files below
    file->f_mapping = inode->i_mapping;
    file->private_data = priv;
    return file;
}

// last reference of a pseudo file (called from fput in lx_drm_mm.c): release, dentry release, free
static void kdri_pseudo_free(struct file *f)
{
    struct dentry *d = f->f_path.dentry;
    struct inode *inode = f->f_inode;
    if (!g_pseudo_mnt || f->f_path.mnt != g_pseudo_mnt)
        return;
    if (f->f_op && f->f_op->release)
        f->f_op->release(inode, f);
    if (d && d->d_op && d->d_op->d_release)
        d->d_op->d_release(d);
    kfree(d);
    kfree(inode);
    kfree(f);
}

static struct file *kdri_fget(unsigned int fd)
{
    struct file *f = NULL;
    unsigned int i, cfd;
    if (!kdri_cur)
        return NULL;
    cfd = kdri_cur->aux_cfd;
    if (!(cfd && fd == kdri_cur->aux_fd)) {
        // not the fd the kernel staged for this request: it came in as an ioctl
        // ARGUMENT (IN_FENCE_FD in an atomic property value), so ask the kernel
        // which of our fds the CALLER's fd names. <=0 is "no such object".
        long r = lx_broker_call(LX_KLD_OP_DRI_FD_RESOLVE, kdri_cur->req_id, fd, 0, 0);
        if (r <= 0)
            return NULL;
        cfd = (unsigned int)r;
    }
    i = cfd - LXDRI_CFD_BASE;
    lx_flock(&g_cfd_lock);
    if (i < KDRI_NCFD && g_cfd[i].state == 2) {
        f = g_cfd[i].file;
        lx_file_ref_inc(f);
    }
    lx_funlock(&g_cfd_lock);
    return f;
}

// the kernel's last fd for this dma-buf is gone: drop our file (and with it the exporter) and the gem pin
static void cfd_release(unsigned int cfd)
{
    unsigned int i = cfd - LXDRI_CFD_BASE;
    struct file *f = NULL;
    struct drm_gem_object *pin = NULL;
    lx_flock(&g_cfd_lock);
    if (i < KDRI_NCFD && g_cfd[i].state == 2) {
        f = g_cfd[i].file; pin = g_cfd[i].pinned;
        g_cfd[i].file = NULL; g_cfd[i].pinned = NULL; g_cfd[i].state = 0;
    }
    lx_funlock(&g_cfd_lock);
    // the file may hold the last reference to the object: unpin while it still exists
    if (pin)
        drm_gem_unpin(pin);
    if (f)
        fput(f);
}

// the pages of an exported gem object as {object, first page, count} runs of the kernel's object frames
static long cfd_export_segs(unsigned int cfd, struct lxdri_slot *s)
{
    unsigned int i = cfd - LXDRI_CFD_BASE;
    struct file *f;
    struct dma_buf *db;
    struct drm_gem_object *obj;
    struct sg_table *sgt = NULL;
    struct scatterlist *sg;
    struct page **pages = NULL;
    unsigned int n = 0, k;
    long ret;
    if (i >= KDRI_NCFD || g_cfd[i].state != 2)
        return -EBADF;
    f = g_cfd[i].file;
    db = f->private_data;
    // any exporter whose release treats priv as a gem object, not just the
    // generic gem ops: i915 exports with its own ops (i915_dmabuf_ops) and the
    // same priv contract.
    if (!db || !db->ops || db->ops->release != drm_gem_dmabuf_release)
        return -EOPNOTSUPP;
    obj = db->priv;
    if (!obj)
        return -EOPNOTSUPP;
    ret = drm_gem_pin(obj);
    if (ret)
        return ret;
    if (obj->funcs && obj->funcs->get_sg_table) {
        sgt = obj->funcs->get_sg_table(obj);
        if (IS_ERR(sgt)) {
            drm_gem_unpin(obj);
            return PTR_ERR(sgt);
        }
        for_each_sgtable_sg(sgt, sg, k) {
            unsigned int oid, idx, np = sg->length >> PAGE_SHIFT;
            if (!np || lx_pgobj_lookup((unsigned long)page_address(sg_page(sg)), &oid, &idx)) { ret = -EINVAL; goto fail; }
            if (n && s->seg[n - 1].obj == oid && s->seg[n - 1].first + s->seg[n - 1].npages == idx) {
                s->seg[n - 1].npages += np;
            } else {
                if (n >= LXDRI_MAX_SEG) { ret = -EOVERFLOW; goto fail; }
                s->seg[n].obj = oid; s->seg[n].first = idx; s->seg[n].npages = np; s->seg[n].flags = 0;
                n++;
            }
        }
    } else if (obj->funcs && !obj->funcs->mmap && !obj->funcs->vm_ops && obj->filp) {
        // i915 sets no get_sg_table on its gem objects; its shmem backing is
        // read through the object's own page array. only for an object the
        // driver does not map itself (no funcs->mmap/vm_ops: a ttm object's
        // filp folios are a dummy backing, not what its mmap shows, so those
        // stay refused as before).
        unsigned long np, pg;
        pages = drm_gem_get_pages(obj);
        if (IS_ERR(pages)) {
            drm_gem_unpin(obj);
            return PTR_ERR(pages);
        }
        for (pg = 0, np = obj->size >> PAGE_SHIFT; pg < np; pg++) {
            unsigned int oid, idx;
            if (lx_pgobj_lookup((unsigned long)page_address(pages[pg]), &oid, &idx)) { ret = -EINVAL; goto fail; }
            if (n && s->seg[n - 1].obj == oid && s->seg[n - 1].first + s->seg[n - 1].npages == idx) {
                s->seg[n - 1].npages++;
            } else {
                if (n >= LXDRI_MAX_SEG) { ret = -EOVERFLOW; goto fail; }
                s->seg[n].obj = oid; s->seg[n].first = idx; s->seg[n].npages = 1; s->seg[n].flags = 0;
                n++;
            }
        }
    } else {
        // there is no sg table, and the object is not plainly shmem-backed (a bochs/ttm vram
        // object that the driver maps itself). There is nothing to export here.
        drm_gem_unpin(obj);
        return -EOPNOTSUPP;
    }
    if (sgt) { sg_free_table(sgt); kfree(sgt); }
    if (pages) drm_gem_put_pages(obj, pages, true, false);
    s->nseg = n;
    g_cfd[i].pinned = obj;
    return 0;
fail:
    if (sgt) { sg_free_table(sgt); kfree(sgt); }
    if (pages) drm_gem_put_pages(obj, pages, true, false);
    drm_gem_unpin(obj);
    return ret;
}

// the file behind a container fd, with a reference
static struct file *cfd_get(unsigned int cfd)
{
    unsigned int i = cfd - LXDRI_CFD_BASE;
    struct file *f = NULL;
    lx_flock(&g_cfd_lock);
    if (i < KDRI_NCFD && g_cfd[i].state == 2) {
        f = g_cfd[i].file;
        get_file(f);
    }
    lx_funlock(&g_cfd_lock);
    return f;
}

static long do_fd(struct lxdri_slot *s)
{
    struct file *f = cfd_get(s->file_id);
    long ret;
    if (!f)
        return -EBADF;
    if (s->kind == LXDRI_K_FDOP)
        ret = kdri_fd_op(f, f->f_op == g_sync_fops, s->file_id, s->cmd, (unsigned long)s->arg, (unsigned long)s->mm_offset,
                         s->mm_prot, s->mm_flags);
    else
        ret = f->f_op && f->f_op->unlocked_ioctl ? f->f_op->unlocked_ioctl(f, s->cmd, (unsigned long)s->arg) : -ENOTTY;
    fput(f);
    return ret;
}

// drm events
// a drm file with events pending (page flip, vblank) is readable. the pending flag lives in the shared file page
// (what poll() reads without asking us); the 0 to 1 edge also tells the kernel so a blocked read or poll wakes.
// events queued from a completion thread are noticed on the next scan, at most one worker pass later.
static void ev_scan(void)
{
    for (unsigned int i = 0; i < LXDRI_FILES; i++) {
        struct lxdri_file *kf = (struct lxdri_file *)(g_ring + LXDRI_FILES_OFF) + i;
        unsigned int pending = 0, gen = g_files[i].gen;
        struct kdri_file *f = file_get((gen << 8) | i);     // a reference: a concurrent close must not free the file under us
        if (f) {
            if (f->filp && f->filp->private_data) {
                struct drm_file *df = f->filp->private_data;
                pending = !list_empty(&df->event_list);
            }
            file_put(f);
        }
        if (pending != kf->ev_bytes) {
            kf->ev_bytes = pending;
            if (pending)
                lx_broker_call(LX_KLD_OP_DRI_EVENT, (gen << 8) | i, 0, 0, 0);
        }
    }
}

// serving

static void serve(unsigned int i)
{
    struct lxdri_slot *s = slot_at(i);
    struct kdri_req req;
    long res;
    req.slot = s;
    req.bounce = g_ring + LXDRI_BOUNCE_OFF(i);
    req.req_id = s->req_id;
    req.euid = s->euid;
    req.aux_cfd = s->aux_cfd; req.aux_fd = s->aux_fd; req.exp_cfd = 0;
    kdri_cur = &req;
    lx_signal_clear_current();
    switch (s->kind) {
    case LXDRI_K_OPEN:
        res = do_open(s);
        break;
    case LXDRI_K_IOCTL:
        res = do_ioctl(s);
        break;
    case LXDRI_K_FDIOCTL:
    case LXDRI_K_FDOP:
        res = do_fd(s);
        break;
    case LXDRI_K_READ: {      // the kernel saw a pending event: this read cannot block
        struct kdri_file *f = file_get(s->file_id);
        loff_t pos = 0;
        if (!f || !f->filp->f_op->read) { res = f ? -EINVAL : -ENODEV; if (f) file_put(f); break; }
        unsigned int saved = f->filp->f_flags;
        f->filp->f_flags |= O_NONBLOCK;
        res = f->filp->f_op->read(f->filp, (char __user *)(unsigned long)s->arg, (size_t)s->mm_len, &pos);
        f->filp->f_flags = saved;
        file_put(f);
        break;
    }
    case LXDRI_K_MMAP: {
        struct kdri_file *f = file_get(s->file_id);
        if (!f) { res = -ENODEV; break; }
        s->nseg = 0;
        res = kdri_mmap_request(f, s);
        file_put(f);
        break;
    }
    default:
        res = -EINVAL;
    }
    kdri_cur = NULL;
    ev_scan();                // an ioctl (page flip) or a read changes what is pending
    lx_broker_call(LX_KLD_OP_DRI_REPLY, req.req_id, (unsigned long)res, 0, 0);
}

static void keep_one_free(void);
static unsigned int g_nbusy;
static unsigned long long g_since[LXDRI_SLOTS];     // when a worker took the slot, 0 = free or already told

// a request nobody answers looks like a frozen program: name it once in the log.
static void tell_stuck(void)
{
    static int told;
    if (__atomic_load_n(&told, __ATOMIC_RELAXED) >= 20)
        return;
    unsigned long long now = lx_os_now_ns();
    for (unsigned int i = 0; i < LXDRI_SLOTS; i++) {
        unsigned long long t = __atomic_load_n(&g_since[i], __ATOMIC_ACQUIRE);
        if (!t || now < t + 8000000000ull ||
            !__atomic_compare_exchange_n(&g_since[i], &t, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        __atomic_add_fetch(&told, 1, __ATOMIC_RELAXED);
        pr_warn("[kdrm-uapi] request held for 8 s: kind %u cmd 0x%x file %u\n",
               slot_at(i)->kind, (unsigned int)slot_at(i)->cmd, slot_at(i)->file_id);
    }
}
static int claim_and_serve(void)
{
    int did = 0;
    for (unsigned int i = 0; i < LXDRI_SLOTS; i++) {
        struct lxdri_slot *s = slot_at(i);
        unsigned int q = LXDRI_S_QUEUED;
        if (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != LXDRI_S_QUEUED)
            continue;
        if (!__atomic_compare_exchange_n(&s->state, &q, LXDRI_S_SERVING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        __atomic_add_fetch(&g_nbusy, 1, __ATOMIC_ACQ_REL);
        keep_one_free();
        __atomic_store_n(&g_since[i], lx_os_now_ns(), __ATOMIC_RELEASE);
        serve(i);
        __atomic_store_n(&g_since[i], 0, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&g_nbusy, 1, __ATOMIC_ACQ_REL);
        did = 1;
    }
    return did;
}

static void worker(void *arg);
static unsigned int g_nworkers;

// a wait ioctl (fence, syncobj, busy buffer) may hold its worker for as long as the caller likes. with a
// fixed pool a few waiting clients would stop everybody else's requests, also the one that would end the
// wait: so keep one worker free.
static void keep_one_free(void)
{
    unsigned int n = __atomic_load_n(&g_nworkers, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_nbusy, __ATOMIC_ACQUIRE) < n || n >= LXDRI_SLOTS)
        return;
    if (__atomic_compare_exchange_n(&g_nworkers, &n, n + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        lx_os_thread_create(worker, NULL);
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned int seen = __atomic_load_n(&g_hdr->doorbell, __ATOMIC_ACQUIRE);
        int did = drain_closes();
        did |= claim_and_serve();
        ev_scan();
        tell_stuck();
        if (!did)
            lx_os_futex_wait(&g_hdr->doorbell, seen, g_cq_pending ? 10000000ll : 200000000ll);
    }
}

static void test_thread(void *arg)
{
    unsigned int t = (unsigned int)(unsigned long)arg;
    lx_os_sleep_ns(1000000000ull);
    if (kdri_app_driver)
        kdri_app_driver(t);
}

int kdrm_uapi_start(struct drm_device *dev)
{
    unsigned long minors = 0;
    void *va;
    long rc;
    if (!dev || g_hdr)
        return -EINVAL;
    if (dev->primary)
        minors |= 1;
    if (dev->render)
        minors |= 2;
    if (!minors)
        return -ENODEV;
    va = lx_os_reserve(LXDRI_RING_PAGES * 4096ul);
    if (!va)
        return -ENOMEM;
    rc = lx_broker_call(LX_KLD_OP_DRI_ATTACH, (unsigned long)va, LXDRI_RING_PAGES, minors, 0);
    if (rc < 0) {
        lx_os_unreserve(va, LXDRI_RING_PAGES * 4096ul);
        return (int)rc;     // kurono.kld.dri is off: the kernel refuses quietly
    }
    g_dev = dev;
    g_ring = va;
    g_hdr = (struct lxdri_hdr *)va;
    lx_uaccess_hook = kdri_ua;
    lx_fget_hook = kdri_fget;
    kdri_pseudo_free_hook = kdri_pseudo_free;
    if (dma_buf_init())       /* mounts the dma-buf pseudo fs (kern_mount above) the exporter needs */
        lx_log("[kdrm-uapi] dma_buf_init failed: prime export unavailable\n");
    lx_pgobj_enable();        /* gem memory becomes kernel-owned object frames */
    g_nworkers = KDRI_WORKERS;
    for (int i = 0; i < KDRI_WORKERS; i++)
        lx_os_thread_create(worker, NULL);
    lx_log("[kdrm-uapi] /dev/dri attached, workers started\n");
    if (g_hdr->test == 8)
        g_slow_ms = 300;
    if (g_hdr->test)
        lx_os_thread_create(test_thread, (void *)(unsigned long)g_hdr->test);
    return 0;
}

// end of file.
