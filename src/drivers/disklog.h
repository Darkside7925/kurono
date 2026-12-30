#pragma once
#include "../kernel/types.h"

// bare-metal boot log on a partition named KURONO. Init streams the serial session ring into a
// a preallocated KURONO.LOG and writes only its clusters, no fat or size field. files of 1 MB or
// more keep a boot head and ring the rest; tools/disklog_unwrap.py reorders it.
namespace DiskLog {
    bool FindKuronoWindow();
    // the other systems' partitions on the nvme disk become never-write, guard
    // on or off (drivers/foreign_parts.h). returns how many, -1 = the table could
    // not be read and the disk is read-only.
    int ProtectForeignPartitions();
    bool Init();
    // a kernel on trial (a new slot, or one that was swapped in) logs to KTRIAL.LOG: the kernel
    // that comes back after a failure would write over the reason. slot: kurono.boot.slot.
    void SetTrial(const char* slot, bool swapped);
    // by the kernel that sends one on trial: the file is there and says nothing yet
    void PrepareTrialLog();
    // the text of KTRIAL.LOG, without the empty parts. bytes, or -1
    int  TrialLog(char* out, uint32_t cap);
    // kurono.logname=NAME: write NAME.LOG (8.3, created ahead of time in the
    // KURONO root) instead of KURONO.LOG, so a test boot keeps its own log.
    // falls back to KURONO.LOG when the file is missing. call before Init.
    void SetLogName(const char* base);
    bool Ready();
    // the preallocated contiguous KURONO.KFS extent (device lba, bytes), valid
    // after Init(). false if missing or fragmented; KfsStatus() says why.
    bool KfsFile(uint64_t* lba, uint64_t* bytes);
    // guest vm disk images in the partition root (8.3 name, e.g. "ALPINE  IMG"):
    // 0 = found (extent out), 1 missing, 2 fragmented, 3 misaligned.
    int  GuestImage(const char* name83, uint64_t* lba, uint64_t* bytes);
    // make that image writable (third nvme guard window) for a starting vm
    bool ArmGuestImage(const char* name83, uint64_t* lba, uint64_t* bytes);
    void DisarmGuestImage();
    // a guest on its own gpt partition, named in LXSETUP.CFG. GuestIsPartition says which,
    // GuestPartition gives its guid and distro, and GuestImage returns its extent. GuestDiskRead
    // reads up to 64 KiB inside it.
    bool GuestIsPartition(const char* name83);
    // DATAFS.CFG in the KURONO fat32 root: fs=ext4, part=<gpt unique guid>,
    // state=ready|migrating|none, journal=1. read at Init and every rescan; the
    // KURONO-DATA partition is found on the nvme gpt by guid with the same checks
    // as LXSETUP.CFG (one match, Linux filesystem type, named KURONO-DATA, inside
    // the usable area, clear of KURONO and every other entry). DataFsKnown is false
    // when the last read hit an io error (the last answer is kept); DataFsState is
    // false when there is no record or no state=; DataFsPartition is true when the
    // record's guid resolved to an extent (lo_lba..end_lba exclusive, dev index).
    bool DataFsKnown();
    bool DataFsState(char* state, int cap);
    bool DataFsPartition(uint64_t* lo_lba, uint64_t* end_lba, int* dev);
    // false until LXSETUP.CFG and the gpt were read without an io error: then
    // nobody may conclude "no partition" and make an image file instead
    bool GuestPartitionKnown();
    const char* GuestPartition(char* guid, int cap, const char** why);
    int64_t GuestDiskRead(const char* name83, uint64_t off, void* dst, uint32_t len);
    // chunked guest disk files NAME.000 .. NAME.999 (prefix8 = 8 space padded chars): find the
    // existing ones (lbas[i] = device lba or 0) / create one zero filled contiguous chunk.
    // create: 0 ok, 3 misaligned, 4 io, 6 full or no contiguous run, 7 exists. it clears the
    // third guard window, so the caller re-arms its image afterwards.
    int  GuestChunkScan(const char* prefix8, uint32_t chunk_bytes, uint64_t* lbas, int max);
    int  CreateGuestChunk(const char* name83, uint32_t bytes, uint64_t* lba_out);
    uint32_t ClusterBytes();
    bool PartitionRange(uint64_t* lo, uint64_t* end);
    // this boot is a live USB stick (kurono.liveusb=1 from the loader when the
    // boot volume has LIVEUSB.TXT): DiskLog is backed by the stick's KURONO
    // partition, and no other disk may be written.
    bool LiveUsb();
    // set by the boot when kurono.liveusb=1 (the loader saw LIVEUSB.TXT on the
    // boot volume): FindKuronoWindow then opens the stick's KURONO partition
    // and never the laptop's nvme disk.
    void SetLiveUsb(bool on);
    // raw reads/writes/ flushes of the volume's own backend (nvme or the live
    // stick), in device lbas. the caller keeps within the extent it owns.
    bool BackingRead(uint64_t lba, uint32_t count, void* buf);
    bool BackingWrite(uint64_t lba, uint32_t count, const void* buf);
    bool BackingFlush();
    const char* KfsStatus();
    // read-only access to a named file in the KURONO fat32 root, following the fat chain.
    // StatRootFile returns the byte size and ReadRootFile streams the file into dst. RootFileMsg
    // gives a reason on failure.
    typedef void (*RootFileProgress)(uint64_t done, uint64_t total);
    // the pack file set of this boot (system/update_set.h): 1 or 2 makes the reads
    // below try "GIT     EL1" / "EL2" before "GIT     ELF". 0 = plain names.
    void SetFileSet(int set);
    int StatRootFile(const char* name83, uint64_t* size);
    // read-only variant for the boot-time image-window policy: parse the fat32
    // geometry of the already-found KURONO partition and look up one 8.3 name,
    // without Init's blanking writes. safe on a guard-off bios boot.
    int ProbeRootFile(const char* name83, uint64_t* size);
    int ReadRootFile(const char* name83, void* dst, uint64_t cap, RootFileProgress prog);
    // bytes [off, off+len) of a root file into dst (kernel memory): the count read
    // (short at the end of the file), -1 on a missing file or an io error. the
    // backing of the kvfs "root:" lazy nodes.
    int64_t ReadRootFileAt(const char* name83, uint64_t off, void* dst, uint64_t len);
    // test hook (kurono.fftarreaderr=1): the next n reads of one name fail with an io error.
    void SetReadErrorTest(const char* name83, int n);
    // streaming access to big root files like live wallpapers: list by 8.3 extension and read
    // a range through a cached extent list of 8 files. the io gate is taken per call, so log flushes
    // can run between reads.
    int ListRootFiles(const char* ext3, char (*names)[12], uint32_t* sizes, int max);
    int ReadRootFileStream(const char* name83, uint64_t off, void* dst, uint32_t len);
    // the MEDIA folder of the KURONO root, with the videos and music copied there from windows, long
    // names and subfolders included. MediaScan calls back every file with its path below MEDIA
    // (utf-8), its first cluster and size. It returns the count, -1 on an io error, or -2 when there
    // is no MEDIA folder.
    typedef void (*MediaFileFn)(void* ctx, const char* rel, uint32_t first, uint32_t size);
    int MediaScan(MediaFileFn fn, void* ctx);
    int ReadChainAt(uint32_t first, uint32_t size, uint64_t off, void* dst, uint32_t len);
    // rename / delete a file below the MEDIA folder on the FAT32 root, with its long
    // name and subfolders (the kvfs media nodes forward here). rel is the path below
    // MEDIA ("sub/name.mp4"). rename is same-folder only. 0 ok, 1 no partition / bad
    // args, 2 missing, 4 io, 6 full, 7 new name exists, 8 unsupported path.
    int MediaRemove(const char* rel);
    int MediaRename(const char* old_rel, const char* new_rel);
    // create one file in the KURONO fat32 root (8.3 name) from a kernel buffer:
    // allocates clusters + writes both FATs + the root dir entry under the
    // third nvme guard window. 0 ok, 1 no partition, 4 io, 6 full, 7 exists.
    int  WriteRootFile(const char* name83, const void* data, uint32_t len);
    // the linux setup's writers: remove a root file (0 ok, 2 missing);
    // write a root file over an older one; write a file below the root by a
    // plain 8.3 path ("FIRMWARE/IWLWIFI/FW000001.BIN"), creating the
    // directories and replacing an older file of that name (8 = bad path).
    // same gate and guard window as WriteRootFile.
    int  RemoveRootFile(const char* name83);
    int  WriteRootFileReplace(const char* name83, const void* data, uint32_t len);
    void FinishReplace(const char* name83);
    void Close();    // the setup is about to format the open KURONO partition
    void Reopen();   // FindKuronoWindow + Init may open the new one
    // rename a root file in place (0 ok, 2 missing, 7 the new name exists)
    int  RenameRootFile(const char* from83, const char* to83);
    int  WritePathFile(const char* path, const void* data, uint32_t len);
    // read a file by the same kind of path (the whole file, up to cap bytes;
    // 0 ok, 2 missing, 3 larger than cap)
    int  ReadPathFile(const char* path, void* dst, uint32_t cap, uint32_t* size_out);
    // backup helpers over the root directory. ListDirEntries returns the count, -1 on io or path
    // error, -2 if missing, -3 if over max. CreateRootFileContig makes one contiguous file and
    // WriteRootFileAt writes inside it. RescanKfs re-points the kfs window after replacement.
    struct DirEnt { char name83[12]; char name[64]; uint8_t attr; uint32_t size; uint32_t first; uint16_t wdate, wtime; };
    int  ListDirEntries(const char* path, DirEnt* out, int max);
    int  CreateRootFileContig(const char* name83, uint64_t bytes);
    // one new 0-byte root file (a directory entry with no cluster), for the backup
    // restore of an empty file. 0 ok, 1 no partition, 4 io, 7 exists.
    int  CreateRootFileEmpty(const char* name83);
    int  WriteRootFileAt(const char* name83, uint64_t off, const void* data, uint32_t len);
    bool RootSpace(uint64_t* free_bytes, uint64_t* longest_run_bytes);
    // set a root file's write / create date and time (fat format), the restore keeps the backup's
    int  SetRootFileTime(const char* name83, uint16_t wdate, uint16_t wtime);
    bool RescanKfs();
    bool IoGateTake();
    void IoGateGive();
    // the unique guid of the KURONO partition (text form, 36 chars + NUL), false when unknown
    bool KuronoPartitionGuid(char* out, int cap);
    // look ALPINE.IMG / DEBIAN.IMG up again (after one was created or removed)
    void RescanGuestImages();
    const char* RootFileMsg(int code);
    // preallocated root files for the kcrash store. RootFileExtent returns the lba, whole-cluster
    // span and exact size. WriteRootExtent overwrites whole lbas with no allocation or fat write,
    // safe on a failure path, using guard window 5.
    int  RootFileExtent(const char* name83, uint64_t* lba, uint64_t* bytes, uint32_t* size);
    // an extent belongs to the volume it was looked up on: take VolumeGen() before
    // RootFileExtent and give it back with every write. once the setup formats the
    // partition the number changes and an old position is refused.
    uint32_t VolumeGen();
    bool WriteRootExtent(uint64_t lba, const void* data, uint32_t len, uint32_t gen);
    uint32_t LbaSize();
    // short reason the log is / is not running (for the boot screen).
    const char* Status();
    // write the captured log up to its current end. false when another flush
    // owns the log or the write failed, so a reset path can retry.
    bool Flush();
    // eager: write every log line to disk as it is printed (early boot).
    void SetEager(bool on);
    void SetEagerLaunch();   // eager until the launched app paints, returns or 90 s pass
    bool LaunchPainted();    // ends it, true if it was on
    // a bounded best-effort flush from the panic path; may be called repeatedly
    // (each call writes what was logged since).
    void PanicFlush();
    [[noreturn]] void WorkerEntry();
}

// end of file.
