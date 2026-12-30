#pragma once
//  kurono os - nvme (nvm express) block device driver
//  supports pcie nvme 1.4 ssds with admin + i/o queue pairs
#include "../kernel/types.h"

#define NVME_REG_CAP        0x0000  // controller capabilities
#define NVME_REG_VS         0x0008  // version
#define NVME_REG_INTMS      0x000C  // interrupt mask set
#define NVME_REG_INTMC      0x0010  // interrupt mask clear
#define NVME_REG_CC         0x0014  // controller configuration
#define NVME_REG_CSTS       0x001C  // controller status
#define NVME_REG_NSSR       0x0020  // nvm subsystem reset
#define NVME_REG_AQA        0x0024  // admin queue attributes
#define NVME_REG_ASQ        0x0028  // admin submission queue base
#define NVME_REG_ACQ        0x0030  // admin completion queue base
#define NVME_REG_SQ0TDBL    0x1000  // sq0 tail doorbell

#define NVME_CC_EN          (1 << 0)
#define NVME_CC_CSS_NVM     (0 << 4)
#define NVME_CC_MPS_SHIFT   7
#define NVME_CC_IOSQES      (6 << 16)  // 64-byte sq entries
#define NVME_CC_IOCQES      (4 << 20)  // 16-byte cq entries

#define NVME_CSTS_RDY       (1 << 0)
#define NVME_CSTS_CFS       (1 << 1)
#define NVME_CSTS_SHST_MASK (3 << 2)

#define NVME_ADM_DELETE_SQ   0x00
#define NVME_ADM_CREATE_SQ   0x01
#define NVME_ADM_DELETE_CQ   0x04
#define NVME_ADM_CREATE_CQ   0x05
#define NVME_ADM_IDENTIFY    0x06
#define NVME_ADM_SET_FEAT    0x09
#define NVME_ADM_GET_FEAT    0x0A

#define NVME_IO_FLUSH        0x00
#define NVME_IO_WRITE        0x01
#define NVME_IO_READ         0x02

#define NVME_ID_CNS_NS       0x00
#define NVME_ID_CNS_CTRL     0x01

#define NVME_MAX_QUEUES      4
#define NVME_QUEUE_DEPTH     64
//  layer 1: how many i/o commands a batched Read/Write posts before ringing the
//  doorbell + reaping. kept < QUEUE_DEPTH so the ring never wraps past unreaped
//  completions. 32 saturates the qemu nvme model's pipelining.
#define NVME_IO_BATCH        32

struct NVMeSQE {
    uint8_t  opcode;
    uint8_t  flags;
    uint16_t command_id;
    uint32_t nsid;
    uint64_t reserved;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} __attribute__((packed));

struct NVMeCQE {
    uint32_t result;
    uint32_t reserved;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t command_id;
    uint16_t status;
} __attribute__((packed));

struct NVMeQueuePair {
    NVMeSQE* sq;
    NVMeCQE* cq;
    volatile uint32_t* sq_doorbell;
    volatile uint32_t* cq_doorbell;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint16_t depth;
    uint16_t cq_phase;
    uint16_t qid;
    uint32_t cq_unrung;   // completions consumed since the last cq head doorbell
};

struct NVMeControllerInfo {
    char     serial[21];
    char     model[41];
    char     firmware[9];
    uint32_t max_transfer_size;
    uint32_t num_namespaces;
    uint64_t total_capacity_lba;
    uint32_t lba_size;
    bool     detected;
};

class NVMe {
public:
    // public entry: registers the "nvme" kdf driver (once) and brings it up
    // inside the kdf crash sandbox.
    static bool Init();
    // the real init body, run by kdf via KDF::Start (RunGuarded). all dma buffers
    // are kdf-fenced; the bar0 window is kdf mmio. also the re-init entry kinit
    // fires after a guard-page crash.
    static bool KdfInit();
    static bool IsDetected();
    static const NVMeControllerInfo& GetInfo();
    // the raw pci config address (bus<<16 | dev<<11 | fn<<8, 0 before probe),
    // for a boot option's device path (installer_disk.cpp).
    static uint32_t PciAddress();
    // the controller's bus / device / function, unpacked for the "PCI" device
    // path node: dev and fn are 31-masked as the node wants. false if unknown.
    static bool PciBusDevFn(uint8_t* bus, uint8_t* dev, uint8_t* fn);

    // block i/o
    static bool Read(uint64_t lba, uint32_t count, void* buffer);
    static bool Write(uint64_t lba, uint32_t count, const void* buffer);
    static bool Flush();
    // hotswap/hold.cpp: straight to the disk, past what waits in memory while a new kernel is on trial
    static bool WriteHeld(uint64_t lba, uint32_t count, const void* buffer);
    static bool ReadRaw(uint64_t lba, uint32_t count, void* buffer);
    static bool FlushHeld();
    // Flush() for a kernel process that holds no lock: it sleeps while the disk works
    static bool FlushSleeping();
    // warm switch (kurono.ws): flush, disable the controller, clear bus
    // master. the ssd keeps its data; WsThaw re-probes and recreates queues.
    //
    static void WsFreeze();
    static void WsThaw();
    // system/suspend.cpp: reads and writes wait from SleepStop until SleepStart is through
    static void SleepStop();
    static void SleepStart();
    static bool FlushNow();
    // panic path: queue locks are taken with a bounded wait and then taken over
    // (their holder is the interrupted context or a halted cpu), and completion
    // waits are short, so a panic flush can never hang the reboot.
    static void SetPanicIo(bool on);
    // the freeze recorder: short waits and an absolute ms deadline for this cpu only
    static void BeginBounded(uint64_t deadline_ms);
    static void EndBounded();

    // when the disk write guard is on, every nvme write must fall inside an allowed lba
    // window. off by default; kurono.diskguard=1 or Settings > Storage turns it on.
    static void SetWriteGuard(bool on);
    // the boot option: -1 none (the Settings switch decides), 0 kurono.diskguard=0
    // (locked off), 1 kurono.diskguard=1 (locked on).
    static void SetGuardPolicy(int p);
    static int  GuardPolicy();
    static bool WriteGuardOn();
    // qemu's virtual controller (model "QEMU..."): the only kind the persist store
    // may use as a raw store from lba 0. a real ssd never is one.
    static bool IsQemu();
    static void SetWriteWindow(uint64_t lba_lo, uint64_t lba_end);
    // optional second writable range (the kfs file next to the log file).
    static void SetWriteWindow2(uint64_t lba_lo, uint64_t lba_end);
    // third writable range: the running vm's disk image (ALPINE.IMG ...).
    static void SetWriteWindow3(uint64_t lba_lo, uint64_t lba_end);
    // fourth range: one kcrash record write at a time (DiskLog::WriteRootExtent), so
    // it never touches the vm window.
    static void SetWriteWindow4(uint64_t lba_lo, uint64_t lba_end);
    // fifth window: a new file in the KURONO root (DiskLog::WriteRootFile). it has its own
    // slot and must not borrow window 3. closing window 3 revokes a running vm's guest disk,
    // and the guest's ext4 then gets EIO the moment a kernel slot is staged.
    static void SetWriteWindow5(uint64_t lba_lo, uint64_t lba_end);
    static bool GetWriteWindow(uint64_t* lba_lo, uint64_t* lba_end);
    // the backup target window. during a backup it allows one more writable range on one
    // chosen device, and end == 0 closes it.
    static void SetBackupWindow(int kind, int id, uint64_t lba_lo, uint64_t lba_end);
    static bool BackupWindowAllows(int kind, int id, uint64_t lba, uint64_t count);
    // never-write ranges, checked before the disk guard whatever its state. an overlapping
    // write is refused and logged, and a slot is lifted only for explicit write-through of the guest.
    static void SetProtectRange(int slot, uint64_t lba_lo, uint64_t lba_end);
    static bool GetProtectRange(int slot, uint64_t* lba_lo, uint64_t* lba_end);
    static bool IsProtected(uint64_t lba, uint64_t count);
    // refusals by the never-write table plus the other-systems table below
    static uint64_t ProtectDenied();
    // every gpt or mbr partition at boot that is not Kurono's own is protected from
    // writes, guard on or off. an unreadable table makes the disk read-only.
    // kurono.foreignwrite=1 turns this off.
    static int  ScanForeign(uint64_t keep_lo, uint64_t keep_end);
    static void ResetForeign();   // forget the table so the next scan reads it again (gpt repair)
    static int  ForeignCount();   // -1 failed (read-only disk)
    static bool ForeignListed(uint64_t lba, uint64_t count);   // the range is another system's: no log, no count
    static void SetForeignLift(uint64_t lo, uint64_t end);   // end <= lo: none
    // a second lift, for the shared ESP an install writes in this same session
    // (installer_disk.cpp): two independent ranges, so the write-through guest and
    // that one ESP can both be open at once. same rules, end <= lo clears.
    static void SetForeignLift2(uint64_t lo, uint64_t end);
    // a lift keyed by volume (DESIGN-volumes 4.8): the datafs data volume holds its
    // own slot, so it never steals the My Linux lift above and both can be open at
    // once. vol_id 0 is refused; end <= lo clears that volume's slot.
    static void SetForeignLiftVol(uint32_t vol_id, uint64_t lo, uint64_t end);
    static bool IsForeign(uint64_t lba, uint64_t count);
    // the LKL write grant (linux/klkl_mount.cpp): while `task` runs one write of
    // its partition's LKL server, [lo, end) skips the foreign and protect lists.
    // keyed by the writing task, so no other writer passes through it. slot =
    // the cpu it was set on (< SMP_MAX_CPUS); end <= lo clears.
    static void SetTaskBypass(int slot, void* task, uint64_t lo, uint64_t end);
    static uint64_t GuardDenied();
    // true while any read/write is in flight (the boot-log hook backs off).
    static bool Busy();

    static uint64_t GetCapacityLBA();
    static uint32_t GetLBASize();
    static uint32_t GetMaxTransferBlocks();
    // max bytes one Read/Write command can move (one prp-list page, ~2mb).
    static uint32_t MaxTransferBytes();

    // admin operations
    static bool Identify();
    static bool CreateIOQueues();

    // statistics
    static uint64_t GetReadCount();
    static uint64_t GetWriteCount();
    static uint64_t GetBytesRead();
    static uint64_t GetBytesWritten();

    static void DumpInfo(char* out, int max_len);
    // kurono.freezetest=5 only: the task hangs inside the nvme driver
    static void FreezeTestHang();

private:
    static bool detected;
    static NVMeControllerInfo info;
    static volatile uint8_t* bar0;
    static NVMeQueuePair admin_queue;
    static NVMeQueuePair io_queues[NVME_MAX_QUEUES];
    static int io_queue_count;

    static uint64_t read_count, write_count;
    static uint64_t bytes_read, bytes_written;

    static uint32_t ReadReg(uint32_t offset);
    static void WriteReg(uint32_t offset, uint32_t val);
    static uint64_t ReadReg64(uint32_t offset);
    static void WriteReg64(uint32_t offset, uint64_t val);

    static bool WaitReady(bool expected, int timeout_ms);
    static bool SubmitAdminCmd(NVMeSQE* cmd, NVMeCQE* result);
    static bool SubmitIOCmd(int qid, NVMeSQE* cmd, NVMeCQE* result);
    static void RingDoorbell(NVMeQueuePair* qp);
    static bool PollCompletion(NVMeQueuePair* qp, NVMeCQE* result);
    // consume stale completions before a submit (see nvme.cpp).
    static bool DrainStale(NVMeQueuePair* qp);
    // cq head doorbell, deferred: one mmio exit per completion is the largest
    // per-command cost in qemu; the host may batch the head update as long as
    // the ring never looks full (see nvme.cpp).
    static void RingCq(NVMeQueuePair* qp);

    // a read or write spanning many chunks posts a batch of commands, rings the doorbell
    // once and reaps them together. the bounced variant does the same through a heap bounce.
    static bool SubmitBounced(int qid, uint8_t op, uint64_t lba, uint32_t count, uint8_t* buffer);
    static bool SubmitIOBatch(int qid, uint8_t opcode, uint64_t lba,
                              uint32_t count, uint8_t* buffer);
    // reap exactly `n` completions off qp (any order), returning false on any
    // error/timeout. used by SubmitIOBatch after a batched doorbell ring.
    static bool ReapCompletions(NVMeQueuePair* qp, int n);
};
