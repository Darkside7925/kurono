// host test and fuzzer for the real src/net/dhcp.cpp
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "net/dhcp.h"
#include "net/network.h"
#include "net/tcpip.h"
#include "drivers/e1000.h"
#include "drivers/serial.h"
#include "drivers/timer.h"
#include "proc/scheduler.h"

static uint64_t now_ms = 1000;
static bool link_up = true;
static uint8_t tx[2048]; static int tx_len, sent_n;
static uint32_t my_ip;
static NetworkInterface eth0;
uint64_t Timer::GetRealMs64() { return now_ms; }
void SerialLogger::Log(const char*) {}
void SerialLogger::LogDec(int) {}
bool E1000::IsDetected() { return true; }
bool E1000::IsLinkUp() { return link_up; }
void E1000::GetMAC(uint8_t* m) { for (int i = 0; i < 6; i++) m[i] = 2 + i; }
bool E1000::Send(const uint8_t* d, uint16_t n) { memcpy(tx, d, n); tx_len = n; sent_n++; return true; }
void TCPStack::SetIP(uint32_t ip) { my_ip = ip; }
void TCPStack::SetSubnetMask(uint32_t) {}
void TCPStack::SetGateway(uint32_t) {}
void TCPStack::SetDNS(uint32_t) {}
void Network::SetDNSServers(uint32_t, uint32_t) {}
NetworkInterface* Network::GetInterface(const char*) { return &eth0; }
IPv4Address Network::MakeIP(uint8_t a, uint8_t b, uint8_t c, uint8_t d) { IPv4Address r; r.bytes[0] = a; r.bytes[1] = b; r.bytes[2] = c; r.bytes[3] = d; return r; }
static MACAddress server_mac;
MACAddress* Network::ARPLookup(IPv4Address) { return &server_mac; }   // the server is always known

static int fails;
#define CHECK(c, name) do { bool ok_ = (c); printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) fails++; } while (0)

static uint32_t be32(const uint8_t* p) { return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static void put32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint8_t* bootp() { return tx + 42; }
static int opt(int code, uint32_t* val) {
    const uint8_t* o = bootp() + 240;
    while (o < tx + tx_len && *o != 255) {
        if (!*o) { o++; continue; }
        if (o[0] == code) { if (val && o[1] >= 4) *val = be32(o + 2); else if (val) *val = o[2]; return 1; }
        o += 2 + o[1];
    }
    return 0;
}
static int msg_type() { uint32_t v = 0; opt(53, &v); return v; }
static void reply(int type, uint32_t yi) {
    uint8_t f[400] = {0};
    f[12] = 8; f[14] = 0x45; f[23] = 17; f[37] = 68;
    uint8_t* b = f + 42; b[0] = 2;
    memcpy(b + 4, bootp() + 4, 4);
    for (int i = 0; i < 6; i++) b[28 + i] = 2 + i;
    put32(b + 16, yi); put32(b + 236, 0x63825363);
    uint8_t* o = b + 240;
    *o++ = 53; *o++ = 1; *o++ = type;
    *o++ = 54; *o++ = 4; put32(o, 0xC0A80101); o += 4;
    *o++ = 51; *o++ = 4; put32(o, 86400); o += 4;
    *o++ = 255;
    Dhcp::OnFrame(f, sizeof(f));
}
static void run(int ms) { for (int t = 0; t < ms; t += 100) { now_ms += 100; Dhcp::Tick(); } }
static const uint32_t LEASE = 0xC0A80132;

int main() {
    for (int i = 0; i < 6; i++) server_mac.bytes[i] = 0x52;
    Dhcp::Tick();
    CHECK(msg_type() == 1, "discover first");
    reply(2, LEASE); Dhcp::Tick();
    CHECK(msg_type() == 3 && tx[0] == 0xFF && opt(50, 0) && opt(54, 0), "the request after an offer is broadcast and names the server");
    reply(5, LEASE); Dhcp::Tick();
    CHECK(Dhcp::IsBound() && my_ip == LEASE, "bound");

    // the cable goes to another network: nobody there answers for the old lease
    link_up = false; run(1000); link_up = true; sent_n = 0; Dhcp::Tick();
    CHECK(msg_type() == 3 && tx[0] == 0xFF && opt(50, 0) && !opt(54, 0), "back on a link: broadcast request without a server id");
    run(60000);
    CHECK(msg_type() == 1, "no answer for the old address: discover again within a minute");
    reply(2, 0x0A000005); Dhcp::Tick(); reply(5, 0x0A000005); Dhcp::Tick();
    CHECK(my_ip == 0x0A000005, "bound on the new network");

    // same network again: the server confirms
    link_up = false; run(1000); link_up = true; Dhcp::Tick();
    reply(5, 0x0A000005); Dhcp::Tick();
    CHECK(Dhcp::IsBound() && my_ip == 0x0A000005, "same network: lease confirmed");

    run(43200 * 1000 + 500);
    CHECK(msg_type() == 3 && !opt(50, 0) && !opt(54, 0) && be32(bootp() + 12) == 0x0A000005 && be32(tx + 26) == 0x0A000005,
          "renew carries ciaddr and source address, no server id (rfc 2131 4.3.2)");
    reply(5, 0x0A000005); Dhcp::Tick();
    CHECK(Dhcp::IsBound(), "renewed");

    srand(3);
    for (int r = 0; r < 200000; r++) {
        int n = rand() % 600;
        uint8_t* f = (uint8_t*)malloc(n + 1);
        for (int i = 0; i < n; i++) f[i] = rand();
        if (n > 290 && (r & 1)) {
            f[12] = 8; f[13] = 0; f[14] = 0x45; f[23] = 17; f[36] = 0; f[37] = 68;
            uint8_t* b = f + 42; b[0] = 2; memcpy(b + 4, bootp() + 4, 4);
            for (int i = 0; i < 6; i++) b[28 + i] = 2 + i;
            put32(b + 236, 0x63825363); b[240] = 53; b[241] = 1; b[242] = rand() % 7;
        }
        Dhcp::OnFrame(f, n); free(f);
        if (r % 50 == 0) run(100);
    }
    printf("PASS fuzz\n%s (%d fails)\n", fails ? "FAILED" : "ALL PASS", fails);
    return fails != 0;
}
