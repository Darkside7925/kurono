#pragma once
#include "hv.h"
#ifndef HV_HOST
#include "../security/kcrypto.h"
#else
namespace KCrypto { void Wipe(void* p, uint32_t n); }
#endif
// the hypervisor's own questions and tiles: keyboard and Ctrl+Alt+Del, word and rescue
// code, the sequence of tiles, the drawing and the moving glass.

// ---- keys
#define HV_K_THREE 0x1FFu               // Ctrl+Alt+Del. other keys: their code, + 0x80 for those with E0
#define HV_K_ESC   0x01u
#define HV_K_ENTER 0x1Cu                // both enters
#define HV_K_F2    0x3Cu
#define HV_K_F3    0x3Du
#define HV_K_F4    0x3Eu
#define HV_K_UP    0xC8u
#define HV_K_DOWN  0xD0u
uint32_t hv_key();                      // the next key that went down, 0 = none
bool hv_key_held(uint32_t n);
bool hv_caps();
void hv_keys_ask(bool on);

struct HvLine { char t[64]; uint32_t n; };
bool hv_type(HvLine* l, uint32_t k, uint32_t most);     // true: the key was a letter or backspace
char hv_letter(uint32_t k);
const char* hv_layout_name();
extern const uint32_t hv_layouts;       // how many there are

// ---- the record (hv_record.cpp)
struct HvSecret {
    bool     have_key, chip;            // the loader gave a key; it came out of the tpm
    bool     word, pass, code;          // which of them there are
    bool     fresh;                     // kurono has not put the newest one on the disk yet
    uint64_t opened;                    // the rescue code was right: until this tsc the next password is taken without the old one
    char     text[24];                  // the word
    uint32_t layout, spares;            // the keyboard it was typed on; HV_SPARE_*
    bool     lost;                      // there was a record, it does not open
    uint32_t wrong; uint64_t wait;      // wrong tries, no more before this tsc
};
extern HvSecret g_secret;
void hv_keep_word(const HvLine& l);
void hv_keep_spares(uint32_t bits);
void hv_new_code(char out[24]);         // "K7QM 4XTR ...": kept as a check value only
bool hv_right_password(const HvLine& l);
bool hv_right_code(const HvLine& l);
uint32_t hv_wait_left();                // seconds
const char* hv_say_wait();
uint64_t hv_ticks(uint64_t ms);
void hv_speed(uint32_t i, uint64_t since);       // HV_COUNT_SPEED
uint32_t hv_now();                      // ms, runs on while kurono stands still

// ---- tiles (hv_ask.cpp drives them)
struct HvTile { int h /* 0: a panel */; void (*draw)(); const HvTile* (*key)(uint32_t k); };     // key: -> the tile to show next, itself, or 0 = over
extern const HvTile hv_tile_asked, hv_tile_answer, hv_tile_nobody, hv_tile_old, hv_tile_help, hv_tile_word, hv_tile_code, hv_tile_spares, hv_tile_ok;
struct HvTalk {
    uint32_t what; char detail[104];    // the question
    HvLine   line;                      // what is being typed
    char     code[24];                  // the rescue code while it is shown
    const char* note; bool bad;         // the small line below the field
    uint32_t tries, row;
    bool     setup, change, rescue;     // the three tiles; the way to change it all; the question is for the code
    uint64_t said;                      // HV_SAID_*
};
extern HvTalk g_talk;
void hv_no(const char* why);            // a red note

// ---- drawing. places and sizes are in points on a tile HV_TILE_W wide
#define HV_TILE_W 620
#define HV_TILE_H 484                   // the highest
#define HV_M 46                         // margin
#define INK   0x13222C
#define SOFT  0x3F525E
#define RED   0x8A2F25
#define BLUE  0x1F6F8F
enum { HV_SMALL, HV_MID, HV_BIG, HV_P18, HV_P14, HV_P14B, HV_P13, HV_P12B, HV_P12, HV_FONTS };
// pixels: the drawn area with its margin, the tile in it; pct: a point in hundredths of a pixel; clip: nothing below; ink: how strong, of 256
struct HvArea { HvScreen s; int k, pct, w, h, tw, th, clip; uint32_t ink, *under, *tile; bool open; };
extern HvArea g_area;
#define HV_EDGE 28                      // points around the tile for its shadow
bool hv_draw_open();                    // false: no picture memory it may use
void hv_draw_begin(int h);              // an empty tile that high
void hv_draw_close(bool at_once);
int  hv_text(int x, int y, int width, const char* s, uint32_t color, int font, int lines);   // y = top. -> top of the next line
int  hv_text_w(const char* s, int font);
void hv_box(int x, int y, int w, int h, int radius, uint32_t color, uint32_t opacity);       // of 256
void hv_well(int x, int y, int w, int h, int radius);
void hv_button(int right, int y, const char* label, const char* key, bool main);             // -> grows to the left
int  hv_head(const char* title, const char* body);                                           // -> y below
void hv_field(int y, const HvLine& l, bool hide);
void hv_note(int y, const char* otherwise);
void hv_layout_line(int y);     // y: of the buttons beside it
static inline uint32_t hv_mix(uint32_t a, uint32_t b, uint32_t k) {     // k of 256 of b
    const uint32_t rb = (((a & 0xFF00FF) * (256 - k) + (b & 0xFF00FF) * k) >> 8) & 0xFF00FF;
    return rb | ((((a >> 8 & 0xFF00FF) * (256 - k) + (b >> 8 & 0xFF00FF) * k)) & 0xFF00FF00);      // the top byte too: how much is covered
}
int hv_edge(int x, int y, int x0, int y0, int w, int h, int r);         // distance to a round box in 1/16 pixels
static inline uint32_t hv_cover(int d) { return d <= -8 ? 256 : d >= 8 ? 0 : (uint32_t)(8 - d) * 16; }

// ---- the panel of a question. a tile_*.cpp says what is in it, hv_look.cpp how it looks and moves
struct HvPanel {
    const char *title, *says, *small, *label;       // small: a line under it; then says are kurono's words
    struct { const char *text, *key; bool main; } b[3];     // from the right
    int room; bool hide;                            // below: 1 the three keys, 2 a line to type in, 3 only the word
};
extern HvPanel g_panel;
enum { HV_L_OPEN, HV_L_FRAME, HV_L_PAGE, HV_L_NO, HV_L_CLOSE, HV_L_LEAVE, HV_L_GONE };     // page: before g_panel changes; leave: the tiles come; gone: at once
bool hv_look(uint32_t what);            // keeps kurono's registers
bool hv_look_do(uint32_t what);

// ---- who draws
void hv_pool_start(void (*fn)(uint32_t band, uint32_t who), uint32_t bands, uint32_t most);       // who: 0 the asking cpu, below most
bool hv_pool_one(uint32_t who);
void hv_pool_help(uint32_t who);
bool hv_pool_over();                    // all are taken
void hv_pool_end();
uint32_t hv_even_beat();

// ---- the water
enum { HV_W_BEGIN, HV_W_FRAME, HV_W_POUR, HV_W_WRITE, HV_W_KEY, HV_W_NO, HV_W_END, HV_W_BLACK };      // pour: the next tile comes, write: its writing
void hv_water(uint32_t what, int h = 0, int w = 0);     // keeps kurono's registers
void hv_water_do(uint32_t what, int h, int w);

