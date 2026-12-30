#pragma once
#include "../kernel/types.h"

// generic block-device registry. This is the seam between the disk users and the drivers. A driver
// registers one entry per attached disk, and everyone else iterates the registry. So adding ahci (or
// usb mass storage, or virtio-blk) makes the gpt scanner work on those disks with no change to it.
// read and write take LBAs and a count, matching what both nvme and ahci speak natively.

constexpr int BLOCKDEV_MAX = 16;

struct BlockDevice {
    bool     present;
    char     name[16];      // stable-ish kernel name: "nvme0n1", "sda"
    char     driver[16];    // "nvme", "ahci"
    char     model[64];
    uint64_t capacity_lba;  // total addressable sectors
    uint32_t sector_size;   // bytes per sector (512 or 4096)
    bool     removable;

    // driver-private handle. ahci stores its port index here; nvme ignores it.
    // passed back to the fn pointers so one driver can back several disks.
    void*    ctx;

    bool (*read)(void* ctx, uint64_t lba, uint32_t count, void* buf);
    bool (*write)(void* ctx, uint64_t lba, uint32_t count, const void* buf);
    bool (*flush)(void* ctx);
};

class BlockDev {
public:
    // wipe the registry. drivers re-register on Rescan.
    static void Init();

    // register one attached disk. returns its index, or -1 if the table is full
    // or the entry is malformed (no read fn / zero sector size). the caller owns
    // the BlockDevice contents; they are copied in.
    static int  Register(const BlockDevice& dev);

    static int  Count();
    static BlockDevice* Get(int idx);

    // find by kernel name ("sda"), or null.
    static BlockDevice* FindByName(const char* name);

    // drop one entry (usb hot-unplug). later entries move down one slot.
    static void Unregister(const char* name);

    // bumped on every register/unregister/init so a caller can tell when the
    // table changed and its cached disk/partition scan is stale.
    static uint32_t Generation();

    // convenience wrappers that bounds-check against capacity before touching
    // the driver - a gpt scanner reading past the end of a disk should get a
    // clean false, not whatever the controller decides to do.
    static bool Read(int idx, uint64_t lba, uint32_t count, void* buf);
    static bool Write(int idx, uint64_t lba, uint32_t count, const void* buf);
    static bool Flush(int idx);

    // byte-granular helpers over a partition. `part_offset` is the partition's
    // byte offset on the disk (start_lba * sector_size); these do the
    // read-modify-write dance for offsets that are not sector aligned, which is
    // what the ext4/fat32 byte callbacks need.
    static bool ReadBytes(int idx, uint64_t byte_off, uint32_t len, void* buf);
    static bool WriteBytes(int idx, uint64_t byte_off, uint32_t len, const void* buf);

    // one line per disk, for `lsblk`-style output.
    static void Describe(int idx, char* out, int max_len);
    // i/o counters for /proc/diskstats, in operations and 512-byte sectors.
    static void GetStats(int idx, uint64_t* reads, uint64_t* sectors_read,
                         uint64_t* writes, uint64_t* sectors_written);

private:
    static BlockDevice s_devs[BLOCKDEV_MAX];
    static int         s_count;
    static uint32_t    s_gen;
};

// end of file.
