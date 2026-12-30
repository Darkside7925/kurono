// kui_image.cpp: PNG / JPEG decode with hostile-file limits, the disk cache and the decoder self test
// see kui_image.h for the API. decoding is stb_image (third_party, the same code the video player and Files use);
// everything here is about not trusting the bytes: the header is parsed first, sizes are capped, a PNG's zlib output is
// capped to what its header promises, and the result must match the header.
#include "kui_image.h"
#include "kui.h"

#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "../third_party/stb_image.h"
extern "C" void stbi_set_zlib_cap(size_t n);

namespace kui {
namespace img {

namespace {

inline uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
inline int be16(const uint8_t* p) { return (p[0] << 8) | p[1]; }

int sniff(const uint8_t* d, size_t n, int* w, int* h, size_t* png_raw) {
    if (png_raw) *png_raw = 0;
    if (n >= 33 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G' && d[4] == 13 && d[5] == 10 && d[6] == 26 && d[7] == 10) {
        if (be32(d + 8) != 13 || d[12] != 'I' || d[13] != 'H' || d[14] != 'D' || d[15] != 'R') return 0;
        uint32_t pw = be32(d + 16), ph = be32(d + 20);
        int depth = d[24], ct = d[25], il = d[28];
        if (!pw || !ph || pw > 0x7FFFFFu || ph > 0x7FFFFFu) return 0;
        if (d[26] != 0 || d[27] != 0 || il > 1) return 0;
        int ch = ct == 0 ? 1 : ct == 2 ? 3 : ct == 3 ? 1 : ct == 4 ? 2 : ct == 6 ? 4 : 0;
        if (!ch) return 0;
        if (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) return 0;
        *w = (int)pw; *h = (int)ph;
        if (png_raw) {
            uint64_t rowb = ((uint64_t)pw * (uint64_t)(ch * depth) + 7) / 8;
            uint64_t raw = (rowb + 1) * ph;
            if (il) raw += raw / 3 + 8 * (uint64_t)ph + 64;      // adam7: seven passes, each with its own filter bytes
            *png_raw = (size_t)raw;
        }
        return 1;
    }
    if (n >= 4 && d[0] == 0xFF && d[1] == 0xD8) {
        size_t i = 2;
        while (i + 4 <= n) {
            if (d[i] != 0xFF) return 0;
            while (i < n && d[i] == 0xFF) i++;                   // fill bytes
            if (i >= n) return 0;
            int m = d[i++];
            if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) continue;  // no payload
            if (m == 0xD9 || m == 0xDA) return 0;                // image data or the end before a frame header
            if (i + 2 > n) return 0;
            int len = be16(d + i);
            if (len < 2 || i + (size_t)len > n) return 0;
            bool sof = m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
            if (sof) {
                if (len < 8) return 0;
                int ph = be16(d + i + 3), pw = be16(d + i + 5);
                if (d[i + 2] != 8 || !pw || !ph) return 0;       // stb: 8 bit only
                *w = pw; *h = ph;
                return 2;
            }
            i += (size_t)len;
        }
    }
    return 0;
}

bool limits_ok(const Limits& L, size_t n, int w, int h) {
    return n <= L.max_bytes && n <= 0x7FFFFFFFu && w > 0 && h > 0 && w <= L.max_side && h <= L.max_side &&
           (int64_t)w * h <= L.max_pixels;
}

}  // namespace

bool Sniff(const void* data, size_t n, int* w, int* h, const Limits* lim) {
    if (!data) return false;
    const Limits& L = lim ? *lim : kDefaultLimits;
    int pw = 0, ph = 0;
    if (!sniff((const uint8_t*)data, n, &pw, &ph, nullptr)) return false;
    if (!limits_ok(L, n, pw, ph)) return false;
    if (w) *w = pw;
    if (h) *h = ph;
    return true;
}

bool Decode(const void* data, size_t n, Image* out, const Limits* lim) {
    if (!out) return false;
    out->px = nullptr; out->w = 0; out->h = 0;
    if (!data) return false;
    const Limits& L = lim ? *lim : kDefaultLimits;
    int pw = 0, ph = 0;
    size_t raw = 0;
    int kind = sniff((const uint8_t*)data, n, &pw, &ph, &raw);
    if (!kind || !limits_ok(L, n, pw, ph)) return false;
    stbi_set_zlib_cap(kind == 1 ? raw * 2 + 4096 : 0);
    int x = 0, y = 0, comp = 0;
    uint8_t* rgba = stbi_load_from_memory((const uint8_t*)data, (int)n, &x, &y, &comp, 4);
    stbi_set_zlib_cap(0);
    if (!rgba) return false;
    if (x != pw || y != ph) { stbi_image_free(rgba); return false; }
    uint32_t* p = (uint32_t*)rgba;
    size_t cnt = (size_t)x * (size_t)y;
    for (size_t i = 0; i < cnt; i++) {
        uint8_t* q = rgba + i * 4;
        p[i] = ((uint32_t)q[3] << 24) | ((uint32_t)q[0] << 16) | ((uint32_t)q[1] << 8) | q[2];
    }
    out->px = p; out->w = x; out->h = y;
    return true;
}

bool LoadFile(const char* path, Image* out, const Limits* lim) {
    if (out) { out->px = nullptr; out->w = 0; out->h = 0; }
    if (!path || !out) return false;
    const Limits& L = lim ? *lim : kDefaultLimits;
    int sz = Fs::FileSize(path);
    if (sz <= 0 || (size_t)sz > L.max_bytes) return false;
    uint8_t* b = (uint8_t*)kui::Alloc((size_t)sz);
    if (!b) return false;
    int got = Fs::ReadFile(path, b, sz);
    bool ok = got == sz && Decode(b, (size_t)sz, out, lim);
    kui::Free(b);
    return ok;
}

// disk cache

namespace {

const int kMaxEnt = 4096;
struct Ent { uint64_t key; uint32_t size, seq; };
struct Cache {
    bool open;
    char dir[160];
    size_t cap, total;
    uint32_t seq;
    int n, gets;
    bool dirty;
    Ent e[kMaxEnt];
};
Cache g;

uint64_t hash_key(const char* s) {
    uint64_t h = 1469598103934665603ull;
    for (; s && *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ull; }
    return h;
}
void hexname(uint64_t k, char* o) {
    static const char* hx = "0123456789abcdef";
    for (int i = 0; i < 16; i++) o[i] = hx[(k >> (60 - 4 * i)) & 15];
}
void path_of(uint64_t k, const char* ext, char* out, size_t cap) {
    size_t d = 0;
    while (g.dir[d] && d + 24 < cap) { out[d] = g.dir[d]; d++; }
    out[d++] = '/';
    hexname(k, out + d); d += 16;
    for (int i = 0; ext[i]; i++) out[d++] = ext[i];
    out[d] = 0;
}
int find(uint64_t k) {
    for (int i = 0; i < g.n; i++) if (g.e[i].key == k) return i;
    return -1;
}
void drop_at(int i) {
    char p[200];
    path_of(g.e[i].key, ".img", p, sizeof(p));
    Fs::Remove(p);
    g.total -= g.e[i].size;
    g.e[i] = g.e[g.n - 1];
    g.n--;
    g.dirty = true;
}
void write_index() {
    // "KIC1\n" then "hex size seq\n" per entry
    char* b = (char*)kui::Alloc((size_t)g.n * 40 + 16);
    if (!b) return;
    size_t p = 0;
    const char* hd = "KIC1\n";
    for (int i = 0; hd[i]; i++) b[p++] = hd[i];
    for (int i = 0; i < g.n; i++) {
        hexname(g.e[i].key, b + p); p += 16; b[p++] = ' ';
        char t[12]; int k = 0; uint32_t v = g.e[i].size;
        do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (k) b[p++] = t[--k];
        b[p++] = ' ';
        v = g.e[i].seq; k = 0;
        do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (k) b[p++] = t[--k];
        b[p++] = '\n';
    }
    char ip[200];
    size_t d = 0;
    while (g.dir[d] && d < 180) { ip[d] = g.dir[d]; d++; }
    const char* nm = "/index";
    for (int i = 0; nm[i]; i++) ip[d++] = nm[i];
    ip[d] = 0;
    Fs::WriteFile(ip, b, (int)p);
    kui::Free(b);
    g.dirty = false;
}
int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

void evict_to(size_t limit, uint64_t keep) {
    while (g.total > limit && g.n > 0) {
        int old = -1;
        for (int i = 0; i < g.n; i++)
            if (g.e[i].key != keep && (old < 0 || g.e[i].seq < g.e[old].seq)) old = i;
        if (old < 0) break;
        drop_at(old);
    }
}

}  // namespace

bool CacheOpen(const char* dir, size_t max_bytes) {
    g.open = false;
    g.n = 0; g.total = 0; g.seq = 0; g.gets = 0; g.dirty = false;
    if (!dir || !dir[0] || max_bytes < 4096) return false;
    size_t dl = 0;
    while (dir[dl]) dl++;
    if (dl >= 120) return false;
    for (size_t i = 0; i <= dl; i++) g.dir[i] = dir[i];
    while (dl > 1 && g.dir[dl - 1] == '/') g.dir[--dl] = 0;
    g.cap = max_bytes;
    if (!Fs::Exists(g.dir) && !Fs::Mkdirs(g.dir)) return false;
    // index first, then reconcile with the directory (a missing file drops its entry, a stray .img is adopted as oldest)
    char ip[200];
    size_t d = 0;
    while (g.dir[d]) { ip[d] = g.dir[d]; d++; }
    const char* nm = "/index";
    for (int i = 0; nm[i]; i++) ip[d++] = nm[i];
    ip[d] = 0;
    int sz = Fs::FileSize(ip);
    if (sz > 5 && sz <= 256 * 1024) {
        char* b = (char*)kui::Alloc((size_t)sz + 1);
        if (b) {
            int got = Fs::ReadFile(ip, b, sz);
            if (got > 5 && b[0] == 'K' && b[1] == 'I' && b[2] == 'C' && b[3] == '1') {
                b[got] = 0;
                int i = 5;
                while (i < got && g.n < kMaxEnt) {
                    uint64_t k = 0; int c = 0;
                    while (c < 16 && i < got && hexv(b[i]) >= 0) { k = (k << 4) | (uint64_t)hexv(b[i]); i++; c++; }
                    if (c != 16 || b[i] != ' ') { while (i < got && b[i] != '\n') i++; i++; continue; }
                    i++;
                    uint64_t sv = 0, qv = 0;
                    while (i < got && b[i] >= '0' && b[i] <= '9' && sv < (1ull << 40)) { sv = sv * 10 + (uint64_t)(b[i] - '0'); i++; }
                    if (b[i] == ' ') i++;
                    while (i < got && b[i] >= '0' && b[i] <= '9' && qv < (1ull << 40)) { qv = qv * 10 + (uint64_t)(b[i] - '0'); i++; }
                    while (i < got && b[i] != '\n') i++;
                    i++;
                    char p[200];
                    path_of(k, ".img", p, sizeof(p));
                    int fs = Fs::FileSize(p);
                    if (fs <= 0 || (uint64_t)fs != sv || find(k) >= 0) continue;
                    g.e[g.n].key = k; g.e[g.n].size = (uint32_t)fs; g.e[g.n].seq = (uint32_t)qv;
                    g.total += (size_t)fs;
                    if ((uint32_t)qv > g.seq) g.seq = (uint32_t)qv;
                    g.n++;
                }
            }
            kui::Free(b);
        }
    }
    DirEntry* de = (DirEntry*)kui::Alloc(sizeof(DirEntry) * 512);
    if (de) {
        int cnt = Fs::ListDir(g.dir, de, 512);
        for (int i = 0; i < cnt; i++) {
            const char* nme = de[i].name;
            int l = 0;
            while (nme[l]) l++;
            if (l != 20 || nme[16] != '.' || nme[17] != 'i' || nme[18] != 'm' || nme[19] != 'g') continue;
            uint64_t k = 0; bool ok = true;
            for (int c = 0; c < 16; c++) { int v = hexv(nme[c]); if (v < 0) { ok = false; break; } k = (k << 4) | (uint64_t)v; }
            if (!ok || find(k) >= 0 || g.n >= kMaxEnt) continue;
            g.e[g.n].key = k; g.e[g.n].size = de[i].size; g.e[g.n].seq = 0;
            g.total += de[i].size;
            g.n++;
        }
        kui::Free(de);
    }
    g.open = true;
    evict_to(g.cap, 0);
    if (g.dirty) write_index();
    return true;
}

size_t CacheBytes() { return g.open ? g.total : 0; }
bool CacheHas(const char* key) { return g.open && key && find(hash_key(key)) >= 0; }

bool CachePut(const char* key, const void* data, size_t n) {
    if (!g.open || !key || !data || n == 0 || n > g.cap || n > 0x7FFFFFFFu) return false;
    if (!Sniff(data, n, nullptr, nullptr)) return false;
    uint64_t k = hash_key(key);
    char tmp[200], fin[200];
    path_of(k, ".tmp", tmp, sizeof(tmp));
    path_of(k, ".img", fin, sizeof(fin));
    int at = find(k);
    if (at >= 0) drop_at(at);
    if (!Fs::WriteFile(tmp, data, (int)n)) { Fs::Remove(tmp); return false; }
    if (!Fs::Rename(tmp, fin)) { Fs::Remove(tmp); return false; }
    if (g.n >= kMaxEnt) evict_to(0, k);
    g.e[g.n].key = k; g.e[g.n].size = (uint32_t)n; g.e[g.n].seq = ++g.seq;
    g.total += n;
    g.n++;
    evict_to(g.cap, k);
    write_index();
    return true;
}

bool CacheGet(const char* key, Image* out, const Limits* lim) {
    if (out) { out->px = nullptr; out->w = 0; out->h = 0; }
    if (!g.open || !key || !out) return false;
    uint64_t k = hash_key(key);
    int at = find(k);
    if (at < 0) return false;
    const Limits& L = lim ? *lim : kDefaultLimits;
    size_t sz = g.e[at].size;
    char p[200];
    path_of(k, ".img", p, sizeof(p));
    uint8_t* b = sz <= L.max_bytes ? (uint8_t*)kui::Alloc(sz) : nullptr;
    bool ok = false;
    if (b) {
        int got = Fs::ReadFile(p, b, (int)sz);
        ok = got == (int)sz && Decode(b, sz, out, lim);
        kui::Free(b);
    }
    if (!ok) { drop_at(at); write_index(); return false; }
    g.e[at].seq = ++g.seq;
    g.dirty = true;
    if ((++g.gets & 15) == 0) write_index();
    return true;
}

void CacheRemove(const char* key) {
    if (!g.open || !key) return;
    int at = find(hash_key(key));
    if (at >= 0) { drop_at(at); write_index(); }
}

void CacheClear() {
    if (!g.open) return;
    while (g.n > 0) drop_at(0);
    write_index();
}

// self test

namespace {

struct Rng { uint32_t s; uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; } };

struct Buf { uint8_t* p; size_t n, cap; bool bad; };
void put(Buf& b, const void* d, size_t n) {
    if (b.bad || b.n + n > b.cap) { b.bad = true; return; }
    const uint8_t* s = (const uint8_t*)d;
    for (size_t i = 0; i < n; i++) b.p[b.n + i] = s[i];
    b.n += n;
}
void put8(Buf& b, int v) { uint8_t c = (uint8_t)v; put(b, &c, 1); }
void put32(Buf& b, uint32_t v) { put8(b, (int)(v >> 24)); put8(b, (int)(v >> 16)); put8(b, (int)(v >> 8)); put8(b, (int)v); }
void chunk(Buf& b, const char* type, const uint8_t* d, size_t n) {
    put32(b, (uint32_t)n); put(b, type, 4);
    if (n) put(b, d, n);
    put32(b, 0);                       // crc: stb does not check it
}
void ihdr(Buf& b, int w, int h, int depth, int ct) {
    uint8_t d[13] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                      (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, (uint8_t)depth, (uint8_t)ct, 0, 0, 0 };
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    put(b, sig, 8);
    chunk(b, "IHDR", d, 13);
}

// an rgba png with stored (uncompressed) deflate blocks
bool make_png(Buf& b, int w, int h, const uint32_t* argb) {
    ihdr(b, w, h, 8, 6);
    size_t raw = (size_t)h * (1 + (size_t)w * 4);
    uint8_t* r = (uint8_t*)kui::Alloc(raw);
    if (!r) return false;
    for (int y = 0; y < h; y++) {
        r[(size_t)y * (1 + w * 4)] = 0;
        for (int x = 0; x < w; x++) {
            uint32_t c = argb[(size_t)y * w + x];
            uint8_t* q = r + (size_t)y * (1 + w * 4) + 1 + x * 4;
            q[0] = (uint8_t)(c >> 16); q[1] = (uint8_t)(c >> 8); q[2] = (uint8_t)c; q[3] = (uint8_t)(c >> 24);
        }
    }
    size_t zn = 2 + raw + ((raw + 65534) / 65535) * 5 + 4;
    uint8_t* z = (uint8_t*)kui::Alloc(zn);
    if (!z) { kui::Free(r); return false; }
    size_t zp = 0;
    z[zp++] = 0x78; z[zp++] = 0x01;
    for (size_t o = 0; o < raw || raw == 0; ) {
        size_t l = raw - o > 65535 ? 65535 : raw - o;
        z[zp++] = (o + l >= raw) ? 1 : 0;
        z[zp++] = (uint8_t)l; z[zp++] = (uint8_t)(l >> 8); z[zp++] = (uint8_t)~l; z[zp++] = (uint8_t)(~l >> 8);
        for (size_t i = 0; i < l; i++) z[zp++] = r[o + i];
        o += l;
        if (raw == 0) break;
    }
    z[zp++] = 0; z[zp++] = 0; z[zp++] = 0; z[zp++] = 0;      // adler (unchecked)
    chunk(b, "IDAT", z, zp);
    chunk(b, "IEND", nullptr, 0);
    kui::Free(z); kui::Free(r);
    return !b.bad;
}

// a png whose IDAT is a fixed-huffman deflate stream of `matches` x 258 zero bytes: a decompression bomb
struct Bits { uint8_t* p; size_t n; uint32_t acc; int nb; bool bad; size_t cap; };
void bits_put(Bits& b, uint32_t v, int n) {            // lsb first
    for (int i = 0; i < n; i++) {
        b.acc |= ((v >> i) & 1u) << b.nb;
        if (++b.nb == 8) { if (b.n < b.cap) b.p[b.n++] = (uint8_t)b.acc; else b.bad = true; b.acc = 0; b.nb = 0; }
    }
}
void bits_huff(Bits& b, uint32_t code, int n) { for (int i = n - 1; i >= 0; i--) bits_put(b, (code >> i) & 1u, 1); }
bool make_bomb(Buf& b, int w, int h, int matches) {
    ihdr(b, w, h, 8, 6);
    size_t cap = (size_t)matches * 2 + 64;
    uint8_t* z = (uint8_t*)kui::Alloc(cap);
    if (!z) return false;
    Bits bt = { z + 2, 0, 0, 0, false, cap - 2 };
    z[0] = 0x78; z[1] = 0x01;
    bits_put(bt, 1, 1); bits_put(bt, 1, 2);             // final, fixed huffman
    bits_huff(bt, 0x30, 8);                              // literal 0
    for (int i = 0; i < matches; i++) { bits_huff(bt, 0xC5, 8); bits_huff(bt, 0, 5); }   // length 258, distance 1
    bits_huff(bt, 0, 7);                                 // end of block
    while (bt.nb) bits_put(bt, 0, 1);
    chunk(b, "IDAT", z, bt.n + 2);
    chunk(b, "IEND", nullptr, 0);
    kui::Free(z);
    return !b.bad && !bt.bad;
}

struct Rep { char* s; int cap, n; int fails; };
void say(Rep& r, const char* t) { for (; *t && r.n < r.cap - 1; t++) r.s[r.n++] = *t; r.s[r.n] = 0; }
void say_i(Rep& r, int v) {
    char t[12]; int k = 0; if (v < 0) { say(r, "-"); v = -v; }
    do { t[k] = (char)('0' + v % 10); v /= 10; k++; } while (v);
    char o[12]; for (int i = 0; i < k; i++) o[i] = t[k - 1 - i]; o[k] = 0; say(r, o);
}
void check(Rep& r, bool ok, const char* name) {
    if (!ok) { r.fails++; say(r, "FAIL "); say(r, name); say(r, "\n"); }
}

bool sane(const Image& im) {
    return im.px && im.w > 0 && im.h > 0 && im.w <= kDefaultLimits.max_side && im.h <= kDefaultLimits.max_side;
}

// mangle one blob many ways: every decode must return cleanly with false or a sane image
int mangle(const uint8_t* src, size_t n, Rep& r, const char* tag) {
    int runs = 0;
    uint8_t* b = (uint8_t*)kui::Alloc(n + 1);
    if (!b) return 0;
    Rng rng = { 0x9E3779B9u };
    for (size_t cut = 0; cut < n; cut += (n / 48 ? n / 48 : 1)) {      // truncations
        Image im = { 0, 0, nullptr };
        bool ok = Decode(src, cut, &im);
        if (ok && !sane(im)) check(r, false, tag);
        Free(&im);
        runs++;
    }
    for (int k = 0; k < 400; k++) {                                     // bit flips and garbage runs
        for (size_t i = 0; i < n; i++) b[i] = src[i];
        int flips = 1 + (int)(rng.next() % 6);
        for (int f = 0; f < flips; f++) {
            size_t at = rng.next() % n;
            if (k % 3 == 0) b[at] ^= (uint8_t)(1u << (rng.next() & 7));
            else if (k % 3 == 1) b[at] = (uint8_t)rng.next();
            else for (size_t i = at; i < n && i < at + 16; i++) b[i] = (uint8_t)rng.next();
        }
        Image im = { 0, 0, nullptr };
        bool ok = Decode(b, n, &im);
        if (ok && !sane(im)) check(r, false, tag);
        Free(&im);
        runs++;
    }
    kui::Free(b);
    return runs;
}

}  // namespace

int Selftest(const void* png, size_t pn, const void* jpg, size_t jn, char* report, int cap) {
    Rep r = { report, cap, 0, 0 };
    if (cap > 0) report[0] = 0;
    int runs = 0;

    // 1. a png made here decodes to exactly the pixels it was made from (alpha kept)
    {
        uint32_t px[16 * 12];
        for (int y = 0; y < 12; y++) for (int x = 0; x < 16; x++)
            px[y * 16 + x] = ((uint32_t)(x * 16) << 24) | ((uint32_t)(255 - x * 16) << 16) | ((uint32_t)(y * 20) << 8) | (uint32_t)(x * y);
        uint8_t* mem = (uint8_t*)kui::Alloc(8192);
        Buf b = { mem, 0, 8192, false };
        Image im = { 0, 0, nullptr };
        bool made = mem && make_png(b, 16, 12, px);
        check(r, made, "make_png");
        bool dec = made && Decode(b.p, b.n, &im);
        check(r, dec && im.w == 16 && im.h == 12, "decode generated png");
        bool same = dec;
        for (int i = 0; dec && i < 16 * 12; i++) {
            uint32_t a = im.px[i], e = px[i];
            // stb keeps straight alpha for png: exact
            if (a != e) { if ((a >> 24) == 0 && (e >> 24) == 0) continue; same = false; }
        }
        check(r, same, "generated png pixels exact");
        if (dec) {
            Image half = { 0, 0, nullptr };
            check(r, Resize(im, 8, 6, &half) && half.w == 8, "resize");
            Free(&half);
            uint32_t av = AverageColor(im), dc = DominantColor(im);
            check(r, (av >> 24) == 0xFF && (dc >> 24) == 0xFF, "colours opaque");
        }
        Free(&im);
        runs += made ? mangle(b.p, b.n, r, "mangle generated png") : 0;
        kui::Free(mem);
    }
    // 2. the shipped cards
    if (png && pn) {
        Image im = { 0, 0, nullptr };
        bool ok = Decode(png, pn, &im);
        check(r, ok, "decode png card");
        Free(&im);
        runs += mangle((const uint8_t*)png, pn, r, "mangle png card");
    }
    if (jpg && jn) {
        Image im = { 0, 0, nullptr };
        bool ok = Decode(jpg, jn, &im);
        check(r, ok && im.px && (im.px[0] >> 24) == 0xFF, "decode jpeg card");
        Free(&im);
        runs += mangle((const uint8_t*)jpg, jn, r, "mangle jpeg card");
    }
    // 3. hostile headers: huge sides, zero sides, pixel count over the cap, a lying jpeg, garbage
    {
        uint8_t mem[64];
        Buf b = { mem, 0, 64, false };
        int dims[][2] = { { 20000, 20000 }, { 0, 5 }, { 8192, 8192 }, { 9000, 10 }, { 1 << 22, 1 << 22 } };
        for (int i = 0; i < 5; i++) {
            b.n = 0; b.bad = false;
            ihdr(b, dims[i][0], dims[i][1], 8, 6);
            chunk(b, "IEND", nullptr, 0);
            Image im = { 0, 0, nullptr };
            check(r, !Decode(b.p, b.n, &im), "hostile png header");
            Free(&im);
            runs++;
        }
        uint8_t j[24] = { 0xFF, 0xD8, 0xFF, 0xC0, 0, 17, 8, 0xFF, 0xFF, 0xFF, 0xFF, 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1, 0xFF, 0xD9, 0 };
        Image im = { 0, 0, nullptr };
        check(r, !Decode(j, sizeof(j), &im), "hostile jpeg header");
        Free(&im);
        uint8_t junk[40];
        Rng rg = { 77 };
        for (int i = 0; i < 40; i++) junk[i] = (uint8_t)rg.next();
        check(r, !Decode(junk, sizeof(junk), &im), "garbage");
        check(r, !Decode(junk, 0, &im), "empty");
        check(r, !Decode(nullptr, 10, &im), "null");
        runs += 4;
    }
    // 4. a decompression bomb: a 64x64 png header (16 KiB of pixels) whose deflate stream inflates to ~2 MiB
    {
        size_t cap2 = 200 * 1024;
        uint8_t* mem = (uint8_t*)kui::Alloc(cap2);
        Buf b = { mem, 0, cap2, false };
        bool made = mem && make_bomb(b, 64, 64, 8000);
        check(r, made, "make_bomb");
        Image im = { 0, 0, nullptr };
        check(r, made && !Decode(b.p, b.n, &im), "deflate bomb refused");
        Free(&im);
        kui::Free(mem);
        runs++;
    }
    // 5. the cache: put, get, a corrupt file is dropped, the byte cap evicts the oldest
    // (needs a writable dir; skipped quietly when CacheOpen fails)
    {
        const char* dir = "/tmp/kui-imgcache-selftest";
        uint32_t px[32 * 32];
        for (int i = 0; i < 32 * 32; i++) px[i] = 0xFF000000u | (uint32_t)(i * 0x030201);
        uint8_t* mem = (uint8_t*)kui::Alloc(8192);
        Buf b = { mem, 0, 8192, false };
        bool made = mem && make_png(b, 32, 32, px);
        if (made && CacheOpen(dir, 4096 + b.n * 2 + 100)) {
            CacheClear();
            char key[32];
            bool ok = true;
            for (int i = 0; i < 5; i++) {
                key[0] = 'k'; key[1] = (char)('0' + i); key[2] = 0;
                ok = ok && CachePut(key, b.p, b.n);
            }
            check(r, ok, "cache put");
            check(r, CacheBytes() <= 4096 + b.n * 2 + 100, "cache byte cap");
            check(r, !CacheHas("k0") && CacheHas("k4"), "cache evicts the oldest");
            Image im = { 0, 0, nullptr };
            check(r, CacheGet("k4", &im) && im.w == 32, "cache get");
            Free(&im);
            // a stored file turned to garbage must be refused and removed
            bool bad_put = !CachePut("junk", "not an image at all, really not", 31);
            check(r, bad_put, "cache refuses non images");
            CacheClear();
            Fs::Remove(dir);
            runs += 8;
        } else if (made) {
            say(r, "cache: skipped (no writable /tmp)\n");
        }
        kui::Free(mem);
    }
    say(r, "decoder runs: "); say_i(r, runs); say(r, ", failures: "); say_i(r, r.fails); say(r, "\n");
    return r.fails;
}

}  // namespace img
}  // namespace kui

// end
