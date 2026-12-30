// mount table in the syscall layer. A 16-entry table published under a seqlock. Lookup is lock-free:
// it snapshots the entries under a sequence counter, chooses the longest mount point prefix at a
// component boundary, and pins the chosen slot with a generation-tagged CAS (the high half of g_pinw
// is the slot generation, the low half the pin count).

#include "mount_table.h"
#include "kvfs.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/spinlock.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../kernel/time.h"

extern bool ls_boot_flag(const char* token);   // linux_syscall.cpp (exact cmdline token)

namespace {

static const int MT_MAX = MountTable::MAX_ENTRIES;
static const int MT_PATH_MAX = KVFS_MAX_PATH;
static const int MT_REST_MAX = KVFS_MAX_PATH;

struct MtEntry {
    char     path[MT_PATH_MAX];
    uint16_t plen;
    char     vroot[MT_PATH_MAX];
    uint16_t vlen;
    uint32_t st_dev;
    uint32_t gen;
    uint8_t  flags;
    uint8_t  used;
    Ext4Vol* vol;
};

static MtEntry g_ent[MT_MAX];
// high 32 bits = slot generation, low 32 bits = pins (CAS-incremented by Lookup,
// decremented by Unpin; Remove CAS-swaps the generation only while pins == 0).
static uint64_t g_pinw[MT_MAX];
static volatile uint32_t g_seq = 0;
static volatile uint32_t g_count = 0;
static uint32_t g_gen_next = 1;

// sleeping owner-word mount lock (rank above every ext4 lock)
static volatile uintptr_t g_mount_owner = 0;
static uint32_t g_mount_depth = 0;
static bool g_mount_lock_registered = false;

static uintptr_t mt_self() {
    Process* t = Scheduler::GetCurrentProcess();
    if (t) return (uintptr_t)t;
    return (uintptr_t)SMP::CpuIndex() + 1u;
}

static void mt_lock() {
    if (!g_mount_lock_registered) {
        g_mount_lock_registered = true;
        LockCheck::Register((const void*)&g_mount_owner, LockCheck::RANK_PROC, "mount");
    }
    uintptr_t me = mt_self();
    if (__atomic_load_n(&g_mount_owner, __ATOMIC_RELAXED) == me) { g_mount_depth++; return; }
    KURONO_LC_ACQ((const void*)&g_mount_owner);
    uintptr_t z = 0;
    if (!__atomic_compare_exchange_n(&g_mount_owner, &z, me, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        uint64_t fl;
        __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
        const bool if_off = (fl & 0x200ULL) == 0;
        uint64_t spins = 0;
        for (;;) {
            if (__atomic_load_n(&g_mount_owner, __ATOMIC_RELAXED) == 0) {
                z = 0;
                if (__atomic_compare_exchange_n(&g_mount_owner, &z, me, false,
                                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
            }
            __asm__ __volatile__("pause" ::: "memory");
            if ((++spins & 1023u) == 0 && if_off) SMP::ServicePendingTlbInline();
        }
    }
    g_mount_depth = 1;
}

static void mt_unlock() {
    uintptr_t me = mt_self();
    if (__atomic_load_n(&g_mount_owner, __ATOMIC_RELAXED) != me) return;
    if (g_mount_depth > 1) { g_mount_depth--; return; }
    g_mount_depth = 0;
    KURONO_LC_REL((const void*)&g_mount_owner);
    __atomic_store_n(&g_mount_owner, (uintptr_t)0, __ATOMIC_RELEASE);
}

struct MountLockGuard {
    MountLockGuard() { mt_lock(); }
    ~MountLockGuard() { mt_unlock(); }
};

// Copy a NUL-terminated string with a bound; both always canonical.
static bool mt_copy(char* dst, uint32_t cap, const char* src) {
    if (!dst || !src || cap == 0) return false;
    uint32_t i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
    return src[i] == 0;
}
static uint32_t mt_len(const char* s) {
    uint32_t n = 0; if (s) while (s[n]) n++; return n;
}
static bool mt_eq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static bool mt_eq_n(const char* a, const char* b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}
static bool mt_has_prefix(const char* s, const char* p) {
    uint32_t n = mt_len(p);
    return mt_len(s) >= n && mt_eq_n(s, p, n);
}

// "a/b" canonical join of a mount point and the suffix after it.  suf is ""
// or starts with '/'.  volroot is canonical ("/" or no trailing slash).
static bool mt_join_rest(const char* volroot, const char* suf, char* out, uint32_t cap) {
    uint32_t vl = mt_len(volroot);
    if (volroot[0] != '/' || vl == 0 || vl >= MT_PATH_MAX) return false;
    if (vl == 1) {
        if (!suf || !suf[0]) return mt_copy(out, cap, "/");
        return mt_copy(out, cap, suf);
    }
    uint32_t sl = suf ? mt_len(suf) : 0;
    if (vl + sl + 1 > cap) return false;
    for (uint32_t i = 0; i < vl; i++) out[i] = volroot[i];
    uint32_t n = vl;
    if (sl) {
        if (suf[0] != '/') { if (n + 1 < cap) out[n++] = '/'; else return false; }
        for (uint32_t i = 0; i < sl && n + 1 < cap; i++) out[n++] = suf[i];
    }
    out[n] = 0;
    return suf == nullptr || suf[sl] == 0;
}

// Translate an absolute Linux path (a volume symlink target) into the Kurono
// namespace the mount table and KVFS use: the same prefix substitution table
// as LinuxSyscall::ResolvePath on the substituted path.
static void mt_translate_abs(const char* abs, char* out, uint32_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!abs || abs[0] != '/') return;
    if (mt_has_prefix(abs, "/system/") || mt_has_prefix(abs, "/home/") ||
        mt_has_prefix(abs, "/apps/")   || mt_has_prefix(abs, "/linux/") ||
        mt_has_prefix(abs, "/boot/")) {
        mt_copy(out, cap, abs);
        return;
    }
    struct Xl { const char* lin; const char* kur; };
    static const Xl tbl[] = {
        { "/usr/lib64/",   "/system/lib/" },
        { "/usr/lib/",     "/system/lib/" },
        { "/usr/libexec/", "/system/libexec/" },
        { "/usr/bin/",     "/system/bin/" },
        { "/usr/sbin/",    "/system/bin/" },
        { "/usr/share/",   "/system/share/" },
        { "/usr/include/", "/system/include/" },
        { "/usr/local/",   "/system/local/" },
        { "/var/log/",     "/system/log/" },
        { "/var/run/",     "/system/run/" },
        { "/var/tmp/",     "/system/tmp/" },
        { "/var/cache/",   "/system/var/cache/" },
        { "/var/lib/",     "/system/var/lib/" },
        { "/var/spool/",   "/system/var/spool/" },
        { "/var/",         "/system/var/" },
        { "/etc/",         "/system/etc/" },
        { "/etc",          "/system/etc" },
        { "/proc/",        "/system/proc/" },
        { "/proc",         "/system/proc" },
        { "/dev/",         "/system/dev/" },
        { "/dev",          "/system/dev" },
        { "/sys/",         "/system/sys/" },
        { "/sys",          "/system/sys" },
        { "/run/",         "/system/run/" },
        { "/tmp/",         "/system/tmp/" },
        { "/tmp",          "/system/tmp" },
        { "/lib64/",       "/system/lib/" },
        { "/lib/",         "/system/lib/" },
        { "/sbin/",        "/system/bin/" },
        { "/bin/",         "/system/bin/" },
        { "/usr/bin",      "/system/bin" },
        { "/bin",          "/system/bin" },
        { nullptr, nullptr }
    };
    for (int i = 0; tbl[i].lin; i++) {
        uint32_t ll = mt_len(tbl[i].lin);
        if (!mt_eq_n(abs, tbl[i].lin, ll)) continue;
        if (tbl[i].lin[ll - 1] != '/' && abs[ll] != 0 && abs[ll] != '/') continue;
        PathBuf buf;
        if (!buf.ok() || !mt_copy(buf, buf.cap, tbl[i].kur)) return;
        uint32_t n = mt_len(buf);
        for (uint32_t j = ll; abs[j] && n + 1 < (uint32_t)buf.cap; j++) buf[n++] = abs[j];
        buf[n] = 0;
        mt_copy(out, cap, buf);
        return;
    }
    mt_copy(out, cap, abs);
}

// volume path -> full Kurono path (inverse of the mount's vol_root mapping).
static bool mt_full_of_vol(const char* mpath, const char* vroot,
                           const char* volpath, char* out, uint32_t cap) {
    const char* suf = nullptr;
    if (vroot[0] == '/' && vroot[1] == 0) {
        if (volpath[0] == '/' && volpath[1] == 0) suf = "";
        else suf = volpath;
    } else {
        uint32_t vl = mt_len(vroot);
        if (volpath[0] != '/' || mt_len(volpath) < vl || !mt_eq_n(volpath, vroot, vl)) return false;
        suf = volpath + vl;
    }
    if (mpath[0] == '/' && mpath[1] == 0) {
        if (!suf[0]) return mt_copy(out, cap, "/");
        return mt_copy(out, cap, suf);
    }
    return mt_join_rest(mpath, suf, out, cap);
}

struct LookupEx {
    KMountHit hit;
    char* rest;
    char* mpath;
    char* vroot;
    char* buf;
    int slot;
    uint32_t gen;
    LookupEx() : rest(nullptr), mpath(nullptr), vroot(nullptr), buf(nullptr), slot(0), gen(0) {
        buf = (char*)KernelHeap::Alloc((size_t)MT_PATH_MAX * 3);
        if (buf) {
            rest = buf;
            mpath = buf + MT_PATH_MAX;
            vroot = buf + MT_PATH_MAX * 2;
            rest[0] = mpath[0] = vroot[0] = 0;
        }
        hit.vol = nullptr;
        hit.rest = rest ? rest : "";
    }
    ~LookupEx() { if (buf) KernelHeap::Free(buf); }
    LookupEx(const LookupEx&) = delete;
    LookupEx& operator=(const LookupEx&) = delete;
};

// Entry pin/unpin helpers on the generation-tagged word.
static void mt_undo_pin(int idx, uint32_t gen) {
    for (;;) {
        uint64_t w = __atomic_load_n(&g_pinw[idx], __ATOMIC_ACQUIRE);
        if ((uint32_t)(w >> 32) != gen) return;   // slot rewritten: our pin went with it
        uint32_t pins = (uint32_t)w;
        if (pins == 0) return;
        uint64_t nw = ((uint64_t)gen << 32) | (uint64_t)(pins - 1);
        if (__atomic_compare_exchange_n(&g_pinw[idx], &w, nw, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    }
}

// pins and unpins a volume. Switching to Ext4Vol later means changing this pair.
static bool vol_try_pin(Ext4Vol* v) {
    (void)v;   // Ext4Vol objects live in a pool and are never freed; the entry pin
               // keeps Remove (and so the caller's Unmount) away while in flight.
    return true;
}
static void vol_unpin(Ext4Vol* v) { (void)v; }

static bool lookup_ex(const char* canon, LookupEx* ex) {
    if (!canon || canon[0] != '/') return false;
    if (!__atomic_load_n(&g_count, __ATOMIC_ACQUIRE)) return false;
    for (int tries = 0; tries < 128; tries++) {
        uint32_t s0 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) { __asm__ __volatile__("pause" ::: "memory"); continue; }
        int best = -1;
        uint16_t best_len = 0;
        for (int i = 0; i < MT_MAX; i++) {
            if (!__atomic_load_n(&g_ent[i].used, __ATOMIC_RELAXED)) continue;
            uint16_t plen = g_ent[i].plen;
            if (plen == 0 || plen >= MT_PATH_MAX) continue;
            if (mt_len(canon) < (uint32_t)plen) continue;
            if (!mt_eq_n(canon, g_ent[i].path, plen)) continue;
            char nx = canon[plen];
            if (nx != 0 && nx != '/') continue;
            if (best < 0 || plen > best_len) { best = i; best_len = plen; }
        }
        if (best < 0) return false;
        MtEntry snap = g_ent[best];
        if (!snap.used) continue;
        // pin the slot with the generation CAS
        uint64_t w = __atomic_load_n(&g_pinw[best], __ATOMIC_RELAXED);
        bool ok = false;
        for (;;) {
            if ((uint32_t)(w >> 32) != snap.gen) break;
            uint64_t nw = w + 1;
            if (__atomic_compare_exchange_n(&g_pinw[best], &w, nw, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { ok = true; break; }
        }
        if (!ok) continue;
        uint32_t s1 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s1 != s0 || (s1 & 1u)) { mt_undo_pin(best, snap.gen); continue; }
        if (snap.vol != nullptr && !vol_try_pin(snap.vol)) { mt_undo_pin(best, snap.gen); continue; }
        // suffix after the mount point
        const char* suf;
        if (snap.plen == 1) suf = canon;   // mount point "/" matches everything
        else suf = canon + snap.plen;
        if (!ex->buf || !mt_join_rest(snap.vroot, suf, ex->rest, MT_REST_MAX)) {
            mt_undo_pin(best, snap.gen);
            if (snap.vol) vol_unpin(snap.vol);
            continue;
        }
        ex->mpath[0] = 0; mt_copy(ex->mpath, MT_PATH_MAX, snap.path);
        ex->vroot[0] = 0; mt_copy(ex->vroot, MT_PATH_MAX, snap.vroot);
        ex->hit.vol = snap.vol;
        ex->hit.rest = ex->rest;
        ex->hit.st_dev = snap.st_dev;
        ex->hit.flags = snap.flags;
        ex->hit.entry_id = snap.gen;
        ex->slot = best;
        ex->gen = snap.gen;
        return true;
    }
    return false;
}

static void unpin_ex(LookupEx* ex) {
    if (!ex) return;
    if (ex->hit.vol) vol_unpin(ex->hit.vol);
    mt_undo_pin(ex->slot, ex->gen);
    ex->hit.vol = nullptr;
    ex->hit.rest = ex->rest;
    ex->rest[0] = 0;
}

static bool mt_pause_fast() {
    // small pause with TLB service when IF off, same waiter rule as ext4 locks
    __asm__ __volatile__("pause" ::: "memory");
    return true;
}

}  // namespace


namespace MountTable {

bool Enabled() {
    static int v = -1;
    if (v < 0) v = ls_boot_flag("kurono.mounttable=0") ? 0 : 1;
    return v != 0;
}

bool Any() {
    return Enabled() && __atomic_load_n(&g_count, __ATOMIC_ACQUIRE) != 0;
}

void RegisterLock() {
    if (!g_mount_lock_registered) {
        g_mount_lock_registered = true;
        LockCheck::Register((const void*)&g_mount_owner, LockCheck::RANK_PROC, "mount");
    }
}

uint32_t Canonicalize(const char* in, char* out, uint32_t outlen) {
    if (!out || outlen < 2) return 0;
    out[0] = 0;
    if (!in || in[0] != '/') return 0;
    uint32_t len = 0;
    out[len++] = '/';
    out[len] = 0;
    const char* p = in;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* s = p;
        while (*p && *p != '/') p++;
        uint32_t cl = (uint32_t)(p - s);
        if (cl == 1 && s[0] == '.') continue;
        if (cl == 2 && s[0] == '.' && s[1] == '.') {
            if (len > 1) {
                if (out[len - 1] == '/') len--;
                while (len > 0 && out[len - 1] != '/') len--;
                if (len > 1) len--;
                if (len == 0) { out[len++] = '/'; }
                out[len] = 0;
            }
            continue;
        }
        if (len > 1) {
            if (len + 1 >= outlen) { out[0] = 0; return 0; }
            out[len++] = '/';
        }
        if (len + cl >= outlen) { out[0] = 0; return 0; }
        for (uint32_t i = 0; i < cl; i++) out[len++] = s[i];
        out[len] = 0;
    }
    return len;
}

int Add(const char* path, Ext4Vol* vol, const char* vol_root, uint8_t flags) {
    if (!path || path[0] != '/') return -22;
    PathBuf cpath;
    if (!cpath.ok() || !Canonicalize(path, cpath, cpath.cap)) return -36;
    uint32_t plen = mt_len(cpath);
    if (plen == 0 || plen >= MT_PATH_MAX) return -36;

    PathBuf croot;
    const char* vr = (vol_root && vol_root[0]) ? vol_root : "/";
    if (!croot.ok() || !Canonicalize(vr, croot, croot.cap)) return -22;
    uint32_t vlen = mt_len(croot);
    if (vlen == 0 || vlen >= MT_PATH_MAX) return -36;

    // the mount point must be an existing KVFS directory
    KVFSStatInfo si;
    if (KVFS::StatInfo(cpath, &si, false) != KVFS_OK) return -2;   // ENOENT
    if (si.type != KVFS_DIR && si.type != KVFS_MOUNTPOINT) return -20;   // ENOTDIR

    MountLockGuard ml;
    for (int i = 0; i < MT_MAX; i++) {
        if (g_ent[i].used && mt_eq(g_ent[i].path, cpath)) return -16;   // EBUSY
    }
    int slot = -1;
    for (int i = 0; i < MT_MAX; i++) {
        if (!g_ent[i].used) { slot = i; break; }
    }
    if (slot < 0) return -28;   // ENOSPC

    if (KVFS::SetMountPoint(cpath, true) != KVFS_OK) {
        // a directory on another volume has no ram node to mark: the table is enough
        KMountPath in;
        if (Resolve(cpath, true, &in) != 0 || !in.hit || !mt_eq(in.full, cpath)) return -2;
    }

    uint32_t gen = ++g_gen_next;
    if (gen == 0) gen = ++g_gen_next;
    // st_dev lives in the mount layer: 0x100 + the volume's DevId, so KVFS keeps
    // 1 and datafs's dev_id = BlockDev index+1 never collides with it.
    uint32_t dev = dev;
    if (vol) dev = 0x100u + vol->DevId();
    else dev = 0x100u + Ext4::Legacy()->DevId();
    if (dev == 0) dev = 0x100u;

    __atomic_fetch_add(&g_seq, 1u, __ATOMIC_SEQ_CST);   // odd: writers active
    MtEntry& e = g_ent[slot];
    e.path[0] = 0; mt_copy(e.path, sizeof(e.path), cpath);
    e.plen = (uint16_t)plen;
    e.vroot[0] = 0; mt_copy(e.vroot, sizeof(e.vroot), croot);
    e.vlen = (uint16_t)vlen;
    e.st_dev = dev;
    e.gen = gen;
    e.flags = flags;
    e.vol = vol;
    e.used = 1;
    __atomic_store_n(&g_pinw[slot], ((uint64_t)gen << 32), __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_seq, 1u, __ATOMIC_SEQ_CST);   // even: published
    __atomic_add_fetch(&g_count, 1, __ATOMIC_RELEASE);
    SerialLogger::Log("[mount] add ");
    SerialLogger::Log(cpath);
    SerialLogger::Log(" -> ");
    SerialLogger::Log(croot);
    SerialLogger::Log(" dev=");
    SerialLogger::LogDec((int)dev);
    SerialLogger::Log((flags & KM_KURONO) ? " kurono" : "");
    SerialLogger::Log((flags & KM_RO) ? " ro" : "");
    SerialLogger::Log("\r\n");
    return 0;
}

int Remove(const char* path) {
    if (!path || path[0] != '/') return -22;
    PathBuf cpath;
    if (!cpath.ok() || !Canonicalize(path, cpath, cpath.cap)) return -36;

    MountLockGuard ml;
    int slot = -1;
    for (int i = 0; i < MT_MAX; i++) {
        if (g_ent[i].used && mt_eq(g_ent[i].path, cpath)) { slot = i; break; }
    }
    if (slot < 0) return -2;   // ENOENT

    uint32_t gen = g_ent[slot].gen;
    uint32_t ng = ++g_gen_next;
    if (ng == 0) ng = ++g_gen_next;
    // only remove while nobody is pinned (CAS clears the generation only if pins == 0)
    uint64_t expect = ((uint64_t)gen << 32);
    uint64_t nw = ((uint64_t)ng << 32);
    if (!__atomic_compare_exchange_n(&g_pinw[slot], &expect, nw, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return -16;   // EBUSY

    __atomic_fetch_add(&g_seq, 1u, __ATOMIC_SEQ_CST);
    g_ent[slot].used = 0;
    g_ent[slot].gen = ng;
    g_ent[slot].st_dev = 0;
    g_ent[slot].vol = nullptr;
    __atomic_fetch_add(&g_seq, 1u, __ATOMIC_SEQ_CST);
    __atomic_sub_fetch(&g_count, 1, __ATOMIC_RELEASE);
    KVFS::SetMountPoint(cpath, false);
    SerialLogger::Log("[mount] remove ");
    SerialLogger::Log(cpath);
    SerialLogger::Log("\r\n");
    return 0;
}

bool Lookup(const char* canon_abs_path, KMountHit* hit, char* restbuf, uint32_t restlen) {
    if (!hit || !restbuf || restlen == 0) return false;
    if (!Enabled()) return false;
    if (!canon_abs_path || canon_abs_path[0] != '/') return false;
    LookupEx ex;
    if (!lookup_ex(canon_abs_path, &ex)) return false;
    if (!mt_copy(restbuf, restlen, ex.rest)) {
        unpin_ex(&ex);
        return false;
    }
    hit->vol = ex.hit.vol;
    hit->rest = restbuf;
    hit->st_dev = ex.hit.st_dev;
    hit->flags = ex.hit.flags;
    hit->entry_id = ex.gen;
    return true;
}

void Unpin(const KMountHit& hit) {
    if (hit.vol) vol_unpin(hit.vol);
    if (hit.entry_id == 0 && hit.st_dev == 0) return;
    for (int tries = 0; tries < 128; tries++) {
        uint32_t s0 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) { mt_pause_fast(); continue; }
        int slot = -1;
        uint32_t gen = 0;
        for (int i = 0; i < MT_MAX; i++) {
            if (!g_ent[i].used) continue;
            if (hit.entry_id) {
                if (g_ent[i].gen == hit.entry_id) { slot = i; gen = g_ent[i].gen; break; }
            } else if (g_ent[i].st_dev == hit.st_dev) {
                slot = i; gen = g_ent[i].gen; break;
            }
        }
        if (slot < 0) return;   // entry gone (only possible after all pins drained)
        uint32_t s1 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s1 != s0 || (s1 & 1u)) continue;
        mt_undo_pin(slot, gen);
        return;
    }
}

int ForEach(void (*fn)(const char* path, Ext4Vol* v, uint8_t flags, void* arg), void* arg) {
    if (!fn) return -22;
    if (!Enabled()) return 0;
    for (int i = 0; i < MT_MAX; i++) {
        // snapshot one slot under the seqlock
        PathBuf path;
        uint8_t flags = 0;
        Ext4Vol* vol = nullptr;
        uint32_t gen = 0;
        bool used = false;
        for (int tries = 0; tries < 128; tries++) {
            uint32_t s0 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
            if (s0 & 1u) { mt_pause_fast(); continue; }
            used = g_ent[i].used != 0;
            if (used) {
                mt_copy(path, path.cap, g_ent[i].path);
                flags = g_ent[i].flags;
                vol = g_ent[i].vol;
                gen = g_ent[i].gen;
            }
            uint32_t s1 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
            if (s1 == s0 && !(s1 & 1u)) break;
        }
        if (!used) continue;
        // pin entry + volume around the callback
        uint64_t w = __atomic_load_n(&g_pinw[i], __ATOMIC_RELAXED);
        bool ok = false;
        for (;;) {
            if ((uint32_t)(w >> 32) != gen) break;
            uint64_t nw = w + 1;
            if (__atomic_compare_exchange_n(&g_pinw[i], &w, nw, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { ok = true; break; }
        }
        if (!ok) continue;
        if (vol != nullptr && !vol_try_pin(vol)) { mt_undo_pin(i, gen); continue; }
        fn(path, vol, flags, arg);
        if (vol) vol_unpin(vol);
        mt_undo_pin(i, gen);
    }
    return 0;
}

bool IsUnderFlag(const char* canon_abs_path, uint8_t flag) {
    if (!Enabled() || !canon_abs_path || canon_abs_path[0] != '/') return false;
    if (!__atomic_load_n(&g_count, __ATOMIC_ACQUIRE)) return false;
    for (int tries = 0; tries < 128; tries++) {
        uint32_t s0 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) { mt_pause_fast(); continue; }
        int best = -1;
        uint16_t best_len = 0;
        uint8_t bflags = 0;
        for (int i = 0; i < MT_MAX; i++) {
            if (!g_ent[i].used) continue;
            uint16_t plen = g_ent[i].plen;
            if (plen == 0 || mt_len(canon_abs_path) < (uint32_t)plen) continue;
            if (!mt_eq_n(canon_abs_path, g_ent[i].path, plen)) continue;
            char nx = canon_abs_path[plen];
            if (nx != 0 && nx != '/') continue;
            if (best < 0 || plen > best_len) {
                best = i; best_len = plen; bflags = g_ent[i].flags;
            }
        }
        uint32_t s1 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s1 != s0 || (s1 & 1u)) continue;
        return best >= 0 && (bflags & flag) != 0;
    }
    return false;
}

bool IsKuronoMountAt(const char* canon_abs_path) {
    if (!Enabled() || !canon_abs_path || canon_abs_path[0] != '/') return false;
    if (!__atomic_load_n(&g_count, __ATOMIC_ACQUIRE)) return false;
    uint32_t len = mt_len(canon_abs_path);
    for (int tries = 0; tries < 128; tries++) {
        uint32_t s0 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) { mt_pause_fast(); continue; }
        bool found = false;
        for (int i = 0; i < MT_MAX; i++) {
            if (!g_ent[i].used || g_ent[i].plen != len) continue;
            if ((g_ent[i].flags & KM_KURONO) && mt_eq_n(canon_abs_path, g_ent[i].path, len)) {
                found = true;
                break;
            }
        }
        uint32_t s1 = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s1 != s0 || (s1 & 1u)) continue;
        return found;
    }
    return false;
}

bool RestOf(const char* full, char* rest, uint32_t restlen, uint32_t* dev_out, uint8_t* flags_out) {
    if (!rest || restlen == 0) return false;
    if (!Any() || !full || full[0] != '/') return false;
    PathBuf canon;
    if (!canon.ok() || !Canonicalize(full, canon, canon.cap)) return false;
    LookupEx ex;
    if (!lookup_ex(canon, &ex)) return false;
    bool ok = mt_copy(rest, restlen, ex.rest);
    if (ok) {
        if (dev_out) *dev_out = ex.hit.st_dev;
        if (flags_out) *flags_out = ex.hit.flags;
    }
    unpin_ex(&ex);
    return ok;
}

bool NeedsSlow(const char* resolved) {
    if (!Any()) return false;
    if (!resolved || resolved[0] != '/') return false;
    PathBuf canon;
    if (!canon.ok() || !Canonicalize(resolved, canon, canon.cap)) return true;
    if (!mt_eq(canon, resolved)) return true;
    LookupEx ex;
    bool hit = lookup_ex(canon, &ex);
    if (hit) unpin_ex(&ex);
    return hit || KVFS::MountAlias(canon, true, nullptr, 0);
}

int Resolve(const char* resolved_kurono, bool follow_final, KMountPath* out) {
    if (!out) return -22;
    if (!out->ensure()) return -12;
    out->hit = false;
    out->m.vol = nullptr;
    out->m.rest = out->rest;
    out->m.st_dev = 1;
    out->m.flags = 0;
    out->full[0] = 0;
    out->rest[0] = 0;
    if (!resolved_kurono || resolved_kurono[0] != '/') return -22;
    if (!Any()) {
        mt_copy(out->full, KVFS_MAX_PATH, resolved_kurono);
        return 0;
    }
    PathBuf cur;
    if (!cur.ok() || !Canonicalize(resolved_kurono, cur, cur.cap)) return -36;

    int hops = 0;
    for (;;) {
        LookupEx ex;
        if (!ex.buf) return -12;
        if (!lookup_ex(cur, &ex)) {
            // another name of a mounted directory (/kurono/user/home for /home), or a
            // ram link that leads into one: go on under the mount's own name
            PathBuf al, can;
            if (!al.ok() || !can.ok()) return -12;
            if (KVFS::MountAlias(cur, follow_final, al, al.cap)) {
                if (hops++ >= 40) return -40;
                if (!Canonicalize(al, can, can.cap)) return -36;
                mt_copy(cur, cur.cap, can);
                continue;
            }
            // KVFS / legacy path: no in-volume symlink walking here
            mt_copy(out->full, KVFS_MAX_PATH, cur);
            out->hit = false;
            return 0;
        }
        // walk the volume-relative path components looking for symlinks
        const char* rest = ex.rest;
        int cs = 1;   // rest[0] == '/'
        bool followed = false;
        while (rest[cs]) {
            int ce = cs;
            while (rest[ce] && rest[ce] != '/') ce++;
            PathBuf prefix;
            if (!prefix.ok()) { unpin_ex(&ex); return -12; }
            uint32_t pl = (uint32_t)ce;
            if (pl >= (uint32_t)prefix.cap) { unpin_ex(&ex); return -36; }
            for (uint32_t i = 0; i < pl; i++) prefix[i] = rest[i];
            prefix[pl] = 0;
            bool is_last = (rest[ce] == 0);

            Ext4Inode in;
            int sr = VolStat(ex.hit, prefix, &in);
            if (sr != 0) {
                // no further component exists: nothing deeper to follow
                break;
            }
            bool is_lnk = ((in.i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK);
            if (is_lnk && (!is_last || follow_final)) {
                PathBuf tgt;
                if (!tgt.ok()) { unpin_ex(&ex); return -12; }
                int tl = VolReadLink(ex.hit, prefix, tgt, tgt.cap);
                if (tl < 0) { unpin_ex(&ex); return -5; }
                tgt[tl < tgt.cap ? tl : tgt.cap - 1] = 0;
                // the names behind the link stay: link/a/b is target/a/b. without them a
                // file below a linked directory opened (or removed) the directory
                {
                    uint32_t tn = mt_len(tgt);
                    for (int i = ce; rest[i]; i++) {
                        if (tn + 1 >= (uint32_t)tgt.cap) { unpin_ex(&ex); return -36; }
                        tgt[tn++] = rest[i];
                    }
                    tgt[tn] = 0;
                }
                if (hops >= 40) { unpin_ex(&ex); return -40; }   // ELOOP
                hops++;

                PathBuf newfull;
                if (!newfull.ok()) { unpin_ex(&ex); return -12; }
                if (tgt[0] == '/') {
                    // absolute target re-enters the table from the process root
                    PathBuf kres;
                    if (!kres.ok()) { unpin_ex(&ex); return -12; }
                    mt_translate_abs(tgt, kres, kres.cap);
                    // /etc and /var are two trees: a name the generated one does not have is
                    // the volume's, as for a path a program gives itself
                    if (((mt_has_prefix(tgt, "/etc/") && IsKuronoMountAt("/etc")) ||
                         (mt_has_prefix(tgt, "/var/") && !mt_has_prefix(tgt, "/var/run/") &&
                          !mt_has_prefix(tgt, "/var/lock/") && IsKuronoMountAt("/var"))) && !mt_eq(kres, tgt)) {
                        KVFSStatInfo gs;
                        if (KVFS::StatInfo(kres, &gs, true) != KVFS_OK) mt_copy(kres, kres.cap, tgt);
                    }
                    if (!Canonicalize(kres, newfull, newfull.cap)) { unpin_ex(&ex); return -36; }
                } else {
                    PathBuf linkfull;
                    if (!linkfull.ok()) { unpin_ex(&ex); return -12; }
                    if (!mt_full_of_vol(ex.mpath, ex.vroot, prefix, linkfull, linkfull.cap)) {
                        unpin_ex(&ex); return -36;
                    }
                    // dirname(linkfull) + "/" + target
                    PathBuf comb(2 * KVFS_MAX_PATH);
                    if (!comb.ok()) { unpin_ex(&ex); return -12; }
                    uint32_t ll = mt_len(linkfull);
                    uint32_t dirn = ll;
                    while (dirn > 1 && linkfull[dirn - 1] != '/') dirn--;
                    if (dirn > 1) dirn--;   // drop the slash before the name
                    uint32_t n = 0;
                    for (uint32_t i = 0; i < dirn && n + 1 < (uint32_t)comb.cap; i++) comb[n++] = linkfull[i];
                    if (n == 0) comb[n++] = '/';
                    if (comb[n - 1] != '/') { if (n + 1 < (uint32_t)comb.cap) comb[n++] = '/'; }
                    for (uint32_t i = 0; tgt[i] && n + 1 < (uint32_t)comb.cap; i++) comb[n++] = tgt[i];
                    comb[n] = 0;
                    if (!Canonicalize(comb, newfull, newfull.cap)) { unpin_ex(&ex); return -36; }
                }
                unpin_ex(&ex);
                mt_copy(cur, cur.cap, newfull);
                followed = true;
                break;   // restart lookup from the new full path
            }
            cs = ce;
            while (rest[cs] == '/') cs++;
        }
        if (followed) continue;

        // no symlink followed on this pass: this mount owns the path
        out->hit = true;
        if (!mt_copy(out->rest, KVFS_MAX_PATH, ex.rest)) { unpin_ex(&ex); return -36; }
        if (!mt_copy(out->full, KVFS_MAX_PATH, cur)) { unpin_ex(&ex); return -36; }
        out->m.vol = ex.hit.vol;
        out->m.rest = out->rest;
        out->m.st_dev = ex.hit.st_dev;
        out->m.flags = ex.hit.flags;
        out->m.entry_id = ex.gen;
        out->entry_id = ex.gen;
        // ownership of the pin moves to out
        return 0;
    }
}

// Volume operation wrappers: Ext4Vol when the entry names one, the legacy static
// Ext4 facade when vol == null.

// Directory timestamps: the driver's dir-entry mutators do not stamp the parent,
// so the wrappers update the parent dir's mtime/ctime through SetMeta after a
// successful create/mkdir/rmdir/unlink/rename/symlink (Linux semantics).
static void mt_parent_path(const char* p, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!p || p[0] != '/') return;
    int n = 0; while (p[n]) n++;
    while (n > 1 && p[n - 1] == '/') n--;
    int cut = n;
    while (cut > 0 && p[cut - 1] != '/') cut--;
    if (cut <= 1) {
        if (cap > 1) { out[0] = '/'; out[1] = 0; }
        return;
    }
    int o = 0;
    for (int i = 0; i < cut - 1 && o < cap - 1; i++) out[o++] = p[i];
    out[o] = 0;
}
static void mt_touch_parent(const KMountHit& h, const char* path) {
    PathBuf par;
    if (!par.ok()) return;
    mt_parent_path(path, par, par.cap);
    if (!par[0]) return;
    int64_t now = (int64_t)(TimeManager::RealtimeBaseSeconds() + Timer::GetRealMs64() / 1000);
    if (h.vol) (void)h.vol->SetMeta(par, -1, -1, -1, -1, now);
    else (void)Ext4::SetMeta(par, -1, -1, -1, -1, now);
}
int VolOpen(const KMountHit& h, const char* path, uint8_t flags) {
    if ((h.flags & KM_RO) && (flags & 2)) return -30;   // EROFS
    if (h.vol) return h.vol->Open(path, flags);
    return Ext4::Open(path, flags);
}
int VolOpenFast(const KMountHit& h, const char* path, uint8_t flags) {
    if ((h.flags & KM_RO) && (flags & 2)) return -30;
    if (h.vol) return h.vol->OpenFast(path, flags);
    return Ext4::OpenFast(path, flags);
}
int VolCreateFile(const KMountHit& h, const char* path, uint16_t mode) {
    if (h.flags & KM_RO) return -30;
    int r = h.vol ? h.vol->CreateFile(path, mode) : Ext4::CreateFile(path, mode);
    if (r == 0) mt_touch_parent(h, path);
    return r;
}
int VolCreateFileAt(const KMountHit& h, const char* path, uint16_t mode, uint32_t* ino_out) {
    if (h.flags & KM_RO) return -30;
    uint32_t ino = 0;
    int r = h.vol ? h.vol->CreateFile(path, mode) : Ext4::CreateFile(path, mode);
    if (r == 0) {
        mt_touch_parent(h, path);
        if (ino_out) {
            if ((h.vol ? h.vol->LookupInode(path, &ino) : Ext4::LookupInode(path, &ino)) == 0)
                *ino_out = ino;
        }
    }
    return r;
}
int VolStat(const KMountHit& h, const char* path, Ext4Inode* out) {
    if (h.vol) return h.vol->Stat(path, out);
    return Ext4::Stat(path, out);
}
int VolStatPathFast(const KMountHit& h, const char* path, Ext4Inode* out) {
    if (h.vol) return h.vol->StatPathFast(path, out);
    return Ext4::StatPathFast(path, out);
}
int VolStatByFd(const KMountHit& h, int fd, Ext4Inode* out) {
    if (h.vol) return h.vol->StatByFd(fd, out);
    return Ext4::StatByFd(fd, out);
}
int VolLookupIno(const KMountHit& h, const char* path, uint32_t* ino) {
    if (h.vol) return h.vol->LookupInode(path, ino);
    return Ext4::LookupInode(path, ino);
}
bool VolExists(const KMountHit& h, const char* path) {
    if (h.vol) return h.vol->Exists(path);
    return Ext4::Exists(path);
}
bool VolIsDir(const KMountHit& h, const char* path) {
    if (h.vol) return h.vol->IsDir(path);
    return Ext4::IsDir(path);
}
bool VolIsFile(const KMountHit& h, const char* path) {
    if (h.vol) return h.vol->IsFile(path);
    return Ext4::IsFile(path);
}
int VolMkdir(const KMountHit& h, const char* path, uint16_t mode) {
    if (h.flags & KM_RO) return -30;
    int r = h.vol ? h.vol->Mkdir(path, mode) : Ext4::Mkdir(path, mode);
    if (r == 0) mt_touch_parent(h, path);
    return r;
}
// create the parent directories of a volume-relative path (union copy-up when a
// generated system directory shadows a missing data directory).
int VolEnsureParents(const KMountHit& h, const char* path) {
    if (h.flags & KM_RO) return -30;
    if (!path || path[0] != '/') return -22;
    PathBuf tmp;
    if (!tmp.ok()) return -12;
    uint32_t l = 0;
    while (path[l]) { if (l + 1 >= (uint32_t)tmp.cap) return -36; tmp[l] = path[l]; l++; }
    tmp[l] = 0;
    int last = -1;
    for (uint32_t i = l; i > 0; i--) if (tmp[i - 1] == '/') { last = (int)i - 1; break; }
    if (last <= 0) return 0;
    uint32_t i = 1;
    while (i < (uint32_t)last) {
        while (i < (uint32_t)last && tmp[i] == '/') i++;
        if (i >= (uint32_t)last) break;
        while (i < (uint32_t)last && tmp[i] != '/') i++;
        PathBuf pref;
        if (!pref.ok()) return -12;
        uint32_t n = 0;
        for (uint32_t k = 0; k < i && n + 1 < (uint32_t)pref.cap; k++) pref[n++] = tmp[k];
        pref[n] = 0;
        if (pref[0] == '/' && pref[1] == 0) continue;
        if (!VolIsDir(h, pref)) {
            int r = VolMkdir(h, pref, 0755);
            if (r != 0 && r != -17 && !VolIsDir(h, pref)) return r;
        }
        if (i < (uint32_t)last && tmp[i] == '/') i++;
    }
    return 0;
}
int VolRmdir(const KMountHit& h, const char* path) {
    if (h.flags & KM_RO) return -30;
    int r = h.vol ? h.vol->Rmdir(path) : Ext4::Rmdir(path);
    if (r == 0) mt_touch_parent(h, path);
    return r;
}
int VolUnlink(const KMountHit& h, const char* path) {
    if (h.flags & KM_RO) return -30;
    int r = h.vol ? h.vol->Unlink(path) : Ext4::Unlink(path);
    if (r == 0) mt_touch_parent(h, path);
    return r;
}
int VolRename(const KMountHit& h, const char* from, const char* to) {
    if (h.flags & KM_RO) return -30;
    int r = h.vol ? h.vol->Rename(from, to) : Ext4::Rename(from, to);
    if (r == 0) { mt_touch_parent(h, from); mt_touch_parent(h, to); }
    return r;
}
int VolReadLink(const KMountHit& h, const char* path, char* buf, int max) {
    if (h.vol) return h.vol->ReadLink(path, buf, max);
    return Ext4::ReadLink(path, buf, max);
}
int VolSymlink(const KMountHit& h, const char* target, const char* path) {
    if (h.flags & KM_RO) return -30;
    int r = h.vol ? h.vol->Symlink(target, path) : Ext4::Symlink(target, path);
    if (r == 0) mt_touch_parent(h, path);
    return r;
}
int VolLink(const KMountHit& h, const char* oldpath, const char* path) {
    if (h.flags & KM_RO) return -30;
    if (!h.vol) return -95;
    int r = h.vol->Link(oldpath, path);
    if (r == 0) mt_touch_parent(h, path);
    return r;
}
int VolSetMeta(const KMountHit& h, const char* path, int32_t mode,
               int64_t uid, int64_t gid, int64_t atime_s, int64_t mtime_s) {
    if (h.flags & KM_RO) return -30;
    if (h.vol) return h.vol->SetMeta(path, mode, uid, gid, atime_s, mtime_s);
    return Ext4::SetMeta(path, mode, uid, gid, atime_s, mtime_s);
}
int VolTruncatePath(const KMountHit& h, const char* path, uint64_t size) {
    if (h.flags & KM_RO) return -30;
    if (h.vol) return h.vol->Truncate(path, size);
    return Ext4::Truncate(path, size);
}
int VolFtruncateFd(const KMountHit& h, int fd, uint64_t size) {
    if (h.flags & KM_RO) return -30;
    if (h.vol) return h.vol->FtruncateFd(fd, size);
    return Ext4::FtruncateFd(fd, size);
}
int VolSync(const KMountHit& h) {
    if (h.vol) return h.vol->Sync();
    return Ext4::Legacy()->Sync();
}
int VolListDir(const KMountHit& h, const char* path, Ext4DirInfo* entries, int max, uint32_t start) {
    if (h.vol) return h.vol->ListDir(path, entries, max, start);
    return Ext4::ListDir(path, entries, max, start);
}
int VolListDirFast(const KMountHit& h, const char* path, Ext4DirInfo* entries, int max, uint32_t start) {
    if (h.vol) return h.vol->ListDirFast(path, entries, max, start);
    return Ext4::ListDirFast(path, entries, max, start);
}
int VolTruncateFd(const KMountHit& h, int fd) {
    if (h.flags & KM_RO) return -30;
    if (h.vol) return h.vol->TruncateFd(fd);
    return Ext4::TruncateFd(fd);
}
uint32_t VolHandleGen(const KMountHit& h, int fd) {
    if (h.vol) return h.vol->HandleGen(fd);
    return Ext4::HandleGen(fd);
}
int VolSeek(const KMountHit& h, int fd, int64_t off, int whence) {
    if (h.vol) return h.vol->Seek(fd, off, whence);
    return Ext4::Seek(fd, off, whence);
}
int VolPReadFd(const KMountHit& h, int fd, uint64_t off, void* buf, uint32_t len, uint32_t gen) {
    if (h.vol) return h.vol->PReadFd(fd, off, buf, len, gen);
    return Ext4::PReadFd(fd, off, buf, len, gen);
}
int VolWriteFd(const KMountHit& h, int fd, uint32_t gen, bool append, uint64_t pos, const void* buf, uint32_t len) {
    if (h.vol) return h.vol->WriteFd(fd, gen, append, pos, buf, len);
    return Ext4::WriteFd(fd, gen, append, pos, buf, len);
}
int VolCloseFd(const KMountHit& h, int fd, uint32_t gen) {
    if (h.vol) return h.vol->CloseGen(fd, gen);
    return Ext4::CloseGen(fd, gen);
}
uint32_t VolBlockSize(const KMountHit& h) {
    if (h.vol) return h.vol->BlockSize();
    return Ext4::BlockSize();
}
bool VolReadOnly(const KMountHit& h) {
    if (h.flags & KM_RO) return true;
    if (h.vol) return h.vol->IsReadOnly();
    return Ext4::IsReadOnly();
}
int64_t VolFileSize(const KMountHit& h, const char* path) {
    if (h.vol) return h.vol->FileSize(path);
    return Ext4::FileSize(path);
}
int VolReadWholeFile(const KMountHit& h, const char* path, void* buf, uint32_t max_len) {
    if (h.vol) return h.vol->ReadWholeFile(path, buf, max_len);
    return Ext4::ReadWholeFile(path, buf, max_len);
}
int VolStatFs(const KMountHit& h, uint64_t* blocks, uint64_t* bfree,
              uint64_t* files, uint64_t* ffree, uint32_t* bsize) {
    if (h.vol) return h.vol->StatFs(blocks, bfree, files, ffree, bsize);
    return Ext4::StatFs(blocks, bfree, files, ffree, bsize);
}

}  // namespace MountTable

KMountPath::KMountPath() : hit(false), entry_id(0), full(nullptr), rest(nullptr), buf(nullptr) {
    m.vol = nullptr; m.st_dev = 1; m.flags = 0; m.entry_id = 0;
    m.rest = "";
}
bool KMountPath::ensure() {
    if (buf) return true;
    buf = (char*)KernelHeap::Alloc((size_t)KVFS_MAX_PATH * 2);
    if (!buf) return false;
    full = buf;
    rest = buf + KVFS_MAX_PATH;
    full[0] = rest[0] = 0;
    m.rest = rest;
    return true;
}

KMountPath::~KMountPath() {
    if (hit) MountTable::Unpin(m);
    if (buf) KernelHeap::Free(buf);
}
