#pragma once
#include "types.h"

// the KLD broker is the kernel half of the Linux driver compatibility layer. A KLD driver container is
// an untrusted ring-3 process that runs unmodified upstream Linux driver code. It cannot touch
// hardware directly. Every device access goes through this broker, the only place where kernel
// privilege is applied.

struct Process;

namespace KldBroker {

// syscall number, dispatched from the x64 gate next to SYS_UDF_CALL. "KLDB".
constexpr uint64_t SYS_KLD_CALL = 0x4B4C4442ull;

// the broker owns a pool of msi vectors from 0x50 to 0xDF, minus 0x80 and 0xA9. a
// vector is taken on allocation and returned on exit, and an empty pool gives KLD_ENOSPC.
constexpr uint32_t MSI_VECTOR_BASE  = 0x50;
constexpr uint32_t MSI_VECTOR_COUNT = 0x90;   // slots: vector = BASE + slot
constexpr uint32_t MSI_VECTOR_LAST  = MSI_VECTOR_BASE + MSI_VECTOR_COUNT - 1;   // 0xDF
// the two vectors inside that span the kernel keeps for itself.
constexpr uint32_t MSI_VECTOR_RSVD0 = 0x80;
constexpr uint32_t MSI_VECTOR_RSVD1 = 0xA9;
constexpr bool MsiVectorReserved(uint32_t v) { return v == MSI_VECTOR_RSVD0 || v == MSI_VECTOR_RSVD1; }
// true for a vector the pool may hand out (an IDT entry the HAL must install).
constexpr bool IsMsiVector(uint32_t v) {
    return v >= MSI_VECTOR_BASE && v <= MSI_VECTOR_LAST && !MsiVectorReserved(v);
}
// irq handles a container sees are PER CONTAINER (0..KLD_IRQ_HANDLES-1), the
// index into its own doorbell page, not the machine-wide vector slot. the
// container shim (kld/lx_emul/kimpl/lx_irq.c, LX_IRQ_MAX) must match.
constexpr uint32_t KLD_IRQ_HANDLES = 32;

enum KldOp : uint32_t {
    // enumeration + grant
    // a0=vendor, a1=device, a2=skip. returns a packed bdf, or negative.
    // a successful find GRANTS the caller access to that bdf.
    KLD_OP_PCI_FIND      = 0x0001,

    // config space (granted bdf only)
    // a0=bdf, a1=offset (0..0xFF), a2=width(1|2|4). returns the value.
    KLD_OP_PCI_CFG_READ  = 0x0002,
    // a0=bdf, a1=offset, a2=width, a3=value. BAR + MSI/MSI-X bodies refused.
    KLD_OP_PCI_CFG_WRITE = 0x0003,

    // a0=bdf, a1=bar index (0..5). returns the raw BAR dword.
    KLD_OP_PCI_BAR       = 0x0004,

    // a0=bdf. enables memory space + bus mastering.
    KLD_OP_PCI_ENABLE    = 0x0005,

    // a0=bdf, a1=bar index. returns the decoded size in bytes (0 = unused).
    KLD_OP_PCI_BAR_SIZE  = 0x0006,

    // a0=bdf. bus mastering OFF (pci_clear_master / teardown).
    KLD_OP_PCI_DISABLE   = 0x0007,

    // memory
    // a0=bdf, a1=bar, a2=user va (page aligned, reserved + unmapped), a3=bytes.
    // maps the bar uncached + nx. returns 0.
    KLD_OP_MAP_BAR       = 0x0020,
    // a0=user va, a1=pages, a2=max physical address bits (32..52). allocates
    // zeroed contiguous frames below that limit, maps them at va (wb). returns
    // the bus address (== physical without an iommu).
    KLD_OP_DMA_ALLOC     = 0x0021,
    // a0=user va of a previous DMA_ALLOC. unmaps + frees.
    KLD_OP_DMA_FREE      = 0x0022,
    // returns the TSC frequency in Hz (same clock in the kernel and in the
    // container; N1b hop timestamps).
    KLD_OP_TSC_HZ        = 0x0058,
    // DMA_ALIAS: a0=new va, a1=va inside one of the caller's DMA_ALLOC
    // records, a2=pages, a3=0 start a record at a0 / 1 extend the record that
    // ends at a0. maps those same frames again (vmap of scattered pages).
    // DMA_UNALIAS: a0=record start; unmaps it and drops the refs.
    KLD_OP_DMA_ALIAS     = 0x0023,
    KLD_OP_DMA_UNALIAS   = 0x0024,
    // a0=user va (reserved, unmapped, 20 pages), a1=bdf of the caller's
    // display grant. maps a private read-write COPY of the opregion its
    // config 0xFC names (plus the rvda vbt), after validating the source;
    // manifest opregion 1 only. returns (copy bytes << 12) | offset of the
    // region in the first page.
    KLD_OP_OPREGION_MAP  = 0x0027,
    // a0=offset, a1=width. read-only config of the host bridge 00:00.0 for a
    // display family with manifest host_bridge_read 1; offsets 0x00-0x03 and
    // 0x48-0x53 only.
    KLD_OP_HOST_CFG_READ = 0x0028,
    // a0 is the bar0 offset, a1 the width (1, 2, 4 or 8), a2 the value. The write goes to a gt
    // register of the caller's bar_policy display device, checked against the allowlist. The gt
    // pages are not mapped writable in the container. An unlisted register faults nothing,
    // returns KLD_EPERM and is logged.
    KLD_OP_GT_WRITE      = 0x0029,
    // the shared intel gpu (kld_igpu.h): a0 = byte offset, returns the 8 bytes
    // of KldIgpu::Info there. a caller that does not share reads shared = 0.
    // MAP_BAR with index 6 maps the ggtt entries by their own address, only
    // the given ranges writable.
    KLD_OP_IGPU_INFO     = 0x002E,

    // legacy vga port i/o for a granted display container
    // a0=port (0x3b0..0x3df only), a1=width (1|2|4). returns the value.
    // a granted device is the only owner of these ports in a KLD container.
    //
    KLD_OP_PORT_IN       = 0x0025,
    // a0=port, a1=width, a2=value.
    KLD_OP_PORT_OUT      = 0x0026,

    // display bridge: modes up, damage down, flip-done up. a0=ring va, a1=scanout va,
    // a2=ring pages, a3=scanout pages. the ring is rw, the scanout is mapped
    // READ-ONLY into the container.
    KLD_OP_DISPLAY_ATTACH = 0x0080,
    // the container wrote the mode table into the ring; validate it.
    KLD_OP_DISPLAY_MODES  = 0x0081,
    // a0=frame seq the container finished flushing.
    KLD_OP_DISPLAY_DONE   = 0x0082,
    // a0=connector status. only the client's hotplug callback sends this.
    KLD_OP_DISPLAY_HOTPLUG= 0x0083,
    // a0=error code.
    KLD_OP_DISPLAY_ERROR  = 0x0084,
    KLD_OP_DISPLAY_DETACH = 0x0085,

    // interrupts
    // a0=user va (one page, reserved + unmapped). maps the doorbell page: u32
    // counter per irq handle at offset 4*handle, bumped by the isr.
    KLD_OP_IRQ_PAGE      = 0x0030,
    // a0=bdf. allocates a vector, programs the device's MSI capability and
    // enables it. returns the container's irq handle (0..KLD_IRQ_HANDLES-1);
    // KLD_ENOSPC when the machine's vector pool or the container's handles are
    // exhausted.
    KLD_OP_MSI_ALLOC     = 0x0031,
    // a0=handle. disables MSI on the device and frees the vector.
    KLD_OP_MSI_FREE      = 0x0032,
    // a0=bdf, a1=vectors wanted. programs that many MSI-X table entries (one
    // broker vector each, consecutive handles) through the KERNEL's mapping of
    // the table bar and enables MSI-X. returns the first handle; the count is
    // min(wanted, table size, free vectors, free handles) and is reported by
    // MSIX_COUNT.
    KLD_OP_MSIX_ALLOC    = 0x0033,
    // a0=bdf. masks + disables MSI-X and frees every vector of that device.
    KLD_OP_MSIX_FREE     = 0x0034,
    // a0=bdf. how many MSI-X vectors the last MSIX_ALLOC granted.
    KLD_OP_MSIX_COUNT    = 0x0035,
    // a0=gsi (or 8259 irq when a1 has LINE_ISA), a1=flags (KldIoApic::LINE_*).
    // takes a broker vector + a redirection entry, left MASKED. the family
    // manifest must say line_irq=acpi or line_irq=pci. returns the handle.
    KLD_OP_IRQ_LINE_ATTACH = 0x0036,
    // a0=handle, a1=handled (0 = the container's handler claimed nothing).
    // unmasks the line; a storm of unclaimed deliveries leaves it masked and
    // fails this op until the container detaches.
    KLD_OP_IRQ_LINE_UNMASK = 0x0037,
    // a0=handle. masks the entry, frees the vector and the 8259 line.
    KLD_OP_IRQ_LINE_DETACH = 0x0038,
    // a0=phys (page aligned), a1=bytes, a2=user va (reserved + unmapped).
    // maps a platform mmio range the container learned from ACPI (the PCH
    // gpio communities). requires platform_mmio=acpi in the family manifest;
    // usable ram, the local apic and the i/o apics are refused.
    KLD_OP_PLAT_MAP = 0x0039,

    // class bridge: network
    // a0=user va (KLD_NET_PAGES pages, reserved + unmapped), a1=mac bytes 0..3,
    // a2=mac bytes 4..5. maps the shared packet rings and makes the container
    // the backend of Kurono's eth0.
    KLD_OP_NET_ATTACH    = 0x0040,
    // a0=1 carrier on, 0 off.
    KLD_OP_NET_CARRIER   = 0x0041,
    // frames are in the rx ring: drain them into the tcp/ip stack now.
    KLD_OP_NET_RX_KICK   = 0x0042,
    // run one iteration of the network loop body (tcp timers + rx drain, link
    // refresh, dhcp). see KldNet::Tick for why the container drives it.
    KLD_OP_NET_TICK      = 0x0043,

    // class bridge: audio
    // a0=user va (KLD_AUDIO_PAGES pages, reserved + unmapped). maps the shared
    // PCM ring and makes the container's ALSA PCM the backend of Kurono's
    // AudioServer (the audio mirror of NET_ATTACH). returns 0.
    KLD_OP_AUDIO_ATTACH  = 0x0044,
    // a0=the container drained `a0` periods into its PCM. bookkeeping only; the
    // ring's own cons index is the truth (queued-frame math).
    KLD_OP_AUDIO_KICK    = 0x0045,

    // this maps the block request ring and data page and registers the disk as kld0.
    KLD_OP_DISK_ATTACH   = 0x0048,

    // ACPI container (privileged: only the address space the kernel's own
    // kld-acpi runner registered via GrantAcpi)
    // a0=byte offset (0..35, step 8). 8 bytes of the bootloader's RSDP.
    KLD_OP_ACPI_RSDP_READ = 0x0050,
    // a0=phys, a1=bytes, a2=user va. maps physical memory that is NOT usable ram
    // per the firmware memory map (acpi tables, nvs, mmio).
    KLD_OP_ACPI_MAP_PHYS  = 0x0051,
    // a0=port, a1=width(8|16|32). ports the kernel drives itself are refused.
    KLD_OP_ACPI_PORT_IN   = 0x0052,
    // a0=port, a1=width, a2=value.
    KLD_OP_ACPI_PORT_OUT  = 0x0053,
    // a0=bdf, a1=offset, a2=width(1|2|4): config read of ANY device (acpi
    // PCI_Config opregions name devices the container was never granted).
    KLD_OP_ACPI_PCI_READ  = 0x0054,
    // a0=bdf, a1=offset, a2=width, a3=value. bars and msi bodies still refused.
    KLD_OP_ACPI_PCI_WRITE = 0x0055,
    // a0=type, a1=value (KldAcpiEvents::Type): lid, ac, status now; power
    // button and keys are reserved. only the container hosting ACPICA may
    // call it, and only with kurono.kld.acpi.events=1.
    KLD_OP_ACPI_EVENT     = 0x0056,

    // touchpad pointer bridge (i2chid / simulated touchpad only)
    // a0=dx, a1=dy (screen, y down), a2=buttons (usb hid bits), a3=wheel.
    KLD_OP_INPUT_POINTER = 0x0070,
    // usb HID keyboard bridge (usbxhci only)
    // the unmodified usbhid in the container decoded a boot-protocol KEYBOARD
    // input report. a0..a3 = the first four bytes of that 8-byte report (the
    // modifier bitmap and up to three key usages, little-endian packed), which
    // is EXACTLY Keyboard::ProcessUSBReport's private `report[0..3]` layout, so
    // the kernel can hand it to the same native USB-keyboard path. only the
    // usbxhci family may post it; the native usbhid never does.
    KLD_OP_INPUT_KEY     = 0x0071,
    // usb HID tablet (absolute pointer) bridge (usbxhci only)
    // the unmodified hid-input driver decoded an absolute pointer report (the
    // qemu usb-tablet) into the container's input core as EV_ABS/ABS_X/ABS_Y +
    // EV_KEY/BTN_*; a0=x, a1=y (logical 0..0x7FFF), a2=button bits. the kernel
    // builds the same 6-byte absolute report the native USB tablet path uses and
    // hands it to Mouse::ProcessUSBAbsReport, so the pointer sample reaches
    // InputManager through the ordinary USB-pointer route. only usbxhci posts
    // it; the native usbhid never does.
    KLD_OP_INPUT_ABS     = 0x0072,
    KLD_OP_INPUT_TOUCH   = 0x0073,   // a struct tp_wire: one raw touchpad report
    // usb bridge: a bluetooth dongle of the native xhci driver (btusb only)
    // USB_OPEN a0=user UsbBridgeInfo. SUBMIT a0=user UsbBridgeReq. REAP
    // a0=user buffer, a1=size: 1 = one completion, 0 = none. CANCEL a0=ep
    // address. see drivers/usb_bridge.h.
    KLD_OP_USB_OPEN      = 0x0090,
    KLD_OP_USB_SUBMIT    = 0x0091,
    KLD_OP_USB_REAP      = 0x0092,
    KLD_OP_USB_CANCEL    = 0x0093,
    KLD_OP_BT_CMD        = 0x0094,
    KLD_OP_BT_EVENT      = 0x0095,
    // key store root file: a0=user buffer, a1=size (btusb only)
    KLD_OP_BT_KEY_READ   = 0x0096,
    KLD_OP_BT_KEY_WRITE  = 0x0097,
    // test only (kurono.kld.iommutest=1): return the physical address of the
    // canary page the kernel filled. refused when the flag is absent.
    KLD_OP_TEST_CANARY   = 0x0060,

    // how many grants this container holds / liveness probe.
    KLD_OP_STATUS        = 0x0010,
    // container liveness ping, about once a second (kurono.kld.sup).
    KLD_OP_HEARTBEAT     = 0x003A,
    // explicit clean teardown of everything this container holds.
    KLD_OP_RELEASE       = 0x0011
};

enum KldError : int64_t {
    KLD_OK       =  0,
    KLD_EPERM    = -1,    // bdf not granted to this container
    KLD_EINVAL   = -2,    // bad op / width / bar index / va
    KLD_ENOROUTE = -3,    // the legacy vga ports are decoded by another adapter
    KLD_ENOMEM   = -12,   // no frames under the requested limit
    KLD_EBUSY    = -16,   // already attached / va already mapped
    KLD_ENODEV   = -19,   // no matching device / no capability
    KLD_ENOSPC   = -28    // table full
};

// pack/unpack a bus:dev.func triple into one scalar.
static inline uint32_t PackBdf(uint8_t bus, uint8_t dev, uint8_t func) {
    return ((uint32_t)bus << 16) | ((uint32_t)dev << 8) | (uint32_t)func;
}

void Init();

// copy the firmware memory map (multiboot1-format mmap, which the multiboot2
// path also produces) so MAP_PHYS can refuse usable ram. call early, while the
// map is intact.
void SnapshotMemoryMap(const void* mbi);

// the kernel's kld-acpi runner marks the one address space allowed to use the
// ACPI ops.
void GrantAcpi(uint64_t address_space);

// per-container DMA budget, set by the kernel's runner at registration (never
// requestable by the container). default is 64 MiB; the iwlwifi family gets
// 256 MiB.
void SetDmaBudget(uint64_t address_space, uint32_t bytes, int pid);
// kurono.kld.asgonetest=1 boot self-test: a dead container's address space
// is refused on every op.
void AsGoneSelfTest();
// kurono.kld.lowtest=1: 32 bit buffers with the memory used up
void LowMemSelfTest();
// kurono.kld.dma32=1 / kurono.kld.dmarefuse=N, and the refused device buffers so far
void SetDmaTest(bool dma32, uint32_t refuse_nth);
uint32_t DmaRefused();
void LineTick();             // from the network process and a driver's own 10 ms tick
void SetLineRate(uint32_t per_100ms);   // kurono.kld.linerate=N
// kurono.kld.linebudget=N: a line interrupt is masked for the rest of 100 ms after N deliveries (512)
void SetLineBudget(uint32_t n);
// frames are freed only once an acked shootdown started after their ptes were
// cleared. a full queue leaks with one [kld-warn], and a destroyed space needs no proof.
void FreeAfterTlbProof(uint64_t phys, uint64_t pages, uint32_t refs);
// With buy_proof, one shootdown runs first. Call it from a syscall or from kernel process context, with interrupts on.
void DrainTlbProven(bool buy_proof);
// kurono.kld.tlbskip=1 rig: skip the next broker shootdown once.
void SetTlbSkipTest(bool on);
bool SetPreferredBdf(uint64_t address_space, uint32_t bdf);   // false: no record, do not start
void SetDmaBudgetForName(uint64_t address_space, const char *name, int pid);

// kurono.kld=auto: the lazy scan is the kernel's only pci enumeration. these
// hand its table to the auto-matcher instead of a second bus walk. class_code
// is the 24-bit pci class (pci_dev.class).
int ScanDeviceCount();
int RescanNew();                   // add functions that appeared after the scan
void RefreshBars(uint32_t bdf);    // re-read one entry's bars after they were placed
bool ScanDeviceAt(int idx, uint32_t* bdf, uint32_t* vendor, uint32_t* device,
                  uint32_t* subvendor, uint32_t* subdevice, uint32_t* class_code);
// test only (kurono.kld.auto=hwsim): add a synthetic wi-fi card to the scan
// table with the id hwsim's manifest declares. call before the first scan.
void SetTestWifiCard(bool on);

// the family the kernel started this address space as ("" if none). used by
// the on-demand firmware store; never set by the container.
const char* FamilyOfAddressSpace(uint64_t address_space);
// the display class device granted to this container (/sys ids of a drm node). false: none.
bool DisplayDeviceOf(uint64_t address_space, uint32_t* bdf, uint32_t* vendor, uint32_t* device,
                     uint32_t* subvendor, uint32_t* subdevice, uint32_t* class_code, uint32_t* revision);

// the exact MSI-X table page decision for a new grant: the CALLER container's
// family (recorded by the runner's SetDmaBudgetForName call) must have this
// device in its own driver id table AND declare needs_msix_table_page in its
// manifest. an unknown family is always refused.
bool MsixTableFlagForGrant(const char* family, uint32_t vendor, uint32_t device,
                           uint32_t subvendor, uint32_t subdevice,
                           uint32_t class_code);

// kurono.kld.acpi.allow=... sets the writable acpi register and opregion allowlist. It is
// empty by default. The syntax is a comma separated list of port:hex:width,
// pci:bus:dev.fn:off:width and mem:phys:len entries, at most 8 of them.
void SetAcpiAllow(const char* spec);

// firmware-map check for an mmio/acpi physical range: true when [base,
// base+len) contains usable ram per the boot memory map, or when there is no
// map snapshot (callers treat unknown as unsafe and refuse).
bool PhysIsUsableRam(uint64_t base, uint64_t len);

// the SYS_KLD_CALL entry point, called with interrupts enabled. `cur` is the
// calling task (any thread of the container).
int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);

// tear down everything a container held: bus mastering off FIRST, then msi,
// then dma frames, then grants. called by the runner after the container exits
// (keyed by its address space, which is still a valid number even after the
// space itself is gone). safe to call twice.
void ReleaseAddressSpace(uint64_t address_space);

// kurono.kld.irqwake=0: isr only bumps the counter, the futex repoll wakes.
void SetIrqWake(bool on);

// kurono.kld.nomsi=1: MSI/MSI-X allocation fails, so a driver takes its PCI
// INTx path (the line-irq proof). test builds only.
void SetNoMsi(bool on);
// kurono.kld.intxsweep=0: a container taking a pci line leaves the intx of
// unclaimed functions alone (default: off they go).
void SetIntxSweep(bool on);
// kurono.kld.line.allow=14,33: the gsi list an acpi line family may attach.
void SetLineAllow(const char* spec);
void SetPlatNoBarCheck(bool on);   // kurono.kld.plat.nobarcheck=1

// isr entry for vectors MSI_VECTOR_BASE.. (interrupts off, any cpu).
void OnVector(uint32_t vector);

// N1b counters: interrupts taken by the kernel for brokered MSI vectors and
// futex wakes issued from the isr.
uint64_t N1bIrqs();
uint64_t N1bWakes();
uint64_t N1cCalls();
uint64_t N1cFound();
uint64_t N1cNone();
uint64_t N1cNotRun();
// kurono.kld.stats=1: enable the N1c per-wake state sampling.
void SetStats(bool on);
bool StatsOn();

// shell/diagnostics.
int Status(char* out, int mx);

// pool/table accounting for the vector allocator and the grown tables.
struct PoolStats {
    uint32_t vec_total, vec_used, vec_peak, vec_refused;
    uint32_t cont_slots, cont_used, cont_refused;
    uint32_t grant_slots, grant_used, grant_refused;
    uint32_t alias_slots, alias_used, alias_refused;
};
void GetPoolStats(PoolStats* out);
// boot self-test (kurono.kld.scaletest=1): drives the vector allocator, the
// container/grant/alias tables past their old fixed sizes and checks that
// exhaustion is refused cleanly and everything is returned. prints [kldscale].
void ScaleSelfTest();
// kurono.kld.vecfill=N (rig): hold N pool vectors back so a real container sees the exhausted-pool refusal.
void SetVecFill(uint32_t n);
uint32_t VectorHits(uint32_t v);   // deliveries of a pool vector, for the tests

// kurono.kld.display.legacyvga=1: allow the legacy VGA port ops even when the
// sole-decoder rule is not met. parsed from the cmdline by KldAuto.
void SetLegacyVgaForced(bool on);

// some drivers issue port i/o even when their registers are memory mapped, such as
// e1000's reset. ring 3 cannot run in/out, so the #GP handler allows only a granted i/o bar.
bool PortIoPresent(uint64_t as);
bool PortIoGranted(uint64_t as, uint64_t port, uint64_t width);
int64_t PortIoIn(uint64_t as, uint64_t port, uint64_t width);
int64_t PortIoOut(uint64_t as, uint64_t port, uint64_t width, uint64_t val);
// kurono.kld.bar=ro|window (d4): 0 rw (default), 1 read-only, 2 write
// window from the family manifest; applies only to families with manifest
// bar_policy 1.
void SetBarPolicyMode(int mode);

// the display instance state machine, owned by the broker alone. The bridge refers to an
// instance by id, and no path frees frames by address.
int64_t AttachDisplayInstance(uint64_t as, int pid, uint64_t ring_va,
                              uint64_t scanout_va, uint32_t ring_pages,
                              uint32_t scanout_pages, uint32_t* id_out);
void DisplayExit(uint32_t id, bool as_dead);
bool MarkDisplayPublished(uint32_t id);
bool MarkDisplayDying(uint32_t id);
bool ReleaseDisplayInstance(uint32_t id);
bool DisplayAttachBusy(uint64_t as);
bool KillDisplayInstance(uint32_t id);

// true when [va, va+len) overlaps a broker-installed user mapping (MAP_BAR,
// DMA_ALLOC, IRQ_PAGE, NET_ATTACH, DISPLAY_ATTACH). those ptes are the
// kernel's: munmap, madvise, mremap, MAP_FIXED and mprotect must refuse them
// and the fault handler must not re-apply a region's writable flags.
bool RangeIsBrokerMapping(uint64_t address_space, uint64_t va, uint64_t len);

// first pci device granted to this container (bdf, vendor, device), for the
// supervisor's crash record. false when it holds none.
bool GrantInfo(uint64_t address_space, uint32_t* bdf, uint16_t* vendor, uint16_t* device);
// same, also for grants already marked dead (crash record after exit).
bool GrantInfoForRelease(uint64_t address_space, uint32_t* bdf, uint16_t* vendor, uint16_t* device);

// one config dword under the broker's cf8/cfc lock: any other kernel code that
// scans pci while a container runs must use this, or the two-step port
// protocol interleaves and both sides read garbage.
uint32_t CfgRead32Locked(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off);
// the write half, for the kurono.vm.gpu=nvidia power-on (link control of the
// dgpu root port).
void CfgWrite32Locked(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t val);

// function level reset (PCIe FLR) or PM D3hot->D0 reset of one function, after
// its container stopped and its grants were released. how gets the method in
// words.
bool ResetPciFunction(uint32_t bdf, char* how, int cap);
void SetResetWipeTest(bool on);   // test only, see the .cpp

// the supervisor's instance key: the broker record's id for this address
// space (0 = none), and a release that only acts on that same record.
uint32_t ContainerId(uint64_t address_space);
bool ReleaseInstance(uint64_t address_space, uint32_t id);


}  // namespace KldBroker

// KLD network backend behind the E1000:: facade
// the container's net_device becomes Kurono's eth0. shared ring layout is the
// wire format with kld/lx_emul/kimpl/lx_net.c and must stay in lockstep.
namespace KldNet {

constexpr uint32_t KLD_NET_MAGIC      = 0x4B4C4E31u;  // "KLN1"
// both rings are 256; 64 tx and 128 rx were only about 200 us of 2.5 gbit wi-fi.
// a container that passes no version to NET_ATTACH keeps 64/128, so an old
// driver pack still works; kurono.kld.netrings=old keeps 64/128 and no early rx kick.
constexpr uint32_t KLD_NET_TX_SLOTS   = 256;
constexpr uint32_t KLD_NET_RX_SLOTS   = 256;
constexpr uint32_t KLD_NET_OLD_TX_SLOTS = 64;
constexpr uint32_t KLD_NET_OLD_RX_SLOTS = 128;
constexpr uint32_t KLD_NET_EARLY_KICK = 32;
constexpr uint32_t KLD_NET_SLOT_BYTES = 2048;
// 1 header page + the slots of 2 KiB
constexpr uint32_t NetPages(uint32_t tx, uint32_t rx) { return 1 + (tx + rx) * KLD_NET_SLOT_BYTES / 4096; }

struct RingHeader {
    uint32_t magic;
    uint32_t tx_slots, rx_slots, slot_bytes;
    volatile uint32_t tx_prod;      // kernel writes
    volatile uint32_t tx_cons;      // container writes
    volatile uint32_t rx_prod;      // container writes
    volatile uint32_t rx_cons;      // kernel writes
    volatile uint32_t tx_doorbell;  // futex word the container's xmit thread waits on
    volatile uint32_t rx_drops;     // container: ring full
    volatile uint32_t tx_drops;     // kernel: ring full
    uint32_t early_kick;            // container: kick rx after this many frames, 0 = only after a poll
    // the arrays follow, sized by tx_slots / rx_slots so both sides agree whatever the counts are:
    // uint16 tx_len[tx_slots], uint16 rx_len[rx_slots], uint64 rx_tsc[rx_slots] (N1b: the container
    // TSC when it stored the slot).
};
static_assert(sizeof(RingHeader) == 48, "kld net ring header");
static_assert(sizeof(RingHeader) + KLD_NET_TX_SLOTS * 2 + KLD_NET_RX_SLOTS * 2 + KLD_NET_RX_SLOTS * 8 + 8 <= 4096,
              "kld net ring header page");

// set from the boot cmdline before Network::Init: eth0 is served by the KLD
// container instead of the native e1000/igc driver.
void SetWanted(bool on);
void SetStandby(bool on);   // a native wired nic stays eth0 while it has link
bool Standby();
bool Wanted();

bool Attached();
bool LinkUp();
void GetMAC(uint8_t out[6]);
bool Send(const uint8_t* data, uint16_t len);
void Poll();
void SetPacketHandler(void (*h)(const uint8_t*, uint16_t));
uint32_t TxCount();
uint32_t RxCount();
uint32_t TxBytes();
uint32_t RxBytes();
uint32_t RxDrops();

// broker side.
int64_t Attach(uint64_t address_space, uint64_t ring_phys, const uint8_t mac[6], uint32_t tx_slots, uint32_t rx_slots);
void    Detach(uint64_t address_space);
int64_t SetCarrier(uint64_t address_space, bool on);
int64_t RxKick(uint64_t address_space);
int64_t Tick(uint64_t address_space);

}  // namespace KldNet

// the kld block backend posts one request into a shared ring, and the container
// runs it through its own block core. the layout must stay in lockstep with lx_disk.c.
namespace KldDisk {

constexpr uint32_t KLD_DISK_MAGIC      = 0x4B4C4431u;   // "KLD1"
constexpr uint32_t KLD_DISK_DATA_PAGES = 16;            // 64 KiB data window
constexpr uint32_t KLD_DISK_PAGES      = 1 + KLD_DISK_DATA_PAGES;

struct DiskRingHeader {
    uint32_t magic;
    uint32_t sector_size;
    uint64_t capacity_sectors;
    volatile uint32_t req_seq;    // kernel writes (post)
    volatile uint32_t req_op;     // 0 read, 1 write, 2 flush
    volatile uint64_t req_lba;
    volatile uint32_t req_count;  // sectors
    volatile uint32_t req_bytes;  // payload bytes (write)
    volatile uint32_t done_seq;   // container writes = req_seq when done
    volatile int32_t  status;     // 0 ok, negative errno
    uint32_t data_pages;
    uint32_t pad0;
};

// a0=va + a1=capacity + a2=sector; returns KLD_OK. registers BlockDev "kld0".
int64_t Attach(uint64_t address_space, uint64_t ring_phys,
               uint64_t capacity_sectors, uint32_t sector_size);
void    Detach(uint64_t address_space);
bool    Attached();
int     Index();   // BlockDev index of the attached disk, -1 when none
// address space of the container that owns the disk, 0 when none: lets the
// self-test kill that container (KldBroker::ReleaseAddressSpace) and then
// prove kld0 is gone.
uint64_t AddressSpace();
// kurono.kldtest=virtio_blk|usb_storage: read sector 0 through the kernel half
// and print "[kldtest] klddisk PASS/FAIL".
void    SelfTestEntry();

}  // namespace KldDisk

// end of file.
