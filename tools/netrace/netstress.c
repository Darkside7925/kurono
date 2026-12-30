// netstress.c - many sockets while the kernel downloads: every byte checked. netstress PORT SECS
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
static int port; static time_t end;
static int ok_d, bad_d, fail_d, ok_u, bad_u, fail_u;
static unsigned char pat(long i) { return (unsigned char)(i * 7 + (i >> 11)); }
static int dial(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = { 10, 0 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) }; a.sin_addr.s_addr = inet_addr("10.0.2.2");
    if (connect(s, (void*)&a, sizeof a)) { close(s); return -1; }
    return s;
}
static void* down(void* x) {
    (void)x; unsigned char b[8192];
    while (time(0) < end) {
        int s = dial(); if (s < 0) { __atomic_add_fetch(&fail_d, 1, 5); usleep(100000); continue; }
        const char* q = "GET /p/524288 HTTP/1.0\r\n\r\n"; send(s, q, strlen(q), 0);
        long body = -1, bad = 0; int state = 0, n;
        while ((n = recv(s, b, sizeof b, 0)) > 0) for (int i = 0; i < n; i++) {
            if (body < 0) { state = (b[i] == "\r\n\r\n"[state]) ? state + 1 : (b[i] == '\r'); if (state == 4) body = 0; }
            else { if (b[i] != pat(body)) bad = 1; body++; }
        }
        if (body == 524288 && !bad) __atomic_add_fetch(&ok_d, 1, 5); else if (bad) __atomic_add_fetch(&bad_d, 1, 5); else __atomic_add_fetch(&fail_d, 1, 5);
        close(s);
    }
    return 0;
}
static void* up(void* x) {
    (void)x; static unsigned char d[1 << 20]; for (long i = 0; i < (long)sizeof d; i++) d[i] = pat(i);
    while (time(0) < end) {
        int s = dial(); if (s < 0) { fail_u++; usleep(100000); continue; }
        char q[100]; int m = snprintf(q, sizeof q, "POST /u HTTP/1.0\r\nContent-Length: %zu\r\n\r\n", sizeof d); send(s, q, m, 0);
        size_t o = 0; while (o < sizeof d) { ssize_t w = send(s, d + o, sizeof d - o, 0); if (w <= 0) break; o += w; }
        char r[200]; int got = 0, n; while (got < 199 && (n = recv(s, r + got, 199 - got, 0)) > 0) got += n; r[got] = 0;
        if (o == sizeof d && strstr(r, "\r\n\r\nOK")) ok_u++; else if (strstr(r, "BAD")) bad_u++; else fail_u++;
        close(s);
    }
    return 0;
}
static void* churn(void* x) {
    (void)x; while (time(0) < end) { int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_STREAM, 0); usleep(200); close(a); close(b); }
    return 0;
}
int main(int c, char** v) {
    if (c < 3) return 2;
    port = atoi(v[1]); end = time(0) + atoi(v[2]);
    pthread_t t[4]; pthread_create(&t[0], 0, down, 0); pthread_create(&t[1], 0, down, 0); pthread_create(&t[2], 0, up, 0); pthread_create(&t[3], 0, churn, 0);
    for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
    printf("netstress: down ok=%d bad=%d fail=%d up ok=%d bad=%d fail=%d %s\n", ok_d, bad_d, fail_d, ok_u, bad_u, fail_u,
           ok_d > 0 && ok_u > 0 && !bad_d && !fail_d && !bad_u && !fail_u ? "PASS" : "FAIL");
    return 0;
}
