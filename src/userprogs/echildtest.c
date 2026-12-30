#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sched.h>
#include <signal.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#ifndef CLONE_VM
#define CLONE_VM 0x00000100
#endif
#ifndef CLONE_VFORK
#define CLONE_VFORK 0x00004000
#endif

#define WORKER_PROCS 4          // 0,1 = mode loop; 2 = thread-forks/leader-reaps; 3 = reverse
#define MODES        12
#define MAXOUT       8          // outstanding children per worker iteration

extern char** environ;

// shared control/statistics block (memfd, MAP_SHARED)
struct Stats {
    volatile uint64_t stop;
    volatile uint64_t spawn;
    volatile uint64_t reaped;
    volatile uint64_t echild;
    volatile uint64_t mismatch;
    volatile uint64_t dup;
    volatile uint64_t lost;
    volatile uint64_t other;
    volatile uint64_t iters;
    volatile uint64_t hung;
    volatile uint64_t spawnfail;
    volatile uint64_t execfail;     // the child could not load the exec target (ENOMEM under load)
    volatile uint64_t echld_alive;   // ECHILD, then the pid was reapable 2 ms later
    volatile uint64_t echld_gone;    // ECHILD, and the pid stayed gone (record freed)
    volatile uint64_t modefail[MODES];
    volatile uint64_t logged;
};
static struct Stats* S;
static struct Stats g_static;
static uint32_t g_mask = 0xFFFFFFFFu;   // argv[2] hex mask of modes to run, all if no shared mapping

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}

static void logs(const char* s) { if (s && *s) (void)!write(2, s, strlen(s)); }
static void logu(uint64_t v) {
    char t[24]; int k = 0;
    if (v == 0) t[k++] = '0';
    while (v) { t[k++] = (char)('0' + (int)(v % 10)); v /= 10; }
    char b[24]; int n = 0;
    while (k) b[n++] = t[--k];
    (void)!write(2, b, (size_t)n);
}
static uint64_t atou(const char* s) {
    uint64_t v = 0;
    while (s && *s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0');
    return v;
}

static inline void st_add(volatile uint64_t* p, uint64_t v) { __atomic_add_fetch(p, v, __ATOMIC_RELAXED); }

// first few failures of a mode get a detail line, then we stay quiet.
static void note(const char* what, unsigned mode, pid_t pid, int code, int err) {
    st_add(&S->modefail[mode < MODES ? mode : 0], 1);
    uint64_t n = __atomic_fetch_add(&S->logged, 1, __ATOMIC_RELAXED);
    if (n >= 12) return;
    logs("[echild] FAIL "); logs(what);
    logs(" mode="); logu(mode);
    logs(" pid="); logu((uint64_t)(pid < 0 ? -pid : pid));
    logs(" code="); logu((uint64_t)code);
    logs(" errno="); logu((uint64_t)(err < 0 ? -err : err));
    logs("\n");
}

// exec target: the same binary
static char g_self[128];
static char g_a0[16] = "echildtest";
static char g_a1[16] = "true";
static char g_a1s[16] = "sleep";
static char g_a2[16];
static char g_a3[16];
static char* g_av_true[4];
static char* g_av_sleep[5];

static char* putu(char* p, unsigned v) {
    char t[12]; int n = 0;
    if (!v) t[n++] = '0';
    while (v) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n) *p++ = t[--n];
    *p++ = 0;
    return p;
}
static void set_true_argv(int code) {
    putu(g_a2, (unsigned)code);
    g_av_true[0] = g_a0; g_av_true[1] = g_a1; g_av_true[2] = g_a2; g_av_true[3] = 0;
}
static void set_sleep_argv(int ms, int code) {
    putu(g_a2, (unsigned)ms);
    putu(g_a3, (unsigned)code);
    g_av_sleep[0] = g_a0; g_av_sleep[1] = g_a1s; g_av_sleep[2] = g_a2; g_av_sleep[3] = g_a3; g_av_sleep[4] = 0;
}

// bounded wait helpers
// polling form: a lost wake must not hang the whole run (a hang is a distinct
// failure and is counted). the blocking form is used for a child that sleeps
// first, so its wake is a real handshake.
static int poll_reap(pid_t pid, uint32_t flags, int* status, uint64_t timeout_ms) {
    uint64_t t0 = now_ms();
    for (;;) {
        pid_t r = wait4(pid, status, (int)flags | WNOHANG, 0);
        if (r == pid) return 1;
        if (r == 0) {
            if (now_ms() - t0 > timeout_ms) return -1;   // still outstanding
            usleep(200);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        return -2;   // -ECHILD / other
    }
}

// verify a wait4-style status against the expected child exit code.
static int check_status(int st, int code) {
    if (!WIFEXITED(st)) return 0;
    return WEXITSTATUS(st) == (code & 0x7F);
}

// wait4(pid), bounded, with full accounting. returns 1 ok, 0 failed.
static int wait_one(pid_t pid, int code, unsigned mode, int execmode) {
    int st = 0;
    st_add(&S->spawn, 1);
    int r = poll_reap(pid, 0, &st, 5000);
    if (r == 1) {
        st_add(&S->reaped, 1);
        if (execmode && WIFEXITED(st) && WEXITSTATUS(st) == 126) {
            st_add(&S->execfail, 1); return 1;   // exec itself failed (no handshake to check)
        }
        if (!check_status(st, code)) { st_add(&S->mismatch, 1); note("status", mode, pid, code, st); return 0; }
        return 1;
    }
    if (r == -2) {
        if (errno == ECHILD) {
            st_add(&S->echild, 1); st_add(&S->lost, 1);
            // WHO ate the pid? if it is reapable a moment later, the first scan
            // skipped a live same-address-space child (the vfork window); if it
            // stays gone, the child's record was freed as a THREAD at exit.
            usleep(2000);
            int st2 = 0;
            pid_t again = wait4(pid, &st2, WNOHANG, 0);
            if (again == pid) { st_add(&S->echld_alive, 1); st_add(&S->reaped, 1); }
            else st_add(&S->echld_gone, 1);
            note("ECHILD", mode, pid, code, errno);
        }
        else { st_add(&S->other, 1); note("wait", mode, pid, code, errno); }
        return 0;
    }
    st_add(&S->hung, 1); st_add(&S->lost, 1); note("hung", mode, pid, code, 0);
    return 0;
}

// blocking wait4 for a child that sleeps first: the exit must wake the wait.
static int wait_one_block(pid_t pid, int code, unsigned mode, int execmode) {
    int st = 0;
    st_add(&S->spawn, 1);
    for (;;) {
        pid_t r = wait4(pid, &st, 0, 0);
        if (r == pid) {
            st_add(&S->reaped, 1);
            if (execmode && WIFEXITED(st) && WEXITSTATUS(st) == 126) {
                st_add(&S->execfail, 1); return 1;
            }
            if (!check_status(st, code)) { st_add(&S->mismatch, 1); note("status-b", mode, pid, code, st); return 0; }
            return 1;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == ECHILD) { st_add(&S->echild, 1); st_add(&S->lost, 1); note("ECHILD-b", mode, pid, code, errno); }
        else { st_add(&S->other, 1); note("wait-b", mode, pid, code, errno); }
        return 0;
    }
}

// raw CLONE_VM|CLONE_VFORK
static uint8_t g_cstk[64 * 1024] __attribute__((aligned(16)));

// musl's clone() runs the child at a real function entry on the given stack
// (a raw SYS_clone would resume inside the syscall() caller with the parent's
// return address gone). CLONE_VM|CLONE_VFORK is exactly musl's vfork.
static int clone_child_exit(void* arg) {
    _exit((int)(uintptr_t)arg);
    return 0;
}
static int clone_child_exec(void* arg) {
    (void)arg;
    execve(g_self, g_av_true, environ);
    _exit(126);
    return 0;
}
static pid_t clone_vfork_exit(int code) {
    return (pid_t)clone(clone_child_exit, g_cstk + sizeof(g_cstk),
                        CLONE_VM | CLONE_VFORK | SIGCHLD, (void*)(uintptr_t)code);
}
static pid_t clone_vfork_exec(int code) {
    set_true_argv(code);
    return (pid_t)clone(clone_child_exec, g_cstk + sizeof(g_cstk),
                        CLONE_VM | CLONE_VFORK | SIGCHLD, 0);
}

// 3 children reaped with waitpid(-1): catches a lost or a duplicated reap.
static void batch_trip(unsigned mode, uint64_t iter) {
    pid_t pid[3];
    int code[3];
    int n = 0;
    for (int i = 0; i < 3; i++) {
        int c = 1 + (int)((iter + (uint64_t)i) % 90);
        pid_t p = fork();
        if (p == 0) _exit(c);
        if (p < 0) { st_add(&S->spawnfail, 1); break; }
        pid[n] = p; code[n] = c; n++;
        st_add(&S->spawn, 1);
    }
    int reaped = 0;
    for (int i = 0; i < n; i++) {
        int st = 0;
        pid_t r;
        for (;;) {
            r = wait4(-1, &st, WNOHANG, 0);
            if (r > 0 || (r < 0 && errno != EINTR)) break;
            if (r == 0) usleep(200);
        }
        if (r < 0) {
            if (errno == ECHILD) { st_add(&S->echild, 1); note("ECHILD-batch", mode, 0, n - reaped, errno); }
            else { st_add(&S->other, 1); note("wait-batch", mode, 0, n - reaped, errno); }
            break;
        }
        int k = -1;
        for (int j = 0; j < n; j++) if (pid[j] == r) { k = j; break; }
        if (k < 0) { st_add(&S->dup, 1); note("dup-pid", mode, r, 0, 0); continue; }
        if (!check_status(st, code[k])) { st_add(&S->mismatch, 1); note("status-batch", mode, r, code[k], st); }
        st_add(&S->reaped, 1);
        pid[k] = -1;
        reaped++;
    }
    if (reaped < n) st_add(&S->lost, (uint64_t)(n - reaped));
}

// waitid(P_PID) and waitid(P_ALL): the firefox child watcher's call.
static void waitid_trip(unsigned mode, uint64_t iter, int all) {
    int code = 1 + (int)(iter % 90);
    pid_t pid = fork();
    if (pid == 0) _exit(code);
    if (pid < 0) { st_add(&S->spawnfail, 1); return; }
    st_add(&S->spawn, 1);
    siginfo_t si;
    memset(&si, 0, sizeof si);
    id_t id = all ? P_ALL : (id_t)pid;
    int r = waitid(all ? P_ALL : P_PID, id, &si, WEXITED | WNOHANG);
    uint64_t t0 = now_ms();
    while (r == 0 && si.si_pid == 0 && now_ms() - t0 < 5000) {
        usleep(200);
        memset(&si, 0, sizeof si);
        r = waitid(all ? P_ALL : P_PID, id, &si, WEXITED | WNOHANG);
    }
    if (r != 0) {
        if (errno == ECHILD) { st_add(&S->echild, 1); st_add(&S->lost, 1); note("ECHILD-waitid", mode, pid, code, errno); }
        else { st_add(&S->other, 1); note("waitid", mode, pid, code, errno); }
        return;
    }
    if (si.si_pid == 0) { st_add(&S->hung, 1); st_add(&S->lost, 1); note("hung-waitid", mode, pid, code, 0); return; }
    st_add(&S->reaped, 1);
    if (si.si_code != CLD_EXITED || si.si_status != (code & 0x7F)) {
        st_add(&S->mismatch, 1); note("status-waitid", mode, si.si_pid, code, si.si_status);
    }
}

static void mode_loop(void) {
    uint64_t iter = 0;
    while (!__atomic_load_n(&S->stop, __ATOMIC_RELAXED)) {
        unsigned m = (unsigned)(iter % MODES);
        int code = 1 + (int)(iter % 90);
        iter++;
        if (!(g_mask & (1u << m))) { usleep(1000); continue; }
        switch (m) {
        case 0: {   // fork, child exits at once
            pid_t p = fork();
            if (p == 0) _exit(code);
            if (p > 0) wait_one(p, code, m, 0); else st_add(&S->spawnfail, 1);
            break;
        }
        case 1: {   // fork, child exits just after the fork returns
            pid_t p = fork();
            if (p == 0) { usleep(300); _exit(code); }
            if (p > 0) wait_one(p, code, m, 0); else st_add(&S->spawnfail, 1);
            break;
        }
        case 2: {   // fork, child execs an image that exits at once
            set_true_argv(code);
            pid_t p = fork();
            if (p == 0) { execve(g_self, g_av_true, environ); _exit(126); }
            if (p > 0) wait_one(p, code, m, 1); else st_add(&S->spawnfail, 1);
            break;
        }
        case 3: {   // fork, child sleeps (blocking wait: the exit must wake it)
            pid_t p = fork();
            if (p == 0) { usleep(20000); _exit(code); }
            if (p > 0) wait_one_block(p, code, m, 0); else st_add(&S->spawnfail, 1);
            break;
        }
        case 4: {   // vfork, child exits before exec (_exit wakes the parent)
            pid_t p = vfork();
            if (p == 0) _exit(code);
            if (p > 0) wait_one(p, code, m, 0); else st_add(&S->spawnfail, 1);
            break;
        }
        case 5: {   // vfork, child execs at once (the gcc/posix_spawn shape)
            set_true_argv(code);
            pid_t p = vfork();
            if (p == 0) { execve(g_self, g_av_true, environ); _exit(126); }
            if (p > 0) wait_one(p, code, m, 1); else st_add(&S->spawnfail, 1);
            break;
        }
        case 6: {   // vfork, child execs a sleeper (the child outlives the scan)
            set_sleep_argv(20, code);
            pid_t p = vfork();
            if (p == 0) { execve(g_self, g_av_sleep, environ); _exit(126); }
            if (p > 0) wait_one(p, code, m, 1); else st_add(&S->spawnfail, 1);
            break;
        }
        case 7: {   // raw clone(CLONE_VM|CLONE_VFORK), child exits
            pid_t p = clone_vfork_exit(code);
            if (p > 0) wait_one(p, code, m, 0); else st_add(&S->spawnfail, 1);
            break;
        }
        case 8: {   // raw clone(CLONE_VM|CLONE_VFORK), child execs
            pid_t p = clone_vfork_exec(code);
            if (p > 0) wait_one(p, code, m, 1); else st_add(&S->spawnfail, 1);
            break;
        }
        case 9:     // three children, waitpid(-1)
            batch_trip(m, iter);
            break;
        case 10:    // waitid(P_PID, WEXITED)
            waitid_trip(m, iter, 0);
            break;
        default:    // waitid(P_ALL, WEXITED)
            waitid_trip(m, iter, 1);
            break;
        }
        st_add(&S->iters, 1);
        usleep(3000);   // coexist with churn/uatest on a 256-slot table
    }
}

// cross-thread child ownership
// linux waits for the children of EVERY thread in the caller's thread group
// (unless __WNOTHREAD): a child forked by a non-leader thread is the leader's
// to reap, and vice versa. kurono's clone path stamps ppid with the forking
// thread's pid, so this is where a leader/thread ppid mismatch would show.
static pthread_mutex_t g_xmx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_xcv = PTHREAD_COND_INITIALIZER;
static volatile pid_t  g_xpid;
static volatile int    g_xcode;
static volatile int    g_xready;

static void* fork_helper(void* arg) {
    (void)arg;
    uint64_t iter = 0;
    while (!__atomic_load_n(&S->stop, __ATOMIC_RELAXED)) {
        int code = 1 + (int)(iter++ % 90);
        pid_t p = fork();
        if (p == 0) { usleep(200); _exit(code); }
        pthread_mutex_lock(&g_xmx);
        if (p < 0) { st_add(&S->spawnfail, 1); }
        else { st_add(&S->spawn, 1); g_xpid = p; g_xcode = code; g_xready = 1; }
        pthread_cond_broadcast(&g_xcv);
        pthread_mutex_unlock(&g_xmx);
        if (p < 0) usleep(1000);
        // the main thread reaps it; wait for the slot to clear before the next
        while (g_xready && !__atomic_load_n(&S->stop, __ATOMIC_RELAXED)) usleep(200);
    }
    // wake the leader out of its cond_wait so it can see stop and exit
    pthread_mutex_lock(&g_xmx); pthread_cond_broadcast(&g_xcv); pthread_mutex_unlock(&g_xmx);
    return 0;
}

struct XHand { pid_t pid; int code; };
static void* reaper_helper(void* arg);

static void cross_loop(int thread_forks, int thread_reaps) {
    pthread_t th;
    g_xpid = 0; g_xready = 0;
    if (thread_forks) {
        pthread_create(&th, 0, fork_helper, 0);
        uint64_t iter = 0;
        while (!__atomic_load_n(&S->stop, __ATOMIC_RELAXED)) {
            pthread_mutex_lock(&g_xmx);
            while (!g_xready && !__atomic_load_n(&S->stop, __ATOMIC_RELAXED))
                pthread_cond_wait(&g_xcv, &g_xmx);
            pid_t p = g_xpid; int code = g_xcode;
            int ready = g_xready;
            pthread_mutex_unlock(&g_xmx);
            if (!ready) break;
            // the LEADER waits for a child its sibling thread forked
            wait_one(p, code, 10 + (unsigned)(iter++ % 2), 0);
            pthread_mutex_lock(&g_xmx); g_xready = 0; g_xpid = 0;
            pthread_cond_broadcast(&g_xcv); pthread_mutex_unlock(&g_xmx);
            st_add(&S->iters, 1);
            usleep(3000);
        }
        pthread_mutex_lock(&g_xmx); g_xready = 0;
        pthread_cond_broadcast(&g_xcv); pthread_mutex_unlock(&g_xmx);
        pthread_join(th, 0);
    } else {
        // the LEADER forks, a helper THREAD reaps it with wait4(-1)
        (void)thread_reaps;
        uint64_t iter = 0;
        while (!__atomic_load_n(&S->stop, __ATOMIC_RELAXED)) {
            int code = 1 + (int)(iter++ % 90);
            pid_t p = fork();
            if (p == 0) { usleep(200); _exit(code); }
            if (p < 0) { st_add(&S->spawnfail, 1); usleep(1000); continue; }
            st_add(&S->spawn, 1);
            st_add(&S->iters, 1);
            // the LEADER forked it; a sibling thread reaps it with wait4(-1)
            // (linux does not restrict a child to the thread that forked it).
            struct XHand h = { p, code };
            pthread_t rt;
            if (pthread_create(&rt, 0, reaper_helper, &h) == 0) {
                pthread_join(rt, 0);
            } else {
                wait_one(p, code, 11, 0);
            }
            usleep(3000);
        }
    }
}

static void* reaper_helper(void* arg) {
    struct XHand* h = (struct XHand*)arg;
    // a non-leader thread waits for the leader's child with wait4(-1)
    int st = 0;
    for (;;) {
        pid_t r = wait4(-1, &st, WNOHANG, 0);
        if (r > 0) {
            st_add(&S->reaped, 1);
            if (r != h->pid) { st_add(&S->dup, 1); note("xthread-pid", 11, r, h->code, 0); }
            else if (!check_status(st, h->code)) { st_add(&S->mismatch, 1); note("xthread-status", 11, r, h->code, st); }
            return 0;
        }
        if (r < 0 && errno != EINTR) {
            if (errno == ECHILD) { st_add(&S->echild, 1); st_add(&S->lost, 1); note("ECHILD-xthread", 11, h->pid, h->code, errno); }
            else { st_add(&S->other, 1); note("xthread-wait", 11, h->pid, h->code, errno); }
            return 0;
        }
        usleep(200);
    }
}

// startup
static void pick_self(const char* argv0) {
    const char* cand[] = { "/system/bin/echildtest", "/usr/bin/echildtest", argv0, 0 };
    for (int i = 0; cand[i]; i++) {
        if (!cand[i] || !cand[i][0]) continue;
        if (access(cand[i], X_OK) == 0) {
            strncpy(g_self, cand[i], sizeof(g_self) - 1);
            g_self[sizeof(g_self) - 1] = 0;
            return;
        }
    }
    strncpy(g_self, cand[0], sizeof(g_self) - 1);
}

int main(int argc, char** argv) {
    // exec targets
    if (argc > 2 && strcmp(argv[1], "true") == 0)
        return (int)(atou(argv[2]) & 0x7F);
    if (argc > 3 && strcmp(argv[1], "sleep") == 0) {
        uint64_t ms = atou(argv[2]);
        if (ms) usleep((useconds_t)(ms * 1000));
        return (int)(atou(argv[3]) & 0x7F);
    }

    uint64_t secs = argc > 1 ? atou(argv[1]) : 60;
    if (secs < 5) secs = 5;
    if (argc > 2) {
        uint32_t m = 0; const char* s = argv[2];
        while (*s) {
            int v = (*s >= '0' && *s <= '9') ? *s - '0'
                  : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10
                  : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
            if (v < 0) break;
            m = (m << 4) | (uint32_t)v; s++;
        }
        if (m) g_mask = m;
    }
    pick_self(argv[0]);

    // shared stats block: a memfd (the churn memfd trip proves it works).
    int fd = (int)syscall(SYS_memfd_create, "echild", 0u);
    void* mp = MAP_FAILED;
    if (fd >= 0) {
        if (ftruncate(fd, 4096) == 0)
            mp = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (mp == MAP_FAILED)
        mp = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mp != MAP_FAILED && mp != 0) S = (struct Stats*)mp;
    else S = &g_static;
    memset((void*)S, 0, sizeof(*S));

    logs("[echild] start secs="); logu(secs);
    logs(" self="); logs(g_self);
    logs(" procs="); logu(WORKER_PROCS); logs(" modes="); logu(MODES); logs("\n");

    pid_t workers[WORKER_PROCS];
    int nw = 0;
    for (int i = 0; i < WORKER_PROCS; i++) {
        pid_t p = fork();
        if (p == 0) {
            if (i == 2) cross_loop(1, 0);
            else if (i == 3) cross_loop(0, 1);
            else mode_loop();
            _exit(0);
        }
        if (p > 0) workers[nw++] = p;
    }

    // the parent only reports and shuts down; it reaps the workers (its own
    // children) at the end.
    uint64_t deadline = now_ms() + secs * 1000ull;
    uint64_t next_print = now_ms() + 3000;
    uint64_t last_spawn = 0;
    int stalled = 0;
    while (now_ms() < deadline) {
        usleep(200000);
        if (now_ms() >= next_print) {
            next_print = now_ms() + 3000;
            uint64_t sp = __atomic_load_n(&S->spawn, __ATOMIC_RELAXED);
            uint64_t fails = __atomic_load_n(&S->echild, __ATOMIC_RELAXED) +
                             __atomic_load_n(&S->mismatch, __ATOMIC_RELAXED) +
                             __atomic_load_n(&S->dup, __ATOMIC_RELAXED) +
                             __atomic_load_n(&S->lost, __ATOMIC_RELAXED) +
                             __atomic_load_n(&S->other, __ATOMIC_RELAXED) +
                             __atomic_load_n(&S->hung, __ATOMIC_RELAXED);
            logs("[echild] round="); logu(__atomic_load_n(&S->iters, __ATOMIC_RELAXED));
            logs(" spawn="); logu(sp);
            logs(" reaped="); logu(__atomic_load_n(&S->reaped, __ATOMIC_RELAXED));
            logs(" fails="); logu(fails);
            logs(" echld="); logu(__atomic_load_n(&S->echild, __ATOMIC_RELAXED));
            logs(" mismatch="); logu(__atomic_load_n(&S->mismatch, __ATOMIC_RELAXED));
            logs(" dup="); logu(__atomic_load_n(&S->dup, __ATOMIC_RELAXED));
            logs(" lost="); logu(__atomic_load_n(&S->lost, __ATOMIC_RELAXED));
            logs("\n");
            if (sp == last_spawn) { if (stalled++ >= 8) break; } else { stalled = 0; last_spawn = sp; }
        }
    }
    __atomic_store_n(&S->stop, 1, __ATOMIC_RELAXED);

    // collect the workers with a grace bound: a worker stuck in a wait is a
    // failure, not a reason to hang the boot.
    int joined = 0, stuck = 0;
    uint64_t t0 = now_ms();
    while (joined + stuck < nw && now_ms() - t0 < 8000) {
        for (int i = 0; i < nw; i++) {
            if (workers[i] <= 0) continue;
            int st = 0;
            pid_t r = wait4(workers[i], &st, WNOHANG, 0);
            if (r == workers[i]) { workers[i] = -1; joined++; }
            else if (r < 0 && errno != EINTR) { workers[i] = -1; joined++; }
        }
        if (joined + stuck < nw) usleep(50000);
    }
    for (int i = 0; i < nw; i++) if (workers[i] > 0) stuck++;
    // a stuck worker is stuck *inside a wait*: count it, do not wait forever
    (void)stuck;

    uint64_t echld = __atomic_load_n(&S->echild, __ATOMIC_RELAXED);
    uint64_t mism  = __atomic_load_n(&S->mismatch, __ATOMIC_RELAXED);
    uint64_t dup   = __atomic_load_n(&S->dup, __ATOMIC_RELAXED);
    uint64_t lost  = __atomic_load_n(&S->lost, __ATOMIC_RELAXED);
    uint64_t other = __atomic_load_n(&S->other, __ATOMIC_RELAXED);
    uint64_t hung  = __atomic_load_n(&S->hung, __ATOMIC_RELAXED);
    uint64_t sp    = __atomic_load_n(&S->spawn, __ATOMIC_RELAXED);
    uint64_t rp    = __atomic_load_n(&S->reaped, __ATOMIC_RELAXED);
    uint64_t sf    = __atomic_load_n(&S->spawnfail, __ATOMIC_RELAXED);

    logs("[echild] done spawn="); logu(sp);
    logs(" reaped="); logu(rp);
    logs(" echld="); logu(echld);
    logs(" mismatch="); logu(mism);
    logs(" dup="); logu(dup);
    logs(" lost="); logu(lost);
    logs(" other="); logu(other);
    logs(" hung="); logu(hung);
    logs(" spawnfail="); logu(sf);
    logs(" stuck_workers="); logu((uint64_t)stuck);
    logs(" execfail="); logu(__atomic_load_n(&S->execfail, __ATOMIC_RELAXED));
    logs(" echld_alive="); logu(__atomic_load_n(&S->echld_alive, __ATOMIC_RELAXED));
    logs(" echld_gone="); logu(__atomic_load_n(&S->echld_gone, __ATOMIC_RELAXED));
    logs("\n");
    {
        int any = 0;
        for (int m = 0; m < MODES; m++) {
            uint64_t f = __atomic_load_n(&S->modefail[m], __ATOMIC_RELAXED);
            if (!f) continue;
            if (!any) { logs("[echild] modefails:"); any = 1; }
            logs(" m"); logu((uint64_t)m); logs("="); logu(f);
        }
        if (any) logs("\n");
    }

    uint64_t exf = __atomic_load_n(&S->execfail, __ATOMIC_RELAXED);
    // execfail/spawnfail are resource pressure (the child never reached the
    // handshake), not wait4/exit faults: report them, but only fail when they
    // dominate. echld/mismatch/dup/lost/hung are the handshake verdict.
    int fail = (echld || mism || dup || lost || other || hung || stuck) != 0;
    if (sp < 50) fail = 1;                 // nothing ran: not a pass
    if (sp && exf > sp / 20) fail = 1;     // >5% exec failures
    if (sp && sf > sp / 2) fail = 1;       // most forks failing
    if (fail) {
        logs("ECHILDTEST: FAIL echld="); logu(echld);
        logs(" mismatch="); logu(mism);
        logs(" dup="); logu(dup);
        logs(" lost="); logu(lost);
        logs(" other="); logu(other);
        logs(" hung="); logu(hung);
        logs(" stuck="); logu((uint64_t)stuck);
        logs(" spawn="); logu(sp);
        logs("\n");
        return 1;
    }
    logs("ECHILDTEST: PASS\n");
    return 0;
}
