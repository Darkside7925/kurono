#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>

static int fails;
#define OK(n) printf("wsig: OK %s\n", n)
#define FAIL(n, ...) do { printf("wsig: FAIL %s ", n); printf(__VA_ARGS__); printf("\n"); fails++; } while (0)

static void run_case(const char *name, int sig, int stop) {
    int pfd[2];
    if (pipe(pfd) != 0) { FAIL(name, "pipe errno=%d", errno); return; }
    pid_t t = fork();
    if (t < 0) { FAIL(name, "fork errno=%d", errno); return; }
    if (t == 0) {
        signal(sig, SIG_DFL);
        setpgid(0, 0);
        close(pfd[0]);
        pid_t s = fork();
        if (s == 0) { for (;;) pause(); }
        char line[32];
        int n = snprintf(line, sizeof(line), "%d\n", (int)s);
        write(pfd[1], line, n);
        close(pfd[1]);
        int st;
        while (wait4(s, &st, 0, NULL) < 0 && errno == EINTR) {}
        _exit(0);
    }
    close(pfd[1]);
    char line[32]; int n = 0;
    while (n < (int)sizeof(line) - 1) {
        ssize_t r = read(pfd[0], line + n, sizeof(line) - 1 - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (int)r;
        if (memchr(line, '\n', n)) break;
    }
    line[n] = 0;
    pid_t sleeper = (pid_t)atoi(line);
    close(pfd[0]);
    usleep(250000);
    if (kill(t, sig) != 0) { FAIL(name, "kill errno=%d", errno); if (sleeper > 0) kill(sleeper, SIGKILL); kill(t, SIGKILL); waitpid(t, NULL, 0); return; }
    int st = 0; pid_t r = 0; int how = 0;
    for (int i = 0; i < 300; i++) {
        if (stop) r = waitpid(t, &st, WUNTRACED | WNOHANG);
        else r = waitpid(t, &st, WNOHANG);
        if (r == t) { how = 1; break; }
        if (r < 0 && errno != EINTR) { how = -1; break; }
        usleep(10000);
    }
    if (how != 1) {
        FAIL(name, "child still parked after signal (r=%d errno=%d)", (int)r, errno);
        kill(t, SIGKILL); waitpid(t, NULL, 0);
    } else if (stop) {
        if (!WIFSTOPPED(st) || WSTOPSIG(st) != sig) FAIL(name, "status=0x%x", st);
        else OK(name);
        kill(t, SIGCONT); kill(t, SIGKILL); waitpid(t, NULL, 0);
    } else {
        if (WIFSTOPPED(st)) {
            FAIL(name, "stopped not killed status=0x%x", st);
            kill(t, SIGKILL);
        } else if (!WIFSIGNALED(st) || WTERMSIG(st) != sig) FAIL(name, "status=0x%x", st);
        else OK(name);
        waitpid(t, NULL, 0);
    }
    if (sleeper > 0) kill(sleeper, SIGKILL);
}

int main(void) {
    run_case("wait4_term", SIGTERM, 0);
    run_case("wait4_int", SIGINT, 0);
    run_case("wait4_tstp", SIGTSTP, 1);
    if (fails) { printf("wsig: FAILED %d\n", fails); return 1; }
    printf("wsig: PASS\n");
    return 0;
}
