#pragma once
#include <stdint.h>
// the packed file of one place: light layers (pic.h), their timelines, the tables of the
// camera curve, a font. written by tools/faultscreen/pack.py from the artist's scene.json,
// read by player.cpp. little endian, every offset from the start of the file.

#define FS_MAGIC   0x3153464Bu      // "KFS1"
#define FS_VERSION 6u
#define FS_ONE     4096             // 1.0 of gains, weights and strip positions
#define FS_LAYERS  16
#define FS_STRIPS  4
#define FS_ITEMS   4
#define FS_EDGES   8
#define FS_SHARE   20               // light: 1.0 = 1 << 20

// everything that can move is one of these numbers
#define FS_CH_STRIP (FS_LAYERS * 3)                 // position (of a loop: speed, pictures a second), gain
#define FS_CH_FILM  (FS_CH_STRIP + FS_STRIPS * 2)
#define FS_CH_FLOOD (FS_CH_FILM + 1)                // red, green, blue, strength
#define FS_CH_TEXT  (FS_CH_FLOOD + 4)
#define FS_CHANNELS (FS_CH_TEXT + 1)

// the tables over light are indexed by its size: 8 bits after the leading one
#define FS_LOG      5632u
#define FS_LOG_ONE  3584u           // enough for values up to 1.0
static inline uint32_t fs_log(uint32_t v) {
    if (v < 256) return v;
    uint32_t e = 23u - (uint32_t)__builtin_clz(v);
    return e * 256 + (v >> e);
}

struct FsKey   { uint32_t ms; int32_t v[4]; };
struct FsTrack { uint16_t ch, n; uint32_t first, count; };          // n numbers from channel ch on
struct FsAnim  { uint32_t ms, blend, first, count; };               // tracks
struct FsSheet {                                                     // a layer, a strip or a film
    int16_t  x, y; uint16_t w, h, count, cols;                      // of one picture, in half size pixels
    uint32_t off, bytes, max;                                        // max: light of byte 255
};
struct FsEdge  { int16_t x, y; uint16_t w, h; uint32_t off, bytes, with; };     // fine map of a part, counts as much as these layers shine; bit 31: as the film
struct FsPick  { uint8_t item, layer; uint16_t pad; int32_t on[3], off[3]; };
struct FsGlyph { uint16_t code; int16_t left, top, advance; uint16_t x, y, w, h; };     // advance in 1/16 pixel
struct FsWrite { int16_t box[4]; uint16_t size, line; uint32_t color, from; };           // full size pixels; from: ms
enum { FS_A_RESTORE, FS_A_INTRO, FS_A_WHAT, FS_A_OFF, FS_A_OUTRO, FS_A_KINDS };         // the first four in the order of the choices

struct FsHead {
    uint32_t magic, version, bytes;
    uint8_t  sha[32];                       // of everything after this field
    uint16_t w, h;                          // full size; the layers are half of it
    uint8_t  layers, strips, film, picks;   // film: 0 or 1
    char     place[12];
    uint32_t sheet_off;                     // layers, then strips, then the film
    uint32_t detail_off, detail_bytes;      // 0 = none
    uint32_t edge_off, edges;
    uint32_t matte_off, matte_bytes;        // where the film counts, one channel, its size
    uint32_t loops;                         // bit per strip: runs round and round
    uint32_t pick_off, key_off, keys, track_off, tracks, anim_off, anims;
    int16_t  act[2][FS_A_KINDS];            // [1]: the calm version; -1 = none
    int16_t  step[2]; uint16_t steps, feather;
    uint32_t loop_ms, loop_first, loop_count, film_ms;          // calm: tracks of factors
    int32_t  rest[FS_CHANNELS];             // calm: resting values
    uint32_t rise, fall;                    // two tracks of one number
    uint32_t blend;                         // of every way back to calm, ms
    int32_t  film_dim, film_share;          // the film darkens with this layer; -1 = no
    int32_t  breath_low, breath_depth; uint32_t breath_ms;
    FsWrite  write[2];                      // the details; one line in calm light
    int32_t  tint[3];
    uint32_t table_off;                     // FsTables
    uint32_t glyph_off, glyphs, atlas_off; uint16_t atlas_w, atlas_h, font_size, font_up;
};
struct FsTables {
    uint32_t curve[256];                    // byte to light, max = 1.0, 1 << 24
    uint32_t t[FS_LOG];                     // .55 T(x), 1 << 20
    uint32_t u[FS_LOG];                     // .45 T(x) / x, 1 << 20
    uint16_t dark[FS_LOG_ONE];              // the shadow's share, 65535 = 1
    uint16_t out[3][FS_LOG_ONE];            // lift and srgb, 65535 = 1
    uint16_t detail[2048];                  // 2 ^ ((i - 1024) / 256), 1 << 12
    uint16_t wave[256];                     // .5 - .5 cos, FS_ONE = 1
};
