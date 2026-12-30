#include "ipv6_core.h"

// see ipv6_core.h

namespace IPv6Core {

static void cp(void* d, const void* s, int n) {
    uint8_t* a = (uint8_t*)d;
    const uint8_t* b = (const uint8_t*)s;
    for (int i = 0; i < n; i++) a[i] = b[i];
}
static void zero(void* d, int n) {
    uint8_t* a = (uint8_t*)d;
    for (int i = 0; i < n; i++) a[i] = 0;
}
static uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

bool Eq(const Addr& a, const Addr& b) {
    for (int i = 0; i < 16; i++) if (a.b[i] != b.b[i]) return false;
    return true;
}
bool IsZero(const Addr& a) {
    for (int i = 0; i < 16; i++) if (a.b[i]) return false;
    return true;
}
bool IsLoopback(const Addr& a) {
    for (int i = 0; i < 15; i++) if (a.b[i]) return false;
    return a.b[15] == 1;
}
bool IsMulticast(const Addr& a) { return a.b[0] == 0xFF; }
bool IsLinkLocal(const Addr& a) { return a.b[0] == 0xFE && (a.b[1] & 0xC0) == 0x80; }
bool IsV4Mapped(const Addr& a) {
    for (int i = 0; i < 10; i++) if (a.b[i]) return false;
    return a.b[10] == 0xFF && a.b[11] == 0xFF;
}

void LinkLocalFromMac(const uint8_t mac[6], Addr* out) {
    zero(out->b, 16);
    out->b[0] = 0xFE; out->b[1] = 0x80;
    out->b[8] = mac[0] ^ 0x02;
    out->b[9] = mac[1]; out->b[10] = mac[2];
    out->b[11] = 0xFF; out->b[12] = 0xFE;
    out->b[13] = mac[3]; out->b[14] = mac[4]; out->b[15] = mac[5];
}

void SolicitedNode(const Addr& a, Addr* out) {
    zero(out->b, 16);
    out->b[0] = 0xFF; out->b[1] = 0x02;
    out->b[11] = 0x01; out->b[12] = 0xFF;
    out->b[13] = a.b[13]; out->b[14] = a.b[14]; out->b[15] = a.b[15];
}

bool PrefixMatch(const Addr& a, const Addr& b, int bits) {
    if (bits < 0 || bits > 128) return false;
    int i = 0;
    for (; bits >= 8; bits -= 8, i++) if (a.b[i] != b.b[i]) return false;
    return !bits || ((a.b[i] ^ b.b[i]) >> (8 - bits)) == 0;
}

uint16_t Checksum(const Addr& src, const Addr& dst, uint8_t next, const uint8_t* data, int len) {
    uint32_t sum = 0;
    for (int i = 0; i < 16; i += 2) {
        sum += ((uint32_t)src.b[i] << 8) | src.b[i + 1];
        sum += ((uint32_t)dst.b[i] << 8) | dst.b[i + 1];
    }
    sum += (uint32_t)len + next;
    for (int i = 0; i + 1 < len; i += 2) sum += ((uint32_t)data[i] << 8) | data[i + 1];
    if (len & 1) sum += (uint32_t)data[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

bool ParsePacket(const uint8_t* p, int len, Packet* out) {
    if (len < 40 || (p[0] >> 4) != 6) return false;
    int plen = (p[4] << 8) | p[5];
    if (plen > len - 40) return false;
    uint8_t next = p[6];
    out->hop = p[7];
    cp(out->src.b, p + 8, 16);
    cp(out->dst.b, p + 24, 16);
    const uint8_t* d = p + 40;
    int left = plen;
    // hop by hop, routing, destination options. no reassembly, fragments are dropped
    for (int n = 0; next == 0 || next == 43 || next == 60; n++) {
        if (n >= 8 || left < 8) return false;
        int ext = ((int)d[1] + 1) * 8;
        if (ext > left) return false;
        // a routing header with segments left is not for us
        if (next == 43 && d[3]) return false;
        next = d[0];
        d += ext;
        left -= ext;
    }
    if (next == 44) return false;
    out->next = next;
    out->data = d;
    out->len = left;
    return true;
}

bool ParseRA(const uint8_t* p, int len, RouterAdvert* out) {
    zero(out, sizeof(*out));
    if (len < 16 || p[0] != 134 || p[1] != 0) return false;
    out->lifetime_s = ((uint32_t)p[6] << 8) | p[7];
    int off = 16;
    while (off + 8 <= len) {
        const uint8_t* o = p + off;
        int olen = (int)o[1] * 8;
        if (!olen || olen > len - off) return false;
        if (o[0] == 1 && olen == 8) {
            out->has_mac = true;
            cp(out->mac, o + 2, 6);
        } else if (o[0] == 3 && olen == 32 && out->nprefix < 4) {
            Prefix& f = out->prefix[out->nprefix++];
            f.bits = o[2];
            f.onlink = (o[3] & 0x80) != 0;
            f.autonomous = (o[3] & 0x40) != 0;
            f.valid_s = be32(o + 4);
            cp(f.prefix.b, o + 16, 16);
        } else if (o[0] == 5 && olen == 8) {
            out->mtu = be32(o + 4);
        } else if (o[0] == 25 && olen >= 24 && be32(o + 4)) {
            for (int a = 8; a + 16 <= olen && out->ndns < 3; a += 16) cp(out->dns[out->ndns++].b, o + a, 16);
        }
        off += olen;
    }
    return true;
}

bool ParseND(const uint8_t* p, int len, Addr* target, bool* has_mac, uint8_t mac[6]) {
    if (len < 24 || (p[0] != 135 && p[0] != 136) || p[1] != 0) return false;
    cp(target->b, p + 8, 16);
    if (IsMulticast(*target)) return false;
    *has_mac = false;
    int want = p[0] == 135 ? 1 : 2;
    int off = 24;
    while (off + 8 <= len) {
        const uint8_t* o = p + off;
        int olen = (int)o[1] * 8;
        if (!olen || olen > len - off) return false;
        if (o[0] == want && olen == 8) { *has_mac = true; cp(mac, o + 2, 6); }
        off += olen;
    }
    return true;
}

// handle = 0xF0000000 | generation << 12 | slot. a recycled slot gets a new generation,
// so an old handle never reaches the new host
struct Slot { Addr a; uint32_t handle; uint32_t used; };
static Slot g_slot[HANDLES];
static uint32_t g_clock, g_gen;
static char g_lock;
static void lock() { while (__atomic_test_and_set(&g_lock, __ATOMIC_ACQUIRE)) {} }
static void unlock() { __atomic_clear(&g_lock, __ATOMIC_RELEASE); }

bool IsHandleRange(uint32_t ip) { return (ip >> 28) == 0xF && ip != 0xFFFFFFFFu; }

uint32_t Intern(const Addr& a, bool (*in_use)(uint32_t)) {
    lock();
    int victim = -1;
    for (int i = 0; i < HANDLES; i++) {
        if (g_slot[i].handle && Eq(g_slot[i].a, a)) {
            g_slot[i].used = ++g_clock;
            uint32_t h = g_slot[i].handle;
            unlock();
            return h;
        }
        if (victim >= 0 && !g_slot[victim].handle) continue;
        if (!g_slot[i].handle) victim = i;
        else if ((victim < 0 || g_slot[i].used < g_slot[victim].used) && !(in_use && in_use(g_slot[i].handle)))
            victim = i;
    }
    uint32_t h = 0;
    if (victim >= 0) {
        g_gen = (g_gen + 1) & 0x7FFF;
        h = 0xF0000000u | (g_gen << 12) | (uint32_t)victim;
        g_slot[victim].a = a;
        g_slot[victim].handle = h;
        g_slot[victim].used = ++g_clock;
    }
    unlock();
    return h;
}

bool Lookup(uint32_t handle, Addr* out) {
    if (!IsHandleRange(handle)) return false;
    int i = (int)(handle & 0xFFF);
    if (i >= HANDLES) return false;
    lock();
    bool ok = g_slot[i].handle == handle;
    if (ok) { *out = g_slot[i].a; g_slot[i].used = ++g_clock; }
    unlock();
    return ok;
}

void ToSockAddr(uint32_t ip, Addr* out) {
    zero(out->b, 16);
    if (!ip) return;
    if (ip == LOOP6) { out->b[15] = 1; return; }
    if (Lookup(ip, out)) return;
    out->b[10] = 0xFF; out->b[11] = 0xFF;
    out->b[12] = (uint8_t)(ip >> 24); out->b[13] = (uint8_t)(ip >> 16);
    out->b[14] = (uint8_t)(ip >> 8);  out->b[15] = (uint8_t)ip;
}

void Format(const Addr& a, char out[40]) {
    static const char hx[] = "0123456789abcdef";
    uint16_t g[8];
    for (int i = 0; i < 8; i++) g[i] = (uint16_t)((a.b[i * 2] << 8) | a.b[i * 2 + 1]);
    // the longest run of zero groups becomes ::
    int best = -1, bl = 1;
    for (int i = 0; i < 8; i++) {
        int n = 0;
        while (i + n < 8 && !g[i + n]) n++;
        if (n > bl) { best = i; bl = n; }
    }
    int o = 0;
    for (int i = 0; i < 8; i++) {
        if (i == best) { out[o++] = ':'; out[o++] = ':'; i += bl - 1; continue; }
        if (o && out[o - 1] != ':') out[o++] = ':';
        bool on = false;
        for (int s = 12; s >= 0; s -= 4) {
            int d = (g[i] >> s) & 15;
            if (d || on || !s) { out[o++] = hx[d]; on = true; }
        }
    }
    out[o] = 0;
}

bool Parse(const char* s, Addr* out) {
    uint16_t g[8];
    int n = 0, gap = -1;
    zero(out->b, 16);
    if (s[0] == ':') { if (s[1] != ':') return false; gap = 0; s += 2; }
    while (*s && *s != '%') {
        uint32_t v = 0;
        int d = 0;
        for (;; s++, d++) {
            int c = *s;
            if (c >= '0' && c <= '9') c -= '0';
            else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
            else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
            else break;
            v = (v << 4) | (uint32_t)c;
            if (d >= 4) return false;
        }
        if (!d || n >= 8) return false;
        g[n++] = (uint16_t)v;
        if (!*s || *s == '%') break;
        if (*s != ':') return false;
        s++;
        if (*s == ':') { if (gap >= 0) return false; gap = n; s++; }
        else if (!*s) return false;
    }
    if (gap < 0 ? n != 8 : n > 7) return false;
    for (int i = 0; i < n; i++) {
        int at = (gap >= 0 && i >= gap) ? 8 - n + i : i;
        out->b[at * 2] = (uint8_t)(g[i] >> 8);
        out->b[at * 2 + 1] = (uint8_t)g[i];
    }
    return true;
}

}
