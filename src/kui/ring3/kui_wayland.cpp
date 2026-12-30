// the ring-3 backend of libkurono-ui, a small hand-written wayland client with no
// libwayland. an app draws into a shared buffer through the same canvas and commits
// damaged rectangles, and the loop sleeps in poll when idle.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include "../kui_internal.h"
#include "../kui_flags.h"
#include "kui_feel.h"
#include "kui_rec.h"
#include "../kui_uitext.h"

namespace kui { bool EmojiTick(bool* pending); }   // kui_r3_text.cpp

namespace kui {
bool ThemeReload();
extern int g_kbd_layout;
void FontsLoad();
}

namespace {

using namespace kui;

// connection

int g_fd = -1;
bool g_dead = false;
uint8_t g_rx[16384];
int g_rx_len = 0;
uint8_t g_tx[16384];
int g_tx_len = 0;
uint32_t g_next_id = 2;          // 1 is wl_display

enum Kind : uint8_t {
    K_NONE, K_REGISTRY, K_CALLBACK_SYNC, K_CALLBACK_FRAME, K_COMPOSITOR, K_SHM, K_WMBASE, K_SEAT, K_OUTPUT,
    K_POINTER, K_KEYBOARD, K_SURFACE, K_XDGSURF, K_TOPLEVEL, K_POOL, K_BUFFER,
    K_DDM, K_DDEV, K_DSOURCE, K_DOFFER, K_PDM, K_PDEV, K_PSOURCE, K_POFFER
};

struct Obj { uint32_t id; Kind kind; int win; int buf; };
Obj g_objs[256];

// data offer proxies announced by the server. their ids are server-allocated
// (>= 0xff000000), so they are registered directly instead of via new_id.
struct KOffer {
    bool     used;
    uint32_t id;
    bool     primary;
    int      mime_count;
    char     mimes[8][48];
};
KOffer g_koffers[32];
int g_rx_fds[16];
int g_rx_fd_n = 0;

uint32_t new_id(Kind k, int win = -1, int buf = -1) {
    uint32_t id = g_next_id++;
    for (int i = 0; i < 256; i++) if (g_objs[i].kind == K_NONE) { g_objs[i] = Obj{ id, k, win, buf }; return id; }
    return id;   // table full: events for it are ignored
}
Obj* obj_of(uint32_t id) {
    for (int i = 0; i < 256; i++) if (g_objs[i].kind != K_NONE && g_objs[i].id == id) return &g_objs[i];
    return nullptr;
}
void obj_drop(uint32_t id) { if (Obj* o = obj_of(id)) o->kind = K_NONE; }

// register a server-allocated object id (data offers, >= 0xff000000).
void obj_add_id(uint32_t id, Kind k) {
    for (int i = 0; i < 256; i++)
        if (g_objs[i].kind == K_NONE) { g_objs[i] = Obj{ id, k, -1, -1 }; return; }
}

KOffer* koffer_find(uint32_t id) {
    for (int i = 0; i < 32; i++) if (g_koffers[i].used && g_koffers[i].id == id) return &g_koffers[i];
    return nullptr;
}
KOffer* koffer_new(uint32_t id, bool primary) {
    for (int i = 0; i < 32; i++) {
        if (g_koffers[i].used) continue;
        g_koffers[i].used = true;
        g_koffers[i].id = id;
        g_koffers[i].primary = primary;
        g_koffers[i].mime_count = 0;
        return &g_koffers[i];
    }
    return nullptr;
}
void koffer_remove(uint32_t id) {
    KOffer* o = koffer_find(id);
    if (o) { o->used = false; o->id = 0; o->mime_count = 0; }
}
void koffer_add_mime(KOffer* o, const char* m) {
    if (!o || !m || !m[0] || o->mime_count >= 8) return;
    for (int i = 0; i < o->mime_count; i++) if (!strcmp(o->mimes[i], m)) return;
    strncpy(o->mimes[o->mime_count], m, 47);
    o->mimes[o->mime_count][47] = 0;
    o->mime_count++;
}
const char* koffer_pick_text(KOffer* o) {
    if (!o) return nullptr;
    const char* plain = nullptr;
    for (int i = 0; i < o->mime_count; i++) {
        if (!strcmp(o->mimes[i], "text/plain;charset=utf-8")) return o->mimes[i];
        if (!strcmp(o->mimes[i], "text/plain") || !strcmp(o->mimes[i], "UTF8_STRING")) plain = o->mimes[i];
    }
    return plain;
}
int pop_rx_fd() {
    if (g_rx_fd_n <= 0) return -1;
    int fd = g_rx_fds[0];
    memmove(g_rx_fds, g_rx_fds + 1, sizeof(int) * (size_t)(g_rx_fd_n - 1));
    g_rx_fd_n--;
    return fd;
}
// copy `data` into a pipe-style fd the wayland server reads back.
void write_all_fd(int fd, const char* data, int len) {
    if (fd < 0) return;
    int off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, (size_t)(len - off));
        if (n > 0) { off += (int)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { fd, POLLOUT, 0 };
            poll(&p, 1, 100);
            continue;
        }
        break;
    }
    close(fd);
}

bool flush_tx(int pass_fd = -1) {
    int off = 0;
    bool fd_sent = pass_fd < 0;
    while (off < g_tx_len && !g_dead) {
        struct iovec iov = { g_tx + off, (size_t)(g_tx_len - off) };
        struct msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = &iov; m.msg_iovlen = 1;
        char cbuf[CMSG_SPACE(sizeof(int))];
        if (!fd_sent) {
            memset(cbuf, 0, sizeof(cbuf));
            m.msg_control = cbuf; m.msg_controllen = sizeof(cbuf);
            struct cmsghdr* cm = CMSG_FIRSTHDR(&m);
            cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
        }
        ssize_t r = sendmsg(g_fd, &m, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {   // kurono sockets are non-blocking
                struct pollfd p = { g_fd, POLLOUT, 0 };
                poll(&p, 1, 100);
                continue;
            }
            g_dead = true;
            return false;
        }
        fd_sent = true;
        off += (int)r;
    }
    g_tx_len = 0;
    return !g_dead;
}

// queue one request: header + 32-bit words (strings are pre-encoded by the caller)
void send_req(uint32_t obj, uint16_t op, const uint32_t* w, int nw, int pass_fd = -1) {
    int size = 8 + nw * 4;
    if (pass_fd >= 0 && g_tx_len) flush_tx();
    if (g_tx_len + size > (int)sizeof(g_tx)) flush_tx();
    uint32_t hdr[2] = { obj, ((uint32_t)size << 16) | op };
    memcpy(g_tx + g_tx_len, hdr, 8);
    if (nw) memcpy(g_tx + g_tx_len + 8, w, (size_t)nw * 4);
    g_tx_len += size;
    if (pass_fd >= 0) flush_tx(pass_fd);   // the fd rides on this message's bytes
}

// encode a wayland string into words: length (with nul), bytes, pad to 4
int put_str(uint32_t* w, const char* s) {
    uint32_t len = (uint32_t)strlen(s) + 1;
    w[0] = len;
    memset(&w[1], 0, (len + 3) & ~3u);
    memcpy(&w[1], s, len - 1);
    return 1 + (int)((len + 3) / 4);
}

// globals

uint32_t g_compositor, g_shm, g_wmbase, g_seat, g_output, g_pointer, g_keyboard;
uint32_t g_seat_name, g_seat_ver, g_out_name;
uint32_t g_comp_name, g_shm_name, g_wm_name;
uint32_t g_ddm_name, g_pdm_name;
uint32_t g_ddm, g_ddev, g_pdm, g_pdev;
uint32_t g_clip_serial = 1;
uint32_t g_clip_source, g_primary_source;
uint32_t g_clip_offer, g_primary_offer;
char*    g_clip_own = nullptr;
char*    g_primary_own = nullptr;
char*    g_clip_fetch = nullptr;
bool g_synced = false;
int g_screen_w = 0, g_screen_h = 0;


// windows

const int MAXW = 8;

struct Buf {
    uint32_t id, pool;
    int fd;
    uint32_t* px;
    int w, h;
    size_t bytes;                    // of one frame; cap is the memfd
    bool busy;
    size_t cap;
    uint32_t frame;                  // which frame of its window it holds, 0 = none
};

struct Timer1 { bool used; int id; int win; uint32_t interval, next; bool repeat; };
Timer1 g_timers[32];
int g_timer_next = 1;

int g_pointer_win = -1, g_kbd_win = -1;
int g_px = 0, g_py = 0;
uint8_t g_mods = 0;
bool g_keys[256];
bool g_quit = false;
bool g_axis_finger = false; float g_finger_part = 0;   // a touchpad scroll, and the part of a notch not given out yet
int g_exit = 0;

// extra fds the app wants RunLoop to wake on (a terminal's pty master). the
// wake only re-runs OnTick; the app drains the fd itself.
const int MAXWATCH = 8;
int g_watch[MAXWATCH] = { -1, -1, -1, -1, -1, -1, -1, -1 };

bool watch_add(int fd) {
    if (fd < 0) return false;
    for (int i = 0; i < MAXWATCH; i++) if (g_watch[i] == fd) return true;
    for (int i = 0; i < MAXWATCH; i++) if (g_watch[i] < 0) { g_watch[i] = fd; return true; }
    return false;
}
void watch_del(int fd) {
    for (int i = 0; i < MAXWATCH; i++) if (g_watch[i] == fd) g_watch[i] = -1;
}

}  // namespace

namespace kui {

struct Window::Impl {
    bool used;
    int idx;
    uint32_t surface, xsurf, toplevel;
    Buf buf[2];
    int cur;                         // buffer holding the last presented frame, -1 none
    int w, h;                        // content size
    int pend_w, pend_h;              // size from the last toplevel configure
    bool configured, mapped;
    uint32_t frame_cb;               // pending frame callback, 0 = may commit
    uint32_t frame_ms;               // when it was asked, a lost callback must not wedge us
    bool dirty;
    int dx0, dy0, dx1, dy1;          // accumulated damage
    uint32_t frame_no;               // frames committed
    int px0, py0, px1, py1;          // the last frame's damage
    uint32_t frame_at;
    bool focused, fullscreen, maximized;
    char app_id[24];
    bool dark_body;                  // said to the compositor through the app id
    char title[64];                  // for the text list (kui_uitext.h)
    bool diff;                       // paint only what changed (kui_rec.h)
    Window pub;
};

}  // namespace kui

namespace {

kui::Window::Impl g_win[MAXW];

void damage(kui::Window::Impl* s, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (x1 <= x || y1 <= y) return;
    if (!s->dirty) { s->dx0 = x; s->dy0 = y; s->dx1 = x1; s->dy1 = y1; s->dirty = true; return; }
    if (x < s->dx0) s->dx0 = x;
    if (y < s->dy0) s->dy0 = y;
    if (x1 > s->dx1) s->dx1 = x1;
    if (y1 > s->dy1) s->dy1 = y1;
}
void damage_all(kui::Window::Impl* s) { damage(s, 0, 0, s->w, s->h); }

void buf_free(Buf& b) {
    if (b.id) { send_req(b.id, 0, nullptr, 0); obj_drop(b.id); }          // wl_buffer.destroy
    if (b.pool) { send_req(b.pool, 1, nullptr, 0); obj_drop(b.pool); }    // wl_shm_pool.destroy
    if (b.px) munmap(b.px, b.cap);
    if (b.fd >= 0) close(b.fd);
    b = Buf{ 0, 0, -1, nullptr, 0, 0, 0, false, 0, 0 };
}

// a buffer of the window's size in its own memfd pool (pools never grow on kurono)
bool buf_make(kui::Window::Impl* s, int i) {
    Buf& b = s->buf[i];
    uint64_t t0 = (kui_flags() & KF_STATS) ? kui_us() : 0;
    size_t bytes = (size_t)s->w * (size_t)s->h * 4;
    bool keep = !(kui_flags() & KF_NOPOOLKEEP);
    // a resize step keeps the memfd, its mapping and the pool when the new size fits: only the
    // wl_buffer is new.
    if (keep && b.px && b.pool && !b.busy && bytes <= b.cap && bytes >= b.cap / 4) {
        send_req(b.id, 0, nullptr, 0); obj_drop(b.id);                      // wl_buffer.destroy
        b.bytes = bytes; b.w = s->w; b.h = s->h; b.frame = 0;
        b.id = new_id(K_BUFFER, s->idx, i);
        uint32_t c[6] = { b.id, 0, (uint32_t)s->w, (uint32_t)s->h, (uint32_t)s->w * 4, 1 };
        send_req(b.pool, 0, c, 6);                                          // create_buffer
        if (t0) fprintf(stderr, "[kuistat] buffer %dx%d kept us=%u\n", s->w, s->h, (unsigned)(kui_us() - t0));
        return true;
    }
    // a buffer that changes size is probably being resized: room to grow, a quarter, in 4 MB steps
    size_t cap = bytes;
    if (keep && b.px) cap = (bytes + bytes / 4 + 0x3FFFFFu) & ~(size_t)0x3FFFFFu;
    buf_free(b);
    int fd = (int)syscall(SYS_memfd_create, "kui-shm", 0);
    if (fd < 0) return false;
    if (ftruncate(fd, (off_t)cap) < 0) { close(fd); return false; }
    void* p = mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return false; }
    b.fd = fd; b.px = (uint32_t*)p; b.bytes = bytes; b.cap = cap; b.w = s->w; b.h = s->h; b.busy = false;
    b.pool = new_id(K_POOL, s->idx, i);
    uint32_t a[2] = { b.pool, (uint32_t)cap };
    send_req(g_shm, 0, a, 2, fd);                                           // wl_shm.create_pool
    b.id = new_id(K_BUFFER, s->idx, i);
    uint32_t c[6] = { b.id, 0, (uint32_t)s->w, (uint32_t)s->h, (uint32_t)s->w * 4, 1 };   // xrgb8888
    send_req(b.pool, 0, c, 6);                                              // create_buffer
    if (t0) fprintf(stderr, "[kuistat] buffer %dx%d new memfd us=%u\n", s->w, s->h, (unsigned)(kui_us() - t0));
    return true;
}

void ev_init(Event& e, EventType t) {
    memset(&e, 0, sizeof(e));
    e.type = t; e.mods = g_mods; e.x = g_px; e.y = g_py; e.time_ms = NowMs();
}

void deliver(kui::Window::Impl* s, const Event& e) {
    if (!s || !s->used || !s->pub.handler) return;
    if (s->pub.handler->OnEvent(s->pub, e) && s->used) damage_all(s);
}

// kos swap (system/kswap.cpp): the kernel puts <app>.req next to a close request, the app answers
// with <app>.state (what to come back with) or <app>.busy (why it stays).
#ifndef KURONO_APP_ABI
#define KURONO_APP_ABI "unset"
#endif
extern "C" __attribute__((used)) const char kurono_app_abi[] = "KURONO-APPABI:" KURONO_APP_ABI;

bool swap_path(const char* ext, char* out, size_t max) {
    const char* name = getenv("KUI_SWAP");
    if (!name || !name[0]) return false;
    snprintf(out, max, "/home/user/.cache/kurono/swap/%s%s", name, ext);
    return true;
}
bool swap_asked() {
    char p[160];
    return swap_path(".req", p, sizeof(p)) && access(p, F_OK) == 0;
}
bool swap_only_asks() {
    char p[160], b[8] = "";
    if (!swap_path(".req", p, sizeof(p))) return false;
    const int fd = open(p, O_RDONLY);
    if (fd < 0) return false;
    const ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    return n >= 3 && !strncmp(b, "ask", 3);
}
void swap_write(const char* ext, const char* text, size_t n) {
    char p[160];
    if (!swap_path(ext, p, sizeof(p))) return;
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    if (write(fd, text, n) < 0) {}
    close(fd);
}
void swap_save(kui::Window::Impl* s) {
    static bool saved = false;
    if (saved || !s->pub.handler || !swap_asked()) return;
    static char st[8192];
    int n = s->pub.handler->SaveState(st, (int)sizeof(st));
    if (n <= 0 || n > (int)sizeof(st)) return;
    saved = true;
    swap_write(".state", st, (size_t)n);
}
// the state the last build left: handed to the first window once the app has set itself up
void swap_restore(kui::Window::Impl* s) {
    static bool done = false;
    if (done || !s->pub.handler) return;
    done = true;
    const char* p = getenv("KUI_STATE");
    if (!p || !p[0]) return;
    static char st[8192];
    int fd = open(p, O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, st, sizeof(st) - 1);
    close(fd);
    unlink(p);
    if (n <= 0) return;
    st[n] = 0;
    s->pub.handler->RestoreState(s->pub, st);
}

void win_destroy(kui::Window::Impl* s) {
    if (!s->used) return;
    swap_save(s);
    for (int i = 0; i < 32; i++) if (g_timers[i].used && g_timers[i].win == s->idx) g_timers[i].used = false;
    for (int i = 0; i < 2; i++) buf_free(s->buf[i]);
    if (s->toplevel) { send_req(s->toplevel, 0, nullptr, 0); obj_drop(s->toplevel); }
    if (s->xsurf) { send_req(s->xsurf, 0, nullptr, 0); obj_drop(s->xsurf); }
    if (s->surface) { send_req(s->surface, 0, nullptr, 0); obj_drop(s->surface); }
    flush_tx();
    if (g_pointer_win == s->idx) g_pointer_win = -1;
    if (g_kbd_win == s->idx) g_kbd_win = -1;
    AppHandler* h = s->pub.handler;
    s->used = false;
    s->pub.handler = nullptr;
    delete h;
}

uint64_t g_done_us;              // when the last frame callback came
uint64_t g_done_soft;            // the same on kui_soft_us's clock
bool feel_on() { static int on = -1; if (on < 0) on = (kui_flags() & KF_NOFEEL) ? 0 : 1; return on != 0; }
uint64_t feel_us() { return feel_on() ? kui_soft_us() : 0; }
// an input event was read: when, and how long it lay in the socket (the server stamps whole ms)
void feel_in(feel::In k, uint32_t stamp) {
    if (!feel_on()) return;
    feel::Input(k, kui_soft_us());
    uint32_t late = NowMs() - stamp;
    if (stamp && late < 10000u) feel::g.queue.add(late * 1000u);
}

// the app's calls are written down, compared with the last frame's, and only the difference is painted
void render_diff(kui::Window::Impl* s, int bi, uint64_t f0) {
    Buf& b = s->buf[bi];
    Buf* o = s->cur >= 0 ? &s->buf[s->cur] : nullptr;
    const bool full = !o || !o->px || o->w != b.w || o->h != b.h;
    s->dirty = false;
    feel::Take();
    static rec::Plan p;
    {
        Canvas::Impl ci;
        CanvasInit(ci, nullptr, b.w, b.w, b.h, 0, 0, s->w, s->h, 0, 0, s->w, s->h);
        rec::Begin(ci.t, s->w, s->h);
        Canvas c(&ci);
        uitext::Begin(s->w, s->h);
        s->pub.handler->OnFrame(s->pub, c, NowMs());
        uitext::End(s->idx, s->title);
        rec::End(p, full);
    }
    if (!s->used) return;
    if (!p.n && !p.nm) {
        // nothing to show. an app that still moves something finer than a pixel is asked again in one refresh
        if (s->dirty) { s->dirty = false; s->pub.RequestFrameAt(NowMs() + 4); }
        feel::Nothing();
        return;
    }
    uint64_t f1 = feel_us();
    if (!full && bi != s->cur) {
        // the other buffer: what the last frame changed is missing in it, or everything
        if (b.frame && b.frame == s->frame_no - 1)
            for (int y = s->py0; y < s->py1 && y < b.h; y++) memcpy(b.px + (size_t)y * b.w + s->px0, o->px + (size_t)y * b.w + s->px0, (size_t)(s->px1 - s->px0) * 4);
        else memcpy(b.px, o->px, b.bytes);
    }
    for (int k = 0; k < p.nm; k++) {
        const rec::Box& m = p.mv[k].b; const int dy = p.mv[k].dy; const size_t n = (size_t)(m.x1 - m.x0) * 4;
        if (dy > 0) for (int y = m.y0; y < m.y1 - dy; y++) memcpy(b.px + (size_t)y * b.w + m.x0, b.px + (size_t)(y + dy) * b.w + m.x0, n);
        else for (int y = m.y1 - 1; y >= m.y0 - dy; y--) memcpy(b.px + (size_t)y * b.w + m.x0, b.px + (size_t)(y + dy) * b.w + m.x0, n);
    }
    uint64_t f2 = feel_us();
    {
        raster::Target t; memset(&t, 0, sizeof(t));
        t.px = b.px; t.pitch = b.w; t.w = b.w; t.h = b.h; t.x1 = b.w; t.y1 = b.h;
        for (int k = 0; k < p.n; k++) rec::Paint(t, p.box[k]);
    }
    if (kui_flags() & KF_RECCHECK) rec::Check(b.px, b.w, b.w, b.h);
    uint64_t f3 = feel_us();
    uint32_t at[3] = { b.id, 0, 0 };
    send_req(s->surface, 1, at, 3);
    int x0 = s->w, y0 = s->h, x1 = 0, y1 = 0;
    rec::Box out[4];
    uint64_t px = 0;
    const int nd = rec::Damage(p, out);
    for (int k = 0; k < nd; k++) {
        const rec::Box& d = out[k];
        px += (uint64_t)(d.x1 - d.x0) * (uint64_t)(d.y1 - d.y0);
        uint32_t dm[4] = { (uint32_t)d.x0, (uint32_t)d.y0, (uint32_t)(d.x1 - d.x0), (uint32_t)(d.y1 - d.y0) };
        send_req(s->surface, 9, dm, 4);
        if (d.x0 < x0) x0 = d.x0;
        if (d.y0 < y0) y0 = d.y0;
        if (d.x1 > x1) x1 = d.x1;
        if (d.y1 > y1) y1 = d.y1;
    }
    s->frame_cb = new_id(K_CALLBACK_FRAME, s->idx);
    s->frame_ms = NowMs();
    send_req(s->surface, 3, &s->frame_cb, 1);
    send_req(s->surface, 6, nullptr, 0);
    flush_tx();
    if (f0) { uint64_t f4 = feel_us(); feel::Frame((uint32_t)(f2 - f1), (uint32_t)(f1 - f0 + f3 - f2), (uint32_t)(f4 - f3), f4, px, (uint64_t)s->w * (uint64_t)s->h); }
    b.busy = true;
    b.frame = ++s->frame_no;
    s->px0 = x0; s->py0 = y0; s->px1 = x1; s->py1 = y1;
    s->cur = bi;
    s->mapped = true;
}

// draw the damaged rect into a free buffer and commit it
void render(kui::Window::Impl* s) {
    if (!s->used || !s->configured || s->frame_cb || !s->dirty || s->w <= 0 || s->h <= 0) return;
    int bi = -1;
    for (int i = 0; i < 2; i++) {
        int k = s->cur < 0 ? i : (s->cur + i) % 2;   // prefer the buffer holding the last frame
        if (s->buf[k].px && !s->buf[k].busy && s->buf[k].w == s->w && s->buf[k].h == s->h) { bi = k; break; }
    }
    if (bi < 0) {
        for (int i = 0; i < 2; i++) {
            if (s->buf[i].busy && s->buf[i].w == s->w && s->buf[i].h == s->h) continue;
            if (buf_make(s, i)) { bi = i; break; }
        }
        if (bi < 0) return;   // both busy: the release event will bring us back
    }
    Buf& b = s->buf[bi];
    uint64_t f0 = feel_us();
    if (s->diff && !(kui_flags() & KF_NODIFF)) { render_diff(s, bi, f0); return; }
    if (s->cur >= 0 && s->cur != bi) {
        Buf& o = s->buf[s->cur];
        if (o.px && o.w == b.w && o.h == b.h) {
            // carrying over the old frame is limited to what the damage rect will not repaint, because a
            // whole-window redraw (a playing video) would otherwise copy the full buffer, 16 MB at 2560x1600.
            int cx0 = s->dx0 < 0 ? 0 : s->dx0, cy0 = s->dy0 < 0 ? 0 : s->dy0;
            int cx1 = s->dx1 > b.w ? b.w : s->dx1, cy1 = s->dy1 > b.h ? b.h : s->dy1;
            if (!(kui_flags() & KF_NOBUFAGE) && b.frame && b.frame == s->frame_no - 1) {
                // this buffer holds the frame before last: only what the last frame changed is stale,
                // and what this one repaints need not be copied.
                int px0 = s->px0, px1 = s->px1;
                for (int yy = s->py0; yy < s->py1 && yy < b.h; yy++) {
                    size_t at = (size_t)yy * b.w;
                    if (yy < cy0 || yy >= cy1) { memcpy(b.px + at + px0, o.px + at + px0, (size_t)(px1 - px0) * 4); continue; }
                    if (px0 < cx0) memcpy(b.px + at + px0, o.px + at + px0, (size_t)((px1 < cx0 ? px1 : cx0) - px0) * 4);
                    int rx = px0 > cx1 ? px0 : cx1;
                    if (rx < px1) memcpy(b.px + at + rx, o.px + at + rx, (size_t)(px1 - rx) * 4);
                }
            } else if (cx1 <= cx0 || cy1 <= cy0) {
                memcpy(b.px, o.px, b.bytes);
            } else if (cx0 > 0 || cy0 > 0 || cx1 < b.w || cy1 < b.h) {
                if (cy0 > 0) memcpy(b.px, o.px, (size_t)cy0 * b.w * 4);
                if (cy1 < b.h) memcpy(b.px + (size_t)cy1 * b.w, o.px + (size_t)cy1 * b.w, (size_t)(b.h - cy1) * b.w * 4);
                for (int yy = cy0; yy < cy1; yy++) {
                    if (cx0 > 0) memcpy(b.px + (size_t)yy * b.w, o.px + (size_t)yy * b.w, (size_t)cx0 * 4);
                    if (cx1 < b.w) memcpy(b.px + (size_t)yy * b.w + cx1, o.px + (size_t)yy * b.w + cx1, (size_t)(b.w - cx1) * 4);
                }
            }
        }
        else damage_all(s);
    } else if (s->cur < 0) {
        damage_all(s);
    }
    int x0 = s->dx0, y0 = s->dy0, x1 = s->dx1, y1 = s->dy1;
    s->dirty = false;
    Canvas::Impl ci;
    CanvasInit(ci, b.px, b.w, b.w, b.h, 0, 0, s->w, s->h, x0, y0, x1, y1);
    Canvas c(&ci);
    uint64_t f1 = feel_us();
    feel::Take();
    uitext::Begin(s->w, s->h);
    s->pub.handler->OnFrame(s->pub, c, NowMs());
    uitext::End(s->idx, s->title);
    uint64_t f2 = feel_us();
    uint32_t at[3] = { b.id, 0, 0 };
    send_req(s->surface, 1, at, 3);                                          // attach
    uint32_t dm[4] = { (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) };
    send_req(s->surface, 9, dm, 4);                                          // damage_buffer
    s->frame_cb = new_id(K_CALLBACK_FRAME, s->idx);
    s->frame_ms = NowMs();
    send_req(s->surface, 3, &s->frame_cb, 1);                                // frame
    send_req(s->surface, 6, nullptr, 0);                                     // commit
    flush_tx();
    if (f0) feel::Committed(f0, f1, f2, feel_us(), (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0), (uint64_t)s->w * (uint64_t)s->h);
    b.busy = true;
    b.frame = ++s->frame_no;
    s->px0 = x0; s->py0 = y0; s->px1 = x1; s->py1 = y1;
    s->cur = bi;
    s->mapped = true;
}

// input mapping: evdev key codes, us layout

const char kPlain[] = "\0\0331234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
const char kShift[] = "\0\033!@#$%^&*()_+\b\tQWERTYUIOP{}\n\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";

// the layout chosen in settings: the same rows the kernel uses (system/key_layouts.cpp),
// 47 keys of the main block, '\x01' = no character. the first row is us, empty.
struct KbdRows { const char* base; const char* shift; const char* altgr; };
const KbdRows kRows[] = {
#include "../../system/key_layouts_tables.inc"
};
int main_key(uint32_t c) {
    if (c == 41) return 0;
    if (c >= 2 && c <= 13) return (int)c - 1;
    if (c >= 16 && c <= 27) return (int)c - 3;
    if (c == 43) return 25;
    if (c >= 30 && c <= 40) return (int)c - 4;
    if (c >= 44 && c <= 53) return (int)c - 7;
    return -1;
}

int special_of(uint32_t k, bool shift) {
    switch (k) {
    case 1: return K_ESC;   case 14: return K_BS;   case 15: return shift ? K_BTAB : K_TAB;
    case 28: case 96: return K_ENTER;
    case 103: return K_UP;  case 108: return K_DOWN; case 105: return K_LEFT; case 106: return K_RIGHT;
    case 102: return K_HOME; case 107: return K_END; case 104: return K_PGUP; case 109: return K_PGDN;
    case 111: return K_DEL;  case 110: return K_INS;
    case 42: case 54: return K_SHIFT;  case 29: case 97: return K_CTRL;
    case 56: case 100: return K_ALT;   case 125: case 126: return K_SUPER;
    case 98: return '/'; case 55: return '*'; case 74: return '-'; case 78: return '+';
    default: break;
    }
    if (k >= 59 && k <= 68) return K_F1 + (int)(k - 59);
    if (k == 87) return K_F1 + 10;
    if (k == 88) return K_F1 + 11;
    // keypad digits (numlock assumed on, like the kernel's KeyToChar)
    static const char kp[] = { '7', '8', '9', 0, '4', '5', '6', 0, '1', '2', '3', '0', '.' };
    if (k >= 71 && k <= 83 && kp[k - 71]) return kp[k - 71];
    return 0;
}

void on_key(uint32_t code, bool pressed) {
    if (code < 256) g_keys[code] = pressed;
    bool shift = g_keys[42] || g_keys[54];
    kui::Window::Impl* s = (g_kbd_win >= 0) ? &g_win[g_kbd_win] : nullptr;
    if (!s || !s->used) return;
    int key = special_of(code, shift);
    char ch = 0;
    if (!key && code < sizeof(kPlain) - 1) {
        ch = shift ? kShift[code] : kPlain[code];
        const int li = g_kbd_layout, idx = main_key(code);
        const bool altgr = g_keys[100];
        if (idx >= 0 && li > 0 && li < (int)(sizeof(kRows) / sizeof(kRows[0]))) {
            const char* row = altgr ? kRows[li].altgr : (shift ? kRows[li].shift : kRows[li].base);
            ch = row ? row[idx] : (altgr ? 0 : ch);
            if (ch == '\x01') ch = 0;
        }
        // caps lock latched in our private bit. not for a shortcut: ctrl+c stays 'c' with it on
        bool caps = (g_mods & 0x80) != 0 && !(g_mods & (M_CTRL | M_ALT | M_SUPER));
        if (caps && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        else if (caps && ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
        if (!pressed && code < sizeof(kPlain) - 1) {   // key ups carry the unshifted char
            ch = kPlain[code];
            if (idx >= 0 && li > 0 && li < (int)(sizeof(kRows) / sizeof(kRows[0]))) ch = kRows[li].base[idx];
        }
        key = (unsigned char)ch;
    }
    if (!key) return;
    Event e;
    ev_init(e, pressed ? EventType::KeyDown : EventType::KeyUp);
    e.mods = g_mods & 0x0F;
    if (g_keys[100] && ch && g_kbd_layout > 0) e.mods &= ~M_ALT;   // altgr made a character, not a shortcut
    e.key = key;
    if (pressed && ch >= 32 && ch < 127) { e.text[0] = ch; e.text[1] = 0; }
    deliver(s, e);
}

void pointer_button(uint32_t btn, bool pressed) {
    kui::Window::Impl* s = (g_pointer_win >= 0) ? &g_win[g_pointer_win] : nullptr;
    if (!s || !s->used) return;
    Event e;
    ev_init(e, pressed ? EventType::PointerDown : EventType::PointerUp);
    e.mods = g_mods & 0x0F;
    e.button = btn == 0x110 ? Button::Left : btn == 0x111 ? Button::Right : btn == 0x112 ? Button::Middle : Button::None;
    deliver(s, e);
    if (pressed && e.button == Button::Left && s->used) {
        Event c;
        ev_init(c, EventType::Click);
        c.mods = g_mods & 0x0F;
        c.button = Button::Left;
        c.clicks = ClickCount(g_px, g_py, c.time_ms);
        deliver(s, c);
    }
}

int win_of_surface(uint32_t sid) {
    for (int i = 0; i < MAXW; i++) if (g_win[i].used && g_win[i].surface == sid) return i;
    return -1;
}

void theme_check() {
    if (!ThemeReload()) return;
    for (int i = 0; i < MAXW; i++) {
        if (!g_win[i].used) continue;
        Event e; ev_init(e, EventType::ThemeChanged);
        deliver(&g_win[i], e);
        if (g_win[i].used) damage_all(&g_win[i]);
    }
}

inline uint32_t rd(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

// copy a wayland string argument (u32 len incl nul, bytes) out of an event.
bool rd_str(const uint8_t* a, int n, char* out, int max) {
    if (!out || max <= 0) return false;
    out[0] = 0;
    if (n < 4) return false;
    uint32_t len = rd(a);
    if (len == 0 || len > (uint32_t)n - 4) return false;
    uint32_t c = len - 1;
    if (c > (uint32_t)(max - 1)) c = (uint32_t)(max - 1);
    for (uint32_t i = 0; i < c; i++) out[i] = (char)a[4 + i];
    out[c] = 0;
    return true;
}

// event dispatch

void dispatch(uint32_t id, uint16_t op, const uint8_t* a, int n) {
    if (id == 1) {
        if (op == 0 && n >= 8) {   // wl_display.error
            fprintf(stderr, "[kui] wayland error obj=%u code=%u %s\n", rd(a), rd(a + 4), n > 12 ? (const char*)(a + 12) : "");
            g_dead = true;
        }
        return;   // delete_id: our ids are never reused
    }
    Obj* o = obj_of(id);
    if (!o) return;
    switch (o->kind) {
    case K_REGISTRY:
        if (op == 0 && n >= 12) {
            uint32_t name = rd(a), len = rd(a + 4);
            const char* iface = (const char*)(a + 8);
            uint32_t ver = (n >= 12 + (int)((len + 3) & ~3u)) ? rd(a + 8 + ((len + 3) & ~3u)) : 1;
            if (!strcmp(iface, "wl_compositor")) g_comp_name = name;
            else if (!strcmp(iface, "wl_shm")) g_shm_name = name;
            else if (!strcmp(iface, "xdg_wm_base")) g_wm_name = name;
            else if (!strcmp(iface, "wl_seat")) { g_seat_name = name; g_seat_ver = ver; }
            else if (!strcmp(iface, "wl_output") && !g_out_name) g_out_name = name;
            else if (!strcmp(iface, "wl_data_device_manager")) g_ddm_name = name;
            else if (!strcmp(iface, "zwp_primary_selection_device_manager_v1")) g_pdm_name = name;
        }
        break;
    case K_CALLBACK_SYNC:
        if (op == 0) { g_synced = true; obj_drop(id); }
        break;
    case K_CALLBACK_FRAME:
        if (op == 0) {
            if (o->win >= 0 && g_win[o->win].frame_cb == id) {
                g_win[o->win].frame_cb = 0; g_done_us = kui_us(); g_done_soft = kui_soft_us();
                if (feel_on()) feel::Shown(feel_us(), g_win[o->win].dirty);
            }
            obj_drop(id);
        }
        break;
    case K_WMBASE:
        if (op == 0 && n >= 4) { uint32_t s = rd(a); send_req(g_wmbase, 3, &s, 1); }   // ping -> pong
        break;
    case K_SEAT:
        if (op == 0 && n >= 4) {
            uint32_t caps = rd(a);
            if ((caps & 1) && !g_pointer) { g_pointer = new_id(K_POINTER); send_req(g_seat, 0, &g_pointer, 1); }
            if ((caps & 2) && !g_keyboard) { g_keyboard = new_id(K_KEYBOARD); send_req(g_seat, 1, &g_keyboard, 1); }
        }
        break;
    case K_OUTPUT:
        if (op == 1 && n >= 16 && (rd(a) & 1)) {
            g_screen_w = (int)rd(a + 4); g_screen_h = (int)rd(a + 8);
            const char* hz = getenv("KUI_HZ"); int r = hz ? atoi(hz) : 0;
            if (r < 20) r = (int)(rd(a + 12) / 1000u);
            if (r >= 20 && r <= 1000) feel::g_period = 1000000u / (uint32_t)r;
        }   // mode, current
        break;
    case K_BUFFER:
        if (op == 0 && o->win >= 0 && o->buf >= 0) g_win[o->win].buf[o->buf].busy = false;   // release
        break;
    case K_XDGSURF:
        if (op == 0 && n >= 4 && o->win >= 0) {
            kui::Window::Impl* s = &g_win[o->win];
            uint32_t serial = rd(a);
            send_req(s->xsurf, 4, &serial, 1);                                  // ack_configure
            // the first configure's size is the server's default guess (1024x768); a kui app keeps its
            // spec size until it is mapped. after that a configure is a real wm resize.
            if (s->mapped && s->pend_w > 0 && s->pend_h > 0 && (s->pend_w != s->w || s->pend_h != s->h)) {
                s->w = s->pend_w; s->h = s->pend_h;
                feel_in(feel::IN_SIZE, 0);
                Event e; ev_init(e, EventType::Resize); e.w = s->w; e.h = s->h;
                deliver(s, e);
                s->cur = -1;
            }
            s->configured = true;
            theme_check();      // the server sends a configure when the theme changes
            damage_all(s);
        }
        break;
    case K_TOPLEVEL:
        if (o->win < 0) break;
        if (op == 0 && n >= 8) {
            kui::Window::Impl* s = &g_win[o->win];
            s->pend_w = (int)rd(a); s->pend_h = (int)rd(a + 4);
            uint32_t alen = n >= 12 ? rd(a + 8) : 0;
            bool fs = false, mx = false;
            for (uint32_t k = 0; k + 4 <= alen && 12 + (int)k + 4 <= n; k += 4) {
                uint32_t st = rd(a + 12 + k);
                if (st == 1) mx = true;
                if (st == 2) fs = true;
            }
            s->fullscreen = fs; s->maximized = mx;
        } else if (op == 1) {   // close: the wm close button
            kui::Window::Impl* s = &g_win[o->win];
            char why[160] = "";
            if (s->used && s->pub.handler && swap_only_asks()) {      // it stays open whatever the answer is
                const bool ok = s->pub.handler->CanSwap(why, (int)sizeof(why)) && s->pub.handler->CanLeave(why, (int)sizeof(why));
                if (ok) swap_write(".ok", "ok", 2);
                else swap_write(".busy", why[0] ? why : "it is in the middle of something", strlen(why[0] ? why : "it is in the middle of something"));
                break;
            }
            if (s->used && s->pub.handler && swap_asked() && !s->pub.handler->CanSwap(why, (int)sizeof(why))) {
                swap_write(".busy", why[0] ? why : "it is in the middle of something", strlen(why[0] ? why : "it is in the middle of something"));
                break;
            }
            if (s->used && (!s->pub.handler || s->pub.handler->OnClose(s->pub))) win_destroy(s);
        }
        break;
    case K_POINTER: {
        if (op == 0 && n >= 16) {          // enter(serial, surface, x, y)
            g_pointer_win = win_of_surface(rd(a + 4));
            g_px = (int)rd(a + 8) / 256; g_py = (int)rd(a + 12) / 256;
            if (g_pointer_win >= 0) { Event e; ev_init(e, EventType::PointerMove); deliver(&g_win[g_pointer_win], e); }
        } else if (op == 1) {              // leave
            if (g_pointer_win >= 0) { Event e; ev_init(e, EventType::PointerLeave); deliver(&g_win[g_pointer_win], e); }
            g_pointer_win = -1;
        } else if (op == 2 && n >= 12) {   // motion(time, x, y)
            g_px = (int32_t)rd(a + 4) / 256; g_py = (int32_t)rd(a + 8) / 256;
            feel_in(feel::IN_MOVE, rd(a));
            if (g_pointer_win >= 0) { Event e; ev_init(e, EventType::PointerMove); deliver(&g_win[g_pointer_win], e); }
        } else if (op == 3 && n >= 16) {   // button(serial, time, button, state)
            feel_in(feel::IN_PRESS, rd(a + 4));
            pointer_button(rd(a + 8), rd(a + 12) != 0);
        } else if (op == 4 && n >= 12 && rd(a + 4) == 0) {   // vertical axis, 10 units per notch as in mutter/weston
            if (g_pointer_win >= 0) {
                // wl axis is positive for content down; a kui Scroll step is
                // positive for wheel up (the in-kernel event 3 sign), so flip.
                float v = -(float)(int32_t)rd(a + 8) / 256.0f / 10.0f;
                Event e; ev_init(e, EventType::Scroll);
                if (g_axis_finger) {
                    // apps that count notches get each one when it is full
                    feel_in(feel::IN_SCROLL, rd(a));
                    g_finger_part += v;
                    e.finger = true; e.dy = v; e.scroll_steps = (int)g_finger_part;
                    g_finger_part -= (float)e.scroll_steps;
                    deliver(&g_win[g_pointer_win], e);
                    break;
                }
                feel_in(feel::IN_SCROLL, rd(a));
                e.dy = v;
                e.scroll_steps = (int)(v < 0 ? v - 0.5f : v + 0.5f);
                deliver(&g_win[g_pointer_win], e);
            }
        }
        else if (op == 5) g_axis_finger = false;                       // frame: a source counts for its own group
        else if (op == 6 && n >= 4) g_axis_finger = rd(a) == 1;        // axis_source: finger
        else if (op == 7 && n >= 8 && rd(a + 4) == 0) {                // axis_stop: the fingers lifted
            g_finger_part = 0;
            if (g_pointer_win >= 0) { Event e; ev_init(e, EventType::Scroll); e.finger = true; e.scroll_end = true; deliver(&g_win[g_pointer_win], e); }
        }
        break;
    }
    case K_KEYBOARD:
        if (op == 1 && n >= 8) {           // enter(serial, surface, keys)
            g_kbd_win = win_of_surface(rd(a + 4));
            theme_check();                  // settings may have changed the theme meanwhile
            if (g_kbd_win >= 0) {
                kui::Window::Impl* s = &g_win[g_kbd_win];
                s->focused = true;
                Event e; ev_init(e, EventType::Focus); deliver(s, e);
            }
        } else if (op == 2 && n >= 8) {    // leave
            int w = win_of_surface(rd(a + 4));
            if (w >= 0) { g_win[w].focused = false; Event e; ev_init(e, EventType::Blur); deliver(&g_win[w], e); }
            if (g_kbd_win == w) g_kbd_win = -1;
            memset(g_keys, 0, sizeof(g_keys));
        } else if (op == 3 && n >= 16) {   // key(serial, time, key, state)
            feel_in(feel::IN_KEY, rd(a + 4));
            on_key(rd(a + 8), rd(a + 12) != 0);
        } else if (op == 4 && n >= 20) {   // modifiers(serial, depressed, latched, locked, group)
            uint32_t dep = rd(a + 4), lock = rd(a + 12);
            uint8_t m = 0;
            if (dep & 1) m |= M_SHIFT;
            if (dep & 4) m |= M_CTRL;
            if (dep & 8) m |= M_ALT;
            if (dep & 64) m |= M_SUPER;
            if (lock & 2) m |= 0x80;
            g_mods = m;
        } else if (op == 0) {              // keymap(fd): kui maps keys itself
            int fd = pop_rx_fd();
            if (fd >= 0) close(fd);
        }
        break;
    case K_DDEV:
        if (op == 0 && n >= 4) {           // data_offer(new_id)
            uint32_t oid = rd(a);
            obj_add_id(oid, K_DOFFER);
            koffer_new(oid, false);
        } else if (op == 5 && n >= 4) {    // selection(offer)
            uint32_t oid = rd(a);
            if (oid != g_clip_offer) {
                if (g_clip_offer) { koffer_remove(g_clip_offer); obj_drop(g_clip_offer); }
                g_clip_offer = oid;
            }
        }
        break;
    case K_PDEV:
        if (op == 0 && n >= 4) {           // data_offer(new_id)
            uint32_t oid = rd(a);
            obj_add_id(oid, K_POFFER);
            koffer_new(oid, true);
        } else if (op == 1 && n >= 4) {    // selection(offer)
            uint32_t oid = rd(a);
            if (oid != g_primary_offer) {
                if (g_primary_offer) { koffer_remove(g_primary_offer); obj_drop(g_primary_offer); }
                g_primary_offer = oid;
            }
        }
        break;
    case K_DOFFER:
    case K_POFFER:
        if (op == 0) {                     // offer(mime)
            char mime[64];
            if (rd_str(a, n, mime, sizeof(mime))) koffer_add_mime(koffer_find(id), mime);
        }
        break;
    case K_DSOURCE:
        if (op == 1) {                     // send(mime, fd)
            int fd = pop_rx_fd();
            if (fd >= 0) write_all_fd(fd, g_clip_own ? g_clip_own : "", g_clip_own ? (int)strlen(g_clip_own) : 0);
        } else if (op == 2) {              // cancelled: another app owns the selection now
            free(g_clip_own); g_clip_own = nullptr;
        }
        break;
    case K_PSOURCE:
        if (op == 0) {                     // send(mime, fd)
            int fd = pop_rx_fd();
            if (fd >= 0) write_all_fd(fd, g_primary_own ? g_primary_own : "", g_primary_own ? (int)strlen(g_primary_own) : 0);
        } else if (op == 1) {              // cancelled
            free(g_primary_own); g_primary_own = nullptr;
        }
        break;
    default:
        break;
    }
}

void read_events() {
    for (;;) {
        struct iovec iov = { g_rx + g_rx_len, sizeof(g_rx) - (size_t)g_rx_len };
        char cbuf[CMSG_SPACE(sizeof(int) * 8)];
        struct msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = &iov; m.msg_iovlen = 1;
        m.msg_control = cbuf; m.msg_controllen = sizeof(cbuf);
        ssize_t r = recvmsg(g_fd, &m, MSG_DONTWAIT);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) g_dead = true;
            break;
        }
        if (r == 0) { g_dead = true; break; }   // the server dropped us (task manager kill, wm gone)
        // fds ride with the first byte of the message that carries them; queue
        // them in order so a data_source.send / keymap handler can claim one.
        for (struct cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
            int nfd = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (int i = 0; i < nfd; i++) {
                int f; memcpy(&f, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                if (g_rx_fd_n < 16) g_rx_fds[g_rx_fd_n++] = f; else close(f);
            }
        }
        g_rx_len += (int)r;
        // a message leaves the buffer before it is handled: a key handler that pastes reads
        // events again from in here (ctrl+v crashed the editor).
        while (g_rx_len >= 8) {
            uint32_t id = rd(g_rx), hw = rd(g_rx + 4);
            int size = (int)(hw >> 16);
            if (size < 8 || size > (int)sizeof(g_rx)) { g_dead = true; break; }
            if (size > g_rx_len) break;
            uint8_t small[512];
            uint8_t* msg = size <= (int)sizeof(small) ? small : (uint8_t*)malloc((size_t)size);
            if (!msg) { g_dead = true; break; }
            memcpy(msg, g_rx, (size_t)size);
            memmove(g_rx, g_rx + size, (size_t)(g_rx_len - size));
            g_rx_len -= size;
            dispatch(id, (uint16_t)(hw & 0xFFFF), msg + 8, size - 8);
            if (msg != small) free(msg);
        }
        if (g_rx_len == 0) {   // no half-read message can still owe an fd
            while (g_rx_fd_n > 0) close(g_rx_fds[--g_rx_fd_n]);
        }
        if (g_rx_len == (int)sizeof(g_rx)) { g_dead = true; break; }
    }
    flush_tx();
}

bool roundtrip() {
    g_synced = false;
    uint32_t cb = new_id(K_CALLBACK_SYNC);
    send_req(1, 0, &cb, 1);   // wl_display.sync
    flush_tx();
    for (int i = 0; i < 400 && !g_synced && !g_dead; i++) {
        struct pollfd p = { g_fd, POLLIN, 0 };
        poll(&p, 1, 25);
        read_events();
    }
    return g_synced;
}

void bind(uint32_t name, const char* iface, uint32_t ver, uint32_t id) {
    uint32_t w[24];
    int k = 0;
    w[k++] = name;
    k += put_str(&w[k], iface);
    w[k++] = ver;
    w[k++] = id;
    send_req(2, 0, w, k);
}

bool connect_display() {
    if (g_fd >= 0) return !g_dead;
    const char* dir = getenv("XDG_RUNTIME_DIR");
    const char* dsp = getenv("WAYLAND_DISPLAY");
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s", dir && dir[0] ? dir : "/system/run/user/1000",
             dsp && dsp[0] ? dsp : "wayland-0");
    g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_fd < 0) return false;
    if (connect(g_fd, (struct sockaddr*)&sa, sizeof(sa)) < 0 && errno != EINPROGRESS) {
        fprintf(stderr, "[kui] cannot reach the compositor at %s\n", sa.sun_path);
        return false;
    }
    g_objs[0] = Obj{ 2, K_REGISTRY, -1, -1 };
    g_next_id = 3;
    uint32_t reg = 2;
    send_req(1, 1, &reg, 1);   // get_registry
    if (!roundtrip() || !g_comp_name || !g_shm_name || !g_wm_name) {
        fprintf(stderr, "[kui] compositor globals missing\n");
        return false;
    }
    g_compositor = new_id(K_COMPOSITOR); bind(g_comp_name, "wl_compositor", 4, g_compositor);
    g_shm = new_id(K_SHM);               bind(g_shm_name, "wl_shm", 1, g_shm);
    g_wmbase = new_id(K_WMBASE);         bind(g_wm_name, "xdg_wm_base", 1, g_wmbase);
    if (g_seat_name) { g_seat = new_id(K_SEAT); bind(g_seat_name, "wl_seat", g_seat_ver < 5 ? g_seat_ver : 5, g_seat); }
    if (g_out_name) { g_output = new_id(K_OUTPUT); bind(g_out_name, "wl_output", 2, g_output); }
    if (g_seat) {
        if (g_ddm_name) {
            g_ddm = new_id(K_DDM);
            bind(g_ddm_name, "wl_data_device_manager", 3, g_ddm);
            g_ddev = new_id(K_DDEV);
            uint32_t a[2] = { g_ddev, g_seat };
            send_req(g_ddm, 1, a, 2);                 // get_data_device
        }
        if (g_pdm_name) {
            g_pdm = new_id(K_PDM);
            bind(g_pdm_name, "zwp_primary_selection_device_manager_v1", 1, g_pdm);
            g_pdev = new_id(K_PDEV);
            uint32_t a[2] = { g_pdev, g_seat };
            send_req(g_pdm, 1, a, 2);                 // get_device
        }
    }
    flush_tx();
    return true;
}

}  // namespace

namespace kui {

// clipboard through wl_data_device / zwp_primary_selection

static void clip_offer_text_mimes(uint32_t source) {
    static const char* mimes[3] = {
        "text/plain;charset=utf-8", "text/plain", "UTF8_STRING"
    };
    for (int i = 0; i < 3; i++) {
        uint32_t w[16];
        int k = put_str(w, mimes[i]);
        send_req(source, 0, w, k);
    }
}

static bool clip_set(bool primary, const char* s) {
    if (!connect_display()) return false;
    if (primary ? (!g_pdm || !g_pdev) : (!g_ddm || !g_ddev)) return false;
    char** own = primary ? &g_primary_own : &g_clip_own;
    char* copy = strdup(s ? s : "");
    if (!copy) return false;
    free(*own);
    *own = copy;
    uint32_t* src = primary ? &g_primary_source : &g_clip_source;
    if (*src) {
        send_req(*src, 1, nullptr, 0);   // destroy the previous source
        obj_drop(*src);
        *src = 0;
    }
    *src = new_id(primary ? K_PSOURCE : K_DSOURCE);
    send_req(primary ? g_pdm : g_ddm, 0, src, 1);   // create_source(new_id)
    clip_offer_text_mimes(*src);
    uint32_t a[2] = { *src, g_clip_serial++ };
    send_req(primary ? g_pdev : g_ddev, primary ? 0 : 1, a, 2);
    flush_tx();
    return true;
}

static const char* clip_get(bool primary) {
    if (!connect_display()) return "";
    read_events();
    uint32_t oid = primary ? g_primary_offer : g_clip_offer;
    KOffer* o = koffer_find(oid);
    const char* mime = koffer_pick_text(o);
    char* own = primary ? g_primary_own : g_clip_own;
    // our own copy is still the selection (another owner sends "cancelled"). the offer kept
    // from before it is stale: asking it pasted nothing.
    if (own) return own;
    if (!mime) return "";
    int fds[2];
    if (pipe(fds) < 0) return "";
    uint32_t w[16];
    int k = put_str(w, mime);
    send_req(oid, primary ? 0 : 1, w, k, fds[1]);   // receive(mime, fd)
    close(fds[1]);

    // its own buffer: read_events below can run a key handler that pastes again
    const int CAP_MAX = 16 * 1024 * 1024;
    int len = 0, cap = 0;
    char* buf = nullptr;
    uint32_t deadline = NowMs() + 1500;   // without progress
    for (;;) {
        int32_t left = (int32_t)(deadline - NowMs());
        if (left < 0) left = 0;
        struct pollfd pf[2];
        pf[0].fd = g_fd;      pf[0].events = POLLIN; pf[0].revents = 0;
        pf[1].fd = fds[0];    pf[1].events = POLLIN; pf[1].revents = 0;
        int r = poll(pf, 2, left);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (len + 4096 >= cap) {
                const int ncap = cap ? cap * 2 : 65536;
                char* nb = ncap <= CAP_MAX ? (char*)realloc(buf, (size_t)ncap) : nullptr;
                if (!nb) break;
                buf = nb; cap = ncap;
            }
            ssize_t n = read(fds[0], buf + len, (size_t)(cap - len - 1));
            if (n > 0) { len += (int)n; deadline = NowMs() + 1500; continue; }
            if (n == 0) break;
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (pf[0].revents & POLLIN) read_events();
    }
    close(fds[0]);
    if (!buf) return "";
    buf[len] = 0;
    free(g_clip_fetch);      // what the last call handed out
    g_clip_fetch = buf;
    return g_clip_fetch;
}

bool Clipboard::SetText(const char* s) { return clip_set(false, s); }
const char* Clipboard::GetText() { return clip_get(false); }
bool Clipboard::HasText() {
    if (!connect_display()) return false;
    read_events();
    if (koffer_pick_text(koffer_find(g_clip_offer))) return true;
    return g_clip_own && g_clip_own[0];
}
void Clipboard::Clear() {
    if (!connect_display()) return;
    uint32_t a[2] = { 0, g_clip_serial++ };
    if (g_ddev) send_req(g_ddev, 1, a, 2);
    flush_tx();
}
bool Clipboard::SetPrimaryText(const char* s) { return clip_set(true, s); }
const char* Clipboard::GetPrimaryText() { return clip_get(true); }
bool Clipboard::HasPrimaryText() {
    if (!connect_display()) return false;
    read_events();
    if (koffer_pick_text(koffer_find(g_primary_offer))) return true;
    return g_primary_own && g_primary_own[0];
}

// what an app adds to the [feel] line: the name of its page, and time spent in named parts of a frame
void FeelPage(const char* page) { strncpy(feel::g_page, page ? page : "", sizeof(feel::g_page) - 1); }
void FeelMoving(bool on) { feel::g_moving = on; }
void FeelPart(int slot, const char* name, uint32_t us) {
    if (slot < 0 || slot >= feel::P_N) return;
    feel::g_part_name[slot] = name; feel::g.part_us[slot] += us;
    if (us > feel::g.part_max[slot]) feel::g.part_max[slot] = us;
}

// kos swap's probe start: it started, found the compositor and says which app it is
static void swap_probe(const WindowSpec& spec) {
    const char* pf = getenv("KUI_PROBE");
    if (!pf || !connect_display()) return;
    int fd = open(pf, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { if (spec.app_id && write(fd, spec.app_id, strlen(spec.app_id)) < 0) {} close(fd); }
    _exit(42);
}

Window* OpenWindow(const WindowSpec& spec, AppHandler* h) {
    if (!h) return nullptr;
    FontsLoad();
    if (!connect_display()) { delete h; return nullptr; }
    swap_probe(spec);
    Window::Impl* s = nullptr;
    for (int i = 0; i < MAXW; i++) if (!g_win[i].used) { s = &g_win[i]; s->idx = i; break; }
    if (!s) { delete h; return nullptr; }
    int idx = s->idx;
    memset(s, 0, sizeof(*s));
    s->idx = idx;
    s->used = true;
    s->cur = -1;
    s->buf[0].fd = s->buf[1].fd = -1;
    s->w = spec.w > 0 ? spec.w : 320;
    s->h = spec.h > 0 ? spec.h : 240;
    if (spec.app_id) { strncpy(s->app_id, spec.app_id, sizeof(s->app_id) - 1); }
    s->pub.handler = h;
    s->pub.user = nullptr;
    s->pub.impl = s;
    s->surface = new_id(K_SURFACE, idx);
    send_req(g_compositor, 0, &s->surface, 1);                              // create_surface
    s->xsurf = new_id(K_XDGSURF, idx);
    uint32_t xa[2] = { s->xsurf, s->surface };
    send_req(g_wmbase, 2, xa, 2);                                           // get_xdg_surface
    s->toplevel = new_id(K_TOPLEVEL, idx);
    send_req(s->xsurf, 1, &s->toplevel, 1);                                 // get_toplevel
    uint32_t w[32];
    if (spec.app_id) { int k = put_str(w, spec.app_id); send_req(s->toplevel, 3, w, k); }   // set_app_id
    strncpy(s->title, spec.title ? spec.title : "", sizeof(s->title) - 1);
    if (spec.title)  { int k = put_str(w, spec.title);  send_req(s->toplevel, 2, w, k); }   // set_title
    send_req(s->surface, 6, nullptr, 0);                                    // initial commit
    flush_tx();
    h->OnCreate(s->pub);
    return &s->pub;
}

void Window::SetDarkBody(bool on) {
    if (on == impl->dark_body || !impl->app_id[0]) return;
    impl->dark_body = on;
    char id[32];
    uint32_t w[16];
    strncpy(id, impl->app_id, sizeof(id) - 1); id[sizeof(id) - 1] = 0;
    if (on) strncat(id, ".dark", sizeof(id) - strlen(id) - 1);
    int k = put_str(w, id);
    send_req(impl->toplevel, 3, w, k);   // set_app_id
}
void Window::SetTitle(const char* t) {
    uint32_t w[40];
    char b[150];
    strncpy(b, t ? t : "", sizeof(b) - 1); b[sizeof(b) - 1] = 0;
    strncpy(impl->title, b, sizeof(impl->title) - 1);
    int k = put_str(w, b);
    send_req(impl->toplevel, 2, w, k);
    flush_tx();
}
void Window::Resize(int w, int h) {
    if (w <= 0 || h <= 0 || (w == impl->w && h == impl->h)) return;
    impl->w = w; impl->h = h; impl->cur = -1;
    Event e; ev_init(e, EventType::Resize); e.w = w; e.h = h;
    deliver(impl, e);
    damage_all(impl);
}
void Window::Move(int x, int y) { (void)x; (void)y; }
void Window::SetMaximized(bool on) { send_req(impl->toplevel, on ? 9 : 10, nullptr, 0); flush_tx(); }
void Window::SetFullscreen(bool on) {
    if (on) { uint32_t out = 0; send_req(impl->toplevel, 11, &out, 1); }
    else send_req(impl->toplevel, 12, nullptr, 0);
    flush_tx();
}
bool Window::Fullscreen() const { return impl->fullscreen; }
Rect Window::Frame() const { return Rect{ -1, -1, impl->w, impl->h }; }   // xdg hides the position
bool Window::Maximized() const { return impl->maximized; }
bool Window::Minimized() const { return false; }   // xdg never reports it
void Window::Raise() {}
void Window::Close() { win_destroy(impl); }
void Window::SetBackground(Color c) { (void)c; }   // the app paints its whole content
Size Window::ContentSize() const { return Size{ impl->w, impl->h }; }
bool Window::Focused() const { return impl->focused; }
void Window::Invalidate() { damage_all(impl); }
// for an app that draws its whole window in OnFrame through Canvas (or the raster calls) alone
void DrawDiff(Window& w, bool on) { w.impl->diff = on; }
void Window::Invalidate(const Rect& r) { damage(impl, r.x, r.y, r.w, r.h); }
void Window::RequestFrameAt(uint32_t ms) {
    if (ms == 0) ms = 1;
    if (impl->frame_at == 0 || (int32_t)(ms - impl->frame_at) < 0) impl->frame_at = ms;
}
// the server answers frame callbacks at commit, so pace animation frames to ~60 hz here
// a window that paints only the difference takes the next refresh instead: the callback comes with it now
void Window::RequestAnimationFrame() {
    if (impl->diff && !(kui_flags() & KF_NODIFF)) damage_all(impl);
    else RequestFrameAt(NowMs() + 16);
}
void Window::SetBadge(int count) { (void)count; }
void Window::Notify(int kind, const char* title, const char* body) {
    // No ring-3 kui app has a generic way back into the kernel to post a toast: the Wayland request
    // set has no notification request, and the settings service socket is settings-only (no nt.post
    // action).
    fprintf(stderr, "[kui] notify %d %s: %s\n", kind, title ? title : "", body ? body : "");
}

Size ScreenSize(Window* w) { (void)w; return Size{ g_screen_w, g_screen_h }; }

Rect WorkArea(Window* w) {
    (void)w;   // the wl_output mode until a kurono protocol event reports the panel and dock
    return Rect{ 0, 0, g_screen_w, g_screen_h };
}

int StartTimer(Window* w, uint32_t interval_ms, bool repeat) {
    if (!w || !w->impl) return 0;
    for (int i = 0; i < 32; i++) {
        if (g_timers[i].used) continue;
        Timer1& t = g_timers[i];
        t.used = true; t.id = g_timer_next++; t.win = w->impl->idx;
        t.interval = interval_ms ? interval_ms : 1; t.next = NowMs() + t.interval; t.repeat = repeat;
        return t.id;
    }
    return 0;
}
void StopTimer(int id) { for (int i = 0; i < 32; i++) if (g_timers[i].used && g_timers[i].id == id) g_timers[i].used = false; }

bool KeyHeld(int key) {
    if (key == K_SHIFT) return g_keys[42] || g_keys[54];
    if (key == K_CTRL)  return g_keys[29] || g_keys[97];
    if (key == K_ALT)   return g_keys[56] || g_keys[100];
    if (key == K_SUPER) return g_keys[125] || g_keys[126];
    for (uint32_t c = 0; c < 256; c++) {
        if (!g_keys[c]) continue;
        int k = special_of(c, false);
        if (!k && c < sizeof(kPlain) - 1) k = (unsigned char)kPlain[c];
        if (k == key || (key >= 'A' && key <= 'Z' && k == key + 32)) return true;
    }
    return false;
}
uint8_t ModsHeld() { return g_mods & 0x0F; }

void Quit(int code) { g_exit = code; g_quit = true; }

bool WatchFd(int fd, bool on) { return on ? watch_add(fd) : (watch_del(fd), true); }

// a periodic status line while a window paces itself with frame callbacks. it reports
// loop passes, frames committed, poll lateness and callbacks given up, to tell a late
// wakeup from a client that stopped drawing.
extern "C" char* __progname;
struct LoopStat { uint32_t t0, passes, renders, late_max, late_n, cb_drops; bool paced; };
LoopStat g_ls = {};
void loopstat_tick(uint32_t now) {
    if (!g_ls.t0) { g_ls.t0 = now; return; }
    if ((uint32_t)(now - g_ls.t0) < 10000u) return;
    if (g_ls.paced)
        fprintf(stderr, "[kuiloop] %s 10s: passes=%u frames=%u poll_late_max_ms=%u late20=%u cb_drops=%u\n",
                __progname ? __progname : "?", g_ls.passes, g_ls.renders, g_ls.late_max, g_ls.late_n, g_ls.cb_drops);
    g_ls = LoopStat{};
    g_ls.t0 = now;
}

int RunLoop() {
    while (!g_quit && !g_dead) {
        uint32_t now = NowMs();
        int live = 0;
        g_ls.passes++;
        loopstat_tick(now);
        bool emoji_pending = false;       // pictures that arrived since the last pass
        if (EmojiTick(&emoji_pending))
            for (int i = 0; i < MAXW; i++) if (g_win[i].used) {
                // the same text looks different now: a diffing window must not compare against
                // the frame with the empty places
                if (g_win[i].diff) g_win[i].cur = -1;
                damage_all(&g_win[i]);
            }
        // timers and frame deadlines that are due
        for (int i = 0; i < 32; i++) {
            Timer1& t = g_timers[i];
            if (!t.used || (int32_t)(now - t.next) < 0) continue;
            int id = t.id, wi = t.win;
            if (t.repeat) t.next = now + t.interval; else t.used = false;
            Event e; ev_init(e, EventType::Timer); e.timer_id = id;
            deliver(&g_win[wi], e);
        }
        for (int i = 0; i < MAXW; i++) {
            Window::Impl* s = &g_win[i];
            if (!s->used) continue;
            live++;
            if (s->frame_at && (int32_t)(now - s->frame_at) >= 0) { s->frame_at = 0; damage_all(s); }
            if (s->frame_cb && now - s->frame_ms > 250) { s->frame_cb = 0; g_ls.cb_drops++; }   // a dropped callback
            uint64_t k0 = feel_us();
            swap_restore(s);
            s->pub.handler->OnTick(s->pub, now);
            if (k0) { uint32_t d = (uint32_t)(feel_us() - k0); if (d > feel::g.tick_max) feel::g.tick_max = d; if (!i) feel::Print(__progname ? __progname : "?", k0, s->w, s->h); }
            if (s->frame_at) g_ls.paced = true;
            uint32_t fms = s->frame_ms;
            if (s->used) render(s);
            if (s->used && s->frame_ms != fms) g_ls.renders++;   // render() committed a frame
        }
        if (!live) break;
        // sleep until the socket talks or the next deadline
        int timeout = -1;
        for (int i = 0; i < 32; i++) {
            if (!g_timers[i].used) continue;
            int32_t d = (int32_t)(g_timers[i].next - now);
            if (d < 0) d = 0;
            if (timeout < 0 || d < timeout) timeout = d;
        }
        for (int i = 0; i < MAXW; i++) {
            Window::Impl* s = &g_win[i];
            if (!s->used) continue;
            if (s->frame_cb && s->dirty) {
                int32_t d = (int32_t)(s->frame_ms + 251 - now);
                if (d < 0) d = 0;
                if (timeout < 0 || d < timeout) timeout = d;
            }
            if (s->frame_at) {
                int32_t d = (int32_t)(s->frame_at - now);
                if (d < 0) d = 0;
                if (timeout < 0 || d < timeout) timeout = d;
            }
        }
        // never block forever: in kurono's old scheduler mode a single-threaded poller on the bsp waits
        // INSIDE the kernel and only sees a pending SIGKILL (task manager's End Task) when the syscall
        // returns. 200 ms bounds that, and costs one empty loop pass per tick.
        if (timeout < 0 || timeout > 200) timeout = 200;
        if (emoji_pending && timeout > 8) timeout = 8;
        flush_tx();
        struct pollfd pfds[1 + MAXWATCH];
        int nfds = 1;
        pfds[0].fd = g_fd; pfds[0].events = POLLIN; pfds[0].revents = 0;
        for (int i = 0; i < MAXWATCH; i++) {
            if (g_watch[i] < 0) continue;
            pfds[nfds].fd = g_watch[i]; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
            nfds++;
        }
        uint32_t pt0 = NowMs();
        int r = poll(pfds, (nfds_t)nfds, timeout);
        if (r == 0) {   // a pure timeout: how far past it did we wake
            uint32_t el = NowMs() - pt0;
            uint32_t late = el > (uint32_t)timeout ? el - (uint32_t)timeout : 0;
            if (late > g_ls.late_max) g_ls.late_max = late;
            if (late > 20) g_ls.late_n++;
        }
        if (r < 0 && errno != EINTR) break;
        if (r > 0) {
            if (pfds[0].revents & (POLLERR | POLLNVAL)) break;
            if (pfds[0].revents & POLLIN) {
                uint64_t k0 = feel_us();
                read_events();
                if (k0) { uint32_t d = (uint32_t)(feel_us() - k0); if (d > feel::g.turn_max) feel::g.turn_max = d; }
            }
            // a watched fd waking us is enough: the next pass runs OnTick, which drains it
        }
    }
    for (int i = 0; i < MAXW; i++) if (g_win[i].used) win_destroy(&g_win[i]);
    if (g_fd >= 0) close(g_fd);
    return g_exit;
}

int Run(const WindowSpec& spec, AppFactory make) {
    if (!make) return 1;
    swap_probe(spec);   // before any of the app's own code
    if (!OpenWindow(spec, make())) return 1;
    return RunLoop();
}

}  // namespace kui

extern "C" uint64_t kui_r3_done_us() { return g_done_us; }
extern "C" uint64_t kui_r3_now_us() { return kui_soft_us(); }
// the time the frame being drawn is for, one call a frame: the frame callbacks counted in whole refreshes. the moment a
// frame is drawn varies by a millisecond, the moment it is shown does not.
extern "C" uint64_t kui_r3_frame_us() {
    static double est;
    const double p = (double)feel::g_period, now = (double)kui_soft_us();
    double ref = (double)g_done_soft;
    if (ref <= 0 || now - ref > p * 2 || est <= 0 || now - est > p * 12 || est - now > p * 2) { est = now; return (uint64_t)est; }
    double k = (ref - est) / p;
    int n = (int)(k + 0.5); if (n < 1) n = 1;
    est += n * p;
    est += (ref - est) * 0.05;
    return (uint64_t)est;
}

// end of file.
