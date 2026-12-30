// lx_emul: the bluetooth manager of the btusb container. it drives the upstream
// stack over the mgmt channel, connects hid devices (sdp + l2cap + hidp) and
// sends their input to kurono. commands and events are text lines exchanged
// with the kernel.

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/net.h>
#include <linux/file.h>
#include <linux/input.h>
#include <linux/unaligned.h>
#include <net/sock.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci.h>
#include <net/bluetooth/hci_sock.h>
#include <net/bluetooth/hci_core.h>
#include <net/bluetooth/l2cap.h>
#include <net/bluetooth/mgmt.h>

#include "../../../third_party/linux-6.12.99/net/bluetooth/hidp/hidp.h"
#include "lx_kshim.h"
#include "lx_broker.h"
#include "lx_btkeys.h"

extern const struct net_proto_family *lx_bt_family;
extern int lx_bthogp_add(struct socket *att, const u8 *addr, const char *name, void (*pump)(void));
extern void lx_bthogp_drop(const u8 *addr);
extern void lx_bthogp_poll(void);

#define MAXDEV 64

struct bm_dev {
	bool used;
	bdaddr_t a;
	u8 type;		// 0 bredr, 1 le public, 2 le random
	bool reported, paired, connected;
	unsigned long long retry_at;
	char name[64];
	struct socket *ctrl, *intr;
};
static struct btk_store g_store;
static bool g_store_ok;
static bool g_need_restore;
static bool g_store_dirty;
static int g_restore_pending;
static void incoming_poll(void);
struct bt_pairing { bool active; bdaddr_t a; u8 type; unsigned long long expires; unsigned long gen; };
static struct bt_pairing g_pair;
static unsigned long g_pair_gen;
static struct btk_store g_pair_backup;
static bool g_pair_backup_ok;
static bool g_pair_need_start;
static struct bm_dev *g_reconnect_dev;
static struct socket *g_l11, *g_l13;
static struct { bdaddr_t a; unsigned long long ts; struct socket *ctrl, *intr; } g_in[4];
static struct bm_dev devs[MAXDEV];
static struct socket *mgmt;
static struct socket *lctrl, *lintr;
static struct file bm_file;	// hidp takes references on its sockets' file

static void ev(const char *fmt, ...)
{
	char line[240];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vscnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	lx_broker_call(LX_KLD_OP_BT_EVENT, (unsigned long)line, n, 0, 0);
	lx_log("[btmgr] ");
	lx_log(line);
	lx_log("\n");
}

static void addr_str(const bdaddr_t *a, char *s)
{
	sprintf(s, "%02X:%02X:%02X:%02X:%02X:%02X",
		a->b[5], a->b[4], a->b[3], a->b[2], a->b[1], a->b[0]);
}

static struct bm_dev *dev_get(const bdaddr_t *a, int type)
{
	struct bm_dev *d, *free = NULL;

	for (d = devs; d < devs + MAXDEV; d++) {
		if (d->used && !bacmp(&d->a, a))
			return d;
		if (!d->used && !free)
			free = d;
	}
	if (type < 0)
		return NULL;
	if (!free) {
		// full: a stranger makes room, one after the other. le devices change their address
		// every few minutes, so an entry kept for good would fill the table with old addresses.
		static unsigned next;

		for (int i = 0; i < MAXDEV && !free; i++) {
			d = &devs[next++ % MAXDEV];
			if (!d->paired && !d->connected && !d->ctrl && !d->intr && d != g_reconnect_dev &&
			    !(g_pair.active && !bacmp(&d->a, &g_pair.a)))
				free = d;
		}
		if (!free)
			return NULL;
	}
	memset(free, 0, sizeof(*free));
	free->used = true;
	bacpy(&free->a, a);
	free->type = type;
	return free;
}

static void ksave(void)
{
	if (g_store_ok && lx_btkeys_save(&g_store))
		lx_log("[btkeys] save failed\n");
}

static void dev_nm(struct bm_dev *d, const char *nm)
{
	if (!d || !nm) return;
	int i = 0;
	for (; nm[i] && i < (int)sizeof(d->name) - 1; i++) d->name[i] = nm[i];
	d->name[i] = 0;
}

static void save_rdesc(struct bm_dev *d, const u8 *desc, int len)
{
	struct btk_dev *bd;

	if (!d || !desc || len <= 0 || len > 256 || !g_store_ok)
		return;
	bd = lx_btkeys_dev(&g_store, d->a.b, d->type);
	if (!bd || len > (int)sizeof(bd->rdesc))
		return;
	memset(bd->rdesc, 0, sizeof(bd->rdesc));
	bd->rdesc_len = (u16)len;
	for (int i = 0; i < len; i++) bd->rdesc[i] = desc[i];
	g_store_dirty = true;
}

static bool same_addr(const u8 *a, const bdaddr_t *b)
{
	return !memcmp(a, b->b, 6);
}

static bool val_nonzero(const u8 *v, int n)
{
	for (int i = 0; i < n; i++)
		if (v[i])
			return true;
	return false;
}

static struct btk_dev *store_dev(const bdaddr_t *a, u8 type)
{
	for (int i = 0; i < g_store.ndev; i++)
		if (same_addr(g_store.dev[i].addr, a) &&
		    g_store.dev[i].atype == type)
			return &g_store.dev[i];
	return NULL;
}

static struct btk_link *store_link(const bdaddr_t *a)
{
	for (int i = 0; i < g_store.nlink; i++)
		if (same_addr(g_store.link[i].addr, a))
			return &g_store.link[i];
	return NULL;
}

// role is mgmt initiator: 1 initiator/central, 0 responder/peripheral. -1
// asks for any stored role (the pre-connection eligibility check).
static struct btk_ltk *store_ltk(const bdaddr_t *a, u8 type, int role)
{
	for (int i = 0; i < g_store.nltk; i++) {
		if (!same_addr(g_store.ltk[i].addr, a) ||
		    g_store.ltk[i].atype != type)
			continue;
		if (role >= 0 && (g_store.ltk[i].initiator ? 1 : 0) != role)
			continue;
		return &g_store.ltk[i];
	}
	return NULL;
}

static bool ltk_sc_type(u8 type)
{
	return type >= 2 && type <= 4;
}

static struct btk_ltk *store_ltk_sc(const bdaddr_t *a, u8 type)
{
	for (int i = 0; i < g_store.nltk; i++)
		if (same_addr(g_store.ltk[i].addr, a) &&
		    g_store.ltk[i].atype == type &&
		    ltk_sc_type(g_store.ltk[i].type))
			return &g_store.ltk[i];
	return NULL;
}

static u8 hci_addr_type(u8 type)
{
	return type == 2 ? 1 : 0;
}

static struct hci_conn *sock_hcon(struct socket *s)
{
	struct l2cap_chan *ch;

	if (!s || !s->sk)
		return NULL;
	ch = l2cap_pi(s->sk)->chan;
	if (!ch || !ch->conn)
		return NULL;
	return ch->conn->hcon;
}

// the one input eligibility rule: user-paired, a stored key for the link,
// and (when h is given) that key is the one the live link is encrypted with.
// h == NULL asks only whether the stored credential allows a connect/restore.
//
static bool input_eligible(const bdaddr_t *a, u8 type, struct hci_conn *h)
{
	struct btk_dev *bd = store_dev(a, type);

	if (!bd || !bd->paired_by_user)
		return false;
	if (type == 0) {
		struct btk_link *sk = store_link(a);
		struct link_key *hk;

		if (!sk || sk->type == HCI_LK_DEBUG_COMBINATION ||
		    !val_nonzero(sk->val, 16))
			return false;
		if (!h)
			return true;
		if (h->type != ACL_LINK || bacmp(&h->dst, a) ||
		    !h->hdev || !test_bit(HCI_CONN_AUTH, &h->flags) ||
		    !test_bit(HCI_CONN_ENCRYPT, &h->flags))
			return false;
		hk = hci_find_link_key(h->hdev, &h->dst);
		if (!hk || hk->type == HCI_LK_DEBUG_COMBINATION ||
		    h->key_type == HCI_LK_DEBUG_COMBINATION ||
		    h->key_type == 0xff || h->key_type != hk->type)
			return false;
		return hk->type == sk->type &&
		       !memcmp(hk->val, sk->val, 16);
	} else {
		int role = -1;
		struct btk_ltk *sk;
		struct smp_ltk *hk;

		if (h)
			role = h->role == HCI_ROLE_MASTER ? 1 : 0;
		sk = store_ltk(a, type, role);
		if (!sk && h) {
			/* sc keys have no role in mgmt (initiator is 0) and linux
			   finds them regardless of the live role. */
			sk = store_ltk_sc(a, type);
		}
		if (!sk || sk->enc_size < 7 || !val_nonzero(sk->val, 16))
			return false;
		if (!h)
			return true;
		if (h->type != LE_LINK || bacmp(&h->dst, a) ||
		    h->dst_type != hci_addr_type(type) || !h->hdev ||
		    !test_bit(HCI_CONN_ENCRYPT, &h->flags) ||
		    test_bit(HCI_CONN_STK_ENCRYPT, &h->flags) ||
		    h->enc_key_size < 7)
			return false;
		hk = hci_find_ltk(h->hdev, &h->dst, h->dst_type, h->role);
		return hk && hk->enc_size >= 7 &&
		       !memcmp(hk->val, sk->val, 16);
	}
}

/* input: hid events to kurono */

struct in_ev { u8 kind; u8 rep[8]; int dx, dy, wheel; u32 buttons; };
#define INQ 64
static struct in_ev inq[INQ];
static unsigned int in_head, in_tail;

struct bm_input {
	struct input_handle h;
	u8 mods, keys[6];
	u32 scan, buttons;
	int dx, dy, wheel;
	bool kdirty, pdirty;
};

static void in_push(const struct in_ev *e)
{
	unsigned int h = READ_ONCE(in_head);

	if (h - smp_load_acquire(&in_tail) >= INQ)
		return;
	inq[h % INQ] = *e;
	smp_store_release(&in_head, h + 1);
}

static void in_event(struct input_handle *handle, unsigned int type,
		     unsigned int code, int value)
{
	struct bm_input *in = handle->private;
	struct in_ev e = {};
	int i;

	if (type == EV_MSC && code == MSC_SCAN) {
		in->scan = value;
	} else if (type == EV_KEY && value != 2) {
		if (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MIDDLE) {
			u32 bit = 1u << (code - BTN_LEFT);

			in->buttons = value ? in->buttons | bit : in->buttons & ~bit;
			in->pdirty = true;
		} else if ((in->scan >> 16) == 7) {
			u8 u = in->scan & 0xff;

			if (u >= 0xe0 && u <= 0xe7) {
				u8 bit = 1u << (u - 0xe0);

				in->mods = value ? in->mods | bit : in->mods & ~bit;
			} else {
				for (i = 0; i < 6; i++)
					if (in->keys[i] == (value ? 0 : u)) {
						in->keys[i] = value ? u : 0;
						break;
					}
			}
			in->kdirty = true;
		}
	} else if (type == EV_REL) {
		if (code == REL_X)
			in->dx += value;
		else if (code == REL_Y)
			in->dy += value;
		else if (code == REL_WHEEL)
			in->wheel += value;
		in->pdirty = true;
	} else if (type == EV_SYN && code == SYN_REPORT) {
		if (in->kdirty) {
			e.kind = 1;
			e.rep[0] = in->mods;
			memcpy(e.rep + 2, in->keys, 6);
			in_push(&e);
		}
		if (in->pdirty) {
			e.kind = 2;
			e.dx = in->dx;
			e.dy = in->dy;
			e.wheel = in->wheel;
			e.buttons = in->buttons;
			in_push(&e);
		}
		in->kdirty = in->pdirty = false;
		in->dx = in->dy = in->wheel = 0;
	}
}

static int in_connect(struct input_handler *handler, struct input_dev *dev,
		      const struct input_device_id *id)
{
	struct bm_input *in;

	if (dev->id.bustype != BUS_BLUETOOTH)
		return -ENODEV;
	in = kzalloc(sizeof(*in), GFP_KERNEL);
	if (!in)
		return -ENOMEM;
	in->h.dev = dev;
	in->h.handler = handler;
	in->h.name = "kurono";
	in->h.private = in;
	if (input_register_handle(&in->h) || input_open_device(&in->h))
		return -ENODEV;
	ev("input %s", dev->name ? dev->name : "hid device");
	return 0;
}

static void in_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle->private);
}

static const struct input_device_id in_ids[] = { { .driver_info = 1 }, { } };
static struct input_handler in_handler = {
	.event = in_event,
	.connect = in_connect,
	.disconnect = in_disconnect,
	.name = "kurono",
	.id_table = in_ids,
};

static void in_drain(void)
{
	static unsigned long keys, moves;

	while (in_tail != smp_load_acquire(&in_head)) {
		struct in_ev *e = &inq[in_tail % INQ];

		if (e->kind == 1) {
			lx_broker_call(LX_KLD_OP_INPUT_KEY,
				       e->rep[0] | e->rep[1] << 8,
				       e->rep[2] | e->rep[3] << 8,
				       e->rep[4] | e->rep[5] << 8,
				       e->rep[6] | e->rep[7] << 8);
			if (!keys++)
				ev("first key usage %u", e->rep[2]);
		} else {
			lx_broker_call(LX_KLD_OP_INPUT_POINTER, (long)e->dx,
				       (long)e->dy, e->buttons, (long)e->wheel);
			if (!moves++)
				ev("first pointer move %d %d", e->dx, e->dy);
		}
		smp_store_release(&in_tail, in_tail + 1);
	}
}

/* ---- sockets ---- */

static struct socket *bt_socket(int type, int proto)
{
	struct socket *s;

	if (!lx_bt_family)
		return NULL;
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return NULL;
	s->type = type;
	s->state = SS_UNCONNECTED;
	init_waitqueue_head(&s->wq.wait);
	if (lx_bt_family->create(&init_net, s, proto, 0)) {
		kfree(s);
		return NULL;
	}
	atomic_long_set(&bm_file.f_count, 1L << 30);
	s->file = &bm_file;
	return s;
}

static void bt_close(struct socket **s)
{
	if (!*s)
		return;
	(*s)->ops->release(*s);
	kfree(*s);
	*s = NULL;
}

static int bt_send(struct socket *s, const void *p, size_t n)
{
	struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
	struct kvec iov = { .iov_base = (void *)p, .iov_len = n };

	iov_iter_kvec(&msg.msg_iter, ITER_SOURCE, &iov, 1, n);
	return s->ops->sendmsg(s, &msg, n);
}

static int bt_recv(struct socket *s, void *p, size_t n)
{
	struct msghdr msg = { .msg_flags = MSG_DONTWAIT };
	struct kvec iov = { .iov_base = p, .iov_len = n };

	iov_iter_kvec(&msg.msg_iter, ITER_DEST, &iov, 1, n);
	return s->ops->recvmsg(s, &msg, n, MSG_DONTWAIT);
}

/* ---- mgmt ---- */

static void mgmt_cmd(u16 op, u16 index, const void *p, u16 len)
{
	u8 buf[1024];
	struct mgmt_hdr *h = (void *)buf;

	if (len > sizeof(buf) - sizeof(*h))
		return;
	h->opcode = cpu_to_le16(op);
	h->index = cpu_to_le16(index);
	h->len = cpu_to_le16(len);
	memcpy(h + 1, p, len);
	bt_send(mgmt, buf, sizeof(*h) + len);
}

static void mgmt_mode(u16 op, u8 val) { mgmt_cmd(op, 0, &val, 1); }

static bool pairing_match(const bdaddr_t *a, u8 type)
{
	if (!g_pair.active || !a || bacmp(&g_pair.a, a) ||
	    g_pair.type != type)
		return false;
	if (lx_os_now_ns() >= g_pair.expires)
		return false;
	return true;
}

static void pair_bondable(bool on) { mgmt_mode(MGMT_OP_SET_BONDABLE, on ? 1 : 0); }

// remove one address from a store copy (the pairing target only)
static void store_drop_target(struct btk_store *s, const bdaddr_t *a, u8 type)
{
	int i;

	if (type == 0)
		for (i = 0; i < s->nlink; i++)
			if (same_addr(s->link[i].addr, a))
				s->link[i] = s->link[--s->nlink], i--;
	for (i = 0; i < s->nltk; i++)
		if (same_addr(s->ltk[i].addr, a) && s->ltk[i].atype == type)
			s->ltk[i] = s->ltk[--s->nltk], i--;
	for (i = 0; i < s->nirk; i++)
		if (same_addr(s->irk[i].addr, a) && s->irk[i].atype == type)
			s->irk[i] = s->irk[--s->nirk], i--;
	for (i = 0; i < s->ndev; i++)
		if (same_addr(s->dev[i].addr, a) && s->dev[i].atype == type)
			s->dev[i] = s->dev[--s->ndev], i--;
}

// a failed pairing removes only what that pairing touched. other changes
// during the pair (a forgotten device, for example) stay.
static void pair_rollback_target(void)
{
	const bdaddr_t *a = &g_pair.a;
	u8 type = g_pair.type;

	store_drop_target(&g_store, a, type);
	if (type == 0)
		for (int i = 0; i < g_pair_backup.nlink && g_store.nlink < BTK_MAX; i++)
			if (same_addr(g_pair_backup.link[i].addr, a))
				g_store.link[g_store.nlink++] = g_pair_backup.link[i];
	for (int i = 0; i < g_pair_backup.nltk && g_store.nltk < BTK_MAX; i++)
		if (same_addr(g_pair_backup.ltk[i].addr, a) &&
		    g_pair_backup.ltk[i].atype == type)
			g_store.ltk[g_store.nltk++] = g_pair_backup.ltk[i];
	for (int i = 0; i < g_pair_backup.nirk && g_store.nirk < BTK_MAX; i++)
		if (same_addr(g_pair_backup.irk[i].addr, a) &&
		    g_pair_backup.irk[i].atype == type)
			g_store.irk[g_store.nirk++] = g_pair_backup.irk[i];
	for (int i = 0; i < g_pair_backup.ndev && g_store.ndev < BTK_MAX; i++)
		if (same_addr(g_pair_backup.dev[i].addr, a) &&
		    g_pair_backup.dev[i].atype == type)
			g_store.dev[g_store.ndev++] = g_pair_backup.dev[i];
	g_store_dirty = true;
	g_pair_backup_ok = false;
}

static void pair_clear(const char *why)
{
	char a[18];

	if (!g_pair.active) {
		pair_bondable(false);
		return;
	}
	addr_str(&g_pair.a, a);
	g_pair.active = false;
	pair_bondable(false);
	if (g_pair_backup_ok)
		pair_rollback_target();
	ev("pairing clear %s %s", a, why);
}

static void disconnect_addr(const bdaddr_t *a, u8 type, const char *why)
{
	char sa[18];
	struct mgmt_addr_info ai = {};

	addr_str(a, sa);
	ev("refused %s %s", sa, why);
	bacpy(&ai.bdaddr, a);
	ai.type = type;
	mgmt_cmd(MGMT_OP_DISCONNECT, 0, &ai, sizeof(ai));
}

// drop a changed or unsolicited pairing key in the controller too
static void reject_key(const bdaddr_t *a, u8 type, const char *why)
{
	char sa[18];
	struct mgmt_cp_unpair_device cp = {};
	struct mgmt_addr_info ai = {};

	addr_str(a, sa);
	ev("key refused %s %s", sa, why);
	bacpy(&cp.addr.bdaddr, a);
	cp.addr.type = type;
	cp.disconnect = 1;
	mgmt_cmd(MGMT_OP_UNPAIR_DEVICE, 0, &cp, sizeof(cp));
	bacpy(&ai.bdaddr, a);
	ai.type = type;
	mgmt_cmd(MGMT_OP_DISCONNECT, 0, &ai, sizeof(ai));
}

static void eir_name(const u8 *e, int len, char *out, int max)
{
	out[0] = 0;
	while (len > 1 && e[0] && e[0] < len) {
		if (e[1] == 0x09 || e[1] == 0x08) {
			int n = min(e[0] - 1, max - 1);

			memcpy(out, e + 2, n);
			out[n] = 0;
		}
		len -= e[0] + 1;
		e += e[0] + 1;
	}
}

static void le_retry_later(struct bm_dev *d);

static bool ready, powered;

struct bt_pair_req { unsigned long gen; };
static struct bt_pair_req g_pair_q[8];
static int g_pair_q_head, g_pair_q_n;

static void pair_q_push(unsigned long gen)
{
	int i;

	if (g_pair_q_n >= 8) {
		g_pair_q_head = (g_pair_q_head + 1) % 8;
		g_pair_q_n--;
	}
	i = (g_pair_q_head + g_pair_q_n) % 8;
	g_pair_q[i].gen = gen;
	g_pair_q_n++;
}

static bool pair_q_pop(unsigned long *gen)
{
	if (!g_pair_q_n)
		return false;
	*gen = g_pair_q[g_pair_q_head].gen;
	g_pair_q_head = (g_pair_q_head + 1) % 8;
	g_pair_q_n--;
	return true;
}

static void mgmt_event(const u8 *buf, int n)
{
	const struct mgmt_hdr *h = (const void *)buf;
	const void *p = buf + sizeof(*h);
	u16 op = le16_to_cpu(h->opcode);
	char a[18], name[64];

	if (op == MGMT_EV_CMD_COMPLETE || op == MGMT_EV_CMD_STATUS) {
		const struct mgmt_ev_cmd_status *cs = p;
		u16 cmd = le16_to_cpu(cs->opcode);

		if (cmd == MGMT_OP_PAIR_DEVICE) {
			const struct mgmt_addr_info *ai =
				(const void *)((const u8 *)p + 3);
			bdaddr_t pa;
			u8 pt;
			bool have_addr = false;
			unsigned long evgen = 0;
			bool have_gen = pair_q_pop(&evgen);

			if (have_gen && evgen != g_pair.gen) {
				addr_str(&g_pair.a, a);
				ev("pairing stale %s gen=%lu", a, evgen);
				return;
			}
			if (op == MGMT_EV_CMD_STATUS) {
				if (g_pair.active) {
					addr_str(&g_pair.a, a);
					ev("failed %s pair %u", a, cs->status);
					pair_clear("failed");
				}
				return;
			}
			if (op == MGMT_EV_CMD_COMPLETE &&
			    n >= (int)(sizeof(struct mgmt_hdr) + sizeof(*cs) + sizeof(*ai))) {
				bacpy(&pa, &ai->bdaddr);
				pt = ai->type;
				have_addr = true;
			}
			if (!g_pair.active || !have_addr ||
			    bacmp(&pa, &g_pair.a) || pt != g_pair.type) {
				if (have_addr) {
					addr_str(&pa, a);
					ev("pairing stale %s", a);
				}
				return;
			}
			addr_str(&pa, a);
			if (op != MGMT_EV_CMD_COMPLETE || cs->status) {
				ev("failed %s pair %u", a, cs->status);
				pair_clear("failed");
				return;
			}
			struct bm_dev *dd = dev_get(&pa, pt);
			if (dd)
				dd->paired = true;
			ev("paired %s", a);
			if (dd && g_store_ok) {
				struct btk_dev *bd = lx_btkeys_dev(&g_store, dd->a.b, dd->type);
				if (bd) {
					bd->paired_by_user = 1;
					for (int z = 0; z < 64; z++) bd->name[z] = dd->name[z];
				}
				g_store_dirty = true;
			}
			g_pair_backup_ok = false;
			pair_clear("paired");
		} else if (cmd == MGMT_OP_LOAD_LINK_KEYS ||
			   cmd == MGMT_OP_LOAD_LONG_TERM_KEYS ||
			   cmd == MGMT_OP_LOAD_IRKS) {
			if (g_restore_pending > 0)
				g_restore_pending--;
			if (cs->status)
				ev("loadfail %u %u", cmd, cs->status);
		} else if (cmd == MGMT_OP_READ_INFO) {
			if (op == MGMT_EV_CMD_COMPLETE && !cs->status && !ready) {
				const struct mgmt_rp_read_info *ri =
					(const void *)((const u8 *)p + 3);

				ready = true;
				addr_str(&ri->bdaddr, a);
				ev("ready %s", a);
			}
		} else if (cmd == MGMT_OP_SET_POWERED && !cs->status) {
			const __le32 *set = (const void *)((const u8 *)p + 3);

			powered = le32_to_cpu(*set) & MGMT_SETTING_POWERED;
			ev("powered %d", powered);
			if (powered) {
				mgmt_mode(MGMT_OP_SET_CONNECTABLE, 1);
				g_need_restore = true;
			}
		} else if (cs->status) {
			ev("cmdfail %u %u", cmd, cs->status);
		}
		return;
	}
	if (op == MGMT_EV_DEVICE_FOUND) {
		const struct mgmt_ev_device_found *f = p;
		struct bm_dev *d = dev_get(&f->addr.bdaddr, f->addr.type);

		if (!d || d->reported)
			return;
		d->reported = true;
		eir_name(f->eir, le16_to_cpu(f->eir_len), name, sizeof(name));
		addr_str(&d->a, a);
		if (name[0]) dev_nm(d, name);
		ev("found %s %u %d %s", a, d->type, f->rssi, name);
	} else if (op == MGMT_EV_NEW_LINK_KEY) {
		const struct mgmt_ev_new_link_key *k = p;
		bdaddr_t ka;

		bacpy(&ka, &k->key.addr.bdaddr);
		addr_str(&ka, a);
		if (!pairing_match(&ka, k->key.addr.type)) {
			reject_key(&ka, k->key.addr.type, "link");
			return;
		}
		if (!k->store_hint || k->key.type == HCI_LK_DEBUG_COMBINATION)
			return;
		lx_btkeys_link(&g_store, ka.b, k->key.type,
			       k->key.val, k->key.pin_len);
		lx_btkeys_dev(&g_store, ka.b, k->key.addr.type);
		g_store_dirty = true;
		ev("key link %s", a);
	} else if (op == MGMT_EV_NEW_LONG_TERM_KEY) {
		const struct mgmt_ev_new_long_term_key *k = p;
		bdaddr_t ka;

		bacpy(&ka, &k->key.addr.bdaddr);
		addr_str(&ka, a);
		if (!pairing_match(&ka, k->key.addr.type)) {
			reject_key(&ka, k->key.addr.type, "ltk");
			return;
		}
		if (!k->store_hint)
			return;
		lx_btkeys_ltk(&g_store, ka.b, k->key.addr.type,
			      k->key.type, k->key.initiator, k->key.enc_size,
			      le16_to_cpu(k->key.ediv), le64_to_cpu(k->key.rand),
			      k->key.val);
		lx_btkeys_dev(&g_store, ka.b, k->key.addr.type);
		g_store_dirty = true;
		ev("key ltk %s", a);
	} else if (op == MGMT_EV_NEW_IRK) {
		const struct mgmt_ev_new_irk *k = p;
		bdaddr_t ka;

		bacpy(&ka, &k->irk.addr.bdaddr);
		addr_str(&ka, a);
		if (!pairing_match(&ka, k->irk.addr.type)) {
			reject_key(&ka, k->irk.addr.type, "irk");
			return;
		}
		if (!k->store_hint)
			return;
		lx_btkeys_irk(&g_store, ka.b, k->irk.addr.type,
			      k->irk.val);
		g_store_dirty = true;
		ev("key irk %s", a);
	} else if (op == MGMT_EV_DEVICE_CONNECTED) {
		const struct mgmt_ev_device_connected *ev = p;
		bdaddr_t ca;
		u8 ct = ev->addr.type;

		bacpy(&ca, &ev->addr.bdaddr);
		addr_str(&ca, a);
		if (!input_eligible(&ca, ct, NULL) && !pairing_match(&ca, ct)) {
			disconnect_addr(&ca, ct, "not-authorized");
			return;
		}
		if (ct) {
			struct bm_dev *dd = dev_get(&ca, ct);
			if (dd && input_eligible(&ca, ct, NULL)) {
				dd->paired = true;
				dd->retry_at = 0;
				if (!dd->connected)
					g_reconnect_dev = dd;
			}
		}
	} else if (op == MGMT_EV_DEVICE_DISCONNECTED) {
		const struct mgmt_ev_device_disconnected *dis = p;
		struct bm_dev *dd = dev_get(&dis->addr.bdaddr, dis->addr.type);

		lx_bthogp_drop(dis->addr.bdaddr.b);
		addr_str(&dis->addr.bdaddr, a);
		if (dd) {
			dd->connected = false;
			le_retry_later(dd);
		}
		ev("disconnected %s", a);
	} else if (op == MGMT_EV_DISCOVERING) {
		const struct mgmt_ev_discovering *ds = p;

		ev("scanning %u", ds->discovering);
	} else if (op == MGMT_EV_USER_CONFIRM_REQUEST) {
		const struct mgmt_ev_user_confirm_request *c = p;

		addr_str(&c->addr.bdaddr, a);
		if (!pairing_match(&c->addr.bdaddr, c->addr.type)) {
			struct mgmt_addr_info ai = c->addr;

			mgmt_cmd(MGMT_OP_USER_CONFIRM_NEG_REPLY, 0, &ai, sizeof(ai));
			ev("confirm-refused %s", a);
			return;
		}
		ev("confirm %s %06u %u", a, le32_to_cpu(c->value), c->confirm_hint);
	} else if (op == MGMT_EV_PASSKEY_NOTIFY) {
		const struct mgmt_ev_passkey_notify *c = p;

		addr_str(&c->addr.bdaddr, a);
		if (!pairing_match(&c->addr.bdaddr, c->addr.type)) {
			ev("passkey-show-refused %s", a);
			return;
		}
		ev("passkey-show %s %06u", a, le32_to_cpu(c->passkey));
	} else if (op == MGMT_EV_USER_PASSKEY_REQUEST) {
		const struct mgmt_ev_user_passkey_request *c = p;

		addr_str(&c->addr.bdaddr, a);
		if (!pairing_match(&c->addr.bdaddr, c->addr.type)) {
			struct mgmt_addr_info ai = c->addr;

			mgmt_cmd(MGMT_OP_USER_PASSKEY_NEG_REPLY, 0, &ai, sizeof(ai));
			ev("passkey-refused %s", a);
			return;
		}
		ev("passkey-ask %s", a);
	} else if (op == MGMT_EV_PIN_CODE_REQUEST) {
		const struct mgmt_ev_pin_code_request *c = p;

		addr_str(&c->addr.bdaddr, a);
		if (!pairing_match(&c->addr.bdaddr, c->addr.type)) {
			struct mgmt_addr_info ai = c->addr;

			mgmt_cmd(MGMT_OP_PIN_CODE_NEG_REPLY, 0, &ai, sizeof(ai));
			ev("pin-refused %s", a);
			return;
		}
		ev("pin-ask %s", a);
	} else if (op == MGMT_EV_AUTH_FAILED) {
		const struct mgmt_ev_auth_failed *c = p;

		addr_str(&c->addr.bdaddr, a);
		ev("authfail %s %u", a, c->status);
	}
}

static void mgmt_pump(void)
{
	static u8 buf[1024];
	int n;

	while ((n = bt_recv(mgmt, buf, sizeof(buf))) >= (int)sizeof(struct mgmt_hdr))
		mgmt_event(buf, n);
}

/* ---- l2cap + sdp ---- */

static void pump(void) { mgmt_pump(); in_drain(); lx_bthogp_poll(); incoming_poll(); }

static struct socket *l2_connect(struct bm_dev *d, u16 psm, u8 sec)
{
	struct socket *s = bt_socket(SOCK_SEQPACKET, BTPROTO_L2CAP);
	struct sockaddr_l2 sa = { .l2_family = AF_BLUETOOTH };
	int rc, i;

	if (!s)
		return NULL;
	l2cap_pi(s->sk)->chan->sec_level = sec;
	sa.l2_psm = cpu_to_le16(psm);
	bacpy(&sa.l2_bdaddr, &d->a);
	sa.l2_bdaddr_type = d->type;
	rc = s->ops->connect(s, (struct sockaddr *)&sa, sizeof(sa), O_NONBLOCK);
	for (i = 0; (!rc || rc == -EINPROGRESS) && i < 1000; i++) {
		if (s->sk->sk_state == BT_CONNECTED)
			return s;
		if (s->sk->sk_state == BT_CLOSED || s->sk->sk_err)
			break;
		pump();
		msleep(10);
	}
	ev("l2fail %u %d %d %u", psm, rc, s->sk->sk_err, s->sk->sk_state);
	bt_close(&s);
	return NULL;
}

// fixed LE ATT channel (CID 4) for the hogp client
static struct socket *l2_connect_att(struct bm_dev *d)
{
	struct socket *s = bt_socket(SOCK_SEQPACKET, BTPROTO_L2CAP);
	struct sockaddr_l2 sa = { .l2_family = AF_BLUETOOTH };
	int rc, i;

	if (!s)
		return NULL;
	// bind fixes the socket to the ATT fixed channel (CID 4)
	{
		struct sockaddr_l2 ba = { .l2_family = AF_BLUETOOTH };
		ba.l2_cid = cpu_to_le16(4);
		ba.l2_bdaddr_type = d->type;
		if (s->ops->bind(s, (struct sockaddr *)&ba, sizeof(ba))) {
			ev("attbind %u", d->type);
			bt_close(&s);
			return NULL;
		}
	}
	l2cap_pi(s->sk)->chan->sec_level = BT_SECURITY_MEDIUM;
	sa.l2_cid = cpu_to_le16(4);
	bacpy(&sa.l2_bdaddr, &d->a);
	sa.l2_bdaddr_type = d->type;
	rc = s->ops->connect(s, (struct sockaddr *)&sa, sizeof(sa), O_NONBLOCK);
	for (i = 0; (!rc || rc == -EINPROGRESS) && i < 1000; i++) {
		if (s->sk->sk_state == BT_CONNECTED)
			return s;
		if (s->sk->sk_state == BT_CLOSED || s->sk->sk_err)
			break;
		pump();
		msleep(10);
	}
	ev("attfail %d %d %u", rc, s->sk->sk_err, s->sk->sk_state);
	bt_close(&s);
	return NULL;
}

// device-initiated classic hid: listen on the HIDP psms and rebuild the
// hidp session with the report descriptor the device used before.
static struct socket *l2_listen(u16 psm)
{
	struct socket *s = bt_socket(SOCK_SEQPACKET, BTPROTO_L2CAP);
	struct sockaddr_l2 sa = { .l2_family = AF_BLUETOOTH };

	if (!s)
		return NULL;
	if (s->sk)
		l2cap_pi(s->sk)->chan->sec_level = BT_SECURITY_MEDIUM;
	sa.l2_psm = cpu_to_le16(psm);
	if (s->ops->bind(s, (struct sockaddr *)&sa, sizeof(sa)) ||
	    s->ops->listen(s, 4)) {
		ev("listenfail %u", psm);
		bt_close(&s);
		return NULL;
	}
	return s;
}

static bool classic_link_authorized(const bdaddr_t *a, struct socket *ctrl,
				    struct socket *intr)
{
	struct hci_conn *h = sock_hcon(ctrl);

	if (!h || sock_hcon(intr) != h)
		return false;
	return input_eligible(a, 0, h);
}

static void incoming_up(const bdaddr_t *a, struct socket *ctrl, struct socket *intr)
{
	struct btk_dev *bd = store_dev(a, 0);
	char sa[18];

	addr_str(a, sa);
	if (!bd || !bd->rdesc_len) {
		ev("refused %s no-descriptor", sa);
		bt_close(&ctrl);
		bt_close(&intr);
		disconnect_addr(a, 0, "no-descriptor");
		return;
	}
	if (!input_eligible(a, 0, NULL)) {
		ev("refused %s not-user-paired", sa);
		bt_close(&ctrl);
		bt_close(&intr);
		disconnect_addr(a, 0, "not-user-paired");
		return;
	}
	if (!classic_link_authorized(a, ctrl, intr)) {
		ev("refused %s link-not-authenticated", sa);
		bt_close(&ctrl);
		bt_close(&intr);
		disconnect_addr(a, 0, "link-not-authorized");
		return;
	}
	struct hidp_connadd_req req = {};
	req.rd_data = bd->rdesc;
	req.rd_size = bd->rdesc_len;
	strncpy(req.name, sa, sizeof(req.name) - 1);
	req.parser = 0x0111;
	if (hidp_connection_add(&req, ctrl, intr)) {
		ev("hidfail incoming");
		bt_close(&ctrl);
		bt_close(&intr);
		return;
	}
	struct bm_dev *d = dev_get(a, 0);
	if (d) { d->paired = true; d->connected = true; }
	ev("connected %s", sa);
}

static void incoming_poll(void)
{
	struct socket *ls[2] = { g_l11, g_l13 };
	unsigned long long now = lx_os_now_ns();

	for (int i = 0; i < 4; i++) {
		if ((g_in[i].ctrl || g_in[i].intr) && now - g_in[i].ts > 10000000000ull) {
			if (g_in[i].ctrl) bt_close(&g_in[i].ctrl);
			if (g_in[i].intr) bt_close(&g_in[i].intr);
			g_in[i].ts = 0;
		}
	}
	for (int k = 0; k < 2; k++) {
		while (ls[k]) {
			struct socket *ns = kzalloc(sizeof(*ns), GFP_KERNEL);
			if (!ns) break;
			ns->type = ls[k]->type;
			ns->ops = ls[k]->ops;
			init_waitqueue_head(&ns->wq.wait);	// sock_graft points sk_wq here
			struct proto_accept_arg arg;
			memset(&arg, 0, sizeof(arg));
			arg.flags = O_NONBLOCK;
			if (ls[k]->ops->accept(ls[k], ns, &arg)) {
				kfree(ns);
				break;
			}
			ns->file = &bm_file;
			struct sockaddr_l2 pa;
			memset(&pa, 0, sizeof(pa));
			ls[k]->ops->getname(ns, (struct sockaddr *)&pa, 1);
			int slot = -1, free_slot = -1;
			for (int i = 0; i < 4; i++) {
				if (g_in[i].ctrl || g_in[i].intr) {
					if (!memcmp(g_in[i].a.b, pa.l2_bdaddr.b, 6)) { slot = i; break; }
				} else if (free_slot < 0) free_slot = i;
			}
			if (slot < 0) slot = free_slot;
			if (slot < 0) { bt_close(&ns); continue; }
			if (slot == free_slot && !g_in[slot].ctrl && !g_in[slot].intr)
				g_in[slot].ts = lx_os_now_ns();
			memcpy(g_in[slot].a.b, pa.l2_bdaddr.b, 6);
			if (k == 0) {
				if (g_in[slot].ctrl) bt_close(&g_in[slot].ctrl);
				g_in[slot].ctrl = ns;
			} else {
				if (g_in[slot].intr) bt_close(&g_in[slot].intr);
				g_in[slot].intr = ns;
			}
			if (g_in[slot].ctrl && g_in[slot].intr) {
				bdaddr_t a = g_in[slot].a;
				struct socket *c = g_in[slot].ctrl, *in = g_in[slot].intr;
				g_in[slot].ctrl = g_in[slot].intr = NULL;
				g_in[slot].ts = 0;
				incoming_up(&a, c, in);
			}
		}
	}
}

// one data element: returns its payload, sets type and length
static const u8 *sdp_elem(const u8 *p, const u8 *end, int *type, int *len)
{
	int size, n;

	if (p >= end)
		return NULL;
	*type = *p >> 3;
	size = *p++ & 7;
	if (size < 5) {
		n = *type ? 1 << size : 0;
	} else {
		int w = 1 << (size - 5);

		if (w > 4 || end - p < w)
			return NULL;
		for (n = 0; w--;)
			n = n << 8 | *p++;
	}
	if (n < 0 || n > end - p)
		return NULL;
	*len = n;
	return p;
}

// the report descriptor inside HIDDescriptorList (0x0206)
static const u8 *sdp_hid_desc(const u8 *p, int n, int *dlen)
{
	const u8 *end = p + n, *q, *r, *qe;
	int i, type, len;

	for (i = 0; i + 3 < n; i++) {
		if (p[i] != 0x09 || p[i + 1] != 0x02 || p[i + 2] != 0x06)
			continue;
		q = sdp_elem(p + i + 3, end, &type, &len);	// list
		if (!q || type != 6)
			continue;
		q = sdp_elem(q, q + len, &type, &len);		// entry
		if (!q || type != 6)
			continue;
		qe = q + len;
		r = sdp_elem(q, qe, &type, &len);		// 0x22
		if (!r)
			continue;
		r = sdp_elem(r + len, qe, &type, &len);		// bytes
		if (!r || type != 4)
			continue;
		*dlen = len;
		return r;
	}
	return NULL;
}

static int sdp_fetch(struct bm_dev *d, u8 *out, int max)
{
	struct socket *s = l2_connect(d, 0x0001, BT_SECURITY_LOW);
	static u8 rsp[1024];
	u8 cont[17] = { 0 };
	int total = 0, tries, n, got, i;

	if (!s)
		return -1;
	for (tries = 0; tries < 32; tries++) {
		u8 req[48] = { 0x06, 0, 1, 0, 0,
			0x35, 3, 0x19, 0x11, 0x24,	// hid service
			0x03, 0xf0,			// max bytes
			0x35, 3, 0x09, 0x02, 0x06 };	// attribute
		int len = 17;

		memcpy(req + len, cont, cont[0] + 1);
		len += cont[0] + 1;
		put_unaligned_be16(len - 5, req + 3);
		if (bt_send(s, req, len) < 0)
			break;
		n = -EAGAIN;
		for (i = 0; i < 500 && n == -EAGAIN; i++) {
			pump();
			msleep(10);
			n = bt_recv(s, rsp, sizeof(rsp));
		}
		if (n < 8 || rsp[0] != 0x07)
			break;
		got = get_unaligned_be16(rsp + 5);
		if (got > n - 8 || total + got > max ||
		    rsp[7 + got] > 16 ||
		    8 + got + rsp[7 + got] > n)
			break;
		memcpy(out + total, rsp + 7, got);
		total += got;
		memcpy(cont, rsp + 7 + got, rsp[7 + got] + 1);
		if (!cont[0]) {
			bt_close(&s);
			return total;
		}
	}
	bt_close(&s);
	return -1;
}

static void hid_add(struct bm_dev *d, const u8 *desc, int dlen)
{
	struct hidp_connadd_req req = {};
	int rc;

	req.rd_data = (void *)desc;
	req.rd_size = dlen;
	addr_str(&d->a, req.name);
	req.parser = 0x0111;
	rc = hidp_connection_add(&req, d->ctrl, d->intr);
	if (rc) {
		ev("hidfail %d", rc);
		bt_close(&d->intr);
		bt_close(&d->ctrl);
		return;
	}
	d->connected = true;
}

static void le_retry_later(struct bm_dev *d)
{
	if (d && d->type && input_eligible(&d->a, d->type, NULL))
		d->retry_at = lx_os_now_ns() + 3000000000ull;
}

static void dev_connect(struct bm_dev *d)
{
	static u8 sdp[4096];
	const u8 *desc;
	char a[18];
	int n, dlen = 0;

	addr_str(&d->a, a);
	if (!input_eligible(&d->a, d->type, NULL)) {
		ev("failed %s not-paired", a);
		return;
	}
	if (d->type) {
		struct socket *att = l2_connect_att(d);

		if (!att) {
			ev("failed %s gatt", a);
			le_retry_later(d);
			return;
		}
		if (!input_eligible(&d->a, d->type, sock_hcon(att))) {
			ev("refused %s le-not-encrypted", a);
			bt_close(&att);
			disconnect_addr(&d->a, d->type, "le-not-encrypted");
			le_retry_later(d);
			return;
		}
		if (lx_bthogp_add(att, d->a.b, "Kurono LE HID", pump)) {
			ev("failed %s hogp", a);
			bt_close(&att);
			le_retry_later(d);
			return;
		}
		d->connected = true;
		d->retry_at = 0;
		ev("connected %s", a);
		return;
	}
	n = sdp_fetch(d, sdp, sizeof(sdp));
	desc = n > 0 ? sdp_hid_desc(sdp, n, &dlen) : NULL;
	if (!desc) {
		ev("failed %s no-hid-record %d", a, n);
		return;
	}
	d->ctrl = l2_connect(d, 0x0011, BT_SECURITY_MEDIUM);
	d->intr = d->ctrl ? l2_connect(d, 0x0013, BT_SECURITY_MEDIUM) : NULL;
	if (!d->intr) {
		bt_close(&d->ctrl);
		ev("failed %s channels", a);
		return;
	}
	if (!classic_link_authorized(&d->a, d->ctrl, d->intr)) {
		ev("refused %s link-not-authorized", a);
		bt_close(&d->ctrl);
		bt_close(&d->intr);
		disconnect_addr(&d->a, 0, "link-not-authorized");
		return;
	}
	save_rdesc(d, desc, dlen);
	hid_add(d, desc, dlen);
	if (d->connected)
		ev("connected %s", a);
}

/* ---- commands from the kernel ---- */


static void bt_test_addr(bdaddr_t *a, u8 n)
{
	memset(a, 0, sizeof(*a));
	a->b[0] = 0x40 + n; a->b[1] = 1; a->b[2] = 2;
	a->b[3] = 3; a->b[4] = 4; a->b[5] = 5;
}

static void bt_test_add_key(struct btk_store *s, const bdaddr_t *a, u8 type,
			    bool user_paired, u8 val)
{
	u8 v[16];

	memset(v, val, sizeof(v));
	if (!type) {
		lx_btkeys_link(s, a->b, 0, v, 0);
	} else {
		lx_btkeys_ltk(s, a->b, type, 0, 0, 16, 0, 0, v);
	}
	struct btk_dev *d = lx_btkeys_dev(s, a->b, type);
	if (d)
		d->paired_by_user = user_paired ? 1 : 0;
}

static void bt_policy_log(const char *name, bool ok)
{
	lx_log("[btpolicy] ");
	lx_log(ok ? "PASS " : "FAIL ");
	lx_log(name);
	lx_log("\n");
}

// in-container policy regression; command "selftest" starts it.
static void bt_policy_selftest(void)
{
	struct btk_store save_store = g_store;
	struct bt_pairing save_pair = g_pair;
	unsigned long save_gen = g_pair_gen;
	struct btk_store save_backup = g_pair_backup;
	bool save_backup_ok = g_pair_backup_ok;
	bool all = true;
	bdaddr_t A, B, X, Y;

	bt_test_addr(&A, 1); bt_test_addr(&B, 2);
	bt_test_addr(&X, 3); bt_test_addr(&Y, 4);

	// stored eligibility: user paired and a matching stored key
	memset(&g_store, 0, sizeof(g_store));
	bt_test_add_key(&g_store, &A, 0, true, 0x11);
	bt_test_add_key(&g_store, &B, 1, true, 0x22);
	bool ok = input_eligible(&A, 0, NULL) && input_eligible(&B, 1, NULL);
	bt_policy_log("stored classic and le eligible", ok); all &= ok;

	memset(&g_store, 0, sizeof(g_store));
	bt_test_add_key(&g_store, &A, 0, true, 0);
	g_store.link[0].val[0] = 0;
	ok = !input_eligible(&A, 0, NULL);
	bt_policy_log("spoofed classic no stored key refused", ok); all &= ok;

	memset(&g_store, 0, sizeof(g_store));
	{
		struct btk_dev *d = lx_btkeys_dev(&g_store, A.b, 1);
		if (d) d->paired_by_user = 1;
	}
	ok = !input_eligible(&A, 1, NULL);
	bt_policy_log("spoofed le no stored key refused", ok); all &= ok;

	memset(&g_store, 0, sizeof(g_store));
	bt_test_add_key(&g_store, &A, 0, false, 0x33);
	ok = !input_eligible(&A, 0, NULL);
	bt_policy_log("outgoing unpaired refused", ok); all &= ok;

	// late success A after pairing B started must not touch B
	memset(&g_store, 0, sizeof(g_store));
	memset(&g_pair, 0, sizeof(g_pair));
	g_pair.active = true; g_pair.a = B; g_pair.type = 0;
	g_pair.expires = lx_os_now_ns() + 60000000000ull;
	g_pair.gen = ++g_pair_gen;
	g_pair_backup = g_store;
	g_pair_backup_ok = true;
	{
		struct {
			struct mgmt_hdr h;
			struct mgmt_ev_cmd_complete cc;
			struct mgmt_rp_pair_device rp;
		} __attribute__((packed)) ev;
		memset(&ev, 0, sizeof(ev));
		ev.h.opcode = cpu_to_le16(MGMT_EV_CMD_COMPLETE);
		ev.cc.opcode = cpu_to_le16(MGMT_OP_PAIR_DEVICE);
		ev.cc.status = 0;
		bacpy(&ev.rp.addr.bdaddr, &A);
		ev.rp.addr.type = 0;
		mgmt_event((const u8 *)&ev, sizeof(ev));
		ok = g_pair.active && !bacmp(&g_pair.a, &B) &&
		     g_pair_backup_ok && g_store.ndev == 0 && g_store.nlink == 0;
		bt_policy_log("cancel A then pair B late A ignored", ok); all &= ok;
	}
	pair_clear("test");

	// pressing Pair again on the same device: the first pair's late
	// completion must not clear the second pairing.
	memset(&g_store, 0, sizeof(g_store));
	memset(&g_pair, 0, sizeof(g_pair));
	g_pair.active = true; g_pair.a = A; g_pair.type = 1;
	g_pair.expires = lx_os_now_ns() + 60000000000ull;
	g_pair.gen = ++g_pair_gen;
	g_pair_backup = g_store;
	g_pair_backup_ok = true;
	pair_q_push(g_pair.gen);
	pair_clear("superseded");
	g_pair.active = true; g_pair.a = A; g_pair.type = 1;
	g_pair.expires = lx_os_now_ns() + 60000000000ull;
	g_pair.gen = ++g_pair_gen;
	g_pair_backup = g_store;
	g_pair_backup_ok = true;
	pair_q_push(g_pair.gen);
	{
		struct {
			struct mgmt_hdr h;
			struct mgmt_ev_cmd_complete cc;
			struct mgmt_rp_pair_device rp;
		} __attribute__((packed)) ev;
		unsigned long gen2 = g_pair.gen;

		memset(&ev, 0, sizeof(ev));
		ev.h.opcode = cpu_to_le16(MGMT_EV_CMD_COMPLETE);
		ev.cc.opcode = cpu_to_le16(MGMT_OP_PAIR_DEVICE);
		ev.cc.status = 5;
		bacpy(&ev.rp.addr.bdaddr, &A);
		ev.rp.addr.type = 1;
		mgmt_event((const u8 *)&ev, sizeof(ev));
		ok = g_pair.active && g_pair.gen == gen2 && !bacmp(&g_pair.a, &A);
		bt_policy_log("first pair completion did not abort second", ok); all &= ok;
		ev.cc.status = 0;
		mgmt_event((const u8 *)&ev, sizeof(ev));
	}
	pair_clear("test");

	// forgetting X during a failed pair of Y keeps X forgotten
	memset(&g_store, 0, sizeof(g_store));
	bt_test_add_key(&g_store, &X, 0, true, 0x44);
	memset(&g_pair, 0, sizeof(g_pair));
	g_pair.active = true; g_pair.a = Y; g_pair.type = 0;
	g_pair.expires = lx_os_now_ns() + 60000000000ull;
	g_pair.gen = ++g_pair_gen;
	g_pair_backup = g_store;
	g_pair_backup_ok = true;
	bt_test_add_key(&g_store, &Y, 0, true, 0x55);
	lx_btkeys_forget(&g_store, X.b);
	pair_clear("failed");
	ok = !g_pair.active && !store_dev(&X, 0) && !store_dev(&Y, 0) &&
	     !store_link(&X) && !store_link(&Y);
	bt_policy_log("forget X during failed pair Y kept forgotten", ok); all &= ok;

	// a key change for X during pairing Y is refused; Y stays active
	memset(&g_store, 0, sizeof(g_store));
	bt_test_add_key(&g_store, &X, 0, true, 0x66);
	memset(&g_pair, 0, sizeof(g_pair));
	g_pair.active = true; g_pair.a = Y; g_pair.type = 0;
	g_pair.expires = lx_os_now_ns() + 60000000000ull;
	g_pair.gen = ++g_pair_gen;
	g_pair_backup = g_store;
	g_pair_backup_ok = true;
	{
		struct {
			struct mgmt_hdr h;
			struct mgmt_ev_new_link_key k;
		} __attribute__((packed)) ev;
		memset(&ev, 0, sizeof(ev));
		ev.h.opcode = cpu_to_le16(MGMT_EV_NEW_LINK_KEY);
		ev.k.store_hint = 1;
		bacpy(&ev.k.key.addr.bdaddr, &X);
		ev.k.key.addr.type = 0;
		ev.k.key.type = 0x05;
		memset(ev.k.key.val, 0x77, 16);
		mgmt_event((const u8 *)&ev, sizeof(ev));
		struct btk_link *lk = store_link(&X);
		ok = lk && lk->val[0] == 0x66 && g_pair.active &&
		     !bacmp(&g_pair.a, &Y) && g_pair_backup_ok;
		bt_policy_log("second device pairing window refused", ok); all &= ok;
	}
	pair_clear("test");

	memset(&g_store, 0, sizeof(g_store));
	g_pair = save_pair;
	g_pair_gen = save_gen;
	g_pair_backup = save_backup;
	g_pair_backup_ok = save_backup_ok;
	g_store = save_store;
	lx_log(all ? "[btpolicy] ALL PASS\n" : "[btpolicy] FAILED\n");
}

static int parse_addr(const char *s, bdaddr_t *a)
{
	unsigned int v[6], i;

	if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[5], &v[4], &v[3], &v[2], &v[1], &v[0]) != 6)
		return -1;
	for (i = 0; i < 6; i++)
		a->b[i] = v[i];
	return 0;
}

static void command(char *line)
{
	char *verb = strsep(&line, " ");
	char *arg = line ? strsep(&line, " ") : NULL;
	struct bm_dev *d = NULL;
	struct mgmt_addr_info ai = {};
	bdaddr_t a;
	u8 val = arg && arg[0] == '1';

	if (arg && strlen(arg) == 17 && !parse_addr(arg, &a)) {
		d = dev_get(&a, 0);
		if (!d)
			return;
		bacpy(&ai.bdaddr, &d->a);
		ai.type = d->type;
	}
	if (!strcmp(verb, "power")) {
		if (val) {
			mgmt_mode(MGMT_OP_SET_SSP, 1);
			mgmt_mode(MGMT_OP_SET_LE, 1);
			mgmt_mode(MGMT_OP_SET_SECURE_CONN, 1);
			mgmt_mode(MGMT_OP_SET_CONNECTABLE, 1);
			mgmt_mode(MGMT_OP_SET_IO_CAPABILITY, 4);
		} else {
			pair_clear("poweroff");
		}
		mgmt_mode(MGMT_OP_SET_POWERED, val);
	} else if (!strcmp(verb, "scan")) {
		struct bm_dev *x;

		if (val)
			for (x = devs; x < devs + MAXDEV; x++)
				x->reported = false;
		mgmt_mode(val ? MGMT_OP_START_DISCOVERY : MGMT_OP_STOP_DISCOVERY, 7);
	} else if (!strcmp(verb, "selftest")) {
		bt_policy_selftest();
	} else if (!d) {
		return;
	} else if (!strcmp(verb, "pair")) {
		struct mgmt_cp_pair_device cp = { .addr = ai, .io_cap = 4 };
		char sa[18];

		addr_str(&d->a, sa);
		if (g_pair.active) {
			struct mgmt_addr_info old = { .bdaddr = g_pair.a, .type = g_pair.type };
			mgmt_cmd(MGMT_OP_CANCEL_PAIR_DEVICE, 0, &old, sizeof(old));
			pair_clear("superseded");
		}
		g_pair.active = true;
		bacpy(&g_pair.a, &d->a);
		g_pair.type = d->type;
		g_pair.expires = lx_os_now_ns() + 60000000000ull;
		g_pair.gen = ++g_pair_gen;
		g_pair_backup = g_store;
		g_pair_backup_ok = true;
		ev("pairing %s gen=%lu", sa, g_pair.gen);
		pair_bondable(true);
		pair_q_push(g_pair.gen);
		mgmt_cmd(MGMT_OP_PAIR_DEVICE, 0, &cp, sizeof(cp));
	} else if (!strcmp(verb, "confirm")) {
		val = line && line[0] == '1';
		if (!pairing_match(&d->a, d->type)) val = false;
		mgmt_cmd(val ? MGMT_OP_USER_CONFIRM_REPLY :
			 MGMT_OP_USER_CONFIRM_NEG_REPLY, 0, &ai, sizeof(ai));
	} else if (!strcmp(verb, "passkey") && line) {
		struct mgmt_cp_user_passkey_reply cp = { .addr = ai };
		unsigned int k = 0;

		if (pairing_match(&d->a, d->type) && !kstrtouint(line, 10, &k)) {
			cp.passkey = cpu_to_le32(k);
			mgmt_cmd(MGMT_OP_USER_PASSKEY_REPLY, 0, &cp, sizeof(cp));
		} else {
			mgmt_cmd(MGMT_OP_USER_PASSKEY_NEG_REPLY, 0, &ai, sizeof(ai));
		}
	} else if (!strcmp(verb, "pin") && line) {
		struct mgmt_cp_pin_code_reply cp = { .addr = ai };

		cp.pin_len = min_t(size_t, strlen(line), sizeof(cp.pin_code));
		memcpy(cp.pin_code, line, cp.pin_len);
		if (pairing_match(&d->a, d->type))
			mgmt_cmd(MGMT_OP_PIN_CODE_REPLY, 0, &cp, sizeof(cp));
		else
			mgmt_cmd(MGMT_OP_PIN_CODE_NEG_REPLY, 0, &ai, sizeof(ai));
	} else if (!strcmp(verb, "connect")) {
		char sa[18];

		addr_str(&d->a, sa);
		if (!input_eligible(&d->a, d->type, NULL)) {
			ev("failed %s connect not-paired", sa);
			return;
		}
		if (!d->connected)
			dev_connect(d);
	} else if (!strcmp(verb, "forget")) {
		struct mgmt_cp_unpair_device cp = { .addr = ai, .disconnect = 1 };
		char sa[18];

		if (pairing_match(&d->a, d->type))
			pair_clear("forgotten");
		mgmt_cmd(MGMT_OP_UNPAIR_DEVICE, 0, &cp, sizeof(cp));
		addr_str(&d->a, sa);
		lx_btkeys_forget(&g_store, d->a.b);
		ksave();
		d->paired = false;
		d->connected = false;
		ev("forgotten %s", sa);
	}
}

static void restore_keys(void)
{
	u8 lbuf[1024];
	int nl = 0, nt = 0, ni = 0, i;

	for (i = 0; i < g_store.nlink; i++) {
		struct btk_link *k = &g_store.link[i];
		bdaddr_t a;
		memcpy(a.b, k->addr, 6);
		if (!input_eligible(&a, 0, NULL))
			continue;
		if (!nl) {
			struct mgmt_cp_load_link_keys h = { .debug_keys = 0 };
			memcpy(lbuf, &h, sizeof(h));
		}
		struct mgmt_link_key_info *ki = (void *)(lbuf + sizeof(struct mgmt_cp_load_link_keys));
		memset(&ki[nl], 0, sizeof(ki[nl]));
		memcpy(ki[nl].addr.bdaddr.b, k->addr, 6);
		ki[nl].addr.type = k->atype;
		ki[nl].type = k->type;
		memcpy(ki[nl].val, k->val, 16);
		ki[nl].pin_len = k->pin_len;
		nl++;
	}
	if (nl) {
		struct mgmt_cp_load_link_keys h = { .debug_keys = 0,
			.key_count = cpu_to_le16((u16)nl) };
		memcpy(lbuf, &h, sizeof(h));
		mgmt_cmd(MGMT_OP_LOAD_LINK_KEYS, 0, lbuf, sizeof(h) +
			 (u16)(nl * sizeof(struct mgmt_link_key_info)));
		g_restore_pending++;
	}
	for (i = 0; i < g_store.nltk; i++) {
		struct btk_ltk *k = &g_store.ltk[i];
		bdaddr_t a;
		memcpy(a.b, k->addr, 6);
		if (input_eligible(&a, k->atype, NULL) == false)
			continue;
		if (!nt) {
			struct mgmt_cp_load_long_term_keys h = {};
			memcpy(lbuf, &h, sizeof(h));
		}
		struct mgmt_ltk_info *ki = (void *)(lbuf + sizeof(struct mgmt_cp_load_long_term_keys));
		memset(&ki[nt], 0, sizeof(ki[nt]));
		memcpy(ki[nt].addr.bdaddr.b, k->addr, 6);
		ki[nt].addr.type = k->atype;
		ki[nt].type = k->type;
		ki[nt].initiator = k->initiator;
		ki[nt].enc_size = k->enc_size;
		ki[nt].ediv = cpu_to_le16(k->ediv);
		ki[nt].rand = cpu_to_le64(k->rand);
		memcpy(ki[nt].val, k->val, 16);
		nt++;
	}
	if (nt) {
		struct mgmt_cp_load_long_term_keys h = {
			.key_count = cpu_to_le16((u16)nt) };
		memcpy(lbuf, &h, sizeof(h));
		mgmt_cmd(MGMT_OP_LOAD_LONG_TERM_KEYS, 0, lbuf, sizeof(h) +
			 (u16)(nt * sizeof(struct mgmt_ltk_info)));
		g_restore_pending++;
	}
	for (i = 0; i < g_store.nirk; i++) {
		struct btk_irk *k = &g_store.irk[i];
		bdaddr_t a;
		memcpy(a.b, k->addr, 6);
		if (!input_eligible(&a, k->atype, NULL))
			continue;
		if (!ni) {
			struct mgmt_cp_load_irks h = {};
			memcpy(lbuf, &h, sizeof(h));
		}
		struct mgmt_irk_info *ki = (void *)(lbuf + sizeof(struct mgmt_cp_load_irks));
		memset(&ki[ni], 0, sizeof(ki[ni]));
		memcpy(ki[ni].addr.bdaddr.b, k->addr, 6);
		ki[ni].addr.type = k->atype;
		memcpy(ki[ni].val, k->val, 16);
		ni++;
	}
	{
		struct mgmt_cp_load_irks h = {
			.irk_count = cpu_to_le16((u16)ni) };
		memcpy(lbuf, &h, sizeof(h));
		mgmt_cmd(MGMT_OP_LOAD_IRKS, 0, lbuf, sizeof(h) +
			 (u16)(ni * sizeof(struct mgmt_irk_info)));
		g_restore_pending++;
	}
	for (i = 0; i < 200 && g_restore_pending > 0; i++) {
		pump();
		msleep(10);
	}
	ev("loaded keys link=%d ltk=%d irk=%d", nl, nt, ni);
	for (i = 0; i < g_store.ndev; i++) {
		struct btk_dev *k = &g_store.dev[i];
		bdaddr_t a;
		memcpy(a.b, k->addr, 6);
		if (!input_eligible(&a, k->atype, NULL))
			continue;
		struct bm_dev *d = dev_get(&a, k->atype);

		if (!d) continue;
		d->paired = true;
		if (k->name[0]) dev_nm(d, k->name);
		if (d->connected) continue;
		{
			char an[18];
			addr_str(&d->a, an);
			ev("known %s %u %s", an, d->type, d->name);
			ev("reconnect %s", an);
			dev_connect(d);
		}
	}
}

static int btmgr_thread(void *unused)
{
	struct sockaddr_hci sa = { .hci_family = AF_BLUETOOTH,
		.hci_dev = HCI_DEV_NONE, .hci_channel = HCI_CHANNEL_CONTROL };
	static char line[256];
	unsigned int tick = 0;
	long n;
	int rc;

	if (input_register_handler(&in_handler))
		ev("noinput");
	if (lx_btkeys_load(&g_store))
		lx_btkeys_reset(&g_store);
	g_store_ok = true;
	mgmt = bt_socket(SOCK_RAW, BTPROTO_HCI);
	rc = mgmt ? mgmt->ops->bind(mgmt, (struct sockaddr *)&sa, sizeof(sa)) : -1;
	if (rc) {
		ev("nomgmt %d", rc);
		return 0;
	}
	g_l11 = l2_listen(0x0011);
	g_l13 = l2_listen(0x0013);
	while (!kthread_should_stop()) {
		if (!ready && tick % 20 == 0)
			mgmt_cmd(MGMT_OP_READ_INFO, 0, NULL, 0);
		if (g_pair.active && lx_os_now_ns() >= g_pair.expires) {
			struct mgmt_addr_info ai = { .bdaddr = g_pair.a, .type = g_pair.type };
			char sa[18];

			addr_str(&g_pair.a, sa);
			mgmt_cmd(MGMT_OP_CANCEL_PAIR_DEVICE, 0, &ai, sizeof(ai));
			ev("failed %s pair 20 gen=%lu", sa, g_pair.gen);
			pair_clear("timeout");
		}
		pump();
		if (g_need_restore) {
			g_need_restore = false;
			restore_keys();
		}
		if (g_store_dirty) {
			g_store_dirty = false;
			ksave();
		}
		if (g_reconnect_dev) {
			struct bm_dev *rd = g_reconnect_dev;
			g_reconnect_dev = NULL;
			if (rd->used && !rd->connected)
				dev_connect(rd);
		}
		{
			unsigned long long now = lx_os_now_ns();
			for (int di = 0; di < MAXDEV; di++) {
				struct bm_dev *rd = &devs[di];
				if (!rd->used || !rd->type || rd->connected || !rd->retry_at ||
				    now < rd->retry_at ||
				    !input_eligible(&rd->a, rd->type, NULL))
					continue;
				rd->retry_at = now + 5000000000ull;
				dev_connect(rd);
				break;
			}
		}
		n = lx_broker_call(LX_KLD_OP_BT_CMD, (unsigned long)line,
				   sizeof(line) - 1, 0, 0);
		if (n > 0 && n < (long)sizeof(line)) {
			line[n] = 0;
			command(line);
		}
		tick++;
		msleep(10);
	}
	return 0;
}

int lx_btmgr_start(void)
{
	return IS_ERR(kthread_run(btmgr_thread, NULL, "btmgr")) ? -ENOMEM : 0;
}
