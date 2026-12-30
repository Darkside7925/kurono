#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>

static int kmsg = -1;

static void say(const char *s) {
    size_t n = strlen(s);
    while (n > 0) {
        ssize_t r = write(1, s, n);
        if (r <= 0) break;
        s += r; n -= (size_t)r;
    }
    if (kmsg >= 0) {
        n = strlen(s);
        (void)!write(kmsg, s, n);
    }
}

static void report(const char *s) {
    say(s);
    _exit(0);
}

int main(void) {
    kmsg = open("/dev/kmsg", O_WRONLY);
    int ready[2], killed[2];
    if (pipe(ready) != 0) { say("o4z: FAILED pipe\n"); return 1; }
    if (pipe(killed) != 0) { say("o4z: FAILED pipe2\n"); return 1; }
    pid_t p = fork();
    if (p < 0) { say("o4z: FAILED fork\n"); return 1; }
    if (p == 0) {
        close(ready[0]); close(killed[0]);
        pid_t c = fork();
        if (c < 0) report("o4z: FAILED fork child\n");
        if (c == 0) {
            for (;;) pause();
        }
        char b = 'r';
        if (write(ready[1], &b, 1) != 1) report("o4z: FAILED write ready\n");
        if (kill(c, SIGKILL) != 0) report("o4z: FAILED kill\n");
        b = 'k';
        if (write(killed[1], &b, 1) != 1) report("o4z: FAILED write killed\n");
        /* wait until our parent exits and the kernel launcher runs its
           end-of-program record cleanup while our killed child is unreaped */
        usleep(1500000);
        int st = 0;
        errno = 0;
        pid_t r = waitpid(c, &st, 0);
        if (r == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL)
            report("o4z: PASS\n");
        char msg[160];
        snprintf(msg, sizeof(msg), "o4z: FAILED waitpid=%d errno=%d status=0x%x\n",
                 (int)r, errno, (unsigned)st);
        report(msg);
    }
    close(ready[1]); close(killed[1]);
    char b;
    if (read(ready[0], &b, 1) != 1) { say("o4z: FAILED read ready\n"); return 1; }
    if (read(killed[0], &b, 1) != 1) { say("o4z: FAILED read killed\n"); return 1; }
    usleep(700000);   /* let the deferred reaper finish the killed task */
    _exit(0);         /* the kernel launcher releases group records here */
}
