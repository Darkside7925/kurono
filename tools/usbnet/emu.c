// usbnet_emu: CDC NCM, ASIX AX88179 and Realtek RTL8152 USB NIC models over
// qemu's usb-redir. used only by the usbnet container test rig: the guest's
// unmodified drivers probe the model, open it, send a frame and get the frame
// looped back through a bulk IN urb.
//
// usage: usbnet_emu PORT r8152|ax88179|cdc_ncm

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <usbredirparser.h>

#define QLEN 64
#define BQ 64
#define RXMAX 32768

enum mode { M_R8152, M_AX, M_NCM };

static enum mode g_mode;
static int g_verbose;
static int g_fd = -1;
static struct usbredirparser *g_parser;
static struct timespec g_t0;
static int g_config = 1;
static int g_alt[4];
static uint8_t g_dev[18];
static uint8_t g_qual[10];
static uint8_t g_cfg[512];
static int g_cfg_len;
static uint8_t g_out_ep, g_in_ep, g_intr_ep;

static int g_intr_on;
static uint64_t g_intr_id = 1;
static int g_intr_sent;
static double g_intr_due = -1;

struct wait { uint64_t id; int max; int used; };
static struct wait g_wait[BQ];

struct pkt { uint8_t *d; int n; };
static struct pkt g_rxq[QLEN];
static int g_rx_head, g_rx_tail;

// r8152 register memory: pla and usb address spaces.
static uint8_t g_pla[0x10000], g_usb[0x10000];

// ax88179 register spaces: mac and phy.
static uint8_t g_axmac[0x100], g_axphy[0x100][0x40];

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - g_t0.tv_sec) * 1000.0 +
           (t.tv_nsec - g_t0.tv_nsec) / 1e6;
}

static void logf_(const char *fmt, ...)
{
    if (!g_verbose)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "usbnet_emu: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    fflush(stderr);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static void flush_usb(void)
{
    while (usbredirparser_has_data_to_write(g_parser))
        if (usbredirparser_do_write(g_parser))
            break;
}

static void q_push(const uint8_t *d, int n)
{
    int t = (g_rx_tail + 1) % QLEN;
    if (t == g_rx_head) {
        logf_("rx queue full, drop %d", n);
        return;
    }
    g_rxq[g_rx_tail].d = malloc((size_t)n);
    memcpy(g_rxq[g_rx_tail].d, d, (size_t)n);
    g_rxq[g_rx_tail].n = n;
    g_rx_tail = t;
}

static void pump_bulk_in(void)
{
    while (g_rx_head != g_rx_tail) {
        struct wait *w = NULL;
        for (int i = 0; i < BQ; i++) {
            if (g_wait[i].used) {
                w = &g_wait[i];
                break;
            }
        }
        if (!w)
            return;
        struct pkt *p = &g_rxq[g_rx_head];
        int n = p->n;
        if (n > w->max)
            n = w->max;
        struct usb_redir_bulk_packet_header h;
        memset(&h, 0, sizeof(h));
        h.endpoint = g_in_ep;
        h.status = usb_redir_success;
        h.length = (uint16_t)(n & 0xffff);
        h.length_high = (uint16_t)(n >> 16);
        usbredirparser_send_bulk_packet(g_parser, w->id, &h, p->d, n);
        free(p->d);
        g_rx_head = (g_rx_head + 1) % QLEN;
        w->used = 0;
        flush_usb();
    }
}

static void send_intr_status(void)
{
    if (!g_intr_on || g_intr_sent)
        return;
    uint8_t d[16];
    int n = 0;
    memset(d, 0, sizeof(d));
    if (g_mode == M_R8152) {
        d[0] = 0x04;   // INTR_LINK.
        n = 2;
    } else if (g_mode == M_AX) {
        wr32(d, 1u << 16);   // AX_INT_PPLS_LINK.
        n = 8;
    } else {
        d[0] = 0xa1;
        d[1] = 0x00;   // USB_CDC_NOTIFY_NETWORK_CONNECTION.
        wr16(d + 2, 1);
        wr16(d + 4, 0);
        wr16(d + 6, 0);
        n = 8;
    }
    struct usb_redir_interrupt_packet_header h;
    memset(&h, 0, sizeof(h));
    h.endpoint = g_intr_ep;
    h.status = usb_redir_success;
    h.length = (uint16_t)n;
    usbredirparser_send_interrupt_packet(g_parser, g_intr_id++, &h, d, n);
    g_intr_sent = 1;
    flush_usb();
    logf_("sent interrupt status ep %02x len %d", g_intr_ep, n);
}

static void ctrl_reply(uint64_t id, struct usb_redir_control_packet_header *h,
                       uint8_t status, const uint8_t *data, int len)
{
    struct usb_redir_control_packet_header r = *h;
    r.status = status;
    r.length = (uint16_t)len;
    usbredirparser_send_control_packet(g_parser, id, &r, (uint8_t *)data, len);
    if (g_verbose)
        logf_("reply status=%u len=%d data0=%02x%02x%02x%02x", (unsigned)status, len,
              len > 0 ? data[0] : 0, len > 1 ? data[1] : 0,
              len > 2 ? data[2] : 0, len > 3 ? data[3] : 0);
    flush_usb();
}

// descriptors

static void build_string(uint8_t *out, int *n, const char *s)
{
    int l = (int)strlen(s);
    out[0] = (uint8_t)(2 + 2 * l);
    out[1] = 3;
    for (int i = 0; i < l; i++) {
        out[2 + i * 2] = (uint8_t)s[i];
        out[3 + i * 2] = 0;
    }
    *n = 2 + 2 * l;
}

static void build_desc(void)
{
    memset(g_dev, 0, sizeof(g_dev));
    g_dev[0] = 18;
    g_dev[1] = 1;
    wr16(g_dev + 2, 0x0200);
    g_dev[4] = 0;
    g_dev[5] = 0;
    g_dev[6] = 0;
    g_dev[7] = 64;
    uint16_t vid = 0x0bda, pid = 0x8152, bcd = 0x0100;
    if (g_mode == M_AX) {
        vid = 0x0b95; pid = 0x1790;
    } else if (g_mode == M_NCM) {
        vid = 0x1234; pid = 0x5678;
    }
    wr16(g_dev + 8, vid);
    wr16(g_dev + 10, pid);
    wr16(g_dev + 12, bcd);
    g_dev[14] = 1;
    g_dev[15] = 2;
    g_dev[16] = 3;
    g_dev[17] = 1;

    memset(g_qual, 0, sizeof(g_qual));
    g_qual[0] = 10;
    g_qual[1] = 6;
    wr16(g_qual + 2, 0x0200);
    g_qual[7] = 64;
    g_qual[8] = 1;

    uint8_t *c = g_cfg;
    int n = 0;
    c[n++] = 9; c[n++] = 2;
    int len_at = n;
    n += 2;
    c[n++] = 0;        // interfaces patched below
    c[n++] = 1;        // configuration value
    c[n++] = 0;
    c[n++] = 0x80;     // bus powered
    c[n++] = 50;

    if (g_mode == M_R8152) {
        g_out_ep = 0x02; g_in_ep = 0x81; g_intr_ep = 0x83;
        c[n++] = 9; c[n++] = 4; c[n++] = 0; c[n++] = 0; c[n++] = 3;
        c[n++] = 0xff; c[n++] = 0; c[n++] = 0; c[n++] = 0;
        // bulk in 1, bulk out 2, interrupt in 3 (alloc_all_mem expects
        // endpoint 2 to be the interrupt one).
        c[n++] = 7; c[n++] = 5; c[n++] = 0x81; c[n++] = 2;
        wr16(c + n, 512); n += 2; c[n++] = 0;
        c[n++] = 7; c[n++] = 5; c[n++] = 0x02; c[n++] = 2;
        wr16(c + n, 512); n += 2; c[n++] = 0;
        c[n++] = 7; c[n++] = 5; c[n++] = 0x83; c[n++] = 3;
        wr16(c + n, 2); n += 2; c[n++] = 4;
        c[4] = 1;
    } else if (g_mode == M_AX) {
        g_out_ep = 0x02; g_in_ep = 0x81; g_intr_ep = 0x83;
        c[n++] = 9; c[n++] = 4; c[n++] = 0; c[n++] = 0; c[n++] = 3;
        c[n++] = 0xff; c[n++] = 0xff; c[n++] = 0; c[n++] = 0;
        c[n++] = 7; c[n++] = 5; c[n++] = 0x81; c[n++] = 2;
        wr16(c + n, 512); n += 2; c[n++] = 0;
        c[n++] = 7; c[n++] = 5; c[n++] = 0x02; c[n++] = 2;
        wr16(c + n, 512); n += 2; c[n++] = 0;
        c[n++] = 7; c[n++] = 5; c[n++] = 0x83; c[n++] = 3;
        wr16(c + n, 8); n += 2; c[n++] = 4;
        c[4] = 1;
    } else {
        g_out_ep = 0x02; g_in_ep = 0x81; g_intr_ep = 0x83;
        // interface association (control + data).
        c[n++] = 8; c[n++] = 0x0b; c[n++] = 0; c[n++] = 2;
        c[n++] = 2; c[n++] = 0x0d; c[n++] = 0; c[n++] = 0;
        // control interface 0, class comm, subclass ncm.
        c[n++] = 9; c[n++] = 4; c[n++] = 0; c[n++] = 0; c[n++] = 1;
        c[n++] = 2; c[n++] = 0x0d; c[n++] = 0; c[n++] = 0;
        // cdc header.
        c[n++] = 5; c[n++] = 0x24; c[n++] = 0x00; c[n++] = 0x10; c[n++] = 0x01;
        // cdc union: control 0, data 1.
        c[n++] = 5; c[n++] = 0x24; c[n++] = 0x06; c[n++] = 0; c[n++] = 1;
        // cdc ethernet: iMAC=4, max segment 1514.
        c[n++] = 13; c[n++] = 0x24; c[n++] = 0x0f; c[n++] = 4;
        c[n++] = 0; c[n++] = 0; c[n++] = 0; c[n++] = 0;
        wr16(c + n, 1514); n += 2;
        wr16(c + n, 0); n += 2;
        c[n++] = 0;
        // cdc ncm: version 1.0, no special capabilities.
        c[n++] = 6; c[n++] = 0x24; c[n++] = 0x1a;
        wr16(c + n, 0x0100); n += 2;
        c[n++] = 0;
        // interrupt status in.
        c[n++] = 7; c[n++] = 5; c[n++] = 0x83; c[n++] = 3;
        wr16(c + n, 16); n += 2; c[n++] = 4;
        // data interface 1 alt 0 (idle).
        c[n++] = 9; c[n++] = 4; c[n++] = 1; c[n++] = 0; c[n++] = 0;
        c[n++] = 0x0a; c[n++] = 0; c[n++] = 0; c[n++] = 0;
        // data interface 1 alt 1 (bulk out/in).
        c[n++] = 9; c[n++] = 4; c[n++] = 1; c[n++] = 1; c[n++] = 2;
        c[n++] = 0x0a; c[n++] = 0; c[n++] = 0; c[n++] = 0;
        c[n++] = 7; c[n++] = 5; c[n++] = 0x02; c[n++] = 2;
        wr16(c + n, 512); n += 2; c[n++] = 0;
        c[n++] = 7; c[n++] = 5; c[n++] = 0x81; c[n++] = 2;
        wr16(c + n, 512); n += 2; c[n++] = 0;
        c[4] = 2;
    }
    wr16(c + len_at, (uint16_t)n);
    g_cfg_len = n;
    logf_("cfg len=%d total=%d ifaces=%d", g_cfg_len, (int)rd16(c + 2), (int)c[4]);
}

static void send_ep_info(void)
{
    struct usb_redir_ep_info_header e;
    memset(&e, 0, sizeof(e));
    for (int i = 0; i < 32; i++)
        e.type[i] = usb_redir_type_invalid;
    e.type[0] = e.type[16] = usb_redir_type_control;
    e.max_packet_size[0] = e.max_packet_size[16] = 64;
    if (g_mode == M_R8152) {
        e.type[16 + 1] = usb_redir_type_bulk;
        e.max_packet_size[16 + 1] = 512;
        e.type[2] = usb_redir_type_bulk;
        e.max_packet_size[2] = 512;
        e.type[16 + 3] = usb_redir_type_interrupt;
        e.interval[16 + 3] = 4;
        e.max_packet_size[16 + 3] = 2;
    } else if (g_mode == M_AX) {
        e.type[16 + 1] = usb_redir_type_bulk;
        e.max_packet_size[16 + 1] = 512;
        e.type[2] = usb_redir_type_bulk;
        e.max_packet_size[2] = 512;
        e.type[16 + 3] = usb_redir_type_interrupt;
        e.interval[16 + 3] = 4;
        e.max_packet_size[16 + 3] = 8;
    } else {
        e.type[16 + 3] = usb_redir_type_interrupt;
        e.interval[16 + 3] = 4;
        e.max_packet_size[16 + 3] = 16;
        e.interface[16 + 3] = 0;
        e.type[16 + 1] = usb_redir_type_bulk;
        e.interface[16 + 1] = 1;
        e.max_packet_size[16 + 1] = 512;
        e.type[2] = usb_redir_type_bulk;
        e.interface[2] = 1;
        e.max_packet_size[2] = 512;
    }
    usbredirparser_send_ep_info(g_parser, &e);
}

static void send_if_info(void)
{
    struct usb_redir_interface_info_header i;
    memset(&i, 0, sizeof(i));
    if (g_mode == M_NCM) {
        i.interface_count = 2;
        i.interface[0] = 0; i.interface_class[0] = 2;
        i.interface_subclass[0] = 0x0d; i.interface_protocol[0] = 0;
        i.interface[1] = 1; i.interface_class[1] = 0x0a;
        i.interface_subclass[1] = 0; i.interface_protocol[1] = 0;
    } else {
        i.interface_count = 1;
        i.interface[0] = 0; i.interface_class[0] = 0xff;
        i.interface_subclass[0] = 0; i.interface_protocol[0] = 0;
    }
    usbredirparser_send_interface_info(g_parser, &i);
}

static void send_connect(void)
{
    send_ep_info();
    send_if_info();
    struct usb_redir_device_connect_header dc;
    memset(&dc, 0, sizeof(dc));
    dc.speed = usb_redir_speed_high;
    dc.device_class = 0;
    dc.device_subclass = 0;
    dc.device_protocol = 0;
    dc.vendor_id = rd16(g_dev + 8);
    dc.product_id = rd16(g_dev + 10);
    dc.device_version_bcd = rd16(g_dev + 12);
    usbredirparser_send_device_connect(g_parser, &dc);
    flush_usb();
}

// r8152 model

static void r8152_init(void)
{
    memset(g_pla, 0, sizeof(g_pla));
    memset(g_usb, 0, sizeof(g_usb));
    // MAC address.
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x59 };
    memcpy(g_pla + 0xc000, mac, 6);
    // PLA_TCR1 carries the version in its high word: 0x4c00 = RTL_VER_01.
    wr16(g_pla + 0xe612, 0x4c00);
    wr16(g_pla + 0xe610, 0x0800);   // TCR0_TX_EMPTY.
    wr16(g_pla + 0xe908, 0x0013);   // link + 1000 full.
    g_pla[0xe84f] = 0x32;           // OOB: link list ready, fifos empty.
    // OCP MII registers mapped at PLA 0xb400 + 2*reg.
    wr16(g_pla + 0xb400, 0x1140);   // BMCR autoneg.
    wr16(g_pla + 0xb402, 0x7b24);   // BMSR link up.
    wr16(g_pla + 0xb404, 0x001c);
    wr16(g_pla + 0xb406, 0xc912);
    wr16(g_pla + 0xb408, 0x0de1);
    wr16(g_pla + 0xb40a, 0x45e1);
    wr16(g_pla + 0xb412, 0x0300);
    wr16(g_pla + 0xb414, 0x1c00);
    wr16(g_pla + 0xb420, 0x0003);   // PHY_STAT_LAN_ON.
}

static void r8152_tx(const uint8_t *d, int len)
{
    int off = 0;
    int frames = 0;
    while (off + 8 <= len) {
        uint32_t opts1 = rd32(d + off);
        uint32_t flen = opts1 & 0x3ffffu;
        if (!flen || off + 8 + (int)flen > len)
            break;
        const uint8_t *frame = d + off + 8;
        // build one rx aggregate: rx desc 24 bytes + frame + 4 byte fcs.
        uint8_t rx[RXMAX];
        memset(rx, 0, sizeof(rx));
        uint32_t pkt_len = flen + 4;
        wr32(rx + 0, pkt_len);
        memcpy(rx + 24, frame, flen);
        int rlen = 24 + (int)pkt_len;
        q_push(rx, rlen);
        frames++;
        off = (off + 8 + (int)flen + 3) & ~3;
    }
    if (frames)
        logf_("r8152 loopback %d frame(s)", frames);
    pump_bulk_in();
}

static void r8152_reg_write(int is_pla, uint16_t off, uint8_t mask,
                            const uint8_t *d, int len)
{
    uint8_t *r = is_pla ? g_pla : g_usb;
    for (int i = 0; i < len; i++) {
        int by = i & 3;
        if (!(mask & (1u << by)))
            continue;
        uint32_t p = (uint32_t)off + i;
        if (p < 0x10000)
            r[p] = d[i];
    }
    if (is_pla) {
        if (off <= 0xe813 && off + len > 0xe813)
            g_pla[0xe813] &= (uint8_t)~0x10;   // CR_RST self clears.
        if (off <= 0xb400 && off + len > 0xb400)
            wr16(g_pla + 0xb400, rd16(g_pla + 0xb400) & (uint16_t)~0x8000);
    }
}

// ax88179 model

static void ax_init(void)
{
    memset(g_axmac, 0, sizeof(g_axmac));
    memset(g_axphy, 0, sizeof(g_axphy));
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x5a };
    memcpy(g_axmac + 0x10, mac, 6);
    wr16(g_axmac + 0x22, 0x0100 | 0x01 | 0x02 | 0x08);   // receive, giga, full.
    g_axmac[0x02] = 0x02;   // USB high speed.
    wr16(g_axphy[3] + 0x11, 0x8000 | 0x2000 | 0x0400);   // link, giga full.
    wr16(g_axphy[3] + 0x00, 0x1140);
    wr16(g_axphy[3] + 0x01, 0x7824);
    wr16(g_axphy[3] + 0x1e, 0);
    wr16(g_axphy[3] + 0x1f, 0);
    // EEPROM: all zero, auto detach off.
}

static void ax_tx(const uint8_t *d, int len)
{
    if (len < 8)
        return;
    uint32_t flen = rd32(d);
    if (flen > (uint32_t)(len - 8) || flen < 14)
        return;
    const uint8_t *frame = d + 8;
    uint8_t rx[RXMAX];
    memset(rx, 0, sizeof(rx));
    uint16_t pkt_len = (uint16_t)(flen + 2);
    wr16(rx + 0, 0);        // two byte ip alignment header.
    memcpy(rx + 2, frame, flen);
    int hdr_off = (pkt_len + 7) & ~7;
    wr32(rx + hdr_off, ((uint32_t)(pkt_len & 0x1fff) << 16));
    int rlen = hdr_off + 4;
    wr32(rx + rlen, ((uint32_t)hdr_off << 16) | 1u);
    rlen += 4;
    q_push(rx, rlen);
    logf_("ax88179 loopback len=%u", flen);
    pump_bulk_in();
}

// cdc ncm model

static void ncm_tx(const uint8_t *d, int len)
{
    if (len < 16 || rd32(d) != 0x484d434eu)
        return;
    int ndp_off = rd16(d + 10);
    if (ndp_off <= 0 || ndp_off + 8 > len)
        return;
    if (rd32(d + ndp_off) != 0x304d434eu)
        return;
    int ndp_len = rd16(d + ndp_off + 4);
    int nent = (ndp_len - 8) / 4;
    for (int i = 0; i < nent; i++) {
        int e = ndp_off + 8 + i * 4;
        if (e + 4 > len)
            break;
        uint16_t off = rd16(d + e);
        uint16_t flen = rd16(d + e + 2);
        if (!off || !flen) {
            if (i == 0)
                break;
            break;
        }
        if (off + flen > len)
            break;
        // incoming NTB16.
        uint8_t rx[RXMAX];
        memset(rx, 0, sizeof(rx));
        int data_off = 28;
        wr32(rx + 0, 0x484d434eu);
        wr16(rx + 4, 12);
        wr16(rx + 6, 0);
        wr16(rx + 8, (uint16_t)(data_off + flen));
        wr16(rx + 10, 12);
        wr32(rx + 12, 0x304d434eu);
        wr16(rx + 16, 16);
        wr16(rx + 18, 0);
        wr16(rx + 20, (uint16_t)data_off);
        wr16(rx + 22, flen);
        wr16(rx + 24, 0);
        wr16(rx + 26, 0);
        memcpy(rx + data_off, d + off, flen);
        q_push(rx, data_off + flen);
        logf_("cdc_ncm loopback len=%u", flen);
    }
    pump_bulk_in();
}

// usbredir callbacks

static void on_hello(void *priv, struct usb_redir_hello_header *h)
{
    (void)priv;
    logf_("hello %s", h->version);
    send_connect();
}

static void on_set_config(void *priv, uint64_t id,
                          struct usb_redir_set_configuration_header *h)
{
    (void)priv;
    logf_("set_config %d", h->configuration);
    g_config = h->configuration;
    send_ep_info();
    send_if_info();
    struct usb_redir_configuration_status_header s = { usb_redir_success, h->configuration };
    usbredirparser_send_configuration_status(g_parser, id, &s);
    flush_usb();
}

static void on_get_config(void *priv, uint64_t id)
{
    (void)priv;
    logf_("get_config");
    struct usb_redir_configuration_status_header s = { usb_redir_success, (uint8_t)g_config };
    usbredirparser_send_configuration_status(g_parser, id, &s);
    flush_usb();
}

static void on_set_alt(void *priv, uint64_t id,
                       struct usb_redir_set_alt_setting_header *h)
{
    (void)priv;
    logf_("set_alt iface=%u alt=%u", h->interface, h->alt);
    if (h->interface < 4)
        g_alt[h->interface] = h->alt;
    struct usb_redir_alt_setting_status_header s = { usb_redir_success, h->interface, h->alt };
    usbredirparser_send_alt_setting_status(g_parser, id, &s);
    flush_usb();
}

static void on_get_alt(void *priv, uint64_t id,
                       struct usb_redir_get_alt_setting_header *h)
{
    (void)priv;
    logf_("get_alt iface=%u", h->interface);
    struct usb_redir_alt_setting_status_header s = {
        usb_redir_success, h->interface,
        h->interface < 4 ? (uint8_t)g_alt[h->interface] : 0 };
    usbredirparser_send_alt_setting_status(g_parser, id, &s);
    flush_usb();
}

static void on_reset(void *priv)
{
    (void)priv;
    logf_("reset");
    g_intr_on = 0;
    g_intr_sent = 0;
    for (int i = 0; i < BQ; i++)
        g_wait[i].used = 0;
}

static void on_cancel(void *priv, uint64_t id)
{
    (void)priv;
    logf_("cancel %llu", (unsigned long long)id);
    for (int i = 0; i < BQ; i++)
        if (g_wait[i].used && g_wait[i].id == id)
            g_wait[i].used = 0;
}

static void on_bulk(void *priv, uint64_t id,
                    struct usb_redir_bulk_packet_header *h,
                    uint8_t *data, int data_len)
{
    (void)priv;
    logf_("bulk ep=%02x len=%d dl=%d", h->endpoint, (int)h->length, data_len);
    if (h->endpoint == g_out_ep) {
        struct usb_redir_bulk_packet_header r = *h;
        r.status = usb_redir_success;
        r.length = 0;
        r.length_high = 0;
        usbredirparser_send_bulk_packet(g_parser, id, &r, NULL, 0);
        flush_usb();
        if (g_mode == M_R8152)
            r8152_tx(data, data_len);
        else if (g_mode == M_AX)
            ax_tx(data, data_len);
        else
            ncm_tx(data, data_len);
    } else if (h->endpoint == g_in_ep) {
        for (int i = 0; i < BQ; i++) {
            if (!g_wait[i].used) {
                g_wait[i].used = 1;
                g_wait[i].id = id;
                g_wait[i].max = (int)h->length | ((int)h->length_high << 16);
                break;
            }
        }
        pump_bulk_in();
    }
    if (data)
        usbredirparser_free_packet_data(g_parser, data);
}

static void on_int_start(void *priv, uint64_t id,
                         struct usb_redir_start_interrupt_receiving_header *h)
{
    (void)priv;
    logf_("int_start ep=%02x", h->endpoint);
    struct usb_redir_interrupt_receiving_status_header st = {
        usb_redir_success, h->endpoint };
    g_intr_on = 1;
    g_intr_sent = 0;
    g_intr_due = now_ms() + 150.0;
    usbredirparser_send_interrupt_receiving_status(g_parser, id, &st);
    flush_usb();
}

static void on_int_stop(void *priv, uint64_t id,
                        struct usb_redir_stop_interrupt_receiving_header *h)
{
    (void)priv;
    logf_("int_stop ep=%02x", h->endpoint);
    (void)id;
    g_intr_on = 0;
}

static void on_log(void *priv, int level, const char *msg)
{
    (void)priv;
    if (level <= usbredirparser_warning)
        logf_("usbredir: %s", msg);
}

static int read_fn(void *p, uint8_t *data, int count)
{
    (void)p;
    ssize_t n = recv(g_fd, data, (size_t)count, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return 0;
    if (n <= 0)
        return -1;
    return (int)n;
}

static int write_fn(void *p, uint8_t *data, int count)
{
    (void)p;
    int off = 0;
    while (off < count) {
        ssize_t n = send(g_fd, data + off, (size_t)(count - off), MSG_NOSIGNAL);
        if (n <= 0)
            return -1;
        off += (int)n;
    }
    return count;
}

static void ncm_ntb_parameters(uint8_t *out)
{
    memset(out, 0, 28);
    wr16(out + 0, 28);
    wr16(out + 2, 0x0001);   // NTB16 supported.
    wr32(out + 4, 16384);
    wr16(out + 8, 4);
    wr16(out + 10, 0);
    wr16(out + 12, 4);
    wr16(out + 14, 0);
    wr32(out + 16, 16384);
    wr16(out + 20, 4);
    wr16(out + 22, 0);
    wr16(out + 24, 4);
    wr16(out + 26, 16);
}

static void on_control(void *priv, uint64_t id,
                       struct usb_redir_control_packet_header *h,
                       uint8_t *data, int data_len)
{
    (void)priv;
    uint8_t out[512];
    int olen = 0;
    uint8_t status = usb_redir_success;
    int rt = h->requesttype & 0xff;
    int req = h->request & 0xff;
    int val = h->value & 0xffff;
    int idx = h->index & 0xffff;
    int want = h->length & 0xffff;

    logf_("ctrl rt=%02x req=%02x val=%04x idx=%04x len=%d dl=%d",
          rt, req, val, idx, want, data_len);
    if (rt == 0x80 && req == 0x06) {
        int type = (val >> 8) & 0xff, si = val & 0xff;
        if (type == 1) {
            memcpy(out, g_dev, sizeof(g_dev)); olen = sizeof(g_dev);
        } else if (type == 2) {
            olen = g_cfg_len; memcpy(out, g_cfg, (size_t)olen);
        } else if (type == 3) {
            if (si == 0) {
                out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04; olen = 4;
            } else if (si == 1) {
                build_string(out, &olen, "Kurono");
            } else if (si == 2) {
                build_string(out, &olen, g_mode == M_R8152 ? "RTL8152 model" :
                                        g_mode == M_AX ? "AX88179 model" :
                                        "CDC NCM model");
            } else if (si == 3 || si == 4) {
                const char *mac = g_mode == M_R8152 ? "525400123459" :
                                  g_mode == M_AX ? "52540012345a" :
                                  "525400123458";
                build_string(out, &olen, mac);
            } else {
                build_string(out, &olen, "0");
            }
        } else if (type == 6) {
            memcpy(out, g_qual, sizeof(g_qual)); olen = sizeof(g_qual);
        } else {
            status = usb_redir_stall;
        }
    } else if ((rt & 0x60) == 0 && (rt & 0x80) && req == 0x00) {
        out[0] = 0; out[1] = 0; olen = 2;
    } else if (rt == 0x00 && req == 0x05) {
        // SET_ADDRESS.
    } else if ((rt == 0x00 || rt == 0x01 || rt == 0x02) &&
               (req == 0x01 || req == 0x03)) {
        // CLEAR_FEATURE, SET_FEATURE.
    } else if (rt == 0x00 && req == 0x09) {
        g_config = val;
        send_ep_info(); send_if_info();
    } else if (rt == 0x01 && req == 0x0b) {
        if (idx < 4) g_alt[idx] = val;
    } else if (rt == 0x01 && req == 0x0a) {
        out[0] = idx < 4 ? (uint8_t)g_alt[idx] : 0; olen = 1;
    } else if (g_mode == M_R8152 && rt == 0xc0 && req == 0x05) {
        // GET_REGS: wValue = register offset, wIndex = type (PLA 0x0100).
        int is_pla = (idx & 0xff00) == 0x0100;
        uint8_t *r = is_pla ? g_pla : g_usb;
        if (val + want <= 0x10000) {
            olen = want; memcpy(out, r + val, (size_t)want);
        } else {
            status = usb_redir_stall;
        }
    } else if (g_mode == M_R8152 && rt == 0x40 && req == 0x05) {
        int is_pla = (idx & 0xff00) == 0x0100;
        uint8_t mask = (uint8_t)(idx & 0x0f);
        if (!mask) mask = 0x0f;
        r8152_reg_write(is_pla, (uint16_t)val, mask, data, data_len);
        olen = data_len;
    } else if (g_mode == M_AX && rt == 0xc0) {
        if (req == 0x01) {   // AX_ACCESS_MAC.
            if (val < sizeof(g_axmac)) {
                olen = want;
                if (val + olen > (int)sizeof(g_axmac)) olen = (int)sizeof(g_axmac) - val;
                memcpy(out, g_axmac + val, (size_t)olen);
            } else status = usb_redir_stall;
        } else if (req == 0x02) {   // AX_ACCESS_PHY: wValue=phy, wIndex=reg.
            if (val < 256 && idx < 64) {
                olen = want;
                if (olen > 2) olen = 2;
                if (olen > 0) out[0] = g_axphy[val][idx];
                if (olen > 1) out[1] = g_axphy[val][idx + 1];
            } else status = usb_redir_stall;
        } else if (req == 0x04) {   // EEPROM all zero.
            olen = want; memset(out, 0, (size_t)(olen > (int)sizeof(out) ? (int)sizeof(out) : olen));
        } else if (req == 0x05) {   // EFUSE.
            olen = want; memset(out, 0, (size_t)(olen > (int)sizeof(out) ? (int)sizeof(out) : olen));
        } else if (req == 0x81 && val == 0x8c) {
            olen = want; memset(out, 0, (size_t)(olen > (int)sizeof(out) ? (int)sizeof(out) : olen));
        } else {
            olen = want;
            if (olen > (int)sizeof(out)) olen = sizeof(out);
            memset(out, 0, (size_t)olen);
        }
    } else if (g_mode == M_AX && rt == 0x40) {
        if (req == 0x01) {   // write mac.
            int n = data_len < want ? data_len : want;
            for (int i = 0; i < n && val + i < (int)sizeof(g_axmac); i++)
                g_axmac[val + i] = data[i];
            olen = n;
        } else if (req == 0x02) {   // write phy.
            int n = data_len < 2 ? data_len : 2;
            if (val < 256 && idx < 64)
                for (int i = 0; i < n && idx + i < 64; i++)
                    g_axphy[val][idx + i] = data[i];
            olen = n;
        } else {
            olen = data_len;
        }
    } else if (g_mode == M_NCM && rt == 0xa1) {
        if (req == 0x80) {   // USB_CDC_GET_NTB_PARAMETERS.
            ncm_ntb_parameters(out); olen = 28;
        } else if (req == 0x87) {   // GET_MAX_DATAGRAM_SIZE.
            wr16(out, 1514); olen = 2;
        } else if (req == 0x89) {   // GET_CRC_MODE.
            wr16(out, 0); olen = 2;
        } else {
            olen = want;
            if (olen > (int)sizeof(out)) olen = sizeof(out);
            memset(out, 0, (size_t)olen);
        }
    } else if (g_mode == M_NCM && rt == 0x21) {
        olen = data_len;
    } else if (rt & 0x80) {
        // unknown IN: return zeros of the requested length.
        olen = want;
        if (olen > (int)sizeof(out)) olen = sizeof(out);
        memset(out, 0, (size_t)olen);
    } else {
        olen = 0;
    }

    if (status == usb_redir_success && (rt & 0x80)) {
        if (olen > want) olen = want;
        if (olen < 0) olen = 0;
        ctrl_reply(id, h, status, out, olen);
    } else {
        ctrl_reply(id, h, status, NULL, 0);
    }
    if (data)
        usbredirparser_free_packet_data(g_parser, data);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s PORT r8152|ax88179|cdc_ncm\n", argv[0]);
        return 2;
    }
    int port = atoi(argv[1]);
    if (!strcmp(argv[2], "r8152")) g_mode = M_R8152;
    else if (!strcmp(argv[2], "ax88179")) g_mode = M_AX;
    else if (!strcmp(argv[2], "cdc_ncm")) g_mode = M_NCM;
    else {
        fprintf(stderr, "unknown mode %s\n", argv[2]);
        return 2;
    }
    g_verbose = getenv("USBEMU_VERBOSE") != NULL;
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
    build_desc();
    if (g_mode == M_R8152) r8152_init();
    else if (g_mode == M_AX) ax_init();

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");
    sa.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("bind");
        return 1;
    }
    listen(ls, 1);
    fprintf(stderr, "usbnet_emu: %s listening %d\n", argv[2], port);
    g_fd = accept(ls, NULL, NULL);
    if (g_fd < 0) {
        perror("accept");
        return 1;
    }
    fcntl(g_fd, F_SETFL, O_NONBLOCK);
    setsockopt(g_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    g_parser = usbredirparser_create();
    g_parser->log_func = on_log;
    g_parser->read_func = read_fn;
    g_parser->write_func = write_fn;
    g_parser->hello_func = on_hello;
    g_parser->set_configuration_func = on_set_config;
    g_parser->get_configuration_func = on_get_config;
    g_parser->set_alt_setting_func = on_set_alt;
    g_parser->get_alt_setting_func = on_get_alt;
    g_parser->reset_func = on_reset;
    g_parser->cancel_data_packet_func = on_cancel;
    g_parser->bulk_packet_func = on_bulk;
    g_parser->control_packet_func = on_control;
    g_parser->start_interrupt_receiving_func = on_int_start;
    g_parser->stop_interrupt_receiving_func = on_int_stop;
    uint32_t caps[USB_REDIR_CAPS_SIZE] = { 0 };
    usbredirparser_caps_set_cap(caps, usb_redir_cap_connect_device_version);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_ep_info_max_packet_size);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_32bits_bulk_length);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_64bits_ids);
    usbredirparser_init(g_parser, "usbnet_emu", caps, USB_REDIR_CAPS_SIZE,
                        usbredirparser_fl_usb_host);
    flush_usb();

    double last_intr = 0;
    for (;;) {
        if (usbredirparser_has_data_to_write(g_parser)) {
            if (usbredirparser_do_write(g_parser) < 0)
                break;
        }
        double t = now_ms();
        if (g_intr_on && !g_intr_sent && g_intr_due >= 0 && t >= g_intr_due) {
            send_intr_status();
            last_intr = t;
            (void)last_intr;
        }
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(g_fd, &rf);
        struct timeval tv = { 0, 2000 };
        int r = select(g_fd + 1, &rf, NULL, NULL, &tv);
        if (r > 0) {
            if (usbredirparser_do_read(g_parser) < 0)
                break;
        } else if (r < 0 && errno != EINTR) {
            break;
        }
    }
    return 0;
}
