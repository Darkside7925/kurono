/*  e4lrw - the in-process half of the lklbench.sh workload: the same 2000
 *  small reads and 512 small creates, but without one fork/exec per file, so
 *  process spawn time can be told apart from file system time.
 *
 *    e4lrw read DIR N      open/read/close N pseudo-random files, verify 512 B
 *    e4lrw create DIR N    create N 512 B files, write, close
 *
 *  Prints "<count> <nanoseconds>" on stdout (CLOCK_MONOTONIC); the shell script
 *  logs it as a phase. Static musl, runs on KLS and on Linux. (linuxref worker)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv)
{
    char path[512];
    unsigned char buf[512];
    int i, n, bad = 0;
    uint64_t t0, t1;

    if (argc < 4) {
        fprintf(stderr, "usage: e4lrw read|create DIR N\n");
        return 2;
    }
    n = atoi(argv[3]);
    if (n <= 0) return 2;

    if (!strcmp(argv[1], "read")) {
        unsigned rng = 0x12345678u;
        t0 = now_ns();
        for (i = 0; i < n; i++) {
            int fd, got;
            unsigned id;
            rng = rng * 1103515245u + 12345u;
            id = (rng >> 8) % 2000u;
            snprintf(path, sizeof(path), "%s/f%u", argv[2], id);
            fd = open(path, O_RDONLY);
            if (fd < 0) { bad++; continue; }
            got = (int)read(fd, buf, sizeof(buf));
            close(fd);
            if (got != 512) bad++;
        }
        t1 = now_ns();
    } else if (!strcmp(argv[1], "create")) {
        memset(buf, 0x5A, sizeof(buf));
        t0 = now_ns();
        for (i = 0; i < n; i++) {
            int fd;
            snprintf(path, sizeof(path), "%s/c%d", argv[2], i);
            fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
            if (fd < 0) { bad++; continue; }
            if (write(fd, buf, sizeof(buf)) != 512) bad++;
            close(fd);
        }
        t1 = now_ns();
    } else {
        fprintf(stderr, "e4lrw: mode?\n");
        return 2;
    }
    printf("%d %llu %d\n", n, (unsigned long long)(t1 - t0), bad);
    return bad ? 1 : 0;
}
