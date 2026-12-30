// lx_emul: the XDP rx-queue info helpers a driver calls while it sets up and
// tears down its receive rings.
//
// Nothing here runs in the packet path: this container has no XDP program and
// no bpf. The upstream definitions live in net/core/xdp.c, which a family does
// not link (it pulls in the whole bpf/page_pool stack); the state machine they
// implement is small and is reproduced here exactly as Linux's own code does
// it, so a driver that registers its rx queue (igb: igb_configure_rx_ring and
// igb_setup_rx_resources) and later unregisters it sees the states it expects.
//
// The reg_state values are the ones net/core/xdp.c defines locally (they are
// not in a public header): NEW 0, REGISTERED 1, UNREGISTERED 2, UNUSED 3.
//

#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/filter.h>
#include <net/xdp.h>

#include "lx_kshim.h"

#define LX_XDP_REG_NEW          0x0
#define LX_XDP_REG_REGISTERED   0x1
#define LX_XDP_REG_UNREGISTERED 0x2
#define LX_XDP_REG_UNUSED       0x3

// net/core/xdp.c: __xdp_rxq_info_reg. A NULL dev is a driver bug there (WARN
// and -ENODEV); keep the same answer, but a warning line is enough here.
int __xdp_rxq_info_reg(struct xdp_rxq_info *xdp_rxq,
                        struct net_device *dev, u32 queue_index,
                        unsigned int napi_id, u32 frag_size)
{
    if (!dev) {
        lx_log_line("[lx_xdp] xdp_rxq_info_reg without a net_device");
        return -ENODEV;
    }
    if (xdp_rxq->reg_state == LX_XDP_REG_UNUSED)
        return -EINVAL;
    if (xdp_rxq->reg_state == LX_XDP_REG_REGISTERED)
        xdp_rxq_info_unreg(xdp_rxq);

    memset(xdp_rxq, 0, sizeof(*xdp_rxq));
    xdp_rxq->dev = dev;
    xdp_rxq->queue_index = queue_index;
    xdp_rxq->napi_id = napi_id;
    xdp_rxq->frag_size = frag_size;
    xdp_rxq->reg_state = LX_XDP_REG_REGISTERED;
    return 0;
}

bool xdp_rxq_info_is_reg(struct xdp_rxq_info *xdp_rxq)
{
    return xdp_rxq->reg_state == LX_XDP_REG_REGISTERED;
}

void xdp_rxq_info_unused(struct xdp_rxq_info *xdp_rxq)
{
    xdp_rxq->reg_state = LX_XDP_REG_UNUSED;
}

// net/core/xdp.c: xdp_rxq_info_unreg_mem_model. The real one looks the memory
// model up in the mem_id hashtable and drops it; this container never registers
// a page_pool (MEM_TYPE_PAGE_SHARED has id 0 and nothing to free), so only the
// register check and the reset of the mem info matter.
void xdp_rxq_info_unreg_mem_model(struct xdp_rxq_info *xdp_rxq)
{
    if (xdp_rxq->reg_state != LX_XDP_REG_REGISTERED)
        return;
    xdp_rxq->mem.id = 0;
    xdp_rxq->mem.type = 0;
}

void xdp_rxq_info_unreg(struct xdp_rxq_info *xdp_rxq)
{
    if (xdp_rxq->reg_state == LX_XDP_REG_UNUSED)
        return;
    xdp_rxq_info_unreg_mem_model(xdp_rxq);
    xdp_rxq->reg_state = LX_XDP_REG_UNREGISTERED;
    xdp_rxq->dev = NULL;
}

// net/core/xdp.c has the real version. Upstream records the allocator in the mem_id hashtable so the
// xdp hot path can find it again. Nothing here runs an xdp program, so the shim only records what the
// driver asked for and reports success, and the ring setup goes on. MEM_TYPE_PAGE_POOL is accepted.
int xdp_rxq_info_reg_mem_model(struct xdp_rxq_info *xdp_rxq,
                               enum xdp_mem_type type, void *allocator)
{
    (void)allocator;
    if (!xdp_rxq_info_is_reg(xdp_rxq))
        return -EINVAL;
    xdp_rxq->mem.type = (u32)type;
    xdp_rxq->mem.id = 0;
    return 0;
}

// the driver's XDP hot path, only reachable with an XDP program attached. igb
// has none in this container, so these keep their reasoning but never run in
// practice. xdp_return_frame returns a page to its memory provider; with a
// PAGE_SHARED/free model this container allocates xdp frames itself and has no
// page_pool, so dropping the frame is the whole job (there is no refcount to
// release: the buffers live in the ring the driver owns).
void xdp_return_frame(struct xdp_frame *xdpf)
{
    if (!xdpf)
        return;
    kfree(xdpf);
}

u32 xdp_master_redirect(struct xdp_buff *xdp)
{
    (void)xdp;
    return XDP_PASS;
}

void xdp_features_set_redirect_target(struct net_device *dev, bool support_sg)
{
    (void)dev; (void)support_sg;
}

void xdp_features_clear_redirect_target(struct net_device *dev)
{
    (void)dev;
}

int xdp_do_redirect(struct net_device *dev, struct xdp_buff *xdp,
                    struct bpf_prog *prog)
{
    (void)dev; (void)xdp; (void)prog;
    return -EINVAL;   // no bpf map to redirect into
}

// net/core/xdp.c: xdp_return_frame_bulk. The real one batches frames that came
// from a page pool (MEM_TYPE_PAGE_POOL) and frees everything else at once via
// xdp_return_frame. vmxnet3 calls this from its normal tx-completion path
// whoever the buffer belonged to (vmxnet3_unmap_pkt, vmxnet3_tq_cleanup): with
// no xdp program the mem type is never PAGE_POOL, so the real tail is the whole
// job and, like the real one, it returns the frame right away instead of
// queueing it.
void xdp_return_frame_bulk(struct xdp_frame *xdpf, struct xdp_frame_bulk *bq)
{
    (void)bq;
    xdp_return_frame(xdpf);
}

// net/core/xdp.c: xdp_flush_frame_bulk. Without a page pool there is nothing
// queued (xdp_return_frame_bulk above frees its frame), and the real one also
// returns at once when the bulk is empty.
void xdp_flush_frame_bulk(struct xdp_frame_bulk *bq)
{
    if (!bq)
        return;
    bq->count = 0;
}

// net/core/filter.c: bpf_warn_invalid_xdp_action. Only reachable when an xdp
// program returns an action the core does not know; no program is ever attached
// in a container, so the warning is the whole body (upstream logs and returns).
void bpf_warn_invalid_xdp_action(struct net_device *dev, struct bpf_prog *prog,
                                  u32 act)
{
    lx_log("[lx_xdp] invalid XDP action: ");
    lx_log_u(act);
    lx_log(" from ");
    lx_log(dev && dev->name ? dev->name : "?");
    lx_log("\r\n");
    (void)prog;
}

void xdp_do_flush(void)
{
}

void xdp_warn(const char *msg, const char *func, const int line)
{
    lx_log("[lx_xdp] ");
    lx_log(msg ? msg : "?");
    lx_log(" at ");
    lx_log(func ? func : "?");
    lx_log("\r\n");
    (void)line;
}

// end of file.
