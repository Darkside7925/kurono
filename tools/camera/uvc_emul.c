// scripted USB Video Class device over the usbredir protocol. used only by the
// camera bridge test rig: it speaks UVC 1.10 (one YUYV 160x120 format) and
// streams isochronous video packets.
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <usbredirparser.h>

#define W 160
#define H 120
#define FRAME (W * H * 2)
#define MAXP 1024
// CAM_MJPEG=DIR: one MJPEG 1280x720 format instead, the frames are DIR/0.jpg to
// DIR/29.jpg sent at 30 a second. a real camera sends 720p this way too.
#define JW 1280
#define JH 720
#define JMAX (96 * 1024)
#define JN 30
static const char* g_mjpeg;
static uint8_t g_jpg[JN][JMAX];
static uint32_t g_jlen[JN];

static int g_fd = -1;
static struct usbredirparser* g_parser;
static int g_hello, g_config = 1, g_alt[4] = {0,0,0,0};
static int g_streaming, g_stream_ep;
static int g_probe_ccs = 1;
static uint8_t g_probe[34], g_commit[34];
static uint8_t g_cfg[256];
static int g_cfg_len;
static uint64_t g_pkts_sent;
static uint8_t g_frame[FRAME];
static uint8_t g_fid = 0;
static uint32_t g_off;   // offset within current frame (0 = start)

static struct timespec g_t0;
static double now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - g_t0.tv_sec) * 1000.0 + (t.tv_nsec - g_t0.tv_nsec) / 1e6;
}

static void load_mjpeg(void) {
    for (int i = 0; i < JN; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%d.jpg", g_mjpeg, i);
        FILE* f = fopen(path, "rb");
        if (!f) { perror(path); exit(1); }
        g_jlen[i] = (uint32_t)fread(g_jpg[i], 1, JMAX, f);
        if (g_jlen[i] >= JMAX) { fprintf(stderr, "%s is too big\n", path); exit(1); }
        fclose(f);
    }
}

static void build_descriptors(void) {
    uint8_t dev[] = { 0x12,0x01,0x00,0x02, 0x0e,0x00,0x00,0x40,
                      0x34,0x12,0x78,0x56,0x00,0x01, 0,0,0,1 };
    uint8_t vc[] = { 0x0d,0x24,0x01,0x10,0x01, 0x33,0x00, 0x00,0x6c,0xdc,0x02, 0x01,0x01,
                     0x11,0x24,0x02,0x01,0x01,0x02,0x00,0x00, 0,0,0,0,0,0, 0x02,0x00,0x00,
                     0x0c,0x24,0x05,0x02,0x01,0x00,0x00,0x02,0x00,0x00,0x00,0x00,
                     0x09,0x24,0x03,0x03,0x01,0x01,0x00,0x02,0x00 };
    uint8_t vs0[] = { 0x09,0x04,0x01,0x00,0x00,0x0e,0x02,0x00,0x00 };
    uint8_t vsh[] = { 0x0d,0x24,0x01,0x01, 76,0, 0x81,0x00,0x03,0x00,0x00,0x00,0x00 };
    uint8_t fmt[] = { 0x1b,0x24,0x04,0x01,0x01,
                      'Y','U','Y','2',0x00,0x00,0x10,0x00,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71,
                      0x10,0x01,0x00,0x00,0x00,0x00 };
    uint8_t frm[] = { 0x1e,0x24,0x05,0x01,0x00, 0xa0,0x00, 0x78,0x00,
                      0x00,0xa0,0x8c,0x00, 0x00,0xa0,0x8c,0x00,
                      0x00,0x96,0x00,0x00, 0x15,0x16,0x05,0x00,
                      0x01, 0x15,0x16,0x05,0x00 };
    uint8_t col[] = { 0x06,0x24,0x0d,0x01,0x01,0x01 };
    uint8_t vs1[] = { 0x09,0x04,0x01,0x01,0x01,0x0e,0x02,0x00,0x00 };
    uint8_t ep[]  = { 0x07,0x05,0x81,0x01,0x00,0x04,0x04 };
    uint8_t hdr[] = { 0x09,0x02,0,0,0x02,0x01,0x00,0x80,0x32 };
    uint8_t jfmt[] = { 0x0b,0x24,0x06,0x01,0x01, 0x01,0x01,0x00,0x00,0x00,0x00 };
    uint8_t jfrm[] = { 0x1e,0x24,0x07,0x01,0x00, JW & 0xff, JW >> 8, JH & 0xff, JH >> 8,
                       0x00,0x00,0xca,0x08, 0x00,0x00,0xca,0x08,
                       0x00,0x00,0x02,0x00, 0x15,0x16,0x05,0x00,
                       0x01, 0x15,0x16,0x05,0x00 };
    if (g_mjpeg) vsh[4] = (uint8_t)(13 + sizeof(jfmt) + sizeof(jfrm) + sizeof(col));
    int n = 0;
    memcpy(g_cfg + n, hdr, sizeof(hdr)); n += sizeof(hdr);
    memcpy(g_cfg + n, dev + 0, 0);
    (void)dev;
    uint8_t i0[] = { 0x09,0x04,0x00,0x00,0x00,0x0e,0x01,0x00,0x00 };
    memcpy(g_cfg + n, i0, sizeof(i0)); n += sizeof(i0);
    memcpy(g_cfg + n, vc, sizeof(vc)); n += sizeof(vc);
    memcpy(g_cfg + n, vs0, sizeof(vs0)); n += sizeof(vs0);
    memcpy(g_cfg + n, vsh, sizeof(vsh)); n += sizeof(vsh);
    if (g_mjpeg) {
        memcpy(g_cfg + n, jfmt, sizeof(jfmt)); n += sizeof(jfmt);
        memcpy(g_cfg + n, jfrm, sizeof(jfrm)); n += sizeof(jfrm);
    } else {
        memcpy(g_cfg + n, fmt, sizeof(fmt)); n += sizeof(fmt);
        memcpy(g_cfg + n, frm, sizeof(frm)); n += sizeof(frm);
    }
    memcpy(g_cfg + n, col, sizeof(col)); n += sizeof(col);
    memcpy(g_cfg + n, vs1, sizeof(vs1)); n += sizeof(vs1);
    memcpy(g_cfg + n, ep, sizeof(ep)); n += sizeof(ep);
    g_cfg[2] = n & 0xff; g_cfg[3] = n >> 8;
    g_cfg_len = n;
    memset(g_probe, 0, sizeof(g_probe));
    g_probe[2] = 1; g_probe[3] = 1;
    g_probe[4] = 0x15; g_probe[5] = 0x16; g_probe[6] = 0x05; g_probe[7] = 0;
    g_probe[18] = FRAME & 0xff; g_probe[19] = (FRAME >> 8) & 0xff;
    g_probe[20] = (FRAME >> 16) & 0xff; g_probe[21] = (FRAME >> 24) & 0xff;
    g_probe[22] = MAXP & 0xff; g_probe[23] = (MAXP >> 8) & 0xff;
    g_probe[26] = 0x00; g_probe[27] = 0x6c; g_probe[28] = 0xdc; g_probe[29] = 0x02;
    g_probe[31] = 1; g_probe[32] = 1; g_probe[33] = 1;
    if (g_mjpeg) {
        g_probe[18] = JMAX & 0xff; g_probe[19] = (JMAX >> 8) & 0xff; g_probe[20] = (JMAX >> 16) & 0xff; g_probe[21] = 0;
    }
    memcpy(g_commit, g_probe, sizeof(g_commit));
    static const uint8_t devd[] = { 0x12,0x01,0x00,0x02, 0x0e,0x00,0x00,0x40,
                      0x34,0x12,0x78,0x56,0x00,0x01, 0,0,0,1 };
    (void)devd;
}

static const uint8_t g_dev[] = { 0x12,0x01,0x00,0x02, 0x0e,0x00,0x00,0x40,
                      0x34,0x12,0x78,0x56,0x00,0x01, 0,0,0,1 };
static const uint8_t g_qual[] = { 0x0a,0x06,0x00,0x02,0x0e,0x00,0x00,0x40,1,0 };

static void fill_frame(uint32_t seq) {
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x += 2) {
            int i = (y * W + x) * 2;
            uint8_t yy0 = (uint8_t)(x + y + seq * 3);
            uint8_t yy1 = (uint8_t)(x + 1 + y + seq * 3);
            uint8_t uu = (uint8_t)(128 + ((x + seq * 5) & 0x3f) - 32);
            uint8_t vv = (uint8_t)(128 + ((y + seq * 7) & 0x3f) - 32);
            g_frame[i+0] = yy0; g_frame[i+1] = uu;
            g_frame[i+2] = yy1; g_frame[i+3] = vv;
        }
    }
}

static void log_fn(void* p, int level, const char* msg) {
    (void)p; (void)level;
    fprintf(stderr, "[uvc_emul] %s", msg);
    if (msg[0] && msg[strlen(msg)-1] != '\n') fprintf(stderr, "\n");
}

static int read_fn(void* p, uint8_t* data, int count) {
    (void)p;
    ssize_t n = recv(g_fd, data, count, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    if (n <= 0) return -1;
    return (int)n;
}

static int write_fn(void* p, uint8_t* data, int count) {
    (void)p;
    int off = 0;
    while (off < count) {
        ssize_t n = send(g_fd, data + off, count - off, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        off += (int)n;
    }
    return count;
}

static void send_connect(void) {
    struct usb_redir_interface_info_header ii;
    memset(&ii, 0, sizeof(ii));
    ii.interface_count = 2;
    ii.interface[0] = 0; ii.interface_class[0] = 0x0e; ii.interface_subclass[0] = 1; ii.interface_protocol[0] = 0;
    ii.interface[1] = 1; ii.interface_class[1] = 0x0e; ii.interface_subclass[1] = 2; ii.interface_protocol[1] = 0;
    usbredirparser_send_interface_info(g_parser, &ii);
    struct usb_redir_ep_info_header ei;
    memset(&ei, 0, sizeof(ei));
    int ei1 = 0x11; // ep 1 IN
    ei.type[ei1] = 1; // isoc
    ei.interval[ei1] = 4;
    ei.interface[ei1] = 1;
    ei.max_packet_size[ei1] = MAXP;
    ei.max_streams[ei1] = 0;
    usbredirparser_send_ep_info(g_parser, &ei);
    struct usb_redir_device_connect_header dc;
    memset(&dc, 0, sizeof(dc));
    dc.speed = usb_redir_speed_high;
    dc.device_class = 0x0e;
    dc.device_subclass = 0;
    dc.device_protocol = 0;
    dc.vendor_id = 0x1234;
    dc.product_id = 0x5678;
    dc.device_version_bcd = 0x0100;
    usbredirparser_send_device_connect(g_parser, &dc);
    usbredirparser_do_write(g_parser);
}

static void on_hello(void* p, struct usb_redir_hello_header* h) {
    (void)p; (void)h;
    g_hello = 1;
    fprintf(stderr, "[uvc_emul] hello\n");
    send_connect();
}

static void on_set_config(void* p, uint64_t id, struct usb_redir_set_configuration_header* c) {
    (void)p;
    g_config = c->configuration;
    struct usb_redir_configuration_status_header st;
    st.status = usb_redir_success; st.configuration = (uint8_t)g_config;
    usbredirparser_send_configuration_status(g_parser, id, &st);
    usbredirparser_do_write(g_parser);
}
static void on_get_config(void* p, uint64_t id) {
    (void)p;
    struct usb_redir_configuration_status_header st;
    st.status = usb_redir_success; st.configuration = (uint8_t)g_config;
    usbredirparser_send_configuration_status(g_parser, id, &st);
    usbredirparser_do_write(g_parser);
}
static void on_set_alt(void* p, uint64_t id, struct usb_redir_set_alt_setting_header* a) {
    (void)p;
    if (a->interface < 4) g_alt[a->interface] = a->alt;
    fprintf(stderr, "[uvc_emul] set alt intf %u alt %u\n", a->interface, a->alt);
    struct usb_redir_alt_setting_status_header st;
    st.status = usb_redir_success; st.interface = a->interface; st.alt = a->alt;
    usbredirparser_send_alt_setting_status(g_parser, id, &st);
    usbredirparser_do_write(g_parser);
}
static void on_get_alt(void* p, uint64_t id, struct usb_redir_get_alt_setting_header* a) {
    (void)p;
    struct usb_redir_alt_setting_status_header st;
    st.status = usb_redir_success; st.interface = a->interface;
    st.alt = a->interface < 4 ? g_alt[a->interface] : 0;
    usbredirparser_send_alt_setting_status(g_parser, id, &st);
    usbredirparser_do_write(g_parser);
}
static void on_reset(void* p) { (void)p; fprintf(stderr, "[uvc_emul] reset\n"); }

static void on_start_iso(void* p, uint64_t id, struct usb_redir_start_iso_stream_header* s) {
    (void)p; (void)id;
    g_streaming = 1; g_stream_ep = s->endpoint;
    fprintf(stderr, "[uvc_emul] start iso ep %02x pkts/urb %u urbs %u\n", s->endpoint, s->pkts_per_urb, s->no_urbs);
    struct usb_redir_iso_stream_status_header st;
    st.status = usb_redir_success; st.endpoint = s->endpoint;
    usbredirparser_send_iso_stream_status(g_parser, 0, &st);
    usbredirparser_do_write(g_parser);
}
static void on_stop_iso(void* p, uint64_t id, struct usb_redir_stop_iso_stream_header* s) {
    (void)p; (void)id;
    g_streaming = 0;
    fprintf(stderr, "[uvc_emul] stop iso ep %02x\n", s->endpoint);
    struct usb_redir_iso_stream_status_header st;
    st.status = usb_redir_success; st.endpoint = s->endpoint;
    usbredirparser_send_iso_stream_status(g_parser, 0, &st);
    usbredirparser_do_write(g_parser);
}

static double g_frame_due;
static uint32_t g_jseq;
static void send_iso_pkt(void) {
    uint8_t buf[2 + MAXP];
    if (g_mjpeg) {
        // between two frames a packet holds the header alone
        uint32_t len = 0;
        const uint32_t idx = g_jseq % JN;
        buf[0] = 2;
        if (g_off == 0 && now_ms() < g_frame_due) {
            buf[1] = 0x80 | (g_fid ? 1 : 0);
        } else {
            if (g_off == 0) {
                g_fid ^= 1;
                g_frame_due = (g_frame_due < now_ms() - 100.0 ? now_ms() : g_frame_due) + 1000.0 / 30.0;
            }
            len = g_jlen[idx] - g_off;
            if (len > MAXP - 2) len = MAXP - 2;
            const int last = g_off + len >= g_jlen[idx];
            buf[1] = 0x80 | (g_fid ? 1 : 0) | (last ? 0x02 : 0);
            memcpy(buf + 2, g_jpg[idx] + g_off, len);
            g_off += len;
            if (last) { g_off = 0; g_jseq++; }
        }
        struct usb_redir_iso_packet_header jh;
        jh.endpoint = (uint8_t)g_stream_ep;
        jh.status = usb_redir_success;
        jh.length = (uint16_t)(len + 2);
        usbredirparser_send_iso_packet(g_parser, 0, &jh, buf, (int)(len + 2));
        g_pkts_sent++;
        return;
    }
    if (g_off == 0) {
        g_fid ^= 1;
        fill_frame((uint32_t)(g_pkts_sent / 38));
    }
    uint32_t remain = FRAME - g_off;
    uint32_t chunk = remain > (MAXP - 2) ? (MAXP - 2) : remain;
    int last = (g_off + chunk >= FRAME);
    buf[0] = 2;
    buf[1] = 0x80 | (g_fid ? 1 : 0) | (last ? 0x02 : 0);
    memcpy(buf + 2, g_frame + g_off, chunk);
    struct usb_redir_iso_packet_header ih;
    ih.endpoint = (uint8_t)g_stream_ep;
    ih.status = usb_redir_success;
    ih.length = (uint16_t)(chunk + 2);
    usbredirparser_send_iso_packet(g_parser, 0, &ih, buf, (int)(chunk + 2));
    g_off += chunk;
    if (g_off >= FRAME) g_off = 0;
    g_pkts_sent++;
}

static void on_control(void* p, uint64_t id, struct usb_redir_control_packet_header* h,
                       uint8_t* data, int data_len) {
    (void)p;
    struct usb_redir_control_packet_header r;
    memset(&r, 0, sizeof(r));
    r.request = h->request; r.requesttype = h->requesttype;
    r.value = h->value; r.index = h->index;
    r.endpoint = h->requesttype & 0x80 ? 0x80 : 0x00;
    uint8_t out[1024];
    int olen = 0;
    r.status = usb_redir_success;
    if (h->requesttype & 0x80) {
        if (h->requesttype == 0x80 && h->request == 6) { // GET_DESCRIPTOR
            int type = h->value >> 8;
            if (type == 1) { olen = sizeof(g_dev); memcpy(out, g_dev, olen); }
            else if (type == 2) { olen = g_cfg_len < (int)sizeof(out) ? g_cfg_len : (int)sizeof(out); memcpy(out, g_cfg, olen); }
            else if (type == 3) { olen = 4; out[0]=4; out[1]=3; out[2]=0x09; out[3]=0x04; }
            else if (type == 6) { olen = sizeof(g_qual); memcpy(out, g_qual, olen); }
            else { r.status = usb_redir_stall; olen = 0; }
        } else if (h->requesttype == 0x80 && h->request == 0) { // GET_STATUS
            olen = 2; out[0]=0; out[1]=0;
        } else if (h->requesttype == 0xa1) { // class interface IN (UVC controls)
            int cs = h->value >> 8;
            uint8_t* src = cs == 2 ? g_commit : g_probe;
            if (h->request == 0x85) { out[0] = 34; olen = 1; } // GET_LEN
            else if (h->request == 0x86) { out[0] = 3; olen = 1; } // GET_INFO
            else { olen = 34; memcpy(out, src, 34); }
        } else if (h->requesttype == 0x81 && h->request == 0) { // GET STATUS interface
            olen = 2; out[0]=0; out[1]=0;
        } else {
            // unknown IN request: zero answer
            olen = h->length;
            if (olen > (int)sizeof(out)) olen = sizeof(out);
            memset(out, 0, olen);
        }
        if (olen > h->length) olen = h->length;
        r.length = (uint16_t)olen;
        usbredirparser_send_control_packet(g_parser, id, &r, out, olen);
    } else {
        // OUT request: remember UVC probe/commit sets
        if (h->requesttype == 0x21 && h->request == 1) {
            int cs = h->value >> 8;
            uint8_t* dst = cs == 2 ? g_commit : g_probe;
            int n = data_len < 34 ? data_len : 34;
            if (n > 0 && data) memcpy(dst, data, n);
            // the frame and packet sizes are the camera's to say: the host asks
            // with zeros, and a compressed format has no size of its own
            if (g_mjpeg) {
                dst[18] = JMAX & 0xff; dst[19] = (JMAX >> 8) & 0xff; dst[20] = (JMAX >> 16) & 0xff; dst[21] = 0;
                dst[22] = MAXP & 0xff; dst[23] = (MAXP >> 8) & 0xff; dst[24] = dst[25] = 0;
            }
        }
        r.length = h->length;
        usbredirparser_send_control_packet(g_parser, id, &r, NULL, 0);
    }
    usbredirparser_do_write(g_parser);
    if (data) usbredirparser_free_packet_data(g_parser, data);
}

int main(int argc, char** argv) {
    int port = argc > 1 ? atoi(argv[1]) : 17781;
    g_mjpeg = getenv("CAM_MJPEG");
    if (g_mjpeg) load_mjpeg();
    build_descriptors();
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = inet_addr("127.0.0.1"); sa.sin_port = htons(port);
    if (bind(ls, (struct sockaddr*)&sa, sizeof(sa)) < 0) { perror("bind"); return 1; }
    listen(ls, 1);
    fprintf(stderr, "[uvc_emul] listening %d\n", port);
    g_fd = accept(ls, NULL, NULL);
    if (g_fd < 0) { perror("accept"); return 1; }
    g_parser = usbredirparser_create();
    g_parser->priv = NULL;
    g_parser->log_func = log_fn;
    g_parser->read_func = read_fn;
    g_parser->write_func = write_fn;
    g_parser->hello_func = on_hello;
    g_parser->set_configuration_func = on_set_config;
    g_parser->get_configuration_func = on_get_config;
    g_parser->set_alt_setting_func = on_set_alt;
    g_parser->get_alt_setting_func = on_get_alt;
    g_parser->reset_func = on_reset;
    g_parser->start_iso_stream_func = on_start_iso;
    g_parser->stop_iso_stream_func = on_stop_iso;
    g_parser->control_packet_func = on_control;
    uint32_t caps[USB_REDIR_CAPS_SIZE] = {0};
    usbredirparser_caps_set_cap(caps, usb_redir_cap_connect_device_version);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_ep_info_max_packet_size);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_32bits_bulk_length);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_64bits_ids);
    usbredirparser_init(g_parser, "uvc_emul 1", caps, USB_REDIR_CAPS_SIZE, usbredirparser_fl_usb_host);
    usbredirparser_do_write(g_parser);
    double next_send = now_ms();
    double last_prefill = 0;
    for (;;) {
        if (usbredirparser_has_data_to_write(g_parser)) {
            if (usbredirparser_do_write(g_parser) < 0) break;
        }
        double t = now_ms();
        if (g_streaming && g_hello) {
            // start 5 ms after the host request (it marks the stream started
            // just after sending it), prefill 200 packets, then pace 1/ms
            if (last_prefill == 0) { last_prefill = t; next_send = t + 5.0; }
            int burst = 0;
            while (t >= next_send && burst < 200) {
                send_iso_pkt();
                next_send += 1.0;
                burst++;
            }
            if (burst) {
                static double last_log;
                if (g_pkts_sent < 5 || (t - last_log) >= 1000.0) {
                    last_log = t;
                    fprintf(stderr, "[uvc_emul] sent %llu pkts (burst %d) outbuf %llu\n",
                            (unsigned long long)g_pkts_sent, burst,
                            (unsigned long long)usbredirparser_get_bufferered_output_size(g_parser));
                }
            }
            usbredirparser_do_write(g_parser);
        }
        // wait for socket readable with 1 ms timeout
        fd_set rf; FD_ZERO(&rf); FD_SET(g_fd, &rf);
        struct timeval tv = {0, 1000};
        int r = select(g_fd + 1, &rf, NULL, NULL, &tv);
        if (r > 0) {
            if (usbredirparser_do_read(g_parser) < 0) break;
        } else if (r < 0 && errno != EINTR) break;
        if (g_pkts_sent % 2000 < 5 && g_streaming) {}
    }
    return 0;
}
