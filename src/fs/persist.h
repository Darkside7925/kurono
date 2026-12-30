#pragma once
#include "../kernel/types.h"

// a raw-sector state store that writes one serialized kvfs blob straight to a
// dedicated nvme disk. lba 0 holds a 16 byte header, and the blob follows at offset
// 4096 in page-sized chunks.

class PersistStore {
public:
    // true if a usable nvme block device is present.
    static bool Available();
    // an install is writing a partition table: the session never uses the raw
    // nvme store again this boot, nor any KURONO.KFS but the one it had before
    // (sticky; a live session thus never saves into the new install).
    static void BlockRawStore();
    // one line: where the store lives or why it is unavailable.
    static void Describe(char* out, int cap);

    // write the blob (any length up to the disk size) + a committing header.
    // returns false if no device / write failed.
    static bool Save(const uint8_t* blob, uint32_t len);

    // read the stored blob into buf (up to maxlen) and set *out_len. returns
    // false if there is no valid store (bad magic / oversize / crc mismatch),
    // leaving the caller's tree untouched.
    static bool Load(uint8_t* buf, uint32_t maxlen, uint32_t* out_len);

    // KFS-backed persistence - the real-filesystem replacement for the raw blob.
    // SaveTree formats a fresh KFS volume on the nvme data disk and mirrors the
    // kvfs user-data subtrees (/home, /etc, /root) into it as real files + dirs;
    // LoadTree mounts it and restores them.
    static bool SaveTree();
    static bool LoadTree();
    // what programs changed under their /etc (/system/etc), put over the files the boot
    // just laid out there. call once, right after RuntimeLayout::Init.
    static void RestoreSystemEtc();

    // restores only the /apps tree on demand, so the large firefox package is not read
    // before the desktop is up. it returns true if it restored something.
    static bool RestoreApps();
    // firefox closed: take its files out of ram once the store has them. false: keep them.
    static bool UnloadFirefox();

    // true if the on-disk KFS volume has a populated /apps/firefox (so a lazy
    // RestoreApps would bring a usable install back without a re-download).
    static bool HasPersistedFirefox();

    // memory-only read of the last HasPersistedFirefox() answer (false if it
    // never ran). the gui process uses this for the desktop firefox icon so it
    // never touches KFS/nvme itself - the probe is seeded once at boot, right
    // after LoadTree, on the single-threaded init path.
    static bool HasPersistedFirefoxCached();

    // content fingerprint of just /home/user/.claude, for the autosave worker's
    // cheap "a claude session file changed" check. 0 when the tree is absent.
    static uint64_t ClaudeFingerprint();

    // loads the claude code binary straight off the volume into one pmm block and lends
    // it to the vfs without a copy. load=false only asks whether it exists.
    static bool ClaudeImage(const uint8_t** buf, uint64_t* len, bool load);

    // the backup (system/kbackup.cpp): HoldSaves(true) waits for a save in flight and then makes
    // every SaveTree wait (it is remembered and runs when HoldSaves(false) comes). a restore that
    // replaced KURONO.KFS calls BlockSavesThisBoot: nothing may save over the restored file
    // before the next start loads it.
    static void HoldSaves(bool on);
    static void BlockSavesThisBoot();
    static bool SavesBlocked();
    // bytes the last save was short of room, 0 when it did not fail for space
    static uint64_t SaveShortBytes();
    // something on the disk was not loaded this boot: nothing is saved over it
    static bool RestoreIncomplete();
    // the notice for apps the last save had to leave out, "" when none
    static const char* LeftOutText();
    // changes when other things are left out than last time, 0 when nothing is
    static uint64_t LeftOutKey();
    // the first file the last save could not read, "" when all went well: its old copy stays
    static const char* Unreadable();

    // true while RestoreApps() is walking the /apps subtree: a caller that
    // wants to drop the KFS metadata caches (boot idle trim) must wait.
    static bool IsRestoring();
    // free the mounted volume's tables; the next read mounts it again. false when
    // there is nothing to free or a save or restore is using them.
    static bool DropCaches();
    // the save of what changed. off (kurono.save.inc=0): every save writes all folders and
    // inodes again and compares the content of every file.
    static void SetIncSave(bool on);
    static bool IncSave();
    static bool Dirty();                 // something changed since the last save; a few reads of memory
    // for Settings and the notice after the start: true when files are kept. else why has the
    // reason in plain words. CanCreate: the store is missing and one of so many bytes fits;
    // CreateStore makes it.
    static bool Where(uint64_t* used, uint64_t* total, uint32_t* ago_s, char* why, int cap);
    static uint64_t CanCreate();
    static bool CreateStore();
    static uint64_t LastSavedBytes();    // file bytes the last save wrote
    static void SetCowSave(bool on);   // kurono.kfs.cow=0: erase and rewrite on every save
    static void SetLoseTest(int every);   // kurono.kfs.losetest=N, qemu: lose every Nth entry of a restore
};
// end of file.
