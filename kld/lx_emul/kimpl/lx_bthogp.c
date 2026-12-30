// lx_emul: a small HOGP (HID over GATT) client for the bluetooth manager.
// talks ATT over the LE fixed channel (CID 4), opens the HID service, reads
// the report map and feeds notifications to the hid core as input reports.
//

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

#include "lx_kshim.h"

#define HOGP_MAX 4
#define HOGP_CHS 32
#define ATT_MTU 185

struct hogp_dev {
	bool used;
	u8 addr[6];
	struct socket *att;
	struct hid_device *hid;
	void (*pump)(void);
	u8 mp[1024];
	int mp_len;
	u16 rep[4];
	u8 rep_id[4];
	int nrep;
};

static struct hogp_dev g_hogp[HOGP_MAX];

static int hogp_parse(struct hid_device *hid)
{
	struct hogp_dev *d = hid->driver_data;

	if (!d || !d->mp_len)
		return -EINVAL;
	return hid_parse_report(hid, d->mp, (unsigned)d->mp_len);
}

static int hogp_start(struct hid_device *hid) { (void)hid; return 0; }
static void hogp_stop(struct hid_device *hid) { (void)hid; }
static int hogp_open(struct hid_device *hid) { (void)hid; return 0; }
static void hogp_close(struct hid_device *hid) { (void)hid; }
static int hogp_raw_request(struct hid_device *hid, unsigned char n,
			    u8 *b, size_t l, unsigned char t, int r)
{
	(void)hid; (void)n; (void)b; (void)l; (void)t; (void)r;
	return -EOPNOTSUPP;
}
static int hogp_output_report(struct hid_device *hid, u8 *b, size_t l)
{
	(void)hid; (void)b; (void)l;
	return -EOPNOTSUPP;
}

static const struct hid_ll_driver hogp_ll = {
	.start = hogp_start,
	.stop = hogp_stop,
	.open = hogp_open,
	.close = hogp_close,
	.parse = hogp_parse,
	.raw_request = hogp_raw_request,
	.output_report = hogp_output_report,
};

static int att_send(struct socket *s, const u8 *d, int n)
{
	struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
	struct kvec iov = { .iov_base = (void *)d, .iov_len = n };

	iov_iter_kvec(&msg.msg_iter, ITER_SOURCE, &iov, 1, n);
	return s->ops->sendmsg(s, &msg, n);
}

static int att_recv(struct socket *s, u8 *d, int n)
{
	struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
	struct kvec iov = { .iov_base = d, .iov_len = n };

	iov_iter_kvec(&msg.msg_iter, ITER_DEST, &iov, 1, n);
	return s->ops->recvmsg(s, &msg, n, MSG_DONTWAIT);
}

static int att_xchg(struct socket *s, void (*pump)(void), const u8 *req, int rl,
		    u8 *rsp, int rmax, u8 want)
{
	int i;

	if (att_send(s, req, rl) < 0)
		return -EIO;
	for (i = 0; i < 400; i++) {
		int n;

		if (pump)
			pump();
		n = att_recv(s, rsp, rmax);
		if (n > 0) {
			if (rsp[0] == want)
				return n;
			if (rsp[0] == 0x01)
				return -EIO;
			if (rsp[0] == 0x1b)
				continue;	// a notification while setting up
			return -EPROTO;
		}
		msleep(5);
	}
	return -ETIMEDOUT;
}

static int att_req(struct socket *s, void (*pump)(void), const u8 *req, int rl,
		   u8 *rsp, int rmax, u8 want)
{
	return att_xchg(s, pump, req, rl, rsp, rmax, want);
}

static int att_read_type(struct socket *s, void (*pump)(void), u16 start, u16 end,
			 u16 type, u8 *rsp, int rmax)
{
	u8 req[7] = { 0x08, start & 0xff, start >> 8, end & 0xff, end >> 8,
		      type & 0xff, type >> 8 };

	return att_req(s, pump, req, 7, rsp, rmax, 0x09);
}

static int att_read(struct socket *s, void (*pump)(void), u16 h, u8 *rsp, int rmax)
{
	u8 req[3] = { 0x0a, h & 0xff, h >> 8 };

	return att_req(s, pump, req, 3, rsp, rmax, 0x0b);
}

static int att_read_blob(struct socket *s, void (*pump)(void), u16 h, u16 off,
			 u8 *rsp, int rmax)
{
	u8 req[5] = { 0x0c, h & 0xff, h >> 8, off & 0xff, off >> 8 };

	return att_req(s, pump, req, 5, rsp, rmax, 0x0d);
}

static int att_write(struct socket *s, void (*pump)(void), u16 h, const u8 *v, int vl)
{
	u8 req[64];

	if (vl > (int)sizeof(req) - 3)
		return -EINVAL;
	req[0] = 0x12; req[1] = h & 0xff; req[2] = h >> 8;
	memcpy(req + 3, v, vl);
	u8 rsp[8];
	int n = att_req(s, pump, req, 3 + vl, rsp, sizeof(rsp), 0x13);

	return n < 0 ? n : 0;
}

static u16 rd16(const u8 *p) { return (u16)(p[0] | (p[1] << 8)); }

struct ch {
	u16 decl, vh, uuid;
	u8 props;
};

int lx_bthogp_add(struct socket *att, const u8 *addr, const char *name,
		  void (*pump)(void))
{
	struct hogp_dev *d = NULL;
	struct hid_device *hid;
	u8 rsp[255], req[8];
	struct ch chs[HOGP_CHS];
	int nch = 0;
	int i, n, rc;
	u16 svc = 0, map_vh = 0;
	u16 report_vh[4];
	int nrep = 0;

	for (i = 0; i < HOGP_MAX; i++)
		if (!g_hogp[i].used) { d = &g_hogp[i]; break; }
	if (!d)
		return -ENOMEM;
	memset(d, 0, sizeof(*d));
	d->att = att;
	d->pump = pump;
	if (addr)
		memcpy(d->addr, addr, 6);

	req[0] = 0x02; req[1] = ATT_MTU & 0xff; req[2] = ATT_MTU >> 8;
	int mtu = 23;
	{
		int mn = att_xchg(att, pump, req, 3, rsp, sizeof(rsp), 0x03);
		if (mn >= 3 && rsp[0] == 0x03) {
			int sm = (int)rd16(rsp + 1);
			if (sm >= 23)
				mtu = sm < ATT_MTU ? sm : ATT_MTU;
		}
	}

	for (int pass = 0; pass < 8 && !svc; pass++) {
		n = att_read_type(att, pump, pass ? (u16)(report_vh[0] + 1) : 0x0001,
				  0xffff, 0x2800, rsp, sizeof(rsp));
		if (n < 2 || rsp[1] < 4 || rsp[1] > n - 2) {
			if (!pass) {
				lx_log("[hogp] bad hid service reply\n");
				rc = -EIO;
				goto fail;
			}
			break;
		}
		int last = 0;
		for (i = 2; i + rsp[1] <= n; i += rsp[1]) {
			u16 h = rd16(rsp + i);
			last = h;
			if (rsp[1] >= 4 && rsp[i + 2] == 0x12 && rsp[i + 3] == 0x18) {
				svc = h;
				break;
			}
		}
		if (!last) break;
		report_vh[0] = last;
	}
	if (!svc) {
		lx_log("[hogp] service 1812 missing\n");
		rc = -ENOENT;
		goto fail;
	}
	u16 cstart = svc;
	for (int pass = 0; pass < 8 && nch < HOGP_CHS; pass++) {
		n = att_read_type(att, pump, cstart, 0xffff, 0x2803, rsp, sizeof(rsp));
		if (n < 2 || rsp[1] < 5 || rsp[1] > n - 2) {
			if (!pass) {
				lx_log("[hogp] bad characteristics reply\n");
				rc = -EIO;
				goto fail;
			}
			break;
		}
		int added = 0;
		for (i = 2; i + rsp[1] <= n && nch < HOGP_CHS; i += rsp[1]) {
			const u8 *v = rsp + i + 2;
			chs[nch].decl = rd16(rsp + i);
			chs[nch].props = v[0];
			chs[nch].vh = rd16(v + 1);
			chs[nch].uuid = rsp[1] >= 7 ? rd16(v + 3) : 0;
			if (chs[nch].uuid == 0x2a4b)
				map_vh = chs[nch].vh;
			else if (chs[nch].uuid == 0x2a4d && nrep < 4)
				report_vh[nrep++] = chs[nch].vh;
			added++;
			nch++;
		}
		if (!added) break;
		cstart = (u16)(chs[nch - 1].decl + 1);
	}
	if (!map_vh || !nrep) {
		lx_log("[hogp] report map or reports missing\n");
		rc = -ENOENT;
		goto fail;
	}
	n = att_read(att, pump, map_vh, rsp, sizeof(rsp));
	if (n < 2) {
		lx_log("[hogp] report map read failed\n");
		rc = -EIO;
		goto fail;
	}
	d->mp_len = n - 1;
	if (d->mp_len > (int)sizeof(d->mp))
		d->mp_len = sizeof(d->mp);
	memcpy(d->mp, rsp + 1, d->mp_len);
	// a longer map continues with Read Blob from the next offset
	{
		int chunk = n - 1;
		u16 off = (u16)chunk;
		int guard = 0;
		while (chunk >= mtu - 1 && off < (int)sizeof(d->mp) && guard++ < 16) {
			u8 blob[255];
			int bn = att_read_blob(att, pump, map_vh, off, blob, sizeof(blob));
			if (bn <= 1)
				break;
			int add = bn - 1;
			if (add > (int)sizeof(d->mp) - off)
				add = (int)sizeof(d->mp) - off;
			memcpy(d->mp + off, blob + 1, add);
			off = (u16)(off + add);
			d->mp_len = off;
			chunk = add;
		}
	}

	hid = hid_allocate_device();
	if (IS_ERR(hid)) {
		rc = PTR_ERR(hid);
		goto fail;
	}
	hid->bus = BUS_BLUETOOTH;
	hid->vendor = 0x0001;
	hid->product = 0x0002;
	hid->version = 0x0111;
	strscpy(hid->name, name ? name : "Bluetooth LE HID", sizeof(hid->name));
	strscpy(hid->phys, "bluetooth-le", sizeof(hid->phys));
	hid->ll_driver = &hogp_ll;
	hid->driver_data = d;
	d->hid = hid;
	rc = hid_add_device(hid);
	if (rc) {
		lx_log("[hogp] hid_add_device failed\n");
		d->hid = NULL;
		hid_destroy_device(hid);
		goto fail;
	}

	d->nrep = 0;
	for (i = 0; i < nrep; i++) {
		u16 vh = report_vh[i], end = 0xffff, cccd = 0;
		u8 rid = 0, rtype = 1;
		int j;

		for (j = 0; j < nch; j++)
			if (chs[j].decl > vh && chs[j].decl - 1 < end)
				end = chs[j].decl - 1;
		n = att_read_type(att, pump, vh + 1, end, 0x2908, rsp, sizeof(rsp));
		if (n >= 2 && rsp[1] >= 4 && rsp[1] <= n - 2) {
			rid = rsp[4];
			rtype = rsp[5];
		}
		if (rtype != 1)
			continue;	// subscribe to input reports only
		n = att_read_type(att, pump, vh + 1, end, 0x2902, rsp, sizeof(rsp));
		if (n < 2 || rsp[1] < 4 || rsp[1] > n - 2) {
			lx_log("[hogp] bad cccd reply\n");
			continue;
		}
		cccd = rd16(rsp + 4);
		if (!cccd) {
			lx_log("[hogp] no cccd for report\n");
			continue;
		}
		{
			u8 on[2] = { 1, 0 };

			if (att_write(att, pump, cccd, on, 2) < 0) {
				lx_log("[hogp] cccd write failed\n");
				continue;
			}
		}
		d->rep[d->nrep] = vh;
		d->rep_id[d->nrep] = rid;
		d->nrep++;
	}
	if (!d->nrep) {
		lx_log("[hogp] no usable input report\n");
		rc = -ENOENT;
		goto fail;
	}
	d->used = true;
	lx_log("[hogp] ready\n");
	return 0;

fail:
	if (d->hid) {
		hid_destroy_device(d->hid);
		d->hid = NULL;
	}
	memset(d, 0, sizeof(*d));   // caller closes att after a failed add
	return rc;
}

static void hogp_release(struct hogp_dev *d)
{
	if (!d)
		return;
	if (d->hid) {
		hid_destroy_device(d->hid);
		d->hid = NULL;
	}
	if (d->att) {
		if (d->att->ops && d->att->ops->release)
			d->att->ops->release(d->att);
		kfree(d->att);
		d->att = NULL;
	}
	memset(d, 0, sizeof(*d));
}

void lx_bthogp_drop(const u8 *addr)
{
	int i;

	if (!addr)
		return;
	for (i = 0; i < HOGP_MAX; i++)
		if (g_hogp[i].used && !memcmp(g_hogp[i].addr, addr, 6))
			hogp_release(&g_hogp[i]);
}

static void hogp_poll_one(struct hogp_dev *d)
{
	u8 buf[256];
	int i;

	if (!d->used || !d->hid || !d->att)
		return;
	for (;;) {
		int n = att_recv(d->att, buf, sizeof(buf));

		if (n > 0) {
			if (n >= 3 && buf[0] == 0x1b) {
				u16 h = rd16(buf + 1);

				for (i = 0; i < d->nrep; i++)
					if (d->rep[i] == h) {
						u32 len = (u32)(n - 3);
						if (d->rep_id[i] && len + 1 < sizeof(buf)) {
							memmove(buf + 4, buf + 3, len);
							buf[3] = d->rep_id[i];
							len++;
						}
						hid_input_report(d->hid, HID_INPUT_REPORT,
								 buf + 3, len, 1);
						break;
					}
			}
			continue;
		}
		if (n == -EAGAIN || n == -EWOULDBLOCK || n == -EINTR)
			break;
		hogp_release(d);
		return;
	}
}

void lx_bthogp_poll(void)
{
	int i;

	for (i = 0; i < HOGP_MAX; i++)
		if (g_hogp[i].used)
			hogp_poll_one(&g_hogp[i]);
}
