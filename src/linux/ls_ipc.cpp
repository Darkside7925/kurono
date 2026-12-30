// system v shared memory, semaphores and message queues. the three tables are bounded and behind
// one leaf spinlock, and nothing sleeps or copies to user under it. blocked waits park like
// other fd waits and retry on a timer.
#include "ls_internal.h"
#include "../system/limits.h"
#include "ls_ipc.h"
#include "../kernel/time.h"

namespace lsx {
namespace {

constexpr int IPC_MNI      = 64;          // segments, sets and queues
constexpr int SHM_ATTACH   = 256;
constexpr uint64_t SHM_MAX = 64ull << 20;
constexpr int SEM_MSL      = 64;
constexpr int SEM_OPM      = 64;
constexpr int SEM_VMX      = 32767;
constexpr int UNDO_MAX     = 128;
constexpr int WAIT_MAX     = 128;
constexpr uint64_t MSG_MAXB = 8192;       // one message
constexpr uint64_t MSG_MNB  = 16384;      // one queue

constexpr int K_IPC_CREAT = 01000, K_IPC_EXCL = 02000, K_IPC_NOWAIT = 04000;
constexpr int K_IPC_RMID = 0, K_IPC_SET = 1, K_IPC_STAT = 2;

struct Perm { int32_t key; uint32_t uid, gid, cuid, cgid; uint32_t mode; };
struct Head { bool used; uint32_t seq; int32_t id; Perm perm; uint64_t ctime; };

struct ShmSeg { Head h; bool rmid; int slot; uint64_t size; uint32_t cpid, lpid; uint64_t atime, dtime; };
struct ShmAtt { bool used; int seg; uint64_t as, addr, len; };
struct SemSet { Head h; int nsems; uint64_t otime; uint16_t val[SEM_MSL]; uint32_t pid[SEM_MSL]; };
struct SemUndo { bool used; int32_t id; uint16_t num; uint32_t tgid; int adj; };
struct Msg { Msg* next; int64_t type; uint32_t len; };   // the bytes follow
struct MsgQ { Head h; Msg* first; uint64_t cbytes, qnum, qbytes; uint32_t lspid, lrpid; uint64_t stime, rtime; };
// one parked call: lets the re-run keep its deadline and see a removed object
struct Waiter { bool used; Process* task; uint32_t call; int32_t id; int num; bool zero; uint64_t deadline; };

Spinlock g_lock;
ShmSeg  g_shm[IPC_MNI];
ShmAtt  g_att[SHM_ATTACH];
SemSet  g_sem[IPC_MNI];
SemUndo g_undo[UNDO_MAX];
MsgQ    g_msg[IPC_MNI];
Waiter  g_wait[WAIT_MAX];
int     g_live;   // attaches + undo entries, so an idle exit costs one load

uint64_t now_s() { return TimeManager::RealtimeBaseSeconds() + Time::GetTicks() / 1000; }

// the copies fault a not yet touched page in themselves
bool put_user_bytes(LinuxProcess*, uint64_t dst, const void* src, uint64_t n) {
    return UAccess::CopyToUser(dst, src, n) == 0;
}
bool get_user_bytes(LinuxProcess*, void* dst, uint64_t src, uint64_t n) {
    return UAccess::CopyFromUser(dst, src, n) == 0;
}

// 4 = read, 2 = write, root passes
bool allowed(const LinuxProcess* p, const Perm& pm, int want) {
    if (p->euid == 0) return true;
    uint32_t m = pm.mode;
    if (p->euid == pm.uid || p->euid == pm.cuid) m >>= 6;
    else if (p->egid == pm.gid || p->egid == pm.cgid) m >>= 3;
    return (m & (uint32_t)want) == (uint32_t)want;
}
bool owner(const LinuxProcess* p, const Perm& pm) {
    return p->euid == 0 || p->euid == pm.uid || p->euid == pm.cuid;
}

template <class T> T* by_id(T* tab, int32_t id) {
    if (id < 0) return nullptr;
    T* t = &tab[id % IPC_MNI];
    return (t->h.used && t->h.id == id) ? t : nullptr;
}
// lock held. the index of the object with this key, or -1
template <class T> int by_key(T* tab, int32_t key) {
    for (int i = 0; i < IPC_MNI; i++)
        if (tab[i].h.used && tab[i].h.perm.key == key) return i;
    return -1;
}
void init_head(Head& h, int idx, int32_t key, int flg, const LinuxProcess* p) {
    h.used = true;
    h.seq = (h.seq + 1) & 0xFFFF;
    h.id = (int32_t)(h.seq * IPC_MNI + idx);
    h.perm = { key, p->euid, p->egid, p->euid, p->egid, (uint32_t)(flg & 0777) };
    h.ctime = now_s();
}

struct UserPerm { int32_t key; uint32_t uid, gid, cuid, cgid, mode; int32_t seq, pad; uint64_t r1, r2; };
struct UserShmid { UserPerm perm; uint64_t segsz, atime, dtime, ctime; int32_t cpid, lpid; uint64_t nattch, r4, r5; };
struct UserSemid { UserPerm perm; uint64_t otime, r1, ctime, r2, nsems, r3, r4; };
struct UserMsqid { UserPerm perm; uint64_t stime, rtime, ctime, cbytes, qnum, qbytes; int32_t lspid, lrpid; uint64_t r4, r5; };
static_assert(sizeof(UserShmid) == 112 && sizeof(UserSemid) == 104 && sizeof(UserMsqid) == 120, "ipc abi");

UserPerm user_perm(const Head& h) {
    const Perm& p = h.perm;
    return { p.key, p.uid, p.gid, p.cuid, p.cgid, p.mode, (int32_t)h.seq, 0, 0, 0 };
}

// shared memory

int attach_count_locked(int seg) {
    int n = 0;
    for (int i = 0; i < SHM_ATTACH; i++) if (g_att[i].used && g_att[i].seg == seg) n++;
    return n;
}
// drop the table's pin on a segment's frames. mappings keep their own references
void shm_release_slot(int slot) {
    LinuxShmObj* s = shm_slot(slot);
    if (!s) return;
    {
        SpinLockGuard g(g_shm_lock);
        if (s->pins) s->pins--;
    }
    shm_maybe_release(slot);
}
// lock held. returns the slot to release once unlocked, or -1
int shm_reap_locked(int seg) {
    ShmSeg& s = g_shm[seg];
    if (!s.h.used || !s.rmid || attach_count_locked(seg)) return -1;
    s.h.used = false;
    return s.slot;
}

int64_t do_shmget(LinuxProcess* p, int32_t key, uint64_t size, int flg) {
    {
        SpinLockGuard g(g_lock);
        int i = key ? by_key(g_shm, key) : -1;
        if (i >= 0 && !g_shm[i].rmid) {
            if ((flg & K_IPC_CREAT) && (flg & K_IPC_EXCL)) return -17;
            if (size > g_shm[i].size) return -22;
            if (!allowed(p, g_shm[i].h.perm, ((flg >> 6) | (flg >> 3) | flg) & 6)) return -13;
            return g_shm[i].h.id;
        }
        if (key && !(flg & K_IPC_CREAT)) return -2;
    }
    if (size == 0 || size > SHM_MAX) return -22;
    int slot = shm_alloc_slot();
    if (slot < 0) return -28;
    LinuxShmObj* obj = shm_slot(slot);
    {
        SpinLockGuard g(g_shm_lock);
        obj->pins++;   // held by the segment table
    }
    if (!shm_set_size(obj, size)) { shm_release_slot(slot); return -12; }
    int rc = -28;
    {
        SpinLockGuard g(g_lock);
        if (key) {   // somebody else created the key while we were allocating
            int i = by_key(g_shm, key);
            if (i >= 0 && !g_shm[i].rmid) rc = (flg & K_IPC_EXCL) ? -17 : g_shm[i].h.id;
        }
        if (rc == -28) {
            for (int i = 0; i < IPC_MNI; i++) {
                if (g_shm[i].h.used) continue;
                ShmSeg& s = g_shm[i];
                init_head(s.h, i, key, flg, p);
                s.rmid = false; s.slot = slot; s.size = size;
                s.cpid = proc_group_lpid(p); s.lpid = 0; s.atime = s.dtime = 0;
                return s.h.id;
            }
        }
    }
    shm_release_slot(slot);
    return rc;
}

int64_t do_shmat(LinuxProcess* p, int32_t id, uint64_t addr, int flg) {
    constexpr int K_RDONLY = 010000, K_RND = 020000, K_REMAP = 040000, K_EXEC = 0100000;
    if (flg & K_REMAP) return -22;
    if (addr & 0xFFF) { if (!(flg & K_RND)) return -22; addr &= ~0xFFFull; }
    int seg, slot, rec = -1; uint64_t size;
    {
        SpinLockGuard g(g_lock);
        ShmSeg* s = by_id(g_shm, id);
        if (!s) return -22;
        if (!allowed(p, s->h.perm, (flg & K_RDONLY) ? 4 : 6)) return -13;
        seg = (int)(s - g_shm); slot = s->slot; size = s->size;
        for (int i = 0; i < SHM_ATTACH; i++) if (!g_att[i].used) { rec = i; break; }
        if (rec < 0) { Limits::Full(Limits::SYSVIPC); return -12; }
        // claim the record before mapping so a racing rmid cannot free the segment
        g_att[rec] = { true, seg, p->task->address_space, 0, (size + 0xFFF) & ~0xFFFull };
        g_live++;
    }
    uint32_t prot = 1u | ((flg & K_RDONLY) ? 0u : 2u) | ((flg & K_EXEC) ? 4u : 0u);
    int64_t va = sysv_shm_map(p->task, slot, addr, size, prot);
    int drop = -1;
    {
        SpinLockGuard g(g_lock);
        if (va < 0) { g_att[rec].used = false; g_live--; drop = shm_reap_locked(seg); }
        else {
            g_att[rec].addr = (uint64_t)va;
            g_shm[seg].atime = now_s(); g_shm[seg].lpid = proc_group_lpid(p);
        }
    }
    if (drop >= 0) shm_release_slot(drop);
    return va;
}

int64_t do_shmctl(LinuxProcess* p, int32_t id, int cmd, uint64_t ubuf) {
    sysv_sweep();   // nattch must not count a process that is gone
    cmd &= 0xFF;
    if (cmd == 11 || cmd == 12) {   // SHM_LOCK/UNLOCK: nothing here is ever swapped
        SpinLockGuard g(g_lock);
        ShmSeg* s = by_id(g_shm, id);
        if (!s) return -22;
        return owner(p, s->h.perm) ? 0 : -1;
    }
    UserShmid u;
    memset(&u, 0, sizeof(u));
    if (cmd == K_IPC_SET && !get_user_bytes(p, &u, ubuf, sizeof(u))) return -14;
    int drop = -1;
    {
        SpinLockGuard g(g_lock);
        ShmSeg* s = by_id(g_shm, id);
        if (!s) return -22;
        if (cmd == K_IPC_RMID) {
            if (!owner(p, s->h.perm)) return -1;
            s->rmid = true;
            s->h.perm.key = 0;   // the key is free at once, the memory at last detach
            s->h.perm.mode |= 01000;   // SHM_DEST
            drop = shm_reap_locked((int)(s - g_shm));
        } else if (cmd == K_IPC_SET) {
            if (!owner(p, s->h.perm)) return -1;
            s->h.perm.uid = u.perm.uid; s->h.perm.gid = u.perm.gid;
            s->h.perm.mode = (s->h.perm.mode & ~0777u) | (u.perm.mode & 0777);
            s->h.ctime = now_s();
            return 0;
        } else if (cmd == K_IPC_STAT) {
            if (!allowed(p, s->h.perm, 4)) return -13;
            u.perm = user_perm(s->h);
            u.segsz = s->size; u.atime = s->atime; u.dtime = s->dtime; u.ctime = s->h.ctime;
            u.cpid = (int32_t)s->cpid; u.lpid = (int32_t)s->lpid;
            u.nattch = (uint64_t)attach_count_locked((int)(s - g_shm));
        } else return -22;
    }
    if (drop >= 0) shm_release_slot(drop);
    if (cmd == K_IPC_STAT && !put_user_bytes(p, ubuf, &u, sizeof(u))) return -14;
    return 0;
}

// parking

Waiter* wait_find_locked(Process* task) {
    for (int i = 0; i < WAIT_MAX; i++) if (g_wait[i].used && g_wait[i].task == task) return &g_wait[i];
    return nullptr;
}
void wait_done(LinuxProcess* p) {
    SpinLockGuard g(g_lock);
    Waiter* w = wait_find_locked(p->task);
    if (w) { w->used = false; p->poll_blocking = false; }
}
// lock held. the record of this call if it is a re-run of one that parked
Waiter* wait_resume_locked(LinuxProcess* p, uint32_t call, int32_t id) {
    Waiter* w = wait_find_locked(p->task);
    if (!w) return nullptr;
    if (p->poll_blocking && w->call == call && w->id == id) return w;
    w->used = false;   // left behind by a wait a signal cut short
    return nullptr;
}
// lock held. false when the waiter table is full
bool wait_set_locked(LinuxProcess* p, uint32_t call, int32_t id, int num, bool zero, uint64_t deadline) {
    Waiter* w = wait_find_locked(p->task);
    for (int i = 0; !w && i < WAIT_MAX; i++) if (!g_wait[i].used) w = &g_wait[i];
    if (!w) return false;
    *w = { true, p->task, call, id, num, zero, deadline };
    return true;
}
// park, forgetting the record when the wait is over
int64_t ipc_park(LinuxProcess* p, uint64_t deadline) {
    const int64_t r = park_restart(p, deadline);
    if (r == -4 || r == -11) wait_done(p);
    return r;
}

// semaphores

int64_t do_semget(LinuxProcess* p, int32_t key, int nsems, int flg) {
    SpinLockGuard g(g_lock);
    int i = key ? by_key(g_sem, key) : -1;
    if (i >= 0) {
        if ((flg & K_IPC_CREAT) && (flg & K_IPC_EXCL)) return -17;
        if (nsems > g_sem[i].nsems) return -22;
        if (!allowed(p, g_sem[i].h.perm, ((flg >> 6) | (flg >> 3) | flg) & 6)) return -13;
        return g_sem[i].h.id;
    }
    if (key && !(flg & K_IPC_CREAT)) return -2;
    if (nsems <= 0 || nsems > SEM_MSL) return -22;
    for (i = 0; i < IPC_MNI; i++) {
        if (g_sem[i].h.used) continue;
        SemSet& s = g_sem[i];
        init_head(s.h, i, key, flg, p);
        s.nsems = nsems; s.otime = 0;
        memset(s.val, 0, sizeof(s.val));
        memset(s.pid, 0, sizeof(s.pid));
        return s.h.id;
    }
    Limits::Full(Limits::SYSVIPC);
    return -28;
}

// lock held
void undo_clear_locked(int32_t id, int num) {
    for (int i = 0; i < UNDO_MAX; i++)
        if (g_undo[i].used && g_undo[i].id == id && (num < 0 || g_undo[i].num == num)) { g_undo[i].used = false; g_live--; }
}

struct SemOp { uint16_t num; int16_t op; int16_t flg; };

int64_t do_semop(LinuxProcess* p, int32_t id, uint64_t usops, uint64_t nsops, uint64_t utimeout) {
    constexpr int K_SEM_UNDO = 0x1000;
    if (nsops == 0) return -22;
    if (nsops > SEM_OPM) return -7;
    SemOp ops[SEM_OPM];
    if (!get_user_bytes(p, ops, usops, nsops * sizeof(SemOp))) return -14;
    int64_t ts[2] = { 0, 0 };
    if (utimeout) {
        if (!get_user_bytes(p, ts, utimeout, sizeof(ts))) return -14;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -22;
    }
    const uint32_t tgid = proc_group_lpid(p);
    const uint32_t call = 1;
    int64_t err = 0;
    uint64_t deadline = ~0ull;
    bool block = false;
    {
        SpinLockGuard g(g_lock);
        Waiter* w = wait_resume_locked(p, call, id);
        SemSet* s = by_id(g_sem, id);
        if (!s) { err = w ? -43 : -22; }
        else {
            if (w) deadline = w->deadline;
            else if (utimeout)
                deadline = Time::GetTicks() + (uint64_t)(ts[0] > 1000000 ? 1000000 : ts[0]) * 1000 + (uint64_t)(ts[1] + 999999) / 1000000;
            bool writes = false;
            for (uint64_t k = 0; k < nsops; k++) {
                if (ops[k].num >= s->nsems) { err = -27; break; }
                if (ops[k].op) writes = true;
            }
            if (!err && !allowed(p, s->h.perm, writes ? 2 : 4)) err = -13;
            int tmp[SEM_MSL];
            for (int k = 0; k < s->nsems; k++) tmp[k] = s->val[k];
            uint64_t k = 0;
            for (; !err && k < nsops; k++) {
                int v = tmp[ops[k].num], o = ops[k].op;
                if (o > 0) { if (v + o > SEM_VMX) err = -34; else tmp[ops[k].num] = v + o; }
                else if (o < 0 ? v + o < 0 : v != 0) break;
                else tmp[ops[k].num] = v + o;
            }
            if (!err && k < nsops) {
                if (ops[k].flg & K_IPC_NOWAIT) err = -11;
                else if (deadline != ~0ull && Time::GetTicks() >= deadline) err = -11;
                else if (!wait_set_locked(p, call, id, ops[k].num, ops[k].op == 0, deadline)) err = -12;
                else block = true;
            } else if (!err) {
                // every undo entry must exist before anything changes
                int need = 0, free_n = 0;
                for (int i = 0; i < UNDO_MAX; i++) if (!g_undo[i].used) free_n++;
                for (uint64_t q = 0; q < nsops; q++) {
                    if (!(ops[q].flg & K_SEM_UNDO) || !ops[q].op) continue;
                    bool have = false;
                    for (int i = 0; i < UNDO_MAX && !have; i++)
                        have = g_undo[i].used && g_undo[i].id == id && g_undo[i].tgid == tgid && g_undo[i].num == ops[q].num;
                    if (!have) need++;
                }
                if (need > free_n) err = -28;
                else {
                    for (uint64_t q = 0; q < nsops; q++) {
                        s->pid[ops[q].num] = tgid;
                        if (!(ops[q].flg & K_SEM_UNDO) || !ops[q].op) continue;
                        SemUndo* u = nullptr;
                        for (int i = 0; i < UNDO_MAX && !u; i++)
                            if (g_undo[i].used && g_undo[i].id == id && g_undo[i].tgid == tgid && g_undo[i].num == ops[q].num) u = &g_undo[i];
                        for (int i = 0; i < UNDO_MAX && !u; i++)
                            if (!g_undo[i].used) { u = &g_undo[i]; *u = { true, id, ops[q].num, tgid, 0 }; g_live++; }
                        if (u) u->adj -= ops[q].op;
                    }
                    for (int q = 0; q < s->nsems; q++) s->val[q] = (uint16_t)tmp[q];
                    s->otime = now_s();
                }
            }
        }
    }
    if (block) return ipc_park(p, deadline);
    wait_done(p);
    return err;
}

int64_t do_semctl(LinuxProcess* p, int32_t id, int num, int cmd, uint64_t arg) {
    sysv_sweep();
    cmd &= 0xFF;
    UserSemid u;
    memset(&u, 0, sizeof(u));
    uint16_t all[SEM_MSL];
    int nsems = 0;
    {
        SpinLockGuard g(g_lock);
        SemSet* s = by_id(g_sem, id);
        if (!s) return -22;
        nsems = s->nsems;
    }
    if (cmd == K_IPC_SET && !get_user_bytes(p, &u, arg, sizeof(u))) return -14;
    if (cmd == 17 && !get_user_bytes(p, all, arg, (uint64_t)nsems * 2)) return -14;   // SETALL
    {
        SpinLockGuard g(g_lock);
        SemSet* s = by_id(g_sem, id);
        if (!s) return -43;
        const bool one = cmd == 11 || cmd == 12 || cmd == 14 || cmd == 15 || cmd == 16;
        if (one && (num < 0 || num >= s->nsems)) return -22;
        if (cmd == K_IPC_RMID) {
            if (!owner(p, s->h.perm)) return -1;
            undo_clear_locked(id, -1);
            s->h.used = false;
            return 0;
        }
        if (cmd == K_IPC_SET) {
            if (!owner(p, s->h.perm)) return -1;
            s->h.perm.uid = u.perm.uid; s->h.perm.gid = u.perm.gid;
            s->h.perm.mode = u.perm.mode & 0777;
            s->h.ctime = now_s();
            return 0;
        }
        if (!allowed(p, s->h.perm, (cmd == 16 || cmd == 17) ? 2 : 4)) return -13;
        if (cmd == 11) return (int64_t)s->pid[num];
        if (cmd == 12) return s->val[num];
        if (cmd == 14 || cmd == 15) {
            int n = 0;
            for (int i = 0; i < WAIT_MAX; i++)
                if (g_wait[i].used && g_wait[i].call == 1 && g_wait[i].id == id && g_wait[i].num == num && g_wait[i].zero == (cmd == 15)) n++;
            return n;
        }
        if (cmd == 16) {
            int v = (int)arg;
            if (v < 0 || v > SEM_VMX) return -34;
            s->val[num] = (uint16_t)v;
            s->pid[num] = proc_group_lpid(p);
            undo_clear_locked(id, num);
            s->h.ctime = now_s();
            return 0;
        }
        if (cmd == 17) {
            for (int i = 0; i < s->nsems; i++) if (all[i] > SEM_VMX) return -34;
            for (int i = 0; i < s->nsems; i++) s->val[i] = all[i];
            undo_clear_locked(id, -1);
            s->h.ctime = now_s();
            return 0;
        }
        if (cmd == 13) {
            for (int i = 0; i < s->nsems; i++) all[i] = s->val[i];
        } else if (cmd == K_IPC_STAT) {
            u.perm = user_perm(s->h);
            u.otime = s->otime; u.ctime = s->h.ctime; u.nsems = (uint64_t)s->nsems;
        } else return -22;
    }
    if (cmd == 13) return put_user_bytes(p, arg, all, (uint64_t)nsems * 2) ? 0 : -14;
    return put_user_bytes(p, arg, &u, sizeof(u)) ? 0 : -14;
}

// message queues

int64_t do_msgget(LinuxProcess* p, int32_t key, int flg) {
    SpinLockGuard g(g_lock);
    int i = key ? by_key(g_msg, key) : -1;
    if (i >= 0) {
        if ((flg & K_IPC_CREAT) && (flg & K_IPC_EXCL)) return -17;
        if (!allowed(p, g_msg[i].h.perm, ((flg >> 6) | (flg >> 3) | flg) & 6)) return -13;
        return g_msg[i].h.id;
    }
    if (key && !(flg & K_IPC_CREAT)) return -2;
    for (i = 0; i < IPC_MNI; i++) {
        if (g_msg[i].h.used) continue;
        MsgQ& q = g_msg[i];
        init_head(q.h, i, key, flg, p);
        q.first = nullptr; q.cbytes = q.qnum = 0; q.qbytes = MSG_MNB;
        q.lspid = q.lrpid = 0; q.stime = q.rtime = 0;
        return q.h.id;
    }
    Limits::Full(Limits::SYSVIPC);
    return -28;
}

void msg_free_list(Msg* m) {
    while (m) { Msg* n = m->next; KernelHeap::Free(m); m = n; }
}

int64_t do_msgsnd(LinuxProcess* p, int32_t id, uint64_t umsg, uint64_t len, int flg) {
    if (len > MSG_MAXB) return -22;
    int64_t type = 0;
    if (!get_user_bytes(p, &type, umsg, 8)) return -14;
    if (type < 1) return -22;
    Msg* m = (Msg*)KernelHeap::Alloc((uint32_t)(sizeof(Msg) + len + 1));
    if (!m) return -12;
    m->next = nullptr; m->type = type; m->len = (uint32_t)len;
    if (!get_user_bytes(p, m + 1, umsg + 8, len)) { KernelHeap::Free(m); return -14; }
    const uint32_t call = 2;
    int64_t err = 0;
    bool block = false;
    {
        SpinLockGuard g(g_lock);
        Waiter* w = wait_resume_locked(p, call, id);
        MsgQ* q = by_id(g_msg, id);
        if (!q) err = w ? -43 : -22;
        else if (!allowed(p, q->h.perm, 2)) err = -13;
        // the message count is bounded too, or empty messages would never fill it
        else if (q->cbytes + len > q->qbytes || q->qnum + 1 > 256) {
            if (flg & K_IPC_NOWAIT) err = -11;
            else if (!wait_set_locked(p, call, id, 0, false, ~0ull)) err = -12;
            else block = true;
        } else {
            Msg** tail = &q->first;
            while (*tail) tail = &(*tail)->next;
            *tail = m; m = nullptr;
            q->cbytes += len; q->qnum++;
            q->lspid = proc_group_lpid(p); q->stime = now_s();
        }
    }
    if (m) KernelHeap::Free(m);
    if (block) return ipc_park(p, ~0ull);
    wait_done(p);
    return err;
}

int64_t do_msgrcv(LinuxProcess* p, int32_t id, uint64_t umsg, uint64_t max, int64_t want, int flg) {
    constexpr int K_NOERROR = 010000, K_EXCEPT = 020000, K_COPY = 040000;
    if ((int64_t)max < 0) return -22;
    if (flg & K_COPY) return -38;
    // a bad destination must not eat the message
    const uint64_t span = 8 + (max < MSG_MAXB ? max : MSG_MAXB);
    if (!UAccess::AccessOk(umsg, span) || !user_dst_writable(p->task, p, umsg, span)) return -14;
    const uint32_t call = 3;
    int64_t err = 0;
    bool block = false;
    Msg* got = nullptr;
    {
        SpinLockGuard g(g_lock);
        Waiter* w = wait_resume_locked(p, call, id);
        MsgQ* q = by_id(g_msg, id);
        if (!q) err = w ? -43 : -22;
        else if (!allowed(p, q->h.perm, 4)) err = -13;
        else {
            Msg** pick = nullptr;
            for (Msg** it = &q->first; *it; it = &(*it)->next) {
                const int64_t t = (*it)->type;
                if (want == 0 || (want > 0 && ((flg & K_EXCEPT) ? t != want : t == want))) { pick = it; break; }
                if (want < 0 && t <= -want && (!pick || t < (*pick)->type)) pick = it;
            }
            if (!pick) {
                if (flg & K_IPC_NOWAIT) err = -42;
                else if (!wait_set_locked(p, call, id, 0, false, ~0ull)) err = -12;
                else block = true;
            } else if ((*pick)->len > max && !(flg & K_NOERROR)) err = -7;
            else {
                got = *pick;
                *pick = got->next;
                q->cbytes -= got->len; q->qnum--;
                q->lrpid = proc_group_lpid(p); q->rtime = now_s();
            }
        }
    }
    if (block) return ipc_park(p, ~0ull);
    wait_done(p);
    if (!got) return err;
    const uint64_t n = got->len < max ? got->len : max;
    bool ok = put_user_bytes(p, umsg, &got->type, 8) && put_user_bytes(p, umsg + 8, got + 1, n);
    KernelHeap::Free(got);
    return ok ? (int64_t)n : -14;
}

int64_t do_msgctl(LinuxProcess* p, int32_t id, int cmd, uint64_t ubuf) {
    cmd &= 0xFF;
    UserMsqid u;
    memset(&u, 0, sizeof(u));
    if (cmd == K_IPC_SET && !get_user_bytes(p, &u, ubuf, sizeof(u))) return -14;
    Msg* dead = nullptr;
    {
        SpinLockGuard g(g_lock);
        MsgQ* q = by_id(g_msg, id);
        if (!q) return -22;
        if (cmd == K_IPC_RMID) {
            if (!owner(p, q->h.perm)) return -1;
            dead = q->first; q->first = nullptr; q->h.used = false;
        } else if (cmd == K_IPC_SET) {
            if (!owner(p, q->h.perm)) return -1;
            if (u.qbytes > MSG_MNB && p->euid != 0) return -1;
            if (u.qbytes > 4 * MSG_MNB) return -22;
            q->qbytes = u.qbytes;
            q->h.perm.uid = u.perm.uid; q->h.perm.gid = u.perm.gid;
            q->h.perm.mode = u.perm.mode & 0777;
            q->h.ctime = now_s();
            return 0;
        } else if (cmd == K_IPC_STAT) {
            if (!allowed(p, q->h.perm, 4)) return -13;
            u.perm = user_perm(q->h);
            u.stime = q->stime; u.rtime = q->rtime; u.ctime = q->h.ctime;
            u.cbytes = q->cbytes; u.qnum = q->qnum; u.qbytes = q->qbytes;
            u.lspid = (int32_t)q->lspid; u.lrpid = (int32_t)q->lrpid;
        } else return -22;
    }
    msg_free_list(dead);
    if (cmd == K_IPC_STAT && !put_user_bytes(p, ubuf, &u, sizeof(u))) return -14;
    return 0;
}

bool as_has_owner(uint64_t as) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && !q->exited && q->task && q->task->address_space == as) return true;
    }
    return false;
}
bool group_alive(uint32_t tgid) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* q = LinuxSyscall::GetProcess(i);
        if (q && !q->exited && proc_group_lpid(q) == tgid) return true;
    }
    return false;
}

}   // namespace

int64_t park_restart(LinuxProcess* p, uint64_t deadline) {
    if (poll_signal_deliverable(p)) return -4;
    uint32_t c = SMP::CpuIndex(); if (c >= SMP_MAX_CPUS) c = 0;
    if (!g_x64_entry[c] || !current_syscall_frame) return -11;   // int 0x80 cannot restart
    const int nr = (int)LinuxSyscall::CurrentSyscallNr();
    p->poll_blocking = true;
    p->poll_deadline_ms = deadline;
    if (poll_try_deschedule(p, nr)) return 0;
    if (c == 0) pump_ui_throttled();
    kls_relax_sleep_ms(1);
    current_syscall_frame->rip -= 2;
    return nr;
}

void sysv_sweep() {
    if (__atomic_load_n(&g_live, __ATOMIC_ACQUIRE) == 0) return;
    // liveness is decided outside the lock, on a snapshot of the keys
    uint64_t as[SHM_ATTACH];
    uint32_t tg[UNDO_MAX];
    int na = 0, nt = 0;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < SHM_ATTACH; i++) {
            if (!g_att[i].used || !g_att[i].addr) continue;
            int k = 0; while (k < na && as[k] != g_att[i].as) k++;
            if (k == na) as[na++] = g_att[i].as;
        }
        for (int i = 0; i < UNDO_MAX; i++) {
            if (!g_undo[i].used) continue;
            int k = 0; while (k < nt && tg[k] != g_undo[i].tgid) k++;
            if (k == nt) tg[nt++] = g_undo[i].tgid;
        }
    }
    int dead_a = 0, dead_t = 0;
    for (int i = 0; i < na; i++) if (!as_has_owner(as[i])) as[dead_a++] = as[i];
    for (int i = 0; i < nt; i++) if (!group_alive(tg[i])) tg[dead_t++] = tg[i];
    if (!dead_a && !dead_t) return;
    int drop[IPC_MNI];
    int nd = 0;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < SHM_ATTACH; i++) {
            if (!g_att[i].used || !g_att[i].addr) continue;
            for (int k = 0; k < dead_a; k++) {
                if (g_att[i].as != as[k]) continue;
                g_att[i].used = false; g_live--;
                g_shm[g_att[i].seg].dtime = now_s();
                break;
            }
        }
        for (int i = 0; i < UNDO_MAX; i++) {
            if (!g_undo[i].used) continue;
            for (int k = 0; k < dead_t; k++) {
                if (g_undo[i].tgid != tg[k]) continue;
                SemSet* s = by_id(g_sem, g_undo[i].id);
                if (s) {
                    int v = (int)s->val[g_undo[i].num] + g_undo[i].adj;
                    s->val[g_undo[i].num] = (uint16_t)(v < 0 ? 0 : v > SEM_VMX ? SEM_VMX : v);
                    s->pid[g_undo[i].num] = tg[k];
                }
                g_undo[i].used = false; g_live--;
                break;
            }
        }
        for (int i = 0; i < IPC_MNI; i++) { int sl = shm_reap_locked(i); if (sl >= 0) drop[nd++] = sl; }
    }
    for (int i = 0; i < nd; i++) shm_release_slot(drop[i]);
}

void sysv_task_gone(Process* task) {
    {
        SpinLockGuard g(g_lock);
        Waiter* w = wait_find_locked(task);
        if (w) w->used = false;
    }
    sysv_sweep();
}

void sysv_fork(uint64_t parent_as, uint64_t child_as) {
    if (parent_as == child_as || __atomic_load_n(&g_live, __ATOMIC_ACQUIRE) == 0) return;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < SHM_ATTACH; i++)   // a recycled root must not inherit old records
        if (g_att[i].used && g_att[i].as == child_as) { g_att[i].used = false; g_live--; }
    for (int i = 0; i < SHM_ATTACH; i++) {
        if (!g_att[i].used || g_att[i].as != parent_as || !g_att[i].addr) continue;
        for (int k = 0; k < SHM_ATTACH; k++) {
            if (g_att[k].used) continue;
            g_att[k] = g_att[i];
            g_att[k].as = child_as;
            g_live++;
            break;
        }
    }
}

void sysv_note_unmap(uint64_t as, uint64_t addr, uint64_t len) {
    if (__atomic_load_n(&g_live, __ATOMIC_ACQUIRE) == 0) return;
    int drop[IPC_MNI];
    int nd = 0;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < SHM_ATTACH; i++) {
            ShmAtt& a = g_att[i];
            if (!a.used || a.as != as || a.addr < addr || a.addr >= addr + len) continue;
            a.used = false; g_live--;
            g_shm[a.seg].dtime = now_s();
            int sl = shm_reap_locked(a.seg);
            if (sl >= 0) drop[nd++] = sl;
        }
    }
    for (int i = 0; i < nd; i++) shm_release_slot(drop[i]);
}

int sysv_shmdt_len(uint64_t addr, uint64_t* len) {
    LinuxProcess* p = LinuxSyscall::Current();
    if (!p || !p->task || !addr) return -22;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < SHM_ATTACH; i++) {
        if (!g_att[i].used || g_att[i].as != p->task->address_space || g_att[i].addr != addr) continue;
        *len = g_att[i].len;
        return 0;
    }
    return -22;
}

int64_t sysv_dispatch(uint32_t id, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    LinuxProcess* p = LinuxSyscall::Current();
    if (!p || !p->task) return -38;
    switch (id) {
        case LSYS_SHMGET:     return do_shmget(p, (int32_t)a0, a1, (int)a2);
        case LSYS_SHMAT:      return do_shmat(p, (int32_t)a0, a1, (int)a2);
        case LSYS_SHMCTL:     return do_shmctl(p, (int32_t)a0, (int)a1, a2);
        case LSYS_SEMGET:     return do_semget(p, (int32_t)a0, (int)a1, (int)a2);
        case LSYS_SEMOP:      return do_semop(p, (int32_t)a0, a1, (uint32_t)a2, 0);
        case LSYS_SEMTIMEDOP: return do_semop(p, (int32_t)a0, a1, (uint32_t)a2, a3);
        case LSYS_SEMCTL:     return do_semctl(p, (int32_t)a0, (int)a1, (int)a2, a3);
        case LSYS_MSGGET:     return do_msgget(p, (int32_t)a0, (int)a1);
        case LSYS_MSGSND:     return do_msgsnd(p, (int32_t)a0, a1, a2, (int)a3);
        case LSYS_MSGRCV:     return do_msgrcv(p, (int32_t)a0, a1, a2, (int64_t)a3, (int)a4);
        case LSYS_MSGCTL:     return do_msgctl(p, (int32_t)a0, (int)a1, a2);
    }
    return -38;
}

}   // namespace lsx
// end of file.
