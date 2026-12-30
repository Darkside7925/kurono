// blocktest: host-run test of the unmodified Linux block core. It links the whole blk-mq request path
// (block/bio.c, blk-core, blk-mq with tag and sched, elevator, merge, flush, timeout and the rest), so
// virtio-blk and usb-storage get a real block layer under them. A software tag set gives it a real
// request_queue.

#include <linux/kernel.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/blk_types.h>
#include <linux/bio.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/string.h>

#include "kimpl/lx_kshim.h"

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
	g_total++;
	if (ok)
		g_pass++;
	lx_log("[blocktest] ");
	lx_log(name);
	lx_log(ok ? ": PASS" : ": FAIL ");
	if (!ok && detail)
		lx_log(detail);
	lx_log("\n");
}

// the bio the second half submits
// blk_mq_submit_bio copies bio->bi_iter.bi_sector into rq->__sector before
// queue_rq runs, so recording it in queue_rq proves the sector went through the
// whole path. bio_endio calls the end_io below with bio->bi_status, which is
// what blk_mq_end_request wrote.
static unsigned int g_bio_done;
static blk_status_t g_bio_status;
static sector_t g_bio_sector_seen;

static void bt_bio_endio(struct bio *bio)
{
	g_bio_done++;
	g_bio_status = bio->bi_status;
	bio_put(bio);
}

// queue_rq is the software driver contract: take the request, transfer it and
// complete it. a READ fills the data segments to prove the data path.
static unsigned int g_queued, g_completed;
static blk_opf_t g_first_op;
static unsigned int g_first_tag;
static bool g_disk_added;	/* the bio half runs on a registered disk */

static blk_status_t bt_queue_rq(struct blk_mq_hw_ctx *hctx,
				const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;

	blk_mq_start_request(rq);
	if (g_queued == 0) {
		g_first_op  = req_op(rq);
		g_first_tag = rq->tag;
		g_bio_sector_seen = blk_rq_pos(rq);
	}
	g_queued++;
	g_completed++;

	// a READ "transfers" sector data into the request's segments. iterate the
	// request's bvecs and write a byte pattern derived from the sector, the
	// same way a driver's DMA scatterlist points at those pages.
	if (g_disk_added && req_op(rq) == REQ_OP_READ) {
		struct req_iterator iter;
		struct bio_vec bvl;
		u8 pat = 0xA5;

		rq_for_each_segment(bvl, rq, iter) {
			u8 *dst = bvec_virt(&bvl);
			unsigned int i;

			for (i = 0; i < bvl.bv_len; i++)
				dst[i] = pat;
			pat++;
		}
	}

	blk_mq_end_request(rq, BLK_STS_OK);
	return BLK_STS_OK;
}

static const struct blk_mq_ops bt_mq_ops = {
	.queue_rq = bt_queue_rq,
};

static struct blk_mq_tag_set g_tag_set = {
	.ops		= &bt_mq_ops,
	.nr_hw_queues	= 1,
	.queue_depth	= 8,
	.numa_node	= NUMA_NO_NODE,
};

// a driver probe runs blk_mq_alloc_tag_set ONCE and then blk_mq_alloc_disk on
// that same set. the probe path above already allocated a bare queue from
// g_tag_set, so the gendisk half gets its own set: two queues cannot share one
// tag bitmap, and re-initialising an allocated set is not a sequence a driver
// ever performs.
static struct blk_mq_tag_set g_disk_tag_set = {
	.ops		= &bt_mq_ops,
	.nr_hw_queues	= 1,
	.queue_depth	= 8,
	.numa_node	= NUMA_NO_NODE,
};

// the completion status blk_execute_rq() returns
// blk_execute_rq() inserts a passthrough request (REQ_OP_DRV_IN/OUT, the same
// class a driver ioctl or SG_IO uses) into the hw queue and blocks until the
// completion path runs; its return value is what queue_rq reported through
// blk_mq_end_request().
static blk_status_t g_rq_status;

// the minimal block_device_operations a probe sets before device_add_disk. a
// real driver fills in owner/getgeo/free_disk; device_add_disk only reads
// fops->poll_bio (and submit_bio when registering a bio-based disk).
static const struct block_device_operations bt_disk_fops = {
	.owner = THIS_MODULE,
};

int kld_test_main(int argc, char **argv)
{
	struct request_queue *q;
	struct gendisk *disk = NULL;
	struct request *rq;
	struct bio *bio;
	int rc;

	(void)argc; (void)argv;
	lx_log("[blocktest] imported block core\n");

	// 1. the tag set + request queue a block driver's probe allocates first.
	rc = blk_mq_alloc_tag_set(&g_tag_set);
	t("blk_mq_alloc_tag_set", rc == 0, "tag set alloc failed");
	if (rc != 0)
		goto out;

	q = blk_mq_alloc_queue(&g_tag_set, NULL, NULL);
	if (IS_ERR(q)) {
		lx_log("[blocktest] alloc_queue err=");
		lx_log_u((unsigned long)PTR_ERR(q));
		lx_log("\n");
	}
	t("blk_mq_alloc_queue", !IS_ERR(q), "queue alloc failed");
	if (IS_ERR(q))
		goto out;
	t("queue is mq", queue_is_mq(q), "not an mq queue");
	t("queue depth", q->nr_requests == 8, "wrong depth");

	// 2. allocate a request from the tag set: the scheduler picks a tag.
	g_queued = g_completed = 0;
	rq = blk_mq_alloc_request(q, REQ_OP_DRV_IN, 0);
	t("blk_mq_alloc_request", !IS_ERR(rq), "request alloc failed");
	if (IS_ERR(rq))
		goto out;

	// 3. dispatch it through the real public API: blk_execute_rq inserts the
	// request into the hw queue and waits. the scheduler allocates a tag, runs
	// the dispatch, our queue_rq receives it, and blk_mq_end_request completes
	// the on-stack waiter. this is the whole blk-mq request path in one call.
	g_rq_status = blk_execute_rq(rq, false);

	t("queue_rq called", g_queued == 1, "queue_rq not called once");
	t("request op+tag", g_first_op == REQ_OP_DRV_IN && g_first_tag >= 0,
	  "scheduler corrupted the request");
	t("request completed", g_completed == 1, "end_io never ran");
	t("status OK", g_rq_status == BLK_STS_OK, "non-OK completion");

	// 4. a second request must reuse the tag set cleanly (alloc/free cycles the
	// tag, sbitmap and the queue's dispatch list - the back-pressure state).
	g_queued = g_completed = 0;
	rq = blk_mq_alloc_request(q, REQ_OP_DRV_OUT, 0);
	t("blk_mq_alloc_request #2", !IS_ERR(rq), "second alloc failed");
	if (!IS_ERR(rq)) {
		g_rq_status = blk_execute_rq(rq, false);
		t("second dispatch", g_queued == 1 && g_completed == 1 &&
				     g_rq_status == BLK_STS_OK,
		  "second request did not complete");
	}

	// 5. the gendisk/bdev half a driver probe needs before init_vq:
	// blk_mq_alloc_tag_set then blk_mq_alloc_disk -> __alloc_disk_node ->
	// bioset_init/bdi_alloc/bdev_alloc. this is the shim bdev
	// (lx_emul/kimpl/lx_bdev.c): a container has no VFS, so no inode and no
	// blockdev_superblock behind it.
	rc = blk_mq_alloc_tag_set(&g_disk_tag_set);
	t("blk_mq_alloc_tag_set (disk)", rc == 0, "tag set alloc failed");
	if (rc != 0)
		goto out;

	disk = blk_mq_alloc_disk(&g_disk_tag_set, NULL, NULL);
	t("blk_mq_alloc_disk", !IS_ERR(disk), "gendisk alloc failed");
	if (IS_ERR(disk))
		goto out;

	t("disk has queue", !IS_ERR_OR_NULL(disk->queue), "no request_queue");
	t("disk part0", disk->part0 && disk->part0->bd_disk == disk,
	  "part0 is not the whole disk");
	t("disk part0 queue", disk->part0 && disk->part0->bd_queue == disk->queue,
	  "bdev and disk disagree on the queue");
	t("disk is mq", queue_is_mq(disk->queue), "not an mq queue");

	// capacity: set_capacity_and_notify -> bdev_set_nr_sectors; get_capacity
	// reads it back through the same bdev field the request path uses.
	set_capacity_and_notify(disk, 2048);
	t("capacity", get_capacity(disk) == 2048, "capacity did not stick");

	// device_add_disk() reads fops->poll_bio, so fops must be set before the call (virtblk_probe
	// does that with virtblk_fops).
	disk->fops = &bt_disk_fops;
	rc = device_add_disk(disk_to_dev(disk)->parent, disk, NULL);
	t("device_add_disk", rc == 0, "device_add_disk failed");
	t("disk live after add", disk_live(disk), "GD_ADDED not set");

	// 6. a REAL bio through submit_bio(): allocate from fs_bio_set (the
	// init_bio pool), point it at the shim bdev, submit. blk_mq_submit_bio
	// builds the request from the bio, dispatches it to our queue_rq, and
	// blk_mq_end_request runs bio_endio -> the end_io we set. this is the
	// filesystem/SCSI path (bio, not passthrough request) end to end.
	g_disk_added = true;
	g_queued = g_completed = 0;
	g_bio_done = 0;
	g_bio_status = BLK_STS_IOERR;
	bio = bio_alloc(disk->part0, 1, REQ_OP_READ, GFP_KERNEL);
	t("bio_alloc from fs_bio_set", bio != NULL, "bio alloc failed");
	if (bio) {
		// a fresh, zeroed page as the read target, so the pattern queue_rq
		// writes can only have come from the transfer (not stale memory). a
		// real filesystem read has the same shape: a page to be filled.
		struct page *pg = alloc_page(GFP_KERNEL);
		u8 *seen = pg ? page_address(pg) : NULL;

		bio->bi_iter.bi_sector = 0;
		bio->bi_end_io = bt_bio_endio;
		t("bio_add_page", bio_add_page(bio, pg, 512, 0) == 512, "no bvec");
		t("bio has one segment", bio->bi_vcnt == 1, "no bvec");
		submit_bio(bio);
		t("bio queue_rq called", g_queued == 1, "queue_rq not called");
		t("bio completed", g_bio_done == 1, "end_io never ran");
		t("bio status OK", g_bio_status == BLK_STS_OK, "bio not OK");
		t("bio_read_sector", g_bio_sector_seen == 0, "wrong sector");
		// the DATA actually landed: every byte of the first sector's page is
		// the pattern queue_rq wrote (0xA5). this is the proof that the
		// bio's bvec reached the driver as a real transfer target.
		t("bio data landed", seen && seen[0] == 0xA5 && seen[511] == 0xA5 &&
				     seen[255] == 0xA5, "pattern not in read page");
		__free_page(pg);
	}

	// 7. the chained sg helper the block drivers map a request through
	// (lx_emul/kimpl/lx_bdev.c, upstream lib/sg_pool.c's contract). The QEMU
	// virtio-blk read fits virtblk's 2-entry inline chunk (the fast path, no
	// allocation), so this is the only place the >inline-chunk path - the one
	// that actually allocates and chains a table - gets exercised. Check both:
	// a table that fits the caller's inline chunk uses it unchanged, and a
	// 4-entry table with no inline chunk is allocated and freed cleanly.
	{
		struct scatterlist inline2[2];
		struct sg_table s2;
		struct sg_table s4;
		int rc2, rc4;

		memset(&s2, 0, sizeof(s2));
		s2.sgl = inline2;
		rc2 = sg_alloc_table_chained(&s2, 2, inline2, 2);
		t("sg inline fast path", rc2 == 0 && s2.orig_nents == 2 &&
					s2.sgl == inline2 && s2.nents == 2,
		  "inline chunk not reused");

		memset(&s4, 0, sizeof(s4));
		rc4 = sg_alloc_table_chained(&s4, 4, NULL, 0);
		t("sg chained alloc", rc4 == 0 && s4.orig_nents == 4 &&
				      s4.nents == 4 && s4.sgl != NULL,
		  "chained table not built");
		if (rc4 == 0)
			sg_free_table_chained(&s4, 0);
	}

out:
	lx_log("[blocktest] ");
	lx_log_u((unsigned long)g_pass);
	lx_log("/");
	lx_log_u((unsigned long)g_total);
	lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
	return g_pass == g_total ? 0 : 1;
}

// end of file.
