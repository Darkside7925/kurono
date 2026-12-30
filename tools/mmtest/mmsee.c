// mmsee: one thread changes a mapping, the others must see the change as soon as they are told.
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sched.h>
#define N 4
enum { DONTNEED, REMAP, FIXED, MREMAP, RDONLY, FDONTNEED, BRKDN, CHILD, OPS };
static const char* nm[OPS] = {"dontneed", "munmap+mmap", "mmap fixed", "mremap", "mprotect ro", "dontneed on fixed", "dontneed on brk", "write after fork"};
struct sh { volatile unsigned long ph; char p[56]; volatile unsigned long ack[N][8]; volatile unsigned long* at; volatile int want, op, stop; volatile unsigned long bad[OPS], n[OPS]; };
static struct sh* s;
static __thread sigjmp_buf jb; static __thread volatile int arm;
static void seg(int x) { (void)x; if (arm) siglongjmp(jb, 1); _exit(99); }
static void* rd(void* a) {
    long me = (long)a; unsigned long seen = 0, sum = 0;
    for (;;) {
        unsigned long ph;
        while ((ph = __atomic_load_n(&s->ph, __ATOMIC_ACQUIRE)) == seen) {
            if (s->stop) return (void*)sum;
            volatile unsigned long* p = s->at; if (p && s->op != MREMAP && s->op != REMAP) { arm = 1; if (!sigsetjmp(jb, 1)) sum += *p; arm = 0; }   // keep it in the tlb
        }
        seen = ph; int bad = 0;
        if (s->want == -1) { arm = 1; if (!sigsetjmp(jb, 1)) { s->at[1 + me] = 5; bad = 1; } arm = 0; }        // must fault
        else if (s->want == -2) s->at[8 + me] = 77;                                                            // a write after the fork
        else bad = *s->at != (unsigned long)s->want;
        if (bad) __atomic_fetch_add(&s->bad[s->op], 1, __ATOMIC_RELAXED);
        __atomic_store_n(&s->ack[me][0], ph, __ATOMIC_RELEASE);
    }
}
static unsigned long ph;
static void tell(int want) { s->want = want; __atomic_store_n(&s->ph, ++ph, __ATOMIC_RELEASE); for (int j = 0; j < N; j++) while (__atomic_load_n(&s->ack[j][0], __ATOMIC_ACQUIRE) != ph) sched_yield(); }
int main(int c, char** v) {
    int R = c > 1 ? atoi(v[1]) : 200; signal(SIGSEGV, seg);
    s = mmap(0, (sizeof(*s) + 4095) & ~4095ul, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    char* m = mmap(0, 65536, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); char* spare = mmap(0, 65536, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char* fx = mmap(spare + 32768, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    unsigned long b0 = (syscall(SYS_brk, 0) + 4095) & ~4095ul; char* bk = (unsigned long)syscall(SYS_brk, b0 + 16384) >= b0 + 16384 ? (char*)b0 : m;
    pthread_t t[N]; for (long i = 0; i < N; i++) pthread_create(&t[i], 0, rd, (void*)i);
    for (int op = 0; op < OPS; op++) for (int r = 0; r < R; r++) {
        char* p = op == FDONTNEED ? fx : op == BRKDN ? bk : m; volatile unsigned long* q = (unsigned long*)p;
        *q = 1; s->op = op; s->at = q; tell(1);
        int want = 0;
        if (op == DONTNEED || op == FDONTNEED || op == BRKDN) madvise(p, 4096, MADV_DONTNEED);
        else if (op == REMAP) { munmap(p, 4096); if (mmap(p, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) return 3; }
        else if (op == FIXED) { if (mmap(p, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) return 3; }
        else if (op == MREMAP) { char* n = mremap(p, 4096, 8192, MREMAP_MAYMOVE); if (n == MAP_FAILED || *(unsigned long*)n != 1) { s->bad[op]++; } if (n != p) { munmap(n, 8192); mmap(p, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); } else want = 1; }
        else if (op == RDONLY) { mprotect(p, 4096, 1); want = -1; }
        else if (op == CHILD) {
            int a[2]; (void)!pipe(a); for (int i = 8; i < 16; i++) q[i] = 3;
            pid_t k = fork(); if (k == 0) { char x; close(a[1]); (void)!read(a[0], &x, 1); int b = 0; for (int i = 8; i < 8 + N; i++) b |= q[i] != 3; _exit(b); }
            close(a[0]); tell(-2); close(a[1]); int st = 0; waitpid(k, &st, 0); s->n[op] += N; if (st) s->bad[op]++; continue;
        }
        tell(want); s->n[op] += N;
        if (op == RDONLY) mprotect(p, 4096, 3);
    }
    s->stop = 1; for (int i = 0; i < N; i++) pthread_join(t[i], 0);
    int f = 0; printf("mmsee"); for (int i = 0; i < OPS; i++) { printf(" | %s %lu/%lu", nm[i], s->bad[i], s->n[i]); f |= s->bad[i] != 0; } printf(" %s\n", f ? "FAIL" : "PASS"); return f;
}
