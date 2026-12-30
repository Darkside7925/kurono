// btemu: a usb bluetooth dongle for qemu's usb-redir, backed by bluez's btdev,
// with a bredr hid peer (keyboard + mouse) made of btdev + bthost.
//
// usage: btemu PORT [options]   then qemu:
//   -chardev socket,id=bt,host=127.0.0.1,port=PORT
//   -device usb-redir,chardev=bt,bus=xhci.0
//   -intel  act as an Intel Bluetooth bootloader/operational dongle
//           (8087:0036, Gale Peak2 TLV version, secure send, bootup event)

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include <usbredirparser.h>

#include "lib/bluetooth.h"
#include "src/shared/mainloop.h"
#include "src/shared/timeout.h"
#include "emulator/btdev.h"
#include "emulator/bthost.h"

#define EP_INTR_IN  0x81
#define EP_BULK_IN  0x82
#define EP_BULK_OUT 0x02

#define QLEN 256

static struct usbredirparser *parser;
static int sock = -1;
static bool verbose;

struct pkt { uint8_t *data; int len; };
struct pq { struct pkt q[QLEN]; int head, tail; };
static struct pq evq, aclq;

// guest urbs waiting for data
struct wait { uint64_t id; bool used; int max; };
static struct wait bulk_wait[64];
static bool intr_on;
static uint64_t intr_id;

static struct btdev *dongle;
static bool intel_mode;
static uint16_t usb_vendor = 0x1209, usb_product = 0x0001, usb_bcd = 0x0100;
static bool ctl_hang_once;
static bool badcfg_mode;
static bool keyboard_mode;
static bool no_reports;
static int replug_ms;          // disconnect this long after connection, 0 = off
static unsigned replug_tmo, replug_back_tmo;
static bool replug_armed;
static int incoming_ms = -1;
static unsigned incoming_tmo;
static bool incoming_active;
static bool incoming_started;
static bool incoming_start(void *ud);

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void logf_(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	printf("btemu: ");
	vprintf(fmt, ap);
	printf("\n");
	fflush(stdout);
	va_end(ap);
}

static void flush_usb(void)
{
	while (usbredirparser_has_data_to_write(parser))
		if (usbredirparser_do_write(parser))
			break;
}

static void q_push(struct pq *q, const uint8_t *d, int len)
{
	int n = (q->tail + 1) % QLEN;
	if (n == q->head) {
		logf_("queue full, dropping %d bytes", len);
		return;
	}
	q->q[q->tail].data = malloc(len);
	memcpy(q->q[q->tail].data, d, len);
	q->q[q->tail].len = len;
	q->tail = n;
}

// bulk in requests are answered oldest first: qemu asserts otherwise
static int bulk_n;

static void bulk_drop(int i)
{
	memmove(&bulk_wait[i], &bulk_wait[i + 1], (--bulk_n - i) * sizeof(bulk_wait[0]));
}

static void pump_bulk_in(void)
{
	// hci events already queued go out first: the guest treats acl data
	// as unexpected while the event that allows it is still pending.
	if (evq.head != evq.tail)
		return;
	while (aclq.head != aclq.tail) {
		if (!bulk_n)
			return;
		struct pkt *p = &aclq.q[aclq.head];
		struct usb_redir_bulk_packet_header h = { 0 };
		h.endpoint = EP_BULK_IN;
		h.status = usb_redir_success;
		h.length = p->len & 0xffff;
		h.length_high = p->len >> 16;
		usbredirparser_send_bulk_packet(parser, bulk_wait[0].id, &h, p->data, p->len);
		free(p->data);
		aclq.head = (aclq.head + 1) % QLEN;
		bulk_drop(0);
		flush_usb();
	}
}

// interrupt in: the redirection protocol streams interrupt data once started
static void pump_intr(void)
{
	while (intr_on && evq.head != evq.tail) {
		struct pkt *p = &evq.q[evq.head];
		struct usb_redir_interrupt_packet_header h = { 0 };
		h.endpoint = EP_INTR_IN;
		h.status = usb_redir_success;
		h.length = p->len;
		usbredirparser_send_interrupt_packet(parser, intr_id++, &h,
							p->data, p->len);
		free(p->data);
		evq.head = (evq.head + 1) % QLEN;
		flush_usb();
	}
	if (intr_on && evq.head == evq.tail)
		pump_bulk_in();
}

/* ---- intel bluetooth bootloader + operational (tlv setup) ---- */

static bool intel_bootloader;   // the driver's INTEL_BOOTLOADER flag as we follow it
static bool intel_op;           // operational firmware booted
static unsigned intel_res_tmo, intel_boot_tmo;
static int intel_sec_bytes, intel_sec_cmds;

static void intel_send_event(const uint8_t *e, int n, bool bulk)
{
	if (bulk) {
		q_push(&aclq, e, n);
		pump_bulk_in();
		return;
	}
	// one usb packet each: btusb reassembles an event from them
	for (int off = 0; off < n; off += 16)
		q_push(&evq, e + off, n - off < 16 ? n - off : 16);
	if (n % 16 == 0)
		q_push(&evq, e, 0);
	pump_intr();
}

static void intel_cc(uint16_t op, const uint8_t *params, int plen, bool bulk)
{
	uint8_t e[256];
	if (plen > (int)sizeof(e) - 5)
		plen = sizeof(e) - 5;
	e[0] = 0x0e;
	e[1] = (uint8_t)(3 + plen);
	e[2] = 1;
	e[3] = (uint8_t)(op & 0xff);
	e[4] = (uint8_t)(op >> 8);
	if (plen)
		memcpy(e + 5, params, plen);
	intel_send_event(e, 5 + plen, bulk);
}

static void intel_vendor_evt(uint8_t sub, const uint8_t *body, int blen, bool bulk)
{
	uint8_t e[64];
	e[0] = 0xff;
	e[1] = (uint8_t)(1 + blen);
	e[2] = sub;
	if (blen)
		memcpy(e + 3, body, blen);
	intel_send_event(e, 3 + blen, bulk);
}

static bool intel_res_cb(void *ud)
{
	uint8_t r[4] = { 0x00, 0x09, 0xfc, 0x00 };
	intel_res_tmo = 0;
	// secure send result: result=0, opcode=0xfc09, status=0
	intel_vendor_evt(0x06, r, sizeof(r), true);
	logf_("intel: firmware download done (%d bytes, %d fragments)", intel_sec_bytes, intel_sec_cmds);
	return false;
}

static bool intel_boot_cb(void *ud)
{
	uint8_t b[6] = { 0 };
	intel_boot_tmo = 0;
	intel_vendor_evt(0x02, b, sizeof(b), true);
	logf_("intel: bootup event sent");
	return false;
}

static void tlv_u8(uint8_t *p, int *n, uint8_t type, uint8_t v)
{
	p[(*n)++] = type;
	p[(*n)++] = 1;
	p[(*n)++] = v;
}

static void tlv_u16(uint8_t *p, int *n, uint8_t type, uint16_t v)
{
	p[(*n)++] = type;
	p[(*n)++] = 2;
	p[(*n)++] = (uint8_t)(v & 0xff);
	p[(*n)++] = (uint8_t)(v >> 8);
}

static void tlv_u32(uint8_t *p, int *n, uint8_t type, uint32_t v)
{
	p[(*n)++] = type;
	p[(*n)++] = 4;
	p[(*n)++] = (uint8_t)(v & 0xff);
	p[(*n)++] = (uint8_t)((v >> 8) & 0xff);
	p[(*n)++] = (uint8_t)((v >> 16) & 0xff);
	p[(*n)++] = (uint8_t)((v >> 24) & 0xff);
}

static void tlv_bytes(uint8_t *p, int *n, uint8_t type, const uint8_t *b, int len)
{
	p[(*n)++] = type;
	p[(*n)++] = (uint8_t)len;
	memcpy(p + *n, b, len);
	*n += len;
}

// gale peak2 (be200) version TLV: cnvi/cnvr 0x910 step 2 -> ibt-0291-0291
static int intel_version(uint8_t *p, uint8_t img)
{
	static const uint8_t otp[6] = { 0x01, 0x00, 0x00, 0x00, 0x00, 0x02 };
	int n = 0;
	p[n++] = 0x00;
	tlv_u32(p, &n, 0x10, 0x02000910u);
	tlv_u32(p, &n, 0x11, 0x02000910u);
	tlv_u32(p, &n, 0x12, 0x00183700u);
	tlv_u32(p, &n, 0x13, 0x00183700u);
	tlv_u16(p, &n, 0x16, 0x0000);
	tlv_u8(p, &n, 0x1c, img);
	tlv_u16(p, &n, 0x1d, 0x0000);
	tlv_u8(p, &n, 0x1e, 0x00);
	tlv_u32(p, &n, 0x1f, 0x00000000u);
	tlv_u8(p, &n, 0x28, 0x00);
	tlv_u8(p, &n, 0x2a, 0x00);
	tlv_u8(p, &n, 0x2b, 0x00);
	tlv_u8(p, &n, 0x2c, 0x00);
	tlv_u8(p, &n, 0x2e, 0x00);
	tlv_u8(p, &n, 0x2f, 0x00);
	tlv_bytes(p, &n, 0x30, otp, sizeof(otp));
	tlv_u32(p, &n, 0x32, 0x12345678u);
	return n;
}

static bool intel_cmd(const uint8_t *d, int len)
{
	uint16_t op;
	int plen;
	const uint8_t *p;
	uint8_t st = 0;

	if (len < 3)
		return true;
	op = (uint16_t)(d[0] | (d[1] << 8));
	plen = d[2];
	p = d + 3;
	if (plen > len - 3)
		plen = len - 3;
	switch (op) {
	case 0xfc05: {
		uint8_t v[192];
		int n = intel_version(v, intel_op ? 0x03 : 0x01);
		bool bulk = intel_bootloader;
		intel_cc(op, v, n, bulk);
		if (!intel_op && !intel_bootloader) {
			intel_bootloader = true;   // driver sets INTEL_BOOTLOADER next
			logf_("intel: bootloader version TLV (%d bytes)", n);
		} else if (intel_op && intel_bootloader) {
			intel_bootloader = false;  // driver clears it after this reply
			logf_("intel: operational version TLV (%d bytes)", n);
		}
		return true;
	}
	case 0xfc09:
		intel_sec_bytes += plen > 0 ? plen - 1 : 0;
		intel_sec_cmds++;
		intel_cc(op, &st, 1, true);
		if (intel_res_tmo)
			timeout_remove(intel_res_tmo);
		intel_res_tmo = timeout_add(30, intel_res_cb, NULL, NULL);
		return true;
	case 0xfc01: {
		uint32_t boot = plen >= 8 ? (uint32_t)(p[4] | (p[5] << 8) | (p[6] << 16) | (p[7] << 24)) : 0;
		// btusb injects the command complete for the reset itself
		intel_op = true;
		logf_("intel: reset to operational, boot addr 0x%08x", boot);
		if (intel_boot_tmo)
			timeout_remove(intel_boot_tmo);
		intel_boot_tmo = timeout_add(40, intel_boot_cb, NULL, NULL);
		return true;
	}
	case 0xfc86: {
		uint8_t uc[9] = { 0 };
		intel_cc(op, uc, sizeof(uc), intel_bootloader);
		return true;
	}
	case 0xfc0a:
	case 0xfc8b:
	case 0xfc52:
	case 0xfcb3:
		intel_cc(op, &st, 1, intel_bootloader);
		return true;
	default:
		if (intel_bootloader) {
			st = 1;
			intel_cc(op, &st, 1, true);
			return true;
		}
		if (op >= 0xfc00) {
			st = 1;
			intel_cc(op, &st, 1, false);
			return true;
		}
		return false;
	}
}

// controller -> host: h4 packets out of btdev
static void dongle_send(const struct iovec *iov, int iovlen, void *user_data)
{
	uint8_t buf[2048];
	int len = 0;
	for (int i = 0; i < iovlen; i++) {
		if (len + (int)iov[i].iov_len > (int)sizeof(buf))
			return;
		memcpy(buf + len, iov[i].iov_base, iov[i].iov_len);
		len += iov[i].iov_len;
	}
	if (len < 1)
		return;
	if (verbose)
		logf_("ctrl->host type %02x len %d %02x %02x %02x", buf[0], len - 1,
		      len > 1 ? buf[1] : 0, len > 2 ? buf[2] : 0, len > 3 ? buf[3] : 0);
	if (buf[0] == 0x04) {
		// one usb packet each: btusb reassembles an event from them
		for (int off = 1; off < len; off += 16)
			q_push(&evq, buf + off, len - off < 16 ? len - off : 16);
		// an event of a whole number of packets ends with an empty one
		if ((len - 1) % 16 == 0)
			q_push(&evq, buf, 0);
		pump_intr();
	} else if (buf[0] == 0x02) {
		q_push(&aclq, buf + 1, len - 1);
		pump_bulk_in();
	}
}

static void peer_link_lost(void);

static void host_packet(uint8_t type, const uint8_t *data, int len)
{
	uint8_t buf[2048];
	if (type == 0x01 && len >= 4 && data[0] == 0x1a && data[1] == 0x0c) {
		logf_("guest write scan enable %u", data[3]);
		if (incoming_ms >= 0 && !incoming_started && (data[3] & 0x02) && !incoming_tmo)
			incoming_tmo = timeout_add(incoming_ms > 0 ? (unsigned)incoming_ms : 500,
						   incoming_start, NULL, NULL);
	}
	if (intel_mode && type == 0x01 && len >= 3 && intel_cmd(data, len))
		return;
	if (intel_mode && type == 0x02 && intel_bootloader && len >= 3 &&
	    data[0] == 0x09 && data[1] == 0xfc && intel_cmd(data, len))
		return;
	if (len + 1 > (int)sizeof(buf))
		return;
	buf[0] = type;
	memcpy(buf + 1, data, len);
	if (verbose)
		logf_("host->ctrl type %02x len %d %02x %02x %02x", type, len,
		      len > 0 ? data[0] : 0, len > 1 ? data[1] : 0, len > 2 ? data[2] : 0);
	if (type == 0x01 && len >= 2 && data[0] == 0x03 && data[1] == 0x0c)
		peer_link_lost();   // clear stale data before the reset reply
	btdev_receive_h4(dongle, buf, len + 1);
}

/* ---- usb descriptors ---- */

static uint8_t dev_desc[18] = {
	18, 1, 0x00, 0x02, 0xe0, 0x01, 0x01, 64,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1
};

static const uint8_t cfg_desc[] = {
	9, 2, 39, 0, 1, 1, 0, 0xe0, 50,
	9, 4, 0, 0, 3, 0xe0, 1, 1, 0,
	7, 5, EP_INTR_IN, 3, 16, 0, 1,
	7, 5, EP_BULK_IN, 2, 64, 0, 0,
	7, 5, EP_BULK_OUT, 2, 64, 0, 0,
};
static uint8_t cfg_cur[128];
static int cfg_cur_len;

static void build_badcfg(void)
{
	static const uint8_t bad[] = {
		9, 2, 0, 0, 2, 1, 0, 0xe0, 50,
		9, 4, 0, 0, 3, 0xe0, 1, 1, 0,
		7, 5, EP_INTR_IN, 3, 16, 0, 1,
		7, 5, EP_BULK_IN, 2, 64, 0, 0,
		7, 5, EP_BULK_OUT, 2, 64, 0, 0,
		9, 4, 1, 0, 5, 0xff, 0, 0, 0,
		7, 5, 0x00, 3, 16, 0, 1,       // endpoint number 0
		7, 5, 0x80, 3, 0, 0, 1,        // number 0 in, mps 0
		7, 5, 0x82, 2, 0, 64, 0,       // duplicate dci of bulk in
		7, 5, 0x84, 3, 16, 0, 1,       // valid-looking extra
		3, 5, 0x85, 0,                 // short endpoint descriptor
	};
	int n = sizeof(bad);
	memcpy(cfg_cur, bad, n);
	cfg_cur[2] = (uint8_t)n;
	cfg_cur[3] = (uint8_t)(n >> 8);
	cfg_cur_len = n;
}

static void ctrl_reply(uint64_t id, const struct usb_redir_control_packet_header *in,
		       uint8_t status, const uint8_t *data, int len)
{
	struct usb_redir_control_packet_header h = *in;
	h.status = status;
	h.length = len;
	usbredirparser_send_control_packet(parser, id, &h, (uint8_t *)data, len);
	flush_usb();
}

static void on_control(void *priv, uint64_t id,
		       struct usb_redir_control_packet_header *h,
		       uint8_t *data, int data_len)
{
	int want = h->length;
	if (ctl_hang_once && (h->requesttype & 0x60) == 0x20) {
		ctl_hang_once = false;
		logf_("ctlhang: dropping one control request");
		usbredirparser_free_packet_data(parser, data);
		return;
	}
	if (verbose)
		logf_("control rt=%02x req=%02x val=%04x idx=%04x len=%d",
		      h->requesttype, h->request, h->value, h->index, want);
	if (h->requesttype == 0x80 && h->request == 0x06) {
		const uint8_t *d = NULL;
		int len = 0;
		uint8_t str[64];
		int type = h->value >> 8, idx = h->value & 0xff;
		if (type == 1) { d = dev_desc; len = sizeof(dev_desc); }
		else if (type == 2) { d = cfg_cur; len = cfg_cur_len; }
		else if (type == 3) {
			static const char *s[] = { "", "Kurono test", "btemu dongle", "0001" };
			if (intel_mode && idx == 2) s[2] = "Intel Bluetooth";
			if (idx == 0) {
				str[0] = 4; str[1] = 3; str[2] = 9; str[3] = 4;
				len = 4;
			} else if (idx < 4) {
				int n = strlen(s[idx]);
				str[0] = 2 + n * 2; str[1] = 3;
				for (int i = 0; i < n; i++) { str[2 + i * 2] = s[idx][i]; str[3 + i * 2] = 0; }
				len = str[0];
			}
			d = len ? str : NULL;
		}
		if (!d) { ctrl_reply(id, h, usb_redir_stall, NULL, 0); goto out; }
		if (len > want) len = want;
		ctrl_reply(id, h, usb_redir_success, d, len);
		goto out;
	}
	if ((h->requesttype & 0x60) == 0x20) {
		// hci command: class request to the device
		ctrl_reply(id, h, usb_redir_success, NULL, 0);
		host_packet(0x01, data, data_len);
		goto out;
	}
	if (h->requesttype == 0x80 && h->request == 0x00) {
		uint8_t st[2] = { 0, 0 };
		ctrl_reply(id, h, usb_redir_success, st, 2);
		goto out;
	}
	if (h->request == 0x01 || h->request == 0x09 || h->request == 0x0b) {
		ctrl_reply(id, h, usb_redir_success, NULL, 0);
		goto out;
	}
	ctrl_reply(id, h, usb_redir_stall, NULL, 0);
out:
	usbredirparser_free_packet_data(parser, data);
}

static void on_bulk(void *priv, uint64_t id,
		    struct usb_redir_bulk_packet_header *h,
		    uint8_t *data, int data_len)
{
	if (h->endpoint == EP_BULK_OUT) {
		struct usb_redir_bulk_packet_header r = *h;
		r.status = usb_redir_success;
		usbredirparser_send_bulk_packet(parser, id, &r, NULL, 0);
		flush_usb();
		host_packet(0x02, data, data_len);
	} else if (h->endpoint == EP_BULK_IN) {
		if (bulk_n < 64) {
			bulk_wait[bulk_n].id = id;
			bulk_wait[bulk_n++].max = h->length;
		}
		pump_bulk_in();
	}
	usbredirparser_free_packet_data(parser, data);
}

static void on_int_start(void *priv, uint64_t id,
			 struct usb_redir_start_interrupt_receiving_header *h)
{
	struct usb_redir_interrupt_receiving_status_header st = { usb_redir_success, h->endpoint };
	intr_on = true;
	usbredirparser_send_interrupt_receiving_status(parser, id, &st);
	flush_usb();
	pump_intr();
}

static void on_int_stop(void *priv, uint64_t id,
			struct usb_redir_stop_interrupt_receiving_header *h)
{
	struct usb_redir_interrupt_receiving_status_header st = { usb_redir_success, h->endpoint };
	intr_on = false;
	usbredirparser_send_interrupt_receiving_status(parser, id, &st);
	flush_usb();
}

static void send_ep_info(void)
{
	struct usb_redir_ep_info_header e;
	memset(&e, 0, sizeof(e));
	for (int i = 0; i < 32; i++)
		e.type[i] = usb_redir_type_invalid;
	e.type[0] = e.type[16] = usb_redir_type_control;
	e.max_packet_size[0] = e.max_packet_size[16] = 64;
	// index: out 0..15, in 16..31
	e.type[16 + 1] = usb_redir_type_interrupt;
	e.interval[16 + 1] = 1;
	e.max_packet_size[16 + 1] = 16;
	e.type[16 + 2] = usb_redir_type_bulk;
	e.max_packet_size[16 + 2] = 64;
	e.type[2] = usb_redir_type_bulk;
	e.max_packet_size[2] = 64;
	usbredirparser_send_ep_info(parser, &e);
}

static void send_if_info(void)
{
	struct usb_redir_interface_info_header i;
	memset(&i, 0, sizeof(i));
	i.interface_count = 1;
	i.interface_class[0] = 0xe0;
	i.interface_subclass[0] = 1;
	i.interface_protocol[0] = 1;
	usbredirparser_send_interface_info(parser, &i);
}

static void on_set_config(void *priv, uint64_t id,
			  struct usb_redir_set_configuration_header *h)
{
	struct usb_redir_configuration_status_header s = { usb_redir_success, h->configuration };
	send_ep_info();
	send_if_info();
	usbredirparser_send_configuration_status(parser, id, &s);
	flush_usb();
}

static void on_get_config(void *priv, uint64_t id)
{
	struct usb_redir_configuration_status_header s = { usb_redir_success, 1 };
	usbredirparser_send_configuration_status(parser, id, &s);
	flush_usb();
}

static void on_set_alt(void *priv, uint64_t id,
		       struct usb_redir_set_alt_setting_header *h)
{
	struct usb_redir_alt_setting_status_header s = { usb_redir_success, h->interface, h->alt };
	usbredirparser_send_alt_setting_status(parser, id, &s);
	flush_usb();
}

static void on_reset(void *priv)
{
	intr_on = false;
	bulk_n = 0;
}

static void on_cancel(void *priv, uint64_t id)
{
	for (int i = 0; i < bulk_n; i++)
		if (bulk_wait[i].id == id) {
			bulk_drop(i);
			return;
		}
}

static void on_hello(void *priv, struct usb_redir_hello_header *h)
{
	struct usb_redir_device_connect_header d = {
		usb_redir_speed_full, 0xe0, 0x01, 0x01, usb_vendor, usb_product, usb_bcd
	};
	logf_("guest connected (%s)", h->version);
	send_ep_info();
	send_if_info();
	usbredirparser_send_device_connect(parser, &d);
	flush_usb();
}

static void on_log(void *priv, int level, const char *msg)
{
	if (level <= usbredirparser_warning)
		logf_("usbredir: %s", msg);
}

static int rd(void *priv, uint8_t *data, int count)
{
	int r = read(sock, data, count);
	if (r < 0)
		return (errno == EAGAIN) ? 0 : -1;
	if (r == 0)
		return -1;
	return r;
}

static int wr(void *priv, uint8_t *data, int count)
{
	int r = write(sock, data, count);
	if (r < 0)
		return (errno == EAGAIN) ? 0 : -1;
	return r;
}

static void sock_cb(int fd, uint32_t events, void *ud)
{
	if (events & (EPOLLHUP | EPOLLERR)) {
		logf_("guest gone");
		mainloop_quit();
		return;
	}
	int r = usbredirparser_do_read(parser);
	if (r) {
		logf_("parser read %d", r);
		mainloop_quit();
		return;
	}
	flush_usb();
}

/* ---- the hid peer: keyboard + mouse on bredr ---- */

static struct btdev *peer_dev;
static struct bthost *peer_host;
static uint16_t peer_handle, ctrl_cid, intr_cid;
static int report_count;
static unsigned report_tmo;
static const char *peer_mode = "ssp";
static bool le_mode;
static bool le_legacy;
static const uint8_t le_adv[] = {
	0x02, 0x01, 0x06,
	0x03, 0x03, 0x12, 0x18,
	0x0d, 0x09, 'K','u','r','o','n','o',' ','L','E',' ','H','I','D'
};
static bool le_kbd_on, le_mouse_on;
static int bad_att;
static uint16_t le_kbd_handle, le_mouse_handle;
static uint8_t le_cccd[8];    // cccd state per report handle index
static int sleep_ms, wake_ms, sleep_cycles, sleep_disconnects;
static unsigned sleep_tmo, wake_tmo;
static void sleep_arm(void);

// delivered from the main loop, in order: the controller answers at once, and
// bthost counts its command credit after sending
struct air_pkt { struct air_pkt *next; int len; uint8_t d[2048]; };
static struct air_pkt *air_head, **air_tail = &air_head;

static bool air_deliver(void *ud)
{
	// only what is queued now, so the usb side gets its turn in between
	struct air_pkt *a = air_head;
	air_head = NULL;
	air_tail = &air_head;
	while (a) {
		struct air_pkt *n = a->next;
		btdev_receive_h4(peer_dev, a->d, a->len);
		free(a);
		a = n;
	}
	return false;
}

static bool air_deliver_one(void *ud)
{
	struct air_pkt *a = ud;

	btdev_receive_h4(peer_dev, a->d, a->len);
	free(a);
	return false;
}

static void peer_to_air(const struct iovec *iov, int iovlen, void *ud)
{
	struct air_pkt *a = calloc(1, sizeof(*a));
	for (int i = 0; i < iovlen; i++) {
		if (a->len + (int)iov[i].iov_len > (int)sizeof(a->d))
			break;
		memcpy(a->d + a->len, iov[i].iov_base, iov[i].iov_len);
		a->len += iov[i].iov_len;
	}
	// the controller would only deliver signing info after the link is
	// encrypted; the emulated air link has no such gate.
	if (a->len >= 10 && a->d[0] == 0x02) {
		uint16_t l2 = (uint16_t)(a->d[5] | (a->d[6] << 8));
		uint16_t cid = (uint16_t)(a->d[7] | (a->d[8] << 8));
		if (cid == 0x0006 && l2 >= 1 &&
		    (a->d[9] >= 0x06 && a->d[9] <= 0x0a)) {
			timeout_add(50, air_deliver_one, a, NULL);
			return;
		}
	}
	if (!air_head)
		timeout_add(1, air_deliver, NULL, NULL);
	*air_tail = a;
	air_tail = &a->next;
}

static void air_to_peer(const struct iovec *iov, int iovlen, void *ud)
{
	uint8_t buf[2048];
	int len = 0;
	for (int i = 0; i < iovlen; i++) {
		if (len + (int)iov[i].iov_len > (int)sizeof(buf))
			return;
		memcpy(buf + len, iov[i].iov_base, iov[i].iov_len);
		len += iov[i].iov_len;
	}
	bthost_receive_h4(peer_host, buf, len);
}

static bool report_cb(void *ud)
{
	// hidp data input: 0xa1, then a boot protocol style report
	int n = report_count++;
	if (no_reports)
		return true;
	if (le_mode) {
		uint8_t kbd[] = { 0x1b, 0, 0, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };
		uint8_t mouse[] = { 0x1b, 0, 0, 0x02, 0, 12, 8, 0 };
		if (n % 4 == 0)
			kbd[7] = 0x04;		// report id 1, mods, reserved, key a
		if (n % 4 == 0 || n % 4 == 1) {
			if (!le_kbd_on || !le_kbd_handle)
				return true;
			kbd[1] = le_kbd_handle & 0xff; kbd[2] = le_kbd_handle >> 8;
			bthost_send_cid(peer_host, peer_handle, 4, kbd, sizeof(kbd));
		} else {
			if (!le_mouse_on || !le_mouse_handle)
				return true;
			mouse[1] = le_mouse_handle & 0xff; mouse[2] = le_mouse_handle >> 8;
			bthost_send_cid(peer_host, peer_handle, 4, mouse, sizeof(mouse));
		}
		if (n < 3 || n % 50 == 0)
			logf_("sent le report %d", n);
		return true;
	}
	if (!intr_cid)
		return false;
	uint8_t kbd[] = { 0xa1, 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };
	uint8_t mouse[] = { 0xa1, 0x02, 0, 12, 8, 0 };
	if (n % 4 == 0)
		kbd[4] = 0x04;		// 'a' down
	if (n % 4 == 0 || n % 4 == 1)
		bthost_send_cid(peer_host, peer_handle, intr_cid, kbd, sizeof(kbd));
	else
		bthost_send_cid(peer_host, peer_handle, intr_cid, mouse, sizeof(mouse));
	if (n < 3 || n % 50 == 0)
		logf_("sent report %d", n);
	return true;
}

static void on_intr_up(uint16_t handle, uint16_t cid, void *ud)
{
	peer_handle = handle;
	intr_cid = cid;
	logf_("peer: interrupt channel up cid=0x%04x", cid);
	if (!report_tmo)
		report_tmo = timeout_add(100, report_cb, NULL, NULL);
}

static void on_intr_down(void *ud)
{
	logf_("peer: interrupt channel closed");
	intr_cid = 0;
	if (report_tmo) {
		timeout_remove(report_tmo);
		report_tmo = 0;
	}
}

static void on_ctrl_up(uint16_t handle, uint16_t cid, void *ud)
{
	ctrl_cid = cid;
	logf_("peer: control channel up cid=0x%04x", cid);
}

static void on_ctrl_down(void *ud)
{
	logf_("peer: control channel closed");
}

/* sdp: one hid record, the descriptor matches the reports above */
static const uint8_t hid_desc[] = {
	0x05,0x01, 0x09,0x06, 0xa1,0x01, 0x85,0x01,
	0x05,0x07, 0x19,0xe0, 0x29,0xe7, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x08, 0x81,0x02,
	0x75,0x08, 0x95,0x01, 0x81,0x03,
	0x19,0x00, 0x29,0x65, 0x15,0x00, 0x25,0x65, 0x75,0x08, 0x95,0x06, 0x81,0x00, 0xc0,
	0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x85,0x02, 0x09,0x01, 0xa1,0x00,
	0x05,0x09, 0x19,0x01, 0x29,0x03, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x03, 0x81,0x02,
	0x75,0x05, 0x95,0x01, 0x81,0x03,
	0x05,0x01, 0x09,0x30, 0x09,0x31, 0x09,0x38, 0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x03, 0x81,0x06,
	0xc0, 0xc0,
};

/* ---- LE hogp gatt server ---- */

#define AH_SVC     1
#define AH_INFO_D  2
#define AH_INFO_V  3
#define AH_MAP_D   4
#define AH_MAP_V   5
#define AH_KBD_D   6
#define AH_KBD_V   7
#define AH_KBD_R   8
#define AH_KBD_C   9
#define AH_MOUSE_D 10
#define AH_MOUSE_V 11
#define AH_MOUSE_R 12
#define AH_MOUSE_C 13

static const uint8_t hid_info_val[4] = { 0x11, 0x01, 0x00, 0x02 };
static uint8_t le_cccd_val[2][2] = { { 0, 0 }, { 0, 0 } };

static int le_att_uuid16(uint16_t h, uint16_t *uuid, uint8_t *val, int vmax)
{
	// the value of a gatt attribute by handle
	switch (h) {
	case AH_SVC: return 0;
	case AH_INFO_D: *uuid = 0x2a4a; return 0;
	case AH_MAP_D: *uuid = 0x2a4b; return 0;
	case AH_KBD_D: *uuid = 0x2a4d; return 0;
	case AH_MOUSE_D: *uuid = 0x2a4d; return 0;
	}
	return -1;
}

static int le_att_value(int h, uint8_t *val, int vmax)
{
	// value bytes of one attribute
	switch (h) {
	case AH_SVC: if (vmax < 2) return 0; val[0]=0x12; val[1]=0x18; return 2;
	case AH_INFO_D: if (vmax < 5) return 0; val[0]=0x02; val[1]=AH_INFO_V&0xff; val[2]=AH_INFO_V>>8; val[3]=0x4a; val[4]=0x2a; return 5;
	case AH_INFO_V: if (vmax < 4) return 0; memcpy(val, hid_info_val, 4); return 4;
	case AH_MAP_D: if (vmax < 5) return 0; val[0]=0x02; val[1]=AH_MAP_V&0xff; val[2]=AH_MAP_V>>8; val[3]=0x4b; val[4]=0x2a; return 5;
	case AH_MAP_V: { int n = sizeof(hid_desc) < vmax ? sizeof(hid_desc) : vmax; memcpy(val, hid_desc, n); return n; }
	case AH_KBD_D: if (vmax < 5) return 0; val[0]=0x12; val[1]=AH_KBD_V&0xff; val[2]=AH_KBD_V>>8; val[3]=0x4d; val[4]=0x2a; return 5;
	case AH_KBD_V: if (vmax < 9) return 0; memset(val, 0, 9); val[0]=0x01; return 9;
	case AH_KBD_R: if (vmax < 2) return 0; val[0]=0x01; val[1]=0x01; return 2;
	case AH_KBD_C: if (vmax < 2) return 0; memcpy(val, le_cccd_val[0], 2); return 2;
	case AH_MOUSE_D: if (vmax < 5) return 0; val[0]=0x12; val[1]=AH_MOUSE_V&0xff; val[2]=AH_MOUSE_V>>8; val[3]=0x4d; val[4]=0x2a; return 5;
	case AH_MOUSE_V: if (vmax < 5) return 0; memset(val, 0, 5); val[0]=0x02; return 5;
	case AH_MOUSE_R: if (vmax < 2) return 0; val[0]=0x02; val[1]=0x01; return 2;
	case AH_MOUSE_C: if (vmax < 2) return 0; memcpy(val, le_cccd_val[1], 2); return 2;
	}
	return -1;
}

static int le_attr_type(int h)
{
	switch (h) {
	case AH_SVC: return 0x2800;
	case AH_INFO_D: case AH_MAP_D: case AH_KBD_D: case AH_MOUSE_D: return 0x2803;
	case AH_KBD_C: case AH_MOUSE_C: return 0x2902;
	case AH_KBD_R: case AH_MOUSE_R: return 0x2908;
	}
	return -1;
}

static void le_att_send(const uint8_t *b, int n)
{
	if (peer_handle)
		bthost_send_cid(peer_host, peer_handle, 4, b, n);
}

static void le_att_error(uint8_t op, uint16_t h, uint8_t err)
{
	uint8_t r[5] = { 0x01, op, h & 0xff, h >> 8, err };
	le_att_send(r, sizeof(r));
}

static void le_att_req(const uint8_t *d, int n)
{
	uint8_t r[256];
	if (n < 1)
		return;
	uint8_t op = d[0];
	if (op == 0x02 && n >= 3) {		// exchange mtu
		uint16_t m = d[1] | (d[2] << 8);
		if (m > 185) m = 185;
		r[0] = 0x03; r[1] = m & 0xff; r[2] = m >> 8;
		le_att_send(r, 3);
		return;
	}
	if (op == 0x08 && n >= 7) {		// read by type
		if (bad_att == 1) { uint8_t b[2] = { 0x09, 0 }; le_att_send(b, 2); return; }
		if (bad_att == 2) { uint8_t b[4] = { 0x09, 2, 0x01, 0x00 }; le_att_send(b, 4); return; }
		uint16_t s = d[1] | (d[2] << 8), e = d[3] | (d[4] << 8);
		uint16_t type = d[5] | (d[6] << 8);
		int p = 2, cnt = 0, elen = -1;
		for (uint16_t h = s; h <= e && h <= 0xffff; h++) {
			int t = le_attr_type((int)h);
			if (t < 0) continue;
			if (t != type) continue;
			uint8_t val[128];
			int vn = le_att_value((int)h, val, sizeof(val));
			if (vn < 0) continue;
			if (elen < 0) elen = vn + 2;
			if (vn + 2 != elen || p + 2 + vn > 250) break;
			r[p++] = h & 0xff; r[p++] = h >> 8;
			memcpy(r + p, val, vn); p += vn;
			cnt++;
		}
		if (!cnt) { le_att_error(op, s, 0x0a); return; }
		r[0] = 0x09; r[1] = elen;
		le_att_send(r, p);
		return;
	}
	if (op == 0x0a && n >= 3) {		// read
		uint16_t h = d[1] | (d[2] << 8);
		if (h >= AH_INFO_D && h <= AH_MOUSE_C) {
			uint8_t val[128];
			int vn = le_att_value(h, val, sizeof(val));
			if (vn >= 0) { r[0] = 0x0b; memcpy(r + 1, val, vn); le_att_send(r, 1 + vn); return; }
		}
		le_att_error(op, h, 0x0a);
		return;
	}
	if ((op == 0x12 || op == 0x52) && n >= 3) {	// write req / cmd
		uint16_t h = d[1] | (d[2] << 8);
		if (h == AH_KBD_C && n >= 5) {
			le_cccd_val[0][0] = d[3]; le_cccd_val[0][1] = d[4];
			le_kbd_on = d[3] & 1;
			le_kbd_handle = AH_KBD_V;
			if (le_kbd_on && !report_tmo)
				report_tmo = timeout_add(100, report_cb, NULL, NULL);
		} else if (h == AH_MOUSE_C && n >= 5) {
			le_cccd_val[1][0] = d[3]; le_cccd_val[1][1] = d[4];
			le_mouse_on = d[3] & 1;
			le_mouse_handle = AH_MOUSE_V;
			if (le_mouse_on && !report_tmo)
				report_tmo = timeout_add(100, report_cb, NULL, NULL);
		} else {
			if (op == 0x12) le_att_error(op, h, 0x03);
			return;
		}
		if (op == 0x12) { r[0] = 0x13; le_att_send(r, 1); }
		logf_("peer: le cccd kbd %d mouse %d", le_kbd_on, le_mouse_on);
		sleep_arm();
		return;
	}
	if (op == 0x04 && n >= 5) {		// find information
		uint16_t s = d[1] | (d[2] << 8), e = d[3] | (d[4] << 8);
		int p = 2;
		for (uint16_t h = s; h <= e && h <= 0xffff && p + 4 <= 250; h++) {
			int t = le_attr_type((int)h);
			if (t < 0x2800 || t > 0xffff) continue;
			r[p++] = h & 0xff; r[p++] = h >> 8;
			r[p++] = t & 0xff; r[p++] = t >> 8;
		}
		if (p == 2) { le_att_error(op, s, 0x0a); return; }
		r[0] = 0x05; r[1] = 1; le_att_send(r, p);
		return;
	}
	if (op & 0x40) return;   // command: no error response
	le_att_error(op, 0, 0x06);
}

static void le_att_cb(const void *data, uint16_t len, void *ud)
{
	le_att_req(data, len);
}

static void sdp_data(const void *data, uint16_t len, void *ud)
{
	uint16_t cid = (uintptr_t)ud;
	const uint8_t *q = data;
	uint8_t r[512], *p;
	const int d = sizeof(hid_desc);

	if (len < 5 || q[0] != 0x06)
		return;
	p = r + 7;
	// lists { record { 0x0206, seq { seq { uint8 0x22, text desc } } } }
	*p++ = 0x35; *p++ = d + 13;
	*p++ = 0x35; *p++ = d + 11;
	*p++ = 0x09; *p++ = 0x02; *p++ = 0x06;
	*p++ = 0x35; *p++ = d + 6;
	*p++ = 0x35; *p++ = d + 4;
	*p++ = 0x08; *p++ = 0x22;
	*p++ = 0x25; *p++ = d;
	memcpy(p, hid_desc, d);
	p += d;
	int n = p - (r + 7);
	*p++ = 0;	// no continuation
	r[0] = 0x07;
	r[1] = q[1];
	r[2] = q[2];
	r[3] = (n + 3) >> 8;
	r[4] = n + 3;
	r[5] = n >> 8;
	r[6] = n;
	bthost_send_cid(peer_host, peer_handle, cid, r, p - r);
	logf_("peer: sdp answered");
}

static void on_sdp_up(uint16_t handle, uint16_t cid, void *ud)
{
	peer_handle = handle;
	bthost_add_cid_hook(peer_host, handle, cid, sdp_data, (void *)(uintptr_t)cid);
}

static void replug_maybe_arm(void);

static bool incoming_start(void *ud)
{
	const uint8_t *a = btdev_get_bdaddr(dongle);
	incoming_tmo = 0;
	incoming_active = true;
	incoming_started = true;
	logf_("incoming: connecting to guest %02X:%02X:%02X:%02X:%02X:%02X scan=%u",
	      a[5], a[4], a[3], a[2], a[1], a[0], btdev_get_scan_enable(dongle));
	bthost_hci_connect(peer_host, a, BDADDR_BREDR);
	return false;
}

static void on_new_conn(uint16_t handle, void *ud)
{
	peer_handle = handle;
	if (le_mode) {
		bthost_add_cid_hook(peer_host, handle, 4, le_att_cb, NULL);
		logf_("peer: le connected handle=%u", handle);
	} else {
		logf_("peer: acl connected handle=%u", handle);
	}
	replug_maybe_arm();
	if (incoming_active) {
		incoming_active = false;
		logf_("incoming: requesting auth on handle=%u", handle);
		bthost_request_auth(peer_host, handle);
	}
}

static void clear_data_queues(void)
{
	while (evq.head != evq.tail) { free(evq.q[evq.head].data); evq.head = (evq.head + 1) % QLEN; }
	while (aclq.head != aclq.tail) { free(aclq.q[aclq.head].data); aclq.head = (aclq.head + 1) % QLEN; }
}

static void clear_queues(void)
{
	clear_data_queues();
	bulk_n = 0;
}

static void peer_link_lost(void)
{
	clear_data_queues();
	if (report_tmo) { timeout_remove(report_tmo); report_tmo = 0; }
	intr_cid = 0;
	le_kbd_on = le_mouse_on = false;
	le_kbd_handle = le_mouse_handle = 0;
	while (air_head) {
		struct air_pkt *a = air_head;
		air_head = a->next;
		free(a);
	}
	air_tail = &air_head;
	uint16_t h = peer_handle;
	peer_handle = 0;
	if (!peer_host || !h)
		return;
	uint8_t evt[7] = { 0x04, 0x05, 4, 0, (uint8_t)h, (uint8_t)(h >> 8), 0x13 };
	bthost_receive_h4(peer_host, evt, sizeof(evt));
}

static bool replug_disconnect(void *ud);
static bool replug_connect(void *ud)
{
	replug_back_tmo = 0;
	if (!parser)
		return false;
	struct usb_redir_device_connect_header d = {
		usb_redir_speed_full, 0xe0, 0x01, 0x01, usb_vendor, usb_product, usb_bcd
	};
	send_ep_info();
	send_if_info();
	usbredirparser_send_device_connect(parser, &d);
	flush_usb();
	if (le_mode) {
		bthost_set_ext_adv_params(peer_host);
		bthost_set_ext_adv_data(peer_host, le_adv, sizeof(le_adv));
		bthost_set_ext_adv_enable(peer_host, 1);
	}
	logf_("replug: device connected again");
	return false;
}

static bool replug_disconnect(void *ud)
{
	replug_tmo = 0;
	if (!parser)
		return false;
	logf_("replug: disconnecting device");
	if (peer_handle)
		bthost_hci_disconnect(peer_host, peer_handle, 0x13);
	usbredirparser_send_device_disconnect(parser);
	flush_usb();
	intr_on = false;
	bulk_n = 0;
	if (report_tmo) {
		timeout_remove(report_tmo);
		report_tmo = 0;
	}
	intel_op = false;
	intel_bootloader = false;
	clear_queues();
	if (replug_back_tmo)
		timeout_remove(replug_back_tmo);
	replug_back_tmo = timeout_add(3500, replug_connect, NULL, NULL);
	return false;
}

static void replug_arm(int ms)
{
	replug_ms = ms;
}

static void replug_maybe_arm(void)
{
	if (replug_ms <= 0 || replug_armed)
		return;
	replug_armed = true;
	if (replug_tmo)
		timeout_remove(replug_tmo);
	replug_tmo = timeout_add((unsigned)replug_ms, replug_disconnect, NULL, NULL);
}

static bool peer_wake_cb(void *ud)
{
	(void)ud;
	wake_tmo = 0;
	logf_("peer: waking");
	bthost_set_ext_adv_params(peer_host);
	bthost_set_ext_adv_data(peer_host, le_adv, sizeof(le_adv));
	bthost_set_ext_adv_enable(peer_host, 1);
	return false;
}

static bool peer_sleep_cb(void *ud)
{
	(void)ud;
	sleep_tmo = 0;
	if (sleep_cycles > 0 && sleep_disconnects >= sleep_cycles)
		return false;
	logf_("peer: sleeping (disconnect %d)", sleep_disconnects + 1);
	if (report_tmo) { timeout_remove(report_tmo); report_tmo = 0; }
	le_kbd_on = le_mouse_on = false;
	le_kbd_handle = le_mouse_handle = 0;
	if (peer_handle)
		bthost_hci_disconnect(peer_host, peer_handle, 0x13);
	peer_handle = 0;
	bthost_set_ext_adv_enable(peer_host, 0);
	sleep_disconnects++;
	if (wake_ms > 0) {
		if (wake_tmo) timeout_remove(wake_tmo);
		wake_tmo = timeout_add((unsigned)wake_ms, peer_wake_cb, NULL, NULL);
	}
	return false;
}

static void sleep_arm(void)
{
	if (le_mode && sleep_ms > 0 && !sleep_tmo && le_kbd_on && le_mouse_on &&
	    (sleep_cycles <= 0 || sleep_disconnects < sleep_cycles))
		sleep_tmo = timeout_add((unsigned)sleep_ms, peer_sleep_cb, NULL, NULL);
}

static void peer_ready(void)
{
	static const uint8_t pin[] = "0000";
	if (le_mode) {
		bthost_set_sc_support(peer_host, !le_legacy);
		if (le_legacy) {
			bthost_set_io_capability(peer_host, 0x03);
			bthost_set_auth_req(peer_host, 0x01);
		} else if (keyboard_mode) {
			bthost_set_io_capability(peer_host, 0x02);
			bthost_set_auth_req(peer_host, 0x05);
		} else {
			bthost_set_io_capability(peer_host, 0x03);
			bthost_set_auth_req(peer_host, 0x01);
		}
		bthost_set_connect_cb(peer_host, on_new_conn, NULL);
		bthost_set_ext_adv_params(peer_host);
		bthost_set_ext_adv_data(peer_host, le_adv, sizeof(le_adv));
		bthost_set_ext_adv_enable(peer_host, 1);
		logf_("peer: ready (le hogp), advertising");
		return;
	}
	bthost_set_pin_code(peer_host, pin, 4);
	if (!strcmp(peer_mode, "legacy")) {
		bthost_write_ssp_mode(peer_host, 0x00);
	} else {
		bthost_write_ssp_mode(peer_host, 0x01);
		if (keyboard_mode) {
			bthost_set_io_capability(peer_host, 0x02); // KeyboardOnly
			bthost_set_auth_req(peer_host, 0x05);       // bonding + MITM
		} else {
			bthost_set_io_capability(peer_host, 0x03); // NoInputNoOutput
			bthost_set_auth_req(peer_host, 0x00);
		}
	}
	bthost_set_connect_cb(peer_host, on_new_conn, NULL);
	bthost_add_l2cap_server(peer_host, 0x01, on_sdp_up, NULL, NULL);
	bthost_add_l2cap_server(peer_host, 0x11, on_ctrl_up, on_ctrl_down, NULL);
	bthost_add_l2cap_server(peer_host, 0x13, on_intr_up, on_intr_down, NULL);
	bthost_write_scan_enable(peer_host, 0x03);
	logf_("peer: ready (%s), discoverable", peer_mode);
}

static bool peer_dbg;
static void peer_dbg_cb(const char *str, void *ud)
{
	if (!str) return;
	if (strstr(str, "pair") || strstr(str, "Pair") || strstr(str, "confirm") ||
	    strstr(str, "Confirm") || strstr(str, "DHKey") || strstr(str, "dhkey") ||
	    strstr(str, "SMP") || strstr(str, "smp") || strstr(str, "encrypt"))
		logf_("peer_dbg: %s", str);
}

static void setup_peer(void)
{
	peer_dev = btdev_create(le_mode ? BTDEV_TYPE_BREDRLE52 :
		(!strcmp(peer_mode, "legacy") ? BTDEV_TYPE_BREDR20 : BTDEV_TYPE_BREDRLE), 1);
	peer_host = bthost_create();
	if (peer_dbg) bthost_set_debug(peer_host, peer_dbg_cb, NULL, NULL);
	btdev_set_send_handler(peer_dev, air_to_peer, NULL);
	bthost_set_send_handler(peer_host, peer_to_air, NULL);
	bthost_notify_ready(peer_host, peer_ready);
	bthost_start(peer_host);
	const uint8_t *a = btdev_get_bdaddr(peer_dev);
	logf_("peer bdaddr %02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: btemu PORT [-v] [-legacy] [-intel] [-le]\n");
		return 1;
	}
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "-v"))
			verbose = true;
		else if (!strcmp(argv[i], "-legacy")) {
			peer_mode = "legacy";
			if (le_mode) le_legacy = true;
		}
		else if (!strcmp(argv[i], "-intel"))
			intel_mode = true;
		else if (!strcmp(argv[i], "-le")) {
			le_mode = true;
			if (!strcmp(peer_mode, "legacy")) le_legacy = true;
			peer_mode = "le";
		}
		else if (!strcmp(argv[i], "-le-legacy")) {
			le_mode = true;
			le_legacy = true;
			peer_mode = "le-legacy";
		}
		else if (!strcmp(argv[i], "-dbg"))
			peer_dbg = true;
		else if (!strcmp(argv[i], "-ctlhang"))
			ctl_hang_once = true;
		else if (!strcmp(argv[i], "-badcfg"))
			badcfg_mode = true;
		else if (!strcmp(argv[i], "-keyboard"))
			keyboard_mode = true;
		else if (!strcmp(argv[i], "-noreports"))
			no_reports = true;
		else if (!strncmp(argv[i], "-replug=", 8))
			replug_arm(atoi(argv[i] + 8));
		else if (!strncmp(argv[i], "-incoming=", 10))
			incoming_ms = atoi(argv[i] + 10);
		else if (!strncmp(argv[i], "-sleep=", 7))
			sleep_ms = atoi(argv[i] + 7);
		else if (!strncmp(argv[i], "-wake=", 6))
			wake_ms = atoi(argv[i] + 6);
		else if (!strncmp(argv[i], "-cycles=", 8))
			sleep_cycles = atoi(argv[i] + 8);
		else if (!strcmp(argv[i], "-badatt=zero"))
			bad_att = 1;
		else if (!strcmp(argv[i], "-badatt=short"))
			bad_att = 2;
	}
	if (intel_mode) {
		usb_vendor = 0x8087;
		usb_product = 0x0036;
		usb_bcd = 0x0100;
		dev_desc[8] = 0x87; dev_desc[9] = 0x80;
		dev_desc[10] = 0x36; dev_desc[11] = 0x00;
		dev_desc[12] = 0x00; dev_desc[13] = 0x01;
	}
	signal(SIGPIPE, SIG_IGN);
	mainloop_init();

	dongle = btdev_create(BTDEV_TYPE_BREDRLE52, 0);
	btdev_set_send_handler(dongle, dongle_send, NULL);
	setup_peer();

	int ls = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa = { 0 };
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = inet_addr("127.0.0.1");
	sa.sin_port = htons(atoi(argv[1]));
	if (bind(ls, (void *)&sa, sizeof(sa)) || listen(ls, 1)) {
		perror("listen");
		return 1;
	}
	logf_("listening on %s", argv[1]);
	sock = accept(ls, NULL, NULL);
	if (sock < 0)
		return 1;
	fcntl(sock, F_SETFL, O_NONBLOCK);
	setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	memcpy(cfg_cur, cfg_desc, sizeof(cfg_desc));
	cfg_cur_len = sizeof(cfg_desc);
	if (badcfg_mode)
		build_badcfg();

	parser = usbredirparser_create();
	parser->log_func = on_log;
	parser->read_func = rd;
	parser->write_func = wr;
	parser->control_packet_func = on_control;
	parser->bulk_packet_func = on_bulk;
	parser->reset_func = on_reset;
	parser->cancel_data_packet_func = on_cancel;
	parser->set_configuration_func = on_set_config;
	parser->get_configuration_func = on_get_config;
	parser->set_alt_setting_func = on_set_alt;
	parser->start_interrupt_receiving_func = on_int_start;
	parser->stop_interrupt_receiving_func = on_int_stop;
	parser->hello_func = on_hello;

	uint32_t caps[USB_REDIR_CAPS_SIZE] = { 0 };
	usbredirparser_caps_set_cap(caps, usb_redir_cap_connect_device_version);
	usbredirparser_caps_set_cap(caps, usb_redir_cap_ep_info_max_packet_size);
	usbredirparser_caps_set_cap(caps, usb_redir_cap_64bits_ids);
	usbredirparser_caps_set_cap(caps, usb_redir_cap_32bits_bulk_length);
	usbredirparser_init(parser, "btemu", caps, USB_REDIR_CAPS_SIZE,
			    usbredirparser_fl_usb_host);
	flush_usb();

	mainloop_add_fd(sock, EPOLLIN, sock_cb, NULL, NULL);
	mainloop_run();
	return 0;
}
