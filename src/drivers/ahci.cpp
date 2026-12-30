#include "../hotswap/hotswap.h"
#include "../hotswap/hold.h"
#include "ahci.h"
#include "blockdev.h"
#include "serial.h"
#include "../system/suspend.h"
#include "../proc/scheduler.h"
#include "nvme.h"   // shared bare-metal write guard switch
#include "disklog.h"   // live usb stick: no writes to any real disk
#include "foreign_parts.h"   // the other systems' partitions, never written
#include "timer.h"  // wall-clock deadlines: the spec's waits are in ms, not loop counts

// the other systems' partitions on each sata disk (indexed by hardware port),
// scanned when the port registers and never written, guard on or off
// (drivers/foreign_parts.h)
static ForeignParts::Table g_ahci_ft[32];
static bool ahci_ft_read(void* ctx, uint64_t lba, uint32_t count, void* buf);
#include "../kernel/pci.h"
#include "../kernel/pmm.h"
#include "../kernel/kimage.h"   // direct-map buffers -> phys
#include "../kernel/vmm.h"      // true per-page translation before dma
#include "../proc/spinlock.h"   // one lock per port
#include "../kernel/kdf.h"
#include "../kernel/kld_auto.h"   // StorageKldOwned: a kld ahci family drives this controller
#include "../system/kos.h"      // the kurono.ahci.direct flag overrides the choice
#include "../hal/hal.h"

// ahci / sata block driver - see ahci.h for why.

namespace {

// hba global registers (abar + offset)
constexpr uint32_t HBA_CAP     = 0x00;
constexpr uint32_t HBA_GHC     = 0x04;
constexpr uint32_t HBA_IS      = 0x08;
constexpr uint32_t HBA_PI      = 0x0C;   // ports implemented bitmap
constexpr uint32_t HBA_VS      = 0x10;

constexpr uint32_t GHC_HR      = (1u << 0);    // hba reset
constexpr uint32_t GHC_AE      = (1u << 31);   // ahci enable

// per-port registers (abar + 0x100 + port*0x80 + offset)
constexpr uint32_t PORT_BASE   = 0x100;
constexpr uint32_t PORT_STRIDE = 0x80;
constexpr uint32_t P_CLB       = 0x00;
constexpr uint32_t P_CLBU      = 0x04;
constexpr uint32_t P_FB        = 0x08;
constexpr uint32_t P_FBU       = 0x0C;
constexpr uint32_t P_IS        = 0x10;
constexpr uint32_t P_IE        = 0x14;
constexpr uint32_t P_CMD       = 0x18;
constexpr uint32_t P_TFD       = 0x20;
constexpr uint32_t P_SIG       = 0x24;
constexpr uint32_t P_SSTS      = 0x28;
constexpr uint32_t P_SCTL      = 0x2C;
constexpr uint32_t P_SERR      = 0x30;
constexpr uint32_t P_CI        = 0x38;

constexpr uint32_t CMD_ST      = (1u << 0);    // start
constexpr uint32_t CMD_FRE     = (1u << 4);    // fis receive enable
constexpr uint32_t CMD_FR      = (1u << 14);   // fis receive running
constexpr uint32_t CMD_CR      = (1u << 15);   // command list running

// interface, bus and task file errors in PxIS. it is cleared before every command, so what it says is about
// this one; the error bit in PxTFD is still the old command's until the disk answers again
constexpr uint32_t IS_ERRS     = 0x78000000u;
constexpr uint32_t TFD_BSY     = 0x80;
constexpr uint32_t TFD_DRQ     = 0x08;
constexpr uint32_t TFD_ERR     = 0x01;

// port signatures
constexpr uint32_t SIG_ATA     = 0x00000101;

// ata commands
constexpr uint8_t ATA_IDENTIFY       = 0xEC;
constexpr uint8_t ATA_READ_DMA_EXT   = 0x25;
constexpr uint8_t ATA_WRITE_DMA_EXT  = 0x35;
constexpr uint8_t ATA_FLUSH_EXT      = 0xEA;

// one command header, 32 bytes.
struct CmdHeader {
    uint16_t flags;      // cfl:5 a:1 w:1 p:1 r:1 b:1 c:1 rsv:1 pmp:4
    uint16_t prdtl;
    volatile uint32_t prdbc;
    uint32_t ctba;
    uint32_t ctbau;
    uint32_t rsv[4];
} __attribute__((packed));

struct PrdtEntry {
    uint32_t dba;
    uint32_t dbau;
    uint32_t rsv0;
    uint32_t dbc;        // bits 21:0 = byte count - 1; bit 31 = interrupt
} __attribute__((packed));

// entries in one command table's PRDT. 64 entries of up to 4 MiB describe 16 MiB
// even when every page is scattered, and one entry covers it when the pages are
// contiguous.
constexpr uint32_t CMD_PRDT_MAX = 64;

// one ATA READ/WRITE DMA EXT command. a count field of 0 means 65536 sectors,
// which this driver does not need, so a command is capped at 32768 sectors, that
// is 16 MiB at 512 bytes.
constexpr uint32_t AHCI_MAX_SECTORS = 32768;

// command table: 64-byte cfis, 16-byte atapi, 48 reserved, then prdt.
struct CmdTable {
    uint8_t   cfis[64];
    uint8_t   acmd[16];
    uint8_t   rsv[48];
    PrdtEntry prdt[CMD_PRDT_MAX];
} __attribute__((packed));

// host-to-device register fis, 20 bytes.
struct FisRegH2D {
    uint8_t fis_type;
    uint8_t pmport_c;    // bit 7 = c (command, not control)
    uint8_t command;
    uint8_t featurel;
    uint8_t lba0, lba1, lba2, device;
    uint8_t lba3, lba4, lba5, featureh;
    uint8_t countl, counth, icc, control;
    uint8_t rsv1[4];
} __attribute__((packed));

// per-port dma structures. the hba dmas into these by physical address, so they
// come from PMM (identity mapped in the low 4gb) rather than the heap.
struct PortMem {
    CmdHeader* clist;    // 32 headers, 1kb aligned
    uint8_t*   fis;      // 256 bytes, 256 aligned
    CmdTable*  ctbl;     // one table per slot, 128 aligned
    uint8_t*   bounce;   // 128kb dma staging buffer
};
PortMem g_pmem[AHCI_MAX_PORTS] = {};

constexpr uint32_t BOUNCE_BYTES = 128 * 1024;

volatile uint8_t* abar_ptr = nullptr;

// hba can address memory above 4 gb (CAP.S64A, bit 31). when it cannot, every
// dma structure it reads by physical address (command list, FIS area, command
// tables, PRD data) must live below 4 gb or the upper address bits are silently
// dropped and the hba dmas to the wrong frame. resolved once in KdfInit from
// CAP.
bool g_ahci_64bit = false;

// qemu's ich9-ahci controller: intel 8086:2922 with the subsystem id 1af4:1100.
// a real ich9, or any other sata controller, does not match. it is read from the
// pci config in KdfInit.
bool g_ahci_is_qemu = false;

// whether the PRDT is built from the caller's pages (true) or every transfer goes
// through the 128 KiB bounce buffer (false). direct dma is on by default only on
// the qemu controller, the only hardware it has been tested on. kurono.ahci.direct=1
// or 0 overrides it. it is decided once, in KdfInit.
bool g_ahci_direct_dma = false;

// allocate one ahci dma structure. honor the 64-bit capability: a 32-bit-only
// hba gets memory below 4 gb even when pmm's next-fit hint would hand out a
// frame above it (a > 4 gb machine with most low ram already used).
void* ahci_dma_alloc(size_t bytes) {
    if (g_ahci_64bit) return PMM::AllocBytes(bytes);
    void* p = PMM::AllocBytesBelow(bytes, 0x100000000ull);
    // AllocBytesBelow returns null when the low pool is empty; falling back to
    // any frame would hand the hba an address it cannot reach, which is worse
    // than failing this port.
    return p;
}

inline uint32_t rd(uint32_t off) {
    if (!abar_ptr) return 0;
    return *(volatile uint32_t*)(abar_ptr + off);
}
inline void wr(uint32_t off, uint32_t v) {
    if (!abar_ptr) return;
    *(volatile uint32_t*)(abar_ptr + off) = v;
}
inline uint32_t prd(int port, uint32_t off) {
    return rd(PORT_BASE + (uint32_t)port * PORT_STRIDE + off);
}
inline void pwr(int port, uint32_t off, uint32_t v) {
    wr(PORT_BASE + (uint32_t)port * PORT_STRIDE + off, v);
}

// deadline helpers. the spec states these timeouts in wall-clock milliseconds, so the
// loops stop at a deadline and keep an iteration cap only as a backstop.
static constexpr uint64_t AHCI_RESET_TIMEOUT_MS = 1000;   // GHC.HR (spec: 1 s)
static constexpr uint64_t AHCI_PORT_IDLE_MS     = 500;    // PxCMD.CR / PxCMD.FR (spec: 500 ms)
static constexpr uint64_t AHCI_CMD_TIMEOUT_MS   = 5000;   // one ATA command: real disks are slow
static constexpr uint64_t AHCI_IO_TIMEOUT_MS    = 30000;  // a read, write or flush, as linux: a busy disk may pause

// poll `pred` until it returns true or `ms` elapse; `cap` bounds the iterations
// so a dead clock cannot hang the boot. returns true if pred fired.
template <typename Pred>
bool wait_until_ms(Pred pred, uint64_t ms, uint64_t cap) {
    uint64_t t0 = Timer::GetRealMs64();
    for (uint64_t i = 0; i < cap; i++) {
        if (pred()) return true;
        if (Timer::GetRealMs64() - t0 >= ms) break;
        __asm__ __volatile__("pause");
    }
    return pred();
}

// one lock per port. every cpu shares slot 0, the command table and the bounce
// buffer of a port, so a whole transfer holds the lock. no irq path calls ahci,
// so a holder cannot be interrupted and waited on from its own cpu. PortGuard
// takes over a port held by a halted cpu in panic mode, as IoQueueGuard does for nvme.
static Spinlock g_port_lock[AHCI_MAX_PORTS];
static volatile bool g_panic_io = false;

class PortGuard {
public:
    explicit PortGuard(Spinlock& l) : l_(&l) {
        if (!g_panic_io) { l_->Lock(); return; }
        uint32_t lo, hi;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        uint64_t t0 = ((uint64_t)hi << 32) | lo;
        bool forced = false;
        for (uint64_t n = 0; !l_->TryLock(); n++) {
            __asm__ __volatile__("pause; rdtsc" : "=a"(lo), "=d"(hi));
            if ((((uint64_t)hi << 32) | lo) - t0 > 750000000ull || n > 200000000ull) { forced = true; break; }   // ~250 ms at 3 ghz
        }
        if (forced) SerialLogger::Log("[ahci] panic: port lock held by a dead context, taking the port over\r\n");
    }
    ~PortGuard() { l_->Unlock(); }
    PortGuard(const PortGuard&) = delete;
    PortGuard& operator=(const PortGuard&) = delete;
private:
    Spinlock* l_;
};

// builds the PRDT for [buf, buf+bytes) from the caller's own pages, so the transfer does not copy
// through the 128 KiB bounce buffer. returns the entry count. -1 means the buffer cannot go to the hba
// as it is: an odd start, a page a 32-bit-only hba cannot reach, or a page KernelPhysOf cannot
// resolve.
int build_prdt(CmdTable* tbl, const uint8_t* buf, uint32_t bytes) {
    if (!g_ahci_direct_dma) return -1;   // on a real controller only the bounce path is used
    int n = 0;
    uint32_t done = 0;
    while (done < bytes) {
        const uint8_t* p = buf + done;
        // PRDT rules (ahci 1.3.1 sec 4.2.3.3): dba word aligned, dbc is
        // length-1 with bit 0 always 1 (even byte count), at most 4 MiB.
        if (((uintptr_t)p & 1u) != 0) return -1;
        // KernelPhysOf returns any address outside the image and the direct map unchanged. a vmapped
        // page, a stack guard page or a frame with no identity mapping would then get a wrong PRDT
        // address, and va+4096 still looks contiguous. so the translation comes from the page tables,
        // and only pages that are mapped and agree with KernelPhysOf are used.
        uintptr_t va = (uintptr_t)p;
        uint64_t va_page = va & ~(PAGE_SIZE - 1);
        uint64_t phys_page = KernelVMM::QueryMapping(va_page);
        if (!phys_page) return -1;                                       // not mapped
        if (phys_page != KernelPhysOf((const void*)va_page)) return -1;  // not identity/direct
        uint64_t phys = phys_page | (va & (PAGE_SIZE - 1));
        if (!g_ahci_64bit && (phys >> 32)) return -1;  // 32-bit hba: bounce it
        uint32_t seg = (uint32_t)(PAGE_SIZE - (va & (PAGE_SIZE - 1)));
        if (seg > bytes - done) seg = bytes - done;
        if (seg & 1u) return -1;
        if (n > 0) {
            // fold a physically contiguous next page into the previous entry
            PrdtEntry* e = &tbl->prdt[n - 1];
            uint32_t elen = (e->dbc & 0x3FFFFFu) + 1;
            uint64_t eend = (((uint64_t)e->dbau << 32) | e->dba) + elen;
            if (eend == phys && elen + seg <= (4u << 20)) {
                e->dbc = ((elen + seg) - 1) | (e->dbc & 0x80000000u);
                done += seg;
                continue;
            }
        }
        if (n == (int)CMD_PRDT_MAX) return -2;
        tbl->prdt[n].dba  = (uint32_t)phys;
        tbl->prdt[n].dbau = (uint32_t)(phys >> 32);
        tbl->prdt[n].rsv0 = 0;
        tbl->prdt[n].dbc  = seg - 1;
        n++;
        done += seg;
    }
    return n;
}

// matches a whole whitespace-delimited token on the boot command line.
bool cmdline_token(const char* cl, const char* tok) {
    if (!cl) return false;
    for (const char* q = cl; *q; q++) {
        int i = 0;
        while (tok[i] && q[i] == tok[i]) i++;
        if (!tok[i] && (q == cl || q[-1] == ' ') && (q[i] == 0 || q[i] == ' ')) return true;
    }
    return false;
}

// ata identify returns model/serial as byte-swapped 16-bit words.
void ata_string(char* dst, const uint16_t* src, int words, int cap) {
    int n = 0;
    for (int i = 0; i < words && n < cap - 2; i++) {
        dst[n++] = (char)(src[i] >> 8);
        dst[n++] = (char)(src[i] & 0xFF);
    }
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == 0)) n--;
    dst[n] = 0;
}

// blockdev trampolines. ctx carries the port index.
bool bd_read(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    return Ahci::Read((int)(uintptr_t)ctx, lba, count, buf);
}
bool bd_write(void* ctx, uint64_t lba, uint32_t count, const void* buf) {
    return Ahci::Write((int)(uintptr_t)ctx, lba, count, buf);
}
bool bd_flush(void* ctx) {
    return Ahci::Flush((int)(uintptr_t)ctx);
}

}  // namespace

volatile uint8_t* Ahci::s_abar        = nullptr;
AhciPortInfo      Ahci::s_ports[AHCI_MAX_PORTS] = {};
int               Ahci::s_port_count  = 0;
bool              Ahci::s_detected    = false;

bool Ahci::IsDetected()          { return s_detected; }
bool Ahci::IsQemu()              { return g_ahci_is_qemu; }
void Ahci::SetPanicIo(bool on)   { g_panic_io = on; }
int  Ahci::GetPortCount()        { return s_port_count; }
AhciPortInfo* Ahci::GetPort(int i) {
    if (i < 0 || i >= s_port_count) return nullptr;
    return &s_ports[i];
}

bool Ahci::ProbePci(uint64_t* abar_out, uint8_t* bus_out, uint8_t* dev_out, uint8_t* fn_out) {
    // class 0x01 (mass storage), subclass 0x06 (sata), prog-if 0x01 (ahci).
    // buses 0-7 matches what the kld broker scans; ahci controllers live low.
    //
    for (uint16_t bus = 0; bus < 8; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            for (uint8_t fn = 0; fn < 8; fn++) {
                uint16_t vend = PCI::GetVendor((uint8_t)bus, dev, fn);
                if (vend == 0xFFFF) continue;
                uint32_t cls = PCI::GetClassCode((uint8_t)bus, dev, fn);
                if (((cls >> 16) & 0xFF) != 0x01) continue;   // mass storage
                if (((cls >> 8)  & 0xFF) != 0x06) continue;   // sata
                if ((cls & 0xFF) != 0x01) continue;           // ahci progif

                // abar is bar5, always a 32-bit memory bar per the spec.
                uint32_t bar5 = PCI::GetBAR((uint8_t)bus, dev, fn, 5);
                uint64_t base = (uint64_t)(bar5 & ~0xFu);
                if (!base) continue;

                PCI::EnableBusMaster((uint8_t)bus, dev, fn);
                *abar_out = base;
                *bus_out = (uint8_t)bus; *dev_out = dev; *fn_out = fn;
                return true;
            }
        }
    }
    return false;
}

static int g_ahci_kdf_id = -1;

bool Ahci::Init() {
    if (s_detected) return true;

    // kurono.kldtest=ahci (or an explicit take of a sata controller): the KLD
    // container runs the upstream libata/ahci driver on that controller, so the
    // native driver must not reset or own it. nothing changes without the flag.
    //
    if (KldAuto::StorageKldOwned()) {
        SerialLogger::Log("[ahci] native ahci deferred: a kld storage family owns the controller\r\n");
        return false;
    }

    if (g_ahci_kdf_id < 0)
        g_ahci_kdf_id = KDF::RegisterDriver("ahci", &Ahci::KdfInit);
    if (g_ahci_kdf_id < 0) {
        // kdf unavailable: run unsandboxed so storage still comes up. MapMMIO fails
        // without an active driver, so this path is best-effort.
        SerialLogger::Log("[ahci] KDF unavailable; running unsandboxed init\r\n");
        return KdfInit();
    }
    // KDF::Start runs KdfInit inside RunGuarded, which is what sets the active
    // driver that MapMMIO needs.
    bool ok = KDF::Start(g_ahci_kdf_id);
    return ok && s_detected;
}

bool Ahci::KdfInit() {
    if (s_detected) return true;

    uint64_t abar = 0;
    uint8_t bus = 0, dev = 0, fn = 0;
    if (!ProbePci(&abar, &bus, &dev, &fn)) {
        SerialLogger::Log("[ahci] no controller found\r\n");
        return false;
    }

    // the qemu ich9-ahci is intel 8086:2922 with subsystem id 1af4:1100. the choice
    // comes from the controller's own pci config, not from the disk model.
    {
        uint16_t ven  = PCI::GetVendor(bus, dev, fn);
        uint16_t did  = PCI::GetDevice(bus, dev, fn);
        uint16_t sven = PCI::Read16(bus, dev, fn, 0x2C);
        uint16_t sdid = PCI::Read16(bus, dev, fn, 0x2E);
        g_ahci_is_qemu = (ven == 0x8086 && did == 0x2922 && sven == 0x1af4 && sdid == 0x1100);
    }

    // direct dma prdt is the default only on the qemu controller, the only hardware
    // tested so far. a real hba keeps the bounce path. kurono.ahci.direct overrides
    // either way, for a bare-metal test or an a/b run in qemu. the choice is printed
    // once.
    {
        const char* cl  = Kos::Cmdline();
        bool on  = cmdline_token(cl, "kurono.ahci.direct=1");
        bool off = cmdline_token(cl, "kurono.ahci.direct=0");
        g_ahci_direct_dma = off ? false : (on ? true : g_ahci_is_qemu);
        SerialLogger::Log(g_ahci_direct_dma ? "[ahci] direct dma ON" : "[ahci] direct dma off");
        if (off) SerialLogger::Log(" (kurono.ahci.direct=0)");
        else if (on) SerialLogger::Log(" (kurono.ahci.direct=1)");
        else SerialLogger::Log(g_ahci_is_qemu ? " (qemu controller)" : " (bounce path; real controller)");
        SerialLogger::Log("\r\n");
    }

    // map the hba register window. 0x2000 covers globals plus all 32 ports
    // (0x100 + 32*0x80 = 0x1100), through kdf so an access past it hits a guard
    // page instead of unrelated mmio.
    void* win = KDF::MapMMIO(abar, 0x2000ULL);
    if (!win) {
        SerialLogger::Log("[ahci] FATAL: MapMMIO(abar) failed\r\n");
        return false;
    }
    abar_ptr = (volatile uint8_t*)win;
    s_abar   = abar_ptr;

    SerialLogger::Log("[ahci] controller at ");
    SerialLogger::LogDec(bus); SerialLogger::Log(":");
    SerialLogger::LogDec(dev); SerialLogger::Log(".");
    SerialLogger::LogDec(fn);
    SerialLogger::Log(" abar=");
    SerialLogger::LogHex64(abar);
    SerialLogger::Log(" vs=");
    SerialLogger::LogHex(rd(HBA_VS));
    SerialLogger::Log("\r\n");

    // take ownership: set AE, reset, set AE again (the reset clears it).
    wr(HBA_GHC, rd(HBA_GHC) | GHC_AE);
    wr(HBA_GHC, rd(HBA_GHC) | GHC_HR);
    // spec: the hba clears GHC.HR within 1 second. wait that long, not for a
    // fixed iteration count.
    if (!wait_until_ms([&]{ return (rd(HBA_GHC) & GHC_HR) == 0; }, AHCI_RESET_TIMEOUT_MS, 50000000ull)) {
        SerialLogger::Log("[ahci] FATAL: hba reset did not clear\r\n");
        return false;
    }
    wr(HBA_GHC, rd(HBA_GHC) | GHC_AE);

    uint32_t pi = rd(HBA_PI);
    s_port_count = 0;

    // dump what the hba actually reports before filtering on it, so a missing disk
    // does not turn into a guess.
    SerialLogger::Log("[ahci] cap=");
    SerialLogger::LogHex(rd(HBA_CAP));
    SerialLogger::Log(" pi=");
    SerialLogger::LogHex(pi);
    SerialLogger::Log(" ghc=");
    SerialLogger::LogHex(rd(HBA_GHC));
    SerialLogger::Log("\r\n");

    // CAP.S64A (bit 31): the hba can drive 64-bit physical addresses. if it is
    // clear, every dma structure must be below 4 gb (see ahci_dma_alloc).
    g_ahci_64bit = (rd(HBA_CAP) & (1u << 31)) != 0;
    for (int p = 0; p < AHCI_MAX_PORTS; p++) {
        if (!(pi & (1u << p))) continue;
        SerialLogger::Log("[ahci]  port ");
        SerialLogger::LogDec(p);
        SerialLogger::Log(" ssts=");
        SerialLogger::LogHex(prd(p, P_SSTS));
        SerialLogger::Log(" sig=");
        SerialLogger::LogHex(prd(p, P_SIG));
        SerialLogger::Log(" tfd=");
        SerialLogger::LogHex(prd(p, P_TFD));
        SerialLogger::Log(" cmd=");
        SerialLogger::LogHex(prd(p, P_CMD));
        SerialLogger::Log("\r\n");
    }

    // spin every port up first and give them their 100 ms of presence time together. one after the other,
    // six empty ports cost 0.6 s, and with no disk the probe runs more than once: 1.8 s of a 5 s start.
    // every port still has at least 100 ms from its own spin up. kurono.ahci.portwait=1: one by one.
    const bool one_by_one = cmdline_token(Kos::Cmdline(), "kurono.ahci.portwait=1");
    if (!one_by_one) {
        for (int p = 0; p < AHCI_MAX_PORTS; p++) {
            if (!(pi & (1u << p))) continue;
            pwr(p, P_CMD, prd(p, P_CMD) | (1u << 1));   // SUD
            pwr(p, P_SERR, 0xFFFFFFFF);
        }
        wait_until_ms([&]{
            for (int p = 0; p < AHCI_MAX_PORTS; p++)
                if ((pi & (1u << p)) && !(prd(p, P_SSTS) & 0x0F)) return false;
            return true;
        }, 100, 40000000ull);
    }

    for (int port = 0; port < AHCI_MAX_PORTS; port++) {
        if (!(pi & (1u << port))) continue;

        // spin the port up and let the phy settle before believing the status register. reading
        // the link state once right after a reset reports no device on a good disk.
        if (one_by_one) {
            pwr(port, P_CMD, prd(port, P_CMD) | (1u << 1));   // SUD
            pwr(port, P_SERR, 0xFFFFFFFF);
        }

        uint32_t ssts = 0, det = 0, ipm = 0;
        auto read_ssts = [&]{
            ssts = prd(port, P_SSTS);
            det  = ssts & 0x0F;
            ipm  = (ssts >> 8) & 0x0F;
        };
        // two phases so an empty port does not cost the whole budget. no device means nothing
        // answered, while a negotiating device gets the full second.
        read_ssts();
        if (det == 0 && one_by_one)
            wait_until_ms([&]{ read_ssts(); return det != 0; }, 100, 40000000ull);   // presence: 100 ms
        if (det != 0)
            wait_until_ms([&]{ read_ssts(); return det == 3 && ipm == 1; }, AHCI_RESET_TIMEOUT_MS, 800000000ull);
        if (det != 3 || ipm != 1) continue;          // no device / not active

        // bring the port up before reading the signature. the controller latches it from the
        // device's first response, which only arrives once receive is enabled.
        if (!PortReset(port)) continue;

        uint32_t sig = prd(port, P_SIG);
        if (sig != SIG_ATA) {
            SerialLogger::Log("[ahci] port ");
            SerialLogger::LogDec(port);
            SerialLogger::Log(" not plain ata (sig=");
            SerialLogger::LogHex(sig);
            SerialLogger::Log("), skipping\r\n");
            continue;                                 // atapi / port multiplier
        }

        AhciPortInfo info = {};
        if (!PortIdentify(port, &info)) {
            SerialLogger::Log("[ahci] port ");
            SerialLogger::LogDec(port);
            SerialLogger::Log(" identify failed\r\n");
            continue;
        }
        info.present = true;
        info.port    = port;
        s_ports[s_port_count] = info;

        // register with the block layer. name them sda, sdb, ... in discovery
        // order, matching what a user typing `lsblk` expects to see.
        BlockDevice bd = {};
        bd.name[0] = 's'; bd.name[1] = 'd';
        bd.name[2] = (char)('a' + s_port_count); bd.name[3] = 0;
        bd.driver[0] = 'a'; bd.driver[1] = 'h'; bd.driver[2] = 'c';
        bd.driver[3] = 'i'; bd.driver[4] = 0;
        for (int i = 0; i < 47 && info.model[i]; i++) bd.model[i] = info.model[i];
        bd.capacity_lba = info.sectors;
        bd.sector_size  = info.sector_size;
        bd.removable    = false;
        bd.ctx   = (void*)(uintptr_t)port;
        bd.read  = bd_read;
        bd.write = bd_write;
        bd.flush = bd_flush;
        BlockDev::Register(bd);

        s_port_count++;
    }

    s_detected = (s_port_count > 0);
    // the other systems' partitions on every disk, before anything can write one
    for (int i = 0; i < s_port_count; i++)
        if (s_ports[i].present)
            ForeignParts::Scan(&g_ahci_ft[s_ports[i].port], ahci_ft_read, (void*)(intptr_t)s_ports[i].port,
                               s_ports[i].sector_size, s_ports[i].sectors, 0, 0, "sata");
    SerialLogger::Log("[ahci] ");
    SerialLogger::LogDec(s_port_count);
    SerialLogger::Log(" disk(s) online\r\n");
    return s_detected;
}

bool Ahci::PortReset(int port) {
    // stop the port before touching CLB/FB - the spec requires ST and FRE clear
    // and CR/FR observed low before the pointers may be rewritten. it also
    // states software should wait at least 500 ms for CR (and again for FR) to
    // read back 0. a fixed spin count only gives that on a fast core; use the
    // spec deadline.
    pwr(port, P_CMD, prd(port, P_CMD) & ~CMD_ST);
    wait_until_ms([&]{ return (prd(port, P_CMD) & CMD_CR) == 0; }, AHCI_PORT_IDLE_MS, 40000000ull);
    pwr(port, P_CMD, prd(port, P_CMD) & ~CMD_FRE);
    wait_until_ms([&]{ return (prd(port, P_CMD) & CMD_FR) == 0; }, AHCI_PORT_IDLE_MS, 40000000ull);

    PortMem& pm = g_pmem[port];
    if (!pm.clist) {
        // one page each for the command list and fis area (both need far less
        // but a page is the allocator's unit and keeps alignment trivial), one
        // for the command tables, and a 128kb dma staging buffer.
        pm.clist  = (CmdHeader*)ahci_dma_alloc(4096);
        pm.fis    = (uint8_t*)  ahci_dma_alloc(4096);
        pm.ctbl   = (CmdTable*) ahci_dma_alloc(sizeof(CmdTable) * 32);
        pm.bounce = (uint8_t*)  ahci_dma_alloc(BOUNCE_BYTES);
        if (!pm.clist || !pm.fis || !pm.ctbl || !pm.bounce) {
            SerialLogger::Log("[ahci] FATAL: dma alloc failed\r\n");
            return false;
        }
        // a 32-bit-only hba that reads a structure above 4 GB would dma to the wrong
        // frame, because the upper bits are dropped. the message names this case so it
        // stands out in a hardware log.
        if (!g_ahci_64bit && (KernelPhysOf(pm.bounce) >> 32))
            SerialLogger::Log("[dmacheck] ahci bounce buffer above 4 gb on a 32-bit hba\r\n");
    }

    uint8_t* cl = (uint8_t*)pm.clist;
    for (uint32_t i = 0; i < 4096; i++) cl[i] = 0;
    for (uint32_t i = 0; i < 4096; i++) pm.fis[i] = 0;

    // pmm hands back identity-mapped low memory, so the virtual address is the
    // physical address the hba needs.
    uint64_t clb = KernelPhysOf(pm.clist);
    uint64_t fb  = KernelPhysOf(pm.fis);
    pwr(port, P_CLB,  (uint32_t)(clb & 0xFFFFFFFF));
    pwr(port, P_CLBU, (uint32_t)(clb >> 32));
    pwr(port, P_FB,   (uint32_t)(fb & 0xFFFFFFFF));
    pwr(port, P_FBU,  (uint32_t)(fb >> 32));

    // point each command header at its own table.
    for (int slot = 0; slot < 32; slot++) {
        uint64_t ct = KernelPhysOf(&pm.ctbl[slot]);
        pm.clist[slot].prdtl = 1;
        pm.clist[slot].ctba  = (uint32_t)(ct & 0xFFFFFFFF);
        pm.clist[slot].ctbau = (uint32_t)(ct >> 32);
    }

    pwr(port, P_SERR, 0xFFFFFFFF);   // write-1-to-clear
    pwr(port, P_IS,   0xFFFFFFFF);
    pwr(port, P_IE,   0);            // polled, no interrupts yet

    pwr(port, P_CMD, prd(port, P_CMD) | CMD_FRE);
    // wait for the device to go idle before starting the command engine.
    // a disk that was just COMRESET/identify can hold BSY|DRQ for a while; use
    // the command budget, not a fixed spin count.
    wait_until_ms([&]{ return (prd(port, P_TFD) & (TFD_BSY | TFD_DRQ)) == 0; }, AHCI_CMD_TIMEOUT_MS, 200000000ull);
    if (prd(port, P_TFD) & (TFD_BSY | TFD_DRQ)) return false;
    pwr(port, P_CMD, prd(port, P_CMD) | CMD_ST);
    return true;
}

// ahci 1.3.1 sec 6.2.2: after an error the hba has stopped the command list, and it starts again only when
// ST goes off and on. the error bit also stays in PxTFD until then, and the next command took it for its own:
// one bad sector and the whole disk was gone. ST off also ends a command that is still running, so a late
// write cannot come after the next one has filled its table and buffer. under the port's lock
void Ahci::Recover(int port) {
    if (g_panic_io) { pwr(port, P_CMD, prd(port, P_CMD) & ~CMD_ST); pwr(port, P_SERR, 0xFFFFFFFF); pwr(port, P_CMD, prd(port, P_CMD) | CMD_ST); return; }
    pwr(port, P_CMD, prd(port, P_CMD) & ~CMD_ST);
    wait_until_ms([&]{ return (prd(port, P_CMD) & CMD_CR) == 0; }, AHCI_PORT_IDLE_MS, 40000000ull);
    const bool stuck = (prd(port, P_CMD) & CMD_CR) || (prd(port, P_TFD) & (TFD_BSY | TFD_DRQ));
    if (stuck) {   // the disk itself hangs in the old command: reset the link (sec 10.4.2)
        pwr(port, P_SCTL, (prd(port, P_SCTL) & ~0xFu) | 1u);
        wait_until_ms([&]{ return false; }, 2, 8000000ull);
        pwr(port, P_SCTL, prd(port, P_SCTL) & ~0xFu);
        wait_until_ms([&]{ return (prd(port, P_SSTS) & 0xF0F) == 0x103; }, 5000, 800000000ull);
    }
    const bool ok = PortReset(port);
    SerialLogger::Log(ok ? "[ahci] port started again after an error: " : "[ahci] port did not come back after an error: ");
    SerialLogger::LogDec(port); SerialLogger::Log(stuck ? " (link reset)\r\n" : "\r\n");
}

int Ahci::FindFreeSlot(int port) {
    uint32_t used = prd(port, P_CI);
    for (int i = 0; i < 32; i++) if (!(used & (1u << i))) return i;
    return -1;
}

bool Ahci::RunCommand(int port, int slot, bool slow) {
    // clear stale status, issue, then poll CI until the bit clears.
    pwr(port, P_IS, 0xFFFFFFFF);
    // the hba fetches the command header, fis and prdt by dma once CI is set;
    // a compiler barrier keeps those (non-volatile) stores above from being
    // sunk past the volatile CI doorbell. usb.cpp and e1000 already do this.
    //
    __asm__ __volatile__("" ::: "memory");
    pwr(port, P_CI, 1u << slot);

    // a spinning disk's seek and rotational latency alone is several ms and can reach
    // hundreds under load, while qemu completes instantly so it never shows. wait the
    // command budget instead of a fixed pause count.
    bool done = wait_until_ms([&]{
        if (prd(port, P_IS) & IS_ERRS) return true;     // bail on error too
        return (prd(port, P_CI) & (1u << slot)) == 0;
    }, slow ? AHCI_IO_TIMEOUT_MS : AHCI_CMD_TIMEOUT_MS, slow ? 2000000000ull : 200000000ull);

    if (prd(port, P_IS) & IS_ERRS) {
        SerialLogger::Log("[ahci] port ");
        SerialLogger::LogDec(port);
        SerialLogger::Log(" task-file error tfd=");
        SerialLogger::LogHex(prd(port, P_TFD));
        SerialLogger::Log(" serr=");
        SerialLogger::LogHex(prd(port, P_SERR));
        SerialLogger::Log("\r\n");
        if (s_detected) Recover(port); else pwr(port, P_SERR, 0xFFFFFFFF);
        return false;
    }
    if (!done || (prd(port, P_CI) & (1u << slot))) {
        SerialLogger::Log("[ahci] port ");
        SerialLogger::LogDec(port);
        SerialLogger::Log(" command timeout\r\n");
        if (s_detected) Recover(port);
        return false;
    }
    return true;
}

bool Ahci::PortIdentify(int port, AhciPortInfo* info) {
    PortMem& pm = g_pmem[port];
    int slot = FindFreeSlot(port);
    if (slot < 0) return false;

    CmdHeader* hdr = &pm.clist[slot];
    hdr->flags = (uint16_t)(sizeof(FisRegH2D) / 4);   // cfl, w=0 (device->host)
    hdr->prdtl = 1;
    hdr->prdbc = 0;

    CmdTable* tbl = &pm.ctbl[slot];
    for (uint32_t i = 0; i < sizeof(CmdTable); i++) ((uint8_t*)tbl)[i] = 0;

    uint64_t bph = KernelPhysOf(pm.bounce);
    tbl->prdt[0].dba  = (uint32_t)(bph & 0xFFFFFFFF);
    tbl->prdt[0].dbau = (uint32_t)(bph >> 32);
    tbl->prdt[0].dbc  = 512 - 1;                      // identify returns 512 bytes

    FisRegH2D* fis = (FisRegH2D*)tbl->cfis;
    fis->fis_type = 0x27;
    fis->pmport_c = 0x80;
    fis->command  = ATA_IDENTIFY;
    fis->device   = 0;

    if (!RunCommand(port, slot)) return false;

    const uint16_t* id = (const uint16_t*)pm.bounce;
    ata_string(info->model,  id + 27, 20, (int)sizeof(info->model));
    ata_string(info->serial, id + 10, 10, (int)sizeof(info->serial));

    // word 83 bit 10 = lba48 supported. words 100..103 hold the 48-bit count;
    // words 60..61 the 28-bit one.
    uint64_t sectors = 0;
    if (id[83] & (1u << 10)) {
        sectors = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                  ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    }
    if (!sectors) sectors = (uint64_t)id[60] | ((uint64_t)id[61] << 16);
    if (!sectors) return false;

    // word 106: bit 14 set + bit 12 set means a logical sector larger than 512,
    // with the size in words 117..118. otherwise assume 512.
    uint32_t ssz = 512;
    if ((id[106] & (1u << 14)) && (id[106] & (1u << 12))) {
        uint32_t words = (uint32_t)id[117] | ((uint32_t)id[118] << 16);
        if (words >= 256 && words <= 4096) ssz = words * 2;
    }

    info->sectors     = sectors;
    info->sector_size = ssz;

    SerialLogger::Log("[ahci] port ");
    SerialLogger::LogDec(port);
    SerialLogger::Log(" ");
    SerialLogger::Log(info->model);
    SerialLogger::Log(" sectors=");
    SerialLogger::LogDec((int)sectors);
    SerialLogger::Log(" ssz=");
    SerialLogger::LogDec((int)ssz);
    SerialLogger::Log("\r\n");
    return true;
}

namespace {

// shared body for read and write - identical except the ata opcode, the header's
// write bit, and which way the bounce copy runs.
bool ahci_xfer(int port, uint64_t lba, uint32_t count, void* buf, bool write) {
    if (!Ahci::IsDetected() || !buf || count == 0) return false;

    AhciPortInfo* pi = nullptr;
    for (int i = 0; i < Ahci::GetPortCount(); i++) {
        AhciPortInfo* p = Ahci::GetPort(i);
        if (p && p->port == port) { pi = p; break; }
    }
    if (!pi) return false;

    // one transfer at a time on this port. slot 0 and the command table are shared
    // by every cpu.
    PortGuard pg(g_port_lock[port]);
    PortMem& pm = g_pmem[port];
    const uint32_t ssz = pi->sector_size;
    const uint32_t max_bounce_sec = BOUNCE_BYTES / ssz;
    uint8_t* user = (uint8_t*)buf;

    while (count > 0) {
        // one command covers at most 16 MiB. dma straight from the caller's pages when possible. the
        // pmm keeps a large buffer's frames contiguous, so the PRDT folds into a few entries and
        // nothing is copied. bounce only a buffer the hba cannot take as it is. the byte cap matters
        // too: on a disk with 4 KiB sectors, 32768 sectors would be 128 MiB.
        const uint32_t max_cmd = (16u * 1024u * 1024u / ssz) < AHCI_MAX_SECTORS
                               ? (16u * 1024u * 1024u / ssz) : AHCI_MAX_SECTORS;
        uint32_t chunk = count > max_cmd ? max_cmd : count;
        uint32_t bytes = chunk * ssz;
        int nprd = build_prdt(&pm.ctbl[0], user, bytes);
        while (nprd == -2 && chunk > 1) {          // physically scattered: smaller command
            chunk = (chunk + 1) / 2;
            bytes = chunk * ssz;
            nprd  = build_prdt(&pm.ctbl[0], user, bytes);
        }
        const bool bounced = (nprd < 0);
        if (bounced) {
            chunk = count > max_bounce_sec ? max_bounce_sec : count;
            bytes = chunk * ssz;
            nprd  = 1;
            if (write) memcpy(pm.bounce, user, bytes);
        }

        // one outstanding command per port: this is a rescue-path driver and the
        // polling loop below cannot track several in flight anyway. NCQ would
        // need the irq path first.
        const int slot = 0;

        CmdHeader* hdr = &pm.clist[slot];
        hdr->flags = (uint16_t)((sizeof(FisRegH2D) / 4) | (write ? (1u << 6) : 0));
        hdr->prdtl = (uint16_t)nprd;
        hdr->prdbc = 0;

        CmdTable* tbl = &pm.ctbl[slot];
        for (uint32_t i = 0; i < 64 + 16 + 48; i++) ((uint8_t*)tbl)[i] = 0;

        if (bounced) {
            uint64_t bph = KernelPhysOf(pm.bounce);
            tbl->prdt[0].dba  = (uint32_t)(bph & 0xFFFFFFFF);
            tbl->prdt[0].dbau = (uint32_t)(bph >> 32);
            tbl->prdt[0].rsv0 = 0;
            tbl->prdt[0].dbc  = bytes - 1;
        }

        // PRDT rules for every dma entry: address aligned, length encoded as count minus one
        // and even, at most 4 mb, and the entries match the command size. qemu is lenient; a
        // real controller is not.
        {
            uint64_t total = 0;
            bool ok_rules = true;
            for (int i = 0; i < nprd; i++) {
                uint32_t dbc = tbl->prdt[i].dbc;
                total += (dbc & 0x3FFFFFu) + 1;
                if ((dbc & 1u) == 0 || (dbc & ~0x3FFFFFu) != 0 || (tbl->prdt[i].dba & 1u) != 0)
                    ok_rules = false;
            }
            if (!ok_rules || total != bytes) {
                SerialLogger::Log("[dmacheck] ahci PRD bad bytes=");
                SerialLogger::LogDec((int)bytes);
                SerialLogger::Log(" total=");
                SerialLogger::LogDec((int)total);
                SerialLogger::Log(" n=");
                SerialLogger::LogDec(nprd);
                SerialLogger::Log("\r\n");
            }
        }

        FisRegH2D* fis = (FisRegH2D*)tbl->cfis;
        fis->fis_type = 0x27;
        fis->pmport_c = 0x80;
        fis->command  = write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT;
        fis->lba0 = (uint8_t)(lba & 0xFF);
        fis->lba1 = (uint8_t)((lba >> 8) & 0xFF);
        fis->lba2 = (uint8_t)((lba >> 16) & 0xFF);
        fis->device = 0x40;                        // lba mode
        fis->lba3 = (uint8_t)((lba >> 24) & 0xFF);
        fis->lba4 = (uint8_t)((lba >> 32) & 0xFF);
        fis->lba5 = (uint8_t)((lba >> 40) & 0xFF);
        fis->countl = (uint8_t)(chunk & 0xFF);
        fis->counth = (uint8_t)((chunk >> 8) & 0xFF);

        // RunCommand is private; go through the public wrappers' shared path by
        // issuing here with the same poll logic. barrier before the CI doorbell
        // for the same reason as RunCommand: the fis/prdt writes above must be
        // visible before the hba fetches them.
        pwr(port, P_IS, 0xFFFFFFFF);
        __asm__ __volatile__("" ::: "memory");
        pwr(port, P_CI, 1u << slot);
        // same wall-clock command budget as RunCommand: a real disk's per-command
        // latency is milliseconds, not the ~1.7 ms 100000 pauses gives.
        bool completed = wait_until_ms([&]{
            if (prd(port, P_IS) & IS_ERRS) return true;
            return (prd(port, P_CI) & (1u << slot)) == 0;
        }, AHCI_IO_TIMEOUT_MS, 2000000000ull);
        bool ok = completed && !(prd(port, P_CI) & (1u << slot)) && !(prd(port, P_IS) & IS_ERRS);

        if (!ok) {
            SerialLogger::Log("[ahci] xfer fail port=");
            SerialLogger::LogDec(port);
            SerialLogger::Log(" lba=");
            SerialLogger::LogDec((int)lba);
            SerialLogger::Log(" tfd=");
            SerialLogger::LogHex(prd(port, P_TFD));
            SerialLogger::Log("\r\n");
            Ahci::Recover(port);
            return false;
        }

        if (!write && bounced) memcpy(user, pm.bounce, bytes);

        user  += bytes;
        lba   += chunk;
        count -= chunk;
    }
    return true;
}

}  // namespace

static volatile uint32_t g_ahci_inflight = 0;   // /proc/stat procs_blocked
uint32_t ahci_io_inflight() { return __atomic_load_n(&g_ahci_inflight, __ATOMIC_RELAXED); }

// closed from SleepStop until the ports are up again
static volatile uint32_t g_ahci_gate = 0;
static void ahci_enter() {
    for (;;) {
        __atomic_add_fetch(&g_ahci_inflight, 1, __ATOMIC_SEQ_CST);
        if (__builtin_expect(!__atomic_load_n(&g_ahci_gate, __ATOMIC_SEQ_CST), 1)) return;
        __atomic_sub_fetch(&g_ahci_inflight, 1, __ATOMIC_SEQ_CST);
        Suspend::WaitGate(&g_ahci_gate);
    }
}

bool Ahci::Read(int port, uint64_t lba, uint32_t count, void* buf) {
    ahci_enter();
    const bool ok = ahci_xfer(port, lba, count, buf, false);
    __atomic_sub_fetch(&g_ahci_inflight, 1, __ATOMIC_RELAXED);
    return ok;
}

static bool ahci_ft_read(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    return Ahci::Read((int)(intptr_t)ctx, lba, count, buf);
}

// s_ports is in discovery order; the table and the callers use the hardware port
static const AhciPortInfo* ahci_ft_info(int port) {
    for (int i = 0; i < Ahci::GetPortCount(); i++) {
        const AhciPortInfo* p = Ahci::GetPort(i);
        if (p && p->present && p->port == port) return p;
    }
    return nullptr;
}

// the shared ESP an install wrote on this port (installer_disk.cpp): exactly that
// one range skips the other-systems table and the guard, nothing else. one slot,
// end <= lo clears it. a gpt partition, so a write wholly inside it cannot
// overlap another.
static volatile int      g_ahci_esp_port = -1;
static volatile uint64_t g_ahci_esp_lo = 0, g_ahci_esp_end = 0;
void Ahci::SetEspWindow(int port, uint64_t lo, uint64_t end) {
    __atomic_store_n(&g_ahci_esp_end, 0ull, __ATOMIC_RELEASE);
    if (end <= lo || port < 0) { g_ahci_esp_port = -1; return; }
    g_ahci_esp_port = port;
    g_ahci_esp_lo = lo;
    __atomic_store_n(&g_ahci_esp_end, end, __ATOMIC_RELEASE);
}
static bool ahci_esp_allows(int port, uint64_t lba, uint64_t count) {
    uint64_t e = lba + count;
    uint64_t le = __atomic_load_n(&g_ahci_esp_end, __ATOMIC_ACQUIRE);
    return le && g_ahci_esp_port == port && e >= lba && lba >= g_ahci_esp_lo && e <= le;
}

void Ahci::RescanForeign(int port) {
    if (port < 0 || port >= AHCI_MAX_PORTS) return;
    const AhciPortInfo* pi = ahci_ft_info(port);
    if (!pi) return;
    ForeignParts::Reset(&g_ahci_ft[port]);
    ForeignParts::Scan(&g_ahci_ft[port], ahci_ft_read, (void*)(intptr_t)port, pi->sector_size, pi->sectors, 0, 0, "sata");
}

bool Ahci::Write(int port, uint64_t lba, uint32_t count, const void* buf) {
    if (HotHold::RefuseOther("sata")) return false;
    if (DiskLog::LiveUsb()) {   // a live stick never writes the machine's own sata disks
        static int s_live = 0;
        if (s_live++ < 8) SerialLogger::Log("[diskguard] REFUSED sata write on a live usb stick\r\n");
        return false;
    }
    if (port < 0 || port >= AHCI_MAX_PORTS) return false;
    const bool esp = ahci_esp_allows(port, lba, count);
    {
        const AhciPortInfo* pi = ahci_ft_info(port);
        if (!pi) return false;
        // the backup target is not another system's partition for the length of the job
        if (!esp && !ForeignParts::GptLiftAllows(1, port, lba, count) &&
            !NVMe::BackupWindowAllows(1, port, lba, count) &&
            ForeignParts::Refuse(&g_ahci_ft[port], lba, count, ahci_ft_read, (void*)(intptr_t)port,
                                 pi->sector_size, pi->sectors, "sata")) return false;
    }
    // the bare-metal write guard has no sata window: guarded = read-only.
    if (NVMe::WriteGuardOn() && !esp && !NVMe::BackupWindowAllows(1, port, lba, count)) {
        // logged once per boot, so a retrying caller does not flood the serial line and
        // the disk log.
        static bool s_logged = false;
        if (!s_logged) { s_logged = true; SerialLogger::Log("[diskguard] REFUSED ahci write (further refusals not logged)\r\n"); }
        return false;
    }
    ahci_enter();
    const bool ok = ahci_xfer(port, lba, count, (void*)buf, true);
    __atomic_sub_fetch(&g_ahci_inflight, 1, __ATOMIC_RELAXED);
    return ok;
}

bool Ahci::NoData(int port, uint8_t command) {
    if (!s_detected) return false;
    PortMem& pm = g_pmem[port];
    if (!pm.clist) return false;

    PortGuard pg(g_port_lock[port]);   // slot 0 is shared with read and write.
    int slot = 0;
    CmdHeader* hdr = &pm.clist[slot];
    hdr->flags = (uint16_t)(sizeof(FisRegH2D) / 4);
    hdr->prdtl = 0;
    hdr->prdbc = 0;

    CmdTable* tbl = &pm.ctbl[slot];
    for (uint32_t i = 0; i < 64; i++) ((uint8_t*)tbl)[i] = 0;

    FisRegH2D* fis = (FisRegH2D*)tbl->cfis;
    fis->fis_type = 0x27;
    fis->pmport_c = 0x80;
    fis->command  = command;
    fis->device   = 0x40;

    return RunCommand(port, slot, true);   // a cache flush may take long
}

bool Ahci::Flush(int port) {
    ahci_enter();
    const bool ok = NoData(port, ATA_FLUSH_EXT);
    __atomic_sub_fetch(&g_ahci_inflight, 1, __ATOMIC_RELAXED);
    return ok;
}

// a disk writes its cache out and parks its heads before the power goes
void Ahci::SleepStop() {
    __atomic_store_n(&g_ahci_gate, 1u, __ATOMIC_SEQ_CST);
    if (!s_detected) return;
    uint64_t t0 = Timer::GetRealMs64();
    while (__atomic_load_n(&g_ahci_inflight, __ATOMIC_ACQUIRE) && Timer::GetRealMs64() - t0 < 10000) Scheduler::SleepMs(1);
    for (int i = 0; i < s_port_count; i++) {
        int p = s_ports[i].port;
        NoData(p, ATA_FLUSH_EXT);
        NoData(p, 0xE0);   // standby immediate
        pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_ST);
    }
    SerialLogger::Log("[ahci] disks parked for sleep\r\n");
}

void Ahci::SleepStart() {
    if (s_detected) {
        wr(HBA_GHC, rd(HBA_GHC) | GHC_AE);
        for (int i = 0; i < s_port_count; i++) {
            const int p = s_ports[i].port;
            pwr(p, P_CMD, prd(p, P_CMD) | (1u << 1));
            wait_until_ms([&]{ return (prd(p, P_SSTS) & 0xF0F) == 0x103; }, 5000, 800000000ull);
            AhciPortInfo now = {};
            // a spinning disk answers identify only once it turns
            bool ok = PortReset(p) && PortIdentify(p, &now);
            if (ok && (now.sectors != s_ports[i].sectors || now.sector_size != s_ports[i].sector_size)) {
                s_ports[i].sectors = 0;   // another disk: every transfer is out of range
                ok = false;
            }
            SerialLogger::Log(ok ? "[ahci] port back after sleep: " : "[ahci] port did NOT come back after sleep: ");
            SerialLogger::LogDec(p); SerialLogger::Log("\r\n");
        }
    }
    __atomic_store_n(&g_ahci_gate, 0u, __ATOMIC_SEQ_CST);
}

// end of file.
