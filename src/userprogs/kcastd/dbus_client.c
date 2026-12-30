#define _GNU_SOURCE
// raw d-bus client for kcastd (musl, no libdbus): SASL EXTERNAL, header and body
// marshalling, a{sv} options, replies with SCM_RIGHTS.
#include "dbus_client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>

#define F_PATH 1
#define F_IFACE 2
#define F_MEMBER 3
#define F_ERROR 4
#define F_REPLY 5
#define F_DEST 6
#define F_SENDER 7
#define F_SIG 8
#define F_FDS 9

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static int align_up(int p, int a) { return (p + a - 1) & ~(a - 1); }
void db_align(int* p, int a) { *p = align_up(*p, a); }

static int write_all(int fd, const void* buf, int len) {
    const uint8_t* p = (const uint8_t*)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, (size_t)len, MSG_NOSIGNAL);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) return -1;
        p += n; len -= (int)n;
    }
    return 0;
}

static int send_with_fds(int fd, const void* buf, int len, const int* fds, int n_fds) {
    if (n_fds <= 0) return write_all(fd, buf, len);
    struct msghdr msg;
    struct iovec iov;
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = (void*)buf; iov.iov_len = (size_t)len;
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int) * 8)];
    memset(cbuf, 0, sizeof(cbuf));
    if (n_fds > 8) n_fds = 8;
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)n_fds);
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n_fds);
    memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)n_fds);
    ssize_t n;
    do { n = sendmsg(fd, &msg, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    if (n == len) return 0;
    return write_all(fd, (const uint8_t*)buf + n, len - (int)n);
}

static int parse_address(const char* addr, char* path, int cap) {
    // unix:path=/x, or unix:abstract=name (rare)
    if (!addr) addr = "unix:path=/system/run/user/1000/bus";
    const char* p = addr;
    if (strncmp(p, "unix:", 5) == 0) p += 5;
    while (*p) {
        if (strncmp(p, "path=", 5) == 0) {
            p += 5;
            int i = 0;
            while (*p && *p != ',' && *p != ';' && i < cap - 1) path[i++] = *p++;
            path[i] = 0;
            return 0;
        }
        if (strncmp(p, "abstract=", 9) == 0) {
            // not used by kurono's bus
            return -1;
        }
        while (*p && *p != ',') p++;
        if (*p == ',') p++;
    }
    return -1;
}

int db_open(DbBus* b, const char* address) {
    memset(b, 0, sizeof(*b));
    b->fd = -1;
    char path[200];
    if (parse_address(address, path, (int)sizeof(path)) < 0) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) { close(fd); return -1; }
    b->fd = fd;
    b->serial = 1;
    return 0;
}

void db_close(DbBus* b) {
    if (b->fd >= 0) close(b->fd);
    b->fd = -1;
    for (int i = 0; i < b->rx_nfds; i++) close(b->rx_fds[i]);
    b->rx_nfds = 0;
    free(b->rx);
    b->rx = NULL; b->rx_len = b->rx_cap = 0;
}

static int read_auth_line(int fd, char* out, int cap) {
    int n = 0;
    while (n < cap - 1) {
        char c;
        ssize_t r = recv(fd, &c, 1, 0);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        if (c == '\r') continue;
        if (c == '\n') break;
        out[n++] = c;
    }
    out[n] = 0;
    return 0;
}

int db_connect(DbBus* b, const char* address, char* errbuf, int errlen) {
    if (db_open(b, address) < 0) {
        if (errbuf) snprintf(errbuf, (size_t)errlen, "cannot connect to session bus");
        return -1;
    }
    char line[256];
    if (write_all(b->fd, "\0AUTH EXTERNAL 30\r\n", 19) < 0) goto fail;
    if (read_auth_line(b->fd, line, sizeof(line)) < 0 || strncmp(line, "OK", 2) != 0) {
        if (errbuf) snprintf(errbuf, (size_t)errlen, "auth: %s", line);
        goto fail;
    }
    if (write_all(b->fd, "NEGOTIATE_UNIX_FD\r\n", 19) == 0) {
        char fl[64];
        if (read_auth_line(b->fd, fl, sizeof(fl)) < 0) goto fail;
    }
    if (write_all(b->fd, "BEGIN\r\n", 7) < 0) goto fail;
    // Hello method call, then wait for its reply
    if (db_call(b, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                "Hello", "", NULL, 0, NULL) < 0) goto fail;
    DbMsg m;
    uint8_t body[512];
    if (db_wait_reply(b, b->serial - 1, &m, body, (int)sizeof(body), 3000) < 0) {
        if (errbuf) snprintf(errbuf, (size_t)errlen, "no Hello reply");
        goto fail;
    }
    int p = m.body_off;
    if (db_get_str(&m, &p, b->unique, (int)sizeof(b->unique)) < 0) {
        if (errbuf) snprintf(errbuf, (size_t)errlen, "bad Hello reply");
        goto fail;
    }
    b->on_msg = NULL;
    return 0;
fail:
    db_close(b);
    return -1;
}

// message parsing.

static void copy_field(const DbMsg* m, int code, char type, int v, int n, DbMsg* out) {
    char* dst = NULL; int cap = 0;
    if (type != 's' && type != 'o') {
        if (type == 'u') {
            uint32_t u = rd32(m->raw + v);
            if (code == F_REPLY) out->reply_serial = u;
            if (code == F_FDS) out->unix_fds = u;
        }
        return;
    }
    if (code == F_PATH) { dst = out->path; cap = (int)sizeof(out->path); }
    else if (code == F_IFACE) { dst = out->iface; cap = (int)sizeof(out->iface); }
    else if (code == F_MEMBER) { dst = out->member; cap = (int)sizeof(out->member); }
    else if (code == F_ERROR) { dst = out->error; cap = (int)sizeof(out->error); }
    else if (code == F_DEST) { dst = out->dest; cap = (int)sizeof(out->dest); }
    else if (code == F_SENDER) { dst = out->sender; cap = (int)sizeof(out->sender); }
    else if (code == F_SIG) { dst = out->sig; cap = (int)sizeof(out->sig); }
    if (!dst) return;
    if (n >= cap) n = cap - 1;
    memcpy(dst, m->raw + v, (size_t)n);
    dst[n] = 0;
}

static int parse_msg(const uint8_t* msg, int len, DbMsg* out) {
    if (len < 16 || msg[0] != 'l' || msg[3] != 1) return -1;
    memset(out, 0, sizeof(*out));
    out->raw = msg; out->raw_len = len;
    out->type = msg[1]; out->flags = msg[2];
    out->body_len = (int)rd32(msg + 4);
    out->serial = rd32(msg + 8);
    int flen = (int)rd32(msg + 12);
    int fields_end = 16 + flen;
    int body_off = align_up(fields_end, 8);
    if (out->serial == 0 || flen < 0 || body_off < 0 || body_off + out->body_len != len)
        return -1;
    out->fields_end = fields_end;
    out->body_off = body_off;
    int p = 16;
    while (p < fields_end) {
        p = align_up(p, 8);
        if (p + 4 > fields_end) return -1;
        uint8_t code = msg[p];
        char type = (char)msg[p + 2];
        p += 4;
        int v = 0, n = 0;
        if (code == F_FDS || code == F_REPLY) {
            p = align_up(p, 4);
            if (type != 'u' || p + 4 > fields_end) return -1;
            v = p; n = 4; p += 4;
        } else if (type == 's' || type == 'o') {
            p = align_up(p, 4);
            if (p + 4 > fields_end) return -1;
            uint32_t sl = rd32(msg + p);
            if (sl > (uint32_t)(fields_end - p - 5) || msg[p + 4 + sl] != 0) return -1;
            v = p + 4; n = (int)sl; p = p + 4 + (int)sl + 1;
        } else if (type == 'g') {
            if (p >= fields_end) return -1;
            int sl = msg[p];
            if (sl > 64 || p + 1 + sl >= fields_end || msg[p + 1 + sl] != 0) return -1;
            v = p + 1; n = sl; p = p + 1 + sl + 1;
        } else {
            return -1;
        }
        copy_field(out, code, type, v, n, out);
    }
    return 0;
}

int db_get_u32(const DbMsg* m, int* p, uint32_t* v) {
    *p = align_up(*p, 4);
    if (*p < 0 || *p + 4 > m->body_off + m->body_len) return -1;
    *v = rd32(m->raw + *p);
    *p += 4;
    return 0;
}
int db_get_i32(const DbMsg* m, int* p, int32_t* v) {
    uint32_t u;
    if (db_get_u32(m, p, &u) < 0) return -1;
    *v = (int32_t)u; return 0;
}
int db_get_str(const DbMsg* m, int* p, char* out, int cap) {
    *p = align_up(*p, 4);
    if (*p < 0 || *p + 4 > m->body_off + m->body_len) return -1;
    uint32_t sl = rd32(m->raw + *p);
    if (sl > (uint32_t)(m->body_off + m->body_len - *p - 5)) return -1;
    int n = (int)sl; if (n > cap - 1) n = cap - 1;
    memcpy(out, m->raw + *p + 4, (size_t)n);
    out[n] = 0;
    *p += 4 + (int)sl + 1;
    return 0;
}

// ---- body builder ----

void bb_init(DbBody* w) { memset(w, 0, sizeof(*w)); }
void bb_align(DbBody* w, int a) {
    int n = align_up(w->len, a);
    while (w->len < n) { if (w->len < (int)sizeof(w->b)) w->b[w->len] = 0; else w->over = 1; w->len++; }
}
void bb_u8(DbBody* w, uint8_t v) {
    if (w->len < (int)sizeof(w->b)) w->b[w->len] = v; else w->over = 1;
    w->len++;
}
void bb_u32(DbBody* w, uint32_t v) {
    if (w->over) return;
    bb_align(w, 4);
    if (w->len + 4 > (int)sizeof(w->b)) { w->over = 1; return; }
    wr32(w->b + w->len, v); w->len += 4;
}
void bb_i32(DbBody* w, int32_t v) { bb_u32(w, (uint32_t)v); }
void bb_bytes(DbBody* w, const void* p, int n) {
    if (w->over) return;
    if (n < 0 || w->len + n > (int)sizeof(w->b)) { w->over = 1; return; }
    memcpy(w->b + w->len, p, (size_t)n); w->len += n;
}
void bb_str(DbBody* w, const char* s) {
    int n = s ? (int)strlen(s) : 0;
    bb_u32(w, (uint32_t)n);
    bb_bytes(w, s, n);
    bb_u8(w, 0);
}
void bb_sig(DbBody* w, const char* s) {
    int n = s ? (int)strlen(s) : 0;
    if (n > 255) n = 255;
    bb_u8(w, (uint8_t)n);
    bb_bytes(w, s, n);
    bb_u8(w, 0);
}
static int type_align(const char* sig) {
    if (!sig) return 4;
    switch (sig[0]) {
    case 'y': return 1;
    case 'n': case 'q': return 2;
    case 'b': case 'i': case 'u': case 'h': case 's': case 'o': case 'a':
    case 'x': case 't': case 'd': return 4;
    case '(': case '{': return 8;
    case 'v': case 'g': return 1;
    default: return 4;
    }
}
int bb_dict_open(DbBody* w) {
    bb_align(w, 4);
    int lenpos = w->len;
    bb_u32(w, 0);
    bb_align(w, 8);
    return lenpos;
}
void bb_patch_u32(DbBody* w, int pos, uint32_t v) {
    if (pos >= 0 && pos + 4 <= (int)sizeof(w->b)) wr32(w->b + pos, v);
}
void bb_dict_close(DbBody* w, int lenpos) {
    int start = align_up(lenpos + 4, 8);
    bb_patch_u32(w, lenpos, (uint32_t)(w->len - start));
}
void bb_dict_key(DbBody* w, const char* key) {
    bb_align(w, 8);
    bb_str(w, key);
}
void bb_var_u32(DbBody* w, const char* sig, uint32_t v) {
    bb_sig(w, sig);
    bb_align(w, type_align(sig));
    bb_u32(w, v);
}
void bb_var_str(DbBody* w, const char* sig, const char* s) {
    bb_sig(w, sig);
    bb_align(w, type_align(sig));
    bb_str(w, s);
}
int bb_var_open(DbBody* w, const char* sig) {
    bb_sig(w, sig);
    bb_align(w, type_align(sig));
    return w->len;
}

// ---- sending ----

struct Out {
    uint8_t b[8192];
    int len, over;
    int fds[8], nfds;
};
static void out_init(struct Out* o) { memset(o, 0, sizeof(*o)); }
static void out_bytes(struct Out* o, const void* p, int n) {
    if (o->over) return;
    if (o->len + n > (int)sizeof(o->b)) { o->over = 1; return; }
    memcpy(o->b + o->len, p, n); o->len += n;
}
static void out_u8(struct Out* o, uint8_t v) { out_bytes(o, &v, 1); }
static void out_align(struct Out* o, int a) {
    int n = align_up(o->len, a);
    while (o->len < n) { if (o->len < (int)sizeof(o->b)) o->b[o->len] = 0; else o->over = 1; o->len++; }
}
static void out_u32raw(struct Out* o, uint32_t v) {
    uint8_t t[4]; wr32(t, v); out_bytes(o, t, 4);
}
static void out_u32(struct Out* o, uint32_t v) { out_align(o, 4); out_u32raw(o, v); }
static void out_field_str(struct Out* o, uint8_t code, char type, const char* s) {
    out_align(o, 8);
    out_u8(o, code);
    out_u8(o, 1); out_u8(o, (uint8_t)type); out_u8(o, 0);
    if (type == 'g') {
        int n = (int)strlen(s); if (n > 255) n = 255;
        out_u8(o, (uint8_t)n); out_bytes(o, s, n); out_u8(o, 0);
    } else {
        out_u32(o, (uint32_t)strlen(s));
        out_bytes(o, s, (int)strlen(s));
        out_u8(o, 0);
    }
}
static void out_field_u32(struct Out* o, uint8_t code, uint32_t v) {
    out_align(o, 8);
    out_u8(o, code);
    out_u8(o, 1); out_u8(o, 'u'); out_u8(o, 0);
    out_u32(o, v);
}

static int message_send(DbBus* b, uint8_t type, uint8_t flags, uint32_t serial,
                        const char* path, const char* iface, const char* member,
                        const char* error, const char* dest, const char* sig,
                        uint32_t reply_serial, const uint8_t* body, int body_len,
                        const int* fds, int n_fds) {
    struct Out o; out_init(&o);
    out_u8(&o, 'l'); out_u8(&o, type); out_u8(&o, flags); out_u8(&o, 1);
    out_u32raw(&o, (uint32_t)body_len);
    out_u32raw(&o, serial);
    int lenpos = o.len;
    out_u32raw(&o, 0);
    int fstart = o.len;
    if (path) out_field_str(&o, F_PATH, 'o', path);
    if (iface) out_field_str(&o, F_IFACE, 's', iface);
    if (member) out_field_str(&o, F_MEMBER, 's', member);
    if (error) out_field_str(&o, F_ERROR, 's', error);
    if (dest) out_field_str(&o, F_DEST, 's', dest);
    if (reply_serial) out_field_u32(&o, F_REPLY, reply_serial);
    if (sig && sig[0]) out_field_str(&o, F_SIG, 'g', sig);
    if (n_fds > 0) out_field_u32(&o, F_FDS, (uint32_t)n_fds);
    if (!o.over) wr32(o.b + lenpos, (uint32_t)(o.len - fstart));
    out_align(&o, 8);
    if (body && body_len > 0) out_bytes(&o, body, body_len);
    if (o.over) return -1;
    return send_with_fds(b->fd, o.b, o.len, fds, n_fds);
}

int db_call(DbBus* b, const char* dest, const char* path, const char* iface,
            const char* member, const char* sig, const uint8_t* body, int body_len,
            uint32_t* out_serial) {
    uint32_t serial = b->serial++;
    if (out_serial) *out_serial = serial;
    if (message_send(b, DB_MSG_CALL, 0, serial, path, iface, member, NULL, dest, sig,
                     0, body, body_len, NULL, 0) < 0) return -1;
    return 0;
}
int db_reply(DbBus* b, const DbMsg* call, const char* sig, const uint8_t* body,
             int body_len, const int* fds, int n_fds) {
    if (call->flags & 1) return 0;
    return message_send(b, DB_MSG_RETURN, 1, b->serial++, NULL, NULL, NULL, NULL,
                        call->sender[0] ? call->sender : NULL, sig, call->serial,
                        body, body_len, fds, n_fds);
}
int db_error(DbBus* b, const DbMsg* call, const char* name, const char* text) {
    if (call->flags & 1) return 0;
    DbBody w; bb_init(&w); bb_str(&w, text ? text : "");
    return message_send(b, DB_MSG_ERROR, 1, b->serial++, NULL, NULL, NULL, name,
                        call->sender[0] ? call->sender : NULL, "s", call->serial,
                        w.b, w.len, NULL, 0);
}
int db_signal(DbBus* b, const char* dest, const char* path, const char* iface,
              const char* member, const char* sig, const uint8_t* body, int body_len) {
    return message_send(b, DB_MSG_SIGNAL, 1, b->serial++, path, iface, member, NULL,
                        dest, sig, 0, body, body_len, NULL, 0);
}

// ---- receive / dispatch ----

static int read_some(DbBus* b) {
    char cbuf[256];
    if (b->rx_cap - b->rx_len < 4096) {
        int ncap = b->rx_cap ? b->rx_cap * 2 : 16384;
        if (ncap < b->rx_len + 4096) ncap = b->rx_len + 4096;
        uint8_t* nr = (uint8_t*)realloc(b->rx, (size_t)ncap);
        if (!nr) return -1;
        b->rx = nr; b->rx_cap = ncap;
    }
    struct iovec iov;
    iov.iov_base = b->rx + b->rx_len;
    iov.iov_len = (size_t)(b->rx_cap - b->rx_len);
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov; mh.msg_iovlen = 1;
    mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    ssize_t n;
    do { n = recvmsg(b->fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC); } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
    if (n == 0) return -1;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            int nf = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            const int* f = (const int*)CMSG_DATA(c);
            for (int i = 0; i < nf && b->rx_nfds < 8; i++) b->rx_fds[b->rx_nfds++] = f[i];
        }
    }
    b->rx_len += (int)n;
    return (int)n;
}

static void assign_fds(DbBus* b, DbMsg* m) {
    m->nfds = 0;
    if (m->unix_fds > 0 && b->rx_nfds >= (int)m->unix_fds) {
        int n = (int)m->unix_fds; if (n > 8) n = 8;
        for (int i = 0; i < n; i++) m->fds[m->nfds++] = b->rx_fds[i];
        for (int i = n; i < b->rx_nfds; i++) b->rx_fds[i - n] = b->rx_fds[i];
        b->rx_nfds -= n;
    }
}
int db_dispatch_buffered(DbBus* b) {
    int pos = 0;
    while (b->rx_len - pos >= 16) {
        const uint8_t* m = b->rx + pos;
        if (m[0] != 'l' || m[3] != 1) return -1;
        uint32_t blen = rd32(m + 4), flen = rd32(m + 12);
        if (blen > (1u << 26) || flen > (1u << 26)) return -1;
        int body_off = align_up(16 + (int)flen, 8);
        int total = body_off + (int)blen;
        if (b->rx_len - pos < total) break;
        DbMsg msg;
        if (parse_msg(m, total, &msg) == 0) {
            assign_fds(b, &msg);
            if (b->on_msg) b->on_msg(b, &msg, b->user);
        }
        pos += total;
    }
    if (pos > 0) {
        memmove(b->rx, b->rx + pos, (size_t)(b->rx_len - pos));
        b->rx_len -= pos;
    }
    return 0;
}

int db_poll_once(DbBus* b, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = b->fd; pfd.events = POLLIN; pfd.revents = 0;
    int r = poll(&pfd, 1, timeout_ms);
    if (r < 0) { if (errno == EINTR) return 0; return -1; }
    if (r == 0) return 0;
    for (;;) {
        int n = read_some(b);
        if (n <= 0) { if (n < 0) return -1; break; }
    }
    return db_dispatch_buffered(b);
}

int db_wait_reply(DbBus* b, uint32_t want_serial, DbMsg* out, uint8_t* body, int bodycap,
                  int timeout_ms) {
    for (;;) {
        int pos = 0;
        while (b->rx_len - pos >= 16) {
            const uint8_t* m = b->rx + pos;
            if (m[0] != 'l' || m[3] != 1) return -1;
            uint32_t blen = rd32(m + 4), flen = rd32(m + 12);
            if (blen > (1u << 26) || flen > (1u << 26)) return -1;
            int body_off = align_up(16 + (int)flen, 8);
            int total = body_off + (int)blen;
            if (b->rx_len - pos < total) break;
            DbMsg msg;
            if (parse_msg(m, total, &msg) == 0) {
                if ((msg.type == DB_MSG_RETURN || msg.type == DB_MSG_ERROR) &&
                    msg.reply_serial == want_serial) {
                    if (total > bodycap) return -1;
                    memcpy(body, m, (size_t)total);
                    memmove(b->rx + pos, b->rx + pos + total,
                            (size_t)(b->rx_len - pos - total));
                    b->rx_len -= total;
                    int rr = parse_msg(body, total, out);
                    if (rr == 0) assign_fds(b, out);
                    return rr;
                }
            }
            pos += total;
        }
        struct pollfd pfd;
        pfd.fd = b->fd; pfd.events = POLLIN; pfd.revents = 0;
        int r = poll(&pfd, 1, timeout_ms);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        if (read_some(b) < 0) return -1;
    }
}

int db_request_name(DbBus* b, const char* name, uint32_t flags, uint32_t* reply_code) {
    DbBody w; bb_init(&w); bb_str(&w, name); bb_u32(&w, flags);
    uint32_t serial;
    if (db_call(b, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                "RequestName", "su", w.b, w.len, &serial) < 0) return -1;
    DbMsg m; uint8_t buf[512];
    if (db_wait_reply(b, serial, &m, buf, (int)sizeof(buf), 3000) < 0) return -1;
    if (m.type == DB_MSG_ERROR) return -1;
    int p = m.body_off; uint32_t v = 0;
    if (db_get_u32(&m, &p, &v) < 0) return -1;
    if (reply_code) *reply_code = v;
    return 0;
}
int db_add_match(DbBus* b, const char* rule) {
    DbBody w; bb_init(&w); bb_str(&w, rule);
    uint32_t serial;
    if (db_call(b, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                "AddMatch", "s", w.b, w.len, &serial) < 0) return -1;
    DbMsg m; uint8_t buf[512];
    if (db_wait_reply(b, serial, &m, buf, (int)sizeof(buf), 3000) < 0) return -1;
    return m.type == DB_MSG_ERROR ? -1 : 0;
}

// small dictionary entry helpers for kcastd's replies
void bb_entry_u32(DbBody* w, const char* key, uint32_t v) {
    bb_dict_key(w, key);
    bb_sig(w, "u");
    bb_align(w, 4);
    bb_u32(w, v);
}
void bb_entry_str(DbBody* w, const char* key, const char* s) {
    bb_dict_key(w, key);
    bb_sig(w, "s");
    bb_align(w, 4);
    bb_str(w, s);
}
int bb_entry_open(DbBody* w, const char* key, const char* sig) {
    bb_dict_key(w, key);
    bb_sig(w, sig);
    bb_align(w, type_align(sig));
    return w->len;
}

// ---- a{sv} reader ----

static int type_len(const char* t) {
    if (!t || !*t) return 0;
    if (*t == 'a') return 1 + type_len(t + 1);
    if (*t == '(' || *t == '{') {
        int depth = 0, i = 0;
        for (; t[i]; i++) {
            if (t[i] == '(' || t[i] == '{') depth++;
            else if (t[i] == ')' || t[i] == '}') { depth--; if (depth == 0) return i + 1; }
        }
        return 0;
    }
    return 1;
}
static int skip_type(const DbMsg* m, int* pp, const char* t, int end) {
    int p = *pp;
    int lim = m->body_off + m->body_len;
    if (end > lim) end = lim;
    if (!t || !*t) return -1;
    switch (t[0]) {
    case 'y': p += 1; break;
    case 'n': case 'q': p = align_up(p, 2); p += 2; break;
    case 'b': case 'i': case 'u': case 'h': p = align_up(p, 4); p += 4; break;
    case 'x': case 't': case 'd': p = align_up(p, 8); p += 8; break;
    case 's': case 'o':
        p = align_up(p, 4);
        if (p + 4 > end) return -1;
        { uint32_t n = rd32(m->raw + p); if (n > (uint32_t)(end - p - 5)) return -1; p += 4 + (int)n + 1; }
        break;
    case 'g':
        if (p >= end) return -1;
        { int n = m->raw[p]; if (p + 1 + n >= end) return -1; p += 1 + n + 1; }
        break;
    case 'a': {
        p = align_up(p, 4);
        if (p + 4 > end) return -1;
        uint32_t n = rd32(m->raw + p); p += 4;
        int tl = type_len(t + 1);
        if (tl <= 0) return -1;
        char et[64];
        if (tl >= (int)sizeof(et)) return -1;
        memcpy(et, t + 1, (size_t)tl); et[tl] = 0;
        p = align_up(p, type_align(et));
        if ((uint32_t)(end - p) < n) return -1;
        p += (int)n;
        break;
    }
    case '(': {
        p = align_up(p, 8);
        const char* q = t + 1;
        while (*q && *q != ')') {
            int fl = type_len(q);
            if (fl <= 0 || fl >= 64) return -1;
            char ft[64]; memcpy(ft, q, (size_t)fl); ft[fl] = 0;
            if (skip_type(m, &p, ft, end) < 0) return -1;
            q += fl;
        }
        break;
    }
    default: return -1;
    }
    if (p > end) return -1;
    *pp = p;
    return 0;
}

int db_dict_begin(const DbMsg* m, int start, struct DbDict* d) {
    memset(d, 0, sizeof(*d));
    int p = align_up(start, 4);
    int lim = m->body_off + m->body_len;
    if (p + 4 > lim) return -1;
    uint32_t blen = rd32(m->raw + p); p += 4;
    p = align_up(p, 8);
    if (blen > (uint32_t)(lim - p)) return -1;
    d->p = p; d->end = p + (int)blen; d->valp = 0; d->nextp = 0; d->ok = 1;
    return 0;
}
int db_dict_next(const DbMsg* m, struct DbDict* d, char* key, int kcap) {
    if (!d->ok || d->p >= d->end) return 0;
    int p = align_up(d->p, 8);
    if (p + 4 > d->end) { d->p = d->end; return 0; }
    uint32_t kl = rd32(m->raw + p); p += 4;
    if (kl > (uint32_t)(d->end - p - 1)) { d->p = d->end; return 0; }
    int kc = (int)kl; if (kc > kcap - 1) kc = kcap - 1;
    if (key) { memcpy(key, m->raw + p, (size_t)kc); key[kc] = 0; }
    p += (int)kl + 1;
    if (p >= d->end) { d->p = d->end; return 0; }
    int sl = m->raw[p++];
    if (sl <= 0 || p + sl >= d->end) { d->p = d->end; return 0; }
    int tc = sl; if (tc >= (int)sizeof(d->type)) tc = (int)sizeof(d->type) - 1;
    memcpy(d->type, m->raw + p, (size_t)tc); d->type[tc] = 0;
    p += sl + 1;
    p = align_up(p, type_align(d->type));
    d->valp = p;
    if (skip_type(m, &p, d->type, d->end) < 0) { d->p = d->end; return 0; }
    d->nextp = p;
    d->p = p;
    return 1;
}
int db_dict_get_u32(const DbMsg* m, struct DbDict* d, uint32_t* out) {
    if (!d->ok || !out) return -1;
    char c = d->type[0];
    if (c != 'u' && c != 'b' && c != 'i' && c != 'h') return -1;
    int p = align_up(d->valp, 4);
    if (p + 4 > d->nextp) return -1;
    *out = rd32(m->raw + p);
    return 0;
}
int db_dict_get_str(const DbMsg* m, struct DbDict* d, char* out, int cap) {
    if (!d->ok || !out) return -1;
    char c = d->type[0];
    if (c != 's' && c != 'o') return -1;
    int p = align_up(d->valp, 4);
    if (p + 4 > d->nextp) return -1;
    uint32_t n = rd32(m->raw + p);
    if (n > (uint32_t)(d->nextp - p - 5)) return -1;
    int k = (int)n; if (k > cap - 1) k = cap - 1;
    memcpy(out, m->raw + p + 4, (size_t)k); out[k] = 0;
    return 0;
}
