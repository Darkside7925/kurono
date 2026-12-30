#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>

static int lockf_range(int fd, int cmd, short type, off_t start, off_t len) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = start;
    fl.l_len = len;
    return fcntl(fd, cmd, &fl);
}

int main(void) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/abi_fl_%d", (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { printf("flr: FAILED open errno=%d\n", errno); return 1; }
    if (lockf_range(fd, F_SETLK, F_WRLCK, 0, 100) != 0) { printf("flr: FAILED lock parent errno=%d\n", errno); return 1; }
    int p[2];
    if (pipe(p) != 0) { printf("flr: FAILED pipe\n"); return 1; }
    pid_t pid = fork();
    if (pid == 0) {
        close(p[1]);
        int cfd = open(path, O_RDWR);
        if (cfd < 0) _exit(2);
        char c;
        if (read(p[0], &c, 1) != 1) _exit(3);
        errno = 0;
        int r1 = lockf_range(cfd, F_SETLK, F_WRLCK, 10, 10);
        if (r1 != 0) { printf("flr: FAIL child lock middle failed errno=%d\n", errno); _exit(4); }
        errno = 0;
        int r2 = lockf_range(cfd, F_SETLK, F_WRLCK, 0, 10);
        if (r2 == 0) { printf("flr: FAIL child locked the still-held head range\n"); _exit(5); }
        int r3 = lockf_range(cfd, F_SETLK, F_WRLCK, 20, 80);
        if (r3 == 0) { printf("flr: FAIL child locked the still-held tail range\n"); _exit(6); }
        _exit(0);
    }
    close(p[0]);
    usleep(100000);
    if (lockf_range(fd, F_SETLK, F_UNLCK, 10, 10) != 0) {
        printf("flr: FAIL unlock subrange errno=%d\n", errno); return 1;
    }
    if (write(p[1], "x", 1) != 1) { printf("flr: FAIL write pipe\n"); return 1; }
    close(p[1]);
    int st = 0;
    waitpid(pid, &st, 0);
    close(fd);
    unlink(path);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { printf("flr: FAIL child status=0x%x\n", st); return 1; }
    printf("flr: PASS\n");
    return 0;
}
