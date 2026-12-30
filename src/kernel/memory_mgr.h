#pragma once
#include "types.h"
#include "heap.h"
#include "pmm.h"
#include "vmm.h"

// these are fixed physical addresses of the kernel layout. the image is loaded at
// KERNEL_LOAD_PHYS and all physical ram is identity mapped.
static constexpr uint64_t VGA_TEXT_PHYS    = 0x000B8000ULL;  // vga text framebuffer
static constexpr uint64_t LAPIC_PHYS       = 0xFEE00000ULL;  // local apic mmio window
static constexpr uint64_t KERNEL_LOAD_PHYS = 0x01000000ULL;  // kernel image load base, per linker
//  low bound for the pmm-backed heap: the boot stub and page tables occupy the
//  first few mb and the image starts at 16 mb, so in practice the first heap
//  block lands after the image and its metadata.
static constexpr uint64_t KHEAP_PHYS_FLOOR = 0x01000000ULL;  // 16 mb

static_assert(KHEAP_PHYS_FLOOR > VGA_TEXT_PHYS,
              "kernel heap floor must not overlap the vga text buffer (satoru)");
static_assert(KHEAP_PHYS_FLOOR >= KERNEL_LOAD_PHYS,
              "kernel heap floor must not overlap the kernel load base (satoru)");
static_assert(KHEAP_PHYS_FLOOR < LAPIC_PHYS,
              "kernel heap floor must lie below the local apic mmio window (satoru)");
static_assert(VGA_TEXT_PHYS < LAPIC_PHYS,
              "vga text buffer must lie below the local apic window (satoru)");
static_assert(PAGE_SIZE == 4096ULL, "kernel layout assumes 4 kb pages (satoru)");

//  memory manager - unified interface to pmm, vmm, and kernel heap
//  backward-compatible api: init(), allocpage(), freepage(), gettotalmemory()

class MemoryManager {
public:
    // initialize all memory subsystems. call with multiboot info pointer.
    static void Init(uint64_t mb_addr) {
        multiboot_info_t* mbi = (multiboot_info_t*)(uintptr_t)mb_addr;
        KernelHeap::Init();            // the 64 kb bootstrap heap comes from bss
        PMM::Init(mbi);               // physical memory manager (detects all ram)
        KernelVMM::Init();             // pml4_phys (the boot root)
        // the direct map must exist before the heap expands, so the first heap
        // region is allocated with direct-map pointers. no-op unless requested.
        KernelVMM::InitDirectMap();
        KernelHeap::ExpandWithPMM();   // grows the heap to about 256 mb through the pmm
    }

    // legacy no-arg init for backward compatibility
    static void Init() {
        KernelHeap::Init();
        // pmm/vmm not initialized without multiboot info - caller should
        // use init(mb_addr) instead.
    }

    // allocate a single 4kb-aligned page from the pmm
    static void* AllocPage() {
        uint64_t frame = PMM::AllocFrame();
        if (frame == 0) return nullptr;
        return (void*)(uintptr_t)frame;  // identity-mapped
    }

    // free a page back to the pmm
    static void FreePage(void* ptr) {
        if (!ptr) return;
        PMM::FreeFrame((uint64_t)(uintptr_t)ptr);
    }

    // allocate n contiguous 4kb pages
    static void* AllocPages(size_t count) {
        uint64_t base = PMM::AllocContiguous(count);
        if (base == 0) return nullptr;
        return (void*)(uintptr_t)base;
    }

    // total physical memory detected
    static size_t GetTotalMemory() {
        return (size_t)PMM::GetTotalMemory();
    }

    static size_t GetUsedMemory() {
        return (size_t)(PMM::GetUsedFrames() * PAGE_SIZE);
    }

    static size_t GetFreeMemory() {
        return (size_t)PMM::GetFreeMemory();
    }
};
