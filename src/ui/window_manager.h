#pragma once
//  kurono os - window manager
//  compositing window manager with z-ordering, drag, resize, close

#define WM_MAX_WINDOWS    128
#define WM_TITLEBAR_H     36
#define WM_BORDER_W        1
#define WM_MIN_WIDTH      140
#define WM_MIN_HEIGHT     100
// damage margin around a window: covers the soft shadow (blur + offset).
#define WM_SHADOW_SIZE     44
#define WM_CORNER_RADIUS   12

enum WindowState {
    WIN_CLOSED = 0,
    WIN_NORMAL,
    WIN_MINIMIZED,
    WIN_MAXIMIZED,
    WIN_FULLSCREEN
};

// Window::fx_mode values (the spring motion kind; see wm_motion.h). mirrored
// here so ui/workspaces.cpp can tell a window that is leaving from one that is
// staying without reaching into the wm's private enum.
enum WMFxMode {
    WM_FX_NONE = 0, WM_FX_OPEN, WM_FX_CLOSE, WM_FX_MIN, WM_FX_UNMIN, WM_FX_MORPH
};

enum WMAction {
    WM_NONE = 0,
    WM_DRAG,
    WM_RESIZE_TL, WM_RESIZE_TR, WM_RESIZE_BL, WM_RESIZE_BR,
    WM_RESIZE_T, WM_RESIZE_B, WM_RESIZE_L, WM_RESIZE_R
};

#include "../drivers/graphics.h"   // Graphics::Rect
#include "wm_motion.h"   // WMMotion::Spring1 for the per-window motion state

// forward declaration
class Window;

// callback for rendering window content
typedef void (*WindowRenderFunc)(Window* win, int x, int y, int w, int h);
// callback for handling input
typedef void (*WindowInputFunc)(Window* win, int event, int param1, int param2);

struct Window {
    int id;
    char title[64];
    int x, y, w, h;           // position and size
    int saved_x, saved_y;     // pre-maximize position
    int saved_w, saved_h;     // pre-maximize size
    // pre-snap rect so SnapWindow(edge=3) can restore it; independent of
    // the maximize save so snap/maximize don't clobber each other.
    int snap_saved_x, snap_saved_y, snap_saved_w, snap_saved_h;
    bool snap_saved;
    WindowState state;
    bool visible;
    bool focused;
    bool resizable;
    bool closable;
    bool has_titlebar;
    int z_order;
    unsigned int bg_color;
    bool dark_body;   // the content is dark: the title bar stays dark in the light appearance
    unsigned int title_color;
    unsigned int border_color;

    // content area (excludes titlebar and borders)
    int content_x, content_y, content_w, content_h;

    // callbacks
    WindowRenderFunc render;
    WindowInputFunc  input;
    // optional: called once when the window is really gone (after the close
    // animation). lets an app free per-window state (the alpine terminal's
    // 1.7 mb vt grid) without the wm knowing about it.
    void (*on_close)(Window*);
    void* user_data;

    // dirty tracking
    bool dirty;
    // kurono.wm.thumbcache: bumped every frame this window is (re)drawn dirty,
    // so the alt-tab thumbnail cache can tell whether the pixels it sampled are
    // still current.
    unsigned int paint_gen;

    // compositor: per-window animation + opacity
    // anim_kind: 0=none, 1=open, 2=close, 3=minimize, 4=restore (from
    // maximized), 5=unminimize (rise out of the taskbar tile).
    // anim_start_ms is in Timer::GetRealMs() units; phase = clamp01
    // ((now - start) / duration).  CLOSE / MINIMIZE animations defer
    // the actual state transition until phase reaches 1.0 so the
    // window remains visible (with shrinking outline) during the
    // transition.  alpha is a user-controllable post-pass overlay.
    unsigned int anim_start_ms;
    unsigned short anim_duration_ms;
    unsigned char anim_kind;
    unsigned char alpha;            // 0..255
    short anchor_x, anchor_y;       // taskbar target for minimize anim

    // motion state (see ui/wm_motion.h). close/minimize/unminimize draw from
    // a one-time capture of the window's pixels; minimize keeps it so the
    // restore needs no new capture. open grows out of the taskbar tile at
    // open_ox/open_oy in its colour. catch_* drives the tile's squash/press
    // spring: 1 = minimize landing, 2 = restore press.
    unsigned int* snap_px;
    int snap_w, snap_h;
    short open_ox, open_oy;
    unsigned int open_tint;
    unsigned int catch_ms;
    unsigned char catch_kind;

    // titlebar traffic-light hover/press: which button the pointer is over
    // (0=close,1=min,2=max, -1=none) and the ms timestamp of the last press so
    // the render path can ease a hover-grow + press-dip through KSS::Anim. the
    // colour/scale tweens themselves live in the anim engine keyed by window id,
    // so these two fields are all the per-window state needed.
    signed char tb_hover_btn;
    unsigned int tb_press_ms;

    // last rendered geometry. when a window moves, resizes or closes, its previous footprint is
    // damaged, so the compositor below can repaint just what changed.
    int last_x, last_y, last_w, last_h;
    bool had_last;

    // multi-monitor: index of the output this window currently lives on.
    // a window belongs to the monitor whose rect contains its center; the
    // wm recomputes this on move/resize. defaults to 0 (primary).
    int monitor_id;

    // virtual workspace this window lives on, and "show on all workspaces".
    // a sticky window is drawn and hit-tested everywhere; otherwise the wm
    // hides (does not draw or hit-test) a window whose workspace is not the
    // current one. owned by ui/workspaces.cpp.
    int workspace;
    bool sticky;

    // in spring motion the real geometry changes at once and the drawing eases toward
    // it. fx_mode covers open, close, minimize, restore and geometry morph.
    WMMotion::Spring1 fx_sc, fx_op, fx_gn, fx_el;   // scale, opacity, genie, focus elevation
    WMMotion::Spring1 fx_r[4];                      // morph: visual x, y, w, h
    unsigned long long fx_us;                       // last spring step (us)
    unsigned char fx_mode;
    bool fx_rect;           // fx_r drives the drawn rect
    bool fx_cap;            // capture snap_px at the real geometry this frame
    bool fx_need_old;       // morph: capture the old geometry first
    bool fx_caught;         // minimize: the dock tile catch has fired
    bool fx_o_tb;           // morph: old geometry had a titlebar
    bool fx_settle;         // kurono.wm.morphsettle: springs snapped, this frame draws 1:1
    // kurono.wm.morphsettle: the state the morph's new picture was captured in.
    // the settled morph retires from that picture instead of redrawing the body
    // and its app content, so every input of the drawn picture must be the one
    // it was captured with.
    unsigned int snap_gen;  // paint_gen when the whole picture was taken
    unsigned int snap_bg;   // body colour
    int          snap_icon; // titlebar app logo
    signed char  snap_focus;    // focused
    signed char  snap_hover;    // titlebar hover button
    unsigned char snap_tb;      // has_titlebar
    unsigned char snap_closable;
    unsigned char snap_state;   // WindowState
    bool snap_chrome;       // chrome pixels were at rest (no tween, no press dip)
    bool snap_stable;       // picture's bands were all captured from this same state
    int  fx_ox, fx_oy, fx_ow, fx_oh;                // morph: old geometry
    unsigned int* fx_old_px;                        // morph: old snapshot
    int  fx_old_w, fx_old_h;
    unsigned int fx_wait;   // morph: since when the new picture waits for the client's own redraw, 0 = it does not
    float fx_d0;            // morph: distance at the start, for the crossfade
    int  fx_bx0, fx_by0, fx_bx1, fx_by1;            // last painted bounds (damage)
    // full screen (WindowManager::ToggleFullscreen): geometry to come back to.
    int  fs_x, fs_y, fs_w, fs_h;
    unsigned char fs_prev_state;
    bool fs_prev_tb;

    // app icon id (AppIcons::Id) shown in the titlebar + taskbar button.
    // -1 = none pinned: the renderers derive one from the title text. set
    // explicitly by the wayland bridge (xdg_toplevel.set_app_id) so a
    // client whose title changes (e.g. firefox page titles) keeps its
    // own logo.
    int app_icon;
};

class WindowManager {
public:
    static void Init(int screen_w, int screen_h);
    static void Update(int mouse_x, int mouse_y, bool mouse_down, bool mouse_clicked);
    static void Render();

    // window lifecycle
    static Window* CreateWindow(const char* title, int x, int y, int w, int h);
    static void CloseWindow(int id);
    static void CloseAll();
    static void DestroyWindow(int id);
    static void UserCloseWindow(int id);   // titlebar/menu close: asks a wayland client first
    static Window* GetWindow(int id);
    static Window* GetFocusedWindow();

    // window ops
    static void Minimize(int id);
    // bring a minimized window back with the rise-from-tile motion.
    static void Unminimize(int id);
    static void Maximize(int id);
    static void Restore(int id);
    static void ToggleMaximize(int id);
    // full screen: no titlebar, the whole output (over the menu bar and dock),
    // square corners. toggles back to the previous geometry.
    static void ToggleFullscreen(int id);
    // a client that draws its own titlebar gets no wm chrome: the frame shrinks or
    // grows around the same content.
    static void SetTitlebar(int id, bool on);
    // the client asked for a move or resize (its own titlebar was dragged). only while
    // the button that pressed inside this window is still down.
    static bool BeginClientDrag(int id, WMAction action, int mx, int my);
    // an app moved/resized its window itself (e.g. its own full screen mode):
    // morph the drawn window from the old rect instead of jumping.
    static void AnimateGeometry(int id, int ox, int oy, int ow, int oh, bool old_titlebar);
    // this snaps a window to a region of the desktop area, taskbar excluded. edge codes:
    // 0 left half, 1 right half, 2 maximize, 3 restore, 4-7 quarters, 8/9/10 thirds,
    // 11/12 two thirds, 13/14 halves.
    static void SnapWindow(int win_id, int edge);
    // snap the currently focused window.
    static void SnapFocused(int edge);
    static void RenderOnepass(const Graphics::Rect* boxes, int n);   // kurono.gfx.onepass
    static bool ShadowDuringDrag();   // shadows are kept during a drag
    static void QueueSnap(int edge);   // super+arrow, from the input thread
    static void TakeSnaps();
    // what ui/snap_assist.cpp needs from the window manager
    static void MarkRect(int x, int y, int w, int h);
    static void SnapArea(int px, int py, int* x, int* y, int* w, int* h);   // work area of the output at a point
    static void SnapRect(int edge, int ax, int ay, int aw, int ah, int* x, int* y, int* w, int* h);
    static int  SnapEdge(int px, int py, int* x, int* y, int* w, int* h, bool* touched);
    static void SnapEdgeForget();
    static bool SnapInto(int id, int edge, int ax, int ay, int aw, int ah, int fx, int fy, int fw, int fh);
    static bool MotionOn();
    static float MotionScale(float response);   // a spring's response at the chosen animation speed

    // alt-tab switcher
    // one step per tab press; backward selects the previous card. the panel
    // stays up while alt is held and commits the selected window on release.
    //
    static void AltTabStep(bool backward);
    static void AltTabFinish();
    static void AltTabCancel();
    static bool IsTabSwitcherOpen();
    static bool TabBackdropFrame();   // kurono.wm.tabbackdrop: draw the switcher over its kept scene this pass
    static bool TabOpeningFullFrame(); // kurono.wm.tabopenfull: tell the pass loop this frame is a whole-output repaint
    // kurono.wm.tabopenkeep: may the first frame of an opening reuse the scene
    // the last frame left in the buffer? the caller repairs the pending damage in
    // the normal passes, then arms one whole-output pass (ArmKeepScene) that
    // copies that buffer aside and draws the switcher instead of compositing the
    // scene again.
    static bool TabOpenKeepFrame();
    static void ArmKeepScene();       // arm the whole-output copy for the next de_render_full
    static bool KeepSceneFrame();     // consume the flag: this pass skips the scene composite
    static void GrabTabThumbnails();  // grab every visible window's switcher thumbnail now
    // the overview reuses the alt-tab thumbnail cache: read a valid one, and
    // grab the ones currently on screen (safe), keeping hidden windows' last
    // thumbnail instead of sampling the wrong buffer.
    static bool TabThumb(int id, const unsigned int** px, int* w, int* h);
    static void GrabVisibleThumbnails();
    // one window by itself at full size, covered or not, title bar and soft corners included (premultiplied). draws
    // nothing. px is a WMMotion snapshot buffer that is reused; gen tells if it changed since.
    static bool Portrait(int id, unsigned int** px, int* w, int* h, unsigned int* gen);
    // draw the live-thumbnail switcher above the taskbar and motion overlay.
    static void RenderTabSwitcher();

    // show desktop (super+d)
    // minimize every ordinary window, or bring the ones this action hid back.
    //
    static void ToggleShowDesktop();
    static bool IsShowDesktop();

    // pin a stable per-app key for geometry memory once a client reports its
    // app id. wayland sets the icon right before the first frame.
    static void SetAppIcon(int id, int icon);
    static void BringToFront(int id);
    static void Focus(int id);
    static void SetTitle(int id, const char* title);
    static void MoveWindow(int id, int x, int y);
    static void ResizeWindow(int id, int w, int h);
    static void SetVisible(int id, bool visible);
    static void MarkDirty(int id);
    // damage the last painted footprint of every window that moved or is mid
    // animation, plus the last spring-visual bounds. called at the top of the
    // frame by the damage-only wallpaper path so it repaints the old pixels
    // before the window draws at its new place.
    static void CollectLastPaintedDamage();

    // multi-monitor
    // Which output a window currently lives on (by center point).
    static int  GetWindowMonitor(int id);
    // Reposition a window onto another monitor's rect, preserving its
    // offset within the old monitor where it fits. No-op if the index is
    // invalid or there is only one monitor.
    static void MoveWindowToMonitor(int win_id, int monitor_index);
    // virtual desktop resized (output layout / on-off / primary change). windows
    // follow their output: shifted by the output's origin delta, or pulled onto
    // the primary when their output went away. old_x/old_y are indexed by output
    // slot; swap_a/swap_b (>=0) say two slots exchanged identity.
    static void SetScreenSize(int w, int h);
    static void RelocateForOutputs(const int* old_x, const int* old_y, int swap_a, int swap_b);
    // after the desktop got a new logical size (ui scale / output change): keep
    // every window open, refit maximized ones, pull the rest inside their output's
    // work area.
    static void ClampAllToDesktop();
    static void SetOffscreen(bool on);   // kurono.wm.offscreen
    // a theme was applied or removed
    static void ThemeChanged();
    // what a titled window adds around its content
    static int DecoW();
    static int DecoH();

    // this opens a minimal context menu on a titlebar right-click, and
    // HandleContextMenuClick routes a later left click to it.
    static bool HandleRightClick(int mx, int my);
    static bool HandleContextMenuClick(int mx, int my);
    static bool IsContextMenuOpen();
    static void CloseContextMenu();
    // an app's own right-click menu over its window, same look as the title bar one
    static void OpenAppMenu(int win_id, int x, int y, const char* const* items, int n, void (*pick)(int win_id, int item));

    // query
    static int  GetWindowCount();
    static Window* GetWindows();
    static int  GetScreenWidth();
    static int  GetScreenHeight();
    static bool IsPointInWindow(Window* win, int px, int py);
    // the topmost window at a point, or -1. public so the workspace self test
    // can prove hidden windows take no input.
    static int  TopWindowAt(int px, int py);

    // desktop area (excluding taskbar)
    static int GetDesktopY();
    static int GetDesktopH();
    static int GetFocusedIndex();
    static void SetDesktopArea(int x, int y, int w, int h);

    // split mouse event api (used by desktopenvironment)
    static bool HandleMouseDown(int mx, int my);
    static void HandleMouseMove(int mx, int my);
    static void HandleMouseUp(int mx, int my);
    static void HandlePointerMove(int mx, int my);
    static void HandlePointerButton(int mx, int my, int button, bool pressed);
    // refresh which titlebar traffic-light button the pointer is over so the
    // render path can ease its hover/press.
    static void UpdateTitlebarHover(int mx, int my);
    static void BeginFrame();   // kurono.wm.tickonce: springs step once per frame, not per pass
    static void EndFrame();    // kurono.wm.tabtrack: marks after this are changes
    static void FrameTick();   // kurono.wm.tickearly: the frame's spring step, top of the first pass
    static void MorphFrameBegin();   // kurono.wm.morphdmg: predict + mark a morph's drawn rect, before the pass loop
    static void MorphKeepBegin();    // kurono.wm.morphkeep: take a morph's old picture from the frame buffer
    static void KeepPatchBlack(Window* w, int bx, int by, int bw, int bh);   // its corner/cursor patch
    static void FillBody(const Window* win, int x, int y, int w, int h, int r, uint32_t c);   // the body, not under a solid picture
    static uint32_t FrameSeq();   // counts the frames of the desktop
    static bool Hidden(int id);   // no pixel of it can be seen: minimised, on another workspace, or under one solid window
    static int OpaqueRects(Graphics::Rect* out, int max);   // kurono.gfx.wpocclude: opaque window insides
    static void RenderAll();

    // query drag state for render optimization (skip shadows during drag)
    static bool IsDragging();
    // true while any window is mid open/close/minimize/restore animation.
    // The damage-gated GUI loop forces continuous rendering while this holds
    // so animations never stall mid-flight.
    static bool HasActiveAnimations(bool with_snap = true);

    // minimize/unminimize pour into and out of the taskbar, so they draw in a
    // pass after the taskbar instead of inside Render().
    static void RenderMotionOverlay();

    // the taskbar asks how to draw a window's tile: scale (Q8, 256 = rest)
    // and a white flash alpha, given the tile rect so the wm can keep it
    // damaged. false when the tile is at rest.
    static bool TaskbarCatch(int win_id, int tx, int ty, int tw, int th,
                             int& sx_q8, int& sy_q8, int& flash);
    static WMAction GetCurrentAction();

    // during a titlebar drag the desktop minus the dragged window is composed once into
    // a backdrop, and each frame blits it and draws the window. it is invalidated when
    // anything behind changes.

    // true only while a left-button TITLEBAR drag (not resize) is active - 
    // the precondition for using the fast backdrop path.
    static bool IsWindowDragActive();
    // true when a valid backdrop snapshot exists for the current drag.
    static bool DragBackdropReady();
    // arm the next full render to omit the dragged window so the composed
    // frame can be snapshotted as the backdrop.
    static void BeginDragCapture();
    // copy the freshly composed (dragged-window-excluded) back buffer into
    // the backdrop buffer, allocating it lazily, and mark the backdrop ready.
    // clears the capture skip.
    static void CaptureDragBackdrop();
    // fast drag frame: blit the backdrop over the back buffer and draw only
    // the dragged window (and its shadow) on top, damaging just the union of
    // the window's previous and current footprints.
    static void RenderDragFast();
    // draw only the dragged window on top of the current back buffer (used on
    // the capture frame, after the backdrop snapshot, so frame 1 is complete).
    //
    static void RenderDraggedWindowOnly();
    // drop the backdrop so the next frame falls back to a full render. called
    // on drag end and by structural changes (open/close/focus/z-order).
    static void InvalidateDragBackdrop();
    // kurono.gfx.scissor=1: move the dragged window's pixels instead of
    // repainting both footprints. true when it did; the new rect must then be
    // marked for the present after the frame is drawn.
    static bool DragMoveByCopy(int* x, int* y, int* w, int* h);

    // create window with render/input callbacks, returns window id
    static int CreateWindow(const char* title, int x, int y, int w, int h,
        WindowRenderFunc render, WindowInputFunc input);

    // compositor configuration / animation
    // Re-read display.* and compositor.* keys from UIConfig and apply
    // to Graphics frame pacing + animation defaults.  Called by the
    // shell `kurono reload` command and by Settings.
    static void ReloadFromConfig();

    // Advance per-window animation phase, retire windows whose CLOSE
    // animation finished, hide windows whose MINIMIZE animation
    // finished.  Safe to call every frame; uses Timer::GetRealMs.
    static void TickAnimations();

    // Set per-window alpha (0..255).  255 = fully opaque.
    static void SetAlpha(int id, unsigned char a);
    static unsigned char GetAlpha(int id);

    // Set the taskbar anchor point used as the target of the minimize
    // animation for a window.  Defaults to the screen-bottom centre.
    static void SetTaskbarAnchor(int id, int x, int y);

private:
    static Window windows[WM_MAX_WINDOWS];
    static int window_count;
    static int next_id;
    static int focused_id;
    static int screen_width, screen_height;

    // drag state
    static WMAction current_action;
    static int action_window_id;
    static int drag_offset_x, drag_offset_y;
    static bool prev_mouse_down;
    static bool mouse_is_down;

    static bool ApplySavedGeometry(Window* win, const char* key);
    static void ApplySnap(Window* win, int edge, int dx, int dy, int dw, int dh);
    static void RenderTitlebar(Window* win);
    // window motion renderers; t is design-ms since the animation began.
    //
    static void RenderOpenMotion(Window* win, int t);
    static void RenderCloseMotion(Window* win, int t);
    static void RenderPourMotion(Window* win, int t, bool rising);
    // spring motion: draw a window from its snapshot(s) at the eased visual
    // rect, scale and opacity; capture a clean premultiplied snapshot.
    static void RenderFxWindow(Window* win);
    static bool FxCapture(Window* win, int x, int y, int w, int h, bool titlebar,
                          unsigned int** px, int* pw, int* ph, int r0 = 0, int r1 = -1,   // rows [r0, r1)
                          int kx = 0, int ky = 0, int kw = 0, int kh = 0);                   // kept inside
    static void RenderShadow(Window* win);
    // draw one settled (non-animated) window: optional shadow, body, titlebar,
    // border and content. shared by the main z-order loop and the dragged-only
    // fast path so both stay pixel-identical.
    static void RenderWindowBody(Window* win, bool with_shadow, bool with_content = true);
    static void UpdateContentArea(Window* win);
    static WMAction HitTest(Window* win, int px, int py);
    static void SortByZOrder();

    // multi-monitor: recompute win->monitor_id from its center point.
    static void UpdateWindowMonitor(Window* win);
    // render the window context menu (called at the end of Render).
    static void RenderContextMenu();
};
