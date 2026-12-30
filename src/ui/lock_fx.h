#pragma once
#include "../kernel/types.h"

// the lock screen toolkit: settings, red hat display text, anti-aliased shapes and
// the background. it draws into a 32 bpp target set once per frame, and falls back
// to the ordinary graphics path if there is none.

namespace LockFX {

// settings: /etc/kurono/lockscreen.conf
enum BgMode   { BG_SMOKE = 0, BG_COLOR = 1, BG_IMAGE = 2 };
enum FillMode { FILL_FILL = 0, FILL_FIT = 1, FILL_STRETCH = 2, FILL_CENTER = 3, FILL_TILE = 4 };
enum Anchor   { A_TOP_LEFT, A_TOP_CENTER, A_TOP_RIGHT, A_CENTER_LEFT, A_CENTER,
                A_CENTER_RIGHT, A_BOTTOM_LEFT, A_BOTTOM_CENTER, A_BOTTOM_RIGHT };
enum LoginPos { LOGIN_CENTER = 0, LOGIN_LEFT = 1, LOGIN_RIGHT = 2 };

struct Config {
    int      bg_mode;            // BgMode
    uint32_t bg_color;           // solid colour mode, also the image letterbox
    char     bg_image[128];      // image mode
    int      fill;               // FillMode
    int      lock_blur;          // 0..64 behind the clock
    int      login_blur;         // 0..64 behind the sign-in
    int      dim;                // 0..90 percent
    int      smoke_speed;        // 0..400 percent
    uint32_t smoke_tint;         // the light end of the smoke
    uint32_t smoke_base;         // the dark end of the smoke
    bool     clock_show;
    int      clock_pos;          // Anchor
    bool     clock_24h;
    bool     clock_seconds;
    int      clock_size;         // px at 1080 lines
    bool     date_show;
    char     date_format[40];    // dddd ddd dd d MMMM MMM MM M yyyy yy
    int      date_size;
    int      login_pos;          // LoginPos
    uint32_t accent;             // pill / button tint
    bool     user_accent;        // tint with the account's own colour instead
    bool     animations;
    int      anim_speed;         // 25..400 percent
    char     hint[40];           // the lock screen prompt
    bool     signature;          // "Kurono, a product of Amanaric"
};

void        Defaults(Config& c);
// reads the file (writes a documented default when it is missing). any bad or
// missing value keeps its default.
void        LoadConfig(Config& c);
const char* ConfigPath();
// the "lock.*" keys the settings page keeps in ui.conf (applied by LoadConfig).
void        ApplyUiOverrides(Config& c);
const char* ExampleConfig();
// one key = value write (the settings page); persists the file.
bool        SetKey(const char* key, const char* value);

// draw target
// the 32 bpp frame being composed; null buffer = fallback path.
void SetTarget(uint32_t* buf, int pitch_px, int w, int h);
uint32_t* TargetBuf();
// an optional clip inside the target (used by the wizard step slide).
void SetClip(int x0, int y0, int x1, int y1);
void ResetClip();

// text
enum Face { F_BLACK = 0, F_BOLD = 1, F_SEMI = 2, F_MEDIUM = 3 };
void TextInit();
// x is the pen start, y the baseline. alpha 0..255 multiplies the colour's.
int  Text(int face, int x, int y, float px, const char* s, uint32_t rgb, int alpha);
int  TextCenter(int face, int cx, int y, float px, const char* s, uint32_t rgb, int alpha);
int  Measure(int face, float px, const char* s);
int  Ascent(int face, float px);

// shapes, anti-aliased, alpha 0..255
void Round(float x, float y, float w, float h, float r, uint32_t rgb, int alpha);
void RoundOutline(float x, float y, float w, float h, float r, float t, uint32_t rgb, int alpha);
void Circle(float cx, float cy, float r, uint32_t rgb, int alpha);
void Ring(float cx, float cy, float r, float t, uint32_t rgb, int alpha);
// a capsule from (x0,y0) to (x1,y1), t thick: icon strokes.
void Line(float x0, float y0, float x1, float y1, float t, uint32_t rgb, int alpha);
// an arc of a ring from a0 to a1 (radians, 0 = right, clockwise on screen).
void Arc(float cx, float cy, float r, float t, float a0, float a1, uint32_t rgb, int alpha);
// a whole-target scrim (fade to black etc).
void Scrim(uint32_t rgb, int alpha);
// a circular image (the avatar): src is w*h 0x00RRGGBB, drawn into the circle.
void ImageCircle(const uint32_t* src, int sw, int sh, float cx, float cy, float r, int alpha);

// background
// (re)build for this screen and config. false = no ram: callers draw a plain
// colour, the sign-in still works.
bool BgInit(const Config& c, int w, int h, bool themed = false);
void BgFree();
// advance the smoke clock and refresh a slice of the cached frame. blur01 is
// the softness (0 = sharp sign-in, 1 = the soft lock screen). slices: how many
// frames one full refresh may take. returns true when pixels changed.
bool BgTick(uint64_t now_ms, float blur01, int slices);
// copy the cached background into the target.
void BgBlit();
// the cached frame, for the entry overlay (stays valid until BgFree).
const uint32_t* BgPixels();
// deterministic frame for the gfx oracle.
void BgRenderAt(uint64_t t_ms, float blur01);
// average colour of the background (fallback, letterbox).
uint32_t BgAverage();

// decode an image file into 0x00RRGGBB (avatar / custom background)
uint32_t* LoadImage(const char* path, int* w, int* h);
void      FreeImage(uint32_t* px, int w, int h);

}

// end of file.
