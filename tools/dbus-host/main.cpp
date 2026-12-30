// dbus-host SOCKET   serve the in-kernel session bus on a real unix socket
// dbus-host --fuzz SEED ROUNDS   feed it broken and random input
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <signal.h>

extern "C" {
void bus_init(); void bus_connect(int sd); void bus_data(int sd, const unsigned char* b, int n);
int bus_clients(); int bus_names();
}
struct Peer { bool closed = false; bool dropped = false; std::string out; };
static std::map<int, Peer> g_peers;
static bool g_fuzz = false;

extern "C" {
void* host_alloc(unsigned long n) { return calloc(1, n); }
int host_send(int sd, const void* b, int n) {
    if (!g_peers.count(sd) || n < 0) return -1;
    g_peers[sd].out.append((const char*)b, (size_t)n);
    return n;
}
int host_pending(int sd) {
    auto i = g_peers.find(sd);
    return i == g_peers.end() || i->second.closed ? -1 : (int)i->second.out.size();
}
int  host_peer_closed(int sd) { auto i = g_peers.find(sd); return i == g_peers.end() || i->second.closed; }
void host_close(int sd) { if (g_peers.count(sd)) g_peers[sd].dropped = true; }
void host_note(const char* a, const char* t, const char* b) {
    if (!g_fuzz) { printf("NOTE [%s] %s: %s\n", a, t, b); fflush(stdout); }
}
}

static int serve(const char* path) {
    signal(SIGPIPE, SIG_IGN);
    unlink(path);
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{}; a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (bind(ls, (sockaddr*)&a, sizeof a) || listen(ls, 16)) { perror("bind"); return 1; }
    bus_init();
    printf("READY\n"); fflush(stdout);
    for (;;) {
        std::vector<pollfd> f{{ls, POLLIN, 0}};
        for (auto& p : g_peers) f.push_back({p.first, (short)(POLLIN | (p.second.out.empty() ? 0 : POLLOUT)), 0});
        poll(f.data(), (nfds_t)f.size(), -1);
        for (auto& e : f) {
            if (e.fd == ls) continue;
            Peer& p = g_peers[e.fd];
            if (e.revents & (POLLIN | POLLHUP)) {
                unsigned char b[65536];
                ssize_t n = read(e.fd, b, sizeof b);
                if (n > 0 && !p.dropped) bus_data(e.fd, b, (int)n);
                else if (n <= 0) p.closed = true;
            }
            if (!p.out.empty() && !p.closed) {
                ssize_t n = write(e.fd, p.out.data(), p.out.size());
                if (n > 0) p.out.erase(0, (size_t)n);
            }
        }
        for (auto i = g_peers.begin(); i != g_peers.end();) {
            if (i->second.dropped && (i->second.out.empty() || i->second.closed)) { close(i->first); i = g_peers.erase(i); }
            else ++i;
        }
        if (f[0].revents & POLLIN) {
            int s = accept(ls, nullptr, nullptr);
            if (s >= 0) { fcntl(s, F_SETFL, O_NONBLOCK); g_peers[s]; bus_connect(s); }
        }
    }
}

// fuzz
static std::mt19937 g_r;
static unsigned rnd(unsigned n) { return g_r() % n; }
static void le(std::string& s, uint32_t v) { for (int i = 0; i < 4; i++) s.push_back((char)(v >> (8 * i))); }
static void pad(std::string& s, size_t a) { while (s.size() % a) s.push_back(0); }
static void str(std::string& s, const std::string& v) { pad(s, 4); le(s, (uint32_t)v.size()); s += v; s.push_back(0); }
static std::string call(uint8_t type, const std::string& dest, const std::string& iface, const std::string& member,
                        const std::string& sig, const std::string& body) {
    std::string h; h += 'l'; h.push_back((char)type); h.push_back(0); h.push_back(1);
    le(h, (uint32_t)body.size()); le(h, 7); le(h, 0);
    auto f = [&](int c, char t, const std::string& v) {
        pad(h, 8); h.push_back((char)c); h.push_back(1); h.push_back(t); h.push_back(0);
        if (t == 'g') { h.push_back((char)v.size()); h += v; h.push_back(0); } else str(h, v);
    };
    f(1, 'o', rnd(4) ? "/org/freedesktop/DBus" : "/org/freedesktop/systemd1/unit/x_2eservice");
    f(2, 's', iface); f(3, 's', member);
    if (!dest.empty()) f(6, 's', dest);
    if (!sig.empty()) f(8, 'g', sig);
    uint32_t fl = (uint32_t)h.size() - 16; memcpy(&h[12], &fl, 4);
    pad(h, 8);
    return h + body;
}
static int fuzz(unsigned seed, int rounds) {
    g_fuzz = true; g_r.seed(seed); bus_init();
    alarm(45);   // a handler that never returns is a failure too
    const char* ifs[] = {"org.freedesktop.DBus", "org.freedesktop.Notifications", "org.freedesktop.systemd1.Manager",
        "org.freedesktop.login1.Manager", "org.freedesktop.DBus.Properties", "org.freedesktop.DBus.Peer", "a.b"};
    const char* mem[] = {"Hello", "RequestName", "ReleaseName", "GetNameOwner", "NameHasOwner", "ListNames", "AddMatch",
        "RemoveMatch", "Notify", "GetCapabilities", "ListUnits", "GetUnit", "Get", "GetAll", "ListSessions",
        "GetConnectionCredentials", "StartServiceByName", "GetUnitFileState", "x"};
    const char* dst[] = {"", "org.freedesktop.DBus", "org.freedesktop.Notifications", ":1.1", ":1.2", "a.b.c", "org.freedesktop.systemd1"};
    int next = 10; long bytes = 0;
    for (int r = 0; r < rounds; r++) {
        if (g_peers.size() < 6 || !rnd(200)) {
            int sd = next++; g_peers[sd]; bus_connect(sd);
            static const char good[] = "\0AUTH EXTERNAL 31\r\nBEGIN\r\n", odd[] = "\0BEGIN\r\nAUTH\r\n";
            if (rnd(8)) bus_data(sd, (const unsigned char*)good, (int)sizeof(good) - 1);
            else bus_data(sd, (const unsigned char*)odd, (int)(1 + rnd(sizeof(odd) - 1)));
            if (g_peers[sd].dropped) { g_peers.erase(sd); continue; }
        }
        auto it = g_peers.begin(); std::advance(it, rnd((unsigned)g_peers.size()));
        std::string body;
        for (unsigned k = rnd(4); k--;) { if (rnd(3)) str(body, rnd(2) ? "a.b.c" : std::string(rnd(300), 'k')); else { pad(body, 4); le(body, rnd(9)); } }
        std::string m = call((uint8_t)(rnd(6) ? 1 : rnd(6)), dst[rnd(7)], ifs[rnd(7)], mem[rnd(19)], "s", body);
        if (rnd(2)) for (unsigned k = 1 + rnd(4); k--;) {       // break it: lengths first
            if (rnd(2)) { uint32_t v = rnd(3) ? 0xffffffffu - rnd(64) : 0x7ffffff0u + rnd(32); memcpy(&m[4 * rnd((unsigned)m.size() / 4)], &v, 4); }
            else m[rnd((unsigned)m.size())] = (char)rnd(256);
        }
        if (!rnd(20)) m.resize(rnd((unsigned)m.size()) + 1);
        if (!rnd(300)) m += std::string(40000, 'z');
        for (size_t o = 0; o < m.size() && !it->second.dropped;) {
            size_t n = std::min(m.size() - o, (size_t)(1 + rnd(rnd(3) ? 5000 : 7)));
            // an exact heap copy, so a read past the end is caught
            std::vector<unsigned char> x(m.begin() + (long)o, m.begin() + (long)(o + n));
            bus_data(it->first, x.data(), (int)n); o += n; bytes += (long)n;
        }
        for (auto i = g_peers.begin(); i != g_peers.end();) {
            if (rnd(3)) i->second.out.clear();
            if (!rnd(400)) i->second.closed = true;
            if (i->second.dropped) i = g_peers.erase(i); else ++i;
        }
        if (bus_clients() > 32 || bus_names() > 64) { printf("FAIL table\n"); return 1; }
    }
    printf("fuzz PASS seed=%u rounds=%d bytes=%ld clients=%d names=%d\n", seed, rounds, bytes, bus_clients(), bus_names());
    return 0;
}
int main(int c, char** v) {
    if (c == 4 && !strcmp(v[1], "--fuzz")) return fuzz((unsigned)atoi(v[2]), atoi(v[3]));
    if (c != 2) { fprintf(stderr, "usage: dbus-host SOCKET | --fuzz SEED ROUNDS\n"); return 2; }
    return serve(v[1]);
}
