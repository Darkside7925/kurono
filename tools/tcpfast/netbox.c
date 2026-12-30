// netbox: the wire between a qemu guest (unix stream netdev) and a tap inside its own network
// namespace, whose linux kernel is the tcp peer. delays, loses, reorders, rate limits, and can act
// as an older peer. counts retransmits as they leave their sender.
//   netbox SOCK TAP CTLFILE STATFILE
// CTLFILE, reread when it changes: "delay=MS loss=PERMILLE reorder=PERMILLE rate=MBIT buf=KB
// nowscale=0|1 shrink=BYTES ra=0|1" (delay is one way, per direction)
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define QN 16384
struct frame { uint64_t due; int len; uint8_t d[1600]; };
struct fifo { struct frame *f; unsigned h, t; };
struct dir { struct fifo main, late; uint64_t line_free; uint64_t frames, bytes, datasegs, retrans, dropped, qdrop, reordered; };
static struct dir D[2];   // 0 guest to peer, 1 peer to guest

static int c_delay, c_loss, c_reorder, c_rate, c_buf = 512, c_nowscale, c_nosack, c_shrink, c_ra = 1;

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000u; }

struct flow { uint32_t key; uint32_t hi; int set; };
static struct flow flows[2][4096];

static uint16_t fold(uint32_t s) { while (s >> 16) s = (s & 0xffff) + (s >> 16); return (uint16_t)s; }
// incremental checksum fix for one 16 bit word at an even offset (rfc 1624)
static void fix16(uint8_t *sum, uint8_t *word, uint16_t nv) {
    uint16_t old = (word[0] << 8) | word[1], hc = (sum[0] << 8) | sum[1];
    uint32_t s = (uint16_t)~hc + (uint16_t)~old + nv;
    hc = ~fold(s);
    word[0] = nv >> 8; word[1] = nv; sum[0] = hc >> 8; sum[1] = hc;
}

static void inspect(int dir, uint8_t *p, int n) {
    if (n < 14) return;
    int et = (p[12] << 8) | p[13], l4, l4len;
    uint8_t *ip = p + 14;
    uint32_t h;
    if (et == 0x0800 && n >= 34 && ip[9] == 6) {
        int ihl = (ip[0] & 15) * 4; l4 = 14 + ihl; l4len = ((ip[2] << 8) | ip[3]) - ihl;
        memcpy(&h, ip + 12, 4);
    } else if (et == 0x86dd && n >= 54 && ip[6] == 6) {
        l4 = 54; l4len = (ip[4] << 8) | ip[5];
        memcpy(&h, ip + 8 + 12, 4);
    } else return;
    if (l4len < 20 || l4 + l4len > n) return;
    uint8_t *t = p + l4;
    int off = (t[12] >> 4) * 4;
    if (off < 20 || off > l4len) return;
    int dlen = l4len - off;
    uint32_t seq; memcpy(&seq, t + 4, 4); seq = ntohl(seq);
    uint32_t key; memcpy(&key, t, 4);
    key ^= h;
    struct flow *f = &flows[dir][(key * 2654435761u) >> 20];
    if (t[13] & 2) { f->set = 0; }
    if (dlen > 0) {
        D[dir].datasegs++;
        if (f->set && f->key == key && (int32_t)(seq - f->hi) < 0) D[dir].retrans++;
        if (!f->set || f->key != key || (int32_t)(seq + dlen - f->hi) > 0) { f->key = key; f->hi = seq + dlen; f->set = 1; }
    }
    // an older peer: the option is turned into nops on both syns, so neither side uses it
    if (t[13] & 2) {
        for (int i = 20; i < off;) {
            if (t[i] == 0) break;
            if (t[i] == 1) { i++; continue; }
            if (i + 1 >= off || t[i + 1] < 2 || i + t[i + 1] > off) break;
            int len = t[i + 1];
            if ((c_nowscale && t[i] == 3) || (c_nosack && t[i] == 4)) {
                for (int k = i; k < i + len; k++) {
                    int w = k & ~1;
                    uint16_t nv = (t[w] << 8) | t[w + 1];
                    nv = (k & 1) ? (nv & 0xff00) | 1 : (nv & 0x00ff) | 0x0100;
                    fix16(t + 16, t + w, nv);
                }
            }
            i += len;
        }
    }
    if (dir != 1) return;
    if (c_shrink && !(t[13] & 2)) {
        // a peer that takes window back: every other 200 ms it offers only c_shrink units
        uint16_t w = (t[14] << 8) | t[15];
        if ((now_us() / 200000u) & 1) { if (w > c_shrink) fix16(t + 16, t + 14, c_shrink); }
    }
}

static FILE *pcap; static int pcap_left = 40000;
static void capture(const uint8_t *p, int n) {
    if (!pcap || pcap_left <= 0) return;
    pcap_left--;
    uint64_t t = now_us(); uint32_t h[4] = {(uint32_t)(t / 1000000u), (uint32_t)(t % 1000000u), (uint32_t)(n > 96 ? 96 : n), (uint32_t)n};
    fwrite(h, 4, 4, pcap); fwrite(p, 1, h[2], pcap);
}

static int rnd(int permille) { return permille > 0 && (rand() % 1000) < permille; }

static void enqueue(int dir, const uint8_t *p, int n) {
    struct dir *d = &D[dir];
    if (n > 1600 || n < 14) return;
    int tcp = (p[12] == 0x08 && p[13] == 0 && p[23] == 6) || (p[12] == 0x86 && p[13] == 0xdd && p[20] == 6);
    uint64_t now = now_us();
    if (tcp && rnd(c_loss)) { d->dropped++; return; }
    uint64_t due = now + (uint64_t)c_delay * 1000u;
    if (c_rate) {
        uint64_t start = d->line_free > now ? d->line_free : now;
        if ((start - now) * c_rate / 8 > (uint64_t)c_buf * 1024u) { d->qdrop++; return; }
        d->line_free = start + (uint64_t)n * 8u / c_rate;
        due = d->line_free + (uint64_t)c_delay * 1000u;
    }
    struct fifo *q = &d->main;
    if (tcp && rnd(c_reorder)) { q = &d->late; due += 2000 + rand() % 3000; d->reordered++; }
    if (q->t - q->h >= QN) { d->qdrop++; return; }
    struct frame *f = &q->f[q->t++ % QN];
    f->due = due; f->len = n; memcpy(f->d, p, n);
    d->frames++; d->bytes += n;
}

static struct frame *head(int dir) {
    struct dir *d = &D[dir];
    struct frame *a = d->main.h != d->main.t ? &d->main.f[d->main.h % QN] : 0;
    struct frame *b = d->late.h != d->late.t ? &d->late.f[d->late.h % QN] : 0;
    if (a && b) return a->due <= b->due ? a : b;
    return a ? a : b;
}
static void pop(int dir, struct frame *f) {
    struct dir *d = &D[dir];
    if (d->main.h != d->main.t && f == &d->main.f[d->main.h % QN]) d->main.h++; else d->late.h++;
}

static void send_ra(const uint8_t *tapmac) {
    uint8_t p[14 + 40 + 16 + 32 + 8] = {0x33, 0x33, 0, 0, 0, 1};
    memcpy(p + 6, tapmac, 6); p[12] = 0x86; p[13] = 0xdd;
    uint8_t *ip = p + 14, *m = ip + 40;
    int ml = 16 + 32 + 8;
    ip[0] = 0x60; ip[5] = ml; ip[6] = 58; ip[7] = 255;
    ip[8] = 0xfe; ip[9] = 0x80; ip[23] = 1;              // fe80::1
    ip[24] = 0xff; ip[25] = 0x02; ip[39] = 1;            // ff02::1
    m[0] = 134; m[4] = 64; m[6] = 0x07; m[7] = 0x08;     // router lifetime 1800
    uint8_t *o = m + 16;
    o[0] = 3; o[1] = 4; o[2] = 64; o[3] = 0xc0;
    memset(o + 4, 0, 8); o[4 + 3] = 0x10; o[8 + 3] = 0x10;   // lifetimes
    o[16] = 0xfd; o[17] = 0; o[19] = 1;                  // fd00:1::/64
    o += 32; o[0] = 1; o[1] = 1; memcpy(o + 2, tapmac, 6);
    uint32_t s = 58 + ml;
    for (int i = 8; i < 40; i += 2) s += (ip[i] << 8) | ip[i + 1];
    for (int i = 0; i < ml; i += 2) s += (m[i] << 8) | m[i + 1];
    uint16_t c = ~fold(s); m[2] = c >> 8; m[3] = c;
    enqueue(1, p, sizeof(p));
}

static void readctl(const char *path) {
    static struct timespec last;
    struct stat st;
    if (stat(path, &st) || (st.st_mtim.tv_sec == last.tv_sec && st.st_mtim.tv_nsec == last.tv_nsec)) return;
    last = st.st_mtim;
    char b[256] = {0}; int fd = open(path, O_RDONLY); if (fd < 0) return;
    if (read(fd, b, sizeof(b) - 1) < 0) b[0] = 0;
    close(fd);
    c_delay = c_loss = c_reorder = c_rate = c_nowscale = c_nosack = c_shrink = 0; c_buf = 512;
    for (char *t = strtok(b, " \n&,"); t; t = strtok(0, " \n&,")) {
        char *e = strchr(t, '='); if (!e) continue; *e = 0; int v = atoi(e + 1);
        if (!strcmp(t, "delay")) c_delay = v; else if (!strcmp(t, "loss")) c_loss = v;
        else if (!strcmp(t, "reorder")) c_reorder = v; else if (!strcmp(t, "rate")) c_rate = v;
        else if (!strcmp(t, "buf")) c_buf = v; else if (!strcmp(t, "nowscale")) c_nowscale = v; else if (!strcmp(t, "nosack")) c_nosack = v;
        else if (!strcmp(t, "shrink")) c_shrink = v; else if (!strcmp(t, "ra")) c_ra = v;
    }
}

static volatile sig_atomic_t stop;
static void onsig(int s) { (void)s; stop = 1; }

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    signal(SIGTERM, onsig); signal(SIGINT, onsig); signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < 2; i++) {
        D[i].main.f = calloc(QN, sizeof(struct frame));
        D[i].late.f = calloc(QN, sizeof(struct frame));
    }
    int tap = open("/dev/net/tun", O_RDWR);
    struct ifreq ifr = {0};
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI; strncpy(ifr.ifr_name, argv[2], IFNAMSIZ - 1);
    if (tap < 0 || ioctl(tap, TUNSETIFF, &ifr)) { perror("tap"); return 1; }
    uint8_t tapmac[6] = {0x52, 0x54, 0, 0x12, 0x35, 0x02};
    { struct ifreq h = ifr; if (!ioctl(tap, SIOCGIFHWADDR, &h)) memcpy(tapmac, h.ifr_hwaddr.sa_data, 6); }
    fcntl(tap, F_SETFL, O_NONBLOCK);
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {AF_UNIX, {0}}; strncpy(a.sun_path, argv[1], sizeof(a.sun_path) - 1);
    unlink(argv[1]);
    if (bind(ls, (void *)&a, sizeof(a)) || listen(ls, 1)) { perror("sock"); return 1; }
    int q = accept(ls, 0, 0);
    if (q < 0) return 1;
    int sz = 1 << 18; setsockopt(q, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    fcntl(q, F_SETFL, O_NONBLOCK);
    static uint8_t in[1 << 16]; int inlen = 0;
    static uint8_t out[4 + 1600]; int outlen = 0, outpos = 0;
    if (getenv("NETBOX_PCAP")) {
        pcap = fopen(getenv("NETBOX_PCAP"), "w");
        uint32_t g[6] = {0xa1b2c3d4, 0x00040002, 0, 0, 96, 1};
        if (pcap) fwrite(g, 4, 6, pcap);
    }
    uint64_t next_ctl = 0, next_ra = now_us() + 3000000u;
    while (!stop) {
        uint64_t now = now_us();
        if (now >= next_ctl) {
            next_ctl = now + 20000;
            readctl(argv[3]);
            static uint64_t next_stat;
            if (now >= next_stat) {
                next_stat = now + 100000;
                FILE *f = fopen(argv[4], "w");
                if (f) {
                    fprintf(f, "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                        (unsigned long long)D[0].datasegs, (unsigned long long)D[0].retrans,
                        (unsigned long long)D[1].datasegs, (unsigned long long)D[1].retrans,
                        (unsigned long long)D[0].dropped, (unsigned long long)D[1].dropped,
                        (unsigned long long)D[0].qdrop, (unsigned long long)D[1].qdrop,
                        (unsigned long long)D[0].reordered, (unsigned long long)D[1].reordered);
                    fclose(f);
                }
            }
        }
        if (c_ra && now >= next_ra) { next_ra = now + 3000000u; send_ra(tapmac); }
        // due frames out
        struct frame *f;
        while ((f = head(0)) && f->due <= now) {
            if (write(tap, f->d, f->len) < 0 && errno == EAGAIN) break;
            pop(0, f);
        }
        for (;;) {
            if (outpos < outlen) {
                int w = write(q, out + outpos, outlen - outpos);
                if (w < 0) { if (errno == EAGAIN) break; stop = 1; break; }
                outpos += w;
                continue;
            }
            f = head(1);
            if (!f || f->due > now) break;
            uint32_t l = htonl(f->len); memcpy(out, &l, 4); memcpy(out + 4, f->d, f->len);
            outlen = 4 + f->len; outpos = 0; pop(1, f);
        }
        uint64_t wake = now + 20000;
        for (int i = 0; i < 2; i++) if ((f = head(i)) && f->due < wake && !(i == 1 && outpos < outlen)) wake = f->due;
        struct pollfd pf[2] = {{q, POLLIN | (outpos < outlen ? POLLOUT : 0), 0}, {tap, POLLIN, 0}};
        uint64_t us = wake > now ? wake - now : 0;
        struct timespec ts = {us / 1000000u, (us % 1000000u) * 1000u};
        ppoll(pf, 2, &ts, 0);
        if (pf[0].revents & (POLLIN | POLLHUP)) {
            int r = read(q, in + inlen, sizeof(in) - inlen);
            if (r == 0) break;
            if (r > 0) inlen += r;
            int p = 0;
            while (inlen - p >= 4) {
                uint32_t l; memcpy(&l, in + p, 4); l = ntohl(l);
                if (l > 9000) { fprintf(stderr, "netbox: bad frame length %u\n", l); return 1; }
                if (inlen - p < 4 + (int)l) break;
                capture(in + p + 4, l); inspect(0, in + p + 4, l);
                enqueue(0, in + p + 4, l);
                p += 4 + l;
            }
            memmove(in, in + p, inlen - p); inlen -= p;
        }
        if (pf[1].revents & POLLIN) {
            uint8_t b[1700]; int r;
            for (int k = 0; k < 64 && (r = read(tap, b, sizeof(b))) > 0; k++) { capture(b, r); inspect(1, b, r); enqueue(1, b, r); }
        }
    }
    if (pcap) fclose(pcap);
    return 0;
}
