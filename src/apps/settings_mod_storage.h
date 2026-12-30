#pragma once
//  kurono os - storage numbers shared by Settings > Storage, the settings service's
//  info table and the Store's free-space meters. one adapter, so the switch from the
//  legacy single ext4 volume to the ext4 data volume is one function.
#include "../kernel/types.h"

struct StorageGuestDisk {
    char     name[32];
    uint64_t bytes;
    bool     partition;   // its own GPT partition (KURONO-LINUX) or an image in KURONO
};

// true when the ext4 data volume is serving the persistent tree; total/free in bytes,
// journal = journal on for the volume, ro = read-only / journal aborted.
bool storage_info_data(uint64_t* total, uint64_t* free, bool* journal, bool* ro);

// the files are in KURONO.KFS and could move to an ext4 data partition: its size, what is stored
// now. storage_move_start asks an administrator, records it and restarts.
bool storage_move_offer(uint64_t* bytes, uint64_t* need);
bool storage_move_start();

// the partition with the files can grow into the start partition: how big, 0 = no. mb 0 = automatic.
// storage_grow_start asks an administrator, records it and restarts.
uint64_t storage_grow_offer(uint64_t* now);
bool storage_grow_start(uint32_t mb);

// where the files are kept when there is no data volume (PersistStore::Where). can: the store
// is missing and could be made with so many bytes; storage_store_make asks an administrator
// and makes it.
bool storage_store(uint64_t* used, uint64_t* total, uint32_t* ago_s, char* why, int cap, uint64_t* can);
bool storage_store_make();

// the KURONO FAT32 boot partition: true when the partition range is known.
bool storage_info_boot(uint64_t* total, uint64_t* free);

// the Linux guest disks (image file in KURONO or its own partition). returns the count.
int  storage_info_guest_disks(StorageGuestDisk* out, int max);

// end
