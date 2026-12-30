// pcbig FILE [ROUNDS]: a file of 100 MB mapped whole, again over itself with MAP_FIXED, unmapped.
// free memory must be where it was. makes FILE when it is not there.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
static long mfree(void) { char b[4096]; int f = open("/proc/meminfo", O_RDONLY), n = read(f, b, 4095); close(f); if (n < 0) return 0; b[n] = 0; char* p = strstr(b, "MemFree:"); long c = 0; char* q = strstr(b, "\nCached:"); if (q) c = 0 * atol(q + 8); return p ? atol(p + 8) / 1024 + c : 0; }
int main(int c, char** v) {
    size_t z = 100 << 20; int R = c > 2 ? atoi(v[2]) : 20, f = open(v[1], O_RDWR | O_CREAT, 0644); struct stat s; fstat(f, &s); int made = 0;
    if (s.st_size < (off_t)z) { made = 1; char* b = malloc(1 << 20); for (int i = 0; i < 100; i++) { memset(b, i + 1, 1 << 20); if (write(f, b, 1 << 20) != 1 << 20) { printf("pcbig: no room for %s\n", v[1]); unlink(v[1]); return 1; } } free(b); fsync(f); } close(f); f = open(v[1], O_RDONLY);
    long m0 = 0, m1 = 0; int bad = 0;
    for (int r = 0; r <= R; r++) {
        if (r == 1) { sleep(1); m0 = mfree(); }
        int w = r & 1 ? PROT_WRITE : 0; unsigned char* p = mmap(0, z, PROT_READ | w, MAP_PRIVATE, f, 0); if (p == MAP_FAILED) { perror("map"); return 1; }
        if (mmap(p, z, PROT_READ, MAP_PRIVATE | MAP_FIXED, f, 0) != p) { perror("fixed"); return 1; }
        for (int i = 0; i < 100; i++) if (p[((size_t)i << 20) + 77] != (unsigned char)(i + 1)) bad++;
        munmap(p, z);
    }
    sleep(1); m1 = mfree(); printf("pcbig %s rounds=%d wrong_bytes=%d free before=%ld after=%ld MB lost=%ld %s\n", v[1], R, bad, m0, m1, m0 - m1, bad || m0 - m1 > 30 ? "FAIL" : "PASS"); if (made) unlink(v[1]); return 0;
}
