// pulsefuzz - hostile client test for the PulseAudio-native server.
// kurono.pulsefuzz=1: every command with empty/cut args and fake proplist
// lengths, 5000 seeded random packets on four clients at once, cross-client
// stream isolation, then a normal playback stream must still play.
#define _GNU_SOURCE
#include "only_kurono.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#define SOCK_PATH "/system/run/user/1000/pulse/native"
enum { C_AUTH = 8, C_SET_NAME = 9, C_CREATE = 3, C_DELETE = 4, C_DRAIN = 12,
       C_LATENCY = 14, C_CORK = 41 };

static int failures;
static void fail(const char *what) {
    failures++;
    fprintf(stderr, "[pulsefuzz] FAIL %s (errno=%d)\n", what, errno);
    fflush(stderr);
}
static void be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static uint32_t rbe32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static uint64_t rbe64(const uint8_t *p) {
    return ((uint64_t)rbe32(p) << 32) | (uint64_t)rbe32(p + 4);
}
static void tag_u32(uint8_t *b, int *p, uint32_t v) {
    b[(*p)++] = 'L'; be32(b + *p, v); *p += 4;
}
static void tag_str(uint8_t *b, int *p, const char *s) {
    b[(*p)++] = 't'; int n = (int)strlen(s);
    memcpy(b + *p, s, (size_t)n + 1); *p += n + 1;
}
static void tag_null(uint8_t *b, int *p) { b[(*p)++] = 'N'; }
static void tag_spec(uint8_t *b, int *p, uint8_t fmt, uint8_t ch, uint32_t rate) {
    b[(*p)++] = 'a'; b[(*p)++] = fmt; b[(*p)++] = ch;
    be32(b + *p, rate); *p += 4;
}
static void tag_cmap_mono(uint8_t *b, int *p) {
    b[(*p)++] = 'm'; b[(*p)++] = 1; b[(*p)++] = 0;
}
static void tag_cvolume_mono(uint8_t *b, int *p) {
    b[(*p)++] = 'v'; b[(*p)++] = 1; be32(b + *p, 0x10000u); *p += 4;
}
static int send_pkt(int fd, uint32_t channel, const uint8_t *pl, int len) {
    uint8_t hdr[20];
    be32(hdr + 0, (uint32_t)len);
    be32(hdr + 4, channel);
    be32(hdr + 8, 0); be32(hdr + 12, 0); be32(hdr + 16, 0);
    int off = 0;
    while (off < 20) {
        ssize_t n = write(fd, hdr + off, (size_t)(20 - off));
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) return -1;
        off += (int)n;
    }
    off = 0;
    while (off < len) {
        ssize_t n = write(fd, pl + off, (size_t)(len - off));
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) return -1;
        off += (int)n;
    }
    return 0;
}

struct Conn {
    int fd;
    uint32_t tag;
    uint8_t rx[70000];
    int rxlen;
};

static int conn_open(struct Conn *c) {
    memset(c, 0, sizeof(*c));
    c->tag = 1;
    c->fd = -1;
    for (int t = 0; t < 60; t++) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strcpy(sa.sun_path, SOCK_PATH);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) { c->fd = fd; return 0; }
        close(fd);
        usleep(50000);
    }
    return -1;
}
static void conn_close(struct Conn *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->rxlen = 0;
}
static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int conn_next(struct Conn *c, int timeout_ms, uint8_t *payload, int cap,
                     int *outlen, uint32_t *outchan) {
    int64_t end = now_ms() + timeout_ms;
    for (;;) {
        if (c->rxlen >= 20) {
            uint32_t plen = rbe32(c->rx);
            if (plen > sizeof(c->rx) - 20) return -2;
            if (c->rxlen >= (int)(20 + plen)) {
                *outchan = rbe32(c->rx + 4);
                int n = (int)plen;
                if (outlen) *outlen = n;
                if (payload && cap > 0) {
                    int cp = n < cap ? n : cap;
                    memcpy(payload, c->rx + 20, (size_t)cp);
                }
                memmove(c->rx, c->rx + 20 + plen, (size_t)(c->rxlen - 20 - (int)plen));
                c->rxlen -= 20 + (int)plen;
                return 0;
            }
        }
        int64_t rem = end - now_ms();
        if (rem <= 0) return -1;
        struct pollfd p = { c->fd, POLLIN, 0 };
        int pr = poll(&p, 1, (int)rem);
        if (pr <= 0) { if (pr < 0 && errno == EINTR) continue; return -1; }
        if (c->rxlen >= (int)sizeof(c->rx)) return -2;
        ssize_t n = read(c->fd, c->rx + c->rxlen, sizeof(c->rx) - (size_t)c->rxlen);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; return -2; }
        c->rxlen += (int)n;
    }
}
static int send_cmd(struct Conn *c, uint32_t cmd, const uint8_t *args, int alen,
                    uint32_t tag, uint32_t channel) {
    uint8_t pl[4096];
    if (alen > 4000) return -1;
    int p = 0;
    tag_u32(pl, &p, cmd);
    tag_u32(pl, &p, tag);
    if (alen > 0) { memcpy(pl + p, args, (size_t)alen); p += alen; }
    return send_pkt(c->fd, channel, pl, p);
}
static void drain(struct Conn *c) {
    uint8_t b[4096];
    for (;;) {
        ssize_t n = recv(c->fd, b, sizeof(b), MSG_DONTWAIT);
        if (n <= 0) break;
    }
    c->rxlen = 0;
}
static int wait_reply(struct Conn *c, uint32_t tag, uint8_t *out, int *outlen) {
    uint8_t pay[4096];
    int64_t end = now_ms() + 5000;
    while (now_ms() < end) {
        int pl = 0; uint32_t ch = 0;
        int r = conn_next(c, (int)(end - now_ms()), pay, sizeof(pay), &pl, &ch);
        if (r < 0) return -1;
        if (ch != 0xFFFFFFFFu || pl < 10 || pay[0] != 'L' || pay[5] != 'L') continue;
        uint32_t cmd = rbe32(pay + 1), t = rbe32(pay + 6);
        if (t != tag || (cmd != 0 && cmd != 2)) continue;
        if (out && outlen) {
            int cp = pl < *outlen ? pl : *outlen;
            memcpy(out, pay, (size_t)cp);
            *outlen = cp;
        }
        return (int)cmd;
    }
    return -1;
}
static int conn_auth(struct Conn *c, uint32_t version) {
    uint8_t a[8]; int ap = 0;
    tag_u32(a, &ap, version);
    uint32_t t = c->tag++;
    if (send_cmd(c, C_AUTH, a, ap, t, 0xFFFFFFFFu) < 0) return -1;
    uint8_t rep[64]; int rl = (int)sizeof(rep);
    int cmd = wait_reply(c, t, rep, &rl);
    return cmd == 2 ? 0 : -1;
}

static int make_create_args(uint8_t *a, uint32_t tlength, uint32_t minreq, uint32_t prebuf) {
    int p = 0;
    tag_spec(a, &p, 3, 1, 48000);
    tag_cmap_mono(a, &p);
    tag_u32(a, &p, 0xFFFFFFFFu);
    tag_null(a, &p);
    tag_u32(a, &p, 0xFFFFFFFFu);
    a[p++] = '0';
    tag_u32(a, &p, tlength);
    tag_u32(a, &p, prebuf);
    tag_u32(a, &p, minreq);
    tag_u32(a, &p, 0);
    tag_cvolume_mono(a, &p);
    return p;
}
static int make_proplist_args(uint8_t *a, int key_app) {
    int p = 0;
    a[p++] = 'P';
    tag_str(a, &p, key_app ? "application.name" : "app.x");
    tag_u32(a, &p, 5);
    a[p++] = 'x';
    be32(a + p, 5); p += 4;
    memcpy(a + p, "hello", 5); p += 5;
    tag_null(a, &p);
    return p;
}
static int make_bad_proplist(uint8_t *a, uint32_t lenval, int key_app) {
    int p = 0;
    a[p++] = 'P';
    tag_str(a, &p, key_app ? "application.name" : "x");
    tag_u32(a, &p, lenval);
    a[p++] = 'x';
    be32(a + p, lenval); p += 4;
    return p;
}
static int make_sample_args(uint32_t cmd, uint8_t *a, int cap) {
    (void)cap;
    int p = 0;
    switch (cmd) {
        case C_AUTH: tag_u32(a, &p, 35); break;
        case C_SET_NAME: p = make_proplist_args(a, 1); break;
        case C_CREATE: p = make_create_args(a, 4096, 1024, 2048); break;
        case C_DELETE: case C_DRAIN: case C_CORK:
        case 42: case 43: case 46: tag_u32(a, &p, 1); break;
        case C_LATENCY:
            tag_u32(a, &p, 1);
            a[p++] = 'T'; be32(a + p, 0); p += 4; be32(a + p, 0); p += 4;
            break;
        case 35: tag_u32(a, &p, 0); break;
        default:
            tag_u32(a, &p, 0);
            tag_u32(a, &p, 0xFFFFFFFFu);
            break;
    }
    return p;
}

static const uint32_t kcmds[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 13, 14, 20, 21, 22, 23, 24,
    27, 28, 29, 30, 31, 32, 35, 41, 42, 43, 46, 61, 88, 89
};
static const uint32_t kpl_lengths[4] = { 0u, 0x7fffffffu, 0x80000000u, 0xffffffffu };

struct Rng { uint32_t x; };
static uint32_t rnd(struct Rng *r) {
    uint32_t x = r->x;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    r->x = x;
    return x;
}
static void fuzz_client(int idx, int nclients) {
    struct Conn c;
    if (conn_open(&c) < 0) { fail("connect"); _exit(1); }
    if (conn_auth(&c, 35) < 0) { fail("auth"); _exit(1); }
    uint8_t args[512];
    for (unsigned ci = 0; ci < sizeof(kcmds) / sizeof(kcmds[0]); ci++) {
        uint32_t cmd = kcmds[ci];
        uint32_t tag = c.tag++;
        if (send_cmd(&c, cmd, NULL, 0, tag, 0xFFFFFFFFu) < 0) fail("empty send");
        drain(&c);
        int alen = make_sample_args(cmd, args, (int)sizeof(args));
        for (int cut = 0; cut <= alen; cut++) {
            tag = c.tag++;
            if (send_cmd(&c, cmd, args, cut, tag, 0xFFFFFFFFu) < 0) fail("cut send");
            if ((cut & 7) == 7) drain(&c);
        }
        drain(&c);
        for (int ki = 0; ki < 4; ki++) {
            int bl = make_bad_proplist(args, kpl_lengths[ki], ki & 1);
            tag = c.tag++;
            if (send_cmd(&c, cmd, args, bl, tag, 0xFFFFFFFFu) < 0) fail("pl send");
        }
        drain(&c);
    }
    struct Rng r = { 0x9e3779b9u ^ (uint32_t)(idx + 1) * 0x85ebca6bu };
    int total = 5000 / nclients + (idx < (5000 % nclients) ? 1 : 0);
    for (int k = 0; k < total; k++) {
        uint8_t pay[512];
        int len;
        if ((rnd(&r) % 100) < 70) {
            uint32_t cmd = ((rnd(&r) % 4) == 0) ? (rnd(&r) % 96) : kcmds[rnd(&r) % (sizeof(kcmds) / sizeof(kcmds[0]))];
            len = 0;
            tag_u32(pay, &len, cmd);
            tag_u32(pay, &len, rnd(&r));
            int al = (int)(rnd(&r) % 300u);
            for (int j = 0; j < al && len < (int)sizeof(pay); j++) pay[len++] = (uint8_t)rnd(&r);
        } else {
            len = (int)(rnd(&r) % 320u);
            for (int j = 0; j < len; j++) pay[j] = (uint8_t)rnd(&r);
        }
        uint32_t chan = 0xFFFFFFFFu;
        if ((rnd(&r) % 5) == 0) chan = rnd(&r) % 8u;
        if (send_pkt(c.fd, chan, pay, len) < 0) fail("random send");
        if ((k & 15) == 15) drain(&c);
    }
    drain(&c);
    conn_close(&c);
    fprintf(stderr, "[pulsefuzz] client %d done randoms=%d\n", idx, total);
    fflush(stderr);
    _exit(failures ? 1 : 0);
}

static int get_latency(struct Conn *c, uint32_t ch, uint64_t *write_idx, int *is_error) {
    uint8_t a[16]; int p = 0;
    tag_u32(a, &p, ch);
    a[p++] = 'T'; be32(a + p, 0); p += 4; be32(a + p, 0); p += 4;
    uint32_t t = c->tag++;
    if (send_cmd(c, C_LATENCY, a, p, t, 0xFFFFFFFFu) < 0) return -1;
    uint8_t rep[256]; int rl = (int)sizeof(rep);
    int cmd = wait_reply(c, t, rep, &rl);
    if (cmd < 0) return -1;
    if (is_error) *is_error = (cmd == 0);
    if (cmd == 2 && rl >= 56 && write_idx) *write_idx = rbe64(rep + 48);
    return 0;
}

static int cross_client_test(void) {
    struct Conn v, a;
    if (conn_open(&v) < 0 || conn_auth(&v, 35) < 0) { fail("cross victim conn"); return -1; }
    if (conn_open(&a) < 0 || conn_auth(&a, 35) < 0) { fail("cross attacker conn"); conn_close(&v); return -1; }
    uint8_t ca[256];
    int cl = make_create_args(ca, 4096, 1024, 2048);
    uint32_t vt = v.tag++;
    if (send_cmd(&v, C_CREATE, ca, cl, vt, 0xFFFFFFFFu) < 0) { fail("cross create send"); goto out; }
    uint8_t rep[256]; int rl = (int)sizeof(rep);
    if (wait_reply(&v, vt, rep, &rl) != 2 || rl < 25) { fail("cross create reply"); goto out; }
    uint32_t chan = rbe32(rep + 11);
    uint64_t w0 = 0, w1 = 0;
    int err = 0;
    if (get_latency(&v, chan, &w0, &err) < 0 || err) { fail("victim latency before"); goto out; }
    if (get_latency(&a, chan, NULL, &err) < 0) { fail("attacker latency send"); goto out; }
    if (!err) { fail("attacker got another client's stream"); goto out; }
    uint8_t audio[4000];
    memset(audio, 0x5a, sizeof(audio));
    if (send_pkt(a.fd, chan, audio, (int)sizeof(audio)) < 0) { fail("attacker audio send"); goto out; }
    drain(&a);
    if (get_latency(&v, chan, &w1, &err) < 0 || err) { fail("victim latency after"); goto out; }
    if (w0 != 0 || w1 != 0) { fail("attacker audio changed victim stream"); goto out; }
    fprintf(stderr, "[pulsefuzz] cross-client isolation ok ch=%u\n", chan);
out:
    conn_close(&a);
    conn_close(&v);
    return failures ? -1 : 0;
}

static int attr_bound_test(void) {
    struct Conn c;
    if (conn_open(&c) < 0 || conn_auth(&c, 35) < 0) { fail("attr conn"); return -1; }
    uint8_t ca[256]; int p = 0;
    tag_spec(ca, &p, 3, 1, 48000);
    tag_cmap_mono(ca, &p);
    tag_u32(ca, &p, 0xFFFFFFFFu);
    tag_null(ca, &p);
    tag_u32(ca, &p, 0x7FFFFFFFu);
    ca[p++] = '0';
    tag_u32(ca, &p, 0x7FFFFFFFu);
    tag_u32(ca, &p, 0x7FFFFFFFu);
    tag_u32(ca, &p, 0x7FFFFFFFu);
    tag_u32(ca, &p, 0);
    tag_cvolume_mono(ca, &p);
    uint32_t t = c.tag++;
    if (send_cmd(&c, C_CREATE, ca, p, t, 0xFFFFFFFFu) < 0) { fail("attr send"); conn_close(&c); return -1; }
    uint8_t rep[256]; int rl = (int)sizeof(rep);
    if (wait_reply(&c, t, rep, &rl) != 2 || rl < 56) { fail("attr reply"); conn_close(&c); return -1; }
    uint32_t maxlen = rbe32(rep + 26), tlen = rbe32(rep + 31), prebuf = rbe32(rep + 36), minreq = rbe32(rep + 41);
    const uint32_t lim = 16u << 20;
    if (!maxlen || maxlen > lim || !tlen || tlen > lim || prebuf > lim || !minreq || minreq > lim || minreq > tlen) {
        failures++;
        fprintf(stderr, "[pulsefuzz] FAIL attr bounds max=%u t=%u pre=%u min=%u\n", maxlen, tlen, prebuf, minreq);
    } else {
        fprintf(stderr, "[pulsefuzz] attr bounds ok max=%u t=%u min=%u\n", maxlen, tlen, minreq);
    }
    conn_close(&c);
    return failures ? -1 : 0;
}

static int normal_playback(void) {
    struct Conn c;
    if (conn_open(&c) < 0 || conn_auth(&c, 35) < 0) { fail("playback conn"); return -1; }
    uint8_t ca[256];
    int cl = make_create_args(ca, 4096, 1024, 2048);
    uint32_t t = c.tag++;
    if (send_cmd(&c, C_CREATE, ca, cl, t, 0xFFFFFFFFu) < 0) { fail("playback create send"); conn_close(&c); return -1; }
    uint8_t rep[256]; int rl = (int)sizeof(rep);
    if (wait_reply(&c, t, rep, &rl) != 2 || rl < 25) { fail("playback create reply"); conn_close(&c); return -1; }
    uint32_t chan = rbe32(rep + 11);
    uint64_t want = rbe32(rep + 21), sent = 0, total = 48000ull * 2 * 3;
    uint64_t reqs = 0;
    int idle = 0;
    while (sent < total) {
        while (want > 0 && sent < total) {
            uint32_t chunk = want > 4096 ? 4096 : (uint32_t)want;
            if (chunk > total - sent) chunk = (uint32_t)(total - sent);
            chunk &= ~1u;
            if (!chunk) break;
            uint8_t pkt[4096];
            for (uint32_t i = 0; i < chunk; i += 2) { pkt[i] = 0; pkt[i + 1] = 0x20; }
            if (send_pkt(c.fd, chan, pkt, (int)chunk) < 0) { fail("playback data send"); conn_close(&c); return -1; }
            sent += chunk; want -= chunk;
        }
        int pl = 0; uint32_t pch = 0;
        uint8_t pay[1024];
        int r = conn_next(&c, 1000, pay, (int)sizeof(pay), &pl, &pch);
        if (r < 0) {
            if (++idle >= 4) break;
            continue;
        }
        idle = 0;
        if (pch == 0xFFFFFFFFu && pl >= 20 && pay[0] == 'L' && rbe32(pay + 1) == 61) {
            want += rbe32(pay + 16);
            reqs++;
        }
    }
    fprintf(stderr, "[pulsefuzz] playback sent=%llu reqs=%llu\n",
            (unsigned long long)sent, (unsigned long long)reqs);
    if (sent < total || reqs < 4) fail("normal playback after fuzz");
    conn_close(&c);
    return failures ? -1 : 0;
}

int main(int argc, char **argv) {
    if (!only_kurono("pulsefuzz")) return 2;
    (void)argc; (void)argv;
    alarm(240);
    fprintf(stderr, "[pulsefuzz] start\n"); fflush(stderr);
    int nc = 4;
    pid_t kids[4];
    for (int i = 0; i < nc; i++) {
        pid_t p = fork();
        if (p == 0) fuzz_client(i, nc);
        if (p < 0) { fail("fork"); kids[i] = -1; }
        else kids[i] = p;
    }
    for (int i = 0; i < nc; i++) {
        if (kids[i] <= 0) continue;
        int st = 0;
        if (waitpid(kids[i], &st, 0) < 0) fail("waitpid");
        else if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) fail("fuzz client failed");
    }
    // malformed framing: oversize length and a cut header; the server must
    // drop only those connections and keep serving.
    {
        struct Conn c;
        if (conn_open(&c) == 0) {
            uint8_t hdr[20]; memset(hdr, 0, sizeof(hdr));
            be32(hdr + 0, 0xFFFFFFFFu); be32(hdr + 4, 0xFFFFFFFFu);
            (void)!write(c.fd, hdr, sizeof(hdr));
            usleep(50000);
            conn_close(&c);
        }
        if (conn_open(&c) == 0) {
            uint8_t half[9]; memset(half, 0x41, sizeof(half));
            (void)!write(c.fd, half, sizeof(half));
            usleep(50000);
            conn_close(&c);
        }
    }
    cross_client_test();
    attr_bound_test();
    normal_playback();
    if (failures) {
        fprintf(stderr, "PULSEFUZZ: FAIL (%d)\n", failures);
        return 1;
    }
    fprintf(stderr, "PULSEFUZZ: PASS\n");
    return 0;
}
