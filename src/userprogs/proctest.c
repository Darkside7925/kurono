// proctest - process, signal and limit system calls, one [proctest] line per check
// (kurono.proctest=1, headless, uid 1000; lines go to stderr = com1). each case
// runs in its own child with a deadline, so a hang fails that case only.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROG "/system/bin/proctest"
#define D "/tmp/proctest"

static int g_pass, g_fail;
static const char* g_case = "";

// inside a case: a failed check ends the case with its line number
#define CK(x) do { if (!(x)) { fprintf(stderr, "[proctest] %s: line %d: %s (errno %d)\n", g_case, __LINE__, #x, errno); _exit(1); } } while (0)

static long now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void msleep(int ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}
static void burn(int ms) {
    long end = now_ms() + ms;
    volatile unsigned v = 0;
    while (now_ms() < end) for (int i = 0; i < 100000; i++) v += i;
}

static void run(const char* name, void (*fn)(void)) {
    g_case = name;
    pid_t c = fork();
    if (c == 0) { fn(); _exit(0); }
    int st = 0, ok = 0, done = 0;
    long end = now_ms() + 20000;
    while (c > 0 && now_ms() < end) {
        pid_t r = waitpid(c, &st, WNOHANG);
        if (r == c) { done = 1; ok = WIFEXITED(st) && WEXITSTATUS(st) == 0; break; }
        if (r < 0) break;
        msleep(20);
    }
    if (!done && c > 0) {
        fprintf(stderr, "[proctest] %s: no result within 15 s\n", name);
        kill(c, SIGKILL);
        msleep(200);
        waitpid(c, &st, WNOHANG);
    }
    fprintf(stderr, "[proctest] %s %s\n", name, ok ? "PASS" : "FAIL");
    if (ok) g_pass++; else g_fail++;
}

static volatile sig_atomic_t g_got[65];
static volatile sig_atomic_t g_si_pid, g_si_code;
static void h_count(int s) { g_got[s]++; }
static void h_info(int s, siginfo_t* si, void* u) { (void)u; g_got[s]++; g_si_pid = si->si_pid; g_si_code = si->si_code; }
static void on(int sig) {
    struct sigaction a; memset(&a, 0, sizeof(a));
    a.sa_handler = h_count; sigaction(sig, &a, 0);
}
static int wait_for(int sig, int ms) {
    long end = now_ms() + ms;
    while (!g_got[sig] && now_ms() < end) msleep(10);
    return g_got[sig] != 0;
}

// 1. pause
static void t_pause_alarm(void) {
    on(SIGALRM);
    struct itimerval it = { {0, 0}, {0, 400000} };
    CK(setitimer(ITIMER_REAL, &it, 0) == 0);
    long t0 = now_ms();
    int r = pause();
    CK(r == -1 && errno == EINTR);
    CK(now_ms() - t0 >= 300);
    CK(g_got[SIGALRM] == 1);
}
static void t_pause_kill(void) {
    on(SIGUSR1);
    pid_t me = getpid();
    pid_t c = fork();
    if (c == 0) { msleep(500); kill(me, SIGUSR1); _exit(0); }
    long t0 = now_ms();
    CK(pause() == -1 && errno == EINTR);
    CK(now_ms() - t0 >= 400 && g_got[SIGUSR1] == 1);
}

// 2. access
static void t_access_modes(void) {
    int fd = open(D "/f", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    CK(fd >= 0); close(fd);
    CK(chmod(D "/f", 0644) == 0);
    CK(access(D "/f", R_OK | W_OK) == 0);
    CK(access(D "/f", X_OK) == -1 && errno == EACCES);
    CK(chmod(D "/f", 0000) == 0);
    CK(access(D "/f", F_OK) == 0);
    CK(access(D "/f", R_OK) == -1 && errno == EACCES);
    CK(access(D "/f", W_OK) == -1 && errno == EACCES);
    CK(chmod(D "/f", 0755) == 0);
    CK(access(D "/f", R_OK | X_OK) == 0);
    CK(access(D "/nothing", F_OK) == -1 && errno == ENOENT);
}
static void t_access_system(void) {
    CK(access("/system/bin/proctest", X_OK) == 0);
    CK(access("/system/bin/proctest", W_OK) == -1 && errno == EACCES);
    CK(access("/system/bin/busybox", X_OK) == 0);
    CK(access("/dev/null", R_OK | W_OK) == 0);
    CK(access("/tmp", R_OK | W_OK | X_OK) == 0);
    CK(access("/dev/shm", W_OK | X_OK) == 0);
    CK(access("/home/user", W_OK) == 0);
}
static void t_access_at(void) {
    int fd = open(D "/g", O_CREAT | O_WRONLY, 0644);
    CK(fd >= 0); close(fd);
    int dfd = open(D, O_RDONLY | O_DIRECTORY);
    CK(dfd >= 0);
    CK(syscall(SYS_faccessat, dfd, "g", F_OK) == 0);
    CK(syscall(SYS_faccessat, 200, "g", F_OK) == -1 && errno == EBADF);
    CK(syscall(439, dfd, "g", R_OK, 0) == 0);
    CK(syscall(439, dfd, "g", X_OK, 0x200) == -1 && errno == EACCES);
    CK(syscall(439, dfd, "g", F_OK, 0x7000) == -1 && errno == EINVAL);
    unlink(D "/dangle");
    CK(symlink(D "/no-such", D "/dangle") == 0);
    CK(syscall(439, AT_FDCWD, D "/dangle", F_OK, 0) == -1 && errno == ENOENT);
    CK(syscall(439, AT_FDCWD, D "/dangle", F_OK, 0x100) == 0);
}
// every program the system ships must still be executable
static void t_access_shipped(void) {
    const char* dirs[] = { "/system/bin", "/usr/bin", "/bin" };
    int bad = 0, seen = 0;
    for (int d = 0; d < 3; d++) {
        DIR* dp = opendir(dirs[d]);
        if (!dp) continue;
        struct dirent* e;
        while ((e = readdir(dp))) {
            char p[600]; unsigned char m[4] = {0};
            snprintf(p, sizeof(p), "%s/%s", dirs[d], e->d_name);
            struct stat st;
            if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            int fd = open(p, O_RDONLY);
            if (fd < 0) continue;
            int n = read(fd, m, 4); close(fd);
            if (n != 4 || !((m[0] == 0x7F && m[1] == 'E') || (m[0] == '#' && m[1] == '!'))) continue;
            seen++;
            if (access(p, X_OK) != 0) { bad++; if (bad < 8) fprintf(stderr, "[proctest] no x bit: %s mode %o uid %u\n", p, st.st_mode, st.st_uid); }
        }
        closedir(dp);
    }
    CK(seen > 0 && bad == 0);
}

// 3. wait
static void t_wait_pgrp(void) {
    pid_t a = fork();
    if (a == 0) { setpgid(0, 0); msleep(100); _exit(3); }
    setpgid(a, a);
    pid_t b = fork();
    if (b == 0) { msleep(600); _exit(4); }
    int st = 0;
    CK(waitpid(-99999, &st, WNOHANG) == -1 && errno == ECHILD);
    CK(waitpid(0, &st, 0) == b && WEXITSTATUS(st) == 4);   // a exited first, in another group
    CK(waitpid(-a, &st, 0) == a && WEXITSTATUS(st) == 3);
}
static void t_wait_rusage(void) {
    struct rusage before, after, self, ru;
    CK(getrusage(RUSAGE_CHILDREN, &before) == 0);
    pid_t c = fork();
    if (c == 0) { burn(400); _exit(0); }
    int st;
    CK(wait4(c, &st, 0, &ru) == c);
    long ms = (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000 + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000;
    CK(ms >= 100 && ms < 3000);
    CK(getrusage(RUSAGE_CHILDREN, &after) == 0);
    long d = (after.ru_utime.tv_sec + after.ru_stime.tv_sec - before.ru_utime.tv_sec - before.ru_stime.tv_sec) * 1000 +
             (after.ru_utime.tv_usec + after.ru_stime.tv_usec - before.ru_utime.tv_usec - before.ru_stime.tv_usec) / 1000;
    CK(d >= 100);
    burn(300);
    CK(getrusage(RUSAGE_SELF, &self) == 0);
    CK(self.ru_utime.tv_sec * 1000 + self.ru_utime.tv_usec / 1000 + self.ru_stime.tv_sec * 1000 + self.ru_stime.tv_usec / 1000 >= 100);
    struct tms t;
    times(&t);
    CK(t.tms_utime + t.tms_stime >= 10 && t.tms_cutime + t.tms_cstime >= 10);
}
static void t_wait_nowait(void) {
    pid_t c = fork();
    if (c == 0) _exit(5);
    siginfo_t si; memset(&si, 0, sizeof(si));
    CK(waitid(P_PID, c, &si, WEXITED | WNOWAIT) == 0);
    CK(si.si_pid == c && si.si_status == 5 && si.si_code == CLD_EXITED);
    int st;
    CK(waitpid(c, &st, 0) == c && WEXITSTATUS(st) == 5);
    pid_t g = fork();
    if (g == 0) { setpgid(0, 0); _exit(6); }
    setpgid(g, g);
    memset(&si, 0, sizeof(si));
    CK(waitid(P_PGID, g, &si, WEXITED) == 0 && si.si_pid == g && si.si_status == 6);
    CK(waitid(P_ALL, 0, &si, WNOHANG) == -1 && errno == EINVAL);
}
static void t_wait_stop(void) {
    pid_t c = fork();
    if (c == 0) { for (;;) msleep(50); }
    msleep(100);
    int st = 0;
    CK(kill(c, SIGSTOP) == 0);
    CK(waitpid(c, &st, WUNTRACED) == c && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    CK(kill(c, SIGCONT) == 0);
    CK(waitpid(c, &st, WCONTINUED) == c && WIFCONTINUED(st));
    siginfo_t si; memset(&si, 0, sizeof(si));
    CK(kill(c, SIGSTOP) == 0);
    CK(waitid(P_PID, c, &si, WSTOPPED) == 0 && si.si_code == CLD_STOPPED && si.si_status == SIGSTOP);
    kill(c, SIGKILL);
    CK(waitpid(c, &st, 0) == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
}
static void t_wait_killed(void) {
    on(SIGCHLD);
    pid_t c = fork();
    if (c == 0) { for (;;) msleep(50); }
    pid_t k = fork();
    if (k == 0) { msleep(400); kill(c, SIGKILL); _exit(0); }
    int st = 0;
    pid_t r;
    do r = waitpid(c, &st, 0); while (r == -1 && errno == EINTR);
    CK(r == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    CK(wait_for(SIGCHLD, 1000));
}
static void t_wait_eintr(void) {
    struct sigaction a; memset(&a, 0, sizeof(a));
    a.sa_handler = h_count; sigaction(SIGALRM, &a, 0);
    pid_t c = fork();
    if (c == 0) { msleep(1500); _exit(0); }
    struct itimerval it = { {0, 0}, {0, 200000} };
    setitimer(ITIMER_REAL, &it, 0);
    int st;
    CK(waitpid(c, &st, 0) == -1 && errno == EINTR && g_got[SIGALRM] == 1);
    kill(c, SIGKILL);
}

// 4. automatic reaping
static void autoreap_case(int flags, void (*h)(int)) {
    struct sigaction a; memset(&a, 0, sizeof(a));
    a.sa_handler = h; a.sa_flags = flags;
    CK(sigaction(SIGCHLD, &a, 0) == 0);
    pid_t c = fork();
    if (c == 0) { msleep(100); _exit(0); }
    int st;
    CK(waitpid(c, &st, 0) == -1 && errno == ECHILD);
    pid_t d = fork();
    if (d == 0) _exit(0);
    msleep(400);
    CK(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD);
}
static void t_sigign(void) { autoreap_case(0, SIG_IGN); }
static void t_nocldwait(void) { autoreap_case(SA_NOCLDWAIT, SIG_DFL); }

// 5. limits
static void t_rlimit_defaults(void) {
    struct rlimit r;
    CK(getrlimit(RLIMIT_STACK, &r) == 0 && r.rlim_cur == 8u << 20);
    CK(getrlimit(RLIMIT_NOFILE, &r) == 0 && r.rlim_cur == 1024 && r.rlim_max == 1024);
}
static void t_rlimit_store(void) {
    struct rlimit r = { 100, 200 }, o;
    CK(setrlimit(RLIMIT_NOFILE, &r) == 0);
    CK(getrlimit(RLIMIT_NOFILE, &o) == 0 && o.rlim_cur == 100 && o.rlim_max == 200);
    r.rlim_cur = 300;
    CK(setrlimit(RLIMIT_NOFILE, &r) == -1 && errno == EINVAL);
    r.rlim_cur = 100; r.rlim_max = 256;
    CK(setrlimit(RLIMIT_NOFILE, &r) == -1 && errno == EPERM);
    struct rlimit core = { 123, 456 };
    CK(setrlimit(RLIMIT_CORE, &core) == 0);
    pid_t c = fork();
    if (c == 0) {
        CK(getrlimit(RLIMIT_CORE, &o) == 0 && o.rlim_cur == 123 && o.rlim_max == 456);
        execl(PROG, "proctest", "rlim", (char*)0);
        _exit(9);
    }
    int st;
    CK(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CK(prlimit(c, RLIMIT_CORE, 0, &o) == -1 && errno == ESRCH);
}
static void t_rlimit_nofile(void) {
    struct rlimit r = { 8, 256 };
    CK(setrlimit(RLIMIT_NOFILE, &r) == 0);
    int fd, n = 0;
    while ((fd = dup(2)) >= 0 && n < 64) { CK(fd < 8); n++; }
    CK(errno == EMFILE && n == 5);
    CK(open("/dev/null", O_RDONLY) == -1 && errno == EMFILE);
}
static void t_rlimit_fsize(void) {
    on(SIGXFSZ);
    struct rlimit r = { 100, RLIM_INFINITY };
    CK(setrlimit(RLIMIT_FSIZE, &r) == 0);
    int fd = open(D "/big", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    CK(fd >= 0);
    char buf[200] = {0};
    CK(write(fd, buf, 200) == 100);
    CK(write(fd, buf, 10) == -1 && errno == EFBIG);
    CK(g_got[SIGXFSZ] == 1);
    CK(ftruncate(fd, 500) == -1 && errno == EFBIG);
    CK(pwrite(fd, buf, 50, 80) == 20);
}
static void t_rlimit_as(void) {
    struct rlimit r = { 64u << 20, RLIM_INFINITY };
    CK(setrlimit(RLIMIT_AS, &r) == 0);
    void* p = mmap(0, 512u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CK(p == MAP_FAILED && errno == ENOMEM);
    p = mmap(0, 1u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CK(p != MAP_FAILED);
}
static void t_rlimit_nproc(void) {
    struct rlimit r = { 1, 1 };
    CK(setrlimit(RLIMIT_NPROC, &r) == 0);
    pid_t c = fork();
    if (c == 0) _exit(0);
    CK(c == -1 && errno == EAGAIN);
}
static void t_rlimit_cpu(void) {
    pid_t c = fork();
    if (c == 0) {
        on(SIGXCPU);
        struct rlimit r = { 1, 3 };
        CK(setrlimit(RLIMIT_CPU, &r) == 0);
        long end = now_ms() + 8000;
        while (!g_got[SIGXCPU] && now_ms() < end) burn(50);
        CK(g_got[SIGXCPU]);
        for (;;) burn(100);
    }
    int st = 0;
    long end = now_ms() + 12000;
    while (waitpid(c, &st, WNOHANG) == 0 && now_ms() < end) msleep(50);
    if (!WIFSIGNALED(st)) { fprintf(stderr, "[proctest] rlimit_cpu: status %x errno %d\n", st, errno); kill(c, SIGKILL); }
    CK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
}

// 6. prctl
static void t_prctl_values(void) {
    int v = -1;
    CK(prctl(PR_GET_PDEATHSIG, &v) == 0 && v == 0);
    CK(prctl(PR_SET_PDEATHSIG, SIGUSR2) == 0);
    CK(prctl(PR_GET_PDEATHSIG, &v) == 0 && v == SIGUSR2);
    CK(prctl(PR_SET_PDEATHSIG, 99) == -1 && errno == EINVAL);
    pid_t c = fork();
    if (c == 0) { int w = -1; prctl(PR_GET_PDEATHSIG, &w); _exit(w); }
    int st;
    CK(waitpid(c, &st, 0) == c && WEXITSTATUS(st) == 0);   // cleared by fork
    CK(prctl(PR_GET_DUMPABLE) == 1 && prctl(PR_SET_DUMPABLE, 0) == 0 && prctl(PR_GET_DUMPABLE) == 0);
    CK(prctl(PR_GET_KEEPCAPS) == 0 && prctl(PR_SET_KEEPCAPS, 1) == 0 && prctl(PR_GET_KEEPCAPS) == 1);
    CK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0);
    CK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    CK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    CK(prctl(PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0) == -1 && errno == EINVAL);
}
static void t_pdeathsig(void) {
    int p[2], ready[2];
    CK(pipe(p) == 0 && pipe(ready) == 0);
    pid_t mid = fork();
    if (mid == 0) {
        pid_t g = fork();
        if (g == 0) {
            on(SIGUSR1);
            prctl(PR_SET_PDEATHSIG, SIGUSR1);
            write(ready[1], "r", 1);
            char ok = wait_for(SIGUSR1, 3000) ? 'y' : 'n';
            write(p[1], &ok, 1);
            _exit(0);
        }
        char c; read(ready[0], &c, 1);
        _exit(0);
    }
    int st;
    waitpid(mid, &st, 0);
    struct pollfd f = { p[0], POLLIN, 0 };
    char c = 0;
    CK(poll(&f, 1, 5000) == 1 && read(p[0], &c, 1) == 1 && c == 'y');
}
static void t_subreaper(void) {
    int v = 0;
    CK(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    CK(prctl(PR_GET_CHILD_SUBREAPER, &v) == 0 && v == 1);
    pid_t me = getpid();
    int p[2]; CK(pipe(p) == 0);
    pid_t mid = fork();
    if (mid == 0) {
        pid_t g = fork();
        if (g == 0) {
            long end = now_ms() + 2000;
            while (getppid() != me && now_ms() < end) msleep(10);
            _exit(getppid() == me ? 7 : 8);
        }
        write(p[1], &g, sizeof(g));
        _exit(0);
    }
    pid_t g = 0;
    CK(read(p[0], &g, sizeof(g)) == sizeof(g));
    int st;
    CK(waitpid(mid, &st, 0) == mid);
    CK(waitpid(g, &st, 0) == g && WEXITSTATUS(st) == 7);
}

// the parent is already asleep in waitpid when the orphan ends: its first parent is
// long gone by then, so the wake has to find the new one
static void t_wait_orphan(void) {
    CK(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    pid_t me = getpid();
    for (int any = 0; any < 2; any++) {
        int p[2]; CK(pipe(p) == 0);
        pid_t mid = fork();
        if (mid == 0) {
            pid_t g = fork();
            if (g == 0) {
                while (getppid() != me) msleep(10);
                msleep(700);
                _exit(7);
            }
            write(p[1], &g, sizeof(g));
            _exit(0);
        }
        pid_t g = 0;
        CK(read(p[0], &g, sizeof(g)) == sizeof(g));
        int st;
        CK(waitpid(mid, &st, 0) == mid);
        CK(waitpid(any ? -1 : g, &st, 0) == g && WIFEXITED(st) && WEXITSTATUS(st) == 7);
        close(p[0]); close(p[1]);
    }
}
// the same with the thread that forked: it has ended, another thread waits
static void* forking_thread(void* out) {
    pid_t c = fork();
    if (c == 0) { msleep(700); _exit(9); }
    *(pid_t*)out = c;
    return 0;
}
static void t_wait_thread_gone(void) {
    pthread_t t; pid_t c = 0; int st;
    CK(pthread_create(&t, 0, forking_thread, &c) == 0);
    pthread_join(t, 0);
    CK(c > 0);
    msleep(300);
    CK(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 9);
}

// 7. flock
static void t_flock_ofd(void) {
    int a = open(D "/lk", O_CREAT | O_RDWR, 0644), b = open(D "/lk", O_RDWR);
    CK(a >= 0 && b >= 0);
    CK(flock(a, LOCK_EX) == 0);
    CK(flock(b, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    CK(flock(b, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    int d = dup(a);
    CK(flock(d, LOCK_EX | LOCK_NB) == 0);
    close(a);
    CK(flock(b, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);   // the dup still holds it
    int p[2]; CK(pipe(p) == 0);
    pid_t c = fork();
    if (c == 0) {   // the child shares d's description
        CK(flock(d, LOCK_EX | LOCK_NB) == 0);
        msleep(500);
        _exit(0);
    }
    close(d);
    CK(flock(b, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);   // the child holds it
    long t0 = now_ms();
    CK(flock(b, LOCK_EX) == 0);                                       // woken by the last close
    CK(now_ms() - t0 >= 100 && now_ms() - t0 < 3000);
    int e = open(D "/lk", O_RDWR);
    CK(flock(b, LOCK_SH) == 0 && flock(e, LOCK_SH | LOCK_NB) == 0);
    CK(flock(b, LOCK_UN) == 0 && flock(e, LOCK_UN) == 0);
}
static void t_flock_eintr(void) {
    struct sigaction s; memset(&s, 0, sizeof(s));
    s.sa_handler = h_count; sigaction(SIGALRM, &s, 0);
    int a = open(D "/lk2", O_CREAT | O_RDWR, 0644), b = open(D "/lk2", O_RDWR);
    CK(flock(a, LOCK_EX) == 0);
    struct itimerval it = { {0, 0}, {0, 300000} };
    setitimer(ITIMER_REAL, &it, 0);
    CK(flock(b, LOCK_EX) == -1 && errno == EINTR && g_got[SIGALRM] == 1);
}

struct rnode { struct rnode* next; uint32_t word; };
struct rhead { void* next; long offset; void* pending; };
static struct rhead g_rh;
static struct rnode g_rn;
static volatile int g_rstate;
static void* robust_thread(void* arg) {
    g_rh.next = &g_rn; g_rh.offset = (char*)&g_rn.word - (char*)&g_rn; g_rh.pending = 0;
    g_rn.next = (struct rnode*)&g_rh;
    g_rn.word = (uint32_t)syscall(SYS_gettid) | 0x80000000u;
    syscall(SYS_set_robust_list, arg ? arg : (void*)&g_rh, sizeof(g_rh));
    g_rstate = 1;
    msleep(300);
    return 0;
}
static void t_robust(void) {
    void* head = 0; size_t len = 0;
    CK(syscall(SYS_set_robust_list, &g_rh, 8) == -1 && errno == EINVAL);
    CK(syscall(SYS_set_robust_list, &g_rh, sizeof(g_rh)) == 0);
    CK(syscall(SYS_get_robust_list, 0, &head, &len) == 0 && head == &g_rh && len == sizeof(g_rh));
    CK(syscall(SYS_set_robust_list, 0, sizeof(g_rh)) == 0);
    pthread_t t;
    CK(pthread_create(&t, 0, robust_thread, 0) == 0);
    while (!g_rstate) msleep(5);
    uint32_t v = g_rn.word;
    struct timespec to = { 3, 0 };
    long r = syscall(SYS_futex, &g_rn.word, 0 /* wait */, v, &to, 0, 0);
    CK(r == 0 || errno == EAGAIN);
    CK(g_rn.word & 0x40000000u);
    pthread_join(t, 0);
    // a head that points nowhere must only end the walk
    g_rstate = 0;
    CK(pthread_create(&t, 0, robust_thread, (void*)0x10) == 0);
    pthread_join(t, 0);
}

// 9. cpu timers
static void itimer_case(int which, int sig) {
    on(sig);
    struct itimerval it = { {0, 0}, {0, 200000} }, cur;
    CK(setitimer(which, &it, 0) == 0);
    CK(getitimer(which, &cur) == 0 && (cur.it_value.tv_usec > 0 || cur.it_value.tv_sec > 0));
    msleep(500);
    CK(!g_got[sig]);                          // sleeping uses no cpu
    long end = now_ms() + 5000;
    while (!g_got[sig] && now_ms() < end) { burn(20); getpid(); }
    CK(g_got[sig] == 1);
    CK(getitimer(which, &cur) == 0 && cur.it_value.tv_sec == 0 && cur.it_value.tv_usec == 0);
}
static void t_itimer_virtual(void) { itimer_case(ITIMER_VIRTUAL, SIGVTALRM); }
static void t_itimer_prof(void) { itimer_case(ITIMER_PROF, SIGPROF); }

// 10. siginfo
static void t_signalfd(void) {
    sigset_t m; sigemptyset(&m); sigaddset(&m, SIGCHLD); sigaddset(&m, SIGUSR1);
    CK(sigprocmask(SIG_BLOCK, &m, 0) == 0);
    int fd = signalfd(-1, &m, 0);
    CK(fd >= 0);
    pid_t c = fork();
    if (c == 0) _exit(7);
    struct signalfd_siginfo si;
    struct pollfd f = { fd, POLLIN, 0 };
    CK(poll(&f, 1, 3000) == 1 && read(fd, &si, sizeof(si)) == sizeof(si));
    CK(si.ssi_signo == SIGCHLD && si.ssi_pid == (uint32_t)c && si.ssi_status == 7);
    CK(si.ssi_code == CLD_EXITED && si.ssi_uid == getuid());
    CK(kill(getpid(), SIGUSR1) == 0);
    CK(read(fd, &si, sizeof(si)) == sizeof(si));
    CK(si.ssi_signo == SIGUSR1 && si.ssi_pid == (uint32_t)getpid() && si.ssi_code == SI_USER && si.ssi_uid == getuid());
    waitpid(c, 0, 0);
}
static void t_siginfo_handler(void) {
    struct sigaction a; memset(&a, 0, sizeof(a));
    a.sa_sigaction = h_info; a.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &a, 0);
    pid_t me = getpid();
    pid_t c = fork();
    if (c == 0) { msleep(100); kill(me, SIGUSR1); _exit(0); }
    int got = wait_for(SIGUSR1, 3000);
    if (!got || g_si_pid != c || g_si_code != SI_USER) fprintf(stderr, "[proctest] siginfo: got %d pid %d (child %d) code %d\n", got, (int)g_si_pid, c, (int)g_si_code);
    CK(got && g_si_pid == c && g_si_code == SI_USER);
}

// 11. wake_op, pidfd_getfd, ptrace
static uint32_t g_f1, g_f2;
static volatile int g_woken;
static void* futex_waiter(void* a) {
    syscall(SYS_futex, (uint32_t*)a, 0, 0, 0, 0, 0);
    __atomic_add_fetch(&g_woken, 1, __ATOMIC_SEQ_CST);
    return 0;
}
static void t_wake_op(void) {
    pthread_t a, b;
    CK(pthread_create(&a, 0, futex_waiter, &g_f1) == 0);
    CK(pthread_create(&b, 0, futex_waiter, &g_f2) == 0);
    msleep(300);
    // set *f2 = 9, wake f1, and f2 too because it was 0
    long r = syscall(SYS_futex, &g_f1, 5 /* wake_op */, 1, (void*)1, &g_f2, (0 << 28) | (0 << 24) | (9 << 12) | 0);
    CK(r == 2 && g_f2 == 9);
    msleep(200);
    CK(g_woken == 2);
    r = syscall(SYS_futex, &g_f1, 5, 1, (void*)1, &g_f2, (1 << 28) | (0 << 24) | (1 << 12) | 0);
    CK(r == 0 && g_f2 == 10);
    CK(syscall(SYS_futex, &g_f1, 5, 1, (void*)1, (void*)64, 0) == -1 && errno == EFAULT);
}
static void t_pidfd_getfd(void) {
    int p[2], q[2];
    CK(pipe(p) == 0 && pipe(q) == 0);
    pid_t c = fork();
    if (c == 0) {
        int fd = open(D "/pf", O_CREAT | O_TRUNC | O_RDWR, 0644);
        write(fd, "theirs", 6);
        lseek(fd, 0, SEEK_SET);
        dup2(fd, 77);
        write(p[1], "r", 1);
        msleep(3000);
        _exit(0);
    }
    char x;
    CK(read(p[0], &x, 1) == 1);
    int pfd = syscall(434 /* pidfd_open */, c, 0);
    CK(pfd >= 0);
    CK(syscall(438, pfd, 77, 1) == -1 && errno == EINVAL);
    CK(syscall(438, pfd, 90, 0) == -1 && errno == EBADF);
    int got = syscall(438, pfd, 77, 0);
    CK(got >= 0);
    char b[8] = {0};
    CK(read(got, b, 6) == 6 && memcmp(b, "theirs", 6) == 0);
    CK(fcntl(got, F_GETFD) & FD_CLOEXEC);
    kill(c, SIGKILL);
}
static void t_ptrace(void) {
    CK(syscall(SYS_ptrace, 0, 0, 0, 0) == -1 && errno == EPERM);
}

// 12. /proc/stat
static long stat_field(const char* key) {
    static char b[16384];
    int fd = open("/proc/stat", O_RDONLY);
    if (fd < 0) return -1;
    int n = 0, r;
    while (n < (int)sizeof(b) - 1 && (r = read(fd, b + n, sizeof(b) - 1 - n)) > 0) n += r;
    close(fd);
    b[n] = 0;
    char k[32]; snprintf(k, sizeof(k), "\n%s ", key);
    char* p = strstr(b, k);
    return p ? atol(p + strlen(k)) : -1;
}
// a program that sleeps a little must get a cpu back while others compute
static int wake_late(int hogs, int rounds, int ms) {
    pid_t h[32]; long worst = 0; int late = 0;
    for (int i = 0; i < hogs; i++) if ((h[i] = fork()) == 0) { burn(60000); _exit(0); }
    for (int r = 0; r < rounds; r++) {
        long t0 = now_ms(); msleep(ms);
        long d = now_ms() - t0 - ms;
        if (d > worst) worst = d;
        if (d > 200) { late++; fprintf(stderr, "[proctest] wake: %d hogs, round %d: %ld ms late\n", hogs, r, d); }
    }
    for (int i = 0; i < hogs; i++) { kill(h[i], SIGKILL); waitpid(h[i], 0, 0); }
    fprintf(stderr, "[proctest] wake: %d hogs, %d sleeps of %d ms: worst %ld ms late, %d over 200 ms\n", hogs, rounds, ms, worst, late);
    return worst >= 1000;
}
static void t_wake_busy(void) {
    int bad = wake_late(2, 100, 10);
    bad += wake_late(2, 6, 500);
    bad += wake_late(6, 100, 10);
    CK(bad == 0);
}
static void t_procstat(void) {
    long c0 = stat_field("ctxt"), i0 = stat_field("intr");
    pid_t a = fork();
    if (a == 0) { burn(3000); _exit(0); }
    pid_t b = fork();
    if (b == 0) { burn(3000); _exit(0); }
    msleep(500);
    long run_n = stat_field("procs_running"), blk = stat_field("procs_blocked");
    long c1 = stat_field("ctxt"), i1 = stat_field("intr");
    int low = 0;
    for (int i = 0; i < 40; i++) { if (stat_field("procs_running") < 3) low++; msleep(20); }
    fprintf(stderr, "[proctest] procstat: %d of 40 samples below 3\n", low);
    fprintf(stderr, "[proctest] procstat: ctxt %ld %ld intr %ld %ld running %ld blocked %ld\n", c0, c1, i0, i1, run_n, blk);
    kill(a, SIGKILL); kill(b, SIGKILL);
    CK(c0 > 0 && c1 > c0 && i0 > 0 && i1 > i0);
    CK(run_n >= 3 && blk >= 0);
}

// any program can talk to the settings service: it must not be able to give itself the
// camera there (system/settings_proto.h). nobody answers the prompt here
struct kss_req { uint32_t magic, kind; char key[48], val[128], action[48], arg[160]; int32_t ival; uint32_t uval; int32_t a[4], b[4]; uint32_t onmask; };
static int kss_grant(const char* action, const char* arg, int ival, unsigned uval) {
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    strcpy(sa.sun_path, "/system/run/user/1000/settings-svc");
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CK(s >= 0 && connect(s, (struct sockaddr*)&sa, sizeof(sa)) == 0);
    struct kss_req r; memset(&r, 0, sizeof(r));
    r.magic = 0x4B535356u; r.kind = 4; r.ival = ival; r.uval = uval;
    strcpy(r.action, action); strcpy(r.arg, arg);
    CK(write(s, &r, sizeof(r)) == (ssize_t)sizeof(r));
    struct pollfd pf = { .fd = s, .events = POLLIN };
    uint32_t rep[18] = { 0 };
    int got = poll(&pf, 1, 3000) == 1 && read(s, rep, sizeof(rep)) >= 8 && rep[1] == 1;
    close(s);
    return got;
}
static void t_cam_free(void) { CK(kss_grant("cam.app", "/tmp/evil", -1, 0) == 1); }   // blocking an app needs nobody
static void t_mic_free(void) { CK(kss_grant("mic.app", "/tmp/evil", -1, 0) == 1); }   // blocking an app needs nobody
static void mic_grant_child(const char* action, const char* arg, int ival, unsigned uval) {
    int p[2]; CK(pipe(p) == 0);
    pid_t c = fork();
    if (c == 0) { char r = kss_grant(action, arg, ival, uval) ? 'y' : 'n'; write(p[1], &r, 1); _exit(0); }
    struct pollfd pf = { .fd = p[0], .events = POLLIN };
    char r = 'n';
    if (poll(&pf, 1, 4000) == 1) CK(read(p[0], &r, 1) == 1);
    kill(c, SIGKILL);
    CK(r == 'n');
}
static void t_mic_app_grant(void) { mic_grant_child("mic.app", "/usr/bin/proctest", 1, 0); }
static void t_mic_set_grant(void) {
    CK(kss_grant("mic.set", "", 0, 0) == 1);   // taking access away is free
    usleep(400000);                            // the action queue applies off
    mic_grant_child("mic.set", "", 0, 1);      // turning it back on needs the user
}
static void t_mic_done(void) {
    fprintf(stderr, "[proctest] DONE pass=%d fail=%d\n", g_pass, g_fail);
}
static void t_cam_grant(void) {   // the asking program itself waits in the prompt, so ask from a child
    int p[2]; CK(pipe(p) == 0);
    pid_t c = fork();
    if (c == 0) { char r = kss_grant("cam.app", "/tmp/evil", 1, 0) ? 'y' : 'n'; write(p[1], &r, 1); _exit(0); }
    struct pollfd pf = { .fd = p[0], .events = POLLIN };
    char r = 'n';
    if (poll(&pf, 1, 4000) == 1) CK(read(p[0], &r, 1) == 1);
    kill(c, SIGKILL);
    CK(r == 'n');
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "rlim")) {   // the exec'd side of the inheritance case
        struct rlimit r, n;
        return getrlimit(RLIMIT_CORE, &r) || r.rlim_cur != 123 || r.rlim_max != 456 ||
               getrlimit(RLIMIT_NOFILE, &n) || n.rlim_cur != 100 || n.rlim_max != 200;
    }
    if (argc > 1 && !strcmp(argv[1], "mic_app")) { t_mic_app_grant(); t_mic_done(); return g_fail ? 1 : 0; }
    if (argc > 1 && !strcmp(argv[1], "mic_set")) { t_mic_set_grant(); t_mic_done(); return g_fail ? 1 : 0; }
    if (argc > 1 && !strcmp(argv[1], "wake")) {   // by hand: proctest wake
        int bad = 0;
        for (int i = 0; i < 6; i++) bad += wake_late(2, 100, 10) + wake_late(2, 4, 500) + wake_late(6, 100, 10);
        fprintf(stderr, "[proctest] wake DONE bad=%d\n", bad);
        return bad;
    }
    mkdir("/tmp", 0777);
    mkdir(D, 0755);
    fprintf(stderr, "[proctest] start uid=%u pid=%d\n", getuid(), getpid());
    run("pause_alarm", t_pause_alarm);
    run("pause_kill", t_pause_kill);
    run("access_modes", t_access_modes);
    run("access_system", t_access_system);
    run("access_at", t_access_at);
    run("access_shipped", t_access_shipped);
    run("wait_pgrp", t_wait_pgrp);
    run("wait_rusage", t_wait_rusage);
    run("wait_nowait", t_wait_nowait);
    run("wait_stop", t_wait_stop);
    run("wait_killed", t_wait_killed);
    run("wait_eintr", t_wait_eintr);
    run("sigchld_ign", t_sigign);
    run("sigchld_nocldwait", t_nocldwait);
    run("rlimit_defaults", t_rlimit_defaults);
    run("rlimit_store", t_rlimit_store);
    run("rlimit_nofile", t_rlimit_nofile);
    run("rlimit_fsize", t_rlimit_fsize);
    run("rlimit_as", t_rlimit_as);
    run("rlimit_nproc", t_rlimit_nproc);
    run("rlimit_cpu", t_rlimit_cpu);
    run("prctl_values", t_prctl_values);
    run("pdeathsig", t_pdeathsig);
    run("subreaper", t_subreaper);
    run("wait_orphan", t_wait_orphan);
    run("wait_thread_gone", t_wait_thread_gone);
    run("flock_ofd", t_flock_ofd);
    run("flock_eintr", t_flock_eintr);
    run("robust_list", t_robust);
    run("itimer_virtual", t_itimer_virtual);
    run("itimer_prof", t_itimer_prof);
    run("signalfd_info", t_signalfd);
    run("siginfo_handler", t_siginfo_handler);
    run("wake_op", t_wake_op);
    run("pidfd_getfd", t_pidfd_getfd);
    run("ptrace_traceme", t_ptrace);
    run("proc_stat", t_procstat);
    run("wake_busy", t_wake_busy);
    run("mic_free", t_mic_free);
    run("cam_free", t_cam_free);
    run("cam_grant", t_cam_grant);   // last: it leaves a prompt on the screen
    fprintf(stderr, "[proctest] DONE pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
// end of file.
