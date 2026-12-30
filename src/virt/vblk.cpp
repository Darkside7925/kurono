//  kurono os - virtio-blk host device (see vblk.h)
#include "vm_trace.h"
#include "vblk.h"
#include "virtio_dev.h"
#include "../drivers/nvme.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"
#include "../kernel/types.h"
#include "guest_mem.h"
#include "cow_disk.h"
#include "hypervisor.h"        // the vm lock for completions
#include "../drivers/timer.h"
#include "vmexit.h"            // the clock
#include "../proc/scheduler.h"
void LinuxSyscallVcpuWake(uint32_t k);

namespace {
    VirtioDev g_dev;
    uint64_t g_base_lba = 0;      // device lba of sector 0 of the image
    uint64_t g_sectors = 0;       // 512 byte sectors
    uint32_t g_lbasz = 512;
    bool     g_have = false;
    uint8_t* g_bounce = nullptr;  // one bounce buffer, BOUNCE bytes: the synchronous path's
    const uint32_t BOUNCE = 256 * 1024;
    const int WORKERS = VBlk::WORKER_COUNT;
    uint8_t* g_wbounce[WORKERS + 1];      // one each for the workers, the last for the vcpu threads
    volatile bool g_direct = true;        // kurono.vm.blkdirect=0: always through a bounce buffer
    volatile uint32_t g_inl_busy = 0;     // that last one is taken
    volatile uint32_t g_chunk_lk = 0, g_win_lk = 0, g_cow_lk = 0;
    struct Lk {                           // held across disk calls, by threads that never sleep
        volatile uint32_t* w;
        explicit Lk(volatile uint32_t* x, bool take = true) : w(take ? x : nullptr) { if (w) while (__atomic_exchange_n(w, 1u, __ATOMIC_ACQUIRE)) while (*w) __asm__ volatile("pause"); }
        ~Lk() { if (w) __atomic_store_n(w, 0u, __ATOMIC_RELEASE); }
    };
    uint32_t g_reads, g_writes, g_flushes, g_errors;
    uint64_t g_bytes_r, g_bytes_w;
    uint64_t g_oob = 0;           // requests refused for leaving the extent
    char     g_id[20];
    bool     g_cow = false;       // CowDisk backs the disk (own linux, overlay mode)
    bool     g_flush_dev = false; // a guest flush flushes the nvme too (own linux, write-through)

    // chunked disk: virtual sectors [0, g_img_sectors) are the image, the rest are
    // chunk files NAME.000 ... of g_chunk_sec sectors each, created on their first write; a
    // chunk that does not exist reads as zeros.
    const uint32_t MAX_CHUNKS = 1000;
    uint64_t g_img_sectors = 0, g_chunk_sec = 0;
    uint32_t g_chunk_bytes = 0, g_nchunks = 0, g_chunks_present = 0;
    uint64_t* g_chunk_lba = nullptr;
    char     g_chunk_prefix[8], g_img83[11];
    bool     g_chunk_warned = false;

    // read or write n 512-byte sectors at sector s of the extent starting at device lba base, through
    // the bounce buffer, with read-modify-write for larger lba sizes. each request is checked
    // against ext_lbas just before nvme, so the guest cannot leave its extent. writes use window 4.
    bool raw(bool wr, uint64_t base, uint64_t ext_lbas, uint64_t s, uint32_t n, uint8_t* buf, bool win4, uint8_t* bounce) {
        uint64_t byte_off = s * 512, bytes = (uint64_t)n * 512;
        uint64_t lba0 = base + byte_off / g_lbasz;
        uint32_t skip = (uint32_t)(byte_off % g_lbasz);
        uint32_t nl = (uint32_t)((skip + bytes + g_lbasz - 1) / g_lbasz);
        if ((uint64_t)nl * g_lbasz > BOUNCE) return false;
        if (!n || lba0 < base || lba0 + nl < lba0 || lba0 + nl > base + ext_lbas) {
            g_oob++;
            if (g_oob <= 4) {
                SerialLogger::Log("[vblk] REFUSED a request outside the guest disk: lba ");
                SerialLogger::LogHex64(lba0); SerialLogger::Log(" + "); SerialLogger::LogDec((int)nl);
                SerialLogger::Log(", extent "); SerialLogger::LogHex64(base); SerialLogger::Log(" + ");
                SerialLogger::LogHex64(ext_lbas); SerialLogger::Log("\r\n");
            }
            return false;
        }
        // whole blocks: the controller reads and writes the guest's memory itself. every piece handed in
        // here is one run of host frames (xfer), and a chunk is not given back while a request uses it
        const bool direct = g_direct && skip == 0 && (bytes % g_lbasz) == 0 && !((uintptr_t)buf & 3);
        uint8_t* io = direct ? buf : bounce;
        if (!wr) {
            bool ok = false;
            for (int t = 0; t < 3 && !ok; t++) ok = NVMe::Read(lba0, nl, io);
            if (!ok) return false;
            if (!direct) memcpy(buf, io + skip, (size_t)bytes);
            return true;
        }
        if (!direct) {
            if (skip != 0 || (bytes % g_lbasz) != 0) {      // partial lba: read first
                if (!NVMe::Read(lba0, nl, io)) return false;
            }
            memcpy(io + skip, buf, (size_t)bytes);
        }
        bool ok = false;
        const bool win = win4 && NVMe::WriteGuardOn();       // there is one window 4: one writer at a time, and only under the guard
        Lk lk(&g_win_lk, win);
        if (win) NVMe::SetWriteWindow4(lba0, lba0 + nl);
        for (int t = 0; t < 3 && !ok; t++) ok = NVMe::Write(lba0, nl, io);
        if (win) NVMe::SetWriteWindow4(0, 0);
        return ok;
    }

    bool make_chunk(uint32_t c) {
        Lk lk(&g_chunk_lk);
        if (g_chunk_lba[c]) return true;                             // another request made it
        char nm[11];
        for (int i = 0; i < 8; i++) nm[i] = g_chunk_prefix[i];
        nm[8] = (char)('0' + c / 100); nm[9] = (char)('0' + (c / 10) % 10); nm[10] = (char)('0' + c % 10);
        uint64_t lba = 0;
        int rc = DiskLog::CreateGuestChunk(nm, g_chunk_bytes, &lba);
        DiskLog::ArmGuestImage(g_img83, nullptr, nullptr);          // creating a chunk cleared window 3
        if (rc == 7) {                                               // exists but was not found at start: look again
            // into a table of its own: the scan clears it first, and other requests read g_chunk_lba meanwhile
            // (a chunk without an address is zeros to them)
            uint64_t* t = (uint64_t*)PMM::AllocBytes(MAX_CHUNKS * sizeof(uint64_t));
            const int f = t ? DiskLog::GuestChunkScan(g_chunk_prefix, g_chunk_bytes, t, (int)MAX_CHUNKS) : -1;
            const uint64_t l = f > 0 ? t[c] : 0;
            if (t) PMM::FreeBytes(t, MAX_CHUNKS * sizeof(uint64_t));
            if (l) { __atomic_store_n(&g_chunk_lba[c], l, __ATOMIC_RELEASE); return true; }
        }
        if (rc != 0) {
            if (!g_chunk_warned) {
                g_chunk_warned = true;
                SerialLogger::Log("[vblk] cannot create guest disk chunk "); SerialLogger::LogDec((int)c);
                SerialLogger::Log(": rc="); SerialLogger::LogDec(rc);
                SerialLogger::Log(rc == 6 ? " (partition full or no contiguous run)\r\n" : "\r\n");
            }
            return false;
        }
        __atomic_store_n(&g_chunk_lba[c], lba, __ATOMIC_RELEASE);
        g_chunks_present++;
        return true;
    }

    // virtual sector range -> image / chunks
    bool rw(bool wr, uint64_t s, uint32_t n, uint8_t* buf, uint8_t* bounce) {
        if (s + n > g_sectors || s + n < s) return false;
        if (!g_have) return false;
        if (g_cow) { Lk lk(&g_cow_lk); return CowDisk::Rw(wr, s, n, buf); }
        while (n) {
            uint32_t piece;
            if (s < g_img_sectors) {
                piece = (uint32_t)((g_img_sectors - s) < n ? (g_img_sectors - s) : n);
                if (!raw(wr, g_base_lba, g_img_sectors * 512 / g_lbasz, s, piece, buf, false, bounce)) return false;
            } else {
                uint64_t rel = s - g_img_sectors;
                uint32_t c = (uint32_t)(rel / g_chunk_sec);
                uint64_t off = rel % g_chunk_sec;
                piece = (uint32_t)((g_chunk_sec - off) < n ? (g_chunk_sec - off) : n);
                if (c >= g_nchunks) return false;
                if (!g_chunk_lba[c]) {
                    if (!wr) memset(buf, 0, (size_t)piece * 512);
                    else if (!make_chunk(c)) return false;
                }
                if (g_chunk_lba[c] && !raw(wr, g_chunk_lba[c], g_chunk_bytes / g_lbasz, off, piece, buf, true, bounce)) return false;
            }
            s += piece; n -= piece; buf += (size_t)piece * 512;
        }
        return true;
    }

    // move `len` bytes between the image at sector `sec` and guest memory at
    // `gpa`, splitting at host chunk boundaries and the bounce size
    bool xfer(bool wr, uint64_t& sec, uint64_t gpa, uint32_t len, uint8_t* bounce) {
        if (len % 512) return false;
        uint32_t pos = 0;
        while (pos < len) {
            uint8_t* gm = GuestMemoryManager::GuestPhysToHost(gpa + pos);
            uint32_t run = GuestMemoryManager::ContigBytes(gpa + pos);
            if (!gm || run < 512) {
                // a sector straddling two host chunks: stage it whole
                if (!gm) return false;
                uint8_t tmp[512];
                if (wr) {
                    if (!GuestMemoryManager::ReadGuestPhys(gpa + pos, tmp, 512)) return false;
                    if (!rw(true, sec, 1, tmp, bounce)) return false;
                } else {
                    if (!rw(false, sec, 1, tmp, bounce)) return false;
                    if (!GuestMemoryManager::WriteGuestPhys(gpa + pos, tmp, 512)) return false;
                }
                sec += 1; pos += 512;
                continue;
            }
            uint32_t chunk = len - pos;
            if (chunk > run) chunk = run;
            if (chunk > BOUNCE - 4096) chunk = BOUNCE - 4096;
            chunk &= ~511u;
            if (!rw(wr, sec, chunk / 512, gm, bounce)) return false;
            sec += chunk / 512; pos += chunk;
        }
        return true;
    }

    // the transfer itself: no lock needed, any number of them at once
    void transfer(VirtioChain* c, uint8_t* bounce, uint8_t* st, uint32_t* wrote) {
        uint8_t status = 0;     // VIRTIO_BLK_S_OK
        uint32_t written = 0;
        struct { uint32_t type, resv; uint64_t sector; } h;
        if (c->n < 2 || c->truncated || VirtioReadChain(c, 0, &h, 16) != 16) { status = 1; goto done; }
        if (h.type == 0 || h.type == 1) {                 // IN / OUT
            bool wr = (h.type == 1);
            uint64_t sec = h.sector;
            uint32_t moved = 0;
            // data descriptors: everything but the header bytes and the status byte
            uint32_t hdr_left = 16;
            for (int i = 0; i < c->n; i++) {
                uint64_t a = c->addr[i]; uint32_t l = c->len[i];
                if (i == 0 || hdr_left) {                 // header may share a descriptor
                    uint32_t k = l < hdr_left ? l : hdr_left;
                    a += k; l -= k; hdr_left -= k;
                }
                if (i == c->n - 1) { if (l == 0) break; l -= 1; }   // status byte
                if (l == 0) continue;
                if (c->write[i] != !wr) { status = 1; goto done; }
                if (!xfer(wr, sec, a, l, bounce)) { status = 1; __atomic_add_fetch(&g_errors, 1u, __ATOMIC_RELAXED); goto done; }
                moved += l;
            }
            if (wr) { __atomic_add_fetch(&g_writes, 1u, __ATOMIC_RELAXED); __atomic_add_fetch(&g_bytes_w, (uint64_t)moved, __ATOMIC_RELAXED); }
            else { __atomic_add_fetch(&g_reads, 1u, __ATOMIC_RELAXED); __atomic_add_fetch(&g_bytes_r, (uint64_t)moved, __ATOMIC_RELAXED); written = moved; }
        } else if (h.type == 4) {                         // FLUSH
            // the driver sends it only after the writes it covers were completed, and a write is
            // completed only after NVMe::Write returned: nothing in flight belongs to it
            __atomic_add_fetch(&g_flushes, 1u, __ATOMIC_RELAXED);
            if (g_cow) { Lk lk(&g_cow_lk); if (!CowDisk::Flush()) status = 1; }   // the overlay map must be on disk before the guest relies on it
            // the user's own partition written directly: the guest's journal relies on it
            if (!g_cow && g_flush_dev && !NVMe::Flush()) status = 1;
        } else if (h.type == 8) {                         // GET_ID
            written = VirtioWriteChain(c, 0, g_id, 20);
        } else {
            status = 2;                                   // UNSUPP
        }
    done:
        *st = status; *wrote = written;
    }

    // under the vm lock: status byte, used ring
    void complete(VirtioDev* d, VirtioChain* c, uint8_t status, uint32_t written) {
        // the status byte is the last byte of the last descriptor
        {
            uint64_t sa = c->addr[c->n - 1] + c->len[c->n - 1] - 1;
            uint8_t* sp = (c->n >= 1 && c->len[c->n - 1]) ? GuestMemoryManager::GuestPhysToHost(sa) : nullptr;
            if (sp) *sp = status;
            written += 1;
        }
        VirtioPush(d, 0, c->head, written);
    }

    void handle(VirtioDev* d, VirtioChain* c) {
        uint8_t st = 0; uint32_t w = 0;
        transfer(c, g_bounce, &st, &w);
        complete(d, c, st, w);
    }

    // the asynchronous path
    //
    // slots hold requests that left the ring. popping and completing happen under the vm lock, the
    // transfer between them under none. a request stays in g_dma while its data moves; a device
    // reset waits for that count and throws the results away (generation).
    const uint32_t QMAX = 256;
    struct Slot { VirtioChain c; uint32_t gen; uint64_t t0; bool delayed; };
    VmTrace::DiskCounts disk;
    uint32_t last_front, repeats;
    Slot*    g_slot = nullptr;
    uint16_t g_fifo[QMAX], g_free[QMAX];
    uint32_t g_fr = 0, g_fw = 0, g_nfree = 0;       // under g_qlk
    volatile uint32_t g_qlk = 0, g_gen = 0, g_dma = 0, g_idle = 0;
    volatile bool g_async = false;
    bool g_oldwake = false;     // kurono.vm.blkwake=0: count-based wakeups, stranded= grows
    uint32_t st_inl = 0, st_work = 0, st_wake = 0, st_deep = 0;
    uint64_t st_lat = 0, st_latmax = 0, st_dev = 0;   // us: ring to interrupt, and the disk's part of it

    struct QLock {
        uint64_t f;
        QLock() { __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory"); while (__atomic_exchange_n(&g_qlk, 1u, __ATOMIC_ACQUIRE)) while (g_qlk) __asm__ volatile("pause"); }
        ~QLock() { __atomic_store_n(&g_qlk, 0u, __ATOMIC_RELEASE); if (f & 0x200) __asm__ volatile("sti" ::: "memory"); }
    };

    // ring -> slots, under the vm lock
    uint32_t pull(VirtioDev* d) {
        uint32_t n = 0;
        for (;;) {
            int s = -1;
            { QLock q; if (g_nfree) s = g_free[--g_nfree]; }
            if (s < 0) break;                       // all slots in flight: the next completion pulls again
            if (!VirtioPop(d, 0, &g_slot[s].c) || g_slot[s].c.n < 1) {
                const bool bad = g_slot[s].c.n < 1 && VirtioHasAvail(d, 0);
                QLock q; g_free[g_nfree++] = (uint16_t)s;
                if (bad) continue;
                break;
            }
            g_slot[s].delayed = false;
            __atomic_add_fetch(&disk.queued, 1u, __ATOMIC_RELAXED);
            g_slot[s].gen = g_gen; g_slot[s].t0 = VMExitHandler::GuestClockNs();
            QLock q; g_fifo[g_fw++ % QMAX] = (uint16_t)s;
            n++;
        }
        return n;
    }

    int take() {
        QLock q;
        if (g_fr == g_fw) return -1;
        const int s = g_fifo[g_fr++ % QMAX];
        __atomic_add_fetch(&g_dma, 1u, __ATOMIC_SEQ_CST);
        return s;
    }

    void wake(uint32_t n) {
        for (int i = 0; i < WORKERS && n; i++) {
            const uint32_t bit = 1u << i;
            if (!(__atomic_load_n(&g_idle, __ATOMIC_SEQ_CST) & bit)) continue;
            // Concurrent producers must not both spend a wake on the same idle worker.
            if (!(__atomic_fetch_and(&g_idle, ~bit, __ATOMIC_SEQ_CST) & bit)) continue;
            LinuxSyscallVcpuWake(VBlk::WORKER_KEY + (uint32_t)i);
            __atomic_add_fetch(&st_wake, 1u, __ATOMIC_RELAXED);
            n--;
        }
    }

    // a write into a piece of the disk that does not exist yet while another thread is making one:
    // that takes a while (64 mb of zeros), and this thread would only spin for it
    bool must_wait(const Slot& r) {
        if (!g_nchunks || !g_chunk_lk || r.c.n < 2 || r.c.write[1]) return false;
        struct { uint32_t type, resv; uint64_t sector; } h;
        if (VirtioReadChain(&r.c, 0, &h, 16) != 16 || h.type != 1) return false;
        const uint64_t end = h.sector + (VirtioChainLen(&r.c, false) - 16 + 511) / 512;
        for (uint64_t s = h.sector > g_img_sectors ? h.sector : g_img_sectors; s < end; s += g_chunk_sec - (s - g_img_sectors) % g_chunk_sec) {
            const uint64_t c = (s - g_img_sectors) / g_chunk_sec;
            if (c < g_nchunks && !__atomic_load_n(&g_chunk_lba[c], __ATOMIC_ACQUIRE)) return true;
        }
        return false;
    }

    // one request from the data to the guest's interrupt. false = put back, try something else
    bool finish(int s, uint8_t* bounce, bool worker) {
        Slot& r = g_slot[s];
        if (must_wait(r)) {
            QLock q;
            g_fifo[g_fw++ % QMAX] = (uint16_t)s;
            __atomic_sub_fetch(&g_dma, 1u, __ATOMIC_SEQ_CST);
            return false;
        }
        uint8_t st = 1; uint32_t w = 0;
        const uint64_t d0 = VMExitHandler::GuestClockNs();
        if (r.gen == g_gen) transfer(&r.c, bounce, &st, &w);
        const uint64_t d1 = VMExitHandler::GuestClockNs();
        __atomic_sub_fetch(&g_dma, 1u, __ATOMIC_SEQ_CST);
        Hypervisor::ParLock();
        uint32_t more = 0;
        bool irq = false;
        if (r.gen == g_gen && Hypervisor::Threads()) {
            complete(&g_dev, &r.c, st, w);
            if (r.delayed) {
                if (st) __atomic_add_fetch(&disk.delayed_errors, 1u, __ATOMIC_RELAXED);
                __atomic_add_fetch(&disk.delayed_replied, 1u, __ATOMIC_RELAXED);
            }
            __atomic_add_fetch(&disk.replied, 1u, __ATOMIC_RELAXED);
            const uint64_t lat = (d1 - r.t0) / 1000;
            st_dev += (d1 - d0) / 1000;
            st_lat += lat; if (lat > st_latmax) st_latmax = lat;
            irq = !VirtioQuiet(&g_dev, 0);
            if (irq) VirtioRaise(&g_dev, 0);
        }
        { QLock q; g_free[g_nfree++] = (uint16_t)s; }
        if (Hypervisor::Threads()) more = pull(&g_dev);      // the driver may have added some without a doorbell
        Hypervisor::ParUnlock();
        if (irq && Hypervisor::PicPending()) Hypervisor::KickVcpu(0);   // only the old interrupt line needs it
        // a worker takes the next one itself. a guest cpu goes back to its guest: what it picked up here
        // belongs to somebody else, and the driver rings no bell for it again
        const uint32_t mine = (worker || g_oldwake) ? 1u : 0u;
        if (more > mine) wake(more - mine);
        return true;
    }

    void on_reset(VirtioDev*) {                              // under the vm lock
        if (!g_async) return;
        __atomic_add_fetch(&g_gen, 1u, __ATOMIC_SEQ_CST);
        const uint64_t t0 = Timer::GetRealMs64();
        while (__atomic_load_n(&g_dma, __ATOMIC_SEQ_CST) && Timer::GetRealMs64() - t0 < 5000) __asm__ volatile("pause");
    }

    void on_notify(VirtioDev* d, int qid) {
        if (qid != 0) return;
        if (g_async && Hypervisor::Threads()) {
            const uint32_t n = pull(d);
            uint32_t depth; int head = -1;
            { QLock q; depth = g_fw - g_fr; if (depth) head = g_fifo[g_fr % QMAX]; }
            if (depth > st_deep) st_deep = depth;
            // a single small read has a guest thread waiting for it: the vcpu that asked does it itself
            // as soon as the locks are gone, which saves waking anybody. the rest goes to the workers
            const bool lone = depth == 1 && g_slot[head].c.n >= 2 && g_slot[head].c.write[g_slot[head].c.n > 2 ? 1 : 0] &&
                              VirtioChainLen(&g_slot[head].c, true) <= 65537;
            if (n && !lone) wake(depth);
            return;
        }
        VirtioChain c;
        int n = 0;
        while (VirtioPop(d, 0, &c)) { if (c.n >= 1) handle(d, &c); n++; }
        if (n) VirtioRaise(d, 0);
    }
}

bool VBlk::Init(uint64_t lba, uint64_t bytes, uint8_t irq, const char* id,
                const char* chunk_prefix8, const char* img83, uint64_t virt_bytes) {
    g_have = false;
    g_cow = false;
    g_flush_dev = false;
    if (!bytes) return false;
    g_lbasz = NVMe::GetLBASize();
    if (g_lbasz < 512) g_lbasz = 512;
    if (!g_bounce) g_bounce = (uint8_t*)PMM::AllocBytes(BOUNCE + 4096);
    if (!g_bounce) return false;
    g_base_lba = lba;
    bytes = bytes / g_lbasz * g_lbasz;   // whole device lbas only: the extent check in raw() counts them
    if (!bytes) return false;
    g_sectors = bytes / 512;
    g_oob = 0;
    g_img_sectors = g_sectors; g_nchunks = 0; g_chunks_present = 0; g_chunk_warned = false;
    // an ext4 that was grown into the chunked tail must never see a smaller disk (turning the
    // setting off, or deleting the chunk files, would make the guest refuse to mount): the disk
    // is at least as big as the filesystem says it is
    uint64_t fs_bytes = 0;                                // what the filesystem in it says
    if (chunk_prefix8 && img83) {
        uint32_t rn = (4096u + g_lbasz - 1) / g_lbasz;
        if (rn * g_lbasz <= BOUNCE && NVMe::Read(lba, rn, g_bounce)) {
            const uint8_t* sb = g_bounce + 1024;
            if (sb[56] == 0x53 && sb[57] == 0xEF) {
                uint64_t blocks = (uint64_t)sb[4] | ((uint64_t)sb[5] << 8) | ((uint64_t)sb[6] << 16) | ((uint64_t)sb[7] << 24);
                uint32_t incompat = sb[0x60] | (sb[0x61] << 8) | (sb[0x62] << 16) | ((uint32_t)sb[0x63] << 24);
                if (incompat & 0x80) blocks |= ((uint64_t)sb[0x150] | ((uint64_t)sb[0x151] << 8) | ((uint64_t)sb[0x152] << 16) | ((uint64_t)sb[0x153] << 24)) << 32;
                uint32_t bs = 1024u << (sb[24] & 15);
                uint64_t fsb = blocks * bs;
                fs_bytes = fsb;
                if (fsb > virt_bytes) virt_bytes = fsb;
            }
        }
    }
    if (chunk_prefix8 && img83 && virt_bytes > bytes + (64ull << 20)) {
        // chunked disk: 64 mb chunks, as many as the virtual size asks for
        g_chunk_bytes = 64u << 20;
        g_chunk_sec = g_chunk_bytes / 512;
        if (!g_chunk_lba) g_chunk_lba = (uint64_t*)PMM::AllocBytes(MAX_CHUNKS * sizeof(uint64_t));
        if (g_chunk_lba) {
            for (int i = 0; i < 8; i++) g_chunk_prefix[i] = chunk_prefix8[i];
            for (int i = 0; i < 11; i++) g_img83[i] = img83[i];
            uint64_t n = (virt_bytes - bytes + g_chunk_bytes - 1) / g_chunk_bytes;
            if (n > MAX_CHUNKS) n = MAX_CHUNKS;
            int f = -1;
            for (int t = 0; t < 10 && f < 0; t++) {
                if (t) Scheduler::SleepMs(500);              // somebody writes a large file to the partition
                f = DiskLog::GuestChunkScan(g_chunk_prefix, g_chunk_bytes, g_chunk_lba, (int)MAX_CHUNKS);
            }
            if (f < 0) {
                // a guest that starts now would read zeros where its files are and repair them away
                SerialLogger::Log("[vblk] the pieces of the guest disk could not be listed, the guest gets no disk\r\n");
                return false;
            }
            g_chunks_present = (uint32_t)f;
            // never promise more than the partition can hold (1 gb of it stays kurono's): a guest that
            // grew its filesystem into space that is not there got i/o errors. what the filesystem
            // already covers stays, see above
            uint64_t freeb = 0;
            if (DiskLog::RootSpace(&freeb, nullptr)) {
                const uint64_t spare = freeb > (1ull << 30) ? (freeb - (1ull << 30)) / g_chunk_bytes : 0;
                const uint64_t least = fs_bytes > bytes ? (fs_bytes - bytes + g_chunk_bytes - 1) / g_chunk_bytes : 0;
                uint64_t most = g_chunks_present + spare;
                if (most < least) most = least;
                if (n > most) n = most;
            }
            g_nchunks = (uint32_t)n;
            // a chunk past the configured size stays out of reach but is not touched
            g_sectors = g_img_sectors + (uint64_t)g_nchunks * g_chunk_sec;
        }
    }
    g_reads = g_writes = g_flushes = g_errors = 0;
    g_bytes_r = g_bytes_w = 0;
    for (int i = 0; i < 20; i++) g_id[i] = 0;
    for (int i = 0; id && id[i] && i < 20; i++) g_id[i] = id[i];
    g_dev = {};
    g_dev.name = "virtio-blk";
    g_dev.devtype = 2;
    g_dev.pci_class = 0x01; g_dev.pci_subclass = 0x00;
    g_dev.irq = irq;
    g_dev.nqueues = 1;
    g_dev.queue_max = 256;
    g_dev.features = (1ULL << 9) | (1ULL << 2) | (1ULL << 28);   // FLUSH, SEG_MAX, indirect descriptors
    g_dev.no_kls = true;
    g_dev.reset = on_reset;
    uint64_t cap = g_sectors;
    for (int i = 0; i < 8; i++) g_dev.devcfg[i] = (uint8_t)(cap >> (8 * i));
    g_dev.devcfg[12] = VIRTIO_CHAIN_MAX - 2;            // seg_max
    g_dev.devcfg_len = 24;
    g_dev.notify = on_notify;
    g_have = VirtioRegister(&g_dev);
    SerialLogger::Log("[vblk] guest disk ");
    SerialLogger::LogDec((int)(bytes >> 20));
    if (g_nchunks) { SerialLogger::Log(" MB image + "); SerialLogger::LogDec((int)g_nchunks); SerialLogger::Log(" chunks of 64 MB ("); SerialLogger::LogDec((int)g_chunks_present); SerialLogger::Log(" present), virtual "); SerialLogger::LogDec((int)(g_sectors >> 11)); }
    SerialLogger::Log(" MB at nvme lba "); SerialLogger::LogHex64(lba);
    SerialLogger::Log(g_have ? "\r\n" : " (register failed)\r\n");
    return g_have;
}

bool VBlk::InitCow(uint8_t irq, const char* id) {
    g_have = false;
    g_cow = false;
    if (!CowDisk::Active() || !CowDisk::Sectors()) return false;
    g_lbasz = NVMe::GetLBASize();
    if (g_lbasz < 512) g_lbasz = 512;
    g_base_lba = 0;
    g_sectors = CowDisk::Sectors();
    g_img_sectors = g_sectors; g_nchunks = 0; g_chunks_present = 0; g_chunk_warned = false;
    g_oob = 0;
    g_reads = g_writes = g_flushes = g_errors = 0;
    g_bytes_r = g_bytes_w = 0;
    for (int i = 0; i < 20; i++) g_id[i] = 0;
    for (int i = 0; id && id[i] && i < 20; i++) g_id[i] = id[i];
    g_cow = true;
    g_dev = {};
    g_dev.name = "virtio-blk";
    g_dev.devtype = 2;
    g_dev.pci_class = 0x01; g_dev.pci_subclass = 0x00;
    g_dev.irq = irq;
    g_dev.nqueues = 1;
    g_dev.queue_max = 256;
    g_dev.features = (1ULL << 9) | (1ULL << 2) | (1ULL << 28);   // FLUSH, SEG_MAX, indirect descriptors
    g_dev.no_kls = true;
    g_dev.reset = on_reset;
    uint64_t cap = g_sectors;
    for (int i = 0; i < 8; i++) g_dev.devcfg[i] = (uint8_t)(cap >> (8 * i));
    g_dev.devcfg[12] = VIRTIO_CHAIN_MAX - 2;
    g_dev.devcfg_len = 24;
    g_dev.notify = on_notify;
    g_have = VirtioRegister(&g_dev);
    SerialLogger::Log("[vblk] guest disk: the installed partition through the overlay, ");
    SerialLogger::LogDec((int)(g_sectors >> 11));
    SerialLogger::Log(g_have ? " MB\r\n" : " MB (register failed)\r\n");
    if (!g_have) g_cow = false;
    return g_have;
}
//
void VBlk::AsyncStart() {
    g_async = false;
    if (Hypervisor::HasFlag("kurono.vm.blkasync=0")) return;
    g_direct = !Hypervisor::HasFlag("kurono.vm.blkdirect=0");
    if (!g_slot) g_slot = (Slot*)PMM::AllocBytes(sizeof(Slot) * QMAX);
    bool ok = g_slot != nullptr;
    for (int i = 0; i <= WORKERS && ok; i++) if (!g_wbounce[i]) ok = (g_wbounce[i] = (uint8_t*)PMM::AllocBytes(BOUNCE + 4096)) != nullptr;
    if (!ok) { SerialLogger::Log("[vblk] no memory for parallel requests, one at a time\r\n"); return; }
    for (uint32_t i = 0; i < QMAX; i++) g_free[i] = (uint16_t)i;
    g_nfree = QMAX; g_fr = g_fw = 0; g_dma = 0; g_idle = 0; g_inl_busy = 0;
    last_front = repeats = 0;
    disk = {};
    st_inl = st_work = st_wake = st_deep = 0; st_lat = st_latmax = st_dev = 0;
    g_oldwake = Hypervisor::HasFlag("kurono.vm.blkwake=0");
    g_async = true;
}
bool VBlk::HasQueued() { return __atomic_load_n(&g_fw, __ATOMIC_SEQ_CST) != __atomic_load_n(&g_fr, __ATOMIC_SEQ_CST); }
void VBlk::Inline() {
    if (!g_async || !HasQueued()) return;
    if (__atomic_exchange_n(&g_inl_busy, 1u, __ATOMIC_ACQUIRE)) { wake(1); return; }   // the buffer is taken: a worker then
    const int s = take();
    if (s >= 0) { if (finish(s, g_wbounce[WORKERS], false)) st_inl++; else wake(1); }
    __atomic_store_n(&g_inl_busy, 0u, __ATOMIC_RELEASE);
}
bool VBlk::Work(uint32_t i) {
    if (!g_async || i >= (uint32_t)WORKERS) return false;
    // Park can return on its readiness recheck without a producer clearing this bit.
    __atomic_fetch_and(&g_idle, ~(1u << i), __ATOMIC_SEQ_CST);
    const uint64_t t0 = Timer::GetRealMs64();
    for (;;) {
        const int s = take();
        if (s < 0) {
            __atomic_fetch_or(&g_idle, 1u << i, __ATOMIC_SEQ_CST);
            if (!HasQueued()) return false;                  // whoever queues now sees the idle bit
            __atomic_fetch_and(&g_idle, ~(1u << i), __ATOMIC_SEQ_CST);
            continue;
        }
        if (!finish(s, g_wbounce[i], true)) return true;           // give the cpu away before the next look
        __atomic_add_fetch(&st_work, 1u, __ATOMIC_RELAXED);
        if (Timer::GetRealMs64() - t0 >= 5) return true;
    }
}
void VBlk::WakeQueued() { if (g_async && HasQueued()) wake(1); }   // found by polling the ring, not by a doorbell
// Three unchanged polls warrant a wake. A scheduled worker can still be on its way.
// Mark the slot under the queue lock and follow it through the used ring.
void VBlk::Nudge() {
    if (!g_async) return;
    if (!HasQueued() || !g_idle) { repeats = 0; return; }
    const uint64_t now = VMExitHandler::GuestClockNs();
    {
        QLock q;
        if (g_fr == g_fw || !g_idle || g_fr != last_front) {
            last_front = g_fr; repeats = 0; return;
        }
        if (++repeats < 3) return;
        repeats = 0;
        Slot& r = g_slot[g_fifo[g_fr % QMAX]];
        if (!r.delayed) {
            r.delayed = true;
            __atomic_add_fetch(&disk.delayed, 1u, __ATOMIC_RELAXED);
        }
        uint64_t us = now > r.t0 ? (now - r.t0) / 1000 : 0;
        if (us > disk.max_wait_us)
            __atomic_store_n(&disk.max_wait_us, us > 0xffffffffu ? 0xffffffffu : (uint32_t)us, __ATOMIC_RELAXED);
        __atomic_add_fetch(&disk.nudges, 1u, __ATOMIC_RELAXED);
    }
    wake(1);
}
void VBlk::AsyncStats() {
    if (!g_async) return;
    SerialLogger::Log("[vblk] reads="); SerialLogger::LogDec((int)g_reads); SerialLogger::Log(" ("); SerialLogger::LogDec((int)(g_bytes_r >> 20));
    SerialLogger::Log(" MB) writes="); SerialLogger::LogDec((int)g_writes); SerialLogger::Log(" ("); SerialLogger::LogDec((int)(g_bytes_w >> 20));
    SerialLogger::Log(" MB) flushes="); SerialLogger::LogDec((int)g_flushes); SerialLogger::Log(" by vcpu="); SerialLogger::LogDec((int)st_inl);
    SerialLogger::Log(" by worker="); SerialLogger::LogDec((int)st_work); SerialLogger::Log(" wakes="); SerialLogger::LogDec((int)st_wake);
    SerialLogger::Log(" deepest="); SerialLogger::LogDec((int)st_deep); SerialLogger::Log(" stranded="); SerialLogger::LogDec((int)disk.nudges); SerialLogger::Log(" avg_us="); SerialLogger::LogDec((int)(st_inl + st_work ? st_lat / (st_inl + st_work) : 0));
    SerialLogger::Log(" disk_us="); SerialLogger::LogDec((int)(st_inl + st_work ? st_dev / (st_inl + st_work) : 0));
    SerialLogger::Log(" max_us="); SerialLogger::LogDec((int)st_latmax);
    const VirtioQueue& vq = g_dev.q[0];              // what is on its way right now
    const uint8_t* av = vq.enable ? GuestMemoryManager::GuestPhysToHost(vq.avail + 2) : nullptr;
    const uint8_t* us = vq.enable ? GuestMemoryManager::GuestPhysToHost(vq.used + 2) : nullptr;
    const int ai = av ? *(const volatile uint16_t*)av : -1, ui = us ? *(const volatile uint16_t*)us : -1;
    SerialLogger::Log(" now: asked="); SerialLogger::LogDec(ai); SerialLogger::Log(" taken="); SerialLogger::LogDec((int)vq.last_avail);
    SerialLogger::Log(" answered="); SerialLogger::LogDec(ui); SerialLogger::Log(" waiting="); SerialLogger::LogDec((int)(g_fw - g_fr));
    SerialLogger::Log(" moving="); SerialLogger::LogDec((int)g_dma); SerialLogger::Log(" idle="); SerialLogger::LogHex(g_idle); SerialLogger::Log("\r\n");
}
VmTrace::DiskCounts VmTrace::DiskSnapshot() {
    if (!g_async || !Hypervisor::Threads()) return {};
    auto read = [](const uint32_t& n) { return __atomic_load_n(&n, __ATOMIC_RELAXED); };
    DiskCounts s = {};
    s.replied = read(disk.replied);
    s.queued = read(disk.queued);
    s.delayed_replied = read(disk.delayed_replied);
    s.delayed = read(disk.delayed);
    s.delayed_errors = read(disk.delayed_errors);
    s.nudges = read(disk.nudges);
    s.max_wait_us = read(disk.max_wait_us);
    return s;
}
uint32_t VmTrace::DiskPending() {
    if (!g_async || !Hypervisor::Threads()) return 0;
    const uint32_t front = __atomic_load_n(&g_fr, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_fw, __ATOMIC_RELAXED) - front + __atomic_load_n(&g_dma, __ATOMIC_RELAXED);
}

bool VBlk::IsCow() { return g_cow; }
void VBlk::SetDeviceFlush(bool on) { g_flush_dev = on; }
bool VBlk::HasBacking() { return g_have; }
void VBlk::ChunkStats(uint32_t* present, uint32_t* total) { if (present) *present = g_chunks_present; if (total) *total = g_nchunks; }
uint64_t VBlk::Sectors() { return g_sectors; }
uint64_t VBlk::BytesRead() { return g_bytes_r; }
uint64_t VBlk::BytesWritten() { return g_bytes_w; }
void VBlk::Stats(uint32_t* r, uint32_t* w, uint32_t* f, uint32_t* e) {
    if (r) *r = g_reads;
    if (w) *w = g_writes;
    if (f) *f = g_flushes;
    if (e) *e = g_errors;
}

// end of file.
