#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>

static int hb_fd = -1;
static volatile int stop_hb = 0;

static void *heartbeat(void *arg) {
    (void)arg;
    while (!stop_hb) {
        char c = 'h';
        ssize_t n = write(hb_fd, &c, 1);
        (void)n;
        usleep(5000);
    }
    return NULL;
}

struct exec_arg { const char *self; int fd; };

static void *exec_thread(void *p) {
    struct exec_arg *a = (struct exec_arg *)p;
    char fdstr[16];
    snprintf(fdstr, sizeof(fdstr), "%d", a->fd);
    char *argv[] = { (char *)a->self, (char *)"afterB", fdstr, NULL };
    char *envp[] = { (char *)"PATH=/system/bin:/bin", NULL };
    execve(a->self, argv, envp);
    _exit(92);
    return NULL;
}

int main(int argc, char **argv) {
    const char *self = argv[0];
    if (argc >= 2) {
        /* every re-exec goes straight through a mode handler and leaves; this
           program never starts its test harness a second time. */
        if (strcmp(argv[1], "afterA") == 0 && argc >= 3) {
            int fd = atoi(argv[2]);
            char c = 'E';
            if (write(fd, &c, 1) != 1) _exit(93);
            usleep(400000);
            _exit(0);
        }
        if (strcmp(argv[1], "afterB") == 0) {
            usleep(50000);
            _exit(0);
        }
        if (strcmp(argv[1], "childB") == 0 && argc >= 3) {
            int fd = atoi(argv[2]);
            struct exec_arg a = { self, fd };
            pthread_t th;
            if (pthread_create(&th, NULL, exec_thread, &a) != 0) _exit(94);
            usleep(3000000);
            _exit(95);
        }
        if (strcmp(argv[1], "childA") == 0 && argc >= 3) {
            int fd = atoi(argv[2]);
            hb_fd = fd;
            pthread_t th;
            if (pthread_create(&th, NULL, heartbeat, NULL) != 0) _exit(96);
            usleep(50000);
            char fdstr[16];
            snprintf(fdstr, sizeof(fdstr), "%d", fd);
            char *av[] = { (char *)self, (char *)"afterA", fdstr, NULL };
            char *envp[] = { (char *)"PATH=/system/bin:/bin", NULL };
            execve(self, av, envp);
            _exit(97);
        }
        printf("exect: FAIL unknown mode %s\n", argv[1]);
        _exit(98);
    }

    int fails = 0;

    /* A: exec from the main thread while a sibling thread writes to a pipe */
    {
        int p[2];
        if (pipe(p) != 0) { printf("exect: FAIL pipeA errno=%d\n", errno); return 1; }
        pid_t pid = fork();
        if (pid == 0) {
            close(p[0]);
            dup2(p[1], 9);
            close(p[1]);
            setpgid(0, 0);
            char *av[] = { (char *)self, (char *)"childA", (char *)"9", NULL };
            char *envp[] = { (char *)"PATH=/system/bin:/bin", NULL };
            execve(self, av, envp);
            _exit(96);
        }
        close(p[1]);
        char buf[4096]; int n = 0, eof = 0;
        for (int i = 0; i < 150; i++) {
            struct pollfd pf = { .fd = p[0], .events = POLLIN };
            int r = poll(&pf, 1, 50);
            if (r < 0 && errno == EINTR) continue;
            if (r > 0) {
                ssize_t k = read(p[0], buf + n, (int)sizeof(buf) - n);
                if (k == 0) { eof = 1; break; }
                if (k > 0) n += (int)k;
            }
            if (n >= (int)sizeof(buf)) break;
        }
        close(p[0]);
        int st = 0;
        if (!eof) {
            printf("exect: FAIL execA no EOF\n"); fails++;
            kill(pid, SIGKILL); waitpid(pid, NULL, 0);
        } else {
            waitpid(pid, &st, 0);
            int pos = -1;
            for (int i = 0; i < n; i++) if (buf[i] == 'E') { pos = i; break; }
            int after = pos >= 0 ? n - pos - 1 : -1;
            if (pos < 0) { printf("exect: FAIL execA no marker n=%d\n", n); fails++; }
            else if (after != 0) { printf("exect: FAIL execA sibling still writing %d bytes after exec\n", after); fails++; }
            else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { printf("exect: FAIL execA status=0x%x\n", st); fails++; }
            else printf("exect: OK execA\n");
        }
    }

    /* B: exec from a secondary thread; the parent must see the exec'd image end */
    {
        int p[2];
        if (pipe(p) != 0) { printf("exect: FAIL pipeB errno=%d\n", errno); return 1; }
        pid_t pid = fork();
        if (pid == 0) {
            close(p[0]);
            dup2(p[1], 9);
            close(p[1]);
            setpgid(0, 0);
            char *av[] = { (char *)self, (char *)"childB", (char *)"9", NULL };
            char *envp[] = { (char *)"PATH=/system/bin:/bin", NULL };
            execve(self, av, envp);
            _exit(97);
        }
        close(p[1]); close(p[0]);
        int st = 0; pid_t w = 0; int ok = 0;
        for (int i = 0; i < 100; i++) {
            w = waitpid(pid, &st, WNOHANG);
            if (w == pid) { ok = 1; break; }
            usleep(10000);
        }
        if (!ok) {
            printf("exect: FAIL execB leader still alive after secondary thread exec\n"); fails++;
            kill(pid, SIGKILL); waitpid(pid, &st, 0);
        } else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            printf("exect: FAIL execB status=0x%x\n", st); fails++;
        } else printf("exect: OK execB\n");
    }

    if (fails) { printf("exect: FAILED %d\n", fails); return 1; }
    printf("exect: PASS\n");
    return 0;
}
