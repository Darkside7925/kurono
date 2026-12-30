// lx_emul: a shim block_device, not the VFS one. The real bdev_alloc() (block/bdev.c) takes its inode
// from the blockdev_superblock cache, which drags in the whole VFS: fs/inode, fs/super, fs/namei,
// mm/truncate, fs/buffer and security. A block driver needs bd_queue, bd_disk, bd_nr_sectors and a
// request path, not open() or a filesystem.

#include <linux/kernel.h>
#include <linux/blkdev.h>
#include <linux/blk_types.h>
#include <linux/blk-mq.h>
#include <linux/part_stat.h>
#include <linux/backing-dev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/percpu.h>
#include <linux/percpu-refcount.h>
#include <linux/scatterlist.h>
#include <linux/sprintf.h>
#include <linux/stdarg.h>
#include <linux/errno.h>

#include "lx_kshim.h"

// the shim block_device
// bd_mapping is left NULL: the block core never dereferences it on the request
// path (bio_check_ro/bdev_nr_sectors/... read bd_queue, bd_nr_sectors,
// __bd_flags, bd_disk only), and a container has no page cache.
struct block_device *bdev_alloc(struct gendisk *disk, u8 partno)
{
	struct block_device *bdev;

	bdev = kzalloc(sizeof(*bdev), GFP_KERNEL);
	if (!bdev)
		return NULL;

	mutex_init(&bdev->bd_fsfreeze_mutex);
	spin_lock_init(&bdev->bd_size_lock);
	mutex_init(&bdev->bd_holder_lock);
	atomic_set(&bdev->__bd_flags, partno);
	bdev->bd_queue = disk->queue;
	bdev->bd_disk  = disk;

	// blk_account_io_start/done (block/blk.h: blk_do_io_stat) is reached for
	// every non-passthrough request - i.e. every bio - and dereferences
	// per_cpu_ptr(bd_stats). one percpu copy, like every other shim percpu
	// object (pcpu_alloc_noprof zeroes it).
	bdev->bd_stats = alloc_percpu(struct disk_stats);
	if (!bdev->bd_stats) {
		kfree(bdev);
		return NULL;
	}
	return bdev;
}

void bdev_drop(struct block_device *bdev)
{
	free_percpu(bdev->bd_stats);
	kfree(bdev);
}

// block/bdev.c: "the bdev inode is hashed", i.e. device_add_disk() registered
// this disk. a shim bdev has no inode to hash, but GD_ADDED is set by exactly
// that call and cleared by nothing, so it is the same predicate. Before
// device_add_disk (a driver probe, set_capacity_and_notify's "initial
// capacity") this must be false, which is what the test checks.
bool disk_live(struct gendisk *disk)
{
	return test_bit(GD_ADDED, &disk->state);
}

// the one field capacity writes. upstream also mirrors it into the inode's
// i_size (BD_INODE(bdev)); a shim bdev has no inode, and bdev_nr_sectors() is
// what get_capacity() and the request path read.
void bdev_set_nr_sectors(struct block_device *bdev, sector_t sectors)
{
	spin_lock(&bdev->bd_size_lock);
	bdev->bd_nr_sectors = sectors;
	spin_unlock(&bdev->bd_size_lock);
}

// bdev_add publishes the dev_t on the block device, and device_add_disk is the
// one caller. a shim bdev has no inode table, so only bd_dev is kept.
static struct block_device *g_last_bdev;

void bdev_add(struct block_device *bdev, dev_t dev)
{
	bdev->bd_dev = dev;
	g_last_bdev = bdev;
}

struct block_device *lx_bdev_last(void)
{
	return g_last_bdev;
}

// disk_scan_partitions claims the device before the scan and releases it after. a
// container probe is single-threaded, so a busy claim returns -EBUSY.
static DEFINE_MUTEX(lx_bdev_lock);

static bool lx_bd_may_claim(struct block_device *bdev, void *holder,
			    const struct blk_holder_ops *hops)
{
	struct block_device *whole = bdev_whole(bdev);

	if (bdev->bd_holder) {
		if (bdev->bd_holder == holder) {
			if (WARN_ON_ONCE(bdev->bd_holder_ops != hops))
				return false;
			return true;
		}
		return false;
	}
	if (whole != bdev && whole->bd_holder)
		return false;
	return true;
}

int bd_prepare_to_claim(struct block_device *bdev, void *holder,
			const struct blk_holder_ops *hops)
{
	struct block_device *whole = bdev_whole(bdev);
	int ret = 0;

	if (WARN_ON_ONCE(!holder))
		return -EINVAL;
	mutex_lock(&lx_bdev_lock);
	if (!lx_bd_may_claim(bdev, holder, hops))
		ret = -EBUSY;
	else if (whole->bd_claiming)
		ret = -EBUSY;	/* a claim is in progress on another thread */
	else
		whole->bd_claiming = holder;
	mutex_unlock(&lx_bdev_lock);
	return ret;
}

void bd_abort_claiming(struct block_device *bdev, void *holder)
{
	struct block_device *whole = bdev_whole(bdev);

	mutex_lock(&lx_bdev_lock);
	WARN_ON_ONCE(whole->bd_claiming != holder);
	whole->bd_claiming = NULL;
	mutex_unlock(&lx_bdev_lock);
}

// disk_scan_partitions opens the device for its parsers, but a container has none.
// returning -ENXIO makes the caller treat it as no partitions.
struct file *bdev_file_open_by_dev(dev_t dev, blk_mode_t mode, void *holder,
				   const struct blk_holder_ops *hops)
{
	(void)dev; (void)mode; (void)holder; (void)hops;
	return ERR_PTR(-ENXIO);
}

// the real bdi_init sets up writeback and stat machinery that a container never
// reaches. the container object only needs the kref and a zeroed wb.
static void bdi_release_shim(struct kref *ref);

struct backing_dev_info *bdi_alloc(int node_id)
{
	struct backing_dev_info *bdi;

	bdi = kzalloc_node(sizeof(*bdi), GFP_KERNEL, node_id);
	if (!bdi)
		return NULL;

	kref_init(&bdi->refcnt);
	bdi->capabilities = BDI_CAP_WRITEBACK | BDI_CAP_WRITEBACK_ACCT;
	return bdi;
}

// device_add_disk reads disk->bdi->dev for its sysfs link, so this must produce a
// real struct device. only the device, its name and WB_registered matter.
int bdi_register_va(struct backing_dev_info *bdi, const char *fmt, va_list args)
{
	struct device *dev;

	if (bdi->dev)	/* a driver with separate queues already registered */
		return 0;

	vsnprintf(bdi->dev_name, sizeof(bdi->dev_name), fmt, args);
	dev = device_create(NULL, NULL, MKDEV(0, 0), bdi, "%s", bdi->dev_name);
	if (IS_ERR(dev))
		return PTR_ERR(dev);

	bdi->dev = dev;
	set_bit(WB_registered, &bdi->wb.state);
	return 0;
}

int bdi_register(struct backing_dev_info *bdi, const char *fmt, ...)
{
	va_list args;
	int ret;

	va_start(args, fmt);
	ret = bdi_register_va(bdi, fmt, args);
	va_end(args);
	return ret;
}

void bdi_set_owner(struct backing_dev_info *bdi, struct device *owner)
{
	WARN_ON_ONCE(bdi->owner);
	bdi->owner = owner;
	get_device(owner);
}

void bdi_unregister(struct backing_dev_info *bdi)
{
	if (bdi->dev) {
		put_device(bdi->owner);
		bdi->owner = NULL;
		device_unregister(bdi->dev);
		bdi->dev = NULL;
	}
}

void bdi_put(struct backing_dev_info *bdi)
{
	kref_put(&bdi->refcnt, bdi_release_shim);
}

// release_bdi's container body: it would WARN if a bdi were still registered
// and run wb_exit() on the writeback roots. Nothing was ever registered here.
// (kref_put needs a function with the kref's signature, declared above use.)
//
static void bdi_release_shim(struct kref *ref)
{
	kfree(container_of(ref, struct backing_dev_info, refcnt));
}

// RNG entropy state
// drivers/char/random.c allocates a timer_rand_state per disk. A container is
// not an entropy source for the host kernel, and __alloc_disk_node is the only
// caller-on-behalf: leaving disk->random NULL takes upstream's explicit
// "kzalloc said no, we just won't use that entropy source" path.
void rand_initialize_disk(struct gendisk *disk)
{
	(void)disk;
}

// the container has no debugfs, so these are upstream's empty debugfs-off bodies.
// the fields are compiled out on the block family, so nothing here is reachable.
void blk_mq_debugfs_register(struct request_queue *q) { (void)q; }
void blk_mq_debugfs_register_sched(struct request_queue *q) { (void)q; }
void blk_mq_debugfs_register_hctxs(struct request_queue *q) { (void)q; }
void blk_mq_debugfs_unregister_hctxs(struct request_queue *q) { (void)q; }
void blk_mq_debugfs_unregister_sched(struct request_queue *q) { (void)q; }
void blk_mq_debugfs_register_sched_hctx(struct request_queue *q,
				       struct blk_mq_hw_ctx *hctx)
{
	(void)q; (void)hctx;
}
void blk_mq_debugfs_unregister_sched_hctx(struct blk_mq_hw_ctx *hctx)
{
	(void)hctx;
}

// a block request uses its inline first chunk as is and gets bigger chunks from
// the ordinary allocator. a request that fits the inline chunk allocates nothing.
static struct scatterlist *lx_sg_alloc_fn(unsigned int nents, gfp_t gfp)
{
	return kmalloc_array(nents, sizeof(struct scatterlist), gfp);
}

static void lx_sg_free_fn(struct scatterlist *sgl, unsigned int nents)
{
	(void)nents;
	kfree(sgl);
}

int sg_alloc_table_chained(struct sg_table *table, int nents,
			   struct scatterlist *first_chunk,
			   unsigned nents_first_chunk)
{
	int ret;

	if (!nents)
		return -EINVAL;

	if (first_chunk && nents_first_chunk &&
	    nents <= (int)nents_first_chunk) {
		table->nents = table->orig_nents = nents;
		sg_init_table(table->sgl, nents);
		return 0;
	}

	/* the first chunk, if any, is a real entry chained after the allocation */
	if (nents_first_chunk <= 1) {
		first_chunk = NULL;
		nents_first_chunk = 0;
	}

	ret = __sg_alloc_table(table, nents, SG_CHUNK_SIZE, first_chunk,
			       nents_first_chunk, GFP_ATOMIC, lx_sg_alloc_fn);
	if (unlikely(ret))
		sg_free_table_chained(table, nents_first_chunk);
	return ret;
}

void sg_free_table_chained(struct sg_table *table, unsigned nents_first_chunk)
{
	if (table->orig_nents <= nents_first_chunk)
		return;
	if (nents_first_chunk == 1)
		nents_first_chunk = 0;
	__sg_free_table(table, SG_CHUNK_SIZE, nents_first_chunk, lx_sg_free_fn,
			table->orig_nents);
}

// end of file.
