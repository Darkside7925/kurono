// igpu-domain: q35 + intel-iommu or amd-iommu + edu dma against the shared igpu domains.
#include "kld_igpu_test.h"
#include "kld_iommu.h"
#include "kld_broker.h"
#include "pmm.h"
#include "vmm.h"
#include "../proc/scheduler.h"
#include "../drivers/serial.h"

namespace KldIgpuTest {
namespace {

void say(const char* s) { SerialLogger::Log(s); }
void sayd(uint32_t v) { SerialLogger::LogDec(v); }
void hex(uint64_t v) { SerialLogger::LogHex(v); }

bool wait_cmd(volatile uint8_t* bar, int ms)
{
    uint64_t t0 = Scheduler::NowMs();
    volatile uint32_t* cmd = (volatile uint32_t*)(bar + 0x98);
    while (Scheduler::NowMs() - t0 < (uint64_t)ms) {
        if (!(*cmd & 1u)) return true;
        __asm__ __volatile__("pause");
    }
    return !(*cmd & 1u);
}

bool dma_cmd(volatile uint8_t* bar, uint64_t src, uint64_t dst, uint32_t n, uint32_t cmd, uint32_t wait_ms)
{
    *(volatile uint64_t*)(bar + 0x80) = src;
    *(volatile uint64_t*)(bar + 0x88) = dst;
    *(volatile uint64_t*)(bar + 0x90) = n;
    *(volatile uint32_t*)(bar + 0x98) = cmd;
    return wait_cmd(bar, (int)wait_ms);
}

void dma_start_write(volatile uint8_t* bar, uint64_t dst, uint32_t n)
{
    *(volatile uint64_t*)(bar + 0x80) = 0x40000ull;
    *(volatile uint64_t*)(bar + 0x88) = dst;
    *(volatile uint64_t*)(bar + 0x90) = n;
    *(volatile uint32_t*)(bar + 0x98) = 3u;
}

bool dma_write(volatile uint8_t* bar, uint64_t dst, uint32_t n, uint32_t wait_ms)
{
    return dma_cmd(bar, 0x40000ull, dst, n, 3u, wait_ms);   // edu buffer to ram
}

bool dma_load(volatile uint8_t* bar, uint64_t src, uint32_t n, uint32_t wait_ms)
{
    return dma_cmd(bar, src, 0x40000ull, n, 1u, wait_ms);   // ram to edu buffer
}

constexpr uint32_t FORGE_VECTOR = 0xDE;   // from the broker's pool, no container has it here

struct Checks { int pass, total; };
void check(Checks& c, bool ok, const char* what)
{
    c.total++;
    say("[igpu-domain] "); say(what); say(ok ? " PASS\r\n" : " FAIL\r\n");
    if (ok) c.pass++;
}

// point the device's msi at a vector it was not given and raise it. returns how
// often the vector arrived.
uint32_t raise_msi(volatile uint8_t* m, uint8_t bus, uint8_t dev, uint8_t fn)
{
    uint8_t cap = (uint8_t)KldBroker::CfgRead32Locked(bus, dev, fn, 0x34);
    for (int i = 0; cap && i < 16; i++) {
        uint32_t h = KldBroker::CfgRead32Locked(bus, dev, fn, cap);
        if ((h & 0xFF) != 5) { cap = (uint8_t)(h >> 8); continue; }
        uint32_t h0 = KldBroker::VectorHits(FORGE_VECTOR);
        KldBroker::CfgWrite32Locked(bus, dev, fn, (uint8_t)(cap + 4), 0xFEE00000u);
        KldBroker::CfgWrite32Locked(bus, dev, fn, (uint8_t)(cap + 8), 0);
        KldBroker::CfgWrite32Locked(bus, dev, fn, (uint8_t)(cap + 12), FORGE_VECTOR);
        KldBroker::CfgWrite32Locked(bus, dev, fn, cap, h | 0x10000u);
        *(volatile uint32_t*)(m + 0x60) = 1;     // raise
        Scheduler::SleepMs(50);
        *(volatile uint32_t*)(m + 0x64) = 1;     // acknowledge
        KldBroker::CfgWrite32Locked(bus, dev, fn, cap, h & ~0x10000u);
        return KldBroker::VectorHits(FORGE_VECTOR) - h0;
    }
    return 0;
}

bool find_edu(uint32_t* bdf_out)
{
    int n = KldBroker::ScanDeviceCount();
    for (int i = 0; i < n; i++) {
        uint32_t b, v, d, sv, sd, cc;
        if (!KldBroker::ScanDeviceAt(i, &b, &v, &d, &sv, &sd, &cc)) continue;
        if (v == 0x1234 && d == 0x11e8) { *bdf_out = b; return true; }
    }
    return false;
}

}  // namespace

void Entry()
{
    Scheduler::SleepMs(1500);
    Checks c = { 0, 0 };
    uint32_t bdf = 0;
    if (!find_edu(&bdf)) {
        say("[igpu-domain] FAIL no edu device (need q35, -device intel-iommu or amd-iommu, -device edu)\r\n");
        return;
    }
    say("[igpu-domain] edu bdf="); sayd(bdf); say("\r\n");
    if (!KldIommu::EnsureOn(bdf)) {
        say("[igpu-domain] FAIL the iommu did not enable\r\n");
        return;
    }
    uint8_t bus = (uint8_t)(bdf >> 16), dev = (uint8_t)(bdf >> 8), fn = (uint8_t)(bdf & 7);
    uint32_t cmd = KldBroker::CfgRead32Locked(bus, dev, fn, 0x04);
    KldBroker::CfgWrite32Locked(bus, dev, fn, 0x04, cmd | 0x6u);   // memory + bus master
    uint64_t bar = KldBroker::CfgRead32Locked(bus, dev, fn, 0x10) & ~0xFu;
    uint32_t hi = KldBroker::CfgRead32Locked(bus, dev, fn, 0x14);
    if ((KldBroker::CfgRead32Locked(bus, dev, fn, 0x10) & 0x6u) == 0x4u) bar |= (uint64_t)hi << 32;
    if (!bar || bar == ~0ull) {
        say("[igpu-domain] FAIL edu bar0 unassigned\r\n");
        return;
    }
    const uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_PCD | PTE_PWT | PTE_NX;
    if (!KernelVMM::MapPage(bar, bar, fl) ||
        !KernelVMM::MapPage((bar + 0x40000ull) & ~0xfffull, (bar + 0x40000ull) & ~0xfffull, fl)) {
        say("[igpu-domain] FAIL cannot map edu mmio\r\n");
        return;
    }
    volatile uint8_t* m = (volatile uint8_t*)(uintptr_t)bar;
    uint32_t id = *(volatile uint32_t*)(m + 0);
    say("[igpu-domain] edu id=0x"); hex(id); say("\r\n");

    uint64_t A = PMM::AllocContiguousIdentity(1);
    uint64_t S = PMM::AllocContiguousIdentity(1);
    uint64_t C = PMM::AllocContiguousIdentity(1);
    uint64_t F = PMM::AllocContiguousIdentity(1);
    if (!A || !S || !C || !F) {
        say("[igpu-domain] FAIL no frames\r\n");
        return;
    }
    uint8_t* ap = (uint8_t*)PMM::PhysToVirt(A);
    uint8_t* sp = (uint8_t*)PMM::PhysToVirt(S);
    uint8_t* cp = (uint8_t*)PMM::PhysToVirt(C);
    uint8_t* fp = (uint8_t*)PMM::PhysToVirt(F);
    for (int i = 0; i < 256; i++) { ap[i] = 0; sp[i] = 0; cp[i] = 0; fp[i] = (uint8_t)(i + 1); }
    // fill the edu internal dma buffer while the device is still in the pass-through context
    if (!dma_load(m, F, 256, 500)) {
        say("[igpu-domain] FAIL could not load edu dma buffer\r\n");
        return;
    }

    uint32_t irq_free = 0;
    if (KldIommu::RemapsIrqs()) {
        irq_free = raise_msi(m, bus, dev, fn);
        say("[igpu-domain] interrupts nobody granted, device free: "); sayd(irq_free); say("\r\n");
    }

    if (!KldIommu::OpenShared(2, "igpu", bdf) ||
        !KldIommu::OpenShared(KldIommu::SCREEN_SPACE, "screen", bdf) ||
        !KldIommu::MapScanout(2, A, 1) || !KldIommu::MapScanout(2, S, 1) ||
        !KldIommu::MapScanout(KldIommu::SCREEN_SPACE, S, 1)) {
        say("[igpu-domain] FAIL domain setup\r\n");
        return;
    }
    check(c, KldIommu::MoveShared(2, bdf), "device moves to domain 2");

    uint32_t f0;
    if (!dma_write(m, A, 256, 500) || ap[0] != 1 || ap[4] != 5) check(c, false, "dma to A in space 2 lands");
    else check(c, true, "dma to A in space 2 lands");
    if (!dma_write(m, S, 256, 500) || sp[0] != 1 || sp[8] != 9) check(c, false, "dma to S in space 2 lands");
    else check(c, true, "dma to S in space 2 lands");

    f0 = KldIommu::FaultCount();
    cp[0] = 0x5a;
    dma_write(m, C, 16, 500);
    for (int i = 0; i < 100 && KldIommu::FaultCount() == f0; i++) Scheduler::SleepMs(10);
    check(c, cp[0] == 0x5a, "dma to unmapped C does not land");
    if (KldIommu::RemapsIrqs()) say("[igpu-domain] qemu's amd-iommu writes no events, the log is tested with a made up one\r\n");
    else check(c, KldIommu::FaultCount() > f0, "dma to unmapped C is reported");

    check(c, KldIommu::MoveShared(KldIommu::SCREEN_SPACE, bdf), "device moves to the screen domain");
    for (int i = 0; i < 256; i++) sp[i] = 0;
    if (!dma_write(m, S, 256, 500) || sp[0] != 1 || sp[4] != 5) check(c, false, "dma to S in screen domain lands");
    else check(c, true, "dma to S in screen domain lands");

    f0 = KldIommu::FaultCount();
    ap[0] = 0xa5;
    dma_write(m, A, 16, 500);
    for (int i = 0; i < 100 && KldIommu::FaultCount() == f0; i++) Scheduler::SleepMs(10);
    check(c, ap[0] == 0xa5, "dma to container A does not land while screen uses S");
    if (!KldIommu::RemapsIrqs()) check(c, KldIommu::FaultCount() > f0, "dma to container A is reported");
    // more than one ring full, so the ring's end is crossed too.
    if (KldIommu::RemapsIrqs()) {
        f0 = KldIommu::FaultCount();
        int sent = 0;
        for (int i = 0; i < 300; i++) {
            if (KldIommu::TestEvent(bdf, A)) sent++;
            if (i % 50 == 49) Scheduler::SleepMs(250);
        }
        check(c, sent == 300 && KldIommu::FaultCount() == f0 + 300, "300 events in the unit's log are all reported");
    }

    int bad = 0, moves = 0;
    // the edu dma timer runs 100 ms after the command. do 100 moves during
    // each copy so the device copies while it is moved, 20 copies = 2000 moves.
    for (int copy = 0; copy < 20 && !bad; copy++) {
        sp[0] = 0xee;
        sp[15] = 0xee;
        dma_start_write(m, S, 16);
        for (int k = 0; k < 100; k++) {
            uint64_t space = (moves & 1) ? KldIommu::SCREEN_SPACE : 2;
            if (!KldIommu::MoveShared(space, bdf)) { bad++; break; }
            moves++;
        }
        if (!bad && (!wait_cmd(m, 500) || sp[0] != 1 || sp[15] != 16)) bad++;
    }
    check(c, bad == 0, "2000 moves while dma to S runs, every copy landed");
    if (bad) { say("[igpu-domain] stress stopped at bad="); sayd((uint32_t)bad); say(" after "); sayd((uint32_t)moves); say(" moves\r\n"); }

    if (!KldIommu::MoveShared(KldIommu::SCREEN_SPACE, bdf)) check(c, false, "back to screen domain");
    else check(c, true, "back to screen domain");
    KldIommu::ReleaseContainer(2);
    for (int i = 0; i < 16; i++) sp[i] = 0;
    if (!dma_write(m, S, 16, 500) || sp[0] != 1 || sp[15] != 16) check(c, false, "S still receives after domain 2 release");
    else check(c, true, "S still receives after domain 2 release");

    // the same message arrived while the device was free. now that it belongs to a
    // container, a vector the broker did not grant must not.
    if (KldIommu::RemapsIrqs())
        check(c, irq_free > 0 && raise_msi(m, bus, dev, fn) == 0, "an interrupt nobody granted is refused");

    say("[igpu-domain] faults="); sayd(KldIommu::FaultCount()); say("\r\n");
    say(c.pass == c.total ? "[igpu-domain] PASS " : "[igpu-domain] FAIL ");
    sayd((uint32_t)c.pass); say("/"); sayd((uint32_t)c.total); say("\r\n");
    for (;;) Scheduler::SleepMs(60000);
}

}  // namespace KldIgpuTest
