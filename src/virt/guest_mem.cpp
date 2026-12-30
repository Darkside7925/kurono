//  kurono os - guest memory manager implementation
//  allocates and manages guest physical memory backed by host heap.
//
//  memory layout for guest:
//    0x00000000 - 0x000003ff  ivt (256 entries × 4 bytes)
//    0x00000400 - 0x000004ff  bios data area (bda)
//    0x00000500 - 0x00007bff  available for bootloader
//    0x00007c00 - 0x00007dff  boot sector (512 bytes)
//    0x00007e00 - 0x0000ffff  available
//    0x00010000 - 0x0008ffff  available ram (setup, cmdline, etc.)
//    0x00090000 - 0x0009fbff  extended bda / available
//    0x0009fc00 - 0x0009ffff  extended bios data area (ebda)
//    0x000a0000 - 0x000bffff  vga framebuffer
//    0x000c0000 - 0x000fffff  rom area
//    0x00100000 - 0x00ffffff  extended ram (up to guest size)
//    0xfec00000 -             i/o apic
//    0xfed00000 -             hpet
//    0xfee00000 -             local apic
#include "guest_mem.h"
#include "../kernel/types.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../drivers/serial.h"
#include "../kernel/kexec.h"

// guest ram must be page aligned and physically contiguous: ept maps guest pages
// to (host & ~0xfff) + n*4k (sdm 29.3.2 leaf entries hold a 4 kb frame address),
// so a mid-page block shifts every byte. use identity-mapped pages or an aligned block.
struct GMBlock { void* raw; uint64_t pages; };
static GMBlock g_gm_low, g_gm_vga, g_gm_rom;

static uint8_t* GMAlloc(uint32_t size, GMBlock& blk) {
    blk.raw = nullptr;
    blk.pages = ((uint64_t)size + 0xFFF) >> 12;
    void* p = KExec::Memory::AllocPages(blk.pages);
    if (p) return (uint8_t*)p;
    blk.pages = 0;
    void* raw = KernelHeap::Alloc(size + 4096);
    if (!raw) return nullptr;
    blk.raw = raw;
    return (uint8_t*)(((uintptr_t)raw + 0xFFF) & ~(uintptr_t)0xFFF);
}

static void GMFree(uint8_t* p, GMBlock& blk) {
    if (!p) return;
    if (blk.pages) KExec::Memory::FreePages(p, blk.pages);
    else if (blk.raw) KernelHeap::Free(blk.raw);
    blk.raw = nullptr;
    blk.pages = 0;
}


// guest ram above 1 mb: a table of chunks, see AllocateGuestRAM
//
// lazy (the default): 2 mb pieces indexed by gpa >> 21, below the pci hole and, for a guest with more
// than about 3 gb, from 4 gb up. a piece gets host frames when the guest or a device first touches it
// and loses them again when the guest reports it free. normally that is one 2 mb run of frames, which
// the ept maps with a single entry; without such a run, or once the balloon took single pages out of
// it, a piece is a table of 512 pages that come and go on their own.
// fixed: 4 mb pieces from 1 mb, all backed at the start, never given back.
// any cpu may back a piece (page faults, disk workers), so publishing one is done under g_hi_lk; the
// frames are allocated and zeroed outside of it.
static uint8_t**  g_hi_chunk = nullptr;            // contiguous backing
static uint8_t*** g_hi_split = nullptr;            // or 512 pages
static uint32_t   g_hi_cap = 0;                    // entries in both tables
static uint32_t   g_hi_count = 0;
static uint32_t   g_hi_chunk_sz = GUEST_HI_CHUNK;  // 4 mb fixed, 2 mb lazy
static bool       g_hi_lazy = false;
static bool       g_hi_lazy_req = false;
static uint64_t   g_above = 0;                     // bytes of guest ram from 4 gb up
static volatile uint32_t g_hi_lk = 0;
static volatile uint32_t g_hi_resident = 0;
static volatile uint64_t g_hi_resident_bytes = 0;
static volatile bool     g_starved = false;        // a touch was refused: the host is short of memory
static int       g_force_split = 0;
static volatile uint32_t g_split_chunks = 0;
constexpr uint64_t FOUR_GB = 0x100000000ULL;

struct HiLock {
    uint64_t f;
    HiLock() { __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory"); while (__atomic_exchange_n(&g_hi_lk, 1u, __ATOMIC_ACQUIRE)) while (g_hi_lk) __asm__ volatile("pause"); }
    ~HiLock() { __atomic_store_n(&g_hi_lk, 0u, __ATOMIC_RELEASE); if (f & 0x200) __asm__ volatile("sti" ::: "memory"); }
};

static inline uint32_t hi_index(uint64_t gpa) {
    return g_hi_lazy ? (uint32_t)(gpa >> 21) : (uint32_t)((gpa - GUEST_HIGH_RAM_START) / g_hi_chunk_sz);
}
static inline uint64_t hi_base(uint32_t i) {
    if (g_hi_lazy) return i ? ((uint64_t)i << 21) : GUEST_HIGH_RAM_START;
    return GUEST_HIGH_RAM_START + (uint64_t)i * g_hi_chunk_sz;
}
static inline uint32_t hi_count(uint32_t ram_size) {
    uint64_t end = g_above ? FOUR_GB + g_above : GUEST_HIGH_RAM_START + ram_size;
    return hi_index(end - 1) + 1;
}
// 0 = inside the hole between the two halves
static inline uint32_t hi_size(uint32_t i, uint32_t ram_size) {
    uint64_t b = hi_base(i), nb = hi_base(i + 1);
    uint64_t end = b >= FOUR_GB ? FOUR_GB + g_above : GUEST_HIGH_RAM_START + ram_size;
    if (b >= end) return 0;
    if (nb > end) nb = end;
    return (uint32_t)(nb - b);
}

bool GuestMemoryManager::IsRam(uint64_t gpa) {
    return (gpa >= GUEST_HIGH_RAM_START && gpa < GUEST_HIGH_RAM_START + high_ram_size) || (gpa >= FOUR_GB && gpa < FOUR_GB + g_above);
}
uint64_t GuestMemoryManager::TotalBytes() { return (uint64_t)total_ram_bytes + g_above; }
uint32_t GuestMemoryManager::ChunkIndex(uint64_t gpa) { return hi_index(gpa); }
uint64_t GuestMemoryManager::ResidentBytes() { return __atomic_load_n(&g_hi_resident_bytes, __ATOMIC_RELAXED); }
bool GuestMemoryManager::TakeStarved() { return __atomic_exchange_n(&g_starved, false, __ATOMIC_ACQ_REL); }

void GuestMemoryManager::SetLazy(bool on) { g_hi_lazy_req = on; }
bool GuestMemoryManager::IsLazy() { return g_hi_lazy; }
uint32_t GuestMemoryManager::ResidentChunks() { return g_hi_resident; }
uint32_t GuestMemoryManager::ChunkBytes() { return g_hi_chunk_sz; }

// kurono.vm.splitmem=1 forces single pages for every lazy chunk, =2 for odd chunks only (test).
void GuestMemoryManager::SetForceSplit(int mode) { g_force_split = mode; }
uint32_t GuestMemoryManager::SplitChunks() { return g_split_chunks; }
bool GuestMemoryManager::IsSplit(uint32_t i) { return i < g_hi_cap && __atomic_load_n(&g_hi_split[i], __ATOMIC_ACQUIRE); }
bool GuestMemoryManager::SplitPage(uint32_t i, uint32_t pg, uint8_t** host) {
    if (!IsSplit(i) || pg >= 512) return false;
    if (host) *host = g_hi_split[i][pg];
    return true;
}

static void resident(int64_t bytes) { __atomic_add_fetch(&g_hi_resident_bytes, (uint64_t)bytes, __ATOMIC_RELAXED); }

static void FreeHighChunks(uint32_t ram_size) {
    for (uint32_t i = 0; i < g_hi_count; i++) {
        if (g_hi_chunk[i]) KExec::Memory::FreePages(g_hi_chunk[i], (hi_size(i, ram_size) + 0xFFFu) >> 12);
        if (g_hi_split[i]) {
            for (int k = 0; k < 512; k++) if (g_hi_split[i][k]) KExec::Memory::FreePages(g_hi_split[i][k], 1);
            KernelHeap::Free(g_hi_split[i]);
        }
        g_hi_chunk[i] = nullptr; g_hi_split[i] = nullptr;
    }
    if (g_hi_chunk) PMM::FreeBytes(g_hi_chunk, (size_t)g_hi_cap * 8);
    if (g_hi_split) PMM::FreeBytes(g_hi_split, (size_t)g_hi_cap * 8);
    g_hi_chunk = nullptr; g_hi_split = nullptr; g_hi_cap = 0;
    g_hi_count = 0;
    g_hi_resident = 0;
    g_hi_resident_bytes = 0;
    g_split_chunks = 0;
    g_above = 0;
}

uint32_t GuestMemoryManager::GetHighChunkCount() { return g_hi_count; }

bool GuestMemoryManager::GetHighChunk(uint32_t i, uint64_t* gpa, uint8_t** host, uint32_t* size) {
    if (i >= g_hi_count) return false;
    uint32_t sz = hi_size(i, high_ram_size);
    if (!sz) return false;
    if (gpa) *gpa = hi_base(i);
    if (host) *host = g_hi_chunk[i];
    if (size) *size = sz;
    return true;
}

// 2 mb of zeroed frames, on a 2 mb boundary when that is to be had without much ado: only then can
// the ept use one large entry for it
static uint8_t* alloc_run(uint64_t pages) {
    uint8_t* p = (uint8_t*)KExec::Memory::AllocPages(pages);
    if (!p || pages != 512 || !(KExec::Memory::PhysOf(p) & 0x1FFFFF)) return p;
    uint8_t* w = (uint8_t*)KExec::Memory::AllocPages(1023);
    if (!w) return p;
    KExec::Memory::FreePages(p, 512);
    const uint64_t pa = KExec::Memory::PhysOf(w);
    const uint64_t head = (((pa + 0x1FFFFF) & ~0x1FFFFFull) - pa) >> 12;
    if (head) KExec::Memory::FreePages(w, head);
    if (head < 511) KExec::Memory::FreePages(w + (head + 512) * 4096, 511 - head);
    return w + head * 4096;
}

// the guest may use what the host has to spare, not the last of it: below this a touch waits until
// the balloon brought memory back. a device that must finish a request gets a lower floor
static bool room(bool device) {
    const uint64_t freeb = PMM::GetFreeMemory(), total = PMM::GetTotalMemory();
    uint64_t floor = total / 32;
    if (floor < (192ull << 20)) floor = 192ull << 20;
    if (device) floor = 64ull << 20;
    if (freeb > floor) return true;
    g_starved = true;
    return false;
}

// back the piece holding gpa (all of it, or its one page if the piece is a table of pages)
static bool Back(uint32_t i, uint64_t gpa, bool device) {
    if (__atomic_load_n(&g_hi_chunk[i], __ATOMIC_ACQUIRE)) return true;
    const uint32_t sz = hi_size(i, GuestMemoryManager::GetHighRAMSize());
    if (!sz) return false;
    const uint32_t pg = (uint32_t)((gpa - hi_base(i)) >> 12);
    if (!GuestMemoryManager::IsSplit(i)) {
        if (g_hi_lazy && i > 0 && !room(device)) return false;
        const uint64_t pages = (sz + 0xFFFu) >> 12;
        const bool force = g_hi_lazy && i > 0 && (g_force_split == 1 || (g_force_split == 2 && (i & 1)));
        uint8_t* c = force ? nullptr : alloc_run(pages);
        if (c) {
            bool lost = false;
            {
                HiLock l;
                if (g_hi_chunk[i] || g_hi_split[i]) lost = true;
                else __atomic_store_n(&g_hi_chunk[i], c, __ATOMIC_RELEASE);
            }
            if (!lost) { __atomic_add_fetch(&g_hi_resident, 1u, __ATOMIC_RELAXED); resident(sz); return true; }
            KExec::Memory::FreePages(c, pages);
            if (g_hi_chunk[i]) return true;
        } else {
            if (!g_hi_lazy || i == 0) return false;
            uint8_t** t = (uint8_t**)KernelHeap::Alloc(512 * sizeof(uint8_t*));
            if (!t) return false;
            for (int k = 0; k < 512; k++) t[k] = nullptr;
            bool lost = false;
            {
                HiLock l;
                if (g_hi_chunk[i] || g_hi_split[i]) lost = true;
                else __atomic_store_n(&g_hi_split[i], t, __ATOMIC_RELEASE);
            }
            if (lost) KernelHeap::Free(t);
            else {
                __atomic_add_fetch(&g_split_chunks, 1u, __ATOMIC_RELAXED); __atomic_add_fetch(&g_hi_resident, 1u, __ATOMIC_RELAXED);
                static uint32_t said = 0;
                if (said++ < 4) { SerialLogger::Log("GuestMem: chunk "); SerialLogger::LogDec((int)i); SerialLogger::Log(" backed by 4 kb pages (no contiguous 2 MB)\r\n"); }
            }
            if (g_hi_chunk[i]) return true;
        }
    }
    if (g_hi_split[i][pg]) return true;
    if (!room(device)) return false;
    uint8_t* p = (uint8_t*)KExec::Memory::AllocPages(1);
    if (!p) { g_starved = true; return false; }
    memset(p, 0, 4096);
    bool lost;
    { HiLock l; lost = g_hi_split[i][pg] != nullptr; if (!lost) __atomic_store_n(&g_hi_split[i][pg], p, __ATOMIC_RELEASE); }
    if (lost) KExec::Memory::FreePages(p, 1); else resident(4096);
    return true;
}

bool GuestMemoryManager::EnsureHighChunk(uint64_t guest_phys, uint64_t* cgpa, uint8_t** host, uint32_t* size) {
    if (!IsRam(guest_phys)) return false;
    uint32_t i = hi_index(guest_phys);
    if (i >= g_hi_count || !Back(i, guest_phys, false)) return false;
    return GetHighChunk(i, cgpa, host, size);
}

// take a whole piece away from the guest. the caller removed it from the ept; the frames may only be
// freed once no cpu can still reach them through a cached translation, so they are handed out
bool GuestMemoryManager::DetachChunk(uint32_t i, uint8_t** run, uint8_t*** pages) {
    *run = nullptr; *pages = nullptr;
    if (!g_hi_lazy || i == 0 || i >= g_hi_count) return false;
    { HiLock l; *run = g_hi_chunk[i]; *pages = g_hi_split[i]; g_hi_chunk[i] = nullptr; g_hi_split[i] = nullptr; }
    return *run || *pages;
}
void GuestMemoryManager::AttachChunk(uint32_t i, uint8_t* run, uint8_t** pages) {
    if (!g_hi_lazy || i == 0 || i >= g_hi_count) return;
    HiLock l;
    if (run) g_hi_chunk[i] = run;
    if (pages) g_hi_split[i] = pages;
}
uint32_t GuestMemoryManager::FreeDetached(uint32_t i, uint8_t* run, uint8_t** pages) {
    uint32_t n = 0;
    if (run) { n = hi_size(i, high_ram_size); KExec::Memory::FreePages(run, (n + 0xFFFu) >> 12); }
    if (pages) {
        for (int k = 0; k < 512; k++) if (pages[k]) { KExec::Memory::FreePages(pages[k], 1); n += 4096; }
        KernelHeap::Free(pages);
        __atomic_sub_fetch(&g_split_chunks, 1u, __ATOMIC_RELAXED);
    }
    if (run || pages) __atomic_sub_fetch(&g_hi_resident, 1u, __ATOMIC_RELAXED);
    resident(-(int64_t)n);
    return n;
}
// single pages out of a piece (the balloon): it becomes a table of pages over the same frames
bool GuestMemoryManager::MakeSplit(uint32_t i) {
    if (!g_hi_lazy || i == 0 || i >= g_hi_count) return false;
    if (IsSplit(i)) return true;
    uint8_t** t = (uint8_t**)KernelHeap::Alloc(512 * sizeof(uint8_t*));
    if (!t) return false;
    HiLock l;
    uint8_t* c = g_hi_chunk[i];
    const uint32_t n = hi_size(i, high_ram_size) >> 12;
    for (uint32_t k = 0; k < 512; k++) t[k] = c && k < n ? c + k * 4096 : nullptr;
    if (!c) __atomic_add_fetch(&g_hi_resident, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_hi_split[i], t, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hi_chunk[i], (uint8_t*)nullptr, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_split_chunks, 1u, __ATOMIC_RELAXED);
    return true;
}
uint8_t* GuestMemoryManager::DetachPage(uint32_t i, uint32_t pg) {
    if (!IsSplit(i) || pg >= 512) return nullptr;
    HiLock l;
    uint8_t* p = g_hi_split[i][pg];
    g_hi_split[i][pg] = nullptr;
    return p;
}
void GuestMemoryManager::FreePage(uint8_t* p) { if (p) { KExec::Memory::FreePages(p, 1); resident(-4096); } }
bool GuestMemoryManager::HighChunkBacked(uint32_t i) { return i < g_hi_count && (g_hi_chunk[i] || g_hi_split[i]); }

// bytes from guest_phys to the end of the host-contiguous piece holding it
uint32_t GuestMemoryManager::ContigBytes(uint64_t guest_phys) {
    if (IsRam(guest_phys)) {
        uint32_t ci = hi_index(guest_phys);
        uint64_t end = hi_base(ci) + hi_size(ci, high_ram_size);
        if (IsSplit(ci)) {
            // pages that happen to be adjacent on the host still count as one run
            uint64_t b = hi_base(ci);
            uint32_t pg = (uint32_t)((guest_phys - b) >> 12);
            uint64_t stop = ((guest_phys >> 12) + 1) << 12;
            while (stop < end && pg + 1 < 512 && g_hi_split[ci][pg] && g_hi_split[ci][pg + 1] == g_hi_split[ci][pg] + 4096) { pg++; stop += 4096; }
            if (stop > end) stop = end;
            return (uint32_t)(stop - guest_phys);
        }
        return (uint32_t)(end - guest_phys);
    }
    for (int i = 0; i < phys_map_count; i++) {
        const GuestPhysMap& m = phys_maps[i];
        if (guest_phys >= m.guest_phys && guest_phys < m.guest_phys + m.size)
            return (uint32_t)(m.guest_phys + m.size - guest_phys);
    }
    return 0;
}

uint8_t*     GuestMemoryManager::low_ram          = nullptr;
uint32_t     GuestMemoryManager::low_ram_size     = 0;
uint8_t*     GuestMemoryManager::high_ram         = nullptr;
uint32_t     GuestMemoryManager::high_ram_size    = 0;
uint32_t     GuestMemoryManager::total_ram_bytes  = 0;
uint8_t*     GuestMemoryManager::vga_buffer       = nullptr;
uint8_t*     GuestMemoryManager::rom_area         = nullptr;
GuestPhysMap GuestMemoryManager::phys_maps[MAX_GUEST_PHYS_MAPS];
int          GuestMemoryManager::phys_map_count   = 0;
E820Entry    GuestMemoryManager::e820_table[MAX_E820_ENTRIES];
int          GuestMemoryManager::e820_count       = 0;
bool         GuestMemoryManager::initialized      = false;

//  init

void GuestMemoryManager::Init(uint32_t ram_mb) {
    if (initialized) return;

    SerialLogger::Log("GuestMem: Initializing with ");
    SerialLogger::LogDec(ram_mb);
    SerialLogger::Log(" MB\r\n");

    phys_map_count = 0;
    e820_count = 0;

    g_hi_lazy = g_hi_lazy_req;
    g_hi_chunk_sz = g_hi_lazy ? GUEST_HI_CHUNK_LAZY : GUEST_HI_CHUNK;
    if (!AllocateGuestRAM(ram_mb)) {
        SerialLogger::Log("GuestMem: FAILED to allocate guest RAM!\r\n");
        return;
    }

    BuildE820Table();
    SetupBDA();
    SetupIVT();

    initialized = true;
    SerialLogger::Log("GuestMem: Initialization complete\r\n");
}


bool GuestMemoryManager::AllocateGuestRAM(uint32_t ram_mb) {
    if (ram_mb < GUEST_MIN_RAM_MB) ram_mb = GUEST_MIN_RAM_MB;
    // what does not fit below the pci window goes from 4 gb up (lazy ram only)
    if (ram_mb > GUEST_MAX_RAM_MB && !g_hi_lazy) ram_mb = GUEST_MAX_LOW_MB;
    if (ram_mb > GUEST_MAX_RAM_MB) ram_mb = GUEST_MAX_RAM_MB;
    g_above = 0;
    if (ram_mb > GUEST_MAX_LOW_MB) { g_above = (uint64_t)(ram_mb - GUEST_MAX_LOW_MB) << 20; ram_mb = GUEST_MAX_LOW_MB; }

    // low ram: 640 kb (conventional memory)
    low_ram_size = (uint32_t)GUEST_LOW_RAM_END; // 0xa0000 = 640 kb
    low_ram = GMAlloc(low_ram_size, g_gm_low);
    if (!low_ram) {
        SerialLogger::Log("GuestMem: Failed to alloc low RAM\r\n");
        return false;
    }
    memset(low_ram, 0, low_ram_size);

    // high ram: from 1 mb to (ram_mb * 1024 * 1024), as physically contiguous
    // 4 mb chunks. one contiguous block of a gigabyte or more often does not
    // exist once the desktop has run a while; ept maps each chunk on its own
    // and GuestPhysToHost indexes the chunk table.
    uint32_t total_bytes = ram_mb * 1024 * 1024;
    high_ram_size = total_bytes - (uint32_t)GUEST_HIGH_RAM_START;
    {
        uint32_t n = hi_count(high_ram_size);
        g_hi_cap = n;
        g_hi_chunk = (uint8_t**)PMM::AllocBytes((size_t)n * 8);
        g_hi_split = (uint8_t***)PMM::AllocBytes((size_t)n * 8);
        bool ok = g_hi_chunk && g_hi_split;
        g_hi_count = 0;
        g_hi_resident = 0; g_hi_resident_bytes = 0; g_starved = false;
        if (ok) { for (uint32_t i = 0; i < n; i++) { g_hi_chunk[i] = nullptr; g_hi_split[i] = nullptr; } g_hi_count = n; }
        // lazy: only chunk 0 is backed now (high_ram points at it); the rest on first touch.
        // fixed: every chunk, as before
        for (uint32_t i = 0; ok && i < (g_hi_lazy ? 1u : n); i++) {
            if (!Back(i, hi_base(i), false)) { ok = false; break; }
        }
        if (!ok) {
            SerialLogger::Log("GuestMem: Failed to alloc high RAM (");
            SerialLogger::LogDec(high_ram_size / 1024);
            SerialLogger::Log(" KB in 4 MB chunks)\r\n");
            FreeHighChunks(high_ram_size);
            GMFree(low_ram, g_gm_low);
            low_ram = nullptr;
            high_ram_size = 0;
            return false;
        }
        high_ram = g_hi_chunk[0];
    }
    if (g_hi_lazy) SerialLogger::Log("GuestMem: lazy high ram (2 MB chunks backed on first touch)\r\n");

    total_ram_bytes = low_ram_size + high_ram_size;

    // vga buffer: 128 kb
    vga_buffer = GMAlloc((uint32_t)GUEST_VGA_SIZE, g_gm_vga);
    if (vga_buffer) {
        memset(vga_buffer, 0, (uint32_t)GUEST_VGA_SIZE);
    }

    // rom area: 256 kb (for bios rom, video rom, etc.)
    rom_area = GMAlloc((uint32_t)GUEST_ROM_SIZE, g_gm_rom);
    if (rom_area) {
        memset(rom_area, 0xFF, (uint32_t)GUEST_ROM_SIZE); // roms default to 0xff
    }

    // register physical mappings
    AddPhysMap(0x00000000ULL, low_ram, low_ram_size, E820_TYPE_RAM);
    if (vga_buffer)
        AddPhysMap(GUEST_VGA_BASE, vga_buffer, (uint32_t)GUEST_VGA_SIZE,
                   E820_TYPE_RESERVED);
    if (rom_area)
        AddPhysMap(GUEST_ROM_BASE, rom_area, (uint32_t)GUEST_ROM_SIZE,
                   E820_TYPE_RESERVED);

    SerialLogger::Log("GuestMem: Allocated ");
    SerialLogger::LogDec(total_ram_bytes / 1024);
    SerialLogger::Log(" KB (low=");
    SerialLogger::LogDec(low_ram_size / 1024);
    SerialLogger::Log("K high=");
    SerialLogger::LogDec(high_ram_size / 1024);
    SerialLogger::Log("K)\r\n");
    // ept hands these addresses to the cpu as host physical
    SerialLogger::Log("GuestMem: high va=0x");
    SerialLogger::LogHex((uint64_t)(uintptr_t)high_ram);
    SerialLogger::Log(" pa=0x");
    SerialLogger::LogHex(KExec::Memory::PhysOf(high_ram));
    SerialLogger::Log(" (4 MB chunks: "); SerialLogger::LogDec((int)g_hi_count); SerialLogger::Log(")\r\n");

    return true;
}

void GuestMemoryManager::FreeGuestRAM() {
    if (low_ram) { GMFree(low_ram, g_gm_low); low_ram = nullptr; }
    FreeHighChunks(high_ram_size); high_ram = nullptr;
    if (vga_buffer) { GMFree(vga_buffer, g_gm_vga); vga_buffer = nullptr; }
    if (rom_area) { GMFree(rom_area, g_gm_rom); rom_area = nullptr; }
    low_ram_size = high_ram_size = total_ram_bytes = 0;
    phys_map_count = 0;
    initialized = false;
}

// addphysmap: register a guest physical to host virtual mapping

void GuestMemoryManager::AddPhysMap(uint64_t guest, uint8_t* host,
                                     uint32_t size, uint32_t type) {
    if (phys_map_count >= MAX_GUEST_PHYS_MAPS) return;
    GuestPhysMap& m = phys_maps[phys_map_count++];
    m.guest_phys = guest;
    m.host_virt  = host;
    m.size       = size;
    m.type       = type;
    m.allocated  = true;
}

//  guest physical address translation

uint8_t* GuestMemoryManager::GuestPhysToHost(uint64_t guest_phys) {
    if (IsRam(guest_phys)) {
        const uint32_t ci = hi_index(guest_phys);
        const uint64_t o = guest_phys - hi_base(ci);
        for (int t = 0; t < 2; t++) {
            if (uint8_t* c = __atomic_load_n(&g_hi_chunk[ci], __ATOMIC_ACQUIRE)) return c + o;
            if (IsSplit(ci)) { if (uint8_t* p = g_hi_split[ci][o >> 12]) return p + (o & 0xFFF); }
            if (!g_hi_lazy || !Back(ci, guest_phys, true)) return nullptr;       // a device model touched it first
        }
        return nullptr;
    }
    for (int i = 0; i < phys_map_count; i++) {
        const GuestPhysMap& m = phys_maps[i];
        if (guest_phys >= m.guest_phys &&
            guest_phys < m.guest_phys + m.size) {
            uint64_t offset = guest_phys - m.guest_phys;
            return m.host_virt + offset;
        }
    }
    return nullptr; // not mapped
}

bool GuestMemoryManager::WriteGuestPhys(uint64_t guest_phys, const void* data,
                                          uint32_t size) {
    // handle writes that might span regions
    const uint8_t* src = (const uint8_t*)data;
    uint32_t written = 0;

    while (written < size) {
        uint8_t* host = GuestPhysToHost(guest_phys + written);
        if (!host) return false;

        // find how much contiguous we can write
        uint32_t chunk = size - written;
        { uint32_t rem = ContigBytes(guest_phys + written); if (chunk > rem) chunk = rem; }

        memcpy(host, src + written, chunk);
        written += chunk;
    }
    return true;
}

bool GuestMemoryManager::ReadGuestPhys(uint64_t guest_phys, void* buf,
                                         uint32_t size) {
    uint8_t* dst = (uint8_t*)buf;
    uint32_t read = 0;

    while (read < size) {
        uint8_t* host = GuestPhysToHost(guest_phys + read);
        if (!host) return false;

        uint32_t chunk = size - read;
        { uint32_t rem = ContigBytes(guest_phys + read); if (chunk > rem) chunk = rem; }

        memcpy(dst + read, host, chunk);
        read += chunk;
    }
    return true;
}

bool GuestMemoryManager::ZeroGuestPhys(uint64_t guest_phys, uint32_t size) {
    uint32_t zeroed = 0;
    while (zeroed < size) {
        uint8_t* host = GuestPhysToHost(guest_phys + zeroed);
        if (!host) return false;

        uint32_t chunk = size - zeroed;
        { uint32_t rem = ContigBytes(guest_phys + zeroed); if (chunk > rem) chunk = rem; }

        memset(host, 0, chunk);
        zeroed += chunk;
    }
    return true;
}

//  e820 memory map

void GuestMemoryManager::BuildE820Table() {
    e820_count = 0;

    // entry 0: low ram (0 to 640 kb)
    e820_table[e820_count].base   = 0x00000000ULL;
    e820_table[e820_count].length = GUEST_LOW_RAM_END;
    e820_table[e820_count].type   = E820_TYPE_RAM;
    e820_table[e820_count].acpi_extended = 1;
    e820_count++;

    // entry 1: vga + rom area (reserved, 0xa0000 - 0xfffff)
    e820_table[e820_count].base   = GUEST_VGA_BASE;
    e820_table[e820_count].length = (uint64_t)GUEST_HIGH_RAM_START - GUEST_VGA_BASE;
    e820_table[e820_count].type   = E820_TYPE_RESERVED;
    e820_table[e820_count].acpi_extended = 1;
    e820_count++;

    // entry 2: extended ram (1 mb to end of guest ram)
    e820_table[e820_count].base   = GUEST_HIGH_RAM_START;
    e820_table[e820_count].length = high_ram_size;
    e820_table[e820_count].type   = E820_TYPE_RAM;
    e820_table[e820_count].acpi_extended = 1;
    e820_count++;

    if (g_above) {                                        // the part from 4 gb up
        e820_table[e820_count].base   = FOUR_GB;
        e820_table[e820_count].length = g_above;
        e820_table[e820_count].type   = E820_TYPE_RAM;
        e820_table[e820_count].acpi_extended = 1;
        e820_count++;
    }

    // entry 3: reserved - mmio hole for apic/hpet (0xfec00000 - 0xfef00000)
    e820_table[e820_count].base   = 0xFEC00000ULL;
    e820_table[e820_count].length = 0x00300000ULL; // 3 mb
    e820_table[e820_count].type   = E820_TYPE_RESERVED;
    e820_table[e820_count].acpi_extended = 1;
    e820_count++;

    SerialLogger::Log("GuestMem: E820 table built with ");
    SerialLogger::LogDec(e820_count);
    SerialLogger::Log(" entries\r\n");
}

int GuestMemoryManager::GetE820Count() {
    return e820_count;
}

const E820Entry* GuestMemoryManager::GetE820Table() {
    return e820_table;
}

bool GuestMemoryManager::WriteE820ToGuest(uint64_t guest_addr) {
    return WriteGuestPhys(guest_addr, e820_table,
                          e820_count * sizeof(E820Entry));
}

//  bda setup - minimal bios data area for real-mode guest
//  the bda lives at 0x0400 - 0x04ff in conventional memory.

void GuestMemoryManager::SetupBDA() {
    if (!low_ram) return;
    // bda starts at physical 0x0400, which is low_ram + 0x0400
    uint8_t* bda = low_ram + BDA_BASE;

    // zero the bda
    memset(bda, 0, 256);

    // com1 base address
    bda[0x00] = 0xF8; // com1 = 0x03f8
    bda[0x01] = 0x03;
    // com2 base address
    bda[0x02] = 0xF8; // com2 = 0x02f8
    bda[0x03] = 0x02;

    // equipment flags (word at 0x0410)
    // bit 1: math coprocessor
    // bit 4-5: initial video mode (10 = 80x25 color)
    // bit 9-11: number of com ports - 1
    uint16_t equip = (1 << 1) | (2 << 4) | (1 << 9);
    bda[0x10] = (uint8_t)(equip & 0xFF);
    bda[0x11] = (uint8_t)(equip >> 8);

    // conventional memory size in kb (at 0x0413)
    uint16_t conv_kb = (uint16_t)(low_ram_size / 1024);
    bda[0x13] = (uint8_t)(conv_kb & 0xFF);
    bda[0x14] = (uint8_t)(conv_kb >> 8);

    // keyboard buffer (circular buffer at 0x001e-0x003d)
    // head and tail pointers
    bda[0x1A] = 0x1E; // keyboard buffer head
    bda[0x1B] = 0x00;
    bda[0x1C] = 0x1E; // keyboard buffer tail
    bda[0x1D] = 0x00;

    // video state
    bda[0x49] = 0x03; // current video mode (80x25 text)
    bda[0x4A] = 80;   // columns per line
    bda[0x4B] = 0;
    bda[0x84] = 24;   // number of rows - 1

    // hard disk count (at 0x0475)
    bda[0x75] = 1; // 1 hard disk

    SerialLogger::Log("GuestMem: BDA configured at 0x0400\r\n");
}

//  ivt setup - minimal interrupt vector table for real-mode guest
//  the ivt occupies 0x0000-0x03ff (256 entries × 4 bytes each).
//  each entry is segment:offset in little-endian (offset low, offset high,
//  segment low, segment high).

void GuestMemoryManager::SetupIVT() {
    if (!low_ram) return;

    // set up minimal ivt entries
    // most entries point to a simple iret at a known location.
    // we'll put an iret instruction (0xcf) at 0x0500.
    low_ram[0x0500] = 0xCF; // iret instruction

    // set all 256 ivt entries to point to the iret at 0000:0500
    uint32_t* ivt = (uint32_t*)low_ram;
    for (int i = 0; i < 256; i++) {
        ivt[i] = 0x00000500; // offset = 0x0500, segment = 0x0000
    }

    // int 0x10 (video bios) - point to a minimal handler
    // we'll put a simple handler at 0x0510 that just does iret
    low_ram[0x0510] = 0xCF; // iret
    ivt[0x10] = 0x00000510;

    // int 0x12 (get memory size) - return conventional memory size
    // handler at 0x0520: mov ax, [0x0413] ; iret
    low_ram[0x0520] = 0xA1; // mov ax, [addr16]
    low_ram[0x0521] = 0x13; // addr low = 0x13
    low_ram[0x0522] = 0x04; // addr high = 0x04, stored at [0x0413]
    low_ram[0x0523] = 0xCF; // iret
    ivt[0x12] = 0x00000520;

    // int 0x13 (disk bios) - minimal: return error (cf set)
    // handler at 0x0530: stc ; iret
    low_ram[0x0530] = 0xF9; // stc (set carry flag)
    low_ram[0x0531] = 0xCF; // iret
    ivt[0x13] = 0x00000530;

    // int 0x15 (system services) - we handle e820 via vm exits
    // handler at 0x0540: iret
    low_ram[0x0540] = 0xCF; // iret
    ivt[0x15] = 0x00000540;

    // int 0x16 (keyboard) - return no key
    // handler at 0x0550: xor ax, ax ; iret
    low_ram[0x0550] = 0x31; // xor
    low_ram[0x0551] = 0xC0; // ax, ax
    low_ram[0x0552] = 0xCF; // iret
    ivt[0x16] = 0x00000550;

    SerialLogger::Log("GuestMem: IVT configured (256 entries)\r\n");
}

//  debug

void GuestMemoryManager::DumpMemoryMap() {
    SerialLogger::Log("Guest Memory Map\r\n");
    for (int i = 0; i < phys_map_count; i++) {
        const GuestPhysMap& m = phys_maps[i];
        SerialLogger::Log("  ");
        SerialLogger::LogHex((uint32_t)(m.guest_phys >> 32));
        SerialLogger::LogHex((uint32_t)m.guest_phys);
        SerialLogger::Log(" - ");
        SerialLogger::LogHex((uint32_t)((m.guest_phys + m.size) >> 32));
        SerialLogger::LogHex((uint32_t)(m.guest_phys + m.size));
        SerialLogger::Log(" (");
        SerialLogger::LogDec(m.size / 1024);
        SerialLogger::Log(" KB) type=");
        SerialLogger::LogDec(m.type);
        SerialLogger::Log(" host=");
        SerialLogger::LogHex((uint32_t)(uintptr_t)m.host_virt);
        SerialLogger::Log("\r\n");
    }
}

void GuestMemoryManager::DumpE820() {
    SerialLogger::Log("E820 Memory Map\r\n");
    for (int i = 0; i < e820_count; i++) {
        const E820Entry& e = e820_table[i];
        SerialLogger::Log("  ");
        SerialLogger::LogHex((uint32_t)(e.base >> 32));
        SerialLogger::LogHex((uint32_t)e.base);
        SerialLogger::Log(" - ");
        SerialLogger::LogHex((uint32_t)((e.base + e.length) >> 32));
        SerialLogger::LogHex((uint32_t)(e.base + e.length));
        SerialLogger::Log(" type=");
        switch (e.type) {
            case E820_TYPE_RAM:       SerialLogger::Log("RAM");      break;
            case E820_TYPE_RESERVED:  SerialLogger::Log("Reserved"); break;
            case E820_TYPE_ACPI_RECL: SerialLogger::Log("ACPI");     break;
            case E820_TYPE_ACPI_NVS:  SerialLogger::Log("NVS");      break;
            default:                  SerialLogger::LogDec(e.type);   break;
        }
        SerialLogger::Log("\r\n");
    }
}
