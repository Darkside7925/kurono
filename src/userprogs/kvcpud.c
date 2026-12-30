// the threads a linux guest runs on, one per guest cpu plus some for disk requests.
// each call enters the kernel to run guest code or disk work until the slice ends, so
// a guest cpu is just an ordinary schedulable thread.
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <sys/syscall.h>

#define VCPU_CALL 0x4B564350L      // "KVCP": op 0 = how many guest cpus, op 1 = run cpu a, op 2 = disk worker a

static void* loop(long op, long a) {
    for (;;) {
        long r = syscall(VCPU_CALL, op, a);
        if (r == 0) sched_yield();
        else if (r == 3) usleep(2000);  // the computer is short of memory, the guest gives some back meanwhile
        else return 0;                  // over
    }
}
static void* cpu(void* a)  { return loop(1, (long)a); }
static void* disk(void* a) { return loop(2, (long)a); }

int main(void) {
    long n = syscall(VCPU_CALL, 0L, 0L);
    pthread_t t[80];
    int up = 0;
    if (n < 1) return 1;
    if (n > 64) n = 64;
    for (long i = 0; i < 4; i++) if (!pthread_create(&t[up], 0, disk, (void*)i)) up++;
    for (long i = 1; i < n; i++) if (!pthread_create(&t[up], 0, cpu, (void*)i)) up++;
    cpu(0);
    while (up) pthread_join(t[--up], 0);
    return 0;
}
