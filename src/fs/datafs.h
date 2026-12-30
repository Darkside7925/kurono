#pragma once
// the data volume. The persistent tree (/home /root /apps /opt /etc and the rest, which persist saves
// today) lives on a KURONO-DATA ext4 partition, written in place, with no fixed size cap. KURONO FAT32
// keeps only what boot needs, and KVFS stays for the RAM-only trees. This module owns the boot
// decision (DATAFS.CFG and the flags), volume discovery and mount/unmount.
#include "../kernel/types.h"

class Ext4Vol;   // INTERFACES 1; not in this tree yet

namespace DataFs {

enum Mode { KFS = 0, EXT4 = 1 };

struct Cfg {
    bool     present;
    bool     fs_ext4;
    bool     journal;
    char     part[40];
    char     migrated[32];   // migrated=YYYY-MM-DD, written together with state=ready.
    int      tries;          // starts that tried the asked move and could not
    bool     restored;       // an old backup was restored: merge into the volume, never prune
    // WANTED: Settings asked for the move, the next boot makes the partition and copies
    enum State { UNKNOWN = 0, READY, MIGRATING, NONE, WANTED } state;
};

//  the discovered KURONO-DATA partition. lba_lo/lba_end are device LBAs,
//  [lo, end); byte_off is its byte offset on the device (Ext4's part_offset).
struct VolumeInfo {
    // what the partition's first MiB holds:
    // FS_EXT4 is usable. FS_BLANK means nothing is there, and ext4 then needs
    // kurono.datafs.format=1 and Ext4Mkfs. FS_OTHER is a filesystem with data, which is refused.
    enum FsKind { FS_NONE = 0, FS_EXT4, FS_BLANK, FS_OTHER };
    bool     found;
    int      fskind;
    int      dev;             // BlockDev index
    char     devname[16];
    char     driver[8];       // "nvme" / "ahci"
    uint64_t lba_lo, lba_end;
    uint64_t byte_off;
    uint32_t sector;
    char     partuuid[40];
    char     label[17];
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t free_blocks;
};

// the boot hook passes in kurono.datafs=kfs|ext4 and whether this is a recovery boot.
// A recovery boot must not mount the volume, because the backup worker runs e2fsck there.
// Call before MountAtBoot().
void SetBootMode(Mode m);
void SetRecoveryBoot(bool on);
void SetFormatAllowed(bool on);   // kurono.datafs.format=1, one of the two opt-ins for formatting.
void SetMkpartAllowed(bool on);   // kurono.datafs.mkpart=1, used by the installer's MakeData step.
bool RecoveryBoot();
void SetSetupBoot(bool on);       // kurono.installer=1: no store of the disk is opened at all

// the real disk rule: true only when the controller that holds the KURONO partition is positively
// identified as QEMU.
bool KuronoDiskIsQemu();
// the same QEMU rule for one BlockDev index, the installer's target disk.
// Default false. kurono.datafs.fakereal=1 forces false.
bool DiskIsQemu(int blockdev_index);

// the one BlockDev index that owns the KURONO partition, or -1 when there is none. DiskLog::Ready()
// gives the BlockDev that its nvme KURONO window lives on. Otherwise it is the first BlockDev in index
// order that holds a KURONO partition. When more than one disk holds one, it logs "[datafs] N disks
// hold a KURONO partition; using <name>" and uses only that disk.
int KuronoDisk();

// parsed DATAFS.CFG, cached and re-read on the first call. Null when the file is absent
// or the KURONO partition was not found.
const Cfg* Config();

//  KURONO-DATA discovery (cached). Never matches a partition whose first
//  superblock is not ext4. found == false when there is none.
const VolumeInfo* Find();

//  true when this build carries Ext4Vol and mount's MountTable. While it
//  is false Active() stays false and persist keeps the KURONO.KFS path.
bool VolumeApiInBuild();

// the record on the disk decides, on every disk and whatever the flags say. DATAFS.CFG
// with state=ready means the volume is the store. kurono.datafs=ext4 asks for the move of
// an existing KURONO.KFS. kurono.datafs=kfs keeps a machine without a ready record on
// KURONO.KFS. No flag can start a machine with an empty home.
Mode ModeForThisBoot();

//  Settings > Storage offers the move to KURONO-DATA: true when this machine keeps its files in
//  KURONO.KFS and there is a place for the volume. bytes = its size, need = what is stored now.
bool MoveOffer(uint64_t* bytes, uint64_t* need);
// KURONO-DATA can grow into KURONO: how big it could get, 0 = no offer. mb 0 = automatic. the next
// start does it and starts once more.
uint64_t GrowOffer(uint64_t* now);
bool GrowRequest(uint32_t mb);
bool TakeGrownNow();              // true once, in the first start with the new size
bool MoveRequest();               // DATAFS.CFG state=wanted, the next start does it

//  Boot: skip on recovery or KFS mode; otherwise find and mount the volume. On
//  this build (no Ext4Vol/MountTable) it logs why it does not mount and leaves
//  Active() false, so the system behaves exactly as before.
int  MountAtBoot();

//  Commit and unmount every volume, reverse order, before power off/restart.
void UnmountAll();

//  recovery boot (MountAtBoot is skipped there): the backup worker mounts the data
//  volume through these. rw=true mounts it writable (a restore), rw=false mounts it
//  read-only (a backup). Neither serves the tree through the mount table.
//  0 ok, <0 not found / mount error.
int  MountForRecovery(bool rw);
void UnmountRecovery();

// moving back to KFS. With kurono.datafs=kfs there is no KURONO.KFS in the KURONO root, but there is a
// KURONO.OLD, which a finished migration renamed. This renames KURONO.OLD back to KURONO.KFS and
// points the KFS write window at it again. Call it before PersistStore::LoadTree. Returns 0 when
// renamed, 1 when there is nothing to do, and a negative value on error.
int  RestoreKfsGoingBack();

// moves KURONO.KFS to ext4, once. MountAtBoot marks a usable empty ext4 KURONO-DATA as
// pending. MigrateIfPending() runs after PersistStore::LoadTree and calls Migrate(), which
// copies every root, verifies every byte, sets state from migrating to ready, renames
// KURONO.KFS to KURONO.OLD, and then serves the volume.
int  MigrateIfPending();
int  Migrate();

//  true when the data volume serves the persistent tree (routed through the
//  mount table). Persist keys its SaveTree/LoadTree behaviour on this.
bool Active();

// true while the data volume owns the persistent tree but does not serve it yet. That
// covers a migration in progress and a finished sync that waits to be served. Persist must
// not snapshot KVFS over KURONO.KFS then. KVFS holds only the restored /home /etc /root,
// so the snapshot would drop /apps and /opt.
bool KfsSnapshotBlocked();

//  the volume object once Ext4Vol is in the build; null here.
Ext4Vol* Volume();

//  true when `canon_abs_path` is one of the subtrees the volume serves
//  ("/home", "/root", ...). Active() must be true first. Used by persist to skip
//  the mounted roots.
bool Serves(const char* canon_abs_path);

//  commit the journal and flush the volume to the media (autosave/shutdown save
//  becomes this once the volume is active). 0 ok, <0 when nothing is mounted.
int  Sync();

// flushes dirty MAP_SHARED pages (Ext4MapFlushAll), then syncs the data volume. Call it
// from power paths that bypass power.cpp: the lockscreen before the scheduler, the error
// screen, setup, recovery and kernel slot restarts. Returns 0 on success, and a negative
// value when nothing is mounted or the sync is refused.
int  SyncAll();

//  mount/unmount the discovered volume now. MountAtBoot and the QEMU self-test
//  both use these; only MountVolume() changes when Ext4Vol lands. MountVolume
//  does not set Active(): that needs the mount table.
int  MountVolume();
void UnmountVolume();

// why this session's work is not saved (or not where the user expects). 0: all is well.
enum Why { WHY_NONE = 0,
           WHY_VOLUME,      // the volume could not be mounted for writing: served read-only if it can be read
           WHY_NO_VOLUME,   // DATAFS.CFG names a volume that is not present.
           WHY_DISK,        // the disk refused a write: the volume went read-only in this session
           WHY_NOT_MOVED }; // the move to the volume failed: KURONO.KFS goes on as the store, saves work
int  WhyNotSaved();
const char* MoveNote();          // result of the move this start, empty if none (also in DATAFS.LOG)
bool TakeMovedNow();             // true once, in the start that moved the files
bool ReadOnly();                // served read-only this boot

bool Mounted();                 // the volume is mounted (may be before Active)
uint64_t ProtectRangesCleared();// installed-Linux protect ranges cleared for it

}
// end
