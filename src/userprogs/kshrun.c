// ksh-run - run a kurono shell builtin from a linux shell.
//
// claude code's bash tool (and any developer) can reach the machine's own
// commands (ksys, kdrv, kinit, audio, gpu...) through /dev/kshell, which
// captures the command output. this client opens one session, writes the
// command with the status-request prefix, prints what came back and exits
// with the command's status.
//
//   ksh-run <command> [args...]      ksh-run -c "command line"
//   kcmd <command> [args...]         kcmd -c "command line"
//   ksys health                      (symlink to ksh-run: argv[0] is the command)
//
// exit: the builtin's status; 126 refused/denied, 127 no such command,
//       125 could not reach /dev/kshell.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>
#include <sys/stat.h>

static const char *base(const char *p)
{
    const char *b = p;
    for (; p && *p; p++) if (*p == '/') b = p + 1;
    return b;
}

static int known_command(const char *n)
{
    static const char *names[] = {
        "ksys", "kdrv", "kinit", "kctl", "audio", "recovery", "persisttest",
        "gpu", "gpuprobe", "gpuaux", "gpumode", "gpuaccel", "display",
        "sysinfo", "hwinfo", "drivers", "lsblk", "lspci", "lsusb", "lscpu",
        "dmidecode", "hwfw", "iotop", "ss", "nic", "wifi", "nmcli", "journal",
        "ver", "version", "tree", "fls", "fcat", "codecs", "vgpu", "screenshot",
        "help", "usermode", "ken", "amdo", "kos", 0
    };
    for (int i = 0; names[i]; i++) if (!strcmp(names[i], n)) return 1;
    return 0;
}

// the commands colour their output for a terminal. into a pipe or a file, or
// with NO_COLOR set, the codes come out: "sysinfo > f" and "kpkg list | grep x"
// get plain text. st carries a code cut by a chunk border.
static void put_out(const char *s, int n)
{
    static int plain = -1, st = 0;
    static char hold[32];
    static int held = 0;
    static char b[65536 + 64];
    int w = 0;
    if (plain < 0) {
        const char *nc = getenv("NO_COLOR");
        plain = !isatty(1) || (nc && nc[0]);
    }
    if (!plain) {
        ssize_t wr = write(1, s, (size_t)n);
        (void)wr;
        return;
    }
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (st == 0) {
            if (c == 27) { st = 1; held = 0; hold[held++] = c; }
            else b[w++] = c;
            continue;
        }
        hold[held++] = c;
        if (st == 1 && c == '[') { st = 2; continue; }
        if (st == 2 && ((c >= '0' && c <= '9') || c == ';') && held < (int)sizeof hold) continue;
        if (!(st == 2 && c == 'm')) { memcpy(b + w, hold, (size_t)held); w += held; }   // not a colour: keep it
        st = 0;
    }
    ssize_t wr = write(1, b, (size_t)w);
    (void)wr;
}

static int send_line(const char *me, const char *line, int n, int quiet);

// wifi connect NAME, nmcli device wifi connect NAME [password PW]: the password is asked for
// without showing it and goes to the kernel in a file only root reads, gone right after. it
// is in no command line, log or process list. then this waits for the answer of the router.
//
static void wipe(void *p, size_t n) { volatile char *b = p; while (n--) *b++ = 0; }

static int put_secret(const char *path, const char *name, const char *pw)
{
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    char b[256];
    int n = snprintf(b, sizeof b, "%s\n%s\n", name, pw);
    int ok = n > 0 && n < (int)sizeof b && write(fd, b, (size_t)n) == n;
    wipe(b, sizeof b);
    close(fd);
    return ok ? 0 : -1;
}

static void drop_secret(const char *path)
{
    char z[256];
    memset(z, 0, sizeof z);
    int fd = open(path, O_WRONLY);
    if (fd >= 0) { ssize_t w = write(fd, z, sizeof z); (void)w; close(fd); }
    unlink(path);
}

static int ask_password(const char *name, char *pw, int cap)
{
    struct termios old, raw;
    const int tty = isatty(0) && tcgetattr(0, &old) == 0;
    if (tty) {
        raw = old;
        raw.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSAFLUSH, &raw);
        fprintf(stderr, "Password for %s: ", name);
    }
    int n = 0;
    char c;
    while (n < cap - 1 && read(0, &c, 1) == 1 && c != '\n' && c != '\r') pw[n++] = c;
    pw[n] = 0;
    if (tty) { tcsetattr(0, TCSAFLUSH, &old); fprintf(stderr, "\n"); }
    return n;
}

static int wifi_join(const char *me, const char *name, const char *path)
{
    char line[160], pw[128];
    int n = snprintf(line, sizeof line, "wifi connect --file %s", path);
    int st = send_line(me, line, n, 1);
    if (st == 4 && name) {       // a new network with a password
        if (ask_password(name, pw, sizeof pw) >= 8 && put_secret(path, name, pw) == 0) st = send_line(me, line, n, 0);
        else fprintf(stderr, "%s: a password has at least 8 characters\n", me);
        wipe(pw, sizeof pw);
    } else if (st) st = send_line(me, line, n, 0);   // say why
    else printf("Connecting...\n");
    drop_secret(path);
    if (st) return st;
    fflush(stdout);
    for (int i = 0; i < 180; i++) {
        usleep(500000);
        st = send_line(me, "wifi result", 11, 1);
        if (st != 3) break;
    }
    return send_line(me, "wifi result", 11, 0);
}

// 1 when this was a wi-fi join and *status is set
static int wifi_words(const char *me, int argc, char **argv, int *status)
{
    char *w[8];
    int n = 0;
    if (!strcmp(me, "wifi") || !strcmp(me, "nmcli")) w[n++] = (char *)me;
    for (int i = 1; i < argc && n < 8; i++) w[n++] = argv[i];
    char *name = NULL, *pw = NULL;
    if (n >= 3 && !strcmp(w[0], "wifi") && !strcmp(w[1], "connect")) {
        name = w[2];
        if (n > 3) pw = w[3];
    } else if (n >= 5 && !strcmp(w[0], "nmcli") && w[1][0] == 'd' && w[2][0] == 'w' && !strcmp(w[3], "connect")) {
        name = w[4];
        if (n == 7 && !strcmp(w[5], "password")) pw = w[6];
        else if (n != 5) return 0;
    }
    if (!name) return 0;
    if (!strcmp(name, "--file")) return 0;
    if (!strcmp(name, "--handed") && pw) { *status = wifi_join(me, NULL, pw); return 1; }
    char path[64];
    snprintf(path, sizeof path, "/system/run/.join-%d", (int)getpid());
    if (put_secret(path, name, pw ? pw : "")) {
        fprintf(stderr, "%s: cannot hand the network over: %s\n", me, strerror(errno));
        *status = 125;
        return 1;
    }
    if (pw) {
        // this command line is in the process list: start again without it
        fprintf(stderr, "Tip: leave the password out, it is asked for without showing it.\n");
        char *av[] = { "wifi", "connect", "--handed", path, NULL };
        execv("/proc/self/exe", av);
        execv("/system/bin/ksh-run", av);
    }
    *status = wifi_join(me, name, path);
    return 1;
}

int main(int argc, char **argv)
{
    char line[2048];
    int n = 0;
    const char *me = argc > 0 ? base(argv[0]) : "ksh-run";
    int joined = 0;
    if (wifi_words(me, argc, argv, &joined)) return joined;

    if (!strcmp(me, "kctl")) {
        // the small service-control spelling: kctl list|restart|stop|start|logs
        // maps onto the kinit command.
        const char *sub = argc > 1 ? argv[1] : "status";
        if (!strcmp(sub, "list")) sub = "status";
        if (strcmp(sub, "status") && strcmp(sub, "restart") && strcmp(sub, "stop") &&
            strcmp(sub, "start") && strcmp(sub, "logs") && strcmp(sub, "enable") &&
            strcmp(sub, "disable") && strcmp(sub, "reload") && strcmp(sub, "analyze")) {
            fprintf(stderr, "usage: kctl list | restart <svc> | stop <svc> | start <svc> | logs [svc]\n");
            return 2;
        }
        n = snprintf(line, sizeof line, "kinit %s", sub);
        for (int i = 2; i < argc && n > 0 && n < (int)sizeof line; i++) {
            int l = (int)strlen(argv[i]);
            if (n + l + 2 >= (int)sizeof line) break;
            line[n++] = ' ';
            memcpy(line + n, argv[i], (size_t)l);
            n += l;
            line[n] = 0;
        }
    } else if (argc >= 3 && !strcmp(argv[1], "-c")) {
        n = snprintf(line, sizeof line, "%s", argv[2]);
        if (n >= (int)sizeof line) { fprintf(stderr, "%s: command line too long\n", me); return 2; }
    } else if (!strcmp(me, "kcmd") || !strcmp(me, "ksh-run") || !strcmp(me, "ksh")) {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <command> [args...]\n", me);
            return 2;
        }
        for (int i = 1; i < argc; i++) {
            int l = (int)strlen(argv[i]);
            if (n + l + 2 >= (int)sizeof line) break;
            if (n) line[n++] = ' ';
            memcpy(line + n, argv[i], (size_t)l);
            n += l;
        }
        line[n] = 0;
    } else if (known_command(me)) {
        int l = (int)strlen(me);
        if (l + 2 < (int)sizeof line) { memcpy(line, me, (size_t)l); n = l; line[n] = 0; }
        for (int i = 1; i < argc; i++) {
            l = (int)strlen(argv[i]);
            if (n + l + 2 >= (int)sizeof line) break;
            line[n++] = ' ';
            memcpy(line + n, argv[i], (size_t)l);
            n += l;
            line[n] = 0;
        }
    } else {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <command> [args...]\n", me);
            return 2;
        }
        for (int i = 1; i < argc; i++) {
            int l = (int)strlen(argv[i]);
            if (n + l + 2 >= (int)sizeof line) break;
            if (n) line[n++] = ' ';
            memcpy(line + n, argv[i], (size_t)l);
            n += l;
        }
        line[n] = 0;
    }

    return send_line(me, line, n, 0);
}

static int send_line(const char *me, const char *line, int n, int quiet)
{
    int fd = open("/dev/kshell", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "%s: cannot open /dev/kshell: %s\n", me, strerror(errno));
        return 125;
    }
    char wbuf[2050];
    wbuf[0] = 0x01;   // ask for the \x02<status>\x02 trailer
    memcpy(wbuf + 1, line, (size_t)n);
    wbuf[n + 1] = '\n';
    if (write(fd, wbuf, (size_t)n + 2) < 0) {
        fprintf(stderr, "%s: command refused: %s\n", me, strerror(errno));
        close(fd);
        return 126;
    }

    // stream the output and hold back only the tail that can be the trailer. a 16 KB
    // buffer is too small for the 32 KB the device keeps; cutting the answer loses the
    // trailer with it, so the exit status reads as 0.
    static char out[65536];
    int total = 0;
    for (;;) {
        if (total > 32768) {
            int keep = 32;
            if (!quiet) put_out(out, total - keep);
            memmove(out, out + total - keep, (size_t)keep);
            total = keep;
        }
        int r = (int)read(fd, out + total, sizeof(out) - 1 - (size_t)total);
        if (r <= 0) break;
        total += r;
    }
    out[total] = 0;
    close(fd);

    int status = 0;
    int end = total;
    if (end >= 4 && out[end - 1] == '\n') {
        int q = end - 2;
        if (q >= 1 && out[q] == 0x02) {
            int a = q;
            while (a > 0 && out[a - 1] >= '0' && out[a - 1] <= '9') a--;
            if (a < q) {
                int v = 0;
                for (int i = a; i < q; i++) v = v * 10 + (out[i] - '0');
                status = v;
                end = a - 1;   // drop the opening 0x02 too
                if (end < 0) end = 0;
            }
        }
    }
    if (end > 0 && !quiet) {
        put_out(out, end);
    }
    return status;
}

// end of file.
