#ifndef KURONO_NET_IPV6_CORE_H
#define KURONO_NET_IPV6_CORE_H

// the parts of ipv6 that need no kernel: parsing, checksums, the handle table and the
// socket address forms. the host fuzz test builds this file as it is.

#include <stdint.h>

namespace IPv6Core {

struct Addr { uint8_t b[16]; };

bool Eq(const Addr& a, const Addr& b);
bool IsZero(const Addr& a);
bool IsLoopback(const Addr& a);
bool IsMulticast(const Addr& a);
bool IsLinkLocal(const Addr& a);
bool IsV4Mapped(const Addr& a);
void LinkLocalFromMac(const uint8_t mac[6], Addr* out);
void SolicitedNode(const Addr& a, Addr* out);
bool PrefixMatch(const Addr& a, const Addr& b, int bits);

// checksum of an upper layer message with the ipv6 pseudo header. returns the value
// to store (host order) when the field is zero, or 0 when a received one is right.
uint16_t Checksum(const Addr& src, const Addr& dst, uint8_t next, const uint8_t* data, int len);

struct Packet {
    Addr src, dst;
    uint8_t next;           // upper layer protocol behind the extension headers
    uint8_t hop;
    const uint8_t* data;
    int len;
};
// an ipv6 header and what follows it. false for anything cut off, odd or fragmented.
bool ParsePacket(const uint8_t* p, int len, Packet* out);

struct Prefix { Addr prefix; uint8_t bits; bool onlink, autonomous; uint32_t valid_s; };
struct RouterAdvert {
    uint32_t lifetime_s;    // 0: not a default router
    uint32_t mtu;           // 0: not told
    bool has_mac; uint8_t mac[6];
    int nprefix; Prefix prefix[4];
    int ndns; Addr dns[3];
};
// the icmpv6 message of a router advertisement, header included
bool ParseRA(const uint8_t* p, int len, RouterAdvert* out);

// neighbour solicitation or advertisement: target and the link layer option
bool ParseND(const uint8_t* p, int len, Addr* target, bool* has_mac, uint8_t mac[6]);

// remote ipv6 hosts as 32 bit handles in 240.0.0.0/4, so that the tcp and udp code
// keeps its 32 bit addresses
static const int HANDLES = 1024;
bool IsHandleRange(uint32_t ip);
uint32_t Intern(const Addr& a, bool (*in_use)(uint32_t));   // 0: table full
bool Lookup(uint32_t handle, Addr* out);

// socket address forms. kurono's 32 bit side: 0 any, 127.x loopback, a handle, or ipv4.
static const uint32_t LOOP6 = 0x7F060606u;   // stands for ::1
void ToSockAddr(uint32_t ip, Addr* out);

void Format(const Addr& a, char out[40]);
bool Parse(const char* s, Addr* out);

}
#endif
