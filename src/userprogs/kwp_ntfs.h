// a small read-only ntfs reader in one header with static functions. the disk is
// untrusted, so every length and offset is bounds checked. supports normal $DATA,
// sparse runs, attribute lists, fragmented $MFT, index dirs; not compressed/encrypted.
#ifndef KWP_NTFS_H
#define KWP_NTFS_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#define KWN_API static __attribute__((unused))

#define KWN_E_NOENT   (-1)
#define KWN_E_COMPR   (-2)
#define KWN_E_NOTDIR  (-3)
#define KWN_E_IO      (-5)
#define KWN_E_CORRUPT (-6)
#define KWN_E_NOMEM   (-12)

typedef struct kwn_vol kwn_vol;
typedef struct { uint64_t mft_ref; uint64_t size; int is_dir; } kwn_file;
typedef long (*kwn_read_fn)(void* ctx, void* buf, unsigned long len, unsigned long long off);

typedef struct { uint64_t vcn; int64_t lcn; uint64_t len; } kwn_run; // lcn < 0 = sparse

typedef struct kwn_attr {
    int refcnt;
    int resident;
    int nfrag, have;
    uint32_t flags;          // raw attribute flags of the first fragment
    uint8_t* rdata;          // resident copy
    uint64_t size, init;
    kwn_run* runs;
    int nruns, cap;
} kwn_attr;

#define KWN_CACHE 4
struct kwn_vol {
    kwn_read_fn rd;
    void* ctx;
    unsigned long long part_off;
    uint32_t bps, cs, rec_size;
    uint64_t total_clusters, mft_lcn;
    kwn_attr* mft;
    pthread_mutex_t lock;
    struct { uint64_t ref; kwn_attr* a; } cache[KWN_CACHE];
    int cache_next;
};

// little endian helpers
static inline uint16_t kwn_u16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t kwn_u32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static inline uint64_t kwn_u64(const uint8_t* p) { return (uint64_t)kwn_u32(p) | ((uint64_t)kwn_u32(p + 4) << 32); }

#define KWN_REFMASK 0xFFFFFFFFFFFFULL

// device io
static int kwn_dev_read(kwn_vol* v, void* buf, uint64_t len, uint64_t off)
{
    uint8_t* p = (uint8_t*)buf;
    if (off > (1ULL << 62) || len > (1ULL << 40)) return KWN_E_IO;
    while (len) {
        unsigned long n = len > (1u << 24) ? (1u << 24) : (unsigned long)len;
        long r = v->rd(v->ctx, p, n, v->part_off + off);
        if (r <= 0 || (unsigned long)r > n) return KWN_E_IO;
        p += r; off += (uint64_t)r; len -= (uint64_t)r;
    }
    return 0;
}

// attr objects
static void kwn_attr_put(kwn_attr* a)
{
    if (!a) return;
    if (__atomic_sub_fetch(&a->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
        free(a->rdata); free(a->runs); free(a);
    }
}

// read len bytes at off from the attribute value; clamps to size, returns bytes or <0
static long kwn_attr_read(kwn_vol* v, const kwn_attr* a, void* buf, uint64_t len, uint64_t off)
{
    if (off >= a->size) return 0;
    if (len > a->size - off) len = a->size - off;
    if (len > (1ULL << 40)) len = 1ULL << 40;
    uint8_t* out = (uint8_t*)buf;
    if (a->resident) { memcpy(out, a->rdata + off, len); return (long)len; }
    uint64_t done = 0;
    while (done < len) {
        uint64_t pos = off + done, vcn = pos / v->cs;
        int lo = 0, hi = a->nruns - 1, idx = -1;
        while (lo <= hi) {
            int m = (lo + hi) / 2;
            const kwn_run* r = &a->runs[m];
            if (vcn < r->vcn) hi = m - 1;
            else if (vcn >= r->vcn + r->len) lo = m + 1;
            else { idx = m; break; }
        }
        if (idx < 0) return KWN_E_IO;
        const kwn_run* r = &a->runs[idx];
        // a crafted runlist must not make the byte offset wrap around.
        if (r->len > UINT64_MAX - r->vcn || r->vcn + r->len > UINT64_MAX / v->cs) return KWN_E_CORRUPT;
        uint64_t run_end = (r->vcn + r->len) * v->cs;
        if (run_end <= pos) return KWN_E_CORRUPT;
        uint64_t n = len - done;
        if (n > run_end - pos) n = run_end - pos;
        if (pos >= a->init || r->lcn < 0) {
            memset(out + done, 0, n);
        } else {
            if (n > a->init - pos) n = a->init - pos;
            uint64_t dev = (uint64_t)r->lcn * v->cs + (pos - r->vcn * v->cs);
            int rc = kwn_dev_read(v, out + done, n, dev);
            if (rc < 0) return rc;
        }
        done += n;
    }
    return (long)done;
}

// runlist decoding
static int kwn_add_runs(kwn_vol* v, kwn_attr* a, const uint8_t* p, const uint8_t* end, uint64_t vcn)
{
    int64_t lcn = 0;
    if (vcn > (1ULL << 42)) return KWN_E_CORRUPT;
    if (a->nruns) {
        const kwn_run* l = &a->runs[a->nruns - 1];
        if (vcn < l->vcn + l->len) return KWN_E_CORRUPT;
    }
    while (p < end && *p) {
        unsigned hl = *p & 0xF, ho = *p >> 4;
        p++;
        if (hl == 0 || hl > 8 || ho > 8 || (size_t)(end - p) < (size_t)hl + ho) return KWN_E_CORRUPT;
        uint64_t len = 0;
        for (unsigned i = 0; i < hl; i++) len |= (uint64_t)p[i] << (8 * i);
        p += hl;
        if (len == 0 || len >= (1ULL << 40)) return KWN_E_CORRUPT;
        int64_t cur = -1;
        if (ho) {
            uint64_t d = 0;
            for (unsigned i = 0; i < ho; i++) d |= (uint64_t)p[i] << (8 * i);
            if ((p[ho - 1] & 0x80) && ho < 8) d |= ~0ULL << (8 * ho);
            p += ho;
            int64_t delta = (int64_t)d;
            if (delta > (1LL << 50) || delta < -(1LL << 50)) return KWN_E_CORRUPT;
            lcn += delta;
            if (lcn < 0 || (uint64_t)lcn + len > v->total_clusters + 1) return KWN_E_CORRUPT;
            cur = lcn;
        }
        if (a->nruns >= a->cap) {
            if (a->cap >= (1 << 21)) return KWN_E_CORRUPT;
            int nc = a->cap ? a->cap * 2 : 16;
            kwn_run* nr = (kwn_run*)realloc(a->runs, (size_t)nc * sizeof(kwn_run));
            if (!nr) return KWN_E_NOMEM;
            a->runs = nr; a->cap = nc;
        }
        a->runs[a->nruns].vcn = vcn;
        a->runs[a->nruns].lcn = cur;
        a->runs[a->nruns].len = len;
        a->nruns++;
        vcn += len;
        if (vcn > (1ULL << 42)) return KWN_E_CORRUPT;
    }
    return 0;
}

// MFT record / attribute walking
static int kwn_fixup(uint8_t* b, uint32_t size, const char* magic)
{
    if (memcmp(b, magic, 4)) return KWN_E_IO;
    uint32_t uo = kwn_u16(b + 4), uc = kwn_u16(b + 6);
    if (size % 512 || uc < 2 || uc - 1 != size / 512 || uo < 8 || uo + uc * 2 > size) return KWN_E_CORRUPT;
    uint16_t usn = kwn_u16(b + uo);
    for (uint32_t i = 1; i < uc; i++) {
        uint8_t* e = b + i * 512 - 2;
        if (kwn_u16(e) != usn) return KWN_E_CORRUPT;
        e[0] = b[uo + i * 2]; e[1] = b[uo + i * 2 + 1];
    }
    return 0;
}

// next valid attribute in a record, NULL at end or on corruption
static const uint8_t* kwn_next_attr(const uint8_t* rec, uint32_t used, uint32_t* off)
{
    uint32_t o = *off;
    if (o > used || used - o < 16) return NULL;
    const uint8_t* a = rec + o;
    if (kwn_u32(a) == 0xFFFFFFFFu) return NULL;
    uint32_t len = kwn_u32(a + 4);
    if (len < 0x18 || (len & 7) || len > used - o) return NULL;
    if (a[8]) {
        if (len < 0x40 || kwn_u16(a + 0x20) > len) return NULL;
    } else {
        uint32_t vo = kwn_u16(a + 0x14), vl = kwn_u32(a + 0x10);
        if (vo > len || vl > len - vo) return NULL;
    }
    uint32_t no = kwn_u16(a + 0xA);
    if (no > len || 2u * a[9] > len - no) return NULL;
    *off = o + len;
    return a;
}

static int kwn_u16name_eq(const uint8_t* p, unsigned nl, const char* name)
{
    if (!name) return nl == 0;
    if (strlen(name) != nl) return 0;
    for (unsigned i = 0; i < nl; i++)
        if (kwn_u16(p + 2 * i) != (uint8_t)name[i]) return 0;
    return 1;
}
static int kwn_name_eq(const uint8_t* a, const char* name)
{
    return kwn_u16name_eq(a + kwn_u16(a + 0xA), a[9], name);
}

// read + fixup one base or extension record into buf (rec_size bytes)
static int kwn_read_record(kwn_vol* v, uint64_t ref, uint8_t* buf)
{
    uint64_t n = ref & KWN_REFMASK;
    if (n > (1ULL << 36)) return KWN_E_NOENT;
    long r = kwn_attr_read(v, v->mft, buf, v->rec_size, n * v->rec_size);
    if (r != (long)v->rec_size) return r < 0 ? (int)r : KWN_E_NOENT;
    int rc = kwn_fixup(buf, v->rec_size, "FILE");
    if (rc < 0) return rc;
    if (!(kwn_u16(buf + 0x16) & 1)) return KWN_E_NOENT;
    uint32_t fa = kwn_u16(buf + 0x14), used = kwn_u32(buf + 0x18);
    if (fa < 0x18 || (fa & 7) || used > v->rec_size || used < fa + 8) return KWN_E_CORRUPT;
    return 0;
}

// fold one attribute fragment into the attr object
static int kwn_take_frag(kwn_vol* v, kwn_attr* a, const uint8_t* at)
{
    uint32_t len = kwn_u32(at + 4);
    if (!at[8]) {
        if (a->nfrag || a->nruns) return KWN_E_CORRUPT;
        uint32_t vl = kwn_u32(at + 0x10), vo = kwn_u16(at + 0x14);
        a->rdata = (uint8_t*)malloc(vl ? vl : 1);
        if (!a->rdata) return KWN_E_NOMEM;
        memcpy(a->rdata, at + vo, vl);
        a->resident = 1; a->size = a->init = vl; a->flags = kwn_u16(at + 0xC);
        a->have = 1; a->nfrag++;
        return 0;
    }
    if (a->resident) return KWN_E_CORRUPT;
    uint64_t low = kwn_u64(at + 0x10);
    uint32_t ro = kwn_u16(at + 0x20);
    if (low == 0) {
        a->size = kwn_u64(at + 0x30); a->init = kwn_u64(at + 0x38);
        if (a->size > (1ULL << 62)) return KWN_E_CORRUPT;
        if (a->init > a->size) a->init = a->size;
        a->flags = kwn_u16(at + 0xC);
        a->have = 1;
    }
    a->nfrag++;
    return kwn_add_runs(v, a, at + ro, at + len, low);
}

static int kwn_load_attr(kwn_vol* v, uint64_t ref, uint32_t type, const char* name, int use_list, kwn_attr** out)
{
    *out = NULL;
    uint8_t* rec = (uint8_t*)malloc(v->rec_size);
    if (!rec) return KWN_E_NOMEM;
    int rc = kwn_read_record(v, ref, rec);
    if (rc < 0) { free(rec); return rc; }
    kwn_attr* a = (kwn_attr*)calloc(1, sizeof(*a));
    if (!a) { free(rec); return KWN_E_NOMEM; }
    a->refcnt = 1;
    uint32_t used = kwn_u32(rec + 0x18), off = kwn_u16(rec + 0x14);
    const uint8_t* at;
    int has_list = 0;
    if (use_list) {
        uint32_t o2 = off;
        while ((at = kwn_next_attr(rec, used, &o2)) != NULL)
            if (kwn_u32(at) == 0x20 && kwn_name_eq(at, NULL)) { has_list = 1; break; }
    }
    if (!has_list) {
        while (rc == 0 && (at = kwn_next_attr(rec, used, &off)) != NULL)
            if (kwn_u32(at) == type && kwn_name_eq(at, name)) rc = kwn_take_frag(v, a, at);
    } else {
        kwn_attr* la = NULL;
        uint8_t *lbuf = NULL, *ext = NULL;
        rc = kwn_load_attr(v, ref, 0x20, NULL, 0, &la);
        if (rc == 0 && (la->size > (4u << 20) || la->size < 0x1A)) rc = KWN_E_CORRUPT;
        if (rc == 0) {
            lbuf = (uint8_t*)malloc((size_t)la->size);
            if (!lbuf) rc = KWN_E_NOMEM;
            else if (kwn_attr_read(v, la, lbuf, la->size, 0) != (long)la->size) rc = KWN_E_IO;
        }
        uint64_t ls = la ? la->size : 0;
        uint64_t o = 0;
        while (rc == 0 && o + 0x1A <= ls) {
            const uint8_t* e = lbuf + o;
            uint32_t elen = kwn_u16(e + 4), nl = e[6], no = e[7];
            if (elen < 0x1A || o + elen > ls || no + 2 * nl > elen) { rc = KWN_E_CORRUPT; break; }
            o += elen;
            if (kwn_u32(e) != type || !kwn_u16name_eq(e + no, nl, name)) continue;
            uint64_t svcn = kwn_u64(e + 8), eref = kwn_u64(e + 0x10);
            const uint8_t* src = rec;
            if ((eref & KWN_REFMASK) != (ref & KWN_REFMASK)) {
                if (!ext) { ext = (uint8_t*)malloc(v->rec_size); if (!ext) { rc = KWN_E_NOMEM; break; } }
                rc = kwn_read_record(v, eref, ext);
                if (rc < 0) break;
                if ((kwn_u64(ext + 0x20) & KWN_REFMASK) != (ref & KWN_REFMASK)) { rc = KWN_E_CORRUPT; break; }
                src = ext;
            }
            uint32_t u2 = kwn_u32(src + 0x18), o2 = kwn_u16(src + 0x14);
            while ((at = kwn_next_attr(src, u2, &o2)) != NULL) {
                if (kwn_u32(at) != type || !kwn_name_eq(at, name)) continue;
                if (at[8] && kwn_u64(at + 0x10) != svcn) continue;
                if (!at[8] && a->nfrag) continue;
                rc = kwn_take_frag(v, a, at);
                break;
            }
        }
        free(lbuf); free(ext);
        kwn_attr_put(la);
    }
    free(rec);
    if (rc == 0 && a->nfrag == 0) rc = KWN_E_NOENT;
    if (rc == 0 && !a->have) rc = KWN_E_CORRUPT;
    if (rc < 0) { kwn_attr_put(a); return rc; }
    *out = a;
    return 0;
}

// file info
static int kwn_file_info(kwn_vol* v, uint64_t ref, kwn_file* out)
{
    uint8_t* rec = (uint8_t*)malloc(v->rec_size);
    if (!rec) return KWN_E_NOMEM;
    int rc = kwn_read_record(v, ref, rec);
    if (rc < 0) { free(rec); return rc; }
    out->mft_ref = ref; out->size = 0;
    out->is_dir = (kwn_u16(rec + 0x16) & 2) != 0;
    if (!out->is_dir) {
        uint32_t used = kwn_u32(rec + 0x18), off = kwn_u16(rec + 0x14);
        const uint8_t* at;
        int found = 0, list = 0;
        while ((at = kwn_next_attr(rec, used, &off)) != NULL) {
            uint32_t t = kwn_u32(at);
            if (t == 0x20) list = 1;
            if (t == 0x80 && kwn_name_eq(at, NULL)) {
                if (!at[8]) { out->size = kwn_u32(at + 0x10); found = 1; }
                else if (kwn_u64(at + 0x10) == 0) { out->size = kwn_u64(at + 0x30); found = 1; }
            }
        }
        if (!found && list) {
            kwn_attr* a;
            if (kwn_load_attr(v, ref, 0x80, NULL, 1, &a) == 0) { out->size = a->size; kwn_attr_put(a); }
        }
    }
    free(rec);
    return 0;
}

// data attribute cache (refcounted, mutex protected)
static int kwn_check_reparse(kwn_vol* v, uint64_t ref)
{
    uint8_t* rec = (uint8_t*)malloc(v->rec_size);
    if (!rec) return KWN_E_NOMEM;
    int rc = kwn_read_record(v, ref, rec);
    if (rc == 0) {
        uint32_t used = kwn_u32(rec + 0x18), off = kwn_u16(rec + 0x14);
        const uint8_t* at;
        while ((at = kwn_next_attr(rec, used, &off)) != NULL) {
            if (kwn_u32(at) == 0xC0 && !at[8] && kwn_u32(at + 0x10) >= 4) {
                uint32_t tag = kwn_u32(at + kwn_u16(at + 0x14));
                if (tag == 0x80000017u || (tag & 0xFFFF0FFFu) == 0x9000001Au) { rc = KWN_E_COMPR; break; }
            }
        }
    }
    free(rec);
    return rc;
}

static int kwn_get_data(kwn_vol* v, uint64_t ref, kwn_attr** out)
{
    pthread_mutex_lock(&v->lock);
    for (int i = 0; i < KWN_CACHE; i++)
        if (v->cache[i].a && v->cache[i].ref == ref) {
            kwn_attr* a = v->cache[i].a;
            __atomic_add_fetch(&a->refcnt, 1, __ATOMIC_ACQ_REL);
            pthread_mutex_unlock(&v->lock);
            *out = a;
            return 0;
        }
    pthread_mutex_unlock(&v->lock);
    int rc = kwn_check_reparse(v, ref);
    if (rc < 0) return rc;
    kwn_attr* a;
    rc = kwn_load_attr(v, ref, 0x80, NULL, 1, &a);
    if (rc < 0) return rc;
    pthread_mutex_lock(&v->lock);
    int s = v->cache_next++ % KWN_CACHE;
    kwn_attr* old = v->cache[s].a;
    v->cache[s].ref = ref; v->cache[s].a = a;
    __atomic_add_fetch(&a->refcnt, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&v->lock);
    kwn_attr_put(old);
    *out = a;
    return 0;
}

// charset
static uint16_t kwn_up(uint16_t c)
{
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? (uint16_t)(c - 32) : c;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return (uint16_t)(c - 32);
    if (c == 0xFF) return 0x178;
    if (c == 0xB5) return 0x39C;
    if (c >= 0x3B1 && c <= 0x3C9) return c == 0x3C2 ? 0x3A3 : (uint16_t)(c - 0x20);
    if (c >= 0x430 && c <= 0x44F) return (uint16_t)(c - 0x20);
    if (c >= 0x450 && c <= 0x45F) return (uint16_t)(c - 0x50);
    return c;
}

// out must hold 4*n+1 bytes
static int kwn_u16_to_u8(const uint8_t* s, int n, char* out)
{
    char* o = out;
    for (int i = 0; i < n; i++) {
        uint32_t c = kwn_u16(s + 2 * i), cp = c;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
            uint32_t d = kwn_u16(s + 2 * i + 2);
            if (d >= 0xDC00 && d < 0xE000) { cp = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i++; }
            else cp = 0xFFFD;
        } else if (c >= 0xD800 && c < 0xE000) cp = 0xFFFD;
        if (cp < 0x80) *o++ = (char)cp;
        else if (cp < 0x800) { *o++ = (char)(0xC0 | (cp >> 6)); *o++ = (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { *o++ = (char)(0xE0 | (cp >> 12)); *o++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *o++ = (char)(0x80 | (cp & 0x3F)); }
        else { *o++ = (char)(0xF0 | (cp >> 18)); *o++ = (char)(0x80 | ((cp >> 12) & 0x3F)); *o++ = (char)(0x80 | ((cp >> 6) & 0x3F)); *o++ = (char)(0x80 | (cp & 0x3F)); }
    }
    *o = 0;
    return (int)(o - out);
}

// utf-8 component -> utf-16 units; returns count or -1 (invalid / over 255)
static int kwn_u8_to_u16(const char* s, int len, uint16_t* q)
{
    int n = 0;
    for (int i = 0; i < len;) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp; int extra;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else return -1;
        if (i + 1 + extra > len) return -1;
        for (int k = 1; k <= extra; k++) {
            uint8_t d = (uint8_t)s[i + k];
            if ((d & 0xC0) != 0x80) return -1;
            cp = (cp << 6) | (d & 0x3F);
        }
        i += 1 + extra;
        if (cp > 0x10FFFF) return -1;
        if (cp >= 0x10000) {
            if (n + 2 > 255) return -1;
            cp -= 0x10000;
            q[n++] = (uint16_t)(0xD800 + (cp >> 10)); q[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            if (n + 1 > 255) return -1;
            q[n++] = (uint16_t)cp;
        }
    }
    return n;
}

// directory index walk
typedef int (*kwn_icb)(void* u, const uint8_t* key, uint32_t klen, uint64_t ref);
typedef struct {
    kwn_vol* v; kwn_attr* alloc; uint32_t ibs; uint64_t unit, nblk;
    uint8_t* visited; kwn_icb cb; void* u;
} kwn_dctx;

static int kwn_visit(kwn_dctx* d, uint64_t vcn, int depth);

// returns 0 done, >0 callback asked to stop, <0 error
static int kwn_walk(kwn_dctx* d, const uint8_t* b, uint32_t start, uint32_t end, int depth)
{
    uint32_t o = start;
    while (o + 0x10 <= end) {
        uint64_t ref = kwn_u64(b + o);
        uint32_t el = kwn_u16(b + o + 8), kl = kwn_u16(b + o + 10), fl = kwn_u16(b + o + 12);
        if (el < 0x10 || (el & 7) || el > end - o) return KWN_E_CORRUPT;
        if (fl & 1) {
            if (el < 0x18) return KWN_E_CORRUPT;
            int rc = kwn_visit(d, kwn_u64(b + o + el - 8), depth + 1);
            if (rc) return rc;
        }
        if (fl & 2) break;
        if (kl < 0x42 || 0x10 + kl > el) return KWN_E_CORRUPT;
        const uint8_t* key = b + o + 0x10;
        if (0x42u + 2u * key[0x40] > kl) return KWN_E_CORRUPT;
        if (d->cb(d->u, key, kl, ref)) return 1;
        o += el;
    }
    return 0;
}

static int kwn_visit(kwn_dctx* d, uint64_t vcn, int depth)
{
    if (depth > 24 || !d->alloc || d->alloc->resident || vcn > (1ULL << 40)) return KWN_E_CORRUPT;
    uint64_t off = vcn * d->unit;
    if (off % d->ibs || off + d->ibs > d->alloc->size) return KWN_E_CORRUPT;
    uint64_t idx = off / d->ibs;
    if (idx >= d->nblk) return KWN_E_CORRUPT;
    if (d->visited[idx >> 3] & (1u << (idx & 7))) return 0;
    d->visited[idx >> 3] |= (uint8_t)(1u << (idx & 7));
    uint8_t* b = (uint8_t*)malloc(d->ibs);
    if (!b) return KWN_E_NOMEM;
    int rc;
    long r = kwn_attr_read(d->v, d->alloc, b, d->ibs, off);
    if (r != (long)d->ibs) { free(b); return r < 0 ? (int)r : KWN_E_IO; }
    rc = kwn_fixup(b, d->ibs, "INDX");
    if (rc == 0 && kwn_u64(b + 0x10) != vcn) rc = KWN_E_CORRUPT;
    if (rc == 0) {
        uint64_t s = 0x18ull + kwn_u32(b + 0x18), e = 0x18ull + kwn_u32(b + 0x1C);
        if (e > d->ibs || s > e) rc = KWN_E_CORRUPT;
        else rc = kwn_walk(d, b, (uint32_t)s, (uint32_t)e, depth);
    }
    free(b);
    return rc;
}

// iterate all $FILE_NAME index entries of a directory; returns 0 / <0
static int kwn_dir_iter(kwn_vol* v, uint64_t ref, kwn_icb cb, void* u)
{
    kwn_attr *root = NULL, *alloc = NULL;
    uint8_t* rec = (uint8_t*)malloc(v->rec_size);
    if (!rec) return KWN_E_NOMEM;
    int rc = kwn_read_record(v, ref, rec);
    int isdir = rc == 0 && (kwn_u16(rec + 0x16) & 2);
    free(rec);
    if (rc < 0) return rc;
    if (!isdir) return KWN_E_NOTDIR;
    rc = kwn_load_attr(v, ref, 0x90, "$I30", 1, &root);
    if (rc < 0) return rc == KWN_E_NOENT ? KWN_E_CORRUPT : rc;
    kwn_dctx d; memset(&d, 0, sizeof d);
    d.v = v; d.cb = cb; d.u = u;
    if (!root->resident || root->size < 0x20) { kwn_attr_put(root); return KWN_E_CORRUPT; }
    uint32_t ibs = kwn_u32(root->rdata + 8);
    rc = kwn_load_attr(v, ref, 0xA0, "$I30", 1, &alloc);
    if (rc == KWN_E_NOENT) rc = 0;
    if (rc == 0 && alloc) {
        if (alloc->resident || ibs < 512 || ibs > (1u << 20) || (ibs & 511) || alloc->size / ibs > (1u << 24)) rc = KWN_E_CORRUPT;
        else {
            d.alloc = alloc; d.ibs = ibs; d.unit = v->cs <= ibs ? v->cs : 512;
            d.nblk = alloc->size / ibs;
            d.visited = (uint8_t*)calloc((size_t)(d.nblk / 8 + 1), 1);
            if (!d.visited) rc = KWN_E_NOMEM;
        }
    }
    if (rc == 0) {
        uint64_t s = 0x10ull + kwn_u32(root->rdata + 0x10), e = 0x10ull + kwn_u32(root->rdata + 0x14);
        if (e > root->size || s > e) rc = KWN_E_CORRUPT;
        else rc = kwn_walk(&d, root->rdata, (uint32_t)s, (uint32_t)e, 0);
    }
    free(d.visited);
    kwn_attr_put(alloc);
    kwn_attr_put(root);
    return rc > 0 ? 0 : rc;
}

// public API
KWN_API int kwn_probe(kwn_read_fn rd, void* ctx, unsigned long long part_off)
{
    uint8_t bs[512];
    if (rd(ctx, bs, 512, part_off) != 512) return 0;
    return !memcmp(bs + 3, "NTFS    ", 8) && bs[510] == 0x55 && bs[511] == 0xAA;
}

KWN_API void kwn_close(kwn_vol* v)
{
    if (!v) return;
    for (int i = 0; i < KWN_CACHE; i++) kwn_attr_put(v->cache[i].a);
    kwn_attr_put(v->mft);
    pthread_mutex_destroy(&v->lock);
    free(v);
}

KWN_API kwn_vol* kwn_open(kwn_read_fn rd, void* ctx, unsigned long long part_off, char* err, int errcap)
{
#define KWN_FAIL(msg) do { if (err && errcap > 0) snprintf(err, (size_t)errcap, "%s", msg); kwn_close(v); return NULL; } while (0)
    kwn_vol* v = (kwn_vol*)calloc(1, sizeof(*v));
    if (!v) { if (err && errcap > 0) snprintf(err, (size_t)errcap, "no memory"); return NULL; }
    pthread_mutex_init(&v->lock, NULL);
    v->rd = rd; v->ctx = ctx; v->part_off = part_off;
    uint8_t bs[512];
    if (rd(ctx, bs, 512, part_off) != 512) KWN_FAIL("boot sector read failed");
    if (memcmp(bs + 3, "NTFS    ", 8) || bs[510] != 0x55 || bs[511] != 0xAA) KWN_FAIL("not an NTFS boot sector");
    uint32_t bps = kwn_u16(bs + 0xB);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1))) KWN_FAIL("bad bytes per sector");
    uint32_t spcb = bs[0xD], spc;
    if (spcb == 0) KWN_FAIL("bad sectors per cluster");
    if (spcb <= 0x80) { if (spcb & (spcb - 1)) KWN_FAIL("bad sectors per cluster"); spc = spcb; }
    else { uint32_t sh = 256 - spcb; if (sh > 16) KWN_FAIL("bad sectors per cluster"); spc = 1u << sh; }
    uint64_t cs = (uint64_t)bps * spc;
    if (cs > (1u << 26)) KWN_FAIL("cluster too large");
    v->bps = bps; v->cs = (uint32_t)cs;
    uint64_t total = kwn_u64(bs + 0x28);
    v->total_clusters = total / spc;
    v->mft_lcn = kwn_u64(bs + 0x30);
    if (v->total_clusters == 0 || v->mft_lcn >= v->total_clusters) KWN_FAIL("bad mft lcn");
    int8_t cpr = (int8_t)bs[0x40];
    uint64_t rs;
    if (cpr > 0) rs = (uint64_t)cpr * cs;
    else if (cpr < 0 && -cpr <= 16) rs = 1ull << (-cpr);
    else KWN_FAIL("bad mft record size");
    if (rs < 512 || rs > 65536 || (rs & (rs - 1))) KWN_FAIL("bad mft record size");
    v->rec_size = (uint32_t)rs;
    // bootstrap: a one-record view of $MFT to read record 0
    kwn_attr* tmp = (kwn_attr*)calloc(1, sizeof(*tmp));
    if (!tmp) KWN_FAIL("no memory");
    tmp->refcnt = 1; tmp->size = tmp->init = rs;
    tmp->runs = (kwn_run*)malloc(sizeof(kwn_run));
    if (!tmp->runs) { kwn_attr_put(tmp); KWN_FAIL("no memory"); }
    tmp->cap = tmp->nruns = 1;
    tmp->runs[0].vcn = 0; tmp->runs[0].lcn = (int64_t)v->mft_lcn; tmp->runs[0].len = (rs + cs - 1) / cs;
    v->mft = tmp;
    kwn_attr* m;
    if (kwn_load_attr(v, 0, 0x80, NULL, 0, &m) < 0) KWN_FAIL("cannot read $MFT record");
    kwn_attr_put(tmp); v->mft = m;
    if (m->resident || m->size < rs) KWN_FAIL("bad $MFT data");
    if (kwn_load_attr(v, 0, 0x80, NULL, 1, &m) < 0) KWN_FAIL("cannot read $MFT attribute list");
    kwn_attr_put(v->mft); v->mft = m;
    if (m->resident || m->size < rs) KWN_FAIL("bad $MFT data");
    kwn_file root;
    if (kwn_file_info(v, 5, &root) < 0 || !root.is_dir) KWN_FAIL("cannot read root directory");
    return v;
#undef KWN_FAIL
}

typedef struct { uint16_t q[256]; int qn; uint64_t found; } kwn_lk;
static int kwn_lookup_cb(void* u, const uint8_t* key, uint32_t klen, uint64_t ref)
{
    (void)klen;
    kwn_lk* l = (kwn_lk*)u;
    if (key[0x41] == 2 || key[0x40] != l->qn) return 0;
    for (int i = 0; i < l->qn; i++)
        if (kwn_up(kwn_u16(key + 0x42 + 2 * i)) != kwn_up(l->q[i])) return 0;
    l->found = ref;
    return 1;
}

KWN_API int kwn_lookup(kwn_vol* v, const char* path, kwn_file* out)
{
    uint64_t cur = 5;
    const char* p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* s = p;
        while (*p && *p != '/') p++;
        int len = (int)(p - s);
        if (len == 1 && s[0] == '.') continue;
        kwn_lk l; l.found = 0;
        l.qn = kwn_u8_to_u16(s, len, l.q);
        if (l.qn < 0 || (len == 2 && s[0] == '.' && s[1] == '.')) return KWN_E_NOENT;
        int rc = kwn_dir_iter(v, cur, kwn_lookup_cb, &l);
        if (rc < 0) return rc;
        if (!l.found) return KWN_E_NOENT;
        cur = l.found;
    }
    return kwn_file_info(v, cur, out);
}

KWN_API long kwn_pread(kwn_vol* v, const kwn_file* f, void* buf, unsigned long len, unsigned long long off)
{
    if (f->is_dir) return KWN_E_NOTDIR;
    kwn_attr* a;
    int rc = kwn_get_data(v, f->mft_ref, &a);
    if (rc == KWN_E_NOENT) return 0;
    if (rc < 0) return rc;
    long r;
    if (a->flags & 0x4001) r = KWN_E_COMPR;
    else r = kwn_attr_read(v, a, buf, len, off);
    kwn_attr_put(a);
    return r;
}

typedef struct { kwn_vol* v; int (*cb)(void*, const char*, const kwn_file*); void* u; } kwn_rd;
static int kwn_readdir_cb(void* u, const uint8_t* key, uint32_t klen, uint64_t ref)
{
    (void)klen;
    kwn_rd* r = (kwn_rd*)u;
    int nl = key[0x40];
    if (key[0x41] == 2) return 0;
    char name[4 * 255 + 4];
    kwn_u16_to_u8(key + 0x42, nl, name);
    if (!strcmp(name, ".")) return 0;
    kwn_file f;
    if (kwn_file_info(r->v, ref, &f) < 0) return 0;
    return r->cb(r->u, name, &f);
}

KWN_API int kwn_readdir(kwn_vol* v, const kwn_file* dir, int (*cb)(void* u, const char* name_utf8, const kwn_file* f), void* u)
{
    kwn_rd r; r.v = v; r.cb = cb; r.u = u;
    return kwn_dir_iter(v, dir->mft_ref, kwn_readdir_cb, &r);
}

#endif
// end of file.
