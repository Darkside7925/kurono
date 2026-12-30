//  devkit: HOMEIN.TAR import, path aliases and the DEVKIT.TAR toolchain pack.
//  see devkit.h.
#include "devkit.h"
#include "kasset.h"
#include "../shell/shell.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"
#include "../fs/datafs.h"
#include "../drivers/serial.h"
#include "../drivers/disklog.h"
#include "../proc/scheduler.h"
#include "claude_host.h"   // the claude launcher shim

namespace {

const int PMAX = 256;   // KVFS_MAX_PATH

int slen(const char* s) { int n = 0; while (s[n]) n++; return n; }
bool starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return false; return true; }
bool seq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

int ap(char* o, int p, int mx, const char* s) {
    while (*s && p < mx - 1) o[p++] = *s++;
    if (mx > 0) o[p < mx ? p : mx - 1] = 0;
    return p;
}
int apd(char* o, int p, int mx, uint64_t v) {
    char t[24]; int n = 0;
    if (!v) t[n++] = '0';
    while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n && p < mx - 1) o[p++] = t[--n];
    if (mx > 0) o[p < mx ? p : mx - 1] = 0;
    return p;
}

uint64_t oct(const uint8_t* f, int n) {
    // gnu base-256 for sizes >= 8 GiB: high bit of the first byte.
    if (f[0] & 0x80) {
        uint64_t v = f[0] & 0x7F;
        for (int i = 1; i < n; i++) v = (v << 8) | f[i];
        return v;
    }
    uint64_t v = 0;
    for (int i = 0; i < n && f[i]; i++) {
        if (f[i] == ' ') continue;
        if (f[i] < '0' || f[i] > '7') break;
        v = v * 8 + (uint64_t)(f[i] - '0');
    }
    return v;
}

// copy a fixed-width, maybe-unterminated header field.
int field(char* dst, int cap, const uint8_t* f, int n) {
    int k = 0;
    while (k < n && f[k] && k < cap - 1) { dst[k] = (char)f[k]; k++; }
    dst[k] = 0;
    return k;
}

// reject absolute names and any ".." component.
bool name_safe(const char* n) {
    if (n[0] == '/') return false;
    const char* s = n;
    while (*s) {
        if (s[0] == '.' && s[1] == '.' && (s[2] == '/' || s[2] == 0)) return false;
        while (*s && *s != '/') s++;
        while (*s == '/') s++;
    }
    return true;
}

// chown the link itself, not what it points at (git lstat()s a repo path
// and calls a root-owned link "dubious ownership").
void set_link_owner(const char* path, int uid, int gid) {
    KVFS::ChownLink(path, (uint16_t)uid, (uint16_t)gid);
}

void parent_mkdirs(const char* full) {
    char dir[PMAX]; int last = -1, i = 0;
    for (; full[i] && i < PMAX - 1; i++) { dir[i] = full[i]; if (full[i] == '/') last = i; }
    if (last > 0) { dir[last] = 0; KVFS::Mkdirs(dir); }
}

}  // namespace

namespace DevKit {

bool Untar(const uint8_t* a, uint64_t len, const char* base, const char* allow,
           bool borrow, TarStats* st, int uid, int gid) {
    TarStats z = { 0, 0, 0, 0, 0 };
    if (!st) st = &z;
    *st = z;
    if (!a || len < 512) return false;
    char longname[PMAX]; longname[0] = 0;
    char longlink[PMAX]; longlink[0] = 0;
    uint64_t pos = 0;
    int n_entries = 0;
    while (pos + 512 <= len) {
        const uint8_t* h = a + pos;
        bool empty = true;
        for (int i = 0; i < 512; i++) if (h[i]) { empty = false; break; }
        if (empty) break;
        // header checksum: a corrupt or truncated archive stops here instead
        // of writing garbage paths.
        uint64_t want = oct(h + 148, 8), got = 0;
        for (int i = 0; i < 512; i++) got += (i >= 148 && i < 156) ? (uint8_t)' ' : h[i];
        if (want != got) {
            SerialLogger::Log("[devkit] tar: bad header checksum, stopping\r\n");
            return n_entries > 0;
        }
        uint64_t size = oct(h + 124, 12);
        char type = (char)h[156];
        uint64_t data = pos + 512;
        uint64_t next = data + ((size + 511) & ~511ull);
        if (data + size > len) { SerialLogger::Log("[devkit] tar: truncated\r\n"); return false; }
        if ((++n_entries & 63) == 0) Scheduler::CondResched();

        if (type == 'L' || type == 'K') {   // gnu long name / long link target
            char* dst = type == 'L' ? longname : longlink;
            uint64_t k = 0;
            while (k < size && k < (uint64_t)PMAX - 1 && a[data + k]) { dst[k] = (char)a[data + k]; k++; }
            dst[k] = 0;
            pos = next;
            continue;
        }
        if (type == 'x' || type == 'g') { pos = next; continue; }   // pax headers: write --format=gnu

        char name[PMAX];
        if (longname[0]) {
            int k = 0; while (longname[k] && k < PMAX - 1) { name[k] = longname[k]; k++; } name[k] = 0;
        } else {
            char pre[160], nm[104];
            field(pre, sizeof(pre), h + 345, 155);
            field(nm, sizeof(nm), h, 100);
            int p = 0;
            bool ustar = h[257] == 'u' && h[258] == 's' && h[259] == 't' && h[260] == 'a' && h[261] == 'r';
            if (ustar && pre[0]) { p = ap(name, p, PMAX, pre); p = ap(name, p, PMAX, "/"); }
            ap(name, p, PMAX, nm);
        }
        char link[PMAX];
        if (longlink[0]) { int k = 0; while (longlink[k] && k < PMAX - 1) { link[k] = longlink[k]; k++; } link[k] = 0; }
        else field(link, PMAX, h + 157, 100);
        longname[0] = 0; longlink[0] = 0;

        const char* nm = name;
        while (nm[0] == '.' && nm[1] == '/') nm += 2;
        int nl = slen(nm);
        if (nl && nm[nl - 1] == '/') name[(nm - name) + nl - 1] = 0;   // drop a trailing slash
        if (!nm[0] || !name_safe(nm) || (allow && allow[0] && !starts(nm, allow))) {
            st->skipped++; pos = next; continue;
        }
        char full[PMAX];
        int fp = ap(full, 0, PMAX, base);
        if (fp == 0 || full[fp - 1] != '/') fp = ap(full, fp, PMAX, "/");
        fp = ap(full, fp, PMAX, nm);
        if (fp >= PMAX - 1) { st->skipped++; pos = next; continue; }   // path too long for kvfs
        uint16_t mode = (uint16_t)(oct(h + 100, 8) & 07777);

        if (type == '5') {
            KVFS::Mkdirs(full, mode ? mode : 0755);
            if (uid >= 0) KVFS::Chown(full, (uint16_t)uid, (uint16_t)gid);
            st->dirs++;
        } else if (type == '0' || type == 0 || type == '7') {
            parent_mkdirs(full);
            if (KVFS::Exists(full) && !KVFS::IsDir(full)) KVFS::Unlink(full);
            int rc = borrow ? KVFS::WriteFileStatic(full, a + data, (uint32_t)size)
                            : KVFS::WriteFile(full, a + data, (uint32_t)size);
            if (rc < 0) { st->skipped++; pos = next; continue; }
            KVFS::Chmod(full, mode ? mode : 0644);
            if (uid >= 0) KVFS::Chown(full, (uint16_t)uid, (uint16_t)gid);
            st->files++; st->bytes += size;
        } else if (type == '2' || type == '1') {
            // a hardlink names another archive member; kvfs has no hardlinks, so
            // it becomes a symlink to that member's absolute path.
            char tgt[PMAX];
            if (type == '1') {
                const char* l = link; while (l[0] == '.' && l[1] == '/') l += 2;
                if (!name_safe(l)) { st->skipped++; pos = next; continue; }
                int tp = ap(tgt, 0, PMAX, base);
                if (tp == 0 || tgt[tp - 1] != '/') tp = ap(tgt, tp, PMAX, "/");
                ap(tgt, tp, PMAX, l);
            } else {
                ap(tgt, 0, PMAX, link);
            }
            parent_mkdirs(full);
            if (KVFS::Exists(full) && !KVFS::IsDir(full)) KVFS::Unlink(full);
            KVFS::Symlink(full, tgt);
            if (uid >= 0) set_link_owner(full, uid, gid);
            st->links++;
        } else {
            st->skipped++;   // devices, fifos: not in our archives
        }
        pos = next;
    }
    return true;
}

}  // namespace DevKit

namespace {

const char kStampPath[] = "/home/user/.kurono/import.stamp";
const char kAliasPath[] = "/home/user/.kurono/aliases";

// the stamp member inside the archive (first entry by construction, but any
// position works). returns its length, -1 if absent.
int find_stamp(const uint8_t* a, uint64_t len, char* out, int cap) {
    uint64_t pos = 0;
    while (pos + 512 <= len) {
        const uint8_t* h = a + pos;
        if (!h[0]) return -1;
        uint64_t size = oct(h + 124, 12);
        char nm[104]; field(nm, sizeof(nm), h, 100);
        const char* n = nm; while (n[0] == '.' && n[1] == '/') n += 2;
        if (seq(n, "home/user/.kurono/import.stamp") && pos + 512 + size <= len) {
            int k = 0;
            while ((uint64_t)k < size && k < cap - 1 && a[pos + 512 + k] != '\n') { out[k] = (char)a[pos + 512 + k]; k++; }
            out[k] = 0;
            return k;
        }
        pos += 512 + ((size + 511) & ~511ull);
    }
    return -1;
}

void apply_aliases() {
    static char buf[4096];
    if (!KVFS::Exists(kAliasPath)) return;
    int n = KVFS::ReadFile(kAliasPath, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = 0;
    int made = 0;
    char* s = buf;
    while (*s) {
        char* e = s; while (*e && *e != '\n') e++;
        char save = *e; *e = 0;
        char* ln = s; while (*ln == ' ') ln++;
        char* sp = ln; while (*sp && *sp != ' ') sp++;
        if (*ln && *ln != '#' && *sp) {
            *sp = 0;
            char* tgt = sp + 1; while (*tgt == ' ') tgt++;
            // only under /mnt: an alias must never shadow a system path.
            if (starts(ln, "/mnt/") && name_safe(ln + 1) && tgt[0] == '/' && !KVFS::Exists(ln)) {
                parent_mkdirs(ln);
                if (KVFS::Symlink(ln, tgt) >= 0) {
                    // the alias belongs to whoever owns its target (the user).
                    KVFSStatInfo t;
                    if (KVFS::StatInfo(tgt, &t, false) == KVFS_OK) set_link_owner(ln, (int)t.uid, (int)t.gid);
                    made++;
                }
            }
        }
        *e = save;
        s = *e ? e + 1 : e;
    }
    if (made) {
        SerialLogger::Log("[devkit] path aliases: ");
        SerialLogger::LogDec(made);
        SerialLogger::Log("\r\n");
    }
}

// /system/bin/claude before the 300 mb image is loaded: a launcher, so `claude`
// works from any linux shell (bash, busybox sh, a claude Bash tool) in the
// caller's directory, which `claude --resume <id>` needs to find the session's
// project. it asks the kernel to load the image (claudeload), which replaces
// this file with the real binary, then execs it.
const char kClaudeShim[] =
    "#!/system/bin/sh\n"
    "# kurono claude launcher: loads the CLAUDE image on first use, then runs it here (satoru)\n"
    "if [ -n \"$KURONO_CLAUDE_SHIM\" ]; then echo 'claude: the image did not load (run: kcmd claudeload)' >&2; exit 127; fi\n"
    "export KURONO_CLAUDE_SHIM=1\n"
    "kcmd claudeload >&2\n"
    "exec /system/bin/claude-real \"$@\"\n";

bool is_shim(const char* path) {
    char h[24];
    int n = KVFS::Exists(path) ? KVFS::ReadFile(path, h, sizeof(h) - 1) : -1;
    if (n < 2) return false;
    h[n] = 0;
    return h[0] == '#' && h[1] == '!';
}

// the KFS store keeps no owners, so a restored /home/user came back root-owned
// and git refused every repository in it after a reboot ("detected dubious
// ownership", persistence test pb). give root-owned entries under /home/user
// back to the user each boot; anything another uid owns is left alone. a boot
// time walk, before any user program runs.
int own_tree(KVFSNode* n, int depth) {
    if (!n || depth > 64) return 0;
    int c = 0;
    if (n->perms.uid == 0) { n->perms.uid = 1000; n->perms.gid = 1000; c++; }
    if (n->type == KVFS_DIR && n->children)
        for (int i = 0; i < n->child_count; i++) c += own_tree(n->children[i], depth + 1);
    return c;
}
// on the data volume one walk is enough: a new file there takes its directory's
// owner. the home itself goes last, so a walk cut short runs again
bool own_vol(void* ctx, const char* p, const KVFSEntry&, int) {
    KVFSStatInfo s;
    if (KVFS::StatInfo(p, &s, true) == KVFS_OK && s.uid == 0 && KVFS::ChownLink(p, 1000, 1000) == KVFS_OK) ++*(int*)ctx;
    return true;
}
void home_owner_fix() {
    if (!KVFS::Exists("/home/user")) return;   // a fresh install before its first account
    if (VfsWalk::OnMount("/home/user")) {
        KVFSStatInfo s;
        if (DataFs::ReadOnly() || KVFS::StatInfo("/home/user", &s, false) != KVFS_OK || s.uid != 0) return;
        int c = 0;
        int r = VfsWalk::Walk("/home/user", VfsWalk::WALK_STAY_MOUNT, own_vol, &c);
        if (r == 0) KVFS::Chown("/home/user", 1000, 1000);
        SerialLogger::Log("[devkit] /home/user on the data volume: ");
        SerialLogger::LogDec(c);
        SerialLogger::Log(r == 0 ? " root-owned entries given back to the user\r\n" : " entries, walk cut short\r\n");
        return;
    }
    KVFSNode* h = KVFS::ResolveNoFollow("/home/user");
    if (!h || h->type != KVFS_DIR) return;
    int c = own_tree(h, 0);
    if (c) {
        SerialLogger::Log("[devkit] /home/user: ");
        SerialLogger::LogDec(c);
        SerialLogger::Log(" root-owned entries given back to the user\r\n");
    }
}

const char kDevkitDir[] = "/system/devkit";
volatile bool g_installed = false;

}  // namespace

namespace DevKit {

void LayClaudeShim() {
    if (KVFS::Exists("/system/bin/claude") || !ClaudeHost::Installed()) return;
    KVFS::Mkdirs("/system/bin");
    KVFS::WriteFileStatic("/system/bin/claude", (const uint8_t*)kClaudeShim, (uint32_t)(sizeof(kClaudeShim) - 1));
    KVFS::Chmod("/system/bin/claude", 0755);
}

void BootImport() {
    uint64_t sz = 0;
    if (DiskLog::StatRootFile("HOMEIN  TAR", &sz) == 0 && sz >= 1024) {
        const uint8_t* a = KAsset::Data("HOMEIN  TAR", nullptr, nullptr);
        if (a) {
            char stamp[80], have[80];
            int sl = find_stamp(a, sz, stamp, sizeof(stamp));
            int hl = -1;
            if (KVFS::Exists(kStampPath)) {
                hl = KVFS::ReadFile(kStampPath, have, sizeof(have) - 1);
                if (hl >= 0) { have[hl] = 0; for (int i = 0; have[i]; i++) if (have[i] == '\n') { have[i] = 0; break; } }
            }
            if (sl <= 0) {
                SerialLogger::Log("[devkit] HOMEIN.TAR has no home/user/.kurono/import.stamp: not imported\r\n");
            } else if (hl > 0 && seq(stamp, have)) {
                SerialLogger::Log("[devkit] HOMEIN.TAR already imported (stamp ");
                SerialLogger::Log(stamp); SerialLogger::Log(")\r\n");
            } else {
                TarStats st;
                bool ok = Untar(a, sz, "/", "home/user/", false, &st, 1000, 1000);   // user
                SerialLogger::Log(ok ? "[devkit] HOMEIN.TAR imported into /home/user: " : "[devkit] HOMEIN.TAR import FAILED after ");
                SerialLogger::LogDec(st.files); SerialLogger::Log(" files, ");
                SerialLogger::LogDec(st.dirs); SerialLogger::Log(" dirs, ");
                SerialLogger::LogDec(st.links); SerialLogger::Log(" links, ");
                SerialLogger::LogDec((int)(st.bytes >> 10)); SerialLogger::Log(" KB, skipped ");
                SerialLogger::LogDec(st.skipped); SerialLogger::Log(" (stamp ");
                SerialLogger::Log(stamp); SerialLogger::Log(")\r\n");
            }
            KAsset::Release("HOMEIN  TAR");
        }
    }
    home_owner_fix();
    apply_aliases();
    LayClaudeShim();
}

bool Installed() { return g_installed || KVFS::Exists("/system/devkit/bin/gcc"); }

bool Install(char* msg, int mx) {
    int p = 0;
    if (Installed()) { ap(msg, 0, mx, "devkit: already installed in /system/devkit\n"); return true; }
    uint32_t sz = KAsset::Size("DEVKIT  TAR", nullptr, nullptr);
    if (!sz) {
        p = ap(msg, p, mx, "devkit: no DEVKIT.TAR on the KURONO partition (");
        p = ap(msg, p, mx, DiskLog::RootFileMsg(DiskLog::StatRootFile("DEVKIT  TAR", nullptr)));
        ap(msg, p, mx, "). copy build/pack/DEVKIT.TAR there.\n");
        return false;
    }
    const uint8_t* a = KAsset::Data("DEVKIT  TAR", nullptr, nullptr);
    if (!a) { ap(msg, 0, mx, "devkit: reading DEVKIT.TAR failed\n"); return false; }
    // the archive stays loaded: every file points into it (no second copy of
    // ~150 mb on the heap). members are "devkit/...".
    TarStats st;
    bool ok = Untar(a, sz, "/system", "devkit/", true, &st);
    // link every devkit tool into /system/bin (linux /usr/bin and /bin), never
    // over a name that is already there (busybox applets stay).
    int links = 0;
    static const char* kTools[] = {
        "gcc", "g++", "cc", "c++", "cpp", "as", "ld", "ar", "nm", "ranlib", "strip",
        "objdump", "objcopy", "readelf", "addr2line", "size", "strings", "c++filt",
        "gdb", "make", "nasm", "file", "nano", "jq", "rg", "ldd", "pkg-config", "python3", "ctags", "k", nullptr
    };
    for (int i = 0; kTools[i]; i++) {
        char src[96], dst[96];
        int s = ap(src, 0, sizeof(src), "/system/devkit/bin/"); ap(src, s, sizeof(src), kTools[i]);
        int d = ap(dst, 0, sizeof(dst), "/system/bin/"); ap(dst, d, sizeof(dst), kTools[i]);
        if (!KVFS::Exists(src)) continue;
        if (KVFS::Exists(dst)) {
            // busybox's strings applet loses to binutils' real one.
            if (!seq(kTools[i], "strings")) continue;
            KVFS::Unlink(dst);
        }
        if (KVFS::Symlink(dst, src) >= 0) links++;
    }
    // strace needs ptrace, which kurono does not implement yet (ENOSYS): the real
    // one starts, cannot attach, and hangs where even timeout's SIGTERM does not
    // reach it, taking the calling shell with it. the PATH name explains instead;
    // KURONO_STRACE_FORCE=1 still runs /system/devkit/bin/strace.
    if (KVFS::Exists("/system/devkit/bin/strace") && !KVFS::Exists("/system/bin/strace")) {
        KVFS::WriteString("/system/bin/strace",
            "#!/system/bin/sh\n"
            "# kurono: strace needs ptrace, not implemented yet (satoru)\n"
            "if [ -n \"$KURONO_STRACE_FORCE\" ]; then exec /system/devkit/bin/strace \"$@\"; fi\n"
            "echo 'strace: Kurono has no ptrace yet, so strace cannot attach (it would hang).' >&2\n"
            "echo 'Use the kernel syscall trace instead (boot flag kurono.sctrace=1, read with dmesg).' >&2\n"
            "exit 1\n");
        KVFS::Chmod("/system/bin/strace", 0755);
        links++;
    }
    g_installed = ok;
    p = ap(msg, p, mx, ok ? "devkit: installed in /system/devkit: " : "devkit: install FAILED after ");
    p = apd(msg, p, mx, (uint64_t)st.files); p = ap(msg, p, mx, " files, ");
    p = apd(msg, p, mx, (uint64_t)st.links); p = ap(msg, p, mx, " links, ");
    p = apd(msg, p, mx, st.bytes >> 20); p = ap(msg, p, mx, " MB, ");
    p = apd(msg, p, mx, (uint64_t)links); p = ap(msg, p, mx, " tools on PATH");
    ap(msg, p, mx, "\n");
    SerialLogger::Log("[devkit] "); SerialLogger::Log(msg);
    return ok;
}

}  // namespace DevKit

namespace {

// claudeload: load the CLAUDE image into /system/bin/claude (what the `claude`
// command does before it runs it), for the launcher shim above.
int cmd_claudeload(KuronoShell*, int, const char**, char* out, int mx) {
    char msg[200]; msg[0] = 0;
    bool ok = ClaudeHost::EnsureLoadedForShim(msg, sizeof(msg));
    if (!ok) {
        if (!KVFS::Exists("/system/bin/claude")) DevKit::LayClaudeShim();
        int p = ap(out, 0, mx, msg[0] ? msg : "claude: the image did not load");
        return ap(out, p, mx, "\n");
    }
    out[0] = 0;
    // the devkit lives in RAM and was gone after every reboot (persistence test
    // pb): a claude session gets it back with its first start. quiet; nothing
    // happens without DEVKIT.TAR on the KURONO partition.
    if (!DevKit::Installed() && KAsset::Has("DEVKIT  TAR", nullptr, nullptr)) {
        char dm[200]; dm[0] = 0;
        DevKit::Install(dm, sizeof(dm));
    }
    return 0;
}

int cmd_devkit(KuronoShell*, int argc, const char** argv, char* out, int mx) {
    const char* sub = argc >= 2 ? argv[1] : "status";
    if (seq(sub, "install")) { DevKit::Install(out, mx); return slen(out); }
    int p = 0;
    if (seq(sub, "status")) {
        p = ap(out, p, mx, DevKit::Installed() ? "devkit: installed in /system/devkit\n"
                                               : "devkit: not installed (run: devkit install)\n");
        uint64_t sz = 0;
        if (DiskLog::StatRootFile("DEVKIT  TAR", &sz) == 0) {
            p = ap(out, p, mx, "  DEVKIT.TAR on the KURONO partition: ");
            p = apd(out, p, mx, sz >> 20); p = ap(out, p, mx, " MB\n");
        } else {
            p = ap(out, p, mx, "  no DEVKIT.TAR on the KURONO partition\n");
        }
        p = ap(out, p, mx, KVFS::Exists(kStampPath) ? "  HOMEIN import stamp present\n" : "  no HOMEIN import yet\n");
        return p;
    }
    return ap(out, 0, mx, "usage: devkit status | install\n");
}

}  // namespace

namespace DevKit {
void RegisterShellCommands(void*) {
    KuronoShell::RegisterCommand("devkit", "devkit status|install (toolchain pack)", ENV_AUTO, "system", cmd_devkit);
    KuronoShell::RegisterCommand("claudeload", "load the CLAUDE image for a claude started from a shell", ENV_AUTO, "apps", cmd_claudeload);
}
}  // namespace DevKit

// end of file.
