// posix_spawn, system, popen and exec in a program with threads. it runs itself again only as one of
// the leaf modes below, never as the test, and every process ends after 20 s.
#define T "spawnx"
#include "abi_test.h"
#include <spawn.h>
extern char **environ;
static char self[256];
static volatile unsigned long tick[4];
static volatile int stop;
static void *ticker(void *a) { long i = (long)a; while (!stop) { tick[i]++; usleep(1000); } return 0; }
static int threads_live(void) {
    unsigned long a[4]; for (int i = 0; i < 4; i++) a[i] = tick[i];
    for (long t0 = ms(); ms() - t0 < 1000; usleep(2000)) {
        int n = 0; for (int i = 0; i < 4; i++) n += tick[i] != a[i];
        if (n == 4) return 1;
    }
    return 0;
}
static int spawn_self(const char *mode, pid_t *pid) {
    char *av[] = { self, (char *)mode, 0 };
    return posix_spawn(pid, self, 0, 0, av, environ);
}
static int run_mode(const char *mode) {
    pid_t p = fork();
    if (!p) { alarm(20); execl(self, self, mode, (char *)0); _exit(120); }
    int st = -1; pid_t w = waitpid(p, &st, 0);
    return w == p ? st : -1;
}
static char want[32];
static void *exec_leaf(void *mode) { usleep(20000); execl(self, self, (char *)mode, want, (char *)0); _exit(121); }
static void *fork_child(void *a) { pid_t p = fork(); if (!p) { usleep(300000); _exit(9); } *(pid_t *)a = p; for (;;) pause(); }
static pthread_barrier_t bar;
static void *exec_race(void *a) { (void)a; pthread_barrier_wait(&bar); execl(self, self, "leaf-pid", want, (char *)0); _exit(121); }

int main(int argc, char **argv) {
    alarm(20);
    snprintf(self, sizeof self, "%s", argv[0]);
    snprintf(want, sizeof want, "%d", (int)getpid());
    if (argc > 1) {
        pthread_t th;
        if (!strcmp(argv[1], "leaf7")) return 7;
        if (!strcmp(argv[1], "leaf-pid")) return argc > 2 && atoi(argv[2]) == getpid() ? 42 : 43;
        if (!strcmp(argv[1], "leaf-wait")) { int st; pid_t w = waitpid(-1, &st, 0); return w > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 9 ? 44 : 45; }
        if (!strcmp(argv[1], "leader-alive")) { pthread_create(&th, 0, exec_leaf, "leaf-pid"); for (;;) pause(); }
        if (!strcmp(argv[1], "leader-gone")) { pthread_create(&th, 0, exec_leaf, "leaf-pid"); pthread_exit(0); }
        if (!strcmp(argv[1], "race")) {
            pthread_barrier_init(&bar, 0, 4);
            for (int i = 0; i < 3; i++) pthread_create(&th, 0, exec_race, 0);
            exec_race(0);
        }
        if (!strcmp(argv[1], "others-child") || !strcmp(argv[1], "others-child2")) {
            pid_t c = 0;
            pthread_create(&th, 0, fork_child, &c);
            while (!*(volatile pid_t *)&c) usleep(1000);
            if (argv[1][12]) { pthread_create(&th, 0, exec_leaf, "leaf-wait"); for (;;) pause(); }
            exec_leaf("leaf-wait");
        }
        return 119;
    }
    int st; pid_t p = 0;
    for (int round = 0; round < 2; round++) {       // without threads, then with them
        pid_t me = getpid();
        for (int i = 0; i < 60; i++) {
            st = -1; p = 0;
            int r = spawn_self("leaf7", &p);
            CHECK(r == 0 && p > 0 && p != me, "posix_spawn r=%d", r);
            errno = 0; pid_t w = waitpid(p, &st, 0);
            CHECK(w == p && WIFEXITED(st) && WEXITSTATUS(st) == 7, "round %d.%d pid %d w=%d status %x", round, i, p, w, st);
            CHECK(getpid() == me, "own number");
        }
        char *none[] = { "no-such-program", 0 };
        int r = posix_spawn(&p, "/tmp/no-such-program", 0, 0, none, environ);
        CHECK(r == ENOENT, "spawn of nothing r=%d", r);
        r = posix_spawnp(&p, "no-such-program", 0, 0, none, environ);
        CHECK(r == ENOENT, "spawnp of nothing r=%d", r);
        st = system("exit 5");
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 5, "system %x", st);
        FILE *f = popen("echo hello", "r");
        char b[32] = ""; if (f) { if (!fgets(b, sizeof b, f)) b[0] = 0; st = pclose(f); }
        CHECK(f && !strcmp(b, "hello\n") && st == 0, "popen '%s' %x", b, st);
        CHECK(getpid() == me, "own number after popen");
        if (round == 0) { pthread_t th; for (long i = 0; i < 4; i++) pthread_create(&th, 0, ticker, (void *)i); }
        CHECK(threads_live(), "threads after spawn, system, popen");
    }
    // exec that fails leaves the threads alone
    CHECK(execl("/tmp/no-such-program", "x", (char *)0) == -1 && errno == ENOENT, "exec of nothing");
    CHECK(threads_live(), "threads after ENOENT");
    setenv("PATH", "/no1:/no2:/no3", 1);
    CHECK(execlp("no-such-program", "x", (char *)0) == -1 && errno == ENOENT, "execlp of nothing");
    CHECK(threads_live(), "threads after execlp");
    int fd = open("/tmp/spawnx.txt", O_CREAT | O_TRUNC | O_WRONLY, 0755);
    if (write(fd, "this is no program\n", 19) != 19) CHECK(0, "write");
    close(fd);
    CHECK(execl("/tmp/spawnx.txt", "x", (char *)0) == -1 && errno == ENOEXEC, "exec of text");
    CHECK(threads_live(), "threads after ENOEXEC");
    CHECK(execl(self, (char *)8, (char *)0) == -1 && errno == EFAULT, "exec with a bad argument");
    CHECK(threads_live(), "threads after EFAULT");
    unlink("/tmp/spawnx.txt");
    stop = 1;
    for (int i = 0; i < 6; i++) {
        st = run_mode("leader-alive"); CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "leader alive %x", st);
        st = run_mode("leader-gone");  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "leader gone %x", st);
        st = run_mode("race");         CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42, "race %x", st);
        if (i < 2) {
            st = run_mode("others-child");  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 44, "child of another thread %x", st);
            st = run_mode("others-child2"); CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 44, "child of another thread, exec in a third %x", st);
        }
    }
    CHECK(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD, "a child is left");
    return done();
}
