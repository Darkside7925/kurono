//  kurono os - copy-on-write guest disk (see cow_disk.h)
#include "cow_disk.h"
#include "../drivers/nvme.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"
#include "../kernel/types.h"

namespace {
    const uint32_t CHUNK = 64u << 20;          // one data chunk file
    const uint32_t MAX_CHUNKS = 1000;          // .000 .. .999
    const uint32_t HDR = 4096;                 // header bytes in front of the map
    const uint32_t PAGE_ENT = 1024;            // map entries per 4 KiB map page
    const uint64_t MAX_BLOCKS = 8u << 20;      // map <= 32 MiB
    const uint32_t BOUNCE = 256 * 1024;
    const char MAGIC[8] = { 'K','C','O','W','M','A','P','1' };

    bool     g_open = false;
    uint64_t g_base_lba = 0, g_base_lbas = 0;  // the real partition: read only
    uint32_t g_lbasz = 512;
    uint32_t g_bs = 65536;                     // block bytes
    uint64_t g_nblocks = 0;
    uint32_t g_spc = 0;                        // slots per chunk
    uint64_t g_slots_used = 0;                 // next free slot
    uint64_t g_map_lba = 0, g_map_bytes = 0;   // the .MAP extent
    uint64_t g_kuro_lo = 0, g_kuro_end = 0;    // KURONO: every overlay write must be inside it
    char     g_prefix[8];
    uint8_t  g_guid[16], g_fp[CowDisk::FP_LEN];
    uint64_t* g_chunk_lba = nullptr;           // MAX_CHUNKS entries, 0 = not made yet
    uint32_t** g_dir = nullptr;                // map pages, nullptr = all zero
    uint8_t* g_dirty = nullptr;                // one bit per map page
    uint64_t g_npages = 0;
    bool     g_hdr_dirty = false;
    uint8_t* g_bounce = nullptr;               // device i/o (BOUNCE)
    uint8_t* g_blk = nullptr;                  // one block, for copy-up
    uint32_t g_blk_cap = 0;
    CowDisk::Stats g_st;
    bool     g_full_warned = false;
    uint64_t g_sessions = 0, g_total_written = 0;

    inline uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
    inline uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
    inline void wr32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
    inline void wr64(uint8_t* p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

    uint32_t crc32(const uint8_t* p, uint32_t n) {
        uint32_t c = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < n; i++) {
            c ^= p[i];
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
        }
        return ~c;
    }

    void put(char* msg, int cap, const char* s) {
        if (!msg || cap <= 0) return;
        int i = 0; while (s[i] && i < cap - 1) { msg[i] = s[i]; i++; } msg[i] = 0;
    }
    void name_of(char* n83, const char* prefix8, int idx) {   // idx -1 = MAP
        for (int i = 0; i < 8; i++) n83[i] = prefix8[i];
        if (idx < 0) { n83[8] = 'M'; n83[9] = 'A'; n83[10] = 'P'; }
        else { n83[8] = (char)('0' + idx / 100); n83[9] = (char)('0' + (idx / 10) % 10); n83[10] = (char)('0' + idx % 10); }
    }

    bool overlaps_base(uint64_t lba, uint64_t n) { return lba < g_base_lba + g_base_lbas && g_base_lba < lba + n; }

    // one device read of [byte_off, byte_off+len) of the extent at device lba `base`,
    // `lbas` long, through the bounce buffer (any alignment). reads only.
    bool dev_read(uint64_t base, uint64_t lbas, uint64_t byte_off, uint32_t len, uint8_t* dst) {
        uint64_t lba0 = base + byte_off / g_lbasz;
        uint32_t skip = (uint32_t)(byte_off % g_lbasz);
        uint32_t nl = (uint32_t)((skip + (uint64_t)len + g_lbasz - 1) / g_lbasz);
        if (!len || (uint64_t)nl * g_lbasz > BOUNCE) return false;
        if (lba0 < base || lba0 + nl > base + lbas) return false;
        bool ok = false;
        for (int t = 0; t < 3 && !ok; t++) ok = NVMe::Read(lba0, nl, g_bounce);
        if (!ok) return false;
        memcpy(dst, g_bounce + skip, len);
        return true;
    }
    // a write into the overlay's own files: inside KURONO, never touching the base,
    // under guard window 4 for exactly the lbas written. read-modify-write for a
    // partial lba.
    bool ovl_write(uint64_t base, uint64_t lbas, uint64_t byte_off, uint32_t len, const uint8_t* src) {
        uint64_t lba0 = base + byte_off / g_lbasz;
        uint32_t skip = (uint32_t)(byte_off % g_lbasz);
        uint32_t nl = (uint32_t)((skip + (uint64_t)len + g_lbasz - 1) / g_lbasz);
        if (!len || (uint64_t)nl * g_lbasz > BOUNCE) return false;
        if (lba0 < base || lba0 + nl > base + lbas) return false;
        if (lba0 < g_kuro_lo || lba0 + nl > g_kuro_end || overlaps_base(lba0, nl)) {
            SerialLogger::Log("[cowdisk] REFUSED an overlay write outside KURONO or onto the real partition\r\n");
            return false;
        }
        if (skip || (len % g_lbasz)) {
            if (!NVMe::Read(lba0, nl, g_bounce)) return false;
        }
        memcpy(g_bounce + skip, src, len);
        bool ok = false;
        NVMe::SetWriteWindow4(lba0, lba0 + nl);
        for (int t = 0; t < 3 && !ok; t++) ok = NVMe::Write(lba0, nl, g_bounce);
        NVMe::SetWriteWindow4(0, 0);
        return ok;
    }

    uint32_t map_get(uint64_t blk) {
        uint32_t* pg = g_dir[blk / PAGE_ENT];
        return pg ? pg[blk % PAGE_ENT] : 0;
    }
    bool map_set(uint64_t blk, uint32_t v) {
        uint64_t pi = blk / PAGE_ENT;
        if (!g_dir[pi]) {
            g_dir[pi] = (uint32_t*)KernelHeap::Alloc(4096);
            if (!g_dir[pi]) return false;
            memset(g_dir[pi], 0, 4096);
        }
        g_dir[pi][blk % PAGE_ENT] = v;
        g_dirty[pi / 8] |= (uint8_t)(1u << (pi % 8));
        return true;
    }

    // the chunk holding slot s, made on first use
    uint64_t chunk_for(uint64_t slot) {
        uint32_t c = (uint32_t)(slot / g_spc);
        if (c >= MAX_CHUNKS) return 0;
        if (g_chunk_lba[c]) return g_chunk_lba[c];
        char nm[11]; name_of(nm, g_prefix, (int)c);
        uint64_t lba = 0;
        int rc = DiskLog::CreateGuestChunk(nm, CHUNK, &lba);
        if (rc == 7) {   // there but unknown: an old leaked chunk, look again
            // into a scratch table: a failed scan must not wipe the chunks in use
            uint64_t* t = (uint64_t*)KernelHeap::Alloc(MAX_CHUNKS * sizeof(uint64_t));
            if (!t) return 0;
            int f = DiskLog::GuestChunkScan(g_prefix, CHUNK, t, (int)MAX_CHUNKS);
            uint64_t l = (f > 0) ? t[c] : 0;
            KernelHeap::Free(t);
            if (!l || l < g_kuro_lo || l + CHUNK / g_lbasz > g_kuro_end || overlaps_base(l, CHUNK / g_lbasz)) return 0;
            g_chunk_lba[c] = l;
            return l;
        }
        if (rc != 0) {
            g_st.full = true;
            if (!g_full_warned) {
                g_full_warned = true;
                SerialLogger::Log("[cowdisk] the overlay cannot grow: chunk "); SerialLogger::LogDec((int)c);
                SerialLogger::Log(" rc="); SerialLogger::LogDec(rc);
                SerialLogger::Log(rc == 6 ? " (the KURONO partition is full). guest writes fail from here\r\n" : "\r\n");
            }
            return 0;
        }
        if (lba < g_kuro_lo || lba + CHUNK / g_lbasz > g_kuro_end || overlaps_base(lba, CHUNK / g_lbasz)) return 0;
        g_chunk_lba[c] = lba;
        g_st.chunks++;
        return lba;
    }
    inline uint64_t slot_off(uint64_t slot) { return (slot % g_spc) * (uint64_t)g_bs; }

    void build_header(uint8_t* h) {
        memset(h, 0, HDR);
        memcpy(h, MAGIC, 8);
        wr32(h + 8, 1);
        wr32(h + 12, g_bs);
        wr64(h + 16, g_nblocks);
        wr64(h + 24, g_base_lbas);
        wr32(h + 32, g_lbasz);
        wr32(h + 36, g_spc);
        wr64(h + 40, g_slots_used);
        memcpy(h + 48, g_guid, 16);
        memcpy(h + 64, g_fp, CowDisk::FP_LEN);
        wr64(h + 128, g_sessions);
        wr64(h + 136, g_total_written);
        wr32(h + HDR - 4, crc32(h, HDR - 4));
    }

    void free_all() {
        if (g_dir) {
            for (uint64_t i = 0; i < g_npages; i++) if (g_dir[i]) KernelHeap::Free(g_dir[i]);
            KernelHeap::Free(g_dir); g_dir = nullptr;
        }
        if (g_dirty) { KernelHeap::Free(g_dirty); g_dirty = nullptr; }
        g_npages = 0;
        g_open = false;
    }

    bool write_map_pages() {
        // contiguous dirty pages go out together, up to the bounce size
        uint64_t i = 0;
        while (i < g_npages) {
            if (!(g_dirty[i / 8] & (1u << (i % 8)))) { i++; continue; }
            uint64_t j = i;
            while (j < g_npages && (g_dirty[j / 8] & (1u << (j % 8))) && (j - i + 1) * 4096 <= BOUNCE - 4096) j++;
            uint32_t len = (uint32_t)((j - i) * 4096);
            static uint8_t* stage = nullptr;
            if (!stage) stage = (uint8_t*)PMM::AllocBytes(BOUNCE);
            if (!stage) return false;
            for (uint64_t k = i; k < j; k++) {
                if (g_dir[k]) memcpy(stage + (k - i) * 4096, g_dir[k], 4096);
                else memset(stage + (k - i) * 4096, 0, 4096);
            }
            if (!ovl_write(g_map_lba, g_map_bytes / g_lbasz, HDR + i * 4096, len, stage)) return false;
            for (uint64_t k = i; k < j; k++) g_dirty[k / 8] &= (uint8_t)~(1u << (k % 8));
            i = j;
        }
        return true;
    }
}

int CowDisk::Open(uint64_t base_lba, uint64_t base_lbas, const char* prefix8,
                  const uint8_t* guid, const uint8_t* fp, char* msg, int cap) {
    Close();
    memset(&g_st, 0, sizeof(g_st));
    g_full_warned = false;
    if (!prefix8 || !guid || !fp || !base_lbas) { put(msg, cap, "bad arguments"); return OPEN_BAD; }
    g_lbasz = NVMe::GetLBASize();
    if (g_lbasz < 512 || g_lbasz > 4096) { put(msg, cap, "unsupported disk sector size"); return OPEN_BAD; }
    if (!DiskLog::PartitionRange(&g_kuro_lo, &g_kuro_end) || g_kuro_end <= g_kuro_lo) { put(msg, cap, "the KURONO partition is not open"); return OPEN_NOPART; }
    if (base_lba < g_kuro_end && g_kuro_lo < base_lba + base_lbas) { put(msg, cap, "the partition overlaps KURONO"); return OPEN_BAD; }
    g_base_lba = base_lba; g_base_lbas = base_lbas;
    for (int i = 0; i < 8; i++) g_prefix[i] = prefix8[i];
    memcpy(g_guid, guid, 16);
    memcpy(g_fp, fp, FP_LEN);
    uint64_t bytes = base_lbas * g_lbasz;
    g_bs = 65536;
    while ((bytes + g_bs - 1) / g_bs > MAX_BLOCKS) g_bs <<= 1;
    g_nblocks = (bytes + g_bs - 1) / g_bs;
    g_spc = CHUNK / g_bs;
    g_npages = (g_nblocks + PAGE_ENT - 1) / PAGE_ENT;
    if (!g_bounce) g_bounce = (uint8_t*)PMM::AllocBytes(BOUNCE);
    if (g_blk_cap < g_bs) {
        if (g_blk) PMM::FreeBytes(g_blk, g_blk_cap);
        g_blk = (uint8_t*)PMM::AllocBytes(g_bs);
        g_blk_cap = g_blk ? g_bs : 0;
    }
    if (!g_chunk_lba) g_chunk_lba = (uint64_t*)KernelHeap::Alloc(MAX_CHUNKS * sizeof(uint64_t));
    g_dir = (uint32_t**)KernelHeap::Alloc(g_npages * sizeof(uint32_t*));
    g_dirty = (uint8_t*)KernelHeap::Alloc((size_t)(g_npages + 7) / 8);
    if (!g_bounce || !g_blk || !g_chunk_lba || !g_dir || !g_dirty) { free_all(); put(msg, cap, "no memory for the overlay map"); return OPEN_IO; }
    memset(g_dir, 0, g_npages * sizeof(uint32_t*));
    memset(g_dirty, 0, (size_t)(g_npages + 7) / 8);
    for (uint32_t i = 0; i < MAX_CHUNKS; i++) g_chunk_lba[i] = 0;

    char mapn[11]; name_of(mapn, g_prefix, -1);
    uint64_t want_map = HDR + g_npages * 4096;
    want_map = (want_map + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1);
    uint64_t mlba = 0, mbytes = 0; uint32_t msize = 0;
    int rc = DiskLog::RootFileExtent(mapn, &mlba, &mbytes, &msize);
    bool fresh = false;
    if (rc == 2) {
        uint64_t l = 0;
        int c = DiskLog::CreateGuestChunk(mapn, (uint32_t)want_map, &l);
        if (c != 0) { free_all(); put(msg, cap, c == 6 ? "the KURONO partition has no room for the overlay map" : "the overlay map could not be made"); return c == 6 ? OPEN_FULL : OPEN_IO; }
        rc = DiskLog::RootFileExtent(mapn, &mlba, &mbytes, &msize);
        fresh = true;
    }
    if (rc != 0) { free_all(); put(msg, cap, rc == 5 ? "the overlay map file is fragmented" : "the overlay map could not be read"); return rc == 5 ? OPEN_BAD : OPEN_IO; }
    if (mbytes < want_map || msize < want_map || mlba < g_kuro_lo || mlba + mbytes / g_lbasz > g_kuro_end || overlaps_base(mlba, mbytes / g_lbasz)) {
        free_all(); put(msg, cap, "the overlay map file has the wrong size or place"); return OPEN_BAD;
    }
    g_map_lba = mlba; g_map_bytes = mbytes;
    int f = DiskLog::GuestChunkScan(g_prefix, CHUNK, g_chunk_lba, (int)MAX_CHUNKS);
    if (f < 0) { free_all(); put(msg, cap, "the overlay chunks could not be listed"); return OPEN_IO; }
    for (uint32_t i = 0; i < MAX_CHUNKS; i++) {
        uint64_t l = g_chunk_lba[i];
        if (l && (l < g_kuro_lo || l + CHUNK / g_lbasz > g_kuro_end || overlaps_base(l, CHUNK / g_lbasz))) { free_all(); put(msg, cap, "an overlay chunk lies outside KURONO"); return OPEN_BAD; }
    }
    g_st.chunks = (uint64_t)f;
    g_slots_used = 0; g_sessions = 0; g_total_written = 0;

    uint8_t* h = g_bounce;
    if (!dev_read(g_map_lba, g_map_bytes / g_lbasz, 0, HDR, h)) { free_all(); put(msg, cap, "the overlay header could not be read"); return OPEN_IO; }
    bool zero = true;
    for (uint32_t i = 0; i < HDR && zero; i++) if (h[i]) zero = false;
    if (zero) {
        fresh = true;   // made, never written: a new overlay
    } else {
        if (memcmp(h, MAGIC, 8) != 0 || rd32(h + 8) != 1 || crc32(h, HDR - 4) != rd32(h + HDR - 4)) { free_all(); put(msg, cap, "the overlay header is damaged"); return OPEN_BAD; }
        if (rd32(h + 12) != g_bs || rd64(h + 16) != g_nblocks || rd64(h + 24) != g_base_lbas || rd32(h + 32) != g_lbasz || rd32(h + 36) != g_spc) {
            free_all(); put(msg, cap, "the overlay was made for a partition of another size"); return OPEN_STALE;
        }
        if (memcmp(h + 48, g_guid, 16) != 0) { free_all(); put(msg, cap, "the overlay belongs to another partition"); return OPEN_STALE; }
        if (memcmp(h + 64, g_fp, FP_LEN) != 0) {
            free_all(); put(msg, cap, "the installed system was started or changed outside Kurono since Kurono's last session"); return OPEN_STALE;
        }
        g_slots_used = rd64(h + 40);
        g_sessions = rd64(h + 128);
        g_total_written = rd64(h + 136);
        // the map, page by page: only pages with an entry stay in memory
        uint64_t max_slot = 0;
        bool bad = false;
        for (uint64_t pg = 0; pg < g_npages && !bad; ) {
            uint32_t n = (uint32_t)((g_npages - pg) * 4096 > BOUNCE ? BOUNCE : (g_npages - pg) * 4096);
            if (!dev_read(g_map_lba, g_map_bytes / g_lbasz, HDR + pg * 4096, n, g_bounce)) { free_all(); put(msg, cap, "the overlay map could not be read"); return OPEN_IO; }
            for (uint32_t k = 0; k < n / 4096; k++) {
                const uint32_t* src = (const uint32_t*)(g_bounce + k * 4096);
                bool any = false;
                for (uint32_t e = 0; e < PAGE_ENT; e++) {
                    uint32_t v = src[e];
                    if (!v) continue;
                    any = true;
                    uint64_t blk = (pg + k) * PAGE_ENT + e;
                    uint64_t s = v - 1;
                    if (blk >= g_nblocks || s / g_spc >= MAX_CHUNKS || !g_chunk_lba[s / g_spc]) { bad = true; break; }
                    if (s + 1 > max_slot) max_slot = s + 1;
                }
                if (bad) break;
                if (any) {
                    uint32_t* p = (uint32_t*)KernelHeap::Alloc(4096);
                    if (!p) { free_all(); put(msg, cap, "no memory for the overlay map"); return OPEN_IO; }
                    memcpy(p, src, 4096);
                    g_dir[pg + k] = p;
                }
            }
            pg += n / 4096;
        }
        if (bad) { free_all(); put(msg, cap, "the overlay map points at a missing chunk"); return OPEN_BAD; }
        if (max_slot > g_slots_used) g_slots_used = max_slot;   // a crash between header and map
    }
    g_sessions++;
    g_open = true;
    g_hdr_dirty = true;
    g_st.slots_used = g_slots_used;
    g_st.block_bytes = g_bs;
    SerialLogger::Log("[cowdisk] overlay "); SerialLogger::Log(fresh ? "created" : "opened");
    SerialLogger::Log(": "); SerialLogger::LogDec((int)(g_slots_used * g_bs >> 20));
    SerialLogger::Log(" MB in "); SerialLogger::LogDec((int)g_st.chunks);
    SerialLogger::Log(" chunks, block "); SerialLogger::LogDec((int)(g_bs >> 10));
    SerialLogger::Log(" KB, partition "); SerialLogger::LogDec((int)(bytes >> 20));
    SerialLogger::Log(" MB at lba "); SerialLogger::LogHex64(g_base_lba);
    SerialLogger::Log(" (never written), session "); SerialLogger::LogDec((int)g_sessions);
    SerialLogger::Log("\r\n");
    if (!Flush()) { Close(); put(msg, cap, "the overlay header could not be written"); return OPEN_IO; }
    put(msg, cap, fresh ? "new overlay" : "overlay opened");
    return OPEN_OK;
}

bool CowDisk::Active() { return g_open; }
uint64_t CowDisk::Sectors() { return g_open ? g_base_lbas * g_lbasz / 512 : 0; }

bool CowDisk::Rw(bool wr, uint64_t sec, uint32_t n, uint8_t* buf) {
    if (!g_open) return false;
    uint64_t total = g_base_lbas * g_lbasz;
    uint64_t off = sec * 512, len = (uint64_t)n * 512;
    if (off / 512 != sec || off + len > total || off + len < off) { g_st.errors++; return false; }
    if (wr) g_st.writes++; else g_st.reads++;
    while (len) {
        uint64_t blk = off / g_bs;
        uint32_t in = (uint32_t)(off % g_bs);
        uint32_t piece = (uint32_t)((g_bs - in) < len ? (g_bs - in) : len);
        if (piece > BOUNCE - 4096) piece = BOUNCE - 4096;
        uint32_t e = map_get(blk);
        if (!wr) {
            bool ok;
            if (e) {
                uint64_t s = e - 1;
                ok = dev_read(g_chunk_lba[s / g_spc], CHUNK / g_lbasz, slot_off(s) + in, piece, buf);
            } else {
                // the real partition: a read, bounded to it
                ok = dev_read(g_base_lba, g_base_lbas, blk * (uint64_t)g_bs + in, piece, buf);
                g_st.base_reads++;
            }
            if (!ok) { g_st.errors++; return false; }
        } else {
            if (!e) {
                if (g_slots_used >= (uint64_t)MAX_CHUNKS * g_spc) { g_st.full = true; g_st.errors++; return false; }
                uint64_t s = g_slots_used;
                uint64_t cl = chunk_for(s);
                if (!cl) { g_st.errors++; return false; }
                // copy-up: the whole block from the real partition, the new bytes over it
                uint32_t bl = g_bs;
                uint64_t bstart = blk * (uint64_t)g_bs;
                if (bstart + bl > total) bl = (uint32_t)(total - bstart);
                if (in != 0 || piece != bl) {
                    for (uint32_t o = 0; o < bl; ) {
                        uint32_t r = bl - o > BOUNCE - 4096 ? BOUNCE - 4096 : bl - o;
                        if (!dev_read(g_base_lba, g_base_lbas, bstart + o, r, g_blk + o)) { g_st.errors++; return false; }
                        o += r;
                    }
                    g_st.copyups++;
                } else memset(g_blk, 0, bl);
                memcpy(g_blk + in, buf, piece);
                for (uint32_t o = 0; o < bl; ) {
                    uint32_t w = bl - o > BOUNCE - 4096 ? BOUNCE - 4096 : bl - o;
                    if (!ovl_write(cl, CHUNK / g_lbasz, slot_off(s) + o, w, g_blk + o)) { g_st.errors++; return false; }
                    o += w;
                }
                g_slots_used = s + 1;
                g_hdr_dirty = true;
                if (!map_set(blk, (uint32_t)(s + 1))) { g_st.errors++; return false; }
                g_st.slots_used = g_slots_used;
            } else {
                uint64_t s = e - 1;
                if (!ovl_write(g_chunk_lba[s / g_spc], CHUNK / g_lbasz, slot_off(s) + in, piece, buf)) { g_st.errors++; return false; }
            }
            g_total_written += piece;
        }
        off += piece; len -= piece; buf += piece;
    }
    return true;
}

bool CowDisk::Flush() {
    if (!g_open) return false;
    g_st.flushes++;
    bool any = g_hdr_dirty;
    for (uint64_t i = 0; i < (g_npages + 7) / 8 && !any; i++) if (g_dirty[i]) any = true;
    // a guest flush is a promise: the data it wrote (into slots the overlay already
    // held too) reaches the media before anything is acknowledged, and before any
    // map entry that points at a new slot can
    if (!NVMe::Flush()) { g_st.errors++; return false; }
    if (!any) return true;
    // the slot count first, then the map that uses it, then the media (cow_disk.h)
    static uint8_t* hb = nullptr;
    if (!hb) hb = (uint8_t*)PMM::AllocBytes(HDR);
    if (!hb) { g_st.errors++; return false; }
    build_header(hb);
    if (!ovl_write(g_map_lba, g_map_bytes / g_lbasz, 0, HDR, hb)) { g_st.errors++; return false; }
    g_hdr_dirty = false;
    if (!write_map_pages()) { g_st.errors++; return false; }
    if (!NVMe::Flush()) { g_st.errors++; return false; }
    return true;
}

void CowDisk::Close() {
    if (!g_open) return;
    bool ok = Flush();
    SerialLogger::Log("[cowdisk] overlay closed: "); SerialLogger::LogDec((int)(g_slots_used * g_bs >> 20));
    SerialLogger::Log(" MB, copy-ups "); SerialLogger::LogDec((int)g_st.copyups);
    SerialLogger::Log(", reads of the real partition "); SerialLogger::LogDec((int)g_st.base_reads);
    SerialLogger::Log(ok ? ", map saved\r\n" : ", MAP NOT SAVED\r\n");
    free_all();
}

int CowDisk::SetAside(const char* prefix8, const char* aside8) {
    if (!prefix8 || !aside8) return 1;
    if (g_open && memcmp(prefix8, g_prefix, 8) == 0) return 9;   // in use
    // keep one old overlay per partition: a previous one is cleared first
    for (int i = 0; i < (int)MAX_CHUNKS; i++) {
        char nm[11]; name_of(nm, aside8, i);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(nm, &sz) == 0) DiskLog::RemoveRootFile(nm);
    }
    {
        char nm[11]; name_of(nm, aside8, -1);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(nm, &sz) == 0) DiskLog::RemoveRootFile(nm);
    }
    int bad = 0;
    // map first, then the chunks it points at
    {
        char from[11], to[11];
        name_of(from, prefix8, -1); name_of(to, aside8, -1);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(from, &sz) == 0 && DiskLog::RenameRootFile(from, to) != 0) bad++;
    }
    for (int i = 0; i < (int)MAX_CHUNKS; i++) {
        char from[11], to[11];
        name_of(from, prefix8, i); name_of(to, aside8, i);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(from, &sz) != 0) continue;
        if (DiskLog::RenameRootFile(from, to) != 0) bad++;
    }
    SerialLogger::Log("[cowdisk] overlay ");
    { char p[9]; for (int i = 0; i < 8; i++) p[i] = prefix8[i]; p[8] = 0; SerialLogger::Log(p); }
    SerialLogger::Log(bad ? " was NOT moved aside completely\r\n" : " kept aside\r\n");
    return bad ? 4 : 0;
}

bool CowDisk::CheckStale(const char* prefix8, const uint8_t* guid, const uint8_t* fp,
                         uint64_t base_lbas, uint32_t lbasz, bool* stale, char* msg, int cap) {
    if (stale) *stale = false;
    if (msg && cap) msg[0] = 0;
    if (!prefix8) return false;
    char nm[11]; name_of(nm, prefix8, -1);
    uint64_t lba = 0, bytes = 0; uint32_t size = 0;
    if (DiskLog::RootFileExtent(nm, &lba, &bytes, &size) != 0) return false;
    uint32_t lz = NVMe::GetLBASize();
    if (lz < 512 || lz > 4096) lz = 512;
    uint8_t* b = (uint8_t*)PMM::AllocBytes(HDR);
    if (!b) return false;
    bool ok = NVMe::Read(lba, HDR / lz, b) && memcmp(b, MAGIC, 8) == 0 && crc32(b, HDR - 4) == rd32(b + HDR - 4);
    bool st = false;
    const char* why = "";
    if (!ok) { st = true; why = "the overlay header is damaged"; }
    else {
        uint64_t bytespart = base_lbas * (uint64_t)(lbasz ? lbasz : g_lbasz);
        uint32_t bs = 65536; while ((bytespart + bs - 1) / bs > MAX_BLOCKS) bs <<= 1;
        uint64_t nblocks = (bytespart + bs - 1) / bs;
        uint32_t spc = CHUNK / bs;
        if (rd32(b + 12) != bs || rd64(b + 16) != nblocks || rd64(b + 24) != base_lbas ||
            rd32(b + 32) != (lbasz ? lbasz : g_lbasz) || rd32(b + 36) != spc) { st = true; why = "the partition is not the size the overlay was made for"; }
        else if (guid && memcmp(b + 48, guid, 16) != 0) { st = true; why = "the overlay belongs to another partition"; }
        else if (fp && memcmp(b + 64, fp, FP_LEN) != 0) { st = true; why = "the installed system changed outside Kurono since Kurono's last session"; }
    }
    PMM::FreeBytes(b, HDR);
    if (stale) *stale = st;
    if (msg && cap) put(msg, cap, why);
    return ok || st;
}

int CowDisk::Discard(const char* prefix8) {
    if (!prefix8) return 1;
    if (g_open && memcmp(prefix8, g_prefix, 8) == 0) return 9;   // in use
    char nm[11];
    int bad = 0;
    for (int i = 0; i < (int)MAX_CHUNKS; i++) {
        name_of(nm, prefix8, i);
        uint64_t sz = 0;
        if (DiskLog::StatRootFile(nm, &sz) != 0) continue;
        if (DiskLog::RemoveRootFile(nm) != 0) bad++;
    }
    name_of(nm, prefix8, -1);
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(nm, &sz) == 0 && DiskLog::RemoveRootFile(nm) != 0) bad++;
    SerialLogger::Log("[cowdisk] overlay ");
    { char p[9]; for (int i = 0; i < 8; i++) p[i] = prefix8[i]; p[8] = 0; SerialLogger::Log(p); }
    SerialLogger::Log(bad ? " discard left files behind\r\n" : " discarded\r\n");
    return bad ? 4 : 0;
}

bool CowDisk::Probe(const char* prefix8, uint64_t* used_bytes, uint32_t* chunks) {
    if (used_bytes) *used_bytes = 0;
    if (chunks) *chunks = 0;
    if (!prefix8) return false;
    if (g_open && memcmp(prefix8, g_prefix, 8) == 0) {
        if (used_bytes) *used_bytes = g_slots_used * g_bs;
        if (chunks) *chunks = (uint32_t)g_st.chunks;
        return true;
    }
    char nm[11]; name_of(nm, prefix8, -1);
    uint64_t lba = 0, bytes = 0; uint32_t size = 0;
    if (DiskLog::RootFileExtent(nm, &lba, &bytes, &size) != 0) return false;
    uint32_t lz = NVMe::GetLBASize();
    if (lz < 512 || lz > 4096) return true;
    uint8_t* b = (uint8_t*)PMM::AllocBytes(HDR);
    if (!b) return true;
    if (NVMe::Read(lba, HDR / lz, b) && memcmp(b, MAGIC, 8) == 0 && crc32(b, HDR - 4) == rd32(b + HDR - 4)) {
        if (used_bytes) *used_bytes = rd64(b + 40) * rd32(b + 12);
        if (chunks) *chunks = (uint32_t)((rd64(b + 40) + rd32(b + 36) - 1) / (rd32(b + 36) ? rd32(b + 36) : 1));
    }
    PMM::FreeBytes(b, HDR);
    return true;
}

void CowDisk::GetStats(Stats* s) { if (s) *s = g_st; }

// end of file.
