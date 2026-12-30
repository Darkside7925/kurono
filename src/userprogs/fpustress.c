// fpustress: does ring-3 vector state survive the kernel? (kurono.fpustress=1)
//
// worker threads load a known pattern into xmm0..xmm15 and a non-default mxcsr,
// then spin in a hand-written loop that keeps all of them live while the
// kernel takes timer preemption (more threads than cpus), demand-zero page
// faults, raw syscalls and signals (whose handler wipes every xmm register on
// purpose), and finally store them back and compare. linux preserves all of
// this across every one of those events. any difference is the kernel's.
//
// modes (bit mask, per worker):
//   0 spin only (timer interrupts + preemption)
//   1 getpid syscall every 4096 iterations
//   2 first touch of a fresh page every 4096 iterations (#pf, demand zero)
//   4 sched_yield every 4096 iterations
// a signal thread sends SIGUSR1 to the syscall workers every ~2 ms.
//
// prints [fpustress] lines and "[fpustress] DONE pass=.. fail=.."
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#define NREG 16
#define NPAGES 64

// xmm_round(in, out, iters, mode, pages, npages)
// in/out: 16 x 16 bytes of xmm, then the mxcsr word at +256.
__asm__(
    ".text\n"
    ".globl xmm_round\n"
    ".type xmm_round,@function\n"
    "xmm_round:\n"
    "  push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
    "  movdqu   0(%rdi),%xmm0\n  movdqu  16(%rdi),%xmm1\n"
    "  movdqu  32(%rdi),%xmm2\n  movdqu  48(%rdi),%xmm3\n"
    "  movdqu  64(%rdi),%xmm4\n  movdqu  80(%rdi),%xmm5\n"
    "  movdqu  96(%rdi),%xmm6\n  movdqu 112(%rdi),%xmm7\n"
    "  movdqu 128(%rdi),%xmm8\n  movdqu 144(%rdi),%xmm9\n"
    "  movdqu 160(%rdi),%xmm10\n movdqu 176(%rdi),%xmm11\n"
    "  movdqu 192(%rdi),%xmm12\n movdqu 208(%rdi),%xmm13\n"
    "  movdqu 224(%rdi),%xmm14\n movdqu 240(%rdi),%xmm15\n"
    "  ldmxcsr 256(%rdi)\n"
    "  mov %rdx,%r12\n mov %rcx,%r13\n mov %r8,%r14\n mov %r9,%r15\n"
    "  xor %ebx,%ebx\n"
    "  mov %rsi,%rbp\n"
    "1: dec %r12\n jz 9f\n"
    "  mov %r12,%rax\n and $0xFFF,%rax\n jnz 1b\n"
    "  test $1,%r13\n jz 2f\n"
    "  mov $39,%eax\n syscall\n"            // getpid
    "2: test $2,%r13\n jz 3f\n"
    "  cmp %r15,%rbx\n jae 3f\n"
    "  mov (%r14,%rbx,8),%rax\n movb $1,(%rax)\n inc %rbx\n"
    "3: test $4,%r13\n jz 1b\n"
    "  mov $24,%eax\n syscall\n"            // sched_yield
    "  jmp 1b\n"
    "9:\n"
    "  movdqu %xmm0,0(%rbp)\n   movdqu %xmm1,16(%rbp)\n"
    "  movdqu %xmm2,32(%rbp)\n  movdqu %xmm3,48(%rbp)\n"
    "  movdqu %xmm4,64(%rbp)\n  movdqu %xmm5,80(%rbp)\n"
    "  movdqu %xmm6,96(%rbp)\n  movdqu %xmm7,112(%rbp)\n"
    "  movdqu %xmm8,128(%rbp)\n movdqu %xmm9,144(%rbp)\n"
    "  movdqu %xmm10,160(%rbp)\n movdqu %xmm11,176(%rbp)\n"
    "  movdqu %xmm12,192(%rbp)\n movdqu %xmm13,208(%rbp)\n"
    "  movdqu %xmm14,224(%rbp)\n movdqu %xmm15,240(%rbp)\n"
    "  stmxcsr 256(%rbp)\n"
    "  pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
    "  ret\n"
    ".size xmm_round,.-xmm_round\n");
extern void xmm_round(const void* in, void* out, long iters, long mode, void** pages, long npages);

// the handler wipes every xmm register and resets mxcsr: the interrupted code
// must get its own values back from the signal frame.
static volatile long g_sigs;
static void on_usr1(int s) {
    (void)s;
    __asm__ __volatile__(
        "pxor %%xmm0,%%xmm0\n pxor %%xmm1,%%xmm1\n pxor %%xmm2,%%xmm2\n pxor %%xmm3,%%xmm3\n"
        "pxor %%xmm4,%%xmm4\n pxor %%xmm5,%%xmm5\n pxor %%xmm6,%%xmm6\n pxor %%xmm7,%%xmm7\n"
        "pxor %%xmm8,%%xmm8\n pxor %%xmm9,%%xmm9\n pxor %%xmm10,%%xmm10\n pxor %%xmm11,%%xmm11\n"
        "pxor %%xmm12,%%xmm12\n pxor %%xmm13,%%xmm13\n pxor %%xmm14,%%xmm14\n pxor %%xmm15,%%xmm15\n"
        : : : "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7",
              "xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15");
    uint32_t m = 0x1F80;
    __asm__ __volatile__("ldmxcsr %0" : : "m"(m));
    __sync_fetch_and_add(&g_sigs, 1);
}

struct W {
    int id, mode;
    pthread_t th;
    long rounds, bad_rounds, bad_regs, faults_touched;
    int logged;
};
static volatile int g_stop;
static struct W g_w[16];
static int g_nw;

static uint64_t mix(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
    return x | 0x0101010101010101ull;   // no zero byte anywhere
}

static void* worker(void* arg) {
    struct W* w = (struct W*)arg;
    uint8_t in[272] __attribute__((aligned(16)));
    uint8_t out[272] __attribute__((aligned(16)));
    void* pages[NPAGES];
    while (!g_stop) {
        uint64_t seed = ((uint64_t)w->id << 40) ^ (uint64_t)w->rounds * 0x9E3779B97F4A7C15ull;
        for (int i = 0; i < 32; i++) ((uint64_t*)in)[i] = mix(seed + (uint64_t)i);
        uint32_t mx = 0x1F80u | ((uint32_t)((w->id + w->rounds) & 3) << 13) | (uint32_t)((w->rounds & 1) << 15);
        memcpy(in + 256, &mx, 4);
        memset(out, 0, sizeof(out));
        uint8_t* region = NULL;
        long np = 0;
        if (w->mode & 2) {
            region = mmap(NULL, NPAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (region != MAP_FAILED) {
                for (int i = 0; i < NPAGES; i++) pages[i] = region + (size_t)i * 4096;
                np = NPAGES;
            } else region = NULL;
        }
        xmm_round(in, out, 40L * 1000 * 1000, w->mode, pages, np);
        if (region) munmap(region, NPAGES * 4096);
        w->faults_touched += np;
        int bad = 0;
        for (int r = 0; r < NREG; r++) {
            if (memcmp(in + r * 16, out + r * 16, 16)) {
                bad++;
                if (w->logged < 6) {
                    w->logged++;
                    uint64_t e0, e1, g0, g1;
                    memcpy(&e0, in + r * 16, 8); memcpy(&e1, in + r * 16 + 8, 8);
                    memcpy(&g0, out + r * 16, 8); memcpy(&g1, out + r * 16 + 8, 8);
                    fprintf(stderr, "[fpustress] MISMATCH t%d mode=%d round=%ld xmm%d want=%016llx%016llx got=%016llx%016llx\n",
                            w->id, w->mode, w->rounds, r, (unsigned long long)e1, (unsigned long long)e0,
                            (unsigned long long)g1, (unsigned long long)g0);
                }
            }
        }
        uint32_t gm; memcpy(&gm, out + 256, 4);
        if (gm != mx) {
            bad++;
            if (w->logged < 6) {
                w->logged++;
                fprintf(stderr, "[fpustress] MISMATCH t%d mode=%d round=%ld mxcsr want=%04x got=%04x\n",
                        w->id, w->mode, w->rounds, mx, gm);
            }
        }
        w->rounds++;
        if (bad) { w->bad_rounds++; w->bad_regs += bad; }
    }
    return NULL;
}

// blocking-syscall load: threads that keep handing the cpu over inside
// syscalls (pipe, unix socket, futex, nanosleep, poll). a spinner that was
// preempted is often resumed from one of these paths, so whatever kernel code
// runs after the switch and before the return to ring 3 must leave the
// resumed thread's vector registers alone.
#include <poll.h>
#include <sys/socket.h>
static long g_load_ops;
struct Pair { int a[2]; int b[2]; int sock; };
static void* pinger(void* arg) {
    struct Pair* p = (struct Pair*)arg;
    char c = 1;
    while (!g_stop) {
        if (write(p->a[1], &c, 1) != 1) break;
        if (read(p->b[0], &c, 1) != 1) break;
        __sync_fetch_and_add(&g_load_ops, 1);
    }
    return NULL;
}
static void* ponger(void* arg) {
    struct Pair* p = (struct Pair*)arg;
    char c;
    while (!g_stop) {
        struct pollfd pf = { p->a[0], POLLIN, 0 };
        if (poll(&pf, 1, 50) <= 0) continue;
        if (read(p->a[0], &c, 1) != 1) break;
        if (write(p->b[1], &c, 1) != 1) break;
    }
    char z = 0; (void)!write(p->b[1], &z, 1);
    return NULL;
}
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_turn;
static void* futexer(void* arg) {
    int me = (int)(long)arg;
    while (!g_stop) {
        pthread_mutex_lock(&g_mx);
        while (g_turn != me && !g_stop) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 20 * 1000 * 1000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&g_cv, &g_mx, &ts);
        }
        g_turn = !me;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mx);
        __sync_fetch_and_add(&g_load_ops, 1);
    }
    return NULL;
}
static void* sleeper(void* arg) {
    (void)arg;
    while (!g_stop) {
        struct timespec d = { 0, 100 * 1000 };
        nanosleep(&d, NULL);
        __sync_fetch_and_add(&g_load_ops, 1);
    }
    return NULL;
}

int main(int argc, char** argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 60;
    if (secs <= 0) secs = 60;
    // argv[2]: which load runs beside the 4 spinners (mode 0). s = signal
    // workers (modes 1,1,5,7 + the SIGUSR1 thread), p = page-fault workers
    // (mode 2 x2), l = blocking-syscall load threads. default "spl".
    const char* cfg = argc > 2 ? argv[2] : "spl";
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr1;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    int modes[16], nm = 0;
    for (int i = 0; i < 4; i++) modes[nm++] = 0;
    if (strchr(cfg, 'p')) { modes[nm++] = 2; modes[nm++] = 2; }
    if (strchr(cfg, 's')) { modes[nm++] = 1; modes[nm++] = 1; modes[nm++] = 5; modes[nm++] = 7; }
    g_nw = nm;
    for (int i = 0; i < g_nw; i++) {
        g_w[i].id = i; g_w[i].mode = modes[i];
        pthread_create(&g_w[i].th, NULL, worker, &g_w[i]);
    }
    pthread_t lt[16]; int nl = 0;
    static struct Pair pp, ps;
    int all = strchr(cfg, 'l') != NULL;   // l = every load below; P/U/F/N = one kind
    {
        if ((all || strchr(cfg, 'P')) && pipe(pp.a) == 0 && pipe(pp.b) == 0) {
            pthread_create(&lt[nl++], NULL, pinger, &pp);
            pthread_create(&lt[nl++], NULL, ponger, &pp);
        }
        int sv[2], sw[2];
        if ((all || strchr(cfg, 'U')) && socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, sw) == 0) {
            ps.a[0] = sv[0]; ps.a[1] = sv[1]; ps.b[0] = sw[0]; ps.b[1] = sw[1];
            pthread_create(&lt[nl++], NULL, pinger, &ps);
            pthread_create(&lt[nl++], NULL, ponger, &ps);
        }
        if (all || strchr(cfg, 'F')) {
            pthread_create(&lt[nl++], NULL, futexer, (void*)0L);
            pthread_create(&lt[nl++], NULL, futexer, (void*)1L);
        }
        if (all || strchr(cfg, 'N')) {
            pthread_create(&lt[nl++], NULL, sleeper, NULL);
            pthread_create(&lt[nl++], NULL, sleeper, NULL);
        }
    }
    fprintf(stderr, "[fpustress] %d workers (cfg %s, %d load threads) for %d s\n", g_nw, cfg, nl, secs);
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    long sent = 0;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec >= secs) break;
        for (int i = 0; i < g_nw; i++)
            if (g_w[i].mode & 1) { pthread_kill(g_w[i].th, SIGUSR1); sent++; }
        struct timespec d = { 0, 2 * 1000 * 1000 };
        nanosleep(&d, NULL);
    }
    g_stop = 1;
    for (int i = 0; i < nl; i++) pthread_join(lt[i], NULL);
    fprintf(stderr, "[fpustress] load ops=%ld\n", g_load_ops);
    long tot = 0, badr = 0;
    for (int i = 0; i < g_nw; i++) {
        pthread_join(g_w[i].th, NULL);
        fprintf(stderr, "[fpustress] t%d mode=%d rounds=%ld bad_rounds=%ld bad_regs=%ld pages=%ld\n",
                i, g_w[i].mode, g_w[i].rounds, g_w[i].bad_rounds, g_w[i].bad_regs, g_w[i].faults_touched);
        tot += g_w[i].rounds; badr += g_w[i].bad_rounds;
    }
    fprintf(stderr, "[fpustress] DONE pass=%ld fail=%ld signals_sent=%ld handled=%ld\n", tot - badr, badr, sent, g_sigs);
    return badr ? 1 : 0;
}
// end of file.
