#include "../kernel/pci.h"       // locked pci config access
#include "network.h"
#include "../system/limits.h"
#include "../shell/clistyle.h"
#include "../kernel/time.h"
#include "../drivers/timer.h"
#include "../shell/shell.h"
#include "../drivers/serial.h"
#include "../drivers/e1000.h"
#include "../drivers/igc.h"
#include "dhcp.h"
#include "../kernel/kld_broker.h"   // KldNet standby
#include "../drivers/wifi_dev.h"    // real wireless nic detection + bar mapping
#include "../drivers/wifi_iwl.h"    // per-vendor radio drivers, here iwlwifi
#include "../drivers/wifi_ath.h"
#include "../drivers/wifi_rtw.h"
#include "../drivers/wifi_brcm.h"
#include "ieee80211.h"              // the 802.11 software mac (scan/auth/assoc/wpa2)
#include "../hal/hal.h"
#include "../system/logging.h"
#include "../system/hw_trial.h"   // shared start guard
#include "../ui/notification.h"
#include "../proc/scheduler.h"    // cooperative yield between dns recv attempts
#include "../proc/spinlock.h"       // wifi state is driven from two processes
#include "tcpip.h"
#include "../kernel/pmm.h"          // what is left below 4 gb, for the link's log lines
#include "wifi_store.h"             // saved networks, encrypted at rest
#include "../fs/kvfs.h"             // the KLD container's /run/kld files
#include "../kernel/kld_supervisor.h" // restart of a wi-fi container that stays stuck

//  network stack implementation

NetworkInterface Network::interfaces[NET_MAX_INTERFACES];
int Network::interface_count = 0;
NetARPEntry Network::arp_table[NET_ARP_TABLE_SIZE];
Socket Network::sockets[NET_MAX_SOCKETS];
unsigned short Network::next_port = 49152;

// resolver pair learned from dhcp. the primary is mirrored into TCPStack and
// eth0; both are kept here so dns can fall over instead of retrying one dead
// server forever.
extern bool net_fake_defaults();   // net/tcpip.cpp
static uint32_t g_dns_primary = 0;
static uint32_t g_dns_secondary = 0;

static void ncpy(char* d, const char* s, int m) { int i=0; while (s[i]&&i<m-1) { d[i]=s[i]; i++; } d[i]=0; }
static bool neq(const char* a, const char* b) { while (*a&&*b) { if(*a!=*b) return false; a++; b++; } return *a==*b; }
static int na(char* b, int p, int m, const char* s) { while (*s&&p<m-1) b[p++]=*s++; b[p]=0; return p; }
static int nac(char* b, int p, int m, char c) { if (p<m-1) {b[p++]=c; b[p]=0;} return p; }
static int nai(char* b, int p, int m, int v) {
    if (v<0) { p=nac(b,p,m,'-'); v=-v; }
    if (v==0) return nac(b,p,m,'0');
    char t[12]; int ti=0; while (v>0) { t[ti++]='0'+(v%10); v/=10; } while (ti>0) p=nac(b,p,m,t[--ti]); return p;
}
static int nau(char* b, int p, int m, unsigned int v) {
    if (v==0) return nac(b,p,m,'0');
    char t[12]; int ti=0; while (v>0) { t[ti++]='0'+(v%10); v/=10; } while (ti>0) p=nac(b,p,m,t[--ti]); return p;
}
static void nmemset(void* p, int v, int n) {
    unsigned char* b = (unsigned char*)p;
    for (int i = 0; i < n; i++) b[i] = (unsigned char)v;
}

static void e1000_rx_handler(const uint8_t* data, uint16_t length) {
    // simple packet processing - update interface stats
    NetworkInterface* eth = Network::GetInterface("eth0");
    if (eth) {
        eth->rx_packets++;
        eth->rx_bytes += length;
    }

    // dhcp replies (udp dport 68) belong to the dhcp client, not the tcp stack
    if (Dhcp::OnFrame(data, length)) return;

    // parse the ethernet frame and dispatch it to ip, arp and so on.
    if (length >= 14) {
        uint16_t ethertype = ((uint16_t)data[12] << 8) | data[13];
        if (ethertype == 0x0806) {
            // arp response - extract sender ip and mac
            if (length >= 42) {
                MACAddress sender_mac;
                for (int i = 0; i < 6; i++) sender_mac.bytes[i] = data[22 + i];
                IPv4Address sender_ip = Network::MakeIP(data[28], data[29], data[30], data[31]);
                Network::ARPAdd(sender_ip, sender_mac);
            }
        }
    }

    if (TCPStack::IsUp()) {
        TCPStack::ProcessRxPacket(data, (int)length);
    }
}

void Network::Init() {
    interface_count = 0;
    nmemset(arp_table, 0, sizeof(arp_table));
    nmemset(sockets, 0, sizeof(sockets));
    next_port = 49152;

    // create loopback interface
    NetworkInterface& lo = interfaces[interface_count++];
    ncpy(lo.name, "lo", 16);
    lo.type = NIC_LOOPBACK;
    lo.state = NIC_UP;
    nmemset(&lo.mac, 0, 6);
    lo.ip = MakeIP(127, 0, 0, 1);
    lo.netmask = MakeIP(255, 0, 0, 0);
    lo.gateway = MakeIP(0, 0, 0, 0);
    lo.dns = MakeIP(0, 0, 0, 0);
    lo.rx_packets = lo.tx_packets = 0;
    lo.rx_bytes = lo.tx_bytes = 0;
    lo.rx_errors = lo.tx_errors = 0;

    bool have_real_nic = E1000::Init();

    // create eth0 - backed by real e1000 if detected
    NetworkInterface& eth = interfaces[interface_count++];
    ncpy(eth.name, "eth0", 16);
    eth.type = NIC_ETHERNET;
    eth.state = NIC_DOWN;
    if (have_real_nic) {
        E1000::GetMAC(eth.mac.bytes);
        E1000::SetPacketHandler(e1000_rx_handler);
        // qemu user-mode networking: guest gets 10.0.2.x by default
        bool fake = net_fake_defaults();   // qemu only, else zero until dhcp
        eth.ip = fake ? MakeIP(10, 0, 2, 15) : MakeIP(0, 0, 0, 0);
        eth.netmask = fake ? MakeIP(255, 255, 255, 0) : MakeIP(0, 0, 0, 0);
        eth.gateway = fake ? MakeIP(10, 0, 2, 2) : MakeIP(0, 0, 0, 0);
        eth.dns = fake ? MakeIP(10, 0, 2, 3) : MakeIP(0, 0, 0, 0);
        eth.state = E1000::IsLinkUp() ? NIC_UP : NIC_DOWN;
        SerialLogger::Log("Network: eth0 backed by real NIC (e1000 or igc/igb), link ");
        SerialLogger::Log(eth.state == NIC_UP ? "up\r\n" : "down (will be re-checked)\r\n");
        RuntimeLog::LogNetwork(eth.state == NIC_UP ? "link up" : "link down",
                               "eth0 (e1000)");
    } else {
        // keep a default config for diagnostics, but do not advertise carrier
        // unless a real NIC exists. Linux keeps carrier state separate from
        // address configuration; mirror that so higher layers don't think a
        // fake interface is actually usable.
        eth.mac.bytes[0] = 0x00; eth.mac.bytes[1] = 0x1A;
        eth.mac.bytes[2] = 0x2B; eth.mac.bytes[3] = 0x3C;
        eth.mac.bytes[4] = 0x4D; eth.mac.bytes[5] = 0x5E;
        bool fake = net_fake_defaults();
        eth.ip = fake ? MakeIP(192, 168, 1, 100) : MakeIP(0, 0, 0, 0);
        eth.netmask = fake ? MakeIP(255, 255, 255, 0) : MakeIP(0, 0, 0, 0);
        eth.gateway = fake ? MakeIP(192, 168, 1, 1) : MakeIP(0, 0, 0, 0);
        eth.dns = fake ? MakeIP(8, 8, 8, 8) : MakeIP(0, 0, 0, 0);
        SerialLogger::Log("Network: eth0 simulated (no E1000 found)\r\n");
    }
    eth.rx_packets = eth.tx_packets = 0;
    eth.rx_bytes = eth.tx_bytes = 0;
    eth.rx_errors = eth.tx_errors = 0;

    // create wlan0 - wifi interface (bridged through eth0 in qemu)
    NetworkInterface& wlan = interfaces[interface_count++];
    ncpy(wlan.name, "wlan0", 16);
    wlan.type = NIC_WIFI;
    wlan.state = NIC_DOWN;
    nmemset(&wlan.mac, 0, 6);
    wlan.ip = MakeIP(0, 0, 0, 0);
    wlan.netmask = MakeIP(0, 0, 0, 0);
    wlan.gateway = MakeIP(0, 0, 0, 0);
    wlan.dns = MakeIP(0, 0, 0, 0);
    if (WiFi::DetectedLink() == WiFi::LINK_WIFI) {
        for (int i = 0; i < 6; i++) wlan.mac.bytes[i] = eth.mac.bytes[i];
        wlan.mac.bytes[0] |= 0x02;  // locally administered
        wlan.mac.bytes[5] ^= 0x01;  // distinct from eth0
    }
    wlan.rx_packets = wlan.tx_packets = 0;
    wlan.rx_bytes = wlan.tx_bytes = 0;
    wlan.rx_errors = wlan.tx_errors = 0;

    SerialLogger::Log("Network: Stack initialized (lo, eth0, wlan0)\r\n");
}

// tcp/ip transmits straight through the driver, so take its tx counts.
static void sync_tx_counters(NetworkInterface* i) {
    if (!neq(i->name, "eth0")) return;
    if (E1000::GetTxCount() > i->tx_packets) i->tx_packets = E1000::GetTxCount();
    if (E1000::GetTxBytes() > i->tx_bytes) i->tx_bytes = E1000::GetTxBytes();
}

NetworkInterface* Network::GetInterface(const char* name) {
    for (int i = 0; i < interface_count; i++) {
        if (neq(interfaces[i].name, name)) { sync_tx_counters(&interfaces[i]); return &interfaces[i]; }
    }
    return nullptr;
}

NetworkInterface* Network::GetInterfaces() {
    for (int i = 0; i < interface_count; i++) sync_tx_counters(&interfaces[i]);
    return interfaces;
}
int Network::GetInterfaceCount() { return interface_count; }

bool Network::SetIP(const char* ifname, IPv4Address ip, IPv4Address mask, IPv4Address gw) {
    NetworkInterface* iface = GetInterface(ifname);
    if (!iface) return false;
    iface->ip = ip;
    iface->netmask = mask;
    iface->gateway = gw;
    return true;
}

IPv4Address Network::MakeIP(unsigned char a, unsigned char b, unsigned char c, unsigned char d) {
    IPv4Address ip;
    ip.bytes[0] = a; ip.bytes[1] = b; ip.bytes[2] = c; ip.bytes[3] = d;
    return ip;
}

bool Network::IPEquals(IPv4Address a, IPv4Address b) {
    return a.bytes[0] == b.bytes[0] && a.bytes[1] == b.bytes[1] &&
           a.bytes[2] == b.bytes[2] && a.bytes[3] == b.bytes[3];
}

void Network::IPToString(IPv4Address ip, char* buf, int max) {
    int p = 0;
    for (int i = 0; i < 4; i++) {
        if (i > 0) p = nac(buf, p, max, '.');
        p = nau(buf, p, max, ip.bytes[i]);
    }
}

IPv4Address Network::ParseIP(const char* str) {
    IPv4Address ip = {{0,0,0,0}};
    int octet = 0, val = 0;
    for (int i = 0; str[i] && octet < 4; i++) {
        if (str[i] == '.') {
            ip.bytes[octet++] = (unsigned char)val;
            val = 0;
        } else if (str[i] >= '0' && str[i] <= '9') {
            val = val * 10 + (str[i] - '0');
        }
    }
    if (octet < 4) ip.bytes[octet] = (unsigned char)val;
    return ip;
}

MACAddress* Network::ARPLookup(IPv4Address ip) {
    for (int i = 0; i < NET_ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && IPEquals(arp_table[i].ip, ip))
            return &arp_table[i].mac;
    }
    return nullptr;
}

void Network::ClearARP() {
    nmemset(arp_table, 0, sizeof(arp_table));
}

void Network::ARPAdd(IPv4Address ip, MACAddress mac) {
    // update existing
    for (int i = 0; i < NET_ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && IPEquals(arp_table[i].ip, ip)) {
            arp_table[i].mac = mac;
            arp_table[i].timestamp = Time::GetTicks();
            return;
        }
    }
    // add new
    for (int i = 0; i < NET_ARP_TABLE_SIZE; i++) {
        if (!arp_table[i].valid) {
            arp_table[i].ip = ip;
            arp_table[i].mac = mac;
            arp_table[i].valid = true;
            arp_table[i].timestamp = Time::GetTicks();
            return;
        }
    }
}

//  /proc helpers - small, dependency-free string formatting so the
//  runtime layout can publish live ARP / route tables every second.
namespace {
    int np_strlen(const char* s) { int n = 0; while (s[n]) n++; return n; }
    int np_append(char* buf, int max, int pos, const char* s) {
        while (*s && pos < max - 1) buf[pos++] = *s++;
        buf[pos] = 0;
        return pos;
    }
    int np_append_u(char* buf, int max, int pos, unsigned int v) {
        char tmp[12]; int ti = 0;
        if (v == 0) tmp[ti++] = '0';
        else while (v) { tmp[ti++] = '0' + (v % 10); v /= 10; }
        while (ti && pos < max - 1) buf[pos++] = tmp[--ti];
        buf[pos] = 0;
        return pos;
    }
    int np_append_hex2(char* buf, int max, int pos, unsigned char v) {
        const char* hex = "0123456789abcdef";
        if (pos < max - 2) {
            buf[pos++] = hex[(v >> 4) & 0xF];
            buf[pos++] = hex[v & 0xF];
            buf[pos] = 0;
        }
        return pos;
    }
    int np_append_ip(char* buf, int max, int pos, IPv4Address ip) {
        for (int i = 0; i < 4; i++) {
            pos = np_append_u(buf, max, pos, ip.bytes[i]);
            if (i < 3) pos = np_append(buf, max, pos, ".");
        }
        return pos;
    }
    int np_append_mac(char* buf, int max, int pos, const MACAddress& mac) {
        for (int i = 0; i < 6; i++) {
            pos = np_append_hex2(buf, max, pos, mac.bytes[i]);
            if (i < 5) pos = np_append(buf, max, pos, ":");
        }
        return pos;
    }
    // little-endian hex32 (Linux /proc/net/route convention)
    int np_append_hex_le(char* buf, int max, int pos, IPv4Address ip) {
        for (int i = 0; i < 4; i++)
            pos = np_append_hex2(buf, max, pos, ip.bytes[i]);
        return pos;
    }
}

int Network::DumpARPTable(char* buf, int max) {
    if (!buf || max <= 0) return 0;
    int pos = 0;
    pos = np_append(buf, max, pos,
        "IP address       HW type     Flags       HW address            Mask     Device\n");
    for (int i = 0; i < NET_ARP_TABLE_SIZE; i++) {
        if (!arp_table[i].valid) continue;
        int ip_start = pos;
        pos = np_append_ip(buf, max, pos, arp_table[i].ip);
        // pad ip column to 17
        int ip_len = pos - ip_start;
        while (ip_len < 17 && pos < max - 1) { buf[pos++] = ' '; ip_len++; }
        buf[pos] = 0;
        pos = np_append(buf, max, pos, "0x1         0x2         ");
        pos = np_append_mac(buf, max, pos, arp_table[i].mac);
        pos = np_append(buf, max, pos, "     *        eth0\n");
    }
    return pos;
}

int Network::DumpRoutes(char* buf, int max) {
    if (!buf || max <= 0) return 0;
    int pos = 0;
    pos = np_append(buf, max, pos,
        "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
    for (int i = 0; i < interface_count; i++) {
        const NetworkInterface& iface = interfaces[i];
        if (iface.state != NIC_UP) continue;
        // default route via gateway (if non-zero)
        bool has_gw = (iface.gateway.bytes[0] | iface.gateway.bytes[1] |
                       iface.gateway.bytes[2] | iface.gateway.bytes[3]) != 0;
        if (has_gw) {
            pos = np_append(buf, max, pos, iface.name);
            pos = np_append(buf, max, pos, "\t00000000\t");
            pos = np_append_hex_le(buf, max, pos, iface.gateway);
            pos = np_append(buf, max, pos, "\t0003\t0\t0\t100\t00000000\t0\t0\t0\n");
        }
        // on-link subnet route
        IPv4Address subnet;
        for (int j = 0; j < 4; j++)
            subnet.bytes[j] = iface.ip.bytes[j] & iface.netmask.bytes[j];
        pos = np_append(buf, max, pos, iface.name);
        pos = np_append(buf, max, pos, "\t");
        pos = np_append_hex_le(buf, max, pos, subnet);
        pos = np_append(buf, max, pos, "\t00000000\t0001\t0\t0\t0\t");
        pos = np_append_hex_le(buf, max, pos, iface.netmask);
        pos = np_append(buf, max, pos, "\t0\t0\t0\n");
    }
    return pos;
}

bool Network::SendPacket(const char* ifname, const unsigned char* data, int len) {
    NetworkInterface* iface = GetInterface(ifname);
    if (!iface || iface->state != NIC_UP) return false;

    bool sent = false;
    if (iface->type == NIC_ETHERNET || iface->type == NIC_WIFI) {
        // use real e1000 nic if available
        if (E1000::IsDetected() && E1000::IsLinkUp()) {
            sent = E1000::Send(data, (uint16_t)len);
        }
    }

    if (sent || iface->type == NIC_LOOPBACK) {
        iface->tx_packets++;
        iface->tx_bytes += (unsigned int)len;
    }
    return sent || (iface->type == NIC_LOOPBACK);
}

void Network::RefreshLink() {
    if (!E1000::IsDetected()) return;
    NetworkInterface* eth = GetInterface("eth0");
    if (!eth || eth->type != NIC_ETHERNET) return;
    NICState want = E1000::IsLinkUp() ? NIC_UP : NIC_DOWN;
    static bool last_kld;
    bool kld = E1000::UseKld();
    if (want == NIC_UP) {
        uint8_t m[6];
        E1000::GetMAC(m);
        bool moved = false;
        for (int i = 0; i < 6; i++) if (m[i] != eth->mac.bytes[i]) moved = true;
        if (moved || kld != last_kld) {
            for (int i = 0; i < 6; i++) eth->mac.bytes[i] = m[i];
            TCPStack::SetMAC(m);
            ClearARP();
            TCPStack::ClearARP();
            Dhcp::Restart();
            SerialLogger::Log("Network: eth0 uplink changed\r\n");
        }
        last_kld = kld;
    }
    if (want == eth->state) return;
    // a backend whose mac is learned after boot (the kld container) - refresh it
    // on every link-up so arp/ipv6 use the real address.
    if (want == NIC_UP) E1000::GetMAC(eth->mac.bytes);
    eth->state = want;
    SerialLogger::Log(want == NIC_UP ? "Network: eth0 link came up\r\n" : "Network: eth0 link went down\r\n");
    RuntimeLog::LogNetwork(want == NIC_UP ? "link up" : "link down", "eth0");
}

int Network::RecvPacket(const char* ifname, unsigned char* data, int max_len) {
    NetworkInterface* iface = GetInterface(ifname);
    if (!iface || iface->state != NIC_UP) return -1;

    // e1000 packets are delivered via callback (e1000_rx_handler)
    // poll the nic to process any pending packets
    if (E1000::IsDetected() && E1000::IsLinkUp()) {
        E1000::Poll();
    }

    (void)data; (void)max_len;
    return 0;
}

int Network::SocketCreate(SocketType type) {
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        if (sockets[i].state == SOCK_CLOSED) {
            sockets[i].fd = i;
            sockets[i].type = type;
            sockets[i].state = SOCK_CLOSED;
            if (next_port < 49152 || next_port >= 65535) next_port = 49152;
            sockets[i].local_port = next_port++;
            sockets[i].rx_len = 0;
            return i;
        }
    }
    return -1;
}

bool Network::SocketBind(int fd, unsigned short port) {
    if (fd < 0 || fd >= NET_MAX_SOCKETS) return false;
    sockets[fd].local_port = port;
    return true;
}

bool Network::SocketConnect(int fd, IPv4Address ip, unsigned short port) {
    if (fd < 0 || fd >= NET_MAX_SOCKETS) return false;
    sockets[fd].remote_ip = ip;
    sockets[fd].remote_port = port;
    sockets[fd].state = SOCK_ESTABLISHED;
    return true;
}

bool Network::SocketListen(int fd) {
    if (fd < 0 || fd >= NET_MAX_SOCKETS) return false;
    sockets[fd].state = SOCK_LISTEN;
    return true;
}

int Network::SocketAccept(int fd) {
    (void)fd;
    return -1; // no incoming connections in simulation
}

int Network::SocketSend(int fd, const unsigned char* data, int len) {
    if (fd < 0 || fd >= NET_MAX_SOCKETS) return -1;
    if (sockets[fd].state != SOCK_ESTABLISHED) return -1;
    (void)data;
    return len; // simulated send
}

int Network::SocketRecv(int fd, unsigned char* data, int max_len) {
    if (fd < 0 || fd >= NET_MAX_SOCKETS) return -1;
    (void)data; (void)max_len;
    return 0;
}

void Network::SocketClose(int fd) {
    if (fd < 0 || fd >= NET_MAX_SOCKETS) return;
    sockets[fd].state = SOCK_CLOSED;
}

struct DNSHeader {
    uint16_t id;
    uint16_t flags;
    uint16_t question_count;
    uint16_t answer_count;
    uint16_t authority_count;
    uint16_t additional_count;
} __attribute__((packed));

static void ndns_write_u16(uint8_t* out, uint16_t value) {
    out[0] = (uint8_t)((value >> 8) & 0xFF);
    out[1] = (uint8_t)(value & 0xFF);
}

static uint16_t ndns_read_u16(const uint8_t* in) {
    return (uint16_t)(((uint16_t)in[0] << 8) | (uint16_t)in[1]);
}

static uint32_t ndns_ip_to_u32(IPv4Address ip) {
    return TCPStack::MakeIP(ip.bytes[0], ip.bytes[1], ip.bytes[2], ip.bytes[3]);
}

void Network::SetDNSServers(uint32_t primary, uint32_t secondary) {
    g_dns_primary = primary;
    g_dns_secondary = secondary;
}

void Network::GetDNSServers(uint32_t* primary, uint32_t* secondary) {
    if (primary) *primary = g_dns_primary;
    if (secondary) *secondary = g_dns_secondary;
}

static bool ndns_append_name(const char* hostname, uint8_t* out, int max_len, int& pos) {
    if (!hostname || !*hostname) return false;

    const char* label = hostname;
    int label_len = 0;
    for (int i = 0;; i++) {
        char ch = hostname[i];
        if (ch == '.' || ch == 0) {
            if (label_len <= 0 || label_len > 63) return false;
            if (pos + 1 + label_len >= max_len) return false;
            out[pos++] = (uint8_t)label_len;
            for (int j = 0; j < label_len; j++) out[pos++] = (uint8_t)label[j];
            if (ch == 0) break;
            label = hostname + i + 1;
            label_len = 0;
            continue;
        }
        label_len++;
    }

    if (pos >= max_len) return false;
    out[pos++] = 0;
    return true;
}

static int ndns_skip_name(const uint8_t* data, int len, int pos) {
    while (pos < len) {
        uint8_t label_len = data[pos];
        if (label_len == 0) return pos + 1;
        if ((label_len & 0xC0) == 0xC0) {
            return (pos + 1 < len) ? pos + 2 : -1;
        }
        if (label_len & 0xC0) return -1;
        pos++;
        if (pos + label_len > len) return -1;
        pos += label_len;
    }
    return -1;
}

// Decompress a (possibly pointer-compressed) DNS name at `pos` into a dotted
// hostname string. Follows compression pointers with a bounded jump budget so
// a malicious self-referential packet can't loop forever. Returns true on
// success; the parsed name lands in `out` (lowercased not required).
static bool ndns_read_name(const uint8_t* data, int len, int pos, char* out, int out_max) {
    if (!out || out_max < 1) return false;
    int op = 0;
    int jumps = 0;
    out[0] = 0;
    while (pos >= 0 && pos < len) {
        uint8_t label_len = data[pos];
        if (label_len == 0) {
            out[op] = 0;
            return true;
        }
        if ((label_len & 0xC0) == 0xC0) {
            if (pos + 1 >= len) return false;
            if (++jumps > 16) return false;            // pointer loop guard
            int target = ((label_len & 0x3F) << 8) | data[pos + 1];
            pos = target;
            continue;
        }
        if (label_len & 0xC0) return false;
        pos++;
        if (pos + label_len > len) return false;
        if (op > 0 && op < out_max - 1) out[op++] = '.';
        for (int i = 0; i < label_len; i++) {
            if (op < out_max - 1) out[op++] = (char)data[pos + i];
        }
        pos += label_len;
    }
    return false;
}

static void ndns_log(const char* action, const char* hostname, const IPv4Address* ip) {
    char line[192];
    int p = 0;
    line[0] = 0;
    p = na(line, p, sizeof(line), action);
    if (hostname && *hostname) {
        p = na(line, p, sizeof(line), ": ");
        p = na(line, p, sizeof(line), hostname);
    }
    if (ip) {
        char ip_text[16];
        Network::IPToString(*ip, ip_text, sizeof(ip_text));
        p = na(line, p, sizeof(line), " -> ");
        p = na(line, p, sizeof(line), ip_text);
    }
    RuntimeLog::LogSystem("network", line);
}

// this runs one dns A-query. it returns 1 with an A record, 0 with only a CNAME
// target, or -1 on a hard failure, and the first A wins.
static int ndns_query_once(const char* hostname, uint32_t dns_ip,
                           IPv4Address* out, char* cname_out, int cname_max) {
    if (cname_out && cname_max > 0) cname_out[0] = 0;

    int sock = TCPStack::Socket(SOCK_DGRAM);
    if (sock < 0) return -1;

    uint8_t query[512];
    uint8_t response[512];
    nmemset(query, 0, sizeof(query));
    nmemset(response, 0, sizeof(response));

    // the id must not be guessable from the clock
    uint32_t tsc_lo, tsc_hi;
    __asm__ __volatile__("rdtsc" : "=a"(tsc_lo), "=d"(tsc_hi));
    uint16_t request_id = (uint16_t)((tsc_lo * 2654435761u) >> 16);
    if (request_id == 0) request_id = 1;

    DNSHeader* header = (DNSHeader*)query;
    ndns_write_u16((uint8_t*)&header->id, request_id);
    ndns_write_u16((uint8_t*)&header->flags, 0x0100);
    ndns_write_u16((uint8_t*)&header->question_count, 1);
    ndns_write_u16((uint8_t*)&header->answer_count, 0);
    ndns_write_u16((uint8_t*)&header->authority_count, 0);
    ndns_write_u16((uint8_t*)&header->additional_count, 0);

    int query_len = (int)sizeof(DNSHeader);
    if (!ndns_append_name(hostname, query, (int)sizeof(query), query_len)) {
        TCPStack::Close(sock);
        return -1;
    }
    if (query_len + 4 > (int)sizeof(query)) {
        TCPStack::Close(sock);
        return -1;
    }

    ndns_write_u16(query + query_len, 1);
    query_len += 2;
    ndns_write_u16(query + query_len, 1);
    query_len += 2;

    // two quick attempts per server. Retrying one dead resolver three times would use up the
    // whole lookup budget before any fallback ran.
    for (int attempt = 0; attempt < 2; attempt++) {
        if (TCPStack::SendTo(sock, query, query_len, dns_ip, 53) != query_len) {
            continue;
        }

        /* Real-ms deadline (~1s per attempt). The previous spin counter
           depended on CPU speed and could spin forever if PumpUI rendering
           was busy enough. */
        uint32_t attempt_start_ms = Timer::GetTicks();
        const uint32_t attempt_timeout_ms = 750u;
        while ((uint32_t)(Timer::GetTicks() - attempt_start_ms) < attempt_timeout_ms) {
            if (KuronoShell::IsCommandCancelRequested()) {
                TCPStack::Close(sock);
                return -1;
            }
            TCPStack::Tick();
            KuronoShell::PumpUI();

            uint32_t from_ip = 0;
            uint16_t from_port = 0;
            int got = TCPStack::RecvFrom(sock, response, sizeof(response), &from_ip, &from_port);
            if (got <= 0) {
                /* yield ~1ms between recv attempts instead of busy-spinning
                   `pause`, so other cooperative processes run during the wait.
                   Scheduler::SleepMs(1) HLTs (or switches to the next kernel
                   process) rather than burning a core; the loop re-polls via
                   Tick() each pass so we don't miss the dns reply. */
                Scheduler::SleepMs(1);
                continue;
            }
            // only the server we asked may answer
            if (from_ip != dns_ip || from_port != 53 || got < (int)sizeof(DNSHeader)) continue;
            if (ndns_read_u16(response) != request_id) continue;

            uint16_t flags = ndns_read_u16(response + 2);
            if ((flags & 0x8000u) == 0) continue;
            if ((flags & 0x000Fu) != 0) {
                TCPStack::Close(sock);
                return -1;
            }

            int questions = ndns_read_u16(response + 4);
            int answers = ndns_read_u16(response + 6);
            int pos = (int)sizeof(DNSHeader);

            for (int q = 0; q < questions; q++) {
                pos = ndns_skip_name(response, got, pos);
                if (pos < 0 || pos + 4 > got) {
                    TCPStack::Close(sock);
                    return -1;
                }
                pos += 4;
            }

            // remember the first CNAME target as a fallback if no A appears
            bool have_cname = false;
            char cname_tmp[256];
            cname_tmp[0] = 0;

            for (int a = 0; a < answers; a++) {
                pos = ndns_skip_name(response, got, pos);
                if (pos < 0 || pos + 10 > got) {
                    TCPStack::Close(sock);
                    return -1;
                }

                uint16_t type = ndns_read_u16(response + pos); pos += 2;
                uint16_t klass = ndns_read_u16(response + pos); pos += 2;
                pos += 4; // ttl
                uint16_t rdlen = ndns_read_u16(response + pos); pos += 2;
                if (pos + rdlen > got) {
                    TCPStack::Close(sock);
                    return -1;
                }

                if (type == 1 && klass == 1 && rdlen == 4) {
                    *out = Network::MakeIP(response[pos], response[pos + 1], response[pos + 2], response[pos + 3]);
                    TCPStack::Close(sock);
                    return 1;
                }
                // CNAME (type 5): decompress its rdata target name and hold it
                // in case the answer section carries no A record
                if (type == 5 && klass == 1 && !have_cname) {
                    if (ndns_read_name(response, got, pos, cname_tmp, (int)sizeof(cname_tmp)) &&
                        cname_tmp[0]) {
                        have_cname = true;
                    }
                }
                pos += rdlen;
            }

            // got a valid response but no A record. If a CNAME was present,
            // hand its target back so the caller can chase it.
            if (have_cname && cname_out && cname_max > 0) {
                ncpy(cname_out, cname_tmp, cname_max);
                TCPStack::Close(sock);
                return 0;
            }
            TCPStack::Close(sock);
            return -1;
        }
    }

    TCPStack::Close(sock);
    return -1;
}

static bool ndns_resolve_live(const char* hostname, IPv4Address* out) {
    if (!TCPStack::IsUp() || !hostname || !*hostname || !out) return false;
    if (!TCPStack::GetIP() && !net_fake_defaults()) return false;   // no address: fail at once

    NetworkInterface* iface = Network::GetInterface("eth0");
    if (!iface || iface->state != NIC_UP) {
        NetworkInterface* wlan = Network::GetInterface("wlan0");
        if (wlan && wlan->state == NIC_UP) iface = wlan;
    }

    // ordered resolver list: the interface lease first, then the dhcp pair,
    // then two public resolvers as a last resort. deduplicated so the common
    // case (eth0 dns == dhcp primary) does not query the same server twice.
    //
    uint32_t servers[5];
    int server_count = 0;
    auto add_server = [&](uint32_t ip) {
        if (!ip) return;
        for (int i = 0; i < server_count; i++) if (servers[i] == ip) return;
        if (server_count < (int)(sizeof(servers) / sizeof(servers[0]))) servers[server_count++] = ip;
    };
    if (iface) add_server(ndns_ip_to_u32(iface->dns));
    add_server(g_dns_primary);
    add_server(g_dns_secondary);
    add_server(TCPStack::MakeIP(1, 1, 1, 1));
    add_server(TCPStack::MakeIP(8, 8, 8, 8));
    if (server_count == 0) return false;

    // start with the resolver that answered last, then rotate on failure.
    static int last_good = 0;
    if (last_good < 0 || last_good >= server_count) last_good = 0;

    // Follow a CNAME chain, issuing a fresh A query for each canonical name.
    // Bounded to 5 hops so a misconfigured/looping zone can't spin us.
    char name[256];
    ncpy(name, hostname, (int)sizeof(name));
    const int MAX_CNAME_HOPS = 5;
    for (int hop = 0; hop < MAX_CNAME_HOPS; hop++) {
        char cname[256];
        bool followed = false;
        for (int i = 0; i < server_count; i++) {
            int idx = (last_good + i) % server_count;
            int r = ndns_query_once(name, servers[idx], out, cname, (int)sizeof(cname));
            if (r == 1) {                   // resolved to an A record
                last_good = idx;
                return true;
            }
            if (r == 0) {                   // usable CNAME answer from this server
                followed = true;
                last_good = idx;
                break;
            }
            // timeout / malformed / server error: fall through to the next one
        }
        if (!followed) return false;
        if (!cname[0]) return false;        // CNAME with no usable target
        if (neq(name, cname)) return false; // self-referential CNAME loop
        ndns_log("dns cname", name, nullptr);
        ncpy(name, cname, (int)sizeof(name)); // follow the canonical name
    }
    return false;                            // exceeded hop budget
}

bool Network::Resolve(const char* hostname, IPv4Address* out) {
    if (!hostname || !out) return false;

    // check if input is already an ip address (simple check for digits and dots)
    bool is_ip = true;
    int dots = 0;
    for (const char* p = hostname; *p; p++) {
        if (*p == '.') { dots++; }
        else if (*p < '0' || *p > '9') { is_ip = false; break; }
    }
    if (is_ip && dots == 3) {
        // parse ip directly
        uint8_t octets[4] = {0};
        int oi = 0;
        int val = 0;
        for (const char* p = hostname; ; p++) {
            if (*p >= '0' && *p <= '9') {
                val = val * 10 + (*p - '0');
            }
            if (*p == '.' || *p == 0) {
                if (oi < 4) octets[oi++] = (uint8_t)val;
                val = 0;
                if (*p == 0) break;
            }
        }
        *out = MakeIP(octets[0], octets[1], octets[2], octets[3]);
        return true;
    }

    // the one name that must work with no dns server
    if (neq(hostname, "localhost")) {
        *out = MakeIP(127, 0, 0, 1);
        return true;
    }

    if (ndns_resolve_live(hostname, out)) {
        ndns_log("dns resolved", hostname, out);
        return true;
    }

    ndns_log("dns failed", hostname, nullptr);
    return false;
}

//  wifi driver implementation

WiFiState WiFi::state = WIFI_OFF;
WiFiNetwork WiFi::networks[NET_MAX_WIFI_NETS];
int WiFi::network_count = 0;
int WiFi::connected_index = -1;
WiFi::LinkKind WiFi::detected_link = WiFi::LINK_NONE;
char WiFi::wireless_chip[64] = {0};
bool WiFi::link_probed = false;

// auto-reconnect: remember the last successful credentials and retry the join
// with capped backoff when the radio loses its association.
bool WiFi::auto_reconnect = true;
char WiFi::saved_ssid[NET_MAX_SSID] = {0};
char WiFi::saved_pass[64] = {0};
bool WiFi::have_saved = false;
uint32_t WiFi::reconnect_at_ms = 0;
uint32_t WiFi::reconnect_backoff_ms = 2000;
uint8_t  WiFi::reconnect_tries = 0;
// the network process and the gui watchdog both call Tick; settings can call
// Connect/Scan/Disconnect from another cpu. one lock serialises the state.
static Spinlock g_wifi_lock;

// Real PCI bus walk to identify wireless network controllers.
// Subclass 0x80 of class 0x02 = "Other network controller", which is
// what every IEEE 802.11 NIC reports.  Some Intel cards also use 0x02:0x80
// with prog_if 0x00.  We additionally check known wireless vendor/device
// IDs to be safe.
static bool g_kld_owned = false;

// KLD bridge: the linux driver container owns the radio. the picker talks
// to it through the /run/kld files documented in wifi_store.cpp.
static char     g_kld_target[NET_MAX_SSID];
static uint32_t g_kld_connect_ms = 0;
static uint32_t g_kld_scan_ms = 0;
static uint32_t g_kld_poll_ms = 0;
static bool     g_kld_radio_dead = false;   // the container is gone, the next one is on its way

// staying connected. wi-fi that is switched on joins by itself until the network
// is left by hand. a failed join retries after 2, 4, 8, 16 seconds, then every 30 s;
// a refused password every 5 minutes, and a card or driver that does not answer is started again.
static bool     g_join_leave = false;       // set when the user leaves the network
static bool     g_join_by_hand = false;     // the running join was picked by the user
static uint32_t g_join_at_ms = 0;           // no automatic join before, 0 = any time
static uint32_t g_join_wait = 2000;
static int      g_join_tries = 0;           // since the link was last up
static int      g_join_auth_bad = 0;        // passwords refused in a row
static int      g_join_card_bad = 0;        // joins in a row the card or driver failed
static char     g_join_last_up[NET_MAX_SSID];   // joined in this start
static char     g_join_refused[NET_MAX_SSID];   // password refused and never joined: not by itself
static char     g_join_old_psk[64];         // the saved password while a newly typed one is tried
static char     g_join_why[16];             // why the last join failed, "" = none did
static bool     g_kld_worked = false;       // the card came up once this start, so its files are there
static bool     g_kld_switch_off = false;   // the radio switch of the machine, says the driver
static uint32_t g_kld_reload_ms = 0;        // start the driver again at, 0 = no
static uint32_t g_kld_reload_wait = 5000;
static uint32_t g_kld_silent_ms = 0;        // the service has said nothing since
static uint32_t g_link_up_ms = 0, g_link_down_ms = 0, g_link_drops = 0, g_link_reloads = 0;
static uint32_t g_link_drop_at[4];          // the last four drops
static uint32_t g_link_health_ms = 0;

static void kld_write_ctl(const char* cmd) {
    KVFS::Mkdirs("/system/run/kld");
    int n = 0; while (cmd[n]) n++;
    KVFS::WriteFile("/system/run/kld/wifi_ctl", cmd, (uint32_t)n);
}

static uint32_t kld_atoi_u(const char* s) {
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (uint32_t)(*s++ - '0');
    return v;
}

// stall recovery (kurono.wifi.recover=0 turns it off) fires when frames go out and
// none return or after three arp probes. it rejoins, restarts the container, then
// backs off up to 60 s.
enum { REC_WATCH, REC_REJOIN, REC_RELOAD };
static bool     g_rec_on = true;
static int      g_rec_stage = REC_WATCH;
static uint32_t g_rec_rx, g_rec_tx_mark, g_rec_rx_ms;
static uint32_t g_rec_probe_ms;           // 0 = not probing
static uint32_t g_rec_probe_next_ms;
static uint32_t g_rec_notice;             // restart notices seen
static bool     g_rec_hwrestart;          // one is open: no frame since
static uint32_t g_rec_step_ms;
static uint32_t g_rec_rejoin_ms, g_rec_reload_ms;
static uint32_t g_rec_pauses;             // in a row without a frame in between
static char     g_rec_ssid[NET_MAX_SSID];
static bool     g_rec_asked;              // the new driver was told to join

static const char* const kRecFamilies[] = { "iwlwifi", "mt7921e", "mt7925", "ath11k", "ath12k", "rtw89", "hwsim" };

static void rec_log(const char* what) {
    SerialLogger::Log("[wifi-recover] ");
    SerialLogger::Log(what);
    SerialLogger::Log(" rx=");
    SerialLogger::LogDec((int)KldNet::RxCount());
    SerialLogger::Log(" tx=");
    SerialLogger::LogDec((int)KldNet::TxCount());
    SerialLogger::Log("\r\n");
}

static void rec_rebase(uint32_t ms) {
    g_rec_rx = KldNet::RxCount();
    g_rec_tx_mark = KldNet::TxCount();
    g_rec_rx_ms = ms;
    g_rec_probe_ms = 0;
}

// the user took over (join, leave, radio off): nothing of ours stays.
static void rec_reset() {
    g_rec_stage = REC_WATCH;
    g_rec_hwrestart = false;
    g_rec_probe_ms = 0;
    g_rec_rejoin_ms = g_rec_reload_ms = 0;
    g_rec_pauses = 0;
}

// what a drop looks like from here, for the log of a machine nobody can attach to: memory
// for the card's buffers, and what was refused.
static void link_log_mem() {
    uint32_t fr = 0, kept = 0, run = 0;
    PMM::LowMemory(&fr, &kept, &run);
    SerialLogger::Log(" low_free_mb="); SerialLogger::LogDec((int)(fr >> 10));
    SerialLogger::Log(" kept_mb="); SerialLogger::LogDec((int)(kept >> 10));
    SerialLogger::Log(" low_run_kb="); SerialLogger::LogDec((int)run);
    SerialLogger::Log(" buffers_refused="); SerialLogger::LogDec((int)KldBroker::DmaRefused());
    SerialLogger::Log(" rx="); SerialLogger::LogDec((int)KldNet::RxCount());
    SerialLogger::Log(" tx="); SerialLogger::LogDec((int)KldNet::TxCount());
    SerialLogger::Log("\r\n");
}

static void link_log_drop(uint32_t ms, const char* why) {
    g_link_drops++;
    SerialLogger::Log("[wifi] link lost: why="); SerialLogger::Log(why && why[0] ? why : "unknown");
    SerialLogger::Log(" up_s="); SerialLogger::LogDec(g_link_up_ms ? (int)((ms - g_link_up_ms) / 1000u) : 0);
    SerialLogger::Log(" drops="); SerialLogger::LogDec((int)g_link_drops);
    link_log_mem();
    g_link_down_ms = ms ? ms : 1u;
    g_link_up_ms = 0;
}

static uint32_t nz(uint32_t ms) { return ms ? ms : 1u; }   // 0 means "not set" in these marks
static void join_later(uint32_t ms, uint32_t wait) {
    g_join_at_ms = nz(ms + wait);
    SerialLogger::Log("[wifi] next join in ms="); SerialLogger::LogDec((int)wait);
    SerialLogger::Log(" tries="); SerialLogger::LogDec(g_join_tries);
    SerialLogger::Log("\r\n");
}

static void join_reset() {
    g_join_at_ms = 0; g_join_wait = 2000; g_join_tries = 0;
    g_join_auth_bad = g_join_card_bad = 0;
}

static bool rec_busy() { return g_rec_stage != REC_WATCH || g_rec_hwrestart; }

static uint32_t rec_read_notice() {
    char b[16];
    int n = KVFS::ReadFile("/system/run/kld/wifi_hwrestart", b, sizeof(b) - 1);
    if (n <= 0) return 0;
    b[n] = 0;
    return (uint32_t)kld_atoi_u(b);
}

static int kld_atoi(const char* s, int* used) {
    int i = 0, sign = 1, v = 0;
    if (s[i] == '-') { sign = -1; i++; }
    while (s[i] >= '0' && s[i] <= '9') { v = v * 10 + (s[i] - '0'); i++; }
    if (used) *used = i;
    return v * sign;
}

// wifi_scan: "<ssid>\t<dbm>\t<sec>\t<chan>\t<bssid>\n" per line.
static int kld_read_scan(WiFiNetwork* out, int max, const char* connected_ssid) {
    static char buf[16384];
    if (max > (int)Limits::Cap(Limits::WIFI)) max = (int)Limits::Cap(Limits::WIFI);
    int n = KVFS::ReadFile("/system/run/kld/wifi_scan", buf, sizeof(buf) - 1);
    if (n <= 0) return -1;
    buf[n] = 0;
    int cnt = 0, i = 0;
    while (buf[i] && cnt < max) {
        WiFiNetwork& w = out[cnt];
        for (int k = 0; k < (int)sizeof(w); k++) ((char*)&w)[k] = 0;
        int sp = 0;
        while (buf[i] && buf[i] != '\t' && buf[i] != '\n' && sp < NET_MAX_SSID - 1) w.ssid[sp++] = buf[i++];
        w.ssid[sp] = 0;
        while (buf[i] && buf[i] != '\t' && buf[i] != '\n') i++;
        int used = 0;
        if (buf[i] == '\t') { i++; w.signal_strength = kld_atoi(buf + i, &used); i += used; }
        if (buf[i] == '\t') { i++; int sec = kld_atoi(buf + i, &used); i += used;
                               w.security = (sec >= 0 && sec <= 4) ? (WiFiSecurity)sec : WIFI_WPA2; }
        if (buf[i] == '\t') { i++; w.channel = kld_atoi(buf + i, &used); i += used; }
        while (buf[i] && buf[i] != '\n') i++;
        if (buf[i] == '\n') i++;
        if (!w.ssid[0]) continue;
        bool dup = false;
        for (int d = 0; d < cnt; d++) {
            if (neq(out[d].ssid, w.ssid)) {
                if (w.signal_strength > out[d].signal_strength) out[d].signal_strength = w.signal_strength;
                dup = true; break;
            }
        }
        if (dup) continue;
        w.connected = connected_ssid && connected_ssid[0] && neq(w.ssid, connected_ssid);
        cnt++;
    }
    Limits::Used(Limits::WIFI, (uint32_t)cnt);
    if (cnt >= max && buf[i]) Limits::Full(Limits::WIFI);
    // strongest first, the way every picker lists them.
    for (int a = 1; a < cnt; a++)
        for (int b = a; b > 0 && out[b].signal_strength > out[b - 1].signal_strength; b--) {
            WiFiNetwork t = out[b]; out[b] = out[b - 1]; out[b - 1] = t;
        }
    return cnt;
}

static bool g_kld_no_fw = false;
static bool g_kld_fw_restart = false;
bool WiFi::FirmwareMissing() { return g_kld_no_fw && !g_kld_fw_restart; }

// ask the supervisor for a fresh driver. false: none is running, the next one is already on
// its way.
static const char* g_fresh_fam = nullptr;   // this one is ending, nothing it says counts any more
static uint32_t g_fresh_count = 0, g_fresh_ms = 0;
static bool kld_fresh_driver(const char* why) {
    bool asked = false;
    for (const char* f : kRecFamilies) {
        const uint32_t c = KldSupervisor::ReloadCount(f);
        if (KldSupervisor::Running(f) && KldSupervisor::RequestReload(f) == 0) {
            asked = true;
            g_fresh_fam = f; g_fresh_count = c; g_fresh_ms = Timer::GetRealMs();
            break;
        }
    }
    if (asked) g_link_reloads++;
    SerialLogger::Log("[wifi] driver start: "); SerialLogger::Log(why);
    SerialLogger::Log(asked ? " reloads=" : " (none running) reloads="); SerialLogger::LogDec((int)g_link_reloads);
    link_log_mem();
    g_kld_reload_ms = 0;
    g_kld_silent_ms = 0;
    if (!asked) return false;
    // the old driver's answers must not be read as the new one's.
    KVFS::Unlink("/system/run/kld/wifi_state");
    KVFS::Unlink("/system/run/kld/wifi_scan");
    KVFS::Unlink("/system/run/kld/wifi_hwrestart");
    KVFS::Unlink("/system/run/kld/wifi_ctl");
    g_rec_notice = 0;
    g_kld_scan_ms = 0;
    return true;
}

// true until the old driver is gone. the next join went to it while it was ending, it took the
// order with it, and the new one was waited for in vain for 75 s.
static bool kld_old_driver_ending(uint32_t ms) {
    if (!g_fresh_fam) return false;
    const bool gone = KldSupervisor::ReloadCount(g_fresh_fam) != g_fresh_count;
    if (gone || ms - g_fresh_ms > 60000u) g_fresh_fam = nullptr;   // the supervisor cleared its files
    return g_fresh_fam != nullptr;
}
bool WiFi::FirmwareRestartNeeded() { return g_kld_fw_restart; }
void WiFi::NoteFirmwareFetched() {
    if (!g_kld_no_fw) return;
    // the new files are read by a new driver: that is enough, the machine need not start
    // again.
    if (kld_fresh_driver("its files are here now")) { g_kld_no_fw = false; join_reset(); return; }
    g_kld_fw_restart = true;
    g_kld_no_fw = false;
    if (state == WIFI_CONNECTED || state == WIFI_CONNECTING) {
        state = WIFI_DISCONNECTED;
        connected_index = -1;
    }
}
bool WiFi::KldBridge() { return g_kld_owned; }
void WiFi::SetRecover(bool on) { g_rec_on = on; }
bool WiFi::Recovering() {
    return rec_busy() || (g_kld_owned && state != WIFI_CONNECTED && state != WIFI_OFF && g_join_last_up[0] && !g_join_leave);
}

int WiFi::JoinResult(const char** why) {
    if (why) *why = g_join_why;
    if (state == WIFI_CONNECTED) return 1;
    if (g_kld_owned && (g_kld_no_fw || g_kld_radio_dead)) { if (why) *why = g_kld_no_fw ? "fw" : "driver"; return -1; }
    if (state == WIFI_CONNECTING) return 0;
    return -1;
}

void WiFi::RecoverRestartDriver(uint32_t ms) {
    g_rec_stage = REC_RELOAD;
    g_rec_step_ms = g_rec_reload_ms = ms ? ms : 1;
    g_rec_hwrestart = false;
    g_rec_probe_ms = 0;
    const bool asked = kld_fresh_driver("the link stays stuck");
    rec_log(asked ? "rejoining did not help, restarting the wi-fi driver"
                  : "the wi-fi driver cannot be restarted");
    if (!asked) { RecoverPause(ms); return; }
    // RecoverTick joins the same network once the new driver lists it.
    g_rec_asked = false;
    state = WIFI_DISCONNECTED;
    if (connected_index >= 0) networks[connected_index].connected = false;
    connected_index = -1;
}

void WiFi::RecoverPause(uint32_t ms) {
    rec_log("leaving the network for a moment, then joining afresh");
    g_rec_stage = REC_WATCH;
    g_rec_hwrestart = false;
    g_rec_probe_ms = 0;
    g_rec_rejoin_ms = g_rec_reload_ms = 0;
    if (!g_link_down_ms) link_log_drop(ms, "stuck");
    kld_write_ctl("disconnect\n");
    WifiStore::ClearHandoff();
    if (connected_index >= 0) networks[connected_index].connected = false;
    connected_index = -1;
    state = WIFI_DISCONNECTED;
    join_later(ms, g_rec_pauses >= 3 ? 60000u : 10000u << g_rec_pauses);
    if (g_rec_pauses++ == 0)
        NotificationManager::Post("Wi-Fi", "Wi-Fi is not answering. Connecting again by itself",
                                  NotificationManager::ICON_WARNING, 8000);
}

void WiFi::RecoverRejoin(uint32_t ms) {
    const char* nm = connected_index >= 0 ? networks[connected_index].ssid : g_kld_target;
    ncpy(g_rec_ssid, nm, (int)sizeof(g_rec_ssid));
    g_rec_hwrestart = false;
    g_rec_probe_ms = 0;
    // a second stall soon after a rejoin that "worked" goes a step further.
    if (g_rec_rejoin_ms && ms - g_rec_rejoin_ms < 120000u) { RecoverAfterRejoin(ms); return; }
    g_rec_stage = REC_REJOIN;
    g_rec_step_ms = g_rec_rejoin_ms = ms ? ms : 1;
    if (!g_rec_ssid[0] || !WifiStore::HandoffToKld(g_rec_ssid)) { RecoverAfterRejoin(ms); return; }
    rec_log("link moves nothing, joining the network again");
    KVFS::Unlink("/system/run/kld/wifi_state");
    kld_write_ctl("connect\n");
    ncpy(g_kld_target, g_rec_ssid, (int)sizeof(g_kld_target));
    g_kld_connect_ms = ms;
}

void WiFi::RecoverAfterRejoin(uint32_t ms) {
    if (g_rec_reload_ms && ms - g_rec_reload_ms < 600000u) RecoverPause(ms);
    else RecoverRestartDriver(ms);
}

// called from Tick after the container's verdict was read.
void WiFi::RecoverTick(uint32_t ms) {
    if (!g_rec_on) return;
    uint32_t notice = rec_read_notice();
    if (notice != g_rec_notice) {
        bool fresh = notice > g_rec_notice;
        g_rec_notice = notice;
        if (fresh && g_rec_stage == REC_WATCH && state == WIFI_CONNECTED && KldNet::Attached()) {
            g_rec_hwrestart = true;
            rec_rebase(ms);
            g_rec_probe_ms = ms ? ms : 1;
            g_rec_probe_next_ms = ms;
            rec_log("the driver restarts the card, watching the link");
        }
    }
    bool up = KldNet::Attached();
    uint32_t rx = KldNet::RxCount(), tx = KldNet::TxCount();

    if (g_rec_stage != REC_WATCH) {
        // fixed once the service says connected and a frame came in.
        char st[16];
        int n = KVFS::ReadFile("/system/run/kld/wifi_state", st, sizeof(st) - 1);
        bool joined = n >= 9 && st[0] == 'c' && st[7] == 'e' && st[8] == 'd';
        if (joined && up) {
            if (!g_rec_probe_ms) { rec_rebase(ms); g_rec_probe_ms = ms ? ms : 1; g_rec_probe_next_ms = ms; }
            else if (rx != g_rec_rx) {
                rec_log(g_rec_stage == REC_REJOIN ? "back after joining again" : "back after a driver restart");
                g_rec_stage = REC_WATCH;
                g_rec_pauses = 0;
                rec_rebase(ms);
                return;
            }
        }
        if (g_rec_stage == REC_RELOAD && !g_rec_asked && state == WIFI_DISCONNECTED) {
            for (int i = 0; i < network_count; i++)
                if (neq(networks[i].ssid, g_rec_ssid)) {
                    g_rec_asked = true;
                    ConnectInternal(g_rec_ssid, nullptr, false);
                    break;
                }
        }
        bool refused = n >= 7 && st[0] == 'f' && st[1] == 'a';
        if (g_rec_stage == REC_REJOIN && refused) { RecoverAfterRejoin(ms); return; }
        uint32_t limit = g_rec_stage == REC_REJOIN ? 25000u : 90000u;
        if (ms - g_rec_step_ms > limit) {
            if (g_rec_stage == REC_REJOIN) RecoverAfterRejoin(ms);
            else RecoverPause(ms);
            return;
        }
    } else {
        if (state != WIFI_CONNECTED && !g_rec_hwrestart) { rec_rebase(ms); return; }
        if (!up) { rec_rebase(ms); g_rec_hwrestart = false; return; }
        if (rx != g_rec_rx) {
            if (g_rec_hwrestart) rec_log("traffic is back after the card restart");
            g_rec_hwrestart = false;
            g_rec_pauses = 0;
            rec_rebase(ms);
            return;
        }
        if (!g_rec_probe_ms) {
            // something to send and nothing back for 6 s: ask the gateway.
            if (tx - g_rec_tx_mark < 10u || ms - g_rec_rx_ms < 6000u) return;
            g_rec_probe_ms = ms ? ms : 1;
            g_rec_probe_next_ms = ms;
        }
    }
    if (!g_rec_probe_ms) return;
    if ((int32_t)(ms - g_rec_probe_next_ms) >= 0) {
        g_rec_probe_next_ms = ms + 1000u;
        TCPStack::ProbeGateway();
    }
    // four unanswered questions in the quiet case; a card that restarts needs a few seconds
    // of its own, and joining again then cut a link that was about to go on.
    if (g_rec_stage == REC_WATCH && ms - g_rec_probe_ms > (g_rec_hwrestart ? 8000u : 4500u))
        RecoverRejoin(ms);
}

int WiFi::SavedCount() { return WifiStore::Count(); }
bool WiFi::SavedAt(int i, char* ssid, int cap, int* security, bool* autojoin) {
    WifiStore::Info inf;
    if (!WifiStore::Get(i, &inf)) return false;
    ncpy(ssid, inf.ssid, cap);
    if (security) *security = inf.security;
    if (autojoin) *autojoin = (inf.flags & WifiStore::F_AUTOJOIN) != 0;
    return true;
}
bool WiFi::Forget(const char* ssid) {
    SpinLockCpuGuard wifi_guard(g_wifi_lock);
    if (have_saved && neq(saved_ssid, ssid)) {
        have_saved = false;
        for (int i = 0; i < (int)sizeof(saved_pass); i++) ((volatile char*)saved_pass)[i] = 0;
        saved_ssid[0] = 0;
    }
    return WifiStore::Forget(ssid);
}
bool WiFi::SetAutoJoin(const char* ssid, bool on) { return WifiStore::SetAutoJoin(ssid, on); }

void WiFi::ProbePCIWireless() {
    if (g_kld_owned) {
        // the container drives the radio; the picker still shows wi-fi.
        link_probed = true;
        detected_link = LINK_WIFI;
        ncpy(wireless_chip, "Intel Wi-Fi (Linux driver)", (int)sizeof(wireless_chip));
        return;
    }
    if (link_probed) return;
    link_probed = true;
    detected_link = LINK_NONE;
    wireless_chip[0] = 0;

    // real wireless-nic detection: the wifi hardware layer (drivers/wifi_dev)
    // walks the pci bus, names the exact chip, maps its mmio bar, and enables
    // bus-mastering - the foundation the 802.11 radio driver sits on.
    if (WifiDev::Probe()) {
        const WifiDevice* d = WifiDev::Info();
        detected_link = LINK_WIFI;
        int wp = 0;
        while (d->model[wp] && wp < 60) { wireless_chip[wp] = d->model[wp]; wp++; }
        wireless_chip[wp] = 0;
        return;
    }

    // no wireless radio -> fall back to detecting a wired link.
    bool wired_found = false;
    for (uint32_t bus = 0; bus < 256; bus++) {
        for (uint32_t slot = 0; slot < 32; slot++) {
            uint32_t addr = (1u << 31) | (bus << 16) | (slot << 11) | 0x00;
            uint32_t id = PCI::Read32Raw(addr);
            uint16_t vendor = id & 0xFFFF;
            if (vendor == 0xFFFF || vendor == 0) continue;
            addr = (1u << 31) | (bus << 16) | (slot << 11) | 0x08;
            uint32_t cls = PCI::Read32Raw(addr);
            uint8_t class_code = (cls >> 24) & 0xFF;
            uint8_t subclass   = (cls >> 16) & 0xFF;
            if (class_code == 0x02 && subclass == 0x00) wired_found = true;
        }
    }
    if (wired_found || E1000::IsDetected()) detected_link = LINK_ETHERNET;
}

WiFi::LinkKind WiFi::DetectedLink() {
    if (!link_probed) ProbePCIWireless();
    return detected_link;
}

const char* WiFi::LinkKindString() {
    switch (DetectedLink()) {
        case LINK_WIFI:     return "wifi";
        case LINK_ETHERNET: return "ethernet";
        default:            return "offline";
    }
}

const char* WiFi::WirelessChipName() {
    if (!link_probed) ProbePCIWireless();
    return wireless_chip;
}

bool WiFi::IsLinkUp() {
    if (!link_probed) ProbePCIWireless();
    if (detected_link == LINK_WIFI)     return state == WIFI_CONNECTED;
    // a detected wired nic is a live link when E1000::IsLinkUp is true.
    if (detected_link == LINK_ETHERNET) return E1000::IsDetected() && E1000::IsLinkUp();
    return false;
}

// does a wired NIC have a live cable? independent of detected_link: the radio
// probe sets LINK_WIFI as soon as it finds a card even when eth0 is also up,
// so the setup asks this before opening its network page.
bool WiFi::WiredUp() {
    return E1000::IsDetected() && E1000::IsLinkUp();
}

int WiFi::SignalBars() {
    if (!IsLinkUp()) return 0;
    if (detected_link == LINK_ETHERNET) return 4; // wired = full signal
    int dbm = GetSignalStrength();
    if (dbm >= -50) return 4;
    if (dbm >= -65) return 3;
    if (dbm >= -75) return 2;
    if (dbm >= -85) return 1;
    return 0;
}

void WiFi::SimulateNetworks() {
    network_count = 0;
    connected_index = -1;
}

void WiFi::SetKldOwned(bool on) { g_kld_owned = on; }

void WiFi::Init() {
    state = WIFI_DISCONNECTED;
    network_count = 0;
    connected_index = -1;
    have_saved = false;
    saved_ssid[0] = saved_pass[0] = 0;
    reconnect_at_ms = 0;
    reconnect_backoff_ms = 2000;
    reconnect_tries = 0;
    WifiStore::Init();
    if (g_kld_owned) {
        link_probed = false;
        ProbePCIWireless();
        SerialLogger::Log("WiFi: radio deferred to the KLD iwlwifi container\r\n");
        return;
    }
    ProbePCIWireless();

    if (detected_link == LINK_WIFI) {
        const WifiDevice* d = WifiDev::Info();
        SerialLogger::Log("WiFi: ");
        SerialLogger::Log(d->model);
        SerialLogger::Log(d->mmio_mapped ? " - mmio mapped, " : " - mmio unmapped, ");
        SerialLogger::Log(d->needs_firmware ? "needs firmware\r\n" : "firmware-free\r\n");
        // dispatch to the per-vendor radio driver: the first whose chip family
        // matches the detected nic registers its WifiRadioOps with the 802.11
        // stack, which then drives it on scan/connect.
        if (WifiIwl::TryRegister()  || WifiAth::TryRegister() ||
            WifiRtw::TryRegister()  || WifiBrcm::TryRegister()) {
            SerialLogger::Log("WiFi: radio driver registered; 802.11 stack ready\r\n");
            // rejoin the most recent saved network once the radio is up.
            char best[NET_MAX_SSID];
            if (WifiStore::BestAutoJoin(nullptr, 0, best) &&
                WifiStore::Passphrase(best, saved_pass, (int)sizeof(saved_pass))) {
                ncpy(saved_ssid, best, (int)sizeof(saved_ssid));
                have_saved = true;
                reconnect_at_ms = 0;
            }
        } else {
            SerialLogger::Log("WiFi: no vendor radio claimed the chip "
                              "(driver needs its firmware blob / real hardware)\r\n");
        }
    } else if (detected_link == LINK_ETHERNET) {
        SerialLogger::Log("WiFi: No native WiFi radio in current environment (wired link only)\r\n");
    } else {
        SerialLogger::Log("WiFi: No wireless controller detected\r\n");
    }
}

bool WiFi::Enable() {
    SpinLockCpuGuard wifi_guard(g_wifi_lock);
    if (DetectedLink() != LINK_WIFI) return false;
    if (state == WIFI_OFF) {
        state = WIFI_DISCONNECTED;
        reconnect_at_ms = 0;         // let the tick rejoin a saved network
        reconnect_backoff_ms = 2000;
        reconnect_tries = 0;
    }
    return true;
}

bool WiFi::Disable() {
    SpinLockCpuGuard wifi_guard(g_wifi_lock);
    // powering the radio off keeps the saved credentials: turning wifi back on
    // rejoins the same network. an explicit Disconnect() forgets them.
    if (Ieee80211::HasRadio()) Ieee80211::Disconnect();
    if (g_kld_owned) {
        rec_reset(); join_reset();
        g_join_leave = false; g_join_last_up[0] = 0; g_link_up_ms = g_link_down_ms = 0;
        KVFS::Unlink("/system/run/kld/wifi_state");
        kld_write_ctl("disconnect\n");
        WifiStore::ClearHandoff();
    }
    NetworkInterface* wlan = Network::GetInterface("wlan0");
    if (wlan) wlan->state = NIC_DOWN;
    if (connected_index >= 0) {
        networks[connected_index].connected = false;
        connected_index = -1;
    }
    state = WIFI_OFF;
    return true;
}

bool WiFi::Scan() {
    SpinLockCpuGuard wifi_guard(g_wifi_lock);
    if (state == WIFI_OFF || DetectedLink() != LINK_WIFI) return false;
    if (g_kld_owned) {
        // ask the container; the list fills in from wifi_scan on the next ticks. not over a
        // join that is under way, and not twice in ten seconds on a running link.
        const uint32_t now = Timer::GetRealMs();
        if (state != WIFI_CONNECTING && !(state == WIFI_CONNECTED && g_kld_scan_ms && now - g_kld_scan_ms < 10000u)) {
            kld_write_ctl("scan\n");
            g_kld_scan_ms = nz(now);
        }
        const char* cur = (connected_index >= 0) ? networks[connected_index].ssid : nullptr;
        char keep[NET_MAX_SSID]; ncpy(keep, cur ? cur : "", (int)sizeof(keep));
        int n = kld_read_scan(networks, NET_MAX_WIFI_NETS, keep);
        if (n >= 0) {
            network_count = n;
            connected_index = -1;
            for (int i = 0; i < n; i++) if (networks[i].connected) connected_index = i;
        }
        return true;
    }
    // a scan must not drop a live association: keep the connected ssid across
    // the list rebuild and re-find it afterwards.
    bool was_connected = (state == WIFI_CONNECTED && connected_index >= 0 &&
                          Ieee80211::HasRadio() &&
                          Ieee80211::State() == Ieee80211::SUPP_HANDSHAKE_DONE);
    char keep_ssid[NET_MAX_SSID];
    ncpy(keep_ssid, was_connected ? networks[connected_index].ssid : "", (int)sizeof(keep_ssid));
    state = WIFI_SCANNING;

    // drive the real 802.11 stack if a vendor radio driver has registered. it
    // sweeps channels, sends probe-reqs, and parses beacons/probe-resps into our
    // WiFiNetwork[] array. with no registered radio (no vendor driver yet / no
    // hardware) it returns 0 - we keep an empty list rather than fake one.
    if (Ieee80211::HasRadio()) {
        network_count = Ieee80211::Scan(networks, NET_MAX_WIFI_NETS);
    } else {
        network_count = 0;
    }
    connected_index = -1;

    if (was_connected && Ieee80211::State() == Ieee80211::SUPP_HANDSHAKE_DONE) {
        for (int i = 0; i < network_count; i++) {
            if (neq(networks[i].ssid, keep_ssid)) {
                connected_index = i;
                networks[i].connected = true;
                networks[i].signal_strength = Ieee80211::GetSignal();
                break;
            }
        }
    }
    state = connected_index >= 0 ? WIFI_CONNECTED : WIFI_DISCONNECTED;
    return true;
}

bool WiFi::Connect(const char* ssid, const char* password) {
    SpinLockCpuGuard wifi_guard(g_wifi_lock);
    return ConnectInternal(ssid, password, true);
}

bool WiFi::ConnectInternal(const char* ssid, const char* password, bool notify) {
    if (state == WIFI_OFF || DetectedLink() != LINK_WIFI) return false;
    if (!ssid || !ssid[0]) return false;
    WiFiSecurity sec = WIFI_WPA2;
    for (int i = 0; i < network_count; i++) if (neq(networks[i].ssid, ssid)) { sec = networks[i].security; break; }

    if (g_kld_owned) {
        // a typed passphrase is saved first (encrypted); a known network uses
        // its saved one. then the container gets the RAM-only handoff.
        for (int i = 0; i < (int)sizeof(g_join_old_psk); i++) ((volatile char*)g_join_old_psk)[i] = 0;
        if (password && password[0]) {
            // a slip of the finger must not cost the password that worked
            if (WifiStore::Has(ssid)) WifiStore::Passphrase(ssid, g_join_old_psk, (int)sizeof(g_join_old_psk));
            if (neq(g_join_old_psk, password)) g_join_old_psk[0] = 0;
            if (!WifiStore::Save(ssid, password, (uint8_t)sec)) return false;
        } else if (!WifiStore::Has(ssid)) {
            if (sec != WIFI_OPEN || !WifiStore::Save(ssid, "", (uint8_t)WIFI_OPEN)) return false;
        }
        if (!WifiStore::HandoffToKld(ssid)) return false;
        g_join_by_hand = notify;
        if (notify) {
            rec_reset(); join_reset();
            g_join_leave = false;
            g_join_last_up[0] = 0;
            if (neq(g_join_refused, ssid)) g_join_refused[0] = 0;
        }
        g_join_tries++;
        g_join_why[0] = 0;
        KVFS::Unlink("/system/run/kld/wifi_state");   // the answer to the last join is not this one's
        kld_write_ctl("connect\n");
        ncpy(g_kld_target, ssid, (int)sizeof(g_kld_target));
        g_kld_connect_ms = Timer::GetRealMs();
        state = WIFI_CONNECTING;
        return true;
    }
    // a known network without a typed passphrase: use the saved one.
    char stored[64];
    stored[0] = 0;
    if ((!password || !password[0]) && WifiStore::Passphrase(ssid, stored, (int)sizeof(stored)))
        password = stored;

    // drives the 802.11 stack through the registered vendor radio: auth, association,
    // then the wpa2 4-way handshake. it only succeeds with a registered radio and hardware.
    if (Ieee80211::HasRadio()) {
        state = WIFI_CONNECTING;
        uint8_t bssid[6] = {0};
        bool ok = Ieee80211::Connect(ssid, password ? password : "", bssid);
        if (!ok) {
            for (int i = 0; i < (int)sizeof(stored); i++) ((volatile char*)stored)[i] = 0;
            state = WIFI_DISCONNECTED;
            if (notify) {
                NotificationManager::Post("Network", "wifi connect failed",
                                          NotificationManager::ICON_WARNING, 3000);
            }
            return false;
        }

        // associate succeeded + keys installed. reflect it in our network list
        // (locate the ssid from the last scan, or synthesize a minimal entry).
        connected_index = -1;
        for (int i = 0; i < network_count; i++) {
            if (neq(networks[i].ssid, ssid)) { connected_index = i; break; }
        }
        if (connected_index < 0 && network_count < NET_MAX_WIFI_NETS) {
            connected_index = network_count++;
            ncpy(networks[connected_index].ssid, ssid, NET_MAX_SSID);
            networks[connected_index].security = WIFI_WPA2;
            networks[connected_index].channel = 0;
        }
        if (connected_index >= 0) {
            networks[connected_index].connected = true;
            for (int i = 0; i < 6; i++) networks[connected_index].bssid.bytes[i] = bssid[i];
            networks[connected_index].signal_strength = Ieee80211::GetSignal();
        }
        state = WIFI_CONNECTED;

        // remember the credentials so the network process can rejoin this ap
        // after a deauth, roam or radio reset.
        ncpy(saved_ssid, ssid, (int)sizeof(saved_ssid));
        ncpy(saved_pass, password ? password : "", (int)sizeof(saved_pass));
        have_saved = true;
        reconnect_tries = 0;
        reconnect_backoff_ms = 2000;
        reconnect_at_ms = 0;

        // bring the wlan0 interface up so the ip stack will route over it. the link layer
        // and ccmp keys are established here; obtaining an ip address is the dhcp
        // client's job. this marks the carrier up, not an ip.
        NetworkInterface* wlan = Network::GetInterface("wlan0");
        if (wlan) wlan->state = NIC_UP;

        NotificationManager::Post("Network", ssid,
                                  NotificationManager::ICON_SUCCESS, 3000);
        SerialLogger::Log("WiFi: associated + 4-way handshake complete on wlan0\r\n");
        // a network that worked is remembered (encrypted).
        WifiStore::Save(ssid, password ? password : "", (uint8_t)sec);
        for (int i = 0; i < (int)sizeof(stored); i++) ((volatile char*)stored)[i] = 0;
        return true;
    }
    for (int i = 0; i < (int)sizeof(stored); i++) ((volatile char*)stored)[i] = 0;

    // no registered radio, so it cannot associate.
    SerialLogger::Log("WiFi: no 802.11 radio registered; cannot connect\r\n");
    return false;
}

bool WiFi::Disconnect() {
    SpinLockCpuGuard wifi_guard(g_wifi_lock);
    if (g_kld_owned) {
        rec_reset(); join_reset();
        g_join_leave = true; g_join_last_up[0] = 0; g_link_up_ms = g_link_down_ms = 0;
        KVFS::Unlink("/system/run/kld/wifi_state");
        kld_write_ctl("disconnect\n");
        WifiStore::ClearHandoff();
        if (connected_index >= 0) { networks[connected_index].connected = false; connected_index = -1; }
        state = WIFI_DISCONNECTED;
        g_kld_target[0] = 0;
        return true;
    }
    // tear the real link down (deauth + stop the radio) if one is up.
    if (Ieee80211::HasRadio()) Ieee80211::Disconnect();
    NetworkInterface* wlan = Network::GetInterface("wlan0");
    if (wlan) wlan->state = NIC_DOWN;

    if (connected_index >= 0) {
        networks[connected_index].connected = false;
        connected_index = -1;
    }
    state = WIFI_DISCONNECTED;
    // user asked to leave: forget the credentials so the auto-reconnect tick
    // does not immediately join it again.
    have_saved = false;
    saved_ssid[0] = saved_pass[0] = 0;
    reconnect_at_ms = 0;
    reconnect_tries = 0;
    // wifi link went down.
    NotificationManager::Post("Network", "wifi disconnected",
                              NotificationManager::ICON_WARNING, 3000);
    return true;
}

// a live association disappeared (deauth, beacon loss, radio reset). tear the
// local state down but keep the credentials, then let Tick rejoin with backoff.
//
void WiFi::DropLink(const char* why) {
    bool was_up = (state == WIFI_CONNECTED || connected_index >= 0);
    if (Ieee80211::HasRadio()) Ieee80211::Disconnect();
    NetworkInterface* wlan = Network::GetInterface("wlan0");
    if (wlan) wlan->state = NIC_DOWN;
    if (connected_index >= 0) {
        networks[connected_index].connected = false;
        connected_index = -1;
    }
    state = WIFI_DISCONNECTED;
    reconnect_tries = 0;
    reconnect_backoff_ms = 2000;
    reconnect_at_ms = Timer::GetTicks() + reconnect_backoff_ms;
    SerialLogger::Log("[wifi] link lost: ");
    SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
    if (was_up) {
        NotificationManager::Post("Network", "wifi connection lost",
                                  NotificationManager::ICON_WARNING, 3000);
    }
}

void WiFi::SetAutoReconnect(bool on) {
    auto_reconnect = on;
    if (on) reconnect_at_ms = 0;
}

bool WiFi::AutoReconnect() { return auto_reconnect; }

// the container says "connected": "<ssid>\t<dbm>".
void WiFi::LinkConnected(uint32_t ms, const char* q, bool fixing) {
    g_kld_radio_dead = g_kld_switch_off = false;
    g_kld_no_fw = false;
    char nm[NET_MAX_SSID]; int nl = 0;
    while (*q && *q != '\t' && nl < NET_MAX_SSID - 1) nm[nl++] = *q++;
    nm[nl] = 0;
    int dbm = (*q == '\t') ? kld_atoi(q + 1, nullptr) : -60;
    if (state != WIFI_CONNECTED && !fixing) {
        WifiStore::ClearHandoff();
        if (nm[0]) WifiStore::Touch(nm);
        const uint32_t down = g_link_down_ms ? ms - g_link_down_ms : 0;
        SerialLogger::Log("[wifi] link up: back_after_ms="); SerialLogger::LogDec((int)down);
        SerialLogger::Log(" tries="); SerialLogger::LogDec(g_join_tries);
        SerialLogger::Log(" drops="); SerialLogger::LogDec((int)g_link_drops);
        SerialLogger::Log(" dbm="); SerialLogger::LogDec(dbm);
        link_log_mem();
        // a link that is back within seconds is no news
        if (g_join_by_hand || !g_link_down_ms || down > 10000u)
            NotificationManager::Post("Network", nm[0] ? nm : "Wi-Fi connected",
                                      NotificationManager::ICON_SUCCESS, 3000);
        g_link_up_ms = nz(ms);
        g_link_down_ms = 0;
        g_join_by_hand = false;
        join_reset();
        ncpy(g_join_last_up, nm, (int)sizeof(g_join_last_up));
        g_join_refused[0] = 0;
        for (int i = 0; i < (int)sizeof(g_join_old_psk); i++) ((volatile char*)g_join_old_psk)[i] = 0;
        g_kld_worked = true;
        g_kld_reload_ms = 0; g_kld_reload_wait = 5000;
    }
    state = WIFI_CONNECTED;
    connected_index = -1;
    for (int i = 0; i < network_count; i++) {
        networks[i].connected = neq(networks[i].ssid, nm);
        if (networks[i].connected) { connected_index = i; networks[i].signal_strength = dbm; }
    }
    if (connected_index < 0 && network_count < NET_MAX_WIFI_NETS && nm[0]) {
        connected_index = network_count++;
        WiFiNetwork& w = networks[connected_index];
        for (int k = 0; k < (int)sizeof(w); k++) ((char*)&w)[k] = 0;
        ncpy(w.ssid, nm, NET_MAX_SSID);
        w.signal_strength = dbm; w.security = WIFI_WPA2; w.connected = true;
    }
}

// "disconnected\t<802.11 reason>\t<ap|card>" on a link that was up.
void WiFi::LinkLost(uint32_t ms, const char* why) {
    char w[24]; int k = 0;
    for (; why[k] && k < 23; k++) w[k] = why[k] == '\t' ? ':' : why[k];
    w[k] = 0;
    if (connected_index >= 0) networks[connected_index].connected = false;
    connected_index = -1;
    state = WIFI_DISCONNECTED;
    link_log_drop(ms, w);
    join_reset();
    g_kld_scan_ms = nz(ms);        // the join comes first, a scan for the list would hold it up
    // five drops within three minutes: a card in this state is better started afresh
    const uint32_t old = g_link_drop_at[g_link_drops % 4];
    g_link_drop_at[g_link_drops % 4] = nz(ms);
    if (old && ms - old < 180000u) {
        for (uint32_t& d : g_link_drop_at) d = 0;
        if (kld_fresh_driver("five drops in three minutes")) return;
    }
    join_later(ms, 500);
}

// a join that did not work, or a driver that is not there. every way out of here leads to
// another try.
void WiFi::LinkFailed(uint32_t ms, const char* why, bool fixing) {
    const bool joining = state == WIFI_CONNECTING && !fixing;
    const bool by_hand = joining && g_join_by_hand;
    const bool was_up = state == WIFI_CONNECTED && !fixing;
    WifiStore::ClearHandoff();
    if (connected_index >= 0) networks[connected_index].connected = false;
    connected_index = -1;
    state = WIFI_DISCONNECTED;
    if (was_up) link_log_drop(ms, why);
    if (joining) {
        ncpy(g_join_why, why[0] ? why : "failed", (int)sizeof(g_join_why));
        SerialLogger::Log("[wifi] join failed: why="); SerialLogger::Log(g_join_why);
        link_log_mem();
        g_join_by_hand = false;
    }
    if (neq(why, "driver")) {      // the supervisor starts the next one
        g_kld_radio_dead = true;
        return;
    }
    if (neq(why, "switch")) {      // the driver says "disconnected" when it is on again
        if (!g_kld_switch_off) {
            g_kld_switch_off = true;
            SerialLogger::Log("[wifi] the radio switch of this computer is off\r\n");
            NotificationManager::Post("Wi-Fi", "Wi-Fi is off by the switch or key of this computer",
                                      NotificationManager::ICON_WARNING, 5000);
        }
        return;
    }
    if (neq(why, "fw") && !g_kld_worked) {
        // no firmware for the card: say so once, with the way out
        if (!g_kld_no_fw && !g_kld_fw_restart) {
            g_kld_no_fw = true;
            NotificationManager::Post("Wi-Fi", "Firmware is missing. Plug in a cable, then Settings > Network > Get firmware",
                                      NotificationManager::ICON_WARNING, 9000);
            SerialLogger::Log("[wifi] firmware missing, notification posted\r\n");
        }
        return;
    }
    if (neq(why, "card") || neq(why, "fw")) {
        // the card did not come up, which was taken for a missing driver file ("fw") and ended
        // wi-fi until the next start of the machine.
        if (!g_kld_reload_ms) {
            g_rec_stage = REC_WATCH; g_rec_hwrestart = false; g_rec_probe_ms = 0;
            g_kld_reload_ms = nz(ms + g_kld_reload_wait);
            SerialLogger::Log("[wifi] the card did not come up, driver start in ms="); SerialLogger::LogDec((int)g_kld_reload_wait);
            link_log_mem();
            g_kld_reload_wait = g_kld_reload_wait >= 30000u ? 60000u : g_kld_reload_wait * 2u;
        }
        return;
    }
    if (!joining) return;
    const bool auth = neq(why, "auth");
    if (auth) {
        g_join_auth_bad++;
        if (by_hand) {
            NotificationManager::Post("Wi-Fi", "Wrong password. Check the password and try again",
                                      NotificationManager::ICON_WARNING, 5000);
            SerialLogger::Log("[wifi] wrong password, notification posted\r\n");
            if (g_join_old_psk[0]) {
                WifiStore::Save(g_kld_target, g_join_old_psk, (uint8_t)WIFI_WPA2);
                SerialLogger::Log("[wifi] the password saved before is back\r\n");
            } else ncpy(g_join_refused, g_kld_target, (int)sizeof(g_join_refused));
            for (int i = 0; i < (int)sizeof(g_join_old_psk); i++) ((volatile char*)g_join_old_psk)[i] = 0;
            join_later(ms, 5000);
            return;
        }
        // a lost frame of the handshake on a weak signal looks just like a wrong password:
        // only three in a row count, and even then it is asked again now and then
        if (g_join_auth_bad >= 3) {
            if (g_join_auth_bad == 3)
                NotificationManager::Post("Wi-Fi", "The router refuses the saved password. Was it changed?",
                                          NotificationManager::ICON_WARNING, 8000);
            join_later(ms, 300000u);
            return;
        }
    } else if (neq(why, "security")) {
        // an answer about the network, not about the card or the password
        if (by_hand)
            NotificationManager::Post("Wi-Fi", "This network only offers WPA3 or an old security that Kurono cannot use yet",
                                      NotificationManager::ICON_WARNING, 8000);
        SerialLogger::Log("[wifi] the network offers no security we can do\r\n");
        join_later(ms, 60000u);
        return;
    } else if (by_hand) {
        const bool nf = neq(why, "notfound");
        NotificationManager::Post(nf ? "Wi-Fi" : "Network", nf ? "The network was not found" : "Could not join the network, trying again",
                                  NotificationManager::ICON_WARNING, 4000);
        SerialLogger::Log(nf ? "[wifi] network not found, notification posted\r\n" : "[wifi] join failed, notification posted\r\n");
    }
    // the card or its driver failed, not the router: after three in a row a fresh driver.
    // "not found" counts when the card hears no network at all.
    const bool card = neq(why, "timeout") || neq(why, "busy") || neq(why, "silent") || (neq(why, "notfound") && network_count == 0);
    g_join_card_bad = card ? g_join_card_bad + 1 : 0;
    const bool silent = neq(why, "silent");
    if (g_join_card_bad >= 3 || silent) {
        g_join_card_bad = 0;
        if (kld_fresh_driver(silent ? "no answer to a join" : "three joins failed")) { g_join_at_ms = 0; return; }
    }
    join_later(ms, g_join_wait);
    g_join_wait = g_join_wait >= 16000u ? 30000u : g_join_wait * 2u;
}

// joins a saved network whenever the link is down.
void WiFi::JoinTick(uint32_t ms) {
    if (state != WIFI_DISCONNECTED || !auto_reconnect || g_join_leave || g_kld_no_fw || g_kld_radio_dead || g_kld_switch_off || g_fresh_fam ||
        g_kld_reload_ms || g_kld_silent_ms || rec_busy()) return;
    const char* vis[NET_MAX_WIFI_NETS];
    int nv = 0;
    bool last_seen = false;
    for (int i = 0; i < network_count; i++) {
        if (neq(networks[i].ssid, g_join_refused)) continue;
        if (g_join_last_up[0] && neq(networks[i].ssid, g_join_last_up)) last_seen = true;
        vis[nv++] = networks[i].ssid;
    }
    // the router was away and is in the newest list again: no need to wait the pause out
    const bool back = last_seen && neq(g_join_why, "notfound");
    if (g_join_at_ms && (int32_t)(ms - g_join_at_ms) < 0 && !back) return;
    char best[NET_MAX_SSID];
    best[0] = 0;
    // the network that was up a moment ago needs no list, the join looks for it itself.
    // after some tries another saved one that is in sight is as good.
    if (g_join_last_up[0] && WifiStore::Has(g_join_last_up) && (last_seen || g_join_tries < 3 || !nv)) ncpy(best, g_join_last_up, (int)sizeof(best));
    else if (!nv || !WifiStore::BestAutoJoin(vis, nv, best)) best[0] = 0;
    if (!best[0]) return;
    if (!ConnectInternal(best, nullptr, false)) join_later(ms, 30000);
}

void WiFi::Tick() {
    SpinLockCpuGuard wifi_guard(g_wifi_lock);
    WifiStore::Tick();
    if (DetectedLink() != LINK_WIFI) return;
    uint32_t now = Timer::GetTicks();

    if (g_kld_owned) {
        uint32_t ms = Timer::GetRealMs();
        if (ms - g_kld_poll_ms < 500u) return;
        g_kld_poll_ms = ms;
        if (state == WIFI_OFF) return;
        if (kld_old_driver_ending(ms)) return;
        if (WifiStore::TakeLaidAside())
            NotificationManager::Post("Wi-Fi", "The saved passwords belong to another computer or disk. Type yours once more",
                                      NotificationManager::ICON_INFO, 10000);
        // while we repair the link the old "connected" answer does not count.
        bool fixing = rec_busy();
        // fresh scan results (the container rewrites wifi_scan).
        char keep[NET_MAX_SSID];
        ncpy(keep, connected_index >= 0 ? networks[connected_index].ssid : "", (int)sizeof(keep));
        int n = kld_read_scan(networks, NET_MAX_WIFI_NETS, keep);
        if (n >= 0) {
            network_count = n;
            connected_index = -1;
            for (int i = 0; i < n; i++) if (networks[i].connected) connected_index = i;
            static bool healthy;
            if (!healthy) {
                healthy = true;
                HwTrial::St hs;
                if (HwTrial::GetState("wifi", &hs) && hs.marked) HwTrial::Healthy("wifi");
            }
        }
        // the container's verdict.
        char st[96];
        int sn = KVFS::ReadFile("/system/run/kld/wifi_state", st, sizeof(st) - 1);
        if (sn > 0) {
            g_kld_silent_ms = 0;
            st[sn] = 0;
            for (int i = 0; i < sn; i++) if (st[i] == '\n') { st[i] = 0; break; }
            const char* tab = st; while (*tab && *tab != '\t') tab++;
            char word[16]; int wl = 0;
            for (const char* q = st; q < tab && wl < 15; q++) word[wl++] = *q;
            word[wl] = 0;
            const char* why = *tab ? tab + 1 : "";
            if (neq(word, "connected") && g_join_leave) {
                // the user left. this is the scan before it, or the order was lost.
                if (ms - g_kld_connect_ms > 5000u) { g_kld_connect_ms = ms; kld_write_ctl("disconnect\n"); }
            } else if (neq(word, "connected")) {
                LinkConnected(ms, why, fixing);
            } else if (neq(word, "failed")) {
                LinkFailed(ms, why, fixing);
            } else if (neq(word, "disconnected")) {
                g_kld_worked = true;
                // a new driver is ready after the old one: back to the network at once
                if (g_kld_radio_dead || g_kld_switch_off) { g_kld_radio_dead = g_kld_switch_off = false; g_join_at_ms = 0; }
                // while the card restarts "gone" is an answer too: it did not keep the link
                if (g_rec_hwrestart && g_rec_stage == REC_WATCH && *why) { g_rec_hwrestart = false; g_rec_probe_ms = 0; state = WIFI_CONNECTED; fixing = false; }
                if (state == WIFI_CONNECTED && !fixing) LinkLost(ms, why);
                // it took the order (the passphrase file is gone) and knows nothing of it
                else if (state == WIFI_CONNECTING && !rec_busy() && ms - g_kld_connect_ms > 2000u &&
                         !KVFS::Exists("/system/run/kld/wifi.conf")) LinkFailed(ms, "busy", false);
            } else if (neq(word, "connecting")) {
                g_kld_radio_dead = false;
            }
        } else {
            if (!g_kld_silent_ms) g_kld_silent_ms = nz(ms);
            // the order to join was deleted unread: one file holds one order, and the driver
            // removes it after reading it. the passphrase file is still there then.
            if (state == WIFI_CONNECTING && ms - g_kld_connect_ms > 2000u && KVFS::Exists("/system/run/kld/wifi.conf") &&
                !KVFS::Exists("/system/run/kld/wifi_ctl")) {
                SerialLogger::Log("[wifi] the order to join got lost, given again\r\n");
                kld_write_ctl("connect\n");
            } else if (state == WIFI_CONNECTING && !rec_busy() && ms - g_kld_connect_ms > 6000u && !KVFS::Exists("/system/run/kld/wifi.conf") &&
                       !KVFS::Exists("/system/run/kld/wifi_ctl")) {
                // taken, but it says "connecting" at once when it works on it
                LinkFailed(ms, "busy", false);
            }
        }
        RecoverTick(ms);
        // the menu bar says connecting until the link really moves again.
        if (rec_busy() && state == WIFI_CONNECTED) state = WIFI_CONNECTING;
        else if (!rec_busy() && fixing && state == WIFI_CONNECTING) state = WIFI_CONNECTED;
        // no answer at all: a join takes 20 s to scan, 10 to associate, 15 for the keys
        if (!rec_busy() && state == WIFI_CONNECTING && ms - g_kld_connect_ms > 75000u) LinkFailed(ms, "silent", false);
        if (g_kld_reload_ms && (int32_t)(ms - g_kld_reload_ms) >= 0) {
            g_kld_reload_ms = 0;
            kld_fresh_driver("the card did not come up");
        }
        // a driver that runs but never says a word: its card start can hang
        if (g_kld_silent_ms && !rec_busy() && state != WIFI_CONNECTING && ms - g_kld_silent_ms > 150000u) {
            state = WIFI_DISCONNECTED;
            kld_fresh_driver("no word from it for 150 s");
        }
        JoinTick(ms);
        // no scans of our own while the link is up: both card restarts seen on my laptop
        // came in the middle of the one we made every 30 s. the lists ask for theirs.
        if ((g_kld_scan_ms == 0 || ms - g_kld_scan_ms > (g_link_down_ms ? 15000u : 30000u)) &&
            state == WIFI_DISCONNECTED && !g_kld_no_fw && !g_kld_radio_dead && !g_fresh_fam) {
            kld_write_ctl("scan\n");
            g_kld_scan_ms = nz(ms);
        }
        if (ms - g_link_health_ms > 300000u) {
            g_link_health_ms = ms;
            SerialLogger::Log("[wifi] state="); SerialLogger::Log(StateString());
            SerialLogger::Log(" up_s="); SerialLogger::LogDec(g_link_up_ms ? (int)((ms - g_link_up_ms) / 1000u) : 0);
            SerialLogger::Log(" drops="); SerialLogger::LogDec((int)g_link_drops);
            SerialLogger::Log(" reloads="); SerialLogger::LogDec((int)g_link_reloads);
            link_log_mem();
        }
        return;
    }

    if (state == WIFI_OFF) return;
    if (state == WIFI_CONNECTING || state == WIFI_SCANNING) return;

    if (state == WIFI_CONNECTED) {
        if (!Ieee80211::HasRadio() ||
            Ieee80211::State() != Ieee80211::SUPP_HANDSHAKE_DONE) {
            DropLink("association lost");
            return;
        }
        // keep the cached rssi fresh for the status page and signal bars.
        if (connected_index >= 0) {
            networks[connected_index].signal_strength = Ieee80211::GetSignal();
        }
        return;
    }

    if (!auto_reconnect || !have_saved || !saved_ssid[0]) return;
    if ((int32_t)(now - reconnect_at_ms) < 0) return;

    reconnect_tries++;
    SerialLogger::Log("[wifi] reconnect attempt ");
    SerialLogger::LogDec((int)reconnect_tries);
    SerialLogger::Log(" ssid ");
    SerialLogger::Log(saved_ssid);
    SerialLogger::Log("\r\n");
    if (ConnectInternal(saved_ssid, saved_pass, false)) {
        reconnect_tries = 0;
        reconnect_backoff_ms = 2000;
        reconnect_at_ms = 0;
        SerialLogger::Log("[wifi] reconnected\r\n");
        return;
    }
    // capped exponential backoff: 2, 4, 8, 16, 32, 60 seconds.
    if (reconnect_backoff_ms < 60000) reconnect_backoff_ms *= 2;
    if (reconnect_backoff_ms > 60000) reconnect_backoff_ms = 60000;
    reconnect_at_ms = Timer::GetTicks() + reconnect_backoff_ms;
    SerialLogger::Log("[wifi] reconnect failed, next in ");
    SerialLogger::LogDec((int)(reconnect_backoff_ms / 1000));
    SerialLogger::Log("s\r\n");
}

WiFiState WiFi::GetState() { return state; }
WiFiNetwork* WiFi::GetNetworks() { return networks; }
int WiFi::GetNetworkCount() { return network_count; }

WiFiNetwork* WiFi::GetConnectedNetwork() {
    return connected_index >= 0 ? &networks[connected_index] : nullptr;
}

int WiFi::GetSignalStrength() {
    // prefer the live radio rssi when associated; else the cached scan value.
    if (connected_index >= 0 && Ieee80211::HasRadio() &&
        Ieee80211::State() == Ieee80211::SUPP_HANDSHAKE_DONE) {
        return Ieee80211::GetSignal();
    }
    return connected_index >= 0 ? networks[connected_index].signal_strength : -100;
}

const char* WiFi::StateString() {
    switch (state) {
        case WIFI_OFF: return "OFF";
        case WIFI_SCANNING: return "Scanning...";
        case WIFI_CONNECTING: return "Connecting...";
        case WIFI_CONNECTED: return "Connected";
        case WIFI_DISCONNECTED: return "Disconnected";
        case WIFI_ERROR: return "Error";
    }
    return "Unknown";
}

void WiFi::RegisterCommands(void* shell_ptr) {
    KuronoShell* sh = (KuronoShell*)shell_ptr;
    sh->RegisterCommand("wifi",     "WiFi management",         ENV_KURONO, "network", (ShellCmdHandler)cmd_wifi);
    sh->RegisterCommand("iwconfig", "Wireless config (Linux)", ENV_LINUX,  "network", (ShellCmdHandler)cmd_iwconfig);
    sh->RegisterCommand("nmcli",    "NetworkManager CLI",      ENV_LINUX,  "network", (ShellCmdHandler)cmd_nmcli);
}

int WiFi::cmd_wifi(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int p = 0;

    if (argc < 2) {
        p = na(out, p, mx, "WiFi: ");
        p = na(out, p, mx, StateString());
        p = nac(out, p, mx, '\n');
        if (connected_index >= 0) {
            p = na(out, p, mx, "SSID: ");
            p = na(out, p, mx, networks[connected_index].ssid);
            p = na(out, p, mx, "  Signal: ");
            p = nai(out, p, mx, networks[connected_index].signal_strength);
            p = na(out, p, mx, " dBm\n");
        }
        p = na(out, p, mx, "\nUsage: wifi scan|connect|disconnect|on|off\n");
        return p;
    }

    if (neq(argv[1], "on")) {
        if (!Enable()) return na(out, 0, mx, "No native WiFi radio is available in this environment.\n");
        return na(out, 0, mx, "WiFi enabled.\n");
    }
    if (neq(argv[1], "off")) {
        Disable();
        return na(out, 0, mx, "WiFi disabled.\n");
    }

    if (neq(argv[1], "scan")) {
        if (!Scan()) {
            if (DetectedLink() != LINK_WIFI) {
                return na(out, 0, mx, "No native WiFi radio is available in this environment.\n");
            }
            return na(out, 0, mx, "WiFi is off. Use: wifi on\n");
        }
        p = Cli::Title(out, p, mx, "Wi-Fi networks");
        if (network_count == 0) p = Cli::Note(out, p, mx, "nothing in range");
        for (int i = 0; i < network_count; i++) {
            WiFiNetwork& n = networks[i];
            int bars = (n.signal_strength > -40) ? 4 : (n.signal_strength > -55) ? 3 :
                       (n.signal_strength > -70) ? 2 : (n.signal_strength > -85) ? 1 : 0;
            static const char* const BAR[4] = {"▂", "▄", "▆", "█"};
            p = Cli::Put(out, p, mx, "  ");
            p = Cli::Dot(out, p, mx, n.connected ? Cli::GOOD : Cli::PLAIN);
            p = Cli::Put(out, p, mx, " ");
            p = Cli::Col(out, p, mx, n.ssid, 26);
            for (int b = 0; b < bars; b++) p = Cli::Put(out, p, mx, BAR[b]);
            for (int b = bars; b < 4; b++) p = Cli::Dim(out, p, mx, "▁");
            p = Cli::Put(out, p, mx, "  ");

            const char* sec = "open";
            if (n.security == WIFI_WEP)  sec = "WEP";
            if (n.security == WIFI_WPA)  sec = "WPA";
            if (n.security == WIFI_WPA2) sec = "WPA2";
            if (n.security == WIFI_WPA3) sec = "WPA3";
            p = Cli::Col(out, p, mx, sec, 6);
            p = Cli::Code(out, p, mx, "\033[90m");
            p = Cli::Put(out, p, mx, "ch ");
            p = Cli::Num(out, p, mx, n.channel);
            p = Cli::Put(out, p, mx, n.channel < 10 ? "    " : n.channel < 100 ? "   " : "  ");
            p = Cli::Num(out, p, mx, n.signal_strength);
            p = Cli::Put(out, p, mx, " dBm");
            p = Cli::Code(out, p, mx, "\033[0m");
            p = Cli::Put(out, p, mx, "\n");
        }
        p = Cli::Put(out, p, mx, "\n");
        return p;
    }

    // how the join asked for before is going, for the terminal client that waits
    if (neq(argv[1], "result")) {
        const char* why = "";
        const int r = JoinResult(&why);
        if (r > 0) {
            p = na(out, p, mx, "Connected to ");
            p = na(out, p, mx, connected_index >= 0 ? networks[connected_index].ssid : "the network");
            const uint32_t ip = TCPStack::GetIP();
            if (ip) {
                p = na(out, p, mx, ", address ");
                for (int i = 3; i >= 0; i--) { p = nai(out, p, mx, (int)((ip >> (i * 8)) & 0xFF)); if (i) p = nac(out, p, mx, '.'); }
            }
            p = nac(out, p, mx, '\n');
        } else if (r == 0) {
            p = na(out, p, mx, "Connecting\n");
            KuronoShell::SetExitStatus(3);
        } else {
            p = na(out, p, mx, neq(why, "auth") ? "The router refused the password.\n"
                             : neq(why, "notfound") ? "The network was not found.\n"
                             : neq(why, "refused") ? "The router refused the connection.\n"
                             : neq(why, "security") ? "This network only offers WPA3 or an old security that Kurono cannot use yet.\n"
                             : neq(why, "fw") ? "The card's firmware is missing: Settings > Network > Get firmware.\n"
                             : neq(why, "driver") ? "The Wi-Fi driver is starting again, try once more in a moment.\n"
                             : state == WIFI_OFF ? "Wi-Fi is off. Use: wifi on\n"
                             : why[0] ? "The connection did not come up in time.\n" : "Not connected.\n");
            KuronoShell::SetExitStatus(1);
        }
        return p;
    }

    if (neq(argv[1], "connect")) {
        if (argc < 3) return na(out, 0, mx, "Usage: wifi connect <SSID>   (asks for the password; a saved network needs none)\n");
        const char* pwd = (argc >= 4) ? argv[3] : "";
        // two lines, name and password, so neither stands in a command line
        static char fbuf[256];
        const char* ssid_arg = argv[2];
        if (neq(argv[2], "--file")) {
            const int fn = argc >= 4 ? KVFS::ReadFile(argv[3], fbuf, sizeof(fbuf) - 1) : -1;
            if (fn <= 0) { KuronoShell::SetExitStatus(1); return na(out, 0, mx, "wifi connect --file: cannot read the file\n"); }
            fbuf[fn] = 0;
            char* e = fbuf; while (*e && *e != '\n') e++;
            char* pw = e; if (*pw) *pw++ = 0;
            char* q = pw; while (*q && *q != '\n') q++;
            *q = 0;
            ssid_arg = fbuf; pwd = pw;
        }
        struct Wipe { ~Wipe() { for (int i = 0; i < (int)sizeof(fbuf); i++) ((volatile char*)fbuf)[i] = 0; } } wipe;
        if (DetectedLink() != LINK_WIFI) {
            KuronoShell::SetExitStatus(1);
            return na(out, 0, mx, "No native WiFi radio is available in this environment.\n");
        }
        if (state == WIFI_OFF) { KuronoShell::SetExitStatus(1); return na(out, 0, mx, "Wi-Fi is off. Use: wifi on\n"); }
        // nobody would pick the order up
        if (g_kld_owned && (g_kld_no_fw || g_kld_radio_dead)) {
            KuronoShell::SetExitStatus(1);
            return na(out, 0, mx, g_kld_no_fw ? "The card's firmware is missing: Settings > Network > Get firmware.\n"
                                              : "The Wi-Fi driver is starting again, try once more in a moment.\n");
        }
        if ((!pwd || !pwd[0]) && g_kld_owned && !WifiStore::Has(ssid_arg)) {
            bool open = false;
            for (int i = 0; i < network_count; i++) if (neq(networks[i].ssid, ssid_arg)) open = networks[i].security == WIFI_OPEN;
            if (!open) { KuronoShell::SetExitStatus(4); return na(out, 0, mx, "This network needs a password.\n"); }
        }
        if (Connect(ssid_arg, pwd)) {
            // the kld radio only starts the join here
            p = na(out, p, mx, state == WIFI_CONNECTED ? "✓ Connected to " : "Connecting to ");
            p = na(out, p, mx, ssid_arg);
            p = nac(out, p, mx, '\n');
        } else {
            KuronoShell::SetExitStatus(1);
            p = na(out, p, mx, "✗ Failed to connect to ");
            p = na(out, p, mx, ssid_arg);
            p = nac(out, p, mx, '\n');
        }
        return p;
    }

    if (neq(argv[1], "disconnect")) {
        Disconnect();
        return na(out, 0, mx, "WiFi disconnected.\n");
    }

    return na(out, 0, mx, "Unknown wifi command. Use: scan|connect|disconnect|on|off\n");
}

int WiFi::cmd_iwconfig(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    if (DetectedLink() != LINK_WIFI && !KldBridge()) return na(out, 0, mx, "no wireless interface.\n");
    p = na(out, p, mx, "wlan0     IEEE 802.11  ");
    if (connected_index >= 0 && state == WIFI_CONNECTED) {
        const WiFiNetwork& n = networks[connected_index];
        p = na(out, p, mx, "ESSID:\"");
        p = na(out, p, mx, n.ssid);
        p = na(out, p, mx, "\"\n          Mode:Managed");
        if (n.channel > 0) {
            p = na(out, p, mx, "  Channel:");
            p = nai(out, p, mx, n.channel);
        }
        bool have_bssid = false;
        for (int i = 0; i < 6; i++) if (n.bssid.bytes[i]) have_bssid = true;
        if (have_bssid) {
            p = na(out, p, mx, "  Access Point: ");
            static const char hex[] = "0123456789ABCDEF";
            for (int i = 0; i < 6; i++) {
                if (i) p = nac(out, p, mx, ':');
                p = nac(out, p, mx, hex[n.bssid.bytes[i] >> 4]);
                p = nac(out, p, mx, hex[n.bssid.bytes[i] & 0xF]);
            }
        }
        p = nac(out, p, mx, '\n');
        if (n.signal_strength != 0) {
            p = na(out, p, mx, "          Signal level=");
            p = nai(out, p, mx, n.signal_strength);
            p = na(out, p, mx, " dBm\n");
        }
    } else {
        p = na(out, p, mx, "ESSID:off/any\n");
        p = na(out, p, mx, "          Mode:Managed  Access Point: Not-Associated\n");
    }
    return p;
}

int WiFi::cmd_nmcli(void* sh, int argc, const char** argv, char* out, int mx) {
    int p = 0;
    // nmcli device wifi [list|rescan|connect SSID [password PW]] and nmcli device
    // disconnect: the wifi command does the work.
    const bool dev = argc >= 2 && (neq(argv[1], "device") || neq(argv[1], "dev") || neq(argv[1], "d"));
    if (dev && argc >= 3 && (neq(argv[2], "wifi") || neq(argv[2], "w"))) {
        const char* sub = argc >= 4 ? argv[3] : "list";
        if (neq(sub, "list") || neq(sub, "rescan")) { const char* av[] = { "wifi", "scan" }; return cmd_wifi(sh, 2, av, out, mx); }
        const bool pw = argc == 7 && neq(argv[5], "password");
        if (neq(sub, "connect") && (argc == 5 || pw || (argc == 6 && neq(argv[4], "--file")))) {
            const char* av[] = { "wifi", "connect", argv[4], pw ? argv[6] : argc == 6 ? argv[5] : "" };
            return cmd_wifi(sh, 4, av, out, mx);
        }
        KuronoShell::SetExitStatus(2);
        return na(out, 0, mx, "Usage: nmcli device wifi [list|rescan|connect <SSID> [password <password>]]\n");
    }
    if (dev && argc >= 3 && neq(argv[2], "disconnect")) { const char* av[] = { "wifi", "disconnect" }; return cmd_wifi(sh, 2, av, out, mx); }
    if (argc >= 2 && !(dev && (argc == 2 || neq(argv[2], "status")))) {
        KuronoShell::SetExitStatus(2);
        return na(out, 0, mx, "nmcli here knows: device [status], device wifi [list|rescan|connect <SSID> [password <password>]], device disconnect\n");
    }
    {
        p = na(out, p, mx, "DEVICE  TYPE      STATE        CONNECTION\n");
        if (E1000::IsDetected()) {
            p = na(out, p, mx, WiredUp() ? "eth0    ethernet  connected    Wired\n"
                                         : "eth0    ethernet  unavailable  --\n");
        }
        if (DetectedLink() == LINK_WIFI || KldBridge()) {
            bool up = connected_index >= 0 && state == WIFI_CONNECTED;
            p = na(out, p, mx, "wlan0   wifi      ");
            p = na(out, p, mx, up ? "connected    " : "disconnected ");
            p = na(out, p, mx, up ? networks[connected_index].ssid : "--");
            p = nac(out, p, mx, '\n');
        }
        p = na(out, p, mx, "lo      loopback  unmanaged    --\n");
    }
    return p;
}
