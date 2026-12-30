//  kurono os - a small nvme controller for a kurono guest (see vnvme.h)
#include "vnvme.h"
#include "vpci.h"
#include "workdisk.h"
#include "guest_mem.h"
#include "hypervisor.h"
#include "../kernel/heap.h"
#include "../drivers/serial.h"

namespace {
    const int NQ = 17;                                    // admin + 16
    struct Sq { uint64_t base; uint32_t size, head; volatile uint32_t tail; uint16_t cq; bool on; };
    struct Cq { uint64_t base; uint32_t size, tail; volatile uint32_t head; uint8_t phase; bool on; };
    Sq g_sq[NQ];
    Cq g_cq[NQ];
    uint32_t g_cc = 0, g_csts = 0, g_aqa = 0;
    uint64_t g_asq = 0, g_acq = 0;
    uint8_t* g_buf = nullptr;                             // one command's data
    const uint32_t MDTS = 7, BUF = 4096u << MDTS;         // 512 KB
    volatile uint32_t g_ring = 0, g_busy = 0;
    uint32_t g_rd = 0, g_wr = 0, g_bad = 0;
    bool g_on = false;

    uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
    uint64_t rd64(const uint8_t* p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
    void w32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
    void zero(uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; i++) p[i] = 0; }
    void text(uint8_t* p, const char* s, int n) { for (int i = 0; i < n; i++) p[i] = *s ? (uint8_t)*s++ : ' '; }

    // the guest's buffer, page by page as the command describes it
    bool move(const uint8_t* e, uint32_t len, bool to_guest) {
        const uint64_t p1 = rd64(e + 24), p2 = rd64(e + 32);
        uint32_t done = 0;
        uint32_t n = 4096 - (uint32_t)(p1 & 4095); if (n > len) n = len;
        auto piece = [&](uint64_t gpa, uint32_t k) {
            bool ok = to_guest ? GuestMemoryManager::WriteGuestPhys(gpa, g_buf + done, k) : GuestMemoryManager::ReadGuestPhys(gpa, g_buf + done, k);
            done += k; return ok;
        };
        if (!piece(p1, n)) return false;
        if (done >= len) return true;
        if (len - done <= 4096) return piece(p2, len - done);
        uint64_t at = p2, ent = 0;
        while (done < len) {
            if (!GuestMemoryManager::ReadGuestPhys(at, &ent, 8)) return false;
            // the last place of a full list page points at the next list page
            if ((at & 4095) == 4088 && len - done > 4096) { at = ent; if (!GuestMemoryManager::ReadGuestPhys(at, &ent, 8)) return false; }
            uint32_t k = len - done < 4096 ? len - done : 4096;
            if (!piece(ent & ~4095ull, k)) return false;
            at += 8;
        }
        return true;
    }

    uint16_t identify(const uint8_t* e) {
        zero(g_buf, 4096);
        const uint32_t cns = rd32(e + 40) & 0xFF;
        if (cns == 1) {
            g_buf[0] = 0x36; g_buf[1] = 0x1B; g_buf[2] = 0xF4; g_buf[3] = 0x1A;
            text(g_buf + 4, "kuronowork0", 20); text(g_buf + 24, "QEMU NVMe Ctrl", 40); text(g_buf + 64, "1.0", 8);
            g_buf[77] = (uint8_t)MDTS; g_buf[78] = 1; w32(g_buf + 80, 0x00010400);
            g_buf[512] = 0x66; g_buf[513] = 0x44; w32(g_buf + 516, 1);
            g_buf[525] = 1;                                              // a write cache: flush is known
        } else if (cns == 0) {
            if (rd32(e + 4) == 1) {
                for (int k = 0; k < 3; k++) { w32(g_buf + k * 8, (uint32_t)WorkDisk::Sectors()); w32(g_buf + k * 8 + 4, (uint32_t)(WorkDisk::Sectors() >> 32)); }
                w32(g_buf + 128, 9u << 16);
            }
        } else if (cns == 2) w32(g_buf, 1);
        return move(e, 4096, true) ? 0 : 4;
    }

    // status in the nvme layout without the phase bit: type << 8 | code
    uint16_t admin(const uint8_t* e, uint32_t* res) {
        const uint32_t d10 = rd32(e + 40), d11 = rd32(e + 44);
        const uint32_t q = d10 & 0xFFFF, sz = (d10 >> 16) + 1;
        switch (e[0]) {
            case 0x06: return identify(e);
            case 0x05:
                if (!q || q >= NQ || sz < 2 || sz > 2048) return 0x101;
                g_cq[q].base = rd64(e + 24); g_cq[q].size = sz; g_cq[q].tail = 0; g_cq[q].head = 0; g_cq[q].phase = 1; g_cq[q].on = true;
                return 0;
            case 0x01:
                if (!q || q >= NQ || sz < 2 || sz > 2048 || (d11 >> 16) >= (uint32_t)NQ || !g_cq[d11 >> 16].on) return 0x101;
                g_sq[q].base = rd64(e + 24); g_sq[q].size = sz; g_sq[q].head = 0; g_sq[q].tail = 0; g_sq[q].cq = (uint16_t)(d11 >> 16); g_sq[q].on = true;
                return 0;
            case 0x00: if (q && q < NQ) g_sq[q].on = false; return 0;
            case 0x04: if (q && q < NQ) g_cq[q].on = false; return 0;
            case 0x09: case 0x0A: if ((d10 & 0xFF) == 7) *res = (NQ - 2) | (NQ - 2) << 16; return 0;
            case 0x02: zero(g_buf, 4096); move(e, 4096, true); return 0;
            case 0x08: *res = 1; return 0;
            default: return 1;
        }
    }

    uint16_t io(const uint8_t* e) {
        const uint64_t lba = rd64(e + 40);
        const uint32_t n = (rd32(e + 48) & 0xFFFF) + 1;
        switch (e[0]) {
            case 0x00: case 0x09: return 0;
            case 0x02:
                if (n * 512 > BUF) return 2;
                __atomic_add_fetch(&g_rd, 1u, __ATOMIC_RELAXED);
                if (lba + n > WorkDisk::Sectors()) return 0x80;
                if (!WorkDisk::Read(lba, n, g_buf)) { g_bad++; return 0x281; }
                return move(e, n * 512, true) ? 0 : 4;
            case 0x01:
                if (n * 512 > BUF) return 2;
                __atomic_add_fetch(&g_wr, 1u, __ATOMIC_RELAXED);
                if (lba + n > WorkDisk::Sectors()) return 0x80;
                if (!move(e, n * 512, false)) return 4;
                if (!WorkDisk::Write(lba, n, g_buf)) { g_bad++; return 0x81; }          // capacity exceeded
                return 0;
            case 0x08: {
                zero(g_buf, 4096);
                uint64_t l = lba; uint32_t left = n;
                while (left) { uint32_t k = left > 8 ? 8 : left; if (!WorkDisk::Write(l, k, g_buf)) return 0x81; l += k; left -= k; }
                return 0;
            }
            default: return 1;
        }
    }

    void complete(int q, uint16_t cid, uint16_t st, uint32_t res) {
        Cq& c = g_cq[g_sq[q].cq];
        if (!c.on) return;
        uint8_t e[16];
        w32(e, res); w32(e + 4, 0); w32(e + 8, g_sq[q].head | (uint32_t)q << 16);
        w32(e + 12, (uint32_t)cid | (uint32_t)((st << 1) | c.phase) << 16);
        const uint64_t at = c.base + (uint64_t)c.tail * 16;
        // the last word carries the phase bit the guest waits for: it goes in after the rest
        GuestMemoryManager::WriteGuestPhys(at, e, 12);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        GuestMemoryManager::WriteGuestPhys(at + 12, e + 12, 4);
        if (++c.tail >= c.size) { c.tail = 0; c.phase ^= 1; }
    }

    void serve() {
        for (int q = 0; q < NQ; q++) {
            Sq& s = g_sq[q];
            while (s.on && (g_csts & 1) && s.head != __atomic_load_n(&s.tail, __ATOMIC_ACQUIRE)) {
                Cq& c = g_cq[s.cq];
                if ((c.tail + 1) % c.size == __atomic_load_n(&c.head, __ATOMIC_ACQUIRE)) break;   // no room for the answer yet
                uint8_t e[64];
                if (!GuestMemoryManager::ReadGuestPhys(s.base + (uint64_t)s.head * 64, e, 64)) { g_csts |= 2; return; }
                s.head = (s.head + 1) % s.size;
                const uint16_t cid = (uint16_t)(e[2] | e[3] << 8);
                uint32_t res = 0;
                if (!q && e[0] == 0x0C) continue;         // an event request is answered when there is an event: never
                const uint16_t st = q ? io(e) : admin(e, &res);
                complete(q, cid, st, res);
            }
        }
    }

    bool bar_read(VPCIDevice*, int, uint32_t off, uint8_t, uint32_t& v) {
        switch (off) {
            case 0x00: v = 2047u | 1u << 16 | 10u << 24; break;   // 2048 entries, contiguous, ready within 5 s
            case 0x04: v = 1u << 5; break;                        // nvm command set, 4 KB pages only
            case 0x08: v = 0x00010400; break;
            case 0x14: v = g_cc; break;
            case 0x1C: v = g_csts; break;
            case 0x24: v = g_aqa; break;
            case 0x28: v = (uint32_t)g_asq; break;
            case 0x2C: v = (uint32_t)(g_asq >> 32); break;
            case 0x30: v = (uint32_t)g_acq; break;
            case 0x34: v = (uint32_t)(g_acq >> 32); break;
            default: v = 0;
        }
        return true;
    }

    bool bar_write(VPCIDevice*, int, uint32_t off, uint8_t, uint32_t v) {
        if (off >= 0x1000) {
            const uint32_t i = (off - 0x1000) / 4, q = i / 2;
            if (q >= (uint32_t)NQ) return true;
            if (i & 1) { if (v < g_cq[q].size) __atomic_store_n(&g_cq[q].head, v, __ATOMIC_RELEASE); }
            else if (v < g_sq[q].size) __atomic_store_n(&g_sq[q].tail, v, __ATOMIC_RELEASE);
            __atomic_store_n(&g_ring, 1u, __ATOMIC_RELEASE);
            if (!Hypervisor::Threads()) VNvme::Inline();
            return true;
        }
        switch (off) {
            case 0x14:
                if ((v & 1) && !(g_cc & 1)) {
                    for (int q = 0; q < NQ; q++) { g_sq[q] = {}; g_cq[q] = {}; }
                    g_sq[0].base = g_asq; g_sq[0].size = (g_aqa & 0xFFF) + 1; g_sq[0].on = true;
                    g_cq[0].base = g_acq; g_cq[0].size = ((g_aqa >> 16) & 0xFFF) + 1; g_cq[0].phase = 1; g_cq[0].on = true;
                    g_csts = 1;
                } else if (!(v & 1)) { g_csts = 0; for (int q = 0; q < NQ; q++) g_sq[q].on = false; }
                if ((v >> 14) & 3) g_csts |= 2u << 2;             // shutdown asked for: done
                g_cc = v;
                break;
            case 0x24: g_aqa = v; break;
            case 0x28: g_asq = (g_asq & ~0xFFFFFFFFull) | v; break;
            case 0x2C: g_asq = (uint32_t)g_asq | (uint64_t)v << 32; break;
            case 0x30: g_acq = (g_acq & ~0xFFFFFFFFull) | v; break;
            case 0x34: g_acq = (uint32_t)g_acq | (uint64_t)v << 32; break;
            default: break;
        }
        return true;
    }
}

bool VNvme::Init() {
    if (!WorkDisk::IsOpen()) return false;
    if (!g_buf) g_buf = (uint8_t*)KernelHeap::Alloc(BUF);
    if (!g_buf) return false;
    for (int q = 0; q < NQ; q++) { g_sq[q] = {}; g_cq[q] = {}; }
    g_cc = g_csts = g_aqa = 0; g_asq = g_acq = 0; g_ring = 0; g_rd = g_wr = g_bad = 0;
    static VPCIDevice d;
    d = {};
    VPCI::Cfg16(&d, PCI_VENDOR_ID, 0x1B36); VPCI::Cfg16(&d, PCI_DEVICE_ID, 0x0010);
    VPCI::Cfg8(&d, PCI_CLASS, 0x01); VPCI::Cfg8(&d, PCI_SUBCLASS, 0x08); VPCI::Cfg8(&d, PCI_PROG_IF, 0x02);
    VPCI::Cfg16(&d, PCI_SUBSYS_VEND, 0x1AF4); VPCI::Cfg16(&d, PCI_SUBSYS_ID, 0x1100);
    d.bars[0].size = 0x4000; d.bars[0].is_mmio = true;
    d.irq_line = 11;
    d.bar_read = bar_read; d.bar_write = bar_write;
    d.name = "nvme (test disk)";
    g_on = VPCI::RegisterDevice(&d) >= 0;
    return g_on;
}

void VNvme::Reset() {
    g_on = false;
    if (g_rd || g_wr) {
        SerialLogger::Log("[vnvme] "); SerialLogger::LogDec((int)g_rd); SerialLogger::Log(" reads, "); SerialLogger::LogDec((int)g_wr);
        SerialLogger::Log(" writes, "); SerialLogger::LogDec((int)g_bad); SerialLogger::Log(" errors\r\n");
    }
    g_rd = g_wr = 0;
    if (g_buf) { KernelHeap::Free(g_buf); g_buf = nullptr; }
}

void VNvme::Inline() {
    if (!g_on) return;
    while (__atomic_load_n(&g_ring, __ATOMIC_ACQUIRE)) {
        if (__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)) return;     // another vcpu is at it and looks again
        while (__atomic_exchange_n(&g_ring, 0u, __ATOMIC_ACQ_REL)) serve();
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    }
}

void VNvme::Stats(uint32_t* r, uint32_t* w, uint32_t* e) { *r = g_rd; *w = g_wr; *e = g_bad; }

// end of file.
