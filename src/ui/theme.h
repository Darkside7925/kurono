#pragma once
#include "../kernel/types.h"

//  kurono themes: the contract between the shell and a theme. a theme is data only
//  (/system/themes/<id>.theme, key=value). ui.theme picks one; "kurono" (the default)
//  is the old look and Active() is false for it, so every themed path must keep the
//  old code when !Active(). ui.style=classic also means !Active().

namespace Theme {

enum class Title    : uint8_t { Left, Center, Tab, Rail };
enum class Controls : uint8_t { Right, Left };
enum class Glyphs   : uint8_t { Line, Dots, Squares, Words };
enum class Focus    : uint8_t { Seam, Underline, Fill, Frame, Dot, Line };
enum class Bar      : uint8_t { Strip, Islands, Words, Bottom, None };
enum class Dock     : uint8_t { Pill, Shelf, Rail, Bare, Tray };
enum class Edge     : uint8_t { Bottom, Left, Right };
enum class Icons    : uint8_t { Gradient, Flat, Line, Stamp, Block };
enum class Depth    : uint8_t { Soft, Hard, Hairline, Wide, Outline };
enum class Center   : uint8_t { Tiles, Rows, Dials };            // control center
enum class Toast    : uint8_t { TopRight, BottomRight, TopCenter };
enum class Launcher : uint8_t { Bar, Sheet, Side };
enum class Lock     : uint8_t { Center, Corner, Split };
enum class Open     : uint8_t { Dock, Rise, Stamp, Fade };
enum class Switch   : uint8_t { Wipe, Bloom, Blinds, Cut };

// the eight app colour slots of a theme's "icons.apps".
enum AppSlot { APP_FILES = 0, APP_TERM, APP_SET, APP_CALC, APP_WEB, APP_CLOCK, APP_MEDIA, APP_STORE, APP_SLOTS };

// all 0xAARRGGBB, straight alpha (rgba() values keep their alpha).
struct Colors {
    uint32_t bg, win, win2, card, hover, sel, panel, panel2, line, edge;
    uint32_t text, text2, text3, accent, accentInk, focus, ok, danger, shadow;
    uint32_t label, labelInk, cursor, cursorLine, iconInk, lockInk, scrim;
    uint32_t termBg, termText, termHi;
};

struct SpringP { float response, damping; };   // seconds, ratio (see wm_motion.h)

struct Def {
    char id[16];
    char name[24];
    char line[128];
    int  order;
    bool default_dark;                 // the mode shown first
    Colors modes[2];                   // [0] light, [1] dark

    char font_ui[16], font_display[16], font_mono[16];
    int  display_weight;
    bool title_upper;
    int  tracking_milli;               // em/1000
    int  title_px;
    bool title_ticks;                  // ruled marks after the title, title in the focus colour
    uint32_t ctl_fill[3];              // round close / minimise / maximise buttons, 0 = bare glyphs
    uint32_t bar_fill, bar_ink, ws_on; // a bar of its own colour, the current workspace mark; 0 = panel / accent
    bool bar_stripe, ws_ring;          // six lines under the bar; the mark is a ringed dot
    bool station_ring;                 // running apps are ringed stations, the focused one gets a name plate

    int r_win, r_ctl, r_pop, r_tile;

    Title    title;
    Controls controls;
    Glyphs   glyphs;
    int      title_h;                  // titlebar height, or rail width for Title::Rail
    Focus    focus;

    Bar      bar;
    int      bar_h;

    Dock     dock;
    Edge     dock_edge;
    int      dock_size;                // icon side
    int      dock_width;               // thickness of the dock along the edge, 0 = derive
    bool     dock_magnify;

    Icons    icons;
    uint32_t app_color[APP_SLOTS];
    uint32_t app_ink[APP_SLOTS];       // glyph colour on the app colour, 0 = palette default

    Depth    depth;
    int      frost;                    // 0..100, extra only: must look right at 0

    Center   center;
    Toast    toast;
    Launcher launcher;
    Lock     lock;

    SpringP  snap, menu, pop, glide, drift, fade;
    Open     open;
    int      stagger_ms;

    Switch   sw;
    int      sw_ms;
};

struct Insets { int l, t, r, b; };
struct Box    { int x, y, w, h; };

void Init();                 // load the .theme files and apply ui.theme. after UIConfig::Init
void Reload();               // re-read ui.theme / ui.appearance, apply, bump Generation() on change
bool Pending();              // a different theme or mode is wanted but not applied yet
bool Next(const char*& id, bool& dark);   // the theme Reload() would switch to (false = plain kurono)

// theme_switch.cpp: the change animation and the shell's reaction
void StartTest(int rounds);   // boot self test
bool Step();                 // gui loop, before Render: true when it owned this frame
bool Switching();
void SetSwitchOrigin(int x, int y);
void SetSwitchEaseOut(bool on);   // kurono.theme.easeout
void NotifyShell();

bool Active();               // a theme other than "kurono" is applied, in modern style
const Def& Cur();            // the applied theme (valid only when Active())
const Colors& C();           // Cur().modes[Dark()]
bool Dark();                 // resolved ui.appearance: light, dark, or auto by the clock
uint32_t Generation();       // bumps on every theme or mode change: drop your caches

int  Count();                // installed themes, "kurono" not included, sorted by order
const Def* At(int i);
const Def* Find(const char* id);
// persist ui.theme and apply. "kurono" restores the old look. (click_x, click_y) is where
// the theme change animation starts, -1 = screen centre.
bool Set(const char* id, int click_x = -1, int click_y = -1);

// shell geometry for an output of w x h at logical origin 0,0
Box    BarBox(int w, int h);          // the menu bar (w=0 when Bar::None)
Box    DockBox(int w, int h);         // the strip the dock lives in, along its edge
Insets ShellInsets();                 // what bar + dock reserve on each edge
Box    WorkArea(int w, int h);        // w x h minus ShellInsets()
// window decoration around the client area of a titled window
Insets Frame();

// premultiplied ARGB helpers for painters
static inline uint32_t Opaque(uint32_t c) { return c | 0xFF000000u; }
static inline int Alpha(uint32_t c) { return (int)(c >> 24); }

}
