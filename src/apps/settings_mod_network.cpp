//  kurono os - settings module: network
//  the way out as a picture, wi-fi (on/off, scan, join open networks, join secured networks with an
//  inline password field) when a wireless adapter exists, the cable, and the addresses. every control
//  drives the real WiFi / Network api.
#include "system_settings.h"
#include "../drivers/timer.h"
#include "../drivers/graphics.h"
#include "../net/sntp.h"
#include "settings_kit.h"
#include "../net/ipv6.h"
#include "../net/network.h"
#include "../net/dhcp.h"
#include "../drivers/e1000.h"
#include "../system/ui_config.h"
#include "../system/linux_get.h"   // fetch wi-fi firmware

using namespace SettingsUI;

static char s_pass[64];
static int  s_expand = -1;       // secured network row showing the password field
static char s_last_error[64];

// helpers
static void mac_str(const MACAddress& m, char* b, int mx){
    static const char hex[] = "0123456789ABCDEF";
    int p = 0;
    for(int i = 0; i < 6 && p < mx - 3; i++){
        b[p++] = hex[(m.bytes[i] >> 4) & 0xF];
        b[p++] = hex[m.bytes[i] & 0xF];
        if(i < 5) b[p++] = ':';
    }
    b[p] = 0;
}
static void bytes_str(uint64_t v, char* b, int mx){
    const char* unit = " B";
    uint64_t whole = v, frac = 0;
    if(v >= 1024ull * 1024 * 1024){ whole = v / (1024ull * 1024 * 1024); frac = (v % (1024ull * 1024 * 1024)) * 10 / (1024ull * 1024 * 1024); unit = " GB"; }
    else if(v >= 1024ull * 1024){ whole = v / (1024ull * 1024); frac = (v % (1024ull * 1024)) * 10 / (1024ull * 1024); unit = " MB"; }
    else if(v >= 1024){ whole = v / 1024; frac = (v % 1024) * 10 / 1024; unit = " KB"; }
    IntToStr((int)whole, b, mx);
    if(unit[1] != 'B'){ char f[4]; StrApp(b, ".", mx); IntToStr((int)frac, f, 4); StrApp(b, f, mx); }
    StrApp(b, unit, mx);
}
static const char* sec_str(WiFiSecurity s){
    switch(s){
        case WIFI_OPEN: return "Open";
        case WIFI_WEP:  return "WEP";
        case WIFI_WPA:  return "WPA";
        case WIFI_WPA2: return "WPA2";
        case WIFI_WPA3: return "WPA3";
        default:        return "Secured";
    }
}
static uint32_t ip_u32(const IPv4Address& a){
    return ((uint32_t)a.bytes[0] << 24) | ((uint32_t)a.bytes[1] << 16) |
           ((uint32_t)a.bytes[2] << 8) | (uint32_t)a.bytes[3];
}
static void ip_u32_str(uint32_t v, char* b, int mx){
    IPv4Address a = Network::MakeIP((uint8_t)(v >> 24), (uint8_t)(v >> 16),
                                    (uint8_t)(v >> 8), (uint8_t)v);
    Network::IPToString(a, b, mx);
}

static void wipe_pass();
static bool s_other_reset();
static void network_on_show(){
    s_expand = -1;
    wipe_pass();
    s_last_error[0] = 0;
    s_other_reset();
    // no scans by themselves while a link is up: the list is made fresh when it is looked at
    if(WiFi::DetectedLink() == WiFi::LINK_WIFI && WiFi::GetState() != WIFI_OFF) WiFi::Scan();
}

static int dbm_bars(int dbm){
    if(dbm >= -55) return 4;
    if(dbm >= -65) return 3;
    if(dbm >= -75) return 2;
    if(dbm >= -85) return 1;
    return 0;
}
static bool is_saved(const char* ssid){
    int n = WiFi::SavedCount();
    char nm[40];
    for(int i = 0; i < n; i++) if(WiFi::SavedAt(i, nm, (int)sizeof(nm), nullptr, nullptr)){
        int k = 0; while(nm[k] && ssid[k] && nm[k] == ssid[k]) k++;
        if(!nm[k] && !ssid[k]) return true;
    }
    return false;
}
static void wipe_pass(){ volatile char* p = s_pass; for(int i = 0; i < (int)sizeof(s_pass); i++) p[i] = 0; }

static char s_other_ssid[33];
static bool s_other = false;     // "other network" (hidden ssid) fields open
static int  s_saved_open = -1;   // known network row showing its options

static void wifi_section(){
    Group("Wi-Fi");
    if(WiFi::DetectedLink() != WiFi::LINK_WIFI){
        Info("Wi-Fi", "No wireless adapter was found");
        EndGroup();
        return;
    }
    bool on = WiFi::GetState() != WIFI_OFF;
    if(Toggle("Wi-Fi", &on)){
        UIConfig::SetInt("net.wifi_enabled", on ? 1 : 0, true);
        UIConfig::Save();
        if(on){ WiFi::Enable(); WiFi::Scan(); } else { WiFi::Disable(); s_expand = -1; }
    }
    if(!on){ EndGroup(); return; }
    if(WiFi::FirmwareRestartNeeded()){
        Info("Driver files", "Installed, restart to use them", nullptr, T().warn);
        EndGroup();
        return;
    }
    if(WiFi::FirmwareMissing()){
        if(Button("The card needs its driver file", "Get it", BTN_PRIMARY, "Over a cable")){
            static char why[160];
            LinuxGet::Start(-1, LinuxGet::F_FIRMWARE, why, sizeof(why));
        }
        EndGroup();
        return;
    }

    int n = WiFi::GetNetworkCount();
    WiFiNetwork* nets = WiFi::GetNetworks();
    if(n > 12) n = 12;
    if(n <= 0 || !nets){
        Info("Networks", WiFi::GetState() == WIFI_SCANNING ? "Searching..." : "None found");
    }
    for(int i = 0; i < n && nets; i++){
        const WiFiNetwork& w = nets[i];
        PushId(i);
        bool known = is_saved(w.ssid);
        const char* sub = w.connected ? "Connected"
                        : (WiFi::GetState() == WIFI_CONNECTING && s_expand == i) ? "Joining..."
                        : known ? "Saved" : nullptr;
        if(NetRow(w.ssid[0] ? w.ssid : "Hidden network", dbm_bars(w.signal_strength),
                  w.security != WIFI_OPEN, w.connected, sub)){
            s_last_error[0] = 0;
            if(w.connected || known || w.security == WIFI_OPEN){
                // joined: show its actions. known or open: join right away.
                if(w.connected) s_expand = (s_expand == i) ? -1 : i;
                else if(!WiFi::Connect(w.ssid, "")) StrCpy(s_last_error, "Could not join this network", 64);
                else s_expand = i;
            } else {
                s_expand = (s_expand == i) ? -1 : i;
                wipe_pass();
                if(s_expand == i) EditNext();
            }
        }
        if(s_expand == i && w.connected){
            static const char* const t[1] = { "Disconnect" };
            if(Buttons(t, nullptr, 1) == 0){ WiFi::Disconnect(); s_expand = -1; }
        } else if(s_expand == i && !known && w.security != WIFI_OPEN){
            bool go = false;
            if(TextField("Password", s_pass, 64, "", FIELD_PASSWORD) && Submitted()) go = true;
            static const char* const t[1] = { "Join" }; static const int k[1] = { BTN_PRIMARY };
            if(Buttons(t, k, 1) == 0) go = true;
            if(go){
                int pl = StrLen(s_pass);
                if(pl < 8){ StrCpy(s_last_error, "Wi-Fi passwords have at least 8 characters", 64); }
                else if(WiFi::Connect(w.ssid, s_pass)){ s_expand = -1; }
                else StrCpy(s_last_error, "Could not join: check the password", 64);
                wipe_pass();
            }
        }
        PopId();
    }
    // a network that does not broadcast its name.
    if(!s_other){
        if(Nav("A hidden network")){ s_other = true; s_other_ssid[0] = 0; wipe_pass(); EditNext(); }
    } else {
        TextField("Network name", s_other_ssid, 33, "");
        bool go = TextField("Password", s_pass, 64, "Empty for an open network", FIELD_PASSWORD) && Submitted();
        static const char* const t[2] = { "Cancel", "Join" }; static const int k[2] = { BTN_SECONDARY, BTN_PRIMARY };
        int hit = Buttons(t, k, 2);
        if(hit == 1) go = true;
        if(hit == 0){ s_other = false; wipe_pass(); }
        if(go && s_other_ssid[0]){
            int pl = StrLen(s_pass);
            if(pl > 0 && pl < 8) StrCpy(s_last_error, "Wi-Fi passwords have at least 8 characters", 64);
            else if(WiFi::Connect(s_other_ssid, s_pass)){ s_other = false; s_last_error[0] = 0; }
            else StrCpy(s_last_error, "Could not join this network", 64);
            wipe_pass();
        }
    }
    if(s_last_error[0]) Info("Problem", s_last_error, nullptr, T().danger);
    if(Button("Not in the list", "Look again", BTN_SECONDARY)) WiFi::Scan();
    EndGroup();

    // the saved networks, encrypted on disk; forget removes the passphrase.
    int sc = WiFi::SavedCount();
    if(sc > 0){
        Group("Known networks", "Joined by themselves. The passwords are kept encrypted.");
        for(int i = 0; i < sc && i < 16; i++){
            char nm[40]; int sec = 3; bool au = true;
            if(!WiFi::SavedAt(i, nm, (int)sizeof(nm), &sec, &au)) continue;
            PushId(100 + i);
            if(Nav(nm, sec == WIFI_OPEN ? "Open" : sec_str((WiFiSecurity)sec)))
                s_saved_open = (s_saved_open == i) ? -1 : i;
            if(s_saved_open == i){
                if(Toggle("Join automatically", &au)) WiFi::SetAutoJoin(nm, au);
                if(Button("The password is deleted too", "Forget", BTN_DESTRUCTIVE)){ WiFi::Forget(nm); s_saved_open = -1; }
            }
            PopId();
        }
        EndGroup();
    }
}

static bool s_other_reset(){ s_other = false; s_saved_open = -1; return true; }

// the way out: this pc, the router, the internet. each stretch is drawn whole
// when it is known to work, broken when it is known broken, dotted when nothing
// has checked it. the clock's own server answering decides the last one.
static void way(int x0, int x1, int y, int st){
    const Theme& t = T();
    const uint32_t c = st > 0 ? t.success : (st < 0 ? t.danger : t.text3);
    if(st > 0){ FillRound(x0, y - 1, x1 - x0, 3, 1, c); return; }
    const int mid = (x0 + x1) / 2;
    if(st < 0){
        FillRound(x0, y - 1, mid - 14 - x0, 3, 1, c); FillRound(mid + 14, y - 1, x1 - mid - 14, 3, 1, c);
        Line((float)mid - 6, (float)y - 6, (float)mid + 6, (float)y + 6, 2.4f, c); Line((float)mid - 6, (float)y + 6, (float)mid + 6, (float)y - 6, 2.4f, c);
        return;
    }
    for(int x = x0; x + 4 <= x1; x += 9) FillRound(x, y - 1, 4, 3, 1, c);
}
static void node(int cx, int y, const char* name, const char* sub, int icon, bool lit, int w){
    const Theme& t = T();
    const bool ink = SKit::L().ctl == 1 || SKit::L().ctl == 3 || SKit::L().ctl == 4;
    const int s = 52, R = ink ? 4 : 14, x = cx - s / 2;
    if(ink){ FillRound(x, y, s, s, R, t.text); FillRound(x + 2, y + 2, s - 4, s - 4, R - 2, t.bg); }
    else FillRound(x, y, s, s, R, Mix(t.bg, t.text, t.dark ? 24 : 16));
    Icon(icon, cx - 13, y + 13, 26, lit ? t.text : t.text3);
    int a = TextWidth(14.0f, name, true), b = TextWidth(12.5f, sub);
    if(b > w) b = w;
    Text(cx - a / 2, y + s + 10, 14.0f, name, lit ? t.text : t.text2, true);
    SKit::TextFit(cx - b / 2, y + s + 30, 12.5f, sub, t.text2, w);
}
static void path_picture(NetworkInterface* act, bool wifi_up, bool eth_up){
    Rect r = Wide(118);
    if(!r.w || !Drawing()) return;
    char ip[32] = "", gw[32] = "", net[48];
    const bool up = wifi_up || eth_up;
    if(act && ip_u32(act->ip)) Network::IPToString(act->ip, ip, 32);
    if(act && ip_u32(act->gateway)) Network::IPToString(act->gateway, gw, 32);
    const int ago = Sntp::SecondsSinceSync();
    const bool out = up && ip[0] && ago >= 0 && ago < 7200;
    StrCpy(net, !up ? "No connection" : out ? "Reached" : "Not checked yet", 48);
    const int w = r.w / 3, y = r.y + 4, c0 = r.x + w / 2, c1 = r.x + w + w / 2, c2 = r.x + 2 * w + w / 2, g = 40;
    way(c0 + g, c1 - g, y + 26, !up ? -1 : (gw[0] ? 1 : 0));
    way(c1 + g, c2 - g, y + 26, !up || !gw[0] ? 0 : (out ? 1 : 0));
    const WiFiNetwork* wn = wifi_up ? WiFi::GetConnectedNetwork() : nullptr;
    node(c0, y, "This PC", ip[0] ? ip : "No address", SKit::IC_DISPLAY, up, w - 12);
    node(c1, y, wn && wn->ssid[0] ? wn->ssid : "Router", up ? (gw[0] ? gw : "Not found") : "Not connected", wifi_up ? SKit::IC_NETWORK : SKit::IC_ETHERNET, up && gw[0], w - 12);
    node(c2, y, "Internet", net, SKit::IC_GLOBE, out, w - 12);
}

static void network_build(){
    if(Drawing()) Graphics::RequestFrameAt(Timer::GetRealMs() + 1000);
    NetworkInterface* eth = Network::GetInterface("eth0");
    NetworkInterface* wlan = Network::GetInterface("wlan0");
    const bool wifi_up = WiFi::DetectedLink() == WiFi::LINK_WIFI && WiFi::GetState() == WIFI_CONNECTED;
    const bool eth_up = eth && eth->state == NIC_UP;
    NetworkInterface* act = wifi_up ? wlan : eth;
    char buf[96];

    path_picture(act, wifi_up, eth_up);
    wifi_section();

    Group("Cable");
    if(!eth) Info("Cable", "No network socket was found");
    else Info("Cable", eth_up ? "Plugged in" : "Not plugged in", nullptr, eth_up ? T().success : T().text3);
    EndGroup();

    if(act && (wifi_up || eth_up)){
        Group("Addresses", "Given by the router.");
        Network::IPToString(act->ip, buf, 96);      Info("This PC", buf);
        Network::IPToString(act->gateway, buf, 96); Info("Router", buf);
        uint32_t dp = 0, ds = 0;
        Network::GetDNSServers(&dp, &ds);
        if(!dp) dp = ip_u32(act->dns);
        if(dp){
            ip_u32_str(dp, buf, 96);
            if(ds){ char t[24]; ip_u32_str(ds, t, 24); StrApp(buf, ", ", 96); StrApp(buf, t, 96); }
            Info("Name server", buf);
        }
        char g[40], l[40], r[40];
        IPv6::AddressText(g, l, r);
        if(g[0]) Info("IPv6", g);
        if(l[0]) Info("IPv6, this network", l);
        if(r[0]) Info("IPv6 router", r);
        if(act->mac.bytes[0] | act->mac.bytes[1] | act->mac.bytes[2] | act->mac.bytes[3] | act->mac.bytes[4] | act->mac.bytes[5]){ mac_str(act->mac, buf, 96); Info("Hardware address", buf); }
        if(Dhcp::IsBound()){
            const uint32_t s = Dhcp::LeaseRemainingSeconds();
            if(s >= 7200){ IntToStr((int)(s / 3600), buf, 96); StrApp(buf, " hours", 96); }
            else { IntToStr((int)(s / 60), buf, 96); StrApp(buf, " minutes", 96); }
            Info("Lent for another", buf);
        } else Info("From the router", Dhcp::StateString());
        EndGroup();
    }
    if(act){
        Group("Traffic", "Since this start.");
        const bool e = !wifi_up && E1000::IsDetected();
        bytes_str(e ? E1000::GetRxBytes() : act->rx_bytes, buf, 96); Info("Received", buf);
        bytes_str(e ? E1000::GetTxBytes() : act->tx_bytes, buf, 96); Info("Sent", buf);
        EndGroup();
    }
}

extern const SettingsModule g_network_module = {
    "network", "Network", "", network_on_show, nullptr, nullptr, nullptr, network_build
};
// end of file.
