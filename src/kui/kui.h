// libkurono-ui lets one app source target two backends: the in-kernel window manager
// or a ring-3 wayland program. version 1 is frozen and later versions only add. app
// code has no exceptions, rtti, std library or heap in the draw path.

#pragma once
#include <stdint.h>
#include <stddef.h>
#include "tile_style.h"

#define KUI_VERSION 1

namespace kui {

// basic types

typedef uint32_t Color;                       // 0xaarrggbb, the packing Graphics uses

struct Rect { int x, y, w, h; };              // window-local rectangle

struct Size { int w, h; };                    // a width and height pair

// theme

enum class Appearance : uint8_t { Light, Dark };   // ui.appearance

enum class Style : uint8_t { Modern, Classic };    // ui.style

struct Palette {                              // the same fields as MDraw::Palette, so kit code ports by rename
    Color panel, panel2, line, text, text2, hover, danger, accent;   // shell surface colours
    bool  dark;                               // true when the dark palette is active
};

struct AppColors {
    Color win, win2, card, hover, sel, line, text, text2, accent;
    Color accent_ink, focus, ok, danger, term_bg, term_text, term_hi;
};

struct Theme {
    Appearance appearance;                    // light or dark
    Style      style;                         // modern or classic chrome
    bool       minimal_icons;                 // ui.icons minimal vs colorful
    bool       reduced_motion;                // animations off or reduced
    bool       high_contrast;                 // accessibility high contrast flag
    int        ui_scale;                      // percent, 100 = 1x
    Palette    pal;                           // resolved colours for this appearance
    TileArt::StyleData tiles;                 // tiles.style != 0: a shell theme is on
    AppColors  app;                           // what an app paints with then, all opaque
    uint32_t tile_generation;
};

inline bool Themed(const Theme& t) { return t.tiles.style != 0; }
const Theme& CurrentTheme();                  // kernel: UIConfig via MDraw::Pal; ring 3: the theme file / env
Color Mix(Color a, Color b, int t);           // opaque mix, t 0..255, 0 = a; exactly MDraw::Mix

// fonts and text

enum class Face : uint8_t { Sans, SansBold, Mono, Bitmap8x16,
                            Display, DisplayBold };   // + red hat display Black / Bold for headlines   // inter, inter semibold, dejavu mono, vga 8x16

struct TextMetrics { int width, ascent, descent, line_h; };      // measured extent of a string

bool FontsReady();                            // false when no ttf face is loaded: every face draws 8x16
TextMetrics Measure(Face f, float px, const char* s);            // FontTTF::MeasureText / Measure / MeasureMono
int  MeasureWidth(Face f, float px, const char* s);              // just the width, the common case
int  MeasureN(Face f, float px, const char* s, int n);           // width of the first n bytes, for carets
int  FitChars(Face f, float px, const char* s, int maxw);        // bytes that fit in maxw, for ellipsis and wrap
int  Ascent(Face f, float px);                                    // FontTTF::Ascent
// integer-size twins for files built with -mno-sse (the video app): px in whole pixels
int  MeasureWidthI(Face f, int px, const char* s);
int  AscentI(Face f, int px);

// input

enum Key : int {                              // printables arrive as their ascii code, specials as below
    K_BS = 8, K_TAB = 9, K_ENTER = 10, K_ESC = 27, K_SPACE = 32, K_DEL_ASCII = 127,   // ascii controls
    K_UP = 0x90, K_DOWN = 0x91, K_LEFT = 0x92, K_RIGHT = 0x93,   // arrows, same codes as SKit::Keys
    K_HOME = 0x94, K_END = 0x95, K_PGUP = 0x96, K_PGDN = 0x97, K_DEL = 0x98, K_BTAB = 0x99, K_INS = 0x9A,   // navigation, shift+tab, insert
    K_F1 = 0xA0,                              // f1..f12 are K_F1 + 0..11
    K_SHIFT = 0xB0, K_CTRL = 0xB1, K_ALT = 0xB2, K_SUPER = 0xB3,  // modifier keys, KeyDown/KeyUp only
};

enum Mod : uint8_t { M_SHIFT = 1, M_CTRL = 2, M_ALT = 4, M_SUPER = 8 };   // modifier bits

enum class Button : uint8_t { None, Left, Right, Middle };   // pointer buttons

enum class EventType : uint8_t {
    KeyDown,                                  // key pressed or auto-repeated, key + text filled
    KeyUp,                                    // key released
    PointerMove,                              // pointer moved over the content (wm event 5)
    PointerDown,                              // a button went down over the content (wm event 6, 4)
    PointerUp,                                // a button came up (wm event 6); delivered even outside
    Click,                                    // left PRESS on the content, right after PointerDown, like the
                                              // kernel wm's event 1 always did; clicks counts double clicks
    Scroll,                                   // wheel (wm event 3): dy in notches, positive = content down
    PointerLeave,                             // pointer left the content area, clear hover
    Focus,                                    // window gained keyboard focus
    Blur,                                     // window lost keyboard focus
    Resize,                                   // content size changed, w and h filled; a frame follows
    ThemeChanged,                             // appearance, accent or scale changed; a frame follows
    Timer,                                    // a StartTimer deadline fired, timer_id filled
};

struct Event {
    EventType type;                           // which of the above
    uint8_t   mods;                           // Mod bits held at the time of the event
    Button    button;                         // pointer down, up and click
    uint8_t   clicks;                         // Click: 1 single, 2 double (two within 400 ms and 10 px)
    int       x, y;                           // pointer position, content-local (also on key events)
    int       key;                            // Key or printable code for key events
    char      text[8];                        // utf-8 text the key produced, empty for specials
    float     dx, dy;                         // scroll amount in notches
    int       w, h;                           // new content size for Resize
    int       timer_id;                       // which timer fired for Timer
    uint32_t  time_ms;                        // event time in NowMs units
    int       scroll_steps;                   // Scroll: dy rounded to whole notches, for -mno-sse callers
                                              // fingers: the whole notches that are full since the last event, often 0
    bool      finger;                         // Scroll: from a touchpad, dy is the real distance, follow it directly
    bool      scroll_end;                     // Scroll: the fingers lifted, dy is 0
};

bool    KeyHeld(int key);                     // current key state (letters/digits as ascii, specials as Key)
uint8_t ModsHeld();                           // current Mod bits

// drawing

class Canvas {                                // valid only inside OnFrame, clipped to the content and the damage
public:
    int  Width() const;                       // content width in pixels
    int  Height() const;                      // content height in pixels
    // the frame's own pixels at content (x,y), for a picture written straight into them: nullptr
    // unless all of [w,h] is inside the clip. stride_px = pixels from one row to the next.
    uint32_t* Pixels(int x, int y, int w, int h, int* stride_px);
    Rect Damage() const;                      // the part being repainted; drawing outside it is clipped away

    // clip stack, intersects with the parent clip; every primitive and text honours it
    void PushClip(int x, int y, int w, int h);       // Graphics::PushClipRect / SKit::PushClip
    void PopClip();                                  // Graphics::PopClipRect / SKit::PopClip

    // classic primitives; colours with alpha < 0xF0 blend like Graphics does
    void Clear(Color c);                                              // fill the whole content
    void FillRect(int x, int y, int w, int h, Color c);               // Graphics::FillRect
    void FillRectAlpha(int x, int y, int w, int h, uint8_t a, Color c);   // Graphics::FillRectAlpha
    void FillRoundedRect(int x, int y, int w, int h, int r, Color c); // Graphics::FillRoundedRect (aliased)
    void DrawRect(int x, int y, int w, int h, Color c);               // one-pixel outline, Graphics::DrawRect
    void DrawLine(int x0, int y0, int x1, int y1, Color c, int thickness = 1);   // Graphics::DrawLine
    void FillCircle(int cx, int cy, int r, Color c);                  // Graphics::FillCircle
    void DrawCircle(int cx, int cy, int r, Color c);                  // outline, Graphics::DrawCircle

    // anti-aliased modern primitives, alpha 0..255
    void RoundRect(int x, int y, int w, int h, int r, Color top, Color bottom, int alpha);   // MDraw::RoundRect gradient
    void RoundRect(int x, int y, int w, int h, int r, Color c, int alpha);   // flat MDraw::RoundRect
    void RoundOutline(int x, int y, int w, int h, int r, Color c, int alpha);   // MDraw::RoundOutline
    void Circle(int cx, int cy, int r, Color c, int alpha);           // MDraw::Circle
    void Shadow(int x, int y, int w, int h, int r, int spread, int dy, int alpha);   // MDraw::Shadow / SKit::Shadow layered
    void SoftShadow(float x, float y, float w, float h, float r, float blur, float dy, int alpha);   // WMMotion::SoftShadow

    // images, argb rows of stride_px pixels
    void Blit(int x, int y, const uint32_t* argb, int w, int h, int stride_px);   // opaque copy, alpha ignored
    void BlitAlpha(int x, int y, const uint32_t* argb, int w, int h, int stride_px, int alpha);   // straight alpha * alpha/255
    void BlitPremul(int x, int y, const uint32_t* argb, int w, int h, int stride_px, int alpha);  // premultiplied source
    void BlitScaled(const Rect& dst, const uint32_t* argb, int w, int h, int stride_px);   // bilinear, video and thumbnails
    void BlitScaledFast(const Rect& dst, const uint32_t* argb, int w, int h, int stride_px);   // nearest, full-rate video

    // vertical or horizontal linear gradient (kui_ext.cpp), an addition to the v1 API.
    // colours are 0xaarrggbb with straight alpha, and alpha is set at both ends (a wash that fades to
    // nothing is 0xAA..:0x00..). The gradient is interpolated premultiplied, with ordered dither (no
    // banding). radius > 0 gives anti-aliased rounded corners.
    void GradientV(int x, int y, int w, int h, Color top, Color bottom, int radius = 0);
    void GradientH(int x, int y, int w, int h, Color left, Color right, int radius = 0);
    // an image (straight-alpha argb, e.g. from kui::img::Decode) into a rounded rect with anti-aliased corners. downscales
    // with an area (box) filter, upscales bilinear, clips to the canvas clip. cover = fill dst keeping the aspect (crops
    // the middle), otherwise the whole image is stretched to dst. for a picture drawn every frame at a size far below its
    // own, scale it once with kui::img::Resize: the box filter reads every source pixel.
    void BlitScaledRounded(const Rect& dst, const uint32_t* argb, int w, int h, int stride_px, int radius, bool cover = false);
    // letter-spaced text (caps kickers): tracking in px added after every glyph, returns the advance
    int  TextTracked(int x, int y, Face f, float px, const char* s, Color c, float tracking);

    // shared kit pieces
    void AppTile(int app_id, int x, int y, int size);                 // MDraw::AppTile, app_id = AppIcons::Id
    void Menu(int x, int y, int w, int top, int item_h, const char* const* items, int n, int hover, float t);   // MDraw::Menu
    void Toast(int x, int y, int w, int h, int kind, const char* title, const char* body, int alpha);   // MDraw::Toast

    // text: y is the TOP of the line box (FontTTF::DrawText), returns the advance in pixels
    int  Text(int x, int y, Face f, float px, const char* s, Color c);          // DrawText / DrawMono / DrawString
    int  TextN(int x, int y, Face f, float px, const char* s, int n, Color c);  // first n bytes only
    void TextCenter(int cx, int y, Face f, float px, const char* s, Color c);   // FontTTF::DrawStringCenter
    int  TextFit(int x, int y, Face f, float px, const char* s, Color c, int maxw);   // ellipsised, SKit::TextFit

    // integer twins for -mno-sse callers
    int  TextI(int x, int y, Face f, int px, const char* s, Color c);
    void TextCenterI(int cx, int y, Face f, int px, const char* s, Color c);
    int  TextFitI(int x, int y, Face f, int px, const char* s, Color c, int maxw);
    void SoftShadowI(int x, int y, int w, int h, int r, int blur, int dy, int alpha);

    // backend plumbing, apps never touch it
    struct Impl;                              // kernel: screen target + content origin; ring 3: canvas pixels
    explicit Canvas(Impl* impl) : impl_(impl) {}
    Impl* impl() const { return impl_; }
private:
    Impl* impl_;                              // backend state for this frame
};

// windows

struct WindowSpec {
    const char* title;                        // initial title, copied
    const char* app_id;                       // dock and config identity, e.g. "calculator"
    int   w, h;                               // initial CONTENT size (the kernel adds title bar + border)
    int   min_w, min_h;                       // smallest content size
    int   x, y;                               // placement hint, -1 lets the shell choose
    bool  resizable;                          // resize edges and maximize
    bool  closable;                           // the close button
    Color bg;                                 // window body colour behind the content, 0 = theme panel
    int   app_icon;                           // AppIcons::Id for title bar and dock, -1 = derive from title
};

class AppHandler;

class Window {                                // one toplevel: a kernel Window or a wl_surface + xdg_toplevel
public:
    void SetTitle(const char* title);         // WindowManager::SetTitle / xdg_toplevel.set_title
    void Resize(int w, int h);                // content size; ring 3 commits a new buffer
    void Move(int x, int y);                  // kernel only, a no-op on ring 3 (xdg has no move)
    void SetMaximized(bool on);               // WindowManager::ToggleMaximize / xdg_toplevel.set_maximized
    void Raise();                             // WindowManager::Focus; ring 3: no-op until xdg_activation
    void Close();                             // close now, OnClose is NOT asked
    void SetBackground(Color c);              // body colour behind the content (theme changes)
    void SetDarkBody(bool on);                // ring 3: the content is dark now, the title bar stays dark
    void SetFullscreen(bool on);              // a request: the wm animates it (kernel ToggleFullscreen, xdg set_fullscreen)
    bool Fullscreen() const;
    Rect Frame() const;                       // outer position and size; ring 3 has no position (-1,-1,w,h)
    bool Maximized() const;                   // the wm maximized state
    bool Minimized() const;                   // the wm minimized state, ring 3 always false
    Size ContentSize() const;                 // current drawable size
    bool Focused() const;                     // keyboard focus

    void Invalidate();                        // redraw everything on the next frame
    void Invalidate(const Rect& r);           // redraw only r (wl_surface.damage_buffer on ring 3)
    void RequestFrameAt(uint32_t ms);         // a frame once NowMs() >= ms (animations, caret blink)
    void RequestAnimationFrame();             // a frame as soon as the compositor can take one

    void SetBadge(int count);                 // dock badge; no-op until the kurono protocol extension lands
    void Notify(int kind, const char* title, const char* body);   // shell toast; kind 0 info 1 ok 2 warn 3 error

    AppHandler* handler;                      // the app object driving this window
    void* user;                               // free for the app
    struct Impl;                              // backend state
    Impl* impl;                               // owned by the backend
};

// time and timers

uint32_t NowMs();                             // monotonic ms: Timer::GetRealMs / clock_gettime(MONOTONIC)
int   StartTimer(Window* w, uint32_t interval_ms, bool repeat);   // delivers EventType::Timer, returns id > 0
void  StopTimer(int timer_id);                // cancel, safe on a dead id
float Ease(uint32_t t0, int delay_ms, int dur_ms);   // out-cubic 0..1 tween from t0, same curve as SKit::Ease
int   EaseQ8(uint32_t t0, int delay_ms, int dur_ms); // the same tween as 0..256, for -mno-sse callers

// clipboard

namespace Clipboard {
    bool        SetText(const char* utf8);    // kernel: ClipboardManager; ring 3: the compositor's data device
    const char* GetText();                    // "" when empty, valid until the next call
    bool        HasText();
    void        Clear();
    // primary selection: middle click. ring 3 uses zwp_primary_selection.
    bool        SetPrimaryText(const char* utf8);
    const char* GetPrimaryText();
    bool        HasPrimaryText();
}

// files: kvfs paths in both backends
// ring 3 goes through the linux abi, which passes /home, /apps, /system and /boot through unchanged;
// keep app data there (/etc, /tmp, /var and /usr are remapped under /system for linux programs).

struct DirEntry { char name[64]; bool dir; uint32_t size; };

namespace Fs {
    int  ReadFile(const char* path, void* buf, int max);         // bytes read, -1 on error
    bool WriteFile(const char* path, const void* data, int len); // create or replace
    int  FileSize(const char* path);                              // -1 when missing
    bool Exists(const char* path);
    bool IsDir(const char* path);
    bool Mkdirs(const char* path);
    bool Remove(const char* path);                                // a file or an empty directory
    bool Rename(const char* from, const char* to);
    int  ListDir(const char* path, DirEntry* out, int max);       // entries filled, -1 on error
}

// launching registered apps and opening files (additive to v1)
// every call is validated against the app registry and the path rules; neither backend can run
// an arbitrary command. ring 3 asks the desktop over a small unix socket request.

namespace Launch {
    bool App(const char* name, const char* arg = nullptr);   // launch a registered app, optional path
    bool Open(const char* path);                              // open a file with its default app
    bool RunScript(const char* path);                         // run a .kcl script in a terminal
    bool RefreshDesktop();                                    // desktop icons changed under /home/user/Desktop
    bool AppNew(const char* name);                            // a new instance (window) even when one runs
}

// audio: one or more streams of interleaved s16 pcm
// kernel: the hda/ac97 audio server; ring 3: the pulse compatible server over its unix socket.

namespace Audio {
    int  Open(int rate, int channels);        // stream id > 0, -1 when there is no audio
    // Open a stream owned by app `app` for the per-app mixer rows. The kernel
    // backend groups it directly; ring 3 sends the name as SET_CLIENT_NAME. (mixer)
    int  OpenNamed(const char* app, int rate, int channels);
    int  Write(int id, const int16_t* frames, int nframes);   // non-blocking, returns frames taken
    int  Queued(int id);                      // frames buffered and not played yet
    void Pause(int id, bool on);
    void SetVolume(int id, int pct);          // 0..100
    void Close(int id);
    const char* BackendName();                // "hda", "ac97", "none"; ring 3 "pulse" or "none"
}

// misc

Size  ScreenSize(Window* w);                  // the output the window is on, nullptr = primary
Rect  WorkArea(Window* w);                    // usable desktop rect minus the menu bar and the dock

void* Alloc(size_t n);                        // KernelHeap / malloc; new and delete work too
void  Free(void* p);
void  Log(const char* tag, const char* msg);  // serial log on the kernel, stderr on ring 3
bool  IsRing3();                              // which backend this build is
// wake RunLoop when `fd` becomes readable (a pty master, a child pipe). ring 3 only: the kernel
// backend is driven by the wm and returns false. false also when the watch table is full.
bool  WatchFd(int fd, bool on);

// the app

class AppHandler {                            // what an app implements, one instance per window
public:
    virtual ~AppHandler() {}                  // deleted by the backend after the window is gone
    virtual void OnCreate(Window& w) { (void)w; }                    // window exists
    virtual void OnFrame(Window& w, Canvas& c, uint32_t now_ms) = 0; // draw the content (all of it, or Damage())
    virtual bool OnEvent(Window& w, const Event& e) { (void)w; (void)e; return false; }   // true = redraw all
    virtual void OnTick(Window& w, uint32_t now_ms) { (void)w; (void)now_ms; }   // each loop pass, keep it cheap
    virtual bool OnClose(Window& w) { (void)w; return true; }        // false keeps it open where the backend can
    // `kos swap` replaces the program while it runs (ring 3 only). SaveState writes what the next
    // build should come back with (text, returns its length), RestoreState takes it. CanSwap returning
    // false with a reason keeps this one running, e.g. a file operation is under way.
    virtual int  SaveState(char* out, int max) { (void)out; (void)max; return 0; }
    virtual void RestoreState(Window& w, const char* state) { (void)w; (void)state; }
    virtual bool CanSwap(char* why, int max) { (void)why; (void)max; return true; }
    // a kernel swap nobody is there for asks first: false with a reason when closing would lose
    // something or put a question to the user (unsaved text, a program at work in a terminal)
    virtual bool CanLeave(char* why, int max) { (void)why; (void)max; return true; }
};

typedef AppHandler* (*AppFactory)();          // builds a handler, one per window

// kernel backend: opens the window and returns at once; the window manager drives the callbacks.
// ring 3: connects, opens the window, then sleeps in poll(display fd, next deadline) until the last
// window closes, and returns the exit code. the same app code either way.
int     Run(const WindowSpec& spec, AppFactory make);   // open the first window and run
// for an app that draws its whole window in OnFrame through Canvas alone: ring 3 then paints only what differs from
// the last frame and animates at the rate of the screen. the kernel backend has its own damage, a no-op there.
void    DrawDiff(Window& w, bool on);
int     RunLoop();                            // run until every window is gone; for apps that opened their own
Window* OpenWindow(const WindowSpec& spec, AppHandler* h);   // more windows from inside an app
void    Quit(int code);                       // close every window of this app and leave Run

}  // namespace kui

// entry point glue, the only per-backend line in an app source
#if defined(KUI_BACKEND_WAYLAND)
#define KUI_APP(name, spec, factory) \
    int main(int, char**) { return kui::Run((spec), (factory)); }
#else
#define KUI_APP(name, spec, factory) \
    int kui_launch_##name() { return kui::Run((spec), (factory)); }
#endif

// porting an app means a handler struct with OnFrame and OnEvent, a factory, and a
// static window spec passed to KUI_APP. the calculator is the worked example.

// end of file.
