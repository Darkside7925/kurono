#pragma once
// kurono style sheet (kss). the single source of truth for ui colors and metrics, so every app themes
// the same way. it also has a small immediate mode widget toolkit. text always measures through
// fontttf, so nothing assumes a fixed *8 width per character. the tokens default to the settings
// palette and can be overridden from /etc/kurono/ui.conf with theme.* keys.
#include "../kernel/types.h"

namespace KSS {

// themeable token set. colors are 0xaarrggbb.
struct Theme {
    uint32_t bg;          // app / window background
    uint32_t surface;     // raised panels, sidebars, cards
    uint32_t surface_hi;  // hovered surface
    uint32_t sel;         // selected row / active item
    uint32_t header;      // header strip
    uint32_t text;        // primary text
    uint32_t text_dim;    // secondary text
    uint32_t heading;     // section headings / highlight
    uint32_t border;      // hairline borders
    uint32_t accent;      // brand / active accent (mirrors theme.accent)
    uint32_t on;          // toggle-on / success
    uint32_t off;         // toggle-off track
    uint32_t track;       // slider / scroll track
    uint32_t white;       // knobs / pure white
    uint32_t shadow;      // soft-shadow base color
    int      radius;      // default corner radius
    int      pad;         // default content padding
};

void Init();             // load tokens from UIConfig (call after UIConfig::Init)
void Reload();           // re-read tokens after a ui.conf reload
const Theme& T();        // active theme tokens
uint32_t Accent();       // == T().accent

// body text height in px (matches Graphics::DrawString's 16px base).
float BodyPx();

// widget metrics.
static const int TOGGLE_W   = 44;
static const int TOGGLE_H   = 24;
static const int SLIDER_H   = 8;
static const int ROW_H      = 40;

// immediate-mode widgets: draw + hit-test pairs.
namespace W {
    // rounded surface card with hairline border; optional soft drop shadow.
    void Card(int x, int y, int w, int h, bool shadow);
    // same, but explicit fill + radius (for non-surface panels).
    void CardColor(int x, int y, int w, int h, uint32_t fill, int radius, bool shadow);

    // left-aligned label (body size), explicit-size label, centered label.
    void Label(int x, int y, const char* s, uint32_t color);
    void LabelSz(int x, int y, const char* s, uint32_t color, float pxh);
    void Center(int cx, int y, const char* s, uint32_t color, float pxh);
    // section heading in the theme heading color at body size.
    void Heading(int x, int y, const char* s);
    // pixel width of s at the given size, computed with fontttf.
    int  TextW(const char* s, float pxh);

    // pill toggle. ToggleHit reports whether (mx,my) lands on it.
    void Toggle(int x, int y, bool on);
    bool ToggleHit(int x, int y, int mx, int my);

    // horizontal slider, pct 0..100. SliderHit returns pct under (mx,my) or -1.
    void Slider(int x, int y, int w, int pct);
    int  SliderHit(int x, int y, int w, int mx, int my);

    // rounded button with centered label; hot = hover/press brighten.
    void Button(int x, int y, int w, int h, const char* label, bool hot);

    // control-center style square/rounded tile: icon area on top, label below;
    // `on` fills with accent, else surface. hit via RectHit.
    void Tile(int x, int y, int w, int h, const char* label, bool on);

    // generic rectangular hit-test.
    bool RectHit(int x, int y, int w, int h, int mx, int my);
}

// the animation engine. a widget asks for a value that eases toward a target, keyed
// by a stable id, and the engine remembers per-id state so callers stay stateless.
// scripting is handled by the interpreter.
namespace Anim {
    enum Ease { Linear = 0, OutCubic = 1, InOutQuint = 2, Spring = 3 };

    // advance the clock; call once per frame BEFORE any Float()/Color() reads, and
    // evict ids not touched recently so the table never fills.
    void Tick(uint32_t now_ms);
    // true while any tween is still in flight - wire into the compositor's
    // keep-rendering gate so motion doesn't freeze mid-animation.
    bool Active();
    // the ids of the slots Active() counts, worst case `max`. lets a caller
    // tell which tween is in flight (the compositor separates a window's own
    // chrome ease, which it repaints, from a tween below that marks nothing).
    int ActiveIds(uint32_t* out, int max);

    // current value of a float that eases toward `target` over `dur_ms`. first
    // sight of an id seeds at `target` (no jump); a changed target animates from
    // the live value. `id` is any stable key (e.g. a widget address + sub-index).
    float    Float(uint32_t id, float target, uint32_t dur_ms, Ease e);
    // same, for an argb color (channel-lerped).
    uint32_t Color(uint32_t id, uint32_t target, uint32_t dur_ms, Ease e);

    // now_ms as last seen by Tick(); lets the Sheet/keyframe layer share one clock.
    uint32_t Now();
}

// the motion tokens: one set of durations and easings shared by windows, taskbar,
// menus and widgets. values are in milliseconds, so motion looks the same at any
// frame rate. micro is for hover and press, window for panels, slow for large surfaces.
namespace Motion {
    static const uint32_t Micro  = 140;   // hover / press / focus micro-interactions
    static const uint32_t Window = 220;   // windows, panels, menus, dropdowns
    static const uint32_t Slow   = 280;   // dialogs/modals, large surface reveals
    static const Anim::Ease Std    = Anim::OutCubic;    // standard reveal/ease-out
    static const Anim::Ease Panel  = Anim::InOutQuint;  // panel slide accel+decel
    static const Anim::Ease Bounce = Anim::Spring;      // tap/launch bounce feedback

    // a stable Anim id from a base + small index. callers pass a per-surface base
    // (e.g. a window id, a widget address) so each animated thing keeps its own
    // tween state across frames without a heap table of its own.
    static inline uint32_t Id(uint32_t base, uint32_t idx) {
        return (base * 0x9E3779B1u) ^ (idx + 0x85u);
    }
}

// the style sheet layer. named rules carry a property bag, transitions ease changes
// automatically, and named keyframe animations are sampled per frame. host code and
// the script interpreter share the api. fixed tables, no heap.
namespace Sheet {

    // style properties addressable by name from scripts/config.
    enum Prop {
        P_BG = 0,        // background fill (argb)
        P_FG,            // foreground / text (argb)
        P_BORDER,        // hairline border (argb)
        P_ACCENT,        // accent (argb)
        P_SHADOW,        // shadow base (argb)
        P_RADIUS,        // corner radius (px)
        P_PAD,           // content padding (px)
        P_BORDER_W,      // border width (px)
        P_FONT_PX,       // font height (px, scalar)
        P_OPACITY,       // 0..255
        P_SCALE,         // x1000 fixed display, stored as scalar 0..n (1.0 = full)
        P_DX,            // translate x (px)
        P_DY,            // translate y (px)
        P_COUNT
    };

    // resolved property bag for one element/selector. colors are argb; scalars
    // are float so transitions/keyframes interpolate smoothly.
    struct Style {
        uint32_t color[5];   // P_BG..P_SHADOW
        float    scalar[P_COUNT - 5]; // P_RADIUS..P_DY
    };

    void Init();
    void Retheme();   // re-seed the builtin rules after a theme change   // seed the builtin rules from the active Theme. call after KSS::Init().

    // the live accent. chrome reads its accent through here so a script can transition
    // and set the window accent live. it falls back to the theme before initialization.
    uint32_t LiveAccent();
    // point the live accent at a new color over dur_ms (sets up the transition the
    // first time, then retargets). host-side convenience mirroring the kj path.
    void     SetAccent(uint32_t argb, uint32_t dur_ms);

    // named style rules (selectors)
    // register / fetch a rule by selector string (e.g. "button", "button:hover",
    // "card", "window.open"). DefineRule returns a stable rule id (>=0) or -1 if
    // the table is full.
    int   DefineRule(const char* selector);
    int   FindRule(const char* selector);          // -1 if absent
    // set one property on a rule. color props take an argb in `v` (cast); scalar
    // props take the float bits. the typed setters below are the friendly api.
    void  SetColor (int rule, Prop p, uint32_t argb);
    void  SetScalar(int rule, Prop p, float v);
    uint32_t GetColor (int rule, Prop p);
    float    GetScalar(int rule, Prop p);
    // resolve a rule's full Style (after applying any in-flight transitions for
    // this rule's properties).
    void  Resolve(int rule, Style& out);

    // name->Prop lookup for scripts/config ("background"->P_BG, etc).
    int   PropByName(const char* name);   // -1 if unknown

    // transitions
    // give a rule's property a transition: future SetColor/SetScalar on it will
    // ease over dur_ms with easing e instead of snapping.
    void  SetTransition(int rule, Prop p, uint32_t dur_ms, Anim::Ease e);

    // keyframe animations
    // define a named keyframe track for a single property: `stops` are (offset
    // 0..1, value) pairs in ascending offset. returns an anim id or -1.
    int   DefineKeyframes(const char* name, Prop p, const float* offsets,
                          const float* values, int n_stops);
    // bind a keyframe track to a rule so the compositor samples it every frame;
    // dur_ms is one loop, loop=true repeats. returns false if name/rule unknown.
    bool  PlayKeyframes(int rule, const char* name, uint32_t dur_ms, bool loop, Anim::Ease e);
    void  StopKeyframes(int rule);

    // advance keyframe playback against Anim::Now(). call once per frame from the
    // same place that ticks the Anim engine.
    void  Tick();
    // true while any keyframe track is playing (feeds the keep-rendering gate).
    bool  Active();

} // namespace Sheet

} // namespace KSS
// end of file.
