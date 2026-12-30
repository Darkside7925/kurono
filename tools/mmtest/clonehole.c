// clonehole: a vfork child whose stack lies in a hole. the child may die or the call may fail,
// the machine must go on. and clock_getres gives 64 bit values.
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
int main(void) {
    struct timespec ts = {-1, -1}; long rc = syscall(SYS_clock_getres, 1, &ts); printf("clock_getres rc=%ld sec=%ld nsec=%ld %s\n", rc, (long)ts.tv_sec, ts.tv_nsec, ts.tv_sec == 0 && ts.tv_nsec > 0 ? "PASS" : "FAIL");
    char* w = mmap((void*)0x3FB00000, 131072, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); if (w == MAP_FAILED) perror("map"); else { memset(w, 1, 131072); munmap(w, 131072); }
    for (int i = 0; i < 3; i++) {
        long r; void* sp = (void*)(0x3FB00000ul + 65536 + (i == 2 ? 131072 - 64 : i * 4096)); if (i == 2) sp = (void*)(0x3FB00000ul + 4096 - 64); fflush(stdout);
        __asm__ volatile("syscall\n test %%rax,%%rax\n jnz 1f\n xor %%edi,%%edi\n mov $60,%%eax\n syscall\n 1:\n" : "=a"(r) : "a"(56L), "D"((long)(CLONE_VM | CLONE_VFORK | SIGCHLD)), "S"(sp), "d"(0L) : "rcx", "r11", "r10", "r8", "memory");
        int st = 0; if (r > 0) waitpid((pid_t)r, &st, 0); printf("clonehole %d: clone=%ld status=%x still here PASS\n", i, r > 0 ? 1 : r, st);
    }
    return 0;
}
