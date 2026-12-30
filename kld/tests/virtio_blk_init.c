// virtio-blk family init order for the shared KLD container entry.
//
// a real kernel runs, in initcall order, the virtio core's core_initcall (the
// virtio bus must exist before any driver registers on it), then virtio-pci's
// module_init (which registers the pci driver for the modern/legacy
// transports), then virtio_blk's module_init (which allocates the virtblk
// workqueue, registers the blkdev major and the virtio driver). the container
// has no initcall sections, so the harness runs the three module entries in
// that order - exactly as tests/virtio_net_init.c does.

#include <linux/kernel.h>
#include <linux/blkdev.h>
#include <linux/blk_types.h>
#include <linux/bio.h>
#include <linux/mm.h>
#include <linux/delay.h>

#include "kimpl/lx_kshim.h"

extern int kld_init_virtio(void);            // drivers/virtio/virtio.c
extern int kld_init_virtio_pci_common(void);  // drivers/virtio/virtio_pci_common.c
extern int kld_init_virtio_blk(void);         // drivers/block/virtio_blk.c

int kld_family_init(void)
{
    int rc = kld_init_virtio();
    if (rc) {
        lx_log("[kld-virtioblk] virtio bus init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_virtio_pci_common();
    if (rc) {
        lx_log("[kld-virtioblk] virtio-pci init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    rc = kld_init_virtio_blk();
    if (rc) {
        lx_log("[kld-virtioblk] virtio_blk init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    lx_log("[kld-virtioblk] registered: blkdev major + virtio driver\n");
    return 0;
}

// the proof is a real sector read through the container's block core to
// virtio-blk. the bytes must match the signature the disk image holds in sector 0.

static volatile int g_bio_done;
static volatile int g_bio_status;

static void vblk_bio_endio(struct bio *bio)
{
    g_bio_status = (int)bio->bi_status;
    g_bio_done = 1;
    bio_put(bio);
}

// sector 0 of the test image: "KLDBLK01", then every remaining byte i is
// (i * 7 + 3) & 0xFF. check the whole sector, not just the tag, so a partially
// correct transfer (wrong offset, stale page) still fails.
static int vblk_sector_ok(const unsigned char *p)
{
    static const char sig[8] = { 'K', 'L', 'D', 'B', 'L', 'K', '0', '1' };
    int i;

    for (i = 0; i < 8; i++)
        if (p[i] != (unsigned char)sig[i])
            return 0;
    for (i = 8; i < 512; i++)
        if (p[i] != (unsigned char)((i * 7 + 3) & 0xFF))
            return 0;
    return 1;
}

void kld_family_after_probe(void)
{
    struct block_device *bdev = lx_bdev_last();
    struct page *pg = NULL;
    struct bio *bio;
    unsigned char *seen = NULL;
    int i;

    if (!bdev || !bdev->bd_disk || !bdev->bd_queue) {
        lx_log("[kldtest] virtio_blk FAIL (probe registered no disk)\n");
        return;
    }

    lx_log("[kldtest] virtio_blk disk=");
    lx_log(bdev->bd_disk->disk_name);
    lx_log(" capacity_sectors=");
    lx_log_u((unsigned long)get_capacity(bdev->bd_disk));
    lx_log("\n");

    pg = alloc_page(GFP_KERNEL);
    if (!pg) {
        lx_log("[kldtest] virtio_blk FAIL (no page)\n");
        return;
    }
    seen = page_address(pg);

    bio = bio_alloc(bdev, 1, REQ_OP_READ, GFP_KERNEL);
    if (!bio) {
        __free_page(pg);
        lx_log("[kldtest] virtio_blk FAIL (no bio)\n");
        return;
    }
    bio->bi_iter.bi_sector = 0;
    bio->bi_end_io = vblk_bio_endio;
    if (bio_add_page(bio, pg, 512, 0) != 512) {
        bio_put(bio);
        __free_page(pg);
        lx_log("[kldtest] virtio_blk FAIL (bio_add_page)\n");
        return;
    }

    submit_bio(bio);

    // completion runs on the irq thread (the vq used-ring callback), so wait
    // for it instead of assuming it finished inside submit_bio.
    for (i = 0; i < 300 && !g_bio_done; i++)
        msleep(10);

    lx_log("[kldtest] virtio_blk ");
    if (!g_bio_done) {
        lx_log("FAIL (bio never completed)\n");
    } else if (g_bio_status != 0) {
        lx_log("FAIL (bio status=");
        lx_log_u((unsigned long)g_bio_status);
        lx_log(")\n");
    } else {
        int ok = vblk_sector_ok(seen);
        lx_log(ok ? "PASS" : "FAIL");
        lx_log(" (sector0=");
        for (i = 0; i < 8; i++) {
            static const char hex[] = "0123456789abcdef";
            char b[3];
            b[0] = hex[(seen[i] >> 4) & 0xF];
            b[1] = hex[seen[i] & 0xF];
            b[2] = 0;
            lx_log(b);
        }
        lx_log(ok ? " bytes=512 match" : " pattern mismatch");
        lx_log(")\n");
    }

    __free_page(pg);

    // hand the probed disk to the kernel as kld0 (the block class bridge).
    lx_disk_attach_from_last();
}

// end of file.
