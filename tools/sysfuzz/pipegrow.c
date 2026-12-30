// pipes that grow to 1 MB and go, while others make sockets: a slot that is used again must not keep the size of
// the last one. every byte is checked. a pipe grows when its writer waits for room, so each has a writer.
//   musl-gcc -O1 -static -o pipegrow pipegrow.c && ./pipegrow SECONDS
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
enum { N = 6, BIG = 640 * 1024 };
static volatile unsigned* sh;                    // wrong bytes, rounds, grown
static unsigned char ref[4096];
static void* fill(void* p) { const int fd = *(int*)p; for (int n = 0; n < BIG; ) { ssize_t r = write(fd, ref, sizeof ref); if (r <= 0) return (void*)1; n += (int)r; } return 0; }
static void drain(int fd, int n) {
    unsigned char b[4096]; int at = 0;
    while (n > 0) {
        ssize_t r = read(fd, b, n < 4096 ? (size_t)n : 4096);
        if (r <= 0) { sh[0]++; return; }
        for (ssize_t i = 0; i < r; i++) if (b[i] != ref[(at + i) % 4096]) { sh[0]++; return; }
        at += (int)r; n -= (int)r;
    }
}
int main(int c, char** v) {
    const time_t end = time(0) + (c > 1 ? atoi(v[1]) : 15);
    sh = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 4096; i++) ref[i] = (unsigned char)(i * 31 + (i >> 5));
    pid_t k[4];
    for (int id = 0; id < 4; id++) if (!(k[id] = fork())) {
        while (time(0) < end && !sh[0]) {
            int p[N][2]; pthread_t t[N];
            for (int i = 0; i < N; i++) if (id & 1 ? socketpair(AF_UNIX, SOCK_STREAM, 0, p[i]) : pipe(p[i])) _exit(2);
            if (!(id & 1)) {
                for (int i = 0; i < N; i++) if (pthread_create(&t[i], 0, fill, &p[i][1])) _exit(3);
                for (int i = 0; i < N; i++) {
                    int have = 0;
                    for (int w = 0; w < 200 && have <= 70000; w++) { usleep(1000); ioctl(p[i][0], FIONREAD, &have); }
                    if (have > 70000) __atomic_fetch_add(&sh[2], 1, __ATOMIC_SEQ_CST);
                    drain(p[i][0], BIG); pthread_join(t[i], 0);
                }
            }
            // small steps all the way round the ring: with a wrong size they go behind the buffer
            for (int i = 0; i < N; i++) for (int s = 0; s < 40; s++) { for (int j = 0; j < 2; j++) if (write(p[i][1], ref, 4096) != 4096) sh[0]++; drain(p[i][0], 8192); }
            for (int i = 0; i < N; i++) { close(p[i][0]); close(p[i][1]); }
            __atomic_fetch_add(&sh[1], 1, __ATOMIC_SEQ_CST);
        }
        _exit(0);
    }
    int died = 0, st;
    for (int i = 0; i < 4; i++) if (waitpid(k[i], &st, 0) != k[i] || st) died++;
    printf("pipegrow %s %u rounds, %u pipes grew, %u wrong, %d died\n", !sh[0] && !died && sh[2] ? "PASS" : "FAILED", sh[1], sh[2], sh[0], died);
    return 0;
}
