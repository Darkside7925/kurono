// keeps the pages of privately mapped files once for everyone. a read-only mapping
// gets the kept frame, a writable one a copy, and a page made writable while shared
// becomes copy-on-write. kurono.pcache=0 disables it.
#include "ls_internal.h"
#include "ls_mm.h"
#include "../kernel/pmm.h"
#include "../system/kos.h"

namespace lsx {
namespace {
constexpr int      PC_FILES = 256;
constexpr uint32_t PC_CHUNK = 512 * 1024;
constexpr uint64_t PC_MAX   = 256ull << 20;   // larger files are not kept

struct PcFile {
    uint64_t  ver;       // 0 = free slot
    uint64_t* frames;    // physical address per page, 0 = not read yet
    uint32_t  npages, have, pins;
    uint32_t  used;      // when it was last mapped, seconds
    bool      dead;      // the file changed or is gone
};
PcFile   g_pc[PC_FILES];
Spinlock g_pc_lock;
uint64_t g_pc_pages = 0, g_pc_read = 0, g_pc_hit = 0, g_pc_given = 0;
uint8_t* g_pc_buf[4];    // read buffers that wait for the next reader

bool pc_on() {
    static int s = -1;
    if (s < 0) s = ls_boot_flag("kurono.pcache=0") ? 0 : 1;
    return s == 1;
}
uint64_t pc_floor() {    // this much stays free of file pages
    const uint64_t all = PMM::GetTotalFrames() * PAGE_SIZE / 6;
    return all > (64ull << 20) ? all : (64ull << 20);
}
uint8_t* buf_get() {
    { SpinLockGuard g(g_pc_lock); for (auto& b : g_pc_buf) if (b) { uint8_t* r = b; b = nullptr; return r; } }
    return (uint8_t*)PMM::AllocBytes(PC_CHUNK);
}
void buf_put(uint8_t* p) {
    { SpinLockGuard g(g_pc_lock); for (auto& b : g_pc_buf) if (!b) { b = p; return; } }
    PMM::FreeBytes(p, PC_CHUNK);
}
// take slot i out of the table and give its frames back. false: somebody works with it
bool drop(int i, bool only_idle) {
    uint64_t* fr; uint32_t n;
    {
        SpinLockGuard g(g_pc_lock);
        PcFile& f = g_pc[i];
        if (!f.ver || f.pins) return false;
        if (only_idle && !f.dead) {
            // a mapped library stays: its frames would not come free
            for (uint32_t k = 0; k < f.npages; k += 1 + f.npages / 64)
                if (f.frames[k] && PMM::GetFrameRefCount(f.frames[k]) > 1) return false;
        }
        fr = f.frames; n = f.npages;
        g_pc_pages -= f.have;
        f = PcFile{};
    }
    for (uint32_t k = 0; k < n; k++) if (fr[k]) PMM::FreeFrame(fr[k]);
    KernelHeap::Free(fr);
    return true;
}
bool shrink_one() {      // the file nobody mapped for the longest time
    bool tried[PC_FILES] = {};
    for (int t = 0; t < PC_FILES; t++) {
        int b = -1;
        {
            SpinLockGuard g(g_pc_lock);
            for (int i = 0; i < PC_FILES; i++)
                if (g_pc[i].ver && !g_pc[i].pins && !tried[i] && (b < 0 || g_pc[i].used < g_pc[b].used)) b = i;
        }
        if (b < 0) return false;
        tried[b] = true;
        if (drop(b, true)) return true;
    }
    return false;
}
}   // namespace

void pc_unpin(int i) {
    if (i < 0) return;
    SpinLockGuard g(g_pc_lock);
    if (g_pc[i].pins) g_pc[i].pins--;
}

// the kept pages of the open file kfd, with all pages of [off, off + len) read. the slot is
// pinned. -1: not kept, the caller reads for itself. the caller holds no lock.
int pc_get(int kfd, const void* node, uint64_t off, uint64_t len) {
    if (!pc_on()) return -1;
    const void* id = nullptr; uint32_t size = 0; bool lazy = false; uint64_t ver = 0;
    if (!KVFS::HandleInfo(kfd, &id, &size, &lazy, &ver, true) || id != node || !lazy || !ver || !size || size > PC_MAX || off >= size) return -1;
    const uint32_t np = (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
    const uint32_t now = (uint32_t)(Timer::GetRealMs64() / 1000u);
    int slot = -1;
    for (int pass = 0; pass < 2 && slot < 0; pass++) {
        uint64_t* mem = nullptr;
        if (pass) {
            mem = (uint64_t*)KernelHeap::Alloc((size_t)np * 8);
            if (!mem) return -1;
            memset(mem, 0, (size_t)np * 8);
        }
        for (int again = 0; again < 2 && slot < 0; again++) {
            {
                SpinLockGuard g(g_pc_lock);
                int room = -1;
                for (int i = 0; i < PC_FILES; i++) {
                    if (g_pc[i].ver == ver && !g_pc[i].dead) { slot = i; break; }
                    if (!g_pc[i].ver && room < 0) room = i;
                }
                if (slot < 0 && mem && room >= 0) {
                    slot = room;
                    g_pc[slot].ver = ver; g_pc[slot].frames = mem; g_pc[slot].npages = np;
                    mem = nullptr;
                }
                if (slot >= 0) { g_pc[slot].pins++; g_pc[slot].used = now; }
            }
            if (slot < 0 && mem && !again && !shrink_one()) break;
            if (!mem) break;
        }
        if (mem) KernelHeap::Free(mem);
    }
    if (slot < 0) return -1;
    PcFile& f = g_pc[slot];
    const uint32_t first = (uint32_t)(off / PAGE_SIZE);
    const uint64_t endb = off + len < size ? off + len : size;
    const uint32_t last = (uint32_t)((endb + PAGE_SIZE - 1) / PAGE_SIZE);
    const uint32_t per = PC_CHUNK / PAGE_SIZE;
    uint8_t* buf = nullptr;
    bool ok = true;
    for (uint32_t c = first; c < last && ok; ) {
        if (__atomic_load_n(&f.frames[c], __ATOMIC_ACQUIRE)) { c++; g_pc_hit++; continue; }
        uint32_t n = 1;
        while (n < per && c + n < last && !__atomic_load_n(&f.frames[c + n], __ATOMIC_ACQUIRE)) n++;
        if (!buf) buf = buf_get();
        if (!buf || PMM::GetFreeMemory() < pc_floor() + (uint64_t)n * PAGE_SIZE) { ok = false; break; }
        const uint64_t at = (uint64_t)c * PAGE_SIZE;
        const uint32_t want = (uint32_t)(size - at < (uint64_t)n * PAGE_SIZE ? size - at : (uint64_t)n * PAGE_SIZE);
        if (KVFS::ReadHandleAt(kfd, (uint32_t)at, want, buf, node) != (int)want) { ok = false; break; }
        // a write or a truncate while the bytes came in: they are of no state of the file
        uint64_t v2 = 0; uint32_t s2 = 0; bool l2 = false;
        if (!KVFS::HandleInfo(kfd, &id, &s2, &l2, &v2, true) || id != node || v2 != ver || s2 != size) { pc_forget(ver); ok = false; break; }
        for (uint32_t k = 0; k < n; k++) {
            const uint64_t fr = PMM::TakeFrame((void*)__builtin_return_address(0));
            if (!fr) { ok = false; break; }
            uint8_t* to = (uint8_t*)PMM::PhysToVirt(fr);
            const uint32_t o = k * PAGE_SIZE, m = want - o < PAGE_SIZE ? want - o : (uint32_t)PAGE_SIZE;
            memcpy(to, buf + o, m);
            if (m < PAGE_SIZE) memset(to + m, 0, PAGE_SIZE - m);
            bool mine = false;
            {
                SpinLockGuard g(g_pc_lock);
                if (!f.frames[c + k]) { __atomic_store_n(&f.frames[c + k], fr, __ATOMIC_RELEASE); f.have++; g_pc_pages++; g_pc_read++; mine = true; }
            }
            if (!mine) PMM::FreeFrame(fr);   // another reader was faster
        }
        c += n;
    }
    if (buf) buf_put(buf);
    if (!ok) { pc_unpin(slot); return -1; }
    return slot;
}

// is the pinned slot the file as it is now?
bool pc_is(int i, uint64_t ver) { return i >= 0 && ver && g_pc[i].ver == ver && !g_pc[i].dead; }

// the frame with file page p of a pinned slot, 0 = past the end. no new reference.
uint64_t pc_frame(int i, uint64_t p) {
    if (i < 0 || p >= g_pc[i].npages) return 0;
    __atomic_fetch_add(&g_pc_given, 1ull, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_pc[i].frames[p], __ATOMIC_ACQUIRE);
}

// a state of a file is over. called under g_vfs_lock; the heartbeat frees the pages.
void pc_forget(uint64_t ver) {
    SpinLockGuard g(g_pc_lock);
    for (auto& f : g_pc) if (f.ver == ver) f.dead = true;
}

// from the heartbeat: free what is over, and the oldest files when memory gets short.
void pc_tick() {
    if (!g_pc_read) return;
    const uint64_t kept = g_pc_pages;
    for (int i = 0; i < PC_FILES; i++) if (g_pc[i].dead) drop(i, false);
    for (int i = 0; i < 16 && PMM::GetFreeMemory() < pc_floor(); i++) if (!shrink_one()) break;
    static uint64_t s_at = 0, s_read = 0, s_given = 0, s_back = 0;
    if (g_pc_pages < kept) s_back += kept - g_pc_pages;
    const uint64_t now = Timer::GetRealMs64();
    if (now - s_at >= 10000 && (g_pc_read != s_read || g_pc_given != s_given)) {
        s_at = now; s_read = g_pc_read; s_given = g_pc_given;
        SerialLogger::Log("[pcache] kb="); SerialLogger::LogDec((int)(g_pc_pages * 4));
        SerialLogger::Log(" read_kb="); SerialLogger::LogDec((int)(g_pc_read * 4));
        SerialLogger::Log(" mapped_kb="); SerialLogger::LogDec((int)(g_pc_given * 4));
        SerialLogger::Log(" given_back_kb="); SerialLogger::LogDec((int)(s_back * 4));
        SerialLogger::Log("\r\n");
    }
}
}   // namespace lsx
