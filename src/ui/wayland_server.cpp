#include "wayland_server.h"
#include "../system/limits.h"
extern bool g_fftrace;   // linux_syscall.cpp
#include "../store/app_sandbox.h"
#include "../proc/scheduler.h"   // FindProcessByPid for the store trial
#include "../proc/kernel_processes.h"   // FramePoke
#include "../proc/spinlock.h"   // frame-callback ring lock
static bool g_wl_childalpha = false;   // kurono.wl.childalpha=1
static bool g_wl_dragging = false;     // a client's own titlebar moves the window right now
static bool g_wl_deco = true;          // kurono.wl.deco=0 turns the decoration protocols off
static bool g_wl_fullsize = false;     // kurono.wl.fullsize=1
static bool g_wl_axislog = false;      // kurono.wl.axislog=1
// wl_shm reference census (memcensus line): pool/buffer objects and bytes. the
// memfd-side counts come from LinuxSyscall::ShmKinds.
static uint32_t g_pp_pools_live = 0, g_pp_pools_made = 0;
static uint32_t g_pp_bufs_live = 0,  g_pp_bufs_made = 0;
static uint64_t g_pp_pool_kb = 0, g_pp_buf_kb = 0;
static bool g_wl_poolfree = false;   // kurono.wl.poolfree=1
static bool g_wl_rate = false;         // kurono.wl.rate=1
static bool g_wl_scenepass = true;     // kurono.wl.scenepass=0
static int  g_wl_pass = 0;             // the desktop draws the scene right now
static bool g_wl_commitdirty = true;   // kurono.wl.commitdirty=0: a commit that marks only its rects does not say the ui is dirty
static bool g_wl_subdamage = true;  // kurono.wl.subdamage=0: a subsurface commit marks the whole window
static bool g_wl_scdirect = false;   // kurono.wl.scdirect=1: blit commits straight into the back buffer under gfx.scissor, as before
static bool g_wl_damageblit = false; // kurono.wl.damageblit=1: hoisted clip bounds + SSE2 spans in blit_argb
static bool g_wl_shadowreuse = false; // kurono.wl.shadowreuse=1: grow-only size-classed shadows
// kurono.wl.commitframe=0 delivers every wl_surface.frame callback at commit. by
// default the first callback of a surface rides its commit for the gtk/gecko
// first-paint handshake; repeats wait for next present, so a static page stays at display rate.
static bool g_wl_commitframe = true;
// kurono.wl.shadowstat=1: one [wls] line/s with the shadow alloc/copy cost.
static bool g_wl_shadowstat = false;
static uint32_t g_ss_t0_ms = 0, g_ss_commits = 0, g_ss_resizes = 0, g_ss_allocs = 0;
static uint64_t g_ss_alloc_us = 0, g_ss_copy_us = 0, g_ss_copy_kb = 0;
#include "../net/unix_socket.h"
#include "../linux/linux_syscall.h"   // ShmUnpinPin, wl_shm pin release
#include "../linux/gpu_env.h"
#include "../kernel/kld_dri_proto.h"
#include "../system/key_layouts.h"   // settings keyboard layout keymaps
#include "xkb_keymap_us.h"        // compiled us keymap for wl_keyboard.keymap
#include "../drivers/serial.h"
#include "ap_help.h"
#include "drag_log.h"
#include "frame_cost.h"
#include "kcast.h"
#include "blit_simd.h"   // kurono.wl.damageblit SSE2 spans
#include "../drivers/disklog.h"       // eager log off at first paint
#include "../fs/kvfs.h"
#include "../kernel/time.h"
#include "../drivers/graphics.h"     // framebuffer blit target
#include "../drivers/outputs.h"      // wl_output reports the primary output
#include "../kernel/heap.h"          // per-surface shadow buffers
#include "../kernel/pmm.h"           // page-aligned keymap backing
#include "../drivers/timer.h"        // pit-tick ms timestamps for frame cbs
#include "gfx_trace.h"               // kurono.wl.shadowstat timestamps
extern volatile bool g_wltrace;      // kurono.wltrace=1 (linux_syscall.cpp)
#include "window_manager.h"          // bridge surfaces to wm windows
#include "gui_lock.h"                // g_gui_lock: the client requests vs the render
#include "app_icons.h"               // per-app window logo ids
#include "../drivers/keyboard.h"     // Key enum -> linux evdev keycode map
#include "../drivers/mouse.h"        // live pointer pos for the scroll thunk
#include "../system/clipboard.h"     // system clipboard store + history
#include "../kernel/kld_dri.h"       // zwp_linux_dmabuf_v1 buffers read their dma-buf frames
#include "touch_ui.h"              // touchpad gestures
#include "../system/ui_config.h"   // kinetic scrolling

// the client mmaps the keymap fd from offset 0, and a memfd maps whole pages
// from its base, so the backing must start on a page. the embedded array does
// not, and clients read the bytes in front of it ("unexpected non-ASCII
// character"). copy it once into page-aligned memory shared by every client.
static const uint8_t* keymap_backing(uint32_t* len) {
    // the layout picked in settings: a page-aligned compiled keymap.
    if (const uint8_t* k = KeyLayouts::WaylandKeymap(len)) return k;
    *len = g_xkb_keymap_us_len;
    static uint8_t* page = nullptr;
    if (!page) {
        uint8_t* p = (uint8_t*)PMM::AllocBytes(g_xkb_keymap_us_len);
        if (!p) return g_xkb_keymap_us;
        for (uint32_t i = 0; i < g_xkb_keymap_us_len; i++) p[i] = g_xkb_keymap_us[i];
        page = p;
    }
    return page;
}

extern volatile bool g_wltrace;   // kurono.wltrace=1
namespace {

using namespace WaylandServer;

// per-window unrendered client damage marked by a commit (screen rects).
// DragMoveByCopy shifts these with the copied window, so a commit that landed
// before the move is still painted at the window's new place. cleared when the
// window's render thunk draws the shadow.
struct WlPendDmg { int win; int n; Graphics::Rect r[16]; };
static WlPendDmg g_wpd[64];
static WlPendDmg* wpd_find(int win) {
    for (int i = 0; i < 64; i++) if (g_wpd[i].win == win) return &g_wpd[i];
    return nullptr;
}
static WlPendDmg* wpd_get(int win) {
    if (win <= 0) return nullptr;
    if (WlPendDmg* p = wpd_find(win)) return p;
    for (int i = 0; i < 64; i++) if (!g_wpd[i].win) { g_wpd[i].win = win; g_wpd[i].n = 0; return &g_wpd[i]; }
    static int s_rr = 0;
    WlPendDmg* p = &g_wpd[s_rr++ & 63];
    p->win = win; p->n = 0;
    return p;
}
static void wpd_add(int win, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    const int fw = (int)Graphics::GetWidth(), fh = (int)Graphics::GetHeight();
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fw) w = fw - x;
    if (y + h > fh) h = fh - y;
    if (w <= 0 || h <= 0) return;
    WlPendDmg* p = wpd_get(win);
    if (!p) return;
    if (p->n > 0 && p->n < 16) { p->r[p->n++] = Graphics::Rect{ x, y, w, h }; return; }
    if (p->n == 0) { p->r[0] = Graphics::Rect{ x, y, w, h }; p->n = 1; return; }
    int bx0 = x, by0 = y, bx1 = x + w, by1 = y + h;
    for (int i = 0; i < p->n; i++) {
        if (p->r[i].x < bx0) bx0 = p->r[i].x;
        if (p->r[i].y < by0) by0 = p->r[i].y;
        if (p->r[i].x + p->r[i].w > bx1) bx1 = p->r[i].x + p->r[i].w;
        if (p->r[i].y + p->r[i].h > by1) by1 = p->r[i].y + p->r[i].h;
    }
    p->r[0] = Graphics::Rect{ bx0, by0, bx1 - bx0, by1 - by0 };
    p->n = 1;
}
static void wpd_clear(int win) {
    if (WlPendDmg* p = wpd_find(win)) { p->win = 0; p->n = 0; }
}

// per-connection state is ~96 kb (the object table dominates). clients come
// and go with apps, so the slots are pointers allocated on connect and freed
// on disconnect; an idle compositor keeps only the 16-entry pointer array.
// the client table is chunked: 16-slot pointer chunks allocated on demand and never moved,
// so a Client* and its slot index stay valid; g_ncap is the slot count of the allocated chunks
constexpr int CL_CHUNK = 16;
Client** g_cl_chunks[WL_MAX_CLIENTS / CL_CHUNK];
int      g_ncap = 0;
Client*  g_cl_null = nullptr;
inline Client** cl_ref(int i) {
    if (i < 0 || i >= g_ncap) { g_cl_null = nullptr; return &g_cl_null; }
    return &g_cl_chunks[i / CL_CHUNK][i % CL_CHUNK];
}
bool cl_grow() {
    int n = g_ncap / CL_CHUNK;
    if (n >= WL_MAX_CLIENTS / CL_CHUNK) { Limits::Full(Limits::WLCLIENTS); return false; }
    Limits::Used(Limits::WLCLIENTS, (uint32_t)(n + 1) * CL_CHUNK);
    Client** ch = (Client**)KernelHeap::Alloc(sizeof(Client*) * CL_CHUNK);
    if (!ch) return false;
    memset(ch, 0, sizeof(Client*) * CL_CHUNK);
    g_cl_chunks[n] = ch;
    g_ncap += CL_CHUNK;
    return true;
}
int    g_listen_sd = -1;

// Coarse mono-clock cache, refreshed on each on_data / DispatchPendingFrames
// entry so per-event tagging avoids a syscall per event.
uint32_t g_now_ms = 0;

inline void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

inline uint32_t get32(const uint8_t* p) {
    return (uint32_t)p[0]       | ((uint32_t)p[1] << 8) |
          ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

inline void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

inline uint16_t get16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

inline int str_len(const char* s) { int n = 0; while (s[n]) n++; return n; }

Client* client_for_sd(int sd) {
    if (sd < 0) return nullptr;
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (c && c->in_use && c->sd == sd) return c;
    }
    return nullptr;
}

// client-controlled sizes are bounded here. a surface or buffer edge longer
// than WL_MAX_EDGE, a buffer above WL_MAX_BUF_PX pixels (a 64 MiB shadow) or
// all shadows together above WL_MAX_SHADOW_TOTAL bytes is refused, so a client
// cannot exhaust the kernel heap with 1 GiB shadows.
constexpr int32_t  WL_MAX_EDGE         = 16384;
constexpr uint64_t WL_MAX_BUF_PX       = 16ull * 1024 * 1024;
constexpr uint64_t WL_MAX_SHADOW_TOTAL = 512ull * 1024 * 1024;
uint64_t g_shadow_bytes = 0;

// bytes a shadow allocation holds. capacity dims when set (kurono.wl.shadowreuse),
// the logical size otherwise.
inline uint64_t shadow_bytes(const Object& o) {
    uint64_t w = o.shadow_cap_w > 0 ? (uint64_t)o.shadow_cap_w : (uint64_t)o.shadow_w;
    uint64_t h = o.shadow_cap_h > 0 ? (uint64_t)o.shadow_cap_h : (uint64_t)o.shadow_h;
    return w * h * 4u;
}

// row stride of a shadow allocation in bytes.
inline uint32_t shadow_stride(const Object& o) {
    int32_t w = o.shadow_cap_w > 0 ? o.shadow_cap_w : o.shadow_w;
    return (uint32_t)w * 4u;
}

// free a surface shadow and give its bytes back to the global budget.
inline void shadow_release(Object& o) {
    if (o.shadow) {
        KernelHeap::Free(o.shadow);
        uint64_t b = shadow_bytes(o);
        g_shadow_bytes = (g_shadow_bytes > b) ? g_shadow_bytes - b : 0;
    }
    o.shadow = nullptr;
    o.shadow_w = 0; o.shadow_h = 0;
    o.shadow_cap_w = 0; o.shadow_cap_h = 0;
}

// size class for a shadow capacity: 1/8 slack, 64 px granularity. a resize drag
// steps a few px per commit, so exact-size shadows reallocated and zeroed a
// whole frame buffer on every step; with this they cross a class every ~1/8 of
// the size instead.
inline int32_t shadow_class(int32_t v) {
    if (v <= 0) return 0;
    int64_t want = (int64_t)v + (int64_t)v / 8 + 63;
    want &= ~(int64_t)63;
    if (want > WL_MAX_EDGE) want = WL_MAX_EDGE;
    if (want < 64) want = 64;
    return (int32_t)want;
}

// clamp a client int32 into [lo, hi].
inline int32_t wl_clamp(int64_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : (int32_t)v);
}

// zero the extended bookkeeping on a fresh object slot, so a reused slot never inherits a stale
// pool pointer or buffer geometry.
inline void clear_obj_ext(Object& o) {
    o.pool_base         = nullptr;
    o.pool_size         = 0;
    o.pool_map_size     = 0;
    o.buf_pool_id       = 0;
    o.buf_offset        = 0;
    o.buf_stride        = 0;
    o.buf_format        = 0;
    o.buf_base          = nullptr;
    o.buf_base_size     = 0;
    o.dmabuf_id         = 0;
    o.pin_slot = 0; o.pin_pin = 0;
    o.opq_valid         = false;
    o.opq_x = 0; o.opq_y = 0; o.opq_w = 0; o.opq_h = 0;
    o.reg_x0 = 0; o.reg_y0 = 0; o.reg_x1 = 0; o.reg_y1 = 0;
    o.reg_adds = 0; o.reg_subs = 0;
    o.commit_n = 0; o.commit_first_ms = 0; o.commit_last_ms = 0;
    o.pending_buffer_id = 0;
    o.attach_pending    = false;
    o.attach_x          = 0;
    o.attach_y          = 0;
    o.surf_alpha        = 255;
    o.mapped            = false;
    o.subsurface_parent = 0;
    o.subsurface_x      = 0;
    o.subsurface_y      = 0;
    o.cm_x = o.cm_y = o.cm_w = o.cm_h = 0;
    // free a stale shadow from a recycled slot (fresh g_clients are bss-zero,
    // so a garbage pointer is impossible on first use).
    shadow_release(o);
    o.shadow_cap_w  = 0;
    o.shadow_cap_h  = 0;
    o.shadow_fmt    = 0;
    o.shadow_seq    = 0;
    o.nop_seq       = 0;
    o.nop_x0 = 1; o.nop_y0 = 1; o.nop_x1 = 0; o.nop_y1 = 0;
    o.shadow_filled = false;
    o.title[0]      = 0;
    o.app_icon_hint = 0xFF;
    o.dark_body = false;
    o.geo_x = 0; o.geo_y = 0;
    o.geo_w = 0; o.geo_h = 0;
    o.input_none      = false;
    o.region_has_rect = false;
    o.popup_obj = 0; o.popup_parent_sid = 0;
    o.popup_x = 0; o.popup_y = 0; o.popup_w = 0; o.popup_h = 0;
    o.popup_xs = 0; o.popup_seq = 0; o.popup_grab = false;
    o.pos_w = 0; o.pos_h = 0;
    o.pos_ax = 0; o.pos_ay = 0; o.pos_aw = 0; o.pos_ah = 0;
    o.pos_ox = 0; o.pos_oy = 0;
    o.pos_anchor = 0; o.pos_gravity = 0; o.pos_cadj = 0;
    o.tl_parent_sid = 0; o.tl_last_w = 0; o.tl_last_h = 0;
    o.tl_cfg_w = 0; o.tl_cfg_h = 0; o.tl_close_ms = 0; o.tl_resync = false; o.tl_cfg_st = 0; o.tl_want = 0; o.tl_csd = false; o.tl_deco_said = false;
}

void clip_client_dropped(int sd);   // selection / offer cleanup, defined below

void reset_client_state(Client* c, int sd) {
    c->in_use         = true;
    c->sd             = sd;
    c->generation    += 1;
    c->object_high    = 1;
    c->rx_partial_len = 0;
    c->tx_len         = 0;
    c->txq_len        = 0;   // the buffer itself is kept for the new connection
    c->txq_cm_n       = 0;
    c->txq_peak       = 0;
    c->frame_cb_head  = 0;
    c->frame_cb_tail  = 0;
    c->frame_go_ms    = 0;
    c->rt_commits = c->rt_changed = c->rt_shown = c->rt_go = c->rt_turns = 0;
    c->rt_commit_us = c->rt_wait_us = c->rt_turn_us = c->rt_go_us = 0; c->rt_new = false;
    c->serial_next    = 1;
    c->deco           = 0;
    c->app            = false;
    c->fatal          = false;
    c->commit_n = 0; c->commit_first_ms = 0; c->commit_last_ms = 0;
    // input resources / focus start empty.
    c->pointer_id          = 0;
    c->keyboard_id         = 0;
    c->pointer_id_count    = 0;
    c->keyboard_id_count   = 0;
    for (int i = 0; i < Client::WL_MAX_INPUT_RES; i++) {
        c->pointer_ids[i]  = 0;
        c->keyboard_ids[i] = 0;
    }
    c->pointer_focus_sid   = 0;
    c->keyboard_focus_sid  = 0;
    c->data_device_count   = 0;
    c->primary_device_count = 0;
    for (int i = 0; i < Client::WL_MAX_DATA_DEV; i++) {
        c->data_device_ids[i] = 0;
        c->primary_device_ids[i] = 0;
    }
    c->clip_offer_id       = 0;
    c->primary_offer_id    = 0;
    c->clip_server_id_next = 0;
    // Object id 1 = wl_display, always live. the previous client's shadows
    // are freed here: slots past the new object_high would otherwise keep
    // them forever.
    for (int i = 0; i < WL_MAX_OBJECTS; i++) {
        c->objects[i].in_use = false;
        shadow_release(c->objects[i]);
    }
    Object& d = c->objects[0];
    d.id      = 1;
    d.iface   = WL_DISPLAY;
    d.version = 1;
    d.in_use  = true;
    d.wm_window = nullptr;
    d.width = d.height = 0;
    d.parent_surface_id = 0;
    d.damage.valid = false;
    d.pending_frame_cb = 0;
    clear_obj_ext(d);
}

Client* alloc_client(int sd) {
    // First, evict any stale entry holding this sd.  The listening socket
    // layer recycles sd numbers when a client disconnects.
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (c && c->in_use && c->sd == sd) {
            clip_client_dropped(sd);   // stale connection's clipboard objects
            reset_client_state(c, sd);
            return c;
        }
    }
    for (int i = 0; i < g_ncap; i++) {
        if (!(*cl_ref(i))) {
            Client* c = (Client*)KernelHeap::Alloc(sizeof(Client));
            if (!c) return nullptr;
            memset(c, 0, sizeof(Client));
            c->sd = -1;
            (*cl_ref(i)) = c;
        }
        Client* c = (*cl_ref(i));
        if (!c->in_use) {
            reset_client_state(c, sd);
            return c;
        }
    }
    // table full: add a chunk and take its first slot
    int first = g_ncap;
    if (!cl_grow()) return nullptr;
    Client* c = (Client*)KernelHeap::Alloc(sizeof(Client));
    if (!c) return nullptr;
    memset(c, 0, sizeof(Client));
    c->sd = -1;
    (*cl_ref(first)) = c;
    reset_client_state(c, sd);
    return c;
}

void log_commit_census(Client* c) {
    if (!c || !g_wltrace) return;
    if (c->commit_n >= 2) {
        uint32_t span = c->commit_last_ms - c->commit_first_ms;
        SerialLogger::Log("Wayland: client commits="); SerialLogger::LogDec((int)c->commit_n);
        SerialLogger::Log(" span_ms="); SerialLogger::LogDec((int)span);
        SerialLogger::Log(" fps="); SerialLogger::LogDec(span ? (int)(((uint64_t)(c->commit_n - 1) * 1000ull) / span) : 0);
        SerialLogger::Log("\r\n");
    }
    for (int i = 0; i < c->object_high; i++) {
        Object& o = c->objects[i];
        if (!o.in_use || o.iface != WL_SURFACE || o.commit_n < 2) continue;
        uint32_t span = o.commit_last_ms - o.commit_first_ms;
        SerialLogger::Log("Wayland: surf="); SerialLogger::LogDec((int)o.id);
        SerialLogger::Log(" commits="); SerialLogger::LogDec((int)o.commit_n);
        SerialLogger::Log(" span_ms="); SerialLogger::LogDec((int)span);
        SerialLogger::Log(" fps="); SerialLogger::LogDec(span ? (int)(((uint64_t)(o.commit_n - 1) * 1000ull) / span) : 0);
        SerialLogger::Log("\r\n");
    }
}

// true while any live client still names this exact SCM_RIGHTS pass (a pool or
// one of its buffers carries the token). the last object drops the pass pin;
// slot reuse cannot alias because the pin id is unique per pass.
bool pin_token_refed(uint32_t slot, uint32_t pin) {
    if (!pin) return false;
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        for (int j = 0; j < c->object_high; j++) {
            Object& o = c->objects[j];
            if (!o.in_use) continue;
            if ((o.iface == WL_SHM_POOL || o.iface == WL_BUFFER) &&
                o.pin_slot == slot && o.pin_pin == pin) return true;
        }
    }
    return false;
}
void pool_unpin_token(uint32_t slot, uint32_t pin) {
    if (!g_wl_poolfree || !pin) return;
    if (pin_token_refed(slot, pin)) return;
    LinuxSyscall::ShmUnpinPin(slot, pin);
}
// a dropped client names no more pools: release every pass it held. its own
// objects are skipped because c->in_use is already false.
void pool_release_client(Client* c) {
    if (!g_wl_poolfree || !c) return;
    for (int i = 0; i < c->object_high; i++) {
        Object& o = c->objects[i];
        if (!o.in_use) continue;
        if (o.iface == WL_SHM_POOL || o.iface == WL_BUFFER)
            pool_unpin_token(o.pin_slot, o.pin_pin);
    }
}

// subtract a closing client's live shm objects from the census. called once at
// each drop path; protocol destroys already decremented their own objects.
void pool_account_client(Client* c) {
    if (!c) return;
    for (int i = 0; i < c->object_high; i++) {
        Object& o = c->objects[i];
        if (!o.in_use) continue;
        if (o.iface == WL_SHM_POOL) {
            uint64_t b = o.pool_map_size ? o.pool_map_size : o.pool_size;
            if (g_pp_pools_live) g_pp_pools_live--;
            g_pp_pool_kb = (g_pp_pool_kb > (b >> 10)) ? g_pp_pool_kb - (b >> 10) : 0;
        } else if (o.iface == WL_BUFFER) {
            uint64_t b = (uint64_t)o.buf_stride * (uint64_t)(o.height > 0 ? o.height : 0);
            if (g_pp_bufs_live) g_pp_bufs_live--;
            g_pp_buf_kb = (g_pp_buf_kb > (b >> 10)) ? g_pp_buf_kb - (b >> 10) : 0;
        }
    }
}

static void held_forget(Client* c, Object& o);          // wl_dmabuf.inc
static void held_forget_client(Client* c);

void destroy_obj(Client* c, uint32_t id);   // defined below
void drop_client(Client* c, const char* why = nullptr) {
    log_commit_census(c);
    if (!c || !c->in_use) return;
    // diag: a drop closes the client's socket, which is what a proxied gtk
    // connection sees as eof on the compositor fd (firefox's WaylandProxy then
    // reports "Failed to read data from compositor"). name the cause AND the
    // caller, plus the unix slot generation so a recycled sd shows up.
    SerialLogger::Log("[wldrop] sd="); SerialLogger::LogDec(c->sd);
    SerialLogger::Log(" why="); SerialLogger::Log(why ? why : "?");
    SerialLogger::Log(" sgen="); SerialLogger::LogDec(UnixSocket::Gen(c->sd));
    SerialLogger::Log(" refs="); SerialLogger::LogDec(UnixSocket::Refs(c->sd));
    SerialLogger::Log(" fatal="); SerialLogger::LogDec(c->fatal ? 1 : 0);
    SerialLogger::Log(" gen="); SerialLogger::LogDec((int)c->generation);
    SerialLogger::Log(" objs="); SerialLogger::LogDec(c->object_high);
    { UnixSocket::Credentials cr; if (UnixSocket::GetPeerCred(c->sd, &cr) == 0) {
        SerialLogger::Log(" cpid="); SerialLogger::LogDec((int)cr.pid); } }
    SerialLogger::Log("\r\n");
    // a real client (or a protocol error) going away is what the proxy sees as
    // a dead compositor: keep the last protocol window for the crash note.
    if (g_wltrace && (c->fatal || c->object_high > 4)) {
        SerialLogger::Log("[wldump] drop sd="); SerialLogger::LogDec(c->sd);
        SerialLogger::Log(" fatal="); SerialLogger::LogDec(c->fatal ? 1 : 0);
        SerialLogger::Log("\r\n");
        WaylandServer::DumpProtocolTrace();
    }
    // a client that goes away (crash, kill -9, a plain exit with its window open) must take its
    // bridged windows with it: only DropClientsOfPid and DropClientOfSd destroyed the surfaces
    // first, every other caller (the liveness probe, a fatal protocol error) dropped the
    // connection and left the window on screen with nothing behind it (found by the gfx
    // oracle: still there after 10 s).
    {
        int high = c->object_high;
        for (int j = 0; j < high; j++) {
            Object& o = c->objects[j];
            if (o.in_use && o.iface == WL_SURFACE && o.wm_window) destroy_obj(c, o.id);
        }
    }
    pool_account_client(c);
    held_forget_client(c);
    // every dma-buf reference this connection held (buffers, buffer params)
    for (int j = 0; j < c->object_high; j++) {
        Object& o = c->objects[j];
        if (o.in_use && o.dmabuf_id) { KldDri::DmabufUnref(o.dmabuf_id); o.dmabuf_id = 0; }
    }
    int sd = c->sd;
    c->in_use = false;
    pool_release_client(c);
    c->sd = -1;
    clip_client_dropped(sd);   // sources/offers/pulls/writes of this connection
    // a dropped client's shadows went unfreed until its slot was reused.
    for (int i = 0; i < WL_MAX_OBJECTS; i++) shadow_release(c->objects[i]);
    c->tx_len = 0;
    c->rx_partial_len = 0;
    if (c->txq) KernelHeap::Free(c->txq);
    c->txq = nullptr; c->txq_len = 0; c->txq_cap = 0; c->txq_cm_n = 0;
    UnixSocket::Close(sd);
    // the slot's 96 kb goes back to the heap; the next client allocates its own.
    for (int i = 0; i < g_ncap; i++) {
        if ((*cl_ref(i)) == c) { (*cl_ref(i)) = nullptr; break; }
    }
    KernelHeap::Free(c);
}

Object* find_obj(Client* c, uint32_t id) {
    if (id == 0) return nullptr;
    for (int i = 0; i < c->object_high; i++) {
        if (c->objects[i].in_use && c->objects[i].id == id) return &c->objects[i];
    }
    return nullptr;
}

int find_obj_slot(Client* c, uint32_t id) {
    if (id == 0) return -1;
    for (int i = 0; i < c->object_high; i++) {
        if (c->objects[i].in_use && c->objects[i].id == id) return i;
    }
    return -1;
}

bool register_obj(Client* c, uint32_t id, uint16_t iface, uint16_t version) {
    if (id == 0) return false;
    // Detect ID collision.
    if (find_obj(c, id)) return false;
    // Reuse a free slot if one exists.
    for (int i = 0; i < c->object_high; i++) {
        if (!c->objects[i].in_use) {
            Object& o = c->objects[i];
            o.id = id; o.iface = iface; o.version = version;
            o.in_use = true; o.wm_window = nullptr;
            o.width = 0; o.height = 0;
            o.parent_surface_id = 0;
            o.damage.valid = false;
            o.pending_frame_cb = 0;
            o.frame_cb_served = false;   // fresh surface: first callback still rides the commit
            clear_obj_ext(o);
            return true;
        }
    }
    if (c->object_high >= WL_MAX_OBJECTS) { Limits::Full(Limits::WLOBJECTS); return false; }
    Limits::Used(Limits::WLOBJECTS, (uint32_t)c->object_high + 1);
    Object& o = c->objects[c->object_high++];
    o.id = id; o.iface = iface; o.version = version;
    o.in_use = true; o.wm_window = nullptr;
    o.width = 0; o.height = 0;
    o.parent_surface_id = 0;
    o.damage.valid = false;
    o.pending_frame_cb = 0;
    o.frame_cb_served = false;   // fresh surface: first callback still rides the commit
    clear_obj_ext(o);
    return true;
}

// forward decl: drop a window-id -> surface mapping entry. defined with the
// blit helpers further down.
void winmap_clear(int win_id);

void send_event(Client* c, uint32_t object_id, uint16_t opcode, const uint8_t* payload, uint16_t payload_len);   // defined below
// kurono.wltrace=1: protocol trace kept in RAM. printing each message live
// changed the timing enough to hide the black-window race (6/6 good boots with
// it vs ~50% black without), so record now and print on demand.
struct WltEnt { uint32_t ms; uint8_t dir; uint8_t sd; uint16_t iface; uint32_t id; uint16_t op; uint32_t a0, a1; };
constexpr uint32_t WLT_SLOTS = 4096;
WltEnt g_wlt[WLT_SLOTS];
uint32_t g_wlt_n = 0;      // entries ever recorded
inline uint32_t get32(const uint8_t* p);
void wlt_note(int dir, int sd, uint32_t id, uint16_t iface, uint16_t op, uint32_t a0, uint32_t a1) {
    // ring: keep the NEWEST window (a crash at t seconds is what a dump needs;
    // keeping the first window buried it under megabytes of startup traffic).
    WltEnt* e = &g_wlt[g_wlt_n % WLT_SLOTS];
    e->ms = Timer::GetRealMs(); e->dir = (uint8_t)dir; e->sd = (uint8_t)sd; e->iface = iface;
    e->id = id; e->op = op; e->a0 = a0; e->a1 = a1;
    g_wlt_n++;
}
void mark_tree_root_dirty(Client* c, Object* surf);   // defined with the surface-tree helpers
void destroy_obj(Client* c, uint32_t id) {
    int slot = find_obj_slot(c, id);
    if (slot < 0) return;
    Object& o = c->objects[slot];
    // a subsurface or popup leaving the tree: repaint the window it was
    // composited onto, or a hidden tooltip / closed menu stays on screen.
    if (o.iface == WL_SUBSURFACE) {
        Object* wrapped = find_obj(c, o.parent_surface_id);
        if (wrapped) mark_tree_root_dirty(c, wrapped);
    } else if (o.iface == XDG_POPUP) {
        Object* ps = find_obj(c, o.parent_surface_id);
        if (ps && ps->iface == WL_SURFACE && ps->popup_obj == id) {
            mark_tree_root_dirty(c, ps);
            ps->popup_obj = 0;
            ps->popup_grab = false;
        }
    }
    // a dma-buf buffer / buffer params object holds one dma-buf reference: drop
    // it with the object, so a client that destroys its buffer frees the frames.
    //
    if (o.iface == WL_BUFFER || o.iface == WL_SURFACE) held_forget(c, o);
    if ((o.iface == WL_BUFFER || o.iface == ZWP_LINUX_BUFFER_PARAMS) && o.dmabuf_id) {
        KldDri::DmabufUnref(o.dmabuf_id);
        o.dmabuf_id = 0;
    }
    // Cascade: children whose parent is this surface get unparented.
    if (o.iface == WL_SURFACE) {
        if (!o.wm_window) mark_tree_root_dirty(c, &o);
        for (int i = 0; i < c->object_high; i++) {
            if (c->objects[i].in_use &&
                c->objects[i].parent_surface_id == id) {
                c->objects[i].parent_surface_id = 0;
            }
            // a recycled id must not inherit this surface's subsurfaces or
            // popups.
            if (c->objects[i].in_use && c->objects[i].iface == WL_SUBSURFACE &&
                c->objects[i].subsurface_parent == id)
                c->objects[i].subsurface_parent = 0;
            if (c->objects[i].in_use && c->objects[i].iface == WL_SURFACE &&
                c->objects[i].popup_parent_sid == id) {
                c->objects[i].popup_obj = 0;
                c->objects[i].popup_parent_sid = 0;
            }
        }
        // drop focus references BEFORE closing the window: the close refocuses
        // another window, which reaches set_keyboard_focus.
        if (c->pointer_focus_sid  == id) c->pointer_focus_sid  = 0;
        if (c->keyboard_focus_sid == id) c->keyboard_focus_sid = 0;
        // tear down the bridged wm window so the on-screen rect goes
        // away with the surface. wm_window holds the window id.
        if (o.wm_window) {
            int wid = (int)(intptr_t)o.wm_window;
            WindowManager::CloseWindow(wid);
            winmap_clear(wid);
        }
        // drop focus references so input forwarding doesn't target a
        // dead surface.
        if (c->pointer_focus_sid  == id) c->pointer_focus_sid  = 0;
        if (c->keyboard_focus_sid == id) c->keyboard_focus_sid = 0;
    }
    // a destroyed wl_pointer/wl_keyboard is removed from the broadcast list
    // (and the legacy first-slot alias refreshed).
    if (o.iface == WL_POINTER) {
        int w = 0;
        for (int i = 0; i < c->pointer_id_count; i++)
            if (c->pointer_ids[i] != id) c->pointer_ids[w++] = c->pointer_ids[i];
        c->pointer_id_count = w;
        c->pointer_id = (w > 0) ? c->pointer_ids[0] : 0;
    }
    if (o.iface == WL_KEYBOARD) {
        int w = 0;
        for (int i = 0; i < c->keyboard_id_count; i++)
            if (c->keyboard_ids[i] != id) c->keyboard_ids[w++] = c->keyboard_ids[i];
        c->keyboard_id_count = w;
        c->keyboard_id = (w > 0) ? c->keyboard_ids[0] : 0;
    }
    // send delete id events for client-made object ids. a client keeps an id as a zombie
    // until it gets one. wl_callback is the exception: it has no destroy request, so
    // sending delete id for one arrives at an unknown id and becomes a fatal protocol error.
    if (id < 0xFF000000u && !c->fatal && o.iface != WL_CALLBACK) {
        uint8_t did[4]; put32(did, id);
        send_event(c, 1, 1, did, 4);
    }
    o.in_use = false;
    o.wm_window = nullptr;
    o.pending_frame_cb = 0;
    o.damage.valid = false;
    // release the shadow with the surface (a dead slot may never be reused,
    // so waiting for clear_obj_ext would leak).
    shadow_release(o);
    o.shadow_filled = false;
    // Tighten object_high if we just freed the topmost slot.
    while (c->object_high > 1 && !c->objects[c->object_high - 1].in_use) {
        c->object_high--;
    }
}

// Append raw bytes to per-client TX scratch.  Returns false if the buffer
// would overflow - caller flushes and retries.  Header + payload are
// always written contiguously so we never split an event across two
// KernelInject calls.
bool tx_append(Client* c, const uint8_t* data, int len) {
    if (len < 0) return false;
    if (c->tx_len + len > WL_TX_SCRATCH) return false;
    for (int i = 0; i < len; i++) c->tx_scratch[c->tx_len + i] = data[i];
    c->tx_len += len;
    return true;
}

// the client send backlog. when the ring is full, the unsent tail waits in order and
// drains as the client reads, instead of being dropped and tearing an event in half.
// only a client that falls far behind is given up.
static int g_wltx_logs;   // [wltx] lines this boot (capped)

static void wltx_log(Client* c, const char* what, int bytes) {
    if (g_wltx_logs >= 48) return;
    g_wltx_logs++;
    SerialLogger::Log("[wltx] sd="); SerialLogger::LogDec(c->sd);
    SerialLogger::Log(" "); SerialLogger::Log(what);
    SerialLogger::Log(" bytes="); SerialLogger::LogDec(bytes);
    SerialLogger::Log(" peak="); SerialLogger::LogDec(c->txq_peak);
    SerialLogger::Log("\r\n");
}

static bool txq_push(Client* c, const uint8_t* d, int len) {
    if (len <= 0) return true;
    if (c->txq_len + len > WL_TXQ_MAX) {
        wltx_log(c, "backlog over the cap, client stopped reading", c->txq_len + len);
        c->fatal = true;
        return false;
    }
    if (c->txq_len + len > c->txq_cap) {
        int nc = c->txq_cap ? c->txq_cap : 16384;
        while (nc < c->txq_len + len) nc *= 2;
        if (nc > WL_TXQ_MAX) nc = WL_TXQ_MAX;
        uint8_t* nb = (uint8_t*)KernelHeap::Alloc((size_t)nc);
        if (!nb) {
            wltx_log(c, "backlog alloc failed", c->txq_len + len);
            c->fatal = true;
            return false;
        }
        for (int i = 0; i < c->txq_len; i++) nb[i] = c->txq[i];
        if (c->txq) KernelHeap::Free(c->txq);
        c->txq = nb;
        c->txq_cap = nc;
    }
    if (c->txq_len == 0) { c->txq_peak = 0; wltx_log(c, "ring full, backlog", len); }
    for (int i = 0; i < len; i++) c->txq[c->txq_len + i] = d[i];
    c->txq_len += len;
    if (c->txq_len > c->txq_peak) c->txq_peak = c->txq_len;
    return true;
}

// send the backlog oldest first, as far as the ring has room. false only when
// the socket is gone (c->fatal set).
static bool txq_drain(Client* c) {
    int done = 0;
    while (done < c->txq_len) {
        int n, want;
        bool cm = c->txq_cm_n > 0 && c->txq_cm_off[0] == done;
        if (cm) {
            // the fd rides the first byte that goes out; a short write sends
            // the rest of that message as plain bytes on the next turn.
            UnixSocket::ControlMsg kcm = {};
            kcm.passed_fd_count    = 1;
            kcm.passed_fds[0]      = 1;
            kcm.passed_shm_base[0] = c->txq_cm_base[0];
            kcm.passed_shm_size[0] = c->txq_cm_size[0];
            want = c->txq_cm_len[0];
            n = UnixSocket::KernelInjectMsg(c->sd, c->txq + done, want, &kcm);
        } else {
            want = (c->txq_cm_n > 0 ? c->txq_cm_off[0] : c->txq_len) - done;
            n = UnixSocket::KernelInject(c->sd, c->txq + done, want);
        }
        if (n == UnixSocket::INJECT_RETRY) break;
        if (n < 0) { c->fatal = true; return false; }
        if (n == 0) break;
        if (cm) {
            for (int k = 1; k < c->txq_cm_n; k++) {
                c->txq_cm_off[k - 1]  = c->txq_cm_off[k];
                c->txq_cm_len[k - 1]  = c->txq_cm_len[k];
                c->txq_cm_base[k - 1] = c->txq_cm_base[k];
                c->txq_cm_size[k - 1] = c->txq_cm_size[k];
            }
            c->txq_cm_n--;
        }
        done += n;
        if (n < want) break;   // ring full again
    }
    if (done > 0) {
        int rem = c->txq_len - done;
        for (int i = 0; i < rem; i++) c->txq[i] = c->txq[done + i];
        c->txq_len = rem;
        for (int k = 0; k < c->txq_cm_n; k++) c->txq_cm_off[k] -= done;
        if (rem == 0) wltx_log(c, "backlog drained", 0);
    }
    return true;
}

void tx_flush(Client* c) {
    if (c->txq_len > 0 && !txq_drain(c)) { c->tx_len = 0; return; }
    if (c->tx_len <= 0) return;
    int sent = 0;
    if (c->txq_len == 0) {   // nothing older waiting: straight to the ring
        int n = UnixSocket::KernelInject(c->sd, c->tx_scratch, c->tx_len);
        if (n == UnixSocket::INJECT_RETRY) n = 0;
        if (n < 0) { c->fatal = true; c->tx_len = 0; return; }
        sent = n;
    }
    if (sent < c->tx_len) txq_push(c, c->tx_scratch + sent, c->tx_len - sent);
    c->tx_len = 0;
}

// queue one fd-carrying message (the wl_keyboard.keymap) behind the backlog,
// or send it now when nothing is waiting. its shm backing is all the fd needs.
static void tx_send_keymap(Client* c, const uint8_t* msg, int len, uint64_t base, uint32_t size) {
    tx_flush(c);
    if (c->fatal) return;
    int sent = 0;
    if (c->txq_len == 0) {
        UnixSocket::ControlMsg kcm = {};
        kcm.passed_fd_count    = 1;
        kcm.passed_fds[0]      = 1;              // sender-fd slot, unused
        kcm.passed_shm_base[0] = base;
        kcm.passed_shm_size[0] = size;
        int n = UnixSocket::KernelInjectMsg(c->sd, msg, len, &kcm);
        if (n == UnixSocket::INJECT_RETRY) n = 0;
        if (n < 0) { c->fatal = true; return; }
        sent = n;
        if (sent > 0) { txq_push(c, msg + sent, len - sent); return; }   // fd went with the first part
    }
    if (c->txq_cm_n >= WL_TXQ_CM) {
        wltx_log(c, "too many queued fd messages", c->txq_len);
        c->fatal = true;
        return;
    }
    int at = c->txq_len;
    if (!txq_push(c, msg, len)) return;
    c->txq_cm_off[c->txq_cm_n]  = at;
    c->txq_cm_len[c->txq_cm_n]  = len;
    c->txq_cm_base[c->txq_cm_n] = base;
    c->txq_cm_size[c->txq_cm_n] = size;
    c->txq_cm_n++;
}

// Queue one Wayland event into the per-client TX scratch.  Auto-flushes
// the scratch when the next event would overflow.  Header is 8 bytes:
// object_id(u32) | opcode(u16) | total_size(u16).
void send_event(Client* c, uint32_t object_id, uint16_t opcode,
                const uint8_t* payload, uint16_t payload_len) {
    if (g_wltrace) {   // kurono.wltrace=1: silent ring, dumped later
        Object* eo = find_obj(c, object_id);
        wlt_note(1, c->sd, object_id, eo ? eo->iface : 0xFFFF, opcode,
                 payload_len >= 4 ? get32(payload) : 0, payload_len >= 8 ? get32(payload + 4) : 0);
    }
    int needed = 8 + (int)payload_len;
    if (needed > WL_TX_SCRATCH) return;        // pathological
    if (c->tx_len + needed > WL_TX_SCRATCH) tx_flush(c);
    if (c->fatal) return;
    // tx_flush always empties the scratch, into the ring or the backlog. if it
    // ever did not, writing on would overrun it and skipping the event would
    // tear the stream: neither is allowed.
    if (c->tx_len + needed > WL_TX_SCRATCH) {
        wltx_log(c, "scratch still full after a flush", c->tx_len);
        c->fatal = true;
        return;
    }
    uint8_t* p = c->tx_scratch + c->tx_len;
    put32(p, object_id);
    put16(p + 4, opcode);
    put16(p + 6, (uint16_t)(payload_len + 8));
    c->tx_len += 8;
    if (payload_len > 0) {
        for (int i = 0; i < (int)payload_len; i++) {
            c->tx_scratch[c->tx_len + i] = payload[i];
        }
        c->tx_len += payload_len;
    }
}

// Send wl_display::error event (opcode 0): object_id(u32) | code(u32) |
// string(len + bytes + NUL + pad-to-4).
void send_display_error(Client* c, uint32_t object_id, uint32_t code,
                        const char* msg) {
    // a wl_display.error is fatal for the client connection and is exactly what
    // the wayland-proxy turns into "Compositor ... crashed": name it.
    SerialLogger::Log("[wlerr] sd="); SerialLogger::LogDec(c ? c->sd : -1);
    SerialLogger::Log(" obj="); SerialLogger::LogDec((int)object_id);
    SerialLogger::Log(" code="); SerialLogger::LogDec((int)code);
    SerialLogger::Log(" msg="); SerialLogger::Log(msg ? msg : "");
    SerialLogger::Log("\r\n");
    int slen = str_len(msg);
    int with_nul = slen + 1;
    int padded   = (with_nul + 3) & ~3;
    int payload  = 4 + 4 + 4 + padded;
    if (payload > 200) { c->fatal = true; return; }
    uint8_t buf[256];
    int p = 0;
    put32(buf + p, object_id); p += 4;
    put32(buf + p, code);      p += 4;
    put32(buf + p, (uint32_t)with_nul); p += 4;
    for (int i = 0; i < slen; i++) buf[p++] = (uint8_t)msg[i];
    buf[p++] = 0;
    while ((p - 12) < padded) buf[p++] = 0;
    send_event(c, 1, 0, buf, (uint16_t)p);
    c->fatal = true;                           // protocol error is terminal
}

// Push a frame-callback id onto this client's pending ring.  Drops the
// oldest if full - better than allocating.
// the frame-callback ring is touched from the client's sendmsg (on_data, any
// cpu) and from the bsp desktop render (DispatchPendingFrames), so it gets its
// own lock. leaf lock: nothing called under it takes another.
Spinlock g_fcb_lock;

void push_frame_cb(Client* c, uint32_t cb_id) {
    SpinLockGuard g(g_fcb_lock);
    int next = (c->frame_cb_head + 1) % WL_MAX_FRAME_CB;
    if (next == c->frame_cb_tail) {
        // full: squeeze out the zeroed holes commit-time delivery leaves before
        // dropping anything - a still-pending callback (gecko's ReadyToDraw on
        // the toplevel) must not be the one thrown away.
        uint32_t keep[WL_MAX_FRAME_CB]; int nk = 0;
        for (int i = c->frame_cb_tail; i != c->frame_cb_head; i = (i + 1) % WL_MAX_FRAME_CB)
            if (c->frame_cb[i]) keep[nk++] = c->frame_cb[i];
        c->frame_cb_tail = 0; c->frame_cb_head = 0;
        for (int k = 0; k < nk; k++) c->frame_cb[c->frame_cb_head++] = keep[k];
        next = (c->frame_cb_head + 1) % WL_MAX_FRAME_CB;
    }
    if (next == c->frame_cb_tail) {
        // Ring full - drop the oldest by advancing tail.  The callback
        // object id stays in the client's object table; we just won't
        // ever fire it.  Cheaper than dynamic growth.
        c->frame_cb_tail = (c->frame_cb_tail + 1) % WL_MAX_FRAME_CB;
    }
    c->frame_cb[c->frame_cb_head] = cb_id;
    c->frame_cb_head = next;
}

// Globals advertised on wl_registry::get_globals.
struct Global {
    uint32_t name;
    const char* iface;
    uint32_t version;
};
const Global g_globals[] = {
    { 1, "wl_compositor",                  5 },
    { 2, "wl_subcompositor",               1 },
    { 3, "wl_shm",                         1 },
    { 4, "wl_output",                      3 },
    { 5, "wl_seat",                        7 },
    { 6, "wl_data_device_manager",         3 },
    { 7, "xdg_wm_base",                    3 },
    { 8, "zwp_linux_dmabuf_v1",            3 },
    { 9, "zxdg_decoration_manager_v1",     1 },
    { 10, "zwp_primary_selection_device_manager_v1", 1 },
    { 11, "zwp_pointer_gestures_v1",        3 },
    { 12, "org_kde_kwin_server_decoration_manager", 1 },
    { 0, nullptr, 0 }
};

void send_global(Client* c, uint32_t registry_id, const Global& g) {
    uint8_t buf[96];
    int p = 0;
    put32(buf + p, g.name); p += 4;
    int slen = str_len(g.iface);
    int with_nul = slen + 1;
    int padded   = (with_nul + 3) & ~3;
    if (4 + 4 + padded + 4 > (int)sizeof(buf)) return;
    put32(buf + p, (uint32_t)with_nul); p += 4;
    for (int i = 0; i < slen; i++) buf[p++] = (uint8_t)g.iface[i];
    buf[p++] = 0;
    while ((p - 8) < padded) buf[p++] = 0;
    put32(buf + p, g.version); p += 4;
    // wl_registry::global = opcode 0
    send_event(c, registry_id, 0, buf, (uint16_t)p);
}

uint16_t iface_id_of(const char* name, int max_len) {
    struct E { const char* n; uint16_t v; };
    static const E table[] = {
        { "wl_compositor",              WL_COMPOSITOR },
        { "wl_subcompositor",           WL_SUBCOMPOSITOR },
        { "wl_shm",                     WL_SHM },
        { "wl_output",                  WL_OUTPUT },
        { "wl_seat",                    WL_SEAT },
        { "wl_data_device_manager",     WL_DATA_DEVICE_MGR },
        { "xdg_wm_base",                XDG_WM_BASE },
        { "zwp_linux_dmabuf_v1",        ZWP_LINUX_DMABUF },
        { "zxdg_decoration_manager_v1", ZXDG_DECORATION_MGR },
        { "zwp_primary_selection_device_manager_v1", ZWP_PRIMARY_MGR },
        { "zwp_pointer_gestures_v1",    ZWP_POINTER_GESTURES },
        { "org_kde_kwin_server_decoration_manager", KDE_DECORATION_MGR },
        { nullptr, 0 }
    };
    for (int i = 0; table[i].n; i++) {
        const char* a = name; const char* b = table[i].n;
        int seen = 0;
        while (seen < max_len && *a && *b && *a == *b) { a++; b++; seen++; }
        // a full match consumes the whole name: seen can reach max_len exactly
        // (an interface name passed without trailing slack), so accept seen ==
        // max_len too -- the old `< max_len` rejected every exact-length name,
        // which made firefox's wl_compositor bind look like an unknown global.
        if ((seen <= max_len) && *a == 0 && *b == 0) return table[i].v;
    }
    return 0;
}

static bool g_wl_dmgparts = true;   // kurono.wl.dmgparts=0: one box around all damage (old)
inline void accum_damage(Object* surf, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0) return;
    // clamp with 64-bit math into [0, WL_MAX_EDGE]: raw client values made
    // dx + dw overflow in the shadow copy and blit, skipping their clamps and
    // turning a damage rect into a kernel heap write ~8 GB past the shadow.
    // gdk's "everything" damage (0,0,INT32_MAX,INT32_MAX) stays full.
    {
        int32_t x0 = wl_clamp(x, 0, WL_MAX_EDGE);
        int32_t y0 = wl_clamp(y, 0, WL_MAX_EDGE);
        int32_t x1 = wl_clamp((int64_t)x + w, 0, WL_MAX_EDGE);
        int32_t y1 = wl_clamp((int64_t)y + h, 0, WL_MAX_EDGE);
        if (x1 <= x0 || y1 <= y0) return;
        x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    }
    if (!surf->damage.valid) {
        surf->damage.x = x; surf->damage.y = y;
        surf->damage.w = w; surf->damage.h = h;
        surf->damage.valid = true;
        surf->dparts = g_wl_dmgparts ? 1 : 0;
        surf->dpart[0].x = x; surf->dpart[0].y = y; surf->dpart[0].w = w; surf->dpart[0].h = h;
        return;
    }
    if (surf->dparts > 0) {
        if (surf->dparts < 4) { auto& p = surf->dpart[surf->dparts++]; p.x = x; p.y = y; p.w = w; p.h = h; }
        else surf->dparts = 0;
    }
    int32_t x0 = surf->damage.x;
    int32_t y0 = surf->damage.y;
    int32_t x1 = surf->damage.x + surf->damage.w;
    int32_t y1 = surf->damage.y + surf->damage.h;
    if (x  < x0) x0 = x;
    if (y  < y0) y0 = y;
    if (x + w > x1) x1 = x + w;
    if (y + h > y1) y1 = y + h;
    surf->damage.x = x0; surf->damage.y = y0;
    surf->damage.w = x1 - x0; surf->damage.h = y1 - y0;
}

// shm blit and the surface to window bridge.
// wl_shm format codes this file understands. argb8888=0 and xrgb8888=1, as in the wl_shm.format
// enum. both are 32bpp little endian 0xAARRGGBB words on the client side.
static const uint32_t WL_SHM_ARGB8888 = 0;
static const uint32_t WL_SHM_XRGB8888 = 1;

// convert one client 32bpp pixel (0xAARRGGBB) into the graphics internal
// color word (also 0xAARRGGBB; Graphics stores it little-endian => the
// framebuffer ends up bgrx/bgra byte order). xrgb forces alpha opaque so
// stale high bytes never make a window translucent.
inline uint32_t shm_px_to_native(uint32_t src, uint32_t fmt) {
    if (fmt == WL_SHM_XRGB8888) return 0xFF000000u | (src & 0x00FFFFFFu);
    return src;  // argb8888 already matches the internal layout
}

// window-id -> (client sd, surface id) map so the wm render callback can
// re-resolve the wl_surface that owns a window when the wm repaints the
// window body (which happens every frame and would otherwise erase the
// committed client pixels). small fixed table keyed by window id.
struct WlWinMap { int win_id; int sd; uint32_t surf_id; bool used; };
WlWinMap g_winmap[WL_MAX_CLIENTS * 4];

void winmap_set(int win_id, int sd, uint32_t surf_id) {
    int free_slot = -1;
    for (int i = 0; i < (int)(sizeof(g_winmap)/sizeof(g_winmap[0])); i++) {
        if (g_winmap[i].used && g_winmap[i].win_id == win_id) {
            g_winmap[i].sd = sd; g_winmap[i].surf_id = surf_id; return;
        }
        if (!g_winmap[i].used && free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) {
        g_winmap[free_slot].used = true;
        g_winmap[free_slot].win_id = win_id;
        g_winmap[free_slot].sd = sd;
        g_winmap[free_slot].surf_id = surf_id;
    }
}
bool winmap_get(int win_id, int& sd, uint32_t& surf_id) {
    for (int i = 0; i < (int)(sizeof(g_winmap)/sizeof(g_winmap[0])); i++) {
        if (g_winmap[i].used && g_winmap[i].win_id == win_id) {
            sd = g_winmap[i].sd; surf_id = g_winmap[i].surf_id; return true;
        }
    }
    return false;
}
void winmap_clear(int win_id) {
    for (int i = 0; i < (int)(sizeof(g_winmap)/sizeof(g_winmap[0])); i++) {
        if (g_winmap[i].used && g_winmap[i].win_id == win_id) {
            g_winmap[i].used = false; g_winmap[i].win_id = 0; return;
        }
    }
}

// forward decl: blit a surface's attached buffer into its window content
// rect. if use_damage is true only the accumulated damage rect is painted;
// otherwise the whole buffer is painted (used for full wm repaints).
void blit_surface_region(Client* c, Object* surf, Window* win, bool use_damage,
                         int ox = 0, int oy = 0, bool src_alpha = false);
// programs of this system draw round corners and shadows with alpha: blend them. firefox keeps
// the plain copy unless kurono.wl.childalpha=1.
static bool client_alpha(const Client* c) { return g_wl_childalpha || (c && c->app); }
void blit_child_subsurfaces(Client* c, Object* parent_surf, Window* pwin);
// forward decls: keyboard focus emitters (defined below) so a toplevel can be
// auto-focused on map - see the note in commit_surface.
void keyboard_enter(Client* c, uint32_t kbd, uint32_t surf);
void keyboard_leave(Client* c, uint32_t kbd, uint32_t surf);
Object* find_subsurface_role(Client* c, uint32_t surf_id);
void set_keyboard_focus(Client* c, uint32_t sid);
void clip_focus_sync(Client* c);
void clip_focus_sync_primary(Client* c);
bool has_toplevel_role(Client* c, uint32_t sid);
bool str_has_ci(const char* hay, const char* needle);

// tell the client of `surf` its toplevel content is now cw x ch (xdg_toplevel.configure +
// xdg_surface.configure), flushed at once.
static uint32_t toplevel_state(Client* c, Object* surf) {
    Window* w = surf->wm_window ? WindowManager::GetWindow((int)(intptr_t)surf->wm_window) : nullptr;
    if (!w) return 0;
    if (w->state == WIN_FULLSCREEN) return 2;
    // maximized only for clients that talk decorations. telling firefox otherwise stops it drawing
    // its toplevel.
    return (w->state == WIN_MAXIMIZED && c->deco) ? 1 : 0;
}

// the frame around a client's w x h content
static inline void toplevel_outer(const Object* surf, int w, int h, int* ow, int* oh) {
    *ow = surf->tl_csd ? w : w + WindowManager::DecoW();
    *oh = surf->tl_csd ? h : h + WindowManager::DecoH();
}

// the client (or its toolkit) decided who draws the titlebar
static void toplevel_set_csd(Object* surf, bool csd) {
    if (!surf || surf->iface != WL_SURFACE) return;
    surf->tl_deco_said = true;
    if (surf->tl_csd == csd) return;
    surf->tl_csd = csd;
    if (surf->wm_window) WindowManager::SetTitlebar((int)(intptr_t)surf->wm_window, !csd);
}

// gtk without a decoration answer draws a titlebar under ours. firefox and clients that are
// not a program of this system (a guest's proxy) keep the behaviour they were tuned on.
static bool deco_for_client(Client* c) {
    if (!g_wl_deco) return false;
    UnixSocket::Credentials cr;
    if (UnixSocket::GetPeerCred(c->sd, &cr) != 0) return false;
    Process* p = Scheduler::FindProcessByPid(cr.pid);
    return p && p->name[0] && !str_has_ci(p->name, "firefox");
}

static void send_toplevel_configure(Client* c, Object* surf, int cw, int ch) {
    const uint32_t st = toplevel_state(c, surf);
    surf->tl_cfg_st = st;
    for (int i = 0; i < c->object_high; i++) {
        Object& t = c->objects[i];
        if (!t.in_use || t.iface != XDG_TOPLEVEL || t.parent_surface_id != surf->id) continue;
        uint8_t cfg[20];
        put32(cfg + 0, (uint32_t)cw);
        put32(cfg + 4, (uint32_t)ch);
        put32(cfg + 8, st ? 8 : 4); put32(cfg + 12, 4);   // states: ACTIVATED
        if (st) put32(cfg + 16, st);                      // + MAXIMIZED (1) or FULLSCREEN (2)
        send_event(c, t.id, 0, cfg, st ? 20 : 16);
        if (t.popup_xs && find_obj(c, t.popup_xs)) {
            uint8_t srl[4]; put32(srl, c->serial_next++);
            send_event(c, t.popup_xs, 0, srl, 4);
        }
        tx_flush(c);   // a fatal flush is dropped by the dispatch loop
        break;
    }
}

// a direct subsurface covering the whole window content rect: painting the root
// surface under it is only needed where that child has alpha < 255. (firefox's
// csd toplevel is a 1332x1092 frame under a 1280x1040 content child.)
static Object* wl_covering_child(Client* c, Object* surf, Window* win, int& ox, int& oy) {
    if (!c || !surf || !win || win->content_w <= 0 || win->content_h <= 0) return nullptr;
    for (int i = 0; i < c->object_high; i++) {
        Object& ss = c->objects[i];
        if (!ss.in_use || ss.iface != WL_SUBSURFACE || ss.subsurface_parent != surf->id) continue;
        Object* ch = find_obj(c, ss.parent_surface_id);
        if (!ch || ch == surf || !ch->shadow_filled || ch->shadow_w <= 0 || ch->shadow_h <= 0) continue;
        int cx = ss.subsurface_x - surf->geo_x, cy = ss.subsurface_y - surf->geo_y;
        if (cx > 0 || cy > 0) continue;
        if (cx + ch->shadow_w < win->content_w || cy + ch->shadow_h < win->content_h) continue;
        ox = cx; oy = cy;
        return ch;
    }
    return nullptr;
}

// bbox of child shadow pixels whose alpha is not 255. cached per shadow_seq;
// empty (x1 < x0) when the child is opaque everywhere.
static bool wl_child_nopaque_bbox(Object* ch) {
    if (ch->nop_seq != ch->shadow_seq) {
        int w = ch->shadow_w, h = ch->shadow_h;
        int x0 = w, y0 = h, x1 = -1, y1 = -1;
        if (ch->shadow_fmt == WL_SHM_XRGB8888) {
            x0 = 1; x1 = 0; y0 = 1; y1 = 0;
        } else if (ch->shadow_fmt != WL_SHM_ARGB8888 || !ch->shadow) {
            x0 = 0; y0 = 0; x1 = w - 1; y1 = h - 1;
        } else {
            const uint32_t stride = shadow_stride(*ch);
            typedef char wl_v16qi __attribute__((vector_size(16)));
            const wl_v16qi ones = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
            const wl_v16qi amask = { 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, -1 };
            const wl_v16qi namask = ~amask;
            for (int y = 0; y < h; y++) {
                const uint8_t* rp = ch->shadow + (size_t)y * stride;
                const uint32_t* wp = (const uint32_t*)rp;
                int row0 = w, row1 = -1;
                int xx = 0;
                for (; xx + 16 <= w; xx += 16) {
                    wl_v16qi A, B, C, D;
                    __builtin_memcpy(&A, wp + xx, 16);
                    __builtin_memcpy(&B, wp + xx + 4, 16);
                    __builtin_memcpy(&C, wp + xx + 8, 16);
                    __builtin_memcpy(&D, wp + xx + 12, 16);
                    wl_v16qi ok = (__builtin_ia32_pcmpeqb128(A, ones) | namask) &
                                  (__builtin_ia32_pcmpeqb128(B, ones) | namask) &
                                  (__builtin_ia32_pcmpeqb128(C, ones) | namask) &
                                  (__builtin_ia32_pcmpeqb128(D, ones) | namask);
                    if (__builtin_ia32_pmovmskb128(ok) != 0xFFFF) {
                        for (int k = 0; k < 16; k++)
                            if ((wp[xx + k] >> 24) != 255) { if (xx + k < row0) row0 = xx + k; if (xx + k > row1) row1 = xx + k; }
                    }
                }
                for (; xx + 4 <= w; xx += 4) {
                    wl_v16qi S;
                    __builtin_memcpy(&S, wp + xx, 16);
                    if ((__builtin_ia32_pmovmskb128(__builtin_ia32_pcmpeqb128(S, ones) | namask) & 0xFFFF) != 0xFFFF) {
                        for (int k = 0; k < 4; k++)
                            if ((wp[xx + k] >> 24) != 255) { if (xx + k < row0) row0 = xx + k; if (xx + k > row1) row1 = xx + k; }
                    }
                }
                for (; xx < w; xx++)
                    if ((wp[xx] >> 24) != 255) { if (xx < row0) row0 = xx; if (xx > row1) row1 = xx; }
                if (row1 >= row0) {
                    if (row0 < x0) x0 = row0;
                    if (row1 > x1) x1 = row1;
                    if (y < y0) y0 = y;
                    if (y > y1) y1 = y;
                }
            }
        }
        if (x1 < x0) { x0 = 1; x1 = 0; y0 = 1; y1 = 0; }
        ch->nop_x0 = x0; ch->nop_y0 = y0; ch->nop_x1 = x1; ch->nop_y1 = y1;
        ch->nop_seq = ch->shadow_seq;
    }
    return ch->nop_x1 >= ch->nop_x0;
}

// repaint the parent surface clipped to one destination rect, keeping and then
// restoring the compositor's current clip region.
static void wl_blit_parent_clipped(Client* c, Object* surf, Window* win, int bx0, int by0, int bx1, int by1) {
    if (!Graphics::PushClipRegion()) return;
    int rn = Graphics::IntersectClipRegion(bx0, by0, bx1, by1);
    if (rn > 0)
        blit_surface_region(c, surf, win, /*use_damage=*/false,
                            -surf->geo_x, -surf->geo_y, client_alpha(c));
    Graphics::PopClipRegion();
}

void wl_render_thunk(Window* win, int x, int y, int w, int h);
static void wl_tell_size(Client* c, Object* surf, Window* win) {
    if (surf->tl_cfg_w > 0 && win->content_w > 0 && win->content_h > 0 &&
        (surf->tl_cfg_st != toplevel_state(c, surf) ||
         ((win->content_w != surf->tl_cfg_w || win->content_h != surf->tl_cfg_h) &&
          (win->content_w != surf->tl_last_w || win->content_h != surf->tl_last_h)))) {
        surf->tl_cfg_w = win->content_w; surf->tl_cfg_h = win->content_h;
        send_toplevel_configure(c, surf, win->content_w, win->content_h);
    }
}

// a window that is changing its size: its client hears the new one now, and the answer is whether
// its last picture is already made for it. true for everything that is not a client's. a terminal
// that counts in whole characters may stay a line or a column short.
bool size_ready(Window* win) {
    int sd; uint32_t sid;
    if (!win || win->render != wl_render_thunk || !winmap_get(win->id, sd, sid)) return true;
    Client* c = client_for_sd(sd);
    Object* s = c ? find_obj(c, sid) : nullptr;
    if (!s || s->iface != WL_SURFACE || s->tl_cfg_w <= 0 || !s->shadow || !s->shadow_filled) return true;
    wl_tell_size(c, s, win);
    const int gw = s->geo_w > 0 ? s->geo_w : s->shadow_w, gh = s->geo_h > 0 ? s->geo_h : s->shadow_h;
    const int dw = gw - win->content_w, dh = gh - win->content_h;
    return dw >= -40 && dw <= 1 && dh >= -40 && dh <= 1;
}

// wm render callback for bridged wayland windows: repaint the full client
// buffer into the (already chrome-drawn) content rect so the surface
// survives wm body fills. the wm passes the content rect; we resolve the
// surface via the window-id map.
void wl_render_thunk(Window* win, int x, int y, int w, int h) {
    (void)x; (void)y; (void)w; (void)h;
    if (!win) return;
    wpd_clear(win->id);
    struct Timed { uint64_t t; Timed() : t(FrameCost::Tsc()) {} ~Timed() { DragLog::Wayland(FrameCost::Tsc() - t); } } timed;   // drag log
    int sd; uint32_t sid;
    if (!winmap_get(win->id, sd, sid)) return;
    Client* c = client_for_sd(sd);
    if (!c) return;
    Object* surf = find_obj(c, sid);
    if (!surf || surf->iface != WL_SURFACE) return;
    // the wm resized the window (drag, maximize, snap, full screen): tell the client
    // its new content size. not when the change is just the wm following the client's
    // own size (tl_last), so this cannot loop. states go along, see toplevel_state.
    wl_tell_size(c, surf, win);
    int cox = 0, coy = 0;
    Object* cover = wl_covering_child(c, surf, win, cox, coy);
    if (!cover) {
        blit_surface_region(c, surf, win, /*use_damage=*/false,
                            -surf->geo_x, -surf->geo_y, client_alpha(c));
    } else if (wl_child_nopaque_bbox(cover)) {
        int bx0 = win->content_x + cox + cover->nop_x0;
        int by0 = win->content_y + coy + cover->nop_y0;
        int bx1 = win->content_x + cox + cover->nop_x1 + 1;
        int by1 = win->content_y + coy + cover->nop_y1 + 1;
        if (bx0 < win->content_x) bx0 = win->content_x;
        if (by0 < win->content_y) by0 = win->content_y;
        if (bx1 > win->content_x + win->content_w) bx1 = win->content_x + win->content_w;
        if (by1 > win->content_y + win->content_h) by1 = win->content_y + win->content_h;
        if (bx1 > bx0 && by1 > by0)
            wl_blit_parent_clipped(c, surf, win, bx0, by0, bx1, by1);
    }
    // a wm repaint refills the whole content rect from the parent buffer, which
    // would re-cover any subsurface content - re-composite children on top.
    // forward-declared below; defined with commit_surface.
    blit_child_subsurfaces(c, surf, win);
}

// does this window's own picture cover its whole content, with no pixel to see through?
bool content_solid(Window* win) {
    int sd; uint32_t sid;
    if (!win || win->render != wl_render_thunk || !g_wl_damageblit || !winmap_get(win->id, sd, sid)) return false;
    // outside a pass the picture is not drawn at all, see blit_surface_region
    int gx0, gy0, gw, gh;
    if (Graphics::ScissorEnabled() && !g_wl_scdirect && !Graphics::GetScissor(gx0, gy0, gw, gh) && !(g_wl_pass > 0 && g_wl_scenepass)) return false;
    Client* c = client_for_sd(sd);
    Object* s = c ? find_obj(c, sid) : nullptr;
    if (!s || s->iface != WL_SURFACE || !s->shadow || !s->shadow_filled || s->surf_alpha != 255 || win->alpha != 255) return false;
    const int gx = s->geo_x, gy = s->geo_y;
    if (gx < 0 || gy < 0 || s->shadow_w - gx < win->content_w || s->shadow_h - gy < win->content_h) return false;
    if (s->shadow_fmt != WL_SHM_ARGB8888 || !client_alpha(c)) return true;
    return s->opq_valid && s->opq_x <= gx && s->opq_y <= gy && s->opq_x + s->opq_w >= gx + win->content_w &&
           s->opq_y + s->opq_h >= gy + win->content_h;
}

// input callback for bridged wayland windows: the wm delivers scroll (event 3)
// here; wheel notches become wl_pointer.axis at the live pointer position.
// char keypresses (event 2) are ignored - raw key edges go through ForwardKey
// from the desktop input path, which is what gtk/firefox actually consume.
void wl_input_thunk(Window* win, int event, int p1, int p2) {
    (void)win;
    if (event == 3) {
        // p1 is a kurono wheel delta, positive = wheel UP (the old note here
        // said wheel-down was positive: true only for the raw ps/2 byte, which
        // the mouse driver now normalizes). ForwardWheelSteps flips it to the
        // wl_pointer.axis sign.
        ForwardWheelSteps(Mouse::mx, Mouse::my, p1);
    } else if (event == 4) {
        // event 4 = right-click at (p1,p2). the wm only reports the click
        // edge, so synthesize the press+release pair gtk expects.
        ForwardPointerButton(p1, p2, WL_BTN_RIGHT, true);
        ForwardPointerButton(p1, p2, WL_BTN_RIGHT, false);
    } else if (event == 6 && p1 == 2) {
        // the middle button (paste the selection) never reached a wayland window
        ForwardPointerButton(Mouse::mx, Mouse::my, WL_BTN_MIDDLE, p2 != 0);
    }
}

// case-insensitive substring test for toplevel meta matching (titles and
// app ids arrive in whatever case the client uses).
bool str_has_ci(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    for (int i = 0; hay[i]; i++) {
        int j = 0;
        while (needle[j]) {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            j++;
        }
        if (!needle[j]) return true;
        if (!hay[i + 1]) break;
    }
    return false;
}

// apply a toplevel title or app id request. the title is stored for bridge time, the
// app id resolves an icon and acts as a fallback name, and both are pushed to a live window.
static bool same_tail(const char* s, int n, const char* tail) {
    int t = 0; while (tail[t]) t++;
    for (int i = 0; i < t; i++) if (n < t || s[n - t + i] != tail[i]) return false;
    return true;
}
void apply_toplevel_meta(Object* surf, const char* str, int len, bool is_app_id) {
    if (!surf || !str || len <= 0) return;
    // titles arrive as utf-8 but the wm titlebar font is ascii-only, so decode
    // and transliterate: dashes -> '-', curly quotes -> straight, ellipsis ->
    // '.', anything else multi-byte dropped. without this a page title like
    // "kurono (U+2014) Nightly" renders its raw bytes as mojibake.
    char buf[48];
    int n = 0;
    for (int i = 0; i < len && n < (int)sizeof(buf) - 1; ) {
        unsigned char b = (unsigned char)str[i];
        if (b < 0x80) { buf[n++] = (char)b; i += 1; continue; }
        int seq = (b >= 0xF0) ? 4 : (b >= 0xE0) ? 3 : 2;
        if (i + seq > len) break;
        // decode the code point (enough of it to classify punctuation).
        uint32_t cp = 0;
        if (seq == 2)      cp = ((uint32_t)(b & 0x1F) << 6)  | (str[i+1] & 0x3F);
        else if (seq == 3) cp = ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(str[i+1] & 0x3F) << 6) | (str[i+2] & 0x3F);
        else               cp = 0;   // beyond the bmp: drop
        char out = 0;
        if (cp == 0x2013 || cp == 0x2014 || cp == 0x2212) out = '-';
        else if (cp == 0x2018 || cp == 0x2019) out = '\'';
        else if (cp == 0x201C || cp == 0x201D) out = '"';
        else if (cp == 0x2026) out = '.';
        else if (cp == 0x00A0) out = ' ';
        if (out) buf[n++] = out;
        i += seq;
    }
    buf[n] = 0;
    if (n <= 0) return;
    // icon hint from either request: any mention of firefox pins the logo.
    if (str_has_ci(buf, "firefox")) surf->app_icon_hint = (uint8_t)AppIcons::FIREFOX;
    if (is_app_id && surf->app_icon_hint == 0xFF) {
        // kurono's own ring-3 apps (kui) name themselves by app id: give them
        // their dock/titlebar logo. exact names only - a guest app id such as
        // "foot" would hit IdForName's one-letter fallbacks.
        static const char* const kKuiIds[] = { "calculator", "texteditor", "files", "terminal",
                                               "taskmgr", "taskmanager", "settings", "mediaplayer" };
        for (unsigned k = 0; k < sizeof(kKuiIds) / sizeof(kKuiIds[0]); k++) {
            const char* a = kKuiIds[k]; int q = 0;
            while (a[q] && buf[q] == a[q]) q++;
            if (a[q] || buf[q]) continue;
            char cap[16]; int m = 0;
            for (; a[m] && m < 15; m++) cap[m] = a[m];
            cap[m] = 0;
            cap[0] = (char)(cap[0] - 'a' + 'A');
            surf->app_icon_hint = (uint8_t)AppIcons::IdForName(cap);
            break;
        }
    }
    if (is_app_id) {
        // kurono's own apps with dark content; one that changes adds ".dark" while it is
        const auto same = [&](const char* a) { int q = 0; while (a[q] && buf[q] == a[q]) q++; return !a[q] && !buf[q]; };
        surf->dark_body = same("terminal") || same("camera") || same("media") || (n > 5 && same_tail(buf, n, ".dark"));
        // display-name fallback only; a set_title wins.
        if (!surf->title[0] && surf->app_icon_hint == (uint8_t)AppIcons::FIREFOX) {
            surf->title[0]='F'; surf->title[1]='i'; surf->title[2]='r';
            surf->title[3]='e'; surf->title[4]='f'; surf->title[5]='o';
            surf->title[6]='x'; surf->title[7]=0;
        }
    } else {
        for (int i = 0; i <= n; i++) surf->title[i] = buf[i];
    }
    // live-update an already-bridged window so later title changes (e.g. the
    // loaded page's title) show immediately.
    if (surf->wm_window) {
        int wid = (int)(intptr_t)surf->wm_window;
        Window* win = WindowManager::GetWindow(wid);
        if (win) {
            if (surf->title[0]) WindowManager::SetTitle(wid, surf->title);
            if (surf->app_icon_hint != 0xFF)
                WindowManager::SetAppIcon(wid, (int)surf->app_icon_hint);
            win->dark_body = surf->dark_body;
            WindowManager::MarkDirty(wid);
        }
    }
}

// bridge a toplevel wl_surface to a wm window the first time it is
// committed with content, so it owns an on-screen rect. returns the
// window id, or -1 if no window could be created.
int bridge_surface_window(Client* c, Object* surf, int w, int h) {
    if (surf->wm_window) return (int)(intptr_t)surf->wm_window;
    // size the window to the VISIBLE geometry (set_window_geometry), not the
    // raw buffer - csd margins are cropped out of the blits.
    if (surf->geo_w > 0 && surf->geo_h > 0) { w = surf->geo_w; h = surf->geo_h; }
    if (w <= 0) w = 320;
    if (h <= 0) h = 240;
    // title: prefer the client's own xdg_toplevel.set_title (stored on the
    // surface by apply_toplevel_meta); fall back to the client sd so distinct
    // untitled apps stay distinguishable in the wm.
    char title[48];
    int t = 0;
    if (surf->title[0]) {
        while (surf->title[t] && t < 47) { title[t] = surf->title[t]; t++; }
    } else {
        const char* base = "wayland sd ";
        while (base[t] && t < 24) { title[t] = base[t]; t++; }
        int sd = c->sd; if (sd < 0) sd = 0;
        // tiny itoa
        char num[8]; int n = 0;
        if (sd == 0) num[n++] = '0';
        else { int v = sd; char tmp[8]; int k = 0;
               while (v > 0 && k < 7) { tmp[k++] = (char)('0' + v % 10); v /= 10; }
               while (k > 0) num[n++] = tmp[--k]; }
        for (int i = 0; i < n && t < 47; i++) title[t++] = num[i];
    }
    title[t] = 0;
    // the window manager size is the outer size: the titlebar and border add around the
    // client's content. a negative size lets the window manager centre the window, and a
    // dialog centres over its parent.
    if (c->deco == 2 && !surf->tl_deco_said) surf->tl_csd = true;
    int ow, oh;
    toplevel_outer(surf, w, h, &ow, &oh);
    int sw = WindowManager::GetScreenWidth(), dh = WindowManager::GetDesktopH();
    if (sw > 0 && ow > sw) ow = sw;
    if (dh > 0 && oh > dh) oh = dh;
    int ox = -1, oy = -1;
    if (surf->tl_parent_sid) {
        Object* ps = find_obj(c, surf->tl_parent_sid);
        Window* pw = (ps && ps->wm_window) ? WindowManager::GetWindow((int)(intptr_t)ps->wm_window) : nullptr;
        if (pw) {
            ox = pw->x + (pw->w - ow) / 2;
            oy = pw->y + (pw->h - oh) / 2;
            if (ox < 0) ox = 0;
            if (oy < WindowManager::GetDesktopY()) oy = WindowManager::GetDesktopY();
        }
    }
    surf->tl_last_w = w; surf->tl_last_h = h;
    // a dialog that sized itself (0x0 configure) bigger than the desktop - gtk's
    // file chooser picked 1124x859 on a 1024x768 screen - gets one configure
    // capped to the desktop content area and re-lays out to fit.
    {
        int maxw = (sw > 0 ? sw : ow) - (surf->tl_csd ? 0 : WindowManager::DecoW());
        int maxh = (dh > 0 ? dh : oh) - (surf->tl_csd ? 0 : WindowManager::DecoH());
        if ((surf->tl_parent_sid || c->app) && (w > maxw || h > maxh) && maxw > 0 && maxh > 0) {   // whoever picks its own size
            for (int i = 0; i < c->object_high; i++) {
                Object& t = c->objects[i];
                if (!t.in_use || t.iface != XDG_TOPLEVEL || t.parent_surface_id != surf->id) continue;
                uint8_t cfg[16];
                put32(cfg + 0, (uint32_t)(w > maxw ? maxw : w));
                put32(cfg + 4, (uint32_t)(h > maxh ? maxh : h));
                put32(cfg + 8, 4); put32(cfg + 12, 4);   // states: ACTIVATED
                send_event(c, t.id, 0, cfg, 16);
                if (t.popup_xs && find_obj(c, t.popup_xs)) {
                    uint8_t srl[4]; put32(srl, c->serial_next++);
                    send_event(c, t.popup_xs, 0, srl, 4);
                }
                break;
            }
        }
    }
    Window* win = WindowManager::CreateWindow(title, ox, oy, ow, oh);
    if (!win) return -1;
    {   // the store trial watches for this (store/app_sandbox.h).
        UnixSocket::Credentials scr;
        if (UnixSocket::GetPeerCred(c->sd, &scr) == 0) {
            // creds.pid is the connecting task's kurono pid, not its linux pid
            int ap = AppSandboxProfileOfTask(Scheduler::FindProcessByPid(scr.pid));
            if (ap) AppSandbox::NoteWindow(ap);
        }
    }
    SerialLogger::Log("[wl] window "); SerialLogger::LogDec(win->id);
    SerialLogger::Log(" '"); SerialLogger::Log(title); SerialLogger::Log("' ");
    SerialLogger::LogDec(w); SerialLogger::Log("x"); SerialLogger::LogDec(h);
    SerialLogger::Log("\r\n");
    // pin the app logo resolved from set_app_id/set_title so later title
    // changes keep it.
    if (surf->app_icon_hint != 0xFF)
        WindowManager::SetAppIcon(win->id, (int)surf->app_icon_hint);
    win->dark_body = surf->dark_body;
    // install the content render callback so wm repaints keep the client
    // pixels, and remember which surface owns this window.
    win->render = wl_render_thunk;
    win->input  = wl_input_thunk;      // scroll wheel -> wl_pointer.axis
    surf->wm_window = (void*)(intptr_t)win->id;
    surf->mapped = true;
    winmap_set(win->id, c->sd, surf->id);
    if (surf->tl_csd) {   // no wm chrome: the frame is exactly the client's content
        WindowManager::SetTitlebar(win->id, false);
        if (win->state == WIN_NORMAL && (win->w != ow || win->h != oh)) WindowManager::ResizeWindow(win->id, ow, oh);
    }
    if ((surf->tl_want & 1) && c->deco && win->state == WIN_NORMAL) WindowManager::Maximize(win->id);
    if ((surf->tl_want & 2) && win->state != WIN_FULLSCREEN) WindowManager::ToggleFullscreen(win->id);
    surf->tl_want = 0;
    surf->tl_cfg_st = 0;
    // the content rect the window starts with: only a later wm resize (drag,
    // maximize, snap, full screen) sends a configure, see wl_render_thunk.
    surf->tl_cfg_w = win->content_w; surf->tl_cfg_h = win->content_h;
    // the wm may give the window a different size than the client drew for, restoring the old rect or
    // clamping to the desktop. tell the client the real content size so it does not keep drawing
    // into the wrong frame.
    surf->tl_resync = false;
    if (win->content_w > 0 && win->content_h > 0 &&
        (win->content_w != w || win->content_h != h || toplevel_state(c, surf) != 0)) {
        surf->tl_resync = true;
        send_toplevel_configure(c, surf, win->content_w, win->content_h);
    }
    return win->id;
}

// blend a premultiplied argb rectangle into the back buffer, clipped to the clip rect and touched
// only inside damage. alpha is per-surface, and premultiplied means out = src + dst*(1-a).
static inline uint32_t premul_over(uint32_t s, uint32_t d, uint32_t a) {
    uint32_t inv = 255u - a;
    uint32_t r = ((s >> 16) & 0xFFu) + ((((d >> 16) & 0xFFu) * inv + 127u) / 255u);
    uint32_t g = ((s >> 8)  & 0xFFu) + ((((d >> 8)  & 0xFFu) * inv + 127u) / 255u);
    uint32_t b = ( s        & 0xFFu) + ((( d        & 0xFFu) * inv + 127u) / 255u);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

// blit a bw by bh argb rectangle into the content rect, clipped. src_premul applies wayland's
// rules, where an opaque rect in source coordinates skips blending. xrgb8888 is always opaque.
void blit_argb(const uint8_t* src, uint32_t stride, int bw, int bh,
               uint32_t fmt, int dst_x, int dst_y,
               int clip_x, int clip_y, int clip_w, int clip_h,
               uint8_t surf_alpha, bool src_premul,
               int opx, int opy, int opw, int oph) {
    if (!src || bw <= 0 || bh <= 0) return;
    // the damage scissor (kurono.gfx.scissor=1) bounds the clip too; without a
    // compositor pass this is the whole screen and changes nothing.
    {
        int bx0, by0, bx1, by1;
        Graphics::ScissorBounds(bx0, by0, bx1, by1);
        int cx1 = clip_x + clip_w, cy1 = clip_y + clip_h;
        if (clip_x < bx0) clip_x = bx0;
        if (clip_y < by0) clip_y = by0;
        if (cx1 > bx1) cx1 = bx1;
        if (cy1 > by1) cy1 = by1;
        clip_w = cx1 - clip_x;
        clip_h = cy1 - clip_y;
        if (clip_w <= 0 || clip_h <= 0) return;
    }
    uint8_t* fb   = Graphics::GetBackBuffer();
    if (!fb) fb   = Graphics::GetActiveBuffer();
    if (!fb) return;
    uint32_t pitch = Graphics::GetPitch();
    int      sw    = Graphics::GetWidth();
    int      sh    = Graphics::GetHeight();
    uint8_t  bpp   = Graphics::GetBpp();
    if (bpp != 32) {
        // non-32bpp targets go through the safe per-pixel path so the
        // 16/24bpp packing in Graphics stays authoritative.
        for (int row = 0; row < bh; row++) {
            int py = dst_y + row;
            if (py < clip_y || py >= clip_y + clip_h || py < 0 || py >= sh) continue;
            const uint32_t* s = (const uint32_t*)(src + (size_t)row * stride);
            for (int col = 0; col < bw; col++) {
                int px = dst_x + col;
                if (px < clip_x || px >= clip_x + clip_w || px < 0 || px >= sw) continue;
                uint32_t native = shm_px_to_native(s[col], fmt);
                if (!src_premul) {
                    if (surf_alpha < 255) native = Graphics::BlendColors(native, Graphics::ReadPixel(px, py), surf_alpha);
                    Graphics::DrawPixel(px, py, native);
                    continue;
                }
                if (fmt != WL_SHM_ARGB8888) {
                    if (surf_alpha < 255) native = Graphics::BlendColors(native, Graphics::ReadPixel(px, py), surf_alpha);
                    Graphics::DrawPixel(px, py, native);
                    continue;
                }
                bool opaque = (opw > 0 && oph > 0 &&
                               col >= opx && col < opx + opw && row >= opy && row < opy + oph);
                uint32_t a = (native >> 24) & 0xFFu;
                if (surf_alpha < 255) {
                    uint32_t sa = surf_alpha;
                    native = ((a * sa / 255u) << 24) |
                             ((((native >> 16) & 0xFFu) * sa / 255u) << 16) |
                             ((((native >> 8) & 0xFFu) * sa / 255u) << 8) |
                             ((native & 0xFFu) * sa / 255u);
                    a = a * sa / 255u;
                }
                if (opaque || a == 255) { Graphics::DrawPixel(px, py, native); continue; }
                if (a == 0) continue;
                Graphics::DrawPixel(px, py, premul_over(native, Graphics::ReadPixel(px, py), a));
            }
        }
        return;
    }
    // kurono.wl.damageblit=1 clips both ranges once and runs whole spans through
    // SSE2 kernels instead of testing the clip per pixel. the result is bit-identical, and it also
    // requires FastBlit, so kurono.gfx.fastblit=0 reverts it.
    if (g_wl_damageblit && Graphics::FastBlit()) {
        int ry0 = 0, ry1 = bh;
        if (dst_y + ry0 < clip_y) ry0 = clip_y - dst_y;
        if (dst_y + ry0 < 0) ry0 = -dst_y;
        if (dst_y + ry1 > clip_y + clip_h) ry1 = clip_y + clip_h - dst_y;
        if (dst_y + ry1 > sh) ry1 = sh - dst_y;
        int cx0 = 0, cx1 = bw;
        if (dst_x + cx0 < clip_x) cx0 = clip_x - dst_x;
        if (dst_x + cx0 < 0) cx0 = -dst_x;
        if (dst_x + cx1 > clip_x + clip_w) cx1 = clip_x + clip_w - dst_x;
        if (dst_x + cx1 > sw) cx1 = sw - dst_x;
        if (ry1 <= ry0 || cx1 <= cx0) return;
        const bool argb = (fmt == WL_SHM_ARGB8888);
        const bool fixed_alpha = (!src_premul || !argb);
        // the rows of a large one go over several cpus (ui/ap_help.h): the same words, a full
        // screen program is 16 mb a frame.
        struct Job { const uint8_t* src; uint8_t* fb; uint32_t stride, pitch; int dst_x, dst_y, cx0, cx1, opx, opy, opw, oph; uint8_t surf_alpha; bool argb, fixed_alpha; }
            job = { src, fb, stride, pitch, dst_x, dst_y, cx0, cx1, opx, opy, opw, oph, surf_alpha, argb, fixed_alpha };
        auto band = [](void* p, int ya, int yb) {
        const Job& q = *(const Job*)p;
        const uint8_t* src = q.src; uint8_t* fb = q.fb;
        const uint32_t stride = q.stride, pitch = q.pitch;
        const int dst_x = q.dst_x, dst_y = q.dst_y, cx0 = q.cx0, cx1 = q.cx1, opx = q.opx, opy = q.opy, opw = q.opw, oph = q.oph;
        const uint8_t surf_alpha = q.surf_alpha; const bool argb = q.argb, fixed_alpha = q.fixed_alpha;
        for (int row = ya; row < yb; row++) {
            int py = dst_y + row;
            auto span = [&](int a0, int a1) {
                if (a1 <= a0) return;
                const uint32_t* s = (const uint32_t*)(src + (size_t)row * stride) + a0;
                uint32_t* d = (uint32_t*)(fb + (size_t)py * pitch) + (dst_x + a0);
                int n = a1 - a0;
                if (fixed_alpha) {
                    if (surf_alpha < 255)   BlitSIMD::BlendSrcConstA(d, s, (size_t)n, surf_alpha);
                    else if (!argb)         BlitSIMD::CopyOpaque(d, s, (size_t)n);
                    else                    BlitSIMD::Copy(d, s, (size_t)n);
                    return;
                }
                if (surf_alpha < 255) {
                    for (int k = 0; k < n; k++) {
                        int col = a0 + k;
                        uint32_t native = s[k];
                        bool opaque = (opw > 0 && oph > 0 &&
                                       col >= opx && col < opx + opw && row >= opy && row < opy + oph);
                        uint32_t a = (native >> 24) & 0xFFu;
                        uint32_t sa = surf_alpha;
                        native = ((a * sa / 255u) << 24) |
                                 ((((native >> 16) & 0xFFu) * sa / 255u) << 16) |
                                 ((((native >> 8) & 0xFFu) * sa / 255u) << 8) |
                                 ((native & 0xFFu) * sa / 255u);
                        a = a * sa / 255u;
                        if (opaque || a == 255) { d[k] = native; continue; }
                        if (a == 0) continue;
                        d[k] = premul_over(native, d[k], a);
                    }
                    return;
                }
                bool row_op = (opw > 0 && oph > 0 && row >= opy && row < opy + oph);
                if (!row_op) { BlitSIMD::BlendPremulOver(d, s, (size_t)n); return; }
                int ox0 = opx, ox1 = opx + opw;
                if (ox0 < a0) ox0 = a0;
                if (ox1 > a1) ox1 = a1;
                if (ox1 < ox0) ox1 = ox0;
                if (ox0 > a0) BlitSIMD::BlendPremulOver(d, s, (size_t)(ox0 - a0));
                if (ox1 > ox0) BlitSIMD::Copy(d + (ox0 - a0), s + (ox0 - a0), (size_t)(ox1 - ox0));
                if (a1 > ox1) BlitSIMD::BlendPremulOver(d + (ox1 - a0), s + (ox1 - a0), (size_t)(a1 - ox1));
            };
            if (Graphics::ClipRegionOn()) {
                int rn = Graphics::ClipRegionCount();
                for (int rb = 0; rb < rn; rb++) {
                    Graphics::Rect b = Graphics::ClipRegionBox(rb);
                    if (py < b.y || py >= b.y + b.h) continue;
                    int a0 = dst_x + cx0 > b.x ? dst_x + cx0 : b.x;
                    int a1 = dst_x + cx1 < b.x + b.w ? dst_x + cx1 : b.x + b.w;
                    if (a1 <= a0) continue;
                    int col0 = a0 - dst_x, col1 = a1 - dst_x;
                    if (col0 < cx0) col0 = cx0;
                    if (col1 > cx1) col1 = cx1;
                    span(col0, col1);
                }
            } else {
                span(cx0, cx1);
            }
        }
        };
        if (!(FrameCost::g_par_blit && (int64_t)(ry1 - ry0) * (cx1 - cx0) >= (FrameCost::g_par_bands ? (1 << 20) : (1 << 18)) && WMMotion::ParallelBands(band, &job, ry0, ry1, (size_t)(cx1 - cx0) * 4u)))
            band(&job, ry0, ry1);
        return;
    }

    // fast 32bpp path: direct word stores into the back buffer.
    for (int row = 0; row < bh; row++) {
        int py = dst_y + row;
        if (py < clip_y || py >= clip_y + clip_h) continue;
        if (py < 0 || py >= sh) continue;
        const uint32_t* s = (const uint32_t*)(src + (size_t)row * stride);
        uint8_t* dst_row = fb + (size_t)py * pitch;
        for (int col = 0; col < bw; col++) {
            int px = dst_x + col;
            if (px < clip_x || px >= clip_x + clip_w) continue;
            if (px < 0 || px >= sw) continue;
            if (!Graphics::ClipRegionHit(px, py)) continue;
            uint32_t native = shm_px_to_native(s[col], fmt);
            uint32_t* d = (uint32_t*)(dst_row + (size_t)px * 4);
            if (!src_premul) {
                // default path: per-window opacity modulates the client pixels
                // exactly like the per-pixel path below does.
                if (surf_alpha < 255) *d = Graphics::BlendColors(native, *d, surf_alpha);
                else                  *d = native;
                continue;
            }
            if (fmt != WL_SHM_ARGB8888) {
                // childalpha flag on, opaque format: still honour the window
                // opacity (parity with the per-pixel path).
                if (surf_alpha < 255) *d = Graphics::BlendColors(native, *d, surf_alpha);
                else                  *d = native;
                continue;
            }
            bool opaque = (opw > 0 && oph > 0 &&
                           col >= opx && col < opx + opw && row >= opy && row < opy + oph);
            uint32_t a = (native >> 24) & 0xFFu;
            if (surf_alpha < 255) {
                uint32_t sa = surf_alpha;
                native = ((a * sa / 255u) << 24) |
                         ((((native >> 16) & 0xFFu) * sa / 255u) << 16) |
                         ((((native >> 8) & 0xFFu) * sa / 255u) << 8) |
                         ((native & 0xFFu) * sa / 255u);
                a = a * sa / 255u;
            }
            if (opaque || a == 255) { *d = native; continue; }
            if (a == 0) continue;
            *d = premul_over(native, *d, a);
        }
    }
}

// blit a surface's attached buffer into its window content rect. when
// use_damage is true, only the surface's accumulated damage rect is
// painted (incremental commit path); otherwise the whole buffer is painted
// (full wm repaint path). returns true if any pixels were written.
void blit_surface_region(Client* c, Object* surf, Window* win, bool use_damage,
                         int ox, int oy, bool src_alpha) {
    if (!surf || !win) return;
    // read the surface shadow when it has one; use the raw pool only before the first fill.
    // the shadow path does not need a live wl_buffer: gtk destroys buffers once released and the
    // pending id can name a dead object at repaint time.
    const uint8_t* base; uint32_t psize, sstride, soff, sfmt;
    int bw, bh;
    if (surf->shadow && surf->shadow_filled) {
        bw = surf->shadow_w; bh = surf->shadow_h;
        base    = surf->shadow;
        psize   = (uint32_t)shadow_bytes(*surf);
        sstride = shadow_stride(*surf);
        soff    = 0;
        sfmt    = surf->shadow_fmt;
    } else {
        uint32_t bid = surf->pending_buffer_id;
        if (bid == 0) return;                   // nothing attached
        Object* buf = find_obj(c, bid);
        if (!buf || buf->iface != WL_BUFFER) return;
        // a dropped client's pools are unpinned (kurono.wl.poolfree), so its backing may
        // be gone. with no filled shadow there is nothing safe to read: skip it. this runs
        // on the pump thread, the same one that drops clients.
        if (g_wl_poolfree && !c->in_use) return;
        bw = buf->width; bh = buf->height;
        Object* pool = find_obj(c, buf->buf_pool_id);
        base  = (pool && pool->iface == WL_SHM_POOL) ? pool->pool_base : nullptr;
        psize = (pool) ? pool->pool_size : 0;
        sstride = buf->buf_stride;
        soff    = buf->buf_offset;
        sfmt    = buf->buf_format;
        if (!base) return;                      // no mapping yet - nothing to draw
    }
    if (bw <= 0 || bh <= 0) return;
    // content rect = where the client pixels land on screen.
    int cx = win->content_x;
    int cy = win->content_y;
    int cw = win->content_w;
    int ch = win->content_h;
    if (cw <= 0 || ch <= 0) return;
    if (g_wltrace) {
        static int s_bl = 0;
        if (s_bl < 24) {
            s_bl++;
            SerialLogger::Log("[wld] win="); SerialLogger::LogDec(win->id);
            SerialLogger::Log(" surf="); SerialLogger::LogDec((int)surf->id);
            SerialLogger::Log(" cr="); SerialLogger::LogDec(cx); SerialLogger::Log(","); SerialLogger::LogDec(cy);
            SerialLogger::Log(","); SerialLogger::LogDec(cw); SerialLogger::Log(","); SerialLogger::LogDec(ch);
            SerialLogger::Log(" bw="); SerialLogger::LogDec(bw); SerialLogger::Log("x"); SerialLogger::LogDec(bh);
            SerialLogger::Log(" sh="); SerialLogger::LogDec(surf->shadow_filled ? 1 : 0);
            SerialLogger::Log(" dam="); SerialLogger::LogDec(use_damage ? 1 : 0);
            SerialLogger::Log("\r\n");
        }
    }

    // region in surface-local coords; default to the full buffer.
    int dx = 0, dy = 0, dw = bw, dh = bh;
    if (use_damage && surf->damage.valid) {
        dx = surf->damage.x; dy = surf->damage.y;
        dw = surf->damage.w; dh = surf->damage.h;
        if (dx < 0) { dw += dx; dx = 0; }
        if (dy < 0) { dh += dy; dy = 0; }
        if (dx + dw > bw) dw = bw - dx;
        if (dy + dh > bh) dh = bh - dy;
    }
    if (dw <= 0 || dh <= 0) return;
    // kurono.gfx.scissor=1, outside a compositor pass (a commit): mark the damage and
    // let the window's render thunk blit it inside the pass, in stacking order. a blit
    // here went straight into the back buffer over any window stacked above this one;
    // a frame repaints that, but a move-by-copy of the window on top first carried the
    // foreign pixels to its new place, where nothing repaints them.
    if (Graphics::ScissorEnabled() && !g_wl_scdirect) {
        int gx, gy, gw, gh;
        if (!Graphics::GetScissor(gx, gy, gw, gh) && !(g_wl_pass > 0 && g_wl_scenepass)) {
            // nobody sees it: the kept picture is up to date, the screen has nothing to redraw.
            // while something is shared every window counts as seen.
            if (FrameCost::g_hidden_rest && !KCast::SharingActive() && WindowManager::Hidden(win->id)) return;
            const int np = use_damage && surf->damage.valid ? surf->dparts : 0;
            bool any = false;
            for (int k = np ? 0 : -1; k < np; k++) {
                int x0 = cx + ox + (k < 0 ? dx : surf->dpart[k].x), y0 = cy + oy + (k < 0 ? dy : surf->dpart[k].y);
                int x1 = x0 + (k < 0 ? dw : surf->dpart[k].w), y1 = y0 + (k < 0 ? dh : surf->dpart[k].h);
                if (x0 < cx) x0 = cx;
                if (y0 < cy) y0 = cy;
                if (x1 > cx + cw) x1 = cx + cw;
                if (y1 > cy + ch) y1 = cy + ch;
                if (x1 > x0 && y1 > y0) {
                    Graphics::MarkDirty(x0, y0, x1 - x0, y1 - y0);
                    wpd_add(win->id, x0, y0, x1 - x0, y1 - y0);
                    any = true;
                }
            }
            // the rects alone wake nobody: the gui loop asks for this flag, heard no and slept until its 250 ms
            // safety frame. a page that moves showed 4 pictures a second. kurono.wl.commitdirty=0 reverts.
            if (any && g_wl_commitdirty) Graphics::MarkUIDirty();
            return;
        }
    }

    // bound the last byte we would touch against the source size so a short /
    // malformed pool (or a stale shadow) can never read out of bounds.
    const uint8_t* src = base + soff
                       + (size_t)dy * sstride
                       + (size_t)dx * 4u;
    size_t last = soff
                + (size_t)(dy + dh - 1) * sstride
                + (size_t)(dx + dw) * 4u;
    if (sstride < (uint32_t)(dx + dw) * 4u) return;           // malformed stride
    if (last > psize) return;                                 // out-of-bounds source read

    // effective alpha = surface alpha combined with the bridged window's
    // wm opacity, so WindowManager::SetAlpha modulates client content too.
    //
    uint32_t wm_a = WindowManager::GetAlpha(win->id);
    uint32_t eff  = ((uint32_t)surf->surf_alpha * wm_a) / 255u;
    if (eff > 255) eff = 255;
    // ox and oy offset a subsurface inside its parent window. the clip stays the parent rect, so
    // a subsurface cannot paint outside it. the opaque region shifts into source coordinates.
    int opx = 0, opy = 0, opw = 0, oph = 0;
    if (src_alpha && sfmt == WL_SHM_ARGB8888 && surf->opq_valid) {
        opx = surf->opq_x - dx; opy = surf->opq_y - dy;
        opw = surf->opq_w; oph = surf->opq_h;
    }
    blit_argb(src, sstride, dw, dh, sfmt,
              cx + ox + dx, cy + oy + dy,
              cx, cy, cw, ch, (uint8_t)eff, src_alpha, opx, opy, opw, oph);
    if (use_damage) Graphics::MarkDirty(cx + ox + dx, cy + oy + dy, dw, dh);
}

// find the wl_subsurface role object that wraps `surf_id` (i.e. gives that
// wl_surface the subsurface role). returns null if surf is a plain surface.
//
Object* find_subsurface_role(Client* c, uint32_t surf_id) {
    if (surf_id == 0) return nullptr;
    for (int i = 0; i < WL_MAX_OBJECTS; i++) {
        Object& o = c->objects[i];
        if (o.in_use && o.iface == WL_SUBSURFACE && o.parent_surface_id == surf_id)
            return &o;
    }
    return nullptr;
}

// composite every subsurface parented to `parent_surf` onto `pwin` (which the
// parent already painted), each at its set_position offset, on top. called
// after a parent's own blit so the parent's (often black csd) buffer never
// covers the real content the client drew into its child surface.
// true while `surf` holds a live xdg_popup role.
bool popup_live(Client* c, Object* surf) {
    if (!surf || !surf->popup_obj) return false;
    Object* po = find_obj(c, surf->popup_obj);
    return po && po->iface == XDG_POPUP;
}

// true when an xdg_toplevel gives `sid` the toplevel role. only such surfaces
// own a wm window; a role-less surface (a gtk cursor surface, a dnd icon) has
// nothing to show.
bool has_toplevel_role(Client* c, uint32_t sid) {
    if (sid == 0) return false;
    for (int i = 0; i < c->object_high; i++) {
        Object& o = c->objects[i];
        if (o.in_use && o.iface == XDG_TOPLEVEL && o.parent_surface_id == sid) return true;
    }
    return false;
}

// one step up the surface tree: the parent wl_surface of a subsurface or a
// popup, and this surface's BUFFER origin in the parent's buffer coords. a
// popup's configured x/y is relative to the parent's window geometry and its
// own buffer starts geo_x/geo_y before its geometry.
Object* surface_tree_parent(Client* c, Object* surf, int& bx, int& by, bool& is_popup) {
    is_popup = false;
    Object* role = find_subsurface_role(c, surf->id);
    if (role) {
        Object* p = find_obj(c, role->subsurface_parent);
        if (!p || p->iface != WL_SURFACE || p == surf) return nullptr;
        bx = role->subsurface_x; by = role->subsurface_y;
        return p;
    }
    if (popup_live(c, surf)) {
        Object* p = find_obj(c, surf->popup_parent_sid);
        if (!p || p->iface != WL_SURFACE || p == surf) return nullptr;
        bx = p->geo_x + surf->popup_x - surf->geo_x;
        by = p->geo_y + surf->popup_y - surf->geo_y;
        is_popup = true;
        return p;
    }
    return nullptr;
}

// walk up to the surface that owns the window, returning the content offset and whether the chain
// crosses a popup. the walk must go deeper than one level because gecko nests a surface inside a
// tooltip subsurface.
Object* surface_tree_root(Client* c, Object* surf, int& ox, int& oy, bool& in_popup) {
    int ax = 0, ay = 0;
    in_popup = false;
    Object* s = surf;
    for (int d = 0; d < 8 && s; d++) {
        if (s->wm_window) { ox = ax - s->geo_x; oy = ay - s->geo_y; return s; }
        int bx = 0, by = 0; bool pp = false;
        Object* p = surface_tree_parent(c, s, bx, by, pp);
        if (!p) return nullptr;
        if (pp) in_popup = true;
        ax += bx; ay += by;
        s = p;
    }
    return nullptr;
}

// the tree changed shape (a popup or subsurface went away): repaint the window
// it was composited onto, or its pixels stay on screen.
void mark_tree_root_dirty(Client* c, Object* surf) {
    if (!surf) return;
    int ox, oy; bool ip;
    Object* root = surface_tree_root(c, surf, ox, oy, ip);
    if (root && root->wm_window) WindowManager::MarkDirty((int)(intptr_t)root->wm_window);
}

// composite everything stacked on `parent` (whose buffer origin sits at content
// coords pox/poy): its subsurfaces, each with its own subtree, then its live
// popups oldest first, so a popup is above the whole tree it belongs to.
void blit_surface_children(Client* c, Object* parent, Window* win, int pox, int poy, int depth) {
    if (depth > 6) return;
    for (int i = 0; i < c->object_high; i++) {
        Object& ss = c->objects[i];
        if (!ss.in_use || ss.iface != WL_SUBSURFACE) continue;
        if (ss.subsurface_parent != parent->id) continue;
        Object* child = find_obj(c, ss.parent_surface_id);
        if (!child || child == parent) continue;
        int ox = pox + ss.subsurface_x, oy = poy + ss.subsurface_y;
        // a filled shadow is displayable even when the client has since detached
        // or DESTROYED the committed wl_buffer (gtk destroys released buffers).
        if (child->pending_buffer_id != 0 || (child->shadow && child->shadow_filled))
            blit_surface_region(c, child, win, /*use_damage=*/false, ox, oy, client_alpha(c));
        blit_surface_children(c, child, win, ox, oy, depth + 1);
    }
    uint32_t last = 0;
    for (int guard = 0; guard < 16; guard++) {
        Object* best = nullptr;
        for (int i = 0; i < c->object_high; i++) {
            Object& o = c->objects[i];
            if (!o.in_use || o.iface != WL_SURFACE || !o.popup_obj) continue;
            if (o.popup_parent_sid != parent->id || o.popup_seq <= last) continue;
            if (best && o.popup_seq >= best->popup_seq) continue;
            if (!popup_live(c, &o)) continue;
            if (find_subsurface_role(c, o.id)) continue;   // drawn as a subsurface already
            best = &o;
        }
        if (!best) break;
        last = best->popup_seq;
        int ox = pox + parent->geo_x + best->popup_x - best->geo_x;
        int oy = poy + parent->geo_y + best->popup_y - best->geo_y;
        if (best->shadow && best->shadow_filled)
            blit_surface_region(c, best, win, /*use_damage=*/false, ox, oy, client_alpha(c));
        blit_surface_children(c, best, win, ox, oy, depth + 1);
    }
}

void blit_child_subsurfaces(Client* c, Object* parent_surf, Window* pwin) {
    if (!parent_surf || !pwin) return;
    blit_surface_children(c, parent_surf, pwin, -parent_surf->geo_x, -parent_surf->geo_y, 0);
}

// re-home a child surface that committed before its parent was mapped. its temporary window is
// closed and the surface is composited onto the parent. do this now, not on the child's next
// commit, or a static tooltip keeps a stray window.
void rehome_temp_children(Client* c, Object* root_surf) {
    if (!c || !root_surf || !root_surf->wm_window) return;
    int closed = 0;
    for (int i = 0; i < c->object_high; i++) {
        Object& ch = c->objects[i];
        if (!ch.in_use || ch.iface != WL_SURFACE || ch.id == root_surf->id || !ch.wm_window)
            continue;
        int ox = 0, oy = 0; bool ip = false;
        if (surface_tree_root(c, &ch, ox, oy, ip) != root_surf) continue;
        int wid = (int)(intptr_t)ch.wm_window;
        WindowManager::CloseWindow(wid);
        winmap_clear(wid);
        ch.wm_window = nullptr;
        closed++;
        static int s_logs = 0;
        if (s_logs < 8) {
            s_logs++;
            SerialLogger::Log("[wl] rehome child sid="); SerialLogger::LogDec((int)ch.id);
            SerialLogger::Log(" into window "); SerialLogger::LogDec((int)(intptr_t)root_surf->wm_window);
            SerialLogger::Log("\r\n");
        }
    }
    if (closed) WindowManager::MarkDirty((int)(intptr_t)root_surf->wm_window);
}

// xdg_positioner placement on one axis. side -1 = left/top, 1 = right/bottom,
// 0 = centre, for both the anchor point on the anchor rect and the direction
// the popup grows from it (gravity).
int popup_axis_pos(int a0, int alen, int aside, int gside, int off, int len) {
    int pt = aside < 0 ? a0 : (aside > 0 ? a0 + alen : a0 + alen / 2);
    int p  = gside < 0 ? pt - len : (gside > 0 ? pt : pt - len / 2);
    return p + off;
}

// place, then apply the constraint adjustments in the order the protocol
// gives them (flip, slide, resize) against [lo, hi). hi <= lo = no bounds.
void popup_axis(int a0, int alen, int aside, int gside, int off, int lo, int hi,
                bool flip, bool slide, bool resize, int& pos, int& len) {
    pos = popup_axis_pos(a0, alen, aside, gside, off, len);
    if (hi <= lo) return;
    if (pos >= lo && pos + len <= hi) return;
    if (flip) {
        int fp = popup_axis_pos(a0, alen, -aside, -gside, -off, len);
        if (fp >= lo && fp + len <= hi) { pos = fp; return; }
    }
    if (slide) {
        if (pos + len > hi) pos = hi - len;
        if (pos < lo) pos = lo;
    }
    if (resize) {
        if (pos < lo) { len -= lo - pos; pos = lo; }
        if (pos + len > hi) len = hi - pos;
        if (len < 1) len = 1;
    }
}

// anchor / gravity enum -> per-axis side: none 0, top 1, bottom 2, left 3,
// right 4, top_left 5, bottom_left 6, top_right 7, bottom_right 8.
inline int xdg_side_x(uint32_t e) { return (e == 3 || e == 5 || e == 6) ? -1 : (e == 4 || e == 7 || e == 8) ? 1 : 0; }
inline int xdg_side_y(uint32_t e) { return (e == 1 || e == 5 || e == 7) ? -1 : (e == 2 || e == 6 || e == 8) ? 1 : 0; }

void wlpop_log(const char* what, Object* s, int a, int b, int c2, int d);

// compute the popup's geometry from a positioner. the compositor's
// constraint area is the root window's content: a popup is composited onto
// that window, so anything outside it would be clipped away.
void popup_place(Client* c, Object* psurf, Object* pos, Object* parent) {
    int w = pos->pos_w > 0 ? pos->pos_w : 1;
    int h = pos->pos_h > 0 ? pos->pos_h : 1;
    int lox = 0, hix = 0, loy = 0, hiy = 0;
    int pox = 0, poy = 0; bool ip = false;
    Object* root = surface_tree_root(c, parent, pox, poy, ip);
    if (root && root->wm_window) {
        Window* rw = WindowManager::GetWindow((int)(intptr_t)root->wm_window);
        int W = root->geo_w > 0 ? root->geo_w : (rw ? rw->content_w : 0);
        int H = root->geo_h > 0 ? root->geo_h : (rw ? rw->content_h : 0);
        // the parent's window-geometry origin in root content coords.
        int gx = pox + parent->geo_x, gy = poy + parent->geo_y;
        lox = -gx; hix = W - gx; loy = -gy; hiy = H - gy;
        // a window that hangs over an edge keeps its popups on the screen
        if (rw) {
            const int sx = rw->content_x + gx, sy = rw->content_y + gy;
            const int l = -sx, r = WindowManager::GetScreenWidth() - sx;
            const int t = -sy, b = WindowManager::GetScreenHeight() - sy;
            if (l > lox && l < hix) lox = l;
            if (r < hix && r > lox) hix = r;
            if (t > loy && t < hiy) loy = t;
            if (b < hiy && b > loy) hiy = b;
        }
    }
    uint32_t ca = pos->pos_cadj;
    int x = 0, y = 0;
    popup_axis(pos->pos_ax, pos->pos_aw, xdg_side_x(pos->pos_anchor), xdg_side_x(pos->pos_gravity),
               pos->pos_ox, lox, hix, (ca & 4) != 0, (ca & 1) != 0, (ca & 16) != 0, x, w);
    popup_axis(pos->pos_ay, pos->pos_ah, xdg_side_y(pos->pos_anchor), xdg_side_y(pos->pos_gravity),
               pos->pos_oy, loy, hiy, (ca & 8) != 0, (ca & 2) != 0, (ca & 32) != 0, y, h);
    psurf->popup_x = x; psurf->popup_y = y;
    psurf->popup_w = w; psurf->popup_h = h;
    wlpop_log("place", psurf, x, y, w, h);
}

// bounded popup log: where each popup was placed, first 32 a boot.
int g_wlpop_logs = 0;
void wlpop_log(const char* what, Object* s, int a, int b, int c2, int d) {
    if (g_wlpop_logs >= 32 || !s) return;
    g_wlpop_logs++;
    SerialLogger::Log("[wlpop] "); SerialLogger::Log(what);
    SerialLogger::Log(" sid="); SerialLogger::LogDec((int)s->id);
    SerialLogger::Log(" "); SerialLogger::LogDec(a); SerialLogger::Log(",");
    SerialLogger::LogDec(b); SerialLogger::Log(" "); SerialLogger::LogDec(c2);
    SerialLogger::Log("x"); SerialLogger::LogDec(d);
    SerialLogger::Log(" geo="); SerialLogger::LogDec(s->geo_x); SerialLogger::Log(",");
    SerialLogger::LogDec(s->geo_y); SerialLogger::Log(" ");
    SerialLogger::LogDec(s->geo_w); SerialLogger::Log("x"); SerialLogger::LogDec(s->geo_h);
    SerialLogger::Log("\r\n");
}

// xdg_popup.configure (+ repositioned for a reposition request) and the
// closing xdg_surface.configure.
void popup_send_configure(Client* c, Object* popup, Object* psurf, bool repos, uint32_t token) {
    if (repos) { uint8_t tk[4]; put32(tk, token); send_event(c, popup->id, 2, tk, 4); }
    uint8_t pc[16];
    put32(pc + 0,  (uint32_t)psurf->popup_x);
    put32(pc + 4,  (uint32_t)psurf->popup_y);
    put32(pc + 8,  (uint32_t)psurf->popup_w);
    put32(pc + 12, (uint32_t)psurf->popup_h);
    send_event(c, popup->id, 0, pc, 16);
    if (popup->popup_xs && find_obj(c, popup->popup_xs)) {
        uint8_t srl[4]; put32(srl, c->serial_next++);
        send_event(c, popup->popup_xs, 0, srl, 4);
    }
}

// kurono.wl.shadowstat=1: emit the accumulated shadow cost once a second. called
// from commit context, so it is a diagnostic only (the uart is slow).
void shadowstat_note(uint64_t alloc_us, uint64_t copy_us, uint64_t copy_bytes,
                     bool resize, bool alloc) {
    if (!g_wl_shadowstat) return;
    g_ss_commits++;
    if (resize) g_ss_resizes++;
    if (alloc)  g_ss_allocs++;
    g_ss_alloc_us += alloc_us;
    g_ss_copy_us  += copy_us;
    g_ss_copy_kb  += copy_bytes >> 10;
    uint32_t now = Timer::GetRealMs();
    if (g_ss_t0_ms == 0) { g_ss_t0_ms = now; return; }
    if (now - g_ss_t0_ms < 1000) return;
    SerialLogger::Log("[wls] t="); SerialLogger::LogDec(now);
    SerialLogger::Log(" commits="); SerialLogger::LogDec(g_ss_commits);
    SerialLogger::Log(" resize=");  SerialLogger::LogDec(g_ss_resizes);
    SerialLogger::Log(" alloc=");   SerialLogger::LogDec(g_ss_allocs);
    SerialLogger::Log(" alloc_us="); SerialLogger::LogDec((uint32_t)g_ss_alloc_us);
    SerialLogger::Log(" copy_us=");  SerialLogger::LogDec((uint32_t)g_ss_copy_us);
    SerialLogger::Log(" copy_kb=");  SerialLogger::LogDec((uint32_t)g_ss_copy_kb);
    SerialLogger::Log("\r\n");
    g_ss_t0_ms = now;
    g_ss_commits = g_ss_resizes = g_ss_allocs = 0;
    g_ss_alloc_us = g_ss_copy_us = g_ss_copy_kb = 0;
}

// kurono.wl.shadowreuse lets a shadow grow to a new buffer size without dropping the picture. the
// overlap keeps its pixels and the new ring is blacked once. returns false if geometry
// or budget cannot be shown.
bool shadow_reuse_size(Object* s, int bw, int bh) {
    if ((uint64_t)bw * (uint64_t)bh > WL_MAX_BUF_PX) return false;
    int old_w = s->shadow_w, old_h = s->shadow_h;
    bool had = s->shadow && s->shadow_filled;
    bool realloc = !s->shadow || s->shadow_cap_w < bw || s->shadow_cap_h < bh;
    if (realloc) {
        int capw = shadow_class(bw), caph = shadow_class(bh);
        uint64_t need = (uint64_t)capw * (uint64_t)caph * 4u;
        uint64_t have = s->shadow ? shadow_bytes(*s) : 0;
        if (g_shadow_bytes - have + need > WL_MAX_SHADOW_TOTAL) {
            static int s_budget_logs = 0;
            if (s_budget_logs < 4) {
                s_budget_logs++;
                SerialLogger::Log("[wl] shadow budget full, surface not shown\r\n");
            }
            return false;
        }
        uint8_t* nb = (uint8_t*)KernelHeap::Alloc((size_t)need);
        if (!nb) return false;
        // keep the old picture for the overlap; the rest is blacked below.
        if (had) {
            int cw = old_w < bw ? old_w : bw;
            int ch = old_h < bh ? old_h : bh;
            uint32_t osstride = shadow_stride(*s);
            size_t nsstride = (size_t)capw * 4u;
            for (int row = 0; row < ch; row++)
                memcpy(nb + (size_t)row * nsstride, s->shadow + (size_t)row * osstride,
                       (size_t)cw * 4u);
        }
        if (s->shadow) KernelHeap::Free(s->shadow);
        g_shadow_bytes = g_shadow_bytes - have + need;
        s->shadow = nb;
        s->shadow_cap_w = capw; s->shadow_cap_h = caph;
    }
    if (had) {
        int cw = old_w < bw ? old_w : bw;
        int ch = old_h < bh ? old_h : bh;
        uint32_t stride = shadow_stride(*s);
        const uint32_t black = 0x00000000u;   // what a fresh zeroed client buffer shows
        for (int row = 0; row < ch; row++) {
            uint32_t* p = (uint32_t*)(s->shadow + (size_t)row * stride);
            for (int x = cw; x < bw; x++) p[x] = black;
        }
        for (int row = ch; row < bh; row++) {
            uint32_t* p = (uint32_t*)(s->shadow + (size_t)row * stride);
            for (int x = 0; x < bw; x++) p[x] = black;
        }
    }
    s->shadow_w = bw; s->shadow_h = bh;
    s->shadow_filled = had;
    return true;
}

// copy committed pixels into the surface shadow, which every blit reads. incremental clients
// attach a mostly zero buffer each frame, so reading the raw buffer would wipe the accumulated
// picture. dmabuf copies walk pages, with a reference keeping them alive.
bool wl_dmabuf_copy_rect(Object* buf, int dx, int dy, int dw, int dh,
                         uint8_t* dst, uint32_t dst_stride) {
    for (int row = 0; row < dh; row++) {
        uint64_t off = (uint64_t)buf->buf_offset
                     + (uint64_t)(dy + row) * (uint64_t)buf->buf_stride
                     + (uint64_t)dx * 4u;
        uint8_t* d = dst + (size_t)row * dst_stride;
        uint32_t left = (uint32_t)dw * 4u;
        while (left) {
            uint64_t page = off >> 12;
            uint32_t po   = (uint32_t)(off & 0xFFFu);
            uint32_t n    = 4096u - po;
            if (n > left) n = left;
            uint64_t phys = KldDri::DmabufFrame(buf->dmabuf_id, (uint32_t)page);
            if (!phys) return false;
            memcpy(d, (const uint8_t*)PMM::PhysToVirt(phys) + po, n);
            d += n; off += n; left -= n;
        }
    }
    return true;
}

void update_surface_shadow(Client* c, Object* surf, Object* buf) {
    int bw = buf->width, bh = buf->height;
    if (bw <= 0 || bh <= 0) return;
    const uint8_t* base = buf->buf_base;
    uint32_t psize = buf->buf_base_size;
    const bool dma = buf->dmabuf_id != 0;
    if (dma) {
        uint32_t pages = KldDri::DmabufPages(buf->dmabuf_id);
        if (!pages) return;                     // the dma-buf is gone
        psize = pages * 4096u;
    } else {
        if (!base) {
            Object* pool = find_obj(c, buf->buf_pool_id);   // pre-create_buffer path
            base = (pool && pool->iface == WL_SHM_POOL) ? pool->pool_base : nullptr;
            psize = pool ? pool->pool_size : 0;
        }
        if (!base) return;                      // no mapping yet - nothing to copy
    }

    uint64_t ss_t0 = g_wl_shadowstat ? GfxTrace::NowUs() : 0;
    bool ss_resize = surf->shadow && (surf->shadow_w != bw || surf->shadow_h != bh);
    bool ss_alloc = false;
    // (re)allocate on first use or resize; a resize invalidates old content.
    if (!surf->shadow || surf->shadow_w != bw || surf->shadow_h != bh) {
        ss_alloc = true;
        if (g_wl_shadowreuse) {
            // grow-only size-classed shadow; keeps the picture across the resize
            // and leaves shadow_filled true so only the damage is copied below.
            if (!shadow_reuse_size(surf, bw, bh)) return;
        } else {
            shadow_release(*surf);
            surf->shadow_filled = false;
            uint64_t need = (uint64_t)bw * (uint64_t)bh * 4u;
            if ((uint64_t)bw * (uint64_t)bh > WL_MAX_BUF_PX) return;
            if (g_shadow_bytes + need > WL_MAX_SHADOW_TOTAL) {
                static int s_budget_logs = 0;
                if (s_budget_logs < 4) {
                    s_budget_logs++;
                    SerialLogger::Log("[wl] shadow budget full, surface not shown\r\n");
                }
                return;
            }
            surf->shadow = (uint8_t*)KernelHeap::Alloc((size_t)need);
            if (!surf->shadow) return;
            surf->shadow_w = bw; surf->shadow_h = bh;
            g_shadow_bytes += need;
        }
    }
    uint64_t ss_t1 = g_wl_shadowstat ? GfxTrace::NowUs() : 0;

    // region to copy: full buffer until the shadow is filled once; after that
    // honour the damage rect (a damage-less commit copies nothing - per the
    // protocol it changed nothing).
    int dx = 0, dy = 0, dw = bw, dh = bh;
    if (surf->shadow_filled) {
        if (!surf->damage.valid) return;
        dx = surf->damage.x; dy = surf->damage.y;
        dw = surf->damage.w; dh = surf->damage.h;
        if (dx < 0) { dw += dx; dx = 0; }
        if (dy < 0) { dh += dy; dy = 0; }
        if (dx + dw > bw) dw = bw - dx;
        if (dy + dh > bh) dh = bh - dy;
        if (dw <= 0 || dh <= 0) return;
    }
    // bound the source against the pool like the blit does.
    if (buf->buf_stride < (uint32_t)(dx + dw) * 4u) return;
    size_t last = buf->buf_offset + (size_t)(dy + dh - 1) * buf->buf_stride
                + (size_t)(dx + dw) * 4u;
    if (last > psize) return;
    {
        uint32_t dstride = shadow_stride(*surf);
        if (dma) {
            if (!wl_dmabuf_copy_rect(buf, dx, dy, dw, dh,
                                     surf->shadow + (size_t)dy * dstride + (size_t)dx * 4u,
                                     dstride))
                return;                         // a frame vanished: keep the old picture
        } else {
            // the parts lie inside the box that was checked against the pool above
            const int np = surf->shadow_filled && surf->damage.valid ? surf->dparts : 0;
            for (int k = 0; k < np; k++) {
                int px = surf->dpart[k].x, py = surf->dpart[k].y, pw = surf->dpart[k].w, ph = surf->dpart[k].h;
                if (px + pw > dx + dw) pw = dx + dw - px;
                if (py + ph > dy + dh) ph = dy + dh - py;
                if (px < dx || py < dy || pw <= 0) continue;
                for (int row = 0; row < ph; row++)
                    memcpy(surf->shadow + (size_t)(py + row) * dstride + (size_t)px * 4u,
                           base + buf->buf_offset + (size_t)(py + row) * buf->buf_stride + (size_t)px * 4u, (size_t)pw * 4u);
            }
            if (!np) for (int row = 0; row < dh; row++) {
                const uint8_t* s = base + buf->buf_offset
                                 + (size_t)(dy + row) * buf->buf_stride + (size_t)dx * 4u;
                uint8_t* d = surf->shadow + (size_t)(dy + row) * dstride + (size_t)dx * 4u;
                memcpy(d, s, (size_t)dw * 4u);
            }
        }
    }
    if (g_wl_shadowstat)
        shadowstat_note(ss_t1 - ss_t0, GfxTrace::NowUs() - ss_t1,
                        (uint64_t)dw * (uint64_t)dh * 4u, ss_resize, ss_alloc);
    surf->shadow_fmt    = buf->buf_format;
    surf->shadow_filled = true;
    surf->shadow_seq++;
}

// apply the surface's currently-attached buffer to its window on commit:
// resolve the buffer, bridge a window if needed, then blit the damaged
// region. on the first commit (no prior damage) the whole buffer is
// painted.
void commit_surface(Client* c, Object* surf) {
    uint32_t bid = surf->pending_buffer_id;
    bool fresh = surf->attach_pending;
    surf->attach_pending = false;
    if (!fresh) {
        // no attach since the last commit: the content did not change, and the
        // released buffer is the client's again. nothing to read. a temporary
        // own-window still re-homes once its parent has mapped.
        if (surf->wm_window) {
            Object* hr = find_subsurface_role(c, surf->id);
            Object* hp = hr ? find_obj(c, hr->subsurface_parent) : nullptr;
            if (hp && hp != surf && hp->wm_window) {
                int twid = (int)(intptr_t)surf->wm_window;
                WindowManager::CloseWindow(twid);
                winmap_clear(twid);
                surf->wm_window = nullptr;
                WindowManager::MarkDirty((int)(intptr_t)hp->wm_window);
            }
        }
        surf->damage.valid = false;
        return;
    }
    if (bid == 0) {
        // attach(null) and commit unmaps the surface. for a subsurface or popup, drop its picture and
        // repaint what it covered. a toplevel takes the other path, and its window goes with the
        // xdg_toplevel.
        if (!surf->wm_window && surf->shadow) {
            mark_tree_root_dirty(c, surf);
            shadow_release(*surf);
            surf->shadow_filled = false;
            mark_tree_root_dirty(c, surf);
        }
        surf->damage.valid = false;
        return;
    }
    Object* buf = find_obj(c, bid);
    if (!buf || buf->iface != WL_BUFFER) return;
    int bw = buf->width;
    int bh = buf->height;
    if (bw <= 0 || bh <= 0) return;
    // accumulate this commit's pixels into the shadow BEFORE any blit - all
    // blits below (and later wm repaints) read the shadow.
    update_surface_shadow(c, surf, buf);
    if (g_wltrace) {
        static int s_cm = 0;
        if (s_cm < 24) {
            s_cm++;
            uint32_t px0 = 0xFFFFFFFFu, pxc = 0xFFFFFFFFu;
            const uint8_t* b0 = buf->buf_base ? buf->buf_base + buf->buf_offset : nullptr;
            if (b0) { px0 = *(const uint32_t*)b0;
                      pxc = *(const uint32_t*)(b0 + (uint64_t)(buf->height / 2) * buf->buf_stride + (uint64_t)(buf->width / 2) * 4u); }
            SerialLogger::Log("[wlc] surf="); SerialLogger::LogDec((int)surf->id);
            SerialLogger::Log(" buf="); SerialLogger::LogDec((int)buf->id);
            SerialLogger::Log(" dam="); SerialLogger::LogDec(surf->damage.valid ? 1 : 0);
            SerialLogger::Log(" filled="); SerialLogger::LogDec(surf->shadow_filled ? 1 : 0);
            SerialLogger::Log(" px0="); SerialLogger::LogHex(px0);
            SerialLogger::Log(" pxc="); SerialLogger::LogHex(pxc);
            if (surf->shadow && surf->shadow_w > 1 && surf->shadow_h > 1) {
                const uint32_t* sh = (const uint32_t*)surf->shadow;
                SerialLogger::Log(" shc="); SerialLogger::LogHex(sh[(surf->shadow_h/2)*(shadow_stride(*surf)/4u) + surf->shadow_w/2]);
                SerialLogger::Log(" shw="); SerialLogger::LogDec(surf->shadow_w);
                SerialLogger::Log(" shh="); SerialLogger::LogDec(surf->shadow_h);
            }
            SerialLogger::Log(" geo="); SerialLogger::LogDec(surf->geo_x); SerialLogger::Log(","); SerialLogger::LogDec(surf->geo_y);
            SerialLogger::Log(","); SerialLogger::LogDec(surf->geo_w); SerialLogger::Log(","); SerialLogger::LogDec(surf->geo_h);
            SerialLogger::Log("\r\n");
        }
    }
    // send wl_buffer release once the shadow holds the pixels. the client can then reuse its buffer;
    // this firefox runs out of its small buffer pool after the first frame and blocks forever.
    if (surf->shadow_filled)
        send_event(c, buf->id, 0, nullptr, 0);

    // if this surface is a subsurface (firefox's gtk content surface, inset
    // inside the black csd toplevel), composite it ONTO the parent window at
    // its set_position offset instead of giving it its own window behind the
    // parent - that separate-window path is exactly why the content drew but
    // the screen stayed black.
    Object* role = find_subsurface_role(c, surf->id);
    if (role) {
        Object* psurf = find_obj(c, role->subsurface_parent);
        if (psurf && psurf->wm_window) {
            int pwid = (int)(intptr_t)psurf->wm_window;
            Window* pwin = WindowManager::GetWindow(pwid);
            if (pwin) {
                // re-homed: drop the temporary own-window (stray dock entry).
                if (surf->wm_window) {
                    int twid = (int)(intptr_t)surf->wm_window;
                    WindowManager::CloseWindow(twid);
                    winmap_clear(twid);
                    surf->wm_window = nullptr;
                }
                // subsurface offsets are parent-SURFACE coords; the parent's
                // geometry crop shifts them into content coords.
                const bool had_damage = surf->damage.valid;
                blit_surface_region(c, surf, pwin, /*use_damage=*/true,
                                    role->subsurface_x - psurf->geo_x,
                                    role->subsurface_y - psurf->geo_y, client_alpha(c));
                {   // census marker: the first real content commit (gecko's content
                    // subsurface composited onto its toplevel). KWPAINT alone also fires
                    // for the empty csd frame of a window that stays black.
                    static int s_kwcontent = 0;
                    static Client* s_kwc_client = nullptr;
                    if (s_kwc_client != c) { s_kwc_client = c; s_kwcontent = 0; }
                    if (s_kwcontent < 2 && surf->shadow_filled) {
                        s_kwcontent++;
                        SerialLogger::Log("[KWCONTENT] sid="); SerialLogger::LogDec((int)surf->id);
                        SerialLogger::Log(" "); SerialLogger::LogDec(bw);
                        SerialLogger::Log("x"); SerialLogger::LogDec(bh);
                        SerialLogger::Log("\r\n");
                    }
                }
                // kurono.wl.subdamage (default): the toplevel's rule below. the blit
                // above marked just the committed damage and the pass repaints what is
                // under it, so the whole window is marked only when the child moved or
                // changed size (the old place must go too), is new, or sent no damage.
                //
                {
                    const int nx = role->subsurface_x - psurf->geo_x, ny = role->subsurface_y - psurf->geo_y;
                    const bool same = surf->cm_w == surf->shadow_w && surf->cm_h == surf->shadow_h && surf->cm_x == nx && surf->cm_y == ny;
                    const bool precise_sub = g_wl_subdamage && same && surf->shadow_filled &&
                                             Graphics::ScissorEnabled() && !g_wl_scdirect && had_damage;
                    surf->cm_x = nx; surf->cm_y = ny; surf->cm_w = surf->shadow_w; surf->cm_h = surf->shadow_h;
                    if (precise_sub) WindowManager::InvalidateDragBackdrop();
                    else WindowManager::MarkDirty(pwid);
                }
                surf->damage.valid = false;
                return;
            }
        }
        // unreachable: a subsurface/popup commit never bridges a window, the
        // role/popup block below keeps its shadow until the tree has a root.
    }
    // deep trees and popups composite onto the window their root belongs to, never their own window.
    // an unmapped tree keeps its shadows and waits.
    if (role || popup_live(c, surf)) {
        int tox = 0, toy = 0; bool tip = false;
        Object* troot = surface_tree_root(c, surf, tox, toy, tip);
        if (troot && troot != surf && troot->wm_window) {
            WindowManager::MarkDirty((int)(intptr_t)troot->wm_window);
            surf->damage.valid = false;
            return;
        }
        // no window in the tree yet (the parent toplevel has not mapped):
        // keep the shadow and wait for the parent's commit to composite the
        // whole tree. the old fallback gave this child a temporary own-window,
        // which is exactly the stray 'wayland sd N' window when the child
        // never committed again. never create one for a subsurface/popup.
        surf->damage.valid = false;
        return;
    } else if (!surf->wm_window && !has_toplevel_role(c, surf->id)) {
        // a role-less surface (gtk's cursor surface, a drag icon) is never
        // shown as a window.
        surf->damage.valid = false;
        return;
    }

    // ensure the surface owns an on-screen rect.
    bool newly_bridged = (surf->wm_window == nullptr);
    int wid = bridge_surface_window(c, surf, bw, bh);
    if (wid < 0) return;
    Window* win = WindowManager::GetWindow(wid);
    if (!win) { surf->wm_window = nullptr; return; }
    // the client resized itself (a gtk dialog settling on its natural size):
    // follow it. only on a CHANGE of the client's size, so a wm maximize of a
    // client that keeps its size is not undone on the next frame.
    // maximized or full screen: note the size the client draws there, or restore
    // takes that frame for a resize of its own and gives the big size back.
    if (!newly_bridged && win->state != WIN_NORMAL) {
        surf->tl_last_w = surf->geo_w > 0 ? surf->geo_w : bw;
        surf->tl_last_h = surf->geo_h > 0 ? surf->geo_h : bh;
    }
    if (!newly_bridged && win->state == WIN_NORMAL) {
        int cw = surf->geo_w > 0 ? surf->geo_w : bw;
        int ch = surf->geo_h > 0 ? surf->geo_h : bh;
        if (cw != surf->tl_last_w || ch != surf->tl_last_h) {
            surf->tl_last_w = cw; surf->tl_last_h = ch;
            surf->tl_cfg_w = cw; surf->tl_cfg_h = ch;
            int ow, oh;
            toplevel_outer(surf, cw, ch, &ow, &oh);
            // the room of the screen the window is on: the first one's is smaller by bar and dock
            int ax, dy, sw, dh;
            WindowManager::SnapArea(win->x + win->w / 2, win->y + win->h / 2, &ax, &dy, &sw, &dh);
            if (!Outputs::Multi()) sw = WindowManager::GetScreenWidth();
            if (sw > 0 && ow > sw) ow = sw;
            if (dh > 0 && oh > dh) oh = dh;
            // pulled up only if the new size is what pushed it over the bottom
            const bool was_in = win->y + win->h <= dy + dh;
            WindowManager::ResizeWindow(wid, ow, oh);
            if (was_in && dh > 0 && win->y + win->h > dy + dh) {
                int ny = dy + dh - win->h;
                WindowManager::MoveWindow(wid, win->x, ny < dy ? dy : ny);
            }
        }
    }

    // the frame the client drew for the first configure landed (or it ignored the
    // configure): the open snapshot was taken from the old small frame, take it again
    // so the rise shows the final content.
    if (surf->tl_resync && !newly_bridged) {
        surf->tl_resync = false;
        if (win->fx_mode == 1 /* open */) win->fx_cap = true;
        WindowManager::MarkDirty(wid);
    }

    // the parent is mapped now: fold any child that committed early (and got a
    // temporary own-window) back into this window instead of leaving a stray.
    rehome_temp_children(c, surf);

    // first-paint serial marker: until now a paint was only provable by a qmp
    // screenshot (KW:NativeShow comes from the firefox image and fires before
    // any pixels hit the compositor). a big toplevel commit reaching here = a
    // real client window with content on screen, so the reliability harness
    // can classify PAINT vs STALL from serial alone. first few commits only.
    {
        static int s_kwpaint_lines = 0;
        if (bw > 400 && bh > 300 && DiskLog::LaunchPainted())   // every launch, not only the first
            SerialLogger::Log("[fftl] window painted, eager disk log OFF\r\n");
        if (s_kwpaint_lines < 4 && bw > 400 && bh > 300) {
            if (s_kwpaint_lines == 0) {
                // first window painted: the eager disk log (turned on at firefox launch) has
                // done its job, hand back to the 1 s worker.
                SerialLogger::Log("[fftl] first window painted, eager disk log OFF\r\n");
                DiskLog::SetEager(false);
            }
            s_kwpaint_lines++;
            UnixSocket::Credentials kcr;
            uint32_t kpid = (UnixSocket::GetPeerCred(c->sd, &kcr) == 0) ? kcr.pid : 0;
            SerialLogger::Log("[KWPAINT] pid="); SerialLogger::LogDec((int)kpid);
            SerialLogger::Log(" "); SerialLogger::LogDec(bw);
            SerialLogger::Log("x"); SerialLogger::LogDec(bh);
            SerialLogger::Log("\r\n");
        }
    }

    // grant keyboard focus and ACTIVATED when a toplevel is first bridged. firefox only paints web
    // content when its window is focused, and headless has no click. doing it every commit steals
    // focus; tiny helper windows like wl-copy need it too.
    if (newly_bridged && has_toplevel_role(c, surf->id)) {
        set_keyboard_focus(c, surf->id);
    }

    // blit only the damaged region; with no pool mapping yet this is a no-op but the window is still
    // marked dirty. when the mapping arrives the render thunk fills content. the -geo shift crops
    // client-side decorations.
    blit_surface_region(c, surf, win, /*use_damage=*/true,
                        -surf->geo_x, -surf->geo_y, client_alpha(c));
    // re-composite child subsurfaces so the parent's fresh buffer does not cover them. under
    // kurono.gfx.scissor=1 only the committed damage is marked, which avoids turning a hover into a
    // full-screen frame. a commit without damage still marks the whole window.
    bool precise = Graphics::ScissorEnabled() && !g_wl_scdirect && !newly_bridged && surf->damage.valid;
    if (precise) {
        WindowManager::InvalidateDragBackdrop();
    } else {
        blit_child_subsurfaces(c, surf, win);
        WindowManager::MarkDirty(wid);
    }
    surf->damage.valid = false;
}

#include "wl_dmabuf.inc"

// deliver this surface's pending frame callback right after its commit so
// the client may submit its next frame. timestamp = current pit tick in
// ms (Timer::GetRealMs). the callback id is also scrubbed from the
// per-client ring so DispatchPendingFrames doesn't fire it twice.
void deliver_surface_frame(Client* c, Object* surf) {
    // deliver every frame callback this surface requested before commit, in request
    // order, so out-of-order callbacks do not leave gecko's first draw black.
    surf->pending_frame_cb = 0;
    uint32_t now = Timer::GetRealMs();
    g_now_ms = now;
    uint8_t pl[4]; put32(pl, now);
    SpinLockGuard g(g_fcb_lock);
    for (int i = c->frame_cb_tail; i != c->frame_cb_head;
         i = (i + 1) % WL_MAX_FRAME_CB) {
        uint32_t cb = c->frame_cb[i];
        if (cb == 0) continue;
        Object* o = find_obj(c, cb);
        if (!o || o->iface != WL_CALLBACK) { c->frame_cb[i] = 0; continue; }
        if (o->parent_surface_id != surf->id) continue;
        c->frame_cb[i] = 0;
        send_event(c, cb, 0, pl, 4);          // wl_callback::done
        destroy_obj(c, cb);                    // one-shot
    }
}

// input forwarding helpers.
// translate a Kurono Key enum value into a Linux evdev keycode, the codes that wl_keyboard.key
// carries. only keys with a stable evdev number are mapped. everything else returns 0 and is
// dropped. the table mirrors /usr/include/linux/input-event-codes.h.
uint32_t key_to_evdev(int k) {
    switch ((Key)k) {
        case KEY_ESC: return 1;
        case KEY_1: return 2;   case KEY_2: return 3;   case KEY_3: return 4;
        case KEY_4: return 5;   case KEY_5: return 6;   case KEY_6: return 7;
        case KEY_7: return 8;   case KEY_8: return 9;   case KEY_9: return 10;
        case KEY_0: return 11;
        case KEY_MINUS: return 12; case KEY_EQUAL: return 13;
        case KEY_BACKSPACE: return 14; case KEY_TAB: return 15;
        case KEY_Q: return 16;  case KEY_W: return 17;  case KEY_E: return 18;
        case KEY_R: return 19;  case KEY_T: return 20;  case KEY_Y: return 21;
        case KEY_U: return 22;  case KEY_I: return 23;  case KEY_O: return 24;
        case KEY_P: return 25;
        case KEY_LBRACKET: return 26; case KEY_RBRACKET: return 27;
        case KEY_ENTER: return 28; case KEY_LCTRL: return 29;
        case KEY_A: return 30;  case KEY_S: return 31;  case KEY_D: return 32;
        case KEY_F: return 33;  case KEY_G: return 34;  case KEY_H: return 35;
        case KEY_J: return 36;  case KEY_K: return 37;  case KEY_L: return 38;
        case KEY_SEMICOLON: return 39; case KEY_QUOTE: return 40;
        case KEY_GRAVE: return 41; case KEY_LSHIFT: return 42;
        case KEY_BACKSLASH: return 43;
        case KEY_Z: return 44;  case KEY_X: return 45;  case KEY_C: return 46;
        case KEY_V: return 47;  case KEY_B: return 48;  case KEY_N: return 49;
        case KEY_M: return 50;
        case KEY_COMMA: return 51; case KEY_PERIOD: return 52;
        case KEY_SLASH: return 53; case KEY_RSHIFT: return 54;
        case KEY_KP_MULTIPLY: return 55; case KEY_LALT: return 56;
        case KEY_SPACE: return 57; case KEY_CAPSLOCK: return 58;
        case KEY_F1: return 59;  case KEY_F2: return 60;  case KEY_F3: return 61;
        case KEY_F4: return 62;  case KEY_F5: return 63;  case KEY_F6: return 64;
        case KEY_F7: return 65;  case KEY_F8: return 66;  case KEY_F9: return 67;
        case KEY_F10: return 68; case KEY_NUMLOCK: return 69;
        case KEY_SCROLLLOCK: return 70;
        case KEY_KP_7: return 71; case KEY_KP_8: return 72; case KEY_KP_9: return 73;
        case KEY_KP_SUBTRACT: return 74;
        case KEY_KP_4: return 75; case KEY_KP_5: return 76; case KEY_KP_6: return 77;
        case KEY_KP_ADD: return 78;
        case KEY_KP_1: return 79; case KEY_KP_2: return 80; case KEY_KP_3: return 81;
        case KEY_KP_0: return 82; case KEY_KP_DECIMAL: return 83;
        case KEY_F11: return 87; case KEY_F12: return 88;
        case KEY_KP_ENTER: return 96; case KEY_RCTRL: return 97;
        case KEY_KP_DIVIDE: return 98; case KEY_RALT: return 100;
        case KEY_HOME: return 102; case KEY_UP: return 103;
        case KEY_PAGEUP: return 104; case KEY_LEFT: return 105;
        case KEY_RIGHT: return 106; case KEY_END: return 107;
        case KEY_DOWN: return 108; case KEY_PAGEDOWN: return 109;
        case KEY_INSERT: return 110; case KEY_DELETE: return 111;
        case KEY_LSUPER: return 125; case KEY_RSUPER: return 126;
        case KEY_MENU: return 127;
        default: return 0;
    }
}

// find the topmost mapped wl_surface, across all clients, whose on-screen content rect contains
// the global point. returns the owning client and surface. "topmost" follows the wm z order.
// pointer events are routed with this. returns nullptr if the point hits no wayland surface.
Object* surface_at_global(Client** out_client, int gx, int gy) {
    Object* best = nullptr;
    Client* best_c = nullptr;
    int best_z = -0x7FFFFFFF;
    // only the topmost window takes the pointer. a wayland window under a native one would also get
    // the click and keep a selection after the cover closed.
    const int top_id = WindowManager::TopWindowAt(gx, gy);
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        for (int j = 0; j < c->object_high; j++) {
            Object& o = c->objects[j];
            if (!o.in_use || o.iface != WL_SURFACE || !o.wm_window) continue;
            int wid = (int)(intptr_t)o.wm_window;
            if (wid != top_id) continue;
            Window* win = WindowManager::GetWindow(wid);
            if (!win || !win->visible || win->state == WIN_MINIMIZED) continue;
            if (gx <  win->content_x || gx >= win->content_x + win->content_w ||
                gy <  win->content_y || gy >= win->content_y + win->content_h)
                continue;
            if (win->z_order >= best_z) {
                best_z = win->z_order;
                best   = &o;
                best_c = c;
            }
        }
    }
    if (out_client) *out_client = best_c;
    return best;
}

// surface-local coordinates of a global point for a bridged surface. content
// (0,0) shows buffer pixel (geo_x,geo_y) - the csd-margin crop - so the
// geometry offset is added back for the client's event coords.
inline void global_to_surface(Object* surf, int gx, int gy, int& lx, int& ly) {
    lx = gx; ly = gy;
    if (!surf || !surf->wm_window) return;
    int wid = (int)(intptr_t)surf->wm_window;
    Window* win = WindowManager::GetWindow(wid);
    if (!win) return;
    lx = gx - win->content_x + surf->geo_x;
    ly = gy - win->content_y + surf->geo_y;
}

// input targets the deepest surface under the pointer, not just the toplevel. gdk binds one
// surface per window and does not forward events into a subsurface, while firefox draws its page
// in a gtk subsurface inside the toplevel.
Object* input_target_at(Client** out_client, int gx, int gy, int& lx, int& ly) {
    Client* fc = nullptr;
    Object* top = surface_at_global(&fc, gx, gy);
    if (out_client) *out_client = fc;
    if (!top || !fc) {
        lx = gx; ly = gy;
        return top;
    }
    // toplevel-buffer coords of the point.
    int tx, ty;
    global_to_surface(top, gx, gy, tx, ty);
    lx = tx; ly = ty;
    // an open popup (menu) of this window is on top of everything in it: the
    // newest popup whose geometry holds the point takes the event, or a
    // subsurface inside it that accepts input.
    {
        int cpx = tx - top->geo_x, cpy = ty - top->geo_y;   // root content coords
        Object* hit = nullptr; int hox = 0, hoy = 0;
        for (int i = 0; i < fc->object_high; i++) {
            Object& p = fc->objects[i];
            if (!p.in_use || p.iface != WL_SURFACE || !p.popup_obj) continue;
            if (hit && p.popup_seq < hit->popup_seq) continue;
            if (!popup_live(fc, &p)) continue;
            if (!(p.shadow && p.shadow_filled)) continue;   // not drawn, takes no input
            int ox = 0, oy = 0; bool ip = false;
            if (surface_tree_root(fc, &p, ox, oy, ip) != top) continue;
            int rx = cpx - (ox + p.geo_x), ry = cpy - (oy + p.geo_y);
            if (rx < 0 || ry < 0 || rx >= p.popup_w || ry >= p.popup_h) continue;
            hit = &p; hox = ox; hoy = oy;
        }
        if (hit) {
            int bx = cpx - hox, by = cpy - hoy;   // popup buffer coords
            lx = bx; ly = by;
            for (int i = 0; i < fc->object_high; i++) {
                Object& ss = fc->objects[i];
                if (!ss.in_use || ss.iface != WL_SUBSURFACE || ss.subsurface_parent != hit->id) continue;
                Object* child = find_obj(fc, ss.parent_surface_id);
                if (!child || child->input_none) continue;
                int cw = 0, ch = 0;
                if (child->shadow && child->shadow_filled) { cw = child->shadow_w; ch = child->shadow_h; }
                else if (child->width > 0)                 { cw = child->width;    ch = child->height;   }
                int rx = bx - ss.subsurface_x, ry = by - ss.subsurface_y;
                if (cw <= 0 || ch <= 0 || rx < 0 || ry < 0 || rx >= cw || ry >= ch) continue;
                lx = rx; ly = ry;
                return child;
            }
            return hit;
        }
    }
    for (int i = 0; i < WL_MAX_OBJECTS; i++) {
        Object& ss = fc->objects[i];
        if (!ss.in_use || ss.iface != WL_SUBSURFACE) continue;
        if (ss.subsurface_parent != top->id) continue;
        Object* child = find_obj(fc, ss.parent_surface_id);
        if (!child) continue;
        // honor wl_surface.set_input_region: a child with an EMPTY input
        // region is a pure output layer (firefox webrender) - input falls
        // through it to the toplevel, which is the surface gtk actually
        // listens on.
        if (child->input_none) continue;
        int cw = 0, ch = 0;
        if (child->shadow && child->shadow_filled) { cw = child->shadow_w; ch = child->shadow_h; }
        else if (child->width > 0)                 { cw = child->width;    ch = child->height;   }
        if (cw <= 0 || ch <= 0) continue;
        int rx = tx - ss.subsurface_x;
        int ry = ty - ss.subsurface_y;
        if (rx < 0 || ry < 0 || rx >= cw || ry >= ch) continue;
        lx = rx; ly = ry;
        return child;
    }
    return top;
}

// wl_fixed_t is signed 24.8 fixed point: whole pixels << 8.
inline int32_t to_fixed(int v) { return (int32_t)(v << 8); }

// one wheel notch in wl_pointer.axis units: 10, what mutter and weston send. gtk3
// reads value / 10 as one scroll step and firefox makes that 3 lines.
const int WL_AXIS_NOTCH = 10;

// wl_pointer event emitters (server->client opcodes)
// enter=0, leave=1, motion=2, button=3, axis=4, frame=5. each takes the
// already-resolved pointer resource id.
void pointer_enter(Client* c, uint32_t ptr, uint32_t surf, int lx, int ly) {
    uint8_t pl[16];
    put32(pl + 0, c->serial_next++);
    put32(pl + 4, surf);
    put32(pl + 8,  (uint32_t)to_fixed(lx));
    put32(pl + 12, (uint32_t)to_fixed(ly));
    send_event(c, ptr, 0, pl, 16);
}
void pointer_leave(Client* c, uint32_t ptr, uint32_t surf) {
    uint8_t pl[8];
    put32(pl + 0, c->serial_next++);
    put32(pl + 4, surf);
    send_event(c, ptr, 1, pl, 8);
}
void pointer_motion(Client* c, uint32_t ptr, uint32_t time, int lx, int ly) {
    uint8_t pl[12];
    put32(pl + 0, time);
    put32(pl + 4, (uint32_t)to_fixed(lx));
    put32(pl + 8, (uint32_t)to_fixed(ly));
    send_event(c, ptr, 2, pl, 12);
}
void pointer_button(Client* c, uint32_t ptr, uint32_t time,
                    uint32_t button, bool pressed) {
    uint8_t pl[16];
    put32(pl + 0, c->serial_next++);
    put32(pl + 4, time);
    put32(pl + 8, button);
    put32(pl + 12, pressed ? 1u : 0u);     // wl_pointer.button_state
    send_event(c, ptr, 3, pl, 16);
}
void pointer_axis(Client* c, uint32_t ptr, uint32_t time,
                  uint32_t axis, int value) {
    uint8_t pl[12];
    put32(pl + 0, time);
    put32(pl + 4, axis);                   // 0=vertical_scroll,1=horizontal
    put32(pl + 8, (uint32_t)to_fixed(value));
    send_event(c, ptr, 4, pl, 12);
}
// wl_pointer.axis_source (opcode 6, v5+): 0 = wheel. gtk classifies scroll
// deltas by source; a wheel notch should arrive as source+discrete+axis in
// one frame.
void pointer_axis_source(Client* c, uint32_t ptr) {
    Object* po = find_obj(c, ptr);
    if (!po || po->version < 5) return;
    uint8_t pl[4];
    put32(pl + 0, 0);                      // axis_source = wheel
    send_event(c, ptr, 6, pl, 4);
}
// wl_pointer.axis_discrete (opcode 8, v5+): whole wheel notches.
void pointer_axis_discrete(Client* c, uint32_t ptr, uint32_t axis, int clicks) {
    Object* po = find_obj(c, ptr);
    if (!po || po->version < 5) return;
    uint8_t pl[8];
    put32(pl + 0, axis);
    put32(pl + 4, (uint32_t)clicks);
    send_event(c, ptr, 8, pl, 8);
}
// wl_pointer.frame (v5+) groups the preceding events into one logical
// event; harmless to send to older clients via the same opcode only if
// they negotiated v5, so gate on the resource version.
void pointer_frame(Client* c, uint32_t ptr) {
    Object* po = find_obj(c, ptr);
    if (po && po->version >= 5) send_event(c, ptr, 5, nullptr, 0);
}

// firefox binds the seat twice, first through gdk and then gecko's native layer, so it owns
// two pointer and keyboard resources. target resource 0 only: the first bind is gdk, which routes
// input to the dom. broadcasting both interleaved their streams and broke wheel and keys.
inline uint32_t live_ptr(Client* c)  { return c->pointer_id_count  > 0 ? c->pointer_ids[0]  : 0; }
inline uint32_t live_kbd(Client* c)  { return c->keyboard_id_count > 0 ? c->keyboard_ids[0] : 0; }

void ptrs_enter(Client* c, uint32_t surf, int lx, int ly) {
    uint32_t p = live_ptr(c); if (p) pointer_enter(c, p, surf, lx, ly);
}
void ptrs_leave(Client* c, uint32_t surf) {
    uint32_t p = live_ptr(c); if (p) pointer_leave(c, p, surf);
}
void ptrs_motion(Client* c, uint32_t time, int lx, int ly) {
    uint32_t p = live_ptr(c); if (p) pointer_motion(c, p, time, lx, ly);
}
void ptrs_button(Client* c, uint32_t time, uint32_t button, bool pressed) {
    uint32_t p = live_ptr(c); if (p) pointer_button(c, p, time, button, pressed);
}
void ptrs_axis(Client* c, uint32_t time, uint32_t axis, int value) {
    uint32_t p = live_ptr(c);
    if (!p) return;
    pointer_axis_source(c, p);
    pointer_axis_discrete(c, p, axis, value / WL_AXIS_NOTCH);
    pointer_axis(c, p, time, axis, value);
}
void ptrs_frame(Client* c) {
    uint32_t p = live_ptr(c); if (p) pointer_frame(c, p);
}

// wl_keyboard event emitters
// enter=1, leave=2, key=3, modifiers=4.
void keyboard_enter(Client* c, uint32_t kbd, uint32_t surf) {
    uint8_t pl[12];
    put32(pl + 0, c->serial_next++);
    put32(pl + 4, surf);
    put32(pl + 8, 0);                      // empty pressed-keys array
    send_event(c, kbd, 1, pl, 12);
}
void keyboard_leave(Client* c, uint32_t kbd, uint32_t surf) {
    uint8_t pl[8];
    put32(pl + 0, c->serial_next++);
    put32(pl + 4, surf);
    send_event(c, kbd, 2, pl, 8);
}
void keyboard_key(Client* c, uint32_t kbd, uint32_t time,
                  uint32_t key, bool pressed) {
    uint8_t pl[16];
    put32(pl + 0, c->serial_next++);
    put32(pl + 4, time);
    put32(pl + 8, key);                    // linux evdev keycode
    put32(pl + 12, pressed ? 1u : 0u);     // wl_keyboard.key_state
    send_event(c, kbd, 3, pl, 16);
}
static bool g_send_locks = true;
void keyboard_modifiers(Client* c, uint32_t kbd, uint32_t mods) {
    // translate our compact bitmask into xkb mod masks. the standard
    // xkb base layout uses bit0=Shift, bit2=Control, bit3=Mod1(Alt),
    // bit6=Mod4(Logo/meta).
    uint32_t depressed = 0;
    if (mods & WaylandServer::WL_MOD_SHIFT) depressed |= (1u << 0);
    if (mods & WaylandServer::WL_MOD_CTRL)  depressed |= (1u << 2);
    if (mods & WaylandServer::WL_MOD_ALT)   depressed |= (1u << 3);
    if (mods & WaylandServer::WL_MOD_META)  depressed |= (1u << 6);
    uint8_t pl[20];
    put32(pl + 0,  c->serial_next++);
    put32(pl + 4,  depressed);             // mods_depressed
    put32(pl + 8,  0);                     // mods_latched
    // send caps lock in the keyboard modifiers, and send num lock as on too because the keypad types
    // digits elsewhere in kurono. kurono.wl.locks=0 sends neither.
    uint32_t locked = 0;
    if (g_send_locks) locked = (Keyboard::Moment().caps_lock ? (1u << 1) : 0u) | (1u << 4);
    put32(pl + 12, locked);                // mods_locked
    put32(pl + 16, 0);                     // group
    send_event(c, kbd, 4, pl, 20);
}

// broadcast keyboard events to every keyboard resource. unlike pointers, gdk is not resource 0
// because gecko binds first, and simple key and modifier events survive the interleave.
void kbds_enter(Client* c, uint32_t surf) {
    for (int i = 0; i < c->keyboard_id_count; i++)
        keyboard_enter(c, c->keyboard_ids[i], surf);
}
void kbds_leave(Client* c, uint32_t surf) {
    for (int i = 0; i < c->keyboard_id_count; i++)
        keyboard_leave(c, c->keyboard_ids[i], surf);
}

// keep one keyboard focus, a client and a toplevel surface. send leave to the old owner first,
// and never focus a subsurface because gdk ignores enter on surfaces that are not its windows.
void set_keyboard_focus(Client* c, uint32_t sid) {
    for (int i = 0; i < g_ncap; i++) {
        Client* o = (*cl_ref(i));
        if (!o || !o->in_use || o == c || o->keyboard_focus_sid == 0) continue;
        if (find_obj(o, o->keyboard_focus_sid)) kbds_leave(o, o->keyboard_focus_sid);
        o->keyboard_focus_sid = 0;
        // flush only: a failed flush marks it fatal and the dispatch loop drops
        // it. dropping here could free a client whose request is mid-dispatch
        // (a destroy closes its window, the wm refocuses, we land here).
        tx_flush(o);
    }
    if (!c || c->keyboard_focus_sid == sid) return;
    if (c->keyboard_focus_sid != 0 && find_obj(c, c->keyboard_focus_sid))
        kbds_leave(c, c->keyboard_focus_sid);
    c->keyboard_focus_sid = sid;
    if (sid) {
        clip_focus_sync(c);   // the clipboard selection goes out right before the enter
        kbds_enter(c, sid);   // a keyboard bound later gets its enter at bind
        // GDK drops a primary selection event that arrives before its keyboard enter,
        // and never replays it.
        clip_focus_sync_primary(c);
    }
}
void kbds_key(Client* c, uint32_t time, uint32_t key, bool pressed) {
    for (int i = 0; i < c->keyboard_id_count; i++)
        keyboard_key(c, c->keyboard_ids[i], time, key, pressed);
}
void kbds_modifiers(Client* c, uint32_t mods) {
    for (int i = 0; i < c->keyboard_id_count; i++)
        keyboard_modifiers(c, c->keyboard_ids[i], mods);
}

// all bounds checks finish before any side effect. when firefox omits the trailing object id of
// a wl_registry bind, assign the lowest free client id, matching libwayland's allocation.
static uint32_t lowest_free_client_id(Client* c) {
    for (uint32_t id = 2; id < 0x01000000u; id++) {
        if (!find_obj(c, id)) return id;
    }
    return 0;
}

// append a wayland string (u32 length-incl-nul, bytes, nul, pad to 4) at *pp.
static void put_wl_string(uint8_t* buf, int* pp, const char* s) {
    int n = 0; while (s[n]) n++;
    int withnul = n + 1;
    int padded  = (withnul + 3) & ~3;
    put32(buf + *pp, (uint32_t)withnul); *pp += 4;
    for (int i = 0; i < n; i++)      buf[*pp + i] = (uint8_t)s[i];
    for (int i = n; i < padded; i++) buf[*pp + i] = 0;
    *pp += padded;
}

// a global must announce its initial state right after bind or gtk/firefox
// stalls before it ever maps a window: wl_shm advertises pixel formats, wl_seat
// its input capabilities, wl_output its geometry+mode and a closing done.
static void send_initial_global_events(Client* c, uint32_t id, uint16_t iface,
                                       uint16_t version) {
    if (iface == WL_SHM) {
        uint8_t f[4];
        put32(f, 0); send_event(c, id, 0, f, 4);   // wl_shm.format argb8888
        put32(f, 1); send_event(c, id, 0, f, 4);   // wl_shm.format xrgb8888
    } else if (iface == WL_SEAT) {
        uint8_t cap[4]; put32(cap, 3);             // pointer | keyboard
        send_event(c, id, 0, cap, 4);              // wl_seat.capabilities
        if (version >= 2) {
            uint8_t nm[16]; int p = 0; put_wl_string(nm, &p, "seat0");
            send_event(c, id, 1, nm, p);           // wl_seat.name
        }
    } else if (iface == WL_OUTPUT) {
        int sw = Graphics::GetWidth();
        int sh = Graphics::GetHeight();
        if (sw <= 0) sw = 1280;
        if (sh <= 0) sh = 800;
        // multi-monitor: the one wl_output is the primary screen, not the whole
        // virtual desktop, so clients size/maximize to a real screen.
        int ox = 0, oy = 0;
        if (Outputs::Multi()) {
            const Output* po = Outputs::Get(0);
            if (po && po->connected && po->w > 0 && po->h > 0) { sw = po->w; sh = po->h; ox = po->x; oy = po->y; }
        }
        uint8_t g[80]; int p = 0;
        put32(g + p, (uint32_t)ox);   p += 4;      // x
        put32(g + p, (uint32_t)oy);   p += 4;      // y
        put32(g + p, 300); p += 4;                 // physical_width (mm)
        put32(g + p, 200); p += 4;                 // physical_height (mm)
        put32(g + p, 0);   p += 4;                 // subpixel unknown
        put_wl_string(g, &p, "kurono");            // make
        put_wl_string(g, &p, "kurono");            // model
        put32(g + p, 0);   p += 4;                 // transform normal
        send_event(c, id, 0, g, p);                // wl_output.geometry
        uint8_t m[16];
        put32(m, 1);                               // flags: current
        put32(m + 4,  (uint32_t)sw);
        put32(m + 8,  (uint32_t)sh);
        put32(m + 12, 60000);                      // refresh (mHz)
        send_event(c, id, 1, m, 16);               // wl_output.mode
        if (version >= 2) { uint8_t s[4]; put32(s, 1); send_event(c, id, 3, s, 4); } // scale
        send_event(c, id, 2, nullptr, 0);          // wl_output.done
    }
}

// a selection owner writes every supported mime into a pipe when it takes the selection. the
// compositor keeps that snapshot as the system clipboard, shared by native apps, wayland and the
// bridge, and it survives when its owner exits.

constexpr int CLIP_MAX_MIMES    = 8;
constexpr int CLIP_MIME_NAME    = 48;
constexpr int CLIP_MAX_SOURCES  = 64;
constexpr int CLIP_MAX_OFFERS   = 128;
constexpr int CLIP_MAX_PULLS    = 16;
constexpr int CLIP_MAX_WRITES   = 16;
constexpr uint32_t CLIP_PULL_MS = 10000;   // without progress: a guest can be slow to start
constexpr uint32_t CLIP_WRITE_MS = 5000;

struct ClipMimeList {
    int  count;
    char name[CLIP_MAX_MIMES][CLIP_MIME_NAME];
};

struct ClipSourceInfo {
    bool     used;
    int      sd;
    uint32_t id;
    uint16_t iface;
    bool     primary;
    ClipMimeList mimes;
};

struct ClipOfferInfo {
    bool     used;
    int      sd;
    uint32_t id;
    bool     primary;
    uint32_t serial;
    ClipMimeList mimes;
};

struct ClipSelection {
    bool     active;
    bool     system;
    int      sd;
    uint32_t source_id;
    uint16_t source_iface;
    uint32_t serial;
    ClipMimeList mimes;
};

struct ClipPull {
    bool     used;
    int      owner_sd;
    uint32_t source_id;
    uint16_t source_iface;
    bool     primary;
    uint32_t serial;
    char     mime[CLIP_MIME_NAME];
    int      read_sd;
    uint8_t* buf;
    uint32_t len, cap;
    uint32_t deadline;
};

struct ClipWrite {
    bool     used;
    int      sd;
    uint8_t* data;
    uint32_t len, off;
    uint32_t deadline;
};

ClipSourceInfo g_csources[CLIP_MAX_SOURCES];
ClipOfferInfo  g_coffers[CLIP_MAX_OFFERS];
ClipSelection  g_csel, g_psel;
ClipPull       g_pulls[CLIP_MAX_PULLS];
ClipWrite      g_writes[CLIP_MAX_WRITES];
int            g_pulls_left[2] = { 0, 0 };
uint32_t       g_csel_serial = 1;
uint32_t       g_psel_serial = 1;
Spinlock       g_clip_lock;

bool cstr_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

bool clip_is_text_mime(const char* m) {
    return cstr_eq(m, "text/plain") || cstr_eq(m, "text/plain;charset=utf-8") ||
           cstr_eq(m, "UTF8_STRING") || cstr_eq(m, "TEXT") || cstr_eq(m, "STRING");
}

bool clip_supported_mime(const char* m) {
    return clip_is_text_mime(m) || cstr_eq(m, "text/html") || cstr_eq(m, "image/png");
}

void clip_mimes_clear(ClipMimeList& l) { l.count = 0; }

bool clip_mimes_add(ClipMimeList& l, const char* m) {
    if (!m || !m[0]) return false;
    // only the types kurono carries take a place: firefox offers a dozen of its own
    // first, and the 8 places filled up before plain text or png.
    if (!clip_supported_mime(m) && !cstr_eq(m, "x-kde-passwordManagerHint")) return false;
    for (int i = 0; i < l.count; i++) if (cstr_eq(l.name[i], m)) return false;
    if (l.count >= CLIP_MAX_MIMES) return false;
    int n = 0;
    while (m[n] && n < CLIP_MIME_NAME - 1) { l.name[l.count][n] = m[n]; n++; }
    l.name[l.count][n] = 0;
    l.count++;
    return true;
}

ClipSelection& clip_sel(bool primary) { return primary ? g_psel : g_csel; }
uint32_t& clip_serial(bool primary) { return primary ? g_psel_serial : g_csel_serial; }
int clip_sel_index(bool primary) { return primary ? 1 : 0; }

ClipSourceInfo* clip_find_source(int sd, uint32_t id) {
    for (int i = 0; i < CLIP_MAX_SOURCES; i++)
        if (g_csources[i].used && g_csources[i].sd == sd && g_csources[i].id == id)
            return &g_csources[i];
    return nullptr;
}

ClipOfferInfo* clip_find_offer(int sd, uint32_t id) {
    for (int i = 0; i < CLIP_MAX_OFFERS; i++)
        if (g_coffers[i].used && g_coffers[i].sd == sd && g_coffers[i].id == id)
            return &g_coffers[i];
    return nullptr;
}

void clip_remove_source(int sd, uint32_t id) {
    ClipSourceInfo* s = clip_find_source(sd, id);
    if (s) { s->used = false; s->sd = -1; s->id = 0; }
}

void clip_remove_offer(int sd, uint32_t id) {
    ClipOfferInfo* o = clip_find_offer(sd, id);
    if (o) { o->used = false; o->sd = -1; o->id = 0; }
}

void clip_free_pull(ClipPull& p) {
    if (p.read_sd >= 0) UnixSocket::Close(p.read_sd);
    if (p.buf) KernelHeap::Free(p.buf);
    p.buf = nullptr;
    p.len = p.cap = 0;
    p.read_sd = -1;
    p.used = false;
}

void clip_cancel_pulls(bool primary, uint32_t serial) {
    for (int i = 0; i < CLIP_MAX_PULLS; i++) {
        ClipPull& p = g_pulls[i];
        if (!p.used || p.primary != primary) continue;
        if (serial && p.serial != serial) continue;
        clip_free_pull(p);
    }
    g_pulls_left[clip_sel_index(primary)] = 0;
}

void clip_pump_writes();

void clip_finish_pull(ClipPull& p) {
    ClipSelection& sel = clip_sel(p.primary);
    bool current = sel.active && !sel.system && sel.serial == p.serial;
    SerialLogger::Log("[clip] pull done mime="); SerialLogger::Log(p.mime);
    SerialLogger::Log(" len="); SerialLogger::LogDec((int)p.len);
    SerialLogger::Log(" current="); SerialLogger::LogDec(current ? 1 : 0);
    SerialLogger::Log("\r\n");
    if (current && p.len > 0)
        ClipboardManager::AddMimeFor(p.primary, p.mime, p.buf, p.len);
    clip_free_pull(p);
    if (!current) return;
    int idx = clip_sel_index(p.primary);
    if (g_pulls_left[idx] > 0) g_pulls_left[idx]--;
    if (g_pulls_left[idx] == 0)
        ClipboardManager::CommitReplace(p.primary, false);
}

void clip_pump_pulls() {
    uint32_t now = Timer::GetRealMs();
    for (int i = 0; i < CLIP_MAX_PULLS; i++) {
        ClipPull& p = g_pulls[i];
        if (!p.used) continue;
        bool done = false;
        for (int guard = 0; guard < 64 && !done; guard++) {
            uint8_t tmp[4096];
            int n = UnixSocket::Recv(p.read_sd, tmp, (int)sizeof(tmp), 0);
            if (n > 0) {
                p.deadline = now + CLIP_PULL_MS;   // still arriving
                if (p.len + (uint32_t)n > ClipboardManager::MAX_BLOB) { p.len = 0; done = true; break; }
                if (p.len + (uint32_t)n > p.cap) {
                    uint32_t ncap = p.cap ? p.cap : 65536;
                    while (ncap < p.len + (uint32_t)n) ncap *= 2;
                    if (ncap > ClipboardManager::MAX_BLOB) ncap = ClipboardManager::MAX_BLOB;
                    uint8_t* nb = (uint8_t*)KernelHeap::Alloc(ncap);
                    if (!nb) { done = true; break; }
                    for (uint32_t k = 0; k < p.len; k++) nb[k] = p.buf[k];
                    if (p.buf) KernelHeap::Free(p.buf);
                    p.buf = nb;
                    p.cap = ncap;
                }
                for (int k = 0; k < n; k++) p.buf[p.len + k] = tmp[k];
                p.len += (uint32_t)n;
                continue;
            }
            if (n == -11) break;             // EAGAIN: owner still writing
            done = true;                     // EOF (0) or error
        }
        if (!done && now > p.deadline) { p.len = 0; done = true; }
        if (done) clip_finish_pull(p);
    }
}

void clip_queue_write(int dest_sd, uint8_t* data, uint32_t len) {
    if (dest_sd < 0) { if (data) KernelHeap::Free(data); return; }
    if (!data || len == 0) {
        if (data) KernelHeap::Free(data);
        UnixSocket::Close(dest_sd);
        return;
    }
    for (int i = 0; i < CLIP_MAX_WRITES; i++) {
        ClipWrite& w = g_writes[i];
        if (w.used) continue;
        w.used = true;
        w.sd = dest_sd;
        w.data = data;
        w.len = len;
        w.off = 0;
        w.deadline = Timer::GetRealMs() + CLIP_WRITE_MS;
        return;
    }
    KernelHeap::Free(data);
    UnixSocket::Close(dest_sd);
}

void clip_pump_writes() {
    uint32_t now = Timer::GetRealMs();
    for (int i = 0; i < CLIP_MAX_WRITES; i++) {
        ClipWrite& w = g_writes[i];
        if (!w.used) continue;
        bool done = false;
        for (int guard = 0; guard < 64 && !done; guard++) {
            int n = UnixSocket::Send(w.sd, w.data + w.off, (int)(w.len - w.off), 0);
            if (n > 0) {
                w.deadline = now + CLIP_WRITE_MS;
                w.off += (uint32_t)n;
                if (w.off >= w.len) done = true;
                continue;
            }
            if (n == -11) break;             // ring full: next frame
            done = true;                     // EPIPE / closed
        }
        if (!done && now > w.deadline) done = true;
        if (done) {
            UnixSocket::Close(w.sd);
            KernelHeap::Free(w.data);
            w.data = nullptr;
            w.used = false;
        }
    }
}

void clip_mimes_from_system(bool primary, ClipMimeList& out) {
    clip_mimes_clear(out);
    if (primary) {
        if (ClipboardManager::HasPrimaryText()) {
            clip_mimes_add(out, "text/plain;charset=utf-8");
            clip_mimes_add(out, "text/plain");
            clip_mimes_add(out, "UTF8_STRING");
        }
        return;
    }
    if (ClipboardManager::HasText()) {
        clip_mimes_add(out, "text/plain;charset=utf-8");
        clip_mimes_add(out, "text/plain");
        clip_mimes_add(out, "UTF8_STRING");
    }
    uint32_t n = 0;
    if (ClipboardManager::GetData("text/html", &n) && n) clip_mimes_add(out, "text/html");
    if (ClipboardManager::GetData("image/png", &n) && n) clip_mimes_add(out, "image/png");
}

void clip_send_device_selection(Client* c, bool primary, uint32_t offer_id) {
    uint8_t pl[4];
    put32(pl, offer_id);
    if (primary) {
        for (int i = 0; i < c->primary_device_count; i++)
            send_event(c, c->primary_device_ids[i], 1, pl, 4);   // selection
    } else {
        for (int i = 0; i < c->data_device_count; i++)
            send_event(c, c->data_device_ids[i], 5, pl, 4);      // selection
    }
}

// bring a client's clipboard offer up to date, but only while it has keyboard focus. sending
// selection at device creation crashed qt 6 while its platform plugin was loading.
void clip_refresh_client_locked(Client* c, bool primary) {
    ClipSelection& sel = clip_sel(primary);
    // the old offer is stale either way; an unfocused client gets the new one
    // with its next enter.
    uint32_t old = primary ? c->primary_offer_id : c->clip_offer_id;
    if (old) {
        clip_remove_offer(c->sd, old);
        destroy_obj(c, old);
        if (primary) c->primary_offer_id = 0; else c->clip_offer_id = 0;
    }
    if (c->keyboard_focus_sid == 0) return;
    if (!sel.active) {
        clip_send_device_selection(c, primary, 0);
        tx_flush(c);
        return;
    }
    // the selection owner already knows what it copied, so it gets no offer.
    if (!sel.system && sel.sd == c->sd) return;
    int dev_count = primary ? c->primary_device_count : c->data_device_count;
    if (dev_count <= 0) return;
    uint32_t dev = primary ? c->primary_device_ids[0] : c->data_device_ids[0];
    uint32_t oid = 0xFF000000u | (c->clip_server_id_next++ & 0x00FFFFFFu);
    uint16_t iface = primary ? ZWP_PRIMARY_OFFER : WL_DATA_OFFER;
    if (!register_obj(c, oid, iface, primary ? 1 : 3)) return;
    ClipOfferInfo* oi = nullptr;
    for (int i = 0; i < CLIP_MAX_OFFERS; i++) {
        if (!g_coffers[i].used) { oi = &g_coffers[i]; break; }
    }
    if (!oi) { destroy_obj(c, oid); return; }
    oi->used = true;
    oi->sd = c->sd;
    oi->id = oid;
    oi->primary = primary;
    oi->serial = sel.serial;
    oi->mimes = sel.mimes;
    if (primary) c->primary_offer_id = oid; else c->clip_offer_id = oid;

    uint8_t ev[128];
    put32(ev, oid);
    send_event(c, dev, 0, ev, 4);           // data_offer
    for (int i = 0; i < sel.mimes.count; i++) {
        int p = 0;
        put_wl_string(ev, &p, sel.mimes.name[i]);
        send_event(c, oid, 0, ev, (uint16_t)p);   // offer(mime)
    }
    clip_send_device_selection(c, primary, oid);
    tx_flush(c);
}

void clip_broadcast_locked(bool primary) {
    for (int ci = 0; ci < g_ncap; ci++) {
        Client* c = (*cl_ref(ci));
        if (c && c->in_use) clip_refresh_client_locked(c, primary);
    }
}

// c just got the keyboard focus (keyboard_focus_sid is set, no enter sent yet).
// must not be called with g_clip_lock held.
void clip_focus_sync(Client* c) {
    if (c->data_device_count == 0 && c->primary_device_count == 0) return;
    SpinLockGuard g(g_clip_lock);
    clip_refresh_client_locked(c, false);
}

void clip_focus_sync_primary(Client* c) {
    if (c->primary_device_count == 0) return;
    SpinLockGuard g(g_clip_lock);
    clip_refresh_client_locked(c, true);
}

void clip_promote_system_locked(bool primary) {
    ClipSelection& sel = clip_sel(primary);
    clip_cancel_pulls(primary, 0);
    ClipboardManager::CommitReplace(primary, false);
    ClipMimeList mimes;
    clip_mimes_from_system(primary, mimes);
    sel.active = mimes.count > 0;
    sel.system = true;
    sel.sd = 0;
    sel.source_id = 0;
    sel.source_iface = 0;
    sel.serial = ++clip_serial(primary);
    sel.mimes = mimes;
    clip_broadcast_locked(primary);
}

// ask the selection owner for one mime type over a fresh socketpair.
bool clip_start_pull_locked(bool primary, const char* mime) {
    ClipSelection& sel = clip_sel(primary);
    int slot = -1;
    for (int i = 0; i < CLIP_MAX_PULLS; i++) if (!g_pulls[i].used) { slot = i; break; }
    if (slot < 0) return false;
    // the send event must follow everything already owed to the selection owner. with a backlog it
    // cannot go now, so this pull fails cleanly instead. it carries a socket ref that the backlog
    // does not hold.
    Client* oc = client_for_sd(sel.sd);
    if (oc) {
        tx_flush(oc);
        if (oc->fatal || oc->txq_len > 0) return false;
    }
    int ra = -1, wb = -1;
    if (UnixSocket::Pair(UnixSocket::UNIX_SOCK_STREAM, &ra, &wb) < 0) return false;

    uint8_t ev[128];
    put32(ev, sel.source_id);
    uint16_t op = primary ? 0 : 1;              // primary source send / data source send
    put16(ev + 4, op);
    int p = 8;
    put_wl_string(ev, &p, mime);
    put16(ev + 6, (uint16_t)p);

    UnixSocket::ControlMsg cm = {};
    cm.passed_fd_count = 1;
    cm.passed_fds[0] = -1;
    cm.passed_is_socket[0] = true;
    cm.passed_sd[0] = wb;
    UnixSocket::Retain(wb);   // the ref that rides the SCM_RIGHTS message
    int r = UnixSocket::KernelInjectMsg(sel.sd, ev, (uint16_t)p, &cm);
    // the pair's own ref is the kernel's, not the client's: drop it now that
    // the message carries the retained one. on failure nothing was delivered,
    // so drop the in-flight ref as well. leaking it held the socket slot open
    // forever, one per clipboard pull.
    UnixSocket::Close(wb);
    if (r <= 0) {
        UnixSocket::Close(wb);
        UnixSocket::Close(ra);
        return false;
    }
    // the fd went with the first bytes; the rest of a short write waits in the
    // owner's backlog instead of being lost.
    if (oc && r < p) txq_push(oc, ev + r, p - r);
    ClipPull& pull = g_pulls[slot];
    pull.used = true;
    pull.owner_sd = sel.sd;
    pull.source_id = sel.source_id;
    pull.source_iface = sel.source_iface;
    pull.primary = primary;
    pull.serial = sel.serial;
    int mn = 0;
    while (mime[mn] && mn < CLIP_MIME_NAME - 1) { pull.mime[mn] = mime[mn]; mn++; }
    pull.mime[mn] = 0;
    pull.read_sd = ra;
    pull.buf = nullptr;
    pull.len = pull.cap = 0;
    pull.deadline = Timer::GetRealMs() + CLIP_PULL_MS;
    SerialLogger::Log("[clip] pull start src="); SerialLogger::LogDec((int)sel.source_id);
    SerialLogger::Log(" mime="); SerialLogger::Log(mime);
    SerialLogger::Log("\r\n");
    return true;
}

// pick at most one text spelling plus html, png and the secret mark.
int clip_pick_mimes(const ClipMimeList& in, char out[4][CLIP_MIME_NAME]) {
    int n = 0;
    const char* text = nullptr;
    bool html = false, png = false, secret = false;
    for (int i = 0; i < in.count; i++) {
        const char* m = in.name[i];
        if (clip_is_text_mime(m)) {
            if (!text || cstr_eq(m, "text/plain;charset=utf-8")) text = m;
        } else if (cstr_eq(m, "text/html")) html = true;
        else if (cstr_eq(m, "image/png")) png = true;
        else if (cstr_eq(m, "x-kde-passwordManagerHint")) secret = true;
    }
    if (text) {
        int k = 0; while (text[k] && k < CLIP_MIME_NAME - 1) { out[n][k] = text[k]; k++; }
        out[n][k] = 0; n++;
    }
    if (html) { const char* m = "text/html"; int k = 0; while (m[k]) { out[n][k] = m[k]; k++; } out[n][k] = 0; n++; }
    if (png)  { const char* m = "image/png"; int k = 0; while (m[k]) { out[n][k] = m[k]; k++; } out[n][k] = 0; n++; }
    if (secret && n < 4) { const char* m = "x-kde-passwordManagerHint"; int k = 0; while (m[k]) { out[n][k] = m[k]; k++; } out[n][k] = 0; n++; }
    return n;
}

void clip_set_selection_locked(Client* c, bool primary, uint32_t source_id) {
    ClipSelection& sel = clip_sel(primary);
    uint32_t& serial = clip_serial(primary);
    ClipSourceInfo* src = source_id ? clip_find_source(c->sd, source_id) : nullptr;
    if (source_id && (!src || src->primary != primary)) return;

    // the old owner is cancelled; it may still hold a source object.
    if (sel.active && !sel.system && (sel.sd != c->sd || sel.source_id != source_id)) {
        Client* oc = client_for_sd(sel.sd);
        if (oc) {
            uint16_t op = primary ? 1 : 2;       // primary source cancelled / data source cancelled
            send_event(oc, sel.source_id, op, nullptr, 0);
            tx_flush(oc);
        }
    }
    clip_cancel_pulls(primary, 0);
    ClipboardManager::BeginReplace(primary);
    // a program that marks its copy as a secret (password managers): kept out of the history
    if (src)
        for (int i = 0; i < src->mimes.count; i++) {
            const char* m = src->mimes.name[i];
            const char* want = "x-kde-passwordManagerHint";
            int k = 0;
            while (want[k] && m[k] == want[k]) k++;
            if (!want[k] && !m[k]) { ClipboardManager::AddMimeFor(primary, want, "secret", 6); break; }
        }

    serial++;
    sel.serial = serial;
    sel.sd = c->sd;
    sel.source_id = source_id;
    sel.source_iface = src ? src->iface : 0;
    sel.system = false;
    sel.active = source_id != 0;
    clip_mimes_clear(sel.mimes);
    if (src) sel.mimes = src->mimes;

    char picked[4][CLIP_MIME_NAME];
    int np = sel.active ? clip_pick_mimes(sel.mimes, picked) : 0;
    int idx = clip_sel_index(primary);
    g_pulls_left[idx] = np;
    for (int i = 0; i < np; i++) {
        if (!clip_start_pull_locked(primary, picked[i])) g_pulls_left[idx]--;
    }
    SerialLogger::Log("[clip] selection sd="); SerialLogger::LogDec(c->sd);
    SerialLogger::Log(" src="); SerialLogger::LogDec((int)source_id);
    SerialLogger::Log(" mimes="); SerialLogger::LogDec(sel.mimes.count);
    SerialLogger::Log(" primary="); SerialLogger::LogDec(primary ? 1 : 0);
    SerialLogger::Log("\r\n");
    if (g_pulls_left[idx] <= 0) ClipboardManager::CommitReplace(primary, false);
    clip_broadcast_locked(primary);
}

void clip_offer_receive(Client* c, uint32_t offer_id, const uint8_t* args, int args_len, bool primary) {
    char mime[CLIP_MIME_NAME];
    mime[0] = 0;
    if (args_len >= 4) {
        uint32_t sl = get32(args);
        if (sl > 0 && sl <= (uint32_t)args_len - 4 && sl < CLIP_MIME_NAME) {
            uint32_t n = sl - 1;
            for (uint32_t i = 0; i < n; i++) mime[i] = (char)args[4 + i];
            mime[n] = 0;
        }
    }
    UnixSocket::ControlMsg cm = {};
    bool got = UnixSocket::TakePendingControl(c->sd, &cm);

    uint8_t* data = nullptr;
    uint32_t len = 0;
    {
        SpinLockGuard g(g_clip_lock);
        ClipOfferInfo* oi = clip_find_offer(c->sd, offer_id);
        ClipSelection& sel = clip_sel(primary);
        if (oi && oi->primary == primary && sel.active && oi->serial == sel.serial && mime[0])
            ClipboardManager::CopyDataFor(primary, mime, &data, &len);
        SerialLogger::Log("[clip] recv offer="); SerialLogger::LogDec((int)offer_id);
        SerialLogger::Log(" mime="); SerialLogger::Log(mime);
        SerialLogger::Log(" len="); SerialLogger::LogDec((int)len);
        SerialLogger::Log("\r\n");
    }

    if (!got || cm.passed_fd_count <= 0) {
        if (data) KernelHeap::Free(data);
        return;
    }
    if (cm.passed_shm_base[0]) {
        uint8_t* base = (uint8_t*)(uintptr_t)cm.passed_shm_base[0];
        uint32_t cap = (uint32_t)cm.passed_shm_size[0];
        uint32_t n = (data && len < cap) ? len : (data ? cap : 0);
        for (uint32_t i = 0; i < n; i++) base[i] = data[i];
        if (data) KernelHeap::Free(data);
        // the receive took this pass; release it once the bytes are copied.
        if (cm.passed_shm_pin[0])
            LinuxSyscall::ShmUnpinPin(cm.passed_shm_slot[0], cm.passed_shm_pin[0]);
        return;
    }
    if (cm.passed_dmabuf[0]) { KldDri::DmabufUnref(cm.passed_dmabuf[0]); }
    if (cm.passed_is_socket[0]) {
        int dest = cm.passed_sd[0];
        UnixSocket::Retain(dest);   // the sender's in-flight ref is dropped when sendmsg returns
        SpinLockGuard g(g_clip_lock);
        clip_queue_write(dest, data, len);
        return;
    }
    if (data) KernelHeap::Free(data);
}

void clip_client_dropped(int sd) {
    SpinLockGuard g(g_clip_lock);
    for (int i = 0; i < CLIP_MAX_PULLS; i++)
        if (g_pulls[i].used && g_pulls[i].owner_sd == sd) clip_free_pull(g_pulls[i]);
    for (int i = 0; i < CLIP_MAX_SOURCES; i++)
        if (g_csources[i].used && g_csources[i].sd == sd) g_csources[i].used = false;
    for (int i = 0; i < CLIP_MAX_OFFERS; i++)
        if (g_coffers[i].used && g_coffers[i].sd == sd) g_coffers[i].used = false;
    // the copy survives its owner: the eager pull left a snapshot in the
    // system clipboard, so promote it instead of clearing.
    if (g_csel.active && !g_csel.system && g_csel.sd == sd) clip_promote_system_locked(false);
    if (g_psel.active && !g_psel.system && g_psel.sd == sd) clip_promote_system_locked(true);
}

void clip_pump_all() {
    SpinLockGuard g(g_clip_lock);
    clip_pump_pulls();
    clip_pump_writes();
}

void handle_request(Client* c, uint32_t object_id, uint16_t opcode,
                    const uint8_t* args, int args_len) {
    if (c->fatal) return;
    Object* obj = find_obj(c, object_id);
    if (!obj) {
        // no delete_id exists here, and the server can drop an object before the client
        // sees it (cascades, window close), so a late request is a race, not a client bug.
        // a protocol error makes firefox crash on purpose: log and ignore instead.
        static int s_bad_obj_logs = 0;
        if (s_bad_obj_logs < 16) {
            s_bad_obj_logs++;
            SerialLogger::Log("[wl] ignored request on unknown object ");
            SerialLogger::LogDec((int)object_id);
            SerialLogger::Log(" op ");
            SerialLogger::LogDec((int)opcode);
            SerialLogger::Log("\r\n");
        }
        return;
    }
    if (g_wltrace) {   // kurono.wltrace=1: silent ring, dumped later
        wlt_note(0, c->sd, object_id, obj->iface, opcode,
                 args_len >= 4 ? get32(args) : 0, args_len >= 8 ? get32(args + 4) : 0);
    }
    switch (obj->iface) {
        case WL_DISPLAY: {
            if (opcode == 0) {                    // sync(new_id callback)
                if (args_len < 4) { send_display_error(c, object_id, 1, "short sync"); return; }
                uint32_t cb = get32(args);
                if (!register_obj(c, cb, WL_CALLBACK, 1)) {
                    send_display_error(c, object_id, 2, "callback alloc");
                    return;
                }
                uint8_t pl[4]; put32(pl, c->serial_next++);
                send_event(c, cb, 0, pl, 4);      // wl_callback::done
                destroy_obj(c, cb);               // one-shot
            } else if (opcode == 1) {             // get_registry(new_id)
                if (args_len < 4) { send_display_error(c, object_id, 1, "short get_registry"); return; }
                uint32_t reg = get32(args);
                if (!register_obj(c, reg, WL_REGISTRY, 1)) {
                    send_display_error(c, object_id, 2, "registry alloc");
                    return;
                }
                c->app = deco_for_client(c);
                for (int i = 0; g_globals[i].iface; i++) {
                    Global g = g_globals[i];
                    if (g.name == 8 && GpuEnv::Hardware()) g.version = 4;   // the feedback names a device: only with one
                    if (g.name == 12 && !c->app) continue;
                    if (g.name == 7 && c->app) g.version = 5;   // configure_bounds, wm_capabilities
                    send_global(c, reg, g);
                }
            }
            break;
        }
        case WL_REGISTRY: {
            if (opcode == 0) {                    // bind(name, iface, [version], new_id)
                if (args_len < 8) return;
                uint32_t slen  = get32(args + 4);
                if (slen == 0 || slen > 64) return;
                int padded = ((int)slen + 3) & ~3;
                int off = 8 + padded;                 // name(4)+len(4)+string(padded)
                if (off + 4 > args_len) return;       // need at least the version word
                // wire form of the interface-less new_id is interface(string) +
                // version(u32) + id(u32). a spec-compliant client sends the id;
                // firefox's libwayland/proxy omits it, so when only the version is
                // present we assign the lowest free id (matches libwayland's own
                // allocation -> the id firefox then references).
                uint32_t version = get32(args + off);
                uint32_t new_id  = (off + 8 <= args_len) ? get32(args + off + 4)
                                                         : lowest_free_client_id(c);
                char ifname[65];
                int copy_n = (int)slen - 1;
                if (copy_n < 0) copy_n = 0;
                if (copy_n > 64) copy_n = 64;
                for (int i = 0; i < copy_n; i++) ifname[i] = (char)args[8 + i];
                ifname[copy_n] = 0;
                uint16_t iface = iface_id_of(ifname, copy_n);
                if (iface == 0) {
                    send_display_error(c, object_id, 0, "unknown global");
                    return;
                }
                if (version == 0 || version > 32) version = 1;
                if (!register_obj(c, new_id, iface, (uint16_t)version)) return;
                send_initial_global_events(c, new_id, iface, (uint16_t)version);
                if (iface == ZWP_LINUX_DMABUF) dmabuf_bound(c, new_id, version);
                if (iface == KDE_DECORATION_MGR) {
                    c->deco |= 2;
                    uint8_t mode[4]; put32(mode, 2);   // default_mode: we draw the titlebar
                    send_event(c, new_id, 0, mode, 4);
                }
            }
            break;
        }
        case WL_COMPOSITOR: {
            if (opcode == 0) {                    // create_surface(new_id)
                if (args_len < 4) return;
                uint32_t sid = get32(args);
                register_obj(c, sid, WL_SURFACE, obj->version);
            } else if (opcode == 1) {             // create_region(new_id)
                if (args_len < 4) return;
                uint32_t rid = get32(args);
                // real WL_REGION objects now: add/subtract track whether the
                // region is empty, which set_input_region reads. (previously
                // registered as WL_COMPOSITOR, so region contents were lost.)
                register_obj(c, rid, WL_REGION, obj->version);
            }
            break;
        }
        case WL_REGION: {
            // destroy=0, add=1 (x,y,w,h), subtract=2. emptiness drives the
            // input-region rule; the bbox + add/sub counts let set_opaque_region
            // snapshot a single-rect opaque area for the ARGB blend.
            if (opcode == 0) { destroy_obj(c, object_id); break; }
            if (opcode == 1 && args_len >= 16) {
                int32_t rx = (int32_t)get32(args);
                int32_t ry = (int32_t)get32(args + 4);
                int32_t rw = (int32_t)get32(args + 8);
                int32_t rh = (int32_t)get32(args + 12);
                if (rw > 0 && rh > 0) {
                    // w/h are int32 and the sum can wrap: compute the far edge
                    // in 64 bits, then clamp into the bbox field range.
                    int64_t rx1 = (int64_t)rx + rw;
                    int64_t ry1 = (int64_t)ry + rh;
                    if (rx1 > INT32_MAX) rx1 = INT32_MAX;
                    if (rx1 < INT32_MIN) rx1 = INT32_MIN;
                    if (ry1 > INT32_MAX) ry1 = INT32_MAX;
                    if (ry1 < INT32_MIN) ry1 = INT32_MIN;
                    obj->region_has_rect = true;
                    if (obj->reg_adds == 0) {
                        obj->reg_x0 = rx; obj->reg_y0 = ry;
                        obj->reg_x1 = (int32_t)rx1; obj->reg_y1 = (int32_t)ry1;
                    } else {
                        if (rx < obj->reg_x0) obj->reg_x0 = rx;
                        if (ry < obj->reg_y0) obj->reg_y0 = ry;
                        if (rx1 > obj->reg_x1) obj->reg_x1 = (int32_t)rx1;
                        if (ry1 > obj->reg_y1) obj->reg_y1 = (int32_t)ry1;
                    }
                    obj->reg_adds++;
                }
            } else if (opcode == 2 && args_len >= 16) {
                obj->reg_subs++;
            }
            break;
        }
        case WL_SUBCOMPOSITOR: {
            // get_subsurface gives an existing surface the subsurface role under a parent. we do not draw
            // these as separate layers, but the object must exist or later requests hit invalid object and
            // libwayland aborts.
            if (opcode == 1) {
                if (args_len < 12) return;
                uint32_t new_id  = get32(args);
                uint32_t surf_id = get32(args + 4);
                uint32_t parent  = get32(args + 8);
                // both must be live wl_surfaces and different; no self-parent.
                {
                    Object* s0 = find_obj(c, surf_id);
                    Object* p0 = find_obj(c, parent);
                    if (!s0 || !p0 || s0->iface != WL_SURFACE || p0->iface != WL_SURFACE ||
                        surf_id == parent) return;
                }
                if (!register_obj(c, new_id, WL_SUBSURFACE, obj->version)) return;
                Object* so = find_obj(c, new_id);
                if (so) {
                    so->parent_surface_id = surf_id;   // the wl_surface it roles
                    so->subsurface_parent = parent;    // the parent wl_surface
                }
            } else if (opcode == 0) {
                destroy_obj(c, object_id);
            }
            break;
        }
        case WL_SUBSURFACE: {
            // the subsurface object: destroy, or record set_position so the surface composites onto its
            // window at the right offset. other requests are benign no-ops.
            if (opcode == 0) { destroy_obj(c, object_id); break; }
            if (opcode == 1 && args_len >= 8) {
                Object* ss = find_obj(c, object_id);
                if (ss) {
                    ss->subsurface_x = wl_clamp((int32_t)get32(args), -WL_MAX_EDGE, WL_MAX_EDGE);
                    ss->subsurface_y = wl_clamp((int32_t)get32(args + 4), -WL_MAX_EDGE, WL_MAX_EDGE);
                }
            }
            break;
        }
        case ZWP_LINUX_DMABUF: {
            // zwp_linux_dmabuf_v1: destroy (0), create_params(new_id) (1), get_default_feedback(new_id) (2),
            // get_surface_feedback(new_id, surface) (3). see wl_dmabuf.inc.
            if (opcode == 0) { destroy_obj(c, object_id); break; }
            if (opcode == 1 && args_len >= 4) {
                uint32_t pid = get32(args);
                register_obj(c, pid, ZWP_LINUX_BUFFER_PARAMS, obj->version);
            }
            if ((opcode == 2 || opcode == 3) && args_len >= 4) {
                uint32_t fid = get32(args);
                if (register_obj(c, fid, ZWP_LINUX_DMABUF_FEEDBACK, obj->version)) dmabuf_send_feedback(c, fid);
            }
            break;
        }
        case ZWP_LINUX_DMABUF_FEEDBACK:
            if (opcode == 0) destroy_obj(c, object_id);
            break;
        case ZWP_POINTER_GESTURES: {
            // get_swipe(new_id, pointer) 0, get_pinch 1, release 2, get_hold 3
            if (opcode == 2) { destroy_obj(c, object_id); break; }
            if ((opcode == 0 || opcode == 1 || opcode == 3) && args_len >= 8) {
                const uint32_t gid = get32(args), ptr = get32(args + 4);
                const uint16_t kind = opcode == 0 ? ZWP_GESTURE_SWIPE : opcode == 1 ? ZWP_GESTURE_PINCH : ZWP_GESTURE_HOLD;
                if (register_obj(c, gid, kind, obj->version)) {
                    Object* go = find_obj(c, gid);
                    if (go) go->width = (int32_t)ptr;   // which wl_pointer it belongs to
                }
            }
            break;
        }
        case ZWP_GESTURE_SWIPE:
        case ZWP_GESTURE_PINCH:
        case ZWP_GESTURE_HOLD:
            if (opcode == 0) destroy_obj(c, object_id);
            break;
        case ZWP_LINUX_BUFFER_PARAMS: {
            // 0 destroy, 1 add(fd, plane, offset, stride, mod_hi, mod_lo),
            // 2 create(new_id, w, h, format, flags), 3 create_immed(...).
            // the fd arrives as SCM_RIGHTS: the kernel's unix layer resolves a
            // KLD dma-buf fd to its registry id and hands exactly that id here,
            // with the in-flight reference this object then owns.
            if (opcode == 0) { destroy_obj(c, object_id); break; }
            if (opcode == 1) {
                if (args_len < 20) break;
                uint32_t plane  = get32(args);
                uint32_t off    = get32(args + 4);
                uint32_t stride = get32(args + 8);
                uint32_t mhi    = get32(args + 12);
                uint32_t mlo    = get32(args + 16);
                UnixSocket::ControlMsg cm = {};
                bool got = UnixSocket::TakePendingControl(c->sd, &cm);
                uint32_t did = (got && cm.passed_dmabuf[0]) ? cm.passed_dmabuf[0] : 0;
                uint8_t dummy[4] = { 0, 0, 0, 0 };
                // only plane 0, only a linear buffer (modifier 0): what the
                // test client and a dumb buffer produce. anything else fails
                // the params object the protocol's way.
                bool lin = (!mhi && !mlo) || (mhi == 0x00FFFFFFu && mlo == 0xFFFFFFFFu && GpuEnv::ImplicitLayout());
                if (!did || plane != 0 || !lin) {
                    if (did) KldDri::DmabufUnref(did);
                    send_event(c, object_id, 1, dummy, 0);   // failed
                    break;
                }
                if (obj->dmabuf_id) KldDri::DmabufUnref(obj->dmabuf_id);  // a second add replaces
                obj->dmabuf_id  = did;
                obj->buf_offset = off;
                obj->buf_stride = stride;
                break;
            }
            if (opcode == 2 || opcode == 3) {
                if (args_len < 20) break;
                uint32_t bid = get32(args);
                int32_t  w   = (int32_t)get32(args + 4);
                int32_t  h   = (int32_t)get32(args + 8);
                uint32_t fmt = get32(args + 12);
                uint8_t dummy[4] = { 0, 0, 0, 0 };
                // DRM_FORMAT_XRGB8888 ('XR24') and ARGB8888 ('AR24').
                bool ok = obj->dmabuf_id && w > 0 && h > 0 && w <= 16384 && h <= 16384 &&
                          (uint64_t)w * (uint64_t)h <= WL_MAX_BUF_PX &&
                          obj->buf_stride >= (uint32_t)w * 4u &&
                          (fmt == 0x34325258u || fmt == 0x34325241u);
                uint32_t pages = 0, dref = 0;
                if (ok) {
                    pages = KldDri::DmabufPages(obj->dmabuf_id);
                    uint64_t need = (uint64_t)obj->buf_offset +
                                    (uint64_t)obj->buf_stride * (uint64_t)h;
                    if (!pages || need > (uint64_t)pages * 4096ull) ok = false;
                }
                if (ok && KldDri::DmabufRef(obj->dmabuf_id)) {
                    dref = obj->dmabuf_id;          // the buffer's own reference
                    if (!register_obj(c, bid, WL_BUFFER, 1)) {
                        KldDri::DmabufUnref(dref); dref = 0; ok = false;
                    } else {
                        Object* bo = find_obj(c, bid);
                        if (bo) {
                            bo->dmabuf_id     = dref;
                            bo->width         = w;
                            bo->height        = h;
                            bo->buf_offset    = obj->buf_offset;
                            bo->buf_stride    = obj->buf_stride;
                            bo->buf_format    = (fmt == 0x34325258u) ? 1u : 0u;
                            bo->buf_base      = nullptr;
                            bo->buf_base_size = pages * 4096u;
                            g_pp_bufs_live++; g_pp_bufs_made++;
                            g_pp_buf_kb += ((uint64_t)bo->buf_stride * (uint64_t)h) >> 10;
                            if (opcode == 2) {      // create: created(new_id)
                                uint8_t ev[4]; put32(ev, bid);
                                send_event(c, object_id, 0, ev, 4);
                            }
                        }
                    }
                }
                if (!ok) {
                    if (opcode == 2) send_event(c, object_id, 1, dummy, 0);   // failed
                    else send_display_error(c, object_id, 3, "dmabuf create_immed");
                }
                // create_immed consumes the params object (its reference).
                if (opcode == 3) destroy_obj(c, object_id);
                break;
            }
            break;
        }
        case WL_SHM: {
            if (opcode == 0) {                    // create_pool(new_id, fd, size)
                // fd travels in scm_rights ancillary data (0 bytes on the
                // wire) so the on-wire args are: new_id(u32), size(u32).
                if (args_len < 8) return;
                uint32_t pid  = get32(args);
                uint32_t size = get32(args + 4);
                if (!register_obj(c, pid, WL_SHM_POOL, 1)) return;
                Object* po = find_obj(c, pid);
                if (po) po->pool_size = size;     // hint until mapping lands
                // the pool fd arrived as SCM_RIGHTS ancillary; the kernel
                // resolved that memfd to its shm backing. bind it now so blits
                // read the client's real pixels instead of a null pool.
                UnixSocket::ControlMsg cm = {};
                bool gotcm = po && UnixSocket::TakePendingControl(c->sd, &cm);
                if (g_wltrace) {
                    SerialLogger::Log("[wlp] create_pool sd="); SerialLogger::LogDec(c->sd);
                    SerialLogger::Log(" id="); SerialLogger::LogDec((int)pid);
                    SerialLogger::Log(" sz="); SerialLogger::LogDec((int)size);
                    SerialLogger::Log(" cm="); SerialLogger::LogDec(gotcm ? 1 : 0); SerialLogger::Log("\r\n");
                }
                if (gotcm) {
                    for (int i = 0; i < cm.passed_fd_count; i++) {
                        if (!cm.passed_shm_base[i]) continue;
                        po->pool_base = (const uint8_t*)(uintptr_t)cm.passed_shm_base[i];
                        uint64_t msz64 = (uint64_t)cm.passed_shm_size[i];
                        uint32_t msz = msz64 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)msz64;
                        po->pool_size = (size && size <= msz) ? size : msz;
                        po->pool_map_size = msz;   // the real backing
                        po->pin_slot = cm.passed_shm_slot[i];
                        po->pin_pin  = cm.passed_shm_pin[i];
                        break;
                    }
                }
                if (po) {
                    g_pp_pools_live++; g_pp_pools_made++;
                    uint64_t b = po->pool_map_size ? po->pool_map_size : po->pool_size;
                    g_pp_pool_kb += b >> 10;
                }
            }
            break;
        }
        case WL_SHM_POOL: {
            if (opcode == 0) {                    // create_buffer
                // create_buffer(new_id, offset, width, height, stride,
                // format) - no fd here. capture the geometry so commit can
                // locate the pixels inside the parent pool.
                if (args_len < 24) return;
                uint32_t bid    = get32(args);
                uint32_t offset = get32(args + 4);
                int32_t  bw     = (int32_t)get32(args + 8);
                int32_t  bh     = (int32_t)get32(args + 12);
                uint32_t stride = get32(args + 16);
                uint32_t format = get32(args + 20);
                if (bw <= 0 || bh <= 0) return;
                if (bw > 16384 || bh > 16384) return;   // sanity bound
                // a shadow per buffer size is kernel heap: cap the pixel count,
                // reject a negative or short stride, and keep the buffer inside
                // both the declared pool size and its real backing (64-bit math).
                if ((uint64_t)bw * (uint64_t)bh > WL_MAX_BUF_PX) return;
                if ((int32_t)stride < 0) return;
                if (stride != 0 && (uint64_t)stride < (uint64_t)bw * 4u) return;
                {
                    uint64_t st  = stride ? stride : (uint64_t)bw * 4u;
                    uint64_t end = (uint64_t)offset + st * (uint64_t)bh;
                    if (obj->pool_base && (end > obj->pool_map_size || end > obj->pool_size)) return;
                }
                if (!register_obj(c, bid, WL_BUFFER, 1)) return;
                Object* bo = find_obj(c, bid);
                if (bo) {
                    bo->buf_pool_id = object_id;  // this pool owns the buffer
                    bo->buf_offset  = offset;
                    bo->width       = bw;
                    bo->height      = bh;
                    bo->buf_stride  = stride ? stride : (uint32_t)bw * 4u;
                    bo->buf_format  = format;
                    // keep the pool mapping alive with the buffer: mesa destroys
                    // the wl_shm_pool immediately after create_buffer.
                    bo->buf_base      = obj->pool_base;
                    bo->buf_base_size = obj->pool_map_size;
                    bo->pin_slot      = obj->pin_slot;   // the pool's pass
                    bo->pin_pin       = obj->pin_pin;
                    g_pp_bufs_live++; g_pp_bufs_made++;
                    g_pp_buf_kb += ((uint64_t)bo->buf_stride * (uint64_t)bh) >> 10;
                    if (g_wltrace) {
                        SerialLogger::Log("[wlb] buf="); SerialLogger::LogDec((int)bid);
                        SerialLogger::Log(" "); SerialLogger::LogDec(bw); SerialLogger::Log("x"); SerialLogger::LogDec(bh);
                        SerialLogger::Log(" st="); SerialLogger::LogDec((int)bo->buf_stride);
                        SerialLogger::Log(" fmt="); SerialLogger::LogDec((int)format);
                        SerialLogger::Log(" base="); SerialLogger::LogHex64((uint64_t)(uintptr_t)bo->buf_base);
                        SerialLogger::Log(" psz="); SerialLogger::LogDec((int)bo->buf_base_size); SerialLogger::Log("\r\n");
                    }
                }
            } else if (opcode == 1) {             // destroy
                {
                    uint64_t b = obj->pool_map_size ? obj->pool_map_size : obj->pool_size;
                    if (g_pp_pools_live) g_pp_pools_live--;
                    g_pp_pool_kb = (g_pp_pool_kb > (b >> 10)) ? g_pp_pool_kb - (b >> 10) : 0;
                }
                {
                    uint32_t pslot = obj->pin_slot, ppin = obj->pin_pin;
                    destroy_obj(c, object_id);
                    pool_unpin_token(pslot, ppin);
                }
            } else if (opcode == 2) {             // resize
                // resize(size): grow the pool hint.
                // never past the mapped backing: pool_base was bound at create
                // and does not grow, and every bounds check reads pool_size.
                if (args_len >= 4) {
                    uint32_t nsize = get32(args);
                    if (obj->pool_base && nsize > obj->pool_map_size) nsize = obj->pool_map_size;
                    if (nsize > obj->pool_size) obj->pool_size = nsize;
                }
            }
            break;
        }
        case WL_BUFFER: {
            if (opcode == 0) {                    // destroy
                {
                    uint64_t b = (uint64_t)obj->buf_stride * (uint64_t)(obj->height > 0 ? obj->height : 0);
                    if (g_pp_bufs_live) g_pp_bufs_live--;
                    g_pp_buf_kb = (g_pp_buf_kb > (b >> 10)) ? g_pp_buf_kb - (b >> 10) : 0;
                }
                uint32_t bslot = obj->pin_slot, bpin = obj->pin_pin;
                // no surface may keep naming a dead buffer: libwayland reuses the
                // id for the next new object.
                for (int i = 0; i < c->object_high; i++) {
                    Object& so = c->objects[i];
                    if (so.in_use && so.iface == WL_SURFACE && so.pending_buffer_id == object_id) {
                        so.pending_buffer_id = 0;
                        so.attach_pending = false;
                    }
                }
                destroy_obj(c, object_id);
                pool_unpin_token(bslot, bpin);
            }
            break;
        }
        case WL_DATA_DEVICE_MGR: {
            if (opcode == 0) {                    // create_data_source(new_id)
                if (args_len < 4) return;
                uint32_t sid = get32(args);
                if (!register_obj(c, sid, WL_DATA_SOURCE, obj->version)) return;
                ClipSourceInfo* si = nullptr;
                for (int i = 0; i < CLIP_MAX_SOURCES; i++)
                    if (!g_csources[i].used) { si = &g_csources[i]; break; }
                if (!si) { destroy_obj(c, sid); return; }
                si->used = true; si->sd = c->sd; si->id = sid;
                si->iface = WL_DATA_SOURCE; si->primary = false;
                clip_mimes_clear(si->mimes);
            } else if (opcode == 1) {             // get_data_device(new_id, seat)
                if (args_len < 8) return;
                uint32_t did = get32(args);
                if (!register_obj(c, did, WL_DATA_DEVICE, obj->version)) return;
                if (c->data_device_count < Client::WL_MAX_DATA_DEV)
                    c->data_device_ids[c->data_device_count++] = did;
                SpinLockGuard g(g_clip_lock);
                clip_refresh_client_locked(c, false);   // only sent if it is focused already
            }
            break;
        }
        case WL_DATA_DEVICE: {
            if (opcode == 0) {                    // start_drag: no dnd in this compositor
                break;
            } else if (opcode == 1) {             // set_selection(source, serial)
                if (args_len < 8) return;
                uint32_t sid = get32(args);
                SerialLogger::Log("[clip] set_selection src="); SerialLogger::LogDec((int)sid);
                SerialLogger::Log(" sd="); SerialLogger::LogDec(c->sd); SerialLogger::Log("\r\n");
                SpinLockGuard g(g_clip_lock);
                clip_set_selection_locked(c, false, sid);
            } else if (opcode == 2) {             // release
                int w = 0;
                for (int i = 0; i < c->data_device_count; i++)
                    if (c->data_device_ids[i] != object_id) c->data_device_ids[w++] = c->data_device_ids[i];
                c->data_device_count = w;
                destroy_obj(c, object_id);
            }
            break;
        }
        case WL_DATA_SOURCE: {
            if (opcode == 0 && args_len >= 4) {   // offer(mime)
                uint32_t sl = get32(args);
                if (sl == 0 || sl > (uint32_t)args_len - 4) return;
                char mime[CLIP_MIME_NAME];
                uint32_t n = sl - 1;
                if (n >= CLIP_MIME_NAME) n = CLIP_MIME_NAME - 1;
                for (uint32_t i = 0; i < n; i++) mime[i] = (char)args[4 + i];
                mime[n] = 0;
                SpinLockGuard g(g_clip_lock);
                ClipSourceInfo* si = clip_find_source(c->sd, object_id);
                if (si) clip_mimes_add(si->mimes, mime);
            } else if (opcode == 1) {             // destroy
                SpinLockGuard g(g_clip_lock);
                ClipSelection& sel = g_csel;
                if (sel.active && !sel.system && sel.sd == c->sd && sel.source_id == object_id)
                    clip_set_selection_locked(c, false, 0);
                clip_remove_source(c->sd, object_id);
                destroy_obj(c, object_id);
            } else if (opcode == 2 && args_len >= 4) {   // set_actions
                // drag actions only; no-op for selections.
            }
            break;
        }
        case WL_DATA_OFFER: {
            if (opcode == 1) {                    // receive(mime, fd)
                clip_offer_receive(c, object_id, args, args_len, false);
            } else if (opcode == 2) {             // destroy
                SpinLockGuard g(g_clip_lock);
                clip_remove_offer(c->sd, object_id);
                if (c->clip_offer_id == object_id) c->clip_offer_id = 0;
                destroy_obj(c, object_id);
            }
            // accept=0, finish=3, set_actions=4: dnd only.
            break;
        }
        case ZXDG_DECORATION_MGR: {
            if (!g_wl_deco) break;   // default: the same as a global that is not implemented.
            // xdg-decoration v1: kurono's wm draws the titlebar and border for
            // every bridged toplevel, so tell clients the decorations are
            // server-side. without the configure event libdecor waits for a
            // mode that never arrives.
            c->deco |= 1;
            if (opcode == 0) {                    // destroy
                destroy_obj(c, object_id);
            } else if (opcode == 1) {             // get_toplevel_decoration(new_id, toplevel)
                if (args_len < 8) return;
                uint32_t did = get32(args);
                uint32_t tid = get32(args + 4);
                if (!register_obj(c, did, ZXDG_TOPLEVEL_DECORATION, 1)) return;
                Object* d = find_obj(c, did);
                if (d) d->parent_surface_id = tid;
                uint8_t mode[4]; put32(mode, 2);  // server_side is 2, client_side 1
                send_event(c, did, 0, mode, 4);
            }
            break;
        }
        case ZXDG_TOPLEVEL_DECORATION: {
            // destroy=0, set_mode=1, unset_mode=2. a client that wants to draw its
            // own titlebar gets that, everything else is ours.
            Object* tl = find_obj(c, obj->parent_surface_id);
            Object* ts = (tl && tl->iface == XDG_TOPLEVEL) ? find_obj(c, tl->parent_surface_id) : nullptr;
            if (opcode == 0) { destroy_obj(c, object_id); break; }
            if (opcode == 1 || opcode == 2) {
                const bool own = opcode == 1 && args_len >= 4 && get32(args) == 1;
                toplevel_set_csd(ts, own);
                uint8_t mode[4]; put32(mode, own ? 1 : 2);
                send_event(c, object_id, 0, mode, 4);
            }
            break;
        }
        case KDE_DECORATION_MGR: {
            if (opcode == 0 && args_len >= 8) {   // create(new_id, surface)
                uint32_t did = get32(args);
                if (!register_obj(c, did, KDE_DECORATION, 1)) return;
                Object* d = find_obj(c, did);
                if (d) d->parent_surface_id = get32(args + 4);
                uint8_t mode[4]; put32(mode, 2);   // server
                send_event(c, did, 0, mode, 4);
            }
            break;
        }
        case KDE_DECORATION: {
            if (opcode == 0) { destroy_obj(c, object_id); break; }   // release
            if (opcode == 1 && args_len >= 4) {   // request_mode: 0 none, 1 client, 2 server
                const uint32_t m = get32(args);
                toplevel_set_csd(find_obj(c, obj->parent_surface_id), m != 2);
                uint8_t mode[4]; put32(mode, m <= 2 ? m : 2);
                send_event(c, object_id, 0, mode, 4);
            }
            break;
        }
        case ZWP_PRIMARY_MGR: {
            if (opcode == 0) {                    // create_source(new_id)
                if (args_len < 4) return;
                uint32_t sid = get32(args);
                if (!register_obj(c, sid, ZWP_PRIMARY_SOURCE, obj->version)) return;
                ClipSourceInfo* si = nullptr;
                for (int i = 0; i < CLIP_MAX_SOURCES; i++)
                    if (!g_csources[i].used) { si = &g_csources[i]; break; }
                if (!si) { destroy_obj(c, sid); return; }
                si->used = true; si->sd = c->sd; si->id = sid;
                si->iface = ZWP_PRIMARY_SOURCE; si->primary = true;
                clip_mimes_clear(si->mimes);
            } else if (opcode == 1) {             // get_device(new_id, seat)
                if (args_len < 8) return;
                uint32_t did = get32(args);
                if (!register_obj(c, did, ZWP_PRIMARY_DEVICE, obj->version)) return;
                if (c->primary_device_count < Client::WL_MAX_DATA_DEV)
                    c->primary_device_ids[c->primary_device_count++] = did;
                SpinLockGuard g(g_clip_lock);
                clip_refresh_client_locked(c, true);
            } else if (opcode == 2) {             // destroy
                destroy_obj(c, object_id);
            }
            break;
        }
        case ZWP_PRIMARY_DEVICE: {
            if (opcode == 0) {                    // set_selection(source, serial)
                if (args_len < 8) return;
                uint32_t sid = get32(args);
                SpinLockGuard g(g_clip_lock);
                clip_set_selection_locked(c, true, sid);
            } else if (opcode == 1) {             // destroy
                int w = 0;
                for (int i = 0; i < c->primary_device_count; i++)
                    if (c->primary_device_ids[i] != object_id) c->primary_device_ids[w++] = c->primary_device_ids[i];
                c->primary_device_count = w;
                destroy_obj(c, object_id);
            }
            break;
        }
        case ZWP_PRIMARY_SOURCE: {
            if (opcode == 0 && args_len >= 4) {   // offer(mime)
                uint32_t sl = get32(args);
                if (sl == 0 || sl > (uint32_t)args_len - 4) return;
                char mime[CLIP_MIME_NAME];
                uint32_t n = sl - 1;
                if (n >= CLIP_MIME_NAME) n = CLIP_MIME_NAME - 1;
                for (uint32_t i = 0; i < n; i++) mime[i] = (char)args[4 + i];
                mime[n] = 0;
                SpinLockGuard g(g_clip_lock);
                ClipSourceInfo* si = clip_find_source(c->sd, object_id);
                if (si) clip_mimes_add(si->mimes, mime);
            } else if (opcode == 1) {             // destroy
                SpinLockGuard g(g_clip_lock);
                ClipSelection& sel = g_psel;
                if (sel.active && !sel.system && sel.sd == c->sd && sel.source_id == object_id)
                    clip_set_selection_locked(c, true, 0);
                clip_remove_source(c->sd, object_id);
                destroy_obj(c, object_id);
            }
            break;
        }
        case ZWP_PRIMARY_OFFER: {
            if (opcode == 0) {                    // receive(mime, fd)
                clip_offer_receive(c, object_id, args, args_len, true);
            } else if (opcode == 1) {             // destroy
                SpinLockGuard g(g_clip_lock);
                clip_remove_offer(c->sd, object_id);
                if (c->primary_offer_id == object_id) c->primary_offer_id = 0;
                destroy_obj(c, object_id);
            }
            break;
        }
        case XDG_WM_BASE: {
            if (opcode == 0) {                    // destroy
                destroy_obj(c, object_id);
            } else if (opcode == 2) {             // get_xdg_surface(new_id, surface)
                if (args_len < 8) return;
                uint32_t xs   = get32(args);
                uint32_t surf = get32(args + 4);
                Object* so = find_obj(c, surf);
                if (!so || so->iface != WL_SURFACE) return;
                if (!register_obj(c, xs, XDG_SURFACE, obj->version)) return;
                Object* o = find_obj(c, xs);
                if (o) o->parent_surface_id = surf;
            } else if (opcode == 1) {             // create_positioner(new_id)
                if (args_len < 4) return;
                register_obj(c, get32(args), XDG_POSITIONER, obj->version);
            } else if (opcode == 3) {             // pong
                // no-op
            }
            break;
        }
        case XDG_POSITIONER: {
            // placement rules only; read at get_popup / reposition time.
            if (opcode == 0) { destroy_obj(c, object_id); break; }
            if (opcode == 1 && args_len >= 8) {            // set_size(w, h)
                obj->pos_w = wl_clamp((int32_t)get32(args), 1, WL_MAX_EDGE);
                obj->pos_h = wl_clamp((int32_t)get32(args + 4), 1, WL_MAX_EDGE);
            } else if (opcode == 2 && args_len >= 16) {    // set_anchor_rect(x, y, w, h)
                obj->pos_ax = wl_clamp((int32_t)get32(args), -WL_MAX_EDGE, WL_MAX_EDGE);
                obj->pos_ay = wl_clamp((int32_t)get32(args + 4), -WL_MAX_EDGE, WL_MAX_EDGE);
                obj->pos_aw = wl_clamp((int32_t)get32(args + 8), 0, WL_MAX_EDGE);
                obj->pos_ah = wl_clamp((int32_t)get32(args + 12), 0, WL_MAX_EDGE);
            } else if (opcode == 3 && args_len >= 4) {     // set_anchor
                obj->pos_anchor = get32(args);
            } else if (opcode == 4 && args_len >= 4) {     // set_gravity
                obj->pos_gravity = get32(args);
            } else if (opcode == 5 && args_len >= 4) {     // set_constraint_adjustment
                obj->pos_cadj = get32(args);
            } else if (opcode == 6 && args_len >= 8) {     // set_offset(x, y)
                obj->pos_ox = wl_clamp((int32_t)get32(args), -WL_MAX_EDGE, WL_MAX_EDGE);
                obj->pos_oy = wl_clamp((int32_t)get32(args + 4), -WL_MAX_EDGE, WL_MAX_EDGE);
            }
            // 7 set_reactive, 8 set_parent_size, 9 set_parent_configure: no-ops.
            break;
        }
        case XDG_POPUP: {
            Object* psurf = find_obj(c, obj->parent_surface_id);
            if (opcode == 0) {                    // destroy: unmap the popup
                if (psurf && psurf->iface == WL_SURFACE && psurf->popup_obj == object_id) {
                    mark_tree_root_dirty(c, psurf);
                    psurf->popup_obj = 0;
                    psurf->popup_grab = false;
                }
                destroy_obj(c, object_id);
            } else if (opcode == 1) {             // grab(seat, serial)
                if (psurf && psurf->iface == WL_SURFACE) psurf->popup_grab = true;
            } else if (opcode == 2 && args_len >= 8) {   // reposition(positioner, token)
                Object* pos = find_obj(c, get32(args));
                Object* par = psurf ? find_obj(c, psurf->popup_parent_sid) : nullptr;
                if (pos && pos->iface == XDG_POSITIONER && psurf && par && par->iface == WL_SURFACE) {
                    mark_tree_root_dirty(c, psurf);
                    popup_place(c, psurf, pos, par);
                    popup_send_configure(c, obj, psurf, true, get32(args + 4));
                    mark_tree_root_dirty(c, psurf);
                }
            }
            break;
        }
        case XDG_SURFACE: {
            if (opcode == 0) {                    // destroy
                destroy_obj(c, object_id);
            } else if (opcode == 1) {             // get_toplevel(new_id)
                if (args_len < 4) return;
                uint32_t tid = get32(args);
                if (!register_obj(c, tid, XDG_TOPLEVEL, obj->version)) return;
                SerialLogger::Log("[wl] get_toplevel sd="); SerialLogger::LogDec(c->sd);
                SerialLogger::Log("\r\n");
                Object* tl = find_obj(c, tid);
                if (tl) { tl->parent_surface_id = obj->parent_surface_id; tl->popup_xs = object_id; }
                // toplevel configure state: advertise ACTIVATED so firefox treats the window as focused and
                // draws content. headless has no click to focus it. do not advertise MAXIMIZED, because gtk then
                // stops committing a buffer.
                uint8_t cfg[16];
                uint32_t cfgw = 1024, cfgh = 768;
                if (g_wl_fullsize) {
                    int sw0 = Graphics::GetWidth(), sh0 = Graphics::GetHeight();
                    if (sw0 > 0 && sh0 > 0) { cfgw = (uint32_t)sw0; cfgh = (uint32_t)sh0; }
                }
                if (c->app) {
                    // 0x0: the app opens at the size it wants, inside the bounds
                    const int bw = WindowManager::GetScreenWidth() - WindowManager::DecoW();
                    const int bh = WindowManager::GetDesktopH() - WindowManager::DecoH();
                    if (obj->version >= 4 && bw > 0 && bh > 0) {
                        uint8_t bd[8]; put32(bd, (uint32_t)bw); put32(bd + 4, (uint32_t)bh);
                        send_event(c, tid, 2, bd, 8);
                    }
                    if (obj->version >= 5) {   // maximize, fullscreen, minimize; no window menu
                        uint8_t cap[16]; put32(cap, 12); put32(cap + 4, 2); put32(cap + 8, 3); put32(cap + 12, 4);
                        send_event(c, tid, 3, cap, 16);
                    }
                    cfgw = cfgh = 0;
                }
                put32(cfg + 0, cfgw);
                put32(cfg + 4, cfgh);
                put32(cfg + 8, 4);                // states array = 4 bytes (1 entry)
                put32(cfg + 12, 4);               // XDG_TOPLEVEL_STATE_ACTIVATED
                send_event(c, tid, 0, cfg, 16);
                // xdg_surface::configure (opcode 0): serial.
                uint8_t srl[4]; put32(srl, c->serial_next++);
                send_event(c, object_id, 0, srl, 4);
            } else if (opcode == 2) {             // get_popup(new_id, parent xdg_surface, positioner)
                // menus and dropdowns. the popup is composited onto the window of
                // the tree it belongs to (see surface_tree_root), placed by the
                // positioner and constrained to that window.
                if (args_len < 12) return;
                uint32_t pid = get32(args);
                Object* pxs  = find_obj(c, get32(args + 4));
                Object* pos  = find_obj(c, get32(args + 8));
                Object* surf = find_obj(c, obj->parent_surface_id);
                if (!register_obj(c, pid, XDG_POPUP, obj->version)) return;
                Object* po = find_obj(c, pid);
                if (!po || !surf || surf->iface != WL_SURFACE) return;
                po->parent_surface_id = surf->id;
                po->popup_xs = object_id;
                Object* par = (pxs && pxs->iface == XDG_SURFACE) ? find_obj(c, pxs->parent_surface_id) : nullptr;
                if (!par || par->iface != WL_SURFACE || par == surf) {
                    // no parent (allowed by the protocol only with another
                    // role mechanism): tell the client it is dismissed.
                    send_event(c, pid, 1, nullptr, 0);
                    return;
                }
                static uint32_t s_popup_seq = 0;
                surf->popup_obj = pid;
                surf->popup_parent_sid = par->id;
                surf->popup_seq = ++s_popup_seq;
                surf->popup_grab = false;
                if (pos && pos->iface == XDG_POSITIONER) popup_place(c, surf, pos, par);
                else { surf->popup_x = 0; surf->popup_y = 0; surf->popup_w = 1; surf->popup_h = 1; }
                popup_send_configure(c, po, surf, false, 0);
            } else if (opcode == 3) {             // set_window_geometry(x,y,w,h)
                // the visible window rect inside the surface, excluding csd
                // shadow margins - store on the surface so blits crop to it
                // and the bridged window is sized to the VISIBLE rect.
                if (args_len < 16) return;
                Object* gsurf = find_obj(c, obj->parent_surface_id);
                if (gsurf && gsurf->iface == WL_SURFACE) {
                    // clamped: geo_w/h size the wm window and geo_x/y feed
                    // signed blit coordinates.
                    gsurf->geo_x = wl_clamp((int32_t)get32(args), 0, WL_MAX_EDGE);
                    gsurf->geo_y = wl_clamp((int32_t)get32(args + 4), 0, WL_MAX_EDGE);
                    gsurf->geo_w = wl_clamp((int32_t)get32(args + 8), 0, WL_MAX_EDGE);
                    gsurf->geo_h = wl_clamp((int32_t)get32(args + 12), 0, WL_MAX_EDGE);
                }
            } else if (opcode == 4) {             // ack_configure
                // no-op
            }
            break;
        }
        case XDG_TOPLEVEL: {
            if (opcode == 0) {                    // destroy
                destroy_obj(c, object_id);
            } else if (opcode == 1 || opcode == 7) {   // set_parent(parent) / set_max_size(w, h)
                // a dialog (set_parent) or a window that caps its own size is
                // sized by the client: re-configure it 0x0 before it maps, instead
                // of the 1024x768 every toplevel gets (a gtk "save changes?" dialog
                // was handed 1024x768 and never showed).
                Object* ts = find_obj(c, obj->parent_surface_id);
                if (!ts || ts->iface != WL_SURFACE) break;
                bool own_size = false;
                if (opcode == 1 && args_len >= 4) {
                    Object* ptl = find_obj(c, get32(args));
                    Object* psurf = (ptl && ptl->iface == XDG_TOPLEVEL) ? find_obj(c, ptl->parent_surface_id) : nullptr;
                    ts->tl_parent_sid = (psurf && psurf != ts) ? psurf->id : 0;
                    own_size = ts->tl_parent_sid != 0;
                } else if (opcode == 7 && args_len >= 8) {
                    int32_t mw = (int32_t)get32(args), mh = (int32_t)get32(args + 4);
                    own_size = (mw > 0 && mw < 1024) || (mh > 0 && mh < 768);
                }
                if (own_size && !ts->wm_window) {
                    uint8_t cfg[16];
                    put32(cfg + 0, 0); put32(cfg + 4, 0);
                    put32(cfg + 8, 4); put32(cfg + 12, 4);   // states: ACTIVATED
                    send_event(c, object_id, 0, cfg, 16);
                    if (obj->popup_xs && find_obj(c, obj->popup_xs)) {
                        uint8_t srl[4]; put32(srl, c->serial_next++);
                        send_event(c, obj->popup_xs, 0, srl, 4);
                    }
                }
            } else if (opcode == 2 || opcode == 3) {  // set_title / set_app_id
                // wire string arg: uint32 length (includes the nul) then the
                // bytes, padded to 4. route to the toplevel's parent surface,
                // which owns the bridged wm window.
                if (args_len < 4) return;
                uint32_t sl = get32(args);
                if (sl == 0 || sl > (uint32_t)(args_len - 4)) break;
                // kurono.fftrace=1 only: a page title is private, tests read it
                if (opcode == 2 && ::g_fftrace) {
                    char t[96]; uint32_t n = 0;
                    for (; n + 1 < sl && n < sizeof(t) - 1; n++) t[n] = (char)args[4 + n];
                    t[n] = 0;
                    SerialLogger::Log("[wl] title "); SerialLogger::Log(t); SerialLogger::Log("\r\n");
                }
                Object* psurf = find_obj(c, obj->parent_surface_id);
                if (psurf && psurf->iface == WL_SURFACE)
                    apply_toplevel_meta(psurf, (const char*)(args + 4),
                                        (int)sl - 1, opcode == 3);
            } else if (opcode == 5 || opcode == 6) {   // move(seat, serial) / resize(seat, serial, edges)
                Object* ts = find_obj(c, obj->parent_surface_id);
                if (!ts || ts->iface != WL_SURFACE || !ts->wm_window) break;
                WMAction act = WM_DRAG;
                if (opcode == 6) {
                    if (args_len < 12) return;
                    switch (get32(args + 8)) {
                        case 1:  act = WM_RESIZE_T;  break;
                        case 2:  act = WM_RESIZE_B;  break;
                        case 4:  act = WM_RESIZE_L;  break;
                        case 5:  act = WM_RESIZE_TL; break;
                        case 6:  act = WM_RESIZE_BL; break;
                        case 8:  act = WM_RESIZE_R;  break;
                        case 9:  act = WM_RESIZE_TR; break;
                        case 10: act = WM_RESIZE_BR; break;
                        default: act = WM_NONE;      break;
                    }
                }
                const bool took = WindowManager::BeginClientDrag((int)(intptr_t)ts->wm_window, act, Mouse::mx, Mouse::my);
                if (!took) break;
                // the wm has the pointer until the release: the client sees it leave
                g_wl_dragging = true;
                if (c->pointer_focus_sid) {
                    if (find_obj(c, c->pointer_focus_sid)) ptrs_leave(c, c->pointer_focus_sid);
                    c->pointer_focus_sid = 0;
                    ptrs_frame(c);
                }
            } else if (opcode >= 9 && opcode <= 13) {
                // set_maximized, unset_maximized, set_fullscreen, unset_fullscreen, set_minimized
                Object* ts = find_obj(c, obj->parent_surface_id);
                if (!ts || ts->iface != WL_SURFACE) break;
                if (!ts->wm_window) {   // applied when the window is made
                    if (opcode == 9)       ts->tl_want |= 1;
                    else if (opcode == 10) ts->tl_want &= (uint8_t)~1u;
                    else if (opcode == 11) ts->tl_want |= 2;
                    else if (opcode == 12) ts->tl_want &= (uint8_t)~2u;
                    break;
                }
                const int id = (int)(intptr_t)ts->wm_window;
                Window* w = WindowManager::GetWindow(id);
                if (!w) break;
                if (opcode == 13) { WindowManager::Minimize(id); break; }
                if (w->state == WIN_MINIMIZED) break;
                const bool full = w->state == WIN_FULLSCREEN;
                if (opcode == 9 && w->state == WIN_NORMAL)          WindowManager::Maximize(id);
                else if (opcode == 10 && w->state == WIN_MAXIMIZED) WindowManager::Restore(id);
                else if ((opcode == 11 && !full) || (opcode == 12 && full)) WindowManager::ToggleFullscreen(id);
                // every one of these is answered with a configure, also when nothing changed
                if (w->content_w > 0 && w->content_h > 0) {
                    ts->tl_cfg_w = w->content_w; ts->tl_cfg_h = w->content_h;
                    send_toplevel_configure(c, ts, w->content_w, w->content_h);
                }
            }
            break;
        }
        case WL_SURFACE: {
            switch (opcode) {
                case 0: {                          // destroy
                    destroy_obj(c, object_id);
                    break;
                }
                case 1: {                          // attach(buffer, x, y)
                    // record the buffer to apply on the next commit. buffer
                    // id 0 means "detach" (client wants no content). the
                    // x/y is the surface-relative attach offset.
                    if (args_len < 12) return;
                    uint32_t bufid = get32(args);
                    obj->attach_x = (int32_t)get32(args + 4);
                    obj->attach_y = (int32_t)get32(args + 8);
                    obj->pending_buffer_id = bufid;
                    obj->attach_pending = true;
                    break;
                }
                case 2: {                          // damage(x, y, w, h)
                    if (args_len < 16) return;
                    int32_t x = (int32_t)get32(args);
                    int32_t y = (int32_t)get32(args + 4);
                    int32_t w = (int32_t)get32(args + 8);
                    int32_t h = (int32_t)get32(args + 12);
                    accum_damage(obj, x, y, w, h);
                    break;
                }
                case 3: {                          // frame(new_id callback)
                    if (args_len < 4) return;
                    uint32_t cb = get32(args);
                    if (!register_obj(c, cb, WL_CALLBACK, 1)) return;
                    // remember which surface asked: the callback belongs to that
                    // surface's next commit (wayland spec), see deliver_surface_frame.
                    if (Object* cbo = find_obj(c, cb)) cbo->parent_surface_id = object_id;
                    obj->pending_frame_cb = cb;
                    push_frame_cb(c, cb);
                    break;
                }
                case 4: {                          // set_opaque_region(region)
                    // snapshot a single-add region: the blit may skip per-pixel
                    // blending there (firefox/gtk mark the whole toplevel opaque).
                    // a multi-rect or subtractive region just disables the
                    // shortcut; the alpha channel still decides.
                    if (args_len < 4) return;
                    uint32_t rid = get32(args);
                    obj->opq_valid = false;
                    if (rid == 0) break;
                    Object* reg = find_obj(c, rid);
                    if (reg && reg->iface == WL_REGION && reg->reg_adds == 1 &&
                        reg->reg_subs == 0 && reg->reg_x1 > reg->reg_x0 &&
                        reg->reg_y1 > reg->reg_y0) {
                        obj->opq_x = reg->reg_x0; obj->opq_y = reg->reg_y0;
                        obj->opq_w = reg->reg_x1 - reg->reg_x0;
                        obj->opq_h = reg->reg_y1 - reg->reg_y0;
                        obj->opq_valid = true;
                    }
                    break;
                }
                case 5: {                          // set_input_region(region)
                    // region id 0 (null) = whole surface takes input (the
                    // default). an EMPTY region = input passes through this
                    // surface entirely - firefox's webrender output layers
                    // set exactly that, and routing events to them sent every
                    // click/key into a listener-less void.
                    if (args_len < 4) return;
                    uint32_t rid = get32(args);
                    if (rid == 0) { obj->input_none = false; break; }
                    Object* reg = find_obj(c, rid);
                    obj->input_none = (reg && reg->iface == WL_REGION)
                                        ? !reg->region_has_rect : false;
                    break;
                }
                case 6: {                          // commit
                    if (g_wltrace) {
                        uint32_t cnow = Timer::GetRealMs();
                        if (obj->commit_n == 0) obj->commit_first_ms = cnow;
                        obj->commit_last_ms = cnow;
                        obj->commit_n++;
                        if (c->commit_n == 0) c->commit_first_ms = cnow;
                        c->commit_last_ms = cnow;
                        c->commit_n++;
                    }
                    // apply the attached buffer: blit damaged region into
                    // the bridged window's content rect (consumes damage).
                    //
                    if (g_wl_rate) {
                        c->rt_commits++;
                        if (obj->damage.valid) {
                            const uint64_t us = GfxTrace::NowUs();
                            c->rt_changed++;
                            if (!c->rt_new) { c->rt_new = true; c->rt_commit_us = us; }
                            if (c->rt_go_us) { c->rt_turn_us += us - c->rt_go_us; c->rt_turns++; c->rt_go_us = 0; }
                        }
                    }
                    if (!held_commit(c, obj)) commit_surface(c, obj);
                    KernelProcesses::FramePoke();   // the gui loop may be asleep until the next ms
                    // serve the first frame callback of a surface at commit, for the first paint handshake. later
                    // callbacks wait in the queue until the next present, so an idle client is paced.
                    // kurono.wl.commitframe=0 delivers every frame callback at commit instead.
                    if (!g_wl_commitframe || !obj->frame_cb_served) {
                        obj->frame_cb_served = true;
                        deliver_surface_frame(c, obj);
                    }
                    break;
                }
                case 9: {                          // damage_buffer
                    if (args_len < 16) return;
                    int32_t x = (int32_t)get32(args);
                    int32_t y = (int32_t)get32(args + 4);
                    int32_t w = (int32_t)get32(args + 8);
                    int32_t h = (int32_t)get32(args + 12);
                    accum_damage(obj, x, y, w, h);
                    break;
                }
                default: break;
            }
            break;
        }
        case WL_SEAT: {
            if (opcode == 0) {                    // get_pointer(new_id)
                if (args_len < 4) return;
                uint32_t pid = get32(args);
                if (!register_obj(c, pid, WL_POINTER, obj->version)) return;
                // APPEND, never overwrite: firefox binds the seat twice (gdk +
                // gecko native-layer) and the old last-write-wins slot sent
                // every event to gecko's listener-less proxy - gdk never got
                // input at all (the all-input-dead bug).
                if (c->pointer_id_count < Client::WL_MAX_INPUT_RES)
                    c->pointer_ids[c->pointer_id_count++] = pid;
                if (c->pointer_id == 0) c->pointer_id = pid;
                if (g_wl_axislog) {
                    SerialLogger::Log("[wlaxis] get_pointer sd="); SerialLogger::LogDec(c->sd);
                    SerialLogger::Log(" seat="); SerialLogger::LogDec((int)obj->id);
                    SerialLogger::Log(" ptr="); SerialLogger::LogDec((int)pid);
                    SerialLogger::Log(" v="); SerialLogger::LogDec((int)obj->version);
                    SerialLogger::Log(" n="); SerialLogger::LogDec(c->pointer_id_count);
                    SerialLogger::Log("\r\n");
                }
            } else if (opcode == 1) {             // get_keyboard(new_id)
                if (args_len < 4) return;
                uint32_t kid = get32(args);
                if (!register_obj(c, kid, WL_KEYBOARD, obj->version)) return;
                if (c->keyboard_id_count < Client::WL_MAX_INPUT_RES)
                    c->keyboard_ids[c->keyboard_id_count++] = kid;
                if (c->keyboard_id == 0) c->keyboard_id = kid;
                bool kb_enter_after = (c->keyboard_focus_sid != 0);   // focus came first
                // send the xkb keymap as an fd. gdk and firefox mmap it to translate evdev keycodes, and without
                // it typing does nothing. the fd rides as ancillary data, with queued events flushed first so it
                // lines up with this message.
                {
                    uint8_t km[16];
                    uint32_t km_len = 0;
                    const uint8_t* km_base = keymap_backing(&km_len);
                    put32(km + 0, kid);
                    put16(km + 4, 0);                       // wl_keyboard.keymap
                    put16(km + 6, 16);                      // header+8 payload
                    put32(km + 8, 1);                       // format XKB_V1
                    put32(km + 12, km_len);                 // size incl. nul
                    // flushes first; behind a backlog it waits its turn
                    tx_send_keymap(c, km, 16, (uint64_t)(uintptr_t)km_base, km_len);
                }
                // wl_keyboard.repeat_info (opcode 4, v4+): rate, delay. a
                // sane default keeps clients that gate on it happy.
                if (obj->version >= 4) {
                    uint8_t ri[8];
                    put32(ri + 0, 25);            // 25 keys/sec
                    put32(ri + 4, 400);           // 400 ms delay
                    send_event(c, kid, 5, ri, 8); // wl_keyboard.repeat_info=5
                }
                if (kb_enter_after && find_obj(c, c->keyboard_focus_sid))
                    keyboard_enter(c, kid, c->keyboard_focus_sid);
            } else if (opcode == 2) {             // get_touch(new_id)
                if (args_len < 4) return;
                uint32_t tid = get32(args);
                register_obj(c, tid, WL_TOUCH, obj->version);
            } else if (opcode == 3) {             // release
                destroy_obj(c, object_id);
            }
            break;
        }
        case WL_POINTER: {
            if (opcode == 1) {                    // release
                destroy_obj(c, object_id);
            }
            // opcode 0 = set_cursor: ignored (compositor draws cursor).
            break;
        }
        case WL_KEYBOARD: {
            if (opcode == 0) {                    // release
                destroy_obj(c, object_id);
            }
            break;
        }
        case WL_CALLBACK: {
            // Clients don't send requests on callbacks; ignore.
            break;
        }
        default:
            break;
    }
}

void on_data(int sd, const uint8_t* data, int len, void* user) {
    (void)user;
    if (len <= 0) return;
    // a client request mutates the shadow buffers, the object table, the wm window
    // list and the client slots that the gui render reads. this runs from the sender's
    // send() under kls; g_gui_lock serialises it against the render, which holds gui.
    GuiLockGuard _guig;
    g_now_ms = Timer::GetRealMs();   // one clock for every frame-callback path
    Client* c = client_for_sd(sd);
    if (!c) {
        // a request nobody answers is a hang on the other side, so say it.
        SerialLogger::Log("[wldrop] request on a connection with no client, sd="); SerialLogger::LogDec(sd);
        SerialLogger::Log("\r\n");
        return;
    }

    int written = 0;
    while (written < len) {
        int space = (int)sizeof(c->rx_partial) - c->rx_partial_len;
        if (space <= 0) {
            // Buffer wedged with a partial message that can't fit - the
            // peer is sending garbage.  Disconnect.
            drop_client(c, "rx-overflow-partial");
            return;
        }
        int n = len - written;
        if (n > space) n = space;
        for (int i = 0; i < n; i++) {
            c->rx_partial[c->rx_partial_len + i] = data[written + i];
        }
        c->rx_partial_len += n;
        written += n;

        int p = 0;
        while (c->rx_partial_len - p >= 8) {
            uint32_t obj_id = get32(c->rx_partial + p);
            uint16_t op     = get16(c->rx_partial + p + 4);
            uint16_t sz     = get16(c->rx_partial + p + 6);
            if (sz < 8 || (sz & 3) != 0 || sz > 4096) {
                drop_client(c, "bad-header");
                return;
            }
            if (c->rx_partial_len - p < sz) break;
            handle_request(c, obj_id, op,
                           c->rx_partial + p + 8, sz - 8);
            if (c->fatal) {
                tx_flush(c);
                drop_client(c, "fatal-request");
                return;
            }
            p += sz;
        }
        if (p > 0) {
            int rem = c->rx_partial_len - p;
            for (int i = 0; i < rem; i++) {
                c->rx_partial[i] = c->rx_partial[p + i];
            }
            c->rx_partial_len = rem;
        }
    }

    tx_flush(c);
    if (c->fatal) drop_client(c, "fatal-after-flush");
}

void on_connect(int server_sd, int new_client_sd, void* user) {
    (void)server_sd; (void)user;
    // the desktop thread drops dead clients under this lock. without it a connect that came
    // in the middle of a drop took the half-freed record, which the drop then freed: the
    // client was connected and nobody ever answered it (firefox hung at start in about 1
    // of 10 busy boots).
    GuiLockGuard _guig;
    Client* c = alloc_client(new_client_sd);
    if (!c) {
        UnixSocket::Close(new_client_sd);
        return;
    }
    SerialLogger::Log("Wayland: client connected, sd=");
    SerialLogger::LogDec(new_client_sd);
    { UnixSocket::Credentials cr; if (UnixSocket::GetPeerCred(new_client_sd, &cr) == 0) {
        SerialLogger::Log(" pid="); SerialLogger::LogDec((int)cr.pid); } }
    SerialLogger::Log("\r\n");
}

}  // namespace

namespace WaylandServer {
    void SetChildAlpha(bool on) { g_wl_childalpha = on; }
    void SetScissorDirectBlit(bool on) { g_wl_scdirect = on; }
    bool ContentSolid(Window* win) { return content_solid(win); }
    bool SizeReady(Window* win) { return size_ready(win); }
    void SetSubsurfaceDamage(bool on) { g_wl_subdamage = on; }
    void SetCommitDirty(bool on) { g_wl_commitdirty = on; }
    ScenePass::ScenePass() { g_wl_pass++; }        // under the compositor lock, like every commit
    ScenePass::~ScenePass() { g_wl_pass--; }
    void SetScenePass(bool on) { g_wl_scenepass = on; }
    void SetDamageBlit(bool on) { g_wl_damageblit = on; }
    void SetShadowReuse(bool on) { g_wl_shadowreuse = on; }
    void SetShadowStat(bool on) { g_wl_shadowstat = on; }
    void SetDecoration(bool on) { g_wl_deco = on; }
    void SetFullsize(bool on) { g_wl_fullsize = on; }
    void SetAxisLog(bool on) { g_wl_axislog = on; }
    void SetPoolFree(bool on) { g_wl_poolfree = on; }
    void SetCommitFrame(bool on) { g_wl_commitframe = on; }
    void SetDamageParts(bool on) { g_wl_dmgparts = on; }
    void MovePendingDamage(int win_id, int dx, int dy) {
        WlPendDmg* p = wpd_find(win_id);
        if (!p || p->n <= 0 || (dx == 0 && dy == 0)) return;
        if (!Graphics::RemoveFrameDamage(p->r, p->n)) return;
        const int fw = (int)Graphics::GetWidth(), fh = (int)Graphics::GetHeight();
        int k = 0;
        for (int i = 0; i < p->n; i++) {
            int x = p->r[i].x + dx, y = p->r[i].y + dy;
            int w = p->r[i].w, h = p->r[i].h;
            if (x < 0) { w += x; x = 0; }
            if (y < 0) { h += y; y = 0; }
            if (x + w > fw) w = fw - x;
            if (y + h > fh) h = fh - y;
            if (w <= 0 || h <= 0) continue;
            Graphics::MarkDirty(x, y, w, h);
            p->r[k++] = Graphics::Rect{ x, y, w, h };
        }
        p->n = k;
    }
    void PoolCensus(int* pools_live, int* pools_made, uint64_t* pool_kb,
                    int* bufs_live, int* bufs_made, uint64_t* buf_kb,
                    uint64_t* shadow_kb) {
        if (pools_live) *pools_live = (int)g_pp_pools_live;
        if (pools_made) *pools_made = (int)g_pp_pools_made;
        if (pool_kb)    *pool_kb = g_pp_pool_kb;
        if (bufs_live)  *bufs_live = (int)g_pp_bufs_live;
        if (bufs_made)  *bufs_made = (int)g_pp_bufs_made;
        if (buf_kb)     *buf_kb = g_pp_buf_kb;
        if (shadow_kb)  *shadow_kb = g_shadow_bytes >> 10;
    }

void Init() {
    if (g_ncap == 0) cl_grow();   // first chunk up front
    for (int i = 0; i < g_ncap; i++) (*cl_ref(i)) = nullptr;

    g_listen_sd = UnixSocket::Create(UnixSocket::UNIX_SOCK_STREAM);
    if (g_listen_sd < 0) {
        SerialLogger::Log("Wayland: socket alloc failed\r\n");
        return;
    }
    if (UnixSocket::Bind(g_listen_sd,
                         "/system/run/user/1000/wayland-0") < 0) {
        SerialLogger::Log("Wayland: bind failed\r\n");
        return;
    }
    UnixSocket::Listen(g_listen_sd, 16);
    UnixSocket::RegisterServer(g_listen_sd, on_connect, on_data, nullptr);
    ClipboardManager::SetChangeHook([](bool primary) {
        WaylandServer::NotifySystemClipboardChanged(primary);
    });

    KVFS::WriteString("/system/run/user/1000/wayland-0.info",
        "kurono wayland compositor v1\n"
        "globals: wl_compositor v5, wl_shm v1, wl_seat v7, wl_output v3,\n"
        "         xdg_wm_base v3, zwp_linux_dmabuf_v1 v3\n");

    SerialLogger::Log("Wayland: listening on /system/run/user/1000/wayland-0\r\n");
}

int  ListenSd() { return g_listen_sd; }

// called right after the framebuffer flip, where wl_callback done events land closest to vsync,
// clients can pace their next frame. the gui idle branch also calls this to notice dead clients.
void DmabufReady(uint32_t ticket, int64_t result) {
    GuiLockGuard _guig;
    g_now_ms = Timer::GetRealMs();
    for (HeldCommit& h : g_held) {
        if (!h.used || !h.ticket || h.ticket != ticket) continue;
        Client* c = h.c;
        if (!c->in_use || c->generation != h.cgen) { h.used = false; return; }
        held_apply(&h, result);
        if (h.used) held_ask(&h);
        tx_flush(c);
        if (c->fatal) drop_client(c, "fatal-event");
        return;
    }
}
void DmabufLost(int server) { __atomic_fetch_or(&g_dma_lost, 1u << server, __ATOMIC_ACQ_REL); }

void PollClientLiveness() {
    GuiLockGuard _guig;   // kls step "gui": drops a client against the render
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        bool pc = UnixSocket::PeerClosed(c->sd);
        int kr = UnixSocket::KernelInject(c->sd, "", 0);
        bool ki = kr < 0 && kr != UnixSocket::INJECT_RETRY;   // retry = alive, link was moving
        if (pc || ki) {
            // diag: name WHY a live-looking client is dropped - a spurious drop
            // tears the proxy's compositor connection and its next Write is
            // what crashes firefox.
            static int s_lv = 0;
            if (s_lv < 24) {
                s_lv++;
                int peer, conn, swr, srd, inu;
                UnixSocket::SockState(c->sd, &peer, &conn, &swr, &srd, &inu);
                SerialLogger::Log("[wllive] sd="); SerialLogger::LogDec(c->sd);
                SerialLogger::Log(" peerclosed="); SerialLogger::LogDec(pc ? 1 : 0);
                SerialLogger::Log(" injfail="); SerialLogger::LogDec(ki ? 1 : 0);
                SerialLogger::Log(" peer="); SerialLogger::LogDec(peer);
                SerialLogger::Log(" conn="); SerialLogger::LogDec(conn);
                SerialLogger::Log(" shwr="); SerialLogger::LogDec(swr);
                SerialLogger::Log(" shrd="); SerialLogger::LogDec(srd);
                SerialLogger::Log(" inuse="); SerialLogger::LogDec(inu);
                SerialLogger::Log(" refs="); SerialLogger::LogDec(UnixSocket::Refs(c->sd));
                SerialLogger::Log(" objs="); SerialLogger::LogDec(c->object_high);
                SerialLogger::Log(" gen="); SerialLogger::LogDec((int)c->generation);
                SerialLogger::Log("\r\n");
            }
            drop_client(c, "liveness-idle");
            continue;
        }
        // an idle desktop renders no frame: a backlogged client still gets its
        // owed events as it reads.
        if (c->txq_len > 0) {
            tx_flush(c);
            if (c->fatal) drop_client(c, "fatal-backlog");
        }
    }
}

// kurono.wl.earlycb: what the clients committed goes into the frame that starts
// now, so they may draw the next one beside our own drawing.
// tools/uiperf/frame_timing.py has the arithmetic.
static bool s_frames_served = false;
void DispatchFramesEarly() { s_frames_served = false; DispatchPendingFrames(); s_frames_served = true; }
void SetRate(bool on) { g_wl_rate = on; }
// a frame is on the screen: what every client had committed before it is in it
static void rate_frame() {
    static uint32_t s_ms = 0, s_frames = 0;
    const uint32_t now = Timer::GetRealMs();
    const uint64_t us = GfxTrace::NowUs();
    s_frames++;
    const bool line = now - s_ms >= 1000u;
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        if (c->rt_new) { c->rt_new = false; c->rt_shown++; c->rt_wait_us += us - c->rt_commit_us; }
        if (!line) continue;
        if (c->rt_commits) {
            auto kv = [](const char* k, uint64_t v) { SerialLogger::Log(k); SerialLogger::LogDec((int)v); };
            SerialLogger::Log("[wlrate]"); kv(" sd=", (uint64_t)c->sd); kv(" ms=", now - s_ms); kv(" frames=", s_frames);
            kv(" shown=", c->rt_shown); kv(" commits=", c->rt_commits); kv(" changed=", c->rt_changed); kv(" callbacks=", c->rt_go);
            kv(" turn_us=", c->rt_turns ? c->rt_turn_us / c->rt_turns : 0); kv(" toscreen_us=", c->rt_shown ? c->rt_wait_us / c->rt_shown : 0);
            for (int k = 0; k < (int)(sizeof(g_winmap) / sizeof(g_winmap[0])); k++)
                if (g_winmap[k].used && g_winmap[k].sd == c->sd)
                    if (Window* w = WindowManager::GetWindow(g_winmap[k].win_id)) { SerialLogger::Log(" title="); SerialLogger::Log(w->title); break; }
            SerialLogger::Log("\r\n");
        }
        c->rt_commits = c->rt_changed = c->rt_shown = c->rt_go = c->rt_turns = 0; c->rt_wait_us = c->rt_turn_us = 0;
    }
    if (line) { s_ms = now; s_frames = 0; }
}
void FramesDone() { s_frames_served = false; if (g_wl_rate) rate_frame(); }

// it has windows, and not one of them can be seen
static bool client_unseen(Client* c) {
    if (!FrameCost::g_hidden_rest || KCast::SharingActive()) return false;
    bool any = false;
    for (int i = 0; i < (int)(sizeof(g_winmap) / sizeof(g_winmap[0])); i++) {
        if (!g_winmap[i].used || g_winmap[i].sd != c->sd) continue;
        if (!WindowManager::Hidden(g_winmap[i].win_id)) return false;
        any = true;
    }
    return any;
}

void DispatchPendingFrames() {
    if (s_frames_served) return;
    // kls step "gui": this walks the client/object tables (frame-cb ring, sends
    // into the sockets, may drop a client) that on_data writes on any cpu. the
    // render calls it while holding gui, so it is recursive there and a real
    // serializer on the PumpUI/idle paths.
    GuiLockGuard _guig;
    // same clock as the commit-time delivery: Time::GetTicks() is not ms since
    // boot, so callbacks fired here carried a wildly different timestamp.
    g_now_ms = Timer::GetRealMs();
    clip_pump_all();   // drain selection pulls / pending offer writes
    held_tick();
    uint8_t pl[4];
    put32(pl, g_now_ms);                         // monotonic ms timestamp
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        // Liveness probe - KernelInject returns -1 if the sd has been
        // closed beneath us (no on_disconnect callback exists).
        // a zero-length inject succeeds even after the peer closed, so ask the
        // socket layer directly: a dead client must drop its surfaces here.
        bool pc = UnixSocket::PeerClosed(c->sd);
        int kr = UnixSocket::KernelInject(c->sd, "", 0);
        bool ki = kr < 0 && kr != UnixSocket::INJECT_RETRY;   // retry = alive, link was moving
        if (pc || ki) {
            static int s_df = 0;
            if (s_df < 24) {
                s_df++;
                int peer, conn, swr, srd, inu;
                UnixSocket::SockState(c->sd, &peer, &conn, &swr, &srd, &inu);
                SerialLogger::Log("[wllive] disp sd="); SerialLogger::LogDec(c->sd);
                SerialLogger::Log(" peerclosed="); SerialLogger::LogDec(pc ? 1 : 0);
                SerialLogger::Log(" injfail="); SerialLogger::LogDec(ki ? 1 : 0);
                SerialLogger::Log(" peer="); SerialLogger::LogDec(peer);
                SerialLogger::Log(" conn="); SerialLogger::LogDec(conn);
                SerialLogger::Log(" shwr="); SerialLogger::LogDec(swr);
                SerialLogger::Log(" shrd="); SerialLogger::LogDec(srd);
                SerialLogger::Log(" inuse="); SerialLogger::LogDec(inu);
                SerialLogger::Log(" refs="); SerialLogger::LogDec(UnixSocket::Refs(c->sd));
                SerialLogger::Log(" objs="); SerialLogger::LogDec(c->object_high);
                SerialLogger::Log("\r\n");
            }
            // drop_client also closes the server end of the connection and frees the
            // slot: clearing in_use alone left that socket in use forever, one per
            // app run, until the unix table and its 256 service slots ran out.
            drop_client(c, "liveness-dispatch");
            continue;
        }
        // release a frame callback when the surface is presented, which paces clients to the display. a
        // program with no visible window gets a callback once a second, not every refresh, never zero.
        const bool rests = client_unseen(c) && (uint32_t)(g_now_ms - c->frame_go_ms) < 1000u;
        if (!rests) c->frame_go_ms = g_now_ms;
        if (!rests) {
            SpinLockGuard g(g_fcb_lock);
            while (c->frame_cb_tail != c->frame_cb_head) {
                uint32_t cb = c->frame_cb[c->frame_cb_tail];
                c->frame_cb_tail = (c->frame_cb_tail + 1) % WL_MAX_FRAME_CB;
                if (cb == 0) continue;
                Object* o = find_obj(c, cb);
                if (!o || o->iface != WL_CALLBACK) continue;   // its surface is gone: never fires
                send_event(c, cb, 0, pl, 4);
                destroy_obj(c, cb);
                if (g_wl_rate) { c->rt_go++; if (!c->rt_go_us) c->rt_go_us = GfxTrace::NowUs(); }
            }
        }
        // Clear pending_frame_cb refs that pointed into the drained ring.
        for (int j = 0; j < c->object_high; j++) {
            if (c->objects[j].in_use &&
                c->objects[j].iface == WL_SURFACE &&
                c->objects[j].pending_frame_cb != 0 &&
                !find_obj(c, c->objects[j].pending_frame_cb)) {
                c->objects[j].pending_frame_cb = 0;
            }
        }
        tx_flush(c);
        if (c->fatal) drop_client(c, "fatal-event");
    }
}

void NotifySystemClipboardChanged(bool primary) {
    SpinLockGuard g(g_clip_lock);
    SerialLogger::Log("[clip] system changed primary="); SerialLogger::LogDec(primary ? 1 : 0);
    SerialLogger::Log("\r\n");
    ClipSelection& sel = clip_sel(primary);
    if (sel.active && !sel.system) {
        Client* oc = client_for_sd(sel.sd);
        if (oc) {
            uint16_t op = primary ? 1 : 2;
            send_event(oc, sel.source_id, op, nullptr, 0);
            tx_flush(oc);
        }
    }
    clip_cancel_pulls(primary, 0);
    ClipMimeList mimes;
    clip_mimes_from_system(primary, mimes);
    sel.active = mimes.count > 0;
    sel.system = true;
    sel.sd = 0;
    sel.source_id = 0;
    sel.source_iface = 0;
    sel.serial = ++clip_serial(primary);
    sel.mimes = mimes;
    clip_broadcast_locked(primary);
}

bool ClipboardGetForOffer(int sd, uint32_t offer_id, const char* mime,
                          uint8_t** out, uint32_t* out_len) {
    if (out) *out = nullptr;
    if (out_len) *out_len = 0;
    SpinLockGuard g(g_clip_lock);
    ClipOfferInfo* oi = clip_find_offer(sd, offer_id);
    if (!oi || !mime) return false;
    ClipSelection& sel = clip_sel(oi->primary);
    if (!sel.active || oi->serial != sel.serial) return false;
    return ClipboardManager::CopyData(mime, out, out_len);
}

void DamageAll() {
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        for (int j = 0; j < c->object_high; j++) {
            Object& o = c->objects[j];
            if (!o.in_use || o.iface != WL_SURFACE) continue;
            o.damage.x = 0; o.damage.y = 0;
            o.damage.w = (o.width  > 0) ? o.width  : 1024;
            o.damage.h = (o.height > 0) ? o.height : 768;
            o.damage.valid = true;
        }
    }
}

int ClientCount() {
    int n = 0;
    for (int i = 0; i < g_ncap; i++) if ((*cl_ref(i)) && (*cl_ref(i))->in_use) n++;
    return n;
}

int SurfaceCount() {
    int n = 0;
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        for (int j = 0; j < c->object_high; j++) {
            if (c->objects[j].in_use &&
                c->objects[j].iface == WL_SURFACE) n++;
        }
    }
    return n;
}

// shm pool backing registration
void RegisterPoolMemory(int sd, uint32_t pool_id,
                        const uint8_t* base, uint32_t size) {
    GuiLockGuard _guig;   // kls step "gui": writes pool_base/pool_size the render blits
    Client* c = client_for_sd(sd);
    if (!c) return;
    Object* pool = find_obj(c, pool_id);
    if (!pool || pool->iface != WL_SHM_POOL) return;
    pool->pool_base = base;
    pool->pool_size = size;          // authoritative size from the mapping
}

// input forwarding entry points
void ForwardPointerMotion(int gx, int gy) {
    GuiLockGuard _guig;   // kls step "gui": reads/writes the client+object tables the render reads
    if (g_wl_dragging) return;   // the wm moves the window with the pointer
    Client* fc = nullptr;
    int lx, ly;
    // deepest surface under the point (a subsurface when the pointer is over
    // one) - gtk routes input per-surface, so the target must be exact.
    Object* surf = input_target_at(&fc, gx, gy, lx, ly);
    uint32_t time = Timer::GetRealMs();
    g_now_ms = time;

    // first, send leave to any client that previously had pointer focus on
    // a different surface (focus crossed out - including crossing between a
    // toplevel and its own subsurface).
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use || c->pointer_id_count == 0) continue;
        uint32_t prev = c->pointer_focus_sid;
        bool still = (c == fc && surf && surf->id == prev);
        if (prev != 0 && !still) {
            if (find_obj(c, prev))
                ptrs_leave(c, prev);
            c->pointer_focus_sid = 0;
            ptrs_frame(c);
            tx_flush(c);
            if (c->fatal) drop_client(c, "fatal-event");
        }
    }

    if (!surf || !fc || fc->pointer_id_count == 0) return;

    // stationary dedup. this forward runs every gui frame, and a parked pointer would otherwise send
    // 60 identical motion events a second into the client (120 with two proxies). that flood hurts
    // firefox during startup. only emit when the position or the target surface changed.
    static int      s_last_gx = -1, s_last_gy = -1;
    static uint32_t s_last_sid = 0;
    bool moved = (gx != s_last_gx) || (gy != s_last_gy) || (surf->id != s_last_sid);
    s_last_gx = gx; s_last_gy = gy; s_last_sid = surf->id;

    // enter on first crossing into this surface.
    if (fc->pointer_focus_sid != surf->id) {
        fc->pointer_focus_sid = surf->id;
        ptrs_enter(fc, surf->id, lx, ly);
        moved = true;
    }
    if (!moved) return;
    ptrs_motion(fc, time, lx, ly);
    ptrs_frame(fc);
    tx_flush(fc);
    if (fc->fatal) drop_client(fc, "fatal-event");
}

void ForwardPointerButton(int gx, int gy, int evdev_button, bool pressed) {
    GuiLockGuard _guig;   // kls step "gui": client+object tables + wm focus mutations
    if (g_wl_dragging && evdev_button == WL_BTN_LEFT) {   // the release that ends a client's move
        g_wl_dragging = false;
        if (!pressed) return;
    }
    Client* fc = nullptr;
    int lx, ly;
    Object* surf = input_target_at(&fc, gx, gy, lx, ly);
    // a press outside a client with a grabbing popup (another app or the
    // desktop) dismisses its popups, newest first, like any wayland
    // compositor; presses inside the same client are left to the client,
    // which rolls its own menus up.
    if (pressed) {
        for (int ci = 0; ci < g_ncap; ci++) {
            Client* c = (*cl_ref(ci));
            if (!c || !c->in_use || c == fc) continue;
            bool sent = false;
            for (int guard = 0; guard < 16; guard++) {
                Object* top = nullptr;
                for (int i = 0; i < c->object_high; i++) {
                    Object& p = c->objects[i];
                    if (!p.in_use || p.iface != WL_SURFACE || !p.popup_grab) continue;
                    if (!popup_live(c, &p)) { p.popup_grab = false; continue; }
                    if (!top || p.popup_seq > top->popup_seq) top = &p;
                }
                if (!top) break;
                top->popup_grab = false;
                send_event(c, top->popup_obj, 1, nullptr, 0);   // xdg_popup.popup_done
                sent = true;
            }
            if (sent) { tx_flush(c); if (c->fatal) drop_client(c, "fatal-popup"); }
        }
    }
    if (!surf || !fc || fc->pointer_id_count == 0) return;
    uint32_t time = Timer::GetRealMs();
    g_now_ms = time;

    // ensure the client has pointer focus before the button (a press can
    // arrive before any motion event).
    if (fc->pointer_focus_sid != surf->id) {
        if (fc->pointer_focus_sid != 0 && find_obj(fc, fc->pointer_focus_sid))
            ptrs_leave(fc, fc->pointer_focus_sid);
        fc->pointer_focus_sid = surf->id;
        ptrs_enter(fc, surf->id, lx, ly);
    }
    ptrs_button(fc, time, (uint32_t)evdev_button, pressed);
    ptrs_frame(fc);

    // a press also moves keyboard focus to this surface's client, mirroring
    // click-to-focus. emit keyboard leave/enter as focus moves.
    if (pressed) {
        // focus goes to the clicked surface's TOPLEVEL (see set_keyboard_focus);
        // a click in a subsurface, tooltip or popup of the focused window
        // therefore changes nothing - firefox drives its menus from the
        // window's own key events.
        int pox = 0, poy = 0; bool in_popup = false;
        Object* froot = surface_tree_root(fc, surf, pox, poy, in_popup);
        if (froot) set_keyboard_focus(fc, froot->id);
    }
    tx_flush(fc);
    if (fc->fatal) drop_client(fc, "fatal-event");
}

void ForwardPointerAxis(int gx, int gy, int axis, int value) {
    GuiLockGuard _guig;   // kls step "gui": client+object tables
    Client* fc = nullptr;
    int lx, ly;
    // deepest surface under the point: for firefox that is the gtk CONTENT
    // subsurface (the page), not the csd toplevel - gtk routes input strictly
    // per-surface, so an axis on the toplevel never scrolled the page.
    Object* surf = input_target_at(&fc, gx, gy, lx, ly);
    if (g_wl_axislog) {   // kurono.wl.axislog=1: one line per forwarded wheel step
        SerialLogger::Log("[wlaxis] v="); SerialLogger::LogDec(value);
        SerialLogger::Log(" at "); SerialLogger::LogDec(gx); SerialLogger::Log(","); SerialLogger::LogDec(gy);
        if (!surf || !fc) SerialLogger::Log(" no surface");
        else {
            SerialLogger::Log(" sd="); SerialLogger::LogDec(fc->sd);
            SerialLogger::Log(" surf="); SerialLogger::LogDec(surf->id);
            SerialLogger::Log(" win="); SerialLogger::LogDec((int)(intptr_t)surf->wm_window);
            SerialLogger::Log(" l="); SerialLogger::LogDec(lx); SerialLogger::Log(","); SerialLogger::LogDec(ly);
            SerialLogger::Log(" focus="); SerialLogger::LogDec(fc->pointer_focus_sid);
            SerialLogger::Log(" ptrs=");
            for (int i = 0; i < fc->pointer_id_count; i++) {
                Object* po = find_obj(fc, fc->pointer_ids[i]);
                SerialLogger::LogDec(fc->pointer_ids[i]); SerialLogger::Log("/v");
                SerialLogger::LogDec(po ? (int)po->version : -1); SerialLogger::Log(" ");
            }
        }
        SerialLogger::Log("\r\n");
    }
    if (!surf || !fc || fc->pointer_id_count == 0) return;
    uint32_t time = Timer::GetRealMs();
    g_now_ms = time;
    // establish pointer presence on the target surface first (gtk drops axis
    // events for a surface without pointer focus), then the v5 wheel triple:
    // source + discrete + axis in one frame. value is in surface pixels;
    // pointer_axis does the wl_fixed conversion (a double to_fixed once made
    // each notch ~49000px, which gtk discarded). notch = WL_AXIS_NOTCH.
    if (fc->pointer_focus_sid != surf->id) {
        if (fc->pointer_focus_sid != 0 && find_obj(fc, fc->pointer_focus_sid))
            ptrs_leave(fc, fc->pointer_focus_sid);
        fc->pointer_focus_sid = surf->id;
        ptrs_enter(fc, surf->id, lx, ly);
    }
    ptrs_motion(fc, time, lx, ly);
    // the crossing/motion frame is closed BEFORE the axis: gtk3's frame handler
    // (gdk_wayland_seat_flush_frame_event) delivers a pending motion/enter
    // event and then skips the scroll of that frame entirely, so a wheel notch
    // sharing a frame with a motion never became a GdkEventScroll - firefox
    // (native and in the debian guest) got every axis and never scrolled.
    ptrs_frame(fc);
    ptrs_axis(fc, time, (uint32_t)axis, value);
    ptrs_frame(fc);
    tx_flush(fc);
    if (fc->fatal) drop_client(fc, "fatal-event");
}

// kurono wheel steps (positive = wheel up) to wl_pointer.axis (positive =
// content down), WL_AXIS_NOTCH per notch. passing the kurono sign straight
// through scrolled every wayland app the wrong way on a usb mouse: wheel down
// moved a page up, so a page at its top "did not scroll at all".
void ForwardWheelSteps(int gx, int gy, int steps) {
    if (steps == 0) return;
    ForwardPointerAxis(gx, gy, 0, -steps * WL_AXIS_NOTCH);
}

// kinetic scrolling for kurono's own windows: a wayland program does its own after
// axis_stop. the momentum fades and stops when a finger comes down again.
namespace {
struct Momentum { bool on; int v; long long part; uint32_t last_ms; int notches; };   // v in 1/120 notch per second, + up
Momentum g_mom;

int momentum_step(uint32_t now) {
    if (!g_mom.on) return 0;
    uint32_t dt = now - g_mom.last_ms;
    if (dt > 50) dt = 50;
    g_mom.last_ms = now;
    g_mom.part += (long long)g_mom.v * dt;            // 1/120 notch x 1000
    g_mom.v -= (int)((long long)g_mom.v * dt / 325);  // fades with a 325 ms time constant
    const int notches = (int)(g_mom.part / 120000);
    g_mom.part -= (long long)notches * 120000;
    g_mom.notches += notches;
    if ((g_mom.v < 120 && g_mom.v > -120) || Mouse::IsLeftDown()) {
        g_mom.on = false;
        SerialLogger::Log("[tp] kinetic ended, notches "); SerialLogger::LogDec(g_mom.notches); SerialLogger::Log("\r\n");
    }
    return notches;
}
}  // namespace

// a finger's 1/120 notches as wl_fixed axis values: a notch is 10.0 axis units, 64/3 parts
// per 1/120, the rest is kept
static int32_t finger_fixed(int v120, int& third) {
    third += v120 * 64;
    const int32_t fx = third / 3;
    third -= fx * 3;
    return fx;
}

int PumpFinger(int gx, int gy) {
    if (!Mouse::HasFinger() && !g_mom.on) return 0;
    const bool touched = Mouse::TakePadTouch();
    if (touched) g_mom.on = false;
    int h = Mouse::TakeFingerH();
    TouchUI::Pump(gx, gy);   // before the gui lock: workspaces and the overview take their own
    GuiLockGuard _guig;
    bool ended = false;
    int v = Mouse::TakeFinger(&ended);
    int vh = 0, vv = 0;
    if (ended) Mouse::TakePadScrollSpeed(&vh, &vv);
    static int s_part = 0;          // of a notch, for kernel windows
    static int s_third_v = 0, s_third_h = 0;
    static int s_sd = -1; static uint32_t s_sid = 0;   // who got the last step: it gets the stop too
    static bool s_used_v = false, s_used_h = false, s_kernel = false;
    int back = 0;
    uint32_t time = Timer::GetRealMs();
    g_now_ms = time;
    Client* fc = nullptr;
    int lx, ly;
    Object* surf = (v || h) ? input_target_at(&fc, gx, gy, lx, ly) : nullptr;
    if (surf && fc && fc->pointer_id_count) {
        g_mom.on = false;
        s_kernel = false;
        if (fc->pointer_focus_sid != surf->id) {
            if (fc->pointer_focus_sid != 0 && find_obj(fc, fc->pointer_focus_sid))
                ptrs_leave(fc, fc->pointer_focus_sid);
            fc->pointer_focus_sid = surf->id;
            ptrs_enter(fc, surf->id, lx, ly);
            ptrs_frame(fc);
        }
        const int32_t fv = v ? finger_fixed(-v, s_third_v) : 0;   // wl axis + is down
        const int32_t fh = h ? finger_fixed(h, s_third_h) : 0;
        uint32_t p = live_ptr(fc);
        Object* po = p ? find_obj(fc, p) : nullptr;
        if (po && (fv || fh)) {
            uint8_t pl[12];
            if (po->version >= 5) { put32(pl, 1); send_event(fc, p, 6, pl, 4); }   // axis_source = finger
            if (fv) {
                put32(pl + 0, time); put32(pl + 4, 0); put32(pl + 8, (uint32_t)fv);
                send_event(fc, p, 4, pl, 12);
                s_used_v = true;
            }
            if (fh) {
                put32(pl + 0, time); put32(pl + 4, 1); put32(pl + 8, (uint32_t)fh);
                send_event(fc, p, 4, pl, 12);
                s_used_h = true;
            }
            ptrs_frame(fc);
        }
        s_sd = fc->sd; s_sid = surf->id;
        s_part = 0;
        tx_flush(fc);
        if (fc->fatal) drop_client(fc, "fatal-event");
    } else if (v) {
        s_kernel = true;
        s_part += v;
        back = s_part / 120;
        s_part -= back * 120;
    }
    if (ended) {
        Client* c = s_sd >= 0 ? client_for_sd(s_sd) : nullptr;
        if (c && c->in_use && c->pointer_focus_sid == s_sid) {
            uint32_t p = live_ptr(c);
            Object* po = p ? find_obj(c, p) : nullptr;
            if (po && po->version >= 5) {
                uint8_t pl[8];
                put32(pl, 1); send_event(c, p, 6, pl, 4);
                if (s_used_v || !s_used_h) { put32(pl + 0, time); put32(pl + 4, 0); send_event(c, p, 7, pl, 8); }   // axis_stop
                if (s_used_h) { put32(pl + 0, time); put32(pl + 4, 1); send_event(c, p, 7, pl, 8); }
                ptrs_frame(c);
                tx_flush(c);
                if (c->fatal) drop_client(c, "fatal-event");
            }
        }
        // a fast lift in one of kurono's windows runs on
        if (s_kernel && !touched && UIConfig::Int("input.kinetic_scroll", 1) && (vv > 700 || vv < -700)) {
            g_mom.on = true; g_mom.v = -vv; g_mom.part = 0; g_mom.last_ms = time; g_mom.notches = 0;
            SerialLogger::Log("[tp] kinetic start speed "); SerialLogger::LogDec(-vv); SerialLogger::Log("\r\n");
        }
        s_sd = -1; s_sid = 0; s_part = 0; s_third_v = s_third_h = 0;
        s_used_v = s_used_h = s_kernel = false;
    }
    if (g_mom.on) {
        back += momentum_step(time);
        Mouse::KeepPump();
        Graphics::RequestFrameAt(time + 8);
    }
    return back;
}

// pinch, hold and swipes for the program under the pointer (zwp_pointer_gestures_v1)
void PadGesture(int gx, int gy, int kind, int phase, int fingers, int a, int b, int c, int d) {
    GuiLockGuard _guig;
    static int s_sd = -1; static uint32_t s_sid = 0; static int s_kind = -1;
    const uint16_t iface = kind == 0 ? ZWP_GESTURE_SWIPE : kind == 1 ? ZWP_GESTURE_PINCH : ZWP_GESTURE_HOLD;
    const uint32_t time = Timer::GetRealMs();
    g_now_ms = time;
    Client* fc = nullptr;
    int lx, ly;
    if (phase == 0) {
        Object* surf = input_target_at(&fc, gx, gy, lx, ly);
        s_sd = -1; s_kind = kind;
        if (!surf || !fc || !fc->pointer_id_count) return;
        if (fc->pointer_focus_sid != surf->id) {
            if (fc->pointer_focus_sid != 0 && find_obj(fc, fc->pointer_focus_sid))
                ptrs_leave(fc, fc->pointer_focus_sid);
            fc->pointer_focus_sid = surf->id;
            ptrs_enter(fc, surf->id, lx, ly);
            ptrs_frame(fc);
        }
        s_sd = fc->sd; s_sid = surf->id;
    } else {
        if (kind != s_kind) return;
        fc = s_sd >= 0 ? client_for_sd(s_sd) : nullptr;
        if (!fc || !fc->in_use) return;
    }
    const uint32_t ptr = live_ptr(fc);
    bool sent = false;
    for (int i = 0; i < fc->object_high; i++) {
        Object& g = fc->objects[i];
        if (!g.in_use || g.iface != iface || (uint32_t)g.width != ptr) continue;
        uint8_t pl[24];
        if (phase == 0) {           // begin(serial, time, surface, fingers)
            put32(pl + 0, fc->serial_next++); put32(pl + 4, time); put32(pl + 8, s_sid); put32(pl + 12, (uint32_t)fingers);
            send_event(fc, g.id, 0, pl, 16);
        } else if (phase == 1 && kind == 0) {   // update(time, dx, dy)
            put32(pl + 0, time); put32(pl + 4, (uint32_t)to_fixed(a)); put32(pl + 8, (uint32_t)to_fixed(b));
            send_event(fc, g.id, 1, pl, 12);
        } else if (phase == 1 && kind == 1) {   // update(time, dx, dy, scale, rotation)
            put32(pl + 0, time); put32(pl + 4, (uint32_t)to_fixed(a)); put32(pl + 8, (uint32_t)to_fixed(b));
            put32(pl + 12, (uint32_t)(c >> 8)); put32(pl + 16, (uint32_t)d);    // wl_fixed is 24.8
            send_event(fc, g.id, 1, pl, 20);
        } else if (phase == 2) {    // end(serial, time, cancelled)
            put32(pl + 0, fc->serial_next++); put32(pl + 4, time); put32(pl + 8, a ? 1u : 0u);
            send_event(fc, g.id, kind == 2 ? 1 : 2, pl, 12);
        }
        sent = true;
    }
    if (phase == 2) { s_sd = -1; s_kind = -1; }
    if (sent) {
        static int s_said;
        if (phase != 1 && s_said < 40) {
            s_said++;
            SerialLogger::Log("[tp] gesture to client kind="); SerialLogger::LogDec(kind);
            SerialLogger::Log(" phase="); SerialLogger::LogDec(phase); SerialLogger::Log("\r\n");
        }
        tx_flush(fc);
        if (fc->fatal) drop_client(fc, "fatal-event");
    }
}

bool RequestClose(int win_id) {
    GuiLockGuard _guig;   // kls step "gui": walks the client/object tables + tl_close_ms the render reads
    int sd; uint32_t sid;
    if (!winmap_get(win_id, sd, sid)) return false;
    Client* c = client_for_sd(sd);
    if (!c) return false;
    Object* s = find_obj(c, sid);
    if (!s || s->iface != WL_SURFACE || (int)(intptr_t)s->wm_window != win_id) return false;
    uint32_t now = Timer::GetRealMs();
    if (s->tl_close_ms && now - s->tl_close_ms < 5000) return false;   // asked already: force
    for (int i = 0; i < c->object_high; i++) {
        Object& t = c->objects[i];
        if (!t.in_use || t.iface != XDG_TOPLEVEL || t.parent_surface_id != sid) continue;
        send_event(c, t.id, 1, nullptr, 0);   // xdg_toplevel.close
        SerialLogger::Log("[wl] close requested, window "); SerialLogger::LogDec(win_id);
        SerialLogger::Log("\r\n");
        tx_flush(c);
        s->tl_close_ms = now ? now : 1;
        return true;
    }
    return false;
}

void NudgeApps() {
    GuiLockGuard _guig;   // like RequestClose
    for (int i = 0; i < (int)(sizeof(g_winmap)/sizeof(g_winmap[0])); i++) {
        if (!g_winmap[i].used) continue;
        Client* c = client_for_sd(g_winmap[i].sd);
        Object* s = c && c->app ? find_obj(c, g_winmap[i].surf_id) : nullptr;
        if (!s || s->iface != WL_SURFACE || (int)(intptr_t)s->wm_window != g_winmap[i].win_id) continue;
        Window* w = WindowManager::GetWindow(g_winmap[i].win_id);
        if (w && w->content_w > 0 && w->content_h > 0) send_toplevel_configure(c, s, w->content_w, w->content_h);
    }
}

void NotifyWmFocus(int win_id) {
    GuiLockGuard _guig;   // kls step "gui": set_keyboard_focus mutates client state the render reads
    int sd; uint32_t sid;
    // a native window: nothing to do - keys only reach ForwardKey while a
    // wayland window has the wm focus.
    if (!winmap_get(win_id, sd, sid)) return;
    Client* c = client_for_sd(sd);
    if (!c) return;
    Object* s = find_obj(c, sid);
    // the surface must still own this window: a dead client's sd can be reused
    // by a new connection with an unrelated surface under the same id.
    if (!s || s->iface != WL_SURFACE || (int)(intptr_t)s->wm_window != win_id) return;
    set_keyboard_focus(c, sid);
    tx_flush(c);   // a fatal flush is dropped by the dispatch loop
}

bool IsWaylandWindow(int win_id) {
    int sd; uint32_t sid;
    return winmap_get(win_id, sd, sid);
}

uint32_t PidOfWindow(int win_id) {
    GuiLockGuard _guig;
    int sd; uint32_t sid;
    if (!winmap_get(win_id, sd, sid)) return 0;
    UnixSocket::Credentials cr;
    return UnixSocket::GetPeerCred(sd, &cr) == 0 ? (uint32_t)cr.pid : 0;
}

// executable of the client that owns this window, for the sharing picker's app
// name. 0 = not a wayland window or no path recorded.
int WindowPeerExe(int win_id, char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    int sd; uint32_t sid;
    if (!winmap_get(win_id, sd, sid)) return 0;
    Client* c = client_for_sd(sd);
    if (!c) return 0;
    if (UnixSocket::GetPeerExe(c->sd, out, cap) != 0) { out[0] = 0; return 0; }
    return out[0] ? 1 : 0;
}

// one connection by its server-side sd: the vm bridge's guest clients all
// share the vm host's pid, so they close one by one when a guest app goes.
int DropClientOfSd(int sd) {
    if (sd < 0) return 0;
    GuiLockGuard _guig;   // kls step "gui": frees a Client the render is blitting
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use || c->sd != sd) continue;
        int high = c->object_high;
        for (int j = 0; j < high; j++) {
            Object& o = c->objects[j];
            if (o.in_use && o.iface == WL_SURFACE && o.wm_window)
                destroy_obj(c, o.id);
        }
        drop_client(c, "sd-closed");
        return 1;
    }
    return 0;
}

int DropClientsOfPid(uint32_t pid) {
    if (pid == 0) return 0;
    GuiLockGuard _guig;   // kls step "gui": frees Clients/windows the render is blitting
    int dropped = 0;
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use || c->sd < 0) continue;
        UnixSocket::Credentials cr;
        if (UnixSocket::GetPeerCred(c->sd, &cr) != 0) continue;
        if (cr.pid != pid) continue;
        // destroy every surface first so bridged wm windows close with the
        // client (destroy_obj cascades window teardown + winmap cleanup). walk
        // by index with an in_use guard: destroy_obj may shrink object_high.
        int high = c->object_high;
        for (int j = 0; j < high; j++) {
            Object& o = c->objects[j];
            if (o.in_use && o.iface == WL_SURFACE && o.wm_window)
                destroy_obj(c, o.id);
        }
        drop_client(c, "pid-exit");
        dropped++;
    }
    return dropped;
}

void ForwardKey(int key, bool pressed, uint32_t mods) {
    GuiLockGuard _guig;   // kls step "gui": client+object tables + keymap sends
    uint32_t evdev = key_to_evdev(key);
    uint32_t time  = Timer::GetRealMs();
    g_now_ms = time;
    // route to whichever client currently holds keyboard focus, on EVERY
    // wl_keyboard resource it created.
    for (int i = 0; i < g_ncap; i++) {
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use || c->keyboard_id_count == 0) continue;
        if (c->keyboard_focus_sid == 0) continue;
        if (!find_obj(c, c->keyboard_focus_sid)) { c->keyboard_focus_sid = 0; continue; }
        kbds_modifiers(c, mods);
        if (evdev != 0)
            kbds_key(c, time, evdev, pressed);
        tx_flush(c);
        if (c->fatal) drop_client(c, "fatal-event");
    }
}

void SetSendLocks(bool on) { g_send_locks = on; }

void DumpProtocolTrace() {
    static uint32_t s_dumped = 0;   // print each entry once; a drop dumps what the
                                    // periodic dump has not seen yet.
    if (s_dumped > g_wlt_n) s_dumped = 0;
    for (int i = 0; i < g_ncap; i++) {   // unread bytes on each client socket
        Client* c = (*cl_ref(i));
        if (!c || !c->in_use) continue;
        SerialLogger::Log("[wlpend] sd="); SerialLogger::LogDec(c->sd);
        SerialLogger::Log(" client_unread="); SerialLogger::LogDec(UnixSocket::PeerPendingBytes(c->sd));
        SerialLogger::Log(" server_unread="); SerialLogger::LogDec(UnixSocket::PendingBytes(c->sd));
        SerialLogger::Log(" tx_len="); SerialLogger::LogDec(c->tx_len);
        SerialLogger::Log("\r\n");
    }
    UnixSocket::DumpPending();
    uint32_t n = g_wlt_n - s_dumped;
    if (n > WLT_SLOTS) n = WLT_SLOTS;
    uint32_t start = g_wlt_n - n;   // oldest unprinted entry still in the ring
    for (uint32_t k = 0; k < n; k++) {
        const WltEnt* e = &g_wlt[(start + k) % WLT_SLOTS];
        SerialLogger::Log(e->dir ? "[wle] t=" : "[wlr] t="); SerialLogger::LogDec((int)e->ms);
        SerialLogger::Log(" sd="); SerialLogger::LogDec((int)e->sd);
        SerialLogger::Log(" id="); SerialLogger::LogDec((int)e->id);
        SerialLogger::Log(" if="); SerialLogger::LogDec(e->iface == 0xFFFF ? -1 : (int)e->iface);
        SerialLogger::Log(" op="); SerialLogger::LogDec((int)e->op);
        SerialLogger::Log(" a0="); SerialLogger::LogDec((int)e->a0);
        SerialLogger::Log(" a1="); SerialLogger::LogDec((int)e->a1);
        SerialLogger::Log("\r\n");
    }
    s_dumped = g_wlt_n;   // keep recording; print each entry once
}
}  // namespace WaylandServer
