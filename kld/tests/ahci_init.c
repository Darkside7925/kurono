// ahci family init order for the shared KLD container entry.
//
// a real kernel runs, in initcall order, libata's ata_init() (subsys_initcall:
// the SATA transport classes and the SCSI transport template exist before any
// controller arrives), sd_mod's module_init, and finally the ahci pci driver's
// module_init, whose probe registers the ata_host and asks libata to probe the
// ports. libata does that probe asynchronously (async_schedule on the "async"
// workqueue), and the SCSI scan runs on its own workqueue, so the disk appears
// after the probe returns. the container has no initcall sections: ata_init is
// BUILTIN_ahci and already ran through lx_corelib_init; the harness runs sd,
// then the ahci driver, then polls and does one real sector read.
//

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/blkdev.h>
#include <linux/blk_types.h>
#include <linux/bio.h>
#include <linux/mm.h>
#include <linux/delay.h>
#include <linux/async.h>
#include <linux/libata.h>
#include <linux/pci.h>
#include <asm/io.h>
#include "ahci.h"

#include "kimpl/lx_kshim.h"

extern void async_init(void);        // kernel/async.c (init/main.c calls it)
extern int kld_init_sd(void);        // drivers/scsi/sd.c
extern int kld_init_ahci(void);      // drivers/ata/ahci.c (module_pci_driver)
extern void lx_result(const char *s);  // userspace half: /tmp/<family>.result

static void ahci_async_selftest(void *data, async_cookie_t cookie)
{
    (void)data; (void)cookie;
    lx_log("[kld-ahci] async self-test ran\n");
}

int kld_family_init(void)
{
    int rc;

    // init/main.c calls async_init() right after the workqueue core is up;
    // without the dedicated "async" workqueue libata's port probe would run on
    // a NULL wq.
    async_init();

    // self-test: libata's port probe is an async item. if this one never logs,
    // the async workqueue is the problem, not libata.
    async_schedule(ahci_async_selftest, NULL);

    rc = kld_init_sd();
    if (rc) {
        lx_log("[kld-ahci] sd init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    // the controller probe registers the host; libata's async port probe then
    // links up, identifies the drive and the SCSI scan below it binds sd.
    rc = kld_init_ahci();
    if (rc) {
        lx_log("[kld-ahci] ahci init rc=");
        lx_log_u((unsigned long)rc);
        lx_log("\n");
        return rc;
    }
    lx_log("[kld-ahci] registered: sd on the scsi bus, ahci pci driver\n");
    return 0;
}

// the boot-test marker: a real sector read
// the probe publishes a gendisk through libata -> SCSI -> sd -> device_add_disk.
// the guest-side proof is one READ submitted through the container's own block
// core to the AHCI queue: bio -> blk_mq -> libata -> AHCI DMA -> the device
// writes the sector into the bio's page -> completion IRQ -> bio_endio. if the
// bytes are the ones the rig's image holds, the controller, the SATA link, the
// SCSI mid layer and the DMA path all worked. the result also goes to
// /tmp/ahci.result so the kernel-side [kldtest] runner prints it.

static volatile int g_bio_done;
static volatile int g_bio_status;

static void ahci_bio_endio(struct bio *bio)
{
    g_bio_status = (int)bio->bi_status;
    g_bio_done = 1;
    bio_put(bio);
}

// sector 0 of the rig image: "KLDBLK01", then every remaining byte i is
// (i * 7 + 3) & 0xFF. the tag and pattern are the shared disk-test image's
// (runvblk.sh/runusbs.sh), so the kernel-side klddisk self-test can verify the
// kld0 bridge over this disk too. check the whole sector, not just the tag.
//
static int ahci_sector_ok(const unsigned char *p)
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

static char g_result[128];

static void ahci_report(const char *verdict)
{
    int n = 0;
    const char *pre = "PASS ";
    if (verdict[0] == 'F') pre = "FAIL ";
    while (*pre && n < (int)sizeof(g_result) - 1) g_result[n++] = *pre++;
    while (*verdict && n < (int)sizeof(g_result) - 1) g_result[n++] = *verdict++;
    g_result[n] = 0;
    lx_result(g_result);
}


void kld_family_after_probe(void)
{
    struct block_device *bdev = NULL;
    struct page *pg = NULL;
    struct bio *bio;
    unsigned char *seen = NULL;
    int i;

    // the port probe and the scsi scan run on workqueues; poll for the disk.
    for (i = 0; i < 6000; i++) {
        bdev = lx_bdev_last();
        if (bdev && bdev->bd_disk && bdev->bd_queue)
            break;
        msleep(10);
    }
    lx_log("[kldtest] ahci ");
    if (!bdev || !bdev->bd_disk || !bdev->bd_queue) {
        lx_log("FAIL (probe registered no disk)\n");
        ahci_report("probe registered no disk");
        return;
    }

    lx_log("disk=");
    lx_log(bdev->bd_disk->disk_name);
    lx_log(" capacity_sectors=");
    lx_log_u((unsigned long)get_capacity(bdev->bd_disk));
    lx_log("\n");

    pg = alloc_page(GFP_KERNEL);
    if (!pg) {
        lx_log("[kldtest] ahci FAIL (no page)\n");
        ahci_report("no page");
        return;
    }
    seen = page_address(pg);

    bio = bio_alloc(bdev, 1, REQ_OP_READ, GFP_KERNEL);
    if (!bio) {
        __free_page(pg);
        lx_log("[kldtest] ahci FAIL (no bio)\n");
        ahci_report("no bio");
        return;
    }
    bio->bi_iter.bi_sector = 0;
    bio->bi_end_io = ahci_bio_endio;
    if (bio_add_page(bio, pg, 512, 0) != 512) {
        bio_put(bio);
        __free_page(pg);
        lx_log("[kldtest] ahci FAIL (bio_add_page)\n");
        ahci_report("bio_add_page");
        return;
    }

    submit_bio(bio);

    // completion runs from the AHCI interrupt/DMA path, so wait for it.
    for (i = 0; i < 500 && !g_bio_done; i++)
        msleep(10);

    lx_log("[kldtest] ahci ");
    if (!g_bio_done) {
        lx_log("FAIL (bio never completed)\n");
        ahci_report("bio never completed");
    } else if (g_bio_status != 0) {
        lx_log("FAIL (bio status=");
        lx_log_u((unsigned long)g_bio_status);
        lx_log(")\n");
        ahci_report("bio failed");
    } else {
        int ok = ahci_sector_ok(seen);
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
        ahci_report(ok ? "sector0 pattern match, 512 bytes through libata"
                       : "sector0 pattern mismatch");
    }

    __free_page(pg);

    // hand the disk to the kernel's kld0 bridge (KLD_OP_DISK_ATTACH), the same
    // way virtio_blk/usb_storage do: every kernel request becomes a bio on this
    // gendisk through the family's own block core. the kernel-side klddisk
    // self-test then reads sector 0 over the bridge.
    lx_disk_attach_from_last();
}

// end
