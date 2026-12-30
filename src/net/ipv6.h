#ifndef KURONO_NET_IPV6_H
#define KURONO_NET_IPV6_H

#include <stdint.h>
#include "ipv6_core.h"

// ipv6 on eth0: router advertisement (slaac, default router, dns), neighbour
// discovery, icmpv6 echo, and the way in and out for tcp and udp, which know remote
// hosts as 32 bit handles (ipv6_core.h). kurono.ipv6=0 turns all of it off.

#define ETH_TYPE_IPV6     0x86DD
#define IPPROTO_ICMPV6    58

namespace IPv6 {

    using IPv6Core::Addr;

    void Init();
    bool Enabled();
    void LinkChanged();                             // another network: forget this one
    void Tick();                                    // solicit, expire, retry

    // an inbound ethernet frame with ethertype 0x86dd, header included
    void ProcessRx(const unsigned char* eth_frame, int eth_len);

    // a tcp or udp segment for a handle: -1 when it is not one (send it as ipv4),
    // 0 when it cannot go, 1 when sent or waiting for the neighbour
    int Send(uint32_t handle, uint8_t proto, const void* seg, int len);

    // a socket address to the 32 bit address the sockets use. 0, or -errno
    int FromAddr(const Addr& a, bool connecting, uint32_t* ip);
    // and back. local side: what a socket talking to remote_ip is called
    void ToAddr(uint32_t ip, Addr* out);
    void SourceFor(uint32_t remote_handle, Addr* out);

    int LinkMTU();

    struct Info {
        bool enabled, has_global, has_router;
        Addr linklocal, global, router;
        int ndns;
        Addr dns[3];
    };
    void GetInfo(Info* out);
    // for settings and ifconfig, 40 bytes each, empty when there is none
    void AddressText(char* global, char* linklocal, char* router);
    uint32_t DnsGeneration();

    // echo request and wait for the answer
    bool Ping(const Addr& to, int timeout_ms, int* rtt_ms);
}

#endif
