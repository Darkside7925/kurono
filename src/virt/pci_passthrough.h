// kurono os - pci device passthrough orchestrator
// routes a real host pci device, for example a discrete nvidia or amd gpu, into the
// alpine guest, so the upstream linux nvidia or amdgpu module can drive the hardware.
// it releases the device from kurono's native driver, sets up an iommu domain for its
// dma, registers it on vpci with bar callbacks, ept-maps the bars into the guest and
// forwards its irq. the heavy lifting lives in iommu.cpp, ept.cpp and hal.cpp.
//
// usage from the shell:
//   vgpu passthrough nvidia   hand the discrete nvidia gpu to the guest
//   vgpu passthrough amd      hand the amd radeon gpu to the guest
//   vgpu reclaim              return all passthrough devices to the host
#pragma once
#include "../kernel/types.h"

enum PCIPassthroughKind {
    PT_KIND_NONE = 0,
    PT_KIND_NVIDIA_GPU,
    PT_KIND_AMD_GPU,
    PT_KIND_GENERIC_PCI,
};

struct PCIPassthroughEntry {
    bool                in_use;
    PCIPassthroughKind  kind;
    uint8_t             host_bus;
    uint8_t             host_dev;
    uint8_t             host_func;
    uint8_t             guest_slot;       // vpci slot exposed to guest
    uint16_t            domain_id;        // iommu domain
    uint64_t            bar_host_phys[6]; // real host bar bases
    uint64_t            bar_guest_phys[6];// guest-visible bar bases (vpci alloc)
    uint64_t            bar_size[6];      // 64-bit: a gpu vram bar is 16 gb
    uint8_t             host_irq;
    uint8_t             guest_irq;
};

constexpr int MAX_PT_DEVICES = 4;

class PCIPassthrough {
public:
    static void Init();

    // hand off a nvidia/amd gpu detected at boot into the guest.
    // returns false if iommu is not enabled, no gpu detected, or vpci
    // registration fails.
    static bool HandoffNvidiaGPU();
    static bool HandoffAmdGPU();

    // reclaim a previously-passthrough'd device back to the host
    static bool Reclaim(uint8_t bus, uint8_t dev, uint8_t func);
    static void ReclaimAll();

    // status / debug
    static int  Count();
    static const PCIPassthroughEntry* Get(int slot);
    static void DumpStatus(char* out, int maxo);

    // generic passthrough into a `vm kurono` guest
    // kurono.vm.pt=BB:DD.F[,BB:DD.F] reserves devices at boot: host drivers
    // skip them and the next kurono guest gets them. never a gpu, storage,
    // or the laptop's 02:00.0 / 81:00.0 / 80:14.0.
    static void ParseReserveList(const char* s);
    static bool IsReserved(uint8_t bus, uint8_t dev, uint8_t func);
    static int  ReservedCount();
    // kurono.vm.ptgpu=1 (and kurono.vm.gpu=nvidia): nvidia functions, the
    // laptop's 02:00.0 included, may be reserved too. call before the reserve
    // list is parsed. other display controllers (the igpu kurono draws with)
    // stay refused.
    static void SetGpuOptIn(bool on);
    // kurono.vm.gpu=nvidia: reserve the first nvidia display function found
    // on the bus (02:00.0 on the laptop) for the debian guest
    static void ReserveNvidiaGpu();
    // kurono.vm.gpu=nvidia power-on, skipped by kurono.vm.gpupower=0. kld-acpi evaluates the port's
    // PXP_._ON and these are the pci halves around it. GpuPortCheck only reads: 1 means an nvidia
    // function answers, 0 an empty root port, -1 means not a root port and must not be touched.
    static int  GpuPortCheck(const char* when);
    // after the acpi _ON: clear link disable if it is set, wait (bounded) for
    // the data link layer, rescan the secondary bus, reserve the card. true =
    // an nvidia display function is reserved.
    static bool GpuPortBringUp(bool reserve = true);
    // place a function's unprogrammed bars in its bridge's windows (kld use)
    static bool PlaceBars(uint8_t bus, uint8_t dev, uint8_t func);
    // the last [gpupower] outcome, shown by `vgpu`
    static void SetGpuPowerNote(const char* s);
    // kurono.vm.ptflr=0: no function level reset when the guest lets go
    static void SetResetOnDetach(bool on);
    // after CreateVM: expose each reserved device on vpci, map its bars in
    // ept, put it in a vt-d domain whose iova = guest physical. returns the
    // number attached (needs vt-d; refuses otherwise). irq is the guest pic
    // line of the first device (11 for a kurono guest, 14 for debian, whose
    // line 11 is the wayland console; a second device gets 15).
    static int  AttachReserved(void* ept_root, uint8_t irq = 11);
    // before guest ram is freed: bus master off, domain released
    // a function that advertises flr is reset too, its header put back
    static void DetachGuest();
    // hypervisor tick: the real device's INTx status -> a guest irq edge
    // (INTx stays disabled on the host side)
    static void TickIntx();

    // delivered by hal when a passthrough device's real irq fires
    // - forwards to hypervisor as guest interrupt injection
    static void OnHostIRQ(uint8_t host_irq);

private:
    static PCIPassthroughEntry entries[MAX_PT_DEVICES];
    static int                 entry_count;

    // common path: register `e` on vpci with proxy callbacks
    static bool RegisterOnVPCI(PCIPassthroughEntry* e,
                                 const char* name, uint16_t vendor,
                                 uint16_t device, uint8_t pci_class);

    // guest reads/writes a bar on a passthrough device - forward to
    // the real mmio at host_phys + off (we just identity-mapped it
    // into ept so this should be unreachable from the fast path; this
    // exists for size-probe and unmapped accesses)
    static bool BarRead (struct VPCIDevice* dev, int bar, uint32_t off,
                          uint8_t size, uint32_t& value);
    static bool BarWrite(struct VPCIDevice* dev, int bar, uint32_t off,
                          uint8_t size, uint32_t value);
};
