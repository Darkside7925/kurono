// pulseplay [SECS] [TLENGTH_MS] [SOCKET] - plays a tone the way cubeb does (float32 stereo
// 48 kHz, minreq a quarter of tlength, latency polled every 100 ms) and says how much of
// real time was played. Speaks the native protocol itself, so the same static binary runs
// on Kurono and on a Linux with PulseAudio.
// pulseplay SECS TLENGTH_MS SOCKET KEEP_MS [BURST_MS]: does not wait for requests but keeps
// KEEP_MS queued by the read index, as a media player does (TLENGTH_MS 0 = names no size).
// BURST_MS: writes at the clock's pace like a call instead, and that much at once after 8 s.
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static void be32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t rbe32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t rbe64(const uint8_t* p) { return (uint64_t)rbe32(p) << 32 | rbe32(p + 4); }
static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static uint8_t cmd[1024];
static int cl, fd;
static void u32(uint32_t v) { cmd[cl++] = 'L'; be32(cmd + cl, v); cl += 4; }
static void bol(int v) { cmd[cl++] = v ? '1' : '0'; }
static void str(const char* s) { cmd[cl++] = 't'; strcpy((char*)cmd + cl, s); cl += strlen(s) + 1; }

static void write_all(const void* p, size_t n) {
    const uint8_t* b = p;
    while (n) {
        ssize_t w = write(fd, b, n);
        if (w <= 0) { perror("write"); exit(1); }
        b += w; n -= w;
    }
}
static void send_cmd(void) {
    uint8_t h[20] = {0};
    be32(h, cl); be32(h + 4, 0xFFFFFFFFu);
    write_all(h, 20); write_all(cmd, cl);
}

static uint8_t rx[65536];
static int rxl;
static int next_packet(uint8_t** payload, uint32_t* chan, int wait_ms) {
    for (;;) {
        if (rxl >= 20 && rxl >= (int)(20 + rbe32(rx))) {
            *payload = rx + 20; *chan = rbe32(rx + 4);
            return rbe32(rx);
        }
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, wait_ms) <= 0) return -1;
        ssize_t n = read(fd, rx + rxl, sizeof rx - rxl);
        if (n <= 0) { fprintf(stderr, "server gone\n"); exit(1); }
        rxl += n;
    }
}
static void consume(int plen) { memmove(rx, rx + 20 + plen, rxl - 20 - plen); rxl -= 20 + plen; }
static uint8_t* reply(uint32_t tag, int* len) {
    for (;;) {
        uint8_t* p; uint32_t ch;
        int n = next_packet(&p, &ch, 3000);
        if (n < 0) { fprintf(stderr, "no reply to %u\n", tag); exit(1); }
        uint32_t c = rbe32(p + 1), t = rbe32(p + 6);
        if (t == tag && c == 0) { fprintf(stderr, "error %u on %u\n", rbe32(p + 11), tag); exit(1); }
        if (t == tag && c == 2) { *len = n; return p; }
        consume(n);
    }
}

int main(int argc, char** argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 30, tl_ms = argc > 2 ? atoi(argv[2]) : 50;
    const char* path = argc > 3 ? argv[3] : "/system/run/user/1000/pulse/native";
    const int rate = 48000, fb = 8;
    const int keep_ms = argc > 4 ? atoi(argv[4]) : 0, burst_ms = argc > 5 ? atoi(argv[5]) : 0;
    const uint32_t tlength = tl_ms ? rate * fb / 1000 * tl_ms : 0xFFFFFFFFu, minreq = tl_ms ? tlength / 4 : 0xFFFFFFFFu;
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    for (int i = 0; connect(fd, (struct sockaddr*)&sa, sizeof sa) < 0; i++) {
        if (i > 40) { perror("connect"); return 1; }
        usleep(250000);
    }
    int n;
    cl = 0; u32(8); u32(1); u32(13); cmd[cl++] = 'x'; be32(cmd + cl, 256); cl += 4;
    memset(cmd + cl, 0, 256); cl += 256; send_cmd(); reply(1, &n); consume(n);
    cl = 0; u32(9); u32(2); cmd[cl++] = 'P'; cmd[cl++] = 'N'; send_cmd(); reply(2, &n); consume(n);
    cl = 0; u32(3); u32(3); str("pulseplay");
    cmd[cl++] = 'a'; cmd[cl++] = 5; cmd[cl++] = 2; be32(cmd + cl, rate); cl += 4;       // float32le stereo
    cmd[cl++] = 'm'; cmd[cl++] = 2; cmd[cl++] = 1; cmd[cl++] = 2;
    u32(0xFFFFFFFFu); cmd[cl++] = 'N';
    u32(0xFFFFFFFFu); bol(0); u32(tlength); u32(0xFFFFFFFFu); u32(minreq); u32(0);
    cmd[cl++] = 'v'; cmd[cl++] = 2; be32(cmd + cl, 0x10000); cl += 4; be32(cmd + cl, 0x10000); cl += 4;
    for (int i = 0; i < 7; i++) bol(0);          // the v12 flags
    bol(0); bol(1); cmd[cl++] = 'P'; cmd[cl++] = 'N';   // v13: not muted, adjust latency
    send_cmd();
    uint8_t* p = reply(3, &n);
    uint32_t chan = rbe32(p + 11), missing = rbe32(p + 21);
    printf("pplay open tlength=%u got_tlength=%u prebuf=%u minreq=%u\n", tlength, rbe32(p + 31), rbe32(p + 36), rbe32(p + 41));
    fflush(stdout);
    consume(n);

    static uint8_t pkt[20 + 8192];
    double ph = 0, inc = 2 * M_PI * 440 / rate;
    uint64_t want = missing, written = 0, reqs = 0, under = 0, gap_max = 0, over20 = 0;
    int64_t t0 = now_us(), last_req = t0, last_lat = t0;
    // read index samples: after 2 s of warm up, and the last one
    int64_t r0 = -1, r0_at = 0, r1 = 0, r1_at = 0;
    uint64_t lat_sum = 0, lat_n = 0;
    uint32_t tag = 10;
    int64_t rnow = 0, rnow_at = t0, rh = 0, rh_at = 0;     // the read index, and what it was at half time
    while (now_us() - t0 < (int64_t)secs * 1000000) {
        if (keep_ms) {
            int64_t at = now_us(), depth = (int64_t)rate * fb / 1000 * keep_ms;
            int64_t to = rnow + (at - rnow_at) * rate / 1000000 * fb + depth;
            if (burst_ms) to = (at - t0) * rate / 1000000 * fb + depth + (at - t0 > 8000000 ? (int64_t)rate * fb / 1000 * burst_ms : 0);
            want = to > (int64_t)written ? (to - written) & ~7ull : 0;
        }
        while (want >= 8) {
            uint32_t chunk = want > 8192 ? 8192 : want & ~7u;
            float* s = (float*)(pkt + 20);
            for (uint32_t i = 0; i < chunk / 8; i++) { s[2 * i] = s[2 * i + 1] = 0.4f * sinf(ph); ph += inc; }
            memset(pkt, 0, 20); be32(pkt, chunk); be32(pkt + 4, chan);
            write_all(pkt, 20 + chunk);
            written += chunk; want -= chunk;
        }
        if (now_us() - last_lat >= 100000) {
            struct timeval tv; gettimeofday(&tv, 0);
            last_lat = now_us();
            cl = 0; u32(14); u32(++tag); u32(chan); cmd[cl++] = 'T'; be32(cmd + cl, tv.tv_sec); cl += 4; be32(cmd + cl, tv.tv_usec); cl += 4;
            send_cmd();
        }
        uint32_t ch;
        int w = next_packet(&p, &ch, 20);
        if (w < 0) continue;
        if (ch == 0xFFFFFFFFu) {
            uint32_t c = rbe32(p + 1);
            if (c == 61) {                                   // request
                want += rbe32(p + 16);
                int64_t t = now_us();
                if (reqs && t - t0 > 2000000) {
                    uint64_t g = t - last_req;
                    if (g > gap_max) gap_max = g;
                    if (g > (uint64_t)tl_ms * 1000) over20++;
                }
                last_req = t; reqs++;
            } else if (c == 63) {                            // underflow
                if (now_us() - t0 > 2000000) under++;
            } else if (c == 2 && rbe32(p + 6) > 10) {        // latency
                // usec sink, usec source, bool playing, timeval, timeval, s64 write, s64 read
                int o = 10;
                uint64_t sink_us = rbe64(p + o + 1);
                o += 9 + 9 + 1 + 9 + 9;
                int64_t rd = (int64_t)rbe64(p + o + 9 + 1);
                int64_t t = now_us();
                rnow = rd; rnow_at = t;
                if (!rh_at && t - t0 > (int64_t)secs * 500000) { rh = rd; rh_at = t; }
                if (t - t0 > 2000000) {
                    if (r0 < 0) { r0 = rd; r0_at = t; }
                    r1 = rd; r1_at = t; lat_sum += sink_us; lat_n++;
                }
            }
        }
        consume(w);
    }
    double wall = (now_us() - t0) / 1e6;
    double played = r1_at > r0_at ? (r1 - r0) / (double)(rate * fb) / ((r1_at - r0_at) / 1e6) * 100 : 0;
    if (keep_ms) printf("pplay keep=%d second_half_pct=%.1f queued_ms=%lld\n", keep_ms,
                        rh_at && r1_at > rh_at ? (r1 - rh) / (double)(rate * fb) / ((r1_at - rh_at) / 1e6) * 100 : 0,
                        (long long)((int64_t)written - r1) * 1000 / (rate * fb));
    printf("pplay wall=%.1f written_s=%.2f played_pct=%.1f requests=%llu underflows=%llu req_gap_max_ms=%llu req_gaps_over_tlength=%llu sink_latency_ms=%llu\n",
           wall, written / (double)(rate * fb), played, (unsigned long long)reqs, (unsigned long long)under,
           (unsigned long long)gap_max / 1000, (unsigned long long)over20, (unsigned long long)(lat_n ? lat_sum / lat_n / 1000 : 0));
    return 0;
}
