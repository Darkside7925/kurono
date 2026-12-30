//  kurono os - the workshop's throwaway disk (see workdisk.h)
#include "workdisk.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"

namespace {
    const uint32_t SEC = 512, SPC = 8, BLK = 4096;
    const uint32_t PART_LO = 2048, PART_SECS = 4u << 21;              // 4 GB, most of it never touched
    const uint32_t FAT_SECS = 8192, RSVD = 64, NFAT = 2;              // 1 M clusters; the data starts on 4 KB
    const uint32_t DATA_LO = RSVD + NFAT * FAT_SECS;
    const uint32_t CLUSTERS = (PART_SECS - DATA_LO) / SPC;
    const uint64_t DISK_SECS = (uint64_t)PART_LO + PART_SECS + 2048;
    const uint32_t ROOT_CL = 2, ROOT_N = 4;                           // 16 KB of root directory: 512 names
    const int MAX_FILES = 480;

    struct File {
        char     n83[12];
        char*    src;            // a path, or the text of a = file
        uint8_t  kind;           // 0 path, 1 KURONO root file, 2 text, 3 zeros
        uint32_t size, cl, ncl;  // first cluster and how many
    };
    File*     g_f = nullptr;
    int       g_nf = 0;
    uint32_t  g_next_cl = 0;     // first free cluster
    uint8_t*  g_head = nullptr;  // the first 34 sectors: mbr, gpt header, entries
    uint8_t*  g_tail = nullptr;  // the backup table, 33 sectors
    uint8_t*  g_root = nullptr;  // ROOT_N clusters
    uint32_t** g_map = nullptr;  // block -> slab block + 1, two levels
    uint8_t*  g_slab[512];
    uint32_t  g_nslab = 0, g_used = 0, g_cap = 0;   // blocks
    bool      g_open = false, g_full = false;
    const uint32_t L2 = 1024, L1 = (uint32_t)(DISK_SECS / SPC / L2) + 1, SLAB = 256;   // blocks in a slab: 1 MB
    volatile uint32_t g_lock = 0;

    struct Guard {
        Guard()  { while (__atomic_exchange_n(&g_lock, 1u, __ATOMIC_ACQUIRE)) __asm__ __volatile__("pause"); }
        ~Guard() { __atomic_store_n(&g_lock, 0u, __ATOMIC_RELEASE); }
    };

    void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
    void put32(uint8_t* p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
    void put64(uint8_t* p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
    void zero(void* p, uint64_t n) { uint8_t* b = (uint8_t*)p; __asm__ __volatile__("rep stosb" : "+D"(b), "+c"(n) : "a"(0) : "memory"); }
    void copy(void* d, const void* s, uint64_t n) { __asm__ __volatile__("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory"); }
    uint32_t crc32(const uint8_t* p, uint32_t n) {
        uint32_t c = 0xFFFFFFFFu;
        while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
        return ~c;
    }
    char up(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }
    int slen(const char* s) { int n = 0; while (s[n]) n++; return n; }
    void say(char* why, int cap, const char* a, const char* b) {
        int n = 0;
        while (*a && n < cap - 1) why[n++] = *a++;
        while (b && *b && n < cap - 1) why[n++] = *b++;
        if (cap) why[n] = 0;
    }

    // NAME.EXT to the 11 letters on the disk; false when it does not fit 8.3
    bool to83(const char* s, int n, char* o) {
        for (int i = 0; i < 11; i++) o[i] = ' ';
        o[11] = 0;
        int k = 0, i = 0;
        for (; i < n && s[i] != '.'; i++) { if (k >= 8) return false; o[k++] = up(s[i]); }
        if (!k) return false;
        if (i < n) { i++; k = 8; for (; i < n; i++) { if (k >= 11 || s[i] == '.') return false; o[k++] = up(s[i]); } }
        return true;
    }
    bool ext_is(const char* n83, const char* e) { return n83[8] == e[0] && n83[9] == e[1] && n83[10] == e[2]; }
    bool starts(const char* a, const char* b) { while (*b) if (*a++ != *b++) return false; return true; }

    // what may be read from this machine's own KURONO partition: program files, nothing
    // that belongs to a person
    bool root_allowed(const char* n) {
        if (starts(n, "CLAUDE") || starts(n, "OPENCODE") || starts(n, "HOMEIN") || starts(n, "KURONO")) return false;
        return ext_is(n, "ELF") || ext_is(n, "SO ") || ext_is(n, "TAR") || ext_is(n, "DAT") || ext_is(n, "PIC") || ext_is(n, "BGR") || ext_is(n, "BIN") ||
               ext_is(n, "PAK") || ext_is(n, "TTF");   // emoji pictures and fallback fonts, needed by the emoji tests.
    }

    void drop() {
        g_open = false;
        if (g_f) { for (int i = 0; i < g_nf; i++) if (g_f[i].src) KernelHeap::Free(g_f[i].src); KernelHeap::Free(g_f); }
        g_f = nullptr; g_nf = 0;
        if (g_head) KernelHeap::Free(g_head);
        if (g_tail) KernelHeap::Free(g_tail);
        if (g_root) KernelHeap::Free(g_root);
        g_head = g_tail = g_root = nullptr;
        if (g_map) { for (uint32_t i = 0; i < L1; i++) if (g_map[i]) KernelHeap::Free(g_map[i]); KernelHeap::Free(g_map); }
        g_map = nullptr;
        for (uint32_t i = 0; i < g_nslab; i++) KernelHeap::Free(g_slab[i]);
        g_nslab = g_used = 0; g_full = false;
    }

    void make_table() {
        // protective mbr
        uint8_t* m = g_head;
        m[446 + 4] = 0xEE; m[446 + 2] = 2; m[446 + 5] = m[446 + 6] = m[446 + 7] = 0xFF;
        put32(m + 446 + 8, 1); put32(m + 446 + 12, (uint32_t)(DISK_SECS - 1));
        m[510] = 0x55; m[511] = 0xAA;
        // one entry: basic data, named KURONO
        uint8_t* e = g_head + 1024;
        static const uint8_t type[16] = { 0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7 };
        static const uint8_t uid[16]  = { 0x4B,0x57,0x4F,0x52,0x4B,0x53,0x48,0x4F,0x90,0x01,0x4B,0x55,0x52,0x4F,0x4E,0x4F };
        copy(e, type, 16); copy(e + 16, uid, 16);
        put64(e + 32, PART_LO); put64(e + 40, (uint64_t)PART_LO + PART_SECS - 1);
        const char* nm = "KURONO";
        for (int i = 0; nm[i]; i++) put16(e + 56 + i * 2, (uint8_t)nm[i]);
        const uint32_t ecrc = crc32(e, 128 * 128);
        for (int back = 0; back < 2; back++) {
            uint8_t* h = back ? g_tail + 32 * SEC : g_head + SEC;
            copy(h, "EFI PART", 8);
            put32(h + 8, 0x00010000); put32(h + 12, 92);
            put64(h + 24, back ? DISK_SECS - 1 : 1); put64(h + 32, back ? 1 : DISK_SECS - 1);
            put64(h + 40, 34); put64(h + 48, DISK_SECS - 34);
            copy(h + 56, uid, 16); h[56] ^= 0x5A;
            put64(h + 72, back ? DISK_SECS - 33 : 2);
            put32(h + 80, 128); put32(h + 84, 128); put32(h + 88, ecrc);
            put32(h + 16, crc32(h, 92));
        }
        copy(g_tail, e, 128 * 128);
    }

    void boot_sector(uint8_t* b) {
        zero(b, SEC);
        b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90; copy(b + 3, "KURONO  ", 8);
        put16(b + 11, SEC); b[13] = (uint8_t)SPC; put16(b + 14, RSVD); b[16] = (uint8_t)NFAT; b[21] = 0xF8;
        put16(b + 24, 63); put16(b + 26, 255); put32(b + 28, PART_LO); put32(b + 32, PART_SECS);
        put32(b + 36, FAT_SECS); put32(b + 44, ROOT_CL); put16(b + 48, 1); put16(b + 50, 6);
        b[64] = 0x80; b[66] = 0x29; put32(b + 67, 0x4B574F52); copy(b + 71, "KURONO     ", 11); copy(b + 82, "FAT32   ", 8);
        b[510] = 0x55; b[511] = 0xAA;
    }

    // which file holds cluster c, -1 for none: the extents are in order
    int file_of(uint32_t c) {
        int lo = 0, hi = g_nf - 1;
        while (lo <= hi) {
            int m = (lo + hi) / 2;
            const File& f = g_f[m];
            if (!f.ncl || c < f.cl) { if (!f.ncl && c >= f.cl) lo = m + 1; else hi = m - 1; }
            else if (c >= f.cl + f.ncl) lo = m + 1;
            else return m;
        }
        return -1;
    }

    void fat_sector(uint32_t s, uint8_t* d) {
        for (uint32_t i = 0; i < SEC / 4; i++) {
            const uint32_t c = s * (SEC / 4) + i;
            uint32_t v = 0;
            if (c == 0) v = 0x0FFFFFF8;
            else if (c == 1) v = 0x0FFFFFFF;
            else if (c < ROOT_CL + ROOT_N) v = c + 1 < ROOT_CL + ROOT_N ? c + 1 : 0x0FFFFFFF;
            else if (c < g_next_cl) { int f = file_of(c); if (f >= 0) v = c + 1 < g_f[f].cl + g_f[f].ncl ? c + 1 : 0x0FFFFFFF; }
            put32(d + i * 4, v);
        }
    }

    bool file_read(const File& f, uint32_t off, uint32_t n, uint8_t* d) {
        uint32_t have = off >= f.size ? 0 : f.size - off;
        if (have > n) have = n;
        if (have < n) zero(d + have, n - have);
        if (!have) return true;
        if (f.kind == 2) { copy(d, f.src + off, have); return true; }
        if (f.kind == 3) { zero(d, have); return true; }
        if (f.kind == 1) return DiskLog::ReadRootFileAt(f.src, off, d, have) == (int64_t)have;
        uint32_t got = 0;
        while (got < have) {
            int r = KVFS::ReadFileAt(f.src, off + got, d + got, have - got);
            if (r <= 0) { zero(d + got, have - got); return false; }     // shorter than it was: a rebuild replaced it
            got += (uint32_t)r;
        }
        return true;
    }

    // sectors as they were before the guest wrote anything; *n: how many of them were
    // done in one go (at least one)
    bool base_read(uint64_t lba, uint32_t* n, uint8_t* d) {
        const uint32_t want = *n;
        *n = 1;
        if (lba < 34) { copy(d, g_head + lba * SEC, SEC); return true; }
        if (lba >= DISK_SECS - 33) { copy(d, g_tail + (lba - (DISK_SECS - 33)) * SEC, SEC); return true; }
        if (lba < PART_LO || lba >= (uint64_t)PART_LO + PART_SECS) { zero(d, SEC); return true; }
        const uint32_t s = (uint32_t)(lba - PART_LO);
        if (s < RSVD) {
            if (s == 0 || s == 6) boot_sector(d);
            else if (s == 1 || s == 7) {
                zero(d, SEC);
                put32(d, 0x41615252); put32(d + 484, 0x61417272);
                put32(d + 488, CLUSTERS + 2 - g_next_cl); put32(d + 492, g_next_cl); put32(d + 508, 0xAA550000);
            } else zero(d, SEC);
            return true;
        }
        if (s < DATA_LO) { fat_sector((s - RSVD) % FAT_SECS, d); return true; }
        const uint32_t ds = s - DATA_LO, c = ds / SPC + 2;
        if (c < ROOT_CL + ROOT_N) { copy(d, g_root + ds * SEC, SEC); return true; }
        const int f = c < g_next_cl ? file_of(c) : -1;
        if (f < 0) { zero(d, SEC); return true; }
        const uint32_t fs = ds - (g_f[f].cl - 2) * SPC;                   // sector in the file
        uint32_t k = g_f[f].ncl * SPC - fs;
        if (k > want) k = want;
        *n = k;
        return file_read(g_f[f], fs * SEC, k * SEC, d);
    }

    bool have(const char* n83) { for (int i = 0; i < g_nf; i++) if (starts(g_f[i].n83, n83)) return true; return false; }

    // f is g_f[g_nf - 1]: its clusters and its line in the root directory
    bool place(File& f, uint64_t size, char* why, int cap) {
        if (size >= (1ull << 31)) { say(why, cap, "too big for the test disk: ", f.n83); return false; }
        f.size = (uint32_t)size; f.ncl = (f.size + BLK - 1) / BLK; f.cl = g_next_cl;
        if (g_next_cl + f.ncl + 65536 > CLUSTERS) { say(why, cap, "the test disk is full at ", f.n83); return false; }
        g_next_cl += f.ncl;
        uint8_t* d = g_root + (uint32_t)g_nf * 32;                       // entry 0 is the label
        copy(d, f.n83, 11); d[11] = 0x20;
        put16(d + 14, 0x6000); put16(d + 16, 0x5D9B); put16(d + 18, 0x5D9B); put16(d + 22, 0x6000); put16(d + 24, 0x5D9B);
        if (f.ncl) { put16(d + 20, f.cl >> 16); put16(d + 26, f.cl); }
        put32(d + 28, f.size);
        return true;
    }

    // every program file this machine's KURONO partition has and the list has not named
    bool all_programs(char* why, int cap) {
        const int MAX = 400;
        DiskLog::DirEnt* de = (DiskLog::DirEnt*)KernelHeap::Alloc(sizeof(DiskLog::DirEnt) * MAX);
        if (!de) { say(why, cap, "no memory for the test disk", nullptr); return false; }
        const int n = DiskLog::ListDirEntries("", de, MAX);
        bool ok = n >= 0;
        if (!ok) say(why, cap, "the KURONO partition cannot be listed", nullptr);
        for (int i = 0; i < n && ok && g_nf < MAX_FILES; i++) {
            if ((de[i].attr & 0x18) || !root_allowed(de[i].name83) || starts(de[i].name83, "DEVKIT") || have(de[i].name83)) continue;
            File& f = g_f[g_nf];
            f.src = (char*)KernelHeap::Alloc(16);
            if (!f.src) { ok = false; break; }
            copy(f.n83, de[i].name83, 11); f.n83[11] = 0; copy(f.src, f.n83, 12); f.kind = 1;
            g_nf++;
            ok = place(f, de[i].size, why, cap);
        }
        KernelHeap::Free(de);
        return ok;
    }

    uint8_t* cow_at(uint64_t blk) {
        uint32_t* t = g_map[blk / L2];
        uint32_t v = t ? t[blk % L2] : 0;
        return v ? g_slab[(v - 1) / SLAB] + ((v - 1) % SLAB) * BLK : nullptr;
    }
    uint8_t* cow_new(uint64_t blk) {
        uint32_t*& t = g_map[blk / L2];
        if (!t) { t = (uint32_t*)KernelHeap::Alloc(L2 * 4); if (!t) return nullptr; zero(t, L2 * 4); }
        if (g_used >= g_cap) { g_full = true; return nullptr; }
        if (g_used >= g_nslab * SLAB) {
            if (g_nslab >= sizeof(g_slab) / sizeof(g_slab[0])) { g_full = true; return nullptr; }
            uint8_t* s = (uint8_t*)KernelHeap::Alloc((size_t)SLAB * BLK);
            if (!s) { g_full = true; return nullptr; }
            g_slab[g_nslab++] = s;
        }
        t[blk % L2] = ++g_used;
        return g_slab[(g_used - 1) / SLAB] + ((g_used - 1) % SLAB) * BLK;
    }
}

bool WorkDisk::Open(const char* list, uint32_t cow_mb, bool (*may_read)(const char* path), char* why, int cap) {
    Guard g;
    drop();
    g_f = (File*)KernelHeap::Alloc(sizeof(File) * MAX_FILES);
    g_head = (uint8_t*)KernelHeap::Alloc(34 * SEC); g_tail = (uint8_t*)KernelHeap::Alloc(33 * SEC);
    g_root = (uint8_t*)KernelHeap::Alloc(ROOT_N * BLK);
    g_map = (uint32_t**)KernelHeap::Alloc(sizeof(uint32_t*) * L1);
    if (g_map) zero(g_map, sizeof(uint32_t*) * L1);
    if (!g_f || !g_head || !g_tail || !g_root || !g_map) { say(why, cap, "no memory for the test disk", nullptr); drop(); return false; }
    zero(g_f, sizeof(File) * MAX_FILES); zero(g_head, 34 * SEC); zero(g_tail, 33 * SEC); zero(g_root, ROOT_N * BLK);
    g_next_cl = ROOT_CL + ROOT_N;
    copy(g_root, "KURONO     ", 11); g_root[11] = 0x08;                 // the volume label
    const char* p = list;
    while (*p) {
        const char* l = p;
        while (*p && *p != '\n') p++;
        const char* e = p;
        if (*p) p++;
        while (e > l && (e[-1] == '\r' || e[-1] == ' ')) e--;
        if (l == e || *l == '#') continue;
        const char* sp = l;
        while (sp < e && *sp != ' ') sp++;
        char name[40]; int nn = 0;
        for (const char* q = l; q < sp && nn < 39; q++) name[nn++] = *q;
        name[nn] = 0;
        while (sp < e && *sp == ' ') sp++;
        if (g_nf >= MAX_FILES) { say(why, cap, "too many files for the test disk", nullptr); drop(); return false; }
        File& f = g_f[g_nf];
        if (nn == 1 && name[0] == '*' && e - sp == 5 && starts(sp, "root:")) { if (!all_programs(why, cap)) { drop(); return false; } continue; }
        if (sp >= e || !to83(l, nn, f.n83)) { say(why, cap, "not an 8.3 name with a source: ", name); drop(); return false; }
        const bool blank = e - sp > 5 && starts(sp, "zero:");
        if (starts(f.n83, "KURONO  KFS") && !blank) { say(why, cap, "the store is never given to a test guest, only zero:MB: ", name); drop(); return false; }
        if (starts(f.n83, "CLAUDE") || ext_is(f.n83, "ENV") || ext_is(f.n83, "IMG")) {
            say(why, cap, "this name may hold private data and is not given to a test guest: ", name); drop(); return false;
        }
        if (have(f.n83)) { say(why, cap, "named twice: ", name); drop(); return false; }
        const bool root = e - sp > 5 && starts(sp, "root:"), text = *sp == '=';
        if (root || blank) sp += 5; else if (text) sp++;
        const int sl = (int)(e - sp);
        f.src = (char*)KernelHeap::Alloc((size_t)sl + 16);
        if (!f.src) { say(why, cap, "no memory for the test disk", nullptr); drop(); return false; }
        g_nf++;
        for (int i = 0; i < sl; i++) f.src[i] = sp[i];
        f.src[sl] = 0;
        uint64_t size = 0;
        if (text) { f.kind = 2; f.src[sl] = '\n'; f.src[sl + 1] = 0; size = (uint64_t)sl + 1; }
        else if (blank) { f.kind = 3; for (int i = 0; i < sl && f.src[i] >= '0' && f.src[i] <= '9'; i++) size = size * 10 + (uint64_t)(f.src[i] - '0'); size <<= 20; }
        else if (root) {
            char n[12];
            if (!to83(sp, sl, n) || !root_allowed(n)) { say(why, cap, "not a program file of the KURONO partition: ", f.src); drop(); return false; }
            f.kind = 1; copy(f.src, n, 12);
            if (DiskLog::StatRootFile(f.src, &size) != 0) { say(why, cap, "not on the KURONO partition: ", name); drop(); return false; }
        } else {
            KVFSStatInfo si;
            if (sp[0] != '/' || KVFS::StatInfo(f.src, &si, true) != KVFS_OK || si.type != KVFS_FILE) { say(why, cap, "no such file: ", f.src); drop(); return false; }
            if (may_read && !may_read(f.src)) { say(why, cap, "you may not read ", f.src); drop(); return false; }
            f.kind = 0; size = si.size;
        }
        if (!place(f, size, why, cap)) { drop(); return false; }
    }
    make_table();
    g_cap = (cow_mb ? cow_mb : 256) * 256;
    if (g_cap > 512 * SLAB) g_cap = 512 * SLAB;
    g_open = true;
    if (cap) why[0] = 0;
    SerialLogger::Log("[workdisk] "); SerialLogger::LogDec(g_nf); SerialLogger::Log(" files, "); SerialLogger::LogDec((int)((uint64_t)g_next_cl * BLK >> 20));
    SerialLogger::Log(" MB used of 4096, writes stay in memory (at most "); SerialLogger::LogDec((int)(g_cap / 256)); SerialLogger::Log(" MB)\r\n");
    return true;
}

void WorkDisk::Close() {
    Guard g;
    if (!g_open) return;
    SerialLogger::Log("[workdisk] closed, "); SerialLogger::LogDec((int)(g_used / 256)); SerialLogger::Log(" MB of writes thrown away\r\n");
    drop();
}
bool WorkDisk::IsOpen() { return g_open; }
uint64_t WorkDisk::Sectors() { return DISK_SECS; }
uint32_t WorkDisk::Files() { return (uint32_t)g_nf; }
uint32_t WorkDisk::CowMb() { return g_used / 256; }
bool WorkDisk::CowFull() { return g_full; }

bool WorkDisk::Read(uint64_t lba, uint32_t n, uint8_t* dst) {
    if (!g_open || lba + n > DISK_SECS || lba + n < lba) return false;
    bool ok = true;
    while (n) {
        const uint64_t b = lba / SPC;
        const uint32_t in = (uint32_t)(lba % SPC);
        uint32_t k = SPC - in; if (k > n) k = n;
        const uint8_t* w = cow_at(b);
        if (w) copy(dst, w + in * SEC, (uint64_t)k * SEC);
        else {
            // as many blocks in a row as the guest has not written
            while (k < n && !cow_at((lba + k) / SPC)) { uint32_t a = n - k < SPC ? n - k : SPC; k += a; }
            uint32_t left = k; uint64_t l = lba; uint8_t* d = dst;
            while (left) { uint32_t g = left; if (!base_read(l, &g, d)) ok = false; left -= g; l += g; d += (uint64_t)g * SEC; }
        }
        lba += k; n -= k; dst += (uint64_t)k * SEC;
    }
    return ok;
}

bool WorkDisk::Write(uint64_t lba, uint32_t n, const uint8_t* src) {
    if (!g_open || lba + n > DISK_SECS || lba + n < lba) return false;
    while (n) {
        const uint64_t b = lba / SPC;
        const uint32_t in = (uint32_t)(lba % SPC);
        uint32_t k = SPC - in; if (k > n) k = n;
        uint8_t* w = cow_at(b);
        if (!w) {
            // zeros over free space need no memory: the store and the logs are laid out that way
            bool blank = b * SPC >= (uint64_t)PART_LO + DATA_LO + (uint64_t)(g_next_cl - 2) * SPC && (b + 1) * SPC <= (uint64_t)PART_LO + PART_SECS;
            if (blank) for (uint32_t i = 0; i < k * SEC / 8 && blank; i++) if (((const uint64_t*)src)[i]) blank = false;
            if (blank) { lba += k; n -= k; src += (uint64_t)k * SEC; continue; }
            Guard g;
            w = cow_new(b);
            if (!w) return false;
            if (k != SPC) { uint64_t l = b * SPC; uint32_t left = SPC; uint8_t* d = w; while (left) { uint32_t c = left; base_read(l, &c, d); left -= c; l += c; d += c * SEC; } }
        }
        copy(w + in * SEC, src, (uint64_t)k * SEC);
        lba += k; n -= k; src += (uint64_t)k * SEC;
    }
    return true;
}

// end of file.
