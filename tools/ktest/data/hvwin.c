// hvwin: a wayland program that maps a small window titled hvwin and leaves. raw protocol, static musl.
// a guest beside the hypervisor uses it for the window test.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>

enum { DPY = 1, REG, SYNC, COMP, WM, SHM, SURF, XSURF, TOP, POOL, BUF };
#define W 320
#define H 200

static int fd;

static void req(uint32_t obj, int op, const void* body, int len) {
    uint32_t m[64] = { obj, (uint32_t)((8 + len) << 16 | op) };
    if (len) memcpy(m + 2, body, len);
    if (write(fd, m, 8 + len) < 0) _exit(2);
}
static void req1(uint32_t obj, int op, uint32_t a) { req(obj, op, &a, 4); }
static int put_str(uint32_t* at, const char* s) {
    int n = (int)strlen(s) + 1, words = (n + 3) / 4;
    at[0] = (uint32_t)n;
    memset(at + 1, 0, words * 4);
    memcpy(at + 1, s, n - 1);
    return 1 + words;
}
static void bind_to(uint32_t name, const char* iface, uint32_t ver, uint32_t id) {
    uint32_t m[32];
    int p = 0;
    m[p++] = name;
    p += put_str(m + p, iface);
    m[p++] = ver;
    m[p++] = id;
    req(REG, 0, m, p * 4);
}
static long ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

int main(void) {
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    if (!rt || !*rt) rt = "/run/user/0";
    if (!wd || !*wd) wd = "wayland-0";
    snprintf(a.sun_path, sizeof(a.sun_path), "%s/%s", rt, wd);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr*)&a, sizeof(a))) { puts("hvwin: no compositor"); return 1; }
    req1(DPY, 1, REG);
    req1(DPY, 0, SYNC);
    static uint8_t buf[8192];
    int have = 0, mapped = 0;
    long mapped_at = 0;
    uint32_t comp = 0, wm = 0, shm = 0;
    const long start = ms_now();
    for (;;) {
        const long now = ms_now();
        if (mapped && now - mapped_at > 2500) { puts("hvwin: done"); break; }
        if (!mapped && now - start > 15000) break;
        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, 20) <= 0) continue;
        char cm[CMSG_SPACE(4 * sizeof(int))];
        struct iovec iov = { buf + have, sizeof(buf) - have };
        struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cm, .msg_controllen = sizeof(cm) };
        int n = recvmsg(fd, &mh, 0);
        if (n <= 0) break;
        have += n;
        int off = 0;
        while (have - off >= 8) {
            const uint32_t* h = (const uint32_t*)(buf + off);
            const uint32_t obj = h[0];
            const int op = (int)(h[1] & 0xffff), sz = (int)(h[1] >> 16);
            if (sz < 8 || off + sz > have) break;
            const uint32_t* v = h + 2;
            if (obj == REG && op == 0) {
                const char* i = (const char*)(v + 2);
                if (!strcmp(i, "wl_compositor")) comp = v[0];
                else if (!strcmp(i, "xdg_wm_base")) wm = v[0];
                else if (!strcmp(i, "wl_shm")) shm = v[0];
            } else if (obj == SYNC && op == 0) {
                bind_to(comp, "wl_compositor", 4, COMP);
                bind_to(wm, "xdg_wm_base", 1, WM);
                bind_to(shm, "wl_shm", 1, SHM);
                req1(COMP, 0, SURF);
                uint32_t xs[2] = { XSURF, SURF };
                req(WM, 2, xs, 8);
                req1(XSURF, 1, TOP);
                uint32_t st[16];
                int p = put_str(st, "hvwin");
                req(TOP, 2, st, p * 4);
                p = put_str(st, "hvwin");
                req(TOP, 3, st, p * 4);
                const int bytes = W * H * 4;
                int mf = (int)syscall(SYS_memfd_create, "hvwin", 0);
                if (mf < 0 || ftruncate(mf, bytes)) return 1;
                uint32_t* px = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, mf, 0);
                if (px == MAP_FAILED) return 1;
                for (int k = 0; k < W * H; k++) px[k] = 0xFF3070A0u;
                uint32_t pm[4] = { SHM, 16u << 16, POOL, (uint32_t)bytes };
                char fc[CMSG_SPACE(sizeof(int))] = { 0 };
                struct iovec out = { pm, sizeof(pm) };
                struct msghdr o = { .msg_iov = &out, .msg_iovlen = 1, .msg_control = fc, .msg_controllen = sizeof(fc) };
                struct cmsghdr* c = CMSG_FIRSTHDR(&o);
                c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
                memcpy(CMSG_DATA(c), &mf, sizeof(int));
                sendmsg(fd, &o, 0);
                uint32_t bm[6] = { BUF, 0, W, H, W * 4, 1 };
                req(POOL, 0, bm, 24);
                req(SURF, 6, 0, 0);
            } else if (obj == XSURF && op == 0 && !mapped) {
                req1(XSURF, 4, v[0]);
                uint32_t at[3] = { BUF, 0, 0 };
                req(SURF, 1, at, 12);
                uint32_t dm[4] = { 0, 0, W, H };
                req(SURF, 2, dm, 16);
                req(SURF, 6, 0, 0);
                mapped = 1;
                mapped_at = ms_now();
                puts("hvwin: mapped");
                fflush(stdout);
            } else if (obj == WM && op == 0) {
                req1(WM, 3, v[0]);
            }
            off += sz;
        }
        memmove(buf, buf + off, have - off);
        have -= off;
    }
    return mapped ? 0 : 3;
}
