#pragma once
#include "../kernel/types.h"

// enhanced graphics driver with 180hz support
// integrates with displaycontroller for high refresh rate rendering
// supports double buffering, vsync, and advanced rendering features

class Graphics {
public:
    enum RenderMode {
        SINGLE_BUFFER,
        DOUBLE_BUFFER,
        TRIPLE_BUFFER
    };

    enum BlendMode {
        BLEND_NONE,
        BLEND_ALPHA,
        BLEND_ADDITIVE,
        BLEND_MULTIPLY
    };

    struct DrawStats {
        uint32_t frames_rendered;
        uint32_t frames_dropped;
        uint32_t avg_frame_time_us;
        uint32_t last_frame_time_us;
        uint32_t target_fps;
        uint32_t current_fps;
        bool vsync_enabled;
    };

    static void Init(uintptr_t addr, uint32_t width, uint32_t height, uint32_t pitch, uint8_t bpp);
    static void ReinitForResolution(uintptr_t addr, uint32_t width, uint32_t height, uint32_t pitch, uint8_t bpp);
    // resync the compositor to the live bga hardware geometry after a host
    // window resize; true if a resync happened (caller relayouts).
    static bool SyncToHardwareGeometry();
    // multi-monitor (see outputs.h): turn the boot framebuffer into a virtual
    // desktop that spans every live output; false leaves the single-fb path alone.
    static bool EnableMultiOutput();
    static bool MultiActive();
    // resize the virtual desktop after Outputs::Layout / on-off changed.
    static bool RelayoutOutputs();
    // true once after a runtime relayout, so the gui loop re-pitches its buffers
    // without treating it as a resolution change that would close every window.
    static bool TakeMultiRelayout();
    // ui scale in percent (100/125/150/200...). the compositor lays out and draws
    // at the LOGICAL size (physical * 100 / pct) so every ui element scales as one
    // and the present step resamples to the hardware. needs double buffering; true
    // when the scale is now in effect.
    static bool SetUIScale(int pct);
    static int  GetUIScale();
    // settings asks for a new scale; the gui loop applies it at a safe point (top of
    // its frame) because it frees and re-sizes the back buffer.
    static void RequestUIScale(int pct);
    static void ApplyPendingUIScale();
    // runtime output arrangement, deferred to the gui loop like the scale (it
    // re-allocates the virtual desktop). ops: 1 on(a) 2 off(a) 3 primary(a)
    // 4 layout horizontal 5 layout vertical 6 swap(a,b) 7 config (below).
    static void RequestOutputOp(int op, int a, int b);
    // setup native mode: show a full frame the setup rendered for output i (w x h = its own pixels)
    static bool PresentOutputBuffer(int out, const uint32_t* px, int w, int h);
    // settings > displays: one op (7) for a whole staged configuration, all
    // indexed by the CURRENT slots: the new primary slot, per-slot on/off and
    // arranged position in physical px (primary at 0,0).
    static void RequestOutputConfig(int primary, const bool* on, const int* ax, const int* ay);
    static void ApplyPendingOutputOp();
    // after an op: the old per-slot origins so windows can follow their screen.
    static bool TakeOutputReloc(int* old_x, int* old_y, int* swap_a, int* swap_b);
    static void SetRenderMode(RenderMode mode);
    static RenderMode GetRenderMode();
    
    // frame management for high refresh rates
    static void BeginFrame();
    static void EndFrame();
    static void SetTargetFPS(uint32_t fps);
    static uint32_t GetTargetFPS();
    static uint32_t GetTargetFrameTimeMs();  // frame budget in ms (1000/hz) for adaptive gui pacing
    static void SetVirtioPresent(bool on);   // DisplayManager enables this for the accelerated backend
    static void PresentVirtioIfActive();     // gui loop calls after SwapBuffers; pushes the frame to the host gpu
    // record the damage box of the frame just swapped so the virtio transfer can
    // upload only that region instead of the whole screen. set by SwapBuffers
    // before it clears the dirty list.
    static void SetPresentDamage(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

    // force every present to transfer the WHOLE screen, as full-screen content
    // (video, games, animation) naturally does. the damage-aware path makes an
    // idle desktop's transfer tiny, which hides how expensive a real present
    // is - this reproduces the heavy case.
    static void SetForceFullPresent(bool on);
    static uint32_t DetectRefreshRate();  // measure via vsync timing, fallback 60 hz
    static uint32_t GetMonitorHz();       // last detected monitor refresh rate
    static bool     RefreshWasMeasured(); // DetectRefreshRate timed real vsync (not the 60 default)
    static bool IsFramebufferWC();        // true if fb is write-combining (bare-metal safe)
    static bool ShouldRender(); // frame pacing for 180hz
    static void WaitForVSync();
    
    // basic drawing
    static void Clear(uint32_t color);
    static void DrawPixel(int x, int y, uint32_t color);
    static uint32_t ReadPixel(int x, int y);
    static void BlendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
    static void FillRect(int x, int y, int w, int h, uint32_t color);
    static void FillRectRounded(int x, int y, int w, int h, int r, uint32_t color);
    static void FillRectAlpha(int x, int y, int w, int h, uint8_t a, uint32_t color);
    static void FillGradientV(int x, int y, int w, int h, uint32_t top, uint32_t bottom);
    
    // advanced drawing
    static void DrawLine(int x0, int y0, int x1, int y1, uint32_t color, int thickness = 1);
    static void DrawCircle(int cx, int cy, int radius, uint32_t color, bool filled = false);
    static void DrawEllipse(int cx, int cy, int rx, int ry, uint32_t color, bool filled = false);
    static void DrawPolygon(const int* points, int count, uint32_t color, bool filled = false);
    
    // effect rendering
    static void BlurRect(int x, int y, int w, int h, int radius);
    static void ApplyGlow(int x, int y, int w, int h, uint32_t color, int intensity);
    static void ApplyShadow(int x, int y, int w, int h, int offset_x, int offset_y, uint8_t alpha);
    
    // texture/image operations
    static void DrawImage(const uint8_t* image_data, int src_x, int src_y, int src_w, int src_h,
                         int dst_x, int dst_y, int dst_w, int dst_h);
    static void DrawImageScaled(const uint8_t* image_data, int img_w, int img_h, 
                               int x, int y, int w, int h);
    static void DrawImageRotated(const uint8_t* image_data, int img_w, int img_h,
                                int x, int y, float angle);
    
    // buffer management
    static void SwapBuffers();
    struct Rect { int x, y, w, h; };
    // atomic present of an explicit damage list (max 32 rects, NULL/0 => full)
    static void Present(const Rect* rects, int count);
    static uint8_t* GetActiveBuffer();
    static uint8_t* GetBackBuffer();
    static void ClearBackBuffer(uint32_t color);
    static void CopyRegion(int src_x, int src_y, int dst_x, int dst_y, int w, int h);
    
    // performance optimization
    static void SetClipRect(int x, int y, int w, int h);
    static void ClearClipRect();
    // nesting clip stack: PushClipRect intersects with the current clip and saves
    // the prior state; PopClipRect restores it. use these instead of Set/Clear
    // whenever one clipped region renders inside another (e.g. a window's content
    // render that itself clips a scroll panel) - a bare ClearClipRect would disarm
    // the outer clip and let inner content bleed onto the desktop.
    static void PushClipRect(int x, int y, int w, int h);
    static void PopClipRect();
    // the active clip, false when clipping is off (kui reads it so its own rasterizer stays inside)
    static bool GetClip(int& x, int& y, int& w, int& h) { x = clip_x; y = clip_y; w = clip_w; h = clip_h; return clipping_enabled; }

    // the damage scissor (default on; kurono.gfx.damage=0 reverts). each pass confines all drawing to
    // its damaged region, so the back buffer outside always matches what was presented.
    static void SetScissorEnabled(bool on);
    // kurono.gfx.fastblit (default on) routes hot pixel primitives through the SSE2 kernels.
    // kurono.gfx.fastblit=0 reverts all of them, and wayland spans also need kurono.wl.damageblit.
    // the kernels are bit-identical, so this only changes speed.
    static void SetFastBlit(bool on);
    static bool FastBlit();
    // hand FontTTF the compositor's text target (visible-box culling).
    static void RegisterFontTarget();
    static bool ScissorEnabled();
    static void SetScissor(int x, int y, int w, int h);
    static void ClearScissor();
    static bool GetScissor(int& x, int& y, int& w, int& h);   // false when no pass runs
    // the box a direct-buffer drawer may write: the scissor, else the screen.
    // a pass is running and this box lies wholly outside of it: drawing it would do nothing
    static bool OutsidePass(int x, int y, int w, int h);
    static void ScissorBounds(int& x0, int& y0, int& x1, int& y1);
    // kurono.gfx.damage2=1: a damage mark made while a pass runs is only the
    // part the pass did not paint; window content marks are not carried to the
    // next frame.
    static void SetDamage2(bool on);
    static bool Damage2();
    // while a window content callback runs, its raw FillRect marks are its own
    // repaint, not new damage: a real pass does not record them.
    static void SetContentDraw(bool on);
    // kurono.gfx.scissorcheck=N: compare scanned and back buffer on N cpu
    // presents after the first pass (0 = never); a mismatch turns it off.
    static void SetScissorCheckFrames(int n);
    // kurono.gfx.scissordebug=1: log the region of every pass after the first
    // (the first 64), to find what keeps adding damage during a frame.
    static void SetScissorDebug(bool on);
    // kurono.gfx.scissorverify=N: every Nth frame compare the partial frame
    // with a full repaint from scratch (test rig, costs a full frame).
    static void SetScissorVerifyEvery(int n);
    static int ScissorVerifyEvery();
    static bool ScissorDebug();
    static void SetBlendMode(BlendMode mode);
    static BlendMode GetBlendMode();
    
    // dirty region tracking for optimized rendering
    static void MarkDirty(int x, int y, int w, int h);
    // one full-screen damage rect until the next present (public for the
    // damage scissor passes and the flip repair).
    static void MarkFullScreenDirty();
    static void ClearDirtyRegions();
    static void RenderDirtyRegions();
    // active damage rects of the frame in progress. code that repaints cached
    // content (the desktop wallpaper) uses this to touch only the damaged
    // rows; 0 means nothing changed and the caller can skip entirely.
    static int GetDirtyRects(Rect* out, int max);
    // the damage marked for the frame in progress only, without the previous
    // frame's rects (the damage scissor passes).
    static int GetFrameDamage(Rect* out, int max);
    // rects marked from inside damage scissor passes (overlays that mark their own
    // footprint while drawing: menus, the control center, toasts) since the last
    // call; the call resets the list. RenderScissored repaints the previous frame's
    // set so a closed or moved overlay does not stay on screen.
    static int TakeScissorSelfDamage(Rect* out, int max);
    static void SetScissorSelfCarry(bool on);
    static bool ScissorSelfCarry();
    // dirty list overflow (more than DIRTY_REGION_CAP rects in one frame): merge into the
    // cheapest existing rect (default) or collapse to full screen (kurono.gfx.dirtymerge=0);
    // the counts since the last call, for the [flipwhy] line.
    static void SetDirtyMerge(bool on);
    static void SetDirtyPair(bool on);      // kurono.gfx.dirtypair=0: old overflow fold, duplicates recorded
    // no damage marks while on: a window capture draws, copies and restores the same pixels.
    static void SetMarkSuppress(bool on);
    static uint32_t MarkSeq();   // count of damage marks so far
    // gui frames with an empty damage list skip the page flip (default on).
    static void SetFlipEmptySkip(bool on);
    static uint32_t TakeFlipEmptySkips();
    static void TakeDirtyOverflowStats(uint32_t* overflows, uint32_t* collapses);
    // cumulative present counters (never reset), read by the gfx oracle: frames
    // presented by the cpu path, damage rects, bytes copied to the front buffer,
    // frames that copied the whole screen, dirty list overflows.
    struct PresentStats { uint64_t frames, rects, bytes, full_frames, overflows, collapses, max_rects; };   // max_rects: the longest dirty list at a present
    static void GetPresentStats(PresentStats* out);
    // take back rects marked this frame (exact match after clipping); false
    // when the frame is already full screen.
    static bool RemoveFrameDamage(const Rect* rr, int n);
    // move a block of the render target by (dx, dy), overlap safe.
    static void MoveRect(int x, int y, int w, int h, int dx, int dy);

    // wallpaper damage-only, on by default. kurono.gfx.damage=0 turns it off.
    // The desktop asks whether it may repaint only the damaged rows of its cached wallpaper. The crc
    // self-check below clears this, and the desktop then repaints one full frame, if the scanned and
    // compositor buffers disagree.
    static void SetWallpaperDamageOnly(bool on);
    static bool WallpaperDamageOnly();

    // present self-check: compare a crc of the visible scanned buffer with the compositor back buffer
    // for a number of frames. a mismatch disables the feature and logs the first differing offset.
    enum SelfCheckKind { SELFCHECK_NONE = 0, SELFCHECK_WPDAMAGE = 1, SELFCHECK_ZEROCOPY = 2, SELFCHECK_SCISSOR = 3 };
    static void ArmSelfCheck(int kind, int frames);
    static int  SelfCheckFramesLeft();

    // zero-copy present (kurono.igpu.zerocopy=1, default off): render into write-back ram that the
    // display scans through a ggtt window, and publish damage with clflush. refuses unless 32 bpp,
    // scale 100, no virtio present and no a11y filter.
    static bool ZeroCopyEnter(char* why, int whylen);
    static void ZeroCopyLeave();
    static bool ZeroCopyActive();
    // bytes of the buffer zero-copy renders into (and the driver scans).
    static size_t GetBufferBytes();
    // the driver registers these: suspend runs before the compositor frees or
    // reallocates its buffers (relayout/scale/mode change) and restores any
    // redirected scanout; present runs after a zero-copy frame's damage was
    // flushed, so the driver can arm a deferred plane flip on the first
    // complete frame.
    typedef void (*ZeroCopyHook)();
    static void SetZeroCopyHooks(ZeroCopyHook suspend, ZeroCopyHook present);

    // qemu test hook (kurono.igpu.zctest=1 / =wc): run the zero-copy present
    // machinery without an intel display. mode 1 renders into a write-back ram
    // buffer and copies damage to the framebuffer (the safe design); mode 2
    // renders straight into the wc framebuffer to reproduce the old slowdown
    // (measurement only, never used by the production path).
    static bool ZeroCopyTestStart(int mode, char* why, int whylen);
    static bool ZeroCopyTestMode();

    // page flip present (kurono.igpu.flip=1, default off): the driver copies damage into the idle
    // scanout buffer and flips PLANE_SURF at vblank, never drawing into scanned memory. the present
    // hook gets the damage and returns false to use the cpu path.
    typedef bool (*FlipPresentHook)(const Rect* rects, int count);
    static void SetFlipHooks(FlipPresentHook present, ZeroCopyHook suspend);
    // one optional damage sink called at the end of every present path with the
    // frame's dirty-rect list (count 0 / full = whole frame). the KLD display
    // bridge uses it; null (the default) changes nothing.
    typedef void (*AuxPresentHook)(const Rect* rects, int count, bool full);
    static void SetAuxPresentHook(AuxPresentHook hook);
    // the KLD primary output scans ordinary PMM RAM: never WC-remap it or
    // read the BGA geometry (which would switch us back to the native fb).
    static bool ViaVirtio();     // the picture goes to a virtio card: nobody else can draw on it
    static void SetFramebufferIsRam(bool on);
    // leave the multi-output virtual desktop (KLD detach restore).
    static void LeaveMultiOutput();
    // the clipped physical damage union published by the last present.
    static bool GetPresentDamage(uint32_t* x, uint32_t* y, uint32_t* w, uint32_t* h);
    static bool FlipHooked();
    // the direct flip back buffer changes at every present, so nobody may keep its address across
    // SwapBuffers. SetBackStale makes the touch hook copy the stale parts; PaintsFromBelow does the
    // rest outside n boxes.
    typedef void (*BackTouchHook)(const Rect* painted, int n);
    static void SetBackTouchHook(BackTouchHook hook);
    static void SetFlipBack(uint8_t* p);
    static void SetBackStale(bool on);
    static void PaintsFromBelow(const int* boxes, int n);
    static void CopyBackToFront();     // the whole back buffer into the framebuffer, no filter
    static bool InGuiFrame();
    static bool AuxPresentHooked();
    // why the compositor state cannot feed a flip right now (scale, filters,
    // single buffer, virtio). false + reason, or true.
    static bool FlipUsable(char* why, int whylen);
    // the per-output tone (filter, contrast, dim, night light) the cpu present
    // applies, for a flip copy: a signature that changes with any of it (0 =
    // none anywhere), whether output `out` has any, and one converted row.
    static uint32_t ToneSignature();
    static bool ToneActive(int out);
    static void ToneRow(uint32_t* dst, const uint32_t* src, int n, int out);
    // one pixel of the same tone (filter + dim + night light), for the magnifier
    // lens frame which shades the unzoomed source pixel by pixel.
    static uint32_t TonePixel(uint32_t c, int out);
    // make the next frame a full re-render (safe to call inside a present).
    static void RequestFullRepaint();
    // the gui loop and the shell pump (which renders from inside other
    // threads' syscalls when the gui looks starved) never draw at the same
    // time: the gui brackets its frame, the pump asks first and backs off
    // while the gui is in a frame.
    static void GuiFrameEnter();
    static void GuiFrameLeave();
    static bool PumpEnter();
    static void PumpLeave();
    // restore/release the accelerated present paths (page flip, zero-copy)
    // before a scanout buffer or geometry change. a live pipe relight calls
    // this; the flip driver re-arms itself once the layout settles.
    static void ZcSuspendIfActive();
    // the framebuffer the cpu present writes (gop, bga or the multi output
    // virtual desktop). the qemu flip test uses it as its stand-in scanout.
    static uint8_t* GetFrontBuffer();

    // global UI dirty signal: separate from MarkDirty, which feeds the region list during a render.
    // any code that changes on-screen state calls MarkUIDirty(); the loop reads ConsumeUIDirty()
    // once per frame.
    static void     MarkUIDirty();
    static uint32_t UIDirtyCount();        // current value (no clear)
    static bool     ConsumeUIDirty();      // true if dirty since last call; clears
    static void*    LastUIDirtyCaller();   // return address of the latest MarkUIDirty
    // ask for one frame at real time `ms` (e.g. a cursor blink edge) without
    // marking the ui dirty every frame until then. the gui loop polls it.
    static void     RequestFrameAt(uint32_t ms);
    static bool     ConsumeFrameDue(uint32_t now_ms);
    // presented-frame counter, read by the warm-switch watchdog heartbeat to
    // tell a live desktop from a wedged one
    static uint32_t FrameCount();

    // information
    static int GetWidth();
    static int GetPhysicalWidth();
    static int GetPhysicalHeight();
    static uint32_t GetPhysicalPitch();
    static int GetHeight();
    static uint32_t GetPitch();
    static uint8_t GetBpp();
    static uint8_t* GetBuffer();
    static void SetBuffer(uint8_t* addr);
    // draw somewhere else for a while: GetBuffer and GetBackBuffer both give addr until null is set.
    static void SetCaptureTarget(uint8_t* addr);
    // kurono.gfx.onepass: clip all drawing to a list of disjoint boxes.
    enum { CLIP_MAX = 256 };
    static void SetClipRegion(const Rect* boxes, int n);
    static void ClearClipRegion();
    static bool ClipRegionOn();
    static bool ClipRegionHit(int x, int y);
    static bool ClipRegionIntersects(int x, int y, int w, int h);
    static int  ClipRegionCount();
    static Rect ClipRegionBox(int i);
    static bool PushClipRegion();
    static void PopClipRegion();
    static int  IntersectClipRegion(int x0, int y0, int x1, int y1);
    static const DrawStats& GetDrawStats();
    
    // color utilities
    static uint32_t RGB(uint8_t r, uint8_t g, uint8_t b);
    static uint32_t RGBA(uint8_t r, uint8_t g, uint8_t b, uint8_t a);
    static void ColorToRGB(uint32_t color, uint8_t& r, uint8_t& g, uint8_t& b);
    static uint32_t BlendColors(uint32_t src, uint32_t dst, uint8_t alpha);
    static uint32_t InterpolateColor(uint32_t c1, uint32_t c2, float t);

    static inline void FillRoundedRect(int x, int y, int w, int h, int r, uint32_t c) {
        FillRectRounded(x, y, w, h, r, c);
    }
    static inline void FillCircle(int cx, int cy, int r, uint32_t c) {
        DrawCircle(cx, cy, r, c, true);
    }
    static inline void DrawRect(int x, int y, int w, int h, uint32_t c) {
        DrawLine(x, y, x+w-1, y, c);
        DrawLine(x, y+h-1, x+w-1, y+h-1, c);
        DrawLine(x, y, x, y+h-1, c);
        DrawLine(x+w-1, y, x+w-1, y+h-1, c);
    }

    // text rendering - delegates to fontttf w/ bitmap fallback
    static void DrawString(int x, int y, const char* s, uint32_t fg, uint32_t bg);

    // accessibility post-processing applied just before SwapBuffers copies
    // the back buffer to the framebuffer.  Modes:
    //   0 = off, 1 = protanopia, 2 = deuteranopia, 3 = tritanopia, 4 = grayscale
    static void SetColorFilter(int mode);
    static int  GetColorFilter();
    static void SetHighContrast(bool on);
    static void SetBrightness(int pct);   // software dim 10..100 (%)
    static int  GetBrightness();
    // per-output software dim, indexed like Outputs (0 = primary). the single
    // output path uses slot 0; multi output dims each panel on its own.
    static void SetOutputBrightness(int output, int pct);
    static int  GetOutputBrightness(int output);
    // warm night-light tint 0..100 applied on the way to the panel.
    static void SetNightLight(int pct);
    static int  GetNightLight();

private:
    static uint8_t* fb_addr;
    static uint8_t* back_buffer;
    static uint8_t* active_buffer;
    static size_t   back_buffer_size;   // track for pmm freeing
    static uint32_t fb_width;
    static uint32_t fb_height;
    static uint32_t fb_pitch;
    static uint8_t fb_bpp;
    
    static RenderMode render_mode;
    static BlendMode blend_mode;
    
    // frame timing - 64-bit μs to avoid wrap (uint32 wraps every ~71 min)
    static uint32_t target_frame_time_us;
    static uint64_t last_frame_time;
    static uint32_t frame_count;
    static uint64_t fps_sample_time;
    static DrawStats draw_stats;
    
    // bare-metal state
    static bool fb_wc_active;     // true if fb pages are write-combining
    static uint32_t monitor_hz;   // last detected monitor hz (0 = unknown)
    
    // clipping
    static int clip_x;
    static int clip_y;
    static int clip_w;
    static int clip_h;
    static bool clipping_enabled;
    // saved clip states for PushClipRect/PopClipRect (fixed depth - render nesting
    // is shallow: desktop -> window -> content -> scroll panel).
    struct ClipSave { int x, y, w, h; bool enabled; };
    static ClipSave clip_stack[16];
    static int clip_sp;
    
    // dirty regions for optimized rendering
    struct DirtyRegion {
        int x, y, w, h;
        bool active;
    };
    // larger cap = fewer forced coalesces of unrelated small rects
    static const int DIRTY_REGION_CAP = 64;
    static DirtyRegion dirty_regions[DIRTY_REGION_CAP];
    static int dirty_count;
    // previous frame's damage, kept so a damage-only wallpaper pass can repaint
    // under things that disappeared after they were last drawn (closing menus,
    // fading toasts, animation frames). filled by ClearDirtyRegions.
    static DirtyRegion dirty_prev[DIRTY_REGION_CAP];
    static int dirty_prev_count;
    // once total damage crosses a sane fraction of the screen we stop tracking
    // individual rects and present the whole frame; reset by ClearDirtyRegions
    static bool full_screen_dirty;
    // running sum of damaged pixels this frame (64-bit, overflow-safe)
    static uint64_t dirty_area_total;
    
    // internal helpers
    static void SwapBuffersBody();          // cpu present path, wrapped by SwapBuffers
    static void SelfCheckWpTick();          // scanned vs back crc after a cpu present
    static void SelfCheckScissorTick();     // the same for the damage scissor
    static void ZcFlushRects(const Rect* rects, int count);   // clflush damage
    static void ZcMirrorRects(const Rect* rects, int count);  // keep the check reference in sync
    static void ZcCopyRects(const Rect* rects, int count);    // qemu test present
    static bool ZcSelfCheckTick();          // scanned vs back crc on a zero-copy frame
    static bool IsPointInBounds(int x, int y);
    static void ClipRect(int& x, int& y, int& w, int& h);
    static void DrawPixelUnsafe(int x, int y, uint32_t color);
    static void DrawPixelBlended(int x, int y, uint32_t color, uint8_t alpha);
    static uint32_t GetPixelUnsafe(int x, int y);
    
    // line drawing algorithms
    static void DrawLineBresenham(int x0, int y0, int x1, int y1, uint32_t color);
    static void DrawThickLine(int x0, int y0, int x1, int y1, uint32_t color, int thickness);
    
    // circle/ellipse helpers
    static void PlotCirclePoints(int cx, int cy, int x, int y, uint32_t color, bool filled);
    static void PlotEllipsePoints(int cx, int cy, int x, int y, uint32_t color, bool filled);
};
