#pragma once
// mounting another system's partition through the klkl program (the linux
// kernel's own filesystem drivers, tools/lkl) on /mnt/<label>, read-only.
#include "../kernel/types.h"

namespace KlklClient {
    // the filesystem at this byte offset: "ntfs3" "ext4" "btrfs" "xfs" "exfat",
    // "bitlocker", or nullptr (something else).
    const char* Probe(int blockdev, uint64_t off);
    // start the server for /dev/<dev> and wait for its mount. true: root holds
    // "/mnt/..."; false: why holds one line. rw asks for a read-write mount of a
    // Linux partition (AskWrite must have allowed it first).
    bool Mount(const char* dev, const char* fs, char* root, int root_max, char* why, int why_max, bool rw = false);
    // ask once and allow writes to a Linux partition for this boot
    bool AllowWrite(const char* dev);
    // mount the volume of dev with the filesystem it holds: My Linux read-only
    // while a write-through guest runs, read-write otherwise after one question
    bool MountAuto(const char* dev, char* root, int root_max, char* why, int why_max);
    // the mount of /dev/<dev> or the mount point itself. false: nothing there
    bool Umount(const char* dev_or_root);
    bool MountedRoot(const char* dev, char* root, int max);
    // /system/run/drives: the windows and data partitions the file manager can
    // offer, one "dev<tab>fs<tab>label" line each.
    void WriteDriveList();
}
// end of file.
