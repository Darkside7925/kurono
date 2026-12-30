// ---- the cups-compatible ipp server

#define MAX_CONN 16
typedef struct {
    int fd, local;
    buf_t in;               // header bytes, then the ipp message
    int state;              // 0 header, 1 body
    long long left;         // content-length left, or chunk bytes left
    int chunked, chunk_crlf, close_after;
    int have_ipp, docfd, too_big, body_done;
    long long doc_len, last;
    ipp_t req;
    char docpath[400];
    char path[256];
} cli_t;
static cli_t g_cli[MAX_CONN];
static int g_ncli, g_docseq;

static void cli_reset(cli_t *c) {
    ipp_free(&c->req);
    if (c->docfd >= 0) close(c->docfd);
    if (c->docpath[0]) unlink(c->docpath);
    c->docfd = -1; c->docpath[0] = 0; c->have_ipp = 0; c->too_big = 0; c->doc_len = 0;
    c->state = 0; c->left = 0; c->chunked = 0; c->chunk_crlf = 0; c->body_done = 0;
}

static void send_all(int fd, const void *d, size_t n) {
    const char *p = d;
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w > 0) { p += w; n -= w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
            struct pollfd pf = { fd, POLLOUT, 0 };
            if (poll(&pf, 1, 3000) > 0) continue;
        }
        return;
    }
}
static void http_reply(cli_t *c, const char *status, const char *type, const void *body, size_t n) {
    char h[256];
    int hl = snprintf(h, sizeof h, "HTTP/1.1 %s\r\nServer: CUPS/2.4 IPP/2.1 kprintd\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s\r\n",
                      status, type, n, c->close_after ? "Connection: close\r\n" : "");
    send_all(c->fd, h, hl);
    send_all(c->fd, body, n);
}

static int state_of(const printer_t *p) {
    for (int i = 0; i < g_njobs; i++)
        if (g_jobs[i].child > 0 && !strcmp(g_jobs[i].printer, p->name)) return 4;
    return p->have_caps && p->caps.state == 5 ? 5 : 3;
}

static void printer_attrs(ipp_t *r, const printer_t *p) {
    const caps_t *c = &p->caps;
    char uri[300], info[200];
    ipp_group(r, IPP_TAG_PRINTER);
    snprintf(uri, sizeof uri, "ipp://localhost/printers/%s", p->name);
    ipp_str(r, V_URI, "printer-uri-supported", uri);
    ipp_str(r, V_KEYWORD, "uri-authentication-supported", "none");
    ipp_str(r, V_KEYWORD, "uri-security-supported", "none");
    ipp_str(r, V_NAME, "printer-name", p->name);
    snprintf(info, sizeof info, "%s", c->make[0] ? c->make : p->name);
    ipp_str(r, V_TEXT, "printer-info", info);
    ipp_str(r, V_TEXT, "printer-location", "");
    ipp_str(r, V_TEXT, "printer-make-and-model", c->make[0] ? c->make : "IPP printer");
    ipp_str(r, V_URI, "device-uri", p->uri);
    ipp_int(r, V_ENUM, "printer-state", state_of(p));
    const char *reasons[8];
    static char rb[256];
    int nr = 0;
    snprintf(rb, sizeof rb, "%s", c->reasons);
    for (char *s = strtok(rb, ","); s && nr < 8; s = strtok(NULL, ",")) reasons[nr++] = s;
    if (!nr) reasons[nr++] = "none";
    ipp_strs(r, V_KEYWORD, "printer-state-reasons", reasons, nr);
    ipp_str(r, V_TEXT, "printer-state-message", "");
    ipp_bool(r, "printer-is-accepting-jobs", 1);
    ipp_bool(r, "printer-is-shared", 0);
    int color = !p->have_caps || c->color, duplex = c->duplex;
    // local queue, black and white, colour, duplex, copies, collate
    ipp_int(r, V_ENUM, "printer-type", 0x4 | (color ? 0x8 : 0) | (duplex ? 0x10 : 0) | 0x40 | 0x80);
    int q = 0;
    for (int i = 0; i < g_njobs; i++)
        q += g_jobs[i].state < JS_CANCELED && !strcmp(g_jobs[i].printer, p->name);
    ipp_int(r, V_INT, "queued-job-count", q);
    static const char *const ver[] = { "1.1", "2.0" };
    ipp_strs(r, V_KEYWORD, "ipp-versions-supported", ver, 2);
    static const int ops[] = { 0x2, 0x4, 0x5, 0x6, 0x8, 0x9, 0xA, 0xB, 0x39, 0x3B, 0x4001, 0x4002 };
    ipp_ints(r, V_ENUM, "operations-supported", ops, 12);
    ipp_str(r, V_CHARSET, "charset-configured", "utf-8");
    ipp_str(r, V_CHARSET, "charset-supported", "utf-8");
    ipp_str(r, V_LANG, "natural-language-configured", "en");
    ipp_str(r, V_LANG, "generated-natural-language-supported", "en");
    ipp_str(r, V_MIME, "document-format-default", "application/pdf");
    static const char *const fm[] = { "application/pdf", "application/octet-stream", "image/jpeg", "image/png",
                                      "text/plain", "image/pwg-raster", "image/urf" };
    ipp_strs(r, V_MIME, "document-format-supported", fm, 7);
    ipp_str(r, V_KEYWORD, "compression-supported", "none");
    ipp_str(r, V_KEYWORD, "pdl-override-supported", "attempted");
    ipp_int(r, V_INT, "printer-up-time", (int)time(NULL));
    const char *med[36];
    int nm = 0;
    for (int i = 0; i < c->nmedia; i++) med[nm++] = c->media[i];
    if (!nm) { med[nm++] = "iso_a4_210x297mm"; med[nm++] = "na_letter_8.5x11in"; }
    const char *def = c->media_default[0] ? c->media_default : default_media();
    ipp_strs(r, V_KEYWORD, "media-supported", med, nm);
    ipp_strs(r, V_KEYWORD, "media-ready", &def, 1);
    ipp_str(r, V_KEYWORD, "media-default", def);
    int mg = c->margin ? c->margin : 423;
    ipp_int(r, V_INT, "media-left-margin-supported", mg);
    ipp_int(r, V_INT, "media-right-margin-supported", mg);
    ipp_int(r, V_INT, "media-top-margin-supported", mg);
    ipp_int(r, V_INT, "media-bottom-margin-supported", mg);
    static const char *const sides[] = { "one-sided", "two-sided-long-edge", "two-sided-short-edge" };
    ipp_strs(r, V_KEYWORD, "sides-supported", sides, duplex ? 3 : 1);
    ipp_str(r, V_KEYWORD, "sides-default", "one-sided");
    static const char *const cm[] = { "monochrome", "color" };
    ipp_strs(r, V_KEYWORD, "print-color-mode-supported", cm, color ? 2 : 1);
    ipp_str(r, V_KEYWORD, "print-color-mode-default", color ? "color" : "monochrome");
    ipp_bool(r, "color-supported", color);
    static const int ql[] = { 3, 4, 5 };
    ipp_ints(r, V_ENUM, "print-quality-supported", ql, 3);
    ipp_int(r, V_ENUM, "print-quality-default", 4);
    ipp_range(r, "copies-supported", 1, 99);
    ipp_int(r, V_INT, "copies-default", 1);
    static const int orient[] = { 3, 4, 5, 6 };
    ipp_ints(r, V_ENUM, "orientation-requested-supported", orient, 4);
    ipp_int(r, V_ENUM, "orientation-requested-default", 3);
    ipp_bool(r, "page-ranges-supported", 1);
    ipp_int(r, V_INT, "number-up-supported", 1);
    ipp_int(r, V_INT, "number-up-default", 1);
    ipp_int(r, V_ENUM, "finishings-supported", 3);
    ipp_int(r, V_ENUM, "finishings-default", 3);
    ipp_res(r, "printer-resolution-supported", 300);
    ipp_res(r, "printer-resolution-default", 300);
    static const char *const attrs[] = { "copies", "media", "sides", "print-color-mode", "print-quality", "page-ranges", "orientation-requested" };
    ipp_strs(r, V_KEYWORD, "job-creation-attributes-supported", attrs, 7);
    ipp_bool(r, "multiple-document-jobs-supported", 0);
}

static void job_attrs(ipp_t *r, const job_t *j) {
    char uri[300];
    ipp_group(r, IPP_TAG_JOB);
    ipp_int(r, V_INT, "job-id", j->id);
    snprintf(uri, sizeof uri, "ipp://localhost/jobs/%d", j->id);
    ipp_str(r, V_URI, "job-uri", uri);
    snprintf(uri, sizeof uri, "ipp://localhost/printers/%s", j->printer);
    ipp_str(r, V_URI, "job-printer-uri", uri);
    ipp_str(r, V_NAME, "job-name", j->title);
    ipp_str(r, V_NAME, "job-originating-user-name", j->user);
    ipp_int(r, V_ENUM, "job-state", j->state);
    ipp_str(r, V_KEYWORD, "job-state-reasons",
            j->state == JS_COMPLETED ? "job-completed-successfully" : j->state == JS_CANCELED ? "job-canceled-by-user" :
            j->state == JS_ABORTED ? "aborted-by-system" : j->state == JS_PROCESSING ? "job-printing" :
            j->state == JS_HELD ? "job-incoming" : "none");
    ipp_str(r, V_TEXT, "job-state-message", j->message);
    ipp_int(r, V_INT, "time-at-creation", (int)j->created);
    ipp_int(r, V_INT, "time-at-completed", (int)j->done);
}

static void uri_tail(const ipp_t *q, const char *attr, char *out, size_t n) {
    char u[700] = "";
    ipp_vstr(ipp_find(q, attr), 0, u, sizeof u);
    const char *s = strrchr(u, '/');
    snprintf(out, n, "%.*s", (int)n - 1, s ? s + 1 : "");
}

static void ticket(const ipp_t *q, opts_t *o) {
    const ipp_attr_t *a;
    char s[128];
    if ((a = ipp_find(q, "copies"))) o->copies = ipp_vint(a, 0);
    if ((a = ipp_find(q, "media"))) ipp_vstr(a, 0, o->media, sizeof o->media);
    if ((a = ipp_find(q, "sides"))) { ipp_vstr(a, 0, s, sizeof s); o->duplex = strstr(s, "long") ? 1 : strstr(s, "short") ? 2 : 0; }
    if ((a = ipp_find(q, "print-color-mode"))) { ipp_vstr(a, 0, s, sizeof s); if (strcmp(s, "auto")) o->color = !strcmp(s, "color"); }
    if ((a = ipp_find(q, "ColorModel"))) { ipp_vstr(a, 0, s, sizeof s); o->color = strcasecmp(s, "Gray") != 0; }
    if ((a = ipp_find(q, "print-quality"))) o->quality = ipp_vint(a, 0);
    if ((a = ipp_find(q, "page-ranges"))) {
        size_t k = 0;
        for (int i = 0; i < a->nv && k + 24 < sizeof o->ranges; i++) {
            if (a->v[i].len < 8) continue;
            const uint8_t *d = a->v[i].d;
            int lo = d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3], hi = d[4] << 24 | d[5] << 16 | d[6] << 8 | d[7];
            k += snprintf(o->ranges + k, sizeof o->ranges - k, "%s%d-%d", k ? "," : "", lo, hi);
        }
    }
    int dummy;
    char none[4];
    parse_opts("", o, none, sizeof none, &dummy);      // clamp
}

static int doc_into_job(cli_t *c, job_t *j) {
    char data[400];
    job_data_path(j->id, data, sizeof data);
    if (c->docfd >= 0) { close(c->docfd); c->docfd = -1; }
    if (rename(c->docpath, data)) return -1;
    c->docpath[0] = 0;
    char mime[80] = "";
    ipp_vstr(ipp_find(&c->req, "document-format"), 0, mime, sizeof mime);
    j->in_fmt = sniff_format(data, mime);
    return j->in_fmt ? 0 : -2;
}

static void handle(cli_t *c) {
    ipp_t *q = &c->req, r;
    int op = q->code;
    ipp_init(&r, 0, q->id);
    if (q->major == 1) r.major = 1, r.minor = 1;
    ipp_group(&r, IPP_TAG_OP);
    ipp_str(&r, V_CHARSET, "attributes-charset", "utf-8");
    ipp_str(&r, V_LANG, "attributes-natural-language", "en");
    char name[128], user[64] = "";
    uri_tail(q, "printer-uri", name, sizeof name);
    ipp_vstr(ipp_find(q, "requesting-user-name"), 0, user, sizeof user);
    int status = 0;
    const char *why = NULL;

    if (op == 0x4001 || op == 0x4002 || op == 0x000B) {
        if (kp_now_ms() - g_browsed_at > 30000 || !g_browsed_at) browse_start();
        if (op == 0x4002) {
            for (int i = 0; i < g_npr; i++) printer_attrs(&r, &g_pr[i]);
            for (int i = 0; i < g_nfound; i++)
                if (!printer_find(g_found[i].name)) { printer_t *p = printer_lookup(g_found[i].name); if (p) printer_attrs(&r, p); }
        } else {
            printer_t *p = printer_lookup(op == 0x4001 ? default_name() : name);
            if (p) {
                printer_attrs(&r, p);
                static long long asked;
                if (kp_now_ms() - asked > 15000) { asked = kp_now_ms(); refresh_caps(p->name); }
            } else status = 0x0406, why = op == 0x4001 ? "No default printer" : "The printer does not exist";
        }
    } else if (op == 0x0002 || op == 0x0004 || op == 0x0005) {       // print, validate, create
        printer_t *p = printer_lookup(name);
        if (!p) status = 0x0406, why = "The printer does not exist";
        else if (op != 0x0004) {
            if (!printer_find(p->name)) {
                char err[200], nm[128], uri[600];
                snprintf(nm, sizeof nm, "%s", p->name);
                snprintf(uri, sizeof uri, "%s", p->uri);
                if (printer_add(nm, uri, err, sizeof err)) status = 0x0502, why = "The printer is not answering";
                else p = printer_find(nm);
            }
            char title[192] = "";
            ipp_vstr(ipp_find(q, "job-name"), 0, title, sizeof title);
            job_t *j = status ? NULL : job_new(p->name, title, user);
            if (!status && !j) status = 0x0507, why = "The queue is full";
            if (j) {
                ticket(q, &j->opt);
                if (op == 0x0002) {
                    int e = c->too_big || !c->docpath[0] ? -1 : doc_into_job(c, j);
                    if (e) {
                        status = c->too_big ? 0x0408 : 0x040A;
                        why = c->too_big ? "The document is too large" : "Unsupported document format";
                        j->state = JS_ABORTED;
                        snprintf(j->message, sizeof j->message, "%s", why);
                        job_save(j);
                    } else job_submit(j);
                } else job_save(j);
                if (!status) job_attrs(&r, j);
            }
        }
    } else if (op == 0x0006 || op == 0x003B) {                        // send-document, close-job
        int id = ipp_vint(ipp_find(q, "job-id"), 0);
        if (!id) { char t[32]; uri_tail(q, "job-uri", t, sizeof t); id = atoi(t); }
        job_t *j = job_find(id);
        if (!j) status = 0x0406, why = "No such job";
        else {
            if (op == 0x0006 && c->docpath[0] && c->doc_len > 0) {
                if (j->state != JS_HELD) status = 0x0509, why = "Only one document per job";
                else if (c->too_big) status = 0x0408, why = "The document is too large";
                else if (doc_into_job(c, j)) status = 0x040A, why = "Unsupported document format";
            }
            int last = op == 0x003B || ipp_vint(ipp_find(q, "last-document"), 0);
            if (!status && last && j->state == JS_HELD) {
                char data[400];
                job_data_path(j->id, data, sizeof data);
                if (!access(data, R_OK)) job_submit(j);
                else job_cancel(j);
            } else if (status && j->state == JS_HELD) job_cancel(j);
            if (!status) job_attrs(&r, j);
        }
    } else if (op == 0x0008) {
        int id = ipp_vint(ipp_find(q, "job-id"), 0);
        if (!id) { char t[32]; uri_tail(q, "job-uri", t, sizeof t); id = atoi(t); }
        job_t *j = job_find(id);
        if (!j) status = 0x0406, why = "No such job";
        else if (job_cancel(j)) status = 0x0404, why = "The job is already finished";
    } else if (op == 0x0039 || op == 0x0012) {
        for (int i = 0; i < g_njobs; i++)
            if (!name[0] || !strcasecmp(g_jobs[i].printer, name)) job_cancel(&g_jobs[i]);
    } else if (op == 0x0009) {
        int id = ipp_vint(ipp_find(q, "job-id"), 0);
        if (!id) { char t[32]; uri_tail(q, "job-uri", t, sizeof t); id = atoi(t); }
        job_t *j = job_find(id);
        if (j) job_attrs(&r, j);
        else status = 0x0406, why = "No such job";
    } else if (op == 0x000A) {
        char which[32] = "";
        ipp_vstr(ipp_find(q, "which-jobs"), 0, which, sizeof which);
        for (int i = 0; i < g_njobs; i++) {
            int done = g_jobs[i].state >= JS_CANCELED;
            if (strcmp(which, "all") && done != !strcmp(which, "completed")) continue;
            if (name[0] && strcasecmp(g_jobs[i].printer, name)) continue;
            job_attrs(&r, &g_jobs[i]);
        }
    } else if (op >= 0x4003 && op <= 0x400A && op != 0x4005 && !c->local) {
        status = 0x0401; why = "Printers can only be changed over the local socket";
    } else if (op == 0x4003) {                                        // add-modify
        char uri[600] = "", err[200];
        ipp_vstr(ipp_find(q, "device-uri"), 0, uri, sizeof uri);
        if (uri[0] && printer_add(name, uri, err, sizeof err)) status = 0x0502, why = "The printer is not answering";
        else if (!uri[0] && !printer_find(name)) status = 0x0406, why = "No such printer";
    } else if (op == 0x4004) {
        if (printer_remove(name)) status = 0x0406, why = "No such printer";
    } else if (op == 0x400A) {
        printer_t *p = printer_find(name);
        if (p) { snprintf(g_default, sizeof g_default, "%s", p->name); printers_save(); }
        else status = 0x0406, why = "No such printer";
    } else if (op == 0x4005) status = 0x0406, why = "No classes";
    else status = 0x0501, why = "Operation not supported";

    r.code = status;
    if (why) {                                 // the message belongs to the first group
        ipp_t e;
        ipp_init(&e, status, q->id);
        e.major = r.major; e.minor = r.minor;
        ipp_group(&e, IPP_TAG_OP);
        ipp_str(&e, V_CHARSET, "attributes-charset", "utf-8");
        ipp_str(&e, V_LANG, "attributes-natural-language", "en");
        ipp_str(&e, V_TEXT, "status-message", why);
        ipp_free(&r);
        r = e;
    }
    buf_t b = { 0 };
    ipp_encode(&r, &b);
    http_reply(c, "200 OK", "application/ipp", b.p, b.n);
    buf_free(&b);
    ipp_free(&r);
    g_status_dirty = 1;
}

// body bytes: the ipp message first, everything after it is the document
static int body_bytes(cli_t *c, const uint8_t *d, size_t n) {
    if (!c->have_ipp) {
        buf_put(&c->in, d, n);
        long used = ipp_decode(&c->req, c->in.p, c->in.n);
        if (used < 0 || (!used && c->in.n > 1 << 20)) return -1;
        if (!used) return 0;
        c->have_ipp = 1;
        size_t rest = c->in.n - used;
        uint8_t *keep = rest ? malloc(rest) : NULL;
        if (rest) memcpy(keep, c->in.p + used, rest);
        c->in.n = 0;
        int rc = rest ? body_bytes(c, keep, rest) : 0;
        free(keep);
        return rc;
    }
    if (c->req.code != 0x0002 && c->req.code != 0x0006) return 0;
    if (c->docfd < 0 && !c->docpath[0]) {
        snprintf(c->docpath, sizeof c->docpath, "%s/in-%d-%d", g_spool_dir, (int)getpid(), ++g_docseq);
        c->docfd = open(c->docpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    }
    c->doc_len += n;
    if (c->doc_len > MAX_DOC || c->docfd < 0 || write(c->docfd, d, n) != (ssize_t)n) {
        c->too_big = 1;
        if (c->docfd >= 0 && ftruncate(c->docfd, 0)) {}
    }
    return 0;
}

// returns -1 to drop the client
static int cli_data(cli_t *c, const uint8_t *d, size_t n) {
    size_t i = 0;
    while (i < n || c->body_done) {
        if (c->body_done) {
            if (!c->have_ipp) return -1;
            handle(c);
            if (c->close_after) return -1;
            cli_reset(c);
            c->in.n = 0;
            continue;
        }
        if (c->state == 0) {                      // http header
            buf_put(&c->in, d + i, 1);
            i++;
            if (c->in.n > 8192) return -1;
            if (c->in.n < 4 || memcmp(c->in.p + c->in.n - 4, "\r\n\r\n", 4)) continue;
            char *h = (char *)c->in.p, method[8] = "";
            if (sscanf(h, "%7s %255s", method, c->path) != 2) return -1;
            c->close_after = strcasestr(h, "Connection: close") != NULL;
            const char *cl = strcasestr(h, "\nContent-Length:");
            c->chunked = strcasestr(h, "\nTransfer-Encoding: chunked") != NULL;
            c->left = cl ? atoll(cl + 16) : 0;
            int cont = strcasestr(h, "100-continue") != NULL;
            c->in.n = 0;
            if (strcmp(method, "POST")) {         // no ppd files or web pages here
                http_reply(c, "404 Not Found", "text/plain", "", 0);
                if (c->close_after) return -1;
                continue;
            }
            if (cont) send_all(c->fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
            c->state = 1;
            if (c->chunked) c->left = -1;          // next: a chunk size line
            else if (c->left <= 0) return -1;
            continue;
        }
        if (c->chunked && c->left <= 0) {
            static const char *hexd = "0123456789abcdefABCDEF";
            char ch = d[i++];
            if (c->left == -1) { c->left = 0; c->chunk_crlf = 0; }
            // chunk_crlf: 0 reading size, 1 after data, 2 trailer
            if (c->chunk_crlf == 1) { if (ch == '\n') c->left = -1; continue; }
            if (c->chunk_crlf == 2) { if (ch == '\n') c->body_done = 1; continue; }
            static long long sz[MAX_CONN];
            static int ext[MAX_CONN];
            int k = (int)(c - g_cli);
            if (ch == '\n') {
                if (!sz[k]) c->chunk_crlf = 2;
                else c->left = sz[k];
                sz[k] = 0; ext[k] = 0;
            } else if (ch == ';') ext[k] = 1;
            else if (!ext[k] && strchr(hexd, ch) && ch) {
                int v = isdigit((unsigned char)ch) ? ch - '0' : (tolower((unsigned char)ch) - 'a' + 10);
                sz[k] = sz[k] * 16 + v;
                if (sz[k] > 1ll << 31) return -1;
            }
            continue;
        }
        size_t take = n - i < (size_t)c->left ? n - i : (size_t)c->left;
        if (body_bytes(c, d + i, take)) return -1;
        i += take;
        c->left -= take;
        if (!c->left) {
            if (c->chunked) c->chunk_crlf = 1;
            else c->body_done = 1;
        }
    }
    return 0;
}
