// wlfuzz - hostile wl_shm/xdg_shell client test for the Kurono compositor.
// kurono.wlfuzz=1: malformed lengths/opcodes, wrong object ids, wrong fd counts,
// tiny shm pools, negative strides, bad destroy orders, thousands of objects,
// disconnect mid-frame, seeded random packets on several clients at once, then
// a normal client must still commit and get its configure + buffer release.
#define _GNU_SOURCE
#include "only_kurono.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#define SOCK_PATH "/system/run/user/1000/wayland-0"
#define DISPLAY_ID 1
#define REGISTRY_ID 2
#define SYNC_ID 3

enum {
    G_COMP = 10, G_SUBCOMP = 11, G_SHM = 12, G_SEAT = 13, G_DATAMGR = 14,
    G_XDGWM = 15, G_DMABUF = 16, G_DECOMGR = 17, G_PRIMARY = 18, G_KDE = 19,
    O_SURF = 20, O_XDGSURF = 21, O_TOPLEVEL = 22, O_SURF2 = 23, O_SUBSURF = 24,
    O_REGION = 25, O_POOL = 30, O_BUF = 31
};

static int failures;
static void fail(const char *what) {
    failures++;
    fprintf(stderr, "[wlfuzz] FAIL %s (errno=%d)\n", what, errno);
    fflush(stderr);
}
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

struct Conn {
    int fd;
    int dead;
    uint8_t rx[65536];
    int rxlen;
    uint32_t gname[10];
    uint32_t gver[10];
    char giface[10][32];
    int ng;
    int memfd;
    uint8_t tx[16384];
    int txlen;
};

static uint32_t next_id = 100;

static int conn_open(struct Conn *c) {
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->memfd = -1;
    for (int t = 0; t < 100; t++) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strcpy(sa.sun_path, SOCK_PATH);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) { c->fd = fd; return 0; }
        close(fd);
        usleep(20000);
    }
    return -1;
}
static int flush_tx(struct Conn *c);
static void conn_close(struct Conn *c) {
    if (c->fd >= 0) flush_tx(c);
    if (c->fd >= 0) close(c->fd);
    if (c->memfd >= 0) close(c->memfd);
    c->fd = -1; c->memfd = -1; c->dead = 1;
}
static int flush_tx(struct Conn *c) {
    if (c->txlen <= 0 || c->dead || c->fd < 0) { c->txlen = 0; return 0; }
    int off = 0;
    while (off < c->txlen) {
        ssize_t n = write(c->fd, c->tx + off, (size_t)(c->txlen - off));
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; c->dead = 1; c->txlen = 0; return -1; }
        off += (int)n;
    }
    c->txlen = 0;
    return 0;
}
static int send_msg(struct Conn *c, uint32_t obj, uint16_t op, const void *args, int alen) {
    if (c->dead || c->fd < 0) return -1;
    int need = alen + 8;
    if (alen < 0 || need > (int)sizeof(c->tx)) return -1;
    if (c->txlen + need > (int)sizeof(c->tx)) {
        if (flush_tx(c) < 0) return -1;
    }
    uint8_t *p = c->tx + c->txlen;
    put32(p, obj);
    p[4] = (uint8_t)op; p[5] = (uint8_t)(op >> 8);
    p[6] = (uint8_t)need; p[7] = (uint8_t)(need >> 8);
    if (alen > 0) memcpy(p + 8, args, (size_t)alen);
    c->txlen += need;
    return 0;
}
static int send_words(struct Conn *c, uint32_t obj, uint16_t op, const uint32_t *w, int nw) {
    uint8_t b[1024];
    if (nw < 0 || nw > 250) return -1;
    for (int i = 0; i < nw; i++) put32(b + i * 4, w[i]);
    return send_msg(c, obj, op, b, nw * 4);
}
static int send_fds(struct Conn *c, uint32_t obj, uint16_t op, const void *args, int alen,
                    const int *fds, int nfds) {
    if (c->dead || c->fd < 0) return -1;
    if (flush_tx(c) < 0) return -1;
    if (nfds > 32) nfds = 32;
    uint8_t hdr[8];
    put32(hdr, obj);
    hdr[4] = (uint8_t)op; hdr[5] = (uint8_t)(op >> 8);
    hdr[6] = (uint8_t)(alen + 8); hdr[7] = (uint8_t)((alen + 8) >> 8);
    struct iovec iov[2] = { { hdr, 8 }, { (void *)args, (size_t)alen } };
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = iov; mh.msg_iovlen = alen > 0 ? 2 : 1;
    char cbuf[CMSG_SPACE(sizeof(int) * 32)];
    memset(cbuf, 0, sizeof(cbuf));
    if (nfds > 0) {
        mh.msg_control = cbuf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)nfds);
    }
    ssize_t n = sendmsg(c->fd, &mh, 0);
    if (n < 0) { c->dead = 1; return -1; }
    return 0;
}
static void drain(struct Conn *c) {
    if (c->dead || c->fd < 0) return;
    flush_tx(c);
    uint8_t b[8192];
    for (;;) {
        ssize_t n = recv(c->fd, b, sizeof(b), MSG_DONTWAIT);
        if (n > 0) continue;
        if (n == 0) { c->dead = 1; }
        break;
    }
    c->rxlen = 0;
}
static int main_loop_read(struct Conn *c, int timeout_ms, int (*on_event)(uint32_t, uint16_t, const uint8_t *, int, void *), void *ctx) {
    if (c->dead || c->fd < 0) return -1;
    if (flush_tx(c) < 0) return -1;
    struct pollfd p = { c->fd, POLLIN, 0 };
    int pr = poll(&p, 1, timeout_ms);
    if (pr <= 0) return 0;
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) { c->dead = 1; return -1; }
    for (;;) {
        if (c->rxlen >= (int)sizeof(c->rx)) c->rxlen = 0;
        ssize_t n = recv(c->fd, c->rx + c->rxlen, sizeof(c->rx) - (size_t)c->rxlen, MSG_DONTWAIT);
        if (n <= 0) break;
        c->rxlen += (int)n;
    }
    int off = 0;
    while (c->rxlen - off >= 8) {
        uint32_t obj = get32(c->rx + off);
        uint16_t op = (uint16_t)(c->rx[off + 4] | (c->rx[off + 5] << 8));
        int sz = c->rx[off + 6] | (c->rx[off + 7] << 8);
        if (sz < 8 || off + sz > c->rxlen) break;
        if (on_event) on_event(obj, op, c->rx + off + 8, sz - 8, ctx);
        off += sz;
    }
    if (off > 0) {
        memmove(c->rx, c->rx + off, (size_t)(c->rxlen - off));
        c->rxlen -= off;
    }
    return 1;
}

struct SyncWait { uint32_t want; int got; };
static int on_sync_event(uint32_t obj, uint16_t op, const uint8_t *a, int alen, void *ctx) {
    (void)a; (void)alen;
    struct SyncWait *sw = (struct SyncWait *)ctx;
    if (obj == sw->want && op == 0) sw->got = 1;
    return 0;
}
static int wait_sync(struct Conn *c, uint32_t id, int timeout_ms) {
    struct SyncWait sw = { id, 0 };
    uint32_t w = id;
    if (send_words(c, DISPLAY_ID, 0, &w, 1) < 0) return -1;
    for (int elapsed = 0; elapsed < timeout_ms; elapsed += 20) {
        int r = main_loop_read(c, 20, on_sync_event, &sw);
        if (r < 0) return -1;
        if (sw.got) return 0;
    }
    return -1;
}

static int bind_iface(struct Conn *c, uint32_t name, const char *iface, uint32_t ver, uint32_t newid) {
    uint8_t b[128];
    int slen = (int)strlen(iface) + 1;
    int padded = (slen + 3) & ~3;
    int p = 0;
    put32(b + p, name); p += 4;
    put32(b + p, (uint32_t)slen); p += 4;
    memset(b + p, 0, (size_t)padded);
    memcpy(b + p, iface, (size_t)slen - 1);
    p += padded;
    put32(b + p, ver); p += 4;
    put32(b + p, newid); p += 4;
    return send_msg(c, REGISTRY_ID, 0, b, p);
}
static int find_global(struct Conn *c, const char *want, uint32_t *name, uint32_t *ver) {
    for (int i = 0; i < c->ng; i++) {
        if (!strcmp(c->giface[i], want)) { *name = c->gname[i]; *ver = c->gver[i]; return 0; }
    }
    return -1;
}
struct RegParse { struct Conn *c; };
static int on_reg_event(uint32_t obj, uint16_t op, const uint8_t *a, int alen, void *ctx) {
    struct RegParse *rp = (struct RegParse *)ctx;
    if (obj != REGISTRY_ID || op != 0 || alen < 8) return 0;
    if (rp->c->ng >= 10) return 0;
    uint32_t name = get32(a);
    uint32_t slen = get32(a + 4);
    if (slen == 0 || slen > 31 || 8 + (int)((slen + 3) & ~3u) + 4 > alen) return 0;
    char *dst = rp->c->giface[rp->c->ng];
    memcpy(dst, a + 8, slen);
    dst[slen] = 0;
    uint32_t off = 8 + ((slen + 3) & ~3u);
    uint32_t ver = get32(a + off);
    rp->c->gname[rp->c->ng] = name;
    rp->c->gver[rp->c->ng] = ver;
    rp->c->ng++;
    return 0;
}
struct InitParse { struct Conn *c; struct SyncWait sw; };
static int on_init_event(uint32_t obj, uint16_t op, const uint8_t *a, int alen, void *ctx) {
    struct InitParse *ip = (struct InitParse *)ctx;
    struct RegParse rp = { ip->c };
    on_reg_event(obj, op, a, alen, &rp);
    on_sync_event(obj, op, a, alen, &ip->sw);
    return 0;
}
static int conn_init(struct Conn *c) {
    if (conn_open(c) < 0) return -1;
    uint32_t w = REGISTRY_ID;
    if (send_words(c, DISPLAY_ID, 1, &w, 1) < 0) return -1;
    w = SYNC_ID;
    if (send_words(c, DISPLAY_ID, 0, &w, 1) < 0) return -1;
    struct InitParse ip = { c, { SYNC_ID, 0 } };
    for (int elapsed = 0; elapsed < 5000 && !ip.sw.got; elapsed += 20) {
        if (main_loop_read(c, 20, on_init_event, &ip) < 0) return -1;
    }
    if (!ip.sw.got) return -1;
    return 0;
}
static int memfd_make(struct Conn *c, int bytes) {
    if (c->memfd >= 0) close(c->memfd);
    c->memfd = (int)syscall(SYS_memfd_create, "wlfuzz", 0);
    if (c->memfd < 0) return -1;
    if (ftruncate(c->memfd, bytes) < 0) return -1;
    void *p = mmap(0, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, c->memfd, 0);
    if (p != MAP_FAILED) {
        memset(p, 0x55, (size_t)bytes < 65536 ? (size_t)bytes : 65536);
        munmap(p, (size_t)bytes);
    }
    return 0;
}
static int create_pool(struct Conn *c, uint32_t pid, uint32_t size, int fd, int nfds) {
    uint32_t a[2] = { pid, size };
    uint8_t b[8]; put32(b, a[0]); put32(b + 4, a[1]);
    if (nfds > 0) {
        int fs[4];
        for (int i = 0; i < nfds && i < 4; i++) fs[i] = fd;
        return send_fds(c, G_SHM, 0, b, 8, fs, nfds);
    }
    return send_msg(c, G_SHM, 0, b, 8);
}
static int create_buf(struct Conn *c, uint32_t pool, uint32_t bid, uint32_t off,
                      int32_t w, int32_t h, uint32_t stride, uint32_t fmt) {
    uint32_t a[6] = { bid, off, (uint32_t)w, (uint32_t)h, stride, fmt };
    return send_words(c, pool, 0, a, 6);
}
static int attach_commit(struct Conn *c, uint32_t surf, uint32_t buf) {
    uint32_t at[3] = { buf, 0, 0 };
    if (send_words(c, surf, 1, at, 3) < 0) return -1;
    uint32_t dm[4] = { 0, 0, 0x7fffffff, 0x7fffffff };
    if (send_words(c, surf, 2, dm, 4) < 0) return -1;
    return send_words(c, surf, 6, NULL, 0);
}
static int ctx_basic(struct Conn *c) {
    if (conn_init(c) < 0) return -1;
    uint32_t nm, vr;
    int ok = 1;
    if (find_global(c, "wl_compositor", &nm, &vr) == 0) ok &= bind_iface(c, nm, "wl_compositor", 4, G_COMP) == 0; else ok = 0;
    if (find_global(c, "wl_subcompositor", &nm, &vr) == 0) bind_iface(c, nm, "wl_subcompositor", 1, G_SUBCOMP);
    if (find_global(c, "wl_shm", &nm, &vr) == 0) ok &= bind_iface(c, nm, "wl_shm", 1, G_SHM) == 0; else ok = 0;
    if (find_global(c, "wl_seat", &nm, &vr) == 0) bind_iface(c, nm, "wl_seat", vr > 7 ? 7 : vr, G_SEAT);
    if (find_global(c, "wl_data_device_manager", &nm, &vr) == 0) bind_iface(c, nm, "wl_data_device_manager", vr > 3 ? 3 : vr, G_DATAMGR);
    if (find_global(c, "xdg_wm_base", &nm, &vr) == 0) ok &= bind_iface(c, nm, "xdg_wm_base", vr > 3 ? 3 : vr, G_XDGWM) == 0; else ok = 0;
    if (find_global(c, "zwp_linux_dmabuf_v1", &nm, &vr) == 0) bind_iface(c, nm, "zwp_linux_dmabuf_v1", 3, G_DMABUF);
    if (find_global(c, "zxdg_decoration_manager_v1", &nm, &vr) == 0) bind_iface(c, nm, "zxdg_decoration_manager_v1", 1, G_DECOMGR);
    if (find_global(c, "zwp_primary_selection_device_manager_v1", &nm, &vr) == 0) bind_iface(c, nm, "zwp_primary_selection_device_manager_v1", 1, G_PRIMARY);
    if (find_global(c, "org_kde_kwin_server_decoration_manager", &nm, &vr) == 0) bind_iface(c, nm, "org_kde_kwin_server_decoration_manager", 1, G_KDE);
    if (!ok) return -1;
    uint32_t id = O_SURF;
    send_words(c, G_COMP, 0, &id, 1);
    uint32_t xs[2] = { O_XDGSURF, O_SURF };
    send_words(c, G_XDGWM, 2, xs, 2);
    id = O_TOPLEVEL;
    send_words(c, O_XDGSURF, 1, &id, 1);
    id = O_SURF2;
    send_words(c, G_COMP, 0, &id, 1);
    uint32_t sub[3] = { O_SUBSURF, O_SURF2, O_SURF };
    send_words(c, G_SUBCOMP, 1, sub, 3);
    id = O_REGION;
    send_words(c, G_COMP, 1, &id, 1);
    if (memfd_make(c, 1 << 20) < 0) return -1;
    create_pool(c, O_POOL, 1 << 20, c->memfd, 1);
    create_buf(c, O_POOL, O_BUF, 0, 64, 64, 256, 1);
    drain(c);
    return 0;
}

static void word_test(struct Conn *c, uint32_t obj, uint16_t op, int nw, int pat) {
    uint32_t w[12];
    if (nw > 12) nw = 12;
    for (int i = 0; i < nw; i++) {
        if (pat == 0) w[i] = 0;
        else if (pat == 1) w[i] = 0xFFFFFFFFu;
        else if (pat == 2) w[i] = 0x80000000u;
        else w[i] = (uint32_t)(i + 1);
    }
    send_words(c, obj, op, w, nw);
}
struct SweepTarget { uint32_t obj; int maxop; const char *name; };
static void sweep_lengths(void) {
    static const struct SweepTarget t[] = {
        { DISPLAY_ID, 3, "display" }, { REGISTRY_ID, 2, "registry" }, { G_COMP, 2, "comp" },
        { G_SUBCOMP, 2, "subcomp" }, { G_SHM, 2, "shm" }, { G_SEAT, 4, "seat" },
        { G_DATAMGR, 3, "data_mgr" }, { G_XDGWM, 4, "xdg_wm_base" }, { G_DMABUF, 4, "dmabuf" },
        { G_DECOMGR, 3, "decomgr" }, { G_PRIMARY, 3, "primary_mgr" }, { G_KDE, 2, "kde_mgr" },
        { O_SURF, 11, "surface" }, { O_XDGSURF, 5, "xdg_surface" }, { O_TOPLEVEL, 16, "toplevel" },
        { O_SUBSURF, 6, "subsurface" }, { O_REGION, 3, "region" }, { O_POOL, 2, "shm_pool" }, { O_BUF, 1, "buffer" },
    };
    for (size_t ti = 0; ti < sizeof(t) / sizeof(t[0]); ti++) {
        struct Conn c;
        if (ctx_basic(&c) < 0) { fail("sweep connect"); conn_close(&c); continue; }
        for (int op = t[ti].maxop; op >= 0; op--) {
            for (int nw = 0; nw <= 10; nw++) {
                for (int pat = 0; pat < 4; pat++) {
                    word_test(&c, t[ti].obj, (uint16_t)op, nw, pat);
                    if (c.dead) break;
                }
                if (c.dead) break;
            }
            if (c.dead) break;
            drain(&c);
        }
        if (!c.dead) {
            uint32_t sid = next_id++;
            if (wait_sync(&c, sid, 1500) < 0) fail(t[ti].name);
        }
        conn_close(&c);
    }
}

static void flush_fd_tests(void) {
    struct Conn c;
    if (ctx_basic(&c) < 0) { fail("fd connect"); conn_close(&c); return; }
    if (memfd_make(&c, 4096) == 0) {
        create_pool(&c, 40, 4096, c.memfd, 1);
        create_buf(&c, 40, 41, 0, 64, 64, 256, 1);      // larger than the pool
        attach_commit(&c, O_SURF, 41);
    }
    if (memfd_make(&c, 1 << 20) == 0) {
        create_pool(&c, 42, 64, c.memfd, 1);            // declared tiny, backing large
        create_buf(&c, 42, 43, 0, 64, 64, 256, 1);
        attach_commit(&c, O_SURF, 43);
        create_pool(&c, 44, 0, c.memfd, 1);
        create_buf(&c, 44, 45, 0, 1, 1, 4, 1);
        attach_commit(&c, O_SURF, 45);
    }
    if (memfd_make(&c, 32) == 0) {
        create_pool(&c, 46, 65536, c.memfd, 1);
        create_buf(&c, 46, 47, 0, 1, 1, 4, 1);
        attach_commit(&c, O_SURF, 47);
        create_buf(&c, 46, 48, 0, 16, 16, 64, 1);
        attach_commit(&c, O_SURF, 48);
    }
    // wrong fd counts: none, one extra, many
    create_pool(&c, 49, 4096, -1, 0);
    create_buf(&c, 49, 50, 0, 16, 16, 64, 1);
    attach_commit(&c, O_SURF, 50);
    if (memfd_make(&c, 1 << 20) == 0) {
        create_pool(&c, 51, 1 << 20, c.memfd, 2);
        create_pool(&c, 52, 1 << 20, -1, 0);
        create_buf(&c, 52, 53, 0, 16, 16, 64, 1);
        attach_commit(&c, O_SURF, 53);
        create_pool(&c, 54, 1 << 20, c.memfd, 4);
        int fs[32]; for (int i = 0; i < 32; i++) fs[i] = c.memfd;
        send_fds(&c, G_SHM, 0, (uint8_t[]){ 55,0,0,0, 0,0,16,0 }, 8, fs, 32);
    }
    if (memfd_make(&c, 65536) == 0) {
        int pfd[2]; if (pipe(pfd) == 0) {
            create_pool(&c, 56, 64, pfd[0], 1);
            close(pfd[0]); close(pfd[1]);
        }
        create_pool(&c, 57, 1 << 20, c.memfd, 1);
        // negative stride, zero dims, huge dims, overflow offsets
        create_buf(&c, 57, 58, 0, 16, 16, 0xFFFFFFC0u, 1);
        attach_commit(&c, O_SURF, 58);
        create_buf(&c, 57, 59, 0xFFFFFFF0u, 16, 16, 64, 1);
        create_buf(&c, 57, 60, 0, 16, 16, 0, 1);
        create_buf(&c, 57, 61, 0, 0, 16, 0, 1);
        create_buf(&c, 57, 62, 0, 16, 0, 64, 1);
        create_buf(&c, 57, 63, 0, -1, 16, 64, 1);
        create_buf(&c, 57, 64, 0, 16, -1, 64, 1);
        create_buf(&c, 57, 65, 0, 0x7fffffff, 1, 4, 1);
        create_buf(&c, 57, 66, 0, 1, 0x7fffffff, 4, 1);
        create_buf(&c, 57, 67, 0, 16384, 1024, 65536, 0xffffffffu);
        attach_commit(&c, O_SURF, 67);
        uint32_t rs[1] = { 0xFFFFFFFFu };
        send_words(&c, 57, 2, rs, 1);                    // pool resize huge
        create_buf(&c, 57, 68, 0, 1, 1, 4, 1);
        attach_commit(&c, O_SURF, 68);
    }
    // destroy orders
    if (memfd_make(&c, 1 << 20) == 0) {
        create_pool(&c, 70, 1 << 20, c.memfd, 1);
        create_buf(&c, 70, 71, 0, 16, 16, 64, 1);
        uint32_t z = 0;
        send_words(&c, 70, 1, NULL, 0);                  // destroy pool before buffer
        attach_commit(&c, O_SURF, 71);
        send_words(&c, 71, 0, NULL, 0);                  // destroy buffer
        attach_commit(&c, O_SURF, 71);
        send_words(&c, 71, 0, NULL, 0);                  // double destroy
        send_words(&c, 70, 1, NULL, 0);
        create_pool(&c, 70, 1 << 20, c.memfd, 1);        // reuse ids
        create_buf(&c, 70, 71, 0, 16, 16, 64, 1);
        attach_commit(&c, O_SURF, 71);
        send_words(&c, O_SURF, 0, NULL, 0);              // destroy surface first
        attach_commit(&c, O_SURF, 71);
        send_words(&c, O_SURF, 6, NULL, 0);
        send_words(&c, O_XDGSURF, 0, NULL, 0);
        send_words(&c, O_TOPLEVEL, 0, NULL, 0);
        send_words(&c, O_SUBSURF, 0, NULL, 0);
        send_words(&c, O_SURF2, 0, NULL, 0);
        send_words(&c, 70, 1, NULL, 0);
        send_words(&c, 71, 0, NULL, 0);
        (void)z;
    }
    for (int i = 0; i < 20; i++) {
        if (memfd_make(&c, 4096) == 0) {
            create_pool(&c, 80 + (uint32_t)(i % 4), 4096, c.memfd, 1 + (i % 3));
            create_buf(&c, 80 + (uint32_t)(i % 4), 90 + (uint32_t)(i % 8), 0, 16, 16, 64, 1);
            attach_commit(&c, O_SURF, 90 + (uint32_t)(i % 8));
        }
    }
    if (memfd_make(&c, 4096) == 0) {
        create_pool(&c, 99, 4096, c.memfd, 1);
        create_buf(&c, 99, 98, 0, 16, 16, 64, 1);
        // bad args with an fd attached (fd must not be consumed)
        send_fds(&c, DISPLAY_ID, 0, (uint8_t[]){ 0xB0,0,0,0 }, 4, &c.memfd, 1);
        create_pool(&c, 97, 4096, c.memfd, 1);
        create_buf(&c, 97, 96, 0, 16, 16, 64, 1);
        attach_commit(&c, O_SURF, 96);
    }
    drain(&c);
    uint32_t sid = next_id++;
    if (wait_sync(&c, sid, 3000) < 0) fail("fd/shm tests server sync");
    conn_close(&c);
}

static void test_object_flood(void) {
    struct Conn c;
    if (ctx_basic(&c) < 0) { fail("flood connect"); conn_close(&c); return; }
    for (int i = 0; i < 1500; i++) {
        uint32_t id = 1000u + (uint32_t)i;
        send_words(&c, G_COMP, 0, &id, 1);
        if ((i & 63) == 63) drain(&c);
    }
    drain(&c);
    for (int i = 0; i < 1500; i++) {
        uint32_t id = 1000u + (uint32_t)i;
        send_words(&c, id, 0, NULL, 0);
        if ((i & 63) == 63) drain(&c);
    }
    for (int round = 0; round < 6; round++) {
        for (int i = 0; i < 700; i++) {
            uint32_t id = 2000u + (uint32_t)(round * 1000 + i);
            send_words(&c, G_COMP, 1, &id, 1);           // region
            if ((i & 63) == 63) drain(&c);
        }
        drain(&c);
        for (int i = 0; i < 700; i++) {
            uint32_t id = 2000u + (uint32_t)(round * 1000 + i);
            send_words(&c, id, 0, NULL, 0);
        }
        drain(&c);
    }
    for (int i = 0; i < 1200; i++) {
        uint32_t id = 300000u + (uint32_t)i;
        send_words(&c, DISPLAY_ID, 0, &id, 1);          // callbacks: one-shot churn
        if ((i & 31) == 31) drain(&c);
    }
    drain(&c);
    uint32_t sid = next_id++;
    if (wait_sync(&c, sid, 5000) < 0) fail("object flood server sync");
    conn_close(&c);
}

struct RandCtx { struct Conn c; uint32_t ids[48]; uint16_t ifaces[48]; int nids; uint32_t rng; };
static uint32_t rnd(struct RandCtx *r) {
    uint32_t x = r->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    r->rng = x;
    return x;
}
static void rand_ctx_open(struct RandCtx *r, uint32_t seed) {
    memset(r, 0, sizeof(*r));
    r->rng = seed ? seed : 1;
    if (ctx_basic(&r->c) < 0) { fail("random ctx connect"); return; }
    static const struct { uint16_t id, iface; } base[] = {
        { DISPLAY_ID, 1 }, { REGISTRY_ID, 2 }, { G_COMP, 3 }, { G_SUBCOMP, 4 }, { G_SHM, 5 },
        { G_SEAT, 6 }, { G_DATAMGR, 7 }, { G_XDGWM, 8 }, { G_DMABUF, 9 }, { G_DECOMGR, 10 },
        { G_PRIMARY, 11 }, { G_KDE, 12 }, { O_SURF, 13 }, { O_XDGSURF, 14 }, { O_TOPLEVEL, 15 },
        { O_SURF2, 16 }, { O_SUBSURF, 17 }, { O_REGION, 18 }, { O_POOL, 19 }, { O_BUF, 20 },
    };
    for (size_t i = 0; i < sizeof(base) / sizeof(base[0]); i++) { r->ids[r->nids] = base[i].id; r->ifaces[r->nids++] = base[i].iface; }
}
static void random_fuzz(void) {
    struct RandCtx r[3];
    for (int i = 0; i < 3; i++) rand_ctx_open(&r[i], 0xC0FFEEu + (uint32_t)i * 7919u);
    for (int it = 0; it < 12000; it++) {
        int ci = (int)(r[0].rng % 3);
        struct RandCtx *rc = &r[ci];
        if (it % 700 == 0) {
            uint32_t seed = rc->rng + 12345u;
            conn_close(&rc->c);
            rand_ctx_open(rc, seed);
            if (rc->c.dead) { fail("random reopen"); break; }
            continue;
        }
        if (rc->c.dead) { rand_ctx_open(rc, rc->rng + 99u); continue; }
        uint32_t rv = rnd(rc);
        if (rv % 97 == 0) {
            // malformed framing (bad size/alignment) must drop only this client
            uint8_t bad[16]; memset(bad, 0xA5, sizeof(bad));
            uint16_t sz = (uint16_t[]){ 0, 4, 7, 12, 4097, 65535 }[(rv >> 8) % 6];
            bad[6] = (uint8_t)sz; bad[7] = (uint8_t)(sz >> 8);
            send_msg(&rc->c, rc->ids[(rv >> 4) % (uint32_t)rc->nids], 0, bad, 8);
            usleep(1000);
            conn_close(&rc->c);
            rand_ctx_open(rc, rc->rng + 1u);
            continue;
        }
        int ni = (int)(rnd(rc) % (uint32_t)rc->nids);
        uint32_t obj = rc->ids[ni];
        uint16_t op = (uint16_t)(rnd(rc) % 18u);
        int nw = (int)(rnd(rc) % 13u);
        uint32_t w[12];
        for (int k = 0; k < nw; k++) {
            uint32_t x = rnd(rc);
            switch (x % 8) {
                case 0: w[k] = 0; break;
                case 1: w[k] = 1; break;
                case 2: w[k] = 0xFFFFFFFFu; break;
                case 3: w[k] = 0x80000000u; break;
                case 4: w[k] = 0x7FFFFFFFu; break;
                case 5: w[k] = x % 2048u; break;
                default: w[k] = x; break;
            }
        }
        if ((rv & 0x3FF) == 7 && rc->c.memfd >= 0) {
            send_fds(&rc->c, obj, op, w, nw * 4, &rc->c.memfd, 1 + (int)((rv >> 20) % 3));
        } else {
            send_words(&rc->c, obj, op, w, nw);
        }
        if ((it % 200) == 0) for (int i = 0; i < 3; i++) drain(&r[i].c);
    }
    for (int i = 0; i < 3; i++) {
        if (!r[i].c.dead) {
            uint32_t sid = next_id++;
            if (wait_sync(&r[i].c, sid, 3000) < 0) fail("random client sync");
        }
        conn_close(&r[i].c);
    }
}

struct NormalState {
    uint32_t surf, xs, xdg, frame, buf;
    int got_configure, got_release, got_frame;
    struct Conn *c;
};
static int on_normal_event(uint32_t obj, uint16_t op, const uint8_t *a, int alen, void *ctx) {
    struct NormalState *ns = (struct NormalState *)ctx;
    (void)alen;
    if ((obj == ns->xs) && op == 0 && alen >= 4) {
        ns->got_configure = 1;
        uint32_t s = get32(a);
        send_words(ns->c, obj, 4, &s, 1);                // ack_configure
    } else if (obj == ns->xdg && op == 0) {
        ns->got_configure = 1;
    } else if (obj == ns->buf && op == 0) {
        ns->got_release = 1;
    } else if (obj == ns->frame && op == 0) {
        ns->got_frame = 1;
    }
    return 0;
}

struct WatchState { uint32_t obj; int saw; };
static int on_watch_event(uint32_t obj, uint16_t op, const uint8_t *a, int alen, void *ctx) {
    (void)op; (void)a; (void)alen;
    struct WatchState *w = (struct WatchState *)ctx;
    if (obj == w->obj) w->saw++;
    return 0;
}
static int watch_obj(struct Conn *c, uint32_t obj, int ms) {
    struct WatchState w = { obj, 0 };
    for (int elapsed = 0; elapsed < ms; elapsed += 20) {
        if (c->dead) break;
        if (main_loop_read(c, 20, on_watch_event, &w) < 0) break;
    }
    return w.saw;
}

static void framing_drop_test(void) {
    struct Conn c;
    c.fd = -1; c.memfd = -1; c.dead = 0;
    for (int t = 0; t < 100 && conn_open(&c) < 0; t++) usleep(20000);
    if (c.fd < 0) { fail("framing connect"); return; }
    uint8_t buf[24576];
    memset(buf, 0xA5, sizeof(buf));
    put32(buf, DISPLAY_ID);
    buf[4] = 0; buf[5] = 0; buf[6] = 4; buf[7] = 0;       // bad size < 8
    int off = 0;
    while (off < (int)sizeof(buf)) {
        ssize_t n = write(c.fd, buf + off, (size_t)((int)sizeof(buf) - off));
        if (n <= 0) break;
        off += (int)n;
    }
    usleep(100000);
    conn_close(&c);
    struct Conn chk;
    if (ctx_basic(&chk) < 0) { fail("server dead after framing drop"); return; }
    uint32_t sid = next_id++;
    if (wait_sync(&chk, sid, 2500) < 0) fail("framing server sync");
    conn_close(&chk);
}

static void semantic_tests(void) {
    struct Conn c;
    if (ctx_basic(&c) < 0) { fail("semantic connect"); conn_close(&c); return; }
    drain(&c);
    uint32_t dup = O_POOL;
    send_words(&c, O_XDGSURF, 1, &dup, 1);               // get_toplevel on an in-use id
    if (watch_obj(&c, O_POOL, 300)) fail("duplicate object id acc");
    drain(&c);
    if (memfd_make(&c, 1 << 20) == 0) {
        create_pool(&c, 77, 64, c.memfd, 1);             // declared 64 bytes
        create_buf(&c, 77, 78, 0, 64, 64, 256, 1);       // needs 16 KiB
        attach_commit(&c, O_SURF, 78);
        if (watch_obj(&c, 78, 300)) fail("buffer larger than pool acc");
    }
    drain(&c);
    uint32_t sid = next_id++;
    if (wait_sync(&c, sid, 2000) < 0) fail("semantic server sync");
    conn_close(&c);
}


static int send_wl_str(struct Conn *c, uint32_t obj, uint16_t op, const char *s, int slen) {
    int n = slen + 1;
    int padded = (n + 3) & ~3;
    uint8_t b[512];
    if (4 + padded > (int)sizeof(b)) return -1;
    memset(b, 0, (size_t)(4 + padded));
    put32(b, (uint32_t)n);
    if (slen > 0) memcpy(b + 4, s, (size_t)slen);
    return send_msg(c, obj, op, b, 4 + padded);
}
static int clip_receive_fd(struct Conn *c, uint32_t offer, const char *mime, const int *fds, int nfds) {
    int slen = (int)strlen(mime);
    int n = slen + 1;
    int padded = (n + 3) & ~3;
    uint8_t b[512];
    if (4 + padded > (int)sizeof(b)) return -1;
    memset(b, 0, (size_t)(4 + padded));
    put32(b, (uint32_t)n);
    memcpy(b + 4, mime, (size_t)slen);
    if (nfds > 0) return send_fds(c, offer, 1, b, 4 + padded, fds, nfds);
    return send_msg(c, offer, 1, b, 4 + padded);
}
struct OfferWait { uint32_t dev; uint32_t offer; int mimes; int selection; };
static int on_offer_ev(uint32_t obj, uint16_t op, const uint8_t *a, int alen, void *ctx) {
    struct OfferWait *ow = (struct OfferWait *)ctx;
    if (obj == ow->dev && op == 0 && alen >= 4) {
        ow->offer = get32(a);
    } else if (ow->offer && obj == ow->offer && op == 0) {
        ow->mimes++;
    } else if (obj == ow->dev && op == 5 && alen >= 4) {
        ow->selection = 1;
    }
    return 0;
}
struct OfferCtx { struct OfferWait *ow; };
static int on_offer_wrap(uint32_t obj, uint16_t op, const uint8_t *a, int alen, void *ctx) {
    struct OfferCtx *oc = (struct OfferCtx *)ctx;
    return on_offer_ev(obj, op, a, alen, oc->ow);
}
static int wait_offer(struct Conn *c, uint32_t dev, struct OfferWait *ow, int timeout_ms) {
    memset(ow, 0, sizeof(*ow));
    ow->dev = dev;
    struct OfferCtx oc = { ow };
    for (int elapsed = 0; elapsed < timeout_ms && !(ow->offer && ow->mimes > 0); elapsed += 20) {
        if (c->dead) break;
        if (main_loop_read(c, 20, on_offer_wrap, &oc) < 0) break;
    }
    return ow->offer && ow->mimes > 0;
}
static int clip_make_focus_target(struct Conn *t, uint32_t dev, uint32_t surf, uint32_t xs, uint32_t top) {
    if (ctx_basic(t) < 0) return -1;
    uint32_t d[2] = { dev, G_SEAT };
    send_words(t, G_DATAMGR, 1, d, 2);
    uint32_t s = surf; send_words(t, G_COMP, 0, &s, 1);
    uint32_t xa[2] = { xs, surf }; send_words(t, G_XDGWM, 2, xa, 2);
    uint32_t tl = top; send_words(t, xs, 1, &tl, 1);
    attach_commit(t, surf, O_BUF);
    drain(t);
    return 0;
}
static void clipboard_tests(void) {
    struct Conn t, o;
    if (clip_make_focus_target(&t, 403, 400, 401, 402) < 0) { fail("clip target connect"); conn_close(&t); return; }
    if (ctx_basic(&o) < 0) { fail("clip owner connect"); conn_close(&t); conn_close(&o); return; }
    const uint32_t src = 404, odev = 405;
    send_words(&o, G_DATAMGR, 0, &src, 1);
    send_wl_str(&o, src, 0, "text/plain;charset=utf-8", 24);
    uint32_t od[2] = { odev, G_SEAT };
    send_words(&o, G_DATAMGR, 1, od, 2);
    uint32_t sel[2] = { src, 1 };
    send_words(&o, odev, 1, sel, 2);
    drain(&o);
    struct OfferWait ow;
    if (!wait_offer(&t, 403, &ow, 2500)) fail("no data offer beside");
    else {
        // a focused target gets an offer and a selection; never read its socket again.
        for (int i = 0; i < 48; i++) {
            if (memfd_make(&t, 4096) < 0) break;
            int fd = t.memfd; t.memfd = -1;
            clip_receive_fd(&t, ow.offer, "text/plain;charset=utf-8", &fd, 1);
            close(fd);
        }
        // huge/zero mime lengths with an fd: the pass still must be released.
        {
            uint8_t bad[16] = { 0 };
            put32(bad, 0xFFFFFFFFu);
            if (memfd_make(&t, 4096) == 0) {
                int fd = t.memfd; t.memfd = -1;
                send_fds(&t, ow.offer, 1, bad, 4, &fd, 1);
                close(fd);
            }
            put32(bad, 0);
            if (memfd_make(&t, 4096) == 0) {
                int fd = t.memfd; t.memfd = -1;
                send_fds(&t, ow.offer, 1, bad, 4, &fd, 1);
                close(fd);
            }
        }
        // wrong fd count: two memfds on one receive.
        if (memfd_make(&t, 4096) == 0) {
            int fd = t.memfd; t.memfd = -1;
            int fds[2] = { fd, fd };
            clip_receive_fd(&t, ow.offer, "text/plain;charset=utf-8", fds, 2);
            close(fd);
        }
        // no fd (null receive) then a cut mime.
        clip_receive_fd(&t, ow.offer, "text/plain;charset=utf-8", NULL, 0);
        clip_receive_fd(&t, ow.offer, "", NULL, 0);
        // owner changes selection many times while target never reads.
        for (int i = 0; i < 300; i++) {
            uint32_t s2[2] = { src, (uint32_t)(i + 2) };
            send_words(&o, odev, 1, s2, 2);
        }
        drain(&o);
        // every offer opcode with empty/cut/huge args, then destroy the target.
        for (int op = 4; op >= 0; op--)
            for (int nw = 0; nw <= 6; nw++)
                for (int pat = 0; pat < 3; pat++)
                    word_test(&t, ow.offer, (uint16_t)op, nw, pat);
        // drag and drop requests are ignored, but wrong sizes must not hurt.
        for (int op = 0; op <= 2; op++)
            for (int nw = 0; nw <= 6; nw++) word_test(&o, odev, (uint16_t)op, nw, 1);
    }
    // source gone while selection active, then stale receive and wrong destroy order.
    send_words(&o, src, 1, NULL, 0);
    drain(&o);
    if (memfd_make(&t, 4096) == 0) {
        int fd = t.memfd; t.memfd = -1;
        clip_receive_fd(&t, ow.offer, "text/plain;charset=utf-8", &fd, 1);
        close(fd);
    }
    send_words(&t, 403, 2, NULL, 0);
    send_words(&t, 403, 2, NULL, 0);
    send_words(&o, odev, 2, NULL, 0);
    send_words(&o, odev, 2, NULL, 0);
    send_words(&o, G_DATAMGR, 0, &src, 1);
    send_words(&o, 404, 1, NULL, 0);
    send_words(&o, 404, 1, NULL, 0);
    drain(&t); drain(&o);
    conn_close(&t); conn_close(&o);

    // a fresh client probing the manager/source/device request space with cut args
    struct Conn h;
    if (ctx_basic(&h) < 0) { fail("clip sweep connect"); conn_close(&h); return; }
    for (int op = 0; op <= 2; op++)
        for (int nw = 0; nw <= 8; nw++)
            for (int pat = 0; pat < 4; pat++) word_test(&h, G_DATAMGR, (uint16_t)op, nw, pat);
    uint32_t hs = 500, hd = 501;
    send_words(&h, G_DATAMGR, 0, &hs, 1);
    send_words(&h, G_DATAMGR, 1, (uint32_t[]){hd, G_SEAT}, 2);
    for (int op = 0; op <= 2; op++)
        for (int nw = 0; nw <= 8; nw++) word_test(&h, hs, (uint16_t)op, nw, 1);
    for (int op = 0; op <= 2; op++)
        for (int nw = 0; nw <= 8; nw++) word_test(&h, hd, (uint16_t)op, nw, 1);
    send_wl_str(&h, hs, 0, "", 0);
    send_wl_str(&h, hs, 0, "x", 1);
    send_wl_str(&h, hs, 0, "text/plain;charset=utf-8", 24);
    uint32_t nh = 600;
    send_words(&h, hd, 1, (uint32_t[]){ nh, 1 }, 2);       // source from another client
    drain(&h);
    conn_close(&h);

    struct Conn chk;
    if (ctx_basic(&chk) < 0) { fail("clip server dead"); conn_close(&chk); return; }
    uint32_t sid = next_id++;
    if (wait_sync(&chk, sid, 2500) < 0) fail("clip server sync");
    conn_close(&chk);
}

static int normal_client(void) {
    struct Conn c;
    if (ctx_basic(&c) < 0) { fail("normal connect"); conn_close(&c); return -1; }
    int w = 160, h = 120, bytes = w * h * 4;
    if (memfd_make(&c, bytes) < 0) { fail("normal memfd"); conn_close(&c); return -1; }
    void *p = mmap(0, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, c.memfd, 0);
    if (p != MAP_FAILED) { memset(p, 0x7F, (size_t)bytes); munmap(p, (size_t)bytes); }
    uint32_t pool = 200, buf = 201, surf = 210, xs = 211, xdg = 212, frame = 213;
    create_pool(&c, pool, (uint32_t)bytes, c.memfd, 1);
    create_buf(&c, pool, buf, 0, w, h, (uint32_t)w * 4, 1);
    // another client leaves a half-written frame in flight while this one commits
    struct Conn bad;
    memset(&bad, 0, sizeof(bad)); bad.fd = -1; bad.memfd = -1;
    if (conn_init(&bad) == 0) {
        uint8_t hdr[8]; put32(hdr, DISPLAY_ID); hdr[4] = 0; hdr[5] = 0; hdr[6] = 100; hdr[7] = 0;
        struct iovec iov = { hdr, sizeof(hdr) };
        struct msghdr mh; memset(&mh, 0, sizeof(mh)); mh.msg_iov = &iov; mh.msg_iovlen = 1;
        sendmsg(bad.fd, &mh, 0);
    }
    send_words(&c, G_COMP, 0, &surf, 1);
    uint32_t xa[2] = { xs, surf };
    send_words(&c, G_XDGWM, 2, xa, 2);
    send_words(&c, xs, 1, &xdg, 1);
    send_words(&c, surf, 3, &frame, 1);
    if (attach_commit(&c, surf, buf) < 0) { fail("normal attach commit"); conn_close(&c); if (bad.fd >= 0) conn_close(&bad); return -1; }
    struct NormalState ns = { surf, xs, xdg, frame, buf, 0, 0, 0, &c };
    for (int elapsed = 0; elapsed < 4000 && !(ns.got_release && ns.got_frame && ns.got_configure); elapsed += 20) {
        if (main_loop_read(&c, 20, on_normal_event, &ns) < 0) break;
    }
    uint32_t sid = next_id++;
    int sync_ok = wait_sync(&c, sid, 2000) == 0;
    if (bad.fd >= 0) conn_close(&bad);
    conn_close(&c);
    if (!ns.got_configure || !ns.got_release || !ns.got_frame || !sync_ok) {
        fprintf(stderr, "[wlfuzz] normal client cfg=%d rel=%d frame=%d sync=%d\n",
                ns.got_configure, ns.got_release, ns.got_frame, sync_ok);
        fail("normal client after fuzz");
        return -1;
    }
    fprintf(stderr, "[wlfuzz] normal client ok\n");
    fflush(stderr);
    return 0;
}
int main(void) {
    if (!only_kurono("wlfuzz")) return 2;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGBUS, SIG_IGN);
    fprintf(stderr, "[wlfuzz] start\n"); fflush(stderr);
    sweep_lengths();
    fprintf(stderr, "[wlfuzz] lengths done fails=%d\n", failures); fflush(stderr);
    flush_fd_tests();
    fprintf(stderr, "[wlfuzz] fd/shm done fails=%d\n", failures); fflush(stderr);
    test_object_flood();
    fprintf(stderr, "[wlfuzz] flood done fails=%d\n", failures); fflush(stderr);
    framing_drop_test();
    fprintf(stderr, "[wlfuzz] framing done fails=%d\n", failures); fflush(stderr);
    semantic_tests();
    fprintf(stderr, "[wlfuzz] semantic done fails=%d\n", failures); fflush(stderr);
    clipboard_tests();
    fprintf(stderr, "[wlfuzz] clipboard done fails=%d\n", failures); fflush(stderr);
    random_fuzz();
    fprintf(stderr, "[wlfuzz] random done fails=%d\n", failures); fflush(stderr);
    normal_client();
    if (failures) {
        fprintf(stderr, "WLFUZZ: FAIL (%d)\n", failures);
        return 1;
    }
    fprintf(stderr, "WLFUZZ: PASS\n");
    return 0;
}
