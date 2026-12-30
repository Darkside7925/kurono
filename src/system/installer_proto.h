// installer_proto.h: the fixed wire format between the ring-3 installer app and
// the kernel installer service. both ends include this header; it is
// freestanding c.
#pragma once
#include <stdint.h>
#include <stddef.h>

#define KIN_MAGIC         0x4B494E53u   // "KINS" request
#define KIN_REPLY_MAGIC   0x4B494E52u   // "KINR" reply
#define KIN_LIST_MAGIC    0x4B494C53u   // "KILS" disk list
#define KIN_PLAN_MAGIC    0x4B49504Cu   // "KIPL" plan
#define KIN_STATUS_MAGIC  0x4B495354u   // "KIST" progress
#define KIN_PATH          "/system/run/user/1000/installer-svc"

// start requests must carry this constant. it is not a secret; it only stops
// an accidental zero-filled request from beginning a destructive install.
#define KIN_CONFIRM       0x4B55524Fu   // "KURO"

#define KIN_MAX_DISKS 8
#define KIN_MAX_PARTS 32

enum KinKind : uint32_t {
    KIN_LIST   = 1,   // reply: KIN_LIST_MAGIC + KinList
    KIN_PLAN   = 2,   // reply: KIN_PLAN_MAGIC + KinPlan for one disk
    KIN_START  = 3,   // begin a confirmed install
    KIN_STATUS = 4,   // reply: KIN_STATUS_MAGIC + KinStatus
};

enum KinScheme : uint32_t {
    KIN_SCHEME_NONE = 0,   // no partition table (blank disk)
    KIN_SCHEME_MBR  = 1,
    KIN_SCHEME_GPT  = 2,
    KIN_SCHEME_BAD  = 3,   // a table we refuse to modify
};

enum KinPlanMode : uint32_t {
    KIN_PLAN_NONE     = 0,
    KIN_PLAN_CREATE   = 1,   // blank disk: write a fresh gpt
    KIN_PLAN_APPEND   = 2,   // existing gpt: add one entry in free space
    KIN_PLAN_CONVERT  = 3,   // mbr disk: convert to gpt, preserve partitions
    KIN_PLAN_EXISTING = 4,   // a KURONO partition is already there
    KIN_PLAN_REFUSE   = 5,   // no safe plan, see why
    KIN_PLAN_REINSTALL = 6,  // a KURONO partition is there but holds no working install (an
                             // install that stopped half way): format that same partition and
                             // install again, the table is not touched
};

enum KinPartFlags : uint32_t {
    KIN_PART_ESP       = 1u << 0,
    KIN_PART_BOOTABLE  = 1u << 1,
    KIN_PART_KURONO    = 1u << 2,
    KIN_PART_OTHER_OS  = 1u << 3,   // ntfs / windows / ext4 / linux data
    KIN_PART_DATA      = 1u << 4,   // KURONO-DATA, the ext4 data volume
};

// where Kurono's boot files go (InstallerDisk::SetBootTarget). OWN is today's
// behaviour: the loader lives only on the KURONO partition. SHARED also writes
// \EFI\KURONO\ on an existing EFI system partition and a UEFI boot entry, so the
// firmware can start Kurono without a GRUB hook, and never touches another file
// on that partition.
enum KinBootTarget : uint32_t {
    KIN_BOOT_OWN    = 0,
    KIN_BOOT_SHARED = 1,
};

// what a partition is, for the labels on the disk pages. found from the partition type, the
// file system and, for an EFI system partition, whether it holds Windows boot files
enum KinPartKind : uint32_t {
    KPK_OTHER    = 0,
    KPK_WINDOWS  = 1,   // ntfs / basic data that is not a plain fat volume
    KPK_WINEFI   = 2,   // EFI system partition with \EFI\Microsoft
    KPK_EFI      = 3,   // any other EFI system partition
    KPK_MSR      = 4,   // Microsoft reserved
    KPK_RECOVERY = 5,   // Windows recovery
    KPK_LINUX    = 6,   // ext4 / linux filesystem / lvm / luks
    KPK_SWAP     = 7,
    KPK_KURONO   = 8,
    KPK_DATA     = 9,   // fat32 data (a stick, an installer)
    KPK_MAC      = 10,
    KPK_KURONO_DATA = 11,   // KURONO-DATA, the ext4 data volume
};

enum KinDiskFlags : uint32_t {
    KIN_DISK_KURONO    = 1u << 0,
    KIN_DISK_OTHER_OS  = 1u << 1,
    KIN_DISK_REMOVABLE = 1u << 2,
    KIN_DISK_BADGPT    = 1u << 3,
    KIN_DISK_WINDOWS   = 1u << 4,   // another os found (see KinOsMask)
    KIN_DISK_MAC       = 1u << 5,
    KIN_DISK_LINUX     = 1u << 6,
    KIN_DISK_RUNNING   = 1u << 7,   // the stick or disk kurono is running from
    KIN_DISK_READONLY  = 1u << 8,   // the disk write guard forbids writes
    KIN_DISK_LEFTOVER  = 1u << 9,   // only the backup gpt has our new entries: a cut-off install
};

// which other operating systems a scan found on a disk. whole = a filesystem
// with no partition table at all, so writing a table would erase it.
enum KinOsMask : uint32_t {
    KIN_OS_WINDOWS = 1u << 0,
    KIN_OS_MAC     = 1u << 1,
    KIN_OS_LINUX   = 1u << 2,
    KIN_OS_WHOLE   = 1u << 3,
};

struct KinPart {
    char     name[24];
    char     label[32];
    char     fstype[12];    // "ntfs", "fat32", "ext4", "unknown"
    char     typestr[24];   // human readable gpt/mbr type
    uint64_t start_lba;
    uint64_t last_lba;
    uint64_t bytes;
    uint32_t flags;
    uint32_t kind;          // KinPartKind: what the setup calls this partition
};

struct KinDisk {
    int32_t  index;         // BlockDev index to pass back to KIN_PLAN
    uint32_t present;
    char     name[16];
    char     driver[16];
    char     model[64];
    uint64_t bytes;
    uint32_t sector_size;
    uint32_t scheme;
    uint32_t part_count;
    uint32_t flags;
};

struct KinList {
    uint32_t magic;
    uint32_t count;
    KinDisk  disks[KIN_MAX_DISKS];
};

// one free stretch of the disk big enough for KURONO (first lba aligned to 1 MiB)
struct KinGap {
    uint64_t start_lba;
    uint64_t last_lba;
};
#define KIN_MAX_GAPS 8

struct KinPlan {
    uint32_t magic;
    int32_t  ok;
    uint32_t mode;
    uint32_t need_convert;   // mbr -> gpt; the ui must ask for a second ack
    uint32_t has_existing;   // exactly one KURONO partition already on the disk
    uint32_t has_other_os;   // existing partitions will be left untouched
    uint32_t guard_blocked;  // the disk write guard refuses the needed writes
    uint32_t auto_mode;      // kurono.installer.auto=1 test driver
    uint32_t payloads;       // this kernel carries the embedded EFI loader
    int32_t  disk_index;
    uint32_t parts_n;
    uint64_t part_start_lba;
    uint64_t part_last_lba;
    uint64_t part_bytes;
    uint64_t kfs_bytes;
    uint64_t log_bytes;
    char     disk_name[16];
    char     model[64];
    char     why[96];
    uint32_t os_mask;        // KinOsMask bits found on this disk
    uint32_t need_os_ack;    // the plan rewrites a table or filesystem that holds another os
    uint32_t running_disk;   // this disk is the medium kurono is running from
    char     os_line[48];    // "This disk has Windows on it" or empty
    KinPart  parts[KIN_MAX_PARTS];
    // the setup's "its own partition" choice: the KURONO-LINUX partition the plan puts
    // right after KURONO, and the most the free space there allows. 0 = none
    uint64_t lx_start_lba;
    uint64_t lx_last_lba;
    uint64_t lx_bytes;
    uint64_t lx_max_bytes;
    // KURONO-DATA: the ext4 data volume, placed after KURONO and
    // KURONO-LINUX in the same free gap. data_bytes 0 = none (kurono.datafs=kfs). data_guid is the gpt entry's
    // unique guid, what DATAFS.CFG records.
    uint64_t data_start_lba;
    uint64_t data_last_lba;
    uint64_t data_bytes;   // the default is on, kurono.datafs=kfs turns it off
    uint64_t data_min_bytes;
    uint64_t data_max_bytes;
    uint8_t  data_guid[16];
    // KIN_PLAN_REINSTALL: what is wrong with the KURONO partition that is there
    uint32_t reinstall;
    char     broken_why[72];
    // the KURONO there is a whole install: asked for in the setup, everything in it goes. can_erase:
    // KIN_PLAN_EXISTING may be asked again that way. split: KURONO's own entry gets smaller (to
    // part_last_lba, from old_last_lba) and KURONO-DATA is added behind it.
    uint32_t erase_valid;
    uint32_t can_erase;
    uint32_t split;
    uint32_t data_keep;   // the KURONO-DATA that is there holds the user's files and stays
    uint64_t old_last_lba;
    // where and how big (the layout page): every usable free gap, which one the plan used, and what
    // the KURONO partition may be there: at least what the install needs, at most the gap (less the
    // 4 GB a Linux partition asked for) and what FAT32 can address. kfs_cap_bytes: the most
    // KURONO.KFS (the user's files) ever takes; the rest of the partition stays free room
    uint32_t gaps_n;
    uint32_t gap_sel;
    KinGap   gaps[KIN_MAX_GAPS];
    uint64_t part_min_bytes;
    uint64_t part_max_bytes;
    uint64_t kfs_cap_bytes;
    // the shared ESP result: esp_n and esp_sel index candidate ESPs, esp_free_bytes is the selected
    // one's free space, and esp_need_bytes is what the two files need. esp_rec means exactly one
    // candidate has room, so the plan recommends shared mode.
    uint32_t boot_target;    // KinBootTarget the caller asked for
    uint32_t boot_entry;     // create a UEFI Boot#### entry in shared mode
    uint32_t esp_n;
    uint32_t esp_sel;
    uint64_t esp_free_bytes;
    uint64_t esp_need_bytes;
    uint32_t esp_rec;
    char     esp_why[96];
    // the KURONO partition's unique gpt guid, the one the shared loader is pinned
    // to (WriteSharedLoader patches it into the loader image). zero when no
    // shared write will happen.
    uint8_t  esp_guid[16];
    // the shared write's outcome, for the setup's done page: files written and the
    // boot entry, or why it was skipped (the install itself still succeeded).
    uint32_t esp_ok;
    char     esp_result[96];
};

struct KinStatus {
    uint32_t magic;
    uint32_t running;
    uint32_t done;
    uint32_t failed;
    uint32_t pct;
    char     stage[64];
    char     detail[160];
};

struct KinReq {
    uint32_t magic;
    uint32_t kind;
    int32_t  disk;
    uint32_t confirm;
    uint32_t convert_ack;
    uint32_t keep_ack;
    int32_t  kfs_mb;
    uint32_t os_ack;         // second confirmation for a disk that holds another os
};

struct KinReply {
    uint32_t magic;
    int32_t  ok;
    int32_t  code;
    char     why[96];
};

// end of file.
