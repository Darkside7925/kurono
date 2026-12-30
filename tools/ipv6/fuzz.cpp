// host test for net/ipv6_core: known answers, then random and mutated packets under asan
//   g++ -g -O1 -fsanitize=address,undefined -o /tmp/v6fuzz tools/ipv6/fuzz.cpp src/net/ipv6_core.cpp && /tmp/v6fuzz
#include "../../src/net/ipv6_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace IPv6Core;
static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); fails++; } } while (0)

static Addr A(const char* s) { Addr a; if (!Parse(s, &a)) { printf("bad literal %s\n", s); exit(1); } return a; }
static bool busy(uint32_t h) { return h == 0; }
static uint32_t pinned;
static bool is_pinned(uint32_t h) { return h == pinned; }

static void known() {
    const char* in[] = { "::", "::1", "fe80::5054:ff:fe12:3456", "fec0::2", "2001:db8:0:1:1:1:1:1", "1::", "::ffff:a00:202" };
    for (auto s : in) { char o[40]; Format(A(s), o); CHECK(!strcmp(o, s)); }
    Addr x;
    const char* bad[] = { "", ":", ":::", "1:2:3", "1::2::3", "12345::", "g::", "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7:" };
    for (auto s : bad) CHECK(!Parse(s, &x));
    uint8_t mac[6] = { 0x52, 0x54, 0, 0x12, 0x34, 0x56 };
    LinkLocalFromMac(mac, &x);
    CHECK(Eq(x, A("fe80::5054:ff:fe12:3456")));
    CHECK(PrefixMatch(A("fec0::1"), A("fec0::ffff"), 64));
    CHECK(!PrefixMatch(A("fec0::1"), A("fec1::1"), 16));
    CHECK(!PrefixMatch(x, x, 129));
    // the checksum verifies to zero once stored
    uint8_t m[9] = { 128, 0, 0, 0, 1, 2, 3, 4, 5 };
    uint16_t c = Checksum(A("fe80::1"), A("fe80::2"), 58, m, 9);
    m[2] = c >> 8; m[3] = (uint8_t)c;
    CHECK(Checksum(A("fe80::1"), A("fe80::2"), 58, m, 9) == 0);
    // handles
    uint32_t h = Intern(A("fec0::2"), busy);
    CHECK(IsHandleRange(h) && Intern(A("fec0::2"), busy) == h && Lookup(h, &x) && Eq(x, A("fec0::2")));
    pinned = h;
    for (int i = 0; i < HANDLES * 3; i++) {
        Addr a = A("fec0::1:0");
        a.b[13] = i >> 16; a.b[14] = i >> 8; a.b[15] = i;
        CHECK(Intern(a, is_pinned) != 0);
    }
    CHECK(Lookup(h, &x) && Eq(x, A("fec0::2")));
    pinned = 0;
    for (int i = 0; i < HANDLES * 2; i++) { Addr a = A("fec0::2:0"); a.b[14] = i >> 8; a.b[15] = i; Intern(a, is_pinned); }
    CHECK(!Lookup(h, &x));          // recycled: the old handle is dead
    ToSockAddr(0, &x); CHECK(IsZero(x));
    ToSockAddr(LOOP6, &x); CHECK(IsLoopback(x));
    ToSockAddr(0x0A000202u, &x); CHECK(Eq(x, A("::ffff:a00:202")));
    // an advertisement as qemu sends it
    uint8_t ra[16 + 8 + 32 + 24] = { 134, 0, 0, 0, 64, 0, 0x07, 0x08 };
    uint8_t* o = ra + 16;
    o[0] = 1; o[1] = 1; memcpy(o + 2, mac, 6); o += 8;
    o[0] = 3; o[1] = 4; o[2] = 64; o[3] = 0xC0; memset(o + 4, 0xFF, 4); memcpy(o + 16, A("fec0::").b, 16); o += 32;
    o[0] = 25; o[1] = 3; o[7] = 60; memcpy(o + 8, A("fec0::3").b, 16);
    RouterAdvert r;
    CHECK(ParseRA(ra, sizeof(ra), &r) && r.lifetime_s == 1800 && r.has_mac && r.nprefix == 1 &&
          r.prefix[0].onlink && r.prefix[0].autonomous && r.prefix[0].bits == 64 && r.ndns == 1 && Eq(r.dns[0], A("fec0::3")));
    ra[17] = 0; CHECK(!ParseRA(ra, sizeof(ra), &r));   // a zero length option never loops
}

// every parser on exactly sized heap copies, so that one byte too far is seen
static void one(const uint8_t* src, int n) {
    uint8_t* p = (uint8_t*)malloc(n ? n : 1);
    memcpy(p, src, n);
    Packet k;
    if (ParsePacket(p, n, &k)) {
        CHECK(k.data >= p && k.len >= 0 && k.data + k.len <= p + n);
        Checksum(k.src, k.dst, k.next, k.data, k.len);
        RouterAdvert r; ParseRA(k.data, k.len, &r);
        Addr t; bool hm; uint8_t mac[6]; ParseND(k.data, k.len, &t, &hm, mac);
    }
    RouterAdvert r;
    if (ParseRA(p, n, &r)) CHECK(r.nprefix <= 4 && r.ndns <= 3);
    Addr t; bool hm; uint8_t mac[6]; ParseND(p, n, &t, &hm, mac);
    char* s = (char*)malloc(n + 1); memcpy(s, src, n); s[n] = 0;
    Addr a; if (Parse(s, &a)) { char o[40]; Format(a, o); Addr b; CHECK(Parse(o, &b) && Eq(a, b)); }
    free(s); free(p);
}

int main(int argc, char** argv) {
    known();
    long rounds = argc > 1 ? atol(argv[1]) : 2000000;
    srand(1);
    static uint8_t b[1600];
    for (long i = 0; i < rounds; i++) {
        int n = rand() % (i & 1 ? 120 : 1500);
        for (int j = 0; j < n; j++) b[j] = (uint8_t)rand();
        if (i % 3 && n > 56) {          // mostly well formed outside, random inside
            b[0] = 0x60;
            int plen = rand() % 4 ? n - 40 : rand() % 2000;
            b[4] = plen >> 8; b[5] = (uint8_t)plen;
            static const uint8_t nx[] = { 58, 0, 43, 60, 44, 6, 17 };
            b[6] = nx[rand() % 7];
            b[40] = nx[rand() % 7]; b[41] = rand() % 3;
            static const uint8_t ty[] = { 133, 134, 135, 136, 128 };
            b[40] = b[6] == 58 ? ty[rand() % 5] : b[40];
            if (b[6] == 58) { b[41] = 0; for (int q = 56; q + 8 <= n; q += 8) if (rand() % 2) { static const uint8_t op[] = { 1, 2, 3, 5, 25 }; b[q] = op[rand() % 5]; b[q + 1] = rand() % 6; } }
        }
        if (i % 7 == 0) { const char* d = "0123456789abcdef:::%"; for (int j = 0; j < n; j++) b[j] = d[rand() % 20]; n %= 50; }
        one(b, n);
    }
    printf("%ld rounds, %d fails\n", rounds, fails);
    return fails ? 1 : 0;
}
