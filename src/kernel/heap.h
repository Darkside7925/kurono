#pragma once
#include "types.h"

// kernel heap - free-list allocator with coalescing The heap starts from a small 64 KB static buffer
// in bss. Once the pmm is ready, ExpandWithPMM() takes a large region from physical memory, up to 256
// MB or a quarter of the available RAM, whichever is smaller. All later allocations come from that
// pool.

// block header placed before every allocation (16 bytes, naturally aligned)
struct HeapBlock {
    uint64_t size;        // size of the data area (not including this header)
    uint64_t flags;       // bit 0: 1 = used, 0 = free. upper bits: magic.
};

#define HEAP_MAGIC_USED  0xCAFEBEEF00000001ULL
#define HEAP_MAGIC_FREE  0xDEADFEED00000000ULL
#define HEAP_BLOCK_USED  1ULL
#define HEAP_HEADER_SIZE sizeof(HeapBlock)  // 16 bytes

class KernelHeap {
public:
    static void  Init();              // starts from the static buffer in bss
    static void  ExpandWithPMM();     // takes the big region from the pmm
    [[noreturn]] static void HoldForTest(volatile uint32_t* held);
    static void* Alloc(size_t size);
    static void* AllocFrom(size_t size, void* site);   // Alloc with an explicit census site (operator new)
    // kurono.memcensus=1 live-allocation side table
    static void     CensusEnable();
    static uint32_t CensusCapacity();
    static uint32_t CensusOverflow();
    static bool     CensusEntry(uint32_t i, uint32_t* site, uint32_t* size);
    static void* Realloc(void* ptr, size_t new_size);
    static void  Free(void* ptr);
    static void  Reset();
    // run fn(arg) under the heap's own lock (taskmem side tables)
    static void  LockedCall(void (*fn)(void*), void* arg);

    // true if ptr is the payload of a live (allocated) heap block. lets a
    // caller that may hold a stale/non-heap pointer (e.g. content deserialized
    // from a saved image, or already freed elsewhere) avoid a stray Free()
    // that would trip "bad magic" and corrupt the allocator.
    static bool  IsValidBlock(void* ptr);

    // statistics
    static size_t GetUsed();
    static size_t GetFree();
    static size_t GetTotal();

    // a one line serial summary, [memrep] <tag> ..., of pmm and heap use. It tracks the
    // boot time memory cost at fixed points.
    static void LogMemReport(const char* tag);
    // background heap reserve (the logging kernel process, every 500 ms, no kls):
    // keep one big free block so a syscall rarely has to grow the heap itself, and
    // give back the free tail of every region (and whole empty regions) to the
    // pmm, so a long fork/exec/mmap workload does not ratchet the heap for good.
    static void RefillReserve();
    // one "[heapreg] ..." line per region (cap, live bytes, free tail), for the
    // memcensus report: shows what the heap still holds and what it gave back.
    static void LogLayout(const char* tag);
    static void SetReserve(bool on);   // kurono.heapreserve=0
    static void SetTrim(bool on);      // kurono.heap.trim=0 (alias: kurono.heap.shrink=0): keep every region for good
    static void SetLean(bool on);      // kurono.heap.lean=0: old growth sizing
    static void SetCounters(bool on);      // kurono.heap.counters=0: walk every block again
    static void SetLazyFree(bool on);      // kurono.heap.lazyfree=0: an empty region goes back in Free
    static void SetReallocLocked(bool on); // kurono.heap.realloclock=1: Realloc copies under the lock
    static void SetVerify(bool on);        // kurono.heap.verify=1: counters against a walk
    static void Churn(uint32_t* grows, uint32_t* drops, uint32_t* mismatches);
    static void SelfTest();           // kurono.heaptest=1

private:
    static void Coalesce(HeapBlock* block);
    static HeapBlock* FindFree(size_t size);
    static void* ReallocCopy(void* ptr, size_t new_size, void* site);

    // bootstrap heap (small, bss-resident, 16-byte aligned)
    alignas(16) static uint8_t  boot_buffer[];
    static const size_t BOOT_CAPACITY;

    // active heap region (starts as boot_buffer, switches to pmm region)
    static uint8_t* heap_base;
    static size_t   heap_capacity;
    static bool     initialized;
    static bool     expanded;
};
