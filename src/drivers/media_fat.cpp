#include "media_fat.h"

// FAT32 long-name media edits on a small read/write/flush backend. Every FAT change goes to all
// FAT copies. Directory entries are only removed after a replacement entry is durable, a new
// directory cluster is zeroed and flushed before it is linked, and duplicate entries on one chain
// are cleaned before any chain is freed.
namespace {
    const uint32_t EOC = 0x0FFFFFFFu;

    uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
    uint32_t rd32(const uint8_t* p) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    void wr32(uint8_t* p, uint32_t v) {
        p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    }
    void zero_bytes(uint8_t* p, uint32_t n) { for (uint32_t i = 0; i < n; i++) p[i] = 0; }
    bool ascii_fold_eq(const char* a, const char* b) {
        if (!a || !b) return false;
        while (*a && *b) {
            unsigned char x = (unsigned char)*a++;
            unsigned char y = (unsigned char)*b++;
            if (x >= 'a' && x <= 'z') x = (unsigned char)(x - 'a' + 'A');
            if (y >= 'a' && y <= 'z') y = (unsigned char)(y - 'a' + 'A');
            if (x != y) return false;
        }
        return *a == 0 && *b == 0;
    }
    bool exact_eq(const char* a, const char* b) {
        if (!a || !b) return false;
        while (*a && *b) { if (*a != *b) return false; a++; b++; }
        return *a == 0 && *b == 0;
    }

    bool name_valid_utf8(const char* s, int* units_out) {
        if (!s || !s[0]) return false;
        const uint8_t* p = (const uint8_t*)s;
        int units = 0;
        uint16_t last = 0;
        while (*p) {
            uint32_t c = *p++;
            if (c < 0x80) {}
            else if ((c & 0xE0) == 0xC0) {
                if ((p[0] & 0xC0) != 0x80) return false;
                c = ((c & 0x1F) << 6) | (p[0] & 0x3F); p += 1;
                if (c < 0x80) return false;
            } else if ((c & 0xF0) == 0xE0) {
                if ((p[0] & 0xC0) != 0x80 || (p[1] & 0xC0) != 0x80) return false;
                c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2;
                if (c < 0x800 || (c >= 0xD800 && c <= 0xDFFF)) return false;
            } else if ((c & 0xF8) == 0xF0) {
                if ((p[0] & 0xC0) != 0x80 || (p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return false;
                c = ((c & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
                p += 3;
                if (c < 0x10000 || c > 0x10FFFF) return false;
            } else return false;
            if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return false;
            if (c == '"' || c == '*' || c == ':' || c == '<' || c == '>' || c == '?' || c == '|' ||
                c == '\\' || c == '/') return false;
            if (c > 0xFFFF) {
                if (units + 2 > 255) return false;
                c -= 0x10000;
                last = (uint16_t)(0xDC00 | (c & 0x3FF));
                units += 2;
            } else {
                if (units + 1 > 255) return false;
                last = (uint16_t)c;
                units += 1;
            }
        }
        if (units < 1) return false;
        if (last == '.' || last == ' ') return false;
        if (units == 1 && last == '.') return false;
        if (units == 2 && last == '.' && s[0] == '.' && s[1] == '.') return false;
        if (units_out) *units_out = units;
        return true;
    }

    int utf8_to_u16(const char* s, uint16_t* out, int max) {
        if (!s || !name_valid_utf8(s, nullptr)) return -1;
        int n = 0;
        const uint8_t* p = (const uint8_t*)s;
        while (*p) {
            uint32_t c = *p++;
            if (c < 0x80) {}
            else if ((c & 0xE0) == 0xC0) {
                c = ((c & 0x1F) << 6) | (p[0] & 0x3F); p += 1;
            } else if ((c & 0xF0) == 0xE0) {
                c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2;
            } else {
                c = ((c & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
                p += 3;
            }
            if (c > 0xFFFF) {
                if (n + 2 > max) return -1;
                c -= 0x10000;
                out[n++] = (uint16_t)(0xD800 | (c >> 10));
                out[n++] = (uint16_t)(0xDC00 | (c & 0x3FF));
            } else {
                if (n + 1 > max) return -1;
                out[n++] = (uint16_t)c;
            }
        }
        return n;
    }

    void utf16_to_utf8(const uint16_t* in, uint32_t n, char* out, int cap) {
        int o = 0;
        for (uint32_t i = 0; i < n && o < cap - 1; i++) {
            uint32_t c = in[i];
            if (c == 0 || c == 0xFFFF) break;
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && in[i + 1] >= 0xDC00 && in[i + 1] <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00);
                i++;
            }
            if (c < 0x80) out[o++] = (char)c;
            else if (c < 0x800) {
                if (o + 2 > cap - 1) break;
                out[o++] = (char)(0xC0 | (c >> 6));
                out[o++] = (char)(0x80 | (c & 0x3F));
            } else if (c < 0x10000) {
                if (o + 3 > cap - 1) break;
                out[o++] = (char)(0xE0 | (c >> 12));
                out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
                out[o++] = (char)(0x80 | (c & 0x3F));
            } else {
                if (o + 4 > cap - 1) break;
                out[o++] = (char)(0xF0 | (c >> 18));
                out[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
                out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
                out[o++] = (char)(0x80 | (c & 0x3F));
            }
        }
        out[o] = 0;
    }

    uint8_t lfn_checksum(const uint8_t* n11) {
        uint8_t s = 0;
        for (int k = 0; k < 11; k++) s = (uint8_t)(((s & 1) ? 0x80 : 0) + (s >> 1) + n11[k]);
        return s;
    }
    void lfn_entry(uint8_t* e, const uint16_t* w, int n16, int seq, int total, uint8_t ck, bool first) {
        for (int k = 0; k < 32; k++) e[k] = 0;
        e[0] = (uint8_t)(seq | (first ? 0x40 : 0));
        e[11] = 0x0F; e[13] = ck;
        for (int j = 0; j < 13; j++) {
            int at = (seq - 1) * 13 + j;
            uint16_t ch = 0xFFFF;
            if (at < n16) ch = w[at];
            else if (at == n16) ch = 0;
            int off;
            if (j < 5) off = 1 + 2 * j;
            else if (j < 11) off = 14 + 2 * (j - 5);
            else off = 28 + 2 * (j - 11);
            e[off] = (uint8_t)(ch & 0xFF);
            e[off + 1] = (uint8_t)(ch >> 8);
        }
        (void)total;
    }
    void short_name(const uint8_t* e, char* out, int cap) {
        uint16_t w[16];
        int n = 0;
        for (int k = 0; k < 8 && e[k] != ' '; k++) {
            uint8_t ch = (k == 0 && e[0] == 0x05) ? 0xE5 : e[k];
            w[n++] = (e[12] & 0x08) && ch >= 'A' && ch <= 'Z' ? (uint16_t)(ch + 32) : (uint16_t)ch;
        }
        if (e[8] != ' ') {
            w[n++] = '.';
            for (int k = 8; k < 11 && e[k] != ' '; k++)
                w[n++] = (e[12] & 0x10) && e[k] >= 'A' && e[k] <= 'Z' ? (uint16_t)(e[k] + 32) : (uint16_t)e[k];
        }
        utf16_to_utf8(w, (uint32_t)n, out, cap);
    }

    struct MSlot { uint32_t c, o; };
    struct MHit {
        bool found, is_dir;
        uint32_t ent_c, ent_o, first, size;
        uint8_t attr;
        uint8_t short11[11];
        int n_lfn;
        MSlot lfn[20];
    };
    struct MWork {
        MediaFatGeom* g;
        const MediaFatIo* io;
        uint8_t* dir;
        uint8_t* data;
        uint8_t* fatwin;
        uint8_t* iobuf;
        uint8_t* fsbuf;
        uint64_t wrel;
        uint32_t wspan;
        bool wdirty;
        bool fs_ok;
        uint32_t fs_free;
        uint32_t fs_next;
    };

    uint32_t cluster_count(const MediaFatGeom* g) {
        uint64_t fatsec = g->fatsz / g->bps;
        uint64_t meta = (uint64_t)g->rsvd + (uint64_t)g->nfats * fatsec;
        if (g->totsec <= meta || g->spc == 0) return 0;
        return (uint32_t)(((uint64_t)g->totsec - meta) / g->spc);
    }
    uint64_t clus_off(const MediaFatGeom* g, uint32_t c) {
        return g->data_off + (uint64_t)(c - 2) * g->clus;
    }
    bool m_read(MWork* w, uint64_t off, uint32_t len, uint8_t* out) {
        return w->io->read(w->io->ctx, off, len, out);
    }
    bool m_write(MWork* w, uint64_t off, const void* src, uint32_t len) {
        return w->io->write(w->io->ctx, off, src, len, w->iobuf, 32768);
    }
    bool m_flush(MWork* w) { return w->io->flush(w->io->ctx); }
    bool m_read_clus(MWork* w, uint32_t c, uint8_t* out) {
        if (c < 2 || c > cluster_count(w->g) + 1) return false;
        return m_read(w, clus_off(w->g, c), w->g->clus, out);
    }
    bool m_write_clus(MWork* w, uint32_t c, const uint8_t* src) {
        if (c < 2 || c > cluster_count(w->g) + 1) return false;
        return m_write(w, clus_off(w->g, c), src, w->g->clus);
    }

    bool m_fat_flush(MWork* w) {
        if (!w->wdirty || w->wrel == ~0ull) return true;
        for (uint32_t k = 0; k < w->g->nfats; k++) {
            if (!m_write(w, w->g->fat_off + (uint64_t)k * w->g->fatsz + w->wrel, w->fatwin, w->wspan))
                return false;
        }
        w->wdirty = false;
        return true;
    }
    bool m_fat_window(MWork* w, uint32_t cl) {
        uint64_t rel = ((uint64_t)cl * 4u) & ~(uint64_t)4095u;
        if (rel >= w->g->fatsz) return false;
        if (w->wrel == rel) return true;
        if (!m_fat_flush(w)) return false;
        uint32_t span = 4096;
        if (rel + span > w->g->fatsz) span = (uint32_t)(w->g->fatsz - rel);
        if (!m_read(w, w->g->fat_off + rel, span, w->fatwin)) { w->wrel = ~0ull; w->wspan = 0; return false; }
        w->wrel = rel; w->wspan = span; w->wdirty = false;
        return true;
    }
    bool m_fat_get(MWork* w, uint32_t cl, uint32_t* out) {
        if (!m_fat_window(w, cl)) return false;
        uint64_t idx = (uint64_t)cl * 4u - w->wrel;
        if (idx + 4 > w->wspan) return false;
        *out = rd32(w->fatwin + idx) & EOC;
        return true;
    }
    bool m_fat_set(MWork* w, uint32_t cl, uint32_t val) {
        if (!m_fat_window(w, cl)) return false;
        uint64_t idx = (uint64_t)cl * 4u - w->wrel;
        if (idx + 4 > w->wspan) return false;
        uint32_t cur = (rd32(w->fatwin + idx) & 0xF0000000u) | (val & EOC);
        wr32(w->fatwin + idx, cur);
        w->wdirty = true;
        return true;
    }

    bool m_fsinfo_load(MWork* w) {
        w->fs_ok = false;
        w->fs_free = 0xFFFFFFFFu;
        w->fs_next = 0xFFFFFFFFu;
        MediaFatGeom* g = w->g;
        if (!g->fsinfo || g->fsinfo >= g->rsvd || g->bps < 512 || g->bps > 4096) return true;
        uint64_t off = g->vol_base + (uint64_t)g->fsinfo * g->bps;
        if (!m_read(w, off, g->bps, w->fsbuf)) return false;
        if (rd32(w->fsbuf) != 0x41615252u || rd32(w->fsbuf + 484) != 0x61417272u) return true;
        w->fs_ok = true;
        w->fs_free = rd32(w->fsbuf + 488);
        w->fs_next = rd32(w->fsbuf + 492);
        uint32_t cnt = cluster_count(g);
        if (w->fs_free != 0xFFFFFFFFu && w->fs_free > cnt) w->fs_free = 0xFFFFFFFFu;
        if (w->fs_next < 2 || w->fs_next > cnt + 1) w->fs_next = 0xFFFFFFFFu;
        return true;
    }
    bool m_fsinfo_write(MWork* w, uint32_t sec) {
        MediaFatGeom* g = w->g;
        if (!sec || sec >= g->rsvd) return true;
        uint64_t off = g->vol_base + (uint64_t)sec * g->bps;
        if (!m_read(w, off, g->bps, w->fsbuf)) return false;
        if (rd32(w->fsbuf) != 0x41615252u || rd32(w->fsbuf + 484) != 0x61417272u) return true;
        wr32(w->fsbuf + 488, w->fs_free);
        wr32(w->fsbuf + 492, w->fs_next);
        return m_write(w, off, w->fsbuf, g->bps);
    }
    bool m_fsinfo_commit(MWork* w) {
        if (!w->fs_ok) return true;
        MediaFatGeom* g = w->g;
        uint32_t cnt = cluster_count(g);
        if (w->fs_free != 0xFFFFFFFFu && w->fs_free > cnt) w->fs_free = 0xFFFFFFFFu;
        if (w->fs_next < 2 || w->fs_next > cnt + 1) w->fs_next = 0xFFFFFFFFu;
        if (!m_fsinfo_write(w, g->fsinfo)) return false;
        if (g->bkboot && g->bkboot < g->rsvd) {
            uint64_t boff = g->vol_base + (uint64_t)g->bkboot * g->bps;
            if (!m_read(w, boff, g->bps, w->fsbuf)) return false;
            uint32_t sec = rd16(w->fsbuf + 48);
            if (sec && sec < g->rsvd && sec != g->fsinfo) {
                if (!m_fsinfo_write(w, sec)) return false;
            }
        }
        return true;
    }
    void m_fs_reserve(MWork* w, uint32_t cl) {
        uint32_t cnt = cluster_count(w->g);
        if (w->fs_free != 0xFFFFFFFFu && w->fs_free > 0) w->fs_free--;
        if (w->fs_next != 0xFFFFFFFFu) {
            if (cl < cnt + 1) w->fs_next = cl + 1;
            else w->fs_next = 0xFFFFFFFFu;
        }
        (void)cnt;
    }
    void m_fs_release(MWork* w, uint32_t cl) {
        uint32_t cnt = cluster_count(w->g);
        if (w->fs_free != 0xFFFFFFFFu && w->fs_free < cnt) w->fs_free++;
        if (w->fs_next == 0xFFFFFFFFu || cl < w->fs_next) w->fs_next = cl;
    }
    uint32_t m_alloc_cluster(MWork* w) {
        uint32_t cnt = cluster_count(w->g);
        if (!cnt) return 0;
        uint32_t start = w->fs_next;
        if (start < 2 || start > cnt + 1) start = w->g->alloc_hint;
        if (start < 2 || start > cnt + 1) start = 2;
        for (int pass = 0; pass < 2; pass++) {
            uint32_t from = pass == 0 ? start : 2;
            uint32_t to = pass == 0 ? cnt + 2 : start;
            for (uint32_t cl = from; cl < to; cl++) {
                uint32_t v = 1;
                if (!m_fat_get(w, cl, &v)) return 0;
                if (v == 0) {
                    if (!m_fat_set(w, cl, EOC)) return 0;
                    m_fs_reserve(w, cl);
                    w->g->alloc_hint = cl < cnt + 1 ? cl + 1 : 2;
                    return cl;
                }
            }
        }
        return 0;
    }

    bool m_free_chain(MWork* w, uint32_t first, uint32_t size, bool is_dir = false) {
        if (first < 2) return true;
        uint32_t limit = is_dir ? cluster_count(w->g) + 2u : size / w->g->clus + 2;
        if (limit > 0x400000u) limit = 0x400000u;
        uint32_t c = first;
        uint32_t cnt = cluster_count(w->g);
        for (uint32_t i = 0; i < limit && c >= 2 && c <= cnt + 1; i++) {
            uint32_t nx = EOC;
            if (!m_fat_get(w, c, &nx)) return false;
            if (!m_fat_set(w, c, 0)) return false;
            m_fs_release(w, c);
            if (nx >= 0x0FFFFFF8u || nx == 0) break;
            c = nx;
        }
        return true;
    }

    bool m_write_lfn(MWork* w, const MSlot* slots, int n, const uint16_t* name, int n16, uint8_t ck) {
        int i = 0;
        while (i < n) {
            uint32_t c = slots[i].c;
            if (!m_read_clus(w, c, w->dir)) return false;
            int j = i;
            while (j < n && slots[j].c == c) {
                int seq = n - j;
                lfn_entry(w->dir + slots[j].o, name, n16, seq, n, ck, j == 0);
                j++;
            }
            if (!m_write_clus(w, c, w->dir)) return false;
            i = j;
        }
        return true;
    }
    bool m_write_short(MWork* w, uint32_t c, uint32_t o, const uint8_t ent[32]) {
        if (!m_read_clus(w, c, w->dir)) return false;
        for (int k = 0; k < 32; k++) w->dir[o + k] = ent[k];
        return m_write_clus(w, c, w->dir);
    }
    bool m_mark_slots(MWork* w, const MSlot* slots, int n) {
        int i = 0;
        while (i < n) {
            uint32_t c = slots[i].c;
            if (!m_read_clus(w, c, w->dir)) return false;
            int j = i;
            while (j < n && slots[j].c == c) {
                if (slots[j].o + 32 <= w->g->clus) w->dir[slots[j].o] = 0xE5;
                j++;
            }
            if (!m_write_clus(w, c, w->dir)) return false;
            i = j;
        }
        return true;
    }
    bool m_free_entry(MWork* w, const MHit* h) {
        MSlot all[21];
        int n = 0;
        for (int k = 0; k < h->n_lfn && k < 20; k++) all[n++] = h->lfn[k];
        all[n].c = h->ent_c; all[n].o = h->ent_o; n++;
        return m_mark_slots(w, all, n);
    }

    // Mark LFN slots that are not part of a valid long name in front of a short entry as free.
    // A cut while clearing or writing a run can leave such fragments; fsck would report them
    // and they would hold slots.
    int clean_orphan_lfn(MWork* w, uint32_t dc) {
        uint32_t cnt = cluster_count(w->g);
        for (int iter = 0; iter < 4096; iter++) {
            uint32_t c = dc;
            MSlot pend[21], bad[21];
            int pn = 0, bn = 0;
            bool started = false, ok = false, found = false, at_end = false;
            int expect = 0;
            uint8_t ck = 0;
            for (int guard = 0; guard < 65536 && c >= 2 && c <= cnt + 1; guard++) {
                if (!m_read_clus(w, c, w->dir)) return 4;
                for (uint32_t o = 0; o + 32 <= w->g->clus; o += 32) {
                    const uint8_t* e = w->dir + o;
                    if (e[0] == 0) {
                        at_end = true;
                        if (pn > 0) {
                            for (int k = 0; k < pn; k++) bad[bn++] = pend[k];
                            found = true;
                        }
                        break;
                    }
                    if (e[0] == 0xE5) {
                        if (pn > 0) {
                            for (int k = 0; k < pn; k++) bad[bn++] = pend[k];
                            found = true;
                            break;
                        }
                        started = false; ok = false;
                        continue;
                    }
                    if (e[11] == 0x0F) {
                        int seq = e[0] & 0x1F;
                        if (e[0] & 0x40) {
                            if (pn > 0) {
                                for (int k = 0; k < pn; k++) bad[bn++] = pend[k];
                                found = true;
                                break;
                            }
                            if (seq < 1 || seq > 20) {
                                bad[0].c = c; bad[0].o = o; bn = 1; found = true; break;
                            }
                            pn = 0; started = true; ok = true; expect = seq - 1; ck = e[13];
                            pend[pn].c = c; pend[pn].o = o; pn++;
                            continue;
                        }
                        if (started && ok && seq >= 1 && seq == expect && e[13] == ck && pn < 20) {
                            pend[pn].c = c; pend[pn].o = o; pn++;
                            expect = seq - 1;
                            continue;
                        }
                        for (int k = 0; k < pn; k++) bad[bn++] = pend[k];
                        bad[bn].c = c; bad[bn].o = o; bn++;
                        found = true;
                        break;
                    }
                    bool vol = (e[11] & 0x08) != 0;
                    bool dot = e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '));
                    if (vol || dot) {
                        if (pn > 0) {
                            for (int k = 0; k < pn; k++) bad[bn++] = pend[k];
                            found = true;
                            break;
                        }
                        started = false; ok = false;
                        continue;
                    }
                    if (pn > 0) {
                        if (started && ok && expect == 0 && lfn_checksum(e) == ck) {
                            pn = 0; started = false; ok = false;
                        } else {
                            for (int k = 0; k < pn; k++) bad[bn++] = pend[k];
                            found = true;
                            break;
                        }
                    } else {
                        started = false; ok = false;
                    }
                }
                if (found || at_end) break;
                uint32_t nx = EOC;
                if (!m_fat_get(w, c, &nx)) return 4;
                if (nx >= 0x0FFFFFF8u || nx == 0) {
                    if (pn > 0) {
                        for (int k = 0; k < pn; k++) bad[bn++] = pend[k];
                        found = true;
                    }
                    break;
                }
                c = nx;
            }
            if (!found) return 0;
            if (bn > 0 && !m_mark_slots(w, bad, bn)) return 4;
        }
        return 4;
    }

    bool read_short(MWork* w, uint32_t c, uint32_t o, uint8_t ent[32]) {
        if (!m_read_clus(w, c, w->dir)) return false;
        if (o + 32 > w->g->clus) return false;
        for (int k = 0; k < 32; k++) ent[k] = w->dir[o + k];
        return true;
    }

    void fill_hit(MHit* h, uint32_t c, uint32_t o, const uint8_t* e) {
        h->found = true;
        h->is_dir = (e[11] & 0x10) != 0;
        h->ent_c = c; h->ent_o = o;
        h->attr = e[11];
        h->first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
        h->size = rd32(e + 28);
        for (int k = 0; k < 11; k++) h->short11[k] = e[k];
    }

    // want_dir: 1 directory, 0 file, -1 either. compares long and short names, ASCII folded.
    int m_find(MWork* w, uint32_t dc, const char* want, int want_dir, MHit* hit) {
        if (!hit) return 4;
        hit->found = false;
        hit->n_lfn = 0;
        uint16_t lfn[260];
        uint32_t c = dc;
        int run_n = 0, expect = 0;
        bool run_ok = false;
        uint8_t ck = 0;
        MSlot run[20];
        for (int guard = 0; guard < 65536 && c >= 2 && c <= cluster_count(w->g) + 1; guard++) {
            if (!m_read_clus(w, c, w->dir)) return 4;
            for (uint32_t o = 0; o + 32 <= w->g->clus; o += 32) {
                const uint8_t* e = w->dir + o;
                if (e[0] == 0) return 0;
                if (e[0] == 0xE5) { run_n = 0; run_ok = false; continue; }
                if (e[11] == 0x0F) {
                    int seq = e[0] & 0x1F;
                    if (seq < 1 || seq > 20) { run_n = 0; run_ok = false; continue; }
                    if (e[0] & 0x40) {
                        for (int k = 0; k < 260; k++) lfn[k] = 0;
                        run_n = 0; expect = seq; ck = e[13]; run_ok = true;
                    }
                    if (!run_ok || seq != expect || e[13] != ck || run_n >= 20) {
                        run_n = 0; run_ok = false; continue;
                    }
                    int base = (seq - 1) * 13;
                    static const int at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                    for (int k = 0; k < 13; k++) lfn[base + k] = rd16(e + at[k]);
                    run[run_n].c = c; run[run_n].o = o; run_n++;
                    expect = seq - 1;
                    continue;
                }
                if (e[11] & 0x08) { run_n = 0; run_ok = false; continue; }
                if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) {
                    run_n = 0; run_ok = false; continue;
                }
                bool lfn_valid = run_ok && expect == 0 && run_n > 0 && lfn_checksum(e) == ck;
                bool matched = false;
                if (lfn_valid) {
                    char nm[1024];
                    utf16_to_utf8(lfn, (uint32_t)(run_n * 13), nm, (int)sizeof(nm));
                    matched = ascii_fold_eq(nm, want);
                }
                if (!matched) {
                    char sn[32];
                    short_name(e, sn, (int)sizeof(sn));
                    matched = ascii_fold_eq(sn, want);
                }
                bool is_dir = (e[11] & 0x10) != 0;
                bool kind_ok = want_dir < 0 || (want_dir == 1) == is_dir;
                if (matched && kind_ok) {
                    fill_hit(hit, c, o, e);
                    hit->n_lfn = lfn_valid ? run_n : 0;
                    for (int k = 0; k < hit->n_lfn; k++) hit->lfn[k] = run[k];
                    return 0;
                }
                run_n = 0; run_ok = false;
            }
            uint32_t nx = EOC;
            if (!m_fat_get(w, c, &nx)) return 4;
            if (nx >= 0x0FFFFFF8u || nx == 0) break;
            c = nx;
        }
        return 0;
    }

    int split_rel(const char* rel, char comps[8][256], int* nc) {
        int n = 0;
        if (!rel || !rel[0]) return 8;
        for (int i = 0; rel[i]; ) {
            int j = i;
            while (rel[j] && rel[j] != '/') j++;
            int len = j - i;
            if (len <= 0 || len > 255 || n >= 8) return 8;
            for (int k = 0; k < len; k++) comps[n][k] = rel[i + k];
            comps[n][len] = 0;
            if (!name_valid_utf8(comps[n], nullptr)) return 8;
            n++;
            if (!rel[j]) break;
            i = j + 1;
            if (!rel[i]) return 8;
        }
        *nc = n;
        return n > 0 ? 0 : 8;
    }
    int open_parent(MWork* w, const char* rel, char last[256], uint32_t* parent_dc) {
        char comps[8][256];
        int nc = 0;
        int r = split_rel(rel, comps, &nc);
        if (r) return r;
        for (int k = 0; k < 256; k++) last[k] = comps[nc - 1][k];
        MHit h;
        r = m_find(w, w->g->root, "MEDIA", 1, &h);
        if (r) return r;
        if (!h.found) return 2;
        uint32_t dc = h.first;
        if (dc < 2) return 5;
        for (int i = 0; i < nc - 1; i++) {
            r = m_find(w, dc, comps[i], 1, &h);
            if (r) return r;
            if (!h.found) return 2;
            dc = h.first;
            if (dc < 2) return 5;
        }
        *parent_dc = dc;
        return 0;
    }

    // First live file entry in dc whose chain starts at first and is not keep_c/keep_o.
    int find_chain_dup(MWork* w, uint32_t dc, uint32_t first, uint32_t keep_c, uint32_t keep_o,
                       MHit* hit) {
        if (!hit) return 4;
        hit->found = false;
        uint32_t c = dc;
        int run_n = 0, expect = 0;
        bool run_ok = false;
        uint8_t ck = 0;
        MSlot run[20];
        for (int guard = 0; guard < 65536 && c >= 2 && c <= cluster_count(w->g) + 1; guard++) {
            if (!m_read_clus(w, c, w->dir)) return 4;
            for (uint32_t o = 0; o + 32 <= w->g->clus; o += 32) {
                const uint8_t* e = w->dir + o;
                if (e[0] == 0) return 0;
                if (e[0] == 0xE5) { run_n = 0; run_ok = false; continue; }
                if (e[11] == 0x0F) {
                    int seq = e[0] & 0x1F;
                    if (seq < 1 || seq > 20) { run_n = 0; run_ok = false; continue; }
                    if (e[0] & 0x40) {
                        run_n = 0; expect = seq; ck = e[13]; run_ok = true;
                    }
                    if (!run_ok || seq != expect || e[13] != ck || run_n >= 20) {
                        run_n = 0; run_ok = false; continue;
                    }
                    run[run_n].c = c; run[run_n].o = o; run_n++;
                    expect = seq - 1;
                    continue;
                }
                if (e[11] & 0x08) { run_n = 0; run_ok = false; continue; }
                if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) {
                    run_n = 0; run_ok = false; continue;
                }
                bool lfn_valid = run_ok && expect == 0 && run_n > 0 && lfn_checksum(e) == ck;
                bool is_dir = (e[11] & 0x10) != 0;
                uint32_t ent_first = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
                bool same_keep = (c == keep_c && o == keep_o);
                if (!is_dir && !same_keep && ent_first == first) {
                    fill_hit(hit, c, o, e);
                    hit->n_lfn = lfn_valid ? run_n : 0;
                    for (int k = 0; k < hit->n_lfn; k++) hit->lfn[k] = run[k];
                    return 0;
                }
                run_n = 0; run_ok = false;
            }
            uint32_t nx = EOC;
            if (!m_fat_get(w, c, &nx)) return 4;
            if (nx >= 0x0FFFFFF8u || nx == 0) break;
            c = nx;
        }
        return 0;
    }

    int clean_dups(MWork* w, uint32_t dc, uint32_t first, uint32_t keep_c, uint32_t keep_o) {
        if (first < 2) return 0;
        for (int iter = 0; iter < 512; iter++) {
            MHit d;
            int r = find_chain_dup(w, dc, first, keep_c, keep_o, &d);
            if (r) return r;
            if (!d.found) return 0;
            if (!m_free_entry(w, &d)) return 4;
        }
        return 4;
    }

    // Find need free 32-byte slots in the directory at dc, growing its chain when needed.
    // Slots after an end marker are converted to 0xE5 first, a preceding 0xE5 run can be
    // combined with them, and a new cluster is zeroed and flushed before the chain links it.
    int find_free_slots(MWork* w, uint32_t dc, int need, MSlot* out) {
        if (need <= 0 || need > 21) return 8;
        uint32_t c = dc, last = dc;
        uint32_t cnt = cluster_count(w->g);
        for (int guard = 0; guard < 65536 && c >= 2 && c <= cnt + 1; guard++) {
            if (!m_read_clus(w, c, w->dir)) return 4;
            int run_len = 0;
            uint32_t run_start = 0;
            bool marker = false;
            uint32_t marker_o = 0;
            for (uint32_t o = 0; o + 32 <= w->g->clus; o += 32) {
                const uint8_t* e = w->dir + o;
                if (e[0] == 0) { marker = true; marker_o = o; break; }
                if (e[0] == 0xE5) {
                    if (!run_len) run_start = o;
                    run_len++;
                    if (run_len >= need) {
                        for (int k = 0; k < need; k++) {
                            out[k].c = c;
                            out[k].o = run_start + (uint32_t)k * 32;
                        }
                        return 0;
                    }
                } else run_len = 0;
            }
            if (marker) {
                uint32_t tail = (w->g->clus - marker_o) / 32;
                if ((uint32_t)run_len + tail >= (uint32_t)need) {
                    uint32_t start = marker_o - (uint32_t)run_len * 32;
                    for (uint32_t k = marker_o; k + 32 <= w->g->clus; k += 32) w->dir[k] = 0xE5;
                    if (!m_write_clus(w, c, w->dir)) return 4;
                    if (!m_flush(w)) return 4;
                    for (int k = 0; k < need; k++) {
                        out[k].c = c;
                        out[k].o = start + (uint32_t)k * 32;
                    }
                    return 0;
                }
                for (uint32_t k = marker_o; k + 32 <= w->g->clus; k += 32) w->dir[k] = 0xE5;
                if (!m_write_clus(w, c, w->dir)) return 4;
                if (!m_flush(w)) return 4;
            }
            last = c;
            uint32_t nx = EOC;
            if (!m_fat_get(w, c, &nx)) return 4;
            if (nx >= 0x0FFFFFF8u || nx == 0) break;
            if (nx < 2 || nx > cnt + 1) break;
            c = nx;
        }
        uint32_t ext = m_alloc_cluster(w);
        if (!ext) return 6;
        zero_bytes(w->data, w->g->clus);
        if (!m_write_clus(w, ext, w->data)) return 4;
        if (!m_flush(w)) return 4;
        // reserve ext and flush before the directory chain points at it
        if (!m_fat_flush(w)) return 4;
        if (!m_flush(w)) return 4;
        if (!m_fat_set(w, last, ext)) return 4;
        if (!m_fat_flush(w)) return 4;
        if (!m_flush(w)) return 4;
        for (int k = 0; k < need; k++) {
            out[k].c = ext;
            out[k].o = (uint32_t)k * 32;
        }
        return 0;
    }

    bool work_init(MWork* w, MediaFatGeom* g, const MediaFatIo* io) {
        zero_bytes((uint8_t*)w, sizeof(*w));
        w->g = g;
        w->io = io;
        w->wrel = ~0ull;
        w->dir = (uint8_t*)io->alloc(io->ctx, g->clus);
        w->data = (uint8_t*)io->alloc(io->ctx, g->clus);
        w->fatwin = (uint8_t*)io->alloc(io->ctx, 4096);
        w->iobuf = (uint8_t*)io->alloc(io->ctx, 32768);
        w->fsbuf = (uint8_t*)io->alloc(io->ctx, 4096);
        if (!w->dir || !w->data || !w->fatwin || !w->iobuf || !w->fsbuf) {
            if (w->dir) io->free(io->ctx, w->dir, g->clus);
            if (w->data) io->free(io->ctx, w->data, g->clus);
            if (w->fatwin) io->free(io->ctx, w->fatwin, 4096);
            if (w->iobuf) io->free(io->ctx, w->iobuf, 32768);
            if (w->fsbuf) io->free(io->ctx, w->fsbuf, 4096);
            return false;
        }
        return true;
    }
    void work_done(MWork* w) {
        MediaFatGeom* g = w->g;
        const MediaFatIo* io = w->io;
        if (w->dir) io->free(io->ctx, w->dir, g->clus);
        if (w->data) io->free(io->ctx, w->data, g->clus);
        if (w->fatwin) io->free(io->ctx, w->fatwin, 4096);
        if (w->iobuf) io->free(io->ctx, w->iobuf, 32768);
        if (w->fsbuf) io->free(io->ctx, w->fsbuf, 4096);
    }
    bool geom_ok(const MediaFatGeom* g) {
        if (!g || !g->bps || g->bps < 512 || g->bps > 4096 || !g->spc || !g->nfats || !g->fatsz ||
            !g->totsec || g->root < 2 || !g->clus || g->clus > 65536) return false;
        uint32_t cnt = cluster_count(g);
        return cnt >= 1;
    }
    int finish(MWork* w) {
        if (!m_fat_flush(w)) return 4;
        if (!m_flush(w)) return 4;
        if (!m_fsinfo_commit(w)) return 4;
        if (!m_flush(w)) return 4;
        return 0;
    }
}

int MediaFatParseGeom(const uint8_t bs[90], uint64_t vol_base, MediaFatGeom* out) {
    if (!bs || !out) return 1;
    uint32_t bps = rd16(bs + 11);
    uint32_t spc = bs[13];
    uint32_t rsvd = rd16(bs + 14);
    uint32_t nfats = bs[16];
    uint32_t fatsz32 = rd32(bs + 36);
    uint32_t root = rd32(bs + 44);
    uint32_t totsec = rd32(bs + 32);
    const char fs[8] = { 'F','A','T','3','2',' ',' ',' ' };
    for (int i = 0; i < 8; i++) if (bs[82 + i] != (uint8_t)fs[i]) return 1;
    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) || spc == 0 || spc > 128 || nfats == 0 ||
        nfats > 8 || fatsz32 == 0 || totsec == 0 || root < 2 || rd16(bs + 17) != 0 ||
        rd16(bs + 22) != 0) return 1;
    uint64_t clus = (uint64_t)bps * spc;
    if (clus == 0 || clus > 65536) return 1;
    zero_bytes((uint8_t*)out, sizeof(*out));
    out->vol_base = vol_base;
    out->bps = bps;
    out->spc = spc;
    out->rsvd = rsvd;
    out->nfats = nfats;
    out->fatsz = (uint64_t)fatsz32 * bps;
    out->root = root;
    out->totsec = totsec;
    out->clus = (uint32_t)clus;
    out->fat_off = vol_base + (uint64_t)rsvd * bps;
    out->data_off = out->fat_off + (uint64_t)nfats * out->fatsz;
    out->fsinfo = rd16(bs + 48);
    if (out->fsinfo >= rsvd) out->fsinfo = 0;
    out->bkboot = rd16(bs + 50);
    if (!out->bkboot || out->bkboot >= rsvd) out->bkboot = 0;
    out->alloc_hint = 2;
    if (!geom_ok(out)) return 1;
    return 0;
}

int MediaFatRemove(MediaFatGeom* g, const MediaFatIo* io, const char* rel) {
    if (!geom_ok(g) || !io || !rel || !io->read || !io->write || !io->flush || !io->alloc || !io->free)
        return 1;
    MWork w;
    if (!work_init(&w, g, io)) return 4;
    int rc = 4;
    if (m_fsinfo_load(&w)) {
        char last[256];
        uint32_t dc = 0;
        rc = open_parent(&w, rel, last, &dc);
        MHit hit;
        if (rc == 0) rc = m_find(&w, dc, last, -1, &hit);
        if (rc == 0 && !hit.found) rc = 2;
        if (rc == 0 && hit.is_dir) {
            // only an empty folder (just dot entries) may go; the caller removes its files first
            uint32_t c = hit.first;
            uint32_t cnt = cluster_count(w.g);
            for (int guard = 0; rc == 0 && guard < 65536; guard++) {
                if (c < 2 || c > cnt + 1) { rc = hit.first < 2 ? 8 : 4; break; }
                if (!m_read_clus(&w, c, w.dir)) { rc = 4; break; }
                bool end = false;
                for (uint32_t o = 0; o + 32 <= w.g->clus; o += 32) {
                    const uint8_t* e = w.dir + o;
                    if (e[0] == 0) { end = true; break; }
                    if (e[0] == 0xE5 || e[11] == 0x0F) continue;
                    if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) continue;
                    rc = 9;   // not empty
                    break;
                }
                if (rc != 0 || end) break;
                uint32_t nx = EOC;
                if (!m_fat_get(&w, c, &nx)) { rc = 4; break; }
                if (nx >= 0x0FFFFFF8u || nx == 0) break;
                c = nx;
            }
            if (rc == 0 && !m_free_entry(&w, &hit)) rc = 4;
            if (rc == 0 && !m_flush(&w)) rc = 4;
            if (rc == 0 && !m_free_chain(&w, hit.first, 0, true)) rc = 4;
            if (rc == 0 && !m_fat_flush(&w)) rc = 4;
            if (rc == 0 && !m_flush(&w)) rc = 4;
            if (rc == 0) rc = clean_orphan_lfn(&w, dc);
            if (rc == 0) rc = finish(&w);
        } else if (rc == 0) {
            // aliases on the same chain go before the target frees it
            rc = clean_dups(&w, dc, hit.first, hit.ent_c, hit.ent_o);
            if (rc == 0 && !m_free_entry(&w, &hit)) rc = 4;
            // the entry removal is durable before the chain is free
            if (rc == 0 && !m_flush(&w)) rc = 4;
            if (rc == 0 && !m_free_chain(&w, hit.first, hit.size)) rc = 4;
            if (rc == 0 && !m_fat_flush(&w)) rc = 4;
            if (rc == 0 && !m_flush(&w)) rc = 4;
            if (rc == 0) rc = clean_orphan_lfn(&w, dc);
            if (rc == 0) rc = finish(&w);
        }
    }
    work_done(&w);
    return rc;
}

int MediaFatRename(MediaFatGeom* g, const MediaFatIo* io, const char* old_rel, const char* new_rel) {
    if (!geom_ok(g) || !io || !old_rel || !new_rel || !io->read || !io->write || !io->flush ||
        !io->alloc || !io->free) return 1;
    char oc[8][256], nc[8][256];
    int on = 0, nn = 0;
    int r = split_rel(old_rel, oc, &on);
    if (r) return r;
    r = split_rel(new_rel, nc, &nn);
    if (r) return r;
    if (on != nn) return 8;
    for (int i = 0; i < on - 1; i++)
        if (!ascii_fold_eq(oc[i], nc[i])) return 8;
    uint16_t want16[256];
    int n16 = utf8_to_u16(nc[nn - 1], want16, 255);
    if (n16 <= 0) return 8;
    int n_new = (n16 + 12) / 13;
    if (n_new < 1 || n_new > 20) return 8;
    MWork w;
    if (!work_init(&w, g, io)) return 4;
    int rc = 4;
    if (m_fsinfo_load(&w)) {
        char last[256];
        uint32_t dc = 0;
        rc = open_parent(&w, old_rel, last, &dc);
        MHit hit, exist;
        if (rc == 0) rc = m_find(&w, dc, last, 0, &hit);
        if (rc == 0 && !hit.found) rc = 2;
        if (rc == 0) {
            bool same_exact = exact_eq(last, nc[nn - 1]);
            if (same_exact) {
                rc = clean_orphan_lfn(&w, dc);
                if (rc == 0) rc = finish(&w);
            } else {
                rc = m_find(&w, dc, nc[nn - 1], -1, &exist);
                if (rc == 0 && exist.found) {
                    bool same_entry = (exist.ent_c == hit.ent_c && exist.ent_o == hit.ent_o);
                    bool same_chain = (!exist.is_dir && !hit.is_dir && exist.first >= 2 &&
                                       exist.first == hit.first);
                    if (same_entry) {
                        // case-only rename of the same entry is allowed
                    } else if (same_chain) {
                        // a cut between the new entry and the old removal left both; keep the new one
                        rc = clean_dups(&w, dc, exist.first, exist.ent_c, exist.ent_o);
                        if (rc == 0 && !m_flush(&w)) rc = 4;
                        if (rc == 0) rc = clean_orphan_lfn(&w, dc);
                        if (rc == 0) rc = finish(&w);
                        work_done(&w);
                        return rc;
                    } else {
                        rc = 7;
                    }
                }
            }
            if (rc == 0 && !same_exact) {
                // remove older aliases of this chain before moving the chosen entry
                rc = clean_dups(&w, dc, hit.first, hit.ent_c, hit.ent_o);
                if (rc == 0) {
                    uint8_t old_ent[32];
                    if (!read_short(&w, hit.ent_c, hit.ent_o, old_ent)) rc = 4;
                    if (rc == 0) {
                        uint8_t ck = lfn_checksum(old_ent);
                        bool done = false;
                        if (hit.n_lfn >= n_new && hit.n_lfn > 0) {
                            int first = hit.n_lfn - n_new;
                            MSlot chosen[20];
                            for (int k = 0; k < n_new; k++) chosen[k] = hit.lfn[first + k];
                            if (!m_write_lfn(&w, chosen, n_new, want16, n16, ck)) rc = 4;
                            if (rc == 0 && first > 0 && !m_mark_slots(&w, hit.lfn, first)) rc = 4;
                            if (rc == 0 && !m_flush(&w)) rc = 4;
                            done = (rc == 0);
                        } else if (hit.n_lfn > 0) {
                            int extra = n_new - hit.n_lfn;
                            uint32_t c0 = hit.lfn[0].c;
                            bool ok = true;
                            if (hit.lfn[0].o < (uint32_t)extra * 32) ok = false;
                            if (ok && !m_read_clus(&w, c0, w.dir)) ok = false;
                            if (ok) {
                                for (int k = 1; k <= extra; k++) {
                                    uint32_t oo = hit.lfn[0].o - (uint32_t)k * 32;
                                    if (w.dir[oo] != 0xE5) { ok = false; break; }
                                }
                            }
                            if (ok) {
                                MSlot chosen[20];
                                for (int k = 0; k < extra; k++) {
                                    chosen[k].c = c0;
                                    chosen[k].o = hit.lfn[0].o - (uint32_t)(extra - k) * 32;
                                }
                                for (int k = 0; k < hit.n_lfn; k++) chosen[extra + k] = hit.lfn[k];
                                if (!m_write_lfn(&w, chosen, n_new, want16, n16, ck)) rc = 4;
                                if (rc == 0 && !m_flush(&w)) rc = 4;
                                done = (rc == 0);
                            }
                        }
                        if (!done && rc == 0) {
                            int need = n_new + 1;
                            MSlot all[21];
                            rc = find_free_slots(&w, dc, need, all);
                            if (rc == 0) {
                                if (!m_write_lfn(&w, all, n_new, want16, n16, ck)) rc = 4;
                            }
                            if (rc == 0 && !m_write_short(&w, all[n_new].c, all[n_new].o, old_ent)) rc = 4;
                            // new LFN + short entry durable before the old entry goes
                            if (rc == 0 && !m_flush(&w)) rc = 4;
                            if (rc == 0 && !m_free_entry(&w, &hit)) rc = 4;
                            if (rc == 0 && !m_flush(&w)) rc = 4;
                        }
                    }
                }
                if (rc == 0) rc = clean_orphan_lfn(&w, dc);
                if (rc == 0) rc = finish(&w);
            }
        }
    }
    work_done(&w);
    return rc;
}
