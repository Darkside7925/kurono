// kprintd: kurono's print service. speaks the cups flavour of ipp to local programs
// (/run/cups/cups.sock and 127.0.0.1:631) and plain ipp to printers. also lp,
// lpstat, cancel, lpadmin and lpinfo when run by those names
#include "jobs.h"

char g_conf_dir[256] = "/etc/kprint";
char g_spool_dir[256] = "/home/user/.local/state/kprint/spool";
char g_run_dir[256] = "/run/kprint";
char g_cups_sock[256] = "/run/cups/cups.sock";
int  g_cups_port = 631;

#define MAX_DOC (256ll << 20)

long long kp_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
void kp_log(const char *fmt, ...) {
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    char out[640];
    int m = snprintf(out, sizeof out, "[kprint] %.*s", n, b);
    if (write(2, out, m) < 0) {}
    char path[300];                            // also kept in a small file
    snprintf(path, sizeof path, "%s/log", g_run_dir);
    struct stat st;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | (!stat(path, &st) && st.st_size > 32768 ? O_TRUNC : 0), 0644);
    if (fd < 0) return;
    if (write(fd, out, m) < 0) {}
    close(fd);
}
void kp_random(void *p, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, p, n) != (ssize_t)n) { kp_log("no random source"); exit(1); }
    close(fd);
}
int kp_write_atomic(const char *path, const char *data, size_t len) {
    char tmp[480];
    snprintf(tmp, sizeof tmp, "%s.%d~", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int ok = write(fd, data, len) == (ssize_t)len;
    close(fd);
    if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}
char *kp_read_file(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_size > 64 << 20) { close(fd); return NULL; }
    char *d = malloc(st.st_size + 1);
    size_t got = 0;
    while (d && got < (size_t)st.st_size) {
        ssize_t r = read(fd, d + got, st.st_size - got);
        if (r <= 0) break;
        got += r;
    }
    close(fd);
    if (!d) return NULL;
    d[got] = 0;
    *len = got;
    return d;
}
// the kernel reads this file and raises the notifications. icon -1 = a plain request
void kp_event(int icon, const char *title, const char *body) {
    char path[300], b[900];
    snprintf(path, sizeof path, "%s/events", g_run_dir);
    int n = snprintf(b, sizeof b, "%d\t%s\t%s\n", icon, title, body);
    if (n >= (int)sizeof b) n = sizeof b - 1, b[n - 1] = '\n';
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    if (write(fd, b, n) < 0) {}
    close(fd);
}

// ---- discovery

static found_t g_found[16];
static int g_nfound;
static pid_t g_browse_pid;
static long long g_browsed_at;

static void found_load(void) {
    char path[300];
    snprintf(path, sizeof path, "%s/found", g_run_dir);
    size_t n;
    char *d = kp_read_file(path, &n), *save = NULL;
    if (!d) return;
    g_nfound = 0;
    for (char *l = strtok_r(d, "\n", &save); l && g_nfound < 16; l = strtok_r(NULL, "\n", &save)) {
        found_t *f = &g_found[g_nfound];
        if (sscanf(l, "%127[^\t]\t%599[^\t]\t%159[^\t\n]", f->name, f->uri, f->make) == 3) g_nfound++;
    }
    free(d);
    g_status_dirty = 1;
}
static void browse_start(void) {
    if (g_browse_pid > 0) return;
    g_browsed_at = kp_now_ms();
    pid_t pid = fork();
    if (pid) { g_browse_pid = pid > 0 ? pid : 0; g_status_dirty = 1; return; }
    static found_t f[16];
    int c = mdns_browse(f, 16, 2500);
    buf_t b = { 0 };
    char l[1000];
    for (int i = 0; i < c; i++) {
        int n = snprintf(l, sizeof l, "%s\t%s\t%s\n", f[i].name, f[i].uri, f[i].make);
        buf_put(&b, l, n);
    }
    char path[300];
    snprintf(path, sizeof path, "%s/found", g_run_dir);
    kp_write_atomic(path, b.p ? (char *)b.p : "", b.n);
    _exit(0);
}

// a printer by name: configured, or seen on the network just now
static printer_t *printer_lookup(const char *name) {
    printer_t *p = printer_find(name);
    if (p) return p;
    static printer_t tmp;
    for (int i = 0; i < g_nfound; i++)
        if (!strcasecmp(g_found[i].name, name)) {
            memset(&tmp, 0, sizeof tmp);
            snprintf(tmp.name, sizeof tmp.name, "%s", g_found[i].name);
            snprintf(tmp.uri, sizeof tmp.uri, "%s", g_found[i].uri);
            snprintf(tmp.caps.make, sizeof tmp.caps.make, "%s", g_found[i].make);
            caps_load(&tmp);
            return &tmp;
        }
    return NULL;
}

static const char *default_name(void) {
    if (g_default[0] && printer_find(g_default)) return g_default;
    return g_npr ? g_pr[0].name : "";
}

static void refresh_caps(const char *name) {
    printer_t *p = printer_find(name);
    if (!p || fork()) return;
    char err[200];
    if (!printer_query(p, err, sizeof err)) caps_save(p);
    else { p->caps.state = 0; snprintf(p->caps.reasons, sizeof p->caps.reasons, "offline"); if (p->have_caps) caps_save(p); }
    _exit(0);
}

// adding talks to the printer first, so a wrong address is refused with a reason
static int printer_add(const char *name_in, const char *uri, char *err, size_t errn) {
    printer_t t;
    memset(&t, 0, sizeof t);
    char full[600];
    if (!strstr(uri, "://")) snprintf(full, sizeof full, "ipp://%s/ipp/print", uri);
    else snprintf(full, sizeof full, "%s", uri);
    snprintf(t.uri, sizeof t.uri, "%s", full);
    for (char *c = t.uri; *c; c++) if (*c == '\t' || *c == '\n') { snprintf(err, errn, "bad address"); return -1; }
    if (printer_query(&t, err, errn)) return -1;
    if (name_in && name_in[0]) sanitize_name(name_in, t.name, sizeof t.name);
    else sanitize_name(t.caps.make[0] ? t.caps.make : "printer", t.name, sizeof t.name);
    printer_t *p = printer_find(t.name);
    if (!p) {
        if (g_npr == MAX_PRINTERS) { snprintf(err, errn, "too many printers"); return -1; }
        p = &g_pr[g_npr++];
    }
    *p = t;
    if (!g_default[0]) snprintf(g_default, sizeof g_default, "%s", p->name);
    caps_save(p);
    printers_save();
    kp_event(-1, "save", "");
    g_status_dirty = 1;
    return 0;
}
static int printer_remove(const char *name) {
    printer_t *p = printer_find(name);
    if (!p) return -1;
    char path[400];
    snprintf(path, sizeof path, "%s/%s.caps", g_conf_dir, p->name);
    unlink(path);
    for (int i = 0; i < g_njobs; i++)
        if (!strcasecmp(g_jobs[i].printer, p->name)) job_cancel(&g_jobs[i]);
    if (!strcasecmp(g_default, p->name)) g_default[0] = 0;
    int i = (int)(p - g_pr);
    memmove(p, p + 1, (g_npr - i - 1) * sizeof *p);
    g_npr--;
    printers_save();
    kp_event(-1, "save", "");
    g_status_dirty = 1;
    return 0;
}

static int copy_file(const char *from, const char *to) {
    int a = open(from, O_RDONLY), b = -1;
    if (a >= 0) b = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    static char d[65536];
    ssize_t n = 0;
    long long total = 0;
    while (b >= 0 && (n = read(a, d, sizeof d)) > 0) {
        total += n;
        if (total > MAX_DOC || write(b, d, n) != n) { n = -1; break; }
    }
    if (a >= 0) close(a);
    if (b >= 0) close(b);
    if (a < 0 || b < 0 || n < 0) { unlink(to); return -1; }
    return 0;
}

// ---- save as pdf, in a child so a big file does not stall the service

static void save_pdf(const char *src, const char *out, const opts_t *o, int delete_src) {
    if (fork()) return;
    char err[256] = "", tmp[700];
    int fmt = sniff_format(src, NULL), rc;
    snprintf(tmp, sizeof tmp, "%s.part", out);
    opts_t op = *o;
    if (fmt == FMT_PDF) rc = copy_file(src, tmp) ? -1 : 0, snprintf(err, sizeof err, "cannot write the file");
    else if (!fmt) rc = -1, snprintf(err, sizeof err, "this kind of file cannot be turned into a pdf");
    else rc = render_job(src, fmt, tmp, FMT_PDF, NULL, &op, NULL, NULL, err, sizeof err) < 0 ? -1 : 0;
    if (!rc && rename(tmp, out)) rc = -1, snprintf(err, sizeof err, "cannot write %s", out);
    if (rc) { unlink(tmp); kp_event(3, "Save as PDF failed", err); }
    else kp_event(1, "Saved as PDF", out);
    if (delete_src) unlink(src);
    _exit(0);
}

// options as "key=value" words, the names lp uses
static void parse_opts(const char *s, opts_t *o, char *out_path, size_t out_n, int *del) {
    char w[700];
    while (*s) {
        while (*s == ' ') s++;
        if (!strncmp(s, "out=", 4)) { snprintf(out_path, out_n, "%s", s + 4); break; }  // rest of line
        size_t n = strcspn(s, " ");
        if (n >= sizeof w) n = sizeof w - 1;
        memcpy(w, s, n); w[n] = 0;
        s += strcspn(s, " ");
        char *v = strchr(w, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(w, "copies")) o->copies = atoi(v);
        else if (!strcmp(w, "media")) snprintf(o->media, sizeof o->media, "%s", v);
        else if (!strcmp(w, "sides")) o->duplex = strstr(v, "long") ? 1 : strstr(v, "short") ? 2 : 0;
        else if (!strcmp(w, "color")) o->color = atoi(v);
        else if (!strcmp(w, "quality")) o->quality = atoi(v);
        else if (!strcmp(w, "pages") || !strcmp(w, "page-ranges")) snprintf(o->ranges, sizeof o->ranges, "%s", v);
        else if (!strcmp(w, "delete")) *del = atoi(v);
    }
    if (o->copies < 1) o->copies = 1;
    if (o->copies > 99) o->copies = 99;
    if (o->quality < 3 || o->quality > 5) o->quality = 4;
    for (char *c = o->ranges; *c; c++) if (!isdigit((unsigned char)*c) && *c != ',' && *c != '-') { o->ranges[0] = 0; break; }
}

static char g_last_error[300];
static void fail(const char *title, const char *msg) {
    snprintf(g_last_error, sizeof g_last_error, "%s: %s", title, msg);
    kp_log("%s", g_last_error);
    kp_event(3, title, msg);
    g_status_dirty = 1;
}

static int queue_file(const char *printer, const char *file, const char *title, const opts_t *o, int test) {
    printer_t *p = printer_lookup(printer[0] ? printer : default_name());
    if (!p) { fail("Printing failed", "no such printer"); return 0; }
    if (!printer_find(p->name)) {          // first use of a discovered one: keep it
        char err[200];
        char nm[128], uri[600];
        snprintf(nm, sizeof nm, "%s", p->name);
        snprintf(uri, sizeof uri, "%s", p->uri);
        if (printer_add(nm, uri, err, sizeof err)) { fail("Printing failed", err); return 0; }
        p = printer_find(nm);
    }
    int fmt = sniff_format(file, NULL);
    if (!fmt) { fail("Printing failed", "kurono cannot print this kind of file"); return 0; }
    job_t *j = job_new(p->name, title, "user");
    if (!j) { fail("Printing failed", "the queue is full"); return 0; }
    j->opt = *o;
    j->in_fmt = fmt;
    j->test = test;
    char data[400];
    job_data_path(j->id, data, sizeof data);
    if (copy_file(file, data)) {
        j->state = JS_ABORTED;
        snprintf(j->message, sizeof j->message, "cannot copy the document (too large or no room)");
        job_save(j);
        fail("Printing failed", j->message);
        return 0;
    }
    job_submit(j);
    return j->id;
}

// one command line, from the desktop or from lp and friends
static void command(char *line) {
    char *f[5] = { 0 };
    int n = 0;
    for (char *p = line; p && n < 5; n++) {
        f[n] = p;
        p = strchr(p, '\t');
        if (p) *p++ = 0;
    }
    if (!n) return;
    g_status_dirty = 1;
    g_last_error[0] = 0;
    if (!strcmp(f[0], "add") && n >= 3) {
        char err[256];
        if (printer_add(f[1], f[2], err, sizeof err)) fail("Printer not added", err);
        else kp_event(1, "Printer added", f[1][0] ? f[1] : f[2]);
    } else if (!strcmp(f[0], "remove") && n >= 2) printer_remove(f[1]);
    else if (!strcmp(f[0], "default") && n >= 2) {
        printer_t *p = printer_find(f[1]);
        if (p) { snprintf(g_default, sizeof g_default, "%s", p->name); printers_save(); kp_event(-1, "save", ""); }
    } else if (!strcmp(f[0], "discover")) browse_start();
    else if (!strcmp(f[0], "refresh")) for (int i = 0; i < g_npr; i++) refresh_caps(g_pr[i].name);
    else if (!strcmp(f[0], "cancel") && n >= 2) {
        if (!strcmp(f[1], "all")) { for (int i = 0; i < g_njobs; i++) job_cancel(&g_jobs[i]); }
        else { job_t *j = job_find(atoi(f[1])); if (j) job_cancel(j); }
    } else if (!strcmp(f[0], "test") && n >= 2) {
        printer_t *p = printer_lookup(f[1]);
        if (p) {
            char path[300];
            snprintf(path, sizeof path, "%s/testpage.txt", g_run_dir);
            opts_t o;
            opts_default(&o);
            render_testpage(path, p);
            queue_file(p->name, path, "Test page", &o, 1);
        }
    } else if (!strcmp(f[0], "print") && n >= 4) {      // print printer file title options
        opts_t o;
        opts_default(&o);
        char out[600] = "";
        int del = 0;
        if (n >= 5) parse_opts(f[4], &o, out, sizeof out, &del);
        if (!strcmp(f[1], "PDF")) {
            if (out[0] == '/') save_pdf(f[2], out, &o, del);
            else fail("Save as PDF failed", "no file name");
        } else {
            queue_file(f[1], f[2], f[3], &o, 0);
            if (del) unlink(f[2]);
        }
    }
}

static int commands_poll(void) {
    int seen = 0;
    char dir[300], path[600];
    snprintf(dir, sizeof dir, "%s/cmd", g_run_dir);
    for (int round = 0; round < 8; round++) {
        DIR *d = opendir(dir);
        if (!d) return 0;
        char best[128] = "";
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t n = strlen(e->d_name);
            if (e->d_name[0] == '.' || n >= sizeof best || e->d_name[n - 1] == '~') continue;
            if (!best[0] || strcmp(e->d_name, best) < 0) strcpy(best, e->d_name);
        }
        closedir(d);
        if (!best[0]) return seen;
        snprintf(path, sizeof path, "%s/%s", dir, best);
        size_t len;
        char *t = kp_read_file(path, &len);
        if (!t) { unlink(path); continue; }
        char *nl = strchr(t, '\n');
        if (nl) *nl = 0;
        seen = 1;
        command(t);                            // the tool waits until the file is gone
        free(t);
        unlink(path);
    }
    return seen;
}

static void status_write(void) {
    buf_t b = { 0 };
    char l[2000];
    int n;
#define OUT(...) do { n = snprintf(l, sizeof l, __VA_ARGS__); buf_put(&b, l, n < (int)sizeof l ? n : (int)sizeof l - 1); } while (0)
    OUT("kprint\t1\t%s\t%s\n", g_browse_pid > 0 ? "searching" : "idle", default_media());
    if (g_last_error[0]) OUT("error\t%s\n", g_last_error);
    for (int i = 0; i < g_npr; i++) {
        printer_t *p = &g_pr[i];
        caps_t *c = &p->caps;
        char words[200], media[600] = "";
        reason_words(c->reasons, words, sizeof words);
        for (int k = 0; k < c->nmedia && strlen(media) + 50 < sizeof media; k++)
            snprintf(media + strlen(media), sizeof media - strlen(media), "%s%s", k ? "," : "", c->media[k]);
        OUT("printer\t%s\t%s\t%d\t%s\t%s\t%s\t%d\t%d\t%s\t%s\n", p->name, p->uri,
            !strcmp(default_name(), p->name),
            !p->have_caps ? "unknown" : c->state == 3 ? "idle" : c->state == 4 ? "printing" : c->state == 5 ? "stopped" : "unreachable",
            words, c->make, c->color, c->duplex, c->media_default, media);
    }
    for (int i = 0; i < g_nfound; i++)
        if (!printer_find(g_found[i].name)) OUT("found\t%s\t%s\t%s\n", g_found[i].name, g_found[i].uri, g_found[i].make);
    for (int i = g_njobs - 1, c = 0; i >= 0 && c < 20; i--, c++) {
        job_t *j = &g_jobs[i];
        OUT("job\t%d\t%s\t%s\t%s\t%d\t%s\n", j->id, j->printer, state_word(j->state), j->title, j->pages, j->message);
    }
#undef OUT
    char path[300];
    snprintf(path, sizeof path, "%s/status", g_run_dir);
    kp_write_atomic(path, b.p ? (char *)b.p : "", b.n);
    buf_free(&b);
    g_status_dirty = 0;
}
#include "server.inc"
#include "main.inc"
