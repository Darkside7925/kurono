//  kurono os - the second virtio-blk disk: My Linux's EFI files (see vefi.h)
#include "vefi.h"
#include "virtio_dev.h"
#include "efi_disk.h"
#include "guest_mem.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"

namespace {
    VirtioDev g_dev;
    bool g_have = false;
    uint64_t g_sectors = 0;
    char g_id[20];
    uint8_t* g_bounce = nullptr;
    const uint32_t BOUNCE = 256 * 1024;

    bool xfer(bool wr, uint64_t& sec, uint64_t gpa, uint32_t len) {
        if (len % 512) return false;
        uint32_t pos = 0;
        while (pos < len) {
            uint8_t* gm = GuestMemoryManager::GuestPhysToHost(gpa + pos);
            uint32_t run = GuestMemoryManager::ContigBytes(gpa + pos);
            if (!gm || run < 512) {
                if (!gm) return false;
                uint8_t tmp[512];
                if (wr) {
                    if (!GuestMemoryManager::ReadGuestPhys(gpa + pos, tmp, 512)) return false;
                    if (!EfiDisk::Rw(true, sec, 1, tmp)) return false;
                } else {
                    if (!EfiDisk::Rw(false, sec, 1, tmp)) return false;
                    if (!GuestMemoryManager::WriteGuestPhys(gpa + pos, tmp, 512)) return false;
                }
                sec += 1; pos += 512;
                continue;
            }
            uint32_t chunk = len - pos;
            if (chunk > run) chunk = run;
            if (chunk > BOUNCE - 4096) chunk = BOUNCE - 4096;
            chunk &= ~511u;
            if (!EfiDisk::Rw(wr, sec, chunk / 512, gm)) return false;
            sec += chunk / 512; pos += chunk;
        }
        return true;
    }

    void complete(VirtioDev* d, VirtioChain* c, uint8_t status, uint32_t written) {
        {
            uint64_t sa = c->addr[c->n - 1] + c->len[c->n - 1] - 1;
            uint8_t* sp = (c->n >= 1 && c->len[c->n - 1]) ? GuestMemoryManager::GuestPhysToHost(sa) : nullptr;
            if (sp) *sp = status;
            written += 1;
        }
        VirtioPush(d, 0, c->head, written);
    }

    void handle(VirtioDev* d, VirtioChain* c) {
        uint8_t status = 0; uint32_t written = 0;
        struct { uint32_t type, resv; uint64_t sector; } h;
        if (c->n < 2 || c->truncated || VirtioReadChain(c, 0, &h, 16) != 16) { status = 1; complete(d, c, status, 0); return; }
        if (h.type == 0 || h.type == 1) {
            bool wr = h.type == 1;
            uint64_t sec = h.sector;
            uint32_t moved = 0;
            uint32_t hdr_left = 16;
            for (int i = 0; i < c->n; i++) {
                uint64_t a = c->addr[i]; uint32_t l = c->len[i];
                if (i == 0 || hdr_left) {
                    uint32_t k = l < hdr_left ? l : hdr_left;
                    a += k; l -= k; hdr_left -= k;
                }
                if (i == c->n - 1) { if (l == 0) break; l -= 1; }
                if (l == 0) continue;
                if (c->write[i] != !wr) { status = 1; goto done; }
                if (!xfer(wr, sec, a, l)) { status = 1; goto done; }
                moved += l;
            }
            if (!wr) written = moved;
        } else if (h.type == 4) {
            if (!EfiDisk::Flush()) status = 1;
        } else if (h.type == 8) {
            written = VirtioWriteChain(c, 0, g_id, 20);
        } else status = 2;
done:
        complete(d, c, status, written);
    }

    void on_notify(VirtioDev* d, int qid) {
        if (qid != 0) return;
        VirtioChain c; int n = 0;
        while (VirtioPop(d, 0, &c)) { if (c.n >= 1) { handle(d, &c); n++; } }
        if (n) VirtioRaise(d, 0);
    }
}

bool VEfi::Init(uint8_t irq, const char* id) {
    g_have = false;
    if (!EfiDisk::Active()) return false;
    if (!g_bounce) g_bounce = (uint8_t*)PMM::AllocBytes(BOUNCE + 4096);
    if (!g_bounce) return false;
    g_sectors = EfiDisk::Sectors();
    if (!g_sectors) return false;
    for (int i = 0; i < 20; i++) g_id[i] = 0;
    for (int i = 0; id && id[i] && i < 20; i++) g_id[i] = id[i];
    g_dev = {};
    g_dev.name = "virtio-blk-efi";
    g_dev.devtype = 2;
    g_dev.pci_class = 0x01; g_dev.pci_subclass = 0x00;
    g_dev.irq = irq;
    g_dev.nqueues = 1;
    g_dev.queue_max = 256;
    g_dev.features = (1ULL << 9) | (1ULL << 2) | (1ULL << 28);
    g_dev.no_kls = true;
    g_dev.reset = nullptr;
    for (int i = 0; i < 8; i++) g_dev.devcfg[i] = (uint8_t)(g_sectors >> (8 * i));
    g_dev.devcfg[12] = VIRTIO_CHAIN_MAX - 2;
    g_dev.devcfg_len = 24;
    g_dev.notify = on_notify;
    g_have = VirtioRegister(&g_dev);
    SerialLogger::Log("[vefi] EFI disk (own copy) ");
    SerialLogger::LogDec((int)(g_sectors >> 11));
    SerialLogger::Log(g_have ? " MB\r\n" : " MB (register failed)\r\n");
    return g_have;
}
bool VEfi::Active() { return g_have; }
// end of file.
