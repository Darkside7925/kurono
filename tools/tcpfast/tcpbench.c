// tcpbench HOST PORT CMD... : run inside the guest. every byte is checked; results go to stdout.
//   ctl:QUERY        set the wire (netbox)          down:N        download N bytes
//   up:N             upload N bytes                 many:K:N      K connections at once, N bytes each way
//   log:TEXT         a line in the server's results
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char *host, *port;
static uint64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static uint8_t pat(uint64_t i) { uint32_t w = (uint32_t)(i >> 2) * 0x9E3779B1u; return (uint8_t)(w >> (8 * (i & 3))); }
static void fill(uint8_t *p, uint64_t off, int n) { for (int i = 0; i < n; i++) p[i] = pat(off + i); }

static int conn(void) {
    struct addrinfo h = {0}, *r;
    h.ai_socktype = SOCK_STREAM; h.ai_flags = AI_NUMERICHOST;
    if (getaddrinfo(host, port, &h, &r)) return -1;
    int s = socket(r->ai_family, SOCK_STREAM, 0);
    struct timeval tv = {30, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (s >= 0 && connect(s, r->ai_addr, r->ai_addrlen)) { close(s); s = -1; }
    freeaddrinfo(r);
    return s;
}
static int sendall(int s, const void *p, int n) {
    const char *c = p;
    while (n > 0) { int w = send(s, c, n, 0); if (w <= 0) return -1; c += w; n -= w; }
    return 0;
}
// reads the reply; body bytes go to check. returns body length, -1 on a failure, -2 on a wrong byte
static long reply(int s, uint8_t *buf, int cap, int verify, char *text, int tcap) {
    int have = 0, hdr = -1; long want = -1;
    while (hdr < 0) {
        int r = recv(s, buf + have, cap - 1 - have, 0);
        if (r <= 0) return -1;
        have += r; buf[have] = 0;
        char *e = strstr((char *)buf, "\r\n\r\n");
        if (e) hdr = e + 4 - (char *)buf;
    }
    char *cl = strstr((char *)buf, "Content-Length: ");
    if (cl) want = atol(cl + 16);
    long got = 0; int n = have - hdr; uint8_t *p = buf + hdr;
    for (;;) {
        if (n > 0) {
            if (verify) for (int i = 0; i < n; i++) if (p[i] != pat(got + i)) {
                printf("WRONG byte at %ld of %ld\n", got + i, want); return -2;
            }
            if (text) for (int i = 0; i < n && got + i < tcap - 1; i++) { text[got + i] = p[i]; text[got + i + 1] = 0; }
            got += n;
        }
        if (want >= 0 && got >= want) break;
        n = recv(s, buf, cap, 0); p = buf;
        if (n < 0) return -1;
        if (n == 0) break;
    }
    return want >= 0 && got != want ? -1 : got;
}
static long get(const char *path, int verify) {
    uint8_t *buf = malloc(65536);
    int s = conn(); long r = -1;
    if (s >= 0) {
        char q[512]; int l = snprintf(q, sizeof(q), "GET %s HTTP/1.0\r\n\r\n", path);
        if (!sendall(s, q, l)) r = reply(s, buf, 65536, verify, 0, 0);
        close(s);
    }
    free(buf);
    return r;
}
static long put(long n) {
    uint8_t *buf = malloc(65536);
    int s = conn(); long r = -1;
    if (s >= 0) {
        char q[128]; int l = snprintf(q, sizeof(q), "POST /u HTTP/1.0\r\nContent-Length: %ld\r\n\r\n", n);
        if (!sendall(s, q, l)) {
            long off = 0;
            while (off < n) {
                int k = n - off > 65536 ? 65536 : (int)(n - off);
                fill(buf, off, k);
                if (sendall(s, buf, k)) break;
                off += k;
            }
            char text[64] = {0};
            if (off == n && reply(s, buf, 65536, 0, text, sizeof(text)) > 0 && !strncmp(text, "OK", 2)) r = n;
        }
        close(s);
    }
    free(buf);
    return r;
}
static long many_n; static int many_bad;
static void *one(void *a) {
    long i = (long)a; char path[64];
    snprintf(path, sizeof(path), "/d/%ld", many_n);
    errno = 0;
    long r = get(path, 1);
    if (r != many_n) { __atomic_add_fetch(&many_bad, 1, __ATOMIC_SEQ_CST); printf("BAD get %ld: %ld errno %d\n", i, r, errno); }
    errno = 0;
    r = put(many_n + i);
    if (r != many_n + i) { __atomic_add_fetch(&many_bad, 1, __ATOMIC_SEQ_CST); printf("BAD put %ld: %ld errno %d\n", i, r, errno); }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    host = argv[1]; port = argv[2];
    setvbuf(stdout, 0, _IOLBF, 0);
    for (int a = 3; a < argc; a++) {
        const char *c = argv[a];
        char path[512];
        if (!strncmp(c, "ctl:", 4)) { snprintf(path, sizeof(path), "/ctl?%s", c + 4); if (get(path, 0) < 0) printf("%s FAILED\n", c); continue; }
        if (!strncmp(c, "log:", 4)) { snprintf(path, sizeof(path), "/log?%s", c + 4); get(path, 0); continue; }
        uint64_t t0;
        if (!strncmp(c, "sleep:", 6)) {
            get("/mark", 0); t0 = ms(); sleep(atoi(c + 6));
            snprintf(path, sizeof(path), "/res?idle,0,ok,%llu", (unsigned long long)(ms() - t0)); get(path, 0);
        } else if (!strncmp(c, "down:", 5)) {
            long n = atol(c + 5);
            get("/mark", 0);
            snprintf(path, sizeof(path), "/d/%ld", n);
            t0 = ms(); long r = get(path, 1); uint64_t d = ms() - t0;
            printf("down %ld %s %llu ms %llu KB/s\n", n, r == n ? "ok" : "BAD", (unsigned long long)d, (unsigned long long)(n * 1000ull / 1024 / (d ? d : 1)));
            snprintf(path, sizeof(path), "/res?down,%ld,%s,%llu", n, r == n ? "ok" : "BAD", (unsigned long long)d); get(path, 0);
        } else if (!strncmp(c, "up:", 3)) {
            long n = atol(c + 3);
            get("/mark", 0);
            t0 = ms(); long r = put(n); uint64_t d = ms() - t0;
            printf("up %ld %s %llu ms %llu KB/s\n", n, r == n ? "ok" : "BAD", (unsigned long long)d, (unsigned long long)(n * 1000ull / 1024 / (d ? d : 1)));
            snprintf(path, sizeof(path), "/res?up,%ld,%s,%llu", n, r == n ? "ok" : "BAD", (unsigned long long)d); get(path, 0);
        } else if (!strncmp(c, "many:", 5)) {
            int k = atoi(c + 5); const char *e = strchr(c + 5, ':'); many_n = e ? atol(e + 1) : 4096; many_bad = 0;
            pthread_t *th = calloc(k, sizeof(*th)); pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 65536);
            get("/mark", 0);
            t0 = ms(); int made = 0;
            for (long i = 0; i < k; i++) if (!pthread_create(&th[i], &at, one, (void *)i)) made++; else break;
            for (int i = 0; i < made; i++) pthread_join(th[i], 0);
            uint64_t d = ms() - t0;
            printf("many %d of %d x %ld bad %d %llu ms\n", made, k, many_n, many_bad, (unsigned long long)d);
            snprintf(path, sizeof(path), "/res?many%d,%ld,%s%d,%llu", k, many_n, many_bad || made != k ? "BAD" : "ok", many_bad, (unsigned long long)d); get(path, 0);
            free(th);
        }
    }
    return 0;
}
