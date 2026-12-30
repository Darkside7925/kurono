//  KLD drm userspace interface, broker side. See kld_dri.h for the design and
//  kld/lx_emul/kimpl/lx_dri.h for the wire format.
//
//  end

#include "kld_dri.h"
#include "kld_broker.h"
#include "pmm.h"
#include "vmm.h"
#include "heap.h"
#include "../drivers/serial.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"
#include "../proc/spinlock.h"
#include "../linux/dri_dev.h"
#include "../linux/uaccess.h"
#include "kld_iommu.h"
#include "kld_dri_proto.h"
#include "kld_auto.h"
#include "../proc/cgroup.h"
#include "../drivers/timer.h"
#include "../linux/ls_internal.h"   // mm_lock_as around container pte writes

extern int  LinuxSyscallFutexWakePhys(uint64_t phys_key, int max);
extern void LinuxSyscallDriWake(uint32_t slot);   // linux_syscall.cpp
extern void LinuxSyscallDriFileWake(uint32_t file);   // poll/read waiters of a drm file

namespace KldDri {

// the eventfd ctx bridge (SYNCOBJ_EVENTFD), defined with the container fds below
static void evfd_drop_all_locked();
static int64_t op_evfd_fdget(uint64_t as, uint64_t req, uint64_t fd);
static int64_t op_evfd_signal(uint64_t as, uint64_t id);
static int64_t op_evfd_put(uint64_t as, uint64_t id);
static int64_t op_fd_resolve(uint64_t as, uint64_t req, uint64_t fd);
static int64_t op_out_fence_reserve(uint64_t as, uint64_t req);
static int64_t op_out_fence_install(uint64_t as, uint64_t req, uint64_t fd, uint64_t cfd);
static int64_t op_out_fence_free(uint64_t as, uint64_t req, uint64_t fd);

namespace {

constexpr uint64_t PG = 4096;
constexpr int      MAXOBJ = 16384;              // lx_pgobj.c has as many; an id is slot | generation << 14
constexpr uint64_t OBJ_MAX_PAGES = 1ull << 18;   // one object, one mapping, one dma-buf: 1 GiB
constexpr int      OFREQ_MAX = 8;      // OUT_FENCE_PTR reservations one request may hold (one per crtc)
constexpr uint64_t UA_BUDGET = 16ull << 20;    // caller bytes one request may move

struct Req {
    bool       used;
    uint8_t    st;            // 0 queued/serving, 1 uaccess pending, 2 done
    bool       abandoned;
    bool       ua_inflight;   // the caller holds bounce references
    uint32_t   gen;
    Process*   task;
    uint64_t   as;            // the CALLER's address space
    uint32_t   kind, file;
    uint64_t   ua_ptr; uint32_t ua_len, ua_dir;
    uint64_t   ua_total;
    uint32_t   cmd; uint64_t arg, mm_off, mm_len;   // the syscall this request belongs to
    bool       kreq;          // KSubmit: asked by the kernel itself, op_reply hands the answer to DriDev::KDone
    uint64_t   cookie;
    int        of_fd[OFREQ_MAX];   // OUT_FENCE_PTR: caller fds this request reserved, -1 = free
    Reply      rep;
};

struct File {
    bool     used;
    bool     closing;         // queued for the container, index not reusable yet
    bool     close_pending;   // closeq was full, retry
    uint32_t gen;
    uint32_t cgen;            // container generation it was opened under
    uint32_t minor;
    uint32_t pos;             // closeq position
    bool     close_on_reply;  // an abandoned open: close after its reply, never before
};

struct Obj {
    bool      used;
    uint32_t  id;
    uint32_t  pages;
    uint64_t  va;
    uint64_t* frames;
    uint32_t  cache;     // LXDRI_CACHE_*, applied to the container mapping and to later caller mappings
    bool      busy;      // OBJ_CACHING works on the frames outside the lock: OBJ_FREE says EBUSY meanwhile
};

Spinlock  g_lock;
bool      g_attached;
uint64_t  g_as;
uint32_t  g_cpid;           // the container's scheduler pid
uint32_t  g_cgen;
uint64_t  g_ring_phys;
uint64_t  g_ring_va;
uint8_t*  g_ring;
uint32_t  g_minors;
Req       g_req[LXDRI_SLOTS];
File      g_file[LXDRI_FILES];
Obj*      g_obj;            // MAXOBJ entries, made by the first attach and kept
int       g_nobj;           // MAXOBJ once g_obj is there
uint32_t  g_obj_cur;        // where the search for a free entry starts
uint32_t  g_obj_next = 1;
uint64_t  g_obj_pages;
uint32_t  g_req_ok, g_req_eio, g_ua_ops, g_ua_fail;

inline lxdri_hdr*  H()          { return (lxdri_hdr*)g_ring; }
inline lxdri_slot* S(uint32_t i){ return (lxdri_slot*)(g_ring + LXDRI_SLOT_OFF(i)); }
inline lxdri_file* F(uint32_t i){ return (lxdri_file*)(g_ring + LXDRI_FILES_OFF) + i; }

// a frame mapped in the container can still be reached through a stale translation
// on a cpu that missed the shootdown. refs drop only after a full shootdown passed the stamp.
uint32_t  g_dq_pages;      // pages handed to the proof queue
bool      g_noflush;       // rig: skip the broadcast so the queue is what proves
uint32_t  g_dq_nflog;

uint64_t  g_nf_stamp;      // rig noflush:
uint32_t  g_nf_pages;
uint32_t  g_nf_plog;

// the reserve hands out a real caller fd and marks it so no other syscall takes it
// before install. a request that dies with g_lock held queues the fd here.
struct OfPend { Process* task; int fd; };
constexpr int OFPEND_MAX = 64;
OfPend    g_ofpend[OFPEND_MAX];
int       g_ofpend_n;
Spinlock  g_ofpend_lock;

static void of_clear_rsv(Process* task, int fd) {
    if (!task || fd < 0 || fd >= LINUX_MAX_FDS) return;
    int pidx = lsx::find_process_index_by_task(task);
    if (pidx < 0) return;                      // the table died with the process
    LinuxProcess* p = LinuxSyscall::GetProcess(pidx);
    if (!p) return;
    FdTabHdr* h = lsx::fdt_hdr(p->fds);
    SpinLockGuard g(h->lock);
    h->rsv[fd >> 5] &= ~(1u << (fd & 31));
}

// g_lock held.
static void of_pend_clear_locked(Process* task, int fd) {
    SpinLockGuard g(g_ofpend_lock);
    if (g_ofpend_n < OFPEND_MAX) g_ofpend[g_ofpend_n++] = { task, fd };
    // full: unreachable (an atomic commit reserves at most one fd per crtc); if it ever
    // is, that number stays reserved until the process exits.
}

static void of_drain_pending() {
    OfPend m[OFPEND_MAX]; int n;
    {
        SpinLockGuard g(g_ofpend_lock);
        n = g_ofpend_n;
        for (int i = 0; i < n; i++) m[i] = g_ofpend[i];
        g_ofpend_n = 0;
    }
    for (int i = 0; i < n; i++) of_clear_rsv(m[i].task, m[i].fd);
}

// called in syscall context.
void dq_drain() {
    of_drain_pending();
    KldBroker::DrainTlbProven(!g_noflush);
    if (g_noflush && g_nf_stamp && SMP::TlbFlushFullSeq() > g_nf_stamp) {     // rig: say when somebody else's shootdown proved it
        if (g_nf_plog++ < 6) {
            SerialLogger::Log("[kld-dri] noflush: stamp "); SerialLogger::LogDec((int)g_nf_stamp);
            SerialLogger::Log(" is now proven (full shootdown seq "); SerialLogger::LogDec((int)SMP::TlbFlushFullSeq());
            SerialLogger::Log(") by another shootdown, the broker queue releases "); SerialLogger::LogDec((int)g_nf_pages);
            SerialLogger::Log(" pages, free frames "); SerialLogger::LogDec((int)PMM::GetFreeFrames()); SerialLogger::Log("\r\n");
        }
        g_nf_stamp = 0;
    }
}

// the ptes of [phys, +pages) are gone.
void dq_push_run(uint64_t phys, uint64_t pages, uint32_t refs) {
    g_dq_pages += (uint32_t)pages;
    KldBroker::FreeAfterTlbProof(phys, pages, refs);
}

// clear one container pte and keep the cgroup ledger balanced (vmm uncharges only when it frees
// the frame itself, which we must not do before the proof).
void unmap_page_ledger(uint64_t as, uint64_t va) {
    bool mmh = lsx::mm_lock_as(as);
    bool was = KernelVMM::QueryMappingInAddressSpace(as, va) != 0;
    KernelVMM::UnmapPageInAddressSpace(as, va, false);
    if (mmh) lsx::mm_unlock_as(as);
    if (was) Cgroup::UnchargeUserPages(as, PG);
}

// unmaps the pages and hands the container's mapping references, one per page, to the proof queue.
// Each one goes in `refs_per_page` copies:
void unmap_defer(uint64_t as, uint64_t va, const uint64_t* frames, uint64_t first_phys,
                 uint64_t pages, int refs_per_page) {
    for (uint64_t i = 0; i < pages; i++) unmap_page_ledger(as, va + i * PG);
    if (!g_noflush && SMP::OnlineCount() > 1) SMP::BroadcastTlbFlush();
    // consecutive frames go in as one run (the broker queue has few slots)
    uint64_t i = 0;
    while (i < pages) {
        uint64_t f = frames ? frames[i] : first_phys + i * PG;
        uint64_t n = 1;
        while (i + n < pages && (frames ? frames[i + n] : first_phys + (i + n) * PG) == f + n * PG) n++;
        dq_push_run(f, n, (uint32_t)refs_per_page);
        i += n;
    }
    if (g_noflush) {
        g_nf_stamp = SMP::TlbFlushStartSeq(); g_nf_pages = (uint32_t)pages;
        if (g_dq_nflog < 6) {
            g_dq_nflog++;
            SerialLogger::Log("[kld-dri] noflush: "); SerialLogger::LogDec((int)pages);
            SerialLogger::Log(" pages unmapped without a broadcast; stamp "); SerialLogger::LogDec((int)g_nf_stamp);
            SerialLogger::Log(", full shootdown seq "); SerialLogger::LogDec((int)SMP::TlbFlushFullSeq());
            SerialLogger::Log(" (not past the stamp: the frames stay in the broker proof queue), free frames "); SerialLogger::LogDec((int)PMM::GetFreeFrames());
            SerialLogger::Log("\r\n");
        }
    }
    KldBroker::DrainTlbProven(false);
}

// a mapping that was never visible to the container (a failed build): no proof needed.
void unmap_unseen(uint64_t as, uint64_t va, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++) unmap_page_ledger(as, va + i * PG);
}

bool va_free(uint64_t as, uint64_t va, uint64_t pages) {
    if (va & (PG - 1)) return false;
    if (pages == 0 || pages > (1ull << 20)) return false;
    if (va < 0x10000ull) return false;
    uint64_t end = va + pages * PG;
    if (end < va || end > USER_SPACE_TOP + 1) return false;
    for (uint64_t i = 0; i < pages; i++)
        if (KernelVMM::QueryMappingInAddressSpace(as, va + i * PG)) return false;
    return true;
}

// mark every live request failed (container is gone). caller holds g_lock;
// slots to wake are returned in wake[].
int fail_all_locked(uint32_t* wake) {
    int n = 0;
    for (uint32_t i = 0; i < LXDRI_SLOTS; i++) {
        Req& r = g_req[i];
        if (!r.used || r.st == 2) continue;
        for (int k = 0; k < OFREQ_MAX; k++)     // container died mid-ioctl
            if (r.of_fd[k] >= 0) { of_pend_clear_locked(r.task, r.of_fd[k]); r.of_fd[k] = -1; }
        if (r.kreq) { r.used = false; continue; }      // DriDev::OnDetach tells the compositor
        r.rep.result = -5;       // EIO
        r.rep.nseg = 0;
        r.st = 2;
        g_req_eio++;
        if (r.abandoned) { r.used = false; continue; }
        wake[n++] = i;
    }
    return n;
}

// dma-bufs
// a dma-buf is a kernel object of its own: it keeps one reference on every frame of the pages it exports, so
// it (and every fd and mapping made from it) outlives the gem object and the container. the container's struct
// file for it stays alive until the kernel says the last fd is gone (a closeq entry with LXDRI_CLOSE_DMABUF).
// fdrefs counts the open fds of all processes plus fds in flight in unix sockets.
struct Dmabuf {
    bool      used;
    uint8_t   gen;
    uint32_t  cfd;          // the container's fd for it (instance generation inside)
    uint32_t  cgen;         // container instance it belongs to
    uint32_t  pages;
    uint64_t* frames;
    uint32_t  cache;
    uint32_t  fdrefs;
    uint8_t   armed, ready;     // LXDRI_FDOP_ARM_* bits: asked, answered (one shot, see FdPoll)
};
constexpr int MAXDMA = 1024;      // an id is gen << 12 | index, like the sync fds below
Dmabuf    g_dma[MAXDMA];
uint8_t   g_dma_gen;
// SYNCOBJ_HANDLE_TO_FD creates a sync_file or drm_syncobj_file that the kernel does
// not interpret. it keeps the file alive until the last process fd is gone.
struct SyncFd {
    bool      used;
    uint8_t   gen;
    uint32_t  cfd;
    uint32_t  cgen;
    uint32_t  refs;
    uint8_t   armed, ready;     // a signaled sync_file stays signaled
};
constexpr int MAXSYNC = 1024;
SyncFd    g_syncfd[MAXSYNC];
uint8_t   g_syncfd_gen;

uint32_t  g_dpend[2048];      // container fds whose release could not be queued yet (closeq full)
uint32_t  g_ndpend;

void dmabuf_release_locked(uint32_t cfd) {
    if (g_ndpend < 2048) { g_dpend[g_ndpend++] = cfd; return; }
    // not reachable (at most 2048 container fds exist, each queued once): if it ever is, say so; the container keeps that one file
    static bool warned;
    if (!warned) { warned = true; SerialLogger::Log("[kld-warn] dri: pending dma-buf release list full, one container file stays referenced\r\n"); }
}

void flush_closes_locked() {
    if (!g_ring) return;
    while (g_ndpend) {
        lxdri_hdr* h = H();
        uint32_t prod = h->closeq_prod;
        uint32_t cons = __atomic_load_n(&h->closeq_cons, __ATOMIC_ACQUIRE);
        if (prod - cons >= LXDRI_CLOSEQ) break;
        h->closeq[prod % LXDRI_CLOSEQ] = LXDRI_CLOSE_DMABUF | g_dpend[--g_ndpend];
        __atomic_store_n(&h->closeq_prod, prod + 1, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0; i < LXDRI_FILES; i++) {
        File& f = g_file[i];
        if (!f.used || !f.close_pending) continue;
        lxdri_hdr* h = H();
        uint32_t prod = h->closeq_prod;
        uint32_t cons = __atomic_load_n(&h->closeq_cons, __ATOMIC_ACQUIRE);
        if (prod - cons >= LXDRI_CLOSEQ) return;
        h->closeq[prod % LXDRI_CLOSEQ] = (f.gen << 8) | i;
        f.pos = prod;
        __atomic_store_n(&h->closeq_prod, prod + 1, __ATOMIC_RELEASE);
        f.close_pending = false;
        f.closing = true;
    }
}

void reap_closed_locked() {
    if (!g_ring) return;
    uint32_t cons = __atomic_load_n(&H()->closeq_cons, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < LXDRI_FILES; i++) {
        File& f = g_file[i];
        if (f.used && f.closing && (int32_t)(cons - f.pos) > 0) { f.used = false; f.closing = false; }
    }
}

void drop_ring_refs(bool unmap, uint64_t as) {
    // the allocation reference is dropped frame by frame; the container's mapping
    // reference goes with its address space (or with the explicit unmap, which waits for
    // the shootdown proof).
    if (unmap) { unmap_defer(as, g_ring_va, nullptr, g_ring_phys, LXDRI_RING_PAGES, 2); return; }
    for (uint32_t i = 0; i < LXDRI_RING_PAGES; i++)
        PMM::FreeFrame(g_ring_phys + (uint64_t)i * PG);
}

// drop every object. caller does NOT hold g_lock.
// device addresses: iova == physical, but with a VT-d domain active every frame the device may
// reach is mapped in the container's domain for exactly the life of the object, run by run. without a domain
// MapDma is a no-op and the bus address is the physical address.
template <typename F> static void for_runs(const uint64_t* fr, uint64_t n, F fn) {
    uint64_t i = 0;
    while (i < n) {
        uint64_t k = 1;
        while (i + k < n && fr[i + k] == fr[i] + k * PG) k++;
        fn(fr[i], (uint32_t)k);
        i += k;
    }
}
static bool iommu_map_frames(uint64_t as, const uint64_t* fr, uint64_t n) {
    uint64_t done = 0;
    bool ok = true;
    for_runs(fr, n, [&](uint64_t base, uint32_t k) {
        if (!ok) return;
        if (!KldIommu::MapDma(as, base, k)) { ok = false; return; }
        done += k;
    });
    if (!ok) {      // undo exactly what was mapped
        uint64_t seen = 0;
        for_runs(fr, n, [&](uint64_t base, uint32_t k) {
            if (seen + k <= done) KldIommu::UnmapDma(as, base, k);
            seen += k;
        });
    }
    return ok;
}
static void iommu_unmap_frames(uint64_t as, const uint64_t* fr, uint64_t n) {
    for_runs(fr, n, [&](uint64_t base, uint32_t k) { KldIommu::UnmapDma(as, base, k); });
}

static Obj* obj_find_locked(uint32_t id) {
    uint32_t slot = id & (MAXOBJ - 1);
    return (id && (int)slot < g_nobj && g_obj[slot].used && g_obj[slot].id == id) ? &g_obj[slot] : nullptr;
}

// pte attribute bits of a caching mode: pat index 1 = write-combining (pwt), 3 = uncached (pwt|pcd), as the boot code
// programs the pat msr for the framebuffer.
static uint64_t cache_pte(uint32_t mode) {
    return mode == LXDRI_CACHE_WC ? PTE_PWT : mode == LXDRI_CACHE_UC ? (PTE_PWT | PTE_PCD) : 0;
}

void drop_objects(bool unmap, uint64_t as) {
    for (int i = 0; i < g_nobj; i++) {
        Obj o;
        {
            SpinLockGuard g(g_lock);
            if (!g_obj[i].used || !g_obj[i].id) continue;
            o = g_obj[i];
            g_obj[i].used = false;
            g_obj_pages -= o.pages;
        }
        if (unmap) { iommu_unmap_frames(as, o.frames, o.pages); unmap_defer(as, o.va, o.frames, 0, o.pages, 2); }   // owner + mapping references, after the proof
        else for (uint32_t k = 0; k < o.pages; k++) PMM::FreeFrame(o.frames[k]);   // owner reference; the dying address space drops the mapping one
        KernelHeap::Free(o.frames);
    }
}

void detach_common(uint64_t as, bool explicit_unmap) {
    uint32_t wake[LXDRI_SLOTS]; int nw = 0;
    uint64_t rphys = 0;
    uint32_t fwake[LXDRI_FILES]; int nfw = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return;
        for (uint32_t i = 0; i < LXDRI_FILES; i++)       // the real id (generation << 8 | index) is what a reader waits on
            if (g_file[i].used) fwake[nfw++] = (g_file[i].gen << 8) | i;
        g_attached = false;
        g_ndpend = 0;              // nobody left to tell
        nw = fail_all_locked(wake);
        evfd_drop_all_locked();    // every eventfd ctx the container held
        rphys = g_ring_phys;
        g_ring = nullptr;
        g_minors = 0;
    }
    for (int i = 0; i < nw; i++) LinuxSyscallDriWake(wake[i]);
    for (int i = 0; i < nfw; i++) LinuxSyscallDriFileWake(fwake[i]);   // blocked readers and pollers see the file die
    drop_objects(explicit_unmap, as);
    (void)rphys;
    drop_ring_refs(explicit_unmap, as);
    DriDev::OnDetach();
    SerialLogger::Log("[kld-dri] container detached; open files are dead, free frames ");
    SerialLogger::LogDec((int)PMM::GetFreeFrames());
    SerialLogger::Log("\r\n");
}

}  // namespace

static void abandon_locked(uint32_t slot, uint64_t* wake_ack);
static Dmabuf* dma_find_locked(uint32_t id);
static SyncFd* syncfd_find_locked(uint32_t id);
#ifndef KLD_DRI_MARK
#define KLD_DRI_MARK 0u          // the second server puts its mark on ids that go into a caller's fd table
#endif
static void ring_doorbell_locked(uint64_t* wake);
static void open_orphan_locked(uint32_t file, int64_t result, uint64_t* wake);

void SetNoFlush(bool on) { g_noflush = on; }

bool Attached() { return __atomic_load_n(&g_attached, __ATOMIC_ACQUIRE); }

// files
int FileAlloc(uint32_t minor) {
    SpinLockGuard g(g_lock);
    if (!g_attached) return -19;
    uint32_t bit = (minor == 0) ? 1u : (minor == 128 ? 2u : 0u);
    if (!(g_minors & bit)) return -19;
    reap_closed_locked();
    flush_closes_locked();
    for (uint32_t i = 0; i < LXDRI_FILES; i++) {
        File& f = g_file[i];
        if (f.used) continue;
        f.used = true; f.closing = false; f.close_pending = false; f.close_on_reply = false;
        f.gen = (f.gen + 1) & 0xFFFFFu;     // bit 28 of an id names the server
        if (f.gen == 0) f.gen = 1;
        f.cgen = g_cgen;
        f.minor = minor;
        return (int)((f.gen << 8) | i);
    }
    return -24;
}

void FileFree(uint32_t id) {
    SpinLockGuard g(g_lock);
    File& f = g_file[id & 0xFF];
    if (f.used && f.gen == (id >> 8) && !f.closing) { f.used = false; f.close_pending = false; }
}

void FileClose(uint32_t id) {
    uint64_t wk = 0;
    uint64_t wacks[LXDRI_SLOTS]; uint32_t wslots[LXDRI_SLOTS]; int nw = 0;
    {
        SpinLockGuard g(g_lock);
        File& f = g_file[id & 0xFF];
        if (!f.used || f.gen != (id >> 8) || f.closing || f.close_pending) return;
        // a thread of this process still parked on this file must not resume into a closed one
        for (uint32_t i = 0; i < LXDRI_SLOTS; i++) {
            if (g_req[i].used && g_req[i].file == id && g_req[i].task) {
                uint64_t w = 0;
                abandon_locked(i, &w);
                wacks[nw] = w; wslots[nw] = i; nw++;
            }
        }
        if (!g_attached || f.cgen != g_cgen) f.used = false;   // dead file: nothing to release
        else {
            f.close_pending = true;
            flush_closes_locked();
            if (f.closing) ring_doorbell_locked(&wk);   // wake a worker so the release does not wait
        }
    }
    for (int i = 0; i < nw; i++) {
        if (wacks[i]) LinuxSyscallFutexWakePhys(wacks[i], 8);
        LinuxSyscallDriWake(wslots[i]);
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 8);
    LinuxSyscallDriFileWake(id);      // a read or poll parked on this very file by another thread
}

bool FileAlive(uint32_t id) {
    SpinLockGuard g(g_lock);
    File& f = g_file[id & 0xFF];
    return g_attached && f.used && f.gen == (id >> 8) && !f.closing && !f.close_pending && f.cgen == g_cgen;
}

uint32_t FileEvBytes(uint32_t id) {
    SpinLockGuard g(g_lock);
    File& f = g_file[id & 0xFF];
    if (!g_attached || !g_ring || !f.used || f.gen != (id >> 8)) return 0;
    return F(id & 0xFF)->ev_bytes;
}

uint32_t FileMinor(uint32_t id) {
    SpinLockGuard g(g_lock);
    return g_file[id & 0xFF].minor;
}

bool MinorAvailable(uint32_t minor) {
    SpinLockGuard g(g_lock);
    uint32_t bit = (minor == 0) ? 1u : (minor == 128 ? 2u : 0u);
    return g_attached && (g_minors & bit);
}

// requests (caller side)
int FindByTask(Process* task) {
    SpinLockGuard g(g_lock);
    for (uint32_t i = 0; i < LXDRI_SLOTS; i++)
        if (g_req[i].used && g_req[i].task == task) return (int)i;
    return -1;
}

// the pending request of this task, only if it is the very syscall that resumes now (same kind, file,
// cmd, argument, offset and length); a different one means the old call was interrupted (a signal
// handler issued its own) and is abandoned, so a reply never reaches the wrong syscall. -1: none.
int FindBound(Process* task, uint32_t kind, uint32_t file, uint32_t cmd, uint64_t arg, uint64_t mm_off, uint64_t mm_len) {
    uint64_t wk = 0;
    int found = -1;
    {
        SpinLockGuard g(g_lock);
        for (uint32_t i = 0; i < LXDRI_SLOTS; i++) {
            Req& r = g_req[i];
            if (!r.used || r.task != task) continue;
            if (r.kind == kind && (file == ~0u || r.file == file) && r.cmd == cmd && r.arg == arg && r.mm_off == mm_off && r.mm_len == mm_len)
                found = (int)i;
            else
                abandon_locked(i, &wk);
            break;
        }
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 8);
    return found;
}

uint32_t ReqFile(int slot) {
    SpinLockGuard g(g_lock);
    return (slot >= 0 && slot < (int)LXDRI_SLOTS && g_req[slot].used) ? g_req[slot].file : 0;
}

int Submit(Process* task, uint64_t as, uint32_t kind, uint32_t file, uint32_t cmd,
           uint64_t arg, uint32_t pid, uint32_t tgid, uint32_t euid, uint32_t egid,
           uint32_t flags, uint64_t mm_off, uint64_t mm_len, uint32_t mm_prot, uint32_t mm_flags,
           uint32_t aux_cfd, uint32_t aux_fd) {
    dq_drain();
    uint64_t wk;
    int idx = -1;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || !g_ring) return -19;
        for (uint32_t i = 0; i < LXDRI_SLOTS; i++) {
            if (g_req[i].used) { if (task && g_req[i].task == task) return -16; continue; }
            if (idx < 0) idx = (int)i;
        }
        if (idx < 0) return -11;   // all slots busy: caller retries
        Req& r = g_req[idx];
        uint32_t gen = r.gen + 1;
        memset(&r, 0, sizeof(r));
        r.used = true; r.gen = gen; r.task = task; r.as = as; r.kind = kind; r.file = file;
        r.cmd = cmd; r.arg = arg; r.mm_off = mm_off; r.mm_len = mm_len;
        if (!task) { r.kreq = true; r.cookie = mm_len; }
        for (int i = 0; i < OFREQ_MAX; i++) r.of_fd[i] = -1;
        lxdri_slot* s = S((uint32_t)idx);
        s->kind = kind; s->file_id = file; s->cmd = cmd; s->arg = arg;
        s->pid = pid; s->tgid = tgid; s->euid = euid; s->egid = egid;
        s->req_id = ((uint64_t)gen << 8) | (uint32_t)idx;
        s->mm_offset = mm_off; s->mm_len = mm_len; s->mm_prot = mm_prot; s->mm_flags = mm_flags;
        s->open_flags = flags; s->open_minor = (kind == LXDRI_K_OPEN) ? cmd : 0;
        s->ua_ptr = 0; s->ua_len = 0; s->ua_dir = 0; s->ua_res = 0;
        s->result = 0; s->nseg = 0; s->reply_flags = 0;
        s->aux_cfd = aux_cfd; s->aux_fd = aux_fd; s->exp_cfd = 0; s->exp_flags = 0;
        __atomic_store_n(&s->state, LXDRI_S_QUEUED, __ATOMIC_RELEASE);
        __atomic_fetch_add(&H()->doorbell, 1u, __ATOMIC_RELEASE);
        wk = g_ring_phys + __builtin_offsetof(lxdri_hdr, doorbell);
    }
    LinuxSyscallFutexWakePhys(wk, 1);
    return idx;
}

// a question of the kernel's own (LXDRI_FDOP_*) about a container fd: nobody sleeps on it, the reply comes to
// DriDev::KDone(op, cookie, result) in the container's syscall, or with -19 when the container dies.
int KSubmit(uint32_t fdop, uint32_t cfd, uint64_t a0, uint64_t a1, uint64_t cookie, uint32_t stride, uint32_t offset) {
    return Submit(nullptr, 0, LXDRI_K_FDOP, cfd, fdop, a0, 0, 0, 0, 0, 0, a1, cookie, stride, offset);
}

bool EvReady(uint32_t fid) {          // a blocked read() of a drm file: an event is pending, or the file died
    return !FileAlive(fid) || FileEvBytes(fid) != 0;
}

bool ReqReady(uint32_t slot) {
    if (slot >= LXDRI_SLOTS) return true;
    SpinLockGuard g(g_lock);
    return !g_req[slot].used || g_req[slot].st != 0;
}

int Poll(int slot, UaReq* ua, Reply* rep) {
    if (slot < 0 || slot >= (int)LXDRI_SLOTS) return POLL_DONE;
    SpinLockGuard g(g_lock);
    Req& r = g_req[slot];
    if (!r.used) { rep->result = -5; rep->nseg = 0; rep->file = 0; rep->exp_cfd = 0; return POLL_DONE; }
    if (r.st == 2) { *rep = r.rep; rep->file = r.file; return POLL_DONE; }
    if (r.st == 1 && !r.abandoned && g_ring) {
        ua->ptr = r.ua_ptr; ua->len = r.ua_len; ua->dir = r.ua_dir;
        ua->bounce_phys = g_ring_phys + LXDRI_BOUNCE_OFF((uint32_t)slot);
        for (uint32_t k = 0; k < LXDRI_BOUNCE / PG; k++) PMM::RetainFrame(ua->bounce_phys + (uint64_t)k * PG);
        r.ua_inflight = true;
        return POLL_UACC;
    }
    return POLL_WAIT;
}

void UaFinish(int slot, const UaReq* ua, int64_t not_copied) {
    uint64_t wk = 0;
    {
        SpinLockGuard g(g_lock);
        Req& r = g_req[slot];
        if (r.used && r.st == 1 && g_ring) {
            lxdri_slot* s = S((uint32_t)slot);
            s->ua_res = not_copied;
            __atomic_fetch_add(&s->ua_ack, 1u, __ATOMIC_RELEASE);
            wk = g_ring_phys + LXDRI_SLOT_OFF((uint32_t)slot) + __builtin_offsetof(lxdri_slot, ua_ack);
            r.st = 0;
            r.ua_inflight = false;
            if (not_copied) g_ua_fail++;
        }
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 8);
    dq_push_run(ua->bounce_phys, LXDRI_BOUNCE / PG, 1);   // may be the last reference of a detached ring
}

// the caller leaves (SIGKILL, thread exit). a request still queued is cancelled; one a
// worker already has is abandoned: its uaccess fails, its reply is discarded and the slot
// is recycled by the reply or by container death.
static void ring_doorbell_locked(uint64_t* wake) {
    if (!g_ring) return;
    __atomic_fetch_add(&H()->doorbell, 1u, __ATOMIC_RELEASE);
    *wake = g_ring_phys + __builtin_offsetof(lxdri_hdr, doorbell);
}

// the container's drm_file of an open that nobody will use: close it, but only once the open has
// really finished there (result 0); a failed open left nothing behind. caller holds g_lock.
static void open_orphan_locked(uint32_t file, int64_t result, uint64_t* wake) {
    File& f = g_file[file & 0xFF];
    if (!f.used || f.gen != (file >> 8) || f.closing || f.close_pending) return;
    if (result != 0 || !g_attached || f.cgen != g_cgen) { f.used = false; return; }
    f.close_pending = true;
    flush_closes_locked();
    ring_doorbell_locked(wake);
}

// the caller leaves (SIGKILL, thread exit, a mismatched or stale resume). a request still queued is
// cancelled; one a worker already has is abandoned: its uaccess fails, its reply is discarded and the
// slot is recycled by the reply or by container death.
static void abandon_locked(uint32_t slot, uint64_t* wake_ack) {
    Req& r = g_req[slot];
    if (!r.used) return;
    for (int k = 0; k < OFREQ_MAX; k++)          // give any reservation back
        if (r.of_fd[k] >= 0) { of_pend_clear_locked(r.task, r.of_fd[k]); r.of_fd[k] = -1; }
    if (r.st == 2) {
        if (r.kind == LXDRI_K_OPEN) open_orphan_locked(r.file, r.rep.result, wake_ack);
        r.used = false;
        r.task = nullptr;
        if (g_ring) __atomic_store_n(&S(slot)->state, LXDRI_S_FREE, __ATOMIC_RELEASE);
        return;
    }
    if (g_ring) {
        lxdri_slot* s = S(slot);
        unsigned int q = LXDRI_S_QUEUED;
        if (r.st == 0 && __atomic_compare_exchange_n(&s->state, &q, LXDRI_S_FREE, false,
                                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            r.used = false;        // no worker ever saw it
            r.task = nullptr;
            if (r.kind == LXDRI_K_OPEN) { File& f = g_file[r.file & 0xFF]; if (f.used && f.gen == (r.file >> 8)) f.used = false; }
            return;
        }
        if (r.st == 1 && !r.ua_inflight) {
            s->ua_res = s->ua_len;
            __atomic_fetch_add(&s->ua_ack, 1u, __ATOMIC_RELEASE);
            *wake_ack = g_ring_phys + LXDRI_SLOT_OFF(slot) + __builtin_offsetof(lxdri_slot, ua_ack);
            r.st = 0;
        }
    }
    r.abandoned = true;
    r.task = nullptr;
    // a served open: its file is closed when the reply arrives (op_reply), strictly after the open
    if (r.kind == LXDRI_K_OPEN) { File& f = g_file[r.file & 0xFF]; if (f.used && f.gen == (r.file >> 8)) f.close_on_reply = true; }
}

void Abandon(int slot) {
    if (slot < 0 || slot >= (int)LXDRI_SLOTS) return;
    uint64_t wk = 0;
    {
        SpinLockGuard g(g_lock);
        abandon_locked((uint32_t)slot, &wk);
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 8);
}

void Release(int slot) {
    if (slot < 0 || slot >= (int)LXDRI_SLOTS) return;
    SpinLockGuard g(g_lock);
    Req& r = g_req[slot];
    if (!r.used) return;
    for (int k = 0; k < OFREQ_MAX; k++)          // never left reserved
        if (r.of_fd[k] >= 0) { of_pend_clear_locked(r.task, r.of_fd[k]); r.of_fd[k] = -1; }
    r.used = false;
    r.task = nullptr;
    if (g_ring) __atomic_store_n(&S((uint32_t)slot)->state, LXDRI_S_FREE, __ATOMIC_RELEASE);
}

void TaskGone(Process* task) {
    uint64_t wk[LXDRI_SLOTS]; int n = 0;
    {
        SpinLockGuard g(g_lock);
        for (uint32_t i = 0; i < LXDRI_SLOTS; i++) {
            if (!g_req[i].used || g_req[i].task != task) continue;
            uint64_t w = 0;
            abandon_locked(i, &w);
            if (w) wk[n++] = w;
        }
    }
    for (int i = 0; i < n; i++) LinuxSyscallFutexWakePhys(wk[i], 8);
}

// broker ops (container side)
static int64_t op_attach(Process* cur, uint64_t va, uint64_t pages, uint64_t minors) {
    uint64_t as = cur->address_space;
    if (!DriDev::Enabled()) return KldBroker::KLD_EPERM;
    // only a display family (the manifest "display 1" flag the display bridge attach requires) may
    // be the drm server; one server at a time (the g_attached test below).
    {
        const char* fam = KldBroker::FamilyOfAddressSpace(as);
        if (!fam[0] || !(KldAuto::FamilyFlags(fam) & KldAuto::FAMILY_DISPLAY)) return KldBroker::KLD_EPERM;
    }
    if (pages != LXDRI_RING_PAGES || (minors & ~3ull) || !minors) return KldBroker::KLD_EINVAL;
    if (!va_free(as, va, pages)) return KldBroker::KLD_EBUSY;
    {
        SpinLockGuard g(g_lock);
        if (g_attached) return KldBroker::KLD_EBUSY;
    }
    if (!g_nobj) {
        Obj* t = (Obj*)KernelHeap::Alloc(MAXOBJ * sizeof(Obj));
        if (!t) return KldBroker::KLD_ENOMEM;
        memset(t, 0, MAXOBJ * sizeof(Obj));
        SpinLockGuard g(g_lock);
        if (!g_nobj) { g_obj = t; g_nobj = MAXOBJ; t = nullptr; }
        if (t) KernelHeap::Free(t);
    }
    uint64_t phys = PMM::AllocContiguousIdentity(pages);
    if (!phys) return KldBroker::KLD_ENOMEM;
    if (phys + pages * PG > (16ull << 30)) { PMM::FreeContiguous(phys, pages); return KldBroker::KLD_ENOMEM; }
    memset(PMM::PhysToVirt(phys), 0, pages * PG);
    for (uint64_t i = 0; i < pages; i++) PMM::RetainFrame(phys + i * PG);   // mapping reference
    uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
    bool ammh = lsx::mm_lock_as(as);   // step B: container as pte writes
    for (uint64_t i = 0; i < pages; i++) {
        if (!KernelVMM::MapPageInAddressSpace(as, va + i * PG, phys + i * PG, fl)) {
            unmap_unseen(as, va, i);      // never visible to the container: no proof needed
            if (ammh) lsx::mm_unlock_as(as);
            for (uint64_t j = 0; j < pages; j++) PMM::FreeFrame(phys + j * PG);
            for (uint64_t j = 0; j < pages; j++) PMM::FreeFrame(phys + j * PG);
            return KldBroker::KLD_ENOMEM;
        }
    }
    if (ammh) lsx::mm_unlock_as(as);
    bool lost = false;
    {
        SpinLockGuard g(g_lock);
        if (g_attached) {
            lost = true;     // another attach won the race
        } else {
            lxdri_hdr* h = (lxdri_hdr*)PMM::PhysToVirt(phys);
            h->magic = LXDRI_MAGIC; h->version = LXDRI_VERSION;
            h->nslots = LXDRI_SLOTS; h->nfiles = LXDRI_FILES;
            h->minors = (uint32_t)minors;
            h->test = DriDev::TestId();
            g_ring = (uint8_t*)h;
            g_ring_phys = phys; g_ring_va = va; g_as = as;
            g_minors = (uint32_t)minors;
            g_cpid = (uint32_t)cur->pid;
            g_cgen++;
            g_attached = true;
            memset(g_req, 0, sizeof(g_req));
        }
    }
    if (lost) {
        unmap_unseen(as, va, pages);
        for (uint64_t j = 0; j < pages; j++) PMM::FreeFrame(phys + j * PG);
        for (uint64_t j = 0; j < pages; j++) PMM::FreeFrame(phys + j * PG);
        return KldBroker::KLD_EBUSY;
    }
    DriDev::OnAttach(as, (uint32_t)minors, KldBroker::FamilyOfAddressSpace(as));
    SerialLogger::Log("[kld-dri] container attached, minors=");
    SerialLogger::LogDec((int)minors);
    SerialLogger::Log("\r\n");
    return KldBroker::KLD_OK;
}

static int64_t op_uaccess(uint64_t as, uint64_t req, uint64_t ptr, uint64_t len, uint64_t dir) {
    uint32_t idx = (uint32_t)(req & 0xFF);
    uint32_t gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS || len == 0 || len > LXDRI_BOUNCE) return -1;
    if (dir != LXDRI_UA_FROM_USER && dir != LXDRI_UA_TO_USER) return -1;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as || !g_ring) return -1;
        Req& r = g_req[idx];
        g_ua_ops++;
        if (!r.used || r.gen != gen || r.abandoned || r.st != 0) { g_ua_fail++; return -1; }
        if (__atomic_load_n(&S(idx)->state, __ATOMIC_ACQUIRE) != LXDRI_S_SERVING) return -1;
        if (r.ua_total + len > UA_BUDGET) { g_ua_fail++; return -1; }
        if (ptr >= TASK_SIZE || ptr + len < ptr || ptr + len > TASK_SIZE) { g_ua_fail++; return -1; }
        r.ua_total += len;
        r.ua_ptr = ptr; r.ua_len = (uint32_t)len; r.ua_dir = (uint32_t)dir;
        r.st = 1;
    }
    LinuxSyscallDriWake(idx);
    return 0;
}

static int64_t op_reply(uint64_t as, uint64_t req, int64_t result) {
    uint32_t idx = (uint32_t)(req & 0xFF);
    uint32_t gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS) return KldBroker::KLD_EINVAL;
    bool wake = false, kdone = false;
    uint32_t kop = 0; uint64_t kcookie = 0;
    uint64_t wkdb = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as || !g_ring) return KldBroker::KLD_EPERM;
        Req& r = g_req[idx];
        if (!r.used || r.gen != gen || r.st == 2) return KldBroker::KLD_EINVAL;
        lxdri_slot* s = S(idx);
        if (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != LXDRI_S_SERVING) return KldBroker::KLD_EINVAL;
        if (r.kreq) {
            kdone = true; kop = r.cmd; kcookie = r.cookie;
            r.used = false;
            __atomic_store_n(&s->state, LXDRI_S_FREE, __ATOMIC_RELEASE);
        } else if (r.abandoned) {
            if (r.kind == LXDRI_K_OPEN) open_orphan_locked(r.file, result, &wkdb);
            if (s->exp_cfd) { dmabuf_release_locked(s->exp_cfd); flush_closes_locked(); ring_doorbell_locked(&wkdb); }   // nobody will take the exported fd
            r.used = false;
            __atomic_store_n(&s->state, LXDRI_S_FREE, __ATOMIC_RELEASE);
        } else {
            r.rep.result = result;
            uint32_t ns = s->nseg;
            if (ns > LXDRI_MAX_SEG) ns = 0;
            r.rep.nseg = ns;
            r.rep.flags = s->reply_flags;
            r.rep.exp_cfd = s->exp_cfd; r.rep.exp_flags = s->exp_flags;
            for (uint32_t i = 0; i < ns; i++) {
                r.rep.seg[i].obj = s->seg[i].obj; r.rep.seg[i].first = s->seg[i].first;
                r.rep.seg[i].npages = s->seg[i].npages; r.rep.seg[i].flags = s->seg[i].flags;
            }
            r.st = 2;
            g_req_ok++;
            wake = true;
        }
    }
    if (wkdb) LinuxSyscallFutexWakePhys(wkdb, 8);
    if (wake) LinuxSyscallDriWake(idx);
    if (kdone) DriDev::KDone(kop, kcookie, result);
    return KldBroker::KLD_OK;
}

// the fence behind a container fd signaled: remember it and wake whoever polls the fd
static int64_t op_fd_ready(uint64_t as, uint64_t cfd, uint64_t bits) {
    uint32_t wk[8]; int n = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return KldBroker::KLD_EPERM;
        for (int k = 0; k < MAXSYNC && n < 8; k++) {
            SyncFd& f = g_syncfd[k];
            if (f.used && f.cgen == g_cgen && f.cfd == cfd) { f.ready = 1; wk[n++] = FDKEY_SYNC | (uint32_t)k; }
        }
        for (int k = 0; k < MAXDMA && n < 8; k++) {
            Dmabuf& d = g_dma[k];
            if (d.used && d.cgen == g_cgen && d.cfd == cfd) { d.ready |= (uint8_t)bits; d.armed &= (uint8_t)~bits; wk[n++] = FDKEY_DMA | (uint32_t)k; }
        }
    }
    for (int i = 0; i < n; i++) LinuxSyscallDriFileWake(wk[i]);
    return KldBroker::KLD_OK;
}

// poll() on a sync or dma-buf fd. want = LXDRI_FDOP_ARM_* bits; returns the ones that hold now. a dma-buf's answer is
// used up by the poll that sees it: the buffer may be busy again by the next one, so that one asks again. an fd whose
// container is gone is ready: nothing will ever signal it.
uint32_t FdPoll(bool sync, uint32_t id, uint32_t want) {
    uint32_t cfd = 0, ask = 0, have = 0;
    {
        SpinLockGuard g(g_lock);
        if (sync) {
            SyncFd* f = syncfd_find_locked(id);
            if (!f || !g_attached || f->cgen != g_cgen || f->ready) return want;
            if (!f->armed) { f->armed = 1; ask = LXDRI_FDOP_ARM_READ; }
            cfd = f->cfd;
        } else {
            Dmabuf* d = dma_find_locked(id);
            if (!d || !g_attached || d->cgen != g_cgen) return want;
            have = d->ready & want;
            d->ready &= (uint8_t)~have;
            ask = want & ~have & ~(uint32_t)d->armed;
            d->armed |= (uint8_t)ask;
            cfd = d->cfd;
        }
    }
    for (uint32_t b = 1; b <= 2; b <<= 1)
        if ((ask & b) && KSubmit(b, cfd, 0, 0, sync ? FDKEY_SYNC | id : FDKEY_DMA | id) < 0) FdUnarm(sync, id, b);
    return have;
}

void FdUnarm(bool sync, uint32_t id, uint32_t bits) {      // the question got lost or failed: the next poll asks again
    SpinLockGuard g(g_lock);
    if (sync) { SyncFd* f = syncfd_find_locked(id); if (f) f->armed = 0; }
    else { Dmabuf* d = dma_find_locked(id); if (d) d->armed &= (uint8_t)~bits; }
}

uint32_t FdPollKey(bool sync, uint32_t id) { return sync ? FDKEY_SYNC | (id & (MAXSYNC - 1)) : FDKEY_DMA | (id & (MAXDMA - 1)); }

// a bounded wait in the container asks: has the caller of this request gone (killed, terminated but
// not yet reaped, abandoned)? if so the request is abandoned here, so the worker can fail its access
// and move on.
static int64_t op_ua_check(uint64_t as, uint64_t req) {
    uint32_t idx = (uint32_t)(req & 0xFF);
    uint32_t gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS) return KldBroker::KLD_EINVAL;
    uint64_t wk = 0;
    int64_t gone = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as || !g_ring) return KldBroker::KLD_EPERM;
        Req& r = g_req[idx];
        if (!r.used || r.gen != gen) return 1;
        if (r.abandoned) return 1;
        if (!r.task || r.task->state == Process_Terminated) {
            abandon_locked(idx, &wk);
            gone = 1;
        }
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 8);
    return gone;
}

// gpu memory is ordinary ram: half of it at most, and never the last of it. a client that asks for more gets
// ENOMEM like on a card that is full; the desktop keeps what it needs.
static bool obj_room_locked(uint64_t pages) {
    uint64_t total = PMM::GetTotalFrames(), keep = total / 16;
    if (keep < 16384) keep = 16384;                // 64 MiB
    return g_obj_pages + pages <= total / 2 && PMM::GetFreeFrames() > pages + keep;
}

static int64_t op_obj_alloc(Process* cur, uint64_t va, uint64_t pages) {
    uint64_t as = cur->address_space;
    if (pages == 0 || pages > OBJ_MAX_PAGES) return KldBroker::KLD_EINVAL;
    int slot = -1;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return KldBroker::KLD_EPERM;
        if (!obj_room_locked(pages)) return KldBroker::KLD_ENOMEM;
        for (int k = 0; k < g_nobj; k++) { int i = (int)((g_obj_cur + (uint32_t)k) % MAXOBJ); if (!g_obj[i].used) { slot = i; break; } }
        if (slot < 0) return KldBroker::KLD_ENOSPC;
        g_obj_cur = (uint32_t)slot + 1;
        g_obj[slot].used = true;          // reserved, not yet visible to resolve (id 0)
        g_obj[slot].id = 0;
        g_obj[slot].pages = (uint32_t)pages;
        g_obj[slot].frames = nullptr;
        g_obj_pages += pages;
    }
    uint64_t* frames = (uint64_t*)KernelHeap::Alloc(pages * 8);
    bool ok = frames && va_free(as, va, pages);
    uint64_t got = 0;
    if (ok) {
        uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
        bool ommh = lsx::mm_lock_as(as);   // step B
        // runs of up to 2 MiB when the allocator has them, single frames when it does not: an object never needs
        // physically contiguous memory (the frame list is the truth, per page)
        while (got < pages && ok) {
            uint64_t want = pages - got; if (want > 512) want = 512;
            uint64_t base = 0, n = 1;
            for (uint64_t t = want; t >= 16 && !base; t /= 2) { base = PMM::AllocContiguous(t); if (base) n = t; }
            if (!base) { base = PMM::AllocFrame(); n = 1; }
            if (!base) { ok = false; break; }
            for (uint64_t k = 0; k < n; k++) {
                uint64_t f = base + k * PG;
                memset(PMM::PhysToVirt(f), 0, PG);
                PMM::RetainFrame(f);     // container mapping reference
                frames[got] = f;
                if (!KernelVMM::MapPageInAddressSpace(as, va + got * PG, f, fl)) {
                    PMM::FreeFrame(f); PMM::FreeFrame(f);
                    for (uint64_t j = k + 1; j < n; j++) PMM::FreeFrame(base + j * PG);   // never retained
                    ok = false; break;
                }
                got++;
            }
        }
        if (ommh) lsx::mm_unlock_as(as);
        if (ok && !iommu_map_frames(as, frames, pages)) ok = false;   // the device can reach them only through its domain
    }
    if (!ok) {
        unmap_unseen(as, va, got);        // never visible to the container: no proof needed
        for (uint64_t k = 0; k < got; k++) { PMM::FreeFrame(frames[k]); PMM::FreeFrame(frames[k]); }
        if (frames) KernelHeap::Free(frames);
        SpinLockGuard g(g_lock);
        g_obj[slot].used = false;
        g_obj_pages -= pages;
        return KldBroker::KLD_ENOMEM;
    }
    bool gone = false;
    uint32_t id = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) {
            gone = true;
            g_obj[slot].used = false;
            g_obj_pages -= pages;
        } else {
            g_obj[slot].va = va;
            g_obj[slot].frames = frames;
            g_obj[slot].cache = LXDRI_CACHE_WB;
            if (!(++g_obj_next & 0x1FFFF)) g_obj_next = 1;
            id = (g_obj_next & 0x1FFFF) << 14 | (uint32_t)slot;
            g_obj[slot].id = id;
        }
    }
    if (gone) {
        // the container went away while the object was being built.
        for (uint64_t k = 0; k < pages; k++) PMM::FreeFrame(frames[k]);
        KernelHeap::Free(frames);
        return KldBroker::KLD_EPERM;
    }
    return (int64_t)id;
}

// the bus addresses of an object's pages, as physically contiguous runs, written into the container's own memory
static bool op_event(uint64_t as, uint64_t id) {
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return false;
        File& f = g_file[id & 0xFF];
        if (!f.used || f.gen != (id >> 8)) return false;
    }
    LinuxSyscallDriFileWake((uint32_t)id);
    return true;
}

static int64_t op_obj_runs(uint64_t as, uint64_t id, uint64_t first, uint64_t out_va, uint64_t max) {
    lxdri_run tmp[64];
    if (!id || max == 0 || max > 64 || !out_va) return KldBroker::KLD_EINVAL;
    uint32_t n = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return KldBroker::KLD_EPERM;
        Obj* o = nullptr;
        o = obj_find_locked((uint32_t)id);
        if (!o || first >= o->pages) return KldBroker::KLD_EINVAL;
        uint64_t i = first;
        while (i < o->pages && n < max) {
            uint64_t k = 1;
            while (i + k < o->pages && o->frames[i + k] == o->frames[i] + k * PG) k++;
            tmp[n].bus = o->frames[i]; tmp[n].pages = (uint32_t)k; tmp[n].flags = 0;
            n++; i += k;
        }
    }
    if (UAccess::CopyToUser(out_va, tmp, (uint64_t)n * sizeof(lxdri_run))) return KldBroker::KLD_EINVAL;
    return (int64_t)n;
}

// write-back / write-combining / uncached for the container's mapping of an object, remembered for later caller
// mappings. the lines of the pages are written back and invalidated first (the direct map keeps its own write-back
// alias, which is why the cache must be clean before the memory type changes), then every live pte is rewritten and a
// shootdown that started after the rewrite must be acked by every cpu before the call returns.
static int64_t op_obj_caching(uint64_t as, uint64_t id, uint64_t mode) {
    if (mode > LXDRI_CACHE_UC) return KldBroker::KLD_EINVAL;
    uint64_t va, pages; uint64_t* fr; uint32_t old;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return KldBroker::KLD_EPERM;
        Obj* o = nullptr;
        o = obj_find_locked((uint32_t)id);
        if (!o) return KldBroker::KLD_EINVAL;
        if (o->cache == mode) return KldBroker::KLD_OK;
        if (o->busy) return KldBroker::KLD_EBUSY;
        // an object whose frames are mapped anywhere else (a caller mapping, a dma-buf) has more than the two references
        // the object itself holds (owner + container mapping): two memory types on one frame are undefined on x86
        for (uint32_t i = 0; i < o->pages; i++)
            if (PMM::GetFrameRefCount(o->frames[i]) > 2) return KldBroker::KLD_EBUSY;
        o->busy = true;             // OBJ_FREE answers EBUSY while we use the frames below
        old = o->cache;
        o->cache = (uint32_t)mode;
        va = o->va; pages = o->pages; fr = o->frames;
    }
    int64_t ret = KldBroker::KLD_OK;
    for (uint64_t i = 0; i < pages; i++) {
        volatile uint8_t* p = (volatile uint8_t*)PMM::PhysToVirt(fr[i]);
        for (uint64_t b = 0; b < PG; b += 64) __asm__ __volatile__("clflush %0" :: "m"(p[b]) : "memory");
    }
    __asm__ __volatile__("mfence" ::: "memory");
    uint64_t base = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
    uint64_t done = 0;
    for (; done < pages; done++)
        if (!KernelVMM::ProtectPageInAddressSpace(as, va + done * PG, base | cache_pte((uint32_t)mode))) { ret = KldBroker::KLD_EINVAL; break; }
    if (ret != KldBroker::KLD_OK)       // put the pages already changed back to the old type
        for (uint64_t i = 0; i < done; i++) KernelVMM::ProtectPageInAddressSpace(as, va + i * PG, base | cache_pte(old));
    uint64_t stamp = SMP::TlbFlushStartSeq();
    if (SMP::OnlineCount() > 1) {
        int tries = 0;
        do { SMP::BroadcastTlbFlush(); } while (SMP::TlbFlushFullSeq() <= stamp && ++tries < 20);
        if (ret == KldBroker::KLD_OK && SMP::TlbFlushFullSeq() <= stamp) ret = KldBroker::KLD_EBUSY;
    } else {
        for (uint64_t i = 0; i < pages; i++) KernelVMM::InvalidatePage(va + i * PG);
    }
    {
        SpinLockGuard g(g_lock);
        Obj* o = obj_find_locked((uint32_t)id);
        if (o) { o->busy = false; if (ret == KldBroker::KLD_EINVAL) o->cache = old; }
    }
    return ret;
}

static int64_t op_obj_free(uint64_t as, uint64_t id) {
    Obj o; bool found = false;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return KldBroker::KLD_EPERM;
        Obj* f = obj_find_locked((uint32_t)id);
        if (f) {
            if (f->busy) return KldBroker::KLD_EBUSY;
            o = *f; found = true;
            f->used = false;
            g_obj_pages -= o.pages;
        }
    }
    if (!found) return KldBroker::KLD_EINVAL;
    // caller mappings keep their own references
    iommu_unmap_frames(as, o.frames, o.pages);      // out of the device's domain BEFORE the frames can be freed
    unmap_defer(as, o.va, o.frames, 0, o.pages, 2);
    KernelHeap::Free(o.frames);
    return KldBroker::KLD_OK;
}

int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t as = cur->address_space;
    dq_drain();
    switch (op) {
        case LX_KLD_OP_DRI_UA_CHECK:  return op_ua_check(as, a0);
        case LX_KLD_OP_DRI_ATTACH:    return op_attach(cur, a0, a1, a2);
        case LX_KLD_OP_DRI_DETACH:    detach_common(as, true); return KldBroker::KLD_OK;
        case LX_KLD_OP_DRI_UACCESS:   return op_uaccess(as, a0, a1, a2, a3);
        case LX_KLD_OP_DRI_REPLY:     return op_reply(as, a0, (int64_t)a1);
        case LX_KLD_OP_DRI_OBJ_ALLOC: return op_obj_alloc(cur, a0, a1);
        case LX_KLD_OP_DRI_OBJ_FREE:  return op_obj_free(as, a0);
        case LX_KLD_OP_DRI_OBJ_RUNS:  return op_obj_runs(as, a0, a1, a2, a3);
        case LX_KLD_OP_DRI_OBJ_CACHING: return op_obj_caching(as, a0, a1);
        case LX_KLD_OP_DRI_FD_READY:    return op_fd_ready(as, a0, a1);
        case LX_KLD_OP_DRI_EVFD_FDGET:  return op_evfd_fdget(as, a0, a1);
        case LX_KLD_OP_DRI_EVFD_SIGNAL: return op_evfd_signal(as, a0);
        case LX_KLD_OP_DRI_EVFD_PUT:    return op_evfd_put(as, a0);
        case LX_KLD_OP_DRI_FD_RESOLVE:  return op_fd_resolve(as, a0, a1);
        case LX_KLD_OP_DRI_OUT_FENCE_RESERVE: return op_out_fence_reserve(as, a0);
        case LX_KLD_OP_DRI_OUT_FENCE_INSTALL: return op_out_fence_install(as, a0, a1, a2);
        case LX_KLD_OP_DRI_OUT_FENCE_FREE:    return op_out_fence_free(as, a0, a1);
        case LX_KLD_OP_DRI_EVENT:
            if (!op_event(as, a0)) return KldBroker::KLD_EINVAL;
            return KldBroker::KLD_OK;
        case LX_KLD_OP_DRI_DMA_COUNT: {
            if (!DriDev::TestId()) return KldBroker::KLD_EPERM;
            SpinLockGuard g(g_lock);
            int n = 0;
            for (int i = 0; i < MAXDMA; i++) if (g_dma[i].used) n++;
            return n;
        }
        case LX_KLD_OP_DRI_PTE_FLAGS: {     // rig only: read a pte attribute back
            if (!DriDev::TestId()) return KldBroker::KLD_EPERM;
            if (!KernelVMM::QueryMappingInAddressSpace(as, a0 & ~0xFFFull)) return -1;
            return (int64_t)(KernelVMM::QueryPageFlagsInAddressSpace(as, a0 & ~0xFFFull) & (PTE_PWT | PTE_PCD));
        }
        case LX_KLD_OP_DRI_STATUS: {
            // rig only (kurono.kld.dri.test): the counters and the free frame count
            if (!DriDev::TestId()) return KldBroker::KLD_EPERM;
            char b[200]; Status(b, sizeof b);
            SerialLogger::Log("[kld-dri] "); SerialLogger::Log(b);
            // free frames PLUS what the kernel heap arena holds: the heap grows in big steps (24 MiB seen) that
            // would otherwise read as a leak
            return (int64_t)(PMM::GetFreeFrames() + KernelHeap::GetTotal() / 4096);
        }
        case 0xABu:       // rig only: the container ends itself, the way a crash would
            if (!DriDev::TestId()) return KldBroker::KLD_EPERM;
            DriDev::RequestKill((uint32_t)cur->pid);
            return 0;
        case LX_KLD_OP_DRI_CHILD_SPAWN:
        case LX_KLD_OP_DRI_CHILD_KILL:
        case LX_KLD_OP_DRI_CHILD_STATE:
        case LX_KLD_OP_DRI_CHILD_FREE:
            if (!DriDev::TestId()) return KldBroker::KLD_EPERM;
            return DriDev::ChildOp(op, a0, a1);
        default: return KldBroker::KLD_EINVAL;
    }
}

void ContainerGone(uint64_t as) {
    if (!Attached()) return;
    detach_common(as, false);
}

void AsDestroyed(uint64_t as) {
    if (!DriDev::Enabled()) return;   // flag off: this runs on every address space destroy
    if (Attached()) {
        bool is_cont;
        { SpinLockGuard g(g_lock); is_cont = g_attached && g_as == as; }
        if (is_cont) { detach_common(as, false); return; }
    }
    // a caller's address space: its requests are abandoned (uaccess fails, replies
    // discarded). sticky, and no unmap happens here.
    uint64_t wk[LXDRI_SLOTS]; int n = 0;
    {
        SpinLockGuard g(g_lock);
        for (uint32_t i = 0; i < LXDRI_SLOTS; i++) {
            if (!g_req[i].used || g_req[i].as != as) continue;
            uint64_t w = 0;
            abandon_locked(i, &w);
            if (w) wk[n++] = w;
        }
    }
    for (int i = 0; i < n; i++) LinuxSyscallFutexWakePhys(wk[i], 8);
}

bool RangeIsContainerMapping(uint64_t as, uint64_t va, uint64_t len) {
    if (!g_attached) return false;
    SpinLockGuard g(g_lock);
    if (!g_attached || g_as != as) return false;
    uint64_t end = va + len;
    if (end < va) return true;   // wrapping range: refuse like the broker does
    if (va < g_ring_va + LXDRI_RING_PAGES * PG && end > g_ring_va) return true;
    for (int i = 0; i < g_nobj; i++)
        if (g_obj[i].used && g_obj[i].id && va < g_obj[i].va + (uint64_t)g_obj[i].pages * PG && end > g_obj[i].va)
            return true;
    return false;
}

// object frames for caller mappings
int ObjResolve(const Reply* rep, uint64_t max_pages, uint64_t* frames, uint64_t* n_out, uint64_t* pte_attr) {
    uint64_t n = 0;
    int cache = -1;
    SpinLockGuard g(g_lock);
    if (!g_attached) return -19;
    for (uint32_t s = 0; s < rep->nseg; s++) {
        const auto& sg = rep->seg[s];
        Obj* o = nullptr;
        o = obj_find_locked(sg.obj);
        if (!o || sg.npages == 0 || (uint64_t)sg.first + sg.npages > o->pages || n + sg.npages > max_pages) {
            for (uint64_t k = 0; k < n; k++) PMM::FreeFrame(frames[k]);
            return -22;
        }
        if (cache >= 0 && (uint32_t)cache != o->cache) {      // one mapping, one memory type
            for (uint64_t k = 0; k < n; k++) PMM::FreeFrame(frames[k]);
            return -22;
        }
        cache = (int)o->cache;
        for (uint32_t p = 0; p < sg.npages; p++) {
            uint64_t f = o->frames[sg.first + p];
            if (PMM::GetFrameRefCount(f) >= 0xFF00) {      // RetainFrame saturates silently: refuse instead
                for (uint64_t k = 0; k < n; k++) PMM::FreeFrame(frames[k]);
                return -12;
            }
            PMM::RetainFrame(f);          // the caller's mapping reference
            frames[n++] = f;
        }
    }
    *n_out = n;
    if (pte_attr) *pte_attr = cache_pte(cache < 0 ? 0 : (uint32_t)cache);
    return 0;
}

static Dmabuf* dma_find_locked(uint32_t id) {
    if (!id || id > 0xFFFFF) return nullptr;
    Dmabuf& d = g_dma[id & (MAXDMA - 1)];
    return (d.used && d.gen == (id >> 12)) ? &d : nullptr;
}

int DmabufCreate(const Reply* rep, uint32_t cfd, uint32_t* id_out) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < rep->nseg; i++) total += rep->seg[i].npages;
    if (!total || total > OBJ_MAX_PAGES) return -22;
    uint64_t* fr = (uint64_t*)KernelHeap::Alloc(total * 8);
    if (!fr) return -12;
    uint64_t n = 0, attr = 0;
    int rc = ObjResolve(rep, total, fr, &n, &attr);      // one reference per frame, now owned by the dma-buf
    if (rc < 0 || n != total) {
        if (rc == 0) for (uint64_t k = 0; k < n; k++) PMM::FreeFrame(fr[k]);
        KernelHeap::Free(fr);
        return rc < 0 ? rc : -22;
    }
    SpinLockGuard g(g_lock);
    for (int k = 0; k < MAXDMA; k++) {
        Dmabuf& d = g_dma[k];
        if (d.used) continue;
        d.used = true; d.gen = (uint8_t)(++g_dma_gen ? g_dma_gen : (g_dma_gen = 1));
        d.cfd = cfd; d.cgen = g_cgen; d.pages = (uint32_t)total; d.frames = fr;
        d.cache = (attr & PTE_PCD) ? LXDRI_CACHE_UC : (attr & PTE_PWT) ? LXDRI_CACHE_WC : LXDRI_CACHE_WB;
        d.fdrefs = 1; d.armed = d.ready = 0;
        *id_out = ((uint32_t)d.gen << 12) | (uint32_t)k;
        return 0;
    }
    for (uint64_t k = 0; k < n; k++) PMM::FreeFrame(fr[k]);
    KernelHeap::Free(fr);
    return -24;
}

void DmabufRelease(uint32_t cfd) {      // a container fd that never became a dma-buf object: the container drops its file
    uint64_t wk = 0;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || !g_ring) return;
        dmabuf_release_locked(cfd);
        flush_closes_locked();
        ring_doorbell_locked(&wk);
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 1);
}

bool DmabufRef(uint32_t id) {
    SpinLockGuard g(g_lock);
    Dmabuf* d = dma_find_locked(id);
    if (!d || d->fdrefs >= 0x7FFFFFFF) return false;
    d->fdrefs++;
    return true;
}

void DmabufUnref(uint32_t id) {
    uint64_t* fr = nullptr; uint32_t pages = 0; uint64_t wk = 0;
    {
        SpinLockGuard g(g_lock);
        Dmabuf* d = dma_find_locked(id);
        if (!d || d->fdrefs == 0) return;
        if (--d->fdrefs) return;
        fr = d->frames; pages = d->pages;
        if (g_attached && d->cgen == g_cgen && g_ring) {     // the container drops its struct file, strictly after this
            dmabuf_release_locked(d->cfd);
            flush_closes_locked();
            ring_doorbell_locked(&wk);
        }
        d->used = false; d->frames = nullptr;
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 1);
    for (uint32_t k = 0; k < pages; k++) PMM::FreeFrame(fr[k]);     // mappings keep their own references
    KernelHeap::Free(fr);
}

uint32_t DmabufPages(uint32_t id) {
    SpinLockGuard g(g_lock);
    Dmabuf* d = dma_find_locked(id);
    return d ? d->pages : 0;
}

uint32_t DmabufCfd(uint32_t id) {
    SpinLockGuard g(g_lock);
    Dmabuf* d = dma_find_locked(id);
    return (d && g_attached && d->cgen == g_cgen) ? d->cfd : 0;
}

int DmabufFrames(uint32_t id, uint64_t first, uint64_t n, uint64_t* out, uint64_t* pte_attr) {
    SpinLockGuard g(g_lock);
    Dmabuf* d = dma_find_locked(id);
    if (!d) return -9;
    if (n == 0 || first + n > d->pages) return -22;
    for (uint64_t k = 0; k < n; k++)
        if (PMM::GetFrameRefCount(d->frames[first + k]) >= 0xFF00) {
            for (uint64_t j = 0; j < k; j++) PMM::FreeFrame(out[j]);
            return -12;
        }
    for (uint64_t k = 0; k < n; k++) { PMM::RetainFrame(d->frames[first + k]); out[k] = d->frames[first + k]; }
    if (pte_attr) *pte_attr = cache_pte(d->cache);
    return 0;
}

// one page of a dma-buf for a CPU read (the wayland server's dmabuf buffers).
// no reference is taken for the answer: every frame stays alive while the dma-buf
// itself has an fd reference, which the wayland buffer object holds while it
// exists.
uint64_t DmabufFrame(uint32_t id, uint32_t page) {
    SpinLockGuard g(g_lock);
    Dmabuf* d = dma_find_locked(id);
    if (!d || page >= d->pages) return 0;
    return d->frames[page];
}

void FramesRelease(const uint64_t* frames, uint64_t n) {
    for (uint64_t k = 0; k < n; k++) PMM::FreeFrame(frames[k]);
}

static SyncFd* syncfd_find_locked(uint32_t id) {
    if (!id || id > 0xFFFFF) return nullptr;
    SyncFd& s = g_syncfd[id & (MAXSYNC - 1)];
    return (s.used && s.gen == (id >> 12)) ? &s : nullptr;
}

int SyncFdCreate(uint32_t cfd, uint32_t* id_out) {
    SpinLockGuard g(g_lock);
    if (!g_attached || !g_ring) return -19;     // container gone: no fd can hold its file
    for (int k = 0; k < MAXSYNC; k++) {
        SyncFd& s = g_syncfd[k];
        if (s.used) continue;
        s.used = true; s.gen = (uint8_t)(++g_syncfd_gen ? g_syncfd_gen : (g_syncfd_gen = 1));
        s.cfd = cfd; s.cgen = g_cgen; s.refs = 1; s.armed = s.ready = 0;
        *id_out = ((uint32_t)s.gen << 12) | (uint32_t)k;
        return 0;
    }
    return -24;
}

bool SyncFdRef(uint32_t id) {
    SpinLockGuard g(g_lock);
    SyncFd* s = syncfd_find_locked(id);
    if (!s || s->refs >= 0x7FFFFFFF) return false;
    s->refs++;
    return true;
}

void SyncFdUnref(uint32_t id) {
    uint32_t cfd = 0; bool drop = false; uint64_t wk = 0;
    {
        SpinLockGuard g(g_lock);
        SyncFd* s = syncfd_find_locked(id);
        if (!s || !s->refs) return;
        if (--s->refs) return;
        drop = g_attached && s->cgen == g_cgen && g_ring;
        cfd = s->cfd;
        s->used = false;
        if (drop) { dmabuf_release_locked(cfd); flush_closes_locked(); ring_doorbell_locked(&wk); }
    }
    if (wk) LinuxSyscallFutexWakePhys(wk, 1);
}

uint32_t SyncFdCfd(uint32_t id) {
    SpinLockGuard g(g_lock);
    SyncFd* s = syncfd_find_locked(id);
    return (s && g_attached && s->cgen == g_cgen) ? s->cfd : 0;
}

// an eventfd on a syncobj point must be signalable long after the ioctl. the fd is
// resolved in the caller's table and pinned as a slot, and the id carries a generation.
struct EvfdCtx {
    bool     used;
    uint8_t  gen;
    uint32_t cgen;
    int      slot;      // kernel eventfd table slot
};
constexpr int MAXEVFD = 128;
EvfdCtx   g_evfd[MAXEVFD];
uint8_t   g_evfd_gen;

static EvfdCtx* evfd_find_locked(uint32_t id) {
    if (!id || id > 0xFFFF) return nullptr;
    EvfdCtx& c = g_evfd[id & 0xFF];
    return (c.used && c.gen == (id >> 8)) ? &c : nullptr;
}

// the LinuxProcess of a request's caller (its fd table); nullptr when it is gone.
static LinuxProcess* req_caller(uint64_t as, uint32_t idx, uint32_t gen) {
    Process* t = nullptr;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as || !g_ring) return nullptr;
        Req& r = g_req[idx];
        if (!r.used || r.gen != gen || r.abandoned) return nullptr;
        t = r.task;
    }
    if (!t) return nullptr;
    int pidx = lsx::find_process_index_by_task(t);
    return pidx >= 0 ? LinuxSyscall::GetProcess(pidx) : nullptr;
}

// op_fdget: the caller fd of the request being served. -EBADF for a closed fd or one
// that is not an eventfd, exactly what eventfd_ctx_fdget answers. a positive id is the
// ctx; the container treats <=0 as the errno to hand back.
int64_t op_evfd_fdget(uint64_t as, uint64_t req, uint64_t fd) {
    uint32_t idx = (uint32_t)(req & 0xFF), gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS) return KldBroker::KLD_EINVAL;
    LinuxProcess* p = req_caller(as, idx, gen);
    if (!p) return KldBroker::KLD_EPERM;               // the request died: nobody to resolve
    int slot = LinuxSyscall::DriEventfdFdget(p, (int)fd);
    if (slot < 0) return slot;
    int id = -1;
    {
        SpinLockGuard g(g_lock);
        for (int k = 0; k < MAXEVFD; k++) {
            EvfdCtx& c = g_evfd[k];
            if (c.used) continue;
            c.used = true; c.gen = (uint8_t)(++g_evfd_gen ? g_evfd_gen : (g_evfd_gen = 1));
            c.cgen = g_cgen; c.slot = slot;
            id = (int)(((uint32_t)c.gen << 8) | (uint32_t)k);
            break;
        }
    }
    if (id < 0) { LinuxSyscall::DriEventfdPut(slot); return KldBroker::KLD_ENOSPC; }
    return id;
}

// IN_FENCE_FD comes in as an ioctl argument, not a staged fd. this resolves it in
// the caller's fd table and returns the container fd of the sync_file or dma-buf; else -EBADF.
int64_t op_fd_resolve(uint64_t as, uint64_t req, uint64_t fd) {
    uint32_t idx = (uint32_t)(req & 0xFF), gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS || (int64_t)fd < 0 || (int64_t)fd >= LINUX_MAX_FDS) return KldBroker::KLD_EINVAL;
    LinuxProcess* p = req_caller(as, idx, gen);
    if (!p) return KldBroker::KLD_EPERM;               // the request died: nobody to resolve
    int type = LFD_NONE, backend = -1;
    {
        SpinLockGuard fg(fdt_hdr(p->fds)->lock);
        LinuxFd* lfd = &p->fds[(int)fd];
        if (!lfd->open) return -9;                     // EBADF
        type = (int)lfd->type; backend = lfd->backend_fd;
    }
    uint32_t cfd = 0, id = (uint32_t)backend;
    if ((id & 0x10000000u) != KLD_DRI_MARK) return -9; // the other gpu's: nothing this container could wait for
    id &= ~0x10000000u;
    if (type == LFD_SYNCFILE) cfd = SyncFdCfd(id);
    else if (type == LFD_DMABUF) cfd = DmabufCfd(id);
    return cfd ? (int64_t)cfd : -9;                    // names no bridgeable object: not a fence
}

// OUT_FENCE_PTR: reserve / install / free a real caller fd
// RESERVE picks the caller's lowest free fd and marks it in the table's rsv[]
// (not open: a concurrent read() still says EBADF, exactly like the kernel's
// get_unused_fd_flags). the number goes back into the caller's memory through the
// container's put_user, so it must be real before INSTALL can run.
int64_t op_out_fence_reserve(uint64_t as, uint64_t req) {
    uint32_t idx = (uint32_t)(req & 0xFF), gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS) return KldBroker::KLD_EINVAL;
    LinuxProcess* p = req_caller(as, idx, gen);
    if (!p) return KldBroker::KLD_EPERM;
    int fd = -1;
    {
        FdTabHdr* h = fdt_hdr(p->fds);
        SpinLockGuard g(h->lock);
        for (int i = 0; i < LINUX_MAX_FDS; i++) {
            if (p->fds[i].open || (h->rsv[i >> 5] & (1u << (i & 31)))) continue;
            h->rsv[i >> 5] |= 1u << (i & 31);
            fd = i; break;
        }
    }
    if (fd < 0) return -24;                            // EMFILE
    bool lost = false;
    {
        SpinLockGuard g(g_lock);
        Req& r = g_req[idx];
        if (!g_attached || g_as != as || !r.used || r.gen != gen || r.abandoned) lost = true;
        else {
            int slot = -1;
            for (int k = 0; k < OFREQ_MAX; k++) if (r.of_fd[k] < 0) { slot = k; break; }
            if (slot < 0) lost = true;                 // impossible for one commit: one per crtc
            else r.of_fd[slot] = fd;
        }
    }
    if (lost) { of_clear_rsv(p->task, fd); return KldBroker::KLD_EPERM; }   // nobody to hand it to
    return fd;
}

// INSTALL is fd_install(): the ioctl succeeded, so the reserved number now owns the
// container's sync_file. a SyncFd entry is the fd's reference; closing the fd sends
// the same closeq entry a dma-buf export does, releasing the container's file.
int64_t op_out_fence_install(uint64_t as, uint64_t req, uint64_t fd, uint64_t cfd) {
    uint32_t idx = (uint32_t)(req & 0xFF), gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS || (int64_t)fd < 0 || (int64_t)fd >= LINUX_MAX_FDS || !cfd) return KldBroker::KLD_EINVAL;
    LinuxProcess* p = req_caller(as, idx, gen);
    if (!p) return KldBroker::KLD_EPERM;
    {
        SpinLockGuard g(g_lock);
        Req& r = g_req[idx];
        if (!g_attached || g_as != as || !r.used || r.gen != gen) return KldBroker::KLD_EPERM;
        int slot = -1;
        for (int k = 0; k < OFREQ_MAX; k++) if (r.of_fd[k] == (int)fd) { slot = k; break; }
        if (slot < 0) return KldBroker::KLD_EINVAL;     // not a number this request reserved
        r.of_fd[slot] = -1;
    }
    uint32_t id = 0;
    int rc = SyncFdCreate((uint32_t)cfd, &id);
    if (rc < 0) { of_clear_rsv(p->task, (int)fd); return rc; }
    bool ok = false;
    {
        FdTabHdr* h = fdt_hdr(p->fds);
        SpinLockGuard g(h->lock);
        if (!p->fds[fd].open) {
            LinuxFd* f = &p->fds[fd];
            fd_clear(f);
            fd_set_path(f, "/syncfile");
            f->type = LFD_SYNCFILE; f->backend_fd = (int)(id | KLD_DRI_MARK);
            f->flags = 0x80000u;                       // O_CLOEXEC: setup_out_fence's get_unused_fd_flags
            f->open = true;
            h->rsv[fd >> 5] &= ~(1u << (fd & 31));
            ok = true;
        }
    }
    if (!ok) { SyncFdUnref(id); return KldBroker::KLD_EBUSY; }
    return KldBroker::KLD_OK;
}

// FREE is put_unused_fd(): the ioctl failed after a reservation, give the number back.
int64_t op_out_fence_free(uint64_t as, uint64_t req, uint64_t fd) {
    uint32_t idx = (uint32_t)(req & 0xFF), gen = (uint32_t)(req >> 8);
    if (idx >= LXDRI_SLOTS || (int64_t)fd < 0 || (int64_t)fd >= LINUX_MAX_FDS) return KldBroker::KLD_EINVAL;
    LinuxProcess* p = req_caller(as, idx, gen);
    bool mine = false;
    {
        SpinLockGuard g(g_lock);
        Req& r = g_req[idx];
        if (!r.used || r.gen != gen) return KldBroker::KLD_EINVAL;
        for (int k = 0; k < OFREQ_MAX; k++)
            if (r.of_fd[k] == (int)fd) { r.of_fd[k] = -1; mine = true; break; }
    }
    if (!mine) return KldBroker::KLD_EINVAL;
    if (p) of_clear_rsv(p->task, (int)fd);
    return KldBroker::KLD_OK;
}

// op_signal: eventfd_signal() - one wakeup on the caller's eventfd, mask 0.
int64_t op_evfd_signal(uint64_t as, uint64_t id) {
    int slot = -1;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return KldBroker::KLD_EPERM;
        EvfdCtx* c = evfd_find_locked((uint32_t)id);
        if (!c || c->cgen != g_cgen) return KldBroker::KLD_EINVAL;
        slot = c->slot;
    }
    LinuxSyscall::DriEventfdSignal(slot);
    return KldBroker::KLD_OK;
}

// op_put: eventfd_ctx_put() - one reference less, free the entry at the last one.
int64_t op_evfd_put(uint64_t as, uint64_t id) {
    int slot = -1;
    {
        SpinLockGuard g(g_lock);
        if (!g_attached || g_as != as) return KldBroker::KLD_EPERM;
        EvfdCtx* c = evfd_find_locked((uint32_t)id);
        if (!c) return KldBroker::KLD_EINVAL;
        slot = c->slot;
        c->used = false;
    }
    LinuxSyscall::DriEventfdPut(slot);
    return KldBroker::KLD_OK;
}

// container gone: every ctx it still held is dropped (upstream's container teardown
// would free the entries with it).
static void evfd_drop_all_locked() {
    for (int k = 0; k < MAXEVFD; k++) {
        if (!g_evfd[k].used) continue;
        LinuxSyscall::DriEventfdPut(g_evfd[k].slot);
        g_evfd[k].used = false;
    }
}

bool KillContainer(int server) {
    (void)server;
    uint32_t pid;
    { SpinLockGuard g(g_lock); if (!g_attached) return false; pid = g_cpid; }
    Scheduler::KillProcessGroupAsync(pid, nullptr);
    return true;
}

int Status(char* out, int mx) {
    SpinLockGuard g(g_lock);
    int used = 0;
    for (uint32_t i = 0; i < LXDRI_SLOTS; i++) if (g_req[i].used) used++;
    int objs = 0, files = 0;
    for (int i = 0; i < g_nobj; i++) if (g_obj[i].used) objs++;
    for (uint32_t i = 0; i < LXDRI_FILES; i++) if (g_file[i].used) files++;
    int p = 0;
    auto cat = [&](const char* s) { while (*s && p < mx - 1) out[p++] = *s++; out[p] = 0; };
    auto num = [&](uint64_t v) { char t[24]; int k = 0; if (!v) t[k++] = '0'; while (v) { t[k++] = (char)('0' + v % 10); v /= 10; } while (k) { char c[2] = { t[--k], 0 }; cat(c); } };
    cat("kld-dri: attached="); num(g_attached); cat(" reqs="); num(used); cat(" files="); num(files);
    cat(" objs="); num(objs); cat(" ok="); num(g_req_ok); cat(" eio="); num(g_req_eio);
    cat(" ua="); num(g_ua_ops); cat(" uafail="); num(g_ua_fail);
    { int nd = 0; for (int i = 0; i < MAXDMA; i++) if (g_dma[i].used) nd++; cat(" dmabufs="); num(nd); }
    { int ns = 0; for (int i = 0; i < MAXSYNC; i++) if (g_syncfd[i].used) ns++; cat(" syncfds="); num(ns); }
    cat(" dqpages="); num(g_dq_pages);
    { int64_t im = KldIommu::MappedPages(g_as); cat(" iommu_mapped="); if (im < 0) cat("none"); else num((uint64_t)im); }
    { Cgroup::Node* cg = Cgroup::Get(1); cat(" cg_mem="); num(cg ? cg->mem_current : 0); }
    if (DriDev::TestCg()) { Cgroup::Node* t = Cgroup::Get(DriDev::TestCg()); cat(" tcg_mem="); num(t ? t->mem_current : 0); cat(" tcg_max="); num(t ? t->mem_max : 0); cat(" tcg_oom="); num(t ? t->mem_oom_count : 0); }
    cat(" heap_kb="); num(KernelHeap::GetUsed() / 1024); cat(" heap_total_kb="); num(KernelHeap::GetTotal() / 1024);
    cat("\n");
    return p;
}

}  // namespace KldDri

// end of file.
