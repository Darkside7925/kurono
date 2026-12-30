// the last two threads of a program leave at the same moment: its files are closed once, not twice.
// and the table of file locks running full does not lose a lock.
#define T "lastth"
#include "abi_test.h"
static volatile int here;
static void *leave(void *a) { (void)a; __atomic_add_fetch(&here, 1, __ATOMIC_SEQ_CST); while (here < 2) ; syscall(SYS_exit, 0); return 0; }
static int lk(int fd, int ty, long st, long len) { struct flock f = { .l_type = ty, .l_whence = SEEK_SET, .l_start = st, .l_len = len }; return fcntl(fd, F_SETLK, &f); }
static int held(int fd, long at) {   // asked by another process
    pid_t k = fork(); if (!k) { struct flock f = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = at, .l_len = 1 }; fcntl(fd, F_GETLK, &f); _exit(f.l_type != F_UNLCK); }
    int st = 0; waitpid(k, &st, 0); return WEXITSTATUS(st);
}
int main(void) {
    alarm(20);
    enum { N = 60 }; int p[N][2]; char c;
    for (int i = 0; i < N; i++) if (pipe(p[i])) { CHECK(0, "pipe"); return done(); }
    long t0 = ms(); int round = 0;
    for (; round < 150 && ms() - t0 < 8000 && !fails; round++) {
        pid_t k = fork();
        if (!k) { alarm(20); pthread_t th; pthread_create(&th, 0, leave, 0); leave(0); }
        int st = -1; CHECK(waitpid(k, &st, 0) == k && st == 0, "child %x", st);
        if (round % 5 == 4) for (int i = 0; i < N; i++) CHECK(write(p[i][1], "x", 1) == 1 && read(p[i][0], &c, 1) == 1, "pipe %d after %d rounds", i, round);
    }
    int fd = open("/tmp/lastth.lck", O_CREAT | O_RDWR, 0600), n = 0;
    CHECK(lk(fd, F_WRLCK, 0, 1000) == 0, "first lock");
    while (n < 400 && lk(fd, F_WRLCK, 2000 + 10 * n, 5) == 0) n++;
    CHECK(n == 400 || errno == ENOLCK, "after %d locks", n);
    int r = lk(fd, F_UNLCK, 400, 100);
    CHECK(r == 0 || errno == ENOLCK, "unlock in the middle");
    CHECK(held(fd, 10) && held(fd, 900) && held(fd, 450) == (r != 0), "r=%d: a lock is lost", r);
    r = lk(fd, F_RDLCK, 600, 100);
    CHECK(r == 0 || errno == ENOLCK, "read lock in the middle");
    CHECK(held(fd, 10) && held(fd, 650) && held(fd, 900), "r=%d: a lock is lost", r);
    close(fd); unlink("/tmp/lastth.lck");
    return done();
}
