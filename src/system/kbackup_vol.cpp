// kbackup_vol.cpp: see kbackup_vol.h.
#include "kbackup_vol.h"
#include "kbackup_exfat.h"
#include "../drivers/blockdev.h"
#include "../drivers/disklog.h"
#include "../drivers/serial.h"
#include "../kernel/pmm.h"
#include "../kernel/heap.h"

namespace BkVol {

namespace {

uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
void wr16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
void wr32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

// the nvme queues are shared with DiskLog's log flusher and root writers: take its gate
// around each raw call when the target is on that same controller
struct Gate {
    bool held = false, ok = true;
    explicit Gate(bool nvme) { if (nvme) { held = DiskLog::IoGateTake(); ok = held; } }
    ~Gate() { if (held) DiskLog::IoGateGive(); }
};

bool in_part(const Vol* v, uint64_t off, uint64_t len) {
    return len && off >= v->part_off && off + len > off && off + len <= v->part_off + v->part_len;
}

bool vio_rd(Vol* v, uint64_t off, uint32_t len, void* buf) {
    if (!in_part(v, off, len)) { v->failed = true; return false; }
    Gate g(v->nvme);
    if (!g.ok) { v->failed = true; return false; }
    bool ok = false;
    for (int t = 0; t < 3 && !ok; t++) ok = BlockDev::ReadBytes(v->dev, off, len, buf);
    if (!ok) v->failed = true;
    return ok;
}

// every byte this module writes goes through here: inside the partition, on a writable
// volume, nowhere else
bool vio_wr(Vol* v, uint64_t off, uint32_t len, const void* buf) {
    if (!v->writable || !in_part(v, off, len)) {
        SerialLogger::Log("[kbackup] REFUSED write outside the backup target off=");
        SerialLogger::LogHex64(off);
        SerialLogger::Log("\r\n");
        v->failed = true;
        return false;
    }
    Gate g(v->nvme);
    if (!g.ok) { v->failed = true; return false; }
    bool ok = BlockDev::WriteBytes(v->dev, off, len, buf);
    if (ok) v->bytes_written += len; else v->failed = true;
    return ok;
}

uint64_t clus_abs(const Vol* v, uint32_t c) { return v->data_off + (uint64_t)(c - 2) * v->clus; }
bool clus_ok(const Vol* v, uint32_t c) { return c >= 2 && c < v->total_clus + 2; }

bool win_flush(Vol* v) {
    if (!v->win_dirty) return true;
    for (uint32_t k = 0; k < v->nfats; k++)
        if (!vio_wr(v, v->fat_off + (uint64_t)k * v->fat_len + v->win_rel, v->win_span, v->win)) return false;
    v->win_dirty = false;
    return true;
}
bool win_load(Vol* v, uint32_t c) {
    uint64_t rel = ((uint64_t)c * 4u) & ~4095ull;
    if (rel >= v->fat_len) return false;
    if (v->win_rel == rel && v->win_span) return true;
    if (!win_flush(v)) return false;
    uint32_t span = 4096;
    if (rel + span > v->fat_len) span = (uint32_t)(v->fat_len - rel);
    if (!vio_rd(v, v->fat_off + rel, span, v->win)) { v->win_rel = ~0ull; v->win_span = 0; return false; }
    v->win_rel = rel; v->win_span = span;
    return true;
}
bool fat_get(Vol* v, uint32_t c, uint32_t* out) {
    if (!win_load(v, c)) return false;
    *out = rd32(v->win + ((uint64_t)c * 4u - v->win_rel)) & 0x0FFFFFFFu;
    return true;
}
bool fat_set(Vol* v, uint32_t c, uint32_t val) {
    if (!v->writable || !win_load(v, c)) return false;
    uint8_t* p = v->win + ((uint64_t)c * 4u - v->win_rel);
    wr32(p, (rd32(p) & 0xF0000000u) | (val & 0x0FFFFFFFu));
    v->win_dirty = true;
    return true;
}

uint32_t alloc1(Vol* v) {
    for (int pass = 0; pass < 2; pass++) {
        uint32_t from = pass == 0 ? (v->hint >= 2 ? v->hint : 2) : 2;
        uint32_t to = pass == 0 ? v->total_clus + 2 : (v->hint >= 2 ? v->hint : v->total_clus + 2);
        if (to > v->total_clus + 2) to = v->total_clus + 2;
        for (uint32_t c = from; c < to; c++) {
            uint32_t val = 1;
            if (!fat_get(v, c, &val)) return 0;
            if (val == 0) {
                if (!fat_set(v, c, 0x0FFFFFFFu)) return 0;
                v->hint = c + 1;
                return c;
            }
        }
    }
    return 0;
}

bool free_chain(Vol* v, uint32_t first) {
    uint32_t c = first;
    for (uint32_t guard = 0; guard < v->total_clus + 4 && clus_ok(v, c); guard++) {
        uint32_t nx = 0x0FFFFFFFu;
        if (!fat_get(v, c, &nx) || !fat_set(v, c, 0)) return false;
        if (c < v->hint) v->hint = c;
        c = nx;
    }
    return true;
}

struct Slot { bool have; uint32_t c, o; uint32_t last_c; };

// an 8.3 name is exactly 11 bytes, space padded. callers may pass a short C string
// ("EFI"), so pad it into a full 11-byte name here; reading 11 bytes straight
// from the literal would read past its NUL and write garbage entries onto the shared ESP.
void pad83(const char* n, uint8_t out[11]) {
    int k = 0;
    if (n) for (; n[k] && k < 11; k++) out[k] = (uint8_t)n[k];
    for (; k < 11; k++) out[k] = ' ';
}

bool name_eq(const uint8_t* e, const char* n) {
    uint8_t p[11];
    pad83(n, p);
    for (int k = 0; k < 11; k++) if (e[k] != p[k]) return false;
    return true;
}

// VFAT long-name entries on the backup volume. a set sits in front of its 8.3 entry,
// highest ordinal first; the checksum ties the pieces to that short name.
uint8_t lfn_checksum(const uint8_t* n11) {
    uint8_t s = 0;
    for (int k = 0; k < 11; k++) s = (uint8_t)(((s & 1) ? 0x80 : 0) + (s >> 1) + n11[k]);
    return s;
}
int lfn_utf16(const char* s, uint16_t* out, int max) {
    int n = 0;
    for (int i = 0; s[i] && n < max; ) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp;
        int len;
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
            cp -= 0x10000;
            if (n + 1 >= max) break;
            out[n++] = (uint16_t)(0xD800 + (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else out[n++] = (uint16_t)cp;
    }
    return n;
}
void utf16_to_utf8_v(const uint16_t* in, int n, char* out, int cap) {
    int o = 0;
    for (int i = 0; i < n && o < cap - 1; i++) {
        uint32_t c = in[i];
        if (c == 0 || c == 0xFFFF) break;
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            i++;
        }
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) {
            if (o + 2 > cap - 1) break;
            out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            if (o + 3 > cap - 1) break;
            out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            if (o + 4 > cap - 1) break;
            out[o++] = (char)(0xF0 | (c >> 18)); out[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
}

struct LfnState { uint16_t u[255]; bool have; uint8_t ck; };
void lfn_start(LfnState* s, const uint8_t* e) {
    for (int k = 0; k < 255; k++) s->u[k] = 0xFFFF;
    s->have = true; s->ck = e[13];
}
void lfn_piece(uint16_t* dst, uint32_t base, const uint8_t* p, uint32_t chars) {
    for (uint32_t i = 0; i < chars; i++) {
        uint32_t at = base + i;
        if (at >= 255) break;
        dst[at] = (uint16_t)(p[2 * i] | ((uint16_t)p[2 * i + 1] << 8));
    }
}
void lfn_take(LfnState* s, const uint8_t* e, char* out, int cap) {
    out[0] = 0;
    if (s->have && lfn_checksum(e) == s->ck) utf16_to_utf8_v(s->u, 255, out, cap);
    s->have = false;
}
void lfn_add(LfnState* s, const uint8_t* e) {
    uint8_t ord = e[0] & 0x1F;
    if (e[0] & 0x40) lfn_start(s, e);
    if (s->have && ord >= 1 && ord <= 20) {
        uint32_t base = (uint32_t)(ord - 1) * 13;
        lfn_piece(s->u, base, e + 1, 5);
        lfn_piece(s->u, base + 5, e + 14, 6);
        lfn_piece(s->u, base + 11, e + 28, 2);
    }
}

// 0 found, 1 not found, -1 io. fills `slot` with the first free entry and the chain's last cluster
int scan(Vol* v, uint32_t dir, const char* n83, Ent* hit, Slot* slot) {
    if (slot) { slot->have = false; slot->last_c = 0; }
    LfnState ls; ls.have = false;
    uint32_t c = dir;
    for (uint32_t guard = 0; guard < 65536 && clus_ok(v, c); guard++) {
        if (!vio_rd(v, clus_abs(v, c), v->clus, v->dirbuf)) return -1;
        if (slot) slot->last_c = c;
        for (uint32_t o = 0; o + 32 <= v->clus; o += 32) {
            uint8_t* e = v->dirbuf + o;
            if (e[0] == 0) {
                if (slot && !slot->have) { slot->have = true; slot->c = c; slot->o = o; }
                return 1;
            }
            if (e[0] == 0xE5) { ls.have = false; if (slot && !slot->have) { slot->have = true; slot->c = c; slot->o = o; } continue; }
            if (e[11] == 0x0F) { lfn_add(&ls, e); continue; }
            if (e[11] & 0x08) { ls.have = false; continue; }
            char rn[64];
            lfn_take(&ls, e, rn, sizeof(rn));
            if (n83 && name_eq(e, n83)) {
                if (hit) {
                    for (int k = 0; k < 11; k++) hit->name[k] = (char)e[k];
                    hit->name[11] = 0;
                    for (int k = 0; k < 64; k++) hit->real[k] = rn[k];
                    hit->attr = e[11];
                    hit->first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
                    hit->size = rd32(e + 28);
                    hit->ent_c = c; hit->ent_o = o;
                }
                return 0;
            }
        }
        uint32_t nx = 0x0FFFFFFFu;
        if (!fat_get(v, c, &nx)) return -1;
        c = nx;
    }
    return 1;
}

uint16_t fat_date() { return (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1); }

// write an entry into the directory: a free slot, or one more cluster for the directory
bool put_entry(Vol* v, uint32_t dir, const Slot& sl, const char* n83, uint8_t attr, uint32_t first, uint32_t size) {
    (void)dir;
    uint32_t c = sl.c, o = sl.o;
    if (!sl.have) {
        uint32_t ext = alloc1(v);
        if (!ext) return false;
        memset(v->dirbuf, 0, v->clus);
        if (!vio_wr(v, clus_abs(v, ext), v->clus, v->dirbuf)) return false;
        if (!fat_set(v, sl.last_c, ext)) return false;
        c = ext; o = 0;
    }
    if (!win_flush(v)) return false;
    if (!vio_rd(v, clus_abs(v, c), v->clus, v->dirbuf)) return false;
    uint8_t* e = v->dirbuf + o;
    memset(e, 0, 32);
    pad83(n83, e);
    e[11] = attr;
    wr16(e + 20, (uint16_t)(first >> 16)); wr16(e + 26, (uint16_t)first);
    wr32(e + 28, (attr & 0x10) ? 0 : size);
    uint16_t d = fat_date();
    wr16(e + 16, d); wr16(e + 18, d); wr16(e + 24, d);
    return vio_wr(v, clus_abs(v, c), v->clus, v->dirbuf);
}

bool is_dots(const uint8_t* e) { return e[0] == '.'; }

// write one 32-byte directory entry into an already reserved slot
bool write_slot(Vol* v, uint32_t c, uint32_t o, const uint8_t e[32]) {
    if (!win_flush(v)) return false;
    if (!vio_rd(v, clus_abs(v, c), v->clus, v->dirbuf)) return false;
    for (int k = 0; k < 32; k++) v->dirbuf[o + k] = e[k];
    return vio_wr(v, clus_abs(v, c), v->clus, v->dirbuf);
}

// a run of `need` free entries inside one directory cluster; a full directory grows by
// one zeroed cluster at the end
bool find_run(Vol* v, uint32_t dir, uint32_t need, Slot* out) {
    uint32_t c = dir, last = 0;
    for (uint32_t guard = 0; guard < 65536 && clus_ok(v, c); guard++) {
        if (!vio_rd(v, clus_abs(v, c), v->clus, v->dirbuf)) return false;
        last = c;
        bool past_end = false;
        for (uint32_t o = 0; o + need * 32 <= v->clus; o += 32) {
            bool allfree = true;
            bool seen_end = past_end;
            for (uint32_t k = 0; k < need && allfree; k++) {
                const uint8_t* e = v->dirbuf + o + k * 32;
                if (e[0] == 0) seen_end = true;
                else if (e[0] != 0xE5 && !past_end) allfree = false;
            }
            if (allfree) { out->have = true; out->c = c; out->o = o; out->last_c = last; return true; }
            if (seen_end) past_end = true;
        }
        uint32_t nx = 0x0FFFFFFFu;
        if (!fat_get(v, c, &nx)) return false;
        if (!clus_ok(v, nx)) break;
        c = nx;
    }
    if (!last) return false;
    uint32_t ext = alloc1(v);
    if (!ext) return false;
    memset(v->dirbuf, 0, v->clus);
    if (!vio_wr(v, clus_abs(v, ext), v->clus, v->dirbuf)) return false;
    if (!fat_set(v, last, ext)) return false;
    out->have = true; out->c = ext; out->o = 0; out->last_c = ext;
    return true;
}

// an entry plus its VFAT long-name set, written in one directory cluster
bool put_entry_long(Vol* v, uint32_t dir, const char* n83, const char* real, uint8_t attr, uint32_t first, uint32_t size) {
    uint8_t p[11];
    pad83(n83, p);
    uint16_t u[255];
    for (int k = 0; k < 255; k++) u[k] = 0xFFFF;
    int nu = lfn_utf16(real, u, 254);
    int ents = (nu + 12) / 13;
    if (nu <= 0 || ents > 20) return false;
    u[nu] = 0;      // the name ends here; the rest of the set is 0xFFFF padding (as mtools writes)
    Slot sl;
    if (!find_run(v, dir, (uint32_t)ents + 1, &sl)) return false;
    uint8_t ck = lfn_checksum(p);
    for (int i = ents; i >= 1; i--) {
        uint8_t e[32];
        memset(e, 0, 32);
        e[0] = (uint8_t)(i | (i == ents ? 0x40 : 0));
        e[11] = 0x0F;
        e[12] = 0;
        e[13] = ck;
        for (int k = 0; k < 13; k++) {
            uint32_t idx = (uint32_t)(i - 1) * 13 + (uint32_t)k;
            uint16_t ch = idx <= (uint32_t)nu ? u[idx] : 0xFFFF;   // u[nu] is the NUL terminator
            uint32_t at = k < 5 ? 1 + 2 * (uint32_t)k : k < 11 ? 14 + 2 * (uint32_t)(k - 5) : 28 + 2 * (uint32_t)(k - 11);
            e[at] = (uint8_t)ch; e[at + 1] = (uint8_t)(ch >> 8);
        }
        if (!write_slot(v, sl.c, sl.o + (uint32_t)(ents - i) * 32, e)) return false;
    }
    if (!win_flush(v)) return false;
    if (!vio_rd(v, clus_abs(v, sl.c), v->clus, v->dirbuf)) return false;
    uint8_t* e = v->dirbuf + sl.o + (uint32_t)ents * 32;
    memset(e, 0, 32);
    for (int k = 0; k < 11; k++) e[k] = p[k];
    e[11] = attr;
    wr16(e + 20, (uint16_t)(first >> 16)); wr16(e + 26, (uint16_t)first);
    wr32(e + 28, (attr & 0x10) ? 0 : size);
    uint16_t d = fat_date();
    wr16(e + 16, d); wr16(e + 18, d); wr16(e + 24, d);
    return vio_wr(v, clus_abs(v, sl.c), v->clus, v->dirbuf);
}

// remove every entry of the directory that starts at `dir`, recursively
int clear_dir(Vol* v, uint32_t dir, int depth) {
    if (depth > 6) return -1;
    for (int guard = 0; guard < 100000; guard++) {
        Ent hit; bool found = false;
        uint32_t c = dir;
        for (uint32_t g2 = 0; g2 < 65536 && clus_ok(v, c) && !found; g2++) {
            if (!vio_rd(v, clus_abs(v, c), v->clus, v->dirbuf)) return -1;
            for (uint32_t o = 0; o + 32 <= v->clus; o += 32) {
                uint8_t* e = v->dirbuf + o;
                if (e[0] == 0) { g2 = 65536; break; }
                if (e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x08) || is_dots(e)) continue;
                for (int k = 0; k < 11; k++) hit.name[k] = (char)e[k];
                hit.name[11] = 0;
                hit.attr = e[11];
                hit.first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
                hit.size = rd32(e + 28);
                hit.ent_c = c; hit.ent_o = o;
                found = true;
                break;
            }
            if (found || g2 == 65536) break;
            uint32_t nx = 0x0FFFFFFFu;
            if (!fat_get(v, c, &nx)) return -1;
            c = nx;
        }
        if (!found) return 0;
        if (hit.attr & 0x10) { if (clear_dir(v, hit.first, depth + 1) != 0) return -1; }
        // entry first, clusters after: a torn remove leaks clusters, never dangles
        if (!vio_rd(v, clus_abs(v, hit.ent_c), v->clus, v->dirbuf)) return -1;
        v->dirbuf[hit.ent_o] = 0xE5;
        if (!vio_wr(v, clus_abs(v, hit.ent_c), v->clus, v->dirbuf)) return -1;
        if (hit.first >= 2 && !free_chain(v, hit.first)) return -1;
    }
    return -1;
}

}  // namespace

bool IsExfatPartition(int dev, uint64_t start_lba, uint64_t sectors, uint32_t* total_sectors_out) {
    return BkEx::IsExfat(dev, start_lba, sectors, total_sectors_out);
}

bool IsFat32Partition(int dev, uint64_t start_lba, uint32_t* total_sectors_out) {
    BlockDevice* d = BlockDev::Get(dev);
    if (!d) return false;
    uint32_t ssz = d->sector_size ? d->sector_size : 512;
    uint8_t* b = (uint8_t*)PMM::AllocBytes(ssz < 4096 ? 4096 : ssz);
    if (!b) return false;
    bool ok = BlockDev::Read(dev, start_lba, 1, b);
    if (ok) {
        uint32_t bps = rd16(b + 11);
        ok = bps >= 512 && bps <= 4096 && b[13] && b[16] && rd32(b + 36) && rd32(b + 44) >= 2 &&
             b[82] == 'F' && b[83] == 'A' && b[84] == 'T' && b[85] == '3' && b[86] == '2' &&
             b[510] == 0x55 && b[511] == 0xAA;
        if (ok && total_sectors_out) *total_sectors_out = rd32(b + 32) ? rd32(b + 32) : rd16(b + 19);
    }
    PMM::FreeBytes(b, ssz < 4096 ? 4096 : ssz);
    return ok;
}

bool Open(Vol* v, int dev, uint64_t start_lba, uint64_t sectors, bool writable, const char** why) {
    memset(v, 0, sizeof(*v));
    const char* w = "";
    BlockDevice* d = BlockDev::Get(dev);
    if (!d) { if (why) *why = "the disk went away"; return false; }
    v->dev = dev;
    v->ssz = d->sector_size ? d->sector_size : 512;
    v->part_off = start_lba * (uint64_t)v->ssz;
    v->part_len = sectors * (uint64_t)v->ssz;
    v->nvme = d->driver[0] == 'n';
    v->writable = writable;
    v->win_rel = ~0ull;
    if (start_lba + sectors > d->capacity_lba) { if (why) *why = "the partition is outside the disk"; return false; }
    uint8_t* bs = (uint8_t*)PMM::AllocBytes(4096);
    if (!bs) { if (why) *why = "out of memory"; return false; }
    bool ok = vio_rd(v, v->part_off, v->ssz < 512 ? 512 : v->ssz, bs);
    if (!ok) w = "the boot sector would not read";
    if (ok) {
        v->bps = rd16(bs + 11); v->spc = bs[13]; v->rsvd = rd16(bs + 14); v->nfats = bs[16];
        uint32_t fatsz = rd32(bs + 36);
        v->root = rd32(bs + 44);
        uint32_t totsec = rd32(bs + 32) ? rd32(bs + 32) : rd16(bs + 19);
        if (bs[3] == 'E' && bs[4] == 'X' && bs[5] == 'F' && bs[6] == 'A' && bs[7] == 'T') {
            PMM::FreeBytes(bs, 4096);
            if (!BkEx::Open(v)) {
                if (v->ex_bitmap) { PMM::FreeBytes(v->ex_bitmap, v->ex_bitmap_len); v->ex_bitmap = nullptr; }
                if (v->ex_upcase) { PMM::FreeBytes(v->ex_upcase, 65536 * 2); v->ex_upcase = nullptr; }
                if (v->dirbuf) { PMM::FreeBytes(v->dirbuf, v->clus); v->dirbuf = nullptr; }
                if (v->io) { PMM::FreeBytes(v->io, IOBYTES); v->io = nullptr; }
                if (why) *why = "the exFAT volume could not be opened";
                return false;
            }
            return true;
        }
        bool fs = bs[82] == 'F' && bs[83] == 'A' && bs[84] == 'T' && bs[85] == '3' && bs[86] == '2';
        if (!fs || v->bps < 512 || v->bps > 4096 || (v->bps & (v->bps - 1)) || !v->spc || (v->spc & (v->spc - 1)) ||
            v->nfats == 0 || v->nfats > 2 || fatsz == 0 || v->root < 2 || v->rsvd == 0 ||
            bs[510] != 0x55 || bs[511] != 0xAA) {
            ok = false; w = "not a FAT32 volume";
        } else if ((uint64_t)totsec * v->bps > v->part_len) {
            ok = false; w = "the volume is larger than its partition";
        } else {
            v->clus = v->bps * v->spc;
            v->fat_off = v->part_off + (uint64_t)v->rsvd * v->bps;
            v->fat_len = (uint64_t)fatsz * v->bps;
            v->data_off = v->fat_off + (uint64_t)v->nfats * v->fat_len;
            uint64_t meta = (uint64_t)v->rsvd + (uint64_t)v->nfats * fatsz;
            if (totsec <= meta) { ok = false; w = "bad volume size"; }
            else v->total_clus = (uint32_t)((totsec - meta) / v->spc);
            if (ok && v->total_clus < 65525) { ok = false; w = "too small for FAT32"; }
            if (ok && v->clus > 65536) { ok = false; w = "clusters larger than 64 KiB"; }
            if (ok && ((uint64_t)(v->total_clus + 2) * 4u > v->fat_len)) { ok = false; w = "bad FAT size"; }
            for (int k = 0; k < 11; k++) v->label[k] = (char)bs[71 + k];
        }
    }
    PMM::FreeBytes(bs, 4096);
    if (!ok) { if (why) *why = w; return false; }
    v->win = (uint8_t*)PMM::AllocBytes(4096);
    v->dirbuf = (uint8_t*)PMM::AllocBytes(v->clus);
    v->io = (uint8_t*)PMM::AllocBytes(IOBYTES);
    if (!v->win || !v->dirbuf || !v->io) { Close(v); if (why) *why = "out of memory"; return false; }
    v->hint = 2;
    return true;
}

// FSInfo free count and next hint are marked unknown by default, as DiskLog does, so Windows and
// mtools recount. the shared ESP path asks for real values because it writes the whole ESP and
// then closes, so the exact count and a valid hint are known and fsck has nothing to report.
static bool fsinfo_write(Vol* v, bool real) {
    uint32_t free_clus = 0xFFFFFFFFu, hint = 0xFFFFFFFFu;
    if (real) {
        uint64_t fr = 0, run = 0;
        if (!FreeSpace(v, &fr, &run)) return false;
        free_clus = (uint32_t)(fr / v->clus);
        hint = v->hint;
        if (hint < 2 || hint >= v->total_clus + 2) hint = 2;
    }
    uint8_t* b = (uint8_t*)PMM::AllocBytes(4096);
    if (!b) return false;
    bool ok = false;
    if (vio_rd(v, v->part_off, v->bps, b)) {
        uint32_t secs[2] = { rd16(b + 48), rd16(b + 50) };   // fsinfo sector, backup boot sector
        for (int c = 0; c < 2; c++) {
            uint32_t sec = secs[c];
            if (c == 1) {
                if (!sec || !vio_rd(v, v->part_off + (uint64_t)sec * v->bps, v->bps, b)) break;
                sec = rd16(b + 48);
            }
            if (!sec || sec >= v->rsvd) continue;
            uint64_t off = v->part_off + (uint64_t)sec * v->bps;
            if (!vio_rd(v, off, v->bps, b)) break;
            if (rd32(b) != 0x41615252u || rd32(b + 484) != 0x61417272u) continue;
            wr32(b + 488, free_clus); wr32(b + 492, hint);
            ok = vio_wr(v, off, v->bps, b);
            // the primary boot sector was overwritten in b by the backup read: re-read it for the next pass
            if (c == 0) vio_rd(v, v->part_off, v->bps, b);
        }
    }
    PMM::FreeBytes(b, 4096);
    return ok;
}

void Close(Vol* v) {
    if (!v) return;
    if (v->exfat) {
        BkEx::Close(v);
        if (v->ex_bitmap) { PMM::FreeBytes(v->ex_bitmap, v->ex_bitmap_len); v->ex_bitmap = nullptr; }
        if (v->ex_upcase) { PMM::FreeBytes(v->ex_upcase, 65536 * 2); v->ex_upcase = nullptr; }
    }
    // flush the pending FAT window first, then FSInfo (the real-count path walks
    // the FAT again), then free it. freeing the window before fsinfo_write left
    // FreeSpace reading a NULL window, so FSInfo kept mkfs's stale count.
    if (!v->exfat && v->win) win_flush(v);
    if (!v->exfat && v->writable && v->bytes_written && v->io) fsinfo_write(v, v->real_fsinfo);
    if (v->win) { PMM::FreeBytes(v->win, 4096); v->win = nullptr; }
    if (v->dirbuf) { PMM::FreeBytes(v->dirbuf, v->clus); v->dirbuf = nullptr; }
    if (v->io) { PMM::FreeBytes(v->io, IOBYTES); v->io = nullptr; }
    if (v->writable && v->dev >= 0) BlockDev::Flush(v->dev);
}

bool FreeSpace(Vol* v, uint64_t* free_bytes, uint64_t* longest_run) {
    if (v->exfat) return BkEx::FreeSpace(v, free_bytes, longest_run);
    uint64_t fr = 0, run = 0, best = 0;
    for (uint32_t c = 2; c < v->total_clus + 2; c++) {
        uint32_t val = 1;
        if (!fat_get(v, c, &val)) return false;
        if (val == 0) { fr++; if (++run > best) best = run; } else run = 0;
    }
    if (free_bytes) *free_bytes = fr * v->clus;
    if (longest_run) *longest_run = best * v->clus;
    return true;
}

int Find(Vol* v, uint32_t dir, const char* n83, Ent* out) {
    if (v->exfat) return BkEx::Find(v, dir, n83, out);
    return scan(v, dir, n83, out, nullptr);
}

int FindName(Vol* v, uint32_t dir, const char* name, Ent* out) {
    if (v->exfat) return BkEx::Find(v, dir, name, out);
    // FAT32 keeps 8.3 names: turn the dotted name back into one
    char n83[12];
    for (int k = 0; k < 11; k++) n83[k] = ' ';
    n83[11] = 0;
    int n = 0, dot = -1;
    while (name[n]) n++;
    for (int i = 0; i < n; i++) if (name[i] == '.') { if (dot >= 0) return 1; dot = i; }
    int bl = dot < 0 ? n : dot, el = dot < 0 ? 0 : n - dot - 1;
    if (bl < 1 || bl > 8 || el > 3) return 1;
    for (int i = 0; i < bl; i++) { char c = name[i]; n83[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
    for (int i = 0; i < el; i++) { char c = name[dot + 1 + i]; n83[8 + i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
    return scan(v, dir, n83, out, nullptr);
}

int List(Vol* v, uint32_t dir, Ent* out, int max) {
    if (v->exfat) return BkEx::List(v, dir, out, max);
    int n = 0;
    LfnState ls; ls.have = false;
    uint32_t c = dir;
    for (uint32_t guard = 0; guard < 65536 && clus_ok(v, c); guard++) {
        if (!vio_rd(v, clus_abs(v, c), v->clus, v->dirbuf)) return -1;
        for (uint32_t o = 0; o + 32 <= v->clus; o += 32) {
            const uint8_t* e = v->dirbuf + o;
            if (e[0] == 0) return n;
            if (e[0] == 0xE5) { ls.have = false; continue; }
            if (e[11] == 0x0F) { lfn_add(&ls, e); continue; }
            if ((e[11] & 0x08) || is_dots(e)) { ls.have = false; continue; }
            if (n >= max) return -3;
            Ent& t = out[n++];
            for (int k = 0; k < 11; k++) t.name[k] = (char)e[k];
            t.name[11] = 0;
            lfn_take(&ls, e, t.real, sizeof(t.real));
            t.attr = e[11];
            t.first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
            t.size = (e[11] & 0x10) ? 0 : rd32(e + 28);
            t.ent_c = c; t.ent_o = o;
        }
        uint32_t nx = 0x0FFFFFFFu;
        if (!fat_get(v, c, &nx)) return -1;
        c = nx;
    }
    return n;
}

int MkDir(Vol* v, uint32_t parent, const char* n83, uint32_t* first) {
    if (v->exfat) return BkEx::MkDir(v, parent, n83, first);
    Ent h; Slot sl;
    int r = scan(v, parent, n83, &h, &sl);
    if (r < 0) return -1;
    if (r == 0) { if (!(h.attr & 0x10)) return -9; if (first) *first = h.first; return 0; }
    uint32_t c = alloc1(v);
    if (!c) return -6;
    memset(v->io, 0, v->clus);
    uint8_t* d = v->io;
    for (int k = 0; k < 11; k++) { d[k] = ' '; d[32 + k] = ' '; }
    d[0] = '.'; d[32] = '.'; d[33] = '.';
    d[11] = 0x10; d[32 + 11] = 0x10;
    wr16(d + 20, (uint16_t)(c >> 16)); wr16(d + 26, (uint16_t)c);
    uint32_t pc = parent == v->root ? 0 : parent;
    wr16(d + 32 + 20, (uint16_t)(pc >> 16)); wr16(d + 32 + 26, (uint16_t)pc);
    if (!vio_wr(v, clus_abs(v, c), v->clus, d)) return -1;
    // the slot was found before the cluster was allocated: scan again so a directory that
    // had to grow keeps one consistent view
    r = scan(v, parent, n83, &h, &sl);
    if (r != 1) return -1;
    if (!put_entry(v, parent, sl, n83, 0x10, c, 0)) { free_chain(v, c); return -1; }
    if (!win_flush(v)) return -1;
    if (first) *first = c;
    return 0;
}

int Remove(Vol* v, uint32_t dir, const char* n83) {
    if (v->exfat) return BkEx::Remove(v, dir, n83);
    Ent h;
    int r = scan(v, dir, n83, &h, nullptr);
    if (r < 0) return -1;
    if (r == 1) return 1;
    if (h.attr & 0x10) { if (clear_dir(v, h.first, 0) != 0) return -1; }
    if (!vio_rd(v, clus_abs(v, h.ent_c), v->clus, v->dirbuf)) return -1;
    v->dirbuf[h.ent_o] = 0xE5;
    if (!vio_wr(v, clus_abs(v, h.ent_c), v->clus, v->dirbuf)) return -1;
    if (h.first >= 2 && !free_chain(v, h.first)) return -1;
    return win_flush(v) ? 0 : -1;
}

int Rename(Vol* v, uint32_t dir, const char* from, const char* to) {
    if (v->exfat) return BkEx::Rename(v, dir, from, to);
    Ent t, h;
    int r = scan(v, dir, to, &t, nullptr);
    if (r < 0) return -1;
    if (r == 0) return 7;
    r = scan(v, dir, from, &h, nullptr);
    if (r < 0) return -1;
    if (r == 1) return 1;
    if (!vio_rd(v, clus_abs(v, h.ent_c), v->clus, v->dirbuf)) return -1;
    pad83(to, v->dirbuf + h.ent_o);
    return vio_wr(v, clus_abs(v, h.ent_c), v->clus, v->dirbuf) ? 0 : -1;
}

// writer
bool WrOpen(Vol* v, Wr* w, uint32_t dir, const char* n83) {
    if (v->exfat) return BkEx::WrOpen(v, w, dir, n83, 0);
    memset(w, 0, sizeof(*w));
    Ent h;
    int r = scan(v, dir, n83, &h, nullptr);   // 1 = missing is what we want
    if (r != 1) return false;
    w->v = v; w->dir = dir;
    pad83(n83, (uint8_t*)w->name);
    w->name[11] = 0;
    w->buf = v->io;
    return true;
}

bool WrOpenLong(Vol* v, Wr* w, uint32_t dir, const char* n83, const char* real) {
    if (v->exfat) return BkEx::WrOpen(v, w, dir, real && real[0] ? real : n83, 0);
    if (!WrOpen(v, w, dir, n83)) return false;
    if (!real || !real[0]) return true;
    uint16_t u[255];
    if (lfn_utf16(real, u, 255) <= 0) return false;
    int k = 0;
    for (; real[k] && k < (int)sizeof(w->real) - 1; k++) w->real[k] = real[k];
    w->real[k] = 0;
    return true;
}

bool WrOpenName(Vol* v, Wr* w, uint32_t dir, const char* name, uint64_t expect) {
    if (v->exfat) return BkEx::WrOpen(v, w, dir, name, expect);
    return WrOpen(v, w, dir, name);
}

static bool wr_flush(Wr* w) {
    Vol* v = w->v;
    if (!w->pend) return true;
    uint32_t n = w->pend;
    uint32_t ncl = (n + v->clus - 1) / v->clus;
    if (ncl * v->clus > n) memset(w->buf + n, 0, ncl * v->clus - n);
    uint32_t run_c = 0, run_n = 0, done = 0;
    for (uint32_t i = 0; i < ncl; i++) {
        uint32_t c = alloc1(v);
        if (!c) return false;
        if (w->last) { if (!fat_set(v, w->last, c)) return false; } else w->first = c;
        w->last = c;
        if (run_n && c == run_c + run_n) run_n++;
        else {
            if (run_n && !vio_wr(v, clus_abs(v, run_c), run_n * v->clus, w->buf + done)) return false;
            done += run_n * v->clus;
            run_c = c; run_n = 1;
        }
    }
    if (run_n && !vio_wr(v, clus_abs(v, run_c), run_n * v->clus, w->buf + done)) return false;
    w->pend = 0;
    return true;
}

bool WrAppend(Wr* w, const void* data, uint32_t len) {
    if (w->exfat) return BkEx::WrAppend(w, data, len);
    if (w->failed) return false;
    const uint8_t* p = (const uint8_t*)data;
    while (len) {
        uint32_t room = IOBYTES - w->pend;
        uint32_t n = len < room ? len : room;
        memcpy(w->buf + w->pend, p, n);
        w->pend += n; p += n; len -= n; w->size += n;
        if (w->pend == IOBYTES && !wr_flush(w)) { w->failed = true; return false; }
    }
    return true;
}

bool WrClose(Wr* w) {
    if (w->exfat) return BkEx::WrClose(w);
    Vol* v = w->v;
    if (w->failed) { WrAbort(w); return false; }
    if (!wr_flush(w) || !win_flush(v)) { w->failed = true; WrAbort(w); return false; }
    if (w->size > 0xFFFFFFFFull) { w->failed = true; WrAbort(w); return false; }
    Ent h; Slot sl;
    int r = scan(v, w->dir, w->name, &h, &sl);
    if (r != 1) { w->failed = true; WrAbort(w); return false; }
    bool ok = w->real[0] ? put_entry_long(v, w->dir, w->name, w->real, 0x20, w->first, (uint32_t)w->size)
                         : put_entry(v, w->dir, sl, w->name, 0x20, w->first, (uint32_t)w->size);
    if (!ok || !win_flush(v)) {
        w->failed = true; WrAbort(w); return false;
    }
    return true;
}

void WrAbort(Wr* w) {
    if (w->exfat) { BkEx::WrAbort(w); return; }
    Vol* v = w->v;
    if (w->first >= 2) { free_chain(v, w->first); win_flush(v); }
    w->first = w->last = 0;
    w->pend = 0;
}

// reader
void RdOpen(Rd* r, const Ent* e) {
    r->first = e->first; r->size = e->size; r->idx = 0; r->cur = e->first;
    r->exfat = false; r->contig = (e->flags & 0x02) != 0;
}

bool RdAt(Vol* v, Rd* r, uint64_t off, void* dst, uint32_t len) {
    if (v->exfat) return BkEx::RdAt(v, r, off, dst, len);
    if (off + len > r->size) return false;
    if (len == 0) return true;
    uint32_t want = (uint32_t)(off / v->clus);
    if (want < r->idx) { r->idx = 0; r->cur = r->first; }
    while (r->idx < want) {
        uint32_t nx = 0x0FFFFFFFu;
        if (!clus_ok(v, r->cur) || !fat_get(v, r->cur, &nx)) return false;
        r->cur = nx; r->idx++;
    }
    uint8_t* out = (uint8_t*)dst;
    uint64_t pos = off;
    uint32_t left = len;
    while (left) {
        if (!clus_ok(v, r->cur)) return false;
        uint32_t in = (uint32_t)(pos % v->clus);
        uint32_t avail = v->clus - in;
        // extend over the following clusters while they are consecutive
        uint32_t run = 1, tail = r->cur;
        while (avail < left) {
            uint32_t nx = 0x0FFFFFFFu;
            if (!fat_get(v, tail, &nx)) return false;
            if (nx != tail + 1 || !clus_ok(v, nx)) break;
            tail = nx; run++; avail += v->clus;
            if (run * v->clus > IOBYTES) break;
        }
        uint32_t n = left < avail ? left : avail;
        if (!vio_rd(v, clus_abs(v, r->cur) + in, n, out)) return false;
        out += n; pos += n; left -= n;
        r->cur = tail; r->idx += run - 1;
        if (left) {
            uint32_t nx = 0x0FFFFFFFu;
            if (!fat_get(v, r->cur, &nx)) return false;
            r->cur = nx; r->idx++;
        }
    }
    return true;
}

// mkfs
bool Format(int dev, uint64_t start_lba, uint64_t sectors, const char* label, const char** why) {
    BlockDevice* d = BlockDev::Get(dev);
    const char* w = "";
    if (!d) { if (why) *why = "the disk went away"; return false; }
    uint32_t ssz = d->sector_size ? d->sector_size : 512;
    if (ssz != 512 && ssz != 4096) { if (why) *why = "unsupported sector size"; return false; }
    if (start_lba + sectors > d->capacity_lba || sectors < 66000 || sectors > 0xFFFFFFFEull) {
        if (why) *why = "the partition is too small or too large for FAT32";
        return false;
    }
    Vol v; memset(&v, 0, sizeof(v));
    v.dev = dev; v.ssz = ssz; v.part_off = start_lba * ssz; v.part_len = sectors * ssz;
    v.nvme = d->driver[0] == 'n'; v.writable = true;
    uint32_t bps = ssz;
    uint64_t bytes = sectors * ssz;
    uint32_t spc = bytes <= (8ull << 30) ? 4096 / bps : bytes <= (16ull << 30) ? 8192 / bps :
                   bytes <= (32ull << 30) ? 16384 / bps : 32768 / bps;
    if (spc == 0) spc = 1;
    const uint32_t rsvd = 32, nfats = 2;
    uint32_t fatsz = 0, clusters = 0;
    for (;;) {
        fatsz = 1;
        for (int it = 0; it < 6; it++) {
            clusters = (uint32_t)((sectors - rsvd - (uint64_t)nfats * fatsz) / spc);
            fatsz = (uint32_t)(((uint64_t)(clusters + 2) * 4 + bps - 1) / bps);
        }
        clusters = (uint32_t)((sectors - rsvd - (uint64_t)nfats * fatsz) / spc);
        if (clusters >= 65525 || spc == 1) break;
        spc >>= 1;
    }
    if (clusters < 65525) { if (why) *why = "too small for FAT32"; return false; }
    uint8_t* z = (uint8_t*)PMM::AllocBytes(IOBYTES);
    if (!z) { if (why) *why = "out of memory"; return false; }
    memset(z, 0, IOBYTES);
    bool ok = true;
    auto put = [&](uint64_t sector_rel, uint32_t nbytes, const void* buf) {
        if (ok) ok = vio_wr(&v, v.part_off + sector_rel * (uint64_t)bps, nbytes, buf);
    };
    // reserved area: boot sector, fsinfo, their backups
    uint8_t* bs = (uint8_t*)PMM::AllocBytes(4096);
    if (!bs) { PMM::FreeBytes(z, IOBYTES); if (why) *why = "out of memory"; return false; }
    memset(bs, 0, 4096);
    bs[0] = 0xEB; bs[1] = 0x58; bs[2] = 0x90;
    memcpy(bs + 3, "MSWIN4.1", 8);
    wr16(bs + 11, (uint16_t)bps); bs[13] = (uint8_t)spc; wr16(bs + 14, rsvd); bs[16] = nfats;
    bs[21] = 0xF8; wr16(bs + 24, 63); wr16(bs + 26, 255);
    wr32(bs + 28, (uint32_t)start_lba); wr32(bs + 32, (uint32_t)sectors);
    wr32(bs + 36, fatsz); wr32(bs + 44, 2); wr16(bs + 48, 1); wr16(bs + 50, 6);
    bs[64] = 0x80; bs[66] = 0x29;
    wr32(bs + 67, 0x4B424B50u ^ (uint32_t)sectors);
    for (int k = 0; k < 11; k++) bs[71 + k] = ' ';
    for (int k = 0; k < 11 && label && label[k]; k++) bs[71 + k] = (uint8_t)label[k];
    memcpy(bs + 82, "FAT32   ", 8);
    bs[510] = 0x55; bs[511] = 0xAA;
    uint8_t* fi = (uint8_t*)PMM::AllocBytes(4096);
    if (!fi) { PMM::FreeBytes(bs, 4096); PMM::FreeBytes(z, IOBYTES); if (why) *why = "out of memory"; return false; }
    memset(fi, 0, 4096);
    wr32(fi, 0x41615252u); wr32(fi + 484, 0x61417272u); wr32(fi + 488, 0xFFFFFFFFu); wr32(fi + 492, 0xFFFFFFFFu);
    fi[510] = 0x55; fi[511] = 0xAA;
    put(0, bps, bs); put(1, bps, fi); put(6, bps, bs); put(7, bps, fi);
    PMM::FreeBytes(bs, 4096); PMM::FreeBytes(fi, 4096);
    // the two fats: zero, then the first three entries; the root directory cluster: zero + label
    for (uint32_t k = 0; k < nfats && ok; k++) {
        uint64_t sec = rsvd + (uint64_t)k * fatsz;
        uint64_t total = (uint64_t)fatsz * bps;
        for (uint64_t o = 0; o < total && ok; o += IOBYTES) {
            uint32_t n = total - o < IOBYTES ? (uint32_t)(total - o) : IOBYTES;
            if (o == 0) {
                memset(z, 0, IOBYTES);
                wr32(z, 0x0FFFFFF8u); wr32(z + 4, 0x0FFFFFFFu); wr32(z + 8, 0x0FFFFFFFu);
            }
            put(sec + o / bps, n, z);
            if (o == 0) memset(z, 0, IOBYTES);
        }
    }
    {
        uint8_t* rt = (uint8_t*)PMM::AllocBytes(spc * bps);
        if (!rt) ok = false;
        else {
            memset(rt, 0, spc * bps);
            for (int k = 0; k < 11; k++) rt[k] = ' ';
            for (int k = 0; k < 11 && label && label[k]; k++) rt[k] = (uint8_t)label[k];
            rt[11] = 0x08;
            put(rsvd + (uint64_t)nfats * fatsz, spc * bps, rt);
            PMM::FreeBytes(rt, spc * bps);
        }
    }
    PMM::FreeBytes(z, IOBYTES);
    if (ok) BlockDev::Flush(dev);
    if (!ok) w = "writing the new volume failed";
    if (!ok && why) *why = w;
    return ok;
}

}  // namespace BkVol

// end of file.
