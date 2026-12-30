// wifi_ctl: an in-container nl80211 scan driver. This is a shim-side control thread, not a ring-3
// tool. It builds nl80211 messages and submits them to the in-container genl dispatcher. T1 gets the
// wiphy and interface, T2 opens wlan0 through mac80211, T3 triggers a wildcard scan, T4 dumps the BSS
// list, and T5 scans again, closes wlan0 and exits.

#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/if.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <net/netlink.h>
#include <net/genetlink.h>
#include <net/cfg80211.h>
#include <net/mac80211.h>
#include "../wifi/wpa_psk.h"

// the driver asked mac80211 for a hardware restart: count it, the service
// thread tells the kernel, which then watches that traffic returns.
struct ieee80211_hw;
extern void __real_ieee80211_restart_hw(struct ieee80211_hw *hw);
static volatile unsigned int g_hw_restarts;
void __wrap_ieee80211_restart_hw(struct ieee80211_hw *hw)
{
    g_hw_restarts++;
    __real_ieee80211_restart_hw(hw);
}

// lx_net.c, hwsim test only: drop every frame the radio receives.
extern int lx_net_test_blackhole;
static int g_test_stuck_hard;

struct ieee80211_sta;
extern int __real_ieee80211_start_tx_ba_session(struct ieee80211_sta *sta,
                                                u16 tid, u16 timeout);
volatile unsigned long g_tx_ba_sessions;
struct ieee80211_vif;
extern void __real_ieee80211_stop_rx_ba_session(struct ieee80211_vif *vif,
                                                 u16 ba_rx_bitmap, const u8 *addr);
volatile unsigned long g_rx_ba_stops;
void __wrap_ieee80211_stop_rx_ba_session(struct ieee80211_vif *vif,
                                         u16 ba_rx_bitmap, const u8 *addr)
{
    g_rx_ba_stops++;
    __real_ieee80211_stop_rx_ba_session(vif, ba_rx_bitmap, addr);
}
int __wrap_ieee80211_start_tx_ba_session(struct ieee80211_sta *sta,
                                         u16 tid, u16 timeout)
{
    g_tx_ba_sessions++;
    return __real_ieee80211_start_tx_ba_session(sta, tid, timeout);
}

#include "kimpl/lx_kshim.h"

void lx_dma_report(int all);   // lx_dma.c

static int g_seq;
static int g_wiphy = -1, g_ifindex = -1, g_iftype = -1;
static u8 g_mac[6];
static char g_ifname[IFNAMSIZ];
static char g_wiphy_name[32];
static volatile int g_scan_event, g_scan_aborted;
static int g_bss_count, g_band24, g_band5, g_band6;
static int g_sig_bad, g_freq_bad;
static struct wiphy *g_wiphy_ptr;
static char g_reg_alpha2[4];
static int g_reg_wiphy_attr;
static int g_connect_mode, g_soak_mode, g_reconnect_mode;
static char g_target_ssid[33];
static int g_target_ssid_len;
static u8 g_target_bssid[6];
static int g_unjoinable;           // aps with the right name whose security we cannot do
static u8 g_bad_bssid[4][6];
static unsigned long long g_bad_at[4];
static void wl_note_bad(void)
{
    static int at;
    memcpy(g_bad_bssid[at], g_target_bssid, 6);
    g_bad_at[at] = lx_uptime_ns();
    at = (at + 1) % 4;
}
static int g_target_freq, g_target_signal, g_target_score = -10000;
static int g_force_2g;
static u8 g_target_rsn[257];
static int g_target_rsn_len;
static char g_psk[129];
static int g_psk_len;
extern volatile unsigned long long lx_service_alive_ns;   // for the heartbeat, lx_sync.c
static void wl_alive(void) { if (lx_service_alive_ns) lx_service_alive_ns = lx_uptime_ns(); }
static struct wpa_psk_ctx g_wpa;
static int g_assoc_event, g_assoc_status, g_disconnect_event;
static int g_assoc_timed_out;            // the router did not answer at all, comes as status 1
static int g_drop_reason, g_drop_by_ap;   // why the last link ended (802.11 reason, 0 = none)
static int g_wpa_done, g_wpa_status;
static int g_pairwise_installed, g_group_idx = -1;
static int g_connect_portid = 0x1000;
// key frames wait here, the receive thread writes and the service reads.
// a frame that comes while the last one is worked on stays separate.
#define WL_EAPOL_Q 4
static struct { u8 b[1024]; int len; } g_eapol_q[WL_EAPOL_Q];
static unsigned int g_eapol_w, g_eapol_r;
static bool wl_eapol_next(u8 *out, int *len);
static u32 g_chosen_akm;
static int g_timeout_hint;

static struct sk_buff *wl_req_open(int cmd, int ifindex, int wiphy, bool dump)
{
    struct sk_buff *s = alloc_skb(2048, GFP_KERNEL);
    if (!s)
        return NULL;
    struct nlmsghdr *nlh = nlmsg_put(s, 0x1000, ++g_seq, 0, GENL_HDRLEN,
                                     NLM_F_REQUEST | (dump ? NLM_F_DUMP : 0));
    if (!nlh) { kfree_skb(s); return NULL; }
    struct genlmsghdr *gh = nlmsg_data(nlh);
    gh->cmd = (u8)cmd;
    gh->version = 0;
    gh->reserved = 0;
    if (ifindex >= 0)
        nla_put_u32(s, NL80211_ATTR_IFINDEX, (u32)ifindex);
    if (wiphy >= 0)
        nla_put_u32(s, NL80211_ATTR_WIPHY, (u32)wiphy);
    return s;
}

static void wl_req_close(struct sk_buff *s)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *)s->data;
    nlmsg_end(s, nlh);
}

static void wl_reply_cb(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    struct genlmsghdr *gh = nlmsg_data(nlh);
    (void)gh;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    while (nla_ok(a, len)) {
        switch (nla_type(a)) {
        case NL80211_ATTR_WIPHY: g_wiphy = (int)nla_get_u32(a); break;
        case NL80211_ATTR_IFINDEX: g_ifindex = (int)nla_get_u32(a); break;
        case NL80211_ATTR_IFTYPE: g_iftype = (int)nla_get_u32(a); break;
        case NL80211_ATTR_IFNAME:
            strscpy(g_ifname, (const char *)nla_data(a), sizeof(g_ifname));
            break;
        case NL80211_ATTR_MAC:
            if (nla_len(a) >= 6) memcpy(g_mac, nla_data(a), 6);
            break;
        case NL80211_ATTR_WIPHY_NAME:
            strscpy(g_wiphy_name, (const char *)nla_data(a), sizeof(g_wiphy_name));
            break;
        default: break;
        }
        a = nla_next(a, &len);
    }
}

static int wl_doit_cb(int cmd, int ifindex, int wiphy, lx_genl_msg_cb cb)
{
    struct sk_buff *s = wl_req_open(cmd, ifindex, wiphy, false);
    if (!s)
        return -ENOMEM;
    wl_req_close(s);
    lx_genl_set_reply_cb(cb);
    int rc = lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    return rc;
}

static int wl_doit(int cmd, int ifindex, int wiphy)
{
    return wl_doit_cb(cmd, ifindex, wiphy, wl_reply_cb);
}

static void wl_reg_reply(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    while (nla_ok(a, len)) {
        if (nla_type(a) == NL80211_ATTR_REG_ALPHA2)
            strscpy(g_reg_alpha2, (const char *)nla_data(a), sizeof(g_reg_alpha2));
        else if (nla_type(a) == NL80211_ATTR_WIPHY)
            g_reg_wiphy_attr = 1;
        a = nla_next(a, &len);
    }
}

static void wl_print_dbm(int dbm)
{
    if (dbm < 0)
        lx_log("-");
    lx_log_u((unsigned long)(dbm < 0 ? -dbm : dbm));
    lx_log("dBm");
}

static void wl_print_mac(const u8 *m)
{
    static const char h[] = "0123456789abcdef";
    char b[18];
    for (int i = 0; i < 6; i++) {
        b[i * 3] = h[m[i] >> 4];
        b[i * 3 + 1] = h[m[i] & 15];
        b[i * 3 + 2] = (i == 5) ? 0 : ':';
    }
    lx_log(b);
}

static void wl_scan_event(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    struct genlmsghdr *gh = nlmsg_data(nlh);
    if (gh->cmd == NL80211_CMD_NEW_SCAN_RESULTS)
        g_scan_event = 1;
    else if (gh->cmd == NL80211_CMD_SCAN_ABORTED)
        g_scan_aborted = 1;
}

static int g_scan_passive;
static int g_scan_freq;            // only this channel, 0 = all of them

static int wl_trigger_scan(void)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_TRIGGER_SCAN, g_ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    // g_scan_passive (the hwsim service test only): no probe request, listen
    // for beacons. hwsim's active dwell is 30 ms, and the simulated AP's probe
    // response is software mac80211 work in this container that can miss it on
    // an idle host; a passive dwell (120 ms) always hears a 102 ms beacon. a
    // real card scans actively as before.
    struct nlattr *ssids = g_scan_passive ? NULL : nla_nest_start(s, NL80211_ATTR_SCAN_SSIDS);
    if (ssids) {
        nla_put(s, 0, 0, NULL);          // wildcard
        nla_nest_end(s, ssids);
    }
    if (g_scan_freq) {
        struct nlattr *fr = nla_nest_start(s, NL80211_ATTR_SCAN_FREQUENCIES);
        if (fr) {
            nla_put_u32(s, 0, (u32)g_scan_freq);
            nla_nest_end(s, fr);
        }
    }
    wl_req_close(s);
    g_scan_event = g_scan_aborted = 0;
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

static void wl_print_ssid(const u8 *ies, int len)
{
    while (len >= 2) {
        int id = ies[0], l = ies[1];
        if (l + 2 > len)
            break;
        if (id == 0) {
            int any = 0;
            for (int i = 0; i < l; i++)
                if (ies[2 + i]) any = 1;
            if (!l || !any) {
                lx_log("<hidden>");
            } else {
                char b[33];
                int n = l > 32 ? 32 : l;
                for (int i = 0; i < n; i++) {
                    u8 c = ies[2 + i];
                    b[i] = (c >= 32 && c < 127) ? (char)c : '?';
                }
                b[n] = 0;
                lx_log(b);
            }
            return;
        }
        ies += l + 2;
        len -= l + 2;
    }
    lx_log("<hidden>");
}

static const u8 *wl_ie_find(const u8 *ies, int len, u8 id, int *out_len)
{
    while (ies && len >= 2) {
        int l = ies[1];
        if (l + 2 > len)
            break;
        if (ies[0] == id) {
            if (out_len)
                *out_len = l + 2;
            return ies;
        }
        ies += l + 2;
        len -= l + 2;
    }
    return NULL;
}

// the service's view of the last scan: one entry per bss, in the shape the
// kernel's picker reads from /run/kld/wifi_scan (net/wifi_store.cpp has the
// contract). filled by wl_bss_cb while g_svc_collect is set.
#define WL_SEEN_MAX 128   /* 27 bss around in one room, 48 was under three times that */
struct wl_seen {
    char ssid[33];
    int  dbm;
    int  sec;       // 0 open, 1 wep, 2 wpa, 3 wpa2, 4 wpa3 (the picker's WiFiSecurity)
    int  chan;
    u8   bssid[6];
};
static struct wl_seen g_seen[WL_SEEN_MAX];
static int g_seen_n;
static int g_svc_collect;

static int wl_freq_to_chan(int f)
{
    if (f == 2484) return 14;
    if (f >= 2412 && f <= 2472) return (f - 2407) / 5;
    if (f >= 5955 && f <= 7115) return (f - 5950) / 5;    // 6 GHz
    if (f >= 4910 && f <= 5895) return (f - 5000) / 5;
    return 0;
}

// the security word for one bss: an RSN element whose AKMs are SAE only (no
// PSK/802.1X AKM beside it) is wpa3, any other RSN element wpa2, the vendor WPA
// element (00:50:f2 type 1) wpa, the privacy capability bit alone wep, else
// open.
static int wl_bss_security(const u8 *ies, int ie_len, u16 capab)
{
    int rlen = 0;
    const u8 *rsn = ies ? wl_ie_find(ies, ie_len, 0x30, &rlen) : NULL;
    if (rsn && rlen >= 2 + 8) {
        const u8 *p = rsn + 2;
        int len = rlen - 2, off = 6;
        int pc = (off + 2 <= len) ? (p[off] | (p[off + 1] << 8)) : 0;
        off += 2 + 4 * pc;
        int sae = 0, other = 0;
        if (off + 2 <= len) {
            int ac = p[off] | (p[off + 1] << 8);
            off += 2;
            for (int i = 0; i < ac && off + 4 <= len; i++, off += 4) {
                if (p[off] == 0x00 && p[off + 1] == 0x0f && p[off + 2] == 0xac &&
                    (p[off + 3] == 8 || p[off + 3] == 24))
                    sae = 1;
                else
                    other = 1;
            }
        }
        return (sae && !other) ? 4 : 3;
    }
    const u8 *e = ies;
    int left = ie_len;
    while (e && left >= 2 && e[1] + 2 <= left) {
        if (e[0] == 0xdd && e[1] >= 4 && e[2] == 0x00 && e[3] == 0x50 &&
            e[4] == 0xf2 && e[5] == 1)
            return 2;
        left -= e[1] + 2;
        e += e[1] + 2;
    }
    return (capab & 0x0010) ? 1 : 0;
}

// what a network we do not join offers, once for each of its access points in a try: the
// numbers are the rsn suite types (2 tkip, 4 ccmp, 8 gcmp; keys 1 802.1x, 2 psk, 8 sae).
static void wl_say_refused(const u8 *rsn, int rlen, int freq, u16 capab)
{
    lx_log("[kld-wifi] cannot join: freq="); lx_log_u((unsigned long)freq);
    if (!rsn || rlen < 10) {
        lx_log(capab & 0x10 ? " no wpa2 in it, wpa1 or wep only\n" : " an open one of that name\n");
        return;
    }
    const u8 *p = rsn + 2;
    int len = rlen - 2, off = 6;
    lx_log(" group="); lx_log_u(p[5]);
    for (int k = 0; k < 2; k++) {
        lx_log(k ? " key=" : " cipher=");
        int n = off + 2 <= len ? (p[off] | (p[off + 1] << 8)) : 0;
        off += 2;
        for (int i = 0; i < n && off + 4 <= len; i++, off += 4) {
            if (i) lx_log(",");
            lx_log_u(p[off + 3]);
        }
    }
    lx_log("\n");
}

static void wl_seen_add(const u8 *bssid, int freq, int sig, const u8 *ies,
                        int ie_len, u16 capab)
{
    if (g_seen_n >= WL_SEEN_MAX) {
        static int said;
        if (!said++) lx_log("[full] wifi scan results, limit 128\n");
        return;
    }
    if (!ies)
        return;
    int slen = 0;
    const u8 *ssid = wl_ie_find(ies, ie_len, 0, &slen);
    int n = slen >= 2 ? slen - 2 : 0;
    if (n > 32) n = 32;
    int any = 0;
    for (int i = 0; i < n; i++) if (ssid[2 + i]) any = 1;
    if (!n || !any)
        return;                  // hidden: the picker lists named networks only
    struct wl_seen *w = &g_seen[g_seen_n++];
    for (int i = 0; i < n; i++) {
        u8 c = ssid[2 + i];
        // the file is tab/newline separated; a control byte in a name
        // cannot be written as is.
        w->ssid[i] = (c < 32 || c == 127) ? '?' : (char)c;
    }
    w->ssid[n] = 0;
    w->dbm = sig;
    w->sec = wl_bss_security(ies, ie_len, capab);
    w->chan = wl_freq_to_chan(freq);
    memcpy(w->bssid, bssid, 6);
}

static void wl_bss_cb(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    const u8 *bssid = NULL;
    const u8 *ies = NULL;
    int ie_len = 0, freq = 0, sig = 0, raw_sig = 0;
    u32 seen_ago = 0;
    u16 capab = 0;
    while (nla_ok(a, len)) {
        if (nla_type(a) == NL80211_ATTR_BSS) {
            int blen = nla_len(a);
            struct nlattr *b = (struct nlattr *)nla_data(a);
            while (nla_ok(b, blen)) {
                switch (nla_type(b)) {
                case NL80211_BSS_BSSID: bssid = nla_data(b); break;
                case NL80211_BSS_FREQUENCY: freq = (int)nla_get_u32(b); break;
                case NL80211_BSS_SEEN_MS_AGO: seen_ago = nla_get_u32(b); break;
                case NL80211_BSS_SIGNAL_MBM:
                    raw_sig = nla_get_s32(b);
                    sig = raw_sig / 100;
                    break;
                case NL80211_BSS_INFORMATION_ELEMENTS:
                    ies = nla_data(b);
                    ie_len = nla_len(b);
                    break;
                case NL80211_BSS_CAPABILITY:
                    capab = nla_get_u16(b);
                    break;
                default: break;
                }
                b = nla_next(b, &blen);
            }
        }
        a = nla_next(a, &len);
    }
    if (bssid) {
        if (g_svc_collect)
            wl_seen_add(bssid, freq, sig, ies, ie_len, capab);
        if (g_connect_mode && ies) {
            int slen = 0, rlen = 0;
            const u8 *ssid = wl_ie_find(ies, ie_len, 0, &slen);
            const u8 *rsn = wl_ie_find(ies, ie_len, 0x30, &rlen);
            int alen = slen >= 2 ? slen - 2 : 0;
            int pref = 0;
            if (!g_force_2g && freq >= 4900 && freq < 5925 && sig >= -65)
                pref = 1000;       // 5 GHz, above the -65 dBm rule
            else if (!g_force_2g && freq >= 5925 && freq <= 7125 && sig >= -65)
                pref = 1100;       // 6 GHz, same rule
            int score = sig + pref;
            const bool mine = ssid && alen == g_target_ssid_len &&
                              memcmp(ssid + 2, g_target_ssid, (size_t)alen) == 0;
            // only one we can join: 6 ghz takes wpa3 alone, and our wpa2 was then sent there and
            // shown as a wrong password while 5 ghz with the same name would have taken it. an
            // open one with the name of a network that has a password is not that network.
            const bool can = rsn ? g_psk_len > 0 && wpa_psk_can_join(rsn, (unsigned int)rlen)
                                 : g_psk_len == 0 && !(capab & 0x10);
            if (mine && !can) {
                g_unjoinable++;
                wl_say_refused(rsn, rlen, freq, capab);
            }
            // one that failed us within the last minute comes after its neighbours
            for (int i = 0; i < 4; i++)
                if (g_bad_at[i] && !memcmp(g_bad_bssid[i], bssid, 6) && lx_uptime_ns() - g_bad_at[i] < 60000000000ull)
                    score -= 2000;
            // remembered from before this scan: the router may have moved to another channel
            if (seen_ago > 12000)
                score -= 1500;
            if (mine && can && score > g_target_score) {
                memcpy(g_target_bssid, bssid, 6);
                g_target_freq = freq;
                g_target_signal = sig;
                g_target_score = score;
                g_target_rsn_len = rlen;
                if (rsn && rlen <= (int)sizeof(g_target_rsn))
                    memcpy(g_target_rsn, rsn, (size_t)rlen);
            }
        }
        g_bss_count++;
        if (freq >= 2400 && freq < 2500) g_band24++;
        else if (freq >= 4900 && freq < 5925) g_band5++;
        else if (freq >= 5925 && freq <= 7125) g_band6++;
        if (raw_sig < -10000 || raw_sig > -1000) {
            g_sig_bad++;
            lx_log("[kld-wifi] bad signal raw=");
            lx_log_hex((unsigned long)(u32)raw_sig);
            lx_log("\n");
        }
        if (!g_wiphy_ptr ||
            !ieee80211_get_channel_khz(g_wiphy_ptr, MHZ_TO_KHZ(freq))) {
            g_freq_bad++;
            lx_log("[kld-wifi] bad freq=");
            lx_log_u((unsigned long)freq);
            lx_log("\n");
        }
        // the service scans every 30 s while the picker is open: its bss lines
        // (every neighbour's name) stay out of the log, the summary line
        // stays.
        if (g_svc_collect)
            return;
        lx_log("[kld-wifi] bss ");
        wl_print_mac(bssid);
        lx_log(" freq="); lx_log_u((unsigned long)freq);
        lx_log("MHz signal=");
        wl_print_dbm(sig);
        lx_log(" ssid=");
        if (ies)
            wl_print_ssid(ies, ie_len);
        else
            lx_log("<hidden>");
        lx_log("\n");
    }
}

// hwsim test: the router's 6 ghz twin with the same name, strong, and wpa3 only as the rules
// of that band ask
static int g_test_six;
static void wl_test_six(void)
{
    static const u8 mac[6] = { 0x02, 0, 0, 0, 0, 0x66 };
    u8 ie[80];
    int n = 0, l = g_target_ssid_len;
    struct ieee80211_channel *ch = ieee80211_get_channel(g_wiphy_ptr, 5975);
    if (!ch || (ch->flags & IEEE80211_CHAN_DISABLED)) ch = ieee80211_get_channel(g_wiphy_ptr, 5180);   // no 6 ghz without a country
    if (!ch || !l) return;
    ie[n++] = 0; ie[n++] = (u8)l;
    memcpy(ie + n, g_target_ssid, (size_t)l); n += l;
    static const u8 rsn[] = { 0x30, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 8, 0xc0, 0 };
    memcpy(ie + n, rsn, sizeof(rsn)); n += (int)sizeof(rsn);
    struct cfg80211_bss *b = cfg80211_inform_bss(g_wiphy_ptr, ch, CFG80211_BSS_FTYPE_BEACON, mac, 0, 0x11, 100, ie, (size_t)n, -3000, GFP_KERNEL);
    if (b) cfg80211_put_bss(g_wiphy_ptr, b);
}

static int wl_dump_scan(void)
{
    if (g_test_six && g_connect_mode) wl_test_six();

    g_bss_count = g_band24 = g_band5 = g_band6 = 0;
    g_sig_bad = g_freq_bad = 0;
    struct sk_buff *s = wl_req_open(NL80211_CMD_GET_SCAN, g_ifindex, -1, true);
    if (!s)
        return -ENOMEM;
    wl_req_close(s);
    int rc = lx_genl_dump("nl80211", s, wl_bss_cb);
    kfree_skb(s);
    lx_log("[kld-wifi] scan: ");
    lx_log_u((unsigned long)g_bss_count);
    lx_log(" bss (2.4=");
    lx_log_u((unsigned long)g_band24);
    lx_log(" 5=");
    lx_log_u((unsigned long)g_band5);
    lx_log(" 6=");
    lx_log_u((unsigned long)g_band6);
    lx_log(")\n");
    if (g_sig_bad || g_freq_bad) {
        lx_log("[kld-wifi] FAIL invalid bss signal/freq\n");
        return -ERANGE;
    }
    return rc;
}

static void wl_svc_rekey(void);
static bool wl_wait_scan(int seconds)
{
    for (int i = 0; i < seconds * 10; i++) {
        if (g_scan_event || g_scan_aborted)
            return true;
        wl_svc_rekey();          // a router does not wait 20 s for the answer
        wl_alive();
        lx_os_sleep_ns(100000000);
    }
    return false;
}

static void wl_wipe(void *p, unsigned long n)
{
    volatile u8 *b = (volatile u8 *)p;
    while (n--)
        *b++ = 0;
}

static bool wl_read_wifi_conf(void)
{
    u8 buf[512];
    long n = lx_os_read_file("/run/kld/wifi.conf", buf, sizeof(buf) - 1);
    if (n <= 0) {
        lx_log("[kld-wifi] wifi.conf missing\n");
        return false;
    }
    buf[n] = 0;
    int ok_ssid = 0, ok_psk = 0;
    char *p = (char *)buf;
    while (*p) {
        char *line = p;
        char *e = p;
        while (*e && *e != '\n') e++;
        char save = *e;
        *e = 0;
        int l = (int)strlen(line);
        if (l && line[l - 1] == '\r') line[--l] = 0;
        if (!strncmp(line, "SSID=", 5)) {
            int l2 = l - 5;
            if (l2 > 32) l2 = 32;
            memcpy(g_target_ssid, line + 5, (size_t)l2);
            g_target_ssid[l2] = 0;
            g_target_ssid_len = l2;
            ok_ssid = l2 > 0;
        } else if (!strncmp(line, "PSK=", 4)) {
            int l2 = l - 4;
            if (l2 > 128) l2 = 128;
            memcpy(g_psk, line + 4, (size_t)l2);
            g_psk[l2] = 0;
            g_psk_len = l2;
            ok_psk = l2 >= 8;
        }
        *e = save;
        p = *e ? e + 1 : e;
    }
    wl_wipe(buf, sizeof(buf));
    if (!ok_ssid || !ok_psk) {
        lx_log("[kld-wifi] wifi.conf invalid\n");
        wpa_psk_deinit(&g_wpa); // no-op on a zeroed ctx
        wl_wipe(g_psk, sizeof(g_psk));
        return false;
    }
    return true;
}

static void wl_print_security(void)
{
    if (g_target_rsn_len < 22) {
        lx_log("[kld-wifi] security: no RSN element\n");
        return;
    }
    const u8 *p = g_target_rsn + 2;
    int len = g_target_rsn_len - 2;
    if (len < 8)
        return;
    u32 group = (u32)p[2] << 24 | (u32)p[3] << 16 | (u32)p[4] << 8 | p[5];
    int pc = p[6] | (p[7] << 8);
    int off = 8;
    lx_log("[kld-wifi] security: RSN group=");
    lx_log_hex(group);
    lx_log(" pairwise=");
    for (int i = 0; i < pc && off + 4 <= len; i++, off += 4) {
        u32 c = (u32)p[off] << 24 | (u32)p[off+1] << 16 | (u32)p[off+2] << 8 | p[off+3];
        lx_log_hex(c);
        lx_log(",");
    }
    if (off + 2 <= len) {
        int ac = p[off] | (p[off+1] << 8);
        off += 2;
        lx_log(" akm=");
        for (int i = 0; i < ac && off + 4 <= len; i++, off += 4) {
            u32 a = (u32)p[off] << 24 | (u32)p[off+1] << 16 | (u32)p[off+2] << 8 | p[off+3];
            lx_log_hex(a);
            lx_log(",");
        }
    }
    u16 caps = 0;
    if (off + 2 <= len)
        caps = (u16)(p[off] | (p[off+1] << 8));
    lx_log(" caps=");
    lx_log_hex(caps);
    lx_log(" mfpc=");
    lx_log_u((caps & 0x0080) ? 1 : 0);
    lx_log(" mfpr=");
    lx_log_u((caps & 0x0040) ? 1 : 0);
    lx_log("\n");
}

static void wl_mlme_event(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    struct genlmsghdr *gh = nlmsg_data(nlh);
    if (gh->cmd == NL80211_CMD_CONNECT) {
        int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
        struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
        while (nla_ok(a, len)) {
            if (nla_type(a) == NL80211_ATTR_STATUS_CODE)
                g_assoc_status = (int)nla_get_u16(a);
            if (nla_type(a) == NL80211_ATTR_TIMED_OUT)
                g_assoc_timed_out = 1;
            if (nla_type(a) == NL80211_ATTR_MAC && nla_len(a) >= 6)
                memcpy(g_target_bssid, nla_data(a), 6);
            a = nla_next(a, &len);
        }
        g_assoc_event = 1;
    } else if (gh->cmd == NL80211_CMD_DISCONNECT) {
        int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
        struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
        g_drop_reason = g_drop_by_ap = 0;
        while (nla_ok(a, len)) {
            if (nla_type(a) == NL80211_ATTR_REASON_CODE)
                g_drop_reason = (int)nla_get_u16(a);
            if (nla_type(a) == NL80211_ATTR_DISCONNECTED_BY_AP)
                g_drop_by_ap = 1;
            a = nla_next(a, &len);
        }
        g_disconnect_event = 1;
    }
}

static void wl_control_port_event(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    struct genlmsghdr *gh = nlmsg_data(nlh);
    if (gh->cmd != NL80211_CMD_CONTROL_PORT_FRAME)
        return;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    while (nla_ok(a, len)) {
        if (nla_type(a) == NL80211_ATTR_FRAME) {
            int l = nla_len(a);
            unsigned int w = g_eapol_w;
            if (w - __atomic_load_n(&g_eapol_r, __ATOMIC_ACQUIRE) >= WL_EAPOL_Q ||
                l > (int)sizeof(g_eapol_q[0].b))
                break;           // full: the router repeats it
            memcpy(g_eapol_q[w % WL_EAPOL_Q].b, nla_data(a), (size_t)l);
            g_eapol_q[w % WL_EAPOL_Q].len = l;
            __atomic_store_n(&g_eapol_w, w + 1, __ATOMIC_RELEASE);
            break;
        }
        a = nla_next(a, &len);
    }
}

static bool wl_eapol_next(u8 *out, int *len)
{
    unsigned int r = g_eapol_r;
    if (__atomic_load_n(&g_eapol_w, __ATOMIC_ACQUIRE) == r)
        return false;
    *len = g_eapol_q[r % WL_EAPOL_Q].len;
    memcpy(out, g_eapol_q[r % WL_EAPOL_Q].b, (size_t)*len);
    memset(g_eapol_q[r % WL_EAPOL_Q].b, 0, sizeof(g_eapol_q[0].b));
    __atomic_store_n(&g_eapol_r, r + 1, __ATOMIC_RELEASE);
    return true;
}

static void wl_eapol_drop(void)
{
    u8 f[1024];
    int n;
    while (wl_eapol_next(f, &n)) ;
}

static int wl_tx_eapol(void *priv, const u8 *frame, unsigned int len)
{
    (void)priv;
    struct sk_buff *s = wl_req_open(NL80211_CMD_CONTROL_PORT_FRAME, g_ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put(s, NL80211_ATTR_FRAME, (int)len, frame);
    nla_put_u16(s, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, 0x888e);
    nla_put(s, NL80211_ATTR_MAC, 6, g_target_bssid);
    if (!g_pairwise_installed)
        nla_put_flag(s, NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT);
    wl_req_close(s);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

static int wl_set_key(void *priv, enum wpa_psk_key_type type,
                      unsigned int key_idx, const u8 *key, unsigned int key_len,
                      const u8 *rsc, unsigned int rsc_len, u8 tx)
{
    (void)priv; (void)tx;
    struct sk_buff *s = wl_req_open(NL80211_CMD_NEW_KEY, g_ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    u32 cipher = 0x000fac04;   // WLAN_CIPHER_SUITE_CCMP
    u32 ktype = type == WPA_PSK_KEY_PAIRWISE ? 1 : 0;
    if (type == WPA_PSK_KEY_IGTK)
        cipher = 0x000fac06;   // AES-CMAC for the IGTK
    if (type == WPA_PSK_KEY_GROUP && g_wpa.group_tkip)
        cipher = 0x000fac02;   // TKIP, a router in mixed mode
    nla_put(s, NL80211_ATTR_KEY_DATA, (int)key_len, key);
    nla_put_u32(s, NL80211_ATTR_KEY_CIPHER, cipher);
    nla_put_u8(s, NL80211_ATTR_KEY_IDX, (u8)key_idx);
    nla_put_u32(s, NL80211_ATTR_KEY_TYPE, ktype);
    // an address belongs to the pairwise key only. with a group key it means a key per station
    // (ibss), which intel's driver allows and mediatek's does not: every join ended in
    // "key install error" there.
#ifndef GROUP_KEY_WITH_MAC
    if (type == WPA_PSK_KEY_PAIRWISE)
#endif
        nla_put(s, NL80211_ATTR_MAC, 6, g_target_bssid);
    if (rsc && rsc_len)
        nla_put(s, NL80211_ATTR_KEY_SEQ, (int)rsc_len, rsc);
    if (type == WPA_PSK_KEY_GROUP)
        nla_put_flag(s, NL80211_ATTR_KEY_DEFAULT);
    wl_req_close(s);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    if (rc) {
        lx_log(type == WPA_PSK_KEY_PAIRWISE ? "[kld-wifi] pairwise key refused rc=" :
               type == WPA_PSK_KEY_GROUP ? "[kld-wifi] group key refused rc=" : "[kld-wifi] igtk refused rc=");
        lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
        lx_log("\n");
        return rc;
    }
    if (type == WPA_PSK_KEY_PAIRWISE) {
        struct nl80211_sta_flag_update flags;
        memset(&flags, 0, sizeof(flags));
        flags.mask = 1u << NL80211_STA_FLAG_AUTHORIZED;
        flags.set = 1u << NL80211_STA_FLAG_AUTHORIZED;
        s = wl_req_open(NL80211_CMD_SET_STATION, g_ifindex, -1, false);
        if (!s)
            return -ENOMEM;
        nla_put(s, NL80211_ATTR_MAC, 6, g_target_bssid);
        nla_put(s, NL80211_ATTR_STA_FLAGS2, (int)sizeof(flags), &flags);
        wl_req_close(s);
        rc = lx_genl_doit("nl80211", s);
        kfree_skb(s);
        if (rc)
            return rc;
        g_pairwise_installed = 1;
    } else if (type == WPA_PSK_KEY_GROUP) {
        g_group_idx = (int)key_idx;
    }
    return 0;
}

static void wl_wpa_done(void *priv, enum wpa_psk_status status)
{
    (void)priv;
    g_wpa_done = 1;
    g_wpa_status = status;
}

static void wl_print_rate(const char *tag, struct nlattr *n)
{
    int len = nla_len(n);
    struct nlattr *a = (struct nlattr *)nla_data(n);
    unsigned int raw = 0, mcs = 0, nss = 0;
    const char *bw = "20", *gi = "long", *mode = "legacy";
    while (nla_ok(a, len)) {
        switch (nla_type(a)) {
        case NL80211_RATE_INFO_BITRATE: raw = nla_get_u16(a); break;
        case NL80211_RATE_INFO_BITRATE32: raw = nla_get_u32(a); break;
        case NL80211_RATE_INFO_MCS: mcs = nla_get_u8(a); break;
        case NL80211_RATE_INFO_VHT_MCS: mcs = nla_get_u8(a); mode = "VHT"; break;
        case NL80211_RATE_INFO_VHT_NSS: nss = nla_get_u8(a); break;
        case NL80211_RATE_INFO_HE_MCS: mcs = nla_get_u8(a); mode = "HE"; break;
        case NL80211_RATE_INFO_HE_NSS: nss = nla_get_u8(a); break;
        case NL80211_RATE_INFO_EHT_MCS: mcs = nla_get_u8(a); mode = "EHT"; break;
        case NL80211_RATE_INFO_EHT_NSS: nss = nla_get_u8(a); break;
        case NL80211_RATE_INFO_40_MHZ_WIDTH: bw = "40"; break;
        case NL80211_RATE_INFO_80_MHZ_WIDTH: bw = "80"; break;
        case NL80211_RATE_INFO_80P80_MHZ_WIDTH: bw = "80+80"; break;
        case NL80211_RATE_INFO_160_MHZ_WIDTH: bw = "160"; break;
        case NL80211_RATE_INFO_320_MHZ_WIDTH: bw = "320"; break;
        case NL80211_RATE_INFO_SHORT_GI: gi = "short"; break;
        case NL80211_RATE_INFO_HE_GI: gi = "HE"; break;
        case NL80211_RATE_INFO_EHT_GI: gi = "EHT"; break;
        default: break;
        }
        a = nla_next(a, &len);
    }
    lx_log(tag); lx_log("=");
    lx_log_u(raw / 10); lx_log("."); lx_log_u(raw % 10);
    lx_log("Mbps/"); lx_log(mode);
    lx_log(" mcs="); lx_log_u(mcs);
    lx_log(" nss="); lx_log_u(nss);
    lx_log(" bw="); lx_log(bw);
    lx_log(" gi="); lx_log(gi);
}

static void wl_sta_reply(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    struct nlattr *sinfo = NULL;
    while (nla_ok(a, len)) {
        if (nla_type(a) == NL80211_ATTR_STA_INFO)
            sinfo = a;
        a = nla_next(a, &len);
    }
    if (!sinfo) {
        lx_log("[kld-wifi] link: no station info\n");
        return;
    }
    int slen = nla_len(sinfo);
    struct nlattr *b = (struct nlattr *)nla_data(sinfo);
    lx_log("[kld-wifi] link: ");
    while (nla_ok(b, slen)) {
        switch (nla_type(b)) {
        case NL80211_STA_INFO_SIGNAL:
            lx_log("signal="); wl_print_dbm((s8)nla_get_u8(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_SIGNAL_AVG:
            lx_log("signal_avg="); wl_print_dbm((s8)nla_get_u8(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_TX_BITRATE:
            wl_print_rate("tx", b); lx_log(" ");
            break;
        case NL80211_STA_INFO_RX_BITRATE:
            wl_print_rate("rx", b); lx_log(" ");
            break;
        case NL80211_STA_INFO_TX_PACKETS:
            lx_log("tx_packets="); lx_log_u(nla_get_u32(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_TX_RETRIES:
            lx_log("tx_retries="); lx_log_u(nla_get_u32(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_TX_FAILED:
            lx_log("tx_failed="); lx_log_u(nla_get_u32(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_RX_PACKETS:
            lx_log("rx_packets="); lx_log_u(nla_get_u32(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_RX_DROP_MISC:
            lx_log("rx_dropped="); lx_log_u(nla_get_u32(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_BEACON_LOSS:
            lx_log("beacon_loss="); lx_log_u(nla_get_u32(b)); lx_log(" ");
            break;
        case NL80211_STA_INFO_CONNECTED_TIME:
            lx_log("connected_s="); lx_log_u(nla_get_u32(b)); lx_log(" ");
            break;
        default: break;
        }
        b = nla_next(b, &slen);
    }
    lx_log("\n");
}

static void wl_get_station(void)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_GET_STATION, g_ifindex, -1, false);
    if (!s)
        return;
    nla_put(s, NL80211_ATTR_MAC, 6, g_target_bssid);
    wl_req_close(s);
    lx_genl_set_reply_cb(wl_sta_reply);
    int rc = lx_genl_doit("nl80211", s);
    if (rc) {
        lx_log("[kld-wifi] link: GET_STATION rc=");
        lx_log_u((unsigned long)(-rc));
        lx_log("\n");
    }
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    lx_log("[kld-wifi] agg: tx_ba_sessions=");
    lx_log_u(g_tx_ba_sessions);
    lx_log(" rx_ba_stops=");
    lx_log_u(g_rx_ba_stops);
    lx_log(" amsdu=not-exposed\n");
}

static void wl_disable_ps(void)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_SET_POWER_SAVE, g_ifindex, -1, false);
    if (!s)
        return;
    nla_put_u32(s, NL80211_ATTR_PS_STATE, NL80211_PS_DISABLED);
    wl_req_close(s);
    lx_genl_set_reply_cb(wl_reply_cb);
    int rc = lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    lx_log("[kld-wifi] power save: ");
    lx_log(rc ? "set failed" : "off");
    lx_log("\n");
}

static int wl_connect_flow(bool final_session)
{
    if (!wl_read_wifi_conf())
        return 1;

    g_target_ssid[g_target_ssid_len] = 0;
    lx_log("[kld-wifi] connect target: ");
    lx_log(g_target_ssid);
    lx_log("\n");

    /* one scan; the target BSS is chosen by SSID + strongest signal */
    lx_genl_listen("nl80211", "scan", wl_scan_event);
    g_scan_event = g_scan_aborted = 0;
    g_assoc_event = g_disconnect_event = 0;
    g_assoc_status = 0;
    g_wpa_done = 0;
    g_wpa_status = 0;
    g_pairwise_installed = 0;
    g_group_idx = -1;
    wl_eapol_drop();
    g_target_rsn_len = 0;
    g_target_signal = -1000;
    g_target_score = -10000;
    g_target_freq = 0;
    int rc = wl_trigger_scan();
    if (rc) {
        lx_log("[kld-wifi] scan trigger FAIL rc="); lx_log_u((unsigned long)(-rc)); lx_log("\n");
        wl_wipe(g_psk, sizeof(g_psk));
        return 1;
    }
    if (!wl_wait_scan(20)) {
        lx_log("[kld-wifi] scan timeout\n");
        wl_wipe(g_psk, sizeof(g_psk));
        return 1;
    }
    wl_dump_scan();
    if (g_target_signal == -1000 || g_target_ssid_len == 0) {
        lx_log("[kld-wifi] target SSID not found\n");
        wl_wipe(g_psk, sizeof(g_psk));
        return 1;
    }
    if (g_force_2g && g_target_freq >= 2400 && g_target_freq < 2500)
        lx_log("[kld-wifi] band rule: 2.4GHz diagnostic override\n");
    else if (g_target_freq >= 5925 && g_target_freq <= 7125 && g_target_signal >= -65)
        lx_log("[kld-wifi] band rule: 6GHz preferred (signal >= -65dBm)\n");
    else if (g_target_freq >= 4900 && g_target_freq < 5925 && g_target_signal >= -65)
        lx_log("[kld-wifi] band rule: 5GHz preferred (signal >= -65dBm)\n");
    else
        lx_log("[kld-wifi] band rule: 2.4GHz fallback (5/6GHz below -65dBm or absent)\n");
    lx_log("[kld-wifi] target bssid="); wl_print_mac(g_target_bssid);
    lx_log(" freq="); lx_log_u((unsigned long)g_target_freq);
    lx_log(" signal=");
    wl_print_dbm(g_target_signal);
    lx_log("\n");
    wl_print_security();

    if (g_target_rsn_len == 0) {
        lx_log("[kld-wifi] AP has no RSN element; open/WEP/WPA1 unsupported\n");
        wl_wipe(g_psk, sizeof(g_psk));
        return 1;
    }

    struct wpa_psk_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ssid = (const u8 *)g_target_ssid;
    cfg.ssid_len = (unsigned int)g_target_ssid_len;
    cfg.passphrase = g_psk;
    cfg.passphrase_len = (unsigned int)g_psk_len;
    memcpy(cfg.own_mac, g_mac, 6);
    memcpy(cfg.bssid, g_target_bssid, 6);
    cfg.rsn_ie = g_target_rsn;
    cfg.rsn_ie_len = (unsigned int)g_target_rsn_len;
    struct wpa_psk_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.tx_eapol = wl_tx_eapol;
    ops.set_key = wl_set_key;
    ops.done = wl_wpa_done;
    memset(&g_wpa, 0, sizeof(g_wpa));
    rc = wpa_psk_init(&g_wpa, &cfg, &ops);
    wl_wipe(g_psk, sizeof(g_psk));
    g_psk_len = 0;
    if (rc) {
        lx_log("[kld-wifi] AP security unsupported: ");
        lx_log(wpa_psk_status_name(rc == -EOPNOTSUPP ? WPA_PSK_STATUS_UNSUPPORTED_AP_SECURITY
                                                    : WPA_PSK_STATUS_KEY_ERROR));
        lx_log("\n");
        return 1;
    }
    g_chosen_akm = 0x000fac00u | g_wpa.assoc_ie[18];

    lx_genl_listen("nl80211", "mlme", wl_mlme_event);
    lx_genl_listen_portid((u32)g_connect_portid, wl_control_port_event);

    struct sk_buff *s = wl_req_open(NL80211_CMD_CONNECT, g_ifindex, -1, false);
    if (!s) { wpa_psk_deinit(&g_wpa); return 1; }
    nla_put(s, NL80211_ATTR_SSID, g_target_ssid_len, g_target_ssid);
    nla_put(s, NL80211_ATTR_MAC, 6, g_target_bssid);
    nla_put_u32(s, NL80211_ATTR_WIPHY_FREQ, (u32)g_target_freq);
    nla_put(s, NL80211_ATTR_IE, (int)g_wpa.assoc_ie_len, g_wpa.assoc_ie);
    nla_put_u32(s, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
    nla_put_flag(s, NL80211_ATTR_PRIVACY);
    nla_put_u32(s, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
    u32 ccmp = 0x000fac04;
    nla_put(s, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, 4, &ccmp);
    nla_put_u32(s, NL80211_ATTR_CIPHER_SUITE_GROUP, g_wpa.group_tkip ? 0x000fac02u : ccmp);
    nla_put(s, NL80211_ATTR_AKM_SUITES, 4, &g_chosen_akm);
    if (g_wpa.mfp_required)
        nla_put_u32(s, NL80211_ATTR_USE_MFP, NL80211_MFP_REQUIRED);
    nla_put_flag(s, NL80211_ATTR_CONTROL_PORT);
    nla_put_u16(s, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, 0x888e);
    nla_put_flag(s, NL80211_ATTR_CONTROL_PORT_OVER_NL80211);
    nla_put_flag(s, NL80211_ATTR_SOCKET_OWNER);
    wl_req_close(s);
    lx_genl_set_reply_cb(wl_reply_cb);
    rc = lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    if (rc) {
        lx_log("[kld-wifi] connect FAIL rc="); lx_log_u((unsigned long)(-rc)); lx_log("\n");
        wpa_psk_deinit(&g_wpa);
        return 1;
    }

    u64 t0 = lx_uptime_ns();
    while (!g_assoc_event && (lx_uptime_ns() - t0) < 10000000000ull)
        lx_os_sleep_ns(10000000ull);
    if (!g_assoc_event) {
        lx_log("[kld-wifi] association timeout\n");
        wpa_psk_deinit(&g_wpa);
        return 1;
    }
    if (g_assoc_status != 0) {
        lx_log("[kld-wifi] association FAIL status="); lx_log_u((unsigned long)g_assoc_status); lx_log("\n");
        wpa_psk_deinit(&g_wpa);
        return 1;
    }
    lx_log("[kld-wifi] associated: "); wl_print_mac(g_target_bssid);
    lx_log(" "); lx_log_u((unsigned long)g_target_freq); lx_log(" status=0\n");

    u64 w0 = lx_uptime_ns();
    u64 t2of4 = 0;
    while (!g_wpa_done) {
        static u8 kf[1024];
        int kn;
        if (wl_eapol_next(kf, &kn)) {
            wpa_psk_rx_eapol(&g_wpa, kf, (unsigned int)kn);
            wl_wipe(kf, sizeof(kf));
        }
        if (!t2of4 && wpa_psk_state(&g_wpa) == WPA_PSK_STATE_WAIT_3OF4)
            t2of4 = lx_uptime_ns();
        if (t2of4 && (lx_uptime_ns() - t2of4) > 5000000000ull) {
            int tr = wpa_psk_timeout(&g_wpa);
            if (tr == 0) {
                lx_log("[kld-wifi] wpa2: no 3/4 from the AP (wrong passphrase?)\n");
                g_timeout_hint = 1;
                wpa_psk_deinit(&g_wpa);
                lx_genl_notify_release((u32)g_connect_portid);
                lx_genl_clear_portid((u32)g_connect_portid);
                lx_net_close_name("wlan0");
                lx_log("[kld-wifi] wlan0 down\n");
                lx_log("[kld-wifi] disconnect done\n");
                lx_os_exit(0);
                return 0;
            }
            t2of4 = lx_uptime_ns();
        }
        if ((lx_uptime_ns() - w0) > 15000000000ull)
            break;
        lx_os_sleep_ns(10000000ull);
    }
    if (!g_wpa_done || g_wpa_status != WPA_PSK_STATUS_OK) {
        lx_log("[kld-wifi] wpa2: handshake failed status=");
        lx_log(wpa_psk_status_name((enum wpa_psk_status)g_wpa_status));
        lx_log("\n");
        wpa_psk_deinit(&g_wpa);
        lx_genl_notify_release((u32)g_connect_portid);
        lx_genl_clear_portid((u32)g_connect_portid);
        return 1;
    }
    lx_log("[kld-wifi] wpa2: 4-way handshake complete (pairwise + group idx ");
    lx_log_u((unsigned long)(g_group_idx >= 0 ? g_group_idx : 0));
    lx_log(" installed)\n");

    /* port authorized: attach wlan0 to the kernel bridge now, not earlier. */
    lx_net_bringup_all();
    lx_log("[kld-wifi] wlan0 attached to the kernel bridge\n");
    wl_get_station();

    /* keep the link up while the kernel DHCP client and the bench use it. */
    if (g_soak_mode) {
        for (int i = 0; i < 31; i++) {
            msleep(60000);
            lx_log("[kld-wifi] soak minute=");
            lx_log_u((unsigned long)(i + 1));
            lx_log("\n");
            wl_get_station();
        }
    } else {
        for (int i = 0; i < 180; i++)
            msleep(1000);
    }

    wl_get_station();

    struct sk_buff *d = wl_req_open(NL80211_CMD_DISCONNECT, g_ifindex, -1, false);
    if (d) {
        wl_req_close(d);
        lx_genl_doit("nl80211", d);
        kfree_skb(d);
    }
    u64 td = lx_uptime_ns();
    while (!g_disconnect_event && (lx_uptime_ns() - td) < 3000000000ull)
        lx_os_sleep_ns(10000000ull);
    lx_log("[kld-wifi] agg final: tx_ba_sessions=");
    lx_log_u(g_tx_ba_sessions);
    lx_log(" rx_ba_stops=");
    lx_log_u(g_rx_ba_stops);
    lx_log("\n");
    wpa_psk_deinit(&g_wpa);
    lx_genl_notify_release((u32)g_connect_portid);
    lx_genl_clear_portid((u32)g_connect_portid);
    if (final_session) {
        lx_net_close_name("wlan0");
        lx_log("[kld-wifi] wlan0 down\n");
        lx_log("[kld-wifi] disconnect done\n");
        lx_os_exit(0);
    }
    lx_log("[kld-wifi] first session disconnected\n");
    return 0;
}

static int wl_wifi_ctl(void *arg)
{
    (void)arg;
    /* wait for wlan0 to appear (the probe may still be finishing) */
    for (int i = 0; i < 1200; i++) {
        g_ifindex = lx_net_ifindex_name("wlan0");
        if (g_ifindex > 0)
            break;
        lx_os_sleep_ns(100000000);
    }
    if (g_ifindex <= 0) {
        lx_log("[kld-wifi] FAIL no wlan0\n");
        return 1;
    }

    g_wiphy = -1;
    int rc = wl_doit(NL80211_CMD_GET_INTERFACE, g_ifindex, -1);
    if (rc == 0) {
        lx_log("[kld-wifi] ifname=");
        lx_log(g_ifname[0] ? g_ifname : "?");
        lx_log(" ifindex="); lx_log_u((unsigned long)g_ifindex);
        lx_log(" iftype="); lx_log_u((unsigned long)g_iftype);
        lx_log(" mac="); wl_print_mac(g_mac);
        lx_log("\n");
        int wiphy = g_wiphy >= 0 ? g_wiphy : 0;
        rc = wl_doit(NL80211_CMD_GET_WIPHY, -1, wiphy);
        if (rc == 0) {
            lx_log("[kld-wifi] wiphy=");
            lx_log(g_wiphy_name[0] ? g_wiphy_name : "?");
            lx_log(" index="); lx_log_u((unsigned long)wiphy);
            lx_log("\n");
            struct net_device *d = __dev_get_by_index(&init_net, g_ifindex);
            struct wireless_dev *wd = d ? d->ieee80211_ptr : NULL;
            if (wd) {
                g_wiphy_ptr = wd->wiphy;
                const struct ieee80211_supported_band *b6 =
                    wd->wiphy->bands[NL80211_BAND_6GHZ];
                if (b6 && b6->n_channels) {
                    lx_log("[kld-wifi] 6ghz: ");
                    lx_log_u((unsigned long)b6->channels[0].center_freq);
                    lx_log("MHz flags=");
                    lx_log_hex((unsigned long)b6->channels[0].flags);
                    lx_log("\n");
                } else {
                    lx_log("[kld-wifi] 6ghz: none\n");
                }
            }
        }
    }
    if (rc != 0) {
        lx_log("[kld-wifi] FAIL nl80211 rc=");
        lx_log_u((unsigned long)(-rc));
        lx_log("\n");
        return 1;
    }
    lx_log("[kld-wifi] nl80211 ok\n");

    rc = lx_net_open_name("wlan0");
    if (rc != 0) {
        lx_log("[kld-wifi] wlan0 up FAIL rc=");
        lx_log_u((unsigned long)(-rc));
        lx_log("\n");
        return 1;
    }
    lx_log("[kld-wifi] wlan0 up\n");
    lx_log("[kld-wifi] irq_deliveries=");
    lx_log_u(lx_irq_total());
    lx_log("\n");

    if (g_connect_mode) {
        int sessions = g_reconnect_mode ? 2 : 1;
        for (int session = 0; session < sessions; session++) {
            int crc = wl_connect_flow(session == sessions - 1);
            if (crc)
                return crc;
            if (session + 1 < sessions) {
                lx_log("[kld-wifi] reconnect in 5s\n");
                msleep(5000);
            }
        }
        lx_os_exit(0);
    }

    lx_genl_listen("nl80211", "scan", wl_scan_event);

    for (int pass = 1; pass <= 2; pass++) {
        rc = wl_trigger_scan();
        if (rc != 0) {
            lx_log("[kld-wifi] scan trigger FAIL rc=");
            lx_log_u((unsigned long)(-rc));
            lx_log("\n");
            return 1;
        }
        lx_log("[kld-wifi] scan triggered\n");
        if (!wl_wait_scan(40)) {
            lx_log("[kld-wifi] scan timeout\n");
            return 1;
        }
        if (g_scan_aborted) {
            lx_log("[kld-wifi] scan aborted\n");
            return 1;
        }
        rc = wl_dump_scan();
        if (rc == -ERANGE)
            return 1;
        if (pass == 1) {
            memset(g_reg_alpha2, 0, sizeof(g_reg_alpha2));
            g_reg_wiphy_attr = 0;
            int rr = wl_doit_cb(NL80211_CMD_GET_REG, -1, g_wiphy, wl_reg_reply);
            lx_log("[kld-wifi] regdom: ");
            if (rr == 0 && g_reg_alpha2[0])
                lx_log(g_reg_alpha2);
            else
                lx_log("??");
            lx_log(" wiphy_regd=");
            lx_log_u((unsigned long)g_reg_wiphy_attr);
            lx_log("\n");
            msleep(4000);
            msleep(4000);
            msleep(2000);
        }
    }

    lx_log("[kld-wifi] max_yield_spin_us=");
    lx_log_u(lx_time_spin_max_ns() / 1000);
    lx_log("\n");
    lx_net_close_name("wlan0");
    lx_log("[kld-wifi] wlan0 down\n");
    lx_os_exit(0);
    return 0;
}

// service mode is the desktop's wi-fi, used on a kurono.kld=iwlwifi or
// kurono.kld=auto boot. the picker talks through four RAM-only files under /run/kld.
static char g_svc_ifname[IFNAMSIZ] = "wlan0";
static int  g_svc_bridge = 1;      // attach the vif to Kurono's eth0 once connected
static int  g_svc_bridged;
static int  g_svc_connected;
static int  g_svc_open;            // the current link is an open network
static int  g_svc_dbm;

// the router renews its keys (group key, mostly once an hour) with a message
// that must be answered. answering it takes the new group key; without it
// broadcasts (arp, dhcp) are lost and many routers send the client away.
static int g_test_deaf;           // hwsim test: do not answer.
static void wl_svc_rekey(void)
{
    static u8 f[1024];
    int n;
    if (!g_svc_connected || g_svc_open || g_test_deaf || !wl_eapol_next(f, &n))
        return;
    int rc = wpa_psk_rx_eapol(&g_wpa, f, (unsigned int)n);
    wl_wipe(f, sizeof(f));
    if (rc == -EALREADY)
        return;                  // a repeat of one that was answered
    lx_log("[kld-wifi] router renews the keys: ");
    if (rc) { lx_log("rc=-"); lx_log_u((unsigned long)(rc < 0 ? -rc : rc)); lx_log("\n"); }
    else    { lx_log("answered, group key "); lx_log_u((unsigned long)(g_group_idx >= 0 ? g_group_idx : 0)); lx_log("\n"); }
}

// the signal of the running link, without a scan.
static int g_svc_sta_dbm;
static void wl_svc_sta_reply(struct sk_buff *s, struct nlmsghdr *nlh)
{
    (void)s;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    for (; nla_ok(a, len); a = nla_next(a, &len)) {
        if (nla_type(a) != NL80211_ATTR_STA_INFO)
            continue;
        int sl = nla_len(a);
        struct nlattr *b = (struct nlattr *)nla_data(a);
        for (; nla_ok(b, sl); b = nla_next(b, &sl)) {
            if (nla_type(b) == NL80211_STA_INFO_SIGNAL && !g_svc_sta_dbm)
                g_svc_sta_dbm = (s8)nla_get_u8(b);
            if (nla_type(b) == NL80211_STA_INFO_SIGNAL_AVG && nla_get_u8(b))
                g_svc_sta_dbm = (s8)nla_get_u8(b);
        }
    }
}

static void wl_svc_state(const char *word, const char *ssid, int dbm, int with_dbm);
static void wl_svc_signal(void)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_GET_STATION, g_ifindex, -1, false);
    if (!s)
        return;
    nla_put(s, NL80211_ATTR_MAC, 6, g_target_bssid);
    wl_req_close(s);
    g_svc_sta_dbm = 0;
    lx_genl_set_reply_cb(wl_svc_sta_reply);
    lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    int d = g_svc_sta_dbm - g_svc_dbm;
    if (g_svc_sta_dbm < 0 && (d >= 3 || d <= -3)) {
        g_svc_dbm = g_svc_sta_dbm;
        wl_svc_state("connected", g_target_ssid, g_svc_dbm, 1);
    }
}

static void wl_svc_state(const char *word, const char *ssid, int dbm, int with_dbm)
{
    char b[96];
    int n = 0;
    for (const char *p = word; *p && n < 20; p++) b[n++] = *p;
    if (ssid) {
        b[n++] = '\t';
        for (const char *p = ssid; *p && n < 60; p++) b[n++] = *p;
    }
    if (with_dbm) {
        b[n++] = '\t';
        int v = dbm;
        if (v < 0) { b[n++] = '-'; v = -v; }
        char d[8];
        int k = 0;
        do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 7);
        while (k) b[n++] = d[--k];
    }
    b[n++] = '\n';
    lx_os_write_file_atomic("/run/kld/wifi_state", b, (unsigned long)n);
    b[n - 1] = 0;
    lx_log("[kld-wifi] state: ");
    lx_log(b);
    lx_log("\n");
}

static void wl_svc_write_scan(void)
{
    static char b[16000];
    static const char hx[] = "0123456789abcdef";
    int n = 0;
    for (int i = 0; i < g_seen_n; i++) {
        struct wl_seen *w = &g_seen[i];
        if (n + 80 > (int)sizeof(b))
            break;                 // the kernel reads at most 16 KiB
        for (const char *p = w->ssid; *p; p++) b[n++] = *p;
        b[n++] = '\t';
        int v = w->dbm;
        if (v < 0) { b[n++] = '-'; v = -v; }
        char d[8];
        int k = 0;
        do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 7);
        while (k) b[n++] = d[--k];
        b[n++] = '\t';
        b[n++] = (char)('0' + w->sec);
        b[n++] = '\t';
        v = w->chan;
        k = 0;
        do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 7);
        while (k) b[n++] = d[--k];
        b[n++] = '\t';
        for (int j = 0; j < 6; j++) {
            b[n++] = hx[w->bssid[j] >> 4];
            b[n++] = hx[w->bssid[j] & 15];
            if (j < 5) b[n++] = ':';
        }
        b[n++] = '\n';
    }
    lx_os_write_file_atomic("/run/kld/wifi_scan", b, (unsigned long)n);
}

// one scan into g_seen (and, while g_connect_mode is set, the target choice
// of wl_bss_cb). 0 when the dump ran.
static int wl_svc_scan(void)
{
    g_seen_n = 0;
    g_svc_collect = 1;
    int rc = wl_trigger_scan();
    if (rc == 0 && !wl_wait_scan(20))
        rc = -ETIMEDOUT;
    if (rc == 0 && g_scan_aborted)
        rc = -ECANCELED;
    if (rc == 0)
        rc = wl_dump_scan();
    g_svc_collect = 0;
    if (rc == 0 || rc == -ERANGE) {
        if (!g_scan_freq)
            wl_svc_write_scan();
        return 0;
    }
    lx_log("[kld-wifi] service scan rc=");
    lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
    lx_log("\n");
    return rc;
}

// the passphrase file the picker hands over: like wl_read_wifi_conf, except
// that an empty PSK= is an open network rather than an error.
static bool wl_svc_read_conf(void)
{
    u8 buf[512];
    long n = lx_os_read_file("/run/kld/wifi.conf", buf, sizeof(buf) - 1);
    g_target_ssid_len = 0;
    g_psk_len = 0;
    if (n <= 0)
        return false;
    buf[n] = 0;
    char *p = (char *)buf;
    while (*p) {
        char *line = p, *e = p;
        while (*e && *e != '\n') e++;
        char save = *e;
        *e = 0;
        int l = (int)strlen(line);
        if (l && line[l - 1] == '\r') line[--l] = 0;
        if (!strncmp(line, "SSID=", 5)) {
            int l2 = l - 5 > 32 ? 32 : l - 5;
            memcpy(g_target_ssid, line + 5, (size_t)l2);
            g_target_ssid[l2] = 0;
            g_target_ssid_len = l2;
        } else if (!strncmp(line, "PSK=", 4)) {
            int l2 = l - 4 > 128 ? 128 : l - 4;
            memcpy(g_psk, line + 4, (size_t)l2);
            g_psk[l2] = 0;
            g_psk_len = l2;
        }
        *e = save;
        p = *e ? e + 1 : e;
    }
    wl_wipe(buf, sizeof(buf));
    if (g_target_ssid_len <= 0 || (g_psk_len > 0 && g_psk_len < 8)) {
        wl_wipe(g_psk, sizeof(g_psk));
        g_psk_len = 0;
        return false;
    }
    return true;
}

// leave the current link (or a half-made one): deauth, wait for the event,
// drop the supplicant and the control-port owner.
static void wl_svc_teardown(bool send_disconnect)
{
    if (send_disconnect) {
        g_disconnect_event = 0;
        struct sk_buff *d = wl_req_open(NL80211_CMD_DISCONNECT, g_ifindex, -1, false);
        if (d) {
            wl_req_close(d);
            lx_genl_doit("nl80211", d);
            kfree_skb(d);
        }
        u64 td = lx_uptime_ns();
        while (!g_disconnect_event && (lx_uptime_ns() - td) < 3000000000ull)
            lx_os_sleep_ns(10000000ull);
    }
    if (!g_svc_open)
        wpa_psk_deinit(&g_wpa);
    lx_genl_notify_release((u32)g_connect_portid);
    lx_genl_clear_portid((u32)g_connect_portid);
    g_svc_connected = 0;
    g_svc_open = 0;
}

// one connect request. returns NULL on success, else the failure word the
// picker shows (auth, notfound, timeout, fw).
static char g_lost_ssid[33];
static int g_lost_freq;
static unsigned long long g_lost_at;

static const char *wl_svc_connect(void)
{
    if (!wl_svc_read_conf()) {
        lx_log("[kld-wifi] service connect: no usable network handed over\n");
        return "busy";           // not a wrong password: ask again
    }
    lx_os_remove_file("/run/kld/wifi.conf");
    lx_log("[kld-wifi] service connect: ");
    lx_log(g_target_ssid);
    lx_log(g_psk_len ? " (psk)\n" : " (open)\n");
    wl_svc_state("connecting", g_target_ssid, 0, 0);

    g_assoc_event = g_disconnect_event = 0;
    g_assoc_status = 0;
    g_wpa_done = 0;
    g_wpa_status = 0;
    g_pairwise_installed = 0;
    g_group_idx = -1;
    wl_eapol_drop();
    g_target_rsn_len = 0;
    g_target_signal = -1000;
    g_target_score = -100000;
    g_unjoinable = 0;
    g_assoc_timed_out = 0;
    // the link was lost a moment ago: look on its channel first, a scan of all three bands
    // takes 2 to 6 s. once only, the second try looks everywhere.
    int near = g_lost_freq && !strcmp(g_target_ssid, g_lost_ssid) &&
               lx_uptime_ns() - g_lost_at < 30000000000ull ? g_lost_freq : 0;
    g_lost_freq = 0;
    g_target_freq = 0;
    g_connect_mode = 1;
    // the card may still be busy with the scan before: ask again. a scan that
    // fails is not a missing firmware (the kernel takes "fw" for that and
    // stops trying).
    int rc = -1;
    if (near) {
        g_scan_freq = near;
        rc = wl_svc_scan();
        g_scan_freq = 0;
        if (rc == 0 && g_target_signal == -1000)
            rc = -1;
    }
    if (rc)
        rc = wl_svc_scan();
    for (int i = 0; rc == -EBUSY && i < 10; i++) {
        lx_os_sleep_ns(1000000000ull);
        rc = wl_svc_scan();
    }
    g_connect_mode = 0;
    if (rc) {
        wl_wipe(g_psk, sizeof(g_psk));
        return "timeout";
    }
    if (g_target_signal == -1000) {
        lx_log(g_unjoinable ? "[kld-wifi] only access points with a security we cannot do\n"
                            : "[kld-wifi] target SSID not found\n");
        wl_wipe(g_psk, sizeof(g_psk));
        return g_unjoinable ? "security" : "notfound";
    }
    lx_log("[kld-wifi] target bssid="); wl_print_mac(g_target_bssid);
    lx_log(" freq="); lx_log_u((unsigned long)g_target_freq);
    lx_log(" signal="); wl_print_dbm(g_target_signal);
    lx_log("\n");
    wl_print_security();

    // what the bss offers decides the path: an RSN element needs the
    // passphrase (wpa2/wpa3-transition psk), no RSN element and no privacy is
    // an open network. wpa1/wep are refused like in the connect test.
    int sec = 0;
    for (int i = 0; i < g_seen_n; i++)
        if (!memcmp(g_seen[i].bssid, g_target_bssid, 6)) sec = g_seen[i].sec;
    g_svc_open = (g_target_rsn_len == 0 && sec == 0);
    if (!g_svc_open && (g_target_rsn_len == 0 || g_psk_len == 0)) {
        lx_log("[kld-wifi] security mismatch (no RSN element, or no passphrase for one)\n");
        wl_wipe(g_psk, sizeof(g_psk));
        g_psk_len = 0;
        g_svc_open = 0;
        return "security";
    }
    if (!g_svc_open) {
        struct wpa_psk_cfg cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.ssid = (const u8 *)g_target_ssid;
        cfg.ssid_len = (unsigned int)g_target_ssid_len;
        cfg.passphrase = g_psk;
        cfg.passphrase_len = (unsigned int)g_psk_len;
        memcpy(cfg.own_mac, g_mac, 6);
        memcpy(cfg.bssid, g_target_bssid, 6);
        cfg.rsn_ie = g_target_rsn;
        cfg.rsn_ie_len = (unsigned int)g_target_rsn_len;
        struct wpa_psk_ops ops;
        memset(&ops, 0, sizeof(ops));
        ops.tx_eapol = wl_tx_eapol;
        ops.set_key = wl_set_key;
        ops.done = wl_wpa_done;
        memset(&g_wpa, 0, sizeof(g_wpa));
        rc = wpa_psk_init(&g_wpa, &cfg, &ops);
        wl_wipe(g_psk, sizeof(g_psk));
        g_psk_len = 0;
        if (rc) {
            lx_log("[kld-wifi] AP security unsupported\n");
            return "security";
        }
        g_chosen_akm = 0x000fac00u | g_wpa.assoc_ie[18];
    }
    lx_genl_listen_portid((u32)g_connect_portid, wl_control_port_event);

    struct sk_buff *s = wl_req_open(NL80211_CMD_CONNECT, g_ifindex, -1, false);
    if (!s) {
        wl_svc_teardown(false);
        return "busy";
    }
    nla_put(s, NL80211_ATTR_SSID, g_target_ssid_len, g_target_ssid);
    nla_put(s, NL80211_ATTR_MAC, 6, g_target_bssid);
    nla_put_u32(s, NL80211_ATTR_WIPHY_FREQ, (u32)g_target_freq);
    nla_put_u32(s, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
    if (!g_svc_open) {
        nla_put(s, NL80211_ATTR_IE, (int)g_wpa.assoc_ie_len, g_wpa.assoc_ie);
        nla_put_flag(s, NL80211_ATTR_PRIVACY);
        nla_put_u32(s, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
        u32 ccmp = 0x000fac04;
        nla_put(s, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, 4, &ccmp);
        nla_put_u32(s, NL80211_ATTR_CIPHER_SUITE_GROUP, g_wpa.group_tkip ? 0x000fac02u : ccmp);
        nla_put(s, NL80211_ATTR_AKM_SUITES, 4, &g_chosen_akm);
        if (g_wpa.mfp_required)
            nla_put_u32(s, NL80211_ATTR_USE_MFP, NL80211_MFP_REQUIRED);
        nla_put_flag(s, NL80211_ATTR_CONTROL_PORT);
        nla_put_u16(s, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, 0x888e);
        nla_put_flag(s, NL80211_ATTR_CONTROL_PORT_OVER_NL80211);
    }
    nla_put_flag(s, NL80211_ATTR_SOCKET_OWNER);
    wl_req_close(s);
    lx_genl_set_reply_cb(wl_reply_cb);
    rc = lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    if (rc) {
        // do not log fw here: the kernel takes that for a missing driver file and
        // never tries again until the next start.
        lx_log("[kld-wifi] connect FAIL rc="); lx_log_u((unsigned long)(-rc)); lx_log("\n");
        wl_svc_teardown(false);
        return "busy";
    }

    u64 t0 = lx_uptime_ns();
    while (!g_assoc_event && (lx_uptime_ns() - t0) < 10000000000ull) {
        wl_alive();
        lx_os_sleep_ns(10000000ull);
    }
    if (!g_assoc_event) {
        lx_log("[kld-wifi] association timeout\n");
        wl_note_bad();
        wl_svc_teardown(true);
        return "timeout";
    }
    if (g_assoc_status != 0) {
        lx_log("[kld-wifi] association FAIL status="); lx_log_u((unsigned long)g_assoc_status); lx_log("\n");
        wl_note_bad();
        wl_svc_teardown(false);
        if (g_assoc_timed_out)
            return "timeout";    // no answer at all: a weak signal, no word about a password
        return "refused";      // the router said no, before any password
    }
    lx_log("[kld-wifi] associated: "); wl_print_mac(g_target_bssid);
    lx_log(" "); lx_log_u((unsigned long)g_target_freq); lx_log(" status=0\n");

    if (!g_svc_open) {
        u64 w0 = lx_uptime_ns(), t2of4 = 0;
        bool gave_up = false;
        while (!g_wpa_done && !gave_up) {
            static u8 kf[1024];
            int kn;
            wl_alive();
            if (wl_eapol_next(kf, &kn)) {
                wpa_psk_rx_eapol(&g_wpa, kf, (unsigned int)kn);
                wl_wipe(kf, sizeof(kf));
            }
            if (!t2of4 && wpa_psk_state(&g_wpa) == WPA_PSK_STATE_WAIT_3OF4)
                t2of4 = lx_uptime_ns();
            if (t2of4 && (lx_uptime_ns() - t2of4) > 5000000000ull) {
                if (wpa_psk_timeout(&g_wpa) == 0) {
                    lx_log("[kld-wifi] wpa2: no 3/4 from the AP (wrong passphrase?)\n");
                    gave_up = true;
                }
                t2of4 = lx_uptime_ns();
            }
            if (g_disconnect_event || (lx_uptime_ns() - w0) > 15000000000ull)
                break;
            lx_os_sleep_ns(10000000ull);
        }
        if (!g_wpa_done || g_wpa_status != WPA_PSK_STATUS_OK) {
            if (!gave_up) {
                lx_log("[kld-wifi] wpa2: handshake failed status=");
                lx_log(wpa_psk_status_name((enum wpa_psk_status)g_wpa_status));
                lx_log("\n");
            }
            const int why = g_drop_reason, sent_off = g_disconnect_event;
            wl_note_bad();
            wl_svc_teardown(!sent_off);
            // the password was only judged once our half of the handshake was out. a router
            // that is full or going down says so in its reason.
            if (!t2of4)
                return "timeout";
            if (g_wpa_done && g_wpa_status == WPA_PSK_STATUS_KEY_ERROR)
                return "busy";
            return sent_off && (why == 3 || why == 4 || why == 5 || why == 8 || why == 34) ? "refused" : "auth";
        }
        lx_log("[kld-wifi] wpa2: 4-way handshake complete (pairwise + group idx ");
        lx_log_u((unsigned long)(g_group_idx >= 0 ? g_group_idx : 0));
        lx_log(" installed)\n");
    }

    // port authorized: only now is the vif handed to Kurono's eth0, so the
    // kernel dhcp never talks through a closed port. later connects reuse the
    // bridge; mac80211's carrier on/off reaches the kernel by itself.
    if (g_svc_bridge && !g_svc_bridged) {
        if (lx_net_bridge_name(g_svc_ifname) == 0) {
            g_svc_bridged = 1;
            lx_log("[kld-wifi] ");
            lx_log(g_svc_ifname);
            lx_log(" attached to the kernel bridge\n");
        }
    }
    memset(g_bad_at, 0, sizeof(g_bad_at));
    g_svc_connected = 1;
    g_test_deaf = 0;
    g_svc_dbm = g_target_signal;
    return NULL;
}

static int wl_svc_iface_up(void)
{
    for (int i = 0; i < 1200; i++) {
        g_ifindex = lx_net_ifindex_name(g_svc_ifname);
        if (g_ifindex > 0)
            break;
        lx_os_sleep_ns(100000000);
    }
    if (g_ifindex <= 0) {
        lx_log("[kld-wifi] service: no ");
        lx_log(g_svc_ifname);
        lx_log("\n");
        return -ENODEV;
    }
    g_wiphy = -1;
    int rc = wl_doit(NL80211_CMD_GET_INTERFACE, g_ifindex, -1);
    if (rc == 0) {
        struct net_device *d = __dev_get_by_index(&init_net, g_ifindex);
        g_wiphy_ptr = (d && d->ieee80211_ptr) ? d->ieee80211_ptr->wiphy : NULL;
        rc = lx_net_open_name(g_svc_ifname);
    }
    if (rc) {
        lx_log("[kld-wifi] service: ");
        lx_log(g_svc_ifname);
        lx_log(" up FAIL rc=");
        lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
        lx_log("\n");
        return rc;
    }
    lx_log("[kld-wifi] service on ");
    lx_log(g_svc_ifname);
    lx_log(" ifindex="); lx_log_u((unsigned long)g_ifindex);
    lx_log(" mac="); wl_print_mac(g_mac);
    lx_log("\n");
    return 0;
}

// faults the hwsim tests ask for, never on a real card (g_scan_passive): "test-kick" and
// "test-rekey" act on the simulated router, "test-busy" / "test-oldfw" / "test-card" make the
// next answers bad, "test-die" ends the driver.
static int g_test_refuse;
static const char *g_test_word = "busy";
int lx_hwsim_ap_ask(int what) __attribute__((weak));
static int g_test_switch;             // the machine's radio switch is off, for 20 s
static int wl_test_switch(void)
{
    static unsigned long long since;
    if (!since) since = lx_uptime_ns();
    if (lx_uptime_ns() - since < 20000000000ull)
        return -ERFKILL;
    since = 0;
    g_test_switch = 0;
    wiphy_rfkill_set_hw_state(g_wiphy_ptr, false);
    return lx_net_open_name(g_svc_ifname);
}
static void wl_svc_test(const char *what)
{
    lx_log("[kld-wifi] test: ");
    lx_log(what);
    lx_log("\n");
    if (!strncmp(what, "kick", 4) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(1);
    else if (!strncmp(what, "rekey", 5) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(2);
    else if (!strncmp(what, "deaf", 4)) g_test_deaf = 1;
    else if (!strncmp(what, "away", 4) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(3 | 90 << 8);
    else if (!strncmp(what, "move", 4) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(4);
    else if (!strncmp(what, "late", 4) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(5);
    else if (!strncmp(what, "full", 4) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(6 | 2 << 8);
    else if (!strncmp(what, "mute", 4) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(7 | 1 << 8);
    else if (!strncmp(what, "noauth", 6) && lx_hwsim_ap_ask) lx_hwsim_ap_ask(8 | 1 << 8);
    else if (!strncmp(what, "six", 3)) g_test_six = 1;
    else if (!strncmp(what, "switch-off", 10)) { g_test_switch = 1; wiphy_rfkill_set_hw_state(g_wiphy_ptr, true); }
    else if (!strncmp(what, "ifdown", 6)) {
        rtnl_lock();
        dev_close(__dev_get_by_index(&init_net, g_ifindex));
        rtnl_unlock();
    } else if (!strncmp(what, "lockup", 6)) {
        rtnl_lock();             // a driver that waits for ever with the lock held
        for (;;)
            lx_os_sleep_ns(1000000000ull);
    }
    else if (!strncmp(what, "busy", 4)) { g_test_refuse = 4; g_test_word = "busy"; }
    else if (!strncmp(what, "auth", 4)) { g_test_refuse = 1; g_test_word = "auth"; }
    else if (!strncmp(what, "oldfw", 5) || !strncmp(what, "card", 4)) {
        // the card is gone and the service with it, as after a start that failed
        if (g_svc_connected)
            wl_svc_teardown(true);
        wl_svc_state("failed", what[0] == 'o' ? "fw" : "card", 0, 0);
        for (;;) {
            wl_alive();
            lx_os_sleep_ns(1000000000ull);
        }
    } else if (!strncmp(what, "die", 3)) {
        lx_os_exit(7);
    }
}

static int wl_svc_thread(void *arg)
{
    (void)arg;
    if (wl_svc_iface_up()) {
        extern int lx_fw_loaded;
        lx_dma_report(1);
        wl_svc_state("failed", lx_fw_loaded ? "card" : "fw", 0, 0);
        lx_service_alive_ns = 0;
        return 1;
    }
    unsigned long long sig_at = 0, link_at = 0, dma_at = 0;
    lx_genl_listen("nl80211", "scan", wl_scan_event);
    lx_genl_listen("nl80211", "mlme", wl_mlme_event);
    wl_svc_state("disconnected", NULL, 0, 0);
    lx_log("[kld-wifi] service ready\n");
    unsigned int told_restarts = 0;
    unsigned long long open_at = 0;
    int open_bad = 0, missing = 0;
    unsigned long long said_at = 0;
    lx_service_alive_ns = lx_uptime_ns();
    for (;;) {
        wl_alive();
        // the driver closes the interface when the radio switch goes off or a firmware restart
        // fails. nobody opened it again: every scan and join after that failed.
        struct net_device *nd = __dev_get_by_index(&init_net, g_ifindex);
        if (nd && !(nd->flags & IFF_UP) && lx_uptime_ns() - open_at > 2000000000ull) {
            open_at = lx_uptime_ns();
            int rc = g_test_switch ? wl_test_switch() : lx_net_open_name(g_svc_ifname);
            lx_log("[kld-wifi] the driver closed the interface, open again rc=");
            if (rc < 0) lx_log("-");
            lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
            lx_log("\n");
            if (rc == -ERFKILL) {
                if (open_bad >= 0) wl_svc_state("failed", "switch", 0, 0);
                open_bad = -1;   // said once, asked again every 2 s
            } else if (rc) {
                if (open_bad < 0) open_bad = 0;
                if (++open_bad == 5) {
                    wl_svc_state("failed", "card", 0, 0);
                    lx_service_alive_ns = 0;
                    return 1;
                }
            } else {
                open_bad = 0;
                if (!g_svc_connected) wl_svc_state("disconnected", NULL, 0, 0);
            }
        }
        if (g_hw_restarts != told_restarts) {
            told_restarts = g_hw_restarts;
            char b[16];
            int k = 0, d = 0;
            char rev[12];
            unsigned int v = told_restarts;
            do { rev[d++] = (char)('0' + v % 10); v /= 10; } while (v && d < 11);
            while (d) b[k++] = rev[--d];
            lx_os_write_file_atomic("/run/kld/wifi_hwrestart", b, (unsigned long)k);
        }
        wl_svc_rekey();
        unsigned long long t = lx_uptime_ns();
        if (g_svc_connected && t - sig_at > 10000000000ull) {
            sig_at = t;
            wl_svc_signal();
        }
        // rate, retries, lost beacons: what to look at when a link was bad
        if (g_svc_connected && t - link_at > 300000000000ull) {
            link_at = t;
            wl_get_station();
            lx_dma_report(1);
        }
        // the kernel takes the state file away before an order. one that is still missing in a
        // quiet moment got lost, and without it nothing is joined.
        if (t - said_at > 3000000000ull) {
            said_at = t;
            if (lx_os_file_size("/run/kld/wifi_state") < 0 && open_bad == 0 && nd && (nd->flags & IFF_UP)) {
                if (missing++) {
                    missing = 0;
                    if (g_svc_connected) wl_svc_state("connected", g_target_ssid, g_svc_dbm, 1);
                    else wl_svc_state("disconnected", NULL, 0, 0);
                }
            } else
                missing = 0;
        }
        if (t - dma_at > 10000000000ull) {
            dma_at = t;
            lx_dma_report(0);
        }
        char cmd[32];
        long n = lx_os_read_file("/run/kld/wifi_ctl", cmd, sizeof(cmd) - 1);
        if (n > 0) {
            cmd[n] = 0;
            lx_os_remove_file("/run/kld/wifi_ctl");
            if (!strncmp(cmd, "scan", 4)) {
                wl_svc_scan();
                // the scan also refreshes the signal the state line shows.
                if (g_svc_connected) {
                    for (int i = 0; i < g_seen_n; i++)
                        if (!memcmp(g_seen[i].bssid, g_target_bssid, 6))
                            g_svc_dbm = g_seen[i].dbm;
                    wl_svc_state("connected", g_target_ssid, g_svc_dbm, 1);
                }
            } else if (!strncmp(cmd, "stick", 5) && g_scan_passive && g_wiphy_ptr) {
                // injected fault of the hwsim test: nothing is received any
                // more. "stickhard" outlives a rejoin, "stickquiet" has no
                // restart request.
                lx_net_test_blackhole = 1;
                g_test_stuck_hard = !strncmp(cmd, "stickhard", 9);
                lx_log("[kld-wifi] test: link stuck\n");
                if (strncmp(cmd, "stickquiet", 10))
                    ieee80211_restart_hw(wiphy_to_ieee80211_hw(g_wiphy_ptr));
            } else if (!strncmp(cmd, "test-", 5) && g_scan_passive) {
                wl_svc_test(cmd + 5);
            } else if (!strncmp(cmd, "connect", 7) && g_test_refuse > 0) {
                g_test_refuse--;
                lx_os_remove_file("/run/kld/wifi.conf");
                wl_svc_state("failed", g_test_word, 0, 0);
            } else if (!strncmp(cmd, "connect", 7)) {
                if (!g_test_stuck_hard)
                    lx_net_test_blackhole = 0;
                if (g_svc_connected)
                    wl_svc_teardown(true);
                const bool shut = nd && !(nd->flags & IFF_UP);   // closed: the loop opens it
                if (shut)
                    lx_os_remove_file("/run/kld/wifi.conf");
                const char *why = shut ? (open_bad < 0 ? "switch" : "busy") : wl_svc_connect();
                if (why) {
                    wl_svc_state("failed", why, 0, 0);
                    g_target_ssid[0] = 0;
                } else {
                    wl_svc_state("connected", g_target_ssid, g_svc_dbm, 1);
                }
            } else if (!strncmp(cmd, "disconnect", 10)) {
                if (g_svc_connected)
                    wl_svc_teardown(true);
                wl_svc_state("disconnected", NULL, 0, 0);
            }
        }
        // the AP (or the radio) dropped the link.
        if (g_svc_connected && g_disconnect_event) {
            char why[24];
            int k = 0, v = g_drop_reason, d = 0;
            char rev[8];
            do { rev[d++] = (char)('0' + v % 10); v /= 10; } while (v && d < 7);
            while (d) why[k++] = rev[--d];
            strscpy(why + k, g_drop_by_ap ? "\tap" : "\tcard", sizeof(why) - (size_t)k);
            strscpy(g_lost_ssid, g_target_ssid, sizeof(g_lost_ssid));
            g_lost_freq = g_target_freq;
            g_lost_at = lx_uptime_ns();
            lx_log("[kld-wifi] link lost, last signal ");
            wl_print_dbm(g_svc_dbm);
            lx_log("\n");
            wl_svc_teardown(false);
            wl_svc_state("disconnected", why, 0, 0);
        }
        lx_os_sleep_ns(200000000ull);
    }
    return 0;
}

// this starts the picker service on ifname, or wlan0. bridge=1 attaches the vif
// to kurono's KLD bridge; a named ifname is the passive-scan hwsim test.
void lx_wifi_service_start(const char *ifname, int bridge)
{
    if (ifname)
        strscpy(g_svc_ifname, ifname, sizeof(g_svc_ifname));
    g_svc_bridge = bridge;
    g_scan_passive = ifname != NULL;
    lx_task_spawn("kld-wifi-svc", wl_svc_thread, NULL);
}

void lx_wifi_scan_start(void)
{
    g_connect_mode = 0;
    lx_task_spawn("kld-wifi", wl_wifi_ctl, NULL);
}

void lx_wifi_connect_start(void)
{
    extern int lx_main_argc;
    extern char **lx_main_argv;
    for (int i = 1; i < lx_main_argc; i++) {
        if (!lx_main_argv[i])
            continue;
        if (strcmp(lx_main_argv[i], "band24") == 0)
            g_force_2g = 1;
        if (strcmp(lx_main_argv[i], "soak") == 0)
            g_soak_mode = 1;
        if (strcmp(lx_main_argv[i], "reconnect") == 0)
            g_reconnect_mode = 1;
    }
    g_connect_mode = 1;
    lx_task_spawn("kld-wifi", wl_wifi_ctl, NULL);
}

// end of file.
