// configured printers and what each one can do
#include "kp.h"

printer_t g_pr[MAX_PRINTERS];
int g_npr;
char g_default[128];

int valid_name(const char *s) {
    size_t n = strlen(s);
    if (!n || n > 100) return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '-' && s[i] != '.') return 0;
    return s[0] != '.';
}
void sanitize_name(const char *in, char *out, size_t n) {
    size_t k = 0;
    for (const char *p = in; *p && k + 1 < n && k < 60; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '.') out[k++] = c;
        else if (k && out[k - 1] != '_') out[k++] = '_';
    }
    while (k && (out[k - 1] == '_' || out[k - 1] == '.')) k--;
    out[k] = 0;
    if (!k || out[0] == '.') snprintf(out, n, "printer");
}

printer_t *printer_find(const char *name) {
    for (int i = 0; i < g_npr; i++) if (!strcasecmp(g_pr[i].name, name)) return &g_pr[i];
    return NULL;
}

static void res_list(const ipp_attr_t *a, int *out, int *n) {
    *n = 0;
    for (int i = 0; a && i < a->nv && *n < 8; i++) {
        if (a->v[i].len < 9) continue;
        const uint8_t *d = a->v[i].d;
        int v = d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3];
        if (d[8] == 4) v = (int)(v * 2.54 + 0.5);
        if (v >= 75 && v <= 2400) out[(*n)++] = v;
    }
}

void caps_from_ipp(caps_t *c, const ipp_t *r) {
    memset(c, 0, sizeof *c);
    const ipp_attr_t *a = ipp_find(r, "document-format-supported");
    if (ipp_has(a, "application/pdf")) c->formats |= FMT_PDF;
    if (ipp_has(a, "image/jpeg")) c->formats |= FMT_JPEG;
    if (ipp_has(a, "image/png")) c->formats |= FMT_PNG;
    if (ipp_has(a, "image/pwg-raster")) c->formats |= FMT_PWG;
    if (ipp_has(a, "image/urf")) c->formats |= FMT_URF;
    c->color = ipp_vint(ipp_find(r, "color-supported"), 0) || ipp_has(ipp_find(r, "print-color-mode-supported"), "color");
    a = ipp_find(r, "sides-supported");
    c->duplex = ipp_has(a, "two-sided-long-edge");
    a = ipp_find(r, "copies-supported");
    c->copies_max = 1;
    if (a && a->tag == V_RANGE && a->v[0].len >= 8) c->copies_max = a->v[0].d[6] << 8 | a->v[0].d[7];
    c->pageranges = ipp_vint(ipp_find(r, "page-ranges-supported"), 0);
    a = ipp_find(r, "print-quality-supported");
    for (int q = 3; q <= 5; q++) if (ipp_has_int(a, q)) c->quality_mask |= 1 << q;
    res_list(ipp_find(r, "pwg-raster-document-resolution-supported"), c->dpi_pwg, &c->dpi_pwg_n);
    a = ipp_find(r, "pwg-raster-document-type-supported");
    c->pwg_color = ipp_has(a, "srgb_8");
    c->pwg_gray = ipp_has(a, "sgray_8");
    if (!c->pwg_color && !c->pwg_gray) c->pwg_color = c->color, c->pwg_gray = 1;
    a = ipp_find(r, "pwg-raster-document-sheet-back");
    ipp_vstr(a, 0, c->sheet_back, sizeof c->sheet_back);
    a = ipp_find(r, "urf-supported");
    for (int i = 0; a && i < a->nv; i++) {
        char s[64];
        ipp_vstr(a, i, s, sizeof s);
        if (!strncmp(s, "RS", 2)) {
            char *p = s + 2;
            while (*p && c->urf_dpi_n < 8) {
                int v = (int)strtol(p, &p, 10);
                if (v) c->urf_dpi[c->urf_dpi_n++] = v;
                if (*p != '-') break;
                p++;
            }
        }
        if (!strncmp(s, "SRGB24", 6)) c->urf_color = 1;
        if (!strncmp(s, "DM", 2)) c->urf_duplex = 1;
    }
    a = ipp_find(r, "media-supported");
    for (int i = 0; a && i < a->nv && c->nmedia < 32; i++) {
        char s[48];
        int w, h;
        ipp_vstr(a, i, s, sizeof s);
        if (strncmp(s, "custom_", 7) && !media_size(s, &w, &h)) snprintf(c->media[c->nmedia++], 48, "%s", s);
    }
    a = ipp_find(r, "media-ready");
    char ready[48] = "";
    ipp_vstr(a, 0, ready, sizeof ready);
    ipp_vstr(ipp_find(r, "media-default"), 0, c->media_default, sizeof c->media_default);
    int w, h;
    if (ready[0] && !media_size(ready, &w, &h)) snprintf(c->media_default, sizeof c->media_default, "%s", ready);
    if (c->media_default[0] && media_size(c->media_default, &w, &h)) c->media_default[0] = 0;
    a = ipp_find(r, "media-left-margin-supported");
    c->margin = a ? ipp_vint(a, a->nv - 1) : 423;
    ipp_vstr(ipp_find(r, "printer-make-and-model"), 0, c->make, sizeof c->make);
    for (char *p = c->make; *p; p++) if (*p == '\t') *p = ' ';
    c->state = ipp_vint(ipp_find(r, "printer-state"), 0);
    a = ipp_find(r, "printer-state-reasons");
    size_t k = 0;
    for (int i = 0; a && i < a->nv; i++) {
        char s[64];
        ipp_vstr(a, i, s, sizeof s);
        if (strcmp(s, "none")) k += snprintf(c->reasons + k, k < sizeof c->reasons ? sizeof c->reasons - k : 0, "%s%s", k ? "," : "", s);
        if (k >= sizeof c->reasons) break;
    }
    a = ipp_find(r, "printer-is-accepting-jobs");
    c->accepting = a ? ipp_vint(a, 0) : 1;
}

int printer_query(printer_t *p, char *err, size_t errn) {
    uri_t u;
    if (uri_parse(p->uri, &u)) { snprintf(err, errn, "not a printer address: %s", p->uri); return -1; }
    ipp_t q, r;
    ipp_init(&q, 0x000B, 1);
    ipp_group(&q, IPP_TAG_OP);
    ipp_str(&q, V_CHARSET, "attributes-charset", "utf-8");
    ipp_str(&q, V_LANG, "attributes-natural-language", "en");
    ipp_str(&q, V_URI, "printer-uri", p->uri);
    ipp_str(&q, V_NAME, "requesting-user-name", "user");
    static const char *const want[] = { "all", "media-col-database" };
    ipp_strs(&q, V_KEYWORD, "requested-attributes", want, 1);
    char seen[65] = "";
    int rc = ipp_request(&u, p->pin, seen, &q, -1, NULL, NULL, &r, 20000, err, errn);
    ipp_free(&q);
    if (rc) return -1;
    if (r.code >= 0x0400 || !ipp_find(&r, "printer-state")) {
        snprintf(err, errn, "%s answered but is not a printer at this path (ipp status 0x%04x)", u.host, r.code);
        ipp_free(&r);
        return -1;
    }
    if (!p->pin[0] && seen[0]) snprintf(p->pin, sizeof p->pin, "%s", seen);
    caps_from_ipp(&p->caps, &r);
    p->have_caps = 1;
    ipp_free(&r);
    return 0;
}

static void conf_path(char *out, size_t n, const char *f) { snprintf(out, n, "%s/%s", g_conf_dir, f); }

int caps_save(const printer_t *p) {
    char path[400], f[160];
    snprintf(f, sizeof f, "%s.caps", p->name);
    conf_path(path, sizeof path, f);
    return kp_write_atomic(path, (const char *)&p->caps, sizeof p->caps);
}
int caps_load(printer_t *p) {
    char path[400], f[160];
    snprintf(f, sizeof f, "%s.caps", p->name);
    conf_path(path, sizeof path, f);
    size_t n = 0;
    char *d = kp_read_file(path, &n);
    if (d && n == sizeof p->caps) {
        memcpy(&p->caps, d, n);
        p->have_caps = 1;
        p->caps.make[sizeof p->caps.make - 1] = 0;
        p->caps.reasons[sizeof p->caps.reasons - 1] = 0;
        if (p->caps.nmedia > 32 || p->caps.nmedia < 0) p->caps.nmedia = 0;
        if (p->caps.dpi_pwg_n > 8) p->caps.dpi_pwg_n = 0;
        if (p->caps.urf_dpi_n > 8) p->caps.urf_dpi_n = 0;
    }
    free(d);
    return p->have_caps ? 0 : -1;
}

// printers.conf: one "name\turi\tpin" line each, then "default\tname"
void printers_load(void) {
    char path[400];
    conf_path(path, sizeof path, "printers.conf");
    size_t n = 0;
    char *d = kp_read_file(path, &n), *save = NULL;
    g_npr = 0;
    g_default[0] = 0;
    for (char *l = d ? strtok_r(d, "\n", &save) : NULL; l; l = strtok_r(NULL, "\n", &save)) {
        char *a = strchr(l, '\t');
        if (!a) continue;
        *a++ = 0;
        char *b = strchr(a, '\t');
        if (b) *b++ = 0;
        if (!strcmp(l, "default")) { snprintf(g_default, sizeof g_default, "%s", a); continue; }
        if (g_npr >= MAX_PRINTERS || !valid_name(l) || printer_find(l)) continue;
        printer_t *p = &g_pr[g_npr++];
        memset(p, 0, sizeof *p);
        snprintf(p->name, sizeof p->name, "%s", l);
        snprintf(p->uri, sizeof p->uri, "%s", a);
        if (b && strlen(b) == 64) snprintf(p->pin, sizeof p->pin, "%s", b);
        caps_load(p);
    }
    free(d);
}
void printers_save(void) {
    buf_t b = { 0 };
    char l[900];
    for (int i = 0; i < g_npr; i++) {
        int n = snprintf(l, sizeof l, "%s\t%s\t%s\n", g_pr[i].name, g_pr[i].uri, g_pr[i].pin);
        buf_put(&b, l, n);
    }
    if (g_default[0]) {
        int n = snprintf(l, sizeof l, "default\t%s\n", g_default);
        buf_put(&b, l, n);
    }
    char path[400];
    conf_path(path, sizeof path, "printers.conf");
    kp_write_atomic(path, b.p ? (char *)b.p : "", b.n);
    buf_free(&b);
}

void opts_default(opts_t *o) {
    memset(o, 0, sizeof *o);
    o->copies = 1; o->duplex = -1; o->color = -1; o->quality = 4;
}
