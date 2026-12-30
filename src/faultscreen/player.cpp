#include "player.h"
#include "format.h"
#include "pic.h"
#include "../ui/vga_font.h"     // glyph data only, for the plain screen
// a frame is the sum of level * layer in linear light, sent through a camera curve and
// scaled to the screen. everything that moves is one number in a small array: it runs from
// the value it had when the last change came to where its timeline is now. so any change can
// come in the middle of any other, and nothing ever jumps.

static const uint32_t EASE = 250;       // of the plain screen
enum Kind : uint8_t { CALM, NONE, HOLD, TRACK, TEXT };       // what a number runs to
enum Shape : uint8_t { SMOOTH, RISE, FALL, EVEN };

// what one processor needs to draw its rows
static const uint32_t WIDEST = 7680, HALF = 2560;
struct Work {
    uint32_t acc[HALF * 3]; uint16_t half[HALF * 3];    // one row at half size
    uint16_t row[2][WIDEST * 3]; int row_y[2];          // two rows as wide as the screen
    uint32_t at[WIDEST], fine[WIDEST]; int32_t ex[WIDEST];                  // where each screen pixel lies in a half and a full size row, 24.8
};
uint32_t fs_work() { return sizeof(Work); }

struct Move { int32_t from; uint32_t at, start, blend; uint32_t track; uint8_t part; Kind kind; Shape shape; uint32_t breath; };
struct FsPlayer {
    const FsHead* f;                    // 0 = plain screen
    const uint8_t* file;
    const FsSheet* sheet; const FsTables* tab; const FsKey* key; const FsTrack* track; const FsAnim* anim; const FsPick* pick;
    Move     m[FS_CHANNELS];
    uint8_t* px[FS_LAYERS + FS_STRIPS + 1]; uint8_t* detail; const FsEdge* edge; uint8_t* edge_px[FS_EDGES];
    uint32_t mul[FS_LAYERS + FS_STRIPS][3][256];    // light of each byte at this level
    int32_t  mul_level[FS_LAYERS + FS_STRIPS][3];
    int32_t  now_at[FS_CHANNELS];                   // this frame's numbers
    uint32_t film_at, ticked; uint64_t pos[FS_STRIPS];      // of the strips that run, 1 / 4096000 picture
    uint8_t* matte;
    int      sel; bool still, told, can[5];
    FsAct    act; uint32_t act_at, part, lit; uint8_t phase;    // rebuild: 1 intro, 2 lamps, 3 end
    const char *l1, *l2, *text, *why;
    int32_t  edge_k[FS_EDGES];
    void*    work;                                  // for a caller that draws alone
};

static uint32_t rotr(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }
static void sha256(const uint8_t* d, uint32_t len, uint8_t out[32]) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 }, w[64];
    uint8_t last[128];
    uint32_t full = len & ~63u, rest = len - full, tail = rest < 56 ? 64 : 128;
    for (uint32_t i = 0; i < 128; i++) last[i] = i < rest ? d[full + i] : 0;
    last[rest] = 0x80;
    for (int i = 0; i < 8; i++) last[tail - 1 - i] = (uint8_t)(((uint64_t)len * 8) >> (8 * i));
    for (uint32_t at = 0; at < full + tail; at += 64) {
        const uint8_t* p = at < full ? d + at : last + (at - full);
        for (int i = 0; i < 16; i++) w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
        for (int i = 16; i < 64; i++) w[i] = w[i - 16] + (rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] + (rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10));
        uint32_t a = h[0], b = h[1], c = h[2], e = h[4], dd = h[3], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
            uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = dd + t1; dd = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += dd; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}
// every number read from the file is checked before it is used.
static bool inside(uint32_t off, uint64_t bytes, uint32_t len) { return !(off & 3) && off <= len && bytes <= len - off; }
template <class T> static const T* at(const void* file, uint32_t off) { return (const T*)((const uint8_t*)file + off); }

static const FsHead* check(const void* file, uint32_t len) {
    const FsHead* f = (const FsHead*)file;
    if (!file || ((uintptr_t)file & 3) || len < sizeof(FsHead) || f->magic != FS_MAGIC || f->version != FS_VERSION || f->bytes != len) return 0;
    uint8_t sum[32], bad = 0;
    const uint32_t skip = (uint32_t)__builtin_offsetof(FsHead, w);
    sha256((const uint8_t*)file + skip, len - skip, sum);
    for (int i = 0; i < 32; i++) bad |= (uint8_t)(sum[i] ^ f->sha[i]);
    if (bad) return 0;
    if (f->w < 640 || f->w > 5120 || f->h < 400 || f->h > 3200 || (f->w & 1) || (f->h & 1) || !f->layers || f->layers > FS_LAYERS || f->strips > FS_STRIPS || f->film > 1) return 0;
    const uint32_t sheets = (uint32_t)f->layers + f->strips + f->film;
    if (!inside(f->sheet_off, (uint64_t)sheets * sizeof(FsSheet), len) || !inside(f->pick_off, (uint64_t)f->picks * sizeof(FsPick), len) ||
        !inside(f->key_off, (uint64_t)f->keys * sizeof(FsKey), len) || !inside(f->track_off, (uint64_t)f->tracks * sizeof(FsTrack), len) ||
        !inside(f->anim_off, (uint64_t)f->anims * sizeof(FsAnim), len) || !inside(f->table_off, sizeof(FsTables), len) ||
        !inside(f->glyph_off, (uint64_t)f->glyphs * sizeof(FsGlyph), len) || !inside(f->atlas_off, (uint64_t)f->atlas_w * f->atlas_h, len) || !inside(f->detail_off, f->detail_bytes, len) || f->edges > FS_EDGES || !inside(f->edge_off, (uint64_t)f->edges * sizeof(FsEdge), len)) return 0;
    if (!inside(f->matte_off, f->matte_bytes, len) || (f->matte_bytes && !f->film) || f->loops >> f->strips) return 0;
    const FsEdge* z = at<FsEdge>(f, f->edge_off);
    for (uint32_t i = 0; i < f->edges; i++) if (!z[i].w || !z[i].h || z[i].x < 0 || z[i].y < 0 || z[i].x + z[i].w > f->w || z[i].y + z[i].h > f->h || !inside(z[i].off, z[i].bytes, len) || ((z[i].with & 0x7FFFFFFFu) >> f->layers)) return 0;
    const FsSheet* s = at<FsSheet>(f, f->sheet_off);
    for (uint32_t i = 0; i < sheets; i++) {
        if (!s[i].w || !s[i].h || s[i].x < 0 || s[i].y < 0 || s[i].x + s[i].w > f->w / 2 || s[i].y + s[i].h > f->h / 2) return 0;
        if (!s[i].count || s[i].count > 64 || !s[i].cols || s[i].cols > s[i].count || (i < f->layers && s[i].count != 1) || !inside(s[i].off, s[i].bytes, len) || s[i].max > (256u << FS_SHARE)) return 0;
    }
    const FsTrack* t = at<FsTrack>(f, f->track_off); const FsKey* k = at<FsKey>(f, f->key_off);
    for (uint32_t i = 0; i < f->tracks; i++) {
        if (!t[i].n || t[i].n > 4 || t[i].ch + t[i].n > FS_CHANNELS || !t[i].count || t[i].count > f->keys || t[i].first > f->keys - t[i].count) return 0;
        for (uint32_t j = t[i].first + 1; j < t[i].first + t[i].count; j++) if (k[j].ms < k[j - 1].ms) return 0;
    }
    for (uint32_t i = 0; i < f->keys; i++) for (int j = 0; j < 4; j++) if (k[i].ms > 600000 || k[i].v[j] < 0 || k[i].v[j] > 64 * FS_ONE) return 0;
    const FsAnim* a = at<FsAnim>(f, f->anim_off);
    for (uint32_t i = 0; i < f->anims; i++) if (a[i].count > f->tracks || a[i].first > f->tracks - a[i].count || !a[i].blend || a[i].ms > 600000) return 0;
    for (auto& v : f->act) for (int16_t x : v) if (x < -1 || x >= (int)f->anims) return 0;
    for (int16_t x : f->step) if (x < 0 || (uint32_t)x + f->steps > f->anims) return 0;
    if (!f->loop_ms || f->loop_count > f->tracks || f->loop_first > f->tracks - f->loop_count || f->rise >= f->tracks || f->fall >= f->tracks || !f->breath_ms || !f->blend || f->film_dim < -1 || f->film_dim >= f->layers || (f->film && !f->film_ms)) return 0;
    for (int32_t v : f->rest) if (v < 0 || v > 64 * FS_ONE) return 0;
    const FsPick* q = at<FsPick>(f, f->pick_off);
    for (uint32_t i = 0; i < f->picks; i++) { if (q[i].item >= FS_ITEMS || q[i].layer >= f->layers) return 0; for (int c = 0; c < 3; c++) if (q[i].on[c] < 0 || q[i].off[c] < 0 || q[i].on[c] > 64 * FS_ONE || q[i].off[c] > 64 * FS_ONE) return 0; }
    const FsGlyph* g = at<FsGlyph>(f, f->glyph_off);
    for (uint32_t i = 0; i < f->glyphs; i++) if (g[i].x + g[i].w > f->atlas_w || g[i].y + g[i].h > f->atlas_h) return 0;
    for (const FsWrite& x : f->write) if (f->glyphs && (!f->font_size || !x.size || !x.line)) return 0;
    const FsTables* b = at<FsTables>(f, f->table_off);
    for (uint32_t v : b->curve) if (v > (1u << 24)) return 0;
    return f;
}

static uint32_t up16(uint32_t v) { return (v + 15) & ~15u; }
// what the unpacked pictures take
static uint64_t picture_bytes(const FsHead* f) {
    uint64_t sum = 0;
    const FsSheet* s = at<FsSheet>(f, f->sheet_off); const FsEdge* z = at<FsEdge>(f, f->edge_off);
    for (uint32_t i = 0; i < (uint32_t)f->layers + f->strips + f->film; i++) sum += up16((uint32_t)s[i].w * s[i].cols * 3) * (uint64_t)s[i].h * ((s[i].count + s[i].cols - 1u) / s[i].cols) + 16;
    if (f->detail_bytes) sum += up16((uint32_t)f->w * f->h);
    for (uint32_t i = 0; i < f->edges; i++) sum += up16((uint32_t)z[i].w * z[i].h);
    if (f->matte_bytes) sum += up16((uint32_t)s[f->layers + f->strips].w * s[f->layers + f->strips].h);
    return sum;
}
static uint64_t whole(uint64_t pics) { return up16(sizeof(FsPlayer)) + pics + up16(sizeof(Work)); }
uint32_t fs_need(const void* file, uint32_t len) {
    const FsHead* f = check(file, len);
    const uint64_t n = f ? whole(picture_bytes(f)) : 0;
    return n < 0x20000000 ? (uint32_t)n : 0;
}

static int32_t calm(const FsPlayer* p, uint32_t c, uint32_t now);

FsPlayer* fs_init(void* mem, uint32_t mem_len, const void* file, uint32_t len, bool still, uint32_t now) {
    static_assert(sizeof(FsPlayer) <= FS_MIN, "FS_MIN");
    FsPlayer* p = (FsPlayer*)mem;
    if (!mem || mem_len < sizeof(FsPlayer)) return 0;
    for (uint32_t i = 0; i < sizeof(FsPlayer); i++) ((volatile uint8_t*)mem)[i] = 0;
    for (auto& c : p->can) c = true;
    p->l1 = "a problem has been detected and kurono"; p->l2 = "has been shut down to prevent damage."; p->text = "";
    p->still = still;
    const FsHead* f = check(file, len);
    if (!f || whole(picture_bytes(f)) > mem_len) return p;
    uint8_t* q = (uint8_t*)mem + up16(sizeof(FsPlayer));
    p->file = (const uint8_t*)file;
    p->sheet = at<FsSheet>(f, f->sheet_off); p->tab = at<FsTables>(f, f->table_off); p->key = at<FsKey>(f, f->key_off);
    p->track = at<FsTrack>(f, f->track_off); p->anim = at<FsAnim>(f, f->anim_off); p->pick = at<FsPick>(f, f->pick_off);
    p->work = q; q += up16(sizeof(Work));
    const uint32_t sheets = (uint32_t)f->layers + f->strips + f->film;
    for (uint32_t i = 0; i < sheets; i++) {
        const FsSheet& s = p->sheet[i];
        const uint32_t w = (uint32_t)s.w * s.cols, h = s.h * ((s.count + s.cols - 1u) / s.cols);
        if (!fs_unpack(p->file + s.off, s.bytes, q, w, h, 3, s.count > 1 ? s.h : 0)) return p;
        p->px[i] = q; q += up16(w * h * 3);
    }
    if (f->detail_bytes) { if (!fs_unpack(p->file + f->detail_off, f->detail_bytes, q, f->w, f->h, 1, 0)) return p; p->detail = q; q += up16((uint32_t)f->w * f->h); }
    if (f->matte_bytes) { const FsSheet& s = p->sheet[f->layers + f->strips]; if (!fs_unpack(p->file + f->matte_off, f->matte_bytes, q, s.w, s.h, 1, 0)) return p; p->matte = q; q += up16((uint32_t)s.w * s.h); }
    p->edge = at<FsEdge>(f, f->edge_off);
    for (uint32_t i = 0; i < f->edges; i++) {
        const FsEdge& e = p->edge[i];
        if (!fs_unpack(p->file + e.off, e.bytes, q, e.w, e.h, 1, 0)) return p;
        p->edge_px[i] = q; q += up16((uint32_t)e.w * e.h);
    }
    for (auto& l : p->mul_level) for (auto& c : l) c = -1;
    p->f = f;
    for (auto& m : p->m) { m.at = m.start = p->ticked = now; m.blend = 1200; m.kind = CALM; }       // it comes up out of the dark
    for (uint32_t i = 0; i < f->strips; i++) p->m[FS_CH_STRIP + i * 2].from = calm(p, FS_CH_STRIP + i * 2, now);       // light rises, things stay where they are
    return p;
}

bool fs_is_plain(const FsPlayer* p) { return !p->f; }
void fs_words(FsPlayer* p, const char* a, const char* b) { p->l1 = a; p->l2 = b; }
void fs_details(FsPlayer* p, const char* t) { p->text = t ? t : ""; }
void fs_can(FsPlayer* p, FsAct a, bool yes) {
    if (a > 0 && a < 5) p->can[a] = yes;
    if (!p->can[p->sel + 1]) for (int i = 0; i < 4; i++) if (p->can[i + 1]) { p->sel = i; break; }
}
int   fs_selected(const FsPlayer* p) { return p->sel; }
FsAct fs_running(const FsPlayer* p) { return p->act; }

// ---- the moving numbers
static int32_t part(int32_t a, int32_t b, uint32_t x) { return a + (int32_t)(((int64_t)b - a) * (int32_t)x / FS_ONE); }
static uint32_t smooth(uint32_t x) { return (uint32_t)(((uint64_t)x * x * (3 * FS_ONE - 2 * x)) / ((uint64_t)FS_ONE * FS_ONE)); }

static int32_t on_track(const FsPlayer* p, uint32_t i, uint32_t n, uint32_t t) {
    const FsTrack& r = p->track[i]; const FsKey* k = p->key + r.first;
    if (t <= k[0].ms) return k[0].v[n];
    for (uint32_t j = 1; j < r.count; j++) if (t < k[j].ms) return part(k[j - 1].v[n], k[j].v[n], (t - k[j - 1].ms) * FS_ONE / (k[j].ms - k[j - 1].ms));
    return k[r.count - 1].v[n];
}
static uint32_t track_ms(const FsPlayer* p, uint32_t i) { const FsTrack& r = p->track[i]; return p->key[r.first + r.count - 1].ms; }

static int32_t calm(const FsPlayer* p, uint32_t c, uint32_t now) {
    const FsHead* f = p->f;
    if (c == FS_CH_TEXT) return p->why ? FS_ONE : 0;
    if (c == FS_CH_FILM) return p->still ? 0 : f->rest[c];
    int32_t v = f->rest[c];
    if (c < FS_CH_STRIP) for (uint32_t i = 0; i < f->picks; i++) if (p->pick[i].layer == c / 3) {
        v = p->pick[i].item == p->sel ? p->pick[i].on[c % 3] : p->pick[i].off[c % 3];
    }
    if (p->still && c >= FS_CH_STRIP && c < FS_CH_FILM && !((c - FS_CH_STRIP) & 1) && (f->loops >> ((c - FS_CH_STRIP) / 2)) & 1) return 0;
    if (!p->still) for (uint32_t i = f->loop_first; i < f->loop_first + f->loop_count; i++) {
        const FsTrack& t = p->track[i];
        if (c >= t.ch && c < (uint32_t)t.ch + t.n) return (int32_t)((int64_t)v * on_track(p, i, c - t.ch, now % f->loop_ms) / FS_ONE);
    }
    return v;
}

int32_t fs_live(const FsPlayer* p, uint32_t c, uint32_t now) {
    if (!p->f || c >= FS_CHANNELS) return 0;
    const Move& m = p->m[c];
    int32_t to = m.from;
    if (m.kind == CALM) to = calm(p, c, now);
    else if (m.kind == NONE) to = 0;
    else if (m.kind == TRACK) to = on_track(p, m.track, m.part, now - m.start);
    else if (m.kind == TEXT) { uint32_t t = now - m.start; to = t < m.track ? 0 : t >= m.track + 300 ? FS_ONE : (int32_t)((t - m.track) * FS_ONE / 300); }
    if (m.breath) {     // the lamp that waits for its turn, on top of whatever this number does
        const uint32_t w = p->tab->wave[(uint64_t)(now % p->f->breath_ms) * 256 / p->f->breath_ms];
        const int32_t b = (int32_t)((int64_t)on_track(p, m.breath - 1, m.part, ~0u) * (p->f->breath_low + (int64_t)p->f->breath_depth * w / FS_ONE) / FS_ONE);
        if (b > to) to = b;
    }
    const uint32_t t = now - m.at;
    if (t >= m.blend) return to;
    uint32_t x = t * FS_ONE / m.blend;
    if (m.shape == SMOOTH) x = smooth(x);
    else if (m.shape != EVEN) x = (uint32_t)on_track(p, m.shape == RISE ? p->f->rise : p->f->fall, 0, t);
    return part(m.from, to, x);
}

// from here on number c runs from the value of this moment to something else
static void aim(FsPlayer* p, uint32_t c, Kind k, uint32_t blend, uint32_t now, uint32_t track = 0, uint32_t n = 0, Shape s = SMOOTH) {
    Move& m = p->m[c];
    m.from = fs_live(p, c, now); m.at = m.start = now; m.blend = blend ? blend : 1; m.kind = k; m.track = track; m.part = (uint8_t)n; m.shape = s; m.breath = 0;
}
static void aim_tracks(FsPlayer* p, const FsAnim& a, Kind k, uint32_t now) {
    for (uint32_t i = a.first; i < a.first + a.count; i++) for (uint32_t n = 0; n < p->track[i].n; n++) aim(p, p->track[i].ch + n, k, a.blend, now, i, n);
}
static void breathe(FsPlayer* p, const FsAnim& a, uint32_t now) {
    for (uint32_t i = a.first; i < a.first + a.count; i++) for (uint32_t n = 0; n < p->track[i].n; n++) {
        const uint32_t c = p->track[i].ch + n; Move& m = p->m[c];
        if (c >= FS_CH_STRIP) continue;
        m.from = fs_live(p, c, now); m.at = now; m.blend = a.blend; m.shape = SMOOTH; m.breath = i + 1; m.part = (uint8_t)n;
    }
}
// strips that run: speed * time, in small steps, so that it does not matter how often a frame is drawn
static void tick(FsPlayer* p, uint32_t now) {
    if (!p->f) return;
    if (now - p->ticked > 20000) p->ticked = now - 20000;
    while (p->ticked != now && p->f->loops) {
        const uint32_t dt = now - p->ticked > 5 ? 5 : now - p->ticked;
        p->ticked += dt;
        for (uint32_t i = 0; i < p->f->strips; i++) if ((p->f->loops >> i) & 1) p->pos[i] = (p->pos[i] + (uint64_t)fs_live(p, FS_CH_STRIP + i * 2, p->ticked) * dt) % ((uint64_t)p->sheet[p->f->layers + i].count * FS_ONE * 1000);
    }
    p->ticked = now;
}
static void play(FsPlayer* p, int kind, uint32_t now) {
    if (!p->f) return;
    int a = p->f->act[p->still][kind];
    // what the animation does not name stays calm; the film and the text are only there in calm light
    for (uint32_t c = 0; c < FS_CHANNELS; c++) aim(p, c, c == FS_CH_FILM || c == FS_CH_TEXT ? NONE : CALM, a >= 0 ? p->anim[a].blend : p->f->blend, now);
    if (a >= 0) aim_tracks(p, p->anim[a], TRACK, now);
}
static void to_calm(FsPlayer* p, uint32_t now) {
    p->act = FS_NONE; p->phase = 0;
    if (p->f) for (uint32_t c = 0; c < FS_CHANNELS; c++) aim(p, c, CALM, p->f->blend, now);
}
static uint32_t length(const FsPlayer* p, int kind) { int a = p->f ? p->f->act[p->still][kind] : -1; return a < 0 ? FS_REGRET + EASE : p->anim[a].ms; }

void fs_key(FsPlayer* p, FsKeyIn k, uint32_t now) {
    tick(p, now);
    if (p->act) {
        // the first half second can be taken back; reading at any time
        if (k == FS_BACK && (p->act == FS_WHAT || (!p->told && now - p->act_at < FS_REGRET))) to_calm(p, now);
        return;
    }
    if (k == FS_UP || k == FS_DOWN) {
        int s = p->sel, d = k == FS_UP ? -1 : 1;
        do s += d; while (s >= 0 && s < 4 && !p->can[s + 1]);
        if (s < 0 || s > 3) return;
        if (p->f) {
            for (uint32_t c = 0; c < FS_CHANNELS; c++) aim(p, c, CALM, p->f->blend, now);
            p->sel = s;
            // the words have their own way: the one that gets brighter comes fast, the other cools slower
            for (uint32_t i = 0; i < p->f->picks; i++) {
                const uint32_t c = p->pick[i].layer * 3u; int32_t more = 0;
                for (uint32_t k = 0; k < 3; k++) more += calm(p, c + k, now) - p->m[c + k].from;
                for (uint32_t k = 0; k < 3; k++) {
                    Move& m = p->m[c + k];
                    m.shape = p->still ? EVEN : more > 0 ? RISE : FALL;
                    m.blend = p->still ? 150 : track_ms(p, more > 0 ? p->f->rise : p->f->fall);
                }
            }
        }
        p->sel = s;
    } else if (k == FS_ENTER && p->can[p->sel + 1]) {
        p->act = (FsAct)(p->sel + 1); p->act_at = now; p->told = false;
        play(p, p->sel, now);
        if (p->act == FS_WHAT && p->f) {
            aim(p, FS_CH_TEXT, TEXT, 1, now, p->still ? 300 : p->f->write[0].from);
        }
        p->why = 0; p->part = p->lit = 0; p->phase = 1;
    }
}
FsAct fs_due(FsPlayer* p, uint32_t now) {
    if (!p->act || p->told || now - p->act_at < FS_REGRET) return FS_NONE;
    p->told = true;
    return p->act;
}
// rebuild: one lamp after another as the work goes on, the next one breathes
static void lamps(FsPlayer* p, uint32_t now) {
    if (p->act != FS_REBUILD || !p->f || p->phase == 3 || now - p->act_at < length(p, FS_A_INTRO)) return;
    const uint32_t n = p->f->steps; const FsAnim* s = p->anim + p->f->step[p->still];
    uint32_t want = p->part * (n + 1) / FS_ONE;
    if (want > n) want = n;
    bool more = p->phase == 1;
    p->phase = 2;
    for (; p->lit < want; p->lit++, more = true) aim_tracks(p, s[p->lit], TRACK, now);
    if (more && p->lit < n && !p->still) breathe(p, s[p->lit], now);
}
void fs_progress(FsPlayer* p, uint32_t part, uint32_t now) { tick(p, now); if (part > p->part) p->part = part > FS_ONE ? FS_ONE : part; lamps(p, now); }
void fs_done(FsPlayer* p, uint32_t now) {
    if (p->act != FS_REBUILD || p->phase == 3) return;
    tick(p, now);
    play(p, FS_A_OUTRO, now); p->phase = 3; p->act_at = now;
}
bool fs_over(const FsPlayer* p, uint32_t now) {
    if (!p->act || p->act == FS_WHAT || (p->act == FS_REBUILD && p->phase != 3)) return false;
    uint32_t ms = length(p, p->act == FS_REBUILD ? FS_A_OUTRO : p->act == FS_RESTORE ? FS_A_RESTORE : FS_A_OFF);
    return now - p->act_at >= (p->act == FS_OFF && ms > 2900 ? 2900 : ms);
}
void fs_failed(FsPlayer* p, const char* why, uint32_t now) { tick(p, now); to_calm(p, now); p->why = why; }

// ---- drawing
static void store(const FsTarget* t, uint8_t* o, uint32_t r, uint32_t g, uint32_t b) {
    if (t->bytes == 4) *(volatile uint32_t*)o = (r << t->r) | (g << t->g) | (b << t->b);
    else if (t->bytes == 3) { uint32_t v = (r << t->r) | (g << t->g) | (b << t->b); o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8); o[2] = (uint8_t)(v >> 16); }
    else *(volatile uint16_t*)o = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

struct View { uint32_t dw, dh; int dx, dy; uint32_t step; };      // step: half size pixels per screen pixel, 16.16
// fill the screen when that cuts off no more than a tenth, else show all of it
static View view_of(const FsPlayer* p, const FsTarget* t) {
    uint32_t w = p->f->w / 2u, h = p->f->h / 2u;
    uint64_t sx = ((uint64_t)w << 16) / t->w, sy = ((uint64_t)h << 16) / t->h, lo = sx < sy ? sx : sy, hi = sx < sy ? sy : sx;
    View v;
    v.step = (uint32_t)(hi * 9 <= lo * 10 ? lo : hi);
    if (!v.step) v.step = 1;
    v.dw = (uint32_t)(((uint64_t)w << 16) / v.step); v.dh = (uint32_t)(((uint64_t)h << 16) / v.step);
    v.dx = ((int)t->w - (int)v.dw) / 2; v.dy = ((int)t->h - (int)v.dh) / 2;
    return v;
}

// one row at half size: sum of the lights, camera curve, film. then as wide as the screen.
static void add(uint32_t* o, const uint8_t* s, const uint32_t (*m)[256], uint32_t n) {
    for (uint32_t x = 0; x < n; x++, s += 3, o += 3) { o[0] += m[0][s[0]]; o[1] += m[1][s[1]]; o[2] += m[2][s[2]]; }
}
struct Pair { const uint8_t *a, *b; uint32_t mix; };        // two pictures of a sheet, row y
static Pair pair_of(const FsSheet& s, const uint8_t* px, uint32_t pos, uint32_t y, bool ring) {
    uint32_t i = pos >> 12, j = i + 1;
    if (i >= s.count) i = ring ? i % s.count : s.count - 1u;
    if (j >= s.count) j = ring ? j % s.count : s.count - 1u;
    const uint32_t line = (uint32_t)s.w * s.cols * 3;
    auto row = [&](uint32_t k) { return px + ((k / s.cols) * s.h + y) * line + (k % s.cols) * s.w * 3; };
    return { row(i), row(j), pos & 4095 };
}
static void make_row(const FsPlayer* p, Work* k, int slot, uint32_t y, uint32_t sw) {
    const FsHead* f = p->f; const FsTables* tab = p->tab; const uint32_t w = f->w / 2;
    uint32_t* a = k->acc;
    for (uint32_t x = 0; x < w * 3; x++) a[x] = 0;
    for (uint32_t i = 0; i < (uint32_t)f->layers + f->strips; i++) {
        const FsSheet& s = p->sheet[i];
        if (y < (uint32_t)s.y || y >= (uint32_t)s.y + s.h || !(p->mul_level[i][0] | p->mul_level[i][1] | p->mul_level[i][2])) continue;
        uint32_t* o = a + s.x * 3;
        if (i < f->layers) { add(o, p->px[i] + (y - s.y) * s.w * 3, p->mul[i], s.w); continue; }
        const uint32_t n = i - f->layers; const bool ring = (f->loops >> n) & 1;
        Pair q = pair_of(s, p->px[i], ring ? (uint32_t)(p->pos[n] / 1000) : (uint32_t)p->now_at[FS_CH_STRIP + n * 2], y - s.y, ring);
        const uint32_t* m = p->mul[i][0];
        for (uint32_t x = 0; x < s.w * 3u; x++) {
            o[x] += (uint32_t)(((uint64_t)m[q.a[x]] * (4096 - q.mix) + (uint64_t)m[q.b[x]] * q.mix) >> 12);
        }
    }
    uint16_t* h = k->half;
    const uint32_t LIM = (128u << FS_SHARE) - 1;
    for (uint32_t x = 0; x < w; x++, a += 3, h += 3) {
        uint32_t c[3] = { a[0] > LIM ? LIM : a[0], a[1] > LIM ? LIM : a[1], a[2] > LIM ? LIM : a[2] };
        uint32_t l = (uint32_t)(((uint64_t)c[0] * 13933 + (uint64_t)c[1] * 46871 + (uint64_t)c[2] * 4732) >> 16);
        if (l < (1u << FS_SHARE) / 10) {
            uint64_t d = tab->dark[fs_log(l)];
            for (int i = 0; i < 3; i++) c[i] = (uint32_t)((c[i] * (65535 - d) + ((l * d) >> 12) * (uint32_t)f->tint[i]) / 65535);
        }
        uint32_t m = c[0] > c[1] ? c[0] : c[1]; if (c[2] > m) m = c[2];
        const uint64_t u = tab->u[fs_log(m)];
        for (int i = 0; i < 3; i++) {
            uint32_t o = tab->t[fs_log(c[i])] + (uint32_t)((c[i] * u) >> FS_SHARE);
            h[i] = tab->out[i][fs_log(o >= (1u << FS_SHARE) ? (1u << FS_SHARE) - 1 : o)];
        }
    }
    if (f->film && p->now_at[FS_CH_FILM] > 0) {
        const uint32_t i = (uint32_t)f->layers + f->strips; const FsSheet& s = p->sheet[i];
        if (y >= (uint32_t)s.y && y < (uint32_t)s.y + s.h) {
            uint32_t e = (uint32_t)p->now_at[FS_CH_FILM] > FS_ONE ? FS_ONE : (uint32_t)p->now_at[FS_CH_FILM], r = y - s.y;
            if (r < f->feather) e = e * (2 * r + 1) / (2u * f->feather);
            Pair q = pair_of(s, p->px[i], p->film_at, r, true);
            h = k->half + s.x * 3;
            uint32_t dim[3];
            for (int c = 0; c < 3; c++) {
                const int32_t z = f->film_dim < 0 ? 0 : f->rest[f->film_dim * 3 + c];
                const int64_t r = z > 0 ? (int64_t)p->now_at[f->film_dim * 3 + c] * FS_ONE / z : FS_ONE, d = FS_ONE - (FS_ONE - r) * f->film_share / FS_ONE;
                dim[c] = d < 0 ? 0 : d > 4 * FS_ONE ? 4 * FS_ONE : (uint32_t)d;
            }
            for (uint32_t x = 0, c = 0; x < s.w * 3u; x++, c = c == 2 ? 0 : c + 1) {
                const uint32_t ke = p->matte ? e * p->matte[r * s.w + x / 3] / 255 : e;
                uint32_t b = (uint32_t)(((uint64_t)(q.a[x] * (4096 - q.mix) + q.b[x] * q.mix) * 257 * dim[c]) >> 24);
                if (b > 65535) b = 65535;
                h[x] = (uint16_t)((h[x] * (uint64_t)(FS_ONE - ke) + b * (uint64_t)ke) >> 12);
            }
        }
    }
    uint16_t* o = k->row[slot];
    for (uint32_t x = 0; x < sw; x++, o += 3) {
        const uint32_t q = k->at[x], n = q & 255;
        const uint16_t* t = k->half + (q >> 8) * 3;
        if (!n) { o[0] = t[0]; o[1] = t[1]; o[2] = t[2]; continue; }
        o[0] = (uint16_t)((t[0] * (256 - n) + t[3] * n) >> 8); o[1] = (uint16_t)((t[1] * (256 - n) + t[4] * n) >> 8); o[2] = (uint16_t)((t[2] * (256 - n) + t[5] * n) >> 8);
    }
    k->row_y[slot] = (int)y;
}

static const uint8_t dither[8][8] = {
    { 0, 192, 48, 240, 12, 204, 60, 252 }, { 128, 64, 176, 112, 140, 76, 188, 124 }, { 32, 224, 16, 208, 44, 236, 28, 220 }, { 160, 96, 144, 80, 172, 108, 156, 92 },
    { 8, 200, 56, 248, 4, 196, 52, 244 }, { 136, 72, 184, 120, 132, 68, 180, 116 }, { 40, 232, 24, 216, 36, 228, 20, 212 }, { 168, 104, 152, 88, 164, 100, 148, 84 } };

static void blend(const FsTarget* t, int x, int y, uint32_t color, uint32_t a) {
    if (x < 0 || y < 0 || x >= (int)t->w || y >= (int)t->h || !a) return;
    uint8_t* o = (uint8_t*)t->pixels + (uint64_t)y * t->stride + (uint64_t)x * t->bytes;
    uint32_t cr = (color >> 16) & 255, cg = (color >> 8) & 255, cb = color & 255, r, g, b;
    if (t->bytes == 2) { uint32_t v = *(volatile uint16_t*)o; r = (v >> 11) << 3; g = ((v >> 5) & 63) << 2; b = (v & 31) << 3; }
    else { uint32_t v = o[0] | ((uint32_t)o[1] << 8) | ((uint32_t)o[2] << 16) | (t->bytes == 4 ? (uint32_t)o[3] << 24 : 0); r = (v >> t->r) & 255; g = (v >> t->g) & 255; b = (v >> t->b) & 255; }
    store(t, o, (r * (255 - a) + cr * a) / 255, (g * (255 - a) + cg * a) / 255, (b * (255 - a) + cb * a) / 255);
}

// the packed font, a word at a time so that it breaks between words. sizes in full size
// pixels; v.step is screen to half size.
static void write_text(const FsPlayer* p, const FsTarget* t, const View& v, const char* s, const FsWrite& to, uint32_t alpha) {
    const FsHead* f = p->f;
    if (!f->glyphs || !alpha) return;
    const uint32_t step = v.step * 2;                                           // full size pixels per screen pixel
    auto px = [&](int64_t full) { return (int)((full << 16) / step); };
    const int64_t k = ((int64_t)to.size << 12) / f->font_size;             // atlas to full size
    const uint32_t back = (uint32_t)(((uint64_t)step << 12) / (uint64_t)k);     // screen to atlas, 16.16
    const FsGlyph* glyph = at<FsGlyph>(f, f->glyph_off); const uint8_t* atlas = p->file + f->atlas_off;
    auto of = [&](uint8_t c) { for (uint32_t i = 0; i < f->glyphs; i++) if (glyph[i].code == c) return &glyph[i]; return (const FsGlyph*)0; };
    const int64_t right = to.box[2] * 16; int64_t x = 0; int32_t y = 0;    // x in 1/16
    while (*s && y + to.line <= to.box[3]) {
        int64_t wide = 0;
        for (const char* e = s; *e && *e != ' ' && *e != '\n'; e++) if (const FsGlyph* g = of((uint8_t)*e)) wide += g->advance * k >> 12;
        if (x && x + wide > right) { x = 0; y += to.line; continue; }
        for (; *s && *s != ' ' && *s != '\n'; s++) {
            const FsGlyph* g = of((uint8_t)*s);
            if (!g) continue;
            const int adv = (int)(g->advance * k >> 12);
            if (x && x + adv > right) { x = 0; y += to.line; if (y + to.line > to.box[3]) return; }
            const int ox = v.dx + px(to.box[0] + ((x + ((g->left * k * 16) >> 12)) >> 4)), oy = v.dy + px(to.box[1] + y + (((f->font_up - g->top) * k) >> 12));
            const int gw = (int)(((uint64_t)g->w << 16) / back) + 1, gh = (int)(((uint64_t)g->h << 16) / back) + 1;
            for (int j = 0; j < gh; j++) for (int i = 0; i < gw; i++) {
                uint32_t sx = (uint32_t)(((uint64_t)i * back) >> 8), sy = (uint32_t)(((uint64_t)j * back) >> 8), ix = sx >> 8, iy = sy >> 8, fx = sx & 255, fy = sy & 255;
                auto a = [&](uint32_t m, uint32_t n) -> uint32_t { return m < g->w && n < g->h ? atlas[(g->y + n) * f->atlas_w + g->x + m] : 0; };
                uint32_t c = (a(ix, iy) * (256 - fx) * (256 - fy) + a(ix + 1, iy) * fx * (256 - fy) + a(ix, iy + 1) * (256 - fx) * fy + a(ix + 1, iy + 1) * fx * fy) >> 16;
                if (c) blend(t, ox + i, oy + j, to.color, c * alpha / FS_ONE);
            }
            x += adv;
        }
        if (*s == '\n') { x = 0; y += to.line; s++; }
        else if (*s == ' ') { const FsGlyph* g = of(' '); x += g ? g->advance * k >> 12 : 0; s++; }
    }
}

// ---- the plain screen
static void plain_text(const FsTarget* t, int x, int y, int sc, const char* s, uint32_t col, int right) {
    int x0 = x;
    for (; *s; s++) {
        if (*s == '\n' || x + 8 * sc > right) { x = x0; y += 20 * sc; if (*s == '\n') continue; }
        const unsigned char* g = vga_font_8x16[(uint8_t)*s];
        for (int j = 0; j < 16 * sc; j++) for (int i = 0; i < 8 * sc; i++) if (g[j / sc] & (0x80 >> (i / sc))) blend(t, x + i, y + j, col, 255);
        x += 8 * sc;
    }
}
static const char* const words[4] = { "Restore", "Rebuild", "What happened", "Shut down" };
static void plain(FsPlayer* p, const FsTarget* t, uint32_t now) {
    uint32_t dim = 255;
    if (p->act == FS_OFF) { uint32_t d = now - p->act_at, all = FS_REGRET + EASE; dim = d >= all ? 0 : 255 - d * 255 / all; }
    for (uint32_t y = 0; y < t->h; y++) { uint8_t* o = (uint8_t*)t->pixels + (uint64_t)y * t->stride; for (uint32_t x = 0; x < t->w; x++, o += t->bytes) store(t, o, 14 * dim / 255, 14 * dim / 255, 20 * dim / 255); }
    if (dim < 8) return;
    auto c = [&](uint32_t v) { return v * dim / 255 * 0x010101u; };
    int sc = t->w >= 3000 ? 3 : t->w >= 1500 ? 2 : 1, x = (int)t->w / 10, r = (int)(t->w - t->w / 10), y = (int)t->h / 5;
    if (p->act == FS_WHAT) { plain_text(t, x, y, sc, p->text, c(210), r); plain_text(t, x, (int)t->h - 60 * sc, sc, "Escape: back", c(140), r); return; }
    plain_text(t, x, y, sc, p->l1, c(230), r); plain_text(t, x, y + 24 * sc, sc, p->l2, c(230), r);
    if (p->why) plain_text(t, x, y + 60 * sc, sc, p->why, c(170), r);
    for (int i = 0; i < 4; i++) {
        int yy = y + (100 + 30 * i) * sc;
        if (i == p->sel) plain_text(t, x - 20 * sc, yy, sc, ">", c(255), r);
        plain_text(t, x, yy, sc, words[i], c(!p->can[i + 1] ? 60 : i == p->sel ? 255 : 130), r);
    }
    if (p->act == FS_RESTORE || p->act == FS_REBUILD) plain_text(t, x, y + 240 * sc, sc, "Working. This can take a moment.", c(200), r);
}

// where screen pixel i lies in a row of n, centre on centre, 24.8
static uint32_t lies(int i, uint32_t step, uint32_t n) {
    const int64_t at = (((int64_t)i * 2 + 1) * step / 2 - 32768) >> 8; const int64_t last = ((int64_t)n - 1) << 8;
    return at < 0 ? 0 : at > last ? (uint32_t)last : (uint32_t)at;
}

void fs_begin(FsPlayer* p, uint32_t now) {
    if (!p->f) return;
    const FsHead* f = p->f;
    tick(p, now);
    lamps(p, now);
    for (uint32_t c = 0; c < FS_CHANNELS; c++) p->now_at[c] = fs_live(p, c, now);
    if (f->film) p->film_at = (uint32_t)((uint64_t)(now % f->film_ms) * p->sheet[f->layers + f->strips].count * 4096 / f->film_ms);
    for (uint32_t i = 0; i < f->edges; i++) {
        int32_t k = 0;
        for (uint32_t c = 0; c < (uint32_t)f->layers * 3; c++) if ((p->edge[i].with >> (c / 3)) & 1 && p->now_at[c] > k) k = p->now_at[c];
        if (p->edge[i].with >> 31 && p->now_at[FS_CH_FILM] > k) k = p->now_at[FS_CH_FILM];
        p->edge_k[i] = k > FS_ONE ? 256 : k / 16;
    }
    for (uint32_t i = 0; i < (uint32_t)f->layers + f->strips; i++) for (uint32_t c = 0; c < 3; c++) {
        int32_t g = i < f->layers ? p->now_at[i * 3 + c] : p->now_at[FS_CH_STRIP + (i - f->layers) * 2 + 1];
        if (g == p->mul_level[i][c]) continue;
        p->mul_level[i][c] = g;
        const uint64_t top = (uint64_t)p->sheet[i].max * (uint32_t)g / FS_ONE;
        for (int b = 0; b < 256; b++) { uint64_t l = (top * p->tab->curve[b]) >> 24; p->mul[i][c][b] = l > (128u << FS_SHARE) - 1 ? (128u << FS_SHARE) - 1 : (uint32_t)l; }
    }
}

void fs_rows(const FsPlayer* p, const FsTarget* t, uint32_t from, uint32_t to, void* work) {
    if (!p->f || t->w > WIDEST) return;
    const FsHead* f = p->f; Work* k = (Work*)work;
    const View v = view_of(p, t);
    const uint32_t hh = f->h / 2, full = v.step * 2;
    const uint32_t flood = p->now_at[FS_CH_FLOOD + 3] > FS_ONE ? FS_ONE : (uint32_t)p->now_at[FS_CH_FLOOD + 3];
    uint32_t fl[3]; for (int i = 0; i < 3; i++) { uint32_t q = (uint32_t)p->now_at[FS_CH_FLOOD + i]; fl[i] = (q > FS_ONE ? FS_ONE : q) * 65535 / FS_ONE * flood; }
    const FsSheet* film = f->film && p->now_at[FS_CH_FILM] > 0 ? &p->sheet[f->layers + f->strips] : 0;
    // on a screen of about half the size the fine map would only add noise
    const bool fine = p->detail && full < (7u << 16) / 4;
    k->row_y[0] = k->row_y[1] = -1;
    for (uint32_t x = 0; x < t->w; x++) { k->at[x] = lies((int)x - v.dx, v.step, f->w / 2); k->fine[x] = lies((int)x - v.dx, full, f->w); }
    const int left = v.dx > 0 ? v.dx : 0, end = v.dx > 0 ? v.dx + (int)v.dw : (int)t->w;
    for (uint32_t y = from; y < to && y < t->h; y++) {
        uint8_t* o = (uint8_t*)t->pixels + (uint64_t)y * t->stride;
        const int py = (int)y - v.dy;
        if (py < 0 || py >= (int)v.dh || flood >= FS_ONE) {
            const bool in = py >= 0 && py < (int)v.dh;      // under a full flood there is nothing to work out
            for (int x = 0; x < (int)t->w; x++, o += t->bytes) {
                uint32_t c[3] = { 0, 0, 0 }, e = dither[y & 7][x & 7];
                if (in && x >= left && x < end) for (int i = 0; i < 3; i++) c[i] = ((fl[i] >> 12) * 255 + e * 256u + 128) >> 16;
                store(t, o, c[0], c[1], c[2]);
            }
            continue;
        }
        const uint32_t q = lies(py, v.step, hh), m = q & 255, a = q >> 8, b = m ? a + 1 : a;
        int sa = k->row_y[0] == (int)a ? 0 : k->row_y[1] == (int)a ? 1 : -1;
        if (sa < 0) { sa = k->row_y[0] == (int)b ? 1 : 0; make_row(p, k, sa, a, t->w); }
        const int sb = a == b ? sa : 1 - sa;
        if (k->row_y[sb] != (int)b) make_row(p, k, sb, b, t->w);
        const uint16_t *s = k->row[sa] + left * 3, *n = k->row[sb] + left * 3; const uint8_t* d = dither[y & 7]; const uint16_t* dt = p->tab->detail;
        if (fine) {     // how much finer this row is: exponents, 1 / 256 of a step of the map
            const uint32_t z = lies(py, full, f->h), my = z & 255;
            const uint8_t *m0 = p->detail + (z >> 8) * f->w, *m1 = my ? m0 + f->w : m0;
            for (int x = left; x < end; x++) {
                const uint32_t w = k->fine[x], i0 = w >> 8, mx = w & 255;
                if (!(mx | my)) { k->ex[x] = m0[i0] * 256; continue; }
                const uint32_t i1 = mx ? i0 + 1 : i0;
                k->ex[x] = (int32_t)(((m0[i0] * (256 - mx) + m0[i1] * mx) * (256 - my) + (m1[i0] * (256 - mx) + m1[i1] * mx) * my) >> 8);
            }
            for (uint32_t i = 0; i < f->edges; i++) {
                const FsEdge& g = p->edge[i]; const int32_t gk = p->edge_k[i];
                if (!gk || (z >> 8) < (uint32_t)g.y || (z >> 8) >= (uint32_t)g.y + g.h) continue;
                const uint8_t *e0 = p->edge_px[i] + ((z >> 8) - g.y) * g.w, *e1 = my && (z >> 8) - g.y + 1 < g.h ? e0 + g.w : e0;
                for (int x = left; x < end; x++) {
                    const uint32_t w = k->fine[x], i0 = (w >> 8) - g.x, mx = w & 255;
                    if ((w >> 8) < (uint32_t)g.x) continue;
                    if (i0 >= g.w) break;
                    const uint32_t i1 = mx && i0 + 1 < g.w ? i0 + 1 : i0;
                    const int32_t v = (mx | my) ? (int32_t)(((e0[i0] * (256 - mx) + e0[i1] * mx) * (256 - my) + (e1[i0] * (256 - mx) + e1[i1] * mx) * my) >> 8) : e0[i0] * 256;
                    k->ex[x] += (v - 128 * 256) * gk / 256;
                }
            }
        }
        uint32_t film_k = 0;
        if (film && a >= (uint32_t)film->y && a < (uint32_t)film->y + film->h) {
            const uint32_t r = a - film->y;
            film_k = p->now_at[FS_CH_FILM] > FS_ONE ? FS_ONE : (uint32_t)p->now_at[FS_CH_FILM];
            if (r < f->feather) film_k = film_k * (2 * r + 1) / (2u * f->feather);
        }
        int x = 0;
        for (; x < left; x++, o += t->bytes) store(t, o, 0, 0, 0);
        for (; x < end; x++, s += 3, n += 3, o += t->bytes) {
            const uint32_t e = d[x & 7] * 256u + 128;
            uint32_t c0 = (s[0] * (256 - m) + n[0] * m) >> 8, c1 = (s[1] * (256 - m) + n[1] * m) >> 8, c2 = (s[2] * (256 - m) + n[2] * m) >> 8;
            if (fine) {
                const int32_t q8 = (k->ex[x] >> 6) + 512;       // 128 of the map is 1024 of the table
                uint32_t g = dt[q8 < 0 ? 0 : q8 > 2047 ? 2047 : q8];
                if (film_k) { const uint32_t h2 = k->fine[x] >> 9; if (h2 >= (uint32_t)film->x && h2 < (uint32_t)film->x + film->w) g = (uint32_t)part((int32_t)g, 1 << 12, p->matte ? film_k * p->matte[(a - film->y) * film->w + h2 - film->x] / 255 : film_k); }
                c0 = (c0 * g) >> 12; c1 = (c1 * g) >> 12; c2 = (c2 * g) >> 12;
                if (c0 > 65535) c0 = 65535;
                if (c1 > 65535) c1 = 65535;
                if (c2 > 65535) c2 = 65535;
            }
            if (flood) { c0 = (c0 * (FS_ONE - flood) + fl[0]) >> 12; c1 = (c1 * (FS_ONE - flood) + fl[1]) >> 12; c2 = (c2 * (FS_ONE - flood) + fl[2]) >> 12; }
            store(t, o, (c0 * 255 + e) >> 16, (c1 * 255 + e) >> 16, (c2 * 255 + e) >> 16);
        }
        for (; x < (int)t->w; x++, o += t->bytes) store(t, o, 0, 0, 0);
    }
}

void fs_end(FsPlayer* p, const FsTarget* t, uint32_t now) {
    if (!p->f || t->w > WIDEST) { plain(p, t, now); return; }
    write_text(p, t, view_of(p, t), p->why ? p->why : p->text, p->f->write[p->why ? 1 : 0], (uint32_t)p->now_at[FS_CH_TEXT]);
}

void fs_frame(FsPlayer* p, const FsTarget* t, uint32_t now) {
    if (!p || !t->pixels || !t->w || !t->h || t->bytes < 2 || t->bytes > 4) return;
    fs_begin(p, now);
    fs_rows(p, t, 0, t->h, p->work);
    fs_end(p, t, now);
}
