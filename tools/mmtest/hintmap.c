// a map with a far hint, or MAP_FIXED far up, must not move the maps that come after it.
// blocks 94 tb apart with 512 kb counters cost 2.7 gb each time and no window opens.
// musl-gcc -O1 -static -o hintmap hintmap.c && ./hintmap
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define PG 4096ul
#define RW (PROT_READ | PROT_WRITE)
#define AN (MAP_PRIVATE | MAP_ANONYMOUS)
static int bad = 0;
static uintptr_t lo = ~0ul, hi = 0;
static void plain(const char* after) {
    for (int i = 0; i < 40; i++) {
        size_t n = (size_t)(1 + i % 7) * 32 * PG;
        char* p = mmap(0, n, RW, AN, -1, 0);
        if (p == MAP_FAILED) { printf("hintmap FAIL no memory after %s\n", after); bad++; return; }
        for (size_t o = 0; o < n; o += PG) if (p[o]) { printf("hintmap FAIL not zero at %p after %s\n", p + o, after); bad++; return; }
        memset(p, 0x5a, n);
        if ((uintptr_t)p < lo) lo = (uintptr_t)p;
        if ((uintptr_t)p + n > hi) hi = (uintptr_t)p + n;
        if (i % 3 == 0) munmap(p, n);
    }
    if (hi - lo > 1ul << 40) { printf("hintmap FAIL plain maps %lu gb apart after %s\n", (hi - lo) >> 30, after); bad++; lo = ~0ul; hi = 0; }
}
int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    static const uintptr_t at[] = { 0x18b970c00000, 0x652945cb0000, 0x35c9c20c9000, 0x7a11c2000000 };
    char* kept[8]; int k = 0;
    plain("the start");
    for (int i = 0; i < 4; i++) {
        char* p = mmap((void*)at[i], 16 * PG, RW, AN, -1, 0);              // the hint is free: linux gives it
        if (p != (char*)at[i]) { printf("hintmap FAIL hint %lx gave %p\n", at[i], p); bad++; }
        if (p == MAP_FAILED) continue;
        memset(p, i + 1, 16 * PG); kept[k++] = p;
        plain("a hint");
        char* q = mmap((void*)at[i], 16 * PG, RW, AN, -1, 0);              // taken now: anywhere but there
        if (q == p) { printf("hintmap FAIL a taken hint was given again\n"); bad++; }
        if (q != MAP_FAILED) munmap(q, 16 * PG);
        char* f = mmap((void*)(at[i] + (1ul << 30)), 16 * PG, RW, AN | MAP_FIXED, -1, 0);
        if (f != (char*)at[i] + (1ul << 30)) { printf("hintmap FAIL fixed gave %p\n", f); bad++; }
        else { memset(f, 0x77, 16 * PG); plain("a fixed map"); if (munmap(f, 16 * PG)) { printf("hintmap FAIL munmap\n"); bad++; } }
        f = mmap((void*)(at[i] + (1ul << 30)), 16 * PG, RW, AN, -1, 0);    // the same place again: empty pages
        if (f != MAP_FAILED) for (size_t o = 0; o < 16 * PG; o++) if (f[o]) { printf("hintmap FAIL old bytes in a new map\n"); bad++; break; }
    }
    for (int i = 0; i < k; i++) for (size_t o = 0; o < 16 * PG; o++) if (kept[i][o] != i + 1) { printf("hintmap FAIL map %d changed\n", i); bad++; break; }
    printf(bad ? "hintmap FAILED (%d)\n" : "hintmap PASS (%d)\n", bad);
    return bad != 0;
}
