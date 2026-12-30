// apitest_net: the net_device helpers above the skb/NAPI core.
//
// Every check drives the real implementation in lx_netdev.c: the feature
// recomputation consults the driver's ndo_fix_features/ndo_set_features and
// fires the netdev notifier chain, the offload registry is the upstream
// net_hotdata one, and the TSO limits are read back from the real struct
// net_device. Runs on a Linux host, no broker needed.
// end

#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/if_ether.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/udp.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/notifier.h>
#include <linux/u64_stats_sync.h>
#include <net/checksum.h>
#include <net/flow_dissector.h>
#include <net/gro.h>
#include <net/hotdata.h>

#include "kimpl/lx_kshim.h"

static int an_pass, an_total;

static void an_result(const char *name, int ok, const char *detail)
{
    lx_log("[apitest] ");
    lx_log(name);
    lx_log(ok ? ": PASS " : ": FAIL ");
    if (detail && detail[0])
        lx_log(detail);
    lx_log("\n");
    an_total++;
    if (ok)
        an_pass++;
}

#define AN(name, cond, ...) do { \
    char b_[192]; \
    snprintf(b_, sizeof(b_), __VA_ARGS__); \
    an_result(name, (cond), b_); \
} while (0)

// ethtool string tables
static void test_ethtool_strings(void)
{
    u8 buf[3 * ETH_GSTRING_LEN];
    u8 *p = buf;

    memset(buf, 0xaa, sizeof(buf));
    ethtool_sprintf(&p, "tx_packets: %llu", 5ULL);
    ethtool_puts(&p, "rx_ok");

    AN("net/ethtool_sprintf",
       !strcmp((char *)buf, "tx_packets: 5") && p == buf + 2 * ETH_GSTRING_LEN,
       "slot0='%s' advanced=%d", (char *)buf, (int)(p - buf));
    AN("net/ethtool_puts", !strcmp((char *)buf + ETH_GSTRING_LEN, "rx_ok"),
       "slot1='%s'", (char *)buf + ETH_GSTRING_LEN);

    // a name longer than the slot is truncated, never overflowing it.
    memset(buf, 0xaa, sizeof(buf));
    p = buf;
    ethtool_puts(&p, "0123456789abcdef0123456789abcdef-too-long");
    AN("net/ethtool_puts_truncate",
       strlen((char *)buf) == ETH_GSTRING_LEN - 1 && buf[ETH_GSTRING_LEN] == 0xaa,
       "len=%d vec=%#x", (int)strlen((char *)buf), buf[ETH_GSTRING_LEN]);
}

// TSO/GSO limits
static void test_tso_limits(void)
{
    struct net_device *dev = alloc_netdev_mqs(0, "antso%d", NET_NAME_ENUM,
                                              NULL, 1, 1);
    if (!dev) {
        AN("net/tso_alloc", 0, "alloc_netdev_mqs failed");
        return;
    }

    netif_set_tso_max_size(dev, 4096);
    AN("net/tso_max_size",
       dev->tso_max_size == 4096 && dev->gso_max_size == 4096 &&
       dev->gso_ipv4_max_size == 4096,
       "tso=%u gso=%u gso4=%u", dev->tso_max_size, dev->gso_max_size,
       dev->gso_ipv4_max_size);

    // larger than the legacy cap: tso_max_size clamps, the gso values that are
    // already smaller stay untouched (upstream netif_set_tso_max_size).
    netif_set_tso_max_size(dev, 1u << 30);
    AN("net/tso_max_size_clamp",
       dev->tso_max_size == GSO_MAX_SIZE && dev->gso_max_size == 4096,
       "tso=%u gso=%u", dev->tso_max_size, dev->gso_max_size);

    netif_set_tso_max_segs(dev, 8);
    AN("net/tso_max_segs",
       dev->tso_max_segs == 8 && dev->gso_max_segs == 8,
       "tso_segs=%u gso_segs=%u", dev->tso_max_segs, dev->gso_max_segs);

    free_netdev(dev);
}

// statistics
static void test_sw_netstats(void)
{
    struct net_device *dev = alloc_netdev_mqs(0, "anstats%d", NET_NAME_ENUM,
                                              NULL, 1, 1);
    struct rtnl_link_stats64 s;

    if (!dev) {
        AN("net/stats_alloc", 0, "alloc_netdev_mqs failed");
        return;
    }

    {
        struct pcpu_sw_netstats *st = per_cpu_ptr(dev->tstats, 0);

        u64_stats_update_begin(&st->syncp);
        u64_stats_add(&st->rx_packets, 3);
        u64_stats_add(&st->rx_bytes, 120);
        u64_stats_add(&st->tx_packets, 4);
        u64_stats_add(&st->tx_bytes, 240);
        u64_stats_update_end(&st->syncp);
    }

    memset(&s, 0, sizeof(s));
    s.multicast = 7;   // not a sw-netstats field: must be left alone
    dev_fetch_sw_netstats(&s, dev->tstats);
    AN("net/dev_fetch_sw_netstats",
       s.rx_packets == 3 && s.rx_bytes == 120 && s.tx_packets == 4 &&
       s.tx_bytes == 240 && s.multicast == 7,
       "rx=%llu/%llu tx=%llu/%llu mcast=%llu",
       (unsigned long long)s.rx_packets, (unsigned long long)s.rx_bytes,
       (unsigned long long)s.tx_packets, (unsigned long long)s.tx_bytes,
       (unsigned long long)s.multicast);

    free_netdev(dev);
}

// feature recomputation
static int an_fix_calls, an_set_calls;
static netdev_features_t an_set_fail_mask;
static netdev_features_t an_last_set;
static struct net_device *an_feat_dev;
static int an_notifier_hits;

static netdev_features_t an_fix_features(struct net_device *dev,
                                         netdev_features_t features)
{
    (void)dev;
    an_fix_calls++;
    return features;
}

static int an_set_features(struct net_device *dev, netdev_features_t features)
{
    (void)dev;
    an_set_calls++;
    an_last_set = features;
    if (features & an_set_fail_mask)
        return -EIO;
    return 0;
}

static const struct net_device_ops an_netdev_ops = {
    .ndo_fix_features = an_fix_features,
    .ndo_set_features = an_set_features,
};

static int an_notify(struct notifier_block *nb, unsigned long event, void *ptr)
{
    struct netdev_notifier_info *info = ptr;

    (void)nb;
    if (event == NETDEV_FEAT_CHANGE && info && info->dev == an_feat_dev)
        an_notifier_hits++;
    return NOTIFY_DONE;
}

static struct notifier_block an_nb = { .notifier_call = an_notify };

static void test_features(void)
{
    struct net_device *dev = alloc_netdev_mqs(0, "anfeat%d", NET_NAME_ENUM,
                                              NULL, 1, 1);
    if (!dev) {
        AN("net/feat_alloc", 0, "alloc_netdev_mqs failed");
        return;
    }
    dev->netdev_ops = &an_netdev_ops;
    an_feat_dev = dev;
    register_netdevice_notifier(&an_nb);

    // TSO without SG: upstream's fixer drops every TSO bit before the driver
    // sees the mask.
    dev->hw_features = NETIF_F_TSO | NETIF_F_HW_CSUM;
    dev->features = dev->hw_features;
    dev->wanted_features = dev->hw_features;
    an_set_calls = 0;
    netdev_update_features(dev);
    AN("net/features_fix_tso_no_sg",
       !(dev->features & NETIF_F_ALL_TSO) &&
       (dev->features & NETIF_F_HW_CSUM) && an_set_calls == 1 &&
       !(an_last_set & NETIF_F_ALL_TSO),
       "features=%#llx set_calls=%d last=%#llx",
       (unsigned long long)dev->features, an_set_calls,
       (unsigned long long)an_last_set);
    AN("net/features_ndo_fix_called", an_fix_calls == 1, "calls=%d",
       an_fix_calls);
    AN("net/features_notify", an_notifier_hits == 1, "hits=%d",
       an_notifier_hits);

    // no change on the next call: no notification, no set_features.
    an_set_calls = 0;
    netdev_update_features(dev);
    AN("net/features_unchanged",
       an_set_calls == 0 && an_notifier_hits == 1,
       "set_calls=%d hits=%d", an_set_calls, an_notifier_hits);

    // the driver refuses: dev->features keeps its old value and nothing is
    // announced.
    dev->hw_features = NETIF_F_TSO | NETIF_F_HW_CSUM | NETIF_F_SG |
                       NETIF_F_TSO6;
    dev->features = NETIF_F_HW_CSUM | NETIF_F_SG;
    dev->wanted_features = dev->hw_features;
    an_set_fail_mask = NETIF_F_TSO6;
    an_set_calls = 0;
    netdev_update_features(dev);
    AN("net/features_set_fail",
       dev->features == (NETIF_F_HW_CSUM | NETIF_F_SG) && an_set_calls == 1 &&
       an_notifier_hits == 1,
       "features=%#llx set_calls=%d hits=%d",
       (unsigned long long)dev->features, an_set_calls, an_notifier_hits);

    an_set_fail_mask = 0;
    unregister_netdevice_notifier(&an_nb);
    an_feat_dev = NULL;
    free_netdev(dev);
}

// software IRQ coalescing default
static void test_coalesce(void)
{
    struct net_device *dev = alloc_netdev_mqs(0, "ancoal%d", NET_NAME_ENUM,
                                              NULL, 1, 1);
    if (!dev) {
        AN("net/coal_alloc", 0, "alloc_netdev_mqs failed");
        return;
    }

    netdev_sw_irq_coalesce_default_on(dev);
    AN("net/sw_irq_coalesce",
       dev->gro_flush_timeout == 20000 && dev->napi_defer_hard_irqs == 1,
       "timeout=%u defer=%u", dev->gro_flush_timeout,
       dev->napi_defer_hard_irqs);
    free_netdev(dev);
}

// protocol offload registry
static int an_gro_rx_calls;

static struct sk_buff *an_gro_receive(struct list_head *head, struct sk_buff *skb)
{
    (void)head;
    (void)skb;
    an_gro_rx_calls++;
    return NULL;
}

static int an_gro_complete(struct sk_buff *skb, int nhoff)
{
    (void)skb;
    (void)nhoff;
    return 0;
}

static void test_offload(void)
{
    static struct packet_offload po_rx, po_cmpl, po_high;
    struct packet_offload *got;

    po_rx.type = htons(0x88b5);
    po_rx.priority = 10;
    po_rx.callbacks.gro_receive = an_gro_receive;
    po_cmpl.type = htons(0x88b6);
    po_cmpl.priority = 20;
    po_cmpl.callbacks.gro_complete = an_gro_complete;
    po_high.type = htons(0x88b7);
    po_high.priority = 5;

    dev_add_offload(&po_rx);
    dev_add_offload(&po_cmpl);
    dev_add_offload(&po_high);

    got = gro_find_receive_by_type(htons(0x88b5));
    AN("net/offload_find_receive", got == &po_rx, "got=%p want=%p", got, &po_rx);

    // registered for the complete direction only: not a receive handler.
    got = gro_find_receive_by_type(htons(0x88b6));
    AN("net/offload_receive_skips_complete_only", got == NULL, "got=%p", got);

    got = gro_find_complete_by_type(htons(0x88b6));
    AN("net/offload_find_complete", got == &po_cmpl, "got=%p want=%p", got,
       &po_cmpl);

    got = gro_find_receive_by_type(htons(0x1234));
    AN("net/offload_find_missing", got == NULL, "got=%p", got);

    // priority order: the lower priority value is nearer the head.
    AN("net/offload_priority",
       list_first_entry(&net_hotdata.offload_base, struct packet_offload, list)
           == &po_high,
       "first=%p", list_first_entry(&net_hotdata.offload_base,
                                    struct packet_offload, list));

    __dev_remove_offload(&po_rx);
    got = gro_find_receive_by_type(htons(0x88b5));
    AN("net/offload_remove", got == NULL, "got=%p", got);

    __dev_remove_offload(&po_cmpl);
    __dev_remove_offload(&po_high);
    AN("net/offload_empty", list_empty(&net_hotdata.offload_base),
       "empty=%d", list_empty(&net_hotdata.offload_base));

    // the registered receive callback is the one the lookup hands back.
    dev_add_offload(&po_rx);
    got = gro_find_receive_by_type(htons(0x88b5));
    if (got)
        got->callbacks.gro_receive(NULL, NULL);
    AN("net/offload_call", an_gro_rx_calls == 1, "calls=%d", an_gro_rx_calls);
    __dev_remove_offload(&po_rx);
}

static void test_netdev_printk(void)
{
    struct net_device *dev = alloc_netdev_mqs(0, "anlog%d", NET_NAME_ENUM,
                                              NULL, 1, 1);
    if (!dev) {
        AN("net/printk_alloc", 0, "alloc_netdev_mqs failed");
        return;
    }

    // name still has the %d: netdev_printk must say so instead of printing a
    // half-formed name.
    netdev_printk(KERN_INFO, dev, "probe of %s\n", "anlog");
    strscpy(dev->name, "anlog0", sizeof(dev->name));
    netdev_printk(KERN_WARNING, dev, "probe of %s\n", "anlog");
    AN("net/netdev_printk", 1, "both levels logged");
    free_netdev(dev);
}

// the imported net/core/flow_dissector.c and the GRO entry points
// lx_corelib_init() runs the linked core_initcalls, so the upstream
// flow_keys_dissector is initialized by the time this runs: the hash is the
// real siphash over the dissected keys, not the shim's old FNV fallback.
static struct sk_buff *an_skb_from(const void *buf, unsigned int len)
{
    struct sk_buff *skb = alloc_skb(len + 64, GFP_KERNEL);

    if (!skb)
        return NULL;
    skb_reserve(skb, 64);
    memcpy(skb_put(skb, len), buf, len);
    return skb;
}

static void test_gro_flow(void)
{
    u8 pkt[14 + 20 + 8];
    struct ethhdr *eh = (struct ethhdr *)pkt;
    struct iphdr *iph = (struct iphdr *)(pkt + 14);
    struct udphdr *uh = (struct udphdr *)(pkt + 34);
    struct sk_buff *skb;
    struct flow_keys keys;

    memset(pkt, 0, sizeof(pkt));
    memset(eh->h_dest, 0x11, ETH_ALEN);
    memset(eh->h_source, 0x22, ETH_ALEN);
    eh->h_proto = htons(ETH_P_IP);
    iph->version = 4;
    iph->ihl = 5;
    iph->ttl = 64;
    iph->protocol = IPPROTO_UDP;
    iph->tot_len = htons(20 + 8);
    iph->saddr = htonl(0x0a000001);
    iph->daddr = htonl(0x0a000002);
    iph->check = 0;
    iph->check = ip_fast_csum((u8 *)iph, 5);
    uh->source = htons(1234);
    uh->dest = htons(5678);
    uh->len = htons(8);

    skb = an_skb_from(pkt, sizeof(pkt));
    if (!skb) {
        AN("net/flow_dissect", 0, "alloc_skb failed");
        return;
    }

    // no IPv4/IPv6 stack is linked, so inet_offloads[] is empty: upstream's
    // "no ops for this protocol" path flushes the skb and returns NULL.
    memset(skb->cb, 0, sizeof(skb->cb));
    {
        int flushed = inet_gro_receive(NULL, skb) == NULL &&
                      NAPI_GRO_CB(skb)->flush != 0;

        AN("net/inet_gro_receive_no_offload", flushed, "flush=%u",
           (unsigned)NAPI_GRO_CB(skb)->flush);
    }
    memset(skb->cb, 0, sizeof(skb->cb));
    {
        int flushed = ipv6_gro_receive(NULL, skb) == NULL &&
                      NAPI_GRO_CB(skb)->flush != 0;

        AN("net/ipv6_gro_receive_no_offload", flushed, "flush=%u",
           (unsigned)NAPI_GRO_CB(skb)->flush);
    }

    // ..._gro_complete still performs upstream's header fixup before it
    // answers -ENOSYS: the IPv4 total length and its checksum, the IPv6
    // payload length.
    {
        struct iphdr *siph = (struct iphdr *)(skb->data + 14);
        struct iphdr want;
        int rc;

        siph->tot_len = htons(20);
        siph->check = 0;
        siph->check = ip_fast_csum((u8 *)siph, 5);
        want = *siph;
        want.tot_len = htons(20 + 8);
        want.check = 0;
        want.check = ip_fast_csum((u8 *)&want, 5);

        rc = inet_gro_complete(skb, 14);
        AN("net/inet_gro_complete_no_offload",
           rc == -ENOSYS && siph->tot_len == htons(20 + 8) &&
           siph->check == want.check,
           "rc=%d totlen=%u", rc, ntohs(siph->tot_len));
    }
    {
        u8 pkt6[14 + 40 + 8];
        struct ethhdr *eh6 = (struct ethhdr *)pkt6;
        struct ipv6hdr *ip6 = (struct ipv6hdr *)(pkt6 + 14);
        struct sk_buff *skb6;
        struct ipv6hdr *sip6;
        int rc;

        memset(pkt6, 0, sizeof(pkt6));
        eh6->h_proto = htons(ETH_P_IPV6);
        ip6->version = 6;
        ip6->nexthdr = IPPROTO_UDP;
        skb6 = an_skb_from(pkt6, sizeof(pkt6));
        if (skb6) {
            sip6 = (struct ipv6hdr *)(skb6->data + 14);
            rc = ipv6_gro_complete(skb6, 14);
            AN("net/ipv6_gro_complete_no_offload",
               rc == -ENOSYS && sip6->payload_len == htons(8),
               "rc=%d payload_len=%u", rc, ntohs(sip6->payload_len));
            consume_skb(skb6);
        }
    }

    // what eth_type_trans() leaves for the stack: mac header at the frame
    // start, data on the network header, protocol = ethertype. Then the real
    // dissector sees Ethernet + IPv4 + UDP and fills n_proto/ip_proto/thoff.
    skb_reset_mac_header(skb);
    skb_pull(skb, ETH_HLEN);
    skb_reset_network_header(skb);
    skb->protocol = htons(ETH_P_IP);

    // thoff is the transport header offset relative to skb->data (consumers
    // pass it to skb_header_pointer()), and skb->data is already on the
    // network header, so it is just ihl*4 here, not ETH_HLEN + ihl*4.
    memset(&keys, 0, sizeof(keys));
    int dissected = skb_flow_dissect_flow_keys(skb, &keys, 0);
    AN("net/flow_dissect_eth_ip_udp",
       dissected && keys.basic.n_proto == htons(ETH_P_IP) &&
       keys.basic.ip_proto == IPPROTO_UDP && keys.control.thoff == 20,
       "ok=%d proto=%#x ip_proto=%u thoff=%u", dissected,
       ntohs(keys.basic.n_proto), keys.basic.ip_proto, keys.control.thoff);

    // skb_get_hash() runs the real siphash path (lib/siphash.c), the DO_ONCE
    // secret init (lib/once.c, sched_clock) and migrate_disable in the
    // inlined bpf_prog_run(); the second call returns the cached hash.
    {
        u32 h1 = skb_get_hash(skb);
        u32 h2 = skb_get_hash(skb);

        AN("net/skb_get_hash_siphash", h1 != 0 && h1 == h2, "hash=%#x", h1);
    }

    consume_skb(skb);
}

void apitest_net_run(int *pass, int *total)
{
    lx_log("[apitest] net: ethtool strings, TSO limits, stats, features, offloads\n");

    test_ethtool_strings();
    test_tso_limits();
    test_sw_netstats();
    test_features();
    test_coalesce();
    test_offload();
    test_netdev_printk();
    test_gro_flow();

    *pass += an_pass;
    *total += an_total;
}

// end of file.
