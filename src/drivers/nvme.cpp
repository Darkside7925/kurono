//  kurono os - nvme block device driver implementation
//  pcie nvme 1.4 ssd support with admin + i/o queues
#include "../hotswap/hotswap.h"
#include "../hotswap/hold.h"
#include "timer.h"
#include "../hyper/load.h"
#include "nvme.h"
#include "../kernel/kimage.h"   // direct-map/heap pointers -> phys
#include "../hal/hal.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"   // page-aligned dma memory for the admin/io queues
#include "../kernel/vmm.h"   // identity-map the high 64-bit bar before touching it
#include "../kernel/kdf.h"   // kdf-sandboxed dma/mmio: guard-fenced queues + bar
#include "../kernel/kimage.h"  // high-half kernel: a .bss/.data buffer's phys is not its va
#include "../kernel/irp.h"   // register nvme as an irp block device (executive i/o)
#include "../drivers/serial.h"
#include "../proc/smp.h"     // one i/o queue per cpu core; route by calling cpu
#include "../proc/spinlock.h"  // serialize cores that share an sq when cpus > queues
#include "../system/suspend.h"
#include "../proc/scheduler.h" // wall-clock NowMs for the controller ready wait
#include "../drivers/timer.h"  // GetRealMs64: tsc ms clock, valid before interrupts
#include <string.h>
#include "diskguard.h"
#include "disklog.h"   // live usb stick: no writes to any real disk
#include "../kernel/pci.h"   // locked pci config access
#include "foreign_parts.h"   // the other systems' partitions, never written
#include "../system/ui_config.h"   // disk.guard, the Settings switch
#include "../system/kos.h"         // Kos::Cmdline for the cq-doorbell A/B knob

static volatile bool g_nvme_is_qemu = true;   // set by Identify

// kurono.nvme.cqring=0 rings the completion-queue head doorbell after every completion.
// the default defers it (see RingCq). the switch stays as an A/B knob, because deferring
// changes latency and has to be measured against the other setting on the same host.
static bool g_cq_ring_each = false;

// whole-token match, the same rules as the kernel's boot_has_token.
static bool nvme_token(const char* cl, const char* key) {
    if (!cl || !key) return false;
    int kl = 0;
    while (key[kl]) kl++;
    for (const char* p = cl; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        int i = 0;
        while (i < kl && p[i] == key[i]) i++;
        if (i == kl && (p[i] == 0 || p[i] == ' ' || p[i] == '\t')) return true;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    return false;
}

// nvme is the first driver moved into the kernel driver framework. its dma buffers
// come from the framework in a guard-fenced window, so an overrun hits a guard page
// and the crash path instead of corrupting a neighbour.
static void nvme_check_prp(const char* op, uint64_t prp1, uint64_t prp2, uint32_t bytes);

//  the driver runs its init inside KDF::Start's crash sandbox.
namespace {
int g_nvme_kdf_id = -1;   // kdf driver id for "nvme", set in NVMe::Init
uint32_t g_nvme_pci_addr = 0;   // cf8 address of the nvme function

// physical address of a kdf-fenced dma buffer for controller programming. all
// nvme dma buffers are kdf regions, so this resolves them; falls back to the
// identity assumption (phys==va) only for a non-kdf pointer, which shouldn't
// happen post-migration but keeps a stray caller safe.
inline uint64_t dma_phys(const void* va) {
    uint64_t p = KDF::PhysOf((void*)(uintptr_t)va);
    // a caller buffer inside the kernel image (a static sector cache, a .bss
    // array) has a high-half va since the kernel moved: translate it; heap and
    // pmm memory stay identity (KernelPhysOf returns them unchanged).
    return p ? p : KernelPhysOf(va);
}

//  irp dispatch routine for the "nvme0" block device: routes read/write/flush
//  irps from the executive to NVMe's block i/o. completes synchronously (the
//  controller path polls), so it sets status+info and returns. this makes the
//  IRP + KExec::IO path a REAL working route to storage, not just a stub.
int32_t nvme_irp_dispatch(IRP::Irp* irp) {
    switch (irp->major) {
        case IRP::IRP_MJ_READ: {
            bool ok = NVMe::Read(irp->lba, irp->count, irp->buffer);
            irp->status = ok ? IRP::IRP_SUCCESS : IRP::IRP_EIO;
            irp->info   = ok ? irp->count * NVMe::GetLBASize() : 0;
            return irp->status;
        }
        case IRP::IRP_MJ_WRITE: {
            bool ok = NVMe::Write(irp->lba, irp->count, irp->buffer);
            irp->status = ok ? IRP::IRP_SUCCESS : IRP::IRP_EIO;
            irp->info   = ok ? irp->count * NVMe::GetLBASize() : 0;
            return irp->status;
        }
        case IRP::IRP_MJ_FLUSH: {
            bool ok = NVMe::Flush();
            irp->status = ok ? IRP::IRP_SUCCESS : IRP::IRP_EIO;
            irp->info   = 0;
            return irp->status;
        }
        default:
            irp->status = IRP::IRP_EINVAL;
            return IRP::IRP_EINVAL;
    }
}
}  // namespace

bool              NVMe::detected        = false;
NVMeControllerInfo NVMe::info           = {};
volatile uint8_t* NVMe::bar0            = nullptr;
NVMeQueuePair     NVMe::admin_queue     = {};
NVMeQueuePair     NVMe::io_queues[NVME_MAX_QUEUES] = {};
int               NVMe::io_queue_count  = 0;
static int g_sleep_q = -1;   // the i/o queue of FlushSleeping
uint64_t          NVMe::read_count      = 0;
uint64_t          NVMe::write_count     = 0;
uint64_t          NVMe::bytes_read      = 0;
uint64_t          NVMe::bytes_written   = 0;

// one lock per i/o queue. when there are more cpus than queues, several share a queue
// and would corrupt tail, doorbell and completion ring. the lock covers submit, ring and reap.
static Spinlock g_io_q_lock[NVME_MAX_QUEUES];

// the doorbell stride in bytes, read from the controller at init. qemu reports the
// minimum 4-byte stride, while a real controller may space doorbells much further apart.
static uint32_t g_doorbell_stride = 4;
static inline uint32_t doorbell_off(uint16_t qid, bool cq) {
    return NVME_REG_SQ0TDBL + ((uint32_t)qid * 2u + (cq ? 1u : 0u)) * g_doorbell_stride;
}

// the queue depth actually used. the controller may advertise fewer entries than the
// driver's buffer cap, so the depth is clamped at init.
static uint32_t g_queue_depth = NVME_QUEUE_DEPTH;

//  register access

uint32_t NVMe::ReadReg(uint32_t offset) {
    if (!bar0) return 0;
    return *(volatile uint32_t*)(bar0 + offset);
}

void NVMe::WriteReg(uint32_t offset, uint32_t val) {
    if (!bar0) return;
    *(volatile uint32_t*)(bar0 + offset) = val;
}

uint64_t NVMe::ReadReg64(uint32_t offset) {
    if (!bar0) return 0;
    uint32_t lo = ReadReg(offset);
    uint32_t hi = ReadReg(offset + 4);
    return ((uint64_t)hi << 32) | lo;
}

void NVMe::WriteReg64(uint32_t offset, uint64_t val) {
    WriteReg(offset, (uint32_t)(val & 0xFFFFFFFF));
    WriteReg(offset + 4, (uint32_t)(val >> 32));
}

// a second bring-up (after sleep) takes the memory of the first: kdf gives a driver only so
// many regions, and the third sleep found no room for its queues.
static void* g_ring_mem[NVME_MAX_QUEUES + 1][2];
static void* ring_mem(uint32_t q, int which, uint64_t bytes) {
    if (!g_ring_mem[q][which]) g_ring_mem[q][which] = KDF::AllocDMA(bytes);
    return g_ring_mem[q][which];
}
static void* bar_window(uint64_t phys) {
    static uint64_t s_phys = 0;
    static void* s_win = nullptr;
    if (!s_win || s_phys != phys) { s_win = KDF::MapMMIO(phys, 0x10000ULL); s_phys = phys; }
    return s_win;
}

//  init - pci probe + controller enable
//
//  KdfInit is the real init body; it runs INSIDE the kdf crash sandbox (NVMe::Init
//  registers the "nvme" kdf driver and calls KDF::Start, which invokes this via
//  RunGuarded). all dma buffers are obtained via KDF::AllocDMA so they are
//  guard-fenced, and the bar0 register window via KDF::MapMMIO.
bool NVMe::KdfInit() {
    if (HotSwap::Break("nodisk")) return false;   // a test
    SerialLogger::Log("[NVMe] Scanning PCI for NVMe controllers...\r\n");

    // scan every pci bus for an nvme controller; real disks sit on secondary buses.
    for (int bus = 0; bus < 256; bus++)
    for (int dev = 0; dev < 32; dev++) {
        for (int func = 0; func < 8; func++) {
            uint32_t addr = (1u << 31) | ((uint32_t)bus << 16) | (dev << 11) | (func << 8);
            if (func == 0) {   // empty slot: skip the other 7 functions
                if ((PCI::Read32Raw(addr) & 0xFFFF) == 0xFFFF) break;
            }
            uint32_t class_reg = PCI::Read32Raw(addr | 0x08); // class/subclass register
            uint8_t base_class = (class_reg >> 24) & 0xFF;
            uint8_t sub_class  = (class_reg >> 16) & 0xFF;
            uint8_t prog_if    = (class_reg >> 8) & 0xFF;

            if (base_class == 0x01 && sub_class == 0x08 && prog_if == 0x02) {
                // found nvme controller
                uint32_t bar0_val = PCI::Read32Raw(addr | 0x10); // bar0
                uint64_t bar_addr = (uint64_t)(bar0_val & ~0xFu);
                // 64-bit memory bar (type bits 10b): the high 32 bits live in bar1.
                // qemu places the nvme bar above 4gb under -m 4G, so reading only
                // bar0 yields a null base (0x...04 = type bits, base 0) and every
                // register read returns 0 -> "version 0.0.0" + enable timeout.
                if (((bar0_val >> 1) & 0x3) == 0x2) {
                    uint32_t bar1_val = PCI::Read32Raw(addr | 0x14); // bar1 (high 32 bits)
                    bar_addr |= ((uint64_t)bar1_val << 32);
                }
                // map the bar's 64kb register window through the driver framework as guard-fenced
                // uncached mmio, so an access past it faults instead of touching unrelated mmio.
                void* bar_win = bar_window(bar_addr);
                if (!bar_win) {
                    SerialLogger::Log("[NVMe] FATAL: KDF::MapMMIO(bar) failed\r\n");
                    return false;
                }
                bar0 = (volatile uint8_t*)bar_win;
                g_nvme_pci_addr = addr;   // for WsFreeze bus-master clear

                SerialLogger::Log("[NVMe] Controller found at PCI ");
                SerialLogger::LogDec(bus); SerialLogger::Log(":");
                SerialLogger::LogDec(dev); SerialLogger::Log(".");
                SerialLogger::LogDec(func);
                SerialLogger::Log(" BAR0=");
                SerialLogger::LogHex(bar0_val);
                SerialLogger::Log("\r\n");

                // enable bus mastering + memory space (the controller needs bus
                // master to dma the queues; without it commands never complete
                // even though CSTS.RDY=1).
                uint32_t cmd = PCI::Read32Raw(addr | 0x04);
                cmd |= (1 << 1) | ((Hyper::Active() || HotSwap::Warm()) ? 0 : 1 << 2);    // memory space. under the hypervisor: the bus itself once the controller is stopped, it may still hold the rings of a kurono before
                PCI::Write32Raw(addr | 0x04, cmd);

                detected = true;

                // diag: controller capabilities - MQES (max queue entries-1),
                // DSTRD (doorbell stride), TO (enable timeout, 500ms units). a
                // depth > MQES+1 or a non-zero DSTRD breaks our hardcoded queue
                // depth / doorbell offsets.
                uint64_t cap = ReadReg64(NVME_REG_CAP);
                // dstrd = 0-based log2 of the doorbell stride: 4 bytes << dstrd.
                // use the controller's value for every doorbell write below (a
                // real controller may use 8/16/... bytes). cap the shift so a
                // bogus field can never overflow the offset math.
                uint32_t dstrd = (uint32_t)((cap >> 32) & 0xF);
                if (dstrd > 6) dstrd = 6;                 // max sane stride: 4 << 6 = 256 B
                g_doorbell_stride = 4u << dstrd;
                // clamp the queue depth to CAP.MQES + 1 (the controller's guaranteed
                // max), never above our buffer cap. AQA and every Create CQ/SQ below
                // use g_queue_depth, so a controller that reports < 64 entries gets a
                // legal depth instead of a rejected command. at least 2 (a ring of 1
                // cannot distinguish full from empty).
                uint32_t mqes = (uint32_t)(cap & 0xFFFF) + 1u;
                g_queue_depth = (mqes < NVME_QUEUE_DEPTH) ? mqes : NVME_QUEUE_DEPTH;
                if (g_queue_depth < 2) g_queue_depth = 2;
                SerialLogger::Log("[NVMe] CAP MQES=");
                SerialLogger::LogDec((int)(cap & 0xFFFF));
                SerialLogger::Log(" (queue depth ");
                SerialLogger::LogDec((int)g_queue_depth);
                SerialLogger::Log(") DSTRD="); SerialLogger::LogDec((int)((cap >> 32) & 0xF));
                SerialLogger::Log(" (doorbell stride ");
                SerialLogger::LogDec((int)g_doorbell_stride);
                SerialLogger::Log(" B) TO="); SerialLogger::LogDec((int)((cap >> 24) & 0xFF));
                SerialLogger::Log("\r\n");

                // the controller's page size is 4 KiB, which is only legal when its minimum page size
                // is that too. a controller that needs a larger page is refused loudly rather than left to hang.
                uint32_t mpsmin = (uint32_t)((cap >> 48) & 0xF);
                uint32_t mpsmax = (uint32_t)((cap >> 52) & 0xF);
                SerialLogger::Log("[NVMe] MPS min="); SerialLogger::LogDec((int)(1u << (12 + mpsmin)));
                SerialLogger::Log("B max="); SerialLogger::LogDec((int)(1u << (12 + mpsmax)));
                SerialLogger::Log("B\r\n");
                if (mpsmin != 0) {
                    SerialLogger::Log("[dmacheck] nvme CAP.MPSMIN=");
                    SerialLogger::LogDec((int)mpsmin);
                    SerialLogger::Log(" needs pages >4 KiB: this driver only drives 4 KiB (CC.MPS=0)\r\n");
                    detected = false;
                    return false;
                }

                // read version
                uint32_t vs = ReadReg(NVME_REG_VS);
                SerialLogger::Log("[NVMe] Version: ");
                SerialLogger::LogDec((vs >> 16) & 0xFFFF);
                SerialLogger::Log(".");
                SerialLogger::LogDec((vs >> 8) & 0xFF);
                SerialLogger::Log(".");
                SerialLogger::LogDec(vs & 0xFF);
                SerialLogger::Log("\r\n");

                // disable controller first
                WriteReg(NVME_REG_CC, 0);
                WaitReady(false, 5000);
                if ((Hyper::Active() || HotSwap::Warm())) {
                    PCI::Write32Raw(addr | 0x04, PCI::Read32Raw(addr | 0x04) | (1 << 2));
                }

                // set up admin queues (depth clamped to CAP.MQES + 1 above)
                admin_queue.depth = (uint16_t)g_queue_depth;
                admin_queue.sq_tail = 0;
                admin_queue.cq_head = 0;
                admin_queue.cq_phase = 1;
                admin_queue.qid = 0;
                admin_queue.cq_unrung = 0;

                // the admin sq/cq must be 4kb page-aligned for the controller's
                // dma engine. KDF::AllocDMA returns page-aligned, physically-
                // contiguous frames fenced by guard pages; the buffer is zeroed.
                // the controller is programmed with KDF::PhysOf (dma_phys), not the
                // fenced higher-half va.
                admin_queue.sq = (NVMeSQE*)ring_mem(0, 0, sizeof(NVMeSQE) * NVME_QUEUE_DEPTH);
                admin_queue.cq = (NVMeCQE*)ring_mem(0, 1, sizeof(NVMeCQE) * NVME_QUEUE_DEPTH);
                if (admin_queue.sq) memset(admin_queue.sq, 0, sizeof(NVMeSQE) * NVME_QUEUE_DEPTH);
                if (admin_queue.cq) memset(admin_queue.cq, 0, sizeof(NVMeCQE) * NVME_QUEUE_DEPTH);

                // program admin queue base addresses (physical, via kdf)
                WriteReg(NVME_REG_AQA, ((g_queue_depth - 1) << 16) | (g_queue_depth - 1));
                WriteReg64(NVME_REG_ASQ, dma_phys(admin_queue.sq));
                WriteReg64(NVME_REG_ACQ, dma_phys(admin_queue.cq));

                // configure and enable controller
                uint32_t cc = NVME_CC_EN | NVME_CC_CSS_NVM | NVME_CC_IOSQES | NVME_CC_IOCQES;
                WriteReg(NVME_REG_CC, cc);

                if (WaitReady(true, 5000)) {
                    SerialLogger::Log("[NVMe] Controller enabled\r\n");
                    Identify();
                    CreateIOQueues();
                    // expose nvme as an irp block device so the executive (KExec::IO)
                    // + any irp-stacked driver can reach storage through the
                    // structured i/o path. idempotent across re-inits.
                    if (io_queue_count > 0)
                        IRP::RegisterDevice("nvme0", nvme_irp_dispatch);
                } else {
                    SerialLogger::Log("[NVMe] Controller enable timeout\r\n");
                }

                return detected;
            }
        }
    }

    SerialLogger::Log("[NVMe] No NVMe controller found\r\n");
    return false;
}

//  public entry: register "nvme" with kdf (once) and bring it up inside the kdf
//  crash sandbox. on the FIRST call this also registers the driver; on a kinit
//  restart after a guard-page crash, kinit calls KDF::Start("nvme") which re-runs
//  KdfInit through this same RunGuarded path. resets the per-controller state so
//  a re-init re-probes cleanly.
static uint16_t g_q_stale[NVME_MAX_QUEUES + 2];
bool NVMe::Init() {
    // reset state so a (re-)init starts from a known-clean slate.
    // the queues are made new and the controller is reset: what it still owed on the old ones never comes,
    // and waiting for it refused every request on that queue until a restart
    for (auto& q : g_q_stale) q = 0;
    detected = false;
    bar0 = nullptr;
    io_queue_count = 0;
    for (int q = 0; q < NVME_MAX_QUEUES; q++) {
        io_queues[q].sq = nullptr;
        io_queues[q].cq = nullptr;
    }
    admin_queue.sq = nullptr;
    admin_queue.cq = nullptr;
    admin_queue.cq_unrung = 0;
    // defaults until the controller reports CAP; a re-init re-reads both.
    g_doorbell_stride = 4;
    g_queue_depth = NVME_QUEUE_DEPTH;
    g_cq_ring_each = nvme_token(Kos::Cmdline(), "kurono.nvme.cqring=0");
    SerialLogger::Log(g_cq_ring_each
        ? "[NVMe] cq head doorbell: every completion (kurono.nvme.cqring=0)\r\n"
        : "[NVMe] cq head doorbell: deferred (see RingCq)\r\n");

    if (g_nvme_kdf_id < 0)
        g_nvme_kdf_id = KDF::RegisterDriver("nvme", &NVMe::KdfInit);
    if (g_nvme_kdf_id < 0) {
        // kdf unavailable: fall back to a direct, unsandboxed init so storage still works.
        SerialLogger::Log("[NVMe] KDF unavailable; running unsandboxed init\r\n");
        return KdfInit();
    }
    // KDF::Start runs KdfInit inside RunGuarded (crash sandbox + active-driver
    // attribution for AllocDMA/MapMMIO). returns true if it initialized cleanly.
    //
    bool ok = KDF::Start(g_nvme_kdf_id);
    return ok && detected;
}

bool NVMe::WaitReady(bool expected, int timeout_ms) {
    // the wait is wall-clock, not an iteration count, because a real ssd can take far
    // longer than qemu to come up. the clock is the tsc, since the scheduler tick is
    // unreliable early in boot.
    uint64_t to = (ReadReg64(NVME_REG_CAP) >> 24) & 0xFF;
    uint64_t limit = (uint64_t)timeout_ms;
    if (to * 500 > limit) limit = to * 500;
    uint64_t t0 = Timer::GetRealMs64();
    for (uint64_t i = 0; i < limit * 2000ull; i++) {
        uint32_t csts = ReadReg(NVME_REG_CSTS);
        if (!!(csts & NVME_CSTS_RDY) == expected) return true;
        if (csts == 0xFFFFFFFFu) return false;           // device gone / bar unmapped
        if (Timer::GetRealMs64() - t0 >= limit) break;
        for (volatile int j = 0; j < 1000; j++) {}
    }
    SerialLogger::Log("[NVMe] WaitReady timeout, wanted RDY=");
    SerialLogger::LogDec(expected ? 1 : 0);
    SerialLogger::Log(" after "); SerialLogger::LogDec((int)limit); SerialLogger::Log(" ms\r\n");
    return false;
}

bool NVMe::IsDetected() { return detected; }
const NVMeControllerInfo& NVMe::GetInfo() { return info; }
uint64_t NVMe::GetCapacityLBA() { return info.total_capacity_lba; }
uint32_t NVMe::GetLBASize() { return info.lba_size ? info.lba_size : 512; }
uint32_t NVMe::GetMaxTransferBlocks() { return info.max_transfer_size ? info.max_transfer_size : 256; }
uint64_t NVMe::GetReadCount() { return read_count; }
uint64_t NVMe::GetWriteCount() { return write_count; }
uint64_t NVMe::GetBytesRead() { return bytes_read; }
uint64_t NVMe::GetBytesWritten() { return bytes_written; }

//  admin: identify

bool NVMe::Identify() {
    if (!detected || !admin_queue.sq) return false;

    // page-aligned: this is the prp1 dma target for IDENTIFY (a 4kb transfer),
    // which the controller requires page-aligned. kdf-fenced.
    uint8_t* id_buf = (uint8_t*)KDF::AllocDMA(4096);
    if (!id_buf) return false;
    memset(id_buf, 0, 4096);

    NVMeSQE cmd = {};
    cmd.opcode = NVME_ADM_IDENTIFY;
    cmd.nsid = 0;
    cmd.prp1 = dma_phys(id_buf);  // physical (kdf)
    nvme_check_prp("identify-ctrl", cmd.prp1, 0, 4096);
    cmd.cdw10 = NVME_ID_CNS_CTRL; // identify controller

    NVMeCQE result = {};
    if (!SubmitAdminCmd(&cmd, &result)) {
        // kdf-owned buffer: it is reclaimed when the driver is torn down /
        // quarantined; we just drop the reference on the error path.
        return false;
    }

    // parse controller identity
    for (int i = 0; i < 20; i++) info.serial[i] = (char)id_buf[4 + i];
    info.serial[20] = 0;
    for (int i = 0; i < 40; i++) info.model[i] = (char)id_buf[24 + i];
    info.model[40] = 0;
    for (int i = 0; i < 8; i++) info.firmware[i] = (char)id_buf[64 + i];
    info.firmware[8] = 0;
    // the controller's maximum transfer size is in its identify data, where 0 means no
    // limit. keep 0 for unlimited, clamp the shift, and treat absurd values as unlimited.
    uint8_t mdts = id_buf[77];
    info.max_transfer_size = (mdts == 0) ? 0u : ((mdts < 31) ? (1u << mdts) : 0u);
    info.num_namespaces = *(uint32_t*)(id_buf + 516);
    info.detected = true;
    SerialLogger::Log("[NVMe] MDTS ");
    if (info.max_transfer_size == 0) {
        SerialLogger::Log("unlimited (one command capped at the 2 MiB prp list)\r\n");
    } else {
        SerialLogger::LogDec((int)(info.max_transfer_size * 4u));
        SerialLogger::Log(" KiB per command\r\n");
    }

    SerialLogger::Log("[NVMe] Model: ");
    SerialLogger::Log(info.model);
    SerialLogger::Log("\r\n");

    // qemu's virtual controller or a real one. the write guard is off by default for
    // a real controller (see diskguard.h); this only decides whether the persist
    // store may use a blank disk as its raw store (qemu test disks only, never a real ssd).
    {
        const char q[4] = { 'Q', 'E', 'M', 'U' };
        bool is_qemu = true;
        for (int i = 0; i < 4; i++) if (info.model[i] != q[i]) { is_qemu = false; break; }
        g_nvme_is_qemu = is_qemu;
        // the deferred cq head doorbell is only on by default under qemu. on the ext4 base it
        // gives no measurable win, and a default must not change how a real disk is driven. a
        // real controller rings after every completion unless kurono.nvme.cqring=1 is set.
        if (!is_qemu && !g_cq_ring_each && !nvme_token(Kos::Cmdline(), "kurono.nvme.cqring=1")) {
            g_cq_ring_each = true;
            SerialLogger::Log("[NVMe] cq head doorbell: every completion (real controller; kurono.nvme.cqring=1 defers)\r\n");
        }
        if (!is_qemu)
            SerialLogger::Log(NVMe::WriteGuardOn() ? "[diskguard] real nvme controller, write guard ON\r\n"
                                                   : "[diskguard] real nvme controller, write guard off (kurono.diskguard=1 or Settings > Storage turn it on)\r\n");
    }

    // now identify namespace 1 to get capacity
    memset(id_buf, 0, 4096);
    cmd = {};
    cmd.opcode = NVME_ADM_IDENTIFY;
    cmd.nsid = 1;
    cmd.prp1 = dma_phys(id_buf);  // physical (kdf)
    cmd.cdw10 = NVME_ID_CNS_NS;

    if (SubmitAdminCmd(&cmd, &result)) {
        info.total_capacity_lba = *(uint64_t*)(id_buf + 0);
        uint8_t lba_format_idx = id_buf[26] & 0x0F;
        uint32_t lbaf = *(uint32_t*)(id_buf + 128 + lba_format_idx * 4);
        // LBADS is on-disk; `1u << n` is UB for n >= 32, and an implausible size
        // would skew every block calc. clamp the shift and fall back to 512 for
        // anything outside the sane 512..4096 range.
        uint32_t lbads = (lbaf >> 16) & 0xFF;
        uint32_t sz = (lbads < 31) ? (1u << lbads) : 0u;
        info.lba_size = (sz >= 512 && sz <= 4096) ? sz : 512u;

        SerialLogger::Log("[NVMe] Capacity: ");
        SerialLogger::LogHex((uint32_t)(info.total_capacity_lba >> 32));
        SerialLogger::LogHex((uint32_t)(info.total_capacity_lba & 0xFFFFFFFF));
        SerialLogger::Log(" LBAs @ ");
        SerialLogger::LogDec(info.lba_size);
        SerialLogger::Log(" bytes\r\n");
    }

    // release the one-shot identify scratch back to kdf (unmaps + frees its
    // frames + reclaims the region slot).
    KDF::FreeDMA(id_buf);
    return true;
}

bool NVMe::CreateIOQueues() {
    // layer 1: create ONE i/o queue pair PER cpu core (qid 1..N), so each core
    // can submit on its own queue without contending on a shared doorbell/ring.
    // negotiate the queue count with the controller first (set features 0x07),
    // then create cq+sq per queue. routing is by SMP::CpuIndex() in Read/Write.
    //
    uint32_t want = SMP::CpuCount() + 1;   // one for FlushSleeping
    if (want < 1) want = 1;
    if (want > NVME_MAX_QUEUES) want = NVME_MAX_QUEUES;

    // set features: number of queues. cdw11 = (ncqr<<16)|nsqr, 0-based counts.
    // the controller returns the GRANTED count in the completion result; honor
    // it so we never create more queues than allocated.
    NVMeSQE sf = {}; NVMeCQE sfr = {};
    sf.opcode = NVME_ADM_SET_FEAT;
    sf.cdw10  = 0x07;                                   // number of queues
    sf.cdw11  = ((want - 1) << 16) | (want - 1);        // request want sq + want cq
    uint32_t granted = want;
    if (SubmitAdminCmd(&sf, &sfr)) {
        uint32_t nsq = (sfr.result & 0xFFFF) + 1;
        uint32_t ncq = ((sfr.result >> 16) & 0xFFFF) + 1;
        uint32_t g = nsq < ncq ? nsq : ncq;
        if (g >= 1 && g < want) granted = g;            // controller gave us fewer
    }
    if (granted > NVME_MAX_QUEUES) granted = NVME_MAX_QUEUES;

    io_queue_count = 0;
    for (uint32_t i = 0; i < granted; i++) {
        NVMeQueuePair* qp = &io_queues[i];
        uint16_t qid = (uint16_t)(i + 1);
        qp->depth = (uint16_t)g_queue_depth;
        qp->sq_tail = 0; qp->cq_head = 0; qp->cq_phase = 1; qp->qid = qid;
        qp->cq_unrung = 0;

        // page-aligned for the controller dma engine, same as the admin queues,
        // now kdf-fenced (guard pages around each ring). buffers stay at the
        // compile-time cap; the controller only sees g_queue_depth entries.
        qp->sq = (NVMeSQE*)ring_mem(i + 1, 0, sizeof(NVMeSQE) * NVME_QUEUE_DEPTH);
        qp->cq = (NVMeCQE*)ring_mem(i + 1, 1, sizeof(NVMeCQE) * NVME_QUEUE_DEPTH);
        if (!qp->sq || !qp->cq) break;
        memset(qp->sq, 0, sizeof(NVMeSQE) * NVME_QUEUE_DEPTH);
        memset(qp->cq, 0, sizeof(NVMeCQE) * NVME_QUEUE_DEPTH);

        // create cq first, then sq. queue bases are physical (via kdf).
        NVMeSQE cmd = {}; NVMeCQE result = {};
        cmd.opcode = NVME_ADM_CREATE_CQ;
        cmd.prp1 = dma_phys(qp->cq);
        cmd.cdw10 = ((g_queue_depth - 1) << 16) | qid;
        cmd.cdw11 = 1; // physically contiguous (no interrupts: we poll)
        if (!SubmitAdminCmd(&cmd, &result)) break;

        cmd = {}; result = {};
        cmd.opcode = NVME_ADM_CREATE_SQ;
        cmd.prp1 = dma_phys(qp->sq);
        cmd.cdw10 = ((g_queue_depth - 1) << 16) | qid;
        cmd.cdw11 = ((uint32_t)qid << 16) | 1; // bind to its own cq, contiguous
        if (!SubmitAdminCmd(&cmd, &result)) break;

        io_queue_count++;
    }
    if (io_queue_count == 0) { SerialLogger::Log("[NVMe] FAILED to create any i/o queue\r\n"); return false; }
    g_sleep_q = (io_queue_count == (int)want && io_queue_count > 1) ? io_queue_count - 1 : -1;

    SerialLogger::Log("[NVMe] "); SerialLogger::LogDec(io_queue_count);
    SerialLogger::Log(" i/o queue pair(s) created (one per cpu core, QID=1..");
    SerialLogger::LogDec(io_queue_count); SerialLogger::Log(")\r\n");
    return true;
}

//  command submission

bool NVMe::SubmitAdminCmd(NVMeSQE* cmd, NVMeCQE* result) {
    if (!admin_queue.sq || !admin_queue.cq) return false;

    uint16_t tail = admin_queue.sq_tail;
    admin_queue.sq[tail] = *cmd;
    admin_queue.sq[tail].command_id = tail;
    admin_queue.sq_tail = (tail + 1) % admin_queue.depth;

    // the controller fetches the sqe by dma once it sees the doorbell; a
    // compiler barrier keeps the sqe stores above from being sunk past the
    // volatile doorbell store (volatile orders only against other volatile
    // accesses). usb.cpp and e1000 already do this.
    __asm__ __volatile__("" ::: "memory");
    // ring sq doorbell
    WriteReg(doorbell_off(admin_queue.qid, false), admin_queue.sq_tail);

    return PollCompletion(&admin_queue, result);
}

// a slow command must not be given up on early: linux waits 30 s by default, and so does CqWait
// below (the spins alone were 3 s on a fast cpu: one pause of a busy ssd and the data volume
// went read-only until the restart). a completion that arrives after we gave up stays in the cq, and the next
// command would take it as its own and return before its data landed, leaving the queue off
// by one for good. so count what we abandoned and consume it before the next submit.
static const int NVME_CQ_SPINS_NORMAL = 50000000;
// NVMe::SetPanicIo: short completion waits on the panic path (about 0.2 s), so a
// wedged controller cannot keep the machine from rebooting.
static volatile bool g_panic_io = false;
// the freeze recorder writes one record while the machine lives on: its cpu alone gets short
// waits and a deadline, and never takes a queue from a holder that is alive. with the panic
// switch every other command in flight gave up too, a journal commit among them.
static volatile uint32_t g_bound_cpu = 0;        // cpu index + 1, 0 = nobody
static volatile uint64_t g_io_deadline_ms = 0;
void NVMe::BeginBounded(uint64_t deadline_ms) {
    __atomic_store_n(&g_io_deadline_ms, deadline_ms, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bound_cpu, SMP::CpuIndex() + 1u, __ATOMIC_RELEASE);
}
void NVMe::EndBounded() { __atomic_store_n(&g_bound_cpu, 0u, __ATOMIC_RELEASE); }
static inline bool nvme_bounded_here() {
    const uint32_t c = __atomic_load_n(&g_bound_cpu, __ATOMIC_ACQUIRE);
    return __builtin_expect(c != 0, 0) && c == SMP::CpuIndex() + 1u;
}
// checked only in the wait loops and at a coarse stride, so the normal path pays nothing
static inline bool nvme_deadline_passed() {
    return nvme_bounded_here() && Timer::GetRealMs64() >= __atomic_load_n(&g_io_deadline_ms, __ATOMIC_RELAXED);
}
#define NVME_CQ_SPINS (g_panic_io || nvme_bounded_here() ? 2000000 : NVME_CQ_SPINS_NORMAL)
void NVMe::SetPanicIo(bool on) { g_panic_io = on; }
// how long to look for a completion: 30 s by the clock for an i/o queue. the spins are the
// lower bound (and the only one for the admin queue, on the panic path and for a queue that has
// given up on a command already), and end it when the clock stands still.
struct CqWait {
    int spins = 0, rounds = 0;
    const int most = NVME_CQ_SPINS;
    const bool clocked;
    const uint64_t t0;
    explicit CqWait(bool long_wait) : clocked(long_wait && !g_panic_io && !nvme_bounded_here()), t0(clocked ? Timer::GetRealMs64() : 0) {}
    bool more() {
        if (++spins < most) return true;
        if (!clocked || g_panic_io) return false;
        const uint64_t gone = Timer::GetRealMs64() - t0;
        if (gone >= 30000u || (!gone && ++rounds >= 40)) return false;   // 40 looks at a clock that stands still
        spins = most - most / 16;   // look at the clock again soon
        return true;
    }
};

// the i/o queue lock, with the panic exception: a bare Lock() whose holder was
// the context the panic interrupted (or a cpu the panic halted) spins forever,
// and the panic never reached its disk log flush or its reboot. on the panic path
// wait ~250 ms, then take the queue over.
class IoQueueGuard {
public:
    explicit IoQueueGuard(Spinlock& l) : l_(&l) {
        if (nvme_bounded_here()) {
            while (!(ok_ = l_->TryLock()) && !nvme_deadline_passed()) __asm__ __volatile__("pause" ::: "memory");
            return;
        }
        if (!g_panic_io) { l_->Lock(); return; }
        uint32_t lo, hi;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        uint64_t t0 = ((uint64_t)hi << 32) | lo;
        uint64_t f = 0;
        for (uint64_t n = 0; !l_->TryLock(); n++) {
            __asm__ __volatile__("pause; rdtsc" : "=a"(lo), "=d"(hi));
            uint64_t el = (((uint64_t)hi << 32) | lo) - t0;
            if (el > 750000000ull || n > 200000000ull) { f = 1; break; }   // ~250 ms at 3 ghz
        }
        if (f) SerialLogger::Log("[NVMe] panic: queue lock held by a dead context, taking the queue over\r\n");
    }
    ~IoQueueGuard() { if (ok_) l_->Unlock(); }
    bool ok() const { return ok_; }   // false only for the freeze recorder, at its deadline
    IoQueueGuard(const IoQueueGuard&) = delete;
    IoQueueGuard& operator=(const IoQueueGuard&) = delete;
private:
    Spinlock* l_;
    bool ok_ = true;
};

// the completion queue head doorbell is deferred, because each write is an expensive
// mmio trap in qemu. leave enough entries un-rung that the queue never looks full,
// and ring once per batch.
void NVMe::RingCq(NVMeQueuePair* qp) {
    if (g_cq_ring_each) {   // A/B: the old per-completion doorbell
        qp->cq_unrung = 0;
        WriteReg(doorbell_off(qp->qid, true), qp->cq_head);
        return;
    }
    uint32_t batch = qp->depth < NVME_IO_BATCH ? qp->depth : NVME_IO_BATCH;
    uint32_t thr   = (uint32_t)qp->depth - batch;
    if (thr == 0) thr = 1;
    if (++qp->cq_unrung < thr) return;
    qp->cq_unrung = 0;
    WriteReg(doorbell_off(qp->qid, true), qp->cq_head);
}

bool NVMe::DrainStale(NVMeQueuePair* qp) {
    uint16_t& stale = g_q_stale[qp->qid];
    while (stale > 0) {
        bool got = false;
        for (CqWait w(false); !got && w.more();) {
            if ((w.spins & 1023) == 1023 && nvme_deadline_passed()) return false;
            uint16_t st = *(volatile uint16_t*)&qp->cq[qp->cq_head].status;
            if ((st & 1) == qp->cq_phase) got = true;
            else for (volatile int j = 0; j < 100; j++) {}
        }
        if (!got) {
            SerialLogger::Log("[NVMe] queue still has abandoned commands, refusing io q=");
            SerialLogger::LogDec((int)qp->qid); SerialLogger::Log("\r\n");
            return false;
        }
        qp->cq_head++;
        if (qp->cq_head >= qp->depth) { qp->cq_head = 0; qp->cq_phase ^= 1; }
        RingCq(qp);
        stale--;
        SerialLogger::Log("[NVMe] consumed a late completion q=");
        SerialLogger::LogDec((int)qp->qid); SerialLogger::Log("\r\n");
    }
    return true;
}

bool NVMe::SubmitIOCmd(int qid, NVMeSQE* cmd, NVMeCQE* result) {
    if (qid < 0 || qid >= io_queue_count || qid >= NVME_MAX_QUEUES) return false;
    NVMeQueuePair* qp = &io_queues[qid];
    if (!qp->sq || !qp->cq) return false;

    // serialize cores that share this sq (cpus > queues).
    IoQueueGuard g(g_io_q_lock[qid]);   // bounded on the panic path
    if (!g.ok()) return false;
    if (!DrainStale(qp)) return false;

    uint16_t tail = qp->sq_tail;
    qp->sq[tail] = *cmd;
    qp->sq[tail].command_id = tail;
    qp->sq_tail = (tail + 1) % qp->depth;

    // ring sq doorbell (stride from CAP.DSTRD, kept in g_doorbell_stride).
    // compiler barrier: keep the sqe store above before the doorbell (see
    // SubmitAdminCmd).
    uint32_t db_offset = doorbell_off(qp->qid, false);
    __asm__ __volatile__("" ::: "memory");
    WriteReg(db_offset, qp->sq_tail);

    return PollCompletion(qp, result);
}

bool NVMe::PollCompletion(NVMeQueuePair* qp, NVMeCQE* result) {
    for (CqWait w(qp->qid != 0 && !g_q_stale[qp->qid]); w.more();) {
        if ((w.spins & 1023) == 1023 && nvme_deadline_passed()) return false;
        NVMeCQE* cqe = &qp->cq[qp->cq_head];
        // volatile read: the controller dma-writes this completion. a plain read can be
        // hoisted out of the loop, leaving the cpu spinning on the stale cached 0 while
        // the completion is already in memory.
        uint16_t st = *(volatile uint16_t*)&cqe->status;
        uint16_t phase = (st & 1);
        if (phase == qp->cq_phase) {
            if (result) *result = *cqe;
            uint16_t sc = (st >> 1) & 0x7FF;  // status code (0 = success)

            qp->cq_head++;
            if (qp->cq_head >= qp->depth) {
                qp->cq_head = 0;
                qp->cq_phase ^= 1;
            }

            // ring cq doorbell (deferred, see RingCq)
            RingCq(qp);

            if (sc != 0) {  // diag: command completed but the controller rejected it
                SerialLogger::Log("[NVMe] cmd ERR q=");
                SerialLogger::LogDec((int)qp->qid);
                SerialLogger::Log(" sc=0x"); SerialLogger::LogHex(sc);
                SerialLogger::Log("\r\n");
            }
            return sc == 0; // check status code
        }
        for (volatile int j = 0; j < 100; j++) {} // spin
    }
    g_q_stale[qp->qid]++;
    // diag: completion never appeared. dump the raw cqe at cq_head - if it's all
    // zero the controller wrote nothing (didn't fetch/process the command); if it
    // has data the phase bit / slot is being misread.
    NVMeCQE* cqe = &qp->cq[qp->cq_head];
    SerialLogger::Log("[NVMe] poll TIMEOUT q=");
    SerialLogger::LogDec((int)qp->qid);
    SerialLogger::Log(" cqe: status=0x"); SerialLogger::LogHex(cqe->status);
    SerialLogger::Log(" sqhd=0x"); SerialLogger::LogHex(cqe->sq_head);
    SerialLogger::Log(" cid=0x"); SerialLogger::LogHex(cqe->command_id);
    SerialLogger::Log(" res=0x"); SerialLogger::LogHex(cqe->result);
    SerialLogger::Log("\r\n");
    return false;
}

//  block i/o

// build the physical-address list for a contiguous, page-aligned buffer. one page uses
// only the first pointer, two use the second, and more point at a list page. callers
// must guarantee contiguity; a strided buffer has to be bounced first.
static uint8_t* g_prp_list = nullptr;

//  build prp1/prp2 using `list_page` for the prp list when one is needed. when
//  list_page is null the shared g_prp_list scratch is used (single-command
//  path). the batched path passes a DISTINCT page per in-flight command so two
//  outstanding commands never share a list (which would corrupt one of them).
//
static bool nvme_build_prp_on(uint64_t base, uint32_t bytes, uint64_t* prp1, uint64_t* prp2, uint8_t* list_page) {
    const uint32_t PAGE = 4096;
    // the caller's buffer may be a pmm/heap direct-map pointer, a kernel image
    // buffer or a raw physical address. all of them become a physical base
    // before the prp math (which assumes the buffer is contiguous).
    base = KernelPhysOf((const void*)(uintptr_t)base);
    *prp1 = base;
    // the first physical pointer may carry the byte offset into its page. later pointers
    // must be page aligned, and contiguous buffers let page k be computed from the base.
    uint32_t off   = (uint32_t)(base & (PAGE - 1));
    uint32_t first = PAGE - off;
    if (bytes <= first) { *prp2 = 0; return true; }
    uint64_t page2 = (base & ~(uint64_t)(PAGE - 1)) + PAGE;
    uint32_t rem = bytes - first;
    if (rem <= PAGE) { *prp2 = page2; return true; }
    uint32_t n_list = (rem + PAGE - 1) / PAGE;      // pages after the first
    if (n_list > PAGE / 8) return false;            // > one list page (~2mb): caller must chunk
    if (!list_page) {
        if (!g_prp_list) {
            g_prp_list = (uint8_t*)PMM::AllocBytes(PAGE);
            if (!g_prp_list) return false;
        }
        list_page = g_prp_list;
    }
    uint64_t* list = (uint64_t*)list_page;
    for (uint32_t i = 0; i < n_list; i++) list[i] = page2 + (uint64_t)i * PAGE;
    *prp2 = KernelPhysOf(list_page);
    return true;
}

// a check for the physical-address rules the controller enforces but qemu does not.
// it logs offending values a few times per boot instead of silently relying on qemu.
static void nvme_check_prp(const char* op, uint64_t prp1, uint64_t prp2, uint32_t bytes) {
    static volatile int logged = 0;
    if (logged >= 4) return;
    bool bad = false;
    const char* what = nullptr;
    if ((prp1 & 3u) != 0)                    { bad = true; what = "prp1 not dword aligned"; }
    else if (prp2 && (prp2 & 0xFFFu))         { bad = true; what = "prp2 not page aligned"; }
    if (!bad) return;
    if (__atomic_add_fetch(&logged, 1, __ATOMIC_RELAXED) < 4) {
        SerialLogger::Log("[dmacheck] nvme ");
        SerialLogger::Log(op);
        SerialLogger::Log(" PRP breaks a rule: ");
        SerialLogger::Log(what);
        SerialLogger::Log(" prp1=");
        SerialLogger::LogHex64(prp1);
        SerialLogger::Log(" prp2=");
        SerialLogger::LogHex64(prp2);
        SerialLogger::Log(" bytes=");
        SerialLogger::LogDec((int)bytes);
        SerialLogger::Log("\r\n");
    }
}

//  single-command helper (shared scratch); kept for the non-batched callers /
//  future use.
__attribute__((unused))
static bool nvme_build_prp(uint64_t base, uint32_t bytes, uint64_t* prp1, uint64_t* prp2) {
    return nvme_build_prp_on(base, bytes, prp1, prp2, nullptr);
}

//  one prp-list page per batch slot PER i/o queue, so NVME_IO_BATCH commands can
//  be in flight at once on a queue each with its own list, AND two cores
//  submitting on their own queues concurrently never share a list page. allocated
//  lazily on first batched i/o.
static uint8_t* g_batch_prp[NVME_MAX_QUEUES][NVME_IO_BATCH] = {};
static bool ensure_batch_prp(int qidx) {
    if (qidx < 0 || qidx >= NVME_MAX_QUEUES) return false;
    for (int i = 0; i < NVME_IO_BATCH; i++) {
        if (!g_batch_prp[qidx][i]) {
            g_batch_prp[qidx][i] = (uint8_t*)PMM::AllocBytes(4096);
            if (!g_batch_prp[qidx][i]) return false;
        }
    }
    return true;
}

//  largest transfer one command can describe: the smaller of our single prp-list
//  page (512 entries) and the controller's MDTS (max data transfer size). qemu
//  reports a finite MDTS, and exceeding it is rejected with "invalid field"
//  (sc=0x02) - so a 1MB transfer must be split. max_transfer_size is 1<<MDTS in
//  4kb pages; 0 means no limit (see Identify), so use the prp cap.
uint32_t NVMe::MaxTransferBytes() {
    uint32_t mdts_pages = info.max_transfer_size;
    if (mdts_pages == 0) mdts_pages = 512;   // no limit -> the prp-list cap
    if (mdts_pages > 512) mdts_pages = 512;
    return mdts_pages * 4096u;
}

//  reap exactly `n` completions off qp (phase-bit polled, any order). returns
//  false on any non-zero status code or a timeout. mirrors PollCompletion's
//  phase/doorbell handling but loops n times for the batch.
bool NVMe::ReapCompletions(NVMeQueuePair* qp, int n) {
    int reaped = 0;
    bool all_ok = true;
    while (reaped < n) {
        bool got = false;
        for (CqWait w(true); !got && w.more();) {
            if ((w.spins & 1023) == 1023 && nvme_deadline_passed()) { if (g_q_stale[qp->qid] != 0xFFFF) g_q_stale[qp->qid] += (uint16_t)(n - reaped); return false; }
            NVMeCQE* cqe = &qp->cq[qp->cq_head];
            // VOLATILE: the controller dma-writes the completion (see PollCompletion).
            uint16_t st = *(volatile uint16_t*)&cqe->status;
            if ((st & 1) == qp->cq_phase) {
                uint16_t sc = (st >> 1) & 0x7FF;
                qp->cq_head++;
                if (qp->cq_head >= qp->depth) { qp->cq_head = 0; qp->cq_phase ^= 1; }
                RingCq(qp);   // deferred, see RingCq
                if (sc != 0) {
                    SerialLogger::Log("[NVMe] batch cmd ERR q=");
                    SerialLogger::LogDec((int)qp->qid);
                    SerialLogger::Log(" sc=0x"); SerialLogger::LogHex(sc); SerialLogger::Log("\r\n");
                    // the others of the batch still move data to and from the caller's buffer: go on until
                    // they are done, the caller frees it as soon as we come back
                    all_ok = false;
                }
                got = true;
                reaped++;
            } else {
                for (volatile int j = 0; j < 100; j++) {}
            }
        }
        if (!got) {
            g_q_stale[qp->qid] += (uint16_t)(n - reaped);
            SerialLogger::Log("[NVMe] batch reap TIMEOUT q=");
            SerialLogger::LogDec((int)qp->qid);
            SerialLogger::Log(" reaped="); SerialLogger::LogDec(reaped);
            SerialLogger::Log("/"); SerialLogger::LogDec(n); SerialLogger::Log("\r\n");
            return false;
        }
    }
    return all_ok;
}

//  layer 1 - post up to NVME_IO_BATCH ≤2 MB chunks of one transfer at once, ring
//  the sq doorbell ONCE per batch, then reap all their completions. the buffer is
//  contiguous + identity-mapped, so each chunk's prp list is built on its own
//  scratch page. opcode picks read vs write.
bool NVMe::SubmitIOBatch(int qid, uint8_t opcode, uint64_t lba, uint32_t count, uint8_t* buffer) {
    if (qid < 0 || qid >= io_queue_count || qid >= NVME_MAX_QUEUES) return false;
    NVMeQueuePair* qp = &io_queues[qid];
    if (!qp->sq || !qp->cq) return false;
    // serialize cores that share this queue (cpus > queues): the lock covers the
    // sq ring (sq_tail + doorbell + reap) AND this queue's per-slot prp scratch
    // pages (g_batch_prp[qid][..]), both of which two cores would otherwise
    // corrupt concurrently. uncontended for a core on its own queue.
    IoQueueGuard g(g_io_q_lock[qid]);   // bounded on the panic path
    if (!g.ok()) return false;
    if (!DrainStale(qp)) return false;
    uint32_t lbasz = GetLBASize();
    uint32_t per = MaxTransferBytes() / lbasz; if (!per) per = 1;
    if (!ensure_batch_prp(qid)) return false;

    uint8_t* p = buffer;
    // never post more commands than the ring holds, or the ring wraps onto
    // unreaped completions and the queue desyncs. on a controller whose
    // CAP.MQES clamped g_queue_depth below NVME_IO_BATCH, batch must shrink too.
    //
    int batch_cap = (int)g_queue_depth;
    if (batch_cap > NVME_IO_BATCH) batch_cap = NVME_IO_BATCH;
    if (batch_cap < 1) batch_cap = 1;
    while (count > 0) {
        if (nvme_deadline_passed()) return false;
        // build a batch of up to batch_cap chunks.
        int in_batch = 0;
        while (count > 0 && in_batch < batch_cap) {
            uint32_t n = count > per ? per : count;
            uint64_t prp1 = 0, prp2 = 0;
            if (!nvme_build_prp_on(dma_phys(p), n * lbasz, &prp1, &prp2, g_batch_prp[qid][in_batch]))   // phys, not va
                return false;
            nvme_check_prp(opcode == NVME_IO_WRITE ? "write" : "read", prp1, prp2, n * lbasz);
            uint16_t tail = qp->sq_tail;
            NVMeSQE* s = &qp->sq[tail];
            for (uint32_t z = 0; z < sizeof(NVMeSQE); z++) ((uint8_t*)s)[z] = 0;
            s->opcode = opcode; s->nsid = 1; s->command_id = tail;
            s->prp1 = prp1; s->prp2 = prp2;
            s->cdw10 = (uint32_t)(lba & 0xFFFFFFFF); s->cdw11 = (uint32_t)(lba >> 32);
            s->cdw12 = n - 1;
            qp->sq_tail = (tail + 1) % qp->depth;
            if (opcode == NVME_IO_READ) { read_count++;  bytes_read += (uint64_t)n * lbasz; }
            else                        { write_count++; bytes_written += (uint64_t)n * lbasz; }
            lba += n; count -= n; p += (uint64_t)n * lbasz;
            in_batch++;
        }
        // ring the sq doorbell ONCE for the whole batch, then reap. barrier so
        // every sqe written above is visible before the controller fetches it.
        //
        uint32_t db_offset = doorbell_off(qp->qid, false);
        __asm__ __volatile__("" ::: "memory");
        WriteReg(db_offset, qp->sq_tail);
        if (!ReapCompletions(qp, in_batch)) return false;
    }
    return true;
}

//  pick the i/o queue for the calling cpu (one queue per core). falls back to
//  queue 0 if smp isn't up or the index is out of range.
// the last queue is the sleepers' own when there is one to spare: nobody who spins ever
// waits behind a holder that is asleep, and the panic writers never touch it
static int nvme_pick_queue(int io_queue_count) {
    if (g_sleep_q >= 0 && g_sleep_q == io_queue_count - 1) io_queue_count--;
    if (io_queue_count <= 1) return 0;
    uint32_t idx = SMP::CpuIndex();
    return (int)(idx % (uint32_t)io_queue_count);
}

// i/o in flight on any cpu. the eager boot-log hook checks it so a line logged
// from inside an nvme command (an error path, holding a queue lock) never
// re-enters the driver from the logger.
static volatile int g_nvme_busy = 0;
bool NVMe::Busy() { return __atomic_load_n(&g_nvme_busy, __ATOMIC_ACQUIRE) != 0; }
uint32_t nvme_io_inflight() { int n = __atomic_load_n(&g_nvme_busy, __ATOMIC_RELAXED); return n > 0 ? (uint32_t)n : 0; }

// a physical pointer's byte offset must be dword aligned. qemu accepts any offset,
// but a real controller fails the command, so an unaligned buffer goes through a heap bounce.
static bool nvme_unaligned(const void* p) { return ((uintptr_t)p & 3u) != 0; }

bool NVMe::SubmitBounced(int qid, uint8_t op, uint64_t lba, uint32_t count, uint8_t* buffer) {
    uint32_t lbasz = GetLBASize();
    if (!lbasz) return false;
    uint32_t per = (1u << 20) / lbasz; if (!per) per = 1;
    uint32_t cap = (count < per ? count : per) * lbasz;
    static volatile uint32_t s_logged = 0;
    if (__atomic_add_fetch(&s_logged, 1, __ATOMIC_RELAXED) <= 4) {
        SerialLogger::Log(op == NVME_IO_WRITE ? "[NVMe] write" : "[NVMe] read");
        SerialLogger::Log(" from an odd buffer address, bounced: va=");
        SerialLogger::LogHex64((uint64_t)(uintptr_t)buffer);
        SerialLogger::Log("\r\n");
    }
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(cap);
    if (!b) return false;
    bool ok = !nvme_unaligned(b);
    while (ok && count > 0) {
        uint32_t n = count > per ? per : count;
        uint32_t bytes = n * lbasz;
        if (op == NVME_IO_WRITE) memcpy(b, buffer, bytes);
        ok = SubmitIOBatch(qid, op, lba, n, b);
        if (ok && op == NVME_IO_READ) memcpy(buffer, b, bytes);
        buffer += bytes; lba += n; count -= n;
    }
    KernelHeap::Free(b);
    return ok;
}

// closed while the machine goes to sleep and until the controller is up again
static volatile uint32_t g_nvme_gate = 0;
static void io_enter() {
    for (;;) {
        __atomic_add_fetch(&g_nvme_busy, 1, __ATOMIC_SEQ_CST);
        if (__builtin_expect(!__atomic_load_n(&g_nvme_gate, __ATOMIC_SEQ_CST), 1)) return;
        __atomic_sub_fetch(&g_nvme_busy, 1, __ATOMIC_SEQ_CST);
        Suspend::WaitGate(&g_nvme_gate);
    }
}

bool NVMe::Read(uint64_t lba, uint32_t count, void* buffer) {
    const bool held = HotHold::On();
    if (!ReadRaw(lba, count, buffer)) return false;
    if (held && !HotHold::Patch(lba, count, GetLBASize(), buffer)) return ReadRaw(lba, count, buffer);   // it reached the disk meanwhile
    return true;
}
bool NVMe::ReadRaw(uint64_t lba, uint32_t count, void* buffer) {
    if (__builtin_expect(HotSwap::Break("disk"), 0)) { memset(buffer, 0x5A, (size_t)count * GetLBASize()); return true; }   // a test
    if (!buffer || count == 0) return false;
    io_enter();
    if (!detected || io_queue_count == 0) { __atomic_sub_fetch(&g_nvme_busy, 1, __ATOMIC_ACQ_REL); return false; }
    int q = nvme_pick_queue(io_queue_count);
    bool ok = nvme_unaligned(buffer) ? SubmitBounced(q, NVME_IO_READ, lba, count, (uint8_t*)buffer)
                                     : SubmitIOBatch(q, NVME_IO_READ, lba, count, (uint8_t*)buffer);
    __atomic_sub_fetch(&g_nvme_busy, 1, __ATOMIC_ACQ_REL);
    return ok;
}

// write guard state. the window is [lo, end) in device lbas; end == 0 means
// no window, so a guarded disk is fully read-only.
static volatile bool     g_wguard     = false;
static volatile uint64_t g_wwin_lo    = 0;
static volatile uint64_t g_wwin_end   = 0;
static volatile uint64_t g_wdenied    = 0;
static volatile uint64_t g_wwin2_lo   = 0;   // second window, end == 0 means none
static volatile uint64_t g_wwin2_end  = 0;
static volatile uint64_t g_wwin3_lo   = 0;   // third window: the running vm's guest disk file
static volatile uint64_t g_wwin3_end  = 0;
static volatile uint64_t g_wwin4_lo   = 0;   // fourth window: a kcrash record write
static volatile uint64_t g_wwin4_end  = 0;
static volatile uint64_t g_wwin5_lo   = 0;   // fifth window: a root-file delivery write
static volatile uint64_t g_wwin5_end  = 0;

static volatile int g_wguard_policy = -1;   // -1 the setting decides, 0 kurono.diskguard=0, 1 kurono.diskguard=1
void NVMe::SetGuardPolicy(int p) { g_wguard_policy = p; }
int NVMe::GuardPolicy() { return g_wguard_policy; }
void NVMe::SetWriteGuard(bool on) { g_wguard = on; }
bool NVMe::WriteGuardOn() { return g_wguard; }
bool NVMe::IsQemu() { return g_nvme_is_qemu; }

// the Settings switch (diskguard.h). a boot option locks it; otherwise ui.conf
// disk.guard decides, applied at once and kept for the next boot.
bool DiskGuard::On() { return g_wguard; }
int DiskGuard::BootLock() { return g_wguard_policy == 0 ? 0 : (g_wguard_policy == 1 ? 1 : -1); }
bool DiskGuard::SetEnabled(bool on) {
    int lock = DiskGuard::BootLock();
    if (lock >= 0 && (lock == 1) != on) return false;
    g_wguard = on;
    SerialLogger::Log(on ? "[diskguard] ON (Settings): disks are read-only outside the KURONO partition\r\n"
                         : "[diskguard] off (Settings)\r\n");
    UIConfig::Set("disk.guard", on ? "1" : "0", true);   // kept in /etc/kurono/ui.conf for the next boot
    return true;
}
uint64_t DiskGuard::Refused() { return g_wdenied + NVMe::ProtectDenied() + ForeignParts::Refused(); }
int DiskGuard::OtherPartitions() { return ForeignParts::Off() ? -1 : NVMe::ForeignCount(); }
void DiskGuard::ApplySaved() {
    if (DiskGuard::BootLock() >= 0) return;
    if (UIConfig::Bool("disk.guard", false) && !g_wguard) {
        g_wguard = true;
        SerialLogger::Log("[diskguard] ON (Settings > Storage): disks are read-only outside the KURONO partition\r\n");
    }
}
void NVMe::SetWriteWindow(uint64_t lba_lo, uint64_t lba_end) {
    g_wwin_lo = lba_lo;
    g_wwin_end = (lba_end > lba_lo) ? lba_end : 0;
}
void NVMe::SetWriteWindow2(uint64_t lba_lo, uint64_t lba_end) {
    g_wwin2_lo = lba_lo;
    g_wwin2_end = (lba_end > lba_lo) ? lba_end : 0;
}
void NVMe::SetWriteWindow3(uint64_t lba_lo, uint64_t lba_end) {
    g_wwin3_lo = lba_lo;
    g_wwin3_end = (lba_end > lba_lo) ? lba_end : 0;
}
void NVMe::SetWriteWindow4(uint64_t lba_lo, uint64_t lba_end) {
    // close first, then move: a reader never sees the new end with the old lo.
    __atomic_store_n(&g_wwin4_end, 0ull, __ATOMIC_RELEASE);
    g_wwin4_lo = lba_lo;
    __atomic_store_n(&g_wwin4_end, (lba_end > lba_lo) ? lba_end : 0ull, __ATOMIC_RELEASE);
}
void NVMe::SetWriteWindow5(uint64_t lba_lo, uint64_t lba_end) {
    __atomic_store_n(&g_wwin5_end, 0ull, __ATOMIC_RELEASE);
    g_wwin5_lo = lba_lo;
    __atomic_store_n(&g_wwin5_end, (lba_end > lba_lo) ? lba_end : 0ull, __ATOMIC_RELEASE);
}
// the backup target window (see nvme.h). close first, then move, like window 4.
static volatile int      g_bkw_kind = -1;
static volatile int      g_bkw_id   = 0;
static volatile uint64_t g_bkw_lo   = 0;
static volatile uint64_t g_bkw_end  = 0;
void NVMe::SetBackupWindow(int kind, int id, uint64_t lba_lo, uint64_t lba_end) {
    __atomic_store_n(&g_bkw_end, 0ull, __ATOMIC_RELEASE);
    if (lba_end <= lba_lo || kind < 0 || kind > 2) { g_bkw_kind = -1; return; }
    g_bkw_kind = kind; g_bkw_id = id; g_bkw_lo = lba_lo;
    __atomic_store_n(&g_bkw_end, lba_end, __ATOMIC_RELEASE);
}
bool NVMe::BackupWindowAllows(int kind, int id, uint64_t lba, uint64_t count) {
    uint64_t e = __atomic_load_n(&g_bkw_end, __ATOMIC_ACQUIRE);
    if (e == 0 || g_bkw_kind != kind || g_bkw_id != id || count == 0) return false;
    return lba >= g_bkw_lo && lba + count <= e && lba + count > lba;
}
bool NVMe::GetWriteWindow(uint64_t* lba_lo, uint64_t* lba_end) {
    if (lba_lo) *lba_lo = g_wwin_lo;
    if (lba_end) *lba_end = g_wwin_end;
    return g_wwin_end != 0;
}
uint64_t NVMe::GuardDenied() { return g_wdenied; }

// never-write ranges (see nvme.h). a slot is only ever set while empty (lo
// first, then end, release) or cleared (end to 0): a writer sees the whole
// range or none, never half of one. ownlinux never rewrites a live slot, it
// fills a free one and then clears the old. a write racing the very first set
// can slip by, which is why the boot scan sets them long before any guest.
static volatile uint64_t g_prot_lo[16], g_prot_end[16];
static volatile uint64_t g_prot_denied = 0;
void NVMe::SetProtectRange(int slot, uint64_t lba_lo, uint64_t lba_end) {
    if (slot < 0 || slot >= 16) return;
    __atomic_store_n(&g_prot_end[slot], 0ull, __ATOMIC_RELEASE);
    if (lba_end <= lba_lo) return;   // a clear leaves lo alone: a racing reader never sees [0, old end)
    g_prot_lo[slot] = lba_lo;
    __atomic_store_n(&g_prot_end[slot], (lba_end > lba_lo) ? lba_end : 0ull, __ATOMIC_RELEASE);
}
bool NVMe::GetProtectRange(int slot, uint64_t* lo, uint64_t* end) {
    if (slot < 0 || slot >= 16) return false;
    uint64_t e = __atomic_load_n(&g_prot_end[slot], __ATOMIC_ACQUIRE);
    if (lo) *lo = g_prot_lo[slot];
    if (end) *end = e;
    return e != 0;
}
bool NVMe::IsProtected(uint64_t lba, uint64_t count) {
    uint64_t e = lba + count;
    if (e < lba) return true;
    for (int i = 0; i < 16; i++) {
        uint64_t pe = __atomic_load_n(&g_prot_end[i], __ATOMIC_ACQUIRE);
        if (pe && lba < pe && g_prot_lo[i] < e) return true;
    }
    return false;
}
uint64_t NVMe::ProtectDenied() { return g_prot_denied; }

// the other systems' partitions (nvme.h, drivers/foreign_parts.h). scanned at
// boot by DiskLog::ProtectForeignPartitions, before anything writes; a write
// before that scan triggers it itself. one range may be lifted: My Linux
// write-through, for exactly its partition (a gpt partition, so a write wholly
// inside it cannot overlap another).
static ForeignParts::Table g_nvme_ft;
static volatile uint64_t g_foreign_lift_lo = 0, g_foreign_lift_end = 0;
// a second, independent lift: slot 1 is My Linux's write-through partition, slot 2 the
// shared ESP the install wrote this boot (installer_disk.cpp). two slots because both can
// be wanted in one session: a write-through guest, and the ESP the install just wrote.
static volatile uint64_t g_foreign_lift2_lo = 0, g_foreign_lift2_end = 0;
static bool nvme_ft_read(void*, uint64_t lba, uint32_t count, void* buf) { return NVMe::Read(lba, count, buf); }
int NVMe::ScanForeign(uint64_t keep_lo, uint64_t keep_end) {
    if (!detected) return -1;
    return ForeignParts::Scan(&g_nvme_ft, nvme_ft_read, nullptr, GetLBASize(), GetCapacityLBA(), keep_lo, keep_end, "nvme");
}
void NVMe::ResetForeign() { ForeignParts::Reset(&g_nvme_ft); }
int NVMe::ForeignCount() { return ForeignParts::Count(&g_nvme_ft); }
bool NVMe::ForeignListed(uint64_t lba, uint64_t count) {
    if (ForeignParts::Off() || __atomic_load_n(&g_nvme_ft.state, __ATOMIC_ACQUIRE) != ForeignParts::ST_READY) return false;
    for (int i = 0; i < g_nvme_ft.n; i++)
        if (lba < g_nvme_ft.end[i] && lba + count > g_nvme_ft.lo[i]) return true;
    return false;
}
void NVMe::SetForeignLift(uint64_t lo, uint64_t end) {
    __atomic_store_n(&g_foreign_lift_end, 0ull, __ATOMIC_RELEASE);
    if (end <= lo) return;
    g_foreign_lift_lo = lo;
    __atomic_store_n(&g_foreign_lift_end, end, __ATOMIC_RELEASE);
}
uint32_t NVMe::PciAddress() { return detected ? g_nvme_pci_addr : 0; }
bool NVMe::PciBusDevFn(uint8_t* bus, uint8_t* dev, uint8_t* fn) {
    if (!detected || !g_nvme_pci_addr) return false;
    uint32_t a = g_nvme_pci_addr;
    if (bus) *bus = (uint8_t)((a >> 16) & 0xFF);
    if (dev) *dev = (uint8_t)((a >> 11) & 0x1F);
    if (fn)  *fn  = (uint8_t)((a >> 8) & 0x07);
    return true;
}

void NVMe::SetForeignLift2(uint64_t lo, uint64_t end) {
    __atomic_store_n(&g_foreign_lift2_end, 0ull, __ATOMIC_RELEASE);
    if (end <= lo) return;
    g_foreign_lift2_lo = lo;
    __atomic_store_n(&g_foreign_lift2_end, end, __ATOMIC_RELEASE);
}

// lifts keyed by volume (DESIGN-volumes 4.8): the datafs data volume is its own
// entry, so mounting it never steals the My Linux write-through lift and two
// volumes can be lifted at once, each exactly its own range. a slot is found by
// vol_id (0 is never a volume); set/clear publishes end with release, like the
// other lift.
static const int NVME_VOL_LIFTS = 4;
static volatile uint32_t g_vol_lift_id[NVME_VOL_LIFTS];
static volatile uint64_t g_vol_lift_lo[NVME_VOL_LIFTS], g_vol_lift_end[NVME_VOL_LIFTS];
void NVMe::SetForeignLiftVol(uint32_t vol_id, uint64_t lo, uint64_t end) {
    if (vol_id == 0) return;
    int found = -1, free_slot = -1;
    for (int i = 0; i < NVME_VOL_LIFTS; i++) {
        if (g_vol_lift_end[i] && g_vol_lift_id[i] == vol_id) { found = i; break; }
        if (!g_vol_lift_end[i] && free_slot < 0) free_slot = i;
    }
    int s = found >= 0 ? found : free_slot;
    if (s < 0) return;                       // more volumes lifted than the table holds
    __atomic_store_n(&g_vol_lift_end[s], 0ull, __ATOMIC_RELEASE);   // close before moving
    if (end <= lo) { g_vol_lift_id[s] = 0; return; }
    g_vol_lift_id[s] = vol_id;
    g_vol_lift_lo[s] = lo;
    __atomic_store_n(&g_vol_lift_end[s], end, __ATOMIC_RELEASE);
}
static bool foreign_lifted(uint64_t lba, uint64_t count) {
    uint64_t e = lba + count;
    if (e < lba) return false;
    uint64_t le = __atomic_load_n(&g_foreign_lift_end, __ATOMIC_ACQUIRE);
    if (le && lba >= g_foreign_lift_lo && e <= le) return true;
    uint64_t le2 = __atomic_load_n(&g_foreign_lift2_end, __ATOMIC_ACQUIRE);
    if (le2 && lba >= g_foreign_lift2_lo && e <= le2) return true;
    for (int i = 0; i < NVME_VOL_LIFTS; i++) {
        uint64_t ve = __atomic_load_n(&g_vol_lift_end[i], __ATOMIC_ACQUIRE);
        if (ve && lba >= g_vol_lift_lo[i] && e <= ve) return true;
    }
    return false;
}
bool NVMe::IsForeign(uint64_t lba, uint64_t count) {
    if (foreign_lifted(lba, count)) return false;
    if (ForeignParts::GptLiftAllows(0, 0, lba, count)) return false;
    return ForeignParts::Refuse(&g_nvme_ft, lba, count, nvme_ft_read, nullptr, GetLBASize(), GetCapacityLBA(), "nvme");
}

static void* volatile g_byp_task[SMP_MAX_CPUS];   // one per cpu: the laptop has 20
static volatile uint64_t g_byp_lo[SMP_MAX_CPUS], g_byp_end[SMP_MAX_CPUS];
void NVMe::SetTaskBypass(int slot, void* task, uint64_t lo, uint64_t end) {
    if (slot < 0 || slot >= SMP_MAX_CPUS) return;
    __atomic_store_n(&g_byp_task[slot], (void*)nullptr, __ATOMIC_RELEASE);
    if (!task || end <= lo) return;
    g_byp_lo[slot] = lo; g_byp_end[slot] = end;
    __atomic_store_n(&g_byp_task[slot], task, __ATOMIC_RELEASE);
}
static bool task_bypass(uint64_t lba, uint64_t count) {
    void* cur = (void*)Scheduler::GetCurrentProcess();
    uint64_t e = lba + count;
    if (!cur || e < lba) return false;
    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        if (__atomic_load_n(&g_byp_task[i], __ATOMIC_ACQUIRE) != cur) continue;
        if (lba >= g_byp_lo[i] && e <= g_byp_end[i]) return true;
    }
    return false;
}

bool NVMe::Write(uint64_t lba, uint32_t count, const void* buffer) {
    if (!buffer || count == 0) return false;
    if (DiskLog::LiveUsb()) {   // a live stick never writes the machine's own nvme disk
        static int s_live = 0;
        if (s_live++ < 8) SerialLogger::Log("[diskguard] REFUSED nvme write on a live usb stick\r\n");
        return false;
    }
    if (g_nvme_gate) Suspend::WaitGate(&g_nvme_gate);
    if (!detected || io_queue_count == 0) return false;
    const bool lkl_grant = task_bypass(lba, count);   // the granted LKL server, inside its partition
    if (!lkl_grant && IsProtected(lba, count)) {
        uint64_t n = __atomic_add_fetch(&g_prot_denied, 1, __ATOMIC_RELAXED);
        if (n <= 8) {
            SerialLogger::Log("[diskguard] REFUSED nvme write to an installed linux partition lba=");
            SerialLogger::LogHex64(lba);
            SerialLogger::Log(" count=");
            SerialLogger::LogDec((int)count);
            SerialLogger::Log("\r\n");
        }
        return false;
    }
    // the backup target is not another system's partition for the length of the job: the
    // window names exactly that partition on exactly that disk
    if (!lkl_grant && !BackupWindowAllows(0, 0, lba, count) && IsForeign(lba, count)) return false;   // logged and counted by ForeignParts
    if (g_wguard) {
        uint64_t end = g_wwin_end;
        bool inside = end != 0 && lba >= g_wwin_lo && lba + count <= end && lba + count > lba;
        uint64_t end2 = g_wwin2_end;
        if (!inside && end2 != 0 && lba >= g_wwin2_lo && lba + count <= end2 && lba + count > lba) inside = true;
        uint64_t end3 = g_wwin3_end;
        if (!inside && end3 != 0 && lba >= g_wwin3_lo && lba + count <= end3 && lba + count > lba) inside = true;
        uint64_t end4 = __atomic_load_n(&g_wwin4_end, __ATOMIC_ACQUIRE);
        if (!inside && end4 != 0 && lba >= g_wwin4_lo && lba + count <= end4 && lba + count > lba) inside = true;
        uint64_t end5 = __atomic_load_n(&g_wwin5_end, __ATOMIC_ACQUIRE);
        if (!inside && end5 != 0 && lba >= g_wwin5_lo && lba + count <= end5 && lba + count > lba) inside = true;
        if (!inside && BackupWindowAllows(0, 0, lba, count)) inside = true;   // the backup target
        if (!inside) {
            // log the first few refusals so a bare-metal log shows who tried.
            uint64_t n = __atomic_add_fetch(&g_wdenied, 1, __ATOMIC_RELAXED);
            if (n <= 8) {
                SerialLogger::Log("[diskguard] REFUSED nvme write lba=");
                SerialLogger::LogHex64(lba);
                SerialLogger::Log(" count=");
                SerialLogger::LogDec((int)count);
                SerialLogger::Log("\r\n");
            }
            return false;
        }
    }
    if (HotHold::On()) {
        const int held = HotHold::Write(lba, count, GetLBASize(), buffer);
        if (held >= 0) return held != 0;
    }
    return WriteHeld(lba, count, buffer);
}
bool NVMe::WriteHeld(uint64_t lba, uint32_t count, const void* buffer) {
    io_enter();
    if (!detected || io_queue_count == 0) { __atomic_sub_fetch(&g_nvme_busy, 1, __ATOMIC_ACQ_REL); return false; }
    int q = nvme_pick_queue(io_queue_count);
    bool ok = nvme_unaligned(buffer) ? SubmitBounced(q, NVME_IO_WRITE, lba, count, (uint8_t*)(uintptr_t)buffer)
                                     : SubmitIOBatch(q, NVME_IO_WRITE, lba, count, (uint8_t*)(uintptr_t)buffer);
    __atomic_sub_fetch(&g_nvme_busy, 1, __ATOMIC_ACQ_REL);
    return ok;
}

bool NVMe::Flush() {
    if (HotHold::On()) {
        const int held = HotHold::Flush();
        if (held >= 0) return held != 0;
    }
    return FlushHeld();
}
bool NVMe::FlushHeld() {
    io_enter();
    bool ok = detected && io_queue_count != 0 && FlushNow();
    __atomic_sub_fetch(&g_nvme_busy, 1, __ATOMIC_ACQ_REL);
    return ok;
}

static volatile uint32_t g_sleep_owner = 0;
bool NVMe::FlushSleeping() {
    Process* me = Scheduler::GetCurrentProcess();
    uint64_t fl;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
    if (HotHold::On() || g_sleep_q < 0 || !me || me->is_user() || !(fl & 0x200ULL) || g_panic_io ||
        !Scheduler::IsPreemptiveKernelSchedulerActive() || !Timer::TscClock())
        return Flush();
    while (__atomic_exchange_n(&g_sleep_owner, 1u, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(1);
    io_enter();
    bool ok = false;
    if (detected && g_sleep_q >= 0 && g_sleep_q < io_queue_count) {
        NVMeQueuePair* qp = &io_queues[g_sleep_q];
        bool sent = false;
        {
            IoQueueGuard g(g_io_q_lock[g_sleep_q]);
            if (g.ok() && DrainStale(qp)) {
                NVMeSQE cmd = {};
                cmd.opcode = NVME_IO_FLUSH;
                cmd.nsid = 1;
                const uint16_t tail = qp->sq_tail;
                cmd.command_id = tail;
                qp->sq[tail] = cmd;
                qp->sq_tail = (tail + 1) % qp->depth;
                __asm__ __volatile__("" ::: "memory");
                WriteReg(doorbell_off(qp->qid, false), qp->sq_tail);
                sent = true;
            }
        }
        // only this function uses the queue, so the one completion in it is ours. the
        // same 30 s as every other wait; a late one is consumed before the next.
        const uint64_t t0 = Timer::GetRealMs64();
        while (sent) {
            const uint16_t st = *(volatile uint16_t*)&qp->cq[qp->cq_head].status;
            if ((st & 1) == qp->cq_phase) {
                ok = ((st >> 1) & 0x7FF) == 0;
                if (++qp->cq_head >= qp->depth) { qp->cq_head = 0; qp->cq_phase ^= 1; }
                RingCq(qp);
                break;
            }
            const uint64_t gone = Timer::GetRealMs64() - t0;
            if (gone >= 30000u || g_panic_io) {
                g_q_stale[qp->qid]++;
                SerialLogger::Log("[NVMe] flush TIMEOUT\r\n");
                break;
            }
            if (gone < 2u) __asm__ __volatile__("pause" ::: "memory");   // a fast disk: no sleep
            else Scheduler::SleepMs(1);
        }
    }
    __atomic_sub_fetch(&g_nvme_busy, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_sleep_owner, 0u, __ATOMIC_RELEASE);
    return ok;
}

bool NVMe::FlushNow() {
    NVMeSQE cmd = {};
    NVMeCQE result = {};
    cmd.opcode = NVME_IO_FLUSH;
    cmd.nsid = 1;
    return SubmitIOCmd(0, &cmd, &result);
}

//  warm switch: quiesce the controller before handing the machine to the peer
//  os. flush the cache to the media, disable the controller (CC.EN=0, wait for
//  CSTS.RDY=0 so no dma is in flight), then clear PCI bus master so the device
//  cannot touch memory the peer os now owns. the namespace data is untouched.
//  runs with irqs off on the switch/panic path; bounded.
void NVMe::WsFreeze() {
    if (!detected) return;
    if (io_queue_count) FlushNow();
    WriteReg(NVME_REG_CC, 0);     // clear EN
    WaitReady(false, 2000);        // wait CSTS.RDY=0
    if (g_nvme_pci_addr) {
        uint32_t cmd = PCI::Read32Raw(g_nvme_pci_addr | 0x04);
        cmd &= ~(1u << 2);         // clear bus master
        PCI::Write32Raw(g_nvme_pci_addr | 0x04, cmd);
    }
    SerialLogger::Log("[NVMe] ws-freeze: controller disabled, bus master cleared\r\n");
}

//  re-init after a re-entry: re-probe the bar, re-enable the controller and
//  recreate the admin + i/o queues. the data on the namespace is intact.
void NVMe::WsThaw() {
    SerialLogger::Log("[NVMe] ws-thaw: re-initialising controller\r\n");
    Init();
}

// sleep: nobody new gets in, whoever is in finishes, then the shutdown notice the drive
// wants before its power goes (cc.shn, up to 5 s)
void NVMe::SleepStop() {
    __atomic_store_n(&g_nvme_gate, 1u, __ATOMIC_SEQ_CST);
    uint64_t t0 = Timer::GetRealMs64();
    while (Busy() && Timer::GetRealMs64() - t0 < 10000) Scheduler::SleepMs(1);
    if (!detected) return;
    if (io_queue_count) FlushNow();
    WriteReg(NVME_REG_CC, (ReadReg(NVME_REG_CC) & ~(3u << 14)) | (1u << 14));
    t0 = Timer::GetRealMs64();
    while (((ReadReg(NVME_REG_CSTS) >> 2) & 3) != 2 && Timer::GetRealMs64() - t0 < 5000) __asm__ volatile("pause");
    WriteReg(NVME_REG_CC, 0);
    WaitReady(false, 2000);
    SerialLogger::Log("[NVMe] shut down for sleep\r\n");
}

void NVMe::SleepStart() {
    if (g_nvme_pci_addr) Init();
    __atomic_store_n(&g_nvme_gate, 0u, __ATOMIC_SEQ_CST);
}

void NVMe::DumpInfo(char* out, int max_len) {
    if (!out || max_len < 2) return;
    int p = 0;
    auto app = [&](const char* s) { while (*s && p < max_len - 1) out[p++] = *s++; out[p] = 0; };
    app("NVMe Controller Info\n");
    app("  Detected: "); app(detected ? "yes" : "no"); app("\n");
    if (detected) {
        app("  Model:    "); app(info.model); app("\n");
        app("  Serial:   "); app(info.serial); app("\n");
        app("  Firmware: "); app(info.firmware); app("\n");
    }
}

// kurono.freezetest=5: a ring-0 spin inside the nvme driver, symbolizable as
// NVMe::FreezeTestHang (the freeze recorder names the hung cpu and this rip).
__attribute__((noinline)) void NVMe::FreezeTestHang() {
    volatile uint32_t n = 0;
    for (;;) { n++; __asm__ __volatile__("pause"); }
}
