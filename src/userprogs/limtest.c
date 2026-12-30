// limtest - open-file and path limits (kurono.limtest=1)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_statx
#define SYS_statx 332
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

static int g_pass, g_fail;
static void ok(int cond, const char* name) {
    if (cond) g_pass++;
    else { g_fail++; fprintf(stderr, "[limtest] FAIL %s errno=%d\n", name, errno); }
}
static void expect_errno(long r, int e, const char* name) {
    ok(r == -1 && errno == e, name);
}
static int is_open(int fd) { return fcntl(fd, F_GETFD) >= 0; }

static int pset(char* d, const char* s) {
    if (!s) s = "";
    int i = 0; while (s[i]) { d[i] = s[i]; i++; }
    d[i] = 0; return i;
}
static int padd(char* d, const char* s) {
    int n = (int)strlen(d);
    while (*s) d[n++] = *s++;
    d[n] = 0; return n;
}
static void comp_name(char* out, int len, char tag, int idx) {
    for (int i = 0; i < len; i++) out[i] = (char)('a' + (i + idx + (tag - 'A')) % 26);
    if (len >= 5) {
        out[len - 4] = tag;
        out[len - 3] = (char)('0' + (idx / 100) % 10);
        out[len - 2] = (char)('0' + (idx / 10) % 10);
        out[len - 1] = (char)('0' + idx % 10);
    } else if (len >= 1) out[len - 1] = (char)('A' + (idx % 26));
    out[len] = 0;
}
static void fill_name(char* out, int len, char ch, char last) {
    for (int i = 0; i < len; i++) out[i] = ch;
    if (len > 0) out[len - 1] = last;
    out[len] = 0;
}

// shared fd table and long-path churn.
#define LIM_STRESS_SLOT_A 500
#define LIM_STRESS_SLOT_B 501
#define LIM_STRESS_DIR_A  502
#define LIM_STRESS_DIR_B  503

static char g_ls_path[3][4200];
static char g_ls_dir[3][4200];
static char g_ls_leaf[3][256];
static int g_ls_dfd[3] = { -1, -1, -1 };
static int g_ls_slot[2] = { LIM_STRESS_SLOT_A, LIM_STRESS_SLOT_B };
static ino_t g_ls_ino[3];
static off_t g_ls_size[3];
static char g_ls_char[3] = { 'A', 'B', 'C' };
static volatile int g_ls_stop;
static volatile int g_ls_fail;
static unsigned long g_ls_ops[4];
static int g_ls_ids[4] = { 0, 1, 2, 3 };
static int g_ls_setup_ok;

static void ls_fail(const char* what, int who, int err) {
    int n = __atomic_add_fetch(&g_ls_fail, 1, __ATOMIC_RELAXED);
    if (n <= 8) fprintf(stderr, "[limtest] stress FAIL %s who=%d errno=%d\n", what, who, err);
}

static void build_stress_file(int idx, int target_len) {
    char base[128], comp[256];
    snprintf(base, sizeof(base), "/home/user/ls%d%c", (int)getpid(), (char)('A' + idx));
    mkdir(base, 0755);
    pset(g_ls_path[idx], base);
    int rem = target_len - (int)strlen(base) - 1;
    int ci = 0;
    while (rem > 255) {
        comp_name(comp, 200, 'S', ci);
        padd(g_ls_path[idx], "/"); padd(g_ls_path[idx], comp);
        if (mkdir(g_ls_path[idx], 0755) != 0 && errno != EEXIST) ls_fail("mkdir long dir", idx, errno);
        rem -= 201; ci++;
    }
    pset(g_ls_dir[idx], g_ls_path[idx]);
    g_ls_dfd[idx] = open(g_ls_dir[idx], O_RDONLY | O_DIRECTORY);
    if (g_ls_dfd[idx] < 0) ls_fail("open dirfd", idx, errno);
    fill_name(g_ls_leaf[idx], rem, (char)('a' + idx), (char)('Y' - idx));
    padd(g_ls_path[idx], "/"); padd(g_ls_path[idx], g_ls_leaf[idx]);
    int fd = open(g_ls_path[idx], O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) { ls_fail("create long file", idx, errno); return; }
    char data[32];
    int sz = idx ? 24 : 16;
    memset(data, g_ls_char[idx], sizeof(data));
    if (write(fd, data, (size_t)sz) != sz) ls_fail("write long file", idx, errno);
    close(fd);
    struct stat st;
    if (stat(g_ls_path[idx], &st) != 0) { ls_fail("stat long file", idx, errno); return; }
    g_ls_ino[idx] = st.st_ino;
    g_ls_size[idx] = st.st_size;
    if ((int)strlen(g_ls_path[idx]) != target_len) ls_fail("stress path length", idx, (int)strlen(g_ls_path[idx]));
}

static void* stress_writer(void* vp) {
    int idx = *(int*)vp;
    while (!__atomic_load_n(&g_ls_stop, __ATOMIC_RELAXED)) {
        int fd = open(g_ls_path[idx], O_RDONLY);
        if (fd < 0) { ls_fail("open churn", idx, errno); continue; }
        int slot = g_ls_slot[idx];
        if (fd != slot) {
            if (dup2(fd, slot) < 0) { ls_fail("dup2 churn", idx, errno); close(fd); continue; }
            close(fd);
        }
        __atomic_add_fetch(&g_ls_ops[idx], 1, __ATOMIC_RELAXED);
        if (close(slot) != 0) ls_fail("close churn", idx, errno);
    }
    return NULL;
}

static void* stress_reader(void* vp) {
    int who = *(int*)vp;
    int idx = who - 2;
    int slot = g_ls_slot[idx];
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", slot);
    while (!__atomic_load_n(&g_ls_stop, __ATOMIC_RELAXED)) {
        struct stat st;
        errno = 0;
        if (fstat(slot, &st) == 0) {
            if (st.st_ino != g_ls_ino[idx] || st.st_size != g_ls_size[idx]) ls_fail("fstat identity", who, 0);
            else __atomic_add_fetch(&g_ls_ops[who], 1, __ATOMIC_RELAXED);
        } else if (errno != EBADF) ls_fail("fstat errno", who, errno);

        char lb[4200];
        errno = 0;
        ssize_t n = readlink(proc, lb, sizeof(lb) - 1);
        if (n >= 0) {
            lb[n] = 0;
            if ((size_t)n != strlen(g_ls_path[idx]) || memcmp(lb, g_ls_path[idx], (size_t)n) != 0)
                ls_fail("readlink path", who, (int)n);
            else __atomic_add_fetch(&g_ls_ops[who], 1, __ATOMIC_RELAXED);
        } else if (errno != EBADF && errno != ENOENT) ls_fail("readlink errno", who, errno);

        errno = 0;
        int f = openat(g_ls_dfd[idx], g_ls_leaf[idx], O_RDONLY);
        if (f >= 0) {
            char c = 0;
            if (read(f, &c, 1) == 1 && c == g_ls_char[idx])
                __atomic_add_fetch(&g_ls_ops[who], 1, __ATOMIC_RELAXED);
            else ls_fail("openat data", who, errno);
            close(f);
        } else ls_fail("openat", who, errno);
    }
    return NULL;
}

static void test_shared_fd_stress(void) {
    __atomic_store_n(&g_ls_stop, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ls_fail, 0, __ATOMIC_RELAXED);
    build_stress_file(0, 200);
    build_stress_file(1, 3000);
    build_stress_file(2, 300);
    g_ls_setup_ok = (g_ls_dfd[0] >= 0 && g_ls_dfd[1] >= 0 && g_ls_dfd[2] >= 0 &&
                     g_ls_size[0] > 0 && g_ls_size[1] > 0 &&
                     __atomic_load_n(&g_ls_fail, __ATOMIC_RELAXED) == 0);
    ok(g_ls_setup_ok, "stress files 200 and 3000 byte paths");
    if (!g_ls_setup_ok) return;
    for (int i = 0; i < 4; i++) g_ls_ops[i] = 0;
    pthread_t th[4];
    int made[4];
    for (int i = 0; i < 4; i++) {
        made[i] = pthread_create(&th[i], NULL, i < 2 ? stress_writer : stress_reader, &g_ls_ids[i]) == 0;
        ok(made[i], "stress pthread_create");
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec >= 20) break;
        usleep(10000);
    }
    __atomic_store_n(&g_ls_stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 4; i++) if (made[i]) pthread_join(th[i], NULL);
    fprintf(stderr, "[limtest] shared-fd 20s ops w200=%lu w3000=%lu r200=%lu r3000=%lu fail=%d\n",
            g_ls_ops[0], g_ls_ops[1], g_ls_ops[2], g_ls_ops[3], __atomic_load_n(&g_ls_fail, __ATOMIC_RELAXED));
    ok(__atomic_load_n(&g_ls_fail, __ATOMIC_RELAXED) == 0, "shared fd table stress no wrong path");
    ok(g_ls_ops[0] > 0 && g_ls_ops[1] > 0 && g_ls_ops[2] > 0 && g_ls_ops[3] > 0, "shared fd stress made progress");
}

static int read_fdpath(unsigned* live, unsigned* pending, unsigned long long* allocs) {
    int fd = open("/proc/fdpath", O_RDONLY);
    if (fd < 0) return 0;
    char b[256]; memset(b, 0, sizeof(b));
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    return sscanf(b, "live=%u pending=%u allocs=%llu", live, pending, allocs) == 3;
}

static int read_memfree_kb(void) {
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) return -1;
    char b[1024]; memset(b, 0, sizeof(b));
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    const char* p = strstr(b, "MemFree:");
    if (!p) return -1;
    p += 8;
    while (*p == ' ' || *p == '\t') p++;
    return (int)strtoul(p, NULL, 10);
}

static void test_fdpath_churn(const char* path) {
    sleep(6);   // let the stress test's delayed-free backlog drain before the baseline
    unsigned l0 = 0, p0 = 0;
    unsigned long long a0 = 0;
    int r0 = read_fdpath(&l0, &p0, &a0);
    int mem0 = read_memfree_kb();
    int bad = 0;
    for (int i = 0; i < 200000; i++) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            if (bad < 4) fprintf(stderr, "[limtest] 200k open fail i=%d errno=%d\n", i, errno);
            bad++;
            continue;
        }
        if (close(fd) != 0) bad++;
    }
    ok(bad == 0, "200k open close long path");
    sleep(5);
    unsigned l1 = 0, p1 = 0;
    unsigned long long a1 = 0;
    int r1 = read_fdpath(&l1, &p1, &a1);
    int mem1 = read_memfree_kb();
    fprintf(stderr, "[limtest] fdpath 200k start live=%u pending=%u allocs=%llu memfree_kb=%d\n",
            l0, p0, a0, mem0);
    fprintf(stderr, "[limtest] fdpath 200k end   live=%u pending=%u allocs=%llu memfree_kb=%d\n",
            l1, p1, a1, mem1);
    ok(r0 && r1, "fdpath stats readable");
    ok(l1 == l0, "fdpath live back to start");
    ok(p1 == p0, "fdpath pending back to start");
    ok(mem0 > 0 && mem1 > 0 && mem1 + 1024 >= mem0, "fdpath churn memfree back to start");
}

static int child_fd_check(int argc, char** argv) {
    if (argc < 8) return 2;
    int fd900 = atoi(argv[2]), fd901 = atoi(argv[3]), fd902 = atoi(argv[4]), fd905 = atoi(argv[5]);
    unsigned long long ino = strtoull(argv[6], NULL, 10);
    const char* path = argv[7];
    struct stat st;
    if (fstat(fd900, &st) != 0 || (unsigned long long)st.st_ino != ino) return 3;
    if (fstat(fd905, &st) != 0 || (unsigned long long)st.st_ino != ino) return 4;
    errno = 0;
    if (fstat(fd901, &st) != -1 || errno != EBADF) return 5;
    errno = 0;
    if (fstat(fd902, &st) != -1 || errno != EBADF) return 6;
    char pp[64], lb[4200];
    snprintf(pp, sizeof(pp), "/proc/self/fd/%d", fd900);
    ssize_t n = readlink(pp, lb, sizeof(lb) - 1);
    if (n <= 0 || (size_t)n != strlen(path) || memcmp(lb, path, (size_t)n) != 0) return 7;
    snprintf(pp, sizeof(pp), "/proc/self/fd/%d", fd905);
    n = readlink(pp, lb, sizeof(lb) - 1);
    if (n <= 0 || (size_t)n != strlen(path) || memcmp(lb, path, (size_t)n) != 0) return 8;
    int f = open(path, O_RDONLY);
    if (f < 0) return 9;
    if (dup2(f, 906) < 0) { close(f); return 10; }
    if (f != 906) close(f);
    snprintf(pp, sizeof(pp), "/proc/self/fd/906");
    n = readlink(pp, lb, sizeof(lb) - 1);
    if (n <= 0 || (size_t)n != strlen(path) || memcmp(lb, path, (size_t)n) != 0) return 11;
    if (syscall(SYS_close_range, 905, 905, 0) != 0) return 12;
    errno = 0;
    if (fstat(fd905, &st) != -1 || errno != EBADF) return 13;
    if (fstat(fd900, &st) != 0) return 14;
    if (syscall(SYS_close_range, 906, 906, 0) != 0) return 15;
    errno = 0;
    if (fstat(906, &st) != -1 || errno != EBADF) return 16;
    return 0;
}

static void test_fork_exec_close_range(const char* path, unsigned long long ino) {
    int rounds = 8;
    for (int r = 0; r < rounds; r++) {
        int f1 = open(path, O_RDONLY);
        int f2 = open(path, O_RDONLY);
        int f3 = open(path, O_RDONLY);
        if (f1 < 0 || f2 < 0 || f3 < 0) {
            ls_fail("fork stress open", r, errno);
            if (f1 >= 0) close(f1);
            if (f2 >= 0) close(f2);
            if (f3 >= 0) close(f3);
            continue;
        }
        if (dup2(f1, 900) != 900 || dup2(f2, 901) != 901 || dup2(f3, 902) != 902) {
            ls_fail("fork stress dup2", r, errno);
        }
        close(f1); close(f2); close(f3);
        pid_t p = fork();
        if (p == 0) {
            if (syscall(SYS_close_range, 901, 902, 0) != 0) _exit(20);
            if (dup2(900, 905) != 905) _exit(21);
            char ib[32];
            snprintf(ib, sizeof(ib), "%llu", ino);
            char* av[] = { (char*)"limtest", (char*)"fdcheck", (char*)"900", (char*)"901",
                           (char*)"902", (char*)"905", ib, (char*)path, NULL };
            execve("/proc/self/exe", av, environ);
            _exit(22);
        }
        int st = 0;
        waitpid(p, &st, 0);
        int good = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (!good) fprintf(stderr, "[limtest] fdcheck round=%d status=%d exit=%d\n", r, st,
                           WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        ok(good, "fork exec close_range dup2 long path");
        close(900); close(901); close(902); close(905); close(906);
    }
}

// part A: fd table
static int child_cloexec(int argc, char** argv) {
    if (argc < 4) return 2;
    int plain = atoi(argv[2]), clo = atoi(argv[3]);
    int good = is_open(plain) && !is_open(clo) && is_open(1023);
    return good ? 0 : 1;
}
static int child_execcheck(int argc, char** argv) {
    if (argc < 3) return 2;
    char b[4096];
    ssize_t n = readlink("/proc/self/exe", b, sizeof(b) - 1);
    if (n < 0) return 3;
    b[n] = 0;
    return strcmp(b, argv[2]) == 0 ? 0 : 4;
}

static void part_a(void) {
    struct rlimit rl;
    ok(getrlimit(RLIMIT_NOFILE, &rl) == 0, "getrlimit nofile");
    ok(rl.rlim_cur == 1024 && rl.rlim_max == 1024, "nofile default 1024");
    fprintf(stderr, "[limtest] nofile cur=%llu max=%llu\n",
            (unsigned long long)rl.rlim_cur, (unsigned long long)rl.rlim_max);

    char fpath[128];
    snprintf(fpath, sizeof(fpath), "/tmp/limfd_%d", (int)getpid());
    int base = open(fpath, O_CREAT | O_RDWR | O_TRUNC, 0644);
    ok(base >= 0, "open base file");
    int last_file = base;
    for (int i = 1; i < 400; i++) {
        int fd = open(fpath, O_RDWR);
        if (fd < 0) { ok(0, "open 400 files"); break; }
        last_file = fd;
    }
    ok(last_file >= 400, "last file fd above 399");
    ok(lseek(last_file, 0, SEEK_SET) == 0 && write(last_file, "LAST", 4) == 4, "write last file fd");
    ok(lseek(last_file, 0, SEEK_SET) == 0, "seek last file fd");
    char buf[64]; memset(buf, 0, sizeof(buf));
    ok(read(last_file, buf, 4) == 4 && memcmp(buf, "LAST", 4) == 0, "read last file fd");

    int pairs[300][2];
    int npairs = 0, last_sock = -1, peer = -1;
    for (int i = 0; i < 300; i++) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[i]) != 0) { ok(0, "socketpair 300"); break; }
        npairs++;
        last_sock = pairs[i][1]; peer = pairs[i][0];
    }
    ok(last_sock >= 1000, "last socket fd above 999");
    ok(write(peer, "p", 1) == 1, "queue socket byte");
    struct pollfd pfd = { last_sock, POLLIN, 0 };
    ok(poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN), "poll last fd");
    ok(read(last_sock, buf, 1) == 1 && buf[0] == 'p', "read last socket");
    int ep = epoll_create1(0);
    ok(ep >= 0, "epoll_create1 high fd");
    struct epoll_event ev; memset(&ev, 0, sizeof(ev)); ev.events = EPOLLIN;
    ok(epoll_ctl(ep, EPOLL_CTL_ADD, last_sock, &ev) == 0, "epoll_ctl add last fd");
    ok(write(peer, "e", 1) == 1, "queue epoll byte");
    int er = epoll_wait(ep, &ev, 1, 1000);
    ok(er == 1 && (ev.events & EPOLLIN), "epoll_wait last fd");
    ok(read(last_sock, buf, 1) == 1 && buf[0] == 'e', "read epoll byte");
    close(ep);

    int sv[2];
    ok(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair scm");
    ok(is_open(900), "fd 900 open");
    int fd900_peer = -1;
    for (int i = 0; i < npairs; i++) {
        if (pairs[i][0] == 900) { fd900_peer = pairs[i][1]; break; }
        if (pairs[i][1] == 900) { fd900_peer = pairs[i][0]; break; }
    }
    ok(fd900_peer >= 0, "fd 900 is a socket");
    char cbuf[CMSG_SPACE(sizeof(int))]; memset(cbuf, 0, sizeof(cbuf));
    char d = 'Z'; struct iovec iov = { &d, 1 };
    struct msghdr mh; memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    struct cmsghdr* cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &(int){900}, sizeof(int));
    ok(sendmsg(sv[0], &mh, 0) == 1, "sendmsg fd 900");
    char dc = 0; char rcbuf[CMSG_SPACE(sizeof(int))]; memset(rcbuf, 0, sizeof(rcbuf));
    struct iovec riov = { &dc, 1 }; struct msghdr rmh; memset(&rmh, 0, sizeof(rmh));
    rmh.msg_iov = &riov; rmh.msg_iovlen = 1; rmh.msg_control = rcbuf; rmh.msg_controllen = sizeof(rcbuf);
    ok(recvmsg(sv[1], &rmh, 0) == 1, "recvmsg fd 900");
    int gotfd = -1;
    struct cmsghdr* rcm = CMSG_FIRSTHDR(&rmh);
    if (rcm && rcm->cmsg_level == SOL_SOCKET && rcm->cmsg_type == SCM_RIGHTS)
        memcpy(&gotfd, CMSG_DATA(rcm), sizeof(int));
    ok(gotfd >= 0 && is_open(gotfd), "received fd valid");
    if (gotfd >= 0 && fd900_peer >= 0) {
        ok(write(fd900_peer, "Q", 1) == 1, "write peer of fd 900");
        struct pollfd gp = { gotfd, POLLIN, 0 };
        ok(poll(&gp, 1, 1000) == 1 && (gp.revents & POLLIN), "poll received fd");
        memset(buf, 0, sizeof(buf));
        ok(read(gotfd, buf, 1) == 1 && buf[0] == 'Q', "read passed fd 900");
        if (gotfd >= 0) close(gotfd);
    }
    close(sv[0]); close(sv[1]);

    ok(dup2(last_file, 1023) == 1023, "dup2 to fd 1023");
    ok(is_open(1023), "fd 1023 open");
    pid_t c = fork();
    if (c == 0) {
        int good = is_open(1023) && is_open(900) && is_open(last_sock);
        char z[4];
        if (lseek(1023, 0, SEEK_SET) != 0 || read(1023, z, 4) != 4 || memcmp(z, "LAST", 4) != 0) good = 0;
        _exit(good ? 0 : 1);
    }
    int st = 0; waitpid(c, &st, 0);
    ok(WIFEXITED(st) && WEXITSTATUS(st) == 0, "fork inherits high fds");

    int plain = dup2(last_file, 1020);
    int clo = dup2(last_file, 1021);
    if (plain == 1020) fcntl(1020, F_SETFD, 0);
    if (clo == 1021) fcntl(1021, F_SETFD, FD_CLOEXEC);
    ok(plain == 1020 && clo == 1021, "set plain/cloexec high fds");
    c = fork();
    if (c == 0) {
        char* av[] = { (char*)"limtest", (char*)"cloexecchild", (char*)"1020", (char*)"1021", NULL };
        execve("/proc/self/exe", av, environ);
        _exit(99);
    }
    waitpid(c, &st, 0);
    {
        int goodst = WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (!goodst) fprintf(stderr, "[limtest] exec child status=%d (exit=%d sig=%d)\n",
                             st, WIFEXITED(st) ? WEXITSTATUS(st) : -1, WIFSIGNALED(st) ? WTERMSIG(st) : -1);
        ok(goodst, "exec keeps plain and closes cloexec");
    }

    for (int fd = 3; fd < 1024; fd++) {
        if (!is_open(fd)) dup2(last_file, fd);
    }
    expect_errno(open("/dev/null", O_RDONLY), EMFILE, "EMFILE at 1024");
    for (int fd = 3; fd < 1024; fd++) close(fd);
    unlink(fpath);

    struct rlimit lo;
    ok(getrlimit(RLIMIT_NOFILE, &lo) == 0, "getrlimit before lower");
    lo.rlim_cur = 64;
    ok(setrlimit(RLIMIT_NOFILE, &lo) == 0, "setrlimit soft 64");
    int opened = 0;
    for (;;) {
        int fd = open("/dev/null", O_RDONLY);
        if (fd < 0) break;
        opened++;
        if (opened > 200) break;
    }
    ok(opened == 61 && errno == EMFILE, "lowered limit gives EMFILE at 64");
    for (int fd = 3; fd < 64; fd++) close(fd);
    lo.rlim_cur = 1024;
    ok(setrlimit(RLIMIT_NOFILE, &lo) == 0, "setrlimit restore 1024");
    int fd = open("/dev/null", O_RDONLY);
    ok(fd >= 0 && dup2(fd, 500) == 500 && is_open(500), "open after restore");
    if (fd >= 0) close(fd);
    close(500);
    struct rlimit hi = { 1024, 4096 };
    ok(setrlimit(RLIMIT_NOFILE, &hi) == -1, "hard 4096 refused");
    ok(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur == 1024 && rl.rlim_max == 1024, "nofile back to 1024");
}

// part B: long paths
static void path_errno_all(const char* pbad, int dfd, const char* relbad) {
    struct stat st; char b[16]; struct timespec ts[2] = {{1000,0},{1000,0}};
    struct statfs sf; char sx[256];
    expect_errno(open(pbad, O_RDONLY), ENAMETOOLONG, "4096 open");
    expect_errno(stat(pbad, &st), ENAMETOOLONG, "4096 stat");
    expect_errno(lstat(pbad, &st), ENAMETOOLONG, "4096 lstat");
    expect_errno(access(pbad, F_OK), ENAMETOOLONG, "4096 access");
    expect_errno(mkdir(pbad, 0755), ENAMETOOLONG, "4096 mkdir");
    expect_errno(rmdir(pbad), ENAMETOOLONG, "4096 rmdir");
    expect_errno(unlink(pbad), ENAMETOOLONG, "4096 unlink");
    expect_errno(chmod(pbad, 0644), ENAMETOOLONG, "4096 chmod");
    expect_errno(chown(pbad, getuid(), getgid()), ENAMETOOLONG, "4096 chown");
    expect_errno(truncate(pbad, 0), ENAMETOOLONG, "4096 truncate");
    expect_errno(statfs(pbad, &sf), ENAMETOOLONG, "4096 statfs");
    expect_errno(utimensat(AT_FDCWD, pbad, ts, 0), ENAMETOOLONG, "4096 utimensat");
    expect_errno(readlink(pbad, b, sizeof(b)), ENAMETOOLONG, "4096 readlink");
    expect_errno(chdir(pbad), ENAMETOOLONG, "4096 chdir");
    expect_errno(symlink("/x", pbad), ENAMETOOLONG, "4096 symlink");
    expect_errno(link(pbad, pbad), ENAMETOOLONG, "4096 link");
    expect_errno(rename(pbad, pbad), ENAMETOOLONG, "4096 rename");
    {
        char* av[] = { (char*)"limtest", (char*)"execcheck", (char*)pbad, NULL };
        expect_errno(execve(pbad, av, environ), ENAMETOOLONG, "4096 execve");
    }
    {
        int ino = inotify_init1(IN_CLOEXEC);
        if (ino >= 0) {
            expect_errno(inotify_add_watch(ino, pbad, IN_MODIFY), ENAMETOOLONG, "4096 inotify");
            close(ino);
        } else ok(0, "inotify_init 4096");
    }
    ok(syscall(SYS_statx, AT_FDCWD, pbad, 0, 0x7ff, sx) == -1 && errno == ENAMETOOLONG, "4096 statx");
    if (dfd >= 0 && relbad) {
        expect_errno(openat(dfd, relbad, O_RDONLY), ENAMETOOLONG, "4096 openat");
        expect_errno(fstatat(dfd, relbad, &st, 0), ENAMETOOLONG, "4096 fstatat");
        expect_errno(unlinkat(dfd, relbad, 0), ENAMETOOLONG, "4096 unlinkat");
        expect_errno(mkdirat(dfd, relbad, 0755), ENAMETOOLONG, "4096 mkdirat");
    }
}

static void run_b_suite(const char* base, const char* tag, int is_ext4) {
    char root[4200], rootB[4200], deep[4200], deepB[4200];
    char p[4200], p2[4200], p3[4200], p4[4200], p5[4200], p6[4200], pbad[4200];
    char comp[256], buf[4096], cb[4200];
    snprintf(root, sizeof(root), "%s%c%d", base, tag[0], (int)getpid());
    if ((int)strlen(root) > 50) root[50] = 0;
    struct stat st;
    if (mkdir(root, 0755) != 0 && errno != EEXIST) { ok(0, "mkdir root"); return; }
    int dfd = open(root, O_RDONLY | O_DIRECTORY);
    ok(dfd >= 0, "open root dir");
    pset(deep, root);
    for (int i = 0; i < 40; i++) {
        comp_name(comp, 100, 'A', i);
        if (mkdirat(dfd, comp, 0755) != 0) { ok(0, "mkdirat deep"); break; }
        int nfd = openat(dfd, comp, O_RDONLY | O_DIRECTORY);
        if (nfd < 0) { ok(0, "openat deep dir"); break; }
        close(dfd); dfd = nfd;
        padd(deep, "/"); padd(deep, comp);
    }
    ok((int)strlen(deep) > 4000, "deep path over 4000");
    int dlen = (int)strlen(deep);
    int maxleaf = 4095 - dlen - 1;
    if (maxleaf < 4) { ok(0, "leaf room"); close(dfd); return; }

    // a single name is 255 bytes, 256 is ENAMETOOLONG
    {
        char nm[260], sp[4200];
        fill_name(nm, 255, 'n', 'z');
        pset(sp, root); padd(sp, "/"); padd(sp, nm);
        int nfd = open(sp, O_CREAT | O_RDWR | O_TRUNC, 0644);
        ok(nfd >= 0, "255-byte name open");
        if (nfd >= 0) { ok(write(nfd, "N", 1) == 1, "255-byte name write"); close(nfd); }
        ok(stat(sp, &st) == 0 && st.st_size == 1, "255-byte name stat");
        ok(unlink(sp) == 0, "255-byte name unlink");
        fill_name(nm, 256, 'n', 'z');
        pset(sp, root); padd(sp, "/"); padd(sp, nm);
        expect_errno(open(sp, O_CREAT | O_RDWR, 0644), ENAMETOOLONG, "256-byte name open");
        expect_errno(stat(sp, &st), ENAMETOOLONG, "256-byte name stat");
        expect_errno(mkdir(sp, 0755), ENAMETOOLONG, "256-byte name mkdir");
        expect_errno(unlink(sp), ENAMETOOLONG, "256-byte name unlink");
    }

    snprintf(rootB, sizeof(rootB), "%sB", root);
    if (mkdir(rootB, 0755) != 0 && errno != EEXIST) ok(0, "mkdir rootB");
    pset(deepB, rootB);
    for (int i = 0; i < 40; i++) {
        comp_name(comp, 100, 'B', i);
        padd(deepB, "/"); padd(deepB, comp);
        if (mkdir(deepB, 0755) != 0) { ok(0, "mkdir absolute deep"); break; }
    }
    ok(stat(deepB, &st) == 0 && S_ISDIR(st.st_mode), "absolute deep dir exists");

    char leaf[256], leaf2[256], leafdir[256], badleaf[300];
    fill_name(leaf, maxleaf, 'x', '1');
    fill_name(leaf2, maxleaf, 'x', '2');
    fill_name(leafdir, maxleaf, 'd', '3');
    fill_name(badleaf, maxleaf + 1, 'z', '4');
    char relbad[300]; memcpy(relbad, badleaf, maxleaf + 2);

    pset(p, deep); padd(p, "/"); padd(p, leaf); // exactly 4095
    pset(p2, deep); padd(p2, "/"); padd(p2, leaf2);
    pset(pbad, deep); padd(pbad, "/"); padd(pbad, badleaf); // 4096
    ok((int)strlen(p) == 4095 && (int)strlen(pbad) == 4096, "path 4095/4096 lengths");

    // 4095 absolute operations
    int fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);
    ok(fd >= 0, "4095 open O_CREAT");
    if (fd >= 0) {
        ok(write(fd, "LIM", 3) == 3, "4095 write");
        ok(lseek(fd, 0, SEEK_SET) == 0, "4095 seek");
        memset(buf, 0, sizeof(buf));
        ok(read(fd, buf, 3) == 3 && memcmp(buf, "LIM", 3) == 0, "4095 read");
        struct stat fst;
        ok(fstat(fd, &fst) == 0 && fst.st_size == 3, "4095 fstat");
        close(fd);
    }
    ok(stat(p, &st) == 0 && st.st_size == 3, "4095 stat");
    ok(lstat(p, &st) == 0 && S_ISREG(st.st_mode), "4095 lstat");
    ok(access(p, F_OK) == 0, "4095 access");
    struct timespec ts[2] = {{1000000, 0}, {1000000, 0}};
    ok(utimensat(AT_FDCWD, p, ts, 0) == 0, "4095 utimensat");
    ok(stat(p, &st) == 0 && st.st_mtime == 1000000, "4095 mtime set");
    ok(chmod(p, 0600) == 0 && stat(p, &st) == 0 && (st.st_mode & 0777) == 0600, "4095 chmod");
    ok(chown(p, getuid(), getgid()) == 0, "4095 chown");
    ok(truncate(p, 2) == 0 && stat(p, &st) == 0 && st.st_size == 2, "4095 truncate");
    ok(truncate(p, 3) == 0, "4095 truncate grow");
    { int wf = open(p, O_WRONLY); if (wf >= 0) { ok(pwrite(wf, "LIM", 3, 0) == 3, "4095 rewrite after truncate"); close(wf); } else ok(0, "reopen truncate"); }
    struct statfs sf;
    ok(statfs(p, &sf) == 0, "4095 statfs");
    int ino = inotify_init1(IN_CLOEXEC);
    if (ino >= 0) {
        int wd = inotify_add_watch(ino, p, IN_MODIFY);
        ok(wd >= 0, "4095 inotify_add_watch");
        close(ino);
    } else ok(0, "inotify_init long");
    char sx[256];
    ok(syscall(SYS_statx, AT_FDCWD, p, 0, 0x7ff, sx) == 0, "4095 statx");
    ok(faccessat(AT_FDCWD, p, F_OK, 0) == 0, "4095 faccessat");

    // two long names differing only in the last byte are two files
    int f2 = open(p2, O_CREAT | O_RDWR | O_TRUNC, 0644);
    ok(f2 >= 0, "4095 second name open");
    if (f2 >= 0) { ok(write(f2, "2ND", 3) == 3, "4095 second write"); close(f2); }
    ok(stat(p, &st) == 0 && st.st_size == 3, "first long name separate");
    ok(stat(p2, &st) == 0 && st.st_size == 3, "second long name separate");
    int ra = open(p, O_RDONLY), rb = open(p2, O_RDONLY);
    if (ra >= 0 && rb >= 0) {
        char a[8], b[8]; memset(a, 0, sizeof(a)); memset(b, 0, sizeof(b));
        ok(read(ra, a, 3) == 3 && read(rb, b, 3) == 3 && memcmp(a, "LIM", 3) == 0 && memcmp(b, "2ND", 3) == 0,
           "two long files content");
    } else ok(0, "open long files");
    if (ra >= 0) close(ra); if (rb >= 0) close(rb);
    unlink(p2);

    // symlink with a 4095 target and a 4095 link path, readlink exact
    pset(p3, deep); padd(p3, "/"); padd(p3, leafdir); // 4095 link path
    ok(symlink(p, p3) == 0, "4095 symlink target");
    memset(buf, 0, sizeof(buf));
    memset(buf, 0, sizeof(buf));
    ssize_t rl = readlink(p3, buf, 4095);
    ok(rl == 4095 && memcmp(buf, p, 4095) == 0, "4095 readlink target exact");
    ok(lstat(p3, &st) == 0 && S_ISLNK(st.st_mode), "4095 lstat symlink");
    if (!is_ext4) {
        int lf = open(p3, O_RDONLY);
        ok(lf >= 0, "4095 open through symlink");
        if (lf >= 0) close(lf);
    }
    ok(unlink(p3) == 0, "4095 unlink symlink");

    // hard link, rename, mkdir/rmdir and unlink at 4095
    pset(p4, deep); padd(p4, "/"); padd(p4, leafdir); // freed symlink name serves as scratch for a hardlink or a rename.
    ok(link(p, p4) == 0, "4095 link");
    ok(stat(p4, &st) == 0 && st.st_size == 3, "4095 link stat");
    pset(p5, deep); padd(p5, "/");
    char leaf3[256]; fill_name(leaf3, maxleaf, 'q', '5');
    padd(p5, leaf3);
    pset(p6, deep); padd(p6, "/");
    char leaf4[256]; fill_name(leaf4, maxleaf, 'q', '6');
    padd(p6, leaf4);
    int tf = open(p5, O_CREAT | O_RDWR | O_TRUNC, 0644);
    ok(tf >= 0, "4095 rename source create");
    if (tf >= 0) close(tf);
    ok(rename(p5, p6) == 0, "4095 rename");
    ok(stat(p5, &st) == -1 && errno == ENOENT, "4095 rename old gone");
    ok(stat(p6, &st) == 0, "4095 rename new exists");
    ok(unlink(p6) == 0, "4095 unlink file");
    ok(unlink(p4) == 0, "4095 unlink hardlink");
    pset(p3, deep); padd(p3, "/"); padd(p3, leafdir);
    ok(mkdir(p3, 0755) == 0, "4095 mkdir");
    ok(rmdir(p3) == 0, "4095 rmdir");

    // dirfd-relative calls (dirfd path itself is 4049 long)
    char rel1[256], rel2[256], rel3[256], rel4[256], reld[256];
    fill_name(rel1, maxleaf, 'r', '1');
    fill_name(rel2, maxleaf, 'r', '2');
    fill_name(rel3, maxleaf, 'r', '3');
    fill_name(rel4, maxleaf, 'r', '4');
    fill_name(reld, maxleaf, 'r', '5');
    int rfd = openat(dfd, rel1, O_CREAT | O_RDWR | O_TRUNC, 0644);
    ok(rfd >= 0, "openat long relative");
    if (rfd >= 0) {
        ok(write(rfd, "REL", 3) == 3, "openat relative write");
        close(rfd);
    }
    ok(fstatat(dfd, rel1, &st, 0) == 0 && st.st_size == 3, "fstatat long relative");
    ok(faccessat(dfd, rel1, F_OK, 0) == 0, "faccessat long relative");
    ok(fchmodat(dfd, rel1, 0644, 0) == 0, "fchmodat long relative");
    ok(fchownat(dfd, rel1, getuid(), getgid(), 0) == 0, "fchownat long relative");
    ok(utimensat(dfd, rel1, ts, 0) == 0, "utimensat long relative");
    ok(linkat(dfd, rel1, dfd, rel2, 0) == 0, "linkat long relative");
    ok(renameat(dfd, rel2, dfd, rel3) == 0, "renameat long relative");
    ok(symlinkat(p, dfd, rel4) == 0, "symlinkat long relative");
    memset(buf, 0, sizeof(buf));
    rl = readlinkat(dfd, rel4, buf, 4095);
    ok(rl == 4095 && memcmp(buf, p, 4095) == 0, "readlinkat long relative");
    ok(unlinkat(dfd, rel4, 0) == 0, "unlinkat long relative symlink");
    ok(mkdirat(dfd, reld, 0755) == 0, "mkdirat long relative");
    ok(unlinkat(dfd, reld, AT_REMOVEDIR) == 0, "unlinkat rmdir long relative");
    ok(unlinkat(dfd, rel3, 0) == 0, "unlinkat long relative file");
    ok(unlinkat(dfd, rel1, 0) == 0, "unlinkat long relative first");

    // 4096 ENAMETOOLONG across calls
    path_errno_all(pbad, dfd, relbad);

    // chdir/getcwd and /proc cwd
    ok(chdir(deep) == 0, "chdir long deep");
    ok(getcwd(cb, sizeof(cb)) != NULL && strcmp(cb, deep) == 0, "getcwd long deep");
    memset(buf, 0, sizeof(buf));
    rl = readlink("/proc/self/cwd", buf, 4095);
    ok(rl == dlen && memcmp(buf, deep, (size_t)dlen) == 0, "readlink /proc/self/cwd long");
    char pp[128]; snprintf(pp, sizeof(pp), "/proc/%d/cwd", (int)getpid());
    memset(buf, 0, sizeof(buf));
    rl = readlink(pp, buf, 4095);
    ok(rl == dlen && memcmp(buf, deep, (size_t)dlen) == 0, "readlink /proc/pid/cwd long");
    ok(chdir("/") == 0, "chdir back root");

    // /proc/self/fd long path
    int pfd = open(p, O_RDONLY);
    ok(pfd >= 0, "open long for /proc fd");
    if (pfd >= 0) {
        snprintf(pp, sizeof(pp), "/proc/self/fd/%d", pfd);
        memset(buf, 0, sizeof(buf));
        rl = readlink(pp, buf, 4095);
        ok(rl == 4095 && memcmp(buf, p, 4095) == 0, "readlink /proc/self/fd long");
        close(pfd);
    }

    // execve a long path (a symlink to limtest) and /proc/self/exe
    pset(p3, deep); padd(p3, "/"); padd(p3, leafdir);
    ok(symlink("/system/bin/limtest", p3) == 0, "symlink long exec path");
    pid_t c = fork();
    if (c == 0) {
        char* av[] = { (char*)"limtest", (char*)"execcheck", p3, NULL };
        execve(p3, av, environ);
        _exit(99);
    }
    int cst = 0; waitpid(c, &cst, 0);
    ok(WIFEXITED(cst) && WEXITSTATUS(cst) == 0, "execve 4095 path and /proc/self/exe");
    ok(unlink(p3) == 0, "unlink long exec link");

    // cleanup current files, deep dirs, roots
    unlink(p);
    unlink(p4);
    close(dfd);
    // remove 40 levels of tree A by stripping components
    for (int i = 0; i < 40; i++) {
        rmdir(deep);
        char* s = strrchr(deep, '/');
        if (!s) break;
        *s = 0;
    }
    rmdir(root);
    // tree B: rebuild path and remove levels bottom-up
    pset(deepB, rootB);
    char comps[40][128];
    for (int i = 0; i < 40; i++) comp_name(comps[i], 100, 'B', i);
    // rmdir by full path each level, then rootB
    pset(p, rootB);
    for (int i = 0; i < 40; i++) { padd(p, "/"); padd(p, comps[i]); }
    for (int i = 0; i < 40; i++) {
        rmdir(p);
        char* s = strrchr(p, '/'); if (!s) break; *s = 0;
    }
    rmdir(rootB);
    ok(1, "suite cleanup");
    fprintf(stderr, "[limtest] %s suite done pass=%d fail=%d\n", tag, g_pass, g_fail);
}

static void test_persist_at(const char* root, const char* label) {
    char path[4200], comp[256], leaf[128], target[4200], linkp[4200], buf[4200];
    pset(path, root);
    struct stat st;
    if (stat(root, &st) == 0) {
        // built on an earlier boot: verify the tree, file and long symlink came back
        pset(target, root);
        for (int i = 0; i < 28; i++) { comp_name(comp, 100, 'P', i); padd(target, "/"); padd(target, comp); }
        padd(target, "/leaf_file");
        int fd = open(target, O_RDONLY);
        int good = fd >= 0;
        if (fd >= 0) {
            memset(buf, 0, sizeof(buf));
            good = read(fd, buf, 7) == 7 && memcmp(buf, "persist", 7) == 0;
            close(fd);
        }
        pset(linkp, root);
        for (int i = 0; i < 28; i++) { comp_name(comp, 100, 'P', i); padd(linkp, "/"); padd(linkp, comp); }
        padd(linkp, "/leaf_link");
        memset(buf, 0, sizeof(buf));
        ssize_t n = readlink(linkp, buf, sizeof(buf) - 1);
        good = good && n == (ssize_t)strlen(target) && memcmp(buf, target, (size_t)n) == 0;
        ok(good, label);
    } else {
        ok(mkdir(root, 0755) == 0, "persist mkdir root");
        int dfd = open(root, O_RDONLY | O_DIRECTORY);
        pset(target, root);
        for (int i = 0; i < 28; i++) {
            comp_name(comp, 100, 'P', i);
            ok(mkdirat(dfd, comp, 0755) == 0, "persist mkdir deep");
            int nfd = openat(dfd, comp, O_RDONLY | O_DIRECTORY);
            close(dfd); dfd = nfd;
            padd(target, "/"); padd(target, comp);
        }
        pset(path, target); padd(path, "/leaf_file");
        int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        ok(fd >= 0 && write(fd, "persist", 7) == 7, "persist create long file");
        if (fd >= 0) close(fd);
        pset(linkp, target); padd(linkp, "/leaf_link");
        ok(symlink(path, linkp) == 0, "persist long symlink");
        close(dfd);
        sync();
        ok(1, label);
    }
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "cloexecchild") == 0) return child_cloexec(argc, argv);
    if (argc > 1 && strcmp(argv[1], "execcheck") == 0) return child_execcheck(argc, argv);
    if (argc > 1 && strcmp(argv[1], "fdcheck") == 0) return child_fd_check(argc, argv);
    fprintf(stderr, "[limtest] start\n");
    part_a();
    fprintf(stderr, "[limtest] part A done pass=%d fail=%d\n", g_pass, g_fail);
    test_shared_fd_stress();
    if (g_ls_setup_ok) {
        test_fdpath_churn(g_ls_path[2]);
        test_fork_exec_close_range(g_ls_path[0], (unsigned long long)g_ls_ino[0]);
    }
    run_b_suite("/home/lt", "kA", 0);
    struct stat st;
    if (stat("/e4d", &st) == 0 && S_ISDIR(st.st_mode)) {
        run_b_suite("/e4d/lt", "eA", 1);
        test_persist_at("/limp", "ext4 persist path");
    } else {
        fprintf(stderr, "[limtest] ext4 volume not mounted, ext4 suite skipped\n");
    }
    test_persist_at("/home/user/limpersist", "kfs persist path");
    fprintf(stderr, "[limtest] DONE pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
