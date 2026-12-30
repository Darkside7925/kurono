//  klkl_mount.cpp: /mnt/<label> served by an LKL file server (tools/lkl/klkl.c).
//
//  The Linux kernel's own filesystem drivers run inside one ordinary ring-3
//  program (LKL). This file is the Kurono half:
//  - /dev/klkl, the server's handle: register a mount, take requests, answer;
//  - an x86_64 syscall intercept that turns every file syscall under a
//    registered /mnt/<label> into one request (klkl_proto.h).
//
//  A caller that needs an answer parks restartably (LinuxSyscall::DriPark, the
//  park the drm container's callers use). Its syscall re-runs once the reply is
//  in and finds it by task. Each syscall is exactly one request, so a re-run
//  never has to resume halfway. open() is one compound request that the real
//  kernel in the server performs (flags, O_CREAT, O_TRUNC, O_EXCL, O_DIRECTORY).
//
//  Data moves through a per-slot kernel bounce (at most KLKL_MAX_DATA). The
//  server never sees a caller's address space; the kernel copies on each side
//  in that side's own context.
//
//  When no mount exists the intercept costs one load. kurono.klkl=0 turns
//  /dev/klkl off.
#include "ls_internal.h"
#include "klkl_proto.h"
#include "../fs/pathbuf.h"
#include "../fs/kvfs.h"
#include "../drivers/blockdev.h"
#include "../drivers/nvme.h"
#include "../system/installer.h"
#include "../virt/ownlinux.h"
#include "../security/admin.h"

namespace {

constexpr int KM_MAX   = 8;    // mounts
constexpr int KR_MAX   = 32;   // requests in flight
constexpr int KEY_CALL = 0x4000;   // DriPark keys: callers 0x4000+slot, servers 0x5000+mount
constexpr int KEY_SRV  = 0x5000;

struct KMount {
    bool     used;
    bool     rw;
    uint32_t gen;                 // bumped per registration: stale fds see -ENODEV
    char     label[KLKL_LABEL_MAX];
    char     root[48];            // "/mnt/<label>"
    int      rootlen;
    char     device[64];
    char     fstype[16];
    Process* server;              // the server's group leader
    uint32_t server_pid;
    bool     made_dir;            // we created the kvfs dir (remove on unmount)
    // the partition the server's block fd covers (bound at register): the write
    // grant is exactly this window, for this server, while rw
    bool     has_part;
    int      dev_idx;
    uint64_t base, len;           // bytes on the device
    uint32_t ssz;
    uint8_t  guid[16];
};

// partitions the administrator let LKL write this boot (klkl allow), by unique guid
constexpr int KA_MAX = 8;
uint8_t g_allow[KA_MAX][16];
bool    g_allow_used[KA_MAX];

// FILL: the caller is copying its request in. TAKEN: a server works on it.
// REPLY: the server is copying its answer in. DONE: the caller may take it.
// ABANDONED: the caller left; the server's answer frees it.
enum { KS_FREE = 0, KS_FILL, KS_QUEUED, KS_TAKEN, KS_REPLY, KS_DONE, KS_ABANDONED };

struct KReq {
    int         state;
    int         mount;
    uint32_t    mgen;
    uint32_t    id;
    Process*    caller;
    KlklRequest rq;               // what the server sees
    KlklReply   rep;
    uint8_t*    buf;              // KLKL_MAX_DATA: write data in, reply data out
};

KMount   g_km[KM_MAX];
KReq     g_kr[KR_MAX];
Spinlock g_klkl_lock;
uint32_t g_klkl_seq = 0;
uint32_t g_klkl_gen = 0;
int8_t   g_klkl_off = -1;

bool klkl_enabled() {
    if (g_klkl_off < 0) g_klkl_off = ls_boot_flag("kurono.klkl=0") ? 1 : 0;
    return g_klkl_off == 0;
}

bool streq(const char* a, const char* b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
int slen(const char* s) { int n = 0; while (s[n]) n++; return n; }
void scpy(char* d, const char* s, int cap) { int i = 0; for (; s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }

// the mount owning a resolved path, and the path relative to its root ("/" for the root)
int match_mount(const char* resolved, const char** rel) {
    for (int m = 0; m < KM_MAX; m++) {
        if (!__atomic_load_n(&g_km[m].used, __ATOMIC_ACQUIRE)) continue;
        int n = g_km[m].rootlen;
        if (n < 6) continue;   // "/mnt/x" at least
        const char* r = g_km[m].root;
        int i = 0;
        while (i < n && resolved[i] == r[i]) i++;
        if (i < n) continue;
        if (resolved[n] == 0) { *rel = "/"; return m; }
        if (resolved[n] == '/') { *rel = resolved + n; return m; }
    }
    return -1;
}

bool req_ready(uint32_t key) {
    int s = (int)key - KEY_CALL;
    if (s < 0 || s >= KR_MAX) return true;
    return __atomic_load_n(&g_kr[s].state, __ATOMIC_ACQUIRE) == KS_DONE;
}

bool srv_ready(uint32_t key) {
    int m = (int)key - KEY_SRV;
    if (m < 0 || m >= KM_MAX) return true;
    if (!g_km[m].used) return true;   // gone: the re-run answers -ENODEV
    for (int i = 0; i < KR_MAX; i++)
        if (__atomic_load_n(&g_kr[i].state, __ATOMIC_ACQUIRE) == KS_QUEUED && g_kr[i].mount == m) return true;
    return false;
}

void wake_key(int key) { poll_wake_key(poll_obj_key(9, key)); }

// does a parked request of this task describe the call being re-run?
bool same_req(const KReq* r, int m, const KlklRequest* w) {
    return r->mount == m && r->rq.op == w->op && r->rq.off == w->off && r->rq.len == w->len &&
           r->rq.flags == w->flags && r->rq.mode == w->mode &&
           streq(r->rq.path, w->path) && streq(r->rq.path2, w->path2);
}

void slot_free_locked(KReq* r) {
    r->state = KS_FREE; r->caller = nullptr; r->mount = -1;
}

bool guid_zero(const uint8_t* g) { for (int i = 0; i < 16; i++) if (g[i]) return false; return true; }
bool guid_eq(const uint8_t* a, const uint8_t* b) { for (int i = 0; i < 16; i++) if (a[i] != b[i]) return false; return true; }

// the installer partition a byte window of a disk is exactly, or null
InstallerPartitionInfo* part_of_window(int dev_idx, uint64_t base, uint64_t len) {
    BlockDevice* bd = BlockDev::Get(dev_idx);
    if (!bd) return nullptr;
    uint32_t ssz = bd->sector_size ? bd->sector_size : 512u;
    for (int i = 0; i < Installer::GetPartitionCount(); i++) {
        InstallerPartitionInfo* ip = Installer::GetPartition(i);
        if (!ip || !ip->present || ip->disk_index != dev_idx) continue;
        if (ip->start_lba * (uint64_t)ssz == base && ip->size_bytes == len) return ip;
    }
    return nullptr;
}

// the partition's unique guid from its gpt entry (found by its first lba)
bool part_guid(InstallerPartitionInfo* ip, uint8_t* out) {
    BlockDevice* bd = BlockDev::Get(ip->disk_index);
    if (!bd || ip->scheme != INST_SCHEME_GPT) return false;
    uint32_t ssz = bd->sector_size ? bd->sector_size : 512u;
    if (ssz > 4096) return false;
    uint8_t* b = (uint8_t*)KernelHeap::Alloc(ssz);
    if (!b) return false;
    bool ok = false;
    if (BlockDev::ReadBytes(ip->disk_index, ssz, ssz, b) && b[0] == 'E' && b[1] == 'F' && b[2] == 'I' && b[3] == ' ') {
        uint64_t elba = *(uint64_t*)(b + 72);
        uint32_t num = *(uint32_t*)(b + 80), esz = *(uint32_t*)(b + 84);
        if (num > 256) num = 256;
        if (esz >= 128 && esz <= ssz) {
            for (uint32_t i = 0; i < num && !ok; i++) {
                uint8_t e[128];
                if (!BlockDev::ReadBytes(ip->disk_index, elba * ssz + (uint64_t)i * esz, 128, e)) break;
                if (*(uint64_t*)(e + 32) != ip->start_lba) continue;
                memcpy(out, e + 16, 16);
                ok = !guid_zero(out);
            }
        }
    }
    KernelHeap::Free(b);
    return ok;
}

bool part_is_kurono(const InstallerPartitionInfo* ip) {
    return streq(ip->label, "KURONO") || streq(ip->label, "KURONO-LINUX") || streq(ip->label, "KRECOVERY");
}

// My Linux runs exactly this partition right now
bool part_in_use(const InstallerPartitionInfo* ip) {
    if (!OwnLinux::Running()) return false;
    int c = OwnLinux::Chosen();
    OwnLinux::Found f;
    if (c < 0 || !OwnLinux::Get(c, &f)) return true;   // can't tell: refuse
    BlockDevice* bd = BlockDev::Get(ip->disk_index);
    bool nvme = bd && bd->name[0] == 'n' && bd->name[1] == 'v';
    return nvme && f.lba == ip->start_lba;
}

// may LKL write this partition at all? linux filesystems only: never the esp, the
// windows system types, or an NTFS / BitLocker volume (its boot sector). the kernel
// enforces it, not just klkl.
bool part_rw_kind(const InstallerPartitionInfo* ip) {
    if (ip->esp) return false;
    static const uint8_t msr[16]   = {0x16,0xE3,0xC9,0xE3,0x5C,0x0B,0xB8,0x4D,0x81,0x7D,0xF9,0x2D,0xF0,0x02,0x15,0xAE};
    static const uint8_t winre[16] = {0xA4,0xBB,0x94,0xDE,0xD1,0x06,0x40,0x4D,0xA1,0x6A,0xBF,0xD5,0x01,0x79,0xD6,0xAC};
    static const uint8_t esp[16]   = {0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B};
    if (!memcmp(ip->type_guid, msr, 16) || !memcmp(ip->type_guid, winre, 16) || !memcmp(ip->type_guid, esp, 16)) return false;
    BlockDevice* bd = BlockDev::Get(ip->disk_index);
    uint32_t ssz = bd && bd->sector_size ? bd->sector_size : 512u;
    uint8_t bs[16];
    if (!BlockDev::ReadBytes(ip->disk_index, ip->start_lba * (uint64_t)ssz, 16, bs)) return false;
    if (!memcmp(bs + 3, "NTFS    ", 8) || !memcmp(bs + 3, "-FVE-FS-", 8)) return false;
    return true;
}

bool allowed_locked(const uint8_t* g) {
    for (int i = 0; i < KA_MAX; i++) if (g_allow_used[i] && guid_eq(g_allow[i], g)) return true;
    return false;
}

}  // namespace

namespace Klkl {

// the caller's side of one request. true: done, *rep set, reply data in *data
// (valid until Release). false: the syscall returns *ret now (parked: a restart
// frame, or an error). wsrc/wlen: WRITE data in the caller's memory.
static bool Run(LinuxProcess* p, int m, const KlklRequest* want, uint64_t wsrc, uint64_t wlen,
                int* slot_out, KlklReply* rep, const uint8_t** data, int64_t* ret) {
    Process* t = p ? p->task : nullptr;
    if (!t) { *ret = -3; return false; }
    if (m < 0 || m >= KM_MAX) { *ret = m == -2 ? -36 : -19; return false; }   // -ENAMETOOLONG / a stale fd
    int slot = -1;
    bool created = false;
    {
        SpinLockGuard g(g_klkl_lock);
        for (int i = 0; i < KR_MAX; i++) {
            KReq* r = &g_kr[i];
            if (r->state == KS_FREE || r->state == KS_ABANDONED || r->caller != t) continue;
            if (r->state == KS_FILL) continue;   // never ours across a park
            if (same_req(r, m, want) && r->mgen == g_km[m].gen) { slot = i; break; }
            // a request this task left behind (its syscall failed before reaching here, or a
            // different call): drop it; one a server holds is dropped when it answers
            if (r->state == KS_TAKEN || r->state == KS_REPLY) r->state = KS_ABANDONED; else slot_free_locked(r);
        }
        if (slot >= 0 && g_kr[slot].state == KS_DONE) {
            *rep = g_kr[slot].rep;
            *data = g_kr[slot].buf;
            *slot_out = slot;
            return true;
        }
        if (slot < 0) {
            if (!g_km[m].used) { *ret = -19; return false; }
            for (int i = 0; i < KR_MAX && slot < 0; i++) if (g_kr[i].state == KS_FREE) slot = i;
            if (slot < 0) { *ret = -11; return false; }   // -EAGAIN: ring full
            KReq* r = &g_kr[slot];
            r->state = KS_FILL; r->mount = m; r->mgen = g_km[m].gen; r->caller = t;
            r->rq = *want; r->id = ++g_klkl_seq; if (!r->id) r->id = ++g_klkl_seq;
            r->rq.id = r->id; r->rq.uid = p->euid; r->rq.gid = p->egid;
            created = true;
        }
    }
    KReq* r = &g_kr[slot];
    if (created) {
        // the bounce and the write data are filled outside the spinlock (KS_FILL keeps the slot ours)
        if (!r->buf) r->buf = (uint8_t*)KernelHeap::Alloc(KLKL_MAX_DATA);
        bool ok = r->buf != nullptr;
        if (ok && wlen) {   // every page mapped first, as sys_write: a plain copy has no recovery frame
            if (wlen > KLKL_MAX_DATA || !user_span_valid(t, wsrc, wlen)) ok = false;
            else { MmUserScope _um(t->address_space); ok = user_get(r->buf, (const void*)(uintptr_t)wsrc, wlen); }
        }
        SpinLockGuard g(g_klkl_lock);
        if (!ok) { slot_free_locked(r); *ret = r->buf ? -14 : -12; return false; }
        if (!g_km[m].used || g_km[m].gen != r->mgen) { slot_free_locked(r); *ret = -19; return false; }
        __atomic_store_n(&r->state, KS_QUEUED, __ATOMIC_RELEASE);
    }
    wake_key(KEY_SRV + m);
    if (LinuxSyscall::DriFatalPending(p)) {   // a killed caller leaves; the answer frees the slot
        SpinLockGuard g(g_klkl_lock);
        if (r->caller == t) { if (r->state == KS_QUEUED) slot_free_locked(r); else if (r->state != KS_DONE) r->state = KS_ABANDONED; else slot_free_locked(r); }
        *ret = -4; return false;
    }
    *ret = LinuxSyscall::DriPark((uint32_t)(KEY_CALL + slot), req_ready);
    return false;
}

static void Release(int slot) {
    if (slot < 0 || slot >= KR_MAX) return;
    SpinLockGuard g(g_klkl_lock);
    slot_free_locked(&g_kr[slot]);
}

// the server side

static int64_t Register(LinuxProcess* p, LinuxFd* lfd, uint64_t arg) {
    KlklRegister reg;
    if (UAccess::CopyFromUser(&reg, arg, sizeof(reg)) != 0) return -14;
    reg.label[KLKL_LABEL_MAX - 1] = 0; reg.device[63] = 0; reg.fstype[15] = 0;
    if (reg.version != KLKL_VERSION) {   // an old server would write an append over the start of the file
        SerialLogger::Log("[klkl] register refused: server protocol ");
        SerialLogger::LogDec((int)reg.version);
        SerialLogger::Log(", this kernel needs ");
        SerialLogger::LogDec((int)KLKL_VERSION);
        SerialLogger::Log(" (rebuild KLKL.ELF)\r\n");
        return -71;   // -EPROTO
    }
    if (!reg.label[0] || streq(reg.label, ".") || streq(reg.label, "..")) return -22;
    for (const char* c = reg.label; *c; c++) if (*c == '/' || *c == ' ') return -22;
    if (lfd->backend_fd >= 0) return -16;   // this handle already serves a mount
    bool rw = (reg.flags & KLKL_MNT_RW) != 0;
    // the partition behind the server's block fd. KURONO and its own partitions
    // never; a partition My Linux runs never; read-write only for one the
    // administrator allowed (klkl allow). an image file (no block fd) is the
    // server's own business.
    bool has_part = false; int dev_idx = -1; uint64_t pbase = 0, plen = 0; uint32_t pssz = 512; uint8_t pg[16]; memset(pg, 0, 16);
    if (reg.blkfd >= 0) {
        BlkFd* b = blkfd_of(p, reg.blkfd);
        if (!b) return -9;
        InstallerPartitionInfo* ip = part_of_window(b->dev_idx, b->base, b->len);
        if (!ip) return rw ? -13 : -22;   // a whole disk or an unknown window: no
        if (part_is_kurono(ip)) { SerialLogger::Log("[klkl] refused: a Kurono partition\r\n"); return -13; }
        if (part_in_use(ip)) { SerialLogger::Log("[klkl] refused: My Linux runs this partition\r\n"); return -16; }
        bool gpt = part_guid(ip, pg);
        if (rw && (!gpt || !part_rw_kind(ip))) return -13;   // read-write: a gpt linux partition only
        if (rw) {
            SpinLockGuard g(g_klkl_lock);
            if (!allowed_locked(pg)) return -13;   // -EACCES: klkl allow first
        }
        has_part = true; dev_idx = b->dev_idx; pbase = b->base; plen = b->len; pssz = b->ssz ? b->ssz : 512;
    }
    Process* t = p->task;
    Process* lead = t ? region_owner(t) : nullptr;
    if (!lead) lead = t;
    char root[48];
    scpy(root, "/mnt/", sizeof(root));
    int rl = slen(root);
    for (int i = 0; reg.label[i] && rl < (int)sizeof(root) - 1; i++) root[rl++] = reg.label[i];
    root[rl] = 0;
    int m = -1;
    {
        SpinLockGuard g(g_klkl_lock);
        for (int i = 0; i < KM_MAX; i++)
            if (g_km[i].used && streq(g_km[i].root, root)) return -16;   // -EBUSY
        for (int i = 0; i < KM_MAX && m < 0; i++) if (!g_km[i].used) m = i;
        if (m < 0) return -24;
        KMount* k = &g_km[m];
        k->rw = (reg.flags & KLKL_MNT_RW) != 0; k->gen = ++g_klkl_gen;
        scpy(k->label, reg.label, sizeof(k->label));
        scpy(k->root, root, sizeof(k->root)); k->rootlen = rl;
        scpy(k->device, reg.device, sizeof(k->device)); scpy(k->fstype, reg.fstype, sizeof(k->fstype));
        k->server = lead; k->server_pid = p->pid; k->made_dir = false;
        k->has_part = has_part; k->dev_idx = dev_idx; k->base = pbase; k->len = plen; k->ssz = pssz;
        memcpy(k->guid, pg, 16);
        // every field first, then the mount appears: match_mount reads without the
        // lock and a half-written root (rootlen 0) matched every path
        __atomic_store_n(&k->used, true, __ATOMIC_RELEASE);
    }
    // a kvfs directory stands at the mount point, so a listing of /mnt shows it
    // (the file manager's drive list reads /mnt)
    if (!KVFS::IsDir(root)) { KVFS::Mkdirs("/mnt"); if (KVFS::Mkdirs(root, 0755) >= 0) g_km[m].made_dir = true; }
    lfd->backend_fd = m;
    lfd->bgen = g_km[m].gen;
    SerialLogger::Log("[klkl] mounted "); SerialLogger::Log(reg.device); SerialLogger::Log(" (");
    SerialLogger::Log(reg.fstype); SerialLogger::Log(") on "); SerialLogger::Log(root);
    SerialLogger::Log(g_km[m].rw ? " rw\r\n" : " ro\r\n");
    return 0;
}

// the mount is gone (server closed /dev/klkl, or exited): fail everything in flight
static void Unmount(int m, uint32_t gen) {
    char root[48]; bool rmdir = false;
    {
        SpinLockGuard g(g_klkl_lock);
        if (m < 0 || m >= KM_MAX || !g_km[m].used || g_km[m].gen != gen) return;
        for (int i = 0; i < KR_MAX; i++) {
            KReq* r = &g_kr[i];
            if (r->mount != m) continue;
            if (r->state == KS_QUEUED || r->state == KS_TAKEN) {
                memset(&r->rep, 0, sizeof(r->rep));
                r->rep.id = r->id; r->rep.result = -5;   // -EIO
                __atomic_store_n(&r->state, KS_DONE, __ATOMIC_RELEASE);
            } else if (r->state == KS_ABANDONED) slot_free_locked(r);
        }
        scpy(root, g_km[m].root, sizeof(root));
        rmdir = g_km[m].made_dir;
        g_km[m].used = false; g_km[m].server = nullptr;
    }
    for (int i = 0; i < KR_MAX; i++) wake_key(KEY_CALL + i);
    if (rmdir) KVFS::Rmdir(root);   // only an empty dir we made
    SerialLogger::Log("[klkl] unmounted "); SerialLogger::Log(root); SerialLogger::Log("\r\n");
}

static int64_t Get(LinuxProcess* p, LinuxFd* lfd, uint64_t arg) {
    int m = lfd->backend_fd;
    if (m < 0 || m >= KM_MAX || !g_km[m].used || g_km[m].gen != lfd->bgen) return -19;
    KlklGet g;
    if (UAccess::CopyFromUser(&g, arg, sizeof(g)) != 0) return -14;
    if (!g.req_ptr || !UAccess::OutOk(g.req_ptr, sizeof(KlklRequest))) return -14;
    int slot = -1;
    {
        SpinLockGuard lk(g_klkl_lock);
        for (int i = 0; i < KR_MAX; i++)
            if (g_kr[i].state == KS_QUEUED && g_kr[i].mount == m) { slot = i; g_kr[i].state = KS_TAKEN; break; }
    }
    if (slot < 0) {
        // a signal it handles (SIGTERM at shutdown, klkl umount) ends the wait:
        // the server's handler flushes and unmounts
        if (LinuxSyscall::DriFatalPending(p) || poll_signal_deliverable(p)) return -4;
        return LinuxSyscall::DriPark((uint32_t)(KEY_SRV + m), srv_ready);
    }
    KReq* r = &g_kr[slot];
    // copy out in the server's own context; the slot is TAKEN, nobody rewrites it
    uint64_t as = p->task ? p->task->address_space : 0ull;
    bool ok = true;
    if (!user_dst_writable(p->task, p, g.req_ptr, sizeof(KlklRequest))) ok = false;
    if (ok && r->rq.op == KLKL_OP_WRITE && r->rq.len) {
        if (!g.data_ptr || r->rq.len > g.data_cap || !user_dst_writable(p->task, p, g.data_ptr, r->rq.len)) ok = false;
        else { MmUserScope _um(as); ok = user_put((void*)(uintptr_t)g.data_ptr, r->buf, r->rq.len); }
    }
    if (ok) { MmUserScope _um(as); ok = user_put((void*)(uintptr_t)g.req_ptr, &r->rq, sizeof(KlklRequest)); }
    if (!ok) {   // the server's buffers are bad: put it back for another worker
        SpinLockGuard lk(g_klkl_lock);
        if (r->state == KS_TAKEN) r->state = KS_QUEUED;
        return -14;
    }
    return 0;
}

static int64_t Put(LinuxProcess* p, LinuxFd* lfd, uint64_t arg) {
    int m = lfd->backend_fd;
    if (m < 0 || m >= KM_MAX) return -19;
    KlklPut pt; KlklReply rep;
    if (UAccess::CopyFromUser(&pt, arg, sizeof(pt)) != 0) return -14;
    if (UAccess::CopyFromUser(&rep, pt.reply_ptr, sizeof(rep)) != 0) return -14;
    int slot = -1;
    {
        SpinLockGuard lk(g_klkl_lock);
        for (int i = 0; i < KR_MAX; i++) {
            KReq* r = &g_kr[i];
            if (r->id != rep.id || r->mount != m) continue;
            if (r->state == KS_ABANDONED) { slot_free_locked(r); return -2; }
            if (r->state == KS_TAKEN) { slot = i; r->state = KS_REPLY; }   // ours while we copy
            break;
        }
    }
    if (slot < 0) return -2;
    KReq* r = &g_kr[slot];
    if (rep.dlen > KLKL_MAX_DATA) rep.dlen = KLKL_MAX_DATA;
    if (rep.dlen) {
        if (!user_span_valid(p->task, pt.data_ptr, rep.dlen)) { rep.result = -5; rep.dlen = 0; }
        else { MmUserScope _um(p->task ? p->task->address_space : 0ull); if (!user_get(r->buf, (const void*)(uintptr_t)pt.data_ptr, rep.dlen)) { rep.result = -5; rep.dlen = 0; } }
    }
    {
        SpinLockGuard lk(g_klkl_lock);
        if (r->state == KS_ABANDONED) { slot_free_locked(r); return 0; }   // the caller left meanwhile
        r->rep = rep;
        __atomic_store_n(&r->state, KS_DONE, __ATOMIC_RELEASE);
    }
    wake_key(KEY_CALL + slot);
    return 0;
}

static int64_t Parts(uint64_t arg) {
    KlklGet g;
    if (UAccess::CopyFromUser(&g, arg, sizeof(g)) != 0) return -14;
    int max = (int)(g.data_cap / sizeof(KlklPart));
    int n = 0;
    int chosen = OwnLinux::Running() ? OwnLinux::Chosen() : -1;
    OwnLinux::Found run; bool have_run = chosen >= 0 && OwnLinux::Get(chosen, &run);
    for (int i = 0; i < Installer::GetPartitionCount() && n < max; i++) {
        InstallerPartitionInfo* ip = Installer::GetPartition(i);
        if (!ip || !ip->present) continue;
        KlklPart kp; memset(&kp, 0, sizeof(kp));
        scpy(kp.name, ip->name, sizeof(kp.name));
        scpy(kp.label, ip->label, sizeof(kp.label));
        memcpy(kp.type_guid, ip->type_guid, 16);
        kp.size_bytes = ip->size_bytes;
        if (streq(ip->label, "KURONO") || streq(ip->label, "KURONO-LINUX")) kp.flags |= KLKL_PART_KURONO;
        if (ip->esp) kp.flags |= KLKL_PART_ESP;
        BlockDevice* bd = BlockDev::Get(ip->disk_index);
        bool on_nvme = bd && bd->name[0] == 'n' && bd->name[1] == 'v';
        if (on_nvme && NVMe::IsProtected(ip->start_lba, ip->sector_count ? ip->sector_count : 1)) kp.flags |= KLKL_PART_PROTECTED;
        if (have_run && on_nvme && run.lba == ip->start_lba) kp.flags |= KLKL_PART_INUSE;
        if (part_is_kurono(ip)) kp.flags |= KLKL_PART_KURONO;
        uint8_t pg[16];
        if (part_guid(ip, pg)) {
            SpinLockGuard lk(g_klkl_lock);
            if (allowed_locked(pg)) kp.flags |= KLKL_PART_ALLOWED;
            for (int mm = 0; mm < KM_MAX; mm++)
                if (g_km[mm].used && g_km[mm].has_part && guid_eq(g_km[mm].guid, pg)) kp.flags |= KLKL_PART_MOUNTED;
        }
        if (UAccess::CopyToUser(g.data_ptr + (uint64_t)n * sizeof(KlklPart), &kp, sizeof(kp)) != 0) return -14;
        n++;
    }
    return n;
}

// klkl allow / deny NAME (nvme0n1p4 or a gpt label)
static int64_t Allow(uint64_t arg, bool on) {
    KlklName kn;
    if (UAccess::CopyFromUser(&kn, arg, sizeof(kn)) != 0) return -14;
    kn.name[63] = 0;
    InstallerPartitionInfo* ip = nullptr;
    for (int i = 0; i < Installer::GetPartitionCount() && !ip; i++) {
        InstallerPartitionInfo* q = Installer::GetPartition(i);
        if (q && q->present && (streq(q->name, kn.name) || (q->label[0] && streq(q->label, kn.name)))) ip = q;
    }
    if (!ip) return -2;
    uint8_t g[16];
    if (!part_guid(ip, g)) return -22;
    if (on) {
        if (part_is_kurono(ip) || !part_rw_kind(ip)) return -13;
        if (part_in_use(ip)) return -16;
        // always its own prompt: the /dev/klkl open just granted this process a
        // window in which Authorize would pass silently
        AdminGate::ForgetProcess(LinuxSyscall::GetCurrentIndex());
        char d[120]; int k = 0;
        const char* a = "let the Linux kernel library write "; for (int i = 0; a[i] && k < 100; i++) d[k++] = a[i];
        for (int i = 0; ip->name[i] && k < 116; i++) d[k++] = ip->name[i];
        d[k] = 0;
        if (!AdminGate::Authorize("allow writes to a Linux partition", d)) return -1;
    }
    SpinLockGuard lk(g_klkl_lock);
    int freei = -1;
    for (int i = 0; i < KA_MAX; i++) {
        if (g_allow_used[i] && guid_eq(g_allow[i], g)) { if (!on) g_allow_used[i] = false; return 0; }
        if (!g_allow_used[i] && freei < 0) freei = i;
    }
    if (!on) return 0;
    if (freei < 0) return -28;
    memcpy(g_allow[freei], g, 16); g_allow_used[freei] = true;
    SerialLogger::Log("[klkl] writes allowed for "); SerialLogger::Log(ip->name); SerialLogger::Log("\r\n");
    return 0;
}

// klkl umount LABEL: the server gets SIGTERM; its handler flushes and unmounts
static int64_t Umount(uint64_t arg) {
    KlklName kn;
    if (UAccess::CopyFromUser(&kn, arg, sizeof(kn)) != 0) return -14;
    kn.name[63] = 0;
    uint32_t pid = 0;
    {
        SpinLockGuard lk(g_klkl_lock);
        for (int m = 0; m < KM_MAX; m++) if (g_km[m].used && streq(g_km[m].label, kn.name)) pid = g_km[m].server_pid;
    }
    if (!pid) return -2;
    LinuxProcess* sp = lp_find_pid((int)pid);
    int idx = sp ? LinuxSyscall::SlotOf(sp) : -1;
    if (idx < 0) return -3;
    LinuxSyscall::PostSignalIdx(idx, 15);
    return 0;
}

// the write grant: may the current task write this block fd's window past the
// foreign / protect lists? only the server of a read-write mount bound to
// exactly this window, on an nvme disk, while the partition is still allowed
// and My Linux does not run it. lo/end in device lbas.
bool WriteGrant(const BlkFd* b, Process* cur, uint64_t* lo, uint64_t* end) {
    if (!b || !cur) return false;
    Process* lead = region_owner(cur); if (!lead) lead = cur;
    BlockDevice* bd = BlockDev::Get(b->dev_idx);
    if (!bd || !(bd->name[0] == 'n' && bd->name[1] == 'v')) return false;
    uint32_t ssz = b->ssz ? b->ssz : 512;
    SpinLockGuard lk(g_klkl_lock);
    for (int m = 0; m < KM_MAX; m++) {
        KMount* k = &g_km[m];
        if (!k->used || !k->rw || !k->has_part || k->server != lead) continue;
        if (k->dev_idx != b->dev_idx || k->base != b->base || k->len != b->len) continue;
        if (!allowed_locked(k->guid)) return false;
        *lo = b->base / ssz; *end = (b->base + b->len) / ssz;
        return true;
    }
    return false;
}

void TaskGone(Process* t) {
    if (!t) return;
    int dead[KM_MAX]; uint32_t dgen[KM_MAX]; int nd = 0;
    {
        SpinLockGuard g(g_klkl_lock);
        for (int i = 0; i < KR_MAX; i++) {
            KReq* r = &g_kr[i];
            if (r->caller != t) continue;
            if (r->state == KS_TAKEN || r->state == KS_REPLY || r->state == KS_ABANDONED) r->state = KS_ABANDONED;
            else if (r->state != KS_FILL) slot_free_locked(r);
            r->caller = nullptr;
        }
        for (int m = 0; m < KM_MAX; m++)
            if (g_km[m].used && g_km[m].server == t) { dead[nd] = m; dgen[nd] = g_km[m].gen; nd++; }
    }
    for (int i = 0; i < nd; i++) Unmount(dead[i], dgen[i]);
}

}  // namespace Klkl

namespace lsx {
void klkl_task_gone(Process* t) { Klkl::TaskGone(t); }

// the kernel's own view, for the shell's mount and umount
bool klkl_find_mount(const char* device, char* root, int max) {
    SpinLockGuard lk(g_klkl_lock);
    for (int m = 0; m < KM_MAX; m++) {
        if (!g_km[m].used || !streq(g_km[m].device, device)) continue;
        scpy(root, g_km[m].root, max);
        return true;
    }
    return false;
}
bool klkl_stop_mount(const char* root) {
    uint32_t pid = 0;
    {
        SpinLockGuard lk(g_klkl_lock);
        for (int m = 0; m < KM_MAX; m++) if (g_km[m].used && streq(g_km[m].root, root)) pid = g_km[m].server_pid;
    }
    LinuxProcess* sp = pid ? lp_find_pid((int)pid) : nullptr;
    const int idx = sp ? LinuxSyscall::SlotOf(sp) : -1;
    if (idx < 0) return false;
    LinuxSyscall::PostSignalIdx(idx, 15);
    return true;
}
bool klkl_write_grant(const BlkFd* b, Process* cur, uint64_t* lo, uint64_t* end) { return Klkl::WriteGrant(b, cur, lo, end); }
// ask once and let a Linux partition be written through klkl this boot
bool klkl_allow_name(const char* name) {
    if (!name || !name[0]) return false;
    InstallerPartitionInfo* ip = nullptr;
    for (int i = 0; i < Installer::GetPartitionCount() && !ip; i++) {
        InstallerPartitionInfo* q = Installer::GetPartition(i);
        if (q && q->present && (streq(q->name, name) || (q->label[0] && streq(q->label, name)))) ip = q;
    }
    if (!ip) return false;
    if (part_is_kurono(ip) || !part_rw_kind(ip)) return false;
    if (part_in_use(ip)) return false;
    uint8_t g[16];
    if (!part_guid(ip, g)) return false;
    {
        SpinLockGuard lk(g_klkl_lock);
        if (allowed_locked(g)) return true;
    }
    char d[120]; int k = 0;
    const char* a = "let the Linux kernel library write ";
    for (int i = 0; a[i] && k < 100; i++) d[k++] = a[i];
    for (int i = 0; ip->name[i] && k < 116; i++) d[k++] = ip->name[i];
    d[k] = 0;
    if (!AdminGate::AuthorizeUser("mount My Linux read-write", d)) return false;
    SpinLockGuard lk(g_klkl_lock);
    int freei = -1;
    for (int i = 0; i < KA_MAX; i++) {
        if (g_allow_used[i] && guid_eq(g_allow[i], g)) return true;
        if (!g_allow_used[i] && freei < 0) freei = i;
    }
    if (freei < 0) return false;
    memcpy(g_allow[freei], g, 16); g_allow_used[freei] = true;
    SerialLogger::Log("[klkl] writes allowed for "); SerialLogger::Log(ip->name); SerialLogger::Log("\r\n");
    return true;
}
// a read-write LKL mount holds the partition starting at lba of an nvme disk (My Linux must not start on it)
bool klkl_holds_lba(uint64_t lba) {
    SpinLockGuard lk(g_klkl_lock);
    for (int m = 0; m < KM_MAX; m++)
        if (g_km[m].used && g_km[m].has_part && g_km[m].ssz && g_km[m].base / g_km[m].ssz == lba) return true;
    return false;
}
}

// the x86_64 intercept
namespace {

// linux struct stat (x86_64, 144 bytes) from the wire stat
void fill_stat(uint8_t* o, const KlklStat* s, int m) {
    memset(o, 0, 144);
    *(uint64_t*)(o + 0)  = 0x4B4C0000u + (uint32_t)m;   // st_dev: one per mount
    *(uint64_t*)(o + 8)  = s->ino;
    *(uint64_t*)(o + 16) = s->nlink;
    *(uint32_t*)(o + 24) = s->mode;
    *(uint32_t*)(o + 28) = s->uid;
    *(uint32_t*)(o + 32) = s->gid;
    *(int64_t*)(o + 48)  = (int64_t)s->size;
    *(int64_t*)(o + 56)  = s->blksize ? s->blksize : 4096;
    *(int64_t*)(o + 64)  = (int64_t)s->blocks;
    *(int64_t*)(o + 72)  = s->atime_s; *(int64_t*)(o + 80)  = s->atime_ns;
    *(int64_t*)(o + 88)  = s->mtime_s; *(int64_t*)(o + 96)  = s->mtime_ns;
    *(int64_t*)(o + 104) = s->ctime_s; *(int64_t*)(o + 112) = s->ctime_ns;
}

void fill_statx(LinuxStatx* x, const KlklStat* s, int m) {
    memset(x, 0, sizeof(*x));
    x->stx_mask = 0x7FF;   // STATX_BASIC_STATS
    x->stx_blksize = s->blksize ? s->blksize : 4096;
    x->stx_nlink = s->nlink; x->stx_uid = s->uid; x->stx_gid = s->gid;
    x->stx_mode = (uint16_t)s->mode; x->stx_ino = s->ino; x->stx_size = s->size; x->stx_blocks = s->blocks;
    x->stx_atime.tv_sec = s->atime_s; x->stx_atime.tv_nsec = s->atime_ns;
    x->stx_mtime.tv_sec = s->mtime_s; x->stx_mtime.tv_nsec = s->mtime_ns;
    x->stx_ctime.tv_sec = s->ctime_s; x->stx_ctime.tv_nsec = s->ctime_ns;
    x->stx_btime = x->stx_mtime;
    x->stx_dev_major = 0x4B4C; x->stx_dev_minor = (uint32_t)m;
}

}  // namespace

// path of an fd that is a klkl file/dir, or null
static bool klkl_fd(LinuxProcess* p, int fd, int* m, const char** rel) {
    if (!p || fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open || p->fds[fd].type != LFD_KLKL) return false;
    int mm = p->fds[fd].backend_fd;
    *rel = "/";
    // an fd of a mount that is gone, or of an older mount in the same slot: -ENODEV,
    // never the new mount's partition
    if (mm < 0 || mm >= KM_MAX || !__atomic_load_n(&g_km[mm].used, __ATOMIC_ACQUIRE) || g_km[mm].gen != p->fds[fd].bgen) { *m = -1; return true; }
    *m = mm;
    *rel = fd_path(&p->fds[fd]) + g_km[mm].rootlen;
    if (!**rel) *rel = "/";
    return true;
}

bool LinuxSyscall::KlklLive() {
    for (int m = 0; m < KM_MAX; m++) if (__atomic_load_n(&g_km[m].used, __ATOMIC_RELAXED)) return true;
    return false;
}

// fold "." and ".." components of an absolute path in place ("/a/b/.." -> "/a")
static void norm_path(char* s) {
    PathBuf ob(KLKL_MAX_PATH);   // windows paths are long, 256 cut a 248 byte name
    if (!ob.ok()) return;
    char* out = ob;
    int o = 0;
    int i = 0;
    while (s[i]) {
        while (s[i] == '/') i++;
        if (!s[i]) break;
        int b = i;
        while (s[i] && s[i] != '/') i++;
        int n = i - b;
        if (n == 1 && s[b] == '.') continue;
        if (n == 2 && s[b] == '.' && s[b + 1] == '.') {
            while (o > 0 && out[o - 1] != '/') o--;
            if (o > 0) o--;   // the slash before it
            continue;
        }
        if (o + 1 + n >= KLKL_MAX_PATH) break;
        out[o++] = '/';
        for (int k = 0; k < n; k++) out[o++] = s[b + k];
    }
    if (!o) out[o++] = '/';
    out[o] = 0;
    for (int k = 0; k <= o; k++) s[k] = out[k];
}

// copy a user path and resolve it; dirfd-relative paths under a klkl dir fd are
// joined here (the generic *at() calls resolve against the cwd only).
bool LinuxSyscall::KlklPath(LinuxProcess* p, int dirfd, uint64_t upath, char* resolved, int cap, int* m, const char** rel) {
    PathBuf raw(KLKL_MAX_PATH), j(KLKL_MAX_PATH);
    if (!raw.ok() || !j.ok()) return false;
    int64_t n = UAccess::StrNCopyFromUser(raw, upath, KLKL_MAX_PATH);
    if (n <= 0 || n >= KLKL_MAX_PATH - 1) return false;
    // a relative path of an *at() call is relative to its dirfd, any kind: the
    // generic resolve would use the cwd, and a cwd inside a mount then sent
    // unlinkat(dirfd_of_/tmp/x, "foo") to the linux partition
    const char* src = raw;
    if (raw[0] != '/' && dirfd >= 0 && dirfd < LINUX_MAX_FDS && p->fds[dirfd].open && fd_path(&p->fds[dirfd])[0] == '/') {
        int k = 0;
        for (const char* s = fd_path(&p->fds[dirfd]); *s && k < KLKL_MAX_PATH - 12; s++) j[k++] = *s;
        j[k++] = '/';
        for (const char* s = raw; *s && k < KLKL_MAX_PATH - 2; s++) j[k++] = *s;
        j[k] = 0;
        src = j;
    } else if (raw[0] != '/' && dirfd >= 0) {
        return false;   // a dirfd with no path: the generic code decides
    }
    int sl = 0; while (src[sl]) sl++;
    if (sl >= cap - 8) {
        // too long for the paths a request holds: never a silently cut path.
        // -ENAMETOOLONG when it is under a mount
        char pre[256]; int k = 0;
        for (; k < 250 && src[k]; k++) pre[k] = src[k];
        pre[k] = 0;
        if (src[0] != '/') return false;
        const char* r2; int mm = match_mount(pre, &r2);
        if (mm < 0) return false;
        *m = -2; *rel = "/"; return true;
    }
    if (ResolvePath(src, resolved, cap, p) < 0) return false;
    int rl = 0; while (resolved[rl]) rl++;
    norm_path(resolved);   // "/mnt/X/.." is /mnt, not a request to the server
    *m = match_mount(resolved, rel);
    if (*m >= 0 && rl >= cap - 2) { *m = -2; *rel = "/"; }   // the resolve filled the buffer: maybe cut
    return *m >= 0 || *m == -2;
}

// one request for this syscall, run to completion or parked. returns true when
// the syscall's result is final in *ret (out/olen: reply data copied to a kernel
// buffer of the caller's choosing).
static bool klkl_do(LinuxProcess* p, int m, KlklRequest* w, uint64_t wsrc, uint64_t wlen,
                    KlklReply* rep, void* out, uint64_t ocap, uint64_t uout, int64_t* ret) {
    int slot = -1; const uint8_t* data = nullptr;
    if (!Klkl::Run(p, m, w, wsrc, wlen, &slot, rep, &data, ret)) return false;
    uint64_t dl = rep->dlen;
    if (dl > KLKL_MAX_DATA) dl = KLKL_MAX_DATA;
    *ret = rep->result;
    if (out) {
        memset(out, 0, (size_t)ocap);
        if (dl) memcpy(out, data, (size_t)(dl < ocap ? dl : ocap));
        // a stat-shaped answer must be whole: a short one would hand out zeros as
        // a file's mode and size
        if (*ret >= 0 && dl < ocap && (w->op == KLKL_OP_GETATTR || w->op == KLKL_OP_OPEN || w->op == KLKL_OP_STATFS)) *ret = -5;
    }
    if (uout && dl && rep->result > 0) {
        uint64_t n = dl < ocap ? dl : ocap;
        if ((uint64_t)rep->result < n) n = (uint64_t)rep->result;
        Process* t = p->task;
        // checked at copy time (the caller parked since the syscall began): every
        // page present and writable, or -EFAULT, never a ring-0 fault
        if (!user_dst_writable(t, p, uout, n)) *ret = -14;
        else { MmUserScope _um(t ? t->address_space : 0ull); if (!user_put((void*)(uintptr_t)uout, data, n)) *ret = -14; }
    }
    Klkl::Release(slot);
    return true;
}

static void req_init(KlklRequest* w, uint32_t op, const char* rel) {
    memset(w, 0, sizeof(*w));
    w->op = op;
    scpy(w->path, rel, KLKL_MAX_PATH);
}

// stat into a user struct stat / statx
static int64_t klkl_stat_common(LinuxProcess* p, int m, const char* rel, uint64_t ubuf, bool statx, int64_t* pr) {
    KlklRequest w; req_init(&w, KLKL_OP_GETATTR, rel);
    KlklReply rep; KlklStat st; int64_t ret;
    if (!klkl_do(p, m, &w, 0, 0, &rep, &st, sizeof(st), 0, &ret)) { *pr = ret; return 1; }
    if (ret < 0) { *pr = ret; return 1; }
    if (statx) {
        LinuxStatx x; fill_statx(&x, &st, m);
        *pr = UAccess::CopyToUser(ubuf, &x, sizeof(x)) ? -14 : 0;
    } else {
        uint8_t o[144]; fill_stat(o, &st, m);
        *pr = UAccess::CopyToUser(ubuf, o, sizeof(o)) ? -14 : 0;
    }
    return 1;
}

// the intercept. true: this syscall was a klkl one and *ret is its result.
bool LinuxSyscall::KlklX64(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5, int64_t* ret) {
    (void)a5;
    LinuxProcess* p = Current();
    if (!p || !p->task) return false;
    PathBuf res(KLKL_MAX_PATH), res2(KLKL_MAX_PATH);
    if (!res.ok() || !res2.ok()) return false; const char* rel = nullptr; const char* rel2 = nullptr; int m = -1, m2 = -1;
    KlklRequest w; KlklReply rep;
    switch (nr) {
    // /dev/klkl, the server handle
    case 2: case 257: {   // open / openat (also /dev/klkl)
        uint64_t up = nr == 2 ? a0 : a1; uint32_t fl = (uint32_t)(nr == 2 ? a1 : a2); uint32_t mode = (uint32_t)(nr == 2 ? a2 : a3);
        int dirfd = nr == 2 ? -100 : (int)a0;
        char raw[32];
        int64_t rn = UAccess::StrNCopyFromUser(raw, up, (int)sizeof(raw));
        if (rn > 0 && rn < (int64_t)sizeof(raw) && streq(raw, "/dev/klkl")) {
            if (!klkl_enabled()) return false;
            if (!AdminGate::Authorize("mount a partition", "serve a filesystem on /mnt with the Linux kernel library")) { *ret = -1; return true; }
            int fd = AllocFd(p);
            if (fd < 0) { *ret = -24; return true; }
            LinuxFd* l = &p->fds[fd];
            fd_clear(l);
            fd_set_path(l, "/dev/klkl");
            l->type = LFD_KLKLDEV; l->backend_fd = -1; l->flags = fl; l->open = true;
            *ret = fd; return true;
        }
        if (!KlklLive() || !KlklPath(p, dirfd, up, res, KLKL_MAX_PATH, &m, &rel)) return false;
        req_init(&w, KLKL_OP_OPEN, rel); w.flags = fl; w.mode = mode;
        KlklStat st;
        if (!klkl_do(p, m, &w, 0, 0, &rep, &st, sizeof(st), 0, ret)) return true;
        if (*ret < 0) return true;
        int fd = AllocFd(p);
        if (fd < 0) { *ret = -24; return true; }
        LinuxFd* l = &p->fds[fd];
        fd_clear(l);
        fd_set_path(l, res);
        l->type = LFD_KLKL; l->backend_fd = m; l->bgen = g_km[m].gen;
        l->flags = fl; l->offset = 0; l->open = true;
        if (fl & 0x80000) { SpinLockGuard g(fdt_hdr(p->fds)->lock); if (l->open) l->flags |= L_FD_CLOEXEC; }   // O_CLOEXEC
        *ret = fd; return true;
    }
    case 16: {   // ioctl
        int fd = (int)a0;
        if (fd < 0 || fd >= LINUX_MAX_FDS || !p->fds[fd].open) return false;
        LinuxFd* l = &p->fds[fd];
        if (l->type == LFD_KLKL) { *ret = -25; return true; }   // -ENOTTY
        if (l->type != LFD_KLKLDEV) return false;
        uint32_t cmd = (uint32_t)a1;
        if (cmd == KLKL_IOC_REGISTER) *ret = Klkl::Register(p, l, a2);
        else if (cmd == KLKL_IOC_GET) *ret = Klkl::Get(p, l, a2);
        else if (cmd == KLKL_IOC_PUT) *ret = Klkl::Put(p, l, a2);
        else if (cmd == KLKL_IOC_PARTS) *ret = Klkl::Parts(a2);
        else if (cmd == KLKL_IOC_ALLOW) *ret = Klkl::Allow(a2, true);
        else if (cmd == KLKL_IOC_DENY) *ret = Klkl::Allow(a2, false);
        else if (cmd == KLKL_IOC_UMOUNT) *ret = Klkl::Umount(a2);
        else *ret = -25;
        return true;
    }
    case 3: {   // close: the server's handle ends its mount, then the generic close
        int fd = (int)a0;
        int bm = (fd >= 0 && fd < LINUX_MAX_FDS && p->fds[fd].open && p->fds[fd].type == LFD_KLKLDEV) ? p->fds[fd].backend_fd : -1;
        Process* lead = region_owner(p->task); if (!lead) lead = p->task;
        // only the server's own close ends its mount: a forked child closing its
        // inherited copy must not
        if (bm >= 0 && bm < KM_MAX && g_km[bm].server == lead) {
            Klkl::Unmount(p->fds[fd].backend_fd, p->fds[fd].bgen);
            p->fds[fd].backend_fd = -1;
        }
        return false;
    }
    default: break;
    }
    if (!KlklLive()) return false;
    switch (nr) {
    // fd calls on a klkl file
    case 0: case 17: {   // read / pread64
        int fd = (int)a0;
        if (!klkl_fd(p, fd, &m, &rel)) return false;
        LinuxFd* l = &p->fds[fd];
        if ((l->flags & 3) == 1) { *ret = -9; return true; }   // O_WRONLY
        if (!UAccess::OutOk(a1, a2)) { *ret = -14; return true; }
        req_init(&w, KLKL_OP_READ, rel);
        w.off = nr == 17 ? a3 : l->offset;
        w.len = a2 < KLKL_MAX_DATA ? a2 : KLKL_MAX_DATA;
        if (!klkl_do(p, m, &w, 0, 0, &rep, nullptr, w.len, a1, ret)) return true;
        if (*ret > 0 && nr == 0) l->offset += (uint64_t)*ret;
        return true;
    }
    case 1: case 18: {   // write / pwrite64
        int fd = (int)a0;
        if (!klkl_fd(p, fd, &m, &rel)) return false;
        LinuxFd* l = &p->fds[fd];
        if ((l->flags & 3) == 0) { *ret = -9; return true; }   // O_RDONLY
        if (m < 0) { *ret = -19; return true; }
        if (!g_km[m].rw) { *ret = -30; return true; }          // -EROFS
        if (!UAccess::AccessOk(a1, a2)) { *ret = -14; return true; }
        req_init(&w, KLKL_OP_WRITE, rel);
        uint64_t off = nr == 18 ? a3 : l->offset;
        const bool app = nr == 1 && (l->flags & 0x400);   // O_APPEND: one atomic request in the server
        if (app) { w.flags = KLKL_WRITE_APPEND; off = 0; }
        w.off = off; w.len = a2 < KLKL_MAX_DATA ? a2 : KLKL_MAX_DATA;
        if (!klkl_do(p, m, &w, a1, w.len, &rep, nullptr, 0, 0, ret)) return true;
        if (*ret > 0 && nr == 1) l->offset = app ? rep.off : off + (uint64_t)*ret;
        return true;
    }
    case 19: case 20: {   // readv / writev: the first non-empty iovec (a short count is legal)
        int fd = (int)a0;
        if (!klkl_fd(p, fd, &m, &rel)) return false;
        for (uint64_t i = 0; i < a2 && i < 1024; i++) {
            uint64_t v[2];
            if (UAccess::CopyFromUser(v, a1 + i * 16, 16)) { *ret = -14; return true; }
            if (!v[1]) continue;
            return KlklX64(nr == 19 ? 0 : 1, a0, v[0], v[1], 0, 0, 0, ret);
        }
        *ret = 0; return true;
    }
    case 8: {   // lseek
        int fd = (int)a0;
        if (!klkl_fd(p, fd, &m, &rel)) return false;
        LinuxFd* l = &p->fds[fd];
        int64_t base;
        if (a2 == 0) base = 0;
        else if (a2 == 1) base = (int64_t)l->offset;
        else if (a2 == 2) {
            req_init(&w, KLKL_OP_GETATTR, rel); KlklStat st;
            if (!klkl_do(p, m, &w, 0, 0, &rep, &st, sizeof(st), 0, ret)) return true;
            if (*ret < 0) return true;
            base = (int64_t)st.size;
        } else { *ret = -22; return true; }
        int64_t np = base + (int64_t)a1;
        if (np < 0) { *ret = -22; return true; }
        l->offset = (uint64_t)np;
        *ret = np; return true;
    }
    case 5: {   // fstat
        if (!klkl_fd(p, (int)a0, &m, &rel)) return false;
        klkl_stat_common(p, m, rel, a1, false, ret);
        return true;
    }
    case 217: {   // getdents64
        int fd = (int)a0;
        if (!klkl_fd(p, fd, &m, &rel)) return false;
        LinuxFd* l = &p->fds[fd];
        if (l->offset == ~0ull) { *ret = 0; return true; }   // the end was reached
        if (!UAccess::OutOk(a1, a2)) { *ret = -14; return true; }
        // a linux dirent is at most 1.5x a wire dirent: ask for 2/3 of the room
        uint64_t cap = (a2 * 2) / 3; if (cap > KLKL_MAX_DATA) cap = KLKL_MAX_DATA;
        if (cap < 280) { *ret = -22; return true; }
        req_init(&w, KLKL_OP_READDIR, rel); w.off = l->offset; w.len = cap;
        int slot = -1; const uint8_t* data = nullptr;
        if (!Klkl::Run(p, m, &w, 0, 0, &slot, &rep, &data, ret)) return true;
        int64_t r = rep.result;
        uint64_t out = 0;
        if (r >= 0) {
            uint64_t kbsz = a2 < KLKL_MAX_DATA * 2 ? a2 : KLKL_MAX_DATA * 2;
            uint8_t* kb = (uint8_t*)KernelHeap::Alloc(kbsz);
            uint64_t dl = rep.dlen < KLKL_MAX_DATA ? rep.dlen : KLKL_MAX_DATA;
            if (!kb) r = -12;
            else {
                // every record checked against the server's answer and the bounce:
                // a lying server must not write past either
                for (uint64_t o = 0; o + sizeof(KlklDirent) <= dl; ) {
                    const KlklDirent* d = (const KlklDirent*)(data + o);
                    if (d->reclen < sizeof(KlklDirent) || o + d->reclen > dl) break;
                    if (sizeof(KlklDirent) + (uint64_t)d->namelen + 1 > d->reclen) break;
                    uint16_t rl = (uint16_t)((19 + d->namelen + 1 + 7) & ~7);
                    if (out + rl > kbsz) break;
                    uint8_t* e = kb + out;
                    memset(e, 0, rl);
                    *(uint64_t*)(e + 0) = d->ino;
                    *(int64_t*)(e + 8) = (int64_t)rep.off;
                    *(uint16_t*)(e + 16) = rl;
                    e[18] = d->type;
                    memcpy(e + 19, d->name, d->namelen);
                    out += rl;
                    o += d->reclen;
                }
                if (out && !user_dst_writable(p->task, p, a1, out)) { out = 0; r = -14; }
                if (out) { MmUserScope _um(p->task->address_space); if (!user_put((void*)(uintptr_t)a1, kb, out)) { out = 0; r = -14; } }
                KernelHeap::Free(kb);
                if (r >= 0) { l->offset = rep.off ? rep.off : ~0ull; r = (int64_t)out; }
            }
        }
        Klkl::Release(slot);
        *ret = r; return true;
    }
    case 77: {   // ftruncate
        int fd = (int)a0;
        if (!klkl_fd(p, fd, &m, &rel)) return false;
        req_init(&w, KLKL_OP_TRUNCATE, rel); w.off = a1;
        klkl_do(p, m, &w, 0, 0, &rep, nullptr, 0, 0, ret);
        return true;
    }
    case 74: case 75: {   // fsync / fdatasync
        if (!klkl_fd(p, (int)a0, &m, &rel)) return false;
        req_init(&w, KLKL_OP_FSYNC, rel);
        klkl_do(p, m, &w, 0, 0, &rep, nullptr, 0, 0, ret);
        return true;
    }
    case 138: {   // fstatfs
        if (!klkl_fd(p, (int)a0, &m, &rel)) return false;
        a0 = 0; // fall into the statfs reply with this mount
        req_init(&w, KLKL_OP_STATFS, "/"); KlklStatfs sf;
        if (!klkl_do(p, m, &w, 0, 0, &rep, &sf, sizeof(sf), 0, ret)) return true;
        if (*ret < 0) return true;
        uint64_t o[15]; memset(o, 0, sizeof(o));
        o[0] = sf.fstype_magic; o[1] = sf.bsize; o[2] = sf.blocks; o[3] = sf.bfree; o[4] = sf.bavail;
        o[5] = sf.files; o[6] = sf.ffree; o[8] = sf.namelen; o[9] = sf.bsize;
        *ret = UAccess::CopyToUser(a1, o, 120) ? -14 : 0;
        return true;
    }
    case 9: {   // mmap of a klkl file: not supported
        int fd = (int)a4;
        if ((a3 & 0x20) || !klkl_fd(p, fd, &m, &rel)) return false;   // MAP_ANONYMOUS
        *ret = -19; return true;
    }
    case 40: case 326: case 275: {   // sendfile / copy_file_range / splice: callers fall back to read/write
        int fi = nr == 40 ? (int)a1 : (int)a0;
        int fo = nr == 40 ? (int)a0 : (int)a2;
        if (!klkl_fd(p, fi, &m, &rel) && !klkl_fd(p, fo, &m, &rel)) return false;
        *ret = nr == 326 ? -18 : -22; return true;
    }
    // path calls
    case 4: case 6: {   // stat / lstat
        if (!KlklPath(p, -100, a0, res, KLKL_MAX_PATH, &m, &rel)) return false;
        klkl_stat_common(p, m, rel, a1, false, ret);
        return true;
    }
    case 262: {   // newfstatat(dirfd, path, buf, flags)
        if ((a3 & 0x1000) && klkl_fd(p, (int)a0, &m, &rel)) {   // AT_EMPTY_PATH on a klkl fd
            char c0 = 0;
            if (!a1 || (UAccess::CopyFromUser(&c0, a1, 1) == 0 && c0 == 0)) { klkl_stat_common(p, m, rel, a2, false, ret); return true; }
        }
        if (!KlklPath(p, (int)a0, a1, res, KLKL_MAX_PATH, &m, &rel)) return false;
        klkl_stat_common(p, m, rel, a2, false, ret);
        return true;
    }
    case 332: {   // statx(dirfd, path, flags, mask, buf)
        if ((a2 & 0x1000) && klkl_fd(p, (int)a0, &m, &rel)) {
            char c0 = 0;
            if (!a1 || (UAccess::CopyFromUser(&c0, a1, 1) == 0 && c0 == 0)) { klkl_stat_common(p, m, rel, a4, true, ret); return true; }
        }
        if (!KlklPath(p, (int)a0, a1, res, KLKL_MAX_PATH, &m, &rel)) return false;
        klkl_stat_common(p, m, rel, a4, true, ret);
        return true;
    }
    case 21: case 269: case 439: {   // access / faccessat / faccessat2
        uint64_t up = nr == 21 ? a0 : a1; uint32_t mode = (uint32_t)(nr == 21 ? a1 : a2);
        if (!KlklPath(p, nr == 21 ? -100 : (int)a0, up, res, KLKL_MAX_PATH, &m, &rel)) return false;
        req_init(&w, KLKL_OP_GETATTR, rel); KlklStat st;
        if (!klkl_do(p, m, &w, 0, 0, &rep, &st, sizeof(st), 0, ret)) return true;
        if (*ret < 0) return true;
        *ret = ((mode & 2) && !g_km[m].rw) ? -30 : 0;
        return true;
    }
    case 80: {   // chdir
        if (!KlklPath(p, -100, a0, res, KLKL_MAX_PATH, &m, &rel)) return false;
        req_init(&w, KLKL_OP_GETATTR, rel); KlklStat st;
        if (!klkl_do(p, m, &w, 0, 0, &rep, &st, sizeof(st), 0, ret)) return true;
        if (*ret < 0) return true;
        if ((st.mode & 0170000) != 0040000) { *ret = -20; return true; }
        scpy(p->cwd, res, sizeof(p->cwd));
        *ret = 0; return true;
    }
    case 81: {   // fchdir
        int fd = (int)a0;
        if (!klkl_fd(p, fd, &m, &rel)) return false;
        scpy(p->cwd, fd_path(&p->fds[fd]), sizeof(p->cwd));
        *ret = 0; return true;
    }
    case 83: case 258: {   // mkdir / mkdirat
        uint64_t up = nr == 83 ? a0 : a1; uint32_t mode = (uint32_t)(nr == 83 ? a1 : a2);
        if (!KlklPath(p, nr == 83 ? -100 : (int)a0, up, res, KLKL_MAX_PATH, &m, &rel)) return false;
        req_init(&w, KLKL_OP_MKDIR, rel); w.mode = mode;
        klkl_do(p, m, &w, 0, 0, &rep, nullptr, 0, 0, ret);
        return true;
    }
    case 84: case 87: case 263: {   // rmdir / unlink / unlinkat
        uint64_t up = nr == 263 ? a1 : a0;
        if (!KlklPath(p, nr == 263 ? (int)a0 : -100, up, res, KLKL_MAX_PATH, &m, &rel)) return false;
        bool dir = nr == 84 || (nr == 263 && (a2 & 0x200));
        req_init(&w, dir ? KLKL_OP_RMDIR : KLKL_OP_UNLINK, rel);
        klkl_do(p, m, &w, 0, 0, &rep, nullptr, 0, 0, ret);
        return true;
    }
    case 82: case 264: case 316: {   // rename / renameat / renameat2
        uint64_t u1 = nr == 82 ? a0 : a1, u2 = nr == 82 ? a1 : a3;
        int d1 = nr == 82 ? -100 : (int)a0, d2 = nr == 82 ? -100 : (int)a2;
        bool h1 = KlklPath(p, d1, u1, res, KLKL_MAX_PATH, &m, &rel);
        bool h2 = KlklPath(p, d2, u2, res2, KLKL_MAX_PATH, &m2, &rel2);
        if (!h1 && !h2) return false;
        if (!h1 || !h2 || m != m2) { *ret = -18; return true; }   // -EXDEV: mv copies
        if (nr == 316 && a4) { *ret = -22; return true; }         // RENAME_* flags
        req_init(&w, KLKL_OP_RENAME, rel); scpy(w.path2, rel2, KLKL_MAX_PATH);
        klkl_do(p, m, &w, 0, 0, &rep, nullptr, 0, 0, ret);
        return true;
    }
    case 76: {   // truncate
        if (!KlklPath(p, -100, a0, res, KLKL_MAX_PATH, &m, &rel)) return false;
        req_init(&w, KLKL_OP_TRUNCATE, rel); w.off = a1;
        klkl_do(p, m, &w, 0, 0, &rep, nullptr, 0, 0, ret);
        return true;
    }
    case 89: case 267: {   // readlink / readlinkat
        uint64_t up = nr == 89 ? a0 : a1, ub = nr == 89 ? a1 : a2, bs = nr == 89 ? a2 : a3;
        if (!KlklPath(p, nr == 89 ? -100 : (int)a0, up, res, KLKL_MAX_PATH, &m, &rel)) return false;
        if (!UAccess::OutOk(ub, bs)) { *ret = -14; return true; }
        req_init(&w, KLKL_OP_READLINK, rel);
        klkl_do(p, m, &w, 0, 0, &rep, nullptr, bs < 4096 ? bs : 4096, ub, ret);
        return true;
    }
    case 137: {   // statfs
        if (!KlklPath(p, -100, a0, res, KLKL_MAX_PATH, &m, &rel)) return false;
        req_init(&w, KLKL_OP_STATFS, "/"); KlklStatfs sf;
        if (!klkl_do(p, m, &w, 0, 0, &rep, &sf, sizeof(sf), 0, ret)) return true;
        if (*ret < 0) return true;
        uint64_t o[15]; memset(o, 0, sizeof(o));
        o[0] = sf.fstype_magic; o[1] = sf.bsize; o[2] = sf.blocks; o[3] = sf.bfree; o[4] = sf.bavail;
        o[5] = sf.files; o[6] = sf.ffree; o[8] = sf.namelen; o[9] = sf.bsize;
        *ret = UAccess::CopyToUser(a1, o, 120) ? -14 : 0;
        return true;
    }
    default:
        return false;
    }
}

// end of file.
