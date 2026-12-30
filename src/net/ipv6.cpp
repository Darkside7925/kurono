#include "ipv6.h"
#include "tcpip.h"
#include "network.h"
#include "../drivers/serial.h"
#include "../drivers/e1000.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"

bool ls_boot_flag(const char* token);

// see ipv6.h. state is touched from the same places as the arp cache: the receive
// path and the stack tick.

using IPv6Core::Addr;

namespace {

void cp(void* d, const void* s, int n) {
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < n; i++) a[i] = b[i];
}
void zero(void* d, int n) {
    uint8_t* a = (uint8_t*)d;
    for (int i = 0; i < n; i++) a[i] = 0;
}

struct Neighbor { Addr ip; uint8_t mac[6]; bool used; uint32_t seen_ms; };
struct Pending { bool used; Addr hop; int len; uint32_t last_ms; uint8_t tries; uint8_t frame[1514]; };

const int NEIGHBORS = 32, PENDING = 8;

bool g_on;
uint8_t g_mac[6];
Addr g_ll, g_global, g_router;
bool g_have_global, g_have_router;
uint32_t g_global_until, g_router_until;       // seconds of uptime
Addr g_onlink[4];
uint8_t g_onlink_bits[4];
int g_nonlink;
Addr g_dns[3];
int g_ndns;
uint32_t g_dns_gen;
uint32_t g_mtu = 1500;
uint32_t g_rs_ms;
int g_rs_count;
Neighbor g_nb[NEIGHBORS];
Pending g_pend[PENDING];
uint16_t g_ping_id, g_ping_seq;
volatile bool g_ping_wait, g_ping_got;
Addr g_ping_to;

uint32_t now_s() { return Timer::GetTicks() / 1000u; }

Addr all_routers() { Addr a; zero(&a, 16); a.b[0] = 0xFF; a.b[1] = 0x02; a.b[15] = 2; return a; }

bool ours(const Addr& a) {
    return IPv6Core::Eq(a, g_ll) || (g_have_global && IPv6Core::Eq(a, g_global));
}

void forget() {
    g_have_global = g_have_router = false;
    g_nonlink = g_ndns = 0;
    g_mtu = 1500;
    g_dns_gen++;
    g_rs_count = 0;
    zero(g_nb, sizeof(g_nb));
}

// the card's address can arrive late (the driver container), so follow it
void follow_mac() {
    const uint8_t* m = TCPStack::GetMAC();
    bool same = true;
    for (int i = 0; i < 6; i++) if (m[i] != g_mac[i]) same = false;
    if (same) return;
    cp(g_mac, m, 6);
    IPv6Core::LinkLocalFromMac(g_mac, &g_ll);
    forget();
}

Neighbor* neighbor(const Addr& a) {
    for (int i = 0; i < NEIGHBORS; i++)
        if (g_nb[i].used && IPv6Core::Eq(g_nb[i].ip, a)) return &g_nb[i];
    return nullptr;
}

void flush(const Addr& hop, const uint8_t* mac) {
    for (int i = 0; i < PENDING; i++) {
        Pending& p = g_pend[i];
        if (!p.used || !IPv6Core::Eq(p.hop, hop)) continue;
        cp(p.frame, mac, 6);
        Network::SendPacket("eth0", p.frame, p.len);
        p.used = false;
    }
}

// only_known: an advertisement nobody asked for does not fill the table
void learn(const Addr& a, const uint8_t* mac, bool only_known) {
    if (IPv6Core::IsZero(a) || IPv6Core::IsMulticast(a) || ours(a)) return;
    Neighbor* n = neighbor(a);
    bool asked = false;
    for (int i = 0; i < PENDING; i++)
        if (g_pend[i].used && IPv6Core::Eq(g_pend[i].hop, a)) asked = true;
    if (!n) {
        if (only_known && !asked) return;
        n = &g_nb[0];
        for (int i = 0; i < NEIGHBORS; i++) {
            if (!g_nb[i].used) { n = &g_nb[i]; break; }
            if ((int32_t)(g_nb[i].seen_ms - n->seen_ms) < 0) n = &g_nb[i];
        }
        n->used = true;
        n->ip = a;
    }
    cp(n->mac, mac, 6);
    n->seen_ms = Timer::GetTicks();
    flush(a, mac);
}

// ethernet + ipv6 header + message, the checksum filled in at sum_off
int build(uint8_t* frame, const Addr& src, const Addr& dst, uint8_t next, uint8_t hop,
          const void* msg, int len, int sum_off) {
    zero(frame, 54);
    cp(frame + 6, g_mac, 6);
    if (IPv6Core::IsMulticast(dst)) { frame[0] = frame[1] = 0x33; cp(frame + 2, dst.b + 12, 4); }
    frame[12] = 0x86; frame[13] = 0xDD;
    uint8_t* ip = frame + 14;
    ip[0] = 0x60;
    ip[4] = (uint8_t)(len >> 8); ip[5] = (uint8_t)len;
    ip[6] = next; ip[7] = hop;
    cp(ip + 8, src.b, 16);
    cp(ip + 24, dst.b, 16);
    uint8_t* body = frame + 54;
    cp(body, msg, len);
    body[sum_off] = body[sum_off + 1] = 0;
    uint16_t c = IPv6Core::Checksum(src, dst, next, body, len);
    if (next == 17 && !c) c = 0xFFFF;
    body[sum_off] = (uint8_t)(c >> 8); body[sum_off + 1] = (uint8_t)c;
    return 54 + len;
}

void send_icmp(const Addr& src, const Addr& dst, const uint8_t* mac, uint8_t hop, const uint8_t* msg, int len) {
    uint8_t frame[1514];
    if (len > 1460) return;
    int n = build(frame, src, dst, IPPROTO_ICMPV6, hop, msg, len, 2);
    if (mac) cp(frame, mac, 6);
    Network::SendPacket("eth0", frame, n);
}

void solicit(const Addr& target) {
    uint8_t m[32];
    zero(m, sizeof(m));
    m[0] = 135;
    cp(m + 8, target.b, 16);
    m[24] = 1; m[25] = 1;
    cp(m + 26, g_mac, 6);
    Addr dst;
    IPv6Core::SolicitedNode(target, &dst);
    send_icmp(g_have_global && !IPv6Core::IsLinkLocal(target) ? g_global : g_ll, dst, nullptr, 255, m, 32);
}

bool onlink(const Addr& a) {
    if (IPv6Core::IsLinkLocal(a) || IPv6Core::IsMulticast(a)) return true;
    for (int i = 0; i < g_nonlink; i++)
        if (IPv6Core::PrefixMatch(a, g_onlink[i], g_onlink_bits[i])) return true;
    return false;
}

bool reachable(const Addr& a) {
    if (IPv6Core::IsLinkLocal(a) || IPv6Core::IsMulticast(a)) return true;
    if (!g_have_global) return false;
    if (onlink(a)) return true;
    // a local-only (fc00::/7) address does not reach the internet: programs must take ipv4 at once
    if ((g_global.b[0] & 0xFE) == 0xFC && (a.b[0] & 0xE0) == 0x20) return false;
    return g_have_router;
}

// a built frame to its next hop, waiting for the neighbour when its mac is unknown
bool out(const Addr& dst, uint8_t* frame, int len) {
    if (IPv6Core::IsMulticast(dst)) return Network::SendPacket("eth0", frame, len);
    if (!onlink(dst) && !g_have_router) return false;
    Addr hop = onlink(dst) ? dst : g_router;
    if (Neighbor* n = neighbor(hop)) {
        cp(frame, n->mac, 6);
        return Network::SendPacket("eth0", frame, len);
    }
    bool asking = false;
    Pending* slot = nullptr;
    for (int i = 0; i < PENDING; i++) {
        if (!g_pend[i].used) { if (!slot) slot = &g_pend[i]; }
        else if (IPv6Core::Eq(g_pend[i].hop, hop)) asking = true;
    }
    if (!slot) return false;
    slot->used = true;
    slot->hop = hop;
    slot->len = len;
    slot->tries = 1;
    slot->last_ms = Timer::GetTicks();
    cp(slot->frame, frame, len);
    if (!asking) solicit(hop);
    return true;
}

Addr source_for(const Addr& dst) {
    return (IPv6Core::IsLinkLocal(dst) || (dst.b[0] == 0xFF && (dst.b[1] & 0x0F) <= 2) || !g_have_global)
               ? g_ll : g_global;
}

// a random interface id per boot, so the card's mac is not told to the internet
void make_global(const Addr& prefix) {
    static uint64_t iid;
    if (!iid) {
        uint32_t lo, hi;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        uint64_t x = (((uint64_t)hi << 32) | lo) ^ ((uint64_t)g_mac[3] << 40) ^ ((uint64_t)g_mac[5] << 16);
        x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
        iid = x | 1;
    }
    g_global = prefix;
    for (int i = 0; i < 8; i++) g_global.b[8 + i] = (uint8_t)(iid >> (i * 8));
    g_global.b[8] &= (uint8_t)~0x02;
}

void router_advert(const Addr& src, const uint8_t* msg, int len) {
    IPv6Core::RouterAdvert ra;
    if (!IPv6Core::IsLinkLocal(src) || !IPv6Core::ParseRA(msg, len, &ra)) return;
    uint32_t t = now_s();
    bool news = false;
    if (ra.lifetime_s) {
        if (!g_have_router || IPv6Core::Eq(g_router, src)) {
            news = !g_have_router;
            g_router = src;
            g_have_router = true;
            g_router_until = t + ra.lifetime_s;
        }
    } else if (g_have_router && IPv6Core::Eq(g_router, src)) {
        g_have_router = false;
    }
    if (ra.has_mac) learn(src, ra.mac, false);
    if (ra.mtu >= 1280 && ra.mtu <= 1500) g_mtu = ra.mtu;
    for (int i = 0; i < ra.nprefix; i++) {
        const IPv6Core::Prefix& f = ra.prefix[i];
        if (IPv6Core::IsLinkLocal(f.prefix) || IPv6Core::IsMulticast(f.prefix) || IPv6Core::IsZero(f.prefix)) continue;
        if (f.onlink && f.valid_s && f.bits && f.bits <= 128) {
            bool have = false;
            for (int j = 0; j < g_nonlink; j++)
                if (g_onlink_bits[j] == f.bits && IPv6Core::PrefixMatch(f.prefix, g_onlink[j], f.bits)) have = true;
            if (!have && g_nonlink < 4) { g_onlink[g_nonlink] = f.prefix; g_onlink_bits[g_nonlink++] = f.bits; }
        }
        if (!f.autonomous || f.bits != 64 || !f.valid_s) continue;
        bool same = g_have_global && IPv6Core::PrefixMatch(f.prefix, g_global, 64);
        // a public prefix beats a local one
        if (!g_have_global || same || ((f.prefix.b[0] & 0xE0) == 0x20 && (g_global.b[0] & 0xE0) != 0x20)) {
            if (!same) { make_global(f.prefix); news = true; }
            g_have_global = true;
            g_global_until = f.valid_s == 0xFFFFFFFFu ? 0xFFFFFFFFu : t + f.valid_s;
        }
    }
    if (ra.ndns) {
        bool changed = ra.ndns != g_ndns;
        for (int i = 0; i < ra.ndns && !changed; i++) changed = !IPv6Core::Eq(ra.dns[i], g_dns[i]);
        if (changed) {
            for (int i = 0; i < ra.ndns; i++) g_dns[i] = ra.dns[i];
            g_ndns = ra.ndns;
            g_dns_gen++;
        }
    }
    if (news && g_have_global) {
        char a[40], r[40];
        IPv6Core::Format(g_global, a);
        IPv6Core::Format(g_router, r);
        SerialLogger::Log("[ipv6] address "); SerialLogger::Log(a);
        SerialLogger::Log(" router "); SerialLogger::Log(g_have_router ? r : "none");
        SerialLogger::Log("\r\n");
    }
}

bool handle_in_use(uint32_t h) { return TCPStack::UsesRemote(h); }

}  // namespace

namespace IPv6 {

void Init() {
    g_on = !ls_boot_flag("kurono.ipv6=0");
    SerialLogger::Log(g_on ? "[ipv6] on\r\n" : "[ipv6] off (kurono.ipv6=0)\r\n");
}

bool Enabled() { return g_on; }

void LinkChanged() { forget(); }

void Tick() {
    if (!g_on || !E1000::IsDetected() || !E1000::IsLinkUp()) { g_rs_count = 0; return; }
    follow_mac();
    uint32_t ms = Timer::GetTicks();
    uint32_t t = ms / 1000u;
    if (g_have_router && t >= g_router_until) g_have_router = false;
    if (g_have_global && t >= g_global_until) g_have_global = false;
    if (!g_have_router && g_rs_count < 4 && (!g_rs_count || ms - g_rs_ms >= 4000u)) {
        g_rs_ms = ms;
        g_rs_count++;
        uint8_t m[16];
        zero(m, sizeof(m));
        m[0] = 133;
        m[8] = 1; m[9] = 1;
        cp(m + 10, g_mac, 6);
        send_icmp(g_ll, all_routers(), nullptr, 255, m, 16);
    }
    for (int i = 0; i < PENDING; i++) {
        Pending& p = g_pend[i];
        if (!p.used || ms - p.last_ms < 500u) continue;
        if (p.tries >= 4) { p.used = false; continue; }
        p.tries++;
        p.last_ms = ms;
        solicit(p.hop);
    }
}

void ProcessRx(const unsigned char* eth, int eth_len) {
    if (!g_on || eth_len < 54) return;
    follow_mac();
    IPv6Core::Packet k;
    if (!IPv6Core::ParsePacket(eth + 14, eth_len - 14, &k)) return;
    if (IPv6Core::IsMulticast(k.src) || IPv6Core::IsLoopback(k.src) || IPv6Core::IsV4Mapped(k.src) || ours(k.src)) return;
    // for us: our addresses, all nodes, or the group of one of our addresses
    bool mine = ours(k.dst);
    if (!mine && IPv6Core::IsMulticast(k.dst)) {
        Addr g;
        IPv6Core::SolicitedNode(g_ll, &g);
        mine = IPv6Core::Eq(k.dst, g);
        if (!mine && g_have_global) { IPv6Core::SolicitedNode(g_global, &g); mine = IPv6Core::Eq(k.dst, g); }
        if (!mine) {
            zero(&g, 16); g.b[0] = 0xFF; g.b[1] = 0x02; g.b[15] = 1;
            mine = IPv6Core::Eq(k.dst, g);
        }
    }
    if (!mine) return;
    if (k.len < 8 || k.len > 1460) return;

    if (k.next == 6 || k.next == 17) {
        if (IPv6Core::IsZero(k.src) || !ours(k.dst)) return;
        int sum_off = k.next == 6 ? 16 : 6;
        if (k.len < sum_off + 2 || (k.next == 6 && k.len < 20)) return;
        if (k.next == 17 && !k.data[6] && !k.data[7]) return;     // udp over ipv6 must be summed
        if (IPv6Core::Checksum(k.src, k.dst, k.next, k.data, k.len) != 0) return;
        uint32_t h = IPv6Core::Intern(k.src, handle_in_use);
        if (!h) return;
        // the sender is where it says: no need to ask for its mac when we answer
        if (onlink(k.src)) learn(k.src, eth + 6, false);
        uint8_t seg[1460];
        cp(seg, k.data, k.len);
        TCPStack::InputV6(h, k.next, seg, k.len);
        return;
    }
    if (k.next != IPPROTO_ICMPV6) return;
    if (IPv6Core::Checksum(k.src, k.dst, k.next, k.data, k.len) != 0) return;

    uint8_t type = k.data[0];
    // neighbour discovery counts only from this link: hop limit 255
    if (type >= 133 && type <= 137 && k.hop != 255) return;
    switch (type) {
    case 128: {
        uint8_t m[1460];
        cp(m, k.data, k.len);
        m[0] = 129;
        send_icmp(ours(k.dst) ? k.dst : source_for(k.src), k.src, eth + 6, 64, m, k.len);
        break;
    }
    case 129:
        if (g_ping_wait && IPv6Core::Eq(k.src, g_ping_to) &&
            k.data[4] == (uint8_t)(g_ping_id >> 8) && k.data[5] == (uint8_t)g_ping_id &&
            k.data[6] == (uint8_t)(g_ping_seq >> 8) && k.data[7] == (uint8_t)g_ping_seq)
            g_ping_got = true;
        break;
    case 134:
        router_advert(k.src, k.data, k.len);
        break;
    case 135:
    case 136: {
        Addr target;
        bool has_mac;
        uint8_t mac[6];
        if (!IPv6Core::ParseND(k.data, k.len, &target, &has_mac, mac)) return;
        if (type == 136) {
            if (has_mac) learn(target, mac, true);
            return;
        }
        // only for our own addresses: never claim a neighbour's
        if (!ours(target)) return;
        bool probe = IPv6Core::IsZero(k.src);      // somebody testing for a duplicate
        if (has_mac && !probe) learn(k.src, mac, false);
        uint8_t m[32];
        zero(m, sizeof(m));
        m[0] = 136;
        m[4] = probe ? 0x20 : 0x60;                // solicited, override
        cp(m + 8, target.b, 16);
        m[24] = 2; m[25] = 1;
        cp(m + 26, g_mac, 6);
        Addr all;
        zero(&all, 16); all.b[0] = 0xFF; all.b[1] = 0x02; all.b[15] = 1;
        send_icmp(target, probe ? all : k.src, probe ? nullptr : eth + 6, 255, m, 32);
        break;
    }
    }
}

int Send(uint32_t handle, uint8_t proto, const void* seg, int len) {
    Addr dst;
    if (!IPv6Core::Lookup(handle, &dst)) return -1;
    if (!g_on || (proto != 6 && proto != 17) || len < 8 || len > (int)g_mtu - 40 || !reachable(dst)) return 0;
    uint8_t frame[1514];
    int n = build(frame, source_for(dst), dst, proto, 64, seg, len, proto == 6 ? 16 : 6);
    return out(dst, frame, n) ? 1 : 0;
}

int FromAddr(const Addr& a, bool connecting, uint32_t* ip) {
    if (IPv6Core::IsV4Mapped(a)) {
        *ip = ((uint32_t)a.b[12] << 24) | ((uint32_t)a.b[13] << 16) | ((uint32_t)a.b[14] << 8) | a.b[15];
        return IPv6Core::IsHandleRange(*ip) ? -101 : 0;
    }
    if (IPv6Core::IsZero(a)) { *ip = connecting ? IPv6Core::LOOP6 : 0; return 0; }
    if (IPv6Core::IsLoopback(a) || (g_on && ours(a))) { *ip = IPv6Core::LOOP6; return 0; }
    // no multicast for programs yet
    if (!g_on || IPv6Core::IsMulticast(a)) return -101;
    // without a way out this has to fail at once, programs then take ipv4
    if (!reachable(a)) return -101;
    *ip = IPv6Core::Intern(a, handle_in_use);
    return *ip ? 0 : -105;
}

void ToAddr(uint32_t ip, Addr* a) { IPv6Core::ToSockAddr(ip, a); }

void SourceFor(uint32_t remote, Addr* a) {
    Addr dst;
    if (IPv6Core::Lookup(remote, &dst)) *a = source_for(dst);
    else IPv6Core::ToSockAddr(TCPStack::GetIP(), a);
}

int LinkMTU() { return (int)g_mtu; }

void GetInfo(Info* o) {
    zero(o, sizeof(*o));
    o->enabled = g_on;
    o->has_global = g_have_global;
    o->has_router = g_have_router;
    o->linklocal = g_ll;
    o->global = g_global;
    o->router = g_router;
    o->ndns = g_ndns;
    for (int i = 0; i < g_ndns; i++) o->dns[i] = g_dns[i];
}

uint32_t DnsGeneration() { return g_dns_gen; }

void AddressText(char* global, char* link, char* router) {
    global[0] = link[0] = router[0] = 0;
    if (!g_on || IPv6Core::IsZero(g_ll)) return;
    IPv6Core::Format(g_ll, link);
    if (g_have_global) IPv6Core::Format(g_global, global);
    if (g_have_router) IPv6Core::Format(g_router, router);
}

bool Ping(const Addr& to, int timeout_ms, int* rtt_ms) {
    if (!g_on || !reachable(to) || ours(to)) return false;
    static uint16_t seq;
    g_ping_id = 0x4B55;
    g_ping_seq = ++seq;
    g_ping_to = to;
    g_ping_got = false;
    g_ping_wait = true;
    uint8_t m[40];
    zero(m, sizeof(m));
    m[0] = 128;
    m[4] = (uint8_t)(g_ping_id >> 8); m[5] = (uint8_t)g_ping_id;
    m[6] = (uint8_t)(g_ping_seq >> 8); m[7] = (uint8_t)g_ping_seq;
    for (int i = 8; i < 40; i++) m[i] = (uint8_t)('A' + i - 8);
    uint8_t frame[1514];
    int n = build(frame, source_for(to), to, IPPROTO_ICMPV6, 64, m, 40, 2);
    uint32_t start = Timer::GetTicks();
    bool sent = out(to, frame, n);
    while (sent && !g_ping_got && Timer::GetTicks() - start < (uint32_t)timeout_ms) {
        TCPStack::Tick();
        Scheduler::SleepMs(1);
    }
    g_ping_wait = false;
    char a[40];
    IPv6Core::Format(to, a);
    SerialLogger::Log(g_ping_got ? "[ipv6] ping reply from " : "[ipv6] ping no reply from "); SerialLogger::Log(a); SerialLogger::Log("\r\n");
    if (g_ping_got && rtt_ms) *rtt_ms = (int)(Timer::GetTicks() - start);
    return g_ping_got;
}

}  // namespace IPv6
