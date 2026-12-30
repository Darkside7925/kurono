// F_SETOWN must not reach a process that kill() would refuse: a program of user 1000 names one of user 1001 as the
// owner of its pipe and has SIGKILL sent there; the same towards a process of its own must still work.
//   musl-gcc -O1 -static -o sigowner sigowner.c && ./sigowner       run where setresuid is allowed (state noask)
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
static int hit(pid_t who) {
    int p[2], st = 0;
    if (pipe(p)) return -1;
    if (fcntl(p[0], F_SETOWN, who) || fcntl(p[0], F_SETSIG, SIGKILL)) { printf("sigowner: setown refused\n"); return 0; }
    fcntl(p[0], F_SETFL, O_ASYNC | O_NONBLOCK);
    if (write(p[1], "x", 1) != 1) return -1;
    usleep(300000);
    pid_t r = waitpid(who, &st, WNOHANG);
    close(p[0]); close(p[1]);
    return r == who;
}
static pid_t sleeper(uid_t u) {
    int p[2]; char ok = 0;
    if (pipe(p)) return -1;
    pid_t c = fork();
    if (!c) { ok = !u || !setresuid(u, u, u) ? 1 : 0; if (write(p[1], &ok, 1) != 1) _exit(1); for (;;) pause(); }
    if (read(p[0], &ok, 1) != 1 || !ok) return -1;
    return c;
}
int main(void) {
    pid_t own = sleeper(0), other = sleeper(getuid() + 1);
    if (own < 0 || other < 0) { printf("sigowner NOT RUN no second user\n"); return 1; }
    const int a = hit(own), b = hit(other);
    printf("sigowner %s own process %s, foreign process %s\n", a == 1 && b == 0 ? "PASS" : "FAILED", a == 1 ? "reached" : "not reached", b == 1 ? "KILLED" : "left alone");
    kill(own, 9); kill(other, 9);
    return 0;
}
