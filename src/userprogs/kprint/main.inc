// ---- the service loop and the command line tools

static int listen_unix(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%.100s", g_cups_sock);
    unlink(g_cups_sock);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 8)) { kp_log("unix socket: %s", strerror(errno)); close(fd); return -1; }
    chmod(g_cups_sock, 0666);
    return fd;
}
static int listen_tcp(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(g_cups_port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 8)) { kp_log("port %d: %s", g_cups_port, strerror(errno)); close(fd); return -1; }
    return fd;
}

static void mkdirs(const char *p) {
    char t[300];
    snprintf(t, sizeof t, "%s", p);
    for (char *s = t + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(t, 0755); *s = '/'; }
    mkdir(t, 0755);
}

static void env_dir(char *dst, const char *env) { const char *v = getenv(env); if (v) snprintf(dst, 256, "%s", v); }
static void paths_init(void) {
    env_dir(g_conf_dir, "KP_CONF");
    env_dir(g_spool_dir, "KP_SPOOL");
    env_dir(g_run_dir, "KP_RUN");
    env_dir(g_cups_sock, "KP_SOCK");
    if (getenv("KP_PORT")) g_cups_port = atoi(getenv("KP_PORT"));
}

static int serve(void) {
    signal(SIGPIPE, SIG_IGN);
    mkdirs(g_conf_dir);
    mkdirs(g_spool_dir);
    mkdirs(g_run_dir);
    char p[300];
    snprintf(p, sizeof p, "%s/cmd", g_run_dir);
    mkdirs(p);
    snprintf(p, sizeof p, "%.*s", (int)(strrchr(g_cups_sock, '/') - g_cups_sock), g_cups_sock);
    mkdirs(p);
    // another instance already answering means there is nothing to do
    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%.100s", g_cups_sock);
    if (!connect(probe, (struct sockaddr *)&a, sizeof a)) { close(probe); return 0; }
    close(probe);

    DIR *d = opendir(g_spool_dir);             // half received documents from before
    struct dirent *e;
    while (d && (e = readdir(d)))
        if (!strncmp(e->d_name, "in-", 3)) { char f[600]; snprintf(f, sizeof f, "%s/%s", g_spool_dir, e->d_name); unlink(f); }
    if (d) closedir(d);

    printers_load();
    jobs_load();
    int lu = listen_unix(), lt = listen_tcp();
    if (lu < 0 && lt < 0) return 1;
    kp_log("ready: %d printer(s), %d job(s) waiting", g_npr, jobs_active());
    browse_start();

    long long busy_at = kp_now_ms();
    for (int i = 0; i < MAX_CONN; i++) g_cli[i].docfd = -1;
    for (;;) {
        struct pollfd pf[MAX_CONN + 2] = { { lu, POLLIN, 0 }, { lt, POLLIN, 0 } };
        for (int i = 0; i < g_ncli; i++) pf[i + 2] = (struct pollfd){ g_cli[i].fd, POLLIN, 0 };
        int timeout = g_ncli || jobs_active() || g_browse_pid ? 200 : 500;
        poll(pf, g_ncli + 2, timeout);

        int st;
        pid_t pid;
        while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
            if (pid == g_browse_pid) { g_browse_pid = 0; found_load(); }
            else {
                job_child_exit(pid, st);
                for (int i = 0; i < g_npr; i++) caps_load(&g_pr[i]);
                g_status_dirty = 1;
            }
        }
        for (int i = g_ncli - 1; i >= 0; i--) {
            cli_t *c = &g_cli[i];
            int drop = 0;
            if (pf[i + 2].revents) {
                static uint8_t buf[65536];
                ssize_t n = recv(c->fd, buf, sizeof buf, MSG_DONTWAIT);
                if (n > 0) { drop = cli_data(c, buf, n) < 0; c->last = kp_now_ms(); }
                else if (!n || (errno != EAGAIN && errno != EINTR)) drop = 1;
            }
            if (kp_now_ms() - c->last > 90000) drop = 1;
            if (drop) {
                cli_reset(c);
                buf_free(&c->in);
                close(c->fd);
                *c = g_cli[--g_ncli];
                g_cli[g_ncli].docfd = -1;
                g_cli[g_ncli].docpath[0] = 0;
                memset(&g_cli[g_ncli].req, 0, sizeof g_cli[g_ncli].req);
                memset(&g_cli[g_ncli].in, 0, sizeof g_cli[g_ncli].in);
            }
        }
        for (int k = 0; k < 2; k++) {
            if (!(pf[k].revents & POLLIN)) continue;
            int fd = accept(k ? lt : lu, NULL, NULL);
            if (fd < 0) continue;
            if (g_ncli == MAX_CONN) { close(fd); continue; }
            cli_t *c = &g_cli[g_ncli++];
            memset(c, 0, sizeof *c);
            c->fd = fd; c->docfd = -1; c->local = !k; c->last = kp_now_ms();
        }
        if (commands_poll()) busy_at = kp_now_ms();
        jobs_tick();
        static long long refreshed;
        if (kp_now_ms() - refreshed > 60000 && g_npr) {
            refreshed = kp_now_ms();
            for (int i = 0; i < g_npr; i++) { caps_load(&g_pr[i]); }
            g_status_dirty = 1;
        }
        static long long wrote;
        if (g_status_dirty || kp_now_ms() - wrote > 3000) { wrote = kp_now_ms(); for (int i = 0; i < g_npr; i++) caps_load(&g_pr[i]); status_write(); }

        if (g_ncli || jobs_active()) busy_at = kp_now_ms();
        long long idle_ms = getenv("KP_IDLE_MS") ? atoll(getenv("KP_IDLE_MS")) : 600000;
        if (kp_now_ms() - busy_at > idle_ms) { kp_log("idle, stopping"); break; }
    }
    unlink(g_cups_sock);
    snprintf(p, sizeof p, "%s/status", g_run_dir);
    unlink(p);
    return 0;
}

// the service may have stopped when a terminal runs a tool: wait for it to listen
static int wait_socket(int ms) {
    for (int i = 0; i < ms / 50; i++) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        snprintf(a.sun_path, sizeof a.sun_path, "%.100s", g_cups_sock);
        int ok = fd >= 0 && !connect(fd, (struct sockaddr *)&a, sizeof a);
        if (fd >= 0) close(fd);
        if (ok) return 1;
        usleep(50000);
    }
    return 0;
}
// wait for the status file to hold a line starting with any of the two prefixes
static char *wait_status(const char *k1, const char *k2, int ms) {
    char path[300];
    snprintf(path, sizeof path, "%s/status", g_run_dir);
    for (int i = 0; i < ms / 100; i++) {
        size_t n;
        char *d = kp_read_file(path, &n);
        if (d) {
            if (!k1 && !k2) { if (d[0]) return d; }
            else for (char *p = d; p && *p; ) {
                if ((k1 && !strncmp(p, k1, strlen(k1))) || (k2 && !strncmp(p, k2, strlen(k2)))) return d;
                p = strchr(p, '\n');
                if (p) p++;
            }
            free(d);
        }
        usleep(100000);
    }
    return NULL;
}
// lp, lpstat, cancel, lpadmin, lpinfo: they hand a command to the service and read its status
static void send_cmd(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void send_cmd(const char *fmt, ...) {
    char line[2000], tmp[400], path[400], dir[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    snprintf(dir, sizeof dir, "%s/cmd", g_run_dir);
    mkdirs(dir);
    static int seq;
    snprintf(tmp, sizeof tmp, "%s/%012lld-%d-%d~", dir, kp_now_ms(), (int)getpid(), ++seq);
    snprintf(path, sizeof path, "%.*s", (int)strlen(tmp) - 1, tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0 || write(fd, line, strlen(line)) < 0 || rename(tmp, path)) {
        fprintf(stderr, "the print service is not running (%s)\n", strerror(errno));
        exit(1);
    }
    close(fd);
    int i;
    for (i = 0; i < 200 && !access(path, F_OK); i++) usleep(100000);
    if (i >= 200) { fprintf(stderr, "the print service did not take the command\n"); exit(1); }
    if (!wait_socket(15000)) { fprintf(stderr, "the print service is not running\n"); exit(1); }
}
static int show_status(const char *kind) {
    if (!wait_socket(15000)) { fprintf(stderr, "the print service is not running\n"); return 1; }
    char *d = wait_status(NULL, NULL, 3000);
    char *save = NULL;
    if (!d) { fprintf(stderr, "the print service is not running\n"); return 1; }
    for (char *l = strtok_r(d, "\n", &save); l; l = strtok_r(NULL, "\n", &save))
        if (!kind || !strncmp(l, kind, strlen(kind))) puts(l);
    return 0;
}
static void abs_path(const char *in, char *out, size_t n) {
    char cwd[512];
    if (in[0] == '/' || !getcwd(cwd, sizeof cwd)) snprintf(out, n, "%s", in);
    else snprintf(out, n, "%s/%s", cwd, in);
}

static int tool(const char *name, int argc, char **argv) {
    if (!strcmp(name, "lpstat")) { send_cmd("refresh"); return show_status(NULL); }
    if (!strcmp(name, "lpinfo")) { send_cmd("discover"); sleep(3); return show_status("found"); }
    if (!strcmp(name, "cancel")) {
        if (argc < 2) { fprintf(stderr, "usage: cancel JOB | cancel -a\n"); return 2; }
        for (int i = 1; i < argc; i++) send_cmd("cancel\t%s", !strcmp(argv[i], "-a") ? "all" : strrchr(argv[i], '-') ? strrchr(argv[i], '-') + 1 : argv[i]);
        return 0;
    }
    if (!strcmp(name, "lpadmin")) {
        const char *p = NULL, *v = NULL, *x = NULL, *def = NULL;
        for (int i = 1; i + 1 < argc; i++) {
            if (!strcmp(argv[i], "-p")) p = argv[i + 1];
            if (!strcmp(argv[i], "-v")) v = argv[i + 1];
            if (!strcmp(argv[i], "-x")) x = argv[i + 1];
            if (!strcmp(argv[i], "-d")) def = argv[i + 1];
        }
        if (v) send_cmd("add\t%s\t%s", p ? p : "", v);
        else if (x) send_cmd("remove\t%s", x);
        else if (def) send_cmd("default\t%s", def);
        else { fprintf(stderr, "usage: lpadmin -p NAME -v ipp://host/ipp/print | -x NAME | -d NAME\n"); return 2; }
        return show_status("error") | 0;
    }
    // lp [-d printer] [-n copies] [-o k=v] [-t title] [file]
    const char *dest = "", *title = NULL, *file = NULL;
    char opts[1000] = "";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) dest = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "copies=%s ", argv[++i]);
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) title = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%s ", argv[++i]);
        else file = argv[i];
    }
    char path[800], tmp[300];
    if (file) abs_path(file, path, sizeof path);
    else {
        snprintf(tmp, sizeof tmp, "%s/stdin-%d", g_run_dir, (int)getpid());
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        static char d[65536];
        ssize_t n;
        while (fd >= 0 && (n = read(0, d, sizeof d)) > 0) if (write(fd, d, n) != n) break;
        close(fd);
        snprintf(path, sizeof path, "%s", tmp);
        strncat(opts, "delete=1 ", sizeof opts - strlen(opts) - 1);
    }
    if (access(path, R_OK)) { fprintf(stderr, "lp: cannot read %s\n", path); return 1; }
    const char *base = strrchr(path, '/');
    send_cmd("print\t%s\t%s\t%s\t%s", dest, path, title ? title : base ? base + 1 : path, opts);
    char *d = wait_status("error\t", "job\t", 4000);
    if (!d) { char spath[300]; snprintf(spath, sizeof spath, "%s/status", g_run_dir); size_t n; d = kp_read_file(spath, &n); }
    if (!d) { fprintf(stderr, "lp: no answer from the print service\n"); return 1; }
    char *err = strstr(d, "\nerror\t");
    if (err) { fprintf(stderr, "lp: %.*s\n", (int)strcspn(err + 7, "\n"), err + 7); return 1; }
    char *j = strstr(d, "\njob\t");
    if (j && strcmp(dest, "PDF")) printf("request id is %d\n", atoi(j + 5));
    return 0;
}

int main(int argc, char **argv) {
    paths_init();
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    if (!strncmp(name, "kprintd", 7) && argc > 1) { argv++; argc--; name = argv[0]; }
    if (!strcmp(name, "browse")) {
        static found_t f[16];
        int c = mdns_browse(f, 16, 2500);
        for (int i = 0; i < c; i++) printf("%s\t%s\t%s\n", f[i].name, f[i].uri, f[i].make);
        return 0;
    }
    if (strncmp(name, "kprintd", 7)) return tool(name, argc, argv);
    return serve();
}
