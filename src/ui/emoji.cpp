//  see emoji.h. everything read from the packs is bounds checked: they are files on a disk
//  and this runs in the kernel.
#include "emoji.h"
#include "emoji_seq.h"
#include "../kernel/heap.h"
#include "../drivers/serial.h"

extern "C" int tt_init_face(int face, const unsigned char* data, int size);
extern "C" int tt_has_glyph(int face, unsigned int codepoint);

namespace {

struct Head {
    char magic[4];
    uint32_t version, count, px, ent_off, pool_off, pool_n, name_off, name_len, data_off, file_len, max_blob;
};
struct Ent {
    uint32_t data_off;
    uint8_t  len, flags, group, pad;
    uint32_t pool;
    uint16_t order, data_len;
    uint32_t name;
};
static_assert(sizeof(Head) == 48 && sizeof(Ent) == 20, "emoji pack layout");

const int PX = 64, RAW = PX * PX * 4;
const uint32_t MAX_ENTRIES = 12000;

Emoji::ReadFn g_read = nullptr;
Emoji::KickFn g_kick = nullptr;
Emoji::ClockFn g_clock = nullptr;
bool g_enabled = true;
// 0 not loaded, 1 loaded, -1 missing. written by the worker, published with release
int  g_state = 0;
Head g_h;
Ent* g_ent = nullptr;
uint32_t* g_pool = nullptr;
char* g_names = nullptr;
// a pack that did not read is tried again much later: text can be drawn before the KURONO
// partition is open. one log line either way.
const uint32_t RETRY_EVERY = 4096;
uint32_t g_wait = 0, g_fwait = 0;
bool g_said = false, g_fsaid = false;
int g_want_index = 0, g_want_names = 0, g_want_fidx = 0;
uint32_t g_gen = 0, g_outstanding = 0, g_last_born = 0;
volatile int g_busy = 0;          // the picture cache: a second drawing thread goes without

struct Lock {
    bool got;
    Lock() : got(__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE) == 0) {}
    ~Lock() { if (got) __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE); }
};

inline int load_a(const int& v) { return __atomic_load_n(&v, __ATOMIC_ACQUIRE); }
inline void store_r(int& v, int x) { __atomic_store_n(&v, x, __ATOMIC_RELEASE); }
uint32_t now_ms() { return g_clock ? g_clock() : 0; }
void kick() { if (g_kick) g_kick(); }
void bump() { __atomic_add_fetch(&g_gen, 1, __ATOMIC_ACQ_REL); }

void* alloc_read(int pak, uint64_t off, uint32_t len) {
    void* p = KernelHeap::Alloc(len ? len : 1);
    if (p && len && !g_read(pak, off, p, len)) { KernelHeap::Free(p); p = nullptr; }
    return p;
}

bool load_index() {
    Head h;
    if (!g_read || !g_read(Emoji::PAK_EMOJI, 0, &h, sizeof(h))) return false;
    if (h.magic[0] != 'K' || h.magic[1] != 'E' || h.magic[2] != 'M' || h.magic[3] != 'J' || h.version != 1 ||
        h.px != (uint32_t)PX || !h.count || h.count > MAX_ENTRIES) return false;
    if (h.ent_off < sizeof(Head) || h.data_off > h.file_len || h.pool_n > h.count * EmojiSeq::MAX_CPS ||
        (uint64_t)h.ent_off + (uint64_t)h.count * sizeof(Ent) > h.data_off ||
        (uint64_t)h.pool_off + (uint64_t)h.pool_n * 4 > h.data_off ||
        !h.name_len || h.name_len > (1u << 20) || (uint64_t)h.name_off + h.name_len > h.data_off) return false;
    Ent* e = (Ent*)alloc_read(Emoji::PAK_EMOJI, h.ent_off, h.count * sizeof(Ent));
    uint32_t* pool = (uint32_t*)alloc_read(Emoji::PAK_EMOJI, h.pool_off, h.pool_n * 4);
    bool ok = e && pool;
    for (uint32_t i = 0; ok && i < h.count; i++) {
        ok = e[i].len >= 1 && e[i].len <= EmojiSeq::MAX_CPS && (uint64_t)e[i].pool + e[i].len <= h.pool_n &&
             e[i].data_off >= h.data_off && (uint64_t)e[i].data_off + e[i].data_len <= h.file_len &&
             e[i].data_len && e[i].name < h.name_len;
    }
    if (!ok) { if (e) KernelHeap::Free(e); if (pool) KernelHeap::Free(pool); return false; }
    g_h = h; g_ent = e; g_pool = pool;
    return true;
}

// drawing side: true when loaded, else ask the worker. never reads.
bool ready() {
    if (!g_enabled) return false;
    const int st = load_a(g_state);
    if (st > 0) return true;
    if (st < 0 && __atomic_add_fetch(&g_wait, 1, __ATOMIC_RELAXED) < RETRY_EVERY) return false;
    if (!load_a(g_want_index)) {
        g_wait = 0;
        store_r(g_want_index, 1);
        kick();
    }
    return false;
}

// sequences are sorted by code points, shorter first on a tie
int find(const uint32_t* cps, int n) {
    int lo = 0, hi = (int)g_h.count - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        const uint32_t* s = g_pool + g_ent[m].pool;
        int ln = g_ent[m].len, c = 0;
        for (int i = 0; i < n && i < ln && !c; i++) if (cps[i] != s[i]) c = cps[i] < s[i] ? -1 : 1;
        if (!c) c = n - ln;
        if (c < 0) hi = m - 1;
        else if (c > 0) lo = m + 1;
        else return m;
    }
    return -1;
}

// lz4 block: exactly RAW bytes out, every read and copy checked
bool unlz4(const uint8_t* s, uint32_t sn, uint8_t* d, uint32_t dn) {
    uint32_t i = 0, o = 0;
    while (i < sn) {
        uint32_t tok = s[i++];
        uint32_t lit = tok >> 4;
        if (lit == 15) { uint8_t b; do { if (i >= sn) return false; b = s[i++]; lit += b; } while (b == 255); }
        if (lit > sn - i || lit > dn - o) return false;
        for (uint32_t k = 0; k < lit; k++) d[o++] = s[i++];
        if (i >= sn) break;
        if (sn - i < 2) return false;
        uint32_t off = s[i] | ((uint32_t)s[i + 1] << 8);
        i += 2;
        if (!off || off > o) return false;
        uint32_t len = (tok & 15) + 4;
        if ((tok & 15) == 15) { uint8_t b; do { if (i >= sn) return false; b = s[i++]; len += b; } while (b == 255); }
        if (len > dn - o) return false;
        for (uint32_t k = 0; k < len; k++, o++) d[o] = d[o - off];
    }
    return o == dn;
}

// area average going down, bilinear going up; premultiplied in and out
void scale(const uint8_t* src, uint32_t* dst, int size) {
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            uint32_t c[4] = { 0, 0, 0, 0 };
            if (size <= PX) {
                // in units of 1/size source pixels, so every weight is whole
                int y0 = y * PX, y1 = y0 + PX, x0 = x * PX, x1 = x0 + PX;
                uint32_t total = 0;
                for (int sy = y0 / size; sy * size < y1 && sy < PX; sy++) {
                    int wy = ((sy + 1) * size < y1 ? (sy + 1) * size : y1) - (sy * size > y0 ? sy * size : y0);
                    for (int sx = x0 / size; sx * size < x1 && sx < PX; sx++) {
                        int wx = ((sx + 1) * size < x1 ? (sx + 1) * size : x1) - (sx * size > x0 ? sx * size : x0);
                        const uint8_t* p = src + (sy * PX + sx) * 4;
                        uint32_t w = (uint32_t)(wx * wy);
                        for (int k = 0; k < 4; k++) c[k] += p[k] * w;
                        total += w;
                    }
                }
                for (int k = 0; k < 4; k++) c[k] = total ? (c[k] + total / 2) / total : 0;
            } else {
                int fx = x * (PX - 1) * 256 / (size - 1), fy = y * (PX - 1) * 256 / (size - 1);
                int sx = fx >> 8, sy = fy >> 8, ax = fx & 255, ay = fy & 255;
                int sx1 = sx + 1 < PX ? sx + 1 : sx, sy1 = sy + 1 < PX ? sy + 1 : sy;
                for (int k = 0; k < 4; k++) {
                    uint32_t top = src[(sy * PX + sx) * 4 + k] * (256 - ax) + src[(sy * PX + sx1) * 4 + k] * ax;
                    uint32_t bot = src[(sy1 * PX + sx) * 4 + k] * (256 - ax) + src[(sy1 * PX + sx1) * 4 + k] * ax;
                    c[k] = (top * (256 - ay) + bot * ay + 32768) >> 16;
                }
            }
            dst[y * size + x] = (c[3] << 24) | (c[2] << 16) | (c[1] << 8) | c[0];
        }
    }
}

// scaled pictures, per size. bounded by slots and bytes; least recently used goes. only the
// drawing side touches the cache: the worker hands finished pictures over a ring.
struct Slot { int entry, size; uint32_t* px; uint32_t used, born; };
const int SLOTS = 256;
const uint32_t CACHE_BYTES = 1536 * 1024;
const uint32_t FADE_MS = 120;
Slot g_slot[SLOTS];
uint32_t g_bytes = 0, g_clock_use = 0;

struct Job { int entry, size; uint32_t* px; };
const unsigned RING = 128;
Job g_req[RING], g_done[RING];
unsigned g_req_h = 0, g_req_t = 0, g_done_h = 0, g_done_t = 0;
// asked for and not yet in the cache
struct Key { int entry, size; };
Key g_asked[RING];

void drop(Slot& s) {
    if (!s.px) return;
    g_bytes -= (uint32_t)(s.size * s.size * 4);
    KernelHeap::Free(s.px);
    s.px = nullptr;
}

Slot* lookup(int entry, int size) {
    unsigned b = (((unsigned)entry * 31u + (unsigned)size) % (SLOTS / 8)) * 8;
    for (int i = 0; i < 8; i++) {
        Slot& s = g_slot[b + i];
        if (s.px && s.entry == entry && s.size == size) return &s;
    }
    return nullptr;
}

// move finished pictures into the cache; caller holds the lock
void collect() {
    unsigned t = g_done_t;
    while (t != __atomic_load_n(&g_done_h, __ATOMIC_ACQUIRE)) {
        Job j = g_done[t % RING];
        __atomic_store_n(&g_done_t, ++t, __ATOMIC_RELEASE);
        for (unsigned i = 0; i < RING; i++)
            if (g_asked[i].size == j.size && g_asked[i].entry == j.entry) g_asked[i].size = 0;
        if (!j.px) continue;
        unsigned b = (((unsigned)j.entry * 31u + (unsigned)j.size) % (SLOTS / 8)) * 8;
        Slot* v = &g_slot[b];
        for (int i = 1; i < 8 && v->px; i++)
            if (!g_slot[b + i].px || g_slot[b + i].used < v->used) v = &g_slot[b + i];
        drop(*v);
        uint32_t need = (uint32_t)(j.size * j.size * 4);
        while (g_bytes + need > CACHE_BYTES) {
            Slot* old = nullptr;
            for (int i = 0; i < SLOTS; i++)
                if (g_slot[i].px && (!old || g_slot[i].used < old->used)) old = &g_slot[i];
            if (!old) break;
            drop(*old);
        }
        v->entry = j.entry; v->size = j.size; v->px = j.px; v->used = ++g_clock_use;
        v->born = g_last_born = now_ms();
        g_bytes += need;
    }
}

void request(int entry, int size) {
    int free_at = -1;
    for (unsigned i = 0; i < RING; i++) {
        if (!g_asked[i].size) { if (free_at < 0) free_at = (int)i; continue; }
        if (g_asked[i].entry == entry && g_asked[i].size == size) return;
    }
    unsigned h = g_req_h;
    if (free_at < 0 || h - __atomic_load_n(&g_req_t, __ATOMIC_ACQUIRE) >= RING) return;   // asked again next frame
    g_asked[free_at] = Key{ entry, size };
    g_req[h % RING] = Job{ entry, size, nullptr };
    __atomic_store_n(&g_req_h, h + 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_outstanding, 1, __ATOMIC_ACQ_REL);
    kick();
}

// on the worker: read, unpack, scale
uint32_t* make_picture(int entry, int size) {
    const Ent& e = g_ent[entry];
    uint8_t* blob = (uint8_t*)alloc_read(Emoji::PAK_EMOJI, e.data_off, e.data_len);
    uint8_t* raw = (uint8_t*)KernelHeap::Alloc(RAW);
    uint32_t* px = (uint32_t*)KernelHeap::Alloc((size_t)size * size * 4);
    bool ok = blob && raw && px && unlz4(blob, e.data_len, raw, RAW);
    if (ok) scale(raw, px, size);
    if (blob) KernelHeap::Free(blob);
    if (raw) KernelHeap::Free(raw);
    if (!ok && px) { KernelHeap::Free(px); px = nullptr; }
    return px;
}

// fallback fonts
struct FontRec { char name[24]; uint32_t off, len, range_first, range_n; };
struct KHead { char magic[4]; uint32_t version, fonts, ranges; };
const int MAX_FONTS = 56, FIRST_FACE = 8;
FontRec g_font[MAX_FONTS];
uint32_t* g_ranges = nullptr;          // pairs
void* g_font_data[MAX_FONTS];
// 0 not asked, 2 asked, 1 loaded, -1 failed
int g_font_state[MAX_FONTS];
int g_nfonts = 0, g_fstate = 0;

bool load_fallback_index() {
    KHead h;
    if (!g_read || !g_read(Emoji::PAK_FALLBACK, 0, &h, sizeof(h))) return false;
    if (h.magic[0] != 'K' || h.magic[1] != 'F' || h.magic[2] != 'N' || h.magic[3] != 'T' || h.version != 1 ||
        !h.fonts || h.fonts > (uint32_t)MAX_FONTS || !h.ranges || h.ranges > 20000) return false;
    if (!g_read(Emoji::PAK_FALLBACK, sizeof(h), g_font, h.fonts * sizeof(FontRec))) return false;
    for (uint32_t i = 0; i < h.fonts; i++)
        if ((uint64_t)g_font[i].range_first + g_font[i].range_n > h.ranges || g_font[i].len < 64 ||
            g_font[i].len > (8u << 20)) return false;
    g_ranges = (uint32_t*)alloc_read(Emoji::PAK_FALLBACK, sizeof(h) + (uint64_t)h.fonts * sizeof(FontRec), h.ranges * 8);
    if (!g_ranges) return false;
    g_nfonts = (int)h.fonts;
    return true;
}

}  // namespace

namespace Emoji {

void SetReader(ReadFn fn) { g_read = fn; }
void SetWorker(KickFn k, ClockFn c) { g_kick = k; g_clock = c; }
void SetEnabled(bool on) { g_enabled = on; }
bool Enabled() { return g_enabled; }
bool Available() { return ready(); }

bool Present() {
    if (!g_enabled || !g_read) return false;
    const int st = load_a(g_state);
    if (st) return st > 0;
    char magic[4] = { 0, 0, 0, 0 };
    return g_read(PAK_EMOJI, 0, magic, 4) && magic[0] == 'K' && magic[1] == 'E';
}

void Preload() {
    if (!g_enabled) return;
    store_r(g_want_index, 1);
    store_r(g_want_names, 1);
    store_r(g_want_fidx, 1);
    kick();
}

uint32_t Generation() { return __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE); }

bool Pending() {
    if (load_a(g_want_index) || load_a(g_want_fidx) || __atomic_load_n(&g_outstanding, __ATOMIC_ACQUIRE)) return true;
    for (int i = 0; i < g_nfonts; i++) if (load_a(g_font_state[i]) == 2) return true;
    return g_last_born && now_ms() - g_last_born < FADE_MS + 20;
}

bool Work() {
    if (!g_read) return false;
    if (load_a(g_want_index)) {
        if (load_a(g_state) != 1) {
            if (load_index()) {
                store_r(g_state, 1);
                SerialLogger::Log("[emoji] EMOJI.PAK: "); SerialLogger::LogDec((int)g_h.count); SerialLogger::Log(" emoji\r\n");
            } else {
                store_r(g_state, -1);
                if (!g_said) SerialLogger::Log("[emoji] EMOJI.PAK is not on the Kurono partition or is damaged: no emoji pictures\r\n");
                g_said = true;
            }
            bump();
        }
        store_r(g_want_index, 0);
        return true;
    }
    unsigned rt = g_req_t;
    if (rt != __atomic_load_n(&g_req_h, __ATOMIC_ACQUIRE) &&
        g_done_h - __atomic_load_n(&g_done_t, __ATOMIC_ACQUIRE) < RING) {
        Job j = g_req[rt % RING];
        __atomic_store_n(&g_req_t, rt + 1, __ATOMIC_RELEASE);
        j.px = make_picture(j.entry, j.size);
        unsigned h = g_done_h;
        g_done[h % RING] = j;
        __atomic_store_n(&g_done_h, h + 1, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&g_outstanding, 1, __ATOMIC_ACQ_REL);
        bump();
        return true;
    }
    if (load_a(g_want_fidx)) {
        if (load_a(g_fstate) != 1) {
            const bool ok = load_fallback_index();
            store_r(g_fstate, ok ? 1 : -1);
            if (!ok && !g_fsaid) {
                g_fsaid = true;
                SerialLogger::Log("[emoji] FALLBK.PAK is not on the Kurono partition or is damaged: no fallback fonts\r\n");
            }
            bump();
        }
        store_r(g_want_fidx, 0);
        return true;
    }
    for (int f = 0; f < g_nfonts; f++) {
        if (load_a(g_font_state[f]) != 2) continue;
        g_font_data[f] = alloc_read(PAK_FALLBACK, g_font[f].off, g_font[f].len);
        const bool ok = g_font_data[f] &&
            tt_init_face(FIRST_FACE + f, (const unsigned char*)g_font_data[f], (int)g_font[f].len);
        g_font[f].name[23] = 0;
        SerialLogger::Log("[emoji] fallback font "); SerialLogger::Log(g_font[f].name);
        SerialLogger::Log(ok ? " loaded, kb " : " failed, kb ");
        SerialLogger::LogDec((int)(g_font[f].len >> 10)); SerialLogger::Log("\r\n");
        store_r(g_font_state[f], ok ? 1 : -1);
        bump();
        return true;
    }
    if (load_a(g_want_names) && load_a(g_state) == 1) {
        if (!g_names) {
            char* p = (char*)alloc_read(PAK_EMOJI, g_h.name_off, g_h.name_len);
            if (p) { p[g_h.name_len - 1] = 0; __atomic_store_n(&g_names, p, __ATOMIC_RELEASE); bump(); }
        }
        store_r(g_want_names, 0);
        return true;
    }
    return false;
}

bool Match(const char* s, Hit* h) {
    uint32_t raw[EmojiSeq::MAX_CPS];
    int n = 0;
    const int len = EmojiSeq::Cluster(s, raw, &n);
    if (!len) return false;
    if (n > 1 && raw[1] == 0xFE0E) return false;            // asked for as text
    if (n == 1 && EmojiSeq::IsKeycapBase(raw[0])) return false;
    if (!ready()) {
        // still loading: what is certainly a picture keeps its place empty
        if (!g_enabled || load_a(g_state) < 0 || EmojiSeq::Columns(raw, n) != 2) return false;
        h->entry = -1;
        h->bytes = len;
        h->text_default = false;
        return true;
    }
    // the index has no fe0f. a family the font lacks is drawn as its members, and a modifier it
    // lacks on its own: try ever shorter prefixes.
    for (int take = n; take > 0; take--) {
        if (take > 1 && (raw[take - 1] == 0x200D)) continue;
        uint32_t key[EmojiSeq::MAX_CPS];
        int k = 0;
        for (int i = 0; i < take; i++) if (raw[i] != 0xFE0F) key[k++] = raw[i];
        if (!k) continue;
        int e = find(key, k);
        if (e < 0) continue;
        int bytes = 0;
        for (int i = 0; i < take; i++) { uint32_t c; bytes += EmojiSeq::Decode(s + bytes, &c); }
        bool vs = take > 1 && raw[1] == 0xFE0F;
        h->entry = e;
        h->bytes = bytes;
        h->text_default = k == 1 && !vs && !EmojiSeq::IsPresentation(key[0]);
        return true;
    }
    return false;
}

const uint32_t* Picture(int entry, int size, int* fade) {
    if (fade) *fade = 256;
    if (!ready() || entry < 0 || entry >= (int)g_h.count || size < 4 || size > 160) return nullptr;
    Lock l;
    if (!l.got) return nullptr;
    collect();
    Slot* s = lookup(entry, size);
    if (!s) { request(entry, size); return nullptr; }
    s->used = ++g_clock_use;
    const uint32_t age = now_ms() - s->born;
    if (fade && age < FADE_MS) *fade = 40 + (int)(216 * age / FADE_MS);
    return s->px;
}

int Count() { return ready() ? (int)g_h.count : 0; }

bool Listed(int i, int* group, int* order) {
    if (!ready() || i < 0 || i >= (int)g_h.count || (g_ent[i].flags & (2 | 4))) return false;
    if (group) *group = g_ent[i].group;
    if (order) *order = g_ent[i].order;
    return true;
}

const char* Name(int i) {
    if (!ready() || i < 0 || i >= (int)g_h.count) return "";
    const char* names = __atomic_load_n(&g_names, __ATOMIC_ACQUIRE);
    if (!names) {
        if (!load_a(g_want_names)) { store_r(g_want_names, 1); kick(); }
        return "";
    }
    return names + g_ent[i].name;
}

int Utf8(int i, char* out, int cap) {
    if (!ready() || i < 0 || i >= (int)g_h.count || cap < 1) return 0;
    const uint32_t* s = g_pool + g_ent[i].pool;
    int n = g_ent[i].len, o = 0;
    for (int k = 0; k < n && o + 8 < cap; k++) {
        o += EmojiSeq::Encode(s[k], out + o);
        // the fully qualified form: fe0f after a text-default member that has no modifier
        bool joiner = s[k] == 0x200D || s[k] == 0x20E3 || EmojiSeq::IsSkinTone(s[k]) || EmojiSeq::IsTag(s[k]);
        bool toned = k + 1 < n && EmojiSeq::IsSkinTone(s[k + 1]);
        if (!joiner && !toned && !EmojiSeq::IsRegional(s[k]) &&
            (EmojiSeq::IsKeycapBase(s[k]) || !EmojiSeq::IsPresentation(s[k])))
            o += EmojiSeq::Encode(0xFE0F, out + o);
    }
    out[o] = 0;
    return o;
}

int FallbackFace(uint32_t cp) {
    if (!g_enabled || cp < 0x80) return -1;
    const int fs = load_a(g_fstate);
    if (fs != 1) {
        if (fs < 0 && __atomic_add_fetch(&g_fwait, 1, __ATOMIC_RELAXED) < RETRY_EVERY) return -1;
        if (!load_a(g_want_fidx)) { g_fwait = 0; store_r(g_want_fidx, 1); kick(); }
        return fs < 0 ? -1 : -2;
    }
    for (int f = 0; f < g_nfonts; f++) {
        const uint32_t* r = g_ranges + (size_t)g_font[f].range_first * 2;
        int lo = 0, hi = (int)g_font[f].range_n - 1;
        bool has = false;
        while (lo <= hi && !has) {
            int m = (lo + hi) / 2;
            if (cp < r[m * 2]) hi = m - 1;
            else if (cp > r[m * 2 + 1]) lo = m + 1;
            else has = true;
        }
        if (!has) continue;
        const int st = load_a(g_font_state[f]);
        if (st == 1) return tt_has_glyph(FIRST_FACE + f, cp) ? FIRST_FACE + f : -1;
        if (st < 0) return -1;
        if (st == 0) { store_r(g_font_state[f], 2); kick(); }
        return -2;
    }
    return -1;
}

}  // namespace Emoji
