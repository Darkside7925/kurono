
#pragma once
#include "../kernel/types.h"

class Window;  // fwd

//  one settings category. plain data / function pointers, constant-initialised
//  with static storage. trailing members may be omitted in an initialiser
//  (they zero-initialise).
struct SettingsModule {
    const char* id;        // "display","audio",... stable key
    const char* title;     // sidebar label and page title
    const char* icon;      // unused by the new shell (icons come from the id); kept for compatibility
    void (*on_show)();     // called when the module becomes visible; may be null
    void (*render)(int x, int y, int w, int h, int scroll);          // legacy draw; null for build() modules
    bool (*input)(int mx, int my, bool click, char key, int scroll); // legacy input
    int  (*content_height)();   // legacy total content height
    void (*build)();            // new style page builder; when set, render/input/content_height are ignored
};

namespace SystemSettings {
    void Open();                       // create/raise the window
    int  SwapState(char* out, int max);      // kos swap: page and scroll
    void SwapRestore(const char* s);
    void OpenKernel();                 // the in-kernel build, no ring-3 routing
    void OpenPage(const char* id);     // open (or raise) on a page by module id
    // open (or switch) on a page in the in-kernel build, never ring 3. the gfx
    // oracle drives this so a checkpoint never depends on the client build.
    void OpenPageKernel(const char* id);
    bool IsOpen();
    // a page/theme spring is still moving: the gfx oracle waits for it.
    bool IsAnimating();
    // every frame, from the desktop update: damage the window while a page or
    // theme spring moves, so the damage-only compositor repaints it.
    void Tick();
    void Render(Window* w, int x, int y, int w2, int h2);
    void Input(Window* w, int ev, int p1, int p2);
    // two fingers on the pad: the real distance in wheel notches, up is positive; end = they lifted
    void FingerScroll(float notches, bool end);
    // raw key edge from the input manager (arrows, esc, tab, home/end, pgup/pgdn
    // never reach windows as chars). queued; handled on the gui thread.
    void KeyEvent(int key, bool shift, bool ctrl, bool alt);
    // one already-translated kit key (K_UP, K_TAB, a printable, ...) from a backend
    void KeyCode(int k, bool shift);
    // re-apply persisted settings that no other boot path restores (solid
    // wallpaper colour, master volume + mute, power mode). called once at boot
    // after the desktop is up.
    void RestoreAtBoot();
}

namespace SettingsUI {
    //  theme. live colours (they follow the system appearance, light or dark,
    //  and crossfade when it changes).
    struct Theme {
        uint32_t bg, sidebar, card, card_line, sep, hover, press;
        uint32_t text, text2, text3;
        uint32_t track, knob, field, field_line;
        uint32_t accent, on_accent, accent_soft;
        uint32_t danger, success, warn, focus;
        bool     dark;
    };
    const Theme& T();
    unsigned int Accent();   // live accent from UIConfig theme.accent

    //  control kit (use inside a module's build()). every row sits inside a
    //  Group: its name hangs in the left margin with an optional note under it,
    //  its rows stand in one column beside it. a setting has a control on the
    //  right edge, a fact (Info) is a tight line you can only read. labels double as identities for animation and focus, so keep
    //  them unique within a group, or wrap repeated rows in PushId/PopId.
    enum ButtonKind { BTN_SECONDARY = 0, BTN_PRIMARY = 1, BTN_DESTRUCTIVE = 2 };
    enum FieldFlags { FIELD_PASSWORD = 1 };

    void Group(const char* title, const char* note = nullptr);   // begin a section
    void EndGroup();
    void Note(const char* text);            // a paragraph, among the rows of a section or after it

    // read-only label / value row. dot != 0 draws a small status dot in that colour.
    void Info(const char* label, const char* value, const char* sub = nullptr, uint32_t dot = 0);
    // on/off switch. the whole row is clickable.
    bool Toggle(const char* label, bool* v, const char* sub = nullptr, int mark = 0);   // mark: 1 the line under it warns, 2 and the switch is fixed
    // horizontal slider from lo..hi in `step`s. value_text (may be null) is
    // shown at the right; null prints the number. Committed() is true once the
    // drag is released (persist then, apply live on every change).
    bool Slider(const char* label, int* v, int lo, int hi, int step, const char* value_text,
                const char* sub = nullptr);
    // one compact mixer row: icon, name, volume slider with a live level meter, mute button.
    // returns 1 when the volume changed (Committed() on release), 2 when mute was toggled. (mixer)
    int AppVolume(const char* name, int* vol, bool* muted, int peak, bool playing);
    // segmented control (2..5 short items).
    bool OnScreen();   // the next row is visible (a section that costs something waits for it)
    bool Segmented(const char* label, const char* const* items, int n, int* sel, const char* sub = nullptr);
    // popup menu.
    bool Dropdown(const char* label, const char* const* items, int n, int* sel, const char* sub = nullptr);
    // row with a button on the right; returns true when pressed.
    bool Button(const char* label, const char* button_text, int kind = BTN_SECONDARY,
                const char* sub = nullptr);
    // buttons side by side on a row of their own. returns the one pressed or -1.
    int Buttons(const char* const* texts, const int* kinds, int n, bool left = false);
    // list row with a value and a chevron; returns true when clicked.
    bool Nav(const char* label, const char* value = nullptr, const char* sub = nullptr);
    // a wi-fi network row: signal bars (0..4), a lock when secured, a check
    // when joined, and a chevron; returns true when clicked.
    bool NetRow(const char* label, int bars, bool locked, bool connected, const char* sub = nullptr);
    // single line text field. returns true when the text changed or Enter was
    // pressed; Submitted() tells the two apart.
    void EditNext();            // the first field of what was just opened takes the keyboard
    bool TextField(const char* label, char* buf, int cap, const char* placeholder, int flags = 0);
    // colour swatches (accent picker style). sel may be -1 (none).
    bool Swatches(const char* label, const uint32_t* colors, int n, int* sel);
    // usage meter: label + value on top, an animated bar underneath.
    void Meter(const char* label, const char* value, int pct, const char* sub = nullptr);
    // a row of picture tiles (theme previews, wallpapers). paint draws tile i
    // into the given rect (already clipped to the tile's rounded shape).
    typedef void (*TilePaint)(int idx, int x, int y, int w, int h);
    bool Tiles(const char* const* names, int n, int* sel, int tile_w, int tile_h, TilePaint paint);
    // a free-form row of height h (draw with the primitives below). returns its
    // rect; Rect.w == 0 in passes that do not draw.
    struct Rect { int x, y, w, h; };
    Rect Custom(int h, bool separator = true);

    // the whole width of the sheet, outside any section. close = right under what came before
    Rect Wide(int h, bool close = false);
    // a place that can be pointed at, pressed, dragged and reached with tab. call it in every pass with the same
    // rect as the drawing (from Wide or Custom).
    struct Act { uint32_t id; bool hover, focus, held, press, drag, release, click; int key, mx, my; };
    Act Zone(const char* name, int x, int y, int w, int h, bool focusable = true);
    void Ring(const Act& a, int x, int y, int w, int h, int r);   // its focus ring
    void Took(bool commit);                                       // the event was used
    bool Eventing();
    int  TabX();            // where values and sliders start in a row
    // a stretch of the day (minutes, may pass midnight) on a 24 hour bar
    bool DayRange(const char* label, int* from, int* to, bool on);
    void ClockText(int minutes, char* b, int cap);
    void Bar(int x, int y, int w, int h, float f, uint32_t c);

    void PushId(int n);
    void PopId();
    bool Committed();       // the last change is final (click, key, drag release)
    bool Submitted();       // the last TextField return was Enter
    bool Drawing();         // true in the draw pass
    void GoTo(const char* module_id);   // switch the shell to another page

    // primitives (anti-aliased, clipped to the pane; for Custom rows)
    void FillRound(int x, int y, int w, int h, int r, uint32_t c, int alpha = 255);
    void StrokeRound(int x, int y, int w, int h, int r, uint32_t c, int alpha = 255);
    void Disc(float cx, float cy, float r, uint32_t c, int alpha = 255);
    int  Text(int x, int y, float px, const char* s, uint32_t c, bool bold = false);
    int  TextWidth(float px, const char* s, bool bold = false);
    // icon ids for Icon(): see the IC_* list in settings_kit.cpp.
    void Icon(int icon, int x, int y, int size, uint32_t c, int alpha = 255);
    // opaque argb picture (w x h) at x,y, clipped to the pane.
    void Image(const uint32_t* px, int w, int h, int x, int y, int alpha = 255, int r = 0);   // r cuts the corners
    void Poly(const float* xy, int n, uint32_t c, int alpha = 255);   // filled, convex, up to 8 corners
    void Line(float x0, float y0, float x1, float y1, float w, uint32_t c, int alpha = 255);
    void EmblemPart(int part, int x, int y, int h, uint32_t c);   // the kurono emblem, piece 0 or 1, h tall
    int  EmblemW(int h);
    // time based damped spring keyed by id (frame rate independent). kind:
    // 0 snappy, 1 bouncy, 2 smooth, 3 gentle. keeps the ui redrawing until it
    // settles.
    float Spring(uint32_t id, float target, int kind = 0);
    uint32_t Hash(const char* s, uint32_t seed = 2166136261u);
    uint32_t Mix(uint32_t a, uint32_t b, int t255);

    // tiny libc-free string utilities modules can share.
    void IntToStr(int v, char* b, int mx);
    void StrCpy(char* d, const char* s, int mx);
    void StrApp(char* d, const char* s, int mx);
    int  StrLen(const char* s);
}
// end of file.
