// a program that maps, protects and unmaps addresses where the kernel has its own view of
// ram must not touch the frames behind them. PROT_NONE at 0x1000 to 0x3fff must not free
// frames 1 to 3; small processes come and go while one part keeps known memory.
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096ul
enum { N = 2048, ROUNDS = 40 };
static sigjmp_buf back;
static void hit(int s) { siglongjmp(back, s); }
static int readable(unsigned long a) {
    if (sigsetjmp(back, 1)) return 0;
    (void)*(volatile char*)a;
    return 1;
}
static void lows(unsigned long at, unsigned long len) {
    for (unsigned long a = at; a < at + 3 * len; a += len) {
        void* p = mmap((void*)a, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        mprotect((void*)a, len, PROT_READ | PROT_WRITE);
        if (p != MAP_FAILED) munmap(p, len);
        munmap((void*)a, len);
    }
}
int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    signal(SIGSEGV, hit); signal(SIGBUS, hit);
    int bad = 0;
    lows(PG, PG);                                     // the first frames are in the pool now, if the kernel is wrong
    uint64_t* m = mmap(0, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) { printf("lowmap FAILED no memory\n"); return 1; }
    for (unsigned long i = 0; i < N; i++) for (int k = 0; k < 512; k++) m[i * 512 + k] = i * 1000003ull + k;
    for (int r = 0; r < ROUNDS && !bad; r++) {
        lows(PG, PG);
        for (int c = 0; c < 4; c++) {                 // others take what was freed: page tables, stacks, data
            pid_t p = fork();
            if (!p) { char b[65536]; memset(b, r + 1, sizeof b); __asm__ volatile("" :: "r"(b) : "memory"); _exit(0); }
            int st = 0;
            if (p < 0 || waitpid(p, &st, 0) != p || st) { printf("lowmap FAIL round %d: child status %x\n", r, st); bad++; }
        }
        for (unsigned long i = 0; i < N && !bad; i++) for (int k = 0; k < 512; k++)
            if (m[i * 512 + k] != i * 1000003ull + k) { printf("lowmap FAIL round %d: page %lu word %d is %llx\n", r, i, k, (unsigned long long)m[i * 512 + k]); bad++; break; }
    }
    // the same where ordinary memory and devices are; only when the first part was right, it would
    // stop a wrong kernel at once
    static const unsigned long far[] = { 0x10000, 0x9000000, 0x30000000, 0x50000000, 0xfec00000, 0xfee00000, 0x120000000 };
    for (unsigned i = 0; i < sizeof far / sizeof far[0] && !bad; i++) {
        for (int r = 0; r < 3; r++) lows(far[i], 16 * PG);
        if (readable(far[i])) { printf("lowmap FAIL %lx can be read\n", far[i]); bad++; }
    }
    for (unsigned long i = 0; i < N && !bad; i++) if (m[i * 512 + 7] != i * 1000003ull + 7) { printf("lowmap FAIL page %lu changed in the end\n", i); bad++; }
    printf(bad ? "lowmap FAILED (%d)\n" : "lowmap PASS (%d)\n", bad);
    return bad != 0;
}
