// apitest_link: what ended a network link for good, one case each. runs on a linux host:
//   kld-apitest.elf link            all cases, each in a fresh process (tests/regress_link.sh)
//   kld-apitest.elf link NAME       one case; exit 0 = right
// a case that hangs or crashes is a failure too, so the script gives each one 20 s.

#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/rtnetlink.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/pci.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <net/genetlink.h>
#include "../wifi/wpa_psk.h"
#include "../wifi/wpa_psk_crypto.h"

#include "kimpl/lx_kshim.h"

static int say(const char *name, int ok, const char *what)
{
    lx_log("[link] "); lx_log(name); lx_log(ok ? ": PASS " : ": FAIL "); lx_log(what); lx_log("\n");
    return ok ? 0 : 1;
}

static int wait_flag(volatile int *f, int ms)
{
    for (int i = 0; i < ms && !*f; i++) lx_os_sleep_ns(1000000);
    return *f;
}

// 1. a driver closes its interface with the rtnl lock held, as cfg80211 does for the kill
// switch and after a failed firmware restart
static netdev_tx_t nx_xmit(struct sk_buff *s, struct net_device *d) { (void)d; consume_skb(s); return NETDEV_TX_OK; }
static int nx_open(struct net_device *d) { netif_start_queue(d); return 0; }
static int nx_stops;
static int nx_stop(struct net_device *d) { (void)d; nx_stops++; return 0; }
static int nx_timeouts;
static void nx_timeout(struct net_device *d, unsigned int q) { (void)q; nx_timeouts++; netif_wake_queue(d); }
static const struct net_device_ops nx_ops = { .ndo_open = nx_open, .ndo_stop = nx_stop, .ndo_start_xmit = nx_xmit, .ndo_tx_timeout = nx_timeout };

static struct net_device *nx_dev(void)
{
    struct net_device *d = alloc_etherdev(0);
    d->netdev_ops = &nx_ops;
    strscpy(d->name, "link0", sizeof(d->name));
    register_netdev(d);
    lx_net_open_name("link0");
    return d;
}

static volatile int close_done;
static int close_thread(void *arg)
{
    rtnl_lock();
    dev_close(arg);
    rtnl_unlock();
    close_done = 1;
    return 0;
}

static int case_close(void)
{
    struct net_device *d = nx_dev();
    lx_task_spawn("closer", close_thread, d);
    int ok = wait_flag(&close_done, 3000);
    return say("close_under_rtnl", ok && nx_stops == 1 && !(d->flags & IFF_UP), ok ? "the interface went down" : "dev_close waits for the lock its caller holds");
}

static volatile int unreg_done;
static int unreg_thread(void *arg)
{
    rtnl_lock();
    unregister_netdevice_queue(arg, NULL);
    rtnl_unlock();
    unreg_done = 1;
    return 0;
}

static int case_unregister(void)
{
    lx_task_spawn("unreg", unreg_thread, nx_dev());
    int ok = wait_flag(&unreg_done, 3000);
    return say("unregister_under_rtnl", ok, ok ? "done" : "waits for the lock its caller holds");
}

// 2. the width argument of %.*s and %*ph (mt7921 and mt7925 firmware log lines)
static int case_star(void)
{
    char text[] = "firmware says hello and more";
    u8 raw[4] = { 1, 2, 0xab, 0xff };
    pr_info("[star] <%.*s> <%*d> <%*ph> <%s>\n", 13, text, 5, 42, 4, raw, "end");
    return say("printk_star", 1, "the line above must read <firmware says> <42> <01 02 ab ff> <end>");
}

// 3. post_doit after a pre_doit that failed
static int g_pre, g_do, g_post;
static int gx_pre(const struct genl_split_ops *o, struct sk_buff *s, struct genl_info *i) { (void)o; (void)s; (void)i; g_pre++; return -ENETDOWN; }
static void gx_post(const struct genl_split_ops *o, struct sk_buff *s, struct genl_info *i) { (void)o; (void)s; (void)i; g_post++; }
static int gx_do(struct sk_buff *s, struct genl_info *i) { (void)s; (void)i; g_do++; return 0; }
static const struct genl_ops gx_ops[] = { { .cmd = 1, .doit = gx_do } };
static struct genl_family gx_fam = { .name = "linktest", .version = 1, .maxattr = 0, .module = NULL, .pre_doit = gx_pre, .post_doit = gx_post, .ops = gx_ops, .n_ops = 1 };

static int case_genl(void)
{
    genl_register_family(&gx_fam);
    struct sk_buff *s = alloc_skb(256, GFP_KERNEL);
    struct nlmsghdr *h = nlmsg_put(s, 1, 1, 0, GENL_HDRLEN, NLM_F_REQUEST);
    struct genlmsghdr *g = nlmsg_data(h);
    g->cmd = 1; g->version = 1; g->reserved = 0;
    nlmsg_end(s, h);
    int rc = lx_genl_doit("linktest", s);
    return say("genl_post_after_failed_pre", rc == -ENETDOWN && g_pre == 1 && !g_do && !g_post, g_post ? "post_doit ran and drops references a second time" : "post_doit left out");
}

// 4. disable in the handler, enable at the end of the poll, edges at any moment: none may
// stay unserved (ath11k and ath12k work this way)
static volatile unsigned int ix_raised, ix_seen;
static volatile int ix_poll, ix_stop;
static unsigned int ix_irq;
static irqreturn_t ix_handler(int irq, void *arg)
{
    (void)arg;
    disable_irq_nosync((unsigned)irq);
    __atomic_store_n(&ix_poll, 1, __ATOMIC_RELEASE);
    return IRQ_HANDLED;
}
static int ix_poller(void *arg)
{
    (void)arg;
    while (!ix_stop)
        if (__atomic_exchange_n(&ix_poll, 0, __ATOMIC_ACQ_REL)) {
            ix_seen = __atomic_load_n(&ix_raised, __ATOMIC_ACQUIRE);
            enable_irq(ix_irq);
        }
    return 0;
}

static int case_irq(void)
{
    if (lx_irq_alloc_soft(&ix_irq) || request_irq(ix_irq, ix_handler, 0, "link", &ix_irq))
        return say("irq_enable_race", 0, "no irq");
    lx_task_spawn("poller", ix_poller, NULL);
    unsigned long lost = 0, n = 0;
    unsigned long long end = lx_uptime_ns() + 8000000000ull;
    while (lx_uptime_ns() < end) {
        n++;
        __atomic_fetch_add(&ix_raised, 1, __ATOMIC_ACQ_REL);
        lx_irq_raise_soft(ix_irq);
        for (volatile unsigned k = 0; k < (n * 7) % 400; k++) ;
        __atomic_fetch_add(&ix_raised, 1, __ATOMIC_ACQ_REL);
        lx_irq_raise_soft(ix_irq);
        unsigned long long t = lx_uptime_ns();
        while (ix_seen != ix_raised && lx_uptime_ns() - t < 100000000ull) ;
        if (ix_seen != ix_raised) lost++;
    }
    ix_stop = 1;
    char b[96];
    snprintf(b, sizeof(b), "%lu of %lu pairs left an interrupt unserved", lost, n);
    return say("irq_enable_race", !lost, b);
}

// 5. stopping a parked thread (mt76 parks its worker, then stops it)
static int park_fn(void *arg)
{
    (void)arg;
    while (!kthread_should_stop()) {
        if (kthread_should_park()) kthread_parkme();
        lx_os_sleep_ns(1000000);
    }
    return 7;
}
static volatile int park_done;
static int park_stop(void *arg) { park_done = kthread_stop(arg) == 7 ? 1 : 2; return 0; }
static int case_park(void)
{
    struct task_struct *t = kthread_run(park_fn, NULL, "parker");
    lx_os_sleep_ns(20000000);
    kthread_park(t);
    lx_task_spawn("stopper", park_stop, t);
    int ok = wait_flag(&park_done, 3000);
    return say("stop_parked_thread", ok == 1, ok ? "ended" : "kthread_stop never returns");
}

// 6. a card that stopped its queue and never wakes it: linux calls ndo_tx_timeout after
// watchdog_timeo, 5 s when the driver sets none
int lx_net_watchdog_start(struct net_device *dev) __attribute__((weak));
static int case_watchdog(void)
{
    struct net_device *d = nx_dev();
    netif_carrier_on(d);
    d->watchdog_timeo = 2 * HZ;
    if (lx_net_watchdog_start) lx_net_watchdog_start(d);
    lx_os_sleep_ns(1500000000ull);
    int early = nx_timeouts;
    netif_stop_queue(d);
    txq_trans_cond_update(netdev_get_tx_queue(d, 0));
    lx_os_sleep_ns(5000000000ull);
    int one = nx_timeouts;
    int awake = !netif_queue_stopped(d);
    netif_tx_disable(d); netif_carrier_off(d);      // no link: that is no hang
    lx_os_sleep_ns(4000000000ull);
    char b[96];
    snprintf(b, sizeof(b), "calls: running %d, stopped %d, without a link %d", early, one, nx_timeouts - one);
    return say("tx_watchdog", !early && one == 1 && awake && nx_timeouts == one, b);
}

// 7. the heartbeat must not go on when the driver waits for a lock for ever
int lx_driver_stuck(unsigned long long now_ns, const char **why) __attribute__((weak));
static int hold_rtnl(void *arg) { (void)arg; rtnl_lock(); for (;;) lx_os_sleep_ns(1000000000ull); return 0; }
static int case_stuck(void)
{
    const char *why = "";
    int before = lx_driver_stuck ? lx_driver_stuck(lx_uptime_ns(), &why) : 0;
    lx_task_spawn("holder", hold_rtnl, NULL);
    lx_os_sleep_ns(50000000);
    int soon = lx_driver_stuck ? lx_driver_stuck(lx_uptime_ns() + 20000000000ull, &why) : 0;
    int late = lx_driver_stuck ? lx_driver_stuck(lx_uptime_ns() + 200000000000ull, &why) : 0;
    return say("heartbeat_sees_a_stuck_driver", !before && !soon && late, late ? why : "a driver that hangs looks healthy");
}

// 8. the router repeats message 1 because our answer took long, then takes the first
// answer: message 3 is made with the key of that one
static u8 sent[4][512]; static int sent_len[4], nsent;
static int wx_tx(void *p, const u8 *f, unsigned int n) { (void)p; if (nsent < 4) { memcpy(sent[nsent], f, n); sent_len[nsent] = (int)n; } nsent++; return 0; }
static int wx_keys;
static int wx_key(void *p, enum wpa_psk_key_type t, unsigned int i, const u8 *k, unsigned int kl, const u8 *r, unsigned int rl, u8 x) { (void)p; (void)t; (void)i; (void)k; (void)kl; (void)r; (void)rl; (void)x; wx_keys++; return 0; }
static int wx_status = -1;
static void wx_done(void *p, enum wpa_psk_status s) { (void)p; wx_status = s; }
static const u8 wx_rsn[22] = { 0x30, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0 };

static int wx_frame(u8 *o, u16 ki, u8 replay, const u8 *nonce, const u8 *kd, int kdl)
{
    memset(o, 0, 99 + (size_t)kdl);
    o[0] = 2; o[1] = 3; o[2] = (u8)((95 + kdl) >> 8); o[3] = (u8)(95 + kdl); o[4] = 2;
    o[5] = (u8)(ki >> 8); o[6] = (u8)ki; o[16] = replay;
    if (nonce) memcpy(o + 17, nonce, 32);
    o[97] = (u8)(kdl >> 8); o[98] = (u8)kdl;
    if (kdl) memcpy(o + 99, kd, (size_t)kdl);
    return 99 + kdl;
}

static int case_repeat(int answer)
{
    static struct wpa_psk_ctx ctx;
    u8 me[6] = { 2, 0, 0, 0, 0, 1 }, ap[6] = { 2, 0, 0, 0, 0, 2 }, an[32], pmk[32], ptk[48], f[512];
    struct wpa_psk_ops ops = { wx_tx, wx_key, wx_done, NULL };
    struct wpa_psk_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ssid = (const u8 *)"net"; cfg.ssid_len = 3; cfg.passphrase = "secretpass"; cfg.passphrase_len = 10;
    memcpy(cfg.own_mac, me, 6); memcpy(cfg.bssid, ap, 6);
    cfg.rsn_ie = wx_rsn; cfg.rsn_ie_len = sizeof(wx_rsn);
    if (wpa_psk_init(&ctx, &cfg, &ops)) return say("repeated_message_1", 0, "init");
    wpa_crypto_pbkdf2_sha1((const u8 *)"secretpass", 10, (const u8 *)"net", 3, 4096, pmk, 32);
    wpa_crypto_random_bytes(an, 32);
    nsent = 0;
    for (int i = 1; i <= 2; i++) {
        int n = wx_frame(f, 0x008a, (u8)i, an, NULL, 0);
        wpa_psk_rx_eapol(&ctx, f, (unsigned)n);
    }
    // the router's key from the first answer, or from the second
    wpa_psk_derive_ptk(pmk, ap, me, an, sent[answer] + 17, 2, ptk);
    u8 kd[48], wr[64], mic[16];
    memcpy(kd, wx_rsn, 22);
    kd[22] = 0xdd; kd[23] = 22; kd[24] = 0; kd[25] = 0x0f; kd[26] = 0xac; kd[27] = 1; kd[28] = 1; kd[29] = 0;
    for (int i = 0; i < 16; i++) kd[30 + i] = (u8)i;
    kd[46] = 0xdd; kd[47] = 0;
    wpa_crypto_aes_wrap(ptk + 16, kd, 48, wr);
    int n = wx_frame(f, 0x13ca, 3, an, wr, 56);
    wpa_psk_calc_mic(ptk, f, (unsigned)n, 2, mic);
    memcpy(f + 81, mic, 16);
    int rc = wpa_psk_rx_eapol(&ctx, f, (unsigned)n);
    char b[80];
    snprintf(b, sizeof(b), "router took answer %d: message 3 rc=%d keys=%d", answer + 1, rc, wx_keys);
    return say("repeated_message_1", rc == 0 && wx_status == WPA_PSK_STATUS_OK && wx_keys == 2, b);
}

// 9. a driver that takes every kind of interrupt gets msi before the legacy line, whose
// number on a pc of today is often 0 (mt7921, mt7925, rtw89, r8169)
extern unsigned int lx_msi_asked;
static int case_msi(void)
{
    struct pci_dev *d = kzalloc(sizeof(*d), GFP_KERNEL);
    d->msi_cap = 0x50;
    d->irq = 10;
    int n = pci_alloc_irq_vectors(d, 1, 1, PCI_IRQ_ALL_TYPES);
    char b[80];
    snprintf(b, sizeof(b), "msi asked for %u times, then rc=%d irq=%d", lx_msi_asked, n, d->irq);
    return say("msi_before_the_line", lx_msi_asked == 1 && n == 1, b);
}

int kld_link_case(const char *name)
{
    if (!strcmp(name, "msi")) return case_msi();
    if (!strcmp(name, "close")) return case_close();
    if (!strcmp(name, "unregister")) return case_unregister();
    if (!strcmp(name, "star")) return case_star();
    if (!strcmp(name, "genl")) return case_genl();
    if (!strcmp(name, "irq")) return case_irq();
    if (!strcmp(name, "park")) return case_park();
    if (!strcmp(name, "watchdog")) return case_watchdog();
    if (!strcmp(name, "stuck")) return case_stuck();
    if (!strcmp(name, "repeat1")) return case_repeat(0);
    if (!strcmp(name, "repeat2")) return case_repeat(1);
    return say(name, 0, "no such case");
}

// end of file.
