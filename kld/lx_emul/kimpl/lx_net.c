// lx_emul: net_device, sk_buff, NAPI, and the bridge into Kurono's eth0. The struct net_device,
// sk_buff and napi_struct layouts are the real 6.12 ones (this file is compiled against the configured
// headers), and every inline helper the driver uses (skb_reserve, skb_put_data, netif_tx_stop_queue,
// BQL's netdev_tx_sent_queue, napi_schedule) runs unmodified upstream code on them.

#include <linux/kernel.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/if_ether.h>
#include <linux/if_arp.h>
#include <linux/dynamic_queue_limits.h>
#include <linux/rtnetlink.h>
#include <linux/ethtool.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <net/gro.h>
#include <net/cfg80211.h>
#include <net/sch_generic.h>
#include <net/netdev_rx_queue.h>

#include "lx_kshim.h"
#include "lx_broker.h"

// The skb core below is the hand-written fallback. Families that compile
// net/core/skbuff.c, gso.c and tso.c (-DKLD_SKB_UPSTREAM, see the Makefile)
// get the upstream implementations instead; netdev, NAPI, BQL, ethtool and
// the broker ring in this file stay hand-written either way.
#ifndef KLD_SKB_UPSTREAM
// skb core
struct sk_buff *__alloc_skb(unsigned int size, gfp_t gfp_mask, int flags, int node)
{
    (void)flags; (void)node;
    struct sk_buff *skb = kmalloc(sizeof(*skb), gfp_mask & ~__GFP_ZERO);
    if (!skb)
        return NULL;
    memset(skb, 0, sizeof(*skb));
    size = SKB_DATA_ALIGN(size);
    u8 *data = kmalloc(size + SKB_DATA_ALIGN(sizeof(struct skb_shared_info)),
                       gfp_mask & ~__GFP_ZERO);
    if (!data) {
        kfree(skb);
        return NULL;
    }
    skb->head = data;
    skb->data = data;
    skb_reset_tail_pointer(skb);
    skb_set_end_offset(skb, size);
    skb->mac_header = (typeof(skb->mac_header))~0U;
    skb->transport_header = (typeof(skb->transport_header))~0U;
    skb->truesize = SKB_TRUESIZE(size);
    refcount_set(&skb->users, 1);
    struct skb_shared_info *sh = skb_shinfo(skb);
    memset(sh, 0, offsetof(struct skb_shared_info, dataref));
    atomic_set(&sh->dataref, 1);
    return skb;
}

static void lx_skb_free(struct sk_buff *skb)
{
    struct skb_shared_info *sh = skb_shinfo(skb);
    for (int i = 0; i < sh->nr_frags; i++)
        put_page(skb_frag_page(&sh->frags[i]));
    // a build_skb/napi_build_skb head is a page fragment, not a kmalloc block:
    // free it back to the page allocator exactly as upstream skb_free_head does
    // (e1000's rx path installs this ring buffer with napi_build_skb).
    if (skb->head_frag)
        page_frag_free(skb->head);
    else
        kfree(skb->head);
    kfree(skb);
}

void __kfree_skb(struct sk_buff *skb) { lx_skb_free(skb); }

void sk_skb_reason_drop(struct sock *sk, struct sk_buff *skb, enum skb_drop_reason reason)
{
    (void)sk; (void)reason;
    if (skb && skb_unref(skb))
        lx_skb_free(skb);
}
#endif /* !KLD_SKB_UPSTREAM */

// net/core/dev.c provides these two, not net/core/skbuff.c, so the shim keeps
// them for every family even when the skb core is upstream.
// with CONFIG_TRACEPOINTS off, skbuff.h defines consume_skb as an inline that
// calls kfree_skb(); only provide the out-of-line version when the tracepoint
// header declares it.
#ifdef CONFIG_TRACEPOINTS
void consume_skb(struct sk_buff *skb)
{
    if (skb && skb_unref(skb))
        lx_skb_free(skb);
}
#endif

void dev_kfree_skb_any_reason(struct sk_buff *skb, enum skb_drop_reason reason)
{
    (void)reason;
    consume_skb(skb);
}

void dev_kfree_skb_irq_reason(struct sk_buff *skb, enum skb_drop_reason reason)
{
    (void)reason;
    consume_skb(skb);
}

#ifndef KLD_SKB_UPSTREAM
void *skb_put(struct sk_buff *skb, unsigned int len)
{
    void *tmp = skb_tail_pointer(skb);
    if (skb->data_len) {
        lx_log("[lx_net] skb_put on a nonlinear skb\n");
        return tmp;
    }
    skb->tail += len;
    skb->len  += len;
    if (unlikely(skb->tail > skb->end))
        lx_unimpl("skb_put: over panic (tail past end)");
    return tmp;
}

void *skb_push(struct sk_buff *skb, unsigned int len)
{
    skb->data -= len;
    skb->len  += len;
    if (unlikely(skb->data < skb->head))
        lx_unimpl("skb_push: under panic");
    return skb->data;
}

void *skb_pull(struct sk_buff *skb, unsigned int len)
{
    return skb_pull_inline(skb, len);
}

void skb_trim(struct sk_buff *skb, unsigned int len)
{
    if (skb->len > len)
        __skb_trim(skb, len);
}

int ___pskb_trim(struct sk_buff *skb, unsigned int len)
{
    if (skb->data_len)
        return -ENOMEM;   // the supported drivers do not need a nonlinear trim
    __skb_trim(skb, len);
    return 0;
}

int pskb_expand_head(struct sk_buff *skb, int nhead, int ntail, gfp_t gfp_mask)
{
    unsigned int osize = skb_end_offset(skb);
    unsigned int size = SKB_DATA_ALIGN(osize + nhead + ntail);
    if (skb_shared(skb))
        lx_unimpl("pskb_expand_head on a shared skb");
    u8 *data = kmalloc(size + SKB_DATA_ALIGN(sizeof(struct skb_shared_info)), gfp_mask);
    if (!data)
        return -ENOMEM;
    // linear bytes from head to tail, plus the shared info (frag list).
    memcpy(data + nhead, skb->head, skb_tail_pointer(skb) - skb->head);
    memcpy((struct skb_shared_info *)(data + size), skb_shinfo(skb),
           offsetof(struct skb_shared_info, frags[skb_shinfo(skb)->nr_frags]));
    long off = (data + nhead) - skb->head;
    kfree(skb->head);
    skb->head = data;
    skb->data += off;
    skb_set_end_offset(skb, size);
    skb->tail += nhead;
    if (skb_mac_header_was_set(skb))
        skb->mac_header += nhead;
    skb->network_header += nhead;
    if (skb_transport_header_was_set(skb))
        skb->transport_header += nhead;
    skb->cloned = 0;
    skb->nohdr = 0;
    atomic_set(&skb_shinfo(skb)->dataref, 1);
    return 0;
}

int __skb_pad(struct sk_buff *skb, int pad, bool free_on_error)
{
    int err, ntail;
    if (!skb_cloned(skb) && skb_tailroom(skb) >= pad) {
        memset(skb->data + skb->len, 0, pad);
        return 0;
    }
    ntail = skb->data_len + pad - (skb->end - skb->tail);
    if (likely(skb_cloned(skb) || ntail > 0)) {
        err = pskb_expand_head(skb, 0, ntail, GFP_ATOMIC);
        if (unlikely(err))
            goto free_skb;
    }
    if (skb->data_len) {
        err = -ENOMEM;
        goto free_skb;
    }
    memset(skb->data + skb->len, 0, pad);
    return 0;
free_skb:
    if (free_on_error)
        kfree_skb(skb);
    return err;
}

int skb_copy_bits(const struct sk_buff *skb, int offset, void *to, int len)
{
    int start = skb_headlen(skb);
    int copy;
    if (offset > (int)skb->len - len)
        return -EFAULT;
    if ((copy = start - offset) > 0) {
        if (copy > len)
            copy = len;
        memcpy(to, skb->data + offset, copy);
        if ((len -= copy) == 0)
            return 0;
        offset += copy;
        to += copy;
    }
    for (int i = 0; i < skb_shinfo(skb)->nr_frags; i++) {
        const skb_frag_t *f = &skb_shinfo(skb)->frags[i];
        int end = start + skb_frag_size(f);
        if ((copy = end - offset) > 0) {
            if (copy > len)
                copy = len;
            memcpy(to, (u8 *)skb_frag_address(f) + (offset - start), copy);
            if ((len -= copy) == 0)
                return 0;
            offset += copy;
            to += copy;
        }
        start = end;
    }
    return len ? -EFAULT : 0;
}

void *__pskb_pull_tail(struct sk_buff *skb, int delta)
{
    if (delta <= 0)
        return skb_tail_pointer(skb);
    if (delta > (int)skb->data_len)
        return NULL;
    if (skb_tailroom(skb) < delta &&
        pskb_expand_head(skb, 0, delta - skb_tailroom(skb), GFP_ATOMIC))
        return NULL;

    // copy the needed prefix out of the frag list into the linear tail.
    if (skb_copy_bits(skb, skb_headlen(skb), skb_tail_pointer(skb), delta))
        return NULL;
    skb->tail += delta;
    skb->data_len -= delta;

    struct skb_shared_info *sh = skb_shinfo(skb);
    int left = delta;
    int i = 0;
    while (i < sh->nr_frags && left) {
        skb_frag_t *f = &sh->frags[i];
        int sz = skb_frag_size(f);
        if (left >= sz) {
            left -= sz;
            put_page(skb_frag_page(f));
            for (int j = i; j + 1 < sh->nr_frags; j++)
                sh->frags[j] = sh->frags[j + 1];
            sh->nr_frags--;
        } else {
            skb_frag_off_add(f, left);
            skb_frag_size_sub(f, left);
            left = 0;
            i++;
        }
    }
    return skb_tail_pointer(skb);
}

void skb_tstamp_tx(struct sk_buff *orig_skb, struct skb_shared_hwtstamps *hwtstamps)
{
    // no socket error queue to deliver a tx timestamp to.
    (void)orig_skb; (void)hwtstamps;
}

struct sk_buff *__netdev_alloc_skb(struct net_device *dev, unsigned int len, gfp_t gfp_mask)
{
    struct sk_buff *skb = __alloc_skb(len + NET_SKB_PAD, gfp_mask, 0, NUMA_NO_NODE);
    if (!skb)
        return NULL;
    skb_reserve(skb, NET_SKB_PAD);
    skb->dev = dev;
    return skb;
}

struct sk_buff *napi_alloc_skb(struct napi_struct *napi, unsigned int len)
{
    struct sk_buff *skb = __netdev_alloc_skb(napi ? napi->dev : NULL, len + NET_IP_ALIGN, GFP_ATOMIC);
    if (skb)
        skb_reserve(skb, NET_IP_ALIGN);
    return skb;
}

// skb_to_sgvec from net/core/skbuff.c, kept whole. virtio_net maps a packet onto its tx
// virtqueue with it. the bridge only builds linear skbs, but the frag and frag_list walks stay.
static int lx_skb_to_sgvec(struct sk_buff *skb, struct scatterlist *sg, int offset,
                           int len, unsigned int recursion_level)
{
    int start = skb_headlen(skb);
    int i, copy = start - offset;
    struct sk_buff *frag_iter;
    int elt = 0;

    if (unlikely(recursion_level >= 24))
        return -EMSGSIZE;

    if (copy > 0) {
        if (copy > len)
            copy = len;
        sg_set_buf(sg, skb->data + offset, copy);
        elt++;
        if ((len -= copy) == 0)
            return elt;
        offset += copy;
    }

    for (i = 0; i < skb_shinfo(skb)->nr_frags; i++) {
        int end;

        WARN_ON(start > offset + len);

        end = start + skb_frag_size(&skb_shinfo(skb)->frags[i]);
        if ((copy = end - offset) > 0) {
            skb_frag_t *frag = &skb_shinfo(skb)->frags[i];
            if (unlikely(elt && sg_is_last(&sg[elt - 1])))
                return -EMSGSIZE;

            if (copy > len)
                copy = len;
            sg_set_page(&sg[elt], skb_frag_page(frag), copy,
                        skb_frag_off(frag) + offset - start);
            elt++;
            if (!(len -= copy))
                return elt;
            offset += copy;
        }
        start = end;
    }

    skb_walk_frags(skb, frag_iter) {
        int end, ret;

        WARN_ON(start > offset + len);

        end = start + frag_iter->len;
        if ((copy = end - offset) > 0) {
            if (unlikely(elt && sg_is_last(&sg[elt - 1])))
                return -EMSGSIZE;

            if (copy > len)
                copy = len;
            ret = lx_skb_to_sgvec(frag_iter, sg + elt, offset - start,
                                  copy, recursion_level + 1);
            if (unlikely(ret < 0))
                return ret;
            elt += ret;
            if ((len -= copy) == 0)
                return elt;
            offset += copy;
        }
        start = end;
    }
    if (len)
        lx_unimpl("skb_to_sgvec: packet runs past its frags");
    return elt;
}

int skb_to_sgvec(struct sk_buff *skb, struct scatterlist *sg, int offset, int len)
{
    int nsg = lx_skb_to_sgvec(skb, sg, offset, len, 0);

    if (nsg <= 0)
        return nsg;

    sg_mark_end(&sg[nsg - 1]);

    return nsg;
}

// build_skb / napi_build_skb: wrap an rx page fragment the nic dma'd into as an
// skb (virtio_net's mergeable rx path calls build_skb). napi_build_skb above is
// the same construction; build_skb is the name virtio_net uses. The frag stays
// owned by the skb: head_frag makes lx_skb_free() hand the page back.
struct sk_buff *build_skb(void *data, unsigned int frag_size)
{
    if (!data || !frag_size || frag_size <= SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
        return NULL;
    struct sk_buff *skb = kmalloc(sizeof(*skb), GFP_ATOMIC);
    if (!skb)
        return NULL;
    memset(skb, 0, offsetof(struct sk_buff, tail));
    unsigned int size = frag_size - SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
    skb->head = data;
    skb->data = data;
    skb_reset_tail_pointer(skb);
    skb_set_end_offset(skb, size);
    skb->mac_header = (typeof(skb->mac_header))~0U;
    skb->transport_header = (typeof(skb->transport_header))~0U;
    skb->truesize = SKB_TRUESIZE(size);
    refcount_set(&skb->users, 1);
    skb->head_frag = 1;
    struct skb_shared_info *sh = skb_shinfo(skb);
    memset(sh, 0, offsetof(struct skb_shared_info, dataref));
    atomic_set(&sh->dataref, 1);
    return skb;
}

// net/core/skbuff.c: slab_build_skb() for a kmalloc-backed rx buffer (tg3's
// large-buffer path). head_frag stays 0 so the free path kfree()s the head.
struct sk_buff *slab_build_skb(void *data)
{
    if (!data)
        return NULL;
    size_t ksz = ksize(data);
    if (ksz <= SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
        return NULL;
    struct sk_buff *skb = kmalloc(sizeof(*skb), GFP_ATOMIC);
    if (!skb)
        return NULL;
    memset(skb, 0, offsetof(struct sk_buff, tail));
    unsigned int size = (unsigned int)(ksz - SKB_DATA_ALIGN(sizeof(struct skb_shared_info)));
    skb->head = data;
    skb->data = data;
    skb_reset_tail_pointer(skb);
    skb_set_end_offset(skb, size);
    skb->mac_header = (typeof(skb->mac_header))~0U;
    skb->transport_header = (typeof(skb->transport_header))~0U;
    skb->truesize = SKB_TRUESIZE(size);
    refcount_set(&skb->users, 1);
    skb->head_frag = 0;
    struct skb_shared_info *sh = skb_shinfo(skb);
    memset(sh, 0, offsetof(struct skb_shared_info, dataref));
    atomic_set(&sh->dataref, 1);
    return skb;
}

// skb_coalesce_rx_frag - net/core/skbuff.c: grow a frag already in the skb
// (virtio_net merges the tail of a mergeable buffer into the last frag).
void skb_coalesce_rx_frag(struct sk_buff *skb, int i, int size, unsigned int truesize)
{
    skb_frag_t *frag = &skb_shinfo(skb)->frags[i];

    skb_frag_size_add(frag, size);
    skb->len += size;
    skb->data_len += size;
    skb->truesize += truesize;
}

// skb_partial_csum_set - net/core/skbuff.c, verbatim: validates the partial
// checksum fields on a received frame so a bad driver value cannot make the
// stack read out of bounds.
bool skb_partial_csum_set(struct sk_buff *skb, u16 start, u16 off)
{
    u32 csum_end = (u32)start + (u32)off + sizeof(__sum16);
    u32 csum_start = skb_headroom(skb) + (u32)start;

    if (unlikely(csum_start >= U16_MAX || csum_end > skb_headlen(skb)))
        return false;
    skb->ip_summed = CHECKSUM_PARTIAL;
    skb->csum_start = csum_start;
    skb->csum_offset = off;
    skb->transport_header = csum_start;
    return true;
}
#endif /* !KLD_SKB_UPSTREAM */

// netdev page fragments for e1000's rx ring: one page per fragment, mapped with dma_map_single.
// a request bigger than a page (mtu > 1500) is refused instead of freeing a middle page later.
#ifndef KLD_SKB_UPSTREAM
static void *lx_netdev_frag(unsigned int fragsz, unsigned int align)
{
    if (!fragsz || fragsz >= PAGE_SIZE)
        return NULL;
    struct page *pg = alloc_pages(GFP_ATOMIC, 0);
    if (!pg)
        return NULL;
    unsigned long va = (unsigned long)page_address(pg);
    if (align > 1) {
        if (align & (align - 1)) {           // not a power of two: refuse
            put_page(pg);
            return NULL;
        }
        va = (va + align - 1) & ~(unsigned long)(align - 1);
    }
    if (va + fragsz > (unsigned long)page_address(pg) + PAGE_SIZE) {
        put_page(pg);
        return NULL;
    }
    return (void *)va;
}

void *__netdev_alloc_frag_align(unsigned int fragsz, unsigned int align_mask)
{
    return lx_netdev_frag(fragsz, (unsigned int)(0u - align_mask));   // ~0u -> 1
}

// net/core/skbuff.c: napi_alloc_frag()'s out-of-line half. the shim has no
// per-cpu page cache, so it hands out one page per fragment like netdev.
void *__napi_alloc_frag_align(unsigned int fragsz, unsigned int align_mask)
{
    return lx_netdev_frag(fragsz, (unsigned int)(0u - align_mask));
}

// build an skb over a page fragment (e1000's rx path: the frag the nic dma'd
// into becomes the packet, no copy). the skb head points at the frag, the
// shared info sits in its tail space, and head_frag makes the free path hand
// the page back. mirrors __finalize_skb_around.
struct sk_buff *napi_build_skb(void *data, unsigned int frag_size)
{
    if (!data || !frag_size || frag_size <= SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
        return NULL;
    struct sk_buff *skb = kmalloc(sizeof(*skb), GFP_ATOMIC);
    if (!skb)
        return NULL;
    memset(skb, 0, offsetof(struct sk_buff, tail));
    unsigned int size = frag_size - SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
    skb->head = data;
    skb->data = data;
    skb_reset_tail_pointer(skb);
    skb_set_end_offset(skb, size);
    skb->mac_header = (typeof(skb->mac_header))~0U;
    skb->transport_header = (typeof(skb->transport_header))~0U;
    skb->truesize = SKB_TRUESIZE(size);
    refcount_set(&skb->users, 1);
    skb->head_frag = 1;
    struct skb_shared_info *sh = skb_shinfo(skb);
    memset(sh, 0, offsetof(struct skb_shared_info, dataref));
    atomic_set(&sh->dataref, 1);
    return skb;
}
#endif /* !KLD_SKB_UPSTREAM */

// the bridge holds up to 16 interfaces. two soft radios and a hwsim monitor already need
// several, and scan, AP and roam tests create more.
#define LX_MAX_NETDEV 16

static struct net_device *lx_netdevs[LX_MAX_NETDEV];
static int lx_netdev_count;
static int lx_next_ifindex = 2;   // lo is 1

// netdevice notifier chain. cfg80211 relies on NETDEV_REGISTER to attach a
// wiphy to mac80211's wlan0, and on NETDEV_UNREGISTER for teardown.
#define LX_NETDEV_NOTIFIERS 16
static struct notifier_block *g_netdev_notifiers[LX_NETDEV_NOTIFIERS];
static int g_netdev_notifier_n;

int register_netdevice_notifier(struct notifier_block *nb)
{
    if (!nb || g_netdev_notifier_n >= LX_NETDEV_NOTIFIERS)
        return -ENOSPC;
    g_netdev_notifiers[g_netdev_notifier_n++] = nb;
    return 0;
}

int unregister_netdevice_notifier(struct notifier_block *nb)
{
    for (int i = 0; i < g_netdev_notifier_n; i++) {
        if (g_netdev_notifiers[i] != nb)
            continue;
        for (int j = i; j + 1 < g_netdev_notifier_n; j++)
            g_netdev_notifiers[j] = g_netdev_notifiers[j + 1];
        g_netdev_notifier_n--;
        return 0;
    }
    return -ENOENT;
}

// Linux passes a struct netdev_notifier_info, not the net_device pointer:
// cfg80211's notifier does netdev_notifier_info_to_dev(ptr). passing dev
// directly made it read dev->ieee80211_ptr from the wrong offset.
int call_netdevice_notifiers_info(unsigned long val, struct netdev_notifier_info *info)
{
    int ret = NOTIFY_DONE;
    for (int i = 0; i < g_netdev_notifier_n; i++) {
        struct notifier_block *nb = g_netdev_notifiers[i];
        if (!nb || !nb->notifier_call)
            continue;
        int r = nb->notifier_call(nb, val, info);
        if (r & NOTIFY_STOP_MASK)
            return r;
        if (r != NOTIFY_DONE)
            ret = r;
    }
    return ret;
}

int call_netdevice_notifiers(unsigned long val, struct net_device *dev)
{
    struct netdev_notifier_info info = { .dev = dev };
    return call_netdevice_notifiers_info(val, &info);
}

void __hw_addr_init(struct netdev_hw_addr_list *list)
{
    INIT_LIST_HEAD(&list->list);
    list->count = 0;
}

void synchronize_net(void)
{
    // the shim's RCU grace periods are already deferred synchronously.
    synchronize_rcu();
}

// the shim keeps no secondary address lists; an empty sync/unsync is exact.
int __hw_addr_sync(struct netdev_hw_addr_list *to_list,
                   struct netdev_hw_addr_list *from_list, int addr_len)
{
    (void)to_list; (void)from_list; (void)addr_len;
    return 0;
}

void __hw_addr_unsync(struct netdev_hw_addr_list *to_list,
                      struct netdev_hw_addr_list *from_list, int addr_len)
{
    (void)to_list; (void)from_list; (void)addr_len;
}

int __hw_addr_sync_dev(struct netdev_hw_addr_list *list, struct net_device *dev,
                       int (*sync)(struct net_device *, const unsigned char *),
                       int (*unsync)(struct net_device *, const unsigned char *))
{
    (void)list; (void)dev; (void)sync; (void)unsync;
    return 0;
}

void __hw_addr_unsync_dev(struct netdev_hw_addr_list *list,
                          struct net_device *dev,
                          int (*unsync)(struct net_device *, const unsigned char *))
{
    (void)list; (void)dev; (void)unsync;
}

// inet address notifiers are stored but never fired here because no interface comes up.
#define LX_INET_NOTIFIERS 8
static struct notifier_block *g_inet_notifiers[LX_INET_NOTIFIERS];
static int g_inet_notifier_n;
static struct notifier_block *g_inet6_notifiers[LX_INET_NOTIFIERS];
static int g_inet6_notifier_n;

static int lx_notifier_add(struct notifier_block **tab, int *n, struct notifier_block *nb)
{
    if (!nb || *n >= LX_INET_NOTIFIERS)
        return -ENOSPC;
    tab[(*n)++] = nb;
    return 0;
}

static int lx_notifier_del(struct notifier_block **tab, int *n, struct notifier_block *nb)
{
    for (int i = 0; i < *n; i++) {
        if (tab[i] != nb)
            continue;
        for (int j = i; j + 1 < *n; j++)
            tab[j] = tab[j + 1];
        (*n)--;
        return 0;
    }
    return -ENOENT;
}

int register_inetaddr_notifier(struct notifier_block *nb)
{
    return lx_notifier_add(g_inet_notifiers, &g_inet_notifier_n, nb);
}
int unregister_inetaddr_notifier(struct notifier_block *nb)
{
    return lx_notifier_del(g_inet_notifiers, &g_inet_notifier_n, nb);
}
int register_inet6addr_notifier(struct notifier_block *nb)
{
    return lx_notifier_add(g_inet6_notifiers, &g_inet6_notifier_n, nb);
}
int unregister_inet6addr_notifier(struct notifier_block *nb)
{
    return lx_notifier_del(g_inet6_notifiers, &g_inet6_notifier_n, nb);
}

int dev_alloc_name(struct net_device *dev, const char *name)
{
    static int next_index[8];
    int slot = 0;
    const char *pct = strchr(name, '%');
    if (!pct) {
        strscpy(dev->name, name, IFNAMSIZ);
        return 0;
    }
    if (dev->name[0] == 0)
        slot = (int)(pct - name) & 7;
    int idx = next_index[slot]++;
    char buf[IFNAMSIZ];
    int n = (int)(pct - name);
    if (n > IFNAMSIZ - 8) n = IFNAMSIZ - 8;
    memcpy(buf, name, (size_t)n);
    buf[n] = 0;
    snprintf(dev->name, IFNAMSIZ, "%s%d", buf, idx);
    return idx;
}
static struct lx_net_ring *lx_ring;
static unsigned char *lx_ring_tx, *lx_ring_rx;
static unsigned int lx_txs, lx_rxs, lx_early_kick;       // from the header the kernel wrote
static volatile unsigned short *lx_tx_len, *lx_rx_len;
static volatile unsigned long long *lx_rx_tsc;
static void lx_rx_kick(void);
static struct net_device *lx_bridged;
static volatile int lx_rx_pending;
static unsigned long lx_rx_frames, lx_rx_dropped, lx_tx_frames, lx_tx_busy;
int lx_net_test_blackhole;   // hwsim stall test (wifi_ctl.c)
static volatile unsigned long lx_xmit_loops, lx_xmit_waits;   // heartbeat
static unsigned long lx_rx_batch_cur, lx_rx_batch_n, lx_rx_batch_sum, lx_rx_batch_max;
static unsigned long lx_tx_batch_cur, lx_tx_batch_n, lx_tx_batch_sum, lx_tx_batch_max;

// receive taps: per-netdev observers set by lx_net_tap(). a wifi test needs to
// watch both ends of a link at once (the AP's netdev and the station's), so
// there are a few slots rather than one.
#define LX_TAP_MAX 4
static struct net_device *lx_tap_dev[LX_TAP_MAX];
static void (*lx_tap_fn[LX_TAP_MAX])(const unsigned char *data, unsigned int len);

static void lx_xmit_kick(void)
{
    if (!lx_ring)
        return;
    __atomic_fetch_add(&lx_ring->tx_doorbell, 1, __ATOMIC_RELEASE);
    lx_os_futex_wake(&lx_ring->tx_doorbell, 1);
}

static void lx_rx_kick(void)
{
    if (lx_rx_batch_cur) {
        lx_rx_batch_n++;
        lx_rx_batch_sum += lx_rx_batch_cur;
        if (lx_rx_batch_cur > lx_rx_batch_max)
            lx_rx_batch_max = lx_rx_batch_cur;
        lx_rx_batch_cur = 0;
    }
    if (__atomic_exchange_n(&lx_rx_pending, 0, __ATOMIC_ACQ_REL))
        lx_broker_call(LX_KLD_OP_NET_RX_KICK, 0, 0, 0, 0);
}

// copy one received frame (mac header onward) into the next RX slot.
static void lx_rx_deliver(struct sk_buff *skb)
{
    unsigned char *start = skb_mac_header_was_set(skb) ? skb_mac_header(skb) : skb->data;
    unsigned int hdr = (unsigned int)(skb->data - start);
    unsigned int len = hdr + skb->len;
    // an observing test (hwsim) reads the whole Ethernet frame a watched netdev
    // hands up before the frame is consumed.
    if (skb->dev)
        for (int i = 0; i < LX_TAP_MAX; i++)
            if (lx_tap_fn[i] && skb->dev == lx_tap_dev[i])
                lx_tap_fn[i](start, len);
    if (!lx_ring || skb->dev != lx_bridged || lx_net_test_blackhole) {
        consume_skb(skb);
        return;
    }
    // napi is not alone here: mt76 hands reordered frames up from a work item
    static volatile unsigned int lx_rx_ring_lock;
    lx_flock(&lx_rx_ring_lock);
    unsigned int prod = lx_ring->rx_prod;
    unsigned int cons = __atomic_load_n(&lx_ring->rx_cons, __ATOMIC_ACQUIRE);
    if (len > LX_NET_SLOT_BYTES || prod - cons >= lx_rxs) {
        lx_ring->rx_drops++;
        lx_rx_dropped++;
        lx_funlock(&lx_rx_ring_lock);
        consume_skb(skb);
        return;
    }
    unsigned int slot = prod % lx_rxs;
    unsigned char *dst = lx_ring_rx + slot * LX_NET_SLOT_BYTES;
    memcpy(dst, start, hdr);
    if (skb_copy_bits(skb, 0, dst + hdr, (int)skb->len)) {
        lx_funlock(&lx_rx_ring_lock);
        consume_skb(skb);
        return;
    }
    lx_rx_len[slot] = (unsigned short)len;
    // N1b t4: the frame is in the rx ring; the kernel reads this stamp from
    // the slot and measures its own consume against it.
    unsigned long long t4 = lx_stats_on() ? lx_n1b_tsc() : 0;   // stamps only under KLD_STATS
    lx_rx_tsc[slot] = t4;
    __atomic_store_n(&lx_ring->rx_prod, prod + 1, __ATOMIC_RELEASE);
    lx_funlock(&lx_rx_ring_lock);
    lx_n1b_hop(3, lx_n1b_t3, t4);
    lx_rx_frames++;
    lx_rx_batch_cur++;
    lx_rx_pending = 1;
    skb->dev->stats.rx_packets++;
    consume_skb(skb);
    // a long poll: let the kernel start draining before the ring fills
    if (lx_early_kick && lx_rx_batch_cur >= lx_early_kick)
        lx_rx_kick();
}

gro_result_t napi_gro_receive(struct napi_struct *napi, struct sk_buff *skb)
{
    (void)napi;
    lx_rx_deliver(skb);
    return GRO_NORMAL;
}

#ifndef KLD_SKB_UPSTREAM
// net/core/gro.c: a frag-built rx skb is held on the napi until the driver
// calls napi_gro_frags.
struct sk_buff *napi_get_frags(struct napi_struct *napi)
{
    if (!napi->skb)
        napi->skb = napi_alloc_skb(napi, 256);
    return napi->skb;
}

gro_result_t napi_gro_frags(struct napi_struct *napi)
{
    struct sk_buff *skb = napi->skb;
    napi->skb = NULL;
    if (!skb)
        return GRO_CONSUMED;
    lx_rx_deliver(skb);
    return GRO_NORMAL;
}
#endif

int netif_receive_skb(struct sk_buff *skb)
{
    lx_rx_deliver(skb);
    return NET_RX_SUCCESS;
}

int netif_rx(struct sk_buff *skb)
{
    lx_rx_deliver(skb);
    lx_rx_kick();
    return NET_RX_SUCCESS;
}

// NAPI
static volatile unsigned int lx_napi_lock;
static LIST_HEAD(lx_napi_list);
static volatile unsigned int lx_napi_kick;
static struct lx_task *lx_napi_task;

static int lx_napi_thread(void *arg);

void netif_napi_add_weight(struct net_device *dev, struct napi_struct *napi,
                           int (*poll)(struct napi_struct *, int), int weight)
{
    INIT_LIST_HEAD(&napi->poll_list);
    INIT_LIST_HEAD(&napi->rx_list);
    napi->skb = NULL;
    napi->timer.function = NULL;
    napi->gro_bitmask = 0;
    napi->poll = poll;
    napi->weight = weight;
    napi->dev = dev;
    napi->list_owner = -1;
    // upstream: a fresh napi is "scheduled + not servicing" so nothing polls it
    // until napi_enable().
    set_bit(NAPI_STATE_SCHED, &napi->state);
    set_bit(NAPI_STATE_NPSVC, &napi->state);
    list_add(&napi->dev_list, &dev->napi_list);
    if (!lx_napi_task)
        lx_napi_task = lx_task_spawn("kld-napi", lx_napi_thread, NULL);
}

void napi_enable(struct napi_struct *n)
{
    unsigned long new, val = READ_ONCE(n->state);
    do {
        new = val & ~(NAPIF_STATE_SCHED | NAPIF_STATE_NPSVC);
    } while (!try_cmpxchg(&n->state, &val, new));
}

void napi_disable(struct napi_struct *n)
{
    unsigned long val, new;
    set_bit(NAPI_STATE_DISABLE, &n->state);
    val = READ_ONCE(n->state);
    do {
        while (val & (NAPIF_STATE_SCHED | NAPIF_STATE_NPSVC)) {
            lx_os_sleep_ns(100000);
            val = READ_ONCE(n->state);
        }
        new = val | NAPIF_STATE_SCHED | NAPIF_STATE_NPSVC;
        new &= ~(NAPIF_STATE_THREADED | NAPIF_STATE_PREFER_BUSY_POLL);
    } while (!try_cmpxchg(&n->state, &val, new));
    clear_bit(NAPI_STATE_DISABLE, &n->state);
}

// netif_napi_del() -> __netif_napi_del(): drop the napi from the poll run list
// and from the device's napi_list. the polling thread only ever takes the
// former under lx_napi_lock.
void __netif_napi_del(struct napi_struct *napi)
{
    if (!napi)
        return;
    lx_flock(&lx_napi_lock);
    if (!list_empty(&napi->poll_list))
        list_del_init(&napi->poll_list);
    lx_funlock(&lx_napi_lock);
    if (!list_empty(&napi->dev_list))
        list_del_init(&napi->dev_list);
}

bool napi_schedule_prep(struct napi_struct *n)
{
    unsigned long new, val = READ_ONCE(n->state);
    do {
        if (unlikely(val & NAPIF_STATE_DISABLE))
            return false;
        new = val | NAPIF_STATE_SCHED;
        new |= (val & NAPIF_STATE_SCHED) / NAPIF_STATE_SCHED * NAPIF_STATE_MISSED;
    } while (!try_cmpxchg(&n->state, &val, new));
    return !(val & NAPIF_STATE_SCHED);
}

void __napi_schedule(struct napi_struct *n)
{
    lx_flock(&lx_napi_lock);
    if (list_empty(&n->poll_list))
        list_add_tail(&n->poll_list, &lx_napi_list);
    lx_funlock(&lx_napi_lock);
    __atomic_fetch_add(&lx_napi_kick, 1, __ATOMIC_RELEASE);
    lx_os_futex_wake(&lx_napi_kick, 1);
}

void __napi_schedule_irqoff(struct napi_struct *n) { __napi_schedule(n); }

bool napi_complete_done(struct napi_struct *n, int work_done)
{
    unsigned long val, new;
    (void)work_done;
    if (unlikely(n->state & (NAPIF_STATE_NPSVC | NAPIF_STATE_IN_BUSY_POLL)))
        return false;
    lx_flock(&lx_napi_lock);
    if (!list_empty(&n->poll_list))
        list_del_init(&n->poll_list);
    lx_funlock(&lx_napi_lock);
    WRITE_ONCE(n->list_owner, -1);
    val = READ_ONCE(n->state);
    do {
        new = val & ~(NAPIF_STATE_MISSED | NAPIF_STATE_SCHED |
                      NAPIF_STATE_SCHED_THREADED | NAPIF_STATE_PREFER_BUSY_POLL);
        new |= (val & NAPIF_STATE_MISSED) / NAPIF_STATE_MISSED * NAPIF_STATE_SCHED;
    } while (!try_cmpxchg(&n->state, &val, new));
    if (unlikely(val & NAPIF_STATE_MISSED)) {
        __napi_schedule(n);
        return false;
    }
    return true;
}

static int lx_napi_thread(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned int kick = __atomic_load_n(&lx_napi_kick, __ATOMIC_ACQUIRE);
        struct napi_struct *n = NULL;
        lx_flock(&lx_napi_lock);
        if (!list_empty(&lx_napi_list)) {
            n = list_first_entry(&lx_napi_list, struct napi_struct, poll_list);
            list_del_init(&n->poll_list);
        }
        lx_funlock(&lx_napi_lock);
        if (!n) {
            lx_rx_kick();
            lx_os_futex_wait(&lx_napi_kick, kick, -1);
            continue;
        }
        // N1b t3: the napi thread starts this poll; t2 is the last driver
        // handler completion.
        unsigned long long t3 = lx_n1b_tsc();
        lx_n1b_hop(2, lx_n1b_t2, t3);
        lx_n1b_t3 = t3;
        lx_n1b_polls++;
        lx_softirq_enter();
        int work = n->poll(n, n->weight);
        lx_softirq_exit();
        if (work == 0)
            lx_n1b_empty++;
        // upstream __napi_poll: a poll that used its whole budget did NOT
        // complete, so it stays scheduled and is polled again.
        if (work >= n->weight && test_bit(NAPI_STATE_SCHED, &n->state)) {
            lx_flock(&lx_napi_lock);
            if (list_empty(&n->poll_list))
                list_add_tail(&n->poll_list, &lx_napi_list);
            lx_funlock(&lx_napi_lock);
        }
        lx_rx_kick();
    }
    return 0;
}

// tx queues
void netif_tx_wake_queue(struct netdev_queue *dev_queue)
{
    if (test_and_clear_bit(__QUEUE_STATE_DRV_XOFF, &dev_queue->state))
        lx_xmit_kick();
}

void netif_schedule_queue(struct netdev_queue *txq)
{
    if (!(txq->state & QUEUE_STATE_ANY_XOFF))
        lx_xmit_kick();
}

// the real queues were fixed at alloc_netdev_mqs; these only narrow the active
// count and refuse an impossible request, like upstream.
int netif_set_real_num_tx_queues(struct net_device *dev, unsigned int txq)
{
    if (txq < 1 || txq > dev->num_tx_queues)
        return -EINVAL;
    dev->real_num_tx_queues = txq;
    return 0;
}

int netif_set_real_num_rx_queues(struct net_device *dev, unsigned int rxq)
{
    if (rxq < 1)
        return -EINVAL;
    dev->real_num_rx_queues = rxq;
    return 0;
}

// XPS queue steering is a no-op here: one cpu and one tx queue. the index is still
// range-checked so a driver bug is not hidden.
int __netif_set_xps_queue(struct net_device *dev, const unsigned long *mask,
                          u16 index, enum xps_map_type type)
{
    (void)mask; (void)type;
    if (!dev || index >= dev->num_tx_queues)
        return -EINVAL;
    return 0;
}
int netif_set_xps_queue(struct net_device *dev, const struct cpumask *mask,
                        u16 index)
{
    return __netif_set_xps_queue(dev, (const unsigned long *)mask, index, XPS_CPUS);
}

// dev_queue_xmit's core, without the qdisc: hand the skb straight to
// ndo_start_xmit under the tx queue lock, exactly what lx_xmit_thread does for
// the kernel's frames. a BUSY result is returned, not consumed, so the caller
// still owns the skb (upstream requeues it on a qdisc).
int __dev_queue_xmit(struct sk_buff *skb, struct net_device *sb_dev)
{
    struct net_device *dev = skb ? skb->dev : NULL;
    struct netdev_queue *txq;
    netdev_tx_t rc;

    (void)sb_dev;
    if (!dev || !dev->netdev_ops || !dev->netdev_ops->ndo_start_xmit) {
        kfree_skb(skb);
        return -ENODEV;
    }
    if (!test_bit(__LINK_STATE_START, &dev->state)) {
        kfree_skb(skb);
        return -ENETDOWN;
    }
    // an ethernet frame is at least ETH_ZLEN (60) octets. a real NIC pads a
    // short frame in hardware (pcnet/8139) or its descriptor does (e1000), but
    // QEMU's pcnet model transmits exactly the bytes it is handed, so a 40-byte
    // pure TCP ACK went out short and the peer dropped it: the pcnet32 test's
    // handshake completed SYN/SYN-ACK and then the final ACK never landed, so
    // the connection stalled retransmitting. pad here, once, for every ethernet
    // family; hardware that pads too sends the same 60 bytes.
    if (dev->type == ARPHRD_ETHER && skb->len < ETH_ZLEN && !skb->data_len) {
        if (eth_skb_pad(skb))   // frees the skb on failure
            return -ENOMEM;
    }
    txq = netdev_get_tx_queue(dev, skb_get_queue_mapping(skb));
    if (netif_xmit_frozen_or_stopped(txq))
        return NETDEV_TX_BUSY;

    lx_softirq_enter();
    __netif_tx_lock(txq, 0);
    rc = dev->netdev_ops->ndo_start_xmit(skb, dev);
    __netif_tx_unlock(txq);
    lx_softirq_exit();

    if (rc == NETDEV_TX_OK)
        txq_trans_cond_update(txq);
    return rc;
}

unsigned long dev_trans_start(struct net_device *dev)
{
    unsigned long res = READ_ONCE(netdev_get_tx_queue(dev, 0)->trans_start);
    for (unsigned int i = 1; i < dev->num_tx_queues; i++) {
        unsigned long v = READ_ONCE(netdev_get_tx_queue(dev, i)->trans_start);
        if (v && time_after(v, res))
            res = v;
    }
    return res;
}

netdev_features_t passthru_features_check(struct sk_buff *skb, struct net_device *dev,
                                          netdev_features_t features)
{
    (void)skb; (void)dev;
    return features;
}

static int lx_xmit_thread(void *arg)
{
    struct net_device *dev = arg;
    struct netdev_queue *txq = netdev_get_tx_queue(dev, 0);
    for (;;) {
        lx_xmit_loops++;
        unsigned int bell = __atomic_load_n(&lx_ring->tx_doorbell, __ATOMIC_ACQUIRE);
        unsigned int cons = lx_ring->tx_cons;
        unsigned int prod = __atomic_load_n(&lx_ring->tx_prod, __ATOMIC_ACQUIRE);
        if (cons == prod || netif_xmit_frozen_or_stopped(txq) ||
            !test_bit(__LINK_STATE_START, &dev->state)) {
            lx_xmit_waits++;
            if (lx_tx_batch_cur) {
                lx_tx_batch_n++;
                lx_tx_batch_sum += lx_tx_batch_cur;
                if (lx_tx_batch_cur > lx_tx_batch_max)
                    lx_tx_batch_max = lx_tx_batch_cur;
                lx_tx_batch_cur = 0;
            }
            lx_os_futex_wait(&lx_ring->tx_doorbell, bell, -1);
            continue;
        }
        unsigned int slot = cons % lx_txs;
        unsigned int len = lx_tx_len[slot];
        if (len < ETH_HLEN || len > LX_NET_SLOT_BYTES) {
            __atomic_store_n(&lx_ring->tx_cons, cons + 1, __ATOMIC_RELEASE);
            continue;
        }
        struct sk_buff *skb = __netdev_alloc_skb(dev, len, GFP_KERNEL);
        if (!skb) {
            lx_os_sleep_ns(1000000);
            continue;
        }
        unsigned char *src = lx_ring_tx + slot * LX_NET_SLOT_BYTES;
        skb_put_data(skb, src, len);
        skb_reset_mac_header(skb);
        skb_set_network_header(skb, ETH_HLEN);
        skb->protocol = ((struct ethhdr *)skb->data)->h_proto;
        skb->ip_summed = CHECKSUM_NONE;   // kurono's stack computed every checksum
        skb_set_queue_mapping(skb, 0);

        lx_softirq_enter();
        __netif_tx_lock(txq, 0);
        netdev_tx_t rc = NETDEV_TX_BUSY;
        if (!netif_xmit_frozen_or_stopped(txq))
            rc = dev->netdev_ops->ndo_start_xmit(skb, dev);
        __netif_tx_unlock(txq);
        lx_softirq_exit();

        if (rc == NETDEV_TX_OK) {
            txq_trans_cond_update(txq);
            __atomic_store_n(&lx_ring->tx_cons, cons + 1, __ATOMIC_RELEASE);
            lx_tx_frames++;
            lx_tx_batch_cur++;
        } else {
            // the driver did not take it: keep the slot and retry once the
            // queue is woken. upstream requeues the skb on the qdisc.
            consume_skb(skb);
            lx_tx_busy++;
        }
    }
    return 0;
}

// net_device lifecycle
static void lx_ether_setup(struct net_device *dev)
{
    dev->type = ARPHRD_ETHER;
    dev->hard_header_len = ETH_HLEN;
    dev->min_header_len = ETH_HLEN;
    dev->mtu = ETH_DATA_LEN;
    dev->min_mtu = ETH_MIN_MTU;
    dev->max_mtu = ETH_DATA_LEN;
    dev->addr_len = ETH_ALEN;
    dev->tx_queue_len = 1000;   // upstream DEFAULT_TX_QUEUE_LEN
    dev->flags = IFF_BROADCAST | IFF_MULTICAST;
    dev->priv_flags |= IFF_TX_SKB_SHARING;
    eth_broadcast_addr(dev->broadcast);
}

// the builtin noop qdisc, since net/sched is not linked. only the fields the no-qdisc path
// reads are filled, plus both skb list heads so a stray walk does not follow a null.
static struct sk_buff *lx_noop_dequeue(struct Qdisc *qdisc) { return NULL; }
static int lx_noop_enqueue(struct sk_buff *skb, struct Qdisc *qdisc,
                           struct sk_buff **to_free)
{
    (void)qdisc;
    *to_free = skb;
    return NET_XMIT_DROP;
}
static struct Qdisc_ops lx_noop_qdisc_ops = {
    .id = "noop",
    .enqueue = lx_noop_enqueue,
    .dequeue = lx_noop_dequeue,
    .peek = lx_noop_dequeue,
};
static struct netdev_queue lx_noop_netdev_queue = {
    RCU_POINTER_INITIALIZER(qdisc, &noop_qdisc),
    RCU_POINTER_INITIALIZER(qdisc_sleeping, &noop_qdisc),
};
struct Qdisc noop_qdisc = {
    .enqueue = lx_noop_enqueue,
    .dequeue = lx_noop_dequeue,
    .flags = TCQ_F_BUILTIN,
    .ops = &lx_noop_qdisc_ops,
    .dev_queue = &lx_noop_netdev_queue,
    .gso_skb = {
        .next = (struct sk_buff *)&noop_qdisc.gso_skb,
        .prev = (struct sk_buff *)&noop_qdisc.gso_skb,
    },
    .skb_bad_txq = {
        .next = (struct sk_buff *)&noop_qdisc.skb_bad_txq,
        .prev = (struct sk_buff *)&noop_qdisc.skb_bad_txq,
    },
    .owner = -1,
};

struct net_device *alloc_netdev_mqs(int sizeof_priv, const char *name,
                                    unsigned char name_assign_type,
                                    void (*setup)(struct net_device *),
                                    unsigned int txqs, unsigned int rxqs)
{
    (void)name_assign_type;
    size_t sz = sizeof(struct net_device) + (size_t)sizeof_priv;
    struct net_device *dev = lx_os_aligned_alloc(SMP_CACHE_BYTES, sz);
    if (!dev)
        return NULL;
    memset(dev, 0, sz);
    refcount_set(&dev->dev_refcnt, 1);
    dev->priv_len = (u32)sizeof_priv;
    if (!txqs)
        txqs = 1;
    if (!rxqs)
        rxqs = 1;
    dev->_tx = kzalloc(sizeof(struct netdev_queue) * txqs, GFP_KERNEL);
    // upstream netif_alloc_rx_queues allocates the per-queue netdev_rx_queue
    // array here and registers each queue's xdp_rxq_info. igb's open path
    // calls netif_set_real_num_rx_queues() (which refuses a zero-count array)
    // and later unregisters the xdp state that lives in this array.
    dev->_rx = kzalloc(sizeof(struct netdev_rx_queue) * rxqs, GFP_KERNEL);
    dev->dev_addr = kzalloc(MAX_ADDR_LEN, GFP_KERNEL);
    dev->tstats = kzalloc(sizeof(struct pcpu_sw_netstats), GFP_KERNEL);
    if (!dev->_tx || !dev->_rx || !dev->dev_addr || !dev->tstats)
        return NULL;
    dev->num_tx_queues = txqs;
    dev->real_num_tx_queues = txqs;
    dev->num_rx_queues = rxqs;
    dev->real_num_rx_queues = rxqs;
    for (unsigned int i = 0; i < rxqs; i++) {
        dev->_rx[i].dev = dev;
        xdp_rxq_info_reg(&dev->_rx[i].xdp_rxq, dev, i, 0);
    }
    for (unsigned int i = 0; i < txqs; i++) {
        struct netdev_queue *q = &dev->_tx[i];
        q->dev = dev;
        spin_lock_init(&q->_xmit_lock);
        q->xmit_lock_owner = -1;
        dql_init(&q->dql, HZ);
        // upstream dev_init_scheduler() points every queue at the builtin
        // noop_qdisc. mac80211's scan decision (qdisc_all_tx_empty) reads
        // txq->qdisc on every associated station vif, so a NULL here is a
        // NULL deref during a second scan while an STA is still associated.
        //
        rcu_assign_pointer(q->qdisc, &noop_qdisc);
        rcu_assign_pointer(q->qdisc_sleeping, &noop_qdisc);
    }
    INIT_LIST_HEAD(&dev->napi_list);
    // upstream alloc_netdev_mqs calls dev_addr_init/dev_mc_init/dev_uc_init:
    // the hardware-address lists start empty. 8139cp's set_rx_mode walks
    // dev->mc, so a zero list head (not self-linked) sent it into a NULL
    // netdev_hw_addr and faulted.
    INIT_LIST_HEAD(&dev->dev_addrs.list);
    dev->dev_addrs.count = 0;
    dev->dev_addrs.tree = RB_ROOT;
    INIT_LIST_HEAD(&dev->mc.list);
    dev->mc.count = 0;
    dev->mc.tree = RB_ROOT;
    INIT_LIST_HEAD(&dev->uc.list);
    dev->uc.count = 0;
    dev->uc.tree = RB_ROOT;
    strscpy(dev->name, name ? name : "eth%d", sizeof(dev->name));
    dev->state = BIT(__LINK_STATE_PRESENT);
    dev->gso_max_size = GSO_LEGACY_MAX_SIZE;
    dev->gso_max_segs = GSO_MAX_SEGS;
    if (setup)
        setup(dev);
    return dev;
}

struct net_device *alloc_netdev_dummy(int sizeof_priv)
{
    return alloc_netdev_mqs(sizeof_priv, "dummy%d", NET_NAME_ENUM, NULL, 1, 1);
}

void free_netdev(struct net_device *dev)
{
    if (!dev)
        return;
    // upstream netif_free_rx_queues unregisters each queue's xdp state before
    // freeing the array.
    if (dev->_rx) {
        for (unsigned int i = 0; i < dev->num_rx_queues; i++)
            xdp_rxq_info_unreg(&dev->_rx[i].xdp_rxq);
        kfree(dev->_rx);
    }
    kfree(dev->_tx);
    kfree((void *)dev->dev_addr);
    kfree((void *)dev->tstats);
    lx_os_free(dev);
}

void dev_addr_mod(struct net_device *dev, unsigned int offset, const void *addr, size_t len)
{
    memcpy((unsigned char *)dev->dev_addr + offset, addr, len);
    memcpy(&dev->dev_addr_shadow[offset], addr, len);
}

int register_netdev(struct net_device *dev)
{
    if (lx_netdev_count >= LX_MAX_NETDEV)
        return -ENOSPC;
    char *pct = strchr(dev->name, '%');
    if (pct) {
        pct[0] = (char)('0' + lx_netdev_count);
        pct[1] = 0;
    }
    if (dev->netdev_ops && dev->netdev_ops->ndo_init) {
        int r = dev->netdev_ops->ndo_init(dev);
        if (r)
            return r;
    }
    dev->reg_state = NETREG_REGISTERED;
    dev->ifindex = (int)lx_next_ifindex++;
    lx_netdevs[lx_netdev_count++] = dev;
    lx_log("[lx_net] register_netdev ");
    lx_log(dev->name);
    lx_log(" mac ");
    for (int i = 0; i < 6; i++) {
        static const char h[] = "0123456789abcdef";
        char b[4] = { h[dev->dev_addr[i] >> 4], h[dev->dev_addr[i] & 15], (char)(i < 5 ? ':' : '\n'), 0 };
        lx_log(b);
    }
    return 0;
}

int register_netdevice(struct net_device *dev)
{
    if (!dev || lx_netdev_count >= LX_MAX_NETDEV)
        return -ENOSPC;
    if (dev->netdev_ops && dev->netdev_ops->ndo_init) {
        int r = dev->netdev_ops->ndo_init(dev);
        if (r)
            return r;
    }
    dev->ifindex = (int)lx_next_ifindex++;
    lx_netdevs[lx_netdev_count++] = dev;
    call_netdevice_notifiers(NETDEV_POST_INIT, dev);
    lx_log("[lx_net] register_netdevice ");
    lx_log_line(dev->name);
    call_netdevice_notifiers(NETDEV_REGISTER, dev);
    return 0;
}

static void lx_unregister(struct net_device *dev);
void unregister_netdevice_queue(struct net_device *dev, struct list_head *head)
{
    (void)head;
    if (!dev)
        return;
    call_netdevice_notifiers(NETDEV_UNREGISTER, dev);
    lx_unregister(dev);
}

void unregister_netdev(struct net_device *dev)
{
    rtnl_lock();
    lx_unregister(dev);
    rtnl_unlock();
}

// rtnl is the caller's, as on linux: unregister_netdevice_queue took it a second time and
// waited for itself.
static void lx_unregister(struct net_device *dev)
{
    if (test_and_clear_bit(__LINK_STATE_START, &dev->state) && dev->netdev_ops->ndo_stop)
        dev->netdev_ops->ndo_stop(dev);
    if (dev == lx_bridged)
        lx_broker_call(LX_KLD_OP_NET_CARRIER, 0, 0, 0, 0);
    dev->reg_state = NETREG_UNREGISTERED;
    for (int i = 0; i < lx_netdev_count; i++)
        if (lx_netdevs[i] == dev)
            lx_netdevs[i] = lx_netdevs[--lx_netdev_count];
}

void netif_carrier_on(struct net_device *dev)
{
    if (test_and_clear_bit(__LINK_STATE_NOCARRIER, &dev->state)) {
        lx_log("[lx_net] ");
        lx_log(dev->name);
        lx_log(": carrier on\n");
        if (dev == lx_bridged)
            lx_broker_call(LX_KLD_OP_NET_CARRIER, 1, 0, 0, 0);
    }
}

void netif_carrier_off(struct net_device *dev)
{
    if (!test_and_set_bit(__LINK_STATE_NOCARRIER, &dev->state)) {
        if (dev == lx_bridged)
            lx_broker_call(LX_KLD_OP_NET_CARRIER, 0, 0, 0, 0);
    }
}

void netif_tx_stop_all_queues(struct net_device *dev)
{
    for (unsigned int i = 0; i < dev->num_tx_queues; i++)
        netif_tx_stop_queue(netdev_get_tx_queue(dev, i));
}

#ifndef KLD_SKB_UPSTREAM
void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *newsk)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_queue_tail(list, newsk);
    spin_unlock_irqrestore(&list->lock, flags);
}

void skb_queue_head(struct sk_buff_head *list, struct sk_buff *newsk)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    __skb_queue_head(list, newsk);
    spin_unlock_irqrestore(&list->lock, flags);
}

struct sk_buff *skb_dequeue(struct sk_buff_head *list)
{
    unsigned long flags;
    struct sk_buff *skb;
    spin_lock_irqsave(&list->lock, flags);
    skb = __skb_dequeue(list);
    spin_unlock_irqrestore(&list->lock, flags);
    return skb;
}

void skb_queue_purge_reason(struct sk_buff_head *list, enum skb_drop_reason reason)
{
    struct sk_buff *skb;
    while ((skb = skb_dequeue(list)) != NULL)
        kfree_skb_reason(skb, reason);
}

void kfree_skb_list_reason(struct sk_buff *segs, enum skb_drop_reason reason)
{
    while (segs) {
        struct sk_buff *next = segs->next;
        kfree_skb_reason(segs, reason);
        segs = next;
    }
}

void skb_add_rx_frag_netmem(struct sk_buff *skb, int i, netmem_ref netmem,
                            int off, int size, unsigned int truesize)
{
    skb_fill_netmem_desc(skb, i, netmem, off, size);
    skb->len += size;
    skb->data_len += size;
    skb->truesize += truesize;
}
#endif /* !KLD_SKB_UPSTREAM */

// the real net/core/flow_dissector.c (CORELIB_COMMON) has the siphash flow
// hash and wins where it is linked; this FNV fallback is only for a family
// that does not link that core, and it is weak exactly for that.
__attribute__((weak)) void __skb_get_hash_net(const struct net *net,
                                              struct sk_buff *skb)
{
    (void)net;
    if (!skb)
        return;
    u32 h = 2166136261u;
    unsigned int n = skb_headlen(skb);
    const u8 *p = skb->data;
    if (n > 64)
        n = 64;
    for (unsigned int i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    skb->hash = h ? h : 1;
    skb->sw_hash = 1;
}

u32 csum_partial(const void *buff, int len, u32 sum)
{
    const u8 *p = (const u8 *)buff;
    u32 s = sum;
    while (len > 1) {
        s += (u32)p[0] | ((u32)p[1] << 8);
        p += 2;
        len -= 2;
    }
    if (len)
        s += p[0];
    return s;
}

#ifndef KLD_SKB_UPSTREAM
// net/core/skbuff.c's skb_copy_and_csum_dev. every rtl8139 TX frame goes
// through this (8139too copies the skb into its tx ring and asks for a
// checksum): copy the linear part, checksum the rest, then fold a partial
// checksum into the header at csum_offset. built from the shim's own
// skb_copy_bits/csum_partial, so no skbuff.c core comes along.
void skb_copy_and_csum_dev(const struct sk_buff *skb, u8 *to)
{
    long csstart;
    if (skb->ip_summed == CHECKSUM_PARTIAL)
        csstart = skb_checksum_start_offset(skb);
    else
        csstart = (long)skb_headlen(skb);
    if (csstart < 0) csstart = 0;
    if (csstart > (long)skb_headlen(skb)) csstart = (long)skb_headlen(skb);

    if (csstart)
        skb_copy_bits(skb, 0, to, (int)csstart);

    __wsum csum = 0;
    if (csstart != (long)skb->len) {
        int rem = (int)skb->len - (int)csstart;
        skb_copy_bits(skb, (int)csstart, to + csstart, rem);
        csum = csum_partial(to + csstart, rem, 0);
    }
    if (skb->ip_summed == CHECKSUM_PARTIAL) {
        long csstuff = csstart + (long)skb->csum_offset;
        if (csstuff >= 0 && csstuff + 2 <= (long)skb->len)
            *((__sum16 *)(to + csstuff)) = csum_fold(csum);
    }
}
struct sk_buff *skb_clone(struct sk_buff *skb, gfp_t gfp)
{
    if (!skb)
        return NULL;
    unsigned int headroom = skb_headroom(skb);
    struct sk_buff *n = __alloc_skb(headroom + skb->len + 64, gfp, 0, 0);
    if (!n)
        return NULL;
    skb_reserve(n, (int)headroom);
    unsigned char *to = skb_put(n, skb->len);
    if (skb_copy_bits(skb, 0, to, (int)skb->len)) {
        kfree_skb(n);
        return NULL;
    }
    n->dev = skb->dev;
    n->protocol = skb->protocol;
    n->priority = skb->priority;
    n->mark = skb->mark;
    n->ip_summed = skb->ip_summed;
    memcpy(n->cb, skb->cb, sizeof(n->cb));
    return n;
}
#endif /* !KLD_SKB_UPSTREAM */

// skb_copy on the shim's linear+frag model. it mirrors the headers skb_clone keeps plus the
// three header offsets. families that link the upstream skb core use that instead.
#ifndef KLD_SKB_UPSTREAM
static void lx_skb_copy_header(struct sk_buff *n, const struct sk_buff *skb)
{
    n->dev = skb->dev;
    n->sk = skb->sk;
    n->protocol = skb->protocol;
    n->priority = skb->priority;
    n->mark = skb->mark;
    n->pkt_type = skb->pkt_type;
    n->ip_summed = skb->ip_summed;
    n->csum = skb->csum;
    n->encapsulation = skb->encapsulation;
    memcpy(n->cb, skb->cb, sizeof(n->cb));
    n->mac_header = skb->mac_header;
    n->network_header = skb->network_header;
    n->transport_header = skb->transport_header;
}

struct sk_buff *skb_copy(const struct sk_buff *skb, gfp_t gfp_mask)
{
    int headerlen = skb_headroom(skb);
    unsigned int size = skb_end_offset(skb) + skb->data_len;
    struct sk_buff *n = __alloc_skb(size, gfp_mask, 0, NUMA_NO_NODE);

    if (!n)
        return NULL;
    skb_reserve(n, headerlen);
    skb_put(n, skb->len);
    if (skb_copy_bits(skb, -headerlen, n->head, headerlen + skb->len)) {
        kfree_skb(n);
        return NULL;
    }
    lx_skb_copy_header(n, skb);
    return n;
}

struct sk_buff *skb_copy_expand(const struct sk_buff *skb, int newheadroom,
                                int newtailroom, gfp_t gfp_mask)
{
    int oldheadroom = skb_headroom(skb);
    int head_copy_len, head_copy_off, delta;
    struct sk_buff *n = __alloc_skb(newheadroom + skb->len + newtailroom,
                                    gfp_mask, 0, NUMA_NO_NODE);

    if (!n)
        return NULL;
    skb_reserve(n, newheadroom);
    skb_put(n, skb->len);

    // copy at most the old headroom; a larger new headroom leaves a gap at the
    // front and shifts the header offsets by the difference.
    head_copy_len = oldheadroom;
    head_copy_off = 0;
    if (newheadroom <= head_copy_len)
        head_copy_len = newheadroom;
    else
        head_copy_off = newheadroom - head_copy_len;

    if (skb_copy_bits(skb, -head_copy_len, n->head + head_copy_off,
                      skb->len + head_copy_len)) {
        kfree_skb(n);
        return NULL;
    }
    lx_skb_copy_header(n, skb);

    delta = newheadroom - oldheadroom;
    if (skb_mac_header_was_set(n))
        n->mac_header += delta;
    n->network_header += delta;
    if (skb_transport_header_was_set(n))
        n->transport_header += delta;
    return n;
}

int skb_ensure_writable(struct sk_buff *skb, unsigned int write_len)
{
    if (!pskb_may_pull(skb, write_len))
        return -ENOMEM;
    if (!skb_cloned(skb) || skb_clone_writable(skb, write_len))
        return 0;
    return pskb_expand_head(skb, 0, 0, GFP_ATOMIC);
}

void skb_unlink(struct sk_buff *skb, struct sk_buff_head *list)
{
    unsigned long flags;

    spin_lock_irqsave(&list->lock, flags);
    __skb_unlink(skb, list);
    spin_unlock_irqrestore(&list->lock, flags);
}
#endif /* !KLD_SKB_UPSTREAM */

// a driver's NAPI poll hands a whole list; the shim's netif_receive_skb is the
// single-skb deliverer, so walk the list and deliver each.
void netif_receive_skb_list(struct list_head *head)
{
    struct sk_buff *skb, *next;

    list_for_each_entry_safe(skb, next, head, list) {
        list_del(&skb->list);
        netif_receive_skb(skb);
    }
}

// the budget only controls deferred freeing (it is 0 for a driver that does not use it).
// With no NAPI deferral here, the drop path is the right one.
// napi_consume_skb comes from net/core/skbuff.c when the skb core is linked.
#ifndef KLD_SKB_UPSTREAM
void napi_consume_skb(struct sk_buff *skb, int budget)
{
    (void)budget;
    if (skb)
        sk_skb_reason_drop(NULL, skb, SKB_DROP_REASON_NOT_SPECIFIED);
}
#endif /* !KLD_SKB_UPSTREAM */

void netif_device_detach(struct net_device *dev)
{
    if (test_and_clear_bit(__LINK_STATE_PRESENT, &dev->state) && netif_running(dev))
        netif_tx_stop_all_queues(dev);
}

void netif_device_attach(struct net_device *dev)
{
    if (!test_and_set_bit(__LINK_STATE_PRESENT, &dev->state) && netif_running(dev)) {
        netif_tx_wake_all_queues(dev);
        lx_xmit_kick();
    }
}

struct rtnl_link_stats64 *dev_get_stats(struct net_device *dev, struct rtnl_link_stats64 *storage)
{
    memset(storage, 0, sizeof(*storage));
    if (dev->netdev_ops && dev->netdev_ops->ndo_get_stats64)
        dev->netdev_ops->ndo_get_stats64(dev, storage);
    else
        netdev_stats_to_stats64(storage, &dev->stats);
    return storage;
}

void netdev_set_default_ethtool_ops(struct net_device *dev,
                                    const struct ethtool_ops *ops)
{
    if (!dev->ethtool_ops)
        dev->ethtool_ops = ops;
}

void netdev_stats_to_stats64(struct rtnl_link_stats64 *stats64, const struct net_device_stats *netdev_stats)
{
    size_t n = sizeof(*netdev_stats) / sizeof(unsigned long);
    const atomic_long_t *src = (const atomic_long_t *)netdev_stats;
    u64 *dst = (u64 *)stats64;
    for (size_t i = 0; i < n && i < sizeof(*stats64) / sizeof(u64); i++)
        dst[i] = (u64)atomic_long_read(&src[i]);
}

// net/core/dev.c's standard ndo_get_stats64 for drivers that account into
// dev->tstats (usbnet's rx/tx completion); alloc_netdev_mqs always allocates
// the shim netdev's pcpu_sw_netstats, so the two halves are the upstream ones.
// rndis_host stores this function's ADDRESS in its netdev_ops, which the census
// refuses to fake as a function stub.
void dev_get_tstats64(struct net_device *dev, struct rtnl_link_stats64 *s)
{
    netdev_stats_to_stats64(s, &dev->stats);
    dev_fetch_sw_netstats(s, dev->tstats);
}


void netdev_rss_key_fill(void *buffer, size_t len)
{
    static u8 key[NETDEV_RSS_KEY_LEN];
    static int filled;
    if (!filled) {
        lx_os_random(key, sizeof(key));
        filled = 1;
    }
    memcpy(buffer, key, len < sizeof(key) ? len : sizeof(key));
}

// drives Kurono's network loop body every 10 ms from a preemptive ring-3
// thread (see KldNet::Tick in the kernel for the starvation it works around).
// the wait is a timed futex on a word nobody wakes, re-armed against the clock
// so an early return never turns into a spin.
static int lx_net_tick_thread(void *arg)
{
    static volatile unsigned int never;
    (void)arg;
    for (;;) {
        unsigned long long end = lx_os_now_ns() + 10000000ull;
        unsigned long long now;
        while ((now = lx_os_now_ns()) < end)
            lx_os_futex_wait(&never, 0, (long long)(end - now));
        lx_broker_call(LX_KLD_OP_NET_TICK, 0, 0, 0, 0);
    }
    return 0;
}

// bring-up: what `ip link set eth0 up` does, then attach to Kurono
static int lx_net_open(struct net_device *dev)
{
    int rc = 0;
    rtnl_lock();
    set_bit(__LINK_STATE_START, &dev->state);
    if (dev->netdev_ops->ndo_open)
        rc = dev->netdev_ops->ndo_open(dev);
    if (rc) {
        clear_bit(__LINK_STATE_START, &dev->state);
    } else {
        dev->flags |= IFF_UP;
        if (dev->netdev_ops->ndo_set_rx_mode)
            dev->netdev_ops->ndo_set_rx_mode(dev);
    }
    rtnl_unlock();
    return rc;
}

struct net_device *__dev_get_by_index(struct net *net, int ifindex)
{
    (void)net;
    for (int i = 0; i < lx_netdev_count; i++)
        if (lx_netdevs[i] && (int)lx_netdevs[i]->ifindex == ifindex)
            return lx_netdevs[i];
    return NULL;
}

struct net_device *dev_get_by_index(struct net *net, int ifindex)
{
    return __dev_get_by_index(net, ifindex);
}

static struct net_device *lx_netdev_by_name(const char *name);

int lx_net_ifindex_name(const char *name)
{
    struct net_device *dev = lx_netdev_by_name(name);
    return dev ? (int)dev->ifindex : -ENODEV;
}

int lx_net_count(void)
{
    return lx_netdev_count;
}

// Hand one Ethernet frame to a named netdev the way the kernel's IP stack does:
// allocate an skb, copy the frame in at the Ethernet header, and run the real
// dev_queue_xmit -> ndo_start_xmit path. The frame then crosses whatever medium
// the driver implements (hwsim: in memory, to the peer radio).
int lx_net_send_name(const char *name, const void *frame, unsigned int len)
{
    struct net_device *dev = lx_netdev_by_name(name);
    if (!dev || !frame || len < ETH_HLEN)
        return -EINVAL;
    if (!test_bit(__LINK_STATE_START, &dev->state))
        return -ENETDOWN;
    struct sk_buff *skb = alloc_skb(len + dev->hard_header_len + 32, GFP_KERNEL);
    if (!skb)
        return -ENOMEM;
    skb_reserve(skb, dev->hard_header_len + 16);
    skb->dev = dev;
    memcpy(skb_put(skb, len), frame, len);
    skb_reset_mac_header(skb);
    skb_set_network_header(skb, ETH_HLEN);
    skb->protocol = ((const struct ethhdr *)frame)->h_proto;
    skb->ip_summed = CHECKSUM_NONE;
    skb_set_queue_mapping(skb, 0);
    return __dev_queue_xmit(skb, NULL);
}

// Register a receive observer on a named netdev: fn() is called with the
// Ethernet frame of every skb netif_receive_skb() hands up on that dev. Several
// netdevs can be watched at once (a link has two ends); fn == NULL clears.
//
void lx_net_tap(const char *name,
                void (*fn)(const unsigned char *data, unsigned int len))
{
    struct net_device *dev = name ? lx_netdev_by_name(name) : NULL;
    // fn == NULL clears every watcher (of this netdev when one is named).
    // Otherwise reuse a slot already watching it, else take the first free.
    //
    if (!fn) {
        for (int i = 0; i < LX_TAP_MAX; i++) {
            if (!name || lx_tap_dev[i] == dev) {
                lx_tap_fn[i] = NULL;
                lx_tap_dev[i] = NULL;
            }
        }
        return;
    }
    if (!dev)
        return;
    for (int i = 0; i < LX_TAP_MAX; i++) {
        if (lx_tap_dev[i] == dev) {
            lx_tap_fn[i] = fn;
            return;
        }
    }
    for (int i = 0; i < LX_TAP_MAX; i++) {
        if (!lx_tap_fn[i]) {
            lx_tap_fn[i] = fn;
            lx_tap_dev[i] = dev;
            return;
        }
    }
}

int lx_net_open_name(const char *name)
{
    struct net_device *dev = lx_netdev_by_name(name);
    return dev ? lx_net_open(dev) : -ENODEV;
}

int lx_net_close_name(const char *name)
{
    struct net_device *dev = lx_netdev_by_name(name);
    if (!dev)
        return -ENODEV;
    rtnl_lock();
    dev_close(dev);
    rtnl_unlock();
    return 0;
}

// dev_close does the same work as lx_net_close_name, with the notifier and rtnl handling a
// driver expects. the caller already holds rtnl; taking it again hung forever and broke the
// wi-fi kill switch and firmware restarts.
void dev_close(struct net_device *dev)
{
    if (!dev || !(dev->flags & IFF_UP))
        return;
    call_netdevice_notifiers(NETDEV_GOING_DOWN, dev);   // cfg80211 leaves its network here
    if (test_and_clear_bit(__LINK_STATE_START, &dev->state) &&
        dev->netdev_ops && dev->netdev_ops->ndo_stop)
        dev->netdev_ops->ndo_stop(dev);
    dev->flags &= ~IFF_UP;
    netif_carrier_off(dev);
    call_netdevice_notifiers(NETDEV_DOWN, dev);
}

// linux's dev_watchdog: a queue that stays stopped for watchdog_timeo with the link up is a
// card that lost an interrupt or hangs, and ndo_tx_timeout is where its driver resets it.
// nobody called it: the network was dead until the machine was started again.
static int lx_watchdog_thread(void *arg)
{
    struct net_device *dev = arg;
    unsigned long seen = 0;      // trans_start 0: the queue was never used, count from here
    for (;;) {
        lx_os_sleep_ns(1000000000ull);
        int there = 0;
        for (int i = 0; i < lx_netdev_count; i++) there |= lx_netdevs[i] == dev;
        if (!there)
            return 0;            // unplugged, its memory is about to go
        if (!test_bit(__LINK_STATE_START, &dev->state) || !netif_device_present(dev) || !netif_carrier_ok(dev)) {
            seen = 0;
            continue;
        }
        long timeo = dev->watchdog_timeo > 0 ? dev->watchdog_timeo : 5 * HZ;
        for (unsigned int i = 0; i < dev->real_num_tx_queues; i++) {
            struct netdev_queue *q = netdev_get_tx_queue(dev, i);
            if (!netif_xmit_stopped(q)) { if (!i) seen = 0; continue; }
            if (!i && !seen) seen = jiffies;
            unsigned long from = READ_ONCE(q->trans_start);
            if (!from || time_before(from, seen)) from = seen ? seen : jiffies;
            if (!time_after(jiffies, from + (unsigned long)timeo))
                continue;
            lx_log("[lx_net] "); lx_log(dev->name);
            lx_log(": transmit queue "); lx_log_u(i);
            lx_log(" stopped for "); lx_log_u((jiffies - from) / HZ);
            lx_log(" s, the driver resets the card\n");
            lx_softirq_enter();
            dev->netdev_ops->ndo_tx_timeout(dev, i);
            lx_softirq_exit();
            WRITE_ONCE(q->trans_start, jiffies);
            seen = jiffies;      // again after another full wait
            break;
        }
    }
    return 0;
}

int lx_net_watchdog_start(struct net_device *dev)
{
    if (!dev->netdev_ops || !dev->netdev_ops->ndo_tx_timeout)
        return 0;
    lx_task_spawn("kld-txwatch", lx_watchdog_thread, dev);
    return 1;
}

// open one netdev and, when no device is bridged yet, attach it to Kurono's
// eth0 through the broker. returns 0 once dev is open (bridged or not). the body
// of the old bringup_all loop, unchanged; lx_net_bridge_name uses it for the one
// interface the wi-fi service owns.
static int lx_net_bridge_dev(struct net_device *dev)
{
    lx_log("[lx_net] opening ");
    lx_log(dev->name);
    lx_log(" (ndo_open)\n");
    int rc = (dev->flags & IFF_UP) ? 0 : lx_net_open(dev);
    lx_log("[lx_net] ndo_open returned ");
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)-rc); } else lx_log_u((unsigned long)rc);
    lx_log("\n");
    if (rc || lx_bridged)
        return rc;
    void *va = lx_os_reserve((unsigned long)LX_NET_PAGES * 4096ul);
    if (!va)
        return 0;
    unsigned long mlo = 0, mhi = 0;
    for (int b = 0; b < 4; b++) mlo |= (unsigned long)dev->dev_addr[b] << (8 * b);
    mhi = (unsigned long)dev->dev_addr[4] | ((unsigned long)dev->dev_addr[5] << 8);
    long r = lx_broker_call(LX_KLD_OP_NET_ATTACH, (unsigned long)va, mlo, mhi, 2);   // 2: 256 slot rings
    if (r < 0) {
        lx_log("[lx_net] broker NET_ATTACH failed\n");
        return 0;
    }
    lx_ring = va;
    lx_txs = lx_ring->tx_slots;
    lx_rxs = lx_ring->rx_slots;
    if (!lx_txs || lx_txs > LX_NET_TX_SLOTS || !lx_rxs || lx_rxs > LX_NET_RX_SLOTS) {
        lx_log("[lx_net] bad ring geometry\n");
        lx_txs = 64; lx_rxs = 128;
    }
    lx_early_kick = lx_ring->early_kick;
    lx_tx_len = (volatile unsigned short *)((char *)va + sizeof(struct lx_net_ring));
    lx_rx_len = lx_tx_len + lx_txs;
    lx_rx_tsc = (volatile unsigned long long *)(((unsigned long)(lx_rx_len + lx_rxs) + 7) & ~7ul);
    lx_ring_tx = (unsigned char *)va + 4096;
    lx_ring_rx = lx_ring_tx + lx_txs * LX_NET_SLOT_BYTES;
    lx_log("[lx_net] rings tx ");
    lx_log_u(lx_txs);
    lx_log(" rx ");
    lx_log_u(lx_rxs);
    lx_log("\n");
    if (lx_ring->magic != LX_NET_MAGIC)
        lx_log("[lx_net] WARNING: ring magic mismatch\n");
    lx_bridged = dev;
    lx_task_spawn("kld-xmit", lx_xmit_thread, dev);
    lx_task_spawn("kld-nettick", lx_net_tick_thread, NULL);
    lx_net_watchdog_start(dev);
    lx_log("[lx_net] ");
    lx_log(dev->name);
    lx_log(" attached to Kurono eth0\n");
    if (netif_carrier_ok(dev))
        lx_broker_call(LX_KLD_OP_NET_CARRIER, 1, 0, 0, 0);
    return 0;
}

void lx_net_bringup_all(void)
{
    for (int i = 0; i < lx_netdev_count; i++)
        lx_net_bridge_dev(lx_netdevs[i]);
}

static struct net_device *lx_netdev_by_name(const char *name)
{
    for (int i = 0; i < lx_netdev_count; i++)
        if (lx_netdevs[i] && strcmp(lx_netdevs[i]->name, name) == 0)
            return lx_netdevs[i];
    return NULL;
}

// bridge exactly one named interface (the wi-fi service's station vif) instead
// of every netdev: on a radio that also carries AP or monitor vifs, bringup_all
// would open and attach whichever came first. -ENODEV when there is no such
// netdev.
int lx_net_bridge_name(const char *name)
{
    struct net_device *dev = lx_netdev_by_name(name);
    return dev ? lx_net_bridge_dev(dev) : -ENODEV;
}

static int lx_wiphy_report_thread(void *arg)
{
    (void)arg;
    for (int guard = 0; guard < 1200; guard++) {
        struct net_device *dev = lx_netdev_by_name("wlan0");
        if (dev && dev->ieee80211_ptr) {
            struct wireless_dev *wdev = dev->ieee80211_ptr;
            struct wiphy *wiphy = wdev->wiphy;
            if (wiphy) {
                int n24 = wiphy->bands[NL80211_BAND_2GHZ] ?
                          wiphy->bands[NL80211_BAND_2GHZ]->n_channels : 0;
                int n5 = wiphy->bands[NL80211_BAND_5GHZ] ?
                         wiphy->bands[NL80211_BAND_5GHZ]->n_channels : 0;
                int n6 = wiphy->bands[NL80211_BAND_6GHZ] ?
                         wiphy->bands[NL80211_BAND_6GHZ]->n_channels : 0;
                lx_log("[kld-iwlwifi] wiphy registered: ");
                lx_log_line(dev_name(&wiphy->dev) ? dev_name(&wiphy->dev) : "?");
                lx_log("[kld-iwlwifi] bands: 2.4GHz=");
                lx_log_u((unsigned long)n24);
                lx_log(" 5GHz=");
                lx_log_u((unsigned long)n5);
                lx_log(" 6GHz=");
                lx_log_u((unsigned long)n6);
                lx_log(" irq_deliveries=");
                lx_log_u(lx_irq_total());
                lx_log("\n");
                return 0;
            }
        }
        lx_os_sleep_ns(100000000);
    }
    lx_log("[kld-iwlwifi] wiphy NOT registered after 120 s\n");
    return 1;
}

void lx_net_wiphy_report(void)
{
    lx_task_spawn("kld-wiphy", lx_wiphy_report_thread, NULL);
}

void lx_net_stats_log(void)
{
    lx_log("[lx_net] rx frames ");
    lx_log_u(lx_rx_frames);
    lx_log(" rx dropped ");
    lx_log_u(lx_rx_dropped);
    lx_log(" tx frames ");
    lx_log_u(lx_tx_frames);
    lx_log(" tx busy ");
    lx_log_u(lx_tx_busy);
    if (lx_bridged && lx_ring) {
        struct netdev_queue *q = netdev_get_tx_queue(lx_bridged, 0);
        lx_log(" | txq state ");
        lx_log_hex(q->state);
        lx_log(" dql queued ");
        lx_log_u(q->dql.num_queued);
        lx_log(" completed ");
        lx_log_u(q->dql.num_completed);
        lx_log(" limit ");
        lx_log_u(q->dql.limit);
        lx_log(" ring prod ");
        lx_log_u(lx_ring->tx_prod);
        lx_log(" cons ");
        lx_log_u(lx_ring->tx_cons);
        lx_log(" kdrops ");
        lx_log_u(lx_ring->tx_drops);
        lx_log(" xmit loops ");
        lx_log_u(lx_xmit_loops);
        lx_log(" waits ");
        lx_log_u(lx_xmit_waits);
        lx_log(" rx batch avg/max ");
        lx_log_u(lx_rx_batch_n ? lx_rx_batch_sum / lx_rx_batch_n : 0);
        lx_log("/");
        lx_log_u(lx_rx_batch_max);
        lx_log(" tx batch avg/max ");
        lx_log_u(lx_tx_batch_n ? lx_tx_batch_sum / lx_tx_batch_n : 0);
        lx_log("/");
        lx_log_u(lx_tx_batch_max);
    }
    lx_log("\n");
}


// net/core/dev.c: set the active tx and rx queue counts, increasing first so a
// refusal leaves only decreases behind.
int netif_set_real_num_queues(struct net_device *dev,
                              unsigned int txq, unsigned int rxq)
{
    unsigned int old_rxq = dev->real_num_rx_queues;
    int err;

    if (txq < 1 || txq > dev->num_tx_queues ||
        rxq < 1 || rxq > dev->num_rx_queues)
        return -EINVAL;
    if (rxq > dev->real_num_rx_queues) {
        err = netif_set_real_num_rx_queues(dev, rxq);
        if (err)
            return err;
    }
    if (txq > dev->real_num_tx_queues) {
        err = netif_set_real_num_tx_queues(dev, txq);
        if (err)
            goto undo_rx;
    }
    if (rxq < dev->real_num_rx_queues)
        (void)netif_set_real_num_rx_queues(dev, rxq);
    if (txq < dev->real_num_tx_queues)
        (void)netif_set_real_num_tx_queues(dev, txq);
    return 0;
undo_rx:
    (void)netif_set_real_num_rx_queues(dev, old_rxq);
    return err;
}

// net/core/dev.c traffic-class queue map. no XPS maps in the container.
void netdev_reset_tc(struct net_device *dev)
{
    dev->num_tc = 0;
    memset(dev->tc_to_txq, 0, sizeof(dev->tc_to_txq));
    memset(dev->prio_tc_map, 0, sizeof(dev->prio_tc_map));
}

int netdev_set_tc_queue(struct net_device *dev, u8 tc, u16 count, u16 offset)
{
    if (tc >= dev->num_tc)
        return -EINVAL;
    dev->tc_to_txq[tc].count = count;
    dev->tc_to_txq[tc].offset = offset;
    return 0;
}

int netdev_set_num_tc(struct net_device *dev, u8 num_tc)
{
    if (num_tc > TC_MAX_QUEUE)
        return -EINVAL;
    dev->num_tc = num_tc;
    return 0;
}

// net/core/dev.c: finish an L4 checksum in software for a frame a device cannot
// offload. the linear head carries the checksum field; this copies the frame
// through skb_copy_bits so frag lists are covered too.
int skb_checksum_help(struct sk_buff *skb)
{
    int offset, ret = 0;
    u32 sum = 0;

    if (!skb)
        return -EINVAL;
    if (skb->ip_summed == CHECKSUM_COMPLETE)
        goto out_set;
    if (unlikely(skb_is_gso(skb)))
        return -EINVAL;
    offset = skb_checksum_start_offset(skb);
    if (offset < 0 || offset > (int)skb->len)
        return -EINVAL;
    {
        u8 b[128];
        int left = (int)skb->len - offset;
        int pos = offset;
        while (left > 0) {
            int n = left < (int)sizeof(b) ? left : (int)sizeof(b);
            if (skb_copy_bits(skb, pos, b, n))
                return -EFAULT;
            sum = csum_partial(b, n, sum);
            pos += n;
            left -= n;
        }
    }
    offset += skb->csum_offset;
    if (offset < 0 || offset + 2 > (int)skb_headlen(skb))
        return -EINVAL;
    ret = skb_ensure_writable(skb, (unsigned int)offset + 2);
    if (ret)
        return ret;
    *(__sum16 *)(skb->data + offset) = csum_fold(sum) ?: (__sum16)0xffff;
out_set:
    skb->ip_summed = CHECKSUM_NONE;
    return ret;
}


// sch_generic.c: stop every tx queue while a driver walks its queue list.
void netif_tx_lock(struct net_device *dev)
{
    spin_lock(&dev->tx_global_lock);
    for (unsigned i = 0; i < dev->num_tx_queues; i++) {
        struct netdev_queue *txq = netdev_get_tx_queue(dev, i);
        __netif_tx_lock(txq, 0);
        set_bit(__QUEUE_STATE_FROZEN, &txq->state);
        __netif_tx_unlock(txq);
    }
}

void netif_tx_unlock(struct net_device *dev)
{
    for (unsigned i = 0; i < dev->num_tx_queues; i++) {
        struct netdev_queue *txq = netdev_get_tx_queue(dev, i);
        clear_bit(__QUEUE_STATE_FROZEN, &txq->state);
        netif_schedule_queue(txq);
    }
    spin_unlock(&dev->tx_global_lock);
}

// end of file.