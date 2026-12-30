// shmgrow: a wayland buffer pool that grows right after its old view was unmapped.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
int main(void) {
    int bad = 0, e = 0, lost = 0; double worst = 0;
    for (int r = 0; r < 30; r++) {
        int f = memfd_create("pool", 0); size_t z = 2 << 20; if (ftruncate(f, z)) { bad++; e = errno; }
        for (int g = 0; g < 3; g++) {
            char* p = mmap(0, z, 3, MAP_SHARED, f, 0); if (p == MAP_FAILED) { bad++; break; }
            for (size_t o = 0; o < z; o += 4096) { if (g && o < z / 2 && p[o] != 5) lost++; p[o] = 5; } munmap(p, z);
            z *= 2; double t = now(); if (ftruncate(f, z)) { bad++; e = errno; z /= 2; } t = now() - t; if (t > worst) worst = t;
        }
        close(f);
    }
    printf("shmgrow grows=90 failed=%d (errno %d) lost=%d worst=%.1f ms %s\n", bad, e, lost, worst, bad || lost ? "FAIL" : "PASS"); return 0;
}
