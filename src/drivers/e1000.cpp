//  intel e1000 (82540em) ethernet driver for kurono os
//  real pci network card driver - works with qemu -device e1000

#include "../hotswap/hotswap.h"
#include "../proc/spinlock.h"
#include "../hyper/load.h"
#include "e1000.h"
#include "../virt/pci_passthrough.h"   // reserved functions
#include "../kernel/pci.h"   // locked pci config access
#include "serial.h"
#include "igc.h"   // fallback backend: i225/i226/82576 behind the same E1000:: api
#include "../kernel/kld_broker.h"   // kld backend: eth0 served by a linux driver container
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../kernel/kimage.h"   // high-linked kernel: dma addresses are not kernel vas
#include "../kernel/vmm.h"     // map the bar as uncached mmio, and map a 64-bit bar
#include "timer.h"   // GetRealMs64: tsc ms clock for the reset handshake

// static member definitions
bool E1000::detected = false;
uint64_t E1000::mmio_base = 0;
static uint8_t g_e1000_bus = 0, g_e1000_slot = 0;   // where Detect found it
bool E1000::g_dma_32bit = false;
uint8_t E1000::mac[6] = {0};

E1000_RXDesc E1000::rx_descs[E1000_NUM_RX_DESC] __attribute__((aligned(16)));
static volatile int g_poll_busy = 0;   // see E1000::Poll
E1000_TXDesc E1000::tx_descs[E1000_NUM_TX_DESC] __attribute__((aligned(16)));
uint8_t* E1000::rx_buffers = nullptr;
uint8_t* E1000::tx_buffers = nullptr;

uint16_t E1000::rx_cur = 0;
uint16_t E1000::tx_cur = 0;

E1000_PacketHandler E1000::packet_handler = nullptr;
uint32_t E1000::tx_count = 0;
uint32_t E1000::rx_count = 0;
uint32_t E1000::tx_bytes = 0;
uint32_t E1000::rx_bytes = 0;
uint32_t E1000::rx_missed = 0;

static const uint16_t E1000_MAX_TX_FRAME = 1518;

// true when no e1000 exists but an igc/igb nic is bound; every public E1000::
// call then forwards to Igc so tcpip/network keep one nic api.
static bool g_use_igc = false;
// true when kurono.kld=1 hands eth0 to the KLD container (an unmodified linux
// driver in ring 3). the native driver then never touches the nic.
static bool g_use_kld = false;

uint32_t E1000::PciRead(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t addr = (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) | (offset & 0xFC);
    return PCI::Read32Raw(addr);
}

void E1000::PciWrite(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t value) {
    uint32_t addr = (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) | (offset & 0xFC);
    PCI::Write32Raw(addr, value);
}

bool E1000::ScanPCI() {
    // enumerate pci bus to find e1000 device
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint32_t id = PciRead((uint8_t)bus, slot, 0, 0);
            uint16_t vendor = id & 0xFFFF;
            uint16_t device = (id >> 16) & 0xFFFF;

            if (vendor == E1000_VENDOR_ID && PCIPassthrough::IsReserved((uint8_t)bus, slot, 0)) continue;   // kurono.vm.pt
            if (vendor == E1000_VENDOR_ID &&
                (device == E1000_DEVICE_ID || device == E1000_DEVICE_ID2 || device == E1000_DEVICE_ID3)) {

                SerialLogger::Log("[E1000] Found at PCI ");
                SerialLogger::LogDec(bus);
                SerialLogger::Log(":");
                SerialLogger::LogDec(slot);
                SerialLogger::Log(" device=0x");
                SerialLogger::LogHex(device);
                SerialLogger::Log("\r\n");

                // read bar0. a memory bar can be 64-bit (type bits 10b), in which
                // case the high 32 bits live in bar1: a uefi firmware (ovmf, and
                // real boards) may place the nic bar above 4 GiB, where taking only
                // the low dword yields a null base and every register read returns
                // 0/0xff. only a 64-bit memory bar has the high half.
                uint32_t bar0 = PciRead((uint8_t)bus, slot, 0, 0x10);
                if (bar0 & 1) {
                    // i/o space - not expected for e1000
                    SerialLogger::Log("[E1000] BAR0 is I/O space, skipping\r\n");
                    continue;
                }
                uint64_t bar_phys = (uint64_t)(bar0 & 0xFFFFFFF0u);
                if (((bar0 >> 1) & 0x3) == 0x2)
                    bar_phys |= ((uint64_t)PciRead((uint8_t)bus, slot, 0, 0x14) << 32);
                if (!bar_phys) {
                    SerialLogger::Log("[E1000] BAR0 unassigned, skipping\r\n");
                    continue;
                }

                // the bar is device mmio and must be mapped uncached. a write-back mmio page caches register
                // reads and writes on real hardware, which qemu never shows. map the register window PCD, 128 KiB
                // for the whole 8254x register file.
                for (uint64_t p = bar_phys & ~0xFFFULL;
                     p < (bar_phys & ~0xFFFULL) + 0x20000ULL; p += 0x1000ULL)
                    KernelVMM::MapPage(p, p, PTE_PRESENT | PTE_WRITABLE | PTE_PCD | PTE_NX);
                mmio_base = bar_phys;

                SerialLogger::Log("[E1000] MMIO base: 0x");
                SerialLogger::LogHex64(bar_phys);
                if (bar_phys >> 32) { SerialLogger::Log(" (high "); SerialLogger::LogHex((uint32_t)(bar_phys >> 32)); SerialLogger::Log(")"); }
                SerialLogger::Log("\r\n");

                // enable bus mastering + memory space BEFORE any mmio read: while
                // memory decoding is off the bar reads back all-ones/0xff, so the
                // STATUS read below would be garbage (it would look like PCI-X).
                uint32_t cmd = PciRead((uint8_t)bus, slot, 0, 0x04);
                cmd |= (1 << 1) | ((Hyper::Active() || HotSwap::Warm()) ? 0 : 1 << 2);  // memory space. under the hypervisor: the bus after the reset, an old receive ring must not run on
                g_e1000_bus = (uint8_t)bus; g_e1000_slot = slot;
                PciWrite((uint8_t)bus, slot, 0, 0x04, cmd);

                // 32-bit-dma mask unless the part is on a PCI-X bus (see the struct
                // comment / linux e1000_probe). bus type comes from the MAC STATUS
                // register (0x0008) bit 13 PCIX_MODE, exactly like e1000_get_bus_info
                // - it is not in pci config space. qemu's 82540em is plain pci
                // (bit clear), so this keeps the rings low there too.
                g_dma_32bit = (ReadReg(E1000_STATUS) & E1000_STATUS_PCIX_MODE) == 0;
                SerialLogger::Log("[E1000] dma mask: ");
                SerialLogger::Log(g_dma_32bit ? "32-bit (rings/buffers kept below 4 GiB)" : "64-bit (PCI-X)");
                SerialLogger::Log("\r\n");

                detected = true;
                return true;
            }
        }
    }
    return false;
}

void E1000::WriteReg(uint16_t offset, uint32_t value) {
    *((volatile uint32_t*)(uintptr_t)(mmio_base + offset)) = value;
}

uint32_t E1000::ReadReg(uint16_t offset) {
    return *((volatile uint32_t*)(uintptr_t)(mmio_base + offset));
}

void E1000::ReadMAC() {
    // method 1: try reading from eeprom
    bool eeprom_exists = false;

    // check if eeprom exists by writing to eerd and checking if done bit sets
    WriteReg(E1000_EERD, 0x01);  // read word 0
    for (int i = 0; i < 1000; i++) {
        uint32_t val = ReadReg(E1000_EERD);
        if (val & (1 << 4)) {  // done bit
            eeprom_exists = true;
            break;
        }
    }

    if (eeprom_exists) {
        // read mac from eeprom (3 words, starting at offset 0)
        for (int i = 0; i < 3; i++) {
            WriteReg(E1000_EERD, ((uint32_t)i << 8) | 0x01);
            uint32_t val;
            int timeout = 10000;
            do {
                val = ReadReg(E1000_EERD);
            } while (!(val & (1 << 4)) && --timeout > 0);

            uint16_t data = (uint16_t)(val >> 16);
            mac[i * 2]     = (uint8_t)(data & 0xFF);
            mac[i * 2 + 1] = (uint8_t)((data >> 8) & 0xFF);
        }
    } else {
        // method 2: read from ral/rah registers
        uint32_t ral = ReadReg(E1000_RAL);
        uint32_t rah = ReadReg(E1000_RAH);
        mac[0] = (uint8_t)(ral & 0xFF);
        mac[1] = (uint8_t)((ral >> 8) & 0xFF);
        mac[2] = (uint8_t)((ral >> 16) & 0xFF);
        mac[3] = (uint8_t)((ral >> 24) & 0xFF);
        mac[4] = (uint8_t)(rah & 0xFF);
        mac[5] = (uint8_t)((rah >> 8) & 0xFF);
    }

    SerialLogger::Log("[E1000] MAC: ");
    for (int i = 0; i < 6; i++) {
        SerialLogger::LogHex(mac[i]);
        if (i < 5) SerialLogger::Log(":");
    }
    SerialLogger::Log("\r\n");
}

// [dmacheck] a dma address the nic will fetch must fit in the part's dma width.
// on a 32-bit-only 8254x a ring/buffer above 4 GiB has its upper bits dropped
// (wrong frame) or makes tx hang. qemu's e1000 sits low so this never fires
// there; it names the offending structure if a future allocation path or a
// >4 GiB machine slips one through. logs at most 4 times a boot.
namespace {
void e1000_dma_check(uint64_t phys, const char* what) {
    if (!E1000::DmaIs32Bit() || phys < 0x100000000ull) return;
    static volatile int logged = 0;
    if (__atomic_add_fetch(&logged, 1, __ATOMIC_RELAXED) <= 4) {
        SerialLogger::Log("[dmacheck] e1000 ");
        SerialLogger::Log(what);
        SerialLogger::Log(" dma above 4 GiB on a 32-bit part: phys=0x");
        SerialLogger::LogHex64(phys);
        SerialLogger::Log("\r\n");
    }
}
}  // namespace

void E1000::InitRX() {
    // set up rx descriptor ring
    for (int i = 0; i < E1000_NUM_RX_DESC; i++) {
        rx_descs[i].addr = KernelPhysOf(rx_buffers + (size_t)i * E1000_RX_BUFFER_SIZE);
        rx_descs[i].status = 0;
    }

    // program rdbal/rdbah
    uint64_t rx_addr = KernelPhysOf(&rx_descs[0]);
    e1000_dma_check(rx_addr, "rx ring");
    e1000_dma_check(KernelPhysOf(rx_buffers), "rx buffers");
    WriteReg(E1000_RDBAL, (uint32_t)(rx_addr & 0xFFFFFFFF));
    WriteReg(E1000_RDBAH, (uint32_t)(rx_addr >> 32));

    // set descriptor ring length (bytes)
    WriteReg(E1000_RDLEN, E1000_NUM_RX_DESC * sizeof(E1000_RXDesc));

    // a compiler barrier before arming rx. the descriptor stores are plain, and the nic could read a
    // descriptor whose buffer address is not written yet. x86 already orders stores to uc dma, so
    // this emits no code.
    __asm__ __volatile__("" ::: "memory");
    WriteReg(E1000_RDH, 0);
    WriteReg(E1000_RDT, E1000_NUM_RX_DESC - 1);

    rx_cur = 0;

    // enable the receiver. UPE and MPE stay on too, so SLIRP unicast replies are not silently dropped
    // if the RAR programming raced. This is loose on purpose, for diagnostics, and can be tightened
    // later.
    uint32_t rctl = E1000_RCTL_EN |
                    E1000_RCTL_BAM |         // accept broadcast
                    E1000_RCTL_UPE |         // unicast promiscuous
                    E1000_RCTL_MPE |         // multicast promiscuous
                    E1000_RCTL_BSIZE_2048 |  // 2k buffers
                    E1000_RCTL_SECRC;        // strip crc
    WriteReg(E1000_RCTL, rctl);
}

void E1000::InitTX() {
    // set up tx descriptor ring
    for (int i = 0; i < E1000_NUM_TX_DESC; i++) {
        tx_descs[i].addr = KernelPhysOf(tx_buffers + (size_t)i * E1000_TX_BUFFER_SIZE);
        tx_descs[i].length = 0;
        tx_descs[i].cmd = 0;
        tx_descs[i].status = E1000_TXD_STAT_DD;  // mark as done
    }

    // program tdbal/tdbah
    uint64_t tx_addr = KernelPhysOf(&tx_descs[0]);
    e1000_dma_check(tx_addr, "tx ring");
    e1000_dma_check(KernelPhysOf(tx_buffers), "tx buffers");
    WriteReg(E1000_TDBAL, (uint32_t)(tx_addr & 0xFFFFFFFF));
    WriteReg(E1000_TDBAH, (uint32_t)(tx_addr >> 32));

    // set descriptor ring length
    WriteReg(E1000_TDLEN, E1000_NUM_TX_DESC * sizeof(E1000_TXDesc));

    // a compiler barrier before advancing the tx tail. the status stores are plain, and the nic must
    // not read a tx descriptor before its address and status are written. no code is emitted on x86.
    __asm__ __volatile__("" ::: "memory");
    WriteReg(E1000_TDH, 0);
    WriteReg(E1000_TDT, 0);

    tx_cur = 0;

    WriteReg(E1000_TIPG, 0x0060200A);

    // enable transmitter
    uint32_t tctl = E1000_TCTL_EN |
                    E1000_TCTL_PSP |           // pad short packets
                    (15 << E1000_TCTL_CT_SHIFT) |   // collision threshold
                    (64 << E1000_TCTL_COLD_SHIFT);  // collision distance
    WriteReg(E1000_TCTL, tctl);
}

void E1000::EnableInterrupts() {
    // the driver is poll only. Scheduler::Tick() drives E1000::Poll(). Every interrupt cause is masked,
    // so the NIC never asserts its INTx line. Do not write IMS=0x1F6DC: it arms the legacy IRQ, and an
    // unhandled storm on that line hangs the machine. IMC all ones masks the causes, and IMS=0 keeps
    // them masked. Reading ICR clears any latched cause.
    WriteReg(E1000_IMC, 0xFFFFFFFFu);
    WriteReg(E1000_IMS, 0x00000000u);
    ReadReg(E1000_ICR);
}

void E1000::LinkUp() {
    uint32_t ctrl = ReadReg(E1000_CTRL);
    ctrl |= E1000_CTRL_SLU | E1000_CTRL_ASDE | E1000_CTRL_FD;
    ctrl &= ~E1000_CTRL_LRST;
    ctrl &= ~E1000_CTRL_PHY_RST;
    WriteReg(E1000_CTRL, ctrl);
}

// busy-wait at least `ms` wall-clock milliseconds on the tsc, with a large
// iteration cap so an uncalibrated clock cannot hang the boot. mirrors ahci's
// wait_until_ms and igc's DelayMs: the point is real time, not a loop count
// whose duration varies with the cpu.
static void e1000_delay_ms(uint64_t ms) {
    uint64_t t0 = Timer::GetRealMs64();
    for (uint64_t i = 0; i < 200000000ull; i++) {
        if (Timer::GetRealMs64() - t0 >= ms) break;
        __asm__ __volatile__("pause");
    }
}

// full e1000 reset. linux masks interrupts, disables rx and tx, flushes and waits 10 ms before
// writing CTRL.RST, then waits for RST to clear and 5 ms for eeprom autoload. qemu clears both
// instantly, but real silicon needs the waits.
void E1000::ResetHw() {
    if (!mmio_base) return;
    // 1. quiesce the datapath and flush posted writes so pending pci
    //    transactions drain before the reset.
    WriteReg(E1000_IMC, 0xFFFFFFFFu);   // mask all interrupts
    WriteReg(E1000_RCTL, 0);            // receiver off
    WriteReg(E1000_TCTL, E1000_TCTL_PSP);// transmitter off
    (void)ReadReg(E1000_STATUS);        // E1000_WRITE_FLUSH
    e1000_delay_ms(10);                 // let outstanding transactions complete

    // 2. issue the global reset (self-clearing). a 32-bit mmio write is fine on
    //    every part here; linux only needs the io-mapped workaround for the
    //    *64-bit* write on 82540/44/45/46.
    uint32_t ctrl = ReadReg(E1000_CTRL);
    WriteReg(E1000_CTRL, ctrl | E1000_CTRL_RST);
    (void)ReadReg(E1000_STATUS);        // flush the reset write

    // 3. poll RST clear (normally <1 us; bounded to 10 ms so a wedged device
    //    cannot hang the boot).
    uint64_t t0 = Timer::GetRealMs64();
    for (uint64_t i = 0; i < 200000000ull; i++) {
        if ((ReadReg(E1000_CTRL) & E1000_CTRL_RST) == 0) break;
        if (Timer::GetRealMs64() - t0 >= 10) break;
        __asm__ __volatile__("pause");
    }
    // 4. let the eeprom autoload the reset kicked off finish before anything
    //    reads or reprograms mac registers.
    e1000_delay_ms(5);
    if ((Hyper::Active() || HotSwap::Warm())) PciWrite(g_e1000_bus, g_e1000_slot, 0, 0x04, PciRead(g_e1000_bus, g_e1000_slot, 0, 0x04) | (1 << 2));   // bus master
}

bool E1000::Init() {
    detected = false;
    mmio_base = 0;
    g_dma_32bit = false;
    rx_cur = 0;
    tx_cur = 0;
    tx_count = rx_count = tx_bytes = rx_bytes = 0;
    packet_handler = nullptr;

    g_use_igc = false;
    g_use_kld = false;
    if (KldNet::Wanted() && !KldNet::Standby()) {
        // do not scan, reset or program anything: the device belongs to the
        // container. link stays down until its driver reports carrier. standby
        // keeps the native nic active while its cable has link.
        g_use_kld = true;
        SerialLogger::Log("[E1000] eth0 deferred to the KLD linux driver container (native driver not bound)\r\n");
        return true;
    }
    SerialLogger::Log("[E1000] Scanning PCI bus...\r\n");
    if (!ScanPCI()) {
        SerialLogger::Log("[E1000] No E1000 NIC found\r\n");
        // no e1000: try the igc/igb driver (real i226 laptop, qemu igb)
        if (Igc::Init()) { g_use_igc = true; return true; }
        if (KldNet::Standby()) {
            // no native wired driver (for example a realtek card): let the
            // standby KLD wi-fi container carry eth0 once it is attached.
            g_use_kld = true;
            SerialLogger::Log("[E1000] no native wired NIC, falling back to the KLD linux driver container\r\n");
            return true;
        }
        return false;
    }

    // software reset: the full 82540 global-reset handshake (quiesce + flush +
    // RST-clear poll + eeprom autoload), not a blind write-and-spin. see ResetHw.
    //
    ResetHw();

    // clear multicast table array
    for (int i = 0; i < 128; i++) {
        WriteReg(E1000_MTA + i * 4, 0);
    }

    if (!rx_buffers) {
        // these 8254x parts only do 32-bit dma, so ring and buffer addresses must stay below 4 GiB or the
        // upper bits are dropped. pmm next-fit can return a frame above 4 GiB on a big machine, so pin
        // them low when g_dma_32bit is set.
        size_t rx_bytes_alloc = (size_t)E1000_NUM_RX_DESC * E1000_RX_BUFFER_SIZE;
        size_t tx_bytes_alloc = (size_t)E1000_NUM_TX_DESC * E1000_TX_BUFFER_SIZE;
        rx_buffers = (uint8_t*)(g_dma_32bit ? PMM::AllocBytesBelow(rx_bytes_alloc, 0x100000000ull)
                                            : PMM::AllocBytes(rx_bytes_alloc));
        tx_buffers = (uint8_t*)(g_dma_32bit ? PMM::AllocBytesBelow(tx_bytes_alloc, 0x100000000ull)
                                            : PMM::AllocBytes(tx_bytes_alloc));
        if (!rx_buffers || !tx_buffers) {
            SerialLogger::Log("[E1000] out of memory for the dma buffers\r\n");
            return false;
        }
        memset(rx_buffers, 0, rx_bytes_alloc);
        memset(tx_buffers, 0, tx_bytes_alloc);
    }

    // read mac address
    ReadMAC();

    // program mac into receive address register
    uint32_t ral = (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) |
                    ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24);
    uint32_t rah = (uint32_t)mac[4] | ((uint32_t)mac[5] << 8) | (1u << 31); // av bit
    WriteReg(E1000_RAL, ral);
    WriteReg(E1000_RAH, rah);

    // bring link up
    LinkUp();

    // initialize rx and tx descriptor rings
    InitRX();
    InitTX();

    // enable interrupts (for status, we poll)
    EnableInterrupts();

    // check link status
    uint32_t status = ReadReg(E1000_STATUS);
    bool link = (status & (1 << 1)) != 0;
    SerialLogger::Log("[E1000] Link: ");
    SerialLogger::Log(link ? "UP" : "DOWN");
    SerialLogger::Log(", Speed: ");
    uint32_t speed = (status >> 6) & 3;
    if (speed == 0) SerialLogger::Log("10 Mbps");
    else if (speed == 1) SerialLogger::Log("100 Mbps");
    else SerialLogger::Log("1000 Mbps");
    SerialLogger::Log(", Full Duplex: ");
    SerialLogger::Log((status & 1) ? "Yes" : "No");
    SerialLogger::Log("\r\n");

    SerialLogger::Log("[E1000] Driver initialized successfully\r\n");
    return true;
}

// quiesce by clearing `detected` (Poll and Send both bail on it), let any cpu
// already inside the data path drain, then redo the hardware bring-up from Init
// without the pci scan so mmio_base, the handler and the counters survive.
// nothing here touches the eeprom or flash.
bool E1000::Restart() {
    if (g_use_kld) return false;
    if (g_use_igc) return Igc::Restart();
    if (mmio_base == 0) return false;
    SerialLogger::Log("[E1000] restart: quiescing\r\n");
    detected = false;
    for (volatile int i = 0; i < 3000000; i++) {}
    // full global-reset handshake (quiesce + flush + RST-clear poll + autoload),
    // same as Init.
    ResetHw();
    for (int i = 0; i < 128; i++) WriteReg(E1000_MTA + i * 4, 0);
    ReadMAC();
    uint32_t ral = (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) |
                   ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24);
    uint32_t rah = (uint32_t)mac[4] | ((uint32_t)mac[5] << 8) | (1u << 31);
    WriteReg(E1000_RAL, ral);
    WriteReg(E1000_RAH, rah);
    LinkUp();
    InitRX();
    InitTX();
    EnableInterrupts();
    detected = true;
    SerialLogger::Log("[E1000] restart: done\r\n");
    return true;
}

bool E1000::Stop() {
    if (g_use_kld || g_use_igc || !detected) return false;
    SerialLogger::Log("[E1000] stop: receiver and transmitter off\r\n");
    detected = false;
    for (volatile int i = 0; i < 3000000; i++) {}
    WriteReg(E1000_RCTL, 0);
    WriteReg(E1000_TCTL, 0);
    return true;
}

// which backend carries eth0 now. with a wi-fi container on standby that is the
// native nic while its cable has link, else the container once wlan0 is up.
bool E1000::NativeLink() {
    if (g_use_igc) return Igc::IsLinkUp();
    if (!detected) return false;
    return (ReadReg(E1000_STATUS) & (1 << 1)) != 0;
}
bool E1000::UseKld() {
    if (g_use_kld) return true;
    return KldNet::Standby() && KldNet::Attached() && KldNet::LinkUp() && !NativeLink();
}

bool E1000::IsDetected() { if (UseKld()) return true; return g_use_igc ? Igc::IsDetected() : detected; }

static bool s_link_down_test = false;   // kurono.setup.nettest=1, see the header.
void E1000::SetLinkDownTest(bool on) { s_link_down_test = on; }

bool E1000::IsLinkUp() {
    if (s_link_down_test) return false;
    if (UseKld()) return KldNet::LinkUp();
    return NativeLink();
}

void E1000::GetMAC(uint8_t out[6]) {
    if (UseKld()) { KldNet::GetMAC(out); return; }
    if (g_use_igc) { Igc::GetMAC(out); return; }
    for (int i = 0; i < 6; i++) out[i] = mac[i];
}

// reclaim tx descriptors the nic has finished with. a slot is reclaimable
// once its descriptor reports dd (descriptor done); we just clear the status
// so the producer (Send) can tell drained slots from in-flight ones. lazy:
// called from Send (entry) and from Poll, so the 32-entry ring drains in the
// background instead of stalling each Send.
void E1000::ReclaimTx() {
    for (int i = 0; i < E1000_NUM_TX_DESC; i++) {
        // only slots we actually armed (cmd!=0) and that the nic marked done.
        if (tx_descs[i].cmd != 0 && (tx_descs[i].status & E1000_TXD_STAT_DD)) {
            tx_descs[i].cmd = 0;    // mark reclaimed / free
        }
    }
}

bool E1000::Send(const uint8_t* data, uint16_t length) {
    // one sender at a time: two of them filled one descriptor and left tx_cur where the
    // nic never looks, and nothing was sent again
    static Spinlock tx_lock;
    SpinLockCpuGuard tx_guard(tx_lock);
    if (UseKld()) return KldNet::Send(data, length);
    if (g_use_igc) return Igc::Send(data, length);
    if (!detected || !data || length == 0 || length > E1000_MAX_TX_FRAME) {
        SerialLogger::Log("[E1000:TX] reject: bad params or no NIC\r\n");
        return false;
    }

    // lazily reap descriptors the nic already finished so the ring keeps
    // flowing without ever blocking on a per-packet completion.
    ReclaimTx();

    // a tx slot is free when its descriptor has the dd bit set. All slots start with dd set and get it
    // back when the nic finishes, so a slot without dd means the 32-entry ring is full. Only then does
    // the sender wait, up to E1000_TX_DRAIN_MS, timed on the tsc.
    constexpr uint64_t E1000_TX_DRAIN_MS = 20;
    volatile E1000_TXDesc* txd = &tx_descs[tx_cur];
    if (!(txd->status & E1000_TXD_STAT_DD)) {
        uint64_t t0 = Timer::GetRealMs64();
        for (uint64_t i = 0; i < 200000000ull; i++) {
            if (txd->status & E1000_TXD_STAT_DD) break;
            __asm__ __volatile__("pause");
            if ((i & 1023u) == 1023u && Timer::GetRealMs64() - t0 >= E1000_TX_DRAIN_MS) break;
        }
        if (!(txd->status & E1000_TXD_STAT_DD)) {
            SerialLogger::Log("[E1000:TX] ring full, descriptor never drained (link down?)\r\n");
            return false;
        }
    }

    // Copy into a driver-owned DMA buffer. Most callers build packets in
    // stack-local buffers, so descriptor pointers must not alias ephemeral
    // memory if we want reliable DNS/TCP traffic.
    for (uint16_t i = 0; i < length; i++) {
        tx_buffers[(size_t)tx_cur * E1000_TX_BUFFER_SIZE + i] = data[i];
    }

    // set up the descriptor. clear status (dd) so the nic can re-flag it on
    // completion; cmd!=0 also marks the slot in-flight for ReclaimTx. order the
    // descriptor writes before the doorbell so the nic sees a complete
    // descriptor when we bump the tail.
    txd->length = length;
    txd->status = 0;
    txd->cmd = E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS | E1000_TXD_CMD_RS;

    // the packet counts as sent when it is queued. The driver does not wait for it to reach the wire.
    tx_count++;
    tx_bytes += length;
    // first 6 packets: dump dst MAC + ethertype for diagnostics
    if (tx_count <= 6) {
        char b[80]; int n = 0;
        const char* p = "[E1000:TX] queued len=";
        while (*p) b[n++] = *p++;
        // length decimal
        uint16_t v = length; char t[8]; int ti = 0;
        if (v == 0) t[ti++] = '0';
        while (v) { t[ti++] = (char)('0' + (v % 10)); v /= 10; }
        while (ti) b[n++] = t[--ti];
        const char* p2 = " dst=";
        while (*p2) b[n++] = *p2++;
        const char* hex = "0123456789abcdef";
        for (int i = 0; i < 6; i++) {
            b[n++] = hex[(data[i] >> 4) & 0xF];
            b[n++] = hex[data[i] & 0xF];
            if (i < 5) b[n++] = ':';
        }
        const char* p3 = " et=";
        while (*p3) b[n++] = *p3++;
        uint16_t et = (uint16_t)((data[12] << 8) | data[13]);
        for (int i = 12; i >= 0; i -= 4) {
            b[n++] = hex[(et >> i) & 0xF];
        }
        b[n++] = '\r'; b[n++] = '\n'; b[n] = 0;
        SerialLogger::Log(b);
    }

    // advance the tail and ring the doorbell - fire-and-forget, no wait for
    // dd. the sfence makes the descriptor + buffer writes globally visible
    // before the nic reads them off the bump.
    tx_cur = (tx_cur + 1) % E1000_NUM_TX_DESC;
    __asm__ __volatile__("sfence" ::: "memory");
    WriteReg(E1000_TDT, tx_cur);
    return true;
}

void E1000::Poll() {
    if (g_use_kld) { KldNet::Poll(); return; }
    if (KldNet::Standby() && KldNet::Attached()) KldNet::Poll();   // both, the active one delivers
    if (g_use_igc) { Igc::Poll(); return; }
    if (!detected) return;

    // one poller at a time. tcp ticks come from the network service, the desktop, syscall wait loops and
    // the package manager's download loops; two cpus in here read the same descriptor, delivered the frame
    // twice and advanced rx_cur twice, which left rx_cur one slot ahead of the nic: every later frame sat
    // unseen until the 256 slot ring wrapped (a stalled connection after the first few packets). the
    // loser of the race just returns, the winner drains the ring.
    if (__atomic_exchange_n(&g_poll_busy, 1, __ATOMIC_ACQUIRE)) return;
    struct PollRelease { ~PollRelease() { __atomic_store_n(&g_poll_busy, 0, __ATOMIC_RELEASE); } } poll_release;

    // accumulate the missed-packets count (clear-on-read in hw). a non-zero
    // value means frames arrived with no free rx descriptor and were dropped,
    // forcing the sender to time out + retransmit (the classic bulk-download
    // throughput killer when the ring is too small for the offered window).
    //
    rx_missed += ReadReg(E1000_MPC);

    // drain finished tx descriptors here too so the ring empties even during
    // idle/rx-only periods, not just when the next Send happens.
    ReclaimTx();

    while (rx_descs[rx_cur].status & E1000_RXD_STAT_DD) {
        uint16_t len = rx_descs[rx_cur].length;
        uint8_t* buf = rx_buffers + (size_t)rx_cur * E1000_RX_BUFFER_SIZE;

        if (len > 0 && len <= E1000_RX_BUFFER_SIZE) {
            rx_count++;
            rx_bytes += len;

            // diagnostic: dump first 6 RX packets
            if (rx_count <= 6) {
                char b[100]; int n = 0;
                const char* p = "[E1000:RX] len=";
                while (*p) b[n++] = *p++;
                uint16_t v = len; char t[8]; int ti = 0;
                if (v == 0) t[ti++] = '0';
                while (v) { t[ti++] = (char)('0' + (v % 10)); v /= 10; }
                while (ti) b[n++] = t[--ti];
                const char* p2 = " src=";
                while (*p2) b[n++] = *p2++;
                const char* hex = "0123456789abcdef";
                for (int i = 6; i < 12; i++) {
                    b[n++] = hex[(buf[i] >> 4) & 0xF];
                    b[n++] = hex[buf[i] & 0xF];
                    if (i < 11) b[n++] = ':';
                }
                const char* p3 = " et=";
                while (*p3) b[n++] = *p3++;
                uint16_t et = (uint16_t)((buf[12] << 8) | buf[13]);
                for (int i = 12; i >= 0; i -= 4) {
                    b[n++] = hex[(et >> i) & 0xF];
                }
                b[n++] = '\r'; b[n++] = '\n'; b[n] = 0;
                SerialLogger::Log(b);
            }

            // deliver packet to handler
            if (packet_handler) {
                packet_handler(buf, len);
            }
        }

        // reset descriptor for reuse - clear status/length/errors so we
        // never re-deliver a stale frame on ring wrap, then issue a
        // compiler+memory barrier so the descriptor write is globally
        // visible before we hand the slot back to the NIC via RDT.
        rx_descs[rx_cur].status = 0;
        rx_descs[rx_cur].length = 0;
        rx_descs[rx_cur].errors = 0;
        __asm__ __volatile__("sfence" ::: "memory");
        WriteReg(E1000_RDT, rx_cur);

        rx_cur = (rx_cur + 1) % E1000_NUM_RX_DESC;
    }
}

void E1000::SetPacketHandler(E1000_PacketHandler handler) {
    KldNet::SetPacketHandler(handler);
    Igc::SetPacketHandler(handler);   // same signature; harmless when igc is unused
    packet_handler = handler;
}

uint32_t E1000::GetTxCount() { if (UseKld()) return KldNet::TxCount(); return g_use_igc ? Igc::GetTxCount() : tx_count; }
uint32_t E1000::GetRxCount() { if (UseKld()) return KldNet::RxCount(); return g_use_igc ? Igc::GetRxCount() : rx_count; }
uint32_t E1000::GetTxBytes() { if (UseKld()) return KldNet::TxBytes(); return g_use_igc ? Igc::GetTxBytes() : tx_bytes; }
uint32_t E1000::GetRxBytes() { if (UseKld()) return KldNet::RxBytes(); return g_use_igc ? Igc::GetRxBytes() : rx_bytes; }
uint32_t E1000::GetRxMissed() { if (UseKld()) return KldNet::RxDrops(); return g_use_igc ? Igc::GetRxMissed() : rx_missed; }
