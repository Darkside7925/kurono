// lx_emul: the container half of the KLD block class (kernel-context TU).
//
// A family whose driver probed a gendisk can hand that disk to the kernel:
// lx_disk_attach_from_last() maps a broker-owned request ring + 64 KiB data
// window (KLD_OP_DISK_ATTACH; src/kernel/kld_disk.cpp is the other half), then
// spawns a task that serves it. Every request the kernel posts becomes a real
// bio on the shim block_device (lx_bdev_last), so it runs through the same
// block core and the same unmodified driver as the driver's own I/O.
//
// The data window is broker-mapped user memory, which the block core must not
// DMA from directly, so each transfer bounces through alloc_pages() pages: a
// write copies window -> pages before the bio, a read copies pages -> window
// after submit_bio_wait() returns. One request in flight, matching the ring.
//

#include <linux/kernel.h>
#include <linux/blkdev.h>
#include <linux/blk_types.h>
#include <linux/bio.h>
#include <linux/mm.h>
#include <linux/delay.h>
#include <linux/errno.h>

#include "lx_kshim.h"
#include "lx_broker.h"

static struct block_device *g_bdev;
static struct lx_disk_ring *g_ring;
static unsigned char *g_data;

static void lx_disk_copy(void *dst, const void *src, unsigned long n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    for (unsigned long i = 0; i < n; i++)
        d[i] = s[i];
}

static int lx_disk_serve_one(unsigned int seq)
{
    struct lx_disk_ring *h = g_ring;
    unsigned int op = h->req_op;
    unsigned int count = h->req_count;
    unsigned int bytes = h->req_bytes;
    unsigned long long lba = h->req_lba;
    struct page *pgs[LX_DISK_DATA_PAGES];
    unsigned int npages = 0, i;
    int status = 0;

    if (op == 2) {          /* flush: no payload */
        /* it was answered "done" and never sent: fsync said the data was safe while the disk
         * still had it in its cache. an empty write with the flush flag is what linux sends,
         * the block core drops it for a disk without a cache. */
        struct bio *fb = bio_alloc(g_bdev, 0, REQ_OP_WRITE | REQ_PREFLUSH, GFP_KERNEL);
        status = fb ? submit_bio_wait(fb) : -ENOMEM;
        if (fb)
            bio_put(fb);
        goto done;
    }

    if (bytes == 0 || bytes > LX_DISK_DATA_PAGES * 4096u) {
        status = -EINVAL;
        goto done;
    }
    npages = (bytes + 4095u) / 4096u;

    for (i = 0; i < npages; i++)
        pgs[i] = NULL;          /* the loop at the end looks at all of them */
    for (i = 0; i < npages; i++) {
        pgs[i] = alloc_page(GFP_KERNEL);
        if (!pgs[i]) {
            status = -ENOMEM;
            break;
        }
    }
    if (status)
        goto free_pages;

    if (op == 1) {
        /* a write: the window already holds the payload (posted by the kernel) */
        for (i = 0; i < npages; i++) {
            unsigned int off = i * 4096u;
            unsigned int n = bytes - off > 4096u ? 4096u : bytes - off;
            lx_disk_copy(page_address(pgs[i]), g_data + off, n);
        }
    }

    {
        struct bio *bio = bio_alloc(g_bdev, (unsigned short)npages,
                                    op == 1 ? REQ_OP_WRITE : REQ_OP_READ,
                                    GFP_KERNEL);
        if (!bio) {
            status = -ENOMEM;
            goto free_pages;
        }
        bio->bi_iter.bi_sector = lba;
        for (i = 0; i < npages; i++) {
            unsigned int off = i * 4096u;
            unsigned int n = bytes - off > 4096u ? 4096u : bytes - off;
            if (bio_add_page(bio, pgs[i], n, 0) != n) {
                status = -EIO;
                break;
            }
        }
        if (!status)
            status = submit_bio_wait(bio);
        bio_put(bio);
    }

    if (!status && op == 0) {
        /* a read: hand the driver's bytes back to the kernel's window */
        for (i = 0; i < npages; i++) {
            unsigned int off = i * 4096u;
            unsigned int n = bytes - off > 4096u ? 4096u : bytes - off;
            lx_disk_copy(g_data + off, page_address(pgs[i]), n);
        }
    }

free_pages:
    for (i = 0; i < npages; i++)
        if (pgs[i])
            __free_page(pgs[i]);
done:
    h->status = status;
    __atomic_store_n(&h->done_seq, seq, __ATOMIC_RELEASE);
    (void)count;
    return status;
}

static int lx_disk_thread(void *arg)
{
    unsigned int served = 0;
    (void)arg;
    for (;;) {
        unsigned int seq;
        if (!g_ring) {
            msleep(50);
            continue;
        }
        seq = g_ring->req_seq;
        if (seq == served) {
            /* the kernel's xfer() polls at 1 ms; match that so a boot test does
             * not pay a scheduler quantum per request. */
            msleep(1);
            continue;
        }
        lx_disk_serve_one(seq);
        served = seq;
    }
    return 0;
}

void lx_disk_attach_from_last(void)
{
    struct block_device *bdev = lx_bdev_last();
    unsigned long long cap;
    void *va;
    long r;

    if (g_ring)
        return;
    if (!bdev || !bdev->bd_disk) {
        lx_log("[lx_disk] no probed gendisk to attach\n");
        return;
    }
    cap = get_capacity(bdev->bd_disk);
    va = lx_os_reserve((unsigned long)LX_DISK_PAGES * 4096ul);
    if (!va) {
        lx_log("[lx_disk] no address space for the ring\n");
        return;
    }

    r = lx_broker_call(LX_KLD_OP_DISK_ATTACH, (unsigned long)va,
                       (unsigned long)cap, 512, 0);
    if (r < 0) {
        lx_log("[lx_disk] broker DISK_ATTACH failed\n");
        return;
    }

    g_bdev = bdev;
    g_ring = (struct lx_disk_ring *)va;
    g_data = (unsigned char *)va + 4096;
    if (g_ring->magic != LX_DISK_MAGIC)
        lx_log("[lx_disk] WARNING: ring magic mismatch\n");

    lx_task_spawn("kld-disk", lx_disk_thread, NULL);
    lx_log("[lx_disk] ");
    lx_log(bdev->bd_disk->disk_name);
    lx_log(" attached to the kernel as kld0\n");
}

// end of file.
