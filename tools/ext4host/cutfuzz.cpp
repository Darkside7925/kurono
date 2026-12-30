// cutfuzz - power cuts against the real ext4 driver, thousands per minute.
//
//   cutfuzz SEED      env: MB=64 OPS=400 CASES=400 JOBS=8 TEAR=0 JBLK=1024 IMG= ONLY= KEEP=
//
// One run formats a volume in memory, drives Ext4Vol with a random workload and records every
// device write and flush. Then it builds CASES states a disk could be in after a power cut: all
// writes before the last flush, plus a random part of the ones after it (4 KiB units, TEAR=1:
// 512 byte sectors). Every state is judged twice:
//   linux   e2fsck -fp may replay the journal, finish orphans and recount totals, nothing else
//   kurono  the driver mounts the raw state itself: read-write, then e2fsck -fn must be clean
// and both ways everything a finished sync covered must be back byte for byte. A second cut inside
// kurono's own recovery gets the same treatment.
#include "../../src/linux/ext4.h"
#include "../../src/fs/ext4_mkfs.h"
#include "../../src/third_party/lwext4_port/lwext4_port.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

extern int g_host_quiet;
extern uint64_t g_host_skew_us;
using std::string;

static int envi(const char* k, int d) { const char* v = getenv(k); return v && *v ? atoi(v) : d; }

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t x) : s(x * 0x9E3779B97F4A7C15ull + 0x1234567) { next(); next(); }
    uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s * 0x2545F4914F6CDD1Dull; }
    uint32_t below(uint32_t n) { return n ? (uint32_t)((next() >> 16) % n) : 0; }
    bool pct(uint32_t p) { return below(100) < p; }
};

// the device: memory plus a log of what was asked of it
struct Ent { uint64_t off; uint32_t len; uint8_t* d; };   // len 0 = flush
static uint32_t g_flt_r = 0, g_flt_w = 0, g_nflt = 0;
extern uint32_t g_host_oom, g_host_oomed;
static Rng* g_frng;
struct Pause {   // no faults while the harness itself looks
    uint32_t r, w, m;
    Pause() : r(g_flt_r), w(g_flt_w), m(g_host_oom) { g_flt_r = g_flt_w = g_host_oom = 0; }
    ~Pause() { g_flt_r = r; g_flt_w = w; g_host_oom = m; }
};
struct Dev {
    uint8_t* mem; uint64_t bytes;
    bool rec;
    std::vector<Ent> log;
    uint64_t oob;
};
static int d_read(uint64_t off, uint32_t len, void* buf, void* c) {
    Dev* d = (Dev*)c;
    if (off + len > d->bytes) { d->oob++; return -1; }
    if (g_flt_r && g_frng->below(1000000) < g_flt_r) { g_nflt++; return -1; }
    memcpy(buf, d->mem + off, len);
    return 0;
}
static int d_write(uint64_t off, uint32_t len, const void* buf, void* c) {
    Dev* d = (Dev*)c;
    if (off + len > d->bytes) { d->oob++; return -1; }
    if (g_flt_w && g_frng->below(1000000) < g_flt_w) { g_nflt++; return -1; }
    memcpy(d->mem + off, buf, len);
    if (d->rec) {
        uint8_t* p = (uint8_t*)malloc(len);
        memcpy(p, buf, len);
        d->log.push_back({off, len, p});
    }
    return 0;
}
static bool d_flush(void* c) { Dev* d = (Dev*)c; if (d->rec) d->log.push_back({0, 0, nullptr}); return true; }

static Ext4Vol* mount(Dev* d, int* err, uint32_t fl = E4V_JOURNAL | E4V_KURONO_OWNED) {
    static uint32_t id = 100;
    Ext4DevOps o{};
    o.read = d_read; o.write = d_write; o.flush = d_flush; o.ctx = d; o.dev_id = ++id;
    return Ext4Vol::Mount(o, fl, err);
}

// the model
struct Node { char t; std::shared_ptr<string> d; };        // 'f' 'd' 'l'
typedef std::map<string, Node> Tree;
struct Op { size_t pos; std::vector<string> p; };          // the log length when it began, its paths
struct SyncPt { size_t pos; size_t op; std::shared_ptr<Tree> t; };
static Tree T;
static std::vector<Op> OPS;
static std::vector<SyncPt> SY;
static std::map<string, std::vector<std::pair<size_t, std::shared_ptr<string>>>> ATOM;  // whole versions of /at files
static std::map<string, std::set<uint32_t>> IDS;           // the file ids a path may hold cells of
static Dev D;
static int g_live_bad = 0;
static Ext4Vol* V;
static uint32_t g_id = 1;
// FAULT=r|w|m: single failures of a read, a write or an allocation, RATE per million. an operation
// that says it failed leaves its paths unknown; one that says it worked is held to it.
static char g_fault = 0;
static std::set<string> UNSURE;
static void unsure() { for (auto& p : OPS.back().p) UNSURE.insert(p); }
static void livebad(const char* f, ...) {
    if (g_fault) { unsure(); return; }
    va_list a; va_start(a, f); vprintf(f, a); va_end(a);
    g_live_bad++;
}

// file bytes are 16-byte cells: magic, file id, version, position. a cell of another file in a
// recovered file is somebody else's old data.
static void cells(string& s, size_t off, size_t len, uint32_t id, uint32_t ver) {
    if (s.size() < off + len) s.resize(off + len, 0);
    for (size_t o = off; o + 16 <= off + len; o += 16) {
        uint32_t c[4] = {0xCE11CE11u, id, ver, (uint32_t)(o / 16)};
        memcpy(&s[o], c, 16);
    }
}
static void begin(std::vector<string> p) { OPS.push_back({D.log.size(), std::move(p)}); }
static bool rd_all(Ext4Vol* v, const string& p, string& out) {
    Ext4Inode in;
    if (v->Stat(p.c_str(), &in) != 0) return false;
    uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    out.assign(sz, 0);
    if (!sz) return true;
    int fd = v->Open(p.c_str(), 1);
    if (fd < 0) return false;
    uint64_t at = 0;
    while (at < sz) {
        int r = v->PReadFd(fd, at, &out[at], (uint32_t)(sz - at > (1u << 20) ? (1u << 20) : sz - at));
        if (r <= 0) break;
        at += (uint64_t)r;
    }
    v->Close(fd);
    return at == sz;
}
// an operation failed part way (no space): take what the driver says the file is now
static void resync(const string& p) {
    Pause q;
    if (g_fault) unsure();
    string s;
    if (rd_all(V, p, s)) T[p] = Node{'f', std::make_shared<string>(s)};
    else T.erase(p);
}
static string parent(const string& p) { size_t i = p.rfind('/'); return i == 0 ? "/" : p.substr(0, i); }
static bool under(const string& p, const string& d) { return p.size() > d.size() && p.compare(0, d.size(), d) == 0 && p[d.size()] == '/'; }

struct Held { int fd; std::shared_ptr<string> d; uint32_t id; };
static std::vector<Held> HELD;     // unlinked but open
static string pick(Rng& r, char t, const char* pre = nullptr) {
    std::vector<const string*> c;
    for (auto& k : T) if (k.second.t == t && (!pre || k.first.compare(0, strlen(pre), pre) == 0)) c.push_back(&k.first);
    return c.empty() ? string() : *c[r.below((uint32_t)c.size())];
}
static string newname(Rng& r) {
    string d = pick(r, 'd');
    char b[80];
    static uint32_t n = 0;
    n++;
    if (r.pct(15)) snprintf(b, sizeof b, "/a_rather_long_name_to_fill_directory_blocks_quickly_%u", n);
    else snprintf(b, sizeof b, "/n%u", n);
    if (d.size() > 120) d = "/w";
    return d + b;
}
static bool wr(int fd, uint64_t pos, const string& s, size_t off, size_t len) {
    while (len) {
        uint32_t k = len > (1u << 20) ? (1u << 20) : (uint32_t)len;
        int w = V->WriteFd(fd, 0, false, pos, s.data() + off, k);
        if (w <= 0) return false;
        pos += (uint64_t)w; off += (size_t)w; len -= (size_t)w;
    }
    return true;
}
static void do_sync(Rng& r) {
    if (V->Sync() != 0) { livebad("LIVE sync failed\n"); return; }
    (void)r;
    SY.push_back({D.log.size(), OPS.size(), std::make_shared<Tree>(T)});
}
// logs: files under /ap that stay open and grow by small pieces, so a cut meets preallocated blocks
struct App { int fd; string p; uint32_t id; };
static std::vector<App> APP;
static void app_op(Rng& r) {
    static uint32_t n = 0;
    if (APP.size() < 5 && (APP.empty() || r.pct(10))) {
        string p = "/ap/log" + std::to_string(n++); uint32_t id = g_id++;
        begin({p}); IDS[p].insert(id);
        if (V->CreateFile(p.c_str(), 0644) != 0) return;
        T[p] = Node{'f', std::make_shared<string>()};
        int fd = V->Open(p.c_str(), 3);
        if (fd < 0) { livebad("LIVE open %s\n", p.c_str()); return; }
        APP.push_back({fd, p, id});
        return;
    }
    size_t i = r.below((uint32_t)APP.size());
    App a = APP[i];
    begin({a.p});
    auto s = std::make_shared<string>(*T[a.p].d);
    uint32_t k = r.below(100);
    if (k < 70) {
        for (int j = (int)r.below(12) + 1; j > 0; j--) {
            size_t off = s->size(), len = 16 * (1 + r.below(r.pct(20) ? 1200 : 60));
            cells(*s, off, len, a.id, 1);
            if (!wr(a.fd, off, *s, off, len)) { resync(a.p); return; }
        }
        T[a.p].d = s;
        if (r.pct(25)) { if (V->Fsync(a.fd) != 0) { livebad("LIVE fsync\n"); return; } SY.push_back({D.log.size(), OPS.size(), std::make_shared<Tree>(T)}); }
    } else if (k < 80) {                                               // into or past the window
        size_t off = 16 * r.below((uint32_t)(s->size() / 16 + 6000)), len = 16 * (1 + r.below(900));
        cells(*s, off, len, a.id, 2);
        if (!wr(a.fd, off, *s, off, len)) { resync(a.p); return; }
        T[a.p].d = s;
    } else if (k < 90) {
        size_t z = 16 * r.below((uint32_t)(s->size() / 16 + 300));
        if (V->FtruncateFd(a.fd, z) == 0) { s->resize(z, 0); T[a.p].d = s; } else resync(a.p);
    } else if (k < 95 || APP.size() < 3) V->SetMeta(a.p.c_str(), 0600, 1, 1, 5, 6);
    else { V->Close(a.fd); APP.erase(APP.begin() + (long)i); }
}
static void one_op(Rng& r) {
    if (r.pct(25)) { app_op(r); return; }
    uint32_t k = r.below(100);
    if (r.pct(20)) g_host_skew_us += r.below(700000);
    if (r.pct(10)) V->JournalTick();
    if (k < 22) {                                                      // a small new file in one call
        string p = newname(r); uint32_t id = g_id++;
        auto s = std::make_shared<string>(); cells(*s, 0, 16 * (1 + r.below(r.pct(30) ? 3000 : 200)), id, 1);
        begin({p}); IDS[p].insert(id);
        int w = V->WriteFile(p.c_str(), s->data(), (uint32_t)s->size());
        if (w == (int)s->size()) T[p] = Node{'f', s}; else resync(p);
    } else if (k < 36) {                                               // append / overwrite / sparse, by fd
        string p = pick(r, 'f', "/w");
        if (p.empty()) return;
        begin({p});
        auto s = std::make_shared<string>(*T[p].d);
        uint32_t id = 0;
        if (s->size() >= 16) memcpy(&id, s->data() + 4, 4);
        if (!id) id = g_id++;
        IDS[p].insert(id);
        size_t off = r.pct(50) ? s->size() : 16 * r.below((uint32_t)(s->size() / 16 + (r.pct(20) ? 20000 : 1)));
        size_t len = 16 * (1 + r.below(r.pct(10) ? 60000 : 1500));
        int fd = V->Open(p.c_str(), 3);
        if (fd < 0) { livebad("LIVE open %s rc=%d\n", p.c_str(), fd); return; }
        cells(*s, off, len, id, 2 + r.below(1000));
        bool ok = wr(fd, off, *s, off, len);
        if (ok) T[p].d = s;
        if (r.pct(30)) { if (V->Fsync(fd) != 0) livebad("LIVE fsync\n"); else if (ok) SY.push_back({D.log.size(), OPS.size(), std::make_shared<Tree>(T)}); }
        V->Close(fd);
        if (!ok) resync(p);
    } else if (k < 46) {                                               // unlink
        string p = pick(r, r.pct(85) ? 'f' : 'l', "/w");
        if (p.empty()) return;
        begin({p});
        int fd = -1;
        if (T[p].t == 'f' && HELD.size() < 12 && r.pct(35)) fd = V->Open(p.c_str(), 3);   // stays open: an orphan
        if (V->Unlink(p.c_str()) != 0) { livebad("LIVE unlink %s\n", p.c_str()); }
        if (fd >= 0) HELD.push_back({fd, T[p].d, 0});
        T.erase(p);
    } else if (k < 50) {                                               // use or close an orphan
        if (HELD.empty()) return;
        uint32_t i = r.below((uint32_t)HELD.size());
        begin({});
        if (r.pct(40)) {
            string s; cells(s, 0, 16 * (1 + r.below(4000)), 0x7FFFFFFF, 1);
            wr(HELD[i].fd, 16 * r.below(9000), s, 0, s.size());
            if (r.pct(30)) V->FtruncateFd(HELD[i].fd, 16 * r.below(3000));
        } else { V->Close(HELD[i].fd); HELD.erase(HELD.begin() + i); }
    } else if (k < 58) {                                               // truncate either way
        string p = pick(r, 'f', "/w");
        if (p.empty()) return;
        begin({p});
        auto s = std::make_shared<string>(*T[p].d);
        size_t n = 16 * r.below((uint32_t)(s->size() / 16 * (r.pct(30) ? 3 : 1) + 1));
        int rc = V->Truncate(p.c_str(), n);
        if (rc == 0) { s->resize(n, 0); T[p].d = s; } else resync(p);
    } else if (k < 68) {                                               // rename a file, maybe over another
        string p = pick(r, 'f', "/w"), q = r.pct(40) ? pick(r, 'f', "/w") : newname(r);
        if (p.empty() || q.empty() || p == q) return;
        begin({p, q});
        int rc;
        if (!T.count(q) && r.pct(30)) {   // the same by hand: a second name, then the first one goes
            rc = V->Link(p.c_str(), q.c_str());
            if (rc == 0 && V->Link(p.c_str(), q.c_str()) != -17) livebad("LIVE link over a name\n");
            if (rc == 0 && (rc = V->Unlink(p.c_str())) != 0) { livebad("LIVE unlink after link rc=%d\n", rc); unsure(); return; }
        } else rc = V->Rename(p.c_str(), q.c_str());
        if (rc == 0) { T[q] = T[p]; T.erase(p); IDS[q].insert(IDS[p].begin(), IDS[p].end()); }
        else if (rc != -28 || g_fault) { livebad("LIVE rename rc=%d\n", rc); }
    } else if (k < 74) {                                               // save:
        char b[32]; snprintf(b, sizeof b, "/at/s%u", r.below(4));
        string p = b, tmp = p + ".tmp"; uint32_t id = g_id++;
        begin({p, tmp});
        auto s = std::make_shared<string>(); cells(*s, 0, 16 * (1 + r.below(1500)), id, 1);
        IDS[p].insert(id); IDS[tmp].insert(id);
        if (V->CreateFile(tmp.c_str(), 0644) != 0) { resync(tmp); return; }
        int fd = V->Open(tmp.c_str(), 3);
        bool ok = fd >= 0 && wr(fd, 0, *s, 0, s->size());
        if (fd >= 0) { if (ok && V->Fsync(fd) != 0) { livebad("LIVE fsync\n"); ok = false; } V->Close(fd); }
        if (ok) {
            size_t at = D.log.size();
            if (V->Rename(tmp.c_str(), p.c_str()) == 0) { T[p] = Node{'f', s}; T.erase(tmp); ATOM[p].push_back({at, s}); return; }
        }
        if (g_fault) unsure();
        V->Unlink(tmp.c_str()); T.erase(tmp);
    } else if (k < 80) {
        string p = newname(r);
        begin({p});
        int rc = V->Mkdir(p.c_str(), 0755);
        if (rc == 0) T[p] = Node{'d', nullptr}; else if (rc != -28 || g_fault) { livebad("LIVE mkdir rc=%d\n", rc); }
    } else if (k < 84) {                                               // rmdir / rm -r
        string p = pick(r, 'd', "/w/");
        if (p.empty()) return;
        begin({p});
        std::vector<string> in;
        for (auto& x : T) if (under(x.first, p)) in.push_back(x.first);
        for (size_t i = in.size(); i-- > 0;) {
            int rc = T[in[i]].t == 'd' ? V->Rmdir(in[i].c_str()) : V->Unlink(in[i].c_str());
            if (rc != 0) { livebad("LIVE rm -r %s rc=%d\n", in[i].c_str(), rc); }
            T.erase(in[i]);
        }
        if (V->Rmdir(p.c_str()) != 0) { livebad("LIVE rmdir %s\n", p.c_str()); }
        T.erase(p);
    } else if (k < 88) {                                               // move a directory
        string p = pick(r, 'd', "/w/"), q = newname(r);
        if (p.empty() || q == p || under(q, p)) return;
        begin({p, q});
        int rc = V->Rename(p.c_str(), q.c_str());
        if (rc != 0) { if (rc != -28 || g_fault) { livebad("LIVE rename dir rc=%d\n", rc); } return; }
        Tree n;
        for (auto& x : T) {
            if (x.first == p || under(x.first, p)) {
                string to = q + x.first.substr(p.size());
                n[to] = x.second; IDS[to].insert(IDS[x.first].begin(), IDS[x.first].end());
            } else n[x.first] = x.second;
        }
        T.swap(n);
    } else if (k < 92) {
        string p = newname(r), t = string(r.pct(50) ? 20 : 300, 'x');
        begin({p});
        if (V->Symlink(t.c_str(), p.c_str()) == 0) T[p] = Node{'l', std::make_shared<string>(t)}; else if (g_fault) unsure();
    } else if (k < 95) {
        string p = pick(r, 'f', "/w");
        if (p.empty()) return;
        begin({p});
        V->SetMeta(p.c_str(), 0600, 1000, 1000, 5, 6);
    } else { begin({}); do_sync(r); }
}

static bool isunsure(const string& p) {
    if (UNSURE.count(p)) return true;
    for (auto& q : UNSURE) if (under(p, q)) return true;
    return false;
}
static bool touched(const string& p, size_t from, size_t cut) {
    if (g_fault && isunsure(p)) return true;
    for (size_t i = from; i < OPS.size() && OPS[i].pos <= cut; i++)
        for (auto& q : OPS[i].p) if (q == p || under(p, q)) return true;
    return false;
}
static void walk(Ext4Vol* v, const string& d, Tree& out, std::vector<string>& bad, int depth = 0) {
    if (depth > 40) return;
    static Ext4DirInfo buf[64];
    std::vector<Ext4DirInfo> all;
    for (uint32_t st = 0;;) {
        int n = v->ListDir(d.c_str(), buf, 64, st);
        if (n < 0) { bad.push_back("LIST " + d); return; }
        for (int i = 0; i < n; i++) all.push_back(buf[i]);
        if (n < 64) break;
        st += (uint32_t)n;
    }
    for (auto& e : all) {
        if (!strcmp(e.name, ".") || !strcmp(e.name, "..") || !strcmp(e.name, "lost+found")) continue;
        string p = (d == "/" ? "" : d) + "/" + e.name;
        if ((e.mode & 0xF000) == 0x4000) { out[p] = Node{'d', nullptr}; walk(v, p, out, bad, depth + 1); }
        else if ((e.mode & 0xF000) == 0xA000) {
            char t[1024]; int n = v->ReadLink(p.c_str(), t, sizeof t);
            out[p] = Node{'l', std::make_shared<string>(n > 0 ? string(t, (size_t)n) : "?")};
        } else {
            auto s = std::make_shared<string>();
            if (!rd_all(v, p, *s)) bad.push_back("READ " + p);
            out[p] = Node{'f', s};
        }
    }
}
// what a sync promised before the cut has to be there; what changed after it has to be explainable
static void verify(Ext4Vol* v, size_t cut, std::vector<string>& bad) {
    const SyncPt* s = nullptr;
    for (auto& x : SY) if (x.pos <= cut) s = &x;
    if (!s) return;
    Tree g;
    walk(v, "/", g, bad);
    for (auto& x : *s->t) {
        if (touched(x.first, s->op, cut)) continue;
        auto i = g.find(x.first);
        if (i == g.end()) { bad.push_back("LOST " + x.first); continue; }
        if (i->second.t != x.second.t) { bad.push_back("TYPE " + x.first); continue; }
        if (x.second.t != 'd' && *i->second.d != *x.second.d)
            bad.push_back("CONTENT " + x.first + " " + std::to_string(i->second.d->size()) + "/" + std::to_string(x.second.d->size()));
    }
    for (auto& x : g) {
        if (x.first.compare(0, 3, "/s_") == 0 || x.first.compare(0, 3, "/lx") == 0) continue;   // more_work, linux's own files
        if (!touched(x.first, s->op, cut)) { if (!s->t->count(x.first)) bad.push_back("BACK " + x.first); continue; }
        if (x.second.t != 'f' || x.first.compare(0, 3, "/s_") == 0) continue;
        const string& c = *x.second.d;
        auto& ids = IDS[x.first];
        for (size_t o = 0; o + 16 <= c.size(); o += 16) {
            uint32_t w[4]; memcpy(w, &c[o], 16);
            if (!(w[0] | w[1] | w[2] | w[3])) continue;
            if (w[0] != 0xCE11CE11u || !ids.count(w[1])) { bad.push_back("STALE " + x.first + " at " + std::to_string(o)); break; }
        }
    }
    for (auto& a : ATOM) {
        if (isunsure(a.first)) continue;
        //                                            // the save pattern: old or new, never a mix
        auto was = s->t->find(a.first);
        auto now = g.find(a.first);
        if (now == g.end()) { if (was != s->t->end()) bad.push_back("SAVE gone " + a.first); continue; }
        bool ok = was != s->t->end() && *was->second.d == *now->second.d;
        for (auto& ver : a.second) if (ver.first <= cut && *ver.second == *now->second.d) ok = true;
        if (!ok) bad.push_back("SAVE mixed " + a.first);
    }
}

static string sh(const string& c, int* rc) {
    string o; char b[512];
    FILE* f = popen((c + " 2>&1").c_str(), "r");
    while (f && fgets(b, sizeof b, f)) o += b;
    int s = f ? pclose(f) : -1;
    *rc = WIFEXITED(s) ? WEXITSTATUS(s) : 99;
    return o;
}
static void dump(const uint8_t* m, uint64_t n, const string& f) {
    int fd = open(f.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    static uint8_t z[65536];
    for (uint64_t o = 0; o < n; o += sizeof z) if (memcmp(m + o, z, sizeof z)) { if (pwrite(fd, m + o, sizeof z, (off_t)o) < 0) break; }
    if (ftruncate(fd, (off_t)n) != 0) {}
    close(fd);
}
static void load(uint8_t* m, uint64_t n, const string& f) {
    int fd = open(f.c_str(), O_RDONLY);
    if (pread(fd, m, n, 0) != (ssize_t)n) {}
    close(fd);
}
// the disk after a cut at log position `cut`
static void build(uint8_t* m, const std::vector<Ent>& log, size_t cut, Rng& r, bool tear, int keep) {
    size_t f = 0;
    for (size_t i = 0; i < cut; i++) if (!log[i].len) f = i + 1;
    for (size_t i = 0; i < f; i++) if (log[i].len) memcpy(m + log[i].off, log[i].d, log[i].len);
    const uint64_t u = tear ? 512 : 4096;
    for (size_t i = f; i < cut; i++) {
        uint64_t a = log[i].off, e = a + log[i].len;
        while (a < e) {
            uint64_t b = (a / u + 1) * u; if (b > e) b = e;
            if ((int)r.below(100) < keep) memcpy(m + a, log[i].d + (a - log[i].off), b - a);
            a = b;
        }
    }
}
static size_t pickcut(const std::vector<Ent>& log, size_t lo, Rng& r) {
    size_t n = log.size() - lo, c = lo + r.below((uint32_t)n + 1);
    if (r.pct(50)) {   // near a flush, where the order matters
        while (c < log.size() && log[c].len) c++;
        int d = (int)r.below(8) - 5;
        if ((int64_t)c + d >= (int64_t)lo) c = (size_t)((int64_t)c + d);
        if (c > log.size()) c = log.size();
    }
    return c;
}
static string join(const char* leg, const std::vector<string>& b) {
    string o;
    for (size_t i = 0; i < b.size() && i < 4; i++) o += string(" ") + leg + ":" + b[i];
    if (b.size() > 4) o += " (+" + std::to_string(b.size() - 4) + ")";
    return o;
}
static string lines(const string& s, int max = 3) {
    string o; int n = 0; size_t i = 0;
    while (i < s.size() && n < max) {
        size_t e = s.find('\n', i); if (e == string::npos) e = s.size();
        string l = s.substr(i, e - i); i = e + 1;
        if (l.empty() || l.find("Pass ") == 0 || l.find("e2fsck 1.") == 0 || l.find("blocks") != string::npos && l.find("files") != string::npos) continue;
        o += "[" + l + "] "; n++;
    }
    return o;
}
// what e2fsck may say after a cut without it being damage
static string preen_bad(const string& s) {
    string o; size_t i = 0;
    static const char* ok[] = {"recovering journal", "Clearing orphaned inode", "Truncating orphaned inode", "Free blocks count wrong (", "Free inodes count wrong (",
                               "non-contiguous)", "could be shorter", "Setting free", "Reading journal", "was not cleanly unmounted"};
    while (i < s.size()) {
        size_t e = s.find('\n', i); if (e == string::npos) e = s.size();
        string l = s.substr(i, e - i); i = e + 1;
        bool k = l.empty();
        for (auto w : ok) if (l.find(w) != string::npos) k = true;
        if (!k) o += "[" + l + "] ";
    }
    return o;
}
static void more_work(Ext4Vol* v, std::vector<string>& bad) {   // the recovered volume has to be usable
    string s; cells(s, 0, 40000, 9, 9);
    for (int i = 0; i < 12; i++) {
        string p = "/s_" + std::to_string(i);
        int w = v->WriteFile(p.c_str(), s.data(), 16u * (1u + (uint32_t)i * 200u));
        if (w <= 0) { if (w != -28 && w != -1) bad.push_back("WRITE after recovery rc=" + std::to_string(w)); break; }
    }
    for (int i = 0; i < 12; i += 2) v->Unlink(("/s_" + std::to_string(i)).c_str());
}

// one case in a forked child: prints one line when something is wrong, bit mask of what happened
static int run_case(int ci, uint64_t seed, const uint8_t* base, size_t lo, bool tear, bool keepimg) {
    Rng r(seed * 1000003ull + (uint64_t)ci);
    static const int kp[] = {0, 10, 50, 50, 90, 100};
    size_t cut = pickcut(D.log, lo, r);
    int keep = kp[r.below(6)];
    uint64_t N = D.bytes;
    uint8_t* m = (uint8_t*)malloc(N);
    memcpy(m, base, N);
    build(m, D.log, cut, r, tear, keep);
    string f = "/dev/shm/cutfuzz." + std::to_string(getpid()) + ".img", out;
    if (keepimg) dump(m, N, "/dev/shm/cutfuzz.case" + std::to_string(ci) + ".img");
    int rc, err = 0, flags = 0;
    // linux's way
    dump(m, N, f);
    string o = sh("e2fsck -fp " + f, &rc), pb = preen_bad(o);
    if (o.find("recovering journal") != string::npos) flags |= 1;
    if (o.find("orphaned inode") != string::npos) flags |= 2;
    const char* torn = "Superblock checksum does not match";   // half of an in-place superblock write
    if (tear && o.find(torn) != string::npos) flags |= 8;
    else if (rc > 1 || !pb.empty()) out += " LINUX-FSCK rc=" + std::to_string(rc) + " " + lines(pb.empty() ? o : pb);
    else {
        uint8_t* m2 = (uint8_t*)malloc(N); load(m2, N, f);
        Dev d{m2, N, false, {}, 0};
        Ext4Vol* v = mount(&d, &err);
        std::vector<string> bad;
        if (!v || v->IsReadOnly()) out += " LINUX-NOMOUNT err=" + std::to_string(err);
        else { verify(v, cut, bad); out += join("LINUX", bad); }
        if (v) v->Unmount(true);
        free(m2);
    }
    // kurono's own way, recording its writes for the second cut
    uint8_t* raw = (uint8_t*)malloc(N); memcpy(raw, m, N);
    Dev d{m, N, true, {}, 0};
    uint64_t st0[3], st1[3];
    LwExt4::Stats(st0);
    Ext4Vol* v = mount(&d, &err);
    LwExt4::Stats(st1);
    if (st1[1] != st0[1]) flags |= 16;
    std::vector<string> bad;
    if (!v) out += " KURONO-NOMOUNT err=" + std::to_string(err);
    else if (v->IsReadOnly()) { out += " KURONO-READONLY"; v->Unmount(true); }
    else {
        size_t mnt = d.log.size();
        verify(v, cut, bad);
        more_work(v, bad);
        v->Sync();
        out += join("KURONO", bad); bad.clear();
        v->Unmount(true);
        dump(m, N, f);
        o = sh("e2fsck -fn " + f, &rc);
        if (rc) out += " KURONO-FSCK rc=" + std::to_string(rc) + " " + lines(o);
        // the second cut, mostly inside the recovery itself
        size_t c2 = r.pct(75) && mnt ? r.below((uint32_t)mnt + 1) : pickcut(d.log, 0, r);
        build(raw, d.log, c2, r, tear, kp[r.below(6)]);
        if (keepimg) dump(raw, N, "/dev/shm/cutfuzz.case" + std::to_string(ci) + ".2nd.img");
        dump(raw, N, f);
        o = sh("e2fsck -fp " + f, &rc); pb = preen_bad(o);
        if (tear && o.find(torn) != string::npos) flags |= 8;
        else if (rc > 1 || !pb.empty()) out += " 2ND-LINUX-FSCK rc=" + std::to_string(rc) + " " + lines(pb.empty() ? o : pb);
        Dev d2{raw, N, false, {}, 0};
        v = mount(&d2, &err);
        if (!v) out += " 2ND-NOMOUNT err=" + std::to_string(err);
        else if (v->IsReadOnly()) { out += " 2ND-READONLY"; v->Unmount(true); }
        else {
            verify(v, cut, bad); out += join("2ND", bad);
            v->Unmount(true);
            dump(raw, N, f);
            o = sh("e2fsck -fn " + f, &rc);
            if (rc) out += " 2ND-FSCK rc=" + std::to_string(rc) + " " + lines(o);
        }
    }
    unlink(f.c_str());
    if (!out.empty()) {
        char h[96]; snprintf(h, sizeof h, "case %d cut %zu/%zu keep %d%%:", ci, cut, D.log.size(), keep);
        fprintf(stderr, "%s%s\n", h, out.c_str());
        flags |= 4;
    }
    return flags;
}

int main(int argc, char** argv) {
    uint64_t seed = argc > 1 ? strtoull(argv[1], nullptr, 0) : 1;
    int mb = envi("MB", 64), nops = envi("OPS", 400), cases = envi("CASES", 400), jobs = envi("JOBS", 8);
    int only = envi("ONLY", -1);
    const bool tear = envi("TEAR", 0) != 0;
    g_host_quiet = envi("VERBOSE", 0) ? 0 : 1;
    D.bytes = (uint64_t)mb << 20;
    D.mem = (uint8_t*)calloc(1, D.bytes);
    int err = 0;
    if (const char* img = getenv("IMG")) {
        // a volume linux used (its files are under /lx), maybe with a live log: kurono's replay has
        // to give the same tree as e2fsck's
        load(D.mem, D.bytes, img);
        Tree a, b; std::vector<string> e;
        Dev x{(uint8_t*)malloc(D.bytes), D.bytes, false, {}, 0}, y{(uint8_t*)malloc(D.bytes), D.bytes, false, {}, 0};
        memcpy(x.mem, D.mem, D.bytes);
        string c = string(img) + ".fsck"; int rc;
        sh("cp --sparse=always " + string(img) + " " + c + " && e2fsck -fy " + c, &rc);
        load(y.mem, D.bytes, c); unlink(c.c_str());
        uint64_t s0[3], s1[3]; LwExt4::Stats(s0);
        Ext4Vol* v = mount(&x, &err);
        LwExt4::Stats(s1);
        if (!v || v->IsReadOnly()) { printf("CUTFUZZ: FAIL the linux volume did not mount read-write err=%d\n", err); return 2; }
        walk(v, "/", a, e); v->Unmount(true);
        v = mount(&y, &err); if (v) { walk(v, "/", b, e); v->Unmount(true); }
        size_t diff = 0;
        for (auto& k : b) { auto q = a.find(k.first); if (q == a.end() || q->second.t != k.second.t || (k.second.t != 'd' && *q->second.d != *k.second.d)) diff++; }
        if (diff || a.size() != b.size() || !e.empty()) { printf("CUTFUZZ: FAIL kurono's replay differs from e2fsck's: %zu of %zu names (%zu read errors)\n", diff, b.size(), e.size()); return 2; }
        if (!b.empty()) printf("linux volume: %zu names, log replayed %llu, the same tree as after e2fsck\n", b.size(), (unsigned long long)(s1[1] - s0[1]));
        free(x.mem); free(y.mem);
    }
    else {
        Ext4DevOps o{}; o.read = d_read; o.write = d_write; o.flush = d_flush; o.ctx = &D; o.dev_id = 99;
        Ext4MkfsOpts mo; memset(&mo, 0, sizeof mo);
        mo.label = "cutfuzz"; mo.journal = true; mo.journal_blocks = (uint32_t)envi("JBLK", 1024);
        for (int i = 0; i < 16; i++) mo.uuid[i] = (uint8_t)(i * 7 + 1);
        int rc = Ext4Mkfs::Format(o, D.bytes, mo, nullptr, nullptr);
        if (rc) { printf("CUTFUZZ: FAIL format rc=%d\n", rc); return 2; }
    }
    uint8_t* base = (uint8_t*)malloc(D.bytes);
    memcpy(base, D.mem, D.bytes);
    D.rec = true;
    V = mount(&D, &err);
    if (!V || V->IsReadOnly()) { printf("CUTFUZZ: FAIL first mount err=%d\n", err); return 2; }
    Rng r(seed);
    for (const char* d : {"/w", "/at", "/ap"}) { V->Mkdir(d, 0755); T[d] = Node{'d', nullptr}; }
    do_sync(r);
    size_t lo = D.log.size();
    Rng fr(seed + 77); g_frng = &fr;
    if (const char* fm = getenv("FAULT")) if (*fm) {
        g_fault = *fm;
        uint32_t rate = (uint32_t)envi("RATE", g_fault == 'w' ? 300 : g_fault == 'r' ? 60000 : 4000);
        (g_fault == 'r' ? g_flt_r : g_fault == 'w' ? g_flt_w : g_host_oom) = rate;
    }
    for (int i = 0; i < nops && !V->IsReadOnly(); i++) one_op(r);
    if (V->IsReadOnly()) {
        // the operation that hit the fault may have reported success, like a write on linux whose
        // commit fails; from then on every sync has to say so
        unsure();
        if (V->Sync() == 0) { printf("LIVE sync says ok after the volume stopped\n"); g_live_bad++; }
    }
    if (g_fault) { printf("faults: %u injected, %zu paths unknown, %s\n", g_nflt + g_host_oomed, UNSURE.size(), V->IsReadOnly() ? "the volume stopped writing" : "still writing"); }
    g_flt_r = g_flt_w = g_host_oom = 0;
    {   // the running volume itself, before any cut
        Tree g; std::vector<string> lb;
        walk(V, "/", g, lb);
        for (size_t i = lb.size(); i-- > 0; )   // a file whose write failed half way may stay unreadable until the next mount
            if (lb[i].compare(0, 5, "READ ") == 0 && isunsure(lb[i].substr(5))) lb.erase(lb.begin() + (long)i);
        for (auto& x : T) {
            if (isunsure(x.first)) continue;
            auto y = g.find(x.first);
            if (y == g.end()) lb.push_back("LIVE missing " + x.first);
            else if (y->second.t != x.second.t || (x.second.t != 'd' && *y->second.d != *x.second.d)) {
                string m = "LIVE differs " + x.first + " " + x.second.t + y->second.t;
                if (x.second.t == y->second.t) {
                    size_t n = 0; while (n < x.second.d->size() && n < y->second.d->size() && (*x.second.d)[n] == (*y->second.d)[n]) n++;
                    m += " size " + std::to_string(x.second.d->size()) + "/" + std::to_string(y->second.d->size()) + " from " + std::to_string(n);
                }
                lb.push_back(m);
            }
        }
        for (auto& x : g) if (!T.count(x.first) && !isunsure(x.first) && x.first.compare(0, 3, "/lx")) lb.push_back("LIVE extra " + x.first);
        for (size_t i = 0; i < lb.size() && i < 5; i++) printf("%s\n", lb[i].c_str());
        g_live_bad += (int)lb.size();
    }
    if (envi("CLEAN", (int)(seed % 3 == 0))) { int urc = V->Unmount(true); HELD.clear(); APP.clear(); if (urc == 0) SY.push_back({D.log.size(), OPS.size(), std::make_shared<Tree>(T)}); else if (!g_fault) { printf("LIVE unmount rc=%d\n", urc); g_live_bad++; } V = nullptr; }
    size_t fl = 0; for (auto& e : D.log) fl += !e.len;
    printf("seed %llu: %d ops, %zu names, %zu syncs, %zu log entries (%zu flushes), held %zu, live errors %d\n",
           (unsigned long long)seed, nops, T.size(), SY.size(), D.log.size(), fl, HELD.size(), g_live_bad);
    fflush(stdout);
    // the live volume is thrown away in the children: they only need the log
    D.rec = false;
    int tornn = 0, krep = 0, bad = 0, rep = 0, orp = 0, crash = 0, run = 0, done = 0, next = only >= 0 ? only : 0, end = only >= 0 ? only + 1 : cases;
    std::map<pid_t, int> kid;
    while (next < end || run) {
        while (run < jobs && next < end) {
            pid_t p = fork();
            if (p == 0) {
                alarm(300);
                _exit(run_case(next, seed, base, lo, tear, getenv("KEEP") != nullptr));
            }
            kid[p] = next++; run++;
        }
        int st; pid_t p = wait(&st); run--; done++;
        if (!WIFEXITED(st)) { crash++; bad++; fprintf(stderr, "case %d: the driver died, signal %d\n", kid[p], WTERMSIG(st)); }
        else { int f = WEXITSTATUS(st); rep += f & 1; orp += (f >> 1) & 1; tornn += (f >> 3) & 1; krep += (f >> 4) & 1; bad += (f >> 2) & 1; }
    }
    printf("CUTFUZZ: %s seed=%llu tear=%d cases=%d bad=%d died=%d (e2fsck replayed %d, kurono replayed %d, orphans in %d, torn superblock %d)\n",
           bad || g_live_bad ? "FAIL" : "PASS", (unsigned long long)seed, tear, done, bad, crash, rep, krep, orp, tornn);
    return bad || g_live_bad ? 1 : 0;
}
