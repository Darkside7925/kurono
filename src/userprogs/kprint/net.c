// http(s) client for ipp printers, plus mdns discovery
#include "kp.h"
#include "bearssl.h"

int uri_parse(const char *s, uri_t *u) {
    memset(u, 0, sizeof *u);
    const char *p;
    if (!strncasecmp(s, "ipp://", 6)) { p = s + 6; u->port = 631; }
    else if (!strncasecmp(s, "ipps://", 7)) { p = s + 7; u->port = 631; u->tls = 1; }
    else if (!strncasecmp(s, "http://", 7)) { p = s + 7; u->port = 80; }
    else if (!strncasecmp(s, "https://", 8)) { p = s + 8; u->port = 443; u->tls = 1; }
    else return -1;
    const char *slash = strchr(p, '/');
    size_t hl = slash ? (size_t)(slash - p) : strlen(p);
    if (!hl || hl >= sizeof u->host) return -1;
    memcpy(u->host, p, hl);
    char *colon = strrchr(u->host, ':');
    if (u->host[0] == '[') return -1;              // no ipv6 printers yet
    if (colon) {
        *colon = 0;
        u->port = atoi(colon + 1);
        if (u->port <= 0 || u->port > 65535) return -1;
    }
    if (!u->host[0]) return -1;
    for (const char *h = u->host; *h; h++)
        if (!isalnum((unsigned char)*h) && *h != '.' && *h != '-' && *h != '_') return -1;
    snprintf(u->path, sizeof u->path, "%s", slash ? slash : "/ipp/print");
    for (const char *h = u->path; *h; h++) if ((unsigned char)*h <= 32) return -1;
    return 0;
}

// tls with key pinning: printers use self-signed certificates, so the key seen
// when the printer was added is remembered and a different one is refused
typedef struct {
    const br_x509_class *vtable;
    br_x509_decoder_context dec;
    int index;
    br_x509_pkey pk;
    unsigned char kbuf[1024];
    char pin[65];
    const char *want;
    int ok;
} pinx_t;

static void x_dn(void *a, const void *b, size_t n) { (void)a; (void)b; (void)n; }
static void px_start_chain(const br_x509_class **c, const char *name) {
    pinx_t *x = (pinx_t *)c; (void)name; x->index = 0; x->ok = 0; x->pin[0] = 0;
}
static void px_start_cert(const br_x509_class **c, uint32_t len) {
    pinx_t *x = (pinx_t *)c; (void)len;
    if (x->index == 0) br_x509_decoder_init(&x->dec, x_dn, NULL);
}
static void px_append(const br_x509_class **c, const unsigned char *b, size_t n) {
    pinx_t *x = (pinx_t *)c;
    if (x->index == 0) br_x509_decoder_push(&x->dec, b, n);
}
static void px_end_cert(const br_x509_class **c) { ((pinx_t *)c)->index++; }
static unsigned px_end_chain(const br_x509_class **c) {
    pinx_t *x = (pinx_t *)c;
    br_x509_pkey *k = br_x509_decoder_get_pkey(&x->dec);
    if (!k) return BR_ERR_X509_BAD_SERVER_NAME;
    br_sha256_context h;
    br_sha256_init(&h);
    size_t off = 0;
    x->pk = *k;
    if (k->key_type == BR_KEYTYPE_RSA) {
        if (k->key.rsa.nlen + k->key.rsa.elen > sizeof x->kbuf) return BR_ERR_X509_LIMIT_EXCEEDED;
        memcpy(x->kbuf, k->key.rsa.n, k->key.rsa.nlen); off = k->key.rsa.nlen;
        memcpy(x->kbuf + off, k->key.rsa.e, k->key.rsa.elen);
        x->pk.key.rsa.n = x->kbuf; x->pk.key.rsa.e = x->kbuf + off;
        br_sha256_update(&h, x->kbuf, off + k->key.rsa.elen);
    } else if (k->key_type == BR_KEYTYPE_EC) {
        if (k->key.ec.qlen > sizeof x->kbuf) return BR_ERR_X509_LIMIT_EXCEEDED;
        memcpy(x->kbuf, k->key.ec.q, k->key.ec.qlen);
        x->pk.key.ec.q = x->kbuf;
        br_sha256_update(&h, x->kbuf, k->key.ec.qlen);
    } else return BR_ERR_X509_UNSUPPORTED;
    unsigned char d[32];
    br_sha256_out(&h, d);
    for (int i = 0; i < 32; i++) sprintf(x->pin + i * 2, "%02x", d[i]);
    if (x->want && x->want[0] && strcmp(x->want, x->pin)) return BR_ERR_X509_NOT_TRUSTED;
    x->ok = 1;
    return 0;
}
static const br_x509_pkey *px_get_pkey(const br_x509_class *const *c, unsigned *usages) {
    pinx_t *x = (pinx_t *)c;
    if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
    return x->ok ? &x->pk : NULL;
}
static const br_x509_class pin_class = {
    sizeof(pinx_t), px_start_chain, px_start_cert, px_append, px_end_cert, px_end_chain, px_get_pkey
};

struct conn {
    int fd, tls, timeout_ms;
    br_ssl_client_context sc;
    br_x509_minimal_context xm;
    pinx_t px;
    br_sslio_context io;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
};

static int wait_fd(int fd, int ev, int ms) {
    struct pollfd p = { fd, ev, 0 };
    int r;
    do r = poll(&p, 1, ms); while (r < 0 && errno == EINTR);
    return r > 0 ? 0 : -1;
}
static int sock_read(void *ctx, unsigned char *b, size_t n) {
    conn_t *c = ctx;
    for (;;) {
        if (wait_fd(c->fd, POLLIN, c->timeout_ms)) return -1;
        ssize_t r = recv(c->fd, b, n, 0);
        if (r > 0) return (int)r;
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        return -1;
    }
}
static int sock_write(void *ctx, const unsigned char *b, size_t n) {
    conn_t *c = ctx;
    for (;;) {
        if (wait_fd(c->fd, POLLOUT, c->timeout_ms)) return -1;
        ssize_t r = send(c->fd, b, n, MSG_NOSIGNAL);
        if (r > 0) return (int)r;
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        return -1;
    }
}

conn_t *conn_open(const uri_t *u, const char *pin, char *seen, int timeout_ms, char *err, size_t errn) {
    struct addrinfo hint = { 0 }, *res = NULL;
    hint.ai_family = AF_INET; hint.ai_socktype = SOCK_STREAM;
    char port[8];
    snprintf(port, sizeof port, "%d", u->port);
    if (getaddrinfo(u->host, port, &hint, &res) || !res) {
        snprintf(err, errn, "cannot find the address %s", u->host);
        return NULL;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r && errno == EINPROGRESS) {
        int se = 0; socklen_t sl = sizeof se;
        if (wait_fd(fd, POLLOUT, timeout_ms < 15000 ? timeout_ms : 15000)) r = -1, se = ETIMEDOUT;
        else { getsockopt(fd, SOL_SOCKET, SO_ERROR, &se, &sl); r = se ? -1 : 0; }
        errno = se;
    }
    if (r) {
        snprintf(err, errn, "cannot connect to %s port %d: %s", u->host, u->port, strerror(errno));
        close(fd);
        return NULL;
    }
    conn_t *c = calloc(1, sizeof *c);
    c->fd = fd; c->tls = u->tls; c->timeout_ms = timeout_ms;
    if (u->tls) {
        br_ssl_client_init_full(&c->sc, &c->xm, NULL, 0);
        c->px.vtable = &pin_class;
        c->px.want = pin;
        br_ssl_engine_set_x509(&c->sc.eng, &c->px.vtable);
        unsigned char seed[32];
        kp_random(seed, sizeof seed);
        br_ssl_engine_inject_entropy(&c->sc.eng, seed, sizeof seed);
        br_ssl_engine_set_buffer(&c->sc.eng, c->iobuf, sizeof c->iobuf, 1);
        br_ssl_client_reset(&c->sc, NULL, 0);
        br_sslio_init(&c->io, &c->sc.eng, sock_read, c, sock_write, c);
        br_sslio_flush(&c->io);
        int e = br_ssl_engine_last_error(&c->sc.eng);
        if (e) {
            if (e == BR_ERR_X509_NOT_TRUSTED)
                snprintf(err, errn, "the printer's certificate changed since it was added. remove it and add it again if you expected that");
            else snprintf(err, errn, "secure connection failed (tls error %d)", e);
            conn_close(c);
            return NULL;
        }
        if (seen) memcpy(seen, c->px.pin, 65);
    }
    return c;
}
int conn_write(conn_t *c, const void *d, size_t n) {
    if (c->tls) return br_sslio_write_all(&c->io, d, n) < 0 ? -1 : 0;
    const unsigned char *p = d;
    while (n) {
        int r = sock_write(c, p, n);
        if (r < 0) return -1;
        p += r; n -= r;
    }
    return 0;
}
int conn_flush(conn_t *c) { return c->tls && br_sslio_flush(&c->io) < 0 ? -1 : 0; }
int conn_read(conn_t *c, void *d, size_t n) {
    if (c->tls) return br_sslio_read(&c->io, d, n);
    return sock_read(c, d, n);
}
void conn_close(conn_t *c) {
    if (!c) return;
    close(c->fd);
    free(c);
}

// read one line of an http header
static int rline(conn_t *c, char *out, size_t n) {
    size_t k = 0;
    for (;;) {
        char ch;
        if (conn_read(c, &ch, 1) != 1) return -1;
        if (ch == '\n') break;
        if (ch != '\r' && k + 1 < n) out[k++] = ch;
    }
    out[k] = 0;
    return (int)k;
}

static int rbody(conn_t *c, buf_t *out, long long len, int chunked) {
    char tmp[4096];
    if (chunked) {
        for (;;) {
            char l[64];
            if (rline(c, l, sizeof l) < 0) return -1;
            long long n = strtoll(l, NULL, 16);
            if (n < 0 || n > 1 << 22) return -1;
            if (!n) { rline(c, l, sizeof l); return 0; }
            while (n) {
                int r = conn_read(c, tmp, n < (int)sizeof tmp ? (size_t)n : sizeof tmp);
                if (r <= 0) return -1;
                buf_put(out, tmp, r); n -= r;
                if (out->n > 1 << 22) return -1;
            }
            if (rline(c, l, sizeof l) < 0) return -1;
        }
    }
    while (len != 0) {
        int r = conn_read(c, tmp, len > 0 && len < (int)sizeof tmp ? (size_t)len : sizeof tmp);
        if (r <= 0) return len < 0 ? 0 : -1;
        buf_put(out, tmp, r);
        if (len > 0) len -= r;
        if (out->n > 1 << 22) return -1;
    }
    return 0;
}

int ipp_request(const uri_t *u, const char *pin, char *seen, ipp_t *req, int doc_fd,
                void (*progress)(long long, void *), void *arg,
                ipp_t *resp, int timeout_ms, char *err, size_t errn) {
    memset(resp, 0, sizeof *resp);
    conn_t *c = conn_open(u, pin, seen, timeout_ms, err, errn);
    if (!c) return -1;
    buf_t m = { 0 };
    ipp_encode(req, &m);
    char h[1024];
    int hl;
    if (doc_fd >= 0)
        hl = snprintf(h, sizeof h, "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/ipp\r\n"
                      "Transfer-Encoding: chunked\r\nConnection: close\r\nUser-Agent: kprintd/1\r\n\r\n",
                      u->path, u->host, u->port);
    else
        hl = snprintf(h, sizeof h, "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/ipp\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\nUser-Agent: kprintd/1\r\n\r\n",
                      u->path, u->host, u->port, m.n);
    int bad = conn_write(c, h, hl);
    if (doc_fd >= 0) {
        char ch[32];
        int cl = snprintf(ch, sizeof ch, "%zx\r\n", m.n);
        bad |= conn_write(c, ch, cl) || conn_write(c, m.p, m.n) || conn_write(c, "\r\n", 2);
        static char data[32768];
        long long sent = 0;
        ssize_t r;
        lseek(doc_fd, 0, SEEK_SET);
        while (!bad && (r = read(doc_fd, data, sizeof data)) > 0) {
            cl = snprintf(ch, sizeof ch, "%zx\r\n", (size_t)r);
            bad = conn_write(c, ch, cl) || conn_write(c, data, r) || conn_write(c, "\r\n", 2);
            sent += r;
            if (progress) progress(sent, arg);
        }
        bad |= conn_write(c, "0\r\n\r\n", 5);
    } else bad |= conn_write(c, m.p, m.n);
    buf_free(&m);
    bad |= conn_flush(c);
    // a printer may answer early (and close) while we still send: try to read anyway
    char line[1024];
    int status = 0, chunked = 0;
    long long len = -1;
    for (;;) {
        if (rline(c, line, sizeof line) < 0) goto lost;
        if (sscanf(line, "HTTP/%*s %d", &status) != 1) goto lost;
        while (rline(c, line, sizeof line) > 0) {
            if (!strncasecmp(line, "content-length:", 15)) len = atoll(line + 15);
            if (!strncasecmp(line, "transfer-encoding:", 18) && strcasestr(line, "chunked")) chunked = 1;
        }
        if (status != 100) break;
    }
    if (status != 200) {
        snprintf(err, errn, status == 404 ? "no printer at %s (http 404): check the address path" :
                 status == 426 ? "%s only accepts secure connections: use ipps://" : "http error from %s", u->path);
        if (status != 404 && status != 426) snprintf(err, errn, "http error %d from the printer", status);
        conn_close(c);
        return -1;
    }
    buf_t b = { 0 };
    if (rbody(c, &b, len, chunked) || ipp_decode(resp, b.p, b.n) <= 0) {
        buf_free(&b);
        goto lost;
    }
    buf_free(&b);
    conn_close(c);
    (void)bad;
    return 0;
lost:
    snprintf(err, errn, bad ? "the connection broke while sending" : "no usable answer from the printer");
    conn_close(c);
    return -1;
}

// mdns, one-shot "legacy unicast" queries (rfc 6762 6.7): sent from an ordinary
// port to 224.0.0.251:5353, responders answer straight back to us
static int dns_name(const uint8_t *m, int n, int off, char *out, int max) {
    int o = 0, end = -1, hops = 0;
    for (;;) {
        if (off >= n) return -1;
        int l = m[off];
        if (!l) { off++; break; }
        if ((l & 0xC0) == 0xC0) {
            if (off + 1 >= n || ++hops > 32) return -1;
            if (end < 0) end = off + 2;
            off = (l & 0x3F) << 8 | m[off + 1];
            continue;
        }
        if ((l & 0xC0) || off + 1 + l > n) return -1;
        if (o && o < max - 1) out[o++] = '.';
        for (int i = 0; i < l; i++)
            if (o < max - 1) out[o++] = m[off + 1 + i];
        off += 1 + l;
    }
    out[o] = 0;
    return end < 0 ? off : end;
}
static int dns_q(uint8_t *q, int p, const char *name, int type) {
    while (*name) {
        const char *d = strchr(name, '.');
        int l = d ? (int)(d - name) : (int)strlen(name);
        q[p++] = l; memcpy(q + p, name, l); p += l;
        name += l; if (*name == '.') name++;
    }
    q[p++] = 0;
    q[p++] = 0; q[p++] = type;
    q[p++] = 0x80; q[p++] = 1;                 // class in, unicast answer wanted
    return p;
}

typedef struct { char inst[256]; char target[200]; int port, tls; char rp[128], ty[160], pdl[256]; } svc_t;
typedef struct { char host[200]; uint32_t ip; } host_t;

static void parse_reply(const uint8_t *m, int n, svc_t *s, int *ns, host_t *h, int *nh, uint32_t from) {
    if (n < 12) return;
    int qd = m[4] << 8 | m[5], rr = (m[6] << 8 | m[7]) + (m[8] << 8 | m[9]) + (m[10] << 8 | m[11]);
    int off = 12;
    char name[256], tmp[256];
    for (int i = 0; i < qd; i++) {
        off = dns_name(m, n, off, name, sizeof name);
        if (off < 0 || off + 4 > n) return;
        off += 4;
    }
    for (int i = 0; i < rr; i++) {
        off = dns_name(m, n, off, name, sizeof name);
        if (off < 0 || off + 10 > n) return;
        int type = m[off] << 8 | m[off + 1], len = m[off + 8] << 8 | m[off + 9];
        off += 10;
        if (off + len > n) return;
        const char *inst = NULL;
        if (type == 12) {                              // ptr
            if (dns_name(m, n, off, tmp, sizeof tmp) >= 0 && (strstr(tmp, "._ipp._tcp") || strstr(tmp, "._ipps._tcp")))
                inst = tmp;
        } else if ((type == 33 || type == 16) && (strstr(name, "._ipp._tcp") || strstr(name, "._ipps._tcp")))
            inst = name;
        if (inst) {
            int k = 0;
            while (k < *ns && strcasecmp(s[k].inst, inst)) k++;
            if (k == *ns && *ns < 32) {
                memset(&s[k], 0, sizeof s[k]);
                snprintf(s[k].inst, sizeof s[k].inst, "%s", inst);
                s[k].tls = strstr(inst, "._ipps._tcp") != NULL;
                (*ns)++;
            }
            if (k < *ns && type == 33 && len > 6) {
                s[k].port = m[off + 4] << 8 | m[off + 5];
                dns_name(m, n, off + 6, s[k].target, sizeof s[k].target);
            }
            if (k < *ns && type == 16) {
                for (int p = off; p < off + len;) {
                    int l = m[p++];
                    if (p + l > off + len) break;
                    char kv[300];
                    int c = l < (int)sizeof kv - 1 ? l : (int)sizeof kv - 1;
                    memcpy(kv, m + p, c); kv[c] = 0;
                    for (int q = 0; q < c; q++) if ((uint8_t)kv[q] < 32 || kv[q] == '\t') kv[q] = ' ';
                    if (!strncasecmp(kv, "rp=", 3)) snprintf(s[k].rp, sizeof s[k].rp, "%s", kv + 3);
                    if (!strncasecmp(kv, "ty=", 3)) snprintf(s[k].ty, sizeof s[k].ty, "%s", kv + 3);
                    if (!strncasecmp(kv, "pdl=", 4)) snprintf(s[k].pdl, sizeof s[k].pdl, "%s", kv + 4);
                    p += l;
                }
            }
        }
        if (type == 1 && len == 4) {                   // a
            int k = 0;
            while (k < *nh && strcasecmp(h[k].host, name)) k++;
            if (k < 32) {
                snprintf(h[k].host, sizeof h[k].host, "%s", name);
                h[k].ip = (uint32_t)m[off] << 24 | m[off + 1] << 16 | m[off + 2] << 8 | m[off + 3];
                if (k == *nh) (*nh)++;
            }
        }
        off += len;
    }
    (void)from;
}

int mdns_browse(found_t *out, int max, int ms) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int ttl = 255;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    struct sockaddr_in any = { .sin_family = AF_INET };
    bind(fd, (struct sockaddr *)&any, sizeof any);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(5353) };
    to.sin_addr.s_addr = inet_addr("224.0.0.251");

    static svc_t s[32];
    static host_t h[32];
    int ns = 0, nh = 0;
    long long end = kp_now_ms() + ms, next = 0;
    int sends = 0;
    while (kp_now_ms() < end) {
        if (kp_now_ms() >= next && sends < 3) {
            uint8_t q[1024] = { 0 };
            q[0] = 0x4b; q[1] = sends; q[5] = 2;
            int p = dns_q(q, 12, "_ipp._tcp.local", 12);
            p = dns_q(q, p, "_ipps._tcp.local", 12);
            if (sendto(fd, q, p, 0, (struct sockaddr *)&to, sizeof to) < 0)
                kp_log("mdns send: %s", strerror(errno));
            // ask for what is still missing about instances already heard
            for (int i = 0; i < ns; i++) {
                uint8_t q2[1024] = { 0 };
                q2[0] = 0x4c; int cnt = 0, p2 = 12;
                if (!s[i].port) { p2 = dns_q(q2, p2, s[i].inst, 33); cnt++; }
                if (!s[i].rp[0]) { p2 = dns_q(q2, p2, s[i].inst, 16); cnt++; }
                if (s[i].target[0]) {
                    int k = 0;
                    while (k < nh && strcasecmp(h[k].host, s[i].target)) k++;
                    if (k == nh) { p2 = dns_q(q2, p2, s[i].target, 1); cnt++; }
                }
                q2[5] = cnt;
                if (cnt) sendto(fd, q2, p2, 0, (struct sockaddr *)&to, sizeof to);
            }
            sends++;
            next = kp_now_ms() + 700;
        }
        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, 100) > 0) {
            static uint8_t r[9000];
            struct sockaddr_in from; socklen_t fl = sizeof from;
            ssize_t n = recvfrom(fd, r, sizeof r, 0, (struct sockaddr *)&from, &fl);
            if (n > 0) parse_reply(r, (int)n, s, &ns, h, &nh, ntohl(from.sin_addr.s_addr));
        }
    }
    close(fd);

    int c = 0;
    for (int pass = 0; pass < 2; pass++) {       // ipps first, then plain ipp for the rest
        for (int i = 0; i < ns && c < max; i++) {
            if (s[i].tls != (pass == 0) || !s[i].port || !s[i].target[0]) continue;
            char name[128];
            char *dot = strstr(s[i].inst, "._ipp");
            snprintf(name, sizeof name, "%.*s", dot ? (int)(dot - s[i].inst) : 100, s[i].inst);
            int k = 0;
            while (k < nh && strcasecmp(h[k].host, s[i].target)) k++;
            if (k == nh) continue;
            struct in_addr a = { htonl(h[k].ip) };
            char pretty[128];
            sanitize_name(name, pretty, sizeof pretty);
            int dup = 0;
            for (int j = 0; j < c; j++) if (!strcmp(out[j].name, pretty)) dup = 1;
            if (dup) continue;
            found_t *f = &out[c++];
            snprintf(f->name, sizeof f->name, "%s", pretty);
            snprintf(f->uri, sizeof f->uri, "%s://%s:%d/%s", s[i].tls ? "ipps" : "ipp", inet_ntoa(a), s[i].port,
                     s[i].rp[0] ? s[i].rp : "ipp/print");
            snprintf(f->make, sizeof f->make, "%s", s[i].ty[0] ? s[i].ty : name);
            snprintf(f->pdl, sizeof f->pdl, "%s", s[i].pdl);
        }
    }
    return c;
}
