
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "bearssl.h"
#include "kapk_keys.h"

#define MAX_INDEX_Z    (16u << 20)
#define MAX_INDEX_RAW  (64u << 20)
#define MAX_PKG        (512u << 20)   // libreoffice-common is ~150 MB
#define MAX_MEMBER     (256u << 20)
#define MAX_DATA       (1024u << 20)   // a package data tar: qtwebengine is past 256 MB
#define MAX_CTRL       (16u << 20)
#define MAX_SIGTAR     (1u << 20)
#define MAX_KIT        (64u << 20)
#define MAX_SMALL      (16u << 20)
#define MAX_PAX        (1u << 20)
#define MAX_NAME       255
#define MAX_ENTRIES    200000
#define WBUF           (1u << 20)
#define WCHUNK         (4u << 20)

// errors

static const char *g_why = NULL;

// remember the first (most specific) reason, return -1 so callers can chain
static int fail(const char *why)
{
    if (!g_why) g_why = why;
    return -1;
}

static void *xalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "kapk: out of memory\n"); exit(3); }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "kapk: out of memory\n"); exit(3); }
    return q;
}

static char *xdup(const char *s, size_t n)
{
    char *p = xalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return le16(p) | (le16(p + 2) << 16); }

// file io

// io errors are not "refused": they exit 3 through g_io
static int g_io = 0;

static int io_fail(const char *what, const char *path)
{
    static char msg[300];
    snprintf(msg, sizeof msg, "%s %s: %s", what, path, strerror(errno));
    g_io = 1;
    return fail(msg);
}

static int read_file(const char *path, uint8_t **out, size_t *outn, size_t maxn)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return io_fail("cannot open", path);
    struct stat st;
    size_t cap = 1 << 16;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        if ((uint64_t)st.st_size > maxn) { close(fd); return fail("file over its size cap"); }
        cap = (size_t)st.st_size + 1;
    }
    uint8_t *b = xalloc(cap);
    size_t n = 0;
    for (;;) {
        if (n == cap) {
            if (cap > maxn) { close(fd); free(b); return fail("file over its size cap"); }
            cap *= 2;
            b = xrealloc(b, cap);
        }
        ssize_t r = read(fd, b + n, cap - n);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd); free(b);
            return io_fail("read error on", path);
        }
        if (r == 0) break;
        n += (size_t)r;
        if (n > maxn) { close(fd); free(b); return fail("file over its size cap"); }
    }
    close(fd);
    *out = b;
    *outn = n;
    return 0;
}

static int wr_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        size_t c = n > WCHUNK ? WCHUNK : n;
        ssize_t w = write(fd, p, c);
        if (w < 0) {
            if (errno == EINTR) continue;
            return io_fail("write error on", "output");
        }
        if (w == 0) { errno = EIO; return io_fail("write error on", "output"); }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int write_file(const char *path, const uint8_t *p, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return io_fail("cannot create", path);
    if (wr_all(fd, p, n)) { close(fd); unlink(path); return -1; }
    if (close(fd) < 0) { unlink(path); return io_fail("close error on", path); }
    return 0;
}

// string map

// open addressing, keys are owned by the caller and must stay alive
struct smap {
    struct { const char *k; void *v; } *s;
    size_t cap, n;
};

static uint32_t shash(const char *k)
{
    uint32_t h = 2166136261u;
    while (*k) { h ^= (uint8_t)*k++; h *= 16777619u; }
    return h;
}

static void smap_grow(struct smap *m)
{
    size_t oc = m->cap, nc = oc ? oc * 2 : 256;
    typeof(m->s) old = m->s;
    m->s = xalloc(nc * sizeof *m->s);
    memset(m->s, 0, nc * sizeof *m->s);
    m->cap = nc;
    for (size_t i = 0; i < oc; i++) {
        if (!old[i].k) continue;
        size_t j = shash(old[i].k) & (nc - 1);
        while (m->s[j].k) j = (j + 1) & (nc - 1);
        m->s[j] = old[i];
    }
    free(old);
}

static void **smap_get(struct smap *m, const char *k)
{
    if (!m->cap) return NULL;
    size_t j = shash(k) & (m->cap - 1);
    while (m->s[j].k) {
        if (!strcmp(m->s[j].k, k)) return &m->s[j].v;
        j = (j + 1) & (m->cap - 1);
    }
    return NULL;
}

// insert or replace; returns the slot
static void **smap_put(struct smap *m, const char *k, void *v)
{
    void **e = smap_get(m, k);
    if (e) { *e = v; return e; }
    if ((m->n + 1) * 2 > m->cap) smap_grow(m);
    size_t j = shash(k) & (m->cap - 1);
    while (m->s[j].k) j = (j + 1) & (m->cap - 1);
    m->s[j].k = k;
    m->s[j].v = v;
    m->n++;
    return &m->s[j].v;
}

// crc32

static uint32_t crc_tab[256];

static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[i] = c;
    }
}

static uint32_t crc_upd(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) crc = crc_tab[(crc ^ *p++) & 255] ^ (crc >> 8);
    return ~crc;
}

// inflate

// output of one gzip member. normal mode grows a heap buffer up to maxout.
// sink mode (checks only) keeps a 32 KB window in a fixed buffer and drops the
// rest after crc'ing it, so a 100 MB data member costs about 1 MB.
#define SINK_CAP  ((1u << 20) + 65536 + 32768)
#define WINDOW    32768u

struct inf {
    uint8_t *out;
    size_t len, cap, crcpos;
    int sink;
    uint32_t crc;
    uint64_t flushed, maxout;
};

static void inf_init(struct inf *o, int sink, uint64_t maxout)
{
    memset(o, 0, sizeof *o);
    o->sink = sink;
    o->maxout = maxout;
    o->cap = sink ? SINK_CAP : 65536;
    o->out = xalloc(o->cap);
}

static void inf_free(struct inf *o)
{
    free(o->out);
    memset(o, 0, sizeof *o);
}

// make room for n more output bytes
static int inf_room(struct inf *o, size_t n)
{
    if (o->flushed + o->len + n > o->maxout) return fail("unpacked size over its cap");
    if (o->len + n <= o->cap) return 0;
    if (o->sink) {
        o->crc = crc_upd(o->crc, o->out + o->crcpos, o->len - o->crcpos);
        size_t drop = o->len - WINDOW;
        memmove(o->out, o->out + drop, WINDOW);
        o->flushed += drop;
        o->len = WINDOW;
        o->crcpos = WINDOW;
        return 0;
    }
    size_t nc = o->cap * 2;
    if (nc < o->len + n) nc = o->len + n;
    if (nc > o->maxout) nc = (size_t)o->maxout;
    o->out = xrealloc(o->out, nc);
    o->cap = nc;
    return 0;
}

struct br {
    const uint8_t *in;
    size_t n, pos;
    uint64_t buf;
    unsigned cnt;
};

static void br_fill(struct br *b)
{
    while (b->cnt <= 56 && b->pos < b->n) {
        b->buf |= (uint64_t)b->in[b->pos++] << b->cnt;
        b->cnt += 8;
    }
}

static int br_bits(struct br *b, unsigned k, uint32_t *v)
{
    if (b->cnt < k) {
        br_fill(b);
        if (b->cnt < k) return fail("deflate stream truncated");
    }
    *v = k ? (uint32_t)(b->buf & ((1ULL << k) - 1)) : 0;
    b->buf >>= k;
    b->cnt -= k;
    return 0;
}

#define FASTB 10

struct huff {
    uint16_t count[16];
    uint16_t symbol[288];
    uint16_t fast[1 << FASTB];   // (len << 9) | symbol, 0 = use the slow path
};

static unsigned rev_bits(unsigned c, unsigned l)
{
    unsigned r = 0;
    while (l--) { r = (r << 1) | (c & 1); c >>= 1; }
    return r;
}

// canonical huffman table from code lengths. over-subscribed = refused,
// incomplete is allowed (an unassigned code fails when it is decoded).
static int huff_build(struct huff *h, const uint8_t *lens, unsigned n)
{
    uint16_t offs[16], next[16];
    unsigned i, len;
    int left = 1;
    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    for (i = 0; i < n; i++) h->count[lens[i]]++;
    h->count[0] = 0;
    for (len = 1; len < 16; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return fail("deflate: over-subscribed huffman code");
    }
    offs[1] = 0;
    for (len = 1; len < 15; len++) offs[len + 1] = offs[len] + h->count[len];
    unsigned code = 0;
    next[0] = 0;
    for (len = 1; len < 16; len++) {
        code = (code + h->count[len - 1]) << 1;
        next[len] = (uint16_t)code;
    }
    for (i = 0; i < n; i++) {
        len = lens[i];
        if (!len) continue;
        h->symbol[offs[len]++] = (uint16_t)i;
        unsigned c = next[len]++;
        if (len <= FASTB) {
            unsigned r = rev_bits(c, len);
            for (unsigned j = r; j < (1u << FASTB); j += 1u << len)
                h->fast[j] = (uint16_t)(i | (len << 9));
        }
    }
    return 0;
}

static int huff_dec(struct br *b, const struct huff *h)
{
    if (b->cnt < 15) br_fill(b);
    if (b->cnt) {
        unsigned e = h->fast[b->buf & ((1u << FASTB) - 1)];
        if (e) {
            unsigned l = e >> 9;
            if (l > b->cnt) return fail("deflate stream truncated");
            b->buf >>= l;
            b->cnt -= l;
            return (int)(e & 511);
        }
    }
    int code = 0, first = 0, index = 0;
    for (unsigned len = 1; len <= 15; len++) {
        if (len > b->cnt) return fail("deflate stream truncated");
        code |= (int)((b->buf >> (len - 1)) & 1);
        int count = h->count[len];
        if (code - count < first) {
            int s = h->symbol[index + (code - first)];
            b->buf >>= len;
            b->cnt -= len;
            return s;
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return fail("deflate: invalid huffman code");
}

static const uint16_t lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int inflate_codes(struct inf *o, struct br *b, const struct huff *lc, const struct huff *dc)
{
    for (;;) {
        int sym = huff_dec(b, lc);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (inf_room(o, 1)) return -1;
            o->out[o->len++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256) return 0;
        sym -= 257;
        if (sym >= 29) return fail("deflate: bad length symbol");
        uint32_t x;
        if (br_bits(b, lext[sym], &x)) return -1;
        size_t mlen = lbase[sym] + x;
        int ds = huff_dec(b, dc);
        if (ds < 0) return -1;
        if (ds >= 30) return fail("deflate: bad distance symbol");
        if (br_bits(b, dext[ds], &x)) return -1;
        size_t dist = dbase[ds] + x;
        if (dist > o->len) return fail("deflate: distance too far back");
        if (inf_room(o, mlen)) return -1;
        uint8_t *d = o->out + o->len, *s = d - dist;
        for (size_t i = 0; i < mlen; i++) d[i] = s[i];
        o->len += mlen;
    }
}

static int inflate_stored(struct inf *o, struct br *b)
{
    unsigned drop = b->cnt & 7;
    b->buf >>= drop;
    b->cnt -= drop;
    b->pos -= b->cnt / 8;
    b->buf = 0;
    b->cnt = 0;
    if (b->n - b->pos < 4) return fail("deflate stream truncated");
    uint32_t len = le16(b->in + b->pos), nlen = le16(b->in + b->pos + 2);
    b->pos += 4;
    if ((len ^ nlen) != 0xffff) return fail("deflate: bad stored block length");
    if (b->n - b->pos < len) return fail("deflate stream truncated");
    while (len) {
        size_t c = len > 65536 ? 65536 : len;
        if (inf_room(o, c)) return -1;
        memcpy(o->out + o->len, b->in + b->pos, c);
        o->len += c;
        b->pos += c;
        len -= (uint32_t)c;
    }
    return 0;
}

static int inflate_dynamic(struct inf *o, struct br *b)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t lens[320];
    struct huff lc, dc, cc;
    uint32_t nlen, ndist, ncode, x;
    if (br_bits(b, 5, &nlen) || br_bits(b, 5, &ndist) || br_bits(b, 4, &ncode)) return -1;
    nlen += 257; ndist += 1; ncode += 4;
    if (nlen > 286 || ndist > 30) return fail("deflate: too many codes");
    memset(lens, 0, sizeof lens);
    for (uint32_t i = 0; i < ncode; i++) {
        if (br_bits(b, 3, &x)) return -1;
        lens[order[i]] = (uint8_t)x;
    }
    if (huff_build(&cc, lens, 19)) return -1;
    uint32_t idx = 0;
    while (idx < nlen + ndist) {
        int sym = huff_dec(b, &cc);
        if (sym < 0) return -1;
        if (sym < 16) { lens[idx++] = (uint8_t)sym; continue; }
        uint8_t v = 0;
        uint32_t rep;
        if (sym == 16) {
            if (!idx) return fail("deflate: repeat with no previous length");
            v = lens[idx - 1];
            if (br_bits(b, 2, &x)) return -1;
            rep = 3 + x;
        } else if (sym == 17) {
            if (br_bits(b, 3, &x)) return -1;
            rep = 3 + x;
        } else {
            if (br_bits(b, 7, &x)) return -1;
            rep = 11 + x;
        }
        if (idx + rep > nlen + ndist) return fail("deflate: too many lengths");
        while (rep--) lens[idx++] = v;
    }
    if (!lens[256]) return fail("deflate: no end-of-block code");
    if (huff_build(&lc, lens, nlen)) return -1;
    if (huff_build(&dc, lens + nlen, ndist)) return -1;
    return inflate_codes(o, b, &lc, &dc);
}

static int inflate_fixed(struct inf *o, struct br *b)
{
    static struct huff lc, dc;
    static int ready;
    if (!ready) {
        uint8_t lens[288];
        unsigned i;
        for (i = 0; i < 144; i++) lens[i] = 8;
        for (; i < 256; i++) lens[i] = 9;
        for (; i < 280; i++) lens[i] = 7;
        for (; i < 288; i++) lens[i] = 8;
        huff_build(&lc, lens, 288);
        for (i = 0; i < 30; i++) lens[i] = 5;
        huff_build(&dc, lens, 30);
        ready = 1;
    }
    return inflate_codes(o, b, &lc, &dc);
}

static int inflate_raw(struct inf *o, struct br *b)
{
    uint32_t last, type;
    do {
        if (br_bits(b, 1, &last) || br_bits(b, 2, &type)) return -1;
        int r;
        if (type == 0) r = inflate_stored(o, b);
        else if (type == 1) r = inflate_fixed(o, b);
        else if (type == 2) r = inflate_dynamic(o, b);
        else return fail("deflate: bad block type");
        if (r) return -1;
    } while (!last);
    return 0;
}

// one gzip member at in[0..n): header, deflate, crc32 + isize trailer.
// *used = bytes the member occupies (so the next member starts there).
static int gz_member(const uint8_t *in, size_t n, size_t *used, struct inf *o)
{
    size_t p = 10;
    if (n < 18 || in[0] != 0x1f || in[1] != 0x8b) return fail("not a gzip member");
    if (in[2] != 8) return fail("gzip: unsupported method");
    unsigned flg = in[3];
    if (flg & 0xe0) return fail("gzip: reserved flags set");
    if (flg & 4) {
        if (n - p < 2) return fail("gzip header truncated");
        size_t xl = le16(in + p);
        p += 2;
        if (n - p < xl) return fail("gzip header truncated");
        p += xl;
    }
    for (unsigned f = 8; f <= 16; f <<= 1) {
        if (!(flg & f)) continue;
        while (p < n && in[p]) p++;
        if (p >= n) return fail("gzip header truncated");
        p++;
    }
    if (flg & 2) {
        if (n - p < 2) return fail("gzip header truncated");
        if ((crc_upd(0, in, p) & 0xffff) != le16(in + p)) return fail("gzip: header crc mismatch");
        p += 2;
    }
    struct br b = { in + p, n - p, 0, 0, 0 };
    if (inflate_raw(o, &b)) return -1;
    unsigned drop = b.cnt & 7;
    b.buf >>= drop;
    b.cnt -= drop;
    b.pos -= b.cnt / 8;
    if (b.n - b.pos < 8) return fail("gzip trailer truncated");
    o->crc = crc_upd(o->crc, o->out + o->crcpos, o->len - o->crcpos);
    o->crcpos = o->len;
    const uint8_t *t = b.in + b.pos;
    if (le32(t) != o->crc) return fail("gzip: crc32 mismatch");
    if (le32(t + 4) != (uint32_t)(o->flushed + o->len)) return fail("gzip: size mismatch");
    *used = p + b.pos + 8;
    return 0;
}

// hashes

static const char b64c[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// base64 of a sha1 digest (20 bytes -> 28 chars)
static void b64_sha1(const uint8_t *d, char *out)
{
    int j = 0;
    for (int i = 0; i < 20; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16;
        if (i + 1 < 20) v |= (uint32_t)d[i + 1] << 8;
        if (i + 2 < 20) v |= d[i + 2];
        out[j++] = b64c[(v >> 18) & 63];
        out[j++] = b64c[(v >> 12) & 63];
        out[j++] = i + 1 < 20 ? b64c[(v >> 6) & 63] : '=';
        out[j++] = i + 2 < 20 ? b64c[v & 63] : '=';
    }
    out[j] = 0;
}

static void sha1_of(const uint8_t *p, size_t n, uint8_t out[20])
{
    br_sha1_context c;
    br_sha1_init(&c);
    br_sha1_update(&c, p, n);
    br_sha1_out(&c, out);
}

static void sha256_of(const uint8_t *p, size_t n, uint8_t out[32])
{
    br_sha256_context c;
    br_sha256_init(&c);
    br_sha256_update(&c, p, n);
    br_sha256_out(&c, out);
}

// tar

struct tent {
    char *name, *link;
    uint64_t off, size;
    uint32_t mode;
    char type;          // '0' file, '1' hardlink, '2' symlink, '5' dir, other = ignored kinds
};

struct tar {
    const uint8_t *d;
    size_t n;
    struct tent *e;
    size_t ne, cap;
    struct smap idx;    // name -> entry index + 1
};

struct pend {
    char *path, *link;
    uint64_t size;
    int has_size;
};

static int tar_num(const uint8_t *p, size_t n, uint64_t *v)
{
    uint64_t x = 0;
    size_t i = 0;
    if (p[0] & 0x80) {
        x = p[0] & 0x7f;
        for (i = 1; i < n; i++) {
            if (x >> 55) return fail("tar: number too large");
            x = (x << 8) | p[i];
        }
        *v = x;
        return 0;
    }
    while (i < n && p[i] == ' ') i++;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) {
        if (x >> 60) return fail("tar: number too large");
        x = (x << 3) | (uint64_t)(p[i] - '0');
    }
    while (i < n && (p[i] == ' ' || p[i] == 0)) i++;
    if (i != n) return fail("tar: bad number field");
    *v = x;
    return 0;
}

// pax records "<len> <key>=<value>\n"; only path, linkpath and size matter
static int pax_apply(const uint8_t *d, size_t n, struct pend *pd)
{
    size_t pos = 0;
    while (pos < n) {
        size_t len = 0, i = pos;
        while (i < n && d[i] >= '0' && d[i] <= '9') {
            len = len * 10 + (size_t)(d[i] - '0');
            if (len > MAX_PAX) return fail("tar: pax record too long");
            i++;
        }
        if (i == pos || i >= n || d[i] != ' ') return fail("tar: bad pax record");
        if (len < (i - pos) + 2 || len > n - pos) return fail("tar: bad pax record length");
        const uint8_t *k = d + i + 1, *e = d + pos + len - 1;   // e = the newline
        if (*e != '\n') return fail("tar: pax record without newline");
        const uint8_t *eq = memchr(k, '=', (size_t)(e - k));
        if (!eq) return fail("tar: pax record without '='");
        size_t kl = (size_t)(eq - k), vl = (size_t)(e - eq - 1);
        if (kl == 4 && !memcmp(k, "path", 4)) { free(pd->path); pd->path = xdup((const char *)eq + 1, vl); }
        else if (kl == 8 && !memcmp(k, "linkpath", 8)) { free(pd->link); pd->link = xdup((const char *)eq + 1, vl); }
        else if (kl == 4 && !memcmp(k, "size", 4)) {
            uint64_t s = 0;
            if (!vl || vl > 18) return fail("tar: bad pax size");
            for (size_t j = 0; j < vl; j++) {
                if (eq[1 + j] < '0' || eq[1 + j] > '9') return fail("tar: bad pax size");
                s = s * 10 + (uint64_t)(eq[1 + j] - '0');
            }
            pd->size = s;
            pd->has_size = 1;
        }
        pos += len;
    }
    return 0;
}

// strip leading "./" and trailing "/"; returns 1 when a trailing slash was there
static int norm_path(char *s)
{
    int slash = 0;
    while (s[0] == '.' && s[1] == '/') memmove(s, s + 2, strlen(s + 2) + 1);
    size_t l = strlen(s);
    while (l && s[l - 1] == '/') { s[--l] = 0; slash = 1; }
    if (!strcmp(s, ".")) s[0] = 0;
    return slash;
}

static int tar_parse(struct tar *t, const uint8_t *d, size_t n)
{
    struct pend pd;
    size_t pos = 0;
    memset(t, 0, sizeof *t);
    memset(&pd, 0, sizeof pd);
    t->d = d;
    t->n = n;
    for (;;) {
        if (pos == n) break;
        if (n - pos < 512) return fail("tar: truncated header");
        const uint8_t *h = d + pos;
        size_t z = 0;
        while (z < 512 && !h[z]) z++;
        if (z == 512) break;                      // end of archive
        uint64_t want, size, modev;
        if (tar_num(h + 148, 8, &want)) return -1;
        uint32_t sum = 0;
        for (size_t i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : h[i];
        if (sum != want) return fail("tar: header checksum mismatch");
        if (tar_num(h + 124, 12, &size) || tar_num(h + 100, 8, &modev)) return -1;
        char type = (char)h[156];
        pos += 512;
        if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
            if (size > MAX_PAX) return fail("tar: extended header too long");
            if (size > n - pos) return fail("tar: truncated data");
            if (type == 'x') { if (pax_apply(d + pos, (size_t)size, &pd)) return -1; }
            else if (type == 'L' || type == 'K') {
                char **dst = type == 'L' ? &pd.path : &pd.link;
                size_t l = strnlen((const char *)d + pos, (size_t)size);
                free(*dst);
                *dst = xdup((const char *)d + pos, l);
            }
            size_t adv = (size_t)((size + 511) & ~511ULL);
            pos += adv > n - pos ? n - pos : adv;
            continue;
        }
        if (type == 0 || type == '7') type = '0';
        if (type == '1' || type == '2') size = 0;
        if (pd.has_size && (type == '0')) size = pd.size;
        if (size > n - pos) return fail("tar: member data runs past the archive");
        if (t->ne >= MAX_ENTRIES) return fail("tar: too many entries");

        char *name;
        if (pd.path) { name = pd.path; pd.path = NULL; }
        else {
            size_t nl = strnlen((const char *)h, 100);
            size_t pl = 0;
            if (!memcmp(h + 257, "ustar", 6)) pl = strnlen((const char *)h + 345, 155);
            name = xalloc(pl + nl + 2);
            if (pl) { memcpy(name, h + 345, pl); name[pl] = '/'; memcpy(name + pl + 1, h, nl); name[pl + 1 + nl] = 0; }
            else { memcpy(name, h, nl); name[nl] = 0; }
        }
        char *link = pd.link;
        pd.link = NULL;
        if (!link) link = xdup((const char *)h + 157, strnlen((const char *)h + 157, 100));
        pd.has_size = 0;
        int slash = norm_path(name);
        if (type == '1') norm_path(link);
        if (strlen(name) > MAX_NAME) return fail("tar: name longer than 255 bytes");
        if (strlen(link) > 4095) return fail("tar: link name too long");
        if (type == '0' && slash) type = '5';
        if (name[0]) {
            if (t->ne == t->cap) {
                t->cap = t->cap ? t->cap * 2 : 256;
                t->e = xrealloc(t->e, t->cap * sizeof *t->e);
            }
            struct tent *e = &t->e[t->ne++];
            e->name = name; e->link = link; e->off = pos; e->size = size;
            e->mode = (uint32_t)(modev & 07777); e->type = type;
            smap_put(&t->idx, name, (void *)(uintptr_t)t->ne);
        } else { free(name); free(link); }
        size_t adv = (size_t)((size + 511) & ~511ULL);
        if (adv > n - pos) return fail("tar: member padding runs past the archive");
        pos += adv;
    }
    return 0;
}

// a regular file by path, following hardlinks inside the same archive
static const struct tent *tar_file(struct tar *t, const char *path)
{
    for (int depth = 0; depth < 8; depth++) {
        void **v = smap_get(&t->idx, path);
        if (!v) return NULL;
        const struct tent *e = &t->e[(uintptr_t)*v - 1];
        if (e->type == '0') return e;
        if (e->type != '1') return NULL;
        path = e->link;
    }
    return NULL;
}

// apk

struct apkv {
    uint8_t *file;
    size_t n;
    struct inf d3;      // member 3 unpacked (builder only)
    struct tar tar;     // parsed d3
};

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// "Q1"+28 or just the 28 base64 chars
static int q1_body(const char *q1, const char **body)
{
    size_t l = strlen(q1);
    if (l == 30 && q1[0] == 'Q' && q1[1] == '1') { *body = q1 + 2; return 0; }
    if (l == 28) { *body = q1; return 0; }
    return fail("malformed Q1 checksum");
}

// verify an apk against its index checksum. keep=1 also unpacks and parses the
// data member (the builder needs it); keep=0 streams it through the crc only.
static int apk_verify(const char *path, const char *q1, int keep, struct apkv *a)
{
    const char *want;
    struct inf o;
    size_t used1, used2, used3;
    memset(a, 0, sizeof *a);
    if (q1_body(q1, &want)) return -1;
    if (read_file(path, &a->file, &a->n, MAX_PKG)) return -1;
    const uint8_t *f = a->file;
    size_t n = a->n;

    inf_init(&o, 0, MAX_SIGTAR);
    if (gz_member(f, n, &used1, &o)) { inf_free(&o); return -1; }
    inf_free(&o);

    inf_init(&o, 0, MAX_CTRL);
    if (gz_member(f + used1, n - used1, &used2, &o)) { inf_free(&o); return -1; }
    size_t off3 = used1 + used2;
    uint8_t d1[20];
    char b64[32];
    sha1_of(f + used1, used2, d1);
    b64_sha1(d1, b64);
    if (strcmp(b64, want)) { inf_free(&o); return fail("control checksum does not match the index (Q1)"); }

    struct tar ct;
    if (tar_parse(&ct, o.out, o.len)) { inf_free(&o); return -1; }
    const struct tent *pi = tar_file(&ct, ".PKGINFO");
    if (!pi) { inf_free(&o); return fail(".PKGINFO missing from the control member"); }
    char *info = xdup((const char *)o.out + pi->off, (size_t)pi->size);
    uint8_t datahash[32];
    int have = 0;
    for (char *l = info; l && *l; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl = 0;
        if (!strncmp(l, "datahash = ", 11) && strlen(l + 11) == 64) {
            for (int i = 0; i < 32; i++) {
                int hi = hexval(l[11 + 2 * i]), lo = hexval(l[12 + 2 * i]);
                if (hi < 0 || lo < 0) { free(info); inf_free(&o); return fail("malformed datahash"); }
                datahash[i] = (uint8_t)(hi * 16 + lo);
            }
            have = 1;
            break;
        }
        l = nl ? nl + 1 : NULL;
    }
    free(info);
    inf_free(&o);
    if (!have) return fail("no datahash in .PKGINFO");

    // hash the rest of the file as member 3 BEFORE inflating it
    uint8_t d3[32];
    sha256_of(f + off3, n - off3, d3);
    if (memcmp(d3, datahash, 32)) return fail("data member does not match datahash");
    inf_init(&a->d3, !keep, MAX_DATA);
    if (gz_member(f + off3, n - off3, &used3, &a->d3)) return -1;
    if (used3 != n - off3) return fail("trailing bytes after the data member");
    if (keep && tar_parse(&a->tar, a->d3.out, a->d3.len)) return -1;
    return 0;
}

// index

static int valid_token(const char *s, const char *extra)
{
    if (!*s) return 0;
    for (; *s; s++) {
        if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9')) continue;
        if (strchr(extra, *s)) continue;
        return 0;
    }
    return 1;
}

struct want {
    const char *name;
    char *v, *s, *c;
    int hits;
};

// verify an APKINDEX.tar.gz against the pinned keys and return its APKINDEX text
// (NULL + fail() reason when it does not check out). shared by index and resolve.
static char *index_text(const char *idxp, const char **keyname_out)
{
    uint8_t *f;
    size_t n, used1, used2;
    if (read_file(idxp, &f, &n, MAX_INDEX_Z)) return NULL;

    struct inf o;
    inf_init(&o, 0, MAX_SIGTAR);
    if (gz_member(f, n, &used1, &o)) return NULL;
    struct tar st;
    if (tar_parse(&st, o.out, o.len)) return NULL;
    const struct tent *se = NULL;
    for (size_t i = 0; i < st.ne; i++) {
        if (st.e[i].type != '0' || strncmp(st.e[i].name, ".SIGN.", 6)) continue;
        if (se) return (fail("more than one signature in the index"), (char *)NULL);
        se = &st.e[i];
    }
    if (!se) return (fail("index has no signature"), (char *)NULL);
    int sha256sig;
    const char *keyname;
    if (!strncmp(se->name, ".SIGN.RSA256.", 13)) { sha256sig = 1; keyname = se->name + 13; }
    else if (!strncmp(se->name, ".SIGN.RSA.", 10)) { sha256sig = 0; keyname = se->name + 10; }
    else return (fail("unknown signature type"), (char *)NULL);
    const struct kapk_key *key = NULL;
    for (int i = 0; i < KAPK_NKEYS; i++)
        if (!strcmp(keyname, kapk_keys[i].name)) key = &kapk_keys[i];
    if (!key) return (fail("index is signed by an unknown key"), (char *)NULL);

    // the signature covers the compressed bytes of member 2, check it before inflating them
    uint8_t hash[32], got[32];
    size_t hl = sha256sig ? 32 : 20;
    if (sha256sig) sha256_of(f + used1, n - used1, hash);
    else sha1_of(f + used1, n - used1, hash);
    br_rsa_public_key pk = { (unsigned char *)key->n, key->nlen, (unsigned char *)key->e, key->elen };
    if (!br_rsa_i31_pkcs1_vrfy(o.out + se->off, (size_t)se->size,
            sha256sig ? BR_HASH_OID_SHA256 : BR_HASH_OID_SHA1, hl, &pk, got) || memcmp(got, hash, hl))
        return (fail("index signature does not verify"), (char *)NULL);
    inf_free(&o);

    inf_init(&o, 0, MAX_INDEX_RAW);
    if (gz_member(f + used1, n - used1, &used2, &o)) return NULL;
    if (used2 != n - used1) return (fail("trailing bytes after the index member"), (char *)NULL);
    struct tar it;
    if (tar_parse(&it, o.out, o.len)) return NULL;
    const struct tent *ie = tar_file(&it, "APKINDEX");
    if (!ie) return (fail("no APKINDEX in the index archive"), (char *)NULL);
    char *txt = xdup((const char *)o.out + ie->off, (size_t)ie->size);
    *keyname_out = keyname;
    return txt;
}

static int cmd_index(int argc, char **argv)
{
    if (argc < 3) return -2;
    const char *idxp = argv[0], *planp = argv[1];
    int nw = argc - 2;
    struct want *w = xalloc((size_t)nw * sizeof *w);
    for (int i = 0; i < nw; i++) {
        memset(&w[i], 0, sizeof w[i]);
        w[i].name = argv[2 + i];
        if (!valid_token(w[i].name, "._+-")) return fail("bad package name on the command line");
    }
    const char *keyname;
    char *txt = index_text(idxp, &keyname);
    if (!txt) return -1;

    // blank-line separated records of "X:value" lines
    char *P = NULL, *V = NULL, *S = NULL, *C = NULL;
    for (char *l = txt; ; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl = 0;
        if (*l) {
            if (l[1] == ':') {
                if (l[0] == 'P') P = l + 2;
                else if (l[0] == 'V') V = l + 2;
                else if (l[0] == 'S') S = l + 2;
                else if (l[0] == 'C') C = l + 2;
            }
        } else if (P) {
            for (int i = 0; i < nw; i++) {
                if (strcmp(P, w[i].name)) continue;
                if (!w[i].hits++) { w[i].v = V; w[i].s = S; w[i].c = C; }
            }
            P = V = S = C = NULL;
        } else P = V = S = C = NULL;
        if (!nl) break;
        l = nl + 1;
    }
    if (P) {
        for (int i = 0; i < nw; i++) {
            if (strcmp(P, w[i].name)) continue;
            if (!w[i].hits++) { w[i].v = V; w[i].s = S; w[i].c = C; }
        }
    }
    size_t cap = 4096, pl = 0;
    char *plan = xalloc(cap);
    for (int i = 0; i < nw; i++) {
        if (!w[i].hits) return fail("a requested package is not in the index");
        if (w[i].hits > 1) return fail("a requested package appears twice in the index");
        if (!w[i].v || !w[i].s || !w[i].c) return fail("index record lacks V, S or C");
        if (!valid_token(w[i].v, "._+-~")) return fail("bad version string in the index");
        if (!valid_token(w[i].s, "") || strlen(w[i].s) > 9 || strtoul(w[i].s, NULL, 10) > MAX_PKG)
            return fail("bad or oversized package size in the index");
        if (strlen(w[i].c) != 30 || strncmp(w[i].c, "Q1", 2)) return fail("bad package checksum in the index");
        for (int k = 2; k < 30; k++)
            if (!strchr(b64c, w[i].c[k]) && w[i].c[k] != '=') return fail("bad package checksum in the index");
        if (pl + 512 > cap) { cap *= 2; plan = xrealloc(plan, cap); }
        pl += (size_t)snprintf(plan + pl, 512, "%s %s %s %s\n", w[i].name, w[i].v, w[i].s, w[i].c);
    }
    if (write_file(planp, (uint8_t *)plan, pl)) return -1;
    printf("kapk: index ok key=%s packages=%d\n", keyname, nw);
    return 0;
}

static int cmd_check(int argc, char **argv)
{
    if (argc != 2) return -2;
    struct apkv a;
    if (apk_verify(argv[0], argv[1], 0, &a)) return -1;
    printf("kapk: check ok bytes=%zu\n", a.n);
    return 0;
}

// cpio writer

struct cw {
    int fd;
    uint8_t *buf;
    size_t fill;
    uint64_t total;
    uint32_t ino;
    struct smap seen;       // path -> 1 file, 2 dir
};

static int cw_flush(struct cw *c)
{
    if (!c->fill) return 0;
    int r = wr_all(c->fd, c->buf, c->fill);
    c->fill = 0;
    return r;
}

static int cw_put(struct cw *c, const void *p, size_t n)
{
    c->total += n;
    if (n >= WBUF) {
        if (cw_flush(c)) return -1;
        return wr_all(c->fd, p, n);
    }
    if (c->fill + n > WBUF && cw_flush(c)) return -1;
    memcpy(c->buf + c->fill, p, n);
    c->fill += n;
    return 0;
}

static int cw_pad(struct cw *c, uint64_t len)
{
    static const uint8_t z[4];
    size_t p = (size_t)((4 - (len & 3)) & 3);
    return p ? cw_put(c, z, p) : 0;
}

static int cw_entry(struct cw *c, const char *name, uint32_t mode, uint32_t nlink,
                    uint32_t rmaj, uint32_t rmin, const void *data, uint64_t size, int trailer)
{
    char h[120];
    size_t nl = strlen(name) + 1;
    if (size > 0xffffffffu) return fail("cpio member over 4 GB");
    snprintf(h, sizeof h, "070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X",
             trailer ? 0u : ++c->ino, mode, 0u, 0u, nlink, 0u, (uint32_t)size, 0u, 0u, rmaj, rmin, (uint32_t)nl, 0u);
    if (cw_put(c, h, 110) || cw_put(c, name, nl) || cw_pad(c, 110 + nl)) return -1;
    if (size && (cw_put(c, data, (size_t)size) || cw_pad(c, size))) return -1;
    return 0;
}

static int cw_parents(struct cw *c, const char *path)
{
    char tmp[512];
    for (const char *s = strchr(path, '/'); s; s = strchr(s + 1, '/')) {
        size_t l = (size_t)(s - path);
        memcpy(tmp, path, l);
        tmp[l] = 0;
        void **v = smap_get(&c->seen, tmp);
        if (v) {
            if ((uintptr_t)*v != 2) return fail("a file is used as a directory");
            continue;
        }
        char *k = xdup(tmp, l);
        smap_put(&c->seen, k, (void *)(uintptr_t)2);
        if (cw_entry(c, k, 040755, 2, 0, 0, NULL, 0, 0)) return -1;
    }
    return 0;
}

static int cw_dir(struct cw *c, const char *path, uint32_t mode)
{
    void **v = smap_get(&c->seen, path);
    if (v) return (uintptr_t)*v == 2 ? 0 : fail("a directory collides with a file");
    if (cw_parents(c, path)) return -1;
    char *k = xdup(path, strlen(path));
    smap_put(&c->seen, k, (void *)(uintptr_t)2);
    return cw_entry(c, k, 040000 | (mode & 07777), 2, 0, 0, NULL, 0, 0);
}

static int cw_node(struct cw *c, const char *path, uint32_t mode, const void *data, uint64_t size,
                   uint32_t rmaj, uint32_t rmin)
{
    if (smap_get(&c->seen, path)) return fail("duplicate path in the initramfs");
    if (cw_parents(c, path)) return -1;
    char *k = xdup(path, strlen(path));
    smap_put(&c->seen, k, (void *)(uintptr_t)1);
    return cw_entry(c, k, mode, 1, rmaj, rmin, data, size, 0);
}

// builder

struct mod {
    char *path, *base;
    char **deps;
    int ndeps, state;
};

static int safe_rel(const char *p)
{
    if (!*p || *p == '/') return 0;
    // the list kapk writes is one path per line
    for (const char *c = p; *c; c++) if ((unsigned char)*c < 0x20) return 0;
    while (*p) {
        const char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (!l || (l == 1 && p[0] == '.') || (l == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (!e) break;
        p = e + 1;
    }
    return 1;
}

// basename without .gz/.ko, '-' folded to '_'
static char *mod_base(const char *path)
{
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    size_t l = strlen(b);
    if (l > 3 && !strcmp(b + l - 3, ".gz")) l -= 3;
    if (l > 3 && !strncmp(b + l - 3, ".ko", 3)) l -= 3;
    char *r = xdup(b, l);
    for (char *q = r; *q; q++) if (*q == '-') *q = '_';
    return r;
}

struct mods {
    struct mod *m;
    size_t n, cap;
    struct smap bypath, bybase;
    size_t *order, nord;
};

static int mod_visit(struct mods *ms, size_t i, int depth)
{
    struct mod *m = &ms->m[i];
    if (m->state == 2) return 0;
    if (m->state == 1) return fail("module dependency cycle");
    if (depth > 64) return fail("module dependency chain too deep");
    m->state = 1;
    for (int d = 0; d < m->ndeps; d++) {
        void **v = smap_get(&ms->bypath, m->deps[d]);
        if (!v) return fail("module dependency missing from modules.dep");
        if (mod_visit(ms, (uintptr_t)*v - 1, depth + 1)) return -1;
    }
    m->state = 2;
    ms->order[ms->nord++] = i;
    return 0;
}

static int plan_get(const char *plan, const char *name, char *q1out, size_t *sizeout)
{
    size_t nl = strlen(name);
    for (const char *l = plan; *l; ) {
        const char *e = strchr(l, '\n');
        size_t ll = e ? (size_t)(e - l) : strlen(l);
        if (ll > nl && !strncmp(l, name, nl) && l[nl] == ' ') {
            char buf[512], *f[5];
            int nf = 0;
            if (ll >= sizeof buf) return fail("plan.txt line too long");
            memcpy(buf, l, ll);
            buf[ll] = 0;
            for (char *t = strtok(buf, " "); t && nf < 5; t = strtok(NULL, " ")) f[nf++] = t;
            if (nf != 4) return fail("plan.txt line is not 'name version size Q1'");
            if (strlen(f[3]) != 30) return fail("plan.txt checksum malformed");
            strcpy(q1out, f[3]);
            *sizeout = (size_t)strtoul(f[2], NULL, 10);
            return 0;
        }
        if (!e) break;
        l = e + 1;
    }
    return fail("package missing from plan.txt");
}

static int load_pkg(const char *dir, const char *plan, const char *name, struct apkv *a)
{
    char q1[40], path[1024];
    size_t sz;
    if (plan_get(plan, name, q1, &sz)) return -1;
    snprintf(path, sizeof path, "%s/%s.apk", dir, name);
    if (apk_verify(path, q1, 1, a)) return -1;
    if (a->n != sz) return fail("package size differs from plan.txt");
    return 0;
}

static int cmd_builder(int argc, char **argv)
{
    if (argc != 5) return -2;
    const char *dir = argv[0], *kitp = argv[1], *jobp = argv[2], *cpiop = argv[3], *vmp = argv[4];
    char path[1100];
    uint8_t *planb, *kitb, *jobb;
    size_t planl, kitl, jobl;
    snprintf(path, sizeof path, "%s/plan.txt", dir);
    if (read_file(path, &planb, &planl, MAX_SMALL)) return -1;
    char *plan = xdup((const char *)planb, planl);
    if (read_file(kitp, &kitb, &kitl, MAX_KIT) || read_file(jobp, &jobb, &jobl, MAX_SMALL)) return -1;

    struct apkv lv, bb, ak;
    if (load_pkg(dir, plan, "linux-virt", &lv) || load_pkg(dir, plan, "busybox-static", &bb) ||
        load_pkg(dir, plan, "apk-tools-static", &ak)) return -1;
    const struct tent *vm = tar_file(&lv.tar, "boot/vmlinuz-virt");
    const struct tent *bbe = tar_file(&bb.tar, "bin/busybox.static");
    const struct tent *ake = tar_file(&ak.tar, "sbin/apk.static");
    if (!vm) return fail("boot/vmlinuz-virt not in linux-virt");
    if (!bbe) return fail("bin/busybox.static not in busybox-static");
    if (!ake) return fail("sbin/apk.static not in apk-tools-static");

    // the single lib/modules/<kv>/modules.dep names the kernel version
    char *kv = NULL;
    for (size_t i = 0; i < lv.tar.ne; i++) {
        const char *nm = lv.tar.e[i].name;
        size_t nl = strlen(nm);
        if (strncmp(nm, "lib/modules/", 12) || nl < 12 + 1 + 12 || strcmp(nm + nl - 12, "/modules.dep")) continue;
        size_t kl = nl - 12 - 12;
        if (memchr(nm + 12, '/', kl)) continue;
        if (kv) return fail("more than one kernel under lib/modules");
        kv = xdup(nm + 12, kl);
    }
    if (!kv) return fail("no lib/modules/<kv>/modules.dep in linux-virt");
    char mp[512];
    snprintf(mp, sizeof mp, "lib/modules/%s/modules.dep", kv);
    const struct tent *de = tar_file(&lv.tar, mp);
    if (!de) return fail("modules.dep is not a regular file");
    char *dep = xdup((const char *)lv.d3.out + de->off, (size_t)de->size);

    struct mods ms;
    memset(&ms, 0, sizeof ms);
    for (char *l = dep; *l; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl = 0;
        char *colon = strchr(l, ':');
        if (*l && colon) {
            *colon = 0;
            if (ms.n == ms.cap) { ms.cap = ms.cap ? ms.cap * 2 : 512; ms.m = xrealloc(ms.m, ms.cap * sizeof *ms.m); }
            struct mod *m = &ms.m[ms.n++];
            memset(m, 0, sizeof *m);
            m->path = l;
            m->base = mod_base(l);
            if (!safe_rel(m->path)) return fail("unsafe module path in modules.dep");
            int nd = 0, dcap = 8;
            m->deps = xalloc((size_t)dcap * sizeof *m->deps);
            for (char *t = strtok(colon + 1, " \t"); t; t = strtok(NULL, " \t")) {
                if (!safe_rel(t)) return fail("unsafe module path in modules.dep");
                if (nd == dcap) { dcap *= 2; m->deps = xrealloc(m->deps, (size_t)dcap * sizeof *m->deps); }
                m->deps[nd++] = t;
            }
            m->ndeps = nd;
            smap_put(&ms.bypath, m->path, (void *)(uintptr_t)ms.n);
            if (!smap_get(&ms.bybase, m->base)) smap_put(&ms.bybase, m->base, (void *)(uintptr_t)ms.n);
        }
        if (!nl) break;
        l = nl + 1;
    }

    // modules.builtin lists what is compiled in: a wanted module that is there needs no file
    struct smap builtin;
    memset(&builtin, 0, sizeof builtin);
    snprintf(mp, sizeof mp, "lib/modules/%s/modules.builtin", kv);
    const struct tent *be = tar_file(&lv.tar, mp);
    if (be) {
        char *bt = xdup((const char *)lv.d3.out + be->off, (size_t)be->size);
        for (char *l = bt; *l; ) {
            char *nl = strchr(l, '\n');
            if (nl) *nl = 0;
            if (*l) smap_put(&builtin, mod_base(l), (void *)1);
            if (!nl) break;
            l = nl + 1;
        }
    }
    static const char *const roots[] = { "virtio_blk", "ext4", "virtio_net", "af_packet" };
    ms.order = xalloc((ms.n + 1) * sizeof *ms.order);
    for (size_t r = 0; r < sizeof roots / sizeof *roots; r++) {
        void **v = smap_get(&ms.bybase, roots[r]);
        if (!v) {
            if (smap_get(&builtin, roots[r])) continue;
            return fail("a required kernel module is neither in modules.dep nor built in");
        }
        if (mod_visit(&ms, (uintptr_t)*v - 1, 0)) return -1;
    }

    size_t otl = 0, otc = 4096;
    char *ot = xalloc(otc);
    for (size_t i = 0; i < ms.nord; i++) {
        const char *mpth = ms.m[ms.order[i]].path;
        const char *sl = strrchr(mpth, '/');
        char *nm = xdup(sl ? sl + 1 : mpth, strlen(sl ? sl + 1 : mpth));
        size_t l = strlen(nm);
        if (l > 3 && !strcmp(nm + l - 3, ".gz")) nm[l -= 3] = 0;
        if (l < 4 || strcmp(nm + l - 3, ".ko")) return fail("module is not a .ko or .ko.gz file");
        if (otl + l + 2 > otc) { otc = (otc + l + 2) * 2; ot = xrealloc(ot, otc); }
        memcpy(ot + otl, nm, l);
        ot[otl + l] = '\n';
        otl += l + 1;
        free(nm);
    }

    // the kit: init plus everything else, names checked before anything is written
    struct tar kit;
    if (tar_parse(&kit, kitb, kitl)) return -1;
    const struct tent *init = NULL;
    for (size_t i = 0; i < kit.ne; i++) {
        struct tent *e = &kit.e[i];
        if (!safe_rel(e->name)) return fail("unsafe path in kit.tar (absolute or '..')");
        if (e->type != '0' && e->type != '5' && e->type != '2') return fail("unsupported member type in kit.tar");
        if (!strcmp(e->name, "init")) {
            if (e->type != '0') return fail("kit init is not a regular file");
            if (!(e->mode & 0111)) return fail("kit init is not executable");
            init = e;
        }
    }
    if (!init) return fail("kit.tar has no init");

    // all checks passed, now write the outputs
    if (write_file(vmp, lv.d3.out + vm->off, (size_t)vm->size)) return -1;
    struct cw c;
    memset(&c, 0, sizeof c);
    c.buf = xalloc(WBUF);
    c.fd = open(cpiop, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (c.fd < 0) { unlink(vmp); return io_fail("cannot create", cpiop); }
    int bad = 0;
    static const char *const dirs[] = { "dev", "proc", "sys", "tmp", "run", "mnt", "newroot" };
    for (size_t i = 0; !bad && i < sizeof dirs / sizeof *dirs; i++) bad = cw_dir(&c, dirs[i], 0755);
    if (!bad) bad = cw_node(&c, "dev/console", 020600, NULL, 0, 5, 1);
    if (!bad) bad = cw_node(&c, "init", 0100000 | (init->mode & 07777), kitb + init->off, init->size, 0, 0);
    if (!bad) bad = cw_node(&c, "bin/busybox", 0100755, bb.d3.out + bbe->off, bbe->size, 0, 0);
    if (!bad) bad = cw_node(&c, "sbin/apk.static", 0100755, ak.d3.out + ake->off, ake->size, 0, 0);
    if (!bad) bad = cw_node(&c, "mods/order.txt", 0100644, ot, otl, 0, 0);
    for (size_t i = 0; !bad && i < ms.nord; i++) {
        const char *mpath = ms.m[ms.order[i]].path;
        char full[1024];
        snprintf(full, sizeof full, "lib/modules/%s/%s", kv, mpath);
        const struct tent *me = tar_file(&lv.tar, full);
        if (!me) { bad = fail("a module named by modules.dep is not in linux-virt"); break; }
        size_t pl = strlen(mpath);
        const char *sl = strrchr(mpath, '/');
        const char *base = sl ? sl + 1 : mpath;
        char oname[400];
        int gz = pl > 3 && !strcmp(mpath + pl - 3, ".gz");
        size_t bl = strlen(base) - (gz ? 3 : 0);
        if (bl + 6 > sizeof oname) { bad = fail("module name too long"); break; }
        memcpy(oname, "mods/", 5);
        memcpy(oname + 5, base, bl);
        oname[5 + bl] = 0;
        if (gz) {
            struct inf mo;
            size_t used;
            inf_init(&mo, 0, MAX_MEMBER);
            if (gz_member(lv.d3.out + me->off, (size_t)me->size, &used, &mo)) bad = -1;
            else if (used != me->size) bad = fail("trailing bytes after a module's gzip member");
            else bad = cw_node(&c, oname, 0100644, mo.out, mo.len, 0, 0);
            inf_free(&mo);
        } else bad = cw_node(&c, oname, 0100644, lv.d3.out + me->off, me->size, 0, 0);
    }
    for (size_t i = 0; !bad && i < kit.ne; i++) {
        const struct tent *e = &kit.e[i];
        char full[400];
        if (e == init) continue;
        if (strlen(e->name) + 12 > sizeof full) { bad = fail("kit path too long"); break; }
        snprintf(full, sizeof full, "kurono/kit/%s", e->name);
        if (e->type == '5') bad = cw_dir(&c, full, e->mode ? e->mode : 0755);
        else if (e->type == '2') bad = cw_node(&c, full, 0120777, e->link, strlen(e->link), 0, 0);
        else bad = cw_node(&c, full, 0100000 | (e->mode & 07777), kitb + e->off, e->size, 0, 0);
    }
    for (int i = 0; !bad && i < KAPK_NKEYS; i++) {
        char full[400];
        snprintf(full, sizeof full, "kurono/keys/%s", kapk_keys[i].name);
        bad = cw_node(&c, full, 0100644, kapk_keys[i].pem, strlen(kapk_keys[i].pem), 0, 0);
    }
    if (!bad) bad = cw_node(&c, "kurono/linux-virt.apk", 0100644, lv.file, lv.n, 0, 0);
    if (!bad) bad = cw_node(&c, "kurono/job.conf", 0100644, jobb, jobl, 0, 0);
    if (!bad) bad = cw_node(&c, "kurono/plan.txt", 0100644, planb, planl, 0, 0);
    if (!bad) bad = cw_entry(&c, "TRAILER!!!", 0, 1, 0, 0, NULL, 0, 1);
    if (!bad) bad = cw_flush(&c);
    if (close(c.fd) < 0 && !bad) bad = io_fail("close error on", cpiop);
    if (bad) { unlink(cpiop); unlink(vmp); return -1; }
    printf("kapk: builder ok kv=%s cpio=%llu vmlinuz=%llu\n", kv, (unsigned long long)c.total,
           (unsigned long long)vm->size);
    return 0;
}

// main

// store commands: the Store installs alpine apps on Kurono itself.
//
//   kapk resolve PLAN [-x skip]... INDEX.tar.gz... -- pkg...
//           verifies every index like `index`, then writes the dependency closure of
//           the named packages to PLAN, one line per package:
//             "name version size Q1checksum installed_size repo"
//           repo = the position of its index on the command line (0 = first). a
//           dependency is a package name, or a provided name (so:, cmd:, pc:, a
//           virtual) taken from the p: lines; version constraints are not solved
//           (alpine's index holds one version of each package). skipped names
//           (-x, e.g. musl: Kurono brings its own loader) and the dependencies only
//           they need are left out. a dependency nothing provides is refused.
//   kapk unpack FILE.apk Q1 DESTDIR LIST
//           verifies the apk like `check`, then writes its data member under DESTDIR
//           (directories, files with their mode, symlinks; hardlinks become copies)
//           and lists what it wrote in LIST ("d path", "f path size", "l path").
//           every member path must be relative with no . or .. component, and no
//           member may be written through a symlink this package made.

#include <sys/types.h>

struct rrec {
    char *P, *V, *S, *I, *C, *D, *p;
    int repo, state;   // state: 0 new, 1 queued
};

static struct rrec *g_rr;
static size_t g_nrr, g_caprr;


static void rr_add(struct rrec *r)
{
    if (g_nrr == g_caprr) { g_caprr = g_caprr ? g_caprr * 2 : 4096; g_rr = xrealloc(g_rr, g_caprr * sizeof *g_rr); }
    g_rr[g_nrr++] = *r;
}

// "name>=1.2" -> "name"; leading '!' marks a conflict (returns 0)
static int dep_name(const char *tok, char *out, size_t cap)
{
    if (*tok == '!') return 0;
    size_t i = 0;
    while (tok[i] && !strchr("<>=~", tok[i]) && i < cap - 1) { out[i] = tok[i]; i++; }
    out[i] = 0;
    return i > 0;
}

static int cmd_resolve(int argc, char **argv)
{
    if (argc < 4) return -2;
    const char *planp = argv[0];
    struct smap skip; memset(&skip, 0, sizeof skip);
    int i = 1;
    for (; i < argc && !strcmp(argv[i], "-x"); i += 2) {
        if (i + 1 >= argc) return -2;
        smap_put(&skip, argv[i + 1], (void *)1);
    }
    int nidx = 0;
    struct smap byname; memset(&byname, 0, sizeof byname);
    struct smap byprov; memset(&byprov, 0, sizeof byprov);
    for (; i < argc && strcmp(argv[i], "--"); i++, nidx++) {
        const char *key;
        char *txt = index_text(argv[i], &key);
        if (!txt) return -1;
        struct rrec r; memset(&r, 0, sizeof r); r.repo = nidx;
        for (char *l = txt; ; ) {
            char *nl = strchr(l, '\n');
            if (nl) *nl = 0;
            if (*l && l[1] == ':') {
                switch (l[0]) {
                case 'P': r.P = l + 2; break; case 'V': r.V = l + 2; break;
                case 'S': r.S = l + 2; break; case 'I': r.I = l + 2; break;
                case 'C': r.C = l + 2; break; case 'D': r.D = l + 2; break;
                case 'p': r.p = l + 2; break;
                }
            } else if (!*l || !nl) {
                if (r.P) rr_add(&r);
                memset(&r, 0, sizeof r); r.repo = nidx;
            }
            if (!nl) break;
            l = nl + 1;
        }
    }
    if (i >= argc || nidx == 0) return -2;
    i++;   // past --
    if (i >= argc) return -2;
    // index: names first (earlier index wins), then provided names
    for (size_t k = 0; k < g_nrr; k++) {
        void **v = smap_get(&byname, g_rr[k].P);
        if (!v || !*v) smap_put(&byname, g_rr[k].P, (void *)(k + 1));
    }
    for (size_t k = 0; k < g_nrr; k++) {
        if (!g_rr[k].p) continue;
        char *s = xdup(g_rr[k].p, strlen(g_rr[k].p));
        for (char *t = strtok(s, " "); t; t = strtok(NULL, " ")) {
            char nm[256];
            if (!dep_name(t, nm, sizeof nm)) continue;
            void **v = smap_get(&byprov, nm);
            if (!v || !*v) smap_put(&byprov, xdup(nm, strlen(nm)), (void *)(k + 1));
        }
    }
    size_t *q = xalloc(g_nrr * sizeof *q), qh = 0, qt = 0;
    for (; i < argc; i++) {
        if (!valid_token(argv[i], "._+-")) return fail("bad package name on the command line");
        void **v = smap_get(&byname, argv[i]);
        if (!v || !*v) { fprintf(stderr, "kapk: no package %s\n", argv[i]); return fail("a requested package is not in the index"); }
        size_t k = (size_t)*v - 1;
        if (!g_rr[k].state) { g_rr[k].state = 1; q[qt++] = k; }
    }
    while (qh < qt) {
        struct rrec *r = &g_rr[q[qh++]];
        if (!r->D) continue;
        char *s = xdup(r->D, strlen(r->D));
        for (char *t = strtok(s, " "); t; t = strtok(NULL, " ")) {
            char nm[256];
            if (!dep_name(t, nm, sizeof nm)) continue;
            void **sv = smap_get(&skip, nm);
            if (sv && *sv) continue;
            void **v = smap_get(&byname, nm);
            if (!v || !*v) v = smap_get(&byprov, nm);
            if (!v || !*v) { fprintf(stderr, "kapk: nothing provides %s (needed by %s)\n", nm, r->P); return fail("a dependency is not in the index"); }
            size_t k = (size_t)*v - 1;
            void **sk = smap_get(&skip, g_rr[k].P);
            if (sk && *sk) continue;
            if (!g_rr[k].state) { g_rr[k].state = 1; q[qt++] = k; }
        }
        free(s);
    }
    size_t cap = 4096, pl = 0;
    char *plan = xalloc(cap);
    for (size_t j = 0; j < qt; j++) {
        struct rrec *r = &g_rr[q[j]];
        if (!r->V || !r->S || !r->C) return fail("index record lacks V, S or C");
        if (!valid_token(r->V, "._+-~") || !valid_token(r->S, "") || strlen(r->C) != 30 || strncmp(r->C, "Q1", 2))
            return fail("bad index record");
        if (strtoul(r->S, NULL, 10) > MAX_PKG) return fail("a package is larger than kapk handles");
        if (pl + 600 > cap) { cap *= 2; plan = xrealloc(plan, cap); }
        pl += (size_t)snprintf(plan + pl, 600, "%s %s %s %s %s %d\n", r->P, r->V, r->S, r->C,
                               r->I && valid_token(r->I, "") ? r->I : "0", r->repo);
    }
    if (write_file(planp, (uint8_t *)plan, pl)) return -1;
    printf("kapk: resolve ok packages=%zu\n", qt);
    return 0;
}

static int mkdirs(char *path)
{
    for (char *s = path + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(path, 0755) && errno != EEXIST) { *s = '/'; return io_fail("mkdir", path); }
        *s = '/';
    }
    if (mkdir(path, 0755) && errno != EEXIST) return io_fail("mkdir", path);
    return 0;
}

static int cmd_unpack(int argc, char **argv)
{
    if (argc != 4) return -2;
    const char *dest = argv[2], *listp = argv[3];
    if (dest[0] != '/') return fail("DESTDIR must be absolute");
    struct apkv a;
    if (apk_verify(argv[0], argv[1], 1, &a)) return -1;
    struct smap links; memset(&links, 0, sizeof links);
    size_t cap = 1 << 16, ll = 0;
    char *list = xalloc(cap);
    char full[4096];
    size_t nf = 0, nbytes = 0;
    for (size_t k = 0; k < a.tar.ne; k++) {
        struct tent *e = &a.tar.e[k];
        if (!e->name || !*e->name) continue;
        if (e->name[0] == '.' && strchr(e->name, '/') == NULL) continue;   // .PKGINFO, .SIGN.* (never in data, but)
        if (!safe_rel(e->name)) return fail("a package member has an unsafe path");
        // never write below a symlink this package made: a link plus a member under it
        // could reach outside DESTDIR.
        for (char *s = e->name; (s = strchr(s, '/')); s++) {
            *s = 0;
            void **v = smap_get(&links, e->name);
            *s = '/';
            if (v && *v) return fail("a package member is below one of its own symlinks");
        }
        if (snprintf(full, sizeof full, "%s/%s", dest, e->name) >= (int)sizeof full) return fail("path too long");
        char *slash = strrchr(full, '/');
        *slash = 0;
        if (mkdirs(full)) return -1;
        *slash = '/';
        if (ll + strlen(e->name) + 40 > cap) { cap *= 2; list = xrealloc(list, cap); }
        if (e->type == '5') {
            if (mkdir(full, (e->mode & 0777) | 0700) && errno != EEXIST) return io_fail("mkdir", full);
            ll += (size_t)sprintf(list + ll, "d %s\n", e->name);
        } else if (e->type == '2') {
            if (!e->link) return fail("symlink without a target");
            unlink(full);
            if (symlink(e->link, full)) return io_fail("symlink", full);
            smap_put(&links, e->name, (void *)1);
            ll += (size_t)sprintf(list + ll, "l %s\n", e->name);
        } else if (e->type == '0' || e->type == '1') {
            const uint8_t *data = a.d3.out + e->off;
            uint64_t size = e->size;
            if (e->type == '1') {
                const struct tent *t = e->link ? tar_file(&a.tar, e->link) : NULL;
                if (!t || t->type != '0') return fail("hardlink to a missing member");
                data = a.d3.out + t->off; size = t->size;
            }
            unlink(full);
            int fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, (e->mode & 0777) | 0600);
            if (fd < 0) return io_fail("open", full);
            // size a large file once: a file in ram grown chunk by chunk keeps up to twice its size
            if (size > WCHUNK) (void)!ftruncate(fd, (off_t)size);
            if (wr_all(fd, data, (size_t)size)) { close(fd); return -1; }
            close(fd);
            nf++; nbytes += size;
            ll += (size_t)sprintf(list + ll, "f %s %llu\n", e->name, (unsigned long long)size);
        }
    }
    if (write_file(listp, (uint8_t *)list, ll)) return -1;
    printf("kapk: unpack ok files=%zu bytes=%zu\n", nf, nbytes);
    return 0;
}

int main(int argc, char **argv)
{
    int r;
    crc_init();
    if (argc >= 2 && !strcmp(argv[1], "index")) r = cmd_index(argc - 2, argv + 2);
    else if (argc >= 2 && !strcmp(argv[1], "check")) r = cmd_check(argc - 2, argv + 2);
    else if (argc >= 2 && !strcmp(argv[1], "builder")) r = cmd_builder(argc - 2, argv + 2);
    else if (argc >= 2 && !strcmp(argv[1], "resolve")) r = cmd_resolve(argc - 2, argv + 2);
    else if (argc >= 2 && !strcmp(argv[1], "unpack")) r = cmd_unpack(argc - 2, argv + 2);
    else r = -2;
    if (r == 0) return 0;
    if (r == -2) {
        fprintf(stderr, "usage: kapk index INDEX.tar.gz PLAN pkg... | check FILE.apk Q1 | builder DIR KIT.tar JOB.conf OUT.cpio OUT-VMLINUZ | resolve PLAN [-x skip].. INDEX.. -- pkg.. | unpack FILE.apk Q1 DEST LIST\n");
        return 2;
    }
    fprintf(stderr, "kapk: refused: %s\n", g_why ? g_why : "unknown error");
    return g_io ? 3 : 1;
}

// end of file.
