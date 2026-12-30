// lx_emul: the bottom layer under the imported net/core/skbuff.c, gso.c,
// tso.c and hotdata.c.
//
// Only the pieces the container's datapath can actually reach are real:
// page fragments live in lx_dma.c (the page arena), and the protocol/offload
// helpers below are the small out-of-line parts of net/core/dev.c that the
// skb core calls. Everything that belongs to a socket, user copy, dst/xfrm or
// netfilter path is unreachable here (the container hands frames to the
// kernel broker, it never owns a socket), so those are either real no-ops or
// left to gen_stubs.sh, which aborts loudly if one is ever called.
//
//

#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/gfp.h>
#include <linux/capability.h>
#include <linux/user_namespace.h>
#include <linux/sched/user.h>
#include <linux/pipe_fs_i.h>
#include <linux/if_vlan.h>
#include <linux/etherdevice.h>
#include <net/sock.h>

#include "lx_kshim.h"

// net/core/sock.c defaults: timestamps are allowed.
#ifndef KLD_REAL_SOCK
int sysctl_tstamp_allow_data __read_mostly = 1;
#endif

// net/core/sock.c: the static key that gates "socks in memalloc" accounting.
// there is no memcg/memalloc tracking in the container.
#ifndef KLD_REAL_SOCK
DEFINE_STATIC_KEY_FALSE(memalloc_socks_key);
#endif

// fs/pipe.c: a pipe buffer whose pages must not be stolen. splice() is not a
// container path; the release hook is a no-op, not a dangling pointer.
struct user_namespace init_user_ns;

static void lx_nosteal_release(struct pipe_inode_info *pipe,
                               struct pipe_buffer *buf)
{
    (void)pipe; (void)buf;
}

const struct pipe_buf_operations nosteal_pipe_buf_ops = {
    .release = lx_nosteal_release,
};

// net/core/dev.c helpers the skb core needs
// copied semantics (GPL-2.0) from net/core/dev.c: handle ETH_P_TEB and then
// unwrap the vlan stack.
__be16 skb_network_protocol(struct sk_buff *skb, int *depth)
{
    __be16 type = skb->protocol;

    if (type == htons(ETH_P_TEB)) {
        struct ethhdr *eth;

        if (unlikely(!pskb_may_pull(skb, sizeof(struct ethhdr))))
            return 0;

        eth = (struct ethhdr *)skb->data;
        type = eth->h_proto;
    }

    return vlan_get_protocol_and_depth(skb, type, depth);
}

// a driver that reports a bad offload is a bug in the driver; upstream dumps
// the skb and warns. The container has no console dump, so log once and let
// the frame continue (the kernel broker's stack drops it if it is unusable).
//
void skb_warn_bad_offload(const struct sk_buff *skb)
{
    static int warned;
    if (warned++)
        return;
    lx_log("[lx_net] skb_warn_bad_offload: "); 
    if (skb->dev)
        lx_log(netdev_name(skb->dev));
    lx_log("\n");
}

// hardware checksum failure: upstream logs the skb and the stack. Once is
// enough to see it in a boot log; the frame is already in the ring.
void netdev_rx_csum_fault(struct net_device *dev, struct sk_buff *skb)
{
    static int warned;
    (void)skb;
    if (warned++)
        return;
    lx_log("[lx_net] hw csum failure on ");
    if (dev)
        lx_log(netdev_name(dev));
    lx_log("\n");
}

// credentials
// The container is the privileged host of its device (it holds the broker
// grant); there is no user namespace or cred structure in this process. A
// driver's capable() gate therefore passes.
bool capable(int cap)
{
    (void)cap;
    return true;
}

bool file_ns_capable(const struct file *file, struct user_namespace *ns, int cap)
{
    (void)file; (void)ns; (void)cap;
    return true;
}

void free_uid(struct user_struct *up)
{
    (void)up;
}

bool gfp_pfmemalloc_allowed(gfp_t gfp_mask)
{
    (void)gfp_mask;
    return false;
}

// skbuff.c takes the addresses of these socket destructors, so they must be real functions.
// the socket stack never runs here. skb_release_data still frees the head, not socket accounting.
#ifndef KLD_REAL_SOCK
void sock_wfree(struct sk_buff *skb)   { (void)skb; }
void __sock_wfree(struct sk_buff *skb) { (void)skb; }
void sock_efree(struct sk_buff *skb)   { (void)skb; }
#endif
void sock_edemux(struct sk_buff *skb)  { (void)skb; }
void tcp_wfree(struct sk_buff *skb)    { (void)skb; }

// end of file.
