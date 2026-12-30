// installer_disk.h: the kernel side of the graphical installer. it scans disks,
// works out a safe place for a KURONO partition and writes the partition table,
// a FAT32 volume, the embedded EFI loader and the log/kfs files. all writes go
// through BlockDev, so the existing bare-metal disk write guard still applies.
//
#pragma once
#include "../kernel/types.h"
#include "installer_proto.h"
#include "gpt_repair.h"

// the base kernel bytes to write as \KURONO.ELF: the module the setup loader
// passed (file-mode media), else the embedded copy (a KURONO_ISO_FILE_KERNELS=0
// build). defined in installer_disk.cpp; NULL/0 when there is nothing to write.
// used by both install paths.
const uint8_t* installer_kernel_payload(uint32_t* len);

class Ext4Vol;

namespace InstallerDisk {

// progress is reported from the install worker. the callback runs often (per
// few megabytes for the big zero-filled files), so it must stay short.
struct Progress {
    void (*fn)(uint32_t pct, const char* stage, void* ctx);
    void* ctx;
};

// true when this kernel image carries the embedded EFI loader payloads. the
// full kernel (build/kurono.elf) does; the base kernel used by the normal
// desktop entry does not, and the setup entry boots the full one.
bool PayloadAvailable();
// kurono.installer.bg=0: under sched=2 the job runs on a launcher on the
// desktop cpu and keeps kls across its nvme writes (old). see disk_write and
// installer_service.cpp start_job.
void SetBackground(bool on);
bool Background();

// fill a disk list. only BlockDev disks are included; the boot medium has no
// block device entry.
int Scan(KinList* out);

// compute the install plan for one disk. kfs_mb 0 means choose a default. the
// plan never writes anything.
int Plan(int disk, uint32_t kfs_mb, KinPlan* out);

// write the plan. convert_ack and keep_ack must be true when needed, and os_ack must be
// true when another OS's table is rewritten. every raw write goes through one choke point that
// allows only table areas and the new partition.
void SetStaleTest(bool on);
int Install(int disk, uint32_t kfs_mb, uint32_t convert_ack, uint32_t keep_ack,
            uint32_t os_ack, Progress* prog, char* why, int why_cap);

// what the scan of one BlockDev found, for the kernel gui and the shell
// installer, which do not go through Plan. read only.
struct DiskSafety {
    uint32_t os_mask;   // KinOsMask bits
    bool     running;   // the medium kurono is running from
    bool     readonly;  // the disk write guard is on
    char     line[48];  // "This disk has Windows on it" or empty
};
bool Safety(int dev, DiskSafety* out);
// the setup's linux disk: Plan grows the partition by mb and Install makes
// file83 ("ALPINE.IMG") zero filled and contiguous plus LXSETUP.CFG naming the
// distro ("alpine"). mb 0 (the default) = none.
void SetGuestImage(const char* file83, const char* distro, uint32_t mb);
uint64_t GuestImageBytes();
// the guest option: a gpt partition named KURONO-LINUX after the new KURONO partition, at least
// 4 GB. Install zeroes only its first and last MiB, writes LXSETUP.CFG with disk=partition and
// partdistro, and leaves the rest alone. kurono.lxpart=0 stops setup asking.
void SetGuestPartition(const char* distro, uint32_t mb);
uint64_t GuestPartitionBytes();
const uint32_t GUEST_PART_MIN_MB = 4096;

// a restore from a backup (system/kbackup.cpp): every pack file this kernel carries that the
// KURONO root lacks is written from the image. 0 when this kernel carries none (the base
// kernel: its pack files only exist on the partition), else how many it wrote.
int RefillPack();

// the setup's hand-off (system/setup_state.h): on, the next Install writes
// SETUP.CFG ("state=pending", fw = download the driver files on the first
// boot), so the installed system continues the setup. off by default.
void SetSetupFile(bool on, bool fw);

// the setup's "Erase it and install again" over a whole Kurono install. only on the setup's own
// boot (AllowReinstall): a running system must never format itself.
void AllowReinstall(bool on);
void SetReinstall(bool on);

// where and how big KURONO goes (the layout page): the free gap by its first lba (a value from
// KinPlan.gaps; 0 = the largest) and the partition size in MB (0 = the default, 4 GB plus the
// Linux disk file). Plan clamps both to what fits. Install plans again with the same values.
void SetPartChoice(uint64_t gap_start_lba, uint64_t part_mb);

// how big KURONO-DATA gets: the layout page's size control, in MB.
// 0 = the default, all the free space left after KURONO and KURONO-LINUX.
// Plan clamps it to what fits (at least 64 MB).
void SetDataSize(uint64_t data_mb);

// datafs migration: add one KURONO-DATA gpt entry in the largest free gap of an
// existing GPT disk that already holds KURONO, format it with Ext4Mkfs and make
// its layout. no other gpt entry changes; same safety checks as Install (running
// disk, write guard, usable area, overlap check before any write). want_mb 0 =
// all the free space in that gap; guid_out gets the entry's unique guid. returns
// 0 on success, -1 with why filled.
int MakeData(int disk, uint64_t want_mb, uint8_t guid_out[16], char* why, int cap);
// how big MakeData(0) would make it on the disk that holds KURONO, 0 = it would refuse. reads only.
uint64_t DataRoom();
// KURONO-DATA grows into the empty end of KURONO: GrowRoom = how big it could get, 0 = no.
// GrowPrepare copies and compares while the old volume is in use, want_mb 0 = automatic.
// GrowCommit switches; the machine has to start again after it.
uint64_t GrowRoom(uint64_t* now);
int GrowPrepare(int disk, uint64_t want_mb, Ext4Vol* from, char* why, int cap);
int GrowCommit(char* why, int cap);

// QEMU test hook (kurono.installertest=mkdata): find the disk holding KURONO,
// call MakeData(0) and print [installertest] PASS/FAIL, then idle.
[[noreturn]] void SelfTestMkDataEntry();

// a fresh whole-disk install also makes a hidden ~1 GiB KRECOVERY partition (default
// on); false skips it. existing partitions are never touched either way.
void SetRecoveryPartition(bool on);

// the shared ESP option: also write \EFI\KURONO and KBESP.CFG to an existing ESP and by default
// that loader append a Boot#### entry and BootOrder slot on first start. the default boot target
// leaves everything outside the KURONO partition alone.
void SetBootTarget(uint32_t mode, uint64_t esp_start);
void SetBootEntry(bool on);
// the "Kurono OS" firmware boot entry: 0 not tried, 1 made, 2 refused. KuronoBootNext
// starts it once at the next restart and leaves BootOrder alone.
int  BootEntryState();
void RefuseBootEntry();   // test hook: behave as if the firmware said no
bool KuronoBootNext();
uint32_t BootTarget();
// the ESPs the last Plan saw, for the layout page (free_bytes is 0 when the volume
// could not be counted).
int  EspCount();
bool EspAt(int i, uint64_t* start_lba, uint64_t* bytes, uint64_t* free_bytes);

// remove \EFI\KURONO from every FAT32 EFI partition on every disk and delete the Boot#### entries
// pointing at our KURONO.EFI and their BootOrder slots. only a directory holding our KURONO.EFI
// is touched. returns the count cleaned or -1 with a reason. kurono.espuninst=1 runs it in qemu.
int RemoveSharedBoot(char* why, int cap);

// gpt partition table repair (system/gpt_repair.*): inspect one disk and, after
// the person confirmed, rewrite only the damaged copy from the good one. the
// disk write guard is never lifted and the caller still needs an administrator
// outside the setup boot and recovery.
int  GptInspect(int dev, GptRepair::Info* out);
bool GptRepairNow(int dev, const GptRepair::Fingerprint& fp, GptRepair::Info* out, char* why, int cap);
void SetGptRepair(bool on);   // kurono.gptrepair=0 hides and refuses it
bool GptRepairEnabled();

// end of file.
}  // namespace InstallerDisk

// end of file.
