// the job queue: each job prints in its own child so the service never blocks
#include "jobs.h"

job_t g_jobs[MAX_JOBS];
int g_njobs, g_next_id = 1, g_status_dirty = 1;

job_t *job_find(int id) {
    for (int i = 0; i < g_njobs; i++) if (g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}
void job_data_path(int id, char *out, size_t n) { snprintf(out, n, "%s/job-%d.dat", g_spool_dir, id); }
static void job_path(int id, const char *ext, char *out, size_t n) { snprintf(out, n, "%s/job-%d.%s", g_spool_dir, id, ext); }

const char *state_word(int s) {
    return s == JS_PENDING ? "waiting" : s == JS_HELD ? "held" : s == JS_PROCESSING ? "printing" :
           s == JS_CANCELED ? "canceled" : s == JS_ABORTED ? "failed" : s == JS_COMPLETED ? "done" : "?";
}

// ipp state reasons in plain words
const char *reason_words(const char *r, char *out, size_t n) {
    static const struct { const char *k, *v; } t[] = {
        { "media-empty", "out of paper" }, { "media-needed", "out of paper" }, { "media-jam", "paper jam" },
        { "toner-empty", "out of toner" }, { "marker-supply-empty", "out of ink or toner" },
        { "toner-low", "toner low" }, { "marker-supply-low", "ink low" }, { "door-open", "a door is open" },
        { "cover-open", "the cover is open" }, { "offline", "offline" }, { "paused", "paused" },
        { "output-area-full", "output tray full" }, { "input-tray-missing", "paper tray missing" },
    };
    out[0] = 0;
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++)
        if (r && strstr(r, t[i].k) && !strstr(out, t[i].v))
            snprintf(out + strlen(out), n - strlen(out), "%s%s", out[0] ? ", " : "", t[i].v);
    return out;
}

void job_save(job_t *j) {
    char path[400], b[1200];
    job_path(j->id, "job", path, sizeof path);
    int n = snprintf(b, sizeof b,
        "printer=%s\nuser=%s\ntitle=%s\nstate=%d\nfmt=%d\npages=%d\nremote=%d\nattempts=%d\ncreated=%lld\ndone=%lld\n"
        "copies=%d\nmedia=%s\nduplex=%d\ncolor=%d\nquality=%d\nranges=%s\ntest=%d\nmessage=%s\n",
        j->printer, j->user, j->title, j->state, j->in_fmt, j->pages, j->remote_id, j->attempts, j->created, j->done,
        j->opt.copies, j->opt.media, j->opt.duplex, j->opt.color, j->opt.quality, j->opt.ranges, j->test, j->message);
    kp_write_atomic(path, b, n);
    g_status_dirty = 1;
}

static void job_parse(job_t *j, char *d) {
    char *save = NULL;
    for (char *l = strtok_r(d, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *v = strchr(l, '=');
        if (!v) continue;
        *v++ = 0;
#define S(k, f) if (!strcmp(l, k)) snprintf(f, sizeof f, "%s", v)
#define I(k, f) if (!strcmp(l, k)) f = atoll(v)
        S("printer", j->printer); S("user", j->user); S("title", j->title); S("message", j->message);
        S("media", j->opt.media); S("ranges", j->opt.ranges);
        I("state", j->state); I("fmt", j->in_fmt); I("pages", j->pages); I("remote", j->remote_id);
        I("attempts", j->attempts); I("created", j->created); I("done", j->done); I("copies", j->opt.copies);
        I("duplex", j->opt.duplex); I("color", j->opt.color); I("quality", j->opt.quality); I("test", j->test);
#undef S
#undef I
    }
}

static int cmp_id(const void *a, const void *b) { return ((const job_t *)a)->id - ((const job_t *)b)->id; }

void jobs_load(void) {
    DIR *d = opendir(g_spool_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_njobs < MAX_JOBS) {
        int id;
        char ext[8];
        if (sscanf(e->d_name, "job-%d.%7s", &id, ext) != 2 || strcmp(ext, "job")) continue;
        char path[400];
        job_path(id, "job", path, sizeof path);
        size_t n;
        char *t = kp_read_file(path, &n);
        if (!t) continue;
        job_t *j = &g_jobs[g_njobs++];
        memset(j, 0, sizeof *j);
        j->id = id;
        opts_default(&j->opt);
        job_parse(j, t);
        free(t);
        if (id >= g_next_id) g_next_id = id + 1;
        // a job caught printing by a restart goes back to the queue. a half received one is dropped
        char data[400];
        job_data_path(id, data, sizeof data);
        if (j->state == JS_PROCESSING) { j->state = JS_PENDING; snprintf(j->message, sizeof j->message, "restarted"); }
        if (j->state == JS_HELD) { j->state = JS_ABORTED; snprintf(j->message, sizeof j->message, "the program never finished sending it"); unlink(data); }
        if (j->state == JS_PENDING && access(data, R_OK)) { j->state = JS_ABORTED; snprintf(j->message, sizeof j->message, "the document was lost in the restart"); }
        job_save(j);
    }
    closedir(d);
    qsort(g_jobs, g_njobs, sizeof *g_jobs, cmp_id);
}

job_t *job_new(const char *printer, const char *title, const char *user) {
    if (g_njobs == MAX_JOBS) {                    // drop the oldest finished one
        int k = 0;
        while (k < g_njobs && g_jobs[k].state < JS_CANCELED) k++;
        if (k == g_njobs) return NULL;
        char path[400];
        job_path(g_jobs[k].id, "job", path, sizeof path);
        unlink(path);
        memmove(&g_jobs[k], &g_jobs[k + 1], (g_njobs - k - 1) * sizeof *g_jobs);
        g_njobs--;
    }
    job_t *j = &g_jobs[g_njobs++];
    memset(j, 0, sizeof *j);
    j->id = g_next_id++;
    opts_default(&j->opt);
    j->state = JS_HELD;
    j->created = time(NULL);
    snprintf(j->printer, sizeof j->printer, "%s", printer);
    snprintf(j->title, sizeof j->title, "%s", title && title[0] ? title : "document");
    snprintf(j->user, sizeof j->user, "%s", user && user[0] ? user : "user");
    for (char *p = j->title; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
    for (char *p = j->user; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
    return j;
}

static void job_finish(job_t *j, int state, const char *msg) {
    j->state = state;
    j->done = time(NULL);
    if (msg) snprintf(j->message, sizeof j->message, "%s", msg);
    char data[400];
    job_data_path(j->id, data, sizeof data);
    unlink(data);
    job_save(j);
    kp_log("job %d %s: %s", j->id, state_word(state), j->message);
    char b[600];
    if (state == JS_COMPLETED) {
        snprintf(b, sizeof b, "%s on %s", j->title, j->printer);
        kp_event(1, "Printed", b);
    } else if (state == JS_ABORTED) {
        snprintf(b, sizeof b, "%s: %s", j->title, j->message);
        kp_event(3, "Printing failed", b);
    }
    kp_event(-1, "save", "");
}

void job_submit(job_t *j) {
    char data[400];
    job_data_path(j->id, data, sizeof data);
    j->state = JS_PENDING;
    job_save(j);
    struct stat st;
    kp_log("job %d queued for %s: '%s', %lld bytes", j->id, j->printer, j->title,
           stat(data, &st) ? 0LL : (long long)st.st_size);
    kp_event(-1, "save", "");
}

// ---- the child side

static job_t *cj;
static char cprog[400];
static void child_prog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void child_prog(const char *fmt, ...) {
    char msg[256], b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    int n = snprintf(b, sizeof b, "remote=%d\npages=%d\nmessage=%s\n", cj->remote_id, cj->pages, msg);
    kp_write_atomic(cprog, b, n);
}
static void page_cb(int n, void *arg) { (void)arg; cj->pages = n; child_prog("preparing page %d", n); }
static void send_cb(long long sent, void *arg) {
    static long long last;
    long long total = *(long long *)arg;
    if (kp_now_ms() - last < 700 && sent < total) return;
    last = kp_now_ms();
    child_prog("sending %d%%", total ? (int)(sent * 100 / total) : 100);
}

static void base_request(ipp_t *q, int op, const printer_t *p) {
    ipp_init(q, op, 1);
    ipp_group(q, IPP_TAG_OP);
    ipp_str(q, V_CHARSET, "attributes-charset", "utf-8");
    ipp_str(q, V_LANG, "attributes-natural-language", "en");
    ipp_str(q, V_URI, "printer-uri", p->uri);
}

static int latin_only(const char *path) {
    size_t n;
    unsigned char *d = (unsigned char *)kp_read_file(path, &n);
    int ok = 1;
    for (size_t i = 0; d && i < n; i++)
        if (d[i] >= 0xC4) { ok = 0; break; }
    free(d);
    return ok;
}

static const char *mime_of(int f) {
    return f == FMT_PDF ? "application/pdf" : f == FMT_JPEG ? "image/jpeg" : f == FMT_PWG ? "image/pwg-raster" :
           f == FMT_URF ? "image/urf" : f == FMT_PNG ? "image/png" : "text/plain";
}

// returns the child's exit code: 0 done, 1 failed, 2 try again later, 3 canceled at the printer
static int run_job(job_t *j) {
    cj = j;
    job_path(j->id, "prog", cprog, sizeof cprog);
    printer_t *p = printer_find(j->printer);
    if (!p) { child_prog("the printer was removed"); return 1; }
    char err[256] = "";
    child_prog("contacting the printer");
    if (printer_query(p, err, sizeof err)) {
        child_prog("%s", err);
        return strstr(err, "certificate") ? 1 : 2;
    }
    caps_save(p);
    if (!p->caps.accepting) { child_prog("the printer is not accepting jobs"); return 2; }

    char data[400], conv[400];
    job_data_path(j->id, data, sizeof data);
    job_path(j->id, "out", conv, sizeof conv);
    caps_t *c = &p->caps;
    opts_t o = j->opt;
    if (!o.media[0]) snprintf(o.media, sizeof o.media, "%s", c->media_default[0] ? c->media_default : default_media());

    int send_fmt = 0;
    int plain = !o.ranges[0] || c->pageranges;
    int want_gray_raster = o.color == 0 && c->color;    // colour mode is also sent as an attribute
    (void)want_gray_raster;
    if (j->in_fmt == FMT_PDF && (c->formats & FMT_PDF) && plain) send_fmt = FMT_PDF;
    else if (j->in_fmt == FMT_JPEG && (c->formats & FMT_JPEG) && !o.ranges[0]) send_fmt = FMT_JPEG;
    else if (j->in_fmt == FMT_PWG && (c->formats & FMT_PWG) && !o.ranges[0]) send_fmt = FMT_PWG;
    else if (j->in_fmt == FMT_URF && (c->formats & FMT_URF) && !o.ranges[0]) send_fmt = FMT_URF;
    const char *doc = data;
    if (!send_fmt) {
        int target = 0;
        if (j->in_fmt == FMT_TEXT && (c->formats & FMT_PDF) && latin_only(data)) target = FMT_PDF;
        else if (c->formats & FMT_PWG) target = FMT_PWG;
        else if (c->formats & FMT_URF) target = FMT_URF;
        else if ((c->formats & FMT_PDF) && j->in_fmt != FMT_PWG) target = FMT_PDF;
        if (!target) { child_prog("the printer takes none of the formats kurono can make"); return 1; }
        child_prog("preparing");
        int n = render_job(data, j->in_fmt, conv, target, p, &o, page_cb, NULL, err, sizeof err);
        if (n < 0) { child_prog("%s", err); return 1; }
        j->pages = n;
        doc = conv;
        send_fmt = target;
    }

    int rounds = 1, attr_copies = o.copies;
    if (o.copies > 1 && c->copies_max < o.copies) rounds = o.copies, attr_copies = 1;

    uri_t u;
    uri_parse(p->uri, &u);
    int fd = open(doc, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { child_prog("cannot read the job"); return 1; }
    long long total = st.st_size;
    int rc = 0;
    for (int round = 0; round < rounds && !rc; round++) {
        ipp_t q, r;
        base_request(&q, 0x0002, p);
        ipp_str(&q, V_NAME, "requesting-user-name", j->user);
        ipp_str(&q, V_NAME, "job-name", j->title);
        ipp_str(&q, V_MIME, "document-format", mime_of(send_fmt));
        ipp_group(&q, IPP_TAG_JOB);
        if (attr_copies > 1) ipp_int(&q, V_INT, "copies", attr_copies);
        int w, h, ok = 0;
        for (int i = 0; i < c->nmedia; i++) if (!strcmp(c->media[i], o.media)) ok = 1;
        if (ok && !media_size(o.media, &w, &h)) ipp_str(&q, V_KEYWORD, "media", o.media);
        if (o.duplex >= 0 && c->duplex)
            ipp_str(&q, V_KEYWORD, "sides", o.duplex == 0 ? "one-sided" : o.duplex == 1 ? "two-sided-long-edge" : "two-sided-short-edge");
        if (o.color >= 0 && c->color) ipp_str(&q, V_KEYWORD, "print-color-mode", o.color ? "color" : "monochrome");
        if (c->quality_mask & (1 << o.quality)) ipp_int(&q, V_ENUM, "print-quality", o.quality);
        if (o.ranges[0] && c->pageranges && doc == data && send_fmt == FMT_PDF) {
            const char *s = o.ranges;
            ipp_attr_t *a = NULL;
            while (*s) {
                char *e;
                long lo = strtol(s, &e, 10), hi = lo;
                if (e == s) break;
                if (*e == '-') { s = e + 1; hi = strtol(s, &e, 10); if (e == s) hi = 10000; }
                uint8_t b[8] = { lo >> 24, lo >> 16, lo >> 8, lo, hi >> 24, hi >> 16, hi >> 8, hi };
                if (!a) a = ipp_add(&q, V_RANGE, "page-ranges", b, 8);
                else ipp_addv(a, b, 8);
                s = *e == ',' ? e + 1 : e;
                if (*e != ',') break;
            }
        }
        rc = ipp_request(&u, p->pin, NULL, &q, fd, send_cb, &total, &r, 120000, err, sizeof err);
        ipp_free(&q);
        if (rc) { child_prog("%s", err); close(fd); unlink(conv); return 2; }
        if (r.code >= 0x0400) {
            char sm[160] = "";
            ipp_vstr(ipp_find(&r, "status-message"), 0, sm, sizeof sm);
            int busy = r.code == 0x0507 || r.code == 0x0506 || r.code == 0x0502;
            child_prog("the printer refused the job: %s (0x%04x)", sm[0] ? sm : "no reason given", r.code);
            ipp_free(&r);
            close(fd); unlink(conv);
            return busy ? 2 : 1;
        }
        j->remote_id = ipp_vint(ipp_find(&r, "job-id"), 0);
        ipp_free(&r);
        child_prog("sent, printing");

        // follow it until the printer says it is finished
        long long last_ok = kp_now_ms();
        char warned[128] = "";
        for (int n = 0;; n++) {
            usleep(n < 5 ? 400000 : 2000000);
            base_request(&q, 0x0009, p);
            ipp_int(&q, V_INT, "job-id", j->remote_id);
            ipp_str(&q, V_NAME, "requesting-user-name", j->user);
            int qr = ipp_request(&u, p->pin, NULL, &q, -1, NULL, NULL, &r, 15000, err, sizeof err);
            ipp_free(&q);
            if (qr) {
                if (kp_now_ms() - last_ok > 120000) { child_prog("the printer stopped answering after it got the job"); close(fd); unlink(conv); return 1; }
                child_prog("waiting for the printer to answer");
                continue;
            }
            last_ok = kp_now_ms();
            if (r.code >= 0x0400) { ipp_free(&r); break; }      // forgotten: it is done
            int js = ipp_vint(ipp_find(&r, "job-state"), 0);
            char why[256] = "";
            const ipp_attr_t *a = ipp_find(&r, "job-state-reasons");
            ipp_vstr(a, 0, why, sizeof why);
            ipp_free(&r);
            if (js == JS_COMPLETED) break;
            if (js == JS_CANCELED) { child_prog("canceled at the printer"); close(fd); unlink(conv); return 3; }
            if (js == JS_ABORTED) { child_prog("the printer gave up on the job%s%s", why[0] && strcmp(why, "none") ? ": " : "", why[0] && strcmp(why, "none") ? why : ""); close(fd); unlink(conv); return 1; }
            if (n % 3 == 0 && !printer_query(p, err, sizeof err)) {
                caps_save(p);
                char words[200];
                reason_words(p->caps.reasons, words, sizeof words);
                if (words[0]) child_prog("%s", words);
                else child_prog("printing");
                if (words[0] && strcmp(words, warned) && (p->caps.state == 5 || strstr(words, "paper") || strstr(words, "jam"))) {
                    kp_event(2, p->name, words);
                    snprintf(warned, sizeof warned, "%s", words);
                }
            }
        }
    }
    close(fd);
    unlink(conv);
    child_prog("done");
    return 0;
}

static void child_read(job_t *j) {
    char path[400];
    job_path(j->id, "prog", path, sizeof path);
    size_t n;
    char *d = kp_read_file(path, &n);
    if (!d) return;
    char msg[256];
    snprintf(msg, sizeof msg, "%s", j->message);
    int r = j->remote_id, pages = j->pages;
    job_parse(j, d);
    free(d);
    if (strcmp(msg, j->message) || r != j->remote_id || pages != j->pages) job_save(j);
}

static void cancel_remote(const job_t *j) {
    if (!j->remote_id) return;
    printer_t *p = printer_find(j->printer);
    if (!p) return;
    if (fork()) return;
    uri_t u;
    ipp_t q, r;
    char err[200];
    if (!uri_parse(p->uri, &u)) {
        base_request(&q, 0x0008, p);
        ipp_int(&q, V_INT, "job-id", j->remote_id);
        ipp_str(&q, V_NAME, "requesting-user-name", j->user);
        ipp_request(&u, p->pin, NULL, &q, -1, NULL, NULL, &r, 15000, err, sizeof err);
    }
    _exit(0);
}

int job_cancel(job_t *j) {
    if (j->state >= JS_CANCELED) return -1;
    if (j->child > 0) {
        kill(j->child, SIGKILL);
        child_read(j);                     // learn the printer's job id first
        j->child = 0;
    }
    cancel_remote(j);
    char path[400];
    job_path(j->id, "out", path, sizeof path);
    unlink(path);
    job_finish(j, JS_CANCELED, "canceled");
    return 0;
}

void jobs_tick(void) {
    time_t now = time(NULL);
    for (int i = 0; i < g_njobs; i++) {
        job_t *j = &g_jobs[i];
        if (j->child > 0) { child_read(j); continue; }
        if (j->state == JS_HELD && now - j->created > 300) job_finish(j, JS_ABORTED, "the program never finished sending it");
        if (j->state != JS_PENDING || j->retry_at > now) continue;
        int busy = 0;
        for (int k = 0; k < g_njobs; k++)      // one at a time per printer, in order
            if (k != i && !strcmp(g_jobs[k].printer, j->printer) &&
                (g_jobs[k].child > 0 || (k < i && g_jobs[k].state == JS_PENDING))) busy = 1;
        if (busy) continue;
        char path[400];
        job_path(j->id, "prog", path, sizeof path);
        unlink(path);
        j->state = JS_PROCESSING;
        j->remote_id = 0;
        snprintf(j->message, sizeof j->message, "starting");
        job_save(j);
        pid_t pid = fork();
        if (!pid) {
            signal(SIGTERM, SIG_DFL);
            _exit(run_job(j));
        }
        if (pid < 0) { j->state = JS_PENDING; j->retry_at = now + 10; snprintf(j->message, sizeof j->message, "cannot start a worker"); job_save(j); }
        else j->child = pid;
    }
}

void job_child_exit(pid_t pid, int status) {
    for (int i = 0; i < g_njobs; i++) {
        job_t *j = &g_jobs[i];
        if (j->child != pid) continue;
        j->child = 0;
        child_read(j);
        printer_t *p = printer_find(j->printer);
        if (p) caps_load(p);
        int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        // the worker's last look was taken while its own job was printing
        if (p && rc == 0 && p->caps.state == 4) { p->caps.state = 3; caps_save(p); }
        if (rc == 0) job_finish(j, JS_COMPLETED, "done");
        else if (rc == 3) job_finish(j, JS_CANCELED, NULL);
        else if (rc == 2 && time(NULL) - j->created < 86400) {
            j->attempts++;
            j->state = JS_PENDING;
            j->retry_at = time(NULL) + (j->attempts < 6 ? 5 * j->attempts : 30);
            if (j->attempts == 1) {
                char b[500];
                snprintf(b, sizeof b, "%s. The job stays queued and is tried again.", j->message);
                kp_event(2, j->printer, b);
            }
            job_save(j);
            kp_log("job %d waits: %s", j->id, j->message);
            kp_event(-1, "save", "");
        } else {
            if (rc < 0) snprintf(j->message, sizeof j->message, "the print worker crashed (signal %d)", WTERMSIG(status));
            job_finish(j, JS_ABORTED, NULL);
        }
        return;
    }
}

int jobs_active(void) {
    int n = 0;
    for (int i = 0; i < g_njobs; i++) n += g_jobs[i].state < JS_CANCELED;
    return n;
}
