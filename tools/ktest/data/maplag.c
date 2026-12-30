// maplag MODE MB: how long small memory calls and file calls wait while something large goes on.
//   map: one thread maps and unmaps a file of MB megabytes, the other maps 4 KB again and again
//   disk: one process reads MB megabytes of /dev/nvme0n1 in one call, this one writes a small file
//   beat: only sleeps 1 ms again and again for MB seconds: how long a program stands still
// prints the longest wait and how many were over 20 ms.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static size_t mb;
static volatile int stop, rounds;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void* mapper(void* a) {
    int fd = open("/tmp/maplag.big", O_RDONLY);
    for (int i = 0; i < 6; i++) {
        double t = now();
        unsigned char* p = mmap(0, mb << 20, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) { perror("mmap"); exit(1); }
        double took = now() - t;
        for (size_t k = 0; k < mb; k++) if (p[k << 20] != (unsigned char)(k * 7 + 1)) { printf("maplag WRONG BYTES at %zu mb\n", k); exit(1); }
        munmap(p, mb << 20);
        printf("maplag map %.0f ms\n", took); rounds++;
        usleep(60000);
    }
    stop = 1;
    return a;
}
int main(int c, char** v) {
    const char* mode = c > 1 ? v[1] : "map";
    mb = c > 2 ? atoi(v[2]) : 200;
    setvbuf(stdout, 0, _IOLBF, 0);
    if (!strcmp(mode, "beat")) {
        double end = now() + mb * 1000.0, worst = 0, at = 0, t0 = now();
        int over = 0, n = 0;
        for (double t = now(); t < end; n++) {
            usleep(1000);
            double u = now(), d = u - t;
            if (d > worst) { worst = d; at = u - t0; }
            if (d > 100) over++;
            t = u;
        }
        printf("maplag beat worst_ms=%.1f over100=%d of %d at_ms=%.0f\n", worst, over, n, at);
        return 0;
    }
    pid_t kid = 0;
    pthread_t th;
    if (!strcmp(mode, "map")) {
        int fd = open("/tmp/maplag.big", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        static unsigned char b[1 << 20];
        for (size_t k = 0; k < mb; k++) { memset(b, (int)(k * 7 + 1), sizeof b); if (write(fd, b, sizeof b) != sizeof b) { perror("write"); return 1; } }
        close(fd);
        pthread_create(&th, 0, mapper, 0);
    } else if (!(kid = fork())) {
        int fd = open("/dev/nvme0n1", O_RDONLY);
        char* b = malloc(mb << 20);
        memset(b, 1, mb << 20);
        for (int i = 0; i < 8; i++) {
            lseek(fd, 0, SEEK_SET);
            ssize_t r = read(fd, b, mb << 20);
            printf("maplag read %zd\n", r);
            usleep(50000);
        }
        _exit(0);
    }
    double worst = 0, t0 = now(); int over = 0, n = 0, st;
    while (!stop && now() - t0 < 60000) {
        double t = now();
        if (kid) {
            int fd = open("/tmp/maplag.small", O_CREAT | O_RDWR | O_TRUNC, 0644); if (write(fd, "x", 1) != 1) return 1; close(fd); unlink("/tmp/maplag.small");
            if (waitpid(kid, &st, WNOHANG) == kid) stop = 1;
        } else {
            char* p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); *p = 1; munmap(p, 4096);
        }
        double d = now() - t;
        if (d > worst) worst = d;
        if (d > 20) over++;
        n++;
        usleep(500);
    }
    unlink("/tmp/maplag.big");
    printf("maplag %s worst_ms=%.1f over20=%d of %d\n", mode, worst, over, n);
    return 0;
}
