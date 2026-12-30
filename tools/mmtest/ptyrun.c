// ptyrun TAG PAR RUNS MSEC cmd... : PAR copies at a time, each on its own pty, killed after MSEC.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static long now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void say(const char* s) { int f = open("/dev/kmsg", O_WRONLY); if (f >= 0) { (void)!write(f, s, strlen(s)); close(f); } fputs(s, stdout); fflush(stdout); }
struct job { pid_t p; int fd; long t0; int n, len, killed, eof; char b[60000]; };
static struct job j[16];
static int have(struct job* x, const char* w) { return memmem(x->b, x->len, w, strlen(w)) != 0; }
int main(int c, char** v) {
    const char* tag = v[1]; int par = atoi(v[2]), runs = atoi(v[3]), ms = atoi(v[4]); if (par > 16) par = 16;
    int started = 0, done = 0, ok = 0, dbl = 0, crash = 0, emf = 0, other = 0, ui = 0; char l[700];
    signal(SIGPIPE, SIG_IGN);
    while (done < runs) {
        for (int i = 0; i < par; i++) if (!j[i].p && started < runs) {
            struct winsize w = {40, 120, 0, 0}; int fd = -1;
            pid_t p = forkpty(&fd, 0, 0, &w);
            if (p == 0) { execvp(v[5], v + 5); _exit(126); }
            if (p < 0) { say("KT ptyrun forkpty failed\n"); usleep(200000); break; }
            fcntl(fd, F_SETFD, 1); fcntl(fd, F_SETFL, O_NONBLOCK);
            memset(&j[i], 0, sizeof(j[i])); j[i].p = p; j[i].fd = fd; j[i].t0 = now(); j[i].n = ++started;
        }
        struct pollfd pf[16]; int n = 0, m[16];
        for (int i = 0; i < par; i++) if (j[i].p && !j[i].eof) { pf[n].fd = j[i].fd; pf[n].events = POLLIN; m[n++] = i; }
        poll(pf, n, 20);
        for (int k = 0; k < n; k++) if (pf[k].revents) {
            struct job* x = &j[m[k]]; char t[4096]; int r = read(x->fd, t, sizeof(t));
            if (r > 0) { if (x->len + r > (int)sizeof(x->b)) { memmove(x->b, x->b + 20000, x->len - 20000); x->len -= 20000; } memcpy(x->b + x->len, t, r); x->len += r; }
            else if (r == 0 || errno != EAGAIN) x->eof = 1;
        }
        for (int i = 0; i < par; i++) if (j[i].p) {
            struct job* x = &j[i]; int st, r = waitpid(x->p, &st, WNOHANG);
            if (r == x->p) {
                int code = WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st); const char* why = "ok";
                char t[4096]; int rr; while ((rr = read(x->fd, t, sizeof(t))) > 0) if (x->len + rr <= (int)sizeof(x->b)) { memcpy(x->b + x->len, t, rr); x->len += rr; }
                if (have(x, "double free")) { dbl++; why = "DOUBLEFREE"; }
                else if (have(x, "has crashed") || have(x, "panic")) { crash++; why = "CRASH"; }
                else if (have(x, "out of file desc")) { emf++; why = "EMFILE"; }
                else if (x->killed || code == 0) ok++; else { other++; why = "OTHER"; }
                if (x->len > 2000) ui++;
                if (why[0] != 'o') {
                    int o = snprintf(l, sizeof(l), "KT RUN %s %d %s code=%d ms=%ld out: ", tag, x->n, why, code, now() - x->t0); int from = x->len > 450 ? x->len - 450 : 0;
                    for (int q = from; q < x->len && o < 690; q++) { unsigned char ch = x->b[q]; l[o++] = ch < 32 || ch > 126 ? ' ' : ch; } l[o++] = '\n'; l[o] = 0; say(l);
                }
                close(x->fd); x->p = 0; done++;
                if (done % 10 == 0 || done == runs) { snprintf(l, sizeof(l), "KT SUM %s done=%d ok=%d doublefree=%d crash=%d emfile=%d other=%d withui=%d\n", tag, done, ok, dbl, crash, emf, other, ui); say(l); }
            } else if (!x->killed && now() - x->t0 > ms) { kill(x->p, SIGTERM); x->killed = 1; }
            else if (x->killed && now() - x->t0 > ms + 3000) kill(x->p, SIGKILL);
        }
    }
    return 0;
}
