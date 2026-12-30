//  kurono os - the EFI files' copy-on-write disk (see efi_disk.h)
#include "efi_disk.h"
#include "../drivers/nvme.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"

namespace {
    const uint32_t BLK = 65536;                // overlay block (a FAT cluster size or more)
    const uint32_t CHUNK = 1u << 20;           // one 1 MiB root file per chunk
    const uint32_t SPC = CHUNK / BLK;          // slots per chunk (16)
    const uint32_t MAX_CH = 1000;              // 000 .. 999
    const uint32_t MAP_OFF = 4096;             // map starts after the 4 KiB header in chunk 0
    const uint32_t MAX_BLOCKS = (CHUNK - MAP_OFF) / 4;
    const char MAGIC[8] = { 'K','E','F','I','D','K','0','2' };
    struct Hdr {
        char magic[8];
        uint32_t ver, bs, lbasz, next_slot, nblocks;
        uint64_t base_lbas;
        uint64_t base_sum;   // boot sector and fats of the real one when this copy began
    };
    bool     g_open = false;
    uint64_t g_base_sum = 0;
    uint64_t g_base_lba = 0, g_base_lbas = 0, g_base_bytes = 0;
    uint32_t g_lbasz = 512, g_nblocks = 0, g_next_slot = 0, g_max_slots = 0;
    char     g_prefix[8];
    uint32_t* g_map = nullptr;
    bool     g_map_dirty = false, g_hdr_dirty = false;
    uint64_t g_chunk_lba[MAX_CH];              // 0 = not made yet (only data chunks 1..999)
    uint8_t* g_bounce = nullptr;

    void put(char* m, int cap, const char* s) {
        if (!m || cap <= 0) return;
        int i = 0; while (s && s[i] && i < cap - 1) { m[i] = s[i]; i++; } m[i] = 0;
    }
    void chunk_name(const char* prefix8, uint32_t idx, char* out11) {
        for (int i = 0; i < 8; i++) out11[i] = prefix8[i];
        out11[8] = (char)('0' + idx / 100); out11[9] = (char)('0' + (idx / 10) % 10); out11[10] = (char)('0' + idx % 10);
        out11[11] = 0;
    }
    bool raw_read(uint64_t rel, uint32_t len, uint8_t* dst) {
        if (rel > g_base_bytes || (uint64_t)len > g_base_bytes - rel) return false;
        uint32_t lz = g_lbasz;
        uint8_t* d = dst;
        while (len) {
            uint64_t l = g_base_lba + rel / lz;
            uint32_t skip = (uint32_t)(rel % lz);
            uint32_t want = len > BLK ? BLK : len;
            if (!g_bounce) g_bounce = (uint8_t*)PMM::AllocBytes(BLK);
            if (!g_bounce) return false;
            uint32_t nl = (uint32_t)((skip + (uint64_t)want + lz - 1) / lz);
            bool ok = false;
            for (int t = 0; t < 3 && !ok; t++) ok = NVMe::Read(l, nl, g_bounce);
            if (!ok) return false;
            memcpy(d, g_bounce + skip, want);
            d += want; rel += want; len -= want;
        }
        return true;
    }
    // the blocks not written here are read from the real partition. When windows or a loader
    // update moves its files, they stop matching this copy's FAT tables, so the copy starts over.
    bool base_sum(uint64_t* out) {
        uint8_t* b = (uint8_t*)PMM::AllocBytes(BLK);
        if (!b) return false;
        bool ok = raw_read(0, 4096, b);
        uint64_t end = 4096;
        if (ok && b[510] == 0x55 && b[511] == 0xAA) {
            uint32_t bps = b[11] | (b[12] << 8), rsv = b[14] | (b[15] << 8), nf = b[16], root = b[17] | (b[18] << 8);
            uint32_t fsz = b[22] | (b[23] << 8);
            if (!fsz) fsz = b[36] | (b[37] << 8) | (b[38] << 16) | ((uint32_t)b[39] << 24);
            if (bps >= 512 && bps <= 4096 && nf && nf <= 4) end = ((uint64_t)rsv + (uint64_t)nf * fsz) * bps + (uint64_t)root * 32;
        }
        if (end > (64u << 20)) end = 64u << 20;
        if (end > g_base_bytes) end = g_base_bytes;
        uint64_t h = 1469598103934665603ull;
        for (uint64_t o = 0; ok && o < end; o += BLK) {
            uint32_t n = end - o > BLK ? BLK : (uint32_t)(end - o);
            ok = raw_read(o, n, b);
            for (uint32_t i = 0; ok && i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
        }
        PMM::FreeBytes(b, BLK);
        *out = h;
        return ok;
    }
    bool read_file(const char* name, uint64_t off, void* data, uint32_t len) {
        uint8_t* p = (uint8_t*)data;
        while (len) {
            uint32_t n = len > BLK ? BLK : len;
            if (DiskLog::ReadRootFileAt(name, off, p, n) != (int64_t)n) return false;
            p += n; off += n; len -= n;
        }
        return true;
    }
    bool write_file(const char* name, uint64_t off, const void* data, uint32_t len) {
        const uint8_t* p = (const uint8_t*)data;
        while (len) {
            uint32_t n = len > BLK ? BLK : len;
            if (DiskLog::WriteRootFileAt(name, off, p, n) != 0) return false;
            p += n; off += n; len -= n;
        }
        return true;
    }
    void build_hdr(uint8_t* h) {
        memset(h, 0, 4096);
        Hdr x; memset(&x, 0, sizeof(x));
        memcpy(x.magic, MAGIC, 8);
        x.ver = 1; x.bs = BLK; x.lbasz = g_lbasz; x.next_slot = g_next_slot; x.nblocks = g_nblocks;
        x.base_lbas = g_base_lbas; x.base_sum = g_base_sum;
        memcpy(h, &x, sizeof(x));
    }
    bool write_hdr() {
        uint8_t hb[4096]; build_hdr(hb);
        char c0[12]; chunk_name(g_prefix, 0, c0);
        if (!write_file(c0, 0, hb, 4096)) return false;
        g_hdr_dirty = false;
        return true;
    }
    bool write_map() {
        char c0[12]; chunk_name(g_prefix, 0, c0);
        uint32_t bytes = g_nblocks * 4;
        if (!write_file(c0, MAP_OFF, g_map, bytes)) return false;
        g_map_dirty = false;
        return true;
    }
    bool ensure_chunk(uint32_t idx) {
        if (idx >= MAX_CH) return false;
        if (g_chunk_lba[idx]) return true;
        char nm[12]; chunk_name(g_prefix, idx, nm);
        uint64_t lba = 0;
        int rc = DiskLog::CreateGuestChunk(nm, CHUNK, &lba);
        if (rc != 0) {
            SerialLogger::Log("[efi] cannot grow the EFI overlay: chunk "); SerialLogger::LogDec((int)idx);
            SerialLogger::Log(" rc="); SerialLogger::LogDec(rc);
            SerialLogger::Log(rc == 6 ? " (KURONO is full or too fragmented)\r\n" : "\r\n");
            return false;
        }
        g_chunk_lba[idx] = lba;
        return true;
    }
    bool slot_read(uint32_t slot, uint32_t off, void* dst, uint32_t len) {
        uint32_t ci = 1 + slot / SPC, si = slot % SPC;
        if (!ensure_chunk(ci)) return false;
        char nm[12]; chunk_name(g_prefix, ci, nm);
        return read_file(nm, (uint64_t)si * BLK + off, dst, len);
    }
    bool slot_write(uint32_t slot, uint32_t off, const void* src, uint32_t len) {
        uint32_t ci = 1 + slot / SPC, si = slot % SPC;
        if (!ensure_chunk(ci)) return false;
        char nm[12]; chunk_name(g_prefix, ci, nm);
        return write_file(nm, (uint64_t)si * BLK + off, src, len);
    }
    void free_all() {
        if (g_map) { KernelHeap::Free(g_map); g_map = nullptr; }
        g_open = false;
    }
}

int EfiDisk::Open(uint64_t base_lba, uint64_t base_lbas, const char* base8, char* msg, int cap) {
    Close();
    if (!base8 || !base_lbas) { put(msg, cap, "no real EFI partition"); return OPEN_BAD; }
    g_lbasz = NVMe::GetLBASize();
    if (g_lbasz < 512 || g_lbasz > 4096) { put(msg, cap, "unsupported disk sector size"); return OPEN_BAD; }
    g_base_lba = base_lba; g_base_lbas = base_lbas;
    g_base_bytes = base_lbas * g_lbasz;
    g_nblocks = (uint32_t)((g_base_bytes + BLK - 1) / BLK);
    if (g_nblocks > MAX_BLOCKS) { put(msg, cap, "the EFI partition is too big for the overlay map"); return OPEN_BAD; }
    g_max_slots = (MAX_CH - 1) * SPC;
    for (int i = 0; i < 8; i++) g_prefix[i] = base8[i];
    g_chunk_lba[0] = 0;
    // existing chunks (chunk 0 is the map; others are data)
    for (uint32_t i = 0; i < MAX_CH; i++) g_chunk_lba[i] = 0;
    int found = DiskLog::GuestChunkScan(g_prefix, CHUNK, g_chunk_lba, (int)MAX_CH);
    if (found < 0) found = 0;
    char c0[12]; chunk_name(g_prefix, 0, c0);
    bool fresh = true;
    if (!base_sum(&g_base_sum)) { put(msg, cap, "the real EFI partition could not be read"); return OPEN_IO; }
    if (g_chunk_lba[0]) {
        uint8_t hb[4096];
        if (read_file(c0, 0, hb, 4096)) {
            Hdr x; memcpy(&x, hb, sizeof(x));
            if (memcmp(x.magic, MAGIC, 8) == 0 && x.ver == 1 && x.bs == BLK && x.lbasz == g_lbasz &&
                x.base_lbas == g_base_lbas && x.nblocks == g_nblocks && x.next_slot <= g_max_slots) {
                if (x.base_sum == g_base_sum) { fresh = false; g_next_slot = x.next_slot; }
                else SerialLogger::Log("[efi] the real EFI partition changed since: its copy in Kurono begins anew\r\n");
            }
        }
    }
    if (!g_chunk_lba[0]) {
        int rc = DiskLog::CreateGuestChunk(c0, CHUNK, &g_chunk_lba[0]);
        if (rc != 0) { put(msg, cap, rc == 6 ? "the KURONO partition has no room for the EFI overlay" : "the EFI overlay could not be made"); return rc == 6 ? OPEN_FULL : OPEN_IO; }
        fresh = true;
    }
    g_map = (uint32_t*)KernelHeap::Alloc((size_t)g_nblocks * 4);
    if (!g_map) { put(msg, cap, "no memory for the EFI overlay map"); return OPEN_IO; }
    memset(g_map, 0, (size_t)g_nblocks * 4);
    if (fresh) {
        g_next_slot = 0;
        if (!write_hdr() || !write_map()) { free_all(); put(msg, cap, "the EFI overlay map could not be written"); return OPEN_IO; }
    } else {
        if (!read_file(c0, MAP_OFF, g_map, (uint32_t)g_nblocks * 4)) { free_all(); put(msg, cap, "the EFI overlay map could not be read"); return OPEN_IO; }
        for (uint32_t i = 0; i < g_nblocks; i++) {
            if (g_map[i] && (g_map[i] - 1 >= g_max_slots || !g_chunk_lba[1 + (g_map[i] - 1) / SPC])) {
                free_all(); put(msg, cap, "the EFI overlay map points at a missing chunk"); return OPEN_BAD;
            }
            if (g_map[i] > g_next_slot) g_next_slot = g_map[i];
        }
    }
    g_open = true;
    SerialLogger::Log("[efi] EFI files: a disk of their own, kept in "); { char pn[9]; for (int i = 0; i < 8; i++) pn[i] = g_prefix[i]; pn[8] = 0; SerialLogger::Log(pn); }
    SerialLogger::Log(" files on KURONO; the real EFI partition is read only\r\n");
    if (msg && cap) put(msg, cap, fresh ? "new EFI overlay" : "EFI overlay opened");
    return OPEN_OK;
}

bool EfiDisk::Active() { return g_open; }
uint64_t EfiDisk::Sectors() { return g_open ? g_base_bytes / 512 : 0; }

bool EfiDisk::Rw(bool wr, uint64_t sec, uint32_t n, uint8_t* buf) {
    if (!g_open) return false;
    uint64_t off = sec * 512, len = (uint64_t)n * 512;
    if (off + len > g_base_bytes || off + len < off) return false;
    uint8_t* tmp = nullptr;
    while (len) {
        uint64_t blk = off / BLK;
        uint32_t in = (uint32_t)(off % BLK);
        uint32_t piece = BLK - in; if (piece > len) piece = (uint32_t)len;
        if (!wr) {
            if (g_map[blk]) {
                if (!slot_read(g_map[blk] - 1, in, buf, piece)) return false;
            } else if (!raw_read(off, piece, buf)) return false;
        } else {
            if (!g_map[blk]) {
                if (g_next_slot >= g_max_slots) return false;
                uint32_t slot = g_next_slot;
                if (!tmp) tmp = (uint8_t*)KernelHeap::Alloc(BLK);
                if (!tmp) return false;
                memset(tmp, 0, BLK);
                uint64_t boff = blk * BLK;
                uint32_t bl = (boff + BLK > g_base_bytes) ? (uint32_t)(g_base_bytes - boff) : BLK;
                if (bl && !raw_read(boff, bl, tmp)) return false;
                memcpy(tmp + in, buf, piece);
                if (!slot_write(slot, 0, tmp, BLK)) return false;
                g_map[blk] = slot + 1;
                g_next_slot++;
                g_map_dirty = true; g_hdr_dirty = true;
            } else {
                if (!slot_write(g_map[blk] - 1, in, buf, piece)) return false;
            }
        }
        off += piece; len -= piece; buf += piece;
    }
    if (tmp) KernelHeap::Free(tmp);
    return true;
}

bool EfiDisk::Flush() {
    if (!g_open) return false;
    if (g_hdr_dirty && !write_hdr()) return false;
    if (g_map_dirty && !write_map()) return false;
    return NVMe::Flush();
}

void EfiDisk::Close() {
    if (!g_open) return;
    Flush();
    free_all();
}

bool EfiDisk::Probe(const char* base8, uint64_t* bytes) {
    if (bytes) *bytes = 0;
    if (!base8) return false;
    char nm[12]; chunk_name(base8, 0, nm);
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(nm, &sz) != 0) return false;
    if (bytes) {
        uint8_t hb[4096];
        if (read_file(nm, 0, hb, 4096)) {
            Hdr x; memcpy(&x, hb, sizeof(x));
            if (memcmp(x.magic, MAGIC, 8) == 0 && x.bs == BLK) *bytes = (uint64_t)x.next_slot * BLK;
        }
    }
    return true;
}

int EfiDisk::Discard(const char* base8) {
    if (!base8) return 1;
    if (g_open && memcmp(base8, g_prefix, 8) == 0) return 9;
    int bad = 0;
    for (uint32_t i = 0; i < MAX_CH; i++) {
        char nm[12]; chunk_name(base8, i, nm);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(nm, &sz) != 0) continue;
        if (DiskLog::RemoveRootFile(nm) != 0) bad++;
    }
    return bad ? 4 : 0;
}

// end of file.
