// host harness for the real src/net/tcpip.cpp
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define private public
#include "net/tcpip.h"
#include "net/dhcp.h"
#include "net/ipv6.h"
#include "net/netfilter.h"
#include "drivers/e1000.h"
#include "drivers/serial.h"
#include "drivers/timer.h"
#include "kernel/heap.h"
#include "kernel/pmm.h"
#include "proc/smp.h"
#include "kernel/time.h"
#include "shell/shell.h"
#include "proc/scheduler.h"
#include "system/logging.h"

static uint32_t now_ms = 1000;
static uint8_t last_tx[2048]; static int last_tx_len;
static std::vector<std::vector<uint8_t>> txq;
void* KernelHeap::Alloc(size_t n) { return malloc(n); }
void KernelHeap::Free(void* p) { free(p); }
void RuntimeLog::LogNetwork(const char*, const char*) {}
bool KuronoShell::IsCommandCancelRequested() { return false; }
void KuronoShell::PumpUI() {}
SysTime TimeManager::NowUTC() { return {}; }
void SerialLogger::Log(const char*) {}
void SerialLogger::LogDec(int) {}
void Dhcp::Tick() {}
void IPv6::ProcessRx(const unsigned char*, int) {}
int IPv6::Send(uint32_t, uint8_t, const void*, int) { return -1; }
int IPv6::LinkMTU() { return 1500; }
void IPv6::Tick() {}
void IPv6::LinkChanged() {}
bool ls_boot_flag(const char*) { return false; }
bool IPv6Core::IsHandleRange(uint32_t) { return false; }
bool IPv6Core::Lookup(uint32_t, IPv6Core::Addr*) { return false; }
uint64_t PMM::usable_frames = 1u << 20;   // 4 gb, the biggest buffers
uint32_t SMP::CpuIndex() { return 0; }
void SMP::ServicePendingTlbInline() {}
Process* Scheduler::GetCurrentProcess() { return nullptr; }
uint32_t E1000::GetRxBytes() { return 0; }
uint32_t E1000::GetRxCount() { return 0; }
uint32_t E1000::GetTxCount() { return 0; }
uint32_t E1000::GetRxMissed() { return 0; }
bool E1000::IsDetected() { return true; }
bool E1000::IsLinkUp() { return true; }
void E1000::Poll() {}
bool E1000::Send(const uint8_t* d, uint16_t n) { memcpy(last_tx, d, n); last_tx_len = n; if (n >= 54 && d[12] == 8 && d[13] == 0 && d[23] == 6) { if (txq.size() > 100000) txq.clear(); txq.emplace_back(d, d + n); } return true; }
void E1000::GetMAC(uint8_t* m) { for (int i = 0; i < 6; i++) m[i] = 2 + i; }
uint32_t Timer::GetTicks() { return now_ms; }
Netfilter::Action Netfilter::Evaluate(Hook, MatchProto, uint32_t, uint32_t, uint16_t, uint16_t, const char*, const char*, uint32_t) { return NF_ACCEPT; }
bool Netfilter::IsEngaged() { return false; }
void Scheduler::SleepMs(uint32_t ms) { now_ms += ms; }

static int fails;
#define CHECK(c, name) do { bool ok_ = (c); printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) fails++; } while (0)

static const uint32_t ME = 0x0A00020F, GW = 0x0A000202, PEER = 0x5DB8D822;

static void put16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static void put32(uint8_t* p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }
static uint16_t csum(const uint8_t* p, int n, uint32_t s = 0) {
    for (int i = 0; i + 1 < n; i += 2) s += (p[i] << 8) | p[i + 1];
    if (n & 1) s += p[n - 1] << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return ~s;
}
static void rx(const uint8_t* f, int n) {
    uint8_t* c = (uint8_t*)malloc(n); memcpy(c, f, n);   // exact size so asan sees overreads
    TCPStack::ProcessRxPacket(c, n); free(c);
}
static int eth(uint8_t* f, uint16_t type) { memset(f, 0, 14); f[5] = 1; put16(f + 12, type); return 14; }
static void arp(uint16_t op, uint32_t sip, uint32_t tip, uint8_t m) {
    uint8_t f[60] = {0}; eth(f, 0x0806); uint8_t* a = f + 14;
    put16(a, 1); put16(a + 2, 0x800); a[4] = 6; a[5] = 4; put16(a + 6, op);
    for (int i = 0; i < 6; i++) a[8 + i] = m;
    put32(a + 14, sip); put32(a + 24, tip); rx(f, 42);
}
static int ipv4(uint8_t* f, uint32_t src, uint8_t proto, int plen) {
    eth(f, 0x0800); uint8_t* ip = f + 14; memset(ip, 0, 20);
    ip[0] = 0x45; put16(ip + 2, 20 + plen); ip[8] = 64; ip[9] = proto;
    put32(ip + 12, src); put32(ip + 16, ME); put16(ip + 10, csum(ip, 20));
    return 34 + plen;
}
static void tcp(uint16_t sp, uint16_t dp, uint32_t seq, uint32_t ack, uint8_t flags, const char* data = "", int len = 0) {
    static uint8_t f[2000]; uint8_t* t = f + 34; memset(t, 0, 20);
    put16(t, sp); put16(t + 2, dp); put32(t + 4, seq); put32(t + 8, ack);
    t[12] = 0x50; t[13] = flags; put16(t + 14, 65535); memcpy(t + 20, data, len);
    int n = ipv4(f, PEER, 6, 20 + len);
    uint32_t s = (PEER >> 16) + (PEER & 0xFFFF) + (ME >> 16) + (ME & 0xFFFF) + 6 + 20 + len;
    put16(t + 16, csum(t, 20 + len, s));
    rx(f, n);
}
enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };

static void reset_stack() {
    TCPStack::Init();
    arp(2, GW, ME, 0x52);
}
// a connected client socket: peer isn 1000
static int client(uint16_t port, bool finish = true) {
    int s = TCPStack::Socket(SOCK_STREAM);
    TCPStack::sockets[s].nonblocking = true;
    TCPStack::Connect(s, PEER, port);
    if (finish) tcp(port, TCPStack::sockets[s].local_port, 1000, TCPStack::sockets[s].tcp_seq, SYN | ACK);
    return s;
}
static NetSocket& S(int s) { return TCPStack::sockets[s]; }

static void tests() {
    reset_stack();
    int s = client(80);
    CHECK(S(s).tcp_state == TCP_ESTABLISHED, "handshake");
    uint16_t lp = S(s).local_port;

    tcp(80, lp, 1001 + 0x40000000u, 0, RST);
    CHECK(S(s).tcp_state == TCP_ESTABLISHED, "rst far outside the window is ignored");
    tcp(80, lp, 1001 - 5000u, 0, RST);
    CHECK(S(s).tcp_state == TCP_ESTABLISHED, "old rst is ignored");
    last_tx_len = 0;
    tcp(80, lp, 1001 + 100, 0, RST);
    CHECK(S(s).tcp_state == TCP_ESTABLISHED && last_tx_len > 0 && last_tx[47] == ACK, "in-window rst gets a challenge ack");
    tcp(80, lp, 1001, 0, RST);
    CHECK(S(s).tcp_state == TCP_CLOSED, "exact rst resets");

    reset_stack(); s = client(81, false); lp = S(s).local_port;
    uint32_t isn1 = S(s).tcp_seq;
    tcp(81, lp, 0, 12345, RST | ACK);
    CHECK(S(s).tcp_state == TCP_SYN_SENT, "rst with a wrong ack does not refuse a connect");
    tcp(81, lp, 5000, isn1 + 777, SYN | ACK);
    CHECK(S(s).tcp_state == TCP_SYN_SENT, "syn-ack with a wrong ack does not connect");
    tcp(81, lp, 0, isn1, RST | ACK);
    CHECK(S(s).tcp_state == TCP_CLOSED, "rst with the right ack refuses");

    reset_stack();
    int l = TCPStack::Socket(SOCK_STREAM);
    TCPStack::Bind(l, 8000); TCPStack::Listen(l, 4);
    tcp(4444, 8000, 100, 0, SYN);
    int c = -1;
    for (int i = 0; i < TCPStack::sockets.Count(); i++) if (i != l && S(i).active && S(i).remote_port == 4444) c = i;
    CHECK(c >= 0 && S(c).tcp_state == TCP_SYN_RECEIVED, "syn spawns a child");
    if (c >= 0) {
        uint32_t nxt = S(c).tcp_seq;
        tcp(4444, 8000, 101, nxt + 999, ACK);
        CHECK(S(c).tcp_state == TCP_SYN_RECEIVED, "final ack with a wrong number does not establish");
        tcp(4444, 8000, 101, nxt, ACK);
        CHECK(S(c).tcp_state == TCP_ESTABLISHED, "right ack establishes");
    }

    reset_stack(); s = client(82); lp = S(s).local_port;
    char buf[64];
    tcp(82, lp, 1001, S(s).tcp_seq, ACK, "abcd", 4);
    tcp(82, lp, 1003, S(s).tcp_seq, ACK, "cdefgh", 6);
    int n = TCPStack::Recv(s, buf, sizeof(buf));
    CHECK(n == 8 && !memcmp(buf, "abcdefgh", 8), "overlapping retransmit keeps its new bytes");

    TCPStack::Init();
    for (int i = 0; i < 64; i++) arp(1, 0x0A000300 + i, 0x0A000301 + i, i);
    arp(2, GW, ME, 0x52);
    uint8_t m[6];
    CHECK(TCPStack::ARPLookup(GW, m), "other hosts' arp chatter does not fill the cache");
    for (int i = 0; i < 64; i++) arp(1, 0x0A000400 + i, ME, i);
    arp(2, 0x0A000250, ME, 0x77);
    CHECK(TCPStack::ARPLookup(0x0A000250, m), "a full cache still learns a new neighbour");
    CHECK(TCPStack::ARPLookup(GW, m), "the gateway is not thrown out");
}

// random frames with good checksums, so they reach the deep code
static void fuzz(int rounds) {
    srand(7);
    reset_stack();
    int u = TCPStack::Socket(SOCK_DGRAM); TCPStack::Bind(u, 68);
    int l = TCPStack::Socket(SOCK_STREAM); TCPStack::Bind(l, 80); TCPStack::Listen(l, 4);
    int s = client(81);
    for (int r = 0; r < rounds; r++) {
        static uint8_t f[1600];
        int plen = rand() % 120;
        for (int i = 0; i < 34 + plen + 60; i++) f[i] = rand();
        int k = rand() % 6;
        uint8_t proto = k == 0 ? 1 : k == 1 ? 17 : k == 2 ? 2 : 6;
        int n = ipv4(f, rand() & 1 ? PEER : GW, proto, plen);
        if (k == 3) { eth(f, 0x0806); n = 14 + rand() % 50; }
        if (k == 4) { f[14] = 0x40 | (rand() & 15); put16(f + 24, 0); int ihl = (f[14] & 15) * 4; if (ihl >= 20 && ihl <= 60) put16(f + 24, csum(f + 14, ihl)); }
        if (proto == 6 && plen >= 20) {
            uint8_t* t = f + 34;
            put16(t, rand() & 1 ? 81 : rand() % 4); put16(t + 2, rand() & 1 ? 80 : S(s).local_port);
            if (rand() & 1) put32(t + 4, S(s).tcp_ack + rand() % 9 - 4);
            if (rand() & 1) put32(t + 8, S(s).tcp_seq);
            t[12] = (rand() % 16) << 4; put16(t + 16, 0);
            uint32_t src = (f[26] << 24 | f[27] << 16 | f[28] << 8 | f[29]);
            uint32_t ps = (src >> 16) + (src & 0xFFFF) + (ME >> 16) + (ME & 0xFFFF) + 6 + plen;
            put16(t + 16, csum(t, plen, ps));
        }
        if (proto == 17 && plen >= 8) { put16(f + 36, 68); put16(f + 38, rand() % (plen + 1)); put16(f + 40, 0); }
        if (rand() % 8 == 0) n = 14 + rand() % (n - 13);
        rx(f, n);
        now_ms += 3;
        if (r % 100 == 0) { TCPStack::Tick(); char b[512]; TCPStack::Recv(s, b, sizeof(b)); uint32_t ip; uint16_t p; TCPStack::RecvFrom(u, b, sizeof(b), &ip, &p); }
        if (r % 5000 == 4999) { reset_stack(); u = TCPStack::Socket(SOCK_DGRAM); TCPStack::Bind(u, 68); l = TCPStack::Socket(SOCK_STREAM); TCPStack::Bind(l, 80); TCPStack::Listen(l, 4); s = client(81); }
    }
    printf("PASS fuzz %d frames\n", rounds);
}

// streams against a model peer: every byte, both ways.
static uint8_t pat(uint32_t i) { return (uint8_t)((i * 0x9E3779B1u) >> 13); }
struct Seg { uint32_t seq, ack; uint8_t flags; uint16_t win; std::vector<uint8_t> opt, data; };
static Seg parse_tx(const std::vector<uint8_t>& f) {
    const uint8_t* t = f.data() + 34;
    auto g32 = [](const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; };
    Seg s; s.seq = g32(t + 4); s.ack = g32(t + 8); s.flags = t[13]; s.win = (uint16_t)(t[14] << 8 | t[15]);
    const int off = (t[12] >> 4) * 4, tl = ((f[16] << 8) | f[17]) - 20;
    s.opt.assign(t + 20, t + off); s.data.assign(t + off, t + tl);
    return s;
}
static void seg(uint16_t sp, uint16_t dp, uint32_t seq, uint32_t ack, uint8_t flags, uint16_t win,
                const std::vector<uint8_t>& opt, const uint8_t* data, int len) {
    static uint8_t f[2000]; uint8_t* t = f + 34; memset(t, 0, 20);
    const int ol = (int)opt.size();
    put16(t, sp); put16(t + 2, dp); put32(t + 4, seq); put32(t + 8, ack);
    t[12] = (uint8_t)((5 + ol / 4) << 4); t[13] = flags; put16(t + 14, win);
    if (ol) memcpy(t + 20, opt.data(), ol);
    if (len) memcpy(t + 20 + ol, data, len);
    const int total = 20 + ol + len;
    int n = ipv4(f, PEER, 6, total);
    put16(t + 16, csum(t, total, (PEER >> 16) + (PEER & 0xFFFF) + (ME >> 16) + (ME & 0xFFFF) + 6 + total));
    rx(f, n);
}
// a connected socket whose peer offers the given options; returns it, sets our isn+1
static int open_with(uint16_t port, bool wscale, bool sack, uint32_t peer_isn, uint32_t* snd0) {
    int s = TCPStack::Socket(SOCK_STREAM);
    S(s).nonblocking = true;
    txq.clear();
    TCPStack::Connect(s, PEER, port);
    std::vector<uint8_t> o = {2, 4, 5, 180};
    if (sack) o.insert(o.end(), {1, 1, 4, 2});
    if (wscale) o.insert(o.end(), {1, 3, 3, 7});
    *snd0 = S(s).tcp_seq;
    seg(port, S(s).local_port, peer_isn, *snd0, SYN | ACK, 65535, o, nullptr, 0);
    return s;
}

// the peer sends total bytes in random order, sizes and overlaps, within our window
static void stream_in(int round, bool wscale) {
    reset_stack();
    const uint32_t isn = rand() & 1 ? 0xFFFF0000u : (uint32_t)rand(), total = 600000 + rand() % 900000;
    uint32_t snd0; int s = open_with(90, wscale, true, isn, &snd0);
    const uint16_t lp = S(s).local_port;
    uint32_t got = 0, edge_seen = 0; bool bad = false; int idle = 0;
    static uint8_t buf[70000], d[1500];
    while (got < total && !bad && idle < 200000) {
        const uint32_t una = S(s).tcp_ack - (isn + 1);
        const uint32_t wnd = (uint32_t)S(s).rcv_adv - S(s).tcp_ack;
        if (una + wnd + 127 < edge_seen) { bad = true; printf("edge went back %u -> %u at %u\n", edge_seen, una + wnd, got); }    // the right edge never moves back (scaling rounds by under 128)
        if (una + wnd > edge_seen) edge_seen = una + wnd;
        uint32_t off = una + (rand() % 3 ? 0 : (uint32_t)rand() % (wnd ? wnd : 1));
        if (rand() % 10 == 0 && off > 3000) off -= rand() % 3000;
        if (off < total) {
            int len = 1 + rand() % 1460;
            if (off + len > total) len = total - off;
            for (int i = 0; i < len; i++) d[i] = pat(off + i);
            seg(90, lp, isn + 1 + off, snd0, ACK, 65535, {}, d, len);
        }
        if (rand() % 6 == 0) {
            int n = TCPStack::Recv(s, buf, 1 + rand() % sizeof(buf));
            for (int i = 0; i < n; i++) if (buf[i] != pat(got + i)) { bad = true; printf("wrong byte at %u\n", got + i); break; }
            if (n > 0) { got += n; idle = 0; }
        }
        idle++;
        if (idle % 64 == 0) { now_ms += 1; TCPStack::Tick(); txq.clear(); }
    }
    char name[96]; snprintf(name, sizeof name, "in %d: %u bytes out of order, wscale %d (ring %u)", round, total, wscale, S(s).rx_size);
    CHECK(!bad && got == total, name);
    now_ms += 20000; TCPStack::Tick();
    CHECK(S(s).rx_buf == nullptr, "an idle connection gives its ring back");
}

// we send total bytes through a wire that drops, reorders and lies about the window
static void stream_out(int round, bool wscale, bool sack, int loss, bool shrink) {
    reset_stack();
    const uint32_t isn = (uint32_t)rand(), total = 500000 + rand() % 800000;
    uint32_t snd0; int s = open_with(91, wscale, sack, isn, &snd0);
    const uint16_t lp = S(s).local_port;
    std::vector<uint8_t> have(total, 0), stream(total);
    for (uint32_t i = 0; i < total; i++) stream[i] = pat(i);
    uint32_t queued = 0, rcv = 0, win = 200000; bool bad = false, fin = false, closed = false;
    std::vector<std::vector<uint8_t>> wire;
    int steps = 0;
    while (!fin && !bad && steps++ < 400000) {
        if (queued < total) {
            int room = TCPStack::TxRoom(s);
            int n = 1 + rand() % 9000;
            if (n > room) n = room;
            if (n > (int)(total - queued)) n = total - queued;
            if (n > 0) { int w = TCPStack::Send(s, &stream[queued], n); if (w > 0) queued += w; }
        } else if (!closed) { TCPStack::Close(s); closed = true; }
        for (auto& f : txq) wire.push_back(f);
        txq.clear();
        bool acked = false;
        int deliver = wire.size() ? 1 + rand() % 8 : 0;
        while (deliver-- && !wire.empty()) {
            const size_t k = rand() % 10 == 0 ? (size_t)rand() % wire.size() : 0;
            Seg g = parse_tx(wire[k]);
            wire.erase(wire.begin() + k);
            if (rand() % 100 < loss) continue;
            const uint32_t off = g.seq - snd0;
            if (!g.data.empty()) {
                for (size_t i = 0; i < g.data.size(); i++) {
                    const uint32_t p = off + (uint32_t)i;
                    if (p >= total || g.data[i] != stream[p]) { bad = true; printf("peer got a wrong byte at %u of %u\n", p, total); break; }
                    have[p] = 1;
                }
                while (rcv < total && have[rcv]) rcv++;
                acked = true;
            }
            if (g.flags & FIN) { if (off + g.data.size() == total && rcv == total) { fin = true; } acked = true; }
            if (acked) {
                if (shrink && rand() % 40 == 0) win = rand() % 3 ? (uint32_t)rand() % 3000 : 0;
                else if (rand() % 20 == 0 || !shrink) win = 200000;
                std::vector<uint8_t> o;
                if (sack) {   // the blocks above the gap
                    std::vector<uint32_t> bl;
                    for (uint32_t p = rcv; p < total && p < rcv + 300000 && bl.size() < 6;) {
                        while (p < total && !have[p]) p++;
                        if (p >= total) break;
                        uint32_t a = p; while (p < total && have[p]) p++;
                        bl.push_back(a); bl.push_back(p);
                    }
                    if (!bl.empty()) {
                        o = {1, 1, 5, (uint8_t)(2 + bl.size() * 4)};
                        for (uint32_t v : bl) { uint32_t x = snd0 + v; for (int sh = 24; sh >= 0; sh -= 8) o.push_back((uint8_t)(x >> sh)); }
                    }
                }
                uint32_t a = snd0 + rcv + (fin ? 1 : 0);
                const uint32_t w = wscale ? (win + 127) >> 7 : (win > 65535 ? 65535 : win);
                if (rand() % 100 >= loss) seg(91, lp, isn + 1, a, ACK, (uint16_t)w, o, nullptr, 0);
                acked = false;
            }
        }
        if (wire.empty()) {          // quiet wire: time passes, and the peer answers probes
            now_ms += 100; TCPStack::Tick();
            if (rand() % 3 == 0) { win = 200000; seg(91, lp, isn + 1, snd0 + rcv + (fin ? 1 : 0), ACK, wscale ? 1600 : 65535, {}, nullptr, 0); }
        } else { now_ms += 1; if (steps % 4 == 0) TCPStack::Tick(); }
        if (S(s).tcp_state == TCP_CLOSED && !fin) { bad = true; printf("connection died at %u of %u (queued %u)\n", rcv, total, queued); }
    }
    char name[128]; snprintf(name, sizeof name, "out %d: %u bytes, wscale %d sack %d loss %d%% shrink %d (%d steps, got %u)", round, total, wscale, sack, loss, shrink, steps, rcv);
    CHECK(!bad && fin && rcv == total, name);
}

// random option bytes, on syns and on live connections
static void fuzz_options(int rounds) {
    reset_stack();
    uint32_t snd0; int s = open_with(92, true, true, 5000, &snd0);
    uint32_t isn = 5000;
    for (int r = 0; r < rounds; r++) {
        std::vector<uint8_t> o((rand() % 11) * 4);
        for (auto& b : o) b = rand();
        if (o.size() >= 12 && rand() % 2) {      // shaped like a sack block
            o[0] = 1; o[1] = 1; o[2] = 5; o[3] = rand() % 4 ? (uint8_t)(o.size() - 2) : (uint8_t)rand();
            for (int k = 4; k + 4 <= (int)o.size(); k += 4) put32(&o[k], snd0 + (uint32_t)(rand() % 200000) - 1000);
        }
        static uint8_t d[1460];
        if (rand() % 500 == 0) { reset_stack(); s = open_with(92, rand() & 1, rand() & 1, isn, &snd0); }
        if (!S(s).active || S(s).tcp_state != TCP_ESTABLISHED) { reset_stack(); s = open_with(92, true, true, isn, &snd0); }
        if (rand() % 20 == 0) TCPStack::Send(s, d, sizeof d);
        seg(92, S(s).local_port, S(s).tcp_ack + rand() % 5000 - 1000, snd0 + rand() % 3000,
            rand() % 30 ? ACK : (uint8_t)(rand() & ~RST), rand(), o, d, rand() % 2 ? rand() % 1460 : 0);
        if (rand() % 500 == 0) { int c = open_with(93, false, false, 7, &snd0); seg(93, S(c).local_port, 7, snd0, SYN | ACK, 100, o, nullptr, 0); TCPStack::Close(c); snd0 = S(s).tx_unacked; }
        if (rand() % 7 == 0) { static uint8_t b[5000]; TCPStack::Recv(s, b, sizeof b); }
        if (r % 50 == 0) { now_ms += 5; TCPStack::Tick(); }
        txq.clear();
    }
    printf("PASS fuzz options %d\n", rounds);
}

// a server that closes without ever sending still sends its fin, whatever its isn
static void server_close() {
    bool all = true;
    for (int r = 0; r < 200; r++) {
        reset_stack();
        int l = TCPStack::Socket(SOCK_STREAM);
        TCPStack::Bind(l, 8000); TCPStack::Listen(l, 4);
        txq.clear();
        seg(4444, 8000, 100, 0, SYN, 65535, {2, 4, 5, 180, 1, 3, 3, 7}, nullptr, 0);
        if (txq.empty()) { all = false; break; }
        const uint32_t isn = parse_tx(txq.back()).seq;
        seg(4444, 8000, 101, isn + 1, ACK, 65535, {}, nullptr, 0);
        now_ms += 1 + r;
        const int c = TCPStack::Accept(l);
        txq.clear();
        TCPStack::Close(c);
        if (c < 0 || txq.empty() || !(parse_tx(txq.back()).flags & FIN) || parse_tx(txq.back()).seq != isn + 1) all = false;
    }
    CHECK(all, "a server's fin goes out without any data before it");
}

static void streams() {
    server_close();
    srand(12345);
    for (int i = 0; i < 6; i++) stream_in(i, i != 5);
    int n = 0;
    for (int wscale = 0; wscale < 2; wscale++)
        for (int sack = 0; sack < 2; sack++)
            for (int loss : {0, 1, 8})
                stream_out(n++, wscale, sack, loss, false);
    for (int i = 0; i < 6; i++) stream_out(n++, i & 1, i & 2, i < 3 ? 0 : 3, true);
    fuzz_options(200000);
}

int main() {
    tests();
    streams();
    fuzz(300000);
    printf("%s (%d fails)\n", fails ? "FAILED" : "ALL PASS", fails);
    return fails != 0;
}
