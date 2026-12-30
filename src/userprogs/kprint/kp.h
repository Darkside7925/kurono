// kprintd: kurono's print service, shared declarations
#ifndef KP_H
#define KP_H
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <ctype.h>
#include <poll.h>
#include <signal.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>

// paths. KP_ROOT lets the host test run it anywhere
extern char g_conf_dir[256];    // printers.conf, default, printer caps
extern char g_spool_dir[256];   // jobs
extern char g_run_dir[256];     // status, events, cmd/, socket
extern char g_cups_sock[256];
extern int  g_cups_port;
void kp_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void kp_event(int icon, const char *title, const char *body);
long long kp_now_ms(void);
int  kp_write_atomic(const char *path, const char *data, size_t len);
char *kp_read_file(const char *path, size_t *len);   // malloc'd, nul terminated
void kp_random(void *p, size_t n);

// growing buffer
typedef struct { uint8_t *p; size_t n, cap; } buf_t;
void buf_put(buf_t *b, const void *d, size_t n);
void buf_free(buf_t *b);

// ipp
#define IPP_TAG_OP      0x01
#define IPP_TAG_JOB     0x02
#define IPP_TAG_END     0x03
#define IPP_TAG_PRINTER 0x04
#define IPP_TAG_UNSUPP  0x05
#define V_INT 0x21
#define V_BOOL 0x22
#define V_ENUM 0x23
#define V_OCTET 0x30
#define V_DATETIME 0x31
#define V_RESOLUTION 0x32
#define V_RANGE 0x33
#define V_BEGCOL 0x34
#define V_ENDCOL 0x37
#define V_TEXT 0x41
#define V_NAME 0x42
#define V_KEYWORD 0x44
#define V_URI 0x45
#define V_URISCHEME 0x46
#define V_CHARSET 0x47
#define V_LANG 0x48
#define V_MIME 0x49
#define V_MEMBER 0x4A
#define V_NOVALUE 0x13
#define V_UNKNOWN 0x12

typedef struct { uint16_t len; uint8_t *d; } ipp_val_t;
typedef struct {
    uint8_t group; uint8_t tag; int gidx;
    char *name; int nv; ipp_val_t *v;
} ipp_attr_t;
typedef struct {
    uint8_t major, minor; uint16_t code; uint32_t id;
    ipp_attr_t *a; int na, cap; int curgroup, gidx;
} ipp_t;

void ipp_init(ipp_t *m, uint16_t code, uint32_t id);
void ipp_free(ipp_t *m);
void ipp_group(ipp_t *m, int group);
ipp_attr_t *ipp_add(ipp_t *m, int tag, const char *name, const void *val, int len);
void ipp_addv(ipp_attr_t *a, const void *val, int len);
void ipp_str(ipp_t *m, int tag, const char *name, const char *s);
void ipp_strs(ipp_t *m, int tag, const char *name, const char *const *s, int n);
void ipp_int(ipp_t *m, int tag, const char *name, int v);
void ipp_ints(ipp_t *m, int tag, const char *name, const int *v, int n);
void ipp_bool(ipp_t *m, const char *name, int v);
void ipp_range(ipp_t *m, const char *name, int lo, int hi);
void ipp_res(ipp_t *m, const char *name, int dpi);
void ipp_encode(const ipp_t *m, buf_t *out);
// returns bytes consumed (up to and including the end tag), 0 = need more, -1 = bad
long ipp_decode(ipp_t *m, const uint8_t *d, size_t n);
ipp_attr_t *ipp_find(const ipp_t *m, const char *name);
ipp_attr_t *ipp_find_g(const ipp_t *m, int group, const char *name);
int  ipp_vint(const ipp_attr_t *a, int i);
void ipp_vstr(const ipp_attr_t *a, int i, char *out, size_t n);
int  ipp_has(const ipp_attr_t *a, const char *kw);
int  ipp_has_int(const ipp_attr_t *a, int v);

// net
typedef struct conn conn_t;
typedef struct { int tls; char host[256]; int port; char path[512]; } uri_t;
int  uri_parse(const char *s, uri_t *u);
conn_t *conn_open(const uri_t *u, const char *pin_hex, char *seen_hex, int timeout_ms, char *err, size_t errn);
int  conn_write(conn_t *c, const void *d, size_t n);
int  conn_read(conn_t *c, void *d, size_t n);
int  conn_flush(conn_t *c);
void conn_close(conn_t *c);
// one ipp request over http(s). doc_fd >= 0 is streamed after the message (chunked).
int  ipp_request(const uri_t *u, const char *pin_hex, char *seen_hex, ipp_t *req, int doc_fd,
                 void (*progress)(long long sent, void *arg), void *arg,
                 ipp_t *resp, int timeout_ms, char *err, size_t errn);

// mdns
typedef struct { char name[128]; char uri[600]; char make[160]; char pdl[256]; } found_t;
int  mdns_browse(found_t *out, int max, int ms);

// printer description (from get-printer-attributes)
#define FMT_PDF  1
#define FMT_JPEG 2
#define FMT_PWG  4
#define FMT_URF  8
#define FMT_PNG  16
#define FMT_TEXT 32
typedef struct {
    int formats;
    int color, duplex, copies_max, pageranges;
    int quality_mask;              // bit 3,4,5
    int dpi_pwg_n, dpi_pwg[8];
    int urf_dpi_n, urf_dpi[8], urf_color, urf_duplex;
    int pwg_color, pwg_gray;
    char sheet_back[24];
    char media[32][48]; int nmedia;
    char media_default[48];
    int margin;                    // hundredths of mm
    char make[160];
    int state;                     // 3 idle 4 processing 5 stopped, 0 unknown
    char reasons[256];
    int accepting;
} caps_t;

typedef struct {
    char name[128];
    char uri[600];
    char pin[65];                  // sha256 of the tls public key, "" = none yet
    int  have_caps;
    caps_t caps;
} printer_t;

#define MAX_PRINTERS 16
extern printer_t g_pr[MAX_PRINTERS];
extern int g_npr;
extern char g_default[128];

int  printer_query(printer_t *p, char *err, size_t errn);   // refreshes caps over the network
void caps_from_ipp(caps_t *c, const ipp_t *r);
int  caps_save(const printer_t *p);
int  caps_load(printer_t *p);
void printers_load(void);
void printers_save(void);
printer_t *printer_find(const char *name);
int  valid_name(const char *s);
void sanitize_name(const char *in, char *out, size_t n);

// print options
typedef struct {
    int copies;
    char media[48];                // pwg size keyword, "" = default
    int duplex;                    // 0 one-sided 1 long edge 2 short edge, -1 = printer default
    int color;                     // 1 colour, 0 mono, -1 default
    int quality;                   // 3 4 5
    char ranges[64];               // "1-3,5", "" = all
    int orientation;               // 0 auto 3 portrait 4 landscape
} opts_t;
void opts_default(opts_t *o);
const char *default_media(void);
int  media_size(const char *kw, int *w_hmm, int *h_hmm);  // hundredths of mm
int  page_in_ranges(const char *r, int p);

// render: turn a document into what a printer takes
int  sniff_format(const char *path, const char *declared);
// out_fmt FMT_PWG/FMT_URF/FMT_PDF/FMT_JPEG. returns pages written, -1 with err.
int  render_job(const char *in, int in_fmt, const char *out, int out_fmt,
                const printer_t *p, const opts_t *o, void (*page_cb)(int, void *), void *arg,
                char *err, size_t errn);
int  render_testpage(const char *path_txt, const printer_t *p);

#endif
