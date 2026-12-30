//  kurono os - pci configuration space access lock
//  mechanism #1 keeps its address in one machine-wide port (0xcf8), so two cpus
//  reading or writing different devices interleaved their address and data.
//  every access in the kernel goes through the PCI::*Raw helpers in pci.h,
//  under this one irq-safe spinlock.
#include "pci.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"

namespace {
Spinlock g_pci_cfg_lock;
}

Spinlock& PCI::ConfigLock() { return g_pci_cfg_lock; }

// kurono.pcitest=1: two kernel processes on different cpus read two different
// dwords of one device. without the lock their 0xcf8 writes and 0xcfc reads
// interleave and each sees the other offset's value.
namespace {
volatile int g_pcitest_done[2];
volatile uint32_t g_pcitest_bad[2];
volatile int g_pcitest_go;
volatile uint32_t g_pcitest_addr;
volatile uint32_t g_pcitest_want[2];
volatile uint32_t g_pcitest_cpu[2];
volatile uint32_t g_pcitest_iters;

void pci_lock_worker(int id) {
    g_pcitest_cpu[id] = SMP::CpuIndex();
    while (!__atomic_load_n(&g_pcitest_go, __ATOMIC_ACQUIRE)) Scheduler::SleepMs(1);
    uint32_t bad = 0;
    uint32_t n = g_pcitest_iters;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t v = PCI::Read32Raw(g_pcitest_addr | (id ? 8u : 0u));
        if (v != g_pcitest_want[id]) bad++;
    }
    g_pcitest_bad[id] = bad;
    __atomic_store_n(&g_pcitest_done[id], 1, __ATOMIC_RELEASE);
    for (;;) Scheduler::SleepMs(600000);
}
void pci_worker0() { pci_lock_worker(0); }
void pci_worker1() { pci_lock_worker(1); }
}

void PCI::BootTestEntry() {
    Scheduler::SleepMs(2000);
    uint32_t addr = 0, id = 0, cls = 0;
    for (int bus = 0; bus < 16 && !addr; bus++)
        for (int dev = 0; dev < 32 && !addr; dev++)
            for (int fn = 0; fn < 8 && !addr; fn++) {
                uint32_t a = MakeAddr((uint8_t)bus, (uint8_t)dev, (uint8_t)fn, 0);
                uint32_t v0 = PCI::Read32Raw(a);
                if ((v0 & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                uint32_t v8 = PCI::Read32Raw(a | 8u);
                if (v0 != v8 && v8 != 0xFFFFFFFFu) { addr = a; id = v0; cls = v8; }
            }
    if (!addr) {
        SerialLogger::Log("[pcitest] FAIL no pci device with distinct dwords\r\n");
        for (;;) Scheduler::SleepMs(600000);
    }
    g_pcitest_addr = addr;
    g_pcitest_want[0] = id;
    g_pcitest_want[1] = cls;
    g_pcitest_iters = 200000;
    g_pcitest_done[0] = g_pcitest_done[1] = 0;
    g_pcitest_bad[0] = g_pcitest_bad[1] = 0;
    g_pcitest_cpu[0] = g_pcitest_cpu[1] = 99;
    __atomic_store_n(&g_pcitest_go, 0, __ATOMIC_RELEASE);
    Scheduler::SpawnKernelProcess("audio", pci_worker0, PRIO_NORMAL, 16, 64);
    Scheduler::SpawnKernelProcess("pcitest", pci_worker1, PRIO_NORMAL, 16, 64);
    Scheduler::SleepMs(50);
    __atomic_store_n(&g_pcitest_go, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 15000 && !(g_pcitest_done[0] && g_pcitest_done[1]); i++) Scheduler::SleepMs(1);
    bool ok = g_pcitest_done[0] && g_pcitest_done[1] &&
              g_pcitest_cpu[0] != g_pcitest_cpu[1] &&
              g_pcitest_bad[0] == 0 && g_pcitest_bad[1] == 0;
    SerialLogger::Log(ok ? "[pcitest] PASS " : "[pcitest] FAIL ");
    SerialLogger::LogDec((int)g_pcitest_bad[0]); SerialLogger::Log("/");
    SerialLogger::LogDec((int)g_pcitest_bad[1]); SerialLogger::Log(" bad, cpus ");
    SerialLogger::LogDec((int)g_pcitest_cpu[0]); SerialLogger::Log("/");
    SerialLogger::LogDec((int)g_pcitest_cpu[1]); SerialLogger::Log("\r\n");
    for (;;) Scheduler::SleepMs(600000);
}
