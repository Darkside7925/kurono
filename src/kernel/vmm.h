#pragma once
#include "types.h"
#include "pmm.h"

//  virtual memory manager (x86_64 4-level paging)
//
//  works with the existing identity-mapped page tables set up by boot asm.
//  provides mappage / unmappage / querymapping for finer-grained control
//  when the kernel needs to map new physical memory (e.g., mmio, heap
//  expansion, framebuffer at different virtual addresses).
//
//  all physical memory 0..512gb is identity-mapped via 2mb pages in boot
//  (the pmm manages ram up to that bound). the vmm can overlay 4kb mappings
//  on top of that for precise control.

constexpr uint64_t USERSPACE_BASE = 0x0000000040000000ULL;  // 1 GB low-half userspace window

// top of the canonical lower-half user address space (last valid byte).
// the cpu sign-extends bit 47, so 0x0000_7FFF_FFFF_FFFF is the highest
// non-negative virtual address a user pointer can hold. mmap/brk/aslr are
// bounded by this rather than the old 4gb ceiling so pie binaries placed
// high by ld-kurono round-trip through the syscall abi intact
constexpr uint64_t USER_SPACE_TOP = 0x00007FFFFFFFFFFFULL;
constexpr uint64_t TASK_SIZE      = USER_SPACE_TOP + 1;  // 0x0000_8000_0000_0000

// page table entry flags (common across all levels)
#define PTE_PRESENT    (1ULL << 0)
#define PTE_WRITABLE   (1ULL << 1)
#define PTE_USER       (1ULL << 2)
#define PTE_PWT        (1ULL << 3)   // page write-through
#define PTE_PCD        (1ULL << 4)   // page cache disable
#define PTE_ACCESSED   (1ULL << 5)
#define PTE_DIRTY      (1ULL << 6)
#define PTE_HUGE       (1ULL << 7)   // 2mb page (in pd), 1gb page (in pdpt)
#define PTE_GLOBAL     (1ULL << 8)
#define PTE_COW        (1ULL << 9)   // software-defined copy-on-write marker
// software bit: a MAP_SHARED page (memfd / shm object). fork must not turn it
// copy-on-write: the object's frames carry an extra ref per mapping, so the cow
// handler always copied them and the parent's first write after any fork split
// the page away from every other view of the object (gecko ipc shmem, wl_shm
// pools the compositor reads).
#define PTE_SHARED     (1ULL << 10)
#define PTE_SHARED_RO  (1ULL << 11)  // a shared file page this mapping may never write
// software bit of a region's flags: PROT_NONE. without it such a region had the
// flags of a read only one and reading an untouched page gave zeros.
#define PTE_NOACCESS   (1ULL << 58)
#define PTE_NX         (1ULL << 63)  // no-execute (requires efer.nxe = 1)

// software page-aging bits. a generation counter lives in unused bits of a present
// leaf, incremented when the hardware touched bit is clear and reset when it is set. a
// compressed leaf becomes not-present with a marker bit.
#define PTE_KMEMX_GEN_SHIFT  52ULL
#define PTE_KMEMX_GEN_MASK   (0xFULL << PTE_KMEMX_GEN_SHIFT)   // bits 52-55
#define PTE_KMEMX_COMPRESSED (1ULL << 9)   // marker on a NOT-present leaf

// virtual address bit layout for 4-level paging:
//   [63:48]    sign extension
//   [47:39]    pml4 index  (9 bits, 512 entries)
//   [38:30]    pdpt index  (9 bits)
//   [29:21]    pd   index  (9 bits)
//   [20:12]    pt   index  (9 bits)
//   [11:0]     offset      (12 bits)

extern bool g_kvmm_vmtrace;   // kurono.vmatrace=1 (hot-path checked inline)

class KernelVMM {
public:
    // initialize: reads current cr3, makes it available for further mapping
    static void Init();
    // build the high-half linear map of managed ram when kurono.directmap=1.
    // call after pmm init and before the heap expands. returns true when the
    // map is active.
    static bool InitDirectMap();
    // kurono.imgwin.guard=1 (test): drop the kernel root's identity view of
    // every released image-window ram frame, so a raw identity access to one
    // faults instead of landing in a fixed image's page. returns pages unmapped.
    static uint64_t GuardImageWindowIdentity();

    // deep-copy the live kernel page tables into ordinary pmm frames and load
    // the copy into cr3. the boot stub's tables live inside the low boot
    // segment, which a fixed-address user image may shadow; after this every
    // table the kernel walks is outside that window. call once, early, before
    // smp and before the pmm releases the image window.
    static void RelocateKernelRoot();
    // make sure the kernel root itself is below 4 gb: the AP trampoline loads
    // cr3 in 32-bit mode. deep-copies and switches if needed; returns the live
    // root physical address.
    static uint64_t EnsureRootBelow4GB();
    // set the write-combining pat attribute on the LIVE identity mapping of
    // [phys, phys+bytes). handles 1 gb / 2 mb / 4 kb leaves and creates a 2 mb
    // identity mapping in the live root where none exists (the old extra_pd
    // bootstrap fallback). returns the number of 2 mb chunks handled.
    static uint64_t SetIdentityWriteCombining(uint64_t phys, size_t bytes);
    // raw present entry that translates va in the live kernel root, plus the
    // level's PS bit; 0 when absent. diagnostic for the wc proof.
    static uint64_t QueryRawEntry(uint64_t va, bool* huge);

    // create a fresh address space that shares the kernel mappings but has
    // an independent user region starting at USERSPACE_BASE.
    // kurono.memcensus=1: mark every frame reachable from a live user address
    // space (leaves and tables) in bits; returns the live address-space count.
    static uint32_t CensusMarkUser(uint8_t* bits, uint64_t nframes, uint64_t* leaves,
                                   uint64_t* tables, uint64_t* created, uint64_t* destroyed);
    static void SetAddressSpaceDestroyHook(void (*hook)(uint64_t root));   // called first in DestroyAddressSpace
    // a second listener, so the kld display bridge can stamp its instance
    // "address space dead" at the only point that really knows
    static void SetAddressSpaceDestroyHook2(void (*hook)(uint64_t root));
    static uint64_t CreateAddressSpace();

    // clone an existing address space, duplicating user-owned pages while
    // preserving shared kernel mappings.
    static uint64_t CloneAddressSpace(uint64_t source_root_pml4);
    static void CloneStats(uint64_t* tables, uint64_t* empty, uint64_t* leaves);   // [klsphase]
    static void SetForkSkipEmpty(bool on);   // kurono.forkskip=0: fork copies empty page tables again

    // destroy an address space created by CreateAddressSpace(), freeing
    // user-owned page tables and frames.
    static void DestroyAddressSpace(uint64_t root_pml4);
    // generation of a live address space root: set when CreateAddressSpace
    // hands the root out, gone once DestroyAddressSpace frees it. a root frame
    // is recycled for the next address space, so a saved root value alone
    // cannot tell "still that process" from "a stranger on the same frame".
    // 0 = not live (or the table was full when it was created).
    static uint64_t AddressSpaceGen(uint64_t root_pml4);

    // hooks for the memory compressor. the vmm owns every operation that can retire or
    // move a compressed leaf, and reports them so metadata does not outlive its mapping.
    typedef void (*KmemxForgetHook)(uint64_t root_pml4, uint64_t virt_addr);
    // mprotect on a compressed leaf: keep the new permission bits in the
    // metadata so the fault path restores the page with the current prot.
    typedef void (*KmemxProtHook)(uint64_t root_pml4, uint64_t virt_addr,
                                  uint64_t new_flags);
    // fork is about to copy this address space: restore every compressed page
    // first so the child inherits the contents, not an empty leaf. returns
    // false if a page could not be restored (the fork is then refused).
    typedef bool (*KmemxPreCloneHook)(uint64_t source_root_pml4);
    static void SetKmemxHooks(KmemxForgetHook forget, KmemxProtHook prot,
                              KmemxPreCloneHook preclone);

    // maps a single 4kb page, virt_addr to phys_addr, with the given flags. Intermediate page tables
    // are allocated from the pmm as needed. Returns true on success.
    static bool MapPage(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags);
    static bool MapPageInAddressSpace(uint64_t root_pml4, uint64_t virt_addr,
                                      uint64_t phys_addr, uint64_t flags);

    // map a contiguous range with a single TLB shootdown at the end. Writes
    // PTEs back-to-back so the page-walker stays hot in cache, and only
    // invalidates the touched range when the root is the active CR3.
    static bool MapRange(uint64_t virt_base, uint64_t phys_base,
                         uint64_t bytes, uint64_t flags);
    static bool MapRangeInAddressSpace(uint64_t root_pml4, uint64_t virt_base,
                                       uint64_t phys_base, uint64_t bytes,
                                       uint64_t flags);

    // change the protection of an already-mapped 4kb page in place, keeping its frame. it
    // is used by mprotect and does not flush the tlb; the caller must invalidate the page.
    static bool IsTableFrame(uint64_t phys);   // kurono.ptaudit
    static void PtHistory(uint64_t phys);      // kurono.pttrace
    // kurono.vmatrace=1 L1 page-table growth trace: the per-cpu map origin is
    // read by VmTableNote when a user paging structure is allocated.
    enum VmOrigin { VMO_OTHER = 0, VMO_ANON, VMO_FD, VMO_FAULT, VMO_BRK, VMO_MREMAP, VMO_STACK, VMO_KIND };
    static void SetVmTrace(bool on);
    static inline bool VmTraceOn() { return g_kvmm_vmtrace; }
    static void VmOriginSet(uint8_t o);
    static uint8_t VmOriginGet();
    static void VmTableNote(uint64_t virt_addr, int level);
    static void VmTraceDump();
    static void DebugWalkDump(uint64_t root, uint64_t va);   // [pfloop]
    static void PtQuarantineEvent(uint64_t phys, uint64_t caller);   // kurono.pttrace
    static void PtQuarantineRelease(uint64_t phys);   // debug, kurono.pttrace
    static void PtQuarantineDone(uint64_t phys);      // debug, kurono.pttrace
    // user_page: a program's own page (mprotect, mmap over it). a frame that another process
    // still shares since a fork then turns copy-on-write instead of writable
    // tighter: set when the page lost a right (write, execute, user), so another cpu may hold too much
    static bool ProtectPageInAddressSpace(uint64_t root_pml4, uint64_t virt_addr,
                                          uint64_t new_flags, bool user_page = false, bool* tighter = nullptr);

    // another frame for a page that is mapped to `was` now, the rest of the accounting stays.
    static bool SwapUserFrame(uint64_t root, uint64_t va, uint64_t was, uint64_t now, uint64_t flags);
    // unmap a single 4kb page. frees the physical frame if free_frame is true.
    static void UnmapPage(uint64_t virt_addr, bool free_frame = false);
    static void UnmapPageInAddressSpace(uint64_t root_pml4, uint64_t virt_addr,
                                        bool free_frame = false);
    static void UnmapRange(uint64_t virt_base, uint64_t bytes, bool free_frames = false);
    static void UnmapRangeInAddressSpace(uint64_t root_pml4, uint64_t virt_base,
                                         uint64_t bytes, bool free_frames = false);

    // maps a run of pages with one walk per page table instead of one per page. the run
    // stops at the page-table boundary, and kurono.ptrun=0 disables it.
    static uint32_t MapUserRun(uint64_t root, uint64_t va, const uint64_t* phys, uint32_t n, uint64_t flags, uint64_t* old);
    // unmap: the frames that were there in phys[0..*got), bit 0 = a user page. nothing is freed. an
    // empty part of the tables is skipped whole, so the result can be larger than n.
    static uint64_t UnmapUserRun(uint64_t root, uint64_t va, uint32_t n, uint64_t* phys, uint32_t* got, uint32_t* packed);
    // pages from va on that hold nothing of the program because a whole table is missing or one large page
    // of the kernel covers them (kernels = true). 0: look at the page itself. for ranges a program names
    static uint64_t EmptyRun(uint64_t root, uint64_t va, bool* kernels);
    // is anything mapped in [va, va + n pages), packed pages too? *at: the first one. -1: not here, look
    // page by page.
    static int AnyMapped(uint64_t root, uint64_t va, uint64_t n, uint64_t* at);
    // protect: as ProtectPageInAddressSpace with user_page; *hit counts the pages that are there.
    static uint64_t ProtectUserRun(uint64_t root, uint64_t va, uint32_t n, uint64_t flags, uint64_t* hit, bool* tighter);

    // query: returns the physical address mapped at virt_addr, or 0 if not mapped.
    static uint64_t QueryMapping(uint64_t virt_addr);
    static uint64_t QueryMappingInAddressSpace(uint64_t root_pml4, uint64_t virt_addr);
    static uint64_t QueryPageFlags(uint64_t virt_addr);
    static uint64_t QueryPageFlagsInAddressSpace(uint64_t root_pml4, uint64_t virt_addr);
    // raw pml4e/pdpte/pde/pte for va (0 past the first non-present level), for fault dumps.
    static void RawWalk(uint64_t root_pml4, uint64_t virt_addr, uint64_t out[4]);

    // unlinks empty page tables in a range, bottom-up and never the root. the caller holds
    // the mm lock and retires the returned frames through the quarantine.
    static int  UnlinkEmptyTablesInAddressSpace(uint64_t root_pml4, uint64_t start,
                                                uint64_t end, uint64_t* out, int cap);
    static void TableFrameFreeNote(uint64_t phys);  // clear the PTAUDIT table flag at release
    static bool SetPageTableReclaim(bool on);      // returns the effective state (PCIDE guard)
    static bool PageTableWalkQuiescent();          // no cpu inside a table walk

    // switch the active CR3 to a different page-table root.
    static void ActivateAddressSpace(uint64_t root_pml4);
    static void NoteCr3(uint64_t root);   // [asdead]
    static bool RootAlive(uint64_t root);                 // not freed, and it still maps the kernel
    static bool CpuMayRun(uint32_t cpu, uint64_t root);   // that cpu has this root loaded, or is loading it

    // flush tlb for a single page
    static void InvalidatePage(uint64_t virt_addr);

    // flush entire tlb (reload cr3)
    static void FlushTLB();

    // get the current pml4 physical address (from cr3)
    static uint64_t GetPML4();
    static uint64_t GetCurrentAddressSpace();

    // remove a run of frames from the kernel page tables so no ring-0 access can reach
    // them. a covering huge page is split down to 4kb first. it returns true if every
    // target was unmapped.
    static bool IsolateFrames(uint64_t phys_base, uint64_t count);

    // re-establish an identity (virt==phys) 4kb mapping for `count` frames
    // previously removed by IsolateFrames, restoring kernel access so the
    // frames can be wiped + freed on teardown.
    static bool RevealFrames(uint64_t phys_base, uint64_t count, uint64_t flags);

    // kmemx page-aging + compression primitives
    // all operate on a 4kb LEAF pte in `root_pml4` for `virt_addr`. they never
    // demote a huge page (only 4kb leaves are compression candidates) and never
    // flush the tlb themselves unless noted - kmemx batches a flush per scan. a
    // missing/huge/non-leaf translation makes every accessor a safe no-op.

    // age one leaf: if the hardware Accessed bit is set, clear it + reset the
    // generation to 0 and report 0; otherwise increment the generation (saturating
    // at 15) and report the new value. returns -1 if `virt_addr` is not a present
    // 4kb leaf. does NOT flush; the caller InvalidatePage's pages it cleared A on.
    //
    static int  KmemxAgeLeaf(uint64_t root_pml4, uint64_t virt_addr);

    // read the current 4-bit generation of a leaf (0..15), or -1 if not a leaf.
    static int  KmemxGetGeneration(uint64_t root_pml4, uint64_t virt_addr);

    // is this a present 4kb leaf whose backing frame == `phys`? (used by the
    // scanner to confirm a candidate is still the page it sampled).
    static bool KmemxIsLeafPresent(uint64_t root_pml4, uint64_t virt_addr);

    // atomically take a leaf out of service for compression: read its phys frame
    // + permission flags into *out_phys / *out_flags, then rewrite the leaf as
    // NOT-present carrying PTE_KMEMX_COMPRESSED (so the #pf handler routes it to
    // kmemx). returns false if it is not a present 4kb leaf. the caller frees the
    // frame (its bytes are now in the pool) and flushes the tlb.
    static bool KmemxMarkCompressed(uint64_t root_pml4, uint64_t virt_addr,
                                    uint64_t* out_phys, uint64_t* out_flags);

    // is this leaf a kmemx-compressed (not-present + marker) pte? the #pf handler
    // checks this before asking kmemx to decompress.
    static bool KmemxIsCompressed(uint64_t root_pml4, uint64_t virt_addr);

    // restore a previously-compressed leaf: map `phys` at `virt_addr` with
    // `flags` (clearing the marker + generation). used by the fault path after it
    // decompresses the blob into a fresh frame. flushes the single page if the
    // root is the active cr3.
    static bool KmemxRestoreLeaf(uint64_t root_pml4, uint64_t virt_addr,
                                 uint64_t phys, uint64_t flags);

private:
    static uint64_t pml4_phys;  // physical address of pml4 table
};
