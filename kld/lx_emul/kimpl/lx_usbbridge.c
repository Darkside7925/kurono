// lx_emul: a virtual usb host controller whose one port is a device the
// kernel's native xhci driver lends to this container. the upstream usbcore
// enumerates it and the class driver (btusb, uvcvideo) drives it unchanged;
// every urb becomes a broker request and completes when the kernel reaps it.
//

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/usb/hcd.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/unaligned.h>

#include "lx_kshim.h"
#include "lx_broker.h"

#define UB_SLOTS   48
#define UB_DATA    (128 * 1024)
#define UB_PKTS    32
enum {
	UB_CONTROL = 0, UB_INTR_IN = 1, UB_BULK_IN = 2, UB_BULK_OUT = 3,
	UB_CONFIG = 4, UB_CLEAR_HALT = 5, UB_ISOCH_IN = 6, UB_ISOCH_OUT = 7,
	UB_SET_ALT = 8
};

struct ub_pkt {
	u32 offset;
	u32 length;
};
struct ub_pkt_done {
	u32 actual;
	s32 status;
};
struct ub_req {
	u64 tag;
	u8 kind, ep;
	u16 pad;
	u32 len;
	u64 data_va;
	u8 setup[8];
	u32 npkt;
	u32 pad2;
	struct ub_pkt pkt[UB_PKTS];
};
struct ub_done {
	u64 tag;
	s32 status;
	u32 actual;
	u32 npkt;
	u32 pad;
	struct ub_pkt_done pkt[UB_PKTS];
};
struct ub_info {
	u32 speed;
	u16 vendor, product;
};

struct ub_urb {
	struct urb *urb;	// null = free slot
	u32 gen;
	bool sent;		// the kernel holds it
	bool finish;		// complete from the poll thread with status
	int status;
};

static struct ub_urb ub_tab[UB_SLOTS];
static DEFINE_SPINLOCK(ub_lock);
static struct usb_hcd *ub_hcd;
static struct ub_info ub_dev;
static u32 ub_port_status, ub_port_change;
static bool ub_gone;
static u8 ub_reapbuf[sizeof(struct ub_done) + UB_DATA];

static u64 ub_tag(int i) { return ((u64)ub_tab[i].gen << 16) | (u64)i; }

static int ub_kind_of(struct urb *urb, u8 *ep)
{
	*ep = usb_pipeendpoint(urb->pipe) | (usb_pipein(urb->pipe) ? 0x80 : 0);
	if (usb_pipeisoc(urb->pipe))
		return usb_pipein(urb->pipe) ? UB_ISOCH_IN : UB_ISOCH_OUT;
	if (usb_pipeint(urb->pipe))
		return usb_pipein(urb->pipe) ? UB_INTR_IN : -EPIPE;
	if (usb_pipebulk(urb->pipe))
		return usb_pipein(urb->pipe) ? UB_BULK_IN : UB_BULK_OUT;
	return -ENOSYS;
}

// fill the isoc packet table from the urb's frame descriptors
static int ub_fill_pkts(struct urb *urb, struct ub_req *rq)
{
	u32 n = urb->number_of_packets;
	if (!usb_pipeisoc(urb->pipe)) {
		rq->npkt = 0;
		return 0;
	}
	if (n == 0 || n > UB_PKTS || urb->transfer_buffer_length > UB_DATA)
		return -EINVAL;
	for (u32 i = 0; i < n; i++) {
		u32 o = urb->iso_frame_desc[i].offset;
		u32 l = urb->iso_frame_desc[i].length;
		if (o > urb->transfer_buffer_length || l > urb->transfer_buffer_length - o)
			return -EINVAL;
		if (l > 65536)
			return -EINVAL;
		rq->pkt[i].offset = o;
		rq->pkt[i].length = l;
	}
	rq->npkt = n;
	return 0;
}

// hand one slot to the kernel. ub_lock not held.
static void ub_send(int i)
{
	struct urb *urb = ub_tab[i].urb;
	struct ub_req rq;
	u8 ep = 0;
	int kind;
	long rc;

	memset(&rq, 0, sizeof(rq));
	rq.tag = ub_tag(i);
	if (usb_pipecontrol(urb->pipe)) {
		const struct usb_ctrlrequest *s = (const void *)urb->setup_packet;
		u16 wv = le16_to_cpu(s->wValue), wi = le16_to_cpu(s->wIndex);

		kind = UB_CONTROL;
		memcpy(rq.setup, s, 8);
		if (s->bRequestType == 0 && s->bRequest == USB_REQ_SET_ADDRESS) {
			// the native driver addressed it already
			ub_tab[i].finish = true;
			ub_tab[i].status = 0;
			return;
		}
		if (s->bRequestType == 0 && s->bRequest == USB_REQ_SET_CONFIGURATION) {
			kind = UB_CONFIG;
		} else if (s->bRequestType == 1 && s->bRequest == USB_REQ_SET_INTERFACE) {
			kind = UB_SET_ALT;
		} else if (s->bRequestType == 2 && s->bRequest == USB_REQ_CLEAR_FEATURE) {
			kind = UB_CLEAR_HALT;
			ep = wi & 0xff;
		}
		rq.len = min_t(u32, urb->transfer_buffer_length, UB_DATA);
	} else {
		kind = ub_kind_of(urb, &ep);
		if (kind < 0) {
			ub_tab[i].finish = true;
			ub_tab[i].status = kind;
			return;
		}
		if (ub_fill_pkts(urb, &rq) < 0) {
			ub_tab[i].finish = true;
			ub_tab[i].status = -EINVAL;
			return;
		}
		rq.len = min_t(u32, urb->transfer_buffer_length, UB_DATA);
	}
	rq.kind = kind;
	rq.ep = ep;
	rq.data_va = kind == UB_SET_ALT ? 0 : (unsigned long)urb->transfer_buffer;
	ub_tab[i].sent = true;
	rc = lx_broker_call(LX_KLD_OP_USB_SUBMIT, (unsigned long)&rq, 0, 0, 0);
	if (rc == -EAGAIN) {
		ub_tab[i].sent = false;		// retried by the poll thread
	} else if (rc < 0) {
		ub_tab[i].sent = false;
		ub_tab[i].finish = true;
		ub_tab[i].status = rc;
	}
}

static int ub_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
	unsigned long f;
	int i, rc;

	if (urb->transfer_buffer_length > UB_DATA)
		return -EMSGSIZE;
	if (usb_pipeisoc(urb->pipe)) {
		if (urb->number_of_packets <= 0 || urb->number_of_packets > UB_PKTS)
			return -EINVAL;
		for (i = 0; i < urb->number_of_packets; i++) {
			u32 o = urb->iso_frame_desc[i].offset;
			u32 l = urb->iso_frame_desc[i].length;
			if (o > urb->transfer_buffer_length ||
			    l > urb->transfer_buffer_length - o || l > 65536)
				return -EINVAL;
		}
	}
	spin_lock_irqsave(&ub_lock, f);
	for (i = 0; i < UB_SLOTS; i++)
		if (!ub_tab[i].urb)
			break;
	if (i == UB_SLOTS) {
		spin_unlock_irqrestore(&ub_lock, f);
		return -ENOMEM;
	}
	rc = usb_hcd_link_urb_to_ep(hcd, urb);
	if (rc) {
		spin_unlock_irqrestore(&ub_lock, f);
		return rc;
	}
	ub_tab[i].urb = urb;
	ub_tab[i].gen++;
	ub_tab[i].sent = false;
	ub_tab[i].finish = false;
	urb->hcpriv = &ub_tab[i];
	ub_send(i);
	spin_unlock_irqrestore(&ub_lock, f);
	return 0;
}

static int ub_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
	unsigned long f;
	int rc, i;

	spin_lock_irqsave(&ub_lock, f);
	rc = usb_hcd_check_unlink_urb(hcd, urb, status);
	if (rc) {
		spin_unlock_irqrestore(&ub_lock, f);
		return rc;
	}
	for (i = 0; i < UB_SLOTS; i++) {
		if (ub_tab[i].urb != urb)
			continue;
		if (ub_tab[i].sent && !usb_pipecontrol(urb->pipe)) {
			u8 ep = usb_pipeendpoint(urb->pipe) | (usb_pipein(urb->pipe) ? 0x80 : 0);

			lx_broker_call(LX_KLD_OP_USB_CANCEL, ep, 0, 0, 0);
		}
		// a later completion of this tag is ignored
		ub_tab[i].gen++;
		ub_tab[i].sent = false;
		ub_tab[i].finish = true;
		ub_tab[i].status = urb->unlinked;
	}
	spin_unlock_irqrestore(&ub_lock, f);
	return 0;
}

// give one urb back to usbcore
static void ub_complete(int i, int status, const u8 *data, u32 actual, const struct ub_done *d)
{
	unsigned long f;
	struct urb *urb;

	spin_lock_irqsave(&ub_lock, f);
	urb = ub_tab[i].urb;
	if (!urb) {
		spin_unlock_irqrestore(&ub_lock, f);
		return;
	}
	if (status == 0) {
		if (usb_pipeisoc(urb->pipe)) {
			u32 total = 0, off = 0;
			for (u32 k = 0; k < urb->number_of_packets; k++) {
				struct usb_iso_packet_descriptor *fd = &urb->iso_frame_desc[k];
				if (d && k < d->npkt) {
					fd->status = d->pkt[k].status;
					fd->actual_length = d->pkt[k].actual;
					if (usb_pipein(urb->pipe) && d->pkt[k].status == 0 &&
					    d->pkt[k].actual && data && off + d->pkt[k].actual <= actual) {
						memcpy(urb->transfer_buffer + fd->offset,
						       data + off, d->pkt[k].actual);
						off += d->pkt[k].actual;
					}
					total += fd->actual_length;
				} else {
					fd->status = -EPROTO;
					fd->actual_length = 0;
				}
			}
			urb->actual_length = total;
		} else {
			urb->actual_length = min_t(u32, actual, urb->transfer_buffer_length);
			if (data && usb_pipein(urb->pipe) && urb->actual_length)
				memcpy(urb->transfer_buffer, data, urb->actual_length);
		}
	} else if (usb_pipeisoc(urb->pipe)) {
		urb->actual_length = 0;
		for (u32 k = 0; k < urb->number_of_packets; k++) {
			urb->iso_frame_desc[k].status = status;
			urb->iso_frame_desc[k].actual_length = 0;
		}
	}
	ub_tab[i].urb = NULL;
	ub_tab[i].gen++;
	usb_hcd_unlink_urb_from_ep(ub_hcd, urb);
	spin_unlock(&ub_lock);
	usb_hcd_giveback_urb(ub_hcd, urb, status);
	local_irq_restore(f);
}

// btusb's lx_main exits for the kernel to release the bridge and relaunch on
// replug; uvc reconnects in place with ub_reconnect below.
static int ub_reconnect_in_place(void)
{
#ifdef KBUILD_MODNAME
	return KBUILD_MODNAME[0] != 'b';
#else
	return 1;
#endif
}

int lx_usbbridge_gone(void)
{
#ifdef KLD_DRIVER_NAME
	if (KLD_DRIVER_NAME[0] != 'b')
		return 0;
#endif
	return ub_gone ? 1 : 0;
}

static void ub_disconnect(void)
{
	if (ub_gone)
		return;
	ub_gone = true;
	ub_port_status &= ~(USB_PORT_STAT_CONNECTION | USB_PORT_STAT_ENABLE);
	ub_port_change |= USB_PORT_STAT_C_CONNECTION;
	usb_hcd_poll_rh_status(ub_hcd);
	if (!ub_reconnect_in_place()) {
		extern void lx_os_exit(int rc);
		lx_log("[usbbridge] unplugged; exiting for replug\n");
		lx_os_exit(0);
	}
}

// the device was unplugged: ask the kernel for another one and put it on the
// same root hub port, so uvcvideo binds again without restarting the container.
static int ub_reconnect(void)
{
	long rc;
	for (int tries = 0; tries < 2000; tries++) {
		rc = lx_broker_call(LX_KLD_OP_USB_OPEN, (unsigned long)&ub_dev, 0, 0, 0);
		if (rc != -EAGAIN)
			break;
		usleep_range(1000, 2000);
	}
	if (rc < 0)
		return (int)rc;
	ub_gone = false;
	ub_port_status = USB_PORT_STAT_POWER | USB_PORT_STAT_CONNECTION;
	ub_port_change = USB_PORT_STAT_C_CONNECTION;
	usb_hcd_poll_rh_status(ub_hcd);
	lx_log("[usbbridge] device reconnected\n");
	return 0;
}

static int ub_thread(void *arg)
{
	unsigned long idle = 0;

	while (!kthread_should_stop()) {
		bool busy = false;
		int i;

		for (;;) {
			long rc = lx_broker_call(LX_KLD_OP_USB_REAP, (unsigned long)ub_reapbuf,
						 sizeof(ub_reapbuf), 0, 0);
			struct ub_done *d = (void *)ub_reapbuf;

			if (rc == -ENODEV)
				ub_disconnect();
			if (rc != 1)
				break;
			busy = true;
			i = d->tag & 0xffff;
			if (i >= UB_SLOTS || d->tag != ub_tag(i) || !ub_tab[i].urb)
				continue;
			if (d->status == -ECONNRESET) {
				// another urb's unlink stopped the endpoint: queue again
				ub_tab[i].sent = false;
				continue;
			}
			ub_complete(i, d->status, ub_reapbuf + sizeof(*d), d->actual, d);
		}
		for (i = 0; i < UB_SLOTS; i++) {
			if (!ub_tab[i].urb)
				continue;
			if (ub_tab[i].finish) {
				ub_complete(i, ub_tab[i].status, NULL, 0, NULL);
				busy = true;
			} else if (ub_gone) {
				ub_complete(i, -ENODEV, NULL, 0, NULL);
			} else if (!ub_tab[i].sent) {
				unsigned long f;

				spin_lock_irqsave(&ub_lock, f);
				if (ub_tab[i].urb && !ub_tab[i].sent && !ub_tab[i].finish)
					ub_send(i);
				spin_unlock_irqrestore(&ub_lock, f);
			}
		}
		if (ub_gone && !busy && ub_reconnect_in_place()) {
			if (idle == 0 || (idle % 32) == 0) ub_reconnect();
		}
		// 1 ms while traffic flows, 6 ms when quiet
		idle = busy ? 0 : idle + 1;
		usleep_range(idle < 100 ? 1000 : 6000, idle < 100 ? 1500 : 7000);
	}
	return 0;
}

// the one port root hub

static int ub_hub_status_data(struct usb_hcd *hcd, char *buf)
{
	if (!ub_port_change)
		return 0;
	buf[0] = 1 << 1;
	return 1;
}

static int ub_hub_control(struct usb_hcd *hcd, u16 type, u16 value, u16 index,
			  char *buf, u16 length)
{
	switch (type) {
	case ClearHubFeature:
	case SetHubFeature:
		return 0;
	case GetHubDescriptor: {
		struct usb_hub_descriptor *d = (void *)buf;

		memset(d, 0, 9);
		d->bDescLength = 9;
		d->bDescriptorType = USB_DT_HUB;
		d->bNbrPorts = 1;
		d->wHubCharacteristics = cpu_to_le16(HUB_CHAR_INDV_PORT_LPSM);
		return 0;
	}
	case GetHubStatus:
		memset(buf, 0, 4);
		return 0;
	case GetPortStatus:
		if (index != 1)
			return -EPIPE;
		put_unaligned_le16(ub_port_status, buf);
		put_unaligned_le16(ub_port_change, buf + 2);
		return 0;
	case ClearPortFeature:
		if (value >= USB_PORT_FEAT_C_CONNECTION)
			ub_port_change &= ~(1u << (value - USB_PORT_FEAT_C_CONNECTION));
		else if (value == USB_PORT_FEAT_ENABLE)
			ub_port_status &= ~USB_PORT_STAT_ENABLE;
		return 0;
	case SetPortFeature:
		if (value == USB_PORT_FEAT_RESET && !ub_gone) {
			ub_port_status |= USB_PORT_STAT_ENABLE;
			ub_port_status &= ~(USB_PORT_STAT_LOW_SPEED | USB_PORT_STAT_HIGH_SPEED);
			if (ub_dev.speed == 2)
				ub_port_status |= USB_PORT_STAT_LOW_SPEED;
			else if (ub_dev.speed >= 3)
				ub_port_status |= USB_PORT_STAT_HIGH_SPEED;
			ub_port_change |= USB_PORT_STAT_C_RESET;
		} else if (value == USB_PORT_FEAT_POWER) {
			ub_port_status |= USB_PORT_STAT_POWER;
		}
		return 0;
	}
	return -EPIPE;
}

static int ub_start(struct usb_hcd *hcd)
{
	hcd->state = HC_STATE_RUNNING;
	hcd->uses_new_polling = 1;
	return 0;
}

static void ub_stop(struct usb_hcd *hcd) { }

static int ub_frame(struct usb_hcd *hcd) { return 0; }

static struct hc_driver ub_hc_driver = {
	.description = "kld-usbbridge",
	.product_desc = "Kurono usb bridge",
	.flags = HCD_USB2,
	.start = ub_start,
	.stop = ub_stop,
	.urb_enqueue = ub_urb_enqueue,
	.urb_dequeue = ub_urb_dequeue,
	.get_frame_number = ub_frame,
	.hub_status_data = ub_hub_status_data,
	.hub_control = ub_hub_control,
};

static void ub_dev_release(struct device *dev) { kfree(dev); }
// the hub code names the controller's driver
static struct device_driver ub_drv = { .name = "kld-usbbridge" };

// take the device and put it on a new bus. 0, or a negative errno when the
// kernel has nothing to lend.
int lx_usbbridge_start(void)
{
	struct device *dev;
	long rc = -EAGAIN;

	for (int tries = 0; tries < 2000; tries++) {
		rc = lx_broker_call(LX_KLD_OP_USB_OPEN, (unsigned long)&ub_dev, 0, 0, 0);
		if (rc != -EAGAIN)
			break;
		usleep_range(1000, 2000);
	}
	if (rc < 0)
		return rc;
	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	device_initialize(dev);
	dev_set_name(dev, "kld-usbbridge");
	dev->release = ub_dev_release;
	rc = device_add(dev);
	if (rc)
		return rc;
	dev->driver = &ub_drv;
	// a full speed device needs a full speed root hub: a high speed one would
	// ask for a transaction translator
	if (ub_dev.speed < 3)
		ub_hc_driver.flags = HCD_USB11;
	ub_hcd = usb_create_hcd(&ub_hc_driver, dev, "kld-usbbridge");
	if (!ub_hcd)
		return -ENOMEM;
	ub_port_status = USB_PORT_STAT_POWER | USB_PORT_STAT_CONNECTION;
	ub_port_change = USB_PORT_STAT_C_CONNECTION;
	rc = usb_add_hcd(ub_hcd, 0, 0);
	if (rc)
		return rc;
	if (IS_ERR(kthread_run(ub_thread, NULL, "usbbridge")))
		return -ENOMEM;
	usb_hcd_poll_rh_status(ub_hcd);
	lx_log("[usbbridge] device ");
	lx_log_u(ub_dev.vendor);
	lx_log(":");
	lx_log_u(ub_dev.product);
	lx_log(" on the bus\n");
	return 0;
}
