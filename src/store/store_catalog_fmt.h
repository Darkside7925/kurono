// store_catalog_fmt.h: the Store catalog file format ("KSC1") and its reader.
// header only, depends on <stdint.h> and store_env.h's tiny helpers, no kernel calls: the kernel service, a ring-3
// KUI app and the host tests all use this same reader over a byte buffer (the file /system/store/catalog.bin).
//
// layout (little endian, 4-byte aligned):
//   Hdr (64 bytes) | Rec[count] | order_pop u32[count] | order_name u32[count] | string pool (starts with a NUL byte)
// every string in a record is a u32 offset into the pool (0 = empty). The reader checks every offset and refuses
// a buffer whose pool does not end in NUL, so a damaged cache file cannot make it read out of bounds.
//
// popularity (0..1000), no outside data: kind (desktop 100 / console 40) + curated well-known apps (up to 600) +
// built by Kurono (kpkg 150) + icon 80 + screenshots (30 each, max 3) + long description 40 + release recency
// (< 1 year 50, < 3 years 25) + listed by both Alpine and Debian 40 + developer known 10, clamped to 1000.
#pragma once
#include "store_env.h"

namespace StoreCat {

enum { SRC_KPKG = 0, SRC_ALPINE = 1, SRC_DEBIAN = 2, SRC_COUNT = 3 };
enum { AV_KPKG = 1, AV_ALPINE = 2, AV_DEBIAN = 4, AV_ALL = 7 };
enum { CAT_INTERNET = 0, CAT_GRAPHICS = 1, CAT_SOUNDVIDEO = 2, CAT_OFFICE = 3, CAT_DEVELOPMENT = 4, CAT_GAMES = 5,
       CAT_UTILITIES = 6, CAT_COUNT = 7 };
enum { KIND_DESKTOP = 0, KIND_CONSOLE = 1 };
enum { MAX_SHOTS = 4 };

static const uint32_t MAGIC = 0x3143534Bu;      // "KSC1"
static const uint32_t VERSION = 1;

enum Str {
    S_ID = 0, S_NAME, S_SUMMARY, S_DEVELOPER, S_LICENCE, S_HOMEPAGE, S_DESC, S_RELNOTES, S_VERSION, S_DESKTOP,
    S_KEYWORDS, S_CATS, S_ICONFILE, S_ICONURL,
    S_PKG0, S_PKG1, S_PKG2,
    S_SHOT0, S_SHOT1, S_SHOT2, S_SHOT3,
    S_CAP0, S_CAP1, S_CAP2, S_CAP3,
    S_COUNT
};

struct Hdr {
    uint32_t magic, version, count, rec_size, recs_off, pool_off, pool_size, total_size;
    uint32_t built_unix, sources, pop_off, name_off, reserved[4];
};

struct Rec {
    uint32_t str[S_COUNT];
    uint32_t release_unix, cat_mask;
    uint32_t dl_kb[SRC_COUNT], inst_kb[SRC_COUNT];
    uint16_t popularity;
    uint8_t kind, primary_cat, age, avail, nshots, pad;
};

// what a caller sees (pointers into the catalog buffer: valid while the buffer is)
struct App {
    int index;
    const char *id, *name, *summary, *developer, *licence, *homepage, *description, *release_notes, *version,
               *desktop_id, *keywords, *categories, *icon_file, *icon_url;
    const char *pkg[SRC_COUNT];
    const char *shot_url[MAX_SHOTS], *shot_caption[MAX_SHOTS];
    int nshots;
    uint32_t release_unix;
    uint64_t download_size[SRC_COUNT], installed_size[SRC_COUNT];       // bytes, 0 = unknown
    uint8_t kind, primary_cat, age, avail;
    uint16_t popularity;
    uint32_t cat_mask;
};

static inline const char* cat_name(int c) {
    static const char* const n[CAT_COUNT] = { "Internet", "Graphics", "Sound & Video", "Office", "Development", "Games", "Utilities" };
    return (c >= 0 && c < CAT_COUNT) ? n[c] : "";
}

// case-insensitive helpers (ascii)
static inline bool ci_prefix(const char* h, const char* n) {
    while (*n) { if (StoreP::lc(*h) != *n) return false; h++; n++; }
    return true;
}
static inline bool ci_find(const char* h, const char* n) {
    if (!*n) return true;
    for (; *h; h++) if (StoreP::lc(*h) == *n && ci_prefix(h, n)) return true;
    return false;
}
// a word starts after a non-letter, or at a capital that follows a lowercase letter (LibreOffice -> Libre, Office)
static inline bool word_start(const char* h, uint32_t i) {
    if (i == 0 || !StoreP::is_alnum(h[i - 1])) return true;
    return h[i] >= 'A' && h[i] <= 'Z' && h[i - 1] >= 'a' && h[i - 1] <= 'z';
}
static inline bool ci_word_prefix(const char* h, const char* n) {
    for (uint32_t i = 0; h[i]; i++)
        if (StoreP::lc(h[i]) == *n && word_start(h, i) && ci_prefix(h + i, n)) return true;
    return false;
}
static inline bool ci_equal(const char* a, const char* b) {
    while (*a && *b) { if (StoreP::lc(*a) != StoreP::lc(*b)) return false; a++; b++; }
    return *a == *b;
}
static inline bool tail_eq(const char* a, int la, const char* b, int lb) {
    if (la != lb) return false;
    for (int i = 0; i < la; i++) if (StoreP::lc(a[i]) != StoreP::lc(b[i])) return false;
    return true;
}
// edit distance <= 1 (one insert, delete, substitution or adjacent swap); a = lowercase token, b = candidate
static inline bool within1(const char* a, int la, const char* b, int lb) {
    int d = la - lb; if (d < -1 || d > 1) return false;
    int i = 0;
    while (i < la && i < lb && StoreP::lc(a[i]) == StoreP::lc(b[i])) i++;
    if (i == la && i == lb) return true;
    if (la == lb) {
        if (tail_eq(a + i + 1, la - i - 1, b + i + 1, lb - i - 1)) return true;
        if (i + 1 < la && StoreP::lc(a[i]) == StoreP::lc(b[i + 1]) && StoreP::lc(a[i + 1]) == StoreP::lc(b[i]) &&
            tail_eq(a + i + 2, la - i - 2, b + i + 2, lb - i - 2)) return true;
        return false;
    }
    if (la > lb) return tail_eq(a + i + 1, la - i - 1, b + i, lb - i);
    return tail_eq(a + i, la - i, b + i + 1, lb - i - 1);
}
// id key: lowercase and without a trailing ".desktop"; compares two ids this way
static inline bool id_equal(const char* a, const char* b) {
    uint32_t la = StoreP::slen(a), lb = StoreP::slen(b);
    static const char dsk[] = ".desktop";
    if (la > 8 && ci_equal(a + la - 8, dsk)) la -= 8;
    if (lb > 8 && ci_equal(b + lb - 8, dsk)) lb -= 8;
    if (la != lb) return false;
    for (uint32_t i = 0; i < la; i++) if (StoreP::lc(a[i]) != StoreP::lc(b[i])) return false;
    return true;
}

class Reader {
public:
    Reader() : base_(0), len_(0), h_(0), recs_(0), pool_(0), pop_(0), name_(0) {}

    // validate and attach to a buffer (must stay alive and unchanged while used)
    bool Open(const uint8_t* buf, uint32_t len) {
        base_ = 0; len_ = 0; h_ = 0;
        if (!buf || len < sizeof(Hdr)) return false;
        const Hdr* h = (const Hdr*)buf;
        if (h->magic != MAGIC || h->version != VERSION || h->rec_size != sizeof(Rec) || h->total_size != len) return false;
        if (h->count > 200000) return false;
        uint64_t recs_end = (uint64_t)h->recs_off + (uint64_t)h->count * sizeof(Rec);
        uint64_t pop_end = (uint64_t)h->pop_off + (uint64_t)h->count * 4;
        uint64_t name_end = (uint64_t)h->name_off + (uint64_t)h->count * 4;
        uint64_t pool_end = (uint64_t)h->pool_off + h->pool_size;
        if (recs_end > len || pop_end > len || name_end > len || pool_end > len || h->pool_size < 1) return false;
        if (buf[h->pool_off] != 0 || buf[pool_end - 1] != 0) return false;
        if ((h->recs_off & 3) || (h->pop_off & 3) || (h->name_off & 3)) return false;
        base_ = buf; len_ = len; h_ = h;
        recs_ = (const Rec*)(buf + h->recs_off);
        pool_ = (const char*)(buf + h->pool_off);
        pop_ = (const uint32_t*)(buf + h->pop_off);
        name_ = (const uint32_t*)(buf + h->name_off);
        // order tables must point at real records
        for (uint32_t i = 0; i < h->count; i++) if (pop_[i] >= h->count || name_[i] >= h->count) { h_ = 0; return false; }
        return true;
    }
    bool Valid() const { return h_ != 0; }
    int Count() const { return h_ ? (int)h_->count : 0; }
    uint32_t BuiltUnix() const { return h_ ? h_->built_unix : 0; }
    uint32_t SourcesMask() const { return h_ ? h_->sources : 0; }
    uint32_t Size() const { return len_; }

    const char* Str(uint32_t off) const { return (h_ && off < h_->pool_size) ? pool_ + off : ""; }

    bool Get(int i, App* a) const {
        if (!h_ || i < 0 || (uint32_t)i >= h_->count || !a) return false;
        const Rec& r = recs_[i];
        a->index = i;
        a->id = Str(r.str[S_ID]); a->name = Str(r.str[S_NAME]); a->summary = Str(r.str[S_SUMMARY]);
        a->developer = Str(r.str[S_DEVELOPER]); a->licence = Str(r.str[S_LICENCE]); a->homepage = Str(r.str[S_HOMEPAGE]);
        a->description = Str(r.str[S_DESC]); a->release_notes = Str(r.str[S_RELNOTES]); a->version = Str(r.str[S_VERSION]);
        a->desktop_id = Str(r.str[S_DESKTOP]); a->keywords = Str(r.str[S_KEYWORDS]); a->categories = Str(r.str[S_CATS]);
        a->icon_file = Str(r.str[S_ICONFILE]); a->icon_url = Str(r.str[S_ICONURL]);
        for (int s = 0; s < SRC_COUNT; s++) {
            a->pkg[s] = Str(r.str[S_PKG0 + s]);
            a->download_size[s] = (uint64_t)r.dl_kb[s] * 1024u; a->installed_size[s] = (uint64_t)r.inst_kb[s] * 1024u;
        }
        for (int s = 0; s < MAX_SHOTS; s++) { a->shot_url[s] = Str(r.str[S_SHOT0 + s]); a->shot_caption[s] = Str(r.str[S_CAP0 + s]); }
        a->nshots = r.nshots > (int)MAX_SHOTS ? (int)MAX_SHOTS : r.nshots;
        a->release_unix = r.release_unix; a->kind = r.kind; a->primary_cat = r.primary_cat; a->age = r.age; a->avail = r.avail;
        a->popularity = r.popularity; a->cat_mask = r.cat_mask;
        return true;
    }

    // lookups: -1 when not found
    int FindId(const char* id) const {
        if (!h_ || !id || !*id) return -1;
        for (uint32_t i = 0; i < h_->count; i++) if (id_equal(Str(recs_[i].str[S_ID]), id)) return (int)i;
        return -1;
    }
    int FindDesktopId(const char* did) const {
        if (!h_ || !did || !*did) return -1;
        for (uint32_t i = 0; i < h_->count; i++) {
            const char* d = Str(recs_[i].str[S_DESKTOP]);
            if (*d && id_equal(d, did)) return (int)i;
        }
        return FindId(did);
    }
    int FindPkg(int src, const char* pkg) const {
        if (!h_ || !pkg || !*pkg || src < 0 || src >= SRC_COUNT) return -1;
        for (uint32_t i = 0; i < h_->count; i++) if (StoreP::seq(Str(recs_[i].str[S_PKG0 + src]), pkg)) return (int)i;
        return -1;
    }

    // search
    enum { MAX_TOK = 6, TOK_LEN = 40, MAX_OUT = 256 };

    // ranked type-ahead search. every space separated word of q must match (prefix of a name word, keyword,
    // package name, category or summary word, substring of the name, or, for words of 4+ letters, within one typo
    // of a name word). src_mask limits to apps available from the given sources (AV_*). returns the count.
    int Search(const char* q, int* out, int max, int src_mask = AV_ALL) const {
        if (!h_ || !q || !out || max <= 0) return 0;
        if (max > MAX_OUT) max = MAX_OUT;
        char tok[MAX_TOK][TOK_LEN]; int tl[MAX_TOK]; int nt = 0;
        for (const char* p = q; *p && nt < MAX_TOK;) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            int n = 0;
            while (*p && *p != ' ' && *p != '\t') { if (n < TOK_LEN - 1) tok[nt][n++] = StoreP::lc(*p); p++; }
            tok[nt][n] = 0; tl[nt] = n; nt++;
        }
        if (nt == 0) return 0;
        uint32_t rank[MAX_OUT]; int found = 0;
        for (uint32_t i = 0; i < h_->count; i++) {
            const Rec& r = recs_[i];
            if (!(r.avail & src_mask)) continue;
            uint32_t total = 0; bool ok = true;
            for (int t = 0; t < nt; t++) {
                uint32_t s = score_token(r, tok[t], tl[t]);
                if (!s) { ok = false; break; }
                total += s;
            }
            if (!ok) continue;
            uint32_t rk = total * 1024u + (r.popularity > 1023 ? 1023u : r.popularity);
            // insert into the sorted top list (descending)
            int pos = found;
            while (pos > 0 && rank[pos - 1] < rk) pos--;
            if (pos >= max) continue;
            int last = found < max ? found : max - 1;
            for (int k = last; k > pos; k--) { rank[k] = rank[k - 1]; out[k] = out[k - 1]; }
            rank[pos] = rk; out[pos] = (int)i;
            if (found < max) found++;
        }
        return found;
    }

    // apps of a store category (CAT_*), most popular first
    int ByCategory(int cat, int* out, int max, int src_mask = AV_ALL) const {
        if (!h_ || !out || cat < 0 || cat >= CAT_COUNT) return 0;
        int n = 0;
        for (uint32_t k = 0; k < h_->count && n < max; k++) {
            const Rec& r = recs_[pop_[k]];
            if ((r.cat_mask >> cat) & 1u) if (r.avail & src_mask) out[n++] = (int)pop_[k];
        }
        return n;
    }
    // Home rows: popular desktop apps that have an icon (cat -1 = every category)
    int Popular(int cat, int* out, int max, int src_mask = AV_ALL) const {
        if (!h_ || !out) return 0;
        int n = 0;
        for (uint32_t k = 0; k < h_->count && n < max; k++) {
            const Rec& r = recs_[pop_[k]];
            if (r.kind != KIND_DESKTOP || !(r.avail & src_mask)) continue;
            if (!r.str[S_ICONFILE] && !r.str[S_ICONURL]) continue;
            if (cat >= 0 && !((r.cat_mask >> cat) & 1u)) continue;
            out[n++] = (int)pop_[k];
        }
        return n;
    }
    // newest releases first (desktop apps with a release date)
    int Recent(int* out, int max, int src_mask = AV_ALL) const {
        if (!h_ || !out || max <= 0) return 0;
        if (max > MAX_OUT) max = MAX_OUT;
        uint32_t when[MAX_OUT]; int found = 0;
        for (uint32_t i = 0; i < h_->count; i++) {
            const Rec& r = recs_[i];
            if (!r.release_unix || r.kind != KIND_DESKTOP || !(r.avail & src_mask)) continue;
            int pos = found;
            while (pos > 0 && when[pos - 1] < r.release_unix) pos--;
            if (pos >= max) continue;
            int last = found < max ? found : max - 1;
            for (int k = last; k > pos; k--) { when[k] = when[k - 1]; out[k] = out[k - 1]; }
            when[pos] = r.release_unix; out[pos] = (int)i;
            if (found < max) found++;
        }
        return found;
    }
    // every app in name order (for an A-Z list): fills out[from..from+max)
    int ByName(int from, int* out, int max, int src_mask = AV_ALL) const {
        if (!h_ || !out || from < 0) return 0;
        int n = 0, seen = 0;
        for (uint32_t k = 0; k < h_->count && n < max; k++) {
            const Rec& r = recs_[name_[k]];
            if (!(r.avail & src_mask)) continue;
            if (seen++ < from) continue;
            out[n++] = (int)name_[k];
        }
        return n;
    }
    int Suggest(const char* prefix, int* out, int max, int src_mask = AV_ALL) const { return Search(prefix, out, max, src_mask); }

private:
    uint32_t score_token(const Rec& r, const char* t, int tl) const {
        const char* name = Str(r.str[S_NAME]);
        uint32_t best = 0;
        if (ci_equal(name, t)) return 1200;
        if (ci_prefix(name, t)) return 1000;
        if (ci_word_prefix(name, t)) best = 800;
        for (int s = 0; s < SRC_COUNT; s++) {
            const char* p = Str(r.str[S_PKG0 + s]);
            if (!*p) continue;
            if (ci_equal(p, t)) { if (best < 900) best = 900; }
            else if (ci_prefix(p, t)) { if (best < 600) best = 600; }
        }
        if (best >= 800) return best;
        if (best < 500 && ci_word_prefix(Str(r.str[S_KEYWORDS]), t)) best = 500;
        if (best < 400 && ci_find(name, t)) best = 400;
        if (best < 300 && ci_word_prefix(Str(r.str[S_CATS]), t)) best = 300;
        if (best < 250 && ci_word_prefix(Str(r.str[S_SUMMARY]), t)) best = 250;
        if (best < 150 && ci_find(Str(r.str[S_ID]), t)) best = 150;
        if (best < 150 && ci_find(Str(r.str[S_SUMMARY]), t)) best = 150;
        if (best < 120 && ci_word_prefix(Str(r.str[S_DEVELOPER]), t)) best = 120;
        if (!best && tl >= 4) {
            for (uint32_t i = 0; name[i];) {                         // one typo in a word of the name
                while (name[i] && !StoreP::is_alnum(name[i])) i++;
                uint32_t s = i;
                while (name[i] && StoreP::is_alnum(name[i])) i++;
                int wl = (int)(i - s);
                for (int L = tl - 1; L <= tl + 1; L++)
                    if (L >= 3 && L <= wl && within1(t, tl, name + s, L)) { best = 100; break; }
                if (best) break;
            }
        }
        return best;
    }

    const uint8_t* base_; uint32_t len_;
    const Hdr* h_; const Rec* recs_; const char* pool_; const uint32_t* pop_; const uint32_t* name_;
};

}  // namespace StoreCat
