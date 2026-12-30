// zipdir.h: the file list of a zip, read from its central directory. every offset and length is
// checked against the buffer and names that would leave the target folder are refused.
#pragma once
#include <stdint.h>

namespace ZipDir {

struct Entry {
    char     name[200];
    uint32_t method;     // 0 stored, 8 deflate
    uint32_t csize, usize;
    uint32_t data;       // offset of the compressed bytes in the zip
    bool     dir;
};

static inline uint32_t r16(const uint8_t* p) { return p[0] | (p[1] << 8); }
static inline uint32_t r32(const uint8_t* p) { return r16(p) | (r16(p + 2) << 16); }

// relative, no "..", no control bytes, no backslash
static inline bool name_ok(const char* s) {
    if (!s[0] || s[0] == '/') return false;
    for (int i = 0; s[i]; i++) if ((unsigned char)s[i] < 0x20 || s[i] == '\\' || s[i] == 0x7f) return false;
    for (int i = 0; s[i];) {
        int b = i;
        while (s[i] && s[i] != '/') i++;
        int n = i - b;
        if (n == 2 && s[b] == '.' && s[b + 1] == '.') return false;
        if (n == 1 && s[b] == '.') return false;
        if (n == 0) return false;
        if (s[i] == '/') i++;
    }
    return true;
}

// calls fn(entry) for every usable entry. returns how many were skipped, or -1 when this is no zip.
template <typename F>
static inline int walk(const uint8_t* z, uint32_t n, F fn) {
    if (n < 22) return -1;
    uint32_t eocd = 0;
    bool found = false;
    uint32_t back = n - 22;
    for (uint32_t i = 0; i <= back && i <= 65535; i++)
        if (r32(z + back - i) == 0x06054b50u) { eocd = back - i; found = true; break; }
    if (!found) return -1;
    uint32_t count = r16(z + eocd + 10), at = r32(z + eocd + 16);
    int skipped = 0;
    for (uint32_t k = 0; k < count; k++) {
        if (at > n || n - at < 46 || r32(z + at) != 0x02014b50u) return -1;
        const uint8_t* c = z + at;
        uint32_t flags = r16(c + 8), method = r16(c + 10);
        uint32_t csize = r32(c + 20), usize = r32(c + 24);
        uint32_t nl = r16(c + 28), xl = r16(c + 30), cl = r16(c + 32), lo = r32(c + 42);
        if (n - at - 46 < nl + xl + cl) return -1;
        at += 46 + nl + xl + cl;
        Entry e;
        if (nl >= sizeof(e.name) || (flags & 1) || (method != 0 && method != 8)) { skipped++; continue; }
        for (uint32_t i = 0; i < nl; i++) e.name[i] = (char)c[46 + i];
        e.name[nl] = 0;
        e.dir = nl && e.name[nl - 1] == '/';
        if (e.dir) e.name[nl - 1] = 0;
        bool nul = false;
        for (uint32_t i = 0; e.name[i] || i + (e.dir ? 1 : 0) < nl; i++) if (!e.name[i]) { nul = true; break; }
        if (nul || !name_ok(e.name)) { skipped++; continue; }
        if (lo > n || n - lo < 30 || r32(z + lo) != 0x04034b50u) { skipped++; continue; }
        uint32_t skip = 30 + r16(z + lo + 26) + r16(z + lo + 28);
        if (n - lo < skip || n - lo - skip < csize || (method == 0 && csize != usize)) { skipped++; continue; }
        e.method = method; e.csize = csize; e.usize = usize; e.data = lo + skip;
        fn(e);
    }
    return skipped;
}

}  // namespace ZipDir
