// dbusfuzz - hostile D-Bus session bus client test.
// kurono.dbusfuzz=1: broken sizes/headers/signatures, huge arrays and strings,
// names that come and go, a client that never reads, many clients, seeded
// random messages, then a normal client must still get Hello + replies.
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

#define BUS_PATH "/system/run/user/1000/bus"

static int failures;
static void fail(const char *what) {
    failures++;
    fprintf(stderr, "[dbusfuzz] FAIL %s (errno=%d)\n", what, errno);
    fflush(stderr);
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static int align8(int p) { return (p + 7) & ~7; }

struct DB {
    int fd;
    uint32_t serial;
    uint8_t rx[65536];
    int rxlen;
};

static int write_all(int fd, const void *buf, int len) {
    const uint8_t *p = (const uint8_t *)buf;
    int off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, (size_t)(len - off));
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; return -1; }
        off += (int)n;
    }
    return 0;
}
static int conn_retry(void) {
    for (int t = 0; t < 120; t++) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        struct sockaddr_un a;
        memset(&a, 0, sizeof(a));
        a.sun_family = AF_UNIX;
        strcpy(a.sun_path, BUS_PATH);
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) return fd;
        close(fd);
        usleep(25000);
    }
    return -1;
}
static int auth_send(int fd, const char *blob, int n) {
    return write_all(fd, blob, n);
}
static int open_auth(void) {
    int fd = conn_retry();
    if (fd < 0) return -1;
    static const char auth[] = "\0AUTH EXTERNAL 31303030\r\nBEGIN\r\n";
    if (auth_send(fd, auth, (int)sizeof(auth) - 1) < 0) { close(fd); return -1; }
    usleep(3000);
    // drain the OK <guid> line so message parsers start at a D-Bus header.
    uint8_t tmp[256];
    for (;;) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), MSG_DONTWAIT);
        if (n <= 0) break;
    }
    return fd;
}
static int open_db(struct DB *d) {
    memset(d, 0, sizeof(*d));
    d->fd = open_auth();
    d->serial = 1;
    return d->fd < 0 ? -1 : 0;
}

// one header field appended at d->p (aligned 8); returns new p.
static int field_str(uint8_t *b, int p, uint8_t code, char type, const char *s, int slen) {
    p = align8(p);
    b[p++] = code;
    b[p++] = 1;
    b[p++] = (uint8_t)type;
    b[p++] = 0;
    if (type == 'g') {
        b[p++] = (uint8_t)slen;
        for (int i = 0; i < slen; i++) b[p++] = (uint8_t)s[i];
        b[p++] = 0;
    } else {
        wr32(b + p, (uint32_t)slen); p += 4;
        for (int i = 0; i < slen; i++) b[p++] = (uint8_t)s[i];
        b[p++] = 0;
    }
    return p;
}
static int field_u32(uint8_t *b, int p, uint8_t code, uint32_t v) {
    p = align8(p);
    b[p++] = code; b[p++] = 1; b[p++] = (uint8_t)'u'; b[p++] = 0;
    wr32(b + p, v); p += 4;
    return p;
}
static int body_str(uint8_t *b, int p, const char *s, int slen) {
    p = (p + 3) & ~3;
    wr32(b + p, (uint32_t)slen); p += 4;
    for (int i = 0; i < slen; i++) b[p++] = (uint8_t)s[i];
    b[p++] = 0;
    return p;
}
// build a complete method call or signal (fields overridable). returns total len.
static int build_msg(uint8_t *b, int cap, uint8_t type, uint8_t flags, uint32_t serial,
                     const char *path, const char *iface, const char *member,
                     const char *dest, const char *sig, uint32_t body_len,
                     const uint8_t *body, int body_copy, const char *err_name) {
    int zcap = cap < 16384 ? cap : 16384;
    memset(b, 0, (size_t)zcap);
    b[0] = 'l'; b[1] = type; b[2] = flags; b[3] = 1;
    wr32(b + 4, body_len);
    wr32(b + 8, serial);
    int p = 16;
    if (path)   p = field_str(b, p, 1, 'o', path, (int)strlen(path));
    if (iface)  p = field_str(b, p, 2, 's', iface, (int)strlen(iface));
    if (member) p = field_str(b, p, 3, 's', member, (int)strlen(member));
    if (err_name) p = field_str(b, p, 4, 's', err_name, (int)strlen(err_name));
    if (dest)   p = field_str(b, p, 6, 's', dest, (int)strlen(dest));
    if (sig)    p = field_str(b, p, 8, 'g', sig, (int)strlen(sig));
    wr32(b + 12, (uint32_t)(p - 16));
    int boff = align8(p);
    int n = body_len < (uint32_t)body_copy ? (int)body_len : body_copy;
    if (n > 0 && body) memcpy(b + boff, body, (size_t)n);
    return boff + (int)body_len;
}
static int send_msg(struct DB *d, const uint8_t *m, int len) {
    return write_all(d->fd, m, len);
}
static int call(struct DB *d, const char *path, const char *iface, const char *member,
                const char *dest, const char *sig, const uint8_t *body, int blen,
                uint8_t *rb, int *rblen, int rcap, int timeout_ms, uint8_t *rtype, uint32_t *rserial) {
    uint8_t m[16384];
    uint32_t s = d->serial++;
    int n = build_msg(m, (int)sizeof(m), 1, 0, s, path, iface, member, dest, sig,
                      (uint32_t)blen, body, blen, NULL);
    if (send_msg(d, m, n) < 0) return -1;
    int64_t end = (int64_t)(time(NULL)) * 1000 + timeout_ms;
    (void)end;
    for (int waited = 0; waited < timeout_ms; waited += 20) {
        if (d->rxlen >= 8) {
            int off = 0;
            while (d->rxlen - off >= 16) {
                uint32_t bl = rd32(d->rx + off + 4);
                uint32_t fl = rd32(d->rx + off + 12);
                if (bl > (1u << 27) || fl > (1u << 26)) { d->rxlen = 0; return -1; }
                int total = align8(16 + (int)fl) + (int)bl;
                if (d->rxlen - off < total) break;
                uint8_t ty = d->rx[off + 1];
                uint32_t ser = rd32(d->rx + off + 8);
                // parse header fields for reply_serial (code 5, u32)
                int p = 16, fend = 16 + (int)fl;
                uint32_t reply_to = 0;
                while (p < fend) {
                    int q = align8(p);
                    if (q + 4 > fend) break;
                    uint8_t code = d->rx[off + q];
                    char tt = (char)d->rx[off + q + 2];
                    q += 4;
                    if (tt == 's' || tt == 'o') {
                        uint32_t l = rd32(d->rx + off + q); q += 4 + (int)l + 1;
                    } else if (tt == 'g') {
                        uint32_t l = d->rx[off + q]; q += 1 + (int)l + 1;
                    } else if (tt == 'u' || tt == 'i' || tt == 'b') {
                        if (code == 5) reply_to = rd32(d->rx + off + q);
                        q += 4;
                    } else break;
                    p = align8(q);
                }
                if ((ty == 2 || ty == 3) && reply_to == s) {
                    if (rtype) *rtype = ty;
                    if (rserial) *rserial = ser;
                    int boff = align8(fend);
                    int copy = (int)bl < rcap ? (int)bl : rcap;
                    if (rb && copy > 0) memcpy(rb, d->rx + off + boff, (size_t)copy);
                    if (rblen) *rblen = copy;
                    int rem = d->rxlen - (off + total);
                    memmove(d->rx, d->rx + off + total, (size_t)rem);
                    d->rxlen = rem;
                    return 0;
                }
                off += total;
            }
        }
        struct pollfd pfd = { d->fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 20);
        if (pr < 0) return -1;
        if (pr > 0) {
            if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) return -1;
            while (d->rxlen < (int)sizeof(d->rx)) {
                ssize_t n = recv(d->fd, d->rx + d->rxlen, sizeof(d->rx) - (size_t)d->rxlen, MSG_DONTWAIT);
                if (n <= 0) break;
                d->rxlen += (int)n;
            }
        }
    }
    return -1;
}

static int normal_hello(struct DB *d, char *unique, int cap) {
    uint8_t body[16]; int bl = 0;
    uint8_t rb[512]; int rl = 0; uint8_t ty = 0;
    if (open_db(d) < 0) return -1;
    if (call(d, "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello", "org.freedesktop.DBus",
             NULL, body, bl, rb, &rl, sizeof(rb), 3000, &ty, NULL) < 0) return -1;
    if (ty != 2 || rl < 4) return -1;
    uint32_t sl = rd32(rb);
    if (sl >= (uint32_t)cap) sl = (uint32_t)cap - 1;
    if ((int)(4 + sl) > rl) sl = (uint32_t)(rl - 4);
    memcpy(unique, rb + 4, sl); unique[sl] = 0;
    return 0;
}
static int normal_ping(void) {
    struct DB d; char name[64];
    if (normal_hello(&d, name, (int)sizeof(name)) < 0) { close(d.fd); return -1; }
    uint8_t rb[128]; int rl = 0; uint8_t ty = 0;
    int r = call(&d, "/org/freedesktop/DBus", "org.freedesktop.DBus.Peer", "Ping", "org.freedesktop.DBus",
                 NULL, NULL, 0, rb, &rl, (int)sizeof(rb), 2500, &ty, NULL);
    close(d.fd);
    return r == 0 && ty == 2 ? 0 : -1;
}

static void auth_attacks(void) {
    static const char *blobs[] = {
        "AUTH\r\n",
        "AUTH EXTERNAL\r\nBEGIN\r\n",
        "AUTH EXTERNAL bad\r\nBEGIN\r\n",
        "BEGIN\r\n",
        "\0AUTH EXTERNAL 1\r\nBEGIN\r\n",
        "\0AUTH\r\nAUTH EXTERNAL 1\r\nBEGIN\r\n",
    };
    for (size_t i = 0; i < sizeof(blobs) / sizeof(blobs[0]); i++) {
        int fd = conn_retry();
        if (fd < 0) { fail("auth connect"); break; }
        auth_send(fd, blobs[i], (int)strlen(blobs[i]));
        usleep(2000);
        close(fd);
    }
    // a line with no CRLF fills rx without end
    int fd = conn_retry();
    if (fd >= 0) {
        uint8_t b[17000]; memset(b, 'X', sizeof(b)); b[0] = 0;
        (void)write(fd, b, sizeof(b));
        close(fd);
    }
    if (normal_ping() < 0) fail("server after auth attacks");
}

static void size_attacks(void) {
    struct DB d;
    if (open_db(&d) < 0) { fail("size connect"); return; }
    // malformed fixed headers, each on its own connection
    for (int kind = 0; kind < 12; kind++) {
        struct DB c;
        if (open_db(&c) < 0) break;
        uint8_t m[64]; memset(m, 0, sizeof(m));
        m[0] = 'l'; m[1] = 1; m[2] = 0; m[3] = 1;
        wr32(m + 8, 1);
        int n = 16;
        switch (kind) {
            case 0: m[0] = 'B'; break;
            case 1: m[3] = 2; break;
            case 2: wr32(m + 4, 0xffffffffu); n = 16; break;
            case 3: wr32(m + 4, 0x7fffffffu); n = 16; break;
            case 4: wr32(m + 12, 0xffffffffu); n = 16; break;
            case 5: wr32(m + 12, 0x07ffffffu); n = 16; break;
            case 6: wr32(m + 12, 8); n = 16; break;                 // cut header fields
            case 7: m[1] = 4; wr32(m + 4, 0); wr32(m + 12, 8); n = 16; break;
            case 8: wr32(m + 4, 16); n = 16; break;                  // body missing
            case 9: wr32(m + 8, 0); n = 16; break;                   // serial 0
            case 10: wr32(m + 12, 4); n = 20; break;                 // odd field len
            case 11: wr32(m + 4, 1u << 27); n = 16; break;
        }
        send_msg(&c, m, n);
        close(c.fd);
    }
    // truncated header/body then close
    for (int cut = 1; cut < 24; cut++) {
        struct DB c;
        if (open_db(&c) < 0) break;
        uint8_t m[16384];
        int n = build_msg(m, sizeof(m), 1, 0, 7, "/org/freedesktop/DBus", "org.freedesktop.DBus",
                          "Hello", "org.freedesktop.DBus", NULL, 0, NULL, 0, NULL);
        if (cut < n) n = cut;
        send_msg(&c, m, n);
        close(c.fd);
    }
    // wrong field types / unknown codes / duplicate fields
    for (int k = 0; k < 20; k++) {
        uint8_t m[512]; memset(m, 0, sizeof(m));
        m[0] = 'l'; m[1] = 1; m[2] = 0; m[3] = 1;
        wr32(m + 8, 100 + (uint32_t)k);
        int p = 16;
        if (k < 8) {
            m[p] = (uint8_t)k; m[p + 1] = 1; m[p + 2] = (uint8_t)"xavynust"[k]; m[p + 3] = 0; p += 4;
        } else if (k < 14) {
            p = field_str(m, p, (uint8_t)(k - 8), 's', "abc", 3);
        } else {
            p = field_str(m, 16, 8, 'g', "", 0);
            p = field_u32(m, p, 9, 0xffffffffu);
        }
        wr32(m + 12, (uint32_t)(p - 16));
        int n = align8(p);
        send_msg(&d, m, n);
        usleep(1000);
    }
    close(d.fd);
}

static void body_attacks(void) {
    struct DB d;
    if (open_db(&d) < 0) { fail("body connect"); return; }
    // call methods with no/truncated/huge/extra arguments
    static const char *names[] = { "RequestName", "ReleaseName", "GetNameOwner", "NameHasOwner",
                                   "StartServiceByName", "GetConnectionUnixUser",
                                   "GetConnectionCredentials", "ListQueuedOwners", "ListNames",
                                   "AddMatch", "RemoveMatch", "GetId", "GetMachineId" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        for (int variant = 0; variant < 8; variant++) {
            uint8_t body[256]; memset(body, 0, sizeof(body));
            int bl = 0;
            if (variant == 0) bl = 0;
            else if (variant == 1) { wr32(body, 0xffffffffu); bl = 4; }
            else if (variant == 2) { wr32(body, 0x7fffffffu); bl = 4; }
            else if (variant == 3) { wr32(body, 0); bl = 4; }
            else if (variant == 4) { wr32(body, 3); body[4] = 'a'; body[5] = 'b'; body[6] = 0; bl = 8; }
            else if (variant == 5) { bl = 64; memset(body, 'A', (size_t)bl); }
            else if (variant == 6) { wr32(body, 200); bl = 16; memset(body + 4, 'A', 12); }
            else { wr32(body, 0xffffffffu); wr32(body + 4, 0xffffffffu); bl = 8; }
            uint8_t m[16384];
            int n = build_msg(m, sizeof(m), 1, 0, d.serial++, "/org/freedesktop/DBus",
                              "org.freedesktop.DBus", names[i], "org.freedesktop.DBus",
                              "s", (uint32_t)bl, body, bl, NULL);
            send_msg(&d, m, n);
            usleep(500);
        }
    }
    // invalid bus names of every edge length, then names that vanish
    char nb[300];
    for (int len = 0; len < 260; len++) {
        memset(nb, 'a', sizeof(nb)); nb[len] = 0;
        if (len > 2) { nb[0] = 'a'; nb[1] = '.'; }
        uint8_t body[320]; int bl = body_str(body, 0, nb, len);
        uint8_t rb[64]; int rl = 0; uint8_t ty = 0;
        call(&d, "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
             "org.freedesktop.DBus", "su", body, bl + 4, rb, &rl, sizeof(rb), 200, &ty, NULL);
    }
    // notifications/systemd with wrong signatures and huge/truncated arrays
    static const char *ifaces[] = { "org.freedesktop.Notifications", "org.freedesktop.systemd1.Manager",
                                    "org.freedesktop.login1.Manager", "org.freedesktop.DBus.Properties" };
    static const char *methods[] = { "Notify", "ListUnits", "GetUnit", "StartUnit", "ListSessions",
                                     "Get", "GetAll", "GetCapabilities", "GetServerInformation" };
    for (int v = 0; v < 12; v++) {
        for (size_t j = 0; j < sizeof(methods) / sizeof(methods[0]); j++) {
            uint8_t body[300]; memset(body, 0, sizeof(body));
            int bl = 0;
            if (v == 0) bl = 0;
            else if (v == 1) { wr32(body, 0xffffffffu); bl = 4; }
            else if (v == 2) { wr32(body, 600); bl = 8; memset(body + 4, 'B', 4); }
            else if (v == 3) { wr32(body, 1); body[4] = 0; wr32(body + 8, 0xffffffffu); bl = 12; }
            else if (v == 4) { bl = 280; memset(body, 0x41, (size_t)bl); }
            else if (v == 5) { wr32(body, 65536); bl = 4; }
            else { wr32(body, 1); body[4] = 0; wr32(body + 8, 1); body[12] = 0; bl = 16; }
            uint8_t m[16384];
            int n = build_msg(m, sizeof(m), 1, 0, d.serial++, "/org/freedesktop/systemd1",
                              ifaces[j % 4], methods[j], NULL, "s", (uint32_t)bl, body, bl, NULL);
            send_msg(&d, m, n);
            usleep(600);
        }
    }
    // a message too big for rx (limits error, connection survives), then too big for spec
    {
        uint8_t m[64]; memset(m, 0, sizeof(m));
        m[0] = 'l'; m[1] = 1; m[2] = 0; m[3] = 1; wr32(m + 4, 20000); wr32(m + 8, 77); wr32(m + 12, 0);
        send_msg(&d, m, 16);
        usleep(2000);
        wr32(m + 4, 1u << 27);
        send_msg(&d, m, 16);
    }
    close(d.fd);
    if (normal_ping() < 0) fail("server after body attacks");
}

static void name_lifecycle(void) {
    struct DB a, b, c;
    char un[64];
    if (normal_hello(&a, un, sizeof(un)) < 0) { fail("name hello"); return; }
    uint8_t body[128], rb[256]; int bl, rl = 0; uint8_t ty = 0;
    bl = body_str(body, 0, "com.kurono.fuzzname", 19);
    wr32(body + ((bl + 3) & ~3), 0);
    int flen = ((bl + 3) & ~3) + 4;
    if (call(&a, "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", "org.freedesktop.DBus",
             "su", body, flen, rb, &rl, sizeof(rb), 2500, &ty, NULL) < 0 || ty != 2)
        fail("request name");
    if (open_db(&b) == 0) {
        if (normal_hello(&b, un, sizeof(un)) < 0) fail("name second hello");
        bl = body_str(body, 0, "com.kurono.fuzzname", 19);
        int flen2 = ((bl + 3) & ~3) + 4;
        memset(body + ((bl + 3) & ~3), 0, 4);
        if (call(&b, "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", "org.freedesktop.DBus",
                 "su", body, flen2, rb, &rl, sizeof(rb), 1500, &ty, NULL) == 0 && ty == 2 && rl >= 4) {
            if (rd32(rb) != 3) fail("taken name should return EXISTS");
        } else {
            fail("taken name reply");
        }
        close(b.fd);
    }
    // owner vanishes without ReleaseName; a new client must get the name.
    close(a.fd);
    usleep(30000);
    if (normal_hello(&c, un, sizeof(un)) < 0) { fail("name third hello"); return; }
    bl = body_str(body, 0, "com.kurono.fuzzname", 19);
    int flen3 = ((bl + 3) & ~3) + 4;
    memset(body + ((bl + 3) & ~3), 0, 4);
    if (call(&c, "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", "org.freedesktop.DBus",
             "su", body, flen3, rb, &rl, sizeof(rb), 2000, &ty, NULL) < 0 || ty != 2 || rl < 4)
        fail("re-request vanished name");
    else if (rd32(rb) != 1)
        fail("name did not vanish with owner");
    // fill the name table from one client, then release
    for (int i = 0; i < 80; i++) {
        char nm[64]; snprintf(nm, sizeof(nm), "com.kurono.fill%d", i);
        bl = body_str(body, 0, nm, (int)strlen(nm));
        int fl = ((bl + 3) & ~3) + 4;
        wr32(body + ((bl + 3) & ~3), 0);
        call(&c, "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", "org.freedesktop.DBus",
             "su", body, fl, rb, &rl, sizeof(rb), 1000, &ty, NULL);
    }
    close(c.fd);
    if (normal_ping() < 0) fail("server after name lifecycle");
}

static void never_reads(void) {
    struct DB h;
    if (open_db(&h) < 0) { fail("never-read connect"); return; }
    // valid Hellos/ListNames without reading any answer; keep a normal client working.
    for (int i = 0; i < 1200; i++) {
        uint8_t m[16384];
        int n;
        if ((i % 3) == 0)
            n = build_msg(m, sizeof(m), 1, 0, (uint32_t)(i + 1), "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "Hello", "org.freedesktop.DBus", NULL, 0, NULL, 0, NULL);
        else if ((i % 3) == 1)
            n = build_msg(m, sizeof(m), 1, 0, (uint32_t)(i + 1), "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "ListNames", "org.freedesktop.DBus", NULL, 0, NULL, 0, NULL);
        else
            n = build_msg(m, sizeof(m), 1, 0, (uint32_t)(i + 1), "/org/freedesktop/DBus",
                          "org.freedesktop.DBus.Peer", "Ping", "org.freedesktop.DBus", NULL, 0, NULL, 0, NULL);
        if (write_all(h.fd, m, n) < 0) break;
        if ((i % 300) == 299 && normal_ping() < 0) { fail("normal client beside never-read"); break; }
    }
    close(h.fd);
    usleep(20000);
    if (normal_ping() < 0) fail("server after never-read");
}

static void client_flood(void) {
    int fds[48]; int nf = 0;
    for (int i = 0; i < 48; i++) {
        int fd = conn_retry();
        if (fd < 0) break;
        static const char auth[] = "\0AUTH EXTERNAL 31303030\r\nBEGIN\r\n";
        auth_send(fd, auth, (int)sizeof(auth) - 1);
        fds[nf++] = fd;
    }
    for (int i = 0; i < nf; i++) close(fds[i]);
    usleep(30000);
    if (normal_ping() < 0) fail("server after 48-client flood");
}

static void random_attacks(void) {
    uint32_t seed = 0xC0FFEEu;
    for (int round = 0; round < 80; round++) {
        struct DB d;
        if (open_db(&d) < 0) break;
        for (int k = 0; k < 20; k++) {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            uint8_t m[512]; memset(m, 0, sizeof(m));
            m[0] = (seed & 7) ? 'l' : (uint8_t)(seed >> 8);
            m[1] = (uint8_t)(1 + (seed >> 4) % 4);
            m[2] = (uint8_t)(seed >> 12);
            m[3] = (seed & 8) ? 1 : (uint8_t)(seed >> 20);
            uint32_t bl = (seed >> 24) & 0x3ff;
            uint32_t fl = (seed >> 7) & 0x1ff;
            if ((seed & 15) == 0) bl = 0xffffffffu;
            if ((seed & 15) == 1) fl = 0xffffffffu;
            wr32(m + 4, bl); wr32(m + 8, (seed >> 3) | 1); wr32(m + 12, fl);
            int cap = 16 + (int)(fl < 400 ? fl : 400);
            for (int i = 16; i < cap; i++) { seed = seed * 1664525u + 1013904223u; m[i] = (uint8_t)(seed >> 16); }
            int n = align8(16 + (int)(fl < 400 ? fl : 400)) + (int)(bl < 64 ? bl : 64);
            if (n > (int)sizeof(m)) n = (int)sizeof(m);
            if (d.rxlen > 50000) { close(d.fd); break; }
            if (write_all(d.fd, m, n) < 0) break;
        }
        close(d.fd);
        if ((round % 10) == 9 && normal_ping() < 0) { fail("normal client after random"); break; }
    }
    usleep(20000);
    if (normal_ping() < 0) fail("server after random attacks");
}

int main(void) {
    if (!only_kurono("dbusfuzz")) return 2;
    signal(SIGPIPE, SIG_IGN);
    fprintf(stderr, "[dbusfuzz] start\n"); fflush(stderr);
    auth_attacks();
    size_attacks();
    fprintf(stderr, "[dbusfuzz] sizes done fails=%d\n", failures); fflush(stderr);
    body_attacks();
    fprintf(stderr, "[dbusfuzz] body done fails=%d\n", failures); fflush(stderr);
    name_lifecycle();
    fprintf(stderr, "[dbusfuzz] names done fails=%d\n", failures); fflush(stderr);
    never_reads();
    fprintf(stderr, "[dbusfuzz] never-read done fails=%d\n", failures); fflush(stderr);
    client_flood();
    fprintf(stderr, "[dbusfuzz] flood done fails=%d\n", failures); fflush(stderr);
    random_attacks();
    fprintf(stderr, "[dbusfuzz] random done fails=%d\n", failures); fflush(stderr);
    if (normal_ping() < 0) fail("final normal client");
    if (failures) {
        fprintf(stderr, "DBUSFUZZ: FAIL (%d)\n", failures);
        return 1;
    }
    fprintf(stderr, "DBUSFUZZ: PASS\n");
    return 0;
}
