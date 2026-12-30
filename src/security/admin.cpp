//  kurono os - admin gate implementation
//  see admin.h. the gate sits in front of every operation that would
//  otherwise be available to a normal ring-3 user: system-path writes, raw
//  block devices, killing processes you do not own, the kld broker and the
//  /dev/kexec kernel-command bridge.
#include "admin.h"
#include "ken.h"
#include "ksa.h"
#include "../hyper/load.h"
#include "../hyper/ask_text.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"
#include "../system/logging.h"
#include "../fs/kvfs.h"
#include "../fs/mount_table.h"
#include "../fs/pathbuf.h"     // mount-aware realpath for PathNeedsElevation
#include "../system/user_mgmt.h"   // standard vs administrator accounts
#include "../system/kos.h"         // kos per sub-command gate
#include "../shell/shell.h"        // ExpandVars: gate what will really run
#include "../system/ui_config.h"   // security.ask_admin, the switch
#include "../linux/ls_seccomp.h"   // a filtered program is shut in
#include "../store/app_sandbox.h"  // so is a sealed one
#include "../packages/pkgmgr.h"    // is the unsigned installer on
#include "../ui/notification.h"    // a prompt nobody answered says so

extern bool ls_boot_flag(const char* token);

namespace {

bool g_enforce = true;   // kurono.ken.enforce
bool g_ask = true;       // Settings: ask before changes to the system

// one approval lasts a few seconds: enough for a batch of writes, short
// enough that a process cannot sit elevated for its whole lifetime.
constexpr uint32_t ADMIN_GRANT_MS = 15000;
constexpr int ADMIN_DETAIL_MAX = 4608;   // carries a whole path (4096) and its action

struct Grant {
    uint64_t until_ms;
};
Grant g_grants[LINUX_MAX_PROCS];

uint64_t now_ms() { return Timer::GetRealMs64(); }

int cur_index() {
    int i = LinuxSyscall::GetCurrentIndex();
    return (i >= 0 && i < LINUX_MAX_PROCS) ? i : -1;
}

bool has_grant() {
    int i = cur_index();
    return i >= 0 && g_grants[i].until_ms > now_ms();
}

void grant_index(int i, uint32_t ms) {
    if (i < 0 || i >= LINUX_MAX_PROCS) return;
    g_grants[i].until_ms = now_ms() + ms;
}

bool starts(const char* s, const char* p) {
    if (!s || !p) return false;
    int i = 0;
    while (p[i]) { if (s[i] != p[i]) return false; i++; }
    return true;
}

bool same_str(const char* a, const char* b) {
    if (!a || !b) return false;
    int i = 0;
    while (a[i] && b[i]) { if (a[i] != b[i]) return false; i++; }
    return a[i] == 0 && b[i] == 0;
}

bool is_under(const char* path, const char* dir) {
    int n = 0; while (dir[n]) n++;
    if (!starts(path, dir)) return false;
    return path[n] == 0 || path[n] == '/' || dir[n - 1] == '/';
}

// lexical path cleanup: collapse repeated slashes and resolve "." and "..".
// the gate must judge the path kvfs will open, not the spelling a process
// handed the syscall.
void path_canonical(const char* in, char* out, int max) {
    if (max <= 0) return;
    out[0] = 0;
    if (!in || !in[0]) return;
    int p = 0;
    if (in[0] != '/' && p < max - 1) out[p++] = '/';
    int i = 0;
    while (in[i]) {
        while (in[i] == '/') i++;
        if (!in[i]) break;
        int b = i;
        while (in[i] && in[i] != '/') i++;
        int n = i - b;
        if (n == 1 && in[b] == '.') continue;
        if (n == 2 && in[b] == '.' && in[b + 1] == '.') {
            while (p > 0 && out[p - 1] != '/') p--;
            if (p > 0) p--;
            continue;
        }
        if (p < max - 1) out[p++] = '/';
        for (int k = 0; k < n && p < max - 1; k++) out[p++] = in[b + k];
    }
    if (p == 0 && max > 1) out[p++] = '/';
    out[p] = 0;
}

// rebuild the absolute path of a kvfs node after symlinks have been followed.
//
bool kvfs_node_path(KVFSNode* n, char* out, int max) {
    if (!n || max <= 1) return false;
    const char* parts[48];
    int np = 0;
    while (n && n->parent) {
        if (np >= 48) return false;
        parts[np++] = n->name;
        n = n->parent;
    }
    if (!n) return false;
    int p = 0;
    out[p++] = '/';
    for (int i = np - 1; i >= 0; i--) {
        if (p > 1 && p < max - 1) out[p++] = '/';
        for (const char* q = parts[i]; *q && p < max - 1; q++) out[p++] = *q;
    }
    out[p] = 0;
    return true;
}

// the real target of a path: kvfs resolves every symlink component, so this is
// what an open/write will actually touch. an existing path maps to its node;
// a new file maps to its parent directory plus the leaf name. returns false
// when kvfs has no node for it (ext4 or a not-yet-created tree).
bool kvfs_realpath(const char* canon, char* out, int max) {
    if (!canon || !canon[0] || max <= 1) return false;
    // mount-aware first: resolve through the mount table, following symlinks
    // inside volumes (40 hops); an absolute target re-enters the table from the
    // root.  A hit returns the resolved canonical full path when the node (or
    // its parent, for a new leaf) exists; a miss falls through to KVFS with the
    // resolved path (a volume symlink may have pointed into KVFS).
    PathBuf resolved;
    if (!resolved.ok()) return false;
    const char* use = canon;
    if (MountTable::Any()) {
        KMountPath mp;
        int mr = MountTable::Resolve(canon, true, &mp);
        if (mr < 0) return false;
        if (mp.hit) {
            bool ok = MountTable::VolExists(mp.m, mp.rest);
            if (!ok) {
                PathBuf pr;
                if (!pr.ok()) return false;
                int n = 0; while (mp.rest[n] && n < pr.cap - 1) { pr[n] = mp.rest[n]; n++; }
                pr[n] = 0;
                while (n > 1 && pr[n - 1] == '/') pr[--n] = 0;
                int slash = -1;
                for (int i = n - 1; i >= 0; i--) if (pr[i] == '/') { slash = i; break; }
                if (slash >= 0) {
                    if (slash == 0) { pr[0] = '/'; pr[1] = 0; } else pr[slash] = 0;
                    ok = MountTable::VolIsDir(mp.m, pr);
                }
            }
            if (!ok) return false;
            int p = 0;
            while (mp.full[p] && p < max - 1) { out[p] = mp.full[p]; p++; }
            out[p] = 0;
            return true;
        }
        if (mp.full[0]) {
            // a volume symlink pointed out of the mount: the resolved target is
            // what the write would touch, even if it does not exist yet.
            bool same = true;
            for (int i = 0; canon[i] || mp.full[i]; i++) {
                if (canon[i] != mp.full[i]) { same = false; break; }
            }
            if (!same) {
                int p2 = 0;
                while (mp.full[p2] && p2 < max - 1) { out[p2] = mp.full[p2]; p2++; }
                out[p2] = 0;
                return true;
            }
        }
        int p = 0;
        while (mp.full[p] && p < resolved.cap - 1) { resolved[p] = mp.full[p]; p++; }
        resolved[p] = 0;
        use = resolved;
    }
    KVFSNode* n = KVFS::Resolve(use);
    if (n) return kvfs_node_path(n, out, max);

    PathBuf parent;
    if (!parent.ok()) return false;
    int len = 0; while (use[len]) len++;
    int slash = -1;
    for (int i = len - 1; i >= 0; i--) if (use[i] == '/') { slash = i; break; }
    if (slash < 0) return false;
    const char* leaf = use + slash + 1;
    if (!leaf[0]) return false;
    int pl = slash > 0 ? slash : 1;
    if (pl >= parent.cap) return false;
    for (int i = 0; i < pl; i++) parent[i] = use[i];
    parent[pl] = 0;
    KVFSNode* pn = KVFS::Resolve(parent);
    if (!pn || !pn->is_dir()) return false;
    PathBuf base;
    if (!base.ok() || !kvfs_node_path(pn, base, base.cap)) return false;
    int p = 0;
    while (base[p] && p < max - 1) { out[p] = base[p]; p++; }
    if (p > 1 && p < max - 1) out[p++] = '/';
    for (int i = 0; leaf[i] && p < max - 1; i++) out[p++] = leaf[i];
    out[p] = 0;
    return true;
}

// paths a normal user may write. everything else under a system root needs
// elevation. this is deliberately path based: kvfs does not enforce the unix
// mode bits on a per-syscall basis, and seed files are root-owned.
bool ends_with(const char* s, const char* suf) {
    int n = 0; while (s && s[n]) n++;
    int m = 0; while (suf && suf[m]) m++;
    if (m > n) return false;
    for (int i = 0; i < m; i++) if (s[n - m + i] != suf[i]) return false;
    return true;
}

bool allowed_path(const char* p) {
    if (!p || !p[0]) return true;
    // the package manager's own records are never open to everybody
    static const char* const kpkg[] = { "/var/cache/kpkg", "/system/var/cache/kpkg",
                                        "/kurono/system/var/cache/kpkg", "/kurono/var/cache/kpkg" };
    for (const char* k : kpkg) if (is_under(p, k)) return false;
    // fontconfig refreshes its per-directory cache marker in place; it is a
    // dotfile, not system policy, and firefox refuses to start if the unlink is
    // denied.
    if (ends_with(p, "/.uuid") || ends_with(p, ".uuid")) return true;
    // user data + scratch space
    if (is_under(p, "/home") || is_under(p, "/tmp") || is_under(p, "/mnt")) return true;
    if (is_under(p, "/kurono/user") || is_under(p, "/kurono/runtime")) return true;
    // /dev entries are device nodes, not policy files; the dangerous raw-block
    // open is gated separately in sys_open before this policy is consulted.
    if (is_under(p, "/system/dev") || is_under(p, "/dev")) return true;
    // runtime + cache (wayland sockets, fontconfig cache, app scratch). the
    // /kurono/system spellings are the same directories after the canonical
    // /system symlink is followed, so both forms count as writable.
    if (is_under(p, "/system/run") || is_under(p, "/system/tmp")) return true;
    if (is_under(p, "/system/var/cache") || is_under(p, "/system/var/tmp")) return true;
    // on a data volume /var is a directory of its own, not a name for /system/var.
    // what lies inside the two, not the two themselves
    if (starts(p, "/var/cache/") || starts(p, "/var/tmp/")) return true;
    if (is_under(p, "/system/log")) return true;
    if (is_under(p, "/kurono/system/run") || is_under(p, "/kurono/system/tmp")) return true;
    if (is_under(p, "/kurono/system/var/cache") || is_under(p, "/kurono/system/var/tmp")) return true;
    if (is_under(p, "/kurono/system/log") || is_under(p, "/kurono/system/dev")) return true;
    if (is_under(p, "/kurono/runtime") || is_under(p, "/kurono/var/log") ||
        is_under(p, "/kurono/var/cache") || is_under(p, "/kurono/var/tmp")) return true;
    // everything else is system state
    return false;
}

bool protected_path(const char* p) {
    if (!p || !p[0]) return false;
    if (allowed_path(p)) return false;
    // a path is protected when it names a system root. a bare relative name
    // is resolved by the syscall layer before it reaches here.
    static const char* roots[] = {
        "/system", "/kurono", "/apps", "/boot", "/root", "/opt", "/linux",
        "/windows", "/etc", "/usr", "/bin", "/sbin", "/lib", "/lib64",
        "/var", "/proc", "/sys", "/dev", "/",
        nullptr
    };
    for (int i = 0; roots[i]; i++) {
        const char* r = roots[i];
        if (r[0] == '/' && r[1] == 0) continue;   // never treat everything as protected
        if (is_under(p, r)) return true;
    }
    return false;
}

// called with the kls held (all syscall paths). release it around the modal
// so other cpus are not serialized behind a human decision.
struct KlsRelax {
    int depth = 0;
    KlsRelax()  { depth = LinuxSyscall::KlsDropAll(); }
    ~KlsRelax() { LinuxSyscall::KlsRestore(depth); }
};

// the kernel swap's own command line, not a path or text that merely mentions it, and
// exactly one command: no pipe or other shell control outside quotes.
bool kernel_swap_line(const char* line) {
    if (!line) return false;
    const char* p = line;
    while (*p == ' ' || *p == '\t') p++;
    static const char* const tok[] = { "kos", "swap", "kernel" };
    for (int i = 0; i < 3; i++) {
        for (const char* t = tok[i]; *t; t++) if (*p++ != *t) return false;
        if (i < 2) { if (*p != ' ' && *p != '\t') return false; while (*p == ' ' || *p == '\t') p++; }
    }
    if (*p && *p != ' ' && *p != '\t') return false;
    char quote = 0;
    for (; *p; p++) {
        const char c = *p;
        if (quote) { if (c == quote) quote = 0; continue; }
        if (c == '\'') { quote = c; continue; }
        if (c == '"') { quote = c; continue; }
        if (c == ';' || c == '|' || c == '&' || c == '<' || c == '>' ||
            c == '`' || c == '$' || c == '(' || c == ')' || c == '\\' || c == '\n' || c == '\r')
            return false;
    }
    return quote == 0;
}
bool starts_with(const char* s, const char* p) {
    if (!s || !p) return false;
    while (*p) { if (*s != *p) return false; s++; p++; }
    return true;
}

void copy_cmd(char* dst, int cap, const char* s) {
    if (cap <= 0) return;
    int i = 0;
    for (; s && s[i] && i < cap - 1; i++) dst[i] = s[i];
    dst[i] = 0;
}

// the kernel's category of an action, for the prompt's sentence and icon. it is
// decided from the gate's own action and the request, never by the program.
KSACategory classify_command(const char* line, KSACategory fallback) {
    if (!line) return fallback;
    while (*line == ' ' || *line == '\t') line++;
    char w[24]; int n = 0;
    while (line[n] && line[n] != ' ' && line[n] != '\t' && n < 23) { w[n] = line[n]; n++; }
    w[n] = 0;
    auto is = [&](const char* s) { return same_str(w, s); };
    auto after = [&]() { const char* p = line + n; while (*p == ' ' || *p == '\t') p++; return p; };
    auto sub = [&](char* out, int cap) {
        const char* p = after(); int k = 0;
        while (p[k] && p[k] != ' ' && p[k] != '\t' && k < cap - 1) { out[k] = p[k]; k++; }
        out[k] = 0;
    };
    auto has = [&](const char* s) {
        for (const char* p = line; *p; p++) {
            int i = 0; while (s[i] && p[i] == s[i]) i++;
            if (!s[i]) return true;
        }
        return false;
    };
    // more than one command in the line: no sentence can speak for all of them
    for (const char* p = line; *p; p++)
        if (*p == ';' || *p == '&' || *p == '|' || *p == '`' || *p == '\n' || (*p == '$' && p[1] == '(')) return KSA_CAT_UNKNOWN;
    if (is("kpkg")) return KSA_CAT_PACKAGES;
    if (is("amdo") || is("sudo") || is("su") || is("supr") || is("ken")) return KSA_CAT_ADMIN;
    if (is("shutdown") || is("reboot") || is("poweroff") || is("halt")) return KSA_CAT_BOOT;
    if (is("sgdisk") || is("fdisk") || is("parted") || is("mkfs") || is("dd") ||
        is("mount") || is("umount") || is("blkdiscard") || is("wipefs") || is("losetup")) return KSA_CAT_DISK;
    if (is("grub-install") || is("update-grub")) return KSA_CAT_BOOT;
    if (is("kos")) {
        char s[20]; sub(s, sizeof(s));
        if (same_str(s, "boot") || same_str(s, "kernel") || same_str(s, "swap") ||
            same_str(s, "reboot") || same_str(s, "recovery")) return KSA_CAT_BOOT;
        if (same_str(s, "set")) return KSA_CAT_SETTINGS;
        if (same_str(s, "wifi")) return KSA_CAT_SETTINGS;
        return KSA_CAT_UNKNOWN;
    }
    if (is("kcmd") || is("kinit") || is("kctl")) {
        // the command that will really run is what kcmd / kinit are asked to do
        char s[20]; sub(s, sizeof(s));
        if (is("kinit") || is("kctl")) {
            static const char* bootv[] = { "start", "stop", "restart", "enable", "disable", nullptr };
            for (int i = 0; bootv[i]; i++) if (same_str(s, bootv[i])) return KSA_CAT_BOOT;
        }
    }
    if (is("useradd") || is("adduser") || is("userdel") || is("usermod") || is("passwd")) return KSA_CAT_ACCOUNTS;
    if (is("chmod") || is("chown") || is("mv") || is("cp") || is("rm") || is("rmdir") ||
        is("mkdir") || is("ln") || is("touch") || is("chattr") || is("shred") || is("tee")) {
        if (has("/etc") || has("/system") || has("/usr") || has("/boot")) return KSA_CAT_SYSTEM_FILE;
        if (has("/dev/")) return KSA_CAT_DISK;
    }
    if (has(" /dev/nvme") || has(" /dev/sd") || has(" /dev/sata") || has(" /dev/usb")) return KSA_CAT_DISK;
    if (has(">/etc") || has("> /etc") || has(">/system") || has("> /system")) return KSA_CAT_SYSTEM_FILE;
    return fallback;
}

KSACategory classify_action(const char* action, const char* detail, bool* hard, char* cmd, int cap) {
    *hard = false;
    char none[2];
    if (!cmd || cap <= 0) { cmd = none; cap = 1; }   // no memory for the text
    cmd[0] = 0;
    const char* d = detail ? detail : "";
    if (same_str(action, "system settings")) {
        if (starts_with(d, "turn the disk write guard off")) {
            *hard = true;
            copy_cmd(cmd, cap, "disk.guard = 0");
            return KSA_CAT_DISK_GUARD;
        }
        if (starts_with(d, "user.setadmin")) {
            *hard = true;
            copy_cmd(cmd, cap, d);
            return KSA_CAT_ACCOUNT_RIGHTS;
        }
        copy_cmd(cmd, cap, d);
        if (starts_with(d, "pkg.")) return KSA_CAT_PACKAGES;
        if (starts_with(d, "up.") || starts_with(d, "grub.") || starts_with(d, "boot.")) return KSA_CAT_BOOT;
        if (starts_with(d, "user.")) return KSA_CAT_ACCOUNTS;
        if (starts_with(d, "bk.") || starts_with(d, "store.") ||
            starts_with(d, "move your files") || starts_with(d, "make the file") ||
            starts_with(d, "let My Linux")) return KSA_CAT_DISK;
        if (starts_with(d, "display.") || starts_with(d, "bt.") || starts_with(d, "wifi.") ||
            starts_with(d, "audio.") || starts_with(d, "nt.") || starts_with(d, "cam.") ||
            starts_with(d, "mic.") || starts_with(d, "turn the camera") ||
            starts_with(d, "turn the microphone") || starts_with(d, "forget the no") ||
            starts_with(d, "let an app use") || starts_with(d, "ksa.") ||
            starts_with(d, "security.")) return KSA_CAT_SETTINGS;
        return KSA_CAT_UNKNOWN;
    }
    if (same_str(action, "system path write")) {
        const char* c = d;
        if (starts_with(d, "open for write: ")) c = d + 16;
        copy_cmd(cmd, cap, c);
        return KSA_CAT_SYSTEM_FILE;
    }
    if (same_str(action, "raw block device") || same_str(action, "mount a partition") ||
        same_str(action, "allow writes to a Linux partition") || same_str(action, "install Kurono OS") ||
        same_str(action, "repair the partition table")) {
        copy_cmd(cmd, cap, d);
        return KSA_CAT_DISK;
    }
    if (same_str(action, "terminal command") || same_str(action, "agent command")) {
        copy_cmd(cmd, cap, d);
        // the same dangerous switches, thrown from a command line
        for (const char* p = d; *p; p++) {
            if (starts_with(p, "security.ask_admin")) { *hard = true; return KSA_CAT_STOP_ASKING; }
            if (starts_with(p, "disk.guard")) { *hard = true; return KSA_CAT_DISK_GUARD; }
        }
        return classify_command(d, KSA_CAT_UNKNOWN);
    }
    if (same_str(action, "change process identity")) { copy_cmd(cmd, cap, d); return KSA_CAT_ADMIN; }
    copy_cmd(cmd, cap, d);
    return KSA_CAT_UNKNOWN;
}

bool run_prompt(const char* detail, bool* timed_out, const char* title = nullptr, bool swap_style = false, bool* restarted = nullptr,
                KSACategory category = KSA_CAT_UNKNOWN, bool hold = false, const char* command = nullptr,
                uint32_t below = 0 /* what the hypervisor is asked, see Hyper::WhatIs */) {
    KSARequest req;
    char prog[96];
    AdminGate::CallerProgram(prog, sizeof(prog));
    req.program   = prog;
    req.swap_kernel = swap_style;
    req.category  = category;
    req.hold_allow = hold;
    req.command   = command;
    req.what      = below;
    req.title     = title ? title : "Administrator Approval";
    req.deny_default = title != nullptr;   // switching the questions off: Enter says no
    req.detail    = detail ? detail : "An application wants to make a privileged change.";
    req.username  = "root";
    req.want_cred = false;   // consent prompt; sudo-style commands verify a credential
    // a standard account cannot approve on its own: the prompt asks for an
    // administrator's password and the digest must match that account.
    const char* admin = UserManager::FirstAdminName();
    bool standard = UserManager::GetUserCount() > 0 && admin && !UserManager::CurrentIsAdmin();
    if (standard) {
        req.title     = "Enter an administrator password";
        req.username  = admin;
        req.want_cred = true;
    }
    // ksa switched off in Settings: a bare click is not enough, the prompt asks
    // for the administrator password (password-only approval).
    bool pw_only = KSA::IsSuspended() && !standard;
    if (pw_only) {
        req.title     = "Enter the administrator password";
        req.username  = KEN::EscalationAccount();
        req.want_cred = true;
    }
    KSAVerdict v = {};
    bool ran = KSA::Prompt(req, v);
    if (restarted) *restarted = !ran && !v.completed && !v.timed_out;
    bool ok = ran && v.approved;
    if (timed_out) *timed_out = v.timed_out;
    if (ok && v.below) return true;     // the password was checked below
    if (ok && standard) ok = v.have_cred_hash && UserManager::DigestMatches(admin, v.cred_hash);
    else if (ok && pw_only) ok = v.have_cred_hash && KEN::EscalationDigestOk(v.cred_hash);
    return ok;
}

// never cut silently: text that does not fit ends with an explicit "...".
bool copy_detail(char* d, int mx, const char* a, const char* b) {
    if (mx <= 0) return false;
    int p = 0; bool cut = false;
    const char* s = a;
    while (s && *s) { if (p < mx - 1) d[p++] = *s; else cut = true; s++; }
    if (b) {
        if (p + 2 < mx) { d[p++] = ':'; d[p++] = ' '; } else cut = true;
        s = b;
        while (s && *s) { if (p < mx - 1) d[p++] = *s; else cut = true; s++; }
    }
    if (cut) {
        int start = mx - 4 > 0 ? mx - 4 : 0;
        if (p > start) p = start;
        while (p < mx - 1 && p < start + 3) d[p++] = '.';
    }
    d[p] = 0;
    return !cut;
}

// a kernel service acting for a ring-3 client runs on a kernel process, so
// IsPrivileged() would always say yes. resolve the CLIENT task back to its
// linux process slot instead, and gate (and grant) that slot.
int index_for_task_pid(uint32_t pid) {
    Process* t = Scheduler::FindProcessByPid(pid);
    if (!t) return -1;
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (lp && lp->active && lp->task == t) return i;
    }
    return -1;
}

bool prompt_and_grant(int idx, const char* action, const char* detail, bool* timed_out = nullptr, const char* exact = nullptr) {
    PathBuf db(ADMIN_DETAIL_MAX);
    if (!db.ok()) return false;
    copy_detail(db, db.cap, action, detail);
    const char* d = db;

    bool ok = false, late = false, restarted = false;
    const bool swap_style = detail && (same_str(action, "terminal command") || same_str(action, "agent command")) &&
                            kernel_swap_line(detail);
    bool hard = false;
    PathBuf cmdbuf(ADMIN_DETAIL_MAX);
    KSACategory cat = KSA_CAT_UNKNOWN;
    if (cmdbuf.ok()) cat = classify_action(action, detail, &hard, cmdbuf, cmdbuf.cap);
    else cat = classify_action(action, detail, &hard, nullptr, 0);
    {
        KlsRelax relax;
        ok = run_prompt(d, &late, nullptr, swap_style, &restarted, cat, hard, cmdbuf.ok() ? cmdbuf.p : nullptr,
                        Hyper::WhatIs(exact ? exact : same_str(action, "system settings") || starts(action, "agent command") ? (starts(action, "agent") ? "agent command" : action) : action));
    }
    if (restarted) return false;   // the syscall re-runs after the wait
    if (timed_out) *timed_out = late;
    if (ok) {
        grant_index(idx, ADMIN_GRANT_MS);
        RuntimeLog::LogSecurity("admin approved", d);
        SerialLogger::Log("[admin] approved: ");
        SerialLogger::Log(d);
        SerialLogger::Log("\r\n");
    } else {
        RuntimeLog::LogSecurity(late ? "admin prompt timed out" : "admin denied", d);
        if (late) NotificationManager::Post("Approval timed out, denied", d, NotificationManager::ICON_WARNING, 20000);
        SerialLogger::Log(late ? "[admin] timed out, nobody answered, denied: " : "[admin] denied: ");
        SerialLogger::Log(d);
        SerialLogger::Log("\r\n");
    }
    return ok;
}

// an approval of els or fls covers later runs of the same command; one of ecat or
// fcat covers the same command in the same folder, until a mount or umount, 30
// minutes at most. only those four, one plain path. kurono.admin.readsession=0 asks every time.
constexpr uint64_t READ_GRANT_MS = 30ull * 60 * 1000;
struct ReadGrant { uint64_t until_ms; char key[160]; };
ReadGrant g_read[8];
uint32_t g_read_next = 0;

bool read_key(const char* c, char* key, int mx) {
    static int on = -1;
    if (on < 0) on = ls_boot_flag("kurono.admin.readsession=0") ? 0 : 1;
    if (!on || !c) return false;
    while (*c == ' ') c++;
    int n = 0;
    while (c[n] && c[n] != ' ' && n < 7) n++;
    const bool list = n == 3 && (starts(c, "els") || starts(c, "fls"));
    const bool dump = n == 4 && (starts(c, "ecat") || starts(c, "fcat"));
    if (!list && !dump) return false;
    const char* a = c + n;
    while (*a == ' ') a++;
    int len = 0, slash = -1;
    for (; a[len]; len++) {
        const char ch = a[len];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '/' || ch == '.' || ch == '_' || ch == '-')) return false;
        if (ch == '.' && a[len + 1] == '.') return false;
        if (ch == '/') slash = len;
    }
    if (dump && (!len || a[0] != '/')) return false;
    const int keep = dump ? slash + 1 : 0;
    if (n + 1 + keep >= mx) return false;
    int p = 0;
    for (int i = 0; i < n; i++) key[p++] = c[i];
    key[p++] = ' ';
    for (int i = 0; i < keep; i++) key[p++] = a[i];
    key[p] = 0;
    return true;
}

bool slot_in_session(int idx, uint32_t uid_if_none) {
    LinuxProcess* lp = idx >= 0 ? LinuxSyscall::GetProcess(idx) : nullptr;
    if (!lp) return AdminGate::SessionMayPass(uid_if_none, false, false);
    const int prof = AppSandboxSlotProfile(idx);
    const AppSandbox::Profile* p = prof ? AppSandbox::Get(prof) : nullptr;
    const bool sealed = prof && (!p || p->sealed);   // a profile that is gone stays shut
    return AdminGate::SessionMayPass(lp->euid, sealed, lsx::seccomp_mode(lp) != 0);
}

// one line per action, not one per write of the same file
void log_not_asked(const char* why, const char* action, const char* detail) {
    static uint32_t seen_key[16];
    static uint64_t seen_at[16];
    static uint32_t next = 0;
    char d[192];
    copy_detail(d, sizeof(d), action, detail);
    uint32_t h = 2166136261u;
    for (const char* c = d; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    const uint64_t now = now_ms();
    for (int i = 0; i < 16; i++)
        if (seen_key[i] == h && now - seen_at[i] < ADMIN_GRANT_MS) return;
    const uint32_t i = next++ % 16;
    seen_key[i] = h;
    seen_at[i] = now;
    RuntimeLog::LogSecurity("admin not asked", d);
    SerialLogger::Log("[admin] not asking (");
    SerialLogger::Log(why);
    SerialLogger::Log("): ");
    SerialLogger::Log(d);
    SerialLogger::Log("\r\n");
}

// why nobody is asked right now, nullptr when questions are on. the switch is the
// administrator's choice, so a standard account signed in is still asked.
const char* not_asking_why() {
    if (!g_enforce) return "kurono.ken.enforce=0";
    if (g_ask) return nullptr;
    if (UserManager::GetUserCount() > 0 && !UserManager::CurrentIsAdmin()) return nullptr;
    return "security.ask_admin=0";
}

bool pass_slot(int idx, uint32_t uid_if_none, const char* action, const char* detail) {
    const char* why = not_asking_why();
    if (!why || !slot_in_session(idx, uid_if_none)) return false;
    log_not_asked(why, action, detail);
    return true;
}

}  // namespace

namespace AdminGate {

bool CallerInSession() {
    Process* t = Scheduler::GetCurrentProcess();
    if (!t || t->is_kernel_proc) return true;   // the desktop's own code
    return slot_in_session(cur_index(), 1000);
}

bool NotAsking(const char* action, const char* detail) {
    if (!not_asking_why() || !CallerInSession()) return false;
    log_not_asked(not_asking_why(), action, detail);
    return true;
}

bool NotAskingFlag(uint32_t linux_pid, const char* action, const char* detail) {
    if (g_enforce) return false;
    for (int i = 0; linux_pid && i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && q->active && q->pid == linux_pid) return pass_slot(i, 1000, action, detail);
    }
    return false;
}

void LoadSaved() {
    g_ask = UIConfig::Int("security.ask_admin", 1) != 0;
    if (!g_ask) SerialLogger::Log("[admin] asking is OFF (Settings, security.ask_admin=0)\r\n");
}
bool AskingOn() { return g_ask; }

bool SetAsking(bool on) {
    if (on == g_ask) return true;
    if (!on) {
        if (!CallerInSession()) return false;
        // no earlier approval counts here: this one question is the whole protection
        if (g_enforce) {
            static const char* what = "Programs you run could change the system, disks and accounts without asking you.";
            SerialLogger::Log("[admin] prompt: stop asking before changes to the system\r\n");
            bool ok, late = false;
            {
                KlsRelax relax;
                ok = run_prompt(what, &late, "Stop asking before system changes?", false, nullptr,
                                KSA_CAT_STOP_ASKING, true, "security.ask_admin = 0", HV_ASK_NO_MORE);
            }
            if (!ok) {
                SerialLogger::Log("[admin] denied: stop asking before changes to the system\r\n");
                return false;
            }
        }
    }
    g_ask = on;
    UIConfig::SetInt("security.ask_admin", on ? 1 : 0, true);
    RuntimeLog::LogSecurity(on ? "admin asking switched on" : "admin asking switched off", "settings");
    SerialLogger::Log(on ? "[admin] asking switched ON\r\n" : "[admin] asking switched OFF\r\n");
    return true;
}

void ForgetReadGrants() {
    for (ReadGrant& g : g_read) g.until_ms = 0;
}

bool AuthorizeShellCommand(const char* cmd, bool* timed_out) {
    if (timed_out) *timed_out = false;
    if (!ShellLineAsks(cmd) || IsPrivileged() || NotAsking("agent command", cmd)) return true;
    char key[160];
    const bool readable = read_key(cmd, key, sizeof(key));
    if (readable) {
        for (ReadGrant& g : g_read) {
            if (g.until_ms > now_ms() && same_str(g.key, key)) {
                SerialLogger::Log("[admin] allowed by an earlier approval: ");
                SerialLogger::Log(cmd);
                SerialLogger::Log("\r\n");
                return true;
            }
        }
    }
    const char* what = "agent command";
    if (readable) what = starts(key, "ecat") || starts(key, "fcat")
        ? "agent command (also the same command in this folder until umount)"
        : "agent command (also later listings until umount)";
    if (!prompt_and_grant(cur_index(), what, cmd, timed_out)) return false;
    if (readable) {
        ReadGrant& g = g_read[g_read_next++ % 8];
        int i = 0;
        for (; key[i] && i < 159; i++) g.key[i] = key[i];
        g.key[i] = 0;
        g.until_ms = now_ms() + READ_GRANT_MS;
    }
    return true;
}

void SetEnforce(bool on) { g_enforce = on; }
bool EnforceEnabled() { return g_enforce; }

void CallerProgram(char* out, int cap) {
    if (!out || cap <= 0) return;
    LinuxProcess* lp = LinuxSyscall::Current();
    Process* t = Scheduler::GetCurrentProcess();
    const char* nm = nullptr; uint32_t pid = 0;
    if (lp && lp->active && lp->name[0]) { nm = lp->name; pid = lp->pid; }
    else if (t && t->name[0]) { nm = t->name; pid = t->pid; }
    int p = 0;
    if (!nm) { const char* s = "system"; while (*s && p < cap - 1) out[p++] = *s++; out[p] = 0; return; }
    for (int i = 0; nm[i] && p < cap - 1; i++) out[p++] = nm[i];
    const char* tail = " (pid ";
    for (int i = 0; tail[i] && p < cap - 1; i++) out[p++] = tail[i];
    char num[16]; int k = 0;
    do { num[k++] = (char)('0' + pid % 10); pid /= 10; } while (pid && k < 15);
    while (k && p < cap - 1) out[p++] = num[--k];
    if (p < cap - 1) out[p++] = ')';
    out[p] = 0;
}

bool IsPrivileged() {
    Process* t = Scheduler::GetCurrentProcess();
    if (!t) return true;
    if (t->is_kernel_proc) return true;
    LinuxProcess* lp = LinuxSyscall::Current();
    if (!lp) return true;
    if (lp->euid == 0) return true;
    if (has_grant()) return true;
    // a ken/sudo session elevated to root covers the command it wraps.
    int sid = KEN::GetCurrentSession();
    if (sid >= 0 && (int)KEN::GetLevel(sid) >= (int)KEN_ROOT) return true;
    return false;
}

bool Authorize(const char* action, const char* detail) {
    if (IsPrivileged()) return true;
    if (AskFor(action) == ASK_NEVER) return true;
    if (NotAsking(action, detail)) return true;
    return prompt_and_grant(cur_index(), action, detail);
}

bool AuthorizeUser(const char* action, const char* detail) {
    if (not_asking_why()) { log_not_asked(not_asking_why(), action, detail); return true; }
    return prompt_and_grant(-1, action, detail);
}

// authorize an action requested by a ring-3 client over a kernel service
// socket. pid/uid come from the socket's stamped peer credentials, not from
// the kernel process that happens to dispatch the request.
bool AuthorizeForPid(uint32_t pid, uint32_t uid, const char* action, const char* detail, const char* exact) {
    if (uid == 0) return true;
    int idx = index_for_task_pid(pid);
    if (idx >= 0 && g_grants[idx].until_ms > now_ms()) return true;
    if (pass_slot(idx, uid, action, detail)) return true;
    return prompt_and_grant(idx, action, detail, nullptr, exact);
}

bool AuthorizeSettingsAction(uint32_t pid, uint32_t uid, bool settings_app, const char* action, const char* detail) {
    Ask ask = AskFor(action);
    if (ask == ASK_SELF) return true;   // its handler asks
    // the store is signed, two names and the test rig's old installer are not
    if (same_str(action, "pkg.install") &&
        (PackageManager::UnsignedOn() || starts(detail, "kpkg install claude") || starts(detail, "kpkg install opencode")))
        ask = ASK_ALWAYS;
    if (ask == ASK_OTHERS && settings_app) return true;
    if (ask == ASK_NEVER && slot_in_session(index_for_task_pid(pid), uid)) return true;
    return AuthorizeForPid(pid, uid, "system settings", detail, action);
}


bool PathNeedsElevation(const char* resolved_path) {
    if (!resolved_path || !resolved_path[0]) return false;
    // judge the normalized path first: "/home/../system/x" is a system write.
    PathBuf canon;
    if (!canon.ok()) return true;
    path_canonical(resolved_path, canon, canon.cap);
    if (protected_path(canon)) return true;
    // then the real node behind any symlinks: "/tmp/link" whose target is a
    // system path must be gated too.
    PathBuf real;
    if (!real.ok()) return true;
    if (kvfs_realpath(canon, real, real.cap) && protected_path(real)) return true;
    return false;
}

bool CanonicalPath(const char* in, char* out, int max) {
    if (!in || !in[0] || !out || max <= 1) return false;
    PathBuf c; if (!c.ok()) return false;
    path_canonical(in, c, c.cap);
    if (!c.p[0]) return false;
    PathBuf r; if (!r.ok()) return false;
    const char* use = c.p;
    if (kvfs_realpath(c, r, r.cap)) use = r.p;
    int n = 0; while (use[n] && n < max - 1) { out[n] = use[n]; n++; }
    out[n] = 0;
    return n > 0;
}

bool PathIsProtected(const char* path) {
    if (!path || !path[0]) return false;
    PathBuf c; if (!c.ok()) return false;
    path_canonical(path, c, c.cap);
    if (!protected_path(c)) return false;
    PathBuf r; if (!r.ok()) return false;
    if (!kvfs_realpath(c, r, r.cap)) return false;
    if (!protected_path(r)) return false;
    return true;
}

static bool camera_conf_path(const char* p) {
    if (!p) return false;
    return same_str(p, "/etc/kurono") || same_str(p, "/system/etc/kurono") ||
           same_str(p, "/kurono/system/etc/kurono") ||
           same_str(p, "/etc/kurono/camera.conf") ||
           same_str(p, "/system/etc/kurono/camera.conf") ||
           same_str(p, "/kurono/system/etc/kurono/camera.conf") ||
           same_str(p, "/etc/kurono/microphone.conf") ||
           same_str(p, "/system/etc/kurono/microphone.conf") ||
           same_str(p, "/kurono/system/etc/kurono/microphone.conf");
}

static volatile uint32_t g_stage_pid[8];

StageLease::StageLease(uint32_t pid) : slot(-1) {
    for (int i = 0; pid && i < 8; i++) {
        uint32_t none = 0;
        if (__atomic_compare_exchange_n(&g_stage_pid[i], &none, pid, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            slot = i;
            return;
        }
    }
}

StageLease::~StageLease() {
    if (slot >= 0) __atomic_store_n(&g_stage_pid[slot], 0u, __ATOMIC_RELEASE);
}

static bool stage_path(const char* p) {
    return is_under(p, "/system/stage") || is_under(p, "/kurono/system/stage");
}

static bool stage_writer() {
    Process* t = Scheduler::GetCurrentProcess();
    if (!t || t->is_kernel_proc) return true;
    for (int i = 0; i < 8; i++)
        if (t->pid && __atomic_load_n(&g_stage_pid[i], __ATOMIC_ACQUIRE) == t->pid) return true;
    return false;
}

bool AuthorizePathWrite(const char* resolved_path, const char* how) {
    if (!resolved_path) return true;
    PathBuf cc, cr;   // 8 KB is too much for a syscall's stack
    if (!cc.ok() || !cr.ok()) return false;
    path_canonical(resolved_path, cc, cc.cap);
    if (camera_conf_path(cc) || (kvfs_realpath(cc, cr, cr.cap) && camera_conf_path(cr))) return false;
    if (stage_path(cc) || (kvfs_realpath(cc, cr, cr.cap) && stage_path(cr))) return stage_writer();
    if (!PathNeedsElevation(resolved_path)) return true;
    PathBuf db(ADMIN_DETAIL_MAX);
    if (!db.ok()) return false;
    copy_detail(db, db.cap, how ? how : "write", resolved_path);
    return Authorize("system path write", db);
}

static bool one_command_needs_elevation(const char* cmdline) {
    if (!cmdline) return false;
    while (*cmdline == ' ' || *cmdline == '\t') cmdline++;
    if (!cmdline[0]) return false;

    // the shell swaps an alias for its target after this gate: judge what will run
    {
        char first[64];
        int k = 0;
        while (cmdline[k] && cmdline[k] != ' ' && cmdline[k] != '\t' && k < 63) { first[k] = cmdline[k]; k++; }
        first[k] = 0;
        const char* target = KuronoShell::GetAlias(first);
        if (target) {
            static int depth = 0;
            if (depth) return true;   // an alias of an alias: ask
            char full[SHELL_MAX_CMD];
            int n = 0;
            for (const char* t = target; *t && n < SHELL_MAX_CMD - 1; t++) full[n++] = *t;
            for (const char* t = cmdline + k; *t && n < SHELL_MAX_CMD - 1; t++) full[n++] = *t;
            full[n] = 0;
            depth++;
            const bool need = one_command_needs_elevation(full);
            depth--;
            return need;
        }
    }
    // the password hashes are not for reading, by whatever command
    for (const char* c = cmdline; *c; c++)
        if (starts(c, "etc/shadow") || (c > cmdline && c[-1] == ' ' && starts(c, "shadow"))) return true;

    char name[32];
    int n = 0;
    while (cmdline[n] && cmdline[n] != ' ' && cmdline[n] != '\t' && n < 31) {
        name[n] = cmdline[n];
        n++;
    }
    name[n] = 0;

    // the sudo-style forms run their target through the ken credential gate,
    // so they self-authenticate. the policy/passwd/selftest subcommands do
    // not: they mutate the security policy without a password, so they must
    // go through this gate. exact names only, so "kenfoo" cannot inherit the
    // exemption.
    if ((same_str(name, "sudo") && !name[4]) || (same_str(name, "ken") && !name[3]) ||
        (same_str(name, "amdo") && !name[4]) ||   // amdo: the earlier name of ken, still accepted here.
        (same_str(name, "supr") && !name[4])) {
        const char* sub = cmdline + n;
        while (*sub == ' ' || *sub == '\t') sub++;
        char subn[32];
        int sn = 0;
        while (sub[sn] && sub[sn] != ' ' && sub[sn] != '\t' && sn < 31) {
            subn[sn] = sub[sn];
            sn++;
        }
        subn[sn] = 0;
        if (!same_str(subn, "policy") && !same_str(subn, "passwd") &&
            !same_str(subn, "selftest")) return false;
    }

    // read-only subcommands of commands that also change state. status is what
    // diagnosis needs; light/rate/off/on/test still prompt.
    if ((same_str(name, "gpumode") && !name[7]) || (same_str(name, "gpuaccel") && !name[8])) {
        const char* sub = cmdline + n;
        while (*sub == ' ' || *sub == '\t') sub++;
        char subn[32];
        int sn = 0;
        while (sub[sn] && sub[sn] != ' ' && sub[sn] != '\t' && sn < 31) {
            subn[sn] = sub[sn];
            sn++;
        }
        subn[sn] = 0;
        if (!subn[0] || same_str(subn, "status") || same_str(subn, "show"))
            return false;
        return true;
    }

    // kinit (and the kctl spelling that bash uses) can be read without approval. start, stop, restart,
    // enable and disable change the machine and go through the prompt. list and status are what ps and
    // top style diagnosis needs. kdrv works the same way: list and info only look, while reload,
    // unload and start change a running driver and go through the approval prompt.
    if ((same_str(name, "kinit") && !name[5]) || (same_str(name, "kctl") && !name[4]) ||
        (same_str(name, "kdrv") && !name[4])) {
        const char* sub = cmdline + n;
        while (*sub == ' ' || *sub == '\t') sub++;
        char subn[32];
        int sn = 0;
        while (sub[sn] && sub[sn] != ' ' && sub[sn] != '\t' && sn < 31) {
            subn[sn] = sub[sn];
            sn++;
        }
        subn[sn] = 0;
        if (!subn[0] || same_str(subn, "status") || same_str(subn, "list") ||
            same_str(subn, "logs") || same_str(subn, "analyze") || same_str(subn, "info"))
            return false;
        // a native driver restart is a simple thing like kos driver restart: no
        // approval. unload/start still ask
        if (same_str(name, "kdrv") && !name[4] && same_str(subn, "reload")) return false;
        return true;
    }

    // kpkg: the lookups need no approval. plain words only: the shell strips quotes
    // after this check, and --bg / --daemon turn any verb into an install.
    if (same_str(name, "kpkg") && !name[4]) {
        const char* sub = cmdline + n;
        while (*sub == ' ' || *sub == '\t') sub++;
        for (int i = 0; sub[i]; i++) {
            char c = sub[i];
            bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                         c == ' ' || c == '.' || c == '_' || c == '-' || c == '+';
            if (!plain) return true;
            if (i > 0 && sub[i - 1] == ' ' && c == '-' &&
                !(sub[i + 1] == '-' && sub[i + 2] == 'a' && sub[i + 3] == 'l' && sub[i + 4] == 'l' &&
                  (!sub[i + 5] || sub[i + 5] == ' '))) return true;
        }
        char subn[16];
        int sn = 0;
        while (sub[sn] && sub[sn] != ' ' && sn < 15) { subn[sn] = sub[sn]; sn++; }
        subn[sn] = 0;
        static const char* kpkg_safe[] = { "", "help", "--help", "-h", "list", "ls", "search", "info", "show", "sync", nullptr };
        for (int i = 0; kpkg_safe[i]; i++) if (same_str(subn, kpkg_safe[i])) return false;
        // an app for oneself from the signed store. claude and opencode come from their makers,
        // not from the signed store, and the test rig's old installer checks no signature
        if (same_str(subn, "install") && !PackageManager::UnsignedOn()) {
            for (const char* w = sub; *w; w++)
                if (((w == sub || w[-1] == ' ') && (starts(w, "claude") || starts(w, "opencode"))) ||
                    starts(w, ".kro")) return true;   // a local .kro file has no signature
            return false;
        }
        return true;
    }

    // kls: its status, config and package list only look.
    if (same_str(name, "kls") && !name[3]) {
        const char* sub = cmdline + n;
        while (*sub == ' ' || *sub == '\t') sub++;
        char subn[16];
        int sn = 0;
        while (sub[sn] && sub[sn] != ' ' && sub[sn] != '\t' && sn < 15) { subn[sn] = sub[sn]; sn++; }
        subn[sn] = 0;
        static const char* kls_safe[] = { "", "status", "config", "packages", nullptr };
        for (int i = 0; kls_safe[i]; i++) if (same_str(subn, kls_safe[i])) return false;
        return true;
    }

    // kos: per sub-command (screenshot, lists, status, logs look; close, set,
    // wifi connect, kill, boot flags, kernel install, reboot change).
    if (same_str(name, "kos") && !name[3]) return Kos::NeedsElevation(cmdline + n);
    // vm: the linux guest is a sandbox of its own, so starting it, running a
    // command in it and reading its state need no prompt; booting a kernel
    // image as a guest, the raw hypervisor test commands and kloop (which
    // boots one) still ask.
    if (same_str(name, "vm") && !name[2]) {
        const char* sub = cmdline + n;
        while (*sub == ' ' || *sub == '\t') sub++;
        char subn[16];
        int sn = 0;
        while (sub[sn] && sub[sn] != ' ' && sub[sn] != '\t' && sn < 15) { subn[sn] = sub[sn]; sn++; }
        subn[sn] = 0;
        static const char* vm_safe[] = { "", "status", "state", "info", "exits", "log", "serial", "start", "stop",
                                         "ktest", "kill", "wait", "exec", "xrun", "xprep", "agent", "send", "term", "snap", "work", nullptr };   // work: a throwaway guest with a made-up disk
        for (int i = 0; vm_safe[i]; i++) if (same_str(subn, vm_safe[i])) return false;
        return true;
    }

    // allowlist: read-only, informational, media and app launchers. anything
    // not listed is treated as privileged, which is the safe default for a
    // channel that can run kernel builtins.
    static const char* safe[] = {
        "help", "version", "uname", "hostname", "date", "uptime", "whoami",
        "pwd", "env", "printenv", "set", "export", "alias", "history",
        "hacked", "clear", "echo", "sysinfo", "systeminfo", "ps", "top", "free", "df",
        "du", "ls", "lsblk", "lspci", "lsusb", "lscpu", "dmidecode", "hwinfo",
        "hwfw", "dmesg", "journal", "journalctl", "cpufreq", "display", "gpu",
        "gpuprobe", "gpuaux", "codecs", "netstat_l", "ping", "ping_l",
        "nslookup", "ifconfig", "ifconfig_l", "ip", "ip_l", "iwconfig",
        "nmcli", "wifi", "nic", "ksys", "kctl", "drivers", "ss", "iotop", "tree", "which", "kj", "python",
        "python3", "node", "kpy", "firefox", "claude", "kapp", "ffmpeg",
        "wltest", "pthtest", "usermode", "audio", "denji",
        "playvideo", "vgpu", "blkid", "lsb_release", "persisttest", "cat", "head", "tail",
        "wc", "sort", "uniq", "cut", "tr", "grep", "find", "xargs",
        "lsmod", "modinfo", "tasklist", "version", "ver", "type", "dir", "list", "pkginfo",
        "findstr", "search", "systeminfo", "nic",
        "cd", "cls", "settings", "opencode",   // the shell's own place, and starting programs
        "devkit",   // status, or unpack DEVKIT.TAR into /system/devkit
        "hyper",        // what the hypervisor knows, and its tiles: they guard themselves
        "claudeload",   // load the CLAUDE image, what `claude` does before running it
        nullptr
    };
    for (int i = 0; safe[i]; i++) {
        const char* s = safe[i];
        int k = 0;
        while (name[k] && s[k] == name[k]) k++;
        if (!name[k] && !s[k]) return false;
    }
    return true;
}

// the kernel shell expands variables and then splits on '|', so check every part
// the way it will run; otherwise `help | kpkg install x` passes as help.
bool ShellCommandNeedsElevation(const char* cmdline) {
    if (!cmdline) return false;
    char ex[SHELL_MAX_CMD], again[SHELL_MAX_CMD];
    KuronoShell::ExpandVars(cmdline, ex, SHELL_MAX_CMD);
    // each part is expanded once more when it runs
    KuronoShell::ExpandVars(ex, again, SHELL_MAX_CMD);
    for (int i = 0; ex[i] || again[i]; i++) if (ex[i] != again[i]) return true;
    char* seg = ex;
    for (int i = 0;; i++) {
        bool end = !ex[i];
        if (!end && ex[i] != '|') continue;
        ex[i] = 0;
        if (one_command_needs_elevation(seg)) return true;
        if (end) return false;
        seg = ex + i + 1;
    }
}

bool ShellLineAsks(const char* cmdline) {
    if (!cmdline) return false;
    if (ShellCommandNeedsElevation(cmdline)) return true;
    // while asking is off sudo would go through for anybody, and it can hide behind a pipe or an
    // alias, so every kernel command of a shut in program is a question then
    return not_asking_why() && !CallerInSession();
}

void GrantCurrent(uint32_t ms) { grant_index(cur_index(), ms ? ms : ADMIN_GRANT_MS); }
void RevokeCurrent() { grant_index(cur_index(), 0); }

void ForgetProcess(int pid_index) {
    if (pid_index >= 0 && pid_index < LINUX_MAX_PROCS) g_grants[pid_index].until_ms = 0;
}

}  // namespace AdminGate

// end of file.
