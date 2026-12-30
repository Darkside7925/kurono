// lx_gro: the IPv4/IPv6 GRO entry points net/ethernet/eth.c names.
//
// eth_gro_receive()/eth_gro_complete() reference them through
// INDIRECT_CALL_INET, so every family that links net/ethernet/eth.c needs
// these four definitions even though the container's napi_gro_receive()
// delivers each skb as GRO_NORMAL and never merges (lx_net.c). The IPv4 and
// IPv6 stacks are not linked, so there is no inet_offloads[]/inet6_offloads[]
// table and no protocol offload can ever be registered: what follows is
// upstream's own "no ops for this protocol" answer, which is the only one
// reachable here.
//
//   receive: net/ipv4/af_inet.c and net/ipv6/ip6_offload.c flush the skb and
//            return NULL when the table has no entry (the goto out before the
//            per-protocol parse).
//   complete: inet_gro_complete() still fixes the IP total length and its
//            checksum before it returns -ENOSYS; ipv6_gro_complete() sets the
//            payload length and returns -ENOSYS. The IPv6 hop-by-hop jumbo
//            path is omitted: it needs ipv6_exthdrs_len() from the unlinked
//            IPv6 stack, and a >64K GRO frame cannot exist here anyway.
//

#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <net/checksum.h>
#include <net/gro.h>
#include <net/inet_common.h>

struct sk_buff *inet_gro_receive(struct list_head *head, struct sk_buff *skb)
{
    (void)head;
    skb_gro_flush_final(skb, NULL, 1);
    return NULL;
}

int inet_gro_complete(struct sk_buff *skb, int nhoff)
{
    struct iphdr *iph = (struct iphdr *)(skb->data + nhoff);
    __be16 totlen = iph->tot_len;

    if (skb->encapsulation) {
        skb_set_inner_protocol(skb, cpu_to_be16(ETH_P_IP));
        skb_set_inner_network_header(skb, nhoff);
    }

    iph_set_totlen(iph, skb->len - nhoff);
    csum_replace2(&iph->check, totlen, iph->tot_len);

    return -ENOSYS;
}

struct sk_buff *ipv6_gro_receive(struct list_head *head, struct sk_buff *skb)
{
    (void)head;
    skb_gro_flush_final(skb, NULL, 1);
    return NULL;
}

int ipv6_gro_complete(struct sk_buff *skb, int nhoff)
{
    struct ipv6hdr *iph;

    if (skb->encapsulation) {
        skb_set_inner_protocol(skb, cpu_to_be16(ETH_P_IPV6));
        skb_set_inner_network_header(skb, nhoff);
    }

    iph = (struct ipv6hdr *)(skb->data + nhoff);
    iph->payload_len = htons(skb->len - nhoff - sizeof(*iph));

    return -ENOSYS;
}

// end of file.
