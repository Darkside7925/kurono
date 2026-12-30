#include "tcpip.h"
#include "ipv6.h"
#include "dhcp.h"          // lease kept alive even when the network kproc starves
#include "netfilter.h"           // packet-filter hooks on the ipv4 datapath
#include "../drivers/e1000.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../kernel/time.h"
#include "../shell/shell.h"
#include "../proc/scheduler.h"    // cooperative yield in network wait loops
#include "../proc/spinlock.h"
#include "../proc/smp.h"
#include "../system/logging.h"   // notable net events -> /kurono/var/log/network.log

bool ls_boot_flag(const char* token);

// tiny helpers for serial diag
static void slog(const char* s){ SerialLogger::Log(s); }
extern bool ls_boot_flag(const char* token);   // linux_syscall.cpp

// failed sends: one line a second with the counts, not one line per frame, since
// with the link down every retransmit, arp and ping logs its own.
// kurono.net.txlog=each logs every frame.
static void tx_fail_note(const char* why) {
    static uint32_t s_last, s_n;
    static int s_each = -1;
    if (s_each < 0) s_each = ls_boot_flag("kurono.net.txlog=each") ? 1 : 0;
    s_n++;
    uint32_t now = Timer::GetTicks();
    if (!s_each && s_last && (uint32_t)(now - s_last) < 1000u) return;
    s_last = now ? now : 1;
    SerialLogger::Log("[ETH:TX] "); SerialLogger::LogDec((int)s_n);
    SerialLogger::Log(" failed, last: "); SerialLogger::Log(why);
    SerialLogger::Log("\r\n");
    s_n = 0;
}

// a made up qemu address (10.0.2.15) on a real network card sent real traffic to nowhere and let
// every call wait out its timeout. on bare metal there is no address until dhcp gives one; in a
// virtual machine the old defaults stay. kurono.net.fakeip=1 keeps them everywhere, =0 drops them
// everywhere (to test the real card path in qemu).
bool net_fake_defaults() {
    static int on = -1;
    if (on < 0) {
        if (ls_boot_flag("kurono.net.fakeip=1")) on = 1;
        else if (ls_boot_flag("kurono.net.fakeip=0")) on = 0;
        else {
            uint32_t a, b, c, d;
            __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
            on = (c >> 31) & 1;   // hypervisor present
        }
    }
    return on == 1;
}
static bool g_had_ip = false;   // an address was bound at least once

/* cooperative ~1 ms throttle for the network wait loops. Scheduler::SleepMs(1) gives the cpu to
      the next runnable kernel process while the preemptive scheduler is live. Otherwise it halts
      until the next interrupt, so the loop never busy spins. The callers poll the nic again through
      Tick() on every pass. This matches the recv loop pacing in linux_cmds.cpp. */
static inline void net_wait_one_ms() {
    Scheduler::SleepMs(1);
}

// the stack's one lock, taken by the stack itself in every call that changes a socket or
// the nic ring: linux sockets hold g_net_lock around their calls, but kpkg, the resolver
// and the tick loops never did, and two cpus in SendIPv4 wedged the transmit ring for
// good. order g_net_lock -> this. recursive per task (Tick -> rx -> reply); a wait inside
// Connect or Send lets it go.
namespace {
Spinlock g_tcp_lock;
volatile uintptr_t g_tcp_owner = 0;
uint32_t g_tcp_depth = 0;
uintptr_t tcp_self() {
    Process* p = Scheduler::GetCurrentProcess();
    return p ? (uintptr_t)p : (uintptr_t)SMP::CpuIndex() + 1u;
}
struct TcpLock {
    TcpLock() {
        const uintptr_t me = tcp_self();
        if (__atomic_load_n(&g_tcp_owner, __ATOMIC_RELAXED) != me) {
            while (!g_tcp_lock.TryLock()) {
                SMP::ServicePendingTlbInline();
                __asm__ __volatile__("pause");
            }
            __atomic_store_n(&g_tcp_owner, me, __ATOMIC_RELAXED);
        }
        g_tcp_depth++;
    }
    ~TcpLock() {
        if (--g_tcp_depth) return;
        __atomic_store_n(&g_tcp_owner, (uintptr_t)0, __ATOMIC_RELAXED);
        g_tcp_lock.Unlock();
    }
};
struct TcpUnlocked {   // for the length of a wait
    uint32_t depth = g_tcp_depth;
    TcpUnlocked() {
        g_tcp_depth = 0;
        __atomic_store_n(&g_tcp_owner, (uintptr_t)0, __ATOMIC_RELAXED);
        g_tcp_lock.Unlock();
    }
    ~TcpUnlocked() {
        while (!g_tcp_lock.TryLock()) {
            SMP::ServicePendingTlbInline();
            __asm__ __volatile__("pause");
        }
        __atomic_store_n(&g_tcp_owner, tcp_self(), __ATOMIC_RELAXED);
        g_tcp_depth = depth;
    }
};
}  // namespace

// netfilter glue
// map an ipv4 protocol byte onto the netfilter match enum. unknown protocols
// evaluate as PROTO_ANY so they only match wildcard-proto rules.
static inline Netfilter::MatchProto nf_proto(uint8_t ip_proto) {
    switch (ip_proto) {
        case IP_PROTO_ICMP: return Netfilter::PROTO_ICMP;
        case IP_PROTO_TCP:  return Netfilter::PROTO_TCP;
        case IP_PROTO_UDP:  return Netfilter::PROTO_UDP;
        default:            return Netfilter::PROTO_ANY;
    }
}

// pull src/dst ports off a tcp/udp transport header (both keep the two port
// words first, network order). anything else reports port 0.
static inline void nf_ports(uint8_t ip_proto, const uint8_t* l4, int l4_len,
                            uint16_t* sport, uint16_t* dport) {
    *sport = 0; *dport = 0;
    if ((ip_proto == IP_PROTO_TCP || ip_proto == IP_PROTO_UDP) && l4 && l4_len >= 4) {
        *sport = (uint16_t)(((uint16_t)l4[0] << 8) | l4[1]);
        *dport = (uint16_t)(((uint16_t)l4[2] << 8) | l4[3]);
    }
}

// rate-limited drop log: first 4 drops verbatim, then one line per 256 so a
// flood being firewalled can't melt the serial console.
static void slognum(int v);   // defined below; needed here
static void nf_log_drop(const char* where) {
    static uint32_t s_nf_drops = 0;
    uint32_t n = ++s_nf_drops;
    if (n <= 4 || (n & 0xFFu) == 0) {
        slog("[NF] drop @");
        slog(where);
        slog(" total=");
        slognum((int)n);
    }
}
// end netfilter glue

// ring copies: n bytes to or from position pos of a ring of size bytes, in at most two spans.
//
static inline void ring_write(uint8_t* ring, uint32_t size, uint32_t pos, const uint8_t* src, uint32_t n) {
    uint32_t first = size - pos;
    if (first > n) first = n;
    memcpy(ring + pos, src, first);
    if (n > first) memcpy(ring, src + first, n - first);
}
static inline void ring_read(const uint8_t* ring, uint32_t size, uint32_t pos, uint8_t* dst, uint32_t n) {
    uint32_t first = size - pos;
    if (first > n) first = n;
    memcpy(dst, ring + pos, first);
    if (n > first) memcpy(dst + first, ring, n - first);
}

// append to the receive ring (udp records). caller has checked the space. rx_count is atomic:
// RxAvailable reads it without the lock.
static inline void tcp_ring_push(NetSocket* s, const uint8_t* src, int n) {
    if (n <= 0) return;
    ring_write(s->rx_buf, s->rx_size, (uint32_t)(s->rx_head + s->rx_count) % s->rx_size, src, (uint32_t)n);
    __atomic_add_fetch(&s->rx_count, n, __ATOMIC_RELEASE);
}

// pop n bytes from the rx ring into dst (or discard when dst is null). caller has verified
// rx_count >= n.
static inline void tcp_ring_pop(NetSocket* s, uint8_t* dst, int n) {
    if (n <= 0) return;
    if (dst) ring_read(s->rx_buf, s->rx_size, (uint32_t)s->rx_head, dst, (uint32_t)n);
    s->rx_head = (int)(((uint32_t)s->rx_head + (uint32_t)n) % s->rx_size);
    __atomic_sub_fetch(&s->rx_count, n, __ATOMIC_RELEASE);
}

// udp datagram record header pushed ahead of each payload in the rx ring so
// RecvFrom returns DISTINCT datagrams with their true source. without framing
// the ring concatenated datagrams and remote_ip/port were clobbered per packet
// - musl's resolver (parallel A+AAAA on one socket, memcmp on the reply
// source) breaks on both.
struct UdpRecHdr {
    uint16_t len;        // payload bytes following this header
    uint16_t src_port;   // datagram source port (host order)
    uint32_t src_ip;     // datagram source ip (host order)
} __attribute__((packed));
static void sloghex(uint32_t v){
    char b[12]; b[0]='0'; b[1]='x';
    const char* h = "0123456789ABCDEF";
    for (int i=0;i<8;i++) b[2+i]=h[(v>>((7-i)*4))&0xF];
    b[10]='\r'; b[11]='\n';
    char b2[13]; for(int i=0;i<12;i++) b2[i]=b[i]; b2[12]=0;
    SerialLogger::Log(b2);
}
static void slognum(int v){
    char b[16]; int n=0; if(v<0){ b[n++]='-'; v=-v; }
    char t[12]; int ti=0; if(v==0) t[ti++]='0';
    while(v){ t[ti++]=(char)('0'+(v%10)); v/=10; }
    while(ti) b[n++]=t[--ti];
    b[n++]='\r'; b[n++]='\n'; b[n]=0;
    SerialLogger::Log(b);
}
bool TCPStack::initialized = false;
uint32_t TCPStack::local_ip = 0;
uint32_t TCPStack::subnet_mask = 0;
uint32_t TCPStack::gateway = 0;
uint32_t TCPStack::dns_server = 0;
uint8_t TCPStack::mac[6] = {};

ARPEntry TCPStack::arp_cache[ARP_CACHE_SIZE] = {};
TCPStack::SockTable TCPStack::sockets = {};
// stream buffers.
namespace {
uint64_t g_buf_extra = 0;          // bytes allocated beyond TCP_BUF_MIN per buffer
uint32_t g_busy_ms = 0;

bool tcp_wscale_on() {
    static int on = -1;
    if (on < 0) on = ls_boot_flag("kurono.net.wscale=0") ? 0 : 1;
    return on != 0;
}
// how far one buffer may grow on this machine, and all of them together
uint32_t tcp_buf_cap() {
    if (!tcp_wscale_on()) return TCP_BUF_MIN;
    const uint64_t mem = PMM::GetTotalMemory();
    if (mem >= (1800ull << 20)) return TCP_BUF_MAX;
    if (mem >= (900ull << 20)) return 1u << 20;
    return 256u << 10;
}
uint64_t tcp_buf_budget() { return PMM::GetTotalMemory() / 32; }

uint8_t* tcp_buf_alloc(uint32_t size) {
    const uint64_t extra = size > TCP_BUF_MIN ? size - TCP_BUF_MIN : 0;
    if (extra && g_buf_extra + extra > tcp_buf_budget()) return nullptr;
    uint8_t* p = (uint8_t*)KernelHeap::Alloc(size);
    if (p) g_buf_extra += extra;
    return p;
}
void tcp_buf_free(uint8_t* p, uint32_t size) {
    if (!p) return;
    if (size > TCP_BUF_MIN) g_buf_extra -= size - TCP_BUF_MIN;
    KernelHeap::Free(p);
}
}  // namespace

// a new receive ring of that size, keeping what is readable and what waits beyond a gap
static bool tcp_rx_resize(NetSocket* s, uint32_t size) {
    uint32_t keep = (uint32_t)s->rx_count;
    if (s->ooo.n) keep += s->ooo.end[s->ooo.n - 1] - s->tcp_ack;
    if (size < keep) return false;
    uint8_t* p = tcp_buf_alloc(size);
    if (!p) return false;
    if (s->rx_buf) {
        if (keep > s->rx_size) keep = s->rx_size;
        ring_read(s->rx_buf, s->rx_size, (uint32_t)s->rx_head, p, keep);
        tcp_buf_free(s->rx_buf, s->rx_size);
    }
    s->rx_buf = p;
    s->rx_size = size;
    s->rx_head = 0;
    s->rx_since_grow = 0;
    return true;
}

static bool tcp_tx_resize(NetSocket* s, uint32_t size) {
    if (size < s->tx_len_q) return false;
    uint8_t* p = tcp_buf_alloc(size);
    if (!p) return false;
    if (s->tx_buf_ring) {
        ring_read(s->tx_buf_ring, s->tx_size, s->tx_head, p, s->tx_len_q);
        tcp_buf_free(s->tx_buf_ring, s->tx_size);
    }
    s->tx_buf_ring = p;
    s->tx_size = size;
    s->tx_head = 0;
    return true;
}

static void tcp_free_lazy_bufs(NetSocket* s) {
    tcp_buf_free(s->rx_buf, s->rx_size);
    tcp_buf_free(s->tx_buf_ring, s->tx_size);
    s->rx_buf = nullptr; s->tx_buf_ring = nullptr;
    s->rx_size = s->tx_size = 0;
    s->rx_count = 0; s->rx_head = 0;
    s->tx_len_q = s->tx_head = 0;
    s->ooo.n = 0; s->sacked.n = 0;
}

// add [a, b) to a set of ranges. returns the index holding it, or -1 when the set is full.
//
static int tcp_ranges_add(TcpRanges* r, uint32_t a, uint32_t b) {
    int i = 0;
    while (i < r->n && (int32_t)(r->end[i] - a) < 0) i++;
    int j = i;
    while (j < r->n && (int32_t)(r->start[j] - b) <= 0) j++;
    if (j == i) {                       // touches nothing: insert
        if (r->n >= TCP_RANGES) return -1;
        for (int k = r->n; k > i; k--) { r->start[k] = r->start[k - 1]; r->end[k] = r->end[k - 1]; }
        r->start[i] = a; r->end[i] = b; r->n++;
        return i;
    }
    if ((int32_t)(r->start[i] - a) < 0) a = r->start[i];
    if ((int32_t)(r->end[j - 1] - b) > 0) b = r->end[j - 1];
    r->start[i] = a; r->end[i] = b;
    const int gone = j - i - 1;
    for (int k = i + 1; k + gone < r->n; k++) { r->start[k] = r->start[k + gone]; r->end[k] = r->end[k + gone]; }
    r->n -= gone;
    return i;
}
// forget everything before seq
static void tcp_ranges_trim(TcpRanges* r, uint32_t seq) {
    int d = 0;
    while (d < r->n && (int32_t)(r->end[d] - seq) <= 0) d++;
    for (int k = 0; k + d < r->n; k++) { r->start[k] = r->start[k + d]; r->end[k] = r->end[k + d]; }
    r->n -= d;
    if (r->n && (int32_t)(r->start[0] - seq) < 0) r->start[0] = seq;
}
NetStats TCPStack::stats = {};
PendingIPv4Frame TCPStack::pending_ipv4[PENDING_IPV4_TX] = {};

uint16_t TCPStack::next_ephemeral_port = 49152;
uint16_t TCPStack::ip_ident = 1;

namespace {
bool     g_ping_waiting = false;
bool     g_ping_reply_ready = false;
uint16_t g_ping_expect_id = 0;
uint16_t g_ping_expect_seq = 0;
uint16_t g_ping_next_id = 0x1234;
uint16_t g_ping_next_seq = 1;
uint32_t g_ping_expect_ip = 0;
uint32_t g_ping_sent_ms = 0;
uint32_t g_ping_rtt_ms = 0;

bool SeqBefore(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) < 0;
}

bool SeqAfter(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

bool BytesEqual(const uint8_t* a, const uint8_t* b, int len) {
    for (int i = 0; i < len; i++) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

// rfc 6298 default initial rto is 1s; we clamp the smoothed value to 200ms at
// the low end (a fast lan should not wait a second to retransmit) and 8s at
// the high end (a dead peer should be torn down in bounded time).
static uint32_t TcpRtoBase(const NetSocket* s) {
    uint32_t rto = s->rto_ms ? s->rto_ms : 1000u;
    if (rto < 200u) rto = 200u;
    if (rto > 8000u) rto = 8000u;
    return rto;
}

static uint32_t TcpRtoFor(const NetSocket* s, uint32_t retries) {
    uint32_t rto = TcpRtoBase(s);
    uint32_t shift = retries > 4u ? 4u : retries;
    uint64_t v = (uint64_t)rto << shift;
    if (v > 8000u) v = 8000u;
    return (uint32_t)v;
}

// one rtt sample per acked measurement; retransmitted segments never feed the
// estimator (karn's rule), and an ack that does not cover rtt_seq is ignored.
//
static void TcpRttSample(NetSocket* s, uint32_t now_ms) {
    if (!s || !s->rtt_pending) return;
    uint32_t sample = now_ms - s->rtt_sent_ms;
    s->rtt_pending = false;
    if (sample == 0) sample = 1;
    if (sample > 60000u) sample = 60000u;
    if (!s->rtt_valid) {
        s->srtt_ms = sample;
        s->rttvar_ms = sample / 2;
        s->rtt_valid = true;
    } else {
        int32_t d = (int32_t)s->srtt_ms - (int32_t)sample;
        if (d < 0) d = -d;
        s->rttvar_ms = (3u * s->rttvar_ms + (uint32_t)d) / 4u;
        s->srtt_ms = (7u * s->srtt_ms + sample) / 8u;
    }
    uint32_t rto = s->srtt_ms + 4u * s->rttvar_ms;
    if (rto < 200u) rto = 200u;
    if (rto > 8000u) rto = 8000u;
    s->rto_ms = rto;
    if (s->rtt_logs < 2) {
        s->rtt_logs++;
        slog("[TCP] rtt sample ");
        slognum((int)sample);
        slog("[TCP] srtt ");
        slognum((int)s->srtt_ms);
        slog("[TCP] rto ");
        slognum((int)s->rto_ms);
    }
}

}

uint16_t TCPStack::htons(uint16_t val) {
    return ((val & 0xFF) << 8) | ((val >> 8) & 0xFF);
}

uint32_t TCPStack::htonl(uint32_t val) {
    return ((val & 0xFF) << 24) | (((val >> 8) & 0xFF) << 16) |
           (((val >> 16) & 0xFF) << 8) | ((val >> 24) & 0xFF);
}

uint16_t TCPStack::ntohs(uint16_t val) { return htons(val); }
uint32_t TCPStack::ntohl(uint32_t val) { return htonl(val); }

static uint32_t ChecksumAccumulate(const void* data, int len, uint32_t sum = 0) {
    const uint8_t* bytes = (const uint8_t*)data;
    while (len > 1) {
        sum += ((uint32_t)bytes[0] << 8) | (uint32_t)bytes[1];
        bytes += 2;
        len -= 2;
    }
    if (len == 1)
        sum += (uint32_t)bytes[0] << 8;
    return sum;
}

static uint16_t ChecksumFinish(uint32_t sum) {
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)(~sum);
}

uint32_t TCPStack::MakeIP(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | d;
}

void TCPStack::FormatIP(uint32_t ip, char* out) {
    auto write_num = [&](uint8_t val) {
        if (val >= 100) { *out++ = '0' + (val / 100); val %= 100; *out++ = '0' + (val / 10); val %= 10; }
        else if (val >= 10) { *out++ = '0' + (val / 10); val %= 10; }
        *out++ = '0' + val;
    };
    write_num((ip >> 24) & 0xFF); *out++ = '.';
    write_num((ip >> 16) & 0xFF); *out++ = '.';
    write_num((ip >> 8) & 0xFF);  *out++ = '.';
    write_num(ip & 0xFF);
    *out = 0;
}

uint16_t TCPStack::Checksum(const void* data, int len) {
    return ChecksumFinish(ChecksumAccumulate(data, len));
}

uint16_t TCPStack::TCPChecksum(const IPv4Header* ip, const TCPHeader* tcp,
                               const void* payload, int payload_len) {
    // pseudo header: src_ip(4) + dst_ip(4) + zero(1) + proto(1) + tcp_len(2)
    struct {
        uint32_t src_ip;
        uint32_t dst_ip;
        uint8_t  zero;
        uint8_t  protocol;
        uint16_t tcp_length;
    } __attribute__((packed)) pseudo;

    int tcp_header_len = ((tcp->data_offset >> 4) & 0xF) * 4;
    if (tcp_header_len < (int)sizeof(TCPHeader))
        tcp_header_len = sizeof(TCPHeader);
    int tcp_total = tcp_header_len + payload_len;
    pseudo.src_ip = ip->src_ip;
    pseudo.dst_ip = ip->dst_ip;
    pseudo.zero = 0;
    pseudo.protocol = IP_PROTO_TCP;
    pseudo.tcp_length = htons(tcp_total);

    uint32_t sum = 0;
    sum = ChecksumAccumulate(&pseudo, sizeof(pseudo), sum);
    sum = ChecksumAccumulate(tcp, tcp_header_len, sum);
    sum = ChecksumAccumulate(payload, payload_len, sum);
    return ChecksumFinish(sum);
}

// append one zeroed chunk. lock-free publish: the loser of a race frees its copy.
bool TCPStack::SockTable::Grow() {
    int n = __atomic_load_n(&nch, __ATOMIC_ACQUIRE);
    if (n >= MAX_SOCKETS / SOCK_CHUNK) return false;
    SockChunk* c = (SockChunk*)KernelHeap::Alloc(sizeof(SockChunk));
    if (!c) return false;
    memset(c, 0, sizeof(SockChunk));
    SockChunk* expect = nullptr;
    if (__atomic_compare_exchange_n(&ch[n], &expect, c, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_compare_exchange_n(&nch, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    } else {
        KernelHeap::Free(c);
        // someone published ch[n]; make sure nch covers it.
        __atomic_compare_exchange_n(&nch, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    return true;
}

bool TCPStack::Init() {
    initialized = false;

    for (int i = 0; i < sockets.Count(); i++) sockets[i].active = false;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) arp_cache[i].valid = false;
    for (int i = 0; i < PENDING_IPV4_TX; i++) pending_ipv4[i].active = false;

    stats = {};

    // check if e1000 is available
    if (!E1000::IsDetected()) return false;

    // get mac address from e1000
    E1000::GetMAC(mac);

    // default ip config (can be changed later via dhcp or static)
    bool fake = net_fake_defaults();   // qemu only, else zero until dhcp
    local_ip = fake ? MakeIP(10, 0, 2, 15) : 0;
    subnet_mask = fake ? MakeIP(255, 255, 255, 0) : 0;
    gateway = fake ? MakeIP(10, 0, 2, 2) : 0;
    dns_server = fake ? MakeIP(10, 0, 2, 3) : 0;
    g_had_ip = fake;

    // seed the ephemeral source port from rdtsc so successive boots (and
    // reconnects to the same server) don't reuse the identical 4-tuple - a
    // server still holding TIME_WAIT state for the old tuple answers a fresh
    // syn with a bare challenge-ack instead of syn-ack (rfc 5961), so the
    // handshake never completes.
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    next_ephemeral_port = (uint16_t)(49152u + ((lo ^ hi) % (65535u - 49152u)));

    initialized = true;
    return true;
}

bool TCPStack::IsUp() { return initialized && E1000::IsDetected() && E1000::IsLinkUp(); }

void TCPStack::SetIP(uint32_t ip) {
    bool back = local_ip == 0 && ip != 0;
    local_ip = ip;
    if (ip) g_had_ip = true;
    if (!back) return;
    // segments held while there was no address go out on the next tick
    uint32_t due = Timer::GetTicks() - 60000u;
    for (int i = 0; i < sockets.Count(); i++) {
        NetSocket& s = sockets[i];
        if (!s.active || s.type != SOCK_STREAM) continue;
        if (s.tx_pending) s.tx_last_tx_ms = due;
        if (s.tx_len_q) s.rto_start_ms = due;
    }
}
void TCPStack::SetSubnetMask(uint32_t mask) { subnet_mask = mask; }
void TCPStack::SetGateway(uint32_t gw) { gateway = gw; }
void TCPStack::SetDNS(uint32_t dns) { dns_server = dns; }
uint32_t TCPStack::GetIP() { return local_ip; }
uint32_t TCPStack::GetSubnetMask() { return subnet_mask; }
uint32_t TCPStack::GetGateway() { return gateway; }
uint32_t TCPStack::GetDNS() { return dns_server; }
bool (*volatile g_tcpip_ipv4_rx_hook)(const void* ip_packet, int len) = nullptr;
const uint8_t* TCPStack::GetMAC() { return mac; }
void TCPStack::SetMAC(const uint8_t m[6]) { for (int i = 0; i < 6; i++) mac[i] = m[i]; }

void TCPStack::ClearARP() {
    IPv6::LinkChanged();   // the same moments: a new uplink or network
    for (int i = 0; i < ARP_CACHE_SIZE; i++) arp_cache[i].valid = false;
}

bool TCPStack::ARPLookup(uint32_t ip, uint8_t* mac_out) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && arp_cache[i].ip == ip) {
            for (int j = 0; j < 6; j++) mac_out[j] = arp_cache[i].mac[j];
            return true;
        }
    }
    return false;
}

void TCPStack::ARPRequest(uint32_t ip) {
    uint8_t frame[ETH_HLEN + sizeof(ARPHeader)];
    EthernetHeader* eth = (EthernetHeader*)frame;
    ARPHeader* arp = (ARPHeader*)(frame + ETH_HLEN);

    // broadcast mac
    for (int i = 0; i < 6; i++) eth->dst_mac[i] = 0xFF;
    for (int i = 0; i < 6; i++) eth->src_mac[i] = mac[i];
    eth->ethertype = htons(ETH_TYPE_ARP);

    arp->hw_type = htons(1);
    arp->proto_type = htons(0x0800);
    arp->hw_len = 6;
    arp->proto_len = 4;
    arp->opcode = htons(ARP_OP_REQUEST);
    for (int i = 0; i < 6; i++) arp->sender_mac[i] = mac[i];
    arp->sender_ip[0] = (local_ip >> 24) & 0xFF;
    arp->sender_ip[1] = (local_ip >> 16) & 0xFF;
    arp->sender_ip[2] = (local_ip >> 8) & 0xFF;
    arp->sender_ip[3] = local_ip & 0xFF;
    for (int i = 0; i < 6; i++) arp->target_mac[i] = 0;
    arp->target_ip[0] = (ip >> 24) & 0xFF;
    arp->target_ip[1] = (ip >> 16) & 0xFF;
    arp->target_ip[2] = (ip >> 8) & 0xFF;
    arp->target_ip[3] = ip & 0xFF;

    E1000::Send(frame, sizeof(frame));
    stats.arp_requests++;
    stats.packets_tx++;
}

void TCPStack::ProcessARP(const void* data, int len) {
    if (len < (int)sizeof(ARPHeader)) {
        slog("[ARP] short frame, dropping\r\n");
        return;
    }
    const ARPHeader* arp = (const ARPHeader*)data;

    uint32_t sender_ip = ((uint32_t)arp->sender_ip[0] << 24) |
                         ((uint32_t)arp->sender_ip[1] << 16) |
                         ((uint32_t)arp->sender_ip[2] << 8) |
                         arp->sender_ip[3];
    uint32_t target_ip = ((uint32_t)arp->target_ip[0] << 24) |
                         ((uint32_t)arp->target_ip[1] << 16) |
                         ((uint32_t)arp->target_ip[2] << 8) |
                         arp->target_ip[3];

    uint16_t op = ntohs(arp->opcode);
    slog(op == ARP_OP_REQUEST ? "[ARP] REQUEST sender="
                              : (op == ARP_OP_REPLY ? "[ARP] REPLY   sender="
                                                    : "[ARP] op=?    sender="));
    sloghex(sender_ip);
    slog("[ARP]   target=");
    sloghex(target_ip);

    // update arp cache with sender info
    bool found = false;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && arp_cache[i].ip == sender_ip) {
            for (int j = 0; j < 6; j++) arp_cache[i].mac[j] = arp->sender_mac[j];
            arp_cache[i].timestamp = Time::GetTicks();
            found = true;
            break;
        }
    }
    // a new entry only for a host that talks to us, else a busy lan's chatter fills
    // the table. a full table gives up its oldest entry, never the gateway's
    if (!found && sender_ip && (target_ip == local_ip || sender_ip == gateway)) {
        int slot = -1;
        for (int i = 0; i < ARP_CACHE_SIZE; i++) {
            if (!arp_cache[i].valid) { slot = i; break; }
            if (arp_cache[i].ip == gateway) continue;
            if (slot < 0 || arp_cache[i].timestamp < arp_cache[slot].timestamp) slot = i;
        }
        arp_cache[slot].ip = sender_ip;
        for (int j = 0; j < 6; j++) arp_cache[slot].mac[j] = arp->sender_mac[j];
        arp_cache[slot].valid = true;
        arp_cache[slot].timestamp = Time::GetTicks();
    }

    // we just learned sender_ip's MAC: flush every packet queued on it AT ONCE,
    // exactly when the resolution lands (linux neigh_update drains arp_queue on
    // the reply) rather than waiting for the next 10ms poll. this is what makes a
    // burst of parallel connects go out the instant the gateway answers.
    ServicePendingIPv4();

    // reply to requests for our ip
    if (ntohs(arp->opcode) == ARP_OP_REQUEST && target_ip == local_ip) {
        uint8_t frame[ETH_HLEN + sizeof(ARPHeader)];
        EthernetHeader* eth = (EthernetHeader*)frame;
        ARPHeader* reply = (ARPHeader*)(frame + ETH_HLEN);

        for (int i = 0; i < 6; i++) eth->dst_mac[i] = arp->sender_mac[i];
        for (int i = 0; i < 6; i++) eth->src_mac[i] = mac[i];
        eth->ethertype = htons(ETH_TYPE_ARP);

        reply->hw_type = htons(1);
        reply->proto_type = htons(0x0800);
        reply->hw_len = 6;
        reply->proto_len = 4;
        reply->opcode = htons(ARP_OP_REPLY);
        for (int i = 0; i < 6; i++) reply->sender_mac[i] = mac[i];
        reply->sender_ip[0] = (local_ip >> 24) & 0xFF;
        reply->sender_ip[1] = (local_ip >> 16) & 0xFF;
        reply->sender_ip[2] = (local_ip >> 8) & 0xFF;
        reply->sender_ip[3] = local_ip & 0xFF;
        for (int i = 0; i < 6; i++) reply->target_mac[i] = arp->sender_mac[i];
        for (int i = 0; i < 4; i++) reply->target_ip[i] = arp->sender_ip[i];

        E1000::Send(frame, sizeof(frame));
        stats.arp_replies++;
        stats.packets_tx++;
    }
}

bool TCPStack::SendEthernet(const uint8_t* dst_mac, uint16_t ethertype,
                           const void* payload, int len) {
    if (len > ETH_MTU) {
        slog("[ETH:TX] reject: payload > ETH_MTU\r\n");
        return false;
    }
    if (!E1000::IsDetected() || !E1000::IsLinkUp()) {
        tx_fail_note("link down");
        stats.errors_tx++;
        return false;
    }

    uint8_t frame[ETH_FRAME_MAX];
    EthernetHeader* eth = (EthernetHeader*)frame;

    for (int i = 0; i < 6; i++) eth->dst_mac[i] = dst_mac[i];
    for (int i = 0; i < 6; i++) eth->src_mac[i] = mac[i];
    eth->ethertype = htons(ethertype);

    const uint8_t* src = (const uint8_t*)payload;
    for (int i = 0; i < len; i++) frame[ETH_HLEN + i] = src[i];

    bool ok = E1000::Send(frame, ETH_HLEN + len);
    if (!ok) {
        tx_fail_note("the driver refused the frame");
        stats.errors_tx++;
        return false;
    }
    stats.packets_tx++;
    stats.bytes_tx += ETH_HLEN + len;
    return true;
}

bool TCPStack::SendIPv4(uint32_t dst_ip, uint8_t proto, const void* payload, int len) {
    if (len < 0 || len > (int)(ETH_MTU - sizeof(IPv4Header))) {
        slog("[IPv4:TX] reject: payload too large\r\n");
        stats.errors_tx++;
        return false;
    }

    // egress netfilter runs OUTPUT then POSTROUTING before the frame is built. a
    // filtered packet is discarded silently and the caller sees a tx failure.
    if (Netfilter::IsEngaged()) {
        Netfilter::MatchProto mp = nf_proto(proto);
        uint16_t sport, dport;
        nf_ports(proto, (const uint8_t*)payload, len, &sport, &dport);
        uint32_t plen = (uint32_t)(sizeof(IPv4Header) + (uint32_t)len);
        Netfilter::Action act = Netfilter::Evaluate(
            Netfilter::HOOK_OUTPUT, mp, local_ip, dst_ip, sport, dport,
            nullptr, "eth0", plen);
        if (act == Netfilter::NF_DROP || act == Netfilter::NF_REJECT) {
            stats.dropped++;
            nf_log_drop("OUTPUT");
            return false;
        }
        act = Netfilter::Evaluate(
            Netfilter::HOOK_POSTROUTING, mp, local_ip, dst_ip, sport, dport,
            nullptr, "eth0", plen);
        if (act == Netfilter::NF_DROP || act == Netfilter::NF_REJECT) {
            stats.dropped++;
            nf_log_drop("POSTROUTING");
            return false;
        }
    }

    // an ipv6 host leaves through the ipv6 code
    int v6 = IPv6::Send(dst_ip, proto, payload, len);
    if (v6 >= 0) {
        if (v6) stats.packets_tx++;
        return v6 > 0;
    }

    static int s_send_log = 0;
    if (s_send_log++ < 10) {
        slog("[IPv4:TX] dst=");
        sloghex(dst_ip);
        slog("[IPv4:TX]   proto=");
        slognum((int)proto);
        slog("[IPv4:TX]   plen=");
        slognum(len);
    }
    uint8_t pkt[ETH_MTU];
    IPv4Header* ip = (IPv4Header*)pkt;

    ip->ver_ihl = 0x45; // ipv4, 5 words header
    ip->tos = 0;
    ip->total_length = htons(sizeof(IPv4Header) + len);
    ip->identification = htons(ip_ident++);
    ip->flags_fragment = 0;
    ip->ttl = (dst_ip >> 8) == 0xE00000u ? 255 : 64;   // local multicast such as mdns
    ip->protocol = proto;
    ip->checksum = 0;
    // no address was ever given: only broadcast and multicast (dhcp) may leave
    if (!local_ip && !g_had_ip && (dst_ip >> 28) != 0xE && dst_ip != 0xFFFFFFFFu && !net_fake_defaults()) {
        stats.errors_tx++;
        return false;
    }
    ip->src_ip = htonl(local_ip);
    ip->dst_ip = htonl(dst_ip);

    ip->checksum = htons(Checksum(ip, sizeof(IPv4Header)));

    // copy payload
    const uint8_t* src = (const uint8_t*)payload;
    for (int i = 0; i < len && i < (int)(ETH_MTU - sizeof(IPv4Header)); i++)
        pkt[sizeof(IPv4Header) + i] = src[i];

    // multicast and broadcast have fixed ethernet addresses
    if ((dst_ip >> 28) == 0xE || dst_ip == 0xFFFFFFFFu) {
        uint8_t gm[6] = { 0x01, 0x00, 0x5E, (uint8_t)((dst_ip >> 16) & 0x7F), (uint8_t)(dst_ip >> 8), (uint8_t)dst_ip };
        if (dst_ip == 0xFFFFFFFFu) for (int i = 0; i < 6; i++) gm[i] = 0xFF;
        return SendEthernet(gm, ETH_TYPE_IPV4, pkt, sizeof(IPv4Header) + len);
    }

    // determine next-hop ip
    uint32_t next_hop = dst_ip;
    if ((dst_ip & subnet_mask) != (local_ip & subnet_mask))
        next_hop = gateway;

    // arp lookup (with proper RX polling so the reply actually gets processed)
    uint8_t dst_mac[6];
    if (!ARPLookup(next_hop, dst_mac)) {
        return QueuePendingIPv4(next_hop, pkt, sizeof(IPv4Header) + len);
    }

    return SendEthernet(dst_mac, ETH_TYPE_IPV4, pkt, sizeof(IPv4Header) + len);
}

// a prebuilt packet from the vm nat: route it like SendIPv4 does
bool TCPStack::SendRawIPv4(const void* packet, int len) {
    if (!packet || len < (int)sizeof(IPv4Header) || len > ETH_MTU) return false;
    const IPv4Header* ip = (const IPv4Header*)packet;
    uint32_t dst_ip = ntohl(ip->dst_ip);
    uint32_t next_hop = dst_ip;
    if ((dst_ip & subnet_mask) != (local_ip & subnet_mask)) next_hop = gateway;
    uint8_t dst_mac[6];
    if (!ARPLookup(next_hop, dst_mac)) return QueuePendingIPv4(next_hop, packet, len);
    return SendEthernet(dst_mac, ETH_TYPE_IPV4, packet, len);
}

bool TCPStack::QueuePendingIPv4(uint32_t next_hop, const void* packet, int len) {
    if (!packet || len <= 0 || len > ETH_MTU) {
        stats.errors_tx++;
        return false;
    }

    const uint8_t* bytes = (const uint8_t*)packet;
    for (int i = 0; i < PENDING_IPV4_TX; i++) {
        if (!pending_ipv4[i].active) continue;
        if (pending_ipv4[i].next_hop != next_hop || pending_ipv4[i].len != (uint16_t)len) continue;
        if (!BytesEqual(pending_ipv4[i].packet, bytes, len)) continue;
        return true;
    }

    // one probe per next-hop (linux neighbour model): if another packet is
    // already waiting on THIS next_hop's arp, don't fire a second request - just
    // queue behind it. only the first packet to an unresolved next-hop probes;
    // the reply (ProcessARP) flushes the whole backlog at once.
    bool probe_in_flight = false;
    for (int i = 0; i < PENDING_IPV4_TX; i++) {
        if (pending_ipv4[i].active && pending_ipv4[i].next_hop == next_hop) { probe_in_flight = true; break; }
    }

    for (int i = 0; i < PENDING_IPV4_TX; i++) {
        if (pending_ipv4[i].active) continue;
        pending_ipv4[i].active = true;
        pending_ipv4[i].next_hop = next_hop;
        pending_ipv4[i].len = (uint16_t)len;
        pending_ipv4[i].last_arp_ms = Timer::GetTicks();
        pending_ipv4[i].arp_retries = 1;
        for (int j = 0; j < len; j++) pending_ipv4[i].packet[j] = bytes[j];
        if (!probe_in_flight) ARPRequest(next_hop);   // coalesce: one arp per next-hop
        return true;
    }

    slog("[IPv4:TX] pending ARP queue full\r\n");
    stats.errors_tx++;
    return false;
}

void TCPStack::ServicePendingIPv4() {
    uint8_t dst_mac[6];
    uint32_t now_ms = Timer::GetTicks();
    for (int i = 0; i < PENDING_IPV4_TX; i++) {
        PendingIPv4Frame* entry = &pending_ipv4[i];
        if (!entry->active) continue;

        if (ARPLookup(entry->next_hop, dst_mac)) {
            SendEthernet(dst_mac, ETH_TYPE_IPV4, entry->packet, entry->len);
            entry->active = false;
            continue;
        }

        if ((uint32_t)(now_ms - entry->last_arp_ms) < 250u) {
            continue;
        }

        if (entry->arp_retries >= 8) {
            slog("[IPv4:TX] dropping packet after ARP retries\r\n");
            entry->active = false;
            stats.errors_tx++;
            continue;
        }

        entry->arp_retries++;
        entry->last_arp_ms = now_ms;
        ARPRequest(entry->next_hop);
    }
}

void TCPStack::ProcessRxPacket(const void* data, int length) {
    TcpLock tcp_lock;
    if (length < ETH_HLEN) return;

    stats.packets_rx++;
    stats.bytes_rx += length;

    const EthernetHeader* eth = (const EthernetHeader*)data;
    const uint8_t* payload = (const uint8_t*)data + ETH_HLEN;
    int payload_len = length - ETH_HLEN;

    uint16_t ethertype = ntohs(eth->ethertype);

    switch (ethertype) {
        case ETH_TYPE_ARP:
            ProcessARP(payload, payload_len);
            break;
        case ETH_TYPE_IPV4:
            ProcessIPv4(payload, payload_len);
            break;
        case ETH_TYPE_IPV6:
            // Hand off to the IPv6 stack - it expects the full ethernet
            // frame so it can echo MACs back on replies.
            IPv6::ProcessRx((const unsigned char*)data, length);
            break;
        default: {
            static int s_unk_log = 0;
            if (s_unk_log++ < 4) {
                slog("[ETH:RX] unknown ethertype=");
                sloghex((uint32_t)ethertype);
            }
            stats.dropped++;
            break;
        }
    }
}

// the groups programs joined, so that switches which watch igmp keep sending them
static uint32_t g_groups[8];
static int g_group_refs[8];


void TCPStack::IgmpSend(uint8_t type, uint32_t dst, uint32_t group) {
    uint8_t m[8] = { type, 0, 0, 0, (uint8_t)(group >> 24), (uint8_t)(group >> 16), (uint8_t)(group >> 8), (uint8_t)group };
    uint16_t c = Checksum(m, 8);
    m[2] = (uint8_t)(c >> 8);
    m[3] = (uint8_t)c;
    SendIPv4(dst, 2, m, 8);
}

bool TCPStack::JoinGroup(uint32_t group) {
    TcpLock tcp_lock;
    int free_slot = -1;
    for (int i = 0; i < 8; i++) {
        if (g_group_refs[i] && g_groups[i] == group) { g_group_refs[i]++; return true; }
        if (!g_group_refs[i]) free_slot = i;
    }
    if (free_slot < 0) return false;
    g_groups[free_slot] = group;
    g_group_refs[free_slot] = 1;
    IgmpSend(0x16, group, group);
    return true;
}

bool TCPStack::LeaveGroup(uint32_t group) {
    TcpLock tcp_lock;
    for (int i = 0; i < 8; i++)
        if (g_group_refs[i] && g_groups[i] == group) {
            if (!--g_group_refs[i]) IgmpSend(0x17, 0xE0000002u, group);
            return true;
        }
    return false;
}

// an ipv6 segment, its checksum already verified: hand it to the same code as ipv4
// with a header of the handle and our own address
void TCPStack::InputV6(uint32_t from, uint8_t proto, uint8_t* seg, int len) {
    IPv4Header ip;
    memset(&ip, 0, sizeof(ip));
    ip.ver_ihl = 0x45;
    ip.protocol = proto;
    ip.src_ip = htonl(from);
    ip.dst_ip = htonl(local_ip);
    if (Netfilter::IsEngaged()) {
        uint16_t sport, dport;
        nf_ports(proto, seg, len, &sport, &dport);
        Netfilter::Action act = Netfilter::Evaluate(Netfilter::HOOK_INPUT, nf_proto(proto), from, local_ip,
                                                    sport, dport, "eth0", nullptr, (uint32_t)len + 40);
        if (act == Netfilter::NF_DROP || act == Netfilter::NF_REJECT) { stats.dropped++; return; }
    }
    if (proto == IP_PROTO_TCP && len >= (int)sizeof(TCPHeader)) {
        TCPHeader* tcp = (TCPHeader*)seg;
        int off = ((tcp->data_offset >> 4) & 0xF) * 4;
        if (off < (int)sizeof(TCPHeader) || off > len) return;
        tcp->checksum = 0;
        tcp->checksum = htons(TCPChecksum(&ip, tcp, seg + off, len - off));
        ProcessTCP(&ip, seg, len);
    } else if (proto == IP_PROTO_UDP && len >= (int)sizeof(UDPHeader)) {
        ((UDPHeader*)seg)->checksum = 0;
        ProcessUDP(&ip, seg, len);
    }
}

bool TCPStack::UsesRemote(uint32_t ip) {
    for (int i = 0; i < sockets.Count(); i++)
        if (sockets[i].active && sockets[i].remote_ip == ip) return true;
    return false;
}

void TCPStack::SetFamilies(int sock, bool v6_ok, bool no_v4) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return;
    sockets[sock].v6_ok = v6_ok;
    sockets[sock].no_v4 = no_v4;
}

void TCPStack::ProcessIPv4(const void* data, int len) {
    if (len < (int)sizeof(IPv4Header)) {
        slog("[IPv4] short frame, dropping\r\n");
        return;
    }

    const IPv4Header* ip = (const IPv4Header*)data;
    int ihl = (ip->ver_ihl & 0x0F) * 4;
    if (ihl < 20 || len < ihl) {
        slog("[IPv4] bad ihl, dropping\r\n");
        return;
    }

    if (Checksum(ip, ihl) != 0) {
        slog("[IPv4] bad checksum, dropping\r\n");
        stats.errors_rx++;
        return;
    }

    // Fragmentation: drop fragments cleanly (no reassembly window). The
    // raw bits we care about are the MF flag and any non-zero fragment
    // offset; the upper 3 flag bits live above the offset.
    uint16_t flags_frag = ntohs(ip->flags_fragment);
    uint16_t frag_off   = flags_frag & 0x1FFFu;
    bool mf             = (flags_frag & 0x2000u) != 0;
    if (mf || frag_off != 0) {
        stats.dropped++;
        return;
    }

    const uint8_t* payload = (const uint8_t*)data + ihl;
    int total_len = (int)ntohs(ip->total_length);
    if (total_len < ihl || total_len > len) total_len = len;
    int payload_len = total_len - ihl;
    if (payload_len < 0) payload_len = 0;

    // an ipv4 packet must not pose as one of the ipv6 handles
    {
        IPv6Core::Addr a6;
        if (IPv6Core::Lookup(ntohl(ip->src_ip), &a6)) { stats.dropped++; return; }
    }

    // the vm nat takes replies to its own translations first
    {
        bool (*hook)(const void*, int) = g_tcpip_ipv4_rx_hook;
        if (hook && hook(data, total_len)) return;
    }

    // ingress netfilter runs PREROUTING then INPUT. this stack never forwards, REJECT
    // is a silent drop, and IsEngaged is one load per packet with no rules.
    if (Netfilter::IsEngaged()) {
        Netfilter::MatchProto mp = nf_proto(ip->protocol);
        uint16_t sport, dport;
        nf_ports(ip->protocol, payload, payload_len, &sport, &dport);
        uint32_t sip = ntohl(ip->src_ip);
        uint32_t dip = ntohl(ip->dst_ip);
        Netfilter::Action act = Netfilter::Evaluate(
            Netfilter::HOOK_PREROUTING, mp, sip, dip, sport, dport,
            "eth0", nullptr, (uint32_t)total_len);
        if (act == Netfilter::NF_DROP || act == Netfilter::NF_REJECT) {
            stats.dropped++;
            nf_log_drop("PREROUTING");
            return;
        }
        act = Netfilter::Evaluate(
            Netfilter::HOOK_INPUT, mp, sip, dip, sport, dport,
            "eth0", nullptr, (uint32_t)total_len);
        if (act == Netfilter::NF_DROP || act == Netfilter::NF_REJECT) {
            stats.dropped++;
            nf_log_drop("INPUT");
            return;
        }
    }

    // verbose: first ~10 IPv4 packets
    static int s_ipv4_log = 0;
    if (s_ipv4_log++ < 10) {
        slog("[IPv4] RX src=");
        sloghex(ntohl(ip->src_ip));
        slog("[IPv4]    dst=");
        sloghex(ntohl(ip->dst_ip));
        slog("[IPv4]    proto=");
        slognum((int)ip->protocol);
        slog("[IPv4]    plen=");
        slognum(payload_len);
    }

    // an igmp membership query: report what we joined
    if (ip->protocol == 2 && payload_len >= 8 && payload[0] == 0x11) {
        for (int i = 0; i < 8; i++)
            if (g_group_refs[i]) IgmpSend(0x16, g_groups[i], g_groups[i]);
        return;
    }

    switch (ip->protocol) {
        case IP_PROTO_ICMP:
            ProcessICMP(ip, payload, payload_len);
            break;
        case IP_PROTO_TCP:
            ProcessTCP(ip, payload, payload_len);
            break;
        case IP_PROTO_UDP:
            ProcessUDP(ip, payload, payload_len);
            break;
        default:
            slog("[IPv4] unknown proto, dropping\r\n");
            stats.dropped++;
            break;
    }
}

void TCPStack::ProcessICMP(const IPv4Header* ip_hdr, const void* data, int len) {
    if (len < (int)sizeof(ICMPHeader)) return;
    stats.icmp_rx++;

    const ICMPHeader* icmp = (const ICMPHeader*)data;
    uint32_t sender_ip = ntohl(ip_hdr->src_ip);

    if (icmp->type == ICMP_TYPE_ECHO_REQUEST) {
        // send echo reply
        uint8_t reply_buf[ETH_MTU];
        int copy_len = len;
        if (copy_len > (int)(ETH_MTU - sizeof(IPv4Header))) copy_len = ETH_MTU - sizeof(IPv4Header);

        // copy original icmp data
        const uint8_t* src = (const uint8_t*)data;
        for (int i = 0; i < copy_len; i++) reply_buf[i] = src[i];

        // change type to reply
        ICMPHeader* reply_icmp = (ICMPHeader*)reply_buf;
        reply_icmp->type = ICMP_TYPE_ECHO_REPLY;
        reply_icmp->code = 0;
        reply_icmp->checksum = 0;
        reply_icmp->checksum = htons(Checksum(reply_buf, copy_len));

        SendIPv4(sender_ip, IP_PROTO_ICMP, reply_buf, copy_len);
        stats.icmp_tx++;
    } else if (icmp->type == ICMP_TYPE_ECHO_REPLY) {
        uint16_t reply_id = ntohs(icmp->identifier);
        uint16_t reply_seq = ntohs(icmp->sequence);
        if (g_ping_waiting && sender_ip == g_ping_expect_ip &&
            reply_id == g_ping_expect_id && reply_seq == g_ping_expect_seq) {
            uint32_t now_ms = Timer::GetTicks();
            g_ping_rtt_ms = now_ms - g_ping_sent_ms;
            g_ping_reply_ready = true;
            g_ping_waiting = false;
        }
    }
}

// bytes the receive side can still take, counted from tcp_ack
static uint32_t tcp_rx_space(const NetSocket* s) {
    const uint32_t size = s->rx_buf ? s->rx_size : TCP_BUF_MIN;
    return size > (uint32_t)s->rx_count ? size - (uint32_t)s->rx_count : 0;
}

// accept a received payload. in-order bytes become readable, together with whatever was waiting
// right behind them; bytes ahead of a gap are stored at their place in the ring and remembered.
// *ack_now is set when the peer must hear from us at once (a gap, a duplicate, two segments'
// worth); otherwise the ack goes with the next tick.
static void tcp_accept_rx_data(NetSocket* s, uint32_t seq, const uint8_t* payload, int len,
                               bool* ack_now) {
    if (len <= 0) return;
    s->last_rx_ms = g_busy_ms = Timer::GetTicks();
    int32_t off = (int32_t)(seq - s->tcp_ack);
    if (off < 0) {                       // starts before tcp_ack: may still carry new bytes
        *ack_now = true;
        if (-off >= len) return;
        payload -= off; len += off; off = 0; seq = s->tcp_ack;
    }
    if (!s->rx_buf && !tcp_rx_resize(s, TCP_BUF_MIN)) return;
    const uint32_t space = tcp_rx_space(s);
    if ((uint32_t)off >= space) { *ack_now = true; return; }
    if ((uint32_t)len > space - (uint32_t)off) { len = (int)(space - (uint32_t)off); *ack_now = true; }
    ring_write(s->rx_buf, s->rx_size,
               ((uint32_t)s->rx_head + (uint32_t)s->rx_count + (uint32_t)off) % s->rx_size,
               payload, (uint32_t)len);
    if (off > 0) {
        const int i = tcp_ranges_add(&s->ooo, seq, seq + (uint32_t)len);
        if (i >= 0) s->ooo_last = s->ooo.start[i];
        *ack_now = true;
        return;
    }
    uint32_t got = (uint32_t)len;
    if (s->ooo.n) {
        *ack_now = true;                 // a gap is filling: the peer wants to know
        tcp_ranges_trim(&s->ooo, seq + got);
        if (s->ooo.n && s->ooo.start[0] == seq + got) {
            got += s->ooo.end[0] - s->ooo.start[0];
            tcp_ranges_trim(&s->ooo, seq + got);
        }
    }
    s->tcp_ack = seq + got;
    __atomic_add_fetch(&s->rx_count, (int)got, __ATOMIC_RELEASE);
    s->ack_owed += got;
    if (s->ack_owed >= 2u * TCP_MSS) *ack_now = true;
}

// the options of a syn or syn-ack
static void tcp_syn_options(NetSocket* s, const uint8_t* hdr, int data_offset) {
    s->wscale_ok = false; s->sack_ok = false; s->snd_wscale = 0;
    uint16_t mss = 536;
    for (int i = (int)sizeof(TCPHeader); i < data_offset;) {
        const uint8_t kind = hdr[i];
        if (kind == TCP_OPT_END) break;
        if (kind == TCP_OPT_NOP) { i++; continue; }
        if (i + 1 >= data_offset) break;
        const uint8_t olen = hdr[i + 1];
        if (olen < 2 || i + olen > data_offset) break;
        if (kind == TCP_OPT_MSS && olen == 4) mss = (uint16_t)((hdr[i + 2] << 8) | hdr[i + 3]);
        if (kind == TCP_OPT_WSCALE && olen == 3 && tcp_wscale_on()) {
            s->wscale_ok = true;
            s->snd_wscale = hdr[i + 2] > TCP_WSCALE_MAX ? TCP_WSCALE_MAX : hdr[i + 2];
        }
        if (kind == TCP_OPT_SACKOK && olen == 2 && tcp_wscale_on()) s->sack_ok = true;
        i += olen;
    }
    const uint16_t ours = IPv6Core::IsHandleRange(s->remote_ip) ? 1220 : TCP_MSS;
    s->snd_mss = mss < 64 ? 64 : mss < ours ? mss : ours;
    if (!s->wscale_ok) s->rcv_wscale = 0;
    s->cwnd = 10u * s->snd_mss;          // rfc 6928
    s->ssthresh = 0x7FFFFFFFu;
}

// the selective ack blocks of a segment: what the peer holds beyond its ack
static bool tcp_read_sack(NetSocket* s, const uint8_t* o, int len, uint32_t una) {
    bool any = false;
    for (int i = 0; i < len;) {
        if (o[i] == TCP_OPT_END) break;
        if (o[i] == TCP_OPT_NOP) { i++; continue; }
        if (i + 1 >= len || o[i + 1] < 2 || i + o[i + 1] > len) break;
        if (o[i] == TCP_OPT_SACK) {
            for (int k = i + 2; k + 8 <= i + o[i + 1]; k += 8) {
                uint32_t a = ((uint32_t)o[k] << 24) | ((uint32_t)o[k + 1] << 16) | ((uint32_t)o[k + 2] << 8) | o[k + 3];
                uint32_t b = ((uint32_t)o[k + 4] << 24) | ((uint32_t)o[k + 5] << 16) | ((uint32_t)o[k + 6] << 8) | o[k + 7];
                // only blocks inside what is in flight
                if ((int32_t)(b - a) <= 0 || (int32_t)(a - una) <= 0 || (int32_t)(b - s->tcp_seq) > 0) continue;
                tcp_ranges_add(&s->sacked, a, b);
                any = true;
            }
        }
        i += o[i + 1];
    }
    return any;
}

static uint32_t tcp_icbrt(uint64_t v) {
    uint64_t lo = 0, hi = 2642245;
    while (lo < hi) {
        const uint64_t m = (lo + hi + 1) / 2;
        if (m * m * m <= v) lo = m; else hi = m - 1;
    }
    return (uint32_t)lo;
}

// a loss was noticed: remember where we were and come down to 0.7 of it
static void tcp_cc_loss(NetSocket* s) {
    const uint32_t flight = s->tcp_seq - s->tx_unacked;
    uint32_t w = s->cwnd < flight ? s->cwnd : flight;
    s->cub_wmax = w < s->cub_wmax ? (uint32_t)((uint64_t)w * 17 / 20) : w;
    s->ssthresh = (uint32_t)((uint64_t)w * 7 / 10);
    if (s->ssthresh < 2u * s->snd_mss) s->ssthresh = 2u * s->snd_mss;
    s->cub_epoch_ms = 0;
    s->recover = s->tcp_seq;
}

// acked bytes outside recovery, on a connection that was using its window
static void tcp_cc_ack(NetSocket* s, uint32_t acked, uint32_t now) {
    const uint32_t mss = s->snd_mss;
    if (s->cwnd < s->ssthresh) {
        s->cwnd += acked < 2u * mss ? acked : 2u * mss;
    } else {
        if (!s->cub_epoch_ms) {
            s->cub_epoch_ms = now | 1u;
            s->cub_origin = s->cwnd < s->cub_wmax ? s->cub_wmax : s->cwnd;
            // k = cbrt((wmax - cwnd) / 0.4) seconds, in ms
            s->cub_k_ms = tcp_icbrt((uint64_t)((s->cub_origin - s->cwnd) / mss) * 2500000000ull);
            s->cub_est = s->cwnd;
        }
        int64_t d = (int64_t)(now - s->cub_epoch_ms + s->srtt_ms) - (int64_t)s->cub_k_ms;
        if (d > 100000) d = 100000;
        if (d < -100000) d = -100000;
        int64_t target = (int64_t)s->cub_origin + d * d * d * 4 / 10000000000ll * (int64_t)mss;
        // never more than half a window per round trip
        if (target > (int64_t)s->cwnd + s->cwnd / 2) target = (int64_t)s->cwnd + s->cwnd / 2;
        if (target > (int64_t)s->cwnd)
            s->cwnd += (uint32_t)((uint64_t)(target - s->cwnd) * acked / s->cwnd);
        // and never slower than plain reno would be
        s->cub_est += (uint32_t)((uint64_t)mss * acked * 53 / 100 / (s->cub_est ? s->cub_est : mss));
        if (s->cub_est > s->cwnd) s->cwnd = s->cub_est;
    }
    if (s->cwnd > 2u * TCP_BUF_MAX) s->cwnd = 2u * TCP_BUF_MAX;
}

// one segment out of the send ring
bool TCPStack::SendSegment(NetSocket* s, uint32_t seq, int len) {
    uint8_t seg[TCP_MSS];
    const uint32_t off = seq - s->tx_unacked;
    ring_read(s->tx_buf_ring, s->tx_size, (s->tx_head + off) % s->tx_size, seg, (uint32_t)len);
    const bool fresh = !SeqBefore(seq, s->tcp_seq);
    const uint8_t flags = off + (uint32_t)len == s->tx_len_q ? TCP_FLAG_ACK | TCP_FLAG_PSH : TCP_FLAG_ACK;
    if (!fresh && s->rtt_pending && SeqBefore(seq, s->rtt_seq)) s->rtt_pending = false;   // karn
    if (!SendTCPPacket(s, flags, seg, len, seq, false, fresh)) return false;
    s->last_send_ms = g_busy_ms = Timer::GetTicks();
    s->last_activity_ms = s->keepalive_last_ms = s->last_send_ms;
    s->keepalive_probes = 0;
    return true;
}

// in recovery: send again the holes the peer's selective acks show, two per ack that arrives
//
void TCPStack::Retransmit(NetSocket* s) {
    if (!s->sacked.n) return;
    if (SeqBefore(s->rtx_ptr, s->tx_unacked)) s->rtx_ptr = s->tx_unacked;
    const uint32_t top = s->sacked.start[s->sacked.n - 1];
    for (int sent = 0; sent < 2 && SeqBefore(s->rtx_ptr, top); ) {
        uint32_t stop = top;
        bool inside = false;
        for (int i = 0; i < s->sacked.n; i++) {
            if (SeqBefore(s->rtx_ptr, s->sacked.start[i])) { stop = s->sacked.start[i]; break; }
            if (SeqBefore(s->rtx_ptr, s->sacked.end[i])) { s->rtx_ptr = s->sacked.end[i]; inside = true; break; }
        }
        if (inside) continue;
        uint32_t n = stop - s->rtx_ptr;
        if (n > s->snd_mss) n = s->snd_mss;
        if (s->rtx_ptr - s->tx_unacked + n > s->tx_len_q) return;
        if (!SendSegment(s, s->rtx_ptr, (int)n)) return;
        s->rtx_ptr += n;
        sent++;
    }
}

// send queued data as far as the peer's window and the congestion window reach, then the fin
//
void TCPStack::Output(NetSocket* s) {
    if (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT && s->tcp_state != TCP_FIN_WAIT_1 &&
        s->tcp_state != TCP_LAST_ACK && s->tcp_state != TCP_CLOSING) return;
    const uint32_t end = s->tx_unacked + s->tx_len_q;
    const uint32_t wnd = s->cwnd < s->snd_wnd ? s->cwnd : s->snd_wnd;
    // a burst is bounded so one call cannot sit in the card's ring for long
    for (int burst = 0; burst < 64 && SeqBefore(s->snd_ptr, end); burst++) {
        uint32_t left = end - s->snd_ptr;
        for (int i = 0; i < s->sacked.n; i++) {   // the peer already has it
            if (!SeqBefore(s->snd_ptr, s->sacked.start[i]) && SeqBefore(s->snd_ptr, s->sacked.end[i])) {
                s->snd_ptr = s->sacked.end[i];
                left = SeqBefore(s->snd_ptr, end) ? end - s->snd_ptr : 0;
            }
        }
        if (!left) break;
        const uint32_t flight = s->snd_ptr - s->tx_unacked;
        if (flight >= wnd) break;
        uint32_t n = left < s->snd_mss ? left : s->snd_mss;
        if (n > wnd - flight) {
            if (flight) break;           // no slivers while acks are due (silly window)
            n = wnd - flight;
        }
        if (!flight) s->rto_start_ms = Timer::GetTicks();
        if (!SendSegment(s, s->snd_ptr, (int)n)) break;
        s->snd_ptr += n;
        if (SeqAfter(s->snd_ptr, s->tcp_seq)) s->tcp_seq = s->snd_ptr;
    }
    if (s->fin_queued && !s->fin_sent && s->snd_ptr == end) {
        if (!SendTCPPacket(s, TCP_FLAG_FIN | TCP_FLAG_ACK, nullptr, 0, end, true)) return;
        s->fin_sent = true;
        s->snd_ptr = s->tcp_seq = end + 1u;
    }
}

// an ack from the peer: what it frees, what it says about the window and about loss
void TCPStack::TakeAck(NetSocket* s, uint32_t seg_seq, uint32_t ack, uint32_t wnd, int data_len,
                       uint8_t flags, const uint8_t* opts, int opt_len) {
    s->persist_unanswered = 0;
    if (SeqBefore(ack, s->tx_unacked) || SeqAfter(ack, s->tcp_seq)) return;
    const uint32_t now = Timer::GetTicks();
    if (!(flags & TCP_FLAG_SYN)) wnd <<= s->snd_wscale;
    const uint32_t old_wnd = s->snd_wnd;
    // an old segment arriving late must not take the window back
    if (SeqAfter(seg_seq, s->snd_wl1) || !s->snd_wl1 ||
        (seg_seq == s->snd_wl1 && !SeqBefore(ack, s->snd_wl2)) || SeqAfter(ack, s->tx_unacked)) {
        s->snd_wnd = wnd;
        s->snd_wl1 = seg_seq;
        s->snd_wl2 = ack;
    }
    if (s->snd_wnd) s->persist_ivl_ms = 0;
    const bool sack = s->sack_ok && opt_len > 0 && tcp_read_sack(s, opts, opt_len, ack);
    const uint32_t flight = s->tcp_seq - s->tx_unacked;

    if (ack != s->tx_unacked) {
        const uint32_t acked = ack - s->tx_unacked;
        const uint32_t data = acked < s->tx_len_q ? acked : s->tx_len_q;
        const bool used_window = flight + 2u * s->snd_mss >= s->cwnd;
        const bool was_full = s->tx_size && s->tx_len_q >= s->tx_size - s->tx_size / 4;
        if (s->rtt_pending && !SeqBefore(ack, s->rtt_seq)) TcpRttSample(s, now);
        if (data) {
            s->tx_head = (s->tx_head + data) % s->tx_size;
            s->tx_len_q -= data;
        }
        s->tx_unacked = ack;
        if (SeqBefore(s->snd_ptr, ack)) s->snd_ptr = ack;
        tcp_ranges_trim(&s->sacked, ack);
        if (s->tx_pending && !SeqBefore(ack, s->tx_seq_end)) s->tx_pending = false;
        s->tx_retries = 0;
        s->rto_count = 0;
        s->rto_start_ms = now;
        if (s->in_recovery) {
            if (!SeqBefore(ack, s->recover)) {
                s->in_recovery = false;
                s->dup_ack_cnt = 0;
                s->cwnd = s->ssthresh;
            } else {                     // partial ack: the next hole (rfc 6582)
                s->cwnd = s->cwnd > acked ? s->cwnd - acked : 0;
                s->cwnd += s->snd_mss;
                if (!s->sacked.n) {
                    const uint32_t n = s->tx_len_q < s->snd_mss ? s->tx_len_q : s->snd_mss;
                    if (n) SendSegment(s, ack, (int)n);
                } else {
                    Retransmit(s);
                }
            }
        } else {
            s->dup_ack_cnt = 0;
            if (used_window) tcp_cc_ack(s, acked, now);
        }
        // the buffer is the limit, not the network: double it
        if (was_full && s->cwnd > s->tx_size / 2 && s->tx_size < tcp_buf_cap() && s->snd_wnd > s->tx_size / 2)
            tcp_tx_resize(s, s->tx_size * 2);
    } else if (flight && !data_len && !(flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) && s->tx_len_q &&
               (sack || s->snd_wnd == old_wnd) && s->snd_wnd) {
        if (s->dup_ack_cnt < 255) s->dup_ack_cnt++;
        if (s->in_recovery) {
            s->cwnd += s->snd_mss;
            Retransmit(s);
        } else if (s->dup_ack_cnt == 3 && !SeqBefore(ack, s->recover)) {
            tcp_cc_loss(s);
            s->in_recovery = true;
            s->cwnd = s->ssthresh + 3u * s->snd_mss;
            uint32_t n = s->tx_len_q < s->snd_mss ? s->tx_len_q : s->snd_mss;
            if (s->sacked.n && n > s->sacked.start[0] - ack) n = s->sacked.start[0] - ack;
            SendSegment(s, ack, (int)n);
            s->rtx_ptr = ack + n;
        }
    }
    // a window that was shut threw away what we had sent into it: send that again now
    if (!old_wnd && s->snd_wnd) {
        s->snd_ptr = s->tx_unacked;
        s->rto_start_ms = now;
    }
    Output(s);
}

void TCPStack::ProcessTCP(const IPv4Header* ip_hdr, const void* data, int len) {
    if (len < (int)sizeof(TCPHeader)) return;
    stats.tcp_rx++;

    const TCPHeader* tcp = (const TCPHeader*)data;
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint16_t src_port = ntohs(tcp->src_port);
    uint32_t src_ip = ntohl(ip_hdr->src_ip);

    int data_offset = ((tcp->data_offset >> 4) & 0xF) * 4;
    if (data_offset < (int)sizeof(TCPHeader) || data_offset > len) {
        slog("[TCP] bad header length, dropping\r\n");
        stats.errors_rx++;
        return;
    }
    const uint8_t* tcp_data = (const uint8_t*)data + data_offset;
    int tcp_data_len = len - data_offset;
    if (tcp_data_len < 0) tcp_data_len = 0;

    if (TCPChecksum(ip_hdr, tcp, tcp_data, tcp_data_len) != 0) {
        slog("[TCP] bad checksum, dropping\r\n");
        stats.errors_rx++;
        return;
    }

    // Prefer an exact 4-tuple match. Only fall back to a listening socket
    // for a new SYN; otherwise an accepted connection can get misrouted back
    // into the listener that shares the same local port.
    NetSocket* sock = nullptr;
    int listener = -1;
    for (int i = 0; i < sockets.Count(); i++) {
        if (!sockets[i].active || sockets[i].type != SOCK_STREAM) continue;
        if (sockets[i].local_port != dst_port) continue;

        if (sockets[i].tcp_state == TCP_LISTEN) {
            bool six = IPv6Core::IsHandleRange(src_ip);
            if (six ? !sockets[i].v6_ok : sockets[i].no_v4) continue;
            if (listener < 0) listener = i;
            continue;
        }
        // a dead accepted socket must not swallow a new syn on the same tuple
        if (sockets[i].inbound && sockets[i].tcp_state == TCP_CLOSED) continue;

        if (sockets[i].remote_ip == src_ip && sockets[i].remote_port == src_port) {
            sock = &sockets[i];
            break;
        }
    }

    // every syn gets its own socket, the listener stays a listener
    if (!sock && listener >= 0 &&
        (tcp->flags & (TCP_FLAG_SYN | TCP_FLAG_ACK | TCP_FLAG_RST)) == TCP_FLAG_SYN) {
        sock = SpawnChild(listener, dst_port);
    }

    if (!sock) {
        slog("[TCP] RX no matching socket: src=");
        sloghex(src_ip);
        slog("[TCP]   sport=");
        slognum((int)src_port);
        slog("[TCP]   dport=");
        slognum((int)dst_port);
        slog("[TCP]   flags=");
        sloghex((uint32_t)tcp->flags);
        // nothing owns this segment: answer with a reset, as for a closed port.
        // a syn a full listener cannot take is dropped so the peer retries
        if (listener < 0 && !(tcp->flags & TCP_FLAG_RST) && ntohl(ip_hdr->dst_ip) == local_ip) {
            TCPHeader r;
            memset(&r, 0, sizeof(r));
            r.src_port = tcp->dst_port;
            r.dst_port = tcp->src_port;
            if (tcp->flags & TCP_FLAG_ACK) {
                r.seq_num = tcp->ack_num;
                r.flags = TCP_FLAG_RST;
            } else {
                r.ack_num = htonl(ntohl(tcp->seq_num) + TCPSeqAdvance(tcp->flags, tcp_data_len));
                r.flags = TCP_FLAG_RST | TCP_FLAG_ACK;
            }
            r.data_offset = (uint8_t)((sizeof(TCPHeader) / 4) << 4);
            IPv4Header pip;
            pip.src_ip = ip_hdr->dst_ip;
            pip.dst_ip = ip_hdr->src_ip;
            uint8_t none = 0;
            r.checksum = htons(TCPChecksum(&pip, &r, &none, 0));
            stats.tcp_tx++;
            SendIPv4(src_ip, IP_PROTO_TCP, &r, sizeof(r));
        }
        return;
    }

    uint32_t their_seq = ntohl(tcp->seq_num);
    uint32_t their_ack = ntohl(tcp->ack_num);
    const uint8_t* opts = (const uint8_t*)data + sizeof(TCPHeader);
    const int opt_len = data_offset - (int)sizeof(TCPHeader);

    // a reset counts only at the next expected byte. one that is merely inside the
    // window gets an ack back, so a real peer answers with an exact one (rfc 5961)
    if ((tcp->flags & TCP_FLAG_RST) && sock->tcp_state >= TCP_ESTABLISHED && their_seq != sock->tcp_ack) {
        const uint32_t ahead = their_seq - sock->tcp_ack;
        if (ahead < tcp_rx_space(sock))
            SendTCPPacket(sock, TCP_FLAG_ACK, nullptr, 0, sock->tcp_seq, false);
        return;
    }

    // a handshake segment that acks something we never sent: answer with a reset
    const bool handshake = sock->tcp_state == TCP_SYN_SENT || sock->tcp_state == TCP_SYN_RECEIVED;
    if (handshake && (tcp->flags & TCP_FLAG_ACK) && their_ack != sock->tcp_seq) {
        if (!(tcp->flags & TCP_FLAG_RST))
            SendTCPPacket(sock, TCP_FLAG_RST, nullptr, 0, their_ack, false);
        return;
    }
    if (sock->tcp_state == TCP_SYN_SENT && (tcp->flags & TCP_FLAG_RST) && !(tcp->flags & TCP_FLAG_ACK))
        return;
    if (sock->tcp_state == TCP_SYN_RECEIVED && (tcp->flags & TCP_FLAG_RST) && their_seq != sock->tcp_ack)
        return;

    switch (sock->tcp_state) {
        case TCP_LISTEN:
            if (tcp->flags & TCP_FLAG_SYN) {
                sock->remote_ip = src_ip;
                sock->remote_port = src_port;
                sock->tcp_ack = their_seq + 1;
                sock->snd_wnd = ntohs(tcp->window);   // a syn's window is never scaled
                sock->tcp_state = TCP_SYN_RECEIVED;
                sock->last_activity_ms = Timer::GetTicks();
                sock->keepalive_last_ms = sock->last_activity_ms;
                sock->keepalive_probes = 0;
                tcp_syn_options(sock, (const uint8_t*)tcp, data_offset);
                sock->rcv_adv = sock->tcp_ack;
                SendTCP(sock, TCP_FLAG_SYN | TCP_FLAG_ACK, nullptr, 0);
                sock->tcp_seq++;
                sock->snd_ptr = sock->tcp_seq;
            }
            break;

        case TCP_SYN_SENT:
            slog("[TCP] RX in SYN_SENT flags=");
            sloghex((uint32_t)tcp->flags);
            if ((tcp->flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == (TCP_FLAG_SYN | TCP_FLAG_ACK)) {
                if (sock->tx_pending) sock->tx_pending = false;   // the syn is answered
                if (sock->rtt_pending) TcpRttSample(sock, Timer::GetTicks());
                sock->tcp_ack = their_seq + 1;
                sock->tcp_seq = their_ack;
                sock->snd_wnd = ntohs(tcp->window);   // a syn's window is never scaled
                sock->tcp_state = TCP_ESTABLISHED;
                tcp_syn_options(sock, (const uint8_t*)tcp, data_offset);
                sock->rcv_adv = sock->tcp_ack;
                sock->tx_unacked = sock->tcp_seq;
                sock->snd_ptr = sock->tcp_seq;
                // background handshake finished: clear EINPROGRESS and arm
                // the keepalive/activity clocks fresh
                sock->sock_errno = 0;
                sock->last_activity_ms = Timer::GetTicks();
                sock->keepalive_last_ms = sock->last_activity_ms;
                sock->keepalive_probes = 0;
                SendTCP(sock, TCP_FLAG_ACK, nullptr, 0);
                slog("[TCP] -> ESTABLISHED\r\n");
                // report the negotiated rfc 1323 window scaling so a headless
                // run can confirm the option round-tripped: wscale_ok=1 means
                // the peer echoed it; rcv/snd shifts are the agreed exponents.
                //
                slog(sock->wscale_ok ? "[TCP] wscale negotiated ok rcv_shift="
                                     : "[TCP] wscale NOT negotiated rcv_shift=");
                slognum((int)sock->rcv_wscale);
                slog("[TCP]   snd_shift=");
                slognum((int)sock->snd_wscale);
                RuntimeLog::LogNetwork("tcp connection established", nullptr);
            } else if (tcp->flags & TCP_FLAG_RST) {
                sock->tcp_state = TCP_CLOSED;
                // an rst during the handshake is connection-refused, not a timeout, which makes a
                // closed port read as a dead host in getsockopt(SO_ERROR).
                sock->sock_errno = TCP_ECONNREFUSED;
                slog("[TCP] got RST -> CLOSED\r\n");
                RuntimeLog::LogNetwork("tcp connection reset by peer", nullptr);
            }
            break;

        case TCP_SYN_RECEIVED:
            if (tcp->flags & TCP_FLAG_RST) {
                sock->tx_pending = false;
                sock->tcp_state = TCP_CLOSED;
                sock->active = false;
                break;
            }
            if (tcp->flags & TCP_FLAG_ACK) {
                TakeAck(sock, their_seq, their_ack, (uint32_t)ntohs(tcp->window), tcp_data_len, tcp->flags, opts, opt_len);
                sock->tcp_state = TCP_ESTABLISHED;
                // server-side handshake complete: arm keepalive clocks
                sock->last_activity_ms = Timer::GetTicks();
                sock->keepalive_last_ms = sock->last_activity_ms;
                sock->keepalive_probes = 0;
                static uint32_t s_acc = 0;
                sock->acc_seq = ++s_acc;
                // data or a fin riding on the final ack must not wait for a retransmit
                if (tcp_data_len > 0 || (tcp->flags & TCP_FLAG_FIN)) ProcessTCP(ip_hdr, data, len);
            }
            break;

        case TCP_ESTABLISHED:
            if (tcp->flags & TCP_FLAG_RST) {
                if (sock->held) sock->sock_errno = TCP_ECONNRESET;
                Release(sock);
                slog("[TCP] got RST in ESTABLISHED -> CLOSED\r\n");
                RuntimeLog::LogNetwork("tcp connection reset", "peer RST in established");
            } else {
                // any segment from the peer is proof the link is alive: reset
                // the keepalive idle timer and clear pending probes
                sock->last_activity_ms = Timer::GetTicks();
                sock->keepalive_probes = 0;
                sock->keepalive_last_ms = sock->last_activity_ms;
                bool ack_needed = false;
                if (tcp_data_len > 0)
                    tcp_accept_rx_data(sock, their_seq, tcp_data, tcp_data_len, &ack_needed);
                // a zero-window or keepalive probe wants our ack back
                if (tcp_data_len == 0 && !(tcp->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) &&
                    their_seq == sock->tcp_ack - 1u)
                    ack_needed = true;
                if (tcp->flags & TCP_FLAG_ACK) {
                    TakeAck(sock, their_seq, their_ack, (uint32_t)ntohs(tcp->window), tcp_data_len, tcp->flags, opts, opt_len);
                }
                if (tcp->flags & TCP_FLAG_FIN) {
                    // FIN consumes one sequence number after the data.
                    uint32_t fin_seq = their_seq + (uint32_t)tcp_data_len;
                    // only a FIN right at rcv.nxt closes: a bare FIN past a
                    // hole would ack the missing bytes away.
                    if (fin_seq == sock->tcp_ack) {
                        // Use seq arithmetic so wraparound is safe.
                        if (!SeqBefore(fin_seq + 1u, sock->tcp_ack))
                            sock->tcp_ack = fin_seq + 1u;
                        sock->tcp_state = TCP_CLOSE_WAIT;
                        ack_needed = true;
                        RuntimeLog::LogNetwork("tcp connection closed", "peer FIN (graceful)");
                    }
                }
                if (ack_needed) {
                    SendTCPPacket(sock, TCP_FLAG_ACK, nullptr, 0, sock->tcp_seq, false);
                }
            }
            break;

        case TCP_FIN_WAIT_1: {
            if (tcp->flags & TCP_FLAG_RST) {
                Release(sock);
                break;
            }
            // a half-close still receives the peer's response: buffer+ack any
            // in-order data before acting on the ack/fin flags.
            bool ack_needed = false;
            tcp_accept_rx_data(sock, their_seq, tcp_data, tcp_data_len, &ack_needed);
            if (tcp_data_len == 0 && !(tcp->flags & TCP_FLAG_FIN) && their_seq == sock->tcp_ack - 1u) ack_needed = true;
            if (tcp->flags & TCP_FLAG_ACK) TakeAck(sock, their_seq, their_ack, (uint32_t)ntohs(tcp->window), tcp_data_len, tcp->flags, opts, opt_len);
            // our fin is acked once the peer's ack reaches snd.nxt (tcp_seq was
            // bumped past the fin in Close).
            bool our_fin_acked = (tcp->flags & TCP_FLAG_ACK) && sock->fin_sent && !SeqBefore(their_ack, sock->tcp_seq);
            bool their_fin = false;
            if (tcp->flags & TCP_FLAG_FIN) {
                uint32_t fin_seq = their_seq + (uint32_t)tcp_data_len;
                if (fin_seq == sock->tcp_ack) {   // in sequence only
                    if (!SeqBefore(fin_seq + 1u, sock->tcp_ack))
                        sock->tcp_ack = fin_seq + 1u;
                    their_fin = true;
                    ack_needed = true;
                }
            }
            if (our_fin_acked && their_fin)      sock->tcp_state = TCP_TIME_WAIT;
            else if (their_fin)                  sock->tcp_state = TCP_CLOSING;
            else if (our_fin_acked)              sock->tcp_state = TCP_FIN_WAIT_2;
            if (ack_needed)
                SendTCPPacket(sock, TCP_FLAG_ACK, nullptr, 0, sock->tcp_seq, false);
            break;
        }

        case TCP_FIN_WAIT_2: {
            if (tcp->flags & TCP_FLAG_RST) {
                Release(sock);
                break;
            }
            // our fin is already acked here; keep receiving the peer's data
            // until it sends its own fin.
            bool ack_needed = false;
            tcp_accept_rx_data(sock, their_seq, tcp_data, tcp_data_len, &ack_needed);
            if (tcp_data_len == 0 && !(tcp->flags & TCP_FLAG_FIN) && their_seq == sock->tcp_ack - 1u) ack_needed = true;
            if (tcp->flags & TCP_FLAG_ACK) TakeAck(sock, their_seq, their_ack, (uint32_t)ntohs(tcp->window), tcp_data_len, tcp->flags, opts, opt_len);
            if (tcp->flags & TCP_FLAG_FIN) {
                uint32_t fin_seq = their_seq + (uint32_t)tcp_data_len;
                if (fin_seq == sock->tcp_ack) {   // in sequence only
                    if (!SeqBefore(fin_seq + 1u, sock->tcp_ack))
                        sock->tcp_ack = fin_seq + 1u;
                    sock->tcp_state = TCP_TIME_WAIT;
                    ack_needed = true;
                }
            }
            if (ack_needed)
                SendTCPPacket(sock, TCP_FLAG_ACK, nullptr, 0, sock->tcp_seq, false);
            break;
        }

        case TCP_CLOSE_WAIT:
            if (tcp->flags & TCP_FLAG_RST) {
                if (sock->held) sock->sock_errno = TCP_ECONNRESET;
                Release(sock);
            } else if (tcp->flags & TCP_FLAG_ACK) {
                // data queued before (or after) the peer's fin is still in flight
                TakeAck(sock, their_seq, their_ack, (uint32_t)ntohs(tcp->window), tcp_data_len, tcp->flags, opts, opt_len);
            }
            break;

        case TCP_CLOSING:
            if (tcp->flags & TCP_FLAG_RST) {
                Release(sock);
                break;
            }
            if (tcp->flags & TCP_FLAG_ACK) {
                TakeAck(sock, their_seq, their_ack, (uint32_t)ntohs(tcp->window), tcp_data_len, tcp->flags, opts, opt_len);
                if (sock->fin_sent && !SeqBefore(their_ack, sock->tcp_seq)) sock->tcp_state = TCP_TIME_WAIT;
            }
            break;

        case TCP_LAST_ACK:
            if (tcp->flags & TCP_FLAG_RST) {
                Release(sock);
                break;
            }
            if (tcp->flags & TCP_FLAG_ACK) {
                TakeAck(sock, their_seq, their_ack, (uint32_t)ntohs(tcp->window), tcp_data_len, tcp->flags, opts, opt_len);
                // an ack for older data must not end it before our fin is acked
                if (!sock->fin_sent || SeqBefore(their_ack, sock->tcp_seq)) break;
                Release(sock);
            }
            break;

        default:
            break;
    }
}

bool TCPStack::SendTCP(NetSocket* sock, uint8_t flags, const void* data, int len) {
    if (!sock) return false;
    return SendTCPPacket(sock, flags, data, len, sock->tcp_seq, true);
}

uint32_t TCPStack::TCPSeqAdvance(uint8_t flags, int len) {
    uint32_t advance = (len > 0) ? (uint32_t)len : 0u;
    if (flags & TCP_FLAG_SYN) advance++;
    if (flags & TCP_FLAG_FIN) advance++;
    return advance;
}

bool TCPStack::SendTCPPacket(NetSocket* sock, uint8_t flags, const void* data, int len,
                             uint32_t seq, bool track_pending, bool allow_rtt_sample) {
    if (!sock) return false;
    // room for the fixed header + a 4-byte window-scale option (only on syn) +
    // a full mss of payload.
    uint8_t buf[sizeof(TCPHeader) + 40 + TCP_MSS];
    TCPHeader* tcp = (TCPHeader*)buf;

    tcp->src_port = htons(sock->local_port);
    tcp->dst_port = htons(sock->remote_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(sock->tcp_ack);

    // options. a syn carries the largest segment we take, and offers window scaling and
    // selective acks (a syn-ack only what the peer offered). a bare ack reports the data held
    // beyond a gap.
    int opt_len = 0;
    uint8_t* opt = buf + sizeof(TCPHeader);
    if (flags & TCP_FLAG_SYN) {
        const bool active = sock->tcp_state == TCP_SYN_SENT;
        int adv_mss = IPv6Core::IsHandleRange(sock->remote_ip) ? IPv6::LinkMTU() - 60 : TCP_MSS;
        opt[opt_len++] = TCP_OPT_MSS;
        opt[opt_len++] = 4;
        opt[opt_len++] = (uint8_t)(adv_mss >> 8);
        opt[opt_len++] = (uint8_t)(adv_mss & 0xFF);
        if (active ? tcp_wscale_on() : sock->sack_ok) {
            opt[opt_len++] = TCP_OPT_NOP; opt[opt_len++] = TCP_OPT_NOP;
            opt[opt_len++] = TCP_OPT_SACKOK; opt[opt_len++] = 2;
        }
        if (active ? tcp_wscale_on() : sock->wscale_ok) {
            opt[opt_len++] = TCP_OPT_NOP;
            opt[opt_len++] = TCP_OPT_WSCALE;
            opt[opt_len++] = 3;
            opt[opt_len++] = TCP_RCV_WSCALE;
            sock->rcv_wscale = TCP_RCV_WSCALE;
        }
    } else if (len <= 0 && sock->sack_ok && sock->ooo.n && !(flags & TCP_FLAG_RST)) {
        const int blocks = sock->ooo.n < 3 ? sock->ooo.n : 3;
        opt[0] = TCP_OPT_NOP; opt[1] = TCP_OPT_NOP; opt[2] = TCP_OPT_SACK; opt[3] = (uint8_t)(2 + 8 * blocks);
        opt_len = 4;
        int first = 0;
        for (int i = 0; i < sock->ooo.n; i++) if (sock->ooo.start[i] == sock->ooo_last) first = i;
        for (int b = 0; b < blocks; b++) {
            const int i = (first + b) % sock->ooo.n;
            const uint32_t v[2] = { sock->ooo.start[i], sock->ooo.end[i] };
            for (int k = 0; k < 2; k++)
                for (int sh = 24; sh >= 0; sh -= 8) opt[opt_len++] = (uint8_t)(v[k] >> sh);
        }
    }
    int hdr_words = (int)(sizeof(TCPHeader) + opt_len) / 4;
    tcp->data_offset = (uint8_t)(hdr_words << 4);
    tcp->flags = flags;
    // the window: what the ring can take. the right edge is read position plus ring size, so it
    // never moves back by more than scaling rounds off. a shut window does not open for less
    // than a segment (silly window avoidance, rfc 1122). the syn's window is never scaled.
    uint32_t adv = tcp_rx_space(sock);
    if (!(flags & TCP_FLAG_SYN)) {
        if (adv < TCP_MSS && (int32_t)(sock->rcv_adv - sock->tcp_ack) < (int32_t)adv) adv = 0;
        if (sock->rcv_wscale) adv >>= sock->rcv_wscale;
    }
    if (adv > 0xFFFFu) adv = 0xFFFFu;
    if (!(flags & TCP_FLAG_SYN)) sock->rcv_adv = sock->tcp_ack + (adv << sock->rcv_wscale);
    sock->tcp_window = (uint16_t)adv;
    tcp->window = htons((uint16_t)adv);
    tcp->checksum = 0;
    tcp->urgent = 0;
    if (flags & TCP_FLAG_ACK) sock->ack_owed = 0;

    if (data && len > 0) {
        if (len > TCP_MSS) len = TCP_MSS;
        const uint8_t* src = (const uint8_t*)data;
        for (int i = 0; i < len; i++) buf[sizeof(TCPHeader) + opt_len + i] = src[i];
    }

    // compute tcp checksum (need pseudo-header with ip info). TCPChecksum reads
    // the data-offset field to learn the header length, so the option bytes
    // (contiguous after the fixed header in buf) are covered automatically;
    // `data`/`len` is just the application payload.
    IPv4Header pseudo_ip;
    pseudo_ip.src_ip = htonl(local_ip);
    pseudo_ip.dst_ip = htonl(sock->remote_ip);
    // Guard against null data pointer - only pass valid payload to checksum
    uint8_t null_buf[1] = {0};
    if (!data) { data = null_buf; len = 0; }
    tcp->checksum = htons(TCPChecksum(&pseudo_ip, tcp, data, len));

    stats.tcp_tx++;
    // no address right now (the uplink just changed and dhcp is asking): a segment sent
    // from 0.0.0.0 gets an answer and then a reset once the real address is there. hold
    // it: the retransmit slot carries it, and SetIP() makes that slot due.
    bool hold = local_ip == 0 && E1000::IsLinkUp() && !IPv6Core::IsHandleRange(sock->remote_ip);
    bool ok = hold || SendIPv4(sock->remote_ip, IP_PROTO_TCP, buf, sizeof(TCPHeader) + opt_len + len);
    if (!ok) return false;

    if (track_pending) {
        uint32_t seq_advance = TCPSeqAdvance(flags, len);
        if (seq_advance > 0) {
            sock->tx_pending = true;
            sock->tx_flags = flags;
            sock->tx_retries = 0;
            sock->tx_len = len;
            sock->tx_seq_base = seq;
            sock->tx_seq_end = seq + seq_advance;
            sock->tx_last_tx_ms = Timer::GetTicks();
            if (len > 0) {
                const uint8_t* src = (const uint8_t*)data;
                for (int i = 0; i < len; i++) sock->tx_buf[i] = src[i];
            }
        }
    }

    // arm one rtt measurement for data / syn when none is in flight. the seq
    // recorded is the one whose cumulative ack completes the sample. retransmits
    // pass allow_rtt_sample=false (karn).
    if (allow_rtt_sample && !sock->rtt_pending &&
        (len > 0 || (flags & TCP_FLAG_SYN))) {
        sock->rtt_seq = seq + TCPSeqAdvance(flags, len);
        sock->rtt_sent_ms = Timer::GetTicks();
        sock->rtt_pending = true;
    }
    return true;
}

void TCPStack::ProcessUDP(const IPv4Header* ip_hdr, const void* data, int len) {
    if (len < (int)sizeof(UDPHeader)) return;
    stats.udp_rx++;

    const UDPHeader* udp = (const UDPHeader*)data;
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t src_port = ntohs(udp->src_port);
    uint32_t src_ip = ntohl(ip_hdr->src_ip);
    uint16_t udp_len_field = ntohs(udp->length);
    if (udp_len_field < sizeof(UDPHeader) || (int)udp_len_field > len) {
        stats.errors_rx++;
        return;
    }

    // Optional UDP-over-IPv4 checksum: 0 means "not computed", anything
    // else must verify or we drop. We reuse TCPChecksum which builds the
    // same pseudo-header layout - but the protocol byte differs, so
    // compute manually here.
    if (udp->checksum != 0) {
        struct {
            uint32_t src_ip;
            uint32_t dst_ip;
            uint8_t  zero;
            uint8_t  protocol;
            uint16_t udp_length;
        } __attribute__((packed)) pseudo;
        pseudo.src_ip = ip_hdr->src_ip;
        pseudo.dst_ip = ip_hdr->dst_ip;
        pseudo.zero = 0;
        pseudo.protocol = IP_PROTO_UDP;
        pseudo.udp_length = udp->length;
        uint32_t sum = 0;
        sum = ChecksumAccumulate(&pseudo, sizeof(pseudo), sum);
        sum = ChecksumAccumulate(udp, udp_len_field, sum);
        if (ChecksumFinish(sum) != 0) {
            stats.errors_rx++;
            return;
        }
    }

    const uint8_t* payload = (const uint8_t*)data + sizeof(UDPHeader);
    int payload_len = (int)udp_len_field - (int)sizeof(UDPHeader);

    // find matching socket
    for (int i = 0; i < sockets.Count(); i++) {
        if (!sockets[i].active || sockets[i].type != SOCK_DGRAM) continue;
        if (sockets[i].local_port != dst_port) continue;
        if (IPv6Core::IsHandleRange(src_ip) ? !sockets[i].v6_ok && sockets[i].remote_ip != src_ip
                                            : sockets[i].no_v4) continue;

        NetSocket* sock = &sockets[i];
        sock->remote_ip = src_ip;
        sock->remote_port = src_port;

        // framed push: an 8-byte record header + the payload, dropped WHOLE if
        // the ring can't hold both - a truncated datagram record would desync
        // every later pop. RecvFrom pops one record per call so datagram
        // boundaries + true source survive (musl's dns resolver needs both).
        //
        const uint32_t need = (uint32_t)sock->rx_count + (uint32_t)payload_len + (uint32_t)sizeof(UdpRecHdr);
        if (!sock->rx_buf && !tcp_rx_resize(sock, TCP_BUF_MIN)) { stats.dropped++; return; }
        if (need > sock->rx_size && (need > TCP_UDP_MAX || !tcp_rx_resize(sock, TCP_UDP_MAX))) { stats.dropped++; return; }
        UdpRecHdr rh;
        rh.len      = (uint16_t)payload_len;
        rh.src_port = src_port;
        rh.src_ip   = src_ip;
        tcp_ring_push(sock, (const uint8_t*)&rh, (int)sizeof(rh));
        tcp_ring_push(sock, payload, payload_len);
        if (false && src_port == 53) {   // [dns] delivery trace, flip to watch
            slog("[dns] reply -> port "); SerialLogger::LogDec(dst_port);
            SerialLogger::Log(" sock "); SerialLogger::LogDec(i);
            SerialLogger::Log("\r\n");
        }
        return;
    }

    if (src_port == 53) {
        slog("[dns] reply DROPPED, no socket on port "); SerialLogger::LogDec(dst_port);
        SerialLogger::Log("\r\n");
    }
    stats.dropped++;
}

int TCPStack::Socket(int type) {
    TcpLock tcp_lock;
    for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < sockets.Count(); i++) {
        if (!sockets[i].active) {
            tcp_free_lazy_bufs(&sockets[i]);
            sockets[i] = {};
            sockets[i].active = true;
            sockets[i].type = type;
            sockets[i].local_ip = local_ip;
            sockets[i].tcp_state = TCP_CLOSED;
            sockets[i].snd_mss = 536;
            return i;
        }
    }
    if (pass == 0 && !sockets.Grow()) return -1;   // cap reached or out of memory
    }
    return -1;
}

bool TCPStack::Bind(int sock, uint16_t port) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return false;
    sockets[sock].local_port = port;
    return true;
}

bool TCPStack::Connect(int sock, uint32_t ip, uint16_t port) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return false;

    NetSocket* s = &sockets[sock];
    s->remote_ip = ip;
    s->remote_port = port;
    s->sock_errno = 0;
    if (s->local_port == 0) s->local_port = AllocatePort();

    // no address yet (no link, or dhcp has not answered): say so now instead of 10 s of syn retries
    if (!local_ip && !g_had_ip && (ip >> 24) != 127 && !net_fake_defaults()) {
        s->sock_errno = TCP_ENETUNREACH;
        return false;
    }

    if (s->type == SOCK_STREAM) {
        slog("[TCP] Connect dst=");
        sloghex(ip);
        slog("[TCP] Connect dport=");
        slognum(port);
        // tcp: send syn (ISN derived from RDTSC for entropy)
        uint32_t lo, hi;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        s->tcp_seq = (lo ^ (hi << 1)) | 1u;
        uint32_t isn = s->tcp_seq;
        s->tcp_ack = 0;
        s->tx_unacked = isn;
        s->snd_ptr = isn + 1u;
        // snd.nxt is ISN+1 the moment the SYN goes out, so advance it before the send. The SYN-ACK can
        // be handled while SendIPv4 is still returning. A tcp_seq++ after the send would then push
        // snd.nxt one past what the peer acked, and every data segment would carry a one byte hole
        // that the peer drops. The SYN itself still carries the ISN, passed explicitly below.
        s->tcp_seq = isn + 1u;
        s->tcp_state = TCP_SYN_SENT;
        // fresh rtt estimator for this connection.
        s->srtt_ms = 0; s->rttvar_ms = 0; s->rto_ms = 1000;
        s->rtt_valid = false; s->rtt_pending = false; s->rtt_logs = 0;
        // seed keepalive/activity clocks so an idle ESTABLISHED socket has a
        // sane baseline the moment the handshake finishes
        s->last_activity_ms = Timer::GetTicks();
        s->keepalive_last_ms = s->last_activity_ms;
        s->keepalive_probes = 0;
        if (!SendTCPPacket(s, TCP_FLAG_SYN, nullptr, 0, isn, true)) {
            slog("[TCP] SendTCP(SYN) returned FALSE (route/ARP)\r\n");
            s->tcp_state = TCP_CLOSED;
            return false;
        }
        slog("[TCP] SYN sent, waiting for SYN-ACK\r\n");

        // Non-blocking connect: return immediately with EINPROGRESS. The
        // handshake finishes in the background (incoming SYN-ACK in
        // ProcessTCP, retransmits in TCPTick); callers poll IsWritable to
        // see the socket become ESTABLISHED.
        if (s->nonblocking) {
            s->sock_errno = TCP_EINPROGRESS;
            slog("[TCP] non-blocking connect -> EINPROGRESS\r\n");
            return false;
        }

        // measure the wait in real elapsed time. A spin count can run out before the SYN-ACK
        // arrives from QEMU or SLIRP, and the reply then lands on a closed socket.
        uint32_t connect_start_ms = Timer::GetTicks();
        while ((uint32_t)(Timer::GetTicks() - connect_start_ms) < 10000u) {
            if (KuronoShell::IsCommandCancelRequested()) {
                s->tcp_state = TCP_CLOSED;
                return false;
            }
            Tick();
            if (s->tcp_state == TCP_ESTABLISHED) return true;
            if (s->tcp_state == TCP_CLOSED) return false;
            TcpUnlocked wait;
            KuronoShell::PumpUI();
            net_wait_one_ms();
        }
        s->tcp_state = TCP_CLOSED;
        slog("[TCP] Connect TIMEOUT (no SYN-ACK in 10s) tcp_rx=");
        slognum((int)stats.tcp_rx);
        slog("[TCP]   total packets_rx=");
        slognum((int)stats.packets_rx);
        slog("[TCP]   nic tx_pkts=");
        slognum((int)E1000::GetTxCount());
        slog("[TCP]   nic rx_pkts=");
        slognum((int)E1000::GetRxCount());
        return false;
    }

    return true; // udp is connectionless
}

bool TCPStack::Listen(int sock, int backlog) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return false;
    sockets[sock].backlog = backlog;
    sockets[sock].tcp_state = TCP_LISTEN;
    return true;
}

// g_net_lock held, like the rest of the rx path
NetSocket* TCPStack::SpawnChild(int listener, uint16_t port) {
    int waiting = 0;
    for (int i = 0; i < sockets.Count(); i++)
        if (sockets[i].active && sockets[i].parent == listener + 1) waiting++;
    if (waiting > sockets[listener].backlog) return nullptr;   // drop the syn, the peer retries
    int c = Socket(SOCK_STREAM);
    if (c < 0) return nullptr;
    NetSocket* s = &sockets[c];
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    s->local_port = port;
    s->parent = listener + 1;
    s->inbound = true;
    s->nonblocking = true;
    s->tcp_seq = (lo ^ (hi << 1)) | 1u;
    s->tx_unacked = s->tcp_seq;
    s->rto_ms = 1000;
    s->tcp_state = TCP_LISTEN;   // the syn is handled by the listen case
    return s;
}

void TCPStack::Release(NetSocket* s) {
    s->tcp_state = TCP_CLOSED;
    s->tx_pending = false;
    if (!s->held) { s->active = false; return; }
    s->tx_len_q = 0;       // nothing more will be sent; what was received stays readable
    s->sacked.n = 0;
}

// the peer's fin ends only its own direction: we may still send in close_wait
static bool tcp_can_send(const NetSocket* s) {
    return s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT;
}

int TCPStack::SocketsInUse() {
    TcpLock tcp_lock;
    int n = 0;
    for (int i = 0; i < sockets.Count(); i++) if (sockets[i].active) n++;
    return n;
}

bool TCPStack::Busy() {
    return g_busy_ms && (uint32_t)(Timer::GetTicks() - g_busy_ms) < 100u;
}

int TCPStack::Accept(int sock) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return -1;
    if (sockets[sock].tcp_state != TCP_LISTEN) return -1;
    int best = -1;
    for (int i = 0; i < sockets.Count(); i++) {
        NetSocket* c = &sockets[i];
        if (!c->active || c->parent != sock + 1) continue;
        if (c->tcp_state == TCP_LISTEN || c->tcp_state == TCP_SYN_RECEIVED) continue;
        if (best < 0 || SeqBefore(c->acc_seq, sockets[best].acc_seq)) best = i;
    }
    if (best >= 0) {
        sockets[best].parent = 0;
        sockets[best].held = true;
    }
    return best;
}

int TCPStack::PendingAccept(int sock) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return 0;
    if (sockets[sock].tcp_state != TCP_LISTEN) return 0;
    int n = 0;
    for (int i = 0; i < sockets.Count(); i++) {
        const NetSocket* c = &sockets[i];
        if (c->active && c->parent == sock + 1 &&
            c->tcp_state != TCP_LISTEN && c->tcp_state != TCP_SYN_RECEIVED) n++;
    }
    return n;
}

void TCPStack::Hold(int sock) {
    TcpLock tcp_lock;
    if (sock >= 0 && sock < sockets.Count() && sockets[sock].active) sockets[sock].held = true;
}

void TCPStack::ShutdownWrite(int sock) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return;
    TCPState st = sockets[sock].tcp_state;
    if (st != TCP_ESTABLISHED && st != TCP_CLOSE_WAIT) return;
    bool held = sockets[sock].held;
    Close(sock);
    if (sockets[sock].active) sockets[sock].held = held;
}

// queue data and send as much as the windows allow. returns once everything is queued; waits
// only while the buffer is full, and gives up after two seconds without room.
int TCPStack::Send(int sock, const void* data, int len) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return -1;

    NetSocket* s = &sockets[sock];

    if (s->type == SOCK_STREAM) {
        if (!tcp_can_send(s)) return -1;
        int sent = 0;
        const uint8_t* ptr = (const uint8_t*)data;
        uint32_t wait_start_ms = Timer::GetTicks();
        while (sent < len) {
            if (!s->tx_buf_ring && !tcp_tx_resize(s, TCP_BUF_MIN)) return sent > 0 ? sent : -1;
            const uint32_t room = s->tx_size - s->tx_len_q;
            if (room) {
                const uint32_t n = (uint32_t)(len - sent) < room ? (uint32_t)(len - sent) : room;
                // with nothing queued the next byte is the next sequence number
                if (!s->tx_len_q) s->tx_unacked = s->snd_ptr = s->tcp_seq;
                ring_write(s->tx_buf_ring, s->tx_size, (s->tx_head + s->tx_len_q) % s->tx_size, ptr + sent, n);
                s->tx_len_q += n;
                sent += (int)n;
                Output(s);
                wait_start_ms = Timer::GetTicks();
                continue;
            }
            if ((uint32_t)(Timer::GetTicks() - wait_start_ms) >= 2000u) {
                slog("[TCP] Send window-full ACK timeout\r\n");
                break;
            }
            if (KuronoShell::IsCommandCancelRequested()) break;
            Tick();
            if (!s->active || !tcp_can_send(s)) break;
            TcpUnlocked wait;
            KuronoShell::PumpUI();
            net_wait_one_ms();
        }
        return sent > 0 || !len ? sent : -1;
    } else if (s->type == SOCK_DGRAM) {
        return SendTo(sock, data, len, s->remote_ip, s->remote_port);
    }
    return -1;
}

int TCPStack::Recv(int sock, void* buf, int max_len) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return -1;

    NetSocket* s = &sockets[sock];
    {   // every two seconds: whether the card has been dropping frames
        static uint32_t last_diag_ms = 0;
        const uint32_t now = Timer::GetTicks();
        if ((uint32_t)(now - last_diag_ms) >= 2000u) {
            last_diag_ms = now;
            slog("[NETDIAG] rx_missed=");
            slognum((int)E1000::GetRxMissed());
            slog("[NETDIAG]   rx_kb=");
            slognum((int)(E1000::GetRxBytes() / 1024));
        }
    }
    const int have = s->rx_count;
    const int count = max_len < have ? max_len : have;
    if (count <= 0) return 0;
    tcp_ring_pop(s, (uint8_t*)buf, count);
    if (s->type != SOCK_STREAM) return count;

    // a full ring's worth was read and the reader keeps up: a bigger ring means a bigger
    // window
    s->rx_since_grow += (uint32_t)count;
    if (s->wscale_ok && s->rx_since_grow >= s->rx_size && (uint32_t)s->rx_count < s->rx_size / 2 &&
        s->rx_size < tcp_buf_cap())
        tcp_rx_resize(s, s->rx_size * 2);

    // tell the peer when the window has opened by much more than it knows of: it may be
    // waiting for exactly that
    if (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2) {
        const int32_t kept = (int32_t)(s->rcv_adv - s->tcp_ack);
        const uint32_t left = kept > 0 ? (uint32_t)kept : 0;
        const uint32_t space = s->wscale_ok || s->rx_size <= 0xFFFFu ? tcp_rx_space(s)
                             : tcp_rx_space(s) < 0xFFFFu ? tcp_rx_space(s) : 0xFFFFu;
        const uint32_t half = (s->wscale_ok ? s->rx_size : 0xFFFFu) / 2;
        if (space > left && space - left >= 2u * TCP_MSS && (left < half || space - left >= half))
            SendTCPPacket(s, TCP_FLAG_ACK, nullptr, 0, s->tcp_seq, false);
    }
    return count;
}

bool TCPStack::IsPeerClosed(int sock) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return true;
    TCPState state = sockets[sock].tcp_state;
    return state == TCP_CLOSE_WAIT || state == TCP_LAST_ACK ||
           state == TCP_TIME_WAIT || state == TCP_CLOSED;
}

// no more sending: our side is closed, or the connection was reset
bool TCPStack::IsSendClosed(int sock) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return true;
    return !tcp_can_send(&sockets[sock]);
}

void TCPStack::SetNonblocking(int sock, bool nonblocking) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return;
    sockets[sock].nonblocking = nonblocking;
}

bool TCPStack::IsNonblocking(int sock) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return false;
    return sockets[sock].nonblocking;
}

bool TCPStack::IsWritable(int sock) {
    // A stream socket is writable for poll/select once the handshake
    // completed (ESTABLISHED) - this is how a background non-blocking
    // connect signals success. UDP sockets are always writable.
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return false;
    NetSocket* s = &sockets[sock];
    if (s->type != SOCK_STREAM) return true;
    return tcp_can_send(s);
}

int TCPStack::GetSockError(int sock) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return 0;
    return sockets[sock].sock_errno;
}

// lock-free single-word getters for the linux af_inet bridge (see tcpip.h);
// staleness is bounded by the caller's next poll pass.
int TCPStack::RxAvailable(int sock) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return 0;
    return sockets[sock].rx_count;
}

int TCPStack::Peek(int sock, void* buf, int max_len) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return -1;
    NetSocket* s = &sockets[sock];
    const int count = max_len < s->rx_count ? max_len : s->rx_count;
    if (count <= 0) return 0;
    ring_read(s->rx_buf, s->rx_size, (uint32_t)s->rx_head, (uint8_t*)buf, (uint32_t)count);
    return count;
}

int TCPStack::TxRoom(int sock) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return 0;
    NetSocket* s = &sockets[sock];
    if (s->type != SOCK_STREAM) return 8 * TCP_MSS;   // udp never queues
    if (!tcp_can_send(s)) return 0;
    return (int)((s->tx_size ? s->tx_size : TCP_BUF_MIN) - s->tx_len_q);
}

// for poll: non-zero once an eighth of the buffer is free, so a writer is not woken for
// every ack
int TCPStack::TxFreeSegs(int sock) {
    const int room = TxRoom(sock);
    if (room <= 0) return 0;
    const uint32_t size = sockets[sock].type == SOCK_STREAM && sockets[sock].tx_size ? sockets[sock].tx_size : TCP_BUF_MIN;
    if (sockets[sock].type == SOCK_STREAM && (uint32_t)room < size / 8) return 0;
    return (room + TCP_MSS - 1) / TCP_MSS;
}

bool TCPStack::GetAddrInfo(int sock, uint32_t* lip, uint16_t* lport,
                           uint32_t* rip, uint16_t* rport) {
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return false;
    NetSocket* s = &sockets[sock];
    if (lip)   *lip   = s->local_ip ? s->local_ip : local_ip;
    if (lport) *lport = s->local_port;
    if (rip)   *rip   = s->remote_ip;
    if (rport) *rport = s->remote_port;
    return true;
}

bool TCPStack::Close(int sock) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return false;

    NetSocket* s = &sockets[sock];
    s->held = false;
    if (s->type == SOCK_STREAM && s->tcp_state == TCP_LISTEN) {
        // nobody will accept the ones still waiting: reset them
        for (int i = 0; i < sockets.Count(); i++) {
            NetSocket* c = &sockets[i];
            if (!c->active || c->parent != sock + 1) continue;
            SendTCPPacket(c, TCP_FLAG_RST | TCP_FLAG_ACK, nullptr, 0, c->tcp_seq, false);
            c->tcp_state = TCP_CLOSED;
            c->active = false;
        }
    }
    if (s->type == SOCK_STREAM && tcp_can_send(s)) {
        // the fin follows the last queued byte
        s->tcp_state = s->tcp_state == TCP_ESTABLISHED ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
        s->fin_queued = true;
        // with nothing queued the fin is the next byte
        if (!s->tx_len_q) s->tx_unacked = s->snd_ptr = s->tcp_seq;
        s->closed_ms = Timer::GetTicks();
        Output(s);
        return true;
    } else if (s->type == SOCK_STREAM &&
               (s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2 ||
                s->tcp_state == TCP_CLOSING || s->tcp_state == TCP_LAST_ACK ||
                s->tcp_state == TCP_TIME_WAIT)) {
        return true;
    }

    s->active = false;
    s->tcp_state = TCP_CLOSED;
    return true;
}

int TCPStack::SendTo(int sock, const void* data, int len, uint32_t ip, uint16_t port) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return -1;
    if (sockets[sock].type != SOCK_DGRAM) return -1;
    if (len < 0) return -1;
    const int max_payload = (int)ETH_MTU - (int)sizeof(IPv4Header) - (int)sizeof(UDPHeader);
    if (len > max_payload) return -1;

    uint8_t buf[sizeof(UDPHeader) + ETH_MTU];
    UDPHeader* udp = (UDPHeader*)buf;

    if (sockets[sock].local_port == 0)
        sockets[sock].local_port = AllocatePort();

    udp->src_port = htons(sockets[sock].local_port);
    udp->dst_port = htons(port);
    udp->length = htons((uint16_t)(sizeof(UDPHeader) + len));
    udp->checksum = 0;

    const uint8_t* src = (const uint8_t*)data;
    for (int i = 0; i < len; i++)
        buf[sizeof(UDPHeader) + i] = src[i];

    stats.udp_tx++;
    if (SendIPv4(ip, IP_PROTO_UDP, buf, sizeof(UDPHeader) + len))
        return len;
    return -1;
}

int TCPStack::RecvFrom(int sock, void* buf, int max_len, uint32_t* from_ip, uint16_t* from_port) {
    TcpLock tcp_lock;
    if (sock < 0 || sock >= sockets.Count() || !sockets[sock].active) return -1;

    NetSocket* s = &sockets[sock];

    // udp: pop exactly ONE framed datagram record (see UdpRecHdr) so each call
    // returns one distinct datagram with its true source, not a concatenation
    // with a clobbered remote. oversize payload is truncated to max_len and the
    // tail discarded - standard udp semantics.
    if (s->type == SOCK_DGRAM) {
        if (s->rx_count < (int)sizeof(UdpRecHdr)) return 0;   // nothing queued
        UdpRecHdr rh;
        tcp_ring_pop(s, (uint8_t*)&rh, (int)sizeof(rh));
        int give = (int)rh.len < max_len ? (int)rh.len : max_len;
        tcp_ring_pop(s, (uint8_t*)buf, give);
        int discard = (int)rh.len - give;
        if (discard > 0) tcp_ring_pop(s, nullptr, discard);
        if (from_ip)   *from_ip   = rh.src_ip;
        if (from_port) *from_port = rh.src_port;
        return give;
    }

    if (from_ip) *from_ip = s->remote_ip;
    if (from_port) *from_port = s->remote_port;

    return Recv(sock, buf, max_len);
}

bool TCPStack::Ping(uint32_t ip, int timeout_ms, int* rtt_ms) {
    // send icmp echo request
    struct {
        ICMPHeader hdr;
        uint8_t data[32];
    } __attribute__((packed)) echo;

    uint16_t ping_id = g_ping_next_id++;
    uint16_t ping_seq = g_ping_next_seq++;

    echo.hdr.type = ICMP_TYPE_ECHO_REQUEST;
    echo.hdr.code = 0;
    echo.hdr.identifier = htons(ping_id);
    echo.hdr.sequence = htons(ping_seq);
    echo.hdr.checksum = 0;
    for (int i = 0; i < 32; i++) echo.data[i] = (uint8_t)(i + 'A');
    echo.hdr.checksum = htons(Checksum(&echo, sizeof(echo)));

    g_ping_waiting = true;
    g_ping_reply_ready = false;
    g_ping_expect_id = ping_id;
    g_ping_expect_seq = ping_seq;
    g_ping_expect_ip = ip;
    /* Use Timer::GetTicks (PIT-polled real ms). Time::GetTicks reads
       TimeManager::monotonic_ms which only advances from the kernel main
       loop, so it freezes during synchronous shell commands and the wait
       below would never time out. */
    g_ping_sent_ms = Timer::GetTicks();
    g_ping_rtt_ms = 0;

    stats.icmp_tx++;
    if (!SendIPv4(ip, IP_PROTO_ICMP, &echo, sizeof(echo))) {
        g_ping_waiting = false;
        return false;
    }

    // wait for a matching echo reply (PIT-polled time so we cannot wedge)
    uint32_t start_ms = g_ping_sent_ms;
    while ((uint32_t)(Timer::GetTicks() - start_ms) < (uint32_t)timeout_ms) {
        if (KuronoShell::IsCommandCancelRequested()) {
            g_ping_waiting = false;
            g_ping_reply_ready = false;
            return false;
        }
        Tick();
        KuronoShell::PumpUI();
        if (g_ping_reply_ready) {
            g_ping_reply_ready = false;
            if (rtt_ms) *rtt_ms = (int)g_ping_rtt_ms;
            return true;
        }
        net_wait_one_ms();
    }

    g_ping_waiting = false;
    g_ping_reply_ready = false;
    return false;
}

void TCPStack::Tick() {
    if (!initialized) return;

    {
        TcpLock tcp_lock;
        // poll e1000 for received packets (callback-based)
        E1000::Poll();
        ServicePendingIPv4();
        IPv6::Tick();

        // tcp timer processing
        TCPTick();
    }

    // the network kernel process is starved by firefox, but every syscall path
    // (and the gui watchdog) drives TCPStack::Tick, so stepping dhcp here keeps
    // discover/renew/rebind alive exactly when traffic is flowing.
    Dhcp::Tick();
}

void TCPStack::TCPTick() {
    // handle retransmissions, time_wait cleanup, etc.
    uint32_t now_ms = Timer::GetTicks();
    for (int i = 0; i < sockets.Count(); i++) {
        if (!sockets[i].active || sockets[i].type != SOCK_STREAM) continue;
        if (sockets[i].tx_pending) {
            // smoothed rto from the rtt estimator, exponentially backed off per
            // retry and capped at 8s.
            uint32_t rto_ms = TcpRtoFor(&sockets[i], sockets[i].tx_retries);
            if ((uint32_t)(now_ms - sockets[i].tx_last_tx_ms) >= rto_ms) {
                if (sockets[i].tx_retries >= 6) {
                    slog("[TCP] retransmit budget exhausted\r\n");
                    if (sockets[i].held) sockets[i].sock_errno = TCP_ETIMEDOUT;
                    Release(&sockets[i]);
                    continue;
                }
                // a retransmitted segment cannot yield an rtt sample (karn).
                if (sockets[i].rtt_pending &&
                    sockets[i].rtt_seq == sockets[i].tx_seq_base + 1u) {
                    sockets[i].rtt_pending = false;
                }
                SendTCPPacket(&sockets[i], sockets[i].tx_flags,
                              sockets[i].tx_len > 0 ? sockets[i].tx_buf : nullptr,
                              sockets[i].tx_len, sockets[i].tx_seq_base, false, false);
                if (sockets[i].tx_retries < 3) {
                    slog("[TCP] ctl retransmit rto ");
                    slognum((int)rto_ms);
                }
                sockets[i].tx_retries++;
                sockets[i].tx_last_tx_ms = now_ms;
            }
        }

        {
            NetSocket* s = &sockets[i];
            // the ack that waited for a second segment
            if (s->ack_owed) SendTCPPacket(s, TCP_FLAG_ACK, nullptr, 0, s->tcp_seq, false);

            // queued data: the retransmission timer, then whatever may be sent now. a shut
            // window is not loss and is left to the probes below.
            if (s->tx_len_q) {
                if (s->snd_wnd && s->tcp_seq != s->tx_unacked &&
                    (uint32_t)(now_ms - s->rto_start_ms) >= TcpRtoFor(s, s->rto_count)) {
                    if (s->rto_count >= 8) {
                        slog("[TCP] data retransmit budget exhausted\r\n");
                        if (s->held) s->sock_errno = TCP_ETIMEDOUT;
                        Release(s);
                        continue;
                    }
                    if (s->rto_count < 3) {
                        slog("[TCP] retransmit after rto seq ");
                        slognum((int)(s->tx_unacked & 0xFFFFu));
                    }
                    tcp_cc_loss(s);
                    s->cwnd = s->snd_mss;
                    s->in_recovery = false;
                    s->dup_ack_cnt = 0;
                    s->sacked.n = 0;       // the peer may have dropped what it reported
                    s->rtt_pending = false;
                    s->snd_ptr = s->tx_unacked;
                    s->rto_count++;
                    s->rto_start_ms = now_ms;
                }
                Output(s);
            } else if (s->fin_queued && !s->fin_sent) {
                // the fin did not get out (no link, or the card took no frame). nothing else asked
                // for it again, so every connection a program closed while the wi-fi was away kept
                // its slot until the machine was started again.
                if ((uint32_t)(now_ms - s->closed_ms) >= 60000u) { Release(s); continue; }
                if ((uint32_t)(now_ms - s->tx_last_tx_ms) >= 250u) {
                    s->tx_last_tx_ms = now_ms;
                    Output(s);
                }
            }

            // zero window with data to send or nothing in flight: no ack is coming by itself,
            // so probe (backing off) until the peer opens it or stops answering
            if (s->snd_wnd == 0 && !s->tx_pending &&
                (s->tx_len_q || s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT) &&
                s->tcp_state >= TCP_ESTABLISHED && s->tcp_state != TCP_TIME_WAIT) {
                if (!s->persist_ivl_ms) { s->persist_ivl_ms = 250; s->persist_last_ms = now_ms; }
                else if ((uint32_t)(now_ms - s->persist_last_ms) >= s->persist_ivl_ms) {
                    if (s->persist_unanswered >= 12) {
                        s->sock_errno = TCP_ETIMEDOUT;
                        Release(s);
                        continue;
                    }
                    SendTCPPacket(s, TCP_FLAG_ACK, nullptr, 0, s->tx_unacked - 1u, false);
                    s->persist_unanswered++;
                    s->persist_last_ms = now_ms;
                    if (s->persist_ivl_ms < 4000) s->persist_ivl_ms *= 2;
                }
            }

            // ten idle seconds: the buffers go back, and the next burst starts over
            if (s->rx_buf && !s->rx_count && !s->ooo.n && (uint32_t)(now_ms - s->last_rx_ms) >= TCP_IDLE_FREE_MS) {
                const bool big = s->rx_size > TCP_BUF_MIN;
                tcp_buf_free(s->rx_buf, s->rx_size);
                s->rx_buf = nullptr;
                s->rx_size = 0;
                s->rx_head = 0;
                if (big && s->tcp_state == TCP_ESTABLISHED) {   // say so before the peer counts on the old size
                    s->rcv_adv = s->tcp_ack;
                    SendTCPPacket(s, TCP_FLAG_ACK, nullptr, 0, s->tcp_seq, false);
                }
            }
            if (s->tx_buf_ring && !s->tx_len_q && (uint32_t)(now_ms - s->last_send_ms) >= TCP_IDLE_FREE_MS) {
                tcp_buf_free(s->tx_buf_ring, s->tx_size);
                s->tx_buf_ring = nullptr;
                s->tx_size = 0;
                s->tx_head = 0;
                if (s->cwnd > 10u * s->snd_mss) s->cwnd = 10u * s->snd_mss;
            }
            // closed by us, and the peer never sends its fin
            if (s->tcp_state == TCP_FIN_WAIT_2 && !s->held &&
                (uint32_t)(now_ms - s->closed_ms) >= 60000u && (uint32_t)(now_ms - s->last_rx_ms) >= 60000u) {
                Release(s);
                continue;
            }
        }

        // this probes an idle ESTABLISHED socket and gives up after a bounded number of
        // unanswered probes. the probe is a zero-length segment with seq at snd.nxt-1.
        if (sockets[i].tcp_state == TCP_ESTABLISHED && !sockets[i].tx_pending &&
            sockets[i].tx_len_q == 0) {
            uint32_t idle_ms = (uint32_t)(now_ms - sockets[i].last_activity_ms);
            if (sockets[i].keepalive_probes == 0) {
                if (idle_ms >= TCP_KEEPALIVE_IDLE_MS) {
                    slog("[TCP] keepalive: idle, probing\r\n");
                    SendTCPPacket(&sockets[i], TCP_FLAG_ACK, nullptr, 0,
                                  sockets[i].tcp_seq - 1u, false);
                    sockets[i].keepalive_probes = 1;
                    sockets[i].keepalive_last_ms = now_ms;
                }
            } else if ((uint32_t)(now_ms - sockets[i].keepalive_last_ms) >= TCP_KEEPALIVE_INTVL_MS) {
                if (sockets[i].keepalive_probes >= TCP_KEEPALIVE_MAX_PROBES) {
                    slog("[TCP] keepalive: no response -> ETIMEDOUT, closing\r\n");
                    sockets[i].sock_errno = TCP_ETIMEDOUT;
                    if (sockets[i].held) sockets[i].sock_errno = TCP_ETIMEDOUT;
                    Release(&sockets[i]);
                    continue;
                }
                SendTCPPacket(&sockets[i], TCP_FLAG_ACK, nullptr, 0,
                              sockets[i].tcp_seq - 1u, false);
                sockets[i].keepalive_probes++;
                sockets[i].keepalive_last_ms = now_ms;
            }
        }
        if (sockets[i].tcp_state == TCP_TIME_WAIT) {
            // eventually clean up
            Release(&sockets[i]);
        }
    }
    // a closed slot gives its buffers back at once
    for (int i = 0; i < sockets.Count(); i++)
        if (!sockets[i].active && (sockets[i].rx_buf || sockets[i].tx_buf_ring)) tcp_free_lazy_bufs(&sockets[i]);
}

uint16_t TCPStack::AllocatePort() {
    // Walk the ephemeral range and skip any port already in use.
    for (int tries = 0; tries < (65535 - 49152); tries++) {
        if (next_ephemeral_port < 49152 || next_ephemeral_port >= 65535)
            next_ephemeral_port = 49152;
        uint16_t p = next_ephemeral_port++;
        bool used = false;
        for (int i = 0; i < sockets.Count(); i++) {
            if (sockets[i].active && sockets[i].local_port == p) { used = true; break; }
        }
        if (!used) return p;
    }
    return next_ephemeral_port++;
}

const NetStats& TCPStack::GetStats() { return stats; }

void TCPStack::DumpInfo(char* out, int max_len) {
    int pos = 0;
    auto append = [&](const char* s) {
        while (*s && pos < max_len - 1) out[pos++] = *s++;
    };
    auto append_num = [&](uint32_t val) {
        char buf[12]; int i = 0;
        if (val == 0) { buf[i++] = '0'; }
        else { char rev[12]; int ri = 0; uint32_t tmp = val;
            while (tmp) { rev[ri++] = '0' + (tmp % 10); tmp /= 10; }
            while (ri--) buf[i++] = rev[ri]; }
        buf[i] = 0; append(buf);
    };
    auto append_hex = [&](uint8_t val) {
        const char* hex = "0123456789abcdef";
        if (pos < max_len - 1) out[pos++] = hex[(val >> 4) & 0xF];
        if (pos < max_len - 1) out[pos++] = hex[val & 0xF];
    };

    if (!initialized) {
        append("Network: Not initialized\n");
        out[pos] = 0; return;
    }

    char ipbuf[16];

    append("TCP/IP Network Stack\n");
    append("  MAC: ");
    for (int i = 0; i < 6; i++) {
        if (i > 0) append(":");
        append_hex(mac[i]);
    }
    append("\n");

    append("  IP:      "); FormatIP(local_ip, ipbuf); append(ipbuf); append("\n");
    append("  Mask:    "); FormatIP(subnet_mask, ipbuf); append(ipbuf); append("\n");
    append("  Gateway: "); FormatIP(gateway, ipbuf); append(ipbuf); append("\n");
    append("  DNS:     "); FormatIP(dns_server, ipbuf); append(ipbuf); append("\n");

    append("  Stats:\n");
    append("    RX Packets: "); append_num(stats.packets_rx); append("\n");
    append("    TX Packets: "); append_num(stats.packets_tx); append("\n");
    append("    RX Bytes:   "); append_num(stats.bytes_rx); append("\n");
    append("    TX Bytes:   "); append_num(stats.bytes_tx); append("\n");
    append("    ARP Req:    "); append_num(stats.arp_requests); append("\n");
    append("    ARP Rep:    "); append_num(stats.arp_replies); append("\n");
    append("    ICMP RX:    "); append_num(stats.icmp_rx); append("\n");
    append("    TCP RX:     "); append_num(stats.tcp_rx); append("\n");
    append("    TCP TX:     "); append_num(stats.tcp_tx); append("\n");
    append("    UDP RX:     "); append_num(stats.udp_rx); append("\n");
    append("    UDP TX:     "); append_num(stats.udp_tx); append("\n");
    append("    Dropped:    "); append_num(stats.dropped); append("\n");

    // active sockets
    int active_count = 0;
    for (int i = 0; i < sockets.Count(); i++) {
        if (sockets[i].active) active_count++;
    }
    append("  Active Sockets: "); append_num(active_count); append("\n");

    for (int i = 0; i < sockets.Count(); i++) {
        if (!sockets[i].active) continue;
        append("    ["); append_num(i); append("] ");
        append(sockets[i].type == SOCK_STREAM ? "TCP" : "UDP");
        append(" :"); append_num(sockets[i].local_port);
        if (sockets[i].remote_ip) {
            append(" -> ");
            FormatIP(sockets[i].remote_ip, ipbuf); append(ipbuf);
            append(":"); append_num(sockets[i].remote_port);
        }
        if (sockets[i].type == SOCK_STREAM) {
            append(" [");
            const char* state_names[] = {"CLOSED","LISTEN","SYN_SENT","SYN_RCVD",
                "ESTABLISHED","FIN_WAIT1","FIN_WAIT2","CLOSE_WAIT",
                "CLOSING","LAST_ACK","TIME_WAIT"};
            if (sockets[i].tcp_state <= TCP_TIME_WAIT)
                append(state_names[sockets[i].tcp_state]);
            append("]");
        }
        append("\n");
    }

    out[pos] = 0;
}

// kurono.net.noaddrtest=1: how long a connect takes on a card that never got an address
void NetNoAddrTest() {
    while (Timer::GetTicks() < 20000u) Scheduler::SleepMs(250);
    int sk = TCPStack::Socket(SOCK_STREAM);
    uint32_t t0 = Timer::GetTicks();
    bool ok = sk >= 0 && TCPStack::Connect(sk, TCPStack::MakeIP(93, 184, 216, 34), 80);
    uint32_t t1 = Timer::GetTicks() - t0;
    if (sk >= 0) TCPStack::Close(sk);
    SerialLogger::Log("[noaddr] ip="); SerialLogger::LogHex(TCPStack::GetIP());
    SerialLogger::Log(" connect="); SerialLogger::LogDec(ok ? 1 : 0);
    SerialLogger::Log(" ms="); SerialLogger::LogDec((int)t1);
    SerialLogger::Log("\r\n");
}
