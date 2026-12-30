// kwl-proxy: the alpine guest's wayland display, bridged to kurono's own
// compositor. guest apps connect to $XDG_RUNTIME_DIR/wayland-0 here; each
// client's wire protocol is relayed over /dev/hvc2 (a virtio console) to the
// kurono host, where it becomes a native kurono wayland client.
//
// the proxy parses just enough of the protocol to:
//  - move shm pools: pool fds are mlocked here and every wl_surface.commit of
//    an attached buffer sends that buffer's guest page frame numbers (from
//    /proc/self/pagemap), so the host copies the pixels straight out of guest
//    ram. needs root (pagemap pfns) and vm.compact_unevictable_allowed=0.
//  - turn host -> client fds (the keymap) into memfds.
//  - hide globals it cannot bridge (zwp_linux_dmabuf_v1), drop clipboard
//    receive requests (no host clipboard path yet).
//
// frames on hvc2, both directions: { u8 type, u8 nfd, u16 cid, u32 len } + len
// bytes, little endian. see virt/wlbridge.cpp on the kurono side.
//
// build: musl-gcc -static -O2 -Wall -o kwl-proxy kwl-proxy.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

enum { T_HELLO = 1, T_OPEN = 2, T_CLOSE = 3, T_DATA = 4, T_POOL = 5, T_SYNC = 6,
       T_RESIZE = 7, T_FREE = 8, T_BLOB = 9, T_HELLO_ACK = 10,
       T_CLIP_PULL = 11, T_CLIP_DATA = 12, T_CLIP_CHUNK = 13, T_CLIP_END = 14,
       T_CLIP_GET = 15, T_CLIP_RESULT = 16 };

enum { O_NONE = 0, O_OTHER, O_DISPLAY, O_REGISTRY, O_COMPOSITOR, O_SHM, O_POOL, O_BUFFER,
       O_SURFACE, O_DDM, O_DDEV, O_DOFFER, O_XDGWM, O_SUBCOMP, O_KDEDECO_MGR, O_KDEDECO,
       O_DSOURCE, O_PDM, O_PDEV, O_PSOURCE, O_POFFER };

// org_kde_kwin_server_decoration_manager, served by the proxy itself: gtk3 only
// drops its own client-side title bar when this global says "server", and
// kurono always draws a title bar. the compositor never sees these objects
#define KDEDECO_NAME 0xfff00001u
static const char KDEDECO_IFACE[] = "org_kde_kwin_server_decoration_manager";

#define MAXC      32
#define MAXPOOL   128
#define MAXBUF    1024
#define MAXSURF   512
#define IDS       65536           // client-side object ids tracked directly
#define SIDS      8192            // server-side ids (0xff000000 + n)
#define CBUF      (256 * 1024)
#define MAXFDQ    64
#define MAXPULL   16
#define MAXGETW   16
#define CLIP_CHUNK (16 * 1024)

struct pool { uint32_t id; int fd; uint8_t *map; size_t size; int nbuf; int dead; int used; };
struct buf  { uint32_t id, pool, off, len, q; int used; };   // pool: slot index; q: the synthetic pool the compositor sees
struct surf { uint32_t id, pending; int used, role; };   // pending: buffer id, 0 none, ~0 null attach

struct client {
    int used, fd;
    uint16_t cid;
    uint8_t *types, *stypes;
    uint8_t c2s[CBUF]; int c2s_len;
    int fdq[MAXFDQ]; int nfdq;
    uint8_t s2c[CBUF]; int s2c_len;
    int blob[16]; int nblob;
    uint8_t pend[CBUF]; int pend_len;
    struct pool pools[MAXPOOL];
    struct buf bufs[MAXBUF];
    struct surf surfs[MAXSURF];
    uint32_t shm_id;                 // the client's wl_shm, for synthesized create_pool
};

// a host wl_data_source.send was replaced by T_CLIP_PULL: synthesize the event
// for the guest client with a pipe fd and stream what it writes back.
struct pull {
    int used;
    uint16_t cid;
    uint32_t xid;
    int fd;
    char mime[64];
    int sent_begin;
};
// a guest data_offer.receive: the fd is held here until the host streams the
// payload back in T_CLIP_CHUNK frames.
struct getw {
    int used;
    uint16_t cid;
    uint32_t xid;
    int fd;
    uint8_t* buf;
    int len, off;
    int done;
};
static struct pull pulls[MAXPULL];
static struct getw getws[MAXGETW];
static uint32_t next_clip_xid = 1;

static struct client *cl[MAXC];
static int hvc = -1, lsock = -1, pagemap = -1;
static uint16_t next_cid = 1;
// synthetic wl_shm_pool ids, from the top of the client id range down; the
// client allocates its own ids from 2 upward, so the two never meet
static uint32_t next_q = 0xfeffffffu;
#define IS_Q(id) ((id) >= 0xf0000000u && (id) < 0xff000000u)
static int verbose = 0;
static char sock_path[108];

static void logm(const char *m) { if (verbose) fprintf(stderr, "kwl-proxy: %s\n", m); }
static void logd(const char *m, long a, long b) { if (verbose) fprintf(stderr, "kwl-proxy: %s %ld %ld\n", m, a, b); }

// host channel

static void wr_all(const void *p, size_t n) {
    const uint8_t *b = p;
    while (n) {
        ssize_t k = write(hvc, b, n);
        if (k < 0) { if (errno == EINTR || errno == EAGAIN) { if (errno == EAGAIN) usleep(200); continue; } perror("hvc write"); exit(1); }
        b += k; n -= (size_t)k;
    }
}

static int send_client(struct client *c, const uint8_t *b, int n);
static void clip_drop_client(uint16_t cid);

static void frame(uint8_t type, uint8_t nfd, uint16_t cid, const void *a, uint32_t alen, const void *b, uint32_t blen) {
    uint8_t h[8];
    uint32_t len = alen + blen;
    h[0] = type; h[1] = nfd; h[2] = cid & 0xff; h[3] = cid >> 8;
    h[4] = len; h[5] = len >> 8; h[6] = len >> 16; h[7] = len >> 24;
    wr_all(h, 8);
    if (alen) wr_all(a, alen);
    if (blen) wr_all(b, blen);
}

static void flush_pend(struct client *c) {
    if (!c->pend_len) return;
    frame(T_DATA, 0, c->cid, c->pend, c->pend_len, 0, 0);
    c->pend_len = 0;
}

static void add_pend(struct client *c, const uint8_t *m, int n) {
    if (c->pend_len + n > (int)sizeof(c->pend) || c->pend_len + n > 32768) flush_pend(c);
    memcpy(c->pend + c->pend_len, m, n);
    c->pend_len += n;
}

// objects

static int get_type(struct client *c, uint32_t id) {
    if (id < IDS) return c->types[id];
    if (id >= 0xff000000u && id - 0xff000000u < SIDS) return c->stypes[id - 0xff000000u];
    return O_NONE;
}
static void set_type(struct client *c, uint32_t id, int t) {
    if (id < IDS) c->types[id] = (uint8_t)t;
    else if (id >= 0xff000000u && id - 0xff000000u < SIDS) c->stypes[id - 0xff000000u] = (uint8_t)t;
}

// live pools only: a destroyed pool lives on while it has buffers, and the
// client reuses its id at once
static struct pool *find_pool(struct client *c, uint32_t id) {
    for (int i = 0; i < MAXPOOL; i++) if (c->pools[i].used && !c->pools[i].dead && c->pools[i].id == id) return &c->pools[i];
    return 0;
}
static struct buf *find_buf(struct client *c, uint32_t id) {
    for (int i = 0; i < MAXBUF; i++) if (c->bufs[i].used && c->bufs[i].id == id) return &c->bufs[i];
    return 0;
}
static struct surf *find_surf(struct client *c, uint32_t id, int create) {
    struct surf *fr = 0;
    for (int i = 0; i < MAXSURF; i++) {
        if (c->surfs[i].used && c->surfs[i].id == id) return &c->surfs[i];
        if (!c->surfs[i].used && !fr) fr = &c->surfs[i];
    }
    if (!create || !fr) return 0;
    fr->used = 1; fr->id = id; fr->pending = 0; fr->role = 0;
    return fr;
}

static void pool_release(struct client *c, struct pool *p, int tell) {
    (void)c; (void)tell;
    if (!p->used) return;
    if (p->map) munmap(p->map, p->size);
    if (p->fd >= 0) close(p->fd);
    memset(p, 0, sizeof(*p));
    p->fd = -1;
}

static void pool_maybe_free(struct client *c, struct pool *p) {
    if (p && p->dead && p->nbuf <= 0) pool_release(c, p, 1);
}

// the client's pool is only mapped here (it can be a huge sparse memfd: foot
// scrolls inside a 512 mb one); each buffer's own bytes are mlocked while the
// buffer lives
static int pool_map(struct pool *p, size_t size) {
    void *m = mmap(0, size, PROT_READ, MAP_SHARED, p->fd, 0);
    if (m == MAP_FAILED) return -1;
    p->map = m; p->size = size;
    return 0;
}

static void lock_range(struct pool *p, uint32_t off, uint32_t len, int on) {
    if (!p->map || off >= p->size || !len) return;
    if (len > p->size - off) len = (uint32_t)(p->size - off);
    uintptr_t a = ((uintptr_t)p->map + off) & ~(uintptr_t)4095;
    uintptr_t e = ((uintptr_t)p->map + off + len + 4095) & ~(uintptr_t)4095;
    if (on) { if (mlock((void *)a, e - a) < 0) logm("mlock failed (not root?)"); }
    else munlock((void *)a, e - a);
}

static void put_msg(uint8_t *m, uint32_t id, uint32_t op, uint32_t size) {
    uint32_t w = (size << 16) | op;
    memcpy(m, &id, 4); memcpy(m + 4, &w, 4);
}

// pfns of the pages holding [off, off+len) of the client's pool, read fresh
// each commit; the host copies them into synthetic pool q from offset 0
static void send_sync(struct client *c, struct pool *p, uint32_t q, uint32_t off, uint32_t len) {
    if (!p->map || off >= p->size) return;
    if (len > p->size - off) len = (uint32_t)(p->size - off);
    if (!len) return;
    uint32_t first = off >> 12, last = (off + len - 1) >> 12;
    uint32_t n = last - first + 1;
    static uint64_t ent[65536];
    if (n > 65536) n = 65536;
    uintptr_t va = (uintptr_t)p->map + ((uintptr_t)first << 12);
    ssize_t r = pread(pagemap, ent, (size_t)n * 8, (off_t)(va >> 12) * 8);
    if (r != (ssize_t)n * 8) memset(ent, 0, (size_t)n * 8);
    for (uint32_t i = 0; i < n; i++) {
        if (!(ent[i] >> 63)) {           // not resident (punched hole): fault it in, read again
            volatile uint8_t t = p->map[(size_t)(first + i) << 12]; (void)t;
            uint64_t e = 0;
            if (pread(pagemap, &e, 8, (off_t)((va >> 12) + i) * 8) == 8) ent[i] = e;
        }
        ent[i] = (ent[i] >> 63) ? (ent[i] & ((1ULL << 55) - 1)) : (~0ULL >> 12);
    }
    uint32_t v[5] = { q, 0, len, off & 4095u, n };
    frame(T_SYNC, 0, c->cid, v, 20, ent, n * 8);
}

// clients

static void drop_client(int i, int tell) {
    struct client *c = cl[i];
    if (!c) return;
    if (tell) frame(T_CLOSE, 0, c->cid, 0, 0, 0, 0);
    clip_drop_client(c->cid);
    close(c->fd);
    for (int k = 0; k < c->nfdq; k++) close(c->fdq[k]);
    for (int k = 0; k < c->nblob; k++) close(c->blob[k]);
    for (int k = 0; k < MAXPOOL; k++) pool_release(c, &c->pools[k], 0);
    free(c->types); free(c->stypes);
    free(c);
    cl[i] = 0;
}

static int pop_fd(struct client *c) {
    if (!c->nfdq) return -1;
    int fd = c->fdq[0];
    memmove(c->fdq, c->fdq + 1, (size_t)(c->nfdq - 1) * sizeof(int));
    c->nfdq--;
    return fd;
}

static inline uint32_t g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void put_event(struct client *c, uint32_t id, uint32_t op, const uint32_t *args, int nargs) {
    uint8_t e[64];
    int size = 8 + nargs * 4;
    put_msg(e, id, op, (uint32_t)size);
    if (nargs) memcpy(e + 8, args, (size_t)nargs * 4);
    send_client(c, e, size);
}

static void kdedeco_global(struct client *c, uint32_t registry) {
    uint8_t e[96];
    uint32_t sl = (uint32_t)sizeof(KDEDECO_IFACE);            // includes the nul
    uint32_t pad = (sl + 3) & ~3u;
    uint32_t size = 8 + 4 + 4 + pad + 4;
    memset(e, 0, sizeof(e));
    put_msg(e, registry, 0, size);                            // wl_registry.global
    uint32_t name = KDEDECO_NAME, ver = 1;
    memcpy(e + 8, &name, 4);
    memcpy(e + 12, &sl, 4);
    memcpy(e + 16, KDEDECO_IFACE, sl);
    memcpy(e + 16 + pad, &ver, 4);
    send_client(c, e, (int)size);
}

static void delete_id(struct client *c, uint32_t id) {
    uint32_t a = id;
    put_event(c, 1, 1, &a, 1);                                // wl_display.delete_id
}

// a guest wl_data_offer.receive: park the fd and ask the host for the payload.
// used for both the tracked offer types and the server-id fallback.
static int clip_offer_recv(struct client *c, uint32_t id, const uint8_t *a, int alen) {
    int fd = pop_fd(c);
    if (fd < 0 || alen < 4) { if (fd >= 0) close(fd); return 1; }
    uint32_t sl = g32(a);
    if (sl == 0 || sl > (uint32_t)alen - 4 || sl >= 64) { close(fd); return 1; }
    uint32_t xid = next_clip_xid++;
    uint8_t b[80];
    memcpy(b, &xid, 4);
    memcpy(b + 4, &id, 4);
    memcpy(b + 8, &sl, 4);
    memcpy(b + 12, a + 4, sl);          // include the nul, host parses a wayland string
    struct getw *g = 0;
    for (int i = 0; i < MAXGETW; i++) if (!getws[i].used) { g = &getws[i]; break; }
    if (!g) { close(fd); return 1; }
    g->used = 1; g->cid = c->cid; g->xid = xid; g->fd = fd;
    g->buf = 0; g->len = g->off = 0; g->done = 0;
    frame(T_CLIP_GET, 0, c->cid, b, 12 + sl, 0, 0);
    return 1;
}

// one complete client -> server message
static int c2s_msg(struct client *c, const uint8_t *m, int size) {
    uint32_t id = g32(m), op = g32(m + 4) & 0xffff;
    const uint8_t *a = m + 8;
    int alen = size - 8;
    int t = get_type(c, id);
    // server-allocated objects are data offers; if the type table lost the
    // entry, still treat receive as a clipboard read instead of forwarding it
    // without its fd.
    if (id >= 0xff000000u && t != O_DOFFER && t != O_POFFER) {
        if (op == 1) return clip_offer_recv(c, id, a, alen);
        if (op == 0) return clip_offer_recv(c, id, a, alen);
    }
    switch (t) {
    case O_KDEDECO_MGR:                         // local only
        if (op == 0 && alen >= 8) {             // create(new_id, surface)
            uint32_t did = g32(a), mode = 2;    // 2 = server
            set_type(c, did, O_KDEDECO);
            put_event(c, did, 0, &mode, 1);     // org_kde_kwin_server_decoration.mode
        }
        return 1;
    case O_KDEDECO:                             // local only
        if (op == 0) { set_type(c, id, O_NONE); delete_id(c, id); }   // release
        else if (op == 1) { uint32_t mode = 2; put_event(c, id, 0, &mode, 1); }   // request_mode: always server
        return 1;
    case O_DISPLAY:
        if (op == 1 && alen >= 4) {
            set_type(c, g32(a), O_REGISTRY);
            add_pend(c, m, size);
            flush_pend(c);
            kdedeco_global(c, g32(a));
            return 1;
        }
        else if (op == 0 && alen >= 4) set_type(c, g32(a), O_OTHER);
        break;
    case O_REGISTRY:
        if (op == 0 && alen >= 8 && g32(a) == KDEDECO_NAME) {   // our own global
            uint32_t sl = g32(a + 4), pad = (sl + 3) & ~3u;
            if (8 + pad + 8 <= (uint32_t)alen) {
                uint32_t nid = g32(a + 8 + pad + 4), mode = 2;
                set_type(c, nid, O_KDEDECO_MGR);
                put_event(c, nid, 0, &mode, 1);   // default_mode(server)
            }
            return 1;
        }
        if (op == 0 && alen >= 8) {             // bind(name, iface str, version, new_id)
            uint32_t sl = g32(a + 4);
            uint32_t pad = (sl + 3) & ~3u;
            if (8 + pad + 8 <= (uint32_t)alen) {
                const char *iface = (const char *)(a + 8);
                uint32_t nid = g32(a + 8 + pad + 4);
                int nt = O_OTHER;
                if (!strncmp(iface, "wl_compositor", sl)) nt = O_COMPOSITOR;
                else if (!strncmp(iface, "wl_shm", sl)) nt = O_SHM;
                else if (!strncmp(iface, "wl_data_device_manager", sl)) nt = O_DDM;
                else if (!strncmp(iface, "zwp_primary_selection_device_manager_v1", sl)) nt = O_PDM;
                else if (!strncmp(iface, "xdg_wm_base", sl)) nt = O_XDGWM;
                else if (!strncmp(iface, "wl_subcompositor", sl)) nt = O_SUBCOMP;
                set_type(c, nid, nt);
            }
        }
        break;
    case O_COMPOSITOR:
        if (op == 0 && alen >= 4) { set_type(c, g32(a), O_SURFACE); find_surf(c, g32(a), 1); }
        else if (op == 1 && alen >= 4) set_type(c, g32(a), O_OTHER);
        break;
    case O_SHM:
        if (op == 0 && alen >= 8) {             // create_pool(new_id, fd, size): kept here
            int fd = pop_fd(c);
            uint32_t pid = g32(a), psize = g32(a + 4);
            struct pool *p = 0;
            for (int i = 0; i < MAXPOOL; i++) if (!c->pools[i].used) { p = &c->pools[i]; break; }
            if (fd < 0 || !p) { if (fd >= 0) close(fd); logm("create_pool without fd / too many pools"); return -1; }
            struct stat st;
            if (fstat(fd, &st) < 0 || (uint64_t)st.st_size < psize) { close(fd); logm("pool larger than its fd"); return -1; }
            memset(p, 0, sizeof(*p));
            p->used = 1; p->id = pid; p->fd = fd;
            if (pool_map(p, psize) < 0) { logm("pool mmap failed"); return -1; }
            set_type(c, pid, O_POOL);
            if (!c->shm_id) c->shm_id = id;
            return 1;
        }
        break;
    case O_POOL: {
        struct pool *p = find_pool(c, id);
        if (op == 0 && alen >= 24 && p) {       // create_buffer(new_id, offset, w, h, stride, fmt)
            uint32_t bid = g32(a), off = g32(a + 4), h = g32(a + 12), stride = g32(a + 16);
            uint64_t len64 = (uint64_t)stride * h;
            if (!len64 || len64 > (128u << 20) || off > p->size || len64 > p->size - off) { logd("bad create_buffer", off, (long)len64); return -1; }
            struct buf *b = find_buf(c, bid);
            if (b) { logm("buffer id reused while live"); return -1; }
            for (int i = 0; !b && i < MAXBUF; i++) if (!c->bufs[i].used) b = &c->bufs[i];
            if (!b || !c->shm_id) { logm("too many buffers"); return -1; }
            uint32_t q = next_q--;
            if (next_q < 0xf0000000u) next_q = 0xfeffffffu;
            b->used = 1; b->id = bid; b->pool = (uint32_t)(p - c->pools); b->off = off; b->len = (uint32_t)len64; b->q = q;
            p->nbuf++;
            lock_range(p, off, b->len, 1);
            set_type(c, bid, O_BUFFER);
            // the compositor gets a pool of exactly this buffer: create_pool(q, fd, len)
            // on the client's wl_shm, then create_buffer at offset 0 of it
            flush_pend(c);
            uint8_t cp[16];
            put_msg(cp, c->shm_id, 0, 16);
            memcpy(cp + 8, &q, 4); memcpy(cp + 12, &b->len, 4);
            uint32_t v[2] = { q, b->len };
            frame(T_POOL, 0, c->cid, v, 8, 0, 0);
            frame(T_DATA, 1, c->cid, cp, 16, 0, 0);
            uint8_t cb[32];
            memcpy(cb, m, 32);
            put_msg(cb, q, 0, 32);
            uint32_t zero = 0;
            memcpy(cb + 12, &zero, 4);
            add_pend(c, cb, 32);
            return 1;
        } else if (op == 1) {                   // destroy: local only, tell the client the id is free
            if (p) { p->dead = 1; pool_maybe_free(c, p); }
            set_type(c, id, O_NONE);
            uint8_t d[12];
            put_msg(d, 1, 1, 12);
            memcpy(d + 8, &id, 4);
            send_client(c, d, 12);
            return 1;
        } else if (op == 2 && alen >= 4 && p) { // resize: remap here only
            uint32_t ns = g32(a);
            if (ns > p->size) {
                uint32_t pi = (uint32_t)(p - c->pools);
                struct stat st;
                if (fstat(p->fd, &st) < 0 || (uint64_t)st.st_size < ns) { logm("resize past the end of the fd"); return -1; }
                for (int i = 0; i < MAXBUF; i++) if (c->bufs[i].used && c->bufs[i].pool == pi) lock_range(p, c->bufs[i].off, c->bufs[i].len, 0);
                munmap(p->map, p->size); p->map = 0;
                if (pool_map(p, ns) < 0) { logm("pool remap failed"); return -1; }
                for (int i = 0; i < MAXBUF; i++) if (c->bufs[i].used && c->bufs[i].pool == pi) lock_range(p, c->bufs[i].off, c->bufs[i].len, 1);
            }
            return 1;
        }
        return 1;
    }
    case O_BUFFER:
        if (op == 0) {                          // destroy, then its synthetic pool
            struct buf *b = find_buf(c, id);
            add_pend(c, m, size);
            set_type(c, id, O_NONE);
            if (b) {
                struct pool *p = (b->pool < MAXPOOL && c->pools[b->pool].used) ? &c->pools[b->pool] : 0;
                uint8_t d[8];
                put_msg(d, b->q, 1, 8);
                add_pend(c, d, 8);
                flush_pend(c);
                frame(T_FREE, 0, c->cid, &b->q, 4, 0, 0);
                b->used = 0;
                if (p) { lock_range(p, b->off, b->len, 0); p->nbuf--; pool_maybe_free(c, p); }
            }
            return 1;
        }
        break;
    case O_SURFACE: {
        struct surf *s = find_surf(c, id, 1);
        // a surface with no role (a client-side cursor, a drag icon) is never
        // shown: kurono's compositor would map it as a window of its own and
        // hand it the keyboard. kurono draws its own pointer instead
        if (s && !s->role && (op == 1 || op == 2 || op == 6 || op == 9 || op == 10)) return 1;
        if (op == 0) { if (s) s->used = 0; set_type(c, id, O_NONE); }
        else if (op == 1 && alen >= 4 && s) s->pending = g32(a) ? g32(a) : 0xffffffffu;
        else if (op == 6 && s) {                // commit: pixels first
            if (s->pending && s->pending != 0xffffffffu) {
                struct buf *b = find_buf(c, s->pending);
                struct pool *p = (b && b->pool < MAXPOOL && c->pools[b->pool].used) ? &c->pools[b->pool] : 0;
                if (b && p) send_sync(c, p, b->q, b->off, b->len);
            }
            s->pending = 0;
        }
        break;
    }
    case O_XDGWM:                               // get_xdg_surface(new_id, surface)
        if (op == 2 && alen >= 8) { struct surf *sf = find_surf(c, g32(a + 4), 0); if (sf) sf->role = 1; set_type(c, g32(a), O_OTHER); }
        else if (op == 1 && alen >= 4) set_type(c, g32(a), O_OTHER);
        break;
    case O_SUBCOMP:                             // get_subsurface(new_id, surface, parent)
        if (op == 1 && alen >= 8) { struct surf *sf = find_surf(c, g32(a + 4), 0); if (sf) sf->role = 1; set_type(c, g32(a), O_OTHER); }
        break;
    case O_DDM:
        if (op == 0 && alen >= 4) set_type(c, g32(a), O_DSOURCE);
        else if (op == 1 && alen >= 4) set_type(c, g32(a), O_DDEV);
        break;
    case O_PDM:
        if (op == 0 && alen >= 4) set_type(c, g32(a), O_PSOURCE);
        else if (op == 1 && alen >= 4) set_type(c, g32(a), O_PDEV);
        break;
    case O_DOFFER:
        if (op == 1) return clip_offer_recv(c, id, a, alen);
        break;
    case O_POFFER:
        if (op == 0) return clip_offer_recv(c, id, a, alen);
        break;
    default:
        break;
    }
    add_pend(c, m, size);
    return 1;
}

static void client_readable(int i) {
    struct client *c = cl[i];
    char cbuf[CMSG_SPACE(sizeof(int) * 28)];
    struct iovec iov = { c->c2s + c->c2s_len, sizeof(c->c2s) - (size_t)c->c2s_len };
    struct msghdr mh = { 0 };
    mh.msg_iov = &iov; mh.msg_iovlen = 1;
    mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(c->fd, &mh, MSG_CMSG_CLOEXEC);
    if (n <= 0) { if (n < 0 && (errno == EAGAIN || errno == EINTR)) return; logd("client hung up, errno", n < 0 ? errno : 0, c->cid); drop_client(i, 1); return; }
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
        int nf = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        int *fds = (int *)CMSG_DATA(cm);
        for (int k = 0; k < nf; k++) {
            if (c->nfdq < MAXFDQ) c->fdq[c->nfdq++] = fds[k]; else close(fds[k]);
        }
    }
    c->c2s_len += (int)n;
    int pos = 0;
    while (c->c2s_len - pos >= 8) {
        int size = (int)(g32(c->c2s + pos + 4) >> 16);
        if (size < 8 || size > 4096 * 4) { logm("bad client message"); drop_client(i, 1); return; }
        if (c->c2s_len - pos < size) break;
        if (c2s_msg(c, c->c2s + pos, size) < 0) { drop_client(i, 1); return; }
        pos += size;
    }
    if (pos) { memmove(c->c2s, c->c2s + pos, (size_t)(c->c2s_len - pos)); c->c2s_len -= pos; }
    // fds that came with requests we do not bridge: once no message is half
    // read, none of them can still be owed to one
    if (!c->c2s_len) while (c->nfdq) close(c->fdq[--c->nfdq]);
    flush_pend(c);
}

static int send_client(struct client *c, const uint8_t *b, int n) {
    char cbuf[CMSG_SPACE(sizeof(int) * 16)];
    struct iovec iov = { (void *)b, (size_t)n };
    struct msghdr mh = { 0 };
    mh.msg_iov = &iov; mh.msg_iovlen = 1;
    if (c->nblob) {
        mh.msg_control = cbuf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * c->nblob);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * c->nblob);
        memcpy(CMSG_DATA(cm), c->blob, sizeof(int) * c->nblob);
    }
    int waited = 0;
    while (n > 0) {
        ssize_t k = sendmsg(c->fd, &mh, MSG_NOSIGNAL);
        if (k < 0) {
            if (errno == EINTR) continue;
            // a client that stops reading gets 2 s, then it is dropped instead
            // of freezing every other app
            if (errno == EAGAIN && waited < 2000) {
                struct pollfd pf = { c->fd, POLLOUT, 0 };
                poll(&pf, 1, 50); waited += 50;
                continue;
            }
            return -1;
        }
        for (int i = 0; i < c->nblob; i++) close(c->blob[i]);
        c->nblob = 0;
        mh.msg_control = 0; mh.msg_controllen = 0;
        iov.iov_base = (uint8_t *)iov.iov_base + k; iov.iov_len -= (size_t)k; n -= (int)k;
    }
    return 0;
}

// clipboard relay

static void clip_drop_client(uint16_t cid) {
    for (int i = 0; i < MAXPULL; i++) if (pulls[i].used && pulls[i].cid == cid) {
        close(pulls[i].fd); pulls[i].used = 0;
    }
    for (int i = 0; i < MAXGETW; i++) if (getws[i].used && getws[i].cid == cid) {
        close(getws[i].fd);
        free(getws[i].buf);
        getws[i].used = 0;
    }
}

static void clip_send_data_begin(uint16_t cid, uint32_t xid, const char* mime) {
    uint32_t ml = (uint32_t)strlen(mime);
    uint8_t b[80];
    memcpy(b, &xid, 4);
    memcpy(b + 4, &ml, 4);
    memcpy(b + 8, mime, ml);
    frame(T_CLIP_DATA, 0, cid, b, 8 + ml, 0, 0);
}
static void clip_send_empty_data(uint16_t cid, uint32_t xid, const char* mime) {
    clip_send_data_begin(cid, xid, mime);
    frame(T_CLIP_END, 0, cid, &xid, 4, 0, 0);
}

static void clip_begin_pull(struct client *c, uint32_t xid, uint32_t source_id,
                            uint32_t opcode, const char *mime) {
    int fds[2];
    if (pipe(fds) < 0) { clip_send_empty_data(c->cid, xid, mime); return; }
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
    uint32_t sl = (uint32_t)strlen(mime) + 1;
    uint32_t pad = (sl + 3) & ~3u;
    uint8_t ev[128];
    put_msg(ev, source_id, opcode, 8 + 4 + pad);
    memcpy(ev + 8, &sl, 4);
    memcpy(ev + 12, mime, sl - 1);
    memset(ev + 12 + sl - 1, 0, pad - (sl - 1));
    if (c->nblob >= 16) { close(fds[0]); close(fds[1]); clip_send_empty_data(c->cid, xid, mime); return; }
    c->blob[c->nblob++] = fds[1];
    if (send_client(c, ev, (int)(8 + 4 + pad)) < 0) {
        for (int i = 0; i < c->nblob; i++) close(c->blob[i]);
        c->nblob = 0;
        close(fds[0]);
        return;
    }
    for (int i = 0; i < MAXPULL; i++) {
        if (pulls[i].used) continue;
        pulls[i].used = 1;
        pulls[i].cid = c->cid;
        pulls[i].xid = xid;
        pulls[i].fd = fds[0];
        pulls[i].sent_begin = 0;
        snprintf(pulls[i].mime, sizeof(pulls[i].mime), "%s", mime);
        return;
    }
    close(fds[0]);
}

static void clip_pull_readable(int i) {
    struct pull *p = &pulls[i];
    uint8_t b[CLIP_CHUNK];
    ssize_t n = read(p->fd, b, sizeof(b));
    if (n > 0) {
        if (!p->sent_begin) { clip_send_data_begin(p->cid, p->xid, p->mime); p->sent_begin = 1; }
        frame(T_CLIP_CHUNK, 0, p->cid, &p->xid, 4, b, (uint32_t)n);
        return;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (!p->sent_begin) clip_send_data_begin(p->cid, p->xid, p->mime);
    frame(T_CLIP_END, 0, p->cid, &p->xid, 4, 0, 0);
    close(p->fd);
    p->used = 0;
}

static struct getw *clip_getw_find(uint32_t xid) {
    for (int i = 0; i < MAXGETW; i++) if (getws[i].used && getws[i].xid == xid) return &getws[i];
    return 0;
}

static void clip_getw_queue(struct getw *g, const uint8_t *d, uint32_t n) {
    if (!g || !n) return;
    if (!g->buf && g->off >= g->len) {
        ssize_t w = write(g->fd, d, n);
        if (w > 0) {
            if ((uint32_t)w == n) return;
            d += w; n -= (uint32_t)w;
        } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
            g->done = 1;
            return;
        }
    }
    uint8_t *nb = realloc(g->buf, (size_t)g->len + n);
    if (!nb) { g->done = 1; return; }
    g->buf = nb;
    memcpy(g->buf + g->len, d, n);
    g->len += (int)n;
}

static void clip_getw_pump(int i) {
    struct getw *g = &getws[i];
    if (!g->used) return;
    while (g->off < g->len) {
        ssize_t w = write(g->fd, g->buf + g->off, (size_t)(g->len - g->off));
        if (w > 0) { g->off += (int)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EINTR)) return;
        g->done = 1;
        break;
    }
    if (g->done && g->off >= g->len) {
        close(g->fd);
        free(g->buf);
        g->buf = 0;
        g->used = 0;
    }
}

// host -> client bytes: filter globals we cannot bridge, learn server objects
static int s2c_data(struct client *c, const uint8_t *d, uint32_t n) {
    if (c->s2c_len + (int)n > (int)sizeof(c->s2c)) { logd("server bytes overflow", c->s2c_len, n); return -1; }
    memcpy(c->s2c + c->s2c_len, d, n);
    c->s2c_len += (int)n;
    static uint8_t out[CBUF];
    int on = 0, pos = 0;
    while (c->s2c_len - pos >= 8) {
        const uint8_t *m = c->s2c + pos;
        int size = (int)(g32(m + 4) >> 16);
        if (size < 8) { logd("bad server message size", size, c->s2c_len - pos); return -1; }
        if (c->s2c_len - pos < size) break;
        uint32_t id = g32(m), op = g32(m + 4) & 0xffff;
        int t = get_type(c, id), keep = 1;
        if (t == O_REGISTRY && op == 0 && size >= 16) {
            uint32_t sl = g32(m + 12);
            const char *iface = (const char *)(m + 16);
            if (sl && 16 + sl <= (uint32_t)size && !strncmp(iface, "zwp_linux_dmabuf_v1", sl)) keep = 0;
        } else if (t == O_DDEV && op == 0 && size >= 12) {
            set_type(c, g32(m + 8), O_DOFFER);
        } else if (t == O_PDEV && op == 0 && size >= 12) {
            set_type(c, g32(m + 8), O_POFFER);
        } else if (t == O_DISPLAY && op == 1 && size >= 12 && IS_Q(g32(m + 8))) {
            keep = 0;                           // a synthetic pool the client never knew
        } else if (t == O_DISPLAY && op == 1 && size >= 12) {
            uint32_t gone = g32(m + 8);
            if (get_type(c, gone) == O_SURFACE) { struct surf *s = find_surf(c, gone, 0); if (s) s->used = 0; }
            set_type(c, gone, O_NONE);
        }
        if (keep) { memcpy(out + on, m, size); on += size; }
        pos += size;
    }
    if (pos) { memmove(c->s2c, c->s2c + pos, (size_t)(c->s2c_len - pos)); c->s2c_len -= pos; }
    if (on && send_client(c, out, on) < 0) { logd("send to client failed, errno", errno, on); return -1; }
    return 0;
}

static struct client *by_cid(uint16_t cid, int *idx) {
    for (int i = 0; i < MAXC; i++) if (cl[i] && cl[i]->cid == cid) { if (idx) *idx = i; return cl[i]; }
    return 0;
}

static uint8_t hin[1024 * 1024]; static int hin_len = 0;

static void host_readable(void) {
    ssize_t n = read(hvc, hin + hin_len, sizeof(hin) - (size_t)hin_len);
    if (n <= 0) { if (n < 0 && (errno == EINTR || errno == EAGAIN)) return; perror("hvc read"); exit(1); }
    hin_len += (int)n;
    int pos = 0;
    while (hin_len - pos >= 8) {
        uint8_t *h = hin + pos;
        uint32_t len = g32(h + 4);
        if (len > sizeof(hin) - 8) { fprintf(stderr, "kwl-proxy: channel out of sync\n"); exit(1); }
        if ((uint32_t)(hin_len - pos) < 8 + len) break;
        uint8_t type = h[0];
        uint16_t cid = (uint16_t)(h[2] | (h[3] << 8));
        int idx = -1;
        struct client *c = by_cid(cid, &idx);
        if (type == T_HELLO_ACK) logm("host bridge ready");
        else if (type == T_CLOSE && c) { logd("host closed client", cid, 0); drop_client(idx, 0); }
        else if (type == T_BLOB && c) {
            int fd = memfd_create("kwl-blob", MFD_CLOEXEC);
            if (fd >= 0) {
                const uint8_t *b = h + 8; uint32_t left = len;
                while (left) { ssize_t k = write(fd, b, left); if (k <= 0) break; b += k; left -= (uint32_t)k; }
                if (c->nblob < 16) c->blob[c->nblob++] = fd; else close(fd);
            }
        } else if (type == T_DATA && c) {
            if (s2c_data(c, h + 8, len) < 0) drop_client(idx, 1);
        } else if (type == T_CLIP_PULL && c) {
            if (len >= 20) {
                uint32_t xid = g32(h + 8), sid = g32(h + 12), op = g32(h + 16), ml = g32(h + 20);
                if (ml < 64 && 16 + ml <= len) {
                    char mime[64];
                    memcpy(mime, h + 24, ml);
                    mime[ml] = 0;
                    clip_begin_pull(c, xid, sid, op, mime);
                }
            }
        } else if (type == T_CLIP_RESULT && c) {
            // begin: xid(u32), mime_len(u32), mime. the fd is already parked.
        } else if (type == T_CLIP_CHUNK && c) {
            if (len >= 4) {
                struct getw *g = clip_getw_find(g32(h + 8));
                if (g) clip_getw_queue(g, h + 12, len - 4);
            }
        } else if (type == T_CLIP_END && c) {
            if (len >= 4) {
                uint32_t xid = g32(h + 8);
                for (int i = 0; i < MAXGETW; i++)
                    if (getws[i].used && getws[i].xid == xid) { getws[i].done = 1; clip_getw_pump(i); break; }
            }
        }
        pos += 8 + (int)len;
    }
    if (pos) { memmove(hin, hin + pos, (size_t)(hin_len - pos)); hin_len -= pos; }
}

static void accept_client(void) {
    int fd = accept4(lsock, 0, 0, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < MAXC; i++) if (!cl[i]) { slot = i; break; }
    struct client *c = slot >= 0 ? calloc(1, sizeof(*c)) : 0;
    if (!c) { close(fd); return; }
    c->types = calloc(IDS, 1); c->stypes = calloc(SIDS, 1);
    if (!c->types || !c->stypes) { free(c->types); free(c->stypes); free(c); close(fd); return; }
    for (int i = 0; i < MAXPOOL; i++) c->pools[i].fd = -1;
    c->used = 1; c->fd = fd;
    do { c->cid = next_cid++; if (!next_cid) next_cid = 1; } while (by_cid(c->cid, 0));
    c->types[1] = O_DISPLAY;
    cl[slot] = c;
    frame(T_OPEN, 0, c->cid, 0, 0, 0, 0);
}

int main(int argc, char **argv) {
    const char *dev = "/dev/hvc2", *rt = "/run/user/0";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "-r") && i + 1 < argc) rt = argv[++i];
    }
    signal(SIGPIPE, SIG_IGN);
    hvc = open(dev, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (hvc < 0) { perror(dev); return 1; }
    struct termios tio;
    if (tcgetattr(hvc, &tio) == 0) { cfmakeraw(&tio); tio.c_cc[VMIN] = 1; tio.c_cc[VTIME] = 0; tcsetattr(hvc, TCSANOW, &tio); }
    pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pagemap < 0) { perror("pagemap"); return 1; }
    mkdir("/run/user", 0755);
    mkdir(rt, 0700);
    chmod(rt, 0700);
    snprintf(sock_path, sizeof(sock_path), "%s/wayland-0", rt);
    unlink(sock_path);
    lsock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    strncpy(sa.sun_path, sock_path, sizeof(sa.sun_path) - 1);
    if (bind(lsock, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lsock, 16) < 0) { perror(sock_path); return 1; }
    frame(T_HELLO, 0, 0, "\1\0\0\0", 4, 0, 0);
    fprintf(stderr, "kwl-proxy: serving %s over %s\n", sock_path, dev);
    for (;;) {
        struct pollfd pf[MAXC + 2 + MAXPULL + MAXGETW];
        int map[MAXC + 2 + MAXPULL + MAXGETW], n = 0;
        pf[n].fd = hvc; pf[n].events = POLLIN; map[n++] = -1;
        pf[n].fd = lsock; pf[n].events = POLLIN; map[n++] = -2;
        for (int i = 0; i < MAXC; i++) if (cl[i]) { pf[n].fd = cl[i]->fd; pf[n].events = POLLIN; map[n++] = i; }
        for (int i = 0; i < MAXPULL; i++) if (pulls[i].used) {
            pf[n].fd = pulls[i].fd; pf[n].events = POLLIN; map[n++] = -3 - i;
        }
        for (int i = 0; i < MAXGETW; i++) if (getws[i].used && getws[i].buf && getws[i].off < getws[i].len) {
            pf[n].fd = getws[i].fd; pf[n].events = POLLOUT; map[n++] = -3 - MAXPULL - i;
        }
        if (poll(pf, (nfds_t)n, -1) < 0) { if (errno == EINTR) continue; perror("poll"); return 1; }
        for (int k = 0; k < n; k++) {
            if (!pf[k].revents) continue;
            int mp = map[k];
            if (mp == -1) host_readable();
            else if (mp == -2) accept_client();
            else if (mp <= -3 && mp > -3 - MAXPULL) {
                clip_pull_readable(-3 - mp);
            } else if (mp <= -3 - MAXPULL) {
                int gi = -3 - MAXPULL - mp;
                if (gi >= 0 && gi < MAXGETW) clip_getw_pump(gi);
            } else if (cl[mp]) {
                if (pf[k].revents & (POLLIN)) client_readable(mp);
                else if (pf[k].revents & (POLLHUP | POLLERR)) drop_client(mp, 1);
            }
        }
    }
}
