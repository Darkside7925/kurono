// a single step in a guest: the #db's exit qualification gives dr6 its BS bit.
#include <stddef.h>
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
int main(void) {
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid == 0) {
        if (ptrace(PTRACE_TRACEME, 0, 0, 0) < 0) _exit(2);
        raise(SIGSTOP);
        volatile int x = 1;
        x++;
        _exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) { puts("guestdr6: no stop"); return 1; }
    if (ptrace(PTRACE_SINGLESTEP, pid, 0, 0) < 0) { perror("singlestep"); return 1; }
    if (waitpid(pid, &st, 0) != pid) { puts("guestdr6: no step"); return 1; }
    if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGTRAP) { printf("guestdr6: bad stop %x\n", st); kill(pid, SIGKILL); return 1; }
    unsigned long dr6 = (unsigned long)ptrace(PTRACE_PEEKUSER, pid, (void*)offsetof(struct user, u_debugreg[6]), 0);
    if (!(dr6 & 0x4000UL)) { printf("guestdr6: dr6 missing bs: 0x%lx\n", dr6); kill(pid, SIGKILL); return 1; }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    puts("guestdr6 ok");
    return 0;
}
