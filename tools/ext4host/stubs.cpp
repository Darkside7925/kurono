// host-side stand-ins for the kernel services src/linux/ext4.cpp calls.
// only the host test harness (tools/ext4host) links this; the kernel never does.

#include "../../src/kernel/types.h"
#include "../../src/kernel/time.h"
#include "../../src/kernel/heap.h"
#include "../../src/kernel/pmm.h"
#include "../../src/kernel/vmm.h"
#include "../../src/drivers/serial.h"
#include "../../src/linux/ext4.h"
#include "../../src/proc/spinlock.h"
#include "../../src/proc/lockcheck.h"
#include "../../src/proc/smp.h"
#include "../../src/proc/scheduler.h"
#include "../../src/system/kos.h"
#include "../../src/drivers/nvme.h"
#include "../../src/third_party/lwext4_port/lwext4_port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

extern "C" void* malloc(size_t);
extern "C" void  free(void*);
extern "C" void  abort(void) __attribute__((noreturn));

volatile bool g_lockcheck_on = false;

//  heap: malloc, tracking nothing (the driver only relies on the pointer)

// cutfuzz: g_host_oom allocations in a million fail
uint32_t g_host_oom = 0, g_host_oomed = 0;
void* KernelHeap::Alloc(size_t size) {
    static uint64_t x = 88172645463325252ull;
    if (g_host_oom) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        if ((x >> 20) % 1000000 < g_host_oom) { g_host_oomed++; return 0; }
    }
    return malloc(size ? size : 1);
}
void  KernelHeap::Free(void* p) { free(p); }
extern "C" void* realloc(void*, size_t);
void* KernelHeap::Realloc(void* p, size_t size) { return realloc(p, size ? size : 1); }

//  pmm: the driver sizes its metadata block cache from RAM; report 4 GiB.
uint64_t PMM::usable_frames = (4ull << 30) / 4096;

//  serial: print to stdout, so the harness log reads like the kernel's

int g_host_quiet = 0;   // cutfuzz: thousands of mounts, no log
void SerialLogger::Log(const char* s) { if (!g_host_quiet) fputs(s, stdout); }
void SerialLogger::LogDec(int n) { if (!g_host_quiet) printf("%d", n); }
void SerialLogger::LogHex(uint32_t n) { if (!g_host_quiet) printf("0x%X", n); }
void SerialLogger::LogHex64(uint64_t n) { if (!g_host_quiet) printf("0x%llX", (unsigned long long)n); }

//  vmm: the driver's DMA check. host buffers are malloc'ed, so report them as
//  "kernel" (not user-mapped) and let DmaSafe accept them.

uint64_t KernelVMM::GetCurrentAddressSpace() { return 0; }
uint64_t KernelVMM::QueryPageFlagsInAddressSpace(uint64_t, uint64_t) { return 1; }   // PTE_PRESENT: a host pointer is "kernel"
// datapath's direct-DMA check (e4_dma_linear) asks for the real mapping and compares it with
// KernelPhysOf. On the host every pointer is identity mapped and no address is in the image.
// The host harness does not link without these.
uint64_t KernelVMM::QueryMappingInAddressSpace(uint64_t, uint64_t va) { return va; }
extern "C" { uint8_t kernel_start = 0; uint8_t kernel_end = 0; uint8_t kernel_phys_start = 0; }

//  lockcheck: no-op

void LockCheck::Register(const void*, int, const char*) {}
void LockCheck::OnAcquire(const void*, uint64_t) {}
void LockCheck::OnRelease(const void*) {}

//  smp / scheduler. the driver keys its writer locks by task identity
//  (e4_tok_self: GetCurrentProcess, else cpu+1) and readers vs writers by it.
//  on the kernel every thread is a distinct Process; the host harness runs
//  pthreads, so give each thread its OWN non-null Process*: the address of a
//  thread-local byte is unique per thread (and far above the cpu+1 values, so
//  it can never be mistaken for one). the driver never dereferences it, it only
//  compares identity.

static __thread char g_host_thread_tag;
uint32_t SMP::CpuIndex() { return 0; }
void SMP::ServicePendingTlbInline() {}
Process* Scheduler::GetCurrentProcess() { return (Process*)(void*)&g_host_thread_tag; }

//  time: monotonic, so the journal's batch-age trigger behaves like the kernel's clock (timestamps
//  themselves are not checked).
#include <time.h>
uint64_t g_host_skew_us = 0;   // cutfuzz moves the clock itself
SysTime TimeManager::NowUTC() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    SysTime v;
    v.us = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000) + g_host_skew_us;
    return v;
}

//  the journal's idle-batch timer task: the harness has no scheduler, and the age check at every
//  operation leave already commits a stale batch, so spawning is a no-op here.
void Scheduler::SleepMs(uint32_t) {}
Process* Scheduler::SpawnKernelProcess(const char*, void (*)(), ProcessPriorityTier,
                                       uint32_t, uint32_t) { return nullptr; }

//  boot flags: the harness passes them with EXT4HOST_CMDLINE, so a lock-mode A/B
//  (e.g. "kurono.ext4.grp=global") can be run without a rebuild. declared here
//  because the harness is built freestanding, where <stdlib.h> hides it.
extern "C" char* getenv(const char*);
const char* Kos::Cmdline() {
    const char* c = getenv("EXT4HOST_CMDLINE");
    return c ? c : "";
}

//  nvme flush: the harness writes through write(), nothing to flush

bool NVMe::Flush() { return true; }

//  lwext4 replay is the vendored library's job; the harness never has a dirty
//  journal (it mkfs's, mounts, unmounts cleanly), so make it a hard error to
//  reach it - a silent stub here would hide a real regression.

#ifndef E4HOST_REAL_REPLAY   // cutfuzz links the real bridge
int LwExt4::ReplayJournal(ReadFn, WriteFn, void*, uint64_t, uint64_t, uint32_t, FlushFn, void*) {
    fprintf(stderr, "host harness: LwExt4::ReplayJournal reached unexpectedly\n");
    abort();
}
#endif

// path buffers and the fixed-limit counters are kernel services the driver calls
#include "../../src/fs/pathbuf.h"
#include "../../src/system/limits.h"
void* pathbuf_alloc(int n) { return malloc((size_t)(n > 0 ? n : 1)); }
void pathbuf_free(void* p, int) { free(p); }
namespace Limits {
void Used(Id, uint32_t) {}
void Full(Id) {}
}
