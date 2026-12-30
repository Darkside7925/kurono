// ipctest.c - system v ipc, fifos, links, times, refusals and long names
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

static int g_pass, g_fail;
#define CHECK(c, name) do { \
    if (c) { g_pass++; printf("[ipctest] ok %s\n", name); } \
    else { g_fail++; printf("[ipctest] FAIL %s (errno=%d line %d)\n", name, errno, __LINE__); } \
} while (0)
#define ERRNO_IS(call, e, name) do { errno = 0; long r_ = (long)(call); CHECK(r_ == -1 && errno == (e), name); } while (0)

union semun { int val; struct semid_ds* buf; unsigned short* array; };
struct mbuf { long type; char text[64]; };

static void msleep(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, 0); }
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }
// the child's exit status, or -1 when it never finishes
static int reap(pid_t pid) {
    int st = 0;
    for (int i = 0; i < 500; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        msleep(10);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}

static int nattch(int id) { struct shmid_ds d; return shmctl(id, IPC_STAT, &d) == 0 ? (int)d.shm_nattch : -1; }

static void test_shm(const char* self) {
    int id = shmget(IPC_PRIVATE, 8192, IPC_CREAT | 0600);
    CHECK(id >= 0, "shmget private");
    char* m = shmat(id, 0, 0);
    CHECK(m != (char*)-1, "shmat");
    if (id < 0 || m == (char*)-1) return;
    strcpy(m, "parent");
    struct shmid_ds d;
    CHECK(shmctl(id, IPC_STAT, &d) == 0 && d.shm_segsz == 8192 && d.shm_nattch == 1 && d.shm_cpid == getpid(), "shm IPC_STAT");
    int p[2], q[2];
    if (pipe(p) || pipe(q)) return;
    pid_t c = fork();
    if (c == 0) {
        char x;
        int ok = strcmp(m, "parent") == 0;
        strcpy(m + 4096, "child");
        if (write(p[1], &ok, sizeof(ok)) != sizeof(ok)) _exit(2);
        if (read(q[0], &x, 1) != 1) _exit(3);
        _exit(ok ? 0 : 1);
    }
    int seen = 0;
    CHECK(read(p[0], &seen, sizeof(seen)) == sizeof(seen) && seen && strcmp(m + 4096, "child") == 0, "shm shared across fork");
    CHECK(nattch(id) == 2, "fork inherits the attach");
    if (write(q[1], "x", 1) != 1) return;
    CHECK(reap(c) == 0, "shm child status");
    CHECK(nattch(id) == 1, "exit detaches");

    c = fork();
    if (c == 0) {
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", p[1]);
        execl(self, "ipctest", "after-exec", fd, (char*)0);
        _exit(9);
    }
    char ready = 0;
    CHECK(read(p[0], &ready, 1) == 1 && ready == 'e', "exec child running");
    CHECK(nattch(id) == 1, "exec detaches");
    CHECK(reap(c) == 0, "exec child status");

    CHECK(shmctl(id, IPC_RMID, 0) == 0, "shm IPC_RMID");
    CHECK(strcmp(m, "parent") == 0 && nattch(id) == 1, "rmid waits for the last detach");
    CHECK(shmdt(m) == 0, "shmdt");
    ERRNO_IS(shmctl(id, IPC_STAT, &d), EINVAL, "segment gone after last detach");
    ERRNO_IS(shmdt(m), EINVAL, "shmdt twice is EINVAL");

    key_t key = 0x51570001;
    int k = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(k >= 0 && shmget(key, 4096, 0) == k, "shmget by key");
    ERRNO_IS(shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600), EEXIST, "shm key EEXIST");
    ERRNO_IS(shmget(key + 1, 4096, 0), ENOENT, "shm key ENOENT");
    ERRNO_IS(shmget(IPC_PRIVATE, 1UL << 31, 0600), EINVAL, "oversize segment EINVAL");
    shmctl(k, IPC_RMID, 0);
}

static void on_alarm(int s) { (void)s; }

static void test_sem(void) {
    int id = semget(IPC_PRIVATE, 3, IPC_CREAT | 0600);
    CHECK(id >= 0, "semget");
    if (id < 0) return;
    union semun u;
    u.val = 2;
    CHECK(semctl(id, 0, SETVAL, u) == 0 && semctl(id, 0, GETVAL) == 2, "SETVAL/GETVAL");
    unsigned short set[3] = { 0, 5, 7 }, got[3] = { 9, 9, 9 };
    u.array = set;
    int ok = semctl(id, 0, SETALL, u) == 0;
    u.array = got;
    CHECK(ok && semctl(id, 0, GETALL, u) == 0 && got[0] == 0 && got[1] == 5 && got[2] == 7, "SETALL/GETALL");
    struct sembuf dec = { 0, -1, IPC_NOWAIT };
    ERRNO_IS(semop(id, &dec, 1), EAGAIN, "semop IPC_NOWAIT");
    dec.sem_flg = 0;
    struct timespec ts = { 0, 200000000 };
    long t0 = now_ms();
    ERRNO_IS(semtimedop(id, &dec, 1, &ts), EAGAIN, "semtimedop times out");
    CHECK(now_ms() - t0 >= 180, "semtimedop waited");

    pid_t c = fork();
    if (c == 0) _exit(semop(id, &dec, 1) == 0 ? 0 : 1);
    msleep(200);
    CHECK(semctl(id, 0, GETNCNT) == 1, "blocked waiter counted");
    struct sembuf inc = { 0, 1, 0 };
    CHECK(semop(id, &inc, 1) == 0, "semop post");
    CHECK(reap(c) == 0 && semctl(id, 0, GETVAL) == 0, "blocked semop wakes");

    c = fork();
    if (c == 0) {
        struct sembuf up = { 1, 3, SEM_UNDO };
        _exit(semop(id, &up, 1) == 0 && semctl(id, 1, GETVAL) == 8 ? 0 : 1);
    }
    CHECK(reap(c) == 0, "SEM_UNDO child");
    CHECK(semctl(id, 1, GETVAL) == 5, "SEM_UNDO applied on exit");

    c = fork();
    if (c == 0) {
        // installed here: the signal test is about semop, not about fork
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_alarm;
        sigaction(SIGALRM, &sa, 0);
        alarm(1);
        _exit(semop(id, &dec, 1) == -1 && errno == EINTR ? 0 : 1);
    }
    CHECK(reap(c) == 0, "signal interrupts semop with EINTR");

    c = fork();
    if (c == 0) _exit(semop(id, &dec, 1) == -1 && errno == EIDRM ? 0 : 1);
    msleep(200);
    CHECK(semctl(id, 0, IPC_RMID) == 0, "sem IPC_RMID");
    CHECK(reap(c) == 0, "removal wakes a waiter with EIDRM");
    ERRNO_IS(semctl(id, 0, GETVAL), EINVAL, "removed set is EINVAL");
}

static void test_msg(void) {
    int id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    CHECK(id >= 0, "msgget");
    if (id < 0) return;
    struct mbuf m, r;
    const long types[3] = { 3, 1, 2 };
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        m.type = types[i];
        snprintf(m.text, sizeof(m.text), "m%ld", types[i]);
        ok &= msgsnd(id, &m, 3, 0) == 0;
    }
    struct msqid_ds d;
    CHECK(ok && msgctl(id, IPC_STAT, &d) == 0 && d.msg_qnum == 3, "msgsnd and IPC_STAT");
    CHECK(msgrcv(id, &r, sizeof(r.text), -2, 0) == 3 && r.type == 1, "msgrcv lowest type");
    CHECK(msgrcv(id, &r, sizeof(r.text), 2, 0) == 3 && r.type == 2 && !strcmp(r.text, "m2"), "msgrcv by type");
    ERRNO_IS(msgrcv(id, &r, 1, 0, 0), E2BIG, "msgrcv E2BIG");
    CHECK(msgrcv(id, &r, 1, 0, MSG_NOERROR) == 1 && r.type == 3, "MSG_NOERROR cuts");
    ERRNO_IS(msgrcv(id, &r, sizeof(r.text), 0, IPC_NOWAIT), ENOMSG, "msgrcv ENOMSG");

    pid_t c = fork();
    if (c == 0) _exit(msgrcv(id, &r, sizeof(r.text), 0, 0) == 5 && r.type == 7 ? 0 : 1);
    msleep(200);
    m.type = 7;
    strcpy(m.text, "wake");
    CHECK(msgsnd(id, &m, 5, 0) == 0 && reap(c) == 0, "blocked msgrcv wakes");

    static struct { long type; char text[8192]; } big;
    big.type = 1;
    CHECK(msgsnd(id, &big, 8192, 0) == 0 && msgsnd(id, &big, 8192, 0) == 0, "fill the queue");
    ERRNO_IS(msgsnd(id, &big, 8192, IPC_NOWAIT), EAGAIN, "full queue EAGAIN");
    c = fork();
    if (c == 0) _exit(msgsnd(id, &big, 16, 0) == 0 ? 0 : 1);
    msleep(200);
    CHECK(msgrcv(id, &big, 8192, 0, 0) == 8192 && reap(c) == 0, "blocked msgsnd wakes");
    c = fork();
    if (c == 0) _exit(msgrcv(id, &r, sizeof(r.text), 99, 0) == -1 && errno == EIDRM ? 0 : 1);
    msleep(200);
    CHECK(msgctl(id, IPC_RMID, 0) == 0 && reap(c) == 0, "msg rmid gives EIDRM");
}

static void test_fifo(void) {
    const char* f = "/tmp/ipctest.fifo";
    unlink(f);
    CHECK(mkfifo(f, 0600) == 0, "mkfifo");
    struct stat st;
    CHECK(stat(f, &st) == 0 && S_ISFIFO(st.st_mode), "stat says fifo");
    ERRNO_IS(mkfifo(f, 0600), EEXIST, "mkfifo EEXIST");
    ERRNO_IS(open(f, O_WRONLY | O_NONBLOCK), ENXIO, "nonblock writer without reader");
    int r = open(f, O_RDONLY | O_NONBLOCK);
    CHECK(r >= 0, "nonblock reader opens");
    if (r < 0) return;
    char b[32];
    struct pollfd pf = { r, POLLIN, 0 };
    CHECK(read(r, b, sizeof(b)) == 0 && poll(&pf, 1, 50) == 0, "no writer yet: eof and no hangup");
    int w = open(f, O_WRONLY | O_NONBLOCK);
    CHECK(w >= 0, "writer opens once a reader is there");
    ERRNO_IS(read(r, b, sizeof(b)), EAGAIN, "empty fifo with a writer is EAGAIN");
    CHECK(write(w, "hello", 5) == 5 && read(r, b, sizeof(b)) == 5 && !memcmp(b, "hello", 5), "data goes through");
    CHECK(fstat(r, &st) == 0 && S_ISFIFO(st.st_mode), "fstat says fifo");
    close(w);
    pf.revents = 0;
    CHECK(read(r, b, sizeof(b)) == 0 && poll(&pf, 1, 100) == 1 && (pf.revents & POLLHUP), "writer gone: eof and hangup");
    w = open(f, O_WRONLY);
    CHECK(w >= 0 && write(w, "again", 5) == 5 && read(r, b, sizeof(b)) == 5, "a new writer reconnects");
    close(r);
    signal(SIGPIPE, SIG_IGN);
    ERRNO_IS(write(w, "x", 1), EPIPE, "no reader left: EPIPE");
    close(w);

    pid_t c = fork();
    if (c == 0) {
        msleep(200);
        int cw = open(f, O_WRONLY);
        _exit(cw >= 0 && write(cw, "late", 4) == 4 ? 0 : 1);
    }
    long t0 = now_ms();
    r = open(f, O_RDONLY);
    CHECK(r >= 0 && now_ms() - t0 >= 150, "blocking reader waits for a writer");
    CHECK(read(r, b, sizeof(b)) == 4 && reap(c) == 0, "rendezvous data");
    close(r);

    c = fork();
    if (c == 0) {
        msleep(200);
        int cr = open(f, O_RDONLY);
        _exit(cr >= 0 && read(cr, b, sizeof(b)) == 2 ? 0 : 1);
    }
    t0 = now_ms();
    w = open(f, O_WRONLY);
    CHECK(w >= 0 && now_ms() - t0 >= 150, "blocking writer waits for a reader");
    CHECK(write(w, "ok", 2) == 2 && reap(c) == 0, "reader got it");
    close(w);

    CHECK(rename(f, "/tmp/ipctest.fifo2") == 0 && stat("/tmp/ipctest.fifo2", &st) == 0 && S_ISFIFO(st.st_mode), "rename keeps a fifo");
    unlink("/tmp/ipctest.fifo2");

    unlink("/tmp/ipctest.reg");
    CHECK(mknod("/tmp/ipctest.reg", S_IFREG | 0644, 0) == 0 && stat("/tmp/ipctest.reg", &st) == 0 && S_ISREG(st.st_mode), "mknod regular file");
    c = fork();
    if (c == 0) {
        if (setgid(1000) || setuid(1000)) _exit(2);
        _exit(mknod("/tmp/ipctest.dev", S_IFCHR | 0666, 0x103) == -1 && errno == EPERM ? 0 : 1);
    }
    CHECK(reap(c) == 0, "mknod device as a user is EPERM");
}

static void test_utime(void) {
    const char* f = "/tmp/ipctest.reg";
    struct stat st;
    struct utimbuf ub = { 1000000, 2000000 };
    CHECK(utime(f, &ub) == 0 && stat(f, &st) == 0 && st.st_mtime == 2000000 && st.st_atime == 1000000, "utime");
    struct timeval tv[2] = { { 3000000, 0 }, { 4000000, 0 } };
    CHECK(syscall(SYS_utimes, f, tv) == 0 && stat(f, &st) == 0 && st.st_mtime == 4000000, "utimes");
    ERRNO_IS(syscall(SYS_utimes, "/tmp/ipctest.none", tv), ENOENT, "utimes ENOENT");
}

static int read_file(const char* p, char* b, int n) {
    int fd = open(p, O_RDONLY);
    if (fd < 0) return -1;
    int r = (int)read(fd, b, n - 1);
    close(fd);
    if (r >= 0) b[r] = 0;
    return r;
}
static int write_file(const char* p, const char* s) {
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int r = (int)write(fd, s, strlen(s));
    close(fd);
    return r;
}

static void test_link(void) {
    const char* a = "/tmp/ipclink.a", *b = "/tmp/ipclink.b", *c = "/tmp/ipclink.dir/c";
    struct stat sa, sb;
    char buf[64];
    unlink(a); unlink(b); unlink(c);
    mkdir("/tmp/ipclink.dir", 0755);
    write_file(a, "one");
    CHECK(link(a, b) == 0, "link");
    CHECK(stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_ino == sb.st_ino && sa.st_nlink == 2 && sb.st_nlink == 2, "same inode, nlink 2");
    write_file(b, "two!");
    CHECK(read_file(a, buf, sizeof(buf)) == 4 && !strcmp(buf, "two!"), "write shows under both names");
    ERRNO_IS(link(a, b), EEXIST, "link EEXIST");
    ERRNO_IS(link("/tmp/ipclink.dir", "/tmp/ipclink.dirlink"), EPERM, "link a directory is EPERM");
    ERRNO_IS(link("/tmp/ipclink.none", "/tmp/ipclink.x"), ENOENT, "link ENOENT");
    CHECK(rename(a, b) == 0 && access(a, F_OK) == 0 && access(b, F_OK) == 0, "rename onto the same file does nothing");
    CHECK(rename(b, c) == 0 && stat(c, &sb) == 0 && stat(a, &sa) == 0 && sa.st_ino == sb.st_ino && sb.st_nlink == 2, "rename keeps the link");
    CHECK(unlink(a) == 0 && stat(c, &sb) == 0 && sb.st_nlink == 1 && read_file(c, buf, sizeof(buf)) == 4, "unlinking the first name keeps the other");
    int fd = open(c, O_RDONLY);
    CHECK(link(c, a) == 0 && unlink(c) == 0 && unlink(a) == 0 && fd >= 0 && read(fd, buf, 4) == 4, "open fd survives every unlink");
    if (fd >= 0) close(fd);

    // git's way of publishing an object
    write_file("/tmp/ipclink.dir/tmp_obj", "blob");
    CHECK(link("/tmp/ipclink.dir/tmp_obj", "/tmp/ipclink.dir/obj") == 0 && unlink("/tmp/ipclink.dir/tmp_obj") == 0 &&
          read_file("/tmp/ipclink.dir/obj", buf, sizeof(buf)) == 4, "link then unlink publish");
    link("/tmp/ipclink.dir/obj", "/tmp/ipclink.outside");
    CHECK(system("rm -rf /tmp/ipclink.dir") == 0 && read_file("/tmp/ipclink.outside", buf, sizeof(buf)) == 4, "rm -rf leaves the outside name");
    unlink("/tmp/ipclink.outside");
}

static void test_refused(void) {
    ERRNO_IS(syscall(SYS_bpf, 0, 0, 0), ENOSYS, "bpf ENOSYS");
    ERRNO_IS(syscall(SYS_perf_event_open, 0, 0, -1, -1, 0), ENOSYS, "perf_event_open ENOSYS");
    ERRNO_IS(syscall(SYS_keyctl, 0, 0, 0), ENOSYS, "keyctl ENOSYS");
    ERRNO_IS(syscall(SYS_add_key, "user", "x", "y", 1, -1), ENOSYS, "add_key ENOSYS");
    ERRNO_IS(syscall(SYS_request_key, "user", "x", 0, -1), ENOSYS, "request_key ENOSYS");
    ERRNO_IS(syscall(SYS_fanotify_init, 0, 0), ENOSYS, "fanotify_init ENOSYS");
    ERRNO_IS(syscall(SYS_userfaultfd, 0), ENOSYS, "userfaultfd ENOSYS");

    pid_t c = fork();
    if (c == 0) {
        struct timespec ts = { 100, 0 };
        struct timeval tv = { 100, 0 };
        if (setgid(1000) || setuid(1000)) _exit(2);
        if (!(syscall(SYS_clock_settime, CLOCK_REALTIME, &ts) == -1 && errno == EPERM)) _exit(1);
        _exit(syscall(SYS_settimeofday, &tv, 0) == -1 && errno == EPERM ? 0 : 3);
    }
    CHECK(reap(c) == 0, "setting the clock as a user is EPERM");
    struct timespec t0, t1;
    clock_gettime(CLOCK_REALTIME, &t0);
    struct timespec up = { t0.tv_sec + 1000, 0 };
    int set = (int)syscall(SYS_clock_settime, CLOCK_REALTIME, &up);
    clock_gettime(CLOCK_REALTIME, &t1);
    CHECK(set == 0 && t1.tv_sec - t0.tv_sec >= 998 && t1.tv_sec - t0.tv_sec <= 1003, "root sets the clock");
    struct timespec back = { t1.tv_sec - 1000, 0 };
    syscall(SYS_clock_settime, CLOCK_REALTIME, &back);
}

static void test_names(void) {
    char ok[512], a[512], b[512], pre[512];
    strcpy(ok, "/tmp/");
    memset(ok + 5, 'n', 240);   // a whole path holds 254 bytes today
    ok[245] = 0;
    strcpy(pre, ok);
    strcpy(a, ok); strcat(a, "nnnnnnnnnnnnnnnA");
    strcpy(b, ok); strcat(b, "nnnnnnnnnnnnnnnB");
    unlink(pre);
    CHECK(write_file(pre, "240") == 3, "240 byte name works");
    ERRNO_IS(open(a, O_WRONLY | O_CREAT, 0644), ENAMETOOLONG, "256 byte name create");
    ERRNO_IS(open(b, O_RDONLY), ENAMETOOLONG, "256 byte name never matches its prefix");
    ERRNO_IS(mkdir(a, 0755), ENAMETOOLONG, "mkdir long name");
    ERRNO_IS(rename(pre, a), ENAMETOOLONG, "rename to long name");
    ERRNO_IS(unlink(a), ENAMETOOLONG, "unlink long name");
    CHECK(access(pre, F_OK) == 0, "the 240 byte file is untouched");
    unlink(pre);
}

// a blocking writer of 300 KB against a slow reader: nothing may be lost, whatever the call
static void test_full(void) {
    enum { N = 300000 };
    static char src[N];
    for (int i = 0; i < N; i++) src[i] = (char)(i * 7 + (i >> 9));
    const char* how[] = { "write", "writev", "send", "sendmsg", "stdio" };
    for (int k = 0; k < 5; k++) {
        int fd[2];
        if ((k == 2 || k == 3 ? socketpair(AF_UNIX, SOCK_STREAM, 0, fd) : pipe(fd)) != 0) { CHECK(0, "pipe"); continue; }
        pid_t c = fork();
        if (c == 0) {
            int o = k == 2 || k == 3 ? fd[0] : fd[1]; long done = 0;
            close(o == fd[0] ? fd[1] : fd[0]);
            if (k == 0) done = write(o, src, N);
            if (k == 1) { struct iovec v[3] = { { src, 10 }, { src + 10, 200000 }, { src + 200010, N - 200010 } }; done = writev(o, v, 3); }
            if (k == 2) done = send(o, src, N, 0);
            if (k == 3) while (done < N) {
                struct iovec v = { src + done, N - done > 4000 ? 4000 : N - done };
                struct msghdr m = { 0 }; m.msg_iov = &v; m.msg_iovlen = 1;
                long r = sendmsg(o, &m, 0);
                if (r <= 0) _exit(3);
                done += r;
            }
            if (k == 4) { FILE* f = fdopen(o, "w"); done = (long)fwrite(src, 1, N, f); if (fflush(f)) done = -1; }
            _exit(done == N ? 0 : 2);
        }
        int in = k == 2 || k == 3 ? fd[1] : fd[0]; long got = 0; int bad = 0; static char b[5000];
        close(in == fd[0] ? fd[1] : fd[0]);
        msleep(100);
        for (;;) {
            long r = read(in, b, sizeof(b));
            if (r <= 0) break;
            for (long i = 0; i < r; i++) if (got + i >= N || b[i] != src[got + i]) { bad = 1; break; }
            got += r;
            if ((got / 5000) % 8 == 0) msleep(3);
        }
        close(in);
        int rc = reap(c);
        char m[80]; snprintf(m, sizeof(m), "full pipe, %s: got %ld of %d, writer rc %d", how[k], got, N, rc);
        CHECK(got == N && !bad && rc == 0, m);
    }
}

int main(int argc, char** argv) {
    setvbuf(stdout, 0, _IONBF, 0);
    if (argc > 2 && !strcmp(argv[1], "after-exec")) {
        if (write(atoi(argv[2]), "e", 1) != 1) return 1;
        msleep(500);
        return 0;
    }
    test_shm("/system/bin/ipctest");
    test_sem();
    test_msg();
    test_fifo();
    test_full();
    test_utime();
    test_link();
    test_refused();
    test_names();
    printf("[ipctest] DONE pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
// end of file.
