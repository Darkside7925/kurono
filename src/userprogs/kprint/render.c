// turn a document into something the printer takes: pwg raster, urf, pdf or jpeg
#include "kp.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 16384
#include "stb_image.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#define TESTMARK "%%kurono-testpage"

const char *default_media(void) {
    static char m[48];
    if (m[0]) return m;
    // letter where letter is the norm, a4 elsewhere
    const char *cc = getenv("KP_COUNTRY");
    size_t n = 0;
    char *f = cc ? NULL : kp_read_file("/etc/kurono/ui.conf", &n);
    char reg[64] = "";
    if (f) {
        const char *k = strstr(f, "locale.region=");

        if (k) sscanf(strchr(k, '=') + 1, "%63[^\r\n]", reg);
        free(f);
    }
    if (cc) snprintf(reg, sizeof reg, "%s", cc);
    static const char *const letter[] = { "US", "CA", "MX", "PH", "CL", "CO", "VE", "PR", "en_US", "en-US", "United States", "Canada" };
    int us = 0;
    for (unsigned i = 0; i < sizeof letter / sizeof *letter; i++)
        if (!strcasecmp(reg, letter[i]) || !strncasecmp(reg, "en_US", 5)) us = 1;
    snprintf(m, sizeof m, "%s", us ? "na_letter_8.5x11in" : "iso_a4_210x297mm");
    return m;
}

// pwg self-describing names end in WxHmm or WxHin
int media_size(const char *kw, int *w, int *h) {
    const char *u = strrchr(kw, '_');
    double a = 0, b = 0;
    char unit[3] = "";
    if (u && sscanf(u + 1, "%lfx%lf%2s", &a, &b, unit) == 3 && a > 0 && b > 0) {
        double f = !strcmp(unit, "in") ? 2540 : !strcmp(unit, "mm") ? 100 : 0;
        if (f && a * f < 200000 && b * f < 200000) { *w = (int)(a * f + 0.5); *h = (int)(b * f + 0.5); return 0; }
    }
    if (!strcasecmp(kw, "a4")) { *w = 21000; *h = 29700; return 0; }
    if (!strcasecmp(kw, "letter")) { *w = 21590; *h = 27940; return 0; }
    return -1;
}

int page_in_ranges(const char *r, int p) {
    if (!r || !r[0]) return 1;
    while (*r) {
        char *e;
        long a = strtol(r, &e, 10), b = a;
        if (e == r) break;
        if (*e == '-') { r = e + 1; b = strtol(r, &e, 10); if (e == r) b = 1 << 30; }
        if (p >= a && p <= b) return 1;
        r = *e == ',' ? e + 1 : e;
        if (r == e && *e) break;
    }
    return 0;
}

int sniff_format(const char *path, const char *declared) {
    unsigned char h[16] = { 0 };
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, h, sizeof h);
    close(fd);
    if (n >= 5 && !memcmp(h, "%PDF-", 5)) return FMT_PDF;
    if (n >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) return FMT_JPEG;
    if (n >= 8 && !memcmp(h, "\x89PNG\r\n\x1a\n", 8)) return FMT_PNG;
    if (n >= 4 && (!memcmp(h, "RaS2", 4) || !memcmp(h, "RaS3", 4) || !memcmp(h, "2SaR", 4))) return FMT_PWG;
    if (n >= 8 && !memcmp(h, "UNIRAST", 7)) return FMT_URF;
    if (declared && !strncmp(declared, "text/", 5)) return FMT_TEXT;
    if (n >= (int)strlen(TESTMARK) && !memcmp(h, TESTMARK, 16 < strlen(TESTMARK) ? 16 : strlen(TESTMARK))) return FMT_TEXT;
    for (int i = 0; i < n; i++)
        if (h[i] < 9 || (h[i] > 13 && h[i] < 32 && h[i] != 27)) return 0;
    return n >= 0 ? FMT_TEXT : 0;
}

typedef struct { int w, h, c; uint8_t *px; } page_t;

typedef struct {
    int fmt, fd;
    const printer_t *p;
    const opts_t *o;
    int dpi, gray, duplex;       // duplex 0/1/2
    int pw, ph;                  // page pixels
    int mw, mh;                  // media hundredths of mm
    char media[48];
    int count;                   // pages written
    buf_t out;                   // pending bytes
    off_t urf_count_at;
    long long pdf_off[1100]; int pdf_objs; long long written; int pdf_pages[512]; int npdf;
    char *err; size_t errn;
} sink_t;

static int sink_flush(sink_t *s) {
    size_t off = 0;
    while (off < s->out.n) {
        ssize_t w = write(s->fd, s->out.p + off, s->out.n - off);
        if (w <= 0) { snprintf(s->err, s->errn, "no room to prepare the job (%s)", strerror(errno)); return -1; }
        off += w;
    }
    s->written += s->out.n;
    s->out.n = 0;
    return 0;
}
static void pb(sink_t *s, int v) { uint8_t c = v; buf_put(&s->out, &c, 1); }
static void p32(sink_t *s, uint32_t v) { uint8_t b[4] = { v >> 24, v >> 16, v >> 8, v }; buf_put(&s->out, b, 4); }

// the run length scheme pwg and urf share
static int put_lines(sink_t *s, const uint8_t *px, int w, int h, int c) {
    int bpl = w * c;
    for (int y = 0; y < h;) {
        const uint8_t *l = px + (size_t)y * bpl;
        int rep = 1;
        while (y + rep < h && rep < 256 && !memcmp(l, l + (size_t)rep * bpl, bpl)) rep++;
        pb(s, rep - 1);
        for (int x = 0; x < w;) {
            int run = 1;
            while (x + run < w && run < 128 && !memcmp(l + x * c, l + (x + run) * c, c)) run++;
            if (run > 1 || x == w - 1) {
                pb(s, run - 1);
                buf_put(&s->out, l + x * c, c);
                x += run;
            } else {
                int lit = 1;
                while (x + lit < w && lit < 128 &&
                       !(x + lit + 1 < w && !memcmp(l + (x + lit) * c, l + (x + lit + 1) * c, c))) lit++;
                if (lit == 1) { pb(s, 0); buf_put(&s->out, l + x * c, c); }
                else { pb(s, 257 - lit); buf_put(&s->out, l + x * c, (size_t)lit * c); }
                x += lit;
            }
        }
        y += rep;
        if (s->out.n > 65536 && sink_flush(s)) return -1;
    }
    return sink_flush(s);
}

static void transform_back(page_t *pg, const char *back, int tumble) {
    // how the printer wants the reverse side of a two sided sheet
    int fx = 0, fy = 0;
    if (!strcmp(back, "rotated")) { if (!tumble) fx = fy = 1; }
    else if (!strcmp(back, "flipped")) { if (!tumble) fy = 1; else fx = 1; }
    else if (!strcmp(back, "manual-tumble")) { if (tumble) fx = fy = 1; }
    int bpl = pg->w * pg->c;
    if (fy) {
        uint8_t *t = malloc(bpl);
        for (int y = 0; t && y < pg->h / 2; y++) {
            uint8_t *a = pg->px + (size_t)y * bpl, *b = pg->px + (size_t)(pg->h - 1 - y) * bpl;
            memcpy(t, a, bpl); memcpy(a, b, bpl); memcpy(b, t, bpl);
        }
        free(t);
    }
    if (fx) for (int y = 0; y < pg->h; y++) {
        uint8_t *l = pg->px + (size_t)y * bpl;
        for (int a = 0, b = pg->w - 1; a < b; a++, b--)
            for (int k = 0; k < pg->c; k++) { uint8_t v = l[a * pg->c + k]; l[a * pg->c + k] = l[b * pg->c + k]; l[b * pg->c + k] = v; }
    }
}

static int raster_page(sink_t *s, page_t *pg) {
    int duplex = s->duplex, tumble = duplex == 2;
    if (duplex && (s->count & 1) && s->p)
        transform_back(pg, s->p->caps.sheet_back, tumble);
    if (s->fmt == FMT_PWG) {
        if (!s->count) buf_put(&s->out, "RaS2", 4);
        uint8_t h[1796] = { 0 };
#define H32(off, v) do { uint32_t x = (uint32_t)(v); h[off] = x >> 24; h[off + 1] = x >> 16; h[off + 2] = x >> 8; h[off + 3] = x; } while (0)
        strcpy((char *)h, "PwgRaster");
        H32(272, duplex != 0);
        H32(276, s->dpi); H32(280, s->dpi);
        int ptw = (int)(s->mw * 72.0 / 2540 + 0.5), pth = (int)(s->mh * 72.0 / 2540 + 0.5);
        H32(352, ptw); H32(356, pth);
        H32(368, tumble);
        H32(372, pg->w); H32(376, pg->h);
        H32(384, 8); H32(388, 8 * pg->c); H32(392, pg->w * pg->c);
        H32(400, pg->c == 1 ? 18 : 19);       // sgray / srgb
        H32(420, pg->c);
        H32(456, 1); H32(460, 1);             // cross feed and feed transform
        H32(472, pg->w); H32(476, pg->h);
        H32(480, 0xFFFFFF);
        H32(484, s->o->quality);
        snprintf((char *)h + 1732, 64, "%.63s", s->media);
        buf_put(&s->out, h, sizeof h);
#undef H32
    } else {                                   // urf
        if (!s->count) { buf_put(&s->out, "UNIRAST\0", 8); s->urf_count_at = s->written + s->out.n; p32(s, 0); }
        pb(s, 8 * pg->c); pb(s, pg->c == 1 ? 0 : 1);
        pb(s, !duplex ? 1 : tumble ? 2 : 3); pb(s, s->o->quality);
        p32(s, 0); p32(s, 0);
        p32(s, pg->w); p32(s, pg->h); p32(s, s->dpi);
        p32(s, 0); p32(s, 0);
    }
    if (put_lines(s, pg->px, pg->w, pg->h, pg->c)) return -1;
    s->count++;
    return 0;
}

// a small pdf writer for pictures and text
static void pdf_printf(sink_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void pdf_printf(sink_t *s, const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    buf_put(&s->out, b, n < (int)sizeof b ? n : (int)sizeof b - 1);
}
static void pdf_obj(sink_t *s, int num) {
    s->pdf_off[num] = s->written + s->out.n;
    pdf_printf(s, "%d 0 obj\n", num);
}
static void pdf_begin(sink_t *s) {
    pdf_printf(s, "%%PDF-1.4\n%%\xe2\xe3\xcf\xd3\n");
    s->pdf_objs = 3;                          // 1 catalog 2 pages 3 font
}
static int pdf_add_page(sink_t *s, const char *content, size_t clen, int image_obj) {
    if (s->npdf >= 500 || s->pdf_objs > 1090) { snprintf(s->err, s->errn, "too many pages for one pdf (500)"); return -1; }
    int pg = ++s->pdf_objs, ct = ++s->pdf_objs;
    double w = s->mw * 72.0 / 2540, h = s->mh * 72.0 / 2540;
    pdf_obj(s, pg);
    pdf_printf(s, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.2f %.2f] /Contents %d 0 R /Resources << /Font << /F1 3 0 R >>",
               w, h, ct);
    if (image_obj) pdf_printf(s, " /XObject << /I %d 0 R >>", image_obj);
    pdf_printf(s, " >> >>\nendobj\n");
    pdf_obj(s, ct);
    pdf_printf(s, "<< /Length %zu >>\nstream\n", clen);
    buf_put(&s->out, content, clen);
    pdf_printf(s, "\nendstream\nendobj\n");
    s->pdf_pages[s->npdf++] = pg;
    s->count++;
    return sink_flush(s);
}
static int pdf_end(sink_t *s) {
    pdf_obj(s, 1);
    pdf_printf(s, "<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    pdf_obj(s, 2);
    pdf_printf(s, "<< /Type /Pages /Count %d /Kids [", s->npdf);
    for (int i = 0; i < s->npdf; i++) pdf_printf(s, "%d 0 R ", s->pdf_pages[i]);
    pdf_printf(s, "] >>\nendobj\n");
    pdf_obj(s, 3);
    pdf_printf(s, "<< /Type /Font /Subtype /Type1 /BaseFont /Courier /Encoding /WinAnsiEncoding >>\nendobj\n");
    long long xref = s->written + s->out.n;
    pdf_printf(s, "xref\n0 %d\n0000000000 65535 f \n", s->pdf_objs + 1);
    for (int i = 1; i <= s->pdf_objs; i++) pdf_printf(s, "%010lld 00000 n \n", s->pdf_off[i]);
    pdf_printf(s, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%lld\n%%%%EOF\n", s->pdf_objs + 1, xref);
    return sink_flush(s);
}
static int pdf_image_page(sink_t *s, const uint8_t *data, size_t len, int iw, int ih, int comps, const char *filter) {
    int im = ++s->pdf_objs;
    pdf_obj(s, im);
    pdf_printf(s, "<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /%s /BitsPerComponent 8 /Filter /%s /Length %zu >>\nstream\n",
               iw, ih, comps == 1 ? "DeviceGray" : "DeviceRGB", filter, len);
    buf_put(&s->out, data, len);
    pdf_printf(s, "\nendstream\nendobj\n");
    double w = s->mw * 72.0 / 2540, h = s->mh * 72.0 / 2540, m = 18;
    int rot = (iw > ih) != (w > h);
    double aw = w - 2 * m, ah = h - 2 * m;
    double sw = rot ? ih : iw, sh = rot ? iw : ih;
    double k = aw / sw < ah / sh ? aw / sw : ah / sh;
    double dw = sw * k, dh = sh * k, x = (w - dw) / 2, y = (h - dh) / 2;
    char c[256];
    int cl = rot ? snprintf(c, sizeof c, "q 0 %.2f %.2f 0 %.2f %.2f cm /I Do Q\n", dh, -dw, x + dw, y)
                 : snprintf(c, sizeof c, "q %.2f 0 0 %.2f %.2f %.2f cm /I Do Q\n", dw, dh, x, y);
    return pdf_add_page(s, c, cl, im);
}
static void runlength(buf_t *o, const uint8_t *d, size_t n) {
    for (size_t i = 0; i < n;) {
        size_t r = 1;
        while (i + r < n && r < 128 && d[i + r] == d[i]) r++;
        if (r > 1) { uint8_t t[2] = { (uint8_t)(257 - r), d[i] }; buf_put(o, t, 2); i += r; continue; }
        size_t l = 1;
        while (i + l < n && l < 128 && !(i + l + 1 < n && d[i + l] == d[i + l + 1])) l++;
        uint8_t h = (uint8_t)(l - 1);
        buf_put(o, &h, 1); buf_put(o, d + i, l); i += l;
    }
    uint8_t eod = 128;
    buf_put(o, &eod, 1);
}

static int page_alloc(sink_t *s, page_t *pg) {
    pg->w = s->pw; pg->h = s->ph; pg->c = s->gray ? 1 : 3;
    pg->px = malloc((size_t)pg->w * pg->h * pg->c);
    if (!pg->px) { snprintf(s->err, s->errn, "not enough memory to draw a page"); return -1; }
    memset(pg->px, 255, (size_t)pg->w * pg->h * pg->c);
    return 0;
}
static inline void px_set(page_t *pg, int x, int y, int r, int g, int b) {
    if (x < 0 || y < 0 || x >= pg->w || y >= pg->h) return;
    uint8_t *d = pg->px + ((size_t)y * pg->w + x) * pg->c;
    if (pg->c == 1) d[0] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
    else { d[0] = r; d[1] = g; d[2] = b; }
}
// draw src (channels sc) scaled into a box with bilinear sampling
static void blit_fit(page_t *pg, const uint8_t *src, int sw, int sh, int sc, int bx, int by, int bw, int bh, int upscale) {
    int rot = (sw > sh) != (bw > bh) && upscale;
    int ew = rot ? sh : sw, eh = rot ? sw : sh;
    double k = (double)bw / ew < (double)bh / eh ? (double)bw / ew : (double)bh / eh;
    if (!upscale && k > 1) k = 1;
    int dw = (int)(ew * k), dh = (int)(eh * k), ox = bx + (bw - dw) / 2, oy = by + (bh - dh) / 2;
    for (int y = 0; y < dh; y++)
        for (int x = 0; x < dw; x++) {
            double u = (x + 0.5) / k - 0.5, v = (y + 0.5) / k - 0.5;
            double fx = rot ? v : u, fy = rot ? sh - 1 - u : v;
            if (fx < 0) fx = 0;
            if (fy < 0) fy = 0;
            int x0 = (int)fx, y0 = (int)fy;
            if (x0 > sw - 1) x0 = sw - 1;
            if (y0 > sh - 1) y0 = sh - 1;
            int x1 = x0 + 1 < sw ? x0 + 1 : x0, y1 = y0 + 1 < sh ? y0 + 1 : y0;
            double ax = fx - x0, ay = fy - y0;
            int out[3];
            for (int c = 0; c < 3; c++) {
                int cc = sc >= 3 ? c : 0;
                double t = src[((size_t)y0 * sw + x0) * sc + cc] * (1 - ax) + src[((size_t)y0 * sw + x1) * sc + cc] * ax;
                double b = src[((size_t)y1 * sw + x0) * sc + cc] * (1 - ax) + src[((size_t)y1 * sw + x1) * sc + cc] * ax;
                out[c] = (int)(t * (1 - ay) + b * ay + 0.5);
            }
            px_set(pg, ox + x, oy + y, out[0], out[1], out[2]);
        }
}

// run a helper and capture stdout
static int run_capture(char *const argv[], buf_t *out, size_t max) {
    int fd[2];
    if (pipe(fd)) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return -1; }
    if (!pid) {
        dup2(fd[1], 1);
        close(fd[0]); close(fd[1]);
        const char *lp = getenv("KP_LIBPATH");
        if (lp) setenv("LD_LIBRARY_PATH", lp, 1);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fd[1]);
    static char t[65536];
    ssize_t n;
    int over = 0;
    while ((n = read(fd[0], t, sizeof t)) > 0 || (n < 0 && errno == EINTR)) {
        if (n <= 0) continue;
        if (out->n + n > max) { over = 1; break; }
        buf_put(out, t, n);
    }
    close(fd[0]);
    if (over) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (over) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int pnm_parse(buf_t *b, page_t *pg) {
    if (b->n < 10 || b->p[0] != 'P' || (b->p[1] != '5' && b->p[1] != '6')) return -1;
    size_t i = 2;
    long v[3];
    for (int k = 0; k < 3; k++) {
        while (i < b->n && (isspace(b->p[i]) || b->p[i] == '#')) {
            if (b->p[i] == '#') while (i < b->n && b->p[i] != '\n') i++;
            else i++;
        }
        v[k] = 0;
        while (i < b->n && isdigit(b->p[i])) v[k] = v[k] * 10 + b->p[i++] - '0';
    }
    i++;
    pg->w = (int)v[0]; pg->h = (int)v[1]; pg->c = b->p[1] == '5' ? 1 : 3;
    if (v[0] <= 0 || v[1] <= 0 || v[0] > 20000 || v[1] > 20000 || b->n - i < (size_t)v[0] * v[1] * pg->c) return -1;
    pg->px = b->p + i;
    return 0;
}

typedef void (*cb_t)(int, void *);

static int do_pdf(sink_t *s, const char *in, const opts_t *o, cb_t cb, void *arg) {
    // on kurono the pdf tools are unpacked the first time they are needed
    if (getenv("KP_LIBPATH") && access("/system/lib/print/.ready", F_OK)) {
        kp_event(-1, "runtime", "");
        for (int i = 0; i < 300; i++) {
            if (!access("/system/lib/print/.ready", F_OK)) break;
            if (!access("/system/lib/print/.missing", F_OK)) break;
            usleep(200000);
        }
    }
    buf_t info = { 0 };
    char *av[] = { "pdfinfo", "-f", "1", "-l", "2000", (char *)in, NULL };
    int rc = run_capture(av, &info, 1 << 20);
    if (rc == 127 || rc < 0) {
        snprintf(s->err, s->errn, "this printer cannot print pdf itself and the print runtime (PRINTRT.TAR) is not on the Kurono partition");
        buf_free(&info); return -1;
    }
    const char *pg = info.p ? strstr((char *)info.p, "Pages:") : NULL;
    int n = pg ? atoi(pg + 6) : 0;
    if (rc || n <= 0) { snprintf(s->err, s->errn, "the pdf cannot be read (damaged or password protected)"); buf_free(&info); return -1; }
    if (n > 2000) n = 2000;
    for (int p = 1; p <= n; p++) {
        if (!page_in_ranges(o->ranges, p)) continue;
        char tag[32];
        snprintf(tag, sizeof tag, "Page %4d size:", p);
        double wpt = 612, hpt = 792;
        const char *q = strstr((char *)info.p, tag);
        if (q) sscanf(q + strlen(tag), " %lf x %lf", &wpt, &hpt);
        if (wpt <= 0 || hpt <= 0) wpt = 612, hpt = 792;
        // fit the pdf page on the paper, turning it when that fits better
        double mw = s->mw * 72.0 / 2540, mh = s->mh * 72.0 / 2540;
        int rot = (wpt > hpt) != (mw > mh);
        double sw = rot ? hpt : wpt, sh = rot ? wpt : hpt;
        double k = mw / sw < mh / sh ? mw / sw : mh / sh;
        if (k > 1.0) k = 1.0;
        char res[24], num[12];
        snprintf(res, sizeof res, "%.3f", s->dpi * k);
        snprintf(num, sizeof num, "%d", p);
        char *rv[16] = { "pdftoppm", "-r", res, "-f", num, "-l", num };
        int a = 7;
        if (s->gray) rv[a++] = "-gray";
        // write into a file, not a pipe: a pipe can lose the end of a page of megabytes.
        char pre[64], made[80];
        snprintf(pre, sizeof pre, "/tmp/kprint-page.%d", (int)getpid());
        snprintf(made, sizeof made, "%s.%s", pre, s->gray ? "pgm" : "ppm");
        rv[a++] = "-singlefile";
        rv[a++] = (char *)in;
        rv[a++] = pre;
        rv[a] = NULL;
        buf_t img = { 0 }, none = { 0 };
        rc = run_capture(rv, &none, 1u << 20);
        buf_free(&none);
        size_t got = 0;
        char *data = rc ? NULL : kp_read_file(made, &got);
        if (data) buf_put(&img, data, got);
        free(data);
        unlink(made);
        page_t src;
        if (rc || pnm_parse(&img, &src)) {
            snprintf(s->err, s->errn, "drawing page %d of the pdf failed (%d, %zu bytes)", p, rc, img.n);
            buf_free(&img); buf_free(&info); return -1;
        }
        page_t out;
        if (page_alloc(s, &out)) { buf_free(&img); buf_free(&info); return -1; }
        int iw = rot ? src.h : src.w, ih = rot ? src.w : src.h;
        int ox = (out.w - iw) / 2, oy = (out.h - ih) / 2;
        for (int y = 0; y < ih; y++)
            for (int x = 0; x < iw; x++) {
                int sx = rot ? y : x, sy = rot ? src.h - 1 - x : y;
                if (sx >= src.w || sy < 0 || sy >= src.h) continue;
                const uint8_t *d = src.px + ((size_t)sy * src.w + sx) * src.c;
                px_set(&out, ox + x, oy + y, d[0], d[src.c > 1 ? 1 : 0], d[src.c > 1 ? 2 : 0]);
            }
        buf_free(&img);
        int bad = raster_page(s, &out);
        free(out.px);
        if (bad) { buf_free(&info); return -1; }
        if (cb) cb(s->count, arg);
    }
    buf_free(&info);
    return 0;
}

static int do_image(sink_t *s, const char *in, int in_fmt, cb_t cb, void *arg) {
    size_t len = 0;
    uint8_t *d = (uint8_t *)kp_read_file(in, &len);
    if (!d) { snprintf(s->err, s->errn, "cannot read the picture"); return -1; }
    int w, h, c;
    if (!stbi_info_from_memory(d, (int)len, &w, &h, &c) || (long long)w * h > 64000000) {
        snprintf(s->err, s->errn, "the picture cannot be read or is larger than 64 megapixels");
        free(d); return -1;
    }
    int rc = -1;
    if (s->fmt == FMT_PDF && in_fmt == FMT_JPEG && (c == 1 || c == 3)) {
        rc = pdf_image_page(s, d, len, w, h, c, "DCTDecode");
    } else {
        int want = c >= 3 ? 3 : 1;
        uint8_t *img = stbi_load_from_memory(d, (int)len, &w, &h, &c, c == 2 || c == 4 ? c : want);
        if (!img) { snprintf(s->err, s->errn, "the picture cannot be decoded"); free(d); return -1; }
        if (c == 2 || c == 4) {                  // transparency prints as white paper
            for (size_t i = 0; i < (size_t)w * h; i++) {
                int a = img[i * c + c - 1];
                for (int k = 0; k < c - 1; k++) img[i * want + k] = (uint8_t)((img[i * c + k] * a + 255 * (255 - a)) / 255);
            }
        }
        c = want;
        if (s->fmt == FMT_PDF) {
            buf_t rl = { 0 };
            runlength(&rl, img, (size_t)w * h * c);
            rc = pdf_image_page(s, rl.p, rl.n, w, h, c, "RunLengthDecode");
            buf_free(&rl);
        } else {
            page_t pg;
            if (!page_alloc(s, &pg)) {
                int m = s->dpi / 4;
                blit_fit(&pg, img, w, h, c, m, m, pg.w - 2 * m, pg.h - 2 * m, 1);
                rc = raster_page(s, &pg);
                free(pg.px);
            }
        }
        stbi_image_free(img);
    }
    free(d);
    if (!rc && cb) cb(s->count, arg);
    return rc;
}

static int utf8_next(const uint8_t **p, const uint8_t *e) {
    const uint8_t *s = *p;
    int c = *s++, n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (c >= 0x80 && !n) { *p = s; return 0xFFFD; }
    if (n) c &= 0x3F >> n;
    while (n-- && s < e && (*s & 0xC0) == 0x80) c = c << 6 | (*s++ & 0x3F);
    *p = s;
    return c;
}

static const uint32_t k_bars[8] = { 0x000000, 0x00AEEF, 0xEC008C, 0xFFF200, 0xED1C24, 0x00A651, 0x2E3192, 0x808080 };

static int do_text(sink_t *s, const char *in, const opts_t *o, cb_t cb, void *arg) {
    size_t len = 0;
    char *txt = kp_read_file(in, &len);
    if (!txt) { snprintf(s->err, s->errn, "cannot read the file"); return -1; }
    const uint8_t *p = (const uint8_t *)txt, *e = p + len;
    int test = len >= strlen(TESTMARK) && !memcmp(p, TESTMARK, strlen(TESTMARK));
    if (test) { while (p < e && *p != '\n') p++; if (p < e) p++; }
    double wpt = s->mw * 72.0 / 2540, hpt = s->mh * 72.0 / 2540, margin = 42;
    double size = 10, lead = 12, cw = size * 0.6;
    int cols = (int)((wpt - 2 * margin) / cw), rows = (int)((hpt - 2 * margin) / lead);
    if (cols < 10 || rows < 5) { snprintf(s->err, s->errn, "the paper is too small for text"); free(txt); return -1; }
    int *line = malloc(sizeof(int) * cols);

    stbtt_fontinfo font;
    uint8_t *ttf = NULL;
    float scale = 0;
    int asc = 0;
    if (s->fmt != FMT_PDF) {
        size_t fl = 0;
        const char *fp = getenv("KP_FONT");
        ttf = (uint8_t *)kp_read_file(fp ? fp : "/system/share/kprint/mono.ttf", &fl);
        if (!ttf || fl < 1000 || !stbtt_InitFont(&font, ttf, 0)) {
            snprintf(s->err, s->errn, "the text font is missing");
            free(ttf); free(line); free(txt); return -1;
        }
        int adv, lsb, a, d, g;
        stbtt_GetCodepointHMetrics(&font, 'M', &adv, &lsb);
        scale = (float)(cw * s->dpi / 72.0 / adv);
        stbtt_GetFontVMetrics(&font, &a, &d, &g);
        asc = (int)(a * scale);
    }

    int page = 0, rc = 0, first = 1;
    while (first || p < e) {
        first = 0;
        page++;
        int want = page_in_ranges(o->ranges, page);
        page_t pg = { 0 };
        buf_t c = { 0 };
        if (want && s->fmt != FMT_PDF && page_alloc(s, &pg)) { rc = -1; break; }
        for (int row = 0; row < rows && p < e; row++) {
            int n = 0;
            while (p < e && n < cols) {
                int ch = utf8_next(&p, e);
                if (ch == '\n') goto eol;
                if (ch == '\f') { row = rows; goto eol; }
                if (ch == '\r') continue;
                if (ch == '\t') { do line[n++] = ' '; while (n < cols && n % 8); continue; }
                line[n++] = ch < 32 ? ' ' : ch;
            }
            if (p < e && *p == '\n') p++;
        eol:
            if (!want || !n) continue;
            if (s->fmt == FMT_PDF) {
                char t[64];
                int k = snprintf(t, sizeof t, "BT /F1 %.0f Tf %.2f %.2f Td (", size, margin, hpt - margin - lead * row - size);
                buf_put(&c, t, k);
                for (int i = 0; i < n; i++) {
                    uint8_t b = line[i] < 256 && !(line[i] >= 127 && line[i] < 160) ? (uint8_t)line[i] : '?';
                    if (b == '(' || b == ')' || b == '\\') buf_put(&c, "\\", 1);
                    buf_put(&c, &b, 1);
                }
                buf_put(&c, ") Tj ET\n", 8);
            } else {
                int base = (int)((margin + lead * row) * s->dpi / 72.0) + asc;
                for (int i = 0; i < n; i++) {
                    if (line[i] == ' ') continue;
                    int gw, gh, gx, gy;
                    unsigned char *g = stbtt_GetCodepointBitmap(&font, scale, scale, line[i], &gw, &gh, &gx, &gy);
                    int x0 = (int)((margin + cw * i) * s->dpi / 72.0) + gx;
                    for (int y = 0; g && y < gh; y++)
                        for (int x = 0; x < gw; x++) {
                            int v = 255 - g[y * gw + x];
                            if (v < 255) px_set(&pg, x0 + x, base + gy + y, v, v, v);
                        }
                    stbtt_FreeBitmap(g, NULL);
                }
            }
        }
        if (test && page == 1 && want) {
            double bw = (wpt - 2 * margin) / 8, by = hpt - 180;
            for (int i = 0; i < 8; i++) {
                int r = k_bars[i] >> 16, g = (k_bars[i] >> 8) & 255, b = k_bars[i] & 255;
                if (s->fmt == FMT_PDF) {
                    char t[128];
                    int k = snprintf(t, sizeof t, "%.3f %.3f %.3f rg %.2f %.2f %.2f 60 re f\n",
                                     r / 255.0, g / 255.0, b / 255.0, margin + bw * i, hpt - by - 60, bw - 4);
                    buf_put(&c, t, k);
                } else {
                    for (int y = (int)(by * s->dpi / 72); y < (int)((by + 60) * s->dpi / 72); y++)
                        for (int x = (int)((margin + bw * i) * s->dpi / 72); x < (int)((margin + bw * (i + 1) - 4) * s->dpi / 72); x++)
                            px_set(&pg, x, y, r, g, b);
                }
            }
        }
        if (want) {
            if (s->fmt == FMT_PDF) rc = pdf_add_page(s, c.p ? (char *)c.p : "", c.n, 0);
            else rc = raster_page(s, &pg);
            if (!rc && cb) cb(s->count, arg);
        }
        free(pg.px);
        buf_free(&c);
        if (rc || page > 5000) break;
    }
    free(line); free(txt); free(ttf);
    return rc;
}

// pwg raster from a linux app, re-encoded for a printer that wants urf or another layout
static int do_pwg(sink_t *s, const char *in, cb_t cb, void *arg) {
    FILE *f = fopen(in, "rb");
    char sync[4];
    if (!f || fread(sync, 1, 4, f) != 4 || memcmp(sync, "RaS2", 4)) {
        snprintf(s->err, s->errn, "unsupported raster variant"); if (f) fclose(f); return -1;
    }
    uint8_t h[1796];
    int rc = 0;
    while (!rc && fread(h, 1, sizeof h, f) == sizeof h) {
#define R32(o) ((uint32_t)h[o] << 24 | h[o + 1] << 16 | h[o + 2] << 8 | h[o + 3])
        int w = R32(372), ht = R32(376), bpp = R32(388), dpi = R32(276);
        if (w <= 0 || ht <= 0 || w > 20000 || ht > 30000 || (bpp != 8 && bpp != 24) || dpi < 50) {
            snprintf(s->err, s->errn, "unsupported raster page"); rc = -1; break;
        }
        page_t pg = { w, ht, bpp / 8, NULL };
        size_t bpl = (size_t)w * pg.c;
        pg.px = malloc(bpl * ht);
        if (!pg.px) { snprintf(s->err, s->errn, "not enough memory for a page"); rc = -1; break; }
        for (int y = 0; y < ht && !rc;) {
            int rep = fgetc(f);
            if (rep < 0) { rc = -1; break; }
            uint8_t *l = pg.px + bpl * y;
            for (int x = 0; x < w && !rc;) {
                int c = fgetc(f);
                if (c < 0) rc = -1;
                else if (c < 128) {
                    uint8_t v[3];
                    if (fread(v, 1, pg.c, f) != (size_t)pg.c) rc = -1;
                    for (int k = 0; !rc && k <= c && x < w; k++, x++) memcpy(l + x * pg.c, v, pg.c);
                } else if (c > 128) {
                    int lit = 257 - c;
                    if (x + lit > w || fread(l + x * pg.c, pg.c, lit, f) != (size_t)lit) rc = -1;
                    x += lit;
                } else { memset(l + x * pg.c, 255, (w - x) * pg.c); x = w; }
            }
            for (int k = 1; k <= rep && y + k < ht; k++) memcpy(l + bpl * k, l, bpl);
            y += rep + 1;
        }
        if (rc) snprintf(s->err, s->errn, "the raster data is cut short");
        else {
            s->dpi = dpi;
            s->mw = (int)((double)w * 2540 / dpi); s->mh = (int)((double)ht * 2540 / dpi);
            rc = raster_page(s, &pg);
            if (!rc && cb) cb(s->count, arg);
        }
        free(pg.px);
#undef R32
    }
    fclose(f);
    if (!rc && !s->count) { snprintf(s->err, s->errn, "empty raster"); rc = -1; }
    return rc;
}

int render_job(const char *in, int in_fmt, const char *out, int out_fmt, const printer_t *p, const opts_t *o,
               void (*cb)(int, void *), void *arg, char *err, size_t errn) {
    sink_t *s = calloc(1, sizeof *s);
    s->fmt = out_fmt; s->p = p; s->o = o; s->err = err; s->errn = errn;
    snprintf(s->media, sizeof s->media, "%s", o->media[0] ? o->media :
             p && p->caps.media_default[0] ? p->caps.media_default : default_media());
    if (media_size(s->media, &s->mw, &s->mh)) { snprintf(s->media, sizeof s->media, "%s", default_media()); media_size(s->media, &s->mw, &s->mh); }
    s->dpi = 300;
    if (p && (out_fmt == FMT_PWG || out_fmt == FMT_URF)) {
        const int *r = out_fmt == FMT_PWG ? p->caps.dpi_pwg : p->caps.urf_dpi;
        int n = out_fmt == FMT_PWG ? p->caps.dpi_pwg_n : p->caps.urf_dpi_n;
        int want = o->quality == 5 ? 600 : 300, best = 0;
        for (int i = 0; i < n; i++)
            if (!best || abs(r[i] - want) < abs(best - want)) best = r[i];
        if (best >= 100 && best <= 1200) s->dpi = best;
        int color = out_fmt == FMT_PWG ? p->caps.pwg_color : p->caps.urf_color;
        s->gray = !color || o->color == 0 || !p->caps.color;
        if (out_fmt == FMT_PWG && !p->caps.pwg_gray) s->gray = 0;
        s->duplex = o->duplex > 0 && p->caps.duplex ? o->duplex : 0;
    } else s->gray = o->color == 0;
    s->pw = (int)((long long)s->mw * s->dpi / 2540);
    s->ph = (int)((long long)s->mh * s->dpi / 2540);
    s->fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (s->fd < 0) { snprintf(err, errn, "cannot write %s: %s", out, strerror(errno)); free(s); return -1; }
    if (out_fmt == FMT_PDF) pdf_begin(s);
    int rc;
    if (in_fmt == FMT_PDF && out_fmt != FMT_PDF) rc = do_pdf(s, in, o, cb, arg);
    else if (in_fmt == FMT_JPEG || in_fmt == FMT_PNG) rc = do_image(s, in, in_fmt, cb, arg);
    else if (in_fmt == FMT_TEXT) rc = do_text(s, in, o, cb, arg);
    else if (in_fmt == FMT_PWG && out_fmt != FMT_PDF) rc = do_pwg(s, in, cb, arg);
    else { snprintf(err, errn, "this printer does not take this kind of file and it cannot be converted"); rc = -1; }
    if (!rc && !s->count) { snprintf(err, errn, "nothing to print: the page range has no pages"); rc = -1; }
    if (!rc && out_fmt == FMT_PDF) rc = pdf_end(s);
    if (!rc && out_fmt == FMT_URF) {
        uint8_t b[4] = { s->count >> 24, s->count >> 16, s->count >> 8, s->count };
        if (pwrite(s->fd, b, 4, s->urf_count_at) != 4) rc = -1, snprintf(err, errn, "cannot finish the raster");
    }
    int count = s->count;
    close(s->fd);
    buf_free(&s->out);
    free(s);
    if (rc) { unlink(out); return -1; }
    return count;
}

int render_testpage(const char *path, const printer_t *p) {
    char b[1024];
    time_t t = time(NULL);
    char when[64];
    strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&t));
    int n = snprintf(b, sizeof b,
        TESTMARK "\nKurono test page\n\nPrinter: %s\nModel:   %s\nAddress: %s\nPaper:   %s\nDate:    %s\n\n"
        "The quick brown fox jumps over the lazy dog. 0123456789\n\n"
        "If you can read this and see the colour bars below, printing works.\n",
        p->name, p->caps.make[0] ? p->caps.make : "unknown", p->uri,
        p->caps.media_default[0] ? p->caps.media_default : default_media(), when);
    return kp_write_atomic(path, b, n);
}
