// mpgain: a page gains a right while another cpu still holds the old translation. the write,
// the kernel's copy into it and the call must work on that cpu without a signal; a lost right
// must hold on it at once.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static char* p; static volatile int step, stop; static volatile long bad[5]; static __thread sigjmp_buf jb; static __thread volatile int arm;
static int zfd;
static void h(int s) { if (arm) { arm = 0; siglongjmp(jb, 1); } signal(s, SIG_DFL); }
static void* peer(void* a) {
    (void)a; volatile char c; int s = 0;
    for (;;) {
        while (step == s && !stop) c = p[0];       // keeps the entry in this cpu's tlb
        if (stop) return 0;
        s = step; int k = s & 7;
        if (k == 1) { arm = 1; if (!sigsetjmp(jb, 1)) { p[64] = 7; if (p[64] != 7) bad[0]++; } else bad[0]++; arm = 0; }
        else if (k == 2) { arm = 1; if (!sigsetjmp(jb, 1)) { p[128] = 9; bad[1]++; } arm = 0; }        // lost write
        else if (k == 3) { if (read(zfd, p + 256, 16) != 16) bad[2]++; }
        else if (k == 5) { arm = 1; if (!sigsetjmp(jb, 1)) { if (((int (*)(void))(p + 512))() != 42) bad[3]++; } else bad[3]++; arm = 0; }
        else if (k == 6) { arm = 1; if (!sigsetjmp(jb, 1)) { ((int (*)(void))(p + 512))(); bad[4]++; } arm = 0; }  // lost exec
        (void)c; step = ++s;
    }
}
static void go(int prot, int k) { for (volatile int i = 0; i < 2000; i++); if (mprotect(p, 4096, prot)) perror("mprotect"); int b = step & ~7; if (k <= (step & 7)) b += 8; int n = b + k; step = n; while (step == n) ; }
int main(int c, char** v) {
    int n = c > 1 ? atoi(v[1]) : 2000; struct sigaction sa = {0}; sa.sa_handler = h; sigaction(SIGSEGV, &sa, 0); zfd = open("/dev/zero", O_RDONLY);
    p = mmap(0, 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); static const unsigned char code[] = {0xb8, 42, 0, 0, 0, 0xc3}; memcpy(p + 512, code, 6); mprotect(p, 4096, 1);
    pthread_t t; pthread_create(&t, 0, peer, 0);
    for (int i = 0; i < n; i++) { go(3, 1); go(1, 2); go(3, 3); go(5, 5); go(1, 6); }
    stop = 1; pthread_join(t, 0);
    printf("mpgain rounds=%d write_after_gain=%ld write_after_loss=%ld kernel_copy_after_gain=%ld exec_after_gain=%ld exec_after_loss=%ld %s\n", n, bad[0], bad[1], bad[2], bad[3], bad[4], bad[0] + bad[1] + bad[2] + bad[3] + bad[4] ? "FAIL" : "PASS");
    return 0;
}
