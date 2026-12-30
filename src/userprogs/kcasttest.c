// kcasttest: kernel side screen sharing test (kurono.kcasttest=1). asks through
// /dev/kcast, takes 100 frames, saves one BMP, checks damage rects and the
// picker mask.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>
#include "../ui/kcast_proto.h"

#define MASK_COLOR 0xFF202020u

static int g_fail;
static void logm(const char* s) { (void)!write(2, s, strlen(s)); }
static void logf(const char* fmt, ...) {
    char b[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0) (void)!write(2, b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b) - 1));
}
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
static int put32(FILE* f, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return fwrite(b, 1, 4, f) == 4;
}
static int put16(FILE* f, uint16_t v) {
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    return fwrite(b, 1, 2, f) == 2;
}
static int save_bmp(const char* path, const uint8_t* px, int w, int h, int stride) {
    int row = w * 4;
    uint32_t total = 54 + (uint32_t)row * (uint32_t)h;
    FILE* f = fopen(path, "wb");
    if (!f) return -1;
    int ok = 1;
    ok &= fwrite("BM", 1, 2, f) == 2;
    ok &= put32(f, total); ok &= put16(f, 0); ok &= put16(f, 0); ok &= put32(f, 54);
    ok &= put32(f, 40); ok &= put32(f, (uint32_t)w); ok &= put32(f, (uint32_t)h);
    ok &= put16(f, 1); ok &= put16(f, 32); ok &= put32(f, 0);
    ok &= put32(f, (uint32_t)row * (uint32_t)h);
    ok &= put32(f, 2835); ok &= put32(f, 2835); ok &= put32(f, 0); ok &= put32(f, 0);
    for (int y = h - 1; y >= 0 && ok; y--) {
        const uint8_t* s = px + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            uint8_t b[4] = { s[x * 4 + 0], s[x * 4 + 1], s[x * 4 + 2], 255 };
            if (fwrite(b, 1, 4, f) != 4) { ok = 0; break; }
        }
    }
    fclose(f);
    return ok ? 0 : -1;
}

struct EvReader { int fd; struct KcastEvent ev[64]; int head, tail; };
static int next_event(struct EvReader* r, struct KcastEvent* out, uint64_t deadline_ms) {
    for (;;) {
        if (r->head != r->tail) {
            *out = r->ev[r->head];
            r->head = (r->head + 1) % 64;
            return 0;
        }
        uint64_t now = now_ms();
        if (now >= deadline_ms) return -1;
        struct pollfd p = { r->fd, POLLIN, 0 };
        int pr = poll(&p, 1, (int)(deadline_ms - now > 100 ? 100 : deadline_ms - now));
        if (pr < 0) { if (errno == EINTR) continue; return -2; }
        if (pr == 0) continue;
        struct KcastEvent e;
        ssize_t n = read(r->fd, &e, sizeof(e));
        if (n < 0) { if (errno == EAGAIN || errno == EINTR) continue; return -3; }
        if (n == 0) return -4;
        if (n != (ssize_t)sizeof(e)) {
            logf("[kcasttest] short read %ld\n", (long)n);
            return -5;
        }
        r->ev[r->tail] = e;
        r->tail = (r->tail + 1) % 64;
    }
}
static int read_until(struct EvReader* r, uint32_t type, uint32_t id, struct KcastEvent* out, uint64_t deadline_ms) {
    struct KcastEvent e;
    for (;;) {
        int rc = next_event(r, &e, deadline_ms);
        if (rc < 0) return rc;
        if (e.type == type && (id == 0 || e.id == id)) { *out = e; return 1; }
    }
}

static void report(const char* name, int ok, const char* detail) {
    logf("[kcasttest] %s %s %s\n", name, ok ? "PASS" : "FAIL", detail ? detail : "");
    if (!ok) g_fail++;
}


static long free_kb(void) {
    struct sysinfo si;
    if (sysinfo(&si) != 0) return -1;
    return (long)((uint64_t)si.freeram * si.mem_unit / 1024ull);
}

static int rounds_mode(int fd, int n) {
    struct EvReader r;
    memset(&r, 0, sizeof(r));
    r.fd = fd;
    long kb0 = free_kb();
    int done = 0;
    for (int i = 0; i < n; i++) {
        struct KcastAsk ask;
        memset(&ask, 0, sizeof(ask));
        ask.version = KCAST_VERSION;
        ask.app_pid = (uint32_t)getpid();
        ask.kinds = KCAST_SCREEN | KCAST_WINDOW;
        ask.cursor = KCAST_CURSOR_HIDDEN;
        int rid = ioctl(fd, KCAST_IOC_ASK, &ask);
        if (rid <= 0) { logf("[kcasttest] rounds ask fail i=%d ret=%d errno=%d\n", i, rid, errno); break; }
        struct KcastEvent e;
        int rc = read_until(&r, KCAST_EV_ANSWER, (uint32_t)rid, &e, now_ms() + 5000);
        if (rc != 1 || e.status != 0) { logf("[kcasttest] rounds answer fail i=%d rc=%d st=%d\n", i, rc, e.status); ioctl(fd, KCAST_IOC_STOP, rid); break; }
        struct KcastStart st;
        st.id = (uint32_t)rid; st.max_fps = 60;
        if (ioctl(fd, KCAST_IOC_START, &st) < 0) { logf("[kcasttest] rounds start fail i=%d errno=%d\n", i, errno); break; }
        // wait for one frame, then stop.
        uint64_t dl = now_ms() + 10000;
        int got = 0;
        while (now_ms() < dl) {
            rc = next_event(&r, &e, dl);
            if (rc < 0) break;
            if (e.type == KCAST_EV_FRAME && e.id == (uint32_t)rid) { got = 1; break; }
        }
        if (ioctl(fd, KCAST_IOC_STOP, rid) < 0) { logf("[kcasttest] rounds stop fail i=%d errno=%d\n", i, errno); break; }
        if (!got && i == 0) logf("[kcasttest] rounds no frame yet i=%d\n", i);
        done++;
        if ((i % 100) == 99) logf("[kcasttest] rounds %d free_kb=%ld\n", i + 1, free_kb());
    }
    // drain any leftover events and let the gui free deferred buffers.
    usleep(300000);
    long kb1 = free_kb();
    logf("[kcasttest] rounds done=%d/%d free_kb %ld -> %ld\n", done, n, kb0, kb1);
    report("rounds", done == n, "start/stop rounds");
    if (kb0 > 0 && kb1 > 0 && kb0 - kb1 > 4096) report("rounds-mem", 0, "more than 4 MB less free");
    else report("rounds-mem", 1, "flat within 4 MB");
    return g_fail;
}


static int lock_mode(int fd) {
    struct EvReader r;
    memset(&r, 0, sizeof(r));
    r.fd = fd;
    struct KcastAsk ask;
    memset(&ask, 0, sizeof(ask));
    ask.version = KCAST_VERSION;
    ask.app_pid = (uint32_t)getpid();
    ask.kinds = KCAST_SCREEN | KCAST_WINDOW;
    ask.cursor = KCAST_CURSOR_HIDDEN;
    int rid = ioctl(fd, KCAST_IOC_ASK, &ask);
    if (rid <= 0) { report("lock-ask", 0, "ioctl"); return 1; }
    struct KcastEvent e;
    int rc = read_until(&r, KCAST_EV_ANSWER, (uint32_t)rid, &e, now_ms() + 5000);
    if (rc != 1 || e.status != 0) { report("lock-answer", 0, "no grant"); return 1; }
    struct KcastStart st;
    st.id = (uint32_t)rid; st.max_fps = 30;
    if (ioctl(fd, KCAST_IOC_START, &st) < 0) { report("lock-start", 0, "ioctl"); return 1; }
    uint64_t dl = now_ms() + 5000;
    int frame = 0;
    while (now_ms() < dl) {
        rc = next_event(&r, &e, dl);
        if (rc < 0) break;
        if (e.type == KCAST_EV_FRAME && e.id == (uint32_t)rid) { frame = 1; break; }
    }
    report("lock-frame", frame, frame ? "streaming" : "no frame");
    logm("[kcasttest] lock ready\n");
    dl = now_ms() + 20000;
    int ended = 0;
    while (now_ms() < dl) {
        rc = next_event(&r, &e, dl);
        if (rc < 0) break;
        if (e.type == KCAST_EV_ENDED && e.id == (uint32_t)rid) { ended = 1; break; }
    }
    report("lock-ended", ended, ended ? "lock ended the stream" : "no ENDED");
    int after = 0;
    uint64_t d2 = now_ms() + 1500;
    while (now_ms() < d2) {
        rc = next_event(&r, &e, d2);
        if (rc < 0) break;
        if (e.type == KCAST_EV_FRAME && e.id == (uint32_t)rid) after++;
    }
    report("lock-no-frames", after == 0, after == 0 ? "no frames after lock" : "frames after ENDED");
    ioctl(fd, KCAST_IOC_STOP, rid);
    return g_fail;
}


static int hold_mode(int fd, int secs) {
    struct EvReader r;
    memset(&r, 0, sizeof(r));
    r.fd = fd;
    struct KcastAsk ask;
    memset(&ask, 0, sizeof(ask));
    ask.version = KCAST_VERSION;
    ask.app_pid = (uint32_t)getpid();
    ask.kinds = KCAST_SCREEN | KCAST_WINDOW;
    ask.cursor = KCAST_CURSOR_HIDDEN;
    int rid = ioctl(fd, KCAST_IOC_ASK, &ask);
    if (rid <= 0) { report("hold-ask", 0, "ioctl"); return 1; }
    struct KcastEvent e;
    int rc = read_until(&r, KCAST_EV_ANSWER, (uint32_t)rid, &e, now_ms() + 8000);
    if (rc != 1 || e.status != 0) { report("hold-answer", 0, "no grant"); return 1; }
    struct KcastStart st;
    st.id = (uint32_t)rid; st.max_fps = 60;
    if (ioctl(fd, KCAST_IOC_START, &st) < 0) { report("hold-start", 0, "ioctl"); return 1; }
    uint64_t end = now_ms() + (uint64_t)secs * 1000ull;
    int frames = 0;
    logm("[kcasttest] hold streaming\n");
    while (now_ms() < end) {
        uint64_t now = now_ms();
        uint64_t dl = end < now + 100 ? end : now + 100;
        rc = next_event(&r, &e, dl);
        if (rc < 0) continue;
        if (e.type == KCAST_EV_FRAME && e.id == (uint32_t)rid) frames++;
    }
    ioctl(fd, KCAST_IOC_STOP, rid);
    logf("[kcasttest] hold frames=%d secs=%d\n", frames, secs);
    report("hold", frames > 0, frames > 0 ? "frames while holding" : "no frames");
    return g_fail;
}


static int handle_mode(int fd) {
    struct EvReader r;
    memset(&r, 0, sizeof(r));
    r.fd = fd;
    struct KcastAsk ask;
    memset(&ask, 0, sizeof(ask));
    ask.version = KCAST_VERSION;
    ask.app_pid = (uint32_t)getpid();
    ask.kinds = KCAST_SCREEN | KCAST_WINDOW;
    ask.cursor = KCAST_CURSOR_HIDDEN;
    int rid = ioctl(fd, KCAST_IOC_ASK, &ask);
    if (rid <= 0) { report("handle-ask", 0, "ioctl"); return 1; }
    struct KcastEvent e;
    int rc = read_until(&r, KCAST_EV_ANSWER, (uint32_t)rid, &e, now_ms() + 8000);
    if (rc != 1 || e.status != 0) { report("handle-answer", 0, "no grant"); return 1; }
    int h = ioctl(fd, KCAST_IOC_HANDLE, (unsigned long)rid);
    report("handle", h >= 0 && h != fd, h >= 0 ? "new fd" : "ioctl failed");
    if (h < 0) { ioctl(fd, KCAST_IOC_STOP, rid); return 1; }
    struct KcastAsk a2 = ask;
    int bad = ioctl(h, KCAST_IOC_ASK, &a2);
    report("handle-noask", bad < 0, bad < 0 ? "ask refused" : "ask allowed");
    struct KcastStart st;
    st.id = (uint32_t)rid; st.max_fps = 30;
    rc = ioctl(h, KCAST_IOC_START, &st);
    if (rc < 0) { report("handle-start", 0, "ioctl"); close(h); ioctl(fd, KCAST_IOC_STOP, rid); return 1; }
    struct EvReader hr;
    memset(&hr, 0, sizeof(hr));
    hr.fd = h;
    rc = read_until(&hr, KCAST_EV_SIZE, (uint32_t)rid, &e, now_ms() + 3000);
    int have_size = (rc == 1);
    uint32_t sw = have_size ? e.w : 0, sh = have_size ? e.h : 0;
    report("handle-size", have_size && sw && sh, have_size ? "SIZE on handle" : "no SIZE");
    rc = read_until(&hr, KCAST_EV_FRAME, (uint32_t)rid, &e, now_ms() + 8000);
    report("handle-frame", rc == 1, rc == 1 ? "FRAME on handle" : "no FRAME");
    int mapped = 0;
    if (have_size && sw && sh) {
        uint64_t off = (uint64_t)(uint32_t)rid << 32;
        void* hdr0 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, h, (off_t)off);
        if (hdr0 != MAP_FAILED) {
            struct KcastRing* hrp = (struct KcastRing*)hdr0;
            uint64_t total = (uint64_t)hrp->first_slot_off + (uint64_t)hrp->slots * (uint64_t)hrp->slot_bytes;
            int okh = (hrp->version == KCAST_VERSION && hrp->w == sw && hrp->h == sh);
            munmap(hdr0, 4096);
            if (okh) {
                void* map = mmap(NULL, (size_t)total, PROT_READ | PROT_WRITE, MAP_SHARED, h, (off_t)off);
                if (map != MAP_FAILED) { mapped = 1; munmap(map, (size_t)total); }
            }
        }
    }
    report("handle-map", mapped, mapped ? "mmap via handle" : "mmap failed");
    close(h);
    rc = read_until(&r, KCAST_EV_ENDED, (uint32_t)rid, &e, now_ms() + 4000);
    report("handle-close-ended", rc == 1, rc == 1 ? "closing last handle ended the stream" : "no ENDED");

    // a second stream: closing the device handle ends it and tells the stream handle.
    int rid2 = ioctl(fd, KCAST_IOC_ASK, &ask);
    if (rid2 <= 0) { report("handle-ask2", 0, "ioctl"); return g_fail; }
    rc = read_until(&r, KCAST_EV_ANSWER, (uint32_t)rid2, &e, now_ms() + 8000);
    if (rc != 1 || e.status != 0) { report("handle-answer2", 0, "no grant"); return g_fail; }
    int h2 = ioctl(fd, KCAST_IOC_HANDLE, (unsigned long)rid2);
    if (h2 < 0) { report("handle2", 0, "ioctl failed"); ioctl(fd, KCAST_IOC_STOP, rid2); return g_fail; }
    struct KcastStart st2;
    st2.id = (uint32_t)rid2; st2.max_fps = 30;
    if (ioctl(h2, KCAST_IOC_START, &st2) < 0) { report("handle2-start", 0, "ioctl"); close(h2); return g_fail; }
    struct EvReader hr2;
    memset(&hr2, 0, sizeof(hr2));
    hr2.fd = h2;
    rc = read_until(&hr2, KCAST_EV_FRAME, (uint32_t)rid2, &e, now_ms() + 8000);
    report("handle2-frame", rc == 1, rc == 1 ? "streaming" : "no frame");
    close(fd);
    rc = read_until(&hr2, KCAST_EV_ENDED, (uint32_t)rid2, &e, now_ms() + 4000);
    report("handle-mainclose-ended", rc == 1, rc == 1 ? "device close ended the stream" : "no ENDED");
    close(h2);
    return g_fail;
}

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    int fd = open("/dev/kcast", O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        logf("[kcasttest] open FAIL errno=%d\n", errno);
        logm("[kcasttest] FAIL open\n");
        return 1;
    }
    if (argc > 2 && strcmp(argv[1], "rounds") == 0) {
        int n = atoi(argv[2]);
        int rc = rounds_mode(fd, n);
        close(fd);
        logm(g_fail ? "[kcasttest] FAIL total\n" : "[kcasttest] PASS total\n");
        return rc;
    }
    if (argc > 1 && strcmp(argv[1], "lock") == 0) {
        int rc = lock_mode(fd);
        close(fd);
        logm(g_fail ? "[kcasttest] FAIL total\n" : "[kcasttest] PASS total\n");
        return rc;
    }
    if (argc > 1 && strcmp(argv[1], "handle") == 0) {
        int rc = handle_mode(fd);
        close(fd);
        logm(g_fail ? "[kcasttest] FAIL total\n" : "[kcasttest] PASS total\n");
        return rc;
    }
    if (argc > 1 && strcmp(argv[1], "hold") == 0) {
        int secs = argc > 2 ? atoi(argv[2]) : 8;
        if (secs < 1) secs = 1;
        int rc = hold_mode(fd, secs);
        close(fd);
        logm(g_fail ? "[kcasttest] FAIL total\n" : "[kcasttest] PASS total\n");
        return rc;
    }
    int want_frames = 100;
    if (argc > 2 && strcmp(argv[1], "frames") == 0) {
        want_frames = atoi(argv[2]);
        if (want_frames < 100) want_frames = 100;
    }
    struct EvReader r;
    memset(&r, 0, sizeof(r));
    r.fd = fd;
    struct KcastAsk ask;
    memset(&ask, 0, sizeof(ask));
    ask.version = KCAST_VERSION;
    ask.app_pid = (uint32_t)getpid();
    ask.kinds = KCAST_SCREEN | KCAST_WINDOW;
    ask.cursor = KCAST_CURSOR_HIDDEN;
    ask.multiple = 0;
    int rid = ioctl(fd, KCAST_IOC_ASK, &ask);
    if (rid <= 0) {
        logf("[kcasttest] ask FAIL ret=%d errno=%d\n", rid, errno);
        close(fd);
        return 1;
    }
    logf("[kcasttest] asked id=%d\n", rid);
    struct KcastEvent e;
    int rc = read_until(&r, KCAST_EV_ANSWER, (uint32_t)rid, &e, now_ms() + 125000ull);
    if (rc != 1) {
        logf("[kcasttest] no answer rc=%d\n", rc);
        report("answer", 0, "timeout");
        close(fd);
        return 1;
    }
    logf("[kcasttest] answer status=%d kind=%u size=%ux%u\n", e.status, e.kind, e.w, e.h);
    if (e.status != 0) {
        report("answer", 0, "not granted");
        close(fd);
        return 1;
    }
    report("answer", 1, "granted");
    struct KcastStart st;
    st.id = (uint32_t)rid; st.max_fps = 30;
    int sr = ioctl(fd, KCAST_IOC_START, &st);
    if (sr < 0) {
        logf("[kcasttest] start FAIL ret=%d errno=%d\n", sr, errno);
        report("start", 0, "ioctl");
        close(fd);
        return 1;
    }
    int have_size = 0;
    uint32_t sw = 0, sh = 0;
    uint64_t size_deadline = now_ms() + 3000;
    for (int i = 0; i < 8 && !have_size; i++) {
        rc = next_event(&r, &e, size_deadline);
        if (rc < 0) break;
        if (e.type == KCAST_EV_SIZE && e.id == (uint32_t)rid) {
            sw = e.w; sh = e.h; have_size = 1;
        }
    }
    if (!have_size) { sw = e.w; sh = e.h; }
    if (!sw || !sh) { sw = (uint32_t)e.w; sh = (uint32_t)e.h; }
    logf("[kcasttest] size %ux%u\n", sw, sh);
    if (!sw || !sh) {
        report("size", 0, "zero");
        ioctl(fd, KCAST_IOC_STOP, rid);
        close(fd);
        return 1;
    }
    // map the header page first, read the ring layout, then map the whole ring.
    uint64_t off = (uint64_t)(uint32_t)rid << 32;
    void* hdr0 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
    if (hdr0 == MAP_FAILED) {
        logf("[kcasttest] mmap header FAIL errno=%d\n", errno);
        report("mmap", 0, "header");
        ioctl(fd, KCAST_IOC_STOP, rid);
        close(fd);
        return 1;
    }
    struct KcastRing* hr = (struct KcastRing*)hdr0;
    if (hr->version != KCAST_VERSION || hr->slots != KCAST_SLOTS || hr->w != sw || hr->h != sh) {
        logf("[kcasttest] hdr mismatch v=%u slots=%u w=%u h=%u\n", hr->version, hr->slots, hr->w, hr->h);
        munmap(hdr0, 4096);
        report("ring", 0, "header");
        ioctl(fd, KCAST_IOC_STOP, rid);
        close(fd);
        return 1;
    }
    uint64_t total = (uint64_t)hr->first_slot_off + (uint64_t)hr->slots * (uint64_t)hr->slot_bytes;
    uint32_t stride = hr->stride;
    uint32_t slot_bytes = hr->slot_bytes;
    uint32_t first_off = hr->first_slot_off;
    uint32_t slots = hr->slots;
    munmap(hdr0, 4096);
    void* map = mmap(NULL, (size_t)total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
    if (map == MAP_FAILED) {
        logf("[kcasttest] mmap ring FAIL errno=%d\n", errno);
        report("mmap", 0, "ring");
        ioctl(fd, KCAST_IOC_STOP, rid);
        close(fd);
        return 1;
    }
    report("mmap", 1, "ring");
    struct KcastRing* ring = (struct KcastRing*)map;
    int frames = 0, saved = 0, mask_seen = 0, mask_all_flat = 0;
    int ask2 = 0, asked2 = 0;
    uint32_t checksum = 0;
    uint64_t deadline = now_ms() + 45000ull;
    while (frames < want_frames && now_ms() < deadline) {
        rc = next_event(&r, &e, deadline);
        if (rc < 0) continue;
        if (e.type != KCAST_EV_FRAME || e.id != (uint32_t)rid) continue;
        uint32_t newest = __atomic_load_n(&ring->newest, __ATOMIC_ACQUIRE);
        if (newest >= slots) { report("frame", 0, "bad newest"); break; }
        __atomic_store_n(&ring->reading, newest, __ATOMIC_RELEASE);
        __asm__ __volatile__("mfence" ::: "memory");
        __typeof__(ring->slot[0])* sl = &ring->slot[newest];
        if (sl->seq == 0) { report("frame", 0, "seq zero"); break; }
        if (sl->nrects == 0 || sl->nrects > KCAST_MAX_RECTS) { report("damage", 0, "count"); break; }
        int badrect = 0;
        for (uint32_t i = 0; i < sl->nrects; i++) {
            uint64_t x = sl->rect[i].x, y = sl->rect[i].y, w = sl->rect[i].w, h = sl->rect[i].h;
            if (!w || !h || x + w > sw || y + h > sh) badrect = 1;
        }
        if (badrect) { report("damage", 0, "rect bounds"); break; }
        uint8_t* px = (uint8_t*)map + first_off + (size_t)newest * slot_bytes;
        // open a second question once: the first stream must turn flat while the
        // picker is open.
        if (!asked2 && frames == 20) {
            asked2 = 1;
            struct KcastAsk a2 = ask;
            ask2 = ioctl(fd, KCAST_IOC_ASK, &a2);
            logf("[kcasttest] mask ask ret=%d\n", ask2);
        }
        if (asked2 && ask2 > 0 && !mask_seen) {
            int flat = 1;
            for (uint32_t y = 0; y < sh && flat; y++) {
                const uint32_t* row = (const uint32_t*)(px + (size_t)y * stride);
                for (uint32_t x = 0; x < sw; x++) if (row[x] != MASK_COLOR) { flat = 0; break; }
            }
            if (flat) mask_seen = 1;
            // also allow a couple of frames for the mask to appear.
            if (!mask_seen && frames > 40) {
                report("mask-picker", 0, "not flat");
                break;
            }
        }
        if (mask_seen && !mask_all_flat) {
            int flat = 1;
            for (uint32_t y = 0; y < sh && flat; y++) {
                const uint32_t* row = (const uint32_t*)(px + (size_t)y * stride);
                for (uint32_t x = 0; x < sw; x++) if (row[x] != MASK_COLOR) { flat = 0; break; }
            }
            if (flat) mask_all_flat = 1;
            if (ask2 > 0) ioctl(fd, KCAST_IOC_STOP, ask2);
            if (mask_all_flat) report("mask-picker", 1, "flat frame while picker open");
            frames++;
            continue;
        }
        if (!saved && frames >= 5 && !mask_seen) {
            char path[96];
            snprintf(path, sizeof(path), "/home/user/kcast_frame.bmp");
            if (save_bmp(path, px, (int)sw, (int)sh, (int)stride) == 0) {
                saved = 1;
                report("save", 1, path);
                sync();   // flush the store so the file is on the disk for inspection.
            } else {
                report("save", 0, path);
            }
            for (uint32_t y = 0; y < sh; y += 37) {
                const uint32_t* row = (const uint32_t*)(px + (size_t)y * stride);
                for (uint32_t x = 0; x < sw; x += 53) checksum = checksum * 33u + row[x];
            }
        }
        frames++;
    }
    logf("[kcasttest] frames=%d mask=%d flat=%d checksum=0x%08x\n", frames, mask_seen, mask_all_flat, checksum);
    if (ask2 > 0) ioctl(fd, KCAST_IOC_STOP, ask2);
    ioctl(fd, KCAST_IOC_STOP, rid);
    munmap(map, (size_t)total);
    close(fd);
    report("frames", frames >= want_frames, frames >= want_frames ? "enough frames" : "short");
    report("masks", mask_all_flat, mask_all_flat ? "picker flat" : "picker seen");
    if (!saved) report("save", 0, "none");
    logm(g_fail ? "[kcasttest] FAIL total\n" : "[kcasttest] PASS total\n");
    return g_fail ? 1 : 0;
}
