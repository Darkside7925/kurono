// shared pages of kvfs files: MAP_SHARED with write access maps one frame per file
// page, shared by every mapper, written back on msync, munmap, exit and before a
// read(). the set holds one pmm reference per frame and every mapping holds one
// more, so fork, munmap and teardown need nothing special.
#include "ls_internal.h"
#include "../system/limits.h"
#include "../fs/fs_hooks.h"
#include "../proc/smp.h"

volatile uint32_t g_fmap_live = 0;
bool g_race_delay = false;
void race_delay() {
    if (!g_race_delay) return;
    for (uint64_t t0 = Timer::GetRealMs64(); Timer::GetRealMs64() - t0 < 2u;) __asm__ __volatile__("pause");
}

namespace lsx {
namespace {

constexpr int FM_FILES = 512;
constexpr int FM_SLOTS = 32768;    // 128 mib of shared file pages at once
constexpr int FM_HASH  = 8192;

struct FmFile { bool used; int kfd; const void* node; uint32_t busy; uint32_t pages; volatile uint32_t io; uint32_t wseq; };   // wseq: write() and truncate so far
struct FmSlot {
    uint64_t phys;
    uint64_t hash;      // of the bytes as last read from or written to the file
    uint32_t pidx;
    int32_t  inext, pnext;
    int16_t  file;      // -1 = free
};

Spinlock g_fm_lock;
FmFile   g_fm[FM_FILES];
FmSlot*  g_slot = nullptr;
int32_t  g_ihead[FM_HASH], g_phead[FM_HASH];
int      g_slot_high = 0;
int32_t  g_slot_free = -1;


uint64_t page_hash(const void* p) {
    const uint64_t* w = (const uint64_t*)p;
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < 512; i++) { h ^= w[i]; h *= 1099511628211ULL; }
    return h;
}
uint32_t ikey(int f, uint32_t pidx) { return (pidx * 2654435761u + (uint32_t)f * 40503u) % FM_HASH; }
uint32_t pkey(uint64_t phys) { return (uint32_t)((phys >> 12) * 2654435761u) % FM_HASH; }

int find_locked(int f, uint32_t pidx) {
    if (!g_slot) return -1;
    for (int32_t s = g_ihead[ikey(f, pidx)]; s >= 0; s = g_slot[s].inext)
        if (g_slot[s].file == f && g_slot[s].pidx == pidx) return s;
    return -1;
}
int find_phys_locked(uint64_t phys) {
    if (!g_slot) return -1;
    for (int32_t s = g_phead[pkey(phys)]; s >= 0; s = g_slot[s].pnext)
        if (g_slot[s].phys == phys) return s;
    return -1;
}
void unlink_locked(int s) {
    int32_t* pp = &g_ihead[ikey(g_slot[s].file, g_slot[s].pidx)];
    while (*pp >= 0 && *pp != s) pp = &g_slot[*pp].inext;
    if (*pp == s) *pp = g_slot[s].inext;
    pp = &g_phead[pkey(g_slot[s].phys)];
    while (*pp >= 0 && *pp != s) pp = &g_slot[*pp].pnext;
    if (*pp == s) *pp = g_slot[s].pnext;
    if (g_fm[g_slot[s].file].pages) g_fm[g_slot[s].file].pages--;
    g_slot[s].file = -1;
    g_slot[s].phys = 0;
    g_slot[s].inext = g_slot_free;
    g_slot_free = s;
}
int find_node_locked(const void* node) {
    for (int i = 0; i < FM_FILES; i++)
        if (g_fm[i].used && g_fm[i].node == node) return i;
    return -1;
}

// returns the open handle and current size of an entry. it returns false when the handle
// has stopped naming the file, for example after a forced close by unlink.
bool file_info(int f, int* kfd, uint64_t* size) {
    const void* want;
    { SpinLockGuard g(g_fm_lock); if (!g_fm[f].used) return false; *kfd = g_fm[f].kfd; want = g_fm[f].node; }
    const void* node = nullptr; uint32_t sz = 0; bool lazy = false;
    if (!KVFS::HandleInfo(*kfd, &node, &sz, &lazy) || node != want) return false;
    *size = sz;
    return true;
}

// one writer of a mapped file's bytes at a time, per file (FmFile::io): a writeback (copy of
// the page, then the file) against a write() (the file, then the page). unordered, the
// writeback stored the page as it was before the write() and the write() was lost. a
// waiter sleeps. one holding the mm stripe or with interrupts off may not, and the holder's
// user copy may need that stripe: it gives up soon, and its page stays dirty.
bool io_lock(int f) {
    if (!__atomic_exchange_n(&g_fm[f].io, 1u, __ATOMIC_ACQUIRE)) return true;
    uint64_t fl;
    __asm__ __volatile__("pushfq; pop %0" : "=r"(fl) :: "memory");
    const bool may_sleep = (fl & 0x200ULL) && !mm_lock_held_any();
    const uint64_t t0 = Timer::GetRealMs64(), limit = may_sleep ? 30000u : 20u;
    do {
        while (__atomic_load_n(&g_fm[f].io, __ATOMIC_RELAXED)) {
            if (Timer::GetRealMs64() - t0 > limit) {
                if (may_sleep) SerialLogger::Log("[fmap] file lock busy for 30 s\r\n");
                return false;
            }
            SMP::ServicePendingTlbInline();
            if (!may_sleep) { __asm__ __volatile__("pause"); continue; }
            Process* p = Scheduler::GetCurrentProcess();
            if (p && !p->is_user()) Scheduler::SleepMs(1);
            else kls_relax_sleep_ms(1);
        }
    } while (__atomic_exchange_n(&g_fm[f].io, 1u, __ATOMIC_ACQUIRE));
    return true;
}
void io_unlock(int f) { __atomic_store_n(&g_fm[f].io, 0u, __ATOMIC_RELEASE); }

// write one page back if the mappings changed it. the caller holds no lock. false: the
// page stays dirty, try again later.
bool writeback(int s, uint8_t* bounce) {
    uint64_t phys, old; uint32_t pidx; int f;
    {
        SpinLockGuard g(g_fm_lock);
        if (s >= g_slot_high || g_slot[s].file < 0) return true;
        f = g_slot[s].file;
    }
    if (!io_lock(f)) return false;
    struct IoRelease { int f; ~IoRelease() { io_unlock(f); } } io_release{f};
    {
        SpinLockGuard g(g_fm_lock);
        if (g_slot[s].file != f) return true;
        f = g_slot[s].file; phys = g_slot[s].phys; old = g_slot[s].hash; pidx = g_slot[s].pidx;
        PMM::RetainFrame(phys);   // stays ours while the lock is dropped
    }
    memcpy(bounce, PMM::PhysToVirt(phys), PAGE_SIZE);
    uint64_t h = page_hash(bounce);
    if (h != old) {
        int kfd; uint64_t size = 0;
        if (file_info(f, &kfd, &size)) {
            uint64_t off = (uint64_t)pidx * PAGE_SIZE;
            race_delay();
            if (off < size) {
                uint64_t left = size - off;
                KVFS::PWriteRaw(kfd, bounce, (uint32_t)(left < PAGE_SIZE ? left : PAGE_SIZE), (uint32_t)off);
            }
        }
        SpinLockGuard g(g_fm_lock);
        if (g_slot[s].file == f && g_slot[s].phys == phys) g_slot[s].hash = h;
    }
    PMM::FreeBytes(PMM::PhysToVirt(phys), PAGE_SIZE);
    return true;
}

void flush_slots(int f, uint64_t first, uint64_t last) {   // f < 0 = every file
    if (!g_slot) return;
    uint8_t* bounce = (uint8_t*)PMM::AllocBytes(PAGE_SIZE);
    if (!bounce) return;
    if (f >= 0 && last - first < 64) {
        for (uint64_t p = first; p <= last; p++) {
            int s;
            { SpinLockGuard g(g_fm_lock); s = find_locked(f, (uint32_t)p); }
            if (s >= 0) writeback(s, bounce);
        }
    } else {
        for (int s = 0; s < g_slot_high; s++) {
            bool hit;
            { SpinLockGuard g(g_fm_lock);
              hit = g_slot[s].file >= 0 && (f < 0 || (g_slot[s].file == f && g_slot[s].pidx >= first && g_slot[s].pidx <= last)); }
            if (hit) writeback(s, bounce);
        }
    }
    PMM::FreeBytes(bounce, PAGE_SIZE);
}

}  // namespace

int fmap_attach(int kfd, bool create) {
    const void* node = nullptr; uint32_t sz = 0; bool lazy = false;
    if (!KVFS::HandleInfo(kfd, &node, &sz, &lazy)) return -1;
    {
        SpinLockGuard g(g_fm_lock);
        int f = find_node_locked(node);
        if (f >= 0) { g_fm[f].busy++; return f; }
    }
    if (!create) return -1;
    if (!g_slot) {
        FmSlot* mem = (FmSlot*)KernelHeap::Alloc(sizeof(FmSlot) * FM_SLOTS);
        if (!mem) return -12;
        SpinLockGuard g(g_fm_lock);
        if (!g_slot) {
            for (int i = 0; i < FM_HASH; i++) g_ihead[i] = g_phead[i] = -1;
            g_slot = mem;
            mem = nullptr;
        }
        if (mem) KernelHeap::Free(mem);
    }
    KVFS::Retain(kfd);   // the set keeps the open file description, as linux's vma does
    int f = -1;
    bool keep = false;
    {
        SpinLockGuard g(g_fm_lock);
        f = find_node_locked(node);
        if (f < 0) {
            for (int i = 0; i < (int)Limits::Cap(Limits::FILEMAP); i++) if (!g_fm[i].used) { f = i; break; }
            if (f < 0) Limits::Full(Limits::FILEMAP);
            else Limits::Used(Limits::FILEMAP, (uint32_t)f + 1);
            if (f >= 0) {
                g_fm[f].used = true; g_fm[f].kfd = kfd; g_fm[f].node = node;
                g_fm[f].busy = 0; g_fm[f].pages = 0;
                __atomic_add_fetch(&g_fmap_live, 1u, __ATOMIC_SEQ_CST);
                keep = true;
            }
        }
        if (f >= 0) g_fm[f].busy++;
    }
    if (!keep) KVFS::Release(kfd);
    return f >= 0 ? f : -12;
}

void fmap_detach(int idx) {
    SpinLockGuard g(g_fm_lock);
    if (idx >= 0 && idx < FM_FILES && g_fm[idx].busy) g_fm[idx].busy--;
}

static uint64_t fmap_page_once(int f, uint64_t pidx64, bool last, bool* again);
uint64_t fmap_page(int f, uint64_t pidx64) {
    for (int tries = 0;; tries++) {
        bool again = false;
        uint64_t phys = fmap_page_once(f, pidx64, tries >= 16, &again);
        if (!again) return phys;
    }
}
// a write() between the read of the file and the publish of the page finds no page to
// refresh: the page is read again then.
static uint64_t fmap_page_once(int f, uint64_t pidx64, bool last, bool* again) {
    if (f < 0 || f >= FM_FILES || pidx64 > 0xFFFFFu) return 0;
    uint32_t pidx = (uint32_t)pidx64;
    uint32_t seq;
    {
        SpinLockGuard g(g_fm_lock);
        int s = find_locked(f, pidx);
        if (s >= 0) { PMM::RetainFrame(g_slot[s].phys); return g_slot[s].phys; }
        seq = g_fm[f].wseq;
    }
    void* mem = PMM::AllocBytes(PAGE_SIZE);
    if (!mem) return 0;
    memset(mem, 0, PAGE_SIZE);
    int kfd; uint64_t size = 0;
    if (file_info(f, &kfd, &size) && pidx64 * PAGE_SIZE < size) {
        if (KVFS::PReadRaw(kfd, mem, PAGE_SIZE, (uint32_t)(pidx64 * PAGE_SIZE)) < 0) {
            PMM::FreeBytes(mem, PAGE_SIZE);
            return 0;
        }
    }
    race_delay();
    uint64_t phys = PMM::VirtToPhys((uint64_t)(uintptr_t)mem);
    uint64_t h = page_hash(mem);
    uint64_t out = 0;
    bool keep = false;
    {
        SpinLockGuard g(g_fm_lock);
        int s = find_locked(f, pidx);
        if (s >= 0) out = g_slot[s].phys;   // lost the race: use the published frame
        else if (g_fm[f].wseq != seq && !last) *again = true;
        else {
            if (g_slot_free >= 0) { s = g_slot_free; g_slot_free = g_slot[s].inext; }
            else if (g_slot_high < FM_SLOTS) s = g_slot_high++;
            if (s >= 0) {
                g_slot[s].file = (int16_t)f; g_slot[s].pidx = pidx; g_slot[s].phys = phys; g_slot[s].hash = h;
                g_slot[s].inext = g_ihead[ikey(f, pidx)]; g_ihead[ikey(f, pidx)] = s;
                g_slot[s].pnext = g_phead[pkey(phys)];    g_phead[pkey(phys)] = s;
                g_fm[f].pages++;
                out = phys;
                keep = true;
            }
        }
        if (out) PMM::RetainFrame(out);
    }
    if (!keep) PMM::FreeBytes(mem, PAGE_SIZE);
    return out;
}

int fmap_locate(uint64_t phys, uint64_t* pidx) {
    if (!g_fmap_live) return -1;
    SpinLockGuard g(g_fm_lock);
    int s = find_phys_locked(phys & ~(uint64_t)(PAGE_SIZE - 1));
    if (s < 0) return -1;
    if (pidx) *pidx = g_slot[s].pidx;
    return g_slot[s].file;
}

void fmap_flush(const void* node, uint64_t off, uint64_t len) {
    if (!g_fmap_live) return;
    int f;
    { SpinLockGuard g(g_fm_lock); f = find_node_locked(node); }
    if (f < 0) return;
    if (!len) flush_slots(f, 0, 0xFFFFFu);
    else flush_slots(f, off / PAGE_SIZE, (off + len - 1) / PAGE_SIZE);
}

void fmap_flush_all() {
    if (g_fmap_live) flush_slots(-1, 0, 0xFFFFFFFFu);
}

void fmap_sweep() {
    if (!g_fmap_live) return;
    uint8_t* bounce = nullptr;
    for (int s = 0; s < g_slot_high; s++) {
        {
            SpinLockGuard g(g_fm_lock);
            int f = g_slot[s].file;
            if (f < 0 || g_fm[f].busy || PMM::GetFrameRefCount(g_slot[s].phys) > 1) continue;
        }
        if (!bounce) bounce = (uint8_t*)PMM::AllocBytes(PAGE_SIZE);
        if (!bounce) return;
        if (!writeback(s, bounce)) continue;
        uint64_t phys = 0;
        {
            SpinLockGuard g(g_fm_lock);
            int f = g_slot[s].file;
            if (f >= 0 && !g_fm[f].busy && PMM::GetFrameRefCount(g_slot[s].phys) == 1) {
                phys = g_slot[s].phys;
                unlink_locked(s);
            }
        }
        if (phys) PMM::FreeBytes(PMM::PhysToVirt(phys), PAGE_SIZE);
    }
    if (bounce) PMM::FreeBytes(bounce, PAGE_SIZE);
    for (int f = 0; f < FM_FILES; f++) {
        int kfd = -1;
        {
            SpinLockGuard g(g_fm_lock);
            if (g_fm[f].used && !g_fm[f].busy && !g_fm[f].pages && !__atomic_load_n(&g_fm[f].io, __ATOMIC_RELAXED)) {
                kfd = g_fm[f].kfd;
                g_fm[f].used = false;
                __atomic_sub_fetch(&g_fmap_live, 1u, __ATOMIC_SEQ_CST);
            }
        }
        if (kfd >= 0) KVFS::Release(kfd);
    }
}

// a write() or truncate changed the file: bring the shared frames up to date. a
// frame the mappings had not changed stays clean.
static void refresh(int f, uint32_t pidx, uint32_t from, const uint8_t* data, uint32_t n) {
    SpinLockGuard g(g_fm_lock);
    int s = find_locked(f, pidx);
    if (s < 0) return;
    uint8_t* frame = (uint8_t*)PMM::PhysToVirt(g_slot[s].phys);
    bool clean = page_hash(frame) == g_slot[s].hash;
    if (data) memcpy(frame + from, data, n);
    else memset(frame + from, 0, n);
    if (clean) g_slot[s].hash = page_hash(frame);
}

int fmap_write_begin(const void* node) {
    if (!g_fmap_live || !node) return -1;
    for (;;) {
        int f;
        { SpinLockGuard g(g_fm_lock); f = find_node_locked(node); }
        if (f < 0 || !io_lock(f)) return -1;
        {
            SpinLockGuard g(g_fm_lock);
            if (g_fm[f].used && g_fm[f].node == node) return f;
        }
        io_unlock(f);   // the entry went to another file meanwhile
    }
}
void fmap_write_end(int idx) { io_unlock(idx); }

void fmap_after_write(const void* node, uint64_t off, uint64_t len) {
    if (!g_fmap_live || !len) return;
    int f;
    { SpinLockGuard g(g_fm_lock); f = find_node_locked(node); }
    if (f < 0) return;
    int kfd; uint64_t size = 0;
    if (!file_info(f, &kfd, &size)) return;
    { SpinLockGuard g(g_fm_lock); g_fm[f].wseq++; }
    uint8_t* bounce = (uint8_t*)PMM::AllocBytes(PAGE_SIZE);
    if (!bounce) return;
    for (uint64_t at = off; at < off + len; ) {
        uint32_t from = (uint32_t)(at % PAGE_SIZE);
        uint64_t n = PAGE_SIZE - from;
        if (n > off + len - at) n = off + len - at;
        bool have;
        { SpinLockGuard g(g_fm_lock); have = find_locked(f, (uint32_t)(at / PAGE_SIZE)) >= 0; }
        if (have) {
            int got = KVFS::PReadRaw(kfd, bounce, (uint32_t)n, (uint32_t)at);
            if (got > 0) refresh(f, (uint32_t)(at / PAGE_SIZE), from, bounce, (uint32_t)got);
        }
        at += n;
    }
    PMM::FreeBytes(bounce, PAGE_SIZE);
}

void fmap_truncated(const void* node, uint64_t size) {
    if (!g_fmap_live) return;
    int f;
    { SpinLockGuard g(g_fm_lock); f = find_node_locked(node); if (f >= 0) g_fm[f].wseq++; }
    if (f < 0) return;
    for (int s = 0; s < g_slot_high; s++) {
        uint32_t pidx;
        { SpinLockGuard g(g_fm_lock); if (g_slot[s].file != f) continue; pidx = g_slot[s].pidx; }
        uint64_t base = (uint64_t)pidx * PAGE_SIZE;
        if (base + PAGE_SIZE <= size) continue;
        uint32_t from = size > base ? (uint32_t)(size - base) : 0;
        refresh(f, pidx, from, nullptr, PAGE_SIZE - from);
    }
}

// kvfs renames by copying to a new node: move the set along, so mappings made
// before the rename still write to the file.
void fmap_renamed(const void* old_node, const char* new_path) {
    if (!g_fmap_live) return;
    int f;
    { SpinLockGuard g(g_fm_lock); f = find_node_locked(old_node); }
    if (f < 0) return;
    int nfd = KVFS::Open(new_path, 3);
    if (nfd < 0) return;
    const void* node = nullptr; uint32_t sz = 0; bool lazy = false;
    int drop = nfd;
    if (KVFS::HandleInfo(nfd, &node, &sz, &lazy)) {
        SpinLockGuard g(g_fm_lock);
        if (g_fm[f].used && g_fm[f].node == old_node) {
            drop = g_fm[f].kfd;
            g_fm[f].kfd = nfd;
            g_fm[f].node = node;
        }
    }
    KVFS::Release(drop);
}

}  // namespace lsx

// end of file.
