// packed MB SECS: memory that lies idle until the kernel packs it away, then madvise(DONTNEED) while
// another thread reads it: once the call is back it reads as zeros, for both. packed pages that are
// not thrown away come back whole.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
static unsigned long* p; static size_t half; static volatile int phase; static volatile long seen, reads;
static void* reader(void* a) {
    (void)a; while (phase == 0) usleep(1000);
    for (size_t i = 0; phase < 3; i = (i + 37) % half) { const int before = phase; const unsigned long v = ((volatile unsigned long*)p)[i * 512 + 504]; reads++; if (before == 2 && v) seen++; }
    return 0;
}
int main(int c, char** v) {
    size_t z = (size_t)(c > 1 ? atoi(v[1]) : 600) << 20; int s = c > 2 ? atoi(v[2]) : 20; p = mmap(0, z, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (p == MAP_FAILED) return 1;
    size_t n = z / 4096; half = n / 2; for (size_t i = 0; i < n; i++) for (int k = 0; k < 512; k += 8) p[i * 512 + k] = 0x1111 + (i & 15);
    pthread_t t; pthread_create(&t, 0, reader, 0);
    sleep(s); long old = 0, lost = 0;
    phase = 1; usleep(300); if (madvise(p, half * 4096, MADV_DONTNEED)) perror("madvise"); __sync_synchronize(); phase = 2;
    for (size_t i = 0; i < half; i++) if (p[i * 512] || p[i * 512 + 504]) old++;
    usleep(200000); phase = 3; pthread_join(t, 0);
    for (size_t i = half; i < n; i++) if (p[i * 512] != 0x1111 + (i & 15) || p[i * 512 + 504] != 0x1111 + (i & 15)) lost++;
    printf("packed mb=%zu pages_with_old_bytes_after_dontneed=%ld seen_by_other_thread=%ld (reads %ld) kept_pages_damaged=%ld %s\n", z >> 20, old, seen, reads, lost, old || seen || lost ? "FAIL" : "PASS"); return 0;
}
