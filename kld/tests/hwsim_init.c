// hwsim family test: the unmodified wifi stack on a simulated radio. QEMU has no wifi nic.
// mac80211_hwsim is upstream's own platform driver. It registers soft wiphys and moves frames between
// them in memory, with no PCI, DMA or MMIO, so it is the one wifi driver that can run end to end in a
// container.

#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/if.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/etherdevice.h>
#include <net/netlink.h>
#include <net/genetlink.h>
#include <net/cfg80211.h>
#include <net/mac80211.h>

#include "kimpl/lx_kshim.h"
#include "../wifi/wpa_psk.h"
#include "../wifi/wpa_psk_internal.h"

// upstream module_init aliases (MULTI_hwsim renames each object's module_init
// to kld_init_<basename>).
extern int kld_init_core(void);          // net/wireless/core.c      cfg80211
extern int kld_init_main(void);          // net/mac80211/main.c      mac80211
extern int kld_init_mac80211_hwsim(void);// drivers/net/wireless/virtual/mac80211_hwsim.c

extern void lx_result_named(const char *family, const char *s);

static int g_pass, g_total;
static int g_step_fail;

static void step(const char *name, int ok, const char *why)
{
    g_total++;
    if (ok)
        g_pass++;
    else if (!g_step_fail)
        g_step_fail = 1;
    lx_log("[kldtest] hwsim-");
    lx_log(name);
    lx_log(ok ? " PASS" : " FAIL ");
    if (!ok && why)
        lx_log(why);
    lx_log("\n");
}

static int run_one(const char *name, int (*fn)(void))
{
    lx_log("[kld-hwsim] init ");
    lx_log(name);
    lx_log(" -> ");
    int rc = fn ? fn() : -1;
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)(-rc)); }
    else        { lx_log_u((unsigned long)rc); }
    lx_log("\n");
    return rc;
}

// the nl80211 caller (the same in-process genl dispatcher the iwlwifi
// family's wifi_ctl.c uses: there is no netlink socket, the caller is a thread
// inside the container)
static int g_seq;
// this file's netlink port id. wifi_ctl.c (the picker service the "svc" test
// links in) owns 0x1000 for its requests and its control port, so the simulated
// hostapd here talks on its own id, as a real hostapd and wpa_supplicant have
// separate sockets; on the same id the service's control-port listener
// replaced this file's mgmt-frame one and no AUTH was ever answered.
#define HWSIM_PORTID 0x2000u

// the router's group cipher: ccmp, or tkip like one in wpa/wpa2 mixed mode
#ifdef HWSIM_TKIP
#define AP_GROUP 2
#define AP_GTK_LEN 32
#else
#define AP_GROUP 4
#define AP_GTK_LEN 16
#endif

static struct sk_buff *wl_req_open(int cmd, int ifindex, int wiphy, bool dump)
{
    struct sk_buff *s = alloc_skb(4096, GFP_KERNEL);
    if (!s)
        return NULL;
    struct nlmsghdr *nlh = nlmsg_put(s, HWSIM_PORTID, ++g_seq, 0, GENL_HDRLEN,
                                     NLM_F_REQUEST | (dump ? NLM_F_DUMP : 0));
    if (!nlh) { kfree_skb(s); return NULL; }
    struct genlmsghdr *gh = nlmsg_data(nlh);
    gh->cmd = (u8)cmd;
    if (ifindex >= 0)
        nla_put_u32(s, NL80211_ATTR_IFINDEX, (u32)ifindex);
    if (wiphy >= 0)
        nla_put_u32(s, NL80211_ATTR_WIPHY, (u32)wiphy);
    return s;
}

static void wl_req_close(struct sk_buff *s)
{
    nlmsg_end(s, (struct nlmsghdr *)s->data);
}

static int wl_doit(int cmd, int ifindex, int wiphy)
{
    struct sk_buff *s = wl_req_open(cmd, ifindex, wiphy, false);
    if (!s)
        return -ENOMEM;
    wl_req_close(s);
    lx_genl_set_reply_cb(NULL);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

static void wl_mac_reply(struct sk_buff *skb, struct nlmsghdr *nlh);

// the check is as strict as an mt7921: a group key with an address is refused. hwsim accepts
// one, which would hide the mistake that keeps every mediatek card from joining.
static void be_strict(const char *name)
{
    int ifi = lx_net_ifindex_name(name);
    struct net_device *nd = ifi > 0 ? __dev_get_by_index(&init_net, ifi) : NULL;
    if (nd && nd->ieee80211_ptr)
        nd->ieee80211_ptr->wiphy->flags &= ~WIPHY_FLAG_IBSS_RSN;
}

// create a vif on a wiphy; returns the new ifindex or a negative errno. a
// non-NULL mac requests that exact address: hwsim assigns each vif an address
// from its phy, and two AP vifs can land on the same default, which cfg80211
// then treats as one BSS. pinning the mac keeps phy0's vifs distinct.
static int wl_new_iface_mac(int wiphy, const char *name, u32 type, const u8 *mac)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_NEW_INTERFACE, -1, wiphy, false);
    if (!s)
        return -ENOMEM;
    // IFNAME is NLA_NUL_STRING: the policy requires the trailing NUL, so the
    // attribute carries strlen+1 bytes (what nla_put_string does).
    nla_put(s, NL80211_ATTR_IFNAME, (int)strlen(name) + 1, name);
    nla_put_u32(s, NL80211_ATTR_IFTYPE, type);
    if (mac)
        nla_put(s, NL80211_ATTR_MAC, 6, mac);
    wl_req_close(s);
    // NEW_INTERFACE replies with the new iface: consume it, or genlmsg_reply
    // finds no listener and returns -ECONNREFUSED even on success.
    lx_genl_set_reply_cb(wl_mac_reply);
    int rc = lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    lx_log("[kld-hwsim] NEW_INTERFACE ");
    lx_log(name);
    lx_log(" rc=");
    if (rc < 0) lx_log("-");
    lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
    lx_log("\n");
    if (rc)
        return rc;
    be_strict(name);
    return lx_net_ifindex_name(name);
}

static int wl_new_iface(int wiphy, const char *name, u32 type)
{
    return wl_new_iface_mac(wiphy, name, type, NULL);
}

static int wl_del_iface(int ifindex)
{
    return wl_doit(NL80211_CMD_DEL_INTERFACE, ifindex, -1);
}

// a small fixed 802.11-ish channel plan: channel 6 (2437 MHz, 2.4 GHz) so the
// two radios meet on the same frequency without a regulatory dance.
#define HWSIM_FREQ  2437
#define HWSIM_CHAN  6

// the open AP's SSID, and the WPA2 AP's SSID + the passphrase both ends know.
// a second SSID keeps the WPA2 phase independent of the open one, so the open
// association and the encrypted association are separate proofs.
#define HWSIM_SSID   "kurono-hwsim"
#define HWSIM_SSID2  "kurono-hwsim-wpa2"
#define HWSIM_PSK    "kurono-hwsim-psk"

// an AP is a real mac80211 AP vif with a genuine beacon head, so validate_beacon_head parses it.
static u8 g_ap_mac[6], g_sta_mac[6];
static int g_ap_if = -1, g_sta_if = -1;

static void put_le16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put_le64(u8 *p, u64 v) { for (int i = 0; i < 8; i++) p[i] = (u8)(v >> (8 * i)); }

static u8 g_ap_chan = HWSIM_CHAN;      // what the beacon says, the station goes by it
// build a beacon/probe-response head for our SSID on channel 6: the 24-byte
// management header, the 12-byte beacon fixed field (timestamp, interval,
// capability) and the SSID + supported-rates IEs. returns its length.
static int build_beacon_head(u8 *out, const u8 *bssid, bool privacy,
                             const char *ssid, const u8 *rsn, int rsn_len)
{
    int ssid_len = (int)strlen(ssid);
    u8 *p = out;
    put_le16(p, 0x0080); p += 2;          // frame control: beacon
    p += 2;                                // duration
    memset(p, 0xff, 6); p += 6;            // da: broadcast
    memcpy(p, bssid, 6); p += 6;           // sa
    memcpy(p, bssid, 6); p += 6;           // bssid
    put_le16(p, 0); p += 2;                // seq
    put_le64(p, 0); p += 8;                // timestamp (mac80211 overwrites)
    put_le16(p, 100); p += 2;              // beacon interval (TU)
    // capability: ESS | short slot, plus privacy only for a protected BSS.
    // The privacy bit must agree with START_AP and with the station's CONNECT
    // or cfg80211_get_bss() will not match the BSS and auth fails at once.
    //
    put_le16(p, (u16)(0x0401 | (privacy ? 0x0010 : 0))); p += 2;
    *p++ = 0; *p++ = (u8)ssid_len;
    memcpy(p, ssid, (size_t)ssid_len); p += ssid_len;
    // supported rates IE (1,2,5.5,11 basic + 6,9,12,18)
    *p++ = 1; *p++ = 4; p[0] = 0x82; p[1] = 0x84; p[2] = 0x8b; p[3] = 0x96; p += 4;
    *p++ = 50; *p++ = 4; p[0] = 0x0c; p[1] = 0x12; p[2] = 0x18; p[3] = 0x24; p += 4;
    // DS parameter set (channel) and, for a WPA2 BSS, the RSN element.
    *p++ = 3; *p++ = 1; *p++ = g_ap_chan;
    if (rsn && rsn_len > 0) {
        memcpy(p, rsn, (size_t)rsn_len);
        p += rsn_len;
    }
    return (int)(p - out);
}

// GET_INTERFACE reply: copy NL80211_ATTR_MAC into the caller's buffer. mac80211
// assigns each vif a distinct address from its phy's address set, so reading it
// back proves the two radios are separate.
static u8 g_mac_out[6];
static void wl_mac_reply(struct sk_buff *skb, struct nlmsghdr *nlh)
{
    (void)skb;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    while (nla_ok(a, len)) {
        if (nla_type(a) == NL80211_ATTR_MAC && nla_len(a) >= 6) {
            memcpy(g_mac_out, nla_data(a), 6);
            break;
        }
        a = nla_next(a, &len);
    }
}

static int wl_get_iface_mac(int ifindex, u8 mac[6])
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_GET_INTERFACE, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    wl_req_close(s);
    memset(g_mac_out, 0, 6);
    lx_genl_set_reply_cb(wl_mac_reply);
    int rc = lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    memcpy(mac, g_mac_out, 6);
    return rc;
}

static int wl_set_chan(int ifindex, int freq)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_SET_CHANNEL, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put_u32(s, NL80211_ATTR_WIPHY_FREQ, (u32)freq);
    wl_req_close(s);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

// START_AP on an AP vif: the minimum a mac80211 AP needs (beacon head,
// interval, dtim, the SSID, the channel). For a WPA2 BSS the beacon must also
// carry the RSN element and START_AP takes the same RSN IE, privacy on.
static int wl_start_ap(int ifindex, int freq, bool privacy, const char *ssid,
                       const u8 *bssid, const u8 *rsn, int rsn_len)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_START_AP, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    u8 head[192];
    int hl = build_beacon_head(head, bssid, privacy, ssid, rsn, rsn_len);
    nla_put(s, NL80211_ATTR_BEACON_HEAD, hl, head);
    nla_put_u32(s, NL80211_ATTR_BEACON_INTERVAL, 100);
    nla_put_u32(s, NL80211_ATTR_DTIM_PERIOD, 2);
    nla_put(s, NL80211_ATTR_SSID, (int)strlen(ssid), ssid);
    nla_put_u32(s, NL80211_ATTR_WIPHY_FREQ, (u32)freq);
    nla_put_u32(s, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
    nla_put_u32(s, NL80211_ATTR_BEACON_INTERVAL, 100);
    if (privacy)
        nla_put_flag(s, NL80211_ATTR_PRIVACY);
    if (rsn && rsn_len) {
        nla_put(s, NL80211_ATTR_IE, rsn_len, rsn);
        // CCMP group + CCMP pairwise + PSK akm, the same choice the station's
        // supplicant makes, so the two sides agree.
        u32 ccmp = 0x000fac04;
        u32 group = 0x000fac00 | AP_GROUP;
        nla_put(s, NL80211_ATTR_CIPHER_SUITE_GROUP, 4, &group);
        nla_put(s, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, 4, &ccmp);
        u32 akm = 0x000fac02;
        nla_put(s, NL80211_ATTR_AKM_SUITES, 4, &akm);
    }
    wl_req_close(s);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

// helper macros for the two address families; the MACs are printed so the log
// shows both radios are distinct.
static void print_mac(const char *tag, const u8 *m)
{
    static const char h[] = "0123456789abcdef";
    char b[24];
    int o = 0;
    for (int i = 0; i < 6; i++) {
        b[o++] = h[m[i] >> 4]; b[o++] = h[m[i] & 15];
        if (i < 5) b[o++] = ':';
    }
    b[o] = 0;
    lx_log(tag);
    lx_log(b);
    lx_log("\n");
}

// NL80211 mlme multicast events: CONNECT (association result) and DISCONNECT.
static int g_assoc_event, g_assoc_status, g_disconnect_event;
static void wl_mlme_event(struct sk_buff *skb, struct nlmsghdr *nlh)
{
    (void)skb;
    struct genlmsghdr *gh = nlmsg_data(nlh);
    if (gh->cmd == NL80211_CMD_CONNECT) {
        int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
        struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
        while (nla_ok(a, len)) {
            if (nla_type(a) == NL80211_ATTR_STATUS_CODE)
                g_assoc_status = (int)nla_get_u16(a);
            a = nla_next(a, &len);
        }
        g_assoc_event = 1;
    } else if (gh->cmd == NL80211_CMD_DISCONNECT) {
        g_disconnect_event = 1;
    }
}

// NL80211_CMD_CONNECT on the station vif: open association to the AP by SSID +
// BSSID on our channel. mac80211 does the auth/assoc exchange over the hwsim
// medium; a NULL return means the association was accepted.
static int wl_connect(int ifindex, const char *ssid, const u8 *bssid,
                      bool privacy, const u8 *ie, int ie_len)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_CONNECT, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put(s, NL80211_ATTR_SSID, (int)strlen(ssid), ssid);
    if (bssid)
        nla_put(s, NL80211_ATTR_MAC, 6, bssid);
    nla_put_u32(s, NL80211_ATTR_WIPHY_FREQ, (u32)HWSIM_FREQ);
    nla_put_u32(s, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
    if (privacy) {
        nla_put_flag(s, NL80211_ATTR_PRIVACY);
        nla_put_u32(s, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
        u32 ccmp = 0x000fac04;
        nla_put(s, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, 4, &ccmp);
        nla_put_u32(s, NL80211_ATTR_CIPHER_SUITE_GROUP, ccmp);
        u32 akm = 0x000fac02;   // PSK
        nla_put(s, NL80211_ATTR_AKM_SUITES, 4, &akm);
    }
    if (ie && ie_len)
        nla_put(s, NL80211_ATTR_IE, ie_len, ie);
    wl_req_close(s);
    // CONNECT answers with a CONNECT event / reply; consume it.
    lx_genl_set_reply_cb(wl_mac_reply);
    int rc = lx_genl_doit("nl80211", s);
    lx_genl_set_reply_cb(NULL);
    kfree_skb(s);
    return rc;
}

// mac80211 hands auth and assoc to userspace, so this plays hostapd and adds a NEW_STATION.

// The delivered frame is captured in atomic context (the RX handler holds
// rx_path_lock), so the callback only copies bytes and the main thread builds
// the replies.
#define MH_MAX 8
static struct {
    u8 buf[512];
    int len;
    int ap_if;                 // the AP vif the frame arrived on
} g_mh_q[MH_MAX];
static volatile int g_mh_head, g_mh_tail;
static volatile int g_mh_seen;

#define MH_PORTID HWSIM_PORTID

// forward: the WPA2 AP's vif and RSN element, set up in the wpa2 phase but
// consulted by hostapd_poll when it answers an assoc request.
static u8 g_rsn_ie[26];
static int g_rsn_ie_len;
static int g_wpa_ap_if;
// the service test's autonomous authenticator (ap_service) learns of an
// association on wpa0 from here: the station's address and a counter.
static u8 g_svc_sta_mac[6];
static volatile int g_wpa_assoc_seq;
static volatile int g_svc_assoc_seq;
static volatile int g_svc_arp;
static volatile int g_ap_full, g_ap_noauth;   // see lx_hwsim_ap_ask

static int g_mh_if;                 // the AP vif currently registered for FRAME
static void wl_ap_mgmt_event(struct sk_buff *skb, struct nlmsghdr *nlh)
{
    (void)skb;
    struct genlmsghdr *gh = nlmsg_data(nlh);
    g_mh_seen++;
    if (gh->cmd != NL80211_CMD_FRAME)
        return;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    int ifindex = g_mh_if;      // fallback: the vif last registered
    int frame_len = -1;
    const u8 *frame = NULL;
    // the FRAME event carries NL80211_ATTR_IFINDEX, so with several AP vifs
    // the reply goes out the one the request arrived on, not the last one we
    // registered (a roam to a second AP needs that). sg 802.11 hostapd reads
    // the same attribute.
    while (nla_ok(a, len)) {
        if (nla_type(a) == NL80211_ATTR_IFINDEX)
            ifindex = (int)nla_get_u32(a);
        else if (nla_type(a) == NL80211_ATTR_FRAME) {
            frame_len = nla_len(a);
            frame = nla_data(a);
        }
        a = nla_next(a, &len);
    }
    if (frame && frame_len > 0 && frame_len <= (int)sizeof(g_mh_q[0].buf)) {
        int h = g_mh_head;
        if (h - g_mh_tail < MH_MAX) {
            memcpy(g_mh_q[h % MH_MAX].buf, frame, (size_t)frame_len);
            g_mh_q[h % MH_MAX].len = frame_len;
            g_mh_q[h % MH_MAX].ap_if = ifindex;
            g_mh_head = h + 1;
        }
    }
}

// NL80211_CMD_REGISTER_FRAME: ask cfg80211 to forward frames of this subtype on
// the AP vif to our port id.
static int wl_register_frame(int ifindex, u16 frame_type, const u8 *match, int match_len)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_REGISTER_FRAME, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put_u16(s, NL80211_ATTR_FRAME_TYPE, frame_type);
    nla_put(s, NL80211_ATTR_FRAME_MATCH, match_len, match);
    wl_req_close(s);
    lx_genl_set_reply_cb(NULL);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

// NL80211_CMD_FRAME: transmit one 802.11 management frame from the AP vif.
// DONT_WAIT_FOR_ACK keeps nl80211 from sending a cookie reply we would have
// to drain.
static int wl_tx_mgmt(int ifindex, const u8 *frame, int len)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_FRAME, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put(s, NL80211_ATTR_FRAME, len, frame);
    nla_put_flag(s, NL80211_ATTR_DONT_WAIT_FOR_ACK);
    wl_req_close(s);
    lx_genl_set_reply_cb(NULL);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

// NL80211_CMD_NEW_STATION: teach the AP's mac80211 about an associated client.
// The auth+assoc flags need mac80211's FULL_AP_CLIENT_STATE, which it sets.
static int wl_add_station(int ifindex, const u8 *mac, u16 aid, u16 capab)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_NEW_STATION, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put(s, NL80211_ATTR_MAC, 6, mac);
    nla_put_u16(s, NL80211_ATTR_STA_AID, aid);
    nla_put_u16(s, NL80211_ATTR_STA_LISTEN_INTERVAL, 10);
    nla_put_u16(s, NL80211_ATTR_STA_CAPABILITY, capab);
    u8 rates[4] = { 0x82, 0x84, 0x8b, 0x96 };
    nla_put(s, NL80211_ATTR_STA_SUPPORTED_RATES, 4, rates);
    struct nl80211_sta_flag_update fu = {
        .mask = (1u << NL80211_STA_FLAG_AUTHENTICATED) |
                (1u << NL80211_STA_FLAG_ASSOCIATED) |
                (1u << NL80211_STA_FLAG_AUTHORIZED),
        .set  = (1u << NL80211_STA_FLAG_AUTHENTICATED) |
                (1u << NL80211_STA_FLAG_ASSOCIATED) |
                (1u << NL80211_STA_FLAG_AUTHORIZED),
    };
    nla_put(s, NL80211_ATTR_STA_FLAGS2, (int)sizeof(fu), &fu);
    wl_req_close(s);
    lx_genl_set_reply_cb(NULL);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

static int build_auth_resp(u8 *out, const u8 *ap_mac, const u8 *sta)
{
    struct ieee80211_mgmt *m = (struct ieee80211_mgmt *)out;
    memset(out, 0, 24 + 6);
    m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH);
    memcpy(m->da, sta, 6);
    memcpy(m->sa, ap_mac, 6);
    memcpy(m->bssid, ap_mac, 6);
    m->u.auth.auth_alg = cpu_to_le16(0);        // WLAN_AUTH_OPEN
    m->u.auth.auth_transaction = cpu_to_le16(2);
    m->u.auth.status_code = 0;
    return 24 + 6;
}

// assoc response. the supported-rates element is mandatory (mac80211 aborts
// with "no SuppRates element in AssocResp" without it); a protected BSS also
// carries the AP's RSN element, which cfg80211 caches for the handshake.
static int build_assoc_resp(u8 *out, const u8 *ap_mac, const u8 *sta, u16 capab,
                            const u8 *rsn, int rsn_len)
{
    struct ieee80211_mgmt *m = (struct ieee80211_mgmt *)out;
    memset(out, 0, 24 + 6 + 6 + 64);
    m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_RESP);
    memcpy(m->da, sta, 6);
    memcpy(m->sa, ap_mac, 6);
    memcpy(m->bssid, ap_mac, 6);
    m->u.assoc_resp.capab_info = cpu_to_le16(capab);
    m->u.assoc_resp.status_code = 0;
    m->u.assoc_resp.aid = cpu_to_le16(1);
    u8 *p = m->u.assoc_resp.variable;
    *p++ = WLAN_EID_SUPP_RATES; *p++ = 4;
    *p++ = 0x82; *p++ = 0x84; *p++ = 0x8b; *p++ = 0x96;
    if (rsn && rsn_len > 0) {
        memcpy(p, rsn, (size_t)rsn_len);
        p += rsn_len;
    }
    return 24 + 6 + 6 + (int)(p - m->u.assoc_resp.variable);
}

// Drain captured frames and answer them on the AP vif they arrived on. Runs on
// the main thread, where a blocking genl dispatch (which takes the wiphy mutex)
// is safe. rsn != NULL makes this a WPA2 hostapd: the assoc response then
// repeats the RSN element, which the station caches for the handshake.
static void hostapd_poll(void)
{
    while (g_mh_tail != g_mh_head) {
        int t = g_mh_tail % MH_MAX;
        u8 *f = g_mh_q[t].buf;
        int flen = g_mh_q[t].len;
        int ap_if = g_mh_q[t].ap_if;
        g_mh_tail++;
        if (flen < 24 || ap_if < 0)
            continue;
        struct ieee80211_mgmt *m = (struct ieee80211_mgmt *)f;
        u16 fc = le16_to_cpu(m->frame_control);
        u16 stype = fc & IEEE80211_FCTL_STYPE;
        const u8 *sta = m->sa;
        const u8 *ap_mac = m->bssid;
        const u8 *rsn = (ap_if == g_wpa_ap_if) ? g_rsn_ie : NULL;
        int rsn_len = rsn ? g_rsn_ie_len : 0;
        u8 out[160];
        if (stype == IEEE80211_STYPE_AUTH) {
            u16 txn = le16_to_cpu(m->u.auth.auth_transaction);
            if (txn != 1)
                continue;
            if (g_ap_noauth > 0) {       // three tries make one join
                static int tries;
                if (++tries % 3 == 0) g_ap_noauth--;
                continue;
            }
            int n = build_auth_resp(out, ap_mac, sta);
            int rc = wl_tx_mgmt(ap_if, out, n);
            lx_log("[kld-hwsim] hostapd auth resp -> ");
            if (rc < 0) lx_log("-");
            lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
            lx_log("\n");
        } else if (stype == IEEE80211_STYPE_ASSOC_REQ) {
            u16 capab = le16_to_cpu(m->u.assoc_req.capab_info);
            if (g_ap_full > 0) {
                g_ap_full--;
                int fn = build_assoc_resp(out, ap_mac, sta, capab, rsn, rsn_len);
                ((struct ieee80211_mgmt *)out)->u.assoc_resp.status_code = cpu_to_le16(17);
                wl_tx_mgmt(ap_if, out, fn);
                lx_log("[kld-hwsim] svc AP is full\n");
                continue;
            }
            int src = wl_add_station(ap_if, sta, 1, capab);
            if (src && src != -EEXIST) {
                lx_log("[kld-hwsim] hostapd add_station rc=");
                lx_log_u((unsigned long)(src < 0 ? -src : src));
                lx_log("\n");
            }
            int n = build_assoc_resp(out, ap_mac, sta, capab, rsn, rsn_len);
            int rc = wl_tx_mgmt(ap_if, out, n);
            lx_log("[kld-hwsim] hostapd assoc resp -> ");
            if (rc < 0) lx_log("-");
            lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
            lx_log("\n");
            if (rc >= 0) {
                memcpy(g_svc_sta_mac, sta, 6);
                g_svc_assoc_seq++;
                if (ap_if == g_wpa_ap_if)
                    g_wpa_assoc_seq++;
            }
        }
    }
}

// an ARP request from the station goes through mac80211 and hwsim to ap0, where
// the tap records it. this is the real wifi data path.
static void build_arp_req(u8 *out, const u8 *src_mac, const u8 *dst_mac, u32 src_ip, u32 dst_ip)
{
    memset(out, 0, 42);
    memcpy(out, dst_mac, 6);              // eth dst
    memcpy(out + 6, src_mac, 6);          // eth src
    out[12] = 0x08; out[13] = 0x06;       // ETH_P_ARP
    out[14] = 0x00; out[15] = 0x01;       // htype: ethernet
    out[16] = 0x08; out[17] = 0x00;       // ptype: IPv4
    out[18] = 6;                          // hlen
    out[19] = 4;                          // plen
    out[20] = 0x00; out[21] = 0x01;       // op: request
    memcpy(out + 22, src_mac, 6);         // sender mac
    memcpy(out + 28, &src_ip, 4);         // sender ip
    memset(out + 32, 0, 6);               // target mac: unknown
    memcpy(out + 38, &dst_ip, 4);         // target ip
}

static volatile int g_data_seen;
static u8 g_data_frame[128];
static volatile int g_data_len;
static u8 g_data_req[42];

// One receive tap per end of the link. It runs in the RX softirq (hwsim's
// tasklet thread), so it never blocks: it only copies ethertype 0x888E (EAPOL)
// payloads and ARP frames for the main thread, which does all the crypto and
// the nl80211 work.
static u8 g_ap_eapol[512];
static volatile int g_ap_eapol_len, g_ap_eapol_ready;
static u8 g_sta_eapol[512];
static volatile int g_sta_eapol_len, g_sta_eapol_ready;

static void arp_record(const unsigned char *data, unsigned int len)
{
    if (len < 42 || !(data[12] == 0x08 && data[13] == 0x06))   // ETH_P_ARP
        return;
    if (len > sizeof(g_data_frame))
        len = sizeof(g_data_frame);
    memcpy(g_data_frame, data, len);
    g_data_len = (int)len;
    g_data_seen = 1;
}

static void eapol_capture(u8 *dst, volatile int *dst_len, volatile int *ready,
                          const unsigned char *data, unsigned int len)
{
    if (*ready || len < 14 + 4)
        return;
    if (!(data[12] == 0x88 && data[13] == 0x8e))    // ETH_P_PAE
        return;
    if ((int)(len - 14) > 512)
        return;
    memcpy(dst, data + 14, len - 14);
    *dst_len = (int)(len - 14);
    *ready = 1;
}

static void ap_tap(const unsigned char *data, unsigned int len)
{
    arp_record(data, len);
    eapol_capture(g_ap_eapol, &g_ap_eapol_len, &g_ap_eapol_ready, data, len);
}

static void sta_tap(const unsigned char *data, unsigned int len)
{
    arp_record(data, len);
    eapol_capture(g_sta_eapol, &g_sta_eapol_len, &g_sta_eapol_ready, data, len);
}

// hwsim-wpa2: the 4-way handshake with both ends in this container. The station side is Kurono's own
// supplicant (wifi/wpa_psk.c), the same code the iwlwifi family runs against a real AP. The AP side is
// a small authenticator here. It supplies the ANonce, derives its own PTK, answers 1/4 with 3/4, wraps
// the GTK and repeats the RSN element, as clause 12.7.6 requires.
#define WPA_KCK 16
#define WPA_KEK 16
#define WPA_TK  16

// EAPOL-Key offsets inside a received EAPOL payload (no ethernet header).
#define EAPOL_MIC_OFF   (4 + 77)
#define EAPOL_KD_OFF    (4 + 95)
#define EAPOL_KD_LENOFF (4 + 93)

static u8 g_wpa_ap_mac[6];
static u8 g_wpa_sta_mac[6];
static int g_wpa_sta_if = -1;

// the AP's RSN element: version 1, group CCMP, 1 pairwise CCMP, 1 akm PSK,
// no RSN capabilities. the station's supplicant parses exactly this and picks
// akm 2 + CCMP, so both sides agree on the handshake.
static void build_ap_rsn(void)
{
    u8 *p = g_rsn_ie;
    p[0] = 0x30; p[1] = 20;                 // eid, len
    p[2] = 1; p[3] = 0;                     // version 1
    p[4] = 0x00; p[5] = 0x0f; p[6] = 0xac; p[7] = AP_GROUP;
    p[8] = 1; p[9] = 0;                     // 1 pairwise
    p[10] = 0x00; p[11] = 0x0f; p[12] = 0xac; p[13] = 4;
    p[14] = 1; p[15] = 0;                   // 1 akm
    p[16] = 0x00; p[17] = 0x0f; p[18] = 0xac; p[19] = 2;  // PSK
    p[20] = 0; p[21] = 0;                   // rsn caps
    g_rsn_ie_len = 22;
}

// the AP authenticator's per-handshake state.
static u8 g_anonce[32], g_snonce[32];
static u8 g_ap_ptk[48];
static u8 g_ap_gtk[AP_GTK_LEN];
static u8 g_ap_replay[8];
static u8 g_pmk[32];

// transmit one EAPOL-Key frame from the WPA2 AP to the station as an Ethernet
// frame with ethertype 0x888e on the AP netdev. this is a unicast data frame
// to an associated station, so mac80211 encrypts it with the pairwise key once
// 1/4 established it (control_port_no_encrypt is left false).
static int ap_tx_eapol(const u8 *eapol, int len)
{
    u8 frame[64 + 256];
    if (len + 14 > (int)sizeof(frame))
        return -EMSGSIZE;
    memcpy(frame, g_wpa_sta_mac, 6);
    memcpy(frame + 6, g_wpa_ap_mac, 6);
    frame[12] = 0x88; frame[13] = 0x8e;
    memcpy(frame + 14, eapol, (size_t)len);
    return lx_net_send_name("wpa0", frame, len + 14);
}

// a 95+ byte EAPOL-Key payload: header, key info, replay, nonce, key data.
static int ap_build_eapol(u8 *out, u16 key_info, const u8 *nonce,
                          const u8 *key_data, int kd_len)
{
    int total = 4 + 95 + kd_len;
    memset(out, 0, (size_t)total);
    out[0] = 2; out[1] = 3;                       // EAPOL v2, type key
    out[2] = (u8)((total - 4) >> 8); out[3] = (u8)(total - 4);
    out[4] = 2;                                   // rsn descriptor
    out[5] = (u8)(key_info >> 8); out[6] = (u8)key_info;
    out[7] = 0; out[8] = 0;                       // key length
    memcpy(out + 9, g_ap_replay, 8);
    if (nonce)
        memcpy(out + 17, nonce, 32);
    out[EAPOL_KD_LENOFF] = (u8)(kd_len >> 8);
    out[EAPOL_KD_LENOFF + 1] = (u8)kd_len;
    if (kd_len)
        memcpy(out + EAPOL_KD_OFF, key_data, (size_t)kd_len);
    return total;
}

// 1/4: ANonce, pairwise, ack, no mic. derives the PMK from the passphrase and
// the WPA2 SSID, exactly as the station's supplicant does.
static int g_ap_same_nonce;
static int ap_send_1of4(void)
{
    if (wpa_crypto_pbkdf2_sha1((const u8 *)HWSIM_PSK, (unsigned int)strlen(HWSIM_PSK),
                               (const u8 *)HWSIM_SSID2, sizeof(HWSIM_SSID2) - 1,
                               4096, g_pmk, 32))
        return -EINVAL;
    if (!g_ap_same_nonce) {
        wpa_crypto_random_bytes(g_anonce, 32);
        g_ap_replay[7] = 0;
    }
    g_ap_replay[7]++;
    u8 eapol[128];
    int n = ap_build_eapol(eapol, 0x0002 | 0x0008 | 0x0080, g_anonce, NULL, 0);
    return ap_tx_eapol(eapol, n);
}

// 3/4: ANonce, pairwise, install, mic, secure, encrypted RSN IE + GTK KDE.
// the key data is AES-wrapped with KEK (KCK||KEK), as clause 12.7.2 requires.
//
static int ap_send_3of4(void)
{
    u8 kd[160], wrapped[192];
    // key data = RSN element || GTK KDE, then 0xdd padding to a multiple of 8
    // (clause 12.7.5.7): the padding trails the whole field, never splits the
    // two elements, or the supplicant's KDE walk loses the GTK.
    memcpy(kd, g_rsn_ie, (size_t)g_rsn_ie_len);
    int kdl = g_rsn_ie_len;
    u8 *kde = kd + kdl;
    kde[0] = 0xdd; kde[1] = 6 + AP_GTK_LEN;
    kde[2] = 0x00; kde[3] = 0x0f; kde[4] = 0xac; kde[5] = 1;
    kde[6] = 0x01; kde[7] = 0x00;                 // key id 1, tx bit clear
    wpa_crypto_random_bytes(g_ap_gtk, AP_GTK_LEN);
    memcpy(kde + 8, g_ap_gtk, AP_GTK_LEN);
    kdl += 2 + 6 + AP_GTK_LEN;
    while (kdl & 7)
        kd[kdl++] = 0xdd;
    if (wpa_crypto_aes_wrap(g_ap_ptk + WPA_KCK, kd, (unsigned int)kdl, wrapped))
        return -EINVAL;
    g_ap_replay[7]++;
    u8 eapol[320];
    // 3/4 carries ACK as well (pairwise|ack|mic|install|secure|enc).
    int n = ap_build_eapol(eapol, 0x0002 | 0x0008 | 0x0080 | 0x0040 | 0x0100 |
                                   0x0200 | 0x1000,
                           g_anonce, wrapped, kdl + 8);
    // MIC over 3/4 with KCK: the supplicant verifies this before it commits.
    u8 mic[16];
    if (wpa_psk_calc_mic(g_ap_ptk, eapol, (unsigned int)n, 2, mic))
        return -EINVAL;
    memcpy(eapol + EAPOL_MIC_OFF, mic, 16);
    return ap_tx_eapol(eapol, n);
}

// the station's supplicant ops. tx_eapol sends 2/4 and 4/4 out sta0; set_key
// issues the real nl80211 NEW_KEY + SET_STATION(authorized) on the station vif,
// exactly as wifi_ctl.c does for the iwlwifi family.
static volatile int g_wpa_done, g_wpa_status;

static int wl_new_key(int ifindex, const u8 *mac, u8 key_idx, u32 ktype,
                      const u8 *key, int key_len, const u8 *seq, int seq_len);

static int sta_tx_eapol(void *priv, const u8 *frame, unsigned int len)
{
    (void)priv;
    u8 eth[64 + 256];
    if (len + 14 > sizeof(eth))
        return -EMSGSIZE;
    memcpy(eth, g_wpa_ap_mac, 6);                 // to the AP
    memcpy(eth + 6, g_wpa_sta_mac, 6);
    eth[12] = 0x88; eth[13] = 0x8e;
    memcpy(eth + 14, frame, len);
    return lx_net_send_name("wpa_sta0", eth, len + 14);
}

static int sta_set_key(void *priv, enum wpa_psk_key_type type,
                       unsigned int key_idx, const u8 *key, unsigned int key_len,
                       const u8 *rsc, unsigned int rsc_len, u8 tx)
{
    (void)priv;
    (void)tx;
    u32 ktype = (type == WPA_PSK_KEY_PAIRWISE) ? 1 : 0;
    return wl_new_key(g_wpa_sta_if, g_wpa_ap_mac, (u8)key_idx, ktype, key,
                      (int)key_len, rsc, (int)rsc_len);
}

static void sta_done(void *priv, enum wpa_psk_status status)
{
    (void)priv;
    g_wpa_done = 1;
    g_wpa_status = (int)status;
}

static struct wpa_psk_ctx g_wpa;

// the supplicant's own key install on the station, plus the AUTHORIZED flag on
// the AP station entry that lets Class-3 data flow.
static int wl_new_key(int ifindex, const u8 *mac, u8 key_idx, u32 ktype,
                      const u8 *key, int key_len, const u8 *seq, int seq_len)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_NEW_KEY, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    u32 ccmp = 0x000fac04;
    nla_put(s, NL80211_ATTR_KEY_DATA, key_len, key);
    nla_put_u32(s, NL80211_ATTR_KEY_CIPHER, ccmp);
    nla_put_u8(s, NL80211_ATTR_KEY_IDX, key_idx);
    nla_put_u32(s, NL80211_ATTR_KEY_TYPE, ktype);
    if (mac)
        nla_put(s, NL80211_ATTR_MAC, 6, mac);
    if (seq && seq_len)
        nla_put(s, NL80211_ATTR_KEY_SEQ, seq_len, seq);
    if (ktype == 0)
        nla_put_flag(s, NL80211_ATTR_KEY_DEFAULT);
    wl_req_close(s);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

// NL80211_CMD_GET_SCAN dump: count BSS entries and record the first SSID match.
static int g_bss_count;
static char g_found_ssid[33];
static u8 g_found_bssid[6];
static int g_found_freq;
// the SSID a scan is looking for: with a second (WPA2) BSS on the air, the
// first matching BSS is recorded rather than whichever dumps last.
static const char *g_want_ssid;
// when a roam scans for a second AP that beacons the SAME SSID, skip this BSSID
// (the one we are already on) so the recorded match is the other BSS.
static const u8 *g_avoid_bssid;
static void wl_bss_reply(struct sk_buff *skb, struct nlmsghdr *nlh)
{
    (void)skb;
    int len = nlmsg_attrlen(nlh, GENL_HDRLEN);
    struct nlattr *a = (struct nlattr *)nlmsg_attrdata(nlh, GENL_HDRLEN);
    while (nla_ok(a, len)) {
        if (nla_type(a) == NL80211_ATTR_BSS) {
            int blen = nla_len(a);
            struct nlattr *b = (struct nlattr *)nla_data(a);
            const u8 *ies = NULL;
            int ie_len = 0;
            const u8 *bssid = NULL;
            int freq = 0;
            while (nla_ok(b, blen)) {
                switch (nla_type(b)) {
                case NL80211_BSS_INFORMATION_ELEMENTS:
                    ies = nla_data(b);
                    ie_len = nla_len(b);
                    break;
                case NL80211_BSS_BSSID:
                    if (nla_len(b) >= 6)
                        bssid = nla_data(b);
                    break;
                case NL80211_BSS_FREQUENCY:
                    freq = (int)nla_get_u32(b);
                    break;
                default:
                    break;
                }
                b = nla_next(b, &blen);
            }
            g_bss_count++;
            // walk the IEs for element 0 (SSID)
            char ssid[33] = "";
            const u8 *p = ies;
            int rem = ie_len;
            while (p && rem >= 2) {
                int l = p[1];
                if (l + 2 > rem)
                    break;
                if (p[0] == 0 && l > 0 && l <= 32) {
                    memcpy(ssid, p + 2, (size_t)l);
                    ssid[l] = 0;
                }
                p += l + 2;
                rem -= l + 2;
            }
            // record only the BSS we asked for; a later unrelated BSS must not
            // overwrite its address. count every BSS regardless. a roam skips
            // the BSS it is already on (g_avoid_bssid).
            bool avoided = bssid && g_avoid_bssid &&
                           !memcmp(bssid, g_avoid_bssid, 6);
            if (bssid && !avoided &&
                (!g_want_ssid || !strcmp(ssid, g_want_ssid))) {
                memcpy(g_found_bssid, bssid, 6);
                g_found_freq = freq;
                memcpy(g_found_ssid, ssid, sizeof(g_found_ssid));
            }
        }
        a = nla_next(a, &len);
    }
}

int kld_family_init(void)
{
    int rc;
    rc = run_one("cfg80211", kld_init_core);
    if (rc < 0)
        return rc;
    rc = run_one("mac80211", kld_init_main);
    if (rc < 0)
        return rc;
    // hwsim is a platform driver: its module_init registers with the platform
    // bus and creates the radios itself (no device to take from the kernel).
    rc = run_one("mac80211_hwsim", kld_init_mac80211_hwsim);
    if (rc < 0)
        return rc;
    return 0;
}

// TRIGGER_SCAN on a station vif, then poll GET_SCAN until the wanted BSS shows
// up (the AP beacons are transmitted by a work item on the medium). returns 1
// when a BSS whose SSID is wt appears, with its address in bssid. avoid, when
// non-NULL, is a BSSID to skip (a roam wants the OTHER BSS of the same SSID).
//
static int scan_for_ex(int ifindex, const char *wt, const u8 *avoid, u8 bssid[6])
{
    g_want_ssid = wt;
    g_avoid_bssid = avoid;
    int src = wl_doit(NL80211_CMD_TRIGGER_SCAN, ifindex, -1);
    lx_log("[kld-hwsim] scan TRIGGER -> ");
    if (src < 0) lx_log("-");
    lx_log_u((unsigned long)(src < 0 ? -src : src));
    lx_log("\n");
    for (int i = 0; i < 30; i++) {
        msleep(100);
        struct sk_buff *q = wl_req_open(NL80211_CMD_GET_SCAN, ifindex, -1, true);
        if (!q)
            break;
        wl_req_close(q);
        g_bss_count = 0;
        g_found_ssid[0] = 0;
        lx_genl_dump("nl80211", q, wl_bss_reply);
        kfree_skb(q);
        if (g_found_ssid[0] && !strcmp(g_found_ssid, wt))
            break;
    }
    g_avoid_bssid = NULL;
    lx_log("[kld-hwsim] scan bss=");
    lx_log_u((unsigned long)g_bss_count);
    lx_log(" ssid=");
    lx_log(g_found_ssid[0] ? g_found_ssid : "?");
    lx_log("\n");
    bool found = g_found_ssid[0] && !strcmp(g_found_ssid, wt);
    if (found)
        memcpy(bssid, g_found_bssid, 6);
    return found;
}

static int scan_for(int ifindex, const char *wt, u8 bssid[6])
{
    return scan_for_ex(ifindex, wt, NULL, bssid);
}

// register to receive the AP's AUTH and ASSOC_REQ management frames, as hostapd
// does; wl_ap_mgmt_event queues them and hostapd_poll answers them.
static void hostapd_register(int ap_if)
{
    g_mh_if = ap_if;
    lx_genl_listen_portid(MH_PORTID, wl_ap_mgmt_event);
    u8 zero2[2] = { 0, 0 };
    int r1 = wl_register_frame(ap_if, IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH,
                               zero2, 2);
    int r2 = wl_register_frame(ap_if, IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_REQ,
                               NULL, 0);
    lx_log("[kld-hwsim] register auth/assoc on ");
    lx_log_u((unsigned long)ap_if);
    lx_log(" -> ");
    if (r1 < 0) lx_log("-"); lx_log_u((unsigned long)(r1 < 0 ? -r1 : r1));
    lx_log("/");
    if (r2 < 0) lx_log("-"); lx_log_u((unsigned long)(r2 < 0 ? -r2 : r2));
    lx_log("\n");
}

// run one WPA2 association + 4-way handshake on the station vif (wpa_sta0)
// against the WPA2 AP (wpa0, ifindex wpa_ap_if, address ap_mac). answer_ap
// services the mini-hostapd while CONNECT and the handshake are in flight.
// returns 1 when the supplicant reported OK (a verified 3/4 installed the TK).
//
static int wpa2_connect(int wpa_sta_if, int wpa_ap_if, const u8 *ap_mac)
{
    const u8 *bssid = ap_mac;
    lx_net_tap("wpa0", ap_tap);
    lx_net_tap("wpa_sta0", sta_tap);
    hostapd_register(wpa_ap_if);

    // build the supplicant from the same RSN element the beacon carries; its
    // own association IE is what the station sends, and it picks akm 2 + CCMP.
    struct wpa_psk_cfg cfg;
    struct wpa_psk_ops ops;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ssid = (const u8 *)HWSIM_SSID2;
    cfg.ssid_len = (unsigned int)sizeof(HWSIM_SSID2) - 1;
    cfg.passphrase = HWSIM_PSK;
    cfg.passphrase_len = (unsigned int)strlen(HWSIM_PSK);
    memcpy(cfg.own_mac, g_wpa_sta_mac, 6);
    memcpy(cfg.bssid, ap_mac, 6);
    cfg.rsn_ie = g_rsn_ie;
    cfg.rsn_ie_len = (unsigned int)g_rsn_ie_len;
    memset(&ops, 0, sizeof(ops));
    ops.tx_eapol = sta_tx_eapol;
    ops.set_key = sta_set_key;
    ops.done = sta_done;
    memset(&g_wpa, 0, sizeof(g_wpa));
    int irc = wpa_psk_init(&g_wpa, &cfg, &ops);
    lx_log("[kld-hwsim] wpa2 supplicant init -> ");
    if (irc < 0) lx_log("-");
    lx_log_u((unsigned long)(irc < 0 ? -irc : irc));
    lx_log("\n");
    if (irc) {
        wpa_psk_deinit(&g_wpa);
        lx_net_tap("wpa0", NULL);
        lx_net_tap("wpa_sta0", NULL);
        return 0;
    }

    g_wpa_done = 0;
    g_wpa_status = -1;
    g_ap_eapol_ready = 0;
    g_sta_eapol_ready = 0;
    g_assoc_event = 0;
    g_assoc_status = 0;
    g_wpa_sta_if = wpa_sta_if;
    int arc = wl_connect(wpa_sta_if, HWSIM_SSID2, bssid, true,
                         g_wpa.assoc_ie, (int)g_wpa.assoc_ie_len);
    lx_log("[kld-hwsim] wpa2 connect -> ");
    if (arc < 0) lx_log("-");
    lx_log_u((unsigned long)(arc < 0 ? -arc : arc));
    lx_log("\n");

    // pump both ends until the supplicant is done or ~10 s pass. the AP's
    // authenticator is a small state machine: 1/4 once the station is
    // associated, 3/4 after it answers 2/4.
    int sent1of4 = 0;
    for (int i = 0; i < 500 && !g_wpa_done; i++) {
        hostapd_poll();
        // once associated, the AP sends 1/4 (the authenticator's first move).
        if (!sent1of4 && g_assoc_event && g_assoc_status == 0) {
            int r = ap_send_1of4();
            lx_log("[kld-hwsim] wpa2 AP 1/4 send=");
            lx_log_u((unsigned long)(r < 0 ? -r : r));
            lx_log("\n");
            sent1of4 = 1;
        }
        // the station's 2/4 arrived on the AP netdev: derive the PTK from its
        // SNonce, then answer 3/4.
        if (g_ap_eapol_ready) {
            g_ap_eapol_ready = 0;
            int kd_len = g_ap_eapol[EAPOL_KD_LENOFF] << 8 | g_ap_eapol[EAPOL_KD_LENOFF + 1];
            u16 ki = (u16)(g_ap_eapol[5] << 8 | g_ap_eapol[6]);
            bool is2of4 = (ki & 0x0008) && !(ki & 0x0080) && (ki & 0x0100) &&
                          (kd_len > 0);   // 2/4 carries the assoc IE
            if (is2of4) {
                memcpy(g_snonce, g_ap_eapol + 17, 32);
                if (wpa_psk_derive_ptk(g_pmk, ap_mac, g_wpa_sta_mac,
                                       g_anonce, g_snonce, 2, g_ap_ptk) == 0) {
                    int r = ap_send_3of4();
                    lx_log("[kld-hwsim] wpa2 AP 3/4 send=");
                    lx_log_u((unsigned long)(r < 0 ? -r : r));
                    lx_log("\n");
                }
            }
        }
        // a frame only reached the station from the AP once the medium carried
        // it; feed it to the station's supplicant (2/4 or 3/4).
        if (g_sta_eapol_ready) {
            g_sta_eapol_ready = 0;
            wpa_psk_rx_eapol(&g_wpa, g_sta_eapol, (unsigned int)g_sta_eapol_len);
        }
        msleep(10);
    }

    struct wpa_psk_stats st;
    wpa_psk_get_stats(&g_wpa, &st);
    lx_log("[kld-hwsim] wpa2 done=");
    lx_log_u((unsigned long)g_wpa_done);
    lx_log(" status=");
    lx_log_u((unsigned long)g_wpa_status);
    lx_log(" state=");
    lx_log_u((unsigned long)wpa_psk_state(&g_wpa));
    lx_log(" rx="); lx_log_u(st.rx_total);
    lx_log(" badmic="); lx_log_u(st.bad_mic);
    lx_log(" replay="); lx_log_u(st.replay);
    lx_log(" malformed="); lx_log_u(st.malformed);
    lx_log(" unexpected="); lx_log_u(st.unexpected);
    lx_log(" rsn="); lx_log_u(st.rsn_missing + st.rsn_mismatch);
    lx_log(" gtk="); lx_log_u(st.gtk_missing);
    lx_log("\n");
    int ok = g_wpa_done && g_wpa_status == WPA_PSK_STATUS_OK &&
             wpa_psk_state(&g_wpa) == WPA_PSK_STATE_COMPLETED;
    wpa_psk_deinit(&g_wpa);
    lx_net_tap("wpa0", NULL);
    lx_net_tap("wpa_sta0", NULL);
    return ok;
}

// hwsim-deauth / reconnect / roam / rounds
// The AP's mac80211 has already authenticated+associated this station (the
// mini-hostapd's NEW_STATION set both flags), so a plain auth/assoc exchange
// completes without re-answering: only the open AP is tested here, no 4-way.
// hostapd_poll() services any AUTH/ASSOC_REQ the station sends anyway.

// NL80211_CMD_DISCONNECT on a station vif: sends a deauth and clears the mlme
// state. waits (bounded) for the DISCONNECT event so the caller knows the link
// is really gone before it reconnects. returns 1 when the event arrived.
static int wl_disconnect(int ifindex)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_DISCONNECT, ifindex, -1, false);
    if (!s)
        return 0;
    wl_req_close(s);
    lx_genl_set_reply_cb(NULL);
    g_disconnect_event = 0;
    lx_genl_doit("nl80211", s);
    kfree_skb(s);
    for (int i = 0; i < 100 && !g_disconnect_event; i++) {
        hostapd_poll();
        msleep(10);
    }
    return g_disconnect_event;
}

// NL80211_CMD_DEL_STATION on the AP vif for a client mac: the AP-side deauth.
// with no station entry mac80211 sends a deauth to the client, which is the
// reverse of the connection teardown (AP kicks the station, not the reverse).
static int wl_del_station(int ifindex, const u8 *mac)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_DEL_STATION, ifindex, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put(s, NL80211_ATTR_MAC, 6, mac);
    wl_req_close(s);
    lx_genl_set_reply_cb(NULL);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

// open-associate the already-registered station vif to the open AP, pumping
// the mini-hostapd until the mlme CONNECT event lands. returns 1 on status 0.
static int open_connect(int sta_if, const char *ssid, const u8 *bssid)
{
    hostapd_poll();                 // drain anything stale first
    g_assoc_event = 0;
    g_assoc_status = 0;
    int arc = wl_connect(sta_if, ssid, bssid, false, NULL, 0);
    for (int i = 0; i < 200 && !g_assoc_event; i++) {
        hostapd_poll();
        msleep(10);
    }
    return arc == 0 && g_assoc_event && g_assoc_status == 0;
}

// this is the desktop's wi-fi path on a simulated radio (argv svc, kurono.kldtest=hwsimsvc).
// radio A carries ap0 and wpa0, and radio B's wlan1 is driven by the picker a
// kurono.kld=iwlwifi boot runs.
void lx_wifi_service_start(const char *ifname, int bridge);

// these are what the picker's tests ask of the simulated router: 1 sends the
// client away, 2 renews the key, 3 hides, 4 changes channel and 5 is slow. 6, 7
// and 8 set refused joins.
static volatile int g_ap_ask, g_ap_late, g_ap_mute;
int lx_hwsim_ap_ask(int what)
{
    int n = what >> 8;
    switch (what & 0xff) {
    case 5: g_ap_late = 1; break;
    case 6: g_ap_full = n; break;
    case 7: g_ap_mute = n; break;
    case 8: g_ap_noauth = n; break;
    default: g_ap_ask = what;
    }
    return 0;
}

static int g_ap_freq = HWSIM_FREQ;
static void ap_air(int on)
{
    if (!on) {
        int ifs[2] = { g_ap_if, g_wpa_ap_if };
        for (int i = 0; i < 2; i++) {
            struct sk_buff *s = wl_req_open(NL80211_CMD_STOP_AP, ifs[i], -1, false);
            if (!s) continue;
            wl_req_close(s);
            lx_genl_set_reply_cb(NULL);
            lx_genl_doit("nl80211", s);
            kfree_skb(s);
        }
    } else {
        wl_start_ap(g_ap_if, g_ap_freq, false, HWSIM_SSID, g_ap_mac, NULL, 0);
        wl_start_ap(g_wpa_ap_if, g_ap_freq, true, HWSIM_SSID2, g_wpa_ap_mac, g_rsn_ie, g_rsn_ie_len);
    }
    lx_log("[kld-hwsim] svc AP ");
    lx_log(on ? "on the air, freq=" : "off the air, freq=");
    lx_log_u((unsigned long)g_ap_freq);
    lx_log("\n");
}

// mac80211's router side only forgets the client; the deauth frame is hostapd's work.
static void ap_send_away(int ifindex, const u8 *ap, const u8 *sta, u8 reason)
{
    u8 f[26];
    memset(f, 0, sizeof(f));
    f[0] = 0xc0;                 // management, deauthentication
    memcpy(f + 4, sta, 6);
    memcpy(f + 10, ap, 6);
    memcpy(f + 16, ap, 6);
    f[24] = reason;
    wl_tx_mgmt(ifindex, f, sizeof(f));
    msleep(20);
    wl_del_station(ifindex, sta);
}

// the client's pairwise key on the router's side, so that what the client encrypts is read.
static int ap_install_ptk(void)
{
    struct sk_buff *s = wl_req_open(NL80211_CMD_NEW_KEY, g_wpa_ap_if, -1, false);
    if (!s)
        return -ENOMEM;
    nla_put(s, NL80211_ATTR_KEY_DATA, WPA_TK, g_ap_ptk + WPA_KCK + WPA_KEK);
    nla_put_u32(s, NL80211_ATTR_KEY_CIPHER, 0x000fac04);
    nla_put_u8(s, NL80211_ATTR_KEY_IDX, 0);
    nla_put_u32(s, NL80211_ATTR_KEY_TYPE, 1);
    nla_put(s, NL80211_ATTR_MAC, 6, g_wpa_sta_mac);
    wl_req_close(s);
    lx_genl_set_reply_cb(NULL);
    int rc = lx_genl_doit("nl80211", s);
    kfree_skb(s);
    return rc;
}

static int ap_send_group(void)
{
    u8 kd[16 + AP_GTK_LEN], wrapped[24 + AP_GTK_LEN], mic[16];
    kd[0] = 0xdd; kd[1] = 6 + AP_GTK_LEN;
    kd[2] = 0x00; kd[3] = 0x0f; kd[4] = 0xac; kd[5] = 1;
    kd[6] = 0x02; kd[7] = 0x00;                   // key id 2
    memcpy(kd + 8, g_ap_gtk, AP_GTK_LEN);
    memset(kd + 8 + AP_GTK_LEN, 0, 8);
    kd[8 + AP_GTK_LEN] = 0xdd;
    if (wpa_crypto_aes_wrap(g_ap_ptk + WPA_KCK, kd, sizeof(kd), wrapped))
        return -EINVAL;
    g_ap_replay[7]++;
    u8 eapol[320];
    // group 1/2: ack, mic, secure, encrypted key data, no pairwise bit
    int n = ap_build_eapol(eapol, 0x0002 | 0x0080 | 0x0100 | 0x0200 | 0x1000,
                           NULL, wrapped, sizeof(kd) + 8);
    if (wpa_psk_calc_mic(g_ap_ptk, eapol, (unsigned int)n, 2, mic))
        return -EINVAL;
    memcpy(eapol + EAPOL_MIC_OFF, mic, 16);
    return ap_tx_eapol(eapol, n);
}

static void ap_renew_group(void)
{
    int krc = ap_install_ptk();
    wpa_crypto_random_bytes(g_ap_gtk, AP_GTK_LEN);
    for (int round = 0; round < 4; round++) {
        g_ap_eapol_ready = 0;
        int rc = ap_send_group();
        lx_log("[kld-hwsim] svc AP group key message rc=");
        lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
        lx_log(" key rc=");
        lx_log_u((unsigned long)(krc < 0 ? -krc : krc));
        lx_log("\n");
        for (int i = 0; i < 100; i++) {
            hostapd_poll();
            if (g_ap_eapol_ready) {
                u8 f[512], mic[16], got[16];
                int n = g_ap_eapol_len > (int)sizeof(f) ? (int)sizeof(f) : g_ap_eapol_len;
                memcpy(f, g_ap_eapol, (size_t)n);
                g_ap_eapol_ready = 0;
                u16 ki = (u16)(f[5] << 8 | f[6]);
                if (n >= EAPOL_KD_OFF && !(ki & 0x0008) && (ki & 0x0100)) {
                    memcpy(got, f + EAPOL_MIC_OFF, 16);
                    memset(f + EAPOL_MIC_OFF, 0, 16);
                    if (wpa_psk_calc_mic(g_ap_ptk, f, (unsigned int)n, 2, mic) == 0 && !memcmp(mic, got, 16)) {
                        lx_log("[kld-hwsim] svc AP group key: the client answered\n");
                        return;
                    }
                }
            }
            msleep(10);
        }
    }
    lx_log("[kld-hwsim] svc AP group key: no answer, the client is sent away\n");
    ap_send_away(g_wpa_ap_if, g_wpa_ap_mac, g_wpa_sta_mac, 16);
}

// the authenticator, on its own: answer auth/assoc (hostapd_poll), send 1/4
// once a station associated to wpa0, check the MIC of its 2/4 the way a real
// authenticator does (a wrong passphrase gives a different PTK, so the MIC
// fails and the frame is dropped: the station then never sees 3/4), answer a
// good 2/4 with 3/4.
static int ap_service(void *arg)
{
    (void)arg;
    int seen = 0, want_2of4 = 0;
    unsigned long long back_at = 0;
    lx_net_tap("wpa0", ap_tap);
    for (;;) {
        hostapd_poll();
        int ask = g_ap_ask & 0xff, arg = g_ap_ask >> 8;
        g_ap_ask = 0;
        if (ask == 3) {
            ap_air(0);
            back_at = lx_uptime_ns() + (unsigned long long)arg * 1000000000ull;
        } else if (ask == 4) {
            ap_air(0);
            g_ap_freq = g_ap_freq == HWSIM_FREQ ? 2462 : HWSIM_FREQ;
            g_ap_chan = (u8)((g_ap_freq - 2407) / 5);
            ap_air(1);
        }
        if (back_at && lx_uptime_ns() > back_at) {
            back_at = 0;
            ap_air(1);
        }
        if (ask == 1) {
            // reason 7 is the reason code a real router gave.
            ap_send_away(g_wpa_ap_if, g_wpa_ap_mac, g_svc_sta_mac, 7);
            ap_send_away(g_ap_if, g_ap_mac, g_svc_sta_mac, 7);
        } else if (ask == 2) {
            ap_renew_group();
        }
        if (g_wpa_assoc_seq != seen) {
            seen = g_wpa_assoc_seq;
            memcpy(g_wpa_sta_mac, g_svc_sta_mac, 6);
            msleep(50);          // let the station finish its half of the association
            g_ap_eapol_ready = 0;
            if (g_ap_mute > 0) {
                g_ap_mute--;
                lx_log("[kld-hwsim] svc AP keeps quiet\n");
                continue;
            }
            int r = ap_send_1of4();
            if (g_ap_late) {
                g_ap_late = 0;
                g_ap_same_nonce = 1;
                msleep(150);         // the first answer is in g_ap_eapol and stays the one that counts
                ap_send_1of4();
                g_ap_same_nonce = 0;
                msleep(150);
                lx_log("[kld-hwsim] svc AP repeated message 1\n");
            }
            lx_log("[kld-hwsim] svc AP 1/4 send=");
            lx_log_u((unsigned long)(r < 0 ? -r : r));
            lx_log("\n");
            want_2of4 = 1;
        }
        if (want_2of4 && g_ap_eapol_ready) {
            u8 f[512];
            int n = g_ap_eapol_len;
            if (n > (int)sizeof(f)) n = (int)sizeof(f);
            memcpy(f, g_ap_eapol, (size_t)n);
            g_ap_eapol_ready = 0;
            int kd_len = n > EAPOL_KD_LENOFF + 1 ?
                         (f[EAPOL_KD_LENOFF] << 8 | f[EAPOL_KD_LENOFF + 1]) : 0;
            u16 ki = (u16)(f[5] << 8 | f[6]);
            bool is2of4 = n >= EAPOL_KD_OFF && (ki & 0x0008) && !(ki & 0x0080) &&
                          (ki & 0x0100) && kd_len > 0;
            if (is2of4) {
                memcpy(g_snonce, f + 17, 32);
                u8 mic[16], got[16];
                memcpy(got, f + EAPOL_MIC_OFF, 16);
                memset(f + EAPOL_MIC_OFF, 0, 16);
                bool ok = wpa_psk_derive_ptk(g_pmk, g_wpa_ap_mac, g_wpa_sta_mac,
                                             g_anonce, g_snonce, 2, g_ap_ptk) == 0 &&
                          wpa_psk_calc_mic(g_ap_ptk, f, (unsigned int)n, 2, mic) == 0 &&
                          memcmp(mic, got, 16) == 0;
                if (!ok) {
                    lx_log("[kld-hwsim] svc AP 2/4 MIC mismatch (wrong passphrase), dropped\n");
                } else {
                    int r = ap_send_3of4();
                    lx_log("[kld-hwsim] svc AP 3/4 send=");
                    lx_log_u((unsigned long)(r < 0 ? -r : r));
                    lx_log("\n");
                }
                want_2of4 = 0;
            }
        }
        msleep(10);
    }
    return 0;
}

// test-only arp traffic from the simulated AP while the station is bridged. Same-subnet poison
// frames go to the wired gateway. They prove that the kernel drops KLD rx on the active wired link.
static int arp_service(void *arg)
{
    (void)arg;
    static const u8 fake[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    u8 arp[42];
    int sent = 0;
    for (;;) {
        if (g_svc_assoc_seq > 0 && g_svc_sta_mac[0]) {
            build_arp_req(arp, g_ap_mac, g_svc_sta_mac, 0x0a000202, 0x0a00020f);
            memcpy(arp + 22, fake, 6);
            int rc = lx_net_send_name("ap0", arp, sizeof(arp));
            if (sent < 3) {
                lx_log("[kld-hwsim] svc arp send rc=");
                if (rc < 0) lx_log("-");
                lx_log_u((unsigned long)(rc < 0 ? -rc : rc));
                lx_log("\n");
                sent++;
            }
        }
        msleep(20);
    }
    return 0;
}

static void svc_main(int bridge, int nofw, int arp)
{
    if (nofw) {
        lx_log("[kld-hwsim] svc: simulated missing firmware\n");
        lx_os_write_file_atomic("/run/kld/wifi_state", "failed\tfw\n", 10);
        lx_os_sleep_ns(200000000ull);
        lx_os_exit(0);
    }
    g_ap_if = wl_new_iface(0, "ap0", NL80211_IFTYPE_AP);
    static const u8 wpa0_want[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x22 };
    int owa = wl_new_iface_mac(0, "wpa0", NL80211_IFTYPE_AP, wpa0_want);
    if (g_ap_if <= 0 || owa <= 0 || wl_get_iface_mac(g_ap_if, g_ap_mac) != 0 ||
        wl_get_iface_mac(owa, g_wpa_ap_mac) != 0) {
        lx_log("[kld-hwsim] svc: AP vifs could not be created\n");
        lx_result_named("hwsimsvc", "FAIL the AP vifs could not be created");
        for (;;) msleep(60000);
    }
    g_wpa_ap_if = owa;
    lx_net_open_name("ap0");
    int a0 = wl_start_ap(g_ap_if, HWSIM_FREQ, false, HWSIM_SSID, g_ap_mac, NULL, 0);
    build_ap_rsn();
    lx_net_open_name("wpa0");
    int a1 = wl_start_ap(owa, HWSIM_FREQ, true, HWSIM_SSID2, g_wpa_ap_mac,
                         g_rsn_ie, g_rsn_ie_len);
    lx_log("[kld-hwsim] svc: START_AP open -> ");
    if (a0 < 0) lx_log("-");
    lx_log_u((unsigned long)(a0 < 0 ? -a0 : a0));
    lx_log(", wpa2 -> ");
    if (a1 < 0) lx_log("-");
    lx_log_u((unsigned long)(a1 < 0 ? -a1 : a1));
    lx_log("\n");
    hostapd_register(g_ap_if);
    hostapd_register(owa);
    lx_task_spawn("kld-hwsim-ap", ap_service, NULL);
    if (arp) {
        g_svc_arp = 1;
        lx_task_spawn("kld-hwsim-arp", arp_service, NULL);
    }
    // radio B's default vif is the station the picker drives. bridge=1 only
    // when the kernel stood its wired driver down or holds it in standby.
    lx_wifi_service_start("wlan1", bridge);
    lx_log("[kld-hwsim] svc: APs up, picker service started on wlan1\n");
    for (;;) msleep(60000);
}

int kld_test_main(int argc, char **argv)
{
    int rc = kld_family_init();
    if (rc < 0) {
        lx_log("[kld-hwsim] family init failed\n");
        lx_result_named("hwsim", "FAIL family init");
        for (;;) msleep(60000);
    }
    int svc = 0, bridge = 0, nofw = 0, arp = 0;
    for (int i = 1; i < argc; i++) {
        if (!argv[i]) continue;
        if (strstr(argv[i], "svc")) svc = 1;
        if (strstr(argv[i], "bridge")) bridge = 1;
        if (strstr(argv[i], "nofw")) nofw = 1;
        if (strstr(argv[i], "arp")) arp = 1;
    }
    be_strict("wlan0");
    be_strict("wlan1");
    if (svc)
        svc_main(bridge, nofw, arp);

    // the two radios are phy0 (wlan0) and phy1 (wlan1), created by the hwsim
    // module_init. phy0 becomes the AP, phy1 the station.
    step("radios", 1, NULL);

    // hwsim-ap: an AP vif on phy0, START_AP on channel 6
    g_ap_if = wl_new_iface(0, "ap0", NL80211_IFTYPE_AP);
    if (g_ap_if <= 0) {
        step("ap", 0, "NEW_INTERFACE(AP) failed");
    } else if (wl_get_iface_mac(g_ap_if, g_ap_mac) != 0) {
        step("ap", 0, "GET_INTERFACE mac failed");
    } else {
        print_mac("[kld-hwsim] ap mac ", g_ap_mac);
        // START_AP needs the vif up (nl80211's CHECK_NETDEV_UP -> -ENETDOWN).
        int orc = lx_net_open_name("ap0");
        lx_log("[kld-hwsim] ap up -> ");
        if (orc < 0) lx_log("-");
        lx_log_u((unsigned long)(orc < 0 ? -orc : orc));
        lx_log("\n");
        int arc = wl_start_ap(g_ap_if, HWSIM_FREQ, false, HWSIM_SSID,
                              g_ap_mac, NULL, 0);
        lx_log("[kld-hwsim] ap START_AP -> ");
        if (arc < 0) lx_log("-");
        lx_log_u((unsigned long)(arc < 0 ? -arc : arc));
        lx_log("\n");
        step("ap", arc == 0, "START_AP returned an error");
    }

    // hwsim-scan: a station vif on phy1 finds the AP
    g_sta_if = wl_new_iface(1, "sta0", NL80211_IFTYPE_STATION);
    if (g_ap_if <= 0 || g_sta_if <= 0) {
        step("scan", 0, "station NEW_INTERFACE failed");
    } else if (wl_get_iface_mac(g_sta_if, g_sta_mac) != 0) {
        step("scan", 0, "station GET_INTERFACE mac failed");
    } else {
        print_mac("[kld-hwsim] sta mac ", g_sta_mac);
        // bring the station interface up (mac80211 needs it up to scan).
        lx_net_open_name("sta0");
        u8 bssid[6];
        bool found = scan_for(g_sta_if, HWSIM_SSID, bssid);
        step("scan", found, "station did not see the AP's beacon");

        // hwsim-assoc: OPEN association, completed by our mini-hostapd
        // The AP's mac80211 hands AUTH and ASSOC_REQ to userspace (that is
        // hostapd's role), so this registers for both on the AP vif and
        // answers from hostapd_poll while the station's CONNECT is pending.
        //
        bool assoc_ok = false;
        if (found) {
            hostapd_register(g_ap_if);
            lx_genl_listen("nl80211", "mlme", wl_mlme_event);
            g_assoc_event = 0;
            g_assoc_status = 0;
            int arc = wl_connect(g_sta_if, HWSIM_SSID, bssid, false, NULL, 0);
            lx_log("[kld-hwsim] connect(open) -> ");
            if (arc < 0) lx_log("-");
            lx_log_u((unsigned long)(arc < 0 ? -arc : arc));
            lx_log("\n");
            // wait for the association event, answering the AP's frames.
            for (int i = 0; i < 200 && !g_assoc_event; i++) {
                hostapd_poll();
                msleep(20);
            }
            lx_log("[kld-hwsim] assoc event=");
            lx_log_u((unsigned long)g_assoc_event);
            lx_log(" status=");
            lx_log_u((unsigned long)g_assoc_status);
            lx_log(" mgmt=");
            lx_log_u((unsigned long)g_mh_seen);
            lx_log("\n");
            assoc_ok = arc == 0 && g_assoc_event && g_assoc_status == 0;
            step("assoc", assoc_ok, "open association did not complete");
        } else {
            step("assoc", 0, "scan found no BSS to associate with");
        }

        // hwsim-data: an ARP request crosses STA -> AP, reply AP -> STA
        if (assoc_ok) {
            static const u8 bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
            u8 arp[42];
            bool ok = true;

            // 1) station -> AP: an ARP request for the AP's address.
            lx_net_tap("ap0", ap_tap);
            g_data_seen = 0;
            g_data_len = 0;
            build_arp_req(arp, g_sta_mac, bcast, 0x0a000002, 0x0a000001);
            int src = lx_net_send_name("sta0", arp, sizeof(arp));
            lx_log("[kld-hwsim] data ARP req sta->ap send=");
            lx_log_u((unsigned long)(src < 0 ? -src : src));
            for (int i = 0; i < 100 && !g_data_seen; i++)
                msleep(10);
            lx_log(" tap=");
            lx_log_u((unsigned long)g_data_len);
            lx_net_tap("ap0", NULL);
            if (!(g_data_seen && g_data_len >= 42 &&
                  ((g_data_frame[20] << 8) | g_data_frame[21]) == 1)) {
                ok = false;
            } else {
                memcpy(g_data_req, g_data_frame, 42);
            }

            // 2) AP -> station: the ARP reply back over the medium, to the
            // station's unicast address (so it is a Class-3 data frame the
            // AP's mac80211 must have associated the station to send).
            if (ok) {
                lx_net_tap("sta0", sta_tap);
                g_data_seen = 0;
                g_data_len = 0;
                build_arp_req(g_data_req, g_ap_mac, g_sta_mac, 0x0a000001, 0x0a000002);
                g_data_req[20] = 0x00; g_data_req[21] = 0x02;   // op: reply
                memcpy(g_data_req + 32, g_sta_mac, 6);          // target mac
                int rrc = lx_net_send_name("ap0", g_data_req, 42);
                lx_log("[kld-hwsim] data ARP rep ap->sta send=");
                lx_log_u((unsigned long)(rrc < 0 ? -rrc : rrc));
                for (int i = 0; i < 100 && !g_data_seen; i++)
                    msleep(10);
                lx_log(" tap=");
                lx_log_u((unsigned long)g_data_len);
                lx_net_tap("sta0", NULL);
                if (!(g_data_seen && g_data_len >= 42 &&
                      ((g_data_frame[20] << 8) | g_data_frame[21]) == 2))
                    ok = false;
            }
            lx_log("\n");
            step("data", ok, "the ARP exchange did not cross both radios");
        } else {
            step("data", 0, "no association, no data path");
        }

        // a DISCONNECT sends a real deauth, and a fresh CONNECT must complete the whole
        // auth and assoc path again through the mini-hostapd.
        if (assoc_ok) {
            int d = wl_disconnect(g_sta_if);
            lx_log("[kld-hwsim] deauth event=");
            lx_log_u((unsigned long)d);
            lx_log("\n");
            step("deauth", d, "the station did not report the disconnect");

            int rc2 = open_connect(g_sta_if, HWSIM_SSID, bssid);
            lx_log("[kld-hwsim] reconnect status=");
            lx_log_u((unsigned long)g_assoc_status);
            lx_log("\n");
            step("reconnect", rc2, "the station could not reassociate");

            // ap1 is a second AP with its own BSSID on radio A, and the station on radio B
            // roams to it. it needs an explicit address because ap0 and wpa0 already use 02:00:00:00:00:00.
            static const u8 ap1_want[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x11 };
            int ap1 = wl_new_iface_mac(0, "ap1", NL80211_IFTYPE_AP, ap1_want);
            u8 ap1_mac[6];
            bool roam_ok = false;
            if (ap1 <= 0 || wl_get_iface_mac(ap1, ap1_mac) != 0) {
                step("roam", 0, "the second AP vif could not be created");
            } else {
                // REGISTER_FRAME is per netdev: ap1 must register its own
                // AUTH/ASSOC_REQ so hostapd_poll answers the roam target too.
                //
                hostapd_register(ap1);
                lx_net_open_name("ap1");
                int arc1 = wl_start_ap(ap1, HWSIM_FREQ, false, HWSIM_SSID,
                                       ap1_mac, NULL, 0);
                print_mac("[kld-hwsim] roam ap mac ", ap1_mac);
                lx_log("[kld-hwsim] roam START_AP -> ");
                if (arc1 < 0) lx_log("-");
                lx_log_u((unsigned long)(arc1 < 0 ? -arc1 : arc1));
                lx_log("\n");
                // ap1 must be answered for auth/assoc too; it is a second AP vif
                // on phy1, so the same mgmt handler services both (the frame
                // event now carries the real ifindex).
                if (arc1 == 0) {
                    // skip the BSS we are already on; both APs beacon the same
                    // SSID, so only the BSSID tells them apart.
                    u8 rbssid[6];
                    bool seen2 = scan_for_ex(g_sta_if, HWSIM_SSID, bssid, rbssid);
                    if (!seen2) {
                        step("roam", 0, "the station did not see the second AP");
                    } else {
                        // a roam leaves the current BSS and then joins the other one. an explicit
                        // disconnect first avoids mac80211's already-connected gate.
                        int left = wl_disconnect(g_sta_if);
                        roam_ok = left && open_connect(g_sta_if, HWSIM_SSID, rbssid);
                        lx_log("[kld-hwsim] roam to ");
                        print_mac("", rbssid);
                        lx_log("\n");
                        step("roam", roam_ok, left ? "the station did not move to the second AP"
                                                    : "the station did not leave the first AP");
                        // the link is now on ap1; the soak below cycles on it, so
                        // remember its BSSID for reconnects.
                        if (roam_ok)
                            memcpy(bssid, rbssid, 6);
                    }
                } else {
                    step("roam", 0, "the second START_AP failed");
                }
            }

            // this runs 200 connect and disconnect cycles and checks the live object count for
            // leaks. small slack is allowed for the scan cache, but the total must stay tight.
            if (roam_ok) {
                // settle: let the roam's scan cache age out so both loop passes
                // start from the same steady state.
                for (int i = 0; i < 20; i++) {
                    hostapd_poll();
                    msleep(10);
                }
                long base = lx_mem_live_allocs();
                int round_ok = 1, cycles = 0;
                for (int i = 0; i < 200 && round_ok; i++) {
                    if (!wl_disconnect(g_sta_if)) { round_ok = 0; break; }
                    if (!open_connect(g_sta_if, HWSIM_SSID, bssid)) { round_ok = 0; break; }
                    cycles++;
                }
                long grow = lx_mem_live_allocs() - base;
                lx_log("[kld-hwsim] rounds cycles=");
                lx_log_u((unsigned long)cycles);
                lx_log(" live-grow=");
                if (grow < 0) lx_log("-");
                lx_log_u((unsigned long)(grow < 0 ? -grow : grow));
                lx_log("\n");
                // 200 rounds; a leaked skb or attr per round would be hundreds.
                // a few tens is scan-cache/one-off noise. fail on either a round
                // that did not complete or a growing count.
                step("rounds", round_ok && cycles == 200 && grow < 64,
                     round_ok ? "the live object count grew across the rounds"
                              : "a connect/disconnect round did not complete");
            } else {
                step("rounds", 0, "no roaming station to soak");
            }
        } else {
            step("deauth", 0, "no association to tear down");
            step("reconnect", 0, "no association to rebuild");
            step("roam", 0, "no association to roam from");
            step("rounds", 0, "no association to soak");
        }
    }

    // hwsim-wpa2: a protected BSS, the 4-way handshake both ends here
    // A second AP vif on phy0 (wpa0) beacons the WPA2 SSID with the RSN
    // element; a second station vif on phy1 (wpa_sta0) scans, associates with
    // its own RSN IE, and runs the identical supplicant the iwlwifi family
    // runs. The AP side is the authenticator above.
    int wpa2_ok = 0;
    {
        // explicit addresses: phy0's default for a second AP vif is the same
        // 02:00:00:00:00:00 ap0 has, and phy1's default for a second station is
        // sta0's; distinct addresses keep the WPA2 BSS and link separate.
        //
        static const u8 wpa0_want[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x22 };
        static const u8 wst_want[6]  = { 0x02, 0x00, 0x00, 0x01, 0x01, 0x22 };
        int owa = wl_new_iface_mac(0, "wpa0", NL80211_IFTYPE_AP, wpa0_want);
        int ost = wl_new_iface_mac(1, "wpa_sta0", NL80211_IFTYPE_STATION, wst_want);
        if (owa <= 0 || ost <= 0) {
            step("wpa2", 0, "could not create the WPA2 vifs");
        } else if (wl_get_iface_mac(owa, g_wpa_ap_mac) != 0 ||
                   wl_get_iface_mac(ost, g_wpa_sta_mac) != 0) {
            step("wpa2", 0, "GET_INTERFACE mac failed on a WPA2 vif");
        } else {
            g_wpa_ap_if = owa;
            print_mac("[kld-hwsim] wpa ap mac ", g_wpa_ap_mac);
            print_mac("[kld-hwsim] wpa sta mac ", g_wpa_sta_mac);
            build_ap_rsn();
            lx_net_open_name("wpa0");
            int arc = wl_start_ap(owa, HWSIM_FREQ, true, HWSIM_SSID2,
                                  g_wpa_ap_mac, g_rsn_ie, g_rsn_ie_len);
            lx_log("[kld-hwsim] wpa2 START_AP -> ");
            if (arc < 0) lx_log("-");
            lx_log_u((unsigned long)(arc < 0 ? -arc : arc));
            lx_log("\n");
            lx_net_open_name("wpa_sta0");
            u8 wbssid[6];
            bool seen = scan_for(ost, HWSIM_SSID2, wbssid);
            if (!seen) {
                step("wpa2", 0, "station did not see the WPA2 beacon");
            } else if (arc != 0) {
                step("wpa2", 0, "WPA2 START_AP failed");
            } else {
                wpa2_ok = wpa2_connect(ost, owa, wbssid);
                step("wpa2", wpa2_ok, "the 4-way handshake did not complete");
            }
        }
    }

    lx_log("[kld-hwsim] steps ok=");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log("\n");
    lx_result_named("hwsim", g_step_fail ? "FAIL hwsim step" : "PASS hwsim radios");
    for (;;) msleep(60000);
}
