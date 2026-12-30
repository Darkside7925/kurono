// update_set: the pure part of system updates (docs/developers/system-update.md):
// the manifest, the on-disk names of a set and the rules. no kernel calls, so the
// host test compiles it as it is.
#pragma once
#include <stdint.h>

namespace UpdSet {

static const int MAX_FILES = 64;
static const uint32_t MAX_FILE_BYTES = 160u << 20;

struct File { char name83[12]; char name[13]; uint32_t size; uint8_t sha[32]; };
struct Manifest { uint32_t serial; char version[32]; int count; File f[MAX_FILES]; };

inline bool eq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

// "GIT.ELF" -> "GIT     ELF". upper case, digits and '-' '_' only.
inline bool To83(const char* n, int len, char out[12]) {
    for (int i = 0; i < 11; i++) out[i] = ' ';
    out[11] = 0;
    int i = 0, o = 0;
    auto ok = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; };
    while (i < len && n[i] != '.') { if (o >= 8 || !ok(n[i])) return false; out[o++] = n[i++]; }
    if (!o || i >= len) return false;
    i++;
    o = 8;
    while (i < len) { if (o >= 11 || !ok(n[i])) return false; out[o++] = n[i++]; }
    return o > 8;
}

inline bool ext83_is(const char n83[11], const char* e) { return n83[8] == e[0] && n83[9] == e[1] && n83[10] == e[2]; }

// the extensions a set may carry. never KFS, CFG, TXT, IMG or EFI.
inline bool PackExt(const char n83[11]) {
    return ext83_is(n83, "ELF") || ext83_is(n83, "SO ") || ext83_is(n83, "TAR") ||
           ext83_is(n83, "DAT") || ext83_is(n83, "BIN") || ext83_is(n83, "BGR");
}

// the name of a pack file in set 1 or 2: "GIT     ELF" -> "GIT     EL1".
inline bool AltName(const char n83[11], int set, char out[12]) {
    if ((set != 1 && set != 2) || !PackExt(n83)) return false;
    for (int i = 0; i < 11; i++) out[i] = n83[i];
    out[10] = (char)('0' + set);
    out[11] = 0;
    return true;
}

// where a file of the new set waits until all of it is verified: "GIT     EL3".
inline bool StageName(const char n83[11], char out[12]) {
    if (!PackExt(n83)) return false;
    for (int i = 0; i < 11; i++) out[i] = n83[i];
    out[10] = '3';
    out[11] = 0;
    return true;
}
static const int STAGE_SET = 3;

// is this the name of a set 1 / set 2 pack file (what `set` owns on disk)?
inline bool IsSetName(const char n83[11], int set) {
    if (n83[10] != '0' + set) return false;
    static const char* const e[] = { "ELF", "SO ", "TAR", "DAT", "BIN", "BGR" };
    for (const char* x : e) if (n83[8] == x[0] && n83[9] == x[1]) return true;
    return false;
}

inline int SetOfSlot(const char* slot) {
    if (!slot) return 0;
    if (eq(slot, "KSLOTA.EFI")) return 1;
    if (eq(slot, "KSLOTB.EFI")) return 2;
    return 0;
}
// the slot an update goes into: the one that is not the default.
inline const char* TargetSlot(const char* current) { return eq(current, "KSLOTA.EFI") ? "KSLOTB.EFI" : "KSLOTA.EFI"; }

// nullptr = this serial may be staged. running = serial of the running set
// (0 as installed), highest = the highest ever staged.
inline const char* Refuse(uint32_t serial, uint32_t running, uint32_t highest) {
    if (serial == running && running) return "already up to date";
    if (serial <= running) return "refused: that version is not newer than the running one";
    if (serial < highest) return "refused: that version is older than one already accepted";
    return nullptr;
}

inline bool hexval(char c, uint8_t* v) {
    if (c >= '0' && c <= '9') *v = (uint8_t)(c - '0');
    else if (c >= 'a' && c <= 'f') *v = (uint8_t)(c - 'a' + 10);
    else return false;
    return true;
}

// strict: unknown keys, bad names, duplicates or a missing KURONO.EFI fail the
// whole manifest. `err` is a static string.
inline bool Parse(const char* t, uint32_t n, Manifest* m, const char** err) {
    m->serial = 0; m->count = 0; m->version[0] = 0;
    uint32_t p = 0; int line = 0; bool efi = false;
    while (p < n) {
        uint32_t s = p;
        while (p < n && t[p] != '\n') p++;
        uint32_t e = p; if (p < n) p++;
        if (e > s && t[e - 1] == '\r') e--;
        if (e == s) continue;
        const char* w[4]; int wl[4]; int nw = 0;
        for (uint32_t q = s; q < e; ) {
            while (q < e && t[q] == ' ') q++;
            if (q >= e) break;
            if (nw == 4) { *err = "too many words on a line"; return false; }
            w[nw] = t + q;
            uint32_t a = q;
            while (q < e && t[q] != ' ') q++;
            wl[nw++] = (int)(q - a);
        }
        auto is = [&](int i, const char* k) { int j = 0; while (j < wl[i] && k[j] && w[i][j] == k[j]) j++; return j == wl[i] && !k[j]; };
        auto num = [&](int i, uint32_t* v) {
            uint64_t x = 0;
            for (int j = 0; j < wl[i]; j++) { if (w[i][j] < '0' || w[i][j] > '9') return false; x = x * 10 + (uint64_t)(w[i][j] - '0'); if (x > 0xFFFFFFFFull) return false; }
            *v = (uint32_t)x; return wl[i] > 0;
        };
        if (!nw) continue;
        if (line++ == 0) { if (nw != 2 || !is(0, "KUPDATE") || !is(1, "1")) { *err = "not an update list"; return false; } continue; }
        if (is(0, "serial") && nw == 2 && !m->serial) { if (!num(1, &m->serial) || !m->serial) { *err = "bad serial"; return false; } continue; }
        if (is(0, "version") && nw == 2) {
            int l = wl[1] < 31 ? wl[1] : 31;
            for (int j = 0; j < l; j++) m->version[j] = w[1][j];
            m->version[l] = 0; continue;
        }
        if (!is(0, "file") || nw != 4) { *err = "unknown line in the update list"; return false; }
        if (m->count >= MAX_FILES) { *err = "too many files"; return false; }
        File& f = m->f[m->count];
        if (wl[1] > 12 || !To83(w[1], wl[1], f.name83)) { *err = "bad file name"; return false; }
        for (int j = 0; j < wl[1]; j++) f.name[j] = w[1][j];
        f.name[wl[1]] = 0;
        bool is_efi = eq(f.name, "KURONO.EFI");
        if (!is_efi && !PackExt(f.name83)) { *err = "a file an update may not carry"; return false; }
        for (int k = 0; k < m->count; k++) if (eq(m->f[k].name83, f.name83)) { *err = "a file listed twice"; return false; }
        if (!num(2, &f.size) || !f.size || f.size > MAX_FILE_BYTES) { *err = "bad file size"; return false; }
        if (wl[3] != 64) { *err = "bad hash"; return false; }
        for (int j = 0; j < 32; j++) {
            uint8_t hi, lo;
            if (!hexval(w[3][2 * j], &hi) || !hexval(w[3][2 * j + 1], &lo)) { *err = "bad hash"; return false; }
            f.sha[j] = (uint8_t)(hi << 4 | lo);
        }
        if (is_efi) efi = true;
        m->count++;
    }
    if (!m->serial) { *err = "no serial"; return false; }
    if (!efi) { *err = "no KURONO.EFI in the set"; return false; }
    return true;
}

}  // namespace UpdSet

// end of file.
