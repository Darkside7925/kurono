// host test of mbi.h: g++ -fsanitize=address,undefined -g mbi_test.cpp && ./a.out
#include "../mbi.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
typedef std::vector<uint8_t> V;
static int bad;
#define CHECK(c) do { if (!(c)) { bad++; printf("FAIL line %d\n", __LINE__); } } while (0)
static void p32(V& v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back(x >> (8 * i)); }
static void p64(V& v, uint64_t x) { p32(v, (uint32_t)x); p32(v, (uint32_t)(x >> 32)); }
static void tag(V& v, uint32_t type, const V& body) { p32(v, type); p32(v, 8 + body.size()); v.insert(v.end(), body.begin(), body.end()); while (v.size() & 7) v.push_back(0); }
static void done(V& v) { p32(v, 0); p32(v, 8); uint32_t n = v.size(); memcpy(v.data(), &n, 4); }
struct E { uint64_t b, n; uint32_t t; };
static uint32_t g32(const uint8_t* p) { uint32_t x; memcpy(&x, p, 4); return x; }
struct Out { std::string cmd; std::vector<E> map; std::vector<uint32_t> types; };
static Out parse(const uint8_t* d, uint32_t n) {
    Out o; CHECK(g32(d) == n);
    for (uint32_t at = 8; at < n; ) { uint32_t t = g32(d + at), s = g32(d + at + 4); if (!t) { CHECK(at + 8 == n); break; }
        o.types.push_back(t); CHECK(s >= 8 && at + s <= n);
        if (t == 1) { o.cmd = (const char*)d + at + 8; CHECK(o.cmd.size() + 9 == s); }
        if (t == 6) { CHECK(g32(d + at + 8) == 24 && (s - 16) % 24 == 0); for (uint32_t e = 16; e < s; e += 24) { E x; memcpy(&x.b, d + at + e, 8); memcpy(&x.n, d + at + e + 8, 8); x.t = g32(d + at + e + 16); o.map.push_back(x); } }
        at += (s + 7) & ~7u; }
    return o;
}
int main() {
    V v(8); std::string c = "a.elf kurono.hyper=1 x"; V b(c.begin(), c.end()); b.push_back(0); tag(v, 1, b);
    tag(v, 3, V(20, 7)); tag(v, 9, V(64, 7)); tag(v, 8, V(24, 5));
    V m; p32(m, 24); p32(m, 0); for (E e : { E{0, 0x9F000, 1}, E{0x100000, 0x7FF00000, 1}, E{0xFEFFC000, 0x4000, 2}, E{0x100000000, 0x40000000, 1} }) { p64(m, e.b); p64(m, e.n); p32(m, e.t); p32(m, 0); }
    tag(v, 6, m); done(v);
    uint8_t d[4096]; uint32_t dig;
    uint32_t n = hyper_build_mbi(v.data(), v.size(), 0x7F800000, 0x400000, d, sizeof d, &dig);
    CHECK(n); Out o = parse(d, n);
    CHECK(o.cmd == c + " kurono.hyper.back=0"); CHECK(d[dig] == '0' && d[dig + 1] == 0);
    CHECK(o.types == (std::vector<uint32_t>{ 1, 8, 6 })); CHECK(o.map.size() == 6);
    CHECK(o.map[1].b == 0x100000 && o.map[1].n == 0x7F700000 && o.map[1].t == 1); CHECK(o.map[2].b == 0x7F800000 && o.map[2].n == 0x400000 && o.map[2].t == 2);
    CHECK(o.map[3].b == 0x7FC00000 && o.map[3].n == 0x400000 && o.map[3].t == 1);
    n = hyper_build_mbi(v.data(), v.size(), 0x7FC00000, 0x400000, d, sizeof d, &dig); o = parse(d, n); CHECK(o.map.size() == 5);     // at the end of an entry
    CHECK(!hyper_build_mbi(v.data(), v.size() - 1, 0, 0x1000, d, sizeof d, &dig));      // cut off
    for (uint32_t k = 0; k < 400; k++) { std::vector<uint8_t> s(k); uint32_t r = hyper_build_mbi(v.data(), v.size(), 0x7F800000, 0x400000, s.data(), k, &dig); CHECK(r <= k); }
    V no(8); tag(no, 8, V(24, 5)); done(no); n = hyper_build_mbi(no.data(), no.size(), 0, 4096, d, sizeof d, &dig); CHECK(n); CHECK(parse(d, n).cmd == " kurono.hyper.back=0");
    for (int k = 0; k < 200000; k++) { V r = v; for (int j = rand() % 6; j >= 0; j--) r[rand() % r.size()] = rand(); hyper_build_mbi(r.data(), r.size(), 0x7F800000, 0x400000, d, sizeof d, &dig); }
    puts(bad ? "FAIL" : "PASS mbi"); return bad != 0;
}
