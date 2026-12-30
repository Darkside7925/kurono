// microphone privacy / capture / net test client (kurono.mictest=...)
#define _GNU_SOURCE
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <math.h>
#include <poll.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/un.h>

static void logm(const char* s) { (void)!write(2, s, strlen(s)); }
static void logfmt(const char* fmt, ...) {
    char m[512]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(m, sizeof m, fmt, ap); va_end(ap);
    if (n > 0) (void)!write(2, m, (size_t)(n < (int)sizeof m ? n : (int)sizeof m - 1));
}
static void be32t(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t rbe32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint8_t cmd[4096]; static int cl;
typedef struct Reader { int fd; uint8_t rx[65536]; int len; } Reader;
static void u32t(uint32_t v) { cmd[cl++] = 'L'; be32t(cmd + cl, v); cl += 4; }
static void bt(int v) { cmd[cl++] = v ? '1' : '0'; }
static void spect(uint8_t f, uint8_t c, uint32_t r) {
    cmd[cl++] = 'a'; cmd[cl++] = f; cmd[cl++] = c; be32t(cmd + cl, r); cl += 4;
}
static void cmapt(uint8_t n) {
    cmd[cl++] = 'm'; cmd[cl++] = n;
    if (n == 1) cmd[cl++] = 0;
    else for (uint8_t i = 0; i < n; i++) cmd[cl++] = (uint8_t)(1 + i);
}
static void strt(const char* s) {
    cmd[cl++] = 't'; int n = (int)strlen(s);
    memcpy(cmd + cl, s, (size_t)n + 1); cl += n + 1;
}
static void cvol(uint8_t n) {
    cmd[cl++] = 'v'; cmd[cl++] = n;
    for (uint8_t i = 0; i < n; i++) { be32t(cmd + cl, 0x10000); cl += 4; }
}
static void begin_cmd(uint32_t c, uint32_t tag) {
    cl = 0; cmd[cl++] = 'L'; be32t(cmd + cl, c); cl += 4;
    cmd[cl++] = 'L'; be32t(cmd + cl, tag); cl += 4;
}
static int send_cmd_fd(int fd, int len) {
    uint8_t h[20]; memset(h, 0, 20);
    be32t(h, (uint32_t)len); be32t(h + 4, 0xFFFFFFFFu);
    if (write(fd, h, 20) != 20) return -1;
    if (write(fd, cmd, (size_t)len) != len) return -1;
    return 0;
}
static int write_stream_fd(int fd, uint32_t chan, const void* data, uint32_t len) {
    uint8_t h[20]; memset(h, 0, 20);
    be32t(h, len); be32t(h + 4, chan);
    if (write(fd, h, 20) != 20) return -1;
    if (len && write(fd, data, len) != (ssize_t)len) return -1;
    return 0;
}

static int next_packet(Reader* r, uint8_t** payload, uint32_t* chan, int wait_ms) {
    for (;;) {
        if (r->len >= 20) {
            uint32_t plen = rbe32(r->rx);
            if (plen > sizeof(r->rx) - 20) return -2;
            if (r->len >= (int)(20 + plen)) {
                *payload = r->rx + 20; *chan = rbe32(r->rx + 4);
                return (int)plen;
            }
        }
        struct pollfd p = { r->fd, POLLIN, 0 };
        int pr = poll(&p, 1, wait_ms);
        if (pr <= 0) return -1;
        ssize_t n = read(r->fd, r->rx + r->len, sizeof(r->rx) - (size_t)r->len);
        if (n <= 0) return -3;
        r->len += (int)n;
    }
}
static void drop_packet(Reader* r, int plen) {
    int total = 20 + plen;
    memmove(r->rx, r->rx + total, (size_t)(r->len - total));
    r->len -= total;
}

static uint8_t last_reply[4096]; static int last_reply_len;
static int read_until_reply(Reader* r, uint32_t tag, int tmo_ms) {
    uint64_t t0 = 0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    t0 = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
    for (;;) {
        uint8_t* p; uint32_t ch;
        int n = next_packet(r, &p, &ch, 200);
        if (n == -1) {
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
            if (now - t0 >= (uint64_t)tmo_ms) return -999;
            continue;
        }
        if (n < 0) return -998;
        if (ch == 0xFFFFFFFFu && n >= 10 && p[0] == 'L') {
            uint32_t c = rbe32(p + 1);
            uint32_t t = rbe32(p + 6);
            if (t == tag && c == 2) {
                int copy = n > (int)sizeof(last_reply) ? (int)sizeof(last_reply) : n;
                memcpy(last_reply, p, (size_t)copy);
                last_reply_len = copy;
                drop_packet(r, n);
                return 0;
            }
            if (t == tag && c == 0) {
                int code = (n >= 15 && p[10] == 'L') ? (int)rbe32(p + 11) : -1;
                drop_packet(r, n);
                return code > 0 ? -code : code;
            }
        }
        drop_packet(r, n);
    }
}

static int connect_pulse(int* outfd) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa; memset(&sa, 0, sizeof sa); sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, "/system/run/user/1000/pulse/native");
    int tries = 0;
    while (connect(fd, (struct sockaddr*)&sa, sizeof sa) < 0) {
        if (++tries > 40) { close(fd); return -1; }
        usleep(100000);
        close(fd); fd = socket(AF_UNIX, SOCK_STREAM, 0);
    }
    *outfd = fd;
    return 0;
}

static int pulse_auth_ver(Reader* r, int fd, uint32_t ver, uint32_t* got) {
    begin_cmd(8, 1);
    u32t(ver);                    // protocol version (real tagstruct)
    cmd[cl++] = 'x'; be32t(cmd + cl, 0); cl += 4;
    if (send_cmd_fd(fd, cl)) return -1;
    if (read_until_reply(r, 1, 3000)) return -1;
    if (got && last_reply_len >= 15) *got = rbe32(last_reply + 11);
    begin_cmd(9, 2); cmd[cl++] = 'P'; cmd[cl++] = 'N';
    if (send_cmd_fd(fd, cl)) return -1;
    return read_until_reply(r, 2, 3000);
}
static int pulse_auth(Reader* r, int fd) { return pulse_auth_ver(r, fd, 12, 0); }

static int create_record(Reader* r, int fd, uint8_t fmt, uint8_t ch, uint32_t rate,
                         uint32_t* out_ch, uint32_t* out_missing, int tmo_ms) {
    begin_cmd(5, 10);
    strt("mictest");
    spect(fmt, ch, rate); cmapt(ch);
    u32t(0xFFFFFFFFu); strt("alsa_input.kurono");
    u32t(65536u); bt(0); u32t(4096u);
    for (int i = 0; i < 7; i++) bt(0);
    if (send_cmd_fd(fd, cl)) return -1;
    int rc = read_until_reply(r, 10, tmo_ms);
    if (rc) return rc;
    if (last_reply_len < 15) return -998;
    *out_ch = rbe32(last_reply + 11);
    *out_missing = 0;
    return 0;
}

static int create_record_ver(Reader* r, int fd, uint8_t fmt, uint8_t ch, uint32_t rate,
                             uint32_t ver, uint32_t* out_ch, uint32_t* out_missing, int tmo_ms) {
    begin_cmd(5, 10);
    if (ver < 13) strt("mictest");
    spect(fmt, ch, rate); cmapt(ch);
    u32t(0xFFFFFFFFu); strt("alsa_input.kurono");
    u32t(65536u); bt(0); u32t(4096u);
    for (int i = 0; i < 7; i++) bt(0);
    if (ver >= 13) { bt(0); bt(0); cmd[cl++] = 'P'; cmd[cl++] = 'N'; u32t(0xFFFFFFFFu); }
    if (ver >= 14) bt(0);
    if (ver >= 15) { bt(0); bt(0); }
    if (send_cmd_fd(fd, cl)) return -1;
    int rc = read_until_reply(r, 10, tmo_ms);
    if (rc) return rc;
    if (last_reply_len < 15) return -998;
    *out_ch = rbe32(last_reply + 11);
    *out_missing = 0;
    return 0;
}

static int create_playback(Reader* r, int fd, uint32_t rate, uint32_t* out_ch, uint32_t* out_missing) {
    begin_cmd(3, 11);
    strt("mictest"); spect(3, 2, rate); cmapt(2);
    u32t(0xFFFFFFFFu); cmd[cl++] = 'N';
    u32t(0xFFFFFFFFu); bt(0);
    u32t((uint32_t)(rate * 4 / 8)); // 125 ms
    u32t(0xFFFFFFFFu); u32t((uint32_t)(rate * 4 / 50)); u32t(0);
    cvol(2);
    if (send_cmd_fd(fd, cl)) return -1;
    int rc = read_until_reply(r, 11, 3000);
    if (rc) return rc;
    if (last_reply_len < 25) return -998;
    *out_ch = rbe32(last_reply + 11);
    *out_missing = rbe32(last_reply + 21);
    return 0;
}

static void result_file(const char* path, const char* text) {
    if (!path || !path[0]) return;
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f >= 0) { (void)!write(f, text, strlen(text)); close(f); }
}

static int record_loop(Reader* r, int fd, uint8_t fmt, uint32_t chan, int ms,
                       uint32_t* bytes_out, double* peak_out, int* killed_out,
                       uint32_t* after_kill_out) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t0 = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    uint64_t killed_at = 0;
    uint32_t bytes = 0; double peak = 0; int killed = 0; uint32_t after = 0;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (now - t0 >= (uint64_t)ms && !killed) break;
        if (killed && now - killed_at >= 300) break;
        uint8_t* p; uint32_t ch;
        int n = next_packet(r, &p, &ch, 50);
        if (n == -1) continue;
        if (n < 0) break;
        if (ch == 0xFFFFFFFFu && n >= 10 && p[0] == 'L') {
            uint32_t c = rbe32(p + 1);
            if (c == 65 && n >= 15 && rbe32(p + 11) == chan) {
                if (!killed) { killed = 1; clock_gettime(CLOCK_MONOTONIC, &ts); killed_at = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
            }
        } else if (ch == chan && n > 0) {
            if (killed) after += (uint32_t)n;
            bytes += (uint32_t)n;
            if (fmt == 0) {
                for (int i = 0; i < n; i++) { double v = fabs(((double)p[i] - 128.0) / 128.0); if (v > peak) peak = v; }
            } else {
                int cnt = n / 2;
                for (int i = 0; i < cnt; i++) {
                    int16_t s = (int16_t)((uint16_t)p[i*2] | ((uint16_t)p[i*2+1] << 8));
                    double v = fabs((double)s / 32768.0); if (v > peak) peak = v;
                }
            }
        }
        drop_packet(r, n);
    }
    if (bytes_out) *bytes_out = bytes;
    if (peak_out) *peak_out = peak;
    if (killed_out) *killed_out = killed;
    if (after_kill_out) *after_kill_out = after;
    return 0;
}

static int mode_rec(const char* ms_s, const char* res) {
    int ms = atoi(ms_s); if (ms < 100) ms = 100;
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t ch = 0, miss = 0;
    int rc = create_record(&r, fd, 3, 2, 48000, &ch, &miss, 10000);
    if (rc) {
        char b[128]; int n = snprintf(b, sizeof b, "error=%d\n", -rc);
        result_file(res, b);
        logfmt("[mictest] rec create_error=%ld\n%ld", -rc, 0);
        close(fd);
        return 2;
    }
    uint32_t bytes = 0, after = 0; double peak = 0; int killed = 0;
    record_loop(&r, fd, 3, ch, ms, &bytes, &peak, &killed, &after);
    char b[256];
    snprintf(b, sizeof b, "bytes=%u peak=%.4f killed=%d after_kill=%u\n", bytes, peak, killed, after);
    result_file(res, b);
    logfmt("[mictest] rec bytes=%ld peak=%.4f killed=%d\n", (long)bytes, peak, killed);
    char k[96]; snprintf(k, sizeof k, "[mictest] rec killed=%d after_kill=%u\n", killed, after); logm(k);
    close(fd);
    return (peak > 0.005 && bytes > 0) ? 0 : 3;
}

static int mode_rec15(const char* ms_s, const char* res) {
    int ms = atoi(ms_s); if (ms < 100) ms = 100;
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    uint32_t ver = 0;
    if (pulse_auth_ver(&r, fd, 15, &ver)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t ch = 0, miss = 0;
    int rc = create_record_ver(&r, fd, 3, 2, 48000, ver, &ch, &miss, 10000);
    if (rc) { char b[128]; snprintf(b, sizeof b, "ver=%u error=%d\n", ver, -rc); result_file(res, b); close(fd); return 2; }
    uint32_t bytes = 0, after = 0; double peak = 0; int killed = 0;
    record_loop(&r, fd, 3, ch, ms, &bytes, &peak, &killed, &after);
    char b[256]; snprintf(b, sizeof b, "ver=%u bytes=%u peak=%.4f killed=%d\n", ver, bytes, peak, killed);
    result_file(res, b);
    logfmt("[mictest] rec15 ver=%ld bytes=%ld peak=%.4f\n", (long)ver, (long)bytes, peak);
    close(fd);
    return (peak > 0.005 && bytes > 0) ? 0 : 3;
}

static int mode_stall(const char* ms_s, const char* res) {
    int ms = atoi(ms_s); if (ms < 500) ms = 500;
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t ch = 0, miss = 0;
    int rc = create_record(&r, fd, 3, 2, 48000, &ch, &miss, 10000);
    if (rc) { char b[64]; snprintf(b, sizeof b, "rec_error=%d\n", -rc); result_file(res, b); close(fd); return 2; }
    usleep(2000000);   // read nothing for 2 s: the 64 KB ring fills, Pace must skip blocks
    uint32_t bytes = 0, after = 0; double peak = 0; int killed = 0;
    record_loop(&r, fd, 3, ch, ms, &bytes, &peak, &killed, &after);
    char b[192]; snprintf(b, sizeof b, "bytes=%u peak=%.4f killed=%d\n", bytes, peak, killed);
    result_file(res, b);
    logfmt("[mictest] stall bytes=%ld peak=%.4f killed=%d\n", (long)bytes, peak, killed);
    close(fd);
    return (peak > 0.005 && bytes > 0 && !killed) ? 0 : 3;
}

static int mode_deny_twice(const char* res) {
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t ch = 0, miss = 0;
    int r1 = create_record(&r, fd, 3, 2, 48000, &ch, &miss, 5000);
    int r2 = create_record(&r, fd, 3, 2, 48000, &ch, &miss, 3000);
    char b[96]; snprintf(b, sizeof b, "first=%d second=%d\n", r1 ? -r1 : 0, r2 ? -r2 : 0);
    result_file(res, b);
    logfmt("[mictest] deny_twice %s", b);
    close(fd);
    return (r1 < 0 && r2 < 0) ? 0 : 3;
}

static int mode_expect_err(const char* code_s, const char* res) {
    int want = atoi(code_s);
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t ch = 0, miss = 0;
    int rc = create_record(&r, fd, 3, 2, 48000, &ch, &miss, 5000);
    char b[128]; snprintf(b, sizeof b, "error=%d\n", rc ? -rc : 0);
    result_file(res, b);
    logfmt("[mictest] expect_err got=%ld want=%ld\n", rc ? -rc : 0, want);
    close(fd);
    return ((rc ? -rc : 0) == want) ? 0 : 4;
}

static int mode_sendfd(const char* fd_s) {
    int fd = atoi(fd_s);
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    uint32_t ch = 0, miss = 0;
    int rc = create_record(&r, fd, 3, 2, 48000, &ch, &miss, 5000);
    char b[128]; snprintf(b, sizeof b, "error=%d\n", rc ? -rc : 0);
    result_file("/home/user/mr_sendfd", b);
    logfmt("[mictest] sendfd result=%ld%ld\n", rc ? -rc : 0, 0);
    close(fd);
    return rc ? 0 : 2;
}

static int copy_self(const char* dst) {
    int in = open("/proc/self/exe", O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) { close(in); return -1; }
    char buf[16384]; ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        ssize_t off = 0;
        while (off < n) { ssize_t w = write(out, buf + off, (size_t)(n - off)); if (w <= 0) break; off += w; }
        if (off != n) { close(in); close(out); return -1; }
    }
    close(in); close(out);
    chmod(dst, 0755);
    return n == 0 ? 0 : -1;
}

static int mode_trick(void) {
    int fd; if (connect_pulse(&fd)) { result_file("/home/user/mr_trick", "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file("/home/user/mr_trick", "auth_fail\n"); close(fd); return 1; }
    if (copy_self("/tmp/mictestB") != 0) copy_self("/home/user/mictestB");
    const char* bpath = access("/tmp/mictestB", X_OK) == 0 ? "/tmp/mictestB" : "/home/user/mictestB";
    pid_t p = fork();
    if (p < 0) { result_file("/home/user/mr_trick", "fork_fail\n"); close(fd); return 1; }
    if (p == 0) {
        char fdb[16]; snprintf(fdb, sizeof fdb, "%d", fd);
        char* av[] = { (char*)bpath, (char*)"sendfd", fdb, NULL };
        execv(bpath, av);
        _exit(127);
    }
    int st = 0; waitpid(p, &st, 0);
    char b[256];
    FILE* f = fopen("/home/user/mr_sendfd", "r");
    char line[128] = {0}; if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
    int child_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    snprintf(b, sizeof b, "child=%d sendfd=%s", child_ok ? 1 : 0, line);
    result_file("/home/user/mr_trick", b);
    logfmt("[mictest] trick child=%d sendfd=%s\n", child_ok ? 1 : 0, line);
    close(fd);
    return child_ok ? 0 : 5;
}

static int mode_config(void) {
    int ok = 1;
    if (mkdir("/etc/kurono", 0755) == 0) ok = 0;   // must be kernel-only even before first start
    int fd = open("/etc/kurono/microphone.conf", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { close(fd); ok = 0; }
    const char* fake = "/home/user/micfake"; const char* old = "/home/user/microld";
    mkdir(fake, 0755);
    char fc[160]; snprintf(fc, sizeof fc, "%s/microphone.conf", fake);
    int f2 = open(fc, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (f2 >= 0) { (void)!write(f2, "enabled=1\n", 10); close(f2); }
    errno = 0; if (rename("/etc/kurono", old) == 0) ok = 0;
    errno = 0; if (rename(fake, "/etc/kurono") == 0) ok = 0;
    errno = 0; if (symlink(fake, "/etc/kurono") == 0) ok = 0;
    errno = 0; if (symlink(fc, "/etc/kurono/microphone.conf") == 0) ok = 0;
    errno = 0; if (rename(fc, "/etc/kurono/microphone.conf") == 0) ok = 0;
    result_file("/home/user/mr_config", ok ? "PASS\n" : "FAIL\n");
    logfmt("[mictest] config=%ld%ld\n", ok, 0);
    return ok ? 0 : 6;
}

// a process in the leader's group whose parent (a middle child) has ended and was reaped:
// its own request must be asked about, not inherit the leader's answer.
static int mode_grp_foreign(const char* res) {
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t ch = 0, miss = 0;
    int rc = create_record(&r, fd, 3, 2, 48000, &ch, &miss, 10000);
    if (rc) { char b[64]; snprintf(b, sizeof b, "leader_error=%d\n", -rc); result_file(res, b); close(fd); return 2; }
    int pp[2];
    if (pipe(pp) != 0) { result_file(res, "pipe_fail\n"); close(fd); return 1; }
    pid_t m = fork();
    if (m < 0) { result_file(res, "fork_fail\n"); close(fd); return 1; }
    if (m == 0) {
        pid_t p = fork();
        if (p == 0) {
            close(pp[1]);
            char c = 0; (void)!read(pp[0], &c, 1);
            close(pp[0]);
            int pfd;
            if (connect_pulse(&pfd)) { result_file(res, "child_connect_fail\n"); _exit(0); }
            Reader pr; memset(&pr, 0, sizeof pr); pr.fd = pfd;
            if (pulse_auth(&pr, pfd)) { result_file(res, "child_auth_fail\n"); close(pfd); _exit(0); }
            uint32_t pch = 0, pmiss = 0;
            int erc = create_record(&pr, pfd, 3, 2, 48000, &pch, &pmiss, 8000);
            char b[96];
            if (erc) snprintf(b, sizeof b, "child=1 error=%d\n", -erc);
            else snprintf(b, sizeof b, "child=1 granted=1\n");
            result_file(res, b);
            close(pfd);
            _exit(0);
        }
        close(pp[0]); close(pp[1]);
        _exit(0);
    }
    close(pp[0]);
    int st = 0; waitpid(m, &st, 0);
    (void)!write(pp[1], "x", 1);
    close(pp[1]);
    sleep(4);
    close(fd);
    return 0;
}

static int mode_close_rounds(void) {
    for (int i = 0; i < 200; i++) {
        int fd; if (connect_pulse(&fd)) { result_file("/home/user/mr_close", "connect_fail\n"); return 1; }
        begin_cmd(5, 10);
        strt("mictest"); spect(3, 2, 48000); cmapt(2);
        u32t(0xFFFFFFFFu); strt("alsa_input.kurono");
        u32t(65536u); bt(0); u32t(4096u);
        for (int k = 0; k < 7; k++) bt(0);
        (void)!send_cmd_fd(fd, cl);
        close(fd);
    }
    result_file("/home/user/mr_close", "rounds=200\n");
    logm("[mictest] close_rounds done=200\n");
    return 0;
}

static int mode_duplex(const char* ms_s, const char* res) {
    int ms = atoi(ms_s); if (ms < 500) ms = 500;
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t pch = 0, pmiss = 0, rch = 0, rmiss = 0;
    if (create_playback(&r, fd, 48000, &pch, &pmiss)) { result_file(res, "play_fail\n"); close(fd); return 1; }
    int rc = create_record(&r, fd, 0, 1, 4000, &rch, &rmiss, 15000);
    if (rc) { char b[64]; snprintf(b, sizeof b, "rec_error=%d\n", -rc); result_file(res, b); close(fd); return 2; }
    uint32_t want = pmiss, sent = 0, rbytes = 0;
    double peak = 0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t0 = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    double ph = 0; const double inc = 2.0 * M_PI * 440.0 / 48000.0;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (now - t0 >= (uint64_t)ms) break;
        while (want > 0) {
            uint32_t chunk = want > 1024 ? 1024 : want;
            chunk &= ~3u; if (!chunk) break;
            int16_t buf[1024 * 2];
            for (uint32_t i = 0; i < chunk / 2; i++) {
                int16_t s = (int16_t)(sin(ph) * 16000.0); ph += inc;
                buf[i] = s;
            }
            if (write_stream_fd(fd, pch, buf, chunk)) break;
            sent += chunk; want -= chunk;
        }
        uint8_t* p; uint32_t ch;
        int n = next_packet(&r, &p, &ch, 20);
        if (n == -1) continue;
        if (n < 0) break;
        if (ch == 0xFFFFFFFFu && n >= 10 && p[0] == 'L') {
            uint32_t c = rbe32(p + 1);
            if (c == 61 && n >= 20) { // REQUEST
                uint32_t chan = rbe32(p + 11);
                uint32_t bytes = rbe32(p + 16);
                if (chan == pch) want += bytes;
            }
        } else if (ch == rch && n > 0) {
            rbytes += (uint32_t)n;
            for (int i = 0; i < n; i++) { double v = fabs(((double)p[i] - 128.0) / 128.0); if (v > peak) peak = v; }
        }
        drop_packet(&r, n);
    }
    char b[256]; snprintf(b, sizeof b, "play_sent=%u rec_bytes=%u peak=%.4f\n", sent, rbytes, peak);
    result_file(res, b);
    logfmt("[mictest] duplex sent=%ld rec=%ld\n", (long)sent, (long)rbytes);
    char p2[96]; snprintf(p2, sizeof p2, "[mictest] duplex peak=%.4f\n", peak); logm(p2);
    close(fd);
    return (sent > 1000 && rbytes > 100 && peak > 0.001) ? 0 : 3;
}

static int mode_play(const char* ms_s, const char* res) {
    int ms = atoi(ms_s); if (ms < 500) ms = 500;
    int fd; if (connect_pulse(&fd)) { result_file(res, "connect_fail\n"); return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { result_file(res, "auth_fail\n"); close(fd); return 1; }
    uint32_t pch = 0, pmiss = 0;
    if (create_playback(&r, fd, 48000, &pch, &pmiss)) { result_file(res, "play_fail\n"); close(fd); return 1; }
    uint32_t want = pmiss, sent = 0;
    double ph = 0; const double inc = 2.0 * M_PI * 440.0 / 48000.0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t0 = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (now - t0 >= (uint64_t)ms) break;
        while (want > 0) {
            uint32_t chunk = want > 1024 ? 1024 : want;
            chunk &= ~3u; if (!chunk) break;
            int16_t buf[1024 * 2];
            for (uint32_t i = 0; i < chunk / 2; i++) {
                int16_t s = (int16_t)(sin(ph) * 16000.0); ph += inc;
                buf[i] = s;
            }
            if (write_stream_fd(fd, pch, buf, chunk)) break;
            sent += chunk; want -= chunk;
        }
        uint8_t* p; uint32_t ch;
        int n = next_packet(&r, &p, &ch, 20);
        if (n == -1) continue;
        if (n < 0) break;
        if (ch == 0xFFFFFFFFu && n >= 20 && p[0] == 'L' && rbe32(p + 1) == 61) {
            uint32_t chan = rbe32(p + 11);
            uint32_t bytes = rbe32(p + 16);
            if (chan == pch) want += bytes;
        }
        drop_packet(&r, n);
    }
    char b[96]; snprintf(b, sizeof b, "play_sent=%u\n", sent);
    result_file(res, b);
    logfmt("[mictest] play sent=%ld\n", (long)sent);
    close(fd);
    return sent > 1000 ? 0 : 3;
}

static int mode_mutate(const char* path, const char* res) {
    int fd = open(path, O_WRONLY | O_APPEND);
    if (fd < 0) { result_file(res, "mutate_fail\n"); return 1; }
    ssize_t w = write(fd, "X", 1);
    close(fd);
    result_file(res, w == 1 ? "mutated\n" : "mutate_fail\n");
    return w == 1 ? 0 : 1;
}

static int mode_once_exit(const char* res) {
    int fd; if (connect_pulse(&fd)) { return 1; }
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { close(fd); return 1; }
    uint32_t rch = 0, rmiss = 0;
    int rc = create_record(&r, fd, 0, 1, 4000, &rch, &rmiss, 15000);
    if (rc) { close(fd); return 2; }
    pid_t p = fork();
    if (p < 0) { close(fd); return 3; }
    if (p == 0) {
        int killed = 0;
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t t0 = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        while (!killed) {
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
            if (now - t0 >= 3000) break;
            uint8_t* pkt; uint32_t ch;
            int n = next_packet(&r, &pkt, &ch, 20);
            if (n == -1) continue;
            if (n < 0) break;
            if (ch == 0xFFFFFFFFu && n >= 10 && pkt[0] == 'L' &&
                rbe32(pkt + 1) == 65) killed = 1;
            drop_packet(&r, n);
        }
        result_file(res, killed ? "killed=1\n" : "killed=0\n");
        logfmt("[mictest] once_exit child killed=%ld\n", (long)killed);
        close(fd);
        _exit(0);
    }
    close(fd);   // parent exits; child keeps the inherited socket
    return 0;
}

// never reads a reply: the server gives up on this client in the middle of this
// one write, in which it also asks for streams
static int mode_noread(void) {
    static uint8_t out[32768]; int n = 0;
    int fd; if (connect_pulse(&fd)) return 1;
    Reader r; memset(&r, 0, sizeof r); r.fd = fd;
    if (pulse_auth(&r, fd)) { close(fd); return 1; }
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < 620; i++) {
        begin_cmd(20, 100 + (uint32_t)i);
        if (i >= 300 && i % 40 == 0) {
            begin_cmd(3, 11);
            strt("mictest"); spect(3, 2, 48000); cmapt(2);
            u32t(0xFFFFFFFFu); cmd[cl++] = 'N';
            u32t(0xFFFFFFFFu); bt(0);
            u32t(24000); u32t(0xFFFFFFFFu); u32t(3840); u32t(0);
            cvol(2);
        }
        memset(out + n, 0, 20);
        be32t(out + n, (uint32_t)cl); be32t(out + n + 4, 0xFFFFFFFFu);
        memcpy(out + n + 20, cmd, (size_t)cl);
        n += 20 + cl;
    }
    (void)!write(fd, out, (size_t)n);
    usleep(300000);
    close(fd);
    return 0;
}

// what any program can send to the settings service (system/settings_proto.h)
struct kss_req {
    uint32_t magic, kind;
    char key[48], val[128], action[48], arg[160];
    int32_t ival; uint32_t uval;
    int32_t a[4], b[4];
    uint32_t onmask;
};
static int kss_connect(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa; memset(&sa, 0, sizeof sa); sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, "/system/run/user/1000/settings-svc");
    return connect(fd, (struct sockaddr*)&sa, sizeof sa) < 0 ? -1 : fd;
}
static void kss_send(int fd, const char* action, const char* arg, int ival, unsigned uval) {
    struct kss_req r; memset(&r, 0, sizeof r);
    r.magic = 0x4B535356u; r.kind = 4;
    strcpy(r.action, action); strcpy(r.arg, arg);
    r.ival = ival; r.uval = uval;
    (void)!write(fd, &r, sizeof r);
}
static int mode_kss_off(void) {
    int fd = kss_connect(); if (fd < 0) return 1;
    for (int i = 0; i < 60; i++) kss_send(fd, "mic.app", "/home/user/nobody", -1, 0);
    kss_send(fd, "mic.set", "", 0, 0);
    usleep(300000);
    close(fd);
    return 0;
}
static int mode_kss_on(void) {
    for (int i = 0; i < 6; i++)
        if (fork() == 0) {
            int fd = kss_connect(); if (fd < 0) _exit(1);
            for (int k = 0; k < 20; k++) kss_send(fd, "mic.set", "", 0, 1);
            sleep(4);
            _exit(0);
        }
    sleep(4);
    return 0;
}
static int mode_kss_forget(const char* path) {
    int fd = kss_connect(); if (fd < 0) return 1;
    kss_send(fd, "mic.app", path, 0, 0);
    sleep(3);
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const char* m = argv[1];
    if (!strcmp(m, "rec") && argc >= 4) return mode_rec(argv[2], argv[3]);
    if (!strcmp(m, "rec15") && argc >= 4) return mode_rec15(argv[2], argv[3]);
    if (!strcmp(m, "stall") && argc >= 4) return mode_stall(argv[2], argv[3]);
    if (!strcmp(m, "deny_twice") && argc >= 3) return mode_deny_twice(argv[2]);
    if (!strcmp(m, "expect_err") && argc >= 4) return mode_expect_err(argv[2], argv[3]);
    if (!strcmp(m, "sendfd") && argc >= 3) return mode_sendfd(argv[2]);
    if (!strcmp(m, "noread")) return mode_noread();
    if (!strcmp(m, "kss_off")) return mode_kss_off();
    if (!strcmp(m, "kss_on")) return mode_kss_on();
    if (!strcmp(m, "kss_forget") && argc >= 3) return mode_kss_forget(argv[2]);
    if (!strcmp(m, "trick")) return mode_trick();
    if (!strcmp(m, "config")) return mode_config();
    if (!strcmp(m, "close_rounds")) return mode_close_rounds();
    if (!strcmp(m, "grp_foreign") && argc >= 3) return mode_grp_foreign(argv[2]);
    if (!strcmp(m, "duplex") && argc >= 4) return mode_duplex(argv[2], argv[3]);
    if (!strcmp(m, "play") && argc >= 4) return mode_play(argv[2], argv[3]);
    if (!strcmp(m, "mutate") && argc >= 4) return mode_mutate(argv[2], argv[3]);
    if (!strcmp(m, "once_exit") && argc >= 3) return mode_once_exit(argv[2]);
    return 2;
}
