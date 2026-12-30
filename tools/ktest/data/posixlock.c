#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_renameat2
#define SYS_renameat2 316
#endif
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

static int fails;
static void msg(const char* ok, const char* name, long got) {
    if (ok[0] == 'o') printf("PASS %s\n", name);
    else { printf("FAIL %s got=%ld\n", name, got); fails++; }
    fflush(stdout);
}

static void gate_release(int wfd) { close(wfd); }

static int race_excl(const char* dir, int round) {
    char path[512];
    snprintf(path, sizeof(path), "%s/lk-%d", dir, round);
    unlink(path);
    int p[2];
    if (pipe(p) != 0) return 1;
    const int n = 16;
    pid_t kids[16];
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            close(p[1]);
            char c;
            if (read(p[0], &c, 1) < 0) _exit(13);
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd >= 0) {
                if (write(fd, "w", 1) != 1) _exit(14);
                usleep(30000);
                close(fd);
                _exit(10);
            }
            _exit(errno == EEXIST ? 11 : 12);
        }
        kids[i] = pid;
    }
    if (fork() == 0) {
        close(p[0]);
        usleep(50000);
        gate_release(p[1]);
        _exit(0);
    }
    close(p[0]);
    close(p[1]);
    int succ = 0, bad = 0;
    for (int i = 0; i < n; i++) {
        int st = 0;
        waitpid(kids[i], &st, 0);
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : 99;
        if (code == 10) succ++;
        else if (code != 11) bad++;
    }
    int wstatus;
    wait(&wstatus);
    char b[8] = {0};
    int fd = open(path, O_RDONLY);
    int nread = fd >= 0 ? (int)read(fd, b, 4) : -1;
    if (fd >= 0) close(fd);
    unlink(path);
    if (succ != 1 || bad != 0 || nread != 1 || b[0] != 'w') {
        printf("FAIL excl round %d succ=%d bad=%d nread=%d\n", round, succ, bad, nread);
        fails++;
        return 1;
    }
    return 0;
}

static void test_excl(const char* dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/exists-once", dir);
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    msg(fd >= 0 ? "ok" : "bad", "O_EXCL creates a missing file", fd);
    if (fd >= 0) close(fd);
    errno = 0;
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    int e = errno;
    msg(fd < 0 && e == EEXIST ? "ok" : "bad", "O_EXCL on an existing file is EEXIST", fd < 0 ? e : fd);
    if (fd >= 0) close(fd);
    fd = open(path, O_WRONLY | O_CREAT, 0600);
    msg(fd >= 0 ? "ok" : "bad", "O_CREAT without O_EXCL opens an existing file", fd);
    if (fd >= 0) close(fd);
    unlink(path);
    int rounds = 10, bad = 0;
    for (int r = 0; r < rounds; r++) bad += race_excl(dir, r);
    msg(bad == 0 ? "ok" : "bad", "O_EXCL race has one winner", bad);
}

static void test_mkdir(const char* dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/md-one", dir);
    rmdir(path);
    int r = mkdir(path, 0700);
    msg(r == 0 ? "ok" : "bad", "mkdir creates", r == 0 ? 0 : errno);
    errno = 0;
    r = mkdir(path, 0700);
    msg(r != 0 && errno == EEXIST ? "ok" : "bad", "mkdir existing is EEXIST", r == 0 ? 0 : errno);
    rmdir(path);
    int p[2];
    if (pipe(p) != 0) return;
    const int n = 12;
    pid_t kids[12];
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            close(p[1]);
            char c;
            if (read(p[0], &c, 1) < 0) _exit(13);
            int q = mkdir(path, 0700);
            _exit(q == 0 ? 10 : errno == EEXIST ? 11 : 12);
        }
        kids[i] = pid;
    }
    if (fork() == 0) { close(p[0]); usleep(50000); close(p[1]); _exit(0); }
    close(p[0]); close(p[1]);
    int succ = 0, bad = 0;
    for (int i = 0; i < n; i++) {
        int st = 0; waitpid(kids[i], &st, 0);
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : 99;
        if (code == 10) succ++; else if (code != 11) bad++;
    }
    int st2; wait(&st2);
    rmdir(path);
    msg(succ == 1 && bad == 0 ? "ok" : "bad", "mkdir race has one winner", succ * 100 + bad);
}

static void test_link(const char* dir) {
    char a[512], b[512];
    snprintf(a, sizeof(a), "%s/ln-a", dir);
    snprintf(b, sizeof(b), "%s/ln-b", dir);
    unlink(a); unlink(b);
    int fd = open(a, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { write(fd, "abc", 3); close(fd); }
    int r = link(a, b);
    msg(r == 0 ? "ok" : "bad", "link creates a second name", r == 0 ? 0 : errno);
    errno = 0;
    r = link(a, b);
    msg(r != 0 && errno == EEXIST ? "ok" : "bad", "link onto an existing name is EEXIST", r == 0 ? 0 : errno);
    struct stat sb;
    int st = stat(b, &sb);
    msg(st == 0 && sb.st_nlink == 2 ? "ok" : "bad", "link count is two", st == 0 ? (long)sb.st_nlink : -1);
    unlink(a);
    char buf[8] = {0};
    fd = open(b, O_RDONLY);
    int nr = fd >= 0 ? (int)read(fd, buf, 3) : -1;
    if (fd >= 0) close(fd);
    msg(nr == 3 && memcmp(buf, "abc", 3) == 0 ? "ok" : "bad", "unlink of one link keeps the other", nr);
    unlink(b);
}

static void test_noreplace(const char* dir) {
    char a[512], b[512], c[512];
    snprintf(a, sizeof(a), "%s/nr-a", dir);
    snprintf(b, sizeof(b), "%s/nr-b", dir);
    snprintf(c, sizeof(c), "%s/nr-c", dir);
    unlink(a); unlink(b); unlink(c);
    int fd = open(a, O_WRONLY | O_CREAT | O_TRUNC, 0600); if (fd >= 0) { write(fd, "a", 1); close(fd); }
    fd = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0600); if (fd >= 0) { write(fd, "b", 1); close(fd); }
    errno = 0;
    long r = syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, RENAME_NOREPLACE);
    msg(r != 0 && errno == EEXIST ? "ok" : "bad", "rename NOREPLACE refuses an existing target", r == 0 ? 0 : errno);
    struct stat sb;
    msg(stat(a, &sb) == 0 && stat(b, &sb) == 0 ? "ok" : "bad", "NOREPLACE failure keeps both files", 0);
    r = syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, c, RENAME_NOREPLACE);
    msg(r == 0 && stat(c, &sb) == 0 && stat(a, &sb) != 0 ? "ok" : "bad", "rename NOREPLACE to a free name works", r == 0 ? 0 : errno);
    unlink(b); unlink(c);

    const int n = 12;
    char srcs[12][512];
    for (int i = 0; i < n; i++) { snprintf(srcs[i], sizeof(srcs[i]), "%s/nrs-%d", dir, i); unlink(srcs[i]); fd = open(srcs[i], O_WRONLY | O_CREAT | O_TRUNC, 0600); if (fd >= 0) { char ch = (char)('A' + i); write(fd, &ch, 1); close(fd); } }
    snprintf(b, sizeof(b), "%s/nr-target", dir); unlink(b);
    int p[2];
    if (pipe(p) != 0) return;
    pid_t kids[12];
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            close(p[1]);
            char x;
            if (read(p[0], &x, 1) < 0) _exit(13);
            long q = syscall(SYS_renameat2, AT_FDCWD, srcs[i], AT_FDCWD, b, RENAME_NOREPLACE);
            _exit(q == 0 ? 10 : errno == EEXIST ? 11 : 12);
        }
        kids[i] = pid;
    }
    if (fork() == 0) { close(p[0]); usleep(50000); close(p[1]); _exit(0); }
    close(p[0]); close(p[1]);
    int succ = 0, bad = 0;
    for (int i = 0; i < n; i++) {
        int st = 0; waitpid(kids[i], &st, 0);
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : 99;
        if (code == 10) succ++; else if (code != 11) bad++;
    }
    int st2; wait(&st2);
    int left = 0;
    for (int i = 0; i < n; i++) { if (stat(srcs[i], &sb) == 0) left++; unlink(srcs[i]); }
    fd = open(b, O_RDONLY); char ch = 0; int nr = fd >= 0 ? (int)read(fd, &ch, 1) : -1; if (fd >= 0) close(fd);
    msg(succ == 1 && bad == 0 && left == n - 1 && nr == 1 ? "ok" : "bad", "rename NOREPLACE race has one winner and keeps the rest", succ * 1000 + bad * 100 + left);
    unlink(b);
}

static void test_flock(const char* dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/fl-lock", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    int r = flock(fd, LOCK_EX | LOCK_NB);
    msg(r == 0 ? "ok" : "bad", "flock takes an exclusive lock", r == 0 ? 0 : errno);
    int p[2]; if (pipe(p) != 0) { close(fd); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        int c = open(path, O_RDWR);
        int a = flock(c, LOCK_EX | LOCK_NB);
        int e = errno;
        char got = (a != 0 && (e == EWOULDBLOCK || e == EAGAIN)) ? 'y' : 'n';
        if (write(p[1], &got, 1) != 1) _exit(2);
        _exit(0);
    }
    close(p[1]);
    char got = 0; int nr = (int)read(p[0], &got, 1); close(p[0]); int st; waitpid(pid, &st, 0);
    msg(nr == 1 && got == 'y' ? "ok" : "bad", "flock conflicts across processes", nr == 1 ? got : -1);
    flock(fd, LOCK_UN);
    pid = fork();
    if (pid == 0) {
        int c = open(path, O_RDWR);
        int a = flock(c, LOCK_EX | LOCK_NB);
        _exit(a == 0 ? 10 : 11);
    }
    waitpid(pid, &st, 0);
    msg(WIFEXITED(st) && WEXITSTATUS(st) == 10 ? "ok" : "bad", "flock works after unlock", WIFEXITED(st) ? WEXITSTATUS(st) : 99);
    close(fd);
    unlink(path);
}

static void test_fcntl(const char* dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/fc-lock", dir);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK; fl.l_whence = SEEK_SET; fl.l_start = 0; fl.l_len = 0;
    int r = fcntl(fd, F_SETLK, &fl);
    msg(r == 0 ? "ok" : "bad", "fcntl F_SETLK takes a write lock", r == 0 ? 0 : errno);
    int p[2]; if (pipe(p) != 0) { close(fd); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        int c = open(path, O_RDWR);
        struct flock f2; memset(&f2, 0, sizeof(f2));
        f2.l_type = F_WRLCK; f2.l_whence = SEEK_SET; f2.l_start = 0; f2.l_len = 0;
        int a = fcntl(c, F_SETLK, &f2);
        int e = errno;
        struct flock q; memset(&q, 0, sizeof(q));
        q.l_type = F_WRLCK; q.l_whence = SEEK_SET; q.l_start = 0; q.l_len = 0;
        int g = fcntl(c, F_GETLK, &q);
        char got = 'n';
        if (a != 0 && (e == EACCES || e == EAGAIN) && g == 0 && q.l_type == F_WRLCK) got = 'y';
        if (write(p[1], &got, 1) != 1) _exit(2);
        _exit(0);
    }
    close(p[1]);
    char got = 0; int nr = (int)read(p[0], &got, 1); close(p[0]); int st; waitpid(pid, &st, 0);
    msg(nr == 1 && got == 'y' ? "ok" : "bad", "fcntl lock conflicts and F_GETLK names it", nr == 1 ? got : -1);
    fl.l_type = F_UNLCK;
    fcntl(fd, F_SETLK, &fl);
    pid = fork();
    if (pid == 0) {
        int c = open(path, O_RDWR);
        struct flock f2; memset(&f2, 0, sizeof(f2));
        f2.l_type = F_WRLCK; f2.l_whence = SEEK_SET; f2.l_start = 0; f2.l_len = 0;
        int a = fcntl(c, F_SETLK, &f2);
        _exit(a == 0 ? 10 : 11);
    }
    waitpid(pid, &st, 0);
    msg(WIFEXITED(st) && WEXITSTATUS(st) == 10 ? "ok" : "bad", "fcntl lock works after unlock", WIFEXITED(st) ? WEXITSTATUS(st) : 99);
    close(fd);
    unlink(path);
}

static void test_long(const char* dir) {
    char base[400], p[800], q[800];
    snprintf(base, sizeof(base), "%s/ln", dir);
    mkdir(base, 0700);
    char n255[256], n256[257], n300[301];
    memset(n255, 'a', 255); n255[255] = 0;
    memset(n256, 'b', 256); n256[256] = 0;
    memset(n300, 'c', 300); n300[300] = 0;
    snprintf(p, sizeof(p), "%s/%s", base, n255);
    unlink(p);
    int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0600);
    msg(fd >= 0 ? "ok" : "bad", "open 255-byte name works", fd >= 0 ? 0 : errno);
    if (fd >= 0) { write(fd, "x", 1); close(fd); }
    struct stat sb;
    msg(stat(p, &sb) == 0 ? "ok" : "bad", "stat 255-byte name works", stat(p, &sb) == 0 ? 0 : errno);
    unlink(p);
    rmdir(base);

    mkdir(base, 0700);
    snprintf(p, sizeof(p), "%s/%s", base, n256);
    errno = 0; fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0600);
    int e = errno;
    msg(fd < 0 && e == ENAMETOOLONG ? "ok" : "bad", "open 256-byte name is ENAMETOOLONG", fd >= 0 ? fd : e);
    if (fd >= 0) close(fd);
    snprintf(q, sizeof(q), "%s/%s", base, n255);
    msg(stat(q, &sb) != 0 ? "ok" : "bad", "a long name did not create its 255-byte prefix", stat(q, &sb) == 0 ? 0 : -1);
    unlink(q);
    snprintf(p, sizeof(p), "%s/%s", base, n300);
    errno = 0; fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0600);
    e = errno;
    msg(fd < 0 && e == ENAMETOOLONG ? "ok" : "bad", "open 300-byte name is ENAMETOOLONG", fd >= 0 ? fd : e);
    if (fd >= 0) close(fd);
    errno = 0; int mr = mkdir(p, 0700);
    e = errno;
    msg(mr != 0 && e == ENAMETOOLONG ? "ok" : "bad", "mkdir 300-byte name is ENAMETOOLONG", mr == 0 ? 0 : e);
    char src[512]; snprintf(src, sizeof(src), "%s/src", base);
    unlink(src);
    fd = open(src, O_WRONLY | O_CREAT | O_TRUNC, 0600); if (fd >= 0) { write(fd, "s", 1); close(fd); }
    errno = 0; int lr = link(src, p);
    e = errno;
    msg(lr != 0 && e == ENAMETOOLONG ? "ok" : "bad", "link to a 300-byte name is ENAMETOOLONG", lr == 0 ? 0 : e);
    errno = 0; int rr = rename(src, p);
    e = errno;
    msg(rr != 0 && e == ENAMETOOLONG && stat(src, &sb) == 0 ? "ok" : "bad", "rename to a 300-byte name is ENAMETOOLONG and keeps src", rr == 0 ? 0 : e);
    errno = 0; int ur = unlink(p);
    e = errno;
    msg(ur != 0 && e == ENAMETOOLONG ? "ok" : "bad", "unlink 300-byte name is ENAMETOOLONG", ur == 0 ? 0 : e);
    unlink(src);
    rmdir(base);
}

int main(int argc, char** argv) {
    const char* dir = argc > 1 ? argv[1] : "/tmp";
    int modes = argc > 2 ? atoi(argv[2]) : 0;
    if (!(modes & 2)) {
        test_excl(dir);
        test_mkdir(dir);
        test_link(dir);
        test_noreplace(dir);
        test_flock(dir);
        test_fcntl(dir);
    }
    if (!(modes & 1)) test_long(dir);
    printf("posixlock done fail=%d\n", fails);
    return fails ? 1 : 0;
}
