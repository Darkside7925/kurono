#include "font.h"
#include "vga_font.h"
#include "emoji.h"
#include "emoji_seq.h"
#include "../drivers/graphics.h"
#include "../kernel/heap.h"
#include "../drivers/serial.h"
// font.cpp is also compiled into the ring-3 kui apps, which do not link the
// kernel's gfx_trace module: keep the trace hooks kernel-only.
#ifndef KUI_BACKEND_WAYLAND
#include "gfx_trace.h"   // kurono.gfxtrace: text draw time + cache misses
#define FONT_TRACE_SCOPE GfxTrace::Scope _ft(GfxTrace::PH_TEXT)
#define FONT_TRACE_MISS() do { if (GfxTrace::On()) GfxTrace::NoteTextMiss(); } while (0)
#else
#define FONT_TRACE_SCOPE
#define FONT_TRACE_MISS() do {} while (0)
#endif

extern "C" int tt_init_from_memory(const unsigned char* data, int size);
extern "C" void tt_free_bitmap(unsigned char* p);
extern "C" int tt_init_face(int face, const unsigned char* data, int size);
extern "C" unsigned char* tt_raster_face(int face, unsigned int codepoint, float pixel_height,
                                         int* w, int* h, int* xoff, int* yoff, int* xadvance_26_6);
extern "C" int tt_kern_face(int face, unsigned int c1, unsigned int c2, float pixel_height);
extern "C" int tt_ascent_face(int face, float pixel_height);
extern "C" int tt_has_glyph(int face, unsigned int codepoint);

static int DrawStringFallback(int x, int y, float pxh, const char* str, uint32_t color);

bool FontTTF::ok = false;
static bool g_loaded[8] = { false, false, false, false, false, false, false, false };
static bool g_active = true;

// coverage contrast curve: stb rasterizes linear coverage with no hinting, which
// reads thin and washed out at ui sizes on a dark theme. lift mid-tones
// (roughly coverage^0.8) so strokes look solid without going pixel-hard.
//
static unsigned char g_gamma[256];
static bool g_gamma_ready = false;
static void build_gamma() {
    for (int i = 0; i < 256; i++) {
        int v = i + (i * (255 - i)) / 340;
        g_gamma[i] = (unsigned char)(v > 255 ? 255 : v);
    }
    g_gamma_ready = true;
}
FontTTF::CacheSlot FontTTF::caches[FontTTF::MAX_CACHE_SLOTS];
int FontTTF::current_cache_index = 0;

static const unsigned int REPLACEMENT_CP = 0xFFFD;

static inline bool size_eq(float a, float b) {
    float d = a - b; if (d < 0) d = -d;
    return d < 0.0625f;
}

// Decode one UTF-8 codepoint starting at *p, advancing p. Returns U+FFFD on
// invalid/overlong/truncated sequences and skips one byte to make progress.
static inline unsigned int utf8_next(const char*& p) {
    unsigned char c0 = (unsigned char)*p;
    if (c0 == 0) return 0;
    if (c0 < 0x80) { p++; return c0; }
    auto cont = [](unsigned char b){ return (b & 0xC0) == 0x80; };
    if ((c0 & 0xE0) == 0xC0) {
        unsigned char c1 = (unsigned char)p[1];
        if (!cont(c1)) { p++; return REPLACEMENT_CP; }
        unsigned int cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
        if (cp < 0x80) { p++; return REPLACEMENT_CP; }
        p += 2; return cp;
    }
    if ((c0 & 0xF0) == 0xE0) {
        unsigned char c1 = (unsigned char)p[1];
        unsigned char c2 = c1 ? (unsigned char)p[2] : 0;
        if (!cont(c1) || !cont(c2)) { p++; return REPLACEMENT_CP; }
        unsigned int cp = ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
        if (cp < 0x800) { p++; return REPLACEMENT_CP; }
        p += 3; return cp;
    }
    if ((c0 & 0xF8) == 0xF0) {
        unsigned char c1 = (unsigned char)p[1];
        unsigned char c2 = c1 ? (unsigned char)p[2] : 0;
        unsigned char c3 = c2 ? (unsigned char)p[3] : 0;
        if (!cont(c1) || !cont(c2) || !cont(c3)) { p++; return REPLACEMENT_CP; }
        unsigned int cp = ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
        if (cp < 0x10000 || cp > 0x10FFFF) { p++; return REPLACEMENT_CP; }
        p += 4; return cp;
    }
    p++; return REPLACEMENT_CP;
}

void FontTTF::EvictSlot(CacheSlot* slot) {
    for (int i = 0; i < ASCII_FAST; i++) {
        if (slot->ascii[i].resident && slot->ascii[i].bitmap) tt_free_bitmap(slot->ascii[i].bitmap);
        slot->ascii[i].bitmap = nullptr;
        slot->ascii[i].valid = false;
        slot->ascii[i].resident = false;
    }
    for (int i = 0; i < HASH_SLOTS; i++) {
        if (slot->hash[i].resident && slot->hash[i].bitmap) tt_free_bitmap(slot->hash[i].bitmap);
        slot->hash[i].bitmap = nullptr;
        slot->hash[i].valid = false;
        slot->hash[i].resident = false;
        slot->hash[i].codepoint = 0;
    }
    slot->lru_clock = 0;
}

void FontTTF::Init(const uint8_t* data, int size) {
    SerialLogger::Log("FontTTF: Init called with size "); SerialLogger::LogDec(size); SerialLogger::Log("\r\n");
    FlushCache();
    g_loaded[0] = tt_init_face(0, data, size) != 0;
    ok = g_loaded[0] && g_active;
    if (g_loaded[0]) SerialLogger::Log("FontTTF: Init OK\r\n");
    else SerialLogger::Log("FontTTF: Init FAILED\r\n");
}

void FontTTF::InitBold(const uint8_t* data, int size) {
    FlushCache();
    g_loaded[1] = tt_init_face(1, data, size) != 0;
    SerialLogger::Log(g_loaded[1] ? "FontTTF: bold face OK\r\n" : "FontTTF: bold face FAILED\r\n");
}

void FontTTF::InitMono(const uint8_t* data, int size) {
    FlushCache();
    g_loaded[2] = tt_init_face(2, data, size) != 0;
    SerialLogger::Log(g_loaded[2] ? "FontTTF: mono face OK\r\n" : "FontTTF: mono face FAILED\r\n");
}

bool FontTTF::Loaded() { return g_loaded[0]; }
bool FontTTF::HasMono() { return g_loaded[2]; }

int FontTTF::DrawMono(int x, int top, float pxh, const char* s, uint32_t color) {
    if (!ok || !s) return DrawStringFallback(x, top, pxh, s, color);
    int face = g_loaded[2] ? 2 : 0;
    return DrawFace(face, x, top + tt_ascent_face(face, pxh), pxh, s, color);
}

int FontTTF::MeasureMono(float pxh, const char* s) {
    if (!ok) return Measure(pxh, s);
    return MeasureFace(g_loaded[2] ? 2 : 0, pxh, s);
}

void FontTTF::SetActive(bool active) {
    g_active = active;
    ok = g_loaded[0] && g_active;
}

void FontTTF::FlushCache() {
    for (int s = 0; s < MAX_CACHE_SLOTS; s++) {
        EvictSlot(&caches[s]);
        caches[s].active = false;
        caches[s].size = 0.0f;
    }
}

FontTTF::CacheSlot* FontTTF::GetCache(float size, int face) {
    if (face > 0 && !g_loaded[face]) face = 0;
    for (int i = 0; i < MAX_CACHE_SLOTS; i++) {
        if (caches[i].active && caches[i].face == face && size_eq(caches[i].size, size)) return &caches[i];
    }
    for (int i = 0; i < MAX_CACHE_SLOTS; i++) {
        if (!caches[i].active) {
            EvictSlot(&caches[i]);
            caches[i].active = true;
            caches[i].size = size;
            caches[i].face = face;
            return &caches[i];
        }
    }
    static int evict_idx = 0;
    int idx = evict_idx;
    evict_idx = (evict_idx + 1) % MAX_CACHE_SLOTS;
    CacheSlot* slot = &caches[idx];
    EvictSlot(slot);
    slot->active = true;
    slot->size = size;
    slot->face = face;
    return slot;
}

// picture side and pen advance. in the mono face a picture is exactly two cells.
void FontTTF::emoji_metrics(CacheSlot* cache, float pxh, int* size, int* adv) {
    int s = (int)(pxh * 1.1f + 0.5f);
    if (s < 8) s = 8;
    if (s > 160) s = 160;
    if (cache->face == 2) {
        int two = (LookupOrLoad(cache, 'M', pxh)->advance * 2 + 32) >> 6;
        if (two >= 8 && s > two) s = two;
        *adv = two >= 8 ? two : s;
    } else *adv = s + 1 + s / 16;
    *size = s;
}

FontTTF::Glyph* FontTTF::LookupOrLoad(CacheSlot* cache, unsigned int cp, float pxh) {
    Glyph* g;
    if (cp < (unsigned)ASCII_FAST) {
        g = &cache->ascii[cp];
    } else {
        unsigned int h = cp * 2654435761u;
        unsigned int idx = h & HASH_MASK;
        unsigned int probe = 0;
        for (;;) {
            Glyph* slot = &cache->hash[idx];
            if (!slot->resident) { g = slot; break; }
            if (slot->codepoint == cp) { g = slot; break; }
            probe++;
            if (probe >= HASH_SLOTS) {
                // table saturated for this size; evict probed entry
                g = slot;
                if (g->bitmap) tt_free_bitmap(g->bitmap);
                g->bitmap = nullptr;
                g->resident = false;
                g->valid = false;
                break;
            }
            idx = (idx + 1) & HASH_MASK;
        }
    }

    if (!g->valid) {
        FONT_TRACE_MISS();   // glyph rasterized this frame
        // advances are 26.6 fixed point so layout keeps sub-pixel precision.
        int gw = 0, gh = 0, xo = 0, yo = 0, ad = 0;
        // a character the face does not have: the terminal's mono face (arrows, box drawing,
        // maths) first, then the fallback fonts of FALLBK.PAK
        int face = cache->face;
        if (cp >= 0x80 && Emoji::Enabled() && !tt_has_glyph(face, cp)) {
            if (face != 2 && g_loaded[2] && tt_has_glyph(2, cp)) face = 2;
            else {
                int fb = Emoji::FallbackFace(cp);
                if (fb >= 0) face = fb;
                else if (fb == -2) {
                    // the font is on its way: an empty place about as wide, not cached
                    static Glyph wait;
                    wait.codepoint = cp;
                    wait.bitmap = nullptr;
                    wait.w = wait.h = wait.xoff = wait.yoff = 0;
                    wait.advance = (int)(pxh * (cp >= 0x2E80 ? 0.95f : 0.55f) * 64.0f);
                    return &wait;
                }
            }
        }
        unsigned char* bmp = tt_raster_face(face, cp, pxh, &gw, &gh, &xo, &yo, &ad);
        if (!bmp && cp != REPLACEMENT_CP && cp != '?' && !tt_has_glyph(face, cp)) {
            // missing-glyph fallback: rasterize '?' and use its advance
            bmp = tt_raster_face(cache->face, '?', pxh, &gw, &gh, &xo, &yo, &ad);
        }
        if (ad <= 0) {
            // last-resort advance so the pen still moves
            ad = (int)(pxh * 0.5f * 64.0f + 0.5f);
        }
        if (bmp) {
            if (!g_gamma_ready) build_gamma();
            for (int k = 0; k < gw * gh; k++) bmp[k] = g_gamma[bmp[k]];
        }
        g->codepoint = cp;
        g->bitmap = bmp;
        g->w = gw; g->h = gh; g->xoff = xo; g->yoff = yo; g->advance = ad;
        g->valid = true;
        g->resident = true;
    }
    g->lru = ++cache->lru_clock;
    return g;
}

// colour emoji

// whether the text at p (its first code point is cp, at least u+00a9 or a keycap base) is drawn as
// a picture. false leaves the path every other character takes.
static bool emoji_at(int face, const char* p, uint32_t cp, Emoji::Hit* h) {
    if (!(EmojiSeq::IsKeycapBase(cp) || EmojiSeq::IsEmoji(cp)) || !Emoji::Enabled()) return false;
    if (!Emoji::Match(p, h)) return false;
    if (!h->text_default || h->entry < 0) return true;
    // a symbol such as a check mark or (c) without fe0f: the text font's form when there is one
    return !(tt_has_glyph(face, cp) || (g_loaded[2] && tt_has_glyph(2, cp)) || Emoji::FallbackFace(cp) != -1);
}
// zero width: variation selectors and joiners left over after a picture or unsupported sequence
static inline bool emoji_skip(uint32_t cp) {
    return cp >= 0x200B && EmojiSeq::IsIgnorable(cp) && Emoji::Enabled();
}

// a premultiplied picture onto the text target, clipped like a glyph
static void blit_picture(const uint32_t* px, int size, int ox, int oy, uint32_t* fbuf, size_t fpitch,
                         int vx0, int vy0, int vx1, int vy1, int fade) {
    int xs = vx0 - ox, xe = vx1 - ox, ys = vy0 - oy, ye = vy1 - oy;
    if (xs < 0) xs = 0;
    if (ys < 0) ys = 0;
    if (xe > size) xe = size;
    if (ye > size) ye = size;
    for (int yy = ys; yy < ye; yy++) {
        const uint32_t* s = px + (size_t)yy * size;
        for (int xx = xs; xx < xe; xx++) {
            uint32_t v = s[xx];
            if (fade < 256)     // premultiplied: every channel scales alike
                v = ((((v >> 8) & 0x00FF00FFu) * fade) & 0xFF00FF00u) | ((((v & 0x00FF00FFu) * fade) >> 8) & 0x00FF00FFu);
            uint32_t a = v >> 24;
            if (!a) continue;
            uint32_t r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF, b = v & 0xFF;
            if (!fbuf) {
                Graphics::BlendPixel(ox + xx, oy + yy, (uint8_t)(a == 255 ? r : r * 255 / a),
                                     (uint8_t)(a == 255 ? g : g * 255 / a), (uint8_t)(a == 255 ? b : b * 255 / a),
                                     (uint8_t)a);
                continue;
            }
            uint32_t* d = fbuf + (size_t)(oy + yy) * fpitch + (size_t)(ox + xx);
            if (a == 255) { *d = v; continue; }
            uint32_t dv = *d, inv = 255u - a;
            uint32_t rr = r + (((dv >> 16) & 0xFF) * inv + 127) / 255;
            uint32_t gg = g + (((dv >> 8) & 0xFF) * inv + 127) / 255;
            uint32_t bb = b + ((dv & 0xFF) * inv + 127) / 255;
            *d = 0xFF000000u | ((rr > 255 ? 255 : rr) << 16) | ((gg > 255 ? 255 : gg) << 8) | (bb > 255 ? 255 : bb);
        }
    }
}

static int DrawStringFallback(int x, int y, float pxh, const char* str, uint32_t color) {
    if (!str) return 0;
    int scale = (int)(pxh / 16.0f + 0.5f);
    if (scale < 1) scale = 1;
    int char_w = 8 * scale;
    int ox = x;
    uint8_t r = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8) & 0xFF;
    uint8_t b = color & 0xFF;

    while (*str) {
        unsigned char c = (unsigned char)*str++;
        if (c >= 0xC2 && Emoji::Enabled()) {
            uint32_t cp = 0;
            Emoji::Hit hit;
            if (EmojiSeq::Decode(str - 1, &cp) > 1 && EmojiSeq::IsEmoji(cp) && Emoji::Match(str - 1, &hit)) {
                int sz = 16 * scale;
                const uint32_t* px = hit.entry >= 0 ? Emoji::Picture(hit.entry, sz, nullptr) : nullptr;
                if (!px) { x += sz; str += hit.bytes - 1; continue; }
                {
                    for (int yy = 0; yy < sz; yy++)
                        for (int xx = 0; xx < sz; xx++) {
                            uint32_t v = px[yy * sz + xx], a = v >> 24;
                            if (a) Graphics::BlendPixel(x + xx, y + yy, (uint8_t)(((v >> 16) & 0xFF) * 255 / a),
                                                        (uint8_t)(((v >> 8) & 0xFF) * 255 / a),
                                                        (uint8_t)((v & 0xFF) * 255 / a), (uint8_t)a);
                        }
                    x += sz;
                    str += hit.bytes - 1;
                    continue;
                }
            }
        }
        const unsigned char* glyph = vga_font_8x16[c];
        if (scale == 1) {
            for (int row = 0; row < 16; row++) {
                unsigned char bits = glyph[row];
                if (!bits) continue;
                if (bits & 0x80) Graphics::BlendPixel(x + 0, y + row, r, g, b, 255);
                if (bits & 0x40) Graphics::BlendPixel(x + 1, y + row, r, g, b, 255);
                if (bits & 0x20) Graphics::BlendPixel(x + 2, y + row, r, g, b, 255);
                if (bits & 0x10) Graphics::BlendPixel(x + 3, y + row, r, g, b, 255);
                if (bits & 0x08) Graphics::BlendPixel(x + 4, y + row, r, g, b, 255);
                if (bits & 0x04) Graphics::BlendPixel(x + 5, y + row, r, g, b, 255);
                if (bits & 0x02) Graphics::BlendPixel(x + 6, y + row, r, g, b, 255);
                if (bits & 0x01) Graphics::BlendPixel(x + 7, y + row, r, g, b, 255);
            }
        } else {
            for (int row = 0; row < 16; row++) {
                unsigned char bits = glyph[row];
                if (!bits) continue;
                for (int col = 0; col < 8; col++) {
                    if (bits & (0x80 >> col)) {
                        Graphics::FillRect(x + col * scale, y + row * scale, scale, scale, color);
                    }
                }
            }
        }
        x += char_w;
    }
    return x - ox;
}

static inline void BlitGlyphRow(int dx0, int dy, const unsigned char* row, int w,
                                uint8_t r, uint8_t g, uint8_t b) {
    int x = 0;
    // 8-wide chunks; the compiler can unroll and hoist invariants.
    for (; x + 8 <= w; x += 8) {
        uint8_t a0 = row[x + 0]; if (a0) Graphics::BlendPixel(dx0 + x + 0, dy, r, g, b, a0);
        uint8_t a1 = row[x + 1]; if (a1) Graphics::BlendPixel(dx0 + x + 1, dy, r, g, b, a1);
        uint8_t a2 = row[x + 2]; if (a2) Graphics::BlendPixel(dx0 + x + 2, dy, r, g, b, a2);
        uint8_t a3 = row[x + 3]; if (a3) Graphics::BlendPixel(dx0 + x + 3, dy, r, g, b, a3);
        uint8_t a4 = row[x + 4]; if (a4) Graphics::BlendPixel(dx0 + x + 4, dy, r, g, b, a4);
        uint8_t a5 = row[x + 5]; if (a5) Graphics::BlendPixel(dx0 + x + 5, dy, r, g, b, a5);
        uint8_t a6 = row[x + 6]; if (a6) Graphics::BlendPixel(dx0 + x + 6, dy, r, g, b, a6);
        uint8_t a7 = row[x + 7]; if (a7) Graphics::BlendPixel(dx0 + x + 7, dy, r, g, b, a7);
    }
    for (; x + 4 <= w; x += 4) {
        uint8_t a0 = row[x + 0]; if (a0) Graphics::BlendPixel(dx0 + x + 0, dy, r, g, b, a0);
        uint8_t a1 = row[x + 1]; if (a1) Graphics::BlendPixel(dx0 + x + 1, dy, r, g, b, a1);
        uint8_t a2 = row[x + 2]; if (a2) Graphics::BlendPixel(dx0 + x + 2, dy, r, g, b, a2);
        uint8_t a3 = row[x + 3]; if (a3) Graphics::BlendPixel(dx0 + x + 3, dy, r, g, b, a3);
    }
    for (; x < w; x++) {
        uint8_t a = row[x];
        if (a) Graphics::BlendPixel(dx0 + x, dy, r, g, b, a);
    }
}

int FontTTF::DrawString(int x, int y, float pxh, const char* s, uint32_t color) {
    if (!ok || !s) {
        return DrawStringFallback(x, y, pxh, s ? s : "", color);
    }
    return DrawFace(0, x, y, pxh, s, color);
}

int FontTTF::DrawPixel(int x, int y, float pxh, const char* s, uint32_t color) {
    return DrawStringFallback(x, y, pxh, s, color);
}

int FontTTF::Ascent(float pxh, bool bold) {
    return tt_ascent_face(bold && g_loaded[1] ? 1 : 0, pxh);
}

bool FontTTF::InitFace(int face, const uint8_t* data, int size) {
    if (face < 3 || face > 7) return false;
    if (g_loaded[face]) return true;
    g_loaded[face] = tt_init_face(face, data, size) != 0;
    return g_loaded[face];
}
bool FontTTF::HasFace(int face) { return face >= 0 && face < 8 && g_loaded[face]; }
int FontTTF::DrawFaceText(int face, int x, int top, float pxh, const char* s, uint32_t color) {
    if (!ok || !s) return DrawStringFallback(x, top, pxh, s ? s : "", color);
    if (!HasFace(face)) face = 0;
    return DrawFace(face, x, top + tt_ascent_face(face, pxh), pxh, s, color);
}
int FontTTF::MeasureFaceText(int face, float pxh, const char* s) {
    if (!ok) return Measure(pxh, s);
    return MeasureFace(HasFace(face) ? face : 0, pxh, s);
}
int FontTTF::AscentFaceText(int face, float pxh) { return tt_ascent_face(HasFace(face) ? face : 0, pxh); }

int FontTTF::DrawText(int x, int top, float pxh, const char* s, uint32_t color, bool bold) {
    if (!ok || !s) return DrawStringFallback(x, top, pxh, s, color);
    int face = bold && g_loaded[1] ? 1 : 0;
    return DrawFace(face, x, top + tt_ascent_face(face, pxh), pxh, s, color);
}

int FontTTF::MeasureText(float pxh, const char* s, bool bold) {
    if (!ok) return Measure(pxh, s);
    return MeasureFace(bold && g_loaded[1] ? 1 : 0, pxh, s);
}

static FontTTF::TargetFn g_target_fn = nullptr;
void FontTTF::SetTarget(TargetFn fn) { g_target_fn = fn; }

void FontTTF::DrawEmoji(int entry, int x, int y, int size) {
    int fade = 256;
    const uint32_t* px = Emoji::Picture(entry, size, &fade);
    if (!px) return;
    int vx0 = -0x40000000, vy0 = -0x40000000, vx1 = 0x40000000, vy1 = 0x40000000;
    uint32_t* fbuf = nullptr;
    size_t fpitch = 0;
    if (g_target_fn) g_target_fn(&fbuf, &fpitch, &vx0, &vy0, &vx1, &vy1);
    blit_picture(px, size, x, y, fbuf, fpitch, vx0, vy0, vx1, vy1, fade);
}
FontTTF::TargetFn FontTTF::Target() { return g_target_fn; }

#ifndef KUI_BACKEND_WAYLAND   // kernel only: the ring-3 apps have no screen buffer
// pixel test: glyph top rows at 12, 13, 13.5 and 14 px, and a scissor that
// starts inside the line matches the unclipped render
bool FontTTF::SelfTest() {
    if (!ok) { SerialLogger::Log("[fonttest] FAIL no face\r\n"); return false; }
    if (Graphics::GetBpp() != 32) { SerialLogger::Log("[fonttest] FAIL not 32bpp\r\n"); return false; }
    const int sw = Graphics::GetWidth(), sh = Graphics::GetHeight();
    const int x0 = 8, y0 = 8, w = 600, h = 54, top = y0 + 4;
    if (sw < x0 + w + 4 || sh < y0 + h + 4) { SerialLogger::Log("[fonttest] FAIL screen too small\r\n"); return false; }
    uint32_t* fb = (uint32_t*)Graphics::GetBuffer();
    uint32_t pitch = Graphics::GetPitch() / 4;
    if (!fb) { SerialLogger::Log("[fonttest] FAIL no buffer\r\n"); return false; }
    uint8_t* save = (uint8_t*)KernelHeap::Alloc((size_t)w * h * 4);
    uint8_t* full = (uint8_t*)KernelHeap::Alloc((size_t)w * h * 4);
    if (!save || !full) { if (save) KernelHeap::Free(save); if (full) KernelHeap::Free(full); return false; }
    for (int y = 0; y < h; y++) memcpy(save + (size_t)y * w * 4, fb + (size_t)(y0 + y) * pitch + x0, (size_t)w * 4);
    const uint32_t bg = 0xFF000000u;
    auto clr = [&]() {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) fb[(size_t)(y0 + y) * pitch + x0 + x] = bg;
    };
    auto lit_top = [&](int top_y) -> int {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) if (fb[(size_t)(y0 + y) * pitch + x0 + x] != bg) return y0 + y;
        return -1;
    };
    const float sizes[4] = { 12.0f, 13.0f, 13.5f, 14.0f };
    const char* msg = "wants to see through your camera.";
    bool okall = true;
    for (int si = 0; si < 4; si++) {
        float pxh = sizes[si];
        clr();
        FontTTF::DrawText(x0 + 4, top, pxh, "H", 0xFFFFFFFFu, false);
        int htop = lit_top(top);
        bool hok = (htop == top + 2);
        clr();
        FontTTF::DrawText(x0 + 4, top, pxh, msg, 0xFFFFFFFFu, false);
        int mtop = lit_top(top);
        bool mok = (mtop == top + 2);
        for (int y = 0; y < h; y++) memcpy(full + (size_t)y * w * 4, fb + (size_t)(y0 + y) * pitch + x0, (size_t)w * 4);
        bool clipok = true;
        for (int dy = 1; dy <= 6 && clipok; dy++) {
            clr();
            Graphics::SetScissor(x0, top + dy, w, 40);
            FontTTF::DrawText(x0 + 4, top, pxh, msg, 0xFFFFFFFFu, false);
            Graphics::ClearScissor();
            for (int y = 0; y < h && clipok; y++) {
                for (int x = 0; x < w; x++) {
                    uint32_t got = fb[(size_t)(y0 + y) * pitch + x0 + x];
                    uint32_t exp = (y0 + y >= top + dy && y0 + y < top + dy + 40) ? ((uint32_t*)full)[(size_t)y * w + x] : bg;
                    if (got != exp) { clipok = false; break; }
                }
            }
        }
        bool pass = hok && mok && clipok;
        okall = okall && pass;
        SerialLogger::Log("[fonttest] "); SerialLogger::LogDec((int)(pxh * 10.0f));
        SerialLogger::Log(" px: H_top="); SerialLogger::LogDec(htop - top);
        SerialLogger::Log(" text_top="); SerialLogger::LogDec(mtop - top);
        SerialLogger::Log(clipok ? " clip=ok" : " clip=FAIL");
        SerialLogger::Log(pass ? " PASS\r\n" : " FAIL\r\n");
    }
    for (int y = 0; y < h; y++) memcpy(fb + (size_t)(y0 + y) * pitch + x0, save + (size_t)y * w * 4, (size_t)w * 4);
    KernelHeap::Free(save);
    KernelHeap::Free(full);
    Graphics::MarkFullScreenDirty();
    Graphics::MarkUIDirty();
    SerialLogger::Log(okall ? "[fonttest] ALL PASS\r\n" : "[fonttest] FAILED\r\n");
    return okall;
}
#endif

static FontTTF::RecordFn g_record_fn = nullptr;
void FontTTF::SetRecorder(RecordFn fn) { g_record_fn = fn; }

int FontTTF::DrawFace(int face, int x, int y, float pxh, const char* s, uint32_t color) {
    if (g_record_fn) {
        int w = MeasureFace(face, pxh, s);
        if (g_record_fn(face, x, y, pxh, s, color, w)) return w;
    }
    FONT_TRACE_SCOPE;   // text/font time
    CacheSlot* cache = GetCache(pxh, face);
    const uint8_t r = (color >> 16) & 0xFF;
    const uint8_t g = (color >> 8) & 0xFF;
    const uint8_t b = color & 0xFF;
    const int startx = x;
    int pen26 = x * 64;
    const int peny = y;
    // the visible box is the active clip within the screen. clipped text blends only
    // the visible part, so pixels that would be thrown away are never blended. the
    // kernel compositor sets a target. ring-3 programs keep the path that blends every
    // pixel.
    int vx0 = -0x40000000, vy0 = -0x40000000, vx1 = 0x40000000, vy1 = 0x40000000;
    uint32_t* fbuf = nullptr;
    size_t fpitch = 0;
    if (g_target_fn) g_target_fn(&fbuf, &fpitch, &vx0, &vy0, &vx1, &vy1);
    const uint32_t src_rgb = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;

    unsigned int prev_cp = 0;
    const char* p = s;
    while (*p) {
        // ASCII printable fast path: skip UTF-8 decode entirely.
        unsigned int cp;
        unsigned char c0 = (unsigned char)*p;
        const char* at = p;
        if (c0 >= 0x20 && c0 <= 0x7E) { cp = c0; p++; }
        else if (c0 < 0x80) { cp = c0; p++; }
        else { cp = utf8_next(p); }
        if (cp == 0) break;

        // ascii costs one extra compare: only a digit, # or * before e2../ef.. can be a keycap
        if (cp >= 0xA9 || (c0 < 0x80 && (unsigned char)*p >= 0xE2 && EmojiSeq::IsKeycapBase(cp))) {
            Emoji::Hit hit;
            if (emoji_at(cache->face, at, cp, &hit)) {
                int size, adv;
                emoji_metrics(cache, pxh, &size, &adv);
                int fade = 256;
                const uint32_t* px = hit.entry >= 0 ? Emoji::Picture(hit.entry, size, &fade) : nullptr;
                if (px) {                      // else the place stays empty until it has been read
                    const int ex = ((pen26 + 32) >> 6) + (adv - size) / 2;
                    blit_picture(px, size, ex, peny - (size * 13 + 8) / 16, fbuf, fpitch, vx0, vy0, vx1, vy1, fade);
                }
                pen26 += adv * 64;
                p = at + hit.bytes;
                prev_cp = 0;
                continue;
            }
            if (emoji_skip(cp)) continue;
        }

        Glyph* gl = LookupOrLoad(cache, cp, pxh);

        if (prev_cp) pen26 += tt_kern_face(cache->face, prev_cp, cp, pxh);

        if (gl->bitmap && gl->w > 0 && gl->h > 0) {
            const int ox = ((pen26 + 32) >> 6) + gl->xoff;
            const int oy = peny + gl->yoff;
            const int gw = gl->w;
            const int gh = gl->h;
            const unsigned char* __restrict bm = gl->bitmap;
            int xs = vx0 - ox, xe = vx1 - ox, ys = vy0 - oy, ye = vy1 - oy;
            if (xs < 0) xs = 0;
            if (ys < 0) ys = 0;
            if (xe > gw) xe = gw;
            if (ye > gh) ye = gh;
            if (xs < xe && ys < ye) {
                if (!Graphics::ClipRegionIntersects(ox + xs, oy + ys, xe - xs, ye - ys)) {
                    pen26 += gl->advance; prev_cp = cp; continue;
                }
                for (int yy = ys; yy < ye; yy++) {
                    const unsigned char* row = bm + (size_t)yy * gw;
                    if (!fbuf) { BlitGlyphRow(ox + xs, oy + yy, row + xs, xe - xs, r, g, b); continue; }
                    uint32_t* d = fbuf + (size_t)(oy + yy) * fpitch + (size_t)ox;
                    for (int xx = xs; xx < xe; xx++) {
                        uint32_t a = row[xx];
                        if (!a) continue;
                        if (!Graphics::ClipRegionHit(ox + xx, oy + yy)) continue;
                        if (a == 255) { d[xx] = 0xFF000000u | src_rgb; continue; }
                        // Graphics::BlendColors, exactly
                        uint32_t dv = d[xx], inv = 255u - a;
                        uint32_t rr = (((src_rgb >> 16) & 0xFFu) * a + ((dv >> 16) & 0xFFu) * inv + 127u) / 255u;
                        uint32_t gg = (((src_rgb >> 8) & 0xFFu) * a + ((dv >> 8) & 0xFFu) * inv + 127u) / 255u;
                        uint32_t bb = ((src_rgb & 0xFFu) * a + (dv & 0xFFu) * inv + 127u) / 255u;
                        d[xx] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
                    }
                }
            }
        }

        pen26 += gl->advance;
        prev_cp = cp;
    }
    return ((pen26 + 32) >> 6) - startx;
}

void FontTTF::DrawStringCenter(int cx, int y, float pxh, const char* s, uint32_t color) {
    int w = Measure(pxh, s);
    DrawString(cx - w / 2, y, pxh, s, color);
}

int FontTTF::Measure(float pxh, const char* s) {
    if (!s) return 0;
    if (!ok) {
        int scale = (int)(pxh / 16.0f + 0.5f);
        if (scale < 1) scale = 1;
        int w = 0;
        while (*s++) w += 8 * scale;
        return w;
    }

    return MeasureFace(0, pxh, s);
}

int FontTTF::MeasureFace(int face, float pxh, const char* s) {
    if (!s) return 0;
    CacheSlot* cache = GetCache(pxh, face);
    int pen26 = 0;
    unsigned int prev_cp = 0;
    const char* p = s;
    while (*p) {
        unsigned int cp;
        unsigned char c0 = (unsigned char)*p;
        const char* at = p;
        if (c0 < 0x80) { cp = c0; p++; }
        else { cp = utf8_next(p); }
        if (cp == 0) break;

        if (cp >= 0xA9 || (c0 < 0x80 && (unsigned char)*p >= 0xE2 && EmojiSeq::IsKeycapBase(cp))) {
            Emoji::Hit hit;
            if (emoji_at(cache->face, at, cp, &hit)) {
                int size, adv;
                emoji_metrics(cache, pxh, &size, &adv);
                pen26 += adv * 64;
                p = at + hit.bytes;
                prev_cp = 0;
                continue;
            }
            if (emoji_skip(cp)) continue;
        }

        Glyph* gl = LookupOrLoad(cache, cp, pxh);
        if (prev_cp) pen26 += tt_kern_face(cache->face, prev_cp, cp, pxh);
        pen26 += gl->advance;
        prev_cp = cp;
    }
    return (pen26 + 32) >> 6;
}
