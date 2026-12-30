// kbackup.h: backup and restore for kurono. a backup is a folder named KBACKUP on a fat32 partition
// that is not the KURONO one. it holds KBACKUP.TXT, the manifest, and the files under their own 8.3
// names. rebuildable pack files are listed as skip lines and not copied, and KURONO.LOG is never
// copied. trailing zero space of a file is not copied:
#pragma once
#include "../kernel/types.h"

namespace KBackup {

void SetEnabled(bool on);
bool Enabled();

enum Op { OP_NONE = 0, OP_SCAN, OP_BACKUP, OP_INSPECT, OP_RESTORE };
enum Result { RES_NONE = 0, RES_OK, RES_FAILED, RES_CANCELLED };

enum Flags : uint32_t {
    F_GUESTS         = 1u << 0,    // backup / restore: the guest disks (ALPINE.IMG, DEBIAN.IMG, chunks, kernels)
    F_LOGINS         = 1u << 1,    // CLAUDE.ENV, OPENCODE.ENV (off by default: they are secrets)
    F_MEDIA          = 1u << 2,    // wallpapers and other videos
    F_LOGS           = 1u << 3,    // *.LOG other than KURONO.LOG
    F_FORMAT         = 1u << 4,    // backup: the target is not fat32; erase it and make it fat32
    F_REPLACE_OLD    = 1u << 5,    // backup: remove the old backup first (the target is too full for two)
    F_KEEP_NEWER     = 1u << 6,    // restore: a file that is newer here than in the backup stays
    F_GUEST_OVER_PART= 1u << 7,    // restore: the backup's guest disk replaces a guest that lives on its own partition
    F_FINISH_SETUP   = 1u << 8,    // restore at the first boot: mark SETUP.CFG done when it worked
    F_INPLACE        = 1u << 10,   // restore: a file that has no room for a second copy is written over the old one
    F_CONFIG_ALL     = 1u << 9,    // restore: boot state (KBOOT.CFG, SETUP.CFG) too, not only when missing
    F_REPLACE_SHORTER = 1u << 11,  // backup: replace an old backup with one that has fewer files or bytes
};
constexpr uint32_t F_BACKUP_DEFAULT  = F_GUESTS | F_MEDIA | F_LOGS;
constexpr uint32_t F_RESTORE_DEFAULT = F_GUESTS | F_LOGINS | F_MEDIA;

// what a restore may do to a file, by class (the manifest carries the class)
enum Class : uint8_t {
    C_DATA = 0,    // user data: kfs, homein.tar, anything not known (backup wins)
    C_CONFIG,      // kdrivers.cfg, kflags.txt (backup wins)
    C_BOOT,        // kboot.cfg, setup.cfg, krecov.tag (current wins when present)
    C_GUEST,       // guest disks, chunks, guest kernels, lxsetup.cfg
    C_MEDIA,       // *.kvd *.mp4
    C_LOGIN,       // *.env
    C_LOG,         // *.log (kpanic.log, kcrash.log, ...)
    C_EFI,         // EFI/ (current wins when present)
    C_PACK,        // rebuildable: listed, not copied
    C_LIVE,        // in use right now (kurono.log): listed, not copied
};

// targets
constexpr int MAX_TARGETS = 16;
struct Target {
    int      dev;               // BlockDev index at scan time
    char     dev_name[16];      // "sda", "nvme0n1"
    char     model[40];
    char     label[20];         // volume label, "" when none
    char     fs[8];             // "fat32", "ntfs", "ext4", "?"
    int      part_no;           // 1-based on its disk
    uint64_t start_lba, sectors;
    uint32_t ssz;
    uint64_t size_bytes;
    uint64_t free_bytes;        // fat32 targets only (0 unknown)
    int      kind;              // 0 ready (fat32), 1 usable only after Format (erases), 2 refused
    bool     removable;
    bool     has_backup;        // a KBACKUP folder with a manifest is there
    char     backup_when[24];   // its date, when has_backup
    uint64_t backup_bytes;
    char     why[64];           // for kind 2: why not; for kind 1: what formatting does
};

// status of the running job
struct Status {
    int      op;
    bool     running;
    int      result;            // Result of the last job
    int      pct;               // 0..100 of the whole job
    uint64_t done, total;       // bytes
    uint32_t files_done, files_total;
    uint32_t elapsed_ms;
    bool     restart_needed;    // a restore replaced files that only a restart picks up
    char     label[72];         // what it is doing
    char     detail[200];       // the last problem, or what the job produced
};

// what a backup would hold (the Back up page's sizes)
struct Source {
    bool     valid;
    uint32_t n_files;
    uint64_t data_bytes, config_bytes, guest_bytes, media_bytes, login_bytes, log_bytes, efi_bytes;
    uint32_t guest_files;
    uint64_t pack_bytes;        // skipped: rebuildable
    uint32_t n_pack;
    bool     guest_on_partition[2];   // alpine / debian live on a KURONO-LINUX partition: not part of the volume
};

// the plan a restore would carry out, shown before anything is written
struct PlanLine { uint8_t sev; char text[120]; };   // 0 info, 1 note, 2 warning, 3 blocks the restore
constexpr int PLAN_LINES = 24;
struct Plan {
    bool     valid;             // an inspected backup is loaded
    bool     can_restore;       // nothing blocks it and there is something to write
    bool     blocked;           // something stops it (not just "nothing to do"): a line of severity 3
    bool     manifest_ok;
    char     created[24];
    char     kernel[20];
    char     partition[40];
    bool     same_kernel, same_partition;
    uint32_t n_files, n_ok, n_bad;      // in the backup, and how many failed their hash
    uint32_t n_new, n_replace, n_keep, n_refused;   // by action
    uint64_t write_bytes;       // everything the restore would write
    uint64_t free_bytes, short_bytes;   // free on the partition, how much more the largest step needs
    uint64_t guest_bytes, media_bytes;  // what the toggles would add (sizes of the backup's copies)
    bool     has_guests, has_logins, has_media, has_logs;
    uint32_t n_newer_local;
    uint32_t n_pack_missing;
    int      n_lines;
    PlanLine lines[PLAN_LINES];
};

bool ScanTargets();                       // blocking: rebuild the list (call off the ui thread, or from a job)
int  Targets(Target* out, int max);       // the last scan's list
bool StartScan(char* why, int cap);       // OP_SCAN: targets + the source sizes, on the worker
void GetSource(Source* out);

// a backup of this install onto target index i (of Targets()). opt = Flags.
bool StartBackup(int target, uint32_t opt, char* why, int cap);
// open a backup on target i: parse the manifest, hash-check every file, compare with this
// install. then GetPlan shows what a restore with the given flags would do.
bool StartInspect(int target, char* why, int cap);
bool StartRestore(uint32_t opt, char* why, int cap);
void GetPlan(uint32_t opt, Plan* out);    // pure: recomputed from the inspected backup and the flags
// a job on the calling thread, for Recovery and the setup, which have no worker. op is an Op;
// target / opt as for the Start calls (scan: -1, 0; inspect: target; restore: -1 + flags)
bool RunSync(int op, int target, uint32_t opt, char* why, int cap);
// called as a job's status moves, at most every quarter second (Recovery redraws from it)
void SetProgressHook(void (*fn)(const Status&));
void Cancel();
bool Busy();
// restart the machine (a restore that replaced the kfs is live after it)
void RestartNow();
void GetStatus(Status* out);
bool InspectedTarget(char* dev_name, int cap);

// the KURONO-DATA ext4 partition (DATAFS.CFG's guid first, then the GPT name). used by
// Recovery's "Check the data volume" and by a recovery restore that has to mount it.
struct DataPart {
    char     dev_name[20];   // "nvme0n1p2" or "sda1"
    int      dev;            // BlockDev index
    uint64_t start_lba, sectors;
    uint32_t ssz;
    char     label[40];
    bool     qemu;           // the disk model says QEMU
};
bool FindDataVolume(DataPart* out);

// the kbackup_test.cpp (kurono.backuptest=) data-volume steps: mount a QEMU ext4 test
// volume as the data volume, then put/get/stat/unlink files on it.
bool RigMountDataVolume(char* why, int cap);
void RigUnmountDataVolume();
int  DvRigPut(const char* path, const void* data, uint32_t len);
int  DvRigGet(const char* path, void* buf, uint32_t max);
int  DvRigUnlink(const char* path);
int  DvRigStat(const char* path, uint64_t* size, uint16_t* mode);
int  DvRigSetMeta(const char* path, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime);
int  DvRigMeta(const char* path, uint16_t* mode, uint16_t* uid, uint16_t* gid, uint32_t* mtime);
int  DvRigSymlink(const char* target, const char* path);
int  DvRigReadLink(const char* path, char* out, uint32_t max);

// at boot and at the start of every restore: roll back a restore that was cut short.
// returns how many files it put back. false-safe: does nothing when no journal exists.
int  RecoverInterrupted();

// shell and the test rig (kos / kurono.backuptest): the whole thing synchronously.
// a spec like "backup:sda1:guests", "restore:sda1", "verify:sda1"
void BootTest(const char* spec);
bool BootTestPending();
[[noreturn]] void BootTestEntry();

// one line, for the log and the shell
void Describe(char* out, int cap);

}  // namespace KBackup

// end of file.
