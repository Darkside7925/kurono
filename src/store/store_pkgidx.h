// store_pkgidx.h: streaming reader for package indexes, to learn download and installed sizes.
//   Alpine APKINDEX ("P:name", "S:download bytes", "I:installed bytes", records split by a blank line)
//   Debian Packages ("Package: name", "Size: bytes", "Installed-Size: KiB", records split by a blank line)
// push style, one line at a time, no allocation; calls back once per record that has a name.
#pragma once
#include "store_env.h"

namespace StoreP {

struct PkgIdxReader {
    typedef void (*RecFn)(void* ctx, const char* pkg, uint64_t dl_bytes, uint64_t inst_bytes);
    RecFn fn; void* ctx; bool debian;
    char line[200]; uint32_t ll; bool cut;
    char pkg[80]; uint64_t dl, inst; bool have;
    uint64_t records;

    void Reset(bool deb, RecFn f, void* c) { debian = deb; fn = f; ctx = c; ll = 0; cut = false; pkg[0] = 0; dl = inst = 0; have = false; records = 0; }
    static uint64_t num(const char* s) { uint64_t v = 0; while (*s == ' ') s++; while (*s >= '0' && *s <= '9') { v = v * 10 + (uint64_t)(*s - '0'); s++; if (v > (1ull << 50)) break; } return v; }
    void end_record() {
        if (have && pkg[0] && fn) { fn(ctx, pkg, dl, inst); records++; }
        pkg[0] = 0; dl = inst = 0; have = false;
    }
    void on_line() {
        line[ll] = 0;
        if (ll == 0) { end_record(); return; }
        if (debian) {
            if (sstarts(line, "Package:")) { const char* v = line + 8; while (*v == ' ') v++; scpy(pkg, v, sizeof(pkg)); have = true; }
            else if (sstarts(line, "Size:")) dl = num(line + 5);
            else if (sstarts(line, "Installed-Size:")) inst = num(line + 15) * 1024u;
        } else {
            if (line[1] == ':') {
                if (line[0] == 'P') { scpy(pkg, line + 2, sizeof(pkg)); have = true; }
                else if (line[0] == 'S') dl = num(line + 2);
                else if (line[0] == 'I') inst = num(line + 2);
            }
        }
    }
    void Feed(const uint8_t* d, uint32_t n) {
        for (uint32_t i = 0; i < n; i++) {
            char c = (char)d[i];
            if (c == '\n') { if (!cut || true) on_line(); ll = 0; cut = false; }
            else if (c == '\r') {}
            else if (ll < sizeof(line) - 1) line[ll++] = c;
            else cut = true;
        }
    }
    void Finish() { if (ll) { on_line(); ll = 0; } end_record(); }
};

}  // namespace StoreP
