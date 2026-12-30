// rowrite FILE: the kernel must not write where the program may only read.
// FILE is mapped read only; four system calls get a result pointer into it, then a vfork child
// gets its stack there. afterwards this mapping, and a fresh one in another process, must be FILE.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
static unsigned char* ref; static size_t sz; static const char* path; static int fails;
static size_t at0;   // every case has two pages of its own
static int other(void) { fflush(stdout); pid_t k = fork(); if (!k) { int f = open(path, O_RDONLY); unsigned char* p = mmap(0, sz, PROT_READ, MAP_PRIVATE, f, 0); _exit(p == MAP_FAILED || memcmp(p + at0, ref + at0, 8192) ? 1 : 0); } int st = 0; waitpid(k, &st, 0); return st != 0; }
static void check(const char* w, long r, unsigned char* at, unsigned char* base) {
    int own = memcmp(base, ref + at0, 8192) != 0, o = other(), bad = own || o || r == 0 || r > 1;
    printf("rowrite %-12s ret=%ld own_mapping_changed=%d other_process_sees_it=%d %s\n", w, r == 1 ? 0 : r, own, o, bad ? "FAIL" : "PASS"); fails += bad; (void)at;
}
// every system call with pointers into the read only page, in a child of its own
static int skip(int n) { static const int q[] = {155, 159, 161, 164, 170, 171, 227, 305, 105, 106, 113, 114, 117, 119, 122, 123, 13, 15, 34, 56, 57, 58, 59, 60, 61, 62, 101, 109, 112, 124, 130, 134, 163, 165, 166, 167, 168, 169, 172, 173, 174, 175, 176, 200, 231, 234, 246, 247, 272, 298, 308, 320, 322, 323, 424, 435, 23, 270, 35, 230}; for (int i = 0; i < (int)(sizeof q / sizeof *q); i++) if (q[i] == n) return 1; return 0; }
static void sweep(int f) {
    // it calls everything with odd arguments, as root chmod("/"), settimeofday and adjtimex among them:
    // only inside a throwaway kurono, never on a linux somebody uses
    if (access("/system/bin/bash", F_OK) || geteuid() == 0) { printf("rowrite sweep: not here (only as a user inside kurono)\n"); return; }
    int hit = 0, own = 0, ran = 0; signal(SIGPIPE, SIG_IGN); char list[900] = ""; int sv[2];
    for (int n = getenv("FROM") ? atoi(getenv("FROM")) : 0; n < 440; n++) {
        if (getenv("EACH") || n % 40 == 0) { printf("rowrite sweep at %d:%s\n", n, list); fflush(stdout); }
        if (skip(n) || (n > 334 && n < 424)) continue; ran++; at0 = (size_t)(n % 40) * 8192; fflush(stdout);
        pid_t k = fork(); if (!k) {
            for (int s = 1; s < 32; s++) signal(s, SIG_DFL); alarm(1); setpgid(0, 0); int nl = open("/dev/null", O_RDWR); dup2(nl, 0); dup2(nl, 1); dup2(nl, 2); int z = open("/dev/zero", O_RDWR), d = open("/", O_RDONLY); pipe(sv); write(sv[1], "xxxxxxxxxxxxxxxx", 16); (void)d;
            unsigned char* p = mmap(0, 8192, PROT_READ, MAP_PRIVATE, f, at0); volatile char x = p[0]; x = p[4096]; (void)x; long a = (long)(p + 2048), b = (long)(p + 4096 - 8);
            long A[][6] = {{a, a, a, a, a, a}, {z, a, 64, 0, 0, 0}, {sv[0], a, 8, 0, 0, 0}, {0, a, a, a, 0, 0}, {1, a, a, 8, 0, 0}, {a, 64, 0, 0, 0, 0}, {-100, (long)"/", a, 0, 0, 0}, {(long)"/", a, 256, 0, 0, 0}, {d, a, 512, 0, 0, 0}, {0, 0, a, 8, 0, 0}, {getpid(), a, 128, a, 0, 0}, {0, b, b, b, 0, 0}, {z, b, 64, 0, 0, 0}, {b, 64, 0, 0, 0, 0}, {0, 0, 0, a, a, a}, {-100, (long)"/", 0, 0xfff, a, 0}, {getpid(), 7, 0, a, 0, 0}, {1, 1, 0, a, 0, 0}};
            for (int i = 0; i < (int)(sizeof A / sizeof *A); i++) { if (n == 9 || n == 10 || n == 11 || n == 25 || n == 28) break; syscall(n, A[i][0], A[i][1], A[i][2], A[i][3], A[i][4], A[i][5]); }
            _exit(memcmp(p, ref + at0, 8192) ? 3 : 0); }
        int st = 0, t = 0; while (waitpid(k, &st, WNOHANG) == 0) { usleep(2000); if (++t == 600) { kill(k, SIGKILL); waitpid(k, &st, 0); break; } }
        if (WIFEXITED(st) && WEXITSTATUS(st) == 3) own++;
        int o = other(); if (o || (WIFEXITED(st) && WEXITSTATUS(st) == 3)) { char t[16]; snprintf(t, sizeof t, " %d%s", n, o ? "!" : ""); if (strlen(list) < 880) strcat(list, t); if (o) { hit++; } }
    }
    printf("rowrite sweep calls=%d own_page_changed=%d others_see_it=%d:%s %s\n", ran, own, hit, list, own || hit ? "FAIL" : "PASS"); fails += own + hit;
}
int main(int c, char** v) {
    path = c > 1 ? v[1] : "/bin/sh"; struct stat s; int f = open(path, O_RDONLY); if (f < 0 || fstat(f, &s)) return 1; sz = s.st_size & ~4095ul; ref = malloc(sz); size_t n = 0; while (n < sz) { ssize_t r = read(f, ref + n, sz - n); if (r <= 0) break; n += r; }
    for (int border = 0; border < 2; border++) {
        size_t off = border ? 4096 - 4 : 256; char t[40]; unsigned char* p;
        struct { const char* n; long nr, a; } q[] = {{"clock_getres", 229, 1}, {"ustat", 136, 0}, {"statfs", 137, (long)"/"}, {"fstatfs", 138, f}, {"stat", 4, (long)"/"}, {"fstat", 5, f}, {"times", 100, -1}, {"getcwd", 79, -2}, {"uname", 63, -1}, {"sysinfo", 99, -1}, {"getrusage", 98, 0}, {"gettimeofday", 96, -1}, {"pipe", 22, -1}, {"getrlimit", 97, 7}, {"sigpending", 127, -3}};
        for (int i = 0; i < (int)(sizeof q / sizeof *q); i++) {
            at0 += 8192; p = mmap(0, 8192, PROT_READ, MAP_PRIVATE, f, at0); volatile char x = p[0]; x = p[4096]; (void)x; errno = 0; long a = (long)(p + off), r;
            if (q[i].a == -1) r = syscall(q[i].nr, a, 0); else if (q[i].a == -2) r = syscall(q[i].nr, a, 64); else if (q[i].a == -3) r = syscall(q[i].nr, a, 8); else r = syscall(q[i].nr, q[i].a, a);
            if (r < 0) r = -errno; snprintf(t, sizeof t, "%s%s", q[i].n, border ? "/border" : ""); if (r == -ENOSYS) r = 1; check(t, r, p + off, p); munmap(p, 8192);
        }
    }
    unsigned char* w = mmap((void*)0x3FB00000, 8192, PROT_READ, MAP_PRIVATE | MAP_FIXED, f, at0 += 8192); volatile char x = w[0]; x = w[4096]; (void)x;
    if (w != MAP_FAILED) {
        long r; void* sp = w + 4096 + 512; fflush(stdout);
        __asm__ volatile("syscall\n test %%rax,%%rax\n jnz 1f\n movabs $0x5a5a5a5a5a5a5a5a,%%rax\n mov %%rax,(%%rsp)\n mov %%rax,8(%%rsp)\n mov %%rax,1024(%%rsp)\n xor %%edi,%%edi\n mov $60,%%eax\n syscall\n 1:\n" : "=a"(r) : "a"(56L), "D"((long)(CLONE_VM | CLONE_VFORK | SIGCHLD)), "S"(sp), "d"(0L) : "rcx", "r11", "r10", "r8", "memory");
        int st = 0; if (r > 0) waitpid((pid_t)r, &st, 0); check("vfork stack", 1, 0, w);
    }
    if (c > 2) sweep(f);
    printf("rowrite %s\n", fails ? "FAIL" : "PASS"); return fails != 0;
}
