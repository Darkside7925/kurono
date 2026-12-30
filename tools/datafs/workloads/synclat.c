// synclat.c - how long an unrelated system call waits while another process syncs.
// synclat FILE MB ROUNDS: a child dirties a MAP_SHARED mapping of FILE and calls msync(MS_SYNC),
// then the same with sync(); the parent times a few short calls over and over.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/syscall.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
int main(int c, char** v) {
    if (c < 4) return 2;
    size_t len = (size_t)atoi(v[2]) << 20; int rounds = atoi(v[3]);
    int fd = open(v[1], O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, len)) { perror("file"); return 1; }
    for (int mode = 0; mode < 2; mode++) {
        const char* what = mode ? "sync" : "msync";
        pid_t p = fork();
        if (!p) {
            unsigned char* m = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (m == MAP_FAILED) _exit(3);
            double worst = 0;
            for (int r = 0; r < rounds; r++) {
                for (size_t i = 0; i < len; i += 512) m[i] = (unsigned char)(r + i / 4096 + mode);
                double t = now();
                if (mode == 0) { if (msync(m, len, MS_SYNC)) _exit(4); } else sync();
                t = now() - t; if (t > worst) worst = t;
            }
            printf("synclat %s: longest call %.1f ms\n", what, worst); fflush(stdout);
            for (size_t i = 0; i < len; i += 512) if (m[i] != (unsigned char)(rounds - 1 + i / 4096 + mode)) _exit(5);
            _exit(0);
        }
        // `still`: the longest hole in a loop that only reads the clock. a pause of the whole machine
        // (a busy host under a vm) shows there too, a call that waits for a lock does not.
        double worst = 0, sum = 0, still = 0; long n = 0; int st = 0;
        while (waitpid(p, &st, WNOHANG) == 0) {
            struct rlimit rl; struct tms tm;
            double t = now();
            getrlimit(RLIMIT_NOFILE, &rl); getpriority(PRIO_PROCESS, 0); times(&tm); syscall(SYS_getsid, 0);
            t = now() - t; sum += t; n++; if (t > worst) worst = t;
            for (double a = now(), end = a + 1.0; a < end;) { double b = now(); if (b - a > still) still = b - a; a = b; }
        }
        printf("synclat %s: child rc=%d, other calls %ld, longest wait %.2f ms, mean %.3f ms, longest hole without a call %.2f ms\n", what, WEXITSTATUS(st), n, worst, n ? sum / n : 0, still);
        fflush(stdout);
        if (st) return 1;
    }
    return 0;
}
