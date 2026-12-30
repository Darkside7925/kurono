#pragma once
//  utf-8 and emoji sequence rules shared by the text engine, the terminals and their tests.
//  header only and no kernel services, so vt.cpp keeps building in its host harness.
#include "../kernel/types.h"
#include "emoji_ranges.h"

namespace EmojiSeq {

static const int MAX_CPS = 12;   // the longest rgi sequence is 10

inline bool in_table(const uint32_t (*t)[2], int n, uint32_t cp) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (cp < t[m][0]) hi = m - 1;
        else if (cp > t[m][1]) lo = m + 1;
        else return true;
    }
    return false;
}
inline bool IsEmoji(uint32_t cp) {
    return cp >= 0xA9 && in_table(EMOJI_ANY, (int)(sizeof(EMOJI_ANY) / sizeof(EMOJI_ANY[0])), cp);
}
inline bool IsPresentation(uint32_t cp) {
    return cp >= 0x231A && in_table(EMOJI_PRES, (int)(sizeof(EMOJI_PRES) / sizeof(EMOJI_PRES[0])), cp);
}
inline bool IsKeycapBase(uint32_t cp) { return cp == '#' || cp == '*' || (cp >= '0' && cp <= '9'); }
inline bool IsRegional(uint32_t cp) { return cp >= 0x1F1E6 && cp <= 0x1F1FF; }
inline bool IsSkinTone(uint32_t cp) { return cp >= 0x1F3FB && cp <= 0x1F3FF; }
inline bool IsTag(uint32_t cp) { return cp >= 0xE0020 && cp <= 0xE007F; }
// characters that take no room and draw nothing when they stand alone
inline bool IsIgnorable(uint32_t cp) {
    return (cp >= 0x200B && cp <= 0x200F) || (cp >= 0x2060 && cp <= 0x2064) || (cp >= 0xFE00 && cp <= 0xFE0F) ||
           IsTag(cp);
}

// bytes of the code point at s (0 at the end of the string); bad input gives u+fffd and 1 byte
inline int Decode(const char* s, uint32_t* cp) {
    const unsigned char* p = (const unsigned char*)s;
    unsigned char c = p[0];
    if (c < 0x80) { *cp = c; return c ? 1 : 0; }
    int n = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
    if (!n) { *cp = 0xFFFD; return 1; }
    uint32_t v = c & (0x7Fu >> n);
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        v = (v << 6) | (p[i] & 0x3F);
    }
    if (v < (n == 2 ? 0x80u : n == 3 ? 0x800u : 0x10000u) || v > 0x10FFFF) { *cp = 0xFFFD; return 1; }
    *cp = v;
    return n;
}

inline int Encode(uint32_t cp, char* o) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 63));
    o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

// one user-perceived character starting at s: its length in bytes, and its code points (at most
// MAX_CPS kept). anything that is not an emoji sequence is exactly one code point.
inline int Cluster(const char* s, uint32_t* cps, int* ncps) {
    uint32_t c = 0;
    int len = Decode(s, &c), n = 0;
    *ncps = 0;
    if (!len) return 0;
    cps[n++] = c;
    if (IsKeycapBase(c)) {
        uint32_t a = 0, b = 0;
        int la = Decode(s + len, &a), lb = 0;
        if (a == 0x20E3) { cps[n++] = a; len += la; }
        else if (a == 0xFE0F && (lb = Decode(s + len + la, &b)) && b == 0x20E3) { cps[n++] = a; cps[n++] = b; len += la + lb; }
    } else if (IsRegional(c)) {
        uint32_t a = 0;
        int la = Decode(s + len, &a);
        if (la && IsRegional(a)) { cps[n++] = a; len += la; }
    } else if (IsEmoji(c)) {
        while (n < MAX_CPS) {
            uint32_t a = 0;
            int la = Decode(s + len, &a);
            if (!la) break;
            if (a == 0xFE0F || a == 0xFE0E || a == 0x20E3 || IsSkinTone(a) || IsTag(a)) { cps[n++] = a; len += la; continue; }
            if (a == 0x200D && n + 1 < MAX_CPS) {
                uint32_t b = 0;
                int lb = Decode(s + len + la, &b);
                if (lb && IsEmoji(b)) { cps[n++] = a; cps[n++] = b; len += la + lb; continue; }
            }
            break;
        }
    }
    *ncps = n;
    return len;
}

// terminal columns of an emoji cluster: 2, or 0 when the cluster is ordinary text whose width
// the caller decides
inline int Columns(const uint32_t* cps, int n) {
    if (n <= 0) return 0;
    if (n > 1 && cps[1] == 0xFE0E) return 0;
    if (IsPresentation(cps[0])) return 2;
    if (n == 1) return 0;
    if (IsKeycapBase(cps[0])) return cps[n - 1] == 0x20E3 ? 2 : 0;
    return IsEmoji(cps[0]) ? 2 : 0;
}

}  // namespace EmojiSeq
