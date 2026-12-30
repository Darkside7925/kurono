// fakecast SOCKET_FD RING_FILE W H [resize_after] [end_after]: plays the kernel's half of kcast_proto.h off kurono:
// a moving test picture in a ring file, events over a seqpacket socket.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "../../../ui/kcast_proto.h"
static struct KcastRing *R;
static uint8_t *M;
static uint32_t gen, len;
static uint64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static void ring(const char *path, uint32_t w, uint32_t h) {
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s", path);
    int fd = open(tmp, O_RDWR | O_CREAT, 0600);
    uint32_t sb = (w * 4 * h + 4095) & ~4095u;
    len = 4096 + sb * KCAST_SLOTS;
    if (fd < 0 || ftruncate(fd, len)) { perror(path); exit(1); }
    M = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    R = (struct KcastRing *)M;
    R->newest = ~0u;
    R->version = 1; R->slots = KCAST_SLOTS; R->w = w; R->h = h; R->stride = w * 4; R->slot_bytes = sb; R->first_slot_off = 4096;
    R->reading = ~0u;
    __atomic_store_n(&R->gen, ++gen, __ATOMIC_SEQ_CST);
}
static void box(uint32_t *p, uint32_t w, int x0, int y0, int x1, int y1, uint32_t c) {
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) p[y * w + x] = c;
}
int main(int c, char **v) {
    int s = atoi(v[1]);
    uint32_t w = atoi(v[3]), h = atoi(v[4]), rs = c > 5 ? atoi(v[5]) : 0, end = c > 6 ? atoi(v[6]) : 0, fps = 0, id = 0;
    ring(v[2], w, h);
    uint64_t next = 0, seq = 0;
    uint32_t slot = 0, bad = 0;
    for (;;) {
        struct pollfd p = {s, POLLIN, 0};
        int64_t wait = fps ? (int64_t)(next - ns()) / 1000000 : -1;
        poll(&p, 1, fps && wait < 0 ? 0 : (int)wait);
        if (p.revents) {
            uint32_t m[3];
            ssize_t r = recv(s, m, sizeof m, MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN)) break;
            if (r == 12) {
                fprintf(stderr, "fakecast: %s id %u fps %u\n", m[0] == KCAST_IOC_START ? "START" : "STOP", m[1], m[2]);
                if (m[0] == KCAST_IOC_STOP) break;
                id = m[1]; fps = m[2] ? m[2] : 30; if (!next) next = ns();
            }
        }
        if (!fps || ns() < next) continue;
        next += 1000000000ull / fps;
        if (rs && seq == rs) {
            w = w * 3 / 4 & ~1u; h = h * 3 / 4 & ~1u; rs = 0; seq = 0; slot = 0;
            ring(v[2], w, h);
            struct KcastEvent e = {KCAST_EV_SIZE, id, 0, 1, w, h, w * 4, 0};
            send(s, &e, sizeof e, MSG_NOSIGNAL);
        }
        for (int i = 0; i < 4 && (slot == R->reading || slot == R->newest); i++) slot = (slot + 1) % KCAST_SLOTS;
        if (slot == __atomic_load_n(&R->reading, __ATOMIC_SEQ_CST)) bad++;
        seq++;
        uint32_t *px = (uint32_t *)(M + 4096 + (size_t)slot * R->slot_bytes);
        box(px, w, 0, 0, w / 2, h / 2, 0xFFE02020); box(px, w, w / 2, 0, w, h / 2, 0xFF20C020);
        box(px, w, 0, h / 2, w / 2, h, 0xFF2040E0); box(px, w, w / 2, h / 2, w, h, 0xFFF0F0F0);
        int x = (int)(seq * 6 % (w - 40));
        box(px, w, x, h / 2 - 60, x + 40, h / 2 + 60, 0xFF101010);
        for (int b = 0; b < 8; b++) {           // the number of the picture, top and bottom: two that differ are a tear
            uint32_t k = seq >> b & 1 ? 0xFFFFFFFF : 0xFF000000;
            box(px, w, b * 32, 0, b * 32 + 32, 32, k);
            box(px, w, b * 32, h - 32, b * 32 + 32, h, k);
        }
        R->slot[slot].seq = seq; R->slot[slot].t_ns = ns(); R->slot[slot].nrects = 1;
        R->slot[slot].rect[0].x = R->slot[slot].rect[0].y = 0; R->slot[slot].rect[0].w = w; R->slot[slot].rect[0].h = h;
        __atomic_store_n(&R->newest, slot, __ATOMIC_SEQ_CST);
        struct KcastEvent e = {KCAST_EV_FRAME, id, 0, 1, w, h, w * 4, 0};
        if (send(s, &e, sizeof e, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno == EPIPE) break;
        slot = (slot + 1) % KCAST_SLOTS;
        if (end && seq == end) { e.type = KCAST_EV_ENDED; send(s, &e, sizeof e, MSG_NOSIGNAL); }
    }
    fprintf(stderr, "fakecast: over after %llu pictures, %u on a slot being read\n", (unsigned long long)seq, bad);
    return 0;
}
