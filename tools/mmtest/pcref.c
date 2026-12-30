// pcref FILE [N]: page 0 of FILE mapped N times (66000: more than a 16 bit count holds), unmapped
// again, then memory is taken and written. the file must be the same in another process. and a page
// of a private mapping that the program changed must be the file's again after a new fixed map over
// it, also when the file was written meanwhile.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
static unsigned char ref[8192]; static const char* path;
static int other(void) { fflush(stdout); pid_t k = fork(); if (!k) { int f = open(path, O_RDONLY); unsigned char* p = mmap(0, 8192, PROT_READ, MAP_PRIVATE, f, 0); _exit(p == MAP_FAILED || memcmp(p, ref, 8192) ? 1 : 0); } int st = 0; waitpid(k, &st, 0); return st != 0; }
int main(int c, char** v) {
    path = v[1]; int n = c > 2 ? atoi(v[2]) : 66000, f = open(path, O_RDONLY), bad = 0, i; if (f < 0 || pread(f, ref, 8192, 0) != 8192) return 1;
    unsigned char* keep = mmap(0, 8192, PROT_READ, MAP_PRIVATE, f, 0);
    char* b = mmap(0, (size_t)n * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (i = 0; i < n; i++) if (mmap(b + (size_t)i * 4096, 4096, PROT_READ, MAP_PRIVATE | MAP_FIXED, f, 0) == MAP_FAILED) { printf("pcref map %d errno %d\n", i, errno); break; }
    int got = i; for (i = 0; i < got; i += 997) if (memcmp(b + (size_t)i * 4096, ref, 4096)) { bad |= 1; break; }
    munmap(b, (size_t)n * 4096); usleep(300000);
    size_t z = 256 << 20; char* m = mmap(0, z, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); memset(m, 0xC3, z);
    if (memcmp(keep, ref, 8192)) bad |= 2; if (other()) bad |= 4; for (size_t o = 0; o < z; o += 4096) if ((unsigned char)m[o + 100] != 0xC3) { bad |= 8; break; } munmap(m, z);
    printf("pcref many maps=%d in_the_maps=%d kept_mapping=%d other_process=%d somebody_wrote_my_memory=%d %s\n", got, bad & 1, !!(bad & 2), !!(bad & 4), !!(bad & 8), bad || got != n ? "FAIL" : "PASS");
    unsigned char* w = mmap(0, 8192, 3, MAP_PRIVATE, f, 0); w[10] ^= 0x55; w[5000] ^= 0x55;
    mmap(w, 8192, PROT_READ, MAP_PRIVATE | MAP_FIXED, f, 0); int own = memcmp(w, ref, 8192) != 0;
    printf("pcref fixed map over a changed page shows_the_old_change=%d %s\n", own, own ? "FAIL" : "PASS");
    int r = open(path, O_RDWR), file = -1;
    if (r >= 0) { unsigned char* q = mmap(0, 8192, PROT_READ, MAP_PRIVATE, f, 0); volatile char t = q[0]; t = q[4096]; (void)t; memset(ref + 200, 0x77, 6000); if (pwrite(r, ref + 200, 6000, 200) != 6000) perror("pwrite"); mmap(q, 8192, PROT_READ, MAP_PRIVATE | MAP_FIXED, f, 0); file = memcmp(q, ref, 8192) != 0; }
    printf("pcref fixed map after a write shows_old_bytes=%d %s\n", file, file > 0 ? "FAIL" : file < 0 ? "not writable" : "PASS"); return 0;
}
