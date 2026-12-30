// kurono os - the Store: what is installed, from every source (see store_installed.h)
#include "store_installed.h"
#include "store_vm.h"
#include "../packages/kpkg_repo.h"
#include "../virt/vm_host.h"
#include "../virt/ownlinux.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "../shell/shell.h"
#include "../kui/kui_kernel.h"
#include "../ui/desktop.h"
#include "../apps/firefox_launcher.h"

namespace StoreInstalled {

namespace {

const int CAP = 384;                       // entries in the list
const uint32_t PKGCAP = 192 * 1024;        // bytes of one package name set

int  s_len(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
bool s_eq(const char* a, const char* b) { if (!a || !b) return false; while (*a && *a == *b) { a++; b++; } return *a == *b; }
char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
bool s_ieq(const char* a, const char* b) { if (!a || !b) return false; for (;; a++, b++) { if (lc(*a) != lc(*b)) return false; if (!*a) return true; } }
bool s_pre(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
void cp(char* d, const char* s, int cap) { int i = 0; while (s && s[i] && i < cap - 1) { d[i] = s[i]; i++; } if (cap > 0) d[i] = 0; }
void cpn(char* d, const char* s, int n, int cap) { int i = 0; while (s && i < n && s[i] && i < cap - 1) { d[i] = s[i]; i++; } if (cap > 0) d[i] = 0; }
void ct(char* d, const char* s, int cap) { int n = s_len(d); while (s && *s && n < cap - 1) d[n++] = *s++; if (cap > 0) d[n] = 0; }
void mem0(void* p, uint32_t n) { char* c = (char*)p; for (uint32_t i = 0; i < n; i++) c[i] = 0; }
void log(const char* a, const char* b = nullptr, int n = -1) {
    SerialLogger::Log("[store] "); SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (n >= 0) SerialLogger::LogDec(n);
    SerialLogger::Log("\r\n");
}

// the snapshot
Spinlock g_lock;
Entry*   g_e = nullptr;
int      g_n = 0;

// package name sets: [0] the guest (VM), [1] My Linux. "name\0version\0" pairs back to back.
struct PkgSet { char* blob; uint32_t len; int n; int distro; };
PkgSet   g_pk[2];

NativeLister g_native = nullptr;
bool     g_vm_live = false;                // the VM list was read from the running guest this boot
uint32_t g_vm_live_ms = 0;
int      g_vm_distro = 0;                  // the distro of the VM entries now in the list

struct Upd { int distro; char pkg[64]; char to[32]; };
const int UPDCAP = 128;
Upd      g_upd[UPDCAP];
int      g_nupd = 0;

bool ensure_arrays() {
    if (g_e) return true;
    g_e = (Entry*)KernelHeap::Alloc((size_t)CAP * sizeof(Entry));
    if (!g_e) return false;
    mem0(g_e, (uint32_t)CAP * sizeof(Entry));
    return true;
}

void pk_free(PkgSet& s) { if (s.blob) KernelHeap::Free(s.blob); s.blob = nullptr; s.len = 0; s.n = 0; }
void pk_reset(PkgSet& s, int distro) {
    pk_free(s); s.distro = distro;
    s.blob = (char*)KernelHeap::Alloc(PKGCAP);
    if (s.blob) mem0(s.blob, 64);
}
void pk_add(PkgSet& s, const char* name, int nl, const char* ver, int vl) {
    if (!s.blob || nl <= 0 || s.len + (uint32_t)nl + (uint32_t)vl + 2 > PKGCAP) return;
    for (int i = 0; i < nl; i++) s.blob[s.len++] = name[i];
    s.blob[s.len++] = 0;
    for (int i = 0; i < vl; i++) s.blob[s.len++] = ver[i];
    s.blob[s.len++] = 0;
    s.n++;
}
bool pk_find(const PkgSet& s, const char* name, char* ver) {
    if (!s.blob || !name || !name[0]) return false;
    uint32_t p = 0;
    for (int i = 0; i < s.n && p < s.len; i++) {
        const char* nm = s.blob + p; p += (uint32_t)s_len(nm) + 1;
        const char* vr = s.blob + p; p += (uint32_t)s_len(vr) + 1;
        if (s_eq(nm, name)) { if (ver) cp(ver, vr, 32); return true; }
    }
    return false;
}
void pk_version_of(const PkgSet& s, const char* name, char* ver32) { if (!pk_find(s, name, ver32) && ver32) ver32[0] = 0; }

// parsers (text in, no I/O: the self test feeds them samples)

// "foot-1.20.2-r0" -> name "foot", version "1.20.2-r0" (alpine package-version string)
}  // namespace
void ApkSplit(const char* nv, char* name, int ncap, char* ver, int vcap);
namespace {
void apk_split(const char* nv, char* name, int ncap, char* ver, int vcap) { ApkSplit(nv, name, ncap, ver, vcap); }
}  // namespace
void ApkSplit(const char* nv, char* name, int ncap, char* ver, int vcap) {
    int n = s_len(nv);
    int end = n;
    // strip a trailing -rN
    int r = n - 1; while (r > 0 && nv[r] >= '0' && nv[r] <= '9') r--;
    bool hasr = (r > 1 && nv[r] == 'r' && nv[r - 1] == '-' && r < n - 1);
    int body = hasr ? r - 1 : n;
    int d = body - 1; while (d > 0 && nv[d] != '-') d--;
    if (d <= 0) { cp(name, nv, ncap); if (ver) ver[0] = 0; return; }
    end = d;
    cpn(name, nv, end, ncap);
    if (ver) cp(ver, nv + d + 1, vcap);
}
namespace {

// one line of "Key=value" inside [Desktop Entry]: value of key (no [lang] variants)
struct DesktopInfo { char name[64]; char exec[160]; char icon[128]; bool nodisplay, terminal, app; };
const char* line_end(const char* p) { while (*p && *p != '\n') p++; return p; }
bool ends_at(const char* p, int len, const char* suf) { int n = s_len(suf); if (len < n) return false; for (int i = 0; i < n; i++) if (p[len - n + i] != suf[i]) return false; return true; }
void parse_desktop(const char* t, DesktopInfo* o) {
    mem0(o, sizeof(*o));
    o->app = true;
    bool in = false, seen = false;
    for (const char* p = t; *p; ) {
        const char* e = line_end(p);
        int len = (int)(e - p);
        if (len > 0 && p[len - 1] == '\r') len--;
        if (len > 0 && p[0] == '[') {
            if (in) break;                 // the next section: done
            in = (len >= 15 && s_pre(p, "[Desktop Entry]")); seen = seen || in;
        } else if (in && len > 0) {
            if (s_pre(p, "Name=") && !o->name[0]) cpn(o->name, p + 5, len - 5, 64);
            else if (s_pre(p, "Exec=") && !o->exec[0]) {
                cpn(o->exec, p + 5, len - 5, 160);
                for (int i = 0; o->exec[i]; i++) if (o->exec[i] == ' ' && o->exec[i + 1] == '%') { o->exec[i] = 0; break; }
            }
            else if (s_pre(p, "Icon=") && !o->icon[0]) cpn(o->icon, p + 5, len - 5, 128);
            else if (s_pre(p, "NoDisplay=true")) o->nodisplay = true;
            else if (s_pre(p, "Hidden=true")) o->nodisplay = true;
            else if (s_pre(p, "Terminal=true")) o->terminal = true;
            else if (s_pre(p, "Type=") && !s_pre(p, "Type=Application")) o->app = false;
        }
        p = *e ? e + 1 : e;
    }
    (void)seen;
}

const char* find_str(const char* h, const char* n) {
    int nl = s_len(n);
    for (; *h; h++) if (*h == n[0] && s_pre(h, n)) return h;
    (void)nl; return nullptr;
}
// first <id>text</id> and first <launchable ...>text</launchable> of a metainfo file
void parse_metainfo(const char* t, char* id, int idcap, char* launch, int lcap) {
    id[0] = 0; launch[0] = 0;
    for (const char* p = t; (p = find_str(p, "<id")) != nullptr; p += 3) {
        if (p[3] != '>' && p[3] != ' ') continue;
        const char* q = p + 3; while (*q && *q != '>') q++;
        if (!*q) break;
        q++;
        const char* e = q; while (*e && *e != '<') e++;
        int n = (int)(e - q);
        if (n > 0) { cpn(id, q, n, idcap); break; }
    }
    const char* l = find_str(t, "<launchable");
    if (l) {
        const char* q = l; while (*q && *q != '>') q++;
        if (*q) { q++; const char* e = q; while (*e && *e != '<') e++; cpn(launch, q, (int)(e - q), lcap); }
    }
    int n = s_len(id);
    if (n > 8 && s_eq(id + n - 8, ".desktop")) id[n - 8] = 0;      // legacy <id type="desktop">x.desktop</id>
    n = s_len(launch);
    if (n > 8 && s_eq(launch + n - 8, ".desktop")) launch[n - 8] = 0;
}

struct DbCb {   // a package database block, alpine or debian
    PkgSet* set;
    // alpine records list the files they own: which package owns usr/share/applications/<x>.desktop
    struct Own { char did[64]; char pkg[48]; };
    Own* own; int nown, ownmax;
};
void parse_pkgdb(DbCb* c, bool deb, const char* t) {
    const char* p = t;
    char name[64], ver[32], dir[96], status[40];
    while (*p) {
        name[0] = ver[0] = dir[0] = status[0] = 0;
        bool installed = true;
        // one record: lines until a blank line
        const char* r = p;
        while (*r && !(r[0] == '\n')) {
            const char* e = line_end(r);
            int len = (int)(e - r);
            if (deb) {
                if (s_pre(r, "Package: ")) cpn(name, r + 9, len - 9, 64);
                else if (s_pre(r, "Version: ")) cpn(ver, r + 9, len - 9, 32);
                else if (s_pre(r, "Status: ")) installed = len >= 10 && ends_at(r, len, " installed");
            } else {
                if (s_pre(r, "P:")) cpn(name, r + 2, len - 2, 64);
                else if (s_pre(r, "V:")) cpn(ver, r + 2, len - 2, 32);
                else if (s_pre(r, "F:")) cpn(dir, r + 2, len - 2, 96);
                else if (s_pre(r, "R:") && c->own && c->nown < c->ownmax && s_eq(dir, "usr/share/applications") && len > 10 && ends_at(r, len, ".desktop")) {
                    cpn(c->own[c->nown].did, r + 2, len - 2 - 8, 64);
                    cpn(c->own[c->nown].pkg, name, 100, 48);
                    c->nown++;
                }
            }
            r = *e ? e + 1 : e;
        }
        if (name[0] && installed) pk_add(*c->set, name, s_len(name), ver, s_len(ver));
        while (*r == '\n') r++;
        p = r;
        if (!*p) break;
    }
}

// built-in apps
struct Builtin { const char* name; const char* title; const char* exec; const char* icon; };
const Builtin kBuiltin[] = {
    { "terminal",    "Terminal",       "kui:terminal",     "utilities-terminal" },
    { "files",       "Files",          "kui:files",        "system-file-manager" },
    { "calculator",  "Calculator",     "kui:calculator",   "accessories-calculator" },
    { "texteditor",  "Text Editor",    "kui:texteditor",   "accessories-text-editor" },
    { "browser",     "Browser",        "desk:browser",     "web-browser" },
    { "mediaplayer", "Media Player",   "kui:mediaplayer",  "multimedia-video-player" },
    { "denji",       "Media",          "kui:denji",        "applications-multimedia" },
    { "settings",    "Settings",       "kui:settings",     "preferences-system" },
    { "taskmgr",     "Task Manager",   "kui:taskmgr",      "utilities-system-monitor" },
    { "clock",       "Clock",          "kui:clock",        "preferences-system-time" },
    { "camera",      "Camera",         "kui:camera",       "camera-photo" },
    { "installer",   "Kurono Installer", "kui:installer",  "system-software-install" },
};
const int NBUILTIN = (int)(sizeof(kBuiltin) / sizeof(kBuiltin[0]));

// AppStream ids for packages whose catalog id is not "kurono.<name>"
const char* kpkg_alias(const char* name) {
    if (s_eq(name, "firefox")) return "org.mozilla.firefox";
    return nullptr;
}

Entry* push(Entry* a, int* n) {
    if (*n >= CAP) return nullptr;
    Entry* e = &a[(*n)++];
    mem0(e, sizeof(*e));
    return e;
}

void add_builtins(Entry* a, int* n) {
    for (int i = 0; i < NBUILTIN; i++) {
        Entry* e = push(a, n); if (!e) return;
        cp(e->id, "kurono.", 96); ct(e->id, kBuiltin[i].name, 96);
        cp(e->name, kBuiltin[i].title, 64); cp(e->pkg, kBuiltin[i].name, 64);
        cp(e->exec, kBuiltin[i].exec, 160); cp(e->icon, kBuiltin[i].icon, 128);
        cp(e->desktop_id, e->id, 96);
        e->where = W_BUILTIN; e->distro = D_NONE; e->flags = F_HAS_DESKTOP;
        cp(e->version, "built in", 32);
    }
    if (FirefoxLauncher::IsInstalled()) {   // the Firefox runtime the launcher found (without a kpkg record)
        Entry* e = push(a, n);
        if (e) {
            cp(e->id, "org.mozilla.firefox", 96); cp(e->name, "Firefox", 64); cp(e->pkg, "firefox", 64);
            cp(e->exec, "desk:firefox", 160); cp(e->icon, "firefox", 128); cp(e->desktop_id, "org.mozilla.firefox", 96);
            e->where = W_BUILTIN; e->flags = F_HAS_DESKTOP;
        }
    }
}


void kpkg_entry(Entry* e, const char* name, const char* version, const char* path) {
    const char* al = kpkg_alias(name);
    if (al) cp(e->id, al, 96); else { cp(e->id, "kurono.", 96); ct(e->id, name, 96); }
    cp(e->name, name, 64);
    if (e->name[0] >= 'a' && e->name[0] <= 'z') e->name[0] = (char)(e->name[0] - 32);
    cp(e->pkg, name, 64); cp(e->version, version, 32);
    cp(e->desktop_id, e->id, 96);
    e->where = W_KPKG; e->distro = D_NONE; e->flags = F_REMOVABLE;
    if (path && (s_pre(path, "/system/apps/") || s_pre(path, "/system/bin/") || s_pre(path, "/apps/"))) {
        cp(e->exec, "sh:", 160); ct(e->exec, path, 160); e->flags |= F_HAS_DESKTOP;
    }
}

void add_kpkg(Entry* a, int* n) {
    KpkgRepo::LoadCached();
    for (int i = 0; i < KpkgRepo::InstalledCount(); i++) {
        const KpkgRepo::Installed* in = KpkgRepo::InstalledAt(i);
        if (!in) continue;
        Entry* e = push(a, n); if (!e) return;
        kpkg_entry(e, in->name, in->version, in->ninstalls > 0 ? in->installs[0] : nullptr);
        const KpkgRepo::Item* it = KpkgRepo::Find(in->name);
        if (it) { if (it->desc[0] && false) cp(e->name, it->name, 64); e->size_bytes = it->unpacked; }
    }
    // packages that came with the image: every file present, no kpkg record
    for (int i = 0; i < KpkgRepo::Count(); i++) {
        const KpkgRepo::Item* it = KpkgRepo::At(i);
        if (!it || KpkgRepo::InstalledFind(it->name) || !KpkgRepo::IsBuiltIn(it)) continue;
        Entry* e = push(a, n); if (!e) return;
        kpkg_entry(e, it->name, it->version, it->ninstalls > 0 ? it->installs[0] : nullptr);
        e->flags = (uint8_t)(e->flags & ~F_REMOVABLE);
        e->size_bytes = it->unpacked;
    }
}

// the guest (VM)
// both commands are one line each (Exec turns newlines into spaces)
const char* kVmPkgsApk = "apk info -v 2>/dev/null | sed 's/^/P|/'";
const char* kVmPkgsDeb = "dpkg-query -W -f='P|${Package}|${Version}\\n' 2>/dev/null";
const char* kVmApps =
    "for f in /usr/share/applications/*.desktop; do [ -f \"$f\" ] || continue; "
    "grep -q '^NoDisplay=true' \"$f\" && continue; grep -q '^Terminal=true' \"$f\" && continue; "
    "n=$(grep -m1 '^Name=' \"$f\" | cut -d= -f2-); e=$(grep -m1 '^Exec=' \"$f\" | cut -d= -f2- | sed 's/ *%.*//'); "
    "i=$(grep -m1 '^Icon=' \"$f\" | cut -d= -f2-); [ -n \"$e\" ] || continue; "
    "if command -v apk >/dev/null 2>&1; then p=$(apk info -W \"$f\" 2>/dev/null | sed -n 's/.* is owned by //p'); "
    "else p=$(dpkg -S \"$f\" 2>/dev/null | head -n 1 | cut -d: -f1); fi; "
    "echo \"D|$(basename \"$f\" .desktop)|$n|$e|$i|$p\"; done; "
    "for m in /usr/share/metainfo/*.xml /usr/share/appdata/*.xml; do [ -f \"$m\" ] || continue; "
    "id=$(grep -m1 -o '<id[^>]*>[^<]*</id>' \"$m\" | sed 's/<[^>]*>//g'); "
    "l=$(grep -m1 -o '<launchable[^>]*>[^<]*' \"$m\" | sed 's/<[^>]*>//'); echo \"M|$id|$l\"; done";

struct DeskRec { char did[96]; char name[64]; char exec[160]; char icon[128]; char pkg[64]; char ver[32]; };
struct MetaRec { char id[96]; char launch[96]; };
struct Collect {
    DeskRec* d; int nd; int dmax;
    MetaRec* m; int nm; int mmax;
};

// the id an app answers to: metainfo <id> when a metainfo names its desktop file (launchable) or is
// called like it, else "desktop:<did>"
void resolve_id(const Collect& c, const char* did, char* id, int cap) {
    for (int i = 0; i < c.nm; i++) {
        if (c.m[i].launch[0] && s_ieq(c.m[i].launch, did)) { cp(id, c.m[i].id, cap); return; }
    }
    for (int i = 0; i < c.nm; i++) {
        if (s_ieq(c.m[i].id, did)) { cp(id, c.m[i].id, cap); return; }
    }
    cp(id, "desktop:", cap); ct(id, did, cap);
}

void fill_from_collect(Entry* a, int* n, const Collect& c, int where, int distro, const PkgSet& pk) {
    for (int i = 0; i < c.nd; i++) {
        Entry* e = push(a, n); if (!e) return;
        resolve_id(c, c.d[i].did, e->id, 96);
        cp(e->name, c.d[i].name[0] ? c.d[i].name : c.d[i].did, 64);
        cp(e->pkg, c.d[i].pkg, 64);
        cp(e->desktop_id, c.d[i].did, 96); cp(e->icon, c.d[i].icon, 128);
        if (c.d[i].pkg[0]) pk_version_of(pk, c.d[i].pkg, e->version);
        e->where = (uint8_t)where; e->distro = (uint8_t)distro; e->flags = F_HAS_DESKTOP;
        if (where == W_LINUX) {
            e->flags |= F_REMOVABLE;
            cp(e->exec, "vm:", 160); ct(e->exec, c.d[i].exec, 160);
        } else {
            cp(e->exec, "", 160);          // My Linux: read-only, no launch
        }
    }
}

// parse the guest's text answers
void parse_vm_packages(PkgSet& pk, bool deb, const char* out) {
    for (const char* p = out; *p; ) {
        const char* e = line_end(p); int len = (int)(e - p);
        if (len > 2 && p[0] == 'P' && p[1] == '|') {
            if (deb) {
                const char* bar = p + 2; while (bar < e && *bar != '|') bar++;
                pk_add(pk, p + 2, (int)(bar - (p + 2)), bar < e ? bar + 1 : "", bar < e ? (int)(e - bar - 1) : 0);
            } else {
                char nm[64], vr[32]; char tmp[112]; cpn(tmp, p + 2, len - 2, 112);
                apk_split(tmp, nm, 64, vr, 32);
                pk_add(pk, nm, s_len(nm), vr, s_len(vr));
            }
        }
        p = *e ? e + 1 : e;
    }
}
void parse_vm_apps(Collect& c, bool deb, const char* out) {
    for (const char* p = out; *p; ) {
        const char* e = line_end(p); int len = (int)(e - p);
        if (len > 2 && (p[0] == 'D' || p[0] == 'M') && p[1] == '|') {
            char f[6][200]; int nf = 0, k = 0;
            for (int i = 2; i <= len && nf < 6; i++) {
                if (i == len || (p[i] == '|' && nf < 4)) { f[nf][k] = 0; nf++; k = 0; }
                else if (k < 199) f[nf][k++] = p[i];
            }
            if (p[0] == 'D' && c.nd < c.dmax && nf >= 2) {
                DeskRec& d = c.d[c.nd++];
                cp(d.did, f[0], 96); cp(d.name, f[1], 64);
                if (nf > 2) cp(d.exec, f[2], 160); else d.exec[0] = 0;
                if (nf > 3) cp(d.icon, f[3], 128); else d.icon[0] = 0;
                d.pkg[0] = 0; d.ver[0] = 0;
                if (nf > 4) { if (deb) cp(d.pkg, f[4], 64); else apk_split(f[4], d.pkg, 64, d.ver, 32); }
            } else if (p[0] == 'M' && c.nm < c.mmax && nf >= 1 && f[0][0]) {
                MetaRec& m = c.m[c.nm++];
                cp(m.id, f[0], 96); cp(m.launch, nf > 1 ? f[1] : "", 96);
                int n = s_len(m.id); if (n > 8 && s_eq(m.id + n - 8, ".desktop")) m.id[n - 8] = 0;
                n = s_len(m.launch); if (n > 8 && s_eq(m.launch + n - 8, ".desktop")) m.launch[n - 8] = 0;
            }
        }
        p = *e ? e + 1 : e;
    }
}

// the VM list cache
struct CacheHdr { uint32_t magic, version, distro, n, blob_len, npk; };
const uint32_t CACHE_MAGIC = 0x3156534Bu;   // "KSV1"

void cache_path(int distro, char* out, int cap) {
    cp(out, "/system/store/vm_installed_", cap); ct(out, distro == D_DEBIAN ? "debian" : "alpine", cap); ct(out, ".bin", cap);
}
void cache_save(int distro, const Entry* a, int n, const PkgSet& pk) {
    uint32_t sz = (uint32_t)sizeof(CacheHdr) + (uint32_t)n * (uint32_t)sizeof(Entry) + pk.len;
    char* buf = (char*)KernelHeap::Alloc(sz);
    if (!buf) return;
    CacheHdr h; h.magic = CACHE_MAGIC; h.version = 1; h.distro = (uint32_t)distro; h.n = (uint32_t)n; h.blob_len = pk.len; h.npk = (uint32_t)pk.n;
    char* p = buf;
    for (uint32_t i = 0; i < sizeof(h); i++) *p++ = ((const char*)&h)[i];
    for (uint32_t i = 0; i < (uint32_t)n * sizeof(Entry); i++) *p++ = ((const char*)a)[i];
    for (uint32_t i = 0; i < pk.len; i++) *p++ = pk.blob[i];
    KVFS::Mkdirs("/system/store");
    char path[96]; cache_path(distro, path, sizeof(path));
    KVFS::WriteFile(path, buf, sz);
    KernelHeap::Free(buf);
}
// 0 none / bad, else the entry count (entries appended to a[*n])
int cache_load(int distro, Entry* a, int* n, PkgSet& pk) {
    char path[96]; cache_path(distro, path, sizeof(path));
    if (!KVFS::Exists(path)) return 0;
    uint32_t cap = (uint32_t)sizeof(CacheHdr) + (uint32_t)CAP * (uint32_t)sizeof(Entry) + PKGCAP;
    char* buf = (char*)KernelHeap::Alloc(cap);
    if (!buf) return 0;
    int got = KVFS::ReadFile(path, buf, cap);
    int ret = 0;
    if (got >= (int)sizeof(CacheHdr)) {
        CacheHdr h; for (uint32_t i = 0; i < sizeof(h); i++) ((char*)&h)[i] = buf[i];
        if (h.magic == CACHE_MAGIC && h.version == 1 && h.distro == (uint32_t)distro && h.n <= (uint32_t)CAP && h.blob_len <= PKGCAP &&
            (uint32_t)got >= sizeof(CacheHdr) + h.n * sizeof(Entry) + h.blob_len) {
            const char* p = buf + sizeof(CacheHdr);
            for (uint32_t i = 0; i < h.n && *n < CAP; i++) {
                Entry* e = &a[(*n)++];
                for (uint32_t k = 0; k < sizeof(Entry); k++) ((char*)e)[k] = p[i * sizeof(Entry) + k];
                e->flags |= F_STALE; e->where = W_LINUX; e->update_to[0] = 0; e->flags = (uint8_t)(e->flags & ~F_UPDATE);
            }
            p += h.n * sizeof(Entry);
            pk_reset(pk, distro);
            if (pk.blob) { for (uint32_t i = 0; i < h.blob_len; i++) pk.blob[i] = p[i]; pk.len = h.blob_len; pk.n = (int)h.npk; }
            ret = (int)h.n;
        }
    }
    KernelHeap::Free(buf);
    return ret;
}

// The guest's installed list. true = read live from the agent (and cached)
bool scan_vm(Entry* a, int* n) {
    int sel = VMHost::SelectedDistro();
    int vd = (sel == VMHost::DISTRO_DEBIAN) ? D_DEBIAN : D_ALPINE;
    bool live = false;
    if (VMHost::AgentReady() && VMHost::GetState() == VMHost::VMH_RUNNING) {
        VMHost::Info inf; VMHost::GetInfo(&inf);
        if (inf.distro == VMHost::DISTRO_ALPINE || inf.distro == VMHost::DISTRO_DEBIAN) {
            vd = inf.distro == VMHost::DISTRO_DEBIAN ? D_DEBIAN : D_ALPINE;
            bool deb = vd == D_DEBIAN;
            char* out = (char*)KernelHeap::Alloc(64 * 1024);
            DeskRec* dr = (DeskRec*)KernelHeap::Alloc(sizeof(DeskRec) * 160);
            MetaRec* mr = (MetaRec*)KernelHeap::Alloc(sizeof(MetaRec) * 300);
            if (out && dr && mr) {
                int rc = -1;
                PkgSet* tmp = &g_pk[0];
                PkgSet np; mem0(&np, sizeof(np)); pk_reset(np, vd);
                int got = VMHost::Exec(deb ? kVmPkgsDeb : kVmPkgsApk, out, 64 * 1024, 60000, &rc);
                bool ok = got >= 0;
                if (ok) parse_vm_packages(np, deb, out);
                Collect c; c.d = dr; c.nd = 0; c.dmax = 160; c.m = mr; c.nm = 0; c.mmax = 300;
                if (ok) { got = VMHost::Exec(kVmApps, out, 64 * 1024, 120000, &rc); ok = got >= 0; }
                if (ok) {
                    parse_vm_apps(c, deb, out);
                    fill_from_collect(a, n, c, W_LINUX, vd, np);
                    // pinned in the dock
                    for (int i = 0; i < *n; i++) if (a[i].where == W_LINUX && StoreVm::InDock(a[i].exec + 3)) a[i].flags |= F_PINNED;
                    int first = 0; while (first < *n && a[first].where != W_LINUX) first++;
                    cache_save(vd, a + first, *n - first, np);
                    { SpinLockGuard g(g_lock); pk_free(*tmp); *tmp = np; }
                    live = true;
                } else pk_free(np);
            }
            if (out) KernelHeap::Free(out);
            if (dr) KernelHeap::Free(dr);
            if (mr) KernelHeap::Free(mr);
        }
    }
    if (live) { g_vm_distro = vd; return true; }
    // cache for the distro the guest would be
    if (sel == VMHost::DISTRO_OWN) return false;   // My Linux is the selected guest: the Store has no cache for it
    PkgSet np; mem0(&np, sizeof(np));
    if (cache_load(vd, a, n, np) > 0) { SpinLockGuard g(g_lock); pk_free(g_pk[0]); g_pk[0] = np; g_vm_distro = vd; }
    else pk_free(np);
    return false;
}

// My Linux (read only)
struct OwnCtx { Collect c; PkgSet* pk; DbCb db; };
void own_cb(void* ctx, int kind, const char* name, const char* text, uint32_t len) {
    OwnCtx* o = (OwnCtx*)ctx;
    (void)len;
    if (kind == 0) {
        DesktopInfo di; parse_desktop(text, &di);
        if (di.nodisplay || di.terminal || !di.app || !di.exec[0] || o->c.nd >= o->c.dmax) return;
        DeskRec& d = o->c.d[o->c.nd++];
        mem0(&d, sizeof(d));
        cpn(d.did, name, s_len(name) - 8, 96);
        cp(d.name, di.name, 64); cp(d.exec, di.exec, 160); cp(d.icon, di.icon, 128);
    } else if (kind == 1) {
        if (o->c.nm >= o->c.mmax) return;
        MetaRec& m = o->c.m[o->c.nm];
        parse_metainfo(text, m.id, 96, m.launch, 96);
        if (m.id[0]) o->c.nm++;
    } else {
        parse_pkgdb(&o->db, kind == 3, text);
    }
}

bool scan_own(Entry* a, int* n) {
    if (!OwnLinux::Enabled() || OwnLinux::Count() <= 0) return false;
    int idx = OwnLinux::Chosen();
    if (idx < 0) return false;
    OwnLinux::Found f; if (!OwnLinux::Get(idx, &f)) return false;
    OwnCtx* o = (OwnCtx*)KernelHeap::Alloc(sizeof(OwnCtx));
    if (!o) return false;
    mem0(o, sizeof(*o));
    o->c.d = (DeskRec*)KernelHeap::Alloc(sizeof(DeskRec) * 200); o->c.dmax = 200;
    o->c.m = (MetaRec*)KernelHeap::Alloc(sizeof(MetaRec) * 300); o->c.mmax = 300;
    o->db.own = (DbCb::Own*)KernelHeap::Alloc(sizeof(DbCb::Own) * 200); o->db.ownmax = 200;
    PkgSet np; mem0(&np, sizeof(np));
    int distro = s_eq(f.id, "alpine") ? D_ALPINE : ((s_eq(f.id, "debian") || s_eq(f.id, "ubuntu")) ? D_DEBIAN : D_OTHER);
    pk_reset(np, distro);
    o->pk = &np; o->db.set = &np;
    bool ok = false;
    if (o->c.d && o->c.m && o->db.own && np.blob) {
        char why[160];
        int r = OwnLinux::ScanApps(idx, own_cb, o, why, sizeof(why));
        if (r < 0) { log("my linux not read: ", why); }
        else {
            ok = true;
            // alpine: the package a .desktop file belongs to, from the db's file lists
            for (int i = 0; i < o->c.nd; i++)
                for (int k = 0; k < o->db.nown; k++) if (s_eq(o->db.own[k].did, o->c.d[i].did)) { cp(o->c.d[i].pkg, o->db.own[k].pkg, 64); break; }
            fill_from_collect(a, n, o->c, W_MYLINUX, distro, np);
            for (int i = 0; i < *n; i++) if (a[i].where == W_MYLINUX) a[i].flags = (uint8_t)(a[i].flags & ~F_REMOVABLE);
        }
    }
    if (ok) { SpinLockGuard g(g_lock); pk_free(g_pk[1]); g_pk[1] = np; } else pk_free(np);
    if (o->c.d) KernelHeap::Free(o->c.d);
    if (o->c.m) KernelHeap::Free(o->c.m);
    if (o->db.own) KernelHeap::Free(o->db.own);
    KernelHeap::Free(o);
    return ok;
}

void apply_updates(Entry* a, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i].where != W_LINUX) continue;
        for (int k = 0; k < g_nupd; k++)
            if (g_upd[k].distro == a[i].distro && s_eq(g_upd[k].pkg, a[i].pkg)) { a[i].flags |= F_UPDATE; cp(a[i].update_to, g_upd[k].to, 32); }
    }
}

}  // namespace

// public

void SetNativeLister(NativeLister fn) { g_native = fn; }

int Rescan(uint32_t mask) {
    if (!ensure_arrays()) return 0;
    Entry* t = (Entry*)KernelHeap::Alloc((size_t)CAP * sizeof(Entry));
    if (!t) return Count();
    int n = 0;
    // sources not asked for keep what they had
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < g_n && n < CAP; i++) {
            uint32_t bit = 1u << g_e[i].where;
            if (!(mask & bit)) { t[n] = g_e[i]; n++; }
        }
    }
    int base = n;
    // build the fresh entries in an order that keeps the list stable: builtin, kpkg, native, vm, own
    Entry* fresh = (Entry*)KernelHeap::Alloc((size_t)CAP * sizeof(Entry));
    if (!fresh) { KernelHeap::Free(t); return Count(); }
    int nf = 0;
    if (mask & R_BUILTIN) add_builtins(fresh, &nf);
    if (mask & R_KPKG) add_kpkg(fresh, &nf);
    if ((mask & R_NATIVE) && g_native) {
        Entry* tmp = (Entry*)KernelHeap::Alloc((size_t)128 * sizeof(Entry));
        if (tmp) {
            mem0(tmp, 128 * sizeof(Entry));
            int k = g_native(tmp, 128);
            for (int i = 0; i < k && i < 128; i++) {
                Entry* e = push(fresh, &nf); if (!e) break;
                *e = tmp[i]; e->where = W_NATIVE; e->flags |= F_REMOVABLE;
                if (!e->id[0]) { cp(e->id, "kurono.", 96); ct(e->id, e->pkg, 96); }
            }
            KernelHeap::Free(tmp);
        }
    }
    bool live = g_vm_live;
    if (mask & R_VM) { live = scan_vm(fresh, &nf); if (live) { g_vm_live = true; g_vm_live_ms = Timer::GetRealMs(); } }
    if (mask & R_OWN) scan_own(fresh, &nf);
    apply_updates(fresh, nf);
    // merge: kept entries first, then the fresh ones (kept ones of a source being refreshed were dropped above)
    for (int i = 0; i < nf && n < CAP; i++) t[n++] = fresh[i];
    (void)base;
    KernelHeap::Free(fresh);
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < n; i++) g_e[i] = t[i];
        g_n = n;
    }
    KernelHeap::Free(t);
    log("installed list: ", "entries=", n);
    return n;
}

int Count() { SpinLockGuard g(g_lock); return g_n; }
bool Get(int i, Entry* out) {
    SpinLockGuard g(g_lock);
    if (i < 0 || i >= g_n || !out) return false;
    *out = g_e[i];
    return true;
}
int FindById(const char* id, Entry* out) {
    if (!id || !id[0]) return -1;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_n; i++) if (s_ieq(g_e[i].id, id)) { if (out) *out = g_e[i]; return i; }
    return -1;
}
int FindByDesktopId(const char* did, Entry* out) {
    if (!did || !did[0]) return -1;
    char b[96]; cp(b, did, 96);
    int n = s_len(b); if (n > 8 && s_eq(b + n - 8, ".desktop")) b[n - 8] = 0;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_n; i++) if (g_e[i].desktop_id[0] && s_ieq(g_e[i].desktop_id, b)) { if (out) *out = g_e[i]; return i; }
    return -1;
}
int FindByPkg(int where, int distro, const char* pkg, Entry* out) {
    if (!pkg || !pkg[0]) return -1;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_n; i++) {
        if (where >= 0 && g_e[i].where != where) continue;
        if (distro > 0 && g_e[i].distro != distro) continue;
        if (s_eq(g_e[i].pkg, pkg)) { if (out) *out = g_e[i]; return i; }
    }
    return -1;
}
bool PkgInstalled(int where, int distro, const char* pkg, char* version) {
    if (!pkg || !pkg[0]) return false;
    if (version) version[0] = 0;
    if (where < 0 || where == W_KPKG) {
        const KpkgRepo::Installed* in = KpkgRepo::InstalledFind(pkg);
        if (in) { if (version) cp(version, in->version, 32); return true; }
    }
    SpinLockGuard g(g_lock);
    if ((where < 0 || where == W_LINUX) && (distro <= 0 || g_pk[0].distro == distro) && pk_find(g_pk[0], pkg, version)) return true;
    if ((where < 0 || where == W_MYLINUX) && (distro <= 0 || g_pk[1].distro == distro) && pk_find(g_pk[1], pkg, version)) return true;
    for (int i = 0; i < g_n; i++) {
        if (where >= 0 && g_e[i].where != where) continue;
        if (g_e[i].where == W_LINUX || g_e[i].where == W_MYLINUX) continue;     // those answer through their sets
        if (s_eq(g_e[i].pkg, pkg)) { if (version) cp(version, g_e[i].version, 32); return true; }
    }
    return false;
}
bool IsInstalled(const char* id, const char* desktop_id, int distro, const char* pkg, Entry* out) {
    if (FindById(id, out) >= 0) return true;
    if (FindByDesktopId(desktop_id, out) >= 0) return true;
    if (distro > 0 && pkg && pkg[0]) {
        // by (distro, package): the package's app entry when there is one, else a bare record
        int i = FindByPkg(-1, distro, pkg, out);
        if (i >= 0) return true;
        char v[32];
        for (int w = W_LINUX; w <= W_MYLINUX; w++) if (PkgInstalled(w, distro, pkg, v)) {
            if (out) { mem0(out, sizeof(*out)); cp(out->pkg, pkg, 64); cp(out->name, pkg, 64); cp(out->version, v, 32); out->where = (uint8_t)w; out->distro = (uint8_t)distro; if (id) cp(out->id, id, 96); }
            return true;
        }
    }
    return false;
}

bool Save(const char* path) {
    int n = Count();
    uint32_t sz = 16 + (uint32_t)n * (uint32_t)sizeof(Entry);
    char* buf = (char*)KernelHeap::Alloc(sz);
    if (!buf) return false;
    uint32_t hdr[4] = { 0x3149534Bu /* "KSI1" */, 1, (uint32_t)n, (uint32_t)sizeof(Entry) };
    for (int i = 0; i < 16; i++) buf[i] = ((const char*)hdr)[i];
    for (int i = 0; i < n; i++) Get(i, (Entry*)(buf + 16 + (uint32_t)i * sizeof(Entry)));
    int r = KVFS::WriteFile(path, buf, sz);
    KernelHeap::Free(buf);
    return r >= 0;
}

uint32_t VmListAgeMs() { return g_vm_live ? (Timer::GetRealMs() - g_vm_live_ms) : 0xFFFFFFFFu; }
bool VmListIsLive() { return g_vm_live; }

void MarkUpdate(int distro, const char* pkg, const char* to) {
    SpinLockGuard g(g_lock);
    int k = -1;
    for (int i = 0; i < g_nupd; i++) if (g_upd[i].distro == distro && s_eq(g_upd[i].pkg, pkg)) k = i;
    if (k < 0 && g_nupd < UPDCAP) k = g_nupd++;
    if (k >= 0) { g_upd[k].distro = distro; cp(g_upd[k].pkg, pkg, 64); cp(g_upd[k].to, to, 32); }
    if (g_e) apply_updates(g_e, g_n);
}
void ClearUpdates(int distro) {
    SpinLockGuard g(g_lock);
    int w = 0;
    for (int i = 0; i < g_nupd; i++) if (g_upd[i].distro != distro) g_upd[w++] = g_upd[i];
    g_nupd = w;
    for (int i = 0; i < g_n && g_e; i++) if (g_e[i].where == W_LINUX && g_e[i].distro == distro) { g_e[i].flags = (uint8_t)(g_e[i].flags & ~F_UPDATE); g_e[i].update_to[0] = 0; }
}

void RefreshPinned() {
    SpinLockGuard g(g_lock);
    for (int i = 0; i < g_n && g_e; i++) {
        if (g_e[i].where != W_LINUX) continue;
        if (StoreVm::InDock(g_e[i].exec + 3)) g_e[i].flags |= F_PINNED; else g_e[i].flags = (uint8_t)(g_e[i].flags & ~F_PINNED);
    }
}

bool Open(const Entry& e, char* why, int cap) {
    if (why && cap > 0) why[0] = 0;
    auto fail = [&](const char* m) { if (why) cp(why, m, cap); return false; };
    if (e.where == W_MYLINUX) return fail("This app is on your own Linux, which the Store only reads. Start My Linux in Settings > Linux to use it");
    if (!e.exec[0]) return fail("This app has no launcher");
    if (s_pre(e.exec, "kui:")) { KuiKernel::Open(e.exec + 4); return true; }
    if (s_pre(e.exec, "desk:")) {
        if (s_eq(e.exec + 5, "browser")) { DesktopEnvironment::LaunchBrowser(); return true; }
        if (s_eq(e.exec + 5, "firefox")) { DesktopEnvironment::LaunchFirefox(); return true; }
        return fail("unknown desktop app");
    }
    if (s_pre(e.exec, "sh:")) {
        char out[200]; out[0] = 0;
        KuronoShell::Execute(e.exec + 3, out, sizeof(out));
        return true;
    }
    if (s_pre(e.exec, "vm:")) {
        char m[120];
        if (!StoreVm::EnsureRunning(180, m, sizeof(m))) return fail(m);
        char line[200]; cp(line, "run ", 200); ct(line, e.exec + 3, 200);
        return VMHost::AgentSend(line) || fail("the guest did not take the command");
    }
    return fail("unknown launcher");
}

// unit-style self test (no guest, no network)
bool SelfTest() {
    int fails = 0;
    auto check = [&](bool ok, const char* what) {
        SerialLogger::Log(ok ? "[storetest] ok   " : "[storetest] FAIL "); SerialLogger::Log(what); SerialLogger::Log("\r\n");
        if (!ok) fails++;
    };
    // parsers
    char nm[64], vr[32];
    apk_split("foot-1.20.2-r0", nm, 64, vr, 32);   check(s_eq(nm, "foot") && s_eq(vr, "1.20.2-r0"), "apk_split foot");
    apk_split("font-dejavu-2.37-r5", nm, 64, vr, 32); check(s_eq(nm, "font-dejavu") && s_eq(vr, "2.37-r5"), "apk_split font-dejavu");
    apk_split("libx11-1.8.9-r1", nm, 64, vr, 32);   check(s_eq(nm, "libx11") && s_eq(vr, "1.8.9-r1"), "apk_split libx11");
    DesktopInfo di;
    parse_desktop("[Desktop Entry]\nName=Foot\nName[de]=Fuss\nExec=foot %U\nIcon=foot\nType=Application\n[Desktop Action x]\nName=No\n", &di);
    check(s_eq(di.name, "Foot") && s_eq(di.exec, "foot") && s_eq(di.icon, "foot") && !di.nodisplay && !di.terminal && di.app, "parse_desktop");
    parse_desktop("[Desktop Entry]\nName=X\nExec=x\nNoDisplay=true\nTerminal=true\n", &di);
    check(di.nodisplay && di.terminal, "parse_desktop flags");
    char id[96], la[96];
    parse_metainfo("<?xml?><component type=\"desktop-application\"><id>org.codeberg.dnkl.foot</id><launchable type=\"desktop-id\">foot.desktop</launchable></component>", id, 96, la, 96);
    check(s_eq(id, "org.codeberg.dnkl.foot") && s_eq(la, "foot"), "parse_metainfo");
    parse_metainfo("<component><id type=\"desktop\">gedit.desktop</id></component>", id, 96, la, 96);
    check(s_eq(id, "gedit") && !la[0], "parse_metainfo legacy id");
    // package databases
    {
        PkgSet s; mem0(&s, sizeof(s)); pk_reset(s, D_ALPINE);
        DbCb::Own own[4]; DbCb c; c.set = &s; c.own = own; c.nown = 0; c.ownmax = 4;
        parse_pkgdb(&c, false, "C:Q1x\nP:foot\nV:1.20.2-r0\nF:usr/share/applications\nR:foot.desktop\n\nP:musl\nV:1.2.5-r9\n\n");
        char v[32];
        check(pk_find(s, "foot", v) && s_eq(v, "1.20.2-r0") && pk_find(s, "musl", nullptr) && !pk_find(s, "nope", nullptr), "alpine db");
        check(c.nown == 1 && s_eq(own[0].did, "foot") && s_eq(own[0].pkg, "foot"), "alpine db owns desktop");
        pk_free(s); pk_reset(s, D_DEBIAN);
        parse_pkgdb(&c, true, "Package: bash\nStatus: install ok installed\nVersion: 5.2-1\n\nPackage: gone\nStatus: deinstall ok config-files\nVersion: 1\n\nPackage: curl\nStatus: install ok installed\nVersion: 8.1\n\n");
        check(pk_find(s, "bash", v) && s_eq(v, "5.2-1") && pk_find(s, "curl", nullptr) && !pk_find(s, "gone", nullptr), "dpkg status");
        pk_free(s);
    }
    {   // the guest's answers
        Collect c; DeskRec d[8]; MetaRec m[8]; c.d = d; c.nd = 0; c.dmax = 8; c.m = m; c.nm = 0; c.mmax = 8;
        parse_vm_apps(c, false, "D|foot|Foot|foot|foot|foot-1.20.2-r0\nD|htop|Htop|htop -x|htop|htop-3.3-r0\nM|org.codeberg.dnkl.foot|foot.desktop\nM|org.x.Other.desktop|\n");
        check(c.nd == 2 && c.nm == 2 && s_eq(c.d[0].pkg, "foot") && s_eq(c.d[0].ver, "1.20.2-r0") && s_eq(c.d[1].exec, "htop -x") && s_eq(c.m[1].id, "org.x.Other"), "vm app lines");
        char rid[96]; resolve_id(c, "foot", rid, 96); check(s_eq(rid, "org.codeberg.dnkl.foot"), "metainfo id by launchable");
        resolve_id(c, "htop", rid, 96); check(s_eq(rid, "desktop:htop"), "fallback id");
    }
    // the built-in list
    {
        Entry* a = (Entry*)KernelHeap::Alloc(sizeof(Entry) * 32); int n = 0;
        add_builtins(a, &n);
        bool all = n >= 10;
        for (int i = 0; i < n; i++) all = all && a[i].where == W_BUILTIN && a[i].id[0] && a[i].name[0] && a[i].exec[0];
        check(all, "built-in apps listed with id, name and launcher");
        bool has_clock = false, has_calc = false, has_set = false;
        for (int i = 0; i < n; i++) { has_clock |= s_eq(a[i].id, "kurono.clock"); has_calc |= s_eq(a[i].id, "kurono.calculator"); has_set |= s_eq(a[i].id, "kurono.settings"); }
        check(has_clock && has_calc && has_set, "built-ins include Clock, Calculator, Settings");
        SerialLogger::Log("[storetest] builtins="); SerialLogger::LogDec(n); SerialLogger::Log("\r\n");
        KernelHeap::Free(a);
    }
    // the whole Rescan on this boot: builtin + kpkg, nothing started
    {
        int n = Rescan(R_BUILTIN | R_KPKG);
        int bi = 0, kp = 0;
        for (int i = 0; i < n; i++) { Entry e; Get(i, &e); if (e.where == W_BUILTIN) bi++; else if (e.where == W_KPKG) kp++; }
        SerialLogger::Log("[storetest] rescan builtin="); SerialLogger::LogDec(bi); SerialLogger::Log(" kpkg="); SerialLogger::LogDec(kp);
        SerialLogger::Log(" kpkg_records="); SerialLogger::LogDec(KpkgRepo::InstalledCount()); SerialLogger::Log("\r\n");
        check(bi >= 10, "rescan finds the built-ins");
        check(kp >= KpkgRepo::InstalledCount(), "every kpkg record is in the list");
        for (int i = 0; i < KpkgRepo::InstalledCount(); i++) {
            const KpkgRepo::Installed* in = KpkgRepo::InstalledAt(i);
            check(in && FindByPkg(W_KPKG, 0, in->name) >= 0 && PkgInstalled(W_KPKG, 0, in->name), "kpkg record found by package");
        }
        check(FindById("kurono.clock") >= 0 && IsInstalled("kurono.calculator", nullptr, 0, nullptr), "lookup by id");
        check(!IsInstalled("org.nothing.Here", "nothing-here", D_ALPINE, "nothing-here"), "an app that is not installed is not found");
        Entry e; int ci = FindById("kurono.clock", &e);
        check(ci >= 0 && e.where == W_BUILTIN && s_pre(e.exec, "kui:"), "built-in entry has a launcher");
        check(Save("/tmp/store_installed.bin"), "installed.bin written");
        KVFS::Unlink("/tmp/store_installed.bin");
    }
    SerialLogger::Log(fails ? "[storetest] unit checks FAIL\r\n" : "[storetest] unit checks PASS\r\n");
    return fails == 0;
}

}  // namespace StoreInstalled
