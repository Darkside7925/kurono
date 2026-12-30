// mpflip: rights that go back and forth while other cpus hold the old translation.
// 1 static: a page of the program itself (no mapping of its own in the kernel's list): READ, a
//   peer reads, READ|WRITE, the peer's read() into it must work, then the peer's own write.
// 2 flips: READ -> peer reads -> READ|EXEC -> peer calls; the same RW -> RWX, and a write to the
//   static page; 100 rounds each without a pause.
// 3 twice: two threads protect the same page at the same moment, a third writes a counter there:
//   after either call has returned it must not move.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static char sp[8192] __attribute__((aligned(4096))) = {1};
static volatile int cmd, ack, stop; static char* volatile tp; static volatile long bad_read, bad_write, bad_call, bad_errno; static int zfd;
static __thread sigjmp_buf jb; static __thread volatile int arm;
static void h(int s) { if (arm) { arm = 0; siglongjmp(jb, 1); } signal(s, SIG_DFL); }
static void* peer(void* a) {
    (void)a; int last = 0;
    for (;;) {
        while (cmd == last && !stop) __asm__ volatile("pause"); if (stop) return 0;
        last = cmd; char* p = tp; volatile char c;
        switch (last & 7) {
        case 1: c = p[0]; c = p[512]; (void)c; break;                                                  // fill the tlb
        case 2: { long r = read(zfd, p + 64, 64); if (r != 64) { bad_read++; bad_errno = errno; } } break;
        case 3: arm = 1; if (!sigsetjmp(jb, 1)) p[128]++; else bad_write++; arm = 0; break;
        case 4: arm = 1; if (!sigsetjmp(jb, 1)) { if (((int (*)(void))(p + 512))() != 42) bad_call++; } else bad_call++; arm = 0; break;
        }
        ack = last;
    }
}
static void ask(int k) { int n = (cmd & ~7) + 8 + k; cmd = n; while (ack != n) __asm__ volatile("pause"); }
static pthread_barrier_t ba; static char* q; static volatile long moved, wrote; static volatile int phase;
static void* writer(void* a) { (void)a; while (!stop) { arm = 1; if (!sigsetjmp(jb, 1)) for (;;) { (*(volatile long*)(q + 8))++; wrote++; if (stop) break; } arm = 0; } return 0; }
static void* prot(void* a) {
    int rounds = (int)(long)a;
    for (int i = 0; i < rounds; i++) {
        pthread_barrier_wait(&ba); for (volatile int k = 0; k < (i * 37 + (a ? 11 : 0)) % 300; k++);
        mprotect(q, 4096, PROT_READ);
        long v = *(volatile long*)(q + 8); for (volatile int k = 0; k < 3000; k++);
        if (*(volatile long*)(q + 8) != v) __atomic_add_fetch(&moved, 1, __ATOMIC_RELAXED);
        if (pthread_barrier_wait(&ba) == PTHREAD_BARRIER_SERIAL_THREAD) { mprotect(q, 4096, 3); }
        pthread_barrier_wait(&ba); usleep(100);
    }
    return 0;
}
// 4 gone: two threads discard the same page, both looked at it just before: each must read 0 after
//   its own call. 5 big: one discards 16 MB, the other its first page.
static char* g; static size_t gz; static volatile long old_seen; static int big;
static void* disc(void* a) {
    long id = (long)a; int n = big ? 60 : 1500;
    for (int i = 0; i < n; i++) {
        if (id == 0) for (size_t o = 0; o < gz; o += 4096) *(volatile long*)(g + o) = 0x4711;
        pthread_barrier_wait(&ba); volatile long x = *(volatile long*)g; (void)x; pthread_barrier_wait(&ba);
        for (volatile int k = 0; k < (i * 37 + (id ? 11 : 0)) % (big ? 200000 : 300); k++) if (!(k & 63)) x = *(volatile long*)g;
        madvise(g, id ? 4096 : gz, MADV_DONTNEED);
        if (*(volatile long*)g) __atomic_add_fetch(&old_seen, 1, __ATOMIC_RELAXED);
        pthread_barrier_wait(&ba);
    }
    return 0;
}
static void discard(int b) {
    big = b; gz = b ? 16 << 20 : 4096; old_seen = 0; g = mmap(0, gz, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); pthread_t x, y;
    pthread_create(&x, 0, disc, (void*)0); pthread_create(&y, 0, disc, (void*)1); pthread_join(x, 0); pthread_join(y, 0); munmap(g, gz);
    printf("mpflip %s old_bytes_after_own_call=%ld %s\n", b ? "big" : "gone", old_seen, old_seen ? "FAIL" : "PASS");
}
int main(int c, char** v) {
    int n = c > 1 ? atoi(v[1]) : 300; static const unsigned char code[] = {0xb8, 42, 0, 0, 0, 0xc3};
    struct sigaction sa = {0}; sa.sa_handler = h; sigaction(SIGSEGV, &sa, 0); zfd = open("/dev/zero", O_RDONLY);
    pthread_t t; pthread_create(&t, 0, peer, 0);
    tp = sp; long r1, w1, c1, w2, c2;
    for (int i = 0; i < n; i++) { mprotect(sp, 4096, 1); ask(1); mprotect(sp, 4096, 3); ask(2); ask(3); }
    r1 = bad_read; w1 = bad_write; printf("mpflip static rounds=%d kernel_copy_failed=%ld (errno %ld) write_failed=%ld %s\n", n, r1, bad_errno, w1, r1 + w1 ? "FAIL" : "PASS");
    bad_write = 0; char* p = mmap(0, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); memcpy(p + 512, code, 6); tp = p;
    for (int i = 0; i < n; i++) { mprotect(p, 4096, 1); ask(1); mprotect(p, 4096, 5); ask(4); } c1 = bad_call;
    for (int i = 0; i < n; i++) { mprotect(p, 4096, 3); ask(1); mprotect(p, 4096, 7); ask(4); } c2 = bad_call - c1;
    tp = sp; for (int i = 0; i < n; i++) { mprotect(sp, 4096, 1); ask(1); mprotect(sp, 4096, 3); ask(3); } w2 = bad_write;
    printf("mpflip flips rounds=%d r_to_rx=%ld rw_to_rwx=%ld static_write=%ld %s\n", n, c1, c2, w2, c1 + c2 + w2 ? "FAIL" : "PASS");
    stop = 1; pthread_join(t, 0); stop = 0;
    q = mmap(0, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); q[0] = 1; pthread_barrier_init(&ba, 0, 2); pthread_t w, a, b; pthread_create(&w, 0, writer, 0);
    pthread_create(&a, 0, prot, (void*)(long)n); pthread_create(&b, 0, prot, (void*)(long)n); pthread_join(a, 0); pthread_join(b, 0); stop = 1; pthread_join(w, 0);
    printf("mpflip twice rounds=%d writes=%ld moved_after_return=%ld %s\n", n, wrote, moved, moved ? "FAIL" : "PASS");
    discard(0); discard(1);
    return 0;
}
