// driver_set: see driver_set.h.
#include "driver_set.h"

#ifdef DRIVERSET_HOST_TEST
extern "C" {
extern const uint8_t* g_driverset_test_base;
extern uint32_t g_driverset_test_len;
}
#else
extern "C" {
extern const uint8_t _binary_drvset_tar_start[] __attribute__((weak));
extern const uint8_t _binary_drvset_tar_end[] __attribute__((weak));
}
#endif

namespace {

const int MAX_ENTRIES = 64;

bool tar_span(const uint8_t** base, uint32_t* total)
{
#ifdef DRIVERSET_HOST_TEST
    if (!g_driverset_test_base || !g_driverset_test_len) return false;
    *base = g_driverset_test_base;
    *total = g_driverset_test_len;
    return true;
#else
    if (!_binary_drvset_tar_start || !_binary_drvset_tar_end) return false;
    if (_binary_drvset_tar_end <= _binary_drvset_tar_start) return false;
    uint64_t n = (uint64_t)(_binary_drvset_tar_end - _binary_drvset_tar_start);
    if (n == 0 || n > 0xFFFFFFFFull) return false;
    *base = _binary_drvset_tar_start;
    *total = (uint32_t)n;
    return true;
#endif
}

bool is_name_char(uint8_t c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-' || c == '~';
}

// dotted 8.3 (KLDE1K.ELF) to the 11 byte padded form KAsset uses.
bool name83_to_padded(const char* src, char out[11])
{
    if (!src || !*src) return false;
    for (int i = 0; i < 11; i++) out[i] = ' ';
    int n = 0, blen = 0, elen = 0, dots = 0;
    for (const char* p = src; *p; p++, n++) {
        if (n > 11) return false;
        uint8_t c = (uint8_t)*p;
        if (c == '.') {
            if (++dots > 1 || n == 0) return false;
            blen = n;
            continue;
        }
        if (c == '/') return false;
        if (c >= 'a' && c <= 'z') c = (uint8_t)(c - 32);
        if (!is_name_char(c)) return false;
        if (!dots) {
            if (n >= 8) return false;
            out[n] = (char)c;
        } else {
            if (n - blen - 1 >= 3) return false;
            out[8 + (n - blen - 1)] = (char)c;
            elen = n - blen;
        }
    }
    if (dots && elen == 0) return false;
    if (!dots) {
        if (n < 1 || n > 8) return false;
        return true;
    }
    return blen >= 1 && blen <= 8 && elen >= 1 && elen <= 3;
}

// padded 11 byte or dotted form for Find.
bool find_to_padded(const char* src, char out[11])
{
    if (!src) return false;
    int n = 0;
    while (src[n] && n < 13) n++;
    if (n == 0 || n > 12) return false;
    bool has_dot = false;
    for (int i = 0; i < n; i++) if (src[i] == '.') has_dot = true;
    if (!has_dot && n == 11) {
        for (int i = 0; i < 11; i++) {
            uint8_t c = (uint8_t)src[i];
            if (c != ' ' && !is_name_char(c)) return false;
            out[i] = (char)c;
        }
        return true;
    }
    return name83_to_padded(src, out);
}

bool parse_octal(const uint8_t* p, int n, uint64_t* out)
{
    int i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0)) i++;
    uint64_t v = 0;
    int digits = 0;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) {
        if (v > (0xFFFFFFFFFFFFFFFFull - 7) / 8) return false;
        v = v * 8 + (uint64_t)(p[i] - '0');
        digits++;
    }
    for (; i < n; i++) if (p[i] != ' ' && p[i] != 0) return false;
    if (!digits) return false;
    *out = v;
    return true;
}

bool all_zero(const uint8_t* p, int n)
{
    for (int i = 0; i < n; i++) if (p[i]) return false;
    return true;
}

bool header_valid(const uint8_t* h, uint32_t total, uint64_t off,
                  uint32_t* size_out, char name83[11])
{
    if ((uint64_t)off + 512 > total) return false;
    uint64_t stored = 0;
    if (!parse_octal(h + 148, 8, &stored)) return false;
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) {
        if (i >= 148 && i < 156) sum += 32;
        else sum += h[i];
    }
    if ((uint64_t)sum != stored) return false;
    if (h[257] != 'u' || h[258] != 's' || h[259] != 't' ||
        h[260] != 'a' || h[261] != 'r')
        return false;
    if (h[156] != 0 && h[156] != '0') return false;
    uint64_t size = 0;
    if (!parse_octal(h + 124, 12, &size)) return false;
    if (size > 0xFFFFFFFFull) return false;
    uint64_t data_off = (uint64_t)off + 512;
    uint64_t padded = (size + 511ull) & ~511ull;
    if (padded < size) return false;
    if (data_off + padded > total) return false;
    char nm[13];
    int n = 0;
    for (; n < 100 && h[n]; n++) {
        if (h[n] == '/') return false;
        nm[n] = (char)h[n];
    }
    if (n == 0 || (n >= 100 && h[99])) return false;
    if (n > 12) return false;
    nm[n] = 0;
    if (!name83_to_padded(nm, name83)) return false;
    *size_out = (uint32_t)size;
    return true;
}

// walk the tar and check every header; calls fn per member when non-null.
template <typename Fn>
int walk_tar(const uint8_t* base, uint32_t total, Fn fn)
{
    int count = 0;
    uint64_t off = 0;
    char names[MAX_ENTRIES][11];
    while (off < total) {
        if ((uint64_t)off + 512 > total) return -1;
        const uint8_t* h = base + off;
        if (all_zero(h, 512)) {
            /* end blocks; the rest must be zero padding */
            return count;
        }
        uint32_t size = 0;
        char name83[11];
        if (!header_valid(h, total, off, &size, name83)) return -1;
        if (count >= MAX_ENTRIES) return -1;
        for (int i = 0; i < count; i++) {
            bool same = true;
            for (int k = 0; k < 11; k++) if (names[i][k] != name83[k]) { same = false; break; }
            if (same) return -1;
        }
        for (int k = 0; k < 11; k++) names[count][k] = name83[k];
        const uint8_t* data = base + off + 512;
        if (!fn(count, name83, data, size)) return -1;
        count++;
        uint64_t padded = ((uint64_t)size + 511ull) & ~511ull;
        off += 512 + padded;
        if (off > total) return -1;
    }
    return count;
}

}  // namespace

namespace DriverSet {

int Count()
{
    const uint8_t* base = nullptr;
    uint32_t total = 0;
    if (!tar_span(&base, &total)) return 0;
    int n = walk_tar(base, total, [](int, char[11], const uint8_t*, uint32_t) -> bool { return true; });
    return n < 0 ? 0 : n;
}

bool At(int i, char name83[12], const uint8_t** data, uint32_t* len)
{
    if (i < 0 || !name83) return false;
    const uint8_t* base = nullptr;
    uint32_t total = 0;
    if (!tar_span(&base, &total)) return false;
    struct Want { int idx; char* name; const uint8_t** data; uint32_t* len; bool found; } w = { i, name83, data, len, false };
    int n = walk_tar(base, total, [&](int idx, char nm[11], const uint8_t* d, uint32_t sz) -> bool {
        if (idx == w.idx) {
            for (int k = 0; k < 11; k++) w.name[k] = nm[k];
            w.name[11] = 0;
            if (w.data) *w.data = d;
            if (w.len) *w.len = sz;
            w.found = true;
        }
        return true;
    });
    return n >= 0 && w.found;
}

const uint8_t* Find(const char* name, uint32_t* len)
{
    if (len) *len = 0;
    char want[11];
    if (!find_to_padded(name, want)) return nullptr;
    const uint8_t* base = nullptr;
    uint32_t total = 0;
    if (!tar_span(&base, &total)) return nullptr;
    const uint8_t* found = nullptr;
    uint32_t found_len = 0;
    int n = walk_tar(base, total, [&](int, char nm[11], const uint8_t* d, uint32_t sz) -> bool {
        bool same = true;
        for (int k = 0; k < 11; k++) if (nm[k] != want[k]) { same = false; break; }
        if (same) {
            found = d;
            found_len = sz;
        }
        return true;
    });
    if (n < 0 || !found) return nullptr;
    if (len) *len = found_len;
    return found;
}

}  // namespace DriverSet

// end of file.
