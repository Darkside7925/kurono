// hogp_test: host check of lx_bthogp report-map reading over a chosen ATT MTU.
#include <stdio.h>
#include <stdlib.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/hid.h>
#include <linux/net.h>
#include <linux/file.h>
#include <linux/delay.h>
#include <net/sock.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/l2cap.h>
#include "kimpl/lx_kshim.h"

int lx_bthogp_add(struct socket *att, const u8 *addr, const char *name,
		  void (*pump)(void));
void lx_bthogp_drop(const u8 *addr);

static int fails;
static void check(const char *what, int ok, const char *why)
{
	printf("hogp_test %-28s %s%s%s\n", what, ok ? "PASS" : "FAIL",
	       ok || !why ? "" : " ", ok || !why ? "" : why);
	if (!ok) fails++;
}

void lx_log(const char *s) { (void)s; }
void msleep(unsigned int ms) { (void)ms; }

static u8 g_parsed[1024];
static unsigned g_parsed_len;

int hid_parse_report(struct hid_device *hid, const u8 *data, unsigned len)
{
	(void)hid;
	if (len > sizeof(g_parsed)) len = sizeof(g_parsed);
	memcpy(g_parsed, data, len);
	g_parsed_len = len;
	return 0;
}
int hid_add_device(struct hid_device *hid)
{
	return hid->ll_driver && hid->ll_driver->parse ? hid->ll_driver->parse(hid) : 0;
}
struct hid_device *hid_allocate_device(void)
{
	return (struct hid_device *)kzalloc(sizeof(struct hid_device), 0);
}
void hid_destroy_device(struct hid_device *hid) { kfree(hid); }
int hid_input_report(struct hid_device *h, int t, u8 *d, size_t l, int i)
{
	(void)h; (void)t; (void)d; (void)l; (void)i;
	return 0;
}

static u8 g_rsp[600];
static int g_rsp_len;
static int g_mtu = 23;
static const u8 *g_map;
static int g_map_len;

void iov_iter_kvec(struct iov_iter *it, int dir, struct kvec *kv, unsigned long nr, size_t len)
{
	(void)dir; (void)nr;
	it->kvec = kv;
	it->count = len;
}
static void put16(u8 *p, unsigned v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void err_rsp(u8 op, u8 code)
{
	g_rsp[0] = 0x01; g_rsp[1] = op; g_rsp[2] = code; g_rsp_len = 3;
}
static void serve(const u8 *q, int n)
{
	g_rsp_len = 0;
	if (!n) { err_rsp(0, 4); return; }
	switch (q[0]) {
	case 0x02: // exchange mtu
		g_rsp[0] = 0x03;
		put16(g_rsp + 1, (unsigned)g_mtu);
		g_rsp_len = 3;
		break;
	case 0x08: { // read by type
		unsigned start = q[1] | (q[2] << 8);
		unsigned type = q[5] | (q[6] << 8);
		if (type == 0x2800 && start <= 0x10) {
			g_rsp[0] = 0x09; g_rsp[1] = 4;
			put16(g_rsp + 2, 0x0010);
			put16(g_rsp + 4, 0x1812);
			g_rsp_len = 6;
		} else if (type == 0x2803 && start <= 0x20) {
			g_rsp[0] = 0x09; g_rsp[1] = 7;
			unsigned i = 2;
			put16(g_rsp + i, 0x0020); g_rsp[i + 2] = 0x02;
			put16(g_rsp + i + 3, 0x0021); put16(g_rsp + i + 5, 0x2a4b);
			i += 7;
			put16(g_rsp + i, 0x0030); g_rsp[i + 2] = 0x12;
			put16(g_rsp + i + 3, 0x0031); put16(g_rsp + i + 5, 0x2a4d);
			g_rsp_len = (int)(i + 7);
		} else if (type == 0x2908 && start <= 0x32) {
			g_rsp[0] = 0x09; g_rsp[1] = 4;
			put16(g_rsp + 2, 0x0032);
			g_rsp[4] = 0x00; g_rsp[5] = 0x01;
			g_rsp_len = 6;
		} else if (type == 0x2902 && start <= 0x33) {
			g_rsp[0] = 0x09; g_rsp[1] = 4;
			put16(g_rsp + 2, 0x0033);
			put16(g_rsp + 4, 0x0001);
			g_rsp_len = 6;
		} else {
			err_rsp(0x08, 0x0a);
		}
		break;
	}
	case 0x0a: { // read
		unsigned h = q[1] | (q[2] << 8);
		if (h != 0x0021) { err_rsp(0x0a, 0x0a); break; }
		int chunk = g_map_len < g_mtu - 1 ? g_map_len : g_mtu - 1;
		g_rsp[0] = 0x0b;
		memcpy(g_rsp + 1, g_map, (size_t)chunk);
		g_rsp_len = 1 + chunk;
		break;
	}
	case 0x0c: { // read blob
		unsigned h = q[1] | (q[2] << 8);
		unsigned off = q[3] | (q[4] << 8);
		if (h != 0x0021 || off >= (unsigned)g_map_len) { err_rsp(0x0c, 0x0b); break; }
		int chunk = g_map_len - (int)off;
		if (chunk > g_mtu - 1) chunk = g_mtu - 1;
		g_rsp[0] = 0x0d;
		memcpy(g_rsp + 1, g_map + off, (size_t)chunk);
		g_rsp_len = 1 + chunk;
		break;
	}
	case 0x12: // write
		g_rsp[0] = 0x13; g_rsp_len = 1;
		break;
	default:
		err_rsp(q[0], 0x06);
	}
}
static int sock_send(struct socket *s, struct msghdr *m, size_t n)
{
	(void)s; (void)n;
	serve((const u8 *)m->msg_iter.kvec[0].iov_base, (int)m->msg_iter.count);
	return (int)m->msg_iter.count;
}
static int sock_recv(struct socket *s, struct msghdr *m, size_t n, int flags)
{
	(void)s; (void)flags;
	if (g_rsp_len <= 0) return -EAGAIN;
	size_t c = m->msg_iter.count < (size_t)g_rsp_len ? m->msg_iter.count : (size_t)g_rsp_len;
	memcpy(m->msg_iter.kvec[0].iov_base, g_rsp, c);
	g_rsp_len = 0;
	return (int)c;
}
static int sock_release(struct socket *s) { (void)s; return 0; }
static struct proto_ops g_ops = { sock_send, sock_recv, sock_release };

static int run_case(int mtu, int maplen, const char *what)
{
	u8 *map = (u8 *)malloc((size_t)maplen);
	for (int i = 0; i < maplen; i++) map[i] = (u8)(i * 13 + 7);
	g_mtu = mtu;
	g_map = map;
	g_map_len = maplen;
	g_parsed_len = 0;
	memset(g_parsed, 0, sizeof(g_parsed));
	struct socket *s = (struct socket *)calloc(1, sizeof(*s));
	s->ops = &g_ops;
	u8 addr[6] = { 1, 2, 3, 4, 5, (u8)mtu };
	int rc = lx_bthogp_add(s, addr, "test", NULL);
	int ok = rc == 0 && g_parsed_len == (unsigned)maplen &&
	         memcmp(g_parsed, map, (size_t)maplen) == 0;
	lx_bthogp_drop(addr);
	free(map);
	check(what, ok, "report map was cut or add failed");
	return ok;
}

int main(void)
{
	run_case(23, 50, "report map at mtu 23");
	run_case(185, 400, "report map at mtu 185");
	printf("hogp_test %s\n", fails ? "FAIL" : "PASS");
	return fails ? 1 : 0;
}
