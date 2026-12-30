// Container view of the block layer: no cgroup controller exists. The pinned config has
// CONFIG_BLK_CGROUP=y, so blk-core and genhd call the real blkg_init_queue(), blkg_lookup() and
// bio_associate_blkg() out of block/blk-cgroup.c. That file is the io controller. It needs the cgroup
// core, kernfs and the blkcg policies (io latency, cost, ioprio, throttling, wbt).
#undef CONFIG_BLK_CGROUP
#undef CONFIG_BLK_CGROUP_IOCOST
#undef CONFIG_BLK_CGROUP_IOLATENCY
#undef CONFIG_BLK_CGROUP_IOPRIO
#undef CONFIG_BLK_CGROUP_PUNT_BIO
#undef CONFIG_BLK_CGROUP_FC_APPID
#undef CONFIG_BLK_DEV_THROTTLING
#undef CONFIG_BLK_WBT

// /dev/bsg is a char device on a queue that needs a mounted node and a user, neither of which a
// container has. undefining CONFIG_BLK_DEV_BSG matches an upstream BSG=n build and keeps layout.
#undef CONFIG_BLK_DEV_BSG
#undef CONFIG_BLK_DEV_BSG_COMMON

// end of file.
