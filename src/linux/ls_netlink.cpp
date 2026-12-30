// linux af_netlink NETLINK_ROUTE replies plus SIOCGIF state, from the live
// stack state (DHCP bound, wired or wifi uplink)
#include "ls_netlink.h"
#include "../system/limits.h"
#include "linux_syscall.h"
#include "../net/tcpip.h"
#include "../net/network.h"
#include "../net/dhcp.h"
#include "../drivers/e1000.h"
#include "../proc/smp.h"

namespace {

constexpr uint32_t NLMSG_DONE  = 3;
constexpr uint16_t NLMSG_ERROR = 2;
constexpr uint16_t NLM_F_MULTI = 2;
constexpr uint16_t RTM_NEWLINK = 16;
constexpr uint16_t RTM_NEWADDR = 20;
constexpr uint16_t RTM_GETLINK = 18;
constexpr uint16_t RTM_GETADDR = 22;
constexpr int NL_MAX_SLOTS = 32;
constexpr int NL_QDEPTH = 8;
static uint8_t g_build_buf[SMP_MAX_CPUS][4096];   // off the syscall stack

struct NlSlot {
    uint8_t  used;
    uint8_t  qhead;
    uint8_t  qtail;
    uint8_t  qcount;
    uint32_t refs;
    uint16_t qtype[NL_QDEPTH];
    uint32_t qseq[NL_QDEPTH];
};
NlSlot g_slots[NL_MAX_SLOTS];

void w16(uint8_t* p, int o, uint16_t v) { p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8); }
void w32(uint8_t* p, int o, uint32_t v) {
    p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8);
    p[o + 2] = (uint8_t)(v >> 16); p[o + 3] = (uint8_t)(v >> 24);
}
uint16_t r16(const uint8_t* p, int o) { return (uint16_t)(p[o] | ((uint16_t)p[o + 1] << 8)); }
uint32_t r32(const uint8_t* p, int o) {
    return (uint32_t)p[o] | ((uint32_t)p[o + 1] << 8) |
           ((uint32_t)p[o + 2] << 16) | ((uint32_t)p[o + 3] << 24);
}

int msg_begin(uint8_t* out, int cap, int off, uint16_t type, uint32_t seq) {
    if (off < 0 || off + 16 > cap) return -1;
    w32(out, off, 0); w16(out, off + 4, type); w16(out, off + 6, NLM_F_MULTI);
    w32(out, off + 8, seq); w32(out, off + 12, 0);
    return off;
}
int msg_end(uint8_t* out, int base, int off) {
    int len = off - base;
    w32(out, base, (uint32_t)len);
    return off;
}
bool add_attr(uint8_t* out, int cap, int& off, uint16_t type, const void* data, int len) {
    int alen = 4 + len;
    int pad = (alen + 3) & ~3;
    if (off < 0 || off + pad > cap) return false;
    w16(out, off, (uint16_t)alen); w16(out, off + 2, type);
    const uint8_t* s = (const uint8_t*)data;
    for (int i = 0; i < len; i++) out[off + 4 + i] = s[i];
    for (int i = alen; i < pad; i++) out[off + i] = 0;
    off += pad;
    return true;
}
bool add_str(uint8_t* out, int cap, int& off, uint16_t type, const char* s) {
    int n = 0; while (s[n]) n++;
    return add_attr(out, cap, off, type, s, n + 1);
}
bool add_u32(uint8_t* out, int cap, int& off, uint16_t type, uint32_t v) {
    uint8_t b[4]; w32(b, 0, v);
    return add_attr(out, cap, off, type, b, 4);
}
bool add_u8(uint8_t* out, int cap, int& off, uint16_t type, uint8_t v) {
    return add_attr(out, cap, off, type, &v, 1);
}
void ip_bytes(uint32_t ip, uint8_t b[4]) {
    b[0] = (uint8_t)(ip >> 24); b[1] = (uint8_t)(ip >> 16);
    b[2] = (uint8_t)(ip >> 8);  b[3] = (uint8_t)ip;
}
int mask_bits(uint32_t mask) {
    int n = 0;
    for (int i = 31; i >= 0; i--) { if (mask & (1u << i)) n++; else break; }
    return n;
}

int add_link(uint8_t* out, int cap, int off, uint32_t seq, int index,
             uint32_t flags, const char* name, const uint8_t mac[6], uint32_t mtu) {
    int base = msg_begin(out, cap, off, RTM_NEWLINK, seq);
    if (base < 0) return -1;
    int p = base + 16;
    if (p + 16 > cap) return -1;
    for (int i = 0; i < 16; i++) out[p + i] = 0;
    out[p + 0] = 0;
    w16(out, p + 2, 1);
    w32(out, p + 4, (uint32_t)index);
    w32(out, p + 8, flags);
    w32(out, p + 12, 0);
    p += 16;
    uint8_t zero[6] = {0,0,0,0,0,0};
    if (!add_attr(out, cap, p, 1, mac ? mac : zero, 6)) return -1;
    if (!add_attr(out, cap, p, 2, zero, 6)) return -1;
    if (!add_str(out, cap, p, 3, name)) return -1;
    if (!add_u32(out, cap, p, 4, mtu)) return -1;
    if (!add_u8(out, cap, p, 16, lsnet::IfIsUp(name) ? 6 : 2)) return -1;
    if (!add_u8(out, cap, p, 33, lsnet::IfIsUp(name) ? 1 : 0)) return -1;
    return msg_end(out, base, p);
}

int add_addr(uint8_t* out, int cap, int off, uint32_t seq, int index, uint8_t scope,
             uint32_t ip, uint32_t mask, const char* name) {
    int base = msg_begin(out, cap, off, RTM_NEWADDR, seq);
    if (base < 0) return -1;
    int p = base + 16;
    if (p + 8 > cap) return -1;
    out[p + 0] = 2;
    out[p + 1] = (uint8_t)mask_bits(mask);
    out[p + 2] = 0x80;
    out[p + 3] = scope;
    w32(out, p + 4, (uint32_t)index);
    p += 8;
    uint8_t a[4]; ip_bytes(ip, a);
    if (!add_attr(out, cap, p, 1, a, 4)) return -1;
    if (!add_attr(out, cap, p, 2, a, 4)) return -1;
    if (mask && mask != 0xFFFFFFFFu && scope != 254) {
        uint8_t b[4]; ip_bytes((ip & mask) | ~mask, b);
        if (!add_attr(out, cap, p, 4, b, 4)) return -1;
    }
    if (!add_str(out, cap, p, 3, name)) return -1;
    return msg_end(out, base, p);
}

int add_done(uint8_t* out, int cap, int off, uint32_t seq) {
    int base = msg_begin(out, cap, off, NLMSG_DONE, seq);
    if (base < 0) return -1;
    int p = base + 16;
    if (p + 4 > cap) return -1;
    w32(out, p, 0);
    p += 4;
    return msg_end(out, base, p);
}

int add_error(uint8_t* out, int cap, int off, uint32_t seq, int err) {
    int base = msg_begin(out, cap, off, NLMSG_ERROR, seq);
    if (base < 0) return -1;
    int p = base + 16;
    if (p + 4 > cap) return -1;
    w32(out, p, (uint32_t)err);
    p += 4;
    return msg_end(out, base, p);
}

bool wifi_present() {
    if (WiFi::KldBridge()) return true;
    return WiFi::DetectedLink() == WiFi::LINK_WIFI;
}

bool wifi_uplink() {
    if (!WiFi::KldBridge()) return false;
    if (E1000::IsDetected() && E1000::NativeLink() && !E1000::UseKld()) return false;
    return E1000::UseKld() || !E1000::IsDetected();
}

int if_index(const char* name) {
    if (!name) return 0;
    if (name[0] == 'l' && name[1] == 'o' && name[2] == 0) return 1;
    if (name[0] == 'e' && name[1] == 't' && name[2] == 'h' && name[3] == '0' && name[4] == 0) return 2;
    if (name[0] == 'w' && name[1] == 'l' && name[2] == 'a' && name[3] == 'n' && name[4] == '0' && name[5] == 0)
        return wifi_present() ? 3 : 0;
    return 0;
}
const char* if_name(int idx) {
    if (idx == 1) return "lo";
    if (idx == 2) return "eth0";
    if (idx == 3) return wifi_present() ? "wlan0" : nullptr;
    return nullptr;
}

}  // namespace

namespace lsnet {

int Alloc() {
    for (int i = 0; i < NL_MAX_SLOTS; i++) {
        uint8_t expect = 0;
        if (__atomic_compare_exchange_n(&g_slots[i].used, &expect, 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            g_slots[i].refs = 1;
            g_slots[i].qhead = g_slots[i].qtail = g_slots[i].qcount = 0;
            return i;
        }
    }
    Limits::Full(Limits::NETLINK);
    return -1;
}
void Retain(int slot) {
    if (slot >= 0 && slot < NL_MAX_SLOTS && g_slots[slot].used)
        __atomic_add_fetch(&g_slots[slot].refs, 1, __ATOMIC_RELAXED);
}
void Release(int slot) {
    if (slot < 0 || slot >= NL_MAX_SLOTS || !g_slots[slot].used) return;
    if (__atomic_sub_fetch(&g_slots[slot].refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    g_slots[slot].qcount = g_slots[slot].qhead = g_slots[slot].qtail = 0;
    __atomic_store_n(&g_slots[slot].used, 0, __ATOMIC_RELEASE);
}

bool Pending(const LinuxFd* f) {
    if (!f || f->backend_fd < 0 || f->backend_fd >= NL_MAX_SLOTS) return false;
    NlSlot& s = g_slots[f->backend_fd];
    return s.used && s.qcount != 0;
}

int Send(LinuxFd* f, const uint8_t* req, int len) {
    if (!f || !req || len < 16) return -22;
    int slot = f->backend_fd;
    if (slot < 0 || slot >= NL_MAX_SLOTS || !g_slots[slot].used) return -9;
    uint32_t mlen = r32(req, 0);
    if (mlen < 16 || (int)mlen > len) return -22;
    NlSlot& s = g_slots[slot];
    if (s.qcount >= NL_QDEPTH) return -105;
    uint16_t type = r16(req, 4);
    uint32_t seq = r32(req, 8);
    s.qtype[s.qtail] = type;
    s.qseq[s.qtail] = seq;
    s.qtail = (uint8_t)((s.qtail + 1) % NL_QDEPTH);
    s.qcount++;
    return len;
}

static int build_reply(uint8_t* out, int maxlen, uint16_t type, uint32_t seq) {
    int off = 0;
    if (type == RTM_GETLINK) {
        off = add_link(out, maxlen, off, seq, 1, 0x49u, "lo", nullptr, 0);
        if (off < 0) return -105;
        uint8_t mac[6] = {0,0,0,0,0,0};
        IfMAC("eth0", mac);
        off = add_link(out, maxlen, off, seq, 2, IfIsUp("eth0") ? 0x1043u : 0x1002u,
                       "eth0", mac, 1500);
        if (off < 0) return -105;
        if (wifi_present()) {
            uint8_t wmac[6] = {0,0,0,0,0,0};
            IfMAC("wlan0", wmac);
            off = add_link(out, maxlen, off, seq, 3, IfIsUp("wlan0") ? 0x1043u : 0x1002u,
                           "wlan0", wmac, 1500);
            if (off < 0) return -105;
        }
    } else if (type == RTM_GETADDR) {
        off = add_addr(out, maxlen, off, seq, 1, 254, 0x7F000001u, 0xFF000000u, "lo");
        if (off < 0) return -105;
        if (Dhcp::IsBound()) {
            uint32_t ip = TCPStack::GetIP();
            uint32_t mask = TCPStack::GetSubnetMask();
            if (ip) {
                const bool wu = wifi_uplink();
                const char* nm = wu ? "wlan0" : "eth0";
                const int idx = wu ? 3 : 2;
                off = add_addr(out, maxlen, off, seq, idx, 0, ip, mask, nm);
                if (off < 0) return -105;
            }
        }
    } else {
        off = add_error(out, maxlen, off, seq, -95);
        if (off < 0) return -105;
        return off;
    }
    off = add_done(out, maxlen, off, seq);
    return off < 0 ? -105 : off;
}

int RecvEx(LinuxFd* f, uint8_t* out, int maxlen, bool* truncated, int* full_len, uint32_t flags) {
    if (truncated) *truncated = false;
    if (full_len) *full_len = 0;
    if (!f) return -9;
    int slot = f->backend_fd;
    if (slot < 0 || slot >= NL_MAX_SLOTS || !g_slots[slot].used) return -9;
    NlSlot& s = g_slots[slot];
    if (s.qcount == 0) return -11;
    if (maxlen < 0) return -22;
    uint16_t type = s.qtype[s.qhead];
    uint32_t seq = s.qseq[s.qhead];
    int cp = SMP::CpuIndex();
    if (cp < 0 || cp >= SMP_MAX_CPUS) cp = 0;
    uint8_t* full = g_build_buf[cp];
    int n = build_reply(full, 4096, type, seq);
    if (n < 0) return n;
    // consume only a non-peek reply and only once it is built whole; a short
    // caller buffer gets a truncated datagram, never EINVAL or a lost reply.
    if (!(flags & 0x2u)) {   // MSG_PEEK
        s.qhead = (uint8_t)((s.qhead + 1) % NL_QDEPTH);
        s.qcount--;
    }
    int copy = n < maxlen ? n : maxlen;
    if (copy > 0 && out) for (int i = 0; i < copy; i++) out[i] = full[i];
    if (truncated) *truncated = n > copy;
    if (full_len) *full_len = n;
    return copy;
}

int Recv(LinuxFd* f, uint8_t* out, int maxlen) {
    return RecvEx(f, out, maxlen, nullptr, nullptr, 0);
}

bool IfPresent(const char* name) { return if_index(name) != 0; }

bool IfIsUp(const char* name) {
    int idx = if_index(name);
    if (idx == 1) return true;
    if (idx == 2) return E1000::IsDetected() && E1000::IsLinkUp();
    if (idx == 3) {
        if (WiFi::KldBridge()) return E1000::UseKld() ? E1000::IsLinkUp() : WiFi::IsLinkUp();
        return WiFi::DetectedLink() == WiFi::LINK_WIFI && WiFi::IsLinkUp();
    }
    return false;
}

bool IfHasIPv4(const char* name) {
    if (!name) return false;
    if (name[0] == 'l' && name[1] == 'o' && name[2] == 0) return true;
    if (!Dhcp::IsBound() || TCPStack::GetIP() == 0) return false;
    return wifi_uplink() ? (if_index(name) == 3) : (if_index(name) == 2);
}

uint32_t IfIPv4(const char* name) {
    if (!IfHasIPv4(name)) return 0;
    int idx = if_index(name);
    if (idx == 1) return 0x7F000001u;
    return TCPStack::GetIP();
}

uint32_t IfMask(const char* name) {
    int idx = if_index(name);
    if (idx == 1) return 0xFF000000u;
    if (!IfHasIPv4(name)) return 0;
    return TCPStack::GetSubnetMask();
}

uint32_t IfBroadcast(const char* name) {
    if (!IfHasIPv4(name)) return 0;
    uint32_t ip = IfIPv4(name), mask = IfMask(name);
    return (ip & mask) | ~mask;
}

void IfMAC(const char* name, uint8_t out[6]) {
    if (!out) return;
    for (int i = 0; i < 6; i++) out[i] = 0;
    int idx = if_index(name);
    if (idx == 1) return;
    NetworkInterface* ni = Network::GetInterface(name);
    if (ni) {
        bool nz = false;
        for (int i = 0; i < 6; i++) { out[i] = ni->mac.bytes[i]; if (out[i]) nz = true; }
        if (nz && idx != 2) return;
    }
    if (idx == 2 || idx == 3) {
        uint8_t m[6]; E1000::GetMAC(m);
        bool nz = false; for (int i = 0; i < 6; i++) if (m[i]) nz = true;
        if (nz) for (int i = 0; i < 6; i++) out[i] = m[i];
    }
}

int IfIndex(const char* name) { return if_index(name); }
const char* IfNameByIndex(int idx) { return if_name(idx); }

}  // namespace lsnet
