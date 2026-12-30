// this file owns the wire format and the container copy must stay byte identical.

#ifndef KLD_LX_DRI_H
#define KLD_LX_DRI_H

#define LXDRI_MAGIC      0x4B445231u   /* "KDR1" */
#define LXDRI_VERSION    2u
#define LXDRI_SLOTS      96u
#define LXDRI_BOUNCE     16384u
#define LXDRI_SLOT_PAGES 5u
#define LXDRI_FILES      256u
#define LXDRI_CLOSEQ     512u
#define LXDRI_MAX_SEG    64u
#define LXDRI_RING_PAGES (1u + LXDRI_SLOTS * LXDRI_SLOT_PAGES + 1u)

/* request kinds */
#define LXDRI_K_OPEN   1u
#define LXDRI_K_IOCTL  2u
#define LXDRI_K_MMAP   3u
#define LXDRI_K_READ   4u
#define LXDRI_K_FDIOCTL 5u  /* file_id = container fd (sync_file, dma-buf), cmd, arg: the file's own ioctl */
#define LXDRI_K_FDOP    6u  /* from the kernel itself, no caller: file_id = container fd, cmd = LXDRI_FDOP_*, arg and mm_offset = operands */
#define LXDRI_FDOP_ARM_READ  1u  /* FD_READY once a sync_file signaled / a dma-buf's writers are done */
#define LXDRI_FDOP_ARM_WRITE 2u  /* ... once a dma-buf's readers are done too */
#define LXDRI_FDOP_CPU_READ  3u  /* arg = x | y << 32, mm_offset = w | h << 32, mm_prot = stride, mm_flags = offset of the picture: reply when the cpu may read those pixels in the pages */

/* shared slot state word */
#define LXDRI_S_FREE    0u
#define LXDRI_S_QUEUED  1u   /* kernel wrote it, no worker has it */
#define LXDRI_S_SERVING 2u   /* a worker claimed it (compare and swap) */
#define LXDRI_S_DONE    3u   /* reply op sent */

/* uaccess direction */
#define LXDRI_UA_FROM_USER 1u
#define LXDRI_UA_TO_USER   2u

struct lxdri_seg {
    unsigned int obj;
    unsigned int first;
    unsigned int npages;
    unsigned int flags;
};

struct lxdri_slot {
    volatile unsigned int state;
    unsigned int kind;
    unsigned int file_id;
    unsigned int cmd;
    unsigned long long arg;
    unsigned int pid, tgid, euid, egid;
    unsigned long long req_id;
    unsigned long long mm_offset;
    unsigned long long mm_len;
    unsigned int mm_prot, mm_flags;
    unsigned int open_flags, open_minor;
    /* dma-buf (prime): import = the registry's container fd for the dma-buf the caller named and the fd number it passed;
     * export = the container fd the upstream code installed (the kernel turns it into a real fd of the caller) */
    unsigned int aux_cfd, aux_fd;
    unsigned int exp_cfd, exp_flags;
    /* caller memory access requested by the container for this request */
    unsigned long long ua_ptr;
    unsigned int ua_len, ua_dir;
    volatile unsigned int ua_ack;   /* kernel bumps after the caller's copy; container futex waits */
    unsigned int ua_pad;
    long long ua_res;               /* bytes NOT copied */
    /* reply, written by the container before the REPLY op */
    long long result;
    unsigned int nseg, reply_flags;
    struct lxdri_seg seg[LXDRI_MAX_SEG];
};

struct lxdri_file {
    volatile unsigned int ev_bytes;
    unsigned int pad[3];
};

struct lxdri_hdr {
    unsigned int magic, version, nslots, nfiles;
    volatile unsigned int doorbell;      /* futex word the workers wait on */
    volatile unsigned int closeq_prod;   /* kernel */
    volatile unsigned int closeq_cons;   /* container */
    unsigned int test;                   /* kernel: rig test id, 0 = none */
    unsigned int minors;                 /* container told the kernel at attach (bit0 card0, bit1 renderD128) */
    unsigned int pad[3];
    unsigned int closeq[LXDRI_CLOSEQ];
};

#define LXDRI_SLOT_OFF(i)   ((1u + (i) * LXDRI_SLOT_PAGES) * 4096u)
#define LXDRI_BOUNCE_OFF(i) (LXDRI_SLOT_OFF(i) + 4096u)
#define LXDRI_FILES_OFF     ((1u + LXDRI_SLOTS * LXDRI_SLOT_PAGES) * 4096u)

/* one physically contiguous run of an object, as the device sees it (iova == physical, see kld_iommu) */
struct lxdri_run {
    uint64_t bus;
    uint32_t pages;
    uint32_t flags;
};

/* closeq entries: a drm file id, or LXDRI_CLOSE_DMABUF | container fd of a dma-buf the kernel has finished with */
#define LXDRI_CLOSE_DMABUF 0x80000000u
#define LXDRI_CFD_BASE     0x4000u    /* container fds of dma-bufs: LXDRI_CFD_BASE + table index (+ instance generation << 12) */

/* broker ops, 0xA0..0xBF are the drm userspace interface's */
#define LX_KLD_OP_DRI_ATTACH  0xA0u   /* a0=ring va, a1=pages, a2=minor mask */
#define LX_KLD_OP_DRI_DETACH  0xA1u
#define LX_KLD_OP_DRI_UACCESS 0xA2u   /* a0=req id, a1=user ptr, a2=len, a3=dir */
#define LX_KLD_OP_DRI_REPLY   0xA3u   /* a0=req id, a1=result */
#define LX_KLD_OP_DRI_OBJ_ALLOC 0xA4u /* a0=va, a1=pages */
#define LX_KLD_OP_DRI_OBJ_FREE  0xA5u /* a0=object id */
#define LX_KLD_OP_DRI_STATUS    0xA6u /* rig: logs the interface counters, returns free pmm frames */

/* rig only (kurono.kld.dri.test): the kernel starts and kills ordinary unprivileged test processes
 * (uid 1000, this same image with --dri-child), because a multithreaded container cannot fork */
#define LX_KLD_OP_DRI_CHILD_SPAWN 0xA7u  /* a0=mode, a1=arg; returns a handle 1..15 */
#define LX_KLD_OP_DRI_CHILD_KILL  0xA8u  /* a0=handle */
#define LX_KLD_OP_DRI_CHILD_STATE 0xA9u  /* a0=handle; returns state | pid<<8 | (rc&0xff)<<40; state 1 running 2 exited */
#define LX_KLD_OP_DRI_CHILD_FREE  0xAAu  /* a0=handle */
#define LX_KLD_OP_DRI_OBJ_RUNS    0xADu  /* a0=object id, a1=first page, a2=container va of struct lxdri_run[], a3=max entries (<=64); returns entries written (bus address per physically contiguous run) */
#define LX_KLD_OP_DRI_OBJ_CACHING 0xAEu  /* a0=object id, a1=LXDRI_CACHE_*; applies to the container mapping now and to later caller mappings */
#define LX_KLD_OP_DRI_PTE_FLAGS   0xAFu  /* rig only: a0=va in the calling address space; returns the pte attribute bits (pwt|pcd) or -1 */
#define LX_KLD_OP_DRI_DMA_COUNT   0xB0u  /* rig only: number of live dma-buf objects in the kernel registry */
#define LX_KLD_OP_DRI_EVENT       0xB1u  /* a0=file id: events became pending on that drm file (wakes readers and pollers) */
/* eventfd bridge (SYNCOBJ_EVENTFD): the container holds a reference on a caller's eventfd and may
 * signal it from any thread, outside a served request. op_fdget = the caller's fd of this request;
 * op_signal = a0=the kernel ctx id; op_put = a0=ctx id (the last reference is dropped) */
#define LX_KLD_OP_DRI_EVFD_FDGET  0xB2u  /* returns a ctx id (>0) or -errno */
#define LX_KLD_OP_DRI_EVFD_SIGNAL 0xB3u  /* a0=ctx id; eventfd_signal (mask 0) */
#define LX_KLD_OP_DRI_EVFD_PUT    0xB4u  /* a0=ctx id; one reference less */
/* fget() inside a served request: an fd that arrives as an ioctl argument (IN_FENCE_FD
 * in an atomic commit) is not staged per request, so the container asks the kernel to
 * resolve it in the REQUEST CALLER's fd table. a0=req id, a1=the caller's fd; returns
 * the container fd of the sync_file/dma-buf it names, or -errno (-EBADF for any other). */
#define LX_KLD_OP_DRI_FD_RESOLVE  0xB5u
/* OUT_FENCE_PTR (the export half of explicit sync). upstream's setup_out_fence()
 * calls get_unused_fd_flags() and put_user()s that number into the caller's
 * memory BEFORE the sync_file exists, so the number must already be a real fd of
 * the caller. RESERVE hands the container the caller's lowest free fd (marked
 * reserved, not yet open); INSTALL binds the container's sync_file (cfd) to it
 * once fd_install() runs; FREE releases a reservation whose ioctl failed. */
#define LX_KLD_OP_DRI_OUT_FENCE_RESERVE 0xB6u /* a0=req id; returns the caller's reserved fd (>0) or -errno */
#define LX_KLD_OP_DRI_OUT_FENCE_INSTALL 0xB7u /* a0=req id, a1=real fd, a2=container fd of the sync_file */
#define LX_KLD_OP_DRI_OUT_FENCE_FREE    0xB8u /* a0=req id, a1=real fd: the ioctl failed, give the number back */
#define LX_KLD_OP_DRI_FD_READY   0xB9u  /* a0=container fd, a1=LXDRI_FDOP_ARM_* that was asked: pollers of the fd wake */
#define LXDRI_CACHE_WB 0u
#define LXDRI_CACHE_WC 1u
#define LXDRI_CACHE_UC 2u
#define LX_KLD_OP_DRI_UA_CHECK    0xACu  /* a0=req id; returns 1 when the caller of that request is gone (a bounded wait in the container asks) */

#ifdef __cplusplus
#define LXDRI_ASSERT(c, m) static_assert(c, m)
#else
#define LXDRI_ASSERT(c, m) _Static_assert(c, m)
#endif
LXDRI_ASSERT(sizeof(struct lxdri_run) == 16, "lxdri_run layout");
LXDRI_ASSERT(sizeof(struct lxdri_slot) == 1168, "lxdri_slot layout");
LXDRI_ASSERT(sizeof(struct lxdri_hdr) == 2096, "lxdri_hdr layout");
LXDRI_ASSERT(sizeof(struct lxdri_file) == 16, "lxdri_file layout");
LXDRI_ASSERT(sizeof(struct lxdri_seg) == 16, "lxdri_seg layout");
LXDRI_ASSERT(sizeof(struct lxdri_slot) <= 4096, "slot header fits its page");

#endif

/* end */
