// key_layouts: see key_layouts.h.
#include "key_layouts.h"
#include "ui_config.h"
#include "../drivers/keyboard.h"
#include "../kernel/pmm.h"

extern "C" {
extern const uint8_t _binary_keymaps_bin_start[] __attribute__((weak));
extern const uint8_t _binary_keymaps_bin_end[] __attribute__((weak));
}

namespace {

// the main key block, in the order the tables below use.
const int kKeys[47] = {
    KEY_GRAVE, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0, KEY_MINUS, KEY_EQUAL,
    KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P, KEY_LBRACKET, KEY_RBRACKET, KEY_BACKSLASH,
    KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L, KEY_SEMICOLON, KEY_QUOTE,
    KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M, KEY_COMMA, KEY_PERIOD, KEY_SLASH,
};

// \x01 = this key has no ascii character on the layout at that level.
struct Table { const char* base; const char* shift; const char* altgr; };

const Table kTables[] = {
#include "key_layouts_tables.inc"
};
static_assert(sizeof(kTables) / sizeof(kTables[0]) == KeyLayouts::kLayoutCount, "one table per layout");

int      g_cur = 0;
uint32_t g_ver = 0xFFFFFFFFu;

bool same(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

}  // namespace

namespace KeyLayouts {

int Current() {
    // ui.conf lookups are linear: re-read only when ui.conf changed (every Set
    // and Reload bumps the version). no timer here: this runs in the key path
    // from early boot on.
    uint32_t v = UIConfig::Version();
    if (v != g_ver) {
        g_ver = v;
        const char* id = UIConfig::Str("kbd.layout", "us");
        int found = 0;
        for (int i = 0; i < kLayoutCount; i++) if (same(kLayouts[i].id, id)) { found = i; break; }
        g_cur = found;
    }
    return g_cur;
}

int MapChar(int key, bool shift, bool caps, bool altgr) {
    int li = Current();
    if (li <= 0 || li >= kLayoutCount) return -1;
    const Table& t = kTables[li];
    int idx = -1;
    for (int i = 0; i < 47; i++) if (kKeys[i] == key) { idx = i; break; }
    if (idx < 0) return -1;
    const char* row = altgr ? t.altgr : (shift ? t.shift : t.base);
    if (!row) return altgr ? 0 : -1;
    char c = row[idx];
    if (c == '\x01') return 0;
    if (!altgr && caps) {
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        else if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    }
    return (unsigned char)c;
}

const uint8_t* WaylandKeymap(uint32_t* len) {
    int li = Current();
    if (li <= 0 || !_binary_keymaps_bin_start || !_binary_keymaps_bin_end) return nullptr;
    static const uint8_t* cache[kLayoutCount];
    static uint32_t cache_len[kLayoutCount];
    if (cache[li]) { *len = cache_len[li]; return cache[li]; }
    const uint8_t* b = _binary_keymaps_bin_start;
    uint32_t total = (uint32_t)(_binary_keymaps_bin_end - _binary_keymaps_bin_start);
    auto rd = [&](uint32_t o) -> uint32_t {
        return (uint32_t)b[o] | ((uint32_t)b[o + 1] << 8) | ((uint32_t)b[o + 2] << 16) | ((uint32_t)b[o + 3] << 24);
    };
    // KMP2: each keymap is four parts joined, see tools/keymaps/gen_keymaps.py
    if (total < 8 || rd(0) != 0x32504D4Bu) return nullptr;
    uint32_t n = rd(4);
    for (uint32_t i = 0; i < n && 8 + (i + 1) * 40 <= total; i++) {
        uint32_t e = 8 + i * 40;
        char name[9];
        for (int k = 0; k < 8; k++) name[k] = (char)b[e + k];
        name[8] = 0;
        if (!same(name, kLayouts[li].id)) continue;
        uint32_t l = 0;
        for (int q = 0; q < 4; q++) {
            uint32_t off = rd(e + 8 + q * 4), pl = rd(e + 24 + q * 4);
            if (off > total || pl > total - off || pl > 0x100000) return nullptr;
            l += pl;
        }
        if (l < 2) return nullptr;
        // clients mmap from the base of a memfd: the copy has to start on a page.
        uint8_t* p = (uint8_t*)PMM::AllocBytes(l);
        if (!p) return nullptr;
        uint32_t at = 0;
        for (int q = 0; q < 4; q++) {
            uint32_t off = rd(e + 8 + q * 4), pl = rd(e + 24 + q * 4);
            for (uint32_t k = 0; k < pl; k++) p[at++] = b[off + k];
        }
        cache[li] = p; cache_len[li] = l;
        *len = l;
        return p;
    }
    return nullptr;
}

}  // namespace KeyLayouts

// end of file.
