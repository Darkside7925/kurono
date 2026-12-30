// kdev_test.c: stands in for kcastd's kdev.c on a linux host. grants at once, and a handle is a socket to a fakecast
// that draws the test picture.
#define _GNU_SOURCE
#include "kdev.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
static struct KcastEvent q[16];
static int qn;
static uint32_t next_id = 7;
static const char *env(const char *n, const char *d) { const char *e = getenv(n); return e && *e ? e : d; }
int kdev_init(void) { signal(SIGCHLD, SIG_IGN); return 0; }
void kdev_close(void) {}
int kdev_poll_fd(void) { return -1; }
int kdev_read_event(struct KcastEvent *ev) {
    if (!qn) return 0;
    *ev = q[0];
    memmove(q, q + 1, sizeof(q[0]) * (size_t)--qn);
    return 1;
}
int kdev_ask(uint32_t pid, uint32_t kinds, uint32_t cursor, uint32_t multiple, uint32_t *id) {
    (void)multiple;
    fprintf(stderr, "[kdev_test] pid %u asks, kinds %u cursor %u\n", pid, kinds, cursor);
    struct KcastEvent e = {KCAST_EV_ANSWER, next_id, 0, KCAST_SCREEN, (uint32_t)atoi(env("FAKE_W", "1280")), (uint32_t)atoi(env("FAKE_H", "720")), 0, 0};
    e.stride = e.w * 4;
    q[qn++] = e;
    *id = next_id++;
    return 0;
}
int kdev_stop(uint32_t id) { fprintf(stderr, "[kdev_test] stop %u\n", id); return 0; }
int kdev_handle(uint32_t id) {
    int p[2];
    char a[16];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, p)) return -errno;
    fprintf(stderr, "[kdev_test] handle for %u\n", id);
    pid_t c = fork();
    if (c == 0) {
        close(p[0]);
        snprintf(a, sizeof a, "%d", p[1]);
        execl(env("FAKECAST", "/fakecast"), "fakecast", a, env("KPW_FAKE_RING", "/dev/shm/kpw_ring"), env("FAKE_W", "1280"), env("FAKE_H", "720"), env("FAKE_RESIZE", "0"), env("FAKE_END", "0"), NULL);
        _exit(127);
    }
    close(p[1]);
    usleep(100000);
    return p[0];
}
