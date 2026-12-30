//  kurono os - virtio-balloon host device (see vballoon.h)
//
// two ways memory comes back from the guest:
//  - free page reporting: whole 2 mb blocks the guest's allocator has free are given back on the
//    guest's own accord, and get new frames when they are touched again;
//  - the balloon: when the host itself runs short, Tick raises a target and the guest hands over pages
//    until it is reached (dropping its caches first, then swapping what it can). the target goes down
//    again when the host has room. a guest whose programs want more than that is out of memory like
//    any computer: its kernel picks a program to end (no DEFLATE_ON_OOM, which would make it wait for
//    pages the host does not have).
#include "vballoon.h"
#include "virtio_dev.h"
#include "hypervisor.h"
#include "guest_mem.h"
#include "../kernel/pmm.h"
#include "../drivers/serial.h"

namespace {
    VirtioDev g_dev;
    bool g_have = false;
    uint64_t g_released = 0, g_inflated = 0;
    uint32_t g_reports = 0;
    uint32_t g_target = 0;                  // pages the guest is asked for
    uint32_t g_squeezes = 0;

    // the queues are numbered without gaps: inflate 0, deflate 1, reporting 2 (no stats, no hints)
    const int Q_INFLATE = 0, Q_REPORT = 2;
    const uint64_t F_REPORTING = 1ULL << 5; // VIRTIO_BALLOON_F_REPORTING

    void on_notify(VirtioDev* d, int qid) {
        VirtioChain c;
        int n = 0;
        if (qid == Q_REPORT) {
            while (VirtioPop(d, qid, &c)) {
                g_reports++;
                for (int i = 0; i < c.n; i++) g_released += Hypervisor::ReleaseGuestRam(c.addr[i], c.len[i]);
                VirtioPush(d, qid, c.head, 0);
                n++;
            }
        } else {
            while (VirtioPop(d, qid, &c)) {
                static uint32_t pfn[256];                    // one notify at a time: the vm lock is held
                if (qid == Q_INFLATE) {
                    uint32_t got = VirtioReadChain(&c, 0, pfn, sizeof(pfn)), off = 0;
                    while (got >= 4) {
                        g_inflated += Hypervisor::ReleaseGuestPages(pfn, (int)(got / 4));
                        off += got;
                        got = got == sizeof(pfn) ? VirtioReadChain(&c, off, pfn, sizeof(pfn)) : 0;
                    }
                }
                // deflate: nothing to do, a page gets a frame when the guest touches it
                VirtioPush(d, qid, c.head, 0);
                n++;
            }
        }
        if (n && !VirtioQuiet(d, qid)) VirtioRaise(d, qid);
    }
    uint32_t actual() { return g_dev.devcfg[4] | (g_dev.devcfg[5] << 8) | (g_dev.devcfg[6] << 16) | ((uint32_t)g_dev.devcfg[7] << 24); }
}

bool VBalloon::Init(uint8_t irq) {
    g_dev = {};
    g_dev.name = "virtio-balloon";
    g_dev.devtype = 5;
    g_dev.pci_class = 0x00; g_dev.pci_subclass = 0xFF;
    g_dev.irq = irq;
    g_dev.nqueues = 3;
    g_dev.queue_max = 128;
    g_dev.features = F_REPORTING;
    g_dev.devcfg_len = 16;                  // num_pages (ours), actual (the driver writes it), hint id, poison value
    g_dev.cfg_write = 0xF0;                 // bytes 4..7
    g_dev.notify = on_notify;
    g_dev.no_kls = true;
    g_released = g_inflated = 0; g_reports = 0; g_target = 0; g_squeezes = 0;
    g_have = VirtioRegister(&g_dev);
    return g_have;
}

// about once a second, under the vm lock. low: what the host wants to keep free
void VBalloon::Tick() {
    if (!g_have || !VirtioDriverOk(&g_dev) || !GuestMemoryManager::IsLazy()) return;
    const uint32_t test_mb = Hypervisor::FlagNum("kurono.vm.balloon", 0);   // test rig: a fixed target
    const uint64_t freeb = PMM::GetFreeMemory(), total = PMM::GetTotalMemory();
    uint64_t low = total / 8;
    if (low > (3ull << 30)) low = 3ull << 30;
    if (low < (512ull << 20)) low = 512ull << 20;
    const uint64_t guest = GuestMemoryManager::TotalBytes();
    const uint64_t most = guest > (768ull << 20) ? guest - (512ull << 20) : guest / 3;   // the guest keeps 512 mb
    const uint64_t resident = GuestMemoryManager::ResidentBytes();
    uint64_t want = (uint64_t)g_target << 12;
    if (test_mb) want = (uint64_t)test_mb << 20;
    else if (freeb < low || GuestMemoryManager::TakeStarved()) {
        // the guest never touched what is beyond its resident part: the target counts from its ceiling
        const uint64_t lack = low > freeb ? low - freeb : (64ull << 20);
        const uint64_t keep = resident > lack ? resident - lack : 0;
        const uint64_t t = guest > keep ? guest - keep : 0;
        if (t > want) want = t;
    } else if (want && freeb > low + low / 2) {
        const uint64_t back = (freeb - low) / 4;                  // a quarter of what is to spare per second
        want = want > back ? want - back : 0;
    }
    if (want > most) want = most;
    const uint32_t t = (uint32_t)(want >> 12);
    if (t == g_target) return;
    if (t > g_target && !g_target) g_squeezes++;
    const bool log = !g_target || !t;
    g_target = t;
    for (int i = 0; i < 4; i++) g_dev.devcfg[i] = (uint8_t)(t >> (8 * i));
    VirtioConfigChanged(&g_dev);
    if (log) {
        SerialLogger::Log("[balloon] target "); SerialLogger::LogDec((int)(want >> 20)); SerialLogger::Log(" MB, host free "); SerialLogger::LogDec((int)(freeb >> 20));
        SerialLogger::Log(" MB, guest holds "); SerialLogger::LogDec((int)(resident >> 20)); SerialLogger::Log(" MB\r\n");
    }
}

uint64_t VBalloon::ReleasedBytes() { return g_released; }
uint64_t VBalloon::InflatedBytes() { return g_inflated; }
uint32_t VBalloon::TargetMb() { return g_target >> 8; }
uint32_t VBalloon::HeldMb() { return g_have ? actual() >> 8 : 0; }
uint32_t VBalloon::Reports() { return g_reports; }

// end of file.
