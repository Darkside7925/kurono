// gpt partition table repair, see gpt_repair.h
#include "gpt_repair.h"

namespace GptRepair {
namespace {

const uint64_t SEC_MAX = 4096;
const uint32_t ENT_MAX = 1024;
const uint32_t PART_MAX_LIST = MAX_PARTS;

uint8_t  g_hdr[SEC_MAX];
uint8_t  g_sec[SEC_MAX];
uint8_t  g_sec2[SEC_MAX];
uint8_t  g_out[SEC_MAX];
uint8_t  g_exp[SEC_MAX];
uint8_t  g_ebuf[SEC_MAX];
uint8_t  g_fs1[SEC_MAX];
uint8_t  g_fs2[SEC_MAX];
uint64_t g_used_lo[ENT_MAX];
uint64_t g_used_hi[ENT_MAX];

inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t rd64(const uint8_t* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
inline void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
inline void wr64(uint8_t* p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }
inline bool all_zero(const uint8_t* p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) if (p[i]) return false;
    return true;
}
inline bool mem_same(const uint8_t* a, const uint8_t* b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}
void mem_copy(uint8_t* d, const uint8_t* s, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}
void mem_clear(uint8_t* d, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}
void s_cpy(char* d, const char* s, int cap) {
    if (!d || cap < 1) return;
    int i = 0;
    if (s) while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

struct Copy {
    uint64_t at_lba;
    bool present;
    bool sig;
    bool valid;
    bool read_error;
    char why[96];
    uint32_t hsize;
    uint32_t nentries;
    uint32_t esize;
    uint32_t entries_sectors;
    uint32_t hcrc;
    uint32_t entries_crc;
    uint64_t my_lba, alt_lba, first_usable, last_usable, entries_lba;
    uint8_t disk_guid[16];
};

bool read1(const Dev* d, uint64_t lba, uint8_t* buf) {
    if (!d || !d->read || lba >= d->total_lba) return false;
    if (!buf) return false;
    return d->read(d->ctx, lba, 1, buf);
}

bool sane_entry_geometry(uint32_t nentries, uint32_t esize, uint64_t entries_lba,
                         uint32_t ss, uint64_t total_lba, uint32_t* secs_out) {
    if (nentries == 0 || nentries > ENT_MAX) return false;
    if (esize < 128 || esize > 4096 || (esize & (esize - 1))) return false;
    uint64_t bytes = (uint64_t)nentries * (uint64_t)esize;
    if (bytes == 0 || bytes > 0xFFFFFFFFull) return false;
    uint64_t secs = (bytes + ss - 1) / ss;
    if (secs == 0 || secs > 0xFFFFFFFFull) return false;
    if (entries_lba == 0 || entries_lba >= total_lba) return false;
    if (entries_lba + secs > total_lba || entries_lba + secs < entries_lba) return false;
    if (secs_out) *secs_out = (uint32_t)secs;
    return true;
}

void eval_copy(const Dev* d, uint64_t lba, Copy* c) {
    for (uint32_t i = 0; i < sizeof(*c); i++) ((uint8_t*)c)[i] = 0;
    c->at_lba = lba;
    c->my_lba = lba;
    const uint32_t ss = d->sector_size;
    if (!read1(d, lba, g_hdr)) {
        c->read_error = true;
        s_cpy(c->why, "read error in the gpt header", (int)sizeof(c->why));
        return;
    }
    c->present = true;
    static const char sig[8] = { 'E','F','I',' ','P','A','R','T' };
    bool has_sig = true;
    for (int i = 0; i < 8; i++) if (g_hdr[i] != (uint8_t)sig[i]) { has_sig = false; break; }
    if (!has_sig) {
        s_cpy(c->why, "no GPT signature", (int)sizeof(c->why));
        return;
    }
    c->sig = true;
    c->alt_lba = rd64(g_hdr + 32);   // raw value, only needed to find the other copy.
    uint32_t rev = rd32(g_hdr + 8);
    uint32_t hsize = rd32(g_hdr + 12);
    if (rev != 0x00010000u) { s_cpy(c->why, "unsupported header revision", (int)sizeof(c->why)); return; }
    if (hsize < 92 || hsize > ss) { s_cpy(c->why, "header size is out of range", (int)sizeof(c->why)); return; }
    c->hsize = hsize;
    uint32_t got = rd32(g_hdr + 16);
    wr32(g_hdr + 16, 0);
    uint32_t calc = Crc32(g_hdr, hsize);
    if (calc != got) { s_cpy(c->why, "header crc mismatch", (int)sizeof(c->why)); return; }
    c->hcrc = got;
    uint64_t my = rd64(g_hdr + 24);
    uint64_t alt = rd64(g_hdr + 32);
    uint64_t fu = rd64(g_hdr + 40);
    uint64_t lu = rd64(g_hdr + 48);
    uint64_t el = rd64(g_hdr + 72);
    uint32_t ne = rd32(g_hdr + 80);
    uint32_t es = rd32(g_hdr + 84);
    uint32_t ec = rd32(g_hdr + 88);
    if (my != lba) { s_cpy(c->why, "my_lba does not match where the header was read", (int)sizeof(c->why)); return; }
    if (alt == 0 || alt >= d->total_lba || alt == my) { s_cpy(c->why, "alternate lba is out of range", (int)sizeof(c->why)); return; }
    if (all_zero(g_hdr + 56, 16)) { s_cpy(c->why, "disk guid is zero", (int)sizeof(c->why)); return; }
    uint32_t secs = 0;
    if (!sane_entry_geometry(ne, es, el, ss, d->total_lba, &secs)) {
        s_cpy(c->why, "entry table geometry is out of range", (int)sizeof(c->why));
        return;
    }
    if (fu < 2 || lu < fu || lu >= d->total_lba - 1) {
        s_cpy(c->why, "usable range is out of range", (int)sizeof(c->why));
        return;
    }
    uint64_t el_end = el + secs - 1;
    if (el <= lu && fu <= el_end) {
        s_cpy(c->why, "entry table overlaps the usable range", (int)sizeof(c->why));
        return;
    }
    if (el <= 1 && 1 <= el_end) { s_cpy(c->why, "entry table covers the primary header", (int)sizeof(c->why)); return; }
    if (el <= d->total_lba - 1 && d->total_lba - 1 <= el_end) { s_cpy(c->why, "entry table covers the backup header", (int)sizeof(c->why)); return; }
    c->my_lba = my; c->alt_lba = alt;
    c->first_usable = fu; c->last_usable = lu;
    c->entries_lba = el; c->nentries = ne; c->esize = es; c->entries_crc = ec;
    c->entries_sectors = secs;
    mem_copy(c->disk_guid, g_hdr + 56, 16);

    // read every entry sector, check the crc and every used entry
    uint64_t bytes = (uint64_t)ne * (uint64_t)es;
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t efill = 0;
    uint32_t nused = 0;
    bool entry_bad = false;
    char ewhy[96]; ewhy[0] = 0;
    auto feed_crc = [&](const uint8_t* p, uint32_t n) {
        for (uint32_t i = 0; i < n; i++) {
            crc ^= p[i];
            for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
        }
    };
    auto do_entry = [&](const uint8_t* e) {
        if (entry_bad) return;
        if (all_zero(e, 16)) return;   // unused slot
        uint64_t first = rd64(e + 32), last = rd64(e + 40);
        if (first > last) { entry_bad = true; s_cpy(ewhy, "an entry has its end before its start", (int)sizeof(ewhy)); return; }
        if (first < fu || last > lu) { entry_bad = true; s_cpy(ewhy, "an entry is outside the usable range", (int)sizeof(ewhy)); return; }
        for (uint32_t i = 0; i < nused; i++) {
            if (first <= g_used_hi[i] && g_used_lo[i] <= last) {
                entry_bad = true; s_cpy(ewhy, "two entries overlap", (int)sizeof(ewhy)); return;
            }
        }
        if (nused < ENT_MAX) { g_used_lo[nused] = first; g_used_hi[nused] = last; nused++; }
        else { entry_bad = true; s_cpy(ewhy, "too many entries", (int)sizeof(ewhy)); return; }
    };
    for (uint32_t sec = 0; sec < secs; sec++) {
        if (!read1(d, el + sec, g_sec)) {
            c->read_error = true;
            s_cpy(c->why, "read error in the entry table", (int)sizeof(c->why));
            return;
        }
        uint64_t left = bytes - (uint64_t)sec * ss;
        uint32_t use = left > ss ? ss : (uint32_t)left;
        feed_crc(g_sec, use);
        uint32_t at = 0;
        while (at < use) {
            uint32_t take = es - efill;
            if (take > use - at) take = use - at;
            mem_copy(g_ebuf + efill, g_sec + at, take);
            efill += take; at += take;
            if (efill == es) { do_entry(g_ebuf); efill = 0; }
        }
        if (entry_bad) {
            s_cpy(c->why, ewhy, (int)sizeof(c->why));
            return;
        }
    }
    if (efill != 0) { s_cpy(c->why, "entry table is not a whole number of entries", (int)sizeof(c->why)); return; }
    if (~crc != ec) { s_cpy(c->why, "entry table crc mismatch", (int)sizeof(c->why)); return; }
    c->valid = true;
    c->why[0] = 0;
}

bool compare_entries(const Dev* d, const Copy* a, const Copy* b, bool* differ, bool* read_err) {
    *differ = false; *read_err = false;
    if (a->nentries != b->nentries || a->esize != b->esize) { *differ = true; return true; }
    if (a->entries_sectors != b->entries_sectors) { *differ = true; return true; }
    const uint32_t ss = d->sector_size;
    uint64_t bytes = (uint64_t)a->nentries * a->esize;
    for (uint32_t s = 0; s < a->entries_sectors; s++) {
        if (!read1(d, a->entries_lba + s, g_sec) || !read1(d, b->entries_lba + s, g_sec2)) { *read_err = true; return false; }
        uint64_t left = bytes - (uint64_t)s * ss;
        uint32_t use = left > ss ? ss : (uint32_t)left;
        if (!mem_same(g_sec, g_sec2, use)) { *differ = true; return true; }
    }
    return true;
}

void type_name_of(const uint8_t* t, char* out, int cap) {
    static const uint8_t g_esp[16] = { 0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B };
    static const uint8_t g_basic[16] = { 0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7 };
    static const uint8_t g_lin[16] = { 0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4 };
    static const uint8_t g_msr[16] = { 0x16,0xE3,0xC9,0xE3,0x5C,0x0B,0xB8,0x4D,0x81,0x7D,0xF9,0x2D,0xF0,0x02,0x15,0xAE };
    static const uint8_t g_swp[16] = { 0x6D,0xFD,0x57,0x06,0xAB,0xA4,0xC4,0x43,0x84,0xE5,0x09,0x33,0xC8,0x4B,0x4F,0x4F };
    static const uint8_t g_lvm[16] = { 0x79,0xD3,0xD6,0xE6,0x07,0xF5,0xC2,0x44,0xA2,0x3C,0x23,0x8F,0x2A,0x3D,0xF9,0x28 };
    static const uint8_t g_luks[16] = { 0xCB,0x7C,0x7D,0xCA,0xED,0x63,0x53,0x4C,0x86,0x1C,0x17,0x42,0x53,0x60,0x59,0xCC };
    static const uint8_t g_re[16] = { 0xA4,0xBB,0x94,0xDE,0xD1,0x06,0x40,0x4D,0xA1,0x6A,0xBF,0xD5,0x01,0x79,0xD6,0xAC };
    const char* n = "partition";
    if (mem_same(t, g_esp, 16)) n = "EFI System";
    else if (mem_same(t, g_basic, 16)) n = "Microsoft basic data";
    else if (mem_same(t, g_lin, 16)) n = "Linux filesystem";
    else if (mem_same(t, g_msr, 16)) n = "Microsoft reserved";
    else if (mem_same(t, g_swp, 16)) n = "Linux swap";
    else if (mem_same(t, g_lvm, 16)) n = "Linux LVM";
    else if (mem_same(t, g_luks, 16)) n = "Linux LUKS";
    else if (mem_same(t, g_re, 16)) n = "Windows recovery";
    s_cpy(out, n, cap);
}

void trim_label(const uint8_t* src, int n, char* out, int cap) {
    int e = n;
    while (e > 0 && (src[e - 1] == ' ' || src[e - 1] == 0)) e--;
    int o = 0;
    for (int i = 0; i < e && o < cap - 1; i++) {
        uint8_t c = src[i];
        out[o++] = (c >= 32 && c < 127) ? (char)c : ' ';
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
}

void probe_fs(const Dev* d, uint64_t first_lba, Part* p) {
    p->fstype[0] = 0; p->label[0] = 0;
    const uint32_t ss = d->sector_size;
    if (first_lba >= d->total_lba) return;
    if (!read1(d, first_lba, g_fs1)) return;
    if (!mem_same(g_fs1 + 82, (const uint8_t*)"FAT32   ", 8)) {
        if (mem_same(g_fs1 + 3, (const uint8_t*)"NTFS    ", 8)) {
            s_cpy(p->fstype, "ntfs", (int)sizeof(p->fstype));
            return;
        }
        if (mem_same(g_fs1 + 3, (const uint8_t*)"EXFAT   ", 8)) {
            s_cpy(p->fstype, "exfat", (int)sizeof(p->fstype));
            return;
        }
    } else {
        s_cpy(p->fstype, "fat32", (int)sizeof(p->fstype));
        trim_label(g_fs1 + 71, 11, p->label, (int)sizeof(p->label));
    }
    // ext superblock at byte 1024: magic 0xEF53 at +56, label at +120
    const uint8_t* sb = nullptr;
    if (ss >= 2048) sb = g_fs1 + 1024;
    else if (ss == 512) {
        if (first_lba + 2 < d->total_lba && read1(d, first_lba + 2, g_fs2)) sb = g_fs2;
    } else if (ss == 4096) sb = g_fs1 + 1024;
    if (sb && (rd32(sb + 56) & 0xFFFFu) == 0xEF53u) {
        s_cpy(p->fstype, "ext4", (int)sizeof(p->fstype));
        trim_label(sb + 120, 16, p->label, (int)sizeof(p->label));
    }
}

bool fill_parts_into(const Dev* d, const Copy* c, Part* arr, uint32_t cap, uint32_t* n_out, uint32_t* used_out) {
    *n_out = 0;
    *used_out = 0;
    if (!c || !c->valid) return true;
    const uint32_t ss = d->sector_size;
    uint64_t bytes = (uint64_t)c->nentries * c->esize;
    uint32_t efill = 0;
    uint32_t idx = 0;
    for (uint32_t sec = 0; sec < c->entries_sectors; sec++) {
        if (!read1(d, c->entries_lba + sec, g_sec)) return false;
        uint64_t left = bytes - (uint64_t)sec * ss;
        uint32_t use = left > ss ? ss : (uint32_t)left;
        uint32_t at = 0;
        while (at < use) {
            uint32_t take = c->esize - efill;
            if (take > use - at) take = use - at;
            mem_copy(g_ebuf + efill, g_sec + at, take);
            efill += take; at += take;
            if (efill == c->esize) {
                const uint8_t* e = g_ebuf;
                if (!all_zero(e, 16)) {
                    (*used_out)++;
                    if (*n_out < cap) {
                    Part* p = &arr[*n_out];
                    for (uint32_t i = 0; i < sizeof(*p); i++) ((uint8_t*)p)[i] = 0;
                    uint16_t nm[36];
                    for (int i = 0; i < 36; i++) nm[i] = (uint16_t)(e[56 + i * 2] | (e[57 + i * 2] << 8));
                    int q = 0;
                    for (; q < 36 && nm[q] && q < (int)sizeof(p->name) - 1; q++)
                        p->name[q] = (nm[q] < 128 && nm[q] >= 32) ? (char)nm[q] : '?';
                    p->name[q] = 0;
                    if (!p->name[0]) s_cpy(p->name, "Partition", (int)sizeof(p->name));
                    mem_copy(p->type, e, 16);
                    mem_copy(p->unique, e + 16, 16);
                    p->index = idx + 1;
                    type_name_of(e, p->type_name, (int)sizeof(p->type_name));
                    p->first_lba = rd64(e + 32);
                    p->last_lba = rd64(e + 40);
                    probe_fs(d, p->first_lba, p);
                    (*n_out)++;
                    }
                }
                idx++;
                efill = 0;
            }
        }
    }
    return true;
}

struct Hasher {
    uint64_t a, b;
    void init() { a = 1469598103934665603ull; b = 0x9E3779B97F4A7C15ull; }
    void byte(uint8_t v) {
        a = (a ^ (uint64_t)v) * 1099511628211ull;
        b = (b ^ ((uint64_t)v + 0x9E3779B97F4A7C15ull)) * 14029467366897019727ull;
        b ^= b >> 29;
    }
    void bytes(const uint8_t* p, uint64_t n) { for (uint64_t i = 0; i < n; i++) byte(p[i]); }
    void u64(uint64_t v) { for (int i = 0; i < 8; i++) byte((uint8_t)(v >> (i * 8))); }
};

bool hash_sector(const Dev* d, uint64_t lba, Hasher* h) {
    if (lba >= d->total_lba) return true;
    if (!read1(d, lba, g_sec)) return false;
    h->u64(0x11111111ull); h->u64(lba);
    h->bytes(g_sec, d->sector_size);
    return true;
}
bool hash_range(const Dev* d, uint64_t lba, uint32_t secs, Hasher* h) {
    if (secs == 0) return true;
    if (lba >= d->total_lba || lba + secs > d->total_lba) return true;
    h->u64(0x22222222ull); h->u64(lba); h->u64(secs);
    for (uint32_t s = 0; s < secs; s++) {
        if (!read1(d, lba + s, g_sec)) return false;
        h->bytes(g_sec, d->sector_size);
    }
    return true;
}

void raw_entries_range(const Dev* d, uint64_t hdr_lba, uint64_t* lba_out, uint32_t* secs_out, bool* ok) {
    *ok = false;
    if (!hdr_lba || hdr_lba >= d->total_lba) return;
    if (!read1(d, hdr_lba, g_hdr)) return;
    uint32_t ne = rd32(g_hdr + 80), es = rd32(g_hdr + 84);
    uint64_t el = rd64(g_hdr + 72);
    uint32_t secs = 0;
    if (!sane_entry_geometry(ne, es, el, d->sector_size, d->total_lba, &secs)) return;
    *lba_out = el; *secs_out = secs; *ok = true;
}

bool hash_disk(const Dev* d, const Copy* p, const Copy* b, Hasher* h) {
    h->init();
    h->u64(0x475054465058ull);
    h->u64(d->sector_size);
    h->u64(d->total_lba);
    if (!hash_sector(d, 1, h)) return false;
    if (!hash_sector(d, d->total_lba - 1, h)) return false;
    // primary alt candidate
    if (read1(d, 1, g_hdr)) {
        uint64_t alt = rd64(g_hdr + 32);
        if (alt > 1 && alt < d->total_lba && alt != d->total_lba - 1) {
            if (!hash_sector(d, alt, h)) return false;
        }
    } else return false;
    // geometry from a valid copy, else from raw headers
    uint32_t ne = 0, es = 0;
    if (p && p->valid) { ne = p->nentries; es = p->esize; }
    else if (b && b->valid) { ne = b->nentries; es = b->esize; }
    else {
        if (read1(d, 1, g_hdr)) { ne = rd32(g_hdr + 80); es = rd32(g_hdr + 84); }
        if (!sane_entry_geometry(ne, es, 2, d->sector_size, d->total_lba, nullptr) && read1(d, d->total_lba - 1, g_hdr)) {
            ne = rd32(g_hdr + 80); es = rd32(g_hdr + 84);
        }
    }
    uint32_t secs = 0;
    if (sane_entry_geometry(ne, es, 2, d->sector_size, d->total_lba, &secs)) {
        if (!hash_range(d, 2, secs, h)) return false;
        if (d->total_lba - 1 > secs) {
            if (!hash_range(d, d->total_lba - 1 - secs, secs, h)) return false;
        }
    }
    // also cover whatever each header names, even when it is not standard
    uint64_t rl1 = 0, rl2 = 0, rl3 = 0; uint32_t rs1 = 0, rs2 = 0, rs3 = 0; bool o1 = false, o2 = false, o3 = false;
    raw_entries_range(d, 1, &rl1, &rs1, &o1);
    raw_entries_range(d, d->total_lba - 1, &rl2, &rs2, &o2);
    if (read1(d, 1, g_hdr)) {
        uint64_t alt = rd64(g_hdr + 32);
        if (alt > 1 && alt < d->total_lba && alt != d->total_lba - 1) raw_entries_range(d, alt, &rl3, &rs3, &o3);
    }
    if (o1 && !hash_range(d, rl1, rs1, h)) return false;
    if (o2 && !hash_range(d, rl2, rs2, h)) return false;
    if (o3 && !hash_range(d, rl3, rs3, h)) return false;
    return true;
}

bool build_repair_plan(Info* out, const Copy* p, const Copy* b, const Dev* d) {
    out->wr_n = 0;
    out->damaged = 0;
    out->repairable = false;
    out->good_header_lba = out->good_entries_lba = 0;
    out->damaged_header_lba = out->damaged_entries_lba = 0;
    out->good_entries_sectors = out->damaged_entries_sectors = 0;
    if (!out || !d) return false;
    if (!CanRepairState(out->state)) return false;
    const uint64_t last = d->total_lba - 1;
    const Copy* good = nullptr;
    bool dmg_primary = false;
    bool primary_good = false;
    if (out->state == PRIMARY_DAMAGED) {
        if (!b || !b->valid) return false;
        good = b; dmg_primary = true; primary_good = false;
    } else if (out->state == BACKUP_DAMAGED) {
        if (!p || !p->valid) return false;
        good = p; dmg_primary = false; primary_good = true;
    } else { // COPIES_DIFFER: primary wins
        if (!p || !p->valid || !b || !b->valid) return false;
        good = p; dmg_primary = false; primary_good = true;
    }
    // standard positions only: never guess at a grown or shrunk disk
    bool std_good = false;
    if (primary_good) {
        std_good = good->my_lba == 1 && good->alt_lba == last && good->entries_lba == 2;
        if (out->state == COPIES_DIFFER) {
            std_good = std_good && b->my_lba == last && b->alt_lba == 1 &&
                       b->entries_lba + b->entries_sectors == last;
        }
    } else {
        std_good = good->my_lba == last && good->alt_lba == 1 &&
                   good->entries_lba + good->entries_sectors == last;
    }
    if (!std_good) {
        s_cpy(out->reason, "The partition table copies are not at their standard places (the disk may have been resized). Nothing will be written.", (int)sizeof(out->reason));
        return false;
    }
    uint32_t secs = good->entries_sectors;
    uint64_t good_hdr_lba = good->my_lba;
    uint64_t dmg_hdr_lba, dmg_ent_lba;
    if (dmg_primary) {
        dmg_hdr_lba = 1;
        dmg_ent_lba = 2;
    } else {
        dmg_hdr_lba = last;
        if (last <= secs) return false;
        dmg_ent_lba = last - secs;
    }
    uint64_t good_ent_lba = good->entries_lba;
    uint64_t fu = good->first_usable, lu = good->last_usable;
    // every write must stay off lba 0, the good copy and the usable range
    auto range_bad = [&](uint64_t lo, uint64_t end) -> bool {
        if (lo == 0 || lo > end || end <= lo || end > d->total_lba) return true;
        if (lo < 1) return true;
        if (lo <= good_hdr_lba && good_hdr_lba < end) return true;
        if (lo < good_ent_lba + good->entries_sectors && good_ent_lba < end) return true;
        if (lo <= lu && fu < end) return true;
        return false;
    };
    if (range_bad(dmg_ent_lba, dmg_ent_lba + secs)) {
        s_cpy(out->reason, "The damaged copy cannot be rewritten without touching the good copy or the partitions. Nothing will be written.", (int)sizeof(out->reason));
        return false;
    }
    if (range_bad(dmg_hdr_lba, dmg_hdr_lba + 1)) {
        s_cpy(out->reason, "The damaged header cannot be rewritten without touching the good copy or the partitions. Nothing will be written.", (int)sizeof(out->reason));
        return false;
    }
    if (dmg_hdr_lba == dmg_ent_lba || (dmg_hdr_lba >= dmg_ent_lba && dmg_hdr_lba < dmg_ent_lba + secs)) {
        s_cpy(out->reason, "The damaged copy would overlap itself. Nothing will be written.", (int)sizeof(out->reason));
        return false;
    }
    out->damaged = dmg_primary ? 1u : 2u;
    out->damaged_header_lba = dmg_hdr_lba;
    out->damaged_entries_lba = dmg_ent_lba;
    out->damaged_entries_sectors = secs;
    out->good_header_lba = good_hdr_lba;
    out->good_entries_lba = good_ent_lba;
    out->good_entries_sectors = secs;
    out->nentries = good->nentries;
    out->esize = good->esize;
    out->first_usable = fu;
    out->last_usable = lu;
    mem_copy(out->disk_guid, good->disk_guid, 16);
    // lift ranges for the driver: the damaged copy's header and entry array
    out->wr_n = 2;
    out->wr_lo[0] = dmg_ent_lba; out->wr_end[0] = dmg_ent_lba + secs;
    out->wr_lo[1] = dmg_hdr_lba; out->wr_end[1] = dmg_hdr_lba + 1;
    // make sure the ranges fit the 2 slots: they do by construction
    out->repairable = true;
    return true;
}

void fill_meta(Info* out, const Copy* p, const Copy* b, const Copy* chosen) {
    out->primary_valid = p && p->valid;
    out->backup_valid = b && b->valid;
    out->backup_lba = b ? b->at_lba : (out->backup_lba ? out->backup_lba : 0);
    if (chosen && chosen->valid) {
        out->nentries = chosen->nentries;
        out->esize = chosen->esize;
        out->first_usable = chosen->first_usable;
        out->last_usable = chosen->last_usable;
        mem_copy(out->disk_guid, chosen->disk_guid, 16);
    }
}

bool safe_write(const Dev* d, const Info* cur, uint64_t lba, uint32_t count, const void* buf, char* why, int cap) {
    if (!d || !d->write) { s_cpy(why, "the device cannot be written", cap); return false; }
    if (count == 0 || lba >= d->total_lba || lba + count > d->total_lba || lba + count < lba) {
        s_cpy(why, "a write was outside the disk", cap); return false;
    }
    if (lba == 0) { s_cpy(why, "refused to write lba 0", cap); return false; }
    bool in_ranges = false;
    for (int i = 0; i < cur->wr_n; i++)
        if (lba >= cur->wr_lo[i] && lba + count <= cur->wr_end[i]) in_ranges = true;
    if (!in_ranges) { s_cpy(why, "refused to write outside the damaged copy", cap); return false; }
    if (lba < cur->good_entries_lba + cur->good_entries_sectors && cur->good_entries_lba < lba + count) {
        s_cpy(why, "refused to write the good copy", cap); return false;
    }
    if (lba <= cur->good_header_lba && cur->good_header_lba < lba + count) { s_cpy(why, "refused to write the good header", cap); return false; }
    if (lba <= cur->last_usable && cur->first_usable < lba + count) {
        s_cpy(why, "refused to write inside the usable range", cap); return false;
    }
    return d->write(d->ctx, lba, count, buf);
}

}  // namespace

const char* StateName(uint32_t state) {
    switch (state) {
    case HEALTHY: return "healthy";
    case PRIMARY_DAMAGED: return "primary damaged";
    case BACKUP_DAMAGED: return "backup damaged";
    case COPIES_DIFFER: return "copies differ";
    case BOTH_DAMAGED: return "both damaged";
    case READ_ERROR: return "read error";
    case NOT_GPT: return "not gpt";
    default: return "unknown";
    }
}

bool CanRepairState(uint32_t state) {
    return state == PRIMARY_DAMAGED || state == BACKUP_DAMAGED || state == COPIES_DIFFER;
}

uint32_t Crc32(const uint8_t* p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return ~c;
}

static void inspect_impl(const Dev* d, Info* out) {
    if (!out) return;
    for (uint32_t i = 0; i < sizeof(*out); i++) ((uint8_t*)out)[i] = 0;
    out->state = READ_ERROR;
    s_cpy(out->reason, "the disk could not be read", (int)sizeof(out->reason));
    if (!d || !d->read) { s_cpy(out->reason, "no readable disk device", (int)sizeof(out->reason)); return; }
    if (d->sector_size != 512 && d->sector_size != 4096) {
        s_cpy(out->reason, "unsupported sector size", (int)sizeof(out->reason)); return;
    }
    if (d->total_lba < 8) {
        out->state = NOT_GPT;
        s_cpy(out->reason, "the disk is too small to hold a partition table", (int)sizeof(out->reason));
        return;
    }
    const uint64_t last = d->total_lba - 1;
    Copy p, blast, balt;
    eval_copy(d, 1, &p);
    eval_copy(d, last, &blast);
    bool alt_tried = false;
    if (p.present && p.alt_lba > 1 && p.alt_lba < d->total_lba && p.alt_lba != last) {
        eval_copy(d, p.alt_lba, &balt);
        alt_tried = true;
    }
    if (p.read_error || blast.read_error || (alt_tried && balt.read_error)) {
        out->state = READ_ERROR;
        s_cpy(out->reason, "a read error stopped the inspection of the partition table", (int)sizeof(out->reason));
        if (p.read_error) out->backup_lba = 0;
        return;
    }
    Copy* b = nullptr;
    if (blast.valid) b = &blast;
    else if (alt_tried && balt.valid) b = &balt;
    else b = &blast;
    bool any_sig = p.sig || blast.sig || (alt_tried && balt.sig);
    if (!p.valid && !(b && b->valid)) {
        out->state = any_sig ? BOTH_DAMAGED : NOT_GPT;
        s_cpy(out->reason, any_sig ? "Both copies of the partition table are damaged." : "No GPT partition table was found.", (int)sizeof(out->reason));
        fill_meta(out, &p, b, nullptr);
        Hasher h;
        if (!hash_disk(d, &p, b, &h)) { out->state = READ_ERROR; s_cpy(out->reason, "a read error stopped the inspection of the partition table", (int)sizeof(out->reason)); return; }
        out->fp.h[0] = h.a; out->fp.h[1] = h.b;
        return;
    }
    if (p.valid && !blast.valid) {
        out->state = BACKUP_DAMAGED;
        s_cpy(out->reason, (alt_tried && balt.valid)
                               ? "The backup copy is not at the end of the disk."
                               : "The backup copy of the partition table is damaged.",
              (int)sizeof(out->reason));
    } else if (!p.valid && b && b->valid) {
        out->state = PRIMARY_DAMAGED;
        s_cpy(out->reason, "The primary copy of the partition table is damaged.", (int)sizeof(out->reason));
    } else {
        // both valid at their standard places: compare guid, bounds and entry bytes
        bool differ = false;
        if (!mem_same(p.disk_guid, b->disk_guid, 16) || p.first_usable != b->first_usable ||
            p.last_usable != b->last_usable || p.nentries != b->nentries || p.esize != b->esize) {
            differ = true;
        } else {
            bool rd_err = false;
            compare_entries(d, &p, b, &differ, &rd_err);
            if (rd_err) {
                out->state = READ_ERROR;
                s_cpy(out->reason, "a read error stopped the inspection of the partition table", (int)sizeof(out->reason));
                return;
            }
        }
        if (differ) {
            out->state = COPIES_DIFFER;
            s_cpy(out->reason, "The two copies of the partition table are both valid but list different partitions.", (int)sizeof(out->reason));
        } else {
            out->state = HEALTHY;
            s_cpy(out->reason, "Both copies of the partition table are the same and valid.", (int)sizeof(out->reason));
        }
    }
    const Copy* chosen = p.valid ? &p : b;
    fill_meta(out, &p, b, chosen);
    if (!fill_parts_into(d, chosen, out->parts, PART_MAX_LIST, &out->parts_n, &out->used_parts)) {
        out->state = READ_ERROR;
        s_cpy(out->reason, "a read error stopped the inspection of the partition table", (int)sizeof(out->reason));
        return;
    }
    if (out->state == COPIES_DIFFER && p.valid && b && b->valid) {
        if (!fill_parts_into(d, b, out->parts_alt, PART_MAX_LIST, &out->parts_alt_n, &out->used_alt)) {
            out->state = READ_ERROR;
            s_cpy(out->reason, "a read error stopped the inspection of the partition table", (int)sizeof(out->reason));
            return;
        }
    }
    build_repair_plan(out, &p, b, d);
    Hasher h;
    if (!hash_disk(d, &p, b, &h)) {
        out->state = READ_ERROR;
        out->repairable = false;
        s_cpy(out->reason, "a read error stopped the inspection of the partition table", (int)sizeof(out->reason));
        return;
    }
    out->fp.h[0] = h.a; out->fp.h[1] = h.b;
}

static bool repair_impl(const Dev* d, const Fingerprint& fp, Info* out, char* why, int cap) {
    if (why && cap > 0) why[0] = 0;
    if (!d || !d->read || !d->write || !d->flush) {
        s_cpy(why, "the disk device cannot be written", cap);
        return false;
    }
    static Info cur;   // 45 kb each, and one repair runs at a time (gp_lock)
    inspect_impl(d, &cur);
    if (cur.state == READ_ERROR) {
        s_cpy(why, cur.reason[0] ? cur.reason : "the disk could not be read", cap);
        if (out) *out = cur;
        return false;
    }
    if (cur.fp.h[0] != fp.h[0] || cur.fp.h[1] != fp.h[1]) {
        s_cpy(why, "The disk changed after it was inspected. Nothing was written; look at it again.", cap);
        if (out) *out = cur;
        return false;
    }
    if (!CanRepairState(cur.state)) {
        s_cpy(why, cur.state == HEALTHY ? "This partition table does not need a repair." :
                   cur.state == NOT_GPT ? "This disk does not have a GPT partition table to repair." :
                   cur.state == BOTH_DAMAGED ? "Both copies of the partition table are damaged; nothing can be used to repair the other copy." :
                   "This partition table cannot be repaired here.", cap);
        if (out) *out = cur;
        return false;
    }
    if (!cur.repairable) {
        s_cpy(why, cur.reason[0] ? cur.reason : "This partition table cannot be repaired safely.", cap);
        if (out) *out = cur;
        return false;
    }
    const uint32_t ss = d->sector_size;
    const uint64_t bytes = (uint64_t)cur.nentries * cur.esize;
    // 1. the damaged copy's entries, from the good copy
    for (uint32_t sec = 0; sec < cur.damaged_entries_sectors; sec++) {
        if (!read1(d, cur.good_entries_lba + sec, g_sec)) {
            s_cpy(why, "The good copy could not be read while repairing. Nothing else was written.", cap);
            if (out) *out = cur;
            return false;
        }
        uint64_t left = bytes > (uint64_t)sec * ss ? bytes - (uint64_t)sec * ss : 0;
        uint32_t use = left > ss ? ss : (uint32_t)left;
        mem_clear(g_out, ss);
        mem_copy(g_out, g_sec, use);
        if (!safe_write(d, &cur, cur.damaged_entries_lba + sec, 1, g_out, why, cap)) {
            if (out) *out = cur;
            return false;
        }
    }
    if (!d->flush(d->ctx)) {
        s_cpy(why, "Flushing the repaired entries failed. The good copy was not touched.", cap);
        if (out) *out = cur;
        return false;
    }
    // 2. the damaged header, fields taken from the good header with the positions swapped
    if (!read1(d, cur.good_header_lba, g_hdr)) {
        s_cpy(why, "The good header could not be read while repairing.", cap);
        if (out) *out = cur;
        return false;
    }
    uint32_t hsize = rd32(g_hdr + 12);
    if (hsize < 92 || hsize > ss) {
        s_cpy(why, "The good header has an invalid size.", cap);
        if (out) *out = cur;
        return false;
    }
    mem_clear(g_out, ss);
    mem_copy(g_out, g_hdr, hsize);
    mem_copy(g_exp, g_out, ss);
    wr64(g_exp + 24, cur.damaged_header_lba);
    wr64(g_exp + 32, cur.good_header_lba);
    wr64(g_exp + 72, cur.damaged_entries_lba);
    wr32(g_exp + 16, 0);
    uint32_t hc = Crc32(g_exp, hsize);
    wr32(g_exp + 16, hc);
    if (!safe_write(d, &cur, cur.damaged_header_lba, 1, g_exp, why, cap)) {
        if (out) *out = cur;
        return false;
    }
    if (!d->flush(d->ctx)) {
        s_cpy(why, "Flushing the repaired header failed. The good copy was not touched.", cap);
        if (out) *out = cur;
        return false;
    }
    // 3. read back and compare
    for (uint32_t sec = 0; sec < cur.damaged_entries_sectors; sec++) {
        if (!read1(d, cur.good_entries_lba + sec, g_sec) || !read1(d, cur.damaged_entries_lba + sec, g_sec2)) {
            s_cpy(why, "Reading back the repaired entries failed.", cap);
            if (out) *out = cur;
            return false;
        }
        uint64_t left = bytes > (uint64_t)sec * ss ? bytes - (uint64_t)sec * ss : 0;
        uint32_t use = left > ss ? ss : (uint32_t)left;
        mem_clear(g_out, ss);
        mem_copy(g_out, g_sec, use);
        if (!mem_same(g_out, g_sec2, ss)) {
            s_cpy(why, "The repaired entries did not read back the same.", cap);
            if (out) *out = cur;
            return false;
        }
    }
    if (!read1(d, cur.damaged_header_lba, g_sec2)) {
        s_cpy(why, "Reading back the repaired header failed.", cap);
        if (out) *out = cur;
        return false;
    }
    if (!mem_same(g_exp, g_sec2, ss)) {
        s_cpy(why, "The repaired header did not read back the same.", cap);
        if (out) *out = cur;
        return false;
    }
    static Info post;
    inspect_impl(d, &post);
    if (post.state != HEALTHY) {
        s_cpy(why, "The partition table did not check out after the repair.", cap);
        if (out) *out = post;
        return false;
    }
    if (out) *out = post;
    return true;
}

static volatile int g_gp_busy = 0;
static bool gp_lock(const Dev* d) {
    int e = 0;
    if (__atomic_compare_exchange_n(&g_gp_busy, &e, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
    uint64_t t0 = (d && d->now_ms) ? d->now_ms(d->ctx) : 0;
    for (;;) {
        if (d && d->wait) d->wait(d->ctx);
        else { for (int i = 0; i < 200; i++) __asm__ __volatile__("pause"); }
        e = 0;
        if (__atomic_compare_exchange_n(&g_gp_busy, &e, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
        if (d && d->now_ms) {
            uint64_t now = d->now_ms(d->ctx);
            if (now >= t0 && now - t0 >= 30000ull) return false;
        }
    }
}
static void gp_unlock() { __atomic_store_n(&g_gp_busy, 0, __ATOMIC_RELEASE); }

void Inspect(const Dev* d, Info* out) {
    if (!gp_lock(d)) {
        if (out) {
            for (uint32_t i = 0; i < sizeof(*out); i++) ((uint8_t*)out)[i] = 0;
            out->state = READ_ERROR;
            s_cpy(out->reason, "the disk is busy", (int)sizeof(out->reason));
        }
        return;
    }
    inspect_impl(d, out);
    gp_unlock();
}

bool Repair(const Dev* d, const Fingerprint& fp, Info* out, char* why, int cap) {
    if (why && cap > 0) why[0] = 0;
    if (!gp_lock(d)) {
        s_cpy(why, "the disk is busy", cap);
        if (out) {
            for (uint32_t i = 0; i < sizeof(*out); i++) ((uint8_t*)out)[i] = 0;
            out->state = READ_ERROR;
            s_cpy(out->reason, "the disk is busy", (int)sizeof(out->reason));
        }
        return false;
    }
    bool ok = repair_impl(d, fp, out, why, cap);
    gp_unlock();
    return ok;
}

}  // namespace GptRepair
// end of file.
