#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/wait.h>

static void *sleeper(void *arg) {
    (void)arg;
    for (;;) pause();
    return NULL;
}

int main(void) {
    int p[2];
    if (pipe(p) != 0) { printf("tpipe: FAIL pipe errno=%d\n", errno); return 1; }
    pid_t pid = fork();
    if (pid < 0) { printf("tpipe: FAIL fork errno=%d\n", errno); return 1; }
    if (pid == 0) {
        close(p[0]);
        pthread_t th;
        if (pthread_create(&th, NULL, sleeper, NULL) != 0) _exit(3);
        usleep(50000);
        char c = 'x';
        if (write(p[1], &c, 1) != 1) _exit(4);
        exit(0);   /* ends the whole thread group; fd 1 must close now */
    }
    close(p[1]);
    char buf[16]; int got = 0; int eof = 0;
    for (int i = 0; i < 200; i++) {
        struct pollfd pf = { .fd = p[0], .events = POLLIN };
        int r = poll(&pf, 1, 50);
        if (r < 0 && errno == EINTR) continue;
        if (r > 0) {
            ssize_t n = read(p[0], buf + got, sizeof(buf) - got);
            if (n == 0) { eof = 1; break; }
            if (n > 0) got += (int)n;
        }
        if (eof) break;
    }
    int st = 0;
    if (!eof) {
        printf("tpipe: FAIL no EOF on pipe while child still alive (got=%d)\n", got);
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        return 1;
    }
    waitpid(pid, &st, 0);
    if (got != 1 || buf[0] != 'x') { printf("tpipe: FAIL bad data got=%d\n", got); return 1; }
    printf("tpipe: PASS\n");
    return 0;
}
