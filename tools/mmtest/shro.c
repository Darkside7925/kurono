// shro FILE: a file opened for reading only and mapped shared must stay as it is, however the
// place was used before and whatever writes there. FILE is made by the test.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>
static sigjmp_buf jb; static void h(int s) { (void)s; siglongjmp(jb, 1); }
static unsigned char ref[8192]; static const char* path;
static int spoiled(void) { fflush(stdout); pid_t k = fork(); if (!k) { int f = open(path, O_RDONLY); unsigned char b[8192]; unsigned char* p = mmap(0, 8192, PROT_READ, MAP_SHARED, f, 0); long r = pread(f, b, 8192, 0); _exit((memcmp(p, ref, 8192) ? 1 : 0) | (r != 8192 || memcmp(b, ref, 8192) ? 2 : 0)); } int st = 0; waitpid(k, &st, 0); return WEXITSTATUS(st); }
int main(int c, char** v) {
    (void)c; path = v[1]; for (int i = 0; i < 8192; i++) ref[i] = (unsigned char)(i * 7 + 3);
    int w = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644); if (w < 0 || write(w, ref, 8192) != 8192) { printf("shro: cannot make %s\n", path); return 1; }
    struct statfs sf; fstatfs(w, &sf); unsigned char* keep = mmap(0, 8192, 3, MAP_SHARED, w, 0); volatile char t = keep[0]; (void)t; close(w); int f = open(path, O_RDONLY), z = open("/dev/zero", O_RDONLY), bad = 0;
    signal(SIGSEGV, h); signal(SIGBUS, h);
    for (int touched = 0; touched < 2; touched++) {
        char* a = mmap(0, 1 << 20, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); if (touched) memset(a, 1, 1 << 20);
        volatile char* p = mmap(a + 65536, 8192, PROT_READ, MAP_SHARED | MAP_FIXED, f, 0); if (p == (volatile char*)MAP_FAILED) { printf("shro: map errno %d\n", errno); return 1; } volatile char x = p[0]; x = p[4096]; (void)x;
        long r = read(z, (void*)(p + 100), 50); int re = r == -1 && errno == EFAULT; int s1 = spoiled();
        volatile int went = 0; if (!sigsetjmp(jb, 1)) { p[4200] = 0x55; went = 1; } int s2 = spoiled(); int mp = mprotect((void*)p, 8192, 3) == 0;
        volatile int went2 = 0; if (!sigsetjmp(jb, 1)) { p[300] = 0x66; went2 = 1; } int s3 = spoiled(); int all = !re || went || mp || went2 || s1 || s2 || s3; bad += all;
        printf("shro fs=%lx touched=%d read_into_it=%s store_went_through=%d mprotect_allowed=%d store_after=%d spoiled=%d,%d,%d %s\n", (long)sf.f_type, touched, re ? "EFAULT" : "ok", went, mp, went2, s1, s2, s3, all ? "FAIL" : "PASS");
        munmap(a, 1 << 20);
    }
    return bad;
}
