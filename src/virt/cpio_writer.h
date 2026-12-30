#pragma once
//  newc cpio writer shared by the guest initramfs builders
#include <stdint.h>
#include "../kernel/types.h"

namespace CpioNewc {
    struct Cpio { uint8_t* b; uint32_t cap, len; uint32_t ino; bool err; };
    inline uint32_t name_len(const char* s) { uint32_t n = 0; while (s && s[n]) n++; return n; }
    inline void cp_hex(Cpio* c, uint32_t v) { static const char hx[] = "0123456789ABCDEF"; for (int i = 7; i >= 0; i--) { if (c->len < c->cap) c->b[c->len] = (uint8_t)hx[(v >> (i * 4)) & 15]; c->len++; } }
    inline void cp_pad(Cpio* c) { while (c->len & 3) { if (c->len < c->cap) c->b[c->len] = 0; c->len++; } }
    inline void cp_ent(Cpio* c, const char* name, uint32_t mode, const void* data, uint32_t size, uint32_t rmaj = 0, uint32_t rmin = 0) {
        uint32_t nl = name_len(name) + 1;
        if (c->len + 110 + nl + 4 + size + 4 > c->cap) { c->err = true; return; }
        const char* m = "070701"; for (int i = 0; i < 6; i++) c->b[c->len++] = (uint8_t)m[i];
        cp_hex(c, ++c->ino); cp_hex(c, mode); cp_hex(c, 0); cp_hex(c, 0);
        cp_hex(c, (mode & 0xF000) == 0x4000 ? 2 : 1); cp_hex(c, 0); cp_hex(c, size);
        cp_hex(c, 0); cp_hex(c, 0); cp_hex(c, rmaj); cp_hex(c, rmin); cp_hex(c, nl); cp_hex(c, 0);
        memcpy(c->b + c->len, name, nl); c->len += nl; cp_pad(c);
        if (size) { memcpy(c->b + c->len, data, size); c->len += size; cp_pad(c); }
    }
    inline void cp_dir(Cpio* c, const char* n) { cp_ent(c, n, 0040755, nullptr, 0); }
    inline void cp_file(Cpio* c, const char* n, const void* d, uint32_t sz, uint32_t mode = 0100755) { cp_ent(c, n, mode, d, sz); }
}
