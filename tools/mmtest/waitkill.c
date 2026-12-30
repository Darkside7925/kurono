// waitkill ROUNDS [MS TO WAIT FOR THE END OF ITS PIPE]: a child that a signal or a fault has ended must be found by every kind of wait, once, with
// the right signal, and SIGCHLD must not come before the child can be waited for.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static volatile sig_atomic_t got, h_pid, h_st;
static void on_chld(int s) { (void)s; got++; }
static void on_reap(int s) { (void)s; int e = errno, st; pid_t p; while ((p = waitpid(-1, &st, WNOHANG)) > 0) { h_pid = p; h_st = st; } got++; errno = e; }
static long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
enum { BLOCK, NOHANG, ID, IDNOHANG, HANDLER, ANY, NMODES };
static const char* names[] = { "waitpid", "waitpid WNOHANG", "waitid", "waitid WNOHANG", "SIGCHLD handler", "waitpid(-1), another child asleep" };
static volatile int* beat;
// the other child: asleep, until nothing has moved for 3 s. then it ends, which wakes a parent that
// slept through the end of the first.
static pid_t sleeper(void) { pid_t p = fork(); if (!p) { int was = -1; for (int n = 0; n < 30; n++) { if (*beat != was) { was = *beat; n = 0; } usleep(100000); } _exit(9); } return p; }
int main(int c, char** v) {
    int rounds = c > 1 ? atoi(v[1]) : 400, all = 0, eof_ms = c > 2 ? atoi(v[2]) : 3000;
    beat = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int m = 0; m < NMODES; m++) {
        int echild = 0, wrong = 0, twice = 0, late = 0, nochld = 0, noeof = 0; long slow = 0;
        struct sigaction a; memset(&a, 0, sizeof a); a.sa_handler = m == HANDLER ? on_reap : on_chld; a.sa_flags = SA_RESTART; sigaction(SIGCHLD, &a, 0);
        pid_t other = m == ANY ? sleeper() : 0;
        for (int r = 0; r < rounds * (m == ANY ? 5 : 1); r++) {
            ++*beat;
            const int k = m == ANY && r % 5 ? 6 : r % 7; int up[2]; if (pipe(up)) return 2;
            sigset_t bl, old; sigemptyset(&bl); sigaddset(&bl, SIGCHLD); sigprocmask(SIG_BLOCK, &bl, &old); got = 0; h_pid = 0; h_st = 0;
            pid_t p = fork();
            if (!p) {
                signal(SIGCHLD, SIG_DFL); sigprocmask(SIG_SETMASK, &old, 0); close(up[0]); if (write(up[1], "r", 1) != 1) _exit(3);
                if (k == 3) *(volatile int*)8 = 1;
                if (k == 4) __asm__ volatile("ud2");
                if (k == 5) __asm__ volatile("xor %%eax,%%eax\n xor %%edx,%%edx\n div %%eax" ::: "eax", "edx");
                if (k == 6) _exit(7);
                for (volatile double x = 1;;) x = x * 1.0000001 + 1e-9;
            }
            static const int sig[] = { SIGTERM, SIGKILL, SIGSEGV, SIGSEGV, SIGILL, SIGFPE, 0 };
            char b; close(up[1]); if (read(up[0], &b, 1) != 1) wrong++;
            if (r % 5 && m != ANY) usleep((r % 11) * 700);
            if (k < 3) kill(p, sig[k]);
            // the other end of its pipe goes with it, before anybody waits for it
            if (r % 3 == 0 && m != ANY) { struct pollfd f = { up[0], POLLIN, 0 }; const long e0 = ms(); if (poll(&f, 1, eof_ms) != 1 || read(up[0], &b, 1) != 0) noeof++; if (ms() - e0 > slow) slow = ms() - e0; }
            else if (r % 4) { if (m == ANY) { for (volatile int i = 0; i < (r % 97) * 300; i++) {} } else usleep((r % 13) * 500); }
            if (m == HANDLER || (r & 1)) sigprocmask(SIG_SETMASK, &old, 0);
            int st = -1, w = -1, e = 0; const long t0 = ms();
            if (m == BLOCK) { w = waitpid(p, &st, 0); e = errno; }
            if (m == ANY) { w = waitpid(-1, &st, 0); e = errno; if (w == other) { late++; other = sleeper(); w = waitpid(p, &st, 0); } }
            if (m == NOHANG) { while ((w = waitpid(p, &st, WNOHANG)) == 0 && ms() - t0 < 5000) if (r & 2) usleep(200); e = errno; }
            if (m == ID || m == IDNOHANG) {
                siginfo_t i; int q;
                do { memset(&i, 0, sizeof i); q = waitid(P_PID, p, &i, WEXITED | (m == IDNOHANG ? WNOHANG : 0)); e = errno; } while (!q && !i.si_pid && ms() - t0 < 5000);
                w = q ? -1 : i.si_pid; st = i.si_code == CLD_EXITED ? i.si_status << 8 : i.si_status;
                if (!q && i.si_code != (sig[k] ? CLD_KILLED : CLD_EXITED) && i.si_code != CLD_DUMPED) wrong++;
            }
            if (m == HANDLER) { while (!h_pid && ms() - t0 < 3000) usleep(200); w = h_pid; st = h_st; if (!w) { late++; w = waitpid(p, &st, 0); } }
            st &= 0xFF7F;   // without the core dump bit
            if (w != p) { if (w < 0 && e == ECHILD) echild++; else late++; while (waitpid(p, &st, 0) < 0 && errno == ECHILD && ms() - t0 < 1000) usleep(1000); }
            else if (sig[k] ? !(WIFSIGNALED(st) && WTERMSIG(st) == sig[k]) : !(WIFEXITED(st) && WEXITSTATUS(st) == 7)) { if (!wrong++) printf("%s round %d: status %x\n", names[m], r, st); }
            else if (m == ANY) { if (waitpid(-1, &st, WNOHANG) != 0) twice++; }
            else if (waitpid(-1, &st, WNOHANG) != -1 || errno != ECHILD) { twice++; usleep(20000); while (waitpid(-1, &st, WNOHANG) > 0) {} }
            sigset_t pend; sigpending(&pend); if (!got && !sigismember(&pend, SIGCHLD)) nochld++;
            sigprocmask(SIG_SETMASK, &old, 0); close(up[0]);
        }
        if (other) { int st; kill(other, SIGKILL); waitpid(other, &st, 0); }
        const int bad = echild + wrong + twice + late + nochld + noeof; all += bad;
        printf("waitkill %s: rounds=%d echild=%d wrong_status=%d told_twice=%d never=%d no_sigchld=%d no_eof=%d slowest_eof=%ldms %s\n", names[m], rounds * (m == ANY ? 5 : 1), echild, wrong, twice, late, nochld, noeof, slow, bad ? "FAIL" : "PASS");
        fflush(stdout);
    }
    return all ? 1 : 0;
}
