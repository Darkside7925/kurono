#pragma once
//  kurono os - tcp/ip network stack
//  lightweight implementation over e1000 ethernet driver
//  supports: ethernet ii, arp, ipv4, icmp, udp, tcp
#include "../kernel/types.h"

#define ETH_TYPE_ARP   0x0806
#define ETH_TYPE_IPV4  0x0800
#define ETH_TYPE_IPV6  0x86DD
#define ETH_HLEN       14
#define ETH_MTU        1500
#define ETH_FRAME_MAX  (ETH_MTU + ETH_HLEN)

struct EthernetHeader {
    uint8_t  dst_mac[6];
    uint8_t  src_mac[6];
    uint16_t ethertype;     // big-endian
} __attribute__((packed));

#define ARP_OP_REQUEST  1
#define ARP_OP_REPLY    2

struct ARPHeader {
    uint16_t hw_type;       // 1 = ethernet
    uint16_t proto_type;    // 0x0800 = ipv4
    uint8_t  hw_len;        // 6 for mac
    uint8_t  proto_len;     // 4 for ipv4
    uint16_t opcode;
    uint8_t  sender_mac[6];
    uint8_t  sender_ip[4];
    uint8_t  target_mac[6];
    uint8_t  target_ip[4];
} __attribute__((packed));

#define IP_PROTO_ICMP  1
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP   17

struct IPv4Header {
    uint8_t  ver_ihl;       // version (4) | ihl (5)
    uint8_t  tos;
    uint16_t total_length;
    uint16_t identification;
    uint16_t flags_fragment;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
} __attribute__((packed));

#define ICMP_TYPE_ECHO_REPLY   0
#define ICMP_TYPE_ECHO_REQUEST 8

struct ICMPHeader {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t identifier;
    uint16_t sequence;
} __attribute__((packed));

struct UDPHeader {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} __attribute__((packed));

#define TCP_FLAG_FIN  0x01
#define TCP_FLAG_SYN  0x02
#define TCP_FLAG_RST  0x04
#define TCP_FLAG_PSH  0x08
#define TCP_FLAG_ACK  0x10
#define TCP_FLAG_URG  0x20

struct TCPHeader {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq_num;
    uint32_t ack_num;
    uint8_t  data_offset;   // (offset/4) << 4
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed));

#define ARP_CACHE_SIZE 32

struct ARPEntry {
    uint32_t ip;
    uint8_t  mac[6];
    bool     valid;
    uint32_t timestamp;
};

enum TCPState {
    TCP_CLOSED,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RECEIVED,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_CLOSING,
    TCP_LAST_ACK,
    TCP_TIME_WAIT
};

#define SOCK_STREAM    1   // tcp
#define SOCK_DGRAM     2   // udp
#define SOCK_RAW       3   // raw ip

// firefox opens 6-200 concurrent connections for one https page (parallel tls
// handshakes and a keep-alive pool). 48 covers a page; each socket's 256kb rx ring
// dominates, 48*~260kb ~= 12mb static, fine on the 4gb vm.
#define MAX_SOCKETS    4096
// the socket table now grows on demand in chunks of SOCK_CHUNK entries (never moved,
// never freed), so pointers and indices into it stay valid; MAX_SOCKETS is only the cap.
#define SOCK_CHUNK     64
// stream buffers are per connection, allocated when data first arrives or leaves, doubled while
// a connection uses them and given back after ten idle seconds, so an idle socket holds none.
// the most one may grow to depends on the machine's memory, and all growth shares one budget.
//
#define TCP_BUF_MIN    65536u
#define TCP_BUF_MAX    (4u << 20)
#define TCP_UDP_MAX    262144u
#define TCP_IDLE_FREE_MS 10000u
#define TCP_MSS        1460
// firefox opens 6-24 connections at once; the first packet to an unresolved
// next-hop sends the arp, and the rest queue on it, like linux's one neighbour per
// next-hop with a shared arp_queue. 32 covers a page's parallel connects.
#define PENDING_IPV4_TX 32

// tcp options: window scale (rfc 7323) and selective acks (rfc 2018). the window shift we
// offer is 7, so 16 bits reach 8 mb. both are used only when the peer offers them too.
// kurono.net.wscale=0 offers neither and keeps every buffer at 64 kb.
#define TCP_OPT_END    0
#define TCP_OPT_NOP    1
#define TCP_OPT_MSS    2
#define TCP_OPT_WSCALE 3
#define TCP_OPT_SACKOK 4
#define TCP_OPT_SACK   5
#define TCP_RCV_WSCALE 7
#define TCP_WSCALE_MAX 14   // rfc 7323 caps the shift at 14

// sequence ranges held beyond the next expected byte: on the receive side their bytes already
// sit in the ring at their place, on the send side they are what the peer selectively acked.
// sorted, never touching each other.
#define TCP_RANGES 32
struct TcpRanges {
    int n;
    uint32_t start[TCP_RANGES], end[TCP_RANGES];
};

struct PendingIPv4Frame {
    bool     active;
    uint32_t next_hop;
    uint16_t len;
    uint32_t last_arp_ms;
    uint8_t  arp_retries;
    uint8_t  packet[ETH_MTU];
};

struct NetSocket {
    bool     active;
    int      type;          // sock_stream, sock_dgram, sock_raw
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;

    // tcp state
    TCPState tcp_state;
    uint32_t tcp_seq;       // our sequence number
    uint32_t tcp_ack;       // their sequence number
    uint16_t tcp_window;    // our last-advertised window (already scaled-down)

    bool     wscale_ok;
    bool     sack_ok;
    uint8_t  snd_wscale;    // peer's receive-window shift (their option)
    uint8_t  rcv_wscale;    // our receive-window shift (our option)
    uint16_t snd_mss;       // largest segment the peer takes
    uint32_t snd_wnd;       // peer's advertised window, de-scaled to bytes
    uint32_t snd_wl1, snd_wl2;     // seq and ack of the segment that last set snd_wnd
    uint32_t persist_last_ms;      // last zero-window probe
    uint32_t persist_ivl_ms;       // its interval, doubled per probe
    uint8_t  persist_unanswered;   // probes since the peer last spoke

    // receive ring of rx_size bytes (null until data arrives). rx_count bytes from rx_head are
    // readable; the byte with sequence s sits at rx_head + rx_count + (s - tcp_ack), which is
    // how data ahead of a gap is stored in place.
    uint8_t* rx_buf;
    uint32_t rx_size;
    int      rx_head;
    int      rx_count;
    TcpRanges ooo;
    uint32_t ooo_last;       // start of the range that changed last: reported first
    uint32_t rcv_adv;        // right edge of the window last advertised
    uint32_t rx_since_grow;  // bytes read since the ring last grew
    uint32_t ack_owed;       // bytes received and not yet acked
    uint32_t last_rx_ms;

    // transmit state
    uint32_t tx_unacked;
    uint32_t retransmit_timer;
    bool     tx_pending;
    uint8_t  tx_flags;
    uint8_t  tx_retries;
    int      tx_len;
    uint32_t tx_seq_base;
    uint32_t tx_seq_end;
    uint32_t tx_last_tx_ms;
    uint8_t  tx_buf[TCP_MSS];

    // send side. the ring holds every byte from tx_unacked (snd.una) that the peer has not
    // acked, sent or not; tx_len of them, the first at tx_head. tcp_seq is snd.max, snd_ptr the
    // next byte to send (it goes back after a timeout). the fin goes out after the last byte.
    // the single-slot control machinery above still carries syn and fin.
    uint8_t* tx_buf_ring;
    uint32_t tx_size;
    uint32_t tx_head;
    uint32_t tx_len_q;
    uint32_t snd_ptr;
    bool     fin_queued, fin_sent;
    uint32_t closed_ms;
    uint32_t last_send_ms;

    // congestion control: slow start, then cubic (rfc 8312); fast retransmit and recovery
    // (rfc 6582), with the peer's selective acks naming the holes.
    uint32_t cwnd, ssthresh;
    uint32_t cub_wmax, cub_epoch_ms, cub_k_ms, cub_origin, cub_est;
    uint32_t recover;        // snd.max when the last loss was noticed
    uint32_t rtx_ptr;        // holes below this were sent again in this recovery
    uint8_t  dup_ack_cnt;
    bool     in_recovery;
    uint8_t  rto_count;      // timeouts in a row without an ack
    uint32_t rto_start_ms;
    TcpRanges sacked;

    // non-blocking connect: when set, Connect() returns EINPROGRESS after
    // sending SYN and the 3-way handshake completes from TCPTick/RX
    bool     nonblocking;
    // most-recent errno for this socket (EINPROGRESS / ETIMEDOUT etc.)
    int      sock_errno;

    // keepalive: after idle on ESTABLISHED, probe; give up after N probes
    uint32_t last_activity_ms;   // last time we saw rx or tx on this socket
    uint32_t keepalive_last_ms;  // when the last keepalive probe went out
    uint8_t  keepalive_probes;   // count of unanswered probes so far

    // rfc 6298 round-trip estimator. one measurement is in flight at a time;
    // retransmitted segments are not sampled (karn), and the rto is srtt plus
    // four times the mean deviation, clamped to a sane range.
    uint32_t srtt_ms;
    uint32_t rttvar_ms;
    uint32_t rto_ms;             // current smoothed rto
    uint32_t rtt_seq;            // seq whose ack completes the sample
    uint32_t rtt_sent_ms;        // when rtt_seq was sent
    bool     rtt_valid;          // have at least one sample
    bool     rtt_pending;        // a measurement is in flight
    uint8_t  rtt_logs;           // rate limit for the rto diagnostic

    // server side
    int      backlog;            // listener: how many may wait for accept
    int      parent;             // listener slot + 1 while waiting for accept, else 0
    uint32_t acc_seq;            // order the handshakes finished in
    bool     inbound;            // came in through a listener
    bool     held;               // an fd owns the slot: the stack must not recycle it
    bool     v6_ok, no_v4;       // which peers a listener or udp socket takes
};

// errno-style codes surfaced via TCPStack::GetSockError
#define TCP_EINPROGRESS 115
#define TCP_ENETUNREACH 101
#define TCP_ETIMEDOUT   110
#define TCP_ECONNREFUSED 111
#define TCP_ECONNRESET   104

// keepalive tuning (ms): idle before first probe, gap between probes,
// and probe budget before the connection is declared dead
#define TCP_KEEPALIVE_IDLE_MS    75000u
#define TCP_KEEPALIVE_INTVL_MS   15000u
#define TCP_KEEPALIVE_MAX_PROBES 3

struct NetStats {
    uint32_t packets_rx;
    uint32_t packets_tx;
    uint32_t bytes_rx;
    uint32_t bytes_tx;
    uint32_t errors_rx;
    uint32_t errors_tx;
    uint32_t arp_requests;
    uint32_t arp_replies;
    uint32_t icmp_rx;
    uint32_t icmp_tx;
    uint32_t tcp_rx;
    uint32_t tcp_tx;
    uint32_t udp_rx;
    uint32_t udp_tx;
    uint32_t dropped;
};

// optional ipv4 receive hook (the vm nat). it sees each valid, unfragmented
// ipv4 packet before local delivery and returns true when it consumed it.
// must not block; it can run on any cpu.
extern bool (*volatile g_tcpip_ipv4_rx_hook)(const void* ip_packet, int len);

class TCPStack {
public:
    static bool Init();
    static bool IsUp();

    // configuration
    static void SetIP(uint32_t ip);
    static void SetSubnetMask(uint32_t mask);
    static void SetGateway(uint32_t gw);
    static void SetDNS(uint32_t dns);
    static uint32_t GetIP();
    static uint32_t GetSubnetMask();
    static uint32_t GetGateway();
    // one arp request to the gateway, to see if anything answers
    static void ProbeGateway() { uint32_t g = GetGateway(); if (g) ARPRequest(g); }
    static const uint8_t* GetMAC();
    // a backend whose mac is only known after boot (the kld container) sets it here.
    static void SetMAC(const uint8_t m[6]);
    static void ClearARP();     // active uplink changed
    static uint32_t GetDNS();
    // send a complete, already checksummed ipv4 packet (the vm nat in
    // virt/vnet.cpp): next hop, arp and the nic as SendIPv4 would.
    static bool SendRawIPv4(const void* packet, int len);

    // ip helpers
    static uint32_t MakeIP(uint8_t a, uint8_t b, uint8_t c, uint8_t d);
    static void FormatIP(uint32_t ip, char* out);

    // socket api
    static int  Socket(int type);
    static bool Bind(int sock, uint16_t port);
    static bool Connect(int sock, uint32_t ip, uint16_t port);
    static bool Listen(int sock, int backlog);
    static int  Accept(int sock);          // non-blocking: -1 when nothing is waiting
    static int  PendingAccept(int sock);   // finished handshakes waiting on this listener
    static void Hold(int sock);            // the caller keeps the slot until Close
    static void ShutdownWrite(int sock);   // send the fin, keep the slot
    static int  Send(int sock, const void* data, int len);
    static int  Recv(int sock, void* buf, int max_len);
    static bool IsPeerClosed(int sock);
    static bool IsSendClosed(int sock);
    static bool Close(int sock);

    // non-blocking connect support
    static void SetNonblocking(int sock, bool nonblocking);
    static bool IsNonblocking(int sock);
    // poll/select helper: true once a stream socket is ESTABLISHED so a
    // background non-blocking connect can be detected as writable
    static bool IsWritable(int sock);
    // most-recent errno-style code for this socket (0 if none)
    static int  GetSockError(int sock);

    // lock-free state getters for the linux af_inet bridge: poll/epoll readiness
    // must not take g_net_lock (a waiter spinning on it would convoy the
    // NetworkProcess tick), so these are single-word reads whose staleness is
    // bounded by the next poll iteration.
    static int  RxAvailable(int sock);   // bytes queued in the rx ring (0 if bad/inactive)
    static int  TxFreeSegs(int sock);
    static int TxRoom(int sock);          // bytes a send can queue without waiting
    static int Peek(int sock, void* buf, int max_len);   // MSG_PEEK: copy, consume nothing    // free tx scoreboard slots; 0 unless ESTABLISHED; 8 for udp
    static bool GetAddrInfo(int sock, uint32_t* lip, uint16_t* lport,
                            uint32_t* rip, uint16_t* rport);  // getsockname/getpeername

    // ipv4 multicast membership (igmpv2). false when the table is full
    static bool JoinGroup(uint32_t group);
    static bool LeaveGroup(uint32_t group);

    // udp convenience
    static int  SendTo(int sock, const void* data, int len, uint32_t ip, uint16_t port);
    static int  RecvFrom(int sock, void* buf, int max_len, uint32_t* from_ip, uint16_t* from_port);

    // icmp
    static bool Ping(uint32_t ip, int timeout_ms, int* rtt_ms);

    // packet processing (called from driver/interrupt handler)
    static void ProcessRxPacket(const void* data, int length);
    // ipv6 hosts are 32 bit handles in here (net/ipv6.h)
    static void InputV6(uint32_t from, uint8_t proto, uint8_t* seg, int len);
    static bool UsesRemote(uint32_t ip);
    static void SetFamilies(int sock, bool v6_ok, bool no_v4);
    static void Tick();
    static int  SocketsInUse();   // slots taken, for ss
    static bool Busy();   // tcp data moved in the last moments: poll the card every ms

    // statistics
    static const NetStats& GetStats();

    static void DumpInfo(char* out, int max_len);

private:
    static bool initialized;
    static uint32_t local_ip;
    static uint32_t subnet_mask;
    static uint32_t gateway;
    static uint32_t dns_server;
    static uint8_t  mac[6];

    static ARPEntry arp_cache[ARP_CACHE_SIZE];
    struct SockChunk { NetSocket s[SOCK_CHUNK]; };
    struct SockTable {
        SockChunk* ch[MAX_SOCKETS / SOCK_CHUNK];
        int nch;
        int Count() const { return __atomic_load_n(&nch, __ATOMIC_ACQUIRE) * SOCK_CHUNK; }
        NetSocket& operator[](int i) { return ch[i / SOCK_CHUNK]->s[i % SOCK_CHUNK]; }
        bool Grow();
    };
    static SockTable sockets;
    static NetStats stats;
    static PendingIPv4Frame pending_ipv4[PENDING_IPV4_TX];

    static uint16_t next_ephemeral_port;
    static uint16_t ip_ident;

    // byte-order helpers
    static uint16_t htons(uint16_t val);
    static uint32_t htonl(uint32_t val);
    static uint16_t ntohs(uint16_t val);
    static uint32_t ntohl(uint32_t val);

    // checksum
    static uint16_t Checksum(const void* data, int len);
    static uint16_t TCPChecksum(const IPv4Header* ip, const TCPHeader* tcp, const void* payload, int payload_len);

    // arp
    static bool ARPLookup(uint32_t ip, uint8_t* mac_out);
    static void ARPRequest(uint32_t ip);
    static void ProcessARP(const void* data, int len);

    // ip
    static void ProcessIPv4(const void* data, int len);
    static bool SendIPv4(uint32_t dst_ip, uint8_t proto, const void* payload, int len);
    static bool QueuePendingIPv4(uint32_t next_hop, const void* packet, int len);
    static void ServicePendingIPv4();

    // icmp
    static void ProcessICMP(const IPv4Header* ip_hdr, const void* data, int len);

    // tcp
    static void ProcessTCP(const IPv4Header* ip_hdr, const void* data, int len);
    static bool SendTCP(NetSocket* sock, uint8_t flags, const void* data, int len);
    static bool SendTCPPacket(NetSocket* sock, uint8_t flags, const void* data, int len,
                              uint32_t seq, bool track_pending, bool allow_rtt_sample = true);
    static uint32_t TCPSeqAdvance(uint8_t flags, int len);
    static NetSocket* SpawnChild(int listener, uint16_t port);
    static void Release(NetSocket* s);
    static void TCPTick();
    static void Output(NetSocket* s);                 // send what the windows allow
    static bool SendSegment(NetSocket* s, uint32_t seq, int len);
    static void TakeAck(NetSocket* s, uint32_t seg_seq, uint32_t ack, uint32_t wnd, int data_len,
                        uint8_t flags, const uint8_t* opts, int opt_len);
    static void Retransmit(NetSocket* s);             // holes the peer has shown us

    // igmp
    static void IgmpSend(uint8_t type, uint32_t dst, uint32_t group);

    // udp
    static void ProcessUDP(const IPv4Header* ip_hdr, const void* data, int len);

    // raw send
    static bool SendEthernet(const uint8_t* dst_mac, uint16_t ethertype, const void* payload, int len);

    // port allocation
    static uint16_t AllocatePort();
};
