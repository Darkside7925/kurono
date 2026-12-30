#ifndef KURONO_UI_WAYLAND_SERVER_H
#define KURONO_UI_WAYLAND_SERVER_H

#include "../kernel/types.h"


struct Window;

namespace WaylandServer {
    void DumpProtocolTrace();   // kurono.wltrace=1 ring dump
    void SetChildAlpha(bool on); // kurono.wl.childalpha=1: blend ARGB child subsurfaces
    bool ContentSolid(Window* win);     // its picture covers the whole content and nothing shows through
    bool SizeReady(Window* win);        // tells the client the size of its window, true once its picture has it
    void SetScissorDirectBlit(bool on); // kurono.wl.scdirect=1: old commit-time blit under gfx.scissor
    void SetSubsurfaceDamage(bool on);  // kurono.wl.subdamage=0: mark the whole window
    void SetCommitDirty(bool on);        // kurono.wl.commitdirty
    void SetSendLocks(bool on);          // kurono.wl.locks=0: caps and num lock are not told to clients
    // held while the desktop draws the whole scene. outside of it a surface only marks its damage.
    // a pass without a damage scissor (admin prompt, camera question, lock entry, sharing picker) is
    // part of this scene too, so the program's window is drawn in it. kurono.wl.scenepass=0 reverts
    // to the outside rule.
    struct ScenePass { ScenePass(); ~ScenePass(); };
    void SetScenePass(bool on);
    void SetDamageBlit(bool on); // kurono.wl.damageblit=1: clip the surface blit loop + SSE2 spans
    void SetDecoration(bool on); // kurono.wl.deco=0: no decoration answers
    void SetFullsize(bool on);  // kurono.wl.fullsize=1: new toplevels get the output size (bench)
    void SetPoolFree(bool on);  // kurono.wl.poolfree=1: unpin a wl_shm backing when the last client ref goes
    void SetDamageParts(bool on); // kurono.wl.dmgparts
    // kurono.gfx.onepass drag: a copied window carries its unrendered client damage with it.
    void MovePendingDamage(int win_id, int dx, int dy);
    void SetCommitFrame(bool on); // kurono.wl.commitframe=0: deliver every frame callback at commit.
    void SetAxisLog(bool on);   // kurono.wl.axislog=1: log each wheel forward and its target
    // kurono.wl.shadowreuse=1: grow-only size-classed surface shadows; keep the
    // old picture across a resize and copy only the committed damage.
    void SetShadowReuse(bool on);
    void SetShadowStat(bool on);    // kurono.wl.shadowstat=1: [wls] cost line/s
    // wl_shm reference census: live/made pool and buffer objects, their bytes,
    // and the per-surface shadow budget. for the memcensus leak line.
    void PoolCensus(int* pools_live, int* pools_made, uint64_t* pool_kb,
                    int* bufs_live, int* bufs_made, uint64_t* buf_kb,
                    uint64_t* shadow_kb);

    static const int WL_MAX_CLIENTS  = 256;
    static const int WL_MAX_OBJECTS  = 512;
    static const int WL_MAX_GLOBALS  = 16;

    // Outbound TX scratch per client.  Sized so that an entire batch of
    // wl_registry::global events (the worst inline burst) coalesces into
    // a single KernelInject call.
    static const int WL_TX_SCRATCH   = 4096;
    // a client that owes more than this has stopped reading: drop it. 16 of
    // its 64 KiB socket rings.
    static const int WL_TXQ_MAX      = 1 << 20;
    static const int WL_TXQ_CM       = 4;   // fd-carrying messages queued at once

    // Pending frame callbacks per client - drained on vsync.
    static const int WL_MAX_FRAME_CB = 64;

    enum InterfaceId : uint16_t {
        WL_DISPLAY            = 1,
        WL_REGISTRY           = 2,
        WL_COMPOSITOR         = 3,
        WL_SUBCOMPOSITOR      = 4,
        WL_SHM                = 5,
        WL_OUTPUT             = 6,
        WL_SEAT               = 7,
        WL_DATA_DEVICE_MGR    = 8,
        XDG_WM_BASE           = 9,
        ZWP_LINUX_DMABUF      = 10,
        ZXDG_DECORATION_MGR   = 11,
        WL_SURFACE            = 12,
        WL_BUFFER             = 13,
        WL_POINTER            = 14,
        WL_KEYBOARD           = 15,
        WL_TOUCH              = 16,
        XDG_SURFACE           = 17,
        XDG_TOPLEVEL          = 18,
        WL_CALLBACK           = 19,
        WL_SHM_POOL           = 20,
        WL_SUBSURFACE         = 21,
        WL_REGION             = 22,
        XDG_POSITIONER        = 23,
        XDG_POPUP             = 24,
        WL_DATA_DEVICE        = 25,
        WL_DATA_SOURCE        = 26,
        WL_DATA_OFFER         = 27,
        ZWP_PRIMARY_MGR       = 28,
        ZWP_PRIMARY_DEVICE    = 29,
        ZWP_PRIMARY_SOURCE    = 30,
        ZWP_PRIMARY_OFFER     = 31,
        ZWP_POINTER_GESTURES  = 50,   // zwp_pointer_gestures_v1 and its objects
        ZWP_GESTURE_SWIPE     = 51,
        ZWP_GESTURE_PINCH     = 52,
        ZWP_GESTURE_HOLD      = 53,
        ZXDG_TOPLEVEL_DECORATION = 32,
        KDE_DECORATION_MGR    = 40,      // org_kde_kwin_server_decoration_manager, what gtk asks
        KDE_DECORATION        = 41,
        ZWP_LINUX_BUFFER_PARAMS  = 33,   // zwp_linux_dmabuf_v1 buffer params
        ZWP_LINUX_DMABUF_FEEDBACK = 34,  // see wl_dmabuf.inc
    };

    struct DamageRect {
        int32_t x, y, w, h;
        bool    valid;
    };

    struct Object {
        uint32_t id;
        uint16_t iface;
        uint16_t version;
        bool     in_use;
        uint32_t parent_surface_id;
        uint32_t subsurface_parent;   // for WL_SUBSURFACE: the parent wl_surface id
        int32_t  subsurface_x, subsurface_y;  // wl_subsurface.set_position offset in parent
        int32_t  cm_x, cm_y, cm_w, cm_h;      // where this child's last commit was composited
        // For wl_surface objects: the bound Kurono WMWindow handle.
        void*    wm_window;
        int      width, height;
        // Accumulated damage bounding box for wl_surface, reset on commit.
        DamageRect damage;
        // the same as up to 4 parts, 0 = only the box counts: a page and its scrollbar are two narrow strips of a wide
        // window, and everything between them was copied and composited too.
        struct { int32_t x, y, w, h; } dpart[4];
        int      dparts;
        // For wl_surface: id of the pending frame callback (0 if none).
        uint32_t pending_frame_cb;
        // true once this surface has had one frame callback served. the first
        // is served at commit (the gecko/gtk first-paint handshake needs it
        // then); every later one waits for the next present so an idle page
        // is paced to the display rate instead of self-driving at ~1k fps
        // (kurono.wl.commitframe=0 reverts to commit-time delivery).
        bool     frame_cb_served;

        // shm pool backing: base pointer + byte size of the mapped pool.
        // populated by RegisterPoolMemory() once the fd transport supplies
        // a kernel-visible mapping; nullptr means "not yet mappable".
        const uint8_t* pool_base;
        uint32_t       pool_size;
        uint32_t       pool_map_size;   // bytes really mapped at pool_base; resize never exceeds it
        // for wl_buffer: geometry into its parent pool.
        uint32_t buf_pool_id;
        uint32_t buf_offset;
        uint32_t buf_stride;
        uint32_t buf_format;     // wl_shm format code (0 = ARGB8888)
        // the buffer keeps its own pool mapping: the protocol lets a client
        // destroy the wl_shm_pool right after create_buffer (mesa does), so a
        // commit-time lookup of the pool object would lose the pixels.
        const uint8_t* buf_base;
        uint32_t buf_base_size;
        // zwp_linux_dmabuf_v1 backing: a KLD dma-buf registry id (0 = an shm
        // pool buffer). the buffer object holds one dma-buf reference; the
        // pixels are read page by page from the frames on commit.
        uint32_t dmabuf_id;
        // surface fields: attached buffer id, hotspot offset and per-surface alpha. the
        // SCM_RIGHTS pool token (kurono.wl.poolfree=1) is stored as slot and pin id;
        // backing unpins after the last object dies.
        uint32_t pin_slot, pin_pin;
        // wl_surface.set_opaque_region: the part of an ARGB surface that is
        // fully opaque, in buffer coords. only a single add rect with no
        // subtract is tracked (firefox/gtk set one rect); anywhere else the
        // premultiplied per-pixel alpha decides.
        int32_t  opq_x, opq_y, opq_w, opq_h;
        bool     opq_valid;
        // wl_region bbox + add/sub counts, snapshotted by set_opaque_region.
        int32_t  reg_x0, reg_y0, reg_x1, reg_y1;
        int32_t  reg_adds, reg_subs;
        // commit-rate census for the benchmark harness (kurono.wltrace=1).
        uint32_t commit_n, commit_first_ms, commit_last_ms;
        uint32_t pending_buffer_id;
        // consume attach_pending on commit, so only a commit after an attach reads a buffer. a commit
        // without an attach must not re-read a pending buffer id, since that id can be destroyed and
        // reused.
        bool     attach_pending;
        int32_t  attach_x, attach_y;
        uint8_t  surf_alpha;
        bool     mapped;         // true once bridged to a wm window.
        // each surface keeps a shadow buffer that accumulates committed pixels. a damage-incremental
        // client attaches a fresh mostly-zero buffer each frame, so every blit reads the shadow.
        uint8_t* shadow;
        int32_t  shadow_w, shadow_h;
        // allocated shadow capacity in px (>= shadow_w/h; the row stride is
        // shadow_cap_w*4). kurono.wl.shadowreuse keeps it grow-only and rounded
        // to a size class so a resize drag reallocates a few times, not every
        // step. 0 = legacy exact-size allocation (shadow_w*4 stride).
        int32_t  shadow_cap_w, shadow_cap_h;
        uint32_t shadow_fmt;     // wl_shm format of the shadow pixels
        bool     shadow_filled;  // first full copy done - partial copies valid after
        uint32_t shadow_seq;     // bumped whenever shadow pixels change
        uint32_t nop_seq;        // shadow_seq the non-opaque bbox below was scanned at
        int32_t  nop_x0, nop_y0, nop_x1, nop_y1;   // bbox of alpha != 255, empty if x1 < x0
        // for wl_surface: window title from xdg_toplevel.set_title (stored on
        // the toplevel's parent surface, since the surface owns the bridged wm
        // window) plus an app-icon id resolved from set_app_id/set_title so the
        // wm titlebar + taskbar can show the app's own logo. 0xFF = no hint.
        char     title[48];
        uint8_t  app_icon_hint;
        bool dark_body;   // the client said its content is dark
        // for wl_surface: xdg_surface.set_window_geometry - the visible window
        // rect within the surface buffer (excludes csd shadow margins). blits
        // shift by -geo_x/-geo_y and the window is sized geo_w x geo_h, so the
        // margins never paint (they showed as a black band around firefox).
        // geo_w == 0 means never set (use the full buffer).
        int32_t  geo_x, geo_y;
        int32_t  geo_w, geo_h;
        // set_input_region with an empty region means input passes through. firefox's webrender output
        // subsurfaces are pure output layers, so hit testing skips them for the toplevel.
        bool     input_none;
        // for WL_REGION objects: whether any wl_region.add arrived - an
        // empty region on set_input_region is the pass-through marker.
        bool     region_has_rect;
        // the xdg_popup role fields: popup id, parent surface, configured geometry relative to parent,
        // and stacking order. firefox menus and gtk dropdowns are popups; without the role they landed in
        // stray centered window.
        uint32_t popup_obj;
        uint32_t popup_parent_sid;
        int32_t  popup_x, popup_y, popup_w, popup_h;
        uint32_t popup_xs;
        uint32_t popup_seq;
        bool     popup_grab;
        // for XDG_POSITIONER objects: the placement rules from set_size,
        // set_anchor_rect, set_anchor, set_gravity, set_constraint_adjustment
        // and set_offset.
        int32_t  pos_w, pos_h;
        int32_t  pos_ax, pos_ay, pos_aw, pos_ah;
        int32_t  pos_ox, pos_oy;
        uint32_t pos_anchor, pos_gravity, pos_cadj;
        // for a toplevel wl_surface: xdg_toplevel.set_parent's parent surface (a
        // dialog is placed over it), and the client's last committed window size,
        // so a client that resizes itself resizes its wm window.
        uint32_t tl_parent_sid;
        int32_t  tl_last_w, tl_last_h;
        // last size this server configured (wm resize/maximize sends a new one),
        // and when a titlebar close was last asked of the client (0 = never).
        int32_t  tl_cfg_w, tl_cfg_h;
        uint32_t tl_cfg_st;        // window state last told to the client: 0 normal, 1 maximized, 2 full screen
        uint8_t  tl_want;          // asked before the window exists: 1 maximized, 2 full screen
        bool     tl_csd;           // the client draws its own titlebar
        bool     tl_deco_said;     // it told us who draws it
        bool     tl_resync;        // first configure sent at bridge, matching frame not seen yet
        uint32_t tl_close_ms;
    };

    struct Client {
        bool     in_use;
        int      sd;
        uint32_t generation;     // bumped each (re)allocation, detects stale sd reuse
        Object   objects[WL_MAX_OBJECTS];
        int      object_high;    // highest slot ever used + 1 (lookup bound)
        uint8_t  rx_partial[8192];
        int      rx_partial_len;
        uint8_t  tx_scratch[WL_TX_SCRATCH];
        int      tx_len;
        // txq holds events that did not fit in the client's socket ring, oldest first,
        // bounded by WL_TXQ_MAX. a full ring means a slow reader, not a dead one; dropping
        // the tail would tear the stream. keymap fd metadata rides here too.
        uint8_t* txq;
        int      txq_len;
        int      txq_cap;
        int      txq_peak;       // most bytes owed in this backlog episode ([wltx] census)
        int      txq_cm_n;
        int      txq_cm_off[WL_TXQ_CM];
        int      txq_cm_len[WL_TXQ_CM];
        uint64_t txq_cm_base[WL_TXQ_CM];
        uint32_t txq_cm_size[WL_TXQ_CM];
        uint32_t frame_cb[WL_MAX_FRAME_CB];
        int      frame_cb_head;
        int      frame_cb_tail;
        uint32_t frame_go_ms;    // when it was last told to draw, see client_unseen
        // kurono.wl.rate=1: commits, those that changed pixels, frames of the screen that
        // carried a change, frame callbacks answered, since the last line
        uint32_t rt_commits, rt_changed, rt_shown, rt_go;
        uint64_t rt_commit_us, rt_wait_us, rt_turn_us; // when it last committed / commit to screen, callback to commit, summed
        uint64_t rt_go_us; uint32_t rt_turns;
        bool     rt_new;
        uint32_t serial_next;
        uint8_t  deco;           // decoration managers it bound, so it knows window states: 1 xdg, 2 kde
        bool     app;            // a program of this system, not firefox: picks its own window size
        bool     fatal;          // protocol error - drop on next dispatch
        // total wl_surface commits and their first/last ms, benchmark census.
        uint32_t commit_n, commit_first_ms, commit_last_ms;

        // keep every pointer and keyboard resource a client creates. firefox binds the seat twice, and
        // single-slot tracking sent everything to gecko's listener-less proxy. slot 0 aliases the ids.
        static const int WL_MAX_INPUT_RES = 8;
        uint32_t pointer_ids[WL_MAX_INPUT_RES];
        int      pointer_id_count;
        uint32_t keyboard_ids[WL_MAX_INPUT_RES];
        int      keyboard_id_count;
        // legacy single-id views: first live resource (0 = none). still used
        // by the quick has-a-pointer checks.
        uint32_t pointer_id;
        uint32_t keyboard_id;
        // id of the wl_surface currently holding pointer / keyboard focus
        // for this client, so we can emit leave before the next enter.
        uint32_t pointer_focus_sid;
        uint32_t keyboard_focus_sid;
        // data device resources (wl_data_device / zwp_primary_selection_device)
        // and the selection offer object currently announced to each.
        static const int WL_MAX_DATA_DEV = 4;
        uint32_t data_device_ids[WL_MAX_DATA_DEV];
        int      data_device_count;
        uint32_t primary_device_ids[WL_MAX_DATA_DEV];
        int      primary_device_count;
        uint32_t clip_offer_id;
        uint32_t primary_offer_id;
        // dense server-created id sequence for data offers (libwayland requires
        // 0xff000000, 0xff000001, ... per client).
        uint32_t clip_server_id_next;
    };

    void Init();

    // Listening socket descriptor for /system/run/user/1000/wayland-0.
    int  ListenSd();

    // Per-frame helpers - called by the compositor render loop.
    void DispatchPendingFrames();
    void DispatchFramesEarly();     // at the start of a gui frame; the calls inside it then have nothing left to do
    void SetRate(bool on);      // kurono.wl.rate=1
    void FramesDone();
    void DmabufReady(uint32_t ticket, int64_t result);   // see wl_dmabuf.inc
    void DmabufLost(int server);
    void PollClientLiveness();   // drop clients whose peer died, also while no frame renders
    void DamageAll();

    int  ClientCount();
    int  SurfaceCount();

    // attach a resolved wl_shm pool mapping so commit-time blits can read real pixels. the socket and
    // memfd layer resolves the SCM_RIGHTS fd and calls this with the base pointer and size.
    void RegisterPoolMemory(int sd, uint32_t pool_id,
                            const uint8_t* base, uint32_t size);

    // input entry points called by the mouse and keyboard pump. coordinates are global screen pixels,
    // buttons use evdev codes, keys use kurono key values translated to evdev, and mods is a bitmask.
    void ForwardPointerMotion(int gx, int gy);
    void ForwardPointerButton(int gx, int gy, int evdev_button, bool pressed);
    // axis 0 = vertical scroll; value is in wl axis units, 10 per wheel notch
    // (converted to wl_fixed on the wire). positive scrolls the content down.
    void ForwardPointerAxis(int gx, int gy, int axis, int value);
    // a kurono wheel step count (Mouse::Event::dz, the window event 3 delta):
    // positive = wheel UP, as usb hid reports it and as the native apps read
    // it. wl_pointer.axis has the opposite sign (positive = content down), so
    // every wheel forward goes through here, never straight to the axis.
    void ForwardWheelSteps(int gx, int gy, int steps);
    // take what two fingers scrolled since the last frame and hand it to the surface under the pointer as a finger
    // scroll with its real distance, axis_stop at the end. with no surface there: the whole notches it adds up to,
    // for a kernel window.
    int  PumpFinger(int gx, int gy);
    // a touchpad gesture for the program under the pointer (zwp_pointer_gestures_v1). kind 0 is
    // swipe, 1 is pinch, 2 is hold. the stage is 0 for begin, 1 for update and 2 for end.
    void PadGesture(int gx, int gy, int kind, int phase, int fingers, int a, int b, int c, int d);
    void ForwardKey(int key, bool pressed, uint32_t mods);

    // a native app changed the system clipboard / primary selection: offer
    // the new mime set to every wayland data device. called by the clipboard
    // manager hook, never from inside its lock.
    void NotifySystemClipboardChanged(bool primary);

    // resolve a selection offer announced to the client on compositor-side
    // socket `sd` and return a heap copy of the stored payload. used by the
    // alpine wayland bridge for a guest data_offer.receive.
    bool ClipboardGetForOffer(int sd, uint32_t offer_id, const char* mime,
                              uint8_t** out, uint32_t* out_len);

    // true when the wm window id belongs to a bridged wayland surface - the
    // desktop input path uses this to route raw key edges to ForwardKey
    // instead of the kurono char pipeline.
    bool IsWaylandWindow(int win_id);
    uint32_t PidOfWindow(int win_id);   // the kurono pid behind a bridged window, 0 none

    // the wm focused a window (click, dock, alt-tab, a new window): if it is a
    // bridged wayland window its client gets keyboard focus, and only it.
    void NotifyWmFocus(int win_id);

    // the user closed a bridged wayland window (titlebar button, menu): ask the
    // client with xdg_toplevel.close and keep the window until it goes. returns
    // false (the wm closes it itself) for a native window, a surface with no
    // toplevel role, or a second close within 5 s of the first (a hung client).
    bool RequestClose(int win_id);
    // a same-size configure to every window of our own programs: they re-read the theme on it
    void NudgeApps();

    // drop every client whose socket peer is the given (killed) process:
    // closes its bridged wm windows and frees the client slot, so a task
    // manager kill visibly closes the app instead of leaving a frozen husk
    // on screen. returns the number of clients dropped.
    int DropClientsOfPid(uint32_t pid);
    // same for one connection, by the server-side socket sd (the vm bridge)
    int DropClientOfSd(int sd);

    // Linux evdev button codes for ForwardPointerButton().
    static const int WL_BTN_LEFT   = 0x110;
    static const int WL_BTN_RIGHT  = 0x111;
    static const int WL_BTN_MIDDLE = 0x112;

    // modifier bitmask bits for ForwardKey()'s `mods` argument.
    static const uint32_t WL_MOD_SHIFT = 1u << 0;
    static const uint32_t WL_MOD_CTRL  = 1u << 1;
    static const uint32_t WL_MOD_ALT   = 1u << 2;
    static const uint32_t WL_MOD_META  = 1u << 3;
}

#endif
