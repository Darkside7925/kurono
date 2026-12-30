// kbackup.cpp: see kbackup.h for the design.
#include "kbackup.h"
#include "kbackup_vol.h"
#include "installer.h"
#include "installer_disk.h"
#include "setup_state.h"
#include "power.h"
#include "../drivers/blockdev.h"
#include "../drivers/disklog.h"
#include "../drivers/nvme.h"
#include "../drivers/rtc.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/persist.h"
#include "../fs/datafs.h"
#include "../kernel/heap.h"
#include "../linux/ext4.h"
#include "../kernel/kcrash.h"
#include "../kernel/pmm.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../security/kcrypto.h"
#include "../virt/vm_host.h"

namespace KBackup {

namespace {

// small string helpers (no libc in the kernel)
int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
void scpy(char* d, const char* s, int cap) {
    int i = 0;
    for (; s && s[i] && i < cap - 1; i++) d[i] = s[i];
    d[i] = 0;
}
void sapp(char* d, const char* s, int cap) {
    int n = slen(d);
    for (int i = 0; s && s[i] && n < cap - 1; i++) d[n++] = s[i];
    d[n] = 0;
}
bool seq(const char* a, const char* b) {
    for (;; a++, b++) { if (*a != *b) return false; if (!*a) return true; }
}
bool sstarts(const char* s, const char* p) {
    for (; *p; s++, p++) if (*s != *p) return false;
    return true;
}
char upc(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
void u64s(uint64_t v, char* out) {
    char t[24]; int k = 0;
    if (!v) t[k++] = '0';
    while (v) { t[k++] = (char)('0' + v % 10); v /= 10; }
    int n = 0;
    while (k) out[n++] = t[--k];
    out[n] = 0;
}
void sapp_u(char* d, uint64_t v, int cap) { char t[24]; u64s(v, t); sapp(d, t, cap); }
// "3.2 GB" with integer math
void size_text(uint64_t b, char* out, int cap) {
    out[0] = 0;
    uint64_t kb = b / 1024, mb = kb / 1024, gb = mb / 1024;
    if (gb >= 10) { sapp_u(out, gb, cap); sapp(out, " GB", cap); }
    else if (gb >= 1) { sapp_u(out, gb, cap); sapp(out, ".", cap); sapp_u(out, (mb % 1024) * 10 / 1024, cap); sapp(out, " GB", cap); }
    else if (mb >= 1) { sapp_u(out, mb, cap); sapp(out, " MB", cap); }
    else if (kb >= 1) { sapp_u(out, kb, cap); sapp(out, " KB", cap); }
    else { sapp_u(out, b, cap); sapp(out, " B", cap); }
}
void hex_of(const uint8_t* in, int n, char* out) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { out[2 * i] = hx[in[i] >> 4]; out[2 * i + 1] = hx[in[i] & 15]; }
    out[2 * n] = 0;
}
bool unhex(const char* s, uint8_t* out, int n) {
    for (int i = 0; i < n; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[2 * i + k];
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v * 16 + d;
        }
        out[i] = (uint8_t)v;
    }
    return true;
}
void log(const char* a, const char* b = nullptr, const char* c = nullptr) {
    SerialLogger::Log("[kbackup] ");
    SerialLogger::Log(a);
    if (b) SerialLogger::Log(b);
    if (c) SerialLogger::Log(c);
    SerialLogger::Log("\r\n");
}

// state
bool g_enabled = true;
volatile bool g_busy = false, g_cancel = false, g_worker_up = false;
volatile int g_req = 0;                 // Op to run, 0 = none
Spinlock g_lock;
Status g_st;
Target g_tg[MAX_TARGETS];
int g_ntg = 0;
Source g_src;
int g_req_target = -1;
uint32_t g_req_opt = 0;
uint64_t g_t0 = 0;
uint64_t g_prog_total = 0, g_prog_done = 0;   // the running job's bytes
void (*g_hook)(const Status&) = nullptr;       // Recovery draws its page from this
uint32_t g_hook_ms = 0;
void call_hook() {
    if (!g_hook) return;
    uint32_t now = (uint32_t)Timer::GetRealMs64();
    if (now - g_hook_ms < 250) return;
    g_hook_ms = now;
    Status s; { SpinLockGuard g(g_lock); s = g_st; }
    g_hook(s);
}

void st_label(const char* l) { { SpinLockGuard g(g_lock); scpy(g_st.label, l, sizeof(g_st.label)); } call_hook(); }
bool cancelled() { return __atomic_load_n(&g_cancel, __ATOMIC_ACQUIRE); }

// pct over [lo, hi] of the job from byte progress
void st_bytes(uint64_t done, uint64_t total, int lo, int hi) {
    { SpinLockGuard g(g_lock);
      g_st.done = done; g_st.total = total;
      g_st.pct = total ? lo + (int)((uint64_t)(hi - lo) * done / total) : lo; }
    call_hook();
}

// kls released around nvme-only calls (the same way the installer does) so a long copy
// does not hold the big lock against the gui; never around ahci / usb calls
struct Relax {
    int depth = 0;
    Relax() { if (Scheduler::SchedV2() && LinuxSyscall::KlsHeldHere()) depth = LinuxSyscall::KlsDropAll(); }
    ~Relax() { if (depth) LinuxSyscall::KlsRestore(depth); }
};
void yield_a_bit() { if (!LinuxSyscall::KlsHeldHere() && Scheduler::SchedV2()) Scheduler::CondResched(); }

// the file model
// a manifest entry is one of: a file of the KURONO FAT root (MT_ROOT, the old layout),
// a file of the ext4 data volume (MT_FILE), a directory of the data volume (MT_DIR) or a
// symlink of the data volume (MT_LINK).
enum MType : uint8_t { MT_ROOT = 0, MT_FILE = 1, MT_DIR = 2, MT_LINK = 3 };
struct SrcEnt { char name[13]; char real[64]; uint8_t cls; uint32_t size; uint16_t wdate, wtime; };
struct MEnt {
    char     name[13];   // MT_ROOT: 8.3 name; MT_FILE: the alias 8.3 name on the target
    char     path[256];  // MT_FILE/MT_DIR/MT_LINK: full path on the data volume ("/home/user/x")
    char     real[64];   // MT_ROOT: the VFAT long name, when the source file had one
    char     link[256];  // MT_LINK: the link target
    uint8_t  type;
    uint8_t  cls;
    uint8_t  state;      // 0 unchecked, 1 ok, 2 hash differs, 3 missing, 4 size differs
    uint8_t  lstate;     // 0 not here, 1 same, 2 differs; bit 4: newer here
    uint16_t mode, uid, gid;
    uint64_t size, trim;
    uint32_t mtime;
    uint8_t  sha[32];
};
struct SEnt { char name[256]; uint8_t cls; uint32_t size; };
struct LEnt { char name[13]; uint32_t size; uint32_t mtime; };
constexpr int MAX_SRC = 2048, MAX_SKIP = 512;
constexpr int MAN_CHUNK = 128, MAN_MAX_CHUNKS = 512;   // up to 65536 entries

SrcEnt* g_srcl = nullptr; int g_nsrc = 0;
MEnt**  g_man_chunks = nullptr; int g_nman = 0;
SEnt*   g_skip = nullptr; int g_nskip = 0; uint32_t g_skip_more = 0;      // this install's left-out files (a backup being made)
SEnt*   g_mskip = nullptr; int g_nmskip = 0; uint32_t g_mskip_more = 0;  // the inspected backup's skip lines
LEnt*   g_loc = nullptr;  int g_nloc = 0;
char    g_dv_err[300];     // the first data-volume path a walk could not read

MEnt* man_at(int i) {
    if (i < 0 || i >= g_nman || !g_man_chunks) return nullptr;
    MEnt* c = g_man_chunks[i / MAN_CHUNK];
    return c ? &c[i % MAN_CHUNK] : nullptr;
}
MEnt* man_add() {
    if (!g_man_chunks) return nullptr;
    int ci = g_nman / MAN_CHUNK;
    if (ci >= MAN_MAX_CHUNKS) return nullptr;
    if (!g_man_chunks[ci]) {
        g_man_chunks[ci] = (MEnt*)PMM::AllocBytes((size_t)MAN_CHUNK * sizeof(MEnt));
        if (!g_man_chunks[ci]) return nullptr;
    }
    MEnt* m = &g_man_chunks[ci][g_nman % MAN_CHUNK];
    memset(m, 0, sizeof(*m));
    g_nman++;
    return m;
}
void man_reset() { g_nman = 0; }
struct Insp {
    bool valid;            // g_man holds an inspected backup
    bool manifest_ok;
    Target t;
    char created[24], kernel[20], partition[40];
    uint32_t opts;
    uint64_t free_bytes, longest_run;
    char local_guid[40];
    uint64_t dv_free_bytes;   // free bytes of the data volume when the backup was inspected
    bool dv_here;             // the data volume was reachable during the inspection
    bool dv_allowed;          // this boot uses the data volume (ModeForThisBoot() == EXT4)
    uint32_t n_dv;            // entries that belong to the data volume
} g_insp;

template <class T> T* alloc_arr(int n) { return (T*)PMM::AllocBytes((size_t)n * sizeof(T)); }
bool ensure_arrays() {
    if (!g_srcl) g_srcl = alloc_arr<SrcEnt>(MAX_SRC);
    if (!g_man_chunks) g_man_chunks = (MEnt**)PMM::AllocBytes((size_t)MAN_MAX_CHUNKS * sizeof(MEnt*));
    if (!g_skip) g_skip = alloc_arr<SEnt>(MAX_SKIP);
    if (!g_mskip) g_mskip = alloc_arr<SEnt>(MAX_SKIP);
    if (!g_loc) g_loc = alloc_arr<LEnt>(MAX_SRC);
    return g_srcl && g_man_chunks && g_skip && g_mskip && g_loc;
}

// "KURONO  KFS" <-> "KURONO.KFS"
void from83(const char* n, char* out) {
    int o = 0;
    for (int i = 0; i < 8 && n[i] != ' '; i++) out[o++] = n[i];
    if (n[8] != ' ') {
        out[o++] = '.';
        for (int i = 8; i < 11 && n[i] != ' '; i++) out[o++] = n[i];
    }
    out[o] = 0;
}
bool to83(const char* dotted, char out[11]) {
    for (int k = 0; k < 11; k++) out[k] = ' ';
    int n = slen(dotted), dot = -1;
    for (int i = 0; i < n; i++) if (dotted[i] == '.') { if (dot >= 0) return false; dot = i; }
    int bl = dot < 0 ? n : dot, el = dot < 0 ? 0 : n - dot - 1;
    if (bl < 1 || bl > 8 || el > 3) return false;
    for (int i = 0; i < bl; i++) out[i] = upc(dotted[i]);
    for (int i = 0; i < el; i++) out[8 + i] = upc(dotted[dot + 1 + i]);
    return true;
}
bool ext_is(const char* name, const char* e) {
    int n = slen(name), dot = -1;
    for (int i = 0; i < n; i++) if (name[i] == '.') dot = i;
    return dot >= 0 && seq(name + dot + 1, e);
}
bool base_starts(const char* name, const char* p) { return sstarts(name, p); }

Class classify(const char* name) {
    if (seq(name, "KURONO.LOG")) return C_LIVE;
    if (seq(name, "BTKEYS.DAT")) return C_LOGIN;   // saved logins class, off by default
    // our own scratch files and the restore journal are never data
    if (ext_is(name, "~RS") || ext_is(name, "~OL") || ext_is(name, "~NW") || seq(name, "KBRESTOR.JNL")) return C_LIVE;
    if (ext_is(name, "ELF") || ext_is(name, "SO") || ext_is(name, "DAT") || ext_is(name, "EFI") || ext_is(name, "PIC")) return C_PACK;
    // pack files of an update set (system/update_set.h)
    static const char* const sx[] = { "EL1", "EL2", "SO1", "SO2", "TA1", "TA2", "DA1", "DA2", "BI1", "BI2", "BG1", "BG2", "EL3", "SO3", "TA3", "DA3", "BI3", "BG3" };
    for (const char* e : sx) if (ext_is(name, e)) return C_PACK;
    if (ext_is(name, "TAR")) return seq(name, "HOMEIN.TAR") ? C_DATA : C_PACK;
    if (base_starts(name, "FIREFOX.")) return C_PACK;
    if (base_starts(name, "CLAUDE.") || base_starts(name, "OPENCODE.")) return ext_is(name, "ENV") ? C_LOGIN : C_PACK;
    if (ext_is(name, "ENV")) return C_LOGIN;
    // My Linux's copy-on-write overlay (OWNxx.MAP, OWNxx.000...): tied to one disk's superblock, never worth keeping
    if (base_starts(name, "OWN") && (ext_is(name, "MAP") || (slen(name) >= 4 && name[slen(name) - 4] == '.' && name[slen(name) - 1] >= '0' && name[slen(name) - 1] <= '9'))) return C_PACK;
    if (ext_is(name, "LOG")) return C_LOG;
    if (base_starts(name, "ALPINE.") || base_starts(name, "DEBIAN.")) return C_GUEST;   // IMG and the chunks
    if (base_starts(name, "ALPKERN.") || base_starts(name, "ALPINIT.") || base_starts(name, "DEBKERN.") ||
        base_starts(name, "DEBINIT.") || seq(name, "LXSETUP.CFG")) return C_GUEST;
    if (ext_is(name, "KVD") || ext_is(name, "MP4")) return base_starts(name, "SETUP") ? C_PACK : C_MEDIA;
    if (seq(name, "KBOOT.CFG") || seq(name, "SETUP.CFG") || ext_is(name, "TAG")) return C_BOOT;
    if (ext_is(name, "CFG") || base_starts(name, "KFLAGS.")) return C_CONFIG;
    return C_DATA;
}
int distro_of(const char* name) {
    if (base_starts(name, "ALPINE.") || base_starts(name, "ALPKERN.") || base_starts(name, "ALPINIT.")) return 0;
    if (base_starts(name, "DEBIAN.") || base_starts(name, "DEBKERN.") || base_starts(name, "DEBINIT.")) return 1;
    return -1;
}

bool wanted_in_backup(int cls, uint32_t opt) {
    switch (cls) {
        case C_DATA: case C_CONFIG: case C_BOOT: return true;
        case C_EFI: return true;
        case C_GUEST: return (opt & F_GUESTS) != 0;
        case C_MEDIA: return (opt & F_MEDIA) != 0;
        case C_LOGIN: return (opt & F_LOGINS) != 0;
        case C_LOG: return (opt & F_LOGS) != 0;
        default: return false;
    }
}

// the ext4 data volume, as the backup engine sees it. DataFs owns the mounted
// volume: DataFs::Active() says the persistent tree is served from it and
// DataFs::Volume() is the Ext4Vol. The rig-only static Ext4 facade stays for a
// QEMU test image without DataFs (no DATAFS.CFG).
bool g_dv_rig = false;          // the rig mounted a legacy test volume itself (QEMU disks only)
int  g_dv_dev = -1;
uint64_t g_dv_off = 0;
Spinlock g_dv_io_lock;          // the ahci port is not reentrant (same rule as ext4test)
int dv_bd_read(uint64_t off, uint32_t len, void* buf, void*) {
    SpinLockCpuGuard g(g_dv_io_lock);
    return BlockDev::ReadBytes(g_dv_dev, off, len, buf) ? 0 : -1;   // Ext4::Mount adds part_offset
}
int dv_bd_write(uint64_t off, uint32_t len, const void* buf, void*) {
    SpinLockCpuGuard g(g_dv_io_lock);
    return BlockDev::WriteBytes(g_dv_dev, off, len, buf) ? 0 : -1;
}
bool dv_bd_flush(void*) {
    SpinLockCpuGuard g(g_dv_io_lock);
    return BlockDev::Flush(g_dv_dev);
}

// the mounted data volume object (DataFs), or null. dv_legacy is the rig-only
// static Ext4 fallback.
Ext4Vol* dv_vol() {
    if (DataFs::Mounted()) {
        Ext4Vol* v = DataFs::Volume();
        if (v) return v;
    }
    return nullptr;
}
bool dv_legacy() { return !dv_vol() && g_dv_rig && Ext4::IsMounted(); }
bool dv_active() { return DataFs::Active() || dv_legacy(); }
// the data volume is part of this boot's tree only when the record on the disk says so
bool dv_boot_uses_ext4() { return DataFs::ModeForThisBoot() == DataFs::EXT4; }

int  dv_stat(const char* p, Ext4Inode* st) {
    if (Ext4Vol* v = dv_vol()) return v->Stat(p, st);
    return dv_legacy() ? Ext4::Stat(p, st) : -19;
}
int  dv_list(const char* dir, Ext4DirInfo* out, int max, uint32_t start) {
    if (Ext4Vol* v = dv_vol()) return v->ListDir(dir, out, max, start);
    return dv_legacy() ? Ext4::ListDir(dir, out, max, start) : -19;
}
int  dv_read_link(const char* p, char* buf, int max) {
    if (Ext4Vol* v = dv_vol()) return v->ReadLink(p, buf, max);
    return dv_legacy() ? Ext4::ReadLink(p, buf, max) : -19;
}
int  dv_open(const char* p, uint8_t flags) {
    if (Ext4Vol* v = dv_vol()) return v->Open(p, flags);
    return dv_legacy() ? Ext4::Open(p, flags) : -19;
}
uint32_t dv_gen(int fd) {
    if (Ext4Vol* v = dv_vol()) return v->HandleGen(fd);
    return dv_legacy() ? Ext4::HandleGen(fd) : 0;
}
int  dv_pread(int fd, uint64_t off, void* buf, uint32_t len, uint32_t gen) {
    if (Ext4Vol* v = dv_vol()) return v->PReadFd(fd, off, buf, len, gen);
    return dv_legacy() ? Ext4::PReadFd(fd, off, buf, len, gen) : -9;
}
int  dv_write(int fd, uint32_t gen, uint64_t pos, const void* buf, uint32_t len) {
    if (Ext4Vol* v = dv_vol()) return v->WriteFd(fd, gen, false, pos, buf, len);
    return dv_legacy() ? Ext4::WriteFd(fd, gen, false, pos, buf, len) : -9;
}
void dv_close(int fd) {
    if (Ext4Vol* v = dv_vol()) { v->Close(fd); return; }
    if (dv_legacy()) Ext4::Close(fd);
}
int  dv_create(const char* p, uint16_t mode) {
    if (Ext4Vol* v = dv_vol()) return v->CreateFile(p, mode);
    return dv_legacy() ? Ext4::CreateFile(p, mode) : -19;
}
int  dv_mkdir(const char* p, uint16_t mode) {
    if (Ext4Vol* v = dv_vol()) return v->Mkdir(p, mode);
    return dv_legacy() ? Ext4::Mkdir(p, mode) : -19;
}
int  dv_unlink(const char* p) {
    if (Ext4Vol* v = dv_vol()) return v->Unlink(p);
    return dv_legacy() ? Ext4::Unlink(p) : -19;
}
int  dv_rename(const char* a, const char* b) {
    if (Ext4Vol* v = dv_vol()) return v->Rename(a, b);
    return dv_legacy() ? Ext4::Rename(a, b) : -19;
}
int  dv_symlink(const char* target, const char* p) {
    if (Ext4Vol* v = dv_vol()) return v->Symlink(target, p);
    return dv_legacy() ? Ext4::Symlink(target, p) : -19;
}
// mode/owner/times on the restored path; mode < 0 / uid < 0 leave the field.
int  dv_set_meta(const char* p, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime) {
    int32_t md = mode ? (int32_t)mode : -1;
    if (Ext4Vol* v = dv_vol()) return v->SetMeta(p, md, (int64_t)uid, (int64_t)gid, -1, (int64_t)mtime);
    if (dv_legacy()) return Ext4::SetMeta(p, md, (int64_t)uid, (int64_t)gid, -1, (int64_t)mtime);
    return -19;
}
// push the volume's dirty state and device cache out before a backup walk. files written
// while the walk runs may still be captured mid-change (same as Linux tools without a
// writers freeze); the KURONO.KFS side saves once and holds saves while it is copied.
int  dv_sync() {
    if (Ext4Vol* v = dv_vol()) return v->Sync();
    if (dv_legacy()) return Ext4::DevFlush() ? 0 : -1;
    return 0;
}
uint64_t dv_free_bytes() {
    if (Ext4Vol* v = dv_vol()) {
        uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0; uint32_t bs = 0;
        if (v->StatFs(&blocks, &bfree, &files, &ffree, &bs) == 0) return bfree * (uint64_t)bs;
    }
    return dv_legacy() ? Ext4::FreeBlocks() * (uint64_t)Ext4::BlockSize() : 0;
}
uint32_t dv_block_size() {
    if (Ext4Vol* v = dv_vol()) {
        uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0; uint32_t bs = 0;
        if (v->StatFs(&blocks, &bfree, &files, &ffree, &bs) == 0 && bs) return bs;
    }
    uint32_t b = dv_legacy() ? Ext4::BlockSize() : 4096;
    return b ? b : 4096;
}

uint64_t ext_size(const Ext4Inode* in) { return (uint64_t)in->i_size_lo | ((uint64_t)in->i_size_high << 32); }

// "/home/user/a.txt" -> "/home/user/.kbr1234"; the caller makes sure the parent exists.
void join_path(const char* dir, const char* name, char* out, int cap) {
    int dl = slen(dir);
    if (dl > 0 && dir[dl - 1] == '/') dl--;
    int nl = slen(name), o = 0;
    for (int i = 0; i < dl && o < cap - 1; i++) out[o++] = dir[i];
    if (o < cap - 1) out[o++] = '/';
    for (int i = 0; i < nl && o < cap - 1; i++) out[o++] = name[i];
    out[o] = 0;
}

// paths in a manifest are volume-relative and absolute ("/home/user/x"). reject
// anything that is not, and any "." / ".." component.
bool path_safe(const char* p) {
    if (!p || p[0] != '/') return false;
    int n = slen(p);
    if (n < 1 || n >= 256) return false;
    int comp = 0;
    for (int i = 1; i <= n; i++) {
        char c = p[i];
        if (c == '/' || c == 0) {
            if (comp == 0) return false;   // "//" or a trailing "/"
            if (p[i - 1] == '.' && (comp == 1 || (comp == 2 && p[i - 2] == '.'))) return false;
            comp = 0;
        } else {
            if ((unsigned char)c < 32 || c == 127) return false;
            comp++;
            if (comp > 255) return false;
        }
    }
    return p[n - 1] != '/';
}

// class of a data-volume path: the /apps pack tree is rebuildable like the old root pack
// files, /etc is configuration, media/log/login keep their options. everything else is
// user data.
bool ext_ci_is(const char* base, const char* e) {
    int bl = slen(base), el = slen(e);
    if (bl <= el || base[bl - el - 1] != '.') return false;
    for (int i = 0; i < el; i++) {
        char a = base[bl - el + i], b = e[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return false;
    }
    return true;
}
Class classify_data_path(const char* path, uint8_t kind) {
    const char* base = path;
    for (const char* p = path; *p; p++) if (*p == '/') base = p + 1;
    if (base[0] == '.' && base[1] == 'k' && base[2] == 'b' && base[3] == 'r') return C_LIVE;
    if (kind == 1) return C_DATA;
    if (sstarts(path, "/etc/")) return C_CONFIG;
    if (ext_ci_is(base, "env")) return C_LOGIN;
    if (ext_ci_is(base, "log")) return C_LOG;
    if (ext_ci_is(base, "kvd") || ext_ci_is(base, "mp4")) return C_MEDIA;
    return C_DATA;
}

// walk the mounted data volume from its root. fn sees every regular file, directory and
// symlink (kind 0/1/2); "." and ".." are skipped; special files are ignored. dirs are
// visited before their children. false stops early.
typedef bool (*DvWalkFn)(const char* path, const Ext4Inode* st, uint8_t kind, void* arg);
constexpr int DV_LIST_BATCH = 64;
bool dv_walk(DvWalkFn fn, void* arg) {
    if (!dv_active()) return true;
    struct Node { Node* next; char path[256]; };
    Node* head = nullptr; Node* tail = nullptr;
    auto push = [&](const char* p) -> bool {
        Node* nd = (Node*)KernelHeap::Alloc(sizeof(Node));
        if (!nd) return false;
        nd->next = nullptr;
        scpy(nd->path, p, sizeof(nd->path));
        if (!head) head = tail = nd;
        else { tail->next = nd; tail = nd; }
        return true;
    };
    if (!push("/")) return false;
    Ext4DirInfo* ents = (Ext4DirInfo*)KernelHeap::Alloc((size_t)DV_LIST_BATCH * sizeof(Ext4DirInfo));
    if (!ents) { while (head) { Node* n = head; head = n->next; KernelHeap::Free(n); } return false; }
    bool ok = true;
    g_dv_err[0] = 0;
    auto fail = [&](const char* what, const char* p) {
        log(what, p);
        scpy(g_dv_err, "data volume: ", sizeof(g_dv_err)); sapp(g_dv_err, what, sizeof(g_dv_err)); sapp(g_dv_err, p, sizeof(g_dv_err));
    };
    while (head && ok) {
        Node* nd = head; head = nd->next;
        if (!head) tail = nullptr;
        char dir[256]; scpy(dir, nd->path, sizeof(dir));
        KernelHeap::Free(nd);
        uint32_t start = 0;
        for (;;) {
            int n = dv_list(dir, ents, DV_LIST_BATCH, start);
            if (n < 0) { fail("listing failed: ", dir); ok = false; break; }
            if (n == 0) break;
            for (int i = 0; i < n && ok; i++) {
                const char* nm = ents[i].name;
                if (seq(nm, ".") || seq(nm, "..")) continue;
                char p[256];
                join_path(dir, nm, p, sizeof(p));
                if (slen(p) >= 255) { fail("path too long: ", p); ok = false; break; }
                if (!path_safe(p)) { fail("unsupported name: ", p); ok = false; break; }
                Ext4Inode st;
                if (dv_stat(p, &st) != 0) { fail("stat failed: ", p); ok = false; break; }
                uint16_t fmt = st.i_mode & EXT4_S_IFMT;
                uint8_t kind = fmt == EXT4_S_IFDIR ? 1 : fmt == EXT4_S_IFREG ? 0 : fmt == EXT4_S_IFLNK ? 2 : 9;
                if (kind == 9) continue;
                if (!fn(p, &st, kind, arg)) { ok = false; break; }
                if (kind == 1 && !push(p)) { ok = false; break; }
            }
            if (!ok) break;
            start += (uint32_t)n;
            if (n < DV_LIST_BATCH) break;
        }
    }
    KernelHeap::Free(ents);
    while (head) { Node* n = head; head = n->next; KernelHeap::Free(n); }
    return ok;
}

// 8.3 alias for a data-volume file stored in the backup folder: sequential, so no
// collision bookkeeping is needed ("KD000001.DF").
void dv_alias(uint32_t id, char out[13]) {
    static const char hx[] = "0123456789ABCDEF";
    out[0] = 'K'; out[1] = 'D';
    for (int i = 0; i < 6; i++) out[2 + i] = hx[(id >> (20 - 4 * i)) & 15];
    out[8] = '.'; out[9] = 'D'; out[10] = 'F'; out[11] = 0;
}

// parent directories of `path` (all but its last component)
int dv_mkdirs(const char* path, uint16_t mode) {
    int n = slen(path);
    char p[256];
    for (int i = 1; i < n; i++) {
        if (path[i] != '/') continue;
        if (i >= (int)sizeof(p)) return -36;
        for (int k = 0; k < i; k++) p[k] = path[k];
        p[i] = 0;
        int r = dv_mkdir(p, mode);
        if (r != 0 && r != -17) return r;
    }
    return 0;
}

// the running machine's side
void cur_kernel_id(char* out) {
    uint64_t id = KPanicLog::BuildId();
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) out[i] = hx[(id >> (60 - 4 * i)) & 15];
    out[16] = 0;
}

uint32_t fat_mtime(uint16_t d, uint16_t t) { return ((uint32_t)d << 16) | t; }

// EFI/: the files under it have 8.3 names but the backup folder is flat, so each
// one is stored under a short alias made from its path; the manifest keeps the
// path (the "real" name) and a restore writes it back through WritePathFile.
// This install wins: the entry is only put back when it is missing.
void efi_alias(const char* path, char out[13]) {
    uint32_t h = 2166136261u;
    for (int i = 0; path[i]; i++) { h ^= (uint8_t)path[i]; h *= 16777619u; }
    int dot = -1;
    for (int i = 0; path[i]; i++) if (path[i] == '.') dot = i; else if (path[i] == '/') dot = -1;
    char ext[4] = "BIN";
    if (dot > 0) {
        int k = 0;
        for (int i = dot + 1; path[i] && k < 3; i++, k++) {
            char c = path[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) { k = 0; break; }
            ext[k] = c;
        }
        if (k == 0) { ext[0] = 'B'; ext[1] = 'I'; ext[2] = 'N'; ext[3] = 0; }
    }
    static const char hx[] = "0123456789ABCDEF";
    out[0] = 'K';
    for (int i = 0; i < 7; i++) out[1 + i] = hx[(h >> (28 - 4 * i)) & 15];
    out[8] = '.';
    out[9] = ext[0]; out[10] = ext[1]; out[11] = ext[2];
    out[12] = 0;
}

void add_src_efi(const char* path, uint32_t size, uint16_t wdate, uint16_t wtime) {
    if (g_nsrc >= MAX_SRC) return;
    SrcEnt& s = g_srcl[g_nsrc++];
    efi_alias(path, s.name);
    scpy(s.real, path, sizeof(s.real));
    s.cls = C_EFI; s.size = size; s.wdate = wdate; s.wtime = wtime;
}

void scan_efi_dir(const char* dir8, int depth) {
    if (depth > 4) return;
    DiskLog::DirEnt* de = (DiskLog::DirEnt*)PMM::AllocBytes(128 * sizeof(DiskLog::DirEnt));
    if (!de) return;
    int n = DiskLog::ListDirEntries(dir8, de, 128);
    if (n == -3) n = 128;      // more entries than the buffer: take what fits (EFI trees are small)
    for (int i = 0; i < n; i++) {
        char nm[13];
        from83(de[i].name83, nm);
        if (!nm[0]) continue;
        char path[64]; int k = 0;
        for (int j = 0; dir8[j] && k < (int)sizeof(path) - 2; j++) path[k++] = dir8[j];
        path[k++] = '/';
        for (int j = 0; nm[j] && k < (int)sizeof(path) - 1; j++) path[k++] = nm[j];
        path[k] = 0;
        if (de[i].attr & 0x10) scan_efi_dir(path, depth + 1);
        else add_src_efi(path, de[i].size, de[i].wdate, de[i].wtime);
    }
    PMM::FreeBytes(de, 128 * sizeof(DiskLog::DirEnt));
}

bool local_path_exists(const char* path) {
    int sl = -1;
    for (int i = 0; path[i]; i++) if (path[i] == '/') sl = i;
    char n83[11];
    if (!to83(path + sl + 1, n83)) return false;
    if (sl < 0) { uint64_t sz = 0; return DiskLog::StatRootFile(n83, &sz) == 0; }
    char dir[64]; int dn = 0;
    for (int i = 0; i < sl && dn < (int)sizeof(dir) - 1; i++) dir[dn++] = path[i];
    dir[dn] = 0;
    DiskLog::DirEnt de[64];
    int n = DiskLog::ListDirEntries(dir, de, 64);
    if (n < 0) return true;    // cannot tell: never replace what may be this install's file
    for (int i = 0; i < n; i++) if (memcmp(de[i].name83, n83, 11) == 0) return true;
    return false;
}

// the root of the KURONO partition and the directories one level down, as skip lines
bool scan_source() {
    if (!ensure_arrays()) return false;
    DiskLog::DirEnt* de = (DiskLog::DirEnt*)PMM::AllocBytes((size_t)MAX_SRC * sizeof(DiskLog::DirEnt));
    if (!de) return false;
    int n = DiskLog::ListDirEntries("", de, MAX_SRC);
    if (n < 0) { PMM::FreeBytes(de, (size_t)MAX_SRC * sizeof(DiskLog::DirEnt)); return false; }
    g_nsrc = 0; g_nskip = 0; g_skip_more = 0;
    for (int i = 0; i < n; i++) {
        char nm[13];
        from83(de[i].name83, nm);
        if (de[i].attr & 0x10) {
            // EFI/ is a backup class of its own: every file under it is listed and
            // copied; a restore only adds the ones that are missing here.
            if (seq(nm, "EFI")) { scan_efi_dir("EFI", 1); continue; }
            // directories (FIRMWARE, ...): never copied; the install medium and the setup
            // write them. listed with their size for the report
            uint64_t sum = 0;
            DiskLog::DirEnt* sub = (DiskLog::DirEnt*)PMM::AllocBytes(64 * sizeof(DiskLog::DirEnt));
            if (sub) {
                char path[16]; scpy(path, nm, sizeof(path));
                int k = DiskLog::ListDirEntries(path, sub, 64);
                for (int j = 0; j < k; j++) {
                    if (sub[j].attr & 0x10) {
                        char p2[32]; scpy(p2, path, sizeof(p2)); sapp(p2, "/", sizeof(p2));
                        char sn[13]; from83(sub[j].name83, sn); sapp(p2, sn, sizeof(p2));
                        DiskLog::DirEnt* s2 = (DiskLog::DirEnt*)PMM::AllocBytes(32 * sizeof(DiskLog::DirEnt));
                        if (s2) {
                            int m = DiskLog::ListDirEntries(p2, s2, 32);
                            for (int q = 0; q < m; q++) if (!(s2[q].attr & 0x10)) sum += s2[q].size;
                            PMM::FreeBytes(s2, 32 * sizeof(DiskLog::DirEnt));
                        }
                    } else sum += sub[j].size;
                }
                PMM::FreeBytes(sub, 64 * sizeof(DiskLog::DirEnt));
            }
            if (g_nskip < MAX_SKIP) {
                SEnt& s = g_skip[g_nskip++];
                scpy(s.name, nm, 12); sapp(s.name, "/", 13);
                s.cls = C_PACK; s.size = sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)sum;
            } else g_skip_more++;
            continue;
        }
        if (g_nsrc >= MAX_SRC) break;
        SrcEnt& s = g_srcl[g_nsrc++];
        scpy(s.name, nm, sizeof(s.name));
        // the real (long) name from the VFAT entry set; CR/LF cannot go into the manifest
        s.real[0] = 0;
        if (de[i].name[0]) {
            int k = 0;
            for (; de[i].name[k] && k < (int)sizeof(s.real) - 1; k++)
                s.real[k] = (de[i].name[k] == '\n' || de[i].name[k] == '\r') ? ' ' : de[i].name[k];
            s.real[k] = 0;
        }
        s.cls = (uint8_t)classify(nm);
        s.size = de[i].size; s.wdate = de[i].wdate; s.wtime = de[i].wtime;
    }
    PMM::FreeBytes(de, (size_t)MAX_SRC * sizeof(DiskLog::DirEnt));
    return true;
}

// counts of the data volume for the "what a backup would hold" page (files only, like the
// root scan).
bool dv_source_cb(const char* path, const Ext4Inode* st, uint8_t kind, void* arg) {
    if (kind != 0) return true;
    Source& s = *(Source*)arg;
    uint64_t sz = ext_size(st);
    uint8_t cls = (uint8_t)classify_data_path(path, 0);
    s.n_files++;
    switch (cls) {
        case C_DATA: s.data_bytes += sz; break;
        case C_CONFIG: case C_BOOT: s.config_bytes += sz; break;
        case C_GUEST: s.guest_bytes += sz; s.guest_files++; break;
        case C_MEDIA: s.media_bytes += sz; break;
        case C_LOGIN: s.login_bytes += sz; break;
        case C_LOG: s.log_bytes += sz; break;
        case C_PACK: s.pack_bytes += sz; s.n_pack++; break;
        default: break;
    }
    return true;
}

void fill_source_totals() {
    Source s; memset(&s, 0, sizeof(s));
    for (int i = 0; i < g_nsrc; i++) {
        const SrcEnt& e = g_srcl[i];
        s.n_files++;
        switch (e.cls) {
            case C_DATA: s.data_bytes += e.size; break;
            case C_CONFIG: case C_BOOT: s.config_bytes += e.size; break;
            case C_EFI: s.config_bytes += e.size; break;
            case C_GUEST: s.guest_bytes += e.size; s.guest_files++; break;
            case C_MEDIA: s.media_bytes += e.size; break;
            case C_LOGIN: s.login_bytes += e.size; break;
            case C_LOG: s.log_bytes += e.size; break;
            case C_PACK: s.pack_bytes += e.size; s.n_pack++; break;
            default: break;
        }
    }
    for (int i = 0; i < g_nskip; i++) { s.pack_bytes += g_skip[i].size; s.n_pack++; }
    if (dv_active()) dv_walk(dv_source_cb, &s);   // device I/O: outside the spinlock
    s.guest_on_partition[0] = DiskLog::GuestIsPartition("ALPINE  IMG");
    s.guest_on_partition[1] = DiskLog::GuestIsPartition("DEBIAN  IMG");
    s.valid = true;
    SpinLockGuard g(g_lock);
    g_src = s;
}

// the sha-256 of a file's logical contents: `trim` stored bytes, then zeros
uint8_t* g_zero = nullptr;
bool ensure_zero() {
    if (!g_zero) { g_zero = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES); if (g_zero) memset(g_zero, 0, BkVol::IOBYTES); }
    return g_zero != nullptr;
}
bool all_zero(const uint8_t* p, uint32_t n) {
    const uint64_t* q = (const uint64_t*)p;
    uint32_t w = n / 8;
    for (uint32_t i = 0; i < w; i++) if (q[i]) return false;
    for (uint32_t i = w * 8; i < n; i++) if (p[i]) return false;
    return true;
}

// the target volume and its guard window, for one job. the window is closed again whatever
// happens
struct Guard {
    bool armed = false;
    void arm(const Target& t, int dev) {
        BlockDevice* bd = BlockDev::Get(dev);
        if (!bd) return;
        int kind = bd->driver[0] == 'n' ? 0 : bd->driver[0] == 'a' ? 1 : 2;
        int id = kind == 0 ? 0 : (int)(intptr_t)bd->ctx;
        NVMe::SetBackupWindow(kind, id, t.start_lba, t.start_lba + t.sectors);
        armed = true;
    }
    ~Guard() { if (armed) NVMe::SetBackupWindow(0, 0, 0, 0); }
};

int dev_index(const char* name) {
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (d && seq(d->name, name)) return i;
    }
    return -1;
}

// a partition may be a backup target only if it is clear of the kurono partition and of
// the installed linux ranges, whatever the scan said
bool target_allowed(const Target& t, char* why, int cap) {
    int dev = dev_index(t.dev_name);
    BlockDevice* bd = dev >= 0 ? BlockDev::Get(dev) : nullptr;
    if (!bd) { scpy(why, "that disk is gone", cap); return false; }
    if (bd->driver[0] == 'n') {
        uint64_t lo = 0, end = 0;
        if (DiskLog::PartitionRange(&lo, &end) && t.start_lba < end && t.start_lba + t.sectors > lo) {
            scpy(why, "that is the KURONO partition itself", cap);
            return false;
        }
        if (NVMe::IsProtected(t.start_lba, t.sectors)) { scpy(why, "an installed Linux lives there", cap); return false; }
    }
    if (t.kind == 2) { scpy(why, t.why[0] ? t.why : "not a usable target", cap); return false; }
    return true;
}

// manifest
const char* next_word(const char* s, char* out, int cap) {
    while (*s == ' ') s++;
    int n = 0;
    while (*s && *s != ' ' && *s != '\n' && n < cap - 1) out[n++] = *s++;
    out[n] = 0;
    return s;
}
uint64_t dec(const char* s) { uint64_t v = 0; for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (uint64_t)(*s - '0'); return v; }
// the rest of a manifest line after a space-separated field (paths may hold spaces)
void rest_of_line(const char* q, char* out, int cap) {
    while (*q == ' ') q++;
    int n = 0;
    while (*q && *q != '\n' && n < cap - 1) out[n++] = *q++;
    out[n] = 0;
}

// a line reader over a backup file on the target: constant memory for large manifests.
struct BkLines {
    BkVol::Vol* v = nullptr;
    BkVol::Rd rd;
    uint64_t size = 0, off = 0;
    uint8_t* buf = nullptr;
    uint32_t bcap = 0, bpos = 0, blen = 0;
    char line[1200];
    int ln = 0;
    bool failed = false;
    bool open(BkVol::Vol* vol, const BkVol::Ent* e) {
        v = vol; size = e->size; off = 0; bpos = bcap = blen = 0; ln = 0; failed = false;
        BkVol::RdOpen(&rd, e);
        bcap = 65536;
        buf = (uint8_t*)PMM::AllocBytes(bcap);
        if (!buf) { failed = true; return false; }
        return true;
    }
    void close() { if (buf) { PMM::FreeBytes(buf, bcap); buf = nullptr; } }
    // 1 = a line (without '\n'), 0 = end of file, -1 = damaged / overlong / no final newline
    int next() {
        if (failed) return -1;
        ln = 0;
        for (;;) {
            if (bpos == blen) {
                if (off >= size) {
                    if (ln == 0) return 0;
                    failed = true; return -1;
                }
                uint32_t n = (uint32_t)((size - off) < bcap ? (size - off) : bcap);
                if (!BkVol::RdAt(v, &rd, off, buf, n)) { failed = true; return -1; }
                off += n; blen = n; bpos = 0;
            }
            char c = (char)buf[bpos++];
            if (c == '\n') { line[ln] = 0; return 1; }
            if (ln >= (int)sizeof(line) - 1) { failed = true; return -1; }
            line[ln++] = c;
        }
    }
};

bool find_manifest_ent(BkVol::Vol* v, uint32_t dir, BkVol::Ent* e) {
    if (BkVol::Find(v, dir, "KBACKUP TXT", e) == 0) return true;
    if (v->exfat && BkVol::FindName(v, dir, "KBACKUP.TXT", e) == 0) return true;
    return false;
}

// streaming manifest writer: every line is hashed as it goes out, check line last. it owns
// its pending-byte buffer because BkVol::WrOpen points every writer at v->io, and the file
// writers run while this one is still open.
struct ManWr {
    BkVol::Vol* v = nullptr;
    BkVol::Wr w;
    uint8_t* own = nullptr;
    bool open_ok = false, failed = false;
    KCrypto::Sha256 sh;
    char line[1200];
    int ln = 0;
    bool open(BkVol::Vol* vol, uint32_t dir, uint64_t expect) {
        v = vol;
        const char* nm = vol->exfat ? "KBACKUP.TXT" : "KBACKUP TXT";
        if (!BkVol::WrOpenName(vol, &w, dir, nm, expect)) return false;
        own = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
        if (!own) { BkVol::WrAbort(&w); return false; }
        w.buf = own;
        open_ok = true; failed = false; ln = 0;
        KCrypto::Sha256Init(&sh);
        return true;
    }
    void free_buf() { if (own) { PMM::FreeBytes(own, BkVol::IOBYTES); own = nullptr; } }
    void putn(const char* s, int n) { for (int i = 0; i < n && ln < (int)sizeof(line) - 2; i++) line[ln++] = s[i]; }
    void put(const char* s) { while (s && *s && ln < (int)sizeof(line) - 2) line[ln++] = *s++; }
    void putu(uint64_t x) { char t[24]; u64s(x, t); put(t); }
    void put_hex(const uint8_t* p, int n) {
        static const char hx[] = "0123456789abcdef";
        for (int i = 0; i < n; i++) { char t[2] = { hx[p[i] >> 4], hx[p[i] & 15] }; putn(t, 2); }
    }
    void endline() {
        line[ln++] = '\n';
        if (!failed) {
            KCrypto::Sha256Update(&sh, line, (uint32_t)ln);
            if (!BkVol::WrAppend(&w, line, (uint32_t)ln)) failed = true;
        }
        ln = 0;
    }
    bool finish_check() {
        if (failed || !open_ok) { abort(); return false; }
        uint8_t h[32]; KCrypto::Sha256Final(&sh, h);
        char hx[65]; hex_of(h, 32, hx);
        char t[80]; int n = 0;
        const char* pre = "check "; for (int i = 0; pre[i]; i++) t[n++] = pre[i];
        for (int i = 0; hx[i]; i++) t[n++] = hx[i];
        t[n++] = '\n'; t[n] = 0;
        bool ok = BkVol::WrAppend(&w, t, (uint32_t)n) && BkVol::WrClose(&w);
        open_ok = false;
        free_buf();
        return ok;
    }
    void abort() { if (open_ok) { BkVol::WrAbort(&w); open_ok = false; free_buf(); } }
};

void manw_header(ManWr* b, const char* created, uint32_t opt, const char* guid, const char* disk) {
    char kid[20]; cur_kernel_id(kid);
    b->put("KBACKUP 1"); b->endline();
    b->put("created "); b->put(created); b->endline();
    b->put("kernel "); b->put(kid); b->endline();
    b->put("partition "); b->put(guid[0] ? guid : "unknown"); b->endline();
    if (disk && disk[0]) { b->put("disk "); b->put(disk); b->endline(); }
    b->put("options "); b->putu(opt); b->endline();
}
void manw_root_line(ManWr* b, const MEnt& m) {
    b->put("file "); b->putu(m.cls); b->put(" "); b->putu(m.size); b->put(" "); b->putu(m.trim);
    b->put(" "); b->putu(m.mtime); b->put(" "); b->put_hex(m.sha, 32); b->put(" "); b->put(m.name);
    // the real long name, when it is not just the 8.3 alias; the rest of the line,
    // so spaces in it are fine. old kernels read the 8.3 word and ignore this.
    if (m.real[0] && !seq(m.real, m.name)) { b->put(" "); b->put(m.real); }
    b->endline();
}
// path <cls> <size> <trim> <mtime> <mode> <uid> <gid> <sha256> <alias83> <path...>
void manw_dv_file_line(ManWr* b, const MEnt& m) {
    b->put("path "); b->putu(m.cls); b->put(" "); b->putu(m.size); b->put(" "); b->putu(m.trim);
    b->put(" "); b->putu(m.mtime); b->put(" "); b->putu(m.mode); b->put(" "); b->putu(m.uid);
    b->put(" "); b->putu(m.gid); b->put(" "); b->put_hex(m.sha, 32); b->put(" "); b->put(m.name);
    b->put(" "); b->put(m.path); b->endline();
}
// dir <cls> <mtime> <mode> <uid> <gid> <path...>
void manw_dv_dir_line(ManWr* b, const MEnt& m) {
    b->put("dir "); b->putu(m.cls); b->put(" "); b->putu(m.mtime); b->put(" "); b->putu(m.mode);
    b->put(" "); b->putu(m.uid); b->put(" "); b->putu(m.gid); b->put(" "); b->put(m.path); b->endline();
}
// link <cls> <mtime> <mode> <uid> <gid> <hex target> <path...>
void manw_dv_link_line(ManWr* b, const MEnt& m) {
    b->put("link "); b->putu(m.cls); b->put(" "); b->putu(m.mtime); b->put(" "); b->putu(m.mode);
    b->put(" "); b->putu(m.uid); b->put(" "); b->putu(m.gid); b->put(" ");
    b->put_hex((const uint8_t*)m.link, slen(m.link)); b->put(" "); b->put(m.path); b->endline();
}

// parse a manifest read from the target into g_man / g_skip and the Insp header, line by
// line (no whole-file buffer). false when it is damaged.
bool parse_manifest_stream(BkVol::Vol* v, uint32_t kdir, bool want_entries, char* why, int cap) {
    BkVol::Ent e;
    if (!find_manifest_ent(v, kdir, &e)) { scpy(why, "the backup has no manifest", cap); return false; }
    if (e.size < 64 || e.size > (1u << 26)) { scpy(why, "the backup has no manifest", cap); return false; }
    BkLines L;
    if (!L.open(v, &e)) { scpy(why, "out of memory", cap); return false; }
    if (want_entries) { man_reset(); g_nmskip = 0; g_mskip_more = 0; }
    g_insp.created[0] = g_insp.kernel[0] = g_insp.partition[0] = 0;
    g_insp.opts = 0;
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    uint8_t want[32]; bool have_want = false, have_ver = false;
    bool ok = true;
    for (;;) {
        int r = L.next();
        if (r < 0) { scpy(why, "a manifest line is damaged or too long", cap); ok = false; break; }
        if (r == 0) break;
        char* line = L.line;
        if (!have_want && sstarts(line, "check ")) {
            if (!unhex(line + 6, want, 32)) { scpy(why, "the manifest check line is damaged", cap); ok = false; break; }
            have_want = true;
            continue;
        }
        if (have_want) { scpy(why, "the manifest has data after its check line", cap); ok = false; break; }
        // hash every line before the check line, newline included
        KCrypto::Sha256Update(&sh, line, (uint32_t)slen(line));
        { char nl = '\n'; KCrypto::Sha256Update(&sh, &nl, 1); }
        if (!have_ver) {
            if (!seq(line, "KBACKUP 1")) { scpy(why, "not a version 1 Kurono backup", cap); ok = false; break; }
            have_ver = true;
            continue;
        }
        char w[40];
        const char* q = next_word(line, w, sizeof(w));
        if (seq(w, "created")) {
            char d[24]; d[0] = 0;
            q = next_word(q, d, sizeof(d)); scpy(g_insp.created, d, sizeof(g_insp.created));
            char t[16]; q = next_word(q, t, sizeof(t));
            if (t[0]) { sapp(g_insp.created, " ", sizeof(g_insp.created)); sapp(g_insp.created, t, sizeof(g_insp.created)); }
        } else if (seq(w, "kernel")) { q = next_word(q, w, sizeof(w)); scpy(g_insp.kernel, w, sizeof(g_insp.kernel)); }
        else if (seq(w, "partition")) { q = next_word(q, w, sizeof(w)); scpy(g_insp.partition, w, sizeof(g_insp.partition)); }
        else if (seq(w, "options")) { q = next_word(q, w, sizeof(w)); g_insp.opts = (uint32_t)dec(w); }
        else if (seq(w, "file") && want_entries) {
            char c[8], sz[16], tr[16], mt[16], hx[80], nm[20];
            q = next_word(q, c, sizeof(c)); q = next_word(q, sz, sizeof(sz)); q = next_word(q, tr, sizeof(tr));
            q = next_word(q, mt, sizeof(mt)); q = next_word(q, hx, sizeof(hx)); q = next_word(q, nm, sizeof(nm));
            char n83[11];
            if (g_nman >= MAN_CHUNK * MAN_MAX_CHUNKS || slen(hx) != 64 || !to83(nm, n83)) { scpy(why, "a file line of the manifest is damaged", cap); ok = false; break; }
            MEnt* mp = man_add();
            if (!mp) { scpy(why, "out of memory", cap); ok = false; break; }
            MEnt& m = *mp;
            m.type = MT_ROOT;
            scpy(m.name, nm, sizeof(m.name));
            scpy(m.real, nm, sizeof(m.real));
            // a real long name follows the 8.3 word to the end of the line (it may hold
            // spaces). a version 1 manifest has nothing there.
            if (*q) {
                rest_of_line(q, m.real, sizeof(m.real));
                if (!m.real[0]) scpy(m.real, nm, sizeof(m.real));
            }
            (void)c;
            m.cls = (uint8_t)(sstarts(m.real, "EFI/") ? (uint8_t)C_EFI : (uint8_t)classify(nm));   // never the manifest's own word: a foreign manifest cannot make a log or a pack file data
            m.size = (uint32_t)dec(sz); m.trim = (uint32_t)dec(tr); m.mtime = (uint32_t)dec(mt);
            if (!unhex(hx, m.sha, 32) || m.trim > m.size) { scpy(why, "a file line of the manifest is damaged", cap); ok = false; break; }
        } else if (seq(w, "path") && want_entries) {
            char c[8], sz[16], tr[16], mt[16], md[8], ui[8], gi[8], hx[80], al[20];
            q = next_word(q, c, sizeof(c)); q = next_word(q, sz, sizeof(sz)); q = next_word(q, tr, sizeof(tr));
            q = next_word(q, mt, sizeof(mt)); q = next_word(q, md, sizeof(md)); q = next_word(q, ui, sizeof(ui));
            q = next_word(q, gi, sizeof(gi)); q = next_word(q, hx, sizeof(hx)); q = next_word(q, al, sizeof(al));
            char a83[11]; char pth[256];
            rest_of_line(q, pth, sizeof(pth));
            if (g_nman >= MAN_CHUNK * MAN_MAX_CHUNKS || slen(hx) != 64 || !to83(al, a83) || !path_safe(pth)) {
                scpy(why, "a path line of the manifest is damaged", cap); ok = false; break;
            }
            MEnt* mp = man_add();
            if (!mp) { scpy(why, "out of memory", cap); ok = false; break; }
            MEnt& m = *mp;
            m.type = MT_FILE;
            scpy(m.name, al, sizeof(m.name));
            scpy(m.path, pth, sizeof(m.path));
            m.cls = (uint8_t)classify_data_path(m.path, 0);   // never the manifest's own word
            m.size = (uint32_t)dec(sz); m.trim = (uint32_t)dec(tr); m.mtime = (uint32_t)dec(mt);
            m.mode = (uint16_t)dec(md); m.uid = (uint16_t)dec(ui); m.gid = (uint16_t)dec(gi);
            if (!unhex(hx, m.sha, 32) || m.trim > m.size) { scpy(why, "a path line of the manifest is damaged", cap); ok = false; break; }
        } else if (seq(w, "dir") && want_entries) {
            char c[8], mt[16], md[8], ui[8], gi[8];
            q = next_word(q, c, sizeof(c)); q = next_word(q, mt, sizeof(mt)); q = next_word(q, md, sizeof(md));
            q = next_word(q, ui, sizeof(ui)); q = next_word(q, gi, sizeof(gi));
            char pth[256]; rest_of_line(q, pth, sizeof(pth));
            if (g_nman >= MAN_CHUNK * MAN_MAX_CHUNKS || !path_safe(pth)) {
                scpy(why, "a dir line of the manifest is damaged", cap); ok = false; break;
            }
            MEnt* mp = man_add();
            if (!mp) { scpy(why, "out of memory", cap); ok = false; break; }
            MEnt& m = *mp;
            m.type = MT_DIR; m.state = 1;
            scpy(m.path, pth, sizeof(m.path));
            m.cls = (uint8_t)classify_data_path(m.path, 1);
            m.mtime = (uint32_t)dec(mt); m.mode = (uint16_t)dec(md);
            m.uid = (uint16_t)dec(ui); m.gid = (uint16_t)dec(gi);
        } else if (seq(w, "link") && want_entries) {
            char c[8], mt[16], md[8], ui[8], gi[8], hx[560];
            q = next_word(q, c, sizeof(c)); q = next_word(q, mt, sizeof(mt)); q = next_word(q, md, sizeof(md));
            q = next_word(q, ui, sizeof(ui)); q = next_word(q, gi, sizeof(gi)); q = next_word(q, hx, sizeof(hx));
            char pth[256]; rest_of_line(q, pth, sizeof(pth));
            int hl = slen(hx);
            bool hex_ok = (hl >= 0) && ((hl & 1) == 0) && (hl / 2 < 256);
            char tgt[256]; tgt[0] = 0;
            if (hex_ok) hex_ok = unhex(hx, (uint8_t*)tgt, hl / 2);
            if (hex_ok) tgt[hl / 2] = 0;
            if (g_nman >= MAN_CHUNK * MAN_MAX_CHUNKS || !path_safe(pth) || !hex_ok) {
                scpy(why, "a link line of the manifest is damaged", cap); ok = false; break;
            }
            MEnt* mp = man_add();
            if (!mp) { scpy(why, "out of memory", cap); ok = false; break; }
            MEnt& m = *mp;
            m.type = MT_LINK; m.state = 1;
            scpy(m.path, pth, sizeof(m.path));
            scpy(m.link, tgt, sizeof(m.link));
            m.cls = (uint8_t)classify_data_path(m.path, 2);
            m.mtime = (uint32_t)dec(mt); m.mode = (uint16_t)dec(md);
            m.uid = (uint16_t)dec(ui); m.gid = (uint16_t)dec(gi);
        } else if (seq(w, "skip") && want_entries) {
            char c[8], sz[16], nm[256];
            q = next_word(q, c, sizeof(c)); q = next_word(q, sz, sizeof(sz));
            rest_of_line(q, nm, sizeof(nm));
            if (g_nmskip < MAX_SKIP) {
                SEnt& s = g_mskip[g_nmskip++];
                scpy(s.name, nm, sizeof(s.name)); s.cls = (uint8_t)dec(c); s.size = (uint32_t)dec(sz);
            }
        } else if (seq(w, "skipmore") && want_entries) { q = next_word(q, w, sizeof(w)); g_mskip_more = (uint32_t)dec(w); }
    }
    L.close();
    if (ok && !have_ver) { scpy(why, "not a version 1 Kurono backup", cap); ok = false; }
    if (ok && !have_want) { scpy(why, "the manifest has no check line", cap); ok = false; }
    if (ok) {
        uint8_t got[32]; KCrypto::Sha256Final(&sh, got);
        if (!KCrypto::Equal(want, got, 32)) {
            scpy(why, "the manifest does not match its own hash (it was edited or damaged)", cap);
            ok = false;
        }
    }
    return ok;
}

// the target list
bool read_manifest_head(BkVol::Vol* v, uint32_t kdir, char* when, int cap, uint64_t* bytes,
                        uint32_t* files = nullptr) {
    BkVol::Ent e;
    if (!find_manifest_ent(v, kdir, &e) || e.size < 64) return false;
    BkLines L;
    if (!L.open(v, &e)) return false;
    when[0] = 0;
    for (;;) {
        int r = L.next();
        if (r <= 0) break;
        char w[40];
        const char* q = next_word(L.line, w, sizeof(w));
        if (seq(w, "created")) {
            char d[24], t[16];
            q = next_word(q, d, sizeof(d)); q = next_word(q, t, sizeof(t));
            scpy(when, d, cap); sapp(when, " ", cap); sapp(when, t, cap);
        } else if (seq(w, "total")) {
            char a[24], b[24];
            q = next_word(q, a, sizeof(a)); if (bytes) *bytes = dec(a);
            q = next_word(q, b, sizeof(b)); if (files) *files = (uint32_t)dec(b);
        }
    }
    bool ok = !L.failed;
    L.close();
    return ok;
}

void guess_fs(const InstallerPartitionInfo* pi, char* out) {
    switch (pi->fs_type) {
        case INST_FS_FAT32: scpy(out, "fat32", 8); break;
        case INST_FS_EXT4: scpy(out, "ext4", 8); break;
        default: scpy(out, "other", 8); break;
    }
}

}  // namespace

bool ScanTargets() {
    Installer::Rescan();
    Target tmp[MAX_TARGETS];
    int n = 0;
    uint64_t klo = 0, kend = 0;
    bool have_k = DiskLog::PartitionRange(&klo, &kend);
    for (int i = 0; i < Installer::GetPartitionCount() && n < MAX_TARGETS; i++) {
        InstallerPartitionInfo* pi = Installer::GetPartition(i);
        if (!pi || !pi->present) continue;
        InstallerDiskInfo* di = Installer::GetDisk(pi->disk_index);
        if (!di) continue;
        int dev = dev_index(di->name);
        BlockDevice* bd = dev >= 0 ? BlockDev::Get(dev) : nullptr;
        if (!bd) continue;
        Target& t = tmp[n];
        memset(&t, 0, sizeof(t));
        t.dev = dev;
        scpy(t.dev_name, di->name, sizeof(t.dev_name));
        scpy(t.model, di->model, sizeof(t.model));
        scpy(t.label, pi->label, sizeof(t.label));
        guess_fs(pi, t.fs);
        {   // the entry number in its own table is the digits the installer put at the end of the name
            int k = slen(pi->name), mul = 1, v = 0;
            while (k > 0 && pi->name[k - 1] >= '0' && pi->name[k - 1] <= '9') { v += (pi->name[k - 1] - '0') * mul; mul *= 10; k--; }
            t.part_no = v ? v : pi->part_index + 1;
        }
        t.start_lba = pi->start_lba; t.sectors = pi->sector_count;
        t.ssz = di->sector_size ? di->sector_size : 512;
        t.size_bytes = pi->size_bytes ? pi->size_bytes : t.sectors * t.ssz;
        t.removable = bd->removable || bd->driver[0] == 'u';
        bool is_kurono = have_k && bd->driver[0] == 'n' && t.start_lba < kend && t.start_lba + t.sectors > klo;
        if (is_kurono) continue;    // the source itself is never offered
        //  none of Kurono's own: the data partition holds the files being backed up, and was offered
        //  for erasing
        if (seq(pi->label, "KURONO") || seq(pi->label, "KURONO-DATA") || seq(pi->label, "KURONO-LINUX") || seq(pi->label, "KRECOVERY")) continue;
        // a real system partition: the gpt type is EFI System (or mbr 0xEF). the scan's own esp flag
        // also fires on any fat32 volume that looks bootable, which a backup stick is not
        static const uint8_t ESP_GUID[16] = { 0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B };
        bool real_esp = pi->scheme == INST_SCHEME_GPT ? memcmp(pi->type_guid, ESP_GUID, 16) == 0 : pi->mbr_type == 0xEF;
        if (real_esp || seq(pi->label, "KRECOVERY") || seq(pi->label, "KURONO-LINUX")) {
            t.kind = 2; scpy(t.why, "A system partition; Kurono does not store backups there", sizeof(t.why));
        } else if (bd->driver[0] == 'n' && NVMe::IsProtected(t.start_lba, t.sectors)) {
            t.kind = 2; scpy(t.why, "An installed Linux lives here", sizeof(t.why));
        } else if (t.size_bytes < (256ull << 20)) {
            t.kind = 2; scpy(t.why, "Too small for a backup", sizeof(t.why));
        } else if (pi->fs_type == INST_FS_FAT32 && BkVol::IsFat32Partition(dev, t.start_lba, nullptr)) {
            t.kind = 0;
            BkVol::Vol v; const char* why = "";
            if (BkVol::Open(&v, dev, t.start_lba, t.sectors, false, &why)) {
                BkVol::FreeSpace(&v, &t.free_bytes, nullptr);
                if (!t.label[0]) { for (int k = 10; k >= 0 && v.label[k] == ' '; k--) v.label[k] = 0; scpy(t.label, v.label, sizeof(t.label)); }
                BkVol::Ent kb;
                if (BkVol::Find(&v, v.root, "KBACKUP    ", &kb) == 0 && (kb.attr & 0x10))
                    t.has_backup = read_manifest_head(&v, kb.first, t.backup_when, sizeof(t.backup_when), &t.backup_bytes);
                BkVol::Close(&v);
            } else { t.kind = 2; scpy(t.why, why, sizeof(t.why)); }
        } else if (BkVol::IsExfatPartition(dev, t.start_lba, t.sectors, nullptr)) {
            // an existing exFAT partition (most big USB sticks) is used as it is
            t.kind = 0;
            scpy(t.fs, "exfat", sizeof(t.fs));
            BkVol::Vol v; const char* why = "";
            if (BkVol::Open(&v, dev, t.start_lba, t.sectors, false, &why)) {
                BkVol::FreeSpace(&v, &t.free_bytes, nullptr);
                BkVol::Ent kb;
                if (BkVol::Find(&v, v.root, "KBACKUP    ", &kb) == 0 && (kb.attr & 0x10))
                    t.has_backup = read_manifest_head(&v, kb.first, t.backup_when, sizeof(t.backup_when), &t.backup_bytes);
                BkVol::Close(&v);
            } else { t.kind = 2; scpy(t.why, why, sizeof(t.why)); }
        } else {
            t.kind = 1;
            scpy(t.why, "Not FAT32. Kurono can erase it and make it FAT32", sizeof(t.why));
        }
        n++;
    }
    SpinLockGuard g(g_lock);
    for (int i = 0; i < n; i++) g_tg[i] = tmp[i];
    g_ntg = n;
    return true;
}

int Targets(Target* out, int max) {
    SpinLockGuard g(g_lock);
    int n = g_ntg < max ? g_ntg : max;
    for (int i = 0; i < n; i++) out[i] = g_tg[i];
    return n;
}

void GetSource(Source* out) { SpinLockGuard g(g_lock); *out = g_src; }

namespace {

// the entry for a manifest file on the target: FAT32 keeps 8.3 names, an exFAT
// target stores the real (long) name.
int find_ment(BkVol::Vol* v, uint32_t dir, const MEnt& m, BkVol::Ent* e) {
    if (m.type == MT_FILE) {
        if (v->exfat) return BkVol::FindName(v, dir, m.name, e);
        char n83[12]; to83(m.name, n83); n83[11] = 0;
        return BkVol::Find(v, dir, n83, e);
    }
    if (v->exfat) return BkVol::FindName(v, dir, (m.cls == C_EFI || !m.real[0]) ? m.name : m.real, e);
    char n83[12]; to83(m.name, n83); n83[11] = 0;
    return BkVol::Find(v, dir, n83, e);
}

// scratch buffer for reading a file back off the target; NOT v->io, which the manifest
// writer uses as its pending-byte buffer while a backup is being streamed.
uint8_t* vhash_buf() {
    static uint8_t* b = nullptr;
    if (!b) b = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    return b;
}

// per-file verification for a backup job (no progress side effects): 1 ok, 2 hash differs,
// 3 missing, 4 size differs.
int verify_ment_quiet(BkVol::Vol* v, uint32_t kdir, const MEnt* m) {
    BkVol::Ent e;
    if (find_ment(v, kdir, *m, &e) != 0) return 3;
    if (e.size != m->trim) return 4;
    uint8_t* vb = vhash_buf();
    if (!vb) return 3;
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    BkVol::Rd r; BkVol::RdOpen(&r, &e);
    for (uint64_t off = 0; off < m->trim; ) {
        uint32_t n = m->trim - off < BkVol::IOBYTES ? (uint32_t)(m->trim - off) : BkVol::IOBYTES;
        if (!BkVol::RdAt(v, &r, off, vb, n)) return 3;
        KCrypto::Sha256Update(&sh, vb, n);
        off += n;
        if (cancelled()) return 0;
    }
    for (uint64_t off = m->trim; off < m->size; ) {
        uint32_t n = m->size - off < BkVol::IOBYTES ? (uint32_t)(m->size - off) : BkVol::IOBYTES;
        KCrypto::Sha256Update(&sh, g_zero, n);
        off += n;
        if (cancelled()) return 0;
        yield_a_bit();
    }
    uint8_t h[32]; KCrypto::Sha256Final(&sh, h);
    return KCrypto::Equal(h, m->sha, 32) ? 1 : 2;
}

// verify one backup file on the target against its manifest entry
void verify_file(BkVol::Vol* v, uint32_t kdir, MEnt* m) {
    BkVol::Ent e;
    if (find_ment(v, kdir, *m, &e) != 0) { m->state = 3; return; }
    if (e.size != m->trim) { m->state = 4; return; }
    uint8_t* vb = vhash_buf();
    if (!vb) { m->state = 3; return; }
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    BkVol::Rd r; BkVol::RdOpen(&r, &e);
    for (uint64_t off = 0; off < m->trim; ) {
        uint32_t n = m->trim - off < BkVol::IOBYTES ? (uint32_t)(m->trim - off) : BkVol::IOBYTES;
        if (!BkVol::RdAt(v, &r, off, vb, n)) { m->state = 3; return; }
        KCrypto::Sha256Update(&sh, vb, n);
        off += n;
        g_prog_done += n;
        st_bytes(g_prog_done, g_prog_total, 0, 100);
        if (cancelled()) return;
    }
    for (uint64_t off = m->trim; off < m->size; ) {
        uint32_t n = m->size - off < BkVol::IOBYTES ? (uint32_t)(m->size - off) : BkVol::IOBYTES;
        KCrypto::Sha256Update(&sh, g_zero, n);
        off += n;
        if (cancelled()) return;
        yield_a_bit();
    }
    uint8_t h[32]; KCrypto::Sha256Final(&sh, h);
    m->state = KCrypto::Equal(h, m->sha, 32) ? 1 : 2;
}

// the backup job
struct KfsHold {
    bool on = false;
    void take() { PersistStore::SaveTree(); PersistStore::HoldSaves(true); on = true; }
    ~KfsHold() { if (on) PersistStore::HoldSaves(false); }
};

bool copy_one(BkVol::Vol* v, uint32_t kdir, const SrcEnt& s, MEnt* m, uint64_t* done, uint64_t total, char* why, int cap) {
    char n83[12];
    to83(s.name, n83); n83[11] = 0;
    BkVol::Wr w;
    bool opened;
    if (v->exfat) {
        const char* store = (s.cls != C_EFI && m->real[0]) ? m->real : s.name;
        opened = BkVol::WrOpenName(v, &w, kdir, store, s.size);
    } else {
        bool longname = m->cls != C_EFI && m->real[0] && !seq(m->real, s.name);
        opened = longname ? BkVol::WrOpenLong(v, &w, kdir, n83, m->real) : BkVol::WrOpen(v, &w, kdir, n83);
    }
    if (!opened) { scpy(why, "could not create the file on the target", cap); return false; }
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    if (s.cls == C_EFI) {
        // an EFI file is small and read whole: DiskLog reads below the root by path
        uint32_t fsz = s.size ? s.size : 1;
        uint8_t* b = (uint8_t*)PMM::AllocBytes(fsz);
        if (!b) { BkVol::WrAbort(&w); scpy(why, "out of memory", cap); return false; }
        uint32_t got = 0;
        int rr;
        { Relax r; rr = DiskLog::ReadPathFile(s.real, b, fsz, &got); }
        bool ok = rr == 0 && got == s.size;
        if (!ok) scpy(why, "reading an EFI file from the KURONO partition failed", cap);
        if (ok) { KCrypto::Sha256Update(&sh, b, got); m->trim = got; }
        if (ok && got) ok = BkVol::WrAppend(&w, b, got);
        if (!ok) scpy(why, "writing an EFI file to the target failed", cap);
        PMM::FreeBytes(b, fsz);
        if (!ok) { BkVol::WrAbort(&w); return false; }
        if (!BkVol::WrClose(&w)) { scpy(why, "closing an EFI file on the target failed", cap); return false; }
        KCrypto::Sha256Final(&sh, m->sha);
        *done += s.size;
        st_bytes(*done, total, 2, 80);
        return true;
    }
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) { BkVol::WrAbort(&w); scpy(why, "out of memory", cap); return false; }
    uint64_t pending_zero = 0;
    bool ok = true;
    for (uint64_t pos = 0; pos < s.size && ok; ) {
        uint32_t n = s.size - pos < BkVol::IOBYTES ? (uint32_t)(s.size - pos) : BkVol::IOBYTES;
        int64_t got;
        { Relax r; got = DiskLog::ReadRootFileAt(n83, pos, buf, n); }
        if (got != (int64_t)n) { scpy(why, "reading the file from the KURONO partition failed", cap); ok = false; break; }
        KCrypto::Sha256Update(&sh, buf, n);
        if (all_zero(buf, n)) pending_zero += n;
        else {
            while (pending_zero && ok) {
                uint32_t zn = pending_zero < BkVol::IOBYTES ? (uint32_t)pending_zero : BkVol::IOBYTES;
                ok = BkVol::WrAppend(&w, g_zero, zn);
                pending_zero -= zn;
            }
            if (ok) ok = BkVol::WrAppend(&w, buf, n);
            if (!ok) scpy(why, "writing to the target failed (is it full?). The old backup was left alone", cap);
        }
        pos += n;
        *done += n;
        st_bytes(*done, total, 2, 80);
        if (cancelled()) { ok = false; scpy(why, "cancelled", cap); }
        yield_a_bit();
    }
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    if (!ok) { BkVol::WrAbort(&w); return false; }
    m->trim = (uint32_t)w.size;
    if (!BkVol::WrClose(&w)) { scpy(why, "closing the file on the target failed", cap); return false; }
    KCrypto::Sha256Final(&sh, m->sha);
    return true;
}

// stream one data-volume file into the backup folder under its alias and hash it. the
// content is not held in RAM; the file is stored untrimmed so an exFAT target can reserve
// its contiguous run.
bool copy_dv_file(BkVol::Vol* v, uint32_t kdir, const char* path, const Ext4Inode* st,
                  uint32_t alias_id, MEnt* m, uint64_t* done, uint64_t total, char* why, int cap) {
    uint64_t sz = ext_size(st);
    memset(m, 0, sizeof(*m));
    m->type = MT_FILE;
    dv_alias(alias_id, m->name);
    scpy(m->path, path, sizeof(m->path));
    m->cls = (uint8_t)classify_data_path(path, 0);
    m->size = sz; m->trim = sz;
    m->mtime = st->i_mtime;
    m->mode = (uint16_t)(st->i_mode & 07777);
    m->uid = st->i_uid; m->gid = st->i_gid;
    BkVol::Wr w;
    bool opened;
    if (v->exfat) opened = BkVol::WrOpenName(v, &w, kdir, m->name, sz);
    else {
        char n83[12]; to83(m->name, n83); n83[11] = 0;
        opened = BkVol::WrOpen(v, &w, kdir, n83);
    }
    if (!opened) {
        scpy(why, "could not create a data volume file on the target", cap);
        return false;
    }
    int fd = dv_open(path, 1);
    if (fd < 0) { BkVol::WrAbort(&w); scpy(why, "could not open a file of the data volume for reading", cap); return false; }
    uint32_t gen = dv_gen(fd);
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) { dv_close(fd); BkVol::WrAbort(&w); scpy(why, "out of memory", cap); return false; }
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    bool ok = true;
    for (uint64_t pos = 0; pos < sz && ok; ) {
        uint32_t n = (uint32_t)((sz - pos) < BkVol::IOBYTES ? (sz - pos) : BkVol::IOBYTES);
        int r = dv_pread(fd, pos, buf, n, gen);
        if (r != (int)n) { scpy(why, "reading a file of the data volume failed", cap); ok = false; break; }
        KCrypto::Sha256Update(&sh, buf, n);
        if (!BkVol::WrAppend(&w, buf, n)) { scpy(why, "writing to the target failed (is it full?). The old backup was left alone", cap); ok = false; break; }
        pos += n; *done += n;
        st_bytes(*done, total, 2, 80);
        if (cancelled()) { scpy(why, "cancelled", cap); ok = false; break; }
        yield_a_bit();
    }
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    dv_close(fd);
    if (!ok) { BkVol::WrAbort(&w); return false; }
    m->trim = w.size;
    if (!BkVol::WrClose(&w)) { scpy(why, "closing a data volume file on the target failed", cap); return false; }
    KCrypto::Sha256Final(&sh, m->sha);
    int vr = verify_ment_quiet(v, kdir, m);
    if (vr != 1) {
        scpy(why, vr == 2 ? "the copy on the target did not match: " : "a copied data volume file is missing from the target: ", cap);
        sapp(why, m->path, cap);
        return false;
    }
    return true;
}

struct DvPre { uint32_t opt; uint64_t bytes; uint32_t files, entries; uint64_t man_est; };
bool dv_pre_cb(const char* path, const Ext4Inode* st, uint8_t kind, void* arg) {
    DvPre* p = (DvPre*)arg;
    uint8_t cls = (uint8_t)classify_data_path(path, kind);
    if (!wanted_in_backup(cls, p->opt)) return true;
    p->entries++;
    if (kind == 0) { p->bytes += ext_size(st); p->files++; p->man_est += (uint64_t)slen(path) + 400; }
    else if (kind == 2) p->man_est += (uint64_t)slen(path) + 600;   // hex target up to 510 chars
    else p->man_est += (uint64_t)slen(path) + 200;
    return true;
}

struct DvBackup {
    BkVol::Vol* v; uint32_t kdir; uint32_t opt; uint32_t alias;
    uint64_t* done; uint64_t total;
    uint32_t nfiles; char* why; int cap;
    ManWr* mw;
};
bool dv_backup_cb(const char* path, const Ext4Inode* st, uint8_t kind, void* arg) {
    DvBackup* b = (DvBackup*)arg;
    if (cancelled()) { scpy(b->why, "cancelled", b->cap); return false; }
    uint8_t cls = (uint8_t)classify_data_path(path, kind);
    if (!wanted_in_backup(cls, b->opt)) {
        if (g_nskip < MAX_SKIP) {
            SEnt& k = g_skip[g_nskip++];
            scpy(k.name, path, sizeof(k.name)); k.cls = cls; k.size = (uint32_t)ext_size(st);
        } else g_skip_more++;
        return true;
    }
    char lab[72]; scpy(lab, "Copying ", sizeof(lab)); sapp(lab, path, sizeof(lab));
    st_label(lab);
    MEnt m; memset(&m, 0, sizeof(m));
    m.type = kind == 1 ? MT_DIR : kind == 2 ? MT_LINK : MT_FILE;
    scpy(m.path, path, sizeof(m.path));
    m.cls = cls;
    m.mtime = st->i_mtime;
    m.mode = (uint16_t)(st->i_mode & 07777);
    m.uid = st->i_uid; m.gid = st->i_gid;
    if (kind == 1) {
        manw_dv_dir_line(b->mw, m);
        b->nfiles++;
        { SpinLockGuard g(g_lock); g_st.files_done = b->nfiles; }
        return true;
    }
    if (kind == 2) {
        int r = dv_read_link(path, m.link, sizeof(m.link));
        if (r < 0) {
            log("data volume: readlink failed: ", path);
            scpy(b->why, "could not read link ", b->cap); sapp(b->why, path, b->cap);
            return false;
        }
        m.link[r] = 0;
        manw_dv_link_line(b->mw, m);
        b->nfiles++;
        { SpinLockGuard g(g_lock); g_st.files_done = b->nfiles; }
        return true;
    }
    if (!copy_dv_file(b->v, b->kdir, path, st, b->alias++, &m, b->done, b->total, b->why, b->cap)) return false;
    manw_dv_file_line(b->mw, m);
    b->nfiles++;
    { SpinLockGuard g(g_lock); g_st.files_done = b->nfiles; }
    return true;
}

void now_text(char* out, int cap) {
    RTC::Date d; RTC::Time t;
    out[0] = 0;
    if (!RTC::ReadDateTime(d, t)) { scpy(out, "unknown", cap); return; }
    auto two = [&](uint32_t v) { if (v < 10) sapp(out, "0", cap); sapp_u(out, v, cap); };
    sapp_u(out, d.year, cap); sapp(out, "-", cap); two(d.mon); sapp(out, "-", cap); two(d.dom);
    sapp(out, " ", cap); two(t.h); sapp(out, ":", cap); two(t.m); sapp(out, ":", cap); two(t.s);
}

// a folder named like ours is ours only when it holds a manifest, or is absent or empty
bool ours_or_absent(BkVol::Vol* v, const char* n83) {
    BkVol::Ent e;
    int r = BkVol::Find(v, v->root, n83, &e);
    if (r == 1) return true;
    if (r != 0 || !(e.attr & 0x10)) return false;
    BkVol::Ent m, kids[2];
    if (BkVol::Find(v, e.first, "KBACKUP TXT", &m) == 0) return true;
    return BkVol::List(v, e.first, kids, 2) == 0;
}

bool job_backup(int ti, uint32_t opt, char* why, int cap) {
    Target t;
    { SpinLockGuard g(g_lock); if (ti < 0 || ti >= g_ntg) { scpy(why, "no such target", cap); return false; } t = g_tg[ti]; }
    if (!ensure_arrays() || !ensure_zero()) { scpy(why, "out of memory", cap); return false; }
    // the list the user chose from may be old (a stick pulled and another put in): read the disks
    // again and require the very same partition, before anything is written
    ScanTargets();
    {
        SpinLockGuard g(g_lock);
        const Target& n = ti < g_ntg ? g_tg[ti] : g_tg[0];
        bool same = ti < g_ntg && seq(n.dev_name, t.dev_name) && n.part_no == t.part_no && n.start_lba == t.start_lba &&
                    n.sectors == t.sectors && n.kind == t.kind && seq(n.fs, t.fs);
        if (!same) { scpy(why, "The disks changed since they were listed. Look again and choose the target again", cap); return false; }
        t = n;
    }
    if (!target_allowed(t, why, cap)) return false;
    int dev = dev_index(t.dev_name);
    RecoverInterrupted();
    g_insp.valid = false;       // this job reuses the arrays an open backup's plan reads
    st_label("Reading this install");
    if (!scan_source()) { scpy(why, "could not read the KURONO partition", cap); return false; }
    dv_sync();
    DvPre dp; memset(&dp, 0, sizeof(dp)); dp.opt = opt;
    if (dv_active() && !dv_walk(dv_pre_cb, &dp)) { scpy(why, "could not read the data volume", cap); return false; }
    fill_source_totals();

    Guard guard;
    guard.arm(t, dev);
    if (t.kind == 1) {
        if (!(opt & F_FORMAT)) { scpy(why, "the target must be erased first (not confirmed)", cap); return false; }
        st_label("Making the target FAT32");
        const char* fw = "";
        if (!BkVol::Format(dev, t.start_lba, t.sectors, "KBACKUP", &fw)) { scpy(why, fw, cap); return false; }
        log("formatted ", t.dev_name, " as FAT32");
    }
    BkVol::Vol v; const char* ow = "";
    if (!BkVol::Open(&v, dev, t.start_lba, t.sectors, true, &ow)) { scpy(why, ow, cap); return false; }
    struct Closer { BkVol::Vol* v; ~Closer() { BkVol::Close(v); } } closer{ &v };

    // what goes in, and whether it fits
    man_reset();
    uint64_t total = 0;
    int ncopy = 0;
    uint64_t firm = 0;   // bytes that are stored as they are: kfs and guest disks shrink (their zero tails are not stored)
    for (int i = 0; i < g_nsrc; i++) {
        const SrcEnt& s = g_srcl[i];
        if (!wanted_in_backup(s.cls, opt)) continue;
        total += s.size; ncopy++;
        if (s.cls != C_GUEST && !seq(s.name, "KURONO.KFS")) firm += s.size;
    }
    total += dp.bytes; ncopy += (int)dp.files; firm += dp.bytes;   // data volume files are stored as they are
    uint64_t freeb = 0, run = 0;
    BkVol::FreeSpace(&v, &freeb, &run);
    BkVol::Ent kb; bool old_there = BkVol::Find(&v, v.root, "KBACKUP    ", &kb) == 0;
    uint64_t old_bytes = 0; uint32_t old_files = 0; bool old_meta = false;
    if (old_there) {
        char owhen[24];
        old_meta = read_manifest_head(&v, kb.first, owhen, sizeof(owhen), &old_bytes, &old_files);
    }
    uint64_t man_expect = dp.man_est + 1024 + (uint64_t)(g_nsrc + 8) * 80;
    uint64_t need = firm + (uint64_t)(ncopy + 8) * v.clus + (2u << 20) +
                    ((man_expect + v.clus - 1) / v.clus + 4) * v.clus;   // a lower bound: the rest is known only once it is read
    if (old_there && freeb < need && (opt & F_REPLACE_OLD)) {
        st_label("Removing the old backup");
        // the old one goes first: the user asked for it because the stick holds only one
        if (BkVol::Remove(&v, v.root, "KBACKUP    ") < 0) { scpy(why, "could not remove the old backup", cap); return false; }
        BkVol::FreeSpace(&v, &freeb, &run);
        old_there = false; old_meta = false;
    }
    if (freeb < need) {
        char a[24], b[24];
        size_text(need, a, sizeof(a)); size_text(freeb, b, sizeof(b));
        scpy(why, "The backup needs at least ", cap); sapp(why, a, cap); sapp(why, " and the target has ", cap); sapp(why, b, cap);
        sapp(why, " free. Turn off guest disks or media, or remove the old backup", cap);
        return false;
    }
    // the new backup is built under KBNEW and swapped in last. KBNEW and KBOLD are ours only when
    // they hold a manifest (or nothing): a folder of the user's with that name is never removed
    if (!ours_or_absent(&v, "KBNEW      ") || !ours_or_absent(&v, "KBOLD      ") || !ours_or_absent(&v, "KBACKUP    ")) {
        scpy(why, "A folder named KBNEW, KBOLD or KBACKUP that is not a Kurono backup is in the way on the target", cap);
        return false;
    }
    BkVol::Remove(&v, v.root, "KBNEW      ");
    uint32_t kdir = 0;
    if (BkVol::MkDir(&v, v.root, "KBNEW      ", &kdir) != 0) { scpy(why, "could not make the backup folder", cap); return false; }
    struct Cleanup { BkVol::Vol* v; bool keep; ~Cleanup() { if (!keep) BkVol::Remove(v, v->root, "KBNEW      "); } } cleanup{ &v, false };

    uint64_t done = 0;
    uint32_t nfiles = 0;
    char guid[40]; guid[0] = 0;
    DiskLog::KuronoPartitionGuid(guid, sizeof(guid));
    char created[24]; now_text(created, sizeof(created));
    ManWr mw;
    if (!mw.open(&v, kdir, v.exfat ? man_expect : 0)) { scpy(why, "writing the manifest failed", cap); return false; }
    struct ManClose { ManWr* w; ~ManClose() { w->abort(); } } manclose{ &mw };
    manw_header(&mw, created, opt, guid, t.model);
    for (int i = 0; i < g_nsrc; i++) {
        const SrcEnt& s = g_srcl[i];
        if (!wanted_in_backup(s.cls, opt)) continue;
        if (g_nman >= MAN_CHUNK * MAN_MAX_CHUNKS) { scpy(why, "too many files for one backup", cap); return false; }
        char lab[72]; scpy(lab, "Copying ", sizeof(lab)); sapp(lab, s.name, sizeof(lab));
        st_label(lab);
        MEnt m; memset(&m, 0, sizeof(m));
        m.type = MT_ROOT;
        scpy(m.name, s.name, sizeof(m.name)); m.cls = s.cls; m.size = s.size; m.mtime = fat_mtime(s.wdate, s.wtime);
        scpy(m.real, s.real, sizeof(m.real));
        // the persistent store is saved once, then held still while its file is copied (and only then)
        KfsHold hold;
        if (seq(s.name, "KURONO.KFS")) { st_label("Saving your files"); hold.take(); st_label(lab); }
        if (!copy_one(&v, kdir, s, &m, &done, total, why, cap)) return false;
        int vr = verify_ment_quiet(&v, kdir, &m);
        if (vr != 1) {
            scpy(why, "the copy on the target did not match: ", cap); sapp(why, m.name, cap); sapp(why, ". The old backup was left alone", cap);
            return false;
        }
        manw_root_line(&mw, m);
        nfiles++;
        { SpinLockGuard g(g_lock); g_st.files_done = nfiles; }
    }
    // the files that were left out are listed, so a restore can say what the backup does not have
    for (int i = 0; i < g_nsrc; i++) {
        const SrcEnt& s = g_srcl[i];
        if (wanted_in_backup(s.cls, opt)) continue;
        if (g_nskip < MAX_SKIP) {
            SEnt& k = g_skip[g_nskip++];
            scpy(k.name, s.name, sizeof(k.name)); k.cls = s.cls; k.size = s.size;
        } else g_skip_more++;
    }
    // the data volume: one streaming walk copies every wanted file, directory and symlink
    if (dv_active()) {
        st_label("Copying the data volume");
        DvBackup db; memset(&db, 0, sizeof(db));
        db.v = &v; db.kdir = kdir; db.opt = opt; db.alias = 0; db.done = &done; db.total = total;
        db.nfiles = nfiles; db.why = why; db.cap = cap; db.mw = &mw;
        if (!dv_walk(dv_backup_cb, &db)) {
            if (!why[0]) {
                scpy(why, "could not read the data volume", cap);
                if (g_dv_err[0]) { sapp(why, ": ", cap); sapp(why, g_dv_err, cap); }
            }
            return false;
        }
        nfiles = db.nfiles;
    }
    if (mw.failed) { scpy(why, "writing the manifest failed", cap); return false; }
    // never replace a complete backup with a shorter one unless the user said so
    if (old_there && old_meta && (nfiles < old_files || done < old_bytes) && !(opt & F_REPLACE_SHORTER)) {
        scpy(why, "the new backup is smaller than the old one (", cap); sapp_u(why, nfiles, cap);
        sapp(why, " files instead of ", cap); sapp_u(why, old_files, cap);
        sapp(why, "). Turn on Replace the old backup with a smaller one", cap);
        return false;
    }

    // the manifest: skip lines, total, then the hash over everything above
    st_label("Writing the manifest");
    for (int i = 0; i < g_nskip; i++) {
        mw.put("skip "); mw.putu(g_skip[i].cls); mw.put(" "); mw.putu(g_skip[i].size); mw.put(" "); mw.put(g_skip[i].name); mw.endline();
    }
    if (g_skip_more) { mw.put("skipmore "); mw.putu(g_skip_more); mw.endline(); }
    mw.put("total "); mw.putu(done); mw.put(" "); mw.putu(nfiles); mw.endline();
    if (mw.failed || !mw.finish_check()) { scpy(why, "writing the manifest failed", cap); return false; }
    if (cancelled()) { scpy(why, "cancelled", cap); return false; }

    // swap: the old folder goes only now. the new copy is pushed out of the drive's cache first
    st_label("Finishing");
    BlockDev::Flush(dev);
    BkVol::Remove(&v, v.root, "KBOLD      ");
    if (old_there && BkVol::Rename(&v, v.root, "KBACKUP    ", "KBOLD      ") != 0) { scpy(why, "could not move the old backup aside", cap); return false; }
    if (BkVol::Rename(&v, v.root, "KBNEW      ", "KBACKUP    ") != 0) {
        if (old_there) BkVol::Rename(&v, v.root, "KBOLD      ", "KBACKUP    ");
        scpy(why, "could not put the new backup in place", cap);
        return false;
    }
    cleanup.keep = true;
    BkVol::Remove(&v, v.root, "KBOLD      ");
    char a[24]; size_text(done, a, sizeof(a));
    scpy(why, "Backed up ", cap); sapp_u(why, nfiles, cap); sapp(why, " files, ", cap); sapp(why, a, cap);
    log(why);
    return true;
}

// inspecting a backup: manifest, hashes, and a look at this install
uint64_t hash_local(const char* n83, uint32_t size, uint8_t out[32]) {
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) return 0;
    uint64_t pos = 0;
    for (; pos < size; ) {
        uint32_t n = size - pos < BkVol::IOBYTES ? (uint32_t)(size - pos) : BkVol::IOBYTES;
        int64_t got;
        { Relax r; got = DiskLog::ReadRootFileAt(n83, pos, buf, n); }
        if (got != (int64_t)n) break;
        KCrypto::Sha256Update(&sh, buf, n);
        pos += n;
        if (cancelled()) break;
        yield_a_bit();
    }
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    KCrypto::Sha256Final(&sh, out);
    return pos;
}

void scan_local() {
    DiskLog::DirEnt* de = (DiskLog::DirEnt*)PMM::AllocBytes((size_t)MAX_SRC * sizeof(DiskLog::DirEnt));
    g_nloc = 0;
    if (!de) return;
    int n = DiskLog::ListDirEntries("", de, MAX_SRC);
    for (int i = 0; i < n && g_nloc < MAX_SRC; i++) {
        if (de[i].attr & 0x10) continue;
        LEnt& l = g_loc[g_nloc++];
        from83(de[i].name83, l.name);
        l.size = de[i].size; l.mtime = fat_mtime(de[i].wdate, de[i].wtime);
    }
    PMM::FreeBytes(de, (size_t)MAX_SRC * sizeof(DiskLog::DirEnt));
}
LEnt* find_local(const char* name) {
    for (int i = 0; i < g_nloc; i++) if (seq(g_loc[i].name, name)) return &g_loc[i];
    return nullptr;
}

void compare_local(MEnt* m) {
    LEnt* l = find_local(m->name);
    if (!l) { m->lstate = 0; return; }
    bool same = false;
    if (l->size == m->size && (m->size <= (1u << 20) || l->mtime == m->mtime)) {
        // same size and (small, or same date): the bytes decide
        uint8_t h[32]; char n83[12]; to83(m->name, n83); n83[11] = 0;
        if (m->size == 0) same = true;
        else if (hash_local(n83, l->size, h) == l->size) same = KCrypto::Equal(h, m->sha, 32);
    }
    m->lstate = same ? 1 : 2;
    if (!same && l->mtime > m->mtime) m->lstate |= 4;
}

// hash a file of the data volume (inspect/compare). returns bytes hashed.
uint64_t dv_hash_file(const char* path, uint64_t size, uint8_t out[32]) {
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    int fd = dv_open(path, 1);
    if (fd < 0) return 0;
    uint32_t gen = dv_gen(fd);
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) { dv_close(fd); return 0; }
    uint64_t pos = 0;
    for (; pos < size; ) {
        uint32_t n = (uint32_t)((size - pos) < BkVol::IOBYTES ? (size - pos) : BkVol::IOBYTES);
        int r = dv_pread(fd, pos, buf, n, gen);
        if (r != (int)n) break;
        KCrypto::Sha256Update(&sh, buf, n);
        pos += n;
        if (cancelled()) break;
        yield_a_bit();
    }
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    dv_close(fd);
    KCrypto::Sha256Final(&sh, out);
    return pos;
}

// a manifest entry of the data volume against the mounted volume.
void compare_dv(MEnt* m) {
    if (!dv_active()) { m->lstate = 0; return; }
    Ext4Inode st;
    if (dv_stat(m->path, &st) != 0) { m->lstate = 0; return; }
    uint16_t fmt = st.i_mode & EXT4_S_IFMT;
    bool meta = ((st.i_mode & 07777) == (m->mode & 07777)) && st.i_uid == m->uid && st.i_gid == m->gid;
    if (m->type == MT_DIR) {
        // a directory's mtime moves when children are added; compare mode and owner.
        m->lstate = (fmt == EXT4_S_IFDIR && meta) ? 1 : 2;
        return;
    }
    bool mt = (uint32_t)st.i_mtime == m->mtime;
    if (m->type == MT_LINK) {
        if (fmt != EXT4_S_IFLNK) { m->lstate = 2; return; }
        char tgt[256]; int r = dv_read_link(m->path, tgt, sizeof(tgt));
        bool same = r >= 0 && seq(tgt, m->link) && meta && mt;
        m->lstate = same ? 1 : 2;
        if (!same && st.i_mtime > m->mtime) m->lstate |= 4;
        return;
    }
    if (fmt != EXT4_S_IFREG) { m->lstate = 2; return; }
    uint64_t sz = ext_size(&st);
    bool content = false;
    if (sz == m->size && (m->size <= (1u << 20) || st.i_mtime == m->mtime)) {
        uint8_t h[32];
        if (m->size == 0) content = true;
        else if (dv_hash_file(m->path, m->size, h) == m->size) content = KCrypto::Equal(h, m->sha, 32);
    }
    bool same = content && meta && mt;
    m->lstate = same ? 1 : 2;
    if (!same && st.i_mtime > m->mtime) m->lstate |= 4;
}

bool job_inspect(int ti, char* why, int cap) {
    Target t;
    { SpinLockGuard g(g_lock); if (ti < 0 || ti >= g_ntg) { scpy(why, "no such target", cap); return false; } t = g_tg[ti]; }
    if (!ensure_arrays() || !ensure_zero()) { scpy(why, "out of memory", cap); return false; }
    g_insp.valid = false;
    int dev = dev_index(t.dev_name);
    if (dev < 0) { scpy(why, "that disk is gone", cap); return false; }
    if (t.kind != 0) { scpy(why, "that partition is not FAT32, so it holds no backup", cap); return false; }
    BkVol::Vol v; const char* ow = "";
    if (!BkVol::Open(&v, dev, t.start_lba, t.sectors, false, &ow)) { scpy(why, ow, cap); return false; }
    struct Closer { BkVol::Vol* v; ~Closer() { BkVol::Close(v); } } closer{ &v };
    st_label("Reading the manifest");
    BkVol::Ent kb;
    if (BkVol::Find(&v, v.root, "KBACKUP    ", &kb) != 0 || !(kb.attr & 0x10)) { scpy(why, "there is no Kurono backup on this partition", cap); return false; }
    char pw[120]; pw[0] = 0;
    bool pok = parse_manifest_stream(&v, kb.first, true, pw, sizeof(pw));
    if (!pok) { scpy(why, pw, cap); return false; }

    g_insp.dv_allowed = dv_boot_uses_ext4();
    g_insp.dv_here = g_insp.dv_allowed && dv_active();
    g_insp.dv_free_bytes = g_insp.dv_here ? dv_free_bytes() : 0;
    g_insp.n_dv = 0;
    for (int i = 0; i < g_nman; i++) { const MEnt* mp = man_at(i); if (mp && mp->type != MT_ROOT) g_insp.n_dv++; }
    g_prog_done = 0; g_prog_total = 0;
    for (int i = 0; i < g_nman; i++) { const MEnt* mp = man_at(i); if (mp && (mp->type == MT_ROOT || mp->type == MT_FILE)) g_prog_total += mp->trim; }
    if (!g_prog_total) g_prog_total = 1;
    for (int i = 0; i < g_nman && !cancelled(); i++) {
        MEnt* mp = man_at(i);
        if (!mp) continue;
        if (mp->type == MT_ROOT || mp->type == MT_FILE) {
            char lab[72]; scpy(lab, "Checking ", sizeof(lab));
            sapp(lab, mp->type == MT_FILE ? mp->path : mp->name, sizeof(lab));
            st_label(lab);
            verify_file(&v, kb.first, mp);
        }
        { SpinLockGuard g(g_lock); g_st.pct = (int)(70ull * g_prog_done / g_prog_total); g_st.done = g_prog_done; g_st.total = g_prog_total; g_st.files_done = (uint32_t)i + 1; }
    }
    if (cancelled()) { scpy(why, "cancelled", cap); return false; }
    // a look at this install: which files are here, which differ, how much room there is
    st_label("Comparing with this install");
    scan_local();
    for (int i = 0; i < g_nman && !cancelled(); i++) {
        MEnt* mp = man_at(i);
        if (mp && mp->state == 1) {
            if (mp->type == MT_ROOT) compare_local(mp);
            else if (g_insp.dv_allowed) compare_dv(mp);
        }
        { SpinLockGuard g(g_lock); g_st.pct = 70 + (int)(30ull * (i + 1) / (g_nman ? g_nman : 1)); }
    }
    DiskLog::RootSpace(&g_insp.free_bytes, &g_insp.longest_run);
    DiskLog::KuronoPartitionGuid(g_insp.local_guid, sizeof(g_insp.local_guid));
    // this install's own list of files, for the "missing here" line; before the plan may be read
    // (the manifest's skip list is in the same arrays, so it is parsed again after)
    scan_source();
    g_insp.t = t;
    g_insp.manifest_ok = true;
    g_insp.valid = true;
    int nok = 0, nbad = 0;
    for (int i = 0; i < g_nman; i++) { const MEnt* mp = man_at(i); if (mp && mp->state == 1) nok++; else nbad++; }
    scpy(why, "Backup of ", cap); sapp(why, g_insp.created, cap); sapp(why, ": ", cap);
    sapp_u(why, (uint64_t)nok, cap); sapp(why, " files good", cap);
    if (nbad) { sapp(why, ", ", cap); sapp_u(why, (uint64_t)nbad, cap); sapp(why, " damaged", cap); }
    log(why);
    return true;
}

// what a restore does with each file
enum Act : uint8_t {
    A_NEW = 0, A_REPLACE, A_KEEP_SAME, A_KEEP_CURRENT, A_KEEP_NEWER, A_OFF, A_REFUSED, A_PART, A_LIVE, A_BUSY
};

Act decide(const MEnt& m, uint32_t opt) {
    if (m.state != 1) return A_REFUSED;
    if (m.type != MT_ROOT && !g_insp.dv_allowed) return A_OFF;   // boot does not use the data volume
    if (m.cls == C_LIVE || m.cls == C_PACK) return A_LIVE;
    switch (m.cls) {
        case C_GUEST: if (!(opt & F_GUESTS)) return A_OFF; break;
        case C_MEDIA: if (!(opt & F_MEDIA)) return A_OFF; break;
        case C_LOGIN: if (!(opt & F_LOGINS)) return A_OFF; break;
        case C_LOG:   if (!(opt & F_LOGS)) return A_OFF; break;
        default: break;
    }
    if (m.type != MT_ROOT) {
        // data volume entries: the directory is made when missing and left alone when it
        // exists; files and symlinks follow the same backup-wins / keep-newer rules.
        bool here = (m.lstate & 3) != 0;
        if (m.cls == C_LOG && here) return A_KEEP_CURRENT;
        if (m.type == MT_DIR) {
            if (!here) return A_NEW;
            return ((m.lstate & 3) == 1) ? A_KEEP_SAME : A_REPLACE;   // mode/owner differ
        }
        if (!here) return A_NEW;
        if ((m.lstate & 3) == 1) return A_KEEP_SAME;
        if ((opt & F_KEEP_NEWER) && (m.lstate & 4)) return A_KEEP_NEWER;
        return A_REPLACE;
    }
    if (m.cls == C_EFI) {
        // this install wins: only an entry that is missing comes back
        if (m.size == 0) return A_OFF;      // WritePathFile cannot make an empty file
        return local_path_exists(m.real) ? A_KEEP_CURRENT : A_NEW;
    }
    bool here = (m.lstate & 3) != 0;
    if (m.cls == C_GUEST) {
        int d = distro_of(m.name);
        bool partition = false;
        if (d == 0) partition = DiskLog::GuestIsPartition("ALPINE  IMG");
        if (d == 1) partition = DiskLog::GuestIsPartition("DEBIAN  IMG");
        // LXSETUP.CFG names the partition: it stays while any guest lives on one
        if (d < 0) partition = DiskLog::GuestIsPartition("ALPINE  IMG") || DiskLog::GuestIsPartition("DEBIAN  IMG");
        if (partition && !(opt & F_GUEST_OVER_PART)) return A_PART;
    }
    if (m.cls == C_LOG && here) return A_KEEP_CURRENT;       // a log here is the log of this install
    if (m.cls == C_BOOT && here && !(opt & F_CONFIG_ALL)) return A_KEEP_CURRENT;
    if (!here) return A_NEW;
    if ((m.lstate & 3) == 1) return A_KEEP_SAME;
    if ((opt & F_KEEP_NEWER) && (m.lstate & 4)) return A_KEEP_NEWER;
    return A_REPLACE;
}

// the order files are written in: small and important first, the big guest disks last, so a
// stop in the middle leaves the most useful part done
int order_key(const MEnt& m) {
    if (m.type == MT_DIR) return -1;
    switch (m.cls) {
        case C_CONFIG: case C_BOOT: return 0;
        case C_EFI: return 0;
        case C_LOGIN: return 1;
        case C_DATA: return (m.type == MT_ROOT && seq(m.name, "KURONO.KFS")) ? 3 : 2;
        case C_LOG: return 2;
        case C_MEDIA: return 4;
        case C_GUEST: return (m.size < (1u << 20) || ext_is(m.name, "BIN") || ext_is(m.name, "OLD") || ext_is(m.name, "CFG")) ? 5 : 6;
        default: return 7;
    }
}
// the name to show and log for a manifest entry: the data volume path, the EFI path, else
// the file name
const char* ment_name(const MEnt& m) {
    if (m.type != MT_ROOT) return m.path;
    return (m.cls == C_EFI && m.real[0]) ? m.real : m.name;
}

int sorted_actions(uint32_t opt, int* out, int max) {
    int n = 0;
    for (int i = 0; i < g_nman && n < max; i++) {
        const MEnt* mp = man_at(i);
        if (!mp) continue;
        Act a = decide(*mp, opt);
        if (a == A_NEW || a == A_REPLACE) out[n++] = i;
    }
    // insertion sort: (key, size)
    for (int i = 1; i < n; i++) {
        int x = out[i], j = i - 1;
        while (j >= 0) {
            int kx = order_key(*man_at(x)), kj = order_key(*man_at(out[j]));
            if (kj < kx || (kj == kx && man_at(out[j])->size <= man_at(x)->size)) break;
            out[j + 1] = out[j]; j--;
        }
        out[j + 1] = x;
    }
    return n;
}

}  // namespace

void GetPlan(uint32_t opt, Plan* p) {
    memset(p, 0, sizeof(*p));
    if (!g_insp.valid) return;
    {   // a scan or a backup rewrites the file arrays the plan reads: no plan while one runs
        SpinLockGuard g(g_lock);
        if (g_st.running && (g_st.op == OP_SCAN || g_st.op == OP_BACKUP)) return;
    }
    p->valid = true;
    p->manifest_ok = g_insp.manifest_ok;
    scpy(p->created, g_insp.created, sizeof(p->created));
    scpy(p->kernel, g_insp.kernel, sizeof(p->kernel));
    scpy(p->partition, g_insp.partition, sizeof(p->partition));
    char cur[20]; cur_kernel_id(cur);
    p->same_kernel = seq(cur, g_insp.kernel);
    p->same_partition = g_insp.local_guid[0] && seq(g_insp.local_guid, g_insp.partition);
    p->n_files = (uint32_t)g_nman;
    p->free_bytes = g_insp.free_bytes;
    p->can_restore = true;
    auto line = [&](int sev, const char* a, const char* b = nullptr, const char* c = nullptr, const char* d = nullptr) {
        if (p->n_lines >= PLAN_LINES) return;
        PlanLine& L = p->lines[p->n_lines++];
        L.sev = (uint8_t)sev;
        scpy(L.text, a, sizeof(L.text));
        if (b) sapp(L.text, b, sizeof(L.text));
        if (c) sapp(L.text, c, sizeof(L.text));
        if (d) sapp(L.text, d, sizeof(L.text));
    };
    char sz[24], sz2[24];
    uint32_t newer_names = 0;
    char newer_first[64]; newer_first[0] = 0;
    char part_first[40]; part_first[0] = 0;
    uint32_t n_part = 0, n_off_guest = 0;
    for (int i = 0; i < g_nman; i++) {
        const MEnt* mp = man_at(i);
        if (!mp) continue;
        const MEnt& m = *mp;
        if (m.state == 1) p->n_ok++; else p->n_bad++;
        if (m.cls == C_GUEST) { p->has_guests = true; p->guest_bytes += m.size; }
        if (m.cls == C_MEDIA) { p->has_media = true; p->media_bytes += m.size; }
        if (m.cls == C_LOGIN) p->has_logins = true;
        if (m.cls == C_LOG) p->has_logs = true;
        Act a = decide(m, opt);
        switch (a) {
            case A_NEW: p->n_new++; p->write_bytes += m.size; break;
            case A_REPLACE: p->n_replace++; p->write_bytes += m.size; break;
            case A_KEEP_SAME: case A_KEEP_CURRENT: case A_KEEP_NEWER: p->n_keep++; break;
            case A_REFUSED: p->n_refused++; break;
            case A_PART: n_part++; if (!part_first[0]) scpy(part_first, ment_name(m), sizeof(part_first)); break;
            case A_OFF: if (m.cls == C_GUEST) n_off_guest++; break;
            default: break;
        }
        if ((m.lstate & 4) && (a == A_REPLACE || a == A_KEEP_NEWER)) {
            p->n_newer_local++;
            if (!newer_first[0]) scpy(newer_first, ment_name(m), sizeof(newer_first));
        }
    }
    (void)newer_names;
    // header
    size_text(p->write_bytes, sz, sizeof(sz));
    line(0, "Backup made ", p->created[0] ? p->created : "at an unknown time");
    if (!p->same_kernel) line(1, "Made by another Kurono build (", p->kernel, "). The programs on this install stay as they are");
    if (!p->same_partition) line(1, "Made on a different KURONO partition. Your files and settings are brought over");
    if (g_insp.n_dv) {
        char t[24]; t[0] = 0; sapp_u(t, (uint64_t)g_insp.n_dv, sizeof(t));
        if (!g_insp.dv_allowed) {
            line(1, "The backup holds ", t, " files and folders of the data volume; they are left out");
            line(1, "the data volume is not in use on this boot; its files can be restored once it is");
        } else if (g_insp.dv_here) line(0, "Includes ", t, " files and folders of the data volume");
        else line(1, "The backup holds ", t, " files and folders of the data volume; it is not mounted here");
    }
    for (int i = 0, shown = 0; i < g_nman; i++) {
        const MEnt* mp = man_at(i);
        if (!mp) continue;
        const MEnt& m = *mp;
        if (m.state == 1 || shown >= 5) continue;
        shown++;
        const char* why = m.state == 2 ? "damaged in the backup (its hash differs)" : m.state == 3 ? "missing from the backup" : "the wrong size in the backup";
        line(2, ment_name(m), ": ", why, ". It is not restored");
    }
    if (p->n_bad > 5) { char t[24]; t[0] = 0; sapp_u(t, p->n_bad - 5, sizeof(t)); line(2, t, " more damaged files are not restored either"); }
    line(0, "Files in the backup replace files with the same name. Files that are only here stay.");
    // actions
    {
        char a[16], b[16], c[16];
        a[0] = b[0] = c[0] = 0; sapp_u(a, p->n_replace, sizeof(a)); sapp_u(b, p->n_new, sizeof(b)); sapp_u(c, p->n_keep, sizeof(c));
        line(0, "Replaces ", a, " files here, adds ", b);
        sapp(p->lines[p->n_lines - 1].text, " that are missing, leaves ", sizeof(p->lines[0].text));
        sapp(p->lines[p->n_lines - 1].text, c, sizeof(p->lines[0].text));
        sapp(p->lines[p->n_lines - 1].text, " as they are. Writes ", sizeof(p->lines[0].text));
        sapp(p->lines[p->n_lines - 1].text, sz, sizeof(p->lines[0].text));
    }
    // the largest replacements, by name
    for (int i = 0, shown = 0; i < g_nman && shown < 3; i++) {
        const MEnt* mp = man_at(i);
        if (!mp) continue;
        const MEnt& m = *mp;
        if (decide(m, opt) != A_REPLACE || m.size < (4u << 20)) continue;
        shown++;
        size_text(m.size, sz2, sizeof(sz2));
        line(0, ment_name(m), " here is replaced by the backup's copy (", sz2, ")");
    }
    if (p->n_newer_local) {
        char t[16]; t[0] = 0; sapp_u(t, p->n_newer_local, sizeof(t));
        if (opt & F_KEEP_NEWER) line(1, t, " files are newer here than in the backup (", newer_first, "...). They stay");
        else line(2, t, " files are newer here than in the backup (", newer_first, "...). The backup's copy wins");
    }
    if (n_part) line(1, "Linux lives on its own partition here, so the backup's disk (", part_first, "...) is not restored");
    if (p->has_guests && !(opt & F_GUESTS) && n_off_guest) {
        size_text(p->guest_bytes, sz2, sizeof(sz2));
        line(0, "Guest disks (", sz2, ") are left out");
    }
    // room: the KURONO partition and the data volume have separate budgets
    {
        size_t osz = sizeof(int) * (size_t)(g_nman ? g_nman : 1);
        int* order = (int*)PMM::AllocBytes(osz);
        if (order) {
            int n = sorted_actions(opt, order, g_nman);
            uint64_t freeb = g_insp.free_bytes;
            uint64_t worst = 0; const char* worst_name = nullptr;
            uint64_t cl = DiskLog::ClusterBytes() ? DiskLog::ClusterBytes() : 4096;
            uint64_t dv_cl = dv_block_size(), dv_need = 0;
            int n_root = 0;
            for (int k = 0; k < n; k++) {
                const MEnt& m = *man_at(order[k]);
                if (m.type != MT_ROOT) {
                    if (m.type == MT_FILE) dv_need += (m.size + dv_cl - 1) / dv_cl * dv_cl;
                    continue;
                }
                n_root++;
                uint64_t need = ((uint64_t)m.size + cl - 1) / cl * cl;
                LEnt* lc = find_local(m.name);
                if ((opt & F_INPLACE) && lc && (m.lstate & 3) && lc->size == m.size && !seq(m.name, "KURONO.KFS")) need = 0;   // written over the old copy
                if (need > freeb) { if (need - freeb > worst) { worst = need - freeb; worst_name = ment_name(m); } freeb = 0; }
                else freeb -= need;
                LEnt* l = find_local(m.name);
                if (l && (m.lstate & 3) && need) freeb += ((uint64_t)l->size + cl - 1) / cl * cl;   // the old copy goes after its swap
            }
            p->short_bytes = worst;
            if (worst) {
                size_text(worst, sz, sizeof(sz));
                line(3, worst_name, " does not fit: ", "the partition is short by ", sz);
                if (opt & F_GUESTS) line(3, "Turn off guest disks to restore without them, or free some space and look again");
                else line(3, "Free some space on the KURONO partition and look again");
                p->can_restore = false;
            }
            if (dv_need && g_insp.dv_here && dv_need > g_insp.dv_free_bytes) {
                uint64_t shortb = dv_need - g_insp.dv_free_bytes;
                size_text(shortb, sz, sizeof(sz));
                line(3, "The data volume is short by ", sz, ". Free some space there and look again");
                p->short_bytes = shortb > p->short_bytes ? shortb : p->short_bytes;
                p->can_restore = false;
            }
            if (n_root && !worst) {
                // a file needs one run of free clusters as big as itself; the old copy is only freed after
                size_text(g_insp.longest_run, sz, sizeof(sz));
                uint64_t biggest = 0; const char* bn = nullptr;
                for (int k = 0; k < n; k++) {
                    const MEnt& m = *man_at(order[k]);
                    if (m.type != MT_ROOT) continue;
                    if (m.size > biggest) { biggest = m.size; bn = m.name; }
                }
                LEnt* bl = bn ? find_local(bn) : nullptr;
                bool bn_inplace = (opt & F_INPLACE) && bl && bl->size == biggest && !seq(bn, "KURONO.KFS");
                if (biggest > g_insp.longest_run && !bn_inplace) {
                    if (opt & F_INPLACE) line(1, bn, " needs more contiguous room than there is (largest free run ", sz, "); it is written over the old copy");
                    else { line(3, bn, " needs one unbroken run of free space and the largest is only ", sz); p->can_restore = false; }
                }
            }
            PMM::FreeBytes(order, osz);
        }
    }
    if (p->has_logins && (opt & F_LOGINS)) line(1, "The backup holds saved logins (Claude / OpenCode). They are restored");
    // the paths the backup did not hold, so the plan says what is not coming back
    {
        uint32_t nskip = 0, shown = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < g_nmskip; i++) {
                const SEnt& s = g_mskip[i];
                if (s.cls == C_PACK || slen(s.name) == 0 || s.name[slen(s.name) - 1] == '/') continue;
                bool datapath = s.name[0] == '/';
                if ((pass == 0) != datapath) continue;   // the data volume paths first
                nskip++;
                if (shown < 3) { line(1, "Not in the backup: ", s.name); shown++; }
            }
        }
        nskip += g_mskip_more;
        if (nskip > shown) {
            char t[16]; t[0] = 0; sapp_u(t, (uint64_t)(nskip - shown), sizeof(t));
            line(1, t, " more files were left out of the backup");
        }
    }
    // pack files the backup lists that this install lacks
    {
        uint32_t miss = 0; char first[16]; first[0] = 0;
        for (int i = 0; i < g_nmskip; i++) {
            if (g_mskip[i].cls != C_PACK || slen(g_mskip[i].name) == 0 || g_mskip[i].name[slen(g_mskip[i].name) - 1] == '/') continue;
            bool here = false;
            for (int k = 0; k < g_nsrc && !here; k++) if (seq(g_srcl[k].name, g_mskip[i].name)) here = true;
            if (!here) { miss++; if (!first[0]) scpy(first, g_mskip[i].name, sizeof(first)); }
        }
        p->n_pack_missing = miss;
        if (miss) { char t[16]; t[0] = 0; sapp_u(t, miss, sizeof(t)); line(1, t, " program files (", first, "...) are missing here and are not in the backup. They come back from the install medium or a reinstall"); }
    }
    if (p->n_bad && p->n_ok == 0) { line(3, "Nothing in this backup passed its check"); p->can_restore = false; }
    if (p->n_new + p->n_replace == 0 && p->can_restore) line(0, "There is nothing to restore with these choices");
    bool kfs = false, guests = false;
    for (int i = 0; i < g_nman; i++) {
        const MEnt* mp = man_at(i);
        if (!mp) continue;
        Act a = decide(*mp, opt);
        if ((a == A_NEW || a == A_REPLACE) && mp->type == MT_ROOT && seq(mp->name, "KURONO.KFS")) kfs = true;
        if ((a == A_NEW || a == A_REPLACE) && mp->cls == C_GUEST) guests = true;
    }
    if (kfs) {
        line(1, "Your files come back after a restart. Until then this session's changes are not saved");
        if (g_insp.dv_here) line(1, "The restored KURONO.KFS is migrated into the data volume on the next start");
    }
    if (guests) line(1, "Linux must be stopped while its disk is restored");
    for (int i = 0; i < p->n_lines; i++) if (p->lines[i].sev >= 3) p->blocked = true;
    if (!p->n_new && !p->n_replace) p->can_restore = false;
}

namespace {

// the restore job
void tmp_names(int idx, char tmp[12], char old[12]) {
    char d[6];
    d[4] = (char)('0' + idx % 10); d[3] = (char)('0' + idx / 10 % 10); d[2] = (char)('0' + idx / 100 % 10);
    d[1] = (char)('0' + idx / 1000 % 10); d[0] = (char)('0' + idx / 10000 % 10); d[5] = 0;
    memcpy(tmp, "KBR", 3); memcpy(tmp + 3, d, 5); memcpy(tmp + 8, "~RS", 3); tmp[11] = 0;
    memcpy(old, "KBO", 3); memcpy(old + 3, d, 5); memcpy(old + 8, "~OL", 3); old[11] = 0;
}
const char JNL83[12] = { 'K','B','R','E','S','T','O','R','J','N','L', 0 };

bool jnl_write(int idx, const char* n83) {
    char t[64]; int n = 0;
    const char* h = "KBRESTORE 1\n";
    for (int i = 0; h[i]; i++) t[n++] = h[i];
    char d[6]; d[4] = (char)('0' + idx % 10); d[3] = (char)('0' + idx / 10 % 10); d[2] = (char)('0' + idx / 100 % 10);
    d[1] = (char)('0' + idx / 1000 % 10); d[0] = (char)('0' + idx / 10000 % 10);
    for (int i = 0; i < 5; i++) t[n++] = d[i];
    t[n++] = ' ';
    for (int i = 0; i < 11; i++) t[n++] = n83[i];
    t[n++] = '\n';
    return DiskLog::WriteRootFileReplace(JNL83, t, (uint32_t)n) == 0;
}

bool verify_written(const char* tmp83, const MEnt& m, uint64_t* done, uint64_t total, int lo, int hi) {
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) return false;
    bool ok = true;
    for (uint64_t pos = 0; pos < m.size && ok; ) {
        uint32_t n = m.size - pos < BkVol::IOBYTES ? (uint32_t)(m.size - pos) : BkVol::IOBYTES;
        int64_t got;
        { Relax r; got = DiskLog::ReadRootFileAt(tmp83, pos, buf, n); }
        if (got != (int64_t)n) { ok = false; break; }
        KCrypto::Sha256Update(&sh, buf, n);
        pos += n; *done += n;
        st_bytes(*done, total, lo, hi);
        if (cancelled()) { ok = false; break; }
        yield_a_bit();
    }
    uint8_t h[32]; KCrypto::Sha256Final(&sh, h);
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    return ok && KCrypto::Equal(h, m.sha, 32);
}

bool write_from_backup(BkVol::Vol* v, uint32_t kdir, const MEnt& m, const char* dst83, uint64_t* done, uint64_t total, int lo, int hi, char* why, int cap) {
    BkVol::Ent e;
    if (find_ment(v, kdir, m, &e) != 0) { scpy(why, "the file vanished from the backup", cap); return false; }
    BkVol::Rd r; BkVol::RdOpen(&r, &e);
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) { scpy(why, "out of memory", cap); return false; }
    bool ok = true;
    for (uint64_t pos = 0; pos < m.size && ok; ) {
        uint32_t n = m.size - pos < BkVol::IOBYTES ? (uint32_t)(m.size - pos) : BkVol::IOBYTES;
        if (pos < m.trim) {
            uint32_t rn = m.trim - pos < n ? (uint32_t)(m.trim - pos) : n;
            if (!BkVol::RdAt(v, &r, pos, buf, rn)) { scpy(why, "reading the backup failed", cap); ok = false; break; }
            if (rn < n) memset(buf + rn, 0, n - rn);
        } else memset(buf, 0, n);
        int rc;
        { Relax rl; rc = DiskLog::WriteRootFileAt(dst83, pos, buf, n); }
        if (rc != 0) { scpy(why, "writing to the KURONO partition failed", cap); ok = false; break; }
        pos += n; *done += n;
        st_bytes(*done, total, lo, hi);
        if (cancelled()) { scpy(why, "cancelled", cap); ok = false; }
        yield_a_bit();
    }
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    return ok;
}

// helpers for the data volume restore. <dir>/.kbrt<8 hex>.
void dv_tmp_path(const char* path, int idx, char* out, int cap) {
    int sl = -1;
    for (int i = 0; path[i]; i++) if (path[i] == '/') sl = i;
    int pl = sl <= 0 ? 1 : sl;
    static const char hx[] = "0123456789abcdef";
    int o = 0;
    for (int i = 0; i < pl && o < cap - 1; i++) out[o++] = path[i];
    if (pl > 1 && o < cap - 1) out[o++] = '/';
    char nm[16]; int n = 0;
    nm[n++] = '.'; nm[n++] = 'k'; nm[n++] = 'b'; nm[n++] = 'r'; nm[n++] = 't';
    for (int i = 7; i >= 0 && n < 15; i--) nm[n++] = hx[((uint32_t)idx >> (i * 4)) & 15];
    for (int i = 0; i < n && o < cap - 1; i++) out[o++] = nm[i];
    out[o] = 0;
}

// write one file of the backup into the data volume at `dst` (created fresh).
bool write_backup_to_dv(BkVol::Vol* v, uint32_t kdir, const MEnt& m, const char* dst,
                        uint64_t* done, uint64_t total, int lo, int hi, char* why, int cap) {
    BkVol::Ent e;
    if (find_ment(v, kdir, m, &e) != 0) { scpy(why, "the file vanished from the backup", cap); return false; }
    BkVol::Rd r; BkVol::RdOpen(&r, &e);
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) { scpy(why, "out of memory", cap); return false; }
    uint16_t mode = (uint16_t)(m.mode ? m.mode : (m.type == MT_DIR ? 0755 : 0644));
    int rc = dv_create(dst, mode);
    if (rc == -17) { dv_unlink(dst); rc = dv_create(dst, mode); }
    if (rc != 0) { PMM::FreeBytes(buf, BkVol::IOBYTES); scpy(why, "could not create a file on the data volume", cap); return false; }
    int fd = dv_open(dst, 2);
    if (fd < 0) { PMM::FreeBytes(buf, BkVol::IOBYTES); dv_unlink(dst); scpy(why, "could not open a new file on the data volume for writing", cap); return false; }
    uint32_t gen = dv_gen(fd);
    bool ok = true;
    for (uint64_t pos = 0; pos < m.size && ok; ) {
        uint32_t n = (uint32_t)((m.size - pos) < BkVol::IOBYTES ? (m.size - pos) : BkVol::IOBYTES);
        if (pos < m.trim) {
            uint32_t rn = (uint32_t)((m.trim - pos) < n ? (m.trim - pos) : n);
            if (!BkVol::RdAt(v, &r, pos, buf, rn)) { scpy(why, "reading the backup failed", cap); ok = false; break; }
            if (rn < n) memset(buf + rn, 0, n - rn);
        } else memset(buf, 0, n);
        int w = dv_write(fd, gen, pos, buf, n);
        if (w != (int)n) { scpy(why, "writing to the data volume failed", cap); ok = false; break; }
        pos += n; *done += n;
        st_bytes(*done, total, lo, hi);
        if (cancelled()) { scpy(why, "cancelled", cap); ok = false; }
        yield_a_bit();
    }
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    dv_close(fd);
    if (!ok) { dv_unlink(dst); return false; }
    return true;
}

// read the fresh file back from the data volume and compare its hash.
bool verify_dv_written(const char* dst, const MEnt& m, uint64_t* done, uint64_t total, int lo, int hi) {
    Ext4Inode st;
    if (dv_stat(dst, &st) != 0 || (st.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG || ext_size(&st) != m.size) return false;
    KCrypto::Sha256 sh; KCrypto::Sha256Init(&sh);
    int fd = dv_open(dst, 1);
    if (fd < 0) return false;
    uint32_t gen = dv_gen(fd);
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(BkVol::IOBYTES);
    if (!buf) { dv_close(fd); return false; }
    bool ok = true;
    for (uint64_t pos = 0; pos < m.size && ok; ) {
        uint32_t n = (uint32_t)((m.size - pos) < BkVol::IOBYTES ? (m.size - pos) : BkVol::IOBYTES);
        int r = dv_pread(fd, pos, buf, n, gen);
        if (r != (int)n) { ok = false; break; }
        KCrypto::Sha256Update(&sh, buf, n);
        pos += n; *done += n;
        st_bytes(*done, total, lo, hi);
        if (cancelled()) { ok = false; break; }
        yield_a_bit();
    }
    PMM::FreeBytes(buf, BkVol::IOBYTES);
    dv_close(fd);
    uint8_t h[32]; KCrypto::Sha256Final(&sh, h);
    return ok && KCrypto::Equal(h, m.sha, 32);
}

// restore one data-volume manifest entry (directory, file or symlink).
bool restore_dv_entry(BkVol::Vol* v, uint32_t kdir, const MEnt& m, int idx,
                      uint64_t* done, uint64_t total, int lo, int hi, char* why, int cap) {
    if (m.type == MT_DIR) {
        int r = dv_mkdirs(m.path, 0755);
        if (r == 0) {
            Ext4Inode st;
            if (dv_stat(m.path, &st) == 0 && (st.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) dv_unlink(m.path);
            r = dv_mkdir(m.path, (uint16_t)(m.mode ? m.mode : 0755));
            if (r == -17) r = 0;
        }
        if (r != 0) { scpy(why, "could not create directory ", cap); sapp(why, m.path, cap); return false; }
        // metadata goes on in the job's final pass, after the children are restored
        st_bytes(*done, total, lo, hi);
        return true;
    }
    int pr = dv_mkdirs(m.path, 0755);
    if (pr != 0) { scpy(why, "could not create the folders of ", cap); sapp(why, m.path, cap); return false; }
    char tmp[256];
    dv_tmp_path(m.path, idx, tmp, sizeof(tmp));
    if (slen(tmp) >= 255) { scpy(why, "path too long to restore: ", cap); sapp(why, m.path, cap); return false; }
    dv_unlink(tmp);
    if (m.type == MT_LINK) {
        int r = dv_symlink(m.link, tmp);
        if (r != 0) { scpy(why, "could not create symlink ", cap); sapp(why, m.path, cap); return false; }
        char tgt[256]; int rl = dv_read_link(tmp, tgt, sizeof(tgt));
        if (rl < 0 || !seq(tgt, m.link)) {
            dv_unlink(tmp);
            scpy(why, "the restored symlink did not read back correctly: ", cap); sapp(why, m.path, cap);
            return false;
        }
        int rr = dv_rename(tmp, m.path);
        if (rr != 0) {
            dv_unlink(tmp);
            scpy(why, "could not put the restored symlink in place: ", cap); sapp(why, m.path, cap);
            return false;
        }
        int sm = dv_set_meta(m.path, (uint16_t)(m.mode ? m.mode : 0777), m.uid, m.gid, m.mtime);
        if (sm != 0) { scpy(why, "could not set the symlink metadata: ", cap); sapp(why, m.path, cap); return false; }
        st_bytes(*done, total, lo, hi);
        return true;
    }
    uint64_t before = *done;
    int mid = lo + (hi - lo) / 2;
    if (!write_backup_to_dv(v, kdir, m, tmp, done, total, lo, mid, why, cap)) return false;
    uint64_t vd = before;
    if (!verify_dv_written(tmp, m, &vd, total, mid, hi)) {
        dv_unlink(tmp);
        if (!cancelled()) scpy(why, "the restored copy did not read back correctly; the old file was not touched", cap);
        else scpy(why, "cancelled", cap);
        return false;
    }
    *done = before + m.size;
    int rr = dv_rename(tmp, m.path);
    if (rr != 0) {
        dv_unlink(tmp);
        scpy(why, "could not put the restored file in place: ", cap); sapp(why, m.path, cap);
        return false;
    }
    int sm = dv_set_meta(m.path, (uint16_t)(m.mode ? m.mode : 0644), m.uid, m.gid, m.mtime);
    if (sm != 0) { scpy(why, "could not set the file metadata: ", cap); sapp(why, m.path, cap); return false; }
    return true;
}

// an old KFS-style backup restored onto a datafs system: put KURONO.KFS back in the FAT
// root and ask DataFs to migrate it into the volume on the next start (DATAFS.CFG
// state=migrating).
void mark_datafs_migrating() {
    char buf[512]; memset(buf, 0, sizeof(buf));
    uint64_t sz = 0;
    if (DiskLog::StatRootFile("DATAFS  CFG", &sz) != 0 || sz == 0 || sz >= 400) {
        log("DATAFS.CFG is missing; the restored KURONO.KFS is not marked for migration");
        return;
    }
    if (DiskLog::ReadRootFile("DATAFS  CFG", buf, 400, nullptr) != 0) return;
    buf[sz < 400 ? sz : 400] = 0;
    char out[512]; int o = 0;
    bool seen = false, seen_rest = false;
    for (int i = 0; buf[i] && o < 500; ) {
        int j = i;
        while (buf[j] && buf[j] != '\n' && buf[j] != '\r') j++;
        if (sstarts(buf + i, "state=")) {
            const char* ins = "state=migrating";
            for (int k = 0; ins[k] && o < 500; k++) out[o++] = ins[k];
            seen = true;
        } else if (sstarts(buf + i, "restored=")) {
            const char* ins = "restored=1";
            for (int k = 0; ins[k] && o < 500; k++) out[o++] = ins[k];
            seen_rest = true;
        } else {
            for (int k = i; k < j && o < 500; k++) out[o++] = buf[k];
        }
        while (j < (int)sz && (buf[j] == '\r' || buf[j] == '\n')) {
            if (buf[j] == '\n' && o < 500) out[o++] = '\n';
            j++;
        }
        i = j;
    }
    if ((!seen || !seen_rest) && o > 0 && out[o - 1] != '\n' && o < 500) out[o++] = '\n';
    if (!seen) {
        const char* ins = "state=migrating\n";
        for (int k = 0; ins[k] && o < 500; k++) out[o++] = ins[k];
    }
    if (!seen_rest) {
        const char* ins = "restored=1\n";
        for (int k = 0; ins[k] && o < 500; k++) out[o++] = ins[k];
    }
    int r = DiskLog::WriteRootFileReplace("DATAFS  CFG", out, (uint32_t)o);
    log(r == 0 ? "DATAFS.CFG state=migrating restored=1: the restored KURONO.KFS is merged on the next start"
               : "could not write DATAFS.CFG for the migration");
}

bool dv_mount_for_restore(bool* mounted_here, char* why, int cap);

bool job_restore(uint32_t opt, char* why, int cap) {
    if (!g_insp.valid) { scpy(why, "no backup has been inspected", cap); return false; }
    Plan* plan = (Plan*)PMM::AllocBytes(sizeof(Plan));
    if (!plan) { scpy(why, "out of memory", cap); return false; }
    GetPlan(opt, plan);
    bool can = plan->can_restore, blocked = plan->blocked;
    PMM::FreeBytes(plan, sizeof(Plan));
    if (blocked) { scpy(why, "the plan has a problem that stops the restore (see the summary)", cap); return false; }
    if (!can) { scpy(why, "Nothing to restore: this install already has these files", cap); g_insp.valid = false; return true; }
    if (!ensure_zero()) { scpy(why, "out of memory", cap); return false; }
    int dev = dev_index(g_insp.t.dev_name);
    if (dev < 0) { scpy(why, "the backup disk is gone", cap); return false; }
    BkVol::Vol v; const char* ow = "";
    if (!BkVol::Open(&v, dev, g_insp.t.start_lba, g_insp.t.sectors, false, &ow)) { scpy(why, ow, cap); return false; }
    struct Closer { BkVol::Vol* v; ~Closer() { BkVol::Close(v); } } closer{ &v };
    BkVol::Ent kb;
    if (BkVol::Find(&v, v.root, "KBACKUP    ", &kb) != 0) { scpy(why, "the backup folder is gone", cap); return false; }

    // a restart is needed afterwards if any of these is touched; Linux has to be off for a guest file
    size_t osz = sizeof(int) * (size_t)(g_nman ? g_nman : 1);
    int* order = (int*)PMM::AllocBytes(osz);
    if (!order) { scpy(why, "out of memory", cap); return false; }
    int n = sorted_actions(opt, order, g_nman);
    struct OrderFree { int* p; size_t n; ~OrderFree() { PMM::FreeBytes(p, n); } } orderfree{ order, osz };
    uint64_t total = 0;
    bool any_kfs = false, any_guest = false, any_dv = false;
    for (int k = 0; k < n; k++) {
        const MEnt& m = *man_at(order[k]);
        total += m.size;
        if (m.type == MT_ROOT && seq(m.name, "KURONO.KFS")) any_kfs = true;
        if (m.cls == C_GUEST) any_guest = true;
        if (m.type != MT_ROOT) any_dv = true;
    }
    if (any_guest) {
        VMHost::Info vi; VMHost::GetInfo(&vi);
        if (vi.state != VMHost::VMH_OFF && vi.state != VMHost::VMH_FAILED) { scpy(why, "Linux is running; stop it before its disk is restored", cap); return false; }
    }
    RecoverInterrupted();
    bool dv_mounted_here = false;
    if (any_dv && !dv_boot_uses_ext4()) {
        scpy(why, "the data volume is not in use on this boot; its files can be restored once it is", cap);
        return false;
    }
    if (any_dv && !dv_active()) {
        if (!dv_mount_for_restore(&dv_mounted_here, why, cap)) return false;
    }
    struct DvUnmount {
        bool mine;
        ~DvUnmount() {
            if (!mine) return;
            // recovery restore: drop the mount DataFs put up for us
            if (DataFs::Mounted()) DataFs::UnmountRecovery();
            if (g_dv_rig && Ext4::IsMounted()) Ext4::Unmount();
            g_dv_rig = false;
        }
    } dvun{ dv_mounted_here };
    // the persistent store must not write over the file we are about to swap in
    if (any_kfs) { st_label("Stopping saves"); PersistStore::HoldSaves(true); }
    uint64_t done = 0;
    int completed = 0;
    bool ok = true, kfs_swapped = false;
    for (int k = 0; k < n && ok; k++) {
        const MEnt& m = *man_at(order[k]);
        if (m.type != MT_ROOT) {
            char lab[72]; scpy(lab, "Restoring ", sizeof(lab)); sapp(lab, m.path, sizeof(lab));
            st_label(lab);
            int lo = total ? (int)(2 + 96ull * done / total) : 2;
            int hi = total ? (int)(2 + 96ull * (done + m.size) / total) : 98;
            if (hi <= lo) hi = lo + 1;
            if (!restore_dv_entry(&v, kb.first, m, order[k], &done, total, lo, hi, why, cap)) { ok = false; break; }
            completed++;
            { SpinLockGuard g(g_lock); g_st.files_done = (uint32_t)completed; }
            continue;
        }
        char tmp[12], old[12], n83[12];
        tmp_names(order[k], tmp, old);
        to83(m.name, n83); n83[11] = 0;
        char lab[72]; scpy(lab, "Restoring ", sizeof(lab)); sapp(lab, m.cls == C_EFI ? m.real : m.name, sizeof(lab));
        st_label(lab);
        int lo = total ? (int)(2 + 96ull * done / total) : 2;
        int hi = total ? (int)(2 + 96ull * (done + m.size) / total) : 98;
        if (hi <= lo) hi = lo + 1;
        if (m.cls == C_EFI) {
            // entries below the root, written with DiskLog::WritePathFile only when the
            // file is missing here; no temporary name or journal is needed.
            if (local_path_exists(m.real)) { done += m.size; continue; }
            uint8_t* b = (uint8_t*)PMM::AllocBytes(m.size);
            if (!b) { scpy(why, "out of memory", cap); ok = false; break; }
            BkVol::Ent e;
            bool good = find_ment(&v, kb.first, m, &e) == 0 && e.size == m.trim;
            if (good && m.trim) {
                BkVol::Rd r; BkVol::RdOpen(&r, &e);
                for (uint64_t off = 0; off < m.trim && good; ) {
                    uint32_t n = m.trim - off < BkVol::IOBYTES ? (uint32_t)(m.trim - off) : BkVol::IOBYTES;
                    good = BkVol::RdAt(&v, &r, off, b + off, n);
                    off += n;
                }
                for (uint64_t off = m.trim; good && off < m.size; off++) b[off] = 0;
            }
            if (!good) scpy(why, "an EFI file in the backup could not be read", cap);
            if (good) {
                int wr;
                { Relax rl; wr = DiskLog::WritePathFile(m.real, b, (uint32_t)m.size); }
                if (wr != 0) {
                    scpy(why, "writing ", cap); sapp(why, m.real, cap); sapp(why, " failed: ", cap); sapp(why, DiskLog::RootFileMsg(wr), cap);
                    good = false;
                }
            }
            if (good) {
                uint32_t got = 0;
                int rd;
                { Relax rl; rd = DiskLog::ReadPathFile(m.real, b, (uint32_t)m.size, &got); }
                uint8_t h[32]; KCrypto::Sha256Once(b, (uint32_t)m.size, h);
                good = rd == 0 && got == m.size && KCrypto::Equal(h, m.sha, 32);
                if (!good) scpy(why, "a restored EFI file did not read back correctly", cap);
            }
            PMM::FreeBytes(b, m.size);
            if (!good) { ok = false; break; }
            done += m.size;
            completed++;
            st_bytes(done, total, lo, hi);
            { SpinLockGuard g(g_lock); g_st.files_done = (uint32_t)completed; }
            continue;
        }
        LEnt* l = find_local(m.name);
        bool here = l && (m.lstate & 3);
        // one run of clusters the size of the file, under the temporary name
        uint64_t freeb = 0, run = 0;
        DiskLog::RootSpace(&freeb, &run);
        bool inplace = false;
        if (run < m.size || freeb < m.size) {
            if ((opt & F_INPLACE) && here && l->size == m.size && !seq(m.name, "KURONO.KFS")) inplace = true;
            else { char a[24], b[24]; size_text(m.size, a, sizeof(a)); size_text(run, b, sizeof(b));
                   scpy(why, m.name, cap); sapp(why, " needs ", cap); sapp(why, a, cap); sapp(why, " in one piece; the largest free run is ", cap); sapp(why, b, cap);
                   ok = false; break; }
        }
        uint64_t before = done;
        if (inplace) {
            // no room for a second copy: written over the old one. the backup is untouched
            log("in place: ", m.name);
            if (!write_from_backup(&v, kb.first, m, n83, &done, total, lo, lo + (hi - lo) / 2, why, cap)) { ok = false; break; }
            uint64_t vd = before;
            if (!verify_written(n83, m, &vd, total, lo + (hi - lo) / 2, hi)) { scpy(why, "the file did not read back correctly after the in-place write", cap); ok = false; break; }
            done = before + m.size;
        } else {
            DiskLog::RemoveRootFile(tmp);
            int cr = m.size == 0 ? DiskLog::CreateRootFileEmpty(tmp) : DiskLog::CreateRootFileContig(tmp, m.size);
            if (cr != 0) {
                scpy(why, "no room for ", cap); sapp(why, m.name, cap); sapp(why, " (", cap); sapp(why, DiskLog::RootFileMsg(cr), cap); sapp(why, ")", cap);
                ok = false; break;
            }
            // write it, then read it back and hash it before anything old is touched
            if (m.size > 0 && !write_from_backup(&v, kb.first, m, tmp, &done, total, lo, lo + (hi - lo) / 2, why, cap)) { DiskLog::RemoveRootFile(tmp); ok = false; break; }
            uint64_t vd = before;
            if (!verify_written(tmp, m, &vd, total, lo + (hi - lo) / 2, hi)) {
                DiskLog::RemoveRootFile(tmp);
                if (!cancelled()) scpy(why, "the restored copy did not read back correctly; the old file was not touched", cap);
                else scpy(why, "cancelled", cap);
                ok = false; break;
            }
            done = before + m.size;
            // the swap: journal, old aside, new in, old gone, journal gone
            if (!jnl_write(order[k], n83)) { DiskLog::RemoveRootFile(tmp); scpy(why, "could not write the restore journal", cap); ok = false; break; }
            bool sw = true;
            if (here) sw = DiskLog::RenameRootFile(n83, old) == 0;
            if (sw) sw = DiskLog::RenameRootFile(tmp, n83) == 0;
            if (!sw) {
                RecoverInterrupted();
                scpy(why, "swapping ", cap); sapp(why, m.name, cap); sapp(why, " in failed; the old file was put back", cap);
                ok = false; break;
            }
            if (here) DiskLog::RemoveRootFile(old);
            DiskLog::RemoveRootFile(JNL83);
        }
        DiskLog::SetRootFileTime(n83, (uint16_t)(m.mtime >> 16), (uint16_t)m.mtime);
        if (seq(m.name, "KURONO.KFS")) { DiskLog::RescanKfs(); kfs_swapped = true; }
        completed++;
        { SpinLockGuard g(g_lock); g_st.files_done = (uint32_t)completed; }
    }
    // directory metadata last: creating the children moved each parent's mtime
    if (ok) {
        for (int k = 0; k < n; k++) {
            const MEnt& m = *man_at(order[k]);
            if (m.type != MT_DIR) continue;
            int r = dv_set_meta(m.path, (uint16_t)(m.mode ? m.mode : 0755), m.uid, m.gid, m.mtime);
            if (r != 0) { scpy(why, "could not set the metadata of ", cap); sapp(why, m.path, cap); ok = false; break; }
        }
    }
    DiskLog::RescanGuestImages();
    if (dv_mounted_here || (any_dv && dv_active())) dv_sync();
    bool changed = completed > 0;
    if (ok && changed) {
        // pack files that went missing come back from the install medium when this kernel has them
        InstallerDisk::RefillPack();
        if (opt & F_FINISH_SETUP) SetupState::MarkDone("restored", "restored");
    }
    if (kfs_swapped) {
        // the restored kfs is read on the next start; nothing may save over it before then
        PersistStore::BlockSavesThisBoot();
        if (dv_active()) mark_datafs_migrating();
        SpinLockGuard g(g_lock); g_st.restart_needed = true;
    } else if (any_kfs) PersistStore::HoldSaves(false);
    if (changed && any_guest) { SpinLockGuard g(g_lock); g_st.restart_needed = true; }
    // the old inspection is stale now
    g_insp.valid = false;
    if (ok) {
        scpy(why, "Restored ", cap); sapp_u(why, (uint64_t)completed, cap); sapp(why, " files", cap);
        if (g_st.restart_needed) sapp(why, ". Restart to use them", cap);
        log(why);
    }
    return ok;
}

// mount the data volume read-write for a restore when it is not mounted yet (Recovery:
// the datafs worker leaves it unmounted there). Only when this boot wants ext4
// (ModeForThisBoot() == EXT4); DataFs::MountForRecovery(true) mounts without serving
// the tree through the mount table.
bool dv_mount_for_restore(bool* mounted_here, char* why, int cap) {
    *mounted_here = false;
    if (!dv_boot_uses_ext4()) {
        scpy(why, "the data volume is not in use on this boot; its files can be restored once it is", cap);
        return false;
    }
    if (dv_vol() || dv_active()) return true;
    int rc = DataFs::MountForRecovery(true);
    if (rc != 0 || !DataFs::Mounted() || !dv_vol()) {
        scpy(why, "the data volume could not be mounted for the restore", cap);
        return false;
    }
    *mounted_here = true;
    return true;
}

}  // namespace

// roll back a restore that was cut short
int RecoverInterrupted() {
    // conservative: a file of the old install is only ever deleted when the journal proves that
    // its replacement is in place under the real name. anything unclear is left and logged
    uint64_t sz = 0;
    int back = 0;
    bool journal_open = false;
    int r = DiskLog::StatRootFile(JNL83, &sz);
    if (r == 0) {
        journal_open = true;
        char t[260]; memset(t, 0, sizeof(t));
        if (sz > 0 && sz < 256 && DiskLog::ReadRootFile(JNL83, t, 255, nullptr) == 0 &&
            sstarts(t, "KBRESTORE 1\n") && slen(t) >= 12 + 5 + 1 + 11) {
            // "KBRESTORE 1\n" + 5 digits + space + 11 char name + "\n"
            const char* d = t + 12;
            char nm[12]; memcpy(nm, d + 6, 11); nm[11] = 0;
            int idx = 0;
            bool digits = true;
            for (int i = 0; i < 5; i++) { if (d[i] < '0' || d[i] > '9') digits = false; idx = idx * 10 + (d[i] - '0'); }
            if (digits) {
                char tmp[12], old[12];
                tmp_names(idx, tmp, old);
                uint64_t s1;
                bool has_name = DiskLog::StatRootFile(nm, &s1) == 0;
                bool has_old = DiskLog::StatRootFile(old, &s1) == 0;
                bool has_tmp = DiskLog::StatRootFile(tmp, &s1) == 0;
                bool resolved = true;
                if (has_old && !has_name) {
                    // cut between the two renames: the old file comes back, the new one goes
                    if (DiskLog::RenameRootFile(old, nm) == 0) {
                        back++;
                        if (has_tmp) DiskLog::RemoveRootFile(tmp);
                        log("restore was cut short: put back ", nm);
                    } else { resolved = false; log("restore was cut short and the old file could NOT be put back: ", old); }
                } else if (has_old && has_name && !has_tmp) {
                    DiskLog::RemoveRootFile(old);       // the new file is in; only the old copy was left
                } else if (has_old && has_name && has_tmp) {
                    resolved = false; log("restore journal in an unexpected state, nothing removed: ", nm);
                } else if (!has_old && has_tmp) {
                    DiskLog::RemoveRootFile(tmp);       // journal written, nothing renamed yet
                }
                if (resolved) { DiskLog::RemoveRootFile(JNL83); journal_open = false; }
            } else log("restore journal unreadable, left as it is");
        } else log("restore journal unreadable, left as it is");
    }
    // a restore that died before its journal left only temporary copies: those can go. the old
    // files (KBO...) are never removed here without a journal that names them
    if (!journal_open) {
        DiskLog::DirEnt* de = (DiskLog::DirEnt*)PMM::AllocBytes((size_t)MAX_SRC * sizeof(DiskLog::DirEnt));
        if (de) {
            int n = DiskLog::ListDirEntries("", de, MAX_SRC);
            for (int i = 0; i < n; i++) {
                const char* e = de[i].name83;
                bool kbr = e[0] == 'K' && e[1] == 'B' && e[2] == 'R' && e[8] == '~' && e[9] == 'R' && e[10] == 'S';
                bool nw = e[0] == 'K' && e[1] == 'B' && e[2] == 'R' && e[3] == 'E' && e[8] == '~' && e[9] == 'N' && e[10] == 'W';
                bool kbo = e[0] == 'K' && e[1] == 'B' && e[2] == 'O' && e[8] == '~' && e[9] == 'O' && e[10] == 'L';
                if (kbr || nw) { char nm[12]; memcpy(nm, e, 11); nm[11] = 0; DiskLog::RemoveRootFile(nm); }
                else if (kbo) log("an old file of an interrupted restore is kept: ", de[i].name83);
            }
            PMM::FreeBytes(de, (size_t)MAX_SRC * sizeof(DiskLog::DirEnt));
        }
    }
    if (back) { DiskLog::RescanKfs(); DiskLog::RescanGuestImages(); }
    return back;
}

namespace {

// one job, start to finish, on the calling thread. the worker and RunSync both come here
void run_job(int op) {
    char why[200]; why[0] = 0;
    int ti; uint32_t opt;
    { SpinLockGuard g(g_lock); ti = g_req_target; opt = g_req_opt; }
    g_t0 = Timer::GetRealMs64();
    bool ok = false;
    switch (op) {
        case OP_SCAN:
            st_label("Looking at the disks");
            ok = ScanTargets();
            if (ok && scan_source()) fill_source_totals();
            if (!ok) scpy(why, "the disks could not be read", sizeof(why));
            break;
        case OP_BACKUP: ok = job_backup(ti, opt, why, sizeof(why)); ScanTargets(); break;
        case OP_INSPECT: ok = job_inspect(ti, why, sizeof(why)); break;
        case OP_RESTORE: ok = job_restore(opt, why, sizeof(why)); break;
    }
    {
        SpinLockGuard g(g_lock);
        g_st.running = false;
        g_st.result = ok ? RES_OK : (cancelled() ? RES_CANCELLED : RES_FAILED);
        g_st.pct = ok ? 100 : g_st.pct;
        g_st.elapsed_ms = (uint32_t)(Timer::GetRealMs64() - g_t0);
        scpy(g_st.detail, why, sizeof(g_st.detail));
        scpy(g_st.label, ok ? "Done" : (cancelled() ? "Stopped" : "Failed"), sizeof(g_st.label));
    }
    if (!ok) log("job failed: ", why);
    __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE);
}

[[noreturn]] void worker_entry() {
    for (;;) {
        int op = __atomic_exchange_n(&g_req, 0, __ATOMIC_ACQ_REL);
        if (!op) { Scheduler::SleepMs(100); continue; }
        run_job(op);
    }
}

void prepare(int op, int target, uint32_t opt) {
    SpinLockGuard g(g_lock);
    bool keep_restart = g_st.restart_needed;
    memset(&g_st, 0, sizeof(g_st));
    g_st.restart_needed = keep_restart;
    g_st.op = op; g_st.running = true;
    scpy(g_st.label, "Starting", sizeof(g_st.label));
    g_req_target = target; g_req_opt = opt;
    __atomic_store_n(&g_cancel, false, __ATOMIC_RELEASE);
}

bool kick(int op, int target, uint32_t opt, char* why, int cap) {
    if (why && cap) why[0] = 0;
    if (!g_enabled) { if (why) scpy(why, "backups are off (kurono.backup=0)", cap); return false; }
    bool exp = false;
    if (!__atomic_compare_exchange_n(&g_busy, &exp, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (why) scpy(why, "another backup job is running", cap);
        return false;
    }
    if (!g_worker_up) {
        if (!Scheduler::SpawnKernelProcess("kbackup", worker_entry, PRIO_NORMAL, 64, 512)) {
            __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE);
            if (why) scpy(why, "could not start the backup worker", cap);
            return false;
        }
        g_worker_up = true;
    }
    prepare(op, target, opt);
    __atomic_store_n(&g_req, op, __ATOMIC_RELEASE);
    return true;
}

}  // namespace

// the same job on the calling thread: Recovery and the first-boot setup have no worker to wait on.
// the progress hook (if any) is called from the job as its status moves
bool RunSync(int op, int target, uint32_t opt, char* why, int cap) {
    if (why && cap) why[0] = 0;
    if (!g_enabled) { if (why) scpy(why, "backups are off (kurono.backup=0)", cap); return false; }
    bool exp = false;
    if (!__atomic_compare_exchange_n(&g_busy, &exp, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (why) scpy(why, "another backup job is running", cap);
        return false;
    }
    prepare(op, target, opt);
    run_job(op);
    Status s; GetStatus(&s);
    if (why) scpy(why, s.detail, cap);
    return s.result == RES_OK;
}
void SetProgressHook(void (*fn)(const Status&)) { g_hook = fn; }

void SetEnabled(bool on) { g_enabled = on; }
bool Enabled() { return g_enabled; }
bool Busy() { return __atomic_load_n(&g_busy, __ATOMIC_ACQUIRE); }
void RestartNow() { PowerManager::Request(PowerManager::ACTION_RESTART, "backup"); }
void Cancel() { if (Busy()) __atomic_store_n(&g_cancel, true, __ATOMIC_RELEASE); }
void GetStatus(Status* out) {
    SpinLockGuard g(g_lock);
    *out = g_st;
    if (g_st.running) out->elapsed_ms = (uint32_t)(Timer::GetRealMs64() - g_t0);
}
bool StartScan(char* why, int cap) { return kick(OP_SCAN, -1, 0, why, cap); }
bool StartBackup(int target, uint32_t opt, char* why, int cap) { return kick(OP_BACKUP, target, opt, why, cap); }
bool StartInspect(int target, char* why, int cap) { return kick(OP_INSPECT, target, 0, why, cap); }
bool StartRestore(uint32_t opt, char* why, int cap) { return kick(OP_RESTORE, -1, opt, why, cap); }
bool InspectedTarget(char* dev_name, int cap) {
    if (!g_insp.valid) return false;
    scpy(dev_name, g_insp.t.dev_name, cap);
    return true;
}
void Describe(char* out, int cap) {
    scpy(out, g_enabled ? "backup: on" : "backup: off (kurono.backup=0)", cap);
    sapp(out, g_insp.valid ? ", a backup is open" : ", none open", cap);
}

bool RigMountDataVolume(char* why, int cap) {
    if (dv_active() || dv_vol()) return true;   // DataFs already serves/mounts it on a datafs boot
    // a datafs disk whose volume was unmounted (rig dvumount): mount it through DataFs.
    const DataFs::VolumeInfo* vi = DataFs::Find();
    if (vi && vi->found && vi->fskind == DataFs::VolumeInfo::FS_EXT4) {
        int rc = DataFs::MountVolume();
        if (rc == 0 && DataFs::Mounted() && dv_vol()) return true;
        scpy(why, "DataFs could not remount the data volume", cap);
        return false;
    }
    // rig fallback: a QEMU SATA ext4 image with no DATAFS.CFG (old-style tests)
    DataPart dp;
    int bd = -1; uint64_t off = 0;
    if (FindDataVolume(&dp)) { bd = dp.dev; off = dp.start_lba * (uint64_t)dp.ssz; }
    else {
        for (int i = 0; i < BlockDev::Count(); i++) {
            BlockDevice* d = BlockDev::Get(i);
            if (!d || !d->present || d->driver[0] == 'n') continue;
            uint16_t magic = 0;
            if (BlockDev::ReadBytes(i, 1024 + 56, 2, &magic) && magic == 0xEF53) { bd = i; off = 0; break; }
        }
    }
    if (bd < 0) { scpy(why, "no ext4 data volume (DataFs is not active and no SATA ext4 image was found)", cap); return false; }
    BlockDevice* d = BlockDev::Get(bd);
    if (!d || !(d->model[0] == 'Q' && d->model[1] == 'E' && d->model[2] == 'M' && d->model[3] == 'U')) {
        scpy(why, "the data volume disk is not a QEMU disk", cap);
        return false;
    }
    g_dv_dev = bd; g_dv_off = off;
    int mr = Ext4::Mount(dv_bd_read, dv_bd_write, nullptr, off, dv_bd_flush, nullptr);
    if (mr != 0 || Ext4::IsReadOnlyForced()) {
        if (mr == 0) Ext4::Unmount();
        scpy(why, "ext4 mount failed", cap);
        return false;
    }
    g_dv_rig = true;
    return true;
}
void RigUnmountDataVolume() {
    if (DataFs::Mounted()) { DataFs::UnmountVolume(); return; }
    if (g_dv_rig && Ext4::IsMounted()) Ext4::Unmount();
    g_dv_rig = false;
}
int DvRigPut(const char* path, const void* data, uint32_t len) {
    if (!dv_vol() && !dv_legacy()) return -1;
    int r = dv_mkdirs(path, 0755);
    if (r != 0) return r;
    r = dv_create(path, 0644);
    if (r != 0) return r;
    int fd = dv_open(path, 2);
    if (fd < 0) return -2;
    uint32_t gen = dv_gen(fd);
    uint32_t done = 0;
    while (done < len) {
        int w = dv_write(fd, gen, done, (const uint8_t*)data + done, len - done);
        if (w < 0) { dv_close(fd); return w; }
        done += (uint32_t)w;
    }
    dv_close(fd);
    return 0;
}
int DvRigGet(const char* path, void* buf, uint32_t max) {
    Ext4Inode st;
    if ((!dv_vol() && !dv_legacy()) || dv_stat(path, &st) != 0 || (st.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG) return -1;
    uint64_t sz = ext_size(&st);
    if (sz > max) return -2;
    int fd = dv_open(path, 1);
    if (fd < 0) return -3;
    uint32_t gen = dv_gen(fd);
    int n = (int)sz ? dv_pread(fd, 0, buf, (uint32_t)sz, gen) : 0;
    dv_close(fd);
    return n;
}
int DvRigUnlink(const char* path) { return (dv_vol() || dv_legacy()) ? dv_unlink(path) : -1; }
int DvRigStat(const char* path, uint64_t* size, uint16_t* mode) {
    Ext4Inode st;
    if ((!dv_vol() && !dv_legacy()) || dv_stat(path, &st) != 0) return -1;
    if (size) *size = ext_size(&st);
    if (mode) *mode = (uint16_t)(st.i_mode & 07777);
    return 0;
}
int DvRigSetMeta(const char* path, uint16_t mode, uint16_t uid, uint16_t gid, uint32_t mtime) {
    if (!dv_vol() && !dv_legacy()) return -1;
    return dv_set_meta(path, mode, uid, gid, mtime);
}
int DvRigMeta(const char* path, uint16_t* mode, uint16_t* uid, uint16_t* gid, uint32_t* mtime) {
    Ext4Inode st;
    if ((!dv_vol() && !dv_legacy()) || dv_stat(path, &st) != 0) return -1;
    if (mode) *mode = (uint16_t)(st.i_mode & 07777);
    if (uid) *uid = st.i_uid;
    if (gid) *gid = st.i_gid;
    if (mtime) *mtime = st.i_mtime;
    return 0;
}
int DvRigSymlink(const char* target, const char* path) {
    if (!dv_vol() && !dv_legacy()) return -1;
    Ext4Inode st;
    if (dv_stat(path, &st) == 0) dv_unlink(path);
    int r = dv_mkdirs(path, 0755);
    if (r != 0) return r;
    return dv_symlink(target, path);
}
int DvRigReadLink(const char* path, char* out, uint32_t max) {
    if (!dv_vol() && !dv_legacy()) return -1;
    return dv_read_link(path, out, (int)max);
}

bool FindDataVolume(DataPart* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    // Only the ONE disk that holds the KURONO partition in use (DataFs::KuronoDisk():
    // DiskLog's nvme window, else the first disk holding KURONO, SATA included) is
    // looked at; a KURONO-DATA on any other disk is never checked or repaired, and with
    // no KURONO disk nothing is done.
    int kbd = DataFs::KuronoDisk();
    BlockDevice* d = kbd >= 0 ? BlockDev::Get(kbd) : nullptr;
    if (kbd < 0 || !d || !d->present) return false;   // never a KURONO-DATA on another disk
    // DATAFS.CFG's part guid is authoritative (case-insensitive, as the datafs scan);
    // the GPT name KURONO-DATA is the fallback when the config names none.
    const DataFs::Cfg* cfg = DataFs::Config();
    char want[40]; want[0] = 0;
    bool use_guid = cfg && cfg->present && cfg->part[0];
    if (use_guid) scpy(want, cfg->part, sizeof(want));
    auto ieq = [](const char* a, const char* b) {
        for (;; a++, b++) {
            char x = *a, y = *b;
            if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
            if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
            if (x != y) return false;
            if (!x) return true;
        }
    };
    uint32_t ss = d->sector_size ? d->sector_size : 512;
    if (ss < 512 || ss > 4096) return false;
    auto rd32 = [](const uint8_t* p) -> uint32_t { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); };
    auto rd64 = [&](const uint8_t* p) -> uint64_t { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); };
    auto guid_text = [](const uint8_t* g, char* o) {
        static const char hx[] = "0123456789abcdef";
        static const int ord[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
        int n = 0;
        for (int i = 0; i < 16; i++) {
            if (i == 4 || i == 6 || i == 8 || i == 10) o[n++] = '-';
            uint8_t b = g[ord[i]];
            o[n++] = hx[b >> 4]; o[n++] = hx[b & 15];
        }
        o[n] = 0;
    };
    uint8_t* hdr = (uint8_t*)KernelHeap::Alloc(ss);
    if (!hdr) return false;
    bool ok = BlockDev::Read(kbd, 1, 1, hdr) && memcmp(hdr, "EFI PART", 8) == 0;
    if (!ok) { KernelHeap::Free(hdr); return false; }
    uint64_t ent_lba = rd64(hdr + 72);
    uint32_t nent = rd32(hdr + 80), esz = rd32(hdr + 84);
    KernelHeap::Free(hdr);
    if (esz < 128 || esz > 512 || nent == 0 || nent > 256) return false;
    uint64_t bytes = (uint64_t)nent * esz;
    uint32_t nsec = (uint32_t)((bytes + ss - 1) / ss);
    uint8_t* ents = (uint8_t*)KernelHeap::Alloc((size_t)nsec * ss);
    if (!ents) return false;
    if (!BlockDev::Read(kbd, ent_lba, nsec, ents)) { KernelHeap::Free(ents); return false; }
    for (uint32_t i = 0; i < nent; i++) {
        const uint8_t* e = ents + (uint64_t)i * esz;
        bool used = false;
        for (int k = 0; k < 16; k++) if (e[k]) { used = true; break; }
        if (!used) continue;
        uint64_t first = rd64(e + 32), last = rd64(e + 40);
        if (last < first || first >= d->capacity_lba) continue;
        char gt[37]; guid_text(e + 16, gt);
        char nm[37]; int q = 0;
        for (; q < 36; q++) {
            uint16_t c = (uint16_t)(e[56 + q * 2] | (e[57 + q * 2] << 8));
            if (!c) break;
            nm[q] = c < 128 ? (char)c : '?';
        }
        nm[q] = 0;
        bool match = use_guid ? ieq(gt, want) : seq(nm, "KURONO-DATA");
        if (!match) continue;
        out->dev = kbd;
        scpy(out->dev_name, d->name, sizeof(out->dev_name));
        int nl = slen(out->dev_name);
        if (nl > 0 && nl < (int)sizeof(out->dev_name) - 1 && out->dev_name[nl - 1] >= '0' && out->dev_name[nl - 1] <= '9')
            out->dev_name[nl++] = 'p';
        out->dev_name[nl] = 0;
        sapp_u(out->dev_name + nl, (uint64_t)(i + 1), (int)sizeof(out->dev_name) - nl);
        out->start_lba = first;
        out->sectors = last - first + 1;
        out->ssz = ss;
        scpy(out->label, nm[0] ? nm : "KURONO-DATA", sizeof(out->label));
        out->qemu = DataFs::DiskIsQemu(kbd);
        KernelHeap::Free(ents);
        return true;
    }
    KernelHeap::Free(ents);
    return false;
}

}  // namespace KBackup

// end of file.
