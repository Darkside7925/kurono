// minimal raw-protocol wayland wl_shm client - proves the kurono compositor's
// shared-memory render path end to end (memfd -> mmap -> SCM_RIGHTS -> wl_shm
// pool -> buffer -> commit). no libwayland: the wire protocol is hand-rolled so
// it builds as a tiny static-musl binary the kls runtime can exec.
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <poll.h>
#include <errno.h>

#define W 320
#define H 240
#define STRIDE (W * 4)
#define POOL (STRIDE * H)

// wayland object ids we hand out (1 = wl_display, fixed).
enum { ID_DISPLAY = 1, ID_REGISTRY = 2, ID_SYNC = 3, ID_COMPOSITOR = 4,
       ID_XDGBASE = 5, ID_SHM = 6, ID_SURFACE = 7, ID_XDGSURF = 8,
       ID_TOPLEVEL = 9, ID_POOL = 10, ID_BUFFER = 11,
       ID_SUBCOMP = 12, ID_SURF2 = 13, ID_SUBSUF = 14, ID_POOL2 = 15,
       ID_BUFFER2 = 16 };
#define CW 160
#define CH 120
#define CPOOL (CW * CH * 4)

static int g_fd;
static uint32_t g_name_compositor, g_name_xdgbase, g_name_shm, g_name_subcomp;

static void logs(const char* s) { write(2, s, strlen(s)); }

// build + send one wayland message: header (obj, (size<<16)|op) + arg words.
static void wl_send(uint32_t obj, uint16_t op, const uint32_t* args, int nargs) {
    uint32_t m[64];
    int size = 8 + nargs * 4;
    m[0] = obj;
    m[1] = ((uint32_t)size << 16) | op;
    for (int i = 0; i < nargs; i++) m[2 + i] = args[i];
    write(g_fd, m, size);
}

// wl_registry.bind(name, "iface", version, new_id) - the new_id is encoded as
// (iface_string, version, id) on the wire.
static void wl_bind(uint32_t name, const char* iface, uint32_t version, uint32_t newid) {
    uint32_t m[64];
    int p = 0;
    m[p++] = ID_REGISTRY;          // header filled below
    m[p++] = 0;
    m[p++] = name;
    int ilen = strlen(iface) + 1;  // include NUL
    m[p++] = ilen;
    // copy string padded to 4 bytes
    int words = (ilen + 3) / 4;
    char* dst = (char*)&m[p];
    memset(dst, 0, words * 4);
    memcpy(dst, iface, ilen - 1);
    p += words;
    m[p++] = version;
    m[p++] = newid;
    int size = p * 4;
    m[1] = ((uint32_t)size << 16) | 0;   // opcode 0 = bind
    write(g_fd, m, size);
}

// send wl_shm.create_pool(new_id, fd, size) with the fd in SCM_RIGHTS.
static void shm_create_pool_ex(int memfd, uint32_t pool_id, uint32_t bytes) {
    uint32_t body[4];
    body[0] = ID_SHM;
    body[1] = ((uint32_t)(8 + 8) << 16) | 0;   // op 0, size 16: new_id + size
    body[2] = pool_id;
    body[3] = bytes;

    struct iovec iov = { body, sizeof(body) };
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr msg = {0};
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    msg.msg_control = cbuf; msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &memfd, sizeof(int));
    sendmsg(g_fd, &msg, 0);
}
static void shm_create_pool(int memfd) { shm_create_pool_ex(memfd, ID_POOL, POOL); }

static int oracle_main(void);
static int slowread_main(int n);
static int bg_main(int id, int mode);
static int gest_main(void);
int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "oracle")) return oracle_main();
    if (argc > 1 && !strcmp(argv[1], "gest")) return gest_main();
    if (argc > 3 && !strcmp(argv[1], "bg")) return bg_main(atoi(argv[2]), atoi(argv[3]));
    if (argc > 1 && !strcmp(argv[1], "slowread")) return slowread_main(argc > 2 ? atoi(argv[2]) : 20000);
    // connect to the compositor socket.
    g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_fd < 0) { logs("wl_shm_test: socket failed\n"); return 1; }
    struct sockaddr_un a; memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, "/system/run/user/1000/wayland-0");
    if (connect(g_fd, (struct sockaddr*)&a, sizeof(a)) < 0) {
        logs("wl_shm_test: connect failed\n"); return 1;
    }
    logs("wl_shm_test: connected\n");

    // 2) get_registry + sync; read the global advertisements.
    uint32_t arg = ID_REGISTRY; wl_send(ID_DISPLAY, 1, &arg, 1);   // get_registry
    arg = ID_SYNC;             wl_send(ID_DISPLAY, 0, &arg, 1);    // sync

    uint8_t buf[8192];
    int have = 0, synced = 0, tries = 0;
    while (!synced && tries++ < 2000) {
        int n = read(g_fd, buf + have, sizeof(buf) - have);
        if (n <= 0) { usleep(1000); continue; }
        have += n;
        int off = 0;
        while (have - off >= 8) {
            uint32_t obj = *(uint32_t*)(buf + off);
            uint32_t hw  = *(uint32_t*)(buf + off + 4);
            int sz = hw >> 16, op = hw & 0xffff;
            if (sz < 8 || off + sz > have) break;
            if (obj == ID_REGISTRY && op == 0) {            // global
                uint32_t name = *(uint32_t*)(buf + off + 8);
                uint32_t ilen = *(uint32_t*)(buf + off + 12);
                const char* iface = (const char*)(buf + off + 16);
                if (ilen && ilen < 64) {
                    if (!strcmp(iface, "wl_compositor")) g_name_compositor = name;
                    else if (!strcmp(iface, "xdg_wm_base")) g_name_xdgbase = name;
                    else if (!strcmp(iface, "wl_shm")) g_name_shm = name;
                    else if (!strcmp(iface, "wl_subcompositor")) g_name_subcomp = name;
                }
            } else if (obj == ID_SYNC && op == 0) {         // wl_callback.done
                synced = 1;
            }
            off += sz;
        }
        if (off) { memmove(buf, buf + off, have - off); have -= off; }
    }
    logs("wl_shm_test: registry synced\n");

    // 3) bind the globals.
    wl_bind(g_name_compositor, "wl_compositor", 4, ID_COMPOSITOR);
    wl_bind(g_name_xdgbase,    "xdg_wm_base",   1, ID_XDGBASE);
    wl_bind(g_name_shm,        "wl_shm",        1, ID_SHM);
    wl_bind(g_name_subcomp,    "wl_subcompositor", 1, ID_SUBCOMP);

    // 4) surface -> xdg_surface -> xdg_toplevel, initial commit.
    uint32_t a1 = ID_SURFACE; wl_send(ID_COMPOSITOR, 0, &a1, 1);   // create_surface
    uint32_t xa[2] = { ID_XDGSURF, ID_SURFACE };
    wl_send(ID_XDGBASE, 2, xa, 2);                                  // get_xdg_surface
    uint32_t ta = ID_TOPLEVEL; wl_send(ID_XDGSURF, 1, &ta, 1);      // get_toplevel
    wl_send(ID_SURFACE, 6, 0, 0);                                   // commit

    // 5) make a memfd, size it, map it, paint a solid color.
    int memfd = syscall(SYS_memfd_create, "wl_shm", 0);
    if (memfd < 0) { logs("wl_shm_test: memfd_create failed\n"); return 1; }
    if (ftruncate(memfd, POOL) < 0) { logs("wl_shm_test: ftruncate failed\n"); return 1; }
    uint32_t* px = mmap(0, POOL, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (px == MAP_FAILED) { logs("wl_shm_test: mmap failed\n"); return 1; }
    for (int i = 0; i < W * H; i++) px[i] = 0xFF1E90FF;   // opaque dodger blue
    logs("wl_shm_test: painted buffer\n");

    // child surface committed before the parent maps: exercises the temporary
    // own-window re-home path.
    uint32_t s2 = ID_SURF2; wl_send(ID_COMPOSITOR, 0, &s2, 1);      // create_surface
    uint32_t sub[3] = { ID_SUBSUF, ID_SURF2, ID_SURFACE };
    wl_send(ID_SUBCOMP, 1, sub, 3);                                  // create_subsurface
    uint32_t spos[2] = { 40, 40 };
    wl_send(ID_SUBSUF, 1, spos, 2);                                  // set_position
    int cfd = syscall(SYS_memfd_create, "wl_shm_c", 0);
    if (cfd >= 0 && ftruncate(cfd, CPOOL) >= 0) {
        uint32_t* cp = mmap(0, CPOOL, PROT_READ | PROT_WRITE, MAP_SHARED, cfd, 0);
        if (cp != MAP_FAILED) {
            for (int i = 0; i < CW * CH; i++) cp[i] = 0xFF32CD32;   // lime green
            shm_create_pool_ex(cfd, ID_POOL2, CPOOL);
            uint32_t cb2[6] = { ID_BUFFER2, 0, CW, CH, CW * 4, 1 };
            wl_send(ID_POOL2, 0, cb2, 6);
            uint32_t cat[3] = { ID_BUFFER2, 0, 0 };
            wl_send(ID_SURF2, 1, cat, 3);                            // attach
            uint32_t cdm[4] = { 0, 0, CW, CH };
            wl_send(ID_SURF2, 2, cdm, 4);                            // damage
            wl_send(ID_SURF2, 6, 0, 0);                              // commit (before parent map)
            logs("wl_shm_test: child committed before parent map\n");
        }
    }

    // 6) create_pool (fd via SCM_RIGHTS) -> create_buffer -> attach -> commit.
    shm_create_pool(memfd);
    uint32_t cb[6] = { ID_BUFFER, 0, W, H, STRIDE, 1 };  // offset,w,h,stride,XRGB8888
    wl_send(ID_POOL, 0, cb, 6);                          // wl_shm_pool.create_buffer
    uint32_t at[3] = { ID_BUFFER, 0, 0 };
    wl_send(ID_SURFACE, 1, at, 3);                       // attach
    uint32_t dm[4] = { 0, 0, W, H };
    wl_send(ID_SURFACE, 2, dm, 4);                       // damage
    wl_send(ID_SURFACE, 6, 0, 0);                        // commit
    logs("wl_shm_test: committed frame\n");

    // 7) hold the frame on screen a few seconds, answering configure/ping, then
    // exit cleanly so the launching shell command returns.
    for (int loop = 0; loop < 3000; loop++) {
        int n = read(g_fd, buf, sizeof(buf));
        if (n <= 0) { usleep(2000); continue; }
        int off = 0;
        while (n - off >= 8) {
            uint32_t obj = *(uint32_t*)(buf + off);
            uint32_t hw  = *(uint32_t*)(buf + off + 4);
            int sz = hw >> 16, op = hw & 0xffff;
            if (sz < 8 || off + sz > n) break;
            if (obj == ID_XDGSURF && op == 0) {                 // xdg_surface.configure
                uint32_t serial = *(uint32_t*)(buf + off + 8);
                wl_send(ID_XDGSURF, 4, &serial, 1);             // ack_configure
                wl_send(ID_SURFACE, 6, 0, 0);                   // commit
            } else if (obj == ID_XDGBASE && op == 0) {          // xdg_wm_base.ping
                uint32_t serial = *(uint32_t*)(buf + off + 8);
                wl_send(ID_XDGBASE, 3, &serial, 1);             // pong
            }
            off += sz;
        }
    }
    return 0;
}

// the wayland client used by the graphics oracle. it creates a toplevel with a
// subsurface and an optional popup, follows a command file, and acknowledges commands
// by setting its title.
enum { M_STOP = 0, M_FULL = 1, M_SMALL = 2, M_SUB = 3, M_POPUP = 4, M_POPUPC = 5, M_STILL = 6 };
enum { ID_POPPOS = 30, ID_POPSURF = 31, ID_POPXDG = 32, ID_POPUP = 33, ID_POPPOOL = 34, ID_POPBUF = 35, ID_NEXT = 40 };
static uint32_t* g_px; static int g_w = 320, g_h = 240, g_memfd = -1, g_next = ID_NEXT, g_cur_pool = ID_POOL, g_cur_buf = ID_BUFFER;
static uint32_t g_frame;
static int g_still;   // the idle client: after a resize it repaints its solid colour, not the background

static void send_title(uint32_t seq) {
    char t[24]; int n = 0;
    t[n++]='w'; t[n++]='l'; t[n++]='o'; t[n++]=' ';
    char r[12]; int k = 0; uint32_t v = seq; if (!v) r[k++]='0';
    while (v) { r[k++] = '0' + v % 10; v /= 10; }
    while (k) t[n++] = r[--k];
    t[n++] = 0;
    uint32_t m[16]; int words = (n + 3) / 4;
    m[0] = ID_TOPLEVEL; m[1] = ((uint32_t)(12 + words * 4) << 16) | 2; m[2] = n;
    memset(&m[3], 0, words * 4); memcpy(&m[3], t, n);
    write(g_fd, m, 12 + words * 4);
}
static uint32_t bg_px(int x, int y) { return 0xFF000000u | ((uint32_t)(x & 0xFF) << 16) | ((uint32_t)(y & 0xFF) << 8) | 0x60; }
static void paint_bg(void) { for (int y = 0; y < g_h; y++) for (int x = 0; x < g_w; x++) g_px[y * g_w + x] = bg_px(x, y); }
static void attach_commit(int x, int y, int w, int h) {
    uint32_t at[3] = { (uint32_t)g_cur_buf, 0, 0 }; wl_send(ID_SURFACE, 1, at, 3);
    uint32_t dm[4] = { (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h }; wl_send(ID_SURFACE, 9, dm, 4);   // damage_buffer
    wl_send(ID_SURFACE, 6, 0, 0);
}
static void new_buffer(int w, int h) {
    int bytes = w * h * 4;
    int fd = syscall(SYS_memfd_create, "wlo", 0);
    if (fd < 0 || ftruncate(fd, bytes) < 0) return;
    uint32_t* p = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return;
    int pool = g_next++, buf = g_next++;
    shm_create_pool_ex(fd, pool, bytes);
    uint32_t cb[6] = { (uint32_t)buf, 0, (uint32_t)w, (uint32_t)h, (uint32_t)(w * 4), 1 };
    wl_send(pool, 0, cb, 6);
    if (g_cur_buf != ID_BUFFER) { uint32_t z = 0; wl_send(g_cur_buf, 0, &z, 0); wl_send(g_cur_pool, 1, &z, 0); }
    g_px = p; g_w = w; g_h = h; g_memfd = fd; g_cur_pool = pool; g_cur_buf = buf;
    paint_bg();
}
static int g_sqx = 0, g_sqy = 0;
static void frame_full(void) {
    uint32_t c = 0xFF000000u | ((g_frame * 7u & 0xFF) << 16) | ((g_frame * 3u & 0xFF) << 8) | (g_frame * 11u & 0xFF);
    for (int i = 0; i < g_w * g_h; i++) g_px[i] = c ^ (uint32_t)((i / g_w) & 0x1F);
    attach_commit(0, 0, g_w, g_h);
}
static void frame_small(void) {
    int ox = g_sqx, oy = g_sqy;
    g_sqx = (int)(g_frame * 5u % (uint32_t)(g_w - 32)); g_sqy = (int)(g_frame * 3u % (uint32_t)(g_h - 32));
    for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) g_px[(oy + y) * g_w + ox + x] = bg_px(ox + x, oy + y);
    for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) g_px[(g_sqy + y) * g_w + g_sqx + x] = 0xFFFFC800u;
    uint32_t at[3] = { (uint32_t)g_cur_buf, 0, 0 }; wl_send(ID_SURFACE, 1, at, 3);
    uint32_t d1[4] = { (uint32_t)ox, (uint32_t)oy, 32, 32 }; wl_send(ID_SURFACE, 9, d1, 4);
    uint32_t d2[4] = { (uint32_t)g_sqx, (uint32_t)g_sqy, 32, 32 }; wl_send(ID_SURFACE, 9, d2, 4);
    wl_send(ID_SURFACE, 6, 0, 0);
}
static void frame_sub(void) {
    uint32_t sp[2] = { 20u + (g_frame * 3u) % 120u, 20u + (g_frame * 2u) % 90u };
    wl_send(ID_SUBSUF, 1, sp, 2);
    wl_send(ID_SURFACE, 6, 0, 0);
}
static int g_popup = 0, g_popup_painted = 0;
static void popup_open(void) {
    if (g_popup) return;
    wl_send(ID_XDGBASE, 1, (uint32_t[]){ ID_POPPOS }, 1);                    // create_positioner
    wl_send(ID_POPPOS, 1, (uint32_t[]){ 120, 80 }, 2);                        // set_size
    wl_send(ID_POPPOS, 2, (uint32_t[]){ (uint32_t)(g_w / 2 - 10), (uint32_t)(g_h - 20), 20, 20 }, 4);   // anchor rect on the bottom edge
    wl_send(ID_POPPOS, 3, (uint32_t[]){ 2 }, 1);                              // anchor bottom
    wl_send(ID_POPPOS, 4, (uint32_t[]){ 2 }, 1);                              // gravity bottom: it hangs over the edge
    wl_send(ID_COMPOSITOR, 0, (uint32_t[]){ ID_POPSURF }, 1);
    wl_send(ID_XDGBASE, 2, (uint32_t[]){ ID_POPXDG, ID_POPSURF }, 2);         // get_xdg_surface
    wl_send(ID_POPXDG, 2, (uint32_t[]){ ID_POPUP, ID_XDGSURF, ID_POPPOS }, 3); // get_popup
    wl_send(ID_POPSURF, 6, 0, 0);
    g_popup = 1; g_popup_painted = 0;
}
static void popup_paint(void) {
    int bytes = 120 * 80 * 4;
    int fd = syscall(SYS_memfd_create, "wlop", 0);
    if (fd < 0 || ftruncate(fd, bytes) < 0) return;
    uint32_t* p = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return;
    for (int i = 0; i < 120 * 80; i++) p[i] = (i % 120 < 4 || i % 120 > 115) ? 0xFFFFFFFFu : 0xFF8A2BE2u;
    shm_create_pool_ex(fd, ID_POPPOOL, bytes);
    uint32_t cb[6] = { ID_POPBUF, 0, 120, 80, 480, 1 }; wl_send(ID_POPPOOL, 0, cb, 6);
    uint32_t at[3] = { ID_POPBUF, 0, 0 }; wl_send(ID_POPSURF, 1, at, 3);
    uint32_t dm[4] = { 0, 0, 120, 80 }; wl_send(ID_POPSURF, 9, dm, 4);
    wl_send(ID_POPSURF, 6, 0, 0);
    g_popup_painted = 1;
}
static void popup_close(void) {
    if (!g_popup) return;
    uint32_t z = 0;
    wl_send(ID_POPUP, 0, &z, 0); wl_send(ID_POPXDG, 0, &z, 0); wl_send(ID_POPSURF, 0, &z, 0); wl_send(ID_POPPOS, 0, &z, 0);
    g_popup = 0;
}

static int oracle_main(void) {
    g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a; memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
    strcpy(a.sun_path, "/system/run/user/1000/wayland-0");
    if (g_fd < 0 || connect(g_fd, (struct sockaddr*)&a, sizeof(a)) < 0) { logs("wlo: connect failed\n"); return 1; }
    uint32_t arg = ID_REGISTRY; wl_send(ID_DISPLAY, 1, &arg, 1);
    arg = ID_SYNC; wl_send(ID_DISPLAY, 0, &arg, 1);
    uint8_t buf[8192];
    int have = 0, synced = 0, tries = 0;
    while (!synced && tries++ < 4000) {
        int n = read(g_fd, buf + have, sizeof(buf) - have);
        if (n <= 0) { usleep(1000); continue; }
        have += n;
        int off = 0;
        while (have - off >= 8) {
            uint32_t obj = *(uint32_t*)(buf + off), hw = *(uint32_t*)(buf + off + 4);
            int sz = hw >> 16, op = hw & 0xffff;
            if (sz < 8 || off + sz > have) break;
            if (obj == ID_REGISTRY && op == 0) {
                uint32_t name = *(uint32_t*)(buf + off + 8), ilen = *(uint32_t*)(buf + off + 12);
                const char* iface = (const char*)(buf + off + 16);
                if (ilen && ilen < 64) {
                    if (!strcmp(iface, "wl_compositor")) g_name_compositor = name;
                    else if (!strcmp(iface, "xdg_wm_base")) g_name_xdgbase = name;
                    else if (!strcmp(iface, "wl_shm")) g_name_shm = name;
                    else if (!strcmp(iface, "wl_subcompositor")) g_name_subcomp = name;
                }
            } else if (obj == ID_SYNC && op == 0) synced = 1;
            off += sz;
        }
        if (off) { memmove(buf, buf + off, have - off); have -= off; }
    }
    wl_bind(g_name_compositor, "wl_compositor", 4, ID_COMPOSITOR);
    wl_bind(g_name_xdgbase, "xdg_wm_base", 1, ID_XDGBASE);
    wl_bind(g_name_shm, "wl_shm", 1, ID_SHM);
    wl_bind(g_name_subcomp, "wl_subcompositor", 1, ID_SUBCOMP);
    uint32_t a1 = ID_SURFACE; wl_send(ID_COMPOSITOR, 0, &a1, 1);
    uint32_t xa[2] = { ID_XDGSURF, ID_SURFACE }; wl_send(ID_XDGBASE, 2, xa, 2);
    uint32_t ta = ID_TOPLEVEL; wl_send(ID_XDGSURF, 1, &ta, 1);
    send_title(0);
    wl_send(ID_SURFACE, 6, 0, 0);
    // the child surface (lime) before the parent's first buffer, as the plain test does
    uint32_t s2 = ID_SURF2; wl_send(ID_COMPOSITOR, 0, &s2, 1);
    uint32_t sub[3] = { ID_SUBSUF, ID_SURF2, ID_SURFACE }; wl_send(ID_SUBCOMP, 1, sub, 3);
    uint32_t spos[2] = { 40, 40 }; wl_send(ID_SUBSUF, 1, spos, 2);
    int cfd = syscall(SYS_memfd_create, "wlo_c", 0);
    if (cfd >= 0 && ftruncate(cfd, CPOOL) >= 0) {
        uint32_t* cp = mmap(0, CPOOL, PROT_READ | PROT_WRITE, MAP_SHARED, cfd, 0);
        if (cp != MAP_FAILED) {
            for (int i = 0; i < CW * CH; i++) cp[i] = 0xFF32CD32;
            shm_create_pool_ex(cfd, ID_POOL2, CPOOL);
            uint32_t cb2[6] = { ID_BUFFER2, 0, CW, CH, CW * 4, 1 }; wl_send(ID_POOL2, 0, cb2, 6);
            uint32_t cat[3] = { ID_BUFFER2, 0, 0 }; wl_send(ID_SURF2, 1, cat, 3);
            uint32_t cdm[4] = { 0, 0, CW, CH }; wl_send(ID_SURF2, 2, cdm, 4);
            wl_send(ID_SURF2, 6, 0, 0);
        }
    }
    g_memfd = syscall(SYS_memfd_create, "wlo", 0);
    if (g_memfd < 0 || ftruncate(g_memfd, POOL) < 0) return 1;
    g_px = mmap(0, POOL, PROT_READ | PROT_WRITE, MAP_SHARED, g_memfd, 0);
    if (g_px == MAP_FAILED) return 1;
    paint_bg();
    shm_create_pool(g_memfd);
    uint32_t cb[6] = { ID_BUFFER, 0, W, H, STRIDE, 1 }; wl_send(ID_POOL, 0, cb, 6);
    attach_commit(0, 0, g_w, g_h);

    int mode = M_STOP; uint32_t seq = 0, seen_seq = 0xFFFFFFFFu;
    int want_w = 0, want_h = 0;
    for (long loop = 0; loop < 400000; loop++) {
        // events
        int n = recv(g_fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
            int off = 0;
            while (n - off >= 8) {
                uint32_t obj = *(uint32_t*)(buf + off), hw = *(uint32_t*)(buf + off + 4);
                int sz = hw >> 16, op = hw & 0xffff;
                if (sz < 8 || off + sz > n) break;
                if ((obj == ID_XDGSURF || obj == ID_POPXDG) && op == 0) {
                    uint32_t serial = *(uint32_t*)(buf + off + 8);
                    wl_send(obj, 4, &serial, 1);
                    if (obj == ID_POPXDG && g_popup && !g_popup_painted) popup_paint();
                    else if (obj == ID_XDGSURF) wl_send(ID_SURFACE, 6, 0, 0);
                } else if (obj == ID_TOPLEVEL && op == 0 && sz >= 16) {
                    int cw = *(int*)(buf + off + 8), ch = *(int*)(buf + off + 12);
                    if (cw > 40 && ch > 40 && (cw != g_w || ch != g_h)) { want_w = cw; want_h = ch; }
                } else if (obj == ID_TOPLEVEL && op == 1) return 0;     // close
                else if (obj == ID_XDGBASE && op == 0) { uint32_t s2 = *(uint32_t*)(buf + off + 8); wl_send(ID_XDGBASE, 3, &s2, 1); }
                off += sz;
            }
        }
        // command file
        {
            int cf = open("/system/run/wlo_cmd", O_RDONLY);
            { static int once; if (!once++) logs(cf >= 0 ? "wlo: command file opened\n" : "wlo: command file NOT found\n"); }
            if (cf >= 0) {
                char c[24]; int k = read(cf, c, sizeof(c) - 1); close(cf);
                if (k > 0) {
                    c[k] = 0; uint32_t sq = 0; int i = 0;
                    while (c[i] >= '0' && c[i] <= '9') sq = sq * 10 + (c[i++] - '0');
                    while (c[i] == ' ') i++;
                    int md = c[i] - '0';
                    if (sq != seen_seq) {
                        seen_seq = sq; seq = sq; mode = md; g_still = 0;
                        if (md == M_STOP) { g_frame++; frame_full(); }
                        if (md == M_STILL) {   // one solid frame, then no commit at all: the idle client
                            for (int i = 0; i < g_w * g_h; i++) g_px[i] = 0xFF3A7BD5u;
                            attach_commit(0, 0, g_w, g_h);
                            md = M_STOP; mode = M_STOP; g_still = 1;
                        }
                        if (md == 7) return 0;      // exit now, window open: the compositor must notice
                        if (md == M_POPUP) popup_open();
                        if (md == M_POPUPC) popup_close();
                        send_title(seq);
                        wl_send(ID_SURFACE, 6, 0, 0);
                    }
                }
            }
        }
        if (want_w) {
            new_buffer(want_w, want_h);
            if (g_still) for (int i = 0; i < g_w * g_h; i++) g_px[i] = 0xFF3A7BD5u;
            attach_commit(0, 0, g_w, g_h); want_w = want_h = 0;
        }
        g_frame++;
        if (mode == M_FULL) frame_full();
        else if (mode == M_SMALL) frame_small();
        else if (mode == M_SUB) frame_sub();
        usleep(16000);
    }
    return 0;
}
// gest mode (wl_shm_test gest): one maximized window that binds zwp_pointer_gestures_v1
// and writes what arrives (scroll with its source and stop, swipe, pinch, hold, buttons)
// to /dev/kmsg as "[wlg] ..." lines, for the touchpad's end to end test.
static void kmsg(const char* s) {
    int fd = open("/dev/kmsg", O_WRONLY);
    if (fd >= 0) { write(fd, s, strlen(s)); close(fd); }
}
#define GID_SEAT 40
#define GID_PTR 41
#define GID_GEST 42
#define GID_SWIPE 43
#define GID_PINCH 44
#define GID_HOLD 45

static int gest_main(void) {
    g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a; memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
    strcpy(a.sun_path, "/system/run/user/1000/wayland-0");
    if (g_fd < 0 || connect(g_fd, (struct sockaddr*)&a, sizeof(a)) < 0) { kmsg("[wlg] connect failed\n"); return 1; }
    uint32_t arg = ID_REGISTRY; wl_send(ID_DISPLAY, 1, &arg, 1);
    arg = ID_SYNC; wl_send(ID_DISPLAY, 0, &arg, 1);
    static uint8_t buf[8192];
    int have = 0, synced = 0, tries = 0;
    uint32_t seat = 0, gest = 0;
    while (!synced && tries++ < 4000) {
        int n = read(g_fd, buf + have, sizeof(buf) - have);
        if (n <= 0) { usleep(1000); continue; }
        have += n;
        int off = 0;
        while (have - off >= 8) {
            uint32_t obj = *(uint32_t*)(buf + off), hw = *(uint32_t*)(buf + off + 4);
            int sz = hw >> 16, op = hw & 0xffff;
            if (sz < 8 || off + sz > have) break;
            if (obj == ID_REGISTRY && op == 0) {
                uint32_t name = *(uint32_t*)(buf + off + 8), ilen = *(uint32_t*)(buf + off + 12);
                const char* iface = (const char*)(buf + off + 16);
                if (ilen && ilen < 64) {
                    if (!strcmp(iface, "wl_compositor")) g_name_compositor = name;
                    else if (!strcmp(iface, "xdg_wm_base")) g_name_xdgbase = name;
                    else if (!strcmp(iface, "wl_shm")) g_name_shm = name;
                    else if (!strcmp(iface, "wl_seat")) seat = name;
                    else if (!strcmp(iface, "zwp_pointer_gestures_v1")) gest = name;
                }
            } else if (obj == ID_SYNC && op == 0) synced = 1;
            off += sz;
        }
        if (off) { memmove(buf, buf + off, have - off); have -= off; }
    }
    if (!gest) kmsg("[wlg] no zwp_pointer_gestures_v1\n");
    wl_bind(g_name_compositor, "wl_compositor", 4, ID_COMPOSITOR);
    wl_bind(g_name_xdgbase, "xdg_wm_base", 1, ID_XDGBASE);
    wl_bind(g_name_shm, "wl_shm", 1, ID_SHM);
    wl_bind(seat, "wl_seat", 7, GID_SEAT);
    uint32_t p = GID_PTR; wl_send(GID_SEAT, 0, &p, 1);
    if (gest) {
        wl_bind(gest, "zwp_pointer_gestures_v1", 3, GID_GEST);
        uint32_t sw[2] = { GID_SWIPE, GID_PTR }; wl_send(GID_GEST, 0, sw, 2);
        uint32_t pn[2] = { GID_PINCH, GID_PTR }; wl_send(GID_GEST, 1, pn, 2);
        uint32_t ho[2] = { GID_HOLD, GID_PTR }; wl_send(GID_GEST, 3, ho, 2);
    }
    uint32_t a1 = ID_SURFACE; wl_send(ID_COMPOSITOR, 0, &a1, 1);
    uint32_t xa[2] = { ID_XDGSURF, ID_SURFACE }; wl_send(ID_XDGBASE, 2, xa, 2);
    uint32_t ta = ID_TOPLEVEL; wl_send(ID_XDGSURF, 1, &ta, 1);
    wl_send(ID_TOPLEVEL, 9, 0, 0);              // set_maximized
    wl_send(ID_SURFACE, 6, 0, 0);
    g_memfd = syscall(SYS_memfd_create, "wlg", 0);
    if (g_memfd < 0 || ftruncate(g_memfd, POOL) < 0) return 1;
    g_px = mmap(0, POOL, PROT_READ | PROT_WRITE, MAP_SHARED, g_memfd, 0);
    if (g_px == MAP_FAILED) return 1;
    for (int i = 0; i < W * H; i++) g_px[i] = 0xFF2E8B57u;
    shm_create_pool(g_memfd);
    uint32_t cb[6] = { ID_BUFFER, 0, W, H, STRIDE, 1 }; wl_send(ID_POOL, 0, cb, 6);
    int want_w = 0, want_h = 0, cur = ID_BUFFER, gw = W, gh = H, drawn = 0;
    int axis_n[2] = {0, 0}, axis_sum[2] = {0, 0}, pinches = 0, swipes = 0;
    int last_scale = 0;
    char m[128];
    for (long loop = 0; loop < 40000; loop++) {
        int n = recv(g_fd, buf + have, sizeof(buf) - have, MSG_DONTWAIT);
        if (n > 0) {
            have += n;
            int off = 0;
            while (have - off >= 8) {
                uint32_t obj = *(uint32_t*)(buf + off), hw = *(uint32_t*)(buf + off + 4);
                int sz = hw >> 16, op = hw & 0xffff;
                if (sz < 8 || off + sz > have) break;
                const uint32_t* v = (const uint32_t*)(buf + off + 8);
                if (obj == ID_XDGSURF && op == 0) {
                    uint32_t serial = v[0]; wl_send(ID_XDGSURF, 4, &serial, 1);
                } else if (obj == ID_TOPLEVEL && op == 0 && sz >= 16) {
                    if ((int)v[0] > 40 && (int)v[1] > 40) { want_w = v[0]; want_h = v[1]; }
                } else if (obj == ID_TOPLEVEL && op == 1) return 0;
                else if (obj == ID_XDGBASE && op == 0) { uint32_t s = v[0]; wl_send(ID_XDGBASE, 3, &s, 1); }
                else if (obj == GID_PTR && op == 3) {
                    snprintf(m, sizeof(m), "[wlg] button %u %s\n", v[2], v[3] ? "down" : "up"); kmsg(m);
                } else if (obj == GID_PTR && op == 4) {
                    int ax = v[1] & 1; axis_n[ax]++; axis_sum[ax] += (int)v[2];
                } else if (obj == GID_PTR && op == 6) {
                    static int said; if (v[0] == 1 && !said++) kmsg("[wlg] axis source finger\n");
                } else if (obj == GID_PTR && op == 7) {
                    int ax = v[1] & 1;
                    snprintf(m, sizeof(m), "[wlg] axis_stop %d events=%d sum256=%d\n", ax, axis_n[ax], axis_sum[ax]); kmsg(m);
                    axis_n[ax] = axis_sum[ax] = 0;
                } else if (obj == GID_SWIPE && op == 0) { snprintf(m, sizeof(m), "[wlg] swipe begin %u\n", v[3]); kmsg(m); swipes = 0; }
                else if (obj == GID_SWIPE && op == 1) swipes++;
                else if (obj == GID_SWIPE && op == 2) { snprintf(m, sizeof(m), "[wlg] swipe end cancelled=%u updates=%d\n", v[2], swipes); kmsg(m); }
                else if (obj == GID_PINCH && op == 0) { snprintf(m, sizeof(m), "[wlg] pinch begin %u\n", v[3]); kmsg(m); pinches = 0; }
                else if (obj == GID_PINCH && op == 1) { pinches++; last_scale = (int)v[3]; }
                else if (obj == GID_PINCH && op == 2) { snprintf(m, sizeof(m), "[wlg] pinch end updates=%d scale100=%d\n", pinches, last_scale * 100 / 256); kmsg(m); }
                else if (obj == GID_HOLD && op == 0) { snprintf(m, sizeof(m), "[wlg] hold begin %u\n", v[3]); kmsg(m); }
                else if (obj == GID_HOLD && op == 1) { snprintf(m, sizeof(m), "[wlg] hold end cancelled=%u\n", v[2]); kmsg(m); }
                off += sz;
            }
            if (off) { memmove(buf, buf + off, have - off); have -= off; }
        }
        if (want_w && (want_w != gw || want_h != gh)) {
            new_buffer(want_w, want_h);
            gw = want_w; gh = want_h;
            for (int i = 0; i < gw * gh; i++) g_px[i] = 0xFF2E8B57u;
            attach_commit(0, 0, gw, gh); drawn = 1;
            snprintf(m, sizeof(m), "[wlg] window %d x %d\n", gw, gh); kmsg(m);
        }
        want_w = want_h = 0;
        if (!drawn && loop == 200) {
            uint32_t at[3] = { (uint32_t)cur, 0, 0 }; wl_send(ID_SURFACE, 1, at, 3);
            uint32_t dm[4] = { 0, 0, W, H }; wl_send(ID_SURFACE, 2, dm, 4);
            wl_send(ID_SURFACE, 6, 0, 0); drawn = 1;
            wl_send(ID_TOPLEVEL, 9, 0, 0);      // maximize once it is up
            kmsg("[wlg] mapped\n");
        }
        usleep(3000);
    }
    return 0;
}

// bg mode (wl_shm_test bg <id> <mode>): one more toplevel for the gfx oracle's wayland states,
// titled "wlb<id>". mode 0 one still frame, 1 a full new frame every 16 ms, 2 a small moving
// square with its own damage. while /system/run/wlo_freeze says 1 it commits nothing.
static int bg_main(int id, int mode) {
    g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a; memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
    strcpy(a.sun_path, "/system/run/user/1000/wayland-0");
    if (g_fd < 0 || connect(g_fd, (struct sockaddr*)&a, sizeof(a)) < 0) { logs("wlb: connect failed\n"); return 1; }
    uint32_t arg = ID_REGISTRY; wl_send(ID_DISPLAY, 1, &arg, 1);
    arg = ID_SYNC; wl_send(ID_DISPLAY, 0, &arg, 1);
    uint8_t buf[8192];
    int have = 0, synced = 0, tries = 0;
    while (!synced && tries++ < 4000) {
        int n = read(g_fd, buf + have, sizeof(buf) - have);
        if (n <= 0) { usleep(1000); continue; }
        have += n;
        int off = 0;
        while (have - off >= 8) {
            uint32_t obj = *(uint32_t*)(buf + off), hw = *(uint32_t*)(buf + off + 4);
            int sz = hw >> 16, op = hw & 0xffff;
            if (sz < 8 || off + sz > have) break;
            if (obj == ID_REGISTRY && op == 0) {
                uint32_t name = *(uint32_t*)(buf + off + 8), ilen = *(uint32_t*)(buf + off + 12);
                const char* iface = (const char*)(buf + off + 16);
                if (ilen && ilen < 64) {
                    if (!strcmp(iface, "wl_compositor")) g_name_compositor = name;
                    else if (!strcmp(iface, "xdg_wm_base")) g_name_xdgbase = name;
                    else if (!strcmp(iface, "wl_shm")) g_name_shm = name;
                }
            } else if (obj == ID_SYNC && op == 0) synced = 1;
            off += sz;
        }
        if (off) { memmove(buf, buf + off, have - off); have -= off; }
    }
    wl_bind(g_name_compositor, "wl_compositor", 4, ID_COMPOSITOR);
    wl_bind(g_name_xdgbase, "xdg_wm_base", 1, ID_XDGBASE);
    wl_bind(g_name_shm, "wl_shm", 1, ID_SHM);
    uint32_t a1 = ID_SURFACE; wl_send(ID_COMPOSITOR, 0, &a1, 1);
    uint32_t xa[2] = { ID_XDGSURF, ID_SURFACE }; wl_send(ID_XDGBASE, 2, xa, 2);
    uint32_t ta = ID_TOPLEVEL; wl_send(ID_XDGSURF, 1, &ta, 1);
    { uint32_t m[5] = { ID_TOPLEVEL, (20u << 16) | 2, 5, 0, 0 }; memcpy(&m[3], "wlb0", 5); ((char*)&m[3])[3] = (char)('0' + id); write(g_fd, m, 20); }
    wl_send(ID_SURFACE, 6, 0, 0);
    const int w = 640, h = 420, bytes = w * h * 4;
    int fd = syscall(SYS_memfd_create, "wlb", 0);
    if (fd < 0 || ftruncate(fd, bytes) < 0) return 1;
    uint32_t* p = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return 1;
    const uint32_t base = id == 1 ? 0xFF2E7D32u : id == 2 ? 0xFFAD1457u : 0xFFEF6C00u;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) p[y * w + x] = ((x / 24 + y / 24) & 1) ? base : base ^ 0x00303030u;
    shm_create_pool_ex(fd, ID_POOL, bytes);
    uint32_t cb[6] = { ID_BUFFER, 0, (uint32_t)w, (uint32_t)h, (uint32_t)(w * 4), 1 }; wl_send(ID_POOL, 0, cb, 6);
    g_cur_buf = ID_BUFFER;
    attach_commit(0, 0, w, h);
    uint32_t f = 0; int sx = 0, sy = 0;
    for (long loop = 0; loop < 400000; loop++) {
        int n = recv(g_fd, buf, sizeof(buf), MSG_DONTWAIT);
        int off = 0;
        while (n - off >= 8) {
            uint32_t obj = *(uint32_t*)(buf + off), hw = *(uint32_t*)(buf + off + 4);
            int sz = hw >> 16, op = hw & 0xffff;
            if (sz < 8 || off + sz > n) break;
            if (obj == ID_XDGSURF && op == 0) { uint32_t s = *(uint32_t*)(buf + off + 8); wl_send(obj, 4, &s, 1); wl_send(ID_SURFACE, 6, 0, 0); }
            else if (obj == ID_TOPLEVEL && op == 1) return 0;
            else if (obj == ID_XDGBASE && op == 0) { uint32_t s = *(uint32_t*)(buf + off + 8); wl_send(ID_XDGBASE, 3, &s, 1); }
            off += sz;
        }
        usleep(16000);
        if (!mode) continue;
        { char c = '0'; int cf = open("/system/run/wlo_freeze", O_RDONLY); if (cf >= 0) { if (read(cf, &c, 1) != 1) c = '0'; close(cf); } if (c == '1') continue; }
        f++;
        if (mode == 1) {
            const uint32_t c = 0xFF000000u | ((f * 5u & 0xFF) << 16) | ((f * 9u & 0xFF) << 8) | (f * 3u & 0xFF);
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) p[y * w + x] = c ^ (uint32_t)((x / 40 + y / 40) & 1 ? 0x404040 : 0);
            attach_commit(0, 0, w, h);
        } else {
            const int ox = sx, oy = sy;
            sx = (int)(f * 7u % (uint32_t)(w - 48)); sy = (int)(f * 5u % (uint32_t)(h - 48));
            for (int y = 0; y < 48; y++) for (int x = 0; x < 48; x++) p[(oy + y) * w + ox + x] = (((ox + x) / 24 + (oy + y) / 24) & 1) ? base : base ^ 0x00303030u;
            for (int y = 0; y < 48; y++) for (int x = 0; x < 48; x++) p[(sy + y) * w + sx + x] = 0xFFFFFFFFu;
            uint32_t at[3] = { ID_BUFFER, 0, 0 }; wl_send(ID_SURFACE, 1, at, 3);
            uint32_t d1[4] = { (uint32_t)ox, (uint32_t)oy, 48, 48 }; wl_send(ID_SURFACE, 9, d1, 4);
            uint32_t d2[4] = { (uint32_t)sx, (uint32_t)sy, 48, 48 }; wl_send(ID_SURFACE, 9, d2, 4);
            wl_send(ID_SURFACE, 6, 0, 0);
        }
    }
    return 0;
}

// tests the compositor's send path when the client is slow, enabled by
// kurono.wltxtest=1. it fills the socket ring with many replies without reading,
// waits, then reads and checks the stream is intact.
static int sr_write_all(const void* b, int len) {
    const uint8_t* p = (const uint8_t*)b;
    int idle = 0;
    while (len > 0) {
        int w = (int)write(g_fd, p, len);
        if (w > 0) { p += w; len -= w; idle = 0; continue; }
        if (w < 0 && errno != EAGAIN && errno != EINTR) return -1;
        if (++idle > 2000) return -1;
        usleep(1000);
    }
    return 0;
}

static uint8_t g_sr_buf[1 << 16];
static int g_sr_len;

// read whatever arrives within ms; -1 on eof/error.
static int sr_fill(int ms) {
    struct pollfd pf = { g_fd, POLLIN, 0 };
    int r = poll(&pf, 1, ms);
    if (r <= 0) return 0;
    int n = (int)read(g_fd, g_sr_buf + g_sr_len, sizeof(g_sr_buf) - g_sr_len);
    if (n == 0) return -1;
    if (n < 0) return (errno == EAGAIN || errno == EINTR) ? 0 : -1;
    g_sr_len += n;
    return n;
}

static int slowread_main(int n) {
    char m[200];
    if (n <= 0) n = 20000;
    g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a; memset(&a, 0, sizeof(a)); a.sun_family = AF_UNIX;
    strcpy(a.sun_path, "/system/run/user/1000/wayland-0");
    if (g_fd < 0 || connect(g_fd, (struct sockaddr*)&a, sizeof(a)) < 0) {
        logs("[wltxtest] FAIL connect\n"); return 1;
    }
    uint32_t reg = ID_REGISTRY;
    wl_send(ID_DISPLAY, 1, &reg, 1);            // get_registry
    // n syncs in batches of 256, all on callback id 3: the compositor answers
    // and destroys each one before it reads the next request.
    static uint32_t batch[256 * 3];
    int sent = 0;
    while (sent < n) {
        int k = n - sent; if (k > 256) k = 256;
        for (int i = 0; i < k; i++) {
            batch[i * 3 + 0] = ID_DISPLAY;
            batch[i * 3 + 1] = (12u << 16) | 0;  // sync, size 12
            batch[i * 3 + 2] = ID_SYNC;
        }
        if (sr_write_all(batch, k * 12) < 0) {
            snprintf(m, sizeof(m), "[wltxtest] FAIL write after %d syncs errno=%d\n", sent, errno);
            logs(m); return 1;
        }
        sent += k;
    }
    snprintf(m, sizeof(m), "[wltxtest] sent %d syncs (%d reply bytes owed), sleeping 1 s\n", n, n * 12);
    logs(m);
    usleep(1000000);

    long total = 0;
    int globals = 0, dones = 0, deletes = 0, quiet = 0;
    uint32_t first = 0, last = 0;
    int want = n, extra_sent = 0;
    for (;;) {
        int r = sr_fill(500);
        if (r < 0) { snprintf(m, sizeof(m), "[wltxtest] FAIL eof after %ld bytes, %d of %d done\n", total, dones, n); logs(m); return 1; }
        if (r == 0) {
            if (++quiet >= 10) {
                snprintf(m, sizeof(m), "[wltxtest] FAIL stalled: %d of %d done, %ld bytes, %d globals\n", dones, want, total, globals);
                logs(m); return 1;
            }
        } else quiet = 0;
        int p = 0;
        while (g_sr_len - p >= 8) {
            uint32_t obj, hw;
            memcpy(&obj, g_sr_buf + p, 4); memcpy(&hw, g_sr_buf + p + 4, 4);
            int size = (int)(hw >> 16), op = (int)(hw & 0xFFFF);
            if (size < 8 || (size & 3) || size > 4096) {
                snprintf(m, sizeof(m), "[wltxtest] FAIL torn stream at byte %ld: obj=%u size=%d op=%d (after %d done)\n",
                         total + p, obj, size, op, dones);
                logs(m); return 1;
            }
            if (g_sr_len - p < size) break;
            if (obj == ID_REGISTRY && op == 0) {
                if (dones) { logs("[wltxtest] FAIL a global after the done events\n"); return 1; }
                globals++;
            } else if (obj == ID_SYNC && op == 0 && size == 12) {
                uint32_t s; memcpy(&s, g_sr_buf + p + 8, 4);
                if (dones && s != last + 1) {
                    snprintf(m, sizeof(m), "[wltxtest] FAIL serial gap: %u after %u (done %d of %d)\n", s, last, dones, want);
                    logs(m); return 1;
                }
                if (!dones) first = s;
                last = s; dones++;
            } else if (obj == ID_DISPLAY && op == 1) {
                deletes++;
            } else {
                snprintf(m, sizeof(m), "[wltxtest] FAIL unexpected event obj=%u op=%d size=%d\n", obj, op, size);
                logs(m); return 1;
            }
            p += size;
        }
        total += p;
        memmove(g_sr_buf, g_sr_buf + p, g_sr_len - p);
        g_sr_len -= p;
        if (dones == want) {
            if (extra_sent) break;
            // the connection is still alive and in order: one more round trip.
            wl_send(ID_DISPLAY, 0, (const uint32_t[]){ ID_SYNC }, 1);
            extra_sent = 1; want = n + 1;
        }
    }
    snprintf(m, sizeof(m), "[wltxtest] PASS n=%d bytes=%ld globals=%d serials=%u..%u delete_ids=%d\n",
             n, total, globals, first, last, deletes);
    logs(m);
    return 0;
}
// end of file.
