// /dev/kcast access and the fake device: ASK answers, STOP and the HANDLE
// descriptor. no pictures cross kcastd any more; the shim reads the handle.
#define _GNU_SOURCE
#include "kdev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/ioctl.h>

static int g_fd = -1;
static int g_fake = 0;
static int g_deny = 0, g_timeout = 0, g_kind = KCAST_SCREEN;
static uint32_t g_w = 640, g_h = 480, g_delay = 0;
static uint32_t g_next_id = 1;
static struct {
    struct KcastEvent ev;
    uint64_t at;
    uint64_t order;
} g_evq[64];
static int g_evn = 0;
static uint64_t g_order = 0;
struct FakeStream { int in_use; uint32_t id; int keep_fd; };
static struct FakeStream g_fs[16];

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static void parse_fake(const char* v) {
    g_fake = 1;
    if (!v || !*v) return;
    char buf[160];
    strncpy(buf, v, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0;
    char* save = NULL;
    for (char* t = strtok_r(buf, ", \t\r\n", &save); t; t = strtok_r(NULL, ", \t\r\n", &save)) {
        if (!strcmp(t, "1") || !strcmp(t, "grant") || !strcmp(t, "screen")) continue;
        if (!strcmp(t, "deny") || !strcmp(t, "no")) { g_deny = 1; continue; }
        if (!strcmp(t, "timeout")) { g_timeout = 1; continue; }
        if (!strcmp(t, "window")) { g_kind = KCAST_WINDOW; continue; }
        if (!strncmp(t, "delay:", 6)) { g_delay = (uint32_t)atoi(t + 6); continue; }
        if (!strncmp(t, "size:", 5)) {
            unsigned w = 0, h = 0;
            if (sscanf(t + 5, "%ux%u", &w, &h) == 2 && w >= 16 && h >= 16) { g_w = w; g_h = h; }
            continue;
        }
    }
}
static void ev_push(struct KcastEvent* ev, uint64_t at) {
    if (g_evn >= 64) return;
    g_evq[g_evn].ev = *ev;
    g_evq[g_evn].at = at;
    g_evq[g_evn].order = g_order++;
    g_evn++;
}
static struct FakeStream* fs_find(uint32_t id) {
    for (int i = 0; i < 16; i++) if (g_fs[i].in_use && g_fs[i].id == id) return &g_fs[i];
    return NULL;
}
static struct FakeStream* fs_alloc(uint32_t id) {
    for (int i = 0; i < 16; i++) if (!g_fs[i].in_use) {
        g_fs[i].in_use = 1; g_fs[i].id = id; g_fs[i].keep_fd = -1; return &g_fs[i];
    }
    return NULL;
}
static void fs_close(struct FakeStream* f) {
    if (!f) return;
    if (f->keep_fd >= 0) close(f->keep_fd);
    f->in_use = 0; f->id = 0; f->keep_fd = -1;
}

int kdev_init(void) {
    const char* env = getenv("KCASTD_FAKE");
    if (env && *env) { parse_fake(env); return 0; }
    int fd = open("/system/run/kcast/fake", O_RDONLY);
    if (fd >= 0) {
        char buf[128]; int n = (int)read(fd, buf, sizeof(buf) - 1); close(fd);
        if (n > 0) { buf[n] = 0; parse_fake(buf); return 0; }
    }
    g_fd = open("/dev/kcast", O_RDWR | O_NONBLOCK);
    if (g_fd < 0) {
        fprintf(stderr, "[kcastd] open /dev/kcast: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}
void kdev_close(void) {
    for (int i = 0; i < 16; i++) if (g_fs[i].in_use) fs_close(&g_fs[i]);
    if (g_fd >= 0) { close(g_fd); g_fd = -1; }
}
int kdev_poll_fd(void) { return g_fake ? -1 : g_fd; }

int kdev_read_event(struct KcastEvent* ev) {
    if (g_fake) {
        uint64_t now = now_ms();
        int best = -1;
        for (int i = 0; i < g_evn; i++) {
            if (g_evq[i].at > now) continue;
            if (best < 0 || g_evq[i].order < g_evq[best].order) best = i;
        }
        if (best < 0) return 0;
        *ev = g_evq[best].ev;
        for (int i = best + 1; i < g_evn; i++) g_evq[i - 1] = g_evq[i];
        g_evn--;
        return 1;
    }
    if (g_fd < 0) return -1;
    ssize_t n = read(g_fd, ev, sizeof(*ev));
    if (n == (ssize_t)sizeof(*ev)) return 1;
    if (n < 0 && !(errno == EAGAIN || errno == EWOULDBLOCK)) return -1;
    return 0;
}

int kdev_ask(uint32_t app_pid, uint32_t kinds, uint32_t cursor, uint32_t multiple,
             uint32_t* out_id) {
    if (g_fake) {
        uint32_t id = g_next_id++;
        struct FakeStream* f = fs_alloc(id);
        if (!f) return -ENOMEM;
        struct KcastEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = KCAST_EV_ANSWER; ev.id = id;
        ev.status = g_deny ? 1 : g_timeout ? 2 : 0;
        ev.kind = g_kind;
        if (ev.status == 0) {
            ev.w = g_w; ev.h = g_h; ev.stride = g_w * 4;
        } else {
            fs_close(f);
        }
        ev_push(&ev, now_ms() + g_delay);
        *out_id = id;
        return 0;
    }
    struct KcastAsk ask;
    memset(&ask, 0, sizeof(ask));
    ask.version = KCAST_VERSION; ask.app_pid = app_pid; ask.kinds = kinds;
    ask.cursor = cursor; ask.multiple = multiple;
    int r = ioctl(g_fd, KCAST_IOC_ASK, &ask);
    if (r <= 0) return r < 0 ? -errno : -1;
    *out_id = (uint32_t)r;
    return 0;
}
int kdev_stop(uint32_t id) {
    if (g_fake) {
        struct FakeStream* f = fs_find(id);
        if (f) fs_close(f);
        return 0;
    }
    int r = ioctl(g_fd, KCAST_IOC_STOP, (unsigned long)id);
    return r < 0 ? -errno : 0;
}
int kdev_handle(uint32_t id) {
    if (g_fake) {
        struct FakeStream* f = fs_find(id);
        if (!f) return -EINVAL;
        int p[2];
        if (pipe(p) < 0) return -errno;
        if (f->keep_fd >= 0) close(f->keep_fd);
        f->keep_fd = p[1];
        return p[0];
    }
    int r = ioctl(g_fd, KCAST_IOC_HANDLE, (unsigned long)id);
    return r < 0 ? -errno : r;
}
