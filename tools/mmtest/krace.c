// krace: kill programs that sit inside a read and start the next one at once. with kurono.killrace=1
// the kernel holds each 4 KB read open for 4 ms, so the kill and the wait land inside it.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#define FS 65536
static const char* fn = "/tmp/krace.dat";
static void* rd(void* a) { (void)a; int f = open(fn, O_RDONLY); static __thread char b[4096]; for (;;) { if (read(f, b, 4096) <= 0) lseek(f, 0, SEEK_SET); } return 0; }
int main(int c, char** v) {
    int N = c > 1 ? atoi(v[1]) : 200, th = c > 2 ? atoi(v[2]) : 1, bad = 0, ff = 0; static char b[FS];
    for (int i = 0; i < FS / 4; i++) ((int*)b)[i] = i * 7 + 1;
    int f = open(fn, O_CREAT | O_TRUNC | O_WRONLY, 0644); if (write(f, b, FS) != FS) return 2; close(f);
    for (int n = 0; n < N; n++) {
        pid_t k = fork(); if (k < 0) { ff++; usleep(5000); continue; }
        if (k == 0) { pthread_t t; for (int i = 1; i < th; i++) pthread_create(&t, 0, rd, 0); rd(0); }
        usleep(2000 + (n * 733) % 6000);
        kill(k, SIGKILL); int st = 0; if (waitpid(k, &st, 0) != k || !WIFSIGNALED(st) || WTERMSIG(st) != 9) bad |= 1;
        if (kill(k, 0) == 0) bad |= 2;                       // waited for: must be gone
        pid_t w = fork(); if (w < 0) { ff++; continue; }     // takes the free record: its own reads must stay right
        if (w == 0) { int g = open(fn, O_RDONLY); static char r[4096]; for (int o = 0; o < FS; o += 4096) if (read(g, r, 4096) != 4096 || memcmp(r, b + o, 4096)) _exit(7); _exit(0); }
        if (waitpid(w, &st, 0) != w || st) bad |= 4;
    }
    printf("krace rounds=%d threads=%d bad=%d fork_failed=%d %s\n", N, th, bad, ff, bad ? "FAIL" : "PASS"); return bad != 0;
}
