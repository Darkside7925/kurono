// lx_emul: the net_device helpers above the skb/NAPI core that drivers and the imported
// net/ethernet/eth.c call. They are kept out of lx_net.c, so the skb core can be replaced by the
// upstream one without touching them. Features are recomputed with upstream's netdev_fix_features
// rules, and the driver's own ndo_fix_features/ndo_set_features are consulted.

#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/rtnetlink.h>
#include <linux/stdarg.h>
#include <net/hotdata.h>

#include "lx_kshim.h"

// TSO/GSO limits
// net/core/dev.h has these two as static inlines over the same two writes; a
// kernel-context TU cannot include net/core/dev.h (it declares the whole
// private core), so the body is written out.
void netif_set_tso_max_size(struct net_device *dev, unsigned int size)
{
    dev->tso_max_size = min(GSO_MAX_SIZE, size);
    if (size < READ_ONCE(dev->gso_max_size)) {
        WRITE_ONCE(dev->gso_max_size, size);
        if (size <= GSO_LEGACY_MAX_SIZE)
            WRITE_ONCE(dev->gso_ipv4_max_size, size);
    }
    if (size < READ_ONCE(dev->gso_ipv4_max_size))
        WRITE_ONCE(dev->gso_ipv4_max_size, size);
}

void netif_set_tso_max_segs(struct net_device *dev, unsigned int segs)
{
    dev->tso_max_segs = segs;
    if (segs < READ_ONCE(dev->gso_max_segs))
        WRITE_ONCE(dev->gso_max_segs, segs);
}

// statistics
// the shim's pcpu_sw_netstats is one copy on one shim cpu; the loop is the
// upstream one so nothing changes when the cpu count grows.
void dev_fetch_sw_netstats(struct rtnl_link_stats64 *s,
                           const struct pcpu_sw_netstats __percpu *netstats)
{
    int cpu;

    for_each_possible_cpu(cpu) {
        u64 rx_packets, rx_bytes, tx_packets, tx_bytes;
        const struct pcpu_sw_netstats *stats;
        unsigned int start;

        stats = per_cpu_ptr(netstats, cpu);
        do {
            start = u64_stats_fetch_begin(&stats->syncp);
            rx_packets = u64_stats_read(&stats->rx_packets);
            rx_bytes = u64_stats_read(&stats->rx_bytes);
            tx_packets = u64_stats_read(&stats->tx_packets);
            tx_bytes = u64_stats_read(&stats->tx_bytes);
        } while (u64_stats_fetch_retry(&stats->syncp, start));

        s->rx_packets += rx_packets;
        s->rx_bytes += rx_bytes;
        s->tx_packets += tx_packets;
        s->tx_bytes += tx_bytes;
    }
}

// ethtool string tables
// drivers fill ETH_GSTRING_LEN slots while walking their stats/string arrays.
void ethtool_sprintf(u8 **data, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vsnprintf(*data, ETH_GSTRING_LEN, fmt, args);
    va_end(args);

    *data += ETH_GSTRING_LEN;
}

void ethtool_puts(u8 **data, const char *str)
{
    strscpy(*data, str, ETH_GSTRING_LEN);
    *data += ETH_GSTRING_LEN;
}

// feature recomputation
static bool lx_has_ip_or_hw_csum(netdev_features_t features)
{
    netdev_features_t ip_csum_mask = NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM;
    bool ip_csum = (features & ip_csum_mask) == ip_csum_mask;
    bool hw_csum = features & NETIF_F_HW_CSUM;

    return ip_csum || hw_csum;
}

// (linux: net/core/dev.c netdev_fix_features) every dependency rule that does
// not need a stacked device. copied rule for rule.
static netdev_features_t lx_fix_features(struct net_device *dev,
                                         netdev_features_t features)
{
    if ((features & NETIF_F_HW_CSUM) &&
        (features & (NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM))) {
        netdev_warn(dev, "mixed HW and IP checksum settings.\n");
        features &= ~(NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM);
    }

    if ((features & NETIF_F_ALL_TSO) && !(features & NETIF_F_SG)) {
        netdev_dbg(dev, "Dropping TSO features since no SG feature.\n");
        features &= ~NETIF_F_ALL_TSO;
    }

    if ((features & NETIF_F_TSO) && !(features & NETIF_F_HW_CSUM) &&
        !(features & NETIF_F_IP_CSUM)) {
        netdev_dbg(dev, "Dropping TSO features since no CSUM feature.\n");
        features &= ~NETIF_F_TSO;
        features &= ~NETIF_F_TSO_ECN;
    }

    if ((features & NETIF_F_TSO6) && !(features & NETIF_F_HW_CSUM) &&
        !(features & NETIF_F_IPV6_CSUM)) {
        netdev_dbg(dev, "Dropping TSO6 features since no CSUM feature.\n");
        features &= ~NETIF_F_TSO6;
    }

    if ((features & NETIF_F_TSO_MANGLEID) && !(features & NETIF_F_TSO))
        features &= ~NETIF_F_TSO_MANGLEID;

    if ((features & NETIF_F_ALL_TSO) == NETIF_F_TSO_ECN)
        features &= ~NETIF_F_TSO_ECN;

    if ((features & NETIF_F_GSO) && !(features & NETIF_F_SG)) {
        netdev_dbg(dev, "Dropping NETIF_F_GSO since no SG feature.\n");
        features &= ~NETIF_F_GSO;
    }

    if ((features & dev->gso_partial_features) &&
        !(features & NETIF_F_GSO_PARTIAL)) {
        netdev_dbg(dev,
                   "Dropping partially supported GSO features since no GSO partial.\n");
        features &= ~dev->gso_partial_features;
    }

    if (!(features & NETIF_F_RXCSUM)) {
        if (features & NETIF_F_GRO_HW) {
            netdev_dbg(dev, "Dropping NETIF_F_GRO_HW since no RXCSUM feature.\n");
            features &= ~NETIF_F_GRO_HW;
        }
    }

    if (features & NETIF_F_RXFCS) {
        if (features & NETIF_F_LRO) {
            netdev_dbg(dev, "Dropping LRO feature since RX-FCS is requested.\n");
            features &= ~NETIF_F_LRO;
        }

        if (features & NETIF_F_GRO_HW) {
            netdev_dbg(dev, "Dropping HW-GRO feature since RX-FCS is requested.\n");
            features &= ~NETIF_F_GRO_HW;
        }
    }

    if ((features & NETIF_F_GRO_HW) && (features & NETIF_F_LRO)) {
        netdev_dbg(dev, "Dropping LRO feature since HW-GRO is requested.\n");
        features &= ~NETIF_F_LRO;
    }

    if ((features & NETIF_F_HW_TLS_TX) && !lx_has_ip_or_hw_csum(features)) {
        netdev_dbg(dev, "Dropping TLS TX HW offload feature since no CSUM feature.\n");
        features &= ~NETIF_F_HW_TLS_TX;
    }

    if ((features & NETIF_F_HW_TLS_RX) && !(features & NETIF_F_RXCSUM)) {
        netdev_dbg(dev, "Dropping TLS RX HW offload feature since no RXCSUM feature.\n");
        features &= ~NETIF_F_HW_TLS_RX;
    }

    if ((features & NETIF_F_GSO_UDP_L4) && !lx_has_ip_or_hw_csum(features)) {
        netdev_dbg(dev, "Dropping USO feature since no CSUM feature.\n");
        features &= ~NETIF_F_GSO_UDP_L4;
    }

    return features;
}

// (linux: net/core/dev.c __netdev_update_features) minus the stacking pieces.
// returns 1 when dev->features changed, 0 when it did not or the driver
// refused, which is what netdev_update_features uses to decide on notifying.
int __netdev_update_features(struct net_device *dev)
{
    netdev_features_t features;
    int err;

    features = netdev_get_wanted_features(dev);

    if (dev->netdev_ops->ndo_fix_features)
        features = dev->netdev_ops->ndo_fix_features(dev, features);

    features = lx_fix_features(dev, features);

    if (dev->features == features)
        return 0;

    if (dev->netdev_ops->ndo_set_features)
        err = dev->netdev_ops->ndo_set_features(dev, features);
    else
        err = 0;

    if (err < 0) {
        netdev_err(dev, "set_features() failed (%d); leaving features\n", err);
        return 0;
    }

    if (!err)
        dev->features = features;
    return 1;
}

void netdev_features_change(struct net_device *dev)
{
    call_netdevice_notifiers(NETDEV_FEAT_CHANGE, dev);
}

void netdev_update_features(struct net_device *dev)
{
    if (__netdev_update_features(dev))
        netdev_features_change(dev);
}

void netdev_sw_irq_coalesce_default_on(struct net_device *dev)
{
    if (!IS_ENABLED(CONFIG_PREEMPT_RT)) {
        dev->gro_flush_timeout = 20000;
        dev->napi_defer_hard_irqs = 1;
    }
}

// protocol offload registry
// (linux: net/core/gro.c) list ordered by priority; lookups ignore an entry
// whose callback for that direction is NULL, exactly as upstream. the lock is
// gro.c's own static lock, not a net_hotdata member.
static DEFINE_SPINLOCK(lx_offload_lock);

void dev_add_offload(struct packet_offload *po)
{
    struct packet_offload *elem;

    spin_lock(&lx_offload_lock);
    list_for_each_entry(elem, &net_hotdata.offload_base, list) {
        if (po->priority < elem->priority)
            break;
    }
    list_add_rcu(&po->list, elem->list.prev);
    spin_unlock(&lx_offload_lock);
}

// (linux: net/core/gro.c __dev_remove_offload) the packet type may still be in
// use by a reader; the container's napi path does not walk the list, so the
// removal is final once the lock is dropped.
void __dev_remove_offload(struct packet_offload *po)
{
    list_del_rcu(&po->list);
}

struct packet_offload *gro_find_receive_by_type(__be16 type)
{
    struct list_head *offload_head = &net_hotdata.offload_base;
    struct packet_offload *ptype;

    list_for_each_entry_rcu(ptype, offload_head, list) {
        if (ptype->type != type || !ptype->callbacks.gro_receive)
            continue;
        return ptype;
    }
    return NULL;
}

struct packet_offload *gro_find_complete_by_type(__be16 type)
{
    struct list_head *offload_head = &net_hotdata.offload_base;
    struct packet_offload *ptype;

    list_for_each_entry_rcu(ptype, offload_head, list) {
        if (ptype->type != type || !ptype->callbacks.gro_complete)
            continue;
        return ptype;
    }
    return NULL;
}

// end of file.
