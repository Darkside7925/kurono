// store_env.h: the tiny environment the Store catalog's pure code needs (allocation + string helpers),
// so the parsers and the catalog reader build both in the kernel and in a host test (g++ -DSTORE_HOST).
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef STORE_HOST
#include <stdlib.h>
#include <string.h>
#define ST_ALLOC(n) malloc(n)
#define ST_FREE(p) free(p)
#else
#include "../kernel/heap.h"
#define ST_ALLOC(n) KernelHeap::Alloc(n)
#define ST_FREE(p) KernelHeap::Free(p)
#endif

namespace StoreP {

static inline uint32_t slen(const char* s) { uint32_t n = 0; if (s) while (s[n]) n++; return n; }
static inline bool seq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static inline bool sstarts(const char* s, const char* p) {
    if (!s || !p) return false;
    while (*p) { if (*s != *p) return false; s++; p++; }
    return true;
}
static inline char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static inline bool is_alnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (unsigned char)c >= 0x80;
}
// copy at most max-1 bytes (never cutting a utf-8 sequence), always terminates. returns the length written.
static inline uint32_t scpy(char* d, const char* s, uint32_t max) {
    if (!d || !max) return 0;
    uint32_t n = 0;
    while (s && s[n] && n + 1 < max) { d[n] = s[n]; n++; }
    if (s && s[n]) {                      // cut: back up over a partial utf-8 sequence
        uint32_t k = n;
        while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
        n = k;
    }
    d[n] = 0;
    return n;
}
static inline void mcopy(void* d, const void* s, uint32_t n) {
    uint8_t* dd = (uint8_t*)d; const uint8_t* ss = (const uint8_t*)s;
    for (uint32_t i = 0; i < n; i++) dd[i] = ss[i];
}
static inline void mzero(void* d, uint32_t n) { uint8_t* dd = (uint8_t*)d; for (uint32_t i = 0; i < n; i++) dd[i] = 0; }

// utf-8 encode one code point (<= 0x10FFFF); returns bytes written (0 for an invalid one)
static inline int utf8_put(uint32_t cp, char* o) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63)); return 3; }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 63)); o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

// decode one xml/html entity body (the text between & and ;) into out. returns bytes written, 0 if unknown.
static inline int entity_decode(const char* e, uint32_t n, char* out) {
    if (n == 0) return 0;
    if (e[0] == '#') {
        uint32_t cp = 0; uint32_t i = 1;
        if (i < n && (e[i] == 'x' || e[i] == 'X')) {
            i++;
            if (i >= n) return 0;
            for (; i < n; i++) {
                char c = e[i]; uint32_t d;
                if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
                else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
                else return 0;
                cp = cp * 16 + d; if (cp > 0x10FFFF) return 0;
            }
        } else {
            if (i >= n) return 0;
            for (; i < n; i++) {
                if (e[i] < '0' || e[i] > '9') return 0;
                cp = cp * 10 + (uint32_t)(e[i] - '0'); if (cp > 0x10FFFF) return 0;
            }
        }
        return utf8_put(cp, out);
    }
    struct Ent { const char* n; const char* v; };
    static const Ent tab[] = { {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"}, {"nbsp", " "},
                               {"ndash", "\xE2\x80\x93"}, {"mdash", "\xE2\x80\x94"}, {"hellip", "\xE2\x80\xA6"},
                               {"copy", "\xC2\xA9"}, {"rsquo", "\xE2\x80\x99"}, {"lsquo", "\xE2\x80\x98"},
                               {"ldquo", "\xE2\x80\x9C"}, {"rdquo", "\xE2\x80\x9D"} };
    for (unsigned t = 0; t < sizeof(tab) / sizeof(tab[0]); t++) {
        const char* a = tab[t].n; uint32_t k = 0;
        while (a[k] && k < n && a[k] == e[k]) k++;
        if (!a[k] && k == n) { int l = (int)slen(tab[t].v); for (int j = 0; j < l; j++) out[j] = tab[t].v[j]; return l; }
    }
    return 0;
}

}  // namespace StoreP
