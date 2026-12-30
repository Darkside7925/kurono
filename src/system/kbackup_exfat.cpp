// the exFAT backend for backup targets, so a big USB stick can be used as it is. only the backup
// folder is touched, writes stay inside the partition and backup window, files are one contiguous
// NoFatChain run, and the allocation bitmap is flushed on close.
#include "kbackup_exfat.h"
#include "../drivers/blockdev.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"

namespace BkEx {

namespace {

constexpr uint32_t DIR_CONTIG = 0x80000000u;   // handle bit: a NoFatChain directory
constexpr uint32_t EOC = 0xFFFFFFFFu;

uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
void wr16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
void wr32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
void wr64(uint8_t* p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void scpy(char* d, const char* s, int cap) { int i = 0; for (; s && s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }

struct Gate {
    bool held = false, ok = true;
    explicit Gate(bool nvme) { if (nvme) { held = DiskLog::IoGateTake(); ok = held; } }
    ~Gate() { if (held) DiskLog::IoGateGive(); }
};

bool in_part(const BkVol::Vol* v, uint64_t off, uint64_t len) {
    return len && off >= v->part_off && off + len > off && off + len <= v->part_off + v->part_len;
}

bool io_rd(BkVol::Vol* v, uint64_t off, uint32_t len, void* buf) {
    if (!in_part(v, off, len)) { v->failed = true; return false; }
    Gate g(v->nvme);
    if (!g.ok) { v->failed = true; return false; }
    bool ok = false;
    for (int t = 0; t < 3 && !ok; t++) ok = BlockDev::ReadBytes(v->dev, off, len, buf);
    if (!ok) v->failed = true;
    return ok;
}

bool io_wr(BkVol::Vol* v, uint64_t off, uint32_t len, const void* buf) {
    if (!v->writable || !in_part(v, off, len)) { v->failed = true; return false; }
    Gate g(v->nvme);
    if (!g.ok) { v->failed = true; return false; }
    bool ok = BlockDev::WriteBytes(v->dev, off, len, buf);
    if (ok) v->bytes_written += len; else v->failed = true;
    return ok;
}

bool clus_ok(const BkVol::Vol* v, uint32_t c) { return c >= 2 && (uint64_t)(c - 2) < v->total_clus; }
uint64_t clus_off(const BkVol::Vol* v, uint32_t c) { return v->ex_heap_off + (uint64_t)(c - 2) * v->clus; }

bool fat_ent(BkVol::Vol* v, uint32_t c, uint32_t* out) {
    uint8_t b[4];
    if (!clus_ok(v, c) || !io_rd(v, v->ex_fat_off + (uint64_t)c * 4, 4, b)) return false;
    *out = rd32(b);
    return true;
}
bool fat_set(BkVol::Vol* v, uint32_t c, uint32_t val) {
    uint8_t b[4]; wr32(b, val);
    for (uint32_t f = 0; f < v->ex_nfat; f++)
        if (!io_wr(v, v->ex_fat_off + (uint64_t)f * v->ex_fat_len + (uint64_t)c * 4, 4, b)) return false;
    return true;
}

// names
void from83(const char* n, char* out) {
    int o = 0;
    for (int i = 0; i < 8 && n[i] != ' '; i++) out[o++] = n[i];
    if (n[8] != ' ') {
        out[o++] = '.';
        for (int i = 8; i < 11 && n[i] != ' '; i++) out[o++] = n[i];
    }
    out[o] = 0;
}
// the API also receives 11-char space padded 8.3 names from the FAT32 callers
void norm_name(const char* in, char* out, int cap) {
    if (slen(in) == 11) {
        bool dot = false, sp = false;
        for (int i = 0; i < 11; i++) { if (in[i] == '.') dot = true; if (in[i] == ' ') sp = true; }
        if (!dot && sp) { char d[13]; from83(in, d); scpy(out, d, cap); return; }
    }
    scpy(out, in, cap);
}
int utf16_of(const char* s, uint16_t* out, int max) {
    int n = 0;
    for (int i = 0; s[i] && n < max; ) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp; int len;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else { i++; continue; }
        bool ok = true;
        for (int k = 1; k < len; k++) {
            uint8_t cc = (uint8_t)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { i++; continue; }
        i += len;
        if (cp >= 0x10000) {
            if (n + 1 >= max) break;
            cp -= 0x10000;
            out[n++] = (uint16_t)(0xD800 + (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else out[n++] = (uint16_t)cp;
    }
    return n;
}
void utf8_of(const uint16_t* in, int n, char* out, int cap) {
    int o = 0;
    for (int i = 0; i < n && o < cap - 1; i++) {
        uint32_t c = in[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00); i++;
        }
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { if (o + 2 > cap - 1) break; out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { if (o + 3 > cap - 1) break; out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else { if (o + 4 > cap - 1) break; out[o++] = (char)(0xF0 | (c >> 18)); out[o++] = (char)(0x80 | ((c >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = 0;
}
// the table stores 0 for identity (the kernel's convention), so a zero entry maps
// the character to itself.
uint16_t upc(const BkVol::Vol* v, uint16_t c) {
    if (!v->ex_upcase) return c;
    uint16_t u = v->ex_upcase[c];
    return u ? u : c;
}
uint16_t name_hash(const BkVol::Vol* v, const uint16_t* n, int len) {
    uint16_t h = 0;
    for (int i = 0; i < len; i++) {
        uint16_t c = upc(v, n[i]);
        // the spec hashes the bytes of the upcased unit, low byte first, with a
        // 16-bit rotate right between each byte (as exfatprogs does).
        h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c & 0xFF));
        h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c >> 8));
    }
    return h;
}

// the allocation bitmap
bool b_used(const BkVol::Vol* v, uint32_t c) {
    uint32_t i = c - 2;
    if (i / 8 >= v->ex_bitmap_len) return true;
    return (v->ex_bitmap[i / 8] & (1u << (i % 8))) != 0;
}
void b_set(BkVol::Vol* v, uint32_t c) { uint32_t i = c - 2; if (i / 8 < v->ex_bitmap_len) { v->ex_bitmap[i / 8] |= (uint8_t)(1u << (i % 8)); v->ex_bitmap_dirty = true; } }
void b_clear(BkVol::Vol* v, uint32_t c) { uint32_t i = c - 2; if (i / 8 < v->ex_bitmap_len) { v->ex_bitmap[i / 8] &= (uint8_t)~(1u << (i % 8)); v->ex_bitmap_dirty = true; } }

bool alloc_run(BkVol::Vol* v, uint32_t n, uint32_t* first) {
    *first = 0;
    if (!n) return true;
    uint32_t run = 0, start = 0;
    for (uint32_t c = 2; c < v->total_clus + 2; c++) {
        if (!b_used(v, c)) {
            if (!run) start = c;
            if (++run == n) {
                for (uint32_t k = 0; k < n; k++) b_set(v, start + k);
                v->ex_hint = start + n;
                *first = start;
                return true;
            }
        } else run = 0;
    }
    return false;
}
void free_run(BkVol::Vol* v, uint32_t first, uint32_t n) {
    for (uint32_t k = 0; k < n; k++) { if (clus_ok(v, first + k)) b_clear(v, first + k); if (first + k < v->ex_hint) v->ex_hint = first + k; }
}

// directory cursor
struct Cur {
    BkVol::Vol* v;
    uint32_t first, cur, off, nclus;
    bool contig, loaded;
};
bool cur_load(Cur* c, uint32_t cl) {
    if (!clus_ok(c->v, cl)) return false;
    if (!io_rd(c->v, clus_off(c->v, cl), c->v->clus, c->v->dirbuf)) return false;
    c->cur = cl; c->off = 0; c->loaded = true; c->nclus++;
    return true;
}
bool cur_begin(Cur* c, BkVol::Vol* v, uint32_t first, bool contig) {
    c->v = v; c->first = first; c->cur = 0; c->off = 0; c->nclus = 0; c->contig = contig; c->loaded = false;
    return cur_load(c, first);
}
bool cur_next(Cur* c, uint8_t e[32]) {
    if (!c->loaded) return false;
    for (int k = 0; k < 32; k++) e[k] = c->v->dirbuf[c->off + k];
    c->off += 32;
    if (c->off >= c->v->clus) {
        uint32_t nx;
        if (c->contig) nx = c->cur + 1;
        else if (!fat_ent(c->v, c->cur, &nx)) { c->loaded = false; return true; }
        if (!clus_ok(c->v, nx) || !cur_load(c, nx)) c->loaded = false;
    }
    return true;
}

struct Hit {
    bool found;
    uint16_t attr;
    uint8_t flags, nlen, sec;
    uint32_t first, set_c, set_o;
    uint64_t dlen;
    uint16_t name[256];
    int nchars;
};

// read the secondary entries of the set whose file entry is `e` and fill `h`
bool parse_set(Cur* c, const uint8_t e[32], Hit* h) {
    uint32_t sec = e[1];
    if (sec < 1 || sec > 18) return false;
    uint8_t set[20][32];
    for (int k = 0; k < 32; k++) set[0][k] = e[k];
    for (uint32_t i = 0; i < sec; i++) if (!cur_next(c, set[1 + i])) return false;
    const uint8_t* st = set[1];
    if ((st[0] & 0x7F) != 0x40) return false;
    h->attr = rd16(set[0] + 4);
    h->flags = st[1];
    h->nlen = st[3];
    h->sec = (uint8_t)sec;
    h->first = rd32(st + 20);
    h->dlen = rd64(st + 24);
    h->nchars = 0;
    for (uint32_t i = 2; i <= sec; i++) {
        const uint8_t* ne = set[i];
        if ((ne[0] & 0x7F) != 0x41) continue;
        for (int k = 0; k < 15 && h->nchars < 255; k++) h->name[h->nchars++] = rd16(ne + 2 + 2 * k);
    }
    if (h->nchars > h->nlen) h->nchars = h->nlen;
    return true;
}

// find a file entry set by name in a directory. dir is a handle (bit31 = NoFatChain).
int dir_find(BkVol::Vol* v, uint32_t dir, const char* qname, Hit* h) {
    h->found = false;
    char nm[64]; norm_name(qname, nm, sizeof(nm));
    uint16_t q[256];
    int qn = utf16_of(nm, q, 255);
    if (qn <= 0) return 1;
    for (int i = 0; i < qn; i++) q[i] = upc(v, q[i]);
    Cur c;
    if (!cur_begin(&c, v, dir & ~DIR_CONTIG, (dir & DIR_CONTIG) != 0)) return -1;
    uint8_t e[32];
    while (cur_next(&c, e)) {
        if (e[0] == 0) break;
        if (!(e[0] & 0x80)) continue;
        if (e[0] != 0x85) continue;
        uint32_t sc = c.cur, so = c.off - 32;
        Hit t;
        if (!parse_set(&c, e, &t)) continue;
        bool same = t.nchars == qn;
        for (int i = 0; same && i < qn; i++) if (upc(v, t.name[i]) != q[i]) same = false;
        if (same) {
            t.found = true; t.set_c = sc; t.set_o = so;
            *h = t;
            return 0;
        }
    }
    return 1;
}

bool dir_first(BkVol::Vol* v, uint32_t dir, Hit* h) {
    Cur c;
    if (!cur_begin(&c, v, dir & ~DIR_CONTIG, (dir & DIR_CONTIG) != 0)) return false;
    uint8_t e[32];
    while (cur_next(&c, e)) {
        if (e[0] == 0) return false;
        if (!(e[0] & 0x80) || e[0] != 0x85) continue;
        uint32_t sc = c.cur, so = c.off - 32;
        Hit t;
        if (!parse_set(&c, e, &t)) continue;
        t.found = true; t.set_c = sc; t.set_o = so;
        *h = t;
        return true;
    }
    return false;
}

bool set_write(BkVol::Vol* v, uint32_t sc, uint32_t so, const char* name, uint16_t attr,
               uint32_t first, uint64_t size, bool contig);

// a run of `need` free slots; grows the directory by one cluster when it is full
bool find_run(BkVol::Vol* v, uint32_t dir, uint32_t need, uint32_t* sc, uint32_t* so) {
    uint32_t first = dir & ~DIR_CONTIG;
    bool contig = (dir & DIR_CONTIG) != 0;
    uint32_t c = first, last = 0, nclus = 0;
    for (uint32_t guard = 0; guard < 65536 && clus_ok(v, c); guard++) {
        if (!io_rd(v, clus_off(v, c), v->clus, v->dirbuf)) return false;
        last = c; nclus++;
        for (uint32_t o = 0; o + need * 32 <= v->clus; o += 32) {
            bool ok = true;
            for (uint32_t k = 0; k < need && ok; k++) {
                uint8_t t = v->dirbuf[o + k * 32];
                if (t != 0 && (t & 0x80)) ok = false;
            }
            if (ok) { *sc = c; *so = o; return true; }
        }
        uint32_t nx;
        if (contig) nx = c + 1;
        else if (!fat_ent(v, c, &nx)) return false;
        if (!clus_ok(v, nx)) break;
        c = nx;
    }
    if (!last) return false;
    uint32_t ext = 0;
    if (contig) {
        // a NoFatChain directory can only grow into the next free cluster
        ext = last + 1;
        if (!clus_ok(v, ext) || b_used(v, ext)) return false;
        b_set(v, ext);
    } else {
        if (!alloc_run(v, 1, &ext)) return false;
        if (!fat_set(v, ext, EOC) || !fat_set(v, last, ext)) return false;
    }
    for (uint32_t k = 0; k < v->clus; k++) v->dirbuf[k] = 0;
    if (!io_wr(v, clus_off(v, ext), v->clus, v->dirbuf)) return false;
    nclus++;
    // keep the directory's stream size right, when its entry set is known
    for (int i = 0; i < 8; i++) {
        BkVol::Vol::ExDir& d = v->ex_dir[i];
        if (!d.valid || d.first != first) continue;
        d.alloc = nclus * v->clus;
        if (!set_write(v, d.set_c, d.set_o, d.name, d.attr, d.first, d.alloc, contig)) return false;
        break;
    }
    *sc = ext; *so = 0;
    return true;
}

bool slot_patch(BkVol::Vol* v, uint32_t c, uint32_t o, const uint8_t e[32]) {
    if (!io_rd(v, clus_off(v, c), v->clus, v->dirbuf)) return false;
    for (int k = 0; k < 32; k++) v->dirbuf[o + k] = e[k];
    return io_wr(v, clus_off(v, c), v->clus, v->dirbuf);
}
bool slot_type_clear(BkVol::Vol* v, uint32_t c, uint32_t o) {
    if (!io_rd(v, clus_off(v, c), v->clus, v->dirbuf)) return false;
    v->dirbuf[o] &= 0x7F;
    return io_wr(v, clus_off(v, c), v->clus, v->dirbuf);
}

// write one complete entry set (file entry, stream, name entries) at reserved slots
bool set_write(BkVol::Vol* v, uint32_t sc, uint32_t so, const char* name, uint16_t attr,
               uint32_t first, uint64_t size, bool contig) {
    uint16_t u[256];
    int n = utf16_of(name, u, 255);
    if (n <= 0) return false;
    uint32_t names = ((uint32_t)n + 14) / 15;
    uint32_t sec = 1 + names;
    if (sec > 18) return false;
    uint8_t set[20][32];
    for (uint32_t i = 0; i < 20; i++) for (int k = 0; k < 32; k++) set[i][k] = 0;
    // the file entry
    set[0][0] = 0x85;
    set[0][1] = (uint8_t)sec;
    wr16(set[0] + 4, attr);
    uint32_t d = ((uint32_t)(2026 - 1980) << 25) | (1u << 21) | (1u << 16);
    wr32(set[0] + 8, d); wr32(set[0] + 12, d); wr32(set[0] + 16, d);
    // the stream extension
    set[1][0] = 0xC0;
    set[1][1] = (uint8_t)(0x01 | (contig ? 0x02 : 0));   // AllocationPossible | NoFatChain
    set[1][3] = (uint8_t)n;
    wr16(set[1] + 4, name_hash(v, u, n));
    wr64(set[1] + 8, size);
    wr32(set[1] + 20, first);
    wr64(set[1] + 24, size);
    // the name entries
    for (uint32_t i = 0; i < names; i++) {
        uint8_t* ne = set[2 + i];
        ne[0] = 0xC1;
        for (int k = 0; k < 15; k++) {
            int at = (int)(i * 15 + k);
            uint16_t ch = at < n ? u[at] : 0x0000;
            wr16(ne + 2 + 2 * k, ch);
        }
    }
    // the set checksum, skipping the checksum field itself
    uint16_t sum = 0;
    for (uint32_t i = 0; i <= sec; i++) {
        for (int k = 0; k < 32; k++) {
            if (i == 0 && (k == 2 || k == 3)) continue;
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + set[i][k]);
        }
    }
    wr16(set[0] + 2, sum);
    for (uint32_t i = 0; i <= sec; i++) if (!slot_patch(v, sc, so + i * 32, set[i])) return false;
    return true;
}

void cache_dir(BkVol::Vol* v, const Hit& h, const char* name) {
    int slot = 0;
    for (int i = 0; i < 8; i++) {
        if (v->ex_dir[i].valid && v->ex_dir[i].first == h.first) { slot = i; break; }
        if (!v->ex_dir[i].valid) { slot = i; break; }
    }
    BkVol::Vol::ExDir& d = v->ex_dir[slot];
    d.valid = true; d.first = h.first; d.set_c = h.set_c; d.set_o = h.set_o;
    d.alloc = (uint32_t)h.dlen; d.attr = h.attr;
    scpy(d.name, name, sizeof(d.name));
}

void cache_drop(BkVol::Vol* v, uint32_t first) {
    for (int i = 0; i < 8; i++) if (v->ex_dir[i].valid && v->ex_dir[i].first == first) v->ex_dir[i].valid = false;
}

// free the clusters of a file or directory
void free_clusters(BkVol::Vol* v, uint32_t first, uint64_t dlen, uint8_t flags) {
    if (!clus_ok(v, first)) return;
    if (flags & 0x02) {
        uint32_t n = dlen ? (uint32_t)((dlen + v->clus - 1) / v->clus) : 1;
        if (n == 0 || n > v->total_clus) n = 1;
        free_run(v, first, n);
        return;
    }
    uint32_t c = first;
    for (uint32_t guard = 0; guard < 65536 && clus_ok(v, c); guard++) {
        uint32_t nx;
        if (!fat_ent(v, c, &nx)) { b_clear(v, c); return; }
        b_clear(v, c);
        if (!clus_ok(v, nx)) break;
        c = nx;
    }
}
void free_dir_chain(BkVol::Vol* v, uint32_t first, uint8_t flags, uint64_t dlen) {
    if (flags & 0x02) { free_clusters(v, first, dlen, flags); return; }
    free_clusters(v, first, 0, 0);
}

// delete every live entry of a directory (recursively) and free their clusters
bool clear_entries(BkVol::Vol* v, uint32_t dir, int depth) {
    if (depth > 8) return false;
    for (uint32_t guard = 0; guard < 4096; guard++) {
        Hit h;
        if (!dir_first(v, dir, &h)) return true;
        if (h.attr & 0x10) {
            uint32_t sub = h.first | ((h.flags & 0x02) ? DIR_CONTIG : 0);
            if (!clear_entries(v, sub, depth + 1)) return false;
            free_dir_chain(v, h.first, h.flags, h.dlen);
        } else free_clusters(v, h.first, h.dlen, h.flags);
        for (uint32_t i = 0; i <= (uint32_t)h.sec; i++)
            if (!slot_type_clear(v, h.set_c, h.set_o + i * 32)) return false;
        cache_drop(v, h.first);
    }
    return false;
}

// write bytes at an offset of a stream (contiguous or FAT chained)
bool wr_stream(BkVol::Vol* v, uint32_t first, uint64_t off, const void* data, uint32_t len, bool contig) {
    const uint8_t* p = (const uint8_t*)data;
    while (len) {
        uint32_t ci = (uint32_t)(off / v->clus);
        uint32_t in = (uint32_t)(off % v->clus);
        uint32_t n = v->clus - in < len ? v->clus - in : len;
        uint32_t c;
        if (contig) c = first + ci;
        else {
            c = first;
            for (uint32_t i = 0; i < ci; i++) { uint32_t nx; if (!fat_ent(v, c, &nx) || !clus_ok(v, nx)) return false; c = nx; }
        }
        if (!clus_ok(v, c) || !io_wr(v, clus_off(v, c) + in, n, p)) return false;
        p += n; off += n; len -= n;
    }
    return true;
}

bool rd_stream(BkVol::Vol* v, uint32_t first, uint64_t off, void* dst, uint32_t len, bool contig) {
    uint8_t* p = (uint8_t*)dst;
    while (len) {
        uint32_t ci = (uint32_t)(off / v->clus);
        uint32_t in = (uint32_t)(off % v->clus);
        uint32_t n = v->clus - in < len ? v->clus - in : len;
        uint32_t c;
        if (contig) c = first + ci;
        else {
            c = first;
            for (uint32_t i = 0; i < ci; i++) { uint32_t nx; if (!fat_ent(v, c, &nx) || !clus_ok(v, nx)) return false; c = nx; }
        }
        if (!clus_ok(v, c) || !io_rd(v, clus_off(v, c) + in, n, p)) return false;
        p += n; off += n; len -= n;
    }
    return true;
}

// find a metadata entry (0x81 bitmap, 0x82 upcase) in the root directory. Those
// entries carry their own first cluster / data length (no stream extension) and
// their clusters are FAT chained.
bool find_meta(BkVol::Vol* v, uint8_t type, uint32_t* first, uint64_t* dlen, uint8_t* flags, uint32_t* ck) {
    Cur c;
    if (!cur_begin(&c, v, v->root, false)) return false;
    uint8_t e[32];
    while (cur_next(&c, e)) {
        if (e[0] == 0) break;
        if (!(e[0] & 0x80) || (e[0] & 0x7F) != (type & 0x7F)) continue;
        if (ck) *ck = rd32(e + 4);
        *flags = 0;
        *first = rd32(e + 20);
        *dlen = rd64(e + 24);
        return true;
    }
    return false;
}

}  // namespace

bool IsExfat(int dev, uint64_t start_lba, uint64_t sectors, uint32_t* total_sectors_out) {
    (void)sectors;
    BlockDevice* d = BlockDev::Get(dev);
    if (!d) return false;
    uint32_t ssz = d->sector_size ? d->sector_size : 512;
    uint8_t* b = (uint8_t*)PMM::AllocBytes(ssz < 4096 ? 4096 : ssz);
    if (!b) return false;
    bool ok = BlockDev::Read(dev, start_lba, 1, b);
    if (ok) {
        ok = b[3] == 'E' && b[4] == 'X' && b[5] == 'F' && b[6] == 'A' && b[7] == 'T' &&
             b[8] == ' ' && b[9] == ' ' && b[10] == ' ' &&
             b[510] == 0x55 && b[511] == 0xAA && b[108] >= 9 && b[108] <= 12 && b[109] <= 25;
        if (ok && total_sectors_out) *total_sectors_out = (uint32_t)rd64(b + 72);
    }
    PMM::FreeBytes(b, ssz < 4096 ? 4096 : ssz);
    return ok;
}

bool Open(BkVol::Vol* v) {
    uint8_t bs[512];
    if (!io_rd(v, v->part_off, 512, bs)) return false;
    if (!(bs[3] == 'E' && bs[4] == 'X' && bs[5] == 'F' && bs[6] == 'A' && bs[7] == 'T')) return false;
    uint32_t bps = 1u << bs[108];
    uint32_t spc = 1u << bs[109];
    if (bps < 512 || bps > 4096 || spc == 0) return false;
    uint32_t clus = bps * spc;
    if (clus > (1u << 20)) return false;      // the driver keeps one cluster in memory
    uint32_t fat_off_s = rd32(bs + 80), fat_len_s = rd32(bs + 84);
    uint32_t heap_s = rd32(bs + 88), count = rd32(bs + 92);
    uint32_t root = rd32(bs + 96);
    uint32_t nfat = bs[110];
    if (!count || !root || nfat == 0 || nfat > 2 || !fat_off_s || !fat_len_s) return false;
    uint64_t heap_off = v->part_off + (uint64_t)heap_s * bps;
    if (heap_off + (uint64_t)count * clus > v->part_off + v->part_len) return false;
    if (v->part_off + (uint64_t)(fat_off_s + fat_len_s) * bps > v->part_off + v->part_len) return false;
    v->exfat = true;
    v->bps = bps; v->spc = spc; v->clus = clus;
    v->ex_heap_off = heap_off;
    v->ex_fat_off = v->part_off + (uint64_t)fat_off_s * bps;
    v->ex_fat_len = (uint64_t)fat_len_s * bps;
    v->ex_nfat = nfat;
    v->total_clus = count;
    v->root = root;
    v->ex_hint = 2;
    for (int i = 0; i < 8; i++) v->ex_dir[i].valid = false;
    v->dirbuf = (uint8_t*)PMM::AllocBytes(v->clus);
    v->io = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!v->dirbuf || !v->io) return false;
    // the allocation bitmap
    uint32_t bfirst = 0, bck = 0; uint64_t blen = 0; uint8_t bflags = 0;
    if (!find_meta(v, 0x81, &bfirst, &blen, &bflags, &bck)) return false;
    if (!blen || blen > (64u << 20) || !clus_ok(v, bfirst)) return false;
    v->ex_bitmap_len = (uint32_t)blen;
    v->ex_bitmap = (uint8_t*)PMM::AllocBytes(v->ex_bitmap_len);
    if (!v->ex_bitmap) return false;
    if (!rd_stream(v, bfirst, 0, v->ex_bitmap, v->ex_bitmap_len, (bflags & 0x02) != 0)) return false;
    v->ex_bitmap_first = bfirst;
    v->ex_bitmap_alloc = (uint32_t)blen;
    v->ex_bitmap_flags = bflags;
    // the upcase table
    uint32_t ufirst = 0; uint64_t ulen = 0; uint8_t uflags = 0;
    if (!find_meta(v, 0x82, &ufirst, &ulen, &uflags, &bck)) return false;
    if (!ulen || ulen > (256u << 10) || !clus_ok(v, ufirst)) return false;
    uint8_t* raw = (uint8_t*)PMM::AllocBytes((uint32_t)ulen);
    v->ex_upcase = (uint16_t*)PMM::AllocBytes(65536 * 2);
    if (!raw || !v->ex_upcase) { if (raw) PMM::FreeBytes(raw, (uint32_t)ulen); return false; }
    bool ok = rd_stream(v, ufirst, 0, raw, (uint32_t)ulen, (uflags & 0x02) != 0);
    if (ok) {
        // the compressed table (spec 7.2.5.1, the same walk as the kernel's
        // exfat_load_upcase_table): a value equal to the current index means
        // identity and advances it, 0xFFFF makes the next value a count of
        // identity code points, any other value is the mapping for this index.
        // identity stays 0 in the table, which is why upc() treats 0 that way.
        uint32_t units = (uint32_t)(ulen / 2), idx = 0;
        bool skip = false;
        for (uint32_t i = 0; i < units && idx <= 0xFFFF; i++) {
            uint16_t u = rd16(raw + 2 * i);
            if (skip) { idx += u; skip = false; }
            else if (u == (uint16_t)idx) idx++;
            else if (u == 0xFFFF) skip = true;
            else { v->ex_upcase[idx] = u; idx++; }
        }
        ok = idx >= 0xFFFF;    // a table that does not cover every unit is unusable
        if (!ok) memset(v->ex_upcase, 0, 65536 * 2);
    }
    PMM::FreeBytes(raw, (uint32_t)ulen);
    return ok;
}

void Close(BkVol::Vol* v) {
    if (!v->exfat) return;
    if (v->writable && v->ex_bitmap_dirty && v->ex_bitmap) {
        wr_stream(v, v->ex_bitmap_first, 0, v->ex_bitmap, v->ex_bitmap_len, (v->ex_bitmap_flags & 0x02) != 0);
        v->ex_bitmap_dirty = false;
    }
}

bool FreeSpace(BkVol::Vol* v, uint64_t* free_bytes, uint64_t* longest_run) {
    uint64_t fr = 0, run = 0, best = 0;
    for (uint32_t c = 2; c < v->total_clus + 2; c++) {
        if (!b_used(v, c)) { fr++; if (++run > best) best = run; } else run = 0;
    }
    if (free_bytes) *free_bytes = fr * v->clus;
    if (longest_run) *longest_run = best * v->clus;
    return true;
}

int Find(BkVol::Vol* v, uint32_t dir, const char* name, BkVol::Ent* out) {
    Hit h;
    int r = dir_find(v, dir, name, &h);
    if (r != 0) return r;
    if (h.attr & 0x10) {
        char rn[64];
        utf8_of(h.name, h.nchars, rn, sizeof(rn));
        cache_dir(v, h, rn);
        if (out) {
            out->name[0] = 0;
            scpy(out->real, rn, sizeof(out->real));
            out->attr = (uint8_t)h.attr;
            out->flags = h.flags;
            out->first = h.first | ((h.flags & 0x02) ? DIR_CONTIG : 0);
            out->size = (uint32_t)(h.dlen > 0xFFFFFFFFull ? 0xFFFFFFFFull : h.dlen);
            out->ent_c = h.set_c; out->ent_o = h.set_o;
        }
        return 0;
    }
    if (out) {
        out->name[0] = 0;
        utf8_of(h.name, h.nchars, out->real, sizeof(out->real));
        out->attr = (uint8_t)h.attr;
        out->flags = h.flags;
        out->first = h.first;
        out->size = (uint32_t)(h.dlen > 0xFFFFFFFFull ? 0xFFFFFFFFull : h.dlen);
        out->ent_c = h.set_c; out->ent_o = h.set_o;
    }
    return 0;
}

int List(BkVol::Vol* v, uint32_t dir, BkVol::Ent* out, int max) {
    Cur c;
    if (!cur_begin(&c, v, dir & ~DIR_CONTIG, (dir & DIR_CONTIG) != 0)) return -1;
    int n = 0;
    uint8_t e[32];
    while (cur_next(&c, e)) {
        if (e[0] == 0) return n;
        if (!(e[0] & 0x80) || e[0] != 0x85) continue;
        uint32_t sc = c.cur, so = c.off - 32;
        Hit h;
        if (!parse_set(&c, e, &h)) continue;
        if (n >= max) return -3;
        BkVol::Ent& t = out[n++];
        t.name[0] = 0;
        utf8_of(h.name, h.nchars, t.real, sizeof(t.real));
        t.attr = (uint8_t)h.attr;
        t.flags = h.flags;
        t.first = (h.attr & 0x10) ? (h.first | ((h.flags & 0x02) ? DIR_CONTIG : 0)) : h.first;
        t.size = (uint32_t)(h.dlen > 0xFFFFFFFFull ? 0xFFFFFFFFull : h.dlen);
        t.ent_c = sc; t.ent_o = so;
    }
    return n;
}

int MkDir(BkVol::Vol* v, uint32_t parent, const char* name, uint32_t* first) {
    Hit h;
    int r = dir_find(v, parent, name, &h);
    if (r < 0) return -1;
    if (r == 0) { if (!(h.attr & 0x10)) return -9; if (first) *first = h.first | ((h.flags & 0x02) ? DIR_CONTIG : 0); return 0; }
    char nm[64]; norm_name(name, nm, sizeof(nm));
    uint16_t u[256];
    uint32_t need = 1 + 1 + ((uint32_t)utf16_of(nm, u, 255) + 14) / 15;
    uint32_t sc, so;
    if (!find_run(v, parent, need, &sc, &so)) return -6;
    uint32_t cl = 0;
    if (!alloc_run(v, 1, &cl)) return -6;
    for (uint32_t k = 0; k < v->clus; k++) v->dirbuf[k] = 0;
    if (!io_wr(v, clus_off(v, cl), v->clus, v->dirbuf)) return -1;
    if (!fat_set(v, cl, EOC)) return -1;
    if (!set_write(v, sc, so, nm, 0x10, cl, v->clus, false)) return -1;
    Hit nh;
    nh.found = true; nh.attr = 0x10; nh.flags = 0; nh.first = cl; nh.dlen = v->clus;
    nh.set_c = sc; nh.set_o = so; nh.nchars = 0;
    cache_dir(v, nh, nm);
    if (first) *first = cl;
    return 0;
}

int Remove(BkVol::Vol* v, uint32_t dir, const char* name) {
    Hit h;
    int r = dir_find(v, dir, name, &h);
    if (r < 0) return -1;
    if (r == 1) return 1;
    if (h.attr & 0x10) {
        uint32_t sub = h.first | ((h.flags & 0x02) ? DIR_CONTIG : 0);
        if (!clear_entries(v, sub, 0)) return -1;
        free_dir_chain(v, h.first, h.flags, h.dlen);
    } else free_clusters(v, h.first, h.dlen, h.flags);
    for (uint32_t i = 0; i <= (uint32_t)h.sec; i++) if (!slot_type_clear(v, h.set_c, h.set_o + i * 32)) return -1;
    cache_drop(v, h.first);
    return 0;
}

int Rename(BkVol::Vol* v, uint32_t dir, const char* from, const char* to) {
    Hit h, t;
    int r = dir_find(v, dir, to, &t);
    if (r < 0) return -1;
    if (r == 0) return 7;
    r = dir_find(v, dir, from, &h);
    if (r < 0) return -1;
    if (r == 1) return 1;
    char nm[64]; norm_name(to, nm, sizeof(nm));
    for (uint32_t i = 0; i <= (uint32_t)h.sec; i++) if (!slot_type_clear(v, h.set_c, h.set_o + i * 32)) return -1;
    uint16_t u[256];
    uint32_t need = 1 + 1 + ((uint32_t)utf16_of(nm, u, 255) + 14) / 15;
    uint32_t sc, so;
    if (!find_run(v, dir, need, &sc, &so)) return -1;
    if (!set_write(v, sc, so, nm, h.attr, h.first, h.dlen, false)) return -1;
    if (h.attr & 0x10) {
        Hit nh = h; nh.set_c = sc; nh.set_o = so; nh.nchars = 0;
        cache_dir(v, nh, nm);
    }
    return 0;
}

bool WrOpen(BkVol::Vol* v, BkVol::Wr* w, uint32_t dir, const char* name, uint64_t expect) {
    memset(w, 0, sizeof(*w));
    char nm[64]; norm_name(name, nm, sizeof(nm));
    Hit h;
    int r = dir_find(v, dir, nm, &h);
    if (r < 0 || r == 0) return false;
    uint16_t u[256];
    int n = utf16_of(nm, u, 255);
    if (n <= 0) return false;
    uint32_t need = 1 + 1 + ((uint32_t)n + 14) / 15;
    uint32_t sc, so;
    if (!find_run(v, dir, need, &sc, &so)) return false;
    uint32_t nclus = expect ? (uint32_t)((expect + v->clus - 1) / v->clus) : 0;
    uint32_t first = 0;
    if (nclus && !alloc_run(v, nclus, &first)) return false;
    w->v = v; w->dir = dir; w->first = first; w->size = 0;
    w->buf = v->io; w->pend = 0; w->failed = false;
    w->exfat = true; w->ex_slot_c = sc; w->ex_slot_o = so; w->ex_alloc = nclus; w->ex_written = 0;
    scpy(w->real, nm, sizeof(w->real));
    return true;
}

bool WrAppend(BkVol::Wr* w, const void* data, uint32_t len) {
    if (w->failed) return false;
    const uint8_t* p = (const uint8_t*)data;
    while (len) {
        uint32_t room = BkVol::IOBYTES - w->pend;
        uint32_t n = len < room ? len : room;
        if (w->size + n > (uint64_t)w->ex_alloc * w->v->clus) { w->failed = true; return false; }
        for (uint32_t k = 0; k < n; k++) w->buf[w->pend + k] = p[k];
        w->pend += n; p += n; len -= n; w->size += n;
        if (w->pend == BkVol::IOBYTES) {
            if (!wr_stream(w->v, w->first, w->ex_written, w->buf, w->pend, true)) { w->failed = true; return false; }
            w->ex_written += w->pend; w->pend = 0;
        }
    }
    return true;
}

bool WrClose(BkVol::Wr* w) {
    BkVol::Vol* v = w->v;
    if (w->failed) { BkEx::WrAbort(w); return false; }
    if (w->size > (uint64_t)w->ex_alloc * v->clus) { w->failed = true; BkEx::WrAbort(w); return false; }
    if (w->pend) {
        if (!wr_stream(v, w->first, w->ex_written, w->buf, w->pend, true)) { w->failed = true; BkEx::WrAbort(w); return false; }
        w->ex_written += w->pend; w->pend = 0;
    }
    uint32_t used = w->size ? (uint32_t)((w->size + v->clus - 1) / v->clus) : 0;
    if (used < w->ex_alloc) free_run(v, w->first + used, w->ex_alloc - used);
    // an empty file has no cluster, so it must not carry NoFatChain: fsck.exfat
    // reports "empty, but has no Fat chain" and clears the bit.
    bool contig = w->size != 0;
    if (!set_write(v, w->ex_slot_c, w->ex_slot_o, w->real, 0x20, w->size ? w->first : 0, w->size, contig)) {
        w->failed = true; BkEx::WrAbort(w); return false;
    }
    return true;
}

void WrAbort(BkVol::Wr* w) {
    if (w->ex_alloc) free_run(w->v, w->first, w->ex_alloc);
    w->ex_alloc = 0; w->pend = 0; w->size = 0;
}

void RdOpen(BkVol::Rd* r, const BkVol::Ent* e) {
    r->first = e->first; r->size = e->size; r->idx = 0; r->cur = e->first;
    r->exfat = true; r->contig = (e->flags & 0x02) != 0;
}

bool RdAt(BkVol::Vol* v, BkVol::Rd* r, uint64_t off, void* dst, uint32_t len) {
    if (off + len > r->size) return false;
    if (!len) return true;
    return rd_stream(v, r->first, off, dst, len, r->contig);
}

}  // namespace BkEx

// end of file.
