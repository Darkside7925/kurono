// the MAP_SHARED pages of ext4 files. there is one frame per (volume, inode, page), shared by every
// mapping. while a page is in the set its frame holds the truth, and write(2) and truncate update it
// under the inode lock (map_wrote, map_sized). read(2) takes the frame's bytes (map_overlay).
#include "ls_internal.h"
#include "../system/limits.h"
#include "ls_mm.h"
#include "ext4.h"
#include "../kernel/pmm.h"
#include "../system/kos.h"

namespace lsx {
namespace {
constexpr int      SLOTS   = 32768;    // 128 MiB mapped at once
constexpr int      FILES   = 512;
constexpr uint32_t BUCKETS = 16384;
constexpr uint32_t FILTER  = 1024;

struct MapFile {
    bool      used;
    uint32_t  dev, ino, gen;
    int       fd;
    int       pins;     // an mmap or a flush is working with the entry
    uint32_t  pages;
    int       werr;     // first write-back error nobody has been told about yet
};
struct MapPage {
    uint64_t  pidx;
    uint64_t  phys;     // 0 while the first reader fills it
    uint64_t  sum;      // of the bytes last written back
    int32_t   inext, pnext, qnext;
    uint32_t  wver;     // bumped by every write or truncate that touches the page
    uint16_t  file;
    uint16_t  fillers;
    bool      used, valid, queued;
    bool      writable; // somebody could store through a mapping since it was read
    bool      dirty;    // to be written back; stays set while it is mapped
    bool      summed;
};
// slot 0 is never used, so a zeroed link means "end"
MapFile   g_f[FILES];
MapPage   g_p[SLOTS + 1];
int32_t   g_ih[BUCKETS], g_ph[BUCKETS];
int32_t   g_free;             // chained through inext
int32_t   g_q;                // unmapped pages to write back, chained through qnext
int       g_hw;               // highest slot handed out
int       g_used;
int       g_files;
int       g_hand;
uint32_t  g_filter[FILTER];   // how many entries share an inode's bucket
Spinlock  g_lock;

int cap() {
    static int c = 0;
    if (c) return c;
    int v = SLOTS;
    const char* cl = Kos::Cmdline();
    static const char key[] = "kurono.ext4map.pool=";
    for (const char* p = cl; p && *p; p++) {
        int i = 0;
        while (key[i] && p[i] == key[i]) i++;
        if (key[i]) continue;
        long n = 0;
        for (const char* q = p + i; *q >= '0' && *q <= '9'; q++) n = n * 10 + (*q - '0');
        if (n >= 16 && n < SLOTS) v = (int)n;
        break;
    }
    return c = v;
}
uint32_t fbucket(uint32_t dev, uint32_t ino) { return (dev * 131u + ino) % FILTER; }
bool mapped_here(uint32_t dev, uint32_t ino) {
    return __atomic_load_n(&g_filter[fbucket(dev, ino)], __ATOMIC_SEQ_CST) != 0;
}
uint32_t ihash(int f, uint64_t p) { return (uint32_t)(((uint64_t)f * 40503u) ^ (p * 2654435761ull)) % BUCKETS; }
uint32_t phash(uint64_t phys) { return (uint32_t)(phys >> 12) % BUCKETS; }

int file_find(uint32_t dev, uint32_t ino) {
    for (int i = 0; i < FILES; i++)
        if (g_f[i].used && g_f[i].dev == dev && g_f[i].ino == ino) return i;
    return -1;
}
int page_find(int f, uint64_t p) {
    for (int s = g_ih[ihash(f, p)]; s; s = g_p[s].inext)
        if (g_p[s].file == f && g_p[s].pidx == p) return s;
    return 0;
}
int phys_find(uint64_t phys) {
    for (int s = g_ph[phash(phys)]; s; s = g_p[s].pnext)
        if (g_p[s].phys == phys) return s;
    return 0;
}
void unchain(int32_t* head, int s, int32_t MapPage::*next) {
    for (int32_t* at = head; *at; at = &(g_p[*at].*next))
        if (*at == s) { *at = g_p[s].*next; g_p[s].*next = 0; return; }
}
// the frames nobody but the set refers to
bool unmapped(int s) { return PMM::GetFrameRefCount(g_p[s].phys) <= 1; }

struct Drop { int fd; uint32_t gen; uint64_t phys; };   // what to give back once g_lock is free
void finish(const Drop& d) {
    if (d.phys) PMM::FreeBytes(PMM::PhysToVirt(d.phys), PAGE_SIZE);
    if (d.fd >= 0) Ext4::Release(d.fd, d.gen);
}
void file_unused(int f, Drop* d) {
    if (!g_f[f].used || g_f[f].pages || g_f[f].pins) return;
    d->fd = g_f[f].fd; d->gen = g_f[f].gen;
    __atomic_sub_fetch(&g_filter[fbucket(g_f[f].dev, g_f[f].ino)], 1u, __ATOMIC_SEQ_CST);
    g_f[f].used = false;
    __atomic_sub_fetch(&g_files, 1, __ATOMIC_SEQ_CST);
}
void page_remove(int s, Drop* d) {
    MapPage& p = g_p[s];
    unchain(&g_ih[ihash(p.file, p.pidx)], s, &MapPage::inext);
    if (p.phys) unchain(&g_ph[phash(p.phys)], s, &MapPage::pnext);
    d->phys = p.phys;
    const int f = p.file;
    p.used = p.valid = p.writable = p.dirty = p.summed = false;
    p.phys = 0;
    p.inext = g_free; g_free = s;
    g_used--;
    g_f[f].pages--;
    file_unused(f, d);
}
bool evictable(int s) {
    const MapPage& p = g_p[s];
    return p.used && p.valid && !p.fillers && !p.queued && unmapped(s);
}
uint64_t sum_of(const uint8_t* b) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < PAGE_SIZE; i += 8) {
        uint64_t w; memcpy(&w, b + i, 8);
        h = (h ^ w) * 1099511628211ull;
        h ^= h >> 29;
    }
    return h;
}

// what write_back hands the driver, called under the inode lock: no write(2) or truncate runs, so
// the frame is at least as new as the volume. the bytes that are summed are the bytes that are
// written, whatever the mappers do meanwhile. null = the volume has them already.
struct WbSrc { int s; uint64_t phys; uint8_t* tmp; };
const void* wb_source(void* ctx) {
    WbSrc* w = (WbSrc*)ctx;
    const uint8_t* frame = (const uint8_t*)PMM::PhysToVirt(w->phys);
    if (!w->tmp) return frame;
    memcpy(w->tmp, frame, PAGE_SIZE);
    const uint64_t now = sum_of(w->tmp);
    SpinLockGuard g(g_lock);
    MapPage& p = g_p[w->s];
    if (!p.used || p.phys != w->phys) return w->tmp;
    if (p.summed && p.sum == now) return nullptr;
    p.sum = now; p.summed = true;
    return w->tmp;
}
void write_back(int s, uint8_t* tmp) {
    WbSrc w{ s, 0, tmp };
    uint64_t pidx; int f, fd; uint32_t gen;
    {
        SpinLockGuard g(g_lock);
        MapPage& p = g_p[s];
        if (!p.used || !p.valid || !p.dirty) return;
        f = p.file; fd = g_f[f].fd; gen = g_f[f].gen;
        w.phys = p.phys; pidx = p.pidx;
        if (unmapped(s)) p.dirty = false;   // a page somebody can still store to stays dirty
        PMM::RetainFrame(w.phys);           // it cannot leave the set meanwhile
    }
    const int r = Ext4::WriteBackFd(fd, gen, pidx * PAGE_SIZE, PAGE_SIZE, wb_source, &w);
    if (r < 0) {
        {
            SpinLockGuard g(g_lock);
            MapPage& p = g_p[s];
            if (p.used && p.phys == w.phys) { p.summed = false; if (r == -12) p.dirty = true; }
            if (!g_f[f].werr) g_f[f].werr = r;
        }
        static uint32_t said = 0;
        if (said++ < 8) {
            SerialLogger::Log("[ext4map] a mapped page could not be written rc="); SerialLogger::LogDec(r);
            SerialLogger::Log("\r\n");
        }
    }
    PMM::FreeFrame(w.phys);
}
void write_and_evict(int s, uint8_t* tmp) {
    write_back(s, tmp);
    Drop d{ -1, 0, 0 };
    { SpinLockGuard g(g_lock); if (evictable(s) && !g_p[s].dirty) page_remove(s, &d); }
    finish(d);
}

// write back what is selected: file f (-1 any) of volume dev (0 any), mapped pages
// too. `yield`: a kernel process lets the others on its cpu run between two pages.
// the periodic save runs there.
void flush_pages(int f, uint32_t dev, bool any_dev, bool yield = false) {
    if (!__atomic_load_n(&g_used, __ATOMIC_SEQ_CST)) return;
    uint8_t* tmp = (uint8_t*)PMM::AllocBytes(PAGE_SIZE);
    for (int s = 1;;) {
        int todo[32], n = 0;
        {
            SpinLockGuard g(g_lock);
            for (int k = 0; s <= g_hw && n < 32 && k < 2048; s++, k++) {
                const MapPage& p = g_p[s];
                if (p.used && p.valid && p.dirty && (f < 0 || p.file == f) &&
                    (any_dev || g_f[p.file].dev == dev)) todo[n++] = s;
            }
            if (s > g_hw && !n) break;
        }
        for (int i = 0; i < n; i++) {
            write_back(todo[i], tmp);
            if (yield) Scheduler::CondResched();   // no lock is held here
        }
    }
    if (tmp) PMM::FreeBytes(tmp, PAGE_SIZE);
}
int take_error(int f) {
    SpinLockGuard g(g_lock);
    const int e = g_f[f].werr;
    g_f[f].werr = 0;
    return e;
}

//  driver hooks: the inode lock is held, so they are ordered with each other and with write_back

struct Pinned {   // the entry of an inode, held for the scope
    int f = -1;
    Pinned(uint32_t dev, uint32_t ino) {
        if (!mapped_here(dev, ino)) return;
        SpinLockGuard g(g_lock);
        f = file_find(dev, ino);
        if (f >= 0) g_f[f].pins++;
    }
    // an entry that became unused meanwhile is released by the next sweep: closing the last
    // description of an unlinked file writes to the volume, which this scope may not do
    ~Pinned() { if (f >= 0) e4map_file_put(f); }
};

void zero_page_from(int s, uint64_t from) {
    MapPage& p = g_p[s];
    const uint64_t at = p.pidx * PAGE_SIZE;
    if (from >= at + PAGE_SIZE) return;
    p.wver++; p.summed = false;
    if (!p.valid) return;
    const uint32_t o = from > at ? (uint32_t)(from - at) : 0;
    memset((uint8_t*)PMM::PhysToVirt(p.phys) + o, 0, PAGE_SIZE - o);
}
// the bytes [from, to) stop or start being part of the file: they read as zeros from now on, and
// so does what a mapper stored past the end
void zero_range(int f, uint64_t from, uint64_t to) {
    if (from >= to) return;
    const uint64_t p0 = from / PAGE_SIZE, p1 = (to - 1) / PAGE_SIZE;
    if (p1 - p0 < SLOTS) {
        for (uint64_t p = p0; p <= p1; p++) {
            SpinLockGuard g(g_lock);
            const int s = page_find(f, p);
            if (s) zero_page_from(s, from);
        }
        return;
    }
    for (int s = 1; s <= g_hw; s++) {
        SpinLockGuard g(g_lock);
        const MapPage& p = g_p[s];
        if (p.used && p.file == f && p.pidx >= p0 && p.pidx <= p1) zero_page_from(s, from);
    }
}
void map_sized(uint32_t dev, uint32_t ino, uint64_t old_size, uint64_t new_size) {
    Pinned m(dev, ino);
    if (m.f < 0) return;
    if (new_size < old_size) zero_range(m.f, new_size, old_size);
    else zero_range(m.f, old_size, new_size);
}
void map_wrote(uint32_t dev, uint32_t ino, uint64_t old_size, uint64_t off, const void* data, uint32_t len) {
    Pinned m(dev, ino);
    if (m.f < 0) return;
    if (off + len > old_size) zero_range(m.f, old_size, off + len);
    for (uint32_t done = 0; done < len;) {
        const uint64_t at = off + done;
        const uint32_t o = (uint32_t)(at % PAGE_SIZE);
        const uint32_t n = PAGE_SIZE - o < len - done ? PAGE_SIZE - o : len - done;
        SpinLockGuard g(g_lock);
        const int s = page_find(m.f, at / PAGE_SIZE);
        if (s) {
            MapPage& p = g_p[s];
            p.wver++; p.summed = false;
            if (p.valid) memcpy((uint8_t*)PMM::PhysToVirt(p.phys) + o, (const uint8_t*)data + done, n);
        }
        done += n;
    }
}
// `buf` holds `len` bytes just read at `off`; no inode lock is needed, a read racing a store may
// see either
void map_overlay(uint32_t dev, uint32_t ino, uint64_t off, void* buf, uint32_t len) {
    Pinned m(dev, ino);
    if (m.f < 0) return;
    for (uint32_t done = 0; done < len;) {
        const uint64_t at = off + done;
        const uint32_t o = (uint32_t)(at % PAGE_SIZE);
        const uint32_t n = PAGE_SIZE - o < len - done ? PAGE_SIZE - o : len - done;
        SpinLockGuard g(g_lock);
        const int s = page_find(m.f, at / PAGE_SIZE);
        if (s && g_p[s].valid && g_p[s].writable)
            memcpy((uint8_t*)buf + done, (const uint8_t*)PMM::PhysToVirt(g_p[s].phys) + o, n);
        done += n;
    }
}

void drop_unused_files() {
    for (int f = 0; f < FILES; f++) {
        Drop d{ -1, 0, 0 };
        { SpinLockGuard g(g_lock); file_unused(f, &d); }
        finish(d);
    }
}
// every page nobody maps any more goes to its file and out of the set. `all` = the whole set,
// else a slice of it per call.
void sweep(bool all) {
    if (!__atomic_load_n(&g_files, __ATOMIC_SEQ_CST)) return;
    uint8_t* tmp = (uint8_t*)PMM::AllocBytes(PAGE_SIZE);
    for (;;) {                                  // unmapped just now
        int s;
        {
            SpinLockGuard g(g_lock);
            s = g_q;
            if (!s) break;
            g_q = g_p[s].qnext; g_p[s].qnext = 0; g_p[s].queued = false;
        }
        write_and_evict(s, tmp);
    }
    int left = all ? SLOTS : 256;               // and what a dead process or the quarantine left
    int s = all ? 1 : 0;
    while (left > 0) {
        int todo[32], n = 0;
        {
            SpinLockGuard g(g_lock);
            if (!s) s = g_hand + 1;
            if (s > g_hw) s = 1;
            for (int k = 0; s <= g_hw && n < 32 && k < 2048 && left > 0; s++, k++, left--)
                if (evictable(s)) todo[n++] = s;
            if (!all) g_hand = s > g_hw ? 0 : s - 1;
            if (s > g_hw) left = 0;
        }
        for (int i = 0; i < n; i++) write_and_evict(todo[i], tmp);
    }
    if (tmp) PMM::FreeBytes(tmp, PAGE_SIZE);
    drop_unused_files();
}
void map_sync(Ext4Vol* v, bool yield) { sweep(true); flush_pages(-1, v->DevId(), false, yield); }
}  // namespace

int e4map_file_get(int fd, uint32_t gen) {
    uint32_t dev = 0, ino = 0;
    if (Ext4::FdIdent(fd, gen, &dev, &ino) != 0) return -9;
    if (!g_e4_map_wrote) {
        g_e4_map_overlay = map_overlay;
        g_e4_map_sized = map_sized;
        g_e4_map_sync = map_sync;
        __atomic_store_n(&g_e4_map_wrote, &map_wrote, __ATOMIC_SEQ_CST);
    }
    {
        SpinLockGuard g(g_lock);
        const int f = file_find(dev, ino);
        if (f >= 0) { g_f[f].pins++; return f; }
    }
    // our own description of the same inode, so the caller's close does not end it
    const int nfd = Ext4::OpenSame(fd, gen, 3);
    if (nfd < 0) return -23;
    const uint32_t ngen = Ext4::HandleGen(nfd);
    Drop d{ -1, 0, 0 };
    int f;
    {
        SpinLockGuard g(g_lock);
        f = file_find(dev, ino);
        if (f >= 0) {                           // somebody else was first
            g_f[f].pins++;
            d.fd = nfd; d.gen = ngen;
        } else {
            for (f = 0; f < FILES && g_f[f].used; f++) {}
            if (f >= FILES) { Limits::Full(Limits::E4MAP); f = -23; d.fd = nfd; d.gen = ngen; }
            else {
                g_f[f] = MapFile{ true, dev, ino, ngen, nfd, 1, 0, 0 };
                __atomic_add_fetch(&g_files, 1, __ATOMIC_SEQ_CST);
                // before the first page is read: a write that does not see this is on the volume
                __atomic_add_fetch(&g_filter[fbucket(dev, ino)], 1u, __ATOMIC_SEQ_CST);
            }
        }
    }
    finish(d);
    return f;
}
void e4map_file_pin(int f) { SpinLockGuard g(g_lock); g_f[f].pins++; }
void e4map_file_put(int f) { SpinLockGuard g(g_lock); g_f[f].pins--; }

uint64_t e4map_page(int f, uint64_t pidx) {
    int s; uint32_t wver; int fd; uint32_t gen;
    {
        SpinLockGuard g(g_lock);
        s = page_find(f, pidx);
        if (s && g_p[s].valid) { PMM::RetainFrame(g_p[s].phys); return g_p[s].phys; }
        if (!s) {
            if (g_used >= cap()) return 0;
            s = g_free;
            if (s) g_free = g_p[s].inext;
            else if (g_hw < SLOTS) s = ++g_hw;
            else return 0;
            const uint32_t v = g_p[s].wver;
            g_p[s] = MapPage{};
            g_p[s].wver = v + 1; g_p[s].used = true; g_p[s].file = (uint16_t)f; g_p[s].pidx = pidx;
            int32_t* h = &g_ih[ihash(f, pidx)];
            g_p[s].inext = *h; *h = s;
            __atomic_add_fetch(&g_used, 1, __ATOMIC_SEQ_CST);
            g_f[f].pages++;
        }
        g_p[s].fillers++;
        wver = g_p[s].wver;
        fd = g_f[f].fd; gen = g_f[f].gen;
    }
    void* mem = PMM::AllocBytes(PAGE_SIZE);
    uint64_t out = 0;
    Drop d{ -1, 0, 0 };
    for (int tries = 0; ; tries++) {
        const int got = mem ? Ext4::PReadFd(fd, pidx * PAGE_SIZE, mem, PAGE_SIZE, gen) : -12;
        if (got >= 0 && got < PAGE_SIZE) memset((uint8_t*)mem + got, 0, PAGE_SIZE - got);
        SpinLockGuard g(g_lock);
        MapPage& p = g_p[s];
        if (!p.valid && got >= 0 && p.wver != wver && tries < 1000) { wver = p.wver; continue; }   // written meanwhile
        if (!p.valid && got >= 0 && p.wver == wver) {
            p.phys = PMM::VirtToPhys((uint64_t)(uintptr_t)mem);
            p.valid = true;
            mem = nullptr;
            int32_t* h = &g_ph[phash(p.phys)];
            p.pnext = *h; *h = s;
        }
        if (p.valid) { out = p.phys; PMM::RetainFrame(out); }
        p.fillers--;
        if (!p.valid && !p.fillers) page_remove(s, &d);
        break;
    }
    if (mem) PMM::FreeBytes(mem, PAGE_SIZE);
    finish(d);
    return out;
}
void e4map_writable(uint64_t phys) {
    SpinLockGuard g(g_lock);
    const int s = phys_find(phys & ~(uint64_t)(PAGE_SIZE - 1));
    if (s) g_p[s].writable = g_p[s].dirty = true;
}
int e4map_locate(uint64_t phys, uint64_t* pidx) {
    if (!phys || !__atomic_load_n(&g_used, __ATOMIC_SEQ_CST)) return -1;
    SpinLockGuard g(g_lock);
    const int s = phys_find(phys & ~(uint64_t)(PAGE_SIZE - 1));
    if (!s) return -1;
    if (pidx) *pidx = g_p[s].pidx;
    return g_p[s].file;
}
// a mapping of the frame goes away (mm held). the caller drops its reference, through the tlb
// quarantine if need be; e4map_drain does the rest once mm is released.
void e4map_unmapping(uint64_t phys) {
    if (!phys || !__atomic_load_n(&g_used, __ATOMIC_SEQ_CST)) return;
    SpinLockGuard g(g_lock);
    const int s = phys_find(phys & ~(uint64_t)(PAGE_SIZE - 1));
    if (!s || g_p[s].queued) return;
    g_p[s].queued = true; g_p[s].qnext = g_q; g_q = s;
}
bool e4map_any() { return __atomic_load_n(&g_used, __ATOMIC_SEQ_CST) != 0; }

void e4map_drain() {
    const int files = __atomic_load_n(&g_files, __ATOMIC_SEQ_CST);
    if (!files) return;
    const int c = cap();
    sweep(__atomic_load_n(&g_used, __ATOMIC_SEQ_CST) > c - c / 8 || files > FILES / 2);
}
void Ext4MapReap() { sweep(true); }

int Ext4MapFileSync(int fd, uint32_t gen) {
    uint32_t dev = 0, ino = 0;
    if (!e4map_any() || Ext4::FdIdent(fd, gen, &dev, &ino) != 0) return 0;
    Pinned m(dev, ino);
    if (m.f < 0) return 0;
    flush_pages(m.f, 0, true);
    return take_error(m.f);
}
int e4map_flush(int f) { flush_pages(f, 0, true); return take_error(f); }

// flushes everything to the volume before an unmount. then the set lets go of its frames
// and of its descriptions, since an open one would make the unmount fail with EBUSY. a
// process that still maps a page keeps the frame, which is then detached from the file.
void Ext4MapFlushAll(Ext4Vol* v) {
    const uint32_t dev = v ? v->DevId() : 0;
    sweep(true);
    flush_pages(-1, dev, !v);
    for (int s = 1; s <= SLOTS; s++) {
        Drop d{ -1, 0, 0 };
        {
            SpinLockGuard g(g_lock);
            if (s > g_hw) break;
            MapPage& p = g_p[s];
            if (!p.used || !p.valid || p.fillers || (v && g_f[p.file].dev != dev)) continue;
            if (p.queued) { unchain(&g_q, s, &MapPage::qnext); p.queued = false; }
            page_remove(s, &d);
        }
        finish(d);
    }
    drop_unused_files();
}
}  // namespace lsx
